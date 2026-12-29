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

const std::vector<LanguageEntry>& GetSupportedLanguages() {
    static const std::vector<LanguageEntry> langs = {
        { 0,  "Japanese (0)",               "Japanese (\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E)" },
        { 1,  "English (US) (1)",           "English (United States)" },
        { 2,  "French (2)",                 "French (Fran\xC3\xA7\x61is)" },
        { 3,  "Spanish (3)",                "Spanish (Espa\xC3\xB1ol)" },
        { 4,  "German (4)",                 "German (Deutsch)" },
        { 5,  "Italian (5)",                "Italian (Italiano)" },
        { 6,  "Dutch (6)",                  "Dutch (Nederlands)" },
        { 7,  "Portuguese (7)",             "Portuguese (Portugu\xC3\xAA\x73)" },
        { 8,  "Russian (8)",                "Russian (\xD0\xA0\xD1\x83\xD1\x81\xD1\x81\xD0\xBA\xD0\xB8\xD0\xB9)" },
        { 9,  "Korean (9)",                 "Korean (\xED\x95\x9C\xEA\xB5\xAD\xEC\x96\xB4)" },
        { 10, "Chinese (Traditional) (10)", "Chinese (Traditional / \xE7\xB9\x81\xE9\xAB\x94\xE4\xB8\xAD\xE6\x96\x87)" },
        { 11, "Chinese (Simplified) (11)",  "Chinese (Simplified / \xE7\xAE\x80\xE4\xBD\x93\xE4\xB8\xAD\xE6\x96\x87)" },
        { 12, "Finnish (12)",               "Finnish (Suomi)" },
        { 13, "Swedish (13)",               "Swedish (Svenska)" },
        { 14, "Danish (14)",                "Danish (Dansk)" },
        { 15, "Norwegian (15)",             "Norwegian (Norsk)" },
        { 16, "Polish (16)",                "Polish (Polski)" },
        { 17, "Portuguese (BR) (17)",       "Portuguese (Brazil)" },
        { 18, "English (UK) (18)",          "English (United Kingdom)" },
        { 19, "Turkish (19)",               "Turkish (T\xC3\xBCrk\xC3\xA7\x65)" },
        { 20, "Spanish (LA) (20)",          "Spanish (Latin America)" },
        { 21, "Arabic (21)",                "Arabic" },
        { 22, "French (CA) (22)",           "French (Canada)" }
    };
    return langs;
}

