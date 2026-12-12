// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#define SPV_ENABLE_UTILITY_CODE
#include <spirv/unified1/spirv.hpp>

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <limits>
#include <span>
#include <thread>
#include <vector>
#include <tsl/robin_map.h>
#include <xxhash.h>

#include "common/elf_info.h"
#include "common/path_util.h"
#include "common/serdes.h"
#include "common/thread.h"
#include "core/emulator_settings.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/info.h"
#include "video_core/cache_storage.h"
#include "video_core/precompile/precompile_manager.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_pipeline_serialization.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

static_assert(sizeof(Shader::InfoPersistent) == 7768);
static_assert(sizeof(Shader::PersistentSrtInfo) == 24);
static_assert(sizeof(Shader::RuntimeInfo) == 184);
static_assert(offsetof(Shader::RuntimeInfo, hw) == 40);
static_assert(sizeof(Shader::HwFragmentRuntimeInfo) == 144);
static_assert(sizeof(Shader::BufferSpecialization) == 12);
static_assert(sizeof(Vulkan::GraphicsPipelineKey) == 344);
static_assert(offsetof(Vulkan::GraphicsPipelineKey, color_buffers) == 184);

namespace Vulkan {

namespace {

constexpr s32 CommutingAtomicOpBit(spv::Op op) noexcept {
    switch (op) {
    case spv::Op::OpAtomicSMin:
        return 0;
    case spv::Op::OpAtomicUMin:
        return 1;
    case spv::Op::OpAtomicFMinEXT:
        return 2;
    case spv::Op::OpAtomicSMax:
        return 3;
    case spv::Op::OpAtomicUMax:
        return 4;
    case spv::Op::OpAtomicFMaxEXT:
        return 5;
    case spv::Op::OpAtomicIAdd:
        return 6;
    case spv::Op::OpAtomicAnd:
        return 7;
    case spv::Op::OpAtomicOr:
        return 8;
    case spv::Op::OpAtomicXor:
        return 9;
    default:
        return -1;
    }
}

constexpr bool IsPointerForwardOp(spv::Op op) noexcept {
    switch (op) {
    case spv::Op::OpAccessChain:
    case spv::Op::OpInBoundsAccessChain:
    case spv::Op::OpPtrAccessChain:
    case spv::Op::OpInBoundsPtrAccessChain:
    case spv::Op::OpCopyObject:
        return true;
    default:
        return false;
    }
}

template <typename Fn>
void ForEachFunctionOperandId(spv::Op op, std::span<const u32> spv, size_t off, u32 wc,
                              u32 op_start, Fn&& fn) {
    auto emit_range = [&](u32 begin, u32 end) {
        const u32 hi = std::min(end, wc);
        for (u32 k = begin; k < hi; ++k) {
            fn(k, spv[off + k]);
        }
    };
    switch (op) {
    case spv::Op::OpFunction:
    case spv::Op::OpFunctionParameter:
    case spv::Op::OpFunctionEnd:
    case spv::Op::OpLabel:
    case spv::Op::OpLine:
    case spv::Op::OpNoLine:
        return;
    case spv::Op::OpExtInst:
        emit_range(3, 4);
        emit_range(5, wc);
        return;
    case spv::Op::OpVectorShuffle:
    case spv::Op::OpCompositeInsert:
        emit_range(3, 5);
        return;
    case spv::Op::OpCompositeExtract:
        emit_range(3, 4);
        return;
    case spv::Op::OpSelectionMerge:
        emit_range(1, 2);
        return;
    case spv::Op::OpLoopMerge:
        emit_range(1, 3);
        return;
    case spv::Op::OpBranchConditional:
        emit_range(1, 4);
        return;
    case spv::Op::OpLifetimeStart:
    case spv::Op::OpLifetimeStop:
        emit_range(1, 2);
        return;
    case spv::Op::OpLoad:
        emit_range(3, 4);
        return;
    case spv::Op::OpStore:
    case spv::Op::OpCopyMemory:
        emit_range(1, 3);
        return;
    case spv::Op::OpCopyMemorySized:
        emit_range(1, 4);
        return;
    default:
        emit_range(op_start, wc);
        return;
    }
}

bool ValidatePreloadDescriptorBindings(
    std::span<const Shader::Info* const, MaxShaderStages> stage_infos,
    std::span<const Shader::Backend::Bindings, MaxShaderStages> stage_starts,
    std::span<const bool, MaxShaderStages> stage_has_bindings) noexcept {
    u32 expected_uni = 0;
    u32 expected_buf = 0;
    for (size_t s = 0; s < MaxShaderStages; ++s) {
        const auto* info = stage_infos[s];
        if (!info) {
            continue;
        }
        if (stage_has_bindings[s] && (stage_starts[s].unified != expected_uni ||
                                      stage_starts[s].buffer != expected_buf)) {
            return false;
        }
        expected_buf += static_cast<u32>(info->buffers.size());
        expected_uni += static_cast<u32>(info->buffers.size() + info->samplers.size());
        for (const auto& img : info->images) {
            expected_uni += img.NumBindings(*info);
        }
    }
    return true;
}

} // namespace

void PipelineCache::ClearPreloadStageState() noexcept {
    infos.fill(nullptr);
    modules.fill(nullptr);
    for (auto& ri : runtime_infos) {
        std::memset(&ri, 0, sizeof(ri));
    }
    preload_stage_starts.fill({});
    preload_stage_has_bindings.fill(false);
}

void PipelineCache::MergeCommutingBufferTags(Shader::Info& dst, const Shader::Info& src) {
    for (size_t i = 0; i < Shader::NUM_BUFFERS; ++i) {
        if (dst.commuting_buf_tags[i] != src.commuting_buf_tags[i]) {
            dst.commuting_buf_tags[i] = 0;
        }
    }
}

void PipelineCache::ScanCommutingBufferAtomics(Shader::Info& info, std::span<const u32> spv,
                                               u32 start_unified, bool merge) {
    std::array<u32, Shader::NUM_BUFFERS> tags{};
    auto commit = [&] {
        if (!merge) {
            info.commuting_buf_tags = tags;
        } else {
            for (size_t i = 0; i < Shader::NUM_BUFFERS; ++i) {
                if (info.commuting_buf_tags[i] != tags[i]) {
                    info.commuting_buf_tags[i] = 0;
                }
            }
        }
    };

    const u32 n_bufs = static_cast<u32>(info.buffers.size());
    if (n_bufs == 0 || spv.size() < 5 || spv[0] != spv::MagicNumber) {
        commit();
        return;
    }

    bool any_eligible = false;
    for (const auto& desc : info.buffers) {
        if (desc.is_written && !desc.IsSpecial() && !desc.is_formatted) {
            any_eligible = true;
            break;
        }
    }
    if (!any_eligible) {
        commit();
        return;
    }

    const u32 bound = spv[3];
    if (bound == 0 || bound > (1u << 22)) {
        commit();
        return;
    }

    static constexpr u32 kNoBinding = std::numeric_limits<u32>::max();
    std::vector<u32> id_binding(bound, kNoBinding);
    std::vector<u32> id_desc_set(bound, 0u);
    std::vector<u8> is_ssbo_ptr_type(bound, 0u);
    std::vector<u8> id_used_in_func(bound, 0u);

    // Pass 1: gather bindings, StorageBuffer pointer types, and SSA value uses in functions.
    bool in_func = false;
    for (size_t off = 5; off < spv.size();) {
        const u32 word = spv[off];
        const u32 wc = word >> 16;
        const auto op = static_cast<spv::Op>(word & 0xFFFFu);
        if (wc == 0 || off + wc > spv.size()) {
            commit();
            return;
        }

        if (op == spv::Op::OpFunction) {
            in_func = true;
            off += wc;
            continue;
        }
        if (op == spv::Op::OpFunctionEnd) {
            in_func = false;
            off += wc;
            continue;
        }

        if (!in_func) {
            if (op == spv::Op::OpGroupDecorate) {
                commit();
                return;
            }
            if (op == spv::Op::OpDecorate && wc >= 4) {
                const u32 target = spv[off + 1];
                if (target < bound) {
                    const auto deco = static_cast<spv::Decoration>(spv[off + 2]);
                    if (deco == spv::DecorationBinding) {
                        id_binding[target] = spv[off + 3];
                    } else if (deco == spv::DecorationDescriptorSet) {
                        id_desc_set[target] = spv[off + 3];
                    }
                }
            } else if (op == spv::Op::OpTypePointer && wc >= 4) {
                const u32 res_id = spv[off + 1];
                if (res_id < bound &&
                    static_cast<spv::StorageClass>(spv[off + 2]) ==
                        spv::StorageClassStorageBuffer) {
                    is_ssbo_ptr_type[res_id] = 1u;
                }
            }
        } else {
            bool has_res = false;
            bool has_type = false;
            spv::HasResultAndType(op, &has_res, &has_type);
            const u32 op_start = 1u + (has_type ? 1u : 0u) + (has_res ? 1u : 0u);
            ForEachFunctionOperandId(op, spv, off, wc, op_start, [&](u32, u32 id) {
                if (id < bound) {
                    id_used_in_func[id] = 1u;
                }
            });
        }
        off += wc;
    }

    std::vector<s32> ptr_buf_idx(bound, -1);
    std::array<u8, Shader::NUM_BUFFERS> disqualified{};
    std::array<u32, Shader::NUM_BUFFERS> op_mask{};

    // Pass 2: track StorageBuffer variable aliases and validate every instruction touching them.
    in_func = false;
    for (size_t off = 5; off < spv.size();) {
        const u32 word = spv[off];
        const u32 wc = word >> 16;
        const auto op = static_cast<spv::Op>(word & 0xFFFFu);

        if (op == spv::Op::OpFunction) {
            in_func = true;
            off += wc;
            continue;
        }
        if (op == spv::Op::OpFunctionEnd) {
            in_func = false;
            off += wc;
            continue;
        }

        if (!in_func) {
            if (op == spv::Op::OpVariable && wc >= 4) {
                const u32 res_id = spv[off + 2];
                const auto sc = static_cast<spv::StorageClass>(spv[off + 3]);
                if (res_id < bound && sc == spv::StorageClassStorageBuffer &&
                    id_desc_set[res_id] == 0u && id_binding[res_id] != kNoBinding &&
                    id_binding[res_id] >= start_unified) {
                    const u32 rel = id_binding[res_id] - start_unified;
                    if (rel < n_bufs) {
                        ptr_buf_idx[res_id] = static_cast<s32>(rel);
                    }
                }
            }
            off += wc;
            continue;
        }

        bool has_res = false;
        bool has_type = false;
        spv::HasResultAndType(op, &has_res, &has_type);
        const u32 op_start = 1u + (has_type ? 1u : 0u) + (has_res ? 1u : 0u);

        if (has_type && spv[off + 1] < bound && is_ssbo_ptr_type[spv[off + 1]]) {
            if (IsPointerForwardOp(op) && wc >= 4 && has_res && spv[off + 2] < bound) {
                const u32 base = spv[off + 3];
                if (base < bound && ptr_buf_idx[base] >= 0) {
                    ptr_buf_idx[spv[off + 2]] = ptr_buf_idx[base];
                }
                for (u32 k = 4; k < wc; ++k) {
                    const u32 idx_id = spv[off + k];
                    if (idx_id < bound && ptr_buf_idx[idx_id] >= 0) {
                        disqualified[ptr_buf_idx[idx_id]] = 1u;
                    }
                }
                off += wc;
                continue;
            }
            // Any control-flow / call instruction producing an SSBO pointer disqualifies all
            // slots conservatively instead of guessing aliasing across edges.
            commit();
            return;
        }

        const s32 atomic_bit = CommutingAtomicOpBit(op);
        const bool atomic_ok_shape =
            atomic_bit >= 0 && wc >= 7 && has_res && has_type && spv[off + 2] < bound &&
            !id_used_in_func[spv[off + 2]];

        ForEachFunctionOperandId(op, spv, off, wc, op_start, [&](u32 k, u32 id) {
            if (id >= bound || ptr_buf_idx[id] < 0) {
                return;
            }
            const u32 slot = static_cast<u32>(ptr_buf_idx[id]);
            if (op == spv::Op::OpArrayLength && k == 3u) {
                return;
            }
            if (atomic_ok_shape && k == 3u) {
                op_mask[slot] |= (1u << static_cast<u32>(atomic_bit));
                return;
            }
            disqualified[slot] = 1u;
        });

        off += wc;
    }

    for (u32 i = 0; i < n_bufs; ++i) {
        if (disqualified[i] || op_mask[i] == 0u) {
            continue;
        }
        const auto& desc = info.buffers[i];
        if (!desc.is_written || desc.IsSpecial() || desc.is_formatted) {
            continue;
        }
        if ((op_mask[i] & (op_mask[i] - 1u)) == 0u) {
            tags[i] = static_cast<u32>(std::countr_zero(op_mask[i])) + 1u;
        } else {
            // Multiple distinct commuting ops (e.g. min+max in one occlusion shader) are only
            // guaranteed to commute with invocations of that same shader program.
            const u32 h32 = static_cast<u32>(info.pgm_hash ^ (info.pgm_hash >> 32));
            tags[i] = 0x80000000u | (h32 & 0x7FFFFFFFu);
        }
    }
    commit();
}

void RegisterPipelineData(const ComputePipelineKey& key,
                          ComputePipeline::SerializationSupport& sdata) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar{};
    Serialization::Writer pldata{ar};

