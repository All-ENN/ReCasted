// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/renderer_vulkan/vk_upscaler_plugin.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "common/logging/log.h"
#include "core/emulator_settings.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace Vulkan {
namespace {

void PluginLogCallbackImpl(const char* tag, int32_t level, const char* message) {
    const char* text = message ? message : "";
    switch (level) {
    case RC_UPSCALER_LOG_ERROR:
        LOG_ERROR(Render_Vulkan, "[{}] {}", tag, text);
        std::fprintf(stderr, "[%s] ERROR: %s\n", tag, text);
        std::fflush(stderr);
        break;
    case RC_UPSCALER_LOG_WARNING:
        LOG_WARNING(Render_Vulkan, "[{}] {}", tag, text);
        std::fprintf(stderr, "[%s] WARN: %s\n", tag, text);
        std::fflush(stderr);
        break;
    default:
        LOG_INFO(Render_Vulkan, "[{}] {}", tag, text);
        std::fprintf(stderr, "[%s] %s\n", tag, text);
        std::fflush(stderr);
        break;
    }
}

void PluginLogCallback(int32_t level, const char* message) {
    PluginLogCallbackImpl("UpscalerPlugin", level, message);
}

void FgPluginLogCallback(int32_t level, const char* message) {
    PluginLogCallbackImpl("FgPlugin", level, message);
}

#ifdef _WIN32
std::wstring Utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
    if (needed <= 1) {
        return {};
    }
    std::wstring wide(static_cast<size_t>(needed - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, wide.data(), needed);
    return wide;
}
#endif

} // namespace

UpscalerPlugin& UpscalerPlugin::Instance() {
    static UpscalerPlugin instance(false);
    return instance;
}

UpscalerPlugin& UpscalerPlugin::FgInstance() {
    static UpscalerPlugin instance(true);
    return instance;
}

UpscalerPlugin* UpscalerPlugin::ActiveFg() {
    auto& fg = FgInstance();
    if (fg.IsActive() && fg.SupportsFrameGen()) {
        return &fg;
    }
    auto& sr = Instance();
    if (sr.IsActive() && sr.SupportsFrameGen()) {
        return &sr;
    }
    return nullptr;
}

UpscalerPlugin::~UpscalerPlugin() {
    Shutdown();
}

void UpscalerPlugin::Disable(const std::string& reason) {
    if (!failed_) {
        const char* tag = is_fg_slot_ ? "FgPlugin" : "UpscalerPlugin";
        LOG_WARNING(Render_Vulkan, "[{}] Disabled: {}", tag, reason);
        std::fprintf(stderr, "[%s] Disabled: %s\n", tag, reason.c_str());
        std::fflush(stderr);
    }
    failed_ = true;
}

void UpscalerPlugin::UnloadLibrary() {
    if (module_) {
#ifdef _WIN32
        FreeLibrary(static_cast<HMODULE>(module_));
#else
        dlclose(module_);
#endif
        module_ = nullptr;
    }
    api_ = {};
    caps_ = {};
    loaded_ = false;
}

