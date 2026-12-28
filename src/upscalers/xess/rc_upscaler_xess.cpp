// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: MIT
//
// Optional Intel XeSS 2.0.2 (DP4a U-Net) Super Resolution plugin built on
// rc_upscaler_plugin.h (ABI v3) and the minimal MIT-licensed subset of
// UniversalScalers-Vulkan. Zero model weights or vendor binaries are bundled:
// point RC_XESS_DIR to xess/ (or its parent) containing xess-quality-1.xessvk.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <rc_upscaler_plugin.h>

#include "internal/usvk_xess_recovered.h"
#include "usvk_capabilities.h"

namespace {

namespace fs = std::filesystem;

constexpr uint32_t kFrameSlots = 8u;
constexpr const char* kModelFilename = "xess-quality-1.xessvk";

struct XessState {
    RcUpscalerLogFn log{};
    VkInstance instance{VK_NULL_HANDLE};
    VkPhysicalDevice physical{VK_NULL_HANDLE};
    VkDevice device{VK_NULL_HANDLE};
    UsVkGpuCapabilities caps{};
    std::string model_path;
    std::vector<uint8_t> model_blob;
    FfxVkXeSSRecoveredContext* ctx{};
    bool initialized{false};
    bool has_model{false};
    bool has_dispatched{false};
    bool has_prev_jitter{false};
    bool log_verbose{false};
    bool warned_jitter_clamp{false};
    bool warned_slot_busy{false};
    bool has_mv_scale_override{false};
    float mv_scale_override{1.0f};
    bool has_invert_depth_override{false};
    bool invert_depth_override{false};
    bool invert_depth{false};
    float prev_jitter_x{0.0f};
    float prev_jitter_y{0.0f};
    uint32_t render_w{0};
    uint32_t render_h{0};
    uint32_t output_w{0};
    uint32_t output_h{0};
    uint32_t next_slot{0};
    std::array<uint64_t, kFrameSlots> slot_frame_id{};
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

bool EnvFloat(const char* name, float& out_value) {
    const char* v = std::getenv(name);
    if (!v || v[0] == '\0') {
        return false;
    }
    char* end = nullptr;
    const float parsed = std::strtof(v, &end);
    if (end == v || !std::isfinite(parsed)) {
        return false;
    }
    out_value = parsed;
    return true;
}

bool ResolveModelPath(std::string& out_path) {
    const char* env_dir = std::getenv("RC_XESS_DIR");
    std::vector<fs::path> candidates;
    if (env_dir && env_dir[0] != '\0') {
        const fs::path p(env_dir);
        candidates.push_back(p / kModelFilename);
        candidates.push_back(p / "xess" / kModelFilename);
        candidates.push_back(p.parent_path() / "xess" / kModelFilename);
    } else {
        candidates.push_back(fs::path("xess") / kModelFilename);
        candidates.push_back(fs::path(kModelFilename));
    }
    std::error_code ec;
    for (const auto& candidate : candidates) {
        if (!candidate.empty() && fs::is_regular_file(candidate, ec)) {
            out_path = candidate.string();
            return true;
        }
    }
    return false;
}

bool LoadModelBlob(const std::string& path, std::vector<uint8_t>& out_blob) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        return false;
    }
    const std::streamsize size = file.tellg();
    if (size <= 0 || size > 64 * 1024 * 1024) {
        return false;
    }
    out_blob.resize(static_cast<size_t>(size));
    file.seekg(0, std::ios::beg);
    return static_cast<bool>(file.read(reinterpret_cast<char*>(out_blob.data()), size));
}

float ClampJitter(float value) {
    if (!std::isfinite(value)) {
        return 0.0f;
    }
    if (value < -0.5f || value > 0.5f) {
        if (!g_state.warned_jitter_clamp) {
            g_state.warned_jitter_clamp = true;
            Log(RC_UPSCALER_LOG_WARNING,
                "XeSS jitter %.5f exceeded [-0.5, 0.5]; clamping to supported range", value);
        }
        return std::clamp(value, -0.5f, 0.5f);
    }
    return value;
}

