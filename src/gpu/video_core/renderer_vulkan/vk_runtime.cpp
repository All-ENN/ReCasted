// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <mutex>

#include "common/alignment.h"
#include "core/emulator_settings.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/perf_stats.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/skipcache/skipcache.h"
#include "video_core/texture_cache/blit_helper.h"
#include "video_core/texture_cache/image.h"

#include <vulkan/vulkan_format_traits.hpp>

namespace Vulkan {

namespace {

struct ScopedGpuProfZone {
    Scheduler& sched;
    u32 zone;
    ScopedGpuProfZone(Scheduler& s, Scheduler::GpuProfKind kind, u64 hash = 0, u32 extra = 0)
        : sched{s},
          zone{s.IsGpuProfActive() ? s.ProfOpenZone(kind, hash, extra) : Scheduler::kInvalidProfZone} {}
    ~ScopedGpuProfZone() {
        if (zone != Scheduler::kInvalidProfZone) {
            sched.ProfCloseZone(zone);
        }
    }
};

} // namespace

static vk::ImageType ConvertImageType(AmdGpu::ImageType type) noexcept {
    switch (type) {
    case AmdGpu::ImageType::Color1D:
    case AmdGpu::ImageType::Color1DArray:
    case AmdGpu::ImageType::Color2D:
    case AmdGpu::ImageType::Color2DMsaa:
    case AmdGpu::ImageType::Color2DArray:
    case AmdGpu::ImageType::Cube:
        return vk::ImageType::e2D;
    case AmdGpu::ImageType::Color3D:
        return vk::ImageType::e3D;
    default:
        UNREACHABLE_MSG("Unexpected image type {}", u32(type));
    }
}

static std::pair<u32, u32> SanitizeCopyLayers(const VideoCore::ImageInfo& src_info,
                                              const VideoCore::ImageInfo& dst_info,
                                              const u32 depth) {
    const auto vk_src_type = ConvertImageType(src_info.type);
    const auto vk_dst_type = ConvertImageType(dst_info.type);

    u32 src_layers = src_info.resources.layers;
    u32 dst_layers = dst_info.resources.layers;

    // 3D images can only use 1 layer.
    if (vk_src_type == vk::ImageType::e3D && src_layers != 1) {
        LOG_WARNING(Render_Vulkan, "Coercing copy 3D source layers {} to 1.", src_layers);
        src_layers = 1;
    }
    if (vk_dst_type == vk::ImageType::e3D && dst_layers != 1) {
        LOG_WARNING(Render_Vulkan, "Coercing copy 3D destination layers {} to 1.", dst_layers);
        dst_layers = 1;
    }

    // If the image type is equal, layer count must match. Take the minimum of both.
    if (vk_src_type == vk_dst_type) {
        if (src_layers != dst_layers) {
            LOG_WARNING(Render_Vulkan,
                        "Coercing copy source layers {} and destination layers {} to minimum.",
                        src_layers, dst_layers);
            src_layers = dst_layers = std::min(src_layers, dst_layers);
        }
    } else {
        // For 2D <-> 3D copies, 2D layer count must equal 3D depth.
        if (vk_src_type == vk::ImageType::e2D && vk_dst_type == vk::ImageType::e3D &&
            src_layers != depth) {
            LOG_WARNING(Render_Vulkan,
                        "Coercing copy 2D source layers {} to 3D destination depth {}", src_layers,
                        depth);
            src_layers = depth;
        }
        if (vk_src_type == vk::ImageType::e3D && vk_dst_type == vk::ImageType::e2D &&
            dst_layers != depth) {
            LOG_WARNING(Render_Vulkan,
                        "Coercing copy 2D destination layers {} to 3D source depth {}", dst_layers,
                        depth);
            dst_layers = depth;
        }
    }

    return std::make_pair(src_layers, dst_layers);
}

static u32 BufferImageCopySize(const vk::BufferImageCopy& copy, const vk::Format pixel_format) {
    const u32 row_length = copy.bufferRowLength ? copy.bufferRowLength : copy.imageExtent.width;
    const u32 height = copy.bufferImageHeight ? copy.bufferImageHeight : copy.imageExtent.height;

    const auto block = vk::blockExtent(pixel_format);
    const u32 block_size = vk::blockSize(pixel_format);
    const u32 row_pitch = (row_length / block[0]) * block_size;
    const u32 slice_pitch = (height / block[1]) * row_pitch;

    const u32 width_in_blocks = (copy.imageExtent.width + block[0] - 1) / block[0];
    const u32 height_in_blocks = (copy.imageExtent.height + block[1] - 1) / block[1];
    const u32 num_slices = copy.imageExtent.depth * copy.imageSubresource.layerCount;

    return (num_slices - 1) * slice_pitch + (height_in_blocks - 1) * row_pitch +
           width_in_blocks * block_size;
}

Runtime::Runtime(const Instance& instance_, Scheduler& scheduler_)
    : instance{instance_}, scheduler{scheduler_}, staging_pool{instance_, scheduler_} {
    blit_helper = std::make_unique<VideoCore::BlitHelper>(instance, scheduler);
    covered_range_skip = EmulatorSettings.IsCoveredRangeSkip();
}

void Runtime::TickFrame() {
    staging_pool.TickFrame();
}

void Runtime::CopyBuffer(const VideoCore::Buffer* src, const VideoCore::Buffer* dst,
                         std::span<const vk::BufferCopy> copies) {
    if (copies.empty()) {
        return;
    }
    scheduler.ResumeAsync();
    scheduler.EndRendering();

    const bool src_is_host = src->mem_type == VideoCore::MemoryType::HostUncached ||
                             src->mem_type == VideoCore::MemoryType::HostCached;
    const bool dst_is_host = dst->mem_type == VideoCore::MemoryType::HostUncached ||
                             dst->mem_type == VideoCore::MemoryType::HostCached;

    bool needs_flush = false;
    u64 total_bytes = 0;
    for (const auto& copy : copies) {
        total_bytes += copy.size;
        if (!src_is_host && IsBufferAccessed(src, copy.srcOffset, copy.size, false,
                                             vk::PipelineStageFlagBits2::eCopy,
                                             vk::AccessFlagBits2::eTransferRead)) {
            needs_flush = true;
        }
        if (!dst_is_host && IsBufferAccessed(dst, copy.dstOffset, copy.size, true,
                                             vk::PipelineStageFlagBits2::eCopy,
                                             vk::AccessFlagBits2::eTransferWrite)) {
            needs_flush = true;
        }
    }
    if (needs_flush) {
        FlushBarriers();
    }

    {
        ScopedGpuProfZone prof{scheduler, Scheduler::GpuProfKind::Transfer, total_bytes, 0};
        scheduler.CopyBuffer(src->Handle(), dst->Handle(), copies);
    }
    VideoCore::g_perf_stats.rt_copy_buf.fetch_add(1, std::memory_order_relaxed);

    if (!src_is_host) {
        for (const auto& copy : copies) {
            AccessBuffer(src, copy.srcOffset, copy.size, vk::PipelineStageFlagBits2::eCopy,
                         vk::AccessFlagBits2::eTransferRead);
        }
    }
    if (!dst_is_host) {
        for (const auto& copy : copies) {
            AccessBuffer(dst, copy.dstOffset, copy.size, vk::PipelineStageFlagBits2::eCopy,
                         vk::AccessFlagBits2::eTransferWrite);
        }
    }
}

void Runtime::FillBuffer(const VideoCore::Buffer* dst, u64 offset, u64 size, u32 value) {
    scheduler.ResumeAsync();
    scheduler.EndRendering();

    if (IsBufferAccessed(dst, offset, size, true, vk::PipelineStageFlagBits2::eClear,
                         vk::AccessFlagBits2::eTransferWrite)) {
        FlushBarriers();
    }

    {
        ScopedGpuProfZone prof{scheduler, Scheduler::GpuProfKind::Transfer, size, 1};
        scheduler.FillBuffer(dst->Handle(), offset, size, value);
    }
    VideoCore::g_perf_stats.rt_fill_buf.fetch_add(1, std::memory_order_relaxed);

    AccessBuffer(dst, offset, size, vk::PipelineStageFlagBits2::eClear,
                 vk::AccessFlagBits2::eTransferWrite);
}

void Runtime::InlineData(VideoCore::Buffer* dst, u64 offset, u32 value) {
    scheduler.ResumeAsync();
    scheduler.EndRendering();

    if (IsBufferAccessed(dst, offset, sizeof(value), true, vk::PipelineStageFlagBits2::eCopy,
                         vk::AccessFlagBits2::eTransferWrite)) {
        FlushBarriers();
    }

    {
        ScopedGpuProfZone prof{scheduler, Scheduler::GpuProfKind::Transfer, sizeof(value), 1};
        scheduler.UpdateBuffer(dst->Handle(), offset, sizeof(value), &value);
    }

    AccessBuffer(dst, offset, sizeof(value), vk::PipelineStageFlagBits2::eCopy,
                 vk::AccessFlagBits2::eTransferWrite);
}

bool Runtime::Transit(VideoCore::Image* image, vk::ImageLayout dst_layout,
                      vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access,
                      std::optional<VideoCore::SubresourceRange> subres_range) {
    if (!subres_range && image->backing->subresource_states.empty()) {
        const auto vk_image = image->GetImage();
        for (auto& b : image_barriers) {
            if (b.image == vk_image && b.newLayout == dst_layout &&
                b.subresourceRange.levelCount == VK_REMAINING_MIP_LEVELS &&
                b.subresourceRange.layerCount == VK_REMAINING_ARRAY_LAYERS) {
                if ((b.dstStageMask & dst_stage) != dst_stage ||
                    (b.dstAccessMask & dst_access) != dst_access) {
                    b.dstStageMask |= dst_stage;
                    b.dstAccessMask |= dst_access;
                    image->backing->state.pl_stage |= dst_stage;
                    image->backing->state.access_mask |= dst_access;
                    image->BumpStateEpoch();
                    VideoCore::Skipcache::Framework::Instance().BumpLayoutGen();
                }
                return false;
            }
        }
    }
    const size_t prev_num_barriers = static_cast<size_t>(image_barriers.size());
    image->GetBarriers(image_barriers, dst_layout, dst_access, dst_stage, subres_range);
    const bool added = image_barriers.size() != prev_num_barriers;
    if (added) {
        VideoCore::g_perf_stats.rt_img_transits.fetch_add(1, std::memory_order_relaxed);
    }
    return added;
}

void Runtime::FinishImageGpuUpdate(VideoCore::Image* dst, VideoCore::ImageFlagBits add_flags,
                                   bool lock_mutex) {
    const bool was_valid = dst->HasGpuValidData();
    if (lock_mutex) {
        std::scoped_lock lk{dst->mutex};
        dst->flags |= add_flags;
        dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
    } else {
        dst->flags |= add_flags;
        dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
    }
    if (!was_valid && dst->HasGpuValidData() && texel_alias_buckets_ &&
        dst->info.guest_address != 0 && dst->info.guest_size != 0) {
        if (texel_global_epoch_) {
            texel_global_epoch_->fetch_add(1, std::memory_order_acq_rel);
        }
        const VAddr addr = dst->info.guest_address;
        const u64 sz = dst->info.guest_size;
        const u64 b0 = addr >> kTexelAliasShift;
        const u64 b1 = (addr + sz - 1) >> kTexelAliasShift;
        const size_t n = std::min<u64>(b1 - b0 + 1, kTexelAliasBuckets);
        for (size_t i = 0; i < n; ++i) {
            texel_alias_buckets_[(b0 + i) & (kTexelAliasBuckets - 1)].fetch_add(
                1, std::memory_order_release);
        }
        if (texel_super_buckets_) {
            const u64 s0 = addr >> kTexelSuperShift;
            const u64 s1 = (addr + sz - 1) >> kTexelSuperShift;
            const size_t sn = std::min<u64>(s1 - s0 + 1, kTexelSuperBuckets);
            for (size_t i = 0; i < sn; ++i) {
                texel_super_buckets_[(s0 + i) & (kTexelSuperBuckets - 1)].fetch_add(
                    1, std::memory_order_release);
            }
        }
        if (texel_global_epoch_) {
            texel_global_epoch_->fetch_add(1, std::memory_order_release);
        }
    }
}

void Runtime::UploadImage(VideoCore::Image* dst, const VideoCore::Buffer* src,
                          std::span<const vk::BufferImageCopy> upload_copies) {
    scheduler.ResumeAsync();
    SetBackingSamples(dst, dst->info.num_samples, false);
    scheduler.EndRendering();

    bool needs_flush =
        Transit(dst, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferWrite);
    u64 total_bytes = 0;
    for (const auto& copy : upload_copies) {
        const auto copy_size = BufferImageCopySize(copy, dst->info.pixel_format);
        total_bytes += copy_size;
        needs_flush |= IsBufferAccessed(src, copy.bufferOffset, copy_size, false,
                                        vk::PipelineStageFlagBits2::eCopy,
                                        vk::AccessFlagBits2::eTransferRead);
    }
    if (needs_flush) {
        FlushBarriers();
    }

    {
        ScopedGpuProfZone prof{scheduler, Scheduler::GpuProfKind::Transfer, total_bytes, 2};
        scheduler.CopyBufferToImage(src->Handle(), dst->GetImage(),
                                    vk::ImageLayout::eTransferDstOptimal, upload_copies);
    }
    VideoCore::g_perf_stats.rt_upload_img.fetch_add(1, std::memory_order_relaxed);

    for (const auto& copy : upload_copies) {
        const auto copy_size = BufferImageCopySize(copy, dst->info.pixel_format);
        AccessBuffer(src, copy.bufferOffset, copy_size, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferRead);
    }

    FinishImageGpuUpdate(dst, VideoCore::ImageFlagBits::Empty);
}

void Runtime::DownloadImage(VideoCore::Image* src, const VideoCore::Buffer* dst,
                            std::span<const vk::BufferImageCopy> download_copies) {
    scheduler.ResumeAsync();
    SetBackingSamples(src, src->info.num_samples);
    scheduler.EndRendering();

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    u64 total_bytes = 0;
    for (const auto& copy : download_copies) {
        const auto copy_size = BufferImageCopySize(copy, src->info.pixel_format);
        total_bytes += copy_size;
        needs_flush |= IsBufferAccessed(dst, copy.bufferOffset, copy_size, true,
                                        vk::PipelineStageFlagBits2::eCopy,
                                        vk::AccessFlagBits2::eTransferWrite);
    }
    if (needs_flush) {
        FlushBarriers();
    }

    {
        ScopedGpuProfZone prof{scheduler, Scheduler::GpuProfKind::Transfer, total_bytes, 3};
        scheduler.CopyImageToBuffer(src->GetImage(), vk::ImageLayout::eTransferSrcOptimal,
                                    dst->Handle(), download_copies);
    }
    VideoCore::g_perf_stats.rt_download_img.fetch_add(1, std::memory_order_relaxed);

    for (const auto& copy : download_copies) {
        const auto copy_size = BufferImageCopySize(copy, src->info.pixel_format);
        AccessBuffer(dst, copy.bufferOffset, copy_size, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferWrite);
    }
}

void Runtime::CopyImage(VideoCore::Image* src, VideoCore::Image* dst) {
    const u32 num_mips = std::min(src->info.resources.levels, dst->info.resources.levels);

    // Format mismatch warning (safe but useful)
    if (src->info.pixel_format != dst->info.pixel_format) {
        LOG_DEBUG(Render_Vulkan,
                  "Copy between different formats: src={}, dst={}. "
                  "Result may be undefined.",
                  vk::to_string(src->info.pixel_format), vk::to_string(dst->info.pixel_format));
    }

    const u32 base_width = src->info.size.width;
    const u32 base_height = src->info.size.height;
    const u32 base_depth =
        dst->info.type == AmdGpu::ImageType::Color3D ? dst->info.size.depth : src->info.size.depth;

    // Match sample count before copying
    SetBackingSamples(dst, dst->info.num_samples, false);
    SetBackingSamples(src, src->info.num_samples);

    SmallVector<vk::ImageCopy, 8> regions;

    const vk::ImageAspectFlags src_aspect = src->aspect_mask & ~vk::ImageAspectFlagBits::eStencil;
    const vk::ImageAspectFlags dst_aspect = dst->aspect_mask & ~vk::ImageAspectFlagBits::eStencil;

    const bool src_is_2d = ConvertImageType(src->info.type) == vk::ImageType::e2D;
    const bool src_is_3d = ConvertImageType(src->info.type) == vk::ImageType::e3D;

    const bool dst_is_2d = ConvertImageType(dst->info.type) == vk::ImageType::e2D;
    const bool dst_is_3d = ConvertImageType(dst->info.type) == vk::ImageType::e3D;

    const bool is_2d_to_3d = src_is_2d && dst_is_3d;
    const bool is_3d_to_2d = src_is_3d && dst_is_2d;
    const bool is_same_type = !is_2d_to_3d && !is_3d_to_2d;

    for (u32 mip = 0; mip < num_mips; ++mip) {
        const u32 mip_w = std::max(base_width >> mip, 1u);
        const u32 mip_h = std::max(base_height >> mip, 1u);
        const u32 mip_d = std::max(base_depth >> mip, 1u);

        const auto [src_layers, dst_layers] = SanitizeCopyLayers(src->info, dst->info, mip_d);

        vk::ImageCopy region{};
        region.srcSubresource.aspectMask = src_aspect;
        region.srcSubresource.mipLevel = mip;
        region.srcSubresource.baseArrayLayer = 0;
        region.dstSubresource.aspectMask = dst_aspect;
        region.dstSubresource.mipLevel = mip;
        region.dstSubresource.baseArrayLayer = 0;

        if (is_same_type) {
            // 2D->2D OR 3D->3D
            if (src_is_3d) {
                // 3D images must use layerCount=1
                region.srcSubresource.layerCount = 1;
                region.dstSubresource.layerCount = 1;
                region.extent = vk::Extent3D(mip_w, mip_h, mip_d);
            } else {
                // Array images
                const u32 copy_layers = std::min(src_layers, dst_layers);
                region.srcSubresource.layerCount = copy_layers;
                region.dstSubresource.layerCount = copy_layers;
                region.extent = vk::Extent3D(mip_w, mip_h, 1);
            }
        } else if (is_2d_to_3d) {
            // 2D array -> 3D volume
            region.srcSubresource.layerCount = src_layers;
            region.dstSubresource.layerCount = 1;
            region.extent = vk::Extent3D(mip_w, mip_h, src_layers);
        } else if (is_3d_to_2d) {
            // 3D volume -> 2D array
            region.srcSubresource.layerCount = 1;
            region.dstSubresource.layerCount = dst_layers;
            region.extent = vk::Extent3D(mip_w, mip_h, dst_layers);
        }

        regions.push_back(region);
    }

    scheduler.ResumeAsync();
    scheduler.EndRendering();

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite);
    if (needs_flush) {
        FlushBarriers();
    }

