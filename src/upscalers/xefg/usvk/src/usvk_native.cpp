/*
 * Copyright (C) 2026 Q2RTX contributors
 * SPDX-License-Identifier: MIT
 */

#include "internal/usvk_native.h"
#include "internal/usvk_backend_common.h"

#include <chrono>

namespace usvk {

bool createBuffer(Device *d, VkDeviceSize size, bool host, Buffer *out)
{
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = size;
    info.usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (vkCreateBuffer(d->device, &info, nullptr, &out->buffer) != VK_SUCCESS)
        return false;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(d->device, out->buffer, &req);
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(d->physicalDevice, &props);
    UsVkMemorySelectionInput select{};
    select.memoryTypeBits = req.memoryTypeBits;
    select.requiredFlags = host
        ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
        : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    const uint32_t type = usvkSelectMemoryTypeIndex(&props, &select);
    if (type == UINT32_MAX)
        return false;
    VkMemoryAllocateFlagsInfo flags{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    flags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &flags, req.size, type};
    if (vkAllocateMemory(d->device, &alloc, nullptr, &out->memory) != VK_SUCCESS ||
        vkBindBufferMemory(d->device, out->buffer, out->memory, 0) != VK_SUCCESS)
        return false;
    if (host && vkMapMemory(d->device, out->memory, 0, VK_WHOLE_SIZE, 0, &out->mapped) != VK_SUCCESS)
        return false;
    if (!host)
        d->bytes += req.size;
    VkBufferDeviceAddressInfo address{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, out->buffer};
    out->address = vkGetBufferDeviceAddress(d->device, &address);
    return out->address != 0;
}

bool createImage(Device *d, uint32_t width, uint32_t height, VkFormat format, Image *out,
    uint32_t mips, bool storage, uint32_t layers)
{
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = {width, height, 1};
    info.mipLevels = mips;
    info.arrayLayers = layers ? layers : 1u;
    info.flags = layers ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0u;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
        (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0u);
    if (vkCreateImage(d->device, &info, nullptr, &out->image) != VK_SUCCESS)
        return false;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(d->device, out->image, &req);
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(d->physicalDevice, &props);
    UsVkMemorySelectionInput select{};
    select.memoryTypeBits = req.memoryTypeBits;
    select.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    const uint32_t type = usvkSelectMemoryTypeIndex(&props, &select);
    if (type == UINT32_MAX)
        return false;
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, req.size, type};
    if (vkAllocateMemory(d->device, &alloc, nullptr, &out->memory) != VK_SUCCESS ||
        vkBindImageMemory(d->device, out->image, out->memory, 0) != VK_SUCCESS)
        return false;
    d->bytes += req.size;
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = out->image;
    view.viewType = layers ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    view.format = format;
    view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, mips, 0, layers ? layers : 1u};
    return vkCreateImageView(d->device, &view, nullptr, &out->view) == VK_SUCCESS;
}

