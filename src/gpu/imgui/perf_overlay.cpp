// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: MIT

#include "perf_overlay.h"
#include "imgui_layer.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#include <imgui.h>

namespace ImGui::PerfOverlay {

namespace {

constexpr size_t kHistorySize = 120;
using Clock = std::chrono::steady_clock;

struct Telemetry {
    std::mutex mtx;
    std::atomic<bool> visible{false};
    bool initialized{false};

    // Present timing (rolling 0.5s window + frametime ring buffer)
    Clock::time_point last_present{};
    Clock::time_point window_start{};
    bool has_last_present{false};
    uint32_t window_total{0};
    uint32_t window_real{0};
    float output_fps{0.0f};
    float real_fps{0.0f};
    float last_ms{0.0f};
    float avg_ms{0.0f};
    std::array<float, kHistorySize> ft_history{};
    size_t ft_head{0};
    size_t ft_count{0};

    // Pipeline info
    uint32_t render_w{0};
    uint32_t render_h{0};
    uint32_t output_w{0};
    uint32_t output_h{0};
    char sr_name[64]{"Off"};
    char fg_name[64]{"Off"};
    bool fg_active{false};
};

Telemetry& GetState() {
    static Telemetry s;
    return s;
}

class PerfOverlayLayer final : public ImGui::Layer {
public:
    void Draw() override {
        auto& st = GetState();
        if (!st.visible.load(std::memory_order_relaxed)) {
            return;
        }

        float output_fps = 0.0f;
        float real_fps = 0.0f;
        float last_ms = 0.0f;
        float avg_ms = 0.0f;
        std::array<float, kHistorySize> graph{};
        float max_ms = 33.4f;
        uint32_t rw = 0, rh = 0, ow = 0, oh = 0;
        char sr[64]{};
        char fg[64]{};
        bool fg_active = false;
        {
            std::scoped_lock lk{st.mtx};
            output_fps = st.output_fps;
            real_fps = st.real_fps;
            last_ms = st.last_ms;
            avg_ms = st.avg_ms;
            rw = st.render_w;
            rh = st.render_h;
            ow = st.output_w;
            oh = st.output_h;
            std::memcpy(sr, st.sr_name, sizeof(sr));
            std::memcpy(fg, st.fg_name, sizeof(fg));
            fg_active = st.fg_active;

            const size_t n = st.ft_count;
            const size_t start = (st.ft_head + kHistorySize - n) % kHistorySize;
            float peak = 0.0f;
            for (size_t i = 0; i < kHistorySize; ++i) {
                if (i < n) {
                    const float v = st.ft_history[(start + i) % kHistorySize];
                    graph[i] = v;
                    peak = std::max(peak, v);
                } else {
                    graph[i] = 0.0f;
                }
            }
            if (peak > 0.0f) {
                max_ms = std::clamp(peak * 1.15f, 16.7f, 120.0f);
            }
        }

        const ImGuiIO& io = ImGui::GetIO();
        if (ow == 0 || oh == 0) {
            ow = static_cast<uint32_t>(std::max(0.0f, io.DisplaySize.x));
            oh = static_cast<uint32_t>(std::max(0.0f, io.DisplaySize.y));
        }

        constexpr ImGuiWindowFlags kFlags =
            ImGuiWindowFlags_NoDecoration |
            ImGuiWindowFlags_AlwaysAutoResize |
            ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoFocusOnAppearing |
            ImGuiWindowFlags_NoNav |
            ImGuiWindowFlags_NoInputs |
            ImGuiWindowFlags_NoMove;

        ImGui::SetNextWindowPos(ImVec2(14.0f, 14.0f), ImGuiCond_Always);
        ImGui::SetNextWindowBgAlpha(0.68f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f, 8.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(6.0f, 3.0f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.18f, 0.72f, 0.90f, 0.45f));

        if (ImGui::Begin("##RcPerfOverlay", nullptr, kFlags)) {
            // FPS line (large output FPS + smaller real FPS in parens when FG active)
            ImGui::SetWindowFontScale(1.25f);
            ImGui::TextColored(ImVec4(0.35f, 0.90f, 1.0f, 1.0f), "%.0f FPS", output_fps);
            if (fg_active) {
                ImGui::SameLine(0.0f, 6.0f);
                ImGui::SetWindowFontScale(0.82f);
                const float base_y = ImGui::GetCursorPosY();
                ImGui::SetCursorPosY(base_y + 4.0f);
                ImGui::TextColored(ImVec4(0.75f, 0.80f, 0.85f, 0.92f), "(%.0f real)", real_fps);
                ImGui::SetCursorPosY(base_y);
            }
            ImGui::SetWindowFontScale(1.0f);

            ImGui::SameLine(0.0f, 12.0f);
            ImGui::TextColored(ImVec4(0.82f, 0.86f, 0.90f, 0.95f), "%.1f ms", last_ms);

            // Compact frametime graph
            ImGui::PushStyleColor(ImGuiCol_PlotLines, ImVec4(0.25f, 0.85f, 1.0f, 0.95f));
            ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.06f, 0.08f, 0.11f, 0.75f));
            ImGui::PlotLines("##ft", graph.data(), static_cast<int>(kHistorySize), 0, nullptr,
                             0.0f, max_ms, ImVec2(210.0f, 34.0f));
            ImGui::PopStyleColor(2);

