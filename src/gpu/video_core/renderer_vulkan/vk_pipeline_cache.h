// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <variant>
#include <tsl/robin_map.h>
#include <tsl/robin_set.h>
#include "common/assert.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/specialization.h"
#include "video_core/renderer_vulkan/vk_compute_pipeline.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_resource_pool.h"
#include "vulkan/vulkan.hpp"

template <>
struct std::hash<vk::ShaderModule> {
    std::size_t operator()(const vk::ShaderModule& module) const noexcept {
        return std::hash<size_t>{}(reinterpret_cast<size_t>((VkShaderModule)module));
    }
};

namespace AmdGpu {
class Liverpool;
}

namespace Serialization {
struct Archive;
}

namespace Shader {
struct Info;
}

namespace VideoCore::Precompile {
struct PrecompilePlan;
struct PrecompileProgress;
struct PrecompileStateRecord;
} // namespace VideoCore::Precompile

namespace Vulkan {

struct PrecompileUiHost {
    std::function<void(VideoCore::Precompile::PrecompileProgress&)> begin_splash;
    std::function<bool()> pump_frame; // Returns false if window was closed
    std::function<void()> end_splash;
};

class AsyncCompiler;
struct AsyncGraphicsJob;
class Instance;
class Scheduler;
class ShaderCache;

// Dwords of the flat user-data window the gather-input memo records per stage. A program whose
// window is wider never arms the memo and is counted as GIMEMO big=.
constexpr u32 kGatherMemoDw = 64;

struct Program {
    struct Module {
        vk::ShaderModule module;
        Shader::StageSpecialization spec;
    };
    static constexpr size_t MaxPermutations = 8;
    using ModuleList = boost::container::small_vector<Module, MaxPermutations>;

    Shader::Info info;
    ModuleList modules{};
    // Index of the permutation matched by the previous lookup; probed first when
    // the MRU probe setting is enabled. Always bounds-checked before use.
    u32 last_hit_perm{};
    // Gather-input memo window verdict, a per-Program constant (descriptor offsets and the flat
    // buffer size are fixed at compile / Deserialize): 0 not computed, 1 every dword the key's
    // descriptor sections can read lies inside the recorded window, 2 it can reach outside.
    u8 gim_window{};

    // Fast lookup for shader permutations by specialization signature; a sig-map hit confirmed
    // by sig2 replaces the deep StageSpecialization comparisons on hot paths. Populated only
    // while the spec_fp_cache setting is on (specs carry sig == 0 otherwise). Never
    // invalidated: modules are append-only and entries hold indices, not handles.
    tsl::robin_map<u64, size_t> perm_index_by_sig{};

    // ComputeSpecProxyFp -> perm_idx cache for draws where only resource addresses changed.
    // base_address is masked out of the fingerprint, so the key only over-discriminates. HS/DS are
    // excluded (their spec folds guest tess constants). Stores perm_idx and reads the module fresh
    // on every hit, so ReplaceShader's in-place module swap needs no invalidation here.
    struct SpecFpCacheEntry {
        u64 fp{};
        u32 perm_idx{};
    };
    // One-entry MRU (plus a second in mru2) in front of the fingerprint table. The carried
    // module is valid only while pipe_gen matches the lookup's pipe_gen (ReplaceShader swaps
    // modules in place and bumps it); perm_idx is re-checked against modules.size() at use.
    struct MruEntry {
        u64 fp{};
        u32 perm_idx{};
        vk::ShaderModule module{};
        u64 pipe_gen{};
    };
    MruEntry mru{};
    MruEntry mru2{};
    void DemoteMru() {
        mru2 = mru;
    }
    void SwapMru() {
        std::swap(mru, mru2);
    }
    // Bit i set = modules[i].spec.fetch_shader_data is non-empty. ASSIGNED, never OR-ed:
    // InsertPermut's resize leaves gap Modules empty and a rewritten slot must not keep a
    // stale bit.
    u64 fetch_mask{};
    // Direct-mapped, indexed by spec_fp & (kSpecFpCacheSize - 1), 16 B/entry. Heap-backed and
    // allocated on first probe so the disabled path keeps the current Program footprint.
    static constexpr size_t kSpecFpCacheSize = 4096;
    std::unique_ptr<std::array<SpecFpCacheEntry, kSpecFpCacheSize>> spec_fp_lru{};
    // Associative front over the fingerprint table, modules carried. fp 0 marks an empty entry;
    // modules are valid while pipe_gen matches the lookup's, as for mru_module.
    static constexpr u32 kSpecFpFront = 16;
    struct alignas(64) SpecFpFront {
        std::array<u64, kSpecFpFront> fp{};
        std::array<vk::ShaderModule, kSpecFpFront> module{};
        std::array<u32, kSpecFpFront> perm_idx{};
        u64 pipe_gen{};
        u32 next{};
    };
    SpecFpFront front{};
    void FrontInsert(u64 fp, u32 idx, vk::ShaderModule module, u64 gen) {
        if (front.pipe_gen != gen) {
            front = {};
            front.pipe_gen = gen;
        }
        front.fp[front.next] = fp;
        front.module[front.next] = module;
        front.perm_idx[front.next] = idx;
        front.next = (front.next + 1) % kSpecFpFront;
    }