bool supportsLayerMatrices(VkInstance instance, VkPhysicalDevice physicalDevice, const UsVkGpuCapabilities *caps)
{
    if (!caps->supportsCooperativeMatrix || !caps->supportsSubgroupSizeControl ||
        !caps->supportsComputeFullSubgroups || caps->minSubgroupSize > 32u || caps->maxSubgroupSize < 32u)
        return false;
    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(physicalDevice, &properties);
    if (properties.limits.maxComputeSharedMemorySize < 32768u)
        return false;
    const auto query = reinterpret_cast<PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR>(
        vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR"));
    uint32_t count = 0;
    if (!query || query(physicalDevice, &count, nullptr) != VK_SUCCESS || !count)
        return false;
    std::vector<VkCooperativeMatrixPropertiesKHR> props(count, {VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR});
    if (query(physicalDevice, &count, props.data()) < VK_SUCCESS)
        return false;
    for (const auto &p : props) {
        if (p.MSize == 16 && p.NSize == 16 && p.KSize == 16 && p.scope == VK_SCOPE_SUBGROUP_KHR &&
            p.AType == VK_COMPONENT_TYPE_FLOAT16_KHR && p.BType == VK_COMPONENT_TYPE_FLOAT16_KHR &&
            p.CType == VK_COMPONENT_TYPE_FLOAT16_KHR && p.ResultType == VK_COMPONENT_TYPE_FLOAT16_KHR)
            return true;
    }
    return false;
}

bool createSetLayout(VkDevice device, uint32_t textures, uint32_t surfaces, VkDescriptorSetLayout *out)
{
    std::array<VkDescriptorSetLayoutBinding, 16> bindings{};
    const uint32_t count = textures + surfaces;
    for (uint32_t i = 0; i < count; ++i) {
        bindings[i].binding = i;
        bindings[i].descriptorType = i < textures
            ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    info.bindingCount = count;
    info.pBindings = bindings.data();
    return vkCreateDescriptorSetLayout(device, &info, nullptr, out) == VK_SUCCESS;
}

bool createPipelineLayout(VkDevice device, VkDescriptorSetLayout set, uint32_t pushBytes, VkPipelineLayout *out)
{
    const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, pushBytes};
    VkPipelineLayoutCreateInfo info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    info.setLayoutCount = set ? 1u : 0u;
    info.pSetLayouts = &set;
    info.pushConstantRangeCount = 1;
    info.pPushConstantRanges = &range;
    return vkCreatePipelineLayout(device, &info, nullptr, out) == VK_SUCCESS;
}

static uint32_t localWidth(const uint32_t *words, size_t count)
{
    for (size_t at = 5; at < count && words[at] >> 16; at += words[at] >> 16)
        if ((words[at] & 0xffffu) == 16u && at + 3 < count && words[at + 2] == 17u)
            return words[at + 3]; /* OpExecutionMode LocalSize */
    return 0;
}

VkPipeline createPipeline(VkDevice device, const void *code, size_t size, VkPipelineLayout layout, bool wave32,
    std::vector<uint32_t> constants)
{
    VkShaderModuleCreateInfo moduleInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    moduleInfo.codeSize = size;
    moduleInfo.pCode = static_cast<const uint32_t *>(code);
    VkShaderModule module = VK_NULL_HANDLE;
    if (vkCreateShaderModule(device, &moduleInfo, nullptr, &module) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo subgroup{
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO};
    subgroup.requiredSubgroupSize = 32;
    VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    info.layout = layout;
    info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    info.stage.module = module;
    info.stage.pName = "main";
    std::vector<VkSpecializationMapEntry> entries;
    for (uint32_t i = 0; i < constants.size(); ++i)
        entries.push_back({i, i * 4u, 4u});
    const VkSpecializationInfo specialization{
        uint32_t(entries.size()), entries.data(), constants.size() * 4u, constants.data()};
    if (!constants.empty())
        info.stage.pSpecializationInfo = &specialization;
    if (wave32) {
        /* Only valid for whole subgroups' worth of invocations; the others do not care. */
        if (localWidth(moduleInfo.pCode, size / 4u) % 32u == 0u)
            info.stage.flags = VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT;
        info.stage.pNext = &subgroup;
    }
    VkPipeline pipeline = VK_NULL_HANDLE;
    if (vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline) != VK_SUCCESS)
        pipeline = VK_NULL_HANDLE;
    vkDestroyShaderModule(device, module, nullptr);
    return pipeline;
}

void PipelineUpgrades::add(VkDevice device, VkPipeline *slot, const void *code, size_t size, VkPipelineLayout layout,
    std::vector<uint32_t> constants)
{
    pending.push_back({slot, std::async(std::launch::async, createPipeline, device, code, size, layout, false, constants)});
}

void PipelineUpgrades::apply(VkDevice device, uint32_t slots)
{
    for (size_t i = 0; i < retired.size();) {
        if (retired[i].frames-- > 0) {
            ++i;
            continue;
        }
        vkDestroyPipeline(device, retired[i].pipeline, nullptr);
        retired.erase(retired.begin() + ptrdiff_t(i));
    }
    for (size_t i = 0; i < pending.size();) {
        if (pending[i].result.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            ++i;
            continue;
        }
        if (const VkPipeline faster = pending[i].result.get()) {
            retired.push_back({*pending[i].slot, slots});
            *pending[i].slot = faster;
        }
        pending.erase(pending.begin() + ptrdiff_t(i));
    }
}

void PipelineUpgrades::destroy(VkDevice device)
{
    for (Upgrade &upgrade : pending)
        vkDestroyPipeline(device, upgrade.result.get(), nullptr);
    for (const Retired &old : retired)
        vkDestroyPipeline(device, old.pipeline, nullptr);
    pending.clear();
    retired.clear();
}

void writeSet(VkDevice device, VkDescriptorSet set, const ImageBinding *images, uint32_t textures, uint32_t surfaces)
{
    std::array<VkDescriptorImageInfo, 16> infos{};
    std::array<VkWriteDescriptorSet, 16> writes{};
    for (uint32_t i = 0; i < textures + surfaces; ++i) {
        infos[i] = {images[i].sampler, images[i].view, images[i].layout};
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = i < textures
            ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[i].pImageInfo = &infos[i];
    }
    vkUpdateDescriptorSets(device, textures + surfaces, writes.data(), 0, nullptr);
}

void memoryBarrier(VkCommandBuffer cmd, VkPipelineStageFlags srcStage, VkAccessFlags srcAccess)
{
    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    barrier.srcAccessMask = srcAccess;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, srcStage, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
}

void clearImages(VkCommandBuffer cmd, const std::vector<const Image *> &images)
{
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS};
    std::vector<VkImageMemoryBarrier> barriers(images.size(), {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER});
    for (size_t i = 0; i < images.size(); ++i) {
        barriers[i].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barriers[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barriers[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        barriers[i].srcQueueFamilyIndex = barriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barriers[i].image = images[i]->image;
        barriers[i].subresourceRange = range;
    }
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 0, nullptr, 0, nullptr, uint32_t(barriers.size()), barriers.data());
    const VkClearColorValue zero{};
    for (const Image *image : images)
        vkCmdClearColorImage(cmd, image->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
    memoryBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
}

void destroy(VkDevice device, Buffer *buffer)
{
    vkDestroyBuffer(device, buffer->buffer, nullptr);
    vkFreeMemory(device, buffer->memory, nullptr);
    *buffer = {};
}

void destroy(VkDevice device, Image *image)
{
    vkDestroyImageView(device, image->view, nullptr);
    vkDestroyImage(device, image->image, nullptr);
    vkFreeMemory(device, image->memory, nullptr);
    *image = {};
}

} // namespace usvk
