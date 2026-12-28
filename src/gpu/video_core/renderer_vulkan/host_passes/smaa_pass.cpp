// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/renderer_vulkan/host_passes/smaa_pass.h"

#include <algorithm>
#include <cstring>
#include <miniz.h>
#include <vk_mem_alloc.h>

#include "common/assert.h"
#include "common/logging/log.h"
#include "core/emulator_settings.h"
#include "video_core/host_shaders/smaa_blend_comp.h"
#include "video_core/host_shaders/smaa_edges_comp.h"
#include "video_core/host_shaders/smaa_weights_high_comp.h"
#include "video_core/host_shaders/smaa_weights_low_comp.h"
#include "video_core/host_shaders/smaa_weights_medium_comp.h"
#include "video_core/host_shaders/smaa_weights_ultra_comp.h"
#include "video_core/renderer_vulkan/host_passes/smaa_tables.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/skipcache/skipcache.h"

namespace Vulkan::HostPasses {

namespace {

constexpr u32 BindColor = 0, BindAux = 1, BindArea = 2, BindSearch = 3, BindOutput = 4;
constexpr u32 GroupSize = 8;
constexpr vk::ImageSubresourceRange ColorRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};

} // namespace

const char* SmaaPass::PresetName(Preset preset) {
    switch (preset) {
    case Preset::Low:
        return "low";
    case Preset::Medium:
        return "medium";
    case Preset::High:
        return "high";
    case Preset::Ultra:
        return "ultra";
    }
    return "high";
}

float SmaaPass::DefaultThreshold(Preset preset) {
    switch (preset) {
    case Preset::Low:
        return 0.15f;
    case Preset::Medium:
        return 0.10f;
    case Preset::High:
        return 0.10f;
    case Preset::Ultra:
        return 0.05f;
    }
    return 0.10f;
}

SmaaPass::~SmaaPass() {
    if (device && (tables_uploaded || target_size.width != 0 || staging_buffer)) {
        std::scoped_lock submit_lock{Scheduler::submit_mutex};
        (void)device.waitIdle();
    }
    if (staging_buffer) {
        vmaDestroyBuffer(allocator, staging_buffer, staging_allocation);
    }
}

void SmaaPass::Create(vk::Device device_, VmaAllocator allocator_, u32 num_images) {
    device = device_;
    allocator = allocator_;
    outputs.resize(std::max(num_images, 1u));

    const auto make_sampler = [&](vk::Filter filter) {
        return Check<"create smaa sampler">(device.createSamplerUnique(vk::SamplerCreateInfo{
            .magFilter = filter,
            .minFilter = filter,
            .mipmapMode = vk::SamplerMipmapMode::eNearest,
            .addressModeU = vk::SamplerAddressMode::eClampToEdge,
            .addressModeV = vk::SamplerAddressMode::eClampToEdge,
            .addressModeW = vk::SamplerAddressMode::eClampToEdge,
            .maxAnisotropy = 1.0f,
            .minLod = 0.0f,
            .maxLod = 0.0f,
        }));
    };
    linear_sampler = make_sampler(vk::Filter::eLinear);
    point_sampler = make_sampler(vk::Filter::eNearest);

    const std::array<vk::DescriptorSetLayoutBinding, 5> bindings{{
        {.binding = BindColor,
         .descriptorType = vk::DescriptorType::eCombinedImageSampler,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute,
         .pImmutableSamplers = &linear_sampler.get()},
        {.binding = BindAux,
         .descriptorType = vk::DescriptorType::eCombinedImageSampler,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute,
         .pImmutableSamplers = &linear_sampler.get()},
        {.binding = BindArea,
         .descriptorType = vk::DescriptorType::eCombinedImageSampler,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute,
         .pImmutableSamplers = &linear_sampler.get()},
        {.binding = BindSearch,
         .descriptorType = vk::DescriptorType::eCombinedImageSampler,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute,
         .pImmutableSamplers = &point_sampler.get()},
        {.binding = BindOutput,
         .descriptorType = vk::DescriptorType::eStorageImage,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute},
    }};
    set_layout =
        Check<"create smaa descriptor set layout">(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = bindings.size(),
            .pBindings = bindings.data(),
        }));
    const vk::PushConstantRange push_constants{
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
        .offset = 0,
        .size = sizeof(Constants),
    };
    pipeline_layout = Check<"create smaa pipeline layout">(device.createPipelineLayoutUnique({
        .setLayoutCount = 1,
        .pSetLayouts = &set_layout.get(),
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &push_constants,
    }));
    SetObjectName(device, pipeline_layout.get(), "SMAA pipeline layout");
}

