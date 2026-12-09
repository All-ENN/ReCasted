#pragma GCC optimize ("no-exceptions")

#include "runtime_occlusion_static.h"
#include "runtime.h"
#include "gpu/rcgpu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <atomic>
#include <mutex>
#include <algorithm>

#define ABI __attribute__((sysv_abi))

namespace {

// Targeted function offsets in Ratchet & Clank PS4 v1.09 (eboot.bin)
// In Ghidra, base is 0x01000000. In loader image, base is 0x0.
// Offset in image = Ghidra Address - 0x01000000.
constexpr uintptr_t kOffset_OcclInit = 0x0175cab0;
constexpr uintptr_t kOffset_XMemFree = 0x0184b560;

// Expected 6-byte prologue of OcclusionBuffer::Init (push rbp; mov rbp, rsp; push r15)
const uint8_t kExpected_OcclInit[6] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};

typedef void (ABI *Orig_OcclInit_Fn)(void* self, int width, int height, void* p4, void* p5, int p6);
typedef void (ABI *XMemFree_Fn)(void* ptr);

Orig_OcclInit_Fn orig_OcclInit = nullptr;
XMemFree_Fn      g_xmem_free   = nullptr;

// 4 MiB dedicated static guest virtual memory arena
constexpr size_t kArenaSize = 4 * 1024 * 1024;
uint8_t* g_occlusion_arena = nullptr;
std::mutex g_occl_mutex;
std::atomic<bool> g_sync_fallback_applied{false};

