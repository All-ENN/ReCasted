#include "ui.h"
#include "ui_theme.h"
#include "ui_widgets.h"
#include <imgui.h>
#include <string>
#include <vector>

namespace rc {

namespace {

struct OutputResOption {
    int w;
    int h;
    const char* label;
};

struct RenderTierDef {
    const char* id;
    const char* prefix;
};

std::vector<OutputResOption> GetOutputOptionsForAspect(AspectMode aspect) {
    switch (aspect) {
        case AspectMode::Aspect16_10:
            return {
                {1280, 800,  "1280x800 (Steam Deck)"},
                {1440, 900,  "1440x900"},
                {1680, 1050, "1680x1050"},
                {1920, 1200, "1920x1200"},
                {2560, 1600, "2560x1600"}
            };
        case AspectMode::Ultrawide:
            return {
                {2560, 1080, "2560x1080 (21:9)"},
                {3440, 1440, "3440x1440 (21:9)"},
                {5120, 2160, "5120x2160 (21:9 5K2K)"},
                {3840, 1440, "3840x1440 (24:10)"},
                {3840, 1600, "3840x1600 (24:10)"},
                {3840, 1080, "3840x1080 (32:9)"},
                {5120, 1440, "5120x1440 (32:9)"},
                {7680, 2160, "7680x2160 (32:9 Dual 4K)"}
            };
        case AspectMode::Aspect16_9:
        default:
            return {
                {1280, 720,  "1280x720 (720p)"},
                {1360, 768,  "1360x768 (768p)"},
                {1600, 900,  "1600x900 (900p)"},
                {1920, 1080, "1920x1080 (1080p)"},
                {2560, 1440, "2560x1440 (1440p)"},
                {3840, 2160, "3840x2160 (4K)"},
                {7680, 4320, "7680x4320 (8K, Experimental)"}
            };
    }
}

int FindOutputOptionIndex(const std::vector<OutputResOption>& opts, int w, int h) {
    for (int i = 0; i < static_cast<int>(opts.size()); ++i) {
        if (opts[i].w == w && opts[i].h == h) return i;
    }
    for (int i = 0; i < static_cast<int>(opts.size()); ++i) {
        if (h <= opts[i].h) return i;
    }
    return opts.empty() ? 0 : static_cast<int>(opts.size()) - 1;
}

bool IsStandardScaledTier(const std::string& tier) {
    return tier == "native" || tier == "ultra_quality" || tier == "quality" ||
           tier == "balanced" || tier == "performance";
}

} // namespace

void LauncherUI::RenderSettingsTab() {
    rc::ui::SetWidgetScale(scale_);

    bool changed = false;
    bool file_changed = false;

    if (ShouldShowIntelWarning()) {
        if (config_.experimental.red_zone_mode == "off") {
            rc::ui::DrawCalloutBanner(
                "IntelWarningBanner",
                "Intel CPU on Windows detected",
                "Red Zone Protection is currently Off. On 11th+ Gen Intel CPUs this can cause crashes or exploded geometry — set Protection Mode to \"Frame + Fallback\" in Intel Red Zone Protection below.",
                UITheme::BgRedAlert(),
                UITheme::ColorRed(),
                UITheme::ColorRed());
        } else {
            rc::ui::DrawCalloutBanner(
                "IntelWarningBanner",
                "Intel CPU on Windows — Protection Active",
                "Red Zone Protection is enabled below. If crashes persist, try \"Legacy Only\" — and if 3D models stretch or explode, also enable a \"[Legacy]\" CPU Skinning Fix in the Patches tab.",
                UITheme::BgCyanTint(),
                UITheme::BorderActive(),
                UITheme::ColorCyan());
        }
        ImGui::Dummy(ImVec2(0, 10.0f * scale_));
    }

    // 1. DISPLAY
    rc::ui::BeginSectionPanel("DisplayUpscalingPanel", "DISPLAY", nullptr);
    ActiveResolutionInfo res = GetActiveResolutionInfo();

    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(8.0f * scale_, 6.0f * scale_));
    if (ImGui::BeginTable("DisplayUpscalingGrid", 2, ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableSetupColumn("col0", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("col1", ImGuiTableColumnFlags_WidthStretch);

        // --- ROW 1: Aspect Ratio & Output Resolution ---
        ImGui::TableNextRow(0, 0.0f);

        ImGui::TableSetColumnIndex(0);
        {
            const char* aspect_labels[] = {
                "16:9 (Standard)",
                "16:10 (Steam Deck / Handheld)",
                "21:9 / 32:9 (Ultrawide)"
            };
            int aspect_idx = 0;
            if (res.aspect == AspectMode::Aspect16_10) aspect_idx = 1;
            else if (res.aspect == AspectMode::Ultrawide) aspect_idx = 2;
            const int prev_aspect_idx = aspect_idx;

            bool aspect_changed = false;
            rc::ui::RenderSettingRowDropdown(
                "Aspect Ratio",
                "Matches the shape of your display.",
                "##AspectRatio", &aspect_idx, aspect_labels, 3, &aspect_changed);
            if (aspect_changed && aspect_idx != prev_aspect_idx) {
                const std::string keep_tier = IsStandardScaledTier(res.upscale_tier)
                    ? res.upscale_tier
                    : std::string("native");
                if (aspect_idx == 1) {
                    ApplyDisplayResolution(AspectMode::Aspect16_10, 1280, 800, keep_tier);
                } else if (aspect_idx == 2) {
                    ApplyDisplayResolution(AspectMode::Ultrawide, 3440, 1440, keep_tier);
                } else {
                    ApplyDisplayResolution(AspectMode::Aspect16_9, 1920, 1080, keep_tier);
                }
                res = GetActiveResolutionInfo();
                changed = true;
                file_changed = true;
            }
        }

        ImGui::TableSetColumnIndex(1);
        {
            const auto out_opts = GetOutputOptionsForAspect(res.aspect);
            std::vector<const char*> out_labels;
            out_labels.reserve(out_opts.size());
            for (const auto& opt : out_opts) out_labels.push_back(opt.label);

            int out_idx = FindOutputOptionIndex(out_opts, res.output_w, res.output_h);
            bool out_changed = false;
            rc::ui::RenderSettingRowDropdown(
                "Output Resolution",
                "Target resolution for final image, menus, and HUD.",
                "##OutputResolution", &out_idx, out_labels.data(), static_cast<int>(out_labels.size()), &out_changed);
            if (out_changed && out_idx >= 0 && out_idx < static_cast<int>(out_opts.size())) {
                const auto& chosen = out_opts[out_idx];
                if (res.upscale_tier == "custom") {
                    const int cw = (res.render_w > 0) ? res.render_w : chosen.w;
                    const int ch = (res.render_h > 0) ? res.render_h : chosen.h;
                    ApplyDisplayResolution(res.aspect, chosen.w, chosen.h, "custom", cw, ch);
                } else {
                    const std::string keep_tier = IsStandardScaledTier(res.upscale_tier)
                        ? res.upscale_tier
                        : std::string("native");
                    ApplyDisplayResolution(res.aspect, chosen.w, chosen.h, keep_tier);
                }
                res = GetActiveResolutionInfo();
                changed = true;
                file_changed = true;
            }
        }

        // --- ROW 2: Render Quality (Upscaling) & FidelityFX FSR 3.1.4 ---
        ImGui::TableNextRow(0, 0.0f);

        ImGui::TableSetColumnIndex(0);
        {
            static const RenderTierDef kRenderTiers[] = {
                {"native",        "Native (100% - "},
                {"ultra_quality", "Ultra Quality (77% - "},
                {"quality",       "Quality (67% - "},
                {"balanced",      "Balanced (59% - "},
                {"performance",   "Performance (50% - "},
                {"custom",        "Custom Render Size"}
            };
            constexpr int kTierCount = static_cast<int>(sizeof(kRenderTiers) / sizeof(kRenderTiers[0]));

            std::vector<std::string> tier_label_storage;
            std::vector<const char*> tier_labels;
            tier_label_storage.reserve(kTierCount);
            tier_labels.reserve(kTierCount);

            int tier_idx = 0;
            for (int i = 0; i < kTierCount; ++i) {
                if (std::string(kRenderTiers[i].id) == "custom") {
                    tier_label_storage.emplace_back(kRenderTiers[i].prefix);
                } else {
                    const auto scaled = ComputeScaledRenderSize(res.output_w, res.output_h, kRenderTiers[i].id);
                    tier_label_storage.push_back(
                        std::string(kRenderTiers[i].prefix) +
                        std::to_string(scaled.first) + "x" + std::to_string(scaled.second) + ")");
                }
                tier_labels.push_back(tier_label_storage.back().c_str());

                if (res.upscale_tier == kRenderTiers[i].id) {
                    tier_idx = i;
                }
            }
            if (res.upscale_tier == "1440p_neo") {
                tier_idx = 2; // Map legacy PS4 Pro Neo tier to Quality (67%)
            }

            bool tier_changed = false;
            rc::ui::RenderSettingRowDropdown(
                "Render Quality",
                "3D render resolution before upscaling to Output Resolution.",
                "##RenderQuality", &tier_idx, tier_labels.data(), kTierCount, &tier_changed);
            if (tier_changed && tier_idx >= 0 && tier_idx < kTierCount) {
                const std::string chosen_tier = kRenderTiers[tier_idx].id;
                if (chosen_tier == "custom") {
                    const int cw = (res.render_w > 0) ? res.render_w : res.output_w;
                    const int ch = (res.render_h > 0) ? res.render_h : res.output_h;
                    ApplyDisplayResolution(res.aspect, res.output_w, res.output_h, "custom", cw, ch);
                } else {
                    ApplyDisplayResolution(res.aspect, res.output_w, res.output_h, chosen_tier);
                }
                res = GetActiveResolutionInfo();
                changed = true;
                file_changed = true;
            }
        }

        ImGui::TableSetColumnIndex(1);
        rc::ui::RenderSettingRowCheckbox(
            "Fullscreen",
            "Display the game across your entire screen.",
            "##FullscreenMode", &config_.graphics.fullscreen, nullptr, &changed);

        // --- CONDITIONAL ROW: Custom Render Size ---
        if (res.upscale_tier == "custom") {
            ImGui::TableNextRow(0, 0.0f);
            ImGui::TableSetColumnIndex(0);
            {
                int rw = (config_.graphics.render_width > 0) ? config_.graphics.render_width : res.render_w;
                int rh = (config_.graphics.render_height > 0) ? config_.graphics.render_height : res.render_h;
                bool custom_changed = false;
                rc::ui::RenderSettingRowResolution(
                    "Custom Render Size",
                    "Manual 3D render resolution before upscaling to Output Resolution.",
                    "##CustomRenderW", "##CustomRenderH",
                    &rw, &rh, &custom_changed);
                if (custom_changed) {
                    config_.graphics.render_width = rw;
                    config_.graphics.render_height = rh;
                    if (rw >= 160 && rh >= 120) {
                        ApplyDisplayResolution(res.aspect, res.output_w, res.output_h, "custom", rw, rh);
                        res = GetActiveResolutionInfo();
                        changed = true;
                        file_changed = true;
                    }
                }
            }
            ImGui::TableSetColumnIndex(1);
        }

        // --- ROW 4: HDR Output & Conditional Window Size ---
        ImGui::TableNextRow(0, 0.0f);
        ImGui::TableSetColumnIndex(0);
        rc::ui::RenderSettingRowCheckbox(
            "HDR Output (HDR10)",
            "Enables HDR10 (Rec.2020 PQ) output when supported by your display and OS.",
            "##HdrOutput", &config_.graphics.hdr, nullptr, &changed);

        ImGui::TableSetColumnIndex(1);
        if (!config_.graphics.fullscreen) {
            rc::ui::RenderSettingRowResolution(
                "Window Size",
                "Desktop window size when running in windowed mode.",
                "##WinW", "##WinH",
                &config_.graphics.window_width, &config_.graphics.window_height, &changed);
        }

        ImGui::EndTable();
    }
    ImGui::PopStyleVar();

    ImGui::Dummy(ImVec2(0, 6.0f * scale_));

    if (res.patch_fallback) {
        ImGui::Dummy(ImVec2(0, 6.0f * scale_));
        const std::string warn_body =
            res.fallback_reason +
            ". Selected targets (" + std::to_string(res.render_w) + "x" + std::to_string(res.render_h) +
            " -> " + std::to_string(res.output_w) + "x" + std::to_string(res.output_h) +
            ") cannot apply; the game will fall back to stock 1920x1080 until patches/ is updated or Game Patches is enabled.";
        rc::ui::DrawCalloutBanner(
            "ResolutionPatchWarningCallout",
            "Patch Fallback Active: Running at Stock 1920x1080",
            warn_body.c_str(),
            UITheme::BgRedAlert(),
            UITheme::ColorRed(),
            UITheme::ColorRed());
    }

    rc::ui::EndSectionPanel();

    ImGui::Dummy(ImVec2(0, 6.0f * scale_));

    // 2. UPSCALING & FRAME GENERATION
    RefreshUpscalerStatuses(false);
    rc::ui::BeginSectionPanel("UpscalingFgPanel", "UPSCALING & FRAME GENERATION", nullptr);
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(8.0f * scale_, 6.0f * scale_));
    if (ImGui::BeginTable("UpscalingFgGrid", 2, ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableSetupColumn("col0", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("col1", ImGuiTableColumnFlags_WidthStretch);

        const bool has_sr =
            (config_.graphics.upscaler == "fsr3" || config_.graphics.upscaler == "dlss" ||
             config_.graphics.upscaler == "fsr4" || config_.graphics.upscaler == "xess");

        // Row 1: Super Resolution & Frame Generation dropdowns
        ImGui::TableNextRow(0, 0.0f);
        ImGui::TableSetColumnIndex(0);
        {
            const char* sr_labels[] = {
                "Off (No Anti-Aliasing)",
                "SMAA 1x (Built-in)",
                "Engine TAA / IGTI (Built-in)",
                "AMD FSR 3.1.4 (Built-in)",
                "NVIDIA DLSS (Plugin)",
                "AMD FSR 4.1.2 INT8 (Plugin)",
                "Intel XeSS 2.0.2 DP4a (Plugin)"
            };
            const char* sr_keys[] = { "aa_off", "smaa", "off", "fsr3", "dlss", "fsr4", "xess" };
            int sr_idx = 2;
            for (int i = 0; i < 7; ++i) {
                if (config_.graphics.upscaler == sr_keys[i]) sr_idx = i;
            }
            bool sr_changed = false;
            rc::ui::RenderSettingRowDropdown(
                "Super Resolution",
                "Selects anti-aliasing or temporal upscaler backend.",
                "##UpscalerBackend", &sr_idx, sr_labels, 7, &sr_changed);
            if (sr_changed && sr_idx >= 0 && sr_idx < 7) {
                config_.graphics.upscaler = sr_keys[sr_idx];
                config_.graphics.fsr3 = (config_.graphics.upscaler == "fsr3");
                const bool new_has_sr =
                    (config_.graphics.upscaler == "fsr3" || config_.graphics.upscaler == "dlss" ||
                     config_.graphics.upscaler == "fsr4" || config_.graphics.upscaler == "xess");
                if (config_.graphics.upscaler != "dlss" && config_.graphics.frame_gen == "dlssg") {
                    config_.graphics.frame_gen = "off";
                }
                if (!new_has_sr) {
                    config_.graphics.frame_gen = "off";
                }
                config_.graphics.fsr3_fg = (config_.graphics.frame_gen != "off");
                SyncAaModePatch(true);
                changed = true;
            }
        }

        ImGui::TableSetColumnIndex(1);
        {
            const bool fg_locked = !has_sr;
            if (fg_locked) {
                config_.graphics.frame_gen = "off";
                config_.graphics.fsr3_fg = false;
                ImGui::BeginDisabled();
            }
            const char* fg_labels[] = {
                "Off",
                "AMD FSR 3.1.4 FG (2x)",
                "Intel XeFG 1.3 (2x Plugin)"
            };
            const char* fg_keys[] = { "off", "fsr3", "xefg" };
            int fg_idx = 0;
            for (int i = 0; i < 3; ++i) {
                if (config_.graphics.frame_gen == fg_keys[i]) fg_idx = i;
            }
            bool fg_changed = false;
            rc::ui::RenderSettingRowDropdown(
                "Frame Generation",
                "Generates an interpolated frame between real frames for smoother motion.",
                "##FrameGenBackend", &fg_idx, fg_labels, 3, &fg_changed);
            if (fg_changed && fg_idx >= 0 && fg_idx < 3) {
                config_.graphics.frame_gen = fg_keys[fg_idx];
                config_.graphics.fsr3_fg = (config_.graphics.frame_gen != "off");
                changed = true;
            }
            if (fg_locked) ImGui::EndDisabled();
        }

        // Row 2: Shared Sharpness (RCAS) & Contextual Option
        ImGui::TableNextRow(0, 0.0f);
        ImGui::TableSetColumnIndex(0);
        {
            const bool sharp_disabled = !has_sr;
            if (sharp_disabled) ImGui::BeginDisabled();
            rc::ui::RenderSettingRowIntSlider(
                "Sharpness (RCAS)",
                "Unified sharpening for FSR 3.1.4, DLSS, FSR 4.1.2, and XeSS 2.0.2 (0% = Off).",
                "##Fsr3Sharpness", &config_.graphics.fsr3_sharpness, 0, 100, "%", &changed);
            if (sharp_disabled) ImGui::EndDisabled();
        }

        ImGui::TableSetColumnIndex(1);
        if (config_.graphics.upscaler == "smaa") {
            const char* smaa_labels[] = { "Low", "Medium", "High", "Ultra" };
            const char* smaa_keys[] = { "low", "medium", "high", "ultra" };
            int smaa_idx = 2;
            for (int i = 0; i < 4; ++i) {
                if (config_.graphics.smaa_preset == smaa_keys[i]) smaa_idx = i;
            }
            bool smaa_changed = false;
            rc::ui::RenderSettingRowDropdown(
                "SMAA Quality",
                "Edge detection quality for built-in SMAA 1x post-process anti-aliasing.",
                "##SmaaPreset", &smaa_idx, smaa_labels, 4, &smaa_changed);
            if (smaa_changed && smaa_idx >= 0 && smaa_idx < 4) {
                config_.graphics.smaa_preset = smaa_keys[smaa_idx];
                changed = true;
            }
        } else if (config_.graphics.frame_gen == "fsr3") {
            rc::ui::RenderSettingRowCheckbox(
                "Half-Res Optical Flow",
                "Lowers Optical Flow resolution to 50% for better speed on iGPUs & Steam Deck.",
                "##Fsr3FgOfHalf", &config_.graphics.fsr3_fg_of_half, nullptr, &changed);
        } else if (config_.graphics.upscaler == "dlss") {
            const char* p_labels[] = {
                "Driver Default",
                "Preset A (CNN)", "Preset B (CNN)", "Preset C (CNN)", "Preset D (CNN)",
                "Preset E (CNN)", "Preset F (CNN)", "Preset G (Reserved)", "Preset H (Reserved)",
                "Preset I (Reserved)", "Preset J (DLSS 4)", "Preset K (DLSS 4)",
                "Preset L (DLSS 4.5)", "Preset M (DLSS 4.5)"
            };
            const char* p_keys[] = {
                "default", "A", "B", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "M"
            };
            int p_idx = 0;
            for (int i = 0; i < 14; ++i) {
                if (config_.graphics.dlss_preset == p_keys[i]) p_idx = i;
            }
            bool p_changed = false;
            rc::ui::RenderSettingRowDropdown(
                "DLSS Preset",
                "Selects DLSS CNN (A-F), DLSS 4 (J/K), or DLSS 4.5 (L/M) model preset.",
                "##DlssPreset", &p_idx, p_labels, 14, &p_changed);
            if (p_changed && p_idx >= 0 && p_idx < 14) {
                config_.graphics.dlss_preset = p_keys[p_idx];
                changed = true;
            }
        } else if (config_.graphics.upscaler == "fsr4") {
            const char* v_labels[] = { "Auto", "4.1.2 INT8 (RDNA3)", "4.1.2 Lite INT8", "4.1.2 FP8 (RDNA4)" };
            const char* v_keys[] = { "auto", "412_i8", "412_lite_i8", "412_fp8" };
            int v_idx = 0;
            for (int i = 0; i < 4; ++i) {
                if (config_.graphics.fsr4_variant == v_keys[i]) v_idx = i;
            }
            bool v_changed = false;
            rc::ui::RenderSettingRowDropdown(
                "FSR 4.1.2 Variant",
                "Auto chooses the fastest supported model variant for your GPU.",
                "##Fsr4Variant", &v_idx, v_labels, 4, &v_changed);
            if (v_changed && v_idx >= 0 && v_idx < 4) {
                config_.graphics.fsr4_variant = v_keys[v_idx];
                changed = true;
            }
        }

        // Extra row when both FSR3 FG Half-Res OF and DLSS/FSR4 selector are needed simultaneously
        if (config_.graphics.frame_gen == "fsr3" &&
            (config_.graphics.upscaler == "dlss" || config_.graphics.upscaler == "fsr4")) {
            ImGui::TableNextRow(0, 0.0f);
            ImGui::TableSetColumnIndex(0);
            if (config_.graphics.upscaler == "dlss") {
                const char* p_labels[] = {
                    "Driver Default",
                    "Preset A (CNN)", "Preset B (CNN)", "Preset C (CNN)", "Preset D (CNN)",
                    "Preset E (CNN)", "Preset F (CNN)", "Preset G (Reserved)", "Preset H (Reserved)",
                    "Preset I (Reserved)", "Preset J (DLSS 4)", "Preset K (DLSS 4)",
                    "Preset L (DLSS 4.5)", "Preset M (DLSS 4.5)"
                };
                const char* p_keys[] = {
                    "default", "A", "B", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "M"
                };
                int p_idx = 0;
                for (int i = 0; i < 14; ++i) {
                    if (config_.graphics.dlss_preset == p_keys[i]) p_idx = i;
                }
                bool p_changed = false;
                rc::ui::RenderSettingRowDropdown(
                    "DLSS Preset",
                    "Selects DLSS CNN (A-F), DLSS 4 (J/K), or DLSS 4.5 (L/M) model preset.",
                    "##DlssPresetAlt", &p_idx, p_labels, 14, &p_changed);
                if (p_changed && p_idx >= 0 && p_idx < 14) {
                    config_.graphics.dlss_preset = p_keys[p_idx];
                    changed = true;
                }
            } else {
                const char* v_labels[] = { "Auto", "4.1.2 INT8 (RDNA3)", "4.1.2 Lite INT8", "4.1.2 FP8 (RDNA4)" };
                const char* v_keys[] = { "auto", "412_i8", "412_lite_i8", "412_fp8" };
                int v_idx = 0;
                for (int i = 0; i < 4; ++i) {
                    if (config_.graphics.fsr4_variant == v_keys[i]) v_idx = i;
                }
                bool v_changed = false;
                rc::ui::RenderSettingRowDropdown(
                    "FSR 4.1.2 Variant",
                    "Auto chooses the fastest supported model variant for your GPU.",
                    "##Fsr4VariantAlt", &v_idx, v_labels, 4, &v_changed);
                if (v_changed && v_idx >= 0 && v_idx < 4) {
                    config_.graphics.fsr4_variant = v_keys[v_idx];
                    changed = true;
                }
            }
            ImGui::TableSetColumnIndex(1);
        }

        ImGui::EndTable();
    }
    ImGui::PopStyleVar();

    const bool has_sr_active =
        (config_.graphics.upscaler == "fsr3" || config_.graphics.upscaler == "dlss" ||
         config_.graphics.upscaler == "fsr4" || config_.graphics.upscaler == "xess");
    if (!has_sr_active) {
        ImGui::Dummy(ImVec2(0, 6.0f * scale_));
        rc::ui::DrawCalloutBanner(
            "FgRequiresUpscalerCallout",
            "Frame Generation Unavailable",
            "Select a temporal upscaler above (FSR 3.1.4, DLSS, FSR 4.1.2, or XeSS 2.0.2) to unlock Frame Generation.",
            UITheme::BgCardSub(),
            UITheme::ColorOrange(),
            UITheme::ColorOrange());
    }

    std::string aa_patch_reason;
    if (HasAaModePatchFallback(&aa_patch_reason)) {
        ImGui::Dummy(ImVec2(0, 6.0f * scale_));
        rc::ui::DrawCalloutBanner(
            "AaModePatchWarningCallout",
            "AA Disable Patch Inactive",
            aa_patch_reason.c_str(),
            UITheme::BgRedAlert(),
            UITheme::ColorRed(),
            UITheme::ColorRed());
    }

    // Missing-asset quick jump banner
    auto need_setup_banner = [&](const std::string& key, const char* label) {
        if (key == "off" || key == "aa_off" || key == "smaa" || key == "fsr3") return;
        const auto it = upscaler_statuses_.find(key);
        if (it == upscaler_statuses_.end() || !it->second.ready) {
            ImGui::Dummy(ImVec2(0, 6.0f * scale_));
            const std::string msg = std::string(label) + ": " +
                                    (it != upscaler_statuses_.end() ? it->second.detail : "Missing") +
                                    ". Download or import files in the Game Setup tab.";
            rc::ui::DrawCalloutBanner(
                (std::string("Missing_") + key).c_str(),
                "Optional Plugin Files Missing",
                msg.c_str(),
                UITheme::BgCardSub(),
                UITheme::ColorOrange(),
                UITheme::ColorOrange());
            if (ImGui::SmallButton((std::string("Open Game Setup##") + key).c_str())) {
                SetTab(LauncherTab::GameSetup);
            }
        }
    };
    need_setup_banner(config_.graphics.upscaler, config_.graphics.upscaler.c_str());
    need_setup_banner(config_.graphics.frame_gen, config_.graphics.frame_gen.c_str());

    ImGui::Dummy(ImVec2(0, 6.0f * scale_));
    {
        const bool is_native = (res.effective_render_w == res.effective_output_w && res.effective_render_h == res.effective_output_h);
        const std::string callout_title =
            "Active Pipeline: Render " + std::to_string(res.effective_render_w) + "x" + std::to_string(res.effective_render_h) +
            "  -->  Output " + std::to_string(res.effective_output_w) + "x" + std::to_string(res.effective_output_h) +
            "  (" + GetUpscalerPipelineLabel(is_native, false) + ")";
        int sysmem_mb = 4608;
        int xmem_gpu_mb = 1165;
        FilePatcher::ComputePkgMemoryLimits(
            config_.graphics.direct_memory_gb,
            config_.graphics.unlock_alloc_limits,
            sysmem_mb,
            xmem_gpu_mb);
        const std::string callout_body =
            "Memory budget: " + std::to_string(config_.graphics.direct_memory_gb) +
            " GiB (Auto" +
            (config_.graphics.unlock_alloc_limits ? (", XMemGpu " + std::to_string(xmem_gpu_mb) + " MB") : std::string()) +
            "). Lowering Render Quality boosts FPS while keeping menus, HUD, and cutscenes sharp at Output Resolution.";

        rc::ui::DrawCalloutBanner(
            "ResolutionSummaryCallout",
            callout_title.c_str(),
            callout_body.c_str(),
            UITheme::BgCyanTint(),
            UITheme::BorderActive(),
            UITheme::ColorCyan());
    }

    rc::ui::EndSectionPanel();

    ImGui::Dummy(ImVec2(0, 6.0f * scale_));

    // 3. FRAMERATE & SMOOTHNESS
    rc::ui::BeginSectionPanel("FrameratePanel", "FRAMERATE & SMOOTHNESS", nullptr);
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(8.0f * scale_, 6.0f * scale_));
    if (ImGui::BeginTable("FramerateGrid", 2, ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableSetupColumn("col0", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("col1", ImGuiTableColumnFlags_WidthStretch);

        static constexpr int kFpsStops[] = { 30, 60, 90, 120, 144, 240 };
        int target_fps = GetActiveFpsTarget();
        bool fps_target_changed = false;

        ImGui::TableNextRow(0, 0.0f);
        ImGui::TableSetColumnIndex(0);
        rc::ui::RenderSettingRowSteppedIntSlider(
            "Target Framerate",
            "Stepped engine FPS target (30/60/90/120/144/240). Auto-sets FPS Limit & high-FPS patch.",
            "##TargetFramerate", &target_fps, kFpsStops, 6, " FPS", &fps_target_changed);
        if (fps_target_changed) {
            ApplyFpsTarget(target_fps, true);
        }

        ImGui::TableSetColumnIndex(1);
        rc::ui::RenderSettingRowIntSlider(
            "FPS Limit",
            "Caps real framerate (auto-matched to Target Framerate to prevent game speed-ups).",
            "##FpsLimit", &config_.graphics.fps_limit, 0, 240, " FPS", &changed);

        ImGui::TableNextRow(0, 0.0f);
        ImGui::TableSetColumnIndex(0);
        {
            const bool vblank_locked = (GetActiveFpsTarget() >= 90);
            bool vblank_val = vblank_locked ? true : config_.graphics.disable_vblank;
            const char* vblank_desc = vblank_locked
                ? "Auto-enabled for 90-240 FPS targets (unlocks 60 Hz pacing)."
                : "Removes 60 Hz frame pacing lock for event-driven PC timing.";
            if (vblank_locked) ImGui::BeginDisabled();
            rc::ui::RenderSettingRowCheckbox(
                "High-Refresh Pacing",
                vblank_desc,
                "##DisableVblank", &vblank_val, nullptr, &changed);
            if (vblank_locked) {
                ImGui::EndDisabled();
            } else {
                config_.graphics.disable_vblank = vblank_val;
            }
        }

        ImGui::TableSetColumnIndex(1);
        {
            const char* vsync_labels[] = {
                "Low Latency (Mailbox)",
                "Strict V-Sync (Fifo)",
                "Uncapped / No V-Sync (Immediate)"
            };
            const char* vsync_values[] = { "Mailbox", "Fifo", "Immediate" };
            int vsync_idx = 0;
            if (config_.graphics.present_mode == "Fifo") vsync_idx = 1;
            else if (config_.graphics.present_mode == "Immediate") vsync_idx = 2;
            bool vsync_changed = false;
            rc::ui::RenderSettingRowDropdown(
                "V-Sync Mode",
                "Mailbox avoids tearing/lag; Fifo caps to refresh rate; Immediate is uncapped (may tear).",
                "##VsyncMode", &vsync_idx, vsync_labels, 3, &vsync_changed);
            if (vsync_changed && vsync_idx >= 0 && vsync_idx < 3) {
                config_.graphics.present_mode = vsync_values[vsync_idx];
                changed = true;
            }
        }

        ImGui::EndTable();
    }
    ImGui::PopStyleVar();

    if (config_.graphics.frame_gen != "off" && config_.graphics.present_mode == "Fifo") {
        ImGui::Dummy(ImVec2(0, 6.0f * scale_));
        rc::ui::DrawCalloutBanner(
            "Fsr3FgFifoTipCallout",
            "V-Sync Mode: Strict V-Sync (Fifo)",
            "Fifo caps output to your display refresh rate. Low Latency (Mailbox) or Immediate works best with Frame Generation.",
            UITheme::BgCardSub(),
            UITheme::ColorOrange(),
            UITheme::ColorOrange());
    }

    {
        std::string fps_warn;
        std::string fps_file_detail;
        if (HasFpsPatchFallback(&fps_warn)) {
            ImGui::Dummy(ImVec2(0, 6.0f * scale_));
            rc::ui::DrawCalloutBanner(
                "FrameratePatchWarningCallout",
                "High-FPS Target Inactive (Capped to 60 FPS)",
                fps_warn.c_str(),
                UITheme::BgRedAlert(),
                UITheme::ColorRed(),
                UITheme::ColorRed());
        } else if (CheckManagedPatchState("fps_target.toml", &fps_file_detail) != ManagedPatchState::Ready) {
            ImGui::Dummy(ImVec2(0, 6.0f * scale_));
            const std::string body =
                fps_file_detail + ". Target Framerate stops 90-240 FPS will clamp to 60 FPS until patches/fps_target.toml is restored.";
            rc::ui::DrawCalloutBanner(
                "FrameratePatchUnavailableCallout",
                "High-FPS Targets (90-240 FPS) Unavailable",
                body.c_str(),
                UITheme::BgCardSub(),
                UITheme::ColorOrange(),
                UITheme::ColorOrange());
        }
    }

    rc::ui::EndSectionPanel();

    ImGui::Dummy(ImVec2(0, 6.0f * scale_));

    // 3. MULTITHREADED RENDERING
    rc::ui::BeginSectionPanel(
        "MultithreadedRenderPanel",
        "MULTITHREADED RENDERING",
        "Offloads Vulkan command submission and cache tracking to dedicated CPU worker threads. Recommended on 6+ core CPUs for higher FPS; disable either option if unstable.");
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(8.0f * scale_, 6.0f * scale_));
    if (ImGui::BeginTable("MultithreadedRenderGrid", 2, ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableSetupColumn("col0", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("col1", ImGuiTableColumnFlags_WidthStretch);

        ImGui::TableNextRow(0, 0.0f);
        ImGui::TableSetColumnIndex(0);
        rc::ui::RenderSettingRowCheckbox(
            "Multithreaded GPU Worker",
            "Runs Vulkan command submission on a dedicated worker thread for better CPU-bound FPS.",
            "##MtGpuWorker", &config_.graphics.vk_backend, nullptr, &changed);

        ImGui::TableSetColumnIndex(1);
        rc::ui::RenderSettingRowCheckbox(
            "Async Cache Worker",
            "Processes command and texture cache updates on a separate CPU thread to cut stalls.",
            "##AsyncCacheWorker", &config_.graphics.cp_async, nullptr, &changed);

        ImGui::EndTable();
    }
    ImGui::PopStyleVar();

    rc::ui::EndSectionPanel();

    ImGui::Dummy(ImVec2(0, 6.0f * scale_));

    // 4. INTEL RED ZONE PROTECTION
    rc::ui::BeginSectionPanel(
        "RedZonePanel",
        "INTEL RED ZONE PROTECTION",
        "11th+ Gen Intel CPUs on Windows can randomly overwrite PS4 stack data (the \"Red Zone\"), causing crashes or exploded 3D models. Leave this Off on AMD or Linux.");
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(8.0f * scale_, 6.0f * scale_));
    if (ImGui::BeginTable("RedZoneGrid", 2, ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableSetupColumn("col0", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("col1", ImGuiTableColumnFlags_WidthStretch);

        ImGui::TableNextRow(0, 0.0f);
        ImGui::TableSetColumnIndex(0);
        {
            static constexpr const char* kRedZoneIds[] = {"off", "frame", "legacy"};
            static constexpr const char* kRedZoneLabels[] = {
                "Off (Default / AMD & Linux)",
                "Frame + Fallback (Recommended)",
                "Legacy Only"
            };
            int rz_idx = 0;
            if (config_.experimental.red_zone_mode == "frame") rz_idx = 1;
            else if (config_.experimental.red_zone_mode == "legacy") rz_idx = 2;

            bool rz_changed = false;
            rc::ui::RenderSettingRowDropdown(
                "Protection Mode",
                "Auto-enabled to Frame + Fallback on Intel + Windows after accepting the warning.",
                "##RedZoneMode", &rz_idx, kRedZoneLabels, 3, &rz_changed);
            if (rz_changed && rz_idx >= 0 && rz_idx < 3) {
                config_.experimental.red_zone_mode = kRedZoneIds[rz_idx];
                changed = true;
            }
        }

        ImGui::TableSetColumnIndex(1);
        ImGui::BeginGroup();
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextSecondary());
        ImGui::TextWrapped(
            "Use \"Frame + Fallback\" on Intel + Windows. If issues persist, switch to \"Legacy Only\" — and if 3D models stretch or explode (not everyone gets geometry bugs, even when crashing), also enable a \"[Legacy]\" CPU Skinning Fix in the Patches tab.");
        ImGui::PopStyleColor();
        if (LauncherFonts::Small) ImGui::PopFont();
        ImGui::EndGroup();

        ImGui::EndTable();
    }
    ImGui::PopStyleVar();

    rc::ui::EndSectionPanel();

    ImGui::Dummy(ImVec2(0, 6.0f * scale_));

    // 5. VISUALS & SHADER CACHE
    rc::ui::BeginSectionPanel("VisualsShaderPanel", "VISUALS & SHADER CACHE", nullptr);
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(8.0f * scale_, 6.0f * scale_));
    if (ImGui::BeginTable("VisualsShaderGrid", 2, ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableSetupColumn("col0", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("col1", ImGuiTableColumnFlags_WidthStretch);

        ImGui::TableNextRow(0, 0.0f);
        ImGui::TableSetColumnIndex(0);
        {
            bool disable_motion_blur = !config_.graphics.motion_blur;
            bool mb_changed = false;
            rc::ui::RenderSettingRowCheckbox(
                "Disable Motion Blur",
                "Turns off camera motion blur (improves clarity and small performance gain).",
                "##DisableMotionBlur", &disable_motion_blur, nullptr, &mb_changed);
            if (mb_changed) {
                config_.graphics.motion_blur = !disable_motion_blur;
                changed = true;
                file_changed = true;
            }
        }

        ImGui::TableSetColumnIndex(1);
        {
            bool bloom_changed = false;
            rc::ui::RenderSettingRowCheckbox(
                "Disable Bloom",
                "Reduces bright glow effects (also helps performance on handhelds).",
                "##DisableBloom", &config_.graphics.disable_bloom, nullptr, &bloom_changed);
            if (bloom_changed) {
                changed = true;
                file_changed = true;
            }
        }

        ImGui::TableNextRow(0, 0.0f);
        ImGui::TableSetColumnIndex(0);
        {
            bool tex_changed = false;
            rc::ui::RenderSettingRowCheckbox(
                "Low VRAM Texture Limit",
                "Reduces texture memory usage for GPUs with 4 GB VRAM or less.",
                "##LowVramTex", &config_.graphics.cap_texture_streaming, nullptr, &tex_changed);
            if (tex_changed) {
                changed = true;
                file_changed = true;
            }
        }

        ImGui::TableSetColumnIndex(1);
        {
            bool intro_changed = false;
            rc::ui::RenderSettingRowCheckbox(
                "Skip Intro Logos",
                "Boots straight to the title screen.",
                "##SkipIntro", &config_.graphics.skip_intro, nullptr, &intro_changed);
            if (intro_changed) {
                changed = true;
                file_changed = true;
            }
        }

        ImGui::TableNextRow(0, 0.0f);
        ImGui::TableSetColumnIndex(0);
        {
            bool precompile_changed = false;
            rc::ui::RenderSettingRowCheckbox(
                "Precompile Shaders on Startup",
                "Prepares graphics shaders before gameplay to avoid stutters.",
                "##PrecompileShaders", &config_.graphics.precompile_shaders, nullptr, &precompile_changed);
            if (precompile_changed) {
                if (!config_.graphics.precompile_shaders) {
                    config_.graphics.rebuild_shader_cache_once = false;
                }
                changed = true;
            }
        }

        ImGui::TableSetColumnIndex(1);
        rc::ui::RenderSettingRowCheckbox(
            "Background Shader Compilation",
            "Compiles unseen effects in the background without pausing gameplay.",
            "##AsyncShaders", &config_.graphics.async_shaders, nullptr, &changed);

        ImGui::EndTable();
    }
    ImGui::PopStyleVar();

    ImGui::Dummy(ImVec2(0, 4.0f * scale_));

    {
        const bool precompile_on = config_.graphics.precompile_shaders;
        const bool rebuild_queued = precompile_on && config_.graphics.rebuild_shader_cache_once;
        if (!precompile_on) ImGui::BeginDisabled();
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(12.0f * scale_, 6.0f * scale_));
        if (rebuild_queued) {
            ImGui::PushStyleColor(ImGuiCol_Button, UITheme::ColorOrange());
            ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(0, 0, 0, 255));
            if (ImGui::Button("Cancel Pending Cache Rebuild##RebuildShaderCache")) {
                config_.graphics.rebuild_shader_cache_once = false;
                UpdateManualCommandFromConfig();
            }
            ImGui::PopStyleColor(2);
        } else {
            if (ImGui::Button("Rebuild Shader Cache on Next Launch##RebuildShaderCache")) {
                config_.graphics.rebuild_shader_cache_once = true;
                UpdateManualCommandFromConfig();
            }
        }
        ImGui::PopStyleVar();
        if (!precompile_on) ImGui::EndDisabled();

        ImGui::SameLine(0, 10.0f * scale_);
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::AlignTextToFramePadding();
        if (!precompile_on) {
            ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
            ImGui::TextUnformatted("Enable Precompile Shaders on Startup to rebuild the cache.");
            ImGui::PopStyleColor();
        } else if (rebuild_queued) {
            ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorOrange());
            ImGui::TextUnformatted("Queued: shader cache will rebuild cleanly on your next launch.");
            ImGui::PopStyleColor();
        } else {
            ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
            ImGui::TextUnformatted("Forces a clean one-time shader cache rebuild on next launch.");
            ImGui::PopStyleColor();
        }
        if (LauncherFonts::Small) ImGui::PopFont();
    }

    rc::ui::EndSectionPanel();

    ImGui::Dummy(ImVec2(0, 6.0f * scale_));

    // 4. AUDIO, LANGUAGE & COMPATIBILITY
    rc::ui::BeginSectionPanel("AudioCompatPanel", "AUDIO, LANGUAGE & COMPATIBILITY", nullptr);
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(8.0f * scale_, 6.0f * scale_));
    if (ImGui::BeginTable("AudioCompatGrid", 2, ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableSetupColumn("col0", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("col1", ImGuiTableColumnFlags_WidthStretch);

        ImGui::TableNextRow(0, 0.0f);
        ImGui::TableSetColumnIndex(0);
        rc::ui::RenderSettingRowIntSlider(
            "Master Volume",
            "Overall game audio volume (100% is default).",
            "##MasterVolume", &config_.audio.volume, 100, 500, "%", &changed);

        ImGui::TableSetColumnIndex(1);
        {
            const auto& langs = GetSupportedLanguages();
            std::vector<const char*> lang_labels;
            lang_labels.reserve(langs.size());
            int lang_idx = 0;
            for (int i = 0; i < static_cast<int>(langs.size()); ++i) {
                lang_labels.push_back(langs[i].label);
                if (langs[i].id == config_.language) {
                    lang_idx = i;
                }
            }
            bool lang_changed = false;
            rc::ui::RenderSettingRowDropdown(
                "Game Language",
                "Language for spoken dialogue, subtitles, and menus.",
                "##GameLanguage", &lang_idx, lang_labels.data(), static_cast<int>(lang_labels.size()), &lang_changed);
            if (lang_changed && lang_idx >= 0 && lang_idx < static_cast<int>(langs.size())) {
                config_.language = langs[lang_idx].id;
                changed = true;
            }
        }

        ImGui::TableNextRow(0, 0.0f);
        ImGui::TableSetColumnIndex(0);
        rc::ui::RenderSettingRowCheckbox(
            "Disable Occlusion Queries",
            "Bypasses real GPU occlusion queries and forces light flares hidden (legacy ZpassDone freeze).",
            "##DisableOcclusionQueries", &config_.experimental.occlude_all, nullptr, &changed);

        ImGui::TableSetColumnIndex(1);
        rc::ui::RenderSettingRowCheckbox(
            "Safe Sync Readbacks",
            "Fallback if you see visual glitches (reduces performance).",
            "##SafeSyncReadbacks", &config_.experimental.sync_readbacks, nullptr, &changed);

        ImGui::TableNextRow(0, 0.0f);
        ImGui::TableSetColumnIndex(0);
        rc::ui::RenderSettingRowCheckbox(
            "Close Launcher When Game Exits",
            "Automatically closes this launcher window after exiting the game.",
            "##CloseOnGameExit", &config_.launcher.close_on_game_exit, nullptr, &changed);

        ImGui::TableSetColumnIndex(1);
        rc::ui::RenderSettingRowCheckbox(
            "Disable Trophy Notifications",
            "Hides in-game trophy popups, sound, and icon loading. Progress is still logged.",
            "##DisableTrophyPopup", &config_.launcher.disable_trophy_popup, nullptr, &changed);

        ImGui::EndTable();
    }
    ImGui::PopStyleVar();

    rc::ui::EndSectionPanel();

    if (changed) {
        RecomputeAutomaticMemory();
        if (file_changed) {
            ApplyGameFilesPatch(false);
        }
        UpdateManualCommandFromConfig();
        SaveConfig();
    }
}

} // namespace rc
