// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/renderer_vulkan/vk_fsr3_pass.h"
#include "imgui/perf_overlay.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <FidelityFX/gpu/fsr3upscaler/ffx_fsr3upscaler_resources.h>
#include <vk_mem_alloc.h>

#include "common/logging/log.h"
#include "video_core/amdgpu/resource.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_upscaler_plugin.h"
#include "video_core/skipcache/skipcache.h"
#include "video_core/texture_cache/image.h"
#include "video_core/texture_cache/image_view.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Vulkan::Fsr3 {
namespace {

float BitsToFloat(u32 dw) noexcept {
    float f = 0.0f;
    std::memcpy(&f, &dw, sizeof(f));
    return f;
}

void FfxMessageCallback(FfxMsgType type, const wchar_t* message) {
    if (!message) {
        return;
    }
    std::string narrow;
    for (const wchar_t* p = message; *p != L'\0' && narrow.size() < 512; ++p) {
        const wchar_t ch = *p;
        narrow.push_back((ch >= 0x20 && ch < 0x7f) ? static_cast<char>(ch) : '?');
    }
    if (type == FFX_MESSAGE_TYPE_ERROR) {
        LOG_ERROR(Render_Vulkan, "[FSR3] {}", narrow);
    } else {
        LOG_WARNING(Render_Vulkan, "[FSR3] {}", narrow);
    }
}

void InitExternalFromImage(const VideoCore::Image& img, vk::ImageView srv_view,
                           vk::ImageView uav_view, ExternalImageResource& out) {
    out = {};
    if (!img.backing) {
        return;
    }
    out.image = img.GetImage();
    out.srv_view = srv_view ? srv_view : uav_view;
    out.uav_view = uav_view;
    out.vk_format = img.info.pixel_format;
    out.aspect = img.aspect_mask;
    out.layout = img.backing->state.layout;
    out.stage = img.backing->state.pl_stage;
    out.access = img.backing->state.access_mask;
}

void SyncImageState(VideoCore::Image& img, const ExternalImageResource& ext) {
    if (!img.backing) {
        return;
    }
    auto& b = *img.backing;
    if (b.state.layout == ext.layout && b.state.pl_stage == ext.stage &&
        b.state.access_mask == ext.access && b.subresource_states.empty()) {
        return;
    }
    b.state.layout = ext.layout;
    b.state.pl_stage = ext.stage;
    b.state.access_mask = ext.access;
    if (!b.subresource_states.empty()) {
        b.subresource_states.clear();
        b.subres_divergent = 0;
        b.subres_stage_union = {};
    }
    img.BumpStateEpoch();
    VideoCore::Skipcache::Framework::Instance().BumpLayoutGen();
}

void BarrierExternal(vk::CommandBuffer cmd, ExternalImageResource& ext, vk::ImageLayout new_layout,
                     vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access,
                     vk::ImageAspectFlags aspect = vk::ImageAspectFlagBits::eColor) {
    if (!ext.image) {
        return;
    }
    if (ext.layout == new_layout && ext.stage == dst_stage && ext.access == dst_access) {
        return;
    }
    const vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = ext.stage ? ext.stage : vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = ext.access,
        .dstStageMask = dst_stage,
        .dstAccessMask = dst_access,
        .oldLayout = ext.layout,
        .newLayout = new_layout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = ext.image,
        .subresourceRange =
            vk::ImageSubresourceRange{
                .aspectMask = aspect,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
    };
    const vk::DependencyInfo dep{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &barrier,
    };
    cmd.pipelineBarrier2(dep);
    ext.layout = new_layout;
    ext.stage = dst_stage;
    ext.access = dst_access;
}

void BlitExternalToExternal(vk::CommandBuffer cmd, ExternalImageResource& src,
                            ExternalImageResource& dst, u32 width, u32 height) {
    BarrierExternal(cmd, src, vk::ImageLayout::eTransferSrcOptimal,
                    vk::PipelineStageFlagBits2::eBlit, vk::AccessFlagBits2::eTransferRead);
    BarrierExternal(cmd, dst, vk::ImageLayout::eTransferDstOptimal,
                    vk::PipelineStageFlagBits2::eBlit, vk::AccessFlagBits2::eTransferWrite);
    const vk::ImageBlit region{
        .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
        .srcOffsets = std::array<vk::Offset3D, 2>{
            vk::Offset3D{0, 0, 0},
            vk::Offset3D{static_cast<s32>(width), static_cast<s32>(height), 1}},
        .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
        .dstOffsets = std::array<vk::Offset3D, 2>{
            vk::Offset3D{0, 0, 0},
            vk::Offset3D{static_cast<s32>(width), static_cast<s32>(height), 1}},
    };
    cmd.blitImage(src.image, vk::ImageLayout::eTransferSrcOptimal, dst.image,
                  vk::ImageLayout::eTransferDstOptimal, 1, &region, vk::Filter::eNearest);
}

RcUpscalerImage ToPluginImage(const ExternalImageResource& ext, u32 width, u32 height,
                              vk::ImageAspectFlags aspect) {
    return RcUpscalerImage{
        .image = static_cast<VkImage>(ext.image),
        .view = static_cast<VkImageView>(ext.srv_view ? ext.srv_view : ext.uav_view),
        .range =
            VkImageSubresourceRange{
                .aspectMask = static_cast<VkImageAspectFlags>(aspect),
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        .format = static_cast<VkFormat>(ext.vk_format),
        .width = width,
        .height = height,
    };
}

bool IsOfHalfEnabled() {
    static const bool enabled = []() {
        const char* v = std::getenv("RC_FSR3_FG_OF_HALF");
        return v && (v[0] == '1' || v[0] == 'y' || v[0] == 'Y' || v[0] == 't' || v[0] == 'T');
    }();
    return enabled;
}

const BoundImageSlot* FindByFormat(std::span<const BoundImageSlot> slots,
                                   const VideoCore::TextureCache& /*tc*/,
                                   const std::function<const VideoCore::Image*(VideoCore::ImageId)>& resolve,
                                   bool is_written, vk::Format fmt, u32 preferred_slot = UINT32_MAX,
                                   u32 req_w = 0, u32 req_h = 0) {
    const BoundImageSlot* fallback = nullptr;
    for (const auto& s : slots) {
        if (s.is_written != is_written || !s.image_id) {
            continue;
        }
        const VideoCore::Image* img = resolve(s.image_id);
        if (!img || !img->backing || img->info.pixel_format != fmt) {
            continue;
        }
        if (req_w != 0 && req_h != 0 &&
            (img->info.size.width != req_w || img->info.size.height != req_h)) {
            continue;
        }
        if (s.slot_index == preferred_slot) {
            return &s;
        }
        if (!fallback) {
            fallback = &s;
        }
    }
    return fallback;
}

} // namespace

Fsr3Pass::Fsr3Pass(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                   VideoCore::TextureCache& texture_cache)
    : instance_{instance}, scheduler_{scheduler}, runtime_{runtime},
      texture_cache_{texture_cache} {}

Fsr3Pass::~Fsr3Pass() {
    Shutdown();
}

void Fsr3Pass::Shutdown() {
    DestroyPluginContext();
    DestroyContext();
    if (backend_) {
        backend_->Shutdown();
        backend_.reset();
    }
}

void Fsr3Pass::DestroyPluginContext() {
    auto& plugin = UpscalerPlugin::Instance();
    if (UpscalerPlugin* fg_plugin = UpscalerPlugin::ActiveFg();
        plugin_fg_ctx_created_ || (fg_plugin && fg_plugin->HasFgContext())) {
        scheduler_.Finish();
        if (fg_plugin) {
            fg_plugin->FgDestroyContext();
        }
        plugin_fg_ctx_created_ = false;
    }
    if (plugin_ctx_created_ || plugin.HasContext()) {
        scheduler_.Finish();
        plugin.DestroyContext();
        plugin_ctx_created_ = false;
    }
    if (backend_) {
        backend_->DestroyManagedImage(plugin_color_rgba16f_tex_);
        backend_->DestroyManagedImage(plugin_output_rgba16f_tex_);
    }
    plugin_render_w_ = 0;
    plugin_render_h_ = 0;
    plugin_upscale_w_ = 0;
    plugin_upscale_h_ = 0;
    plugin_fg_display_w_ = 0;
    plugin_fg_display_h_ = 0;
    plugin_fg_render_w_ = 0;
    plugin_fg_render_h_ = 0;
    plugin_fg_format_ = vk::Format::eUndefined;
    plugin_last_fg_valid_ = false;
}

bool Fsr3Pass::EnsurePluginContext(u32 render_w, u32 render_h, u32 upscale_w, u32 upscale_h,
                                   u32 max_render_w, u32 max_render_h, u32 max_upscale_w,
                                   u32 max_upscale_h) {
    auto& plugin = UpscalerPlugin::Instance();
    if (!plugin.IsActive()) {
        return false;
    }
    if (plugin_ctx_created_ && plugin_render_w_ == render_w && plugin_render_h_ == render_h &&
        plugin_upscale_w_ == upscale_w && plugin_upscale_h_ == upscale_h) {
        return true;
    }
    DestroyPluginContext();

    if (!backend_) {
        backend_ = std::make_unique<Backend>(instance_, scheduler_, runtime_, false);
    }

    if (plugin.WantsReactiveMask()) {
        FfxCreateResourceDescription rdesc{};
        rdesc.heapType = FFX_HEAP_TYPE_DEFAULT;
        rdesc.resourceDescription.type = FFX_RESOURCE_TYPE_TEXTURE2D;
        rdesc.resourceDescription.format = FFX_SURFACE_FORMAT_R8_UNORM;
        rdesc.resourceDescription.width = max_render_w;
        rdesc.resourceDescription.height = max_render_h;
        rdesc.resourceDescription.depth = 1;
        rdesc.resourceDescription.mipCount = 1;
        rdesc.resourceDescription.usage = FFX_RESOURCE_USAGE_UAV;
        rdesc.initData = {};
        rdesc.initialState = FFX_RESOURCE_STATE_UNORDERED_ACCESS;
        rdesc.name = L"PluginReactiveMask";
        if (!backend_->EnsureManagedImage(reactive_mask_tex_, rdesc)) {
            plugin.Disable("failed to allocate reactive mask image");
            return false;
        }
    }

    if (plugin.NeedsRgba16fIo()) {
        FfxCreateResourceDescription cdesc{};
        cdesc.heapType = FFX_HEAP_TYPE_DEFAULT;
        cdesc.resourceDescription.type = FFX_RESOURCE_TYPE_TEXTURE2D;
        cdesc.resourceDescription.format = FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT;
        cdesc.resourceDescription.width = max_render_w;
        cdesc.resourceDescription.height = max_render_h;
        cdesc.resourceDescription.depth = 1;
        cdesc.resourceDescription.mipCount = 1;
        cdesc.resourceDescription.usage = FFX_RESOURCE_USAGE_UAV;
        cdesc.initialState = FFX_RESOURCE_STATE_UNORDERED_ACCESS;
        cdesc.name = L"PluginColorRGBA16F";

        FfxCreateResourceDescription odesc = cdesc;
        odesc.resourceDescription.width = max_upscale_w;
        odesc.resourceDescription.height = max_upscale_h;
        odesc.name = L"PluginOutputRGBA16F";
        if (!backend_->EnsureManagedImage(plugin_color_rgba16f_tex_, cdesc) ||
            !backend_->EnsureManagedImage(plugin_output_rgba16f_tex_, odesc)) {
            plugin.Disable("failed to allocate RGBA16F I/O images");
            return false;
        }
    }

    const RcUpscalerCreateDesc desc{
        .struct_size = sizeof(RcUpscalerCreateDesc),
        .render_width = render_w,
        .render_height = render_h,
        .upscale_width = upscale_w,
        .upscale_height = upscale_h,
        .max_render_width = max_render_w,
        .max_render_height = max_render_h,
        .max_upscale_width = max_upscale_w,
        .max_upscale_height = max_upscale_h,
        .flags = RC_UPSCALER_CREATE_HDR | RC_UPSCALER_CREATE_DEPTH_INVERTED |
                 RC_UPSCALER_CREATE_LOW_RES_MV,
    };

    scheduler_.EndRendering();
    if (!plugin.CreateContext(scheduler_.CommandBuffer(), desc)) {
        return false;
    }
    plugin_ctx_created_ = true;
    plugin_render_w_ = render_w;
    plugin_render_h_ = render_h;
    plugin_upscale_w_ = upscale_w;
    plugin_upscale_h_ = upscale_h;
    first_frame_after_create_ = true;
    return true;
}

bool Fsr3Pass::HandleTaaApplyPlugin(const ComputePassInput& input, const PassConfig& cfg,
                                    VideoCore::Image& color_img, VideoCore::Image& mv_img,
                                    VideoCore::Image& depth_img, VideoCore::Image& output_img,
                                    vk::ImageView color_view, vk::ImageView mv_view,
                                    vk::ImageView depth_view, vk::ImageView output_view,
                                    VideoCore::Image* opaque_img, vk::ImageView opaque_view,
                                    u32 render_w, u32 render_h, u32 upscale_w, u32 upscale_h,
                                    float jx, float jy, bool reset, float frame_delta_ms) {
    auto& plugin = UpscalerPlugin::Instance();
    const u32 max_render_w = std::max(render_w, color_img.info.size.width);
    const u32 max_render_h = std::max(render_h, color_img.info.size.height);
    const u32 max_upscale_w = std::max(upscale_w, output_img.info.size.width);
    const u32 max_upscale_h = std::max(upscale_h, output_img.info.size.height);

    if (!EnsurePluginContext(render_w, render_h, upscale_w, upscale_h, max_render_w, max_render_h,
                             max_upscale_w, max_upscale_h)) {
        return false;
    }

    runtime_.Transit(&depth_img, vk::ImageLayout::eDepthStencilReadOnlyOptimal,
                     vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderRead);
    runtime_.FlushBarriers();

    scheduler_.EndRendering();
    const vk::CommandBuffer cmd = scheduler_.CommandBuffer();

    ExternalImageResource ext_color{};
    ExternalImageResource ext_mv{};
    ExternalImageResource ext_depth{};
    ExternalImageResource ext_output{};
    InitExternalFromImage(color_img, color_view, {}, ext_color);
    InitExternalFromImage(mv_img, mv_view, {}, ext_mv);
    InitExternalFromImage(depth_img, depth_view, {}, ext_depth);
    InitExternalFromImage(output_img, output_view, output_view, ext_output);
    ext_depth.vk_format = vk::Format::eR32Sfloat;

    bool has_reactive = false;
    ExternalImageResource ext_opaque{};
    ExternalImageResource ext_mask{};
    const bool use_pre_mb =
        has_pre_mb_color_ && pre_mb_color_tex_.res.image && pre_mb_color_tex_.res.srv_view &&
        pre_mb_color_w_ == color_img.info.size.width &&
        pre_mb_color_h_ == color_img.info.size.height;
    has_pre_mb_color_ = false;
    if (plugin.WantsReactiveMask() && opaque_img && opaque_view) {
        InitExternalFromImage(*opaque_img, opaque_view, {}, ext_opaque);
        ExternalImageResource& reactive_color = use_pre_mb ? pre_mb_color_tex_.res : ext_color;
        has_reactive = backend_->DispatchLunaReactiveMask(reactive_color, ext_opaque, ext_mask,
                                                          reactive_mask_tex_.res, render_w,
                                                          render_h, false);
        SyncImageState(*opaque_img, ext_opaque);
    }

    ExternalImageResource* plugin_color = &ext_color;
    ExternalImageResource* plugin_output = &ext_output;
    if (plugin.NeedsRgba16fIo()) {
        BlitExternalToExternal(cmd, ext_color, plugin_color_rgba16f_tex_.res, render_w, render_h);
        plugin_color = &plugin_color_rgba16f_tex_.res;
        plugin_output = &plugin_output_rgba16f_tex_.res;
    }

    // Guarantee contract layouts before plugin dispatch.
    BarrierExternal(cmd, *plugin_color, vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderRead);
    BarrierExternal(cmd, ext_mv, vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderRead);
    BarrierExternal(cmd, ext_depth, vk::ImageLayout::eDepthStencilReadOnlyOptimal,
                    vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderRead,
                    vk::ImageAspectFlagBits::eDepth);
    if (has_reactive) {
        BarrierExternal(cmd, reactive_mask_tex_.res, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits2::eComputeShader,
                        vk::AccessFlagBits2::eShaderRead);
    }
    BarrierExternal(cmd, *plugin_output, vk::ImageLayout::eGeneral,
                    vk::PipelineStageFlagBits2::eComputeShader,
                    vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite);

    RcUpscalerFrame frame{};
    frame.struct_size = sizeof(frame);
    frame.cmd = static_cast<VkCommandBuffer>(cmd);
    frame.color = ToPluginImage(*plugin_color, plugin.NeedsRgba16fIo() ? max_render_w
                                                                       : color_img.info.size.width,
                                plugin.NeedsRgba16fIo() ? max_render_h
                                                        : color_img.info.size.height,
                                vk::ImageAspectFlagBits::eColor);
    frame.depth = ToPluginImage(ext_depth, depth_img.info.size.width, depth_img.info.size.height,
                                vk::ImageAspectFlagBits::eDepth);
    frame.motion_vectors = ToPluginImage(ext_mv, mv_img.info.size.width, mv_img.info.size.height,
                                         vk::ImageAspectFlagBits::eColor);
    if (has_reactive) {
        frame.reactive = ToPluginImage(reactive_mask_tex_.res, reactive_mask_tex_.width,
                                       reactive_mask_tex_.height, vk::ImageAspectFlagBits::eColor);
    }
    frame.output = ToPluginImage(*plugin_output,
                                 plugin.NeedsRgba16fIo() ? max_upscale_w
                                                         : output_img.info.size.width,
                                 plugin.NeedsRgba16fIo() ? max_upscale_h
                                                         : output_img.info.size.height,
                                 vk::ImageAspectFlagBits::eColor);
    frame.output.view = static_cast<VkImageView>(plugin_output->uav_view ? plugin_output->uav_view
                                                                         : plugin_output->srv_view);
    frame.jitter_x = jx;
    frame.jitter_y = jy;
    frame.mv_scale_x = -1.0f;
    frame.mv_scale_y = -1.0f;
    frame.pre_exposure = 1.0f;
    frame.frame_delta_ms = frame_delta_ms;
    frame.camera_near = camera_near_;
    frame.camera_far = camera_far_;
    frame.fov_y_rad = camera_fov_y_rad_;
    frame.sharpness = cfg.sharpness;
    frame.render_width = render_w;
    frame.render_height = render_h;
    frame.upscale_width = upscale_w;
    frame.upscale_height = upscale_h;
    frame.flags = (reset ? RC_UPSCALER_FRAME_RESET : 0u) |
                  ((cfg.debug_view && plugin.SupportsDebugView()) ? RC_UPSCALER_FRAME_DEBUG_VIEW
                                                                  : 0u);
    frame.frame_id = scheduler_.CurrentTick();
    if (auto* work_sem = scheduler_.GetWorkSemaphore()) {
        work_sem->Refresh();
        frame.completed_frame_id = work_sem->KnownGpuTick();
    }

    const bool ok = plugin.Dispatch(frame);
    if (ok) {
        ImGui::PerfOverlay::RecordUpscaleInfo(render_w, render_h, upscale_w, upscale_h, plugin.Name());
    }
    if (ok && plugin.NeedsRgba16fIo()) {
        BlitExternalToExternal(cmd, plugin_output_rgba16f_tex_.res, ext_output, upscale_w,
                               upscale_h);
    }

    SyncImageState(color_img, ext_color);
    SyncImageState(mv_img, ext_mv);
    SyncImageState(depth_img, ext_depth);
    SyncImageState(output_img, ext_output);

    if (ok) {
        const u32 ring_idx = (shared_ring_idx_ + 1u) & 1u;
        shared_ring_idx_ = ring_idx;
        plugin_last_depth_id_ = cached_depth_id_;
        plugin_last_depth_uid_ = depth_img.image_uid;
        plugin_last_depth_view_ = depth_view;
        plugin_last_mv_id_ = VideoCore::ImageId{};
        for (const auto& s : input.images) {
            if (s.view == mv_view && !s.is_written) {
                plugin_last_mv_id_ = s.image_id;
                break;
            }
        }
        plugin_last_mv_uid_ = mv_img.image_uid;
        plugin_last_mv_view_ = mv_view;
        plugin_last_jx_ = jx;
        plugin_last_jy_ = jy;
        plugin_last_fg_valid_ = (plugin_last_depth_id_ && plugin_last_mv_id_);
        of_clean_valid_[ring_idx] = false;
        if (fg_enabled_ && !UpscalerPlugin::ActiveFg()) {
            ctx_max_render_w_ = std::max(ctx_max_render_w_, max_render_w);
            ctx_max_render_h_ = std::max(ctx_max_render_h_, max_render_h);
            // Allocate shared FI prepare surfaces on demand so FSR3-FG works with external SR.
            if (!dilated_depth_tex_[ring_idx].res.image ||
                dilated_depth_tex_[ring_idx].width != max_render_w ||
                dilated_depth_tex_[ring_idx].height != max_render_h) {
                auto make_desc = [&](FfxSurfaceFormat fmt, const wchar_t* name) {
                    FfxCreateResourceDescription d{};
                    d.heapType = FFX_HEAP_TYPE_DEFAULT;
                    d.resourceDescription.type = FFX_RESOURCE_TYPE_TEXTURE2D;
                    d.resourceDescription.format = fmt;
                    d.resourceDescription.width = max_render_w;
                    d.resourceDescription.height = max_render_h;
                    d.resourceDescription.depth = 1;
                    d.resourceDescription.mipCount = 1;
                    d.resourceDescription.usage = FFX_RESOURCE_USAGE_UAV;
                    d.initialState = FFX_RESOURCE_STATE_UNORDERED_ACCESS;
                    d.name = name;
                    return d;
                };
                backend_->EnsureManagedImage(
                    dilated_depth_tex_[ring_idx],
                    make_desc(FFX_SURFACE_FORMAT_R32_FLOAT, L"PluginFG_DilatedDepth"));
                backend_->EnsureManagedImage(
                    dilated_mv_tex_[ring_idx],
                    make_desc(FFX_SURFACE_FORMAT_R16G16_FLOAT, L"PluginFG_DilatedMV"));
                backend_->EnsureManagedImage(
                    reconstructed_depth_tex_[ring_idx],
                    make_desc(FFX_SURFACE_FORMAT_R32_UINT, L"PluginFG_ReconstructedDepth"));
            }
            static const bool of_pre_mb_enabled = []() {
                const char* v = std::getenv("RC_FSR3_FG_OF_PRE_MB");
                if (!v || v[0] == '\0') {
                    return true;
                }
                return v[0] != '0' && v[0] != 'n' && v[0] != 'N' && v[0] != 'f' && v[0] != 'F';
            }();
            if (of_pre_mb_enabled) {
                ExternalImageResource& clean_src = use_pre_mb ? pre_mb_color_tex_.res : ext_color;
                if (clean_src.image && clean_src.srv_view) {
                    const bool of_half = IsOfHalfEnabled();
                    const u32 dst_w =
                        of_half ? std::max((upscale_w + 1u) / 2u, 64u) : render_w;
                    const u32 dst_h =
                        of_half ? std::max((upscale_h + 1u) / 2u, 64u) : render_h;
                    const bool snap_ok = backend_->BlitExternalImage(
                        clean_src, of_clean_tex_[ring_idx], FFX_SURFACE_FORMAT_R11G11B10_FLOAT,
                        render_w, render_h, dst_w, dst_h, L"FSR3_OFCleanForward");
                    if (!use_pre_mb) {
                        SyncImageState(color_img, clean_src);
                    }
                    of_clean_valid_[ring_idx] = snap_ok;
                }
            }
        }
        if (reset) {
            has_pending_fg_reset_ = true;
        }
        last_fg_inputs_ = FgFrameInputs{
            .valid = plugin_last_fg_valid_,
            .reset = reset,
            .ring_index = ring_idx,
            .render_w = render_w,
            .render_h = render_h,
            .upscale_w = upscale_w,
            .upscale_h = upscale_h,
            .frame_delta_ms = frame_delta_ms,
            .camera_near = camera_near_,
            .camera_far = camera_far_,
            .camera_fov_y_rad = camera_fov_y_rad_,
        };
    }

    if (ok && !plugin_first_apply_logged_) {
        plugin_first_apply_logged_ = true;
        LOG_INFO(Render_Vulkan,
                 "[UpscalerPlugin] First TAA Apply dispatched via '{}': render={}x{} upscale={}x{} "
                 "rgba16f_io={} reactive={} jitter=({:.3f},{:.3f})",
                 plugin.Name(), render_w, render_h, upscale_w, upscale_h,
                 plugin.NeedsRgba16fIo(), has_reactive, jx, jy);
    }
    return ok;
}

void Fsr3Pass::DestroyHudlessRaw() {
    const auto device = instance_.GetDevice();
    const auto allocator = instance_.GetAllocator();
    for (auto& slot : hudless_raw_) {
        if (slot.cached_view) {
            auto v = slot.cached_view;
            auto img = slot.image;
            auto alloc = slot.allocation;
            slot = {};
            scheduler_.DeferOperation([device, allocator, v, img, alloc]() {
                if (v) {
                    device.destroyImageView(v);
                }
                if (img && alloc) {
                    vmaDestroyImage(allocator, static_cast<VkImage>(img), alloc);
                }
            });
        } else if (slot.image && slot.allocation) {
            auto img = slot.image;
            auto alloc = slot.allocation;
            slot = {};
            scheduler_.DeferOperation([allocator, img, alloc]() {
                vmaDestroyImage(allocator, static_cast<VkImage>(img), alloc);
            });
        } else {
            slot = {};
        }
    }
    hudless_next_slot_ = 0;
}

void Fsr3Pass::DestroyFgContexts() {
    DestroyHudlessRaw();
    if (backend_) {
        backend_->DestroyManagedImage(of_vector_tex_);
        backend_->DestroyManagedImage(of_vector_scaled_tex_);
        backend_->DestroyManagedImage(of_scd_tex_);
        backend_->DestroyManagedImage(of_clean_scaled_tex_);
        for (u32 i = 0; i < 2; ++i) {
            backend_->DestroyManagedImage(of_clean_tex_[i]);
            of_clean_valid_[i] = false;
        }
    }
    of_prev_used_clean_ = false;
    if (fg_ctx_created_) {
        ffxFrameInterpolationContextDestroy(&fi_ctx_);
        ffxOpticalflowContextDestroy(&of_ctx_);
        fg_ctx_created_ = false;
    }
    fg_display_w_ = 0;
    fg_display_h_ = 0;
    fg_of_w_ = 0;
    fg_of_h_ = 0;
    fg_max_render_w_ = 0;
    fg_max_render_h_ = 0;
    fg_present_format_ = FFX_SURFACE_FORMAT_UNKNOWN;
    fg_interp_format_ = FFX_SURFACE_FORMAT_UNKNOWN;
    first_fg_frame_ = true;
}

void Fsr3Pass::DestroyContext() {
    DestroyFgContexts();
    if (backend_) {
        backend_->DestroyManagedImage(reactive_mask_tex_);
        backend_->DestroyManagedImage(pre_mb_color_tex_);
        for (u32 i = 0; i < 2; ++i) {
            backend_->DestroyManagedImage(dilated_depth_tex_[i]);
            backend_->DestroyManagedImage(dilated_mv_tex_[i]);
            backend_->DestroyManagedImage(reconstructed_depth_tex_[i]);
        }
    }
    last_fg_inputs_ = {};
    shared_ring_idx_ = 0;
    has_pre_mb_color_ = false;
    pre_mb_color_w_ = 0;
    pre_mb_color_h_ = 0;
    if (ctx_created_) {
        ffxFsr3UpscalerContextDestroy(&fsr_ctx_);
        ctx_created_ = false;
    }
    ctx_max_render_w_ = 0;
    ctx_max_render_h_ = 0;
    ctx_max_upscale_w_ = 0;
    ctx_max_upscale_h_ = 0;
    first_frame_after_create_ = true;
}

bool Fsr3Pass::EnsureContext(u32 max_render_w, u32 max_render_h, u32 max_upscale_w,
                             u32 max_upscale_h, bool allow_fp16) {
    if (ctx_created_ && max_render_w <= ctx_max_render_w_ && max_render_h <= ctx_max_render_h_ &&
        max_upscale_w <= ctx_max_upscale_w_ && max_upscale_h <= ctx_max_upscale_h_ &&
        allow_fp16 == ctx_allow_fp16_) {
        return true;
    }

    DestroyContext();
    if (!backend_) {
        backend_ = std::make_unique<Backend>(instance_, scheduler_, runtime_, allow_fp16);
    } else {
        backend_->SetAllowFp16(allow_fp16);
    }

    FfxFsr3UpscalerContextDescription desc{};
    desc.flags = FFX_FSR3UPSCALER_ENABLE_HIGH_DYNAMIC_RANGE |
                 FFX_FSR3UPSCALER_ENABLE_DEPTH_INVERTED |
                 FFX_FSR3UPSCALER_ENABLE_DYNAMIC_RESOLUTION;
    desc.maxRenderSize = {max_render_w, max_render_h};
    desc.maxUpscaleSize = {max_upscale_w, max_upscale_h};
    desc.fpMessage = FfxMessageCallback;
    desc.backendInterface = backend_->MakeFfxInterface();

    const FfxErrorCode err = ffxFsr3UpscalerContextCreate(&fsr_ctx_, &desc);
    if (err != FFX_OK) {
        LOG_ERROR(Render_Vulkan, "ffxFsr3UpscalerContextCreate failed: {}", static_cast<s32>(err));
        return false;
    }

    FfxFsr3UpscalerSharedResourceDescriptions shared_descs{};
    const FfxErrorCode serr = ffxFsr3UpscalerGetSharedResourceDescriptions(&fsr_ctx_, &shared_descs);
    if (serr != FFX_OK) {
        LOG_ERROR(Render_Vulkan, "ffxFsr3UpscalerGetSharedResourceDescriptions failed: {}",
                  static_cast<s32>(serr));
        ffxFsr3UpscalerContextDestroy(&fsr_ctx_);
        return false;
    }

    for (u32 i = 0; i < 2; ++i) {
        if (!backend_->EnsureManagedImage(dilated_depth_tex_[i], shared_descs.dilatedDepth) ||
            !backend_->EnsureManagedImage(dilated_mv_tex_[i], shared_descs.dilatedMotionVectors) ||
            !backend_->EnsureManagedImage(reconstructed_depth_tex_[i],
                                          shared_descs.reconstructedPrevNearestDepth)) {
            LOG_ERROR(Render_Vulkan, "FSR3 failed to allocate shared textures (slot {})", i);
            DestroyContext();
            return false;
        }
    }

    FfxCreateResourceDescription reactive_desc{};
    reactive_desc.heapType = FFX_HEAP_TYPE_DEFAULT;
    reactive_desc.resourceDescription.type = FFX_RESOURCE_TYPE_TEXTURE2D;
    reactive_desc.resourceDescription.format = FFX_SURFACE_FORMAT_R8_UNORM;
    reactive_desc.resourceDescription.width = max_render_w;
    reactive_desc.resourceDescription.height = max_render_h;
    reactive_desc.resourceDescription.depth = 1;
    reactive_desc.resourceDescription.mipCount = 1;
    reactive_desc.resourceDescription.usage = FFX_RESOURCE_USAGE_UAV;
    reactive_desc.initialState = FFX_RESOURCE_STATE_UNORDERED_ACCESS;
    reactive_desc.name = L"FSR3_LunaReactive";
    if (!backend_->EnsureManagedImage(reactive_mask_tex_, reactive_desc)) {
        LOG_ERROR(Render_Vulkan, "FSR3 failed to allocate Luna reactive mask texture");
        DestroyContext();
        return false;
    }

    ctx_created_ = true;
    ctx_allow_fp16_ = allow_fp16;
    ctx_max_render_w_ = max_render_w;
    ctx_max_render_h_ = max_render_h;
    ctx_max_upscale_w_ = max_upscale_w;
    ctx_max_upscale_h_ = max_upscale_h;
    first_frame_after_create_ = true;

    LOG_INFO(Render_Vulkan,
             "FSR 3.1.4 context ready: maxRender={}x{}, maxUpscale={}x{}, fp16={}", max_render_w,
             max_render_h, max_upscale_w, max_upscale_h, allow_fp16);
    std::fprintf(stderr, "[FSR3] Context ready: maxRender=%ux%u, maxUpscale=%ux%u, fp16=%d\n",
                 max_render_w, max_render_h, max_upscale_w, max_upscale_h,
                 allow_fp16 ? 1 : 0);
    std::fflush(stderr);
    return true;
}

void Fsr3Pass::ObserveDepthLinearize(VideoCore::ImageId depth_id,
                                     std::span<const u32> cb0_dwords) {
    if (depth_id) {
        auto& img = texture_cache_.GetImage(depth_id);
        if (img.info.props.is_depth && img.backing) {
            cached_depth_id_ = depth_id;
            cached_depth_uid_ = img.image_uid;
            cached_depth_addr_ = img.info.guest_address;
            cached_depth_size_ = img.info.guest_size;
        }
    }

    if (cb0_dwords.size() >= 110) {
        const float c0 = BitsToFloat(cb0_dwords[108]);
        const float c1 = BitsToFloat(cb0_dwords[109]);
        if (std::isfinite(c0) && std::isfinite(c1) && c0 != 1.0f && c0 != 0.0f) {
            const float near_est = c1 / (c0 - 1.0f);
            const float far_est = c1 / c0;
            if (std::isfinite(near_est) && std::isfinite(far_est) && near_est > 0.001f &&
                near_est < 100.0f && far_est > near_est && far_est <= 20000.0f) {
                camera_near_ = near_est;
                camera_far_ = far_est;
            }
        }
    }
}

void Fsr3Pass::ObserveMbDownsampleHalf(const ComputePassInput& input) {
    if (!backend_) {
        return;
    }
    auto resolve_img = [this](VideoCore::ImageId id) -> VideoCore::Image* {
        return id ? &texture_cache_.GetImage(id) : nullptr;
    };
    const BoundImageSlot* color_slot = FindByFormat(
        input.images, texture_cache_, resolve_img, false, vk::Format::eB10G11R11UfloatPack32, 2);
    VideoCore::Image* color_img = color_slot ? resolve_img(color_slot->image_id) : nullptr;
    if (!color_img || !color_img->backing || !color_slot || !color_slot->view ||
        color_img->info.size.width < 64 || color_img->info.size.height < 64) {
        return;
    }

    ExternalImageResource ext_color{};
    InitExternalFromImage(*color_img, color_slot->view, {}, ext_color);
    const u32 w = color_img->info.size.width;
    const u32 h = color_img->info.size.height;
    const bool ok = backend_->SnapshotExternalImage(
        ext_color, pre_mb_color_tex_, FFX_SURFACE_FORMAT_R11G11B10_FLOAT, w, h,
        L"FSR3_PreMbForward");
    SyncImageState(*color_img, ext_color);
    if (ok) {
        pre_mb_color_w_ = w;
        pre_mb_color_h_ = h;
        has_pre_mb_color_ = true;
        if (!first_pre_mb_logged_) {
            first_pre_mb_logged_ = true;
            LOG_INFO(Render_Vulkan, "FSR3 captured Pre-MB Forward snapshot: {}x{}", w, h);
        }
    }
}

bool Fsr3Pass::TryExecuteCompute(const ComputePassInput& input, const PassConfig& cfg) {
    const bool plugin_active = UpscalerPlugin::Instance().IsActive();
    if (!cfg.enabled && !plugin_active) {
        if (ctx_created_) {
            DestroyContext();
        }
        return false;
    }

    const bool is_mb_downsample = input.pgm_hash == kHashMbDownsampleHalf;
    const bool is_taa_apply =
        input.pgm_hash == kHashTaaApply || input.pgm_hash == kHashTaaApplyUpsample;
    const bool is_taa_sharpen = input.pgm_hash == kHashTaaSharpen;
    if (!is_mb_downsample && !is_taa_apply && !is_taa_sharpen) {
        return false;
    }

    static const int bypass_mode = [] {
        const char* v = std::getenv("RC_FSR3_BYPASS");
        if (!v) {
            return 0;
        }
        if (std::strcmp(v, "apply") == 0) {
            return 1;
        }
        if (std::strcmp(v, "sharpen") == 0) {
            return 2;
        }
        return 0;
    }();
    if ((bypass_mode == 1 && is_taa_apply) || (bypass_mode == 2 && is_taa_sharpen)) {
        return false;
    }

    if (!plugin_active) {
        if (std::string reason; !CheckDeviceSupport(instance_, &reason)) {
            if (!unsupported_logged_) {
                unsupported_logged_ = true;
                LOG_WARNING(Render_Vulkan, "FSR3 disabled (falling back to native TAA): {}",
                            reason);
            }
            return false;
        }
    }

    if (is_mb_downsample) {
        const bool need_reactive =
            plugin_active
                ? (UpscalerPlugin::Instance().WantsReactiveMask() ||
                   (fg_enabled_ && !UpscalerPlugin::ActiveFg()))
                : (cfg.reactive_mode != ReactiveMode::Off);
        if (bypass_mode != 1 && need_reactive) {
            ObserveMbDownsampleHalf(input);
        }
        return false;
    }

    if (is_taa_apply) {
        return HandleTaaApply(input, cfg);
    }
    return HandleTaaSharpen(input, cfg);
}

bool Fsr3Pass::HandleTaaApply(const ComputePassInput& input, const PassConfig& cfg) {
    if (input.cb0_dwords.size() < 43) {
        return false;
    }

    const float dst_w_f = BitsToFloat(input.cb0_dwords[24]);
    const float dst_h_f = BitsToFloat(input.cb0_dwords[25]);
    const float src_w_f = BitsToFloat(input.cb0_dwords[28]);
    const float src_h_f = BitsToFloat(input.cb0_dwords[29]);
    if (!std::isfinite(dst_w_f) || !std::isfinite(dst_h_f) || !std::isfinite(src_w_f) ||
        !std::isfinite(src_h_f) || dst_w_f < 64.0f || dst_h_f < 64.0f || src_w_f < 64.0f ||
        src_h_f < 64.0f) {
        return false;
    }

    const u32 upscale_w = static_cast<u32>(std::lround(dst_w_f));
    const u32 upscale_h = static_cast<u32>(std::lround(dst_h_f));
    const u32 render_w = static_cast<u32>(std::lround(src_w_f));
    const u32 render_h = static_cast<u32>(std::lround(src_h_f));

    auto resolve_img = [this](VideoCore::ImageId id) -> VideoCore::Image* {
        if (!id) {
            return nullptr;
        }
        VideoCore::Image& img = texture_cache_.GetImage(id);
        return img.backing ? &img : nullptr;
    };

    const BoundImageSlot* output_slot = FindByFormat(
        input.images, texture_cache_, resolve_img, true, vk::Format::eB10G11R11UfloatPack32, 8);
    const BoundImageSlot* mv_slot = FindByFormat(
        input.images, texture_cache_, resolve_img, false, vk::Format::eR16G16Sfloat, 1);
    const BoundImageSlot* opaque_slot = FindByFormat(
        input.images, texture_cache_, resolve_img, false, vk::Format::eR16Sfloat, 5);
    const BoundImageSlot* mask_slot = FindByFormat(
        input.images, texture_cache_, resolve_img, false, vk::Format::eR8G8B8A8Unorm, 6);
    if (!mask_slot) {
        mask_slot = FindByFormat(
            input.images, texture_cache_, resolve_img, false, vk::Format::eR8Unorm, 6);
    }

    // Forward Target (current color) has size src_w x src_h; distinguish from History (dst_w x dst_h)
    // in upsample passes by exact dimension match, falling back to verified slot 3 at 1:1.
    const BoundImageSlot* color_slot = nullptr;
    if (render_w != upscale_w || render_h != upscale_h) {
        color_slot = FindByFormat(input.images, texture_cache_, resolve_img, false,
                                  vk::Format::eB10G11R11UfloatPack32, 3, render_w, render_h);
    }
    if (!color_slot) {
        color_slot = FindByFormat(input.images, texture_cache_, resolve_img, false,
                                  vk::Format::eB10G11R11UfloatPack32, 3);
    }

    if (!color_slot || !mv_slot || !output_slot || !color_slot->view || !mv_slot->view ||
        !output_slot->view) {
        return false;
    }

    VideoCore::Image* color_img = resolve_img(color_slot->image_id);
    VideoCore::Image* mv_img = resolve_img(mv_slot->image_id);
    VideoCore::Image* output_img = resolve_img(output_slot->image_id);
    if (!color_img || !mv_img || !output_img) {
        return false;
    }

    VideoCore::Image* depth_img = texture_cache_.TryGetImage(cached_depth_id_, cached_depth_uid_);
    if ((!depth_img || !depth_img->backing) && cached_depth_addr_ != 0) {
        if (const VideoCore::ImageId found_id =
                texture_cache_.FindImageFromRange(cached_depth_addr_, cached_depth_size_, false)) {
            depth_img = &texture_cache_.GetImage(found_id);
            cached_depth_id_ = found_id;
            cached_depth_uid_ = depth_img->image_uid;
        }
    }
    if (!depth_img || !depth_img->backing || !depth_img->info.props.is_depth ||
        depth_img->info.size.width < render_w || depth_img->info.size.height < render_h) {
        if (!depth_miss_logged_) {
            depth_miss_logged_ = true;
            LOG_WARNING(Render_Vulkan,
                        "FSR3 skipping TAA frame: cached HW depth missing or size mismatch");
        }
        return false;
    }

    VideoCore::ImageViewInfo depth_srv_info{};
    depth_srv_info.type = AmdGpu::ImageType::Color2D;
    depth_srv_info.format = vk::Format::eR32Sfloat;
    depth_srv_info.range.base = {0, 0};
    depth_srv_info.range.extent = {1, 1};
    depth_srv_info.is_storage = false;
    const vk::ImageView depth_srv_view = depth_img->FindViewHandle(depth_srv_info);
    if (!depth_srv_view) {
        return false;
    }

    const u32 clamped_render_w = std::min(render_w, color_img->info.size.width);
    const u32 clamped_render_h = std::min(render_h, color_img->info.size.height);
    const u32 clamped_upscale_w = std::min(upscale_w, output_img->info.size.width);
    const u32 clamped_upscale_h = std::min(upscale_h, output_img->info.size.height);

    // Compute per-frame timing/jitter/reset once for either external plugin or built-in FSR3.
    const auto now_p = std::chrono::steady_clock::now();
    float frame_delta_ms_p = 33.333f;
    if (has_last_dispatch_time_) {
        const float dt =
            std::chrono::duration<float, std::milli>(now_p - last_dispatch_time_).count();
        frame_delta_ms_p = std::clamp(dt, 1.0f, 100.0f);
    }
    float jx_p = BitsToFloat(input.cb0_dwords[38]);
    float jy_p = BitsToFloat(input.cb0_dwords[39]);
    if (!std::isfinite(jx_p) || std::fabs(jx_p) > 2.0f) {
        jx_p = 0.0f;
    }
    if (!std::isfinite(jy_p) || std::fabs(jy_p) > 2.0f) {
        jy_p = 0.0f;
    }
    const float hist_scalar_p = BitsToFloat(input.cb0_dwords[40]);
    const bool reset_p =
        first_frame_after_create_ || (std::isfinite(hist_scalar_p) && hist_scalar_p >= 0.9999f);

    if (UpscalerPlugin::Instance().IsActive()) {
        VideoCore::Image* opaque_img_p = opaque_slot ? resolve_img(opaque_slot->image_id) : nullptr;
        const vk::ImageView opaque_view_p = opaque_slot ? opaque_slot->view : vk::ImageView{};
        last_dispatch_time_ = now_p;
        has_last_dispatch_time_ = true;
        first_frame_after_create_ = false;
        if (HandleTaaApplyPlugin(input, cfg, *color_img, *mv_img, *depth_img, *output_img,
                                 color_slot->view, mv_slot->view, depth_srv_view, output_slot->view,
                                 opaque_img_p, opaque_view_p, clamped_render_w, clamped_render_h,
                                 clamped_upscale_w, clamped_upscale_h, jx_p, jy_p, reset_p,
                                 frame_delta_ms_p)) {
            ++taa_apply_seq_;
            return true;
        }
        if (!cfg.enabled) {
            return false;
        }
    }

    const u32 max_render_w = std::max(clamped_render_w, color_img->info.size.width);
    const u32 max_render_h = std::max(clamped_render_h, color_img->info.size.height);
    const u32 max_upscale_w = std::max(clamped_upscale_w, output_img->info.size.width);
    const u32 max_upscale_h = std::max(clamped_upscale_h, output_img->info.size.height);

    if (!EnsureContext(max_render_w, max_render_h, max_upscale_w, max_upscale_h,
                       cfg.allow_fp16)) {
        return false;
    }

    // Ensure HW depth is safely in DepthStencilReadOnlyOptimal and barriers are flushed before FSR3.
    runtime_.Transit(depth_img, vk::ImageLayout::eDepthStencilReadOnlyOptimal,
                     vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderRead);
    runtime_.FlushBarriers();

    ExternalImageResource ext_color{};
    ExternalImageResource ext_mv{};
    ExternalImageResource ext_depth{};
    ExternalImageResource ext_output{};
    InitExternalFromImage(*color_img, color_slot->view, {}, ext_color);
    InitExternalFromImage(*mv_img, mv_slot->view, {}, ext_mv);
    InitExternalFromImage(*depth_img, depth_srv_view, {}, ext_depth);
    InitExternalFromImage(*output_img, output_slot->view, output_slot->view, ext_output);

    VideoCore::Image* opaque_img = opaque_slot ? resolve_img(opaque_slot->image_id) : nullptr;
    VideoCore::Image* mask_img = mask_slot ? resolve_img(mask_slot->image_id) : nullptr;
    ExternalImageResource ext_opaque{};
    ExternalImageResource ext_mask{};
    bool has_reactive = false;

    const bool use_pre_mb =
        has_pre_mb_color_ && pre_mb_color_tex_.res.image && pre_mb_color_tex_.res.srv_view &&
        pre_mb_color_w_ == color_img->info.size.width &&
        pre_mb_color_h_ == color_img->info.size.height;
    has_pre_mb_color_ = false;
    ExternalImageResource& reactive_color = use_pre_mb ? pre_mb_color_tex_.res : ext_color;

    if (cfg.reactive_mode == ReactiveMode::Luna && opaque_img && opaque_slot && opaque_slot->view) {
        InitExternalFromImage(*opaque_img, opaque_slot->view, {}, ext_opaque);
        // Temporal Aa Mask Target (eR8Unorm, half-res) is only bound when Motion Blur runs and
        // holds MB's smooth [0..1] blur coverage mask (weighted by 0.4 in Luna's TAA), not
        // transparency reactivity; feeding it into FSR3 saturates d.reactive during camera motion
        // and drops temporal history. When Motion Blur runs, compare Pre-MB Forward Target against
        // Post Opaque Target so MB-smeared opaque edges don't trigger false reactivity.
        (void)mask_slot;
        (void)mask_img;
        has_reactive = backend_->DispatchLunaReactiveMask(reactive_color, ext_opaque, ext_mask,
                                                          reactive_mask_tex_.res, clamped_render_w,
                                                          clamped_render_h, false);
    } else if (cfg.reactive_mode == ReactiveMode::Auto && opaque_img && opaque_slot &&
               opaque_slot->view) {
        InitExternalFromImage(*opaque_img, opaque_slot->view, {}, ext_opaque);
        FfxFsr3UpscalerGenerateReactiveDescription rdesc{};
        rdesc.commandList = reinterpret_cast<FfxCommandList>(1);
        rdesc.colorOpaqueOnly = MakeExternalFfxResource(&ext_opaque, FFX_SURFACE_FORMAT_R16_FLOAT,
                                                        opaque_img->info.size.width,
                                                        opaque_img->info.size.height,
                                                        FFX_RESOURCE_USAGE_READ_ONLY,
                                                        L"LunaPostOpaque");
        rdesc.colorPreUpscale = MakeExternalFfxResource(&reactive_color,
                                                        FFX_SURFACE_FORMAT_R11G11B10_FLOAT,
                                                        color_img->info.size.width,
                                                        color_img->info.size.height,
                                                        FFX_RESOURCE_USAGE_READ_ONLY,
                                                        L"LunaForward");
        rdesc.outReactive = MakeExternalFfxResource(&reactive_mask_tex_.res,
                                                    FFX_SURFACE_FORMAT_R8_UNORM,
                                                    reactive_mask_tex_.width,
                                                    reactive_mask_tex_.height,
                                                    FFX_RESOURCE_USAGE_UAV, L"AutoReactiveOut");
        rdesc.renderSize = {clamped_render_w, clamped_render_h};
        rdesc.scale = 1.0f;
        rdesc.cutoffThreshold = 0.05f;
        rdesc.binaryValue = 0.90f;
        rdesc.flags = FFX_FSR3UPSCALER_AUTOREACTIVEFLAGS_APPLY_TONEMAP |
                      FFX_FSR3UPSCALER_AUTOREACTIVEFLAGS_USE_COMPONENTS_MAX;
        has_reactive = (ffxFsr3UpscalerContextGenerateReactiveMask(&fsr_ctx_, &rdesc) == FFX_OK);
    }

    const auto now = std::chrono::steady_clock::now();
    float frame_delta_ms = 33.333f;
    if (has_last_dispatch_time_) {
        const float dt = std::chrono::duration<float, std::milli>(now - last_dispatch_time_).count();
        frame_delta_ms = std::clamp(dt, 1.0f, 100.0f);
    }
    last_dispatch_time_ = now;
    has_last_dispatch_time_ = true;

    float jx = BitsToFloat(input.cb0_dwords[38]);
    float jy = BitsToFloat(input.cb0_dwords[39]);
    if (!std::isfinite(jx) || std::fabs(jx) > 2.0f) {
        jx = 0.0f;
    }
    if (!std::isfinite(jy) || std::fabs(jy) > 2.0f) {
        jy = 0.0f;
    }
    const float hist_scalar = BitsToFloat(input.cb0_dwords[40]);
    const bool reset =
        first_frame_after_create_ || (std::isfinite(hist_scalar) && hist_scalar >= 0.9999f);
    first_frame_after_create_ = false;

    FfxFsr3UpscalerDispatchDescription d{};
    d.commandList = reinterpret_cast<FfxCommandList>(1);
    d.color = MakeExternalFfxResource(&ext_color, FFX_SURFACE_FORMAT_R11G11B10_FLOAT,
                                      color_img->info.size.width, color_img->info.size.height,
                                      FFX_RESOURCE_USAGE_READ_ONLY, L"LunaForwardTarget");
    d.depth = MakeExternalFfxResource(&ext_depth, FFX_SURFACE_FORMAT_R32_FLOAT,
                                      depth_img->info.size.width, depth_img->info.size.height,
                                      FFX_RESOURCE_USAGE_DEPTHTARGET, L"LunaHWDepth");
    d.motionVectors = MakeExternalFfxResource(&ext_mv, FFX_SURFACE_FORMAT_R16G16_FLOAT,
                                              mv_img->info.size.width, mv_img->info.size.height,
                                              FFX_RESOURCE_USAGE_READ_ONLY, L"LunaVelocity");
    if (has_reactive) {
        d.reactive = MakeExternalFfxResource(&reactive_mask_tex_.res, FFX_SURFACE_FORMAT_R8_UNORM,
                                             reactive_mask_tex_.width, reactive_mask_tex_.height,
                                             FFX_RESOURCE_USAGE_READ_ONLY, L"LunaReactiveMask");
    }
    const u32 ring_idx = (shared_ring_idx_ + 1u) & 1u;
    d.dilatedDepth = MakeExternalFfxResource(&dilated_depth_tex_[ring_idx].res,
                                             FFX_SURFACE_FORMAT_R32_FLOAT,
                                             dilated_depth_tex_[ring_idx].width,
                                             dilated_depth_tex_[ring_idx].height,
                                             FFX_RESOURCE_USAGE_UAV, L"FSR3_DilatedDepth");
    d.dilatedMotionVectors = MakeExternalFfxResource(&dilated_mv_tex_[ring_idx].res,
                                                     FFX_SURFACE_FORMAT_R16G16_FLOAT,
                                                     dilated_mv_tex_[ring_idx].width,
                                                     dilated_mv_tex_[ring_idx].height,
                                                     FFX_RESOURCE_USAGE_UAV, L"FSR3_DilatedMV");
    d.reconstructedPrevNearestDepth = MakeExternalFfxResource(
        &reconstructed_depth_tex_[ring_idx].res, FFX_SURFACE_FORMAT_R32_UINT,
        reconstructed_depth_tex_[ring_idx].width, reconstructed_depth_tex_[ring_idx].height,
        FFX_RESOURCE_USAGE_UAV, L"FSR3_ReconstructedPrevNearestDepth");
    d.output = MakeExternalFfxResource(&ext_output, FFX_SURFACE_FORMAT_R11G11B10_FLOAT,
                                         output_img->info.size.width, output_img->info.size.height,
                                         FFX_RESOURCE_USAGE_UAV, L"LunaTemporalAATarget");
    d.jitterOffset = {jx, jy};
    d.motionVectorScale = {-1.0f, -1.0f};
    d.renderSize = {clamped_render_w, clamped_render_h};
    d.upscaleSize = {clamped_upscale_w, clamped_upscale_h};
    d.enableSharpening = false;
    d.sharpness = 0.0f;
    d.frameTimeDelta = frame_delta_ms;
    d.preExposure = 1.0f;
    d.reset = reset;
    d.cameraNear = camera_near_;
    d.cameraFar = camera_far_;
    d.cameraFovAngleVertical = camera_fov_y_rad_;
    d.viewSpaceToMetersFactor = 1.0f;
    d.flags = cfg.debug_view ? FFX_FSR3UPSCALER_DISPATCH_DRAW_DEBUG_VIEW : 0u;

    const FfxErrorCode err = ffxFsr3UpscalerContextDispatch(&fsr_ctx_, &d);
    if (err == FFX_OK) {
        ImGui::PerfOverlay::RecordUpscaleInfo(render_w, render_h, upscale_w, upscale_h, "AMD FSR 3.1.4");
    }

    SyncImageState(*color_img, ext_color);
    SyncImageState(*mv_img, ext_mv);
    SyncImageState(*depth_img, ext_depth);
    SyncImageState(*output_img, ext_output);
    if (opaque_img && opaque_img->backing && ext_opaque.image) {
        SyncImageState(*opaque_img, ext_opaque);
    }
    if (mask_img && mask_img->backing && ext_mask.image) {
        SyncImageState(*mask_img, ext_mask);
    }

    if (err != FFX_OK) {
        LOG_ERROR(Render_Vulkan, "ffxFsr3UpscalerContextDispatch failed: {}",
                  static_cast<s32>(err));
        return false;
    }
    shared_ring_idx_ = ring_idx;
    ++taa_apply_seq_;
    of_clean_valid_[ring_idx] = false;
    static const bool of_pre_mb_enabled = []() {
        const char* v = std::getenv("RC_FSR3_FG_OF_PRE_MB");
        if (!v || v[0] == '\0') {
            return true;
        }
        return v[0] != '0' && v[0] != 'n' && v[0] != 'N' && v[0] != 'f' && v[0] != 'F';
    }();
    if (fg_enabled_ && of_pre_mb_enabled) {
        // Snapshot the sharp pre-Motion-Blur Forward target solely for Optical Flow so MB stays
        // intact in both real and interpolated frames while OF stops seeing blurred interference.
        // When half-res OF is enabled, downsample directly here to skip an extra 1080p copy pass.
        ExternalImageResource& clean_src = use_pre_mb ? pre_mb_color_tex_.res : ext_color;
        if (clean_src.image && clean_src.srv_view) {
            const u32 src_w = clamped_render_w;
            const u32 src_h = clamped_render_h;
            const bool of_half = IsOfHalfEnabled();
            const u32 dst_w = of_half ? std::max((clamped_upscale_w + 1u) / 2u, 64u) : src_w;
            const u32 dst_h = of_half ? std::max((clamped_upscale_h + 1u) / 2u, 64u) : src_h;
            const bool snap_ok = backend_->BlitExternalImage(
                clean_src, of_clean_tex_[ring_idx], FFX_SURFACE_FORMAT_R11G11B10_FLOAT, src_w, src_h,
                dst_w, dst_h, L"FSR3_OFCleanForward");
            if (!use_pre_mb) {
                SyncImageState(*color_img, clean_src);
            }
            of_clean_valid_[ring_idx] = snap_ok;
        }
    }
    if (reset) {
        has_pending_fg_reset_ = true;
    }
    if (UpscalerPlugin::ActiveFg()) {
        plugin_last_depth_id_ = cached_depth_id_;
        plugin_last_depth_uid_ = depth_img->image_uid;
        plugin_last_depth_view_ = depth_srv_view;
        plugin_last_mv_id_ = mv_slot->image_id;
        plugin_last_mv_uid_ = mv_img->image_uid;
        plugin_last_mv_view_ = mv_slot->view;
        plugin_last_jx_ = jx;
        plugin_last_jy_ = jy;
        plugin_last_fg_valid_ = (plugin_last_depth_id_ && plugin_last_mv_id_);
    }
    last_fg_inputs_ = FgFrameInputs{
        .valid = true,
        .reset = reset,
        .ring_index = ring_idx,
        .render_w = clamped_render_w,
        .render_h = clamped_render_h,
        .upscale_w = clamped_upscale_w,
        .upscale_h = clamped_upscale_h,
        .frame_delta_ms = frame_delta_ms,
        .camera_near = camera_near_,
        .camera_far = camera_far_,
        .camera_fov_y_rad = camera_fov_y_rad_,
    };
    if (!first_apply_logged_) {
        first_apply_logged_ = true;
        VideoCore::Image* slot7_img = nullptr;
        for (const auto& s : input.images) {
            if (s.slot_index == 7 && s.is_written && s.image_id) {
                slot7_img = resolve_img(s.image_id);
                break;
            }
        }
        LOG_INFO(Render_Vulkan,
                 "FSR3 first TAA Apply dispatched: render={}x{} upscale={}x{} reactive={} mask={} "
                 "jitter=({:.3f},{:.3f}) near={:.3f} far={:.1f}",
                 clamped_render_w, clamped_render_h, clamped_upscale_w, clamped_upscale_h,
                 has_reactive, static_cast<bool>(ext_mask.image), jx, jy, camera_near_,
                 camera_far_);
        std::fprintf(stderr,
                     "[FSR3] First TAA Apply: render=%ux%u upscale=%ux%u reactive=%d mask=%d "
                     "jitter=(%.3f,%.3f) near=%.3f far=%.1f "
                     "addrs=(col=0x%llx,mv=0x%llx,depth=0x%llx,out=0x%llx,s7=0x%llx)\n",
                     clamped_render_w, clamped_render_h, clamped_upscale_w, clamped_upscale_h,
                     has_reactive ? 1 : 0, ext_mask.image ? 1 : 0, jx, jy, camera_near_,
                     camera_far_,
                     static_cast<unsigned long long>(color_img->info.guest_address),
                     static_cast<unsigned long long>(mv_img->info.guest_address),
                     static_cast<unsigned long long>(depth_img->info.guest_address),
                     static_cast<unsigned long long>(output_img->info.guest_address),
                     static_cast<unsigned long long>(slot7_img ? slot7_img->info.guest_address : 0));
        std::fflush(stderr);
    }
    return true;
}

bool Fsr3Pass::HandleTaaSharpen(const ComputePassInput& input, const PassConfig& cfg) {
    const BoundImageSlot* src_slot = nullptr;
    const BoundImageSlot* dst_slot = nullptr;
    for (const auto& s : input.images) {
        if (!s.image_id || !s.view) {
            continue;
        }
        if (s.is_written && !dst_slot) {
            dst_slot = &s;
        } else if (!s.is_written && !src_slot) {
            src_slot = &s;
        }
    }
    if (!src_slot || !dst_slot) {
        return false;
    }

    VideoCore::Image& src_img = texture_cache_.GetImage(src_slot->image_id);
    VideoCore::Image& dst_img = texture_cache_.GetImage(dst_slot->image_id);
    if (!src_img.backing || !dst_img.backing) {
        return false;
    }

    const u32 width = std::min(src_img.info.size.width, dst_img.info.size.width);
    const u32 height = std::min(src_img.info.size.height, dst_img.info.size.height);
    if (width == 0 || height == 0) {
        return false;
    }

    // Preserve crisp DebugView overlay, zero-sharpness bypass, or plugin-handled sharpening via copy.
    if (cfg.debug_view || cfg.sharpness <= 0.0f ||
        (UpscalerPlugin::Instance().IsActive() && UpscalerPlugin::Instance().SupportsSharpening())) {
        runtime_.CopyImage(&src_img, &dst_img);
        runtime_.FlushBarriers();
        return true;
    }

    if (!backend_) {
        backend_ = std::make_unique<Backend>(instance_, scheduler_, runtime_, cfg.allow_fp16);
    }

    ExternalImageResource ext_src{};
    ExternalImageResource ext_dst{};
    InitExternalFromImage(src_img, src_slot->view, {}, ext_src);
    InitExternalFromImage(dst_img, dst_slot->view, dst_slot->view, ext_dst);

    const bool ok = backend_->DispatchStandaloneRcas(ext_src, ext_dst, width, height, cfg.sharpness);
    SyncImageState(src_img, ext_src);
    SyncImageState(dst_img, ext_dst);
    if (ok && !first_sharpen_logged_) {
        first_sharpen_logged_ = true;
        LOG_INFO(Render_Vulkan, "FSR3 first RCAS Sharpen dispatched: {}x{} sharpness={:.2f}",
                 width, height, cfg.sharpness);
        std::fprintf(stderr, "[FSR3] First RCAS Sharpen: %ux%u sharpness=%.2f\n", width, height,
                     cfg.sharpness);
        std::fflush(stderr);
    }
    return ok;
}

bool Fsr3Pass::EnsureFgContexts(u32 display_w, u32 display_h, u32 of_w, u32 of_h, u32 max_render_w,
                                u32 max_render_h, FfxSurfaceFormat present_format,
                                FfxSurfaceFormat interp_format, bool is_hdr) {
    if (fg_ctx_created_ && display_w == fg_display_w_ && display_h == fg_display_h_ &&
        of_w == fg_of_w_ && of_h == fg_of_h_ && max_render_w <= fg_max_render_w_ &&
        max_render_h <= fg_max_render_h_ && present_format == fg_present_format_ &&
        interp_format == fg_interp_format_ && is_hdr == fg_is_hdr_) {
        return true;
    }

    DestroyFgContexts();
    if (!backend_) {
        return false;
    }

    FfxOpticalflowContextDescription of_desc{};
    of_desc.backendInterface = backend_->MakeFfxInterface();
    of_desc.flags = 0u;
    of_desc.resolution = {of_w, of_h};
    const FfxErrorCode of_err = ffxOpticalflowContextCreate(&of_ctx_, &of_desc);
    if (of_err != FFX_OK) {
        LOG_ERROR(Render_Vulkan, "ffxOpticalflowContextCreate failed: {}", static_cast<s32>(of_err));
        std::fprintf(stderr, "[FSR3-FG] ffxOpticalflowContextCreate failed: %d\n",
                     static_cast<int>(of_err));
        std::fflush(stderr);
        return false;
    }

    FfxOpticalflowSharedResourceDescriptions of_shared{};
    const FfxErrorCode of_serr = ffxOpticalflowGetSharedResourceDescriptions(&of_ctx_, &of_shared);
    if (of_serr != FFX_OK) {
        LOG_ERROR(Render_Vulkan, "ffxOpticalflowGetSharedResourceDescriptions failed: {}",
                  static_cast<s32>(of_serr));
        ffxOpticalflowContextDestroy(&of_ctx_);
        return false;
    }

    const bool need_of_scaled = (of_w != display_w || of_h != display_h);
    if (!backend_->EnsureManagedImage(of_vector_tex_, of_shared.opticalFlowVector) ||
        (need_of_scaled &&
         !backend_->EnsureManagedImage(of_vector_scaled_tex_, of_shared.opticalFlowVector)) ||
        !backend_->EnsureManagedImage(of_scd_tex_, of_shared.opticalFlowSCD)) {
        LOG_ERROR(Render_Vulkan, "FSR3-FG failed to allocate Optical Flow shared textures");
        ffxOpticalflowContextDestroy(&of_ctx_);
        backend_->DestroyManagedImage(of_vector_tex_);
        backend_->DestroyManagedImage(of_vector_scaled_tex_);
        backend_->DestroyManagedImage(of_scd_tex_);
        return false;
    }

    FfxFrameInterpolationContextDescription fi_desc{};
    fi_desc.flags = FFX_FRAMEINTERPOLATION_ENABLE_DEPTH_INVERTED;
    if (is_hdr) {
        fi_desc.flags |= FFX_FRAMEINTERPOLATION_ENABLE_HDR_COLOR_INPUT;
    }
    fi_desc.maxRenderSize = {max_render_w, max_render_h};
    fi_desc.displaySize = {display_w, display_h};
    fi_desc.backBufferFormat = interp_format;
    fi_desc.previousInterpolationSourceFormat = present_format;
    fi_desc.backendInterface = backend_->MakeFfxInterface();
    const FfxErrorCode fi_err = ffxFrameInterpolationContextCreate(&fi_ctx_, &fi_desc);
    if (fi_err != FFX_OK) {
        LOG_ERROR(Render_Vulkan, "ffxFrameInterpolationContextCreate failed: {}",
                  static_cast<s32>(fi_err));
        std::fprintf(stderr, "[FSR3-FG] ffxFrameInterpolationContextCreate failed: %d\n",
                     static_cast<int>(fi_err));
        std::fflush(stderr);
        backend_->DestroyManagedImage(of_vector_tex_);
        backend_->DestroyManagedImage(of_vector_scaled_tex_);
        backend_->DestroyManagedImage(of_scd_tex_);
        ffxOpticalflowContextDestroy(&of_ctx_);
        return false;
    }

    fg_ctx_created_ = true;
    fg_display_w_ = display_w;
    fg_display_h_ = display_h;
    fg_of_w_ = of_w;
    fg_of_h_ = of_h;
    fg_max_render_w_ = max_render_w;
    fg_max_render_h_ = max_render_h;
    fg_present_format_ = present_format;
    fg_interp_format_ = interp_format;
    fg_is_hdr_ = is_hdr;
    first_fg_frame_ = true;

    LOG_INFO(Render_Vulkan,
             "FSR3-FG contexts ready: display={}x{}, of={}x{}, maxRender={}x{}, hdr={}, ofVec={}x{}",
             display_w, display_h, of_w, of_h, max_render_w, max_render_h, is_hdr,
             of_vector_tex_.width, of_vector_tex_.height);
    std::fprintf(stderr,
                 "[FSR3-FG] Contexts ready: display=%ux%u, of=%ux%u, maxRender=%ux%u, hdr=%d, "
                 "presentFmt=%d, interpFmt=%d, ofVec=%ux%u\n",
                 display_w, display_h, of_w, of_h, max_render_w, max_render_h, is_hdr ? 1 : 0,
                 static_cast<int>(present_format), static_cast<int>(interp_format),
                 of_vector_tex_.width, of_vector_tex_.height);
    std::fflush(stderr);
    return true;
}

bool Fsr3Pass::CaptureHudlessSnapshot(VideoCore::Image& vo_img) {
    if (!fg_enabled_ || !vo_img.backing) {
        return false;
    }
    const u32 w = vo_img.info.size.width;
    const u32 h = vo_img.info.size.height;
    const vk::Format fmt = vo_img.info.pixel_format;
    const VAddr addr = vo_img.info.guest_address;
    if (w < 64 || h < 64 || fmt == vk::Format::eUndefined || addr == 0) {
        return false;
    }

    // Reuse slot matching guest_address (ping-pong swapchain targets) or overwrite oldest slot.
    HudlessRawSlot* slot = nullptr;
    for (auto& s : hudless_raw_) {
        if (s.guest_addr == addr && s.image) {
            slot = &s;
            break;
        }
    }
    if (!slot) {
        slot = &hudless_raw_[hudless_next_slot_ & 1u];
        hudless_next_slot_ = (hudless_next_slot_ + 1u) & 1u;
    }

    const auto device = instance_.GetDevice();
    const auto allocator = instance_.GetAllocator();
    if (!slot->image || slot->width != w || slot->height != h || slot->image_fmt != fmt) {
        if (slot->cached_view || slot->image) {
            auto old_v = slot->cached_view;
            auto old_i = slot->image;
            auto old_a = slot->allocation;
            scheduler_.DeferOperation([device, allocator, old_v, old_i, old_a]() {
                if (old_v) {
                    device.destroyImageView(old_v);
                }
                if (old_i && old_a) {
                    vmaDestroyImage(allocator, static_cast<VkImage>(old_i), old_a);
                }
            });
            slot->cached_view = nullptr;
            slot->cached_view_fmt = vk::Format::eUndefined;
            slot->image = nullptr;
            slot->allocation = nullptr;
        }
        const VkImageCreateInfo ci{
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = static_cast<VkFormat>(fmt),
            .extent = {w, h, 1u},
            .mipLevels = 1u,
            .arrayLayers = 1u,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
        const VmaAllocationCreateInfo alloc_ci{
            .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        };
        VkImage raw_img = VK_NULL_HANDLE;
        VmaAllocation alloc = VK_NULL_HANDLE;
        const VkResult res =
            vmaCreateImage(allocator, &ci, &alloc_ci, &raw_img, &alloc, nullptr);
        if (res != VK_SUCCESS || !raw_img) {
            LOG_ERROR(Render_Vulkan, "FSR3-FG failed to allocate HUD-less snapshot: {}",
                      static_cast<s32>(res));
            return false;
        }
        slot->image = vk::Image{raw_img};
        slot->allocation = alloc;
        slot->width = w;
        slot->height = h;
        slot->image_fmt = fmt;
        slot->layout = vk::ImageLayout::eUndefined;
    }

    scheduler_.EndRendering();

    const vk::ImageLayout orig_layout = vo_img.backing->state.layout;
    const vk::PipelineStageFlags2 orig_stage = vo_img.backing->state.pl_stage;
    const vk::AccessFlags2 orig_access = vo_img.backing->state.access_mask;
    const vk::ImageSubresourceRange color_range{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = 1,
    };

    const std::array pre_barriers{
        vk::ImageMemoryBarrier2{
            .srcStageMask = orig_stage != vk::PipelineStageFlagBits2::eNone
                                ? orig_stage
                                : vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = orig_access,
            .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
            .oldLayout = orig_layout,
            .newLayout = vk::ImageLayout::eTransferSrcOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = vo_img.GetImage(),
            .subresourceRange = color_range,
        },
        vk::ImageMemoryBarrier2{
            .srcStageMask = slot->layout == vk::ImageLayout::eUndefined
                                ? vk::PipelineStageFlagBits2::eTopOfPipe
                                : vk::PipelineStageFlagBits2::eFragmentShader,
            .srcAccessMask = slot->layout == vk::ImageLayout::eUndefined
                                 ? vk::AccessFlagBits2::eNone
                                 : vk::AccessFlagBits2::eShaderRead,
            .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .oldLayout = slot->layout,
            .newLayout = vk::ImageLayout::eTransferDstOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = slot->image,
            .subresourceRange = color_range,
        },
    };
    scheduler_.PipelineBarrier2(nullptr, {}, pre_barriers);

    const vk::ImageCopy region{
        .srcSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor,
                           .mipLevel = 0,
                           .baseArrayLayer = 0,
                           .layerCount = 1},
        .dstSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor,
                           .mipLevel = 0,
                           .baseArrayLayer = 0,
                           .layerCount = 1},
        .extent = {w, h, 1u},
    };
    scheduler_.CopyImage(vo_img.GetImage(), vk::ImageLayout::eTransferSrcOptimal, slot->image,
                         vk::ImageLayout::eTransferDstOptimal, std::span{&region, 1});

