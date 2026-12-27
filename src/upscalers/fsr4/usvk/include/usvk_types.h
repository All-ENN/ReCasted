/*
 * Copyright (C) 2026 Q2RTX contributors
 * SPDX-License-Identifier: MIT
 *
 * Shared Vulkan types, result codes, asset loader interface, memory selection,
 * projection math, and temporal lifecycle helpers.
 */

#ifndef USVK_TYPES_H
#define USVK_TYPES_H

#include <vulkan/vulkan.h>
#include "usvk_catalog.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Older distro vulkan_core.h headers may lack VK_KHR_compute_shader_derivatives. */
#ifndef VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME
#define VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME "VK_KHR_compute_shader_derivatives"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR ((VkStructureType)1000201000)
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_PROPERTIES_KHR ((VkStructureType)1000511000)

typedef struct VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR {
    VkStructureType sType;
    void *pNext;
    VkBool32 computeDerivativeGroupQuads;
    VkBool32 computeDerivativeGroupLinear;
} VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR;

typedef struct VkPhysicalDeviceComputeShaderDerivativesPropertiesKHR {
    VkStructureType sType;
    void *pNext;
    VkBool32 meshAndTaskShaderDerivatives;
} VkPhysicalDeviceComputeShaderDerivativesPropertiesKHR;
#endif

#ifndef VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME
#define VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME "VK_KHR_cooperative_matrix"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR ((VkStructureType)1000506000)
typedef struct VkPhysicalDeviceCooperativeMatrixFeaturesKHR {
    VkStructureType sType;
    void *pNext;
    VkBool32 cooperativeMatrix;
    VkBool32 cooperativeMatrixRobustBufferAccess;
} VkPhysicalDeviceCooperativeMatrixFeaturesKHR;
#endif

#ifndef VK_EXT_SHADER_FLOAT8_EXTENSION_NAME
#define VK_EXT_SHADER_FLOAT8_EXTENSION_NAME "VK_EXT_shader_float8"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT ((VkStructureType)1000567000)
#define VK_COMPONENT_TYPE_FLOAT8_E4M3_EXT ((VkComponentTypeKHR)1000491002)
typedef struct VkPhysicalDeviceShaderFloat8FeaturesEXT {
    VkStructureType sType;
    void *pNext;
    VkBool32 shaderFloat8;
    VkBool32 shaderFloat8CooperativeMatrix;
} VkPhysicalDeviceShaderFloat8FeaturesEXT;
#endif

#ifndef VK_NV_COOPERATIVE_MATRIX_2_EXTENSION_NAME
#define VK_NV_COOPERATIVE_MATRIX_2_EXTENSION_NAME "VK_NV_cooperative_matrix2"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_2_FEATURES_NV ((VkStructureType)1000593000)
typedef struct VkPhysicalDeviceCooperativeMatrix2FeaturesNV {
    VkStructureType sType;
    void *pNext;
    VkBool32 cooperativeMatrixWorkgroupScope;
    VkBool32 cooperativeMatrixFlexibleDimensions;
    VkBool32 cooperativeMatrixReductions;
    VkBool32 cooperativeMatrixConversions;
    VkBool32 cooperativeMatrixPerElementOperations;
    VkBool32 cooperativeMatrixTensorAddressing;
    VkBool32 cooperativeMatrixBlockLoads;
} VkPhysicalDeviceCooperativeMatrix2FeaturesNV;
#endif

#ifndef VK_EXT_SHADER_IMAGE_ATOMIC_INT64_EXTENSION_NAME
#define VK_EXT_SHADER_IMAGE_ATOMIC_INT64_EXTENSION_NAME "VK_EXT_shader_image_atomic_int64"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_IMAGE_ATOMIC_INT64_FEATURES_EXT ((VkStructureType)1000234000)
typedef struct VkPhysicalDeviceShaderImageAtomicInt64FeaturesEXT {
    VkStructureType sType;
    void *pNext;
    VkBool32 shaderImageInt64Atomics;
    VkBool32 sparseImageInt64Atomics;
} VkPhysicalDeviceShaderImageAtomicInt64FeaturesEXT;
#endif

