cmake_minimum_required(VERSION 3.24)
project(rcgpu LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if (NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

add_compile_options(-fno-omit-frame-pointer)

find_package(Vulkan REQUIRED)
find_package(fmt REQUIRED)
find_package(Boost REQUIRED)
find_package(magic_enum REQUIRED)
find_package(tsl-robin-map REQUIRED)
find_package(VulkanMemoryAllocator CONFIG REQUIRED)
find_package(absl CONFIG REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(XXHASH REQUIRED IMPORTED_TARGET libxxhash)
pkg_check_modules(SDL3 REQUIRED IMPORTED_TARGET sdl3)
pkg_check_modules(X11 REQUIRED IMPORTED_TARGET x11)
find_package(miniz REQUIRED)
find_package(Zydis REQUIRED)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libavutil libswscale libswresample)
find_program(GLSLANG_COMPILER NAMES glslang glslangValidator REQUIRED)

set(GR2 "${CMAKE_CURRENT_SOURCE_DIR}/../../external/shadPS4-GR2fork-EXODUS")
set(BB "${CMAKE_CURRENT_SOURCE_DIR}/../../external/bloodborne_pc")

set(SIRIT_USE_SYSTEM_SPIRV_HEADERS OFF CACHE BOOL "" FORCE)
add_subdirectory(${BB}/gpu/third_party/sirit ${CMAKE_CURRENT_BINARY_DIR}/sirit EXCLUDE_FROM_ALL)

# Host shaders compilation
set(SHADER_SRC ${GR2}/src/video_core/host_shaders)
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
add_host_shader(post_process.frag post_process_frag)
foreach(BPP IN ITEMS 8 16 32 64 96 128)
    add_host_shader(tiling.comp tiling_micro_${BPP}_comp BITS_PER_PIXEL=${BPP} IS_MACRO_TILED=0)
    add_host_shader(tiling.comp tiling_macro_${BPP}_comp BITS_PER_PIXEL=${BPP} IS_MACRO_TILED=1)
endforeach()
add_custom_target(host_shaders DEPENDS ${SHADER_HEADERS})

file(GLOB_RECURSE VIDEO_CORE CONFIGURE_DEPENDS ${GR2}/src/video_core/*.cpp)
file(GLOB_RECURSE RECOMPILER CONFIGURE_DEPENDS ${GR2}/src/shader_recompiler/*.cpp)
list(FILTER VIDEO_CORE EXCLUDE REGEX "renderdoc\\.cpp$")
list(FILTER VIDEO_CORE EXCLUDE REGEX "vk_presenter\\.cpp$")

set(COMMON
    ${GR2}/src/common/decoder.cpp
    ${GR2}/src/common/error.cpp
    ${GR2}/src/common/io_file.cpp
    ${GR2}/src/common/native_clock.cpp
    ${GR2}/src/common/number_utils.cpp
    ${GR2}/src/common/path_util.cpp
    ${GR2}/src/common/rdtsc.cpp
    ${GR2}/src/common/spin_lock.cpp
    ${GR2}/src/common/recursive_lock.cpp
    ${GR2}/src/common/string_util.cpp
    ${GR2}/src/common/thread.cpp
    ${GR2}/src/common/signal_context.cpp
    ${GR2}/src/common/slot_vector.cpp
)

file(GLOB AVPLAYER CONFIGURE_DEPENDS ${GR2}/src/core/libraries/avplayer/*.cpp)

set(SHIM_SOURCES
    rcgpu.cpp
    shim/window.cpp
    shim/common/logging/log.cpp
    shim/video_core/renderer_vulkan/vk_presenter.cpp
    shim/assert.cpp
    shim/imgui_stub.cpp
    shim/kernel_stubs.cpp
    shim/equeue.cpp
)

add_library(rcgpu SHARED
    ${VIDEO_CORE}
    ${RECOMPILER}
    ${COMMON}
    ${SHIM_SOURCES}
    ${AVPLAYER}
    ${GR2}/src/core/libraries/gnmdriver/gnmdriver.cpp
    ${GR2}/src/core/libraries/videoout/driver.cpp
    ${GR2}/src/core/libraries/videoout/video_out.cpp
    ${GR2}/src/core/libraries/videodec/video_utils.cpp
)

add_dependencies(rcgpu host_shaders)

target_include_directories(rcgpu PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/shim
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${SHADER_INCLUDE}
    ${GR2}
    ${GR2}/src
    ${GR2}/externals/gcn/include
    ${BB}/gpu/third_party/half/include
    ${BB}/gpu/third_party/imgui
)

target_compile_definitions(rcgpu PRIVATE BOOST_ASIO_STANDALONE NDEBUG)
target_compile_options(rcgpu PRIVATE -Wno-deprecated-declarations -Wno-missing-field-initializers -ftls-model=initial-exec)
target_link_options(rcgpu PRIVATE -Wl,--allow-shlib-undefined)

target_link_libraries(rcgpu PUBLIC
    Vulkan::Headers
    fmt::fmt
    Boost::headers
    magic_enum::magic_enum
    tsl::robin_map
    GPUOpen::VulkanMemoryAllocator
    PkgConfig::XXHASH
    PkgConfig::SDL3
    PkgConfig::X11
    PkgConfig::FFMPEG
    miniz::miniz
    Zydis::Zydis
    sirit
    absl::flat_hash_map
    absl::raw_hash_set
    absl::hash
    absl::strings
)
