/*
 * Copyright (C) 2026 Q2RTX contributors
 * SPDX-License-Identifier: MIT
 */

#include "usvk_fsr4.h"

#include <limits.h>
#include <string.h>

static uint32_t div_round_up(uint32_t value, uint32_t divisor)
{
    return value / divisor + (value % divisor != 0u);
}

static UsVkFsr4DispatchSize dispatch_size(uint32_t x, uint32_t y)
{
    UsVkFsr4DispatchSize result = { x, y, 1u };
    return result;
}

static UsVkFsr4DispatchSize post_pad_dispatch(
    uint32_t tw, uint32_t th, uint32_t mw, uint32_t mh, uint32_t pad)
{
    int32_t diff_h = (int32_t)(mh + pad) - (int32_t)th;
    int32_t diff_w = (int32_t)(mw + pad) - (int32_t)tw;
    uint32_t dh = (uint32_t)((diff_h > 1 ? 1 : diff_h) + (int32_t)pad);
    uint32_t dw = (uint32_t)((diff_w > 5 ? 5 : diff_w) + (int32_t)pad);
    uint32_t border = (tw + dw) * (th + dh) - tw * th;
    return dispatch_size(div_round_up(border, 32u), 1u);
}

const char *usvkFsr4GetModelPresetName(UsVkQualityPreset quality)
{
    switch (quality) {
    case USVK_QUALITY_NATIVE_AA:         return "native";
    case USVK_QUALITY_QUALITY:           return "quality";
    case USVK_QUALITY_BALANCED:          return "balanced";
    case USVK_QUALITY_PERFORMANCE:       return "performance";
    case USVK_QUALITY_ULTRA_PERFORMANCE: return "ultraperf";
    case USVK_QUALITY_CUSTOM:            return "drs";
    default:                             return "unknown";
    }
}

UsVkQualityPreset usvkFsr4SelectModelPreset(uint32_t renderWidth, uint32_t outputWidth)
{
    if (!renderWidth)
        return USVK_QUALITY_NATIVE_AA;
    float ratio = (float)outputWidth / (float)renderWidth;
    if (ratio >= 2.99f)
        return USVK_QUALITY_ULTRA_PERFORMANCE;
    if (ratio >= 1.99f)
        return USVK_QUALITY_PERFORMANCE;
    if (ratio >= 1.69f)
        return USVK_QUALITY_BALANCED;
    if (ratio >= 1.50f)
        return USVK_QUALITY_QUALITY;
    return USVK_QUALITY_NATIVE_AA;
}

size_t usvkFsr4GetScratchSize(
    UsVkFsr4Variant variant,
    uint32_t maxOutputWidth,
    uint32_t maxOutputHeight)
{
    if (!maxOutputWidth || !maxOutputHeight ||
        maxOutputWidth > USVK_FSR4_MAX_OUTPUT_WIDTH ||
        maxOutputHeight > USVK_FSR4_MAX_OUTPUT_HEIGHT)
        return 0u;

    if (variant == USVK_FSR4_VARIANT_412_LITE) {
        if (maxOutputWidth <= 1920u && maxOutputHeight <= 1080u)
            return 25027392u;
        if (maxOutputWidth <= 3840u && maxOutputHeight <= 2160u)
            return 99820992u;
        return 398707392u;
    }

    if (variant == USVK_FSR4_VARIANT_412_NAVI2 ||
        variant == USVK_FSR4_VARIANT_412_RDNA3 ||
        variant == USVK_FSR4_VARIANT_412_FP8) {
        if (maxOutputWidth <= 1920u && maxOutputHeight <= 1080u)
            return 20880256u;
        if (maxOutputWidth <= 3840u && maxOutputHeight <= 2160u)
            return 83232256u;
        return 332352256u;
    }

    return 0u;
}