    const vk::ImageLayout restore_layout = orig_layout != vk::ImageLayout::eUndefined
                                               ? orig_layout
                                               : vk::ImageLayout::eColorAttachmentOptimal;
    const std::array post_barriers{
        vk::ImageMemoryBarrier2{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferRead,
            .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
            .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentRead |
                             vk::AccessFlagBits2::eColorAttachmentWrite,
            .oldLayout = vk::ImageLayout::eTransferSrcOptimal,
            .newLayout = restore_layout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = vo_img.GetImage(),
            .subresourceRange = color_range,
        },
        vk::ImageMemoryBarrier2{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
            .oldLayout = vk::ImageLayout::eTransferDstOptimal,
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = slot->image,
            .subresourceRange = color_range,
        },
    };
    scheduler_.PipelineBarrier2(nullptr, {}, post_barriers);

    // Sync guest VideoOut image state so subsequent UI pass transitions match Vulkan reality.
    vo_img.backing->state.layout = restore_layout;
    vo_img.backing->state.pl_stage = vk::PipelineStageFlagBits2::eColorAttachmentOutput;
    vo_img.backing->state.access_mask = vk::AccessFlagBits2::eColorAttachmentRead |
                                        vk::AccessFlagBits2::eColorAttachmentWrite;
    if (!vo_img.backing->subresource_states.empty()) {
        vo_img.backing->subresource_states.clear();
        vo_img.backing->subres_divergent = 0;
        vo_img.backing->subres_stage_union = {};
    }
    vo_img.BumpStateEpoch();
    VideoCore::Skipcache::Framework::Instance().BumpLayoutGen();

