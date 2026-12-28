// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <deque>
#include <condition_variable>
#include <mutex>
#include <queue>
#include <vector>

#include "core/libraries/videoout/buffer.h"
#include "video_core/renderer_vulkan/host_passes/fsr_pass.h"
#include "video_core/renderer_vulkan/host_passes/pp_pass.h"
#include "video_core/renderer_vulkan/host_passes/smaa_pass.h"
#include "video_core/renderer_vulkan/vk_fsr3_pass.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_swapchain.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Frontend {
class WindowSDL;
}

namespace AmdGpu {
struct Liverpool;
}

namespace Vulkan {

struct Frame {
    u32 width;
    u32 height;
    VmaAllocation allocation;
    vk::Image image;
    vk::ImageView image_view;
    VmaAllocation interp_allocation{};
    vk::Image interp_image{};
    vk::ImageView interp_image_view{};
    vk::Format interp_format{vk::Format::eUndefined};
    VmaAllocation hudless_allocation{};
    vk::Image hudless_image{};
    vk::ImageView hudless_image_view{};
    bool has_interp{false};
    float fg_frame_delta_ms{16.667f};
    vk::Fence present_done;
    vk::Semaphore ready_semaphore;
    u64 ready_tick;
    bool is_hdr{false};
    u8 id{};
};

enum SchedulerType {
    Draw,
    Present,
    CpuFlip,
};

class Rasterizer;

class Presenter {
public:
    Presenter(Frontend::WindowSDL& window, AmdGpu::Liverpool* liverpool);
    ~Presenter();

    HostPasses::PostProcessingPass::Settings& GetPPSettingsRef() {
        return pp_settings;
    }

    HostPasses::FsrPass::Settings& GetFsrSettingsRef() {
        return fsr_settings;
    }

    HostPasses::SmaaPass::Settings& GetSmaaSettingsRef() {
        return smaa_settings;
    }

    Frontend::WindowSDL& GetWindow() const {
        return window;
    }

    Rasterizer& GetRasterizer() const {
        return *rasterizer.get();
    }

    VideoCore::TextureCache& GetTextureCache() const {
        return texture_cache;
    }

    bool IsHDRSupported() const {
        return swapchain.HasHDR();
    }

    void SetHDR(bool enable) {
        if (!IsHDRSupported()) {
            return;
        }
        swapchain.SetHDR(enable);
        pp_settings.hdr = enable ? 1 : 0;
    }

    VideoCore::Image& RegisterVideoOutSurface(
        const Libraries::VideoOut::BufferAttributeGroup& attribute, VAddr cpu_address) {
        vo_buffers_addr.emplace_back(cpu_address);
        auto desc = VideoCore::TextureCache::ImageDesc{attribute, cpu_address};
        const auto image_id = texture_cache.FindImage(desc);
        auto& image = texture_cache.GetImage(image_id);
        image.usage.vo_surface = 1u;
        return image;
    }

    bool IsVideoOutSurface(const AmdGpu::ColorBuffer& color_buffer) const;

    Frame* PrepareFrame(const Libraries::VideoOut::BufferAttributeGroup& attribute,
                        VAddr cpu_address);
    Frame* PrepareFrameImpl(const Libraries::VideoOut::BufferAttributeGroup& attribute,
                            VAddr cpu_address);

    Frame* PrepareBlankFrame(bool present_thread);
    Frame* PrepareBlankFrameImpl(bool present_thread);

    void Present(Frame* frame, bool is_reusing_frame = false, bool is_game_frame = true);
    void WaitRendered(const Frame* frame);
    Frame* PrepareLastFrame();

private:
    template <typename Fn>
    Frame* DispatchCachePrepare(Fn&& fn);
    Frame* GetRenderFrame();
    void RecreateFrame(Frame* frame, u32 width, u32 height);
    void SetExpectedGameSize(s32 width, s32 height);
    void PresentSingleImage(vk::Image src_image, u32 src_w, u32 src_h, Frame* frame,
                            bool is_reusing_frame, bool wait_frame_ready, bool signal_present_done);

private:
    float expected_ratio{1920.0 / 1080.0f};
    u32 expected_frame_width{1920};
    u32 expected_frame_height{1080};
    Fsr3::FgConfig fg_config_{};
    bool fg_pace_enabled_{false};
    bool fg_pacing_initialized_{false};
    std::chrono::steady_clock::time_point fg_prev_entry_time_{};
    std::chrono::steady_clock::time_point fg_last_real_present_time_{};
    double fg_smoothed_period_us_{16666.7};

    Frontend::WindowSDL& window;
    Instance instance;
    HostPasses::FsrPass fsr_pass;
    HostPasses::FsrPass::Settings fsr_settings{};
    HostPasses::SmaaPass smaa_pass;
    HostPasses::SmaaPass::Settings smaa_settings{};
    HostPasses::PostProcessingPass::Settings pp_settings{};
    HostPasses::PostProcessingPass pp_pass;
    std::mutex passes_mutex;
    AmdGpu::Liverpool* liverpool;
    Scheduler draw_scheduler;
    std::deque<u64> recent_frame_ticks;
    Scheduler present_scheduler;
    Scheduler flip_scheduler;
    Swapchain swapchain;
    Runtime runtime;
    std::unique_ptr<Rasterizer> rasterizer;
    VideoCore::TextureCache& texture_cache;
    vk::UniqueCommandPool command_pool;
    std::vector<Frame> present_frames;
    std::queue<Frame*> free_queue;
    Frame* last_submit_frame;
    std::mutex free_mutex;
    std::condition_variable free_cv;
    std::condition_variable_any frame_cv;
    std::vector<VAddr> vo_buffers_addr;
};

} // namespace Vulkan
