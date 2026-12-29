#pragma once

#include <string>
#include <filesystem>
#include <vector>
#include <map>
#include <utility>
#include <nlohmann/json.hpp>

namespace rc {

bool IsIntelCpu();
bool ShouldShowIntelWarning();

struct ActionDef {
    std::string id;
    std::string label;
    std::string ps4_button;
    std::string default_pri;
    std::string default_sec;
};

struct LanguageEntry {
    int id;
    const char* name;
    const char* label;
};

const std::vector<LanguageEntry>& GetSupportedLanguages();
const char* GetLanguageDisplayName(int id);

struct GraphicsConfig {
    std::string resolution_mode = "1080p";     // "1080p" (normal / dual-target patch), "1440p_neo" (legacy PS4 Pro Neo), or legacy -framebuffer
    bool framebuffer_1080 = false;             // Legacy commandline -framebuffer 1080 fallback (unused when resolution.toml manages targets)
    std::string aspect_ratio = "16:9";         // "16:9", "16:10", "ultrawide"
    std::string upscale_quality = "native";    // "native", "ultra_quality", "quality", "balanced", "performance", "custom", "1440p_neo"
    bool fullscreen = false;                   // RC_FULLSCREEN
    bool hdr = false;                          // RC_HDR=1/0 (HDR10 Rec.2020 PQ output)
    int window_width = 1280;                   // RC_WINDOW_WIDTH
    int window_height = 720;                   // RC_WINDOW_HEIGHT
    int internal_width = 1920;                 // RC_INTERNAL_WIDTH (output/swapchain target)
    int internal_height = 1080;                // RC_INTERNAL_HEIGHT (output/swapchain target)
    int render_width = 1920;                   // 3D render target width (written to patches/resolution.toml when != output or custom)
    int render_height = 1080;                  // 3D render target height (written to patches/resolution.toml when != output or custom)
    bool force_60fps = true;                   // Game.Force60FPS in pkg_settings.set (default true for 60 FPS)
    int fps_target = 60;                       // Target framerate stop: 30, 60, 90, 120, 144, 240 (90+ manages patches/fps_target.toml)
    bool motion_blur = true;                   // MotionBlurEnable in pkg_settings.set (default true)
    bool disable_bloom = false;                // -no_bloom in commandline.txt
    bool cap_texture_streaming = false;        // -disable_texture_streaming in commandline.txt
    bool skip_intro = false;                   // Comments out -legal -> #-legal in commandline.txt
    bool use_binary_patches = true;            // --patches patches vs --no-patches (enabled by default)
    bool disable_vblank = false;               // RC_VBLANK_HZ=0 (event-driven PC frametime)
    int fps_limit = 60;                        // RC_FPS_LIMIT (auto-matched to fps_target, 0 = uncapped)
    std::string present_mode = "Mailbox";      // RC_PRESENT_MODE ("Mailbox", "Fifo", or "Immediate")
    bool fsr3 = false;                         // RC_FSR3=1/0 (kept in sync with upscaler == "fsr3")
    int fsr3_sharpness = 50;                   // RC_FSR3_SHARPNESS (0..100, default 50)
    bool fsr3_fg = false;                      // RC_FSR3_FG=1/0 (kept in sync with frame_gen != "off")
    bool fsr3_fg_of_half = false;              // RC_FSR3_FG_OF_HALF=1/0 (half-res Optical Flow for iGPU/Deck)
    std::string upscaler = "off";              // "aa_off", "smaa", "off" (Engine TAA/IGTI), "fsr3", "dlss", "fsr4", "xess"
    std::string smaa_preset = "high";          // RC_SMAA_PRESET ("low", "medium", "high", "ultra")
    std::string frame_gen = "off";             // "off", "fsr3", "xefg", "dlssg"
    std::string dlss_preset = "K";             // "default", "J", "K", "L", "M"
    bool dlss_rcas = true;                     // RC_DLSS_RCAS=1/0
    std::string fsr4_variant = "auto";         // "auto", "412_i8", "412_lite_i8", "412_i8_2", "412_fp8"
    bool fsr4_rcas = true;                     // RC_FSR4_RCAS=1/0
    bool xefg_hudless = false;                 // RC_XEFG_HUDLESS=1/0
    bool vk_backend = false;                   // RC_VK_BACKEND=1 (async VkBackend command worker thread)
    bool cp_async = false;                     // RC_CP_ASYNC=1 (async CP-Cache worker thread)
    bool precompile_shaders = true;            // RC_PRECOMPILE=1/0 (startup shader & pipeline precompile)
    bool async_shaders = true;                 // RC_ASYNC_SHADERS=1/0 (background runtime shader compile)
    bool rebuild_shader_cache_once = false;    // Transient one-shot flag -> RC_PRECOMPILE_FORCE=1 (never saved)
    int direct_memory_gb = 5;                  // RC_DMEM_MB / 1024 (auto-managed: 5GB Base, 6GB Neo, 8GB High-Res/Patches)
    bool unlock_alloc_limits = false;          // pkg_settings.set memory caps (auto-managed for >1080p/16:10/UW)
};

struct ControlsConfig {
    bool mouse_look = true;                    // RC_MOUSE_LOOK
    bool mouse_raw = true;                     // RC_MOUSE_RAW (true = Direct Raw 1:1, false = Stick Emulation)
    float mouse_sensitivity = 1.0f;            // RC_MOUSE_SENSITIVITY
    bool mouse_invert_y = false;               // RC_MOUSE_INVERT_Y
    std::string button_glyphs = "ps4";         // RC_GLYPHS ("ps4", "xbox", "kbm")