static void fallback_to_sync_readbacks(const char* reason) {
    if (g_sync_fallback_applied.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    fprintf(stderr,
            "[OcclStatic] %s — switching linear texture readbacks to synchronous mode.\n",
            reason);
    fflush(stderr);
#ifdef _WIN32
    _putenv_s("RC_READBACK_LINEAR_ASYNC", "0");
#else
    setenv("RC_READBACK_LINEAR_ASYNC", "0", 1);
#endif
    rcgpu_disable_async_linear_readbacks();
}

// 3 Dedicated static slots:
// Slot 0: Occlusion Depth Readback Texture tex0 (+0x2e0, mapped CPU ptr at +0x2e8)
//         1 MiB (max surface 512x256x4 = 512 KiB)
// Slot 1: Occlusion Coverage Ping Texture tex1 (+0x2f8, view at +0x300)
//         512 KiB (max surface 256x128x4 = 128 KiB)
// Slot 2: Occlusion Coverage Pong Texture tex2 (+0x310, view at +0x318)
//         512 KiB (max surface 256x128x4 = 128 KiB)
void* g_slots[3] = {nullptr, nullptr, nullptr};
constexpr size_t g_slot_sizes[3] = {
    1024 * 1024,
    512 * 1024,
    512 * 1024
};

static bool init_arena_if_needed() {
    std::lock_guard<std::mutex> lock(g_occl_mutex);
    if (g_occlusion_arena) return true;
    g_occlusion_arena = (uint8_t*)runtime_memory_alloc_flexible_page(kArenaSize);
    if (!g_occlusion_arena) {
        fprintf(stderr, "[OcclStatic] Error: failed to allocate 4MB flexible guest memory arena!\n");
        return false;
    }
    g_slots[0] = g_occlusion_arena + 0x000000;
    g_slots[1] = g_occlusion_arena + 0x100000;
    g_slots[2] = g_occlusion_arena + 0x180000;
    memset(g_occlusion_arena, 0, kArenaSize);
    printf("[OcclStatic] Allocated dedicated 4MB static guest arena at %p\n", g_occlusion_arena);
    printf("[OcclStatic]   Slot 0 (Depth Readback tex0): %p (1024 KiB)\n", g_slots[0]);
    printf("[OcclStatic]   Slot 1 (Coverage Ping tex1):  %p (512 KiB)\n", g_slots[1]);
    printf("[OcclStatic]   Slot 2 (Coverage Pong tex2):  %p (512 KiB)\n", g_slots[2]);
    return true;
}

static void ABI Hook_OcclusionBuffer_Init(void* self, int width, int height, void* p4, void* p5, int p6) {
    if (!init_arena_if_needed()) {
        fallback_to_sync_readbacks("Failed to allocate static occlusion arena");
        orig_OcclInit(self, width, height, p4, p5, p6);
        return;
    }

    // Call original OcclusionBuffer::Init to initialize textures and engine descriptors
    orig_OcclInit(self, width, height, p4, p5, p6);

    if (!self) {
        fallback_to_sync_readbacks("OcclusionBuffer::Init called with null instance");
        return;
    }

    uint8_t* base = (uint8_t*)self;
    void** ptrs = (void**)self;

    // OcclusionBuffer layout (Luna Engine v1.09):
    // self[0x5c] (offset +0x2e0): tex0 (Depth downsample texture, format 0x29)
    // self[0x5d] (offset +0x2e8): cpu_ptr (CPU mapped pointer to tex0 backing store)
    // self[0x5f] (offset +0x2f8): tex1 (Occlusion Coverage Ping texture)
    // self[0x60] (offset +0x300): view1 (TextureView for tex1)
    // self[0x62] (offset +0x310): tex2 (Occlusion Coverage Pong texture)
    // self[0x63] (offset +0x318): view2 (TextureView for tex2)
    void* tex0  = ptrs[0x5c];
    void* tex1  = ptrs[0x5f];
    void* view1 = ptrs[0x60];
    void* tex2  = ptrs[0x62];
    void* view2 = ptrs[0x63];

    if (!tex0 || !tex1 || !tex2) {
        fprintf(stderr, "[OcclStatic] Warning: OcclusionBuffer textures not fully populated (tex0=%p, tex1=%p, tex2=%p)\n",
                tex0, tex1, tex2);
        fallback_to_sync_readbacks("OcclusionBuffer textures not populated");
        return;
    }

    uint64_t dims = *(uint64_t*)base;
    uint32_t w = (uint32_t)dims;
    uint32_t h = (uint32_t)(dims >> 32);

    uint64_t pingpong_dims = *(uint64_t*)(base + 8);
    uint32_t pw = (uint32_t)pingpong_dims;
    uint32_t ph = (uint32_t)(pingpong_dims >> 32);

    // 1. Swap tex0 (Depth readback texture) -> Slot 0
    {
        uint8_t* t0 = (uint8_t*)tex0;
        void* old_mem0 = *(void**)(t0 + 0x10);
        size_t copy_size0 = (size_t)w * (size_t)h * 4;
        if (copy_size0 > g_slot_sizes[0]) copy_size0 = g_slot_sizes[0];

        if (old_mem0 && old_mem0 != g_slots[0]) {
            if (copy_size0 > 0) {
                memcpy(g_slots[0], old_mem0, copy_size0);
            }
            if (g_xmem_free) {
                g_xmem_free(old_mem0);
            }
        }
        if (g_slot_sizes[0] > copy_size0) {
            memset((uint8_t*)g_slots[0] + copy_size0, 0, g_slot_sizes[0] - copy_size0);
        }

        // Set backing memory pointer in Texture
        *(void**)(t0 + 0x10) = g_slots[0];

        // Update GNM hardware descriptor baseAddress at tex + 0x18
        uint64_t* dwords0 = (uint64_t*)(t0 + 0x18);
        uint64_t shifted0 = ((uint64_t)(uintptr_t)g_slots[0]) >> 8;
        dwords0[0] = (dwords0[0] & ~0x3fffffffffULL) | (shifted0 & 0x3fffffffffULL);

        // Set Luna Engine non-freeing bit (destructor skips XMemFree on backing pointer)
        *(uint16_t*)(t0 + 0x0e) |= 1;

        // Point CPU-mapped pointer in OcclusionBuffer directly to Slot 0
        ptrs[0x5d] = g_slots[0];

        // Ensure the -1.0f progress float is initialized at the exact offset expected by the engine:
        // ((w * h - 1) * sizeof(float))
        if (w > 0 && h > 0) {
            size_t progress_offset = ((size_t)w * (size_t)h - 1) * sizeof(float);
            if (progress_offset + sizeof(float) <= g_slot_sizes[0]) {
                *(float*)((uint8_t*)g_slots[0] + progress_offset) = -1.0f;
            }
        }
    }

    // 2. Swap tex1 (Coverage Ping) -> Slot 1
    {
        uint8_t* t1 = (uint8_t*)tex1;
        void* old_mem1 = *(void**)(t1 + 0x10);
        size_t copy_size1 = (size_t)pw * (size_t)ph * 4;
        if (copy_size1 > g_slot_sizes[1]) copy_size1 = g_slot_sizes[1];

        if (old_mem1 && old_mem1 != g_slots[1]) {
            if (copy_size1 > 0) {
                memcpy(g_slots[1], old_mem1, copy_size1);
            }
            if (g_xmem_free) {
                g_xmem_free(old_mem1);
            }
        }
        if (g_slot_sizes[1] > copy_size1) {
            memset((uint8_t*)g_slots[1] + copy_size1, 0, g_slot_sizes[1] - copy_size1);
        }

        *(void**)(t1 + 0x10) = g_slots[1];
        uint64_t* dwords1 = (uint64_t*)(t1 + 0x18);
        uint64_t shifted1 = ((uint64_t)(uintptr_t)g_slots[1]) >> 8;
        dwords1[0] = (dwords1[0] & ~0x3fffffffffULL) | (shifted1 & 0x3fffffffffULL);
        *(uint16_t*)(t1 + 0x0e) |= 1;

        // Update view1 descriptor at view + 0x38
        if (view1) {
            uint8_t* v1 = (uint8_t*)view1;
            uint64_t* vdwords1 = (uint64_t*)(v1 + 0x38);
            vdwords1[0] = (vdwords1[0] & ~0x3fffffffffULL) | (shifted1 & 0x3fffffffffULL);
        }
    }

    // 3. Swap tex2 (Coverage Pong) -> Slot 2
    {
        uint8_t* t2 = (uint8_t*)tex2;
        void* old_mem2 = *(void**)(t2 + 0x10);
        size_t copy_size2 = (size_t)pw * (size_t)ph * 4;
        if (copy_size2 > g_slot_sizes[2]) copy_size2 = g_slot_sizes[2];

        if (old_mem2 && old_mem2 != g_slots[2]) {
            if (copy_size2 > 0) {
                memcpy(g_slots[2], old_mem2, copy_size2);
            }
            if (g_xmem_free) {
                g_xmem_free(old_mem2);
            }
        }
        if (g_slot_sizes[2] > copy_size2) {
            memset((uint8_t*)g_slots[2] + copy_size2, 0, g_slot_sizes[2] - copy_size2);
        }

        *(void**)(t2 + 0x10) = g_slots[2];
        uint64_t* dwords2 = (uint64_t*)(t2 + 0x18);
        uint64_t shifted2 = ((uint64_t)(uintptr_t)g_slots[2]) >> 8;
        dwords2[0] = (dwords2[0] & ~0x3fffffffffULL) | (shifted2 & 0x3fffffffffULL);
        *(uint16_t*)(t2 + 0x0e) |= 1;

        // Update view2 descriptor at view + 0x38
        if (view2) {
            uint8_t* v2 = (uint8_t*)view2;
            uint64_t* vdwords2 = (uint64_t*)(v2 + 0x38);
            vdwords2[0] = (vdwords2[0] & ~0x3fffffffffULL) | (shifted2 & 0x3fffffffffULL);
        }
    }

    printf("[OcclStatic] OcclusionBuffer::Init swapped to static slots:\n");
    printf("[OcclStatic]   tex0: %p -> backing %p (Slot 0, %ux%u), cpu_ptr: %p (-1.0f initialized)\n",
           tex0, g_slots[0], w, h, ptrs[0x5d]);
    printf("[OcclStatic]   tex1: %p (view: %p) -> backing %p (Slot 1, %ux%u)\n",
           tex1, view1, g_slots[1], pw, ph);
    printf("[OcclStatic]   tex2: %p (view: %p) -> backing %p (Slot 2, %ux%u)\n",
           tex2, view2, g_slots[2], pw, ph);
    fflush(stdout);
}

static bool create_hook(unsigned char* target, const uint8_t* expected_prologue,
                        void* hook_fn, void** orig_trampoline,
                        uint8_t* tramp_buf, size_t* tramp_used, size_t tramp_cap) {
    if (memcmp(target, expected_prologue, 6) != 0) {
        fprintf(stderr, "[OcclStatic] Warning: prologue mismatch at %p, expected: %02x %02x %02x %02x %02x %02x, got: %02x %02x %02x %02x %02x %02x\n",
                target, expected_prologue[0], expected_prologue[1], expected_prologue[2],
                expected_prologue[3], expected_prologue[4], expected_prologue[5],
                target[0], target[1], target[2], target[3], target[4], target[5]);
        return false;
    }

    if (*tramp_used + 48 > tramp_cap) {
        fprintf(stderr, "[OcclStatic] Error: trampoline buffer exhausted!\n");
        return false;
    }

    // 1. Near Relay in tramp_buf:
    //    jmp qword ptr [rip + 0] (FF 25 00 00 00 00)
    //    <64-bit absolute hook_fn>
    uint8_t* relay = tramp_buf + *tramp_used;
    *tramp_used += 16;
    relay[0] = 0xff; relay[1] = 0x25;
    relay[2] = 0x00; relay[3] = 0x00; relay[4] = 0x00; relay[5] = 0x00;
    *(uint64_t*)(relay + 6) = (uint64_t)(uintptr_t)hook_fn;

    // 2. Trampoline for calling original function:
    //    <saved 6 bytes>
    //    jmp qword ptr [rip + 0] (FF 25 00 00 00 00)
    //    <64-bit absolute target + 6>
    uint8_t* tramp = tramp_buf + *tramp_used;
    *tramp_used += 24;
    memcpy(tramp, expected_prologue, 6);
    tramp[6]  = 0xff; tramp[7]  = 0x25;
    tramp[8]  = 0x00; tramp[9]  = 0x00; tramp[10] = 0x00; tramp[11] = 0x00;
    *(uint64_t*)(tramp + 12) = (uint64_t)(uintptr_t)(target + 6);
    *orig_trampoline = (void*)tramp;

    // 3. Patch target function entry:
    //    jmp rel32 to relay (E9 rel32) + nop (90)
    int64_t rel64 = (int64_t)(uintptr_t)relay - (int64_t)(uintptr_t)(target + 5);
    if (rel64 < -0x7fffffffLL || rel64 > 0x7fffffffLL) {
        fprintf(stderr, "[OcclStatic] Error: relay out of 32-bit jump range!\n");
        return false;
    }

    target[0] = 0xe9;
    int32_t rel32 = (int32_t)rel64;
    memcpy(target + 1, &rel32, 4);
    target[5] = 0x90; // NOP for 6th byte

    return true;
}

} // namespace