uint32_t PickSlot(uint64_t completed_frame_id) {
    const uint32_t count = std::min(ffxVkXeSSRecoveredFrameSlotCount(g_state.ctx), kFrameSlots);
    if (count == 0) {
        return 0;
    }
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t idx = (g_state.next_slot + i) % count;
        if (completed_frame_id == 0 || g_state.slot_frame_id[idx] <= completed_frame_id) {
            g_state.next_slot = (idx + 1u) % count;
            return idx;
        }
    }
    // All slots still report in-flight; fall back to the oldest recorded slot.
    uint32_t oldest = g_state.next_slot % count;
    for (uint32_t i = 0; i < count; ++i) {
        if (g_state.slot_frame_id[i] < g_state.slot_frame_id[oldest]) {
            oldest = i;
        }
    }
    if (!g_state.warned_slot_busy) {
        g_state.warned_slot_busy = true;
        Log(RC_UPSCALER_LOG_WARNING,
            "All %u XeSS frame slots appear in flight (completed=%llu, oldest=%llu); reusing slot %u",
            count, static_cast<unsigned long long>(completed_frame_id),
            static_cast<unsigned long long>(g_state.slot_frame_id[oldest]), oldest);
    }
    g_state.next_slot = (oldest + 1u) % count;
    return oldest;
}

void DestroyContext() {
    if (g_state.ctx) {
        ffxVkXeSSRecoveredDestroy(g_state.ctx);
        g_state.ctx = nullptr;
    }
    g_state.has_dispatched = false;
    g_state.has_prev_jitter = false;
    g_state.render_w = 0;
    g_state.render_h = 0;
    g_state.output_w = 0;
    g_state.output_h = 0;
    g_state.next_slot = 0;
    g_state.slot_frame_id.fill(0);
    g_state.dispatch_count = 0;
    g_state.last_frame_id = 0;
}

void SetLogger(RcUpscalerLogFn log_fn) {
    g_state.log = log_fn;
}

int32_t GetCaps(RcUpscalerCaps* out_caps) {
    if (!out_caps || out_caps->struct_size < sizeof(RcUpscalerCaps)) {
        return 0;
    }
    out_caps->flags = RC_UPSCALER_CAP_SUPPORTS_HDR | RC_UPSCALER_CAP_NEEDS_RGBA16F_IO;
    out_caps->name = "XeSS 2.0.2 Super Resolution";
    out_caps->vendor = "Intel";
    return 1;
}

int32_t Init(VkInstance instance, VkPhysicalDevice physical_device, VkDevice device,
             PFN_vkGetInstanceProcAddr /*get_instance_proc*/,
             PFN_vkGetDeviceProcAddr /*get_device_proc*/, uint32_t /*graphics_queue_family*/) {
    if (!instance || !physical_device || !device) {
        return 0;
    }
    g_state.instance = instance;
    g_state.physical = physical_device;
    g_state.device = device;
    g_state.log_verbose = EnvFlag("RC_XESS_LOG", false);
    g_state.has_mv_scale_override = EnvFloat("RC_XESS_MV_SCALE", g_state.mv_scale_override);
    if (const char* inv = std::getenv("RC_XESS_INVERT_DEPTH"); inv && inv[0] != '\0') {
        g_state.has_invert_depth_override = true;
        g_state.invert_depth_override = EnvFlag("RC_XESS_INVERT_DEPTH", true);
    }

    if (!usvkQueryDeviceCapabilities(physical_device, &g_state.caps) ||
        !g_state.caps.supportsXessDp4a) {
        Log(RC_UPSCALER_LOG_WARNING,
            "XeSS 2.0.2 disabled: GPU lacks required DP4a features "
            "(int8=%d dot4=%d vmm=%d write_no_fmt=%d fp16=%d)",
            g_state.caps.supportsInt8 ? 1 : 0, g_state.caps.supportsDot4 ? 1 : 0,
            g_state.caps.supportsVulkanMemoryModel ? 1 : 0,
            g_state.caps.supportsStorageImageWriteWithoutFormat ? 1 : 0,
            g_state.caps.supportsFp16 ? 1 : 0);
        return 0;
    }

    if (!ResolveModelPath(g_state.model_path)) {
        Log(RC_UPSCALER_LOG_WARNING,
            "XeSS 2.0.2 disabled: %s not found (set RC_XESS_DIR to xess/ or its parent)",
            kModelFilename);
        return 0;
    }

    if (!LoadModelBlob(g_state.model_path, g_state.model_blob)) {
        Log(RC_UPSCALER_LOG_WARNING, "XeSS 2.0.2 disabled: failed to read %s",
            g_state.model_path.c_str());
        return 0;
    }

    FfxVkXeSSRecoveredModel model{};
    char diag[256]{};
    if (ffxVkXeSSRecoveredModelFromBlob(g_state.model_blob.data(), g_state.model_blob.size(),
                                        &model, diag, sizeof(diag)) != VK_SUCCESS) {
        Log(RC_UPSCALER_LOG_WARNING, "XeSS 2.0.2 disabled: invalid model %s (%s)",
            g_state.model_path.c_str(), diag[0] ? diag : "unknown");
        g_state.model_blob.clear();
        return 0;
    }

    g_state.has_model = true;
    g_state.initialized = true;
    Log(RC_UPSCALER_LOG_INFO,
        "XeSS 2.0.2 initialized (model=%s, bytes=%zu, wide_dot=%d, mv_override=%d, inv_override=%d)",
        g_state.model_path.c_str(), g_state.model_blob.size(),
        g_state.caps.needsWideDotProducts ? 1 : 0, g_state.has_mv_scale_override ? 1 : 0,
        g_state.has_invert_depth_override ? 1 : 0);
    return 1;
}