    Program() = default;
    Program(Shader::HwStage stage, Shader::SwStage l_stage, Shader::ShaderParams params)
        : info{stage, l_stage, params} {}

    void AddPermut(vk::ShaderModule module, Shader::StageSpecialization&& spec) {
        const u64 sig = spec.sig;
        modules.emplace_back(module, std::move(spec));
        NotePermut(modules.size() - 1, sig);
    }

    void InsertPermut(vk::ShaderModule module, Shader::StageSpecialization&& spec,
                      size_t perm_idx) {
        modules.resize(std::max(modules.size(), perm_idx + 1)); // <-- beware of realloc
        const u64 sig = spec.sig;
        modules[perm_idx] = {module, std::move(spec)};
        NotePermut(perm_idx, sig);
    }

    // Only the first index for a given sig is kept: several indices may map to one specialization,
    // so reusing its module is safe. sig == 0 means the signature was never computed
    // (spec_fp_cache off).
    void NotePermut(size_t perm_idx, u64 sig) {
        if (perm_idx < 64) {
            const u64 bit = u64{1} << perm_idx;
            fetch_mask = !modules[perm_idx].spec.fetch_shader_data.Empty() ? fetch_mask | bit
                                                                           : fetch_mask & ~bit;
        }
        if (sig != 0) {
            perm_index_by_sig.try_emplace(sig, perm_idx);
        }
    }
};

// Names a fetch shader by (program, permutation) and resolves it against stored
// module specs at use time, so module vector reallocation cannot dangle it.
struct FetchShaderRef {
    const Program* program{};
    u32 perm_idx{};

    const Shader::Gcn::FetchShaderData& Get() const {
        return program->modules[perm_idx].spec.fetch_shader_data;
    }

    explicit operator bool() const {
        // Indices past the mask width fall back to the direct check.
        return program != nullptr &&
               (perm_idx < 64 ? ((program->fetch_mask >> perm_idx) & 1) != 0 : !Get().Empty());
    }
};

struct DrawIndirectParams {
    u16 vertex_sgpr_offset;
    u32 instance_sgpr_offset;
    bool is_indirect;
};

class PipelineCache {
public:
    explicit PipelineCache(const Instance& instance, Scheduler& scheduler,
                           AmdGpu::Liverpool* liverpool, u32 sparse_page_shift);
    ~PipelineCache();

    void StartupAndWarmUp(const PrecompileUiHost& ui = {});
    void WarmUp(const PrecompileUiHost& ui = {});
    void Sync();

    bool RunPrecompileStage2(const VideoCore::Precompile::PrecompilePlan& plan, u32 worker_count,
                             VideoCore::Precompile::PrecompileProgress& progress);

    bool LoadComputePipeline(Serialization::Archive& ar);
    bool LoadGraphicsPipeline(Serialization::Archive& ar);
    bool LoadPipelineStage(Serialization::Archive& ar, size_t stage,
                           Shader::Gcn::FetchShaderData& fetch_out);

