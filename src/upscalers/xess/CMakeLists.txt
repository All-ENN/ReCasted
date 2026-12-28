# Optional Intel XeSS 2.0.2 (DP4a U-Net) Super Resolution plugin built on the minimal MIT
# subset of UniversalScalers-Vulkan (zero vendor binaries or model weights bundled).
add_library(rc_upscaler_xess SHARED
    rc_upscaler_xess.cpp
    usvk/src/usvk_capabilities.c
    usvk/src/usvk_types.c
    usvk/src/usvk_xess_recovered.cpp
)
target_include_directories(rc_upscaler_xess PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
    ${CMAKE_CURRENT_SOURCE_DIR}/usvk/include
    ${CMAKE_CURRENT_SOURCE_DIR}/usvk/src
)
target_link_libraries(rc_upscaler_xess PRIVATE
    Vulkan::Headers
    Vulkan::Vulkan
)
if (NOT WIN32)
    target_link_libraries(rc_upscaler_xess PRIVATE m)
endif()
set_target_properties(rc_upscaler_xess PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
if (CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(rc_upscaler_xess PRIVATE -Wno-missing-field-initializers)
endif()
