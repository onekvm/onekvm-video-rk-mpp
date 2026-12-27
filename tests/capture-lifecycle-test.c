/* SPDX-License-Identifier: MIT */

/* Exercise the real encoder, source claim and worker teardown. No devices,
 * frame data or vendor libraries are needed. */
#include <assert.h>
#include "kmpp_vcodec.h"
#define xioctl source_ioctl
#define monotonic_ns source_now
#include "../src/v4l2_mplane.c"
#undef monotonic_ns
#undef xioctl

enum { CIF = 9001, VEPU, FIRST_DMA };
enum fault {
    NONE, NO_DMA, BUSY_DMA, SHORT_POOL, OVERSIZED, QUERY_FAIL, EXPORT_FAIL, QBUF_FAIL,
    START_FAIL, STOP_FAIL, RELEASE_FAIL, NO_MMAP, OPEN_FAIL, DRAIN_FAIL, NS_DRAIN_FAIL
};

static struct rk_source source = {
    .mutex = PTHREAD_MUTEX_INITIALIZER, .device = "mock-cif", .subdev_fd = -1, .video_fd = -1,
};

static struct {
    enum fault fault;
    bool cif, vepu, streaming, relock, placeholder;
    unsigned opens, drains, placeholders;
    uint64_t failed_at, started_at;
    unsigned memory, queued, starts, stops, closes, requests, releases, owners;
    unsigned allocs, exports, limit, length, live, mapped;
    struct {
        bool open;
        size_t mapped;
    } dma[32];
} dev;
static atomic_bool polling;

static void reset(enum fault fault, unsigned limit)
{
    assert(!dev.cif && !dev.vepu && !dev.memory && !dev.streaming && !dev.live && !dev.mapped);
    assert(!rk_source_capture_active(&source));
    memset(&dev, 0, sizeof(dev));
    dev.fault = fault;
    dev.limit = limit;
    dev.length = 4177920;
    atomic_store(&polling, false);
}

static int mock_open(const char *name, int flags)
{
    assert(flags == (O_RDWR | O_CLOEXEC));
    if (strcmp(name, source.device) == 0) {
        assert(!dev.cif);
        dev.cif = true;
        return CIF;
    }
    assert(!dev.vepu && strcmp(name, "/dev/vcodec") == 0);
    if (++dev.opens == 1 && dev.fault == OPEN_FAIL) {
        dev.failed_at = source_now();
        errno = EBUSY;
        return -1;
    }
    dev.vepu = true;
    return VEPU;
}

static int make_dma(void)
{
    unsigned i = dev.allocs + dev.exports;
    assert(i < sizeof(dev.dma) / sizeof(dev.dma[0]));
    dev.dma[i].open = true;
    dev.live++;
    return FIRST_DMA + (int)i;
}

static int mock_close(int fd)
{
    if (fd == CIF) {
        assert(dev.cif);
        assert(!dev.memory || dev.fault == RELEASE_FAIL || dev.fault == STOP_FAIL);
        dev.cif = dev.streaming = false;
        dev.memory = dev.queued = 0;
        dev.closes++;
    } else if (fd == VEPU) {
        assert(dev.vepu);
        dev.vepu = dev.placeholder = false;
    } else if (fd >= FIRST_DMA) {
        unsigned i = (unsigned)(fd - FIRST_DMA);
        assert(i < 32 && dev.dma[i].open && !dev.dma[i].mapped);
        dev.dma[i].open = false;
        dev.live--;
    } else {
        return close(fd); /* genuine eventfds */
    }
    return 0;
}

static void *mock_mmap(void *at, size_t length, int prot, int flags, int fd, off_t offset)
{
    unsigned i = (unsigned)(fd - FIRST_DMA);
    assert(at == NULL && flags == MAP_SHARED);
    if (dev.placeholder) {
        assert(length == onekvm_nv12_dma_bytes(1920, 1080, 0) && prot == (PROT_READ | PROT_WRITE));
    } else {
        assert(length == dev.length && prot == PROT_READ);
    }
    assert(offset == 0 && i < 32 && dev.dma[i].open && !dev.dma[i].mapped);
    dev.dma[i].mapped = length;
    dev.mapped++;
    return &dev.dma[i];
}

