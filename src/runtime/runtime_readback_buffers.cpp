#pragma GCC optimize ("no-exceptions")

#include "runtime_readback_buffers.h"
#include "runtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <atomic>

#define ABI __attribute__((sysv_abi))

namespace {

// Targeted function offsets in Ratchet & Clank PS4 v1.09 (eboot.bin)
// In Ghidra, base is 0x01000000. In loader image, base is 0x0.
// Offset in image = Ghidra Address - 0x01000000.
constexpr uintptr_t kOffset_Init      = 0x016e5a00;
constexpr uintptr_t kOffset_QueueCopy = 0x016e5b30;
constexpr uintptr_t kOffset_MapWait   = 0x016e5ce0;
constexpr uintptr_t kOffset_Unmap     = 0x016e5db0;

// Expected 6-byte prologues
const uint8_t kExpected_Init[6]      = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};
const uint8_t kExpected_QueueCopy[6] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};
const uint8_t kExpected_MapWait[6]   = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};
const uint8_t kExpected_Unmap[6]     = {0x55, 0x48, 0x89, 0xe5, 0x53, 0x50};

typedef uint8_t (ABI *Orig_Init_Fn)(void* self, int elem_size, int count, const char* name);
typedef uint8_t (ABI *Orig_QueueCopy_Fn)(void* self, void* src_gpu_buffer);
typedef uint8_t (ABI *Orig_MapWait_Fn)(void* self, void* result_out, char wait);
typedef void    (ABI *Orig_Unmap_Fn)(void* self);

Orig_Init_Fn      orig_Init      = nullptr;
Orig_QueueCopy_Fn orig_QueueCopy = nullptr;
Orig_MapWait_Fn   orig_MapWait   = nullptr;
Orig_Unmap_Fn     orig_Unmap     = nullptr;

struct TrackedBuffer {
    void* self{nullptr};
    char name[64]{};
    uint32_t elem_size{0};
    uint32_t count{0};
    uint32_t total_size{0};

    // Dedicated page-isolated guest memory slots (outside XMemGpu)
    void* slot_mem[2]{nullptr, nullptr};
    int write_slot{0};
    int read_slot{1};
    bool queued_in_cycle{false};
    bool mapped_in_cycle{false};
    bool has_completed_frame{false};
};

constexpr size_t kMaxTracked = 32;
TrackedBuffer g_tracked[kMaxTracked];
size_t g_num_tracked = 0;
std::atomic<bool> g_registration_lock{false};

constexpr size_t kSlotPageSize = 16384; // 16 KiB full page isolation
constexpr size_t kArenaSize = 1024 * 1024; // 1 MiB
constexpr size_t kMaxArenaPages = kArenaSize / kSlotPageSize; // 64 pages

uint8_t* g_isolated_arena = nullptr;
size_t g_allocated_pages = 0;

static void update_gnm_buffer_address(void* gnm_buf, void* new_addr, uint32_t size) {
    if (!gnm_buf || !new_addr) return;
    uint8_t* base = (uint8_t*)gnm_buf;

    // Update guest virtual address pointer stored at +0x10
    *(void**)(base + 0x10) = new_addr;

    // Update GNM hardware buffer descriptor stored at +0x18
    // Layout:
    //   word 0 (0x18): baseAddress[31:0]
    //   word 1 (0x1C): baseAddress[43:32] in bits [11:0]
    //   word 2 (0x20): numElements (size in bytes for raw data buffer)
    //   word 3 (0x24): format & flags
    uint32_t* hw_desc = (uint32_t*)(base + 0x18);
    uintptr_t addr = (uintptr_t)new_addr;
    hw_desc[0] = (uint32_t)addr;
    hw_desc[1] = (hw_desc[1] & ~0xfffU) | (uint32_t)((addr >> 32) & 0xfffU);
    if (size > 0) {
        hw_desc[2] = size;
    }
}

static inline TrackedBuffer* find_tracked_buffer(void* self) {
    size_t count = __atomic_load_n(&g_num_tracked, __ATOMIC_ACQUIRE);
    for (size_t i = 0; i < count; ++i) {
        if (g_tracked[i].self == self) {
            return &g_tracked[i];
        }
    }
    return nullptr;
}

