/*
 * Copyright (C) 2026 Q2RTX contributors
 * SPDX-License-Identifier: MIT
 *
 * Internal interface between the FSR 4.1.2 Vulkan backend and provider.
 */

#ifndef USVK_FSR4_INTERNAL_H
#define USVK_FSR4_INTERNAL_H

#include "usvk_fsr4.h"
#include "internal/usvk_fsr4_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct UsVkFsr4ExternalImageState {
    uint32_t structSize;
    VkImage image;
    VkImageView view;
    VkImageLayout layout;
    VkPipelineStageFlags stageMask;
    VkAccessFlags accessMask;
    VkImageLayout restoreLayout;
    VkPipelineStageFlags restoreStageMask;
    VkAccessFlags restoreAccessMask;
    VkImageAspectFlags aspectMask;
} UsVkFsr4ExternalImageState;

typedef struct UsVkFsr4BackendCreateInfo {
    VkDevice device;
    VkPhysicalDevice physicalDevice;
    const VkAllocationCallbacks *allocator;
    void *scratchBuffer;
    size_t scratchBufferSize;
    UsVkFsr4Variant variant;
    const UsVkFsr4ShaderBlob *shaders;
    uint32_t shaderCount;
    const void *modelInitializer;
    size_t modelInitializerSize;
} UsVkFsr4BackendCreateInfo;

size_t usvkFsr4BackendGetScratchSize(void);

VkResult usvkFsr4BackendCreateContext(
    const UsVkFsr4BackendCreateInfo *ci,
    FfxInterface *outInterface);

void usvkFsr4BackendDestroyContext(FfxInterface *iface);

VkResult usvkFsr4BackendBeginFrame(FfxInterface *iface, uint64_t frameId);
VkResult usvkFsr4BackendRetireFrame(FfxInterface *iface, uint64_t completedFrameId);

VkResult usvkFsr4BackendSetExternalImageState(
    FfxInterface *iface,
    const UsVkFsr4ExternalImageState *state);

VkImage usvkFsr4BackendGetImage(FfxInterface *iface, FfxResourceInternal ri);
uint32_t usvkFsr4BackendGetWidth(FfxInterface *iface, FfxResourceInternal ri);
uint32_t usvkFsr4BackendGetHeight(FfxInterface *iface, FfxResourceInternal ri);
int usvkFsr4BackendNeedsInitialTransition(FfxInterface *iface, FfxResourceInternal ri);
void usvkFsr4BackendMarkImageInitialized(FfxInterface *iface, FfxResourceInternal ri);
const void *usvkFsr4BackendGetModelInitializer(FfxInterface *iface, size_t *sizeBytes);
UsVkFsr4Variant usvkFsr4BackendGetVariant(FfxInterface *iface);

#ifdef __cplusplus
}
#endif

#endif /* USVK_FSR4_INTERNAL_H */
