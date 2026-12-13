#include "ui_widgets.h"
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <string>

namespace rc::ui {

static float s_widget_scale = 1.0f;

void SetWidgetScale(float scale) {
    s_widget_scale = (scale > 0.0f) ? scale : 1.0f;
}

float GetWidgetScale() {
    return s_widget_scale;
}

void BeginSectionPanel(const char* id, const char* title, const char* desc,
                       float custom_height, ImGuiWindowFlags extra_flags) {
    const float sc = s_widget_scale;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, UITheme::BgCard());
    ImGui::PushStyleColor(ImGuiCol_Border, UITheme::BorderDim());
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f * sc);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20.0f * sc, 14.0f * sc));

    ImGuiChildFlags child_flags = ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding;
    ImGuiWindowFlags flags = extra_flags | ImGuiWindowFlags_NoScrollbar;
    if (custom_height <= 0.0f) {
        child_flags |= ImGuiChildFlags_AutoResizeY;
    }
    ImGui::BeginChild(id, ImVec2(0.0f, custom_height > 0.0f ? custom_height : 0.0f), child_flags, flags);

    if (title) {
        if (LauncherFonts::Regular) ImGui::PushFont(LauncherFonts::Regular);
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextPrimary());
        ImGui::TextUnformatted(title);
        ImGui::PopStyleColor();
        if (LauncherFonts::Regular) ImGui::PopFont();

        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 cur = ImGui::GetCursorScreenPos();
        float avail = ImGui::GetContentRegionAvail().x;
        dl->AddLine(cur, ImVec2(cur.x + avail, cur.y), IM_COL32(56, 56, 56, 255));
        ImGui::Dummy(ImVec2(0, 6.0f * sc));
    }

    if (desc) {
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
        ImGui::TextWrapped("%s", desc);
        ImGui::PopStyleColor();
        if (LauncherFonts::Small) ImGui::PopFont();
        ImGui::Dummy(ImVec2(0, 6.0f * sc));
    }
}

void EndSectionPanel() {
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
}

void DrawSettingLabel(const char* label, const char* subtext, float max_width) {
    ImGui::BeginGroup();
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextPrimary());
    ImGui::TextUnformatted(label);
    ImGui::PopStyleColor();

    if (subtext && subtext[0] != '\0') {
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
        if (max_width > 0.0f) {
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + max_width);
            ImGui::TextWrapped("%s", subtext);
            ImGui::PopTextWrapPos();
        } else {
            ImGui::TextUnformatted(subtext);
        }
        ImGui::PopStyleColor();
        if (LauncherFonts::Small) ImGui::PopFont();
    }
    ImGui::EndGroup();
}

