// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <memory>
#include <span>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/renderer_vulkan/vk_fsr3_backend.h"
#include "video_core/texture_cache/types.h"

#include <FidelityFX/host/ffx_frameinterpolation.h>
#include <FidelityFX/host/ffx_fsr3upscaler.h>
#include <FidelityFX/host/ffx_opticalflow.h>

namespace VideoCore {
struct Image;
class TextureCache;
}

namespace Vulkan {
class Instance;
class Runtime;
class Scheduler;
} // namespace Vulkan

namespace Vulkan::Fsr3 {

inline constexpr u64 kHashDepthLinearize = 0x000000000dac375bULL;
inline constexpr u64 kHashGenLinFloatDepth = 0x000000006809cccbULL;
inline constexpr u64 kHashMbDownsampleHalf = 0x000000002655cbd4ULL;
inline constexpr u64 kHashTaaApply = 0x000000004595ddd5ULL;
inline constexpr u64 kHashTaaApplyUpsample = 0x00000000282474e9ULL;
inline constexpr u64 kHashTaaSharpen = 0x0000000017f7e64aULL;
inline constexpr u64 kHashTonemapFinal = 0x00000000f71f0962ULL;

enum class ReactiveMode : u8 {
    Luna = 0,
    Auto = 1,
    Off = 2,
};

struct PassConfig {
    bool enabled{false};
    float sharpness{0.5f};
    bool allow_fp16{false};
    ReactiveMode reactive_mode{ReactiveMode::Luna};
    bool debug_view{false};
};

struct FgConfig {
    bool enabled{false};
    bool debug_view{false};
    bool tear_lines{false};
};

struct HudlessRawView {
    vk::Image image{};
    vk::ImageView view{};
    vk::Format view_format{vk::Format::eUndefined};
    u32 width{0};
    u32 height{0};
};

struct FgFrameInputs {
    bool valid{false};
    bool reset{false};
    u32 ring_index{0};
    u32 render_w{0};
    u32 render_h{0};
    u32 upscale_w{0};
    u32 upscale_h{0};
    float frame_delta_ms{16.667f};
    float camera_near{0.1f};
    float camera_far{3800.0f};
    float camera_fov_y_rad{1.04719755f};
};

struct BoundImageSlot {
    VideoCore::ImageId image_id{};
    vk::ImageView view{};
    bool is_written{false};
    u32 slot_index{0};
};

struct ComputePassInput {
    u64 pgm_hash{0};
    u32 dim_x{0};
    u32 dim_y{0};
    u32 dim_z{0};
    std::span<const BoundImageSlot> images;
    std::span<const u32> cb0_dwords;
};

/// Orchestrates FidelityFX FSR 3.1.4 + RCAS interception of Luna Engine's TAA passes.
class Fsr3Pass {
public:
    Fsr3Pass(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
             VideoCore::TextureCache& texture_cache);
    ~Fsr3Pass();

    Fsr3Pass(const Fsr3Pass&) = delete;
    Fsr3Pass& operator=(const Fsr3Pass&) = delete;

    /// Caches the hardware depth target (D32SfloatS8Uint) and near/far clip planes observed on
    /// PS_DepthLinearize / PS_GenLinFloatDepth.
    void ObserveDepthLinearize(VideoCore::ImageId depth_id, std::span<const u32> cb0_dwords);

    /// Intercepts CS_TemporalAaApply / CS_TemporalAaApplyUpsample / CS_TemporalAaSharpen.
    /// Returns true if FSR3/RCAS handled the dispatch (original CS should be skipped).
    bool TryExecuteCompute(const ComputePassInput& input, const PassConfig& cfg);

    /// Runs FSR 3.1.4 Optical Flow + Frame Interpolation on the finalized backbuffer image
    /// (called on draw_scheduler inside Presenter::PrepareFrameImpl).
    /// When @p hudless_color is non-null, OF and FI use it as the pre-UI interpolation source while
    /// keeping @p present_color as the UI-composited backbuffer.
    /// Returns true if @p out_interp now holds a valid interpolated frame.
    bool ExecuteFrameGen(ExternalImageResource& present_color, FfxSurfaceFormat present_format,
                         ExternalImageResource* hudless_color, ExternalImageResource& out_interp,
                         FfxSurfaceFormat interp_format, u32 width, u32 height, bool is_hdr,
                         const FgConfig& cfg, float* out_frame_delta_ms = nullptr);

