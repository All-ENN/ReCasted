// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <deque>
#include <memory>
#include <string>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

#include <FidelityFX/host/ffx_fsr3upscaler.h>
#include <FidelityFX/host/ffx_interface.h>

VK_DEFINE_HANDLE(VmaAllocation)

namespace Vulkan {
class Instance;
class Runtime;
class Scheduler;
} // namespace Vulkan

namespace Vulkan::Fsr3 {

struct ExternalImageResource {
    vk::Image image{};
    vk::ImageView srv_view{};
    vk::ImageView uav_view{};
    vk::Format vk_format{vk::Format::eUndefined};
    vk::ImageAspectFlags aspect{vk::ImageAspectFlagBits::eColor};
    vk::ImageLayout layout{vk::ImageLayout::eGeneral};
    vk::PipelineStageFlags2 stage{vk::PipelineStageFlagBits2::eAllCommands};
    vk::AccessFlags2 access{vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite};
};

struct ManagedImage {
    ExternalImageResource res{};
    VmaAllocation allocation{};
    u32 width{0};
    u32 height{0};
    FfxSurfaceFormat format{FFX_SURFACE_FORMAT_UNKNOWN};
};

/// Lightweight Vulkan backend for FidelityFX FSR 3.1.4 built directly on Scheduler + VMA +
/// DescriptorHeap.
class Backend {
public:
    Backend(const Instance& instance, Scheduler& scheduler, Runtime& runtime, bool allow_fp16);
    ~Backend();

    Backend(const Backend&) = delete;
    Backend& operator=(const Backend&) = delete;

    /// Populates FfxInterface callbacks pointing to this Backend instance.
    [[nodiscard]] FfxInterface MakeFfxInterface();

    /// Updates runtime FP16 toggle reported by fpGetDeviceCapabilities.
    void SetAllowFp16(bool allow_fp16) noexcept {
        allow_fp16_ = allow_fp16;
    }

    [[nodiscard]] bool AllowFp16() const noexcept {
        return allow_fp16_;
    }

    /// Allocates or resizes a managed 2D texture from an FfxCreateResourceDescription (reactive + shared FSR3 surfaces).
    bool EnsureManagedImage(ManagedImage& img, const FfxCreateResourceDescription& desc);

    /// Defers GPU destruction of a managed texture.
    void DestroyManagedImage(ManagedImage& img);

    /// Dispatches custom Luna Engine reactive mask generation (Forward YCoCg luma vs PostOpaque YCoCg luma + TAA mask).
    bool DispatchLunaReactiveMask(ExternalImageResource& post_alpha_srv,
                                  ExternalImageResource& post_opaque_srv,
                                  ExternalImageResource& taa_mask_srv,
                                  ExternalImageResource& out_reactive_uav, u32 width, u32 height,
                                  bool use_taa_mask, float scale = 3.0f, float threshold = 0.02f,
                                  float max_reactive = 0.90f);

    /// Dispatches standalone FidelityFX RCAS pass (supports Native AA, Upsample, and Neo 2x Downsample).
    bool DispatchStandaloneRcas(ExternalImageResource& input_srv,
                                ExternalImageResource& output_uav, u32 width, u32 height,
                                float sharpness);

    /// Dispatches depth-aware, HUD-safe post-FG motion blur in-place via @p scratch.
    bool DispatchPostMotionBlur(ExternalImageResource& color_inplace,
                                ExternalImageResource& present_srv,
                                ExternalImageResource* hudless_srv,
                                ExternalImageResource& dilated_mv_srv,
                                ExternalImageResource& dilated_depth_srv, ManagedImage& scratch,
                                FfxSurfaceFormat format, u32 width, u32 height, float strength,
                                float max_radius_px, float camera_near, float camera_far,
                                bool is_hdr, bool is_real_frame);

    /// Scales an R16G16_SINT Optical Flow vector image by integer @p scale into @p dst (for
    /// half-res OpticalFlow where displaySize/blockSize stays consistent with FI callbacks).
    bool DispatchScaleOfVector(ExternalImageResource& src_srv, ExternalImageResource& dst_uav,
                               u32 width, u32 height, s32 scale);

    /// Copies @p src into @p dst before in-place post-processing (e.g. Motion Blur) mutates @p src,
    /// then restores @p src to its original layout for the immediately following guest dispatch.
    bool SnapshotExternalImage(ExternalImageResource& src, ManagedImage& dst,
                               FfxSurfaceFormat format, u32 width, u32 height,
                               const wchar_t* name);

    /// Copies (when sizes match) or blits (with linear filter fallback to nearest) @p src into
    /// @p dst at @p dst_w x @p dst_h, then restores @p src to its original layout.
    bool BlitExternalImage(ExternalImageResource& src, ManagedImage& dst, FfxSurfaceFormat format,
                           u32 src_w, u32 src_h, u32 dst_w, u32 dst_h, const wchar_t* name);

    /// Waits for GPU idle and releases any remaining backend objects (for clean shutdown).
    void Shutdown();

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
    bool allow_fp16_{false};
};

/// Returns true if the Vulkan physical/logical device supports all features and image formats
/// required by FSR 3.1.4 + RCAS; optionally populates out_reason on failure.
[[nodiscard]] bool CheckDeviceSupport(const Instance& instance, std::string* out_reason = nullptr);

/// Returns true if the Vulkan device supports the additional formats required by FSR 3.1.4
/// Optical Flow and Frame Interpolation (e.g. R16G16_SINT storage images).
[[nodiscard]] bool CheckFrameGenSupport(const Instance& instance, std::string* out_reason = nullptr);

/// Returns true if @p fmt can be used as a Frame Interpolation output image (optimal tiling).
[[nodiscard]] bool IsFrameGenStorageFormatSupported(const Instance& instance, vk::Format fmt);

/// Builds an FfxResource wrapping a caller-owned ExternalImageResource.
[[nodiscard]] FfxResource MakeExternalFfxResource(ExternalImageResource* ext,
                                                  FfxSurfaceFormat format, u32 width, u32 height,
                                                  FfxResourceUsage usage, const wchar_t* name);

} // namespace Vulkan::Fsr3