extern "C" {

void runtime_occlusion_static_init(void) {}

void runtime_occlusion_static_install(unsigned char* image, size_t size, void* tramp_buf, size_t tramp_cap) {
    const char* env_disabled = getenv("RC_ISOLATE_OCCLUSION_STATIC");
    if (env_disabled && env_disabled[0] == '0') {
        printf("[OcclStatic] RC_ISOLATE_OCCLUSION_STATIC=0: Hi-Z static occlusion isolation disabled.\n");
        return;
    }

    if (!image || !tramp_buf) {
        fallback_to_sync_readbacks("Missing guest image or trampoline buffer");
        return;
    }

    if (size < kOffset_OcclInit + sizeof(kExpected_OcclInit) || size <= kOffset_XMemFree) {
        fprintf(stderr, "[OcclStatic] Image size (0x%zx) is too small for OcclusionBuffer::Init hook\n", size);
        fallback_to_sync_readbacks("Guest image too small for OcclusionBuffer::Init hook");
        return;
    }

    size_t tramp_used = 0;
    uint8_t* tramp_bytes = (uint8_t*)tramp_buf;

    g_xmem_free = (XMemFree_Fn)(image + kOffset_XMemFree);

    printf("[OcclStatic] Installing Hi-Z static occlusion texture isolation hooks...\n");

    if (!create_hook(image + kOffset_OcclInit, kExpected_OcclInit,
                     (void*)Hook_OcclusionBuffer_Init, (void**)&orig_OcclInit,
                     tramp_bytes, &tramp_used, tramp_cap)) {
        fprintf(stderr, "[OcclStatic] Failed to hook OcclusionBuffer::Init (0x%zx)\n", kOffset_OcclInit);
        fallback_to_sync_readbacks("Failed to hook OcclusionBuffer::Init");
        return;
    }

    printf("[OcclStatic] Successfully hooked OcclusionBuffer::Init! (trampoline used: %zu / %zu bytes)\n",
           tramp_used, tramp_cap);
}

int runtime_texture_is_isolated_occlusion(uintptr_t addr) {
    return g_occlusion_arena &&
           addr >= (uintptr_t)g_occlusion_arena &&
           addr < (uintptr_t)(g_occlusion_arena + kArenaSize);
}

uint32_t runtime_texture_get_isolated_occlusion_size(uintptr_t addr) {
    if (!g_occlusion_arena || addr < (uintptr_t)g_occlusion_arena ||
        addr >= (uintptr_t)(g_occlusion_arena + kArenaSize)) {
        return 0;
    }
    uintptr_t rel = addr - (uintptr_t)g_occlusion_arena;
    if (rel < 0x100000) {
        return 1024 * 1024;
    } else if (rel < 0x180000) {
        return 512 * 1024;
    } else {
        return 512 * 1024;
    }
}

} // extern "C"