    void SetFrameGenEnabled(bool enabled) noexcept {
        fg_enabled_ = enabled;
    }

    [[nodiscard]] bool IsFrameGenEnabled() const noexcept {
        return fg_enabled_;
    }

    /// Registers a VideoOut swapchain guest address for universal pre-UI HUD-less capture.
    void RegisterVideoOutAddress(VAddr guest_addr) noexcept {
        if (guest_addr == 0) {
            return;
        }
        for (u32 i = 0; i < vo_addr_count_; ++i) {
            if (vo_addrs_[i] == guest_addr) {
                return;
            }
        }
        if (vo_addr_count_ < vo_addrs_.size()) {
            vo_addrs_[vo_addr_count_++] = guest_addr;
        }
    }

    [[nodiscard]] bool IsVideoOutAddress(VAddr guest_addr) const noexcept {
        if (guest_addr == 0) {
            return false;
        }
        for (u32 i = 0; i < vo_addr_count_; ++i) {
            if (vo_addrs_[i] == guest_addr) {
                return true;
            }
        }
        return false;
    }

    /// Signals start of a new frame's post-process/VO sequence (resets per-frame HUD-less latch).
    u64 GetTaaApplySeq() const noexcept {
        return taa_apply_seq_;
    }

    /// Copies the finalized post-tonemap / pre-UI VideoOut image into a persistent 2-slot ring
    /// keyed by guest address, restoring @p vo_img back to its original layout/state afterward.
    bool CaptureHudlessSnapshot(VideoCore::Image& vo_img);

    /// Returns a cached image view (with @p view_fmt and alpha swizzled to One) for the HUD-less
    /// raw snapshot matching @p guest_addr, if captured for the current frame.
    bool AcquireHudlessRawView(VAddr guest_addr, vk::Format view_fmt, HudlessRawView& out);

    /// Releases GPU resources cleanly before Vulkan device teardown.
    void Shutdown();

private:
    bool EnsureContext(u32 max_render_w, u32 max_render_h, u32 max_upscale_w, u32 max_upscale_h,
                       bool allow_fp16);
    void DestroyContext();
    bool EnsureFgContexts(u32 display_w, u32 display_h, u32 of_w, u32 of_h, u32 max_render_w,
                          u32 max_render_h, FfxSurfaceFormat present_format,
                          FfxSurfaceFormat interp_format, bool is_hdr);
    void DestroyFgContexts();
    void DestroyHudlessRaw();
    void ObserveMbDownsampleHalf(const ComputePassInput& input);
    bool EnsurePluginContext(u32 render_w, u32 render_h, u32 upscale_w, u32 upscale_h,
                             u32 max_render_w, u32 max_render_h, u32 max_upscale_w,
                             u32 max_upscale_h);
    void DestroyPluginContext();
    bool HandleTaaApplyPlugin(const ComputePassInput& input, const PassConfig& cfg,
                              VideoCore::Image& color_img, VideoCore::Image& mv_img,
                              VideoCore::Image& depth_img, VideoCore::Image& output_img,
                              vk::ImageView color_view, vk::ImageView mv_view,
                              vk::ImageView depth_view, vk::ImageView output_view,
                              VideoCore::Image* opaque_img, vk::ImageView opaque_view,
                              u32 render_w, u32 render_h, u32 upscale_w, u32 upscale_h,
                              float jx, float jy, bool reset, float frame_delta_ms);
    bool HandleTaaApply(const ComputePassInput& input, const PassConfig& cfg);
    bool HandleTaaSharpen(const ComputePassInput& input, const PassConfig& cfg);

    const Instance& instance_;
    Scheduler& scheduler_;
    Runtime& runtime_;
    VideoCore::TextureCache& texture_cache_;

    std::unique_ptr<Backend> backend_;
    FfxFsr3UpscalerContext fsr_ctx_{};
    bool ctx_created_{false};
    bool first_frame_after_create_{true};
    bool ctx_allow_fp16_{false};
    u32 ctx_max_render_w_{0};
    u32 ctx_max_render_h_{0};
    u32 ctx_max_upscale_w_{0};
    u32 ctx_max_upscale_h_{0};

