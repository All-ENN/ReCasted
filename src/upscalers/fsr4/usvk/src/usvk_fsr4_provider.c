/*
 * Copyright (C) 2026 Q2RTX contributors
 * SPDX-License-Identifier: MIT
 *
 * FSR 4.1.2 Vulkan provider implementing UsVkFsr4Context lifecycle and dispatch.
 */

#include "internal/usvk_fsr4_internal.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static uint16_t float_to_half(float value)
{
    union { float f; int32_t si; uint32_t ui; } v, s;
    const int32_t inf_n = 0x7f800000;
    const int32_t max_n = 0x477fe000;
    const int32_t min_n = 0x38800000;
    const uint32_t sign_n = 0x80000000u;
    const int32_t nan_n = 0x7f802000;
    const int32_t max_c = 0x23bff;
    const int32_t mul_n = 0x52000000;
    const int32_t sub_c = 0x003ff;
    const int32_t max_d = 0x1c000;
    const int32_t min_d = 0x1c000;
    uint32_t sign;

    v.f = value;
    sign = v.ui & sign_n;
    v.si ^= (int32_t)sign;
    sign >>= 16u;
    s.si = mul_n;
    s.si = (int32_t)(s.f * v.f);
    v.si ^= (s.si ^ v.si) & -(min_n > v.si);
    v.si ^= (inf_n ^ v.si) & -((inf_n > v.si) & (v.si > max_n));
    v.si ^= (nan_n ^ v.si) & -((nan_n > v.si) & (v.si > inf_n));
    v.ui >>= 13u;
    v.si ^= ((v.si - max_d) ^ v.si) & -(v.si > max_c);
    v.si ^= ((v.si - min_d) ^ v.si) & -(v.si > sub_c);
    return (uint16_t)(v.ui | sign);
}

struct UsVkFsr4Context {
    FfxInterface iface;
    void *backendScratch;
    FfxUInt32 effectId;
    UsVkFsr4Variant variant;
    UsVkExtent2D maxRenderSize;
    UsVkExtent2D maxOutputSize;
    bool hdrInput;
    bool depthInverted;
    bool depthInfinite;
    bool autoExposure;
    bool enableSharpening;

    FfxResourceInternal ri_scratch;
    FfxResourceInternal ri_initializer;
    FfxResourceInternal ri_history;
    FfxResourceInternal ri_recurrent[2];
    FfxResourceInternal ri_reprojected;
    FfxResourceInternal ri_rcas_temp;
    FfxResourceInternal ri_exposure;
    FfxResourceInternal ri_spd_atomic;
    FfxResourceInternal ri_spd_mip5;

    int recurrent_idx;
    float previous_pre_exposure;
    bool auto_exposure_last_enabled;
    bool valid;
    bool resources_ok;
};

static const FfxResourceInternal RI_NONE = { UINT32_MAX };

static FfxErrorCode create_internal_tex(
    UsVkFsr4Context *c, uint32_t w, uint32_t h, FfxSurfaceFormat fmt, FfxResourceInternal *out)
{
    FfxCreateResourceDescription desc;
    memset(&desc, 0, sizeof(desc));
    desc.type = FFX_RESOURCE_TYPE_TEXTURE2D;
    desc.format = fmt;
    desc.width = w;
    desc.height = h;
    return c->iface.fpCreateResource(&c->iface, &desc, c->effectId, out);
}

static FfxErrorCode create_internal_buf(
    UsVkFsr4Context *c, uint32_t sizeBytes, const void *initialData, FfxResourceInternal *out)
{
    FfxCreateResourceDescription desc;
    memset(&desc, 0, sizeof(desc));
    desc.type = FFX_RESOURCE_TYPE_BUFFER;
    desc.format = FFX_SURFACE_FORMAT_UNKNOWN;
    desc.width = sizeBytes;
    desc.height = 0;
    desc.initDataSize = sizeBytes;
    desc.initData = initialData;
    return c->iface.fpCreateResource(&c->iface, &desc, c->effectId, out);
}

