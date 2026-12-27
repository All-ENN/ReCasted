/*
 * Copyright (C) 2026 Q2RTX contributors
 * SPDX-License-Identifier: MIT
 */

#include "usvk_types.h"

#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *usvkResultToString(UsVkResult result)
{
    switch (result) {
    case USVK_OK:                        return "OK";
    case USVK_ERROR_INVALID_ARGUMENT:    return "Invalid argument";
    case USVK_ERROR_OUT_OF_MEMORY:       return "Out of memory";
    case USVK_ERROR_NOT_FOUND:           return "Not found";
    case USVK_ERROR_UNSUPPORTED:         return "Unsupported";
    case USVK_ERROR_VULKAN:              return "Vulkan backend error";
    case USVK_ERROR_IO:                  return "I/O error";
    case USVK_ERROR_INTERNAL:            return "Internal error";
    case USVK_ERROR_NOT_INITIALIZED:     return "Not initialized";
    case USVK_ERROR_MISSING_ASSETS:      return "Missing runtime model assets";
    case USVK_ERROR_INCOMPATIBLE_DEVICE: return "Incompatible Vulkan device/features";
    default:                             return "Unknown error";
    }
}

VkFormat usvkSurfaceFormatToVkFormat(UsVkSurfaceFormat format)
{
    switch (format) {
    case USVK_FORMAT_R32G32B32A32_FLOAT: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case USVK_FORMAT_R16G16B16A16_FLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case USVK_FORMAT_R16G16_FLOAT:       return VK_FORMAT_R16G16_SFLOAT;
    case USVK_FORMAT_R32G32_FLOAT:       return VK_FORMAT_R32G32_SFLOAT;
    case USVK_FORMAT_R32_FLOAT:          return VK_FORMAT_R32_SFLOAT;
    case USVK_FORMAT_R16_FLOAT:          return VK_FORMAT_R16_SFLOAT;
    case USVK_FORMAT_R11G11B10_FLOAT:    return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case USVK_FORMAT_R10G10B10A2_UNORM:  return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case USVK_FORMAT_R8G8B8A8_UNORM:     return VK_FORMAT_R8G8B8A8_UNORM;
    case USVK_FORMAT_R8G8B8A8_SRGB:      return VK_FORMAT_R8G8B8A8_SRGB;
    case USVK_FORMAT_B8G8R8A8_UNORM:     return VK_FORMAT_B8G8R8A8_UNORM;
    case USVK_FORMAT_B8G8R8A8_SRGB:      return VK_FORMAT_B8G8R8A8_SRGB;
    case USVK_FORMAT_R8_UNORM:           return VK_FORMAT_R8_UNORM;
    case USVK_FORMAT_R8_UINT:            return VK_FORMAT_R8_UINT;
    case USVK_FORMAT_R32_UINT:           return VK_FORMAT_R32_UINT;
    case USVK_FORMAT_R16_UNORM:          return VK_FORMAT_R16_UNORM;
    case USVK_FORMAT_R8G8_UNORM:         return VK_FORMAT_R8G8_UNORM;
    case USVK_FORMAT_D32_FLOAT:          return VK_FORMAT_D32_SFLOAT;
    default:                             return VK_FORMAT_UNDEFINED;
    }
}