    pldata.Write(Serialization::PipelineKeyVersion);
    pldata.Write(u32{1}); // compute

    key.Serialize(ar);
    sdata.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::PipelineKey,
                                       fmt::format("c_{:#018x}", key.value), ar.TakeOff());
}

void RegisterPipelineData(const GraphicsPipelineKey& key, u64 hash,
                          GraphicsPipeline::SerializationSupport& sdata) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar{};
    Serialization::Writer pldata{ar};

    pldata.Write(Serialization::PipelineKeyVersion);
    pldata.Write(u32{0}); // graphics

    key.Serialize(ar);
    sdata.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::PipelineKey,
                                       fmt::format("g_{:#018x}", hash), ar.TakeOff());
}

void RegisterShaderMeta(const Shader::Info& info,
                        const std::optional<Shader::Gcn::FetchShaderData>& fetch_shader_data,
                        const Shader::StageSpecialization& spec, size_t perm_hash,
                        size_t perm_idx) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar;
    Serialization::Writer meta{ar};

    meta.Write(Serialization::ShaderMetaVersion);
    meta.Write(Serialization::ShaderBinaryVersion);

    meta.Write(perm_hash);
    meta.Write(perm_idx);

    spec.Serialize(ar);
    info.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::ShaderMeta,
                                       fmt::format("{:#018x}", perm_hash), ar.TakeOff());
}

