cmake_minimum_required(VERSION 3.20)
project(recasted-launcher CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../..")

set(LAUNCHER_SOURCES
    main.cpp
    ui.cpp
    ui_theme.cpp
    ui_widgets.cpp
    ui_modals.cpp
    ui_resolution.cpp
    ui_tab_play.cpp
    ui_tab_settings.cpp
    ui_tab_patches.cpp
    ui_tab_controls.cpp
    ui_tab_trophies.cpp
    ui_tab_manual.cpp
    ui_tab_setup.cpp
    config.cpp
    file_patcher.cpp
    launcher_process.cpp
    ${ROOT_DIR}/src/common/trophy_db.cpp
    ${ROOT_DIR}/src/tools/rc_prepare/rc_prepare.cpp
    ${ROOT_DIR}/libs/imgui/imgui.cpp
    ${ROOT_DIR}/libs/imgui/imgui_draw.cpp
    ${ROOT_DIR}/libs/imgui/imgui_tables.cpp
    ${ROOT_DIR}/libs/imgui/imgui_widgets.cpp
    ${ROOT_DIR}/libs/imgui/backends/imgui_impl_sdl3.cpp
    ${ROOT_DIR}/libs/imgui/backends/imgui_impl_sdlrenderer3.cpp
)

add_executable(recasted-launcher ${LAUNCHER_SOURCES})

add_subdirectory(${ROOT_DIR}/src/tools/rc_upscaler_fetch ${CMAKE_CURRENT_BINARY_DIR}/rc_upscaler_fetch EXCLUDE_FROM_ALL)
target_link_libraries(recasted-launcher PRIVATE rc_upscaler_fetch_lib)

target_link_options(recasted-launcher PRIVATE
    $<$<NOT:$<CONFIG:Debug>>:-s>
)

target_include_directories(recasted-launcher PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${ROOT_DIR}/src
    ${ROOT_DIR}/libs
    ${ROOT_DIR}/libs/imgui
    ${ROOT_DIR}/libs/imgui/backends
)

if (WIN32)
    target_sources(recasted-launcher PRIVATE
        "${ROOT_DIR}/resources/icons/launcher.rc"
    )
    set_source_files_properties("${ROOT_DIR}/resources/icons/launcher.rc" PROPERTIES
        OBJECT_DEPENDS "${ROOT_DIR}/resources/icons/launcher.manifest;${ROOT_DIR}/resources/icons/recasted-launcher.ico"
    )
    set_target_properties(recasted-launcher PROPERTIES
        WIN32_EXECUTABLE TRUE
    )
    target_link_directories(recasted-launcher PRIVATE
        /usr/x86_64-w64-mingw32/sys-root/mingw/lib
    )
    target_link_libraries(recasted-launcher PRIVATE
        SDL3
        pthread
        ws2_32
        shlwapi
    )
    if (NOT DEFINED CMAKE_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(recasted-launcher PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${ROOT_DIR}/out/windows/bin"
        )
    endif()

    if (EXISTS "/usr/x86_64-w64-mingw32/sys-root/mingw/bin/SDL3.dll")
        add_custom_command(TARGET recasted-launcher POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "/usr/x86_64-w64-mingw32/sys-root/mingw/bin/SDL3.dll"
            $<TARGET_FILE_DIR:recasted-launcher>
        )
    endif()
else()
    target_link_libraries(recasted-launcher PRIVATE
        SDL3
        pthread
        dl
    )
    set_target_properties(recasted-launcher PROPERTIES
        BUILD_RPATH "\$ORIGIN;\$ORIGIN/lib"
        INSTALL_RPATH "\$ORIGIN;\$ORIGIN/lib"
        BUILD_WITH_INSTALL_RPATH TRUE
    )
    if (NOT DEFINED CMAKE_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(recasted-launcher PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${ROOT_DIR}/out/launcher"
        )
    endif()
endif()