bool usvkFsr4BuildSpdSchedule(
    uint32_t renderWidth,
    uint32_t renderHeight,
    UsVkFsr4SpdSchedule *outSchedule)
{
    UsVkFsr4SpdSchedule schedule;
    uint32_t maxDimension;

    if (!outSchedule || !renderWidth || !renderHeight)
        return false;

    memset(&schedule, 0, sizeof(schedule));
    schedule.dispatch = dispatch_size(div_round_up(renderWidth, 64u),
                                      div_round_up(renderHeight, 64u));
    if (schedule.dispatch.x > UINT32_MAX / schedule.dispatch.y)
        return false;
    schedule.workgroupCount = schedule.dispatch.x * schedule.dispatch.y;
    maxDimension = renderWidth > renderHeight ? renderWidth : renderHeight;
    while (maxDimension > 1u && schedule.mipCount < 12u) {
        maxDimension >>= 1u;
        ++schedule.mipCount;
    }

    *outSchedule = schedule;
    return true;
}

bool usvkFsr4BuildSchedule(
    UsVkFsr4Variant variant,
    uint32_t outputWidth,
    uint32_t outputHeight,
    uint32_t maxOutputWidth,
    uint32_t maxOutputHeight,
    UsVkFsr4Schedule *outSchedule)
{
    UsVkFsr4Schedule schedule;
    uint32_t tierMaxW, tierMaxH;

    if (!outSchedule || !outputWidth || !outputHeight ||
        !maxOutputWidth || !maxOutputHeight ||
        outputWidth > maxOutputWidth || outputHeight > maxOutputHeight ||
        maxOutputWidth > USVK_FSR4_MAX_OUTPUT_WIDTH ||
        maxOutputHeight > USVK_FSR4_MAX_OUTPUT_HEIGHT)
        return false;

    if (maxOutputWidth > 3840u || maxOutputHeight > 2160u) {
        tierMaxW = 7680u;
        tierMaxH = 4320u;
    } else if (maxOutputWidth > 1920u || maxOutputHeight > 1080u) {
        tierMaxW = 3840u;
        tierMaxH = 2160u;
    } else {
        tierMaxW = 1920u;
        tierMaxH = 1080u;
    }

    memset(&schedule, 0, sizeof(schedule));
    schedule.alignedWidth = (outputWidth + 7u) & ~7u;
    schedule.alignedHeight = (outputHeight + 7u) & ~7u;

    if (variant == USVK_FSR4_VARIANT_412_LITE) {
        static const uint32_t denoms[USVK_FSR4_LITE_TENSORS] = {
            2u, 1u, 2u, 4u, 4u, 2u, 1u, 1u, 1u
        };
        static const uint32_t pads[USVK_FSR4_LITE_TENSORS] = {
            1u, 0u, 1u, 1u, 1u, 1u, 0u, 0u, 0u
        };
        schedule.tensorCount = USVK_FSR4_LITE_TENSORS;
        schedule.modelPassCount = USVK_FSR4_LITE_MODEL_PASS_COUNT;
        for (uint32_t i = 0; i < USVK_FSR4_LITE_TENSORS; ++i) {
            schedule.tensorSizes[i][0] = schedule.alignedWidth / denoms[i];
            schedule.tensorSizes[i][1] = schedule.alignedHeight / denoms[i];
        }
        schedule.pre = dispatch_size(
            div_round_up(schedule.tensorSizes[0][0], 8u),
            div_round_up(schedule.tensorSizes[0][1], 8u));
        schedule.model[0] = post_pad_dispatch(
            schedule.tensorSizes[0][0], schedule.tensorSizes[0][1],
            tierMaxW / denoms[0], tierMaxH / denoms[0], pads[0]);
        schedule.model[1] = dispatch_size(
            div_round_up(schedule.tensorSizes[2][0], 32u),
            div_round_up(schedule.tensorSizes[2][1], 4u));
        schedule.model[2] = post_pad_dispatch(
            schedule.tensorSizes[2][0], schedule.tensorSizes[2][1],
            tierMaxW / denoms[2], tierMaxH / denoms[2], pads[2]);
        schedule.model[3] = post_pad_dispatch(
            schedule.tensorSizes[3][0], schedule.tensorSizes[3][1],
            tierMaxW / denoms[3], tierMaxH / denoms[3], pads[3]);
        schedule.model[4] = dispatch_size(
            div_round_up(schedule.tensorSizes[4][0], 64u),
            schedule.tensorSizes[4][1]);
        schedule.model[5] = post_pad_dispatch(
            schedule.tensorSizes[4][0], schedule.tensorSizes[4][1],
            tierMaxW / denoms[4], tierMaxH / denoms[4], pads[4]);
        schedule.model[6] = dispatch_size(
            div_round_up(schedule.tensorSizes[5][0], 128u),
            div_round_up(schedule.tensorSizes[5][1], 2u));
        schedule.model[7] = post_pad_dispatch(
            schedule.tensorSizes[5][0], schedule.tensorSizes[5][1],
            tierMaxW / denoms[5], tierMaxH / denoms[5], pads[5]);
        schedule.post = dispatch_size(
            div_round_up(schedule.tensorSizes[6][0], 32u),
            div_round_up(schedule.tensorSizes[6][1], 32u));
        schedule.rcas = dispatch_size(
            div_round_up(schedule.alignedWidth, 16u),
            div_round_up(schedule.alignedHeight, 16u));
        *outSchedule = schedule;
        return true;
    }

    if (variant == USVK_FSR4_VARIANT_412_NAVI2 ||
        variant == USVK_FSR4_VARIANT_412_RDNA3 ||
        variant == USVK_FSR4_VARIANT_412_FP8) {
        static const uint32_t denoms[USVK_FSR4_MAX_TENSORS] = {
            2u, 1u, 2u, 2u, 4u, 4u, 4u, 8u, 8u, 8u, 4u, 4u, 2u, 2u, 1u, 1u, 1u
        };
        static const uint32_t pads[USVK_FSR4_MAX_TENSORS] = {
            1u, 0u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 0u, 0u, 0u
        };
        const bool isFp8 = (variant == USVK_FSR4_VARIANT_412_FP8);
        schedule.tensorCount = USVK_FSR4_MAX_TENSORS;
        schedule.modelPassCount = USVK_FSR4_MODEL_PASS_COUNT;
        for (uint32_t i = 0; i < USVK_FSR4_MAX_TENSORS; ++i) {
            schedule.tensorSizes[i][0] = schedule.alignedWidth / denoms[i];
            schedule.tensorSizes[i][1] = schedule.alignedHeight / denoms[i];
        }
        if (isFp8) {
            const uint32_t dwCap = 33u;
            int32_t diffH = (int32_t)(tierMaxH / denoms[0] + pads[0]) - (int32_t)schedule.tensorSizes[0][1];
            int32_t diffW = (int32_t)(tierMaxW / denoms[0] + pads[0]) - (int32_t)schedule.tensorSizes[0][0];
            uint32_t dh = (uint32_t)((diffH > 1 ? 1 : diffH) + (int32_t)pads[0]);
            uint32_t dw = (uint32_t)((diffW > (int32_t)dwCap ? (int32_t)dwCap : diffW) + (int32_t)pads[0]);
            uint32_t border = (schedule.tensorSizes[0][0] + dw) * (schedule.tensorSizes[0][1] + dh) -
                              schedule.tensorSizes[0][0] * schedule.tensorSizes[0][1];
            schedule.pre = dispatch_size(
                div_round_up(schedule.tensorSizes[0][0], 32u),
                schedule.tensorSizes[0][1]);
            schedule.model[0] = dispatch_size(div_round_up(border, 32u), 1u);
        } else {
            schedule.pre = dispatch_size(
                div_round_up(schedule.tensorSizes[0][0], 8u),
                div_round_up(schedule.tensorSizes[0][1], 8u));
            schedule.model[0] = post_pad_dispatch(
                schedule.tensorSizes[0][0], schedule.tensorSizes[0][1],
                tierMaxW / denoms[0], tierMaxH / denoms[0], pads[0]);
        }
        for (uint32_t t = 2u; t <= 13u; ++t) {
            uint32_t mIdx = (t - 2u) * 2u + 1u;
            if (isFp8) {
                if (t == 2u || t == 3u || t == 13u) {
                    schedule.model[mIdx] = dispatch_size(
                        div_round_up(schedule.tensorSizes[t][0], 16u),
                        div_round_up(schedule.tensorSizes[t][1], 8u));
                } else if (t == 4u || t == 7u) {
                    schedule.model[mIdx] = dispatch_size(
                        div_round_up(schedule.tensorSizes[t][0], 32u),
                        schedule.tensorSizes[t][1]);
                } else if (t == 5u || t == 6u || t == 11u) {
                    schedule.model[mIdx] = dispatch_size(
                        div_round_up(schedule.tensorSizes[t][0], 16u),
                        div_round_up(schedule.tensorSizes[t][1], 4u));
                } else if (t == 8u || t == 9u) {
                    schedule.model[mIdx] = dispatch_size(
                        div_round_up(schedule.tensorSizes[t][0], 16u),
                        div_round_up(schedule.tensorSizes[t][1], 2u));
                } else {
                    schedule.model[mIdx] = dispatch_size(
                        div_round_up(schedule.tensorSizes[t][0], 32u),
                        div_round_up(schedule.tensorSizes[t][1], 2u));
                }
                uint32_t pad2w = (tierMaxW == 1920u && t >= 7u && t <= 9u) ? 17u : pads[t];
                int32_t diffH = (int32_t)(tierMaxH / denoms[t] + pads[t]) - (int32_t)schedule.tensorSizes[t][1];
                int32_t diffW = (int32_t)(tierMaxW / denoms[t] + pad2w) - (int32_t)schedule.tensorSizes[t][0];
                uint32_t dh = (uint32_t)((diffH > 1 ? 1 : diffH) + (int32_t)pads[t]);
                uint32_t dw = (uint32_t)((diffW > 33 ? 33 : diffW) + (int32_t)pads[t]);
                uint32_t border = (schedule.tensorSizes[t][0] + dw) * (schedule.tensorSizes[t][1] + dh) -
                                  schedule.tensorSizes[t][0] * schedule.tensorSizes[t][1];
                schedule.model[mIdx + 1u] = dispatch_size(div_round_up(border, 32u), 1u);
            } else {
                if ((t == 10u || t == 12u) && variant == USVK_FSR4_VARIANT_412_NAVI2) {
                    schedule.model[mIdx] = dispatch_size(
                        div_round_up(schedule.tensorSizes[t][0], 16u),
                        div_round_up(schedule.tensorSizes[t][1], 8u));
                } else if (t == 10u || t == 12u) {
                    schedule.model[mIdx] = dispatch_size(
                        div_round_up(schedule.tensorSizes[t][0], 128u),
                        div_round_up(schedule.tensorSizes[t][1], 2u));
                } else {
                    schedule.model[mIdx] = dispatch_size(
                        div_round_up(schedule.tensorSizes[t][0], 64u),
                        schedule.tensorSizes[t][1]);
                }
                schedule.model[mIdx + 1u] = post_pad_dispatch(
                    schedule.tensorSizes[t][0], schedule.tensorSizes[t][1],
                    tierMaxW / denoms[t], tierMaxH / denoms[t], pads[t]);
            }
        }
        if (isFp8) {
            schedule.post = dispatch_size(
                div_round_up(schedule.tensorSizes[14][0], 64u),
                div_round_up(schedule.tensorSizes[14][1], 2u));
        } else {
            schedule.post = dispatch_size(
                div_round_up(schedule.tensorSizes[14][0], 32u),
                div_round_up(schedule.tensorSizes[14][1], 32u));
        }
        schedule.rcas = dispatch_size(
            div_round_up(schedule.alignedWidth, 16u),
            div_round_up(schedule.alignedHeight, 16u));
        *outSchedule = schedule;
        return true;
    }

    return false;
}