void RegisterShaderBinary(std::vector<u32>&& spv, u64 pgm_hash, size_t perm_idx) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Storage::DataBase::Instance().Save(Storage::BlobType::ShaderBinary,
                                       fmt::format("{:#018x}_{}", pgm_hash, perm_idx),
                                       std::move(spv));
}

bool LoadShaderMeta(Serialization::Archive& ar, Shader::Info& info,
                    Shader::StageSpecialization& spec, size_t& perm_idx) {
    Serialization::Reader meta{ar};

    u32 meta_version{};
    meta.Read(meta_version);
    if (meta_version != Serialization::ShaderMetaVersion) {
        return false;
    }

    u32 binary_version{};
    meta.Read(binary_version);
    if (binary_version != Serialization::ShaderBinaryVersion) {
        return false;
    }

    u64 perm_hash_ar{};
    meta.Read(perm_hash_ar);
    meta.Read(perm_idx);

    spec.Deserialize(ar);
    info.Deserialize(ar);
    return true;
}

void ComputePipelineKey::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer key{ar};
    key.Write(value);
}

bool ComputePipelineKey::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader key{ar};
    key.Read(value);
    return true;
}

void ComputePipeline::SerializationSupport::Serialize(Serialization::Archive& ar) const {
    // Nothing here yet
    return;
}

bool ComputePipeline::SerializationSupport::Deserialize(Serialization::Archive& ar) {
    // Nothing here yet
    return true;
}

bool PipelineCache::LoadComputePipeline(Serialization::Archive& ar) {
    const PreloadStateResetGuard state_guard{*this};
    compute_key.Deserialize(ar);

    ComputePipeline::SerializationSupport sdata{};
    sdata.Deserialize(ar);

    std::vector<u8> meta_blob;
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderMeta,
                                       fmt::format("{:#018x}", compute_key.value), meta_blob);
    if (meta_blob.empty()) {
        return false;
    }

    Serialization::Archive meta_ar{std::move(meta_blob)};

    // Compute stages carry no fetch shader; the loaded value is discarded.
    Shader::Gcn::FetchShaderData fetch_data{};
    if (!LoadPipelineStage(meta_ar, 0, fetch_data)) {
        return false;
    }

    const auto [it, is_new] = compute_pipelines.try_emplace(compute_key);
    ASSERT(is_new);

    it.value() = std::make_unique<ComputePipeline>(
        instance, scheduler, desc_heap, share_layouts ? &layouts : nullptr, profile,
        *pipeline_cache, compute_key, *infos[0], modules[0], sdata, true);
    if (shader_prof.enabled) {
        shader_prof.warmup_cs_vk_ns += it->second->VkCreateNs();
        ++shader_prof.warmup_cs_pipes;
    }

    return true;
}

void GraphicsPipelineKey::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer key{ar};

    key.Write(this, sizeof(*this));
}

bool GraphicsPipelineKey::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader key{ar};

    key.Read(this, sizeof(*this));
    return true;
}

void GraphicsPipeline::SerializationSupport::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer sdata{ar};

    sdata.Write(&vertex_attributes, sizeof(vertex_attributes));
    sdata.Write(&vertex_bindings, sizeof(vertex_bindings));
    sdata.Write(&divisors, sizeof(divisors));
    sdata.Write(multisampling);
    sdata.Write(tcs);
    sdata.Write(tes);
    sdata.Write(fragment);
}

bool GraphicsPipeline::SerializationSupport::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader sdata{ar};

    sdata.Read(&vertex_attributes, sizeof(vertex_attributes));
    sdata.Read(&vertex_bindings, sizeof(vertex_bindings));
    sdata.Read(&divisors, sizeof(divisors));
    sdata.Read(multisampling);
    sdata.Read(tcs);
    sdata.Read(tes);
    sdata.Read(fragment);
    return true;
}

bool PipelineCache::LoadGraphicsPipeline(Serialization::Archive& ar) {
    const PreloadStateResetGuard state_guard{*this};
    graphics_key.Deserialize(ar);

    GraphicsPipeline::SerializationSupport sdata{};
    sdata.Deserialize(ar);

    // Set by the one stage that owns a fetch shader, as at runtime; a key with no such stage
    // yields empty fetch data.
    Shader::Gcn::FetchShaderData fetch_data{};
    for (int stage_idx = 0; stage_idx < MaxShaderStages; ++stage_idx) {
        const auto& hash = graphics_key.stage_hashes[stage_idx];
        if (!hash) {
            continue;
        }

        std::vector<u8> meta_blob;
        Storage::DataBase::Instance().Load(Storage::BlobType::ShaderMeta,
                                           fmt::format("{:#018x}", hash), meta_blob);
        if (meta_blob.empty()) {
            return false;
        }

        Serialization::Archive meta_ar{std::move(meta_blob)};

        if (!LoadPipelineStage(meta_ar, stage_idx, fetch_data)) {
            return false;
        }
    }
    if (const auto* vs_info = infos[static_cast<u32>(Shader::SwStage::Vertex)];
        vs_info && vs_info->has_fetch_shader) {
        if (fetch_data.Empty()) {
            // Never preload a pipeline that would draw without vertex input; it compiles at runtime
            // from the live fetch shader instead.
            LOG_WARNING(Render_Vulkan,
                        "Skipping preload of a pipeline: vertex shader {:#x} has a fetch shader but "
                        "the cache carries no fetch data for it",
                        vs_info->pgm_hash);
            return false;
        }
        if (!instance.IsVertexInputDynamicState() && sdata.vertex_attributes.empty() &&
            !vs_info->fetch_snapshot) {
            // Pipeline key recorded on a VK_EXT_vertex_input_dynamic_state GPU omits baked
            // attribute strides/formats; skip static-input preload so it builds live with sharps.
            return false;
        }
    }

    if (!ValidatePreloadDescriptorBindings(infos, preload_stage_starts, preload_stage_has_bindings)) {
        LOG_WARNING(Render_Vulkan,
                    "Skipping preload of graphics pipeline with mismatched descriptor stage "
                    "offsets");
        return false;
    }

    const auto [it, is_new] = graphics_pipelines.try_emplace(graphics_key);
    ASSERT(is_new);

    it.value() = std::make_unique<GraphicsPipeline>(
        instance, scheduler, desc_heap, share_layouts ? &layouts : nullptr, profile, graphics_key,
        *pipeline_cache, infos, runtime_infos, fetch_data.Empty() ? nullptr : &fetch_data, modules,
        sdata, true);
    if (shader_prof.enabled) {
        shader_prof.warmup_gfx_vk_ns += it->second->VkCreateNs();
        ++shader_prof.warmup_gfx_pipes;
    }

    return true;
}

