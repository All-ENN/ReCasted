// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "common/assert.h"
#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {
class Instance;
class Scheduler;
} // namespace Vulkan

VK_DEFINE_HANDLE(VmaAllocation)
VK_DEFINE_HANDLE(VmaAllocator)

struct VmaAllocationInfo;

namespace VideoCore {

/// Hints and requirements for the backing memory type of a commit
enum class MemoryType : u8 {
    DeviceLocal,  ///< Requests device local buffer.
    HostUncached, ///< Requires a host visible memory type optimized for CPU to GPU uploads
    HostCached,   ///< Requires a host visible memory type optimized for GPU to CPU readbacks
    Stream,       ///< Requests device local host visible buffer, falling back host memory.
    Sparse,       ///< Requires an unbacked sparse resident buffer.
};

constexpr vk::BufferUsageFlags ReadFlags =
    vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eUniformBuffer |
    vk::BufferUsageFlagBits::eIndexBuffer | vk::BufferUsageFlagBits::eVertexBuffer |
    vk::BufferUsageFlagBits::eIndirectBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress;

constexpr vk::BufferUsageFlags AllFlags =
    ReadFlags | vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eStorageBuffer;

struct UniqueBuffer {
    explicit UniqueBuffer(vk::Device device, VmaAllocator allocator);
    ~UniqueBuffer();

    UniqueBuffer(const UniqueBuffer&) = delete;
    UniqueBuffer& operator=(const UniqueBuffer&) = delete;

    UniqueBuffer(UniqueBuffer&& other) noexcept
        : device{other.device}, buffer{std::exchange(other.buffer, VK_NULL_HANDLE)},
          bda_addr{std::exchange(other.bda_addr, 0)},
          allocator{std::exchange(other.allocator, VK_NULL_HANDLE)},
          allocation{std::exchange(other.allocation, VK_NULL_HANDLE)} {}

    UniqueBuffer& operator=(UniqueBuffer&& other) noexcept {
        if (this != &other) {
            Destroy();
            device = other.device;
            buffer = std::exchange(other.buffer, VK_NULL_HANDLE);
            bda_addr = std::exchange(other.bda_addr, 0);
            allocator = std::exchange(other.allocator, VK_NULL_HANDLE);
            allocation = std::exchange(other.allocation, VK_NULL_HANDLE);
        }
        return *this;
    }

    void Create(vk::BufferCreateInfo& buffer_ci, MemoryType mem_type,
                VmaAllocationInfo* out_alloc_info, bool prefer_host_stream = false);

    void Destroy();

    vk::Device device;
    vk::Buffer buffer{};
    vk::DeviceAddress bda_addr{};
    VmaAllocator allocator;
    VmaAllocation allocation{};
};

struct Buffer {
    explicit Buffer(const Vulkan::Instance& instance, VAddr cpu_addr_, u64 size_bytes_,
                    MemoryType mem_type, std::string_view debug_name = "");

    Buffer& operator=(const Buffer&) = delete;
    Buffer(const Buffer&) = delete;

    Buffer& operator=(Buffer&&) = default;
    Buffer(Buffer&&) = default;

    [[nodiscard]] bool IsInBounds(VAddr addr, u64 size) const noexcept {
        return addr >= cpu_addr && addr + size <= cpu_addr + SizeBytes();
    }

    [[nodiscard]] VAddr CpuAddr() const noexcept {
        return cpu_addr;
    }

    [[nodiscard]] u64 Offset(VAddr other_cpu_addr) const noexcept {
        return other_cpu_addr - cpu_addr;
    }

    size_t SizeBytes() const {
        return size_bytes;
    }

    vk::Buffer Handle() const noexcept {
        return buffer.buffer;
    }

    vk::DeviceAddress BufferDeviceAddress() const noexcept {
        ASSERT_MSG(buffer.bda_addr != 0, "Can't get BDA from a non BDA buffer");
        return buffer.bda_addr;
    }

    /// Makes host writes in provided range visible to the device.
    void Flush(u64 offset, u64 size);

    /// Makes device writes in provided range visible to the host.
    void Invalidate(u64 offset, u64 size);

