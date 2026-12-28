// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: MIT
//
// Optional AMD FSR 4.1.2 INT8 (DP4a) plugin built on rc_upscaler_plugin.h (ABI v3) and the
// minimal MIT-licensed C11 FSR 4.1.2 subset of UniversalScalers-Vulkan.
// Zero model weights or vendor binaries are bundled: point RC_FSR4_DIR to fsr4_shaders/.

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include <rc_upscaler_plugin.h>

#include "fsr4_spirv_patch.h"
#include "usvk_capabilities.h"
#include "usvk_fsr4.h"
#include "usvk_types.h"

namespace {

namespace fs = std::filesystem;

struct Fsr4State {
    RcUpscalerLogFn log{};
    VkInstance instance{VK_NULL_HANDLE};
    VkPhysicalDevice physical{VK_NULL_HANDLE};
    VkDevice device{VK_NULL_HANDLE};
    UsVkGpuCapabilities caps{};
    UsVkFsr4Variant variant{USVK_FSR4_VARIANT_AUTO};
    UsVkAssetLoader loader{};
    UsVkFsr4ShaderSet shaders{};
    UsVkFsr4Context* ctx{};
    bool has_shaders{false};
    bool initialized{false};
    bool has_compute_deriv{false};
    bool log_verbose{false};
    std::string asset_dir;
    std::vector<const char*> dev_exts;
    std::vector<std::vector<uint32_t>> patched_spirv;
    bool legacy_patch_fp32{false};
    bool legacy_strip_deriv{false};
    bool legacy_patch_forced{false};
    uint32_t render_w{0};
    uint32_t render_h{0};
    uint32_t output_w{0};
    uint32_t output_h{0};
    uint64_t dispatch_count{0};
    uint64_t last_frame_id{0};
} g_state;

template <typename... Args>
void Log(int32_t level, const char* fmt, Args... args) {
    if (!g_state.log) {
        return;
    }
    if constexpr (sizeof...(Args) == 0) {
        g_state.log(level, fmt);
    } else {
        std::array<char, 1024> buf{};
        std::snprintf(buf.data(), buf.size(), fmt, args...);
        g_state.log(level, buf.data());
    }
}

bool EnvFlag(const char* name, bool default_value) {
    const char* v = std::getenv(name);
    if (!v || v[0] == '\0') {
        return default_value;
    }
    return v[0] != '0' && v[0] != 'n' && v[0] != 'N' && v[0] != 'f' && v[0] != 'F';
}

UsVkFsr4Variant ParseVariant(const char* text) {
    if (!text || text[0] == '\0' || std::strcmp(text, "auto") == 0) {
        return USVK_FSR4_VARIANT_AUTO;
    }
    if (std::strcmp(text, "412_i8") == 0 || std::strcmp(text, "rdna3") == 0) {
        return USVK_FSR4_VARIANT_412_RDNA3;
    }
    if (std::strcmp(text, "412_lite_i8") == 0 || std::strcmp(text, "lite") == 0) {
        return USVK_FSR4_VARIANT_412_LITE;
    }
    if (std::strcmp(text, "412_i8_2") == 0 || std::strcmp(text, "navi2") == 0) {
        return USVK_FSR4_VARIANT_412_NAVI2;
    }
    if (std::strcmp(text, "412_fp8") == 0 || std::strcmp(text, "fp8") == 0) {
        return USVK_FSR4_VARIANT_412_FP8;
    }
    return USVK_FSR4_VARIANT_AUTO;
}

bool ResolveAssetDir(std::string& out_dir) {
    // usvkFsr4LoadShaderSet reads "fsr4_shaders/<file>" relative to rootDir, so return the
    // parent directory whether RC_FSR4_DIR points to fsr4_shaders/ or its parent.
    const char* env_dir = std::getenv("RC_FSR4_DIR");
    std::vector<fs::path> candidates;
    if (env_dir && env_dir[0] != '\0') {
        const fs::path p(env_dir);
        candidates.push_back(p);
        candidates.push_back(p.parent_path());
    } else {
        candidates.push_back(fs::path("."));
    }
    std::error_code ec;
    for (const auto& root : candidates) {
        if (root.empty()) {
            continue;
        }
        const fs::path sub = root / "fsr4_shaders";
        if (!fs::is_directory(sub, ec)) {
            continue;
        }
        for (const auto& entry : fs::directory_iterator(sub, ec)) {
            if (entry.path().extension() == ".spv") {
                out_dir = root.string();
                return true;
            }
        }
    }
    return false;
}

bool QuerySubgroupQuadSupport(VkPhysicalDevice physical) {
    VkPhysicalDeviceSubgroupProperties sg_props{};
    sg_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES;
    VkPhysicalDeviceProperties2 props2{};
    props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    props2.pNext = &sg_props;
    vkGetPhysicalDeviceProperties2(physical, &props2);
    return (sg_props.supportedOperations & VK_SUBGROUP_FEATURE_QUAD_BIT) != 0;
}

bool LegacyPatchAllowedByEnv(bool& out_forced) {
    const char* env = std::getenv("RC_FSR4_PATCH_FP32");
    if (!env || env[0] == '\0') {
        out_forced = false;
        return true;
    }
    const bool enabled = (env[0] != '0' && env[0] != 'n' && env[0] != 'N' &&
                          env[0] != 'f' && env[0] != 'F');
    out_forced = enabled;
    return enabled;
}

bool CanRunLegacyPatchedVariant(const UsVkGpuCapabilities& caps, UsVkFsr4Variant v,
                                bool has_subgroup_quad) {
    if (!caps.supportsDot4 || !caps.supportsStorageImageExtendedFormats ||
        !caps.supportsStorageImageWriteWithoutFormat) {
        return false;
    }
    switch (v) {
    case USVK_FSR4_VARIANT_412_RDNA3:
        return caps.supportsInt8 && has_subgroup_quad;
    case USVK_FSR4_VARIANT_412_LITE:
        return has_subgroup_quad;
    case USVK_FSR4_VARIANT_412_NAVI2:
        return true;
    default:
        return false;
    }
}

UsVkFsr4Variant SelectVariant(const UsVkGpuCapabilities& caps, UsVkFsr4Variant requested,
                              bool allow_legacy, bool has_subgroup_quad) {
    if (requested != USVK_FSR4_VARIANT_AUTO) {
        return requested;
    }
    if (caps.supportsFsr4Fp8) {
        return USVK_FSR4_VARIANT_412_FP8;
    }
    if (caps.supportsFsr4Rdna3) {
        return USVK_FSR4_VARIANT_412_RDNA3;
    }
    if (caps.supportsFsr4Navi2) {
        return USVK_FSR4_VARIANT_412_NAVI2;
    }
    if (allow_legacy) {
        if (CanRunLegacyPatchedVariant(caps, USVK_FSR4_VARIANT_412_RDNA3, has_subgroup_quad)) {
            return USVK_FSR4_VARIANT_412_RDNA3;
        }
        if (CanRunLegacyPatchedVariant(caps, USVK_FSR4_VARIANT_412_NAVI2, has_subgroup_quad)) {
            return USVK_FSR4_VARIANT_412_NAVI2;
        }
    }
    return USVK_FSR4_VARIANT_AUTO;
}

bool IsVariantSupported(const UsVkGpuCapabilities& caps, UsVkFsr4Variant v) {
    switch (v) {
    case USVK_FSR4_VARIANT_412_FP8:
        return caps.supportsFsr4Fp8;
    case USVK_FSR4_VARIANT_412_RDNA3:
        return caps.supportsFsr4Rdna3;
    case USVK_FSR4_VARIANT_412_LITE:
        return caps.supportsFsr4Lite;
    case USVK_FSR4_VARIANT_412_NAVI2:
        return caps.supportsFsr4Navi2;
    default:
        return false;
    }
}

UsVkImage WrapImage(const RcUpscalerImage& img, UsVkImageLayout layout) {
    UsVkImage out{};
    out.image = img.image;
    out.view = img.view;
    out.vkFormat = img.format;
    out.format = usvkVkFormatToSurfaceFormat(img.format);
    out.extent = {img.width, img.height};
    out.mipLevels = img.range.levelCount ? img.range.levelCount : 1u;
    out.layout = layout;
    return out;
}

void SetLogger(RcUpscalerLogFn log_fn) {
    g_state.log = log_fn;
}

int32_t GetCaps(RcUpscalerCaps* out_caps) {
    if (!out_caps || out_caps->struct_size < sizeof(RcUpscalerCaps)) {
        return 0;
    }
    uint32_t flags = RC_UPSCALER_CAP_SUPPORTS_HDR;
    // Let FSR 4 run its built-in RCAS pass by default unless RC_FSR4_RCAS=host.
    const char* rcas_env = std::getenv("RC_FSR4_RCAS");
    if (!(rcas_env && std::strcmp(rcas_env, "host") == 0)) {
        flags |= RC_UPSCALER_CAP_SUPPORTS_SHARPENING;
    }
    if (EnvFlag("RC_FSR4_RGBA16F", true)) {
        flags |= RC_UPSCALER_CAP_NEEDS_RGBA16F_IO;
    }
    out_caps->flags = flags;
    out_caps->name = "FSR 4.1.2 (INT8)";
    out_caps->vendor = "AMD";
    return 1;
}

int32_t QueryInstanceExtensions(RcUpscalerRequirements* out_reqs) {
    if (!out_reqs || out_reqs->struct_size < sizeof(RcUpscalerRequirements)) {
        return 0;
    }
    out_reqs->min_vulkan_api = 0;
    out_reqs->extension_count = 0;
    out_reqs->extensions = nullptr;
    return 1;
}

int32_t QueryDeviceExtensions(VkInstance /*instance*/, VkPhysicalDevice physical,
                              RcUpscalerRequirements* out_reqs) {
    if (!out_reqs || out_reqs->struct_size < sizeof(RcUpscalerRequirements)) {
        return 0;
    }
    g_state.dev_exts.clear();
    g_state.has_compute_deriv = false;

    uint32_t count = 0;
    if (vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, nullptr) == VK_SUCCESS &&
        count > 0) {
        std::vector<VkExtensionProperties> props(count);
        if (vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, props.data()) ==
            VK_SUCCESS) {
            for (const auto& p : props) {
                if (std::strcmp(p.extensionName,
                                VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME) == 0) {
                    g_state.dev_exts.push_back(VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME);
                    g_state.has_compute_deriv = true;
                    break;
                }
            }
        }
    }

    out_reqs->min_vulkan_api = 0;
    out_reqs->extension_count = static_cast<uint32_t>(g_state.dev_exts.size());
    out_reqs->extensions = g_state.dev_exts.empty() ? nullptr : g_state.dev_exts.data();
    return 1;
}