UsVkSurfaceFormat usvkVkFormatToSurfaceFormat(VkFormat format)
{
    switch (format) {
    case VK_FORMAT_R32G32B32A32_SFLOAT:     return USVK_FORMAT_R32G32B32A32_FLOAT;
    case VK_FORMAT_R16G16B16A16_SFLOAT:     return USVK_FORMAT_R16G16B16A16_FLOAT;
    case VK_FORMAT_R16G16_SFLOAT:           return USVK_FORMAT_R16G16_FLOAT;
    case VK_FORMAT_R32G32_SFLOAT:           return USVK_FORMAT_R32G32_FLOAT;
    case VK_FORMAT_R32_SFLOAT:              return USVK_FORMAT_R32_FLOAT;
    case VK_FORMAT_R16_SFLOAT:              return USVK_FORMAT_R16_FLOAT;
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return USVK_FORMAT_R11G11B10_FLOAT;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:return USVK_FORMAT_R10G10B10A2_UNORM;
    case VK_FORMAT_R8G8B8A8_UNORM:          return USVK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_R8G8B8A8_SRGB:           return USVK_FORMAT_R8G8B8A8_SRGB;
    case VK_FORMAT_B8G8R8A8_UNORM:          return USVK_FORMAT_B8G8R8A8_UNORM;
    case VK_FORMAT_B8G8R8A8_SRGB:           return USVK_FORMAT_B8G8R8A8_SRGB;
    case VK_FORMAT_R8_UNORM:                return USVK_FORMAT_R8_UNORM;
    case VK_FORMAT_R8_UINT:                 return USVK_FORMAT_R8_UINT;
    case VK_FORMAT_R32_UINT:                return USVK_FORMAT_R32_UINT;
    case VK_FORMAT_R16_UNORM:               return USVK_FORMAT_R16_UNORM;
    case VK_FORMAT_R8G8_UNORM:              return USVK_FORMAT_R8G8_UNORM;
    case VK_FORMAT_D32_SFLOAT:              return USVK_FORMAT_D32_FLOAT;
    default:                                return USVK_FORMAT_UNKNOWN;
    }
}

VkImageLayout usvkImageLayoutToVkLayout(UsVkImageLayout layout)
{
    switch (layout) {
    case USVK_IMAGE_LAYOUT_UNDEFINED:    return VK_IMAGE_LAYOUT_UNDEFINED;
    case USVK_IMAGE_LAYOUT_SHADER_READ:  return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    case USVK_IMAGE_LAYOUT_SHADER_WRITE: return VK_IMAGE_LAYOUT_GENERAL;
    case USVK_IMAGE_LAYOUT_TRANSFER_SRC: return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    case USVK_IMAGE_LAYOUT_TRANSFER_DST: return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    case USVK_IMAGE_LAYOUT_PRESENT:      return VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    case USVK_IMAGE_LAYOUT_GENERAL:      return VK_IMAGE_LAYOUT_GENERAL;
    case USVK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY:
        return VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    default:                             return VK_IMAGE_LAYOUT_UNDEFINED;
    }
}

UsVkImageLayout usvkVkLayoutToImageLayout(VkImageLayout layout)
{
    switch (layout) {
    case VK_IMAGE_LAYOUT_UNDEFINED:                return USVK_IMAGE_LAYOUT_UNDEFINED;
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL: return USVK_IMAGE_LAYOUT_SHADER_READ;
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:     return USVK_IMAGE_LAYOUT_TRANSFER_SRC;
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:     return USVK_IMAGE_LAYOUT_TRANSFER_DST;
    case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:          return USVK_IMAGE_LAYOUT_PRESENT;
    case VK_IMAGE_LAYOUT_GENERAL:                  return USVK_IMAGE_LAYOUT_GENERAL;
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
        return USVK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY;
    default:                                       return USVK_IMAGE_LAYOUT_UNDEFINED;
    }
}

static bool join_path(char *outPath, size_t outSize, const char *rootDir, const char *rel)
{
    if (!rel || !rel[0])
        return false;
    if (!rootDir || !rootDir[0]) {
        int n = snprintf(outPath, outSize, "%s", rel);
        return n > 0 && (size_t)n < outSize;
    }
    size_t rlen = strlen(rootDir);
    const char *sep = (rootDir[rlen - 1] == '/' || rootDir[rlen - 1] == '\\') ? "" : "/";
    int n = snprintf(outPath, outSize, "%s%s%s", rootDir, sep, rel);
    return n > 0 && (size_t)n < outSize;
}

static bool posix_read_binary(void *userData, const char *rel, uint8_t **outBytes, size_t *outSize)
{
    const UsVkAssetLoader *loader = (const UsVkAssetLoader *)userData;
    char path[1024];
    if (!outBytes || !outSize || !join_path(path, sizeof(path), loader ? loader->rootDir : NULL, rel))
        return false;

    FILE *fp = fopen(path, "rb");
    if (!fp)
        return false;

    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return false;
    }
    long len = ftell(fp);
    if (len <= 0 || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return false;
    }

    uint8_t *buf = (uint8_t *)malloc((size_t)len);
    if (!buf) {
        fclose(fp);
        return false;
    }
    if (fread(buf, 1, (size_t)len, fp) != (size_t)len) {
        free(buf);
        fclose(fp);
        return false;
    }
    fclose(fp);
    *outBytes = buf;
    *outSize = (size_t)len;
    return true;
}

