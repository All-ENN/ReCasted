// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: MIT
//
// Lightweight F10-toggled ImGui runtime overlay displaying FPS (plus real FPS when
// Frame Generation is active), frametime graph, render -> output resolution, and
// active upscaler / Frame Generation backend names.

#pragma once

#include <cstdint>

namespace ImGui::PerfOverlay {

void EnsureRegistered();
void Toggle();
bool IsVisible();

void RecordPresent(bool is_generated_frame);
void RecordUpscaleInfo(uint32_t render_w, uint32_t render_h,
                       uint32_t output_w, uint32_t output_h,
                       const char* sr_name);
void RecordFgInfo(bool active, const char* fg_name);

} // namespace ImGui::PerfOverlay
