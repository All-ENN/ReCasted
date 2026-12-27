// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <boost/container/small_vector.hpp>
#include "common/interval_set.h"
#include "common/types.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/texture_cache/image.h"
#include "video_core/texture_cache/types.h"

namespace VideoCore {
class BlitHelper;
} // namespace VideoCore

namespace Vulkan {

class Instance;
class Scheduler;

class Runtime {
public:
    explicit Runtime(const Instance& instance, Scheduler& scheduler);
    ~Runtime() = default;

    const Instance& GetInstance() const {
        return instance;
    }

    StagingBufferPool& GetStagingPool() {
        return staging_pool;
    }

    void TickFrame();

    /// covered_range_skip telemetry: barrier range adds and how many were already covered.
    std::pair<u64, u64> DrainBarrierAddStats() {
        return {std::exchange(barrier_adds, 0), std::exchange(barrier_skips, 0)};
    }

    /// stream_barrier_skip: names a buffer that only ever reports reads here. The barrier lists
    /// then leave it out.
    void SetUntrackedBuffer(const VideoCore::Buffer* buffer) {
        untracked_buffer = buffer;
    }

    const VideoCore::Buffer* GetUntrackedBuffer() const noexcept {
        return untracked_buffer;
    }

    void SetFrontStreamBuffer(const VideoCore::Buffer* buffer) {
        front_untracked_buffer = buffer;
    }

    const VideoCore::Buffer* GetFrontStreamBuffer() const noexcept {
        return front_untracked_buffer;
    }

    static constexpr size_t kTexelAliasShift = 18;
    static constexpr size_t kTexelAliasBuckets = 1024;
    static constexpr size_t kTexelSuperShift = 25;
    static constexpr size_t kTexelSuperBuckets = 256;
    void SetTexelAliasBuckets(std::atomic<u32>* buckets, std::atomic<u32>* super_buckets,
                              std::atomic<u32>* global_epoch) noexcept {
        texel_alias_buckets_ = buckets;
        texel_super_buckets_ = super_buckets;
        texel_global_epoch_ = global_epoch;
    }

    /// stream_barrier_skip telemetry: accesses of the untracked buffer left unrecorded.
    u64 DrainUntrackedSkips() {
        return std::exchange(untracked_skips, 0);
    }

    void CopyBuffer(const VideoCore::Buffer* src, const VideoCore::Buffer* dst,
                    std::span<const vk::BufferCopy> copies);

    void FillBuffer(const VideoCore::Buffer* dst, u64 offset, u64 size, u32 value);

    void InlineData(VideoCore::Buffer* dst, u64 offset, u32 value);

    bool Transit(VideoCore::Image* image, vk::ImageLayout dst_layout,
                 vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access,
                 std::optional<VideoCore::SubresourceRange> subres_range = {});

    void UploadImage(VideoCore::Image* dst, const VideoCore::Buffer* src,
                     std::span<const vk::BufferImageCopy> upload_copies);
    void DownloadImage(VideoCore::Image* src, const VideoCore::Buffer* dst,
                       std::span<const vk::BufferImageCopy> download_copies);

    void CopyImage(VideoCore::Image* src, VideoCore::Image* dst);
    void CopyImageWithBuffer(VideoCore::Image* src, VideoCore::Image* dst,
                             const VideoCore::Buffer* buffer, u64 offset);
    void CopyMip(VideoCore::Image* src, VideoCore::Image* dst, u32 mip, u32 slice);

    void CopyColorAndDepth(VideoCore::Image* src, VideoCore::Image* dst);

    void CopyDepthStencil(VideoCore::Image* src, VideoCore::Image* dst,
                          const VideoCore::SubresourceRange& sub_range);

    void ResolveImage(VideoCore::Image* src, VideoCore::Image* dst,
                      const VideoCore::SubresourceRange& src_range,
                      const VideoCore::SubresourceRange& dst_range);
    void ClearImage(VideoCore::Image* dst, const VideoCore::SubresourceRange& range,
                    const vk::ClearValue& clear_value);

    void SetBackingSamples(VideoCore::Image* image, u32 num_samples, bool copy_backing = true);

    void AccessBuffer(const VideoCore::Buffer* handle, u64 offset, u64 size,
                      vk::PipelineStageFlags2 src_stage, vk::AccessFlags2 src_access,
                      u32 atomic_tag = 0);

    bool IsBufferAccessed(const VideoCore::Buffer* handle, u64 offset, u64 size,
                          bool check_read_access, vk::PipelineStageFlags2 dst_stage,
                          vk::AccessFlags2 dst_access, u32 atomic_tag = 0) {
        if (size == 0 || handle == untracked_buffer || handle == front_untracked_buffer ||
            (!check_read_access && handle->is_stream_buffer)) {
            return false;
        }
        if (handle->rt_bar_gen != rt_bar_gen_) [[unlikely]] {
            return false;
        }
        if (!check_read_access && handle->rt_write_gen != rt_bar_gen_) [[likely]] {
            return false;
        }
        if (active_write_spans_ == 0 && (!check_read_access || active_read_resources_ == 0)) {
            return false;
        }
        return IsBufferAccessedSlow(handle, offset, size, check_read_access, dst_stage, dst_access,
                                    atomic_tag);
    }

