#include "ui.h"
#include "ui_theme.h"
#include "ui_widgets.h"
#include <imgui_internal.h>
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

namespace rc {

namespace {

template <typename Fn>
bool IsOnlyMissingDependency(const PatchCardInfo& patch, Fn&& is_active_fn,
                             std::initializer_list<std::string_view> accepted_keys) {
    if (!patch.is_locked) return false;

    for (const auto& inc : patch.incompatible_settings) {
        if (is_active_fn(inc)) {
            return false;
        }
    }

    int missing_count = 0;
    bool matched_missing = false;
    for (const auto& req : patch.requires_settings) {
        if (!is_active_fn(req)) {
            missing_count++;
            for (std::string_view k : accepted_keys) {
                if (req == k) {
                    matched_missing = true;
                    break;
                }
            }
        }
    }
    return missing_count == 1 && matched_missing;
}

int ParsePatchIntOr(const PatchParam& param, int fallback) {
    if (param.current_value.empty()) return fallback;
    try {
        return std::stoi(param.current_value);
    } catch (...) {
        return fallback;
    }
}

void OpenPatchesFolder(const std::filesystem::path& app_dir) {
    std::filesystem::path p_dir = app_dir / "patches";
    std::error_code ec;
    std::filesystem::create_directories(p_dir, ec);
#if defined(_WIN32)
    std::string cmd = "explorer \"" + p_dir.string() + "\"";
    std::system(cmd.c_str());
#else
    std::string cmd = "xdg-open \"" + p_dir.string() + "\" &";
    std::system(cmd.c_str());
#endif
}

} // namespace

void LauncherUI::RenderPatchesTab() {
    bool config_changed = false;

    // Header Panel: Master switch & Action buttons
    rc::ui::BeginSectionPanel("PatchesHeaderPanel", "GAME PATCHES", nullptr);

    bool master_enabled = config_.graphics.use_binary_patches;
    ImGui::BeginGroup();
    if (ImGui::Checkbox("##MasterPatchSwitch", &master_enabled)) {
        config_.graphics.use_binary_patches = master_enabled;
        config_changed = true;
    }
    ImGui::SameLine(0, 8.0f * scale_);
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(master_enabled ? UITheme::ColorGreen() : UITheme::TextMuted(),
                       master_enabled ? "GAME PATCHES ENABLED" : "GAME PATCHES DISABLED");
    ImGui::EndGroup();

    ImGui::SameLine();
    float open_btn_w = 165.0f * scale_;
    float reload_btn_w = 140.0f * scale_;
    float btn_h = 30.0f * scale_;
    float btn_spacing = 8.0f * scale_;
    float buttons_width = open_btn_w + btn_spacing + reload_btn_w;
    float avail = ImGui::GetContentRegionAvail().x;
    if (avail > buttons_width) {
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (avail - buttons_width));
    }

    if (ImGui::Button("Open Patches Folder", ImVec2(open_btn_w, btn_h))) {
        OpenPatchesFolder(app_dir_);
    }
    ImGui::SameLine(0, btn_spacing);
    if (ImGui::Button("Reload Patches", ImVec2(reload_btn_w, btn_h))) {
        RefreshPatches();
    }

    ImGui::Dummy(ImVec2(0, 4.0f * scale_));
    if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
    if (!master_enabled) {
        ImGui::TextWrapped("Enable the switch above to activate game patches.");
    } else {
        ImGui::TextWrapped("Resolution, aspect ratio (16:10 / Ultrawide), high-FPS, and anti-aliasing (aa_mode.toml) patches are managed automatically in Settings and Presets. Bink Cutscene Fix and DLC Bouncer are enabled by default.");
    }
    ImGui::PopStyleColor();
    if (LauncherFonts::Small) ImGui::PopFont();

    rc::ui::EndSectionPanel();