    {
        ScopedGpuProfZone prof{scheduler, Scheduler::GpuProfKind::Transfer, src->info.guest_size, 4};
        scheduler.CopyImage(src->GetImage(), vk::ImageLayout::eTransferSrcOptimal, dst->GetImage(),
                            vk::ImageLayout::eTransferDstOptimal, regions);
    }

    FinishImageGpuUpdate(dst, src->flags & VideoCore::ImageFlagBits::GpuModified);
}

void Runtime::CopyImageWithBuffer(VideoCore::Image* src, VideoCore::Image* dst,
                                  const VideoCore::Buffer* buffer, u64 offset) {
    const u32 num_mips = std::min(src->info.resources.levels, dst->info.resources.levels);
    const u32 num_layers = std::min(src->info.resources.layers, dst->info.resources.layers);
    ASSERT(num_mips == 1);

    SetBackingSamples(dst, dst->info.num_samples, false);
    SetBackingSamples(src, src->info.num_samples);

    vk::BufferImageCopy buffer_copy = {
        .bufferOffset = offset,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource{
            .aspectMask = src->aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
            .mipLevel = 0u,
            .baseArrayLayer = 0,
            .layerCount = num_layers,
        },
        .imageOffset = {0, 0, 0},
        .imageExtent = {src->info.size.width, src->info.size.height, src->info.size.depth},
    };
    const auto copy_size = BufferImageCopySize(buffer_copy, src->info.pixel_format);

    scheduler.ResumeAsync();
    scheduler.EndRendering();

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite);
    needs_flush |= IsBufferAccessed(buffer, offset, copy_size, false,
                                    vk::PipelineStageFlagBits2::eCopy,
                                    vk::AccessFlagBits2::eTransferRead);
    if (needs_flush) {
        FlushBarriers();
    }

    {
        ScopedGpuProfZone prof{scheduler, Scheduler::GpuProfKind::Transfer, copy_size, 4};
        scheduler.CopyImageToBuffer(src->GetImage(), vk::ImageLayout::eTransferSrcOptimal,
                                    buffer->Handle(), std::span<const vk::BufferImageCopy>{&buffer_copy, 1});

        const vk::MemoryBarrier2 post_copy_barrier = {
            .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
            .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
        };
        scheduler.PipelineBarrier2(&post_copy_barrier, {}, {}, vk::DependencyFlagBits::eByRegion);

        buffer_copy.imageSubresource.aspectMask =
            dst->aspect_mask & ~vk::ImageAspectFlagBits::eStencil;
        scheduler.CopyBufferToImage(buffer->Handle(), dst->GetImage(),
                                    vk::ImageLayout::eTransferDstOptimal,
                                    std::span<const vk::BufferImageCopy>{&buffer_copy, 1});
    }

    FinishImageGpuUpdate(dst, src->flags & VideoCore::ImageFlagBits::GpuModified);
}