void RenderSettingRowDropdown(const char* label, const char* subtext, const char* combo_id,
                              int* current_idx, const char* const items[], int item_count,
                              bool* out_changed) {
    const float sc = s_widget_scale;
    float avail_w = ImGui::GetContentRegionAvail().x;
    bool side_by_side = (avail_w >= 430.0f * sc);
    float combo_w = side_by_side ? std::min(260.0f * sc, avail_w * 0.48f) : avail_w;
    float max_label_w = side_by_side ? (avail_w - combo_w - 14.0f * sc) : avail_w;

    DrawSettingLabel(label, subtext, max_label_w);

    if (side_by_side) {
        float target_x = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - combo_w;
        ImGui::SameLine();
        if (target_x > ImGui::GetCursorPosX()) {
            ImGui::SetCursorPosX(target_x);
        }
    } else {
        ImGui::Dummy(ImVec2(0, 4.0f * sc));
    }

    int safe_idx = (*current_idx >= 0 && *current_idx < item_count) ? *current_idx : 0;
    ImGui::SetNextItemWidth(combo_w);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f * sc, 6.0f * sc));
    if (ImGui::BeginCombo(combo_id, item_count > 0 ? items[safe_idx] : "")) {
        for (int i = 0; i < item_count; ++i) {
            bool is_selected = (safe_idx == i);
            if (ImGui::Selectable(items[i], is_selected)) {
                *current_idx = i;
                if (out_changed) *out_changed = true;
            }
            if (is_selected) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    ImGui::PopStyleVar();
}

void RenderSettingRowCheckbox(const char* label, const char* subtext, const char* chk_id,
                              bool* v, const char* chk_label, bool* out_changed) {
    const float sc = s_widget_scale;
    float avail_w = ImGui::GetContentRegionAvail().x;
    float box_sz = 24.0f * sc;
    float chk_area_w = box_sz + (chk_label ? 130.0f * sc : 0.0f);
    float max_label_w = avail_w - chk_area_w - 14.0f * sc;
    if (max_label_w < 60.0f * sc) max_label_w = 60.0f * sc;

    DrawSettingLabel(label, subtext, max_label_w);

    float target_x = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - chk_area_w;
    ImGui::SameLine();
    if (target_x > ImGui::GetCursorPosX()) {
        ImGui::SetCursorPosX(target_x);
    }

    ImVec2 cp = ImGui::GetCursorScreenPos();
    cp.y += 2.0f * sc;
    ImGui::InvisibleButton(chk_id, ImVec2(chk_area_w, box_sz));
    bool hovered = ImGui::IsItemHovered();
    if (ImGui::IsItemClicked()) {
        *v = !(*v);
        if (out_changed) *out_changed = true;
    }

    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (*v) {
        dl->AddRectFilled(cp, ImVec2(cp.x + box_sz, cp.y + box_sz), IM_COL32(0, 210, 255, 255));
        dl->AddRect(cp, ImVec2(cp.x + box_sz, cp.y + box_sz), IM_COL32(0, 210, 255, 255));
        ImFont* font = LauncherFonts::Regular ? LauncherFonts::Regular : ImGui::GetFont();
        float font_sz = 16.0f * sc;
        ImVec2 text_sz = font->CalcTextSizeA(font_sz, FLT_MAX, 0.0f, "X");
        float tx = cp.x + (box_sz - text_sz.x) * 0.5f;
        float ty = cp.y + (box_sz - text_sz.y) * 0.5f;
        dl->AddText(font, font_sz, ImVec2(tx, ty), IM_COL32(0, 0, 0, 255), "X");
    } else {
        dl->AddRectFilled(cp, ImVec2(cp.x + box_sz, cp.y + box_sz), IM_COL32(27, 27, 27, 255));
        dl->AddRect(cp, ImVec2(cp.x + box_sz, cp.y + box_sz),
                    hovered ? IM_COL32(0, 210, 255, 255) : IM_COL32(78, 78, 78, 255));
    }

    if (chk_label) {
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        dl->AddText(ImVec2(cp.x + box_sz + 8.0f * sc, cp.y + 4.0f * sc),
                    IM_COL32(160, 160, 160, 255), chk_label);
        if (LauncherFonts::Small) ImGui::PopFont();
    }
}

void RenderSettingRowSlider(const char* label, const char* subtext, const char* sld_id,
                            float* v, float min_v, float max_v, bool* out_changed) {
    const float sc = s_widget_scale;
    float avail_w = ImGui::GetContentRegionAvail().x;
    bool side_by_side = (avail_w >= 430.0f * sc);
    float sld_box_w = side_by_side ? std::min(240.0f * sc, avail_w * 0.48f) : avail_w;
    float max_label_w = side_by_side ? (avail_w - sld_box_w - 14.0f * sc) : avail_w;

    DrawSettingLabel(label, subtext, max_label_w);

    if (side_by_side) {
        float target_x = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - sld_box_w;
        ImGui::SameLine();
        if (target_x > ImGui::GetCursorPosX()) {
            ImGui::SetCursorPosX(target_x);
        }
    } else {
        ImGui::Dummy(ImVec2(0, 4.0f * sc));
    }

    float value_text_w = 52.0f * sc;
    ImGui::SetNextItemWidth(sld_box_w - value_text_w - 8.0f * sc);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f * sc, 6.0f * sc));
    if (ImGui::SliderFloat(sld_id, v, min_v, max_v, "")) {
        if (out_changed) *out_changed = true;
    }
    ImGui::PopStyleVar();

    ImGui::SameLine(0, 8.0f * sc);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorCyan());
    if (LauncherFonts::Regular) ImGui::PushFont(LauncherFonts::Regular);
    ImGui::Text("%.2fx", *v);
    if (LauncherFonts::Regular) ImGui::PopFont();
    ImGui::PopStyleColor();
}

