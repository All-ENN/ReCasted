#include "ui.h"
#include "ui_theme.h"
#include "ui_widgets.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <iomanip>
#include <sstream>
#include <string>

namespace rc {

void LauncherUI::RenderManualEditTab() {
    // 1. Applied Game File & Engine Modifications List
    rc::ui::BeginSectionPanel("AppliedFilesPanel", "ACTIVE CONFIGURATION & MODIFICATION TARGETS",
        "Overview of all active engine features, current values, and which game file or launch parameter they modify:");

    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(8.0f * scale_, 2.0f * scale_));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f * scale_, 2.0f * scale_));
    if (ImGui::BeginTable("ActiveSettingsTable", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Feature / Setting", ImGuiTableColumnFlags_WidthFixed, 175.0f * scale_);
        ImGui::TableSetupColumn("Active Value", ImGuiTableColumnFlags_WidthFixed, 195.0f * scale_);
        ImGui::TableSetupColumn("Target Location", ImGuiTableColumnFlags_WidthFixed, 155.0f * scale_);
        ImGui::TableSetupColumn("Applied Rule / Parameter", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();

        auto Row = [this](const char* feat, const char* val, const char* target_file, bool is_file, const char* rule) {
            ImGui::TableNextRow(0, 18.0f * scale_);
            if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);

            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(feat);

            ImGui::TableSetColumnIndex(1);
            ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextPrimary());
            ImGui::TextUnformatted(val);
            ImGui::PopStyleColor();

            ImGui::TableSetColumnIndex(2);
            if (is_file) {
                ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorCyan());
                ImGui::Text("[FILE] %s", target_file);
                ImGui::PopStyleColor();
            } else {
                ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextSecondary());
                ImGui::TextUnformatted(target_file);
                ImGui::PopStyleColor();
            }

            ImGui::TableSetColumnIndex(3);
            ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorGreen());
            ImGui::TextWrapped("%s", rule);
            ImGui::PopStyleColor();

            if (LauncherFonts::Small) ImGui::PopFont();
        };

        const ActiveResolutionInfo res_info = GetActiveResolutionInfo();
        const char* aspect_str = "16:9";
        if (res_info.aspect == AspectMode::Aspect16_10) aspect_str = "16:10";
        else if (res_info.aspect == AspectMode::Ultrawide) aspect_str = "Ultrawide";

        // 1. Frame Rate Target
        const int active_fps = GetActiveFpsTarget();
        if (active_fps >= 90) {
            std::string fps_val = std::to_string(active_fps) + " FPS (High-FPS Patch)";
            std::string fps_rule = "Game.Force60FPS = true | fps_target.toml (" + std::to_string(active_fps) + " FPS)";
            Row("Frame Rate Target", fps_val.c_str(), "fps_target.toml", true, fps_rule.c_str());
        } else {
            Row("Frame Rate Target",
                config_.graphics.force_60fps ? "60 FPS (Forced Unlocked)" : "30 FPS (PS4 Base Capped)",
                "pkg_settings.set", true,
                config_.graphics.force_60fps ? "Game.Force60FPS = true" : "Game.Force60FPS = false");
        }

        // 2. Motion Blur
        Row("Motion Blur",
            config_.graphics.motion_blur ? "Enabled" : "Disabled",
            "pkg_settings.set", true,
            config_.graphics.motion_blur ? "MotionBlurEnable = true" : "MotionBlurEnable = false");

        // 3. PS4 Hardware Target (Neo Mode)
        const bool is_neo = res_info.is_neo || (config_.graphics.resolution_mode == "1440p_neo");
        Row("PS4 Hardware Target",
            is_neo ? "PS4 Pro (Neo) - 1440p Native" : "PS4 Base Model",
            "Environment Variable", false,
            is_neo ? "RC_NEO_MODE=1" : "(Base PS4: RC_NEO_MODE=0)");

        // 4. Direct Memory Budget
        std::string dmem_val = std::to_string(config_.graphics.direct_memory_gb) + " GiB (" +
                               std::to_string(config_.graphics.direct_memory_gb * 1024) + " MiB)";
        std::string dmem_rule = "RC_DMEM_MB=" + std::to_string(config_.graphics.direct_memory_gb * 1024);
        Row("Direct Memory Budget", dmem_val.c_str(), "Environment Variable", false, dmem_rule.c_str());

        // 5. Allocation Limits
        int sysmem_mb = 4608;
        int xmem_gpu_mb = 1165;
        FilePatcher::ComputePkgMemoryLimits(
            config_.graphics.direct_memory_gb,
            config_.graphics.unlock_alloc_limits,
            sysmem_mb,
            xmem_gpu_mb);
        std::string alloc_rule = "SystemMemorySize=" + std::to_string(sysmem_mb) +
                                 " MB, EnforceLimits=" + (config_.graphics.unlock_alloc_limits ? "false" : "true") +
                                 ", XMemGpu=" + std::to_string(xmem_gpu_mb) + " MB";
        Row("Allocation Limits",
            config_.graphics.unlock_alloc_limits ? "Unlocked (High-Res / Ultrawide)" : "Standard (PS4 Base Caps)",
            "pkg_settings.set", true,
            alloc_rule.c_str());

        // 6. Output Resolution (Swapchain)
        std::string out_val = std::to_string(res_info.output_w) + "x" + std::to_string(res_info.output_h) +
                              " (" + aspect_str + ")";
        std::string out_target = res_info.uses_patch ? "resolution.toml" : "Environment Variable";
        std::string out_rule = "RC_INTERNAL_WIDTH=" + std::to_string(config_.graphics.internal_width) +
                               ", RC_INTERNAL_HEIGHT=" + std::to_string(config_.graphics.internal_height);
        if (res_info.uses_patch) {
            out_rule += " | output_width=" + std::to_string(res_info.output_w) +
                        ", output_height=" + std::to_string(res_info.output_h);
        } else if (is_neo) {
            out_rule += " | RC_NEO_MODE=1 (4K Swapchain)";
        }
        Row("Output Resolution (Swapchain)", out_val.c_str(), out_target.c_str(), res_info.uses_patch, out_rule.c_str());

        // 7. 3D Render Target
        std::string ren_val = std::to_string(res_info.render_w) + "x" + std::to_string(res_info.render_h);
        if (is_neo) {
            ren_val += " (PS4 Pro 1440p)";
        } else if (res_info.render_w == res_info.output_w && res_info.render_h == res_info.output_h) {
            ren_val += " (Native)";
        } else if (res_info.uses_patch) {
            ren_val += " (" + res_info.upscale_tier + ")";
        }
        const char* ren_target = res_info.uses_patch ? "resolution.toml" : (is_neo ? "Environment Variable" : "Engine Default");
        std::string ren_rule = "(Native: matches output resolution)";
        if (res_info.uses_patch) {
            ren_rule = "render_width=" + std::to_string(res_info.render_w) +
                       ", render_height=" + std::to_string(res_info.render_h);
        } else if (is_neo) {
            ren_rule = "RC_NEO_MODE=1 (2560x1440 -> 3840x2160)";
        }
        Row("3D Render Target", ren_val.c_str(), ren_target, res_info.uses_patch, ren_rule.c_str());

        // 8. Aspect Patch
        const bool a16_10_active = config_.graphics.use_binary_patches &&
                                   active_patch_filenames_.count("aspect_16_10.toml") > 0;
        const bool uw_active = config_.graphics.use_binary_patches &&
                               active_patch_filenames_.count("ultrawide.toml") > 0;
        const char* aspect_patch_val = "None";
        const char* aspect_patch_target = "Engine Default";
        bool aspect_patch_is_file = false;
        const char* aspect_patch_rule = "(Standard 16:9 aspect ratio)";
        if (a16_10_active) {
            aspect_patch_val = "16:10 (aspect_16_10.toml)";
            aspect_patch_target = "aspect_16_10.toml";
            aspect_patch_is_file = true;
            aspect_patch_rule = "letterbox_bypass, aspect_clamp_bypass, Bink fit";
        } else if (uw_active) {
            aspect_patch_val = "Ultrawide (ultrawide.toml)";
            aspect_patch_target = "ultrawide.toml";
            aspect_patch_is_file = true;
            aspect_patch_rule = "Hor+ FOV, letterbox/aspect bypass, Bink fit";
        }
        Row("Aspect Patch", aspect_patch_val, aspect_patch_target, aspect_patch_is_file, aspect_patch_rule);

        // 8. Bloom Post-Process
        Row("Bloom Effect",
            config_.graphics.disable_bloom ? "Disabled (-no_bloom)" : "Enabled (Default)",
            "commandline.txt", true,
            config_.graphics.disable_bloom ? "-no_bloom" : "(Engine default bloom enabled)");

        // 9. Texture Streaming
        Row("Texture Streaming",
            config_.graphics.cap_texture_streaming ? "Capped (<=4GB VRAM)" : "Dynamic Streaming (Default)",
            "commandline.txt", true,
            config_.graphics.cap_texture_streaming ? "-disable_texture_streaming" : "(Engine default dynamic streaming)");

        // 10. Skip Intro
        Row("Skip Intro",
            config_.graphics.skip_intro ? "Skipped (#-legal)" : "Enabled (-legal)",
            "commandline.txt", true,
            config_.graphics.skip_intro ? "#-legal" : "-legal");

        // 11. Binary Patches
        Row("Game Patches",
            config_.graphics.use_binary_patches ? "Enabled (TOML Engine)" : "Disabled (--no-patches)",
            "Launch Parameter", false,
            config_.graphics.use_binary_patches ? "--patches patches" : "--no-patches");

        // 12. Fullscreen Display
        Row("Display Mode",
            config_.graphics.fullscreen ? "Exclusive Fullscreen" : "Windowed",
            "Environment Variable", false,
            config_.graphics.fullscreen ? "RC_FULLSCREEN=1" : "(Default windowed: 0)");

        // 12b. HDR Output
        Row("HDR Output",
            config_.graphics.hdr ? "Enabled (HDR10)" : "Disabled (Default)",
            "Environment Variable", false,
            config_.graphics.hdr ? "RC_HDR=1" : "(Default disabled: 0)");

        // 13. Window Dimensions
        std::string win_val = std::to_string(config_.graphics.window_width) + "x" + std::to_string(config_.graphics.window_height);
        std::string win_rule = "RC_WINDOW_WIDTH=" + std::to_string(config_.graphics.window_width) + ", RC_WINDOW_HEIGHT=" + std::to_string(config_.graphics.window_height);
        Row("Window Dimensions", win_val.c_str(), "Environment Variable", false, win_rule.c_str());

        // 14. Mouse Look Controls
        std::ostringstream sens_ss;
        sens_ss << std::fixed << std::setprecision(2) << config_.controls.mouse_sensitivity;
        std::string mouse_val = config_.controls.mouse_look
            ? (std::string(config_.controls.mouse_raw ? "Raw 1:1" : "Stick Emu") + " (Sens: " + sens_ss.str() + "x)")
            : "Disabled";
        std::string mouse_rule = config_.controls.mouse_look
            ? (std::string("RC_MOUSE_LOOK=1, RC_MOUSE_RAW=") + (config_.controls.mouse_raw ? "1" : "0") +
               ", RC_MOUSE_SENSITIVITY=" + sens_ss.str())
            : "RC_MOUSE_LOOK=0";
        Row("Mouse Look", mouse_val.c_str(), "Environment Variable", false, mouse_rule.c_str());

        // 15. Button Prompts (Glyphs)
        const char* glyph_val = "PlayStation (Default)";
        const char* glyph_rule = "(Default: ps4)";
        if (config_.controls.button_glyphs == "xbox") {
            glyph_val = "Xbox";
            glyph_rule = "RC_GLYPHS=xbox";
        } else if (config_.controls.button_glyphs == "kbm") {
            glyph_val = "Keyboard & Mouse";
            glyph_rule = "RC_GLYPHS=kbm";
        }
        Row("Button Prompts", glyph_val, "Environment Variable", false, glyph_rule);

        // 16. Game Language
        const char* lang_name = GetLanguageDisplayName(config_.language);
        std::string lang_rule = "RC_LANGUAGE=" + std::to_string(config_.language);
        Row("Game Language", lang_name, "Environment Variable", false, lang_rule.c_str());

        // 17. Experimental Occlusion Freeze
        Row("Occlusion Queries",
            config_.experimental.occlude_all ? "Disabled (Force Occlude All)" : "Hardware Queries (Default)",
            "Environment Variable", false,
            config_.experimental.occlude_all ? "RC_OCCLUDE_ALL=1" : "(Default: real queries)");

        // 18. Experimental Red Zone AOT
        const char* rz_val = "Off (Default, Fastest)";
        const char* rz_rule = "(Default disabled: 0)";
        if (config_.experimental.red_zone_mode == "frame") {
            rz_val = "Frame + Fallback (Intel 11th+ Gen)";
            rz_rule = "RC_RED_ZONE=frame";
        } else if (config_.experimental.red_zone_mode == "legacy") {
            rz_val = "Legacy Only (Fallback)";
            rz_rule = "RC_RED_ZONE=legacy";
        }
        Row("Red Zone Protection", rz_val, "Environment Variable", false, rz_rule);

        // 19. Experimental Synchronous Linear Readbacks
        Row("Synchronous Readbacks",
            config_.experimental.sync_readbacks ? "Active (RC_READBACK_LINEAR_ASYNC=0)" : "Disabled (Default Async, Fast)",
            "Environment Variable", false,
            config_.experimental.sync_readbacks ? "RC_READBACK_LINEAR_ASYNC=0" : "(Default async: 1)");

        // 20. VBLANK Pacing
        Row("VBLANK Pacing",
            config_.graphics.disable_vblank ? "Disabled (Event-driven PC frametime)" : "Enabled (60 Hz)",
            "Environment Variable", false,
            config_.graphics.disable_vblank ? "RC_VBLANK_HZ=0" : "(Default: 60)");

        // 21. FPS Limit
        std::string fps_lim_val = (config_.graphics.fps_limit > 0)
            ? (std::to_string(config_.graphics.fps_limit) + " FPS")
            : "Uncapped";
        std::string fps_lim_rule = "RC_FPS_LIMIT=" + std::to_string(config_.graphics.fps_limit > 0 ? config_.graphics.fps_limit : 0);
        Row("FPS Limit", fps_lim_val.c_str(), "Environment Variable", false, fps_lim_rule.c_str());

        // 22. Present Mode
        const char* pm_val = "Mailbox (Low-Latency V-Sync, Default)";
        const char* pm_rule = "(Default: Mailbox)";
        if (config_.graphics.present_mode == "Fifo") {
            pm_val = "Fifo (Strict V-Sync)";
            pm_rule = "RC_PRESENT_MODE=Fifo";
        } else if (config_.graphics.present_mode == "Immediate") {
            pm_val = "Immediate (No V-Sync / Uncapped)";
            pm_rule = "RC_PRESENT_MODE=Immediate";
        }
        Row("Present Mode", pm_val, "Environment Variable", false, pm_rule);

        // 23. Anti-Aliasing / Upscaler & Frame Generation
        const int sharp = std::clamp(config_.graphics.fsr3_sharpness, 0, 100);
        const std::string up_label = GetUpscalerPipelineLabel(true, false);
        const bool has_sr_manual =
            (config_.graphics.upscaler == "fsr3" || config_.graphics.upscaler == "dlss" ||
             config_.graphics.upscaler == "fsr4" || config_.graphics.upscaler == "xess");
        std::string sr_val;
        std::string sr_rule;
        if (config_.graphics.upscaler == "aa_off") {
            sr_val = "Off (No Anti-Aliasing)";
            sr_rule = "aa_mode.toml (active), RC_SMAA=0";
        } else if (config_.graphics.upscaler == "smaa") {
            sr_val = up_label;
            sr_rule = "aa_mode.toml (active), RC_SMAA=1, RC_SMAA_PRESET=" + config_.graphics.smaa_preset;
        } else if (config_.graphics.upscaler == "off") {
            sr_val = "Engine TAA / IGTI (Built-in)";
            sr_rule = "(Default engine AA, aa_mode.toml off)";
        } else {
            sr_val = up_label + " (RCAS: " + std::to_string(sharp) + "%)";
            sr_rule = (config_.graphics.upscaler == "fsr3")
                ? ("RC_FSR3=1, RC_FSR3_SHARPNESS=" + std::to_string(sharp))
                : ("RC_UPSCALER_PLUGIN=librc_upscaler_" + config_.graphics.upscaler);
        }
        Row("Anti-Aliasing / Upscaler", sr_val.c_str(), "Environment / Patch",
            config_.graphics.upscaler == "aa_off" || config_.graphics.upscaler == "smaa",
            sr_rule.c_str());

        // 23b. Frame Generation
        std::string fg_val = "Disabled";
        std::string fg_rule = "(Default disabled: 0)";
        if (has_sr_manual && config_.graphics.frame_gen != "off") {
            if (config_.graphics.frame_gen == "fsr3") {
                fg_val = config_.graphics.fsr3_fg_of_half ? "FSR 3.1.4 FG (Half-Res OF)" : "FSR 3.1.4 FG (Full-Res OF)";
                fg_rule = config_.graphics.fsr3_fg_of_half ? "RC_FSR3_FG=1, RC_FSR3_FG_OF_HALF=1" : "RC_FSR3_FG=1";
            } else if (config_.graphics.frame_gen == "xefg") {
                fg_val = "Intel XeFG 1.3 (2x)";
                fg_rule = "RC_FSR3_FG=1, RC_FG_PLUGIN=librc_upscaler_xefg";
            } else if (config_.graphics.frame_gen == "dlssg") {
                fg_val = "NVIDIA DLSS-G (2x Experimental)";
                fg_rule = "RC_DLSS_FG=1";
            }
        }
        Row("Frame Generation", fg_val.c_str(), "Environment Variable", false, fg_rule.c_str());

        // 24. Async Vulkan Backend
        Row("Async Vulkan Backend",
            config_.graphics.vk_backend ? "Enabled (VkBackend Worker)" : "Disabled (Default Sync)",
            "Environment Variable", false,
            config_.graphics.vk_backend ? "RC_VK_BACKEND=1" : "(Default disabled: 0)");

        // 25. Async CP-Cache Pipeline
        Row("Async CP-Cache Pipeline",
            config_.graphics.cp_async ? "Enabled (CacheWorker Thread)" : "Disabled (Default Sync)",
            "Environment Variable", false,
            config_.graphics.cp_async ? "RC_CP_ASYNC=1" : "(Default disabled: 0)");

        // 26. Startup Shader Precompilation
        Row("Startup Precompilation",
            config_.graphics.precompile_shaders ? "Enabled (Default)" : "Disabled",
            "Environment Variable", false,
            config_.graphics.precompile_shaders
                ? (config_.graphics.rebuild_shader_cache_once ? "RC_PRECOMPILE=1, RC_PRECOMPILE_FORCE=1 (Next Play)" : "(Default enabled: 1)")
                : "RC_PRECOMPILE=0");

        // 27. Async Shader Compilation
        Row("Async Shader Compilation",
            config_.graphics.async_shaders ? "Enabled (Default Background)" : "Disabled (Sync Compile)",
            "Environment Variable", false,
            config_.graphics.async_shaders ? "(Default enabled: 1)" : "RC_ASYNC_SHADERS=0");

        // 28. Master Audio Volume
        std::string vol_val = std::to_string(config_.audio.volume) + "%";
        std::string vol_rule = "RC_AUDIO_VOLUME=" + std::to_string(config_.audio.volume);
        Row("Master Audio Volume", vol_val.c_str(), "Environment Variable", false, vol_rule.c_str());

        // 29. Trophy Notifications
        Row("Trophy Notifications",
            config_.launcher.disable_trophy_popup ? "Disabled (Silent Logging)" : "Enabled (Default Popup + Sound)",
            "Environment Variable", false,
            config_.launcher.disable_trophy_popup ? "RC_NO_TROPHY_POPUP=1" : "(Default enabled: 0)");

        ImGui::EndTable();
    }
    ImGui::PopStyleVar(2);

    rc::ui::EndSectionPanel();

    ImGui::Dummy(ImVec2(0, 10.0f * scale_));

    // 2. Launch Command Line (Editable)
    rc::ui::BeginSectionPanel("CmdEditPanel", "LAUNCH COMMAND LINE (EDITABLE)", nullptr);

    // Section Action Bar: Copy Command + Reset to Generated Button
    ImGui::BeginGroup();
    if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);

    if (config_.manual_override.enabled) {
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorWarn());
        ImGui::TextUnformatted("[!] CUSTOM COMMAND LINE ACTIVE (Manual edit mode - engine settings auto-sync paused)");
        ImGui::PopStyleColor();
    } else {
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorGreen());
        ImGui::TextUnformatted("[OK] COMMAND LINE SYNCHRONIZED (Generated automatically from current Settings)");
        ImGui::PopStyleColor();
    }

    ImGui::SameLine();
    float copy_w = 110.0f * scale_;
    float reset_w = 150.0f * scale_;
    float btn_h = 26.0f * scale_;
    float btn_spacing = 8.0f * scale_;
    float total_btns_w = copy_w + btn_spacing + reset_w;
    float avail = ImGui::GetContentRegionAvail().x;
    if (avail > total_btns_w) {
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (avail - total_btns_w));
    }

    if (copy_feedback_timer_ > 0.0f) {
        ImGui::PushStyleColor(ImGuiCol_Button, UITheme::ColorGreen());
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(0, 0, 0, 255));
        ImGui::Button("Copied!", ImVec2(copy_w, btn_h));
        ImGui::PopStyleColor(2);
    } else {
        if (ImGui::Button("Copy Command", ImVec2(copy_w, btn_h))) {
            SDL_SetClipboardText(manual_command_buf_);
            copy_feedback_timer_ = 2.0f;
        }
    }

    ImGui::SameLine(0, btn_spacing);
    if (ImGui::Button("Reset to Generated", ImVec2(reset_w, btn_h))) {
        config_.manual_override.enabled = false;
        config_.manual_override.custom_command.clear();
        UpdateManualCommandFromConfig();
        SaveConfig();
        process_manager_.AppendLog("[" + GetCurrentTimeString() + "] [Launcher] Manual override reset: restored auto-generated command line.");
    }

    if (LauncherFonts::Small) ImGui::PopFont();
    ImGui::EndGroup();

    ImGui::Dummy(ImVec2(0, 4.0f * scale_));

    if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
    ImGui::TextUnformatted("Directly customize the process execution string. You can append custom engine flags or imports:");
    ImGui::PopStyleColor();
    if (LauncherFonts::Small) ImGui::PopFont();

    ImGui::Dummy(ImVec2(0, 6.0f * scale_));

    // Proportional multiline input
    float input_h = 64.0f * scale_;

    ImGui::PushStyleColor(ImGuiCol_FrameBg, UITheme::BgConsole());
    ImGui::PushStyleColor(ImGuiCol_Border, UITheme::BorderBright());
    if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
    if (ImGui::InputTextMultiline("##ManualCmd", manual_command_buf_, sizeof(manual_command_buf_), ImVec2(-1.0f, input_h))) {
#if defined(_WIN32)
        bool is_win = true;
#else
        bool is_win = false;
#endif
        std::string generated = ProcessManager::GenerateCommandLine(config_, is_win, true);
        if (std::string(manual_command_buf_) != generated) {
            if (!config_.manual_override.enabled) {
                config_.manual_override.enabled = true;
                process_manager_.AppendLog("[" + GetCurrentTimeString() + "] [Launcher] Manual edit: launch command line customized by user.");
            }
            config_.manual_override.custom_command = manual_command_buf_;
        } else {
            config_.manual_override.enabled = false;
            config_.manual_override.custom_command.clear();
        }
        SaveConfig();
    }
    if (LauncherFonts::Small) ImGui::PopFont();
    ImGui::PopStyleColor(2);

    rc::ui::EndSectionPanel();
}

} // namespace rc
