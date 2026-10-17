#include "common/types.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "sdl_window.h"

namespace ImGui::Core {
void Shutdown(const vk::Device&) {}
void Initialize(const Vulkan::Instance&, const Frontend::WindowSDL&, u32, vk::Format, const vk::AllocationCallbacks*) {}
void OnSurfaceFormatChange(vk::Format) {}
bool MustKeepDrawing() { return false; }
namespace TextureManager {
void Submit() {}
}
} // namespace ImGui::Core