static void posix_free_binary(void *userData, uint8_t *bytes)
{
    (void)userData;
    free(bytes);
}

static bool posix_file_exists(void *userData, const char *rel)
{
    const UsVkAssetLoader *loader = (const UsVkAssetLoader *)userData;
    char path[1024];
    if (!join_path(path, sizeof(path), loader ? loader->rootDir : NULL, rel))
        return false;
    FILE *fp = fopen(path, "rb");
    if (!fp)
        return false;
    fclose(fp);
    return true;
}

void usvkAssetLoaderInitDirectory(UsVkAssetLoader *outLoader, const char *rootDir)
{
    if (!outLoader)
        return;
    memset(outLoader, 0, sizeof(*outLoader));
    if (rootDir && rootDir[0])
        snprintf(outLoader->rootDir, sizeof(outLoader->rootDir), "%s", rootDir);
    outLoader->userData = outLoader;
    outLoader->readBinary = posix_read_binary;
    outLoader->freeBinary = posix_free_binary;
    outLoader->fileExists = posix_file_exists;
}

bool usvkAssetLoaderReadBinary(const UsVkAssetLoader *loader, const char *relativePath, uint8_t **outBytes, size_t *outSize)
{
    if (!loader || !relativePath || !outBytes || !outSize)
        return false;
    *outBytes = NULL;
    *outSize = 0u;
    if (loader->readBinary)
        return loader->readBinary(loader->userData, relativePath, outBytes, outSize);
    if (loader->rootDir[0])
        return posix_read_binary((void *)loader, relativePath, outBytes, outSize);
    return false;
}

void usvkAssetLoaderFreeBinary(const UsVkAssetLoader *loader, uint8_t *bytes)
{
    if (!bytes)
        return;
    if (loader && loader->freeBinary)
        loader->freeBinary(loader->userData, bytes);
    else
        free(bytes);
}

bool usvkAssetLoaderFileExists(const UsVkAssetLoader *loader, const char *relativePath)
{
    if (!loader || !relativePath)
        return false;
    if (loader->fileExists)
        return loader->fileExists(loader->userData, relativePath);
    if (loader->rootDir[0])
        return posix_file_exists((void *)loader, relativePath);
    if (loader->readBinary) {
        uint8_t *tmp = NULL;
        size_t sz = 0;
        if (loader->readBinary(loader->userData, relativePath, &tmp, &sz)) {
            usvkAssetLoaderFreeBinary(loader, tmp);
            return true;
        }
    }
    return false;
}

static bool mem_type_allowed(VkMemoryPropertyFlags flags, VkBool32 allowDeviceCoherent)
{
    if (flags & VK_MEMORY_PROPERTY_PROTECTED_BIT)
        return false;
    if (flags & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT)
        return false;
#ifdef VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD
    if (!allowDeviceCoherent && (flags & VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD))
        return false;
#endif
    (void)allowDeviceCoherent;
    return true;
}

uint32_t usvkSelectMemoryTypeIndex(
    const VkPhysicalDeviceMemoryProperties *memProps,
    const UsVkMemorySelectionInput *input)
{
    if (!memProps || !input || input->memoryTypeBits == 0u)
        return UINT32_MAX;

    VkMemoryPropertyFlags wanted = input->requiredFlags | input->preferredFlags;
    for (int pass = 0; pass < 3; ++pass) {
        VkMemoryPropertyFlags matchFlags =
            (pass == 0) ? wanted :
            (pass == 1) ? input->requiredFlags : 0u;

        /* Skip unpreferred-only fallback if required flags weren't 0;
         * only fall back to required-without-device-local on pass 2 if UMA-style. */
        if (pass == 2) {
            matchFlags = input->requiredFlags & ~VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
            if (matchFlags == input->requiredFlags)
                continue;
        }

        for (uint32_t i = 0; i < memProps->memoryTypeCount; ++i) {
            if ((input->memoryTypeBits & (1u << i)) == 0u)
                continue;
            VkMemoryPropertyFlags flags = memProps->memoryTypes[i].propertyFlags;
            if (!mem_type_allowed(flags, input->allowDeviceCoherent))
                continue;
            if ((flags & matchFlags) == matchFlags) {
                if (input->outSelectedFlags)
                    *input->outSelectedFlags = flags;
                return i;
            }
        }
    }
    return UINT32_MAX;
}

