/*
 * Copyright (C) 2026 Q2RTX contributors
 * SPDX-License-Identifier: MIT
 */

#include "usvk_capabilities.h"
#include "usvk_fsr4.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool has_extension_in_list(const VkExtensionProperties *exts, uint32_t count, const char *name)
{
    if (!exts || !name)
        return false;
    for (uint32_t i = 0; i < count; ++i) {
        if (strcmp(exts[i].extensionName, name) == 0)
            return true;
    }
    return false;
}

static bool has_enabled_extension(const VkDeviceCreateInfo *info, const char *name)
{
    if (!info || !info->ppEnabledExtensionNames || !name)
        return false;
    for (uint32_t i = 0; i < info->enabledExtensionCount; ++i) {
        if (info->ppEnabledExtensionNames[i] &&
            strcmp(info->ppEnabledExtensionNames[i], name) == 0)
            return true;
    }
    return false;
}

static const char *dlss_nr_missing(const UsVkGpuCapabilities *caps)
{
    if (!caps || !caps->supportsFp16)
        return "Needs FP16 shader compute (shaderFloat16)";
    if (caps->maxComputeSharedMemorySize < 32768u)
        return "Needs 32 KB of compute shared memory";
    if (!caps->supportsSubgroupSizeControl || caps->dlssNrWaveLanes == 0u)
        return "Needs 32- or 64-lane compute subgroups";
    if (!caps->supportsWorkgroupMemoryExplicitLayout)
        return "Needs VK_KHR_workgroup_memory_explicit_layout";
    return "Needs 8/16-bit storage and the Vulkan memory model";
}

static void recompute_derived_flags(UsVkGpuCapabilities *caps)
{
    if (!caps)
        return;

    const bool fsrCommon =
        caps->supportsFp16 &&
        caps->supportsInt16 &&
        caps->supportsStorageImageExtendedFormats &&
        caps->supportsStorageImageWriteWithoutFormat;

    caps->supportsFsr3 = fsrCommon;
    caps->supportsFsr4Navi2 = fsrCommon && caps->supportsDot4;
    caps->supportsFsr4Lite = fsrCommon && caps->supportsDot4 && caps->supportsComputeDerivatives;
    caps->supportsFsr4Rdna3 = fsrCommon && caps->supportsInt8 && caps->supportsDot4 &&
        caps->supportsComputeDerivatives;
    caps->supportsFsr4Fp8 = fsrCommon && caps->supportsInt8 &&
        caps->supports16BitStorageBuffer &&
        caps->supportsVariablePointers &&
        caps->supportsVariablePointersStorageBuffer &&
        caps->supportsVulkanMemoryModel &&
        caps->supportsCooperativeMatrix &&
        caps->supportsFloat8 &&
        caps->supportsFloat8CooperativeMatrix &&
        caps->supportsCooperativeMatrixConversions;
    caps->supportsFsr4Mlfg = caps->supportsFsr4Fp8 &&
        caps->supportsInt64 &&
        caps->supportsShaderImageInt64Atomics &&
        caps->supportsSubgroupSizeControl &&
        caps->supportsComputeFullSubgroups &&
        caps->minSubgroupSize <= 32u &&
        caps->maxSubgroupSize >= 32u;

    /* XeSS 2.0.2 DP4a SPIR-V modules use Int8 + DotProduct + VulkanMemoryModel +
     * StorageImageWriteWithoutFormat and contain zero Float16 instructions. */
    caps->supportsXessDp4a = caps->supportsInt8 && caps->supportsDot4 &&
        caps->supportsVulkanMemoryModel && caps->supportsStorageImageWriteWithoutFormat;
    caps->supportsDlssSwinCoopMat = caps->supportsFp16 && caps->supportsCooperativeMatrix;
    caps->supportsDlss4 = caps->supportsFp16 && caps->supportsInt16 && caps->supportsInt64 &&
        caps->supports16BitStorageBuffer && caps->supportsBufferDeviceAddress &&
        caps->supportsVulkanMemoryModel && caps->supportsStorageImageWriteWithoutFormat;
    caps->supportsDlssFrameGen = caps->supportsFp16 && caps->supportsInt16 && caps->supportsInt64 &&
        caps->supports16BitStorageBuffer && caps->supportsBufferDeviceAddress &&
        caps->supportsScalarBlockLayout && caps->supportsBufferInt64Atomics &&
        caps->supportsStorageImageExtendedFormats && caps->supportsStorageImageWriteWithoutFormat;
    caps->supportsXessFrameGen = caps->supportsInt8 && caps->supportsDot4 && caps->supportsBufferDeviceAddress &&
        caps->supportsVulkanMemoryModel && caps->supportsStorageImageWriteWithoutFormat;
    caps->supportsDlssNrWave32 = caps->supportsFp16 && caps->supportsInt16 &&
        caps->supports16BitStorageBuffer && caps->supports8BitStorageBuffer &&
        caps->supportsVulkanMemoryModel && caps->supportsSubgroupExtendedTypes &&
        caps->supportsSubgroupSizeControl && caps->dlssNrWaveLanes != 0u &&
        caps->supportsWorkgroupMemoryExplicitLayout && caps->maxComputeSharedMemorySize >= 32768u;
    /* Both index matrix elements by lane, in the order AMD's hardware keeps them. */
    const bool amdMatrices = caps->vendorId == USVK_VENDOR_AMD && caps->supportsDlssNrWave32 &&
        caps->dlssNrWaveLanes == 32u && caps->supportsCooperativeMatrix && caps->supportsVulkanMemoryModelDeviceScope;
    caps->supportsDlssNrCoopMatFp8 = amdMatrices &&
        caps->supportsFloat8 && caps->supportsFloat8CooperativeMatrix &&
        caps->supportsCooperativeMatrixConversions;
    /* RDNA4 orders FP16 matrices differently from RDNA3. */
    caps->supportsDlssNrCoopMatFp16 = amdMatrices && !caps->supportsDlssNrCoopMatFp8 &&
        caps->maxComputeSharedMemorySize >= 65536u;
}

const char *usvkGetVendorName(uint32_t vendorId)
{
    switch (vendorId) {
    case USVK_VENDOR_AMD:      return "AMD";
    case USVK_VENDOR_NVIDIA:   return "NVIDIA";
    case USVK_VENDOR_INTEL:    return "Intel";
    case USVK_VENDOR_ARM:      return "ARM";
    case USVK_VENDOR_QUALCOMM: return "Qualcomm";
    default:                   return "Unknown";
    }
}

const char *usvkGetGpuSummary(const UsVkGpuCapabilities *caps)
{
    if (!caps)
        return "Unavailable";
    if (caps->supportsFsr4Fp8)
        return "FP8 Cooperative Matrix (Tier 4)";
    if (caps->supportsCooperativeMatrix)
        return "FP16 Cooperative Matrix / WMMA (Tier 3)";
    if (caps->supportsDot4 && caps->supportsFp16)
        return "INT8 DP4a + FP16 Compute (Tier 2)";
    return "Generic Vulkan Compute (Tier 1)";
}

