/* SPDX-License-Identifier: MIT */

#include "snapshot.h"
#include "internal.h"
#include "kmpp_vcodec.h"
#include "rga_scale.h"
#include "rk_mpp_encoder.h"
#include "v4l2_mplane.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

/* One hardware JPEG channel per board. The gate protects the channel for the
 * whole transaction. The capture thread only needs snapshot_lock to lend a
 * CIF slot, and takes the gate at teardown after cancelling the loan. */
static struct {
    void *source;
    struct rk_rga_dma *rga;
    int jpeg;
    int dma;
    int width, height, dw, dh;
    double quality;
    int fps;
} channel = {.jpeg = -1, .dma = -1};
static pthread_mutex_t snapshot_gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t snapshot_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t snapshot_cv;
static pthread_once_t snapshot_once = PTHREAD_ONCE_INIT;
static bool snapshot_waiting;
static struct {
    void *source;
    int fd;
    int width;
    int height;
    bool stream;
    bool nv12;
    size_t bytes;
    uint64_t pts;
    bool pending;
    bool cancelled;
} snapshot_job = {.fd = -1};

static void snapshot_init(void)
{
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&snapshot_cv, &attr);
    pthread_condattr_destroy(&attr);
}

static uint64_t snapshot_now(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
}

static int snapshot_remaining(uint64_t deadline)
{
    uint64_t now = snapshot_now();
    return now >= deadline ? 0 : (int)((deadline - now) / 1000000ull);
}

static int snapshot_ioctl(int fd, uint32_t cmd, uint32_t ctrl, void *data, uint32_t size)
{
    struct kmpp_vcodec_msg msg = {
        .cmd = cmd, .ctrl_cmd = ctrl, .size = size, .data_ptr = (uint64_t)(uintptr_t)data,
    };
    return ioctl(fd, KMPP_VOCDEC_IOC_CFG, &msg);
}

void rk_snapshot_offer(void *source, int fd, int width, int height, uint32_t fourcc,
                        uint32_t stride, size_t bytes, uint64_t pts_ns)
{
    pthread_once(&snapshot_once, snapshot_init);
    pthread_mutex_lock(&snapshot_lock);
    if (snapshot_job.source == source && snapshot_job.pending && !snapshot_job.cancelled) {
        bool nv12 = fourcc == V4L2_PIX_FMT_NV12 && snapshot_job.stream;
        if ((!snapshot_job.stream && (width != snapshot_job.width || height != snapshot_job.height)) ||
            (!nv12 && fourcc != V4L2_PIX_FMT_NV16) || stride != (uint32_t)width || fd < 0) {
            snapshot_job.cancelled = true;
        } else {
            snapshot_job.fd = fd;
            snapshot_job.width = width;
            snapshot_job.height = height;
            snapshot_job.nv12 = nv12;
            snapshot_job.bytes = bytes;
            snapshot_job.pts = pts_ns;
        }
        snapshot_job.pending = false;
        pthread_cond_broadcast(&snapshot_cv);
    }
    pthread_mutex_unlock(&snapshot_lock);
}

bool rk_mjpeg_waiting(void *source)
{
    pthread_mutex_lock(&snapshot_lock);
    bool waiting = snapshot_job.source == source && snapshot_job.stream && snapshot_job.pending;
    pthread_mutex_unlock(&snapshot_lock);
    return waiting;
}

bool rk_snapshot_holds(void *source, int fd)
{
    bool held;
    pthread_mutex_lock(&snapshot_lock);
    held = snapshot_job.source == source && snapshot_job.fd >= 0 && snapshot_job.fd == fd;
    pthread_mutex_unlock(&snapshot_lock);
    return held;
}

bool rk_snapshot_source_busy(void *source)
{
    bool busy;
    pthread_mutex_lock(&snapshot_lock);
    busy = snapshot_job.source == source && snapshot_job.fd >= 0;
    pthread_mutex_unlock(&snapshot_lock);
    return busy;
}

void rk_snapshot_quiesce(void *source)
{
    pthread_once(&snapshot_once, snapshot_init);
    pthread_mutex_lock(&snapshot_lock);
    if (snapshot_job.source == source) {
        snapshot_job.cancelled = true;
        snapshot_job.pending = false;
        pthread_cond_broadcast(&snapshot_cv);
        while (snapshot_job.fd >= 0) {
            pthread_cond_wait(&snapshot_cv, &snapshot_lock);
        }
    }
    pthread_mutex_unlock(&snapshot_lock);
    /* vb2 still pins the last imported CIF buffer after RGA DQBUF. */
    rk_mjpeg_close(source);
}