    const GraphicsPipeline* GetGraphicsPipeline(const DrawIndirectParams params = {});

    const ComputePipeline* GetComputePipeline();

    /// Resolves the stage's program and publishes its info and module into
    /// infos[out_slot] and modules[out_slot] (read by the pipeline lookups) and,
    /// for graphics stages, the fetch shader reference (read by the vertex
    /// format walk and the graphics pipeline constructor). Returns the
    /// permutation hash. Compute publishes into slot 0.
    [[nodiscard]] u64 GetProgram(Shader::HwStage stage, Shader::SwStage l_stage,
                                 const Shader::ShaderParams& params,
                                 Shader::Backend::Bindings& binding, u32 out_slot);

    std::optional<vk::ShaderModule> ReplaceShader(vk::ShaderModule module,
                                                  std::span<const u32> spv_code);

    static std::string GetShaderName(Shader::HwStage stage, u64 hash,
                                     std::optional<size_t> perm = {});

    auto& GetProfile() const {
        return profile;
    }

    /// Runs before every inline pipeline compile; the rasterizer drops its
    /// guest-copy hold there so a compile never holds the memory map open.
    void SetPreCompileHook(void (*hook)(void*), void* user) {
        pre_compile_hook_ = hook;
        pre_compile_user_ = user;
    }

    void SetPreReplaceHook(void (*hook)(void*), void* user) {
        pre_replace_hook_ = hook;
        pre_replace_user_ = user;
    }

    /// Per-300-frame telemetry drains, called once per window from the rasterizer.
    void DumpKeyReuseStats();
    void DumpProgramIdentityStats();
    void DumpColorMaskStats(u64 emit_skips);
    void DumpRuntimeInfoMemoStats();
    void DumpLayoutStats();
    /// Pipelines whose set 0 takes the descriptor heap leg, against the pipeline count.
    void DumpHeapPipelineStats();
    void DumpDescHeapStats();
    void DumpSpecFpStats();
    void DumpSharpReadStats();
    void SaveVkPipelineCache(bool synchronous = false);
    void PublishAsyncPipelines();
    void TickShaderProf();
    static void ScanCommutingBufferAtomics(Shader::Info& info, std::span<const u32> spv,
                                           u32 start_unified, bool merge);
    [[nodiscard]] bool IsPipelineCacheDirty() const {
        return num_new_pipelines > 0;
    }
    [[nodiscard]] u32 GetNewPipelinesCount() const {
        return num_new_pipelines;
    }
    DescriptorHeap& GetDescriptorHeap() noexcept {
        return desc_heap;
    }

private:
    struct AsyncStageCapture {
        bool active{};
        bool needs_compile{};
        bool is_new_program{};
        bool frontend_done{true};
        bool discover_srt_only{};
        bool prescan_checked{};
        u8 prescan_mrt_mask{};
        bool prescan_maybe_writes_storage{};
        bool prescan_has_fetch_shader{};
        u32 prescan_fetch_sgpr_base{};
        Shader::HwStage hw_stage{};
        Shader::SwStage sw_stage{};
        u64 pgm_hash{};
        u32 out_slot{};
        u64 perm_hash{};
        u32 perm_idx{};
        const Program* program{};
        const Shader::PersistentSrtInfo* srt_info{};
        vk::ShaderModule module{};
        VAddr pgm_base{};
        std::span<const u32> code_span{};
        std::array<u32, Shader::NUM_USER_DATA_REGS> user_data_copy{};
        Shader::RuntimeInfo runtime_info_copy{};
        std::unique_ptr<Shader::StageCompileSession> session;
        u64 fe_ns{};
        bool has_candidates{};
    };
    struct AsyncPlan {
        bool active{};
        bool has_any_pending{};
        bool has_new_program_stage{};
        std::array<AsyncStageCapture, MaxShaderStages> stages{};
    };

    bool RefreshGraphicsKey();
    bool RefreshGraphicsStages(bool track_hash_diff);
    bool ReuseGraphicsKey(u64 pipe_gen);
    bool RefreshComputeKey();

