#include "playgo.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

extern "C" {
int64_t runtime_file_open(const char* path, int flags, int mode);
int64_t runtime_file_close(int fd);
int64_t runtime_file_read(int fd, void* buffer, uint64_t size);
}

namespace rcps4::runtime {

namespace {

constexpr int32_t kBase = (int32_t)0x80B20000;
constexpr int32_t kBadHandle = kBase | 9;
constexpr int32_t kBadPointer = kBase | 10;
constexpr int32_t kBadSize = kBase | 11;
constexpr int32_t kBadChunk = kBase | 12;
constexpr int32_t kBadLocus = kBase | 16;

int chunk_count() {
    static int cached = -1;
    if (cached >= 0) {
        return cached;
    }
    cached = 71; // manifest default (scenario 0: chunks 0-70)
    int64_t fd = runtime_file_open("/app0/sce_sys/playgo-chunk.dat", 0, 0);
    if (fd >= 0) {
        unsigned char header[12] = {0};
        if (runtime_file_read((int)fd, header, sizeof(header)) == sizeof(header)) {
            int n = header[10] | (header[11] << 8);
            if (n > 0 && n < 10000) {
                cached = n;
            }
        }
        runtime_file_close((int)fd);
    }
    return cached;
}

int32_t check_ids(const uint16_t* ids, uint32_t n) {
    if (!ids) {
        return kBadPointer;
    }
    if (!n) {
        return kBadSize;
    }
    int count = chunk_count();
    for (uint32_t i = 0; i < n; ++i) {
        if (ids[i] >= count) {
            return kBadChunk;
        }
    }
    return 0;
}

} // namespace

int32_t ABI playgo_close(uint32_t handle) {
    (void)handle; // stateless: nothing held
    return 0;
}

int32_t ABI playgo_get_eta(uint32_t handle, const uint16_t* ids, uint32_t n,
                           int64_t* eta) {
    (void)handle;
    if (!eta) {
        return kBadPointer;
    }
    int32_t r = check_ids(ids, n);
    if (r) {
        return r;
    }
    *eta = 0; // all local, nothing to wait for
    return 0;
}

int32_t ABI playgo_get_progress(uint32_t handle, const uint16_t* ids, uint32_t n,
                                PlayGoProgress* out) {
    (void)handle;
    if (!out) {
        return kBadPointer;
    }
    int32_t r = check_ids(ids, n);
    if (r) {
        return r;
    }
    out->progress_size = 1;
    out->total_size = 1; // fully installed: progress >= total always holds
    const char* e = getenv("RC_TRACE_STUB"); // same gate as stub call logging
    if (e && e[0] == '1') {
        fprintf(stderr, "RC stub playgo_get_progress n=%u from guest %p\n", n,
                __builtin_return_address(0));
    }
    return 0;
}

int32_t ABI playgo_prefetch(uint32_t handle, const uint16_t* ids, uint32_t n,
                            int8_t locus) {
    (void)handle;
    int32_t r = check_ids(ids, n);
    if (r) {
        return r;
    }
    if (locus != 0 && locus != 2 && locus != 3) {
        return kBadLocus;
    }
    return 0; // local disk needs no prefetch
}

int32_t ABI playgo_terminate() {
    return 0;
}

} // namespace rcps4::runtime