#ifdef __cplusplus
extern "C" {
#endif

enum {
    USVK_VENDOR_AMD = 0x1002u,
    USVK_VENDOR_NVIDIA = 0x10DEu,
    USVK_VENDOR_INTEL = 0x8086u,
    USVK_VENDOR_ARM = 0x13B5u,
    USVK_VENDOR_QUALCOMM = 0x5143u
};

typedef enum UsVkResult {
    USVK_OK = 0,
    USVK_ERROR_INVALID_ARGUMENT = -1,
    USVK_ERROR_OUT_OF_MEMORY = -2,
    USVK_ERROR_NOT_FOUND = -3,
    USVK_ERROR_UNSUPPORTED = -4,
    USVK_ERROR_VULKAN = -5,
    USVK_ERROR_IO = -6,
    USVK_ERROR_INTERNAL = -7,
    USVK_ERROR_NOT_INITIALIZED = -8,
    USVK_ERROR_MISSING_ASSETS = -9,
    USVK_ERROR_INCOMPATIBLE_DEVICE = -10
} UsVkResult;

const char *usvkResultToString(UsVkResult result);

typedef struct UsVkExtent2D {
    uint32_t width;
    uint32_t height;
} UsVkExtent2D;

typedef struct UsVkFloat2 {
    float x;
    float y;
} UsVkFloat2;

typedef enum UsVkSurfaceFormat {
    USVK_FORMAT_UNKNOWN = 0,
    USVK_FORMAT_R32G32B32A32_FLOAT = 1,
    USVK_FORMAT_R16G16B16A16_FLOAT = 2,
    USVK_FORMAT_R16G16_FLOAT = 3,
    USVK_FORMAT_R32G32_FLOAT = 4,
    USVK_FORMAT_R32_FLOAT = 5,
    USVK_FORMAT_R16_FLOAT = 6,
    USVK_FORMAT_R11G11B10_FLOAT = 7,
    USVK_FORMAT_R10G10B10A2_UNORM = 8,
    USVK_FORMAT_R8G8B8A8_UNORM = 9,
    USVK_FORMAT_R8G8B8A8_SRGB = 10,
    USVK_FORMAT_B8G8R8A8_UNORM = 11,
    USVK_FORMAT_B8G8R8A8_SRGB = 12,
    USVK_FORMAT_R8_UNORM = 13,
    USVK_FORMAT_R8_UINT = 14,
    USVK_FORMAT_R32_UINT = 15,
    USVK_FORMAT_R16_UNORM = 16,
    USVK_FORMAT_R8G8_UNORM = 17,
    USVK_FORMAT_D32_FLOAT = 18
} UsVkSurfaceFormat;

typedef enum UsVkImageLayout {
    USVK_IMAGE_LAYOUT_UNDEFINED = 0,
    USVK_IMAGE_LAYOUT_SHADER_READ = 1,
    USVK_IMAGE_LAYOUT_SHADER_WRITE = 2,
    USVK_IMAGE_LAYOUT_TRANSFER_SRC = 3,
    USVK_IMAGE_LAYOUT_TRANSFER_DST = 4,
    USVK_IMAGE_LAYOUT_PRESENT = 5,
    USVK_IMAGE_LAYOUT_GENERAL = 6,
    USVK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY = 7
} UsVkImageLayout;

typedef struct UsVkImage {
    VkImage image;
    VkImageView view;
    VkFormat vkFormat;
    UsVkSurfaceFormat format;
    UsVkExtent2D extent;
    uint32_t mipLevels;
    UsVkImageLayout layout;
} UsVkImage;

typedef struct UsVkBuffer {
    VkBuffer buffer;
    uint64_t offset;
    uint64_t size;
} UsVkBuffer;

VkFormat usvkSurfaceFormatToVkFormat(UsVkSurfaceFormat format);
UsVkSurfaceFormat usvkVkFormatToSurfaceFormat(VkFormat format);
VkImageLayout usvkImageLayoutToVkLayout(UsVkImageLayout layout);
UsVkImageLayout usvkVkLayoutToImageLayout(VkImageLayout layout);

/* Optional external binary asset loader so host applications can serve models
 * from custom VFS/packs or disk directories without tying the library to any engine. */
typedef struct UsVkAssetLoader {
    void *userData;
    bool (*readBinary)(void *userData, const char *relativePath, uint8_t **outBytes, size_t *outSize);
    void (*freeBinary)(void *userData, uint8_t *bytes);
    bool (*fileExists)(void *userData, const char *relativePath);
    char rootDir[512];
} UsVkAssetLoader;

void usvkAssetLoaderInitDirectory(UsVkAssetLoader *outLoader, const char *rootDir);
bool usvkAssetLoaderReadBinary(const UsVkAssetLoader *loader, const char *relativePath, uint8_t **outBytes, size_t *outSize);
void usvkAssetLoaderFreeBinary(const UsVkAssetLoader *loader, uint8_t *bytes);
bool usvkAssetLoaderFileExists(const UsVkAssetLoader *loader, const char *relativePath);

/* Vulkan memory selection that never picks AMD device-coherent types unless explicitly enabled. */
typedef struct UsVkMemorySelectionInput {
    uint32_t memoryTypeBits;
    VkMemoryPropertyFlags requiredFlags;
    VkMemoryPropertyFlags preferredFlags;
    VkBool32 allowDeviceCoherent;
    VkMemoryPropertyFlags *outSelectedFlags;
} UsVkMemorySelectionInput;

uint32_t usvkSelectMemoryTypeIndex(
    const VkPhysicalDeviceMemoryProperties *memProps,
    const UsVkMemorySelectionInput *input);

/* Depth / projection math helpers matching FSR / XeSS / SGSR2 view-Z conventions. */
typedef struct UsVkProjectionDepthParams {
    float nearZ;
    float farZ;
    bool inverted;
    bool infinite;
} UsVkProjectionDepthParams;

void usvkComputeDepthToViewZParams(
    const UsVkProjectionDepthParams *params,
    float outDeviceToViewDepth[4]);

/* Temporal lifecycle helpers for camera cuts and presentation availability transitions. */
#define USVK_TEMPORAL_CAMERA_CUT_DISTANCE_UNITS 192.0f
#define USVK_TEMPORAL_CAMERA_CUT_FORWARD_DOT_MIN 0.45f
#define USVK_TEMPORAL_CAMERA_CUT_FOV_DELTA_RADIANS 0.35f

typedef struct UsVkTemporalCameraState {
    float position[3];
    float forward[3];
    float verticalFovRadians;
} UsVkTemporalCameraState;

bool usvkTemporalCameraCutDetected(
    const UsVkTemporalCameraState *current,
    const UsVkTemporalCameraState *previous);

bool usvkTemporalPresentationAvailabilityChanged(
    bool previousAvailable,
    bool currentAvailable);

#ifdef __cplusplus
}
#endif

#endif /* USVK_TYPES_H */
