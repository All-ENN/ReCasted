#pragma once

#include <string>
#include <filesystem>
#include <nlohmann/json.hpp>

namespace rc {

struct GraphicsConfig {
    std::string resolution_mode = "1080p";     // "1080p", "1440p_neo", "900p", "720p", "480p", "240p"
    bool fullscreen = false;                   // RC_FULLSCREEN
    bool force_60fps = false;                  // Game.Force60FPS in pkg_settings.set (default false for 30 FPS base)
    bool motion_blur = true;                   // MotionBlurEnable in pkg_settings.set (default true)
    bool disable_bloom = false;                // -no_bloom in commandline.txt
    bool cap_texture_streaming = false;        // -disable_texture_streaming in commandline.txt
    bool use_binary_patches = false;           // --no-patches vs patches
    int direct_memory_gb = 5;                  // DIRECT_MEM_GB (5GB for base PS4, 6GB for Neo)
};

struct ControlsConfig {
    bool mouse_look = true;                    // RC_MOUSE_LOOK
    float mouse_sensitivity = 1.0f;            // RC_MOUSE_SENSITIVITY
    bool mouse_invert_y = false;               // RC_MOUSE_INVERT_Y
};

struct AudioConfig {
    int language = 1;                          // RC_AUDIO_LANG (1=Russian, 0=English, etc.)
};

struct ManualOverrideConfig {
    bool enabled = false;
    std::string custom_command = "";
};

struct LauncherConfig {
    int version = 1;
    std::string game_path = "game/CUSA01073";
    std::string preset = "1080p_30";             // Default: "1080p_30" (Original 1080p PS4 Base)
    GraphicsConfig graphics;
    ControlsConfig controls;
    AudioConfig audio;
    ManualOverrideConfig manual_override;

    static LauncherConfig LoadFromFile(const std::filesystem::path& path);
    bool SaveToFile(const std::filesystem::path& path) const;
    void ApplyPreset(const std::string& preset_name);
};

} // namespace rc
