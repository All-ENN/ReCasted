// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/debug.h"
#include "common/elf_info.h"
#include "common/io_file.h"
#include "common/path_util.h"
#include "common/rdtsc.h"
#include "common/singleton.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "sdl_window.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/perf_stats.h"
#include "video_core/precompile/precompile_splash.h"
#include "video_core/renderdoc.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#include "video_core/renderer_vulkan/vk_presenter.h"
#include "video_core/renderer_vulkan/vk_upscaler_plugin.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/texture_cache/image.h"
#include "imgui_core.h"
#include "imgui/perf_overlay.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <csetjmp>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <memory>
#include <span>
#include <sstream>
#include <system_error>
#include <thread>
#include <vector>
#include <vk_mem_alloc.h>

namespace Vulkan {

bool CanBlitToSwapchain(const vk::PhysicalDevice physical_device, vk::Format format) {
    const vk::FormatProperties props{physical_device.getFormatProperties(format)};
    return static_cast<bool>(props.optimalTilingFeatures & vk::FormatFeatureFlagBits::eBlitDst);
}

[[nodiscard]] vk::ImageSubresourceLayers MakeImageSubresourceLayers() {
    return vk::ImageSubresourceLayers{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .mipLevel = 0,
        .baseArrayLayer = 0,
        .layerCount = 1,
    };
}

[[nodiscard]] vk::ImageBlit MakeImageBlit(s32 frame_width, s32 frame_height, s32 dst_width,
                                          s32 dst_height, s32 offset_x, s32 offset_y) {
    return vk::ImageBlit{
        .srcSubresource = MakeImageSubresourceLayers(),
        .srcOffsets =
            std::array{
                vk::Offset3D{
                    .x = 0,
                    .y = 0,
                    .z = 0,
                },
                vk::Offset3D{
                    .x = frame_width,
                    .y = frame_height,
                    .z = 1,
                },
            },
        .dstSubresource = MakeImageSubresourceLayers(),
        .dstOffsets =
            std::array{
                vk::Offset3D{
                    .x = offset_x,
                    .y = offset_y,
                    .z = 0,
                },
                vk::Offset3D{
                    .x = offset_x + dst_width,
                    .y = offset_y + dst_height,
                    .z = 1,
                },
            },
    };
}

[[nodiscard]] vk::ImageBlit MakeImageBlitStretch(s32 frame_width, s32 frame_height,
                                                 s32 swapchain_width, s32 swapchain_height) {
    return MakeImageBlit(frame_width, frame_height, swapchain_width, swapchain_height, 0, 0);
}

static vk::Rect2D FitImage(s32 frame_width, s32 frame_height, s32 swapchain_width,
                           s32 swapchain_height) {
    float frame_aspect = static_cast<float>(frame_width) / frame_height;
    float swapchain_aspect = static_cast<float>(swapchain_width) / swapchain_height;

    u32 dst_width = swapchain_width;
    u32 dst_height = swapchain_height;

    if (frame_aspect > swapchain_aspect) {
        dst_height = static_cast<s32>(swapchain_width / frame_aspect);
    } else {
        dst_width = static_cast<s32>(swapchain_height * frame_aspect);
    }

    const s32 offset_x = (swapchain_width - dst_width) / 2;
    const s32 offset_y = (swapchain_height - dst_height) / 2;

    return vk::Rect2D{{offset_x, offset_y}, {dst_width, dst_height}};
}

[[nodiscard]] vk::ImageBlit MakeImageBlitFit(s32 frame_width, s32 frame_height, s32 swapchain_width,
                                             s32 swapchain_height) {
    const auto& dst_rect = FitImage(frame_width, frame_height, swapchain_width, swapchain_height);

    return MakeImageBlit(frame_width, frame_height, dst_rect.extent.width, dst_rect.extent.height,
                         dst_rect.offset.x, dst_rect.offset.y);
}

// bbport: screenshot capture and ImGui overlays removed; the port presents directly.

Presenter::Presenter(Frontend::WindowSDL& window_, AmdGpu::Liverpool* liverpool_)
    : window{window_}, liverpool{liverpool_},
      instance{window, EmulatorSettings.GetGpuId(), EmulatorSettings.IsVkValidationEnabled(),
               EmulatorSettings.IsVkCrashDiagnosticEnabled()},
      draw_scheduler{instance, EmulatorSettings.IsVkBackendEnabled()}, present_scheduler{instance},
      flip_scheduler{instance}, swapchain{instance, window}, runtime{instance, draw_scheduler},
      rasterizer{std::make_unique<Rasterizer>(instance, draw_scheduler, runtime, liverpool)},
      texture_cache{rasterizer->GetTextureCache()} {
    const u32 num_images = swapchain.GetImageCount();
    const vk::Device device = instance.GetDevice();

    // Create presentation frames.
    present_frames.resize(num_images);
    for (u32 i = 0; i < num_images; i++) {
        Frame& frame = present_frames[i];
        frame.id = i;
        auto fence = Check<"create present done fence">(
            device.createFence({.flags = vk::FenceCreateFlagBits::eSignaled}));
        frame.present_done = fence;
        free_queue.push(&frame);
    }

    fsr_settings.enable = EmulatorSettings.IsFsrEnabled();
    const bool has_explicit_rcas = std::getenv("RC_RCAS") || std::getenv("BB_RCAS");
    const bool temporal_upscaler_active =
        EmulatorSettings.IsFsr3Enabled() || UpscalerPlugin::Instance().IsActive();
    fsr_settings.use_rcas = (temporal_upscaler_active && !has_explicit_rcas)
                                ? false
                                : EmulatorSettings.IsRcasEnabled();
    fsr_settings.rcas_attenuation =
        static_cast<float>(EmulatorSettings.GetRcasAttenuation() / 1000.f);

    if (EmulatorSettings.IsFsr3FgEnabled()) {
        const bool plugin_active = UpscalerPlugin::Instance().IsActive();
        UpscalerPlugin* active_fg = UpscalerPlugin::ActiveFg();
        const bool plugin_fg = active_fg != nullptr;
        const bool has_pass = static_cast<bool>(rasterizer && rasterizer->GetFsr3Pass());
        const bool fsr3_fg_ok =
            has_pass && (EmulatorSettings.IsFsr3Enabled() || plugin_active);
        if (!plugin_fg && !fsr3_fg_ok) {
            LOG_WARNING(Render_Vulkan,
                        "RC_FSR3_FG=1 requires RC_FSR3=1 or an active upscaler plugin and a "
                        "supported GPU; Frame Generation disabled.");
            std::fprintf(stderr,
                         "[FSR3-FG] Disabled: requires RC_FSR3=1 or active upscaler plugin.\n");
            std::fflush(stderr);
        } else {
            fg_config_.enabled = true;
            fg_config_.debug_view = EmulatorSettings.IsFsr3FgDebugViewEnabled();
            fg_config_.tear_lines = EmulatorSettings.IsFsr3FgTearLinesEnabled();
            fg_pace_enabled_ = EmulatorSettings.IsFsr3FgPaceEnabled();
            rasterizer->GetFsr3Pass()->SetFrameGenEnabled(true);
            ImGui::PerfOverlay::RecordFgInfo(true, plugin_fg ? active_fg->Name() : "AMD FSR 3.1.4 FG");
            LOG_INFO(Render_Vulkan,
                     "FrameGen enabled (backend={}, pace={}, debug_view={}, tear_lines={})",
                     plugin_fg ? active_fg->Name() : "FSR3-FG", fg_pace_enabled_,
                     fg_config_.debug_view, fg_config_.tear_lines);
            std::fprintf(stderr,
                         "[FSR3-FG] Enabled (backend=%s): pace=%d debug=%d tearLines=%d "
                         "(HUD-less hook: universal VO surface)\n",
                         plugin_fg ? active_fg->Name() : "FSR3-FG",
                         fg_pace_enabled_ ? 1 : 0, fg_config_.debug_view ? 1 : 0,
                         fg_config_.tear_lines ? 1 : 0);
            std::fflush(stderr);
        }
    }

    fsr_pass.Create(device, instance.GetAllocator(), num_images);
    smaa_settings.enable = EmulatorSettings.IsSmaaEnabled();
    smaa_settings.preset = static_cast<HostPasses::SmaaPass::Preset>(EmulatorSettings.GetSmaaPreset());
    smaa_settings.threshold = EmulatorSettings.GetSmaaThreshold();
    smaa_pass.Create(device, instance.GetAllocator(), num_images);
    if (smaa_settings.enable) {
        const float eff_threshold =
            smaa_settings.threshold >= 0.0f
                ? smaa_settings.threshold
                : HostPasses::SmaaPass::DefaultThreshold(smaa_settings.preset);
        LOG_INFO(Render_Vulkan, "SMAA 1x enabled (preset={}, threshold={:.3f})",
                 HostPasses::SmaaPass::PresetName(smaa_settings.preset), eff_threshold);
        std::fprintf(stderr, "[SMAA] Enabled (preset=%s, threshold=%.3f)\n",
                     HostPasses::SmaaPass::PresetName(smaa_settings.preset), eff_threshold);
        std::fflush(stderr);
    }
    pp_pass.Create(device, swapchain.GetSurfaceFormat().format,
                   swapchain.HasHDR() ? Swapchain::SURFACE_FORMAT_HDR.format
                                      : vk::Format::eUndefined);

    std::unique_ptr<VideoCore::Precompile::PrecompileSplashLayer> splash_layer;
    VideoCore::Precompile::PrecompileProgress* active_progress = nullptr;
    const PrecompileUiHost ui_host{
        .begin_splash =
            [&](VideoCore::Precompile::PrecompileProgress& progress) {
                active_progress = &progress;
                window.SetPrecompileActive(true);
                splash_layer =
                    std::make_unique<VideoCore::Precompile::PrecompileSplashLayer>(progress);
                ImGui::Layer::AddLayer(splash_layer.get());
            },
        .pump_frame =
            [&]() {
                if (!window.IsOpen()) {
                    return false;
                }
                if (active_progress && window.ConsumePrecompileSkip()) {
                    active_progress->cancel_requested.store(true, std::memory_order_release);
                }
                if (window.GetWidth() > 0 && window.GetHeight() > 0) {
                    if (Frame* frame = PrepareBlankFrame(true)) {
                        Present(frame, false, false);
                    }
                    if (active_progress && window.ConsumePrecompileSkip()) {
                        active_progress->cancel_requested.store(true, std::memory_order_release);
                    }
                }
                return window.IsOpen();
            },
        .end_splash =
            [&]() {
                if (splash_layer) {
                    if (active_progress) {
                        active_progress->finished.store(true, std::memory_order_release);
                    }
                    ImGui::Layer::RemoveLayer(splash_layer.get());
                    // Flush one visible frame when the window is unminimized so the cleared screen
                    // presents before the first game frame; always remove synchronously afterward so
                    // layers never holds a dangling pointer if Present skipped while minimized.
                    if (window.IsOpen() && window.GetWidth() > 0 && window.GetHeight() > 0) {
                        if (Frame* frame = PrepareBlankFrame(true)) {
                            Present(frame, false, false);
                        }
                    }
                    present_scheduler.Finish();
                    ImGui::Layer::RemoveLayerNow(splash_layer.get());
                    splash_layer.reset();
                }
                window.SetPrecompileActive(false);
                active_progress = nullptr;
            },
    };
    rasterizer->GetPipelineCache().StartupAndWarmUp(ui_host);
}

Presenter::~Presenter() {
    draw_scheduler.Finish();
    present_scheduler.Finish();
    flip_scheduler.Finish();
    ImGui::Core::Shutdown(instance.GetDevice());
    Check(draw_scheduler.CommandBuffer().reset());
    Check(present_scheduler.CommandBuffer().reset());
    Check(flip_scheduler.CommandBuffer().reset());

    const vk::Device device = instance.GetDevice();
    for (auto& frame : present_frames) {
        if (frame.hudless_image_view) {
            device.destroyImageView(frame.hudless_image_view);
        }
        if (frame.hudless_image) {
            vmaDestroyImage(instance.GetAllocator(), frame.hudless_image, frame.hudless_allocation);
        }
        if (frame.interp_image_view) {
            device.destroyImageView(frame.interp_image_view);
        }
        if (frame.interp_image) {
            vmaDestroyImage(instance.GetAllocator(), frame.interp_image, frame.interp_allocation);
        }
        vmaDestroyImage(instance.GetAllocator(), frame.image, frame.allocation);
        device.destroyImageView(frame.image_view);
        device.destroyFence(frame.present_done);
    }
}

bool Presenter::IsVideoOutSurface(const AmdGpu::ColorBuffer& color_buffer) const {
    return std::ranges::find(vo_buffers_addr, color_buffer.Address()) != vo_buffers_addr.cend();
}

void Presenter::RecreateFrame(Frame* frame, u32 width, u32 height) {
    const vk::Device device = instance.GetDevice();
    if (frame->image_view) {
        device.destroyImageView(frame->image_view);
    }
    if (frame->image) {
        vmaDestroyImage(instance.GetAllocator(), frame->image, frame->allocation);
    }

    const bool is_hdr = swapchain.GetHDR();
    const vk::Format format =
        is_hdr ? Swapchain::SURFACE_FORMAT_HDR.format : swapchain.GetSDRSurfaceFormat().format;
    const vk::ImageCreateInfo image_info = {
        .flags = vk::ImageCreateFlagBits::eMutableFormat,
        .imageType = vk::ImageType::e2D,
        .format = format,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferDst |
                 vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eSampled,
    };

    const VmaAllocationCreateInfo alloc_info = {
        .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        .requiredFlags = 0,
        .preferredFlags = 0,
        .pool = VK_NULL_HANDLE,
        .pUserData = nullptr,
    };

    VkImage unsafe_image{};
    VkImageCreateInfo unsafe_image_info = static_cast<VkImageCreateInfo>(image_info);

    VkResult result = vmaCreateImage(instance.GetAllocator(), &unsafe_image_info, &alloc_info,
                                     &unsafe_image, &frame->allocation, nullptr);
    if (result != VK_SUCCESS) [[unlikely]] {
        LOG_CRITICAL(Render_Vulkan, "Failed allocating texture with error {}",
                     vk::to_string(vk::Result{result}));
        UNREACHABLE();
    }
    frame->image = vk::Image{unsafe_image};
    SetObjectName(device, frame->image, "Frame image #{}", frame->id);

    const vk::ImageViewCreateInfo view_info = {
        .image = frame->image,
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .subresourceRange{
            .aspectMask = vk::ImageAspectFlagBits::eColor,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
    };
    auto view = Check<"create frame image view">(device.createImageView(view_info));
    frame->image_view = view;
    frame->width = width;
    frame->height = height;

    frame->is_hdr = is_hdr;
    frame->has_interp = false;

    if (frame->interp_image_view) {
        device.destroyImageView(frame->interp_image_view);
        frame->interp_image_view = nullptr;
    }
    if (frame->interp_image) {
        vmaDestroyImage(instance.GetAllocator(), frame->interp_image, frame->interp_allocation);
        frame->interp_image = nullptr;
        frame->interp_allocation = nullptr;
    }
    frame->interp_format = vk::Format::eUndefined;

    if (frame->hudless_image_view) {
        device.destroyImageView(frame->hudless_image_view);
        frame->hudless_image_view = nullptr;
    }
    if (frame->hudless_image) {
        vmaDestroyImage(instance.GetAllocator(), frame->hudless_image, frame->hudless_allocation);
        frame->hudless_image = nullptr;
        frame->hudless_allocation = nullptr;
    }

    if (fg_config_.enabled) {
        // Allocate HUD-less post-processed color target matching frame->image format/size.
        {
            VkImage raw_hl{};
            VkImageCreateInfo raw_hl_ci = static_cast<VkImageCreateInfo>(image_info);
            const VkResult hres = vmaCreateImage(instance.GetAllocator(), &raw_hl_ci, &alloc_info,
                                                 &raw_hl, &frame->hudless_allocation, nullptr);
            if (hres == VK_SUCCESS && raw_hl) {
                frame->hudless_image = vk::Image{raw_hl};
                SetObjectName(device, frame->hudless_image, "Frame hudless image #{}", frame->id);
                const vk::ImageViewCreateInfo hv_ci = {
                    .image = frame->hudless_image,
                    .viewType = vk::ImageViewType::e2D,
                    .format = format,
                    .subresourceRange =
                        {
                            .aspectMask = vk::ImageAspectFlagBits::eColor,
                            .baseMipLevel = 0,
                            .levelCount = 1,
                            .baseArrayLayer = 0,
                            .layerCount = 1,
                        },
                };
                frame->hudless_image_view =
                    Check<"create frame hudless image view">(device.createImageView(hv_ci));
            } else {
                LOG_ERROR(Render_Vulkan, "FSR3-FG failed to allocate hudless image: {}",
                          static_cast<s32>(hres));
            }
        }
        vk::Format interp_fmt = format;
        if (!Fsr3::IsFrameGenStorageFormatSupported(instance, interp_fmt)) {
            if (!is_hdr &&
                Fsr3::IsFrameGenStorageFormatSupported(instance, vk::Format::eR8G8B8A8Unorm)) {
                interp_fmt = vk::Format::eR8G8B8A8Unorm;
            } else {
                LOG_WARNING(Render_Vulkan,
                            "FSR3-FG: format {} lacks storage image support; skipping interp image",
                            vk::to_string(interp_fmt));
                interp_fmt = vk::Format::eUndefined;
            }
        }
        if (interp_fmt != vk::Format::eUndefined) {
            const vk::ImageCreateInfo interp_ci = {
                .imageType = vk::ImageType::e2D,
                .format = interp_fmt,
                .extent = {width, height, 1},
                .mipLevels = 1,
                .arrayLayers = 1,
                .samples = vk::SampleCountFlagBits::e1,
                .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled |
                         vk::ImageUsageFlagBits::eTransferSrc |
                         vk::ImageUsageFlagBits::eTransferDst |
                         vk::ImageUsageFlagBits::eColorAttachment,
            };
            VkImage raw_interp{};
            VkImageCreateInfo raw_interp_ci = static_cast<VkImageCreateInfo>(interp_ci);
            const VkResult ires =
                vmaCreateImage(instance.GetAllocator(), &raw_interp_ci, &alloc_info, &raw_interp,
                               &frame->interp_allocation, nullptr);
            if (ires == VK_SUCCESS && raw_interp) {
                frame->interp_image = vk::Image{raw_interp};
                SetObjectName(device, frame->interp_image, "Frame interp image #{}", frame->id);
                const vk::ImageViewCreateInfo iv_ci = {
                    .image = frame->interp_image,
                    .viewType = vk::ImageViewType::e2D,
                    .format = interp_fmt,
                    .subresourceRange =
                        {
                            .aspectMask = vk::ImageAspectFlagBits::eColor,
                            .baseMipLevel = 0,
                            .levelCount = 1,
                            .baseArrayLayer = 0,
                            .layerCount = 1,
                        },
                };
                frame->interp_image_view =
                    Check<"create frame interp image view">(device.createImageView(iv_ci));
                frame->interp_format = interp_fmt;
            } else {
                LOG_ERROR(Render_Vulkan, "FSR3-FG failed to allocate interp image: {}",
                          static_cast<s32>(ires));
            }
        }
    }
}

Frame* Presenter::PrepareLastFrame() {
    if (last_submit_frame == nullptr) {
        return nullptr;
    }

    Frame* frame = last_submit_frame;

    while (true) {
        vk::Result result = instance.GetDevice().waitForFences(frame->present_done, false,
                                                               std::numeric_limits<u64>::max());
        if (result == vk::Result::eSuccess) {
            break;
        }
        if (result == vk::Result::eTimeout) {
            continue;
        }
        ASSERT_MSG(result != vk::Result::eErrorDeviceLost,
                   "Device lost during waiting for a frame");
    }

    auto& scheduler = flip_scheduler;
    scheduler.EndRendering();
    const auto cmdbuf = scheduler.CommandBuffer();

    const auto frame_subresources = vk::ImageSubresourceRange{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = VK_REMAINING_ARRAY_LAYERS,
    };

    const auto pre_barrier =
        vk::ImageMemoryBarrier2{.srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentRead,
                                .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                                .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                                .newLayout = vk::ImageLayout::eGeneral,
                                .image = frame->image,
                                .subresourceRange{frame_subresources}};

    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &pre_barrier,
    });

