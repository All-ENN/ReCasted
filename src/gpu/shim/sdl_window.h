#pragma once
#include <atomic>
#include <mutex>
#include <string>
#include "common/types.h"

struct SDL_Window;

namespace Frontend {

enum class WindowSystemType : u8 { Headless, Windows, X11, Wayland, Metal };

struct WindowSystemInfo {
    void* display_connection = nullptr;
    void* render_surface = nullptr;
    float render_surface_scale = 1.0f;
    WindowSystemType type = WindowSystemType::Headless;
};

class WindowSDL {
public:
    WindowSDL(s32 width, s32 height, const char* title);
    ~WindowSDL();
    s32 GetWidth() const { return width.load(std::memory_order_relaxed); }
    s32 GetHeight() const { return height.load(std::memory_order_relaxed); }
    SDL_Window* GetSDLWindow() const { return window; }
    WindowSystemInfo GetWindowInfo() const { return window_info; }
    bool IsOpen() const { return is_open.load(std::memory_order_acquire); }
    bool PollEvents();
    void BeginTextInput(const std::string& initial, const std::string& prompt);
    int PollTextInput(std::string& text);
    void TakeMouse(double& dx, double& dy, int& wheel_up, int& wheel_down);
    void TakeMouseMotion(double& dx, double& dy);
    void TakeMouseWheel(int& wheel_up, int& wheel_down);
    bool MouseCaptured() const { return mouse_captured.load(std::memory_order_relaxed); }
    static void EnableMouseLook(bool enabled) { mouse_look.store(enabled, std::memory_order_relaxed); }
    void SetPrecompileActive(bool active) noexcept {
        precompile_active.store(active, std::memory_order_release);
        if (active) {
            CaptureMouse(false);
        } else {
            precompile_skip.store(false, std::memory_order_relaxed);
        }
    }
    void RequestPrecompileSkip() noexcept { precompile_skip.store(true, std::memory_order_release); }
    bool ConsumePrecompileSkip() noexcept { return precompile_skip.exchange(false, std::memory_order_acq_rel); }

private:
    std::atomic<s32> width, height;
    std::atomic<bool> is_open{true};
    std::atomic<bool> precompile_active{false};
    std::atomic<bool> precompile_skip{false};
    std::mutex text_mutex;
    bool text_requested{}, text_active{};
    int text_state{};
    std::string text, text_prompt, base_title;
    void UpdateTextTitle();
    void UpdateCursor();
    u64 last_mouse_motion_ms{};
    bool cursor_hidden{};
    void CaptureMouse(bool capture);
    std::mutex mouse_mutex;
    double mouse_dx{}, mouse_dy{};
    int wheel_up{}, wheel_down{};
    std::atomic<bool> mouse_captured{false};
    static inline std::atomic<bool> mouse_look{true};
    SDL_Window* window{};
    WindowSystemInfo window_info{};
};

} // namespace Frontend