int32_t Init(VkInstance instance, VkPhysicalDevice physical, VkDevice device,
             PFN_vkGetInstanceProcAddr /*get_inst*/, PFN_vkGetDeviceProcAddr /*get_dev*/,
             uint32_t /*queue_family*/) {
    g_state.log_verbose = EnvFlag("RC_FSR4_LOG", false);
    if (!ResolveAssetDir(g_state.asset_dir)) {
        const char* env_dir = std::getenv("RC_FSR4_DIR");
        Log(RC_UPSCALER_LOG_WARNING,
            "FSR 4.1.2 assets not found (RC_FSR4_DIR='%s'). Place extracted fsr4_shaders/ there.",
            env_dir ? env_dir : "fsr4_shaders");
        return 0;
    }

    if (!usvkQueryDeviceCapabilities(physical, &g_state.caps)) {
        Log(RC_UPSCALER_LOG_ERROR, "usvkQueryDeviceCapabilities failed");
        return 0;
    }

    bool patch_forced = false;
    const bool allow_legacy = LegacyPatchAllowedByEnv(patch_forced);
    const bool has_subgroup_quad = QuerySubgroupQuadSupport(physical);

    const UsVkFsr4Variant requested = ParseVariant(std::getenv("RC_FSR4_VARIANT"));
    UsVkFsr4Variant chosen = SelectVariant(g_state.caps, requested, allow_legacy, has_subgroup_quad);
    bool use_legacy_patch = false;
    if (chosen == USVK_FSR4_VARIANT_AUTO || !IsVariantSupported(g_state.caps, chosen)) {
        // If RDNA3/Lite requires compute derivatives that aren't enabled, try Navi2 first.
        if (requested == USVK_FSR4_VARIANT_AUTO && g_state.caps.supportsFsr4Navi2) {
            chosen = USVK_FSR4_VARIANT_412_NAVI2;
        } else if (allow_legacy && chosen != USVK_FSR4_VARIANT_AUTO &&
                   CanRunLegacyPatchedVariant(g_state.caps, chosen, has_subgroup_quad)) {
            use_legacy_patch = true;
        } else {
            Log(RC_UPSCALER_LOG_WARNING,
                "FSR 4.1.2 variant '%s' is not supported on this GPU (dot4=%d fp16=%d int8=%d "
                "deriv=%d quad=%d fp8cm=%d)",
                usvkFsr4GetVariantDisplayName(chosen), g_state.caps.supportsDot4 ? 1 : 0,
                g_state.caps.supportsFp16 ? 1 : 0, g_state.caps.supportsInt8 ? 1 : 0,
                g_state.caps.supportsComputeDerivatives ? 1 : 0, has_subgroup_quad ? 1 : 0,
                g_state.caps.supportsFloat8CooperativeMatrix ? 1 : 0);
            return 0;
        }
    }

    const bool patch_int8_variant = (chosen == USVK_FSR4_VARIANT_412_RDNA3 ||
                                     chosen == USVK_FSR4_VARIANT_412_LITE ||
                                     chosen == USVK_FSR4_VARIANT_412_NAVI2);
    g_state.legacy_patch_forced = patch_forced && patch_int8_variant;
    g_state.legacy_patch_fp32 = patch_int8_variant &&
                                (g_state.legacy_patch_forced || !g_state.caps.supportsFp16);
    g_state.legacy_strip_deriv = patch_int8_variant &&
                                 (g_state.legacy_patch_forced ||
                                  (use_legacy_patch && !g_state.caps.supportsComputeDerivatives));

    usvkAssetLoaderInitDirectory(&g_state.loader, g_state.asset_dir.c_str());
    g_state.instance = instance;
    g_state.physical = physical;
    g_state.device = device;
    g_state.variant = chosen;
    g_state.initialized = true;
    g_state.dispatch_count = 0;
    g_state.last_frame_id = 0;

    Log(RC_UPSCALER_LOG_INFO,
        "FSR 4.1.2 initialized: variant=%s (%s), assets=%s, gpu='%s' "
        "(dot4=%d fp16=%d int8=%d deriv=%d quad=%d, patch_fp32=%d strip_deriv=%d forced=%d)",
        usvkFsr4GetVariantDisplayName(chosen), usvkFsr4GetVariantDirName(chosen),
        g_state.asset_dir.c_str(), usvkGetGpuSummary(&g_state.caps),
        g_state.caps.supportsDot4 ? 1 : 0, g_state.caps.supportsFp16 ? 1 : 0,
        g_state.caps.supportsInt8 ? 1 : 0, g_state.caps.supportsComputeDerivatives ? 1 : 0,
        has_subgroup_quad ? 1 : 0, g_state.legacy_patch_fp32 ? 1 : 0,
        g_state.legacy_strip_deriv ? 1 : 0, g_state.legacy_patch_forced ? 1 : 0);
    return 1;
}

