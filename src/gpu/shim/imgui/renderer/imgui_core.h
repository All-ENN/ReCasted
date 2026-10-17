#pragma once

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Frontend { class WindowSDL; }
namespace Vulkan { class Instance; }

namespace ImGui::Core {
void Shutdown(const vk::Device&);
void Initialize(const Vulkan::Instance&, const Frontend::WindowSDL&, u32, vk::Format, const vk::AllocationCallbacks* = nullptr);
void OnSurfaceFormatChange(vk::Format);
bool MustKeepDrawing();
}