bool usvkQueryDeviceCapabilities(
    VkPhysicalDevice physicalDevice,
    UsVkGpuCapabilities *outCaps)
{
    if (!physicalDevice || !outCaps)
        return false;

    memset(outCaps, 0, sizeof(*outCaps));

    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(physicalDevice, &props);
    outCaps->vendorId = props.vendorID;
    outCaps->deviceId = props.deviceID;
    outCaps->apiVersion = props.apiVersion;
    outCaps->maxComputeSharedMemorySize = props.limits.maxComputeSharedMemorySize;
    snprintf(outCaps->deviceName, sizeof(outCaps->deviceName), "%s", props.deviceName);
    snprintf(outCaps->vendorName, sizeof(outCaps->vendorName), "%s", usvkGetVendorName(props.vendorID));

    VkPhysicalDeviceFeatures core10;
    memset(&core10, 0, sizeof(core10));
    vkGetPhysicalDeviceFeatures(physicalDevice, &core10);
    outCaps->supportsInt16 = core10.shaderInt16 == VK_TRUE;
    outCaps->supportsInt64 = core10.shaderInt64 == VK_TRUE;
    outCaps->supportsStorageImageExtendedFormats = core10.shaderStorageImageExtendedFormats == VK_TRUE;
    outCaps->supportsStorageImageWriteWithoutFormat = core10.shaderStorageImageWriteWithoutFormat == VK_TRUE;

    uint32_t extCount = 0;
    VkExtensionProperties *exts = NULL;
    if (vkEnumerateDeviceExtensionProperties(physicalDevice, NULL, &extCount, NULL) == VK_SUCCESS && extCount > 0u) {
        exts = (VkExtensionProperties *)calloc(extCount, sizeof(*exts));
        if (exts && vkEnumerateDeviceExtensionProperties(physicalDevice, NULL, &extCount, exts) != VK_SUCCESS) {
            free(exts);
            exts = NULL;
            extCount = 0u;
        }
    }

    const bool hasDerivativesExt = has_extension_in_list(exts, extCount, VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME);
    const bool hasCoopMatExt = has_extension_in_list(exts, extCount, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
    const bool hasFloat8Ext = has_extension_in_list(exts, extCount, VK_EXT_SHADER_FLOAT8_EXTENSION_NAME);
    const bool hasCoopMat2Ext = has_extension_in_list(exts, extCount, VK_NV_COOPERATIVE_MATRIX_2_EXTENSION_NAME);
    const bool hasImageAtomicInt64Ext = has_extension_in_list(exts, extCount, VK_EXT_SHADER_IMAGE_ATOMIC_INT64_EXTENSION_NAME);
    const bool hasSharedLayoutExt = has_extension_in_list(exts, extCount, VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME);
    free(exts);

#if defined(VK_VERSION_1_2)
    if (props.apiVersion >= VK_API_VERSION_1_2) {
        VkPhysicalDeviceVulkan11Features vk11 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES };
        VkPhysicalDeviceVulkan12Features vk12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
#if defined(VK_VERSION_1_3)
        VkPhysicalDeviceVulkan13Features vk13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
#endif
        VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR derivFeat = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR
        };
        VkPhysicalDeviceCooperativeMatrixFeaturesKHR coopMatFeat = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR
        };
        VkPhysicalDeviceShaderFloat8FeaturesEXT float8Feat = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT
        };
        VkPhysicalDeviceCooperativeMatrix2FeaturesNV coopMat2Feat = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_2_FEATURES_NV
        };
        VkPhysicalDeviceShaderImageAtomicInt64FeaturesEXT imgAtomic64Feat = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_IMAGE_ATOMIC_INT64_FEATURES_EXT
        };
        VkPhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR sharedLayoutFeat = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_FEATURES_KHR
        };

        VkPhysicalDeviceFeatures2 f2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
        void **tail = &f2.pNext;
        *tail = &vk11; tail = &vk11.pNext;
        *tail = &vk12; tail = &vk12.pNext;
#if defined(VK_VERSION_1_3)
        if (props.apiVersion >= VK_API_VERSION_1_3) {
            *tail = &vk13;
            tail = &vk13.pNext;
        }
#endif
        if (hasDerivativesExt)     { *tail = &derivFeat; tail = &derivFeat.pNext; }
        if (hasCoopMatExt)         { *tail = &coopMatFeat; tail = &coopMatFeat.pNext; }
        if (hasFloat8Ext)          { *tail = &float8Feat; tail = &float8Feat.pNext; }
        if (hasCoopMat2Ext)        { *tail = &coopMat2Feat; tail = &coopMat2Feat.pNext; }
        if (hasImageAtomicInt64Ext){ *tail = &imgAtomic64Feat; tail = &imgAtomic64Feat.pNext; }
        if (hasSharedLayoutExt)    { *tail = &sharedLayoutFeat; tail = &sharedLayoutFeat.pNext; }
        (void)tail;

        vkGetPhysicalDeviceFeatures2(physicalDevice, &f2);
        outCaps->supportsWorkgroupMemoryExplicitLayout = sharedLayoutFeat.workgroupMemoryExplicitLayout == VK_TRUE &&
            sharedLayoutFeat.workgroupMemoryExplicitLayout8BitAccess == VK_TRUE &&
            sharedLayoutFeat.workgroupMemoryExplicitLayout16BitAccess == VK_TRUE;
        outCaps->supportsSubgroupExtendedTypes = vk12.shaderSubgroupExtendedTypes == VK_TRUE;

        outCaps->supportsFp16 = vk12.shaderFloat16 == VK_TRUE;
        outCaps->supportsInt8 = vk12.shaderInt8 == VK_TRUE;
        outCaps->supports16BitStorageBuffer = vk11.storageBuffer16BitAccess == VK_TRUE;
        outCaps->supports8BitStorageBuffer = vk12.storageBuffer8BitAccess == VK_TRUE;
        outCaps->supportsVariablePointers = vk11.variablePointers == VK_TRUE;
        outCaps->supportsVariablePointersStorageBuffer = vk11.variablePointersStorageBuffer == VK_TRUE;
        outCaps->supportsVulkanMemoryModel = vk12.vulkanMemoryModel == VK_TRUE;
        outCaps->supportsVulkanMemoryModelDeviceScope = vk12.vulkanMemoryModelDeviceScope == VK_TRUE;
        outCaps->supportsBufferDeviceAddress = vk12.bufferDeviceAddress == VK_TRUE;
        outCaps->supportsRuntimeDescriptorArray = vk12.runtimeDescriptorArray == VK_TRUE;
        outCaps->supportsUniformBufferStandardLayout = vk12.uniformBufferStandardLayout == VK_TRUE;
        outCaps->supportsScalarBlockLayout = vk12.scalarBlockLayout == VK_TRUE;
        outCaps->supportsBufferInt64Atomics = vk12.shaderBufferInt64Atomics == VK_TRUE;
        outCaps->supportsComputeDerivatives = hasDerivativesExt &&
            derivFeat.computeDerivativeGroupLinear == VK_TRUE;
        outCaps->supportsCooperativeMatrix = hasCoopMatExt &&
            coopMatFeat.cooperativeMatrix == VK_TRUE;
        outCaps->supportsFloat8 = hasFloat8Ext &&
            float8Feat.shaderFloat8 == VK_TRUE;
        outCaps->supportsFloat8CooperativeMatrix = hasFloat8Ext &&
            float8Feat.shaderFloat8CooperativeMatrix == VK_TRUE;
        outCaps->supportsCooperativeMatrix2 = hasCoopMat2Ext;
        outCaps->supportsCooperativeMatrixConversions = hasCoopMat2Ext &&
            coopMat2Feat.cooperativeMatrixConversions == VK_TRUE;
        outCaps->supportsShaderImageInt64Atomics = hasImageAtomicInt64Ext &&
            imgAtomic64Feat.shaderImageInt64Atomics == VK_TRUE;