    [[nodiscard]] bool IsDrawAsyncEligibleBeforeStages() const noexcept;
    [[nodiscard]] bool IsDrawAsyncEligibleAfterStages() const noexcept;
    void PublishCompletedJobs();
    void DiscardAsyncJob(std::unique_ptr<AsyncGraphicsJob> job);
    [[nodiscard]] u64 ComputeAsyncDedupKey(const AsyncPlan& plan) noexcept;
    [[nodiscard]] const Program* CommitCompiledStage(u64 pgm_hash, Shader::Info&& compiled_info,
                                                     Shader::StageSpecialization&& spec,
                                                     vk::ShaderModule module,
                                                     std::vector<u32>&& spv, u32& out_perm_idx,
                                                     u64& out_perm_hash);
    [[nodiscard]] const GraphicsPipeline* CreateGraphicsPipelineSync(u64 pipe_gen,
                                                                   bool from_fallback = false);
    void ResetAsyncPlan(AsyncPlan& plan) noexcept;
    [[nodiscard]] const GraphicsPipeline* HandleAsyncStageMiss(u64 pipe_gen);
    [[nodiscard]] const GraphicsPipeline* HandleAsyncPipelineMiss(u64 pipe_gen);
    [[nodiscard]] const GraphicsPipeline* HandleAsyncMiss(AsyncPlan& plan, u64 pipe_gen);
    [[nodiscard]] const GraphicsPipeline* FallbackSyncFromPlan(AsyncPlan& plan, u64 pipe_gen);
    void InitDeferredKnownStage(Shader::HwStage stage, Shader::SwStage l_stage,
                                const Shader::ShaderParams& params,
                                const Shader::RuntimeInfo& runtime_info, const Program* program,
                                u32 out_slot, bool needs_compile, bool has_candidates);
    void EnsureAsyncStageFrontend(AsyncStageCapture& st);

    void DumpShader(std::span<const u32> code, u64 hash, Shader::HwStage stage, size_t perm_idx,
                    std::string_view ext);
    std::optional<std::vector<u32>> GetShaderPatch(u64 hash, Shader::HwStage stage, size_t perm_idx,
                                                   std::string_view ext);
    static void MergeCommutingBufferTags(Shader::Info& dst, const Shader::Info& src);
    vk::ShaderModule CompileModule(Shader::Info& info, Shader::RuntimeInfo& runtime_info,
                                   const std::span<const u32>& code, size_t perm_idx,
                                   Shader::Backend::Bindings& binding);
    const Shader::RuntimeInfo& BuildRuntimeInfo(Shader::HwStage stage, Shader::SwStage l_stage);