    // Flush frame creation commands.
    frame->ready_semaphore = scheduler.GetWorkSemaphore()->Handle();
    frame->ready_tick = scheduler.CurrentTick();
    SubmitInfo info{};
    scheduler.Flush(info);
    return frame;
}

static vk::Format GetFrameViewFormat(const Libraries::VideoOut::PixelFormat format) {
    switch (format) {
    case Libraries::VideoOut::PixelFormat::A8B8G8R8Srgb:
        return vk::Format::eR8G8B8A8Srgb;
    case Libraries::VideoOut::PixelFormat::A8R8G8B8Srgb:
        return vk::Format::eB8G8R8A8Srgb;
    case Libraries::VideoOut::PixelFormat::A2R10G10B10:
    case Libraries::VideoOut::PixelFormat::A2R10G10B10Srgb:
    case Libraries::VideoOut::PixelFormat::A2R10G10B10Bt2020Pq:
        return vk::Format::eA2R10G10B10UnormPack32;
    default:
        break;
    }
    UNREACHABLE_MSG("Unknown format={}", static_cast<u32>(format));
    return {};
}

template <typename Fn>
Frame* Presenter::DispatchCachePrepare(Fn&& fn) {
    if (rasterizer && rasterizer->IsCpAsync()) {
        Frame* out = nullptr;
        if (liverpool && liverpool->OnGpuThread()) {
            rasterizer->RunOnCacheThreadSync([&] { out = fn(); },
                                             Vulkan::Rasterizer::SyncWaitSite::Presenter);
        } else {
            rasterizer->SendCacheCommandSync([&] { out = fn(); });
        }
        return out;
    }
    return fn();
}