void Runtime::CopyMip(VideoCore::Image* src, VideoCore::Image* dst, u32 mip, u32 slice) {
    const auto dst_dim = dst->info.props.is_block ? 2 : 0;
    const auto mip_block_w = std::max(dst->info.size.width >> (mip + dst_dim), 1u);
    const auto mip_block_h = std::max(dst->info.size.height >> (mip + dst_dim), 1u);
    const auto mip_block_p = std::max<u32>(dst->info.mips_layout[mip].pitch >> dst_dim, 1u);

    const auto src_dim = src->info.props.is_block ? 2 : 0;
    ASSERT(mip_block_w == (src->info.size.width >> src_dim));
    ASSERT(mip_block_h == (src->info.size.height >> src_dim));
    ASSERT(mip_block_p == (src->info.pitch >> src_dim));

    const auto [src_layers, dst_layers] =
        SanitizeCopyLayers(src->info, dst->info, src->info.size.depth);

    const vk::ImageCopy image_copy{
        .srcSubresource{
            .aspectMask = src->aspect_mask,
            .mipLevel = 0,
            .baseArrayLayer = 0,
            .layerCount = src_layers,
        },
        .dstSubresource{
            .aspectMask = src->aspect_mask,
            .mipLevel = mip,
            .baseArrayLayer = slice,
            .layerCount = dst_layers,
        },
        .extent = {src->info.size.width, src->info.size.height, src->info.size.depth},
    };

    SetBackingSamples(dst, dst->info.num_samples);
    SetBackingSamples(src, src->info.num_samples);

    scheduler.ResumeAsync();
    scheduler.EndRendering();

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite);
    if (needs_flush) {
        FlushBarriers();
    }

    {
        ScopedGpuProfZone prof{scheduler, Scheduler::GpuProfKind::Transfer, src->info.guest_size, 4};
        scheduler.CopyImage(src->GetImage(), vk::ImageLayout::eTransferSrcOptimal, dst->GetImage(),
                            vk::ImageLayout::eTransferDstOptimal,
                            std::span<const vk::ImageCopy>{&image_copy, 1});
    }

    FinishImageGpuUpdate(dst, src->flags & VideoCore::ImageFlagBits::GpuModified);
}