bool PipelineCache::LoadPipelineStage(Serialization::Archive& ar, size_t stage,
                                      Shader::Gcn::FetchShaderData& fetch_out) {
    auto program = std::make_unique<Program>();
    Shader::StageSpecialization spec{};
    spec.info = &program->info;
    size_t perm_idx{};
    if (!LoadShaderMeta(ar, program->info, spec, perm_idx)) {
        return false;
    }
    // As Publish does at runtime: only the stage that owns a fetch shader (the logical vertex
    // stage) sets the pipeline's fetch data. Stages after it in load order, geometry above all,
    // carry none and must not clear it.
    if (!spec.fetch_shader_data.Empty()) {
        fetch_out = spec.fetch_shader_data;
    }
    NoteSharpVerdicts(program->info);
    if (spec_fp_cache) {
        // Signatures are not serialized; without recomputing here the (sig, sig2) resolve
        // would treat every preloaded permutation as unknown and compile a duplicate.
        spec.ComputeSig();
    }

    std::vector<u32> spv{};
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderBinary,
                                       fmt::format("{:#018x}_{}", program->info.pgm_hash, perm_idx),
                                       spv);
    if (spv.empty()) {
        return false;
    }

    // Permutation hash depends on shader variation index. To prevent collisions, we need insert it
    // at the exact position rather than append

    vk::ShaderModule module{};

    auto [it_pgm, new_program] = program_cache.try_emplace(program->info.pgm_hash);
    if (new_program) {
        module = CompileSPV(spv, instance.GetDevice());
        ScanCommutingBufferAtomics(program->info, spv, spec.start.unified, false);
        it_pgm.value() = std::move(program);
    } else {
        // The permutation joins the cached program; its spec must point at that program's info,
        // not at the temporary one this load built.
        spec.info = &it_pgm.value()->info;
        const auto& it = std::ranges::find(it_pgm.value()->modules, spec, &Program::Module::spec);
        if (it != it_pgm.value()->modules.end()) {
            // A matching permutation is valid only at its original index. A different index means
            // the store holds entries from more than one cache generation, so this pipeline is
            // left to compile at runtime.
            const auto idx = std::distance(it_pgm.value()->modules.begin(), it);
            if (perm_idx != idx) {
                LOG_WARNING(Render_Vulkan,
                            "Cached permutation {} of {}_{:x} conflicts with index {}, skipping "
                            "preload",
                            perm_idx, program->info.hw_stage, program->info.pgm_hash, idx);
                return false;
            }
            module = it->module;
        } else {
            module = CompileSPV(spv, instance.GetDevice());
            ScanCommutingBufferAtomics(it_pgm.value()->info, spv, spec.start.unified, true);
        }
    }
    preload_stage_starts[stage] = spec.start;
    preload_stage_has_bindings[stage] = spec.HasBindings();
    runtime_infos[stage] = spec.runtime_info;
    it_pgm.value()->InsertPermut(module, std::move(spec), perm_idx);

    infos[stage] = &it_pgm.value()->info;
    modules[stage] = module;

    return true;
}

