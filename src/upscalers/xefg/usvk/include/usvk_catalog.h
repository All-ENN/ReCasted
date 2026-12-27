/*
 * Copyright (C) 2026 Q2RTX contributors
 * SPDX-License-Identifier: MIT
 *
 * Pure C11 scaler and neural-rendering metadata catalog (zero Vulkan dependency).
 */

#ifndef USVK_CATALOG_H
#define USVK_CATALOG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define USVK_API_VERSION_MAJOR 2u
#define USVK_API_VERSION_MINOR 0u
#define USVK_API_VERSION_PATCH 0u

typedef enum UsVkScalerId {
    USVK_SCALER_OFF = 0,
    USVK_SCALER_FSR3 = 1,
    USVK_SCALER_FSR4 = 2,
    USVK_SCALER_XESS = 3,
    USVK_SCALER_DLSS = 4,
    USVK_SCALER_DLSS5 = 5,
    USVK_SCALER_SGSR2 = 6,
    USVK_SCALER_NIS = 7,
    USVK_SCALER_AUTO = 8,
    USVK_SCALER_FSR1 = 9,
    USVK_SCALER_SGSR1 = 10,
    USVK_SCALER_ASR = 11,
    USVK_SCALER_COUNT = 12
} UsVkScalerId;

typedef enum UsVkScalerFamily {
    USVK_FAMILY_OFF = 0,
    USVK_FAMILY_TEMPORAL_SPATIAL = 1,
    USVK_FAMILY_TEMPORAL_AI = 2,
    USVK_FAMILY_SPATIAL = 3,
    USVK_FAMILY_AUTO = 4,
    USVK_FAMILY_NEURAL_RENDER = 5
} UsVkScalerFamily;

typedef enum UsVkQualityPreset {
    USVK_QUALITY_NATIVE_AA = 0,
    USVK_QUALITY_QUALITY = 1,
    USVK_QUALITY_BALANCED = 2,
    USVK_QUALITY_PERFORMANCE = 3,
    USVK_QUALITY_ULTRA_PERFORMANCE = 4,
    USVK_QUALITY_CUSTOM = 5,
    USVK_QUALITY_COUNT = 6
} UsVkQualityPreset;

typedef enum UsVkFsr4Variant {
    USVK_FSR4_VARIANT_AUTO = 0,
    USVK_FSR4_VARIANT_412_NAVI2 = 1,
    USVK_FSR4_VARIANT_412_LITE = 2,
    USVK_FSR4_VARIANT_412_RDNA3 = 3,
    USVK_FSR4_VARIANT_412_FP8 = 4,
    USVK_FSR4_VARIANT_COUNT = 5
} UsVkFsr4Variant;

typedef enum UsVkXessVariant {
    USVK_XESS_VARIANT_AUTO = 0,
    USVK_XESS_VARIANT_DP4A_UNET = 1,
    USVK_XESS_VARIANT_SPATIAL = 2,
    USVK_XESS_VARIANT_COUNT = 3
} UsVkXessVariant;

typedef enum UsVkDlssBackend {
    USVK_DLSS_BACKEND_AUTO = 0,
    USVK_DLSS_BACKEND_DLSS4_K = 1,
    USVK_DLSS_BACKEND_FSR4_EMULATED = 2,
    USVK_DLSS_BACKEND_XESS_EMULATED = 3,
    USVK_DLSS_BACKEND_FSR3_EMULATED = 4,
    USVK_DLSS_BACKEND_SWIN_DFN = 5,
    USVK_DLSS_BACKEND_DLSS45_M = 6,
    USVK_DLSS_BACKEND_DLSS45_L = 7,
    USVK_DLSS_BACKEND_COUNT = 8
} UsVkDlssBackend;

typedef enum UsVkDlssPreset {
    USVK_DLSS_PRESET_AUTO = 0,
    USVK_DLSS_PRESET_CNN_BALANCED = 1,
    USVK_DLSS_PRESET_TRANSFORMER_K = 2,
    USVK_DLSS_PRESET_TRANSFORMER_SHARP = 3,
    USVK_DLSS_PRESET_COUNT = 4
} UsVkDlssPreset;