    const Instance& instance;
    Scheduler& scheduler;
    AmdGpu::Liverpool* liverpool;
    DescriptorHeap desc_heap;
    PipelineLayoutCache layouts; // destroyed after every pipeline
    bool share_layouts{};
    void ClearPreloadStageState() noexcept;
    vk::UniquePipelineCache pipeline_cache;
    // Retained temporarily from PipelineCache() until StartupAndWarmUp finishes so parallel
    // WarmUp can seed per-worker VkPipelineCaches without re-reading disk or calling vkGet.
    std::vector<u8> init_vk_cache_seed;
    vk::UniquePipelineLayout pipeline_layout;
    Shader::Profile profile{};
    Shader::Pools pools;
    DrawIndirectParams draw_indirect_params{};
    // draw_indirect_params packed into one word for the stamp gate and the
    // runtime-input memo.
    u32 indirect_key_{};
    tsl::robin_map<size_t, std::unique_ptr<Program>> program_cache;
    tsl::robin_map<ComputePipelineKey, std::unique_ptr<ComputePipeline>> compute_pipelines;
    tsl::robin_map<GraphicsPipelineKey, std::unique_ptr<GraphicsPipeline>> graphics_pipelines;
    std::array<Shader::RuntimeInfo, MaxShaderStages> runtime_infos{};
    std::array<const Shader::Info*, MaxShaderStages> infos{};
    std::array<vk::ShaderModule, MaxShaderStages> modules{};
    std::array<Shader::Backend::Bindings, MaxShaderStages> preload_stage_starts{};
    std::array<bool, MaxShaderStages> preload_stage_has_bindings{};
    FetchShaderRef fetch_shader_ref{};
    GraphicsPipelineKey graphics_key{};
    ComputePipelineKey compute_key{};
    u32 num_new_pipelines{}; // new pipelines added to the cache since the game start
    // Persistent probe object for GetProgram; rebuilt in place every lookup.
    Shader::StageSpecialization spec_scratch{};
    // Result of the previous successful graphics lookup; a repeated key skips the
    // hash and map probe. Validated against pipe_gen, which ReplaceShader bumps.
    GraphicsPipelineKey last_graphics_key{};
    const GraphicsPipeline* last_graphics_pipeline{};
    u64 last_graphics_pipe_gen{};
    // Stamp-keyed key reuse: the register stamp the last successful key was
    // built at. While it repeats, every register-derived field of that key
    // still holds and only the stage resolve reruns (ReuseGraphicsKey).
    u64 last_key_stamp{};
    bool key_is_last{};    // graphics_key is byte-equal to last_graphics_key
    u64 stage_hash_diff{}; // OR of (old ^ new) over every stage hash an armed resolve rewrites
    bool key_reuse_hash_diff{};
    u64 key_reuse_diff_decisions{};
    u64 nonfull_mask_pipelines{};
    u64 graphics_lookups{};
    bool key_stamp_reuse{};
    bool key_reuse_validate{}; // ValidateOnly mode: every reuse is rebuilt and compared
    u64 key_reuse_hits{};
    u64 key_reuse_rebuilds{}; // stamp repeated, the stage resolve changed the key
    u64 key_reuse_stamp_misses{};
    u64 key_reuse_mismatches{};
    u64 key_refresh_same{}; // repeated key returned without a map probe
    // Cached value of the spec_mru_perm_probe setting, read once at construction.
    bool spec_mru_perm_probe{};
    // Stamp gate for BuildRuntimeInfo: while the graphics register stamp and
    // stage repeat, the rebuilt struct and its fingerprint hash are byte
    // identical, so both are skipped. Vertex and Fragment only - the other
    // arms read guest memory or untracked state. hash_valid is cleared on
    // every restamp: the new-program resolve returns before the hash site,
    // so a stale hash would alias the fingerprint of the PREVIOUS state.
    struct RuntimeInfoStamp {
        u64 stamp{};
        u64 ri_fp_hash{};
        // The indirect draw's SGPR offsets the Vertex arm read: not a
        // register, so not covered by the stamp.
        u32 indirect_key{};
        u8 stage{};
        bool valid{};
        bool hash_valid{};
    };
    std::array<RuntimeInfoStamp, MaxShaderStages> ri_stamp{};
    bool ri_stamp_gate{};
    // Register words the Vertex, Fragment and Compute runtime-info arms read,
    // with the struct and fingerprint hash they produced; an equal snapshot
    // restores both. Two entries per logical stage keep an alternating
    // program pair resident.
    static constexpr size_t kRuntimeInputWords = 96;
    struct RuntimeInputMemo {
        u64 ri_fp_hash{};
        std::array<u32, kRuntimeInputWords> words{};
        u8 n_words{};
        bool used{};
        bool hash_valid{};
        Shader::RuntimeInfo ri{};
    };
    std::array<std::array<RuntimeInputMemo, 2>, MaxShaderStages> ri_memo{};
    // The entry whose bytes runtime_infos[l_stage] holds; null after any other rebuild.
    std::array<RuntimeInputMemo*, MaxShaderStages> ri_memo_last{};
    bool ri_input_memo{};
    bool ri_memo_validate{};
    // ri_memo_fused_cmp: the snapshot also folds its words against the
    // candidate entry, so the common hit skips the memcmp scan entirely.
    bool ri_memo_fused_cmp{};
    u64 rimemo_hits{};
    u64 rimemo_misses{};
    u64 rimemo_restores{};
    u64 rimemo_vmiss{};
    u64 rimemo_fused{};
    u64 rimemo_scan{};
    // Fuse: cmp names the candidate's words and *diff receives the OR of every
    // differing word; without it the body is the plain snapshot.
    template <bool Fuse>
    SHAD_NO_INLINE u32 SnapshotRuntimeInputs(Shader::HwStage stage, u32* __restrict out,
                                             const u32* __restrict cmp, u64* diff) const;
    bool MemoRuntimeInfo(Shader::HwStage stage, Shader::SwStage l_stage, RuntimeInfoStamp& slot);
    SHAD_NO_INLINE void ValidateRuntimeInfoMemo(Shader::HwStage stage, Shader::SwStage l_stage,
                                                RuntimeInputMemo& e, RuntimeInfoStamp& slot);
    // Per logical stage: the last resolved program. Programs are added to
    // program_cache and never removed or re-seated (unique_ptr values survive
    // rehash), so a remembered (hash, Program*) pair is exactly what
    // try_emplace returns.
    // Under the params memo the slot also keeps the last binary-info
    // location; program_hash is separate from hash because a params miss
    // rewrites hash before GetProgram runs.
    struct StageIdentity {
        const u32* code{};
        const u64* hash_ptr{};
        u64 hash{};
        u32 len_dw{};
        Program* program{};
        u64 program_hash{};
    };
    std::array<StageIdentity, MaxShaderStages> stage_identity{};
    // GetProgram's cold arms, outlined so its frame carries neither a
    // StageSpecialization nor a compile path: the first-ever build of a
    // program, and the permutation resolve that runs when every fast tier
    // missed. Publish is every exit's hand-off to the pipeline lookups.
    SHAD_FORCE_INLINE u64 Publish(u32 out_slot, Shader::SwStage l_stage,
                                  const Shader::Info* out_info, vk::ShaderModule module,
                                  const Program* pgm, u32 perm_idx, u64 hash);
    SHAD_NO_INLINE u64 CreateProgramSlow(Shader::HwStage stage, Shader::SwStage l_stage,
                                         const Shader::ShaderParams& params,
                                         Shader::Backend::Bindings& binding, u32 out_slot,
                                         std::unique_ptr<Program>& created_slot, StageIdentity& id);
    SHAD_NO_INLINE u64 ResolvePermutationSlow(Shader::HwStage stage, Shader::SwStage l_stage,
                                              const Shader::ShaderParams& params,
                                              Shader::Backend::Bindings& binding, u32 out_slot,
                                              Program* program, u64 spec_fp, size_t key_len);
    bool shader_params_memo{};
    // Direct-mapped table behind stage_identity, indexed by the code address:
    // a program a stage returns to resolves from it, validated by the search's
    // own anchors and the hash re-read. Empty unless the entries setting is set.
    struct alignas(64) IdentityEntry {
        StageIdentity id;
    };
    std::vector<IdentityEntry> identity_table{};
    u32 identity_table_mask{};
    u64 params_table_hits{};
    u64 params_table_misses{};
    u64 params_prefetches{};
    u32 IdentitySlot(const u32* code) const noexcept {
        return static_cast<u32>(
                   ((reinterpret_cast<uintptr_t>(code) >> 8) * 0x9E3779B97F4A7C15ull) >> 40) &
               identity_table_mask;
    }
    u64 pgmid_map_hits{};
    u64 pgmid_map_probes{};
    u64 params_hits{};
    u64 params_misses{};
    template <typename Pgm>
    Shader::ShaderParams ResolveParams(Shader::SwStage l_stage, const Pgm& pgm);
    // Canonical specialization key: the sharp bytes the specialization reads,
    // masked, plus the runtime-info hash, the start bindings and the fetch
    // shader address. Value 2 keeps the last key per stage so a repeat is a
    // memcmp; the slot names one permutation of one program under one pipe_gen.
    struct alignas(64) GatherSlot {
        const Program* program{};
        u64 pipe_gen{};
        u64 perm_hash{};
        vk::ShaderModule module{};
        u32 perm_idx{};
        u32 len{};
        alignas(64) std::array<u8, 4096> buf{};
        // The gather inputs the key in buf was folded from. Tail members on purpose: buf stays at
        // offset 64 so the slot_prefetch above GetProgram keeps covering the key's first 256 B.
        // A byte-identical repeat of these under pre_same resolves to the same permutation
        // without running the gather at all (gather_input_memo). in_program is null when no
        // record stands; the program is named here rather than inferred from slot.program
        // because a first lookup of a program with no permutations yet fills the slot without
        // running the gather, and must not inherit the previous program's record.
        const Program* in_program{};
        u32 in_len{};
        u64 in_pgm_base{};
        u64 in_ri_hash{};
        std::array<u32, 2> in_bind{};
        alignas(64) std::array<u32, kGatherMemoDw> in_flat{};
    };
    std::array<GatherSlot, MaxShaderStages> gather_slots{};
    // The specialization key under construction. A member, not a 4 KB stack
    // array in the per-draw lookup: sized to GatherSlot::buf because the
    // validate mode copies a whole slot into it. Written only by the parser
    // thread, which is the sole entry to the lookup.
    alignas(64) std::array<u8, 4096> key_scratch{};
    u64 lookup_pipe_gen_{}; // pipe_gen of the current pipeline lookup
    void (*pre_compile_hook_)(void*){};
    void* pre_compile_user_{};
    void (*pre_replace_hook_)(void*){};
    void* pre_replace_user_{};
    u8 spec_fp_canonical{};
    bool spec_fp_validate{}; // ValidateOnly mode: every hit is rebuilt and compared
    bool spec_fp_slot_inplace{};
    bool spec_fp_front{};
    bool spec_key_align{};
    bool slot_prefetch{};
    bool spec_key_fused{}; // set only under spec_fp_canonical == 2
    bool gather_input_memo{};
    u64 specfp_slot_hits{};
    u64 specfp_mru_hits{};
    u64 specfp_mru2_hits{};
    u64 specfp_table_hits{};
    u64 specfp_rebuilds{};
    u64 specfp_validate_misses{};
    u64 specfp_inplace_bytes{};
    u64 specfp_ri_rehash{};
    u64 specfp_front_hits{};
    u64 specfp_slot_pf{};
    u64 specfp_fused{};
    u64 specfp_fused_miss{};
    /// Gather-input memo, per window: probes = pre_same calls with an armed record, hits = the
    /// subset whose inputs were byte-identical, wprobes/whits the same for walker programs, recs
    /// = records written, big = record-step calls skipped because the flat window exceeds
    /// kGatherMemoDw, dw = sum of the compared window over probes.
    u64 gim_probes{};
    u64 gim_hits{};
    u64 gim_wprobes{};
    u64 gim_whits{};
    u64 gim_recs{};
    u64 gim_big{};
    u64 gim_dw{};
    /// Descriptors created with and without the in-place read verdict, cumulative.
    u64 sharp_direct_img{};
    u64 sharp_slow_img{};
    u64 sharp_direct_buf{};
    u64 sharp_slow_buf{};
    u64 sharp_direct_smp{};
    u64 sharp_slow_smp{};
    void NoteSharpVerdicts(const Shader::Info& info);
    void ValidateSpecHit(const Program& program, u32 hit_idx, const Shader::Info& info,
                         const Shader::RuntimeInfo& runtime_info, Shader::Backend::Bindings start);
    bool RunParallelPipelinePreload(const std::filesystem::path& cache_dir, bool is_stage2,
                                    u32 worker_count,
                                    VideoCore::Precompile::PrecompileProgress* progress,
                                    const VideoCore::Precompile::PrecompileStateRecord* next_state);

