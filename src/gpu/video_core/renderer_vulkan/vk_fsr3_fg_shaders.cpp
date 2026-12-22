// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <iterator>

#include "video_core/host_shaders/ffx_fi_debug_view_comp.h"
#include "video_core/host_shaders/ffx_fi_disocclusion_mask_comp.h"
#include "video_core/host_shaders/ffx_fi_game_mv_field_comp.h"
#include "video_core/host_shaders/ffx_fi_game_vf_inpainting_pyramid_comp.h"
#include "video_core/host_shaders/ffx_fi_inpainting_comp.h"
#include "video_core/host_shaders/ffx_fi_inpainting_pyramid_comp.h"
#include "video_core/host_shaders/ffx_fi_interpolation_comp.h"
#include "video_core/host_shaders/ffx_fi_of_mv_field_comp.h"
#include "video_core/host_shaders/ffx_fi_reconstruct_and_dilate_comp.h"
#include "video_core/host_shaders/ffx_fi_reconstruct_prev_depth_comp.h"
#include "video_core/host_shaders/ffx_fi_setup_comp.h"
#include "video_core/host_shaders/ffx_of_compute_luminance_pyramid_comp.h"
#include "video_core/host_shaders/ffx_of_compute_optical_flow_v5_comp.h"
#include "video_core/host_shaders/ffx_of_compute_scd_divergence_comp.h"
#include "video_core/host_shaders/ffx_of_filter_optical_flow_v5_comp.h"
#include "video_core/host_shaders/ffx_of_generate_scd_histogram_comp.h"
#include "video_core/host_shaders/ffx_of_prepare_luma_hdr_comp.h"
#include "video_core/host_shaders/ffx_of_prepare_luma_sdr_comp.h"
#include "video_core/host_shaders/ffx_of_scale_optical_flow_v5_comp.h"
#include "video_core/renderer_vulkan/vk_fsr3_shaders.h"

