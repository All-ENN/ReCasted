#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <iostream>
#include <filesystem>
#include "../../libs/imgui/imgui.h"
#include "../../libs/imgui/backends/imgui_impl_sdl3.h"
#include "../../libs/imgui/backends/imgui_impl_sdlrenderer3.h"
#include "ui.h"
#include "ui_theme.h"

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
    bool play_now = false;

    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--dump-screenshot" && i + 1 < argc) {
            dump_screenshot_path = argv[++i];
        } else if (std::string(argv[i]) == "--playnow") {
            play_now = true;
        } else if (std::string(argv[i]) == "--tab" && i + 1 < argc) {
            std::string t = argv[++i];
            if (t == "settings" || t == "1") initial_tab = rc::LauncherTab::Settings;
            else if (t == "controls" || t == "2") initial_tab = rc::LauncherTab::Controls;
            else if (t == "trophies" || t == "trophy" || t == "3") initial_tab = rc::LauncherTab::Trophies;
            else if (t == "manual" || t == "4") initial_tab = rc::LauncherTab::ManualEdit;
            else if (t == "setup" || t == "5") initial_tab = rc::LauncherTab::GameSetup;
        } else if (std::string(argv[i]) == "--width" && i + 1 < argc) {
            window_width = std::stoi(argv[++i]);
        } else if (std::string(argv[i]) == "--height" && i + 1 < argc) {
            window_height = std::stoi(argv[++i]);
        }
    }

    // Initialize SDL3
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        std::cerr << "[Launcher] SDL_Init failed: " << SDL_GetError() << "\n";
        return 1;
    }

    // 1280x800 window (Steam Deck 16:10 native / Desktop friendly)
    SDL_WindowFlags window_flags = SDL_WINDOW_RESIZABLE;

    SDL_Window* window = SDL_CreateWindow("ReCasted Launcher", window_width, window_height, window_flags);
    if (!window) {
        std::cerr << "[Launcher] SDL_CreateWindow failed: " << SDL_GetError() << "\n";
        SDL_Quit();
        return 1;
    }
    SDL_SetWindowMinimumSize(window, 1024, 600);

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
    rc::UITheme::LoadFonts(io);
    rc::UITheme::ApplyStyle();

    // Setup Platform/Renderer backends
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    // Instantiate UI manager
    rc::LauncherUI launcher(app_dir);
    launcher.SetWindow(window);
    launcher.SetTab(initial_tab);
    if (play_now) {
        launcher.SetAutoLaunch(true);
    }

    bool running = true;
    int frame_count = 0;
    while (running) {
        Uint64 frame_start = SDL_GetTicks();

        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            ImGui_ImplSDL3_ProcessEvent(&event);
            if (event.type == SDL_EVENT_QUIT) {
                running = false;
            }
            if (event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED && event.window.windowID == SDL_GetWindowID(window)) {
                running = false;
            }
            if (event.type == SDL_EVENT_DROP_FILE && event.drop.data) {
                launcher.HandleFileDrop(event.drop.data);
            }
        }

        if (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) {
            SDL_Delay(50);
            continue;
        }

        // Frame start
        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        // Render UI
        launcher.Render();

        // End Frame & Draw
        ImGui::Render();
        SDL_SetRenderDrawColorFloat(renderer, 0.094f, 0.094f, 0.094f, 1.0f);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);

        if (!dump_screenshot_path.empty()) {
            if (++frame_count >= 5) {
                SDL_Surface* surface = SDL_RenderReadPixels(renderer, nullptr);
                if (surface) {
                    SDL_SaveBMP(surface, dump_screenshot_path.c_str());
                    SDL_DestroySurface(surface);
                }
                running = false;
            }
        }

        SDL_RenderPresent(renderer);

        // Power Saver & Background Throttle:
        // When game is running, throttle launcher down to 10 FPS (100ms)
        // so it yields CPU, GPU and memory bandwidth to the game!
        // When idle in menu, maintain 60 FPS (16ms).
        Uint64 frame_elapsed = SDL_GetTicks() - frame_start;
        Uint32 target_frame_ms = launcher.IsProcessRunning() ? 100 : 16;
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
