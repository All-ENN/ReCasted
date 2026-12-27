// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: MIT
//
// Reference Vulkan upscaler plugin for testing ReCasted's C-ABI v1 contract on any GPU (including
// Intel Iris Xe). Uses vkCmdBlitImage (color -> output) with explicit Vulkan barriers and optional
// debug tint marker / RGBA16F I/O / reactive mask negotiation.

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <rc_upscaler_plugin.h>

namespace {

bool EnvFlag(const char* name) {
    const char* v = std::getenv(name);
    return v && (v[0] == '1' || v[0] == 'y' || v[0] == 'Y' || v[0] == 't' || v[0] == 'T');
}

struct TestState {
    RcUpscalerLogFn log{};
    PFN_vkCmdBlitImage cmd_blit_image{};
    PFN_vkCmdPipelineBarrier cmd_pipeline_barrier{};
    PFN_vkCmdClearColorImage cmd_clear_color_image{};
    uint32_t cap_flags{RC_UPSCALER_CAP_SUPPORTS_HDR | RC_UPSCALER_CAP_SUPPORTS_DEBUG_VIEW};
    uint64_t frame_count{0};
    bool tint{false};
    bool initialized{false};
    bool has_context{false};
} g_state;

void LogMsg(int32_t level, const char* msg) {
    if (g_state.log) {
        g_state.log(level, msg);
    }
}

void SetLogger(RcUpscalerLogFn log_fn) {
    g_state.log = log_fn;
}

int32_t GetCaps(RcUpscalerCaps* out_caps) {
    if (!out_caps || out_caps->struct_size < sizeof(RcUpscalerCaps)) {
        return 0;
    }
    uint32_t flags = RC_UPSCALER_CAP_SUPPORTS_HDR | RC_UPSCALER_CAP_SUPPORTS_DEBUG_VIEW;
    if (EnvFlag("RC_TEST_PLUGIN_RGBA16F")) {
        flags |= RC_UPSCALER_CAP_NEEDS_RGBA16F_IO;
    }
    if (EnvFlag("RC_TEST_PLUGIN_REACTIVE")) {
        flags |= RC_UPSCALER_CAP_WANTS_REACTIVE_MASK;
    }
    g_state.cap_flags = flags;
    g_state.tint = EnvFlag("RC_TEST_PLUGIN_TINT");

    out_caps->flags = flags;
    out_caps->name = "ReCasted Test Blit Upscaler";
    out_caps->vendor = "ReCasted";
    return 1;
}

int32_t QueryInstanceExtensions(RcUpscalerRequirements* out_reqs) {
    if (!out_reqs || out_reqs->struct_size < sizeof(RcUpscalerRequirements)) {
        return 0;
    }
    out_reqs->min_vulkan_api = 0;
    out_reqs->extension_count = 0;
    out_reqs->extensions = nullptr;
    return 1;
}

int32_t QueryDeviceExtensions(VkInstance /*instance*/, VkPhysicalDevice /*physical*/,
                              RcUpscalerRequirements* out_reqs) {
    if (!out_reqs || out_reqs->struct_size < sizeof(RcUpscalerRequirements)) {
        return 0;
    }
    static const char* const kRequired[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    out_reqs->min_vulkan_api = 0;
    out_reqs->extension_count = 1;
    out_reqs->extensions = kRequired;
    return 1;
}

int32_t Init(VkInstance /*instance*/, VkPhysicalDevice /*physical*/, VkDevice device,
             PFN_vkGetInstanceProcAddr /*get_inst*/, PFN_vkGetDeviceProcAddr get_dev,
             uint32_t /*queue_family*/) {
    if (!get_dev || !device) {
        LogMsg(RC_UPSCALER_LOG_ERROR, "test plugin: missing device or vkGetDeviceProcAddr");
        return 0;
    }
    g_state.cmd_blit_image =
        reinterpret_cast<PFN_vkCmdBlitImage>(get_dev(device, "vkCmdBlitImage"));
    g_state.cmd_pipeline_barrier =
        reinterpret_cast<PFN_vkCmdPipelineBarrier>(get_dev(device, "vkCmdPipelineBarrier"));
    g_state.cmd_clear_color_image =
        reinterpret_cast<PFN_vkCmdClearColorImage>(get_dev(device, "vkCmdClearColorImage"));
    if (!g_state.cmd_blit_image || !g_state.cmd_pipeline_barrier ||
        !g_state.cmd_clear_color_image) {
        LogMsg(RC_UPSCALER_LOG_ERROR, "test plugin: failed to resolve Vulkan commands");
        return 0;
    }
    g_state.initialized = true;
    g_state.frame_count = 0;
    LogMsg(RC_UPSCALER_LOG_INFO, "test plugin initialized (blit passthrough)");
    return 1;
}

int32_t CreateContext(VkCommandBuffer /*cmd*/, const RcUpscalerCreateDesc* desc) {
    if (!g_state.initialized || !desc || desc->struct_size < sizeof(RcUpscalerCreateDesc)) {
        return 0;
    }
    char buf[256];
    std::snprintf(buf, sizeof(buf),
                  "test plugin context: render=%ux%u upscale=%ux%u max=%ux%u->%ux%u flags=0x%x",
                  desc->render_width, desc->render_height, desc->upscale_width,
                  desc->upscale_height, desc->max_render_width, desc->max_render_height,
                  desc->max_upscale_width, desc->max_upscale_height, desc->flags);
    LogMsg(RC_UPSCALER_LOG_INFO, buf);
    g_state.has_context = true;
    return 1;
}

int32_t Dispatch(const RcUpscalerFrame* frame) {
    if (!g_state.has_context || !frame || frame->struct_size < sizeof(RcUpscalerFrame) ||
        !frame->cmd || !frame->color.image || !frame->output.image) {
        return 0;
    }

    // Host contract: inputs are SHADER_READ_ONLY_OPTIMAL, output is GENERAL.
    // Transition color -> TRANSFER_SRC_OPTIMAL and output -> TRANSFER_DST_OPTIMAL, blit,
    // then restore both back to the contract layouts.
    VkImageMemoryBarrier pre[2]{};
    pre[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    pre[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    pre[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    pre[0].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    pre[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    pre[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre[0].image = frame->color.image;
    pre[0].subresourceRange = frame->color.range;

    pre[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    pre[1].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
    pre[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    pre[1].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    pre[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    pre[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre[1].image = frame->output.image;
    pre[1].subresourceRange = frame->output.range;

    g_state.cmd_pipeline_barrier(frame->cmd,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                     VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2,
                                 pre);

    VkImageBlit region{};
    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.srcOffsets[0] = {0, 0, 0};
    region.srcOffsets[1] = {static_cast<int32_t>(frame->render_width),
                            static_cast<int32_t>(frame->render_height), 1};
    region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.dstOffsets[0] = {0, 0, 0};
    region.dstOffsets[1] = {static_cast<int32_t>(frame->upscale_width),
                            static_cast<int32_t>(frame->upscale_height), 1};

    g_state.cmd_blit_image(frame->cmd, frame->color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           frame->output.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region,
                           VK_FILTER_LINEAR);

    if (g_state.tint) {
        // Optional visible marker (clear entire image with subtle magenta? No: keep full image and
        // log only — vkCmdClearColorImage cannot target a subrect, so blend via scissor/skip).
        // For visual clarity, swap blit with flipped Y? No, keep readable: clear alpha/RGB stripe
        // isn't possible without a shader; emit a magenta clear only on debug_view flag.
        if (frame->flags & RC_UPSCALER_FRAME_DEBUG_VIEW) {
            VkClearColorValue clear{};
            clear.float32[0] = 0.0f;
            clear.float32[1] = 0.6f;
            clear.float32[2] = 0.2f;
            clear.float32[3] = 1.0f;
            g_state.cmd_clear_color_image(frame->cmd, frame->output.image,
                                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1,
                                          &frame->output.range);
        }
    }

    VkImageMemoryBarrier post[2]{};
    post[0] = pre[0];
    post[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    post[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    post[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    post[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    post[1] = pre[1];
    post[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    post[1].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
    post[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    post[1].newLayout = VK_IMAGE_LAYOUT_GENERAL;

    g_state.cmd_pipeline_barrier(frame->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                 0, 0, nullptr, 0, nullptr, 2, post);

    if (g_state.frame_count == 0 || (g_state.frame_count % 60) == 0) {
        char buf[384];
        std::snprintf(buf, sizeof(buf),
                      "frame=%llu %ux%u->%ux%u colFmt=%d outFmt=%d depthAspect=0x%x "
                      "reactive=%d jitter=(%.3f,%.3f) mvScale=(%.1f,%.1f) reset=%u "
                      "near=%.3f far=%.1f fov=%.3f",
                      static_cast<unsigned long long>(g_state.frame_count), frame->render_width,
                      frame->render_height, frame->upscale_width, frame->upscale_height,
                      static_cast<int>(frame->color.format), static_cast<int>(frame->output.format),
                      static_cast<unsigned>(frame->depth.range.aspectMask),
                      frame->reactive.image != VK_NULL_HANDLE ? 1 : 0, frame->jitter_x,
                      frame->jitter_y, frame->mv_scale_x, frame->mv_scale_y,
                      (frame->flags & RC_UPSCALER_FRAME_RESET) ? 1u : 0u, frame->camera_near,
                      frame->camera_far, frame->fov_y_rad);
        LogMsg(RC_UPSCALER_LOG_INFO, buf);
    }
    ++g_state.frame_count;
    return 1;
}

void DestroyContext() {
    if (g_state.has_context) {
        LogMsg(RC_UPSCALER_LOG_INFO, "test plugin context destroyed");
        g_state.has_context = false;
    }
}

void Shutdown() {
    DestroyContext();
    if (g_state.initialized) {
        LogMsg(RC_UPSCALER_LOG_INFO, "test plugin shutdown");
        g_state.initialized = false;
    }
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
    out_api->fg_create_context = nullptr;
    out_api->fg_dispatch = nullptr;
    out_api->fg_destroy_context = nullptr;
    return 1;
}
