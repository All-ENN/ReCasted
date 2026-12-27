// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "common/assert.h"
#include "common/recursive_lock.h"
#include "common/shared_first_mutex.h"
#include "core/memory.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/page_manager.h"
#include "video_core/perf_stats.h"
#include "video_core/renderer_vulkan/cp_stage_stream.h"
#include "video_core/renderer_vulkan/vk_fsr3_pass.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/skipcache/skipcache.h"
#include "video_core/texture_cache/texture_cache.h"

namespace AmdGpu {
struct Liverpool;
}

namespace Core {
class MemoryManager;
}

namespace Vulkan {

// The assert body, outlined for the bind paths.
SHAD_NO_INLINE void BindAssertFailed();

class GraphicsPipeline;
class Runtime;

class Rasterizer {
public:
    explicit Rasterizer(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                        AmdGpu::Liverpool* liverpool);
    ~Rasterizer();

    [[nodiscard]] Scheduler& GetScheduler() noexcept {
        return scheduler;
    }

    [[nodiscard]] Runtime& GetRuntime() noexcept {
        return runtime;
    }

    [[nodiscard]] VideoCore::BufferCache& GetBufferCache() noexcept {
        return buffer_cache;
    }

    enum class SyncWaitSite : u8 {
        Other = 0,
        FenceC52fSeq,
        FenceRbw,
        FenceDma,
        FenceDlimg,
        Presenter,
        Finish,
        GdsRead,
        DmaUnmapped,
        BeforeCpWrite,
        Count,
    };

    void RunOnCacheThreadSync(Common::UniqueFunction<void> fn,
                              SyncWaitSite site = SyncWaitSite::Other);
    void SendCacheCommandSync(Common::UniqueFunction<void> fn);
    void WaitCacheIdle();
    void OnBeforeCpWrite();
    void ExecuteCpStagePacket(const CpStageHeader& hdr, const u8* payload);
    void OnCacheWorkerIdlePoll();
    [[nodiscard]] bool HasCacheWaiterWork() const noexcept;
    bool IsCpAsync() const noexcept {
        return cp_async_;
    }

    [[nodiscard]] Fsr3::Fsr3Pass* GetFsr3Pass() const noexcept {
        return fsr3_pass_.get();
    }

    [[nodiscard]] VideoCore::TextureCache& GetTextureCache() noexcept {
        return texture_cache;
    }

    void Draw(bool is_indexed, u32 index_offset = 0);
    void DrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 size, u32 max_count,
                      VAddr count_address, u16 vertex_sgpr_offset, u16 instance_sgpr_offset);

    void DispatchDirect();
    void DispatchIndirect(VAddr address, u32 offset, u32 size);

    void ScopeMarker(fmt::string_view fmt, fmt::format_args args, auto&& func) {
        if (host_markers_enabled) {
            ScopeMarkerBegin(fmt::vformat(fmt, args));
            func();
            ScopeMarkerEnd();
        } else {
            func();
        }
    }

    void ScopeMarkerBegin(const std::string_view& str, bool from_guest = false);
    void ScopeMarkerEnd(bool from_guest = false);
    void ScopedMarkerInsert(const std::string_view& str, bool from_guest = false);
    void ScopedMarkerInsertColor(const std::string_view& str, const u32 color,
                                 bool from_guest = false);

    void FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds);
    void CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds);
    u32 ReadDataFromGds(u32 gsd_offset);
    bool InvalidateMemory(VAddr addr, u64 size, bool assume_locks = false);
    bool TryCpWriteBacking(VAddr addr, const void* data, u64 size);
    bool ReadMemory(VAddr addr, u64 size, bool assume_locks = false);
    bool TryHandleDisjointReadFault(void* context, VAddr addr) noexcept;
    bool IsMapped(VAddr addr, u64 size);
    void MapMemory(VAddr addr, u64 size);
    void RegisterMemory(VAddr addr, u64 size);
    void UnmapMemory(VAddr addr, u64 size);

    u64 Flush(Scheduler::FlushReason reason = Scheduler::FlushReason::Other);
    void Finish();
    void OnSubmit();
    void OnFence();
    void BumpMegaSyncEpoch();
    [[nodiscard]] bool OcclusionTranslated() const noexcept;
    void OcclusionEvent(VAddr address, u32 pairs);
    [[nodiscard]] bool HasPendingOcclusionEvents() const noexcept;
    [[nodiscard]] bool HasUnflushedOcclusionEvents() const noexcept;
    void FlushPendingOcclusion(bool wait);
    bool TryDeferFenceAfterOcclusion(Common::UniqueFunction<void>&& signal_fn);
    bool TryDeferFenceWriteAfterOcclusion(void* write_addr, u64 write_data, u32 write_bytes,
                                          bool signal_irq = false);

    // Scopes a guest-copy hold to one packet run: the caller yields to guest
    // threads between runs and the submit loop sleeps, so the hold must not
    // outlive this object.
    class PacketRunGuard {
    public:
        explicit PacketRunGuard(Rasterizer* r) : r_{r} {
            if (r_) {
                r_->BeginPacketRun();
            }
        }
        ~PacketRunGuard() {
            if (r_) {
                r_->EndPacketRun();
            }
        }
        PacketRunGuard(const PacketRunGuard&) = delete;
        PacketRunGuard& operator=(const PacketRunGuard&) = delete;

    private:
        Rasterizer* r_;
    };
    void BeginPacketRun();
    void EndPacketRun();
    /// The command drain runs fault-download hops inline; none may run under the hold.
    void DropCopyHoldForCommands();

    PipelineCache& GetPipelineCache() {
        return pipeline_cache;
    }

    template <typename Func>
    void ForEachMappedRangeInRange(VAddr addr, u64 size, Func&& func) {
        const auto range = decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
        Common::RecursiveSharedLock lock{mapped_ranges_mutex};
        for (const auto& mapped_range : (mapped_ranges & range)) {
            func(mapped_range);
        }
    }

    bool QueryMappedRange(VAddr addr, VAddr& lo, VAddr& hi);

    std::thread::id GetGpuCommandProcessorThread();
#ifdef __linux__
    u32 GetGpuCommandProcessorThreadId();
#endif

