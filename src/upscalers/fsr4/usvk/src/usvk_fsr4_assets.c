/*
 * Copyright (C) 2026 Q2RTX contributors
 * SPDX-License-Identifier: MIT
 */

#include "usvk_fsr4.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool format_asset_name(
    char *dst,
    size_t dstSize,
    const char *vtag,
    const char *preset,
    const char *tier,
    const char *suffix)
{
    int written = snprintf(dst, dstSize, "fsr4_model_412_%s_%s_%s_%s",
                           vtag, preset, tier, suffix);
    return written > 0 && (size_t)written < dstSize;
}

const char *usvkFsr4GetVariantDirName(UsVkFsr4Variant variant)
{
    switch (variant) {
    case USVK_FSR4_VARIANT_412_NAVI2: return "412_i8_2";
    case USVK_FSR4_VARIANT_412_LITE:  return "412_lite_i8";
    case USVK_FSR4_VARIANT_412_RDNA3: return "412_i8";
    case USVK_FSR4_VARIANT_412_FP8:   return "412_fp8";
    default:                          return "unknown";
    }
}

const char *usvkFsr4GetVariantDisplayName(UsVkFsr4Variant variant)
{
    switch (variant) {
    case USVK_FSR4_VARIANT_AUTO:      return "Auto (Best For GPU)";
    case USVK_FSR4_VARIANT_412_NAVI2: return "FSR 4.1.2 RDNA2 INT8 (Navi2)";
    case USVK_FSR4_VARIANT_412_LITE:  return "FSR 4.1.2 Lite INT8 (12-Pass)";
    case USVK_FSR4_VARIANT_412_RDNA3: return "FSR 4.1.2 RDNA3 INT8/WMMA";
    case USVK_FSR4_VARIANT_412_FP8:   return "FSR 4.1.2 RDNA4 FP8 WMMA";
    default:                          return "Unknown FSR 4 Variant";
    }
}

static const char *variant_file_tag(UsVkFsr4Variant variant)
{
    switch (variant) {
    case USVK_FSR4_VARIANT_412_NAVI2: return "i8_2";
    case USVK_FSR4_VARIANT_412_LITE:  return "lite_i8";
    case USVK_FSR4_VARIANT_412_RDNA3: return "i8";
    case USVK_FSR4_VARIANT_412_FP8:   return "fp8";
    default:                          return NULL;
    }
}

uint32_t usvkFsr4GetPassCount(UsVkFsr4Variant variant)
{
    if (variant == USVK_FSR4_VARIANT_412_LITE)
        return USVK_FSR4_412_LITE_PASS_COUNT;
    if (variant == USVK_FSR4_VARIANT_412_NAVI2 ||
        variant == USVK_FSR4_VARIANT_412_RDNA3 ||
        variant == USVK_FSR4_VARIANT_412_FP8)
        return USVK_FSR4_412_PASS_COUNT;
    return 0u;
}

size_t usvkFsr4GetInitializerByteSize(UsVkFsr4Variant variant)
{
    if (variant == USVK_FSR4_VARIANT_412_LITE)
        return USVK_FSR4_LITE_INITIALIZER_BYTES;
    if (variant == USVK_FSR4_VARIANT_412_NAVI2 ||
        variant == USVK_FSR4_VARIANT_412_RDNA3 ||
        variant == USVK_FSR4_VARIANT_412_FP8)
        return USVK_FSR4_412_INITIALIZER_BYTES;
    return 0u;
}

const char *usvkFsr4SelectAssetTier(uint32_t outputWidth, uint32_t outputHeight)
{
    if (!outputWidth || !outputHeight ||
        outputWidth > USVK_FSR4_MAX_OUTPUT_WIDTH ||
        outputHeight > USVK_FSR4_MAX_OUTPUT_HEIGHT)
        return NULL;
    if (outputWidth > 3840u || outputHeight > 2160u)
        return "4320";
    if (outputWidth > 1920u || outputHeight > 1080u)
        return "2160";
    return "1080";
}

bool usvkFsr4BuildAssetSet(
    UsVkFsr4Variant variant,
    UsVkQualityPreset quality,
    uint32_t outputWidth,
    uint32_t outputHeight,
    UsVkFsr4AssetSet *outAssets)
{
    const char *vtag = variant_file_tag(variant);
    const char *preset = usvkFsr4GetModelPresetName(quality);
    const char *tier = usvkFsr4SelectAssetTier(outputWidth, outputHeight);
    const uint32_t modelPasses = (variant == USVK_FSR4_VARIANT_412_LITE)
        ? USVK_FSR4_LITE_MODEL_PASS_COUNT
        : USVK_FSR4_MODEL_PASS_COUNT;
    const size_t initBytes = usvkFsr4GetInitializerByteSize(variant);

    if (!outAssets || !vtag || !preset || !strcmp(preset, "unknown") || !tier || !initBytes)
        return false;

    memset(outAssets, 0, sizeof(*outAssets));
    outAssets->variant = variant;
    outAssets->quality = quality;
    outAssets->modelPassCount = modelPasses;
    outAssets->expectedInitializerBytes = initBytes;
    snprintf(outAssets->tier, sizeof(outAssets->tier), "%s", tier);

    if (!format_asset_name(outAssets->pre, sizeof(outAssets->pre), vtag, preset, tier, "pre.spv") ||
        !format_asset_name(outAssets->post, sizeof(outAssets->post), vtag, preset, tier, "post.spv"))
        return false;

    if (snprintf(outAssets->initializer, sizeof(outAssets->initializer),
                 "fsr4_model_412_%s_%s_initializers.bin", vtag, preset) < 0)
        return false;

    for (uint32_t pass = 1u; pass <= modelPasses; ++pass) {
        char suffix[32];
        snprintf(suffix, sizeof(suffix), "pass%u.spv", pass);
        if (!format_asset_name(outAssets->model[pass - 1u],
                               sizeof(outAssets->model[pass - 1u]),
                               vtag, preset, tier, suffix))
            return false;
    }

    snprintf(outAssets->rcas, sizeof(outAssets->rcas), "rcas_412.spv");
    snprintf(outAssets->spdAutoExposure, sizeof(outAssets->spdAutoExposure), "spd_auto_exposure_412.spv");
    return true;
}