#if defined(VK_VERSION_1_3)
        if (props.apiVersion >= VK_API_VERSION_1_3) {
            outCaps->supportsDot4 = vk13.shaderIntegerDotProduct == VK_TRUE;
            outCaps->supportsSubgroupSizeControl = vk13.subgroupSizeControl == VK_TRUE;
            outCaps->supportsComputeFullSubgroups = vk13.computeFullSubgroups == VK_TRUE;

            VkPhysicalDeviceDriverProperties driver = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES
            };
            VkPhysicalDeviceVulkan13Properties props13 = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES,
                .pNext = &driver
            };
            VkPhysicalDeviceProperties2 props2 = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                .pNext = &props13
            };
            vkGetPhysicalDeviceProperties2(physicalDevice, &props2);
            outCaps->minSubgroupSize = props13.minSubgroupSize;
            outCaps->maxSubgroupSize = props13.maxSubgroupSize;
            /* Mesa 26.3 brought a new compiler for GPUs whose narrowest subgroup is 16 lanes. */
            outCaps->needsSmallShaders = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ||
                (props.vendorID == USVK_VENDOR_INTEL && !(driver.driverID == VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA && props13.minSubgroupSize >= 16u &&
                  props.driverVersion >= VK_MAKE_VERSION(26, 3, 0)));
            outCaps->needsWideDotProducts = props.vendorID == USVK_VENDOR_INTEL &&
                driver.driverID == VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA && outCaps->supportsSubgroupSizeControl &&
                props13.minSubgroupSize == 16u && props13.maxSubgroupSize >= 32u &&
                (props13.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT) != 0;
            /* Same rule as nr::arch::compute_wave_lanes. */
            const bool selectable = (props13.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT) != 0;
            if (props13.minSubgroupSize <= 32u && props13.maxSubgroupSize >= 32u &&
                (selectable || props13.minSubgroupSize == props13.maxSubgroupSize))
                outCaps->dlssNrWaveLanes = 32u;
            else if (props13.minSubgroupSize == 64u && props13.maxSubgroupSize == 64u)
                outCaps->dlssNrWaveLanes = 64u;
        }
#endif
    }
#endif

    recompute_derived_flags(outCaps);
    return true;
}

bool usvkQueryRequiredDeviceFeatures(
    VkPhysicalDevice physicalDevice,
    UsVkRequiredDeviceFeatures *outFeatures)
{
    if (!physicalDevice || !outFeatures)
        return false;

    memset(outFeatures, 0, sizeof(*outFeatures));

    UsVkGpuCapabilities hw;
    if (!usvkQueryDeviceCapabilities(physicalDevice, &hw))
        return false;

    outFeatures->core10.shaderInt16 = hw.supportsInt16 ? VK_TRUE : VK_FALSE;
    outFeatures->core10.shaderInt64 = hw.supportsInt64 ? VK_TRUE : VK_FALSE;
    outFeatures->core10.shaderStorageImageExtendedFormats = hw.supportsStorageImageExtendedFormats ? VK_TRUE : VK_FALSE;
    outFeatures->core10.shaderStorageImageWriteWithoutFormat = hw.supportsStorageImageWriteWithoutFormat ? VK_TRUE : VK_FALSE;

    outFeatures->vk11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    outFeatures->vk11.storageBuffer16BitAccess = hw.supports16BitStorageBuffer ? VK_TRUE : VK_FALSE;
    outFeatures->vk11.variablePointersStorageBuffer = hw.supportsVariablePointersStorageBuffer ? VK_TRUE : VK_FALSE;
    outFeatures->vk11.variablePointers = hw.supportsVariablePointers ? VK_TRUE : VK_FALSE;

    outFeatures->vk12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    outFeatures->vk12.shaderFloat16 = hw.supportsFp16 ? VK_TRUE : VK_FALSE;
    outFeatures->vk12.shaderInt8 = hw.supportsInt8 ? VK_TRUE : VK_FALSE;
    outFeatures->vk12.storageBuffer8BitAccess = hw.supports8BitStorageBuffer ? VK_TRUE : VK_FALSE;
    outFeatures->vk12.vulkanMemoryModel = hw.supportsVulkanMemoryModel ? VK_TRUE : VK_FALSE;
    outFeatures->vk12.vulkanMemoryModelDeviceScope = hw.supportsVulkanMemoryModelDeviceScope ? VK_TRUE : VK_FALSE;
    outFeatures->vk12.bufferDeviceAddress = hw.supportsBufferDeviceAddress ? VK_TRUE : VK_FALSE;
    outFeatures->vk12.runtimeDescriptorArray = hw.supportsRuntimeDescriptorArray ? VK_TRUE : VK_FALSE;
    outFeatures->vk12.uniformBufferStandardLayout = hw.supportsUniformBufferStandardLayout ? VK_TRUE : VK_FALSE;
    outFeatures->vk12.shaderBufferInt64Atomics = hw.supportsBufferInt64Atomics ? VK_TRUE : VK_FALSE;
    outFeatures->vk12.scalarBlockLayout = hw.supportsScalarBlockLayout ? VK_TRUE : VK_FALSE;

    outFeatures->vk13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    outFeatures->vk13.shaderIntegerDotProduct = hw.supportsDot4 ? VK_TRUE : VK_FALSE;
    outFeatures->vk13.subgroupSizeControl = hw.supportsSubgroupSizeControl ? VK_TRUE : VK_FALSE;
    outFeatures->vk13.computeFullSubgroups = hw.supportsComputeFullSubgroups ? VK_TRUE : VK_FALSE;

    if (hw.supportsComputeDerivatives) {
        outFeatures->hasComputeDerivatives = true;
        outFeatures->computeDerivatives.sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR;
        outFeatures->computeDerivatives.computeDerivativeGroupLinear = VK_TRUE;
        outFeatures->extensionNames[outFeatures->extensionCount++] =
            VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME;
    }
    if (hw.supportsCooperativeMatrix) {
        outFeatures->hasCooperativeMatrix = true;
        outFeatures->cooperativeMatrix.sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR;
        outFeatures->cooperativeMatrix.cooperativeMatrix = VK_TRUE;
        outFeatures->extensionNames[outFeatures->extensionCount++] =
            VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME;
    }
    if (hw.supportsFloat8) {
        outFeatures->hasShaderFloat8 = true;
        outFeatures->shaderFloat8.sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT;
        outFeatures->shaderFloat8.shaderFloat8 = VK_TRUE;
        outFeatures->shaderFloat8.shaderFloat8CooperativeMatrix =
            hw.supportsFloat8CooperativeMatrix ? VK_TRUE : VK_FALSE;
        outFeatures->extensionNames[outFeatures->extensionCount++] =
            VK_EXT_SHADER_FLOAT8_EXTENSION_NAME;
    }
    if (hw.supportsCooperativeMatrix2) {
        outFeatures->hasCooperativeMatrix2 = true;
        outFeatures->cooperativeMatrix2.sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_2_FEATURES_NV;
        outFeatures->cooperativeMatrix2.cooperativeMatrixConversions =
            hw.supportsCooperativeMatrixConversions ? VK_TRUE : VK_FALSE;
        outFeatures->extensionNames[outFeatures->extensionCount++] =
            VK_NV_COOPERATIVE_MATRIX_2_EXTENSION_NAME;
    }
    if (hw.supportsShaderImageInt64Atomics) {
        outFeatures->hasShaderImageAtomicInt64 = true;
        outFeatures->shaderImageAtomicInt64.sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_IMAGE_ATOMIC_INT64_FEATURES_EXT;
        outFeatures->shaderImageAtomicInt64.shaderImageInt64Atomics = VK_TRUE;
        outFeatures->extensionNames[outFeatures->extensionCount++] =
            VK_EXT_SHADER_IMAGE_ATOMIC_INT64_EXTENSION_NAME;
    }

    return true;
}