bool PipelineCache::RunParallelPipelinePreload(
    const std::filesystem::path& cache_dir, bool is_stage2, u32 worker_count,
    VideoCore::Precompile::PrecompileProgress* progress,
    const VideoCore::Precompile::PrecompileStateRecord* next_state) {
    using namespace VideoCore::Precompile;

    if (!EmulatorSettings.IsPipelineCacheEnabled()) {
        return false;
    }

    PrecompileProgress local_progress;
    PrecompileProgress& active_progress = progress ? *progress : local_progress;

    const auto warmup_t0 = std::chrono::steady_clock::now();
    shader_prof.in_init = true;

    const auto journal_path = cache_dir / "precompile_journal.bin";
    const auto skiplist_path = cache_dir / "precompile_skiplist.bin";
    CrashJournal::RecoverToSkiplist(journal_path, skiplist_path, instance);
    const auto skiplist = LoadSkiplist(skiplist_path, instance);

    Storage::DataBase::Instance().Open();
    std::vector<u8> profile_data{};
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderProfile, "profile", profile_data);
    if (profile_data.empty()) {
        if (is_stage2) {
            WriteProfileBlob(cache_dir, profile);
        } else {
            Storage::DataBase::Instance().FinishPreload();
            profile_data.resize(sizeof(profile));
            std::memcpy(profile_data.data(), &profile, sizeof(profile));
            Storage::DataBase::Instance().Save(Storage::BlobType::ShaderProfile, "profile",
                                               std::move(profile_data));
            shader_prof.in_init = false;
            return true;
        }
    } else if (profile_data.size() != sizeof(Shader::Profile)) {
        if (is_stage2) {
            LOG_WARNING(Render_Vulkan, "Stage 2 aborted: profile size mismatch on disk ({} != {})",
                        profile_data.size(), sizeof(Shader::Profile));
            Storage::DataBase::Instance().FinishPreload();
        } else {
            LOG_WARNING(Render,
                        "Pipeline cache profile has unexpected size ({} != {}). Ignoring the cache",
                        profile_data.size(), sizeof(Shader::Profile));
            Storage::DataBase::Instance().Close();
        }
        shader_prof.in_init = false;
        return false;
    } else {
        Shader::Profile cached_profile{};
        std::memcpy(&cached_profile, profile_data.data(), sizeof(cached_profile));
        if (cached_profile != profile) {
            if (is_stage2) {
                LOG_WARNING(Render_Vulkan, "Stage 2 aborted: profile mismatch on disk");
                Storage::DataBase::Instance().FinishPreload();
            } else {
                LOG_WARNING(
                    Render,
                    "Pipeline cache isn't compatible with current system. Ignoring the cache");
                Storage::DataBase::Instance().Close();
            }
            shader_prof.in_init = false;
            return false;
        }
    }

    struct Stage2Job {
        u64 key_hash{};
        bool is_compute{};
        GraphicsPipelineKey gfx_key{};
        GraphicsPipeline::SerializationSupport gfx_sdata{};
        ComputePipelineKey cs_key{};
        ComputePipeline::SerializationSupport cs_sdata{};
        std::array<const Shader::Info*, MaxShaderStages> infos{};
        std::array<Shader::RuntimeInfo, MaxShaderStages> runtime_infos{};
        Shader::Gcn::FetchShaderData fetch_data{};
        std::array<vk::ShaderModule, MaxShaderStages> modules{};
    };

    struct CachedStagePerm {
        bool valid{};
        const Shader::Info* info{};
        vk::ShaderModule module{};
        Shader::RuntimeInfo runtime_info{};
        Shader::Backend::Bindings start{};
        bool has_bindings{};
        Shader::Gcn::FetchShaderData fetch_data{};
    };

    std::vector<std::filesystem::path> key_paths;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(cache_dir, ec)) {
        if (entry.path().extension() == ".key") {
            key_paths.push_back(entry.path());
        }
    }

    if (key_paths.empty()) {
        if (!is_stage2) {
            LOG_INFO(Render, "Preloaded 0 pipelines");
        }
        Storage::DataBase::Instance().FinishPreload();
        if (is_stage2 && next_state) {
            PrecompileStateRecord done_state = *next_state;
            done_state.stage1_done = 1;
            done_state.stage2_done =
                active_progress.cancel_requested.load(std::memory_order_acquire) ? 0 : 1;
            SaveStateRecord(cache_dir, done_state);
        }
        if (shader_prof.enabled) {
            shader_prof.warmup_total_ns = static_cast<u64>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - warmup_t0)
                    .count());
        }
        shader_prof.in_init = false;
        return true;
    }

    active_progress.step_done.store(0, std::memory_order_relaxed);
    active_progress.step_total.store(static_cast<u32>(key_paths.size()), std::memory_order_relaxed);
    active_progress.phase.store(is_stage2 ? PrecompilePhase::Stage2LoadModules
                                          : PrecompilePhase::WarmUpLoadModules,
                                std::memory_order_release);

    struct ParsedKey {
        bool valid{};
        bool stale{};
        bool is_compute{};
        u64 key_hash{};
        GraphicsPipelineKey gfx_key{};
        GraphicsPipeline::SerializationSupport gfx_sdata{};
        ComputePipelineKey cs_key{};
        ComputePipeline::SerializationSupport cs_sdata{};
    };

    std::vector<ParsedKey> parsed_keys(key_paths.size());
    {
        const u32 key_threads =
            std::min<u32>(std::max<u32>(1u, worker_count), static_cast<u32>(key_paths.size()));
        std::atomic<u32> next_key{0};
        std::vector<std::jthread> workers;
        workers.reserve(key_threads);
        for (u32 w = 0; w < key_threads; ++w) {
            workers.emplace_back([&, w] {
                Common::SetCurrentThreadName(
                    fmt::format("{}_{}", is_stage2 ? "rc:precompile_key" : "rc:warmup_key", w)
                        .c_str());
                for (;;) {
                    if (active_progress.cancel_requested.load(std::memory_order_relaxed)) {
                        break;
                    }
                    const u32 idx = next_key.fetch_add(1u, std::memory_order_relaxed);
                    if (idx >= key_paths.size()) {
                        break;
                    }
                    active_progress.step_done.fetch_add(1u, std::memory_order_relaxed);

                    std::ifstream ifs(key_paths[idx], std::ios::binary | std::ios::ate);
                    if (!ifs.is_open()) {
                        continue;
                    }
                    const size_t sz = static_cast<size_t>(ifs.tellg());
                    if (sz < 8u || sz > 8u * 1024u * 1024u) {
                        continue;
                    }
                    ifs.seekg(0, std::ios::beg);
                    std::vector<u8> raw(sz);
                    if (!ifs.read(reinterpret_cast<char*>(raw.data()),
                                  static_cast<std::streamsize>(sz))) {
                        continue;
                    }

                    Serialization::Archive ar{std::move(raw)};
                    Serialization::Reader pldata{ar};
                    u32 version{};
                    pldata.Read(version);
                    if (version != Serialization::PipelineKeyVersion) {
                        parsed_keys[idx].stale = true;
                        continue;
                    }
                    u32 is_compute{};
                    pldata.Read(is_compute);

                    auto& pk = parsed_keys[idx];
                    pk.is_compute = (is_compute != 0);
                    if (pk.is_compute) {
                        pk.cs_key.Deserialize(ar);
                        pk.cs_sdata.Deserialize(ar);
                        pk.key_hash = pk.cs_key.value;
                    } else {
                        pk.gfx_key.Deserialize(ar);
                        pk.gfx_sdata.Deserialize(ar);
                        pk.key_hash = XXH3_64bits(&pk.gfx_key, sizeof(pk.gfx_key));
                    }
                    if (!skiplist.contains(pk.key_hash)) {
                        pk.valid = true;
                    }
                }
            });
        }
    }

    struct PermLoadItem {
        u64 perm_hash{};
        bool valid{};
        std::unique_ptr<Program> program{};
        Shader::StageSpecialization spec{};
        size_t perm_idx{};
        vk::ShaderModule module{};
    };

    u32 num_stale_keys = 0;
    std::vector<PermLoadItem> perm_loads;
    tsl::robin_map<u64, size_t> perm_index_map;
    perm_index_map.reserve(2560);
    auto register_perm = [&](u64 perm_hash) {
        if (perm_hash == 0) {
            return;
        }
        if (perm_index_map.try_emplace(perm_hash, perm_loads.size()).second) {
            PermLoadItem item{};
            item.perm_hash = perm_hash;
            perm_loads.push_back(std::move(item));
        }
    };

    for (auto& pk : parsed_keys) {
        if (pk.stale) {
            ++num_stale_keys;
            continue;
        }
        if (!pk.valid) {
            continue;
        }
        if (pk.is_compute) {
            if (compute_pipelines.contains(pk.cs_key)) {
                pk.valid = false;
                continue;
            }
            register_perm(pk.cs_key.value);
        } else {
            if (graphics_pipelines.contains(pk.gfx_key)) {
                pk.valid = false;
                continue;
            }
            for (int s = 0; s < static_cast<int>(MaxShaderStages); ++s) {
                register_perm(pk.gfx_key.stage_hashes[s]);
            }
        }
    }

    if (!perm_loads.empty() && !active_progress.cancel_requested.load(std::memory_order_acquire)) {
        const vk::Device device = instance.GetDevice();
        active_progress.step_done.store(0, std::memory_order_relaxed);
        active_progress.step_total.store(static_cast<u32>(perm_loads.size()),
                                         std::memory_order_relaxed);

        const u32 stage_threads =
            std::min<u32>(std::max<u32>(1u, worker_count), static_cast<u32>(perm_loads.size()));
        std::atomic<u32> next_perm{0};
        std::vector<std::jthread> workers;
        workers.reserve(stage_threads);
        for (u32 w = 0; w < stage_threads; ++w) {
            workers.emplace_back([&, w] {
                Common::SetCurrentThreadName(
                    fmt::format("{}_{}", is_stage2 ? "rc:precompile_spv" : "rc:warmup_spv", w)
                        .c_str());
                std::vector<u8> meta_blob;
                std::vector<u32> spv;
                for (;;) {
                    if (active_progress.cancel_requested.load(std::memory_order_relaxed)) {
                        break;
                    }
                    const u32 idx = next_perm.fetch_add(1u, std::memory_order_relaxed);
                    if (idx >= perm_loads.size()) {
                        break;
                    }
                    active_progress.step_done.fetch_add(1u, std::memory_order_relaxed);

                    auto& item = perm_loads[idx];
                    meta_blob.clear();
                    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderMeta,
                                                       fmt::format("{:#018x}", item.perm_hash),
                                                       meta_blob);
                    if (meta_blob.empty()) {
                        continue;
                    }

                    auto program = std::make_unique<Program>();
                    item.spec = Shader::StageSpecialization{};
                    item.spec.info = &program->info;
                    Serialization::Archive meta_ar{std::move(meta_blob)};
                    if (!LoadShaderMeta(meta_ar, program->info, item.spec, item.perm_idx)) {
                        continue;
                    }
                    if (spec_fp_cache) {
                        item.spec.ComputeSig();
                    }

                    spv.clear();
                    Storage::DataBase::Instance().Load(
                        Storage::BlobType::ShaderBinary,
                        fmt::format("{:#018x}_{}", program->info.pgm_hash, item.perm_idx), spv);
                    if (spv.empty()) {
                        continue;
                    }

                    item.module = CompileSPV(spv, device);
                    ScanCommutingBufferAtomics(program->info, spv, item.spec.start.unified, false);
                    item.program = std::move(program);
                    item.valid = true;
                }
            });
        }
    }

    tsl::robin_map<u64, CachedStagePerm> perm_cache;
    perm_cache.reserve(perm_loads.size());
    const vk::Device device_for_cleanup = instance.GetDevice();
    const bool cancelled_stage_load =
        active_progress.cancel_requested.load(std::memory_order_acquire);
    for (auto& item : perm_loads) {
        if (cancelled_stage_load || !item.valid) {
            if (item.module) {
                device_for_cleanup.destroyShaderModule(item.module);
                item.module = nullptr;
            }
            item.program.reset();
            perm_cache.emplace(item.perm_hash, CachedStagePerm{.valid = false});
            continue;
        }

        NoteSharpVerdicts(item.program->info);
        auto [it_pgm, new_program] = program_cache.try_emplace(item.program->info.pgm_hash);
        vk::ShaderModule mod = item.module;
        if (new_program) {
            it_pgm.value() = std::move(item.program);
        } else {
            item.spec.info = &it_pgm.value()->info;
            const auto& it =
                std::ranges::find(it_pgm.value()->modules, item.spec, &Program::Module::spec);
            if (it != it_pgm.value()->modules.end()) {
                device_for_cleanup.destroyShaderModule(mod);
                const auto idx =
                    static_cast<size_t>(std::distance(it_pgm.value()->modules.begin(), it));
                if (item.perm_idx != idx) {
                    LOG_WARNING(Render_Vulkan,
                                "Cached permutation {} of {}_{:x} conflicts with index {}, skipping "
                                "preload",
                                item.perm_idx, item.program->info.hw_stage,
                                item.program->info.pgm_hash, idx);
                    item.program.reset();
                    perm_cache.emplace(item.perm_hash, CachedStagePerm{.valid = false});
                    continue;
                }
                mod = it->module;
            } else {
                MergeCommutingBufferTags(it_pgm.value()->info, item.program->info);
            }
            item.program.reset();
        }

        Shader::Gcn::FetchShaderData stage_fetch = item.spec.fetch_shader_data;
        const auto start = item.spec.start;
        const bool has_bindings = item.spec.HasBindings();
        const auto ri = item.spec.runtime_info;
        it_pgm.value()->InsertPermut(mod, std::move(item.spec), item.perm_idx);
        perm_cache.emplace(item.perm_hash, CachedStagePerm{
                                               .valid = true,
                                               .info = &it_pgm.value()->info,
                                               .module = mod,
                                               .runtime_info = ri,
                                               .start = start,
                                               .has_bindings = has_bindings,
                                               .fetch_data = std::move(stage_fetch),
                                           });
    }
    perm_loads.clear();

    auto resolve_cached_stage = [&](u64 perm_hash, size_t stage,
                                    Shader::Gcn::FetchShaderData& fetch_out) -> bool {
        const auto it = perm_cache.find(perm_hash);
        if (it == perm_cache.end() || !it->second.valid) {
            return false;
        }
        const auto& cached = it->second;
        infos[stage] = cached.info;
        modules[stage] = cached.module;
        runtime_infos[stage] = cached.runtime_info;
        preload_stage_starts[stage] = cached.start;
        preload_stage_has_bindings[stage] = cached.has_bindings;
        if (!cached.fetch_data.Empty()) {
            fetch_out = cached.fetch_data;
        }
        return true;
    };

    std::vector<Stage2Job> jobs;
    jobs.reserve(parsed_keys.size());
    u32 skipped_static_vertex_input = 0;
    for (auto& pk : parsed_keys) {
        if (!pk.valid || active_progress.cancel_requested.load(std::memory_order_acquire)) {
            continue;
        }

        const PreloadStateResetGuard state_guard{*this};
        Stage2Job job{};
        job.is_compute = pk.is_compute;
        job.key_hash = pk.key_hash;

        if (pk.is_compute) {
            job.cs_key = pk.cs_key;
            job.cs_sdata = std::move(pk.cs_sdata);
            Shader::Gcn::FetchShaderData unused_fetch{};
            if (!resolve_cached_stage(job.cs_key.value, 0, unused_fetch)) {
                ++num_stale_keys;
                continue;
            }
            job.infos[0] = infos[0];
            job.modules[0] = modules[0];
            job.runtime_infos[0] = runtime_infos[0];
            jobs.push_back(std::move(job));
        } else {
            job.gfx_key = pk.gfx_key;
            job.gfx_sdata = std::move(pk.gfx_sdata);
            Shader::Gcn::FetchShaderData fetch_data{};
            bool stages_ok = true;
            for (int s = 0; s < static_cast<int>(MaxShaderStages); ++s) {
                const auto& h = job.gfx_key.stage_hashes[s];
                if (!h) {
                    continue;
                }
                if (!resolve_cached_stage(h, static_cast<size_t>(s), fetch_data)) {
                    stages_ok = false;
                    break;
                }
            }
            if (stages_ok) {
                const auto* vs_info = infos[static_cast<u32>(Shader::SwStage::Vertex)];
                if (vs_info && vs_info->has_fetch_shader &&
                    (fetch_data.Empty() || (!instance.IsVertexInputDynamicState() &&
                                            job.gfx_sdata.vertex_attributes.empty() &&
                                            !vs_info->fetch_snapshot))) {
                    if (!instance.IsVertexInputDynamicState() &&
                        job.gfx_sdata.vertex_attributes.empty()) {
                        ++skipped_static_vertex_input;
                    }
                    stages_ok = false;
                }
            }
            if (stages_ok && !ValidatePreloadDescriptorBindings(infos, preload_stage_starts,
                                                              preload_stage_has_bindings)) {
                LOG_WARNING(Render_Vulkan,
                            "Skipping {} preload of pipeline key {:#018x} due to mismatched "
                            "descriptor stage offsets",
                            is_stage2 ? "Stage 2" : "WarmUp", job.key_hash);
                stages_ok = false;
            }
            if (stages_ok) {
                job.infos = infos;
                job.modules = modules;
                job.runtime_infos = runtime_infos;
                job.fetch_data = std::move(fetch_data);
                jobs.push_back(std::move(job));
            } else {
                ++num_stale_keys;
            }
        }
    }
    parsed_keys.clear();

    if (skipped_static_vertex_input > 0) {
        LOG_INFO(Render_Vulkan,
                 "{} skipped {} static vertex-input pipelines (GPU lacks "
                 "VK_EXT_vertex_input_dynamic_state; SPIR-V modules stay warmed)",
                 is_stage2 ? "Stage 2" : "WarmUp", skipped_static_vertex_input);
    }

    const u32 total_jobs = static_cast<u32>(jobs.size());
    active_progress.step_done.store(0, std::memory_order_relaxed);
    active_progress.step_total.store(total_jobs, std::memory_order_relaxed);
    active_progress.phase.store(is_stage2 ? PrecompilePhase::Stage2Pipelines
                                          : PrecompilePhase::WarmUpPipelines,
                                std::memory_order_release);

    std::vector<std::unique_ptr<GraphicsPipeline>> gfx_built(jobs.size());
    std::vector<std::unique_ptr<ComputePipeline>> cs_built(jobs.size());
    u32 n_threads = 0;
    u32 feedback_valid_cnt = 0;
    u32 cache_hits = 0;
    u32 cache_misses = 0;
    bool had_seed_data = false;

    if (total_jobs > 0 && !active_progress.cancel_requested.load(std::memory_order_acquire)) {
        const vk::Device device = instance.GetDevice();
        std::vector<u8> seed_data;
        if (!is_stage2 && !init_vk_cache_seed.empty()) {
            seed_data = std::move(init_vk_cache_seed);
        } else if (pipeline_cache) {
            auto [res, cached] = device.getPipelineCacheData(*pipeline_cache);
            if (res == vk::Result::eSuccess && cached.size() > 32 &&
                cached.size() < 512u * 1024u * 1024u) {
                seed_data = std::move(cached);
            }
        }
        had_seed_data = !seed_data.empty();

        n_threads = std::min<u32>(std::max<u32>(1u, worker_count), std::max<u32>(1u, total_jobs));
        if (had_seed_data && n_threads > 1u) {
            constexpr size_t kSeedBudgetBytes = 768ull * 1024ull * 1024ull;
            const size_t max_by_mem = std::max<size_t>(1u, kSeedBudgetBytes / seed_data.size());
            n_threads = std::min<u32>(n_threads, static_cast<u32>(max_by_mem));
        }

        const bool use_shared_cache_directly =
            (n_threads == 1u && had_seed_data && static_cast<bool>(pipeline_cache));
        std::vector<vk::UniquePipelineCache> worker_caches;
        if (!use_shared_cache_directly) {
            worker_caches.reserve(n_threads);
            for (u32 i = 0; i < n_threads; ++i) {
                const vk::PipelineCacheCreateInfo cache_ci = {
                    .initialDataSize = seed_data.empty() ? 0u : seed_data.size(),
                    .pInitialData = seed_data.empty() ? nullptr : seed_data.data(),
                };
                auto [res, wc] = device.createPipelineCacheUnique(cache_ci);
                if (res != vk::Result::eSuccess && !seed_data.empty()) {
                    auto [cres, cwc] = device.createPipelineCacheUnique({});
                    res = cres;
                    wc = std::move(cwc);
                }
                ASSERT_MSG(res == vk::Result::eSuccess,
                           "Failed to create preload pipeline cache: {}", vk::to_string(res));
                worker_caches.push_back(std::move(wc));
            }
        }
        std::vector<u8>{}.swap(seed_data);

        CrashJournal journal;
        (void)journal.Open(journal_path, n_threads);

        std::atomic<u32> next_job{0};
        {
            std::vector<std::jthread> workers;
            workers.reserve(n_threads);
            for (u32 w = 0; w < n_threads; ++w) {
                workers.emplace_back([&, w] {
                    Common::SetCurrentThreadName(
                        fmt::format("{}_{}", is_stage2 ? "rc:precompile_vk" : "rc:warmup_vk", w)
                            .c_str());
                    const vk::PipelineCache wcache =
                        use_shared_cache_directly ? *pipeline_cache : *worker_caches[w];
                    for (;;) {
                        if (active_progress.cancel_requested.load(std::memory_order_relaxed)) {
                            break;
                        }
                        const u32 idx = next_job.fetch_add(1u, std::memory_order_relaxed);
                        if (idx >= total_jobs) {
                            break;
                        }
                        auto& job = jobs[idx];
                        journal.SetSlot(w, job.key_hash);
                        if (job.is_compute) {
                            cs_built[idx] = std::make_unique<ComputePipeline>(
                                instance, scheduler, desc_heap, share_layouts ? &layouts : nullptr,
                                profile, wcache, job.cs_key, *job.infos[0], job.modules[0],
                                job.cs_sdata, true);
                        } else {
                            gfx_built[idx] = std::make_unique<GraphicsPipeline>(
                                instance, scheduler, desc_heap, share_layouts ? &layouts : nullptr,
                                profile, job.gfx_key, wcache, job.infos, job.runtime_infos,
                                job.fetch_data.Empty() ? nullptr : &job.fetch_data, job.modules,
                                job.gfx_sdata, true);
                        }
                        journal.ClearSlot(w);
                        active_progress.step_done.fetch_add(1u, std::memory_order_relaxed);
                    }
                });
            }
        }

        journal.CloseAndDelete();

        u32 built_gfx = 0;
        u32 built_cs = 0;
        u64 sum_vk_ns = 0;
        for (size_t i = 0; i < jobs.size(); ++i) {
            if (cs_built[i]) {
                const u64 vk_ns = cs_built[i]->VkCreateNs();
                sum_vk_ns += vk_ns;
                if (cs_built[i]->VkFeedbackValid()) {
                    ++feedback_valid_cnt;
                    if (cs_built[i]->VkCacheHit()) {
                        ++cache_hits;
                    } else {
                        ++cache_misses;
                    }
                }
                if (shader_prof.enabled) {
                    shader_prof.warmup_cs_vk_ns += vk_ns;
                    ++shader_prof.warmup_cs_pipes;
                }
                compute_pipelines.try_emplace(jobs[i].cs_key, std::move(cs_built[i]));
                ++built_cs;
            } else if (gfx_built[i]) {
                const u64 vk_ns = gfx_built[i]->VkCreateNs();
                sum_vk_ns += vk_ns;
                if (gfx_built[i]->VkFeedbackValid()) {
                    ++feedback_valid_cnt;
                    if (gfx_built[i]->VkCacheHit()) {
                        ++cache_hits;
                    } else {
                        ++cache_misses;
                    }
                }
                if (shader_prof.enabled) {
                    shader_prof.warmup_gfx_vk_ns += vk_ns;
                    ++shader_prof.warmup_gfx_pipes;
                }
                graphics_pipelines.try_emplace(jobs[i].gfx_key, std::move(gfx_built[i]));
                ++built_gfx;
            }
        }
        if (shader_prof.enabled) {
            shader_prof.warmup_cache_hits += cache_hits;
            shader_prof.warmup_cache_feedback_total += feedback_valid_cnt;
        }

        const bool need_merge_and_save =
            is_stage2 || !had_seed_data || cache_misses > 0 || feedback_valid_cnt == 0;
        if (need_merge_and_save && !use_shared_cache_directly && pipeline_cache) {
            std::vector<vk::PipelineCache> raw_caches;
            raw_caches.reserve(worker_caches.size());
            for (const auto& wc : worker_caches) {
                if (wc) {
                    raw_caches.push_back(*wc);
                }
            }
            if (!raw_caches.empty()) {
                const auto merge_res = device.mergePipelineCaches(*pipeline_cache, raw_caches);
                if (merge_res != vk::Result::eSuccess) {
                    LOG_WARNING(Render_Vulkan, "Preload mergePipelineCaches failed: {}",
                                vk::to_string(merge_res));
                }
            }
        }
        worker_caches.clear();

        LOG_INFO(Render_Vulkan,
                 "{} {}: built {} graphics + {} compute pipelines (workers={}, "
                 "vk_cache_hits={}/{}, vk_sum={:.1f}ms)",
                 is_stage2 ? "Precompile Stage 2" : "Pipeline WarmUp",
                 active_progress.cancel_requested.load() ? "cancelled" : "completed", built_gfx,
                 built_cs, n_threads, cache_hits, feedback_valid_cnt,
                 static_cast<double>(sum_vk_ns) * 1e-6);
    }

    if (!is_stage2 && num_stale_keys > 0) {
        LOG_WARNING(Render, "{} stale pipelines were found. Consider re-generating the cache",
                    num_stale_keys);
    }

    Storage::DataBase::Instance().FinishPreload();

    const bool should_save_vk_cache =
        is_stage2 || !had_seed_data || cache_misses > 0 || feedback_valid_cnt == 0;
    if (should_save_vk_cache) {
        SaveVkPipelineCache(true);
    }

    if (is_stage2 && next_state) {
        PrecompileStateRecord done_state = *next_state;
        done_state.stage1_done = 1;
        done_state.stage2_done =
            active_progress.cancel_requested.load(std::memory_order_acquire) ? 0 : 1;
        SaveStateRecord(cache_dir, done_state);
    }

    if (shader_prof.enabled) {
        shader_prof.warmup_total_ns = static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - warmup_t0)
                .count());
    }
    shader_prof.in_init = false;
    return true;
}