bool UpscalerPlugin::EnsureLoaded() {
    if (attempted_) {
        return IsLoaded();
    }
    attempted_ = true;
    path_ = is_fg_slot_ ? EmulatorSettings.GetFgPluginPath()
                        : EmulatorSettings.GetUpscalerPluginPath();
    if (path_.empty()) {
        return false;
    }

#ifdef _WIN32
    const std::wstring wpath = Utf8ToWide(path_);
    if (wpath.empty()) {
        Disable("invalid UTF-8 plugin path");
        return false;
    }
    HMODULE mod = LoadLibraryW(wpath.c_str());
    if (!mod) {
        Disable("LoadLibraryW failed for '" + path_ + "' (err=" +
                std::to_string(GetLastError()) + ")");
        return false;
    }
    auto get_api =
        reinterpret_cast<PFN_RC_UpscalerGetApi>(GetProcAddress(mod, RC_UPSCALER_PLUGIN_ENTRY_NAME));
    module_ = mod;
#else
    void* mod = dlopen(path_.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!mod) {
        const char* err = dlerror();
        Disable("dlopen failed for '" + path_ + "': " + (err ? err : "unknown error"));
        return false;
    }
    auto get_api =
        reinterpret_cast<PFN_RC_UpscalerGetApi>(dlsym(mod, RC_UPSCALER_PLUGIN_ENTRY_NAME));
    module_ = mod;
#endif

    if (!get_api) {
        Disable("missing export '" + std::string(RC_UPSCALER_PLUGIN_ENTRY_NAME) + "' in '" +
                path_ + "'");
        UnloadLibrary();
        return false;
    }

    RcUpscalerApi api{};
    api.struct_size = sizeof(api);
    if (!get_api(RC_UPSCALER_PLUGIN_ABI_VERSION, &api)) {
        Disable("RC_UpscalerGetApi rejected ABI version " +
                std::to_string(RC_UPSCALER_PLUGIN_ABI_VERSION));
        UnloadLibrary();
        return false;
    }
    if (api.abi_version != RC_UPSCALER_PLUGIN_ABI_VERSION) {
        Disable("ABI mismatch: plugin=" + std::to_string(api.abi_version) +
                " host=" + std::to_string(RC_UPSCALER_PLUGIN_ABI_VERSION));
        UnloadLibrary();
        return false;
    }
    if (!api.get_caps || !api.init || !api.create_context || !api.dispatch ||
        !api.destroy_context || !api.shutdown) {
        Disable("plugin is missing required API callbacks");
        UnloadLibrary();
        return false;
    }

    api_ = api;
    if (api_.set_logger) {
        api_.set_logger(is_fg_slot_ ? &FgPluginLogCallback : &PluginLogCallback);
    }

    caps_ = {};
    caps_.struct_size = sizeof(caps_);
    if (!api_.get_caps(&caps_)) {
        Disable("get_caps failed");
        UnloadLibrary();
        return false;
    }

    loaded_ = true;
    const char* tag = is_fg_slot_ ? "FgPlugin" : "UpscalerPlugin";
    LOG_INFO(Render_Vulkan, "[{}] Loaded '{}' (vendor='{}', path='{}', caps={:#x})", tag, Name(),
             caps_.vendor ? caps_.vendor : "Unknown", path_, caps_.flags);
    std::fprintf(stderr, "[%s] Loaded '%s' (%s) from %s (caps=0x%x)\n", tag, Name(),
                 caps_.vendor ? caps_.vendor : "Unknown", path_.c_str(), caps_.flags);
    std::fflush(stderr);
    return true;
}

std::vector<const char*> UpscalerPlugin::QueryInstanceExtensions() {
    std::vector<const char*> result;
    if (!EnsureLoaded() || !api_.query_instance_extensions) {
        return result;
    }
    RcUpscalerRequirements reqs{};
    reqs.struct_size = sizeof(reqs);
    if (!api_.query_instance_extensions(&reqs)) {
        Disable("query_instance_extensions returned 0");
        return result;
    }
    if (reqs.extension_count > 0 && reqs.extensions) {
        result.reserve(reqs.extension_count);
        for (uint32_t i = 0; i < reqs.extension_count; ++i) {
            if (reqs.extensions[i] && reqs.extensions[i][0] != '\0') {
                result.push_back(reqs.extensions[i]);
            }
        }
    }
    return result;
}

std::vector<const char*> UpscalerPlugin::QueryDeviceExtensions(
    vk::Instance instance, vk::PhysicalDevice physical,
    std::span<const std::string> available_extensions) {
    std::vector<const char*> result;
    if (!IsLoaded() || !api_.query_device_extensions) {
        return result;
    }
    RcUpscalerRequirements reqs{};
    reqs.struct_size = sizeof(reqs);
    if (!api_.query_device_extensions(static_cast<VkInstance>(instance),
                                      static_cast<VkPhysicalDevice>(physical), &reqs)) {
        Disable("query_device_extensions returned 0 (unsupported GPU/driver)");
        return result;
    }
    if (reqs.extension_count > 0 && reqs.extensions) {
        for (uint32_t i = 0; i < reqs.extension_count; ++i) {
            const char* ext = reqs.extensions[i];
            if (!ext || ext[0] == '\0') {
                continue;
            }
            const bool found = std::any_of(available_extensions.begin(), available_extensions.end(),
                                           [ext](const std::string& avail) {
                                               return avail == ext;
                                           });
            if (!found) {
                Disable(std::string("required device extension unavailable: ") + ext);
                return {};
            }
            result.push_back(ext);
        }
    }
    return result;
}