void Runtime::CopyColorAndDepth(VideoCore::Image* src, VideoCore::Image* dst) {
    if (src->info.num_samples == 1 && dst->info.num_samples == 1) {
        if ((instance.IsMaintenance8Supported() ||
             src->info.props.is_depth == dst->info.props.is_depth) &&
            src->aspect_mask == dst->aspect_mask) {
            CopyImage(src, dst);
        } else {
            // Perform depth from/to color copy using the intermediate copy buffer.
            static constexpr size_t COPY_BUFFER_SIZE = 128_MB;
            const auto copy_ref =
                staging_pool.Request(COPY_BUFFER_SIZE, VideoCore::MemoryType::DeviceLocal);
            CopyImageWithBuffer(src, dst, copy_ref.buffer, copy_ref.offset);
        }
    } else if (src->info.num_samples == 1 && dst->info.num_samples > 1 &&
               dst->info.props.is_depth) {
        // Perform a rendering pass to transfer the channels of source as samples in dest.
        bool needs_flush =
            Transit(src, vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::PipelineStageFlagBits2::eFragmentShader, vk::AccessFlagBits2::eShaderRead);
        needs_flush |= Transit(dst, vk::ImageLayout::eDepthStencilAttachmentOptimal,
                               vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                   vk::PipelineStageFlagBits2::eLateFragmentTests,
                               vk::AccessFlagBits2::eDepthStencilAttachmentWrite);
        if (needs_flush) {
            FlushBarriers();
        }

        ScopedGpuProfZone prof{scheduler, Scheduler::GpuProfKind::Transfer, dst->info.guest_size, 4};
        blit_helper->ReinterpretColorAsMsDepth(
            dst->info.size.width, dst->info.size.height, dst->info.num_samples,
            src->info.pixel_format, dst->info.pixel_format, src->GetImage(), dst->GetImage());
    } else {
        LOG_WARNING(Render_Vulkan, "Unimplemented depth overlap copy");
    }
}

void Runtime::CopyDepthStencil(VideoCore::Image* src, VideoCore::Image* dst,
                               const VideoCore::SubresourceRange& sub_range) {
    scheduler.ResumeAsync();
    scheduler.EndRendering();

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite);
    if (needs_flush) {
        FlushBarriers();
    }

    const auto aspect_mask = src->aspect_mask & dst->aspect_mask;

    const vk::ImageCopy region = {
        .srcSubresource{
            .aspectMask = aspect_mask,
            .mipLevel = 0,
            .baseArrayLayer = sub_range.base.layer,
            .layerCount = sub_range.extent.layers,
        },
        .srcOffset = {0, 0, 0},
        .dstSubresource{
            .aspectMask = aspect_mask,
            .mipLevel = 0,
            .baseArrayLayer = sub_range.base.layer,
            .layerCount = sub_range.extent.layers,
        },
        .dstOffset = {0, 0, 0},
        .extent = {dst->info.size.width, dst->info.size.height, 1},
    };

    {
        ScopedGpuProfZone prof{scheduler, Scheduler::GpuProfKind::Transfer, dst->info.guest_size, 4};
        scheduler.CopyImage(src->GetImage(), vk::ImageLayout::eTransferSrcOptimal, dst->GetImage(),
                            vk::ImageLayout::eTransferDstOptimal,
                            std::span<const vk::ImageCopy>{&region, 1});
    }

    FinishImageGpuUpdate(dst, VideoCore::ImageFlagBits::GpuModified, true);
}

