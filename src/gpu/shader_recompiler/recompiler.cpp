// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging/classes.h"
#include "shader_recompiler/frontend/control_flow_graph.h"
#include "shader_recompiler/frontend/decode.h"
#include "shader_recompiler/frontend/structured_control_flow.h"
#include "shader_recompiler/frontend/translate/translate.h"
#include "shader_recompiler/ir/passes/ir_passes.h"
#include "shader_recompiler/ir/post_order.h"
#include "shader_recompiler/ir/program.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/recompiler.h"

namespace Shader {

IR::BlockList GenerateBlocks(const IR::AbstractSyntaxList& syntax_list) {
    size_t num_syntax_blocks{};
    for (const auto& [_, type] : syntax_list) {
        if (type == IR::AbstractSyntaxNode::Type::Block) {
            ++num_syntax_blocks;
        }
    }
    IR::BlockList blocks{};
    blocks.reserve(num_syntax_blocks);
    for (const auto& [data, type] : syntax_list) {
        if (type == IR::AbstractSyntaxNode::Type::Block) {
            blocks.push_back(data.block);
        }
    }
    return blocks;
}

void EmitControlFlowGraph(IR::Program& program, Pools& pools, Gcn::CFG& cfg,
                          RuntimeInfo& runtime_info, const Profile& profile) {
    Gcn::Translator translator{program.info, runtime_info, profile};
    for (auto& block : cfg) {
        const u32 start = block.begin_index;
        const u32 size = block.end_index - start + 1;
        auto* ir_block = pools.block_pool.Create(pools.inst_pool);
        ir_block->cfg_block = &block;
        block.ir_block = ir_block;
        translator.Translate(ir_block, block.begin, block.cond,
                             std::span{program.ins_list}.subspan(start, size));
        program.blocks.push_back(ir_block);
    }
    translator.EmitPrologue(program.blocks.front());
    ASSERT_MSG(!program.info.translation_failed, "Shader translation has failed");
    for (auto& block : cfg) {
        auto* ir_block = block.ir_block;
        if (block.branch_true) {
            auto* true_block = block.branch_true->ir_block;
            ir_block->AddBranch(true_block);
        }
        if (block.branch_false) {
            auto* false_block = block.branch_false->ir_block;
            ir_block->AddBranch(false_block);
        }
    }
    program.post_order_blocks = Shader::IR::PostOrder(program.blocks.front());
}

static void RunFrontendCapture(const std::span<const u32>& code, Pools& pools,
                               Common::ObjectPool<Gcn::Block>& gcn_block_pool,
                               std::optional<Gcn::CFG>& cfg, IR::Program& program,
                               RuntimeInfo& runtime_info, const Profile& profile) {
    // Ensure first instruction is expected.
    constexpr u32 token_mov_vcchi = 0xBEEB03FF;
    if (code[0] != token_mov_vcchi) {
        LOG_WARNING(Render_Recompiler, "First instruction is not s_mov_b32 vcc_hi, #imm");
    }

    Gcn::GcnCodeSlice slice(code.data(), code.data() + code.size());
    Gcn::GcnDecodeContext decoder;

    // Decode and save instructions
    program.ins_list.reserve(code.size());
    while (!slice.atEnd()) {
        program.ins_list.emplace_back(decoder.decodeInstruction(slice));
    }

    // Clear any previous pooled data.
    pools.ReleaseContents();

    // Create control flow graph
    cfg.emplace(gcn_block_pool, program.ins_list);
    EmitControlFlowGraph(program, pools, *cfg, runtime_info, profile);

    // On NVIDIA GPUs HW interpolation of clip distance values seems broken, and we need to emulate
    // it with expensive discard in PS.
    Shader::InjectClipDistanceAttributes(program, runtime_info);

    // Run optimization passes on unstructured graph
    if (!profile.support_float64) {
        Shader::Optimization::LowerFp64ToFp32(program);
    }
    Shader::Optimization::SsaRewritePass(program);
    Shader::Optimization::ConstantPropagationPass(program.post_order_blocks);
    Shader::Optimization::ReadLaneEliminationPass(program);
    if (program.info.sw_stage == SwStage::TessellationControl) {
        Shader::Optimization::TessellationPreprocess(program, runtime_info);
        Shader::Optimization::HullShaderTransform(program, runtime_info);
    } else if (program.info.sw_stage == SwStage::TessellationEval) {
        Shader::Optimization::TessellationPreprocess(program, runtime_info);
        Shader::Optimization::DomainShaderTransform(program, runtime_info);
    }
    Shader::Optimization::RingAccessElimination(program, runtime_info);
    Shader::IR::DumpProgram(program, program.info, "pre-res-discover.");
    auto resources = Shader::Optimization::ResourceDiscoverPass(program, profile);
    Shader::Optimization::FlattenExtendedUserdataPass(program);
    if (program.info.skip_srt_refresh && program.info.srt_info.walker_func != nullptr) {
        // Phase-1 SRT discovery only: walker_func was generated without reading guest SRT
        // memory; ResourcePatchingPass must run once flat_ud is captured on the draw thread.
        return;
    }
    Shader::IR::DumpProgram(program, program.info, "pre-res-patch.");
    Shader::Optimization::ResourcePatchingPass(program.info, resources, profile);
}

static void RunBackendStructurize(Pools& pools, Gcn::CFG& cfg, IR::Program& program,
                                  RuntimeInfo& runtime_info, const Profile& profile) {
    Shader::Optimization::LowerBufferFormatToRaw(program);
    Shader::Optimization::SharedMemorySimplifyPass(program, profile);
    Shader::Optimization::SharedMemoryToStoragePass(program, runtime_info, profile);
    Shader::Optimization::LowerUserClipPlanes(program, runtime_info);
    Shader::Optimization::PhiSimplificationPass(program);
    Shader::Optimization::InverseBallotEliminationPass(program);
    Shader::IR::DumpProgram(program, program.info, "pre-lower-phi.");

    // Prepare for structurization by clearing flow graph and lowering phis
    for (auto* ir_block : program.blocks) {
        ir_block->imm_predecessors.clear();
        ir_block->imm_successors.clear();
        ir_block->ssa_state.Reset();
    }
    Shader::Optimization::LowerPhisToRegsPass(program);

    // Structurize control flow graph and create program.
    program.syntax_list = Shader::Gcn::BuildASL(pools, cfg, program.info);
    program.blocks = GenerateBlocks(program.syntax_list);
    program.post_order_blocks = Shader::IR::PostOrder(program.syntax_list.front().data.block);

    // Run optimization passes on structured graph
    Shader::Optimization::SsaRepairPass(program);
    Shader::Optimization::SsaRewritePass(program);
    Shader::Optimization::SharedMemoryBarrierPass(program, runtime_info, profile);
    Shader::Optimization::DeadCodeEliminationPass(program);
    Shader::Optimization::LowerWave64BallotPass(program, runtime_info, profile);
    Shader::Optimization::LowerHardwareIntrinsics(program);
    Shader::Optimization::ConstantPropagationPass(program.post_order_blocks);
    Shader::Optimization::DeadCodeEliminationPass(program);
    Shader::Optimization::CollectShaderInfoPass(program, profile);
    Shader::IR::DumpProgram(program, program.info);
}

IR::Program TranslateProgram(const std::span<const u32>& code, Pools& pools, Info& info,
                             RuntimeInfo& runtime_info, const Profile& profile) {
    Common::ObjectPool<Gcn::Block> gcn_block_pool{64};
    std::optional<Gcn::CFG> cfg{};
    IR::Program program{info};
    RunFrontendCapture(code, pools, gcn_block_pool, cfg, program, runtime_info, profile);
    RunBackendStructurize(pools, *cfg, program, runtime_info, profile);
    return program;
}

FrontendPrescan PrescanStage(std::span<const u32> code, SwStage l_stage) {
    FrontendPrescan out{};
    Gcn::GcnCodeSlice slice(code.data(), code.data() + code.size());
    Gcn::GcnDecodeContext decoder;
    while (!slice.atEnd()) {
        const Gcn::GcnInst inst = decoder.decodeInstruction(slice);
        if (inst.opcode == Gcn::Opcode::S_SWAPPC_B64) {
            out.has_fetch_shader = true;
            out.fetch_shader_sgpr_base = inst.src[0].code;
            continue;
        }
        if (l_stage == SwStage::Fragment && inst.category == Gcn::InstCategory::Export) {
            const auto target = static_cast<IR::Attribute>(inst.control.exp.target);
            if (IR::IsMrt(target)) {
                out.mrt_mask |= static_cast<u8>(1u << static_cast<u8>(target));
            }
            continue;
        }
        if (inst.category == Gcn::InstCategory::ScalarMemory &&
            inst.opcode != Gcn::Opcode::S_MEMTIME && inst.opcode != Gcn::Opcode::S_DCACHE_INV) {
            out.uses_smrd = true;
            continue;
        }
        if (inst.category == Gcn::InstCategory::DataShare && inst.control.ds.gds != 0) {
            out.maybe_writes_storage = true;
            continue;
        }
        if (inst.category == Gcn::InstCategory::VectorMemory) {
            using Op = Gcn::Opcode;
            switch (inst.opcode) {
            case Op::BUFFER_STORE_FORMAT_X:
            case Op::BUFFER_STORE_FORMAT_XY:
            case Op::BUFFER_STORE_FORMAT_XYZ:
            case Op::BUFFER_STORE_FORMAT_XYZW:
            case Op::TBUFFER_STORE_FORMAT_X:
            case Op::TBUFFER_STORE_FORMAT_XY:
            case Op::TBUFFER_STORE_FORMAT_XYZ:
            case Op::TBUFFER_STORE_FORMAT_XYZW:
            case Op::BUFFER_STORE_BYTE:
            case Op::BUFFER_STORE_SHORT:
            case Op::BUFFER_STORE_DWORD:
            case Op::BUFFER_STORE_DWORDX2:
            case Op::BUFFER_STORE_DWORDX3:
            case Op::BUFFER_STORE_DWORDX4:
            case Op::BUFFER_ATOMIC_SWAP:
            case Op::BUFFER_ATOMIC_CMPSWAP:
            case Op::BUFFER_ATOMIC_ADD:
            case Op::BUFFER_ATOMIC_SUB:
            case Op::BUFFER_ATOMIC_SMIN:
            case Op::BUFFER_ATOMIC_UMIN:
            case Op::BUFFER_ATOMIC_SMAX:
            case Op::BUFFER_ATOMIC_UMAX:
            case Op::BUFFER_ATOMIC_AND:
            case Op::BUFFER_ATOMIC_OR:
            case Op::BUFFER_ATOMIC_XOR:
            case Op::BUFFER_ATOMIC_INC:
            case Op::BUFFER_ATOMIC_DEC:
            case Op::BUFFER_ATOMIC_FCMPSWAP:
            case Op::BUFFER_ATOMIC_FMIN:
            case Op::BUFFER_ATOMIC_FMAX:
            case Op::BUFFER_ATOMIC_SWAP_X2:
            case Op::BUFFER_ATOMIC_CMPSWAP_X2:
            case Op::BUFFER_ATOMIC_ADD_X2:
            case Op::BUFFER_ATOMIC_SUB_X2:
            case Op::BUFFER_ATOMIC_SMIN_X2:
            case Op::BUFFER_ATOMIC_UMIN_X2:
            case Op::BUFFER_ATOMIC_SMAX_X2:
            case Op::BUFFER_ATOMIC_UMAX_X2:
            case Op::BUFFER_ATOMIC_AND_X2:
            case Op::BUFFER_ATOMIC_OR_X2:
            case Op::BUFFER_ATOMIC_XOR_X2:
            case Op::BUFFER_ATOMIC_INC_X2:
            case Op::BUFFER_ATOMIC_DEC_X2:
            case Op::BUFFER_ATOMIC_FCMPSWAP_X2:
            case Op::BUFFER_ATOMIC_FMIN_X2:
            case Op::BUFFER_ATOMIC_FMAX_X2:
            case Op::IMAGE_STORE:
            case Op::IMAGE_STORE_MIP:
            case Op::IMAGE_STORE_PCK:
            case Op::IMAGE_STORE_MIP_PCK:
            case Op::IMAGE_ATOMIC_SWAP:
            case Op::IMAGE_ATOMIC_CMPSWAP:
            case Op::IMAGE_ATOMIC_ADD:
            case Op::IMAGE_ATOMIC_SUB:
            case Op::IMAGE_ATOMIC_SMIN:
            case Op::IMAGE_ATOMIC_UMIN:
            case Op::IMAGE_ATOMIC_SMAX:
            case Op::IMAGE_ATOMIC_UMAX:
            case Op::IMAGE_ATOMIC_AND:
            case Op::IMAGE_ATOMIC_OR:
            case Op::IMAGE_ATOMIC_XOR:
            case Op::IMAGE_ATOMIC_INC:
            case Op::IMAGE_ATOMIC_DEC:
            case Op::IMAGE_ATOMIC_FCMPSWAP:
            case Op::IMAGE_ATOMIC_FMIN:
            case Op::IMAGE_ATOMIC_FMAX:
                out.maybe_writes_storage = true;
                break;
            default:
                break;
            }
        }
    }
    return out;
}

void TranslateProgramBegin(std::span<const u32> code, StageCompileSession& session,
                           const Profile& profile) {
    session.ir_program.emplace(session.info);
    RunFrontendCapture(code, session.pools, session.gcn_block_pool, session.cfg,
                       *session.ir_program, session.runtime_info, profile);
}

void TranslateProgramFinish(StageCompileSession& session, const Profile& profile) {
    RunBackendStructurize(session.pools, *session.cfg, *session.ir_program, session.runtime_info,
                          profile);
}

} // namespace Shader