private:
    // Returns whether the memo it consumed or refilled may certify the next
    // draw's glue (draw_glue_memo); false whenever the glue is off.
    bool PrepareRenderState(const GraphicsPipeline* pipeline);
    const RenderState& BeginRendering(const GraphicsPipeline* pipeline);
    void Resolve();
    void DepthStencilCopy(bool is_depth, bool is_stencil);
    void EliminateFastClear();

    bool UpdateDynamicState(const GraphicsPipeline* pipeline, bool is_indexed);
    void UpdateViewportScissorState() const;
    void UpdateDepthStencilState() const;
    void UpdatePrimitiveState(bool is_indexed) const;
    void UpdateRasterizationState() const;
    void UpdateColorBlendingState(const GraphicsPipeline* pipeline) const;

    bool FilterDraw();
    bool FilterDrawSlow();

    void BindBuffers(const Shader::Info& stage, Shader::Backend::Bindings& binding,
                     Shader::PushData& push_data);
    std::pair<const VideoCore::Buffer*, u64> ObtainFallbackBufferResolved(
        VAddr addr, u64 raw_size, bool pre_clamped, VideoCore::ObtainBufferFlags flags,
        u64 stream_threshold, std::optional<Core::MemoryManager::GuestCopyScope>& copy_scope,
        u64& out_size, bool* out_fast_clean = nullptr);
    void BindTextures(const Shader::Info& stage, Shader::Backend::Bindings& binding);
    bool BindResources(const Pipeline* pipeline);

    void BindVertexBuffers(const GraphicsPipeline* pipeline, u32 auto_vertex_limit = 0);
    void BindIndexBuffer(u32 index_offset = 0, bool is_indirect = false);

    void ResetBindings(bool is_compute);

    bool IsComputeMetaClear(const Pipeline* pipeline);
    bool IsComputeImageCopy(const Pipeline* pipeline);
    bool IsComputeImageClear(const Pipeline* pipeline);
    bool TryClearImageConstHLE(VAddr dst_addr, u64 write_bytes, u32 fill_bits = 0,
                               u8* out_rej = nullptr);
    bool TryClearImagePatternHLE(VAddr dst_addr, u64 write_bytes, std::span<const u32> pattern,
                                 u8* out_rej = nullptr);
    bool TryFillBufferConstHLE(VAddr dst_addr, u64 write_bytes, u32 fill_bits = 0);
    /// The three compute shortcuts, out of the graphics bind path's lines.
    SHAD_NO_INLINE bool TakeComputeShortcut(const Pipeline* pipeline);
    /// Builds a pipeline's descriptor write plan from the list this bind just emitted.
    SHAD_NO_INLINE void BuildBindWritePlan(const Pipeline* pipeline);

    /// The once-per-300-frames [SkipCache] telemetry block, out of OnSubmit's lines.
    void EmitSkipcacheTelemetry(VideoCore::Skipcache::Framework& skipcache);
    /// The once-per-300-frames [Perf] VRAM telemetry block, out of OnSubmit's lines.
    void EmitVramTelemetry(u64 frame);