    ManagedImage reactive_mask_tex_{};
    ManagedImage pre_mb_color_tex_{};
    ManagedImage plugin_color_rgba16f_tex_{};
    ManagedImage plugin_output_rgba16f_tex_{};
    bool plugin_ctx_created_{false};
    bool plugin_fg_ctx_created_{false};
    u32 plugin_render_w_{0};
    u32 plugin_render_h_{0};
    u32 plugin_upscale_w_{0};
    u32 plugin_upscale_h_{0};
    u32 plugin_fg_display_w_{0};
    u32 plugin_fg_display_h_{0};
    u32 plugin_fg_render_w_{0};
    u32 plugin_fg_render_h_{0};
    vk::Format plugin_fg_format_{vk::Format::eUndefined};
    VideoCore::ImageId plugin_last_depth_id_{};
    u64 plugin_last_depth_uid_{0};
    vk::ImageView plugin_last_depth_view_{};
    VideoCore::ImageId plugin_last_mv_id_{};
    u64 plugin_last_mv_uid_{0};
    vk::ImageView plugin_last_mv_view_{};
    float plugin_last_jx_{0.0f};
    float plugin_last_jy_{0.0f};
    bool plugin_last_fg_valid_{false};
    bool plugin_first_apply_logged_{false};
    std::array<ManagedImage, 2> dilated_depth_tex_{};
    std::array<ManagedImage, 2> dilated_mv_tex_{};
    std::array<ManagedImage, 2> reconstructed_depth_tex_{};
    std::array<ManagedImage, 2> of_clean_tex_{};
    std::array<bool, 2> of_clean_valid_{};
    ManagedImage of_clean_scaled_tex_{};
    u32 shared_ring_idx_{0};
    FgFrameInputs last_fg_inputs_{};
    bool has_pending_fg_reset_{false};
    bool has_pre_mb_color_{false};
    u32 pre_mb_color_w_{0};
    u32 pre_mb_color_h_{0};

    // Optical Flow + Frame Interpolation state (shares backend_ with upscaler).
    FfxOpticalflowContext of_ctx_{};
    FfxFrameInterpolationContext fi_ctx_{};
    bool fg_ctx_created_{false};
    bool fg_unsupported_logged_{false};
    bool first_fg_frame_{true};
    bool first_fg_logged_{false};
    bool fg_is_hdr_{false};
    u32 fg_display_w_{0};
    u32 fg_display_h_{0};
    u32 fg_of_w_{0};
    u32 fg_of_h_{0};
    u32 fg_max_render_w_{0};
    u32 fg_max_render_h_{0};
    FfxSurfaceFormat fg_present_format_{FFX_SURFACE_FORMAT_UNKNOWN};
    FfxSurfaceFormat fg_interp_format_{FFX_SURFACE_FORMAT_UNKNOWN};
    ManagedImage of_vector_tex_{};
    ManagedImage of_vector_scaled_tex_{};
    ManagedImage of_scd_tex_{};
    u64 fg_frame_id_{0};
    u64 fg_dispatched_frames_{0};
    u64 fg_reset_frames_{0};
    u64 fg_hudless_frames_{0};
    u64 taa_apply_seq_{0};
    bool fg_enabled_{false};
    bool of_prev_used_clean_{false};
    bool first_of_clean_logged_{false};
    bool first_hudless_logged_{false};
    std::array<VAddr, 8> vo_addrs_{};
    u32 vo_addr_count_{0};

    struct HudlessRawSlot {
        vk::Image image{};
        VmaAllocation allocation{};
        vk::ImageView cached_view{};
        vk::Format cached_view_fmt{vk::Format::eUndefined};
        vk::Format image_fmt{vk::Format::eUndefined};
        u32 width{0};
        u32 height{0};
        VAddr guest_addr{0};
        vk::ImageLayout layout{vk::ImageLayout::eUndefined};
        bool valid{false};
    };
    std::array<HudlessRawSlot, 2> hudless_raw_{};
    u32 hudless_next_slot_{0};

    VideoCore::ImageId cached_depth_id_{};
    u64 cached_depth_uid_{0};
    VAddr cached_depth_addr_{0};
    u32 cached_depth_size_{0};
    float camera_near_{0.1f};
    float camera_far_{3800.0f};
    float camera_fov_y_rad_{1.04719755f};

    std::chrono::steady_clock::time_point last_dispatch_time_{};
    bool has_last_dispatch_time_{false};
    bool unsupported_logged_{false};
    bool depth_miss_logged_{false};
    bool first_apply_logged_{false};
    bool first_sharpen_logged_{false};
    bool first_pre_mb_logged_{false};
};

} // namespace Vulkan::Fsr3
