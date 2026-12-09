#include "config.h"
#include <algorithm>
#include <fstream>
#include <iostream>
#include <cstring>

#if defined(_WIN32)
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#elif defined(__x86_64__) || defined(__i386__)
#if defined(__GNUC__) || defined(__clang__)
#include <cpuid.h>
#endif
#endif

namespace rc {

using nlohmann::json;

bool IsIntelCpu() {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#if defined(_MSC_VER)
    int info[4] = {0};
    __cpuid(info, 0);
    char vendor[13] = {0};
    std::memcpy(vendor + 0, &info[1], 4);
    std::memcpy(vendor + 4, &info[3], 4);
    std::memcpy(vendor + 8, &info[2], 4);
    return std::strcmp(vendor, "GenuineIntel") == 0;
#elif defined(__GNUC__) || defined(__clang__)
    unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
    if (__get_cpuid(0, &eax, &ebx, &ecx, &edx)) {
        char vendor[13] = {0};
        std::memcpy(vendor + 0, &ebx, 4);
        std::memcpy(vendor + 4, &edx, 4);
        std::memcpy(vendor + 8, &ecx, 4);
        return std::strcmp(vendor, "GenuineIntel") == 0;
    }
#endif
#endif
    return false;
}

bool ShouldShowIntelWarning() {
#if defined(_WIN32)
    return IsIntelCpu();
#else
    const char* env = std::getenv("RC_SHOW_INTEL_WARNING");
    if (env && std::strcmp(env, "1") == 0) return true;
    return false;
#endif
}

ControlsConfig::ControlsConfig() {
    key_bindings = GetDefaultKeyBindings();
}

const std::vector<ActionDef>& ControlsConfig::GetActionDefinitions() {
    static const std::vector<ActionDef> defs = {
        {"circle", "Fire Weapon", "Circle", "Left Ctrl", "Mouse Left"},
        {"r1", "Heli-Pack / Long Jump", "R1", "Left Shift", ""},
        {"square", "Wrench Melee / Interact", "Square", "F", ""},
        {"r2", "Fire Weapon (Alt / Trigger)", "R2", "E", "Mouse X1"},
        {"l2", "Aim / Lock-Strafe", "L2", "R", "Mouse Right"},
        {"l1", "Strafe", "L1", "X", "Mouse X2"},
        {"cross", "Jump / Glide", "Cross", "Space", ""},
        {"triangle", "Weapon Wheel", "Triangle", "Q", ""},
        {"move_up", "Move Forward", "LS Up", "W", ""},
        {"move_down", "Move Backward", "LS Down", "S", ""},
        {"move_left", "Move Left", "LS Left", "A", ""},
        {"move_right", "Move Right", "LS Right", "D", ""},
        {"up", "Quick Select Up", "D-Pad Up", "1", "Wheel Up"},
        {"right", "Quick Select Right", "D-Pad Right", "2", ""},
        {"down", "Quick Select Down", "D-Pad Down", "3", "Wheel Down"},
        {"left", "Quick Select Left", "D-Pad Left", "4", ""},
        {"options", "Pause / Game Menu", "Options", "Return", "Escape"},
        {"touchpad", "Map / Gadgetron Menu", "Touchpad", "Tab", ""},
        {"l3", "Crouch / First-Person View", "L3", "Z", ""},
        {"r3", "Center Camera", "R3", "C", "Mouse Middle"}
    };
    return defs;
}

std::map<std::string, std::pair<std::string, std::string>> ControlsConfig::GetDefaultKeyBindings() {
    std::map<std::string, std::pair<std::string, std::string>> bindings;
    for (const auto& a : GetActionDefinitions()) {
        bindings[a.id] = {a.default_pri, a.default_sec};
    }
    return bindings;
}

LauncherConfig::LauncherConfig() {
}

void LauncherConfig::ApplyPreset(const std::string& name) {
    preset = name;
    graphics.unlock_alloc_limits = false;
    manual_override.enabled = false;
    manual_override.custom_command.clear();

    if (name == "neo_60") {
        graphics.resolution_mode = "1440p_neo";
        graphics.force_60fps = true;
        graphics.motion_blur = true; // Motion blur ON
        graphics.disable_bloom = false;
        graphics.cap_texture_streaming = false;
        graphics.use_binary_patches = false;
        graphics.direct_memory_gb = 6;
    } else if (name == "1080p_60" || name == "p1080_60") {
        preset = "1080p_60";
        graphics.resolution_mode = "1080p";
        graphics.force_60fps = true;
        graphics.motion_blur = true; // Motion blur ON
        graphics.disable_bloom = false;
        graphics.cap_texture_streaming = false;
        graphics.use_binary_patches = false;
        graphics.direct_memory_gb = 5;
    } else if (name == "1080p_30" || name == "vanilla") {
        preset = "1080p_30";
        graphics.resolution_mode = "1080p";
        graphics.force_60fps = false;
        graphics.motion_blur = true;
        graphics.disable_bloom = false;
        graphics.cap_texture_streaming = false;
        graphics.use_binary_patches = false;
        graphics.direct_memory_gb = 5;
    } else if (name == "deck_720" || name == "deck_30") {
        preset = "deck_720";
        graphics.resolution_mode = "720p";
        graphics.force_60fps = false; // 30 FPS target
        graphics.motion_blur = false; // Motion blur off by default for Deck
        graphics.disable_bloom = true; // Bloom off by default for Deck
        graphics.cap_texture_streaming = false;
        graphics.use_binary_patches = false;
        graphics.direct_memory_gb = 5;
        graphics.window_width = 1280;
        graphics.window_height = 720;
        graphics.internal_width = 1280;
        graphics.internal_height = 720;
    }
}

std::string LauncherConfig::DetectMatchingPreset() const {
    if (manual_override.enabled ||
        graphics.use_binary_patches ||
        graphics.unlock_alloc_limits ||
        graphics.cap_texture_streaming) {
        return "";
    }

    if (graphics.resolution_mode == "1440p_neo" &&
        graphics.force_60fps &&
        graphics.motion_blur &&
        !graphics.disable_bloom &&
        graphics.direct_memory_gb == 6) {
        return "neo_60";
    }

    if (graphics.resolution_mode == "1080p" &&
        graphics.force_60fps &&
        graphics.motion_blur &&
        !graphics.disable_bloom &&
        graphics.direct_memory_gb == 5) {
        return "1080p_60";
    }

    if (graphics.resolution_mode == "1080p" &&
        !graphics.force_60fps &&
        graphics.motion_blur &&
        !graphics.disable_bloom &&
        graphics.direct_memory_gb == 5) {
        return "1080p_30";
    }

    if (graphics.resolution_mode == "720p" &&
        !graphics.force_60fps &&
        !graphics.motion_blur &&
        graphics.disable_bloom &&
        graphics.direct_memory_gb == 5) {
        return "deck_720";
    }

    return "";
}

LauncherConfig LauncherConfig::LoadFromFile(const std::filesystem::path& path) {
    LauncherConfig cfg;
    std::ifstream file(path);
    if (!file.is_open()) {
        return cfg;
    }

    try {
        json j;
        file >> j;

        if (j.contains("version")) cfg.version = j["version"].get<int>();
        if (j.contains("game_path")) cfg.game_path = j["game_path"].get<std::string>();
        if (j.contains("preset")) cfg.preset = j["preset"].get<std::string>();

        if (j.contains("graphics")) {
            const auto& g = j["graphics"];
            if (g.contains("resolution_mode")) cfg.graphics.resolution_mode = g["resolution_mode"].get<std::string>();
            if (g.contains("fullscreen")) cfg.graphics.fullscreen = g["fullscreen"].get<bool>();
            if (g.contains("window_width")) cfg.graphics.window_width = g["window_width"].get<int>();
            if (g.contains("window_height")) cfg.graphics.window_height = g["window_height"].get<int>();
            if (g.contains("internal_width")) cfg.graphics.internal_width = g["internal_width"].get<int>();
            if (g.contains("internal_height")) cfg.graphics.internal_height = g["internal_height"].get<int>();
            if (g.contains("force_60fps")) cfg.graphics.force_60fps = g["force_60fps"].get<bool>();
            if (g.contains("motion_blur")) cfg.graphics.motion_blur = g["motion_blur"].get<bool>();
            else if (g.contains("disable_motion_blur")) cfg.graphics.motion_blur = !g["disable_motion_blur"].get<bool>();
            if (g.contains("disable_bloom")) cfg.graphics.disable_bloom = g["disable_bloom"].get<bool>();
            if (g.contains("cap_texture_streaming")) cfg.graphics.cap_texture_streaming = g["cap_texture_streaming"].get<bool>();
            if (g.contains("skip_intro")) cfg.graphics.skip_intro = g["skip_intro"].get<bool>();
            if (g.contains("use_binary_patches")) cfg.graphics.use_binary_patches = g["use_binary_patches"].get<bool>();
            if (g.contains("disable_vblank")) cfg.graphics.disable_vblank = g["disable_vblank"].get<bool>();
            if (g.contains("fps_limit")) cfg.graphics.fps_limit = g["fps_limit"].get<int>();
            if (g.contains("present_mode")) {
                const std::string pm = g["present_mode"].get<std::string>();
                if (pm == "Mailbox" || pm == "Fifo") {
                    cfg.graphics.present_mode = pm;
                }
            }
            if (g.contains("fsr3")) cfg.graphics.fsr3 = g["fsr3"].get<bool>();
            if (g.contains("fsr3_sharpness")) {
                cfg.graphics.fsr3_sharpness = std::clamp(g["fsr3_sharpness"].get<int>(), 0, 100);
            }
            if (g.contains("vk_backend")) cfg.graphics.vk_backend = g["vk_backend"].get<bool>();
            if (g.contains("cp_async")) cfg.graphics.cp_async = g["cp_async"].get<bool>();
            if (g.contains("precompile_shaders")) cfg.graphics.precompile_shaders = g["precompile_shaders"].get<bool>();
            if (g.contains("async_shaders")) cfg.graphics.async_shaders = g["async_shaders"].get<bool>();
            if (g.contains("direct_memory_gb")) cfg.graphics.direct_memory_gb = g["direct_memory_gb"].get<int>();
            if (g.contains("unlock_alloc_limits")) cfg.graphics.unlock_alloc_limits = g["unlock_alloc_limits"].get<bool>();
            if (cfg.graphics.direct_memory_gb < 5) cfg.graphics.direct_memory_gb = 5;
            if (cfg.graphics.direct_memory_gb > 16) cfg.graphics.direct_memory_gb = 16;
            if (cfg.graphics.resolution_mode == "1440p_neo" && cfg.graphics.direct_memory_gb < 6) {
                cfg.graphics.direct_memory_gb = 6;
            }
            if (cfg.graphics.unlock_alloc_limits && cfg.graphics.direct_memory_gb < 8) {
                cfg.graphics.direct_memory_gb = 8;
            }
        }

        if (j.contains("controls")) {
            const auto& c = j["controls"];
            if (c.contains("mouse_look")) cfg.controls.mouse_look = c["mouse_look"].get<bool>();
            if (c.contains("mouse_raw")) cfg.controls.mouse_raw = c["mouse_raw"].get<bool>();
            if (c.contains("mouse_sensitivity")) cfg.controls.mouse_sensitivity = c["mouse_sensitivity"].get<float>();
            if (c.contains("mouse_invert_y")) cfg.controls.mouse_invert_y = c["mouse_invert_y"].get<bool>();
            if (c.contains("key_bindings")) {
                for (auto& [act, keys] : c["key_bindings"].items()) {
                    if (keys.is_array() && keys.size() >= 2) {
                        cfg.controls.key_bindings[act] = {keys[0].get<std::string>(), keys[1].get<std::string>()};
                    } else if (keys.is_string()) {
                        cfg.controls.key_bindings[act] = {keys.get<std::string>(), ""};
                    }
                }
            }
        }

        if (j.contains("experimental")) {
            const auto& ex = j["experimental"];
            if (ex.contains("occlude_all")) cfg.experimental.occlude_all = ex["occlude_all"].get<bool>();
            if (ex.contains("red_zone")) cfg.experimental.red_zone = ex["red_zone"].get<bool>();
            if (ex.contains("sync_readbacks")) cfg.experimental.sync_readbacks = ex["sync_readbacks"].get<bool>();
        }

        if (j.contains("audio")) {
            const auto& a = j["audio"];
            if (a.contains("volume")) {
                cfg.audio.volume = a["volume"].get<int>();
                if (cfg.audio.volume < 100) cfg.audio.volume = 100;
                if (cfg.audio.volume > 500) cfg.audio.volume = 500;
            }
            if (a.contains("language") && !j.contains("language")) {
                cfg.language = a["language"].get<int>();
            }
        }

        if (j.contains("language")) {
            cfg.language = j["language"].get<int>();
        }

        // Migrate legacy v0.1 custom language IDs to PS4 SCE IDs
        if (cfg.language == 9)  cfg.language = 16; // Polish
        if (cfg.language == 10) cfg.language = 7;  // Portuguese
        if (cfg.language == 11) cfg.language = 19; // Turkish

        if (j.contains("user_dir")) {
            cfg.user_dir = j["user_dir"].get<std::string>();
        }

        if (j.contains("manual_override")) {
            const auto& m = j["manual_override"];
            if (m.contains("enabled")) cfg.manual_override.enabled = m["enabled"].get<bool>();
            if (m.contains("custom_command")) cfg.manual_override.custom_command = m["custom_command"].get<std::string>();
        }

        if (j.contains("launcher") && j["launcher"].is_object()) {
            const auto& l = j["launcher"];
            if (l.contains("close_on_game_exit") && l["close_on_game_exit"].is_boolean()) {
                cfg.launcher.close_on_game_exit = l["close_on_game_exit"].get<bool>();
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "[LauncherConfig] Failed to parse config JSON: " << e.what() << ", using defaults\n";
    }

    return cfg;
}

bool LauncherConfig::SaveToFile(const std::filesystem::path& path) const {
    try {
        json j;
        j["version"] = version;
        j["game_path"] = game_path;
        j["preset"] = preset;

        j["graphics"] = {
            {"resolution_mode", graphics.resolution_mode},
            {"fullscreen", graphics.fullscreen},
            {"window_width", graphics.window_width},
            {"window_height", graphics.window_height},
            {"internal_width", graphics.internal_width},
            {"internal_height", graphics.internal_height},
            {"force_60fps", graphics.force_60fps},
            {"motion_blur", graphics.motion_blur},
            {"disable_bloom", graphics.disable_bloom},
            {"cap_texture_streaming", graphics.cap_texture_streaming},
            {"skip_intro", graphics.skip_intro},
            {"use_binary_patches", graphics.use_binary_patches},
            {"disable_vblank", graphics.disable_vblank},
            {"fps_limit", graphics.fps_limit},
            {"present_mode", graphics.present_mode},
            {"fsr3", graphics.fsr3},
            {"fsr3_sharpness", graphics.fsr3_sharpness},
            {"vk_backend", graphics.vk_backend},
            {"cp_async", graphics.cp_async},
            {"precompile_shaders", graphics.precompile_shaders},
            {"async_shaders", graphics.async_shaders},
            {"direct_memory_gb", graphics.direct_memory_gb},
            {"unlock_alloc_limits", graphics.unlock_alloc_limits}
        };

        json bindings_json = json::object();
        for (const auto& [act, keys] : controls.key_bindings) {
            bindings_json[act] = json::array({keys.first, keys.second});
        }

        j["controls"] = {
            {"mouse_look", controls.mouse_look},
            {"mouse_raw", controls.mouse_raw},
            {"mouse_sensitivity", controls.mouse_sensitivity},
            {"mouse_invert_y", controls.mouse_invert_y},
            {"key_bindings", bindings_json}
        };

        j["audio"] = {
            {"volume", audio.volume}
        };

        j["experimental"] = {
            {"occlude_all", experimental.occlude_all},
            {"red_zone", experimental.red_zone},
            {"sync_readbacks", experimental.sync_readbacks}
        };

        j["language"] = language;

        if (!user_dir.empty()) {
            j["user_dir"] = user_dir;
        }

        j["manual_override"] = {
            {"enabled", manual_override.enabled},
            {"custom_command", manual_override.custom_command}
        };

        j["launcher"] = {
            {"close_on_game_exit", launcher.close_on_game_exit}
        };

        std::ofstream file(path);
        if (!file.is_open()) return false;
        file << j.dump(2) << std::endl;
        return true;
    } catch (const std::exception& e) {
        std::cerr << "[LauncherConfig] Failed to save config: " << e.what() << "\n";
        return false;
    }
}

} // namespace rc