bool UpscalerPlugin::Initialize(vk::Instance instance, vk::PhysicalDevice physical,
                                vk::Device device, PFN_vkGetInstanceProcAddr get_instance_proc,
                                PFN_vkGetDeviceProcAddr get_device_proc,
                                u32 graphics_queue_family) {
    if (!IsLoaded()) {
        return false;
    }
    if (initialized_) {
        return true;
    }
    if (!api_.init(static_cast<VkInstance>(instance), static_cast<VkPhysicalDevice>(physical),
                   static_cast<VkDevice>(device), get_instance_proc, get_device_proc,
                   graphics_queue_family)) {
        Disable("init failed");
        return false;
    }
    initialized_ = true;
    const char* tag = is_fg_slot_ ? "FgPlugin" : "UpscalerPlugin";
    LOG_INFO(Render_Vulkan, "[{}] Initialized '{}' successfully", tag, Name());
    std::fprintf(stderr, "[%s] Initialized '%s'\n", tag, Name());
    std::fflush(stderr);
    return true;
}

bool UpscalerPlugin::CreateContext(vk::CommandBuffer cmd, const RcUpscalerCreateDesc& desc) {
    if (!IsActive()) {
        return false;
    }
    if (!api_.create_context(static_cast<VkCommandBuffer>(cmd), &desc)) {
        Disable("create_context failed");
        return false;
    }
    context_created_ = true;
    return true;
}

bool UpscalerPlugin::Dispatch(const RcUpscalerFrame& frame) {
    if (!IsActive() || !context_created_) {
        return false;
    }
    if (!api_.dispatch(&frame)) {
        LOG_ERROR(Render_Vulkan, "[UpscalerPlugin] dispatch failed");
        return false;
    }
    return true;
}

void UpscalerPlugin::DestroyContext() {
    if (context_created_ && api_.destroy_context) {
        api_.destroy_context();
    }
    context_created_ = false;
}

bool UpscalerPlugin::FgCreateContext(vk::CommandBuffer cmd, const RcUpscalerFgCreateDesc& desc) {
    if (!IsActive() || !SupportsFrameGen()) {
        return false;
    }
    if (!api_.fg_create_context(static_cast<VkCommandBuffer>(cmd), &desc)) {
        fg_failed_ = true;
        LOG_WARNING(Render_Vulkan, "[UpscalerPlugin] fg_create_context failed; FG disabled");
        std::fprintf(stderr, "[UpscalerPlugin] WARN: fg_create_context failed; FG disabled\n");
        std::fflush(stderr);
        return false;
    }
    fg_context_created_ = true;
    return true;
}

bool UpscalerPlugin::FgDispatch(const RcUpscalerFgFrame& frame) {
    if (!IsActive() || !fg_context_created_ || fg_failed_) {
        return false;
    }
    if (!api_.fg_dispatch(&frame)) {
        LOG_ERROR(Render_Vulkan, "[UpscalerPlugin] fg_dispatch failed");
        return false;
    }
    return true;
}

void UpscalerPlugin::FgDestroyContext() {
    if (fg_context_created_ && api_.fg_destroy_context) {
        api_.fg_destroy_context();
    }
    fg_context_created_ = false;
}

void UpscalerPlugin::Shutdown() {
    if (fg_context_created_) {
        FgDestroyContext();
    }
    if (context_created_) {
        DestroyContext();
    }
    if (initialized_ && api_.shutdown) {
        api_.shutdown();
    }
    initialized_ = false;
    fg_failed_ = false;
    UnloadLibrary();
}

} // namespace Vulkan