void RenderSettingRowIntSlider(const char* label, const char* subtext, const char* sld_id,
                               int* v, int min_v, int max_v, const char* unit,
                               bool* out_changed) {
    const float sc = s_widget_scale;
    float avail_w = ImGui::GetContentRegionAvail().x;
    bool side_by_side = (avail_w >= 430.0f * sc);
    float sld_box_w = side_by_side ? std::min(240.0f * sc, avail_w * 0.48f) : avail_w;
    float max_label_w = side_by_side ? (avail_w - sld_box_w - 14.0f * sc) : avail_w;

    DrawSettingLabel(label, subtext, max_label_w);

    if (side_by_side) {
        float target_x = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - sld_box_w;
        ImGui::SameLine();
        if (target_x > ImGui::GetCursorPosX()) {
            ImGui::SetCursorPosX(target_x);
        }
    } else {
        ImGui::Dummy(ImVec2(0, 4.0f * sc));
    }

    float value_text_w = 76.0f * sc;
    ImGui::SetNextItemWidth(sld_box_w - value_text_w - 8.0f * sc);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f * sc, 6.0f * sc));
    if (ImGui::SliderInt(sld_id, v, min_v, max_v, "")) {
        if (out_changed) *out_changed = true;
    }
    ImGui::PopStyleVar();

    ImGui::SameLine(0, 8.0f * sc);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorCyan());
    if (LauncherFonts::Regular) ImGui::PushFont(LauncherFonts::Regular);
    if (*v == 0 && unit && std::string(unit).find("FPS") != std::string::npos) {
        ImGui::TextUnformatted("Uncapped");
    } else {
        ImGui::Text("%d%s", *v, unit ? unit : "");
    }
    if (LauncherFonts::Regular) ImGui::PopFont();
    ImGui::PopStyleColor();
}

void RenderSettingRowSteppedIntSlider(const char* label, const char* subtext, const char* sld_id,
                                      int* v, const int* steps, int step_count, const char* unit,
                                      bool* out_changed) {
    const float sc = s_widget_scale;
    float avail_w = ImGui::GetContentRegionAvail().x;
    bool side_by_side = (avail_w >= 430.0f * sc);
    float sld_box_w = side_by_side ? std::min(240.0f * sc, avail_w * 0.48f) : avail_w;
    float max_label_w = side_by_side ? (avail_w - sld_box_w - 14.0f * sc) : avail_w;

    DrawSettingLabel(label, subtext, max_label_w);

    if (side_by_side) {
        float target_x = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - sld_box_w;
        ImGui::SameLine();
        if (target_x > ImGui::GetCursorPosX()) {
            ImGui::SetCursorPosX(target_x);
        }
    } else {
        ImGui::Dummy(ImVec2(0, 4.0f * sc));
    }

    int idx = 0;
    if (steps && step_count > 0) {
        int best_diff = std::abs(*v - steps[0]);
        for (int i = 1; i < step_count; ++i) {
            int diff = std::abs(*v - steps[i]);
            if (diff < best_diff) {
                best_diff = diff;
                idx = i;
            }
        }
    }

    const float value_text_w = 76.0f * sc;
    const float slider_w = sld_box_w - value_text_w - 8.0f * sc;
    ImGui::SetNextItemWidth(slider_w);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f * sc, 6.0f * sc));
    if (ImGui::SliderInt(sld_id, &idx, 0, std::max(0, step_count - 1), "",
                         ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput)) {
        if (steps && step_count > 0) {
            const int new_val = steps[std::clamp(idx, 0, step_count - 1)];
            if (*v != new_val) {
                *v = new_val;
                if (out_changed) *out_changed = true;
            }
        }
    }
    const ImVec2 s_min = ImGui::GetItemRectMin();
    const ImVec2 s_max = ImGui::GetItemRectMax();
    ImGui::PopStyleVar();

    if (step_count > 1) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float grab_pad = 8.0f * sc;
        const float usable_w = std::max(1.0f, (s_max.x - s_min.x) - grab_pad * 2.0f);
        const float tick_y0 = s_max.y + 1.0f * sc;
        const float tick_y1 = s_max.y + 4.0f * sc;
        for (int i = 0; i < step_count; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(step_count - 1);
            const float tx = s_min.x + grab_pad + t * usable_w;
            const ImU32 col = (i == idx) ? IM_COL32(0, 210, 255, 220) : IM_COL32(90, 90, 90, 180);
            dl->AddLine(ImVec2(tx, tick_y0), ImVec2(tx, tick_y1), col, 1.0f * sc);
        }
    }

    ImGui::SameLine(0, 8.0f * sc);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorCyan());
    if (LauncherFonts::Regular) ImGui::PushFont(LauncherFonts::Regular);
    const int disp_val = (steps && step_count > 0) ? steps[std::clamp(idx, 0, step_count - 1)] : *v;
    ImGui::Text("%d%s", disp_val, unit ? unit : "");
    if (LauncherFonts::Regular) ImGui::PopFont();
    ImGui::PopStyleColor();
}