    const auto builtin_issues = GetManagedPatchDiagnostics(false);
    if (!builtin_issues.empty()) {
        ImGui::Dummy(ImVec2(0, 10.0f * scale_));
        std::string issue_text = "Some built-in patches required by Settings/Presets are missing or outdated in patches/:";
        for (const auto& issue : builtin_issues) {
            issue_text += "\n  - " + issue.detail + " -> affects " + issue.feature_label;
        }
        rc::ui::DrawCalloutBanner(
            "BuiltInPatchesMissingCallout",
            "Built-In System Patches Missing or Outdated",
            issue_text.c_str(),
            UITheme::BgRedAlert(),
            UITheme::ColorRed(),
            UITheme::ColorRed());
    }

    ImGui::Dummy(ImVec2(0, 10.0f * scale_));

    // Evaluate dynamic locks before counting or rendering
    RefreshPatchLocks();

    // Stats bar: X active out of Y (excluding patches managed automatically by Settings/Presets)
    size_t visible_count = 0;
    size_t active_count = 0;
    for (const auto& p : loaded_patches_) {
        if (IsLauncherManagedPatch(p.filename)) continue;
        visible_count++;
        if (p.is_active && !p.is_locked) active_count++;
    }

    std::string count_str = "Available Patches: " + std::to_string(visible_count) +
                            "  |  Active: " + std::to_string(active_count);
    rc::ui::BeginSectionPanel("PatchesListPanel", "INSTALLED PATCHES", count_str.c_str());

    if (visible_count == 0) {
        ImGui::TextDisabled("No optional .toml patch files found in patches/ directory.");
        ImGui::TextDisabled("Click 'Open Patches Folder' to place optional patch files there.");
    }

    // If master switch is off, visually dim and disable the list
    if (!master_enabled) {
        ImGui::BeginDisabled(true);
    }