void DestroyContext() {
    if (g_state.ctx) {
        usvkFsr4Destroy(g_state.ctx);
        g_state.ctx = nullptr;
    }
    if (g_state.has_shaders) {
        usvkFsr4FreeShaderSet(&g_state.shaders, &g_state.loader);
        g_state.has_shaders = false;
    }
    g_state.patched_spirv.clear();
    g_state.render_w = 0;
    g_state.render_h = 0;
    g_state.output_w = 0;
    g_state.output_h = 0;
    g_state.last_frame_id = 0;
}

int32_t CreateContext(VkCommandBuffer /*cmd*/, const RcUpscalerCreateDesc* desc) {
    if (!g_state.initialized || !desc || desc->struct_size < sizeof(RcUpscalerCreateDesc)) {
        return 0;
    }
    DestroyContext();

    const uint32_t max_rw = std::max(desc->max_render_width, desc->render_width);
    const uint32_t max_rh = std::max(desc->max_render_height, desc->render_height);
    const uint32_t max_ow = std::max(desc->max_upscale_width, desc->upscale_width);
    const uint32_t max_oh = std::max(desc->max_upscale_height, desc->upscale_height);

    const UsVkQualityPreset preset = usvkFsr4SelectModelPreset(desc->render_width, desc->upscale_width);
    UsVkResult load_res = usvkFsr4LoadShaderSet(g_state.variant, preset, max_ow, max_oh,
                                                &g_state.loader, &g_state.shaders);
    if (load_res != USVK_OK) {
        Log(RC_UPSCALER_LOG_ERROR,
            "FSR 4.1.2 failed to load shaders for %s/%s tier=%s from '%s' (res=%d)",
            usvkFsr4GetVariantDirName(g_state.variant), usvkFsr4GetModelPresetName(preset),
            usvkFsr4SelectAssetTier(max_ow, max_oh), g_state.asset_dir.c_str(),
            static_cast<int>(load_res));
        return 0;
    }
    g_state.has_shaders = true;

    if (g_state.legacy_patch_fp32 || g_state.legacy_strip_deriv) {
        uint32_t patched_fp16_count = 0;
        uint32_t stripped_deriv_count = 0;
        uint32_t total_consts = 0;
        uint32_t total_fconverts = 0;
        g_state.patched_spirv.clear();
        g_state.patched_spirv.reserve(g_state.shaders.passCount);
        for (uint32_t i = 0; i < g_state.shaders.passCount; ++i) {
            auto& pass = g_state.shaders.passes[i];
            std::vector<uint32_t> rewritten;
            rc::fsr4_patch::PatchStats stats{};
            std::string patch_err;
            if (!rc::fsr4_patch::PatchFsr4Spirv(pass.spirv, pass.sizeBytes,
                                                g_state.legacy_patch_fp32,
                                                g_state.legacy_strip_deriv, rewritten, &stats,
                                                &patch_err)) {
                Log(RC_UPSCALER_LOG_ERROR,
                    "FSR 4.1.2 legacy SPIR-V patch refused at pass %u: %s", i,
                    patch_err.c_str());
                DestroyContext();
                return 0;
            }
            if (rc::fsr4_patch::IsModified(stats)) {
                g_state.patched_spirv.push_back(std::move(rewritten));
                const auto& buf = g_state.patched_spirv.back();
                pass.spirv = buf.data();
                pass.sizeBytes = buf.size() * sizeof(uint32_t);
                if (stats.stripped_fp16) ++patched_fp16_count;
                if (stats.stripped_deriv) ++stripped_deriv_count;
                total_consts += stats.constants_promoted;
                total_fconverts += stats.fconverts_elided;
            }
        }
        Log(RC_UPSCALER_LOG_INFO,
            "FSR 4.1.2 legacy SPIR-V patcher applied: fp16->fp32=%u pass(es), "
            "strip_deriv=%u pass(es), consts=%u, fconverts_elided=%u%s",
            patched_fp16_count, stripped_deriv_count, total_consts, total_fconverts,
            g_state.legacy_patch_forced ? " [FORCED]" : "");
    }

    uint32_t bad_pass = 0;
    const UsVkResult val_res = usvkFsr4ValidateShaderSet(&g_state.shaders, &bad_pass);
    if (val_res != USVK_OK) {
        Log(RC_UPSCALER_LOG_ERROR,
            "FSR 4.1.2 shader layout validation failed at pass %u (res=%d)", bad_pass,
            static_cast<int>(val_res));
        DestroyContext();
        return 0;
    }

    const char* rcas_env = std::getenv("RC_FSR4_RCAS");
    const bool enable_sharpening = !(rcas_env && std::strcmp(rcas_env, "host") == 0);

    UsVkFsr4CreateInfo ci{};
    ci.instance = g_state.instance;
    ci.physicalDevice = g_state.physical;
    ci.device = g_state.device;
    ci.variant = g_state.variant;
    ci.quality = preset;
    ci.maxRenderSize = {max_rw, max_rh};
    ci.maxOutputSize = {max_ow, max_oh};
    ci.hdrInput = (desc->flags & RC_UPSCALER_CREATE_HDR) != 0;
    ci.depthInverted = (desc->flags & RC_UPSCALER_CREATE_DEPTH_INVERTED) != 0;
    ci.depthInfinite = true;
    ci.autoExposure = true;
    ci.enableSharpening = enable_sharpening;
    ci.shaders = &g_state.shaders;
    ci.assetLoader = &g_state.loader;

    const UsVkResult create_res = usvkFsr4Create(&ci, &g_state.ctx);
    if (create_res != USVK_OK || !g_state.ctx) {
        Log(RC_UPSCALER_LOG_ERROR, "usvkFsr4Create failed (res=%d)", static_cast<int>(create_res));
        DestroyContext();
        return 0;
    }

    g_state.render_w = desc->render_width;
    g_state.render_h = desc->render_height;
    g_state.output_w = desc->upscale_width;
    g_state.output_h = desc->upscale_height;
    Log(RC_UPSCALER_LOG_INFO,
        "FSR 4.1.2 context %ux%u -> %ux%u (max %ux%u -> %ux%u, variant=%s, preset=%s, rcas=%d)",
        desc->render_width, desc->render_height, desc->upscale_width, desc->upscale_height, max_rw,
        max_rh, max_ow, max_oh, usvkFsr4GetVariantDirName(g_state.variant),
        usvkFsr4GetModelPresetName(preset), enable_sharpening ? 1 : 0);
    return 1;
}

