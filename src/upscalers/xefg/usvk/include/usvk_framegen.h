/*
 * Copyright (C) 2026 Q2RTX contributors
 * SPDX-License-Identifier: MIT
 *
 * AMD FidelityFX Frame Generation 3.1.6 Vulkan API and swapchain
 * pacing / multi-frame presentation planning helpers.
 */

#ifndef USVK_FRAMEGEN_H
#define USVK_FRAMEGEN_H

#include "usvk_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct UsVkFrameGenContext UsVkFrameGenContext;

typedef enum UsVkFrameGenTransferFunction {
    USVK_FRAMEGEN_TRANSFER_SRGB = 0,
    USVK_FRAMEGEN_TRANSFER_GAMMA22 = 1,
    USVK_FRAMEGEN_TRANSFER_PQ = 2,
    USVK_FRAMEGEN_TRANSFER_SCRGB = 3
} UsVkFrameGenTransferFunction;

enum {
    USVK_FRAMEGEN_FLAG_ASYNC_WORKLOAD = 1u << 0,
    USVK_FRAMEGEN_FLAG_DEPTH_INVERTED = 1u << 1,
    USVK_FRAMEGEN_FLAG_DISPLAY_RES_MOTION_VECTORS = 1u << 2,
    USVK_FRAMEGEN_FLAG_MV_JITTER_CANCELLATION = 1u << 3,
    /* Colour images hold linear light rather than display-encoded values. Used by the DLSS and XeSS backends. */
    USVK_FRAMEGEN_FLAG_LINEAR_COLOR = 1u << 4
};

typedef enum UsVkFrameGenBackend {
    USVK_FRAMEGEN_BACKEND_FSR3 = 0,
    USVK_FRAMEGEN_BACKEND_FSR4_ML = 1,
    USVK_FRAMEGEN_BACKEND_DLSS = 2,
    USVK_FRAMEGEN_BACKEND_XESS = 3,
    USVK_FRAMEGEN_BACKEND_COUNT
} UsVkFrameGenBackend;

typedef struct UsVkFrameGenImage {
    VkImage image;
    VkFormat format;
    uint32_t width;
    uint32_t height;
    VkImageLayout layout;
    VkImageUsageFlags usage;
    VkImageView existingView; /* Optional host-owned view (reused directly when non-null). */
} UsVkFrameGenImage;

typedef struct UsVkFrameGenCreateInfo {
    VkPhysicalDevice physicalDevice;
    VkDevice device;
    uint32_t maxRenderWidth;
    uint32_t maxRenderHeight;
    uint32_t displayWidth;
    uint32_t displayHeight;
    VkFormat colorFormat;
    uint32_t flags;
    UsVkFrameGenBackend backend;
    const UsVkAssetLoader *assetLoader;
} UsVkFrameGenCreateInfo;

typedef struct UsVkFrameGenPrepareDesc {
    VkCommandBuffer commandBuffer;
    uint64_t frameIndex;
    uint32_t renderWidth;
    uint32_t renderHeight;
    float jitterOffsetX;
    float jitterOffsetY;
    float motionVectorScaleX;
    float motionVectorScaleY;
    float frameTimeMilliseconds;
    float cameraNear;
    float cameraFar;
    float viewSpaceToMeters;
    float cameraVerticalFovRadians;
    float cameraPosition[3];
    float cameraUp[3];
    float cameraRight[3];
    float cameraForward[3];
    UsVkFrameGenTransferFunction transferFunction;
    float minLuminance;
    float maxLuminance;
    bool reset;
    UsVkFrameGenImage color;
    UsVkFrameGenImage depth;
    UsVkFrameGenImage motionVectors;
} UsVkFrameGenPrepareDesc;

typedef struct UsVkFrameGenDispatchDesc {
    VkCommandBuffer commandBuffer;
    uint64_t frameIndex;
    uint32_t displayWidth;
    uint32_t displayHeight;
    uint32_t interpolationX;
    uint32_t interpolationY;
    uint32_t interpolationWidth;
    uint32_t interpolationHeight;
    float frameTimeMilliseconds;
    float cameraNear;
    float cameraFar;
    float viewSpaceToMeters;
    float cameraVerticalFovRadians;
    UsVkFrameGenTransferFunction transferFunction;
    float minLuminance;
    float maxLuminance;
    bool reset;
    UsVkFrameGenImage color;
    UsVkFrameGenImage output;
    UsVkFrameGenImage distortionField;
    /* Where between the previous (0) and current (1) frame to generate; 0 means halfway.
     * A backend may be dispatched up to USVK_FRAMEGEN_MAX_SLOTS - 1 times per prepared frame. */
    float interpolationPhase;
} UsVkFrameGenDispatchDesc;

UsVkResult usvkFrameGenCreate(
    const UsVkFrameGenCreateInfo *info,
    UsVkFrameGenContext **outContext);

UsVkResult usvkFrameGenPrepare(
    UsVkFrameGenContext *context,
    const UsVkFrameGenPrepareDesc *desc);

UsVkResult usvkFrameGenDispatch(
    UsVkFrameGenContext *context,
    const UsVkFrameGenDispatchDesc *desc);

UsVkResult usvkFrameGenRetireFrame(
    UsVkFrameGenContext *context,
    uint64_t completedFrameIndex);