vk::UniquePipeline SmaaPass::MakePipeline(std::span<const u32> code, const char* name) {
    auto module =
        device.createShaderModuleUnique({.codeSize = code.size_bytes(), .pCode = code.data()});
    if (module.result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "SMAA: shader module {} failed: {}", name,
                  vk::to_string(module.result));
        return {};
    }
    auto pipeline = device.createComputePipelineUnique(
        {}, {.stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                       .module = *module.value,
                       .pName = "main"},
             .layout = *pipeline_layout});
    if (pipeline.result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "SMAA: pipeline {} failed: {}", name,
                  vk::to_string(pipeline.result));
        return {};
    }
    SetObjectName(device, pipeline.value.get(), name);
    return std::move(pipeline.value);
}

bool SmaaPass::EnsurePipelines(Preset preset) {
    if (failed) {
        return false;
    }
    const size_t idx = std::min<size_t>(static_cast<size_t>(preset), weights_pipelines.size() - 1);
    if (preset_failed[idx]) {
        return false;
    }
    if (!edges_pipeline) {
        edges_pipeline = MakePipeline(SMAA_EDGES_COMP, "SMAA edges");
        blend_pipeline = MakePipeline(SMAA_BLEND_COMP, "SMAA blend");
        if (!edges_pipeline || !blend_pipeline) {
            edges_pipeline.reset();
            blend_pipeline.reset();
            failed = true;
            return false;
        }
    }
    if (!weights_pipelines[idx]) {
        std::span<const u32> spv;
        const char* name = "SMAA weights";
        switch (static_cast<Preset>(idx)) {
        case Preset::Low:
            spv = SMAA_WEIGHTS_LOW_COMP;
            name = "SMAA weights (low)";
            break;
        case Preset::Medium:
            spv = SMAA_WEIGHTS_MEDIUM_COMP;
            name = "SMAA weights (medium)";
            break;
        case Preset::High:
            spv = SMAA_WEIGHTS_HIGH_COMP;
            name = "SMAA weights (high)";
            break;
        case Preset::Ultra:
            spv = SMAA_WEIGHTS_ULTRA_COMP;
            name = "SMAA weights (ultra)";
            break;
        }
        weights_pipelines[idx] = MakePipeline(spv, name);
        if (!weights_pipelines[idx]) {
            preset_failed[idx] = true;
            return false;
        }
    }
    return true;
}