bool PipelineCache::RunPrecompileStage2(const VideoCore::Precompile::PrecompilePlan& plan,
                                        u32 worker_count,
                                        VideoCore::Precompile::PrecompileProgress& progress) {
    return RunParallelPipelinePreload(plan.cache_dir, true, worker_count, &progress,
                                      &plan.next_state);
}

void PipelineCache::WarmUp(const PrecompileUiHost& ui) {
    using namespace VideoCore::Precompile;

    if (!EmulatorSettings.IsPipelineCacheEnabled()) {
        return;
    }

    std::string serial{Common::ElfInfo::Instance().GameSerial()};
    if (serial.empty()) {
        serial = "CUSA01073";
    }
    const auto cache_dir = Common::FS::GetUserPath(Common::FS::PathType::CacheDir) / serial;
    const u32 worker_count = ResolvePrecompileWorkerCount();

    bool has_key_files = false;
    std::error_code ec;
    if (std::filesystem::exists(cache_dir, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(cache_dir, ec)) {
            if (entry.path().extension() == ".key") {
                has_key_files = true;
                break;
            }
        }
    }

    if (!has_key_files || !ui.begin_splash) {
        RunParallelPipelinePreload(cache_dir, false, worker_count, nullptr, nullptr);
        return;
    }

    PrecompileProgress progress;
    progress.is_warmup = true;
    progress.start_time = std::chrono::steady_clock::now();
    progress.phase.store(PrecompilePhase::WarmUpLoadModules, std::memory_order_release);

    std::atomic<bool> worker_done{false};
    std::jthread orchestrator([&] {
        Common::SetCurrentThreadName("rc:warmup_main");
        RunParallelPipelinePreload(cache_dir, false, worker_count, &progress, nullptr);
        progress.phase.store(PrecompilePhase::Finalizing, std::memory_order_release);
        worker_done.store(true, std::memory_order_release);
    });

    bool splash_shown = false;
    constexpr auto kSplashDelay = std::chrono::milliseconds(400);
    while (!worker_done.load(std::memory_order_acquire)) {
        if (!splash_shown &&
            std::chrono::steady_clock::now() - progress.start_time >= kSplashDelay) {
            ui.begin_splash(progress);
            splash_shown = true;
        }
        if (splash_shown && ui.pump_frame && !ui.pump_frame()) {
            progress.cancel_requested.store(true, std::memory_order_release);
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }

    orchestrator.join();
    if (splash_shown && ui.end_splash) {
        ui.end_splash();
    }
}

void PipelineCache::Sync() {
    Storage::DataBase::Instance().Close();
}

} // namespace Vulkan