void Runtime::ResolveImage(VideoCore::Image* src, VideoCore::Image* dst,
                           const VideoCore::SubresourceRange& src_range,
                           const VideoCore::SubresourceRange& dst_range) {
    scheduler.ResumeAsync();
    SetBackingSamples(dst, 1, false);
    scheduler.EndRendering();

    const bool needs_resolve = src->backing->num_samples != 1;
    const auto dst_stage =
        needs_resolve ? vk::PipelineStageFlagBits2::eResolve : vk::PipelineStageFlagBits2::eCopy;

    bool needs_flush = Transit(src, vk::ImageLayout::eTransferSrcOptimal, dst_stage,
                               vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal, dst_stage,
                           vk::AccessFlagBits2::eTransferWrite);
    if (needs_flush) {
        FlushBarriers();
    }

    {
        ScopedGpuProfZone prof{scheduler, Scheduler::GpuProfKind::Transfer, src->info.guest_size, 4};
        const auto [src_layers, dst_layers] = SanitizeCopyLayers(src->info, dst->info, 1);
        if (!needs_resolve) {
            const vk::ImageCopy region = {
                .srcSubresource{
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .mipLevel = 0,
                    .baseArrayLayer = src_range.base.layer,
                    .layerCount = src_layers,
                },
                .srcOffset = {0, 0, 0},
                .dstSubresource{
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .mipLevel = 0,
                    .baseArrayLayer = dst_range.base.layer,
                    .layerCount = dst_layers,
                },
                .dstOffset = {0, 0, 0},
                .extent = {src->info.size.width, src->info.size.height, 1},
            };
            scheduler.CopyImage(src->GetImage(), vk::ImageLayout::eTransferSrcOptimal,
                                dst->GetImage(), vk::ImageLayout::eTransferDstOptimal,
                                std::span<const vk::ImageCopy>{&region, 1});
        } else {
            const vk::ImageResolve region = {
                .srcSubresource{
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .mipLevel = 0,
                    .baseArrayLayer = src_range.base.layer,
                    .layerCount = src_layers,
                },
                .srcOffset = {0, 0, 0},
                .dstSubresource{
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .mipLevel = 0,
                    .baseArrayLayer = dst_range.base.layer,
                    .layerCount = dst_layers,
                },
                .dstOffset = {0, 0, 0},
                .extent = {src->info.size.width, src->info.size.height, 1},
            };
            scheduler.ResolveImage(src->GetImage(), vk::ImageLayout::eTransferSrcOptimal,
                                   dst->GetImage(), vk::ImageLayout::eTransferDstOptimal,
                                   std::span<const vk::ImageResolve>{&region, 1});
        }
    }

    FinishImageGpuUpdate(dst, VideoCore::ImageFlagBits::GpuModified, true);
}

void Runtime::ClearImage(VideoCore::Image* dst, const VideoCore::SubresourceRange& range,
                         const vk::ClearValue& clear_value) {
    scheduler.ResumeAsync();
    scheduler.EndRendering();

    const bool needs_flush =
        Transit(dst, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eClear,
                vk::AccessFlagBits2::eTransferWrite, range);
    if (needs_flush) {
        FlushBarriers();
    }

    const vk::ImageSubresourceRange vk_range = {
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = range.base.level,
        .levelCount = range.extent.levels,
        .baseArrayLayer = range.base.layer,
        .layerCount = range.extent.layers,
    };
    {
        ScopedGpuProfZone prof{scheduler, Scheduler::GpuProfKind::Transfer, dst->info.guest_size, 1};
        scheduler.ClearColorImage(dst->GetImage(), vk::ImageLayout::eTransferDstOptimal,
                                  clear_value.color,
                                  std::span<const vk::ImageSubresourceRange>{&vk_range, 1});
    }

    FinishImageGpuUpdate(dst, VideoCore::ImageFlagBits::GpuModified, true);
}

void Runtime::SetBackingSamples(VideoCore::Image* image, u32 num_samples, bool copy_backing) {
    auto& backing = image->backing;
    auto& backing_images = image->backing_images;
    const auto& info = image->info;
    if (!backing || backing->num_samples == num_samples) {
        return;
    }
    ASSERT_MSG(!image->info.props.is_depth, "Swapping samples is only valid for color images");
    VideoCore::Image::BackingImage* new_backing;
    auto it = std::ranges::find(backing_images, num_samples,
                                &VideoCore::Image::BackingImage::num_samples);
    if (it == backing_images.end()) {
        const auto previous_size = Common::AlignUp(image->SizeBytes(), 1024);
        auto new_image_ci = backing->image.image_ci;
        new_image_ci.samples = LiverpoolToVK::NumSamples(num_samples, image->supported_samples);

        new_backing = &backing_images.emplace_back();
        new_backing->num_samples = num_samples;
        new_backing->state.pl_stage = vk::PipelineStageFlagBits2::eTopOfPipe;
        new_backing->image = VideoCore::UniqueImage{instance.GetDevice(), instance.GetAllocator()};
        new_backing->image.Create(new_image_ci);
        if (image->memory_usage_counter) {
            *image->memory_usage_counter +=
                Common::AlignUp(image->SizeBytes(), 1024) - previous_size;
        }

        Vulkan::SetObjectName(instance.GetDevice(), new_backing->image.image,
                              "Image {}x{}x{} {} {} {:#x}:{:#x} L:{} M:{} S:{} (backing)",
                              info.size.width, info.size.height, info.size.depth,
                              AmdGpu::NameOf(info.tile_mode), vk::to_string(info.pixel_format),
                              info.guest_address, info.guest_size, info.resources.layers,
                              info.resources.levels, num_samples);
    } else {
        new_backing = std::addressof(*it);
    }

    if (copy_backing) {
        scheduler.EndRendering();
        ASSERT(image->info.resources.levels == 1 && image->info.resources.layers == 1);

        // Transition current backing to shader read layout
        Transit(image, vk::ImageLayout::eShaderReadOnlyOptimal,
                vk::PipelineStageFlagBits2::eFragmentShader, vk::AccessFlagBits2::eShaderRead);

        // Transition dest backing to color attachment layout, not caring of previous contents
        constexpr auto dst_stage = vk::PipelineStageFlagBits2::eColorAttachmentOutput;
        constexpr auto dst_access =
            vk::AccessFlagBits2::eColorAttachmentRead | vk::AccessFlagBits2::eColorAttachmentWrite;
        constexpr auto dst_layout = vk::ImageLayout::eColorAttachmentOptimal;
        image_barriers.push_back(vk::ImageMemoryBarrier2{
            .srcStageMask = new_backing->state.pl_stage,
            .srcAccessMask = vk::AccessFlagBits2::eNone,
            .dstStageMask = dst_stage,
            .dstAccessMask = dst_access,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = dst_layout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = new_backing->image,
            .subresourceRange{
                .aspectMask = image->aspect_mask,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = image->info.resources.layers,
            },
        });
        FlushBarriers();

        // Copy between ms and non ms backing images
        blit_helper->CopyBetweenMsImages(
            info.size.width, info.size.height, new_backing->num_samples, info.pixel_format,
            backing->num_samples > 1, backing->image, new_backing->image);

        // Update current layout in tracker to new backings layout
        new_backing->state.layout = dst_layout;
        new_backing->state.access_mask = dst_access;
        // A reused backing keeps its old barrier memo; the state just changed
        // underneath it.
        ++new_backing->state_epoch;
        VideoCore::Skipcache::Framework::Instance().BumpLayoutGen();
        new_backing->state.pl_stage = dst_stage;
    }

    backing = new_backing;
    image->backing_num_samples = new_backing->num_samples;
    image->backing_epoch = new_backing->state_epoch;
}

