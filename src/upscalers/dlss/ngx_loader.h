// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: MIT
//
// Minimal dynamic loader for NVIDIA NGX (Vulkan) with zero static SDK link dependency so
// rc_upscaler_dlss compiles with GCC/Clang/MinGW on both Linux and Windows without MSVC.
// Struct layouts and parameter key names follow the public NVIDIA/DLSS headers (nvsdk_ngx*.h).

#ifndef RC_NGX_LOADER_H
#define RC_NGX_LOADER_H

#include <cstdint>
#include <string>
#include <vulkan/vulkan.h>

#ifdef _WIN32
#include <windows.h>
#define RC_NGX_CONV __cdecl
#else
#include <dlfcn.h>
#define RC_NGX_CONV
#endif

namespace rc_ngx {

using Result = uint32_t;
constexpr Result kResultSuccess = 0x1u;
constexpr Result kResultFailNotImplemented = 0xBAD00012u;
constexpr uint32_t kVersionApi = 0x0000015u; /* NVSDK_NGX_Version_API */

constexpr uint32_t kFeatureSuperSampling = 1u;
constexpr uint32_t kFeatureFrameGeneration = 11u;
constexpr uint32_t kEngineTypeCustom = 0u;
constexpr uint32_t kAppIdTypeProjectId = 1u;
constexpr uint32_t kFeatureSupportSupported = 0u;

constexpr uint32_t kLoggingLevelOff = 0u;

/* NVSDK_NGX_DLSS_Feature_Flags */
constexpr int32_t kDlssFlagIsHdr = 1 << 0;
constexpr int32_t kDlssFlagMvLowRes = 1 << 1;
constexpr int32_t kDlssFlagDepthInverted = 1 << 3;
constexpr int32_t kDlssFlagAutoExposure = 1 << 6;

/* NVSDK_NGX_PerfQuality_Value */
enum PerfQuality : int32_t {
    kMaxPerf = 0,
    kBalanced = 1,
    kMaxQuality = 2,
    kUltraPerformance = 3,
    kUltraQuality = 4,
    kDlaa = 5,
};

/* Parameter keys from nvsdk_ngx_defs.h */
inline constexpr const char* kParamSuperSamplingAvailable = "SuperSampling.Available";
inline constexpr const char* kParamSuperSamplingNeedsUpdatedDriver =
    "SuperSampling.NeedsUpdatedDriver";
inline constexpr const char* kParamWidth = "Width";
inline constexpr const char* kParamHeight = "Height";
inline constexpr const char* kParamOutWidth = "OutWidth";
inline constexpr const char* kParamOutHeight = "OutHeight";
inline constexpr const char* kParamPerfQualityValue = "PerfQualityValue";
inline constexpr const char* kParamCreationNodeMask = "CreationNodeMask";
inline constexpr const char* kParamVisibilityNodeMask = "VisibilityNodeMask";
inline constexpr const char* kParamDlssFeatureCreateFlags = "DLSS.Feature.Create.Flags";
inline constexpr const char* kParamDlssEnableOutputSubrects = "DLSS.Enable.Output.Subrects";
inline constexpr const char* kParamColor = "Color";
inline constexpr const char* kParamOutput = "Output";
inline constexpr const char* kParamDepth = "Depth";
inline constexpr const char* kParamMotionVectors = "MotionVectors";
inline constexpr const char* kParamJitterOffsetX = "Jitter.Offset.X";
inline constexpr const char* kParamJitterOffsetY = "Jitter.Offset.Y";
inline constexpr const char* kParamMvScaleX = "MV.Scale.X";
inline constexpr const char* kParamMvScaleY = "MV.Scale.Y";
inline constexpr const char* kParamReset = "Reset";
inline constexpr const char* kParamSharpness = "Sharpness";
inline constexpr const char* kParamPreExposure = "DLSS.Pre.Exposure";
inline constexpr const char* kParamExposureScale = "DLSS.Exposure.Scale";
inline constexpr const char* kParamFrameTimeDelta = "FrameTimeDeltaInMsec";
inline constexpr const char* kParamRenderSubrectDimW = "DLSS.Render.Subrect.Dimensions.Width";
inline constexpr const char* kParamRenderSubrectDimH = "DLSS.Render.Subrect.Dimensions.Height";
inline constexpr const char* kParamHintPresetDlaa = "DLSS.Hint.Render.Preset.DLAA";
inline constexpr const char* kParamHintPresetQuality = "DLSS.Hint.Render.Preset.Quality";
inline constexpr const char* kParamHintPresetBalanced = "DLSS.Hint.Render.Preset.Balanced";
inline constexpr const char* kParamHintPresetPerf = "DLSS.Hint.Render.Preset.Performance";
inline constexpr const char* kParamHintPresetUltraPerf = "DLSS.Hint.Render.Preset.UltraPerformance";
inline constexpr const char* kParamHintPresetUltraQuality = "DLSS.Hint.Render.Preset.UltraQuality";

struct Parameter;
struct Handle;

using LogCallbackFn = void(RC_NGX_CONV*)(const char* message, uint32_t level, uint32_t feature_id);

struct PathListInfo {
    wchar_t const* const* Path;
    uint32_t Length;
};

struct LoggingInfo {
    LogCallbackFn LoggingCallback;
    uint32_t MinimumLoggingLevel;
    bool DisableOtherLoggingSinks;
};

struct FeatureCommonInfoInternal;

struct FeatureCommonInfo {
    rc_ngx::PathListInfo PathListInfo;
    FeatureCommonInfoInternal* InternalData;
    rc_ngx::LoggingInfo LoggingInfo;
};

struct ProjectIdDescription {
    const char* ProjectId;
    uint32_t EngineType;
    const char* EngineVersion;
};

struct ApplicationIdentifier {
    uint32_t IdentifierType;
    union {
        ProjectIdDescription ProjectDesc;
        uint64_t ApplicationId;
    } v;
};

struct FeatureDiscoveryInfo {
    uint32_t SDKVersion;
    uint32_t FeatureID;
    ApplicationIdentifier Identifier;
    const wchar_t* ApplicationDataPath;
    const FeatureCommonInfo* FeatureInfo;
};

struct FeatureRequirement {
    uint32_t FeatureSupported;
    uint32_t MinHWArchitecture;
    char MinOSVersion[255];
};

enum ResourceVkType : uint32_t {
    kResourceVkTypeImageView = 0,
    kResourceVkTypeBuffer = 1,
};

struct ImageViewInfoVk {
    VkImageView ImageView;
    VkImage Image;
    VkImageSubresourceRange SubresourceRange;
    VkFormat Format;
    uint32_t Width;
    uint32_t Height;
};

struct BufferInfoVk {
    VkBuffer Buffer;
    uint32_t SizeInBytes;
};

struct ResourceVk {
    union {
        ImageViewInfoVk ImageViewInfo;
        BufferInfoVk BufferInfo;
    } Resource;
    ResourceVkType Type;
    bool ReadWrite;
};

/* Core C entry points exported by libnvidia-ngx.so.1 / _nvngx.dll */
using PFN_GetFeatureInstanceExtensionRequirements = Result(RC_NGX_CONV*)(
    const FeatureDiscoveryInfo*, uint32_t*, VkExtensionProperties**);
using PFN_GetFeatureDeviceExtensionRequirements = Result(RC_NGX_CONV*)(
    VkInstance, VkPhysicalDevice, const FeatureDiscoveryInfo*, uint32_t*, VkExtensionProperties**);
using PFN_GetFeatureRequirements = Result(RC_NGX_CONV*)(
    VkInstance, VkPhysicalDevice, const FeatureDiscoveryInfo*, FeatureRequirement*);
using PFN_InitProjectIdExt = Result(RC_NGX_CONV*)(
    const char*, uint32_t, const char*, const wchar_t*, VkInstance, VkPhysicalDevice, VkDevice,
    PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr, uint32_t, const FeatureCommonInfo*);
using PFN_InitWithProjectId = Result(RC_NGX_CONV*)(
    const char*, uint32_t, const char*, const wchar_t*, VkInstance, VkPhysicalDevice, VkDevice,
    PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr, const FeatureCommonInfo*, uint32_t);
using PFN_GetCapabilityParameters = Result(RC_NGX_CONV*)(Parameter**);
using PFN_AllocateParameters = Result(RC_NGX_CONV*)(Parameter**);
using PFN_DestroyParameters = Result(RC_NGX_CONV*)(Parameter*);
using PFN_CreateFeature1 = Result(RC_NGX_CONV*)(
    VkDevice, VkCommandBuffer, uint32_t, Parameter*, Handle**);
using PFN_EvaluateFeature = Result(RC_NGX_CONV*)(
    VkCommandBuffer, const Handle*, const Parameter*, void*);
using PFN_ReleaseFeature = Result(RC_NGX_CONV*)(Handle*);
using PFN_Shutdown1 = Result(RC_NGX_CONV*)(VkDevice, void*);

/* Optional C parameter accessors (not exported by _nvngx.dll; we fall back to vtable). */
using PFN_ParamSetUI = void(RC_NGX_CONV*)(Parameter*, const char*, uint32_t);
using PFN_ParamSetI = void(RC_NGX_CONV*)(Parameter*, const char*, int32_t);
using PFN_ParamSetF = void(RC_NGX_CONV*)(Parameter*, const char*, float);
using PFN_ParamSetVoidPtr = void(RC_NGX_CONV*)(Parameter*, const char*, void*);
using PFN_ParamGetI = Result(RC_NGX_CONV*)(const Parameter*, const char*, int32_t*);

/* Verified NVSDK_NGX_Parameter vtable layout:
 * - On Windows (_nvngx.dll, MSVC x64 C++ ABI): overloaded virtuals of the same name are laid out
 *   in REVERSE declaration order (verified via clang++ --target=x86_64-pc-windows-msvc
 *   -Xclang -fdump-vtable-layouts).
 * - On Linux (libnvidia-ngx.so.1, Itanium ABI): declaration order. */
#ifdef _WIN32
struct ParameterVtbl {
    void(RC_NGX_CONV* SetVoidPtr)(Parameter*, const char*, void*);               /*  0 */
    void(RC_NGX_CONV* SetD3D12)(Parameter*, const char*, void*);                 /*  1 */
    void(RC_NGX_CONV* SetD3D11)(Parameter*, const char*, void*);                 /*  2 */
    void(RC_NGX_CONV* SetI)(Parameter*, const char*, int32_t);                   /*  3 */
    void(RC_NGX_CONV* SetUI)(Parameter*, const char*, uint32_t);                 /*  4 */
    void(RC_NGX_CONV* SetD)(Parameter*, const char*, double);                    /*  5 */
    void(RC_NGX_CONV* SetF)(Parameter*, const char*, float);                     /*  6 */
    void(RC_NGX_CONV* SetULL)(Parameter*, const char*, unsigned long long);      /*  7 */
    Result(RC_NGX_CONV* GetVoidPtr)(const Parameter*, const char*, void**);      /*  8 */
    Result(RC_NGX_CONV* GetD3D12)(const Parameter*, const char*, void**);        /*  9 */
    Result(RC_NGX_CONV* GetD3D11)(const Parameter*, const char*, void**);        /* 10 */
    Result(RC_NGX_CONV* GetI)(const Parameter*, const char*, int32_t*);          /* 11 */
    Result(RC_NGX_CONV* GetUI)(const Parameter*, const char*, uint32_t*);        /* 12 */
    Result(RC_NGX_CONV* GetD)(const Parameter*, const char*, double*);           /* 13 */
    Result(RC_NGX_CONV* GetF)(const Parameter*, const char*, float*);            /* 14 */
    Result(RC_NGX_CONV* GetULL)(const Parameter*, const char*, unsigned long long*); /* 15 */
    void(RC_NGX_CONV* Reset)(Parameter*);                                        /* 16 */
};
#else
struct ParameterVtbl {
    void(RC_NGX_CONV* SetULL)(Parameter*, const char*, unsigned long long);      /*  0 */
    void(RC_NGX_CONV* SetF)(Parameter*, const char*, float);                     /*  1 */
    void(RC_NGX_CONV* SetD)(Parameter*, const char*, double);                    /*  2 */
    void(RC_NGX_CONV* SetUI)(Parameter*, const char*, uint32_t);                 /*  3 */
    void(RC_NGX_CONV* SetI)(Parameter*, const char*, int32_t);                   /*  4 */
    void(RC_NGX_CONV* SetD3D11)(Parameter*, const char*, void*);                 /*  5 */
    void(RC_NGX_CONV* SetD3D12)(Parameter*, const char*, void*);                 /*  6 */
    void(RC_NGX_CONV* SetVoidPtr)(Parameter*, const char*, void*);               /*  7 */
    Result(RC_NGX_CONV* GetULL)(const Parameter*, const char*, unsigned long long*); /*  8 */
    Result(RC_NGX_CONV* GetF)(const Parameter*, const char*, float*);            /*  9 */
    Result(RC_NGX_CONV* GetD)(const Parameter*, const char*, double*);           /* 10 */
    Result(RC_NGX_CONV* GetUI)(const Parameter*, const char*, uint32_t*);        /* 11 */
    Result(RC_NGX_CONV* GetI)(const Parameter*, const char*, int32_t*);          /* 12 */
    Result(RC_NGX_CONV* GetD3D11)(const Parameter*, const char*, void**);        /* 13 */
    Result(RC_NGX_CONV* GetD3D12)(const Parameter*, const char*, void**);        /* 14 */
    Result(RC_NGX_CONV* GetVoidPtr)(const Parameter*, const char*, void**);      /* 15 */
    void(RC_NGX_CONV* Reset)(Parameter*);                                        /* 16 */
};
#endif

struct Parameter {
    const ParameterVtbl* vtbl;
};

inline void RC_NGX_CONV VtblSetUI(Parameter* p, const char* n, uint32_t v) {
    p->vtbl->SetUI(p, n, v);
}
inline void RC_NGX_CONV VtblSetI(Parameter* p, const char* n, int32_t v) {
    p->vtbl->SetI(p, n, v);
}
inline void RC_NGX_CONV VtblSetF(Parameter* p, const char* n, float v) {
    p->vtbl->SetF(p, n, v);
}
inline void RC_NGX_CONV VtblSetVoidPtr(Parameter* p, const char* n, void* v) {
    p->vtbl->SetVoidPtr(p, n, v);
}
inline Result RC_NGX_CONV VtblGetI(const Parameter* p, const char* n, int32_t* v) {
    return p->vtbl->GetI(p, n, v);
}

struct Loader {
    void* module{};
    PFN_GetFeatureInstanceExtensionRequirements get_inst_exts{};
    PFN_GetFeatureDeviceExtensionRequirements get_dev_exts{};
    PFN_GetFeatureRequirements get_feature_reqs{};
    PFN_InitProjectIdExt init_project_id_ext{};
    PFN_InitWithProjectId init_with_project_id{};
    PFN_GetCapabilityParameters get_cap_params{};
    PFN_AllocateParameters alloc_params{};
    PFN_DestroyParameters destroy_params{};
    PFN_CreateFeature1 create_feature1{};
    PFN_EvaluateFeature evaluate_feature{};
    PFN_ReleaseFeature release_feature{};
    PFN_Shutdown1 shutdown1{};
    PFN_ParamSetUI param_set_ui{};
    PFN_ParamSetI param_set_i{};
    PFN_ParamSetF param_set_f{};
    PFN_ParamSetVoidPtr param_set_ptr{};
    PFN_ParamGetI param_get_i{};

