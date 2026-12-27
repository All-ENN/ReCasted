# Optional DLSS Super Resolution plugin (no static NVIDIA SDK or MSVC dependency).
add_library(rc_upscaler_dlss SHARED
    rc_upscaler_dlss.cpp
)
target_include_directories(rc_upscaler_dlss PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
    ${CMAKE_CURRENT_SOURCE_DIR}
)
target_link_libraries(rc_upscaler_dlss PRIVATE Vulkan::Headers)
if (WIN32)
    target_link_libraries(rc_upscaler_dlss PRIVATE advapi32)
else()
    target_link_libraries(rc_upscaler_dlss PRIVATE ${CMAKE_DL_LIBS})
endif()
target_compile_features(rc_upscaler_dlss PRIVATE cxx_std_20)
set_target_properties(rc_upscaler_dlss PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