    VAddr cpu_addr = 0;
    size_t size_bytes = 0;
    std::span<u8> mapped_data{};
    bool is_coherent{};
    bool is_stream_buffer{};
    MemoryType mem_type{MemoryType::DeviceLocal};
    UniqueBuffer buffer;
    mutable u64 rt_bar_gen{0};
    mutable u32 rt_bar_idx{0};
    mutable u64 rt_write_gen{0};
};

struct StreamBuffer : public Buffer {
    explicit StreamBuffer(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
                          MemoryType mem_type, u64 size_bytes);

    /// Reserves a region of memory from the stream buffer. Must be followed by Commit().
    std::pair<u8*, u64> Map(u64 size, u64 alignment = 0, bool allow_wait = true);

    /// Ensures that reserved bytes of memory are available to the GPU.
    void Commit();

    /// Reserves and commits a region in one step.
    std::optional<u64> Reserve(u64 size, u64 alignment = 0, bool allow_wait = true);

    /// Fast inline map+commit for coherent power-of-2 aligned allocations that neither wrap
    /// past wait_bound nor start a new scheduler watch tick. Returns false to fall back to Map/Commit.
    bool TryFastReserveCommitPow2(u64 size, u64 pow2_alignment, u64 tick, u8*& out_data,
                                  u64& out_offset) noexcept {
        if (!is_coherent || mapped_data.empty()) {
            return false;
        }
        const u64 aligned = pow2_alignment > 1
                                ? ((offset + (pow2_alignment - 1)) & ~(pow2_alignment - 1))
                                : offset;
        const u64 new_end = aligned + size;
        if (new_end > size_bytes || (invalidation_mark && new_end > wait_bound) ||
            current_watch_cursor == 0 || current_watches[current_watch_cursor - 1].tick != tick) {
            return false;
        }
        out_offset = aligned;
        out_data = mapped_data.data() + aligned;
        offset = new_end;
        mapped_size = size;
        last_tick = tick;
        current_watches[current_watch_cursor - 1].upper_bound = new_end;
        return true;
    }

    /// Tick of the most recent commit into this buffer, 0 if never used.
    [[nodiscard]] u64 LastTick() const noexcept {
        return last_tick;
    }

    /// Monotonically incremented whenever the stream ring wraps back to offset 0.
    [[nodiscard]] u64 WrapEpoch() const noexcept {
        return wrap_epoch_;
    }

    /// Maps and commits a memory region with user provided data
    u64 Copy(auto src, size_t size, size_t alignment = 0) {
        const auto [data, offset] = Map(size, alignment);
        ASSERT_MSG(data, "Failed to copy {:#x} bytes", size);
        std::memcpy(data, reinterpret_cast<const void*>(src), size);
        Commit();
        return offset;
    }

    /// Maps and commits via the lockless power-of-2 inline fast path when possible.
    u64 Copy(auto src, size_t size, size_t alignment, u64 tick) {
        u8* data = nullptr;
        u64 out_offset = 0;
        const u64 pow2_align = alignment ? alignment : 1;
        if ((pow2_align & (pow2_align - 1)) == 0 &&
            TryFastReserveCommitPow2(size, pow2_align, tick, data, out_offset)) {
            std::memcpy(data, reinterpret_cast<const void*>(src), size);
            return out_offset;
        }
        return Copy(src, size, alignment);
    }

private:
    struct Watch {
        u64 tick{};
        u64 upper_bound{};
    };

    /// Aligns, wraps if needed and waits for the GPU. On success mapped_size is set and the
    /// region starts at offset.
    bool PrepareMap(u64 size, u64 alignment, bool allow_wait);

    /// Advances offset past the mapped region and records the current tick for it.
    void AdvanceAndWatch();

    /// Increases the amount of watches available.
    void ReserveWatches(std::vector<Watch>& watches, std::size_t grow_size);