    /// True when a read-only access in this cmdbuf is guaranteed barrier-free and already
    /// covered by read_memo + read_stages (so bound_buffers + AccessBuffer are a no-op).
    [[nodiscard]] bool IsReadOnlyBufferCovered(const VideoCore::Buffer* handle, u64 offset,
                                               u64 size,
                                               vk::PipelineStageFlags2 dst_stage) const noexcept {
        if (!covered_range_skip || size == 0 || handle == untracked_buffer ||
            handle == front_untracked_buffer || handle->is_stream_buffer ||
            handle->rt_bar_gen != rt_bar_gen_ || handle->rt_write_gen == rt_bar_gen_) {
            return false;
        }
        const auto& r = resources[handle->rt_bar_idx];
        if ((r.read_stages & dst_stage) != dst_stage) {
            return false;
        }
        const u64 end = offset + size;
        for (const auto& m : r.read_memo) {
            if (m.end != 0 && m.start <= offset && end <= m.end) {
                return true;
            }
        }
        return false;
    }

    /// Barriers any unconsumed GPU buffer writes for shaders reading via BDA (uses_dma).
    bool BarrierPendingBufferWrites(vk::PipelineStageFlags2 dst_stage,
                                    vk::AccessFlags2 dst_access);

    void FlushBarriers();

    /// Flushes remaining barriers at command buffer submission boundary and resets per-cmdbuf state.
    void FlushOnSubmit();

private:
    struct WriteSpan {
        u64 start{};
        u64 end{};
        vk::PipelineStageFlags2 src_stage{};
        vk::AccessFlags2 src_access{};
        vk::PipelineStageFlags2 vis_stage{};
        vk::AccessFlags2 vis_access{};
        u32 atomic_tag{};
    };

    struct PendingBufferBarrier {
        const VideoCore::Buffer* handle{};
        u64 offset{};
        u64 size{};
        vk::PipelineStageFlags2 src_stage{};
        vk::AccessFlags2 src_access{};
        vk::PipelineStageFlags2 dst_stage{};
        vk::AccessFlags2 dst_access{};
        bool clears_write{};
        bool clears_read{};
    };

    struct BufferBarriers {
        const VideoCore::Buffer* handle{};
        using AccessList = IntervalList<Interval>;
        AccessList read_ranges;
        vk::PipelineStageFlags2 read_stages{};
        struct ReadMemo {
            u64 start{};
            u64 end{};
        };
        std::array<ReadMemo, 8> read_memo{};
        u32 read_memo_next{};
        boost::container::small_vector<WriteSpan, 16> writes;
    };

    BufferBarriers* FindResource(const VideoCore::Buffer* handle);
    bool IsBufferAccessedSlow(const VideoCore::Buffer* handle, u64 offset, u64 size,
                              bool check_read_access, vk::PipelineStageFlags2 dst_stage,
                              vk::AccessFlags2 dst_access, u32 atomic_tag);
    void MakeCurrent(const VideoCore::Buffer* handle);
    void AddPendingBarrier(const PendingBufferBarrier& barrier);
    void ApplyWriteOverlay(BufferBarriers& bb, u64 start, u64 end, bool is_new_write,
                           vk::PipelineStageFlags2 stage, vk::AccessFlags2 access,
                           u32 atomic_tag = 0);
    void FinishImageGpuUpdate(VideoCore::Image* dst, VideoCore::ImageFlagBits add_flags,
                              bool lock_mutex = false);

private:
    const Instance& instance;
    Scheduler& scheduler;
    std::unique_ptr<VideoCore::BlitHelper> blit_helper;
    StagingBufferPool staging_pool;
    BufferBarriers* resource{};
    std::vector<BufferBarriers> resources;
    boost::container::small_vector<PendingBufferBarrier, 16> pending_buffer_barriers;
    VideoCore::Image::Barriers image_barriers;
    bool pending_dma_active_{};
    vk::PipelineStageFlags2 pending_dma_src_stage_{};
    vk::AccessFlags2 pending_dma_src_access_{};
    vk::PipelineStageFlags2 pending_dma_dst_stage_{};
    vk::AccessFlags2 pending_dma_dst_access_{};
    u64 active_write_spans_{};
    u64 active_read_resources_{};
    u64 rt_bar_gen_{1};
    bool covered_range_skip{};
    u64 barrier_adds{};
    u64 barrier_skips{};
    const VideoCore::Buffer* untracked_buffer{};
    const VideoCore::Buffer* front_untracked_buffer{};
    u64 untracked_skips{};
    std::atomic<u32>* texel_alias_buckets_{nullptr};
    std::atomic<u32>* texel_super_buckets_{nullptr};
    std::atomic<u32>* texel_global_epoch_{nullptr};
};

} // namespace Vulkan