typedef enum UsVkScalerOptionType {
    USVK_OPTION_TYPE_ENUM = 0,
    USVK_OPTION_TYPE_RANGE = 1,
    USVK_OPTION_TYPE_BOOL = 2
} UsVkScalerOptionType;

typedef enum UsVkScalerOptionId {
    USVK_OPTION_QUALITY = 0,
    USVK_OPTION_SHARPNESS = 1,
    USVK_OPTION_FSR4_VARIANT = 2,
    USVK_OPTION_XESS_VARIANT = 3,
    USVK_OPTION_DLSS_BACKEND = 4,
    USVK_OPTION_DLSS_PRESET = 5,
    USVK_OPTION_REACTIVE_MASK = 6,
    USVK_OPTION_FRAME_GEN = 7,
    USVK_OPTION_FRAME_GEN_MULTIPLIER = 8,
    USVK_OPTION_FRAME_GEN_MIN_FPS = 9,
    USVK_OPTION_DLSS5_SCALE = 10,
    USVK_OPTION_DLSS5_INTENSITY = 11,
    USVK_OPTION_DLSS5_STYLE = 12,
    USVK_OPTION_DLSS5_TEMPORAL = 13,
    USVK_OPTION_DLSS5_TIER = 14,
    USVK_OPTION_FRAME_GEN_BACKEND = 15,
    USVK_OPTION_COUNT = 16
} UsVkScalerOptionId;

/* Values of USVK_OPTION_FRAME_GEN_BACKEND: Auto, then UsVkFrameGenBackend + 1. */
typedef enum UsVkFrameGenChoice {
    USVK_FRAMEGEN_CHOICE_AUTO = 0,
    USVK_FRAMEGEN_CHOICE_FSR3 = 1,
    USVK_FRAMEGEN_CHOICE_FSR4_ML = 2,
    USVK_FRAMEGEN_CHOICE_DLSS = 3,
    USVK_FRAMEGEN_CHOICE_XESS = 4,
    USVK_FRAMEGEN_CHOICE_COUNT = 5
} UsVkFrameGenChoice;

enum {
    USVK_SCALER_FLAG_TEMPORAL = 1u << 0,
    USVK_SCALER_FLAG_JITTER = 1u << 1,
    USVK_SCALER_FLAG_MOTION_VECTORS = 1u << 2,
    USVK_SCALER_FLAG_DEPTH = 1u << 3,
    USVK_SCALER_FLAG_REACTIVE_MASK = 1u << 4,
    USVK_SCALER_FLAG_CUSTOM_SCALE = 1u << 5
};

typedef struct UsVkChoiceItem {
    const char *label;
    int value;
    const char *key;
} UsVkChoiceItem;

typedef struct UsVkOptionDescriptor {
    int id;
    const char *key;
    const char *label;
    const char *description;
    UsVkScalerOptionType type;
    float defaultValue;
    float minimum;
    float maximum;
    float step;
    const UsVkChoiceItem *choices;
    size_t choiceCount;
} UsVkOptionDescriptor;

typedef struct UsVkScalerDescriptor {
    UsVkScalerId id;
    const char *key;
    const char *label;
    const char *shortLabel;
    const char *vendor;
    const char *description;
    UsVkScalerFamily family;
    unsigned flags;
    unsigned optionMask;
} UsVkScalerDescriptor;

/* Orthogonal post-tone-mapping Neural Rendering (DLSS 5 NR) catalog */
typedef enum UsVkNrModeId {
    USVK_NR_OFF = 0,
    USVK_NR_AUTO = 1,
    USVK_NR_SMALL_FP8 = 2,
    USVK_NR_MODE_COUNT = 3
} UsVkNrModeId;

