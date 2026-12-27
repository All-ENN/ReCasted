// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: MIT
//
// Optional DLSS Super Resolution plugin (ABI v1, no Frame Gen) built on top of rc_upscaler_plugin.h.
// Dynamically loads the system NVIDIA NGX runtime (libnvidia-ngx.so.1 / _nvngx.dll) at runtime —
// zero NVIDIA SDK static libraries, zero MSVC requirement.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include <rc_upscaler_plugin.h>

#include "ngx_loader.h"

namespace {

constexpr const char* kProjectId = "6e4a8d2c-91f3-4b75-8c20-3f1d0e5a9b42";
#ifdef _WIN32
constexpr const char* kEngineVersion = "recasted-windows";
#else
constexpr const char* kEngineVersion = "recasted-linux";
#endif

struct DlssState {
    RcUpscalerLogFn log{};
    rc_ngx::Loader ngx{};
    std::wstring model_dir;
    std::wstring data_dir;
    const wchar_t* model_dir_ptr{};
    rc_ngx::FeatureCommonInfo common{};
    rc_ngx::FeatureDiscoveryInfo discovery{};
    rc_ngx::Parameter* capabilities{};
    rc_ngx::Parameter* params{};
    rc_ngx::Handle* feature{};
    rc_ngx::Parameter* fg_params{};
    rc_ngx::Handle* fg_feature{};
    int32_t fg_available{0};
    int32_t fg_max_multi{0};
    uint32_t fg_render_w{0};
    uint32_t fg_render_h{0};
    bool fg_is_hdr{false};
    uint64_t fg_frame_id{0};
    VkDevice device{VK_NULL_HANDLE};
    std::vector<const char*> inst_exts;
    std::vector<const char*> dev_exts;
    uint32_t preset{0};
    bool configured{false};
    bool initialized{false};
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

void RC_NGX_CONV NgxLogCallback(const char* message, uint32_t /*level*/, uint32_t /*feature*/) {
    if (message && message[0] != '\0') {
        Log(RC_UPSCALER_LOG_INFO, "NGX: %s", message);
    }
}

std::wstring Utf8ToWide(const char* utf8) {
    if (!utf8 || utf8[0] == '\0') {
        return L".";
    }
#ifdef _WIN32
    const int needed = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, nullptr, 0);
    if (needed <= 1) {
        return L".";
    }
    std::wstring out(static_cast<size_t>(needed - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, out.data(), needed);
    return out;
#else
    std::wstring out;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(utf8); *p != 0; ++p) {
        out.push_back(static_cast<wchar_t>(*p));
    }
    return out.empty() ? L"." : out;
#endif
}

bool EnsureConfigured() {
    if (g_state.configured) {
        return true;
    }
    std::string err;
    if (!g_state.ngx.Open(&err)) {
        Log(RC_UPSCALER_LOG_WARNING, "DLSS plugin unavailable: %s", err.c_str());
        return false;
    }

    const char* env_dir = std::getenv("RC_DLSS_DIR");
    g_state.model_dir = Utf8ToWide(env_dir ? env_dir : ".");
    g_state.data_dir = g_state.model_dir;
    g_state.model_dir_ptr = g_state.model_dir.c_str();

    if (const char* preset_env = std::getenv("RC_DLSS_PRESET"); preset_env && preset_env[0]) {
        g_state.preset = static_cast<uint32_t>(std::max(0L, std::strtol(preset_env, nullptr, 10)));
    }

    g_state.common = {};
    g_state.common.PathListInfo = {&g_state.model_dir_ptr, 1};
    const uint32_t log_lvl =
        (std::getenv("RC_DLSS_LOG") && std::getenv("RC_DLSS_LOG")[0] == '1') ? 2u
                                                                             : rc_ngx::kLoggingLevelOff;
    g_state.common.LoggingInfo = {&NgxLogCallback, log_lvl, false};

    g_state.discovery = {};
    g_state.discovery.SDKVersion = rc_ngx::kVersionApi;
    g_state.discovery.FeatureID = rc_ngx::kFeatureSuperSampling;
    g_state.discovery.Identifier.IdentifierType = rc_ngx::kAppIdTypeProjectId;
    g_state.discovery.Identifier.v.ProjectDesc = {kProjectId, rc_ngx::kEngineTypeCustom,
                                                  kEngineVersion};
    g_state.discovery.ApplicationDataPath = g_state.data_dir.c_str();
    g_state.discovery.FeatureInfo = &g_state.common;
    g_state.configured = true;
    return true;
}

rc_ngx::ResourceVk WrapImage(const RcUpscalerImage& img, bool writable) {
    rc_ngx::ResourceVk out{};
    out.Type = rc_ngx::kResourceVkTypeImageView;
    out.ReadWrite = writable;
    out.Resource.ImageViewInfo.ImageView = img.view;
    out.Resource.ImageViewInfo.Image = img.image;
    out.Resource.ImageViewInfo.SubresourceRange = img.range;
    out.Resource.ImageViewInfo.Format = img.format;
    out.Resource.ImageViewInfo.Width = img.width;
    out.Resource.ImageViewInfo.Height = img.height;
    return out;
}

int32_t ChoosePerfQuality(uint32_t rw, uint32_t rh, uint32_t uw, uint32_t uh) {
    if (uw == 0 || uh == 0 || rw >= uw || rh >= uh) {
        return rc_ngx::kDlaa;
    }
    const float ratio = static_cast<float>(uw) / static_cast<float>(std::max(rw, 1u));
    if (ratio <= 1.55f) {
        return rc_ngx::kMaxQuality;
    }
    if (ratio <= 1.80f) {
        return rc_ngx::kBalanced;
    }
    if (ratio <= 2.30f) {
        return rc_ngx::kMaxPerf;
    }
    return rc_ngx::kUltraPerformance;
}

void SetLogger(RcUpscalerLogFn log_fn) {
    g_state.log = log_fn;
}

int32_t GetCaps(RcUpscalerCaps* out_caps) {
    if (!out_caps || out_caps->struct_size < sizeof(RcUpscalerCaps)) {
        return 0;
    }
    uint32_t flags = RC_UPSCALER_CAP_SUPPORTS_HDR;
    // Modern DLSS (3.1+/4.x) deprecated its internal sharpen pass, so let ReCasted's standalone
    // RCAS handle sharpening by default (controlled by RC_FSR3_SHARPNESS).
    // Set RC_DLSS_RCAS=0 to bypass host RCAS.
    if (const char* v = std::getenv("RC_DLSS_RCAS"); v && v[0] == '0') {
        flags |= RC_UPSCALER_CAP_SUPPORTS_SHARPENING;
    }
    // Direct R11G11B10_FLOAT I/O avoids two full-frame blit passes per frame.
    // Set RC_DLSS_RGBA16F=1 to force RGBA16F conversion if a driver/model requires it.
    if (const char* v = std::getenv("RC_DLSS_RGBA16F"); v && v[0] == '1') {
        flags |= RC_UPSCALER_CAP_NEEDS_RGBA16F_IO;
    }
    if (const char* v = std::getenv("RC_DLSS_FG"); v && v[0] == '1') {
        flags |= RC_UPSCALER_CAP_SUPPORTS_FRAME_GEN;
    }
    out_caps->flags = flags;
    out_caps->name = "DLSS Super Resolution";
    out_caps->vendor = "NVIDIA";
    return 1;
}

int32_t QueryInstanceExtensions(RcUpscalerRequirements* out_reqs) {
    if (!out_reqs || out_reqs->struct_size < sizeof(RcUpscalerRequirements)) {
        return 0;
    }
    if (!EnsureConfigured()) {
        return 0;
    }
    // On Windows, calling _nvngx.dll's pre-init GetFeature* functions directly (without
    // nvsdk_ngx_s.lib) returns NotImplemented or crashes inside _nvngx.dll. Vulkan 1.1+ already
    // includes the instance extensions DLSS needs as core.
#ifdef _WIN32
    if (!std::getenv("RC_DLSS_DISCOVERY")) {
        out_reqs->min_vulkan_api = 0;
        out_reqs->extension_count = 0;
        out_reqs->extensions = nullptr;
        return 1;
    }
#endif
    uint32_t count = 0;
    VkExtensionProperties* props = nullptr;
    const rc_ngx::Result res =
        g_state.ngx.get_inst_exts(&g_state.discovery, &count, &props);
    g_state.inst_exts.clear();
    if (res == rc_ngx::kResultFailNotImplemented) {
        Log(RC_UPSCALER_LOG_WARNING,
            "NGX GetFeatureInstanceExtensionRequirements returned NotImplemented (0xbad00012); "
            "continuing with Vulkan 1.1+ core extensions");
        out_reqs->min_vulkan_api = 0;
        out_reqs->extension_count = 0;
        out_reqs->extensions = nullptr;
        return 1;
    }
    if (!rc_ngx::Succeeded(res)) {
        Log(RC_UPSCALER_LOG_WARNING, "NGX instance extension query failed: 0x%08x",
            static_cast<unsigned>(res));
        return 0;
    }
    for (uint32_t i = 0; i < count; ++i) {
        g_state.inst_exts.push_back(props[i].extensionName);
    }
    out_reqs->min_vulkan_api = 0;
    out_reqs->extension_count = static_cast<uint32_t>(g_state.inst_exts.size());
    out_reqs->extensions = g_state.inst_exts.empty() ? nullptr : g_state.inst_exts.data();
    return 1;
}

int32_t QueryDeviceExtensions(VkInstance instance, VkPhysicalDevice physical,
                              RcUpscalerRequirements* out_reqs) {
    if (!out_reqs || out_reqs->struct_size < sizeof(RcUpscalerRequirements)) {
        return 0;
    }
    if (!EnsureConfigured()) {
        return 0;
    }
#ifdef _WIN32
    if (!std::getenv("RC_DLSS_DISCOVERY")) {
        g_state.dev_exts.clear();
        g_state.dev_exts.push_back("VK_NVX_binary_import");
        g_state.dev_exts.push_back("VK_NVX_image_view_handle");
        out_reqs->min_vulkan_api = 0;
        out_reqs->extension_count = static_cast<uint32_t>(g_state.dev_exts.size());
        out_reqs->extensions = g_state.dev_exts.data();
        Log(RC_UPSCALER_LOG_INFO,
            "Skipping _nvngx.dll pre-init discovery; requesting VK_NVX_binary_import & "
            "VK_NVX_image_view_handle");
        return 1;
    }
#endif
    rc_ngx::FeatureRequirement support{};
    const rc_ngx::Result req_res =
        g_state.ngx.get_feature_reqs(instance, physical, &g_state.discovery, &support);
    if (req_res != rc_ngx::kResultFailNotImplemented) {
        if (!rc_ngx::Succeeded(req_res) ||
            support.FeatureSupported != rc_ngx::kFeatureSupportSupported) {
            Log(RC_UPSCALER_LOG_WARNING,
                "DLSS not supported on this GPU/driver (res=0x%08x, support=0x%x)",
                static_cast<unsigned>(req_res), static_cast<unsigned>(support.FeatureSupported));
            return 0;
        }
    } else {
        Log(RC_UPSCALER_LOG_WARNING,
            "NGX GetFeatureRequirements returned NotImplemented (0xbad00012); continuing");
    }
    uint32_t count = 0;
    VkExtensionProperties* props = nullptr;
    const rc_ngx::Result res =
        g_state.ngx.get_dev_exts(instance, physical, &g_state.discovery, &count, &props);
    g_state.dev_exts.clear();
    if (res == rc_ngx::kResultFailNotImplemented) {
        Log(RC_UPSCALER_LOG_WARNING,
            "NGX GetFeatureDeviceExtensionRequirements returned NotImplemented (0xbad00012); "
            "requesting standard DLSS NVX extensions");
        g_state.dev_exts.push_back("VK_NVX_binary_import");
        g_state.dev_exts.push_back("VK_NVX_image_view_handle");
        out_reqs->min_vulkan_api = 0;
        out_reqs->extension_count = static_cast<uint32_t>(g_state.dev_exts.size());
        out_reqs->extensions = g_state.dev_exts.data();
        return 1;
    }
    if (!rc_ngx::Succeeded(res)) {
        Log(RC_UPSCALER_LOG_WARNING, "NGX device extension query failed: 0x%08x",
            static_cast<unsigned>(res));
        return 0;
    }
    for (uint32_t i = 0; i < count; ++i) {
        g_state.dev_exts.push_back(props[i].extensionName);
    }
    out_reqs->min_vulkan_api = 0;
    out_reqs->extension_count = static_cast<uint32_t>(g_state.dev_exts.size());
    out_reqs->extensions = g_state.dev_exts.empty() ? nullptr : g_state.dev_exts.data();
    return 1;
}

int32_t Init(VkInstance instance, VkPhysicalDevice physical, VkDevice device,
             PFN_vkGetInstanceProcAddr get_inst, PFN_vkGetDeviceProcAddr get_dev,
             uint32_t /*queue_family*/) {
    if (!EnsureConfigured()) {
        return 0;
    }
    // _nvngx.dll exports NVSDK_NGX_VULKAN_Init_ProjectID_Ext with (InSDKVersion, InFeatureInfo)
    // as args 10 and 11 (verified from disassembly). Prefer it when present; otherwise fall back
    // to NVSDK_NGX_VULKAN_Init_with_ProjectID (Linux libnvidia-ngx.so.1 public wrapper).
    rc_ngx::Result res = 0;
    const char* fn_name = nullptr;
    if (g_state.ngx.init_project_id_ext) {
        fn_name = "Init_ProjectID_Ext";
        res = g_state.ngx.init_project_id_ext(
            kProjectId, rc_ngx::kEngineTypeCustom, kEngineVersion, g_state.data_dir.c_str(),
            instance, physical, device, get_inst, get_dev, rc_ngx::kVersionApi, &g_state.common);
    } else {
        fn_name = "Init_with_ProjectID";
        res = g_state.ngx.init_with_project_id(
            kProjectId, rc_ngx::kEngineTypeCustom, kEngineVersion, g_state.data_dir.c_str(),
            instance, physical, device, get_inst, get_dev, &g_state.common, rc_ngx::kVersionApi);
    }
    Log(RC_UPSCALER_LOG_INFO, "%s returned 0x%08x", fn_name, static_cast<unsigned>(res));
    if (!rc_ngx::Succeeded(res)) {
        Log(RC_UPSCALER_LOG_ERROR, "%s failed: 0x%08x", fn_name, static_cast<unsigned>(res));
        return 0;
    }
    g_state.device = device;
    g_state.initialized = true;

    const rc_ngx::Result cap_res = g_state.ngx.get_cap_params(&g_state.capabilities);
    if (!rc_ngx::Succeeded(cap_res) || !g_state.capabilities) {
        Log(RC_UPSCALER_LOG_ERROR, "GetCapabilityParameters failed: 0x%08x",
            static_cast<unsigned>(cap_res));
        return 0;
    }

    int32_t available = 0;
    int32_t needs_driver = 0;
    g_state.ngx.param_get_i(g_state.capabilities, rc_ngx::kParamSuperSamplingAvailable, &available);
    g_state.ngx.param_get_i(g_state.capabilities, rc_ngx::kParamSuperSamplingNeedsUpdatedDriver,
                            &needs_driver);
    Log(RC_UPSCALER_LOG_INFO, "DLSS caps: available=%d needs_driver=%d", available, needs_driver);
    if (needs_driver) {
        Log(RC_UPSCALER_LOG_WARNING, "DLSS requires a newer NVIDIA driver");
        return 0;
    }
    if (!available) {
        Log(RC_UPSCALER_LOG_WARNING, "DLSS Super Resolution is not available on this system");
        return 0;
    }
    Log(RC_UPSCALER_LOG_INFO, "DLSS NGX initialized (preset=%u)", g_state.preset);

    g_state.fg_available = 0;
    g_state.fg_max_multi = 0;
    if (const char* v = std::getenv("RC_DLSS_FG"); v && v[0] == '1') {
        int32_t fg_needs_drv = 0;
        g_state.ngx.param_get_i(g_state.capabilities, "FrameGeneration.Available",
                                &g_state.fg_available);
        g_state.ngx.param_get_i(g_state.capabilities, "FrameGeneration.NeedsUpdatedDriver",
                                &fg_needs_drv);
        g_state.ngx.param_get_i(g_state.capabilities, "DLSSG.MultiFrameCountMax",
                                &g_state.fg_max_multi);
        Log(RC_UPSCALER_LOG_INFO,
            "DLSS-G caps: available=%d needs_driver=%d multi_frame_max=%d",
            g_state.fg_available, fg_needs_drv, g_state.fg_max_multi);
    }
    return 1;
}

void DestroyContext() {
    if (g_state.feature) {
        g_state.ngx.release_feature(g_state.feature);
        g_state.feature = nullptr;
    }
    if (g_state.params) {
        g_state.ngx.destroy_params(g_state.params);
        g_state.params = nullptr;
    }
}

int32_t CreateContext(VkCommandBuffer cmd, const RcUpscalerCreateDesc* desc) {
    if (!g_state.initialized || !desc || desc->struct_size < sizeof(RcUpscalerCreateDesc)) {
        return 0;
    }
    DestroyContext();

    const rc_ngx::Result alloc_res = g_state.ngx.alloc_params(&g_state.params);
    if (!rc_ngx::Succeeded(alloc_res) || !g_state.params) {
        Log(RC_UPSCALER_LOG_ERROR, "AllocateParameters failed: 0x%08x",
            static_cast<unsigned>(alloc_res));
        return 0;
    }

    const int32_t quality = ChoosePerfQuality(desc->render_width, desc->render_height,
                                              desc->upscale_width, desc->upscale_height);
    int32_t create_flags = 0;
    if (desc->flags & RC_UPSCALER_CREATE_LOW_RES_MV) {
        create_flags |= rc_ngx::kDlssFlagMvLowRes;
    }
    if (desc->flags & RC_UPSCALER_CREATE_DEPTH_INVERTED) {
        create_flags |= rc_ngx::kDlssFlagDepthInverted;
    }
    if (desc->flags & RC_UPSCALER_CREATE_HDR) {
        create_flags |= rc_ngx::kDlssFlagIsHdr | rc_ngx::kDlssFlagAutoExposure;
    }

    auto* p = g_state.params;
    g_state.ngx.param_set_ui(p, rc_ngx::kParamCreationNodeMask, 1u);
    g_state.ngx.param_set_ui(p, rc_ngx::kParamVisibilityNodeMask, 1u);
    g_state.ngx.param_set_ui(p, rc_ngx::kParamWidth, desc->render_width);
    g_state.ngx.param_set_ui(p, rc_ngx::kParamHeight, desc->render_height);
    g_state.ngx.param_set_ui(p, rc_ngx::kParamOutWidth, desc->upscale_width);
    g_state.ngx.param_set_ui(p, rc_ngx::kParamOutHeight, desc->upscale_height);
    g_state.ngx.param_set_i(p, rc_ngx::kParamPerfQualityValue, quality);
    g_state.ngx.param_set_i(p, rc_ngx::kParamDlssFeatureCreateFlags, create_flags);
    g_state.ngx.param_set_i(p, rc_ngx::kParamDlssEnableOutputSubrects, 0);

    for (const char* key : {rc_ngx::kParamHintPresetDlaa, rc_ngx::kParamHintPresetQuality,
                            rc_ngx::kParamHintPresetBalanced, rc_ngx::kParamHintPresetPerf,
                            rc_ngx::kParamHintPresetUltraPerf,
                            rc_ngx::kParamHintPresetUltraQuality}) {
        g_state.ngx.param_set_ui(p, key, g_state.preset);
    }

    const rc_ngx::Result res = g_state.ngx.create_feature1(
        g_state.device, cmd, rc_ngx::kFeatureSuperSampling, p, &g_state.feature);
    if (!rc_ngx::Succeeded(res) || !g_state.feature) {
        Log(RC_UPSCALER_LOG_ERROR, "DLSS CreateFeature1 failed: 0x%08x",
            static_cast<unsigned>(res));
        DestroyContext();
        return 0;
    }
    Log(RC_UPSCALER_LOG_INFO, "DLSS context %ux%u -> %ux%u (quality=%d, flags=0x%x, preset=%u)",
        desc->render_width, desc->render_height, desc->upscale_width, desc->upscale_height,
        quality, create_flags, g_state.preset);
    return 1;
}

int32_t Dispatch(const RcUpscalerFrame* frame) {
    if (!g_state.feature || !g_state.params || !frame ||
        frame->struct_size < sizeof(RcUpscalerFrame)) {
        return 0;
    }

    auto color = WrapImage(frame->color, false);
    auto depth = WrapImage(frame->depth, false);
    auto mv = WrapImage(frame->motion_vectors, false);
    auto output = WrapImage(frame->output, true);

    // Avoid double-sharpening: let host RCAS own sharpening unless RC_DLSS_SHARPNESS is set.
    float sharpness = 0.0f;
    if (const char* env_s = std::getenv("RC_DLSS_SHARPNESS"); env_s && env_s[0]) {
        sharpness = std::clamp(std::strtof(env_s, nullptr), 0.0f, 1.0f);
    }

    auto* p = g_state.params;
    g_state.ngx.param_set_ptr(p, rc_ngx::kParamColor, &color);
    g_state.ngx.param_set_ptr(p, rc_ngx::kParamOutput, &output);
    g_state.ngx.param_set_ptr(p, rc_ngx::kParamDepth, &depth);
    g_state.ngx.param_set_ptr(p, rc_ngx::kParamMotionVectors, &mv);
    g_state.ngx.param_set_f(p, rc_ngx::kParamJitterOffsetX, frame->jitter_x);
    g_state.ngx.param_set_f(p, rc_ngx::kParamJitterOffsetY, frame->jitter_y);
    g_state.ngx.param_set_f(p, rc_ngx::kParamMvScaleX, frame->mv_scale_x);
    g_state.ngx.param_set_f(p, rc_ngx::kParamMvScaleY, frame->mv_scale_y);
    g_state.ngx.param_set_f(p, rc_ngx::kParamPreExposure, frame->pre_exposure);
    g_state.ngx.param_set_f(p, rc_ngx::kParamExposureScale, 1.0f);
    g_state.ngx.param_set_f(p, rc_ngx::kParamSharpness, sharpness);
    g_state.ngx.param_set_f(p, rc_ngx::kParamFrameTimeDelta, frame->frame_delta_ms);
    g_state.ngx.param_set_i(p, rc_ngx::kParamReset,
                            (frame->flags & RC_UPSCALER_FRAME_RESET) ? 1 : 0);
    g_state.ngx.param_set_ui(p, rc_ngx::kParamRenderSubrectDimW, frame->render_width);
    g_state.ngx.param_set_ui(p, rc_ngx::kParamRenderSubrectDimH, frame->render_height);

    const rc_ngx::Result res =
        g_state.ngx.evaluate_feature(frame->cmd, g_state.feature, p, nullptr);
    if (!rc_ngx::Succeeded(res)) {
        Log(RC_UPSCALER_LOG_ERROR, "DLSS EvaluateFeature failed: 0x%08x",
            static_cast<unsigned>(res));
        return 0;
    }
    return 1;
}

void FgDestroyContext() {
    if (g_state.fg_feature) {
        g_state.ngx.release_feature(g_state.fg_feature);
        g_state.fg_feature = nullptr;
    }
    if (g_state.fg_params) {
        g_state.ngx.destroy_params(g_state.fg_params);
        g_state.fg_params = nullptr;
    }
    g_state.fg_render_w = 0;
    g_state.fg_render_h = 0;
}

static void FillPerspective(float (&m)[4][4], float fov, float aspect, float zn, float zf) {
    std::memset(m, 0, sizeof(m));
    const float y = 1.0f / std::tan(fov * 0.5f);
    m[0][0] = y / aspect;
    m[1][1] = y;
    m[2][2] = zf / (zf - zn);
    m[2][3] = 1.0f;
    m[3][2] = -zn * zf / (zf - zn);
}

static void FillInversePerspective(float (&out)[4][4], const float (&m)[4][4]) {
    std::memset(out, 0, sizeof(out));
    out[0][0] = 1.0f / m[0][0];
    out[1][1] = 1.0f / m[1][1];
    out[2][3] = 1.0f / m[3][2];
    out[3][2] = 1.0f;
    out[3][3] = -m[2][2] / m[3][2];
}

static void FillIdentity(float (&m)[4][4]) {
    std::memset(m, 0, sizeof(m));
    for (int i = 0; i < 4; ++i) {
        m[i][i] = 1.0f;
    }
}

int32_t FgCreateContext(VkCommandBuffer cmd, const RcUpscalerFgCreateDesc* desc) {
    if (!g_state.initialized || !desc || desc->struct_size < sizeof(RcUpscalerFgCreateDesc)) {
        return 0;
    }
    if (!g_state.fg_available) {
        Log(RC_UPSCALER_LOG_WARNING, "DLSS-G unavailable on this GPU/driver/proxy");
        return 0;
    }
    FgDestroyContext();

    const rc_ngx::Result alloc_res = g_state.ngx.alloc_params(&g_state.fg_params);
    if (!rc_ngx::Succeeded(alloc_res) || !g_state.fg_params) {
        Log(RC_UPSCALER_LOG_ERROR, "DLSS-G AllocateParameters failed: 0x%08x",
            static_cast<unsigned>(alloc_res));
        return 0;
    }

    auto* p = g_state.fg_params;
    g_state.ngx.param_set_ui(p, rc_ngx::kParamCreationNodeMask, 1u);
    g_state.ngx.param_set_ui(p, rc_ngx::kParamVisibilityNodeMask, 1u);
    g_state.ngx.param_set_ui(p, rc_ngx::kParamWidth, desc->display_width);
    g_state.ngx.param_set_ui(p, rc_ngx::kParamHeight, desc->display_height);
    g_state.ngx.param_set_ui(p, "DLSSG.Width", desc->display_width);
    g_state.ngx.param_set_ui(p, "DLSSG.Height", desc->display_height);
    g_state.ngx.param_set_ui(p, "DLSSG.InternalWidth", desc->render_width);
    g_state.ngx.param_set_ui(p, "DLSSG.InternalHeight", desc->render_height);
    g_state.ngx.param_set_ui(p, "DLSSG.DynamicResolution", 0u);
    g_state.ngx.param_set_ui(p, "DLSSG.BackbufferFormat",
                             static_cast<uint32_t>(desc->backbuffer_format));

    const rc_ngx::Result res = g_state.ngx.create_feature1(
        g_state.device, cmd, rc_ngx::kFeatureFrameGeneration, p, &g_state.fg_feature);
    if (!rc_ngx::Succeeded(res) || !g_state.fg_feature) {
        Log(RC_UPSCALER_LOG_ERROR, "DLSS-G CreateFeature1 failed: 0x%08x",
            static_cast<unsigned>(res));
        FgDestroyContext();
        return 0;
    }
    g_state.fg_render_w = desc->render_width;
    g_state.fg_render_h = desc->render_height;
    g_state.fg_is_hdr = (desc->flags & RC_UPSCALER_CREATE_HDR) != 0;
    Log(RC_UPSCALER_LOG_INFO, "DLSS-G context %ux%u (depth/mv %ux%u, fmt=%u)",
        desc->display_width, desc->display_height, desc->render_width, desc->render_height,
        static_cast<unsigned>(desc->backbuffer_format));
    return 1;
}

int32_t FgDispatch(const RcUpscalerFgFrame* frame) {
    if (!g_state.fg_feature || !g_state.fg_params || !frame ||
        frame->struct_size < sizeof(RcUpscalerFgFrame)) {
        return 0;
    }

    auto backbuffer = WrapImage(frame->backbuffer, false);
    auto depth = WrapImage(frame->depth, false);
    auto mv = WrapImage(frame->motion_vectors, false);
    auto output = WrapImage(frame->output, true);
    rc_ngx::ResourceVk hudless{};
    const bool has_hudless = frame->hudless.image != VK_NULL_HANDLE;
    if (has_hudless) {
        hudless = WrapImage(frame->hudless, false);
    }

    const float aspect =
        static_cast<float>(std::max(g_state.fg_render_w, 1u)) /
        static_cast<float>(std::max(g_state.fg_render_h, 1u));
    float view_to_clip[4][4];
    float clip_to_view[4][4];
    float identity[4][4];
    FillPerspective(view_to_clip, frame->fov_y_rad, aspect, frame->camera_near, frame->camera_far);
    FillInversePerspective(clip_to_view, view_to_clip);
    FillIdentity(identity);

    auto* p = g_state.fg_params;
    g_state.ngx.param_set_ptr(p, "DLSSG.Backbuffer", &backbuffer);
    g_state.ngx.param_set_ptr(p, "DLSSG.MVecs", &mv);
    g_state.ngx.param_set_ptr(p, "DLSSG.Depth", &depth);
    g_state.ngx.param_set_ptr(p, "DLSSG.HUDLess", has_hudless ? &hudless : nullptr);
    g_state.ngx.param_set_ptr(p, "DLSSG.UI", nullptr);
    g_state.ngx.param_set_ptr(p, "DLSSG.UIAlpha", nullptr);
    g_state.ngx.param_set_ptr(p, "DLSSG.BidirectionalDistortionField", nullptr);
    g_state.ngx.param_set_ptr(p, "DLSSG.OutputInterpolated", &output);
    g_state.ngx.param_set_ptr(p, "DLSSG.OutputReal", nullptr);
    g_state.ngx.param_set_ptr(p, "DLSSG.OutputDisableInterpolation", nullptr);

    g_state.ngx.param_set_ui(p, "DLSSG.MultiFrameCount", frame->multi_frame_count);
    g_state.ngx.param_set_ui(p, "DLSSG.MultiFrameIndex", frame->multi_frame_index);
    g_state.ngx.param_set_ptr(p, "DLSSG.CameraViewToClip", view_to_clip);
    g_state.ngx.param_set_ptr(p, "DLSSG.ClipToCameraView", clip_to_view);
    g_state.ngx.param_set_ptr(p, "DLSSG.ClipToLensClip", identity);
    g_state.ngx.param_set_ptr(p, "DLSSG.ClipToPrevClip", identity);
    g_state.ngx.param_set_ptr(p, "DLSSG.PrevClipToClip", identity);
    g_state.ngx.param_set_f(p, "DLSSG.JitterOffsetX", frame->jitter_x);
    g_state.ngx.param_set_f(p, "DLSSG.JitterOffsetY", frame->jitter_y);
    g_state.ngx.param_set_f(p, "DLSSG.MvecScaleX", frame->mv_scale_x);
    g_state.ngx.param_set_f(p, "DLSSG.MvecScaleY", frame->mv_scale_y);
    g_state.ngx.param_set_f(p, "DLSSG.CameraUpX", 0.0f);
    g_state.ngx.param_set_f(p, "DLSSG.CameraUpY", 1.0f);
    g_state.ngx.param_set_f(p, "DLSSG.CameraUpZ", 0.0f);
    g_state.ngx.param_set_f(p, "DLSSG.CameraRightX", 1.0f);
    g_state.ngx.param_set_f(p, "DLSSG.CameraRightY", 0.0f);
    g_state.ngx.param_set_f(p, "DLSSG.CameraRightZ", 0.0f);
    g_state.ngx.param_set_f(p, "DLSSG.CameraFwdX", 0.0f);
    g_state.ngx.param_set_f(p, "DLSSG.CameraFwdY", 0.0f);
    g_state.ngx.param_set_f(p, "DLSSG.CameraFwdZ", 1.0f);
    g_state.ngx.param_set_f(p, "DLSSG.CameraNear", frame->camera_near);
    g_state.ngx.param_set_f(p, "DLSSG.CameraFar", frame->camera_far);
    g_state.ngx.param_set_f(p, "DLSSG.CameraFOV", frame->fov_y_rad);
    g_state.ngx.param_set_f(p, "DLSSG.CameraAspectRatio", aspect);
    g_state.ngx.param_set_ui(p, "DLSSG.ColorBuffersHDR", g_state.fg_is_hdr ? 1u : 0u);
    g_state.ngx.param_set_ui(p, "DLSSG.DepthInverted", 1u);
    g_state.ngx.param_set_ui(p, "DLSSG.CameraMotionIncluded", 1u);
    g_state.ngx.param_set_f(p, "DLSSG.MvecInvalidValue", std::numeric_limits<float>::max());
    g_state.ngx.param_set_ui(p, "DLSSG.Reset", (frame->flags & RC_UPSCALER_FRAME_RESET) ? 1u : 0u);
    g_state.ngx.param_set_ui(p, "DLSSG.MVecsSubrectBaseX", 0u);
    g_state.ngx.param_set_ui(p, "DLSSG.MVecsSubrectBaseY", 0u);
    g_state.ngx.param_set_ui(p, "DLSSG.MVecsSubrectWidth", g_state.fg_render_w);
    g_state.ngx.param_set_ui(p, "DLSSG.MVecsSubrectHeight", g_state.fg_render_h);
    g_state.ngx.param_set_ui(p, "DLSSG.DepthSubrectBaseX", 0u);
    g_state.ngx.param_set_ui(p, "DLSSG.DepthSubrectBaseY", 0u);
    g_state.ngx.param_set_ui(p, "DLSSG.DepthSubrectWidth", g_state.fg_render_w);
    g_state.ngx.param_set_ui(p, "DLSSG.DepthSubrectHeight", g_state.fg_render_h);
    g_state.ngx.param_set_ui(p, "DLSSG.InputBackbufferSubrectBaseX", 0u);
    g_state.ngx.param_set_ui(p, "DLSSG.InputBackbufferSubrectBaseY", 0u);
    g_state.ngx.param_set_ui(p, "DLSSG.InputBackbufferSubrectWidth", frame->backbuffer.width);
    g_state.ngx.param_set_ui(p, "DLSSG.InputBackbufferSubrectHeight", frame->backbuffer.height);
    g_state.ngx.param_set_ui(p, "DLSSG.OutputInterpolatedSubrectBaseX", 0u);
    g_state.ngx.param_set_ui(p, "DLSSG.OutputInterpolatedSubrectBaseY", 0u);
    g_state.ngx.param_set_ui(p, "DLSSG.OutputInterpolatedSubrectWidth", frame->output.width);
    g_state.ngx.param_set_ui(p, "DLSSG.OutputInterpolatedSubrectHeight", frame->output.height);
    if (has_hudless) {
        g_state.ngx.param_set_ui(p, "DLSSG.HUDLessSubrectBaseX", 0u);
        g_state.ngx.param_set_ui(p, "DLSSG.HUDLessSubrectBaseY", 0u);
        g_state.ngx.param_set_ui(p, "DLSSG.HUDLessSubrectWidth", frame->hudless.width);
        g_state.ngx.param_set_ui(p, "DLSSG.HUDLessSubrectHeight", frame->hudless.height);
    }

    const rc_ngx::Result res =
        g_state.ngx.evaluate_feature(frame->cmd, g_state.fg_feature, p, nullptr);
    if (!rc_ngx::Succeeded(res)) {
        Log(RC_UPSCALER_LOG_ERROR, "DLSS-G EvaluateFeature failed: 0x%08x",
            static_cast<unsigned>(res));
        return 0;
    }
    ++g_state.fg_frame_id;
    return 1;
}

void Shutdown() {
    FgDestroyContext();
    DestroyContext();
    if (g_state.capabilities) {
        g_state.ngx.destroy_params(g_state.capabilities);
        g_state.capabilities = nullptr;
    }
    if (g_state.initialized) {
        g_state.ngx.shutdown1(g_state.device, nullptr);
        g_state.initialized = false;
        g_state.device = VK_NULL_HANDLE;
    }
    g_state.ngx.Close();
    g_state.configured = false;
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