void RenderSettingRowResolution(const char* label, const char* subtext,
                                const char* id_w, const char* id_h,
                                int* w, int* h, bool* out_changed) {
    const float sc = s_widget_scale;
    float avail_w = ImGui::GetContentRegionAvail().x;
    float box_w = 78.0f * sc;
    float sep_w = 14.0f * sc;
    float total_w = box_w * 2.0f + sep_w + 14.0f * sc;
    bool side_by_side = (avail_w >= 430.0f * sc);
    float max_label_w = side_by_side ? (avail_w - total_w - 14.0f * sc) : avail_w;

    DrawSettingLabel(label, subtext, max_label_w);

    if (side_by_side) {
        float target_x = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - total_w;
        ImGui::SameLine();
        if (target_x > ImGui::GetCursorPosX()) {
            ImGui::SetCursorPosX(target_x);
        }
    } else {
        ImGui::Dummy(ImVec2(0, 4.0f * sc));
    }

    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f * sc, 6.0f * sc));
    ImGui::SetNextItemWidth(box_w);
    if (ImGui::InputInt(id_w, w, 0, 0)) {
        if (*w < 0) *w = 0;
        if (out_changed) *out_changed = true;
    }

    ImGui::SameLine(0, 4.0f * sc);
    ImGui::TextUnformatted("x");

    ImGui::SameLine(0, 4.0f * sc);
    ImGui::SetNextItemWidth(box_w);
    if (ImGui::InputInt(id_h, h, 0, 0)) {
        if (*h < 0) *h = 0;
        if (out_changed) *out_changed = true;
    }
    ImGui::PopStyleVar();
}

void DrawBadge(const char* text, ImU32 bg_col, ImU32 border_col, ImU32 text_col) {
    const float sc = s_widget_scale;
    if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
    ImVec2 txt_sz = ImGui::CalcTextSize(text);
    float pad_x = 10.0f * sc;
    float badge_w = txt_sz.x + pad_x * 2.0f;
    float badge_h = 22.0f * sc;

    ImVec2 bp = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(bp, ImVec2(bp.x + badge_w, bp.y + badge_h), bg_col);
    dl->AddRect(bp, ImVec2(bp.x + badge_w, bp.y + badge_h), border_col);
    dl->AddText(ImVec2(bp.x + pad_x, bp.y + (badge_h - txt_sz.y) * 0.5f), text_col, text);
    ImGui::Dummy(ImVec2(badge_w, badge_h));
    if (LauncherFonts::Small) ImGui::PopFont();
}

void DrawCalloutBanner(const char* id, const char* title, const char* body,
                       ImVec4 bg_col, ImVec4 border_col, ImVec4 title_col) {
    const float sc = s_widget_scale;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, bg_col);
    ImGui::PushStyleColor(ImGuiCol_Border, border_col);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.5f * sc);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * sc, 10.0f * sc));

    ImGuiChildFlags child_flags = ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_AutoResizeY;
    ImGui::BeginChild(id, ImVec2(0.0f, 0.0f), child_flags, ImGuiWindowFlags_NoScrollbar);

    if (title && title[0] != '\0') {
        if (LauncherFonts::Regular) ImGui::PushFont(LauncherFonts::Regular);
        ImGui::PushStyleColor(ImGuiCol_Text, title_col);
        ImGui::TextWrapped("%s", title);
        ImGui::PopStyleColor();
        if (LauncherFonts::Regular) ImGui::PopFont();
        if (body && body[0] != '\0') {
            ImGui::Dummy(ImVec2(0, 3.0f * sc));
        }
    }

    if (body && body[0] != '\0') {
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextSecondary());
        ImGui::TextWrapped("%s", body);
        ImGui::PopStyleColor();
        if (LauncherFonts::Small) ImGui::PopFont();
    }

    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
}

} // namespace rc::ui