typedef enum UsVkNrTier {
    USVK_NR_TIER_AUTO = 0,
    USVK_NR_TIER_WAVE32_SW = 1,
    USVK_NR_TIER_COOPMAT_FP16 = 2,
    USVK_NR_TIER_COOPMAT_FP8 = 3,
    USVK_NR_TIER_COUNT = 4
} UsVkNrTier;

typedef enum UsVkNrStyle {
    USVK_NR_STYLE_DEFAULT = 0,
    USVK_NR_STYLE_NATURAL = 1,
    USVK_NR_STYLE_CINEMATIC = 2,
    USVK_NR_STYLE_COUNT = 3
} UsVkNrStyle;

typedef enum UsVkNrPrecision {
    USVK_NR_PRECISION_AUTO = 0,
    USVK_NR_PRECISION_FP8 = 1,
    USVK_NR_PRECISION_FP16 = 2,
    USVK_NR_PRECISION_COUNT = 3
} UsVkNrPrecision;

typedef enum UsVkNrOptionId {
    USVK_NR_OPTION_SCALE = 0,
    USVK_NR_OPTION_INTENSITY = 1,
    USVK_NR_OPTION_STYLE = 2,
    USVK_NR_OPTION_TEMPORAL = 3,
    USVK_NR_OPTION_TIER = 4,
    USVK_NR_OPTION_COUNT = 5
} UsVkNrOptionId;

typedef struct UsVkNrDescriptor {
    UsVkNrModeId id;
    const char *key;
    const char *label;
    const char *description;
    unsigned optionMask;
} UsVkNrDescriptor;

/* Upscaler catalog functions */
const UsVkScalerDescriptor *usvkScalerGetDescriptor(UsVkScalerId id);
const UsVkOptionDescriptor *usvkScalerOptionGetDescriptor(UsVkScalerOptionId id);
const char *usvkScalerGetKey(UsVkScalerId id);
UsVkScalerId usvkScalerGetIdByKey(const char *str);
bool usvkScalerHasOption(UsVkScalerId id, UsVkScalerOptionId option);
bool usvkScalerOptionVisible(UsVkScalerId id, UsVkScalerOptionId option);
bool usvkScalerOptionValueValid(UsVkScalerId id, UsVkScalerOptionId option, float value);
bool usvkScalerOptionConfigurable(UsVkScalerId id, UsVkScalerOptionId option, unsigned readyMask);
const char *usvkScalerOptionValueToKey(UsVkScalerOptionId option, int value);
int usvkScalerOptionKeyToValue(UsVkScalerOptionId option, const char *str);

/* Quality preset helpers */
float usvkQualityPresetGetUpscaleFactor(UsVkQualityPreset quality);
float usvkQualityPresetGetDefaultMipBias(UsVkQualityPreset quality);
const char *usvkQualityPresetGetKey(UsVkQualityPreset quality);
UsVkQualityPreset usvkQualityPresetFromKey(const char *str);

/* Neural rendering catalog functions */
const UsVkNrDescriptor *usvkNrGetDescriptor(UsVkNrModeId id);
const UsVkOptionDescriptor *usvkNrOptionGetDescriptor(UsVkNrOptionId id);
const char *usvkNrGetKey(UsVkNrModeId id);
UsVkNrModeId usvkNrGetModeByKey(const char *str);
bool usvkNrHasOption(UsVkNrModeId mode, UsVkNrOptionId option);
bool usvkNrOptionVisible(UsVkNrModeId mode, UsVkNrOptionId option);
bool usvkNrOptionValueValid(UsVkNrModeId mode, UsVkNrOptionId option, float value);
bool usvkNrOptionConfigurable(UsVkNrModeId mode, UsVkNrOptionId option, unsigned readyModesMask);
const char *usvkNrOptionValueToKey(UsVkNrOptionId option, int value);
int usvkNrOptionKeyToValue(UsVkNrOptionId option, const char *str);

#ifdef __cplusplus
}
#endif

#endif /* USVK_CATALOG_H */