bool Runtime::IsBufferAccessedSlow(const VideoCore::Buffer* handle, u64 offset, u64 size,
                                   bool check_read_access, vk::PipelineStageFlags2 dst_stage,
                                   vk::AccessFlags2 dst_access, u32 atomic_tag) {
    BufferBarriers* r = FindResource(handle);
    if (!r) {
        return false;
    }

    const u64 q_start = offset;
    const u64 q_end = offset + size;
    bool hit = false;

    for (const auto& span : r->writes) {
        if (span.end <= q_start || span.start >= q_end) {
            continue;
        }
        if ((span.vis_stage & dst_stage) == dst_stage &&
            (span.vis_access & dst_access) == dst_access) {
            continue;
        }
        if (atomic_tag != 0 && span.atomic_tag == atomic_tag && span.src_stage == dst_stage) {
            continue;
        }
        // Cover the entire unconsumed write span so neighboring accesses from the same upload or
        // write do not fragment the span and trigger extra barriers / renderpass breaks.
        AddPendingBarrier(PendingBufferBarrier{
            .handle = handle,
            .offset = span.start,
            .size = span.end - span.start,
            .src_stage = span.src_stage,
            .src_access = span.src_access,
            .dst_stage = dst_stage,
            .dst_access = dst_access,
            .clears_write = true,
            .clears_read = false,
        });
        hit = true;
    }

    if (check_read_access && !r->read_ranges.Empty() && r->read_ranges.Overlaps(q_start, q_end)) {
        AddPendingBarrier(PendingBufferBarrier{
            .handle = handle,
            .offset = q_start,
            .size = size,
            .src_stage = r->read_stages,
            .src_access = vk::AccessFlagBits2::eNone,
            .dst_stage = dst_stage,
            .dst_access = vk::AccessFlagBits2::eNone,
            .clears_write = false,
            .clears_read = true,
        });
        hit = true;
    }

    return hit;
}

bool Runtime::BarrierPendingBufferWrites(vk::PipelineStageFlags2 dst_stage,
                                         vk::AccessFlags2 dst_access) {
    if (active_write_spans_ == 0) {
        return false;
    }
    bool hit = false;
    for (const auto& r : resources) {
        for (const auto& span : r.writes) {
            if ((span.vis_stage & dst_stage) != dst_stage ||
                (span.vis_access & dst_access) != dst_access) {
                pending_dma_active_ = true;
                pending_dma_src_stage_ |= span.src_stage;
                pending_dma_src_access_ |= span.src_access;
                pending_dma_dst_stage_ |= dst_stage;
                pending_dma_dst_access_ |= dst_access;
                hit = true;
            }
        }
    }
    return hit;
}

void Runtime::AccessBuffer(const VideoCore::Buffer* handle, u64 offset, u64 size,
                           vk::PipelineStageFlags2 src_stage, vk::AccessFlags2 src_access,
                           u32 atomic_tag) {
    if (size == 0) {
        return;
    }

    constexpr static vk::AccessFlags2 READ_MASK =
        vk::AccessFlagBits2::eIndexRead | vk::AccessFlagBits2::eVertexAttributeRead |
        vk::AccessFlagBits2::eUniformRead | vk::AccessFlagBits2::eShaderRead |
        vk::AccessFlagBits2::eColorAttachmentRead |
        vk::AccessFlagBits2::eDepthStencilAttachmentRead | vk::AccessFlagBits2::eTransferRead |
        vk::AccessFlagBits2::eMemoryRead;

    constexpr static vk::AccessFlags2 WRITE_MASK =
        vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eColorAttachmentWrite |
        vk::AccessFlagBits2::eDepthStencilAttachmentWrite | vk::AccessFlagBits2::eTransferWrite |
        vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eTransformFeedbackWriteEXT;

    if (handle == untracked_buffer || handle == front_untracked_buffer) {
        ASSERT_MSG(!(src_access & WRITE_MASK), "Write reported for the untracked buffer");
        ++untracked_skips;
        return;
    }
    if (handle->is_stream_buffer && !(src_access & WRITE_MASK)) {
        return;
    }

    MakeCurrent(handle);

    const Interval range = {
        .start = offset,
        .end = offset + size,
    };

    if (const auto w_acc = src_access & WRITE_MASK; w_acc) {
        handle->rt_write_gen = rt_bar_gen_;
        ApplyWriteOverlay(*resource, range.start, range.end, true, src_stage, w_acc, atomic_tag);
    }

    if (atomic_tag == 0 && (src_access & READ_MASK)) {
        if (covered_range_skip) {
            ++barrier_adds;
            for (const auto& m : resource->read_memo) {
                if (m.end != 0 && m.start <= range.start && range.end <= m.end) {
                    ++barrier_skips;
                    resource->read_stages |= src_stage;
                    return;
                }
            }
            if (const auto it = resource->read_ranges.FindCovering(range.start, range.end);
                it != resource->read_ranges.end()) {
                ++barrier_skips;
                resource->read_memo[resource->read_memo_next++ & 7u] = {it->start, it->end};
                resource->read_stages |= src_stage;
                return;
            }
            resource->read_memo[resource->read_memo_next++ & 7u] = {range.start, range.end};
        }
        const bool was_empty = resource->read_ranges.Empty();
        resource->read_ranges.Add(range);
        resource->read_stages |= src_stage;
        if (was_empty && !resource->read_ranges.Empty()) {
            ++active_read_resources_;
        }
    }
}