Frame* Presenter::PrepareFrame(const Libraries::VideoOut::BufferAttributeGroup& attribute,
                               VAddr cpu_address) {
    return DispatchCachePrepare([&] { return PrepareFrameImpl(attribute, cpu_address); });
}

Frame* Presenter::PrepareFrameImpl(const Libraries::VideoOut::BufferAttributeGroup& attribute,
                                   VAddr cpu_address) {
    const u64 prep_t0 = Common::FencedRDTSC();
    auto desc = VideoCore::TextureCache::ImageDesc{attribute, cpu_address};
    const auto image_id = texture_cache.FindImage(desc);
    texture_cache.UpdateImage(image_id);
    if (fg_config_.enabled && rasterizer && rasterizer->GetFsr3Pass()) {
        rasterizer->GetFsr3Pass()->RegisterVideoOutAddress(cpu_address);
    }

    Frame* frame = GetRenderFrame();

    const auto frame_subresources = vk::ImageSubresourceRange{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = VK_REMAINING_ARRAY_LAYERS,
    };

    const auto pre_barrier = vk::ImageMemoryBarrier2{
        .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentRead,
        .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .image = frame->image,
        .subresourceRange{frame_subresources},
    };

    draw_scheduler.EndRendering();
    const auto cmdbuf = draw_scheduler.CommandBuffer();
    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &pre_barrier,
    });

    VideoCore::ImageViewInfo view_info{};
    view_info.format = GetFrameViewFormat(attribute.attrib.pixel_format);
    // Exclude alpha from output frame to avoid blending with UI.
    view_info.mapping.a = AmdGpu::CompSwizzle::One;

    auto& image = texture_cache.GetImage(image_id);
    vk::ImageView image_view = image.FindViewHandle(view_info);
    const vk::Extent2D image_size = {image.info.size.width, image.info.size.height};
    expected_ratio = static_cast<float>(image_size.width) / static_cast<float>(image_size.height);
    static uint32_t last_w = 0, last_h = 0;
    if (image_size.width != last_w || image_size.height != last_h) {
        last_w = image_size.width;
        last_h = image_size.height;
        printf("[VK Presenter] Game swapchain image resolution: %ux%u (aspect: %.3f)\n",
               last_w, last_h, static_cast<double>(expected_ratio));
        fflush(stdout);
    }

    runtime.Transit(&image, vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::PipelineStageFlagBits2::eFragmentShader, vk::AccessFlagBits2::eShaderRead);
    runtime.FlushBarriers();

    const bool smaa_linear_input =
        attribute.attrib.pixel_format != Libraries::VideoOut::PixelFormat::A2R10G10B10Srgb &&
        attribute.attrib.pixel_format != Libraries::VideoOut::PixelFormat::A2R10G10B10Bt2020Pq;
    image_view = smaa_pass.Render(cmdbuf, image_view, image_size, smaa_settings, smaa_linear_input);

    image_view = fsr_pass.Render(cmdbuf, image_view, image_size, {frame->width, frame->height},
                                 fsr_settings, frame->is_hdr);

    // Vulkan has no sRGB variant of the 10-bit format, so an A2R10G10B10Srgb buffer reaches
    // the post process pass still sRGB encoded and has to be decoded there instead.
    HostPasses::PostProcessingPass::Settings pp = pp_settings;
    pp.hdr = frame->is_hdr ? 1u : 0u;
    pp.srgb_input =
        attribute.attrib.pixel_format == Libraries::VideoOut::PixelFormat::A2R10G10B10Srgb;
    pp_pass.Render(cmdbuf, image_view, image_size, *frame, pp);

    frame->has_interp = false;
    if (fg_config_.enabled && frame->interp_image && frame->interp_image_view &&
        rasterizer && rasterizer->GetFsr3Pass()) {
        const auto to_ffx_fmt = [](vk::Format f) -> FfxSurfaceFormat {
            switch (f) {
            case vk::Format::eR8G8B8A8Unorm:
                return FFX_SURFACE_FORMAT_R8G8B8A8_UNORM;
            case vk::Format::eB8G8R8A8Unorm:
                return FFX_SURFACE_FORMAT_B8G8R8A8_UNORM;
            case vk::Format::eA2B10G10R10UnormPack32:
            case vk::Format::eA2R10G10B10UnormPack32:
                return FFX_SURFACE_FORMAT_R10G10B10A2_UNORM;
            default:
                return FFX_SURFACE_FORMAT_UNKNOWN;
            }
        };
        const vk::Format present_vk_fmt = frame->is_hdr
                                              ? Swapchain::SURFACE_FORMAT_HDR.format
                                              : swapchain.GetSDRSurfaceFormat().format;
        const FfxSurfaceFormat present_ffx_fmt = to_ffx_fmt(present_vk_fmt);
        const FfxSurfaceFormat interp_ffx_fmt = to_ffx_fmt(frame->interp_format);

        if (present_ffx_fmt != FFX_SURFACE_FORMAT_UNKNOWN &&
            interp_ffx_fmt != FFX_SURFACE_FORMAT_UNKNOWN) {
            Fsr3::ExternalImageResource ext_hudless{};
            bool has_hudless = false;
            Fsr3::HudlessRawView raw_hl{};
            if (frame->hudless_image && frame->hudless_image_view &&
                rasterizer->GetFsr3Pass()->AcquireHudlessRawView(cpu_address, view_info.format,
                                                                 raw_hl)) {
                const vk::ImageMemoryBarrier2 hl_pre{
                    .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                    .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentRead,
                    .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                    .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                    .oldLayout = vk::ImageLayout::eUndefined,
                    .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = frame->hudless_image,
                    .subresourceRange = frame_subresources,
                };
                cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                    .imageMemoryBarrierCount = 1,
                    .pImageMemoryBarriers = &hl_pre,
                });
                Frame hl_proxy{};
                hl_proxy.width = frame->width;
                hl_proxy.height = frame->height;
                hl_proxy.image = frame->hudless_image;
                hl_proxy.image_view = frame->hudless_image_view;
                hl_proxy.is_hdr = frame->is_hdr;
                pp_pass.Render(cmdbuf, raw_hl.view, {raw_hl.width, raw_hl.height}, hl_proxy, pp);

                ext_hudless = Fsr3::ExternalImageResource{
                    .image = frame->hudless_image,
                    .srv_view = frame->hudless_image_view,
                    .uav_view = {},
                    .vk_format = present_vk_fmt,
                    .aspect = vk::ImageAspectFlagBits::eColor,
                    .layout = vk::ImageLayout::eGeneral,
                    .stage = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                    .access = vk::AccessFlagBits2::eColorAttachmentWrite,
                };
                has_hudless = true;
            }

            Fsr3::ExternalImageResource ext_present{
                .image = frame->image,
                .srv_view = frame->image_view,
                .uav_view = {},
                .vk_format = present_vk_fmt,
                .aspect = vk::ImageAspectFlagBits::eColor,
                .layout = vk::ImageLayout::eGeneral,
                .stage = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .access = vk::AccessFlagBits2::eColorAttachmentWrite,
            };
            Fsr3::ExternalImageResource ext_interp{
                .image = frame->interp_image,
                .srv_view = frame->interp_image_view,
                .uav_view = frame->interp_image_view,
                .vk_format = frame->interp_format,
                .aspect = vk::ImageAspectFlagBits::eColor,
                .layout = vk::ImageLayout::eUndefined,
                .stage = vk::PipelineStageFlagBits2::eNone,
                .access = vk::AccessFlagBits2::eNone,
            };
            float dt_ms = 16.667f;
            const bool fg_ok = rasterizer->GetFsr3Pass()->ExecuteFrameGen(
                ext_present, present_ffx_fmt, has_hudless ? &ext_hudless : nullptr, ext_interp,
                interp_ffx_fmt, frame->width, frame->height, frame->is_hdr, fg_config_, &dt_ms);

            // Restore used images to eGeneral so Present() and next frame transitions match reality.
            std::array<vk::ImageMemoryBarrier2, 3> restore{};
            u32 rc = 0;
            if (ext_present.layout != vk::ImageLayout::eGeneral ||
                ext_present.stage != vk::PipelineStageFlagBits2::eNone) {
                restore[rc++] = vk::ImageMemoryBarrier2{
                    .srcStageMask = ext_present.stage != vk::PipelineStageFlagBits2::eNone
                                        ? ext_present.stage
                                        : vk::PipelineStageFlagBits2::eAllCommands,
                    .srcAccessMask = ext_present.access,
                    .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                    .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
                    .oldLayout = ext_present.layout,
                    .newLayout = vk::ImageLayout::eGeneral,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = frame->image,
                    .subresourceRange = frame_subresources,
                };
            }
            if (has_hudless && ext_hudless.layout != vk::ImageLayout::eGeneral) {
                restore[rc++] = vk::ImageMemoryBarrier2{
                    .srcStageMask = ext_hudless.stage != vk::PipelineStageFlagBits2::eNone
                                        ? ext_hudless.stage
                                        : vk::PipelineStageFlagBits2::eComputeShader,
                    .srcAccessMask = ext_hudless.access,
                    .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                    .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                    .oldLayout = ext_hudless.layout,
                    .newLayout = vk::ImageLayout::eGeneral,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = frame->hudless_image,
                    .subresourceRange = frame_subresources,
                };
            }
            if (fg_ok && ext_interp.layout != vk::ImageLayout::eUndefined) {
                restore[rc++] = vk::ImageMemoryBarrier2{
                    .srcStageMask = ext_interp.stage != vk::PipelineStageFlagBits2::eNone
                                        ? ext_interp.stage
                                        : vk::PipelineStageFlagBits2::eComputeShader,
                    .srcAccessMask = ext_interp.access,
                    .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                    .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
                    .oldLayout = ext_interp.layout,
                    .newLayout = vk::ImageLayout::eGeneral,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = frame->interp_image,
                    .subresourceRange = frame_subresources,
                };
            }
            if (rc > 0) {
                cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                    .imageMemoryBarrierCount = rc,
                    .pImageMemoryBarriers = restore.data(),
                });
            }
            frame->has_interp = fg_ok;
            frame->fg_frame_delta_ms = dt_ms;
        }
    }

    DebugState.game_resolution = {image_size.width, image_size.height};
    DebugState.output_resolution = {frame->width, frame->height};

    // Flush frame creation commands.
    frame->ready_semaphore = draw_scheduler.GetWorkSemaphore()->Handle();
    frame->ready_tick = draw_scheduler.CurrentTick();
    SubmitInfo info{};
    draw_scheduler.Flush(info, Scheduler::FlushReason::Present);
    VideoCore::g_perf_stats.pres_prep_ticks.fetch_add(Common::FencedRDTSC() - prep_t0,
                                                      std::memory_order_relaxed);
    return frame;
}

