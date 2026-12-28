/*
 * Copyright (C) 2026 Q2RTX contributors
 * SPDX-License-Identifier: MIT
 *
 * AMD FidelityFX Super Resolution 4.1.2 Vulkan schedule, asset loader,
 * and compute backend API.
 */

#ifndef USVK_FSR4_H
#define USVK_FSR4_H

#include "usvk_capabilities.h"

#ifdef __cplusplus
extern "C" {
#endif

#define USVK_FSR4_MODEL_PASS_COUNT 25u
#define USVK_FSR4_LITE_MODEL_PASS_COUNT 8u
#define USVK_FSR4_412_PASS_COUNT 29u
#define USVK_FSR4_412_LITE_PASS_COUNT 12u
#define USVK_FSR4_MAX_PASS_COUNT 29u
#define USVK_FSR4_MAX_TENSORS 17u
#define USVK_FSR4_LITE_TENSORS 9u

#define USVK_FSR4_412_INITIALIZER_BYTES 131072u
#define USVK_FSR4_LITE_INITIALIZER_BYTES 27392u
#define USVK_FSR4_MAX_OUTPUT_WIDTH 7680u
#define USVK_FSR4_MAX_OUTPUT_HEIGHT 4320u
#define USVK_FSR4_ASSET_NAME_MAX 256u

typedef struct UsVkFsr4Context UsVkFsr4Context;

typedef struct UsVkFsr4DispatchSize {
    uint32_t x;
    uint32_t y;
    uint32_t z;
} UsVkFsr4DispatchSize;

typedef struct UsVkFsr4Schedule {
    uint32_t alignedWidth;
    uint32_t alignedHeight;
    uint32_t tensorCount;
    uint32_t modelPassCount;
    uint32_t tensorSizes[USVK_FSR4_MAX_TENSORS][4];
    UsVkFsr4DispatchSize pre;
    UsVkFsr4DispatchSize model[USVK_FSR4_MODEL_PASS_COUNT];
    UsVkFsr4DispatchSize post;
    UsVkFsr4DispatchSize rcas;
} UsVkFsr4Schedule;

typedef struct UsVkFsr4SpdSchedule {
    UsVkFsr4DispatchSize dispatch;
    uint32_t workgroupCount;
    uint32_t mipCount;
} UsVkFsr4SpdSchedule;

typedef struct UsVkFsr4AssetSet {
    UsVkFsr4Variant variant;
    UsVkQualityPreset quality;
    uint32_t modelPassCount;
    size_t expectedInitializerBytes;
    char tier[16];
    char pre[USVK_FSR4_ASSET_NAME_MAX];
    char model[USVK_FSR4_MODEL_PASS_COUNT][USVK_FSR4_ASSET_NAME_MAX];
    char post[USVK_FSR4_ASSET_NAME_MAX];
    char rcas[USVK_FSR4_ASSET_NAME_MAX];
    char spdAutoExposure[USVK_FSR4_ASSET_NAME_MAX];
    char initializer[USVK_FSR4_ASSET_NAME_MAX];
} UsVkFsr4AssetSet;

typedef struct UsVkFsr4ShaderBlob {
    const uint32_t *spirv;
    size_t sizeBytes;
    const char *entryPoint;
} UsVkFsr4ShaderBlob;

typedef struct UsVkFsr4ShaderSet {
    UsVkFsr4Variant variant;
    uint32_t passCount;
    UsVkFsr4ShaderBlob passes[USVK_FSR4_MAX_PASS_COUNT];
    const void *modelInitializer;
    size_t modelInitializerSize;
    void *ownedBuffers[USVK_FSR4_MAX_PASS_COUNT + 1u];
    size_t ownedBufferCount;
} UsVkFsr4ShaderSet;

typedef struct UsVkFsr4CreateInfo {
    VkInstance instance;
    VkPhysicalDevice physicalDevice;
    VkDevice device;
    const VkAllocationCallbacks *allocator;
    UsVkFsr4Variant variant;
    UsVkQualityPreset quality;
    UsVkExtent2D maxRenderSize;
    UsVkExtent2D maxOutputSize;
    bool hdrInput;
    bool depthInverted;
    bool depthInfinite;
    bool autoExposure;
    bool enableSharpening;
    const UsVkFsr4ShaderSet *shaders;
    const UsVkAssetLoader *assetLoader;
} UsVkFsr4CreateInfo;

typedef struct UsVkFsr4DispatchDesc {
    VkCommandBuffer commandBuffer;
    UsVkImage color;
    UsVkImage depth;
    UsVkImage motionVectors;
    UsVkImage reactiveMask;
    UsVkImage transparencyAndComposition;
    UsVkImage exposure;
    UsVkImage output;
    UsVkExtent2D renderSize;
    UsVkExtent2D outputSize;
    UsVkFloat2 jitterOffset;
    UsVkFloat2 motionVectorScale;
    float cameraNear;
    float cameraFar;
    float cameraFovVerticalRadians;
    float viewSpaceToMeters;
    float frameTimeMilliseconds;
    float preExposure;
    float sharpness;
    bool reset;
    uint64_t frameIndex;
} UsVkFsr4DispatchDesc;

const char *usvkFsr4GetVariantDirName(UsVkFsr4Variant variant);
const char *usvkFsr4GetVariantDisplayName(UsVkFsr4Variant variant);
const char *usvkFsr4GetModelPresetName(UsVkQualityPreset quality);
UsVkQualityPreset usvkFsr4SelectModelPreset(uint32_t renderWidth, uint32_t outputWidth);
uint32_t usvkFsr4GetPassCount(UsVkFsr4Variant variant);
size_t usvkFsr4GetInitializerByteSize(UsVkFsr4Variant variant);
size_t usvkFsr4GetScratchSize(UsVkFsr4Variant variant, uint32_t maxOutputWidth, uint32_t maxOutputHeight);

const char *usvkFsr4SelectAssetTier(uint32_t outputWidth, uint32_t outputHeight);
bool usvkFsr4BuildAssetSet(
    UsVkFsr4Variant variant,
    UsVkQualityPreset quality,
    uint32_t outputWidth,
    uint32_t outputHeight,
    UsVkFsr4AssetSet *outAssets);

bool usvkFsr4BuildSchedule(
    UsVkFsr4Variant variant,
    uint32_t outputWidth,
    uint32_t outputHeight,
    uint32_t maxOutputWidth,
    uint32_t maxOutputHeight,
    UsVkFsr4Schedule *outSchedule);

bool usvkFsr4BuildSpdSchedule(
    uint32_t renderWidth,
    uint32_t renderHeight,
    UsVkFsr4SpdSchedule *outSchedule);

UsVkResult usvkFsr4LoadShaderSet(
    UsVkFsr4Variant variant,
    UsVkQualityPreset quality,
    uint32_t maxOutputWidth,
    uint32_t maxOutputHeight,
    const UsVkAssetLoader *loader,
    UsVkFsr4ShaderSet *outSet);

void usvkFsr4FreeShaderSet(
    UsVkFsr4ShaderSet *set,
    const UsVkAssetLoader *loader);

UsVkResult usvkFsr4ValidateShaderLayout(
    UsVkFsr4Variant variant,
    const UsVkFsr4ShaderBlob *shader,
    uint32_t passIndex);

UsVkResult usvkFsr4ValidateShaderSet(
    const UsVkFsr4ShaderSet *set,
    uint32_t *outFirstInvalidPass);

UsVkResult usvkFsr4Create(
    const UsVkFsr4CreateInfo *info,
    UsVkFsr4Context **outContext);

UsVkResult usvkFsr4Dispatch(
    UsVkFsr4Context *context,
    const UsVkFsr4DispatchDesc *desc);

UsVkResult usvkFsr4RetireFrame(
    UsVkFsr4Context *context,
    uint64_t completedFrameIndex);

UsVkResult usvkFsr4GetMemoryUsage(
    const UsVkFsr4Context *context,
    uint64_t *outDeviceBytes,
    uint64_t *outHostBytes);

void usvkFsr4Destroy(UsVkFsr4Context *context);

#ifdef __cplusplus
}
#endif

#endif /* USVK_FSR4_H */