const char* GetLanguageDisplayName(int id) {
    for (const auto& l : GetSupportedLanguages()) {
        if (l.id == id) return l.name;
    }
    return "English (US) (1)";
}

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
        {"circle", "Fire Weapon (Alt)", "Circle", "Left Ctrl", "Mouse Left"},
        {"r1", "Heli-Pack / Ship Roll Right", "R1", "Left Shift", ""},
        {"square", "Wrench Melee / Throw", "Square", "F", ""},
        {"r2", "Fire Weapon", "R2", "E", "Mouse X1"},
        {"l2", "Aim / Lock-Strafe", "L2", "R", "Mouse Right"},
        {"l1", "Ship Roll Left (Flight)", "L1", "X", "Mouse X2"},
        {"cross", "Jump / Glide", "Cross", "Space", ""},
        {"triangle", "Weapon Wheel / Interact", "Triangle", "Q", ""},
        {"move_up", "Move Forward", "LS Up", "W", ""},
        {"move_down", "Move Backward", "LS Down", "S", ""},
        {"move_left", "Move Left", "LS Left", "A", ""},
        {"move_right", "Move Right", "LS Right", "D", ""},
        {"up", "Quick Select Up", "D-Pad Up", "1", "Wheel Up"},
        {"right", "Quick Select Right", "D-Pad Right", "2", ""},
        {"down", "Quick Select Down", "D-Pad Down", "3", "Wheel Down"},
        {"left", "Quick Select Left", "D-Pad Left", "4", ""},
        {"options", "Pause / Game Menu", "Options", "Return", "Escape"},
        {"touchpad", "Map / Menu", "Touchpad", "Tab", ""},
        {"l3", "Unused (L3)", "L3", "Z", ""},
        {"r3", "Scope Zoom / Target Lock-On", "R3", "C", "Mouse Middle"}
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
    manual_override.enabled = false;
    manual_override.custom_command.clear();

    if (name == "4k_pro_60" || name == "neo_60") {
        preset = "4k_pro_60";
        graphics.resolution_mode = "1080p";
        graphics.framebuffer_1080 = false;
        graphics.aspect_ratio = "16:9";
        graphics.upscale_quality = "native";
        graphics.internal_width = 3840;
        graphics.internal_height = 2160;
        graphics.render_width = 3840;
        graphics.render_height = 2160;
        graphics.force_60fps = true;
        graphics.fps_target = 60;
        graphics.disable_vblank = false;
        graphics.fps_limit = 60;
        graphics.motion_blur = true;
        graphics.disable_bloom = false;
        graphics.cap_texture_streaming = false;
        graphics.use_binary_patches = true;
        graphics.fsr3 = false;
        graphics.fsr3_fg = false;
        graphics.fsr3_fg_of_half = false;
        graphics.upscaler = "off";
        graphics.frame_gen = "off";
        graphics.unlock_alloc_limits = true;
        graphics.direct_memory_gb = 8;
    } else if (name == "1440p_60") {
        preset = "1440p_60";
        graphics.resolution_mode = "1080p";
        graphics.framebuffer_1080 = false;
        graphics.aspect_ratio = "16:9";
        graphics.upscale_quality = "native";
        graphics.internal_width = 2560;
        graphics.internal_height = 1440;
        graphics.render_width = 2560;
        graphics.render_height = 1440;
        graphics.force_60fps = true;
        graphics.fps_target = 60;
        graphics.disable_vblank = false;
        graphics.fps_limit = 60;
        graphics.motion_blur = true;
        graphics.disable_bloom = false;
        graphics.cap_texture_streaming = false;
        graphics.use_binary_patches = true;
        graphics.fsr3 = false;
        graphics.fsr3_fg = false;
        graphics.fsr3_fg_of_half = false;
        graphics.upscaler = "off";
        graphics.frame_gen = "off";
        graphics.unlock_alloc_limits = true;
        graphics.direct_memory_gb = 8;
    } else if (name == "1080p_60" || name == "p1080_60" || name == "1080p_30" || name == "vanilla") {
        preset = "1080p_60";
        graphics.resolution_mode = "1080p";
        graphics.framebuffer_1080 = false;
        graphics.aspect_ratio = "16:9";
        graphics.upscale_quality = "native";
        graphics.internal_width = 1920;
        graphics.internal_height = 1080;
        graphics.render_width = 1920;
        graphics.render_height = 1080;
        graphics.force_60fps = true;
        graphics.fps_target = 60;
        graphics.disable_vblank = false;
        graphics.fps_limit = 60;
        graphics.motion_blur = true;
        graphics.disable_bloom = false;
        graphics.cap_texture_streaming = false;
        graphics.use_binary_patches = true;
        graphics.fsr3 = false;
        graphics.fsr3_fg = false;
        graphics.fsr3_fg_of_half = false;
        graphics.upscaler = "off";
        graphics.frame_gen = "off";
        graphics.unlock_alloc_limits = false;
        graphics.direct_memory_gb = 5;
    } else if (name == "deck_800p" || name == "deck_720" || name == "deck_30") {
        preset = "deck_800p";
        graphics.resolution_mode = "1080p";
        graphics.framebuffer_1080 = false;
        graphics.aspect_ratio = "16:10";
        graphics.upscale_quality = "native";
        graphics.internal_width = 1280;
        graphics.internal_height = 800;
        graphics.render_width = 1280;
        graphics.render_height = 800;
        graphics.window_width = 1280;
        graphics.window_height = 800;
        graphics.force_60fps = false;
        graphics.fps_target = 30;
        graphics.disable_vblank = false;
        graphics.fps_limit = 30;
        graphics.motion_blur = false;
        graphics.disable_bloom = true;
        graphics.cap_texture_streaming = false;
        graphics.use_binary_patches = true;
        graphics.fsr3 = false;
        graphics.fsr3_fg = false;
        graphics.fsr3_fg_of_half = false;
        graphics.upscaler = "off";
        graphics.frame_gen = "off";
        graphics.unlock_alloc_limits = true;
        graphics.direct_memory_gb = 8;
    }
}

