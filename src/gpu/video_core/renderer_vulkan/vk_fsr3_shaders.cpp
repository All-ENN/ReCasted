// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <iterator>

#include "video_core/host_shaders/ffx_fsr3_accumulate_fp16_lut0_comp.h"
#include "video_core/host_shaders/ffx_fsr3_accumulate_fp16_lut1_comp.h"
#include "video_core/host_shaders/ffx_fsr3_accumulate_fp32_lut0_comp.h"
#include "video_core/host_shaders/ffx_fsr3_accumulate_fp32_lut1_comp.h"
#include "video_core/host_shaders/ffx_fsr3_autogen_reactive_fp16_comp.h"
#include "video_core/host_shaders/ffx_fsr3_autogen_reactive_fp32_comp.h"
#include "video_core/host_shaders/ffx_fsr3_debug_view_fp32_comp.h"
#include "video_core/host_shaders/ffx_fsr3_luma_instability_fp32_comp.h"
#include "video_core/host_shaders/ffx_fsr3_luma_pyramid_fp32_comp.h"
#include "video_core/host_shaders/ffx_fsr3_prepare_inputs_fp32_comp.h"
#include "video_core/host_shaders/ffx_fsr3_prepare_reactivity_fp16_comp.h"
#include "video_core/host_shaders/ffx_fsr3_prepare_reactivity_fp32_comp.h"
#include "video_core/host_shaders/ffx_fsr3_rcas_fp32_comp.h"
#include "video_core/host_shaders/ffx_fsr3_shading_change_fp16_comp.h"
#include "video_core/host_shaders/ffx_fsr3_shading_change_fp32_comp.h"
#include "video_core/host_shaders/ffx_fsr3_shading_change_pyramid_fp32_comp.h"
#include "video_core/renderer_vulkan/vk_fsr3_shaders.h"

