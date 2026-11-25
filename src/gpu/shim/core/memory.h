#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <optional>
#include "common/types.h"
#include "common/singleton.h"
#include "core/address_space.h"

extern "C" {
int runtime_memory_direct_phys(uintptr_t address, uint64_t *phys, uintptr_t *end);
void* runtime_memory_backing_pointer(uint64_t phys);
void runtime_memory_copy_lock(void);
void runtime_memory_copy_unlock(void);
}

namespace Vulkan { class Rasterizer; }

namespace Core {

class MemoryManager {
public:
    void SetRasterizer(Vulkan::Rasterizer* rasterizer_);
    AddressSpace& GetAddressSpace() { return impl; }
    bool IsValidGpuMapping(VAddr virtual_addr, u64 size = 0) {
        return virtual_addr + size < 0x100'0000'0000ULL;
    }
    bool IsValidMapping(VAddr virtual_addr, u64 size = 0) {
        return IsValidGpuMapping(virtual_addr, size);
    }
    u64 ClampRangeSize(VAddr virtual_addr, u64 size);
    u64 ClampRangeAndResolve(VAddr virtual_addr, u64 size, const void*& out_backing) noexcept;
    void CopySparseMemory(VAddr source, u8* dest, u64 size);
    bool TryWriteBacking(void* address, const void* data, u64 size);
    void ReadBacking(VAddr address, void* data, u64 size);
    void InvalidateMemory(VAddr address, u64 size);
    Vulkan::Rasterizer* GetRasterizer() const { return rasterizer; }

    static void RegisterGpuThread() noexcept {
#if defined(_WIN32) && defined(__x86_64__)
        gpu_thread_token_.store(CurrentThreadToken(), std::memory_order_relaxed);
#else
        tls_is_gpu_thread_ = true;
#endif
    }

    [[nodiscard]] static bool OnGpuThreadFast() noexcept {
#if defined(_WIN32) && defined(__x86_64__)
        const uintptr_t tok = gpu_thread_token_.load(std::memory_order_relaxed);
        return tok != 0 && CurrentThreadToken() == tok;
#else
        return tls_is_gpu_thread_;
#endif
    }

    [[nodiscard]] static bool InGuestCopyScope() noexcept {
        if (OnGpuThreadFast()) [[likely]] {
            return gpu_in_guest_copy_scope_;
        }
        return ReadTlsGuestCopyScope();
    }

    class GuestCopyScope {
    public:
        explicit GuestCopyScope(MemoryManager*) noexcept
            : on_gpu_{OnGpuThreadFast()} {
            if (on_gpu_) [[likely]] {
                was_active_ = gpu_in_guest_copy_scope_;
                if (!was_active_) {
                    runtime_memory_copy_lock();
                    gpu_in_guest_copy_scope_ = true;
                }
            } else {
                was_active_ = EnterTlsGuestCopyScope();
            }
        }
        ~GuestCopyScope() noexcept {
            if (!was_active_) {
                if (on_gpu_) [[likely]] {
                    gpu_in_guest_copy_scope_ = false;
                    runtime_memory_copy_unlock();
                } else {
                    LeaveTlsGuestCopyScope();
                }
            }
        }
        GuestCopyScope(const GuestCopyScope&) = delete;
        GuestCopyScope& operator=(const GuestCopyScope&) = delete;

    private:
        bool on_gpu_{};
        bool was_active_{};
    };

    class PauseGuestCopyScope {
    public:
        explicit PauseGuestCopyScope() noexcept : on_gpu_{OnGpuThreadFast()} {
            if (on_gpu_) [[likely]] {
                was_active_ = gpu_in_guest_copy_scope_;
                if (was_active_) {
                    gpu_in_guest_copy_scope_ = false;
                    runtime_memory_copy_unlock();
                }
            } else {
                was_active_ = SuspendTlsGuestCopyScope();
            }
        }
        ~PauseGuestCopyScope() noexcept {
            if (was_active_) {
                if (on_gpu_) [[likely]] {
                    runtime_memory_copy_lock();
                    gpu_in_guest_copy_scope_ = true;
                } else {
                    ResumeTlsGuestCopyScope();
                }
            }
        }
        PauseGuestCopyScope(const PauseGuestCopyScope&) = delete;
        PauseGuestCopyScope& operator=(const PauseGuestCopyScope&) = delete;

    private:
        bool on_gpu_{};
        bool was_active_{};
    };

    [[gnu::noinline]] static bool ReadTlsGuestCopyScope() noexcept {
        return tls_in_guest_copy_scope;
    }
    [[gnu::noinline]] static bool EnterTlsGuestCopyScope() noexcept {
        const bool was = tls_in_guest_copy_scope;
        if (!was) {
            runtime_memory_copy_lock();
            tls_in_guest_copy_scope = true;
        }
        return was;
    }
    [[gnu::noinline]] static void LeaveTlsGuestCopyScope() noexcept {
        tls_in_guest_copy_scope = false;
        runtime_memory_copy_unlock();
    }
    [[gnu::noinline]] static bool SuspendTlsGuestCopyScope() noexcept {
        const bool was = tls_in_guest_copy_scope;
        if (was) {
            tls_in_guest_copy_scope = false;
            runtime_memory_copy_unlock();
        }
        return was;
    }
    [[gnu::noinline]] static void ResumeTlsGuestCopyScope() noexcept {
        runtime_memory_copy_lock();
        tls_in_guest_copy_scope = true;
    }

#if defined(_WIN32) && defined(__x86_64__)
    static inline uintptr_t CurrentThreadToken() noexcept {
        uintptr_t teb;
        __asm__("movq %%gs:0x30, %0" : "=r"(teb));
        return teb;
    }
    static inline std::atomic<uintptr_t> gpu_thread_token_{0};
#else
    static inline thread_local bool tls_is_gpu_thread_ = false;
#endif
    static inline bool gpu_in_guest_copy_scope_ = false;
    static inline thread_local bool tls_in_guest_copy_scope = false;

    struct BackingSpan {
        const u8* ptr;
        u64 size;
    };

    u32 ResolveBackingSpans(VAddr virtual_addr, u64 size, BackingSpan* out, u32 max_spans,
                            bool open_push_window) {
        (void)open_push_window;
        if (!max_spans || !size) return 0;
        u32 count = 0;
        u64 rem = size;
        VAddr at = virtual_addr;
        while (rem > 0) {
            if (count >= max_spans) return 0;
            uint64_t phys = 0;
            uintptr_t end = 0;
            if (!runtime_memory_direct_phys(at, &phys, &end) || end <= at) {
                return 0;
            }
            void* ptr = runtime_memory_backing_pointer(phys);
            if (!ptr) return 0;
            const u64 span_size = std::min<u64>(rem, end - at);
            out[count++] = BackingSpan{reinterpret_cast<const u8*>(ptr), span_size};
            at += span_size;
            rem -= span_size;
        }
        return count;
    }

    static inline void (*s_unmap_drain)() = nullptr;
    static void RegisterUnmapDrain(void (*drain)()) { s_unmap_drain = drain; }
    static void DrainUnmap() { if (s_unmap_drain) s_unmap_drain(); }
    static void EndBackingPush() {}

    struct BackingWriteStats {
        u64 calls{0};
        u64 hits{0};
        u64 hit_bytes{0};
        u64 miss_bytes{0};
        u64 multi{0};
    };
    static BackingWriteStats DrainBackingWriteStats() { return {}; }

private:
    AddressSpace impl;
    Vulkan::Rasterizer* rasterizer{};
};

using Memory = Common::Singleton<MemoryManager>;

} // namespace Core