Frame* Presenter::PrepareBlankFrame(bool present_thread) {
    if (!present_thread) {
        return DispatchCachePrepare([&] { return PrepareBlankFrameImpl(false); });
    }
    return PrepareBlankFrameImpl(true);
}

Frame* Presenter::PrepareBlankFrameImpl(bool present_thread) {
    // Request a free presentation frame.
    Frame* frame = GetRenderFrame();

    auto& scheduler = present_thread ? present_scheduler : draw_scheduler;
    scheduler.EndRendering();

    const auto cmdbuf = scheduler.CommandBuffer();

    constexpr vk::ImageSubresourceRange simple_subresource = {
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .levelCount = 1,
        .layerCount = 1,
    };
    const auto pre_barrier = vk::ImageMemoryBarrier2{
        .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentRead,
        .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .image = frame->image,
        .subresourceRange = simple_subresource,
    };

    const auto post_barrier = vk::ImageMemoryBarrier2{
        .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
        .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .newLayout = vk::ImageLayout::eGeneral,
        .image = frame->image,
        .subresourceRange = simple_subresource,
    };

    const vk::RenderingAttachmentInfo attachment = {
        .imageView = frame->image_view,
        .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eClear,
        .storeOp = vk::AttachmentStoreOp::eStore,
    };
    const vk::RenderingInfo rendering_info = {
        .renderArea =
            {
                .extent = {frame->width, frame->height},
            },
        .layerCount = 1,
        .colorAttachmentCount = 1u,
        .pColorAttachments = &attachment,
    };

    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &pre_barrier,
    });

    cmdbuf.beginRendering(rendering_info);
    cmdbuf.endRendering();

    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &post_barrier,
    });

    // Flush frame creation commands.
    frame->ready_semaphore = scheduler.GetWorkSemaphore()->Handle();
    frame->ready_tick = scheduler.CurrentTick();
    SubmitInfo info{};
    scheduler.Flush(info);
    return frame;
}

