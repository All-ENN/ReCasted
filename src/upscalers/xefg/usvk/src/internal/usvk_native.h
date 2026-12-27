/*
 * Copyright (C) 2026 Q2RTX contributors
 * SPDX-License-Identifier: MIT
 *
 * Small Vulkan helpers shared by the library's native compute providers.
 */

#ifndef USVK_NATIVE_H
#define USVK_NATIVE_H

#include "usvk_capabilities.h"
#include "usvk_types.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <future>
#include <vector>

namespace usvk {

struct Device {
    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    uint64_t bytes = 0; /* device-local memory allocated so far */
};

struct Image {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
};

struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceAddress address = 0;
    void *mapped = nullptr;
};

struct ImageBinding {
    VkSampler sampler = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkImageLayout layout = VK_IMAGE_LAYOUT_GENERAL;
};

template <typename T>
void put(uint8_t *block, uint32_t offset, T value)
{
    std::memcpy(block + offset, &value, sizeof(value));
}

template <typename T>
void put2(uint8_t *block, uint32_t offset, T x, T y)
{
    put(block, offset, x);
    put(block, offset + uint32_t(sizeof(T)), y);
}

bool createBuffer(Device *d, VkDeviceSize size, bool host, Buffer *out);
bool createImage(Device *d, uint32_t width, uint32_t height, VkFormat format, Image *out,
    uint32_t mips = 1, bool storage = true, uint32_t layers = 0); /* layers: 0 for a plain 2D image, else an array whose views may reinterpret it */
bool createSetLayout(VkDevice device, uint32_t textures, uint32_t surfaces, VkDescriptorSetLayout *out);
bool createPipelineLayout(VkDevice device, VkDescriptorSetLayout set, uint32_t pushBytes, VkPipelineLayout *out);
VkPipeline createPipeline(VkDevice device, const void *code, size_t size, VkPipelineLayout layout, bool wave32,
    std::vector<uint32_t> constants = {});

/* Compiles faster replacements for working pipelines without holding up the application. */
class PipelineUpgrades {
public:
    void add(VkDevice device, VkPipeline *slot, const void *code, size_t size, VkPipelineLayout layout,
        std::vector<uint32_t> constants);
    /* Once per recorded frame. Replaced pipelines live on for `slots` more frames. */
    void apply(VkDevice device, uint32_t slots);
    /* Waits for compilers still running. */
    void destroy(VkDevice device);

private:
    struct Upgrade { VkPipeline *slot; std::future<VkPipeline> result; };
    struct Retired { VkPipeline pipeline; uint32_t frames; };
    std::vector<Upgrade> pending;
    std::vector<Retired> retired;
};

/* Whether 16x16 matrices of binary16 can be multiplied by subgroups of 32. */
bool supportsLayerMatrices(VkInstance instance, VkPhysicalDevice physicalDevice, const UsVkGpuCapabilities *caps);

/* Textures take the first bindings and storage images the rest. */
void writeSet(VkDevice device, VkDescriptorSet set, const ImageBinding *images, uint32_t textures, uint32_t surfaces);

/* Makes earlier writes visible to compute shaders. */
void memoryBarrier(VkCommandBuffer cmd, VkPipelineStageFlags srcStage, VkAccessFlags srcAccess);

/* Moves new images to GENERAL and clears them. */
void clearImages(VkCommandBuffer cmd, const std::vector<const Image *> &images);

void destroy(VkDevice device, Buffer *buffer);
void destroy(VkDevice device, Image *image);

} // namespace usvk

#endif /* USVK_NATIVE_H */