private:
    // BeginRendering skip cache (verify contract in skipcache.h). The snapshot
    // is always clear-free: populate refuses any state carrying a clear flag,
    // which subsumes the consumed-on-read CMASK and level-triggered
    // register-clear traps. Guards are read-only and run BEFORE the slow path
    // can consume meta.
    struct BrAttachmentGuard {
        VAddr meta_addr{}; // 0 = no metadata
        VideoCore::ImageId image_id{};
        u64 image_uid{};
        const void* backing{};
        vk::ImageLayout expected_layout{};
        vk::AccessFlags2 expected_access{};
        u32 base_level{}, base_layer{}, num_levels{}, num_layers{};
    };
    struct BeginRenderingCache {
        bool valid{};
        bool attachment_feedback_loop{};
        bool has_db{};
        u32 cb_count{};
        const GraphicsPipeline* pipeline{}; // compared, never dereferenced
        VideoCore::Skipcache::DrawToken token{};
        u64 meta_gen{};
        u64 layout_gen{};
        RenderState state{}; // clear-free by populate refusal
        std::array<BrAttachmentGuard, AmdGpu::NUM_COLOR_BUFFERS> cb_guard{};
        BrAttachmentGuard db_guard{};
    };
    bool BrProbe(const VideoCore::Skipcache::DrawToken& token, const GraphicsPipeline* pipeline);
    bool BrGuardAttachment(const BrAttachmentGuard& g, VideoCore::Skipcache::CacheCounters& ctr);
    SHAD_FORCE_INLINE const RenderState& BrReplay(const GraphicsPipeline* pipeline);
    void BrVerify(const RenderState& fresh, const VideoCore::Skipcache::DrawToken& token);
    void BrPopulate(const RenderState& fresh, const VideoCore::Skipcache::DrawToken& token,
                    const GraphicsPipeline* pipeline);
    static void BrInvalidateThunk(void* self) {
        static_cast<Rasterizer*>(self)->br_cache_.valid = false;
    }
    BeginRenderingCache br_cache_{};
    bool br_readback_gate_{}; // readbackLinearImages snapshot: cache off when set
    bool batch_copy_lock_{};
    bool clamp_auto_vtx_{};  // settings snapshot, read at draw rate
    // Interval flush: a readback fence otherwise waits on the whole body
    // recorded since the last submit. Boot-latched; 0 = off.
    u32 flush_draw_interval_{};
    u32 draws_since_flush_{};
    u64 flush_tick_{};
    // Inside a run of draws writing readback-prone
    // buffers, and the run's length; flushes it adds, for the log.
    bool tracker_lock_spin_{};
    bool prone_run_{};
    u32 prone_run_draws_{};
    u64 writer_flushes_{};
    u64 interval_flushes_{};
    // ring_drain_flush_draws: boot-latched, clamped to >= 32 and rounded up to
    // the multiple of 32 that actually fires; 0 = off.
    u32 ring_drain_flush_draws_{};
    u64 drain_flushes_{};
    u32 drain_reach_{};
    u64 drain_polls_{};
    u64 drain_busy_{};
    u64 drain_draw_sum_{};
    u32 drain_draw_max_{};
    // Snapshot of the framework's FindImage counters at the last report; the
    // per-window line prints the deltas (Forced mode never resets them).
    VideoCore::Skipcache::CacheCounters findimg_last_{};
    VideoCore::Skipcache::CacheCounters br_last_{};
    VideoCore::Skipcache::CacheCounters rt_last_{};
    // Moves of the register stamp the render target memo keys on: its miss floor.
    u64 rt_stamp_last_{};
    u64 rt_stamp_moves_{};
    // The whole-register-file stamp's moves beside the keyed lane; the gap is the lane's win.
    u64 rt_gfx_last_{};
    u64 rt_gfx_moves_{};
    // Last drained framework counters of the descriptor delta cache; the
    // DESCDELTA line prints the window's miss lanes from the difference.
    VideoCore::Skipcache::CacheCounters desc_last_{};
    VideoCore::Skipcache::CacheCounters dynstate_last_{};
    u64 dyn_stamp_last_{};
    u64 gfx_stamp_last_{};
    /// Flushes at the draw interval, or now when the prone-write run the
    /// draw just recorded belongs to is due for its flush.
    void MaybeIntervalFlush(bool prone_write);
    bool bind_prefetch_{};
    // One guest-copy shared hold per packet run (guest_copy_hold_segment).
    // The hold may cover GPU waits, never a wait on a guest thread; every
    // path that can block on one drops it first.
    std::optional<Core::MemoryManager::GuestCopyScope> run_copy_hold_;
    bool in_packet_run_{};
    bool segment_copy_hold_{};
    u64 hold_arms_{};
    u64 hold_draws_covered_{};
    u64 hold_drops_run_{};
    u64 hold_drops_flush_{};
    u64 hold_drops_wait_{};
    u64 hold_drops_cmd_{};
    u64 hold_compiles_{};
    void ArmCopyHold();
    void DropCopyHold(u64& counter);
    static void PreCompileThunk(void* self) {
        auto* r = static_cast<Rasterizer*>(self);
        r->DropCopyHold(r->hold_compiles_);
    }
    u64 bindpf_img_{};
    u64 bindpf_backing_{};
    // bind_write_plan: the mode, this bind's verdicts, and the write list the
    // pipeline is handed (the plan's on a hit, the rebuilt one otherwise).
    u32 bind_write_plan_{};
    bool plan_hit_{};
    bool plan_rejected_{};
    vk::WriteDescriptorSet* bind_writes_{};
    u32 bind_write_n_{};
    // The info array extents the bind filled, handed to the delta probe.
    u32 bind_buffer_n_{};
    u32 bind_image_n_{};
    bool desc_delta_flat_{};
    u64 bindplan_flat_{};
    u64 bindplan_binds_{};
    u64 bindplan_hits_{};
    u64 bindplan_builds_{};
    u64 bindplan_dyn_{};
    u64 bindplan_defer_{};
    u64 bindplan_mismatch_{};
    bool bind_noop_{};
    bool memo_first_{};
    bool bind_lean_{};
    u64 bindlean_primes_{};
    u64 bindlean_full_{};
    // findimg_slot_hint: the bound pipeline's hint cursor for BindTextures,
    // both null when off. Every binding ordinal consumes one slot, rejected
    // or not, so the ordinals stay stable from the first bind.
    bool findimg_hint_{};
    u16* image_hint_cur_{};
    u16* image_hint_end_{};
    void SkipImageHints(size_t n) {
        image_hint_cur_ +=
            std::min<size_t>(n, static_cast<size_t>(image_hint_end_ - image_hint_cur_));
    }
    void RejectImageBindings(u32 num_bindings) {
        plan_rejected_ = true;
        SkipImageHints(num_bindings);
        for (u32 i = 0; i < num_bindings; ++i) {
            image_bindings.emplace_back();
        }
        if (!plan_hit_) {
            image_descriptor_array_sizes.push_back(num_bindings);
        }
    }
    u64 bindnoop_hits_{};
    u64 bindnoop_slow_{};
    u64 tsc_hz_{}; // measured once at construction; the estimator sleeps ~101ms

    // BindingSkip LEARNING probe state (observation snapshot, not a cache).
    struct BindingSkipProbeState {
        struct StageSnap {
            u64 pgm_hash{};
            std::array<u32, 16> user_data{};
        };
        const Pipeline* pipeline{};
        u64 tick{};
        u32 num_stages{};
        std::array<StageSnap, 8> stages{};
        bool valid{};
    };
    SHAD_NO_INLINE void BindingSkipProbeBody(const Pipeline* pipeline);
    BindingSkipProbeState bs_probe_{};

    // PrepareRenderState memo: with the CB/DB registers, extent hints and
    // texture-cache structure unchanged, the render-target resolution from the
    // previous draw replays: cb_descs/db_desc still hold the identically
    // constructed (and identically rebased) descriptors, so only the image
    // ids, is_target marks and bound_images entries need re-establishing.
    struct PrepareRtMemo {
        bool valid{};
        u64 reg_stamp{};
        u64 tex_gen{};
        u64 pipe_gen{};
        const GraphicsPipeline* pipeline{}; // compared, never dereferenced
        u32 cb_count{};
        std::array<VideoCore::ImageId, AmdGpu::NUM_COLOR_BUFFERS> cb_id{};
        // Debug-only audit snapshot (RtMemoProbe's NDEBUG block).
        std::array<u64, AmdGpu::NUM_COLOR_BUFFERS> cb_uid{};
        VideoCore::ImageId db_id{};
        u64 db_uid{};
    };
    bool RtMemoProbe(const GraphicsPipeline* pipeline, u64 reg_stamp, u64 tex_gen, u64 pipe_gen);
    SHAD_FORCE_INLINE void RtMemoReplay();
    void RtMemoVerifyPopulate(bool would_hit, const GraphicsPipeline* pipeline, u64 reg_stamp,
                              u64 tex_gen, u64 pipe_gen);
    PrepareRtMemo rt_memo_{};

    // UpdateDynamicState memo: every value the five updaters compute is a pure
    // function of the stamped graphics registers, the pipeline write masks, the
    // feedback-loop flag and immutable device caps, and each setter marks a
    // dirty bit exactly when it writes one - so an unchanged key marks nothing
    // and Commit emits nothing. dyn_gen covers the three Invalidate() sites,
    // which re-arm every bit without changing a value.
    struct DynStateMemo {
        u64 reg_stamp{};
        u64 dyn_gen{};
        u64 pipe_gen{};
        const GraphicsPipeline* pipeline{}; // compared, never dereferenced
        u32 flags{}; // 0 invalid; bit0 valid, bit1 feedback loop, bit2 indexed
        // The only pipeline field the updaters read; the stamp-lane keying
        // compares it instead of the pipeline identity.
        std::array<vk::ColorComponentFlags, AmdGpu::NUM_COLOR_BUFFERS> write_masks{};
    };
    bool DynMemoProbe(VideoCore::Skipcache::CacheCounters& ctr, const GraphicsPipeline* pipeline,
                      u32 flags, u64 reg_stamp, u64 dyn_gen, u64 pipe_gen);
    DynStateMemo dyn_memo_{};
    bool dyn_memo_enabled_{};
    bool dyn_class_stamp_{};
    // CPWRITE census, GPU command thread only: plain adds, drained per300f.
    u64 cpwrite_seen_{};
    u64 cpwrite_armed_{};
    u64 cpwrite_backing_{};
    u64 cpwrite_gpu_{};
    u64 cpwrite_nofit_{};
    u64 cpwrite_nobacking_{};

    // Pipeline bind dedup: {handle, bind point} last issued on this cmdbuf.
    void BindPipelineDedup(vk::PipelineBindPoint point, vk::Pipeline handle);
    std::array<vk::Pipeline, 2> last_bound_pipeline_{};
    std::array<u64, 2> last_bound_pipeline_gen_{};
    u64 last_bound_tick_{};

    // Vertex input memo: the layout last set on this command buffer, so a draw with the same one
    // skips setVertexInputEXT. Cleared at every session end; the foreign gen catches the blit
    // helper and host passes, whose graphics pipelines replace the dynamic vertex input state.
    VertexInputs<vk::VertexInputAttributeDescription2EXT> vertex_input_attributes_;
    VertexInputs<vk::VertexInputBindingDescription2EXT> vertex_input_bindings_;
    u64 vertex_input_tick_{};
    u64 vertex_input_foreign_gen_{};
    bool vertex_input_valid_{};
    bool vertex_input_from_layout_{};
    u64 vinput_calls_{};
    u64 vinput_sets_{};

    // Vertex buffer binding memo: dedup cmdbuf.bindVertexBuffers calls within the same tick.
    VertexInputs<vk::Buffer> vbuffer_buffers_;
    VertexInputs<vk::DeviceSize> vbuffer_offsets_;
    VertexInputs<vk::DeviceSize> vbuffer_sizes_;
    VertexInputs<vk::DeviceSize> vbuffer_strides_;
    struct VtxBufferRange {
        VAddr base_address;
        VAddr end_address;
        const VideoCore::Buffer* buffer;
        u64 offset;

        [[nodiscard]] size_t GetSize() const noexcept {
            return end_address - base_address;
        }
    };
    VertexInputs<AmdGpu::Buffer> vtx_guest_buffers_;
    VertexInputs<VtxBufferRange> vtx_ranges_;
    VertexInputs<u32> vtx_attr_sizes_;
    VertexInputs<vk::Buffer> vtx_host_buffers_;
    VertexInputs<vk::DeviceSize> vtx_host_offsets_;
    VertexInputs<vk::DeviceSize> vtx_host_sizes_;
    VertexInputs<vk::DeviceSize> vtx_host_strides_;
    u64 vbuffer_tick_{};
    u64 vbuffer_foreign_gen_{};
    bool vbuffer_valid_{};

    // Index buffer binding memo: dedup cmdbuf.bindIndexBuffer calls within the same tick.
    vk::Buffer ibuffer_buffer_{};
    u64 ibuffer_offset_{};
    u32 ibuffer_size_{};
    vk::IndexType ibuffer_type_{};
    u64 ibuffer_tick_{};
    u64 ibuffer_foreign_gen_{};
    bool ibuffer_valid_{};

    // vertex_layout_memo: the layout last built, and its key. The layout is a function of each
    // attribute's format, stride and step-rate type plus the two step rates, whatever pipeline
    // carries the fetch shader.
    bool ReadVertexLayout(const GraphicsPipeline* pipeline,
                          VertexInputs<AmdGpu::Buffer>& guest_buffers);
    VertexInputs<vk::VertexInputAttributeDescription2EXT> layout_attributes_;
    VertexInputs<vk::VertexInputBindingDescription2EXT> layout_bindings_;
    VertexInputs<u64> layout_keys_;
    u32 layout_step0_{};
    u32 layout_step1_{};
    bool layout_valid_{};
    bool layout_all_step_none_{};
    bool vertex_layout_memo_{};
    u64 vlayout_calls_{};
    u64 vlayout_builds_{};
    u64 filter_true_stamp_{};

    friend class VideoCore::BufferCache;

    const Instance& instance;
    Scheduler& scheduler;
    Runtime& runtime;
    VideoCore::PageManager page_manager;
    VideoCore::BufferCache buffer_cache;
    VideoCore::TextureCache texture_cache;
    AmdGpu::Liverpool* liverpool;
    Core::MemoryManager* memory;
    boost::icl::interval_set<VAddr> mapped_ranges;
    Common::SharedFirstMutex mapped_ranges_mutex;
    // Generation for IsMapped's per-thread interval cache.
    std::atomic<u64> mapped_ranges_gen_{0};
    PipelineCache pipeline_cache;
    const bool host_markers_enabled;
    const bool guest_markers_enabled;

    struct ImageBinding {
        VideoCore::ImageId image_id;
        VideoCore::TextureCache::ImageDesc desc;
    };
    std::array<ImageBinding, AmdGpu::NUM_COLOR_BUFFERS> cb_descs;
    ImageBinding db_desc;

    boost::container::static_vector<vk::DescriptorImageInfo, Shader::NUM_IMAGES> image_infos;
    struct BoundBuffer {
        const VideoCore::Buffer* buffer;
        u64 offset;
        u32 size;
        u32 atomic_tag;
        vk::AccessFlags2 src_access;

        BoundBuffer(const VideoCore::Buffer* buffer_, u64 offset_, u64 size_,
                    vk::AccessFlags2 src_access_, u32 atomic_tag_ = 0)
            : buffer{buffer_}, offset{offset_}, size{static_cast<u32>(size_)},
              atomic_tag{atomic_tag_}, src_access{src_access_} {}
    };
    std::vector<BoundBuffer> bound_buffers;
    std::vector<VideoCore::ImageId> bound_images;

    Pipeline::DescriptorWrites set_writes;
    // 120 bytes: unaligned it straddles three cache lines, so every draw's
    // rebuild touches a third line for eight bytes of it.
    alignas(64) Shader::PushData push_data{};
    // push_vp_memo: the high-water mark of the previous draw's buffer-offset
    // writes, pinned into push_data's second line so the prefix clear and the
    // mark share the lines the build already writes. Every byte at or past
    // the mark is zero, which the dedup's byte-identity needs.
    u32 push_bo_hw_{Shader::NUM_BUFFERS};
    u64 vp_push_stamp_{};
    bool push_vp_memo_{};
    SHAD_NO_INLINE void RefreshViewportPush();

    static_assert(std::is_trivially_destructible_v<ImageBinding>);
    // Objects built once; PrimeNext hands out the next one untouched for an
    // in-place prime, emplace_back rebuilds one with construct_at.
    struct ImageBindingList {
        std::array<ImageBinding, Shader::NUM_IMAGES> slots{};
        u32 n{};
        void clear() noexcept {
            n = 0;
        }
        ImageBinding& PrimeNext() {
            if (n == slots.size()) [[unlikely]] {
                BindAssertFailed();
            }
            return slots[n++];
        }
        template <typename... Args>
        ImageBinding& emplace_back(Args&&... args) {
            return *std::construct_at(&PrimeNext(), std::forward<Args>(args)...);
        }
        ImageBinding& operator[](size_t i) {
            return slots[i];
        }
        ImageBinding* begin() {
            return slots.data();
        }
        ImageBinding* end() {
            return slots.data() + n;
        }
    };
    ImageBindingList image_bindings;
    // Constructed and destroyed two or three times per draw as a local.
    boost::container::static_vector<u32, Shader::NUM_IMAGES> image_descriptor_array_sizes;
    bool attachment_feedback_loop{};

    std::array<vk::DescriptorBufferInfo, Shader::NUM_BUFFERS> buffer_infos{};
    u32 buffer_info_n_{};

    // Buffer bind scratch census: five stores per stage, none per binding.
    u64 bindscratch_calls_{};
    u64 bindscratch_binds_{};
    u64 bindscratch_bindmax_{};
    u64 bindscratch_infos_{};
    u64 bindscratch_infomax_{};

    // rt_state_stamp: the render-target memo and the render-scope cache key on
    // the stamp's rt lane and on the pipeline key's mrt_mask (and colour sample
    // counts) instead of the pipeline identity, and compare the depth_control
    // and color_control bits their bodies read against these populate-time
    // snapshots. draw_samples_target_ is the render-scope body's one
    // non-register input: whether this draw binds a colour target as a texture.
    u64 RtLaneStamp() const noexcept;
    bool rt_state_stamp_{};
    u32 rt_memo_mrt_mask_{};
    u32 rt_memo_depth_bits_{};
    u32 rt_memo_color_bits_{};
    u32 br_mrt_mask_{};
    u32 br_depth_bits_{};
    u32 br_color_bits_{};
    std::array<u8, AmdGpu::NUM_COLOR_BUFFERS> br_color_samples_{};
    bool draw_samples_target_{};
    // push_vp_memo census: probes, stamp hits and the summed high-water marks.
    u64 pushvp_probes_{};
    u64 pushvp_hits_{};
    u64 pushvp_bow_{};
    // The attachment views the memo left in place, for the mode-3 audit.
    std::array<VideoCore::ImageViewInfo, AmdGpu::NUM_COLOR_BUFFERS> rt_memo_cb_view_{};
    VideoCore::ImageViewInfo rt_memo_db_view_{};
    // BRRT census: the three ctl-bits veto inputs, and misses whose fresh
    // state equalled the snapshot they replaced (with the pass still open).
    u64 br_veto_depth_{}, br_veto_color_{}, br_veto_fbl_{}, br_same_state_{}, br_same_open_{};
    // br_mem_fast_state latch and its census: moved-mem_gen probes
    // re-certified from the attachment words.
    bool br_mem_fast_state_{};
    u64 br_mem_recert_{};
    /// Valid until the next BeginRendering. Nothing between
    /// Rasterizer::BeginRendering and scheduler.BeginRendering(state) writes
    /// br_cache_.state or fresh_state_ (a flush inside the binds only clears
    /// valid), so a reference to either survives the binds.
    RenderState fresh_state_{};

    // draw_glue_memo: one certificate over the three per-draw memos. Armed by
    // a draw on which all three consumed or refilled their memo; the next
    // draw with the same whole-file register stamp and pipeline, and the
    // generations each memo keys on unchanged, replays all three without
    // their probes. Every term is re-read live at the point the real probe
    // would read it. Mode 3 is a shadow: the certificate is computed and
    // compared against the real probes, which still run.
    struct DrawGlueMemo {
        u64 gfx_stamp{};
        const GraphicsPipeline* pipeline{}; // compared, never dereferenced
        bool armed{};
    };
    DrawGlueMemo glue_{};
    u32 glue_mode_{};
    bool glue_br_ok_{};
    u64 glue_probes_{};
    u64 glue_hits_{};
    u64 glue_entry_miss_{};
    u64 glue_bind_miss_{};
    u64 glue_dyn_miss_{};
    u64 glue_arms_{};
    u64 glue_div_{};
    Scheduler::RenderScopeStats perf_rp_{};
    std::array<Scheduler::WaitStat, static_cast<size_t>(Scheduler::WaitSite::Count)> perf_ws_{};
    VideoCore::CpFrameProfile cp_prof_cur_{};
    VideoCore::CpFrameProfile cp_prof_ready_{};
    VideoCore::UpimgFrameProfile upimg_prof_ready_{};
    Vulkan::Scheduler::GpuProfSummary gpu_prof_ready_{};
    u64 cp_prof_start_tsc_{};
    u64 cp_prof_sleep_base_{0};
    bool cp_prof_active_{false};
    bool prof_armed_{false};
    bool perf_log_{false};
    bool vram_log_{false};
    SHAD_NO_INLINE bool IsMappedWorker(VAddr addr, u64 size);
    struct MappedCacheEntry {
        VAddr base;
        VAddr limit;
    };
    static constexpr size_t kMappedCacheSize = 8;
    std::array<MappedCacheEntry, kMappedCacheSize> mapped_gpu_cache_{};
    u64 mapped_gpu_gen_{~u64{0}};
    u32 mapped_gpu_last_{0};
    static constexpr size_t kFlatbufMemoSlots = 16;
    static constexpr u32 kFlatbufMemoMaxBytes = 512;
    struct FlatbufMemoEntry {
        u64 hash{};
        u64 tick{};
        u64 wrap_epoch{};
        u64 offset{};
        u32 size{};
        u32 align{};
        std::array<u8, kFlatbufMemoMaxBytes> data{};
    };
    std::array<FlatbufMemoEntry, kFlatbufMemoSlots> flatbuf_memo_{};
    bool needs_barrier{};

    // --- Module 2 (CP-Front -> CP-Cache) state ---
    enum class FrontFilterKind : u8 {
        Proceed = 0,
        Skip,
        EliminateFastClear,
        FmaskDecompress,
        Resolve,
        DepthStencilCopy,
    };
    struct CpStageResourceView {
        const CpPreBufferSlot* buf_slots{};
        const CpPreImageSlot* img_slots{};
        const CpPreSamplerSlot* smp_slots{};
        u32 num_buf_slots{};
        u32 num_img_slots{};
        u32 num_smp_slots{};
        u32 stage_buf_base{0};
        u32 stage_img_base{0};
        u32 stage_smp_base{0};
        const CpVtxGuest* vtx_guest{};
        u32 num_vtx_guest{0};
        const CpVtxRange* vtx_ranges{};
        u32 num_vtx_ranges{0};
        const vk::VertexInputBindingDescription2EXT* vtx_bindings{};
        u32 num_vtx_bindings{0};
        const vk::VertexInputAttributeDescription2EXT* vtx_attribs{};
        u32 num_vtx_attribs{0};
        bool has_vtx_input{false};
        const CpDrawPayload* draw_payload{};
        const CpDrawIndirectPayload* draw_indir_payload{};
        const AmdGpu::ComputeProgram* cs_program{};
        const VideoCore::Buffer* front_stream_buf{};
    };

    AmdGpu::Regs& CacheRegs() noexcept {
        return cp_async_ ? cache_regs_ : liverpool->regs;
    }
    const AmdGpu::Regs& CacheRegs() const noexcept {
        return cp_async_ ? cache_regs_ : liverpool->regs;
    }
    u64 CacheGfxStamp() const noexcept {
        return cp_async_ ? cache_gfx_stamp_ : liverpool->GetGfxStateStamp();
    }
    u64 CacheRtStamp() const noexcept {
        return cp_async_ ? cache_rt_stamp_ : liverpool->GetRtStateStamp();
    }
    u64 CacheDynStamp() const noexcept {
        return cp_async_ ? cache_dyn_stamp_ : liverpool->GetDynStateStamp();
    }
    const AmdGpu::CbDbExtent* CacheCbExtent() const noexcept {
        return cp_async_ ? cache_cb_extent_.data() : liverpool->last_cb_extent.data();
    }
    const AmdGpu::CbDbExtent& CacheDbExtent() const noexcept {
        return cp_async_ ? cache_db_extent_ : liverpool->last_db_extent;
    }
    const AmdGpu::ComputeProgram& ActiveCsRegs() const noexcept {
        return (active_stage_view_ && active_stage_view_->cs_program)
                   ? *active_stage_view_->cs_program
                   : liverpool->GetCsRegs();
    }

    static void BeforeStageWaitThunk(void* ctx);
    static void SealFrontChunkThunk(void* ctx, u64 chunk_seq);
    static void WakeCacheFromFrontThunk(void* ctx);
    void DropCopyHoldForStageWait();

    FrontFilterKind ClassifyFilterDraw(bool& out_depth_copy, bool& out_stencil_copy) const noexcept;
    void SyncFrontRtRegs();
    void SyncFrontDynRegs();
    void FrontExtractResources(const Pipeline* pipeline);
    void FrontExtractVertexAndIndex(const GraphicsPipeline* pipeline, bool is_indexed,
                                    bool is_indirect, u32 index_offset, u32 auto_vertex_limit,
                                    bool& out_has_vtx_input, u64& out_idx_base,
                                    u64& out_idx_clamped_addr, u32& out_idx_clamped_size,
                                    u64& out_idx_front_off, bool& out_idx_ok, u32& out_max_idx,
                                    u32& out_num_idx_reg, u32& out_idx_type_raw);
    AmdGpu::Buffer GetStageBufferSharp(const Shader::Info& stage, u32 buf_idx) const;
    const u8* GetStageBufferCpuPtr(u32 buf_idx);
    u32 ReadStageRoBufferDwords(const Shader::Info& stage, u32 stage_buf_base, u32 ro_target_idx,
                                std::span<u32> dst_words, VAddr* out_addr = nullptr,
                                u32* out_size = nullptr);
    void ObserveFsr3GraphicsStage(const Shader::Info& stage, u32 stage_buf_base);
    bool TryExecuteFsr3Compute(const ComputePipeline& pipeline, u32 dim_x, u32 dim_y, u32 dim_z);
    void FrontDraw(bool is_indexed, u32 index_offset);
    void FrontDrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 stride,
                           u32 max_count, VAddr count_address, u16 vertex_sgpr_offset,
                           u16 instance_sgpr_offset);
    void FrontDispatchDirect();
    void FrontDispatchIndirect(VAddr address, u32 offset, u32 size);

    void ExecCacheDraw(const CpDrawPayload& p, const u8* trailing);
    void ExecCacheDrawIndirect(const CpDrawIndirectPayload& p, const u8* trailing);
    void ExecCacheDispatch(const CpDispatchPayload& p, const u8* trailing);
    void ExecCacheDispatchIndirect(const CpDispatchIndirectPayload& p, const u8* trailing);
    void FinishOnCacheThread();
    void FrontMarkComputeFenceSync(const Shader::Info& cs) noexcept;
    void FlushAfterComputeDispatch(bool check_interval);

    bool cp_async_{false};
    bool cp_async_sync_fence_{true};
    bool front_pending_dma_copy_{false};
    bool front_pending_fence_sync_{false};
    bool front_fence_from_c52f_seq_{false};
    bool front_fence_from_rbw_{false};
    std::unique_ptr<VideoCore::FrontStreamBuffer> front_stream_buffer_;

    // CP-Cache exclusive register & stamp mirror
    AmdGpu::Regs cache_regs_{};
    std::array<AmdGpu::CbDbExtent, AmdGpu::NUM_COLOR_BUFFERS> cache_cb_extent_{};
    AmdGpu::CbDbExtent cache_db_extent_{};
    u64 cache_gfx_stamp_{0};
    u64 cache_rt_stamp_{0};
    u64 cache_dyn_stamp_{0};
    CpStageResourceView* active_stage_view_{nullptr};

    // CP-Cache exclusive fast V# buffer resolve cache (mirrors BufferCache clean_arena_memo_).
    static constexpr size_t kBindBufSets = 256;
    static constexpr size_t kBindBufWays = 4;
    struct BindBufCacheEntry {
        VAddr addr{0};
        const VideoCore::Buffer* buffer{nullptr};
        vk::Buffer vk_handle{};
        u64 offset{0};
        u64 offset_aligned{0};
        u64 info_range{0};
        u64 clean_epoch{0};
        u32 size{0};
        u32 adjust{0};
        u32 texel_epoch{0};
        u8 is_formatted{0};
        bool valid{false};
    };
    std::array<BindBufCacheEntry, kBindBufSets * kBindBufWays> bind_buf_cache_{};
    std::array<u8, kBindBufSets> bind_buf_rr_{};

    static constexpr size_t BindBufSetIndex(VAddr addr, u32 size) noexcept {
        return ((addr >> 4) ^ (addr >> 16) ^ (addr >> 28) ^ size ^ (size >> 12)) &
               (kBindBufSets - 1);
    }
    const BindBufCacheEntry* ProbeBindBufCache(VAddr addr, u32 size, u8 is_formatted,
                                               u64 clean_epoch, u32 texel_epoch) noexcept;
    void StoreBindBufCache(VAddr addr, u32 size, u8 is_formatted,
                           const VideoCore::Buffer* buffer, u64 offset, u64 offset_aligned,
                           u64 info_range, u32 adjust, u64 clean_epoch, u32 texel_epoch) noexcept;
    void TryStoreBindBufCacheClean(VAddr addr, u64 raw_size, u64 stream_threshold, u8 is_formatted,
                                   const VideoCore::Buffer* buffer, u64 offset, u64 offset_aligned,
                                   u64 info_range, u32 adjust, u64 pre_c_ep, u32 pre_t_ep,
                                   u64* out_c_ep = nullptr, u32* out_t_ep = nullptr,
                                   bool allow_small_gpu_mod = false) noexcept;
    std::pair<const VideoCore::Buffer*, u64> ObtainPreClampedReadOnlyCached(
        VAddr addr, u64 raw_size, u64 stream_threshold, u64 alignment,
        std::optional<Core::MemoryManager::GuestCopyScope>& copy_scope, u64& out_size);

    // CP-Front exclusive chunk-local clean PreCopy deduplication for vertex & index ranges.
    static constexpr size_t kFrontPreCopySets = 2048;
    static constexpr size_t kFrontPreCopyWays = 4;
    struct FrontPreCopyEntry {
        VAddr addr{0};
        u64 clean_epoch{0};
        u64 front_offset{0};
        u64 chunk_seq{~u64{0}};
        u32 size{0};
    };
    std::array<FrontPreCopyEntry, kFrontPreCopySets * kFrontPreCopyWays> front_precopy_memo_{};
    std::array<u8, kFrontPreCopySets> front_precopy_rr_{};

    // CP-Front exclusive state sync cursors & scratch buffers
    u64 front_gfx_stamp_{~u64{0}};
    u64 front_rt_stamp_{~u64{0}};
    u64 front_dyn_stamp_{~u64{0}};
    u32 front_cb_ctl_{0};
    u32 front_db_ctl_{0};
    u32 front_db_ovr_{0};
    u32 front_cb_mask_{0};
    u64 front_ta_bc_raw_{0};
    u32 front_step0_{0};
    u32 front_step1_{0};
    std::array<AmdGpu::CbDbExtent, AmdGpu::NUM_COLOR_BUFFERS> front_cb_extent_{};
    AmdGpu::CbDbExtent front_db_extent_{};
    u64 front_memo_chunk_seq_{~u64{0}};

    VertexInputs<vk::VertexInputBindingDescription2EXT> front_last_vtx_bindings_;
    VertexInputs<vk::VertexInputAttributeDescription2EXT> front_last_vtx_attribs_;
    bool front_vtx_input_valid_{false};

    std::vector<CpPreBufferSlot> front_buf_slots_;
    std::vector<CpPreImageSlot> front_img_slots_;
    std::vector<CpPreSamplerSlot> front_smp_slots_;
    std::vector<CpVtxGuest> front_vtx_guest_;
    std::vector<CpVtxRange> front_vtx_ranges_;
    std::vector<CpHleCopyCtrl> front_hle_ctrls_;
    struct PendingC52fWrite {
        VAddr start{0};
        VAddr end{0};
        u64 seq{0};
    };
    std::vector<PendingC52fWrite> front_c52f_pending_;
    u64 front_c52f_seq_{0};
    std::atomic<u64> cache_c52f_done_seq_{0};

    bool FrontHasPendingC52fWrite(VAddr addr, u64 size);
    u64 FrontRecordPendingC52fWrite(VAddr addr, u64 size);
    VertexInputs<AmdGpu::Buffer> front_guest_vtx_tmp_;
    VertexInputs<vk::VertexInputBindingDescription2EXT> cache_vtx_bindings_;
    VertexInputs<vk::VertexInputAttributeDescription2EXT> cache_vtx_attribs_;
    bool cache_vtx_input_dirty_{true};

    // Telemetry: CP-Front frame snapshot & CP-Cache counters
    struct FrontProfStats {
        u64 wall_ticks{};
        u64 sleep_ticks{};
        u64 draws{};
        u64 dispatches{};
        u64 pipe_ticks{};
        u64 res_ticks{};
        u64 vtx_ticks{};
        u64 precopy_cnt{};
        u64 precopy_bytes{};
        u64 pre_flat_cnt{};
        u64 pre_flat_bytes{};
        u64 pre_flat_hit{};
        u64 pre_clip_cnt{};
        u64 pre_clip_bytes{};
        u64 pre_vsh_cnt{};
        u64 pre_vsh_bytes{};
        u64 pre_vtx_cnt{};
        u64 pre_vtx_bytes{};
        u64 pre_idx_cnt{};
        u64 pre_idx_bytes{};
        u64 pkt_ticks{};
        u64 regs_ticks{};
        u64 syn_ticks{};
        u64 fence_ticks{};
        u64 dma_ticks{};
        u64 flush_ticks{};
        u64 indir_ticks{};
        bool valid{false};
    };
    FrontProfStats front_prof_cur_{};
    FrontProfStats front_prof_ready_{};
    u64 front_prof_start_tsc_{0};
    u64 front_prof_sleep_base_{0};
    bool front_prof_active_{false};
    u64 front_prof_next_start_tsc_{0};

    u64 cache_precopy_hits_{0};
    u64 cache_precopy_veto_{0};
    u64 cache_precopy_hits_ready_{0};
    u64 cache_precopy_veto_ready_{0};

    // CP_SYNC_WHY & 1-frame PreCopy/V# reuse probes (only active under perf_log_)
    std::array<std::atomic<u64>, static_cast<size_t>(SyncWaitSite::Count)> sync_wait_cnt_{};
    std::array<std::atomic<u64>, static_cast<size_t>(SyncWaitSite::Count)> sync_wait_ticks_{};
    std::array<std::atomic<u64>, 4> fence_flag_hits_{}; // 0=c52f, 1=rbw, 2=dma, 3=dlimg
    std::atomic<u64> perf_seal_chunk_cnt_{0};

    // Lock-free hint table so CP-Front skips futile PreCopies for recently GPU-modified V#s.
    static constexpr size_t kVetoHintSlots = 1024;
    std::array<std::atomic<u64>, kVetoHintSlots> veto_hint_tags_{};
    u32 veto_hint_clear_div_{0};
    static constexpr size_t VetoHintIndex(VAddr addr, u32 size) noexcept {
        return ((addr >> 4) ^ (addr >> 16) ^ size) & (kVetoHintSlots - 1);
    }
    static constexpr u64 VetoHintTag(VAddr addr, u32 size) noexcept {
        const u64 t = ((addr >> 4) ^ (u64{size} << 44));
        return t == 0 ? 1 : t;
    }
    void NoteVetoHint(VAddr addr, u32 size) noexcept {
        veto_hint_tags_[VetoHintIndex(addr, size)].store(VetoHintTag(addr, size),
                                                         std::memory_order_relaxed);
    }
    [[nodiscard]] bool HasVetoHint(VAddr addr, u32 size) const noexcept {
        return veto_hint_tags_[VetoHintIndex(addr, size)].load(std::memory_order_relaxed) ==
               VetoHintTag(addr, size);
    }
    void MaybeClearVetoHints() noexcept {
        if ((++veto_hint_clear_div_ & 63u) == 0u) {
            for (auto& slot : veto_hint_tags_) {
                slot.store(0, std::memory_order_relaxed);
            }
        }
    }

    struct PreProbeEntry {
        VAddr addr{0};
        u32 size{0};
        u32 gen{0};
    };
    std::vector<PreProbeEntry> prof_pre_probe_;
    u32 prof_pre_gen_{0};

    struct StageVshKey {
        VAddr addr{0};
        u64 size{0};
        u8 flags{0};
        u8 kind{0};
    };
    struct StageVshLast {
        u64 pgm_hash{0};
        std::vector<StageVshKey> keys;
    };
    std::array<StageVshLast, 6> prof_stage_vsh_{};

    void ResetCpCacheProbes() noexcept;
    bool ProbePreCopySeen(VAddr addr, u32 size) noexcept;

    // Item 2 perf_log_ diagnostics (CacheThread-confined; drained while parked in OnSubmit)
    struct PerfImgClearDiag {
        u64 d8ef_hit{0};
        u64 d8ef_miss{0};
        u64 hit_9e9b{0};
        u64 hit_9e9b_buf{0};
        u64 miss_9e9b{0};
        u64 hit_other{0};
        std::array<u64, 9> rej_9e9b{};
    };
    PerfImgClearDiag perf_img_clr_{};
    u64 perf_c52f_big_calls_{0};
    u64 perf_c52f_big_skip_{0};
    u64 perf_c52f_big_hash_chk_{0};
    u64 perf_c52f_big_hash_miss_{0};

    struct WrFlushSlot {
        VAddr addr{0};
        u64 size{0};
        u64 count{0};
        u64 draws_sum{0};
        u64 disp_sum{0};
        u64 rp_sum{0};
        u64 age_ticks_sum{0};
        std::array<u64, static_cast<size_t>(Scheduler::FlushReason::Count)> prev_reasons{};
    };
    std::array<WrFlushSlot, 4> perf_wr_flush_{};

    std::unique_ptr<Fsr3::Fsr3Pass> fsr3_pass_;
    Fsr3::PassConfig fsr3_config_{};
    u64 fg_hudless_taa_seq_{0};
    u64 fg_hudless_tonemap_hash_{0};
    VAddr fg_hudless_pending_addr_{0};
    VideoCore::ImageId fg_hudless_pending_id_{};
    u64 fg_hudless_pending_uid_{0};
    bool fg_hudless_tonemap_seen_{false};
    bool fg_hudless_captured_{false};

    std::atomic<u64> occl_frontend_seq_{0};
    std::atomic<u64> occl_flushed_seq_{0};
    std::atomic<u64> last_deferred_eop_tick_{0};
    std::atomic<u64> deferred_eop_queued_{0};
    std::atomic<u64> deferred_eop_done_{0};
    std::mutex deferred_eop_mutex_;
    std::condition_variable deferred_eop_cv_;

    // Kept last so worker is stopped & joined before caches/front_stream_buffer_ destroy.
    std::unique_ptr<CpStageStream> cp_stage_stream_;
};

} // namespace Vulkan