    struct PreloadStateResetGuard {
        PipelineCache& self;
        ~PreloadStateResetGuard() {
            self.ClearPreloadStageState();
        }
    };
    SHAD_NO_INLINE void NoteFusedDiff(const u8* before, const u8* after, size_t key_len, u64 diff);
    // Cached value of the spec_fp_cache setting, read once at construction (before WarmUp so
    // deserialized permutations get signatures). Gates the spec-fingerprint tier and the
    // (sig, sig2) permutation resolve in GetProgram; off means byte-identical legacy behavior.
    bool spec_fp_cache{};

    struct ShaderProf {
        bool enabled{};
        bool dirty{};
        bool in_init{};
        u64 threshold_ns{};
        std::chrono::steady_clock::time_point last_summary_tp{};

        u64 cache_load_ns{};
        size_t cache_init_bytes{};
        u64 warmup_total_ns{};
        u64 warmup_gfx_vk_ns{};
        u64 warmup_cs_vk_ns{};
        u32 warmup_gfx_pipes{};
        u32 warmup_cs_pipes{};
        u32 warmup_cache_hits{};
        u32 warmup_cache_feedback_total{};
        u64 init_save_ns{};
        size_t init_save_bytes{};

        struct Lookup {
            u32 compiled_stages{};
            u32 compiled_mask{};
            u64 tr_ns{};
            u64 spv_ns{};
            u64 mod_ns{};
            u64 total_ns{};
        } cur{};