static FfxErrorCode create_internal_resources(UsVkFsr4Context *c)
{
    FfxErrorCode err;
    const uint32_t dw = (c->maxOutputSize.width + 7u) & ~7u;
    const uint32_t dh = (c->maxOutputSize.height + 7u) & ~7u;
    size_t initSize = 0;
    const void *initializer = usvkFsr4BackendGetModelInitializer(&c->iface, &initSize);
    const size_t scratchSize = usvkFsr4GetScratchSize(c->variant, dw, dh);

    if (!scratchSize || scratchSize > UINT32_MAX ||
        !initializer || !initSize || initSize > UINT32_MAX)
        return FFX_ERROR_INVALID_ARGUMENT;

    err = create_internal_buf(c, (uint32_t)scratchSize, NULL, &c->ri_scratch);
    if (err != FFX_OK) return err;
    err = create_internal_buf(c, (uint32_t)initSize, initializer, &c->ri_initializer);
    if (err != FFX_OK) return err;

    err = create_internal_tex(c, dw, dh, FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT, &c->ri_history);
    if (err != FFX_OK) return err;
    for (int i = 0; i < 2; ++i) {
        err = create_internal_tex(c, dw, dh, FFX_SURFACE_FORMAT_R8G8B8A8_UNORM, &c->ri_recurrent[i]);
        if (err != FFX_OK) return err;
    }
    err = create_internal_tex(c, dw, dh, FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT, &c->ri_reprojected);
    if (err != FFX_OK) return err;
    err = create_internal_tex(c, dw, dh, FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT, &c->ri_rcas_temp);
    if (err != FFX_OK) return err;

    err = create_internal_tex(c, 2u, 1u, FFX_SURFACE_FORMAT_R32_FLOAT, &c->ri_exposure);
    if (err != FFX_OK) return err;
    err = create_internal_tex(c, 1u, 1u, FFX_SURFACE_FORMAT_R32_UINT, &c->ri_spd_atomic);
    if (err != FFX_OK) return err;
    err = create_internal_tex(c, (c->maxRenderSize.width + 15u) / 16u,
                              (c->maxRenderSize.height + 15u) / 16u,
                              FFX_SURFACE_FORMAT_R32_FLOAT, &c->ri_spd_mip5);
    if (err != FFX_OK) return err;

    const FfxResourceInternal zeroTargets[] = {
        c->ri_history, c->ri_recurrent[0], c->ri_recurrent[1],
        c->ri_reprojected, c->ri_rcas_temp, c->ri_spd_atomic
    };
    for (size_t i = 0; i < sizeof(zeroTargets) / sizeof(zeroTargets[0]); ++i) {
        FfxGpuJobDescription clearJob;
        memset(&clearJob, 0, sizeof(clearJob));
        clearJob.jobType = FFX_GPU_JOB_CLEAR_FLOAT;
        clearJob.clearJobDescriptor.target = zeroTargets[i];
        err = c->iface.fpScheduleGpuJob(&c->iface, &clearJob);
        if (err != FFX_OK) return err;
    }
    {
        FfxGpuJobDescription clearExp;
        memset(&clearExp, 0, sizeof(clearExp));
        clearExp.jobType = FFX_GPU_JOB_CLEAR_FLOAT;
        clearExp.clearJobDescriptor.target = c->ri_exposure;
        clearExp.clearJobDescriptor.color[0] = 1.0f;
        err = c->iface.fpScheduleGpuJob(&c->iface, &clearExp);
        if (err != FFX_OK) return err;
    }

    c->recurrent_idx = 0;
    c->previous_pre_exposure = 1.0f;
    c->auto_exposure_last_enabled = false;
    c->resources_ok = true;
    return FFX_OK;
}

static FfxSurfaceFormat vk_to_ffx_surface_format(VkFormat fmt)
{
    switch (fmt) {
    case VK_FORMAT_R32G32B32A32_SFLOAT:     return FFX_SURFACE_FORMAT_R32G32B32A32_FLOAT;
    case VK_FORMAT_R16G16B16A16_SFLOAT:     return FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT;
    case VK_FORMAT_R16G16_SFLOAT:           return FFX_SURFACE_FORMAT_R16G16_FLOAT;
    case VK_FORMAT_R32_SFLOAT:              return FFX_SURFACE_FORMAT_R32_FLOAT;
    case VK_FORMAT_R32_UINT:                return FFX_SURFACE_FORMAT_R32_UINT;
    case VK_FORMAT_R16_SFLOAT:              return FFX_SURFACE_FORMAT_R16_FLOAT;
    case VK_FORMAT_R8G8B8A8_UNORM:          return FFX_SURFACE_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return FFX_SURFACE_FORMAT_R11G11B10_FLOAT;
    case VK_FORMAT_R16G16_UINT:             return FFX_SURFACE_FORMAT_R16G16_UINT;
    case VK_FORMAT_R8_UINT:                 return FFX_SURFACE_FORMAT_R8_UINT;
    case VK_FORMAT_R8_UNORM:                return FFX_SURFACE_FORMAT_R8_UNORM;
    default:                                return FFX_SURFACE_FORMAT_UNKNOWN;
    }
}

