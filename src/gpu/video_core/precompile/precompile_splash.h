// SPDX-FileCopyrightText: Copyright 2026 ReCasted Contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include "common/types.h"
#include "imgui/imgui_layer.h"

namespace VideoCore::Precompile {

enum class PrecompilePhase : u8 {
    Idle = 0,
    ScanningArchives,
    Stage1Spirv,
    Stage2LoadModules,
    Stage2Pipelines,
    WarmUpLoadModules,
    WarmUpPipelines,
    Finalizing,
    Cancelling,
};

struct PrecompileProgress {
    std::atomic<PrecompilePhase> phase{PrecompilePhase::Idle};
    std::atomic<u32> step_done{0};
    std::atomic<u32> step_total{0};
    std::atomic<bool> cancel_requested{false};
    std::atomic<bool> finished{false};
    bool is_warmup{false};
    std::chrono::steady_clock::time_point start_time{};
};

class PrecompileSplashLayer final : public ImGui::Layer {
public:
    explicit PrecompileSplashLayer(PrecompileProgress& progress);
    ~PrecompileSplashLayer() override = default;

    void Draw() override;
    bool ShouldKeepDrawing() override {
        return !progress_.finished.load(std::memory_order_acquire);
    }

private:
    PrecompileProgress& progress_;
};

} // namespace VideoCore::Precompile