        u64 new_programs{};
        u64 compiled_modules{};
        u64 tr_total_ns{};
        u64 tr_max_ns{};
        u64 spv_total_ns{};
        u64 spv_max_ns{};
        u64 mod_total_ns{};
        u64 mod_max_ns{};
        u64 compile_total_ns{};
        u64 compile_max_ns{};

        u64 gfx_pipes{};
        u64 gfx_total_ns{};
        u64 gfx_vk_total_ns{};
        u64 gfx_max_ns{};
        u64 gfx_vk_max_ns{};

        u64 cs_pipes{};
        u64 cs_total_ns{};
        u64 cs_vk_total_ns{};
        u64 cs_max_ns{};
        u64 cs_vk_max_ns{};

        u64 hook_total_ns{};
        u64 reg_total_ns{};

        u64 saves{};
        u64 save_vk_get_total_ns{};
        u64 save_io_total_ns{};
        u64 save_max_ns{};
        size_t last_save_bytes{};

        u64 async_enqueued{};
        u64 async_dedup_skips{};
        u64 async_sync_fallbacks{};
        u64 async_sync_no_off{};
        u64 async_sync_no_val{};
        u64 async_sync_no_hs{};
        u64 async_sync_no_cb{};
        u64 async_fb_nocb{};
        u64 async_fb_imgw{};
        u64 async_fb_bufw{};
        u64 async_jobs_done{};
        u64 async_fe_total_ns{};
        u64 async_fe_max_ns{};
        u64 async_pub_total_ns{};
        u64 async_pub_max_ns{};
        u64 async_be_total_ns{};
        u64 async_be_max_ns{};
        u64 async_pipe_total_ns{};
        u64 async_vk_total_ns{};
        u64 async_vk_max_ns{};
    } shader_prof{};

