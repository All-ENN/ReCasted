cmake_minimum_required(VERSION 3.24)
project(rcgpu LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if (NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

add_compile_options(-O2 -march=x86-64-v3 -g1 -fno-strict-aliasing -fomit-frame-pointer)
if (WIN32)
    add_compile_options(-femulated-tls)
endif()

find_package(Vulkan REQUIRED)
find_package(fmt REQUIRED)
find_package(Boost REQUIRED)
find_package(magic_enum REQUIRED)
find_package(tsl-robin-map REQUIRED)
find_package(VulkanMemoryAllocator CONFIG REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(XXHASH REQUIRED IMPORTED_TARGET libxxhash)
pkg_check_modules(SDL3 REQUIRED IMPORTED_TARGET sdl3)
if (NOT WIN32)
    pkg_check_modules(X11 REQUIRED IMPORTED_TARGET x11)
endif()
find_package(miniz REQUIRED)
find_package(Zydis REQUIRED)
find_program(GLSLANG_COMPILER NAMES glslang glslangValidator REQUIRED)

set(SIRIT_USE_SYSTEM_SPIRV_HEADERS OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/sirit ${CMAKE_CURRENT_BINARY_DIR}/sirit EXCLUDE_FROM_ALL)

# Host shaders compilation
set(SHADER_SRC ${CMAKE_CURRENT_SOURCE_DIR}/video_core/host_shaders)
set(SHADER_INCLUDE ${CMAKE_CURRENT_BINARY_DIR}/include)
set(SHADER_DIR ${SHADER_INCLUDE}/video_core/host_shaders)
set(SHADER_HEADERS "")

function(add_host_shader FILENAME SHADER_NAME)
    set(OUT ${SHADER_DIR}/${SHADER_NAME}.h)
    string(TOUPPER ${SHADER_NAME} SYMBOL)
    set(DEFINES ${ARGN})
    list(TRANSFORM DEFINES PREPEND "-D")
    add_custom_command(OUTPUT ${OUT}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${SHADER_DIR}
        COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -o ${OUT} --vn ${SYMBOL} ${DEFINES} ${SHADER_SRC}/${FILENAME}
        COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OUT}" -P ${SHADER_SRC}/AddShaderHeaderInclude.cmake
        DEPENDS ${SHADER_SRC}/${FILENAME} VERBATIM)
    set(SHADER_HEADERS ${SHADER_HEADERS} ${OUT} PARENT_SCOPE)
endfunction()

add_host_shader(color_to_ms_depth.frag color_to_ms_depth_frag)
add_host_shader(ms_image_blit.frag ms_image_blit_frag)
add_host_shader(ms_image_blit.frag ms_image_blit_msaa_frag SRC_MSAA=1)
add_host_shader(fault_buffer_process.comp fault_buffer_process_comp)
add_host_shader(fs_tri.vert fs_tri_vert)
add_host_shader(fsr.comp fsr_easu_comp SAMPLE_EASU=1)
add_host_shader(fsr.comp fsr_rcas_comp SAMPLE_RCAS=1)
add_host_shader(fsr3_reactive_luna.comp fsr3_reactive_luna_comp)
add_host_shader(fsr3_of_double_vec.comp fsr3_of_double_vec_comp)
add_host_shader(post_process.frag post_process_frag)
foreach(BPP IN ITEMS 8 16 32 64 96 128)
    add_host_shader(tiling.comp tiling_micro_${BPP}_comp BITS_PER_PIXEL=${BPP} IS_MACRO_TILED=0)
    add_host_shader(tiling.comp tiling_macro_${BPP}_comp BITS_PER_PIXEL=${BPP} IS_MACRO_TILED=1)
endforeach()

function(add_smaa_shader SHADER_NAME)
    set(OUT ${SHADER_DIR}/${SHADER_NAME}.h)
    string(TOUPPER ${SHADER_NAME} SYMBOL)
    set(DEFINES ${ARGN})
    list(TRANSFORM DEFINES PREPEND "-D")
    add_custom_command(OUTPUT ${OUT}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${SHADER_DIR}
        COMMAND ${GLSLANG_COMPILER} -S comp --target-env vulkan1.3 -Os
            -o ${OUT} --vn ${SYMBOL} ${DEFINES} -I${SHADER_SRC} ${SHADER_SRC}/smaa.comp
        COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OUT}" -P ${SHADER_SRC}/AddShaderHeaderInclude.cmake
        DEPENDS ${SHADER_SRC}/smaa.comp ${SHADER_SRC}/smaa/SMAA.h VERBATIM)
    set(SHADER_HEADERS ${SHADER_HEADERS} ${OUT} PARENT_SCOPE)
endfunction()

add_smaa_shader(smaa_edges_comp SMAA_EDGES=1)
add_smaa_shader(smaa_weights_low_comp SMAA_WEIGHTS=1 SMAA_PRESET_LOW=1)
add_smaa_shader(smaa_weights_medium_comp SMAA_WEIGHTS=1 SMAA_PRESET_MEDIUM=1)
add_smaa_shader(smaa_weights_high_comp SMAA_WEIGHTS=1 SMAA_PRESET_HIGH=1)
add_smaa_shader(smaa_weights_ultra_comp SMAA_WEIGHTS=1 SMAA_PRESET_ULTRA=1)
add_smaa_shader(smaa_blend_comp SMAA_BLEND=1)

set(FFX_SDK_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../libs/fidelityfx-sdk/sdk)
set(FFX_GPU_INC_DIR ${FFX_SDK_DIR}/include/FidelityFX/gpu)
set(FFX_SHADER_SRC_DIR ${FFX_SDK_DIR}/src/backends/vk/shaders/fsr3upscaler)
file(GLOB_RECURSE FFX_SHADER_DEPS CONFIGURE_DEPENDS ${FFX_GPU_INC_DIR}/*.h)

function(add_fsr3_shader PASS_GLSL SHADER_NAME)
    set(OUT ${SHADER_DIR}/${SHADER_NAME}.h)
    string(TOUPPER ${SHADER_NAME} SYMBOL)
    set(DEFINES ${ARGN})
    list(TRANSFORM DEFINES PREPEND "-D")
    add_custom_command(OUTPUT ${OUT}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${SHADER_DIR}
        COMMAND ${GLSLANG_COMPILER} -S comp --target-env vulkan1.3 -Os
            -o ${OUT} --vn ${SYMBOL}
            -DFFX_GPU=1 -DFFX_GLSL=1
            -DFFX_FSR3UPSCALER_OPTION_UPSAMPLE_SAMPLERS_USE_DATA_HALF=0
            -DFFX_FSR3UPSCALER_OPTION_ACCUMULATE_SAMPLERS_USE_DATA_HALF=0
            -DFFX_FSR3UPSCALER_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF=1
            -DFFX_FSR3UPSCALER_OPTION_POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF=0
            -DFFX_FSR3UPSCALER_OPTION_UPSAMPLE_USE_LANCZOS_TYPE=2
            -DFFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT=1
            -DFFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS=1
            -DFFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS=0
            -DFFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH=1
            -DFFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING=0
            ${DEFINES}
            -I${FFX_GPU_INC_DIR}
            -I${FFX_SDK_DIR}/include
            ${FFX_SHADER_SRC_DIR}/${PASS_GLSL}
        COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OUT}" -P ${SHADER_SRC}/AddShaderHeaderInclude.cmake
        DEPENDS ${FFX_SHADER_SRC_DIR}/${PASS_GLSL} ${FFX_SHADER_DEPS} VERBATIM)
    set(SHADER_HEADERS ${SHADER_HEADERS} ${OUT} PARENT_SCOPE)
endfunction()

add_fsr3_shader(ffx_fsr3upscaler_prepare_inputs_pass.glsl ffx_fsr3_prepare_inputs_fp32_comp FFX_HALF=0)
add_fsr3_shader(ffx_fsr3upscaler_luma_pyramid_pass.glsl ffx_fsr3_luma_pyramid_fp32_comp FFX_HALF=0)
add_fsr3_shader(ffx_fsr3upscaler_shading_change_pyramid_pass.glsl ffx_fsr3_shading_change_pyramid_fp32_comp FFX_HALF=0)
add_fsr3_shader(ffx_fsr3upscaler_luma_instability_pass.glsl ffx_fsr3_luma_instability_fp32_comp FFX_HALF=0)
add_fsr3_shader(ffx_fsr3upscaler_debug_view_pass.glsl ffx_fsr3_debug_view_fp32_comp FFX_HALF=0)
add_fsr3_shader(ffx_fsr3upscaler_rcas_pass.glsl ffx_fsr3_rcas_fp32_comp FFX_HALF=0)

foreach(HALF IN ITEMS 0 1)
    if (HALF EQUAL 0)
        set(PFX fp32)
    else()
        set(PFX fp16)
    endif()
    add_fsr3_shader(ffx_fsr3upscaler_shading_change_pass.glsl ffx_fsr3_shading_change_${PFX}_comp FFX_HALF=${HALF})
    add_fsr3_shader(ffx_fsr3upscaler_prepare_reactivity_pass.glsl ffx_fsr3_prepare_reactivity_${PFX}_comp FFX_HALF=${HALF})
    add_fsr3_shader(ffx_fsr3upscaler_autogen_reactive_pass.glsl ffx_fsr3_autogen_reactive_${PFX}_comp FFX_HALF=${HALF})
    add_fsr3_shader(ffx_fsr3upscaler_accumulate_pass.glsl ffx_fsr3_accumulate_${PFX}_lut0_comp FFX_HALF=${HALF} FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE=0)
    add_fsr3_shader(ffx_fsr3upscaler_accumulate_pass.glsl ffx_fsr3_accumulate_${PFX}_lut1_comp FFX_HALF=${HALF} FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE=1)
endforeach()

set(FFX_OF_SHADER_SRC_DIR ${FFX_SDK_DIR}/src/backends/vk/shaders/opticalflow)
function(add_of_shader PASS_GLSL SHADER_NAME)
    set(OUT ${SHADER_DIR}/${SHADER_NAME}.h)
    string(TOUPPER ${SHADER_NAME} SYMBOL)
    set(DEFINES ${ARGN})
    list(TRANSFORM DEFINES PREPEND "-D")
    add_custom_command(OUTPUT ${OUT}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${SHADER_DIR}
        COMMAND ${GLSLANG_COMPILER} -S comp --target-env vulkan1.3 -Os
            -o ${OUT} --vn ${SYMBOL}
            -DFFX_GPU=1 -DFFX_GLSL=1 -DFFX_HALF=0
            ${DEFINES}
            -I${FFX_GPU_INC_DIR}
            -I${FFX_SDK_DIR}/include
            ${FFX_OF_SHADER_SRC_DIR}/${PASS_GLSL}
        COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OUT}" -P ${SHADER_SRC}/AddShaderHeaderInclude.cmake
        DEPENDS ${FFX_OF_SHADER_SRC_DIR}/${PASS_GLSL} ${FFX_SHADER_DEPS} VERBATIM)
    set(SHADER_HEADERS ${SHADER_HEADERS} ${OUT} PARENT_SCOPE)
endfunction()

add_of_shader(ffx_opticalflow_prepare_luma_pass.glsl ffx_of_prepare_luma_sdr_comp FFX_OPTICALFLOW_OPTION_HDR_COLOR_INPUT=0)
add_of_shader(ffx_opticalflow_prepare_luma_pass.glsl ffx_of_prepare_luma_hdr_comp FFX_OPTICALFLOW_OPTION_HDR_COLOR_INPUT=1)
add_of_shader(ffx_opticalflow_compute_luminance_pyramid_pass.glsl ffx_of_compute_luminance_pyramid_comp FFX_OPTICALFLOW_OPTION_HDR_COLOR_INPUT=0)
add_of_shader(ffx_opticalflow_generate_scd_histogram_pass.glsl ffx_of_generate_scd_histogram_comp FFX_OPTICALFLOW_OPTION_HDR_COLOR_INPUT=0)
add_of_shader(ffx_opticalflow_compute_scd_divergence_pass.glsl ffx_of_compute_scd_divergence_comp FFX_OPTICALFLOW_OPTION_HDR_COLOR_INPUT=0)
add_of_shader(ffx_opticalflow_compute_optical_flow_advanced_pass_v5.glsl ffx_of_compute_optical_flow_v5_comp FFX_OPTICALFLOW_OPTION_HDR_COLOR_INPUT=0)
add_of_shader(ffx_opticalflow_filter_optical_flow_pass_v5.glsl ffx_of_filter_optical_flow_v5_comp FFX_OPTICALFLOW_OPTION_HDR_COLOR_INPUT=0)
add_of_shader(ffx_opticalflow_scale_optical_flow_advanced_pass_v5.glsl ffx_of_scale_optical_flow_v5_comp FFX_OPTICALFLOW_OPTION_HDR_COLOR_INPUT=0)

set(FFX_FI_SHADER_SRC_DIR ${FFX_SDK_DIR}/src/backends/vk/shaders/frameinterpolation)
function(add_fi_shader PASS_GLSL SHADER_NAME)
    set(OUT ${SHADER_DIR}/${SHADER_NAME}.h)
    string(TOUPPER ${SHADER_NAME} SYMBOL)
    set(DEFINES ${ARGN})
    list(TRANSFORM DEFINES PREPEND "-D")
    add_custom_command(OUTPUT ${OUT}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${SHADER_DIR}
        COMMAND ${GLSLANG_COMPILER} -S comp --target-env vulkan1.3 -Os
            -o ${OUT} --vn ${SYMBOL}
            -DFFX_GPU=1 -DFFX_GLSL=1 -DFFX_HALF=0
            -DFFX_FRAMEINTERPOLATION_OPTION_UPSAMPLE_SAMPLERS_USE_DATA_HALF=0
            -DFFX_FRAMEINTERPOLATION_OPTION_ACCUMULATE_SAMPLERS_USE_DATA_HALF=0
            -DFFX_FRAMEINTERPOLATION_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF=1
            -DFFX_FRAMEINTERPOLATION_OPTION_POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF=0
            -DFFX_FRAMEINTERPOLATION_OPTION_UPSAMPLE_USE_LANCZOS_TYPE=2
            -DFFX_FRAMEINTERPOLATION_OPTION_LOW_RES_MOTION_VECTORS=1
            -DFFX_FRAMEINTERPOLATION_OPTION_JITTER_MOTION_VECTORS=0
            -DFFX_FRAMEINTERPOLATION_OPTION_JITTERED_MOTION_VECTORS=0
            -DFFX_FRAMEINTERPOLATION_OPTION_INVERTED_DEPTH=1
            ${DEFINES}
            -I${FFX_GPU_INC_DIR}
            -I${FFX_SDK_DIR}/include
            ${FFX_FI_SHADER_SRC_DIR}/${PASS_GLSL}
        COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OUT}" -P ${SHADER_SRC}/AddShaderHeaderInclude.cmake
        DEPENDS ${FFX_FI_SHADER_SRC_DIR}/${PASS_GLSL} ${FFX_SHADER_DEPS} VERBATIM)
    set(SHADER_HEADERS ${SHADER_HEADERS} ${OUT} PARENT_SCOPE)
endfunction()

add_fi_shader(ffx_frameinterpolation_reconstruct_and_dilate_pass.glsl ffx_fi_reconstruct_and_dilate_comp)
add_fi_shader(ffx_frameinterpolation_setup_pass.glsl ffx_fi_setup_comp)
add_fi_shader(ffx_frameinterpolation_reconstruct_previous_depth_pass.glsl ffx_fi_reconstruct_prev_depth_comp)
add_fi_shader(ffx_frameinterpolation_game_motion_vector_field_pass.glsl ffx_fi_game_mv_field_comp)
add_fi_shader(ffx_frameinterpolation_optical_flow_vector_field_pass.glsl ffx_fi_of_mv_field_comp)
add_fi_shader(ffx_frameinterpolation_disocclusion_mask_pass.glsl ffx_fi_disocclusion_mask_comp)
add_fi_shader(ffx_frameinterpolation_pass.glsl ffx_fi_interpolation_comp)
add_fi_shader(ffx_frameinterpolation_compute_inpainting_pyramid_pass.glsl ffx_fi_inpainting_pyramid_comp)
add_fi_shader(ffx_frameinterpolation_inpainting_pass.glsl ffx_fi_inpainting_comp)
add_fi_shader(ffx_frameinterpolation_compute_game_vector_field_inpainting_pyramid_pass.glsl ffx_fi_game_vf_inpainting_pyramid_comp)
add_fi_shader(ffx_frameinterpolation_debug_view_pass.glsl ffx_fi_debug_view_comp)

add_custom_target(host_shaders DEPENDS ${SHADER_HEADERS})

file(GLOB_RECURSE VIDEO_CORE CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/video_core/*.cpp)
file(GLOB_RECURSE RECOMPILER CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shader_recompiler/*.cpp)
list(FILTER VIDEO_CORE EXCLUDE REGEX "vk_presenter\\.cpp$")

set(COMMON
    common/decoder.cpp
    common/error.cpp
    common/io_file.cpp
    common/native_clock.cpp
    common/number_utils.cpp
    common/path_util.cpp
    common/rdtsc.cpp
    common/spin_lock.cpp
    common/recursive_lock.cpp
    common/string_util.cpp
    common/thread.cpp
    common/signal_context.cpp
    common/slot_vector.cpp
    common/stb.cpp
)

set(AVPLAYER "")
set(VIDEODEC_SOURCES "")

set(SHIM_SOURCES
    rcgpu.cpp
    shim/window.cpp
    shim/common/logging/log.cpp
    shim/video_core/renderer_vulkan/vk_presenter.cpp
    shim/assert.cpp
    shim/kernel_stubs.cpp
    shim/equeue.cpp
    imgui/renderer/imgui_core.cpp
    imgui/renderer/imgui_impl_vulkan.cpp
    imgui/renderer/imgui_impl_sdl3.cpp
    imgui/renderer/texture_manager.cpp
    imgui/trophy_ui.cpp
    imgui/trophy_resources.cpp
    imgui/perf_overlay.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../common/trophy_db.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libs/imgui/imgui.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libs/imgui/imgui_draw.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libs/imgui/imgui_tables.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libs/imgui/imgui_widgets.cpp
)

if (WIN32)
    set(RCGPU_KIND STATIC)
else()
    set(RCGPU_KIND SHARED)
endif()

set(FFX_SOURCES
    ${FFX_SDK_DIR}/src/components/fsr3upscaler/ffx_fsr3upscaler.cpp
    ${FFX_SDK_DIR}/src/components/opticalflow/ffx_opticalflow.cpp
    ${FFX_SDK_DIR}/src/components/frameinterpolation/ffx_frameinterpolation.cpp
    ${FFX_SDK_DIR}/src/shared/ffx_assert.cpp
    ${FFX_SDK_DIR}/src/shared/ffx_message.cpp
    ${FFX_SDK_DIR}/src/shared/ffx_object_management.cpp
)
set_source_files_properties(${FFX_SOURCES} PROPERTIES
    COMPILE_OPTIONS "-include;cstring;-Wno-missing-field-initializers;-Wno-unknown-pragmas;-Wno-unused-variable;-Wno-sign-compare;-Wno-unused-function;-Wno-unused-but-set-variable;-Wno-missing-braces"
)

add_library(rcgpu ${RCGPU_KIND}
    ${VIDEO_CORE}
    ${RECOMPILER}
    ${COMMON}
    ${SHIM_SOURCES}
    ${AVPLAYER}
    ${VIDEODEC_SOURCES}
    ${FFX_SOURCES}
    core/libraries/gnmdriver/gnmdriver.cpp
    core/libraries/videoout/driver.cpp
    core/libraries/videoout/video_out.cpp
)

add_dependencies(rcgpu host_shaders)

target_include_directories(rcgpu PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/shim
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/imgui
    ${CMAKE_CURRENT_SOURCE_DIR}/imgui/renderer
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libs/imgui
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libs/stb
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libs
    ${FFX_SDK_DIR}/include
    ${FFX_SDK_DIR}/src/shared
    ${FFX_SDK_DIR}/src/components/fsr3upscaler
    ${FFX_SDK_DIR}/src/components/opticalflow
    ${FFX_SDK_DIR}/src/components/frameinterpolation
    ${CMAKE_CURRENT_SOURCE_DIR}/..
    ${SHADER_INCLUDE}
    ${CMAKE_CURRENT_SOURCE_DIR}/externals/gcn/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/half/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../upscalers/include
)

target_compile_definitions(rcgpu PRIVATE BOOST_ASIO_STANDALONE NDEBUG IMGUI_USER_CONFIG="imgui/imgui_config.h")
if (NOT WIN32)
    target_compile_options(rcgpu PRIVATE -Wno-deprecated-declarations -Wno-missing-field-initializers -ftls-model=initial-exec)
    target_link_options(rcgpu PRIVATE -Wl,--allow-shlib-undefined)
    set_target_properties(rcgpu PROPERTIES
        BUILD_RPATH "\$ORIGIN;\$ORIGIN/lib"
        INSTALL_RPATH "\$ORIGIN;\$ORIGIN/lib"
        BUILD_WITH_INSTALL_RPATH TRUE
    )
else()
    target_compile_options(rcgpu PRIVATE -Wno-deprecated-declarations -Wno-missing-field-initializers)
endif()

target_link_libraries(rcgpu PUBLIC
    Vulkan::Headers
    fmt::fmt-header-only
    Boost::headers
    magic_enum::magic_enum
    tsl::robin_map
    GPUOpen::VulkanMemoryAllocator
    PkgConfig::XXHASH
    PkgConfig::SDL3
    miniz::miniz
    Zydis::Zydis
    sirit
)

if (WIN32)
    target_compile_definitions(rcgpu PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN BOOST_ASIO_NO_EXCEPTIONS XBYAK_NO_EXCEPTION)
    target_compile_options(rcgpu PRIVATE -fno-exceptions)
    target_link_libraries(rcgpu PUBLIC Vulkan::Vulkan ws2_32 bcrypt ntdll synchronization winmm)
else()
    target_link_libraries(rcgpu PUBLIC PkgConfig::X11 ${CMAKE_DL_LIBS})
endif()

add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../upscalers/test ${CMAKE_CURRENT_BINARY_DIR}/upscaler_test)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../upscalers/dlss ${CMAKE_CURRENT_BINARY_DIR}/upscaler_dlss)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../upscalers/fsr4 ${CMAKE_CURRENT_BINARY_DIR}/upscaler_fsr4)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../upscalers/xefg ${CMAKE_CURRENT_BINARY_DIR}/upscaler_xefg)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../upscalers/xess ${CMAKE_CURRENT_BINARY_DIR}/upscaler_xess)
