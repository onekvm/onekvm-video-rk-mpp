#include <assert.h>
#include <stdarg.h>
#include <sys/ioctl.h>
#include "kmpp_vcodec.h"

static unsigned updates;
static int fail_update;
static struct kmpp_onekvm_rate last_rate;

static int test_ioctl(int fd, unsigned long request, ...)
{
    va_list arguments;
    struct kmpp_vcodec_msg *message;

    assert(fd == 42);
    assert(request == KMPP_VOCDEC_IOC_CFG);
    va_start(arguments, request);
    message = va_arg(arguments, struct kmpp_vcodec_msg *);
    va_end(arguments);
    assert(message->cmd == KMPP_VCODEC_CHAN_ONEKVM_RATE);
    assert(message->size == sizeof(last_rate));
    last_rate = *(struct kmpp_onekvm_rate *)(uintptr_t)message->data_ptr;
    updates++;
    return fail_update;
}

#define ioctl test_ioctl
#include "../src/rk_mpp_encoder.c"
#undef ioctl

static void adaptive_rate(uint32_t codec)
{
    const char *key = "ONEKVM_KMPP_ADAPTIVE_QP";
    const bool avc = codec == ONEKVM_VIDEO_CODEC_H264 || codec == ONEKVM_VIDEO_CODEC_AUTO;
    const int floor_qp = avc ? 42 : 40;
    struct onekvm_video_encoder_config_v1 cfg = {
        .struct_size = sizeof(cfg), .codec = codec, .fps = 0, .gop = 60,
        .quality_factor = 0.5, .bitrate_kbps = 1900,
    };
    char error[128];
    void *opaque;
    const char *env_values[] = {"0", "yes", "1"};
    for (unsigned i = 0; i < 3; ++i) {
        assert(setenv(key, env_values[i], 1) == 0);
        assert(rk_encoder_create(&cfg, &opaque, error, sizeof(error)) == 0);
        struct rk_encoder *enc = opaque;
        assert(enc->config.codec == (avc ? ONEKVM_VIDEO_CODEC_H264 : ONEKVM_VIDEO_CODEC_H265));
        assert(enc->adaptive_qp == (i == 2));
        enc->active_width = 1920;
        enc->active_height = 1080;
        enc->active_fps = 60;
        enc->vcodec_fd = 42;
        assert(kmpp_apply_rate_locked(enc, &cfg, enc->adaptive_qp, true) == 0);
        assert(enc->constrained == (i == 2));
        assert(last_rate.initial_qp == (i == 2 ? floor_qp : 0));
        assert(last_rate.min_qp == last_rate.initial_qp && !last_rate.max_qp);
        assert(last_rate.bps == 1900000 && !enc->config.min_qp);
        if (i != 2) {
            struct onekvm_video_encoder_config_v1 tiny = cfg;
            tiny.bitrate_kbps = 730;
            assert(kmpp_apply_rate_locked(enc, &tiny, enc->adaptive_qp, true) == 0);
            assert(!last_rate.initial_qp && !last_rate.min_qp && !last_rate.max_qp);
            enc->vcodec_fd = -1;
            rk_encoder_destroy(enc);
            continue;
        }

        /* An extended reset changes policy even at the same bitrate. */
        struct onekvm_video_encoder_options_v1 policy = { .base = cfg };
        policy.base.struct_size = sizeof(policy);
        fail_update = -1;
        assert(rk_encoder_reset(enc, &policy.base, error, sizeof(error)) < 0);
        assert(enc->adaptive_qp && enc->constrained);
        fail_update = 0;
        assert(rk_encoder_reset(enc, &policy.base, error, sizeof(error)) == 0);
        assert(!enc->adaptive_qp && !enc->constrained && !last_rate.min_qp);
        assert(enc->config.struct_size == sizeof(cfg));
        assert(rk_encoder_set_quality(enc, 0.6, error, sizeof(error)) == 0);
        assert(!enc->adaptive_qp && !last_rate.min_qp);
        policy.adaptive_compression = 1;
        assert(rk_encoder_reset(enc, &policy.base, error, sizeof(error)) == 0);
        assert(enc->adaptive_qp && enc->constrained && last_rate.min_qp == floor_qp);
        assert(enc->vcodec_fd == 42 && !enc->force_keyframe);

        /* Only a successful ioctl can change either the band or the config. */
        cfg.bitrate_kbps = 2400;
        fail_update = -1;
        assert(rk_encoder_reset(enc, &cfg, error, sizeof(error)) < 0);
        assert(enc->constrained && enc->config.bitrate_kbps == 1900);
        fail_update = 0;
        const struct { int kbps, avc, hevc; } steps[] = {
            {1201, 42, 40}, {1200, 42, 40}, {730, 42, 40}, {200, 42, 40},
            {1000, 42, 40}, {1201, 42, 40}, {900, 42, 40}, {0, 0, 0},
            {2000, 42, 40}, {2001, 41, 40}, {2100, 41, 40}, {2101, 40, 40},
            {2169, 40, 40}, {2200, 40, 40}, {2201, 39, 40}, {2295, 39, 40},
            {2300, 39, 40}, {2301, 38, 40}, {2399, 38, 40}, {2169, 40, 40},
            {2000, 42, 40}, {2399, 38, 40}, {2400, 0, 0}, {2200, 0, 0},
            {2000, 42, 40}, {0, 0, 0}, {1999, 42, 40},
        };
        for (unsigned j = 0; j < sizeof(steps) / sizeof(steps[0]); ++j) {
            const int expected = avc ? steps[j].avc : steps[j].hevc;
            policy.base.bitrate_kbps = steps[j].kbps;
            assert(rk_encoder_reset(enc, &policy.base, error, sizeof(error)) == 0);
            assert(last_rate.bps == (steps[j].kbps ? (unsigned)steps[j].kbps * 1000 : 3000000));
            assert(last_rate.initial_qp == expected && last_rate.min_qp == expected);
            assert(enc->constrained == (expected != 0));
            const int maximum = avc && expected && steps[j].kbps <= 1200 ? 48 : 0;
            assert(last_rate.max_qp == maximum);
            assert(!enc->config.initial_qp && !enc->config.min_qp && !enc->config.max_qp);
        }
        cfg.bitrate_kbps = 900;
        assert(rk_encoder_reset(enc, &cfg, error, sizeof(error)) == 0);
        assert(rk_encoder_set_quality(enc, 0.8, error, sizeof(error)) == 0);
        assert(enc->constrained && last_rate.min_qp == floor_qp);
        assert(last_rate.max_qp == (avc ? 48 : 0));
        for (unsigned j = 0; j < 3; ++j) {
            cfg.initial_qp = j == 0 ? 22 : 0;
            cfg.min_qp = j == 1 ? 12 : 0;
            cfg.max_qp = j == 2 ? 45 : 0;
            assert(rk_encoder_reset(enc, &cfg, error, sizeof(error)) == 0);
            assert(!enc->constrained && last_rate.initial_qp == cfg.initial_qp);
            assert(last_rate.min_qp == cfg.min_qp && last_rate.max_qp == cfg.max_qp);
        }
        cfg.max_qp = 0;
        for (unsigned j = 0; j < 4; ++j) {
            enc->active_width = j == 0 ? 1280 : 1920;
            enc->active_height = j == 1 ? 720 : 1080;
            enc->active_fps = j == 2 ? 30 : j == 3 ? 0 : 60;
            assert(rk_encoder_reset(enc, &cfg, error, sizeof(error)) == 0);
            assert(!enc->constrained && !last_rate.initial_qp && !last_rate.min_qp);
        }
        enc->active_fps = 60;
        fail_update = -1;
        assert(rk_encoder_reset(enc, &cfg, error, sizeof(error)) < 0);
        assert(!enc->constrained);
        fail_update = 0;
        cfg.bitrate_kbps = 2200;
        assert(rk_encoder_reset(enc, &cfg, error, sizeof(error)) == 0);
        assert(!enc->constrained && !enc->force_keyframe && enc->vcodec_fd == 42);
        enc->vcodec_fd = -1;
        rk_encoder_destroy(enc);
    }
    assert(unsetenv(key) == 0);
    struct onekvm_video_encoder_options_v1 options = { .base = cfg, .adaptive_compression = 1 };
    options.base.struct_size = sizeof(options);
    assert(rk_encoder_create(&options.base, &opaque, error, sizeof(error)) == 0);
    struct rk_encoder *idle = opaque;
    assert(idle->config.struct_size == sizeof(cfg) && idle->adaptive_qp);
    options.adaptive_compression = 0;
    assert(rk_encoder_reset(idle, &options.base, error, sizeof(error)) == 0);
    assert(!idle->adaptive_qp && idle->vcodec_fd < 0);
    rk_encoder_destroy(idle);
}