void usvkIntersectEnabledCapabilities(
    const UsVkGpuCapabilities *hwCaps,
    const VkDeviceCreateInfo *deviceCreateInfo,
    UsVkGpuCapabilities *outEffectiveCaps)
{
    if (!hwCaps || !outEffectiveCaps)
        return;

    *outEffectiveCaps = *hwCaps;
    if (!deviceCreateInfo) {
        recompute_derived_flags(outEffectiveCaps);
        return;
    }

    /* Core 1.0 features */
    const VkPhysicalDeviceFeatures *enabled10 = deviceCreateInfo->pEnabledFeatures;
    for (const VkBaseInStructure *node = (const VkBaseInStructure *)deviceCreateInfo->pNext;
         node; node = node->pNext) {
        if (node->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) {
            const VkPhysicalDeviceFeatures2 *f2 = (const VkPhysicalDeviceFeatures2 *)node;
            enabled10 = &f2->features;
            break;
        }
    }
    if (enabled10) {
        outEffectiveCaps->supportsInt16 &= (enabled10->shaderInt16 == VK_TRUE);
        outEffectiveCaps->supportsInt64 &= (enabled10->shaderInt64 == VK_TRUE);
        outEffectiveCaps->supportsStorageImageExtendedFormats &=
            (enabled10->shaderStorageImageExtendedFormats == VK_TRUE);
        outEffectiveCaps->supportsStorageImageWriteWithoutFormat &=
            (enabled10->shaderStorageImageWriteWithoutFormat == VK_TRUE);
    } else {
        outEffectiveCaps->supportsInt16 = false;
        outEffectiveCaps->supportsInt64 = false;
        outEffectiveCaps->supportsStorageImageExtendedFormats = false;
        outEffectiveCaps->supportsStorageImageWriteWithoutFormat = false;
    }

    /* Extensions gated by vkCreateDevice */
    const bool enDerivExt = has_enabled_extension(deviceCreateInfo, VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME);
    const bool enCoopMatExt = has_enabled_extension(deviceCreateInfo, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
    const bool enFloat8Ext = has_enabled_extension(deviceCreateInfo, VK_EXT_SHADER_FLOAT8_EXTENSION_NAME);
    const bool enCoopMat2Ext = has_enabled_extension(deviceCreateInfo, VK_NV_COOPERATIVE_MATRIX_2_EXTENSION_NAME);
    const bool enImgAtomic64Ext = has_enabled_extension(deviceCreateInfo, VK_EXT_SHADER_IMAGE_ATOMIC_INT64_EXTENSION_NAME);

    bool enFp16 = false, enInt8 = false, en16BitBuf = false, en8BitBuf = false;
    bool enVarPtr = false, enVarPtrSB = false, enMemModel = false, enMemModelDev = false;
    bool enDot4 = false, enSubgroupCtrl = false, enFullSubgroups = false;
    bool enDerivFeat = false, enCoopMatFeat = false, enFloat8 = false, enFloat8Cm = false, enCm2Conv = false;
    bool enImgAtomic64 = false;

    for (const VkBaseInStructure *node = (const VkBaseInStructure *)deviceCreateInfo->pNext;
         node; node = node->pNext) {
        switch ((int)node->sType) {
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES: {
            const VkPhysicalDeviceVulkan11Features *v11 = (const VkPhysicalDeviceVulkan11Features *)node;
            en16BitBuf |= (v11->storageBuffer16BitAccess == VK_TRUE);
            enVarPtr |= (v11->variablePointers == VK_TRUE);
            enVarPtrSB |= (v11->variablePointersStorageBuffer == VK_TRUE);
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES: {
            const VkPhysicalDeviceVulkan12Features *v12 = (const VkPhysicalDeviceVulkan12Features *)node;
            enFp16 |= (v12->shaderFloat16 == VK_TRUE);
            enInt8 |= (v12->shaderInt8 == VK_TRUE);
            en8BitBuf |= (v12->storageBuffer8BitAccess == VK_TRUE);
            enMemModel |= (v12->vulkanMemoryModel == VK_TRUE);
            enMemModelDev |= (v12->vulkanMemoryModelDeviceScope == VK_TRUE);
            outEffectiveCaps->supportsBufferDeviceAddress &= (v12->bufferDeviceAddress == VK_TRUE);
            outEffectiveCaps->supportsRuntimeDescriptorArray &= (v12->runtimeDescriptorArray == VK_TRUE);
            outEffectiveCaps->supportsUniformBufferStandardLayout &= (v12->uniformBufferStandardLayout == VK_TRUE);
            outEffectiveCaps->supportsScalarBlockLayout &= (v12->scalarBlockLayout == VK_TRUE);
            outEffectiveCaps->supportsBufferInt64Atomics &= (v12->shaderBufferInt64Atomics == VK_TRUE);
            break;
        }
#if defined(VK_VERSION_1_3)
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES: {
            const VkPhysicalDeviceVulkan13Features *v13 = (const VkPhysicalDeviceVulkan13Features *)node;
            enDot4 |= (v13->shaderIntegerDotProduct == VK_TRUE);
            enSubgroupCtrl |= (v13->subgroupSizeControl == VK_TRUE);
            enFullSubgroups |= (v13->computeFullSubgroups == VK_TRUE);
            break;
        }
#endif
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES: {
            const VkPhysicalDevice16BitStorageFeatures *s16 = (const VkPhysicalDevice16BitStorageFeatures *)node;
            en16BitBuf |= (s16->storageBuffer16BitAccess == VK_TRUE);
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES: {
            const VkPhysicalDevice8BitStorageFeatures *s8 = (const VkPhysicalDevice8BitStorageFeatures *)node;
            en8BitBuf |= (s8->storageBuffer8BitAccess == VK_TRUE);
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VARIABLE_POINTERS_FEATURES: {
            const VkPhysicalDeviceVariablePointersFeatures *vp = (const VkPhysicalDeviceVariablePointersFeatures *)node;
            enVarPtr |= (vp->variablePointers == VK_TRUE);
            enVarPtrSB |= (vp->variablePointersStorageBuffer == VK_TRUE);
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES: {
            const VkPhysicalDeviceVulkanMemoryModelFeatures *vmm = (const VkPhysicalDeviceVulkanMemoryModelFeatures *)node;
            enMemModel |= (vmm->vulkanMemoryModel == VK_TRUE);
            enMemModelDev |= (vmm->vulkanMemoryModelDeviceScope == VK_TRUE);
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES: {
            const VkPhysicalDeviceShaderFloat16Int8Features *f16 = (const VkPhysicalDeviceShaderFloat16Int8Features *)node;
            enFp16 |= (f16->shaderFloat16 == VK_TRUE);
            enInt8 |= (f16->shaderInt8 == VK_TRUE);
            break;
        }
#if defined(VK_KHR_shader_integer_dot_product)
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES: {
            const VkPhysicalDeviceShaderIntegerDotProductFeatures *dp = (const VkPhysicalDeviceShaderIntegerDotProductFeatures *)node;
            enDot4 |= (dp->shaderIntegerDotProduct == VK_TRUE);
            break;
        }
#endif
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR: {
            const VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR *d =
                (const VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR *)node;
            enDerivFeat |= (d->computeDerivativeGroupLinear == VK_TRUE);
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR: {
            const VkPhysicalDeviceCooperativeMatrixFeaturesKHR *cm =
                (const VkPhysicalDeviceCooperativeMatrixFeaturesKHR *)node;
            enCoopMatFeat |= (cm->cooperativeMatrix == VK_TRUE);
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT: {
            const VkPhysicalDeviceShaderFloat8FeaturesEXT *f8 =
                (const VkPhysicalDeviceShaderFloat8FeaturesEXT *)node;
            enFloat8 |= (f8->shaderFloat8 == VK_TRUE);
            enFloat8Cm |= (f8->shaderFloat8CooperativeMatrix == VK_TRUE);
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_2_FEATURES_NV: {
            const VkPhysicalDeviceCooperativeMatrix2FeaturesNV *cm2 =
                (const VkPhysicalDeviceCooperativeMatrix2FeaturesNV *)node;
            enCm2Conv |= (cm2->cooperativeMatrixConversions == VK_TRUE);
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_IMAGE_ATOMIC_INT64_FEATURES_EXT: {
            const VkPhysicalDeviceShaderImageAtomicInt64FeaturesEXT *ia64 =
                (const VkPhysicalDeviceShaderImageAtomicInt64FeaturesEXT *)node;
            enImgAtomic64 |= (ia64->shaderImageInt64Atomics == VK_TRUE);
            break;
        }
        default:
            break;
        }
    }

    outEffectiveCaps->supportsFp16 &= enFp16;
    outEffectiveCaps->supportsInt8 &= enInt8;
    outEffectiveCaps->supports16BitStorageBuffer &= en16BitBuf;
    outEffectiveCaps->supports8BitStorageBuffer &= en8BitBuf;
    outEffectiveCaps->supportsVariablePointers &= enVarPtr;
    outEffectiveCaps->supportsVariablePointersStorageBuffer &= enVarPtrSB;
    outEffectiveCaps->supportsVulkanMemoryModel &= enMemModel;
    outEffectiveCaps->supportsVulkanMemoryModelDeviceScope &= enMemModelDev;
    outEffectiveCaps->supportsDot4 &= enDot4;
    outEffectiveCaps->supportsSubgroupSizeControl &= enSubgroupCtrl;
    outEffectiveCaps->supportsComputeFullSubgroups &= enFullSubgroups;
    outEffectiveCaps->supportsComputeDerivatives &= (enDerivExt && enDerivFeat);
    outEffectiveCaps->supportsCooperativeMatrix &= (enCoopMatExt && enCoopMatFeat);
    outEffectiveCaps->supportsFloat8 &= (enFloat8Ext && enFloat8);
    outEffectiveCaps->supportsFloat8CooperativeMatrix &= (enFloat8Ext && enFloat8Cm);
    outEffectiveCaps->supportsCooperativeMatrix2 &= enCoopMat2Ext;
    outEffectiveCaps->supportsCooperativeMatrixConversions &= (enCoopMat2Ext && enCm2Conv);
    outEffectiveCaps->supportsShaderImageInt64Atomics &= (enImgAtomic64Ext && enImgAtomic64);

    recompute_derived_flags(outEffectiveCaps);
}

void usvkProbeInstalledAssets(
    const UsVkAssetLoader *loader,
    UsVkInstalledAssets *outAssets)
{
    if (!outAssets)
        return;
    memset(outAssets, 0, sizeof(*outAssets));
    if (!loader)
        return;

    outAssets->hasFsr4Navi2 = usvkAssetLoaderFileExists(loader,
        "fsr4_shaders/fsr4_model_412_i8_2_quality_1080_pre.spv");
    outAssets->hasFsr4Lite = usvkAssetLoaderFileExists(loader,
        "fsr4_shaders/fsr4_model_412_lite_i8_quality_1080_pre.spv");
    outAssets->hasFsr4Rdna3 = usvkAssetLoaderFileExists(loader,
        "fsr4_shaders/fsr4_model_412_i8_quality_1080_pre.spv");
    outAssets->hasFsr4Fp8 = usvkAssetLoaderFileExists(loader,
        "fsr4_shaders/fsr4_model_412_fp8_quality_1080_pre.spv");

    if (outAssets->hasFsr4Navi2) outAssets->fsr4VariantMask |= (1u << USVK_FSR4_VARIANT_412_NAVI2);
    if (outAssets->hasFsr4Lite)  outAssets->fsr4VariantMask |= (1u << USVK_FSR4_VARIANT_412_LITE);
    if (outAssets->hasFsr4Rdna3) outAssets->fsr4VariantMask |= (1u << USVK_FSR4_VARIANT_412_RDNA3);
    if (outAssets->hasFsr4Fp8)   outAssets->fsr4VariantMask |= (1u << USVK_FSR4_VARIANT_412_FP8);

    outAssets->hasXessQuality1 = usvkAssetLoaderFileExists(loader, "xess/xess-quality-1.xessvk");
    outAssets->hasDlssWeightsK = usvkAssetLoaderFileExists(loader, "dlss4_models/k/weights.bin");
    outAssets->hasDlssWeightsM = usvkAssetLoaderFileExists(loader, "dlss4_models/m/weights.bin");
    outAssets->hasDlssWeightsL = usvkAssetLoaderFileExists(loader, "dlss4_models/l/weights.bin");
    outAssets->hasNrFullModel = usvkAssetLoaderFileExists(loader, "dlss_models/CC_SILVER_AARDWOLD.bin");
    outAssets->hasNrCompactFp8Model = usvkAssetLoaderFileExists(loader, "dlss_models/CC_SMALL_FP8.bin");
    outAssets->hasDlssFrameGenAssets = usvkAssetLoaderFileExists(loader, "dlssg_models/lite/weights.bin");
    outAssets->hasXessFrameGenAssets = usvkAssetLoaderFileExists(loader, "xefg_models/weights.bin");
    outAssets->hasFsr4MlfgAssets =
        usvkAssetLoaderFileExists(loader, "fsr4_mlfg_shaders/mlfg_initializers.bin") &&
        usvkAssetLoaderFileExists(loader, "fsr4_mlfg_shaders/dilate_00.spv") &&
        usvkAssetLoaderFileExists(loader, "fsr4_mlfg_shaders/splatting64.spv") &&
        usvkAssetLoaderFileExists(loader, "fsr4_mlfg_shaders/compute_fwd_mv.spv") &&
        usvkAssetLoaderFileExists(loader, "fsr4_mlfg_shaders/mlfi_4k_pass000.spv") &&
        usvkAssetLoaderFileExists(loader, "fsr4_mlfg_shaders/mlfi_4k_pass190.spv");
}

static void set_choice(UsVkChoiceAvailability *slot, bool avail, bool rec, const char *reason)
{
    if (!slot)
        return;
    slot->available = avail;
    slot->disabled = !avail;
    slot->recommended = rec;
    snprintf(slot->reason, sizeof(slot->reason), "%s", reason ? reason : "");
}

bool usvkCheckFsr4VariantSupport(
    const UsVkGpuCapabilities *caps,
    const UsVkInstalledAssets *assets,
    UsVkFsr4Variant variant,
    const char **outMissingReason)
{
    const char *reason = "";
    bool ok = false;

    if (!caps) {
        reason = "No Vulkan GPU capability data";
    } else if (variant == USVK_FSR4_VARIANT_AUTO) {
        bool found = false;
        (void)usvkSelectBestFsr4Variant(caps, assets, &found);
        ok = found;
        if (!ok)
            reason = assets && !assets->fsr4VariantMask
                ? "No extracted FSR 4.1.2 shaders installed"
                : "Needs FP16 + DP4a + Int16 GPU support";
    } else if (variant == USVK_FSR4_VARIANT_412_FP8) {
        if (!caps->supportsFloat8 || !caps->supportsFloat8CooperativeMatrix)
            reason = "Needs VK_EXT_shader_float8 + FP8 CoopMat";
        else if (!caps->supportsCooperativeMatrixConversions)
            reason = "Needs VK_NV_cooperative_matrix2 conversions";
        else if (!caps->supportsVariablePointers || !caps->supports16BitStorageBuffer ||
                 !caps->supportsVulkanMemoryModel)
            reason = "Needs VariablePointers, 16-bit storage, MemoryModel";
        else if (!caps->supportsFsr4Fp8)
            reason = "Needs FP16 + INT8 + Int16 + storage formats";
        else if (assets && !assets->hasFsr4Fp8)
            reason = "Missing 4.1.2 FP8 shader files";
        else
            ok = true;
    } else if (variant == USVK_FSR4_VARIANT_412_RDNA3) {
        if (!caps->supportsInt8)
            reason = "Needs VK_KHR_shader_float16_int8 (shaderInt8)";
        else if (!caps->supportsDot4)
            reason = "Needs VK_KHR_shader_integer_dot_product";
        else if (!caps->supportsComputeDerivatives)
            reason = "Needs VK_KHR_compute_shader_derivatives";
        else if (!caps->supportsFsr4Rdna3)
            reason = "Needs FP16 + INT8 + DP4a + Int16";
        else if (assets && !assets->hasFsr4Rdna3)
            reason = "Missing 4.1.2 i8 shader files";
        else
            ok = true;
    } else if (variant == USVK_FSR4_VARIANT_412_LITE) {
        if (!caps->supportsDot4)
            reason = "Needs VK_KHR_shader_integer_dot_product";
        else if (!caps->supportsComputeDerivatives)
            reason = "Needs VK_KHR_compute_shader_derivatives";
        else if (!caps->supportsFsr4Lite)
            reason = "Needs FP16 + DP4a + Int16";
        else if (assets && !assets->hasFsr4Lite)
            reason = "Missing 4.1.2 Lite shader files";
        else
            ok = true;
    } else if (variant == USVK_FSR4_VARIANT_412_NAVI2) {
        if (!caps->supportsDot4)
            reason = "Needs VK_KHR_shader_integer_dot_product";
        else if (!caps->supportsFsr4Navi2)
            reason = "Needs FP16 + DP4a + Int16";
        else if (assets && !assets->hasFsr4Navi2)
            reason = "Missing 4.1.2 Navi2 shader files";
        else
            ok = true;
    } else {
        reason = "Unknown FSR 4 variant";
    }

    if (outMissingReason)
        *outMissingReason = reason;
    return ok;
}

UsVkFsr4Variant usvkSelectBestFsr4Variant(
    const UsVkGpuCapabilities *caps,
    const UsVkInstalledAssets *assets,
    bool *outFound)
{
    static const UsVkFsr4Variant kOrder[] = {
        USVK_FSR4_VARIANT_412_FP8,
        USVK_FSR4_VARIANT_412_RDNA3,
        USVK_FSR4_VARIANT_412_NAVI2,
        USVK_FSR4_VARIANT_412_LITE
    };
    for (size_t i = 0; i < sizeof(kOrder) / sizeof(kOrder[0]); ++i) {
        if (usvkCheckFsr4VariantSupport(caps, assets, kOrder[i], NULL)) {
            if (outFound) *outFound = true;
            return kOrder[i];
        }
    }
    if (outFound) *outFound = false;
    return USVK_FSR4_VARIANT_412_NAVI2;
}

void usvkEvaluateFsr4Variants(
    const UsVkGpuCapabilities *caps,
    const UsVkInstalledAssets *assets,
    UsVkChoiceAvailability outAvail[USVK_FSR4_VARIANT_COUNT])
{
    if (!outAvail)
        return;
    bool bestFound = false;
    const UsVkFsr4Variant best = usvkSelectBestFsr4Variant(caps, assets, &bestFound);
    for (int i = 0; i < USVK_FSR4_VARIANT_COUNT; ++i) {
        const char *reason = "";
        bool ok = usvkCheckFsr4VariantSupport(caps, assets, (UsVkFsr4Variant)i, &reason);
        bool rec = bestFound && ((UsVkFsr4Variant)i == best || i == USVK_FSR4_VARIANT_AUTO);
        set_choice(&outAvail[i], ok, rec, reason);
    }
}

bool usvkCheckXessVariantSupport(
    const UsVkGpuCapabilities *caps,
    const UsVkInstalledAssets *assets,
    UsVkXessVariant variant,
    const char **outMissingReason)
{
    const char *reason = "";
    bool ok = false;

    if (variant == USVK_XESS_VARIANT_AUTO || variant == USVK_XESS_VARIANT_SPATIAL) {
        ok = true;
    } else if (variant == USVK_XESS_VARIANT_DP4A_UNET) {
        if (!caps || !caps->supportsXessDp4a)
            reason = "Needs INT8 + DP4a + VulkanMemoryModel + StorageImageWriteWithoutFormat";
        else if (assets && !assets->hasXessQuality1)
            reason = "Missing xess/xess-quality-1.xessvk model";
        else
            ok = true;
    } else {
        reason = "Unknown XeSS variant";
    }

    if (outMissingReason)
        *outMissingReason = reason;
    return ok;
}

UsVkXessVariant usvkSelectBestXessVariant(
    const UsVkGpuCapabilities *caps,
    const UsVkInstalledAssets *assets)
{
    if (usvkCheckXessVariantSupport(caps, assets, USVK_XESS_VARIANT_DP4A_UNET, NULL))
        return USVK_XESS_VARIANT_DP4A_UNET;
    return USVK_XESS_VARIANT_SPATIAL;
}

void usvkEvaluateXessVariants(
    const UsVkGpuCapabilities *caps,
    const UsVkInstalledAssets *assets,
    UsVkChoiceAvailability outAvail[USVK_XESS_VARIANT_COUNT])
{
    if (!outAvail)
        return;
    const UsVkXessVariant best = usvkSelectBestXessVariant(caps, assets);
    for (int i = 0; i < USVK_XESS_VARIANT_COUNT; ++i) {
        const char *reason = "";
        bool ok = usvkCheckXessVariantSupport(caps, assets, (UsVkXessVariant)i, &reason);
        set_choice(&outAvail[i], ok, ((UsVkXessVariant)i == best || i == USVK_XESS_VARIANT_AUTO), reason);
    }
}

bool usvkCheckDlssBackendSupport(
    const UsVkGpuCapabilities *caps,
    const UsVkInstalledAssets *assets,
    UsVkDlssBackend backend,
    const char **outMissingReason)
{
    const char *reason = "";
    bool ok = false;

    switch (backend) {
    case USVK_DLSS_BACKEND_AUTO:
    case USVK_DLSS_BACKEND_SWIN_DFN:
    case USVK_DLSS_BACKEND_FSR3_EMULATED:
        ok = true;
        break;
    case USVK_DLSS_BACKEND_DLSS4_K:
        if (caps && !caps->supportsDlss4)
            reason = "Needs FP16, 16-bit storage, Int64 and buffer addresses";
        else if (assets && !assets->hasDlssWeightsK)
            reason = "Missing dlss4_models/k (convert your nvngx_dlss.dll)";
        else
            ok = true;
        break;
    case USVK_DLSS_BACKEND_DLSS45_M:
    case USVK_DLSS_BACKEND_DLSS45_L:
        if (caps && !caps->supportsDlss4)
            reason = "Needs FP16, 16-bit storage, Int64 and buffer addresses";
        else if (assets && !(backend == USVK_DLSS_BACKEND_DLSS45_M ? assets->hasDlssWeightsM : assets->hasDlssWeightsL))
            reason = backend == USVK_DLSS_BACKEND_DLSS45_M
                ? "Missing dlss4_models/m (convert your nvngx_dlss.dll)"
                : "Missing dlss4_models/l (convert your nvngx_dlss.dll)";
        else
            ok = true;
        break;
    case USVK_DLSS_BACKEND_FSR4_EMULATED:
        ok = usvkCheckFsr4VariantSupport(caps, assets, USVK_FSR4_VARIANT_AUTO, &reason);
        break;
    case USVK_DLSS_BACKEND_XESS_EMULATED:
        ok = usvkCheckXessVariantSupport(caps, assets, USVK_XESS_VARIANT_DP4A_UNET, &reason);
        break;
    default:
        reason = "Unknown DLSS backend";
        break;
    }

    if (outMissingReason)
        *outMissingReason = reason;
    return ok;
}

UsVkDlssBackend usvkSelectBestDlssBackend(
    const UsVkGpuCapabilities *caps,
    const UsVkInstalledAssets *assets)
{
    if (usvkCheckDlssBackendSupport(caps, assets, USVK_DLSS_BACKEND_DLSS4_K, NULL) &&
        (!assets || assets->hasDlssWeightsK))
        return USVK_DLSS_BACKEND_DLSS4_K;
    if (usvkCheckDlssBackendSupport(caps, assets, USVK_DLSS_BACKEND_DLSS45_M, NULL) &&
        assets && assets->hasDlssWeightsM)
        return USVK_DLSS_BACKEND_DLSS45_M;
    if (usvkCheckDlssBackendSupport(caps, assets, USVK_DLSS_BACKEND_DLSS45_L, NULL) &&
        assets && assets->hasDlssWeightsL)
        return USVK_DLSS_BACKEND_DLSS45_L;
    if (usvkCheckDlssBackendSupport(caps, assets, USVK_DLSS_BACKEND_FSR4_EMULATED, NULL))
        return USVK_DLSS_BACKEND_FSR4_EMULATED;
    if (usvkCheckDlssBackendSupport(caps, assets, USVK_DLSS_BACKEND_XESS_EMULATED, NULL))
        return USVK_DLSS_BACKEND_XESS_EMULATED;
    return USVK_DLSS_BACKEND_SWIN_DFN;
}

void usvkEvaluateDlssBackends(
    const UsVkGpuCapabilities *caps,
    const UsVkInstalledAssets *assets,
    UsVkChoiceAvailability outAvail[USVK_DLSS_BACKEND_COUNT])
{
    if (!outAvail)
        return;
    const UsVkDlssBackend best = usvkSelectBestDlssBackend(caps, assets);
    for (int i = 0; i < USVK_DLSS_BACKEND_COUNT; ++i) {
        const char *reason = "";
        bool ok = usvkCheckDlssBackendSupport(caps, assets, (UsVkDlssBackend)i, &reason);
        set_choice(&outAvail[i], ok, ((UsVkDlssBackend)i == best || i == USVK_DLSS_BACKEND_AUTO), reason);
    }
}

UsVkNrTier usvkSelectBestNrTier(
    const UsVkGpuCapabilities *caps,
    const UsVkInstalledAssets *assets)
{
    (void)assets;
    if (caps && caps->supportsDlssNrCoopMatFp8)
        return USVK_NR_TIER_COOPMAT_FP8;
    if (caps && caps->supportsDlssNrCoopMatFp16)
        return USVK_NR_TIER_COOPMAT_FP16;
    return USVK_NR_TIER_WAVE32_SW;
}

void usvkEvaluateDlssNrOptions(
    const UsVkGpuCapabilities *caps,
    const UsVkInstalledAssets *assets,
    UsVkChoiceAvailability outModeAvail[USVK_NR_MODE_COUNT],
    UsVkChoiceAvailability outTierAvail[USVK_NR_TIER_COUNT])
{
    const UsVkNrTier bestTier = usvkSelectBestNrTier(caps, assets);
    if (outModeAvail) {
        set_choice(&outModeAvail[USVK_NR_OFF], true, false, "");
        bool hasFull = !assets || assets->hasNrFullModel;
        bool hasCompact = !assets || assets->hasNrCompactFp8Model;
        set_choice(&outModeAvail[USVK_NR_AUTO],
            caps && caps->supportsDlssNrWave32 && hasFull,
            caps && caps->supportsDlssNrWave32 && hasFull,
            !caps || !caps->supportsDlssNrWave32 ? dlss_nr_missing(caps) :
            (!hasFull ? "Missing dlss_models/CC_SILVER_AARDWOLD.bin" : ""));
        set_choice(&outModeAvail[USVK_NR_SMALL_FP8],
            caps && caps->supportsDlssNrCoopMatFp8 && hasCompact,
            false,
            !caps || !caps->supportsDlssNrCoopMatFp8 ? "Needs FP8 Cooperative Matrix (RDNA4)" :
            (!hasCompact ? "Missing dlss_models/CC_SMALL_FP8.bin" : ""));
    }
    if (outTierAvail) {
        set_choice(&outTierAvail[USVK_NR_TIER_AUTO], true, true, "");
        set_choice(&outTierAvail[USVK_NR_TIER_WAVE32_SW],
            caps && caps->supportsDlssNrWave32, bestTier == USVK_NR_TIER_WAVE32_SW,
            caps && caps->supportsDlssNrWave32 ? "" : dlss_nr_missing(caps));
        set_choice(&outTierAvail[USVK_NR_TIER_COOPMAT_FP16],
            caps && caps->supportsDlssNrCoopMatFp16, bestTier == USVK_NR_TIER_COOPMAT_FP16,
            caps && caps->supportsDlssNrCoopMatFp16 ? "" :
            caps && caps->vendorId == USVK_VENDOR_AMD && caps->supportsDlssNrCoopMatFp8 ?
            "RDNA3 matrix layout; use FP8 on RDNA4" :
            caps && caps->vendorId != USVK_VENDOR_AMD ? "Uses AMD's matrix layout" : "Needs VK_KHR_cooperative_matrix + 16-bit storage + MemoryModelDeviceScope");
        set_choice(&outTierAvail[USVK_NR_TIER_COOPMAT_FP8],
            caps && caps->supportsDlssNrCoopMatFp8, bestTier == USVK_NR_TIER_COOPMAT_FP8,
            caps && caps->supportsDlssNrCoopMatFp8 ? "" :
            caps && caps->vendorId != USVK_VENDOR_AMD ? "Uses AMD's matrix layout" : "Needs FP8 Cooperative Matrix + CoopMat2 conversions");
    }
}

UsVkScalerId usvkResolveAutoScaler(
    const UsVkGpuCapabilities *caps,
    const UsVkInstalledAssets *assets)
{
    if (usvkCheckFsr4VariantSupport(caps, assets, USVK_FSR4_VARIANT_AUTO, NULL))
        return USVK_SCALER_FSR4;
    if (caps && caps->vendorId == USVK_VENDOR_INTEL &&
        usvkCheckXessVariantSupport(caps, assets, USVK_XESS_VARIANT_DP4A_UNET, NULL))
        return USVK_SCALER_XESS;
    if (!caps || caps->supportsFsr3)
        return USVK_SCALER_FSR3;
    return USVK_SCALER_SGSR2;
}

bool usvkCheckScalerSupport(
    const UsVkGpuCapabilities *caps,
    const UsVkInstalledAssets *assets,
    UsVkScalerId scaler,
    const char **outMissingReason)
{
    const char *reason = "";
    bool ok = true;

    switch (scaler) {
    case USVK_SCALER_OFF:
    case USVK_SCALER_SGSR2:
    case USVK_SCALER_NIS:
    case USVK_SCALER_FSR1:
    case USVK_SCALER_SGSR1:
    case USVK_SCALER_ASR:
    case USVK_SCALER_AUTO:
        ok = true;
        break;
    case USVK_SCALER_FSR3:
        if (caps && !caps->supportsFsr3) {
            ok = false;
            reason = "Needs FP16 + Int16 + storage image extended formats";
        }
        break;
    case USVK_SCALER_FSR4:
        ok = usvkCheckFsr4VariantSupport(caps, assets, USVK_FSR4_VARIANT_AUTO, &reason);
        break;
    case USVK_SCALER_XESS:
        ok = true; /* Spatial XeSS fallback always runs even without DP4a U-Net */
        if (!usvkCheckXessVariantSupport(caps, assets, USVK_XESS_VARIANT_DP4A_UNET, &reason))
            reason = ""; /* DP4a detail shown inside xess_variant sub-option */
        break;
    case USVK_SCALER_DLSS:
        ok = true;
        break;
    case USVK_SCALER_DLSS5:
        if (caps && !caps->supportsDlssNrWave32) {
            ok = false;
            reason = dlss_nr_missing(caps);
        } else if (assets && !assets->hasNrFullModel) {
            ok = false;
            reason = "Missing dlss_models/CC_SILVER_AARDWOLD.bin";
        }
        break;
    default:
        ok = false;
        reason = "Unknown scaler";
        break;
    }

    if (outMissingReason)
        *outMissingReason = reason;
    return ok;
}

bool usvkCheckFrameGenBackendSupport(
    const UsVkGpuCapabilities *caps,
    const UsVkInstalledAssets *assets,
    UsVkFrameGenBackend backend,
    const char **outMissingReason)
{
    const char *reason = "";

    if (!caps) {
        reason = "No Vulkan GPU capability data";
    } else if (backend == USVK_FRAMEGEN_BACKEND_FSR3) {
        if (!caps->supportsFsr3)
            reason = "Needs FP16 + Int16 + storage image extended formats";
    } else if (backend == USVK_FRAMEGEN_BACKEND_DLSS) {
        if (!caps->supportsDlssFrameGen)
            reason = "Needs FP16, 16-bit storage and 64-bit buffer atomics";
        else if (assets && !assets->hasDlssFrameGenAssets)
            reason = "Missing dlssg_models/lite/ assets";
    } else if (backend == USVK_FRAMEGEN_BACKEND_XESS) {
        if (!caps->supportsXessFrameGen)
            reason = "Needs INT8 dot products and writes to images of any format";
        else if (assets && !assets->hasXessFrameGenAssets)
            reason = "Missing xefg_models/ assets";
    } else if (backend == USVK_FRAMEGEN_BACKEND_FSR4_ML) {
        if (!caps->supportsFsr4Fp8)
            reason = "Needs RDNA4 FP8 CoopMat + CoopMat2 + VariablePointers";
        else if (!caps->supportsInt64 || !caps->supportsShaderImageInt64Atomics)
            reason = "Needs shaderInt64 + VK_EXT_shader_image_atomic_int64";
        else if (!caps->supportsSubgroupSizeControl || !caps->supportsComputeFullSubgroups ||
                 caps->minSubgroupSize > 32u || caps->maxSubgroupSize < 32u)
            reason = "Needs Wave32 subgroupSizeControl + computeFullSubgroups";
        else if (!caps->supportsFsr4Mlfg)
            reason = "GPU does not support FSR 4.0.2 ML Frame Generation";
        else if (assets && !assets->hasFsr4MlfgAssets)
            reason = "Missing fsr4_mlfg_shaders/ assets (run extract_fsr4_mlfg_vk.py)";
    } else {
        reason = "Unknown frame generation backend";
    }

    if (outMissingReason)
        *outMissingReason = reason;
    return reason[0] == '\0';
}

bool usvkCheckFrameGenSupport(
    const UsVkGpuCapabilities *caps,
    const UsVkInstalledAssets *assets,
    UsVkScalerId scaler,
    const char **outMissingReason)
{
    if (scaler == USVK_SCALER_FSR3)
        return usvkCheckFrameGenBackendSupport(caps, assets, USVK_FRAMEGEN_BACKEND_FSR3, outMissingReason);
    if (scaler == USVK_SCALER_FSR4)
        return usvkCheckFrameGenBackendSupport(caps, assets, USVK_FRAMEGEN_BACKEND_FSR4_ML, outMissingReason);
    if (scaler == USVK_SCALER_XESS)
        return usvkCheckFrameGenBackendSupport(caps, assets, USVK_FRAMEGEN_BACKEND_XESS, outMissingReason);
    if (scaler == USVK_SCALER_DLSS)
        return usvkCheckFrameGenBackendSupport(caps, assets, USVK_FRAMEGEN_BACKEND_DLSS, outMissingReason);
    if (outMissingReason)
        *outMissingReason = caps ? "Frame generation not supported for this scaler" : "No Vulkan GPU capability data";
    return false;
}

bool usvkSelectFrameGenBackend(
    const UsVkGpuCapabilities *caps,
    const UsVkInstalledAssets *assets,
    UsVkScalerId scaler,
    UsVkFrameGenChoice choice,
    UsVkFrameGenBackend *outBackend,
    const char **outMissingReason)
{
    UsVkFrameGenBackend backend = USVK_FRAMEGEN_BACKEND_FSR3;
    if (choice > USVK_FRAMEGEN_CHOICE_AUTO && choice < USVK_FRAMEGEN_CHOICE_COUNT) {
        backend = (UsVkFrameGenBackend)(choice - 1);
    } else {
        const UsVkFrameGenBackend preferred = scaler == USVK_SCALER_FSR4 ? USVK_FRAMEGEN_BACKEND_FSR4_ML
            : scaler == USVK_SCALER_DLSS || scaler == USVK_SCALER_DLSS5 ? USVK_FRAMEGEN_BACKEND_DLSS
            : scaler == USVK_SCALER_XESS ? USVK_FRAMEGEN_BACKEND_XESS
            : USVK_FRAMEGEN_BACKEND_FSR3;
        if (usvkCheckFrameGenBackendSupport(caps, assets, preferred, NULL))
            backend = preferred;
    }
    if (outBackend)
        *outBackend = backend;
    return usvkCheckFrameGenBackendSupport(caps, assets, backend, outMissingReason);
}

void usvkEvaluateScalers(
    const UsVkGpuCapabilities *caps,
    const UsVkInstalledAssets *assets,
    UsVkChoiceAvailability outAvail[USVK_SCALER_COUNT])
{
    if (!outAvail)
        return;
    const UsVkScalerId autoBest = usvkResolveAutoScaler(caps, assets);
    for (int i = 0; i < USVK_SCALER_COUNT; ++i) {
        const char *reason = "";
        bool ok = usvkCheckScalerSupport(caps, assets, (UsVkScalerId)i, &reason);
        set_choice(&outAvail[i], ok, ((UsVkScalerId)i == autoBest || i == USVK_SCALER_AUTO), reason);
    }
}
