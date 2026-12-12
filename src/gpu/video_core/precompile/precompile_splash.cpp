// SPDX-FileCopyrightText: Copyright 2026 ReCasted Contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/precompile/precompile_splash.h"

#include <algorithm>
#include <cstdio>
#include <imgui.h>

namespace VideoCore::Precompile {

PrecompileSplashLayer::PrecompileSplashLayer(PrecompileProgress& progress) : progress_{progress} {}

void PrecompileSplashLayer::Draw() {
    const auto& io = ImGui::GetIO();
    const float w = std::max(io.DisplaySize.x, 640.0f);
    const float h = std::max(io.DisplaySize.y, 360.0f);

    // Subtle dark backdrop so any residual frame contents stay unobtrusive.
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0.0f, 0.0f), ImVec2(w, h),
                                                  IM_COL32(10, 12, 18, 245));

    const float card_w = std::clamp(w * 0.56f, 440.0f, 680.0f);
    const float card_h = 215.0f;
    ImGui::SetNextWindowPos(ImVec2((w - card_w) * 0.5f, (h - card_h) * 0.5f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(card_w, card_h), ImGuiCond_Always);

    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 10.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(24.0f, 20.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.5f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.08f, 0.09f, 0.13f, 0.98f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.18f, 0.58f, 0.88f, 0.85f));

    constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                       ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse |
                                       ImGuiWindowFlags_NoSavedSettings;

    if (ImGui::Begin("##PrecompileSplash", nullptr, flags)) {
        const auto phase = progress_.phase.load(std::memory_order_acquire);
        const u32 done = progress_.step_done.load(std::memory_order_relaxed);
        const u32 total = progress_.step_total.load(std::memory_order_relaxed);
        const bool cancelling = progress_.cancel_requested.load(std::memory_order_relaxed);

        // Title
        const char* title = "ReCasted — Shader Preparation";
        ImGui::SetWindowFontScale(1.18f);
        const float title_w = ImGui::CalcTextSize(title).x;
        ImGui::SetCursorPosX(std::max(0.0f, (card_w - title_w) * 0.5f));
        ImGui::TextColored(ImVec4(0.88f, 0.94f, 1.0f, 1.0f), "%s", title);
        ImGui::SetWindowFontScale(1.0f);

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
        ImGui::Spacing();

        const char* step_desc = "Preparing shader cache...";
        if (cancelling || phase == PrecompilePhase::Cancelling) {
            step_desc = "Cancelling and saving progress...";
        } else {
            switch (phase) {
            case PrecompilePhase::ScanningArchives:
                step_desc = "Scanning game archives (eboot / asset_archive)...";
                break;
            case PrecompilePhase::Stage1Spirv:
                step_desc = "Step 1/2 — Translating shaders (SPIR-V)";
                break;
            case PrecompilePhase::Stage2LoadModules:
                step_desc = "Step 2/2 — Loading shader modules";
                break;
            case PrecompilePhase::Stage2Pipelines:
                step_desc = "Step 2/2 — Compiling Vulkan pipelines";
                break;
            case PrecompilePhase::WarmUpLoadModules:
                step_desc = "WarmUp — Loading cached shader modules";
                break;
            case PrecompilePhase::WarmUpPipelines:
                step_desc = "WarmUp — Warming up Vulkan pipelines";
                break;
            case PrecompilePhase::Finalizing:
                step_desc = "Finalizing Vulkan pipeline cache...";
                break;
            default:
                break;
            }
        }

        char count_buf[64]{};
        if (total > 0 &&
            (phase == PrecompilePhase::ScanningArchives || phase == PrecompilePhase::Stage1Spirv ||
             phase == PrecompilePhase::Stage2LoadModules ||
             phase == PrecompilePhase::Stage2Pipelines ||
             phase == PrecompilePhase::WarmUpLoadModules ||
             phase == PrecompilePhase::WarmUpPipelines)) {
            const u32 clamped_done = std::min(done, total);
            std::snprintf(count_buf, sizeof(count_buf), "%u / %u", clamped_done, total);
        }

        ImGui::TextUnformatted(step_desc);
        if (count_buf[0] != '\0') {
            const float cw = ImGui::CalcTextSize(count_buf).x;
            ImGui::SameLine(std::max(0.0f, card_w - 24.0f - cw));
            ImGui::TextColored(ImVec4(0.65f, 0.85f, 1.0f, 1.0f), "%s", count_buf);
        }

        ImGui::Spacing();

        float frac = 0.0f;
        if (total > 0) {
            frac = std::clamp(static_cast<float>(done) / static_cast<float>(total), 0.0f, 1.0f);
        } else if (phase == PrecompilePhase::Finalizing) {
            frac = 1.0f;
        }
        char pct_buf[32];
        std::snprintf(pct_buf, sizeof(pct_buf), "%d%%", static_cast<int>(frac * 100.0f + 0.5f));

        ImGui::PushStyleColor(ImGuiCol_PlotHistogram, ImVec4(0.18f, 0.62f, 0.94f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.15f, 0.17f, 0.23f, 1.0f));
        ImGui::ProgressBar(frac, ImVec2(-1.0f, 22.0f), pct_buf);
        ImGui::PopStyleColor(2);

        ImGui::Spacing();

        const auto now = std::chrono::steady_clock::now();
        const auto elapsed_sec = std::max<s64>(
            0, std::chrono::duration_cast<std::chrono::seconds>(now - progress_.start_time)
                   .count());
        const s64 mins = elapsed_sec / 60;
        const s64 secs = elapsed_sec % 60;

        char footer[128];
        std::snprintf(footer, sizeof(footer),
                      progress_.is_warmup
                          ? "Elapsed: %02lld:%02lld   |   Loading pipeline cache (Esc to skip)"
                          : "Elapsed: %02lld:%02lld   |   One-time setup (resumes next launch if skipped)",
                      static_cast<long long>(mins), static_cast<long long>(secs));
        ImGui::SetWindowFontScale(0.9f);
        ImGui::TextColored(ImVec4(0.65f, 0.68f, 0.75f, 1.0f), "%s", footer);
        ImGui::SetWindowFontScale(1.0f);

        ImGui::Spacing();
        ImGui::Spacing();

        const float btn_w = 150.0f;
        const float btn_h = 30.0f;
        ImGui::SetCursorPosX(std::max(0.0f, (card_w - btn_w) * 0.5f));
        ImGui::BeginDisabled(cancelling);
        if (ImGui::Button(cancelling ? "Stopping..." : "Skip (Esc)", ImVec2(btn_w, btn_h))) {
            progress_.cancel_requested.store(true, std::memory_order_release);
        }
        ImGui::EndDisabled();
    }
    ImGui::End();

    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
}

} // namespace VideoCore::Precompile