int32_t Dispatch(const RcUpscalerFrame* frame) {
    if (!g_state.ctx || !frame || frame->struct_size < sizeof(RcUpscalerFrame)) {
        return 0;
    }

    if (frame->completed_frame_id > 0) {
        usvkFsr4RetireFrame(g_state.ctx, frame->completed_frame_id);
    }

    // Guarantee strictly increasing frame IDs even if two dispatches share a scheduler tick.
    uint64_t fid = frame->frame_id;
    if (fid <= g_state.last_frame_id) {
        fid = g_state.last_frame_id + 1;
    }
    g_state.last_frame_id = fid;

    UsVkFsr4DispatchDesc d{};
    d.commandBuffer = frame->cmd;
    d.color = WrapImage(frame->color, USVK_IMAGE_LAYOUT_SHADER_READ);
    d.depth = WrapImage(frame->depth, USVK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY);
    d.motionVectors = WrapImage(frame->motion_vectors, USVK_IMAGE_LAYOUT_SHADER_READ);
    if (frame->reactive.image != VK_NULL_HANDLE) {
        d.reactiveMask = WrapImage(frame->reactive, USVK_IMAGE_LAYOUT_SHADER_READ);
    }
    d.output = WrapImage(frame->output, USVK_IMAGE_LAYOUT_GENERAL);
    d.renderSize = {frame->render_width, frame->render_height};
    d.outputSize = {frame->upscale_width, frame->upscale_height};
    d.jitterOffset = {frame->jitter_x, frame->jitter_y};
    d.motionVectorScale = {frame->mv_scale_x, frame->mv_scale_y};
    d.cameraNear = frame->camera_near;
    d.cameraFar = frame->camera_far;
    d.cameraFovVerticalRadians = frame->fov_y_rad;
    d.viewSpaceToMeters = 1.0f;
    d.frameTimeMilliseconds = frame->frame_delta_ms;
    d.preExposure = frame->pre_exposure > 0.0f ? frame->pre_exposure : 1.0f;
    d.sharpness = std::clamp(frame->sharpness, 0.0f, 1.0f);
    d.reset = (frame->flags & RC_UPSCALER_FRAME_RESET) != 0;
    d.frameIndex = fid;

    const UsVkResult res = usvkFsr4Dispatch(g_state.ctx, &d);
    if (res != USVK_OK) {
        Log(RC_UPSCALER_LOG_ERROR,
            "usvkFsr4Dispatch failed (res=%d, frame=%llu, completed=%llu)",
            static_cast<int>(res), static_cast<unsigned long long>(fid),
            static_cast<unsigned long long>(frame->completed_frame_id));
        return 0;
    }

    if (g_state.log_verbose && (g_state.dispatch_count % 60 == 0)) {
        Log(RC_UPSCALER_LOG_INFO,
            "FSR 4.1.2 frame=%llu (%ux%u -> %ux%u) j=(%.3f,%.3f) reset=%d dt=%.2fms done=%llu",
            static_cast<unsigned long long>(g_state.dispatch_count), frame->render_width,
            frame->render_height, frame->upscale_width, frame->upscale_height, frame->jitter_x,
            frame->jitter_y, d.reset ? 1 : 0, frame->frame_delta_ms,
            static_cast<unsigned long long>(frame->completed_frame_id));
    }
    ++g_state.dispatch_count;
    return 1;
}