namespace Vulkan::Fsr3 {
namespace {

template <size_t N>
constexpr std::span<const u32> AsSpvSpan(const u32 (&arr)[N]) {
    return {arr, N};
}

// Matches OPTICALFLOW_HDR_COLOR_INPUT from ffx_opticalflow_private.h.
constexpr u32 kOfPermHdrColorInput = (1u << 2);

// ============================================================================
// Optical Flow binding tables (derived from vk/shaders/opticalflow/*.glsl
// and ffx_opticalflow.cpp)
// ============================================================================

constexpr PassBindingSlot kOfPrepareLumaSrvs[] = {
    {0, L"r_input_color"},
};
constexpr PassBindingSlot kOfPrepareLumaUavs[] = {
    {1, L"rw_optical_flow_input"},
};
constexpr PassBindingSlot kOfPrepareLumaCbs[] = {
    {2, L"cbOF"},
};

constexpr PassBindingSlot kOfLuminancePyramidUavs[] = {
    {0, L"rw_optical_flow_input"},
    {1, L"rw_optical_flow_input_level_1"},
    {2, L"rw_optical_flow_input_level_2"},
    {3, L"rw_optical_flow_input_level_3"},
    {4, L"rw_optical_flow_input_level_4"},
    {5, L"rw_optical_flow_input_level_5"},
    {6, L"rw_optical_flow_input_level_6"},
};
constexpr PassBindingSlot kOfLuminancePyramidCbs[] = {
    {7, L"cbOF"},
    {8, L"cbOF_SPD"},
};

constexpr PassBindingSlot kOfScdHistogramSrvs[] = {
    {0, L"r_optical_flow_input"},
};
constexpr PassBindingSlot kOfScdHistogramUavs[] = {
    {1, L"rw_optical_flow_scd_histogram"},
};
constexpr PassBindingSlot kOfScdHistogramCbs[] = {
    {2, L"cbOF"},
};

constexpr PassBindingSlot kOfScdDivergenceUavs[] = {
    {0, L"rw_optical_flow_scd_histogram"},
    {1, L"rw_optical_flow_scd_previous_histogram"},
    {2, L"rw_optical_flow_scd_temp"},
    {3, L"rw_optical_flow_scd_output"},
};
constexpr PassBindingSlot kOfScdDivergenceCbs[] = {
    {4, L"cbOF"},
};

constexpr PassBindingSlot kOfComputeFlowSrvs[] = {
    {0, L"r_optical_flow_input"},
    {1, L"r_optical_flow_previous_input"},
};
constexpr PassBindingSlot kOfComputeFlowUavs[] = {
    {2, L"rw_optical_flow"},
    {3, L"rw_optical_flow_scd_output"},
};
constexpr PassBindingSlot kOfComputeFlowCbs[] = {
    {4, L"cbOF"},
};

constexpr PassBindingSlot kOfFilterFlowSrvs[] = {
    {0, L"r_optical_flow_previous"},
};
constexpr PassBindingSlot kOfFilterFlowUavs[] = {
    {1, L"rw_optical_flow"},
};
constexpr PassBindingSlot kOfFilterFlowCbs[] = {
    {2, L"cbOF"},
};

constexpr PassBindingSlot kOfScaleFlowSrvs[] = {
    {0, L"r_optical_flow_input"},
    {1, L"r_optical_flow_previous_input"},
    {2, L"r_optical_flow"},
};
constexpr PassBindingSlot kOfScaleFlowUavs[] = {
    {3, L"rw_optical_flow_next_level"},
    {4, L"rw_optical_flow_scd_output"},
};
constexpr PassBindingSlot kOfScaleFlowCbs[] = {
    {5, L"cbOF"},
};

// ============================================================================
// Frame Interpolation binding tables (derived from vk/shaders/frameinterpolation/*.glsl
// and ffx_frameinterpolation.cpp)
// ============================================================================

constexpr PassBindingSlot kFiReconstructAndDilateSrvs[] = {
    {0, L"r_input_motion_vectors"},
    {1, L"r_input_depth"},
};
constexpr PassBindingSlot kFiReconstructAndDilateUavs[] = {
    {2, L"rw_reconstructed_depth_previous_frame"},
    {3, L"rw_dilated_motion_vectors"},
    {4, L"rw_dilated_depth"},
};
constexpr PassBindingSlot kFiReconstructAndDilateCbs[] = {
    {5, L"cbFI"},
};

constexpr PassBindingSlot kFiSetupSrvs[] = {
    {0, L"r_optical_flow_scd"},
};
constexpr PassBindingSlot kFiSetupUavs[] = {
    {1, L"rw_game_motion_vector_field_x"},
    {2, L"rw_game_motion_vector_field_y"},
    {3, L"rw_optical_flow_motion_vector_field_x"},
    {4, L"rw_optical_flow_motion_vector_field_y"},
    {5, L"rw_disocclusion_mask"},
};
constexpr PassBindingSlot kFiSetupUavBuffers[] = {
    {6, L"rw_counters"},
};
constexpr PassBindingSlot kFiSetupCbs[] = {
    {7, L"cbFI"},
};

constexpr PassBindingSlot kFiReconstructPrevDepthSrvs[] = {
    {0, L"r_dilated_motion_vectors"},
    {1, L"r_dilated_depth"},
    {2, L"r_current_interpolation_source"},
    {3, L"r_input_distortion_field"},
};
constexpr PassBindingSlot kFiReconstructPrevDepthUavs[] = {
    {4, L"rw_reconstructed_depth_interpolated_frame"},
};
constexpr PassBindingSlot kFiReconstructPrevDepthCbs[] = {
    {5, L"cbFI"},
};

constexpr PassBindingSlot kFiGameMvFieldSrvs[] = {
    {0, L"r_dilated_motion_vectors"},
    {1, L"r_dilated_depth"},
    {2, L"r_previous_interpolation_source"},
    {3, L"r_current_interpolation_source"},
    {4, L"r_input_distortion_field"},
};
constexpr PassBindingSlot kFiGameMvFieldUavs[] = {
    {5, L"rw_game_motion_vector_field_x"},
    {6, L"rw_game_motion_vector_field_y"},
};
constexpr PassBindingSlot kFiGameMvFieldCbs[] = {
    {7, L"cbFI"},
};

constexpr PassBindingSlot kFiOfMvFieldSrvs[] = {
    {0, L"r_optical_flow"},
    {1, L"r_optical_flow_confidence"},
    {2, L"r_dilated_depth"},
    {3, L"r_previous_interpolation_source"},
    {4, L"r_current_interpolation_source"},
};
constexpr PassBindingSlot kFiOfMvFieldUavs[] = {
    {6, L"rw_optical_flow_motion_vector_field_x"},
    {7, L"rw_optical_flow_motion_vector_field_y"},
};
constexpr PassBindingSlot kFiOfMvFieldCbs[] = {
    {8, L"cbFI"},
};

constexpr PassBindingSlot kFiDisocclusionMaskSrvs[] = {
    {0, L"r_game_motion_vector_field_x"},
    {1, L"r_game_motion_vector_field_y"},
    {2, L"r_reconstructed_depth_previous_frame"},
    {3, L"r_dilated_depth"},
    {4, L"r_reconstructed_depth_interpolated_frame"},
    {5, L"r_inpainting_pyramid"},
    {6, L"r_input_distortion_field"},
};
constexpr PassBindingSlot kFiDisocclusionMaskUavs[] = {
    {7, L"rw_disocclusion_mask"},
};
constexpr PassBindingSlot kFiDisocclusionMaskCbs[] = {
    {8, L"cbFI"},
};

constexpr PassBindingSlot kFiInterpolationSrvs[] = {
    {0, L"r_game_motion_vector_field_x"},
    {1, L"r_game_motion_vector_field_y"},
    {2, L"r_optical_flow_motion_vector_field_x"},
    {3, L"r_optical_flow_motion_vector_field_y"},
    {4, L"r_previous_interpolation_source"},
    {5, L"r_current_interpolation_source"},
    {6, L"r_disocclusion_mask"},
    {7, L"r_inpainting_pyramid"},
};
constexpr PassBindingSlot kFiInterpolationSrvBuffers[] = {
    {8, L"r_counters"},
};
constexpr PassBindingSlot kFiInterpolationUavs[] = {
    {9, L"rw_output"},
};
constexpr PassBindingSlot kFiInterpolationCbs[] = {
    {10, L"cbFI"},
};

constexpr PassBindingSlot kFiInpaintingPyramidSrvs[] = {
    {0, L"r_output"},
};
constexpr PassBindingSlot kFiInpaintingPyramidUavBuffers[] = {
    {1, L"rw_counters"},
};
constexpr PassBindingSlot kFiInpaintingPyramidUavs[] = {
    {2, L"rw_inpainting_pyramid0"},
    {3, L"rw_inpainting_pyramid1"},
    {4, L"rw_inpainting_pyramid2"},
    {5, L"rw_inpainting_pyramid3"},
    {6, L"rw_inpainting_pyramid4"},
    {7, L"rw_inpainting_pyramid5"},
    {8, L"rw_inpainting_pyramid6"},
    {9, L"rw_inpainting_pyramid7"},
    {10, L"rw_inpainting_pyramid8"},
    {11, L"rw_inpainting_pyramid9"},
    {12, L"rw_inpainting_pyramid10"},
    {13, L"rw_inpainting_pyramid11"},
    {14, L"rw_inpainting_pyramid12"},
};
constexpr PassBindingSlot kFiInpaintingPyramidCbs[] = {
    {15, L"cbFI"},
    {16, L"cbInpaintingPyramid"},
};

constexpr PassBindingSlot kFiInpaintingSrvs[] = {
    {0, L"r_optical_flow_scd"},
    {1, L"r_inpainting_pyramid"},
    {2, L"r_present_backbuffer"},
    {3, L"r_current_interpolation_source"},
};
constexpr PassBindingSlot kFiInpaintingUavs[] = {
    {7, L"rw_output"},
};
constexpr PassBindingSlot kFiInpaintingCbs[] = {
    {8, L"cbFI"},
};

constexpr PassBindingSlot kFiGameVfInpaintingPyramidSrvs[] = {
    {0, L"r_game_motion_vector_field_x"},
    {1, L"r_game_motion_vector_field_y"},
};
constexpr PassBindingSlot kFiGameVfInpaintingPyramidUavBuffers[] = {
    {2, L"rw_counters"},
};
constexpr PassBindingSlot kFiGameVfInpaintingPyramidUavs[] = {
    {3, L"rw_inpainting_pyramid0"},
    {4, L"rw_inpainting_pyramid1"},
    {5, L"rw_inpainting_pyramid2"},
    {6, L"rw_inpainting_pyramid3"},
    {7, L"rw_inpainting_pyramid4"},
    {8, L"rw_inpainting_pyramid5"},
    {9, L"rw_inpainting_pyramid6"},
    {10, L"rw_inpainting_pyramid7"},
    {11, L"rw_inpainting_pyramid8"},
    {12, L"rw_inpainting_pyramid9"},
    {13, L"rw_inpainting_pyramid10"},
    {14, L"rw_inpainting_pyramid11"},
    {15, L"rw_inpainting_pyramid12"},
};
constexpr PassBindingSlot kFiGameVfInpaintingPyramidCbs[] = {
    {16, L"cbFI"},
    {17, L"cbInpaintingPyramid"},
};

constexpr PassBindingSlot kFiDebugViewSrvs[] = {
    {0, L"r_game_motion_vector_field_x"},
    {1, L"r_game_motion_vector_field_y"},
    {2, L"r_optical_flow_motion_vector_field_x"},
    {3, L"r_optical_flow_motion_vector_field_y"},
    {4, L"r_disocclusion_mask"},
    {5, L"r_present_backbuffer"},
    {6, L"r_inpainting_pyramid"},
    {7, L"r_current_interpolation_source"},
    {8, L"r_input_distortion_field"},
};
constexpr PassBindingSlot kFiDebugViewUavs[] = {
    {9, L"rw_output"},
};
constexpr PassBindingSlot kFiDebugViewCbs[] = {
    {10, L"cbFI"},
};

} // namespace

bool GetOpticalFlowPassShaderInfo(FfxOpticalflowPass pass, u32 permutation_flags,
                                  PassShaderInfo& out_info) {
    const bool hdr = (permutation_flags & kOfPermHdrColorInput) != 0;

    switch (pass) {
    case FFX_OPTICALFLOW_PASS_PREPARE_LUMA:
        out_info = {
            .spirv = hdr ? AsSpvSpan(FFX_OF_PREPARE_LUMA_HDR_COMP)
                         : AsSpvSpan(FFX_OF_PREPARE_LUMA_SDR_COMP),
            .srv_textures = kOfPrepareLumaSrvs,
            .uav_textures = kOfPrepareLumaUavs,
            .constant_buffers = kOfPrepareLumaCbs,
            .sampler_layout = SamplerLayout::None,
        };
        return true;

    case FFX_OPTICALFLOW_PASS_GENERATE_OPTICAL_FLOW_INPUT_PYRAMID:
        out_info = {
            .spirv = AsSpvSpan(FFX_OF_COMPUTE_LUMINANCE_PYRAMID_COMP),
            .srv_textures = {},
            .uav_textures = kOfLuminancePyramidUavs,
            .constant_buffers = kOfLuminancePyramidCbs,
            .sampler_layout = SamplerLayout::None,
        };
        return true;

    case FFX_OPTICALFLOW_PASS_GENERATE_SCD_HISTOGRAM:
        out_info = {
            .spirv = AsSpvSpan(FFX_OF_GENERATE_SCD_HISTOGRAM_COMP),
            .srv_textures = kOfScdHistogramSrvs,
            .uav_textures = kOfScdHistogramUavs,
            .constant_buffers = kOfScdHistogramCbs,
            .sampler_layout = SamplerLayout::None,
        };
        return true;

    case FFX_OPTICALFLOW_PASS_COMPUTE_SCD_DIVERGENCE:
        out_info = {
            .spirv = AsSpvSpan(FFX_OF_COMPUTE_SCD_DIVERGENCE_COMP),
            .srv_textures = {},
            .uav_textures = kOfScdDivergenceUavs,
            .constant_buffers = kOfScdDivergenceCbs,
            .sampler_layout = SamplerLayout::None,
        };
        return true;

    case FFX_OPTICALFLOW_PASS_COMPUTE_OPTICAL_FLOW_ADVANCED_V5:
        out_info = {
            .spirv = AsSpvSpan(FFX_OF_COMPUTE_OPTICAL_FLOW_V5_COMP),
            .srv_textures = kOfComputeFlowSrvs,
            .uav_textures = kOfComputeFlowUavs,
            .constant_buffers = kOfComputeFlowCbs,
            .sampler_layout = SamplerLayout::None,
        };
        return true;

    case FFX_OPTICALFLOW_PASS_FILTER_OPTICAL_FLOW_V5:
        out_info = {
            .spirv = AsSpvSpan(FFX_OF_FILTER_OPTICAL_FLOW_V5_COMP),
            .srv_textures = kOfFilterFlowSrvs,
            .uav_textures = kOfFilterFlowUavs,
            .constant_buffers = kOfFilterFlowCbs,
            .sampler_layout = SamplerLayout::None,
        };
        return true;

    case FFX_OPTICALFLOW_PASS_SCALE_OPTICAL_FLOW_ADVANCED_V5:
        out_info = {
            .spirv = AsSpvSpan(FFX_OF_SCALE_OPTICAL_FLOW_V5_COMP),
            .srv_textures = kOfScaleFlowSrvs,
            .uav_textures = kOfScaleFlowUavs,
            .constant_buffers = kOfScaleFlowCbs,
            .sampler_layout = SamplerLayout::None,
        };
        return true;

    default:
        return false;
    }
}

bool GetFrameInterpolationPassShaderInfo(FfxFrameInterpolationPass pass, u32,
                                         PassShaderInfo& out_info) {
    switch (pass) {
    case FFX_FRAMEINTERPOLATION_PASS_RECONSTRUCT_AND_DILATE:
        out_info = {
            .spirv = AsSpvSpan(FFX_FI_RECONSTRUCT_AND_DILATE_COMP),
            .srv_textures = kFiReconstructAndDilateSrvs,
            .uav_textures = kFiReconstructAndDilateUavs,
            .constant_buffers = kFiReconstructAndDilateCbs,
            .sampler_layout = SamplerLayout::LinearOnlyAt1000,
        };
        return true;

    case FFX_FRAMEINTERPOLATION_PASS_SETUP:
        out_info = {
            .spirv = AsSpvSpan(FFX_FI_SETUP_COMP),
            .srv_textures = kFiSetupSrvs,
            .uav_textures = kFiSetupUavs,
            .constant_buffers = kFiSetupCbs,
            .uav_buffers = kFiSetupUavBuffers,
            .sampler_layout = SamplerLayout::LinearOnlyAt1000,
        };
        return true;

    case FFX_FRAMEINTERPOLATION_PASS_RECONSTRUCT_PREV_DEPTH:
        out_info = {
            .spirv = AsSpvSpan(FFX_FI_RECONSTRUCT_PREV_DEPTH_COMP),
            .srv_textures = kFiReconstructPrevDepthSrvs,
            .uav_textures = kFiReconstructPrevDepthUavs,
            .constant_buffers = kFiReconstructPrevDepthCbs,
            .sampler_layout = SamplerLayout::LinearOnlyAt1000,
        };
        return true;

    case FFX_FRAMEINTERPOLATION_PASS_GAME_MOTION_VECTOR_FIELD:
        out_info = {
            .spirv = AsSpvSpan(FFX_FI_GAME_MV_FIELD_COMP),
            .srv_textures = kFiGameMvFieldSrvs,
            .uav_textures = kFiGameMvFieldUavs,
            .constant_buffers = kFiGameMvFieldCbs,
            .sampler_layout = SamplerLayout::LinearOnlyAt1000,
        };
        return true;

    case FFX_FRAMEINTERPOLATION_PASS_OPTICAL_FLOW_VECTOR_FIELD:
        out_info = {
            .spirv = AsSpvSpan(FFX_FI_OF_MV_FIELD_COMP),
            .srv_textures = kFiOfMvFieldSrvs,
            .uav_textures = kFiOfMvFieldUavs,
            .constant_buffers = kFiOfMvFieldCbs,
            .sampler_layout = SamplerLayout::LinearOnlyAt1000,
        };
        return true;

    case FFX_FRAMEINTERPOLATION_PASS_DISOCCLUSION_MASK:
        out_info = {
            .spirv = AsSpvSpan(FFX_FI_DISOCCLUSION_MASK_COMP),
            .srv_textures = kFiDisocclusionMaskSrvs,
            .uav_textures = kFiDisocclusionMaskUavs,
            .constant_buffers = kFiDisocclusionMaskCbs,
            .sampler_layout = SamplerLayout::LinearOnlyAt1000,
        };
        return true;

    case FFX_FRAMEINTERPOLATION_PASS_INTERPOLATION:
        out_info = {
            .spirv = AsSpvSpan(FFX_FI_INTERPOLATION_COMP),
            .srv_textures = kFiInterpolationSrvs,
            .uav_textures = kFiInterpolationUavs,
            .constant_buffers = kFiInterpolationCbs,
            .srv_buffers = kFiInterpolationSrvBuffers,
            .sampler_layout = SamplerLayout::LinearOnlyAt1000,
        };
        return true;

    case FFX_FRAMEINTERPOLATION_PASS_INPAINTING_PYRAMID:
        out_info = {
            .spirv = AsSpvSpan(FFX_FI_INPAINTING_PYRAMID_COMP),
            .srv_textures = kFiInpaintingPyramidSrvs,
            .uav_textures = kFiInpaintingPyramidUavs,
            .constant_buffers = kFiInpaintingPyramidCbs,
            .uav_buffers = kFiInpaintingPyramidUavBuffers,
            .sampler_layout = SamplerLayout::LinearOnlyAt1000,
        };
        return true;

    case FFX_FRAMEINTERPOLATION_PASS_INPAINTING:
        out_info = {
            .spirv = AsSpvSpan(FFX_FI_INPAINTING_COMP),
            .srv_textures = kFiInpaintingSrvs,
            .uav_textures = kFiInpaintingUavs,
            .constant_buffers = kFiInpaintingCbs,
            .sampler_layout = SamplerLayout::LinearOnlyAt1000,
        };
        return true;

    case FFX_FRAMEINTERPOLATION_PASS_GAME_VECTOR_FIELD_INPAINTING_PYRAMID:
        out_info = {
            .spirv = AsSpvSpan(FFX_FI_GAME_VF_INPAINTING_PYRAMID_COMP),
            .srv_textures = kFiGameVfInpaintingPyramidSrvs,
            .uav_textures = kFiGameVfInpaintingPyramidUavs,
            .constant_buffers = kFiGameVfInpaintingPyramidCbs,
            .uav_buffers = kFiGameVfInpaintingPyramidUavBuffers,
            .sampler_layout = SamplerLayout::LinearOnlyAt1000,
        };
        return true;

    case FFX_FRAMEINTERPOLATION_PASS_DEBUG_VIEW:
        out_info = {
            .spirv = AsSpvSpan(FFX_FI_DEBUG_VIEW_COMP),
            .srv_textures = kFiDebugViewSrvs,
            .uav_textures = kFiDebugViewUavs,
            .constant_buffers = kFiDebugViewCbs,
            .sampler_layout = SamplerLayout::LinearOnlyAt1000,
        };
        return true;

    default:
        return false;
    }
}

} // namespace Vulkan::Fsr3
