# Optional AMD FSR 4.1.2 INT8 (DP4a) upscaler plugin built on the minimal MIT C11
# subset of UniversalScalers-Vulkan (zero vendor binaries or model weights bundled).
add_library(rc_upscaler_fsr4 SHARED
    rc_upscaler_fsr4.cpp
    usvk/src/usvk_capabilities.c
    usvk/src/usvk_fsr4.c
    usvk/src/usvk_fsr4_assets.c
    usvk/src/usvk_fsr4_provider.c
    usvk/src/usvk_fsr4_schedule.c
    usvk/src/usvk_types.c
)
target_include_directories(rc_upscaler_fsr4 PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
    ${CMAKE_CURRENT_SOURCE_DIR}/usvk/include
    ${CMAKE_CURRENT_SOURCE_DIR}/usvk/src
)
target_link_libraries(rc_upscaler_fsr4 PRIVATE
    Vulkan::Headers
    Vulkan::Vulkan
)
if (NOT WIN32)
    target_link_libraries(rc_upscaler_fsr4 PRIVATE m)
endif()
set_target_properties(rc_upscaler_fsr4 PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
if (CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(rc_upscaler_fsr4 PRIVATE -Wno-missing-field-initializers)
endif()
