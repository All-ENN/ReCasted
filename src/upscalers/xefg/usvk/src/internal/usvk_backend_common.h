/*
 * Copyright (C) 2026 Q2RTX contributors
 * SPDX-License-Identifier: MIT
 *
 * Private internal backend bridge types shared across internal compute backends
 * (dlss, xess, sgsr2, nis, fsr3 bridge, dlss_nr). Never exposed in public headers.
 */

#ifndef USVK_BACKEND_COMMON_H
#define USVK_BACKEND_COMMON_H

#include "usvk_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum FfxVkPortableResult {
    FFX_VK_PORTABLE_OK = 0,
    FFX_VK_PORTABLE_ERROR_INVALID_POINTER = -1,
    FFX_VK_PORTABLE_ERROR_INVALID_STRUCT_SIZE = -2,
    FFX_VK_PORTABLE_ERROR_INVALID_ARGUMENT = -3,
    FFX_VK_PORTABLE_ERROR_UNSUPPORTED = -4,
    FFX_VK_PORTABLE_ERROR_OUT_OF_MEMORY = -5,
    FFX_VK_PORTABLE_ERROR_BACKEND = -6,
    FFX_VK_PORTABLE_ERROR_VULKAN = -7
} FfxVkPortableResult;

typedef enum FfxVkPortableResourceStates {
    FFX_VK_PORTABLE_RESOURCE_STATE_UNDEFINED = 0,
    FFX_VK_PORTABLE_RESOURCE_STATE_COMMON = 1 << 0,
    FFX_VK_PORTABLE_RESOURCE_STATE_UNORDERED_ACCESS = 1 << 1,
    FFX_VK_PORTABLE_RESOURCE_STATE_COMPUTE_READ = 1 << 2,
    FFX_VK_PORTABLE_RESOURCE_STATE_COPY_SRC = 1 << 3,
    FFX_VK_PORTABLE_RESOURCE_STATE_COPY_DEST = 1 << 4,
    FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ = 1 << 5
} FfxVkPortableResourceStates;

typedef struct FfxVkPortableExtent2D {
    uint32_t width;
    uint32_t height;
} FfxVkPortableExtent2D;

typedef struct FfxVkPortableFloat2 {
    float x;
    float y;
} FfxVkPortableFloat2;

typedef struct FfxVkPortableFloat3 {
    float x;
    float y;
    float z;
} FfxVkPortableFloat3;

typedef struct FfxVkPortableImage {
    uint32_t structSize;
    VkImage image;
    VkFormat format;
    VkExtent2D extent;
    uint32_t mipCount;
    uint32_t arrayLayers;
    VkImageUsageFlags usage;
    VkImageAspectFlags aspect;
    FfxVkPortableResourceStates state;
    VkImageView view;
    VkImageLayout layout;
} FfxVkPortableImage;

/* The layout an input was handed over in; callers that leave it out mean GENERAL. */
static inline VkImageLayout sampled_layout(const FfxVkPortableImage *image)
{
    return image->layout != VK_IMAGE_LAYOUT_UNDEFINED ? image->layout : VK_IMAGE_LAYOUT_GENERAL;
}

typedef struct FfxVkPortableBuffer {
    uint32_t structSize;
    VkBuffer buffer;
    uint64_t offset;
    uint64_t size;
    VkBufferUsageFlags usage;
    FfxVkPortableResourceStates state;
} FfxVkPortableBuffer;

typedef struct FfxVkPortableDeviceInfo {
    uint32_t structSize;
    VkInstance instance;
    VkPhysicalDevice physicalDevice;
    VkDevice device;
    VkQueue graphicsQueue;
    uint32_t graphicsQueueFamilyIndex;
    PFN_vkGetDeviceProcAddr getDeviceProcAddr;
    VkBool32 deviceCoherentMemoryEnabled;
    const VkAllocationCallbacks *allocationCallbacks;
} FfxVkPortableDeviceInfo;

static inline uint32_t ffxVkSelectMemoryTypeIndex(
    const VkPhysicalDeviceMemoryProperties *memProps,
    uint32_t memoryTypeBits,
    VkMemoryPropertyFlags requiredFlags,
    VkBool32 allowDeviceCoherent,
    VkMemoryPropertyFlags *outSelectedFlags)
{
    UsVkMemorySelectionInput input = {
        memoryTypeBits,
        requiredFlags,
        0u,
        allowDeviceCoherent,
        outSelectedFlags
    };
    return usvkSelectMemoryTypeIndex(memProps, &input);
}

#ifdef __cplusplus
}
#endif

#endif /* USVK_BACKEND_COMMON_H */