namespace Shader {

void Info::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer info{ar};

    info.Write(this, sizeof(InfoPersistent));
    info.Write(size_t{srt_info.flattened_bufsize_dw});
    info.Write(flat_ud, srt_info.flattened_bufsize_dw * sizeof(u32));
    srt_info.Serialize(ar);
}

bool Info::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader info{ar};

    info.Read(this, sizeof(Shader::InfoPersistent));
    info.Read(flattened_ud_buf);
    // Preload builds descriptor layouts from these sharps before any draw refreshes them.
    flat_ud = flattened_ud_buf.data();
    ResolveDirectReads();

    return srt_info.Deserialize(ar);
}

void Gcn::FetchShaderData::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer fetch{ar};
    ar.Grow(6 + attributes.size() * sizeof(VertexAttribute));

    fetch.Write(size);
    fetch.Write(vertex_offset_sgpr);
    fetch.Write(instance_offset_sgpr);
    fetch.Write(attributes);
}

bool Gcn::FetchShaderData::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader fetch{ar};

    fetch.Read(size);
    fetch.Read(vertex_offset_sgpr);
    fetch.Read(instance_offset_sgpr);
    fetch.Read(attributes);

    return true;
}

void PersistentSrtInfo::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer srt{ar};

    srt.Write(this, sizeof(*this));
    if (walker_func_size) {
        srt.Write(reinterpret_cast<void*>(walker_func), walker_func_size);
    }
}