static FfxApiResource make_ffx_resource(const UsVkImage *img, FfxApiResourceState state, uint32_t width, uint32_t height, VkFormat fallbackFmt)
{
    FfxApiResource res;
    memset(&res, 0, sizeof(res));
    if (!img || !img->image || !img->view)
        return res;
    VkFormat vkFmt = img->vkFormat != VK_FORMAT_UNDEFINED
        ? img->vkFormat
        : (img->format != USVK_FORMAT_UNKNOWN ? usvkSurfaceFormatToVkFormat(img->format) : fallbackFmt);
    res.resource = (void *)img->view;
    res.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
    res.description.format = (uint32_t)vk_to_ffx_surface_format(vkFmt);
    res.description.width = img->extent.width ? img->extent.width : width;
    res.description.height = img->extent.height ? img->extent.height : height;
    res.description.mipCount = img->mipLevels ? img->mipLevels : 1u;
    res.state = state;
    return res;
}

static UsVkResult register_external_image(
    UsVkFsr4Context *c,
    const UsVkImage *img,
    bool isOutput,
    uint32_t w,
    uint32_t h,
    VkFormat fallbackFmt,
    FfxResourceInternal *outInternal)
{
    VkImageLayout curLayout = usvkImageLayoutToVkLayout(img->layout);
    VkImageLayout restoreLayout = (curLayout == VK_IMAGE_LAYOUT_UNDEFINED && isOutput)
        ? VK_IMAGE_LAYOUT_GENERAL : curLayout;
    if (restoreLayout != VK_IMAGE_LAYOUT_UNDEFINED) {
        UsVkFsr4ExternalImageState st;
        memset(&st, 0, sizeof(st));
        st.structSize = sizeof(st);
        st.image = img->image;
        st.view = img->view;
        st.layout = curLayout;
        st.stageMask = (curLayout == VK_IMAGE_LAYOUT_UNDEFINED)
            ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        st.accessMask = (curLayout == VK_IMAGE_LAYOUT_UNDEFINED)
            ? 0u : (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        const bool isDepth = (curLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
        st.aspectMask = isDepth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        st.restoreLayout = restoreLayout;
        st.restoreStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        st.restoreAccessMask = isOutput
            ? (VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT)
            : (isDepth ? VK_ACCESS_SHADER_READ_BIT
                       : (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT));
        if (usvkFsr4BackendSetExternalImageState(&c->iface, &st) != VK_SUCCESS)
            return USVK_ERROR_VULKAN;
    }

    FfxApiResource res = make_ffx_resource(
        img,
        isOutput ? FFX_API_RESOURCE_STATE_UNORDERED_ACCESS : FFX_API_RESOURCE_STATE_COMPUTE_READ,
        w, h, fallbackFmt);
    outInternal->internalIndex = UINT32_MAX;
    if (c->iface.fpRegisterResource(&c->iface, &res, c->effectId, outInternal) != FFX_OK)
        return USVK_ERROR_VULKAN;
    return USVK_OK;
}

UsVkResult usvkFsr4Create(
    const UsVkFsr4CreateInfo *info,
    UsVkFsr4Context **outContext)
{
    if (outContext)
        *outContext = NULL;
    if (!info || !outContext || !info->physicalDevice || !info->device ||
        !info->maxRenderSize.width || !info->maxRenderSize.height ||
        !info->maxOutputSize.width || !info->maxOutputSize.height ||
        info->maxOutputSize.width > USVK_FSR4_MAX_OUTPUT_WIDTH ||
        info->maxOutputSize.height > USVK_FSR4_MAX_OUTPUT_HEIGHT)
        return USVK_ERROR_INVALID_ARGUMENT;

    UsVkFsr4Variant variant = info->variant;
    if (variant == USVK_FSR4_VARIANT_AUTO) {
        UsVkGpuCapabilities caps;
        UsVkInstalledAssets assets;
        bool hasAssets = info->assetLoader != NULL;
        bool found = false;
        if (!usvkQueryDeviceCapabilities(info->physicalDevice, &caps))
            return USVK_ERROR_VULKAN;
        if (hasAssets)
            usvkProbeInstalledAssets(info->assetLoader, &assets);
        variant = usvkSelectBestFsr4Variant(&caps, hasAssets ? &assets : NULL, &found);
        if (!found)
            return hasAssets ? USVK_ERROR_MISSING_ASSETS : USVK_ERROR_INCOMPATIBLE_DEVICE;
    }

    UsVkFsr4ShaderSet loadedSet;
    memset(&loadedSet, 0, sizeof(loadedSet));
    const UsVkFsr4ShaderSet *shaderSet = info->shaders;
    if (!shaderSet) {
        if (!info->assetLoader)
            return USVK_ERROR_MISSING_ASSETS;
        UsVkQualityPreset preset = (info->quality < USVK_QUALITY_COUNT)
            ? info->quality
            : usvkFsr4SelectModelPreset(info->maxRenderSize.width, info->maxOutputSize.width);
        UsVkResult lr = usvkFsr4LoadShaderSet(
            variant, preset, info->maxOutputSize.width, info->maxOutputSize.height,
            info->assetLoader, &loadedSet);
        if (lr != USVK_OK)
            return lr;
        shaderSet = &loadedSet;
    }

    UsVkFsr4Context *c = (UsVkFsr4Context *)calloc(1, sizeof(*c));
    if (!c) {
        if (shaderSet == &loadedSet)
            usvkFsr4FreeShaderSet(&loadedSet, info->assetLoader);
        return USVK_ERROR_OUT_OF_MEMORY;
    }

    const size_t scratchBytes = usvkFsr4BackendGetScratchSize();
    c->backendScratch = calloc(1, scratchBytes);
    if (!c->backendScratch) {
        if (shaderSet == &loadedSet)
            usvkFsr4FreeShaderSet(&loadedSet, info->assetLoader);
        free(c);
        return USVK_ERROR_OUT_OF_MEMORY;
    }

    c->variant = variant;
    c->maxRenderSize = info->maxRenderSize;
    c->maxOutputSize = info->maxOutputSize;
    c->hdrInput = info->hdrInput;
    c->depthInverted = info->depthInverted;
    c->depthInfinite = info->depthInfinite;
    c->autoExposure = info->autoExposure;
    c->enableSharpening = info->enableSharpening;

    UsVkFsr4BackendCreateInfo bci;
    memset(&bci, 0, sizeof(bci));
    bci.device = info->device;
    bci.physicalDevice = info->physicalDevice;
    bci.allocator = info->allocator;
    bci.scratchBuffer = c->backendScratch;
    bci.scratchBufferSize = scratchBytes;
    bci.variant = variant;
    bci.shaders = shaderSet->passes;
    bci.shaderCount = shaderSet->passCount;
    bci.modelInitializer = shaderSet->modelInitializer;
    bci.modelInitializerSize = shaderSet->modelInitializerSize;

    VkResult vr = usvkFsr4BackendCreateContext(&bci, &c->iface);
    if (shaderSet == &loadedSet)
        usvkFsr4FreeShaderSet(&loadedSet, info->assetLoader);

    if (vr != VK_SUCCESS) {
        free(c->backendScratch);
        free(c);
        return (vr == VK_ERROR_FEATURE_NOT_PRESENT || vr == VK_ERROR_FORMAT_NOT_SUPPORTED)
            ? USVK_ERROR_INCOMPATIBLE_DEVICE : USVK_ERROR_VULKAN;
    }

    FfxEffectBindlessConfig bindlessCfg = { 0, 0, 0, 1 };
    FfxErrorCode err = c->iface.fpCreateBackendContext(
        &c->iface, FFX_EFFECT_FSR4UPSCALER, &bindlessCfg, &c->effectId);
    if (err != FFX_OK) {
        usvkFsr4BackendDestroyContext(&c->iface);
        free(c->backendScratch);
        free(c);
        return USVK_ERROR_VULKAN;
    }

    err = create_internal_resources(c);
    if (err != FFX_OK) {
        c->iface.fpDestroyBackendContext(&c->iface, c->effectId);
        usvkFsr4BackendDestroyContext(&c->iface);
        free(c->backendScratch);
        free(c);
        return USVK_ERROR_VULKAN;
    }

    c->valid = true;
    *outContext = c;
    return USVK_OK;
}

UsVkResult usvkFsr4Dispatch(
    UsVkFsr4Context *c,
    const UsVkFsr4DispatchDesc *d)
{
    if (!c || !d || !c->valid || !c->resources_ok || !d->commandBuffer ||
        !d->color.image || !d->color.view ||
        !d->depth.image || !d->depth.view ||
        !d->motionVectors.image || !d->motionVectors.view ||
        !d->output.image || !d->output.view)
        return USVK_ERROR_INVALID_ARGUMENT;

    const uint32_t rw = d->renderSize.width;
    const uint32_t rh = d->renderSize.height;
    const uint32_t dw = d->outputSize.width ? d->outputSize.width : c->maxOutputSize.width;
    const uint32_t dh = d->outputSize.height ? d->outputSize.height : c->maxOutputSize.height;
    if (!rw || !rh || rw > c->maxRenderSize.width || rh > c->maxRenderSize.height ||
        dw > c->maxOutputSize.width || dh > c->maxOutputSize.height)
        return USVK_ERROR_INVALID_ARGUMENT;

    UsVkFsr4Schedule schedule;
    if (!usvkFsr4BuildSchedule(c->variant, dw, dh,
                              c->maxOutputSize.width, c->maxOutputSize.height, &schedule))
        return USVK_ERROR_INVALID_ARGUMENT;

    const uint32_t postPassIdx = schedule.modelPassCount + 1u;
    const uint32_t rcasPassIdx = postPassIdx + 1u;
    const uint32_t spdPassIdx = postPassIdx + 2u;

    if (usvkFsr4BackendBeginFrame(&c->iface, d->frameIndex) != VK_SUCCESS)
        return USVK_ERROR_VULKAN;

    FfxResourceInternal ri_color = RI_NONE;
    FfxResourceInternal ri_depth = RI_NONE;
    FfxResourceInternal ri_mv = RI_NONE;
    FfxResourceInternal ri_output = RI_NONE;
    if (register_external_image(c, &d->color, false, rw, rh, VK_FORMAT_R16G16B16A16_SFLOAT, &ri_color) != USVK_OK ||
        register_external_image(c, &d->depth, false, rw, rh, VK_FORMAT_R32_SFLOAT, &ri_depth) != USVK_OK ||
        register_external_image(c, &d->motionVectors, false, rw, rh, VK_FORMAT_R16G16_SFLOAT, &ri_mv) != USVK_OK ||
        register_external_image(c, &d->output, true, dw, dh, VK_FORMAT_R16G16B16A16_SFLOAT, &ri_output) != USVK_OK) {
        c->iface.fpUnregisterResources(&c->iface, (FfxCommandList)d->commandBuffer, c->effectId);
        return USVK_ERROR_VULKAN;
    }

    FfxResourceInternal ri_history = c->ri_history;
    FfxResourceInternal ri_recurrent_r = c->ri_recurrent[c->recurrent_idx];
    FfxResourceInternal ri_recurrent_w = c->ri_recurrent[c->recurrent_idx ^ 1];
    FfxResourceInternal ri_reprojected = c->ri_reprojected;
    FfxResourceInternal ri_rcas_temp = c->ri_rcas_temp;
    FfxResourceInternal ri_exposure = c->ri_exposure;
    FfxResourceInternal ri_spd_atomic = c->ri_spd_atomic;
    FfxResourceInternal ri_spd_mip5 = c->ri_spd_mip5;
    FfxResourceInternal ri_scratch = c->ri_scratch;
    FfxResourceInternal ri_initializer = c->ri_initializer;

    const bool runRcas = c->enableSharpening && d->sharpness > 0.0f;

    struct {
        float inv_size[2];
        float scale[2];
        float inv_scale[2];
        float jitter[2];
        float mv_scale[2];
        float tex_size[2];
        float max_renderSize[2];
        float fMotionVectorJitterCancellation[2];
        uint32_t width;
        uint32_t height;
        uint32_t reset;
        uint32_t width_lr;
        uint32_t height_lr;
        float preExposure;
        float previous_preExposure;
        uint32_t rcas_enabled;
        float rcas_sharpness;
        float _pad1;
    } cb;
    memset(&cb, 0, sizeof(cb));
    cb.inv_size[0] = 1.0f / (float)dw;
    cb.inv_size[1] = 1.0f / (float)dh;
    cb.scale[0] = (float)dw / (float)rw;
    cb.scale[1] = (float)dh / (float)rh;
    cb.inv_scale[0] = (float)rw / (float)dw;
    cb.inv_scale[1] = (float)rh / (float)dh;
    cb.jitter[0] = d->jitterOffset.x;
    cb.jitter[1] = d->jitterOffset.y;
    cb.mv_scale[0] = (d->motionVectorScale.x != 0.0f ? d->motionVectorScale.x : (float)rw) / (float)rw;
    cb.mv_scale[1] = (d->motionVectorScale.y != 0.0f ? d->motionVectorScale.y : (float)rh) / (float)rh;
    cb.tex_size[0] = (float)((c->maxOutputSize.width + 7u) & ~7u);
    cb.tex_size[1] = (float)((c->maxOutputSize.height + 7u) & ~7u);
    cb.max_renderSize[0] = (float)c->maxRenderSize.width;
    cb.max_renderSize[1] = (float)c->maxRenderSize.height;
    cb.width = schedule.alignedWidth;
    cb.height = schedule.alignedHeight;
    cb.reset = d->reset ? 1u : 0u;
    cb.width_lr = rw;
    cb.height_lr = rh;
    cb.preExposure = (d->preExposure > 0.0f) ? d->preExposure : 1.0f;
    cb.previous_preExposure = c->previous_pre_exposure;
    cb.rcas_enabled = runRcas ? 1u : 0u;
    cb.rcas_sharpness = d->sharpness;

    FfxConstantBuffer cbHandle = {{0}};
    FfxConstantBuffer tensorSizesHandle = {{0}};
    if (c->iface.fpStageConstantBufferDataFunc(&c->iface, &cb, (FfxUInt32)sizeof(cb), &cbHandle) != FFX_OK)
        goto dispatch_error;

    const FfxUInt32 tensorBytes = (FfxUInt32)(schedule.tensorCount * sizeof(schedule.tensorSizes[0]));
    if (!tensorBytes ||
        c->iface.fpStageConstantBufferDataFunc(&c->iface, schedule.tensorSizes, tensorBytes, &tensorSizesHandle) != FFX_OK)
        goto dispatch_error;

    if (c->autoExposure) {
        struct {
            uint32_t mips;
            uint32_t numWorkGroups;
            uint32_t workGroupOffset[2];
            float invInputSize[2];
            float preExposure;
            float padding;
        } spdCb;
        FfxConstantBuffer spdHandle = {{0}};
        FfxGpuJobDescription job;
        FfxComputeJobDescription *cj;
        UsVkFsr4SpdSchedule spdSchedule;

        if (!usvkFsr4BuildSpdSchedule(rw, rh, &spdSchedule))
            goto dispatch_error;
        memset(&spdCb, 0, sizeof(spdCb));
        spdCb.mips = spdSchedule.mipCount;
        spdCb.numWorkGroups = spdSchedule.workgroupCount;
        spdCb.invInputSize[0] = 1.0f / (float)rw;
        spdCb.invInputSize[1] = 1.0f / (float)rh;
        spdCb.preExposure = cb.preExposure;
        if (c->iface.fpStageConstantBufferDataFunc(&c->iface, &spdCb, (FfxUInt32)sizeof(spdCb), &spdHandle) != FFX_OK)
            goto dispatch_error;

        memset(&job, 0, sizeof(job));
        job.jobType = FFX_GPU_JOB_COMPUTE;
        cj = &job.computeJobDescriptor;
        cj->pipeline.pipeline = (FfxPipeline)(uintptr_t)(spdPassIdx + 1u);
        cj->pipeline.srvTextureCount = 1u;
        cj->srvTextures[0].resource = ri_color;
        cj->pipeline.uavTextureCount = 3u;
        cj->uavTextures[0].resource = ri_spd_atomic;
        cj->uavTextures[1].resource = ri_spd_mip5;
        cj->uavTextures[2].resource = ri_exposure;
        cj->pipeline.constCount = 1u;
        cj->cbs[0] = spdHandle;
        cj->dimensions[0] = spdSchedule.dispatch.x;
        cj->dimensions[1] = spdSchedule.dispatch.y;
        cj->dimensions[2] = 1u;
        if (c->iface.fpScheduleGpuJob(&c->iface, &job) != FFX_OK)
            goto dispatch_error;
    } else if (c->auto_exposure_last_enabled) {
        FfxGpuJobDescription clearJob;
        memset(&clearJob, 0, sizeof(clearJob));
        clearJob.jobType = FFX_GPU_JOB_CLEAR_FLOAT;
        clearJob.clearJobDescriptor.target = ri_exposure;
        clearJob.clearJobDescriptor.color[0] = 1.0f;
        if (c->iface.fpScheduleGpuJob(&c->iface, &clearJob) != FFX_OK)
            goto dispatch_error;
    }

    for (uint32_t pass = 0u; pass <= postPassIdx; ++pass) {
        FfxGpuJobDescription job;
        FfxComputeJobDescription *cj = &job.computeJobDescriptor;
        memset(&job, 0, sizeof(job));
        job.jobType = FFX_GPU_JOB_COMPUTE;
        cj->pipeline.pipeline = (FfxPipeline)(uintptr_t)(pass + 1u);

        if (pass == 0u) {
            cj->pipeline.srvTextureCount = 7u;
            cj->srvTextures[0].resource = ri_history;
            cj->srvTextures[1].resource = ri_mv;
            cj->srvTextures[2].resource = ri_depth;
            cj->srvTextures[3].resource = ri_color;
            cj->srvTextures[4].resource = ri_recurrent_r;
            cj->srvTextures[5].resource = RI_NONE;
            cj->srvTextures[6].resource = ri_exposure;

            cj->pipeline.uavTextureCount = 4u;
            cj->uavTextures[0].resource = RI_NONE;
            cj->uavTextures[1].resource = RI_NONE;
            cj->uavTextures[2].resource = RI_NONE;
            cj->uavTextures[3].resource = ri_reprojected;

            cj->pipeline.uavBufferCount = 1u;
            cj->uavBuffers[0].resource = ri_scratch;
            cj->pipeline.uavBufferBindings[0].bindingIndex = 11u;

            cj->pipeline.srvBufferCount = 1u;
            cj->srvBuffers[0].resource = ri_initializer;
            cj->pipeline.constCount = 1u;
            cj->cbs[0] = cbHandle;

            cj->dimensions[0] = schedule.pre.x;
            cj->dimensions[1] = schedule.pre.y;
            cj->dimensions[2] = schedule.pre.z;
        } else if (pass == postPassIdx) {
            cj->pipeline.srvTextureCount = 10u;
            for (uint32_t i = 0u; i < 10u; ++i)
                cj->srvTextures[i].resource = RI_NONE;
            cj->srvTextures[3].resource = ri_color;
            cj->srvTextures[6].resource = ri_exposure;
            cj->srvTextures[9].resource = ri_reprojected;

            cj->pipeline.uavTextureCount = 7u;
            for (uint32_t i = 0u; i < 7u; ++i)
                cj->uavTextures[i].resource = RI_NONE;
            cj->uavTextures[1].resource = ri_history;
            cj->uavTextures[2].resource = runRcas ? ri_rcas_temp : ri_output;
            cj->uavTextures[6].resource = ri_recurrent_w;

            cj->pipeline.uavBufferCount = 1u;
            cj->uavBuffers[0].resource = ri_scratch;
            cj->pipeline.uavBufferBindings[0].bindingIndex = 11u;

            cj->pipeline.constCount = 1u;
            cj->cbs[0] = cbHandle;
            if (c->variant == USVK_FSR4_VARIANT_412_FP8) {
                cj->pipeline.srvBufferCount = 1u;
                cj->srvBuffers[0].resource = ri_initializer;
            }

            cj->dimensions[0] = schedule.post.x;
            cj->dimensions[1] = schedule.post.y;
            cj->dimensions[2] = schedule.post.z;
        } else {
            cj->pipeline.srvBufferCount = 2u;
            cj->pipeline.uavBufferCount = 2u;
            cj->srvBuffers[0].resource = ri_scratch;
            cj->srvBuffers[1].resource = ri_initializer;
            cj->uavBuffers[0].resource = ri_scratch;
            cj->uavBuffers[1].resource = ri_scratch;
            cj->pipeline.constCount = 1u;
            cj->cbs[0] = tensorSizesHandle;
            cj->dimensions[0] = schedule.model[pass - 1u].x;
            cj->dimensions[1] = schedule.model[pass - 1u].y;
            cj->dimensions[2] = schedule.model[pass - 1u].z;
        }

        if (c->iface.fpScheduleGpuJob(&c->iface, &job) != FFX_OK)
            goto dispatch_error;
    }

    if (runRcas) {
        struct {
            uint32_t config[4];
            float preExposure;
            uint32_t pad[3];
        } rcasCb;
        const float amount = fminf(fmaxf(d->sharpness, 0.0f), 1.0f);
        const float rcasLinear = exp2f(-(2.0f - 2.0f * amount));
        FfxConstantBuffer rcasHandle = {{0}};
        FfxGpuJobDescription job;
        FfxComputeJobDescription *cj = &job.computeJobDescriptor;

        memset(&rcasCb, 0, sizeof(rcasCb));
        memcpy(&rcasCb.config[0], &rcasLinear, sizeof(rcasLinear));
        rcasCb.config[1] = (uint32_t)float_to_half(rcasLinear) |
                           ((uint32_t)float_to_half(rcasLinear) << 16u);
        rcasCb.preExposure = cb.preExposure;
        if (c->iface.fpStageConstantBufferDataFunc(&c->iface, &rcasCb, (FfxUInt32)sizeof(rcasCb), &rcasHandle) != FFX_OK)
            goto dispatch_error;

        memset(&job, 0, sizeof(job));
        job.jobType = FFX_GPU_JOB_COMPUTE;
        cj->pipeline.pipeline = (FfxPipeline)(uintptr_t)(rcasPassIdx + 1u);
        cj->pipeline.srvTextureCount = 19u;
        cj->pipeline.uavTextureCount = 12u;
        for (uint32_t i = 0u; i < 19u; ++i)
            cj->srvTextures[i].resource = RI_NONE;
        for (uint32_t i = 0u; i < 12u; ++i)
            cj->uavTextures[i].resource = RI_NONE;
        cj->srvTextures[6].resource = ri_exposure;
        cj->srvTextures[18].resource = ri_rcas_temp;
        cj->uavTextures[11].resource = ri_output;
        cj->pipeline.constCount = 1u;
        cj->cbs[0] = rcasHandle;
        cj->dimensions[0] = schedule.rcas.x;
        cj->dimensions[1] = schedule.rcas.y;
        cj->dimensions[2] = schedule.rcas.z;
        if (c->iface.fpScheduleGpuJob(&c->iface, &job) != FFX_OK)
            goto dispatch_error;
    }

    if (c->iface.fpExecuteGpuJobs(&c->iface, (FfxCommandList)d->commandBuffer, c->effectId) != FFX_OK)
        goto dispatch_error;

    if (c->iface.fpUnregisterResources(&c->iface, (FfxCommandList)d->commandBuffer, c->effectId) != FFX_OK)
        return USVK_ERROR_VULKAN;

    c->previous_pre_exposure = cb.preExposure;
    c->auto_exposure_last_enabled = c->autoExposure;
    c->recurrent_idx ^= 1;
    return USVK_OK;

dispatch_error:
    c->iface.fpUnregisterResources(&c->iface, (FfxCommandList)d->commandBuffer, c->effectId);
    return USVK_ERROR_VULKAN;
}

UsVkResult usvkFsr4RetireFrame(UsVkFsr4Context *c, uint64_t completedFrameIndex)
{
    if (!c || !c->valid)
        return USVK_ERROR_INVALID_ARGUMENT;
    return usvkFsr4BackendRetireFrame(&c->iface, completedFrameIndex) == VK_SUCCESS
        ? USVK_OK : USVK_ERROR_VULKAN;
}

UsVkResult usvkFsr4GetMemoryUsage(
    const UsVkFsr4Context *c,
    uint64_t *outDeviceBytes,
    uint64_t *outHostBytes)
{
    if (outDeviceBytes) *outDeviceBytes = 0u;
    if (outHostBytes) *outHostBytes = 0u;
    if (!c || !c->valid || !c->iface.fpGetEffectGpuMemoryUsage)
        return USVK_ERROR_INVALID_ARGUMENT;

    FfxApiEffectMemoryUsage usage = { 0u, 0u };
    FfxInterface *iface = (FfxInterface *)&c->iface;
    if (iface->fpGetEffectGpuMemoryUsage(iface, c->effectId, &usage) != FFX_OK)
        return USVK_ERROR_VULKAN;
    if (outDeviceBytes) *outDeviceBytes = usage.totalUsageInBytes;
    if (outHostBytes) *outHostBytes = sizeof(*c) + usvkFsr4BackendGetScratchSize();
    return USVK_OK;
}

void usvkFsr4Destroy(UsVkFsr4Context *c)
{
    if (!c)
        return;
    if (c->valid && c->iface.fpDestroyBackendContext)
        c->iface.fpDestroyBackendContext(&c->iface, c->effectId);
    usvkFsr4BackendDestroyContext(&c->iface);
    free(c->backendScratch);
    free(c);
}
