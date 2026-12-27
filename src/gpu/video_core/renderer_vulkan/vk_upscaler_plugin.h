// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>
#include <string>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

#include <rc_upscaler_plugin.h>

namespace Vulkan {

/// Process-wide loader for optional external C-ABI Vulkan upscaler/FG plugins
/// (RC_UPSCALER_PLUGIN and RC_FG_PLUGIN).
class UpscalerPlugin {
public:
    static UpscalerPlugin& Instance();
    static UpscalerPlugin& FgInstance();
    /// Returns the active plugin providing Frame Generation (RC_FG_PLUGIN takes priority over SR).
    static UpscalerPlugin* ActiveFg();

    UpscalerPlugin(const UpscalerPlugin&) = delete;
    UpscalerPlugin& operator=(const UpscalerPlugin&) = delete;

    /// Loads the plugin from RC_UPSCALER_PLUGIN if not yet attempted.
    bool EnsureLoaded();

    /// Queries optional instance extensions before vkCreateInstance.
    [[nodiscard]] std::vector<const char*> QueryInstanceExtensions();

    /// Queries optional device extensions before vkCreateDevice. Disables plugin on failure.
    [[nodiscard]] std::vector<const char*> QueryDeviceExtensions(
        vk::Instance instance, vk::PhysicalDevice physical,
        std::span<const std::string> available_extensions);

    /// Initializes the plugin after vkCreateDevice.
    bool Initialize(vk::Instance instance, vk::PhysicalDevice physical, vk::Device device,
                    PFN_vkGetInstanceProcAddr get_instance_proc,
                    PFN_vkGetDeviceProcAddr get_device_proc, u32 graphics_queue_family);

    /// Creates/recreates the upscaler context for the given dimensions and flags.
    bool CreateContext(vk::CommandBuffer cmd, const RcUpscalerCreateDesc& desc);

    /// Records one upscale dispatch into frame.cmd.
    bool Dispatch(const RcUpscalerFrame& frame);

    /// Destroys the active upscaler context (caller ensures GPU idle).
    void DestroyContext();

    /// Creates/recreates optional Frame Generation context.
    bool FgCreateContext(vk::CommandBuffer cmd, const RcUpscalerFgCreateDesc& desc);

    /// Records one optional Frame Generation dispatch.
    bool FgDispatch(const RcUpscalerFgFrame& frame);

    /// Destroys optional Frame Generation context.
    void FgDestroyContext();

    /// Shuts down plugin state and unloads the dynamic library.
    void Shutdown();

    /// Marks the plugin as disabled with a warning message.
    void Disable(const std::string& reason);

    [[nodiscard]] bool IsLoaded() const noexcept {
        return loaded_ && !failed_;
    }

    [[nodiscard]] bool IsActive() const noexcept {
        return initialized_ && !failed_;
    }

    [[nodiscard]] bool HasContext() const noexcept {
        return context_created_ && !failed_;
    }

    [[nodiscard]] bool HasFgContext() const noexcept {
        return fg_context_created_ && !fg_failed_ && !failed_;
    }

    [[nodiscard]] bool SupportsFrameGen() const noexcept {
        return (caps_.flags & RC_UPSCALER_CAP_SUPPORTS_FRAME_GEN) != 0 &&
               api_.fg_create_context && api_.fg_dispatch && api_.fg_destroy_context &&
               !fg_failed_;
    }

    [[nodiscard]] const RcUpscalerCaps& Caps() const noexcept {
        return caps_;
    }

    [[nodiscard]] bool WantsReactiveMask() const noexcept {
        return (caps_.flags & RC_UPSCALER_CAP_WANTS_REACTIVE_MASK) != 0;
    }

    [[nodiscard]] bool NeedsRgba16fIo() const noexcept {
        return (caps_.flags & RC_UPSCALER_CAP_NEEDS_RGBA16F_IO) != 0;
    }

    [[nodiscard]] bool SupportsSharpening() const noexcept {
        return (caps_.flags & RC_UPSCALER_CAP_SUPPORTS_SHARPENING) != 0;
    }

    [[nodiscard]] bool SupportsDebugView() const noexcept {
        return (caps_.flags & RC_UPSCALER_CAP_SUPPORTS_DEBUG_VIEW) != 0;
    }

    [[nodiscard]] const std::string& Path() const noexcept {
        return path_;
    }

    [[nodiscard]] const char* Name() const noexcept {
        return caps_.name ? caps_.name : "Unknown";
    }

private:
    explicit UpscalerPlugin(bool is_fg_slot = false) : is_fg_slot_(is_fg_slot) {}
    ~UpscalerPlugin();

    void UnloadLibrary();

    void* module_{nullptr};
    RcUpscalerApi api_{};
    RcUpscalerCaps caps_{};
    std::string path_;
    bool is_fg_slot_{false};
    bool attempted_{false};
    bool loaded_{false};
    bool initialized_{false};
    bool context_created_{false};
    bool fg_context_created_{false};
    bool fg_failed_{false};
    bool failed_{false};
};

} // namespace Vulkan