void Runtime::FlushBarriers() {
    if (pending_buffer_barriers.empty() && !pending_dma_active_ && image_barriers.empty()) {
        return;
    }

    boost::container::small_vector<vk::BufferMemoryBarrier2, 16> vk_buf_barriers;
    vk_buf_barriers.reserve(pending_buffer_barriers.size());
    u64 raw_cnt = 0;
    u64 war_cnt = 0;
    u64 raw_copy_cnt = 0;
    u64 raw_comp_cnt = 0;
    u64 raw_gfx_cnt = 0;

    for (const auto& pb : pending_buffer_barriers) {
        const u64 max_sz = pb.handle->SizeBytes();
        if (pb.offset < max_sz) {
            const u64 clamped_sz = std::min(pb.size, max_sz - pb.offset);
            if (clamped_sz > 0) {
                vk_buf_barriers.push_back(vk::BufferMemoryBarrier2{
                    .srcStageMask = pb.src_stage,
                    .srcAccessMask = pb.src_access,
                    .dstStageMask = pb.dst_stage,
                    .dstAccessMask = pb.dst_access,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .buffer = pb.handle->Handle(),
                    .offset = pb.offset,
                    .size = clamped_sz,
                });
                if (pb.clears_write) {
                    ++raw_cnt;
                    if (pb.src_stage &
                        (vk::PipelineStageFlagBits2::eCopy | vk::PipelineStageFlagBits2::eClear)) {
                        ++raw_copy_cnt;
                    }
                    if (pb.src_stage & vk::PipelineStageFlagBits2::eComputeShader) {
                        ++raw_comp_cnt;
                    }
                    if (pb.src_stage & vk::PipelineStageFlagBits2::eAllGraphics) {
                        ++raw_gfx_cnt;
                    }
                } else if (pb.clears_read) {
                    ++war_cnt;
                }
            }
        }
        if (BufferBarriers* r = FindResource(pb.handle); r != nullptr) {
            if (pb.clears_write) {
                ApplyWriteOverlay(*r, pb.offset, pb.offset + pb.size, false, pb.dst_stage,
                                  pb.dst_access);
            }
            if (pb.clears_read && !r->read_ranges.Empty()) {
                r->read_ranges.Subtract(pb.offset, pb.offset + pb.size);
                for (auto& m : r->read_memo) {
                    m.end = 0;
                }
                if (r->read_ranges.Empty()) {
                    r->read_stages = {};
                    if (active_read_resources_ > 0) {
                        --active_read_resources_;
                    }
                }
            }
        }
    }

    vk::MemoryBarrier2 dma_mem{};
    if (pending_dma_active_) {
        dma_mem = vk::MemoryBarrier2{
            .srcStageMask = pending_dma_src_stage_,
            .srcAccessMask = pending_dma_src_access_,
            .dstStageMask = pending_dma_dst_stage_,
            .dstAccessMask = pending_dma_dst_access_,
        };
        for (auto& r : resources) {
            for (auto& span : r.writes) {
                span.vis_stage |= pending_dma_dst_stage_;
                span.vis_access |= pending_dma_dst_access_;
            }
        }
    }

    vk::DependencyInfo dep_info{};
    if (pending_dma_active_) {
        dep_info.memoryBarrierCount = 1u;
        dep_info.pMemoryBarriers = &dma_mem;
    }
    if (!vk_buf_barriers.empty()) {
        dep_info.bufferMemoryBarrierCount = static_cast<u32>(vk_buf_barriers.size());
        dep_info.pBufferMemoryBarriers = vk_buf_barriers.data();
    }
    if (!image_barriers.empty()) {
        dep_info.imageMemoryBarrierCount = static_cast<u32>(image_barriers.size());
        dep_info.pImageMemoryBarriers = image_barriers.data();
    }

    if (!dep_info.memoryBarrierCount && !dep_info.bufferMemoryBarrierCount &&
        !dep_info.imageMemoryBarrierCount) {
        pending_buffer_barriers.clear();
        pending_dma_active_ = false;
        pending_dma_src_stage_ = {};
        pending_dma_src_access_ = {};
        pending_dma_dst_stage_ = {};
        pending_dma_dst_access_ = {};
        return;
    }

    const bool ended_render = scheduler.IsRendering();
    scheduler.EndRendering();
    {
        ScopedGpuProfZone prof{scheduler, Scheduler::GpuProfKind::Barrier};
        ASSERT(dep_info.memoryBarrierCount <= 1);
        scheduler.PipelineBarrier2(
            dep_info.memoryBarrierCount ? dep_info.pMemoryBarriers : nullptr,
            {dep_info.pBufferMemoryBarriers, dep_info.bufferMemoryBarrierCount},
            {dep_info.pImageMemoryBarriers, dep_info.imageMemoryBarrierCount});
    }

    VideoCore::g_perf_stats.rt_flush_barriers.fetch_add(1, std::memory_order_relaxed);
    if (ended_render) {
        VideoCore::g_perf_stats.rt_flush_endrender.fetch_add(1, std::memory_order_relaxed);
    }
    if (raw_cnt) {
        VideoCore::g_perf_stats.rt_flush_buf_raw.fetch_add(raw_cnt, std::memory_order_relaxed);
    }
    if (raw_copy_cnt) {
        VideoCore::g_perf_stats.rt_raw_copy.fetch_add(raw_copy_cnt, std::memory_order_relaxed);
    }
    if (raw_comp_cnt) {
        VideoCore::g_perf_stats.rt_raw_comp.fetch_add(raw_comp_cnt, std::memory_order_relaxed);
    }
    if (raw_gfx_cnt) {
        VideoCore::g_perf_stats.rt_raw_gfx.fetch_add(raw_gfx_cnt, std::memory_order_relaxed);
    }
    if (war_cnt) {
        VideoCore::g_perf_stats.rt_flush_buf_war.fetch_add(war_cnt, std::memory_order_relaxed);
    }
    if (pending_dma_active_) {
        VideoCore::g_perf_stats.rt_flush_dma_mem.fetch_add(1, std::memory_order_relaxed);
    }
    if (!dep_info.memoryBarrierCount && !dep_info.bufferMemoryBarrierCount &&
        dep_info.imageMemoryBarrierCount) {
        VideoCore::g_perf_stats.rt_flush_img_only.fetch_add(1, std::memory_order_relaxed);
    }
    if (dep_info.imageMemoryBarrierCount) {
        VideoCore::g_perf_stats.rt_flush_img_barriers.fetch_add(dep_info.imageMemoryBarrierCount,
                                                                std::memory_order_relaxed);
    }

    pending_buffer_barriers.clear();
    image_barriers.clear();
    pending_dma_active_ = false;
    pending_dma_src_stage_ = {};
    pending_dma_src_access_ = {};
    pending_dma_dst_stage_ = {};
    pending_dma_dst_access_ = {};
}