void Presenter::WaitRendered(const Frame* frame) {
    if (!frame || !frame->ready_semaphore) {
        return;
    }
    const vk::SemaphoreWaitInfo info{
        .semaphoreCount = 1,
        .pSemaphores = &frame->ready_semaphore,
        .pValues = &frame->ready_tick,
    };
    // A lost device ends the wait (the presenter reports it); a timeout waits again.
    while (instance.GetDevice().waitSemaphores(&info, 1'000'000'000) == vk::Result::eTimeout) {
    }
}

void Presenter::PresentSingleImage(vk::Image src_image, u32 src_w, u32 src_h, Frame* frame,
                                   bool is_reusing_frame, bool wait_frame_ready,
                                   bool signal_present_done) {
    const u64 acq_t0 = Common::FencedRDTSC();
    if (!swapchain.AcquireNextImage()) {
        swapchain.Recreate(window.GetWidth(), window.GetHeight());
        if (!swapchain.AcquireNextImage()) {
            VideoCore::g_perf_stats.pres_acq_ticks.fetch_add(Common::FencedRDTSC() - acq_t0,
                                                             std::memory_order_relaxed);
            LOG_WARNING(Render_Vulkan, "Skipping frame!");
            if (signal_present_done) {
                // Ensure present_done fence is signaled so GetRenderFrame() never deadlocks.
                SubmitInfo empty_info{};
                empty_info.AddSignal(frame->present_done);
                present_scheduler.Flush(empty_info, Scheduler::FlushReason::Present);
            }
            return;
        }
    }
    VideoCore::g_perf_stats.pres_acq_ticks.fetch_add(Common::FencedRDTSC() - acq_t0,
                                                     std::memory_order_relaxed);

    const vk::Image swapchain_image = swapchain.Image();
    auto& scheduler = present_scheduler;
    const auto cmdbuf = scheduler.CommandBuffer();

    if (EmulatorSettings.IsVkHostMarkersEnabled()) {
        cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
            .pLabelName = "Present",
        });
    }

    {
        const vk::Extent2D extent = swapchain.GetExtent();
        SetExpectedGameSize(s32(extent.width), s32(extent.height));
        const vk::ImageSubresourceRange color_range{
            .aspectMask = vk::ImageAspectFlagBits::eColor,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = VK_REMAINING_ARRAY_LAYERS,
        };
        const std::array pre_barriers{
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eNone,
                .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eTransferDstOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = swapchain_image,
                .subresourceRange = color_range,
            },
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite |
                                 vk::AccessFlagBits::eShaderWrite,
                .dstAccessMask = vk::AccessFlagBits::eTransferRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eTransferSrcOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src_image,
                .subresourceRange = color_range,
            },
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
                               vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlagBits::eByRegion,
                               {}, {}, pre_barriers);
        const vk::ClearColorValue black{std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f}};
        cmdbuf.clearColorImage(swapchain_image, vk::ImageLayout::eTransferDstOptimal, black, color_range);
        const vk::MemoryBarrier clear_done{
            .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
            .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer,
                               vk::DependencyFlagBits::eByRegion, clear_done, {}, {});
        cmdbuf.blitImage(src_image, vk::ImageLayout::eTransferSrcOptimal, swapchain_image,
                         vk::ImageLayout::eTransferDstOptimal,
                         MakeImageBlitFit(s32(src_w), s32(src_h), s32(extent.width),
                                          s32(extent.height)),
                         vk::Filter::eLinear);
        // 1. Transition swapchain_image to eColorAttachmentOptimal for ImGui overlay
        const std::array to_color_barriers{
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
                .dstAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = swapchain_image,
                .subresourceRange = color_range,
            },
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eTransferRead,
                .dstAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
                .oldLayout = vk::ImageLayout::eTransferSrcOptimal,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src_image,
                .subresourceRange = color_range,
            },
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                               vk::PipelineStageFlagBits::eColorAttachmentOutput,
                               vk::DependencyFlagBits::eByRegion, {}, {}, to_color_barriers);

        // 2. Render ImGui overlay (TrophyUI notifications, stats, etc.)
        ImGui::Core::DrawFrame(is_reusing_frame, cmdbuf, swapchain.ImageView(), extent);

        // 3. Transition swapchain_image to ePresentSrcKHR
        const vk::ImageMemoryBarrier to_present_barrier{
            .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
            .dstAccessMask = vk::AccessFlagBits::eNone,
            .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .newLayout = vk::ImageLayout::ePresentSrcKHR,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = swapchain_image,
            .subresourceRange = color_range,
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput,
                               vk::PipelineStageFlagBits::eBottomOfPipe,
                               vk::DependencyFlagBits::eByRegion, {}, {}, to_present_barrier);
    }
    if (EmulatorSettings.IsVkHostMarkersEnabled()) {
        cmdbuf.endDebugUtilsLabelEXT();
    }

    SubmitInfo info{};
    info.AddWait(swapchain.GetImageAcquiredSemaphore());
    if (wait_frame_ready) {
        info.AddWait(frame->ready_semaphore, frame->ready_tick);
    }
    info.AddSignal(swapchain.GetPresentReadySemaphore());
    if (signal_present_done) {
        info.AddSignal(frame->present_done);
    }
    const u64 sub_t0 = Common::FencedRDTSC();
    scheduler.Flush(info, Scheduler::FlushReason::Present);
    VideoCore::g_perf_stats.pres_submit_ticks.fetch_add(Common::FencedRDTSC() - sub_t0,
                                                        std::memory_order_relaxed);

    {
        const u64 lock_t0 = Common::FencedRDTSC();
        std::unique_lock submit_lock{Scheduler::submit_mutex};
        VideoCore::g_perf_stats.pres_lock_ticks.fetch_add(Common::FencedRDTSC() - lock_t0,
                                                          std::memory_order_relaxed);
        const u64 khr_t0 = Common::FencedRDTSC();
        const bool ok = swapchain.Present();
        VideoCore::g_perf_stats.pres_khr_ticks.fetch_add(Common::FencedRDTSC() - khr_t0,
                                                         std::memory_order_relaxed);
        if (!ok) {
            swapchain.Recreate(window.GetWidth(), window.GetHeight());
        }
    }
}

