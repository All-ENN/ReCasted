# Reference test upscaler plugin (standalone or included from src/gpu/CMakeLists.txt)
add_library(rc_upscaler_test SHARED
    rc_upscaler_test.cpp
)
target_include_directories(rc_upscaler_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
)
target_link_libraries(rc_upscaler_test PRIVATE Vulkan::Headers)
target_compile_features(rc_upscaler_test PRIVATE cxx_std_20)
set_target_properties(rc_upscaler_test PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