static void register_tracked_buffer(void* self, int elem_size, int count, const char* name) {
    while (g_registration_lock.exchange(true, std::memory_order_acquire)) {
        // spin
    }

    // Check if already registered
    for (size_t i = 0; i < g_num_tracked; ++i) {
        if (g_tracked[i].self == self) {
            g_registration_lock.store(false, std::memory_order_release);
            return;
        }
    }

    if (g_num_tracked >= kMaxTracked) {
        fprintf(stderr, "[ReadbackShim] Warning: max tracked readback buffers reached (%zu)\n", kMaxTracked);
        g_registration_lock.store(false, std::memory_order_release);
        return;
    }

    // Allocate 1MB guest flexible arena if not already allocated
    if (!g_isolated_arena) {
        g_isolated_arena = (uint8_t*)runtime_memory_alloc_flexible_page(kArenaSize);
        if (!g_isolated_arena) {
            fprintf(stderr, "[ReadbackShim] Error: failed to allocate flexible guest memory arena!\n");
            g_registration_lock.store(false, std::memory_order_release);
            return;
        }
        printf("[ReadbackShim] Allocated dedicated 1MB isolated guest arena at %p\n", g_isolated_arena);
    }

    if (g_allocated_pages + 2 > kMaxArenaPages) {
        fprintf(stderr, "[ReadbackShim] Error: isolated arena exhausted (%zu / %zu pages)!\n",
                g_allocated_pages, kMaxArenaPages);
        g_registration_lock.store(false, std::memory_order_release);
        return;
    }

    TrackedBuffer* tb = &g_tracked[g_num_tracked];
    tb->self = self;
    if (name) {
        strncpy(tb->name, name, sizeof(tb->name) - 1);
    } else {
        snprintf(tb->name, sizeof(tb->name), "UnnamedReadback_%zu", g_num_tracked);
    }
    tb->elem_size = (uint32_t)elem_size;
    tb->count = (uint32_t)count;
    tb->total_size = tb->elem_size * tb->count;

    // Assign each slot its own isolated 16 KiB page
    tb->slot_mem[0] = g_isolated_arena + (g_allocated_pages++) * kSlotPageSize;
    tb->slot_mem[1] = g_isolated_arena + (g_allocated_pages++) * kSlotPageSize;
    tb->write_slot = 0;
    tb->read_slot = 1;
    tb->queued_in_cycle = false;
    tb->mapped_in_cycle = false;
    tb->has_completed_frame = false;

    // Zero-initialize both pages
    memset(tb->slot_mem[0], 0, kSlotPageSize);
    memset(tb->slot_mem[1], 0, kSlotPageSize);

    // Frame 0 cold-start sensible defaults:
    if (strstr(tb->name, "Adapted Lum")) {
        // 4 floats: current lum, adapted lum, exposure scale, pivot
        float* f0 = (float*)tb->slot_mem[0];
        float* f1 = (float*)tb->slot_mem[1];
        // 0.18f is standard 18% middle-gray luminance; exposure scale 1.0f
        f0[0] = 0.18f; f0[1] = 0.0f; f0[2] = 1.0f; f0[3] = 0.0f;
        f1[0] = 0.18f; f1[1] = 0.0f; f1[2] = 1.0f; f1[3] = 0.0f;
    } else if (strstr(tb->name, "SDSM")) {
        // Standard cascade depth partitions (6 cascades x 32 bytes)
        float* f0 = (float*)tb->slot_mem[0];
        float* f1 = (float*)tb->slot_mem[1];
        const float default_splits[6][2] = {
            {0.1f, 8.0f},
            {8.0f, 25.0f},
            {25.0f, 70.0f},
            {70.0f, 180.0f},
            {180.0f, 400.0f},
            {400.0f, 1200.0f}
        };
        for (int c = 0; c < 6; ++c) {
            float* p0 = &f0[c * 8];
            float* p1 = &f1[c * 8];
            // 8 floats: minX, minY, minZ, maxX, maxY, maxZ, scale, bias
            p0[0] = -100.0f; p0[1] = -100.0f; p0[2] = default_splits[c][0];
            p0[3] = 100.0f;  p0[4] = 100.0f;  p0[5] = default_splits[c][1];
            p0[6] = 1.0f;    p0[7] = 0.0f;

            p1[0] = -100.0f; p1[1] = -100.0f; p1[2] = default_splits[c][0];
            p1[3] = 100.0f;  p1[4] = 100.0f;  p1[5] = default_splits[c][1];
            p1[6] = 1.0f;    p1[7] = 0.0f;
        }
    }

    void* gnm_buf = *(void**)((uint8_t*)self + 0x10);
    if (gnm_buf) {
        // Point the GnmBuffer to write_slot for initial GPU write
        update_gnm_buffer_address(gnm_buf, tb->slot_mem[tb->write_slot], tb->total_size);
    }

    __atomic_store_n(&g_num_tracked, g_num_tracked + 1, __ATOMIC_RELEASE);
    g_registration_lock.store(false, std::memory_order_release);

    printf("[ReadbackShim] Registered buffer '%s' (%u bytes) -> Slot0=%p (Page %zu), Slot1=%p (Page %zu)\n",
           tb->name, tb->total_size, tb->slot_mem[0], g_allocated_pages - 2, tb->slot_mem[1], g_allocated_pages - 1);
}

