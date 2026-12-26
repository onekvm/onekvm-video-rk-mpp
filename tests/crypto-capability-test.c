/* SPDX-License-Identifier: MIT */

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Only emulate the read-only identification and the empty open/close probe.
 * The host never opens a camera or a crypto device. */
static const char *policy;
static const char compatible[] = "luckfox,pico-kvm\0luckfox,pico\0rockchip,rv1106";
static const char *dt = compatible;
static size_t dt_size = sizeof(compatible);
static const char *counter = "0\n";
static const char *missing;
static int fail_open, fail_close;
static atomic_int probes;

#ifndef ONEKVM_HAVE_ROCKIT
static char *test_getenv(const char *name)
{
    return strcmp(name, "ONEKVM_RK_MPP_H265_CE") == 0 ? (char *)policy : NULL;
}

static FILE *test_fopen(const char *path, const char *mode)
{
    if (strcmp(mode, "re") || (missing && strcmp(missing, path) == 0)) {
        return NULL;
    }
    if (strcmp(path, "/proc/device-tree/compatible") == 0) {
        return fmemopen((void *)dt, dt_size, "r");
    }
    if (!strcmp(path, "/sys/class/misc/onekvm-crypto-offload/ktls_cached_calls")
        || !strcmp(path, "/sys/class/misc/onekvm-crypto-offload/ktls_errors")
        || !strcmp(path, "/sys/class/misc/onekvm-crypto-offload/tx_errors")) {
        return fmemopen((void *)counter, strlen(counter), "r");
    }
    return NULL;
}
#endif

static int test_open(const char *name, int flags, ...)
{
    ++probes;
    if (fail_open || strcmp(name, "/dev/onekvm-crypto-offload")
        || flags != (O_RDWR | O_CLOEXEC)) {
        errno = ENODEV;
        return -1;
    }
    return 42;
}

static int test_close(int fd)
{
    if (fail_close || fd != 42) {
        errno = EIO;
        return -1;
    }
    return 0;
}

#define getenv test_getenv
#define fopen test_fopen
#define open test_open
#define close test_close
#include "../src/onekvm_crypto_backend.c"
#undef close
#undef open
#undef fopen
#undef getenv

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "line %d: %s\n", __LINE__, #test); return EXIT_FAILURE; \
} } while (0)

static void *query_backend(void *result)
{
    return onekvm_crypto_backend_query(1, result) == 0 ? NULL : result;
}

int main(int argc, char **argv)
{
    const void *table = &k_backend;
    CHECK(argc == 2);
    CHECK(onekvm_crypto_backend_query(1, NULL) == -EINVAL);
    CHECK(onekvm_crypto_backend_query(2, &table) == -EINVAL && table == NULL);
    CHECK(probes == 0);

    bool expected = false;
    if (!strcmp(argv[1], "default") || !strcmp(argv[1], "concurrent")) {
        expected = true;
    } else if (!strcmp(argv[1], "auto")) {
        policy = "auto";
        counter = "18446744073709551615\n";
        expected = true;
    } else if (!strcmp(argv[1], "off")) {
        policy = "off";
    } else if (!strcmp(argv[1], "unknown")) {
        policy = "force";
    } else if (!strcmp(argv[1], "board")) {
        static const char other[] = "luckfox,pico-bad\0luckfox,pico\0rockchip,rv1106";
        dt = other;
        dt_size = sizeof(other);
    } else if (!strcmp(argv[1], "soc")) {
        static const char other[] = "luckfox,pico-kvm\0luckfox,pico\0rockchip,rv1103";
        dt = other;
        dt_size = sizeof(other);
    } else if (!strcmp(argv[1], "truncated")) {
        --dt_size;
    } else if (!strcmp(argv[1], "extra-string")) {
        static const char extra[] = "luckfox,pico-kvm\0luckfox,pico\0rockchip,rv1106\0extra";
        dt = extra;
        dt_size = sizeof(extra);
    } else if (!strcmp(argv[1], "no-dt")) {
        missing = "/proc/device-tree/compatible";
    } else if (!strcmp(argv[1], "old-driver")) {
        missing = "/sys/class/misc/onekvm-crypto-offload/ktls_cached_calls";
    } else if (!strcmp(argv[1], "no-tls-errors")) {
        missing = "/sys/class/misc/onekvm-crypto-offload/ktls_errors";
    } else if (!strcmp(argv[1], "no-tx-errors")) {
        missing = "/sys/class/misc/onekvm-crypto-offload/tx_errors";
    } else if (!strcmp(argv[1], "partial")) {
        counter = "0";
    } else if (!strcmp(argv[1], "malformed")) {
        counter = "x\n";
    } else if (!strcmp(argv[1], "empty")) {
        counter = "";
    } else if (!strcmp(argv[1], "negative")) {
        counter = "-1\n";
    } else if (!strcmp(argv[1], "too-long")) {
        counter = "123456789012345678901\n";
    } else if (!strcmp(argv[1], "open")) {
        fail_open = 1;
    } else if (!strcmp(argv[1], "close")) {
        fail_close = 1;
    } else {
        return EXIT_FAILURE;
    }

#ifdef ONEKVM_HAVE_ROCKIT
    expected = false;
#endif
    if (!strcmp(argv[1], "concurrent")) {
        pthread_t threads[8];
        const void *results[8] = {0};
        for (size_t i = 0; i < 8; ++i) {
            CHECK(pthread_create(&threads[i], NULL, query_backend, &results[i]) == 0);
        }
        for (size_t i = 0; i < 8; ++i) {
            void *err;
            CHECK(pthread_join(threads[i], &err) == 0 && err == NULL);
            CHECK(results[i] == &k_backend);
        }
    }
    CHECK(onekvm_crypto_backend_query(1, &table) == 0 && table != NULL);
    const struct onekvm_crypto_backend_v1 *api = table;
    uint64_t flags = ONEKVM_CRYPTO_FEATURE_AES_GCM_TX | ONEKVM_CRYPTO_FEATURE_AES_GCM_TX_BATCH;
    if (expected) {
        flags |= ONEKVM_CRYPTO_FEATURE_CONCURRENT_H265_VIDEO;
    }
    CHECK(api->features == flags);
    CHECK(probes == (expected || fail_open || fail_close));

    /* Re-query cannot change policy or open a second device. */
    policy = expected ? "off" : "auto";
    int count = probes;
    CHECK(onekvm_crypto_backend_query(1, &table) == 0 && table == api);
    CHECK(api->features == flags && probes == count);
    /* The separate registration probe must still report device failures. */
    fail_open = 1;
    CHECK(api->probe(NULL, 0) == -ENODEV && api->features == flags);
    return EXIT_SUCCESS;
}
