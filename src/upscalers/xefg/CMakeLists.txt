# Optional Intel XeSS Frame Generation 1.3 (FG-only) plugin built on the minimal MIT
# subset of UniversalScalers-Vulkan (zero vendor binaries or model weights bundled).
add_library(rc_upscaler_xefg SHARED
    rc_upscaler_xefg.cpp
    usvk/src/usvk_capabilities.c
    usvk/src/usvk_types.c
    usvk/src/usvk_native.cpp
    usvk/src/usvk_xefg.cpp
)
target_include_directories(rc_upscaler_xefg PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
    ${CMAKE_CURRENT_SOURCE_DIR}/usvk/include
    ${CMAKE_CURRENT_SOURCE_DIR}/usvk/src
)
target_link_libraries(rc_upscaler_xefg PRIVATE
    Vulkan::Headers
    Vulkan::Vulkan
)
if (WIN32)
    target_link_libraries(rc_upscaler_xefg PRIVATE pthread)
else()
    target_link_libraries(rc_upscaler_xefg PRIVATE m pthread)
endif()
set_target_properties(rc_upscaler_xefg PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
if (CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(rc_upscaler_xefg PRIVATE -Wno-missing-field-initializers)
endif()