bool PersistentSrtInfo::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader srt{ar};

    srt.Read(this, sizeof(*this));

    if (walker_func_size) {
        walker_func = RegisterWalkerCode(ar.CurrPtr(), walker_func_size);
        ar.Advance(walker_func_size);
    }

    return true;
}

void StageSpecialization::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer spec{ar};

    spec.Write(start);
    spec.Write(runtime_info);

    spec.Write(bitset.to_string());

    if (!fetch_shader_data.Empty()) {
        spec.Write(sizeof(fetch_shader_data));
        fetch_shader_data.Serialize(ar);
    } else {
        spec.Write(size_t{0});
    }

    spec.Write(vs_attribs);
    spec.Write(buffers);
    spec.Write(images);
    spec.Write(fmasks);
    spec.Write(samplers);
}

bool StageSpecialization::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader spec{ar};

    spec.Read(start);
    spec.Read(runtime_info);

    std::string bits{};
    spec.Read(bits);
    bitset = std::bitset<MaxStageResources>(bits);

    u64 fetch_data_size{};
    spec.Read(fetch_data_size);

    if (fetch_data_size) {
        Gcn::FetchShaderData fetch_data;
        fetch_data.Deserialize(ar);
        fetch_shader_data = fetch_data;
    }

    spec.Read(vs_attribs);
    spec.Read(buffers);
    spec.Read(images);
    spec.Read(fmasks);
    spec.Read(samplers);

    return true;
}

} // namespace Shader