namespace Vulkan::Fsr3 {
namespace {

// Matches FfxFsr3UpscalerShaderPermutationFlags from ffx_fsr3upscaler_private.h.
constexpr u32 kPermUseLanczosLut = (1u << 0);
constexpr u32 kPermAllowFp16 = (1u << 7);

constexpr PassBindingSlot kPrepareInputsSrvs[] = {
    {0, L"r_input_motion_vectors"},
    {1, L"r_input_depth"},
    {2, L"r_input_color_jittered"},
};
constexpr PassBindingSlot kPrepareInputsUavs[] = {
    {3, L"rw_dilated_motion_vectors"},
    {4, L"rw_dilated_depth"},
    {5, L"rw_reconstructed_previous_nearest_depth"},
    {6, L"rw_farthest_depth"},
    {7, L"rw_current_luma"},
};
constexpr PassBindingSlot kPrepareInputsCbs[] = {
    {8, L"cbFSR3Upscaler"},
};

constexpr PassBindingSlot kLumaPyramidSrvs[] = {
    {0, L"r_current_luma"},
    {1, L"r_farthest_depth"},
};
constexpr PassBindingSlot kLumaPyramidUavs[] = {
    {2, L"rw_spd_global_atomic"},
    {3, L"rw_frame_info"},
    {4, L"rw_spd_mip0"},
    {5, L"rw_spd_mip1"},
    {6, L"rw_spd_mip2"},
    {7, L"rw_spd_mip3"},
    {8, L"rw_spd_mip4"},
    {9, L"rw_spd_mip5"},
    {10, L"rw_farthest_depth_mip1"},
};
constexpr PassBindingSlot kLumaPyramidCbs[] = {
    {11, L"cbFSR3Upscaler"},
    {12, L"cbSPD"},
};

constexpr PassBindingSlot kShadingChangePyramidSrvs[] = {
    {0, L"r_current_luma"},
    {1, L"r_previous_luma"},
    {2, L"r_dilated_motion_vectors"},
    {3, L"r_input_exposure"},
};
constexpr PassBindingSlot kShadingChangePyramidUavs[] = {
    {4, L"rw_spd_global_atomic"},
    {5, L"rw_spd_mip0"},
    {6, L"rw_spd_mip1"},
    {7, L"rw_spd_mip2"},
    {8, L"rw_spd_mip3"},
    {9, L"rw_spd_mip4"},
    {10, L"rw_spd_mip5"},
};
constexpr PassBindingSlot kShadingChangePyramidCbs[] = {
    {11, L"cbFSR3Upscaler"},
    {12, L"cbSPD"},
};

constexpr PassBindingSlot kShadingChangeSrvs[] = {
    {0, L"r_spd_mips"},
};
constexpr PassBindingSlot kShadingChangeUavs[] = {
    {1, L"rw_shading_change"},
};
constexpr PassBindingSlot kShadingChangeCbs[] = {
    {2, L"cbFSR3Upscaler"},
};

constexpr PassBindingSlot kPrepareReactivitySrvs[] = {
    {0, L"r_reconstructed_previous_nearest_depth"},
    {1, L"r_dilated_motion_vectors"},
    {2, L"r_dilated_depth"},
    {3, L"r_reactive_mask"},
    {4, L"r_transparency_and_composition_mask"},
    {5, L"r_accumulation"},
    {6, L"r_shading_change"},
    {7, L"r_current_luma"},
    {8, L"r_input_exposure"},
};
constexpr PassBindingSlot kPrepareReactivityUavs[] = {
    {9, L"rw_dilated_reactive_masks"},
    {10, L"rw_new_locks"},
    {11, L"rw_accumulation"},
};
constexpr PassBindingSlot kPrepareReactivityCbs[] = {
    {12, L"cbFSR3Upscaler"},
};

constexpr PassBindingSlot kLumaInstabilitySrvs[] = {
    {0, L"r_input_exposure"},
    {1, L"r_dilated_reactive_masks"},
    {2, L"r_dilated_motion_vectors"},
    {3, L"r_frame_info"},
    {4, L"r_luma_history"},
    {5, L"r_farthest_depth_mip1"},
    {6, L"r_current_luma"},
};
constexpr PassBindingSlot kLumaInstabilityUavs[] = {
    {7, L"rw_luma_history"},
    {8, L"rw_luma_instability"},
};
constexpr PassBindingSlot kLumaInstabilityCbs[] = {
    {9, L"cbFSR3Upscaler"},
};

constexpr PassBindingSlot kAccumulateSrvs[] = {
    {0, L"r_input_exposure"},
    {1, L"r_dilated_reactive_masks"},
    {2, L"r_dilated_motion_vectors"},
    {3, L"r_internal_upscaled_color"},
    {4, L"r_lanczos_lut"},
    {5, L"r_farthest_depth_mip1"},
    {6, L"r_current_luma"},
    {7, L"r_luma_instability"},
    {8, L"r_input_color_jittered"},
};
constexpr PassBindingSlot kAccumulateUavs[] = {
    {9, L"rw_internal_upscaled_color"},
    {10, L"rw_upscaled_output"},
    {11, L"rw_new_locks"},
};
constexpr PassBindingSlot kAccumulateCbs[] = {
    {12, L"cbFSR3Upscaler"},
};

constexpr PassBindingSlot kRcasSrvs[] = {
    {0, L"r_input_exposure"},
    {1, L"r_rcas_input"},
};
constexpr PassBindingSlot kRcasUavs[] = {
    {2, L"rw_upscaled_output"},
};
constexpr PassBindingSlot kRcasCbs[] = {
    {3, L"cbFSR3Upscaler"},
    {4, L"cbRCAS"},
};

constexpr PassBindingSlot kDebugViewSrvs[] = {
    {0, L"r_dilated_reactive_masks"},
    {1, L"r_dilated_motion_vectors"},
    {2, L"r_dilated_depth"},
    {3, L"r_internal_upscaled_color"},
    {4, L"r_input_exposure"},
};
constexpr PassBindingSlot kDebugViewUavs[] = {
    {5, L"rw_upscaled_output"},
};
constexpr PassBindingSlot kDebugViewCbs[] = {
    {6, L"cbFSR3Upscaler"},
};

constexpr PassBindingSlot kAutogenReactiveSrvs[] = {
    {0, L"r_input_opaque_only"},
    {1, L"r_input_color_jittered"},
};
constexpr PassBindingSlot kAutogenReactiveUavs[] = {
    {2, L"rw_output_autoreactive"},
};
constexpr PassBindingSlot kAutogenReactiveCbs[] = {
    {4, L"cbFSR3Upscaler"},
    {5, L"cbGenerateReactive"},
};

template <size_t N>
constexpr std::span<const u32> AsSpvSpan(const u32 (&arr)[N]) noexcept {
    return {arr, N};
}

} // namespace

bool GetPassShaderInfo(FfxFsr3UpscalerPass pass, u32 permutation_flags, PassShaderInfo& out_info) {
    const bool fp16 = (permutation_flags & kPermAllowFp16) != 0;
    const bool use_lut = (permutation_flags & kPermUseLanczosLut) != 0;

    switch (pass) {
    case FFX_FSR3UPSCALER_PASS_PREPARE_INPUTS:
        out_info = {
            .spirv = AsSpvSpan(FFX_FSR3_PREPARE_INPUTS_FP32_COMP),
            .srv_textures = kPrepareInputsSrvs,
            .uav_textures = kPrepareInputsUavs,
            .constant_buffers = kPrepareInputsCbs,
        };
        return true;

    case FFX_FSR3UPSCALER_PASS_LUMA_PYRAMID:
        out_info = {
            .spirv = AsSpvSpan(FFX_FSR3_LUMA_PYRAMID_FP32_COMP),
            .srv_textures = kLumaPyramidSrvs,
            .uav_textures = kLumaPyramidUavs,
            .constant_buffers = kLumaPyramidCbs,
        };
        return true;

    case FFX_FSR3UPSCALER_PASS_SHADING_CHANGE_PYRAMID:
        out_info = {
            .spirv = AsSpvSpan(FFX_FSR3_SHADING_CHANGE_PYRAMID_FP32_COMP),
            .srv_textures = kShadingChangePyramidSrvs,
            .uav_textures = kShadingChangePyramidUavs,
            .constant_buffers = kShadingChangePyramidCbs,
        };
        return true;

    case FFX_FSR3UPSCALER_PASS_SHADING_CHANGE:
        out_info = {
            .spirv = fp16 ? AsSpvSpan(FFX_FSR3_SHADING_CHANGE_FP16_COMP)
                          : AsSpvSpan(FFX_FSR3_SHADING_CHANGE_FP32_COMP),
            .srv_textures = kShadingChangeSrvs,
            .uav_textures = kShadingChangeUavs,
            .constant_buffers = kShadingChangeCbs,
        };
        return true;

    case FFX_FSR3UPSCALER_PASS_PREPARE_REACTIVITY:
        out_info = {
            .spirv = fp16 ? AsSpvSpan(FFX_FSR3_PREPARE_REACTIVITY_FP16_COMP)
                          : AsSpvSpan(FFX_FSR3_PREPARE_REACTIVITY_FP32_COMP),
            .srv_textures = kPrepareReactivitySrvs,
            .uav_textures = kPrepareReactivityUavs,
            .constant_buffers = kPrepareReactivityCbs,
        };
        return true;

    case FFX_FSR3UPSCALER_PASS_LUMA_INSTABILITY:
        out_info = {
            .spirv = AsSpvSpan(FFX_FSR3_LUMA_INSTABILITY_FP32_COMP),
            .srv_textures = kLumaInstabilitySrvs,
            .uav_textures = kLumaInstabilityUavs,
            .constant_buffers = kLumaInstabilityCbs,
        };
        return true;

    case FFX_FSR3UPSCALER_PASS_ACCUMULATE:
    case FFX_FSR3UPSCALER_PASS_ACCUMULATE_SHARPEN: {
        std::span<const u32> spv;
        if (fp16) {
            spv = use_lut ? AsSpvSpan(FFX_FSR3_ACCUMULATE_FP16_LUT1_COMP)
                          : AsSpvSpan(FFX_FSR3_ACCUMULATE_FP16_LUT0_COMP);
        } else {
            spv = use_lut ? AsSpvSpan(FFX_FSR3_ACCUMULATE_FP32_LUT1_COMP)
                          : AsSpvSpan(FFX_FSR3_ACCUMULATE_FP32_LUT0_COMP);
        }
        out_info = {
            .spirv = spv,
            .srv_textures = kAccumulateSrvs,
            .uav_textures = kAccumulateUavs,
            .constant_buffers = kAccumulateCbs,
        };
        return true;
    }

    case FFX_FSR3UPSCALER_PASS_RCAS:
        out_info = {
            .spirv = AsSpvSpan(FFX_FSR3_RCAS_FP32_COMP),
            .srv_textures = kRcasSrvs,
            .uav_textures = kRcasUavs,
            .constant_buffers = kRcasCbs,
        };
        return true;

    case FFX_FSR3UPSCALER_PASS_DEBUG_VIEW:
        out_info = {
            .spirv = AsSpvSpan(FFX_FSR3_DEBUG_VIEW_FP32_COMP),
            .srv_textures = kDebugViewSrvs,
            .uav_textures = kDebugViewUavs,
            .constant_buffers = kDebugViewCbs,
        };
        return true;

    case FFX_FSR3UPSCALER_PASS_GENERATE_REACTIVE:
        out_info = {
            .spirv = fp16 ? AsSpvSpan(FFX_FSR3_AUTOGEN_REACTIVE_FP16_COMP)
                          : AsSpvSpan(FFX_FSR3_AUTOGEN_REACTIVE_FP32_COMP),
            .srv_textures = kAutogenReactiveSrvs,
            .uav_textures = kAutogenReactiveUavs,
            .constant_buffers = kAutogenReactiveCbs,
        };
        return true;

    default:
        return false;
    }
}

} // namespace Vulkan::Fsr3