    slot->guest_addr = addr;
    slot->layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    slot->valid = true;

    if (!first_hudless_logged_) {
        first_hudless_logged_ = true;
        std::fprintf(stderr,
                     "[FSR3-FG] First HUD-less snapshot captured: addr=0x%llx %ux%u fmt=%s\n",
                     static_cast<unsigned long long>(addr), w, h, vk::to_string(fmt).c_str());
        std::fflush(stderr);
    }
    return true;
}

bool Fsr3Pass::AcquireHudlessRawView(VAddr guest_addr, vk::Format view_fmt, HudlessRawView& out) {
    out = {};
    if (!fg_enabled_ || guest_addr == 0 || view_fmt == vk::Format::eUndefined) {
        return false;
    }
    for (auto& slot : hudless_raw_) {
        if (!slot.valid || slot.guest_addr != guest_addr || !slot.image) {
            continue;
        }
        if (!slot.cached_view || slot.cached_view_fmt != view_fmt) {
            const auto device = instance_.GetDevice();
            if (slot.cached_view) {
                auto old_v = slot.cached_view;
                scheduler_.DeferOperation([device, old_v]() {
                    if (old_v) {
                        device.destroyImageView(old_v);
                    }
                });
                slot.cached_view = nullptr;
            }
            const vk::ImageViewCreateInfo ci{
                .image = slot.image,
                .viewType = vk::ImageViewType::e2D,
                .format = view_fmt,
                .components =
                    {
                        .r = vk::ComponentSwizzle::eIdentity,
                        .g = vk::ComponentSwizzle::eIdentity,
                        .b = vk::ComponentSwizzle::eIdentity,
                        .a = vk::ComponentSwizzle::eOne,
                    },
                .subresourceRange =
                    {
                        .aspectMask = vk::ImageAspectFlagBits::eColor,
                        .baseMipLevel = 0,
                        .levelCount = 1,
                        .baseArrayLayer = 0,
                        .layerCount = 1,
                    },
            };
            auto [vres, view] = device.createImageView(ci);
            if (vres != vk::Result::eSuccess || !view) {
                LOG_ERROR(Render_Vulkan, "FSR3-FG HUD-less createImageView({}) failed: {}",
                          vk::to_string(view_fmt), vk::to_string(vres));
                return false;
            }
            slot.cached_view = view;
            slot.cached_view_fmt = view_fmt;
        }
        slot.valid = false; // Consume once per flip so stale frames are never reused.
        out = HudlessRawView{
            .image = slot.image,
            .view = slot.cached_view,
            .view_format = view_fmt,
            .width = slot.width,
            .height = slot.height,
        };
        return true;
    }
    return false;
}