int32_t CreateContext(VkCommandBuffer /*cmd*/, const RcUpscalerCreateDesc* desc) {
    if (!g_state.initialized || !g_state.has_model || !desc ||
        desc->struct_size < sizeof(RcUpscalerCreateDesc)) {
        return 0;
    }
    DestroyContext();

    const uint32_t in_w = desc->render_width ? desc->render_width : desc->max_render_width;
    const uint32_t in_h = desc->render_height ? desc->render_height : desc->max_render_height;
    const uint32_t out_w = desc->upscale_width ? desc->upscale_width : desc->max_upscale_width;
    const uint32_t out_h = desc->upscale_height ? desc->upscale_height : desc->max_upscale_height;
    const FfxVkXeSSReplayExtent extent{in_w, in_h, out_w, out_h};
    if (!ffxVkXeSSReplayExtentSupported(&extent)) {
        Log(RC_UPSCALER_LOG_WARNING, "XeSS 2.0.2 unsupported extent %ux%u -> %ux%u",
            in_w, in_h, out_w, out_h);
        return 0;
    }

    FfxVkXeSSRecoveredModel model{};
    char diag[256]{};
    if (ffxVkXeSSRecoveredModelFromBlob(g_state.model_blob.data(), g_state.model_blob.size(),
                                        &model, diag, sizeof(diag)) != VK_SUCCESS) {
        Log(RC_UPSCALER_LOG_ERROR, "XeSS 2.0.2 model decode failed: %s",
            diag[0] ? diag : "unknown");
        return 0;
    }

    FfxVkXeSSRecoveredCreateInfo rci{};
    rci.structSize = sizeof(rci);
    rci.abiVersion = FFX_VK_XESS_RECOVERED_ABI_VERSION;
    rci.physicalDevice = g_state.physical;
    rci.device = g_state.device;
    rci.extent = extent;
    rci.frameSlots = kFrameSlots;
    rci.model = &model;

    const VkResult res = ffxVkXeSSRecoveredCreate(&rci, &g_state.ctx, diag, sizeof(diag));
    if (res != VK_SUCCESS || !g_state.ctx) {
        Log(RC_UPSCALER_LOG_ERROR, "XeSS 2.0.2 create failed (vk=%d): %s",
            static_cast<int>(res), diag[0] ? diag : "unknown");
        g_state.ctx = nullptr;
        return 0;
    }

    g_state.render_w = in_w;
    g_state.render_h = in_h;
    g_state.output_w = out_w;
    g_state.output_h = out_h;
    g_state.invert_depth = g_state.has_invert_depth_override
                               ? g_state.invert_depth_override
                               : ((desc->flags & RC_UPSCALER_CREATE_DEPTH_INVERTED) != 0u);
    g_state.has_dispatched = false;
    g_state.has_prev_jitter = false;
    g_state.slot_frame_id.fill(0);
    g_state.next_slot = 0;

    Log(RC_UPSCALER_LOG_INFO,
        "XeSS 2.0.2 context created (%ux%u -> %ux%u, slots=%u, invert_depth=%d)",
        in_w, in_h, out_w, out_h, kFrameSlots, g_state.invert_depth ? 1 : 0);
    return 1;
}