// ---- Hook implementations ----

static uint8_t ABI Hook_ReadBackBuffer_Init(void* self, int elem_size, int count, const char* name) {
    uint8_t res = orig_Init(self, elem_size, count, name);
    if (res && self) {
        register_tracked_buffer(self, elem_size, count, name);
    }
    return res;
}

static uint8_t ABI Hook_ReadBackBuffer_QueueCopy(void* self, void* src_gpu_buffer) {
    if (!self || !src_gpu_buffer) return 0;
    TrackedBuffer* tb = find_tracked_buffer(self);
    if (!tb) {
        return orig_QueueCopy(self, src_gpu_buffer);
    }

    void* gnm_buf = *(void**)((uint8_t*)self + 0x10);
    if (gnm_buf) {
        // Redirect GPU write destination to write_slot
        update_gnm_buffer_address(gnm_buf, tb->slot_mem[tb->write_slot], tb->total_size);
    }

    uint8_t res = orig_QueueCopy(self, src_gpu_buffer);

    tb->queued_in_cycle = true;
    if (tb->mapped_in_cycle) {
        // Both operations in this cycle completed; flip slots for next frame
        tb->write_slot = 1 - tb->write_slot;
        tb->read_slot = 1 - tb->read_slot;
        tb->queued_in_cycle = false;
        tb->mapped_in_cycle = false;
        tb->has_completed_frame = true;
    }

    return res;
}

static uint8_t ABI Hook_ReadBackBuffer_MapWait(void* self, void* result_out, char wait) {
    if (!self) return 0;
    TrackedBuffer* tb = find_tracked_buffer(self);
    if (!tb) {
        return orig_MapWait(self, result_out, wait);
    }

    // LunaReadBackBuffer layout:
    // +0x00: uint32_t state (0=idle, 1=pending, 2=mapped)
    // +0x04: uint32_t elem_size
    // +0x08: uint32_t count
    uint32_t* self_u32 = (uint32_t*)self;
    if (self_u32[0] != 1) {
        return 0;
    }
    self_u32[0] = 2; // state = mapped

    // LunaReadBackResult layout:
    // +0x00: int elem_size
    // +0x04: int count
    // +0x08: void* mapped_ptr
    if (result_out) {
        uint32_t* res_u32 = (uint32_t*)result_out;
        res_u32[0] = self_u32[1];
        res_u32[1] = self_u32[2];
        *(void**)((uint8_t*)result_out + 8) = tb->slot_mem[tb->read_slot];
    }

    static uint32_t s_log_count = 0;
    uint32_t count = s_log_count++;
    if (count < 20 || (count % 300 == 0)) {
        float* f = (float*)tb->slot_mem[tb->read_slot];
        if (strstr(tb->name, "Adapted Lum")) {
            printf("[ReadbackShim] %s [#%u]: MapWait read_slot=%d (cur_lum=%.4f, ad_lum=%.4f, exp_scale=%.4f, pivot=%.4f), write_slot=%d\n",
                   tb->name, count, tb->read_slot, f[0], f[1], f[2], f[3], tb->write_slot);
        } else {
            printf("[ReadbackShim] %s [#%u]: MapWait read_slot=%d (f[0]=%.4f, f[2]=%.4f, f[3]=%.4f, f[5]=%.4f), write_slot=%d\n",
                   tb->name, count, tb->read_slot, f[0], f[2], f[3], f[5], tb->write_slot);
        }
        fflush(stdout);
    }

    tb->mapped_in_cycle = true;
    if (tb->queued_in_cycle) {
        // Both operations in this cycle completed; flip slots for next frame
        tb->write_slot = 1 - tb->write_slot;
        tb->read_slot = 1 - tb->read_slot;
        tb->queued_in_cycle = false;
        tb->mapped_in_cycle = false;
        tb->has_completed_frame = true;
    }

    // Zero wait! Data from frame N-1 is immediately available.
    return 1;
}

static void ABI Hook_ReadBackBuffer_Unmap(void* self) {
    if (!self) return;
    TrackedBuffer* tb = find_tracked_buffer(self);
    if (!tb) {
        orig_Unmap(self);
        return;
    }

    uint32_t* self_u32 = (uint32_t*)self;
    self_u32[0] = 0; // state = idle
}

