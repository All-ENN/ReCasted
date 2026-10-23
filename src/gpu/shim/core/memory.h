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
    void CopySparseMemory(VAddr source, u8* dest, u64 size);
    bool TryWriteBacking(void* address, const void* data, u64 size);
    void ReadBacking(VAddr address, void* data, u64 size);
    void InvalidateMemory(VAddr address, u64 size);
    Vulkan::Rasterizer* GetRasterizer() const { return rasterizer; }

    class GuestCopyScope {
    public:
        explicit GuestCopyScope(MemoryManager*) {}
        ~GuestCopyScope() {}
        GuestCopyScope(const GuestCopyScope&) = delete;
        GuestCopyScope& operator=(const GuestCopyScope&) = delete;
    };

    static inline thread_local bool tls_in_guest_copy_scope = false;

    struct BackingSpan {
        const u8* ptr;
        u64 size;
    };

    u32 ResolveBackingSpans(VAddr virtual_addr, u64 size, BackingSpan* out, u32 max_spans,
                            bool open_push_window) {
        if (!max_spans || !size) return 0;
        uint64_t phys = 0;
        uintptr_t end = 0;
        if (runtime_memory_direct_phys(virtual_addr, &phys, &end)) {
            void* ptr = runtime_memory_backing_pointer(phys);
            if (ptr) {
                u64 span_size = std::min<u64>(size, end - virtual_addr);
                out[0] = BackingSpan{reinterpret_cast<const u8*>(ptr), span_size};
                return 1;
            }
        }
        return 0;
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