int32_t Dispatch(const RcUpscalerFrame* frame) {
    if (!g_state.ctx || !frame || frame->struct_size < sizeof(RcUpscalerFrame) || !frame->cmd) {
        return 0;
    }
    if (!frame->color.image || !frame->color.view || !frame->depth.image || !frame->depth.view ||
        !frame->motion_vectors.image || !frame->motion_vectors.view || !frame->output.image ||
        !frame->output.view) {
        return 0;
    }

    const uint32_t bind_w = frame->render_width;
    const uint32_t bind_h = frame->render_height;
    const uint32_t out_w = frame->upscale_width;
    const uint32_t out_h = frame->upscale_height;
    if (out_w != g_state.output_w || out_h != g_state.output_h) {
        Log(RC_UPSCALER_LOG_WARNING,
            "XeSS 2.0.2 output extent mismatch (%ux%u vs context %ux%u)",
            out_w, out_h, g_state.output_w, g_state.output_h);
        return 0;
    }

    char diag[256]{};
    if (bind_w != g_state.render_w || bind_h != g_state.render_h) {
        const VkResult res =
            ffxVkXeSSRecoveredSetInputExtent(g_state.ctx, VkExtent2D{bind_w, bind_h}, diag, sizeof(diag));
        if (res != VK_SUCCESS) {
            Log(RC_UPSCALER_LOG_ERROR, "XeSS 2.0.2 SetInputExtent(%ux%u) failed (vk=%d): %s",
                bind_w, bind_h, static_cast<int>(res), diag[0] ? diag : "unknown");
            return 0;
        }
        if (g_state.log_verbose) {
            Log(RC_UPSCALER_LOG_INFO, "XeSS 2.0.2 dynamic input extent: %ux%u -> %ux%u",
                g_state.render_w, g_state.render_h, bind_w, bind_h);
        }
        g_state.render_w = bind_w;
        g_state.render_h = bind_h;
    }

    const bool reset = !g_state.has_dispatched || (frame->flags & RC_UPSCALER_FRAME_RESET) != 0u;
    if (reset) {
        ffxVkXeSSRecoveredDiscardHistory(g_state.ctx);
        g_state.has_prev_jitter = false;
    }

    const uint32_t slot = PickSlot(frame->completed_frame_id);

    FfxVkXeSSRecoveredImages imgs{};
    imgs.structSize = sizeof(imgs);
    imgs.color = FfxVkXeSSRecoveredImage{
        frame->color.image,
        frame->color.view,
        VkExtent2D{bind_w, bind_h},
        frame->color.format != VK_FORMAT_UNDEFINED ? frame->color.format
                                                   : VK_FORMAT_R16G16B16A16_SFLOAT,
    };
    imgs.motion = FfxVkXeSSRecoveredImage{
        frame->motion_vectors.image,
        frame->motion_vectors.view,
        VkExtent2D{bind_w, bind_h},
        frame->motion_vectors.format != VK_FORMAT_UNDEFINED ? frame->motion_vectors.format
                                                            : VK_FORMAT_R16G16_SFLOAT,
    };
    imgs.depth = FfxVkXeSSRecoveredImage{
        frame->depth.image,
        frame->depth.view,
        VkExtent2D{bind_w, bind_h},
        frame->depth.format != VK_FORMAT_UNDEFINED ? frame->depth.format : VK_FORMAT_R32_SFLOAT,
    };
    imgs.output = FfxVkXeSSRecoveredImage{
        frame->output.image,
        frame->output.view,
        VkExtent2D{out_w, out_h},
        frame->output.format != VK_FORMAT_UNDEFINED ? frame->output.format
                                                    : VK_FORMAT_R16G16B16A16_SFLOAT,
    };

    const float pre_exp =
        (std::isfinite(frame->pre_exposure) && frame->pre_exposure > 0.0f) ? frame->pre_exposure
                                                                            : 1.0f;
    const float mv_x = g_state.has_mv_scale_override ? g_state.mv_scale_override : frame->mv_scale_x;
    const float mv_y = g_state.has_mv_scale_override ? g_state.mv_scale_override : frame->mv_scale_y;

    FfxVkXeSSRecoveredConversion conv{};
    conv.structSize = sizeof(conv);
    conv.colorScale = 1.0f / pre_exp;
    conv.outputScale = pre_exp;
    conv.motionScaleX = mv_x;
    conv.motionScaleY = mv_y;
    conv.invertDepth = g_state.invert_depth ? 1u : 0u;
    conv.colorLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    conv.motionLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    conv.depthLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;

    VkResult res = ffxVkXeSSRecoveredBindConverted(g_state.ctx, slot, &imgs, &conv, diag, sizeof(diag));
    if (res != VK_SUCCESS) {
        Log(RC_UPSCALER_LOG_ERROR, "XeSS 2.0.2 BindConverted failed (slot=%u, vk=%d): %s",
            slot, static_cast<int>(res), diag[0] ? diag : "unknown");
        return 0;
    }

    const float jx = ClampJitter(frame->jitter_x);
    const float jy = ClampJitter(frame->jitter_y);
    FfxVkXeSSReplayFrame replay{};
    replay.jitterX = jx;
    replay.jitterY = jy;
    replay.previousJitterX = g_state.has_prev_jitter ? g_state.prev_jitter_x : jx;
    replay.previousJitterY = g_state.has_prev_jitter ? g_state.prev_jitter_y : jy;
    replay.reset = reset ? 1u : 0u;

    res = ffxVkXeSSRecoveredRecord(g_state.ctx, frame->cmd, &replay, slot, diag, sizeof(diag));
    if (res != VK_SUCCESS) {
        Log(RC_UPSCALER_LOG_ERROR, "XeSS 2.0.2 Record failed (slot=%u, vk=%d): %s",
            slot, static_cast<int>(res), diag[0] ? diag : "unknown");
        return 0;
    }

    g_state.prev_jitter_x = jx;
    g_state.prev_jitter_y = jy;
    g_state.has_prev_jitter = true;
    g_state.has_dispatched = true;
    g_state.slot_frame_id[slot] = frame->frame_id;
    g_state.last_frame_id = frame->frame_id;
    ++g_state.dispatch_count;

    if (g_state.log_verbose && (reset || g_state.dispatch_count % 120u == 1u)) {
        Log(RC_UPSCALER_LOG_INFO,
            "XeSS 2.0.2 frame=%llu (%ux%u -> %ux%u) slot=%u j=(%.3f,%.3f) mv=(%.2f,%.2f) inv=%d reset=%d dt=%.2fms id=%llu done=%llu",
            static_cast<unsigned long long>(g_state.dispatch_count), bind_w, bind_h, out_w, out_h,
            slot, jx, jy, mv_x, mv_y, g_state.invert_depth ? 1 : 0, reset ? 1 : 0,
            frame->frame_delta_ms, static_cast<unsigned long long>(frame->frame_id),
            static_cast<unsigned long long>(frame->completed_frame_id));
    }
    return 1;
}

void Shutdown() {
    DestroyContext();
    g_state.model_blob.clear();
    g_state.model_blob.shrink_to_fit();
    g_state.has_model = false;
    g_state.initialized = false;
    g_state.instance = VK_NULL_HANDLE;
    g_state.physical = VK_NULL_HANDLE;
    g_state.device = VK_NULL_HANDLE;
}

} // namespace

extern "C" RC_UPSCALER_EXPORT int32_t RC_UpscalerGetApi(uint32_t host_abi,
                                                         RcUpscalerApi* out_api) {
    if (!out_api || host_abi != RC_UPSCALER_PLUGIN_ABI_VERSION ||
        out_api->struct_size < sizeof(RcUpscalerApi)) {
        return 0;
    }
    out_api->abi_version = RC_UPSCALER_PLUGIN_ABI_VERSION;
    out_api->set_logger = &SetLogger;
    out_api->get_caps = &GetCaps;
    out_api->query_instance_extensions = nullptr;
    out_api->query_device_extensions = nullptr;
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