bool Fsr3Pass::ExecuteFrameGen(ExternalImageResource& present_color,
                               FfxSurfaceFormat present_format,
                               ExternalImageResource* hudless_color,
                               ExternalImageResource& out_interp, FfxSurfaceFormat interp_format,
                               u32 width, u32 height, bool is_hdr, const FgConfig& cfg,
                               float* out_frame_delta_ms) {
    if (UpscalerPlugin* fg_plugin = UpscalerPlugin::ActiveFg()) {
        if (!cfg.enabled || (!plugin_ctx_created_ && !ctx_created_) || !plugin_last_fg_valid_ ||
            !present_color.image || !present_color.srv_view || !out_interp.image ||
            !out_interp.uav_view || width < 64 || height < 64) {
            return false;
        }
        VideoCore::Image* depth_img =
            texture_cache_.TryGetImage(plugin_last_depth_id_, plugin_last_depth_uid_);
        VideoCore::Image* mv_img =
            texture_cache_.TryGetImage(plugin_last_mv_id_, plugin_last_mv_uid_);
        if (!depth_img || !depth_img->backing || !mv_img || !mv_img->backing) {
            return false;
        }
        if (!plugin_fg_ctx_created_ || plugin_fg_display_w_ != width ||
            plugin_fg_display_h_ != height || plugin_fg_render_w_ != last_fg_inputs_.render_w ||
            plugin_fg_render_h_ != last_fg_inputs_.render_h ||
            plugin_fg_format_ != present_color.vk_format) {
            if (plugin_fg_ctx_created_) {
                scheduler_.Finish();
                fg_plugin->FgDestroyContext();
                plugin_fg_ctx_created_ = false;
            }
            const RcUpscalerFgCreateDesc fg_desc{
                .struct_size = sizeof(RcUpscalerFgCreateDesc),
                .display_width = width,
                .display_height = height,
                .render_width = last_fg_inputs_.render_w,
                .render_height = last_fg_inputs_.render_h,
                .backbuffer_format = static_cast<VkFormat>(present_color.vk_format),
                .flags = (is_hdr ? RC_UPSCALER_CREATE_HDR : 0u) | RC_UPSCALER_CREATE_DEPTH_INVERTED,
            };
            scheduler_.EndRendering();
            if (!fg_plugin->FgCreateContext(scheduler_.CommandBuffer(), fg_desc)) {
                return false;
            }
            plugin_fg_ctx_created_ = true;
            plugin_fg_display_w_ = width;
            plugin_fg_display_h_ = height;
            plugin_fg_render_w_ = last_fg_inputs_.render_w;
            plugin_fg_render_h_ = last_fg_inputs_.render_h;
            plugin_fg_format_ = present_color.vk_format;
            first_fg_frame_ = true;
        }

        const bool reset = first_fg_frame_ || has_pending_fg_reset_;
        first_fg_frame_ = false;
        has_pending_fg_reset_ = false;

        runtime_.Transit(depth_img, vk::ImageLayout::eDepthStencilReadOnlyOptimal,
                         vk::PipelineStageFlagBits2::eComputeShader,
                         vk::AccessFlagBits2::eShaderRead);
        runtime_.FlushBarriers();
        scheduler_.EndRendering();
        const vk::CommandBuffer cmd = scheduler_.CommandBuffer();

        ExternalImageResource ext_depth{};
        ExternalImageResource ext_mv{};
        InitExternalFromImage(*depth_img, plugin_last_depth_view_, {}, ext_depth);
        InitExternalFromImage(*mv_img, plugin_last_mv_view_, {}, ext_mv);
        ext_depth.vk_format = vk::Format::eR32Sfloat;

        BarrierExternal(cmd, present_color, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits2::eComputeShader,
                        vk::AccessFlagBits2::eShaderRead);
        if (hudless_color && hudless_color->image) {
            BarrierExternal(cmd, *hudless_color, vk::ImageLayout::eShaderReadOnlyOptimal,
                            vk::PipelineStageFlagBits2::eComputeShader,
                            vk::AccessFlagBits2::eShaderRead);
        }
        BarrierExternal(cmd, ext_depth, vk::ImageLayout::eDepthStencilReadOnlyOptimal,
                        vk::PipelineStageFlagBits2::eComputeShader,
                        vk::AccessFlagBits2::eShaderRead, vk::ImageAspectFlagBits::eDepth);
        BarrierExternal(cmd, ext_mv, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits2::eComputeShader,
                        vk::AccessFlagBits2::eShaderRead);
        BarrierExternal(cmd, out_interp, vk::ImageLayout::eGeneral,
                        vk::PipelineStageFlagBits2::eComputeShader,
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite);

        RcUpscalerFgFrame fg{};
        fg.struct_size = sizeof(fg);
        fg.cmd = static_cast<VkCommandBuffer>(cmd);
        fg.backbuffer = ToPluginImage(present_color, width, height, vk::ImageAspectFlagBits::eColor);
        if (hudless_color && hudless_color->image) {
            fg.hudless = ToPluginImage(*hudless_color, width, height, vk::ImageAspectFlagBits::eColor);
        }
        fg.depth = ToPluginImage(ext_depth, depth_img->info.size.width, depth_img->info.size.height,
                                 vk::ImageAspectFlagBits::eDepth);
        fg.motion_vectors = ToPluginImage(ext_mv, mv_img->info.size.width, mv_img->info.size.height,
                                          vk::ImageAspectFlagBits::eColor);
        fg.output = ToPluginImage(out_interp, width, height, vk::ImageAspectFlagBits::eColor);
        fg.output.view = static_cast<VkImageView>(out_interp.uav_view);
        fg.jitter_x = plugin_last_jx_;
        fg.jitter_y = plugin_last_jy_;
        fg.mv_scale_x = -1.0f;
        fg.mv_scale_y = -1.0f;
        fg.camera_near = last_fg_inputs_.camera_near;
        fg.camera_far = last_fg_inputs_.camera_far;
        fg.fov_y_rad = last_fg_inputs_.camera_fov_y_rad;
        fg.frame_delta_ms = last_fg_inputs_.frame_delta_ms;
        fg.multi_frame_count = 1u;
        fg.multi_frame_index = 1u;
        fg.flags = reset ? RC_UPSCALER_FRAME_RESET : 0u;

        const bool ok = fg_plugin->FgDispatch(fg);
        SyncImageState(*depth_img, ext_depth);
        SyncImageState(*mv_img, ext_mv);
        if (out_frame_delta_ms) {
            *out_frame_delta_ms = last_fg_inputs_.frame_delta_ms;
        }
        return ok;
    }

    if (!cfg.enabled || (!ctx_created_ && !plugin_ctx_created_) || !backend_ ||
        !last_fg_inputs_.valid) {
        return false;
    }
    if (!present_color.image || !present_color.srv_view || !out_interp.image ||
        !out_interp.uav_view || width < 64 || height < 64) {
        return false;
    }
    if (fg_unsupported_logged_) {
        return false;
    }
    if (!fg_ctx_created_) {
        std::string reason;
        if (!CheckFrameGenSupport(instance_, &reason)) {
            fg_unsupported_logged_ = true;
            LOG_WARNING(Render_Vulkan, "FSR3-FG disabled: {}", reason);
            std::fprintf(stderr, "[FSR3-FG] Disabled: %s\n", reason.c_str());
            std::fflush(stderr);
            return false;
        }
    }

    const u32 ring = last_fg_inputs_.ring_index & 1u;
    if (!dilated_depth_tex_[ring].res.image || !dilated_mv_tex_[ring].res.image ||
        !reconstructed_depth_tex_[ring].res.image) {
        return false;
    }
    const bool of_half_enabled = IsOfHalfEnabled();
    const u32 of_w = of_half_enabled ? std::max((width + 1u) / 2u, 64u) : width;
    const u32 of_h = of_half_enabled ? std::max((height + 1u) / 2u, 64u) : height;
    if (!EnsureFgContexts(width, height, of_w, of_h, ctx_max_render_w_, ctx_max_render_h_,
                          present_format, interp_format, is_hdr)) {
        fg_unsupported_logged_ = true;
        return false;
    }

    const bool reset = first_fg_frame_ || has_pending_fg_reset_;
    first_fg_frame_ = false;
    has_pending_fg_reset_ = false;
    if (reset) {
        ++fg_reset_frames_;
    }

    const FfxBackbufferTransferFunction tf =
        is_hdr ? FFX_BACKBUFFER_TRANSFER_FUNCTION_PQ : FFX_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
    const float min_luma = 0.0f;
    const float max_luma = is_hdr ? 1000.0f : 1.0f;

    const bool has_hudless =
        hudless_color && hudless_color->image && hudless_color->srv_view;

    // 1. Optical Flow: prefer sharp pre-MB Forward target (consistent linear HDR scRGB luma,
    // zero Motion Blur interference, zero HUD) while keeping native MB in FrameInterpolation.
    static const bool of_pre_mb_enabled = []() {
        const char* v = std::getenv("RC_FSR3_FG_OF_PRE_MB");
        if (!v || v[0] == '\0') {
            return true;
        }
        return v[0] != '0' && v[0] != 'n' && v[0] != 'N' && v[0] != 'f' && v[0] != 'F';
    }();
    ExternalImageResource* of_color_ptr = has_hudless ? hudless_color : &present_color;
    const wchar_t* of_color_name = has_hudless ? L"FG_HudlessColor" : L"FG_PresentColor";
    FfxSurfaceFormat of_color_fmt = present_format;
    u32 of_src_w = width;
    u32 of_src_h = height;
    bool using_clean_of = false;

    if (of_pre_mb_enabled && of_clean_valid_[ring] && of_clean_tex_[ring].res.image &&
        of_clean_tex_[ring].res.srv_view) {
        of_color_ptr = &of_clean_tex_[ring].res;
        of_color_name = L"FG_OFCleanPreMB";
        of_color_fmt = FFX_SURFACE_FORMAT_R11G11B10_FLOAT;
        of_src_w = of_clean_tex_[ring].width;
        of_src_h = of_clean_tex_[ring].height;
        using_clean_of = true;
    }

    if (of_src_w != of_w || of_src_h != of_h) {
        if (!backend_->BlitExternalImage(*of_color_ptr, of_clean_scaled_tex_, of_color_fmt,
                                         of_src_w, of_src_h, of_w, of_h, L"FG_OFInputScaled")) {
            return false;
        }
        of_color_ptr = &of_clean_scaled_tex_.res;
        of_color_name = L"FG_OFInputScaled";
    }

    const bool of_reset = reset || (using_clean_of != of_prev_used_clean_);
    of_prev_used_clean_ = using_clean_of;
    if (using_clean_of && !first_of_clean_logged_) {
        first_of_clean_logged_ = true;
        std::fprintf(stderr,
                     "[FSR3-FG] OpticalFlow using sharp pre-MB Forward target (%ux%u -> %ux%u, "
                     "scRGB luma, half=%d); native MB preserved in FI\n",
                     of_src_w, of_src_h, of_w, of_h, of_half_enabled ? 1 : 0);
        std::fflush(stderr);
    }

    FfxOpticalflowDispatchDescription of_d{};
    of_d.commandList = reinterpret_cast<FfxCommandList>(1);
    of_d.color = MakeExternalFfxResource(of_color_ptr, of_color_fmt, of_w, of_h,
                                         FFX_RESOURCE_USAGE_READ_ONLY, of_color_name);
    of_d.opticalFlowVector = MakeExternalFfxResource(&of_vector_tex_.res, of_vector_tex_.format,
                                                     of_vector_tex_.width, of_vector_tex_.height,
                                                     FFX_RESOURCE_USAGE_UAV, L"FG_OFVector");
    of_d.opticalFlowSCD = MakeExternalFfxResource(&of_scd_tex_.res, of_scd_tex_.format,
                                                  of_scd_tex_.width, of_scd_tex_.height,
                                                  FFX_RESOURCE_USAGE_UAV, L"FG_OFSCD");
    of_d.reset = of_reset;
    of_d.backbufferTransferFunction =
        using_clean_of ? static_cast<int>(FFX_BACKBUFFER_TRANSFER_FUNCTION_SCRGB)
                       : static_cast<int>(tf);
    of_d.minMaxLuminance =
        using_clean_of ? FfxFloatCoords2D{0.0f, 800.0f} : FfxFloatCoords2D{min_luma, max_luma};

    const FfxErrorCode of_err = ffxOpticalflowContextDispatch(&of_ctx_, &of_d);
    if (of_err != FFX_OK) {
        LOG_ERROR(Render_Vulkan, "ffxOpticalflowContextDispatch failed: {}",
                  static_cast<s32>(of_err));
        return false;
    }

    // For half-res OF, double integer pixel vectors so FI callbacks can use opticalFlowScale =
    // 1/displaySize and blockSize = 16 consistently for both GetOpticalFlowSize() and LoadOpticalFlow().
    ManagedImage* fi_of_vec = &of_vector_tex_;
    int fi_of_block_size = 8;
    if (of_half_enabled && of_vector_scaled_tex_.res.image) {
        if (backend_->DispatchScaleOfVector(of_vector_tex_.res, of_vector_scaled_tex_.res,
                                            of_vector_tex_.width, of_vector_tex_.height, 2)) {
            fi_of_vec = &of_vector_scaled_tex_;
            fi_of_block_size = 16;
        }
    }

    // When running FSR3-FG alongside an external upscaler plugin (e.g. DLSS SR), populate the
    // dilated depth/MV and reconstructed previous depth surfaces via ffxFrameInterpolationPrepare.
    if (plugin_ctx_created_ && !ctx_created_) {
        VideoCore::Image* prep_depth =
            texture_cache_.TryGetImage(plugin_last_depth_id_, plugin_last_depth_uid_);
        VideoCore::Image* prep_mv =
            texture_cache_.TryGetImage(plugin_last_mv_id_, plugin_last_mv_uid_);
        if (!prep_depth || !prep_depth->backing || !prep_mv || !prep_mv->backing) {
            return false;
        }
        runtime_.Transit(prep_depth, vk::ImageLayout::eDepthStencilReadOnlyOptimal,
                         vk::PipelineStageFlagBits2::eComputeShader,
                         vk::AccessFlagBits2::eShaderRead);
        runtime_.FlushBarriers();

        ExternalImageResource ext_pdepth{};
        ExternalImageResource ext_pmv{};
        InitExternalFromImage(*prep_depth, plugin_last_depth_view_, {}, ext_pdepth);
        InitExternalFromImage(*prep_mv, plugin_last_mv_view_, {}, ext_pmv);

        FfxFrameInterpolationPrepareDescription prep_d{};
        prep_d.flags = 0u;
        prep_d.commandList = reinterpret_cast<FfxCommandList>(1);
        prep_d.renderSize = {last_fg_inputs_.render_w, last_fg_inputs_.render_h};
        prep_d.jitterOffset = {plugin_last_jx_, plugin_last_jy_};
        prep_d.motionVectorScale = {-1.0f, -1.0f};
        prep_d.frameTimeDelta = last_fg_inputs_.frame_delta_ms;
        prep_d.cameraNear = last_fg_inputs_.camera_near;
        prep_d.cameraFar = last_fg_inputs_.camera_far;
        prep_d.viewSpaceToMetersFactor = 1.0f;
        prep_d.cameraFovAngleVertical = last_fg_inputs_.camera_fov_y_rad;
        prep_d.depth = MakeExternalFfxResource(&ext_pdepth, FFX_SURFACE_FORMAT_R32_FLOAT,
                                               prep_depth->info.size.width,
                                               prep_depth->info.size.height,
                                               FFX_RESOURCE_USAGE_DEPTHTARGET, L"PluginFG_Depth");
        prep_d.motionVectors = MakeExternalFfxResource(
            &ext_pmv, FFX_SURFACE_FORMAT_R16G16_FLOAT, prep_mv->info.size.width,
            prep_mv->info.size.height, FFX_RESOURCE_USAGE_READ_ONLY, L"PluginFG_MV");
        prep_d.frameID = fg_frame_id_;
        prep_d.dilatedDepth = MakeExternalFfxResource(
            &dilated_depth_tex_[ring].res, FFX_SURFACE_FORMAT_R32_FLOAT,
            dilated_depth_tex_[ring].width, dilated_depth_tex_[ring].height,
            FFX_RESOURCE_USAGE_UAV, L"PluginFG_DilatedDepth");
        prep_d.dilatedMotionVectors = MakeExternalFfxResource(
            &dilated_mv_tex_[ring].res, FFX_SURFACE_FORMAT_R16G16_FLOAT,
            dilated_mv_tex_[ring].width, dilated_mv_tex_[ring].height, FFX_RESOURCE_USAGE_UAV,
            L"PluginFG_DilatedMV");
        prep_d.reconstructedPrevDepth = MakeExternalFfxResource(
            &reconstructed_depth_tex_[ring].res, FFX_SURFACE_FORMAT_R32_UINT,
            reconstructed_depth_tex_[ring].width, reconstructed_depth_tex_[ring].height,
            FFX_RESOURCE_USAGE_UAV, L"PluginFG_ReconstructedDepth");
        prep_d.cameraUp[1] = 1.0f;
        prep_d.cameraRight[0] = 1.0f;
        prep_d.cameraForward[2] = 1.0f;

        const FfxErrorCode prep_err = ffxFrameInterpolationPrepare(&fi_ctx_, &prep_d);
        SyncImageState(*prep_depth, ext_pdepth);
        SyncImageState(*prep_mv, ext_pmv);
        if (prep_err != FFX_OK) {
            LOG_ERROR(Render_Vulkan, "ffxFrameInterpolationPrepare failed: {}",
                      static_cast<s32>(prep_err));
            return false;
        }
    }

    // 2. Frame Interpolation (uses dilated depth/MV/reconstructed depth from FSR3 or FI Prepare)
    FfxFrameInterpolationDispatchDescription fi_d{};
    fi_d.commandList = reinterpret_cast<FfxCommandList>(1);
    fi_d.displaySize = {width, height};
    fi_d.renderSize = {last_fg_inputs_.render_w, last_fg_inputs_.render_h};
    fi_d.currentBackBuffer = MakeExternalFfxResource(
        &present_color, present_format, width, height, FFX_RESOURCE_USAGE_READ_ONLY,
        L"FG_CurrentBackBuffer");
    fi_d.currentBackBuffer_HUDLess =
        has_hudless ? MakeExternalFfxResource(hudless_color, present_format, width, height,
                                              FFX_RESOURCE_USAGE_READ_ONLY, L"FG_HudlessBackBuffer")
                    : FfxResource{};
    fi_d.output = MakeExternalFfxResource(&out_interp, interp_format, width, height,
                                          FFX_RESOURCE_USAGE_UAV, L"FG_InterpolatedOutput");
    fi_d.interpolationRect = {0, 0, static_cast<s32>(width), static_cast<s32>(height)};
    fi_d.opticalFlowVector = MakeExternalFfxResource(&fi_of_vec->res, fi_of_vec->format,
                                                     fi_of_vec->width, fi_of_vec->height,
                                                     FFX_RESOURCE_USAGE_READ_ONLY, L"FG_OFVector");
    fi_d.opticalFlowSceneChangeDetection = MakeExternalFfxResource(
        &of_scd_tex_.res, of_scd_tex_.format, of_scd_tex_.width, of_scd_tex_.height,
        FFX_RESOURCE_USAGE_READ_ONLY, L"FG_OFSCD");
    fi_d.opticalFlowBufferSize = {fi_of_vec->width, fi_of_vec->height};
    fi_d.opticalFlowScale = {1.0f / static_cast<float>(width), 1.0f / static_cast<float>(height)};
    fi_d.opticalFlowBlockSize = fi_of_block_size;
    fi_d.cameraNear = last_fg_inputs_.camera_near;
    fi_d.cameraFar = last_fg_inputs_.camera_far;
    fi_d.cameraFovAngleVertical = last_fg_inputs_.camera_fov_y_rad;
    fi_d.viewSpaceToMetersFactor = 1.0f;
    fi_d.frameTimeDelta = last_fg_inputs_.frame_delta_ms;
    fi_d.reset = reset;
    fi_d.backBufferTransferFunction = tf;
    fi_d.minMaxLuminance[0] = min_luma;
    fi_d.minMaxLuminance[1] = max_luma;
    fi_d.frameID = fg_frame_id_++; // Must increment by exactly 1 every call

    fi_d.dilatedDepth = MakeExternalFfxResource(&dilated_depth_tex_[ring].res,
                                                FFX_SURFACE_FORMAT_R32_FLOAT,
                                                dilated_depth_tex_[ring].width,
                                                dilated_depth_tex_[ring].height,
                                                FFX_RESOURCE_USAGE_READ_ONLY, L"FSR3_DilatedDepth");
    fi_d.dilatedMotionVectors = MakeExternalFfxResource(
        &dilated_mv_tex_[ring].res, FFX_SURFACE_FORMAT_R16G16_FLOAT, dilated_mv_tex_[ring].width,
        dilated_mv_tex_[ring].height, FFX_RESOURCE_USAGE_READ_ONLY, L"FSR3_DilatedMV");
    fi_d.reconstructedPrevDepth = MakeExternalFfxResource(
        &reconstructed_depth_tex_[ring].res, FFX_SURFACE_FORMAT_R32_UINT,
        reconstructed_depth_tex_[ring].width, reconstructed_depth_tex_[ring].height,
        FFX_RESOURCE_USAGE_READ_ONLY, L"FSR3_ReconstructedPrevNearestDepth");

    if (cfg.debug_view) {
        fi_d.flags |= FFX_FRAMEINTERPOLATION_DISPATCH_DRAW_DEBUG_VIEW;
    }
    if (cfg.tear_lines) {
        fi_d.flags |= FFX_FRAMEINTERPOLATION_DISPATCH_DRAW_DEBUG_TEAR_LINES;
    }

    const FfxErrorCode fi_err = ffxFrameInterpolationDispatch(&fi_ctx_, &fi_d);
    if (fi_err != FFX_OK) {
        LOG_ERROR(Render_Vulkan, "ffxFrameInterpolationDispatch failed: {}",
                  static_cast<s32>(fi_err));
        return false;
    }

    if (out_frame_delta_ms) {
        *out_frame_delta_ms = last_fg_inputs_.frame_delta_ms;
    }

    if (has_hudless) {
        ++fg_hudless_frames_;
    }
    ++fg_dispatched_frames_;
    if (!first_fg_logged_) {
        first_fg_logged_ = true;
        std::fprintf(stderr,
                     "[FSR3-FG] First frame interpolated: display=%ux%u render=%ux%u dt=%.2fms "
                     "reset=%d hudless=%d debug=%d tear=%d\n",
                     width, height, last_fg_inputs_.render_w, last_fg_inputs_.render_h,
                     last_fg_inputs_.frame_delta_ms, reset ? 1 : 0, has_hudless ? 1 : 0,
                     cfg.debug_view ? 1 : 0, cfg.tear_lines ? 1 : 0);
        std::fflush(stderr);
    } else if ((fg_dispatched_frames_ % 300ULL) == 0ULL) {
        LOG_DEBUG(Render_Vulkan,
                  "FSR3-FG alive: interpFrames={} hudlessFrames={} resets={} lastDt={:.2f}ms",
                  fg_dispatched_frames_, fg_hudless_frames_, fg_reset_frames_,
                  last_fg_inputs_.frame_delta_ms);
    }
    return true;
}

} // namespace Vulkan::Fsr3
