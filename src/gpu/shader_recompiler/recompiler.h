// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <optional>
#include <span>

#include "common/object_pool.h"
#include "shader_recompiler/frontend/control_flow_graph.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/ir/basic_block.h"
#include "shader_recompiler/ir/program.h"
#include "shader_recompiler/runtime_info.h"

namespace Shader {

struct Profile;

struct Pools {
    static constexpr u32 InstPoolSize = 8192;
    static constexpr u32 BlockPoolSize = 32;

    Common::ObjectPool<IR::Inst> inst_pool;
    Common::ObjectPool<IR::Block> block_pool;

    explicit Pools() : inst_pool{InstPoolSize}, block_pool{BlockPoolSize} {}

    void ReleaseContents() {
        block_pool.ReleaseContents();
        inst_pool.ReleaseContents();
    }
};

struct StageCompileSession {
    Info info{};
    std::array<u32, NUM_USER_DATA_REGS> user_data_copy{};
    RuntimeInfo runtime_info{};
    Pools pools{};
    Common::ObjectPool<Gcn::Block> gcn_block_pool{64};
    std::optional<Gcn::CFG> cfg{};
    std::optional<IR::Program> ir_program{};

    StageCompileSession(HwStage stage, SwStage l_stage, const ShaderParams& params,
                        const RuntimeInfo& ri)
        : info{stage, l_stage, params}, runtime_info{ri} {
        const size_t n = std::min<size_t>(params.user_data.size(), user_data_copy.size());
        std::copy_n(params.user_data.data(), n, user_data_copy.data());
        info.user_data = std::span<const u32>{user_data_copy.data(), n};
        info.RefreshFlatBuf();
    }

    StageCompileSession(const StageCompileSession&) = delete;
    StageCompileSession& operator=(const StageCompileSession&) = delete;
    StageCompileSession(StageCompileSession&&) = delete;
    StageCompileSession& operator=(StageCompileSession&&) = delete;
};

[[nodiscard]] IR::Program TranslateProgram(const std::span<const u32>& code, Pools& pools,
                                           Info& info, RuntimeInfo& runtime_info,
                                           const Profile& profile);

struct FrontendPrescan {
    u8 mrt_mask{};
    bool has_fetch_shader{};
    u32 fetch_shader_sgpr_base{};
    bool maybe_writes_storage{};
    bool uses_smrd{};
};

[[nodiscard]] FrontendPrescan PrescanStage(std::span<const u32> code, SwStage l_stage);

void TranslateProgramBegin(std::span<const u32> code, StageCompileSession& session,
                           const Profile& profile);
void TranslateProgramFinish(StageCompileSession& session, const Profile& profile);

} // namespace Shader