    template <typename T>
    T Sym(const char* name) const {
#ifdef _WIN32
        return reinterpret_cast<T>(GetProcAddress(static_cast<HMODULE>(module), name));
#else
        return reinterpret_cast<T>(dlsym(module, name));
#endif
    }

    bool Open(std::string* out_err = nullptr) {
        if (module) {
            return true;
        }
#ifdef _WIN32
        // Query NVIDIA NGXCore registry path first, then fall back to standard search path.
        HKEY key = nullptr;
        wchar_t path_buf[MAX_PATH]{};
        DWORD buf_bytes = sizeof(path_buf);
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                          L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore", 0, KEY_READ,
                          &key) == ERROR_SUCCESS) {
            if (RegQueryValueExW(key, L"FullPath", nullptr, nullptr,
                                 reinterpret_cast<LPBYTE>(path_buf),
                                 &buf_bytes) == ERROR_SUCCESS &&
                path_buf[0] != L'\0') {
                std::wstring full = path_buf;
                if (full.back() != L'\\' && full.back() != L'/') {
                    full += L'\\';
                }
                full += L"_nvngx.dll";
                module = LoadLibraryW(full.c_str());
            }
            RegCloseKey(key);
        }
        if (!module) {
            module = LoadLibraryW(L"_nvngx.dll");
        }
        if (!module && out_err) {
            *out_err = "Could not load _nvngx.dll (NVIDIA driver with NGX not found)";
        }
#else
        module = dlopen("libnvidia-ngx.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!module && out_err) {
            const char* err = dlerror();
            *out_err = err ? err : "Could not load libnvidia-ngx.so.1";
        }
#endif
        if (!module) {
            return false;
        }

