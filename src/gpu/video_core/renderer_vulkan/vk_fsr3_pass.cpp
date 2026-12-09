// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/renderer_vulkan/vk_fsr3_pass.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <FidelityFX/gpu/fsr3upscaler/ffx_fsr3upscaler_resources.h>

#include "common/logging/log.h"
#include "video_core/amdgpu/resource.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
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
    DestroyContext();
    if (backend_) {
        backend_->Shutdown();
        backend_.reset();
    }
}

void Fsr3Pass::DestroyContext() {
    if (backend_) {
        backend_->DestroyManagedImage(reactive_mask_tex_);
        backend_->DestroyManagedImage(pre_mb_color_tex_);
        backend_->DestroyManagedImage(dilated_depth_tex_);
        backend_->DestroyManagedImage(dilated_mv_tex_);
        backend_->DestroyManagedImage(reconstructed_depth_tex_);
    }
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

    if (!backend_->EnsureManagedImage(dilated_depth_tex_, shared_descs.dilatedDepth) ||
        !backend_->EnsureManagedImage(dilated_mv_tex_, shared_descs.dilatedMotionVectors) ||
        !backend_->EnsureManagedImage(reconstructed_depth_tex_,
                                      shared_descs.reconstructedPrevNearestDepth)) {
        LOG_ERROR(Render_Vulkan, "FSR3 failed to allocate shared textures");
        DestroyContext();
        return false;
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
    if (!cfg.enabled) {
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

    if (std::string reason; !CheckDeviceSupport(instance_, &reason)) {
        if (!unsupported_logged_) {
            unsupported_logged_ = true;
            LOG_WARNING(Render_Vulkan, "FSR3 disabled (falling back to native TAA): {}", reason);
        }
        return false;
    }

    if (is_mb_downsample) {
        if (bypass_mode != 1 && cfg.reactive_mode != ReactiveMode::Off) {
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
    d.dilatedDepth = MakeExternalFfxResource(&dilated_depth_tex_.res, FFX_SURFACE_FORMAT_R32_FLOAT,
                                             dilated_depth_tex_.width, dilated_depth_tex_.height,
                                             FFX_RESOURCE_USAGE_UAV, L"FSR3_DilatedDepth");
    d.dilatedMotionVectors = MakeExternalFfxResource(&dilated_mv_tex_.res,
                                                     FFX_SURFACE_FORMAT_R16G16_FLOAT,
                                                     dilated_mv_tex_.width,
                                                     dilated_mv_tex_.height,
                                                     FFX_RESOURCE_USAGE_UAV, L"FSR3_DilatedMV");
    d.reconstructedPrevNearestDepth = MakeExternalFfxResource(
        &reconstructed_depth_tex_.res, FFX_SURFACE_FORMAT_R32_UINT,
        reconstructed_depth_tex_.width, reconstructed_depth_tex_.height, FFX_RESOURCE_USAGE_UAV,
        L"FSR3_ReconstructedPrevNearestDepth");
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

    // Preserve crisp DebugView overlay or zero-sharpness bypass via clean image copy.
    if (cfg.debug_view || cfg.sharpness <= 0.0f) {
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

} // namespace Vulkan::Fsr3