UsVkResult usvkFrameGenGetMemoryUsage(
    const UsVkFrameGenContext *context,
    uint64_t *outTotalBytes,
    uint64_t *outAliasableBytes);

void usvkFrameGenDestroy(UsVkFrameGenContext *context);

/* Swapchain pacing and presentation planning policy helpers */
#define USVK_FRAMEGEN_MAX_SLOTS 6u

typedef enum UsVkFrameGenSyncPolicy {
    USVK_FRAMEGEN_SYNC_STRICT_FIFO = 0,
    USVK_FRAMEGEN_SYNC_RELAXED_FIFO = 1
} UsVkFrameGenSyncPolicy;

typedef VkResult (*UsVkFrameGenAcquireImageFn)(
    void *userData, VkSemaphore signalSemaphore, uint32_t *outImageIndex);

typedef struct UsVkFrameGenAcquiredPair {
    uint32_t generatedImageIndex;
    uint32_t realImageIndex;
    VkSemaphore generatedAvailableSemaphore;
    VkSemaphore realAvailableSemaphore;
    VkResult generatedAcquireResult;
    VkResult realAcquireResult;
    bool generatedImageAcquired;
    bool realImageAcquired;
    bool paired;
} UsVkFrameGenAcquiredPair;

typedef struct UsVkFrameGenPresentSlot {
    uint32_t imageIndex;
    VkSemaphore imageAvailableSemaphore;
    bool useInterpolatedScene;
} UsVkFrameGenPresentSlot;

typedef struct UsVkFrameGenPresentPlan {
    UsVkFrameGenPresentSlot slots[2];
    uint32_t slotCount;
} UsVkFrameGenPresentPlan;

typedef struct UsVkFrameGenMultiPresentPlan {
    UsVkFrameGenPresentSlot slots[USVK_FRAMEGEN_MAX_SLOTS];
    float interpolationPhases[USVK_FRAMEGEN_MAX_SLOTS];
    uint32_t slotCount;
    uint32_t multiplier;
} UsVkFrameGenMultiPresentPlan;

VkPresentModeKHR usvkFrameGenSelectPresentModeEx(
    bool frameGenerationEnabled,
    bool vsyncEnabled,
    UsVkFrameGenSyncPolicy syncPolicy,
    const VkPresentModeKHR *availableModes,
    uint32_t availableModeCount);

VkPresentModeKHR usvkFrameGenSelectPresentMode(
    bool frameGenerationEnabled,
    bool vsyncEnabled,
    const VkPresentModeKHR *availableModes,
    uint32_t availableModeCount);

/* Most frames shown per rendered frame: all current backends allow 6. */
uint32_t usvkFrameGenMaxMultiplier(UsVkFrameGenBackend backend);

/* Acquires up to `count` images, one semaphore each, stopping early when no more can be had.
 * Every image counted in outAcquired is held by the caller, whatever the result. */
VkResult usvkFrameGenAcquireImages(
    UsVkFrameGenAcquireImageFn acquireImage,
    void *userData,
    const VkSemaphore *availableSemaphores,
    uint32_t count,
    uint32_t swapchainImageCount,
    uint32_t *outImageIndices,
    uint32_t *outAcquired);

uint32_t usvkFrameGenRequiredImageCount(
    uint32_t minImageCount,
    bool frameGenerationEnabled);

uint32_t usvkFrameGenRequestedImageCount(
    uint32_t minImageCount,
    uint32_t maxImageCount,
    bool frameGenerationEnabled);

bool usvkFrameGenValidateAcquiredPair(
    uint32_t generatedImageIndex,
    uint32_t realImageIndex,
    uint32_t swapchainImageCount);

VkResult usvkFrameGenAcquirePair(
    UsVkFrameGenAcquireImageFn acquireImage,
    void *userData,
    VkSemaphore generatedAvailableSemaphore,
    VkSemaphore realAvailableSemaphore,
    uint32_t swapchainImageCount,
    UsVkFrameGenAcquiredPair *outPair);

bool usvkFrameGenBuildPresentPlan(
    const UsVkFrameGenAcquiredPair *acquiredPair,
    bool interpolationDispatched,
    bool reset,
    UsVkFrameGenPresentPlan *outPlan);

bool usvkFrameGenShouldPresentGenerated(
    bool interpolationDispatched,
    bool reset);

bool usvkFrameGenTransitionNeedsQuiescence(
    bool wasActive,
    bool isActive);

size_t usvkFrameGenRenderFinishedSemaphoreIndex(
    uint32_t imageIndex,
    uint32_t gpuIndex,
    uint32_t deviceCount);

uint32_t usvkFrameGenRequiredImageCountMulti(
    uint32_t minImageCount,
    uint32_t multiplier,
    bool frameGenerationEnabled);

uint32_t usvkFrameGenRequestedImageCountMulti(
    uint32_t minImageCount,
    uint32_t maxImageCount,
    uint32_t multiplier,
    bool frameGenerationEnabled);

bool usvkFrameGenBuildMultiPresentPlan(
    uint32_t multiplier,
    const uint32_t *acquiredImageIndices,
    const VkSemaphore *acquiredSemaphores,
    uint32_t acquiredCount,
    bool interpolationDispatched,
    bool reset,
    UsVkFrameGenMultiPresentPlan *outPlan);

#ifdef __cplusplus
}
#endif

#endif /* USVK_FRAMEGEN_H */
