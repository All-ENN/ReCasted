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
add_host_shader(post_process.frag post_process_frag)
foreach(BPP IN ITEMS 8 16 32 64 96 128)
    add_host_shader(tiling.comp tiling_micro_${BPP}_comp BITS_PER_PIXEL=${BPP} IS_MACRO_TILED=0)
    add_host_shader(tiling.comp tiling_macro_${BPP}_comp BITS_PER_PIXEL=${BPP} IS_MACRO_TILED=1)
endforeach()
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

add_library(rcgpu ${RCGPU_KIND}
    ${VIDEO_CORE}
    ${RECOMPILER}
    ${COMMON}
    ${SHIM_SOURCES}
    ${AVPLAYER}
    ${VIDEODEC_SOURCES}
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
    ${CMAKE_CURRENT_SOURCE_DIR}/..
    ${SHADER_INCLUDE}
    ${CMAKE_CURRENT_SOURCE_DIR}/externals/gcn/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/half/include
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
    target_link_libraries(rcgpu PUBLIC PkgConfig::X11)
endif()