            // Resolution & backends
            ImGui::SetWindowFontScale(0.88f);
            if (rw > 0 && rh > 0) {
                if (rw == ow && rh == oh) {
                    ImGui::Text("Res: %ux%u (Native)", ow, oh);
                } else {
                    ImGui::Text("Res: %ux%u -> %ux%u", rw, rh, ow, oh);
                }
            } else {
                ImGui::Text("Res: %ux%u", ow, oh);
            }
            ImGui::Text("SR:  %s", sr[0] ? sr : "Off");
            if (fg_active) {
                ImGui::Text("FG:  %s", fg[0] ? fg : "Active");
            } else {
                ImGui::TextColored(ImVec4(0.58f, 0.63f, 0.68f, 0.9f), "FG:  Off");
            }
            ImGui::SetWindowFontScale(1.0f);
        }
        ImGui::End();

        ImGui::PopStyleColor();
        ImGui::PopStyleVar(3);
    }

    bool ShouldKeepDrawing() override {
        return false; // Never force extra redraws on its own
    }
};

PerfOverlayLayer& GetLayer() {
    static PerfOverlayLayer layer;
    return layer;
}

} // namespace

void EnsureRegistered() {
    auto& st = GetState();
    std::scoped_lock lk{st.mtx};
    if (st.initialized) {
        return;
    }
    st.initialized = true;
    if (const char* env = std::getenv("RC_PERF_OVERLAY"); env && env[0] == '1') {
        st.visible.store(true, std::memory_order_relaxed);
    }
    ImGui::Layer::AddLayer(&GetLayer());
}

void Toggle() {
    auto& st = GetState();
    const bool next = !st.visible.load(std::memory_order_relaxed);
    st.visible.store(next, std::memory_order_relaxed);
}

bool IsVisible() {
    return GetState().visible.load(std::memory_order_relaxed);
}

void RecordPresent(bool is_generated_frame) {
    auto& st = GetState();
    const auto now = Clock::now();
    std::scoped_lock lk{st.mtx};
    if (st.has_last_present) {
        const float dt_ms =
            std::chrono::duration<float, std::milli>(now - st.last_present).count();
        if (dt_ms > 0.05f && dt_ms < 2000.0f) {
            st.last_ms = dt_ms;
            st.ft_history[st.ft_head] = dt_ms;
            st.ft_head = (st.ft_head + 1) % kHistorySize;
            if (st.ft_count < kHistorySize) {
                ++st.ft_count;
            }
        }
    } else {
        st.has_last_present = true;
        st.window_start = now;
    }
    st.last_present = now;
    ++st.window_total;
    if (!is_generated_frame) {
        ++st.window_real;
    }
    const double elapsed = std::chrono::duration<double>(now - st.window_start).count();
    if (elapsed >= 0.5) {
        st.output_fps = static_cast<float>(st.window_total / elapsed);
        st.real_fps = static_cast<float>(st.window_real / elapsed);
        if (st.window_total > 0) {
            st.avg_ms = static_cast<float>((elapsed * 1000.0) / st.window_total);
        }
        st.window_total = 0;
        st.window_real = 0;
        st.window_start = now;
    }
}

void RecordUpscaleInfo(uint32_t render_w, uint32_t render_h,
                       uint32_t output_w, uint32_t output_h,
                       const char* sr_name) {
    auto& st = GetState();
    std::scoped_lock lk{st.mtx};
    st.render_w = render_w;
    st.render_h = render_h;
    st.output_w = output_w;
    st.output_h = output_h;
    std::snprintf(st.sr_name, sizeof(st.sr_name), "%s", sr_name ? sr_name : "Off");
}

void RecordFgInfo(bool active, const char* fg_name) {
    auto& st = GetState();
    std::scoped_lock lk{st.mtx};
    st.fg_active = active;
    std::snprintf(st.fg_name, sizeof(st.fg_name), "%s",
                  (active && fg_name && fg_name[0]) ? fg_name : "Off");
}

} // namespace ImGui::PerfOverlay