        get_inst_exts =
            Sym<PFN_GetFeatureInstanceExtensionRequirements>(
                "NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements");
        get_dev_exts =
            Sym<PFN_GetFeatureDeviceExtensionRequirements>(
                "NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements");
        get_feature_reqs =
            Sym<PFN_GetFeatureRequirements>("NVSDK_NGX_VULKAN_GetFeatureRequirements");
        init_project_id_ext =
            Sym<PFN_InitProjectIdExt>("NVSDK_NGX_VULKAN_Init_ProjectID_Ext");
        init_with_project_id =
            Sym<PFN_InitWithProjectId>("NVSDK_NGX_VULKAN_Init_with_ProjectID");
        get_cap_params =
            Sym<PFN_GetCapabilityParameters>("NVSDK_NGX_VULKAN_GetCapabilityParameters");
        alloc_params = Sym<PFN_AllocateParameters>("NVSDK_NGX_VULKAN_AllocateParameters");
        destroy_params = Sym<PFN_DestroyParameters>("NVSDK_NGX_VULKAN_DestroyParameters");
        create_feature1 = Sym<PFN_CreateFeature1>("NVSDK_NGX_VULKAN_CreateFeature1");
        evaluate_feature = Sym<PFN_EvaluateFeature>("NVSDK_NGX_VULKAN_EvaluateFeature");
        release_feature = Sym<PFN_ReleaseFeature>("NVSDK_NGX_VULKAN_ReleaseFeature");
        shutdown1 = Sym<PFN_Shutdown1>("NVSDK_NGX_VULKAN_Shutdown1");