static int mock_munmap(void *addr, size_t length)
{
    for (unsigned i = 0; i < 32; i++) {
        if (addr == &dev.dma[i]) {
            assert(dev.dma[i].open && dev.dma[i].mapped == length && length != 0);
            dev.dma[i].mapped = 0;
            dev.mapped--;
            return 0;
        }
    }
    assert(0 && "unmap of uninitialized or stale slot");
    return -1;
}

static int mock_ioctl(int fd, unsigned long request, void *arg)
{
    if (fd == VEPU) {
        struct kmpp_vcodec_msg *msg = arg;
        assert(dev.vepu && request == KMPP_VOCDEC_IOC_CFG);
        if (msg->cmd == KMPP_VCODEC_CHAN_ONEKVM_SETUP) {
            struct kmpp_onekvm_setup *setup = (void *)(uintptr_t)msg->data_ptr;
            dev.placeholder = setup->fmt == KMPP_FMT_YUV420SP;
            dev.placeholders += dev.placeholder;
        }
        if (msg->cmd == KMPP_VCODEC_CHAN_ONEKVM_ALLOC_DMA) {
            struct kmpp_dma_alloc *dma = (void *)(uintptr_t)msg->data_ptr;
            size_t expected = dev.placeholder ? onekvm_nv12_dma_bytes(1920, 1080, 0) : dev.length;
            assert(dma->size == expected);
            if (dev.allocs == dev.limit) {
                return -1;
            }
            dma->fd = make_dma();
            dev.allocs++;
        }
        return 0;
    }
    assert(fd == CIF && dev.cif);
    switch (request) {
    case VIDIOC_S_FMT:
        assert(!dev.streaming && !dev.memory);
        return 0;
    case VIDIOC_REQBUFS: {
        struct v4l2_requestbuffers *req = arg;
        assert(req->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE && !dev.streaming);
        assert(req->memory == V4L2_MEMORY_DMABUF || req->memory == V4L2_MEMORY_MMAP);
        if (!req->count) {
            assert(dev.memory == req->memory);
            if (dev.memory == V4L2_MEMORY_MMAP) {
                assert(!dev.live && !dev.mapped);
            }
            dev.releases++;
            if (dev.fault == RELEASE_FAIL) {
                return -1;
            }
            dev.memory = dev.queued = 0;
            return 0;
        }
        assert(!dev.memory && req->count == ONEKVM_RK_MPP_BUFFER_COUNT);
        assert(dev.vepu && !dev.placeholder);
        if (dev.fault == OPEN_FAIL || dev.fault == DRAIN_FAIL) {
            assert(dev.failed_at && dev.opens == 3 && req->memory == V4L2_MEMORY_DMABUF);
        }
        dev.requests++;
        if (dev.fault == BUSY_DMA) {
            errno = EBUSY;
            return -1;
        }
        if ((dev.fault == NO_DMA && req->memory == V4L2_MEMORY_DMABUF) ||
            (dev.fault == NO_MMAP && req->memory == V4L2_MEMORY_MMAP)) {
            errno = EINVAL;
            return -1;
        }
        dev.memory = req->memory;
        if (dev.fault == SHORT_POOL) {
            req->count = 2;
        } else if (dev.fault == OVERSIZED) {
            req->count = ONEKVM_RK_MPP_BUFFER_COUNT + 1;
        }
        return 0;
    }
    case VIDIOC_QUERYBUF: {
        struct v4l2_buffer *buf = arg;
        assert(dev.memory && buf->memory == dev.memory && buf->length == 1);
        buf->m.planes[0].length = dev.length;
        buf->length = dev.length; /* QBUF must restore the plane count */
        return dev.fault == QUERY_FAIL && buf->index == 1 ? -1 : 0;
    }
    case VIDIOC_EXPBUF: {
        struct v4l2_exportbuffer *exp = arg;
        assert(dev.memory == V4L2_MEMORY_MMAP && exp->flags == (O_RDWR | O_CLOEXEC));
        if (dev.fault == EXPORT_FAIL && exp->index == 1) {
            return -1;
        }
        exp->fd = make_dma();
        dev.exports++;
        return 0;
    }
    case VIDIOC_QBUF: {
        struct v4l2_buffer *buf = arg;
        assert(buf->memory == dev.memory && dev.memory && !dev.streaming);
        assert(buf->length == 1 && buf->index == dev.queued);
        if (buf->memory == V4L2_MEMORY_DMABUF) {
            unsigned i = (unsigned)(buf->m.planes[0].m.fd - FIRST_DMA);
            assert(i < 32 && dev.dma[i].open && buf->m.planes[0].length == dev.length);
        }
        if (dev.fault == QBUF_FAIL && buf->index == 1) {
            return -1;
        }
        dev.queued++;
        return 0;
    }
    case VIDIOC_STREAMON:
        assert(dev.memory && !dev.streaming && dev.queued == 2 && dev.live >= 3);
        assert(*(enum v4l2_buf_type *)arg == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
        if (dev.fault == START_FAIL) {
            return -1;
        }
        dev.started_at = source_now();
        dev.streaming = true;
        dev.starts++;
        return 0;
    case VIDIOC_STREAMOFF:
        assert(dev.memory && dev.streaming);
        assert(*(enum v4l2_buf_type *)arg == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
        dev.stops++;
        if (dev.fault == STOP_FAIL) {
            return -1;
        }
        dev.streaming = false;
        return 0;
    case VIDIOC_DQBUF:
        assert(dev.streaming);
        return -1; /* trigger the real recovery path */
    default:
        assert(0 && "unexpected ioctl");
        return -1;
    }
}

static int mock_poll(struct pollfd *p, nfds_t n, int timeout)
{
    assert(n == 2 || n == 3);
    if (n == 3) {
        assert(p[0].fd == CIF && dev.streaming);
        if (dev.relock && dev.starts == 1) {
            p[0].revents = POLLERR;
            return 1;
        }
        atomic_store(&polling, true);
    }
    /* Both workers have a real eventfd in the last slot. */
    return poll(p + n - 1, 1, n == 3 ? -1 : timeout);
}

static void mock_timings(void *object, int32_t *w, int32_t *h, int32_t *fps, bool *signal)
{
    assert(object == &source);
    if (w != NULL) {
        *w = 1920;
    }
    if (h != NULL) {
        *h = 1080;
    }
    if (fps != NULL) {
        *fps = 60;
    }
    *signal = true;
}

static void release_owner(void *object, void *enc)
{
    assert(object == &source && rk_source_capture_active(object));
    assert(!dev.cif && !dev.vepu && !dev.memory && !dev.streaming && !dev.live && !dev.mapped);
    dev.owners++;
    rk_source_capture_release(object, enc);
}

static void *kmpp_drain_thread(void *arg);

static int mock_create(pthread_t *thread, const pthread_attr_t *attr,
                       void *(*entry)(void *), void *arg)
{
    if (entry == kmpp_drain_thread && ++dev.drains == 1 &&
        ((dev.fault == DRAIN_FAIL && !dev.placeholder) ||
         (dev.fault == NS_DRAIN_FAIL && dev.placeholder))) {
        dev.failed_at = source_now();
        return EAGAIN;
    }
    return pthread_create(thread, attr, entry, arg);
}

#define pthread_create mock_create
#define open mock_open
#define close mock_close
#define ioctl mock_ioctl
#define mmap mock_mmap
#define munmap mock_munmap
#define poll mock_poll
#define rk_rga_present() true
#define rk_source_timings mock_timings
#define rk_source_capture_release release_owner
#include "../src/rk_mpp_encoder.c"
#undef rk_source_capture_release
#undef rk_source_timings
#undef rk_rga_present
#undef poll
#undef munmap
#undef mmap
#undef ioctl
#undef close
#undef open
#undef pthread_create

static struct rk_encoder *create_encoder(void)
{
    struct onekvm_video_encoder_config_v1 config = {
        .struct_size = sizeof(config), .codec = ONEKVM_VIDEO_CODEC_H265, .fps = 60,
    };
    void *opaque;

    assert(rk_encoder_create(&config, &opaque, NULL, 0) == 0);
    return opaque;
}

static void test_pool(enum fault fault, unsigned limit, bool success, unsigned memory)
{
    struct rk_encoder *enc = create_encoder();
    struct capture_queue queue = {.memory = V4L2_MEMORY_DMABUF};
    struct rk_cif_hold hold = {0};

    reset(fault, limit);
    enc->bound_source = &source;
    enc->capture_fd = mock_open(source.device, O_RDWR | O_CLOEXEC);
    enc->vcodec_fd = mock_open("/dev/vcodec", O_RDWR | O_CLOEXEC);
    for (unsigned i = 0; i < ONEKVM_RK_MPP_BUFFER_COUNT; i++) {
        queue.fds[i] = -1;
    }
    assert(capture_start(enc, &queue, &hold) == success);
    assert(queue.streaming == success && dev.streaming == success && dev.memory == memory);
    if (success) {
        assert(hold.cif_n == 2 && hold.spare_n == (limit == 3 ? 1u : 2u));
        assert(dev.mapped == dev.live && dev.live == hold.cif_n + hold.spare_n);
    } else {
        assert(!hold.cif_n && !hold.spare_n && !dev.live && !dev.mapped && !dev.starts);
    }
    if (fault == BUSY_DMA || fault == QUERY_FAIL || fault == OVERSIZED || fault == SHORT_POOL) {
        assert(dev.requests == 1 && !dev.exports);
    }
    if (fault == RELEASE_FAIL) {
        assert(dev.requests == 1 && dev.releases == 1 && enc->capture_fd < 0);
    }
    (void)capture_stop(enc, &queue, &hold, false);
    capture_close(enc);
    assert(dev.closes == 1 && dev.stops == (unsigned)success);
    assert(!hold.cif_n && !hold.pend_n && !hold.spare_n && !queue.count);
    if (fault == STOP_FAIL) {
        assert(dev.releases == 0);
    }
    rk_encoder_destroy(enc);
}

/* A delayed AU cannot authorize reuse. Reopening with a larger QUERYBUF
 * length must discard all old mappings before allocating the new pool. */
static void test_inflight_relock(void)
{
    struct rk_encoder *enc = create_encoder();
    struct capture_queue queue = {.memory = V4L2_MEMORY_DMABUF};
    struct rk_cif_hold hold = {0};

    reset(NONE, 8);
    enc->bound_source = &source;
    enc->capture_fd = mock_open(source.device, O_RDWR | O_CLOEXEC);
    enc->vcodec_fd = mock_open("/dev/vcodec", O_RDWR | O_CLOEXEC);
    for (unsigned i = 0; i < ONEKVM_RK_MPP_BUFFER_COUNT; i++) {
        queue.fds[i] = -1;
    }
    assert(capture_start(enc, &queue, &hold));
    enc->in_flight = 1;
    hold.pend_n = 1;
    assert(capture_stop(enc, &queue, &hold, true));
    assert(!dev.vepu && enc->vcodec_fd < 0 && !enc->in_flight);
    assert(!hold.pend_n && !hold.cif_n && !hold.spare_n && !dev.memory);
    assert(dev.stops == 1 && dev.releases == 1);
    enc->vcodec_fd = mock_open("/dev/vcodec", O_RDWR | O_CLOEXEC);
    dev.length += 4096;
    assert(capture_start(enc, &queue, &hold));
    assert(dev.allocs == 8 && dev.live == 4 && dev.mapped == 4);
    assert(capture_stop(enc, &queue, &hold, false));
    capture_close(enc);
    rk_encoder_destroy(enc);
    assert(dev.stops == 2 && dev.releases == 2 && dev.closes == 1);
}

/* A failed placeholder drain must release both the encoder and its mapped
 * frame. Retry only after the existing no-signal interval has elapsed. */
static void test_placeholder_retry(void)
{
    struct rk_encoder *enc = create_encoder();
    uint64_t now = monotonic_ns();

    reset(NS_DRAIN_FAIL, 2);
    enc->bound_source = &source;
    ns_tick(enc, 1920, 1080, now);
    assert(!enc->ns_channel && !dev.vepu && !dev.live && !dev.mapped && dev.drains == 1);
    ns_tick(enc, 1920, 1080, now + RK_NS_RETRY_NS - 1);
    assert(dev.opens == 1);
    ns_tick(enc, 1920, 1080, now + RK_NS_RETRY_NS);
    assert(enc->ns_channel && enc->drain_started && dev.opens == 2 && dev.drains == 2);
    ns_close(enc);
    rk_encoder_destroy(enc);
}

/* Run the worker with real mutexes, joins and wakeups. The simulated DQ
 * failure relocks at the same resolution and must not reuse an MMAP export. */
static void test_binding(enum fault fault, unsigned limit, bool relock, bool destroy)
{
    struct rk_encoder *enc = create_encoder();
    reset(fault, limit);
    dev.relock = relock;
    assert(rk_encoder_bind_source(enc, &source, NULL, 0) == 0);
    for (int i = 0; i < 6000 && !atomic_load(&polling) && !enc->capture_exited; i++) {
        usleep(1000);
    }
    if (fault == RELEASE_FAIL || fault == STOP_FAIL) {
        assert(enc->capture_exited && !rk_source_capture_active(&source));
        assert(dev.starts == 1 && dev.requests == 1);
    } else {
        assert(atomic_load(&polling) && rk_source_capture_active(&source));
        assert(rk_encoder_bind_source(enc, &source, NULL, 0) == 0);
        assert(dev.starts == (relock ? 2u : 1u));
        if (fault == OPEN_FAIL || fault == DRAIN_FAIL) {
            assert(dev.started_at - dev.failed_at >= RK_RESTART_MIN_NS);
            assert(dev.placeholders == 1 && dev.requests == 1 && !dev.exports);
            assert(dev.drains == (fault == OPEN_FAIL ? 2u : 3u));
            assert(enc->drain_started && !enc->ns_channel && dev.live == 4);
        }
        if (relock && fault == NO_DMA) {
            assert(dev.exports == 8 && dev.live == 4);
        }
        if (relock && fault == NONE) {
            assert(dev.allocs == 4 && !dev.exports);
        }
    }
    if (!destroy) {
        assert(rk_encoder_unbind_source(enc, NULL, 0) == 0);
        assert(rk_encoder_unbind_source(enc, NULL, 0) == 0);
    }
    rk_encoder_destroy(enc);
    assert(dev.owners == 1 && !rk_source_capture_active(&source));
    assert(dev.closes == 1 && dev.stops == dev.starts);
}

int main(void)
{
    test_pool(NONE, 4, true, V4L2_MEMORY_DMABUF);
    test_pool(NONE, 3, true, V4L2_MEMORY_DMABUF);
    for (unsigned i = 0; i < 3; i++) {
        test_pool(NONE, i, true, V4L2_MEMORY_MMAP);
    }
    test_pool(NO_DMA, 4, true, V4L2_MEMORY_MMAP);
    test_pool(NO_MMAP, 2, false, 0);
    test_pool(BUSY_DMA, 4, false, 0);
    test_pool(RELEASE_FAIL, 2, false, 0);
    test_pool(STOP_FAIL, 4, true, V4L2_MEMORY_DMABUF);
    test_pool(SHORT_POOL, 4, false, 0);
    test_pool(OVERSIZED, 4, false, 0);
    test_pool(QUERY_FAIL, 4, false, 0);
    test_pool(EXPORT_FAIL, 2, false, 0);
    test_pool(QBUF_FAIL, 4, false, 0);
    test_pool(START_FAIL, 4, false, 0);
    test_inflight_relock();
    test_placeholder_retry();
    test_binding(OPEN_FAIL, 5, false, false);
    test_binding(DRAIN_FAIL, 5, false, true);
    test_binding(NONE, 4, false, false);
    test_binding(NONE, 4, true, true);
    test_binding(NO_DMA, 4, true, false);
    test_binding(RELEASE_FAIL, 4, true, true);
    test_binding(STOP_FAIL, 4, true, false);
    reset(NONE, 0);
    return 0;
}
