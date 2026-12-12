#pragma once

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Frontend { class WindowSDL; }
namespace Vulkan { class Instance; }

namespace ImGui::Core {
void Shutdown(const vk::Device&);
void Initialize(const Vulkan::Instance&, const Frontend::WindowSDL&, u32, vk::Format, const vk::AllocationCallbacks* = nullptr);
void OnResize(u32 width, u32 height);
void OnSurfaceFormatChange(vk::Format);
void DrawFrame(bool is_reusing_frame, const vk::CommandBuffer& cmdbuf,
               const vk::ImageView& image_view, const vk::Extent2D& extent);
bool MustKeepDrawing();
}
