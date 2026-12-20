#include "ui.h"
#include "ui_theme.h"
#include "ui_widgets.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <string>

namespace rc {

// Map ImGuiKey to canonical SDL scancode name
static const char* GetKeyOrButtonName(ImGuiKey key) {
    switch (key) {
        case ImGuiKey_Tab:           return SDL_GetScancodeName(SDL_SCANCODE_TAB);
        case ImGuiKey_LeftArrow:     return SDL_GetScancodeName(SDL_SCANCODE_LEFT);
        case ImGuiKey_RightArrow:    return SDL_GetScancodeName(SDL_SCANCODE_RIGHT);
        case ImGuiKey_UpArrow:       return SDL_GetScancodeName(SDL_SCANCODE_UP);
        case ImGuiKey_DownArrow:     return SDL_GetScancodeName(SDL_SCANCODE_DOWN);
        case ImGuiKey_PageUp:        return SDL_GetScancodeName(SDL_SCANCODE_PAGEUP);
        case ImGuiKey_PageDown:      return SDL_GetScancodeName(SDL_SCANCODE_PAGEDOWN);
        case ImGuiKey_Home:          return SDL_GetScancodeName(SDL_SCANCODE_HOME);
        case ImGuiKey_End:           return SDL_GetScancodeName(SDL_SCANCODE_END);
        case ImGuiKey_Insert:        return SDL_GetScancodeName(SDL_SCANCODE_INSERT);
        case ImGuiKey_Delete:        return SDL_GetScancodeName(SDL_SCANCODE_DELETE);
        case ImGuiKey_Backspace:     return SDL_GetScancodeName(SDL_SCANCODE_BACKSPACE);
        case ImGuiKey_Space:         return SDL_GetScancodeName(SDL_SCANCODE_SPACE);
        case ImGuiKey_Enter:         return SDL_GetScancodeName(SDL_SCANCODE_RETURN);
        case ImGuiKey_Escape:        return SDL_GetScancodeName(SDL_SCANCODE_ESCAPE);
        case ImGuiKey_Apostrophe:    return SDL_GetScancodeName(SDL_SCANCODE_APOSTROPHE);
        case ImGuiKey_Comma:         return SDL_GetScancodeName(SDL_SCANCODE_COMMA);
        case ImGuiKey_Minus:         return SDL_GetScancodeName(SDL_SCANCODE_MINUS);
        case ImGuiKey_Period:        return SDL_GetScancodeName(SDL_SCANCODE_PERIOD);
        case ImGuiKey_Slash:         return SDL_GetScancodeName(SDL_SCANCODE_SLASH);
        case ImGuiKey_Semicolon:     return SDL_GetScancodeName(SDL_SCANCODE_SEMICOLON);
        case ImGuiKey_Equal:         return SDL_GetScancodeName(SDL_SCANCODE_EQUALS);
        case ImGuiKey_LeftBracket:   return SDL_GetScancodeName(SDL_SCANCODE_LEFTBRACKET);
        case ImGuiKey_Backslash:     return SDL_GetScancodeName(SDL_SCANCODE_BACKSLASH);
        case ImGuiKey_RightBracket:  return SDL_GetScancodeName(SDL_SCANCODE_RIGHTBRACKET);
        case ImGuiKey_GraveAccent:   return SDL_GetScancodeName(SDL_SCANCODE_GRAVE);
        case ImGuiKey_CapsLock:      return SDL_GetScancodeName(SDL_SCANCODE_CAPSLOCK);
        case ImGuiKey_ScrollLock:    return SDL_GetScancodeName(SDL_SCANCODE_SCROLLLOCK);
        case ImGuiKey_NumLock:       return SDL_GetScancodeName(SDL_SCANCODE_NUMLOCKCLEAR);
        case ImGuiKey_PrintScreen:   return SDL_GetScancodeName(SDL_SCANCODE_PRINTSCREEN);
        case ImGuiKey_Pause:         return SDL_GetScancodeName(SDL_SCANCODE_PAUSE);
        case ImGuiKey_Keypad0:       return SDL_GetScancodeName(SDL_SCANCODE_KP_0);
        case ImGuiKey_Keypad1:       return SDL_GetScancodeName(SDL_SCANCODE_KP_1);
        case ImGuiKey_Keypad2:       return SDL_GetScancodeName(SDL_SCANCODE_KP_2);
        case ImGuiKey_Keypad3:       return SDL_GetScancodeName(SDL_SCANCODE_KP_3);
        case ImGuiKey_Keypad4:       return SDL_GetScancodeName(SDL_SCANCODE_KP_4);
        case ImGuiKey_Keypad5:       return SDL_GetScancodeName(SDL_SCANCODE_KP_5);
        case ImGuiKey_Keypad6:       return SDL_GetScancodeName(SDL_SCANCODE_KP_6);
        case ImGuiKey_Keypad7:       return SDL_GetScancodeName(SDL_SCANCODE_KP_7);
        case ImGuiKey_Keypad8:       return SDL_GetScancodeName(SDL_SCANCODE_KP_8);
        case ImGuiKey_Keypad9:       return SDL_GetScancodeName(SDL_SCANCODE_KP_9);
        case ImGuiKey_KeypadDecimal: return SDL_GetScancodeName(SDL_SCANCODE_KP_PERIOD);
        case ImGuiKey_KeypadDivide:  return SDL_GetScancodeName(SDL_SCANCODE_KP_DIVIDE);
        case ImGuiKey_KeypadMultiply:return SDL_GetScancodeName(SDL_SCANCODE_KP_MULTIPLY);
        case ImGuiKey_KeypadSubtract:return SDL_GetScancodeName(SDL_SCANCODE_KP_MINUS);
        case ImGuiKey_KeypadAdd:     return SDL_GetScancodeName(SDL_SCANCODE_KP_PLUS);
        case ImGuiKey_KeypadEnter:   return SDL_GetScancodeName(SDL_SCANCODE_KP_ENTER);
        case ImGuiKey_KeypadEqual:   return SDL_GetScancodeName(SDL_SCANCODE_KP_EQUALS);
        case ImGuiKey_LeftCtrl:      return SDL_GetScancodeName(SDL_SCANCODE_LCTRL);
        case ImGuiKey_LeftShift:     return SDL_GetScancodeName(SDL_SCANCODE_LSHIFT);
        case ImGuiKey_LeftAlt:       return SDL_GetScancodeName(SDL_SCANCODE_LALT);
        case ImGuiKey_LeftSuper:     return SDL_GetScancodeName(SDL_SCANCODE_LGUI);
        case ImGuiKey_RightCtrl:     return SDL_GetScancodeName(SDL_SCANCODE_RCTRL);
        case ImGuiKey_RightShift:    return SDL_GetScancodeName(SDL_SCANCODE_RSHIFT);
        case ImGuiKey_RightAlt:      return SDL_GetScancodeName(SDL_SCANCODE_RALT);
        case ImGuiKey_RightSuper:    return SDL_GetScancodeName(SDL_SCANCODE_RGUI);
        case ImGuiKey_Menu:          return SDL_GetScancodeName(SDL_SCANCODE_APPLICATION);
        default: break;
    }
    if (key >= ImGuiKey_0 && key <= ImGuiKey_9) {
        SDL_Scancode sc = static_cast<SDL_Scancode>(SDL_SCANCODE_0 + (key - ImGuiKey_0));
        return SDL_GetScancodeName(sc);
    }
    if (key >= ImGuiKey_A && key <= ImGuiKey_Z) {
        SDL_Scancode sc = static_cast<SDL_Scancode>(SDL_SCANCODE_A + (key - ImGuiKey_A));
        return SDL_GetScancodeName(sc);
    }
    if (key >= ImGuiKey_F1 && key <= ImGuiKey_F12) {
        SDL_Scancode sc = static_cast<SDL_Scancode>(SDL_SCANCODE_F1 + (key - ImGuiKey_F1));
        return SDL_GetScancodeName(sc);
    }
    const char* imgui_name = ImGui::GetKeyName(key);
    if (imgui_name && imgui_name[0] != '\0') {
        SDL_Scancode sc = SDL_GetScancodeFromName(imgui_name);
        if (sc != SDL_SCANCODE_UNKNOWN) {
            return SDL_GetScancodeName(sc);
        }
    }
    return nullptr;
}

void LauncherUI::RenderControlsTab() {
    bool changed = false;

    // 1. Input & Button Prompts Panel
    rc::ui::BeginSectionPanel("MouseSettingsPanel", "INPUT & BUTTON PROMPTS", nullptr);

    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(8.0f * scale_, 6.0f * scale_));
    if (ImGui::BeginTable("MouseGrid", 2, ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableSetupColumn("col0", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("col1", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableNextRow(0, 0.0f);

        // Column 1: Enable Mouse Look
        ImGui::TableSetColumnIndex(0);
        rc::ui::RenderSettingRowCheckbox("Enable Mouse Look", "Control the camera using your mouse",
                                         "##EnableMouseLook", &config_.controls.mouse_look, nullptr, &changed);

        // Column 2: Mouse Input Mode
        ImGui::TableSetColumnIndex(1);
        const char* mouse_modes[] = {
            "Raw 1:1 (Recommended)",
            "Right Stick Emulation"
        };
        int mouse_mode_idx = config_.controls.mouse_raw ? 0 : 1;
        const char* mode_subtext = config_.controls.mouse_raw
            ? "Direct 1:1 mouse movement (recommended)"
            : "Emulates the right analog stick from mouse speed";
        bool mode_changed = false;
        ImGui::BeginDisabled(!config_.controls.mouse_look);
        rc::ui::RenderSettingRowDropdown("Mouse Input Mode", mode_subtext,
                                         "##MouseInputMode", &mouse_mode_idx, mouse_modes, 2, &mode_changed);
        ImGui::EndDisabled();
        if (mode_changed) {
            config_.controls.mouse_raw = (mouse_mode_idx == 0);
            changed = true;
        }

        ImGui::TableNextRow(0, 0.0f);

        // Column 1: Mouse Sensitivity
        ImGui::TableSetColumnIndex(0);
        ImGui::BeginDisabled(!config_.controls.mouse_look);
        rc::ui::RenderSettingRowSlider("Mouse Sensitivity", "Camera rotation speed multiplier",
                                       "##MouseSens", &config_.controls.mouse_sensitivity, 0.10f, 10.0f, &changed);
        ImGui::EndDisabled();

        // Column 2: Invert Y Axis
        ImGui::TableSetColumnIndex(1);
        ImGui::BeginDisabled(!config_.controls.mouse_look);
        rc::ui::RenderSettingRowCheckbox("Invert Y Axis", "Flip vertical camera movement",
                                         "##InvertY", &config_.controls.mouse_invert_y, nullptr, &changed);
        ImGui::EndDisabled();

        ImGui::TableNextRow(0, 0.0f);

        // Column 1: Button Prompts (Glyphs)
        ImGui::TableSetColumnIndex(0);
        {
            static constexpr const char* kGlyphIds[] = { "ps4", "xbox", "kbm" };
            static constexpr const char* kGlyphLabels[] = {
                "PlayStation (Default)",
                "Xbox",
                "Keyboard & Mouse"
            };
            int glyph_idx = 0;
            if (config_.controls.button_glyphs == "xbox") glyph_idx = 1;
            else if (config_.controls.button_glyphs == "kbm") glyph_idx = 2;

            bool glyph_changed = false;
            rc::ui::RenderSettingRowDropdown(
                "Button Prompts",
                "Replaces in-game controller button icons in HUD and tutorials.",
                "##ButtonGlyphs", &glyph_idx, kGlyphLabels, 3, &glyph_changed);
            if (glyph_changed && glyph_idx >= 0 && glyph_idx < 3) {
                config_.controls.button_glyphs = kGlyphIds[glyph_idx];
                changed = true;
            }
        }

        // Column 2: Hint
        ImGui::TableSetColumnIndex(1);
        ImGui::BeginGroup();
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextSecondary());
        ImGui::TextWrapped(
            "Applied in memory on game launch (RC_GLYPHS); your game files stay untouched.");
        ImGui::PopStyleColor();
        if (LauncherFonts::Small) ImGui::PopFont();
        ImGui::EndGroup();

        ImGui::EndTable();
    }
    ImGui::PopStyleVar();

    rc::ui::EndSectionPanel();

    ImGui::Dummy(ImVec2(0, 8.0f * scale_));

    // 2. Keybindings Panel
    rc::ui::BeginSectionPanel("KeybindingsPanel", "KEYBOARD & MOUSE BINDINGS", nullptr);

    // Instructions bar with Reset to Defaults button
    bool reset_clicked = false;
    {
        ImGui::AlignTextToFramePadding();
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
        ImGui::TextUnformatted("Click any slot to rebind, or right-click to clear. Supports keyboard keys, mouse buttons, and scroll wheel.");
        ImGui::PopStyleColor();
        if (LauncherFonts::Small) ImGui::PopFont();

        ImGui::SameLine();
        float reset_w = 150.0f * scale_;
        float reset_h = 28.0f * scale_;
        float avail = ImGui::GetContentRegionAvail().x;
        if (avail > reset_w) {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (avail - reset_w));
        }
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f * scale_, 4.0f * scale_));
        ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.5f, 0.5f));
        if (ImGui::Button("Reset to Defaults##reset_keys", ImVec2(reset_w, reset_h))) {
            reset_clicked = true;
            config_.controls.key_bindings = ControlsConfig::GetDefaultKeyBindings();
            rebinding_action_.clear();
            changed = true;
            process_manager_.AppendLog("[" + GetCurrentTimeString() + "] [Launcher] Keybindings reset to defaults.");
        }
        ImGui::PopStyleVar(2);
        if (LauncherFonts::Small) ImGui::PopFont();
    }

    ImGui::Dummy(ImVec2(0, 4.0f * scale_));

    // Rebinding Active Banner
    bool cancel_clicked = false;
    if (!rebinding_action_.empty()) {
        const ActionDef* cur_act_def = nullptr;
        for (const auto& a : ControlsConfig::GetActionDefinitions()) {
            if (a.id == rebinding_action_) {
                cur_act_def = &a;
                break;
            }
        }
        std::string act_name = cur_act_def ? cur_act_def->label : rebinding_action_;
        std::string slot_name = rebinding_is_secondary_ ? "Secondary" : "Primary";

        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.20f, 0.16f, 0.05f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 0.78f, 0.2f, 1.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f * scale_);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f * scale_, 8.0f * scale_));
        ImGui::BeginChild("RebindingBanner", ImVec2(0.0f, 40.0f * scale_), ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar);

        ImGui::AlignTextToFramePadding();
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.88f, 0.3f, 1.0f));
        ImGui::Text("PRESS ANY KEY, MOUSE BUTTON, OR SCROLL WHEEL FOR: %s (%s)", act_name.c_str(), slot_name.c_str());
        ImGui::PopStyleColor();

        ImGui::SameLine();
        float cancel_w = 120.0f * scale_;
        float cancel_h = 26.0f * scale_;
        float banner_avail = ImGui::GetContentRegionAvail().x;
        if (banner_avail > cancel_w) {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (banner_avail - cancel_w));
        }
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f * scale_, 3.0f * scale_));
        ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.5f, 0.5f));
        if (ImGui::Button("Cancel (ESC)##cancel_rebind", ImVec2(cancel_w, cancel_h))) {
            cancel_clicked = true;
            rebinding_action_.clear();
        }
        ImGui::PopStyleVar(2);
        if (LauncherFonts::Small) ImGui::PopFont();

        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor(2);
        ImGui::Dummy(ImVec2(0, 4.0f * scale_));
    }

    // Input capture during active rebinding
    if (!rebinding_action_.empty() && !cancel_clicked && !reset_clicked) {
        if (rebinding_just_started_) {
            rebinding_just_started_ = false;
        } else {
            std::string new_input;
            if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
                rebinding_action_.clear();
            } else if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                new_input = "Mouse Left";
            } else if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                new_input = "Mouse Right";
            } else if (ImGui::IsMouseClicked(ImGuiMouseButton_Middle)) {
                new_input = "Mouse Middle";
            } else if (ImGui::IsMouseClicked(3)) {
                new_input = "Mouse X1";
            } else if (ImGui::IsMouseClicked(4)) {
                new_input = "Mouse X2";
            } else if (ImGui::GetIO().MouseWheel > 0.3f) {
                new_input = "Wheel Up";
            } else if (ImGui::GetIO().MouseWheel < -0.3f) {
                new_input = "Wheel Down";
            } else {
                for (int k = ImGuiKey_NamedKey_BEGIN; k < ImGuiKey_NamedKey_END; ++k) {
                    ImGuiKey key = static_cast<ImGuiKey>(k);
                    if (key >= ImGuiKey_MouseLeft && key <= ImGuiKey_MouseWheelY) continue;
                    if (ImGui::IsKeyPressed(key, false)) {
                        if (key == ImGuiKey_Escape) {
                            rebinding_action_.clear();
                            break;
                        }
                        const char* name = GetKeyOrButtonName(key);
                        if (name && name[0] != '\0') {
                            new_input = name;
                            break;
                        }
                    }
                }
            }

            if (!new_input.empty()) {
                if (rebinding_is_secondary_) {
                    config_.controls.key_bindings[rebinding_action_].second = new_input;
                } else {
                    config_.controls.key_bindings[rebinding_action_].first = new_input;
                }
                rebinding_action_.clear();
                changed = true;
            }
        }
    }

    // Interactive Keybindings Table
    if (ImGui::BeginTable("KeymapTable", 5, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthFixed, 255.0f * scale_);
        ImGui::TableSetupColumn("PS4 Input", ImGuiTableColumnFlags_WidthFixed, 140.0f * scale_);
        ImGui::TableSetupColumn("Primary Key / Button", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Secondary Key / Button", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Clear", ImGuiTableColumnFlags_WidthFixed, 50.0f * scale_);
        ImGui::TableHeadersRow();

        auto RenderBindingSlot = [this, &changed](const std::string& action_id,
                                                  std::string& binding,
                                                  bool is_secondary,
                                                  const ImVec2& slot_sz) {
            bool is_rebinding = (rebinding_action_ == action_id && rebinding_is_secondary_ == is_secondary);
            bool is_empty = binding.empty();
            std::string label = is_rebinding ? "[ Press Key... ]" : (is_empty ? "-" : binding);
            std::string btn_id = label + (is_secondary ? "##sec_" : "##pri_") + action_id;

            ImGui::PushStyleColor(ImGuiCol_Button, is_rebinding ? ImVec4(0.28f, 0.22f, 0.05f, 1.0f) : ImVec4(0.10f, 0.10f, 0.10f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, is_rebinding ? ImVec4(0.38f, 0.30f, 0.08f, 1.0f) : ImVec4(0.16f, 0.16f, 0.16f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.0f, 0.50f, 0.70f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_Border, is_rebinding ? ImVec4(1.0f, 0.78f, 0.2f, 1.0f) : ImVec4(0.31f, 0.31f, 0.31f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_Text, is_rebinding ? ImVec4(1.0f, 0.88f, 0.3f, 1.0f) : (is_empty ? UITheme::TextMuted() : UITheme::ColorCyan()));
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f * scale_);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 3.0f * scale_);
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4.0f * scale_, 3.0f * scale_));
            ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.5f, 0.5f));
            if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);

            if (ImGui::Button(btn_id.c_str(), slot_sz)) {
                if (is_rebinding) {
                    rebinding_action_.clear();
                } else {
                    rebinding_action_ = action_id;
                    rebinding_is_secondary_ = is_secondary;
                    rebinding_just_started_ = true;
                }
            }
            if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
                binding.clear();
                changed = true;
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Click to rebind, right-click to clear");
            }

            if (LauncherFonts::Small) ImGui::PopFont();
            ImGui::PopStyleVar(4);
            ImGui::PopStyleColor(5);
        };

        for (const auto& act : ControlsConfig::GetActionDefinitions()) {
            auto it = config_.controls.key_bindings.find(act.id);
            if (it == config_.controls.key_bindings.end()) {
                config_.controls.key_bindings[act.id] = {act.default_pri, act.default_sec};
                it = config_.controls.key_bindings.find(act.id);
            }
            std::string& pri = it->second.first;
            std::string& sec = it->second.second;

            ImGui::TableNextRow(0, 32.0f * scale_);

            // Column 0: Action Name
            ImGui::TableSetColumnIndex(0);
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(act.label.c_str());

            // Column 1: PS4 Input
            ImGui::TableSetColumnIndex(1);
            ImGui::AlignTextToFramePadding();
            ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
            ImGui::TextUnformatted(act.ps4_button.c_str());
            ImGui::PopStyleColor();

            // Column 2: Primary Binding
            ImGui::TableSetColumnIndex(2);
            ImVec2 slot_sz(ImGui::GetContentRegionAvail().x, 26.0f * scale_);
            RenderBindingSlot(act.id, pri, false, slot_sz);

            // Column 3: Secondary Binding
            ImGui::TableSetColumnIndex(3);
            RenderBindingSlot(act.id, sec, true, slot_sz);

            // Column 4: Clear Button
            ImGui::TableSetColumnIndex(4);
            float col_avail = ImGui::GetContentRegionAvail().x;
            ImVec2 clr_sz(24.0f * scale_, 24.0f * scale_);
            float offset = (col_avail - clr_sz.x) * 0.5f;

            if (pri.empty() && sec.empty()) {
                ImVec2 dash_sz = ImGui::CalcTextSize("-");
                float dash_off = (col_avail - dash_sz.x) * 0.5f;
                if (dash_off > 0.0f) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + dash_off);
                ImGui::AlignTextToFramePadding();
                ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
                ImGui::TextUnformatted("-");
                ImGui::PopStyleColor();
            } else {
                if (offset > 0.0f) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + offset);
                std::string clr_id = "X##clr_" + act.id;

                ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, 0.0f));
                ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.5f, 0.5f));
                ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f * scale_);
                ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 3.0f * scale_);
                if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);

                if (ImGui::Button(clr_id.c_str(), clr_sz)) {
                    if (!sec.empty()) {
                        sec.clear();
                    } else {
                        pri.clear();
                    }
                    changed = true;
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Clear secondary binding (or primary if secondary is empty)");
                }

                if (LauncherFonts::Small) ImGui::PopFont();
                ImGui::PopStyleVar(4);
            }
        }

        ImGui::EndTable();
    }

    rc::ui::EndSectionPanel();

    if (changed) {
        UpdateManualCommandFromConfig();
        SaveConfig();
    }
}

} // namespace rc