void Shutdown() {
    DestroyContext();
    g_state.initialized = false;
    g_state.device = VK_NULL_HANDLE;
    g_state.physical = VK_NULL_HANDLE;
    g_state.instance = VK_NULL_HANDLE;
}

} // namespace

extern "C" RC_UPSCALER_EXPORT int32_t RC_UpscalerGetApi(uint32_t host_abi,
                                                        RcUpscalerApi* out_api) {
    if (host_abi != RC_UPSCALER_PLUGIN_ABI_VERSION || !out_api ||
        out_api->struct_size < sizeof(RcUpscalerApi)) {
        return 0;
    }
    out_api->abi_version = RC_UPSCALER_PLUGIN_ABI_VERSION;
    out_api->set_logger = &SetLogger;
    out_api->get_caps = &GetCaps;
    out_api->query_instance_extensions = &QueryInstanceExtensions;
    out_api->query_device_extensions = &QueryDeviceExtensions;
    out_api->init = &Init;
    out_api->create_context = &CreateContext;
    out_api->dispatch = &Dispatch;
    out_api->destroy_context = &DestroyContext;
    out_api->shutdown = &Shutdown;
    out_api->fg_create_context = nullptr;
    out_api->fg_dispatch = nullptr;
    out_api->fg_destroy_context = nullptr;
    return 1;
}
