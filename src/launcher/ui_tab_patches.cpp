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

bool IsResolutionPatch(const std::string& filename) {
    return filename == "resolution.toml";
}

bool IsAspectPatch(const std::string& filename) {
    return filename == "aspect_16_10.toml" || filename == "ultrawide.toml";
}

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

void SyncConfigFromResolutionPatch(const PatchCardInfo& res_patch, GraphicsConfig& g) {
    for (const auto& param : res_patch.params) {
        if (param.name == "output_width") {
            g.internal_width = ParsePatchIntOr(param, g.internal_width);
        } else if (param.name == "output_height") {
            g.internal_height = ParsePatchIntOr(param, g.internal_height);
        } else if (param.name == "render_width") {
            g.render_width = ParsePatchIntOr(param, g.render_width);
        } else if (param.name == "render_height") {
            g.render_height = ParsePatchIntOr(param, g.render_height);
        }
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
        ImGui::TextWrapped("Bink Cutscene Fix and DLC Bouncer are enabled by default. Resolution and aspect patches can be managed from Settings or here (memory limits adjust automatically).");
    }
    ImGui::PopStyleColor();
    if (LauncherFonts::Small) ImGui::PopFont();

    rc::ui::EndSectionPanel();

    ImGui::Dummy(ImVec2(0, 10.0f * scale_));

    // Evaluate dynamic locks before counting or rendering
    RefreshPatchLocks();

    // Stats bar: X active out of Y
    size_t active_count = 0;
    for (const auto& p : loaded_patches_) {
        if (p.is_active && !p.is_locked) active_count++;
    }

    std::string count_str = "Available Patches: " + std::to_string(loaded_patches_.size()) +
                            "  |  Active: " + std::to_string(active_count);
    rc::ui::BeginSectionPanel("PatchesListPanel", "INSTALLED PATCHES", count_str.c_str());

    if (loaded_patches_.empty()) {
        ImGui::TextDisabled("No .toml patch files found in patches/ directory.");
        ImGui::TextDisabled("Click 'Open Patches Folder' to place patch files there.");
    }

    // If master switch is off, visually dim and disable the list
    if (!master_enabled) {
        ImGui::BeginDisabled(true);
    }

    auto activate_aspect_patch = [&](const std::string& aspect_filename) {
        const bool is_16_10 = (aspect_filename == "aspect_16_10.toml");
        const char* conflicting = is_16_10 ? "ultrawide.toml" : "aspect_16_10.toml";

        EnsurePatchActive("resolution.toml", true);
        EnsurePatchActive(aspect_filename, true);
        EnsurePatchActive(conflicting, false);

        config_.graphics.aspect_ratio = is_16_10 ? "16:10" : "ultrawide";
        config_.graphics.resolution_mode = "1080p";
        config_.graphics.framebuffer_1080 = false;

        const PatchCardInfo* res_patch = nullptr;
        for (const auto& p : loaded_patches_) {
            if (IsResolutionPatch(p.filename)) {
                res_patch = &p;
                break;
            }
        }

        int cur_ow = config_.graphics.internal_width;
        int cur_oh = config_.graphics.internal_height;
        if (res_patch) {
            for (const auto& param : res_patch->params) {
                if (param.name == "output_width") cur_ow = ParsePatchIntOr(param, cur_ow);
                else if (param.name == "output_height") cur_oh = ParsePatchIntOr(param, cur_oh);
            }
        }

        if (cur_ow == 1920 && cur_oh == 1080) {
            const int def_w = is_16_10 ? 1920 : 3440;
            const int def_h = is_16_10 ? 1200 : 1440;
            SetPatchIntParam("resolution.toml", "output_width", def_w);
            SetPatchIntParam("resolution.toml", "output_height", def_h);
            SetPatchIntParam("resolution.toml", "render_width", def_w);
            SetPatchIntParam("resolution.toml", "render_height", def_h);
            config_.graphics.internal_width = def_w;
            config_.graphics.internal_height = def_h;
            config_.graphics.render_width = def_w;
            config_.graphics.render_height = def_h;
            config_.graphics.upscale_quality = "native";
        } else if (res_patch) {
            SyncConfigFromResolutionPatch(*res_patch, config_.graphics);
        }

        RecomputeAutomaticMemory();
        SaveActivePatches();
        ApplyGameFilesPatch(false);
        config_changed = true;
    };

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

        ImGui::PushID(static_cast<int>(i));
        ImGui::BeginGroup();

        // 1. Title + Toggle checkbox
        bool checked = patch.is_active && !patch.is_locked;
        bool checkbox_disabled = patch.is_locked || !master_enabled;

        if (checkbox_disabled) ImGui::BeginDisabled(true);

        std::string cb_id = "##cb_" + patch.filename;
        if (ImGui::Checkbox(cb_id.c_str(), &checked)) {
            if (checked && IsAspectPatch(patch.filename)) {
                activate_aspect_patch(patch.filename);
            } else {
                EnsurePatchActive(patch.filename, checked);

                if (IsAspectPatch(patch.filename) && !checked) {
                    config_.graphics.aspect_ratio = "16:9";
                } else if (IsResolutionPatch(patch.filename)) {
                    if (checked) {
                        if (config_.graphics.resolution_mode == "1440p_neo") {
                            config_.graphics.resolution_mode = "1080p";
                        }
                        config_.graphics.framebuffer_1080 = false;
                        SyncConfigFromResolutionPatch(patch, config_.graphics);
                    } else {
                        EnsurePatchActive("aspect_16_10.toml", false);
                        EnsurePatchActive("ultrawide.toml", false);
                        config_.graphics.aspect_ratio = "16:9";
                        if (config_.graphics.resolution_mode != "1440p_neo") {
                            config_.graphics.internal_width = 1920;
                            config_.graphics.internal_height = 1080;
                            config_.graphics.render_width = 1920;
                            config_.graphics.render_height = 1080;
                            config_.graphics.upscale_quality = "native";
                        }
                    }
                }

                RecomputeAutomaticMemory();
                SaveActivePatches();
                ApplyGameFilesPatch(false);
                config_changed = true;
            }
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
            const bool only_res = IsAspectPatch(patch.filename) &&
                                  IsOnlyMissingDependency(patch, is_active_fn, {"resolution.toml"});
            if (master_enabled && only_vblank) {
                if (draw_quick_enable_btn("Enable High-Refresh Pacing & Activate")) {
                    config_.graphics.disable_vblank = true;
                    EnsurePatchActive(patch.filename, true);
                    RecomputeAutomaticMemory();
                    SaveActivePatches();
                    ApplyGameFilesPatch(false);
                    config_changed = true;
                }
            } else if (master_enabled && only_res) {
                if (draw_quick_enable_btn("Enable Resolution & Activate")) {
                    activate_aspect_patch(patch.filename);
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
                        const int step = IsResolutionPatch(patch.filename) ? 4 : std::max(1, param.int_step);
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

                        if (IsResolutionPatch(patch.filename) && patch.is_active && !patch.is_locked) {
                            if (config_.graphics.resolution_mode == "1440p_neo") {
                                config_.graphics.resolution_mode = "1080p";
                            }
                            config_.graphics.framebuffer_1080 = false;
                            if (param.name == "output_width") {
                                config_.graphics.internal_width = ival;
                            } else if (param.name == "output_height") {
                                config_.graphics.internal_height = ival;
                            } else if (param.name == "render_width") {
                                config_.graphics.render_width = ival;
                            } else if (param.name == "render_height") {
                                config_.graphics.render_height = ival;
                            }
                            config_.graphics.upscale_quality = "custom";
                            RecomputeAutomaticMemory();
                            ApplyGameFilesPatch(false);
                            config_changed = true;
                        }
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