    // Map from action id (e.g. "circle", "cross") -> pair<primary_key, secondary_key>
    std::map<std::string, std::pair<std::string, std::string>> key_bindings;

    ControlsConfig();
    static const std::vector<ActionDef>& GetActionDefinitions();
    static std::map<std::string, std::pair<std::string, std::string>> GetDefaultKeyBindings();
};

struct AudioConfig {
    int volume = 100;                          // RC_AUDIO_VOLUME (100% to 500%, default 100 = 0 dB)
};

struct ExperimentalConfig {
    bool occlude_all = false;                  // RC_OCCLUDE_ALL (bypasses real occlusion queries, forces all occluded)
    std::string red_zone_mode = "off";         // RC_RED_ZONE: "off" (0), "frame" (3-zone frame + fallback), "legacy"
    bool sync_readbacks = false;               // RC_READBACK_LINEAR_ASYNC=0 (synchronous linear readbacks)
};

struct ManualOverrideConfig {
    bool enabled = false;
    std::string custom_command = "";
};

struct LauncherBehaviorConfig {
    bool close_on_game_exit = false;
    bool intel_warning_accepted = false;
    bool default_patches_seeded = false;
    bool disable_trophy_popup = false;         // RC_NO_TROPHY_POPUP=1
};

struct LauncherConfig {
    int version = 2;
    std::string game_path = "game/CUSA01073";
    std::string preset = "1080p_60";             // Default: "1080p_60"
    GraphicsConfig graphics;
    ControlsConfig controls;
    AudioConfig audio;
    ExperimentalConfig experimental;
    int language = 1;                            // RC_LANGUAGE (1=English US, 8=Russian, 7=Portuguese, 17=Portuguese BR, 19=Turkish, 20=Spanish LA, 22=French CA, etc.)
    std::string user_dir;                        // Custom user dir for saves/trophies (empty = auto)
    ManualOverrideConfig manual_override;
    LauncherBehaviorConfig launcher;

    LauncherConfig();
    static LauncherConfig LoadFromFile(const std::filesystem::path& path);
    bool SaveToFile(const std::filesystem::path& path) const;
    void ApplyPreset(const std::string& preset_name);
    std::string DetectMatchingPreset() const;
};

} // namespace rc