        param_set_ui = Sym<PFN_ParamSetUI>("NVSDK_NGX_Parameter_SetUI");
        param_set_i = Sym<PFN_ParamSetI>("NVSDK_NGX_Parameter_SetI");
        param_set_f = Sym<PFN_ParamSetF>("NVSDK_NGX_Parameter_SetF");
        param_set_ptr = Sym<PFN_ParamSetVoidPtr>("NVSDK_NGX_Parameter_SetVoidPointer");
        param_get_i = Sym<PFN_ParamGetI>("NVSDK_NGX_Parameter_GetI");

        std::string missing;
        auto check = [&missing](bool ok, const char* name) {
            if (!ok) {
                if (!missing.empty()) missing += ", ";
                missing += name;
            }
        };
        check(get_inst_exts != nullptr, "GetFeatureInstanceExtensionRequirements");
        check(get_dev_exts != nullptr, "GetFeatureDeviceExtensionRequirements");
        check(get_feature_reqs != nullptr, "GetFeatureRequirements");
        check(init_project_id_ext != nullptr || init_with_project_id != nullptr,
              "Init_ProjectID_Ext/Init_with_ProjectID");
        check(get_cap_params != nullptr, "GetCapabilityParameters");
        check(alloc_params != nullptr, "AllocateParameters");
        check(destroy_params != nullptr, "DestroyParameters");
        check(create_feature1 != nullptr, "CreateFeature1");
        check(evaluate_feature != nullptr, "EvaluateFeature");
        check(release_feature != nullptr, "ReleaseFeature");
        check(shutdown1 != nullptr, "Shutdown1");
        if (!missing.empty()) {
            if (out_err) {
                *out_err = "NGX runtime is missing NVSDK_NGX_VULKAN_* exports: " + missing;
            }
            Close();
            return false;
        }
        // Standard _nvngx.dll does not export C parameter helpers; use ABI-verified vtable calls.
        if (!param_set_ui) param_set_ui = &VtblSetUI;
        if (!param_set_i) param_set_i = &VtblSetI;
        if (!param_set_f) param_set_f = &VtblSetF;
        if (!param_set_ptr) param_set_ptr = &VtblSetVoidPtr;
        if (!param_get_i) param_get_i = &VtblGetI;
        return true;
    }

    void Close() {
        if (module) {
#ifdef _WIN32
            FreeLibrary(static_cast<HMODULE>(module));
#else
            dlclose(module);
#endif
            module = nullptr;
        }
    }
};

inline bool Succeeded(Result r) noexcept {
    return (r & 0xFFF00000u) != 0xBAD00000u;
}

} // namespace rc_ngx

#endif /* RC_NGX_LOADER_H */