    auto draw_quick_enable_btn = [this](const char* label) -> bool {
        ImGui::SameLine(0, 8.0f * scale_);
        ImGui::PushStyleColor(ImGuiCol_Button, UITheme::BgCyanTint());
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.12f, 0.24f, 0.28f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Border, UITheme::ColorCyan());
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorCyan());
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f * scale_, 3.0f * scale_));
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        const bool clicked = ImGui::Button(label);
        if (LauncherFonts::Small) ImGui::PopFont();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(4);
        return clicked;
    };

    for (size_t i = 0; i < loaded_patches_.size(); ++i) {
        auto& patch = loaded_patches_[i];
        if (IsLauncherManagedPatch(patch.filename)) {
            continue;
        }

        ImGui::PushID(static_cast<int>(i));
        ImGui::BeginGroup();

        // 1. Title + Toggle checkbox
        bool checked = patch.is_active && !patch.is_locked;
        bool checkbox_disabled = patch.is_locked || !master_enabled;

        if (checkbox_disabled) ImGui::BeginDisabled(true);

        std::string cb_id = "##cb_" + patch.filename;
        if (ImGui::Checkbox(cb_id.c_str(), &checked)) {
            EnsurePatchActive(patch.filename, checked);
            SaveActivePatches();
            config_changed = true;
        }

        if (checkbox_disabled) ImGui::EndDisabled();

        ImGui::SameLine(0, 8.0f * scale_);
        if (LauncherFonts::Regular) ImGui::PushFont(LauncherFonts::Regular);
        ImGui::Text("%s", patch.title.c_str());
        if (LauncherFonts::Regular) ImGui::PopFont();

        ImGui::SameLine(0, 6.0f * scale_);
        ImGui::TextDisabled("(%s)", patch.filename.c_str());

        if (!patch.author.empty()) {
            ImGui::SameLine(0, 8.0f * scale_);
            ImGui::TextColored(ImVec4(0.5f, 0.7f, 1.0f, 1.0f), "by %s", patch.author.c_str());
        }

        // Lock / Dependency Warning Badge + inline quick-enable for missing dependencies
        if (patch.is_locked) {
            ImGui::SameLine(0, 10.0f * scale_);
            std::string badge_text = "LOCKED: " + patch.lock_reason;
            rc::ui::DrawBadge(badge_text.c_str(),
                              IM_COL32(48, 22, 22, 255),
                              IM_COL32(180, 70, 60, 255),
                              IM_COL32(255, 130, 115, 255));

            auto is_active_fn = [this](const std::string& key) { return IsSettingActive(key); };
            const bool only_vblank = IsOnlyMissingDependency(patch, is_active_fn, {"disable_vblank", "vblank_disabled"});
            if (master_enabled && only_vblank) {
                if (draw_quick_enable_btn("Enable High-Refresh Pacing & Activate")) {
                    config_.graphics.disable_vblank = true;
                    EnsurePatchActive(patch.filename, true);
                    SaveActivePatches();
                    config_changed = true;
                }
            }
        }

        // 2. Description
        if (!patch.description.empty()) {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 28.0f * scale_);
            ImGui::TextWrapped("%s", patch.description.c_str());
        }

        // 3. Parameters
        if (!patch.params.empty()) {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 28.0f * scale_);
            ImGui::Dummy(ImVec2(0, 4.0f * scale_));

            for (auto& param : patch.params) {
                ImGui::PushID(param.name.c_str());

                if (param.type == "preset") {
                    std::string combo_label = param.label.empty() ? param.name : param.label;
                    std::string current_opt_label = param.current_value;
                    if (param.options.count(param.current_value) > 0) {
                        current_opt_label = param.options[param.current_value].label;
                    }

                    ImGui::SetNextItemWidth(320.0f * scale_);
                    if (ImGui::BeginCombo(combo_label.c_str(), current_opt_label.c_str())) {
                        for (const auto& opt_key : param.option_keys) {
                            bool is_sel = (opt_key == param.current_value);
                            const auto& opt = param.options[opt_key];
                            if (ImGui::Selectable(opt.label.c_str(), is_sel)) {
                                param.current_value = opt_key;
                                UpdatePatchParamInFile(patch.file_path, param.name, opt_key);
                            }
                            if (is_sel) ImGui::SetItemDefaultFocus();
                        }
                        ImGui::EndCombo();
                    }
                } else if (param.type == "int") {
                    std::string slider_label = param.label.empty() ? param.name : param.label;
                    int ival = ParsePatchIntOr(param, param.int_min);
                    bool edited = false;

                    ImGui::SetNextItemWidth(220.0f * scale_);
                    if (param.int_max >= 1000) {
                        const int step = std::max(1, param.int_step);
                        if (ImGui::InputInt(slider_label.c_str(), &ival, step, step * 16)) {
                            ival = std::clamp(ival, param.int_min, param.int_max);
                            edited = true;
                        }
                    } else {
                        if (ImGui::SliderInt(slider_label.c_str(), &ival, param.int_min, param.int_max, "%d", ImGuiSliderFlags_AlwaysClamp)) {
                            edited = true;
                        }
                    }

                    if (edited) {
                        param.current_value = std::to_string(ival);
                        UpdatePatchParamInFile(patch.file_path, param.name, param.current_value);
                    }
                } else if (param.type == "float") {
                    std::string slider_label = param.label.empty() ? param.name : param.label;
                    float fval = param.float_min;
                    try {
                        if (!param.current_value.empty()) fval = std::stof(param.current_value);
                    } catch (...) {
                        fval = param.float_min;
                    }
                    ImGui::SetNextItemWidth(220.0f * scale_);
                    if (ImGui::SliderFloat(slider_label.c_str(), &fval, param.float_min, param.float_max, "%.2f", ImGuiSliderFlags_AlwaysClamp)) {
                        param.current_value = std::to_string(fval);
                        UpdatePatchParamInFile(patch.file_path, param.name, param.current_value);
                    }
                }

                ImGui::PopID();
            }
        }

        ImGui::EndGroup();

        // Separator between cards
        ImGui::Dummy(ImVec2(0, 8.0f * scale_));
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0, 8.0f * scale_));

        ImGui::PopID();
    }

    if (!master_enabled) {
        ImGui::EndDisabled();
    }

    rc::ui::EndSectionPanel();

    if (config_changed) {
        UpdateManualCommandFromConfig();
        SaveConfig();
    }
}

} // namespace rc