static bool load_fsr4_file(
    const UsVkAssetLoader *loader,
    const char *filename,
    UsVkFsr4ShaderSet *set,
    uint8_t **outBytes,
    size_t *outSize)
{
    char rel[320];
    int n = snprintf(rel, sizeof(rel), "fsr4_shaders/%s", filename);
    if (n <= 0 || (size_t)n >= sizeof(rel))
        return false;
    if (!usvkAssetLoaderReadBinary(loader, rel, outBytes, outSize))
        return false;
    set->ownedBuffers[set->ownedBufferCount++] = *outBytes;
    return true;
}

UsVkResult usvkFsr4LoadShaderSet(
    UsVkFsr4Variant variant,
    UsVkQualityPreset quality,
    uint32_t maxOutputWidth,
    uint32_t maxOutputHeight,
    const UsVkAssetLoader *loader,
    UsVkFsr4ShaderSet *outSet)
{
    if (!loader || !outSet)
        return USVK_ERROR_INVALID_ARGUMENT;

    UsVkFsr4AssetSet names;
    if (!usvkFsr4BuildAssetSet(variant, quality, maxOutputWidth, maxOutputHeight, &names))
        return USVK_ERROR_INVALID_ARGUMENT;

    memset(outSet, 0, sizeof(*outSet));
    outSet->variant = variant;
    outSet->passCount = names.modelPassCount + 4u;

    const char *passFiles[USVK_FSR4_MAX_PASS_COUNT];
    passFiles[0] = names.pre;
    for (uint32_t i = 0; i < names.modelPassCount; ++i)
        passFiles[1u + i] = names.model[i];
    passFiles[names.modelPassCount + 1u] = names.post;
    passFiles[names.modelPassCount + 2u] = names.rcas;
    passFiles[names.modelPassCount + 3u] = names.spdAutoExposure;

    for (uint32_t i = 0; i < outSet->passCount; ++i) {
        uint8_t *bytes = NULL;
        size_t size = 0;
        if (!load_fsr4_file(loader, passFiles[i], outSet, &bytes, &size) ||
            size < 20u || (size % 4u) != 0u) {
            usvkFsr4FreeShaderSet(outSet, loader);
            return USVK_ERROR_MISSING_ASSETS;
        }
        outSet->passes[i].spirv = (const uint32_t *)bytes;
        outSet->passes[i].sizeBytes = size;
        outSet->passes[i].entryPoint = "main";
    }

    uint8_t *initBytes = NULL;
    size_t initSize = 0;
    if (!load_fsr4_file(loader, names.initializer, outSet, &initBytes, &initSize) ||
        initSize != names.expectedInitializerBytes) {
        usvkFsr4FreeShaderSet(outSet, loader);
        return USVK_ERROR_MISSING_ASSETS;
    }
    outSet->modelInitializer = initBytes;
    outSet->modelInitializerSize = initSize;
    return USVK_OK;
}

void usvkFsr4FreeShaderSet(UsVkFsr4ShaderSet *set, const UsVkAssetLoader *loader)
{
    if (!set)
        return;
    for (size_t i = 0; i < set->ownedBufferCount; ++i) {
        usvkAssetLoaderFreeBinary(loader, (uint8_t *)set->ownedBuffers[i]);
        set->ownedBuffers[i] = NULL;
    }
    memset(set, 0, sizeof(*set));
}

UsVkResult usvkFsr4ValidateShaderSet(
    const UsVkFsr4ShaderSet *set,
    uint32_t *outFirstInvalidPass)
{
    if (outFirstInvalidPass)
        *outFirstInvalidPass = UINT32_MAX;
    if (!set)
        return USVK_ERROR_INVALID_ARGUMENT;

    const uint32_t expectedPasses = usvkFsr4GetPassCount(set->variant);
    const size_t expectedInit = usvkFsr4GetInitializerByteSize(set->variant);
    if (!expectedPasses || set->passCount != expectedPasses ||
        !set->modelInitializer || set->modelInitializerSize != expectedInit)
        return USVK_ERROR_INVALID_ARGUMENT;

    for (uint32_t i = 0; i < set->passCount; ++i) {
        UsVkResult r = usvkFsr4ValidateShaderLayout(set->variant, &set->passes[i], i);
        if (r != USVK_OK) {
            if (outFirstInvalidPass)
                *outFirstInvalidPass = i;
            return r;
        }
    }
    return USVK_OK;
}
