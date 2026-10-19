#include "trace_gpu.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "rcps4_resolve.h" // kImports for name -> any Ratchet NID

extern "C" {
uintptr_t bbgpu_resolve(const char* scoped_nid);
}

namespace rcps4::runtime {

namespace {

uintptr_t real_addr(const char* func) {
    for (unsigned i = 0; i < kImportCount; ++i) {
        if (!std::strcmp(kImports[i].name, func)) {
            return bbgpu_resolve(kImports[i].nid);
        }
    }
    return 0;
}

#ifndef ABI
#define ABI __attribute__((sysv_abi))
#endif

#define WRAP0(ret, name)                                   \
    static ret ABI w_##name() {                            \
        static uintptr_t f = 0;                            \
        if (!f) {                                          \
            f = real_addr(#name);                          \
        }                                                  \
        if (!f) {                                          \
            std::fprintf(stderr, "RC gpu %s: MISSING\n", #name); \
            return (ret)0x80d11000;                        \
        }                                                  \
        ret r = ((ret (ABI *)())f)();                      \
        std::fprintf(stderr, "RC gpu %s() = %d\n", #name, (int)r); \
        return r;                                          \
    }

#define WRAPN(ret, name, ARGS, FWD)                          \
    static ret ABI w_##name(ARGS) {                        \
        static uintptr_t f = 0;                            \
        if (!f) {                                          \
            f = real_addr(#name);                          \
        }                                                  \
        if (!f) {                                          \
            std::fprintf(stderr, "RC gpu %s: MISSING\n", #name); \
            return (ret)0x80d11000;                        \
        }                                                  \
        ret r = ((ret (ABI *)(ARGS))f)(FWD);                \
        std::fprintf(stderr, "RC gpu %s() = %d\n", #name, (int)r); \
        return r;                                          \
    }
#define A1 u64 a0
#define A2 u64 a0, u64 a1
#define A3 u64 a0, u64 a1, u64 a2
#define A4 u64 a0, u64 a1, u64 a2, u64 a3
#define A5 u64 a0, u64 a1, u64 a2, u64 a3, u64 a4
#define A6 u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5
#define A10 u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6, u64 a7, u64 a8, u64 a9
#define A12 u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6, u64 a7, u64 a8, u64 a9, u64 a10, u64 a11
#define F1 a0
#define F2 a0, a1
#define F3 a0, a1, a2
#define F4 a0, a1, a2, a3
#define F5 a0, a1, a2, a3, a4
#define F6 a0, a1, a2, a3, a4, a5
#define F10 a0, a1, a2, a3, a4, a5, a6, a7, a8, a9
#define F12 a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11

using u64 = uint64_t;
using i32 = int32_t;

// --- VideoOut ---
WRAPN(i32, sceVideoOutOpen, A4, F4)
WRAPN(i32, sceVideoOutRegisterBuffers, A5, F5)
WRAPN(i32, sceVideoOutGetResolutionStatus, A2, F2)
WRAPN(i32, sceVideoOutConfigureOutputMode_, A6, F6)
WRAPN(i32, sceVideoOutGetDeviceCapabilityInfo, A2, F2)
WRAPN(i32, sceVideoOutSubmitChangeBufferAttribute, A3, F3)
WRAPN(i32, sceVideoOutSubmitFlip, A4, F4)
// --- Gnm workloads / submit ---
WRAPN(i32, sceGnmMapComputeQueue, A5, F5)
WRAPN(i32, sceGnmMapComputeQueueWithPriority, A6, F6)
WRAPN(i32, sceGnmBeginWorkload, A2, F2)
WRAPN(i32, sceGnmEndWorkload, A1, F1)
WRAPN(i32, sceGnmCreateWorkloadStream, A2, F2)
WRAP0(i32, sceGnmDestroyWorkloadStream)
WRAPN(i32, sceGnmSubmitCommandBuffersForWorkload, A6, F6)
WRAPN(i32, sceGnmSubmitAndFlipCommandBuffersForWorkload, A10, F10)
WRAP0(i32, sceGnmRequestFlipAndSubmitDone)
WRAP0(i32, sceGnmRequestFlipAndSubmitDoneForWorkload)

struct Entry {
    const char* name;
    void* func;
};

const Entry kTable[] = {
    {"sceVideoOutOpen", (void*)&w_sceVideoOutOpen},
    {"sceVideoOutRegisterBuffers", (void*)&w_sceVideoOutRegisterBuffers},
    {"sceVideoOutGetResolutionStatus", (void*)&w_sceVideoOutGetResolutionStatus},
    {"sceVideoOutConfigureOutputMode_", (void*)&w_sceVideoOutConfigureOutputMode_},
    {"sceVideoOutGetDeviceCapabilityInfo", (void*)&w_sceVideoOutGetDeviceCapabilityInfo},
    {"sceVideoOutSubmitChangeBufferAttribute", (void*)&w_sceVideoOutSubmitChangeBufferAttribute},
    {"sceVideoOutSubmitFlip", (void*)&w_sceVideoOutSubmitFlip},
    {"sceGnmMapComputeQueue", (void*)&w_sceGnmMapComputeQueue},
    {"sceGnmMapComputeQueueWithPriority", (void*)&w_sceGnmMapComputeQueueWithPriority},
    {"sceGnmBeginWorkload", (void*)&w_sceGnmBeginWorkload},
    {"sceGnmEndWorkload", (void*)&w_sceGnmEndWorkload},
    {"sceGnmCreateWorkloadStream", (void*)&w_sceGnmCreateWorkloadStream},
    {"sceGnmDestroyWorkloadStream", (void*)&w_sceGnmDestroyWorkloadStream},
    {"sceGnmSubmitCommandBuffersForWorkload", (void*)&w_sceGnmSubmitCommandBuffersForWorkload},
    {"sceGnmSubmitAndFlipCommandBuffersForWorkload",
     (void*)&w_sceGnmSubmitAndFlipCommandBuffersForWorkload},
    {"sceGnmRequestFlipAndSubmitDone", (void*)&w_sceGnmRequestFlipAndSubmitDone},
    {"sceGnmRequestFlipAndSubmitDoneForWorkload",
     (void*)&w_sceGnmRequestFlipAndSubmitDoneForWorkload},
};

} // namespace

void* trace_wrap(const char* func) {
    for (const auto& e : kTable) {
        if (!std::strcmp(e.name, func)) {
            return e.func;
        }
    }
    return nullptr;
}

} // namespace rcps4::runtime