void usvkComputeDepthToViewZParams(
    const UsVkProjectionDepthParams *params,
    float outDeviceToViewDepth[4])
{
    if (!params || !outDeviceToViewDepth)
        return;

    const float nearZ = params->nearZ > 0.0f ? params->nearZ : 0.1f;
    const float farZ = params->farZ > nearZ ? params->farZ : 1000.0f;

    /* Matches FidelityFX / Vulkan depth conversion conventions:
     * viewZ = (a * d + b) / (c * d + e) or 1 / (c0 * d + c1). */
    if (params->infinite) {
        if (params->inverted) {
            outDeviceToViewDepth[0] = 0.0f;
            outDeviceToViewDepth[1] = -nearZ;
            outDeviceToViewDepth[2] = -1.0f;
            outDeviceToViewDepth[3] = 0.0f;
        } else {
            outDeviceToViewDepth[0] = 0.0f;
            outDeviceToViewDepth[1] = nearZ;
            outDeviceToViewDepth[2] = 1.0f;
            outDeviceToViewDepth[3] = -1.0f;
        }
    } else if (params->inverted) {
        outDeviceToViewDepth[0] = (nearZ - farZ);
        outDeviceToViewDepth[1] = -nearZ * farZ;
        outDeviceToViewDepth[2] = -(farZ - nearZ);
        outDeviceToViewDepth[3] = -farZ;
    } else {
        outDeviceToViewDepth[0] = (farZ - nearZ);
        outDeviceToViewDepth[1] = nearZ * farZ;
        outDeviceToViewDepth[2] = (farZ - nearZ);
        outDeviceToViewDepth[3] = farZ;
    }
}

static bool finite_camera_state(const UsVkTemporalCameraState *camera)
{
    return camera &&
        isfinite(camera->position[0]) && isfinite(camera->position[1]) && isfinite(camera->position[2]) &&
        isfinite(camera->forward[0]) && isfinite(camera->forward[1]) && isfinite(camera->forward[2]) &&
        isfinite(camera->verticalFovRadians);
}

bool usvkTemporalCameraCutDetected(
    const UsVkTemporalCameraState *current,
    const UsVkTemporalCameraState *previous)
{
    if (!finite_camera_state(current) || !finite_camera_state(previous))
        return true;

    const float dx = current->position[0] - previous->position[0];
    const float dy = current->position[1] - previous->position[1];
    const float dz = current->position[2] - previous->position[2];
    const float distanceSquared = dx * dx + dy * dy + dz * dz;
    const float forwardDot =
        current->forward[0] * previous->forward[0] +
        current->forward[1] * previous->forward[1] +
        current->forward[2] * previous->forward[2];
    const float fovDelta = fabsf(current->verticalFovRadians - previous->verticalFovRadians);
    const float fovEps = 8.0f * FLT_EPSILON *
        fmaxf(1.0f, fmaxf(fabsf(current->verticalFovRadians), fabsf(previous->verticalFovRadians)));

    return distanceSquared > (USVK_TEMPORAL_CAMERA_CUT_DISTANCE_UNITS * USVK_TEMPORAL_CAMERA_CUT_DISTANCE_UNITS) ||
        forwardDot < USVK_TEMPORAL_CAMERA_CUT_FORWARD_DOT_MIN ||
        fovDelta > USVK_TEMPORAL_CAMERA_CUT_FOV_DELTA_RADIANS + fovEps;
}

bool usvkTemporalPresentationAvailabilityChanged(
    bool previousAvailable,
    bool currentAvailable)
{
    return previousAvailable != currentAvailable;
}