static void snapshot_release_input(void)
{
    pthread_mutex_lock(&snapshot_lock);
    snapshot_job.fd = -1;
    pthread_cond_broadcast(&snapshot_cv);
    pthread_mutex_unlock(&snapshot_lock);
}

static int snapshot_jpeg_open(int width, int height, double quality, int fps)
{
    struct kmpp_vcodec_attr attr = {
        .type = KMPP_CTX_ENC, .coding = KMPP_VIDEO_CODING_MJPEG, .chan_id = 1,
        .buf_size = (uint32_t)width * (uint32_t)((height + 15) & ~15) * 2u,
        .max_strm_cnt = 1, .max_width = (uint32_t)width, .max_height = (uint32_t)height,
    };
    struct kmpp_onekvm_setup setup = {
        .width = (uint32_t)width, .height = (uint32_t)height,
        .hor_stride = (uint32_t)width, .ver_stride = (uint32_t)height,
        .fmt = KMPP_FMT_YUV420SP, .fps = (uint32_t)fps, .gop = 1,
        .coding = KMPP_VIDEO_CODING_MJPEG,
    };
    struct kmpp_jpeg_quality codec = {
        .coding = KMPP_VIDEO_CODING_MJPEG, .change = 1u << 2,
        .q_factor = quality == 0 ? 80 : (int32_t)(quality * 99),
    };
    int fd = open("/dev/vcodec", O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        return -1;
    }
    if (codec.q_factor < 1) {
        codec.q_factor = 1;
    }
    codec.qf_min = codec.qf_max = codec.q_factor;
    /* JPEG carries no VUI: the colour-free setup works on every kernel. */
    if (snapshot_ioctl(fd, KMPP_VCODEC_CHAN_CREATE, 0, &attr, sizeof(attr)) != 0 ||
        snapshot_ioctl(fd, KMPP_VCODEC_CHAN_ONEKVM_SETUP, 0, &setup,
                       (uint32_t)KMPP_ONEKVM_SETUP_V1_SIZE) != 0 ||
        snapshot_ioctl(fd, KMPP_VCODEC_CHAN_CONTROL, KMPP_ENC_SET_CODEC_CFG, &codec, sizeof(codec)) != 0 ||
        snapshot_ioctl(fd, KMPP_VCODEC_CHAN_START, 0, NULL, 0) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void jpeg_close_locked(void)
{
    rk_rga_dma_close(channel.rga);
    channel.rga = NULL;
    if (channel.jpeg >= 0) {
        (void)snapshot_ioctl(channel.jpeg, KMPP_VCODEC_CHAN_STOP, 0, NULL, 0);
        close(channel.jpeg);
        channel.jpeg = -1;
    }
    if (channel.dma >= 0) {
        close(channel.dma);
        channel.dma = -1;
    }
    channel.source = NULL;
}

void rk_mjpeg_close(void *source)
{
    pthread_mutex_lock(&snapshot_gate);
    if (channel.source == source) {
        jpeg_close_locked();
    }
    pthread_mutex_unlock(&snapshot_gate);
}

static int jpeg_prepare(void *source, int width, int height, int dw, int dh,
                        double quality, int fps, bool nv12, uint64_t deadline)
{
    struct kmpp_dma_alloc dma = {.fd = -1};
    size_t bytes = 0;

    if (channel.source == source && channel.width == width && channel.height == height &&
        channel.dw == dw && channel.dh == dh && channel.quality == quality && channel.fps == fps &&
        (channel.rga == NULL) == nv12) {
        return 0;
    }
    jpeg_close_locked();
    if (!nv12) {
        channel.rga = rk_rga_dma_open(V4L2_PIX_FMT_NV16, width, height, (uint32_t)width, dw, dh, &bytes);
        if (channel.rga == NULL || snapshot_remaining(deadline) == 0) {
            return -1;
        }
    }
    channel.jpeg = snapshot_jpeg_open(dw, dh, quality, fps);
    if (channel.jpeg < 0) {
        return -1;
    }
    if (!nv12) {
        dma.size = (uint32_t)onekvm_nv12_dma_bytes(dw, dh, bytes);
        if (snapshot_ioctl(channel.jpeg, KMPP_VCODEC_CHAN_ONEKVM_ALLOC_DMA, 0, &dma, sizeof(dma)) != 0 ||
            dma.fd < 0) {
            return -1;
        }
        channel.dma = dma.fd;
    }
    channel.source = source;
    channel.width = width;
    channel.height = height;
    channel.dw = dw;
    channel.dh = dh;
    channel.quality = quality;
    channel.fps = fps;
    return 0;
}

/* Give one snapshot the next turn after an in-flight MJPEG read. Its wait
 * consumes the same monotonic deadline as capture and encoding. Neither a
 * second snapshot nor a paced reader should queue behind that request. */
static int jpeg_acquire(bool stream, const struct timespec *until)
{
    int status = ONEKVM_VIDEO_RESOURCE_BUSY;
    pthread_once(&snapshot_once, snapshot_init);
    pthread_mutex_lock(&snapshot_lock);
    if (snapshot_waiting) {
        goto out;
    }
    if (!stream && snapshot_job.stream) {
        int rc = 0;
        snapshot_waiting = true;
        while (snapshot_job.stream && !rc) {
            rc = pthread_cond_timedwait(&snapshot_cv, &snapshot_lock, until);
        }
        snapshot_waiting = false;
        if (rc) {
            status = ONEKVM_VIDEO_RESOURCE_TIMEOUT;
            goto out;
        }
    }
    /* Never block on the gate while holding the capture thread's lock. */
    if (pthread_mutex_trylock(&snapshot_gate) == 0) {
        snapshot_job.stream = stream;
        status = ONEKVM_VIDEO_RESOURCE_OK;
    }
out:
    pthread_mutex_unlock(&snapshot_lock);
    return status;
}

/* A nonzero fps selects the persistent reader. Only one-shot snapshots may
 * start a temporary capture when the pipeline is idle. */
static int jpeg_capture(void *source, int fps,
    const struct onekvm_video_snapshot_request_v1 *request,
    uint8_t *data, uint64_t capacity, struct onekvm_video_snapshot_result_v1 *result,
    char *error, uint32_t error_capacity)
{
    uint64_t deadline;
    struct timespec until;
    struct kmpp_venc_packet packet = {0};
    struct kmpp_frame_infos frame = {0};
    void *temporary = NULL;
    int status = ONEKVM_VIDEO_RESOURCE_BUSY;
    int width = 0, height = 0;
    int dw = 0, dh = 0;
    int input_fd;
    int rga_timeout;
    bool nv12;
    size_t bytes;

    if (source == NULL || request == NULL || result == NULL ||
        request->struct_size < sizeof(*request) || result->struct_size < sizeof(*result) ||
        request->flags != 0 || request->timeout_ms > 1000 ||
        !isfinite(request->quality_factor) || request->quality_factor < 0 || request->quality_factor > 1 ||
        request->width < 0 || request->height < 0 ||
        (request->width == 0) != (request->height == 0) || (data == NULL && capacity != 0)) {
        onekvm_set_error(error, error_capacity, "invalid snapshot request");
        return ONEKVM_VIDEO_RESOURCE_INVALID;
    }
    result->data_size = 0;
    result->width = result->height = 0;
    result->pts_ns = 0;
    deadline = snapshot_now() + (request->timeout_ms == 0 ? 250ull : request->timeout_ms) * 1000000ull;
    until.tv_sec = (time_t)(deadline / 1000000000ull);
    until.tv_nsec = (long)(deadline % 1000000000ull);
    status = jpeg_acquire(fps != 0, &until);
    if (status != ONEKVM_VIDEO_RESOURCE_OK) {
        /* A one-shot or capture teardown can temporarily own the channel.
         * A paced reader can skip this tick without reporting a stream error. */
        if (fps) {
            return ONEKVM_VIDEO_RESOURCE_OK;
        }
        onekvm_set_error(error, error_capacity, "%s", status == ONEKVM_VIDEO_RESOURCE_TIMEOUT
                         ? "JPEG channel wait timed out" : "snapshot already in progress");
        return status;
    }
    if (fps && !rk_source_capture_active(source)) {
        /* The protocol worker can bind before the primary capture thread. */
        status = ONEKVM_VIDEO_RESOURCE_OK;
        goto done;
    }
    if (!fps) {
        bool signal;
        rk_source_timings(source, &width, &height, NULL, &signal);
        dw = request->width;
        dh = request->height;
        if (!signal || (!dw && rk_source_output_size(source, width, height, &dw, &dh) < 0) ||
            !onekvm_scale_supported(width, height, dw, dh)) {
            status = ONEKVM_VIDEO_RESOURCE_UNSUPPORTED;
            onekvm_set_error(error, error_capacity, "snapshot requires signal and aligned downscale up to 8:1");
            goto done;
        }
        if (jpeg_prepare(source, width, height, dw, dh, request->quality_factor, 1, false, deadline) != 0) {
            goto unavailable;
        }
    }
    pthread_mutex_lock(&snapshot_lock);
    snapshot_job.source = source;
    snapshot_job.width = width;
    snapshot_job.height = height;
    snapshot_job.fd = -1;
    snapshot_job.cancelled = false;
    snapshot_job.pending = true;
    pthread_mutex_unlock(&snapshot_lock);
    if (!fps && !rk_source_capture_active(source)) {
        struct onekvm_video_encoder_config_v1 config = {
            .struct_size = sizeof(config), .codec = ONEKVM_VIDEO_CODEC_H264,
            .fps = 30, .quality_factor = 0.5,
        };
        if (rk_encoder_create(&config, &temporary, error, error_capacity) != 0 ||
            rk_encoder_bind_source(temporary, source, error, error_capacity) != 0) {
            goto unavailable;
        }
    }
    pthread_mutex_lock(&snapshot_lock);
    while (snapshot_job.pending && !snapshot_job.cancelled) {
        if (pthread_cond_timedwait(&snapshot_cv, &snapshot_lock, &until) == ETIMEDOUT) {
            break;
        }
    }
    input_fd = snapshot_job.fd;
    width = snapshot_job.width;
    height = snapshot_job.height;
    nv12 = snapshot_job.nv12;
    bytes = snapshot_job.bytes;
    if (snapshot_job.cancelled) {
        input_fd = -1;
    }
    if (input_fd >= 0) {
        result->pts_ns = snapshot_job.pts;
    }
    snapshot_job.pending = false;
    pthread_mutex_unlock(&snapshot_lock);
    if (fps && input_fd < 0) {
        /* Signal loss cancels the loan. Discard the cached channel before
         * the source restarts with potentially different dimensions. */
        status = ONEKVM_VIDEO_RESOURCE_OK;
        goto done;
    }
    if (input_fd < 0 || !snapshot_remaining(deadline)) {
        goto unavailable;
    }
    if (fps) {
        /* Use the dimensions of the actual loan, including the primary's
         * already scaled NV12 placeholder. Do not probe the bridge per frame. */
        dw = width;
        dh = height;
        if ((!nv12 && rk_source_output_size(source, width, height, &dw, &dh) < 0) ||
            !onekvm_scale_supported(width, height, dw, dh) ||
            jpeg_prepare(source, width, height, dw, dh, request->quality_factor,
                         fps, nv12, deadline) != 0) {
            goto unavailable;
        }
    }
    if (!nv12) {
        rga_timeout = snapshot_remaining(deadline);
        if (!rga_timeout ||
            rk_rga_dma_run(channel.rga, input_fd, bytes, channel.dma, rga_timeout) != 0) {
            goto unavailable;
        }
        snapshot_release_input();
    }
    frame.width = (uint32_t)dw;
    frame.height = (uint32_t)dh;
    frame.hor_stride = frame.hor_stride_pixel = (uint32_t)dw;
    frame.ver_stride = (uint32_t)dh;
    frame.fmt = KMPP_FMT_YUV420SP;
    /* A directly submitted NV12 loan stays held through OUT_STRM_END, or
     * until the channel is stopped if a hardware operation fails. */
    frame.fd = (uint32_t)(nv12 ? input_fd : channel.dma);
    frame.pts = result->pts_ns / 1000ull;
    frame.jpeg_chan_id = -1;
    if (snapshot_remaining(deadline) == 0 ||
        snapshot_ioctl(channel.jpeg, KMPP_VCODEC_CHAN_IN_FRM_RDY, 0, &frame, sizeof(frame)) != 0) {
        goto unavailable;
    }
    {
        struct pollfd wait = {.fd = channel.jpeg, .events = POLLIN};
        int remaining = snapshot_remaining(deadline);
        if (remaining == 0 || poll(&wait, 1, remaining) <= 0 ||
            !(wait.revents & POLLIN) || (wait.revents & (POLLERR | POLLHUP | POLLNVAL))) {
            status = ONEKVM_VIDEO_RESOURCE_TIMEOUT;
            goto unavailable;
        }
    }
    packet.u64packet_addr = (uint64_t)(uintptr_t)data;
    packet.buf_size = capacity > UINT32_MAX ? UINT32_MAX : (uint32_t)capacity;
    if (snapshot_ioctl(channel.jpeg, KMPP_VCODEC_CHAN_OUT_STRM_BUF_RDY, 0, &packet, sizeof(packet)) != 0) {
        goto unavailable;
    }
    result->data_size = packet.len;
    result->width = dw;
    result->height = dh;
    status = packet.len > capacity ? ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL : ONEKVM_VIDEO_RESOURCE_OK;
    if (snapshot_ioctl(channel.jpeg, KMPP_VCODEC_CHAN_OUT_STRM_END, 0, &packet, sizeof(packet)) != 0 ||
        result->data_size == 0) {
        goto unavailable;
    }
    if (status == ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL) {
        onekvm_set_error(error, error_capacity, "snapshot buffer too small: need %u bytes", packet.len);
    }
    goto done;
unavailable:
    status = status == ONEKVM_VIDEO_RESOURCE_TIMEOUT || snapshot_remaining(deadline) == 0
                 ? ONEKVM_VIDEO_RESOURCE_TIMEOUT : ONEKVM_VIDEO_RESOURCE_BUSY;
    onekvm_set_error(error, error_capacity, "JPEG unavailable or timed out");
done:
    /* An incomplete RGA job must be stopped before the slot is returned. */
    if (!fps || status != ONEKVM_VIDEO_RESOURCE_OK || !result->data_size) {
        jpeg_close_locked();
    }
    pthread_mutex_lock(&snapshot_lock);
    snapshot_job.fd = -1;
    snapshot_job.pending = false;
    snapshot_job.source = NULL;
    snapshot_job.stream = false;
    /* A woken snapshot must find the JPEG gate released. */
    pthread_mutex_unlock(&snapshot_gate);
    pthread_cond_broadcast(&snapshot_cv);
    pthread_mutex_unlock(&snapshot_lock);
    /* Joining the temporary capture runs rk_snapshot_quiesce on that thread. */
    if (temporary != NULL) {
        rk_encoder_destroy(temporary);
    }
    return status;
}

int32_t rk_source_snapshot(void *source,
    const struct onekvm_video_snapshot_request_v1 *request,
    uint8_t *data, uint64_t capacity, struct onekvm_video_snapshot_result_v1 *result,
    char *error, uint32_t error_capacity)
{
    return jpeg_capture(source, 0, request, data, capacity, result, error, error_capacity);
}

int32_t rk_mjpeg_read(void *source, double quality, int fps, uint8_t *data, size_t capacity,
                      struct onekvm_video_packet_v1 *packet, char *error, uint32_t error_capacity)
{
    struct onekvm_video_snapshot_request_v1 request = {
        .struct_size = sizeof(request), .timeout_ms = 100, .quality_factor = quality,
    };
    struct onekvm_video_snapshot_result_v1 result = {.struct_size = sizeof(result)};
    int status;

    packet->data = NULL;
    packet->data_size = packet->key_frame = packet->pts_ns = 0;
    packet->codec = ONEKVM_VIDEO_CODEC_MJPEG;
    if (source == NULL) {
        return 0;
    }
    status = jpeg_capture(source, onekvm_encode_fps(fps, 0), &request, data, capacity,
                          &result, error, error_capacity);
    if (status == ONEKVM_VIDEO_RESOURCE_TIMEOUT || status == ONEKVM_VIDEO_RESOURCE_UNSUPPORTED) {
        return 0;
    }
    if (status == ONEKVM_VIDEO_RESOURCE_OK && result.data_size) {
        packet->data = data;
        packet->data_size = result.data_size;
        packet->key_frame = 1;
        packet->pts_ns = result.pts_ns;
    }
    return status;
}
