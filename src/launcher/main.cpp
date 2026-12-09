#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <cmath>
#include <iostream>
#include <filesystem>
#include "../../libs/imgui/imgui.h"
#include "../../libs/imgui/backends/imgui_impl_sdl3.h"
#include "../../libs/imgui/backends/imgui_impl_sdlrenderer3.h"
#include "common/app_icons.h"
#include "ui.h"
#include "ui_theme.h"

static float ComputeWindowUIScale(SDL_Window* window) {
    float display_scale = SDL_GetWindowDisplayScale(window);
    if (display_scale <= 0.0f) display_scale = 1.0f;

    float pixel_density = SDL_GetWindowPixelDensity(window);
    if (pixel_density <= 0.0f) pixel_density = 1.0f;

    // On logical-coordinate backends (e.g. Wayland), SDL_SetRenderScale and the compositor
    // already scale by pixel_density. Divide it out so window/UI scale is not applied twice,
    // while preserving full display_scale on pixel-coordinate backends (Windows/X11).
    float ui_scale = display_scale / pixel_density;
    return (ui_scale > 0.0f) ? ui_scale : 1.0f;
}

int main(int argc, char* argv[]) {
    // Determine base application directory
    std::filesystem::path app_dir = std::filesystem::current_path();
    if (argc > 0 && argv[0]) {
        std::filesystem::path exe_dir = std::filesystem::absolute(argv[0]).parent_path();
        // If launched from out/launcher or bin/, check if parent has game/ or patches/
        if (std::filesystem::exists(exe_dir / "game") || std::filesystem::exists(exe_dir / "patches")) {
            app_dir = exe_dir;
        } else if (std::filesystem::exists(exe_dir.parent_path() / "game") || std::filesystem::exists(exe_dir.parent_path() / "patches")) {
            app_dir = exe_dir.parent_path();
        } else if (std::filesystem::exists(exe_dir.parent_path().parent_path() / "game")) {
            app_dir = exe_dir.parent_path().parent_path();
        }
    }

    std::string dump_screenshot_path;
    rc::LauncherTab initial_tab = rc::LauncherTab::Play;
    int window_width = 1280;
    int window_height = 800;
    bool explicit_size = false;
    float forced_scale = 0.0f;
    float initial_scroll = 0.0f;
    bool play_now = false;
    bool close_on_exit = false;

    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--dump-screenshot" && i + 1 < argc) {
            dump_screenshot_path = argv[++i];
        } else if (std::string(argv[i]) == "--playnow") {
            play_now = true;
        } else if (std::string(argv[i]) == "--close-on-exit" || std::string(argv[i]) == "--exit-on-close") {
            close_on_exit = true;
        } else if (std::string(argv[i]) == "--scroll" && i + 1 < argc) {
            initial_scroll = std::stof(argv[++i]);
        } else if (std::string(argv[i]) == "--tab" && i + 1 < argc) {
            std::string t = argv[++i];
            if (t == "settings" || t == "1") initial_tab = rc::LauncherTab::Settings;
            else if (t == "patches" || t == "patch" || t == "2") initial_tab = rc::LauncherTab::Patches;
            else if (t == "controls" || t == "3") initial_tab = rc::LauncherTab::Controls;
            else if (t == "trophies" || t == "trophy" || t == "4") initial_tab = rc::LauncherTab::Trophies;
            else if (t == "manual" || t == "5") initial_tab = rc::LauncherTab::ManualEdit;
            else if (t == "setup" || t == "6") initial_tab = rc::LauncherTab::GameSetup;
        } else if (std::string(argv[i]) == "--scale" && i + 1 < argc) {
            forced_scale = std::stof(argv[++i]);
        } else if (std::string(argv[i]) == "--width" && i + 1 < argc) {
            window_width = std::stoi(argv[++i]);
            explicit_size = true;
        } else if (std::string(argv[i]) == "--height" && i + 1 < argc) {
            window_height = std::stoi(argv[++i]);
            explicit_size = true;
        }
    }

    // Initialize SDL3
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        std::cerr << "[Launcher] SDL_Init failed: " << SDL_GetError() << "\n";
        return 1;
    }

    // 1280x800 window (Steam Deck 16:10 native / Desktop friendly)
    SDL_WindowFlags window_flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;

    SDL_Window* window = SDL_CreateWindow("ReCasted Launcher", window_width, window_height, window_flags);
    if (!window) {
        std::cerr << "[Launcher] SDL_CreateWindow failed: " << SDL_GetError() << "\n";
        SDL_Quit();
        return 1;
    }
    rc::icons::ApplyWindowIcon(window, false);

    float ui_scale = (forced_scale > 0.0f) ? forced_scale : ComputeWindowUIScale(window);

    if (!explicit_size) {
        int scaled_w = (int)(1280.0f * ui_scale);
        int scaled_h = (int)(800.0f * ui_scale);

        SDL_DisplayID display_id = SDL_GetDisplayForWindow(window);
        SDL_Rect usable_bounds;
        if (SDL_GetDisplayUsableBounds(display_id, &usable_bounds)) {
            if (scaled_w > (int)(usable_bounds.w * 0.95f)) scaled_w = (int)(usable_bounds.w * 0.95f);
            if (scaled_h > (int)(usable_bounds.h * 0.95f)) scaled_h = (int)(usable_bounds.h * 0.95f);
        }
        SDL_SetWindowSize(window, scaled_w, scaled_h);
        SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    } else if (forced_scale <= 0.0f && window_width >= 2560) {
        ui_scale = (float)window_width / 1440.0f;
        if (ui_scale > 2.5f) ui_scale = 2.0f;
    }

    SDL_SetWindowMinimumSize(window, (int)(1024 * ui_scale), (int)(600 * ui_scale));

    SDL_Renderer* renderer = SDL_CreateRenderer(window, nullptr);
    if (!renderer) {
        std::cerr << "[Launcher] SDL_CreateRenderer failed: " << SDL_GetError() << "\n";
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }
    SDL_SetRenderVSync(renderer, 1);
    SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);

    // Setup ImGui
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;

    // Load custom Roboto font and apply sharp dark theme
    rc::UITheme::LoadFonts(io, ui_scale);
    rc::UITheme::ApplyStyle(ui_scale);

    // Setup Platform/Renderer backends
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    // Instantiate UI manager
    rc::LauncherUI launcher(app_dir);
    launcher.SetWindow(window);
    launcher.SetScale(ui_scale);
    launcher.SetInitialScroll(initial_scroll);
    launcher.SetTab(initial_tab);
    if (play_now) {
        launcher.SetAutoLaunch(true);
    }
    if (close_on_exit) {
        launcher.SetForceCloseOnExit(true);
    }

    bool running = true;
    int frame_count = 0;
    bool rendered_once = false;
    bool prev_proc_running = false;
    auto handle_event = [&](const SDL_Event& event) {
        ImGui_ImplSDL3_ProcessEvent(&event);
        if (event.type == SDL_EVENT_QUIT) {
            running = false;
        }
        if ((event.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED ||
             event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) &&
            event.window.windowID == SDL_GetWindowID(window) &&
            forced_scale <= 0.0f &&
            !(explicit_size && window_width >= 2560)) {
            float new_scale = ComputeWindowUIScale(window);
            if (std::abs(new_scale - ui_scale) > 0.01f) {
                ui_scale = new_scale;
                rc::UITheme::LoadFonts(io, ui_scale);
                rc::UITheme::ApplyStyle(ui_scale);
                ImGui_ImplSDLRenderer3_DestroyDeviceObjects();
                ImGui_ImplSDLRenderer3_CreateDeviceObjects();
                launcher.SetScale(ui_scale);
                SDL_SetWindowMinimumSize(window, (int)(1024 * ui_scale), (int)(600 * ui_scale));
            }
        }
        if (event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED && event.window.windowID == SDL_GetWindowID(window)) {
            running = false;
        }
        if (event.type == SDL_EVENT_DROP_FILE && event.drop.data) {
            launcher.HandleFileDrop(event.drop.data);
        }
    };

    while (running) {
        Uint64 frame_start = SDL_GetTicks();

        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            handle_event(event);
        }
        if (!running) {
            break;
        }

        const SDL_WindowFlags win_flags = SDL_GetWindowFlags(window);
        const bool proc_running = launcher.IsProcessRunning();
        if (!proc_running && launcher.ShouldCloseAfterGameExit()) {
            running = false;
            break;
        }
        const bool proc_state_changed = (proc_running != prev_proc_running);
        const bool hidden_or_occluded =
            (win_flags & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN | SDL_WINDOW_OCCLUDED)) != 0;
        const bool unfocused_while_playing =
            proc_running && ((win_flags & SDL_WINDOW_INPUT_FOCUS) == 0);

        if (rendered_once && dump_screenshot_path.empty() && !proc_state_changed &&
            (hidden_or_occluded || unfocused_while_playing)) {
            // Suspend background D3D11/Vulkan UI rendering and SDL_RenderPresent while the game
            // is focused (or launcher is minimized/occluded) to avoid GPU/DWM flip-queue contention.
            if (SDL_WaitEventTimeout(&event, 200)) {
                handle_event(event);
            }
            continue;
        }
        prev_proc_running = proc_running;

        // Frame start
        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();

        SDL_Texture* target_tex = nullptr;
        if (!dump_screenshot_path.empty() && explicit_size) {
            target_tex = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_TARGET, window_width, window_height);
            if (target_tex) {
                SDL_SetRenderTarget(renderer, target_tex);
                io.DisplaySize = ImVec2((float)window_width, (float)window_height);
                io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);
            }
        }

        ImGui::NewFrame();

        // Render UI
        launcher.Render();

        // End Frame & Draw
        ImGui::Render();
        if (io.DisplayFramebufferScale.x > 0.0f && io.DisplayFramebufferScale.y > 0.0f) {
            SDL_SetRenderScale(renderer, io.DisplayFramebufferScale.x, io.DisplayFramebufferScale.y);
        }
        SDL_SetRenderDrawColorFloat(renderer, 0.094f, 0.094f, 0.094f, 1.0f);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);

        if (!dump_screenshot_path.empty()) {
            if (++frame_count >= 3) {
                SDL_Surface* surface = SDL_RenderReadPixels(renderer, nullptr);
                if (surface) {
                    SDL_SaveBMP(surface, dump_screenshot_path.c_str());
                    SDL_DestroySurface(surface);
                }
                if (target_tex) {
                    SDL_SetRenderTarget(renderer, nullptr);
                    SDL_DestroyTexture(target_tex);
                }
                running = false;
                break;
            }
        }

        if (target_tex) {
            SDL_SetRenderTarget(renderer, nullptr);
            SDL_DestroyTexture(target_tex);
        }

        SDL_RenderPresent(renderer);
        rendered_once = true;

        // Throttle launcher UI while active in menu or focused on a secondary display.
        Uint64 frame_elapsed = SDL_GetTicks() - frame_start;
        Uint32 target_frame_ms = proc_running ? 33 : 16;
        if (frame_elapsed < target_frame_ms) {
            SDL_Delay(target_frame_ms - frame_elapsed);
        }
    }

    // Save configuration before teardown
    launcher.SaveConfig();

    // Cleanup
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();

    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();

    return 0;
}