    /// Waits pending watches until requested upper bound.
    bool WaitPendingOperations(u64 requested_upper_bound, bool allow_wait);

private:
    Vulkan::Scheduler& scheduler;
    vk::DeviceSize non_coherent_atom_size{};
    u64 offset{};
    u64 mapped_size{};
    u64 last_tick{};
    std::vector<Watch> current_watches;
    std::size_t current_watch_cursor{};
    std::optional<size_t> invalidation_mark;
    std::vector<Watch> previous_watches;
    std::size_t wait_cursor{};
    u64 wait_bound{};
    u64 wrap_epoch_{1};
};

/// Chunked lock-free staging ring owned by CP-Front for pre-copying small read-only buffers.
/// CP-Front bumps chunk_cursor_ sequentially with zero atomics per allocation; chunk retirement
/// is tracked per 16 MiB chunk by CP-Cache on Scheduler flushes.
class FrontStreamBuffer : public Buffer {
public:
    static constexpr u64 kChunkCount = 16;
    static constexpr u64 kChunkSize = 16_MB;
    static constexpr u64 kTotalSize = kChunkCount * kChunkSize;

    struct Allocation {
        u8* dst;
        u64 offset;
        u64 chunk_seq;
    };

    explicit FrontStreamBuffer(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler);

    [[nodiscard]] u64 UniformAlignment() const noexcept {
        return min_align_;
    }

    [[nodiscard]] bool TryReserveFast(u64 size, u64 alignment, Allocation& out) noexcept {
        const u64 align = alignment > min_align_ ? alignment : min_align_;
        const u64 aligned = (chunk_cursor_ + align - 1) & ~(align - 1);
        if (aligned + size <= kChunkSize) [[likely]] {
            chunk_cursor_ = aligned + size;
            const u64 offset = chunk_base_ + aligned;
            out = {mapped_data.data() + offset, offset, active_chunk_seq_};
            return true;
        }
        return false;
    }

    void AdvanceAndReserve(u64 size, u64 alignment, Allocation& out,
                           void (*before_wait_cb)(void*), void (*seal_cb)(void*, u64),
                           void (*wake_cache_cb)(void*), void* ctx);

    void Reserve(u64 size, u64 alignment, Allocation& out, void (*before_wait_cb)(void*),
                 void (*seal_cb)(void*, u64), void (*wake_cache_cb)(void*), void* ctx) {
        if (TryReserveFast(size, alignment, out)) [[likely]] {
            return;
        }
        AdvanceAndReserve(size, alignment, out, before_wait_cb, seal_cb, wake_cache_cb, ctx);
    }

    void FlushPendingNonCoherent() {
        if (!is_coherent && chunk_cursor_ > dirty_start_) {
            Flush(chunk_base_ + dirty_start_, chunk_cursor_ - dirty_start_);
            dirty_start_ = chunk_cursor_;
        }
    }

    [[nodiscard]] u64 ActiveChunkSeq() const noexcept {
        return active_chunk_seq_;
    }

    // --- CP-Cache side ---
    void MarkChunkSealed(u64 closed_seq) noexcept {
        if (closed_seq + 1 > cache_sealed_next_seq_) {
            cache_sealed_next_seq_ = closed_seq + 1;
        }
    }

    void RetireSealedChunksOnFlush(u64 signal_tick) noexcept {
        const u64 end_seq = cache_sealed_next_seq_;
        while (cache_retired_seq_ < end_seq) {
            const u64 s = cache_retired_seq_;
            const u64 slot = s & (kChunkCount - 1);
            chunk_gpu_tick_[slot].store(signal_tick, std::memory_order_release);
            chunk_done_seq_[slot].store(s + 1, std::memory_order_release);
            chunk_done_seq_[slot].notify_all();
            ++cache_retired_seq_;
        }
    }

    [[nodiscard]] bool ShouldFlushForWaiter() const noexcept {
        return chunk_flush_hint_seq_.load(std::memory_order_acquire) > cache_retired_seq_ &&
               cache_sealed_next_seq_ > cache_retired_seq_;
    }

private:
    Vulkan::Scheduler& scheduler_;
    u64 min_align_{64};

    // CP-Front exclusive state
    u64 active_chunk_seq_{0};
    u64 chunk_base_{0};
    u64 chunk_cursor_{0};
    u64 dirty_start_{0};

    // CP-Cache exclusive state
    u64 cache_sealed_next_seq_{0};
    u64 cache_retired_seq_{0};

    // Cross-thread chunk retirement state
    std::array<std::atomic<u64>, kChunkCount> chunk_gpu_tick_{};
    std::array<std::atomic<u64>, kChunkCount> chunk_done_seq_{};
    std::atomic<u64> chunk_flush_hint_seq_{0};
};

} // namespace VideoCore