int main(void)
{
    /* Reader activity: a read newer than the captured frame is active. */
    assert(!reader_active(0, 1000));
    assert(reader_active(1000, 1000));
    assert(reader_active(2000, 1000));
    assert(reader_active(1000, 1000 + RK_VEPU_IDLE_NS - 1));
    assert(!reader_active(1000, 1000 + RK_VEPU_IDLE_NS));

    struct rk_encoder encoder = {0};
    struct onekvm_video_encoder_config_v1 config = {
        .struct_size = sizeof(config), .codec = ONEKVM_VIDEO_CODEC_H264,
        .fps = 60, .gop = 60, .quality_factor = 0.5,
    };
    char error[128];

    pthread_mutex_init(&encoder.mutex, NULL);
    encoder.config = config;
    encoder.vcodec_fd = 42;
    encoder.active_width = 1920;
    encoder.active_height = 1080;
    encoder.capture_started = true;
    encoder.bound_source = &encoder;
    encoder.q_count = 2;
    config.bitrate_kbps = 1500;
    config.min_qp = 14;
    config.max_qp = 45;
    assert(rk_encoder_reset(&encoder, &config, error, sizeof(error)) == 0);
    assert(updates == 1 && last_rate.bps == 1500000);
    assert(last_rate.min_qp == 14 && last_rate.max_qp == 45);
    assert(encoder.capture_started && encoder.bound_source == &encoder);
    assert(encoder.q_count == 2 && encoder.vcodec_fd == 42);
    assert(rk_encoder_set_quality(&encoder, 0.7, error, sizeof(error)) == 0);
    assert(updates == 2 && encoder.config.quality_factor == 0.7);
    /* Keep old out-of-range settings usable within the KMPP ioctl limits. */
    const struct { int kbps; uint32_t bps; } cases[] = {
        {100, 200000}, {200, 200000}, {4000, 4000000}, {8000, 4000000}, {1500, 1500000},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        config.bitrate_kbps = cases[i].kbps;
        last_rate.bps = 0;
        assert(rk_encoder_reset(&encoder, &config, error, sizeof(error)) == 0);
        assert(last_rate.bps == cases[i].bps);
        assert(encoder.config.bitrate_kbps == cases[i].kbps);
        assert(updates == 3 + i);
    }
    const unsigned before_failure = updates;
    fail_update = -1;
    config.bitrate_kbps = 2200;
    assert(rk_encoder_reset(&encoder, &config, error, sizeof(error)) == -1);
    assert(updates == before_failure + 1);
    assert(encoder.config.bitrate_kbps == 1500 && encoder.capture_started);
    encoder.capture_started = false;
    encoder.vcodec_fd = -1;
    fail_update = 0;
    config.codec = ONEKVM_VIDEO_CODEC_H265;
    assert(rk_encoder_reset(&encoder, &config, error, sizeof(error)) == 0);
    assert(encoder.config.codec == ONEKVM_VIDEO_CODEC_H265 && updates == before_failure + 1);
    pthread_mutex_destroy(&encoder.mutex);
    {
        void *opaque;
        struct rk_encoder *worker;
        int descriptors[2];
        uint64_t started;

        assert(rk_encoder_create(&config, &opaque, error, sizeof(error)) == 0);
        worker = opaque;
        assert(pipe(descriptors) == 0);
        worker->vcodec_fd = descriptors[0];
        worker->stream_cap = 1;
        assert(pthread_create(&worker->drain_thread, NULL, kmpp_drain_thread, worker) == 0);
        usleep(10000);
        started = monotonic_ns();
        atomic_store(&worker->drain_stop, true);
        wake_fd(worker->drain_wake);
        pthread_join(worker->drain_thread, NULL);
        assert(monotonic_ns() - started < 100000000ull);
        close(descriptors[0]);
        close(descriptors[1]);
        worker->vcodec_fd = -1;
        rk_encoder_destroy(worker);
    }
    adaptive_rate(ONEKVM_VIDEO_CODEC_H264);
    adaptive_rate(ONEKVM_VIDEO_CODEC_H265);
    adaptive_rate(ONEKVM_VIDEO_CODEC_AUTO);
    return 0;
}