static void WaitUntilPrecise(std::chrono::steady_clock::time_point deadline) {
    using namespace std::chrono;
    constexpr auto kSpinMargin = microseconds(1500);
    auto now = steady_clock::now();
    if (now >= deadline) {
        return;
    }
    if (deadline - now > kSpinMargin) {
        std::this_thread::sleep_until(deadline - kSpinMargin);
    }
    while (steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
}

void Presenter::Present(Frame* frame, bool is_reusing_frame, bool is_game_frame) {
    // Free the frame for reuse
    const auto free_frame = [&] {
        if (!is_reusing_frame) {
            last_submit_frame = frame;
            std::scoped_lock fl{free_mutex};
            free_queue.push(frame);
            free_cv.notify_one();
        }
    };

    // bbport: nothing to present to while the window is closing or minimised (a 0x0 surface, issue #31).
    if (!window.IsOpen() || window.GetWidth() == 0 || window.GetHeight() == 0) {
        free_frame();
        return;
    }
    // Recreate the swapchain if the window was resized.
    if (window.GetWidth() != swapchain.GetWidth() || window.GetHeight() != swapchain.GetHeight()) {
        swapchain.Recreate(window.GetWidth(), window.GetHeight());
    }

    // Reset present_done once per game frame; signal it only on the final (real) submit.
    const auto reset_result = instance.GetDevice().resetFences(frame->present_done);
    ASSERT_MSG(reset_result == vk::Result::eSuccess,
               "Unexpected error resetting present done fence: {}", vk::to_string(reset_result));

    if (is_game_frame && frame->has_interp && frame->interp_image) {
        using Clock = std::chrono::steady_clock;
        constexpr double kMinPeriodUs = 2000.0;   // 500 FPS real cap
        constexpr double kMaxPeriodUs = 100000.0; // 10 FPS real floor
        constexpr double kResetGapUs = 150000.0;  // pause / load screen gap

        if (fg_pace_enabled_) {
            // Wait for the GPU to finish rendering both the real and interpolated images before
            // starting the half-period pacer. Otherwise, when GPU frame time exceeds half_period
            // (always true when GPU-bound or at low FPS), WaitUntilPrecise expires while the GPU
            // is still busy, queueing interp and real behind frame->ready_semaphore so they execute
            // and present back-to-back in <1 ms (hiding the stall from CPU-side RecordPresent).
            WaitRendered(frame);
        }

        const auto entry_now = Clock::now();
        if (fg_pace_enabled_) {
            if (!fg_pacing_initialized_) {
                fg_smoothed_period_us_ =
                    std::clamp(static_cast<double>(frame->fg_frame_delta_ms) * 1000.0,
                               kMinPeriodUs, kMaxPeriodUs);
                fg_prev_entry_time_ = entry_now;
                fg_last_real_present_time_ = entry_now;
                fg_pacing_initialized_ = true;
            } else {
                const double raw_dt_us =
                    std::chrono::duration<double, std::micro>(entry_now - fg_prev_entry_time_)
                        .count();
                fg_prev_entry_time_ = entry_now;
                if (raw_dt_us > kResetGapUs) {
                    // Reset anchor after loading screens / pauses to avoid catch-up bursts.
                    fg_last_real_present_time_ = entry_now;
                } else if (raw_dt_us >= kMinPeriodUs && raw_dt_us <= kMaxPeriodUs) {
                    const double rel_diff =
                        std::fabs(raw_dt_us - fg_smoothed_period_us_) / fg_smoothed_period_us_;
                    const double alpha = (rel_diff > 0.20) ? 0.25 : 0.08;
                    fg_smoothed_period_us_ += alpha * (raw_dt_us - fg_smoothed_period_us_);
                    fg_smoothed_period_us_ =
                        std::clamp(fg_smoothed_period_us_, kMinPeriodUs, kMaxPeriodUs);
                }
            }
        }

        const auto half_period =
            std::chrono::microseconds(static_cast<s64>(std::llround(fg_smoothed_period_us_ * 0.5)));

        // 1. Present interpolated midpoint frame first (reuse UI state; wait on frame->ready).
        const auto interp_start = Clock::now();
        ImGui::PerfOverlay::RecordPresent(/*is_generated_frame=*/true);
        PresentSingleImage(frame->interp_image, frame->width, frame->height, frame,
                           /*is_reusing_frame=*/true, /*wait_frame_ready=*/true,
                           /*signal_present_done=*/false);

        if (fg_pace_enabled_) {
            // Anchor the real frame to interp_start + half_period so PresentSingleImage(interp)
            // CPU/submit cost is absorbed instead of inflating the interval (eliminates spikes).
            WaitUntilPrecise(interp_start + half_period);
        }

        // 2. Present real game frame and signal present_done fence.
        ImGui::PerfOverlay::RecordPresent(/*is_generated_frame=*/false);
        PresentSingleImage(frame->image, frame->width, frame->height, frame, is_reusing_frame,
                           /*wait_frame_ready=*/false, /*signal_present_done=*/true);
        fg_last_real_present_time_ = Clock::now();
    } else {
        fg_pacing_initialized_ = false;
        ImGui::PerfOverlay::RecordPresent(/*is_generated_frame=*/false);
        PresentSingleImage(frame->image, frame->width, frame->height, frame, is_reusing_frame,
                           /*wait_frame_ready=*/true, /*signal_present_done=*/true);
    }

    free_frame();
    if (!is_reusing_frame && is_game_frame) {
        DebugState.IncFlipFrameNum();
    }
}

Frame* Presenter::GetRenderFrame() {
    // Wait for free presentation frames
    const u64 gf_t0 = Common::FencedRDTSC();
    Frame* frame;
    {
        std::unique_lock lock{free_mutex};
        free_cv.wait(lock, [this] { return !free_queue.empty(); });
        LOG_DEBUG(Render_Vulkan, "Got render frame, remaining {}", free_queue.size() - 1);

        // Take the frame from the queue
        frame = free_queue.front();
        free_queue.pop();
    }

    const vk::Device device = instance.GetDevice();
    vk::Result result{};

    const auto wait = [&]() {
        result = device.waitForFences(frame->present_done, false, std::numeric_limits<u64>::max());
        return result;
    };

    // Wait for the presentation to be finished so all frame resources are free
    while (wait() != vk::Result::eSuccess) {
        ASSERT_MSG(result != vk::Result::eErrorDeviceLost,
                   "Device lost during waiting for a frame");
        // Retry if the waiting times out
        if (result == vk::Result::eTimeout) {
            continue;
        }
    }
    VideoCore::g_perf_stats.pres_getframe_ticks.fetch_add(Common::FencedRDTSC() - gf_t0,
                                                          std::memory_order_relaxed);

    if (frame->width != expected_frame_width || frame->height != expected_frame_height ||
        frame->is_hdr != swapchain.GetHDR()) {
        RecreateFrame(frame, expected_frame_width, expected_frame_height);
    }

    return frame;
}

void Presenter::SetExpectedGameSize(s32 width, s32 height) {
    if (width <= 0 || height <= 0) {
        return; // minimised: keep the last size (a 0x0 frame image cannot be made, issue #31)
    }
    const float ratio = (float)width / (float)height;

    expected_frame_height = height;
    expected_frame_width = width;
    if (ratio > expected_ratio) {
        expected_frame_width = static_cast<s32>(height * expected_ratio);
    } else {
        expected_frame_height = static_cast<s32>(width / expected_ratio);
    }
}

} // namespace Vulkan
