#pragma once

#include "../../libs/imgui/imgui.h"
#include "ui_theme.h"

namespace rc::ui {

void SetWidgetScale(float scale);
float GetWidgetScale();

void BeginSectionPanel(const char* id, const char* title, const char* desc = nullptr,
                       float custom_height = 0.0f, ImGuiWindowFlags extra_flags = 0);
void EndSectionPanel();

void DrawSettingLabel(const char* label, const char* subtext, float max_width = 0.0f);

void RenderSettingRowDropdown(const char* label, const char* subtext, const char* combo_id,
                              int* current_idx, const char* const items[], int item_count,
                              bool* out_changed);

void RenderSettingRowCheckbox(const char* label, const char* subtext, const char* chk_id,
                              bool* v, const char* chk_label, bool* out_changed);

void RenderSettingRowSlider(const char* label, const char* subtext, const char* sld_id,
                            float* v, float min_v, float max_v, bool* out_changed);

void RenderSettingRowIntSlider(const char* label, const char* subtext, const char* sld_id,
                               int* v, int min_v, int max_v, const char* unit,
                               bool* out_changed);

void RenderSettingRowSteppedIntSlider(const char* label, const char* subtext, const char* sld_id,
                                      int* v, const int* steps, int step_count, const char* unit,
                                      bool* out_changed);

void RenderSettingRowResolution(const char* label, const char* subtext,
                                const char* id_w, const char* id_h,
                                int* w, int* h, bool* out_changed);

void DrawBadge(const char* text, ImU32 bg_col, ImU32 border_col, ImU32 text_col);
void DrawCalloutBanner(const char* id, const char* title, const char* body,
                       ImVec4 bg_col, ImVec4 border_col, ImVec4 title_col);

} // namespace rc::ui