std::string LauncherConfig::DetectMatchingPreset() const {
    if (manual_override.enabled ||
        !graphics.use_binary_patches ||
        graphics.cap_texture_streaming) {
        return "";
    }

    if (graphics.resolution_mode == "1080p" &&
        graphics.aspect_ratio == "16:9" &&
        graphics.internal_width == 3840 &&
        graphics.internal_height == 2160 &&
        graphics.render_width == 3840 &&
        graphics.render_height == 2160 &&
        graphics.force_60fps &&
        graphics.motion_blur &&
        !graphics.disable_bloom &&
        graphics.upscaler == "off" &&
        graphics.frame_gen == "off" &&
        !graphics.fsr3 &&
        !graphics.fsr3_fg) {
        return "4k_pro_60";
    }

    if (graphics.resolution_mode == "1080p" &&
        graphics.aspect_ratio == "16:9" &&
        graphics.internal_width == 2560 &&
        graphics.internal_height == 1440 &&
        graphics.render_width == 2560 &&
        graphics.render_height == 1440 &&
        graphics.force_60fps &&
        graphics.motion_blur &&
        !graphics.disable_bloom &&
        graphics.upscaler == "off" &&
        graphics.frame_gen == "off" &&
        !graphics.fsr3 &&
        !graphics.fsr3_fg) {
        return "1440p_60";
    }

    if (graphics.resolution_mode == "1080p" &&
        graphics.aspect_ratio == "16:9" &&
        graphics.internal_width == 1920 &&
        graphics.internal_height == 1080 &&
        graphics.render_width == 1920 &&
        graphics.render_height == 1080 &&
        graphics.force_60fps &&
        graphics.motion_blur &&
        !graphics.disable_bloom &&
        graphics.upscaler == "off" &&
        graphics.frame_gen == "off" &&
        !graphics.fsr3 &&
        !graphics.fsr3_fg) {
        return "1080p_60";
    }

    if (graphics.resolution_mode == "1080p" &&
        graphics.aspect_ratio == "16:10" &&
        graphics.internal_width == 1280 &&
        graphics.internal_height == 800 &&
        graphics.render_width == 1280 &&
        graphics.render_height == 800 &&
        !graphics.force_60fps &&
        !graphics.motion_blur &&
        graphics.disable_bloom &&
        graphics.upscaler == "off" &&
        graphics.frame_gen == "off" &&
        !graphics.fsr3 &&
        !graphics.fsr3_fg) {
        return "deck_800p";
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
            if (g.contains("framebuffer_1080")) cfg.graphics.framebuffer_1080 = g["framebuffer_1080"].get<bool>();
            if (g.contains("aspect_ratio")) cfg.graphics.aspect_ratio = g["aspect_ratio"].get<std::string>();
            if (g.contains("upscale_quality")) cfg.graphics.upscale_quality = g["upscale_quality"].get<std::string>();
            if (g.contains("fullscreen")) cfg.graphics.fullscreen = g["fullscreen"].get<bool>();
            if (g.contains("hdr")) cfg.graphics.hdr = g["hdr"].get<bool>();
            if (g.contains("window_width")) cfg.graphics.window_width = g["window_width"].get<int>();
            if (g.contains("window_height")) cfg.graphics.window_height = g["window_height"].get<int>();
            if (g.contains("internal_width")) cfg.graphics.internal_width = g["internal_width"].get<int>();
            if (g.contains("internal_height")) cfg.graphics.internal_height = g["internal_height"].get<int>();
            if (g.contains("render_width")) cfg.graphics.render_width = g["render_width"].get<int>();
            else cfg.graphics.render_width = cfg.graphics.internal_width;
            if (g.contains("render_height")) cfg.graphics.render_height = g["render_height"].get<int>();
            else cfg.graphics.render_height = cfg.graphics.internal_height;
            if (g.contains("force_60fps")) cfg.graphics.force_60fps = g["force_60fps"].get<bool>();
            if (g.contains("fps_target")) cfg.graphics.fps_target = g["fps_target"].get<int>();
            else cfg.graphics.fps_target = cfg.graphics.force_60fps ? 60 : 30;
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
                if (pm == "Mailbox" || pm == "Fifo" || pm == "Immediate") {
                    cfg.graphics.present_mode = pm;
                }
            }
            if (g.contains("fsr3")) cfg.graphics.fsr3 = g["fsr3"].get<bool>();
            if (g.contains("fsr3_sharpness")) {
                cfg.graphics.fsr3_sharpness = std::clamp(g["fsr3_sharpness"].get<int>(), 0, 100);
            }
            if (g.contains("fsr3_fg")) cfg.graphics.fsr3_fg = g["fsr3_fg"].get<bool>();
            if (g.contains("fsr3_fg_of_half")) {
                cfg.graphics.fsr3_fg_of_half = g["fsr3_fg_of_half"].get<bool>();
            }
            if (g.contains("upscaler") && g["upscaler"].is_string()) {
                const std::string up = g["upscaler"].get<std::string>();
                if (up == "aa_off" || up == "smaa" || up == "off" ||
                    up == "fsr3" || up == "dlss" || up == "fsr4" || up == "xess") {
                    cfg.graphics.upscaler = up;
                }
            } else {
                cfg.graphics.upscaler = cfg.graphics.fsr3 ? "fsr3" : "off";
            }
            if (g.contains("smaa_preset") && g["smaa_preset"].is_string()) {
                const std::string sp = g["smaa_preset"].get<std::string>();
                if (sp == "low" || sp == "medium" || sp == "high" || sp == "ultra") {
                    cfg.graphics.smaa_preset = sp;
                }
            }
            if (g.contains("frame_gen") && g["frame_gen"].is_string()) {
                const std::string fg = g["frame_gen"].get<std::string>();
                if (fg == "off" || fg == "fsr3" || fg == "xefg" || fg == "dlssg") {
                    cfg.graphics.frame_gen = fg;
                }
            } else {
                cfg.graphics.frame_gen = (cfg.graphics.fsr3 && cfg.graphics.fsr3_fg) ? "fsr3" : "off";
            }
            if (g.contains("dlss_preset") && g["dlss_preset"].is_string()) {
                cfg.graphics.dlss_preset = g["dlss_preset"].get<std::string>();
            }
            if (g.contains("dlss_rcas") && g["dlss_rcas"].is_boolean()) {
                cfg.graphics.dlss_rcas = g["dlss_rcas"].get<bool>();
            }
            if (g.contains("fsr4_variant") && g["fsr4_variant"].is_string()) {
                const std::string fv = g["fsr4_variant"].get<std::string>();
                cfg.graphics.fsr4_variant = (fv == "412_i8_2") ? "auto" : fv;
            }
            if (g.contains("fsr4_rcas") && g["fsr4_rcas"].is_boolean()) {
                cfg.graphics.fsr4_rcas = g["fsr4_rcas"].get<bool>();
            }
            if (g.contains("xefg_hudless") && g["xefg_hudless"].is_boolean()) {
                cfg.graphics.xefg_hudless = g["xefg_hudless"].get<bool>();
            }
            if (cfg.graphics.frame_gen == "dlssg") {
                cfg.graphics.frame_gen = "off";
            }
            if (cfg.graphics.upscaler == "off" || cfg.graphics.upscaler == "aa_off" || cfg.graphics.upscaler == "smaa") {
                cfg.graphics.frame_gen = "off";
            }
            cfg.graphics.fsr3 = (cfg.graphics.upscaler == "fsr3");
            cfg.graphics.fsr3_fg = (cfg.graphics.frame_gen != "off");
            if (g.contains("vk_backend")) cfg.graphics.vk_backend = g["vk_backend"].get<bool>();
            if (g.contains("cp_async")) cfg.graphics.cp_async = g["cp_async"].get<bool>();
            if (g.contains("precompile_shaders")) cfg.graphics.precompile_shaders = g["precompile_shaders"].get<bool>();
            if (g.contains("async_shaders")) cfg.graphics.async_shaders = g["async_shaders"].get<bool>();
            if (g.contains("direct_memory_gb")) cfg.graphics.direct_memory_gb = g["direct_memory_gb"].get<int>();
            if (g.contains("unlock_alloc_limits")) cfg.graphics.unlock_alloc_limits = g["unlock_alloc_limits"].get<bool>();
            if (cfg.graphics.direct_memory_gb < 5) cfg.graphics.direct_memory_gb = 5;
            if (cfg.graphics.direct_memory_gb > 18) cfg.graphics.direct_memory_gb = 18;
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
            if (c.contains("button_glyphs") && c["button_glyphs"].is_string()) {
                const std::string g = c["button_glyphs"].get<std::string>();
                if (g == "ps4" || g == "xbox" || g == "kbm") {
                    cfg.controls.button_glyphs = g;
                }
            }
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
            if (ex.contains("red_zone")) {
                if (ex["red_zone"].is_boolean()) {
                    cfg.experimental.red_zone_mode = ex["red_zone"].get<bool>() ? "frame" : "off";
                } else if (ex["red_zone"].is_string()) {
                    const std::string rz = ex["red_zone"].get<std::string>();
                    if (rz == "legacy") {
                        cfg.experimental.red_zone_mode = "legacy";
                    } else if (rz == "frame" || rz == "1" || rz == "true" || rz == "on") {
                        cfg.experimental.red_zone_mode = "frame";
                    } else {
                        cfg.experimental.red_zone_mode = "off";
                    }
                }
            }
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

        // Migrate legacy v0.1 custom language IDs to PS4 SCE IDs (only for v1 configs;
        // v2+ already uses official SCE IDs 9=Korean, 10=Trad Chinese, 11=Simp Chinese).
        if (cfg.version < 2) {
            if (cfg.language == 9)  cfg.language = 16; // Polish
            if (cfg.language == 10) cfg.language = 7;  // Portuguese
            if (cfg.language == 11) cfg.language = 19; // Turkish
        }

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
            if (l.contains("intel_warning_accepted") && l["intel_warning_accepted"].is_boolean()) {
                cfg.launcher.intel_warning_accepted = l["intel_warning_accepted"].get<bool>();
            }
            if (l.contains("default_patches_seeded") && l["default_patches_seeded"].is_boolean()) {
                cfg.launcher.default_patches_seeded = l["default_patches_seeded"].get<bool>();
            }
            if (l.contains("disable_trophy_popup") && l["disable_trophy_popup"].is_boolean()) {
                cfg.launcher.disable_trophy_popup = l["disable_trophy_popup"].get<bool>();
            }
        }
        // Migrate v1/v2 configs cleanly
        if (cfg.version < 3) {
            if (cfg.version < 2) {
                cfg.graphics.use_binary_patches = true;
            }
            cfg.version = 3;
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
            {"framebuffer_1080", graphics.framebuffer_1080},
            {"aspect_ratio", graphics.aspect_ratio},
            {"upscale_quality", graphics.upscale_quality},
            {"fullscreen", graphics.fullscreen},
            {"hdr", graphics.hdr},
            {"window_width", graphics.window_width},
            {"window_height", graphics.window_height},
            {"internal_width", graphics.internal_width},
            {"internal_height", graphics.internal_height},
            {"render_width", graphics.render_width},
            {"render_height", graphics.render_height},
            {"force_60fps", graphics.force_60fps},
            {"fps_target", graphics.fps_target},
            {"motion_blur", graphics.motion_blur},
            {"disable_bloom", graphics.disable_bloom},
            {"cap_texture_streaming", graphics.cap_texture_streaming},
            {"skip_intro", graphics.skip_intro},
            {"use_binary_patches", graphics.use_binary_patches},
            {"disable_vblank", graphics.disable_vblank},
            {"fps_limit", graphics.fps_limit},
            {"present_mode", graphics.present_mode},
            {"fsr3", graphics.upscaler == "fsr3"},
            {"fsr3_sharpness", graphics.fsr3_sharpness},
            {"fsr3_fg", graphics.frame_gen != "off"},
            {"fsr3_fg_of_half", graphics.fsr3_fg_of_half},
            {"upscaler", graphics.upscaler},
            {"smaa_preset", graphics.smaa_preset},
            {"frame_gen", graphics.frame_gen},
            {"dlss_preset", graphics.dlss_preset},
            {"dlss_rcas", graphics.dlss_rcas},
            {"fsr4_variant", graphics.fsr4_variant},
            {"fsr4_rcas", graphics.fsr4_rcas},
            {"xefg_hudless", graphics.xefg_hudless},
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
            {"button_glyphs", controls.button_glyphs},
            {"key_bindings", bindings_json}
        };

        j["audio"] = {
            {"volume", audio.volume}
        };

        j["experimental"] = {
            {"occlude_all", experimental.occlude_all},
            {"red_zone", experimental.red_zone_mode},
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
            {"close_on_game_exit", launcher.close_on_game_exit},
            {"intel_warning_accepted", launcher.intel_warning_accepted},
            {"default_patches_seeded", launcher.default_patches_seeded},
            {"disable_trophy_popup", launcher.disable_trophy_popup}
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