void Runtime::FlushOnSubmit() {
    FlushBarriers();

    vk::PipelineStageFlags2 src_stage{};
    vk::AccessFlags2 src_access{};
    for (const auto& r : resources) {
        if (!r.read_ranges.Empty()) {
            src_stage |= r.read_stages;
        }
        for (const auto& span : r.writes) {
            src_stage |= span.src_stage;
            src_access |= span.src_access;
        }
    }
    if (src_stage) {
        const vk::MemoryBarrier2 submit_mem{
            .srcStageMask = src_stage,
            .srcAccessMask = src_access,
            .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .dstAccessMask = src_access
                                 ? (vk::AccessFlagBits2::eMemoryRead |
                                    vk::AccessFlagBits2::eMemoryWrite)
                                 : vk::AccessFlagBits2::eNone,
        };
        const bool ended_render = scheduler.IsRendering();
        scheduler.EndRendering();
        {
            ScopedGpuProfZone prof{scheduler, Scheduler::GpuProfKind::Barrier};
            scheduler.PipelineBarrier2(&submit_mem, {}, {});
        }
        VideoCore::g_perf_stats.rt_flush_barriers.fetch_add(1, std::memory_order_relaxed);
        if (ended_render) {
            VideoCore::g_perf_stats.rt_flush_endrender.fetch_add(1, std::memory_order_relaxed);
        }
        VideoCore::g_perf_stats.rt_flush_sub_mem.fetch_add(1, std::memory_order_relaxed);
        VideoCore::g_perf_stats.rt_flush_eall.fetch_add(1, std::memory_order_relaxed);
    }

    resources.clear();
    ++rt_bar_gen_;
    resource = nullptr;
    active_write_spans_ = 0;
    active_read_resources_ = 0;
    pending_buffer_barriers.clear();
    image_barriers.clear();
    pending_dma_active_ = false;
    pending_dma_src_stage_ = {};
    pending_dma_src_access_ = {};
    pending_dma_dst_stage_ = {};
    pending_dma_dst_access_ = {};
}

Runtime::BufferBarriers* Runtime::FindResource(const VideoCore::Buffer* handle) {
    if (handle->rt_bar_gen == rt_bar_gen_) [[likely]] {
        return &resources[handle->rt_bar_idx];
    }
    return nullptr;
}

void Runtime::MakeCurrent(const VideoCore::Buffer* handle) {
    if (handle->rt_bar_gen == rt_bar_gen_) [[likely]] {
        resource = &resources[handle->rt_bar_idx];
        return;
    }
    handle->rt_bar_idx = static_cast<u32>(resources.size());
    handle->rt_bar_gen = rt_bar_gen_;
    resource = &resources.emplace_back(handle);
}

void Runtime::AddPendingBarrier(const PendingBufferBarrier& barrier) {
    for (auto& existing : pending_buffer_barriers) {
        if (existing.handle == barrier.handle && existing.offset == barrier.offset &&
            existing.size == barrier.size) {
            existing.src_stage |= barrier.src_stage;
            existing.src_access |= barrier.src_access;
            existing.dst_stage |= barrier.dst_stage;
            existing.dst_access |= barrier.dst_access;
            existing.clears_write |= barrier.clears_write;
            existing.clears_read |= barrier.clears_read;
            return;
        }
    }
    pending_buffer_barriers.push_back(barrier);
}

void Runtime::ApplyWriteOverlay(BufferBarriers& bb, u64 start, u64 end, bool is_new_write,
                                vk::PipelineStageFlags2 stage, vk::AccessFlags2 access,
                                u32 atomic_tag) {
    static constexpr size_t kMaxWriteSpans = 64;
    const size_t old_count = bb.writes.size();
    boost::container::small_vector<WriteSpan, kMaxWriteSpans + 4> next;

    vk::PipelineStageFlags2 merged_src_stage = stage;
    vk::AccessFlags2 merged_src_access = access;
    u32 merged_atomic_tag = atomic_tag;

    for (const auto& s : bb.writes) {
        if (s.end <= start || s.start >= end) {
            next.push_back(s);
            continue;
        }
        if (s.start < start) {
            next.push_back(WriteSpan{
                .start = s.start,
                .end = start,
                .src_stage = s.src_stage,
                .src_access = s.src_access,
                .vis_stage = s.vis_stage,
                .vis_access = s.vis_access,
                .atomic_tag = s.atomic_tag,
            });
        }
        if (is_new_write) {
            if ((s.vis_stage & stage) != stage || (s.vis_access & access) != access) {
                merged_src_stage |= s.src_stage;
                merged_src_access |= s.src_access;
                if (s.atomic_tag != atomic_tag || s.src_stage != stage) {
                    merged_atomic_tag = 0;
                }
            }
        } else {
            next.push_back(WriteSpan{
                .start = std::max(s.start, start),
                .end = std::min(s.end, end),
                .src_stage = s.src_stage,
                .src_access = s.src_access,
                .vis_stage = s.vis_stage | stage,
                .vis_access = s.vis_access | access,
                .atomic_tag = 0,
            });
        }
        if (s.end > end) {
            next.push_back(WriteSpan{
                .start = end,
                .end = s.end,
                .src_stage = s.src_stage,
                .src_access = s.src_access,
                .vis_stage = s.vis_stage,
                .vis_access = s.vis_access,
                .atomic_tag = s.atomic_tag,
            });
        }
    }

    if (is_new_write) {
        bool merged_adjacent = false;
        for (auto& tail : next) {
            if (!tail.vis_stage && !tail.vis_access && tail.src_stage == merged_src_stage &&
                tail.src_access == merged_src_access && tail.atomic_tag == merged_atomic_tag &&
                (tail.end == start || tail.start == end)) {
                tail.start = std::min(tail.start, start);
                tail.end = std::max(tail.end, end);
                merged_adjacent = true;
                break;
            }
        }
        if (!merged_adjacent) {
            next.push_back(WriteSpan{
                .start = start,
                .end = end,
                .src_stage = merged_src_stage,
                .src_access = merged_src_access,
                .vis_stage = {},
                .vis_access = {},
                .atomic_tag = merged_atomic_tag,
            });
        }
    }

    if (next.size() > kMaxWriteSpans) {
        WriteSpan combined = next.front();
        for (size_t i = 1; i < next.size(); ++i) {
            combined.start = std::min(combined.start, next[i].start);
            combined.end = std::max(combined.end, next[i].end);
            combined.src_stage |= next[i].src_stage;
            combined.src_access |= next[i].src_access;
            combined.vis_stage &= next[i].vis_stage;
            combined.vis_access &= next[i].vis_access;
            if (next[i].atomic_tag != combined.atomic_tag ||
                next[i].src_stage != combined.src_stage) {
                combined.atomic_tag = 0;
            }
        }
        bb.writes.assign(1, combined);
    } else {
        bb.writes.assign(next.begin(), next.end());
    }

    active_write_spans_ = active_write_spans_ - old_count + bb.writes.size();
}

} // namespace Vulkan