static bool create_hook(unsigned char* target, const uint8_t* expected_prologue,
                        void* hook_fn, void** orig_trampoline,
                        uint8_t* tramp_buf, size_t* tramp_used, size_t tramp_cap) {
    if (memcmp(target, expected_prologue, 6) != 0) {
        fprintf(stderr, "[ReadbackShim] Warning: prologue mismatch at %p, expected: %02x %02x %02x %02x %02x %02x, got: %02x %02x %02x %02x %02x %02x\n",
                target, expected_prologue[0], expected_prologue[1], expected_prologue[2],
                expected_prologue[3], expected_prologue[4], expected_prologue[5],
                target[0], target[1], target[2], target[3], target[4], target[5]);
        return false;
    }

    // Need 16 bytes for relay + 24 bytes for trampoline = 40 bytes
    if (*tramp_used + 48 > tramp_cap) {
        fprintf(stderr, "[ReadbackShim] Error: trampoline buffer exhausted!\n");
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
        fprintf(stderr, "[ReadbackShim] Error: relay out of 32-bit jump range!\n");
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

void runtime_readback_buffers_init(void) {}

void runtime_readback_buffers_install(unsigned char* image, size_t size, void* tramp_buf, size_t tramp_cap) {
    if (!image || !tramp_buf) return;

    const char* env_disabled = getenv("RC_ISOLATE_BUFFER_READBACKS");
    if (env_disabled && env_disabled[0] == '0') {
        printf("[ReadbackShim] RC_ISOLATE_BUFFER_READBACKS=0: Readback buffer decoupling disabled.\n");
        return;
    }

    size_t tramp_used = 0;
    uint8_t* tramp_bytes = (uint8_t*)tramp_buf;

    printf("[ReadbackShim] Installing isolated N-1 readback hooks...\n");

    if (!create_hook(image + kOffset_Init, kExpected_Init,
                     (void*)Hook_ReadBackBuffer_Init, (void**)&orig_Init,
                     tramp_bytes, &tramp_used, tramp_cap)) {
        fprintf(stderr, "[ReadbackShim] Failed to hook ReadBackBuffer::Init\n");
        return;
    }

    if (!create_hook(image + kOffset_QueueCopy, kExpected_QueueCopy,
                     (void*)Hook_ReadBackBuffer_QueueCopy, (void**)&orig_QueueCopy,
                     tramp_bytes, &tramp_used, tramp_cap)) {
        fprintf(stderr, "[ReadbackShim] Failed to hook ReadBackBuffer::QueueCopy\n");
        return;
    }

    if (!create_hook(image + kOffset_MapWait, kExpected_MapWait,
                     (void*)Hook_ReadBackBuffer_MapWait, (void**)&orig_MapWait,
                     tramp_bytes, &tramp_used, tramp_cap)) {
        fprintf(stderr, "[ReadbackShim] Failed to hook ReadBackBuffer::MapWait\n");
        return;
    }

    if (!create_hook(image + kOffset_Unmap, kExpected_Unmap,
                     (void*)Hook_ReadBackBuffer_Unmap, (void**)&orig_Unmap,
                     tramp_bytes, &tramp_used, tramp_cap)) {
        fprintf(stderr, "[ReadbackShim] Failed to hook ReadBackBuffer::Unmap\n");
        return;
    }

    printf("[ReadbackShim] Successfully hooked all 4 ReadBackBuffer functions! (trampoline used: %zu / %zu bytes)\n",
           tramp_used, tramp_cap);
}

int runtime_readback_is_isolated(uintptr_t addr) {
    return g_isolated_arena &&
           addr >= (uintptr_t)g_isolated_arena &&
           addr < (uintptr_t)(g_isolated_arena + kArenaSize);
}

uint32_t runtime_readback_get_isolated_size(uintptr_t addr) {
    if (!g_isolated_arena || addr < (uintptr_t)g_isolated_arena ||
        addr >= (uintptr_t)(g_isolated_arena + kArenaSize)) {
        return 0;
    }
    size_t count = __atomic_load_n(&g_num_tracked, __ATOMIC_ACQUIRE);
    for (size_t i = 0; i < count; ++i) {
        if ((uintptr_t)g_tracked[i].slot_mem[0] == addr ||
            (uintptr_t)g_tracked[i].slot_mem[1] == addr) {
            return g_tracked[i].total_size;
        }
    }
    return 0;
}

} // extern "C"