    void RecordShaderCompileProf(u64 tr_ns, u64 spv_ns, u64 mod_ns, u64 total_ns,
                                 Shader::SwStage stage);
    void FinishPipelineProf(bool is_compute, u64 hash, u64 hook_ns, u64 pipe_ns, u64 vk_ns,
                            u64 reg_ns, u32 active_stage_mask, bool built_pipeline);
    void DumpShaderProfSummary(bool final_dump);

    // Only if Config::collectShadersForDebug()
    tsl::robin_map<vk::ShaderModule,
                   std::vector<std::variant<GraphicsPipelineKey, ComputePipelineKey>>>
        module_related_pipelines;

    bool async_shaders_{};
    bool async_pipeline_save_{};
    u64 async_generation_{0};
    AsyncPlan async_plan_{};
    AsyncPlan* active_async_plan_{};
    bool async_probe_only_{false};
    bool async_probe_missed_{false};
    tsl::robin_set<u64> in_flight_jobs_{};
    tsl::robin_map<u64, Shader::PersistentSrtInfo> srt_cache_{};
    tsl::robin_map<u64, Shader::FrontendPrescan> prescan_cache_{};
    std::array<Shader::Info, MaxShaderStages> deferred_stub_infos_{};
    std::unique_ptr<AsyncCompiler> async_compiler;
};

} // namespace Vulkan
