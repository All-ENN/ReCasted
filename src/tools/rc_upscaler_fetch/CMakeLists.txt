cmake_minimum_required(VERSION 3.20)
project(rc_upscaler_fetch LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../..")

# Build dxil-spirv as static library in-process
if (NOT TARGET dxil-spirv-c-static AND NOT TARGET usvk_dxil_spirv)
    add_subdirectory(${ROOT_DIR}/libs/dxil-spirv ${CMAKE_CURRENT_BINARY_DIR}/dxil-spirv EXCLUDE_FROM_ALL)
endif()

add_library(rc_upscaler_fetch_lib STATIC
    rc_upscaler_fetch.cpp
    sha256.cpp
    http_fetch.cpp
    fsr4_extract.cpp
    xess_extract.cpp
    ${ROOT_DIR}/libs/miniz/miniz.c
    ${ROOT_DIR}/libs/zstd/zstddeclib.c
)

target_include_directories(rc_upscaler_fetch_lib PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${ROOT_DIR}/libs/miniz
    ${ROOT_DIR}/libs/zstd
    ${ROOT_DIR}/libs/dxil-spirv
)

# Link whichever target name dxil-spirv exposes
if (TARGET usvk_dxil_spirv)
    target_link_libraries(rc_upscaler_fetch_lib PUBLIC usvk_dxil_spirv)
elseif (TARGET dxil-spirv-c-static)
    target_link_libraries(rc_upscaler_fetch_lib PUBLIC dxil-spirv-c-static)
endif()

if (WIN32)
    target_link_libraries(rc_upscaler_fetch_lib PUBLIC winhttp)
else()
    target_link_libraries(rc_upscaler_fetch_lib PUBLIC dl)
endif()

if (CMAKE_PROJECT_NAME STREQUAL "rc_upscaler_fetch")
    add_executable(rc_upscaler_fetch main.cpp)
    target_link_libraries(rc_upscaler_fetch PRIVATE rc_upscaler_fetch_lib)
endif()
