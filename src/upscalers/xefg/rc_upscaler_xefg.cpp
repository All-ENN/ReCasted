// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: MIT
//
// Optional Intel XeSS Frame Generation 1.3 plugin (FG-only, ABI v3) built on rc_upscaler_plugin.h
// and the minimal MIT-licensed subset of UniversalScalers-Vulkan.
// Zero model weights or vendor binaries are bundled: point RC_XEFG_DIR to xefg_models/.

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include <rc_upscaler_plugin.h>

#include "internal/usvk_xefg.h"
#include "usvk_capabilities.h"
#include "usvk_framegen.h"
#include "usvk_types.h"

namespace {

namespace fs = std::filesystem;

struct XefgState {
    RcUpscalerLogFn log{};
    VkPhysicalDevice physical{VK_NULL_HANDLE};
    VkDevice device{VK_NULL_HANDLE};
    UsVkGpuCapabilities caps{};
    UsVkAssetLoader loader{};
    UsVkXefgContext* ctx{};
    bool initialized{false};
    bool log_verbose{false};
    bool use_hudless{false};
    bool has_mv_scale_override{false};
    float mv_scale_override{1.0f};
    bool is_hdr{false};
    uint32_t display_w{0};
    uint32_t display_h{0};
    uint32_t render_w{0};
    uint32_t render_h{0};
    uint64_t frame_index{0};
    std::string asset_dir;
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

bool ResolveAssetDir(std::string& out_dir) {
    // usvkXefgCreate loads "xefg_models/<file>" relative to rootDir, so return the parent
    // directory whether RC_XEFG_DIR points to xefg_models/ or its parent.
    const char* env_dir = std::getenv("RC_XEFG_DIR");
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
        const fs::path sub = root / "xefg_models";
        if (fs::is_directory(sub, ec) && fs::is_regular_file(sub / "luminance.spv", ec)) {
            out_dir = root.string();
            return true;
        }
    }
    return false;
}

UsVkFrameGenImage WrapImage(const RcUpscalerImage& img, VkImageLayout layout,
                            VkImageUsageFlags usage) {
    UsVkFrameGenImage out{};
    out.image = img.image;
    out.format = img.format;
    out.width = img.width;
    out.height = img.height;
    out.layout = layout;
    out.usage = usage;
    out.existingView = img.view;
    return out;
}

void SetLogger(RcUpscalerLogFn log_fn) {
    g_state.log = log_fn;
}

int32_t GetCaps(RcUpscalerCaps* out_caps) {
    if (!out_caps || out_caps->struct_size < sizeof(RcUpscalerCaps)) {
        return 0;
    }
    out_caps->flags = RC_UPSCALER_CAP_SUPPORTS_FRAME_GEN | RC_UPSCALER_CAP_SUPPORTS_HDR;
    out_caps->name = "XeSS Frame Generation 1.3";
    out_caps->vendor = "Intel";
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

int32_t QueryDeviceExtensions(VkInstance /*instance*/, VkPhysicalDevice /*physical*/,
                              RcUpscalerRequirements* out_reqs) {
    if (!out_reqs || out_reqs->struct_size < sizeof(RcUpscalerRequirements)) {
        return 0;
    }
    out_reqs->min_vulkan_api = 0;
    out_reqs->extension_count = 0;
    out_reqs->extensions = nullptr;
    return 1;
}

int32_t Init(VkInstance /*instance*/, VkPhysicalDevice physical, VkDevice device,
             PFN_vkGetInstanceProcAddr /*get_inst*/, PFN_vkGetDeviceProcAddr /*get_dev*/,
             uint32_t /*queue_family*/) {
    g_state.log_verbose = EnvFlag("RC_XEFG_LOG", false);
    g_state.use_hudless = EnvFlag("RC_XEFG_HUDLESS", false);
    if (const char* mvs = std::getenv("RC_XEFG_MV_SCALE"); mvs && mvs[0] != '\0') {
        g_state.has_mv_scale_override = true;
        g_state.mv_scale_override = std::strtof(mvs, nullptr);
    } else {
        g_state.has_mv_scale_override = false;
    }

    if (!ResolveAssetDir(g_state.asset_dir)) {
        const char* env_dir = std::getenv("RC_XEFG_DIR");
        Log(RC_UPSCALER_LOG_WARNING,
            "XeFG 1.3 assets not found (RC_XEFG_DIR='%s'). Place converted xefg_models/ there.",
            env_dir ? env_dir : "xefg_models");
        return 0;
    }

    if (!usvkQueryDeviceCapabilities(physical, &g_state.caps)) {
        Log(RC_UPSCALER_LOG_ERROR, "usvkQueryDeviceCapabilities failed");
        return 0;
    }
    if (!g_state.caps.supportsXessFrameGen) {
        Log(RC_UPSCALER_LOG_WARNING,
            "XeFG 1.3 not supported on this GPU (int8=%d dot4=%d bda=%d mmodel=%d)",
            g_state.caps.supportsInt8 ? 1 : 0, g_state.caps.supportsDot4 ? 1 : 0,
            g_state.caps.supportsBufferDeviceAddress ? 1 : 0,
            g_state.caps.supportsVulkanMemoryModel ? 1 : 0);
        return 0;
    }

    usvkAssetLoaderInitDirectory(&g_state.loader, g_state.asset_dir.c_str());
    g_state.physical = physical;
    g_state.device = device;
    g_state.initialized = true;
    g_state.frame_index = 0;

    Log(RC_UPSCALER_LOG_INFO, "XeFG 1.3 initialized: assets=%s, gpu='%s' (hudless=%d)",
        g_state.asset_dir.c_str(), usvkGetGpuSummary(&g_state.caps), g_state.use_hudless ? 1 : 0);
    return 1;
}

int32_t CreateContext(VkCommandBuffer /*cmd*/, const RcUpscalerCreateDesc* /*desc*/) {
    Log(RC_UPSCALER_LOG_WARNING,
        "rc_upscaler_xefg is FG-only; set RC_FG_PLUGIN instead of RC_UPSCALER_PLUGIN");
    return 0;
}

int32_t Dispatch(const RcUpscalerFrame* /*frame*/) {
    return 0;
}

void DestroyContext() {}

void FgDestroyContext() {
    if (g_state.ctx) {
        usvkXefgDestroy(g_state.ctx);
        g_state.ctx = nullptr;
    }
    g_state.display_w = 0;
    g_state.display_h = 0;
    g_state.render_w = 0;
    g_state.render_h = 0;
    g_state.frame_index = 0;
}

int32_t FgCreateContext(VkCommandBuffer /*cmd*/, const RcUpscalerFgCreateDesc* desc) {
    if (!g_state.initialized || !desc || desc->struct_size < sizeof(RcUpscalerFgCreateDesc)) {
        return 0;
    }
    FgDestroyContext();

    UsVkFrameGenCreateInfo ci{};
    ci.physicalDevice = g_state.physical;
    ci.device = g_state.device;
    ci.maxRenderWidth = desc->render_width;
    ci.maxRenderHeight = desc->render_height;
    ci.displayWidth = desc->display_width;
    ci.displayHeight = desc->display_height;
    ci.colorFormat = desc->backbuffer_format;
    ci.flags = (desc->flags & RC_UPSCALER_CREATE_DEPTH_INVERTED)
                   ? USVK_FRAMEGEN_FLAG_DEPTH_INVERTED
                   : 0u;
    ci.backend = USVK_FRAMEGEN_BACKEND_XESS;
    ci.assetLoader = &g_state.loader;

    const UsVkResult res = usvkXefgCreate(&ci, &g_state.ctx);
    if (res != USVK_OK || !g_state.ctx) {
        Log(RC_UPSCALER_LOG_ERROR, "usvkXefgCreate failed (res=%d)", static_cast<int>(res));
        return 0;
    }

    g_state.display_w = desc->display_width;
    g_state.display_h = desc->display_height;
    g_state.render_w = desc->render_width;
    g_state.render_h = desc->render_height;
    g_state.is_hdr = (desc->flags & RC_UPSCALER_CREATE_HDR) != 0;
    g_state.frame_index = 0;

    Log(RC_UPSCALER_LOG_INFO, "XeFG 1.3 context %ux%u (depth/mv %ux%u, fmt=%u, vram=%.1f MB)",
        desc->display_width, desc->display_height, desc->render_width, desc->render_height,
        static_cast<unsigned>(desc->backbuffer_format),
        static_cast<double>(usvkXefgGetDeviceBytes(g_state.ctx)) / (1024.0 * 1024.0));
    return 1;
}

int32_t FgDispatch(const RcUpscalerFgFrame* frame) {
    if (!g_state.ctx || !frame || frame->struct_size < sizeof(RcUpscalerFgFrame)) {
        return 0;
    }

    const bool use_hudless = g_state.use_hudless && frame->hudless.image != VK_NULL_HANDLE;
    const RcUpscalerImage& color_src = use_hudless ? frame->hudless : frame->backbuffer;
    const auto transfer =
        g_state.is_hdr ? USVK_FRAMEGEN_TRANSFER_PQ : USVK_FRAMEGEN_TRANSFER_SRGB;
    const bool reset = (frame->flags & RC_UPSCALER_FRAME_RESET) != 0;
    const uint64_t idx = ++g_state.frame_index;

    UsVkFrameGenPrepareDesc prep{};
    prep.commandBuffer = frame->cmd;
    prep.frameIndex = idx;
    prep.renderWidth = g_state.render_w;
    prep.renderHeight = g_state.render_h;
    prep.jitterOffsetX = frame->jitter_x;
    prep.jitterOffsetY = frame->jitter_y;
    const float mv_sx = g_state.has_mv_scale_override ? g_state.mv_scale_override : frame->mv_scale_x;
    const float mv_sy = g_state.has_mv_scale_override ? g_state.mv_scale_override : frame->mv_scale_y;
    prep.motionVectorScaleX = mv_sx;
    prep.motionVectorScaleY = mv_sy;
    prep.frameTimeMilliseconds = frame->frame_delta_ms;
    prep.cameraNear = frame->camera_near;
    prep.cameraFar = frame->camera_far;
    prep.viewSpaceToMeters = 1.0f;
    prep.cameraVerticalFovRadians = frame->fov_y_rad;
    prep.transferFunction = transfer;
    prep.maxLuminance = g_state.is_hdr ? 1000.0f : 80.0f;
    prep.reset = reset;
    prep.color = WrapImage(color_src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_IMAGE_USAGE_SAMPLED_BIT);
    prep.depth = WrapImage(frame->depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
                           VK_IMAGE_USAGE_SAMPLED_BIT);
    prep.motionVectors = WrapImage(frame->motion_vectors, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                   VK_IMAGE_USAGE_SAMPLED_BIT);

    const UsVkResult pr = usvkXefgPrepare(g_state.ctx, &prep);
    if (pr != USVK_OK) {
        Log(RC_UPSCALER_LOG_ERROR, "usvkXefgPrepare failed (res=%d, frame=%llu)",
            static_cast<int>(pr), static_cast<unsigned long long>(idx));
        return 0;
    }

    const uint32_t mfc = std::max(frame->multi_frame_count, 1u);
    const uint32_t mfi = std::clamp(frame->multi_frame_index, 1u, mfc);
    const float phase = static_cast<float>(mfi) / static_cast<float>(mfc + 1u);

    UsVkFrameGenDispatchDesc disp{};
    disp.commandBuffer = frame->cmd;
    disp.frameIndex = idx;
    disp.displayWidth = g_state.display_w;
    disp.displayHeight = g_state.display_h;
    disp.interpolationWidth = frame->output.width;
    disp.interpolationHeight = frame->output.height;
    disp.frameTimeMilliseconds = frame->frame_delta_ms;
    disp.cameraNear = frame->camera_near;
    disp.cameraFar = frame->camera_far;
    disp.viewSpaceToMeters = 1.0f;
    disp.cameraVerticalFovRadians = frame->fov_y_rad;
    disp.transferFunction = transfer;
    disp.maxLuminance = g_state.is_hdr ? 1000.0f : 80.0f;
    disp.reset = reset;
    disp.color = prep.color;
    disp.output = WrapImage(frame->output, VK_IMAGE_LAYOUT_GENERAL,
                            VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    disp.interpolationPhase = phase;

    const UsVkResult dr = usvkXefgDispatch(g_state.ctx, &disp);
    if (dr != USVK_OK) {
        Log(RC_UPSCALER_LOG_ERROR, "usvkXefgDispatch failed (res=%d, frame=%llu)",
            static_cast<int>(dr), static_cast<unsigned long long>(idx));
        return 0;
    }

    if (g_state.log_verbose && (reset || ((idx - 1u) % 60u == 0u))) {
        Log(RC_UPSCALER_LOG_INFO,
            "XeFG 1.3 frame=%llu (%ux%u, render %ux%u, mv=%ux%u, depth=%ux%u) mvS=(%.2f,%.2f) "
            "j=(%.3f,%.3f) phase=%.2f reset=%d dt=%.2fms",
            static_cast<unsigned long long>(idx - 1u), g_state.display_w, g_state.display_h,
            g_state.render_w, g_state.render_h, frame->motion_vectors.width,
            frame->motion_vectors.height, frame->depth.width, frame->depth.height, mv_sx, mv_sy,
            frame->jitter_x, frame->jitter_y, phase, reset ? 1 : 0, frame->frame_delta_ms);
    }
    return 1;
}

void Shutdown() {
    FgDestroyContext();
    g_state.initialized = false;
    g_state.device = VK_NULL_HANDLE;
    g_state.physical = VK_NULL_HANDLE;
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
    out_api->fg_create_context = &FgCreateContext;
    out_api->fg_dispatch = &FgDispatch;
    out_api->fg_destroy_context = &FgDestroyContext;
    return 1;
}