void SmaaPass::MakeTarget(Target& target, vk::Extent2D size, vk::Format format,
                          vk::ImageUsageFlags usage, const char* name) {
    target.view.reset();
    target.image = VideoCore::UniqueImage(device, allocator);
    target.image.Create({
        .imageType = vk::ImageType::e2D,
        .format = format,
        .extent = {size.width, size.height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .usage = usage,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    SetObjectName(device, static_cast<vk::Image>(target.image), name);
    target.view = Check<"create smaa image view">(device.createImageViewUnique({
        .image = target.image,
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .subresourceRange = ColorRange,
    }));
}

void SmaaPass::RecreateTargets(vk::Extent2D size) {
    if (target_size.width != 0) {
        std::scoped_lock submit_lock{Scheduler::submit_mutex};
        (void)device.waitIdle();
    }
    constexpr auto usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage;
    for (auto& output : outputs) {
        MakeTarget(output, size, vk::Format::eR16G16B16A16Sfloat,
                   usage | vk::ImageUsageFlagBits::eTransferSrc, "SMAA output");
    }
    MakeTarget(edges, size, vk::Format::eR8G8B8A8Unorm, usage, "SMAA edges");
    MakeTarget(weights, size, vk::Format::eR8G8B8A8Unorm, usage, "SMAA weights");
    current_output = 0;
    target_size = size;
}

bool SmaaPass::UploadTables(vk::CommandBuffer cmdbuf) {
    if (tables_uploaded) {
        return true;
    }
    using namespace SmaaTables;
    std::vector<u8> area(AreaBytes), search(SearchBytes);
    mz_ulong area_size = AreaBytes, search_size = SearchBytes;
    if (mz_uncompress(area.data(), &area_size, AreaDeflated, sizeof(AreaDeflated)) != MZ_OK ||
        area_size != AreaBytes ||
        mz_uncompress(search.data(), &search_size, SearchDeflated, sizeof(SearchDeflated)) !=
            MZ_OK ||
        search_size != SearchBytes) {
        LOG_ERROR(Render_Vulkan, "SMAA: failed to decompress AreaTex/SearchTex");
        failed = true;
        return false;
    }

    const VkBufferCreateInfo buffer_ci{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = AreaBytes + SearchBytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
    };
    const VmaAllocationCreateInfo alloc_ci{
        .flags = VMA_ALLOCATION_CREATE_MAPPED_BIT |
                 VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO,
    };
    VmaAllocationInfo alloc_info{};
    if (vmaCreateBuffer(allocator, &buffer_ci, &alloc_ci, &staging_buffer, &staging_allocation,
                        &alloc_info) != VK_SUCCESS ||
        !alloc_info.pMappedData) {
        LOG_ERROR(Render_Vulkan, "SMAA: failed to allocate staging buffer for lookup textures");
        failed = true;
        return false;
    }
    std::memcpy(alloc_info.pMappedData, area.data(), AreaBytes);
    std::memcpy(static_cast<u8*>(alloc_info.pMappedData) + AreaBytes, search.data(), SearchBytes);
    vmaFlushAllocation(allocator, staging_allocation, 0, VK_WHOLE_SIZE);

    constexpr auto usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst;
    MakeTarget(area_texture, {AreaWidth, AreaHeight}, vk::Format::eR8G8Unorm, usage, "SMAA area");
    MakeTarget(search_texture, {SearchWidth, SearchHeight}, vk::Format::eR8Unorm, usage,
               "SMAA search");

    const auto transition = [](vk::Image image, vk::ImageLayout from, vk::ImageLayout to,
                               vk::PipelineStageFlags2 src_stage, vk::AccessFlags2 src_access,
                               vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access) {
        return vk::ImageMemoryBarrier2{
            .srcStageMask = src_stage,
            .srcAccessMask = src_access,
            .dstStageMask = dst_stage,
            .dstAccessMask = dst_access,
            .oldLayout = from,
            .newLayout = to,
            .image = image,
            .subresourceRange = ColorRange,
        };
    };
    const std::array to_copy{
        transition(area_texture.image, vk::ImageLayout::eUndefined,
                   vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eNone,
                   vk::AccessFlagBits2::eNone, vk::PipelineStageFlagBits2::eCopy,
                   vk::AccessFlagBits2::eTransferWrite),
        transition(search_texture.image, vk::ImageLayout::eUndefined,
                   vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eNone,
                   vk::AccessFlagBits2::eNone, vk::PipelineStageFlagBits2::eCopy,
                   vk::AccessFlagBits2::eTransferWrite),
    };
    cmdbuf.pipelineBarrier2(
        {.imageMemoryBarrierCount = to_copy.size(), .pImageMemoryBarriers = to_copy.data()});

    const vk::BufferImageCopy area_copy{
        .bufferOffset = 0,
        .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
        .imageExtent = {AreaWidth, AreaHeight, 1},
    };
    const vk::BufferImageCopy search_copy{
        .bufferOffset = AreaBytes,
        .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
        .imageExtent = {SearchWidth, SearchHeight, 1},
    };
    cmdbuf.copyBufferToImage(staging_buffer, area_texture.image,
                             vk::ImageLayout::eTransferDstOptimal, area_copy);
    cmdbuf.copyBufferToImage(staging_buffer, search_texture.image,
                             vk::ImageLayout::eTransferDstOptimal, search_copy);

    const std::array to_read{
        transition(area_texture.image, vk::ImageLayout::eTransferDstOptimal,
                   vk::ImageLayout::eShaderReadOnlyOptimal, vk::PipelineStageFlagBits2::eCopy,
                   vk::AccessFlagBits2::eTransferWrite, vk::PipelineStageFlagBits2::eComputeShader,
                   vk::AccessFlagBits2::eShaderSampledRead),
        transition(search_texture.image, vk::ImageLayout::eTransferDstOptimal,
                   vk::ImageLayout::eShaderReadOnlyOptimal, vk::PipelineStageFlagBits2::eCopy,
                   vk::AccessFlagBits2::eTransferWrite, vk::PipelineStageFlagBits2::eComputeShader,
                   vk::AccessFlagBits2::eShaderSampledRead),
    };
    cmdbuf.pipelineBarrier2(
        {.imageMemoryBarrierCount = to_read.size(), .pImageMemoryBarriers = to_read.data()});
    tables_uploaded = true;
    return true;
}

void SmaaPass::Dispatch(vk::CommandBuffer cmdbuf, vk::Pipeline pipeline, vk::Extent2D size,
                        const Constants& constants, std::span<const vk::DescriptorImageInfo> images,
                        std::span<const u32> bindings) {
    std::array<vk::WriteDescriptorSet, 5> writes{};
    for (size_t i = 0; i < images.size(); ++i) {
        writes[i] = {
            .dstBinding = bindings[i],
            .descriptorCount = 1,
            .descriptorType = bindings[i] == BindOutput ? vk::DescriptorType::eStorageImage
                                                        : vk::DescriptorType::eCombinedImageSampler,
            .pImageInfo = &images[i],
        };
    }
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
    VideoCore::Skipcache::Framework::Instance().BumpForeignPipelineGen(1);
    VideoCore::Skipcache::Framework::Instance().BumpForeignPushGen(1);
    cmdbuf.pushDescriptorSetKHR(
        vk::PipelineBindPoint::eCompute, *pipeline_layout, 0,
        vk::ArrayProxy<const vk::WriteDescriptorSet>(u32(images.size()), writes.data()));
    cmdbuf.pushConstants(*pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(Constants),
                         &constants);
    cmdbuf.dispatch((size.width + GroupSize - 1) / GroupSize,
                    (size.height + GroupSize - 1) / GroupSize, 1);
}

vk::ImageView SmaaPass::Render(vk::CommandBuffer cmdbuf, vk::ImageView input, vk::Extent2D size,
                               Settings settings, bool linear_input) {
    if (!device || !settings.enable || size.width < 4 || size.height < 4) {
        return input;
    }
    const size_t preset_idx =
        std::min<size_t>(static_cast<size_t>(settings.preset), weights_pipelines.size() - 1);
    const auto preset = static_cast<Preset>(preset_idx);
    if (!EnsurePipelines(preset) || !UploadTables(cmdbuf)) {
        return input;
    }
    if (size != target_size || !bool(outputs.front().image)) {
        RecreateTargets(size);
    }

    Target& output = outputs[current_output];
    current_output = (current_output + 1) % u32(outputs.size());

    if (EmulatorSettings.IsVkHostMarkersEnabled()) {
        cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
            .pLabelName = "Host/SMAA",
        });
    }

    const vk::MemoryBarrier2 input_ready{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
    };
    const auto to_general = [](vk::Image image) {
        return vk::ImageMemoryBarrier2{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = image,
            .subresourceRange = ColorRange,
        };
    };
    const std::array entry{to_general(output.image), to_general(edges.image),
                           to_general(weights.image)};
    cmdbuf.pipelineBarrier2({
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &input_ready,
        .imageMemoryBarrierCount = entry.size(),
        .pImageMemoryBarriers = entry.data(),
    });

    const float threshold =
        settings.threshold >= 0.0f ? settings.threshold : DefaultThreshold(preset);
    const Constants constants{
        .metrics = {1.0f / float(size.width), 1.0f / float(size.height), float(size.width),
                    float(size.height)},
        .edge_threshold = threshold,
        .linear_input = linear_input ? 1u : 0u,
    };
    const auto sampled = [](vk::ImageView view, vk::ImageLayout layout) {
        return vk::DescriptorImageInfo{.imageView = view, .imageLayout = layout};
    };
    const auto pass_barrier = [&] {
        const vk::MemoryBarrier2 barrier{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead |
                             vk::AccessFlagBits2::eShaderStorageRead,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
    };
    const auto read_only = vk::ImageLayout::eShaderReadOnlyOptimal;
    const auto general = vk::ImageLayout::eGeneral;

    {
        const std::array images{sampled(input, read_only), sampled(*edges.view, general)};
        const std::array bindings{BindColor, BindOutput};
        Dispatch(cmdbuf, *edges_pipeline, size, constants, images, bindings);
    }
    pass_barrier();
    {
        const std::array images{sampled(*edges.view, general),
                                sampled(*area_texture.view, read_only),
                                sampled(*search_texture.view, read_only),
                                sampled(*weights.view, general)};
        const std::array bindings{BindAux, BindArea, BindSearch, BindOutput};
        Dispatch(cmdbuf, *weights_pipelines[preset_idx], size, constants, images, bindings);
    }
    pass_barrier();
    {
        const std::array images{sampled(input, read_only), sampled(*weights.view, general),
                                sampled(*output.view, general)};
        const std::array bindings{BindColor, BindAux, BindOutput};
        Dispatch(cmdbuf, *blend_pipeline, size, constants, images, bindings);
    }

    const vk::ImageMemoryBarrier2 to_read{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
        .oldLayout = vk::ImageLayout::eGeneral,
        .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
        .image = output.image,
        .subresourceRange = ColorRange,
    };
    cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_read});

    if (EmulatorSettings.IsVkHostMarkersEnabled()) {
        cmdbuf.endDebugUtilsLabelEXT();
    }

    return *output.view;
}

} // namespace Vulkan::HostPasses
