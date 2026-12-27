// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <limits>

#include <boost/container/throw_exception.hpp>

#include "common/rdtsc.h"
#include "common/thread.h"

#include "common/debug.h"
#include "common/number_utils.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/libraries/kernel/equeue.h"
#include "core/memory.h"
#include "core/platform.h"
#include "shader_recompiler/resource.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/buffer_cache/region_manager.h"
#include "video_core/buffer_cache/stream_copy_lane.h"
#include "video_core/buffer_cache/subpage_read.h"
#include "video_core/perf_stats.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_cmd_stream.h"
#include "video_core/renderer_vulkan/vk_fsr3_pass.h"
#include "video_core/renderer_vulkan/vk_upscaler_plugin.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_hle.h"
#include "video_core/veh_tracker.h"
#include "video_core/skipcache/skipcache.h"
#include "video_core/texture_cache/image_view.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Vulkan {

namespace Skipcache = VideoCore::Skipcache;

static constexpr u64 kLinearCopyShaderHash = 0xc52f5136ULL;

// Every log site expands to a logger map lookup, a shared pointer round trip,
// a thread name query and a format pack; the bind path's cold sites stay out
// of its lines behind these.
static SHAD_NO_INLINE void WarnUnalignedBufferBinding(u32 index, u64 pgm_hash) {
    LOG_WARNING(Render_Vulkan, "Buffer binding {} in shader {:#x} isn't dword aligned", index,
                pgm_hash);
}

static SHAD_NO_INLINE void WarnInvalidTsharp(const AmdGpu::Image& tsharp,
                                             AmdGpu::DataFormat data_fmt,
                                             AmdGpu::NumberFormat num_fmt) {
    // Takes the whole sharp: pitch and width are bitfields and cannot bind to
    // a reference of their own.
    LOG_WARNING(Render_Vulkan,
                "Rejecting invalid T# address={:#x}, pitch={}, width={}, "
                "data_format={}, num_format={}",
                tsharp.Address(), tsharp.pitch, tsharp.width, static_cast<u32>(data_fmt),
                static_cast<u32>(num_fmt));
}

static SHAD_NO_INLINE void WarnMetadataTextureRead() {
    LOG_WARNING(Render_Vulkan, "Unexpected metadata read by a shader (texture)");
}

// The assertion macro's body; it returns, as the macro does.
SHAD_NO_INLINE void BindAssertFailed() {
    LOG_CRITICAL(Debug, "Assertion Failed!");
    assert_fail_impl();
}

static Shader::PushData MakeUserData(const AmdGpu::Regs& regs) {
    // TODO(roamic): Add support for multiple viewports and geometry shaders when ViewportIndex
    // is encountered and implemented in the recompiler.
    Shader::PushData push_data{};
    push_data.xoffset = regs.viewport_control.xoffset_enable ? regs.viewports[0].xoffset : 0.f;
    push_data.xscale = regs.viewport_control.xscale_enable ? regs.viewports[0].xscale : 1.f;
    push_data.yoffset = regs.viewport_control.yoffset_enable ? regs.viewports[0].yoffset : 0.f;
    push_data.yscale = regs.viewport_control.yscale_enable ? regs.viewports[0].yscale : 1.f;
    return push_data;
}

// The memo's miss arm: the same four selects MakeUserData makes, written in
// place so the rest of push_data keeps the prefix-clear invariant.
void Rasterizer::RefreshViewportPush() {
    const auto& regs = CacheRegs();
    push_data.xoffset = regs.viewport_control.xoffset_enable ? regs.viewports[0].xoffset : 0.f;
    push_data.xscale = regs.viewport_control.xscale_enable ? regs.viewports[0].xscale : 1.f;
    push_data.yoffset = regs.viewport_control.yoffset_enable ? regs.viewports[0].yoffset : 0.f;
    push_data.yscale = regs.viewport_control.yscale_enable ? regs.viewports[0].yscale : 1.f;
}

Rasterizer::Rasterizer(const Instance& instance_, Scheduler& scheduler_, Runtime& runtime_,
                       AmdGpu::Liverpool* liverpool_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, page_manager{this},
      buffer_cache{instance, scheduler, runtime, liverpool_, texture_cache, page_manager},
      texture_cache{instance, scheduler, runtime, liverpool_, buffer_cache, page_manager},
      liverpool{liverpool_}, memory{Core::Memory::Instance()},
      pipeline_cache{instance, scheduler, liverpool, buffer_cache.GetSparsePageShift()},
      host_markers_enabled{EmulatorSettings.IsVkHostMarkersEnabled()},
      guest_markers_enabled{EmulatorSettings.IsVkGuestMarkersEnabled()} {
    if (!EmulatorSettings.IsNullGPU()) {
        liverpool->BindRasterizer(this);
    }
    memory->SetRasterizer(this);
    auto& skipcache = Skipcache::Framework::Instance();
    const u32 sc_mode = EmulatorSettings.GetAdaptiveSkipCachesMode();
    const bool sc_enabled = sc_mode != AdaptiveSkipCachesMode::SkipCachesDisabled;
    skipcache.Init(static_cast<Skipcache::Mode>(sc_mode));
    skipcache.RegisterInvalidate(&Rasterizer::BrInvalidateThunk, this);
    br_readback_gate_ = EmulatorSettings.IsReadbackLinearImagesEnabled();
    batch_copy_lock_ = EmulatorSettings.IsGuestCopyLockBatch();
    clamp_auto_vtx_ = EmulatorSettings.IsClampAutoVtx();
    vertex_layout_memo_ = EmulatorSettings.IsVertexLayoutMemo();
    bind_prefetch_ = EmulatorSettings.IsBindLinePrefetch();
    bind_write_plan_ = std::min<u32>(EmulatorSettings.GetBindWritePlan(), 2u);
    bind_noop_ = texture_cache.BindNoopMemo();
    memo_first_ = texture_cache.MemoFirst();
    findimg_hint_ = EmulatorSettings.IsFindimgSlotHint();
    desc_delta_flat_ = EmulatorSettings.IsDescDeltaFlat();
    bind_lean_ = EmulatorSettings.IsBindImageLean() && bind_noop_;
    if (EmulatorSettings.IsBindImageLean() && !bind_noop_) {
        LOG_WARNING(
            Render_Vulkan,
            "bind_image_lean needs bind_noop_memo; image bindings run the full constructor");
    }
    if (EmulatorSettings.IsGuestCopyHoldSegment()) {
        segment_copy_hold_ = true;
        pipeline_cache.SetPreCompileHook(&Rasterizer::PreCompileThunk, this);
    }
    if (const u32 interval = EmulatorSettings.GetFlushDrawInterval(); interval != 0) {
        flush_draw_interval_ = std::max<u32>(interval, 64);
    }
    if (const u32 drain = EmulatorSettings.GetRingDrainFlushDraws(); drain != 0) {
        // The poll runs every 32nd draw, so the count is rounded up to the
        // multiple of 32 that actually fires; the boot line reports that value.
        const u32 clamped = (std::max<u32>(drain, 32) + 31u) & ~31u;
        if (flush_draw_interval_ != 0 && clamped < flush_draw_interval_) {
            ring_drain_flush_draws_ = clamped;
        } else {
            LOG_WARNING(Render_Vulkan,
                        "ring_drain_flush_draws {} needs 0 < it < flush_draw_interval {}: disabled",
                        clamped, flush_draw_interval_);
        }
    }
    tracker_lock_spin_ = EmulatorSettings.GetTrackerLockSpinRounds() != 0;
    // Latched from the boot skip-cache mode: a stamp left pinned by a later
    // enable would compare every draw register-identical.
    dyn_memo_enabled_ = EmulatorSettings.IsDynStateMemo() && sc_enabled;
    dyn_class_stamp_ = dyn_memo_enabled_ && EmulatorSettings.IsDynStateStamp();
    // A dormant funnel freezes both stamp lanes, so the memo would go permanently stale.
    push_vp_memo_ = EmulatorSettings.IsPushVpMemo() && liverpool->IsGfxStampActive();
    glue_mode_ = std::min<u32>(EmulatorSettings.GetDrawGlueMemo(), 3u);
    if (glue_mode_ == 2) {
        LOG_INFO(Render_Vulkan, "draw_glue_memo 2 runs as 1: the scope serial leg has not landed");
        glue_mode_ = 1;
    }
    if (glue_mode_ != 0) {
        using VideoCore::Skipcache::CacheId;
        using VideoCore::Skipcache::State;
        const bool forced = sc_mode == AdaptiveSkipCachesMode::SkipCachesForced;
        const bool caches_on = skipcache.GetState(CacheId::PrepareRt) == State::Enabled &&
                               skipcache.GetState(CacheId::BeginRendering) == State::Enabled &&
                               skipcache.GetState(CacheId::DynState) == State::Enabled;
        if (!forced || !dyn_memo_enabled_ || !liverpool->IsGfxStampActive() || !caches_on) {
            LOG_WARNING(Render_Vulkan,
                        "draw_glue_memo needs adaptive_skipcaches_mode 2, dyn_state_memo, "
                        "and an active register stamp; off");
            glue_mode_ = 0;
        }
    }
    if (EmulatorSettings.IsPushVpMemo() && !push_vp_memo_) {
        LOG_WARNING(Render_Vulkan, "push_vp_memo needs adaptive_skipcaches_mode != 0; it is off");
    }
    // Same boot-mode pinning for the rt lane.
    rt_state_stamp_ = EmulatorSettings.IsRtStateStamp() && sc_enabled;
    // The re-certification reads the image word the no-op tier reads, so it
    // follows image_fast_state.
    br_mem_fast_state_ =
        EmulatorSettings.IsBrMemFastState() && EmulatorSettings.IsImageFastState() && sc_enabled;
    if (EmulatorSettings.IsBrMemFastState() && !EmulatorSettings.IsImageFastState()) {
        LOG_WARNING(Render_Vulkan, "br_mem_fast_state needs image_fast_state; it is off");
    }
    // EstimateRDTSCFrequency sleeps ~101ms to measure: boot path only, never
    // the per-300-frame telemetry block.
    tsc_hz_ = Common::EstimateRDTSCFrequency();
    // The lane moves the small read-only stream copies of BufferCache::ObtainBuffer. Mode, not a
    // worker count: 0 off, 1 the unsafe fast path (titles that never unmap mid-play), >=2
    // hardened; two workers unless stream_copy_lane_threads says otherwise.
    const u32 lane_mode = EmulatorSettings.GetStreamCopyWorkers();
    if (lane_mode != 0) {
        const u32 lane_threads = EmulatorSettings.GetStreamCopyLaneThreads();
        const u32 workers = lane_threads == 0 ? 2u : std::min(lane_threads, 4u);
        const u64 idle_ticks = EmulatorSettings.GetStreamCopyIdleUs() * tsc_hz_ / 1000000u;
        const u32 min_bytes = EmulatorSettings.GetStreamCopyMinBytes();
        const u32 spin_rounds = EmulatorSettings.GetStreamCopySpinRounds();
        VideoCore::StreamCopyLane::Instance().Init(
            workers, lane_mode >= 2,
            static_cast<u32>(std::min<u64>(idle_ticks, std::numeric_limits<u32>::max())),
            min_bytes, spin_rounds);
        Core::MemoryManager::RegisterUnmapDrain(
            [] { VideoCore::StreamCopyLane::Instance().DrainRemote(); });
    }

    perf_log_ = EmulatorSettings.IsPerfLog();
    vram_log_ = EmulatorSettings.IsVramLogEnabled() || EmulatorSettings.GetSimulatedVramMb() > 0;
    prof_armed_ = perf_log_;
    if (perf_log_) {
        scheduler.EnableTimestamps();
    }
    scheduler.SetSubmitCallback([this](Vulkan::SubmitInfo& info) {
        runtime.FlushOnSubmit();
        buffer_cache.SubmitPendingArenaBinds(info);
        if (front_stream_buffer_) {
            front_stream_buffer_->RetireSealedChunksOnFlush(scheduler.CurrentTick() - 1);
        }
    });

    cp_async_ = EmulatorSettings.IsCpAsyncEnabled();
    cp_async_sync_fence_ = EmulatorSettings.IsCpAsyncSyncFence();
    scheduler.SetDeferredEopHook(
        [](void* ctx, u64 seq, u64 write_addr, u64 write_data, u32 write_bytes, bool signal_irq) {
            auto* self = static_cast<Rasterizer*>(ctx);
            if (write_bytes != 0) {
                auto* mem = Core::Memory::Instance();
                if (!mem->TryWriteBacking(reinterpret_cast<void*>(write_addr), &write_data,
                                          write_bytes)) {
                    LOG_ERROR(Render_Vulkan, "DeferFenceAfterOcclusion: TryWriteBacking failed at {}",
                              reinterpret_cast<void*>(write_addr));
                }
            }
            if (signal_irq) {
                Platform::IrqC::Instance()->Signal(Platform::InterruptId::GfxEop);
            }
            {
                std::scoped_lock lk{self->deferred_eop_mutex_};
                self->deferred_eop_done_.store(seq, std::memory_order_release);
            }
            self->deferred_eop_cv_.notify_all();
        },
        this);
    if (cp_async_) {
        pipeline_cache.SetPreCompileHook(&Rasterizer::PreCompileThunk, this);
        front_stream_buffer_ = std::make_unique<VideoCore::FrontStreamBuffer>(instance, scheduler);
        runtime.SetFrontStreamBuffer(front_stream_buffer_.get());
        cp_stage_stream_ = std::make_unique<CpStageStream>(
            *this, EmulatorSettings.GetCpAsyncSpinUs(), &Rasterizer::BeforeStageWaitThunk, this);
        buffer_cache.SetCacheCommandSink({
            .ctx = this,
            .on_thread = [](void*) { return Core::MemoryManager::OnCacheThreadFast(); },
            .send_sync =
                [](void* ctx, Common::UniqueFunction<void> fn) {
                    auto* self = static_cast<Rasterizer*>(ctx);
                    if (Core::MemoryManager::OnCacheThreadFast()) {
                        fn();
                        return;
                    }
                    if (Core::MemoryManager::OnGpuThreadFast()) {
                        self->DropCopyHoldForStageWait();
                    }
                    self->cp_stage_stream_->EnqueueCacheCommand<true>(std::move(fn));
                },
            .send_async =
                [](void* ctx, Common::UniqueFunction<void> fn) {
                    static_cast<Rasterizer*>(ctx)->cp_stage_stream_->EnqueueCacheCommand<false>(
                        std::move(fn));
                },
        });
        pipeline_cache.SetPreReplaceHook(
            [](void* ctx) {
                auto* self = static_cast<Rasterizer*>(ctx);
                if (self->liverpool && !self->liverpool->OnGpuThread()) {
                    self->liverpool->SendCommand<true>([self] { self->Finish(); });
                } else {
                    self->Finish();
                }
            },
            this);
    }
    const bool plugin_active = UpscalerPlugin::Instance().IsActive();
    if (plugin_active || EmulatorSettings.IsFsr3Enabled()) {
        std::string reason;
        const bool fsr3_supported = EmulatorSettings.IsFsr3Enabled()
                                        ? Fsr3::CheckDeviceSupport(instance, &reason)
                                        : false;
        if (!plugin_active && !fsr3_supported) {
            LOG_WARNING(Render_Vulkan, "FSR 3.1.4 disabled (falling back to native TAA): {}",
                        reason);
        } else {
            fsr3_config_.enabled = fsr3_supported;
            fsr3_config_.sharpness = EmulatorSettings.GetFsr3Sharpness();
            const int fp16_mode = EmulatorSettings.GetFsr3Fp16Mode();
            fsr3_config_.allow_fp16 = (fp16_mode < 0) ? !instance.IsIntelGpu() : (fp16_mode > 0);
            const int reactive_mode = std::clamp(EmulatorSettings.GetFsr3ReactiveMode(), 0, 2);
            fsr3_config_.reactive_mode = static_cast<Fsr3::ReactiveMode>(reactive_mode);
            fsr3_config_.debug_view = EmulatorSettings.IsFsr3DebugViewEnabled();
            fsr3_pass_ =
                std::make_unique<Fsr3::Fsr3Pass>(instance, scheduler, runtime, texture_cache);
            if (plugin_active) {
                LOG_INFO(Render_Vulkan,
                         "External upscaler plugin '{}' active (sharpness={:.2f}, "
                         "reactive={}, debug_view={})",
                         UpscalerPlugin::Instance().Name(), fsr3_config_.sharpness,
                         UpscalerPlugin::Instance().WantsReactiveMask() ? reactive_mode : -1,
                         fsr3_config_.debug_view);
            } else {
                LOG_INFO(Render_Vulkan,
                         "FSR 3.1.4 enabled (sharpness={:.2f}, fp16={}, reactive={}, debug_view={}, "
                         "intel={})",
                         fsr3_config_.sharpness, fsr3_config_.allow_fp16, reactive_mode,
                         fsr3_config_.debug_view, instance.IsIntelGpu());
            }
        }
    }
}

Rasterizer::~Rasterizer() {
    cp_stage_stream_.reset();
    if (fsr3_pass_) {
        fsr3_pass_->Shutdown();
        fsr3_pass_.reset();
    }
    VideoCore::StreamCopyLane::Instance().Shutdown();
}

void Rasterizer::BindPipelineDedup(vk::PipelineBindPoint point, vk::Pipeline handle) {
    if (!Skipcache::Framework::Instance().Active()) {
        scheduler.BindPipeline(point, handle);
        return;
    }
    const u64 tick = scheduler.CurrentTick();
    const size_t idx = point == vk::PipelineBindPoint::eCompute ? 1 : 0;
    const u64 fgen = Skipcache::Framework::Instance().ForeignPipelineGen(idx);
    if (tick == last_bound_tick_ && last_bound_pipeline_[idx] == handle &&
        last_bound_pipeline_gen_[idx] == fgen) {
        return; // same handle already bound on this command buffer
    }
    if (tick != last_bound_tick_) {
        last_bound_pipeline_ = {};
        last_bound_tick_ = tick;
    }
    last_bound_pipeline_[idx] = handle;
    last_bound_pipeline_gen_[idx] = fgen;
    scheduler.BindPipeline(point, handle);
}

bool Rasterizer::FilterDraw() {
    // The true verdict is a pure function of the registers; the false paths
    // perform real work (fast clear elimination, resolves, depth copies) and
    // must always re-execute, so only true is memoized.
    if (Skipcache::Framework::Instance().Active()) {
        const u64 stamp = liverpool->GetGfxStateStamp();
        if (filter_true_stamp_ == stamp) {
            return true;
        }
        const bool result = FilterDrawSlow();
        filter_true_stamp_ = result ? stamp : 0;
        return result;
    }
    return FilterDrawSlow();
}

Rasterizer::FrontFilterKind Rasterizer::ClassifyFilterDraw(bool& out_depth_copy,
                                                             bool& out_stencil_copy) const noexcept {
    const auto& regs = liverpool->regs;
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::EliminateFastClear) {
        return FrontFilterKind::EliminateFastClear;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::FmaskDecompress) {
        return FrontFilterKind::FmaskDecompress;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Resolve) {
        return FrontFilterKind::Resolve;
    }
    if (regs.primitive_type == AmdGpu::PrimitiveType::None) {
        return FrontFilterKind::Skip;
    }
    const bool cb_disabled =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    out_depth_copy =
        regs.depth_render_override.force_z_dirty && regs.depth_render_override.force_z_valid &&
        regs.depth_buffer.DepthValid() && regs.depth_buffer.DepthWriteValid() &&
        regs.depth_buffer.DepthAddress() != regs.depth_buffer.DepthWriteAddress();
    out_stencil_copy =
        regs.depth_render_override.force_stencil_dirty &&
        regs.depth_render_override.force_stencil_valid && regs.depth_buffer.StencilValid() &&
        regs.depth_buffer.StencilWriteValid() &&
        regs.depth_buffer.StencilAddress() != regs.depth_buffer.StencilWriteAddress();
    if (cb_disabled && (out_depth_copy || out_stencil_copy)) {
        return FrontFilterKind::DepthStencilCopy;
    }
    return FrontFilterKind::Proceed;
}

bool Rasterizer::FilterDrawSlow() {
    const auto& regs = CacheRegs();
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::EliminateFastClear) {
        // Clears the render target if FCE is launched before any draws
        EliminateFastClear();
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::FmaskDecompress) {
        // TODO: check for a valid MRT1 to promote the draw to the resolve pass.
        LOG_TRACE(Render_Vulkan, "FMask decompression pass skipped");
        ScopedMarkerInsert("FmaskDecompress");
        EliminateFastClear();
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Resolve) {
        LOG_TRACE(Render_Vulkan, "Resolve pass");
        Resolve();
        return false;
    }
    if (regs.primitive_type == AmdGpu::PrimitiveType::None) {
        LOG_TRACE(Render_Vulkan, "Primitive type 'None' skipped");
        ScopedMarkerInsert("PrimitiveTypeNone");
        return false;
    }

    const bool cb_disabled =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    const auto depth_copy =
        regs.depth_render_override.force_z_dirty && regs.depth_render_override.force_z_valid &&
        regs.depth_buffer.DepthValid() && regs.depth_buffer.DepthWriteValid() &&
        regs.depth_buffer.DepthAddress() != regs.depth_buffer.DepthWriteAddress();
    const auto stencil_copy =
        regs.depth_render_override.force_stencil_dirty &&
        regs.depth_render_override.force_stencil_valid && regs.depth_buffer.StencilValid() &&
        regs.depth_buffer.StencilWriteValid() &&
        regs.depth_buffer.StencilAddress() != regs.depth_buffer.StencilWriteAddress();
    if (cb_disabled && (depth_copy || stencil_copy)) {
        // Games may disable color buffer and enable force depth/stencil dirty and valid to
        // do a copy from one depth-stencil surface to another, without a pixel shader.
        // We need to detect this case and perform the copy, otherwise it will have no effect.
        LOG_TRACE(Render_Vulkan, "Performing depth-stencil override copy");
        DepthStencilCopy(depth_copy, stencil_copy);
        return false;
    }

    return true;
}

// The depth_control and color_control bits the render-target bodies read:
// stencil_enable, depth_enable and depth_write_enable; degamma_enable and
// mode. The rt stamp lane leaves those registers out, so the memos compare
// these bits themselves against a populate-time snapshot.
constexpr u32 kRtDepthControlBits = 0x7;
constexpr u32 kRtColorControlBits = 0x78;
static_assert(sizeof(AmdGpu::DepthControl) == 4 && sizeof(AmdGpu::ColorControl) == 4);

u64 Rasterizer::RtLaneStamp() const noexcept {
    return rt_state_stamp_ ? CacheRtStamp() : CacheGfxStamp();
}

bool Rasterizer::RtMemoProbe(const GraphicsPipeline* pipeline, u64 reg_stamp, u64 tex_gen,
                             u64 pipe_gen) {
    using namespace VideoCore::Skipcache;
    auto& ctr = Skipcache::Framework::Instance().Counters(CacheId::PrepareRt);
    const auto& m = rt_memo_;
    if (!m.valid) {
        ++ctr.miss_cold;
        return false;
    }
    if (rt_state_stamp_ ? rt_memo_mrt_mask_ != pipeline->GetGraphicsKey().mrt_mask
                        : m.pipeline != pipeline) {
        ++ctr.miss_key;
        return false;
    }
    if (m.reg_stamp != reg_stamp) {
        ++ctr.miss_gen[LaneReg];
        return false;
    }
    if (rt_state_stamp_) {
        const auto& regs = CacheRegs();
        if (((std::bit_cast<u32>(regs.depth_control) ^ rt_memo_depth_bits_) &
             kRtDepthControlBits) != 0 ||
            ((std::bit_cast<u32>(regs.color_control) ^ rt_memo_color_bits_) &
             kRtColorControlBits) != 0) {
            ++ctr.veto[1];
            return false;
        }
    }
    if (m.tex_gen != tex_gen) {
        ++ctr.miss_gen[LaneTex];
        return false;
    }
    if (m.pipe_gen != pipe_gen) {
        ++ctr.miss_gen[LanePipe];
        return false;
    }
#ifndef NDEBUG
    // The equal texture generation above is the certificate: image_uid is written only by the
    // Image constructor, and registration, unregister and slot delete all bump the generation, so
    // an identity change cannot hide behind an equal generation. Debug builds keep the walk as an
    // audit of that certificate.
    const auto id_ok = [&](VideoCore::ImageId id, u64 uid) {
        const auto& image = texture_cache.GetImage(id);
        return image.image_uid == uid && True(image.flags & VideoCore::ImageFlagBits::Registered);
    };
    bool ok = true;
    for (u32 cb = 0; ok && cb < m.cb_count; ++cb) {
        if (m.cb_id[cb]) {
            ok = id_ok(m.cb_id[cb], m.cb_uid[cb]);
        }
    }
    if (ok && m.db_id) {
        ok = id_ok(m.db_id, m.db_uid);
    }
    if (!ok) {
        ++ctr.veto[0];
        DEBUG_ASSERT_MSG(false, "render target identity changed under an equal texture generation");
        return false;
    }
#endif
    return true;
}

void Rasterizer::RtMemoReplay() {
    // cb_descs/db_desc still hold the previous identical construction,
    // including any overlap view rebase FindImage applied to them. Only the
    // per-draw marking is re-established.
    const auto& m = rt_memo_;
    for (u32 cb = 0; cb < m.cb_count; ++cb) {
        cb_descs[cb].image_id = m.cb_id[cb];
        if (m.cb_id[cb]) {
            bound_images.emplace_back(m.cb_id[cb]);
            texture_cache.GetImage(m.cb_id[cb]).binding.is_target = 1u;
        }
    }
    db_desc.image_id = m.db_id;
    if (m.db_id) {
        bound_images.emplace_back(m.db_id);
        texture_cache.GetImage(m.db_id).binding.is_target = 1u;
    }
}

void Rasterizer::RtMemoVerifyPopulate(bool would_hit, const GraphicsPipeline* pipeline,
                                      u64 reg_stamp, u64 tex_gen, u64 pipe_gen) {
    using namespace VideoCore::Skipcache;
    auto& sc = Skipcache::Framework::Instance();
    constexpr auto kCache = CacheId::PrepareRt;
    const u32 cb_count = std::bit_width(pipeline->GetGraphicsKey().mrt_mask);
    if (would_hit) {
        if (sc.GetState(kCache) == State::Learning) {
            return; // observe-only
        }
        const auto& m = rt_memo_;
        bool same = m.cb_count == cb_count && m.db_id == db_desc.image_id &&
                    (!m.db_id || rt_memo_db_view_ == db_desc.desc.view_info);
        for (u32 cb = 0; same && cb < cb_count; ++cb) {
            same = m.cb_id[cb] == cb_descs[cb].image_id &&
                   (!m.cb_id[cb] || rt_memo_cb_view_[cb] == cb_descs[cb].desc.view_info);
        }
        if (same) {
            sc.RecordVerifyClean(kCache);
        } else {
            if (sc.Gens().tex_gen.load(std::memory_order_acquire) != tex_gen) {
                sc.RecordVerifyAborted(kCache);
            } else {
                sc.RecordDivergence(kCache, "render target resolution mismatch");
            }
            rt_memo_.valid = false;
        }
        return;
    }
    auto& m = rt_memo_;
    m.valid = false;
    m.cb_count = cb_count;
    for (u32 cb = 0; cb < cb_count; ++cb) {
        m.cb_id[cb] = cb_descs[cb].image_id;
#ifndef NDEBUG
        m.cb_uid[cb] = m.cb_id[cb] ? texture_cache.GetImage(m.cb_id[cb]).image_uid : 0;
#endif
    }
    m.db_id = db_desc.image_id;
#ifndef NDEBUG
    m.db_uid = m.db_id ? texture_cache.GetImage(m.db_id).image_uid : 0;
#endif
    m.pipeline = pipeline;
    m.reg_stamp = reg_stamp;
    m.pipe_gen = pipe_gen;
    m.tex_gen = tex_gen;
    {
        const auto& regs = CacheRegs();
        rt_memo_mrt_mask_ = pipeline->GetGraphicsKey().mrt_mask;
        rt_memo_depth_bits_ = std::bit_cast<u32>(regs.depth_control) & kRtDepthControlBits;
        rt_memo_color_bits_ = std::bit_cast<u32>(regs.color_control) & kRtColorControlBits;
        for (u32 cb = 0; cb < cb_count; ++cb) {
            rt_memo_cb_view_[cb] = cb_descs[cb].desc.view_info;
        }
        rt_memo_db_view_ = db_desc.desc.view_info;
    }
    if (sc.Gens().tex_gen.load(std::memory_order_acquire) == tex_gen) {
        m.valid = true;
        sc.NotifyPopulated(kCache);
    }
}

bool Rasterizer::PrepareRenderState(const GraphicsPipeline* pipeline) {
    using VideoCore::Skipcache::CacheId;
    auto& skipcache = Skipcache::Framework::Instance();
    const bool probing = skipcache.Active() && skipcache.ShouldProbe(CacheId::PrepareRt);
    u64 rt_stamp{}, rt_tex_gen{}, rt_pipe_gen{};
    bool rt_would_hit = false;
    if (probing) {
        auto& ctr = skipcache.Counters(CacheId::PrepareRt);
        ++ctr.eligible;
        const bool timed = skipcache.SampleTimer(CacheId::PrepareRt);
        const u64 t0 = timed ? skipcache.Now() : 0;
        rt_stamp = RtLaneStamp();
        rt_stamp_moves_ += rt_stamp != rt_stamp_last_;
        rt_stamp_last_ = rt_stamp;
        const u64 gfx_stamp = CacheGfxStamp();
        rt_gfx_moves_ += gfx_stamp != rt_gfx_last_;
        rt_gfx_last_ = gfx_stamp;
        rt_tex_gen = skipcache.Gens().tex_gen.load(std::memory_order_acquire);
        rt_pipe_gen = skipcache.Gens().pipe_gen.load(std::memory_order_acquire);
        rt_would_hit = RtMemoProbe(pipeline, rt_stamp, rt_tex_gen, rt_pipe_gen);
        if (timed) {
            ctr.guard_ns += skipcache.CorrectSample(skipcache.Now() - t0);
            ++ctr.guard_samples;
        }
        if (rt_would_hit) {
            ++ctr.hits;
            if (skipcache.MayConsume(CacheId::PrepareRt) &&
                !skipcache.ShouldVerify(CacheId::PrepareRt)) {
                RtMemoReplay();
                return glue_mode_ != 0;
            }
        }
    }
    const bool rt_timed_miss =
        probing && !rt_would_hit && skipcache.SampleTimer(CacheId::PrepareRt);
    const u64 rt_miss_t0 = rt_timed_miss ? skipcache.Now() : 0;

    // Prefetch render targets to handle overlaps with bound textures (e.g. mipgen)
    const auto& key = pipeline->GetGraphicsKey();
    const auto& regs = CacheRegs();
    if (regs.color_control.degamma_enable) {
        LOG_WARNING(Render_Vulkan, "Color buffers require gamma correction");
    }

    const bool skip_cb_binding =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    const auto* cb_extents = CacheCbExtent();
    for (s32 cb = 0; cb < std::bit_width(key.mrt_mask); ++cb) {
        auto& [image_id, desc] = cb_descs[cb];
        const auto& col_buf = regs.color_buffers[cb];
        const u32 target_mask = regs.color_target_mask.GetMask(cb);
        if (skip_cb_binding || !col_buf || !target_mask || (key.mrt_mask & (1 << cb)) == 0) {
            image_id = {};
            continue;
        }
        const auto& hint = cb_extents[cb];
        std::construct_at(&desc, col_buf, hint);
        image_id = bound_images.emplace_back(texture_cache.FindImage(desc));
        auto& image = texture_cache.GetImage(image_id);
        image.binding.is_target = 1u;
    }

    if ((regs.depth_control.depth_enable && regs.depth_buffer.DepthValid()) ||
        (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid())) {
        const auto htile_address = regs.depth_htile_data_base.GetAddress();
        const auto& hint = CacheDbExtent();
        auto& [image_id, desc] = db_desc;
        std::construct_at(&desc, regs.depth_buffer, regs.depth_view, regs.depth_control,
                          htile_address, hint);
        image_id = bound_images.emplace_back(texture_cache.FindImage(desc));
        auto& image = texture_cache.GetImage(image_id);
        image.binding.is_target = 1u;
    } else {
        db_desc.image_id = {};
    }

    if (probing) {
        auto& ctr = skipcache.Counters(CacheId::PrepareRt);
        if (rt_timed_miss) {
            ctr.miss_ns += skipcache.CorrectSample(skipcache.Now() - rt_miss_t0);
            ++ctr.miss_samples;
        }
        RtMemoVerifyPopulate(rt_would_hit, pipeline, rt_stamp, rt_tex_gen, rt_pipe_gen);
    }
    // Computed only for the glue: a verified hit or a fresh populate leaves
    // the memo describing this draw.
    return glue_mode_ != 0 && probing && rt_memo_.valid && skipcache.MayConsume(CacheId::PrepareRt);
}

static std::pair<u32, u32> GetDrawOffsets(const AmdGpu::Regs& regs, const Shader::Info& info,
                                          const Shader::Gcn::FetchShaderData& fetch_shader) {
    u32 vertex_offset = regs.index_offset;
    u32 instance_offset = 0;
    if (!fetch_shader.Empty()) {
        if (vertex_offset == 0 && fetch_shader.vertex_offset_sgpr != -1) {
            vertex_offset = info.user_data[fetch_shader.vertex_offset_sgpr];
        }
        if (fetch_shader.instance_offset_sgpr != -1) {
            instance_offset = info.user_data[fetch_shader.instance_offset_sgpr];
        }
    }
    return {vertex_offset, instance_offset};
}

void Rasterizer::EliminateFastClear() {
    auto& col_buf = CacheRegs().color_buffers[0];
    if (!col_buf || !col_buf.info.fast_clear) {
        return;
    }
    VideoCore::TextureCache::ImageDesc desc(col_buf, CacheCbExtent()[0]);
    const auto image_id = texture_cache.FindImage(desc);
    const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
    if (!texture_cache.IsMetaCleared(col_buf.CmaskAddress(), col_buf.view.slice_start)) {
        return;
    }
    for (u32 slice = col_buf.view.slice_start; slice <= col_buf.view.slice_max; ++slice) {
        texture_cache.TouchMeta(col_buf.CmaskAddress(), slice, false);
    }
    auto& image = texture_cache.GetImage(image_id);
    const auto clear_value = LiverpoolToVK::ColorBufferClearValue(col_buf);

    ScopeMarkerBegin(fmt::format("EliminateFastClear:MRT={:#x}:M={:#x}", col_buf.Address(),
                                 col_buf.CmaskAddress()));
    runtime.ClearImage(&image, desc.view_info.range, clear_value);
    buffer_cache.InvalidateC52fDedupRange(image.info.ResidentAddress(), image.info.ResidentSize());
    ScopeMarkerEnd();
}

static constexpr vk::AccessFlags2 kGraphicsBufferReadAccess =
    vk::AccessFlagBits2::eIndirectCommandRead | vk::AccessFlagBits2::eIndexRead |
    vk::AccessFlagBits2::eVertexAttributeRead | vk::AccessFlagBits2::eUniformRead |
    vk::AccessFlagBits2::eShaderRead;

static void FormatTopEntries(std::string& out,
                           const std::array<Vulkan::Scheduler::GpuProfSummary::TopEntry, 4>& top,
                           bool is_rp) {
    for (const auto& e : top) {
        if (e.count == 0) {
            break;
        }
        if (!out.empty()) {
            out += ' ';
        }
        if (is_rp) {
            out += fmt::format("{:#x}({}x{}/c{}/d{})={:.2f}ms", e.hash, e.w, e.h, e.count, e.draws,
                               e.ms);
        } else {
            out += fmt::format("{:#x}(c{})={:.2f}ms", e.hash, e.count, e.ms);
        }
    }
    if (out.empty()) {
        out = "none";
    }
}

static void FormatTopXfer(std::string& out,
                          const std::array<Vulkan::Scheduler::GpuProfSummary::TopEntry, 4>& top) {
    static constexpr std::array<const char*, 5> kNames = {"cp", "fl", "up", "dn", "ci"};
    for (const auto& e : top) {
        if (e.count == 0) {
            break;
        }
        if (!out.empty()) {
            out += ' ';
        }
        const char* kind = e.w < kNames.size() ? kNames[e.w] : "??";
        out += fmt::format("{}:{}KB/c{}={:.2f}ms", kind, e.hash / 1024, e.count, e.ms);
    }
    if (out.empty()) {
        out = "none";
    }
}

static void FormatTopUpimg(std::string& out, const VideoCore::UpimgFrameProfile& u) {
    static constexpr std::array<const char*, 4> kCause = {"new", "cpu", "gpu", "mb"};
    static constexpr std::array<const char*, 5> kSite = {"tx", "st", "rt", "db", "oth"};
    static constexpr std::array<const char*, 4> kWKind = {"", "cs:", "gx:", "cp:"};
    for (const auto& t : u.top) {
        if (t.size == 0) {
            break;
        }
        if (!out.empty()) {
            out += ' ';
        }
        const char* c = t.cause < kCause.size() ? kCause[t.cause] : "?";
        const char* s = t.site < kSite.size() ? kSite[t.site] : "?";
        const char* wk = t.writer_kind < kWKind.size() ? kWKind[t.writer_kind] : "?";
        const std::string fmt_s =
            t.vk_fmt ? vk::to_string(static_cast<vk::Format>(t.vk_fmt)) : std::string{"?"};
        if (t.writer_kind != 0) {
            out += fmt::format("{:#x}({}x{}/{}/{}/c{}/{}KB/{}/L{}M{}b{}t{}<={}{:#x}/{}KB)",
                               t.addr, t.w, t.h, s, c, t.count, t.size / 1024, fmt_s, t.layers,
                               t.levels, t.base_level, t.img_type, wk, t.writer_hash,
                               t.write_size / 1024);
        } else {
            out += fmt::format("{:#x}({}x{}/{}/{}/c{}/{}KB/{}/L{}M{}b{}t{})", t.addr, t.w, t.h,
                               s, c, t.count, t.size / 1024, fmt_s, t.layers, t.levels,
                               t.base_level, t.img_type);
        }
    }
    if (out.empty()) {
        out = "none";
    }
}

template <typename Fn>
static decltype(auto) CpMeasure(bool active, u64& bucket, Fn&& fn) {
    if (!active) [[likely]] {
        return std::forward<Fn>(fn)();
    }
    const u64 t0 = Common::FencedRDTSC();
    if constexpr (std::is_void_v<std::invoke_result_t<Fn>>) {
        std::forward<Fn>(fn)();
        bucket += Common::FencedRDTSC() - t0;
    } else {
        auto r = std::forward<Fn>(fn)();
        bucket += Common::FencedRDTSC() - t0;
        return r;
    }
}

static u64 RenderPassTagHash(const Pipeline* pipeline) {
    const auto stages = pipeline->GetStages();
    const auto frag_idx = static_cast<size_t>(Shader::SwStage::Fragment);
    const auto vert_idx = static_cast<size_t>(Shader::SwStage::Vertex);
    if (frag_idx < stages.size() && stages[frag_idx]) {
        return stages[frag_idx]->pgm_hash;
    }
    if (vert_idx < stages.size() && stages[vert_idx]) {
        return stages[vert_idx]->pgm_hash;
    }
    return 0;
}

struct ScopedCpBucket {
    bool active;
    u64& out;
    u64 t0;
    ScopedCpBucket(bool a, u64& o) : active{a}, out{o}, t0{a ? Common::FencedRDTSC() : 0} {}
    ~ScopedCpBucket() {
        if (active) [[unlikely]] {
            out += Common::FencedRDTSC() - t0;
        }
    }
};

void Rasterizer::Draw(bool is_indexed, u32 index_offset) {
    RENDERER_TRACE;
    if (cp_stage_stream_) {
        FrontDraw(is_indexed, index_offset);
        return;
    }
    scheduler.ResumeAsync();

    const bool cp_prof = cp_prof_active_;
    u64 cp_t = 0;
    const auto cp_take = [&](u64& bucket) {
        if (cp_prof) [[unlikely]] {
            const u64 now = Common::FencedRDTSC();
            bucket += now - cp_t;
            cp_t = now;
        }
    };
    if (cp_prof) [[unlikely]] {
        cp_t = Common::FencedRDTSC();
        ++cp_prof_cur_.draws;
    }

    Skipcache::Framework::Instance().OnDraw();
    scheduler.PopPendingOperations();
    cp_take(cp_prof_cur_.pop_ops_ticks);

    if (!FilterDraw()) {
        cp_take(cp_prof_cur_.filter_pipe_ticks);
        return;
    }

    const auto& regs = liverpool->regs;
    const GraphicsPipeline* pipeline = pipeline_cache.GetGraphicsPipeline();
    cp_take(cp_prof_cur_.filter_pipe_ticks);
    if (!pipeline) {
        return;
    }

    // draw_glue_memo entry term. The returns above leave a stale arm up
    // soundly: the certificate is a state compare, and FilterDrawSlow's
    // clears and resolves only move generations that are re-read live here.
    const u64 gfx_stamp = liverpool->GetGfxStateStamp();
    auto& gens = Skipcache::Framework::Instance().Gens();
    bool glue = glue_.armed && gfx_stamp == glue_.gfx_stamp && pipeline == glue_.pipeline &&
                rt_memo_.valid &&
                gens.tex_gen.load(std::memory_order_acquire) == rt_memo_.tex_gen &&
                gens.pipe_gen.load(std::memory_order_acquire) == rt_memo_.pipe_gen;
    glue_.armed = false; // re-armed at the end; every early return leaves it down
    const bool glue_shadow = glue_mode_ == 3;
    glue_probes_ += glue_mode_ != 0;
    bool rt_ok;
    if (glue && !glue_shadow) {
        RtMemoReplay();
        rt_ok = true;
    } else {
        glue_entry_miss_ += glue_mode_ != 0 && !glue;
        rt_ok = PrepareRenderState(pipeline);
    }
    cp_take(cp_prof_cur_.prep_rt_ticks);
    if (!BindResources(pipeline)) {
        return;
    }
    if (cp_prof) [[unlikely]] {
        cp_t = Common::FencedRDTSC();
    }
    // Post-bind term, read after BindResources: it can flush, register an
    // image, transit a texture or observe a fault, and it resets the
    // feedback-loop target flag at entry.
    if (glue) {
        const auto& c = br_cache_;
        const bool bind_ok = c.valid && scheduler.CurrentTick() == c.token.tick &&
                             gens.mem_gen.load(std::memory_order_acquire) == c.token.mem_gen &&
                             gens.tex_gen.load(std::memory_order_acquire) == c.token.tex_gen &&
                             gens.pipe_gen.load(std::memory_order_acquire) == c.token.pipe_gen &&
                             gens.img_dirty_gen == c.token.img_dirty_gen &&
                             gens.meta_gen == c.meta_gen && gens.layout_gen == c.layout_gen &&
                             draw_samples_target_ == c.attachment_feedback_loop;
        glue_bind_miss_ += !bind_ok;
        glue = bind_ok;
    }
    const RenderState* state;
    if (glue && !glue_shadow) {
        state = &BrReplay(pipeline);
        glue_br_ok_ = true;
    } else {
        state = &BeginRendering(pipeline);
    }
    cp_take(cp_prof_cur_.prep_rt_ticks);

    const auto& vs_info = pipeline->GetStage(Shader::SwStage::Vertex);
    const auto& fetch_shader = pipeline->GetFetchShader();
    const auto [vertex_offset, instance_offset] = GetDrawOffsets(regs, vs_info, fetch_shader);
    u32 auto_vertex_limit = 0;
    if (clamp_auto_vtx_ && !is_indexed && regs.num_instances.NumInstances() <= 1 &&
        regs.num_indices > 0 && instance_offset == 0 && !fetch_shader.Empty()) {
        const u64 limit64 = u64{vertex_offset} + u64{regs.num_indices};
        if (limit64 <= std::numeric_limits<u32>::max()) {
            auto_vertex_limit = static_cast<u32>(limit64);
        }
    }
    // Vertex + index binding only touches ClampRangeAndResolve / stream fast copy;
    // ObtainBufferImpl pauses GuestCopyScope on any slow path so read_lock stays a leaf lock.
    {
        std::optional<Core::MemoryManager::GuestCopyScope> vtx_copy_scope;
        if (batch_copy_lock_ && !Core::MemoryManager::InGuestCopyScope()) {
            vtx_copy_scope.emplace(memory);
        }
        BindVertexBuffers(pipeline, auto_vertex_limit);
        if (is_indexed) {
            BindIndexBuffer(index_offset);
        }
    }
    const u32 first_index = 0;
    cp_take(cp_prof_cur_.vtx_idx_ticks);

    if (needs_barrier) {
        runtime.FlushBarriers();
    }
    cp_take(cp_prof_cur_.barriers_ticks);

    pipeline->BindResources({bind_writes_, bind_write_n_}, push_data, bind_buffer_n_,
                            bind_image_n_);
    cp_take(cp_prof_cur_.desc_ticks);
    // Dyn term, after the scope replay wrote attachment_feedback_loop.
    if (glue) {
        const u32 flags = 1u | (u32(attachment_feedback_loop) << 1) | (u32(is_indexed) << 2);
        const bool dyn_ok_term =
            dyn_memo_.flags == flags &&
            scheduler.GetDynamicState().invalidate_gen == dyn_memo_.dyn_gen &&
            gens.pipe_gen.load(std::memory_order_acquire) == dyn_memo_.pipe_gen;
        glue_dyn_miss_ += !dyn_ok_term;
        glue = dyn_ok_term;
    }
    const bool dyn_ok = (glue && !glue_shadow) || UpdateDynamicState(pipeline, is_indexed);
    scheduler.BeginRendering(*state);
    if (scheduler.IsGpuProfActive()) [[unlikely]] {
        scheduler.ProfTagCurrentRenderPass(RenderPassTagHash(pipeline));
    }
    if (glue_shadow && glue && !(rt_ok && glue_br_ok_ && dyn_ok)) {
        ++glue_div_;
    }
    glue_.armed = glue_mode_ != 0 && rt_ok && glue_br_ok_ && dyn_ok;
    glue_.gfx_stamp = gfx_stamp;
    glue_.pipeline = pipeline;
    glue_arms_ += glue_.armed;
    glue_hits_ += glue;

    BindPipelineDedup(vk::PipelineBindPoint::eGraphics, pipeline->Handle());

    if (is_indexed) {
        scheduler.DrawIndexed(regs.num_indices, regs.num_instances.NumInstances(), first_index,
                              s32(vertex_offset), instance_offset);
    } else {
        scheduler.Draw(regs.num_indices, regs.num_instances.NumInstances(), vertex_offset,
                       instance_offset);
    }
    DebugState.IncDrawCall();

    ResetBindings(false);
    if (flush_draw_interval_ != 0) {
        MaybeIntervalFlush(false);
    }
    cp_take(cp_prof_cur_.dyn_draw_ticks);
}

void Rasterizer::MaybeIntervalFlush(bool prone_write) {
    if (prone_write) {
        prone_run_ = true;
        ++prone_run_draws_;
    }
    // The run is submitted once a draw that does not write a prone buffer
    // ends it, or every 64 draws inside it; a flush the depth-clear guard
    // refuses leaves the run pending for the next draw.
    const bool force = prone_run_ && (!prone_write || prone_run_draws_ >= 64);
    const u64 tick = scheduler.CurrentTick();
    if (tick != flush_tick_) {
        flush_tick_ = tick;
        draws_since_flush_ = 0;
    }
    bool drain = false;
    if (!force && (flush_draw_interval_ == 0 || ++draws_since_flush_ < flush_draw_interval_)) {
        // If the GPU has retired everything submitted so far it is recording
        // into an idle ring; hand it this much of the open batch now.
        if (ring_drain_flush_draws_ == 0 || draws_since_flush_ < ring_drain_flush_draws_ ||
            (draws_since_flush_ & 31) != 0) {
            return;
        }
        // Counted before the vetoes: reach - polls is what the clear veto costs.
        ++drain_reach_;
        // The clear veto below is level-triggered, so a poll inside a clear
        // pass could never flush; do not pay its query. (A firing drain reads
        // the attachment again there; the second read cannot differ.)
        const auto& clear_ds = scheduler.GetRenderState().depth_stencil_attachment;
        if (clear_ds.depth_clear || clear_ds.stencil_clear) {
            return;
        }
        ++drain_polls_;
        if (!scheduler.IsFree(tick - 1)) {
            ++drain_busy_;
            return;
        }
        drain = true;
    }
    // A pending depth or stencil clear belongs to the open render scope:
    // BeginRendering re-derives the clear load op, so a scope re-begun after
    // a flush would clear the attachment a second time.
    const auto& ds = scheduler.GetRenderState().depth_stencil_attachment;
    if (ds.depth_clear || ds.stencil_clear) {
        return;
    }
    DropCopyHold(hold_drops_flush_);
    const Scheduler::FlushReason reason = force ? Scheduler::FlushReason::Writer
                                        : (drain ? Scheduler::FlushReason::Drain
                                                 : Scheduler::FlushReason::Interval);
    scheduler.Flush(reason);
    if (drain) {
        ++drain_flushes_;
        drain_draw_sum_ += draws_since_flush_;
        drain_draw_max_ = std::max(drain_draw_max_, draws_since_flush_);
    }
    draws_since_flush_ = 0;
    if (force) {
        prone_run_ = false;
        prone_run_draws_ = 0;
        ++writer_flushes_;
    } else if (!drain) {
        ++interval_flushes_;
    }
}

void Rasterizer::BeginPacketRun() {
    ASSERT(!in_packet_run_);
    in_packet_run_ = true;
}

void Rasterizer::EndPacketRun() {
    in_packet_run_ = false;
    DropCopyHold(hold_drops_run_);
    if (cp_stage_stream_) {
        if (front_stream_buffer_) {
            front_stream_buffer_->FlushPendingNonCoherent();
        }
        cp_stage_stream_->PublishAndWake();
    }
}

void Rasterizer::DropCopyHoldForCommands() {
    DropCopyHold(hold_drops_cmd_);
}

void Rasterizer::ArmCopyHold() {
    // run_copy_hold_ and its counters belong exclusively to the CP-Front thread;
    // CP-Cache / guest threads never touch GPU-thread copy holds.
    if (!Core::MemoryManager::OnGpuThreadFast()) {
        return;
    }
    if (!run_copy_hold_) {
        run_copy_hold_.emplace(memory);
        ++hold_arms_;
    } else {
        ++hold_draws_covered_;
    }
}

void Rasterizer::DropCopyHold(u64& counter) {
    if (!Core::MemoryManager::OnGpuThreadFast()) {
        return;
    }
    if (run_copy_hold_) {
        run_copy_hold_.reset();
        ++counter;
    }
}

void Rasterizer::DrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 stride,
                              u32 max_count, VAddr count_address, u16 vertex_sgpr_offset,
                              u16 instance_sgpr_offset) {
    RENDERER_TRACE;
    if (cp_stage_stream_) {
        FrontDrawIndirect(is_indexed, arg_address, offset, stride, max_count, count_address,
                          vertex_sgpr_offset, instance_sgpr_offset);
        return;
    }
    scheduler.ResumeAsync();

    scheduler.PopPendingOperations();

    if (!FilterDraw()) {
        return;
    }

    const DrawIndirectParams params = {
        .vertex_sgpr_offset = vertex_sgpr_offset,
        .instance_sgpr_offset = instance_sgpr_offset,
        .is_indirect = true,
    };
    const GraphicsPipeline* pipeline = pipeline_cache.GetGraphicsPipeline(params);
    if (!pipeline) {
        return;
    }

    // Its UpdateDynamicState can refill the memo with another is_indexed and
    // pipeline, so the glue is disarmed rather than re-certified here.
    glue_.armed = false;
    PrepareRenderState(pipeline);
    if (!BindResources(pipeline)) {
        return;
    }
    const RenderState& state = BeginRendering(pipeline);

    {
        std::optional<Core::MemoryManager::GuestCopyScope> vtx_copy_scope;
        if (batch_copy_lock_ && !Core::MemoryManager::InGuestCopyScope()) {
            vtx_copy_scope.emplace(memory);
        }
        BindVertexBuffers(pipeline);
        if (is_indexed) {
            BindIndexBuffer(0, true);
        }
    }

    const auto size = stride * max_count;
    const auto [buffer, base] = buffer_cache.ObtainBuffer(arg_address + offset, size);
    needs_barrier |= runtime.IsBufferAccessed(buffer, base, size, false,
                                              vk::PipelineStageFlagBits2::eAllGraphics,
                                              kGraphicsBufferReadAccess);
    bound_buffers.emplace_back(buffer, base, size, vk::AccessFlagBits2::eIndirectCommandRead);

    const VideoCore::Buffer* count_buffer;
    u64 count_offset;
    if (count_address != 0) {
        std::tie(count_buffer, count_offset) = buffer_cache.ObtainBuffer(count_address, 4);
        needs_barrier |= runtime.IsBufferAccessed(count_buffer, count_offset, 4, false,
                                                  vk::PipelineStageFlagBits2::eAllGraphics,
                                                  kGraphicsBufferReadAccess);
        bound_buffers.emplace_back(count_buffer, count_offset, 4,
                                   vk::AccessFlagBits2::eIndirectCommandRead);
    }

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    pipeline->BindResources({bind_writes_, bind_write_n_}, push_data, bind_buffer_n_,
                            bind_image_n_);
    UpdateDynamicState(pipeline, is_indexed);
    scheduler.BeginRendering(state);
    if (scheduler.IsGpuProfActive()) [[unlikely]] {
        scheduler.ProfTagCurrentRenderPass(RenderPassTagHash(pipeline));
    }

    BindPipelineDedup(vk::PipelineBindPoint::eGraphics, pipeline->Handle());

    if (is_indexed) {
        ASSERT(sizeof(VkDrawIndexedIndirectCommand) == stride);
    } else {
        ASSERT(sizeof(VkDrawIndirectCommand) == stride);
    }
    scheduler.DrawIndirect(is_indexed, count_address != 0, buffer->Handle(), base,
                           count_address != 0 ? count_buffer->Handle() : vk::Buffer{},
                           count_address != 0 ? count_offset : 0, max_count, stride);
    DebugState.IncDrawCall();

    ResetBindings(false);
}

void Rasterizer::DispatchDirect() {
    RENDERER_TRACE;
    if (cp_stage_stream_) {
        FrontDispatchDirect();
        return;
    }
    scheduler.ResumeAsync();

    const bool cp_prof = cp_prof_active_;
    const u64 cp_t0 = cp_prof ? Common::FencedRDTSC() : 0;
    if (cp_prof) [[unlikely]] {
        ++cp_prof_cur_.dispatches;
    }

    scheduler.PopPendingOperations();

    const auto& cs_program = liverpool->GetCsRegs();
    const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline();
    if (!pipeline) {
        if (cp_prof) [[unlikely]] {
            cp_prof_cur_.comp_ticks += Common::FencedRDTSC() - cp_t0;
        }
        return;
    }

    const auto& cs = pipeline->GetStage(Shader::SwStage::Compute);
    if (ExecuteShaderHLE(cs, liverpool->regs, cs_program, *this)) {
        if (cp_prof) [[unlikely]] {
            cp_prof_cur_.comp_ticks += Common::FencedRDTSC() - cp_t0;
        }
        return;
    }

    if (!BindResources(pipeline)) {
        if (cp_prof) [[unlikely]] {
            cp_prof_cur_.comp_ticks += Common::FencedRDTSC() - cp_t0;
        }
        return;
    }

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    scheduler.EndRendering();
    if (TryExecuteFsr3Compute(*pipeline, cs_program.dim_x, cs_program.dim_y, cs_program.dim_z)) {
        last_bound_pipeline_ = {};
        DebugState.IncDispatch();
        ResetBindings(true);
        FlushAfterComputeDispatch(true);
        if (cp_prof) [[unlikely]] {
            cp_prof_cur_.comp_ticks += Common::FencedRDTSC() - cp_t0;
        }
        return;
    }
    pipeline->BindResources({bind_writes_, bind_write_n_}, push_data, bind_buffer_n_,
                            bind_image_n_);

    scheduler.BindPipeline(vk::PipelineBindPoint::eCompute, pipeline->Handle());
    const u32 prof_zone = scheduler.IsGpuProfActive()
                              ? scheduler.ProfOpenZone(Scheduler::GpuProfKind::Compute, cs.pgm_hash,
                                                       cs_program.dim_x * cs_program.dim_y)
                              : Scheduler::kInvalidProfZone;
    scheduler.Dispatch(cs_program.dim_x, cs_program.dim_y, cs_program.dim_z);
    scheduler.ProfCloseZone(prof_zone);
    DebugState.IncDispatch();

    ResetBindings(true);
    FlushAfterComputeDispatch(true);
    if (cp_prof) [[unlikely]] {
        cp_prof_cur_.comp_ticks += Common::FencedRDTSC() - cp_t0;
    }
}

void Rasterizer::DispatchIndirect(VAddr address, u32 offset, u32 size) {
    RENDERER_TRACE;
    if (cp_stage_stream_) {
        FrontDispatchIndirect(address, offset, size);
        return;
    }
    scheduler.ResumeAsync();

    const bool cp_prof = cp_prof_active_;
    const u64 cp_t0 = cp_prof ? Common::FencedRDTSC() : 0;
    if (cp_prof) [[unlikely]] {
        ++cp_prof_cur_.dispatches;
    }

    scheduler.PopPendingOperations();

    const auto& cs_program = liverpool->GetCsRegs();
    const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline();
    if (!pipeline) {
        if (cp_prof) [[unlikely]] {
            cp_prof_cur_.comp_ticks += Common::FencedRDTSC() - cp_t0;
        }
        return;
    }
    if (!BindResources(pipeline)) {
        if (cp_prof) [[unlikely]] {
            cp_prof_cur_.comp_ticks += Common::FencedRDTSC() - cp_t0;
        }
        return;
    }

    const auto [buffer, base] = buffer_cache.ObtainBuffer(address + offset, size);
    needs_barrier |= runtime.IsBufferAccessed(
        buffer, base, size, false,
        vk::PipelineStageFlagBits2::eDrawIndirect | vk::PipelineStageFlagBits2::eComputeShader,
        vk::AccessFlagBits2::eIndirectCommandRead | vk::AccessFlagBits2::eShaderRead);
    bound_buffers.emplace_back(buffer, base, size, vk::AccessFlagBits2::eIndirectCommandRead);

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    scheduler.EndRendering();
    pipeline->BindResources({bind_writes_, bind_write_n_}, push_data, bind_buffer_n_,
                            bind_image_n_);

    scheduler.BindPipeline(vk::PipelineBindPoint::eCompute, pipeline->Handle());
    const auto& cs = pipeline->GetStage(Shader::SwStage::Compute);
    const u32 prof_zone = scheduler.IsGpuProfActive()
                              ? scheduler.ProfOpenZone(Scheduler::GpuProfKind::Compute, cs.pgm_hash,
                                                       0)
                              : Scheduler::kInvalidProfZone;
    scheduler.DispatchIndirect(buffer->Handle(), base);
    scheduler.ProfCloseZone(prof_zone);
    DebugState.IncDispatch();

    ResetBindings(true);
    FlushAfterComputeDispatch(false);
    if (cp_prof) [[unlikely]] {
        cp_prof_cur_.comp_ticks += Common::FencedRDTSC() - cp_t0;
    }
}

u64 Rasterizer::Flush(Scheduler::FlushReason reason) {
    const bool fprof_entry = front_prof_active_ && Core::MemoryManager::OnGpuThreadFast() &&
                             !Core::MemoryManager::OnCacheThreadFast();
    const u64 f_fl0 = fprof_entry ? Common::FencedRDTSC() : 0;
    DropCopyHold(hold_drops_wait_);
    if (cp_stage_stream_ && Core::MemoryManager::OnGpuThreadFast() &&
        !Core::MemoryManager::OnCacheThreadFast()) {
        if (reason == Scheduler::FlushReason::Finish) {
            Finish();
            return scheduler.CurrentTick();
        }
        if (front_stream_buffer_) {
            front_stream_buffer_->FlushPendingNonCoherent();
        }
        const bool end_prof =
            (perf_log_ && reason == Scheduler::FlushReason::EndFrame);
        if (end_prof && front_prof_active_) {
            front_prof_cur_.wall_ticks = Common::FencedRDTSC() - front_prof_start_tsc_;
            front_prof_cur_.sleep_ticks =
                VideoCore::g_perf_stats.cp_sleep_total_ticks.load(std::memory_order_relaxed) -
                front_prof_sleep_base_;
            front_prof_cur_.valid = true;
            front_prof_ready_ = front_prof_cur_;
            front_prof_active_ = false;
        }
        if (end_prof && prof_armed_) {
            front_prof_cur_ = {};
            front_prof_sleep_base_ =
                VideoCore::g_perf_stats.cp_sleep_total_ticks.load(std::memory_order_relaxed);
            front_prof_start_tsc_ = Common::FencedRDTSC();
            front_prof_active_ = true;
            // EndFrame arms BOTH front & cache profilers in tandem.
            prof_armed_ = false;
        }
        u8* dst = cp_stage_stream_->BeginPacket(CpStageOp::Flush, sizeof(CpFlushPayload));
        const CpFlushPayload payload{static_cast<u8>(reason),
                                     static_cast<u8>(end_prof && front_prof_active_)};
        std::memcpy(dst, &payload, sizeof(payload));
        cp_stage_stream_->CommitPacket(reason == Scheduler::FlushReason::EndFrame);
        if (fprof_entry && reason != Scheduler::FlushReason::EndFrame) {
            front_prof_cur_.flush_ticks += Common::FencedRDTSC() - f_fl0;
        }
        return scheduler.CurrentTick();
    }
    if (perf_log_ && reason == Scheduler::FlushReason::EndFrame && cp_async_ &&
        scheduler.IsGpuProfPending()) {
        scheduler.TryCollectGpuProfile(gpu_prof_ready_);
    }
    const u64 current_tick = scheduler.CurrentTick();
    if (perf_log_ && reason == Scheduler::FlushReason::EndFrame) {
        if (scheduler.IsGpuProfActive()) {
            scheduler.ProfEndFrame(current_tick);
            texture_cache.EndUpimgProfile(upimg_prof_ready_);
        }
        if (cp_prof_active_) {
            cp_prof_cur_.frame_wall_ticks = Common::FencedRDTSC() - cp_prof_start_tsc_;
            cp_prof_cur_.sleep_ticks =
                cp_stage_stream_ ? (cp_stage_stream_->TotalSleepTicks() - cp_prof_sleep_base_) : 0;
            cp_prof_cur_.valid = true;
            cp_prof_ready_ = cp_prof_cur_;
            cp_prof_active_ = false;
            buffer_cache.SetObtainProfile(nullptr);
            cache_precopy_hits_ready_ = std::exchange(cache_precopy_hits_, 0);
            cache_precopy_veto_ready_ = std::exchange(cache_precopy_veto_, 0);
        }
    }
    SubmitInfo info{};
    scheduler.Flush(info, reason);
    if (perf_log_ && reason == Scheduler::FlushReason::EndFrame &&
        (cp_async_ ? false : prof_armed_) &&
        !scheduler.IsGpuProfActive() && !scheduler.IsGpuProfPending()) {
        prof_armed_ = false;
        scheduler.ProfStartFrame();
        texture_cache.BeginUpimgProfile();
        cp_prof_cur_ = {};
        ResetCpCacheProbes();
        cp_prof_sleep_base_ = 0;
        cp_prof_start_tsc_ = Common::FencedRDTSC();
        cp_prof_active_ = true;
        buffer_cache.SetObtainProfile(&cp_prof_cur_);
    }
    return current_tick;
}

void Rasterizer::FinishOnCacheThread() {
    scheduler.Finish();
}

void Rasterizer::Finish() {
    DropCopyHold(hold_drops_wait_);
    if (cp_stage_stream_ && !Core::MemoryManager::OnCacheThreadFast()) {
        RunOnCacheThreadSync([this] { FinishOnCacheThread(); }, SyncWaitSite::Finish);
        return;
    }
    scheduler.Finish();
}

void Rasterizer::OnSubmit() {
    if (perf_log_ && !cp_async_ && scheduler.IsGpuProfPending()) {
        scheduler.TryCollectGpuProfile(gpu_prof_ready_);
    }
    const u64 frame = DebugState.GetFrameNum();
    // Guest packet census. Deliberately outside the skipcache gate below: it describes what the
    // title submits, not how this fork caches. A non-zero occl or setpred means the title drives
    // the occlusion path.
    static u64 last_packet_frame = 0;
    const bool report_telemetry = perf_log_ && frame - last_packet_frame >= 300;
    bool parked_for_telemetry = false;
    if (report_telemetry && cp_stage_stream_) {
        cp_stage_stream_->SyncAndPark();
        parked_for_telemetry = true;
    }
    if (report_telemetry) {
        const u64 frame_delta = frame - last_packet_frame;
        last_packet_frame = frame;

        static auto last_wall_tp = std::chrono::steady_clock::now();
        const auto now_tp = std::chrono::steady_clock::now();
        const auto wall_ms = static_cast<u64>(
            std::chrono::duration_cast<std::chrono::milliseconds>(now_tp - last_wall_tp).count());
        last_wall_tp = now_tp;

        auto& pk = liverpool->packet_stats;
        auto& rs = liverpool->run_stats;
        const u64 draws = pk.draws;
        const u64 dispatches = pk.dispatches;

        auto& ws_live = scheduler.WaitStats();
        const auto ws = ws_live;
        ws_live = {};
        const auto rp = scheduler.DrainRenderScopeStats();
        perf_rp_.calls += rp.calls;
        perf_rp_.restarts += rp.restarts;
        perf_rp_.interrupted += rp.interrupted;
        for (size_t i = 0; i < ws.size(); ++i) {
            perf_ws_[i].count += ws[i].count;
            perf_ws_[i].ns += ws[i].ns;
        }

        const u64 hz = tsc_hz_;
        const auto to_ms = [hz](u64 cyc) { return hz ? cyc * 1000 / hz : 0; };
        const auto to_ms_f = [hz](u64 cyc) {
            return hz ? static_cast<double>(cyc) * 1000.0 / static_cast<double>(hz) : 0.0;
        };
        const auto& w_fin = ws[static_cast<size_t>(Scheduler::WaitSite::Finish)];
        const auto& w_ring = ws[static_cast<size_t>(Scheduler::WaitSite::StreamRing)];
        const auto& w_fault = ws[static_cast<size_t>(Scheduler::WaitSite::FaultBuffer)];
        const auto& w_dlimg = ws[static_cast<size_t>(Scheduler::WaitSite::DownloadImage)];

        const auto sp = scheduler.DrainPerfStats();
        const auto ps = VideoCore::g_perf_stats.Drain();
        const auto dh = pipeline_cache.GetDescriptorHeap().DrainPerfStats();
        const std::string eq_summary = Libraries::Kernel::DrainEqueuePerfSummary();
        const auto why = [&sp](Scheduler::FlushReason r) {
            return static_cast<unsigned long long>(sp.flush_reasons[static_cast<size_t>(r)]);
        };

        const auto veh = VideoCore::g_veh_tracker.Drain();
        const auto dlbuf_top = VideoCore::g_dlbuf_tracker.Drain();
        const std::string subp_op_str = VideoCore::DrainSubpageOpPerfSummary();
        const std::string subp_op_fmt =
            subp_op_str.empty() ? std::string{} : fmt::format("({})", subp_op_str);
        const auto hle = VideoCore::g_hle_copy_tracker.Drain();
        const auto lane_stats = VideoCore::StreamCopyLane::Instance().DrainStats();
        const auto bc_fs = buffer_cache.PeekFastPathStats();

        std::string veh_pages_str;
        for (const auto& [p, cnt] : veh.top_pages) {
            veh_pages_str += fmt::format(" {:#x}/{}", p, cnt);
        }
        std::string veh_rips_str;
        for (const auto& [rip, cnt] : veh.top_rips) {
            veh_rips_str += fmt::format(" {}/{}", VideoCore::FormatGuestRip(rip), cnt);
        }
        std::string dlbuf_top_str;
        const auto kind_name = [](u8 k) -> const char* {
            switch (k) {
            case 1: return "gx";
            case 2: return "cs";
            case 3: return "fill";
            case 4: return "copy";
            case 5: return "hle";
            default: return "unk";
            }
        };
        for (const auto& d : dlbuf_top) {
            dlbuf_top_str += fmt::format(
                " {:#x}({}/{}/c={}/b={}/v={}/{}ms|cp=+{:x}+{:x}/r=+{:x}/{}:{:#x}@{:#x}+{:x})",
                d.window, d.is_write ? 'w' : 'r', d.size, d.calls, d.busy, d.veto,
                to_ms(d.wait_ticks), d.cp_off, d.cp_sz, d.req_off, kind_name(d.wr_kind),
                d.wr_hash, d.wr_addr, d.wr_size);
        }
        const u64 total_faults = veh.write_faults + veh.read_faults;

        const double gpu_ms = static_cast<double>(sp.gpu_exec_ns) / 1'000'000.0;
        const double sub_cpu_ms = to_ms_f(sp.submit_cpu_ticks);
        const u64 real_frames = ps.pres_flips > 0 ? ps.pres_flips : frame_delta;
        const double fps = wall_ms > 0
                               ? (static_cast<double>(real_frames) * 1000.0 / static_cast<double>(wall_ms))
                               : 0.0;
        const u64 tracked_img = ps.rt_img_tex + ps.rt_img_stor + ps.rt_img_fbl + ps.rt_img_rt +
                                ps.rt_img_db;
        const u64 xfer_img = ps.rt_img_transits > tracked_img ? (ps.rt_img_transits - tracked_img) : 0;

        const char* async_q_tag = !instance.HasAsyncCopyQueue()
                                      ? "none"
                                      : (instance.HasDistinctAsyncCopyQueueFamily() ? "dst" : "shr");
        std::string hle_rej_str;
        for (size_t ri = 0; ri < hle.small_rej.size(); ++ri) {
            if (hle.small_rej[ri] > 0) {
                hle_rej_str += fmt::format("{}r{}={}", hle_rej_str.empty() ? " rej[" : " ", ri,
                                           hle.small_rej[ri]);
            }
        }
        if (!hle_rej_str.empty()) {
            hle_rej_str += ']';
        }
        std::string hle_sm_str;
        if (hle.sm_nb > 0) {
            hle_sm_str = fmt::format(
                " sm[r={} nb={} i={}/{} fmt={:#x} spc={:#x} d={}x{}x{} tx={} "
                "src={}(st={},df={},nf={}) dst={}(st={},df={},nf={})]",
                hle.sm_rej, hle.sm_nb, hle.sm_img, hle.sm_smp, hle.sm_fmt, hle.sm_spc,
                hle.sm_dx, hle.sm_dy, hle.sm_dz, hle.sm_tx, hle.sm_src_sz, hle.sm_src_st,
                hle.sm_src_df, hle.sm_src_nf, hle.sm_dst_sz, hle.sm_dst_st, hle.sm_dst_df,
                hle.sm_dst_nf);
        }

        std::fprintf(stderr,
            "[Perf] FRAME frame=%llu flips=%llu fps=%.1f wall=%llums gpu=%.1fms(ts=%llu/%llu drop=%llu) sub_cpu=%.1fms (draws=%llu disp=%llu sub=%llu) per300t\n"
            "[Perf] CP active=%llums sleep=%llums(rb=%llums) volabel=%llu/%llums wait=%llu/%llums poll=%llu gnm_idle=%llu/%llums (flips=%llu done=%llu) per300f\n"
            "[Perf] PRESENT flips=%llu idle=%llu getframe=%llums acq=%llums prep=%llums lock=%llums khr=%llums sub=%llums per300f\n"
            "[Perf] WAITS finish=%llu/%llums ring=%llu/%llums fault=%llu/%llums dlimg=%llu/%llums dlbuf_off=%llu/send=%llums/wait=%llums(busy=%llu) dlbuf_sync=%llu/%llums per300f\n"
            "[Perf] DLBUF calls=%llu(wr=%llu) rnd=%llu pre=%llu/%llums rec=%llu/%llums sem=%llu/%llums(unsub=%llu) q=%s async=%llu(free=%llu/%llums wait=%llu/%llums b2=%llu/%llums) curr=%llu(ovf=%llu) ovlp=%llu/%llu fin=%llums emp=%llu veto=%llu retry=%llu fail=%llu bytes=%lluKB top[%s] subp[ok=%llu hit=%llu ovlp=%llu op=%llu%s busy=%llu] per300f\n"
            "[Perf] GPU_CUTS why[endf=%llu drain=%llu ivl=%llu wr=%llu rb=%llu wait=%llu fin=%llu host=%llu oth=%llu] rpass=%llu/%llu/%llu bar=%llu(endr=%llu eall=%llu img=%llu) buf[raw=%llu(cp=%llu cs=%llu gx=%llu) war=%llu dma=%llu sub=%llu img_only=%llu db_kept=%llu] img_src[tex=%llu stor=%llu fbl=%llu rt=%llu db=%llu xfer=%llu] per300t\n"
            "[Perf] GPU_MISC copy=%llu fill=%llu upimg=%llu dnimg=%llu fault_d=%llu tile=%llu detile=%llu async_img=%llu/%lluKB(bg=%llu/%llums) desc[push=%llu hit=%llu heap=%llu upd=%llu reuse=%llu fresh=%llu live=%llu pool=%llu] per300f\n"
            "[Perf] VEH total=%llu (write=%llu read=%llu)%s%s per300f\n"
            "[Perf] STREAM jobs=%llu bytes=%llu KB (min_b=%u inline_full=%llu unres=%llu) res=%llu/%llu sync=%llu/%llu per300f\n"
            "[Perf] HLE_COPY sh:c52f5136 count=%llu cpu_src=%llu(pre=%llu) gpu_src=%llu dst_gpu=%llu img_d=%llu small=%llu cpu_hle=%llu(fb=%llu) bytes=%lluKB smp[nb=%u dx=%u src=%#llx+%#x dst=%#llx+%#x]%s%s per300f\n"
            "[Perf] GUEST_EQ small_y=%llu eq=%s per300f\n",
            static_cast<unsigned long long>(frame),
            static_cast<unsigned long long>(real_frames), fps,
            static_cast<unsigned long long>(wall_ms),
            gpu_ms, static_cast<unsigned long long>(sp.gpu_ts_ok),
            static_cast<unsigned long long>(sp.submits),
            static_cast<unsigned long long>(sp.gpu_ts_drop), sub_cpu_ms,
            static_cast<unsigned long long>(draws), static_cast<unsigned long long>(dispatches),
            static_cast<unsigned long long>(sp.submits),
            static_cast<unsigned long long>(to_ms(ps.cp_active_ticks)),
            static_cast<unsigned long long>(to_ms(ps.cp_sleep_ticks)),
            static_cast<unsigned long long>(to_ms(ps.cp_sleep_rb_ticks)),
            static_cast<unsigned long long>(ps.cp_volabel_cnt),
            static_cast<unsigned long long>(to_ms(ps.cp_volabel_ticks)),
            static_cast<unsigned long long>(ps.cp_wait_cnt),
            static_cast<unsigned long long>(to_ms(ps.cp_wait_ticks)),
            static_cast<unsigned long long>(ps.cp_poll_spins),
            static_cast<unsigned long long>(ps.gnm_idle_cnt),
            static_cast<unsigned long long>(to_ms(ps.gnm_idle_ticks)),
            static_cast<unsigned long long>(ps.gnm_submit_flips),
            static_cast<unsigned long long>(ps.gnm_submit_done),
            static_cast<unsigned long long>(ps.pres_flips),
            static_cast<unsigned long long>(ps.pres_idle_frames),
            static_cast<unsigned long long>(to_ms(ps.pres_getframe_ticks)),
            static_cast<unsigned long long>(to_ms(ps.pres_acq_ticks)),
            static_cast<unsigned long long>(to_ms(ps.pres_prep_ticks)),
            static_cast<unsigned long long>(to_ms(ps.pres_lock_ticks)),
            static_cast<unsigned long long>(to_ms(ps.pres_khr_ticks)),
            static_cast<unsigned long long>(to_ms(ps.pres_submit_ticks)),
            static_cast<unsigned long long>(w_fin.count), static_cast<unsigned long long>(to_ms(w_fin.ns)),
            static_cast<unsigned long long>(w_ring.count), static_cast<unsigned long long>(to_ms(w_ring.ns)),
            static_cast<unsigned long long>(w_fault.count), static_cast<unsigned long long>(to_ms(w_fault.ns)),
            static_cast<unsigned long long>(w_dlimg.count), static_cast<unsigned long long>(to_ms(w_dlimg.ns)),
            static_cast<unsigned long long>(ps.dlbuf_off_cnt),
            static_cast<unsigned long long>(to_ms(ps.dlbuf_off_send_ticks)),
            static_cast<unsigned long long>(to_ms(ps.dlbuf_off_wait_ticks)),
            static_cast<unsigned long long>(ps.dlbuf_off_busy_cnt),
            static_cast<unsigned long long>(ps.dlbuf_sync_cnt),
            static_cast<unsigned long long>(to_ms(ps.dlbuf_sync_ticks)),
            static_cast<unsigned long long>(ps.dlbuf_off_calls),
            static_cast<unsigned long long>(ps.dlbuf_off_wr_calls),
            static_cast<unsigned long long>(ps.dlbuf_off_rounds),
            static_cast<unsigned long long>(ps.dlbuf_off_pre_busy_cnt),
            static_cast<unsigned long long>(to_ms(ps.dlbuf_off_pre_busy_ticks)),
            static_cast<unsigned long long>(ps.dlbuf_off_rec_busy_cnt),
            static_cast<unsigned long long>(to_ms(ps.dlbuf_off_rec_busy_ticks)),
            static_cast<unsigned long long>(ps.dlbuf_off_cnt),
            static_cast<unsigned long long>(to_ms(ps.dlbuf_off_sem_ticks)),
            static_cast<unsigned long long>(ps.dlbuf_off_unsub_cnt),
            async_q_tag,
            static_cast<unsigned long long>(ps.dlbuf_async_ok_cnt),
            static_cast<unsigned long long>(ps.dlbuf_async_free_cnt),
            static_cast<unsigned long long>(to_ms(ps.dlbuf_async_free_ticks)),
            static_cast<unsigned long long>(ps.dlbuf_async_wait_cnt),
            static_cast<unsigned long long>(to_ms(ps.dlbuf_async_wait_ticks)),
            static_cast<unsigned long long>(ps.dlbuf_async_b2_cnt),
            static_cast<unsigned long long>(to_ms(ps.dlbuf_async_b2_sub_ticks)),
            static_cast<unsigned long long>(ps.dlbuf_async_curr_cnt),
            static_cast<unsigned long long>(ps.dlbuf_async_ovf_cnt),
            static_cast<unsigned long long>(ps.dlbuf_ovlp_cnt),
            static_cast<unsigned long long>(ps.dlbuf_disjoint_cnt),
            static_cast<unsigned long long>(to_ms(ps.dlbuf_off_fin_ticks)),
            static_cast<unsigned long long>(ps.dlbuf_off_empty_cnt),
            static_cast<unsigned long long>(ps.dlbuf_off_veto_cnt),
            static_cast<unsigned long long>(ps.dlbuf_off_retry_cnt),
            static_cast<unsigned long long>(ps.dlbuf_off_fail_cnt),
            static_cast<unsigned long long>(ps.dlbuf_off_bytes / 1024),
            dlbuf_top_str.empty() ? "none" : dlbuf_top_str.c_str() + 1,
            static_cast<unsigned long long>(ps.rb_subpage_ok),
            static_cast<unsigned long long>(ps.rb_subpage_cache_hit),
            static_cast<unsigned long long>(ps.rb_subpage_fb_ovlp),
            static_cast<unsigned long long>(ps.rb_subpage_fb_op),
            subp_op_fmt.c_str(),
            static_cast<unsigned long long>(ps.rb_subpage_fb_busy),
            why(Scheduler::FlushReason::EndFrame), why(Scheduler::FlushReason::Drain),
            why(Scheduler::FlushReason::Interval), why(Scheduler::FlushReason::Writer),
            why(Scheduler::FlushReason::Readback), why(Scheduler::FlushReason::Wait),
            why(Scheduler::FlushReason::Finish), why(Scheduler::FlushReason::Present),
            why(Scheduler::FlushReason::Other),
            static_cast<unsigned long long>(rp.calls),
            static_cast<unsigned long long>(rp.restarts),
            static_cast<unsigned long long>(rp.interrupted),
            static_cast<unsigned long long>(ps.rt_flush_barriers),
            static_cast<unsigned long long>(ps.rt_flush_endrender),
            static_cast<unsigned long long>(ps.rt_flush_eall),
            static_cast<unsigned long long>(ps.rt_flush_img_barriers),
            static_cast<unsigned long long>(ps.rt_flush_buf_raw),
            static_cast<unsigned long long>(ps.rt_raw_copy),
            static_cast<unsigned long long>(ps.rt_raw_comp),
            static_cast<unsigned long long>(ps.rt_raw_gfx),
            static_cast<unsigned long long>(ps.rt_flush_buf_war),
            static_cast<unsigned long long>(ps.rt_flush_dma_mem),
            static_cast<unsigned long long>(ps.rt_flush_sub_mem),
            static_cast<unsigned long long>(ps.rt_flush_img_only),
            static_cast<unsigned long long>(ps.rt_db_kept_rw),
            static_cast<unsigned long long>(ps.rt_img_tex),
            static_cast<unsigned long long>(ps.rt_img_stor),
            static_cast<unsigned long long>(ps.rt_img_fbl),
            static_cast<unsigned long long>(ps.rt_img_rt),
            static_cast<unsigned long long>(ps.rt_img_db),
            static_cast<unsigned long long>(xfer_img),
            static_cast<unsigned long long>(ps.rt_copy_buf),
            static_cast<unsigned long long>(ps.rt_fill_buf),
            static_cast<unsigned long long>(ps.rt_upload_img),
            static_cast<unsigned long long>(ps.rt_download_img),
            static_cast<unsigned long long>(ps.fault_disp_cnt),
            static_cast<unsigned long long>(ps.tile_cnt),
            static_cast<unsigned long long>(ps.detile_cnt),
            static_cast<unsigned long long>(ps.dlimg_async_cnt),
            static_cast<unsigned long long>(ps.dlimg_async_bytes / 1024),
            static_cast<unsigned long long>(ps.dlimg_bg_cnt),
            static_cast<unsigned long long>(to_ms(ps.dlimg_bg_ticks)),
            static_cast<unsigned long long>(ps.desc_push_calls),
            static_cast<unsigned long long>(ps.desc_push_unchanged),
            static_cast<unsigned long long>(ps.desc_heap_calls),
            static_cast<unsigned long long>(ps.desc_heap_descs),
            static_cast<unsigned long long>(dh.reused),
            static_cast<unsigned long long>(dh.fresh),
            static_cast<unsigned long long>(dh.live),
            static_cast<unsigned long long>(dh.pools),
            static_cast<unsigned long long>(total_faults),
            static_cast<unsigned long long>(veh.write_faults),
            static_cast<unsigned long long>(veh.read_faults),
            veh_pages_str.empty() ? "" : fmt::format(" hot_pg:{}", veh_pages_str).c_str(),
            veh_rips_str.empty() ? "" : fmt::format(" top_rip:{}", veh_rips_str).c_str(),
            static_cast<unsigned long long>(lane_stats.jobs),
            static_cast<unsigned long long>(lane_stats.bytes / 1024),
            VideoCore::StreamCopyLane::Instance().MinLaneBytes(),
            static_cast<unsigned long long>(lane_stats.inline_full),
            static_cast<unsigned long long>(lane_stats.inline_unresolved),
            static_cast<unsigned long long>(bc_fs.resident_hits),
            static_cast<unsigned long long>(bc_fs.resident_checks),
            static_cast<unsigned long long>(bc_fs.sync_clean),
            static_cast<unsigned long long>(bc_fs.sync_peeks),
            static_cast<unsigned long long>(hle.count),
            static_cast<unsigned long long>(hle.cpu_src),
            static_cast<unsigned long long>(hle.pre_src),
            static_cast<unsigned long long>(hle.gpu_src),
            static_cast<unsigned long long>(hle.dst_gpu),
            static_cast<unsigned long long>(hle.dst_img),
            static_cast<unsigned long long>(hle.small_cnt),
            static_cast<unsigned long long>(hle.cpu_hle),
            static_cast<unsigned long long>(hle.cpu_hle_fb),
            static_cast<unsigned long long>(hle.bytes / 1024),
            static_cast<unsigned>(hle.smp_nb),
            static_cast<unsigned>(hle.smp_dx),
            static_cast<unsigned long long>(hle.smp_src_addr),
            static_cast<unsigned>(hle.smp_src_sz),
            static_cast<unsigned long long>(hle.smp_dst_addr),
            static_cast<unsigned>(hle.smp_dst_sz),
            hle_rej_str.c_str(),
            hle_sm_str.c_str(),
            static_cast<unsigned long long>(ps.equeue_small_yields),
            eq_summary.c_str());
        if (gpu_prof_ready_.valid) {
            const double zones_ms = gpu_prof_ready_.gfx_ms + gpu_prof_ready_.comp_ms +
                                    gpu_prof_ready_.detile_ms + gpu_prof_ready_.xfer_ms +
                                    gpu_prof_ready_.bar_ms;
            std::string top_rp_s;
            std::string top_cs_s;
            std::string top_xfer_s;
            FormatTopEntries(top_rp_s, gpu_prof_ready_.top_rp, true);
            FormatTopEntries(top_cs_s, gpu_prof_ready_.top_cs, false);
            FormatTopXfer(top_xfer_s, gpu_prof_ready_.top_xfer);
            std::fprintf(stderr,
                "[Perf] GPU_PROF frame_gpu=%.2fms (zones=%.2fms: gfx=%.2fms/%u comp=%.2fms/%u detile=%.2fms/%u xfer=%.2fms/%u bar=%.2fms/%u drops=%u)\n"
                "[Perf] GPU_TOP rp[%s] cs[%s]\n"
                "[Perf] GPU_XFER cp=%.2fms/%u/%lluKB fl=%.2fms/%u/%lluKB up=%.2fms/%u/%lluKB dn=%.2fms/%u/%lluKB ci=%.2fms/%u/%lluKB top[%s]\n",
                gpu_prof_ready_.frame_ms, zones_ms, gpu_prof_ready_.gfx_ms, gpu_prof_ready_.rp_cnt,
                gpu_prof_ready_.comp_ms, gpu_prof_ready_.cs_cnt, gpu_prof_ready_.detile_ms,
                gpu_prof_ready_.detile_cnt, gpu_prof_ready_.xfer_ms, gpu_prof_ready_.xfer_cnt,
                gpu_prof_ready_.bar_ms, gpu_prof_ready_.bar_cnt, gpu_prof_ready_.drops,
                top_rp_s.c_str(), top_cs_s.c_str(),
                gpu_prof_ready_.xfer_sub_ms[0], gpu_prof_ready_.xfer_sub_cnt[0],
                static_cast<unsigned long long>(gpu_prof_ready_.xfer_sub_bytes[0] / 1024),
                gpu_prof_ready_.xfer_sub_ms[1], gpu_prof_ready_.xfer_sub_cnt[1],
                static_cast<unsigned long long>(gpu_prof_ready_.xfer_sub_bytes[1] / 1024),
                gpu_prof_ready_.xfer_sub_ms[2], gpu_prof_ready_.xfer_sub_cnt[2],
                static_cast<unsigned long long>(gpu_prof_ready_.xfer_sub_bytes[2] / 1024),
                gpu_prof_ready_.xfer_sub_ms[3], gpu_prof_ready_.xfer_sub_cnt[3],
                static_cast<unsigned long long>(gpu_prof_ready_.xfer_sub_bytes[3] / 1024),
                gpu_prof_ready_.xfer_sub_ms[4], gpu_prof_ready_.xfer_sub_cnt[4],
                static_cast<unsigned long long>(gpu_prof_ready_.xfer_sub_bytes[4] / 1024),
                top_xfer_s.c_str());
            gpu_prof_ready_.valid = false;
        }
        if (upimg_prof_ready_.valid) {
            std::string top_up_s;
            FormatTopUpimg(top_up_s, upimg_prof_ready_);
            const auto& u = upimg_prof_ready_;
            std::fprintf(stderr,
                "[Perf] GPU_UPIMG n=%u/%lluKB cause[new=%u/%lluKB cpu=%u/%lluKB gpu=%u/%lluKB mb=%u/%lluKB] site[tx=%u st=%u rt=%u db=%u oth=%u] use[tx=%u rt=%u db=%u st=%u] gmod=%u tiled=%u gbuf=%u churn[+%u -%u igpu=%u icpu=%u]\n"
                "[Perf] GPU_UPIMG_SRC [%s]\n",
                u.count, static_cast<unsigned long long>(u.total_bytes / 1024),
                u.cause_cnt[0], static_cast<unsigned long long>(u.cause_bytes[0] / 1024),
                u.cause_cnt[1], static_cast<unsigned long long>(u.cause_bytes[1] / 1024),
                u.cause_cnt[2], static_cast<unsigned long long>(u.cause_bytes[2] / 1024),
                u.cause_cnt[3], static_cast<unsigned long long>(u.cause_bytes[3] / 1024),
                u.site_cnt[0], u.site_cnt[1], u.site_cnt[2], u.site_cnt[3], u.site_cnt[4],
                u.use_cnt[0], u.use_cnt[1], u.use_cnt[2], u.use_cnt[3],
                u.gmod_cnt, u.tiled_cnt, u.gpubuf_cnt,
                u.images_created, u.images_freed, u.inv_gpu_hits, u.inv_cpu_hits,
                top_up_s.c_str());
            upimg_prof_ready_.valid = false;
        }
        if (cp_prof_ready_.valid) {
            const double wall_f = to_ms_f(cp_prof_ready_.frame_wall_ticks);
            const double slp_f = to_ms_f(cp_prof_ready_.sleep_ticks);
            const double act_f = wall_f > slp_f ? (wall_f - slp_f) : 0.0;
            const double pop_f = to_ms_f(cp_prof_ready_.pop_ops_ticks);
            const double pipe_f = to_ms_f(cp_prof_ready_.filter_pipe_ticks);
            const double rt_f = to_ms_f(cp_prof_ready_.prep_rt_ticks);
            const double bbuf_f = to_ms_f(cp_prof_ready_.bind_buf_ticks);
            const double btex_f = to_ms_f(cp_prof_ready_.bind_tex_ticks);
            const double vtx_f = to_ms_f(cp_prof_ready_.vtx_idx_ticks);
            const double bar_f = to_ms_f(cp_prof_ready_.barriers_ticks);
            const double desc_f = to_ms_f(cp_prof_ready_.desc_ticks);
            const double draw_f = to_ms_f(cp_prof_ready_.dyn_draw_ticks);
            const double cs_f = to_ms_f(cp_prof_ready_.comp_ticks);
            const double copy_f = to_ms_f(cp_prof_ready_.copy_fill_ticks);
            const double sum_f = pop_f + pipe_f + rt_f + bbuf_f + btex_f + vtx_f + bar_f +
                                 desc_f + draw_f + cs_f + copy_f;
            const double oth_f = act_f > sum_f ? (act_f - sum_f) : 0.0;
            const auto& c = cp_prof_ready_;
            std::fprintf(stderr,
                "[Perf] CP_PROF wall=%.2fms(slp=%.2f) draws=%llu disp=%llu (pop=%.2f pipe=%.2f rt=%.2f bbuf=%.2f btex=%.2f vtx=%.2f bar=%.2f desc=%.2f draw=%.2f cs=%.2f copy=%.2f oth=%.2f)\n"
                "[Perf] CP_BBUF calls=%u slots=%u spec=%u vsharp=%u wr=%u t[clamp=%.2fms obt=%.2fms acc=%.2fms] obt[lane=%.2fms/%u/%lluKB inl=%.2fms/%u/%lluKB arena=%.2fms/%u(hit=%u cln=%u(w=%u s=%u t=%u b=%u c=%u) syn=%u/%lluKB)]\n"
                "[Perf] CP_CACHE_OTH view=%.2fms resw=%.2fms rst=%.2fms fl=%.2fms | bbuf_brk[pre=%.2fms(%u) res=%.2fms(%u) vsh_stg=%u/%u vsh_256=%u/%u]\n",
                act_f, slp_f, static_cast<unsigned long long>(cp_prof_ready_.draws),
                static_cast<unsigned long long>(cp_prof_ready_.dispatches), pop_f, pipe_f, rt_f,
                bbuf_f, btex_f, vtx_f, bar_f, desc_f, draw_f, cs_f, copy_f, oth_f,
                c.bbuf_calls, c.bbuf_slots, c.bbuf_special, c.bbuf_vsharp, c.bbuf_written,
                to_ms_f(c.bbuf_clamp_ticks), to_ms_f(c.bbuf_obtain_ticks), to_ms_f(c.bbuf_acc_ticks),
                to_ms_f(c.obt_lane_ticks), c.obt_lane_cnt,
                static_cast<unsigned long long>(c.obt_lane_bytes / 1024),
                to_ms_f(c.obt_inl_ticks), c.obt_inl_cnt,
                static_cast<unsigned long long>(c.obt_inl_bytes / 1024),
                to_ms_f(c.obt_arena_ticks), c.obt_arena_cnt, c.obt_arena_hit, c.obt_arena_clean,
                c.obt_cln_wr, c.obt_cln_small, c.obt_cln_tex, c.obt_cln_big, c.obt_cln_cold,
                c.obt_arena_sync_cnt,
                static_cast<unsigned long long>(c.obt_arena_sync_bytes / 1024),
                to_ms_f(c.view_ticks), to_ms_f(c.res_wrap_ticks), to_ms_f(c.reset_ticks),
                to_ms_f(c.flush_ticks), to_ms_f(c.bbuf_pre_ticks), c.bbuf_pre_cnt,
                to_ms_f(c.bbuf_res_ticks), c.bbuf_res_cnt, c.bbuf_vsh_stage_hit,
                c.bbuf_vsh_stage_cnt, c.bbuf_vsh_256_hit, c.bbuf_res_cnt);
        }
        if (cp_stage_stream_) {
            const auto st = cp_stage_stream_->DrainPerfStats();
            const double f_wall = front_prof_ready_.valid ? to_ms_f(front_prof_ready_.wall_ticks) : 0.0;
            const double f_slp = front_prof_ready_.valid ? to_ms_f(front_prof_ready_.sleep_ticks) : 0.0;
            const double f_act = f_wall > f_slp ? (f_wall - f_slp) : 0.0;
            const double f_pipe = front_prof_ready_.valid ? to_ms_f(front_prof_ready_.pipe_ticks) : 0.0;
            const double f_res = front_prof_ready_.valid ? to_ms_f(front_prof_ready_.res_ticks) : 0.0;
            const double f_vtx = front_prof_ready_.valid ? to_ms_f(front_prof_ready_.vtx_ticks) : 0.0;
            const double f_oth = std::max(0.0, f_act - f_pipe - f_res - f_vtx);
            std::fprintf(stderr,
                "[Perf] CP_ASYNC front=%.2fms(slp=%.2f draws=%llu disp=%llu pipe=%.2f res=%.2f vtx=%.2f oth=%.2f pre=%llu/%lluKB) cache_hit=%llu veto=%llu worker[act=%llums slp=%llums pkts=%llu cmds=%llu] wait[spc=%llu/%llums syn=%llu/%llums]\n",
                f_act, f_slp,
                static_cast<unsigned long long>(front_prof_ready_.draws),
                static_cast<unsigned long long>(front_prof_ready_.dispatches),
                f_pipe, f_res, f_vtx, f_oth,
                static_cast<unsigned long long>(front_prof_ready_.precopy_cnt),
                static_cast<unsigned long long>(front_prof_ready_.precopy_bytes / 1024),
                static_cast<unsigned long long>(cache_precopy_hits_ready_),
                static_cast<unsigned long long>(cache_precopy_veto_ready_),
                static_cast<unsigned long long>(to_ms(st.worker_active_ticks)),
                static_cast<unsigned long long>(to_ms(st.worker_sleep_ticks)),
                static_cast<unsigned long long>(st.packets_executed),
                static_cast<unsigned long long>(st.commands_executed),
                static_cast<unsigned long long>(st.wait_space_count),
                static_cast<unsigned long long>(to_ms(st.wait_space_ticks)),
                static_cast<unsigned long long>(st.sync_wait_count),
                static_cast<unsigned long long>(to_ms(st.sync_wait_ticks)));
            if (front_prof_ready_.valid) {
                const auto& fp = front_prof_ready_;
                const double f_pkt = to_ms_f(fp.pkt_ticks);
                const double f_regs = to_ms_f(fp.regs_ticks);
                const double f_syn = to_ms_f(fp.syn_ticks);
                const double f_fence = to_ms_f(fp.fence_ticks);
                const double f_dma = to_ms_f(fp.dma_ticks);
                const double f_fl = to_ms_f(fp.flush_ticks);
                const double f_ind = to_ms_f(fp.indir_ticks);
                const double f_pm4 = std::max(0.0, f_oth - f_pkt - f_regs - f_syn - f_fence -
                                                       f_dma - f_fl - f_ind);
                std::fprintf(stderr,
                    "[Perf] CP_FRONT_OTH pkt=%.2f regs=%.2f syn=%.2f fence=%.2f dma=%.2f fl=%.2f indir=%.2f pm4=%.2f\n",
                    f_pkt, f_regs, f_syn, f_fence, f_dma, f_fl, f_ind, f_pm4);
            }
            if (front_prof_ready_.valid && cp_prof_ready_.valid) {
                const auto& fp = front_prof_ready_;
                const auto& cp = cp_prof_ready_;
                std::fprintf(stderr,
                    "[Perf] CP_PRECOPY pkt=%.2fms flat=%llu/%lluKB(hit=%llu) clip=%llu/%lluKB vsh=%llu/%lluKB vtx=%llu/%lluKB idx=%llu/%lluKB | cln_rep[vsh=%u/%lluKB(%u/%lluKB) vtx=%u/%lluKB(%u/%lluKB) idx=%u/%lluKB(%u/%lluKB)]\n",
                    to_ms_f(fp.pkt_ticks),
                    static_cast<unsigned long long>(fp.pre_flat_cnt),
                    static_cast<unsigned long long>(fp.pre_flat_bytes / 1024),
                    static_cast<unsigned long long>(fp.pre_flat_hit),
                    static_cast<unsigned long long>(fp.pre_clip_cnt),
                    static_cast<unsigned long long>(fp.pre_clip_bytes / 1024),
                    static_cast<unsigned long long>(fp.pre_vsh_cnt),
                    static_cast<unsigned long long>(fp.pre_vsh_bytes / 1024),
                    static_cast<unsigned long long>(fp.pre_vtx_cnt),
                    static_cast<unsigned long long>(fp.pre_vtx_bytes / 1024),
                    static_cast<unsigned long long>(fp.pre_idx_cnt),
                    static_cast<unsigned long long>(fp.pre_idx_bytes / 1024),
                    cp.pre_vsh_cln_cnt,
                    static_cast<unsigned long long>(cp.pre_vsh_cln_bytes / 1024),
                    cp.pre_vsh_rep_cnt,
                    static_cast<unsigned long long>(cp.pre_vsh_rep_bytes / 1024),
                    cp.pre_vtx_cln_cnt,
                    static_cast<unsigned long long>(cp.pre_vtx_cln_bytes / 1024),
                    cp.pre_vtx_rep_cnt,
                    static_cast<unsigned long long>(cp.pre_vtx_rep_bytes / 1024),
                    cp.pre_idx_cln_cnt,
                    static_cast<unsigned long long>(cp.pre_idx_cln_bytes / 1024),
                    cp.pre_idx_rep_cnt,
                    static_cast<unsigned long long>(cp.pre_idx_rep_bytes / 1024));
            }
            const auto sw_c = [&](SyncWaitSite site) {
                return static_cast<unsigned long long>(
                    sync_wait_cnt_[static_cast<size_t>(site)].exchange(0, std::memory_order_relaxed));
            };
            const auto sw_ms = [&](SyncWaitSite site) {
                return static_cast<unsigned long long>(to_ms(
                    sync_wait_ticks_[static_cast<size_t>(site)].exchange(0, std::memory_order_relaxed)));
            };
            const auto ff_c = [&](size_t idx) {
                return static_cast<unsigned long long>(
                    fence_flag_hits_[idx].exchange(0, std::memory_order_relaxed));
            };
            const u64 sc = perf_seal_chunk_cnt_.exchange(0, std::memory_order_relaxed);
            std::fprintf(stderr,
                "[Perf] CP_SYNC_WHY syn[c52f=%llu/%llums rbw=%llu/%llums dma=%llu/%llums dlimg=%llu/%llums pres=%llu/%llums fin=%llu/%llums gds=%llu/%llums unmap=%llu/%llums oth=%llu/%llums] cpw=%llu/%llums fflg[c52f=%llu rbw=%llu dma=%llu dlimg=%llu] seal=%llu per300f\n",
                sw_c(SyncWaitSite::FenceC52fSeq), sw_ms(SyncWaitSite::FenceC52fSeq),
                sw_c(SyncWaitSite::FenceRbw), sw_ms(SyncWaitSite::FenceRbw),
                sw_c(SyncWaitSite::FenceDma), sw_ms(SyncWaitSite::FenceDma),
                sw_c(SyncWaitSite::FenceDlimg), sw_ms(SyncWaitSite::FenceDlimg),
                sw_c(SyncWaitSite::Presenter), sw_ms(SyncWaitSite::Presenter),
                sw_c(SyncWaitSite::Finish), sw_ms(SyncWaitSite::Finish),
                sw_c(SyncWaitSite::GdsRead), sw_ms(SyncWaitSite::GdsRead),
                sw_c(SyncWaitSite::DmaUnmapped), sw_ms(SyncWaitSite::DmaUnmapped),
                sw_c(SyncWaitSite::Other), sw_ms(SyncWaitSite::Other),
                sw_c(SyncWaitSite::BeforeCpWrite), sw_ms(SyncWaitSite::BeforeCpWrite),
                ff_c(0), ff_c(1), ff_c(2), ff_c(3),
                static_cast<unsigned long long>(sc));
            front_prof_ready_.valid = false;
        }
        cp_prof_ready_.valid = false;
        {
            static constexpr std::array<const char*, 5> kXSite = {"sync", "dma", "hle", "dl", "bda"};
            std::string xfer_s;
            for (size_t i = 0; i < kXSite.size(); ++i) {
                if (ps.xfer_copy_cnt[i] > 0 || i <= 2) {
                    xfer_s += fmt::format("{}{}={}/{}KB(m={}KB)", xfer_s.empty() ? "" : " ",
                                          kXSite[i], ps.xfer_copy_cnt[i],
                                          ps.xfer_copy_bytes[i] / 1024,
                                          ps.xfer_copy_max[i] / 1024);
                }
            }
            const auto rname = [](size_t r) -> const char* {
                switch (static_cast<Scheduler::FlushReason>(r)) {
                case Scheduler::FlushReason::EndFrame: return "endf";
                case Scheduler::FlushReason::Drain: return "drain";
                case Scheduler::FlushReason::Interval: return "ivl";
                case Scheduler::FlushReason::Writer: return "wr";
                case Scheduler::FlushReason::Readback: return "rb";
                case Scheduler::FlushReason::Wait: return "wait";
                case Scheduler::FlushReason::Finish: return "fin";
                case Scheduler::FlushReason::Present: return "pres";
                default: return "oth";
                }
            };
            std::string wr_s;
            for (const auto& w : perf_wr_flush_) {
                if (w.count == 0) {
                    continue;
                }
                std::string prev_s;
                for (size_t r = 0; r < w.prev_reasons.size(); ++r) {
                    if (w.prev_reasons[r] > 0) {
                        prev_s += fmt::format("{}{}={}", prev_s.empty() ? "" : ",", rname(r),
                                              w.prev_reasons[r]);
                    }
                }
                wr_s += fmt::format("{}{:#x}+{:x}(c={} d={:.1f} cs={:.1f} rp={:.1f} age={:.2f}ms prev[{}])",
                                    wr_s.empty() ? "" : " ", w.addr, w.size, w.count,
                                    static_cast<double>(w.draws_sum) / w.count,
                                    static_cast<double>(w.disp_sum) / w.count,
                                    static_cast<double>(w.rp_sum) / w.count,
                                    to_ms_f(w.age_ticks_sum) / w.count, prev_s);
            }
            perf_wr_flush_ = {};

            const auto& ic = perf_img_clr_;
            std::string rej_s = "0";
            if (ic.miss_9e9b > 0) {
                rej_s = fmt::format(
                    "[sh={} rl={} bd={} gm={} prm={} ni={} sz={} pr={}]",
                    ic.rej_9e9b[1], ic.rej_9e9b[2], ic.rej_9e9b[3], ic.rej_9e9b[4],
                    ic.rej_9e9b[5], ic.rej_9e9b[6], ic.rej_9e9b[7], ic.rej_9e9b[8]);
            }
            std::string c52f_hash_s;
            if (perf_c52f_big_hash_chk_ > 0 || perf_c52f_big_hash_miss_ > 0) {
                c52f_hash_s =
                    fmt::format("(x={}/{})", perf_c52f_big_hash_miss_, perf_c52f_big_hash_chk_);
            }
            std::fprintf(stderr,
                "[Perf] XFER_SRC %s per300f\n"
                "[Perf] WR_FLUSH [%s] per300f\n"
                "[Perf] IMG_CLR d8ef=%llu/%llu 9e9b=%llu+%llu/%llu oth=%llu rej=%s c52f_big=%llu/%llu%s per300f\n",
                xfer_s.c_str(), wr_s.empty() ? "none" : wr_s.c_str(),
                static_cast<unsigned long long>(ic.d8ef_hit),
                static_cast<unsigned long long>(ic.d8ef_miss),
                static_cast<unsigned long long>(ic.hit_9e9b),
                static_cast<unsigned long long>(ic.hit_9e9b_buf),
                static_cast<unsigned long long>(ic.miss_9e9b),
                static_cast<unsigned long long>(ic.hit_other),
                rej_s.c_str(),
                static_cast<unsigned long long>(perf_c52f_big_skip_),
                static_cast<unsigned long long>(perf_c52f_big_calls_),
                c52f_hash_s.c_str());
            perf_img_clr_ = {};
            perf_c52f_big_calls_ = 0;
            perf_c52f_big_skip_ = 0;
            perf_c52f_big_hash_chk_ = 0;
            perf_c52f_big_hash_miss_ = 0;
        }
        prof_armed_ = true;
        std::fflush(stderr);

        // The six opcodes that most often end a register run, ranked rather than a residual.
        std::string brk;
        for (u32 n = 0; n < 6; ++n) {
            u32 top = 0;
            u64 top_count = 0;
            for (u32 op = 0; op < rs.break_opcode.size(); ++op) {
                if (rs.break_opcode[op] > top_count) {
                    top_count = rs.break_opcode[op];
                    top = op;
                }
            }
            if (top_count == 0) {
                break;
            }
            brk += fmt::format("{}0x{:02x}:{}", brk.empty() ? "" : ",", top, top_count);
            rs.break_opcode[top] = 0;
        }
        LOG_INFO(Render,
                 "PACKETS draws={} predicated={} dispatch={} occl={} setpred={} run={} runs={} "
                 "outer={} brk={} per300f",
                 draws, pk.predicated_draws, dispatches, pk.occlusion_events,
                 pk.set_predication, rs.run_packets, rs.runs, rs.outer_packets, brk);
        pk = {};
        rs = {};
    }
    auto& skipcache = Skipcache::Framework::Instance();
    if (skipcache.Active()) {
        static u64 last_report_frame = 0;
        if (frame - last_report_frame >= 300) {
            if (cp_stage_stream_ && !parked_for_telemetry) {
                cp_stage_stream_->SyncAndPark();
                parked_for_telemetry = true;
            }
            last_report_frame = frame;
            EmitSkipcacheTelemetry(skipcache);
        }
    }
    if (vram_log_) {
        static u64 last_vram_frame = 0;
        if (frame - last_vram_frame >= 300) {
            if (cp_stage_stream_ && !parked_for_telemetry) {
                cp_stage_stream_->SyncAndPark();
                parked_for_telemetry = true;
            }
            last_vram_frame = frame;
            EmitVramTelemetry(frame);
        }
    }
    if (parked_for_telemetry) {
        cp_stage_stream_->Unpark();
    }
    pipeline_cache.PublishAsyncPipelines();
    if (pipeline_cache.IsPipelineCacheDirty()) {
        static u64 last_vk_cache_save_frame = 0;
        const bool async_save = EmulatorSettings.IsAsyncPipelineSaveEnabled();
        const u64 min_frames = async_save ? 1800 : 120;
        const u64 min_cooldown = async_save ? 300 : 60;
        const u32 min_pipes = async_save ? 256 : 32;
        const u64 since_last = frame - last_vk_cache_save_frame;
        if (since_last >= min_frames ||
            (since_last >= min_cooldown && pipeline_cache.GetNewPipelinesCount() >= min_pipes)) {
            last_vk_cache_save_frame = frame;
            pipeline_cache.SaveVkPipelineCache(false);
        }
    }
    pipeline_cache.TickShaderProf();
    if (cp_stage_stream_) {
        cp_stage_stream_->BeginPacket(CpStageOp::TickFrame, 0);
        cp_stage_stream_->CommitPacket(true);
        return;
    }
    skipcache.OnSubmit(DebugState.GetFrameNum(), DebugState.IsGuestThreadsPaused());
    buffer_cache.BumpMegaSyncEpoch();
    buffer_cache.TickFrame();
    texture_cache.ProcessDownloadImages();
    texture_cache.RunGarbageCollector();
    runtime.TickFrame();
}

void Rasterizer::FlushAfterComputeDispatch(bool check_interval) {
    if (front_stream_buffer_ && front_stream_buffer_->ShouldFlushForWaiter()) {
        buffer_cache.ConsumePendingReadbackWatchFlush();
        scheduler.Flush(Scheduler::FlushReason::Drain);
    } else if (buffer_cache.ConsumePendingReadbackWatchFlush()) {
        if (perf_log_) [[unlikely]] {
            const auto [taddr, tsz] = buffer_cache.PeekReadbackWatchTarget();
            const auto open = scheduler.PeekOpenSubmitInfo();
            for (auto& w : perf_wr_flush_) {
                if (w.count == 0 || (w.addr == taddr && w.size == tsz)) {
                    if (w.count == 0) {
                        w.addr = taddr;
                        w.size = tsz;
                    }
                    ++w.count;
                    w.draws_sum += open.draws;
                    w.disp_sum += open.disp;
                    w.rp_sum += open.rp;
                    w.age_ticks_sum += open.age_ticks;
                    ++w.prev_reasons[static_cast<size_t>(open.prev_reason)];
                    break;
                }
            }
        }
        // Submit ReadbackWatch compute copies right away so EventWriteEop and subsequent CPU
        // reads observe an already-submitted write_tick and stay on the async readback path.
        scheduler.Flush(Scheduler::FlushReason::Writer);
    } else if (check_interval && flush_draw_interval_ != 0) {
        MaybeIntervalFlush(false);
    }
}

void Rasterizer::OnFence() {
    if (cp_stage_stream_ && !Core::MemoryManager::OnCacheThreadFast()) {
        const bool fprof = front_prof_active_ && Core::MemoryManager::OnGpuThreadFast();
        const u64 ft0 = fprof ? Common::FencedRDTSC() : 0;
        const u64 syn0 = fprof ? front_prof_cur_.syn_ticks : 0;
        const bool has_dlimg = texture_cache.HasPendingDownloads();
        if (cp_async_sync_fence_ &&
            (front_pending_dma_copy_ || front_pending_fence_sync_ || has_dlimg)) {
            if (perf_log_) [[unlikely]] {
                if (front_fence_from_c52f_seq_) {
                    fence_flag_hits_[0].fetch_add(1, std::memory_order_relaxed);
                }
                if (front_fence_from_rbw_) {
                    fence_flag_hits_[1].fetch_add(1, std::memory_order_relaxed);
                }
                if (front_pending_dma_copy_) {
                    fence_flag_hits_[2].fetch_add(1, std::memory_order_relaxed);
                }
                if (has_dlimg) {
                    fence_flag_hits_[3].fetch_add(1, std::memory_order_relaxed);
                }
            }
            const SyncWaitSite site =
                front_fence_from_rbw_
                    ? SyncWaitSite::FenceRbw
                    : (front_fence_from_c52f_seq_
                           ? SyncWaitSite::FenceC52fSeq
                           : (front_pending_dma_copy_ ? SyncWaitSite::FenceDma
                                                      : SyncWaitSite::FenceDlimg));
            RunOnCacheThreadSync([this] {
                buffer_cache.BumpMegaSyncEpoch();
                texture_cache.ProcessDownloadImages();
            }, site);
            front_pending_dma_copy_ = false;
            front_pending_fence_sync_ = false;
            front_fence_from_c52f_seq_ = false;
            front_fence_from_rbw_ = false;
            if (fprof) {
                const u64 dt = Common::FencedRDTSC() - ft0;
                const u64 syn_dt = front_prof_cur_.syn_ticks - syn0;
                front_prof_cur_.fence_ticks += dt > syn_dt ? (dt - syn_dt) : 0;
            }
            return;
        }
        cp_stage_stream_->BeginPacket(CpStageOp::OnFence, 0);
        cp_stage_stream_->CommitPacket(!in_packet_run_);
        if (fprof) {
            front_prof_cur_.fence_ticks += Common::FencedRDTSC() - ft0;
        }
        return;
    }
    // The downloads wait on the GPU, so the guest-copy hold goes first.
    if (texture_cache.HasPendingDownloads()) {
        DropCopyHold(hold_drops_wait_);
    }
    buffer_cache.BumpMegaSyncEpoch();
    texture_cache.ProcessDownloadImages();
}

void Rasterizer::BumpMegaSyncEpoch() {
    if (cp_stage_stream_ && !Core::MemoryManager::OnCacheThreadFast()) {
        cp_stage_stream_->BeginPacket(CpStageOp::BumpMegaSyncEpoch, 0);
        cp_stage_stream_->CommitPacket(false);
        return;
    }
    buffer_cache.BumpMegaSyncEpoch();
}

bool Rasterizer::OcclusionTranslated() const noexcept {
    return EmulatorSettings.IsOcclusionQueriesEnabled();
}

void Rasterizer::OcclusionEvent(VAddr address, u32 pairs) {
    occl_frontend_seq_.fetch_add(1, std::memory_order_release);
    if (cp_stage_stream_ && !Core::MemoryManager::OnCacheThreadFast()) {
        u8* dst = cp_stage_stream_->BeginPacket(CpStageOp::OcclusionEvent,
                                                sizeof(CpOcclusionEventPayload));
        const CpOcclusionEventPayload payload{address, pairs, 0};
        std::memcpy(dst, &payload, sizeof(payload));
        cp_stage_stream_->CommitPacket(!in_packet_run_);
        return;
    }
    scheduler.OcclusionEvent(address, pairs);
}

bool Rasterizer::HasPendingOcclusionEvents() const noexcept {
    return occl_frontend_seq_.load(std::memory_order_acquire) >
               scheduler.CompletedOcclusionEvents() ||
           deferred_eop_queued_.load(std::memory_order_acquire) >
               deferred_eop_done_.load(std::memory_order_acquire);
}

bool Rasterizer::HasUnflushedOcclusionEvents() const noexcept {
    return occl_frontend_seq_.load(std::memory_order_acquire) >
           occl_flushed_seq_.load(std::memory_order_acquire);
}

void Rasterizer::FlushPendingOcclusion(bool wait) {
    const u64 front = occl_frontend_seq_.load(std::memory_order_acquire);
    const bool unflushed = front > occl_flushed_seq_.load(std::memory_order_acquire);
    if (unflushed) {
        occl_flushed_seq_.store(front, std::memory_order_release);
        if (!wait) {
            Flush(Scheduler::FlushReason::Readback);
            return;
        }
    } else if (!wait) {
        return;
    }
    if (wait) {
        if (!unflushed && (cp_stage_stream_ || scheduler.UseAsyncStream())) {
            // Everything up to occl_flushed_seq_ / deferred_eop_queued_ is already queued in
            // FIFO order (with flush_occl=1). Wait only for its GPU completion instead of
            // issuing an extra Flush(Finish) that stalls behind unrelated later work.
            const u64 eop_target = deferred_eop_queued_.load(std::memory_order_acquire);
            if (eop_target > deferred_eop_done_.load(std::memory_order_acquire)) {
                if (cp_stage_stream_ && !Core::MemoryManager::OnCacheThreadFast()) {
                    if (Core::MemoryManager::OnGpuThreadFast()) {
                        DropCopyHoldForStageWait();
                    }
                    cp_stage_stream_->PublishAndWake();
                }
                const u64 w0 = perf_log_ ? Common::FencedRDTSC() : 0;
                {
                    std::unique_lock lk{deferred_eop_mutex_};
                    deferred_eop_cv_.wait(lk, [this, eop_target] {
                        return deferred_eop_done_.load(std::memory_order_acquire) >= eop_target;
                    });
                }
                if (perf_log_) [[unlikely]] {
                    const size_t idx = static_cast<size_t>(SyncWaitSite::Other);
                    sync_wait_cnt_[idx].fetch_add(1, std::memory_order_relaxed);
                    sync_wait_ticks_[idx].fetch_add(Common::FencedRDTSC() - w0,
                                                    std::memory_order_relaxed);
                }
            }
            if (front <= scheduler.CompletedOcclusionEvents()) {
                return;
            }
        }
        Finish();
        scheduler.WaitForOcclusionEvents(scheduler.SubmittedOcclusionEvents());
        const u64 eop_target = deferred_eop_queued_.load(std::memory_order_acquire);
        if (deferred_eop_done_.load(std::memory_order_acquire) < eop_target) {
            std::unique_lock lk{deferred_eop_mutex_};
            deferred_eop_cv_.wait(lk, [this, eop_target] {
                return deferred_eop_done_.load(std::memory_order_acquire) >= eop_target;
            });
        }
    }
}

bool Rasterizer::TryDeferFenceAfterOcclusion(Common::UniqueFunction<void>&& signal_fn) {
    if (cp_stage_stream_ || scheduler.UseAsyncStream()) {
        if (HasUnflushedOcclusionEvents()) {
            FlushPendingOcclusion(true);
        }
        return false;
    }
    const u64 front = occl_frontend_seq_.load(std::memory_order_acquire);
    const bool has_unflushed = front > occl_flushed_seq_.load(std::memory_order_acquire);
    const bool has_pending_occl = front > scheduler.CompletedOcclusionEvents();
    const bool has_deferred_eop = deferred_eop_queued_.load(std::memory_order_acquire) >
                                  deferred_eop_done_.load(std::memory_order_acquire);
    if (!has_unflushed && !has_pending_occl && !has_deferred_eop) {
        return false;
    }
    if (has_unflushed) {
        occl_flushed_seq_.store(front, std::memory_order_release);
        Flush(Scheduler::FlushReason::Readback);
    }
    const u64 target_tick = std::max(scheduler.LastOcclusionSubmitTick(),
                                     last_deferred_eop_tick_.load(std::memory_order_acquire));
    if (target_tick == 0) {
        return false;
    }
    last_deferred_eop_tick_.store(target_tick, std::memory_order_release);
    const u64 seq = deferred_eop_queued_.fetch_add(1, std::memory_order_release) + 1;
    scheduler.DeferPriorityOperationAt(
        target_tick, [this, seq, fn = std::move(signal_fn)]() mutable {
            fn();
            {
                std::scoped_lock lk{deferred_eop_mutex_};
                deferred_eop_done_.store(seq, std::memory_order_release);
            }
            deferred_eop_cv_.notify_all();
        });
    return true;
}

bool Rasterizer::TryDeferFenceWriteAfterOcclusion(void* write_addr, u64 write_data,
                                                  u32 write_bytes, bool signal_irq) {
    if ((cp_stage_stream_ || scheduler.UseAsyncStream()) &&
        !Core::MemoryManager::OnCacheThreadFast()) {
        const u64 front = occl_frontend_seq_.load(std::memory_order_acquire);
        const bool has_unflushed = front > occl_flushed_seq_.load(std::memory_order_acquire);
        const bool has_pending_occl = front > scheduler.CompletedOcclusionEvents();
        const bool has_deferred_eop = deferred_eop_queued_.load(std::memory_order_acquire) >
                                      deferred_eop_done_.load(std::memory_order_acquire);
        if (!has_unflushed && !has_pending_occl && !has_deferred_eop) {
            return false;
        }
        if (has_unflushed) {
            occl_flushed_seq_.store(front, std::memory_order_release);
        }
        const u64 seq = deferred_eop_queued_.fetch_add(1, std::memory_order_release) + 1;
        if (cp_stage_stream_) {
            u8* dst = cp_stage_stream_->BeginPacket(CpStageOp::DeferFenceAfterOcclusion,
                                                    sizeof(CpDeferFencePayload));
            const CpDeferFencePayload payload{
                .seq = seq,
                .write_addr = reinterpret_cast<u64>(write_addr),
                .write_data = write_data,
                .write_bytes = write_bytes,
                .flush_occl = static_cast<u8>(has_unflushed ? 1u : 0u),
                .signal_irq = static_cast<u8>(signal_irq ? 1u : 0u),
                .pad = {},
            };
            std::memcpy(dst, &payload, sizeof(payload));
            cp_stage_stream_->CommitPacket(true);
            return true;
        }
        if (has_unflushed) {
            Flush(Scheduler::FlushReason::Readback);
        }
        scheduler.DeferFenceAfterOcclusion(seq, reinterpret_cast<u64>(write_addr), write_data,
                                           write_bytes, signal_irq);
        return true;
    }
    return TryDeferFenceAfterOcclusion([write_addr, write_data, write_bytes, signal_irq] {
        if (write_bytes != 0) {
            auto* mem = Core::Memory::Instance();
            if (!mem->TryWriteBacking(write_addr, &write_data, write_bytes)) {
                LOG_ERROR(Render_Vulkan, "DeferFenceAfterOcclusion: TryWriteBacking failed at {}",
                          write_addr);
            }
        }
        if (signal_irq) {
            Platform::IrqC::Instance()->Signal(Platform::InterruptId::GfxEop);
        }
    });
}

void Rasterizer::EmitVramTelemetry(u64 frame) {
    const auto bc = buffer_cache.GetVramStats();
    const auto tc = texture_cache.GetVramStats();
    const auto stg = runtime.GetStagingPool().GetVramStats();
    const u64 dev_bytes = instance.GetTrackedDeviceLocalBytes();
    const u64 peak_bytes = instance.GetTrackedDeviceLocalPeakBytes();
    const u64 vma_dev_bytes = instance.GetTrackedVmaDeviceLocalBytes();
    const u64 vma_host_bytes = instance.GetTrackedVmaHostBytes();
    const u64 drv_used_bytes = instance.GetRawDriverMemoryUsage();
    const u64 drv_budget_bytes = instance.GetRawDriverMemoryBudget();
    const u64 sim_bytes = instance.GetSimulatedVramBytes();
    const u64 sim_over = instance.GetSimulatedOomBreaches();
    const auto to_mb = [](u64 bytes) {
        return static_cast<unsigned long long>(bytes / (1024ull * 1024ull));
    };
    std::fprintf(
        stderr,
        "[VRAM] frame=%llu dev=%lluMB(peak=%lluMB vma=%lluMB sparse=%lluMB/%llu sparse_h=%lluMB) "
        "host_vma=%lluMB tex=%lluMB(%llu/%llu imgs gc=%lluMB thr=%llu/%llu/%lluMB frees=%llu) "
        "buf[stream=%lluMB bda=%lluMB fault=%lluMB arb=%lluMB stg_d=%lluMB stg_h=%lluMB] "
        "drv=%llu/%lluMB sim=%lluMB(over=%llu) per300f\n",
        static_cast<unsigned long long>(frame), to_mb(dev_bytes), to_mb(peak_bytes),
        to_mb(vma_dev_bytes), to_mb(bc.sparse_bytes),
        static_cast<unsigned long long>(bc.sparse_allocs), to_mb(bc.sparse_host_bytes),
        to_mb(vma_host_bytes),
        to_mb(tc.live_image_bytes), static_cast<unsigned long long>(tc.live_image_count),
        static_cast<unsigned long long>(tc.slot_count), to_mb(tc.gc_used_memory),
        to_mb(tc.trigger_gc_memory), to_mb(tc.pressure_gc_memory), to_mb(tc.critical_gc_memory),
        static_cast<unsigned long long>(tc.gc_frees), to_mb(bc.stream_bytes), to_mb(bc.bda_bytes),
        to_mb(bc.fault_bytes), to_mb(bc.async_rb_bytes), to_mb(stg.device_local_bytes),
        to_mb(stg.host_bytes), to_mb(drv_used_bytes), to_mb(drv_budget_bytes), to_mb(sim_bytes),
        static_cast<unsigned long long>(sim_over));
}

void Rasterizer::EmitSkipcacheTelemetry(Skipcache::Framework& skipcache) {
    const u64 hz = tsc_hz_;
    const auto ms = [hz](u64 ns) { return hz ? ns * 1000 / hz : 0; };
    if (bindscratch_calls_) {
        LOG_INFO(Render_Skipcache,
                 "[SkipCache] BINDSCRATCH calls={} binds={} bindmax={} infos={} "
                 "infomax={} per300f",
                 bindscratch_calls_, bindscratch_binds_, bindscratch_bindmax_, bindscratch_infos_,
                 bindscratch_infomax_);
        bindscratch_calls_ = bindscratch_binds_ = bindscratch_bindmax_ = 0;
        bindscratch_infos_ = bindscratch_infomax_ = 0;
    }
    {
        const auto rp_extra = scheduler.DrainRenderScopeStats();
        const Scheduler::RenderScopeStats rp{
            perf_rp_.calls + rp_extra.calls,
            perf_rp_.restarts + rp_extra.restarts,
            perf_rp_.interrupted + rp_extra.interrupted,
        };
        perf_rp_ = {};
        if (rp.calls) {
            LOG_INFO(Render_Skipcache, "[SkipCache] RPASS calls={} restarts={} interrupted={} per300f",
                     rp.calls, rp.restarts, rp.interrupted);
        }
    }
    auto& ws_live = scheduler.WaitStats();
    auto ws = perf_ws_;
    for (size_t i = 0; i < ws.size(); ++i) {
        ws[i].count += ws_live[i].count;
        ws[i].ns += ws_live[i].ns;
    }
    ws_live = {};
    perf_ws_ = {};
    LOG_INFO(Render_Skipcache,
             "[SkipCache] WAITS finish={}/{}ms ring={}/{}ms fault={}/{}ms "
             "dlbuf={}/{}ms dlimg={}/{}ms per300f",
             ws[0].count, ms(ws[0].ns), ws[1].count, ms(ws[1].ns), ws[2].count, ms(ws[2].ns),
             ws[3].count, ms(ws[3].ns), ws[4].count, ms(ws[4].ns));
    if (tracker_lock_spin_) {
        const auto tl = VideoCore::RegionLock::Drain();
        LOG_INFO(Render_Skipcache,
                 "[SkipCache] TRKLOCK contended={} spun={} blocked={} rounds_used={} "
                 "per300f",
                 tl.contended, tl.spun, tl.blocked, tl.rounds_used);
    }
    if (flush_draw_interval_ != 0) {
        LOG_INFO(Render_Skipcache, "[SkipCache] IFLUSH count={} per300f", interval_flushes_);
        interval_flushes_ = 0;
    }
    if (ring_drain_flush_draws_ != 0) {
        LOG_INFO(Render_Skipcache,
                 "[SkipCache] DRAINFLUSH fired={} reach={} polls={} busy={} drawsum={} "
                 "drawmax={} per300f",
                 std::exchange(drain_flushes_, u64{0}), std::exchange(drain_reach_, u32{0}),
                 std::exchange(drain_polls_, u64{0}), std::exchange(drain_busy_, u64{0}),
                 std::exchange(drain_draw_sum_, u64{0}), std::exchange(drain_draw_max_, u32{0}));
    }
    if (segment_copy_hold_) {
        LOG_INFO(Render_Skipcache,
                 "[SkipCache] COPYHOLD arms={} covered={} drops_run={} drops_flush={} "
                 "drops_wait={} drops_cmd={} compiles={} per300f",
                 hold_arms_, hold_draws_covered_, hold_drops_run_, hold_drops_flush_,
                 hold_drops_wait_, hold_drops_cmd_, hold_compiles_);
        hold_arms_ = hold_draws_covered_ = hold_drops_run_ = hold_drops_flush_ = hold_drops_wait_ =
            hold_drops_cmd_ = hold_compiles_ = 0;
    }
    if (const auto bw = Core::MemoryManager::DrainBackingWriteStats(); bw.calls) {
        LOG_INFO(Render_Skipcache,
                 "[SkipCache] BACKWRITE calls={} hits={} hitKiB={} missKiB={} multi={} "
                 "per300f",
                 bw.calls, bw.hits, bw.hit_bytes >> 10, bw.miss_bytes >> 10, bw.multi);
    }
    pipeline_cache.DumpColorMaskStats(scheduler.GetDynamicState().DrainColorWriteMaskSkips());
    pipeline_cache.DumpKeyReuseStats();
    pipeline_cache.DumpProgramIdentityStats();
    pipeline_cache.DumpSpecFpStats();
    pipeline_cache.DumpSharpReadStats();
    pipeline_cache.DumpRuntimeInfoMemoStats();
    pipeline_cache.DumpLayoutStats();
    pipeline_cache.DumpHeapPipelineStats();
    pipeline_cache.DumpDescHeapStats();
    if (const auto vm = texture_cache.DrainViewMemoStats(); vm.hits || vm.slow) {
        LOG_INFO(Render_Skipcache, "[SkipCache] VIEWMEMO hits={} slow={} writebacks={} per300f",
                 vm.hits, vm.slow, vm.writebacks);
    }
    if (skipcache.ActiveMode() == Skipcache::Mode::Forced) {
        const auto& fc = skipcache.Counters(Skipcache::CacheId::FindImage);
        if (fc.eligible != findimg_last_.eligible) {
            const auto d = [&](u64 Skipcache::CacheCounters::* f) {
                return fc.*f - findimg_last_.*f;
            };
            LOG_INFO(Render_Skipcache,
                     "[SkipCache] FINDIMG probes={} hits={} cold={} key={} gen={} view={} "
                     "veto={} vfy={}/{}/{} per300f",
                     d(&Skipcache::CacheCounters::eligible), d(&Skipcache::CacheCounters::hits),
                     d(&Skipcache::CacheCounters::miss_cold),
                     d(&Skipcache::CacheCounters::miss_key),
                     fc.miss_gen[Skipcache::LaneTex] - findimg_last_.miss_gen[Skipcache::LaneTex],
                     fc.veto[1] - findimg_last_.veto[1], fc.veto[0] - findimg_last_.veto[0],
                     d(&Skipcache::CacheCounters::verify_clean),
                     d(&Skipcache::CacheCounters::verify_diverged),
                     d(&Skipcache::CacheCounters::verify_aborted));
            findimg_last_ = fc;
        }
        // draw_glue_memo: the glued draws count as probes and hits of the three
        // caches they stood in for, folded once per window so probes= stays equal
        // to draws; shadow mode folds nothing.
        if (glue_mode_ != 0) {
            if (glue_mode_ != 3) {
                for (const auto id :
                     {Skipcache::CacheId::PrepareRt, Skipcache::CacheId::BeginRendering,
                      Skipcache::CacheId::DynState}) {
                    auto& ctr = skipcache.Counters(id);
                    ctr.eligible += glue_hits_;
                    ctr.hits += glue_hits_;
                }
            }
            LOG_INFO(Render_Skipcache,
                     "[SkipCache] GLUE probes={} hits={} entry={} bind={} dyn={} arms={} "
                     "div={} per300f",
                     glue_probes_, glue_hits_, glue_entry_miss_, glue_bind_miss_, glue_dyn_miss_,
                     glue_arms_, glue_div_);
            glue_probes_ = glue_hits_ = glue_entry_miss_ = glue_bind_miss_ = glue_dyn_miss_ =
                glue_arms_ = glue_div_ = 0;
        }
        // The render scope and render target caches are probed on the same draw entry.
        // RTMEMO veto= prints 0 in release: the identity audit behind it is debug-only.
        const auto& bc = skipcache.Counters(Skipcache::CacheId::BeginRendering);
        const auto& rc = skipcache.Counters(Skipcache::CacheId::PrepareRt);
        if (bc.eligible != br_last_.eligible) {
            const auto lane = [&](Skipcache::MissLane l) {
                return bc.miss_gen[l] - br_last_.miss_gen[l];
            };
            u64 vetoes = 0;
            for (size_t i = 0; i < bc.veto.size(); ++i) {
                vetoes += bc.veto[i] - br_last_.veto[i];
            }
            // mem= is the moved-generation probes the attachment words
            // could not re-certify (every one of them with
            // br_mem_fast_state off); memok= the ones they did.
            LOG_INFO(Render_Skipcache,
                     "[SkipCache] BRRT br={}/{} brpop={}/{} key={} reg={} tick={} mem={} "
                     "tex={} idg={} veto={} vdepth={} vcolor={} vfbl={} same={} "
                     "sameopen={} memok={} per300f",
                     bc.eligible - br_last_.eligible, bc.hits - br_last_.hits,
                     bc.populated - br_last_.populated,
                     bc.populate_refused - br_last_.populate_refused,
                     bc.miss_key - br_last_.miss_key, lane(Skipcache::LaneReg),
                     lane(Skipcache::LaneTick), lane(Skipcache::LaneMem), lane(Skipcache::LaneTex),
                     lane(Skipcache::LaneImgDirty), vetoes, br_veto_depth_, br_veto_color_,
                     br_veto_fbl_, br_same_state_, br_same_open_, br_mem_recert_);
            br_last_ = bc;
            br_veto_depth_ = br_veto_color_ = br_veto_fbl_ = br_same_state_ = br_same_open_ =
                br_mem_recert_ = 0;
        }
        if (rc.eligible != rt_last_.eligible) {
            const auto d = [&](u64 Skipcache::CacheCounters::* f) { return rc.*f - rt_last_.*f; };
            LOG_INFO(Render_Skipcache,
                     "[SkipCache] RTMEMO probes={} hits={} cold={} key={} reg={} tex={} "
                     "pipe={} veto={} stampmv={} bits={} gfxmv={} per300f",
                     d(&Skipcache::CacheCounters::eligible), d(&Skipcache::CacheCounters::hits),
                     d(&Skipcache::CacheCounters::miss_cold),
                     d(&Skipcache::CacheCounters::miss_key),
                     rc.miss_gen[Skipcache::LaneReg] - rt_last_.miss_gen[Skipcache::LaneReg],
                     rc.miss_gen[Skipcache::LaneTex] - rt_last_.miss_gen[Skipcache::LaneTex],
                     rc.miss_gen[Skipcache::LanePipe] - rt_last_.miss_gen[Skipcache::LanePipe],
                     rc.veto[0] - rt_last_.veto[0], rt_stamp_moves_, rc.veto[1] - rt_last_.veto[1],
                     rt_gfx_moves_);
            rt_last_ = rc;
            rt_stamp_moves_ = 0;
            rt_gfx_moves_ = 0;
        }
    }
    if (const auto& dc = skipcache.Counters(Skipcache::CacheId::DynState);
        dc.eligible != dynstate_last_.eligible) {
        const auto d = [&](u64 Skipcache::CacheCounters::* f) { return dc.*f - dynstate_last_.*f; };
        const u64 gfx_stamp = liverpool->GetGfxStateStamp();
        const u64 dyn_stamp = liverpool->GetDynStateStamp();
        LOG_INFO(Render_Skipcache,
                 "[SkipCache] DYNSTATE probes={} hits={} reg={} key={} gen={} stamp={} "
                 "dyn={} per300f",
                 d(&Skipcache::CacheCounters::eligible), d(&Skipcache::CacheCounters::hits),
                 dc.miss_gen[Skipcache::LaneReg] - dynstate_last_.miss_gen[Skipcache::LaneReg],
                 d(&Skipcache::CacheCounters::miss_key),
                 dc.miss_gen[Skipcache::LaneTick] + dc.miss_gen[Skipcache::LanePipe] -
                     dynstate_last_.miss_gen[Skipcache::LaneTick] -
                     dynstate_last_.miss_gen[Skipcache::LanePipe],
                 gfx_stamp - gfx_stamp_last_, dyn_stamp - dyn_stamp_last_);
        dynstate_last_ = dc;
        gfx_stamp_last_ = gfx_stamp;
        dyn_stamp_last_ = dyn_stamp;
    }
    if (const auto rf = liverpool->DrainRegFunnelStats(); rf.calls) {
        LOG_INFO(Render_Skipcache,
                 "[SkipCache] REGFUNNEL calls={} classified={} rtclass={} per300f", rf.calls,
                 rf.classified, rf.classified_rt);
    }
    if (bindpf_img_) {
        LOG_INFO(Render_Skipcache, "[SkipCache] BINDPF img={} backing={} per300f", bindpf_img_,
                 bindpf_backing_);
        bindpf_img_ = bindpf_backing_ = 0;
    }
    if (bind_lean_) {
        LOG_INFO(Render_Skipcache, "[SkipCache] BINDLEAN primes={} full={} per300f",
                 bindlean_primes_, bindlean_full_);
        bindlean_primes_ = bindlean_full_ = 0;
    }
    if (bind_write_plan_ != 0) {
        LOG_INFO(Render_Skipcache,
                 "[SkipCache] BINDPLAN binds={} hits={} builds={} dyn={} defer={} "
                 "mismatch={} flat={} per300f",
                 bindplan_binds_, bindplan_hits_, bindplan_builds_, bindplan_dyn_, bindplan_defer_,
                 bindplan_mismatch_, bindplan_flat_);
        bindplan_binds_ = bindplan_hits_ = bindplan_builds_ = bindplan_dyn_ = bindplan_defer_ =
            bindplan_mismatch_ = bindplan_flat_ = 0;
    }
    if (bind_noop_) {
        const auto bn = texture_cache.DrainBindNoopStats();
        LOG_INFO(Render_Skipcache,
                 "[SkipCache] BINDNOOP hits={} slow={} records={} zero={} per300f", bindnoop_hits_,
                 bindnoop_slow_, bn.records, bn.zero);
        bindnoop_hits_ = bindnoop_slow_ = 0;
    }
    if (memo_first_) {
        const auto ts = texture_cache.DrainTsGateStats();
        LOG_INFO(Render_Skipcache, "[SkipCache] TSGATE calls={} rejects={} per300f", ts.calls,
                 ts.rejects);
    }
    if (const auto af = texture_cache.DrainAddrFilterStats(); af.calls) {
        LOG_INFO(Render_Skipcache, "[SkipCache] ADDRFILT calls={} cands={} fast={} walk={} per300f",
                 af.calls, af.cands, af.fast, af.walk);
    }
    if (const auto iu = texture_cache.DrainImageUpdateStats(); iu.fast || iu.relock || iu.full) {
        LOG_INFO(Render_Skipcache, "[SkipCache] IMGUPD fast={} relock={} full={} per300f", iu.fast,
                 iu.relock, iu.full);
    }
    if (const auto lz = texture_cache.DrainLruLazyStats(); lz.enabled) {
        LOG_INFO(Render_Skipcache,
                 "[SkipCache] LRULAZY gcruns={} hard={} visits={} maxvisit={} relinks={} "
                 "frees={} per300f",
                 lz.gc_runs, lz.hard, lz.visits, lz.maxvisit, lz.relinks, lz.frees);
    }
    if (const auto fw = texture_cache.DrainFindImageWayStats(); fw.ways) {
        LOG_INFO(Render_Skipcache,
                 "[SkipCache] FINDIMGWAYS ways={} entries={} hits={}/{}/{}/{} evict={} "
                 "per300f",
                 fw.ways, fw.entries, fw.hits[0], fw.hits[1], fw.hits[2], fw.hits[3], fw.evictions);
    }
    if (const auto fh = texture_cache.DrainFindImageHintStats(); fh.probes) {
        LOG_INFO(Render_Skipcache, "[SkipCache] FINDIMGHINT probes={} hits={} none={} per300f",
                 fh.probes, fh.hits, fh.none);
    }
    if (const auto rv = texture_cache.DrainMemoRangeStats(); rv.enabled) {
        LOG_INFO(Render_Skipcache, "[SkipCache] FINDIMGRV walks={} inval={} bumps={} per300f",
                 rv.walks, rv.inval, rv.bumps);
    }
    if (const auto ss = texture_cache.DrainSamplerStats(); ss.calls) {
        LOG_INFO(Render_Skipcache, "[SkipCache] SAMPLER calls={} slow={} touches={} map={} per300f",
                 ss.calls, ss.slow, ss.touches, ss.map);
    }
    if (const auto dd = skipcache.DrainDescDeltaStats(); dd.probes || dd.heap) {
        // key + gen + cold + veto0 + whole == probes - hits - partial, so
        // whole is defined by that identity rather than counted twice.
        const auto& dc = skipcache.Counters(Skipcache::CacheId::DescDelta);
        const u64 key = dc.miss_key - desc_last_.miss_key;
        const u64 gen = dc.miss_gen[Skipcache::LaneTick] - desc_last_.miss_gen[Skipcache::LaneTick];
        const u64 cold = dc.miss_cold - desc_last_.miss_cold;
        const u64 veto0 = dc.veto[0] - desc_last_.veto[0];
        const u64 misses = dd.probes - dd.hits - dd.partial;
        const u64 whole = misses - std::min<u64>(misses, key + gen + cold + veto0);
        desc_last_ = dc;
        LOG_INFO(Render_Skipcache,
                 "[SkipCache] DESCDELTA probes={} hits={} partial={} descs={} pushed={} "
                 "split={} runs={} key={} gen={} cold={} whole={} heap={} heapdescs={} "
                 "heap32={} heap40={} heap48={} heap64={} heapbig={} heapimg={} "
                 "heapsmp={} flat={} unflat={} extmiss={} per300f",
                 dd.probes, dd.hits, dd.partial, dd.descs, dd.pushed, dd.split, dd.runs, key, gen,
                 cold, whole, dd.heap, dd.heap_descs, dd.heap_hist[0], dd.heap_hist[1],
                 dd.heap_hist[2], dd.heap_hist[3], dd.heap_hist[4], dd.heap_images,
                 dd.heap_samplers, dd.flat, dd.unflat, dd.extmiss);
    }
    if (const auto inv = texture_cache.DrainInvalidateFilterStats(); inv.probes) {
        LOG_INFO(Render_Skipcache, "[SkipCache] IMGFAULT probes={} skips={} unsound={} per300f",
                 inv.probes, inv.skips, inv.unsound);
    }
    if (const auto pc = skipcache.DrainPushConstStats(); pc.probes) {
        LOG_INFO(Render_Skipcache, "[SkipCache] PUSHCONST probes={} hits={} per300f", pc.probes,
                 pc.hits);
    }
    if (pushvp_probes_) {
        LOG_INFO(Render_Skipcache, "[SkipCache] PUSHVP probes={} hits={} bow={} per300f",
                 pushvp_probes_, pushvp_hits_, pushvp_bow_);
        pushvp_probes_ = pushvp_hits_ = pushvp_bow_ = 0;
    }
    if (vinput_calls_) {
        LOG_INFO(Render_Skipcache, "[SkipCache] VINPUT calls={} set={} per300f", vinput_calls_,
                 vinput_sets_);
        vinput_calls_ = vinput_sets_ = 0;
    }
    if (vlayout_calls_) {
        LOG_INFO(Render_Skipcache, "[SkipCache] VLAYOUT calls={} builds={} per300f", vlayout_calls_,
                 vlayout_builds_);
        vlayout_calls_ = vlayout_builds_ = 0;
    }
    const auto fs = buffer_cache.DrainFastPathStats();
    const auto [barrier_adds, barrier_skips] = runtime.DrainBarrierAddStats();
    const u64 stream_skips = runtime.DrainUntrackedSkips();
    if (barrier_adds || fs.resident_checks || stream_skips || fs.sync_peeks) {
        LOG_INFO(Render_Skipcache,
                 "[SkipCache] FASTPATH barrier={}/{} resident={}/{} stream={} sync={}/{} per300f",
                 barrier_skips, barrier_adds, fs.resident_hits, fs.resident_checks, stream_skips,
                 fs.sync_clean, fs.sync_peeks);
    }
    if (auto& lane = VideoCore::StreamCopyLane::Instance(); lane.Enabled()) {
        const auto ls = lane.DrainStats();
        LOG_INFO(Render_Skipcache,
                 "[SkipCache] LANE jobs={} MiB={} unres={} full={} barriers={} "
                 "wait_ms={} mwaits={} woke={} wjobs={}/{}/{}/{} help={} per300f",
                 ls.jobs, ls.bytes >> 20, ls.inline_unresolved, ls.inline_full, ls.barriers,
                 ls.barrier_wait_ns / 1000000, ls.mwaits, ls.mwait_wakes, ls.worker_jobs[0],
                 ls.worker_jobs[1], ls.worker_jobs[2], ls.worker_jobs[3], ls.helper_jobs);
    }
}

// ---- BindingSkip LEARNING probe (observe-only) ---------------------------
// Observe-only: it writes nothing and returns nothing. Would-hit = same
// pipeline, same cmdbuf tick, every stage's pgm_hash and user_data words
// bit-identical (memcmp, never hash).
enum BsVeto : u8 {
    BsVetoPipeline = 0,
    BsVetoTick = 1,
    BsVetoStageCount = 2,
    BsVetoPgmHash = 3,
    BsVetoUserData = 4,
};

// Entered only through the gate at the bind site.
void Rasterizer::BindingSkipProbeBody(const Pipeline* pipeline) {
    using namespace VideoCore::Skipcache;
    auto& sc = Skipcache::Framework::Instance();
    constexpr auto kBS = CacheId::BindingSkipProbe;
    auto& ctr = sc.Counters(kBS);
    ++ctr.eligible;
    auto& p = bs_probe_;
    const u64 tick = scheduler.CurrentTick();
    const auto stages = pipeline->GetStages();

    bool would_hit = false;
    if (!p.valid) {
        ++ctr.miss_cold;
    } else if (p.pipeline != pipeline) {
        ++ctr.veto[BsVetoPipeline];
    } else if (p.tick != tick) {
        ++ctr.veto[BsVetoTick];
    } else {
        would_hit = true;
        u32 idx = 0;
        for (const auto* stage : stages) {
            if (!stage) {
                continue;
            }
            if (idx >= p.num_stages) {
                ++ctr.veto[BsVetoStageCount];
                would_hit = false;
                break;
            }
            auto& snap = p.stages[idx];
            if (snap.pgm_hash != stage->pgm_hash) {
                ++ctr.veto[BsVetoPgmHash];
                would_hit = false;
                break;
            }
            const size_t words = std::min<size_t>(stage->user_data.size(), snap.user_data.size());
            if (std::memcmp(snap.user_data.data(), stage->user_data.data(), words * sizeof(u32)) !=
                0) {
                ++ctr.veto[BsVetoUserData];
                would_hit = false;
                break;
            }
            ++idx;
        }
        if (would_hit && idx != p.num_stages) {
            ++ctr.veto[BsVetoStageCount];
            would_hit = false;
        }
    }
    if (would_hit) {
        ++ctr.hits;
        return;
    }
    // Refresh the observation snapshot (probe-internal state, not a cache).
    p.pipeline = pipeline;
    p.tick = tick;
    p.num_stages = 0;
    for (const auto* stage : stages) {
        if (!stage || p.num_stages >= p.stages.size()) {
            continue;
        }
        auto& snap = p.stages[p.num_stages++];
        snap.pgm_hash = stage->pgm_hash;
        const size_t words = std::min<size_t>(stage->user_data.size(), snap.user_data.size());
        std::memcpy(snap.user_data.data(), stage->user_data.data(), words * sizeof(u32));
        if (words < snap.user_data.size()) {
            std::memset(snap.user_data.data() + words, 0,
                        (snap.user_data.size() - words) * sizeof(u32));
        }
    }
    p.valid = true;
}

bool Rasterizer::BindResources(const Pipeline* pipeline) {
    draw_samples_target_ = false;
    if (pipeline->IsCompute() && TakeComputeShortcut(pipeline)) [[unlikely]] {
        return false;
    }

    if (auto& sc = Skipcache::Framework::Instance();
        sc.Active() && sc.ShouldProbe(Skipcache::CacheId::BindingSkipProbe)) [[unlikely]] {
        BindingSkipProbeBody(pipeline);
    }

    set_writes.clear();
    buffer_info_n_ = 0;
    image_infos.clear();
    // A ready plan stands in for the write list this bind would rebuild; the
    // passes below still fill the info arrays the plan's entries point at.
    auto& plan = pipeline->bind_plan;
    const bool cp_prof = cp_prof_active_;
    const u64 br_t0 = cp_prof ? Common::FencedRDTSC() : 0;
    u64 br_sub_ticks = 0;
    plan_hit_ = bind_write_plan_ == 1 && plan.state == Pipeline::BindWritePlan::Ready;
    plan_rejected_ = false;
    ++bindplan_binds_;
    bindplan_hits_ += plan_hit_;
    if (findimg_hint_) {
        image_hint_cur_ = pipeline->image_memo_hint.data();
        image_hint_end_ = image_hint_cur_ + Pipeline::kImageMemoHints;
    } else {
        image_hint_cur_ = image_hint_end_ = nullptr;
    }

    bool uses_dma = false;

    // Bind resource buffers and textures.
    Shader::Backend::Bindings binding{};
    if (push_vp_memo_) {
        // The four floats depend only on viewport_control and viewports[0], both in the dyn
        // block, so an unmoved stamp lane proves them unchanged. The async-compute queue never
        // flushes the stamp, so a dispatch under a pending viewport write pushes floats only a
        // position-writing stage reads, which compute never is; the next graphics draw rebuilds.
        const u64 stamp =
            dyn_class_stamp_ ? CacheDynStamp() : CacheGfxStamp();
        ++pushvp_probes_;
        if (stamp == vp_push_stamp_) {
            ++pushvp_hits_;
        } else {
            vp_push_stamp_ = stamp;
            RefreshViewportPush();
        }
        // A constant-size clear of the prefix the previous draw wrote; a
        // runtime-length memset would be a library call per draw.
        if (push_bo_hw_ != 0) {
            push_data.buf_offsets = {};
        }
        // Maximal until the stage loop records the real mark, so an escaping
        // throw leaves the next draw clearing everything.
        push_bo_hw_ = Shader::NUM_BUFFERS;
    } else {
        push_data = MakeUserData(CacheRegs());
    }
    const bool fsr3_active = static_cast<bool>(fsr3_pass_);
    const bool fsr3_fg_active = fsr3_active && fsr3_pass_->IsFrameGenEnabled();
    const bool check_fg_hudless =
        fsr3_fg_active && !pipeline->IsCompute() &&
        (!fg_hudless_captured_ || fsr3_pass_->GetTaaApplySeq() != fg_hudless_taa_seq_);
    for (const auto* stage : pipeline->GetStages()) {
        if (!stage) {
            continue;
        }
        const bool observe_fsr3_gfx =
            fsr3_active && !pipeline->IsCompute() &&
            ((stage->pgm_hash == Fsr3::kHashDepthLinearize ||
              stage->pgm_hash == Fsr3::kHashGenLinFloatDepth) ||
             (check_fg_hudless && stage->sw_stage == Shader::SwStage::Fragment));
        const u32 observe_buf_base =
            (observe_fsr3_gfx && active_stage_view_) ? active_stage_view_->stage_buf_base : 0;
        // A stage's buffers and its samplers each collapse into one write; the
        // image loop still emits one per descriptor array.
        const u64 t0 = cp_prof ? Common::FencedRDTSC() : 0;
        BindBuffers(*stage, binding, push_data);
        if (cp_prof) [[unlikely]] {
            const u64 t1 = Common::FencedRDTSC();
            const u64 bb_dt = t1 - t0;
            BindTextures(*stage, binding);
            const u64 bt_dt = Common::FencedRDTSC() - t1;
            cp_prof_cur_.bind_buf_ticks += bb_dt;
            cp_prof_cur_.bind_tex_ticks += bt_dt;
            br_sub_ticks += bb_dt + bt_dt;
        } else {
            BindTextures(*stage, binding);
        }
        if (observe_fsr3_gfx) [[unlikely]] {
            ObserveFsr3GraphicsStage(*stage, observe_buf_base);
        }
        uses_dma |= stage->uses_dma;
    }
    bind_buffer_n_ = buffer_info_n_;
    bind_image_n_ = static_cast<u32>(image_infos.size());
    if (plan_hit_) {
        bind_writes_ = plan.writes.get();
        bind_write_n_ = plan.count;
    } else {
        bind_writes_ = set_writes.data();
        bind_write_n_ = static_cast<u32>(set_writes.size());
        if (bind_write_plan_ != 0 && plan.state == Pipeline::BindWritePlan::Unbuilt) {
            BuildBindWritePlan(pipeline);
        } else if (bind_write_plan_ == 2 && plan.state == Pipeline::BindWritePlan::Ready) {
            // Shadow: the header the delta cache serializes and the one info
            // pointer the type selects; never dstSet or the unused pointer.
            bool same = plan.count == bind_write_n_;
            for (u32 i = 0; same && i < bind_write_n_; ++i) {
                const auto& a = plan.writes[i];
                const auto& b = set_writes.data()[i];
                same = std::memcmp(&a.dstBinding, &b.dstBinding, 16) == 0 &&
                       (a.descriptorType == vk::DescriptorType::eStorageBuffer
                            ? a.pBufferInfo == b.pBufferInfo
                            : a.pImageInfo == b.pImageInfo);
            }
            bindplan_mismatch_ += !same;
        }
    }
    if (push_vp_memo_) {
        push_bo_hw_ = binding.buffer;
        pushvp_bow_ += binding.buffer;
    }

    if (uses_dma) {
        buffer_cache.SynchronizeDmaBuffers();
        const auto dma_stage = pipeline->IsCompute() ? vk::PipelineStageFlagBits2::eComputeShader
                                                     : vk::PipelineStageFlagBits2::eAllGraphics;
        needs_barrier |=
            runtime.BarrierPendingBufferWrites(dma_stage, vk::AccessFlagBits2::eShaderRead);
    }

    if (cp_prof) [[unlikely]] {
        const u64 tot = Common::FencedRDTSC() - br_t0;
        cp_prof_cur_.res_wrap_ticks += tot > br_sub_ticks ? (tot - br_sub_ticks) : 0;
    }
    return true;
}

void Rasterizer::BuildBindWritePlan(const Pipeline* pipeline) {
    // A bind that rejected a T# emitted a default type for it, so its list is
    // not the pipeline's.
    auto& plan = pipeline->bind_plan;
    for (const auto* stage : pipeline->GetStages()) {
        if (!stage) {
            continue;
        }
        for (const auto& image : stage->images) {
            if (image.mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex) {
                plan.state = Pipeline::BindWritePlan::Ineligible;
                ++bindplan_dyn_;
                return;
            }
        }
    }
    if (plan_rejected_) {
        ++bindplan_defer_;
        return;
    }
    const u32 count = static_cast<u32>(set_writes.size());
    plan.writes = std::make_unique<vk::WriteDescriptorSet[]>(count);
    std::copy_n(set_writes.data(), count, plan.writes.get());
    plan.count = count;
    // desc_delta_flat: verify that the writes tile the two info arrays in
    // order with bounded counts; any other shape keeps the write walk.
    if (desc_delta_flat_) {
        u32 bcur = 0;
        u32 icur = 0;
        bool flat = true;
        for (u32 j = 0; j < count && flat; ++j) {
            const auto& w = plan.writes[j];
            const u32 n = w.descriptorCount;
            if (n == 0 || n >= 64) {
                flat = false;
                break;
            }
            switch (w.descriptorType) {
            case vk::DescriptorType::eStorageBuffer:
                flat = w.pBufferInfo == buffer_infos.data() + bcur;
                plan.first_desc[j] = static_cast<u8>(bcur);
                bcur += n;
                break;
            case vk::DescriptorType::eSampledImage:
            case vk::DescriptorType::eStorageImage:
            case vk::DescriptorType::eSampler:
                flat = w.pImageInfo == image_infos.data() + icur;
                plan.first_desc[j] = static_cast<u8>(buffer_info_n_ + icur);
                icur += n;
                break;
            default:
                flat = false;
                break;
            }
        }
        flat = flat && bcur == buffer_info_n_ && icur == image_infos.size() && bcur + icur <= 63;
        if (flat) {
            plan.buffer_base = reinterpret_cast<const u8*>(buffer_infos.data());
            plan.image_base = reinterpret_cast<const u8*>(image_infos.data());
            plan.buffer_descs = bcur;
            plan.image_descs = icur;
            plan.flat = true;
            ++bindplan_flat_;
        }
    }
    plan.state = Pipeline::BindWritePlan::Ready;
    ++bindplan_builds_;
}

// The shortcuts keep their own compute guards: the gate at the bind site
// makes them redundant today, and they protect any future direct caller.
bool Rasterizer::TakeComputeShortcut(const Pipeline* pipeline) {
    return IsComputeImageCopy(pipeline) || IsComputeMetaClear(pipeline) ||
           IsComputeImageClear(pipeline);
}

bool Rasterizer::ReadVertexLayout(const GraphicsPipeline* pipeline,
                                  VertexInputs<AmdGpu::Buffer>& guest_buffers) {
    const auto& regs = liverpool->regs;
    const u32 step0 = regs.vgt_instance_step_rate_0;
    const u32 step1 = regs.vgt_instance_step_rate_1;
    const auto& fetch = pipeline->GetFetchShader();
    const size_t num_attribs = fetch.Empty() ? 0 : fetch.attributes.size();
    bool match = layout_valid_ && step0 == layout_step0_ && step1 == layout_step1_ &&
                 layout_keys_.size() == num_attribs;
    if (!match) {
        layout_keys_.resize(num_attribs);
    }
    bool all_step_none = true;
    if (num_attribs != 0) {
        const auto& vs_info = pipeline->GetStage(Shader::SwStage::Vertex);
        for (size_t idx = 0; idx < num_attribs; ++idx) {
            const auto& attrib = fetch.attributes[idx];
            const auto step_rate = attrib.GetStepRate();
            if (step_rate != Shader::Gcn::VertexAttribute::InstanceIdType::None) {
                all_step_none = false;
            }
            const AmdGpu::Buffer& sharp = guest_buffers.emplace_back(attrib.GetSharp(vs_info));
            const u64 k = (u64{step_rate} << 48) |
                          (u64{static_cast<u32>(sharp.GetDataFmt())} << 40) |
                          (u64{static_cast<u32>(sharp.GetNumberFmt())} << 32) | sharp.GetStride();
            if (match && layout_keys_[idx] != k) {
                match = false;
            }
            if (!match) {
                layout_keys_[idx] = k;
            }
        }
    }
    ++vlayout_calls_;
    if (match) {
        return true;
    }
    ++vlayout_builds_;
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
    layout_attributes_.clear();
    layout_bindings_.clear();
    pipeline->GetVertexInputs(
        layout_attributes_, layout_bindings_, divisors,
        std::span<const AmdGpu::Buffer>{guest_buffers.data(), guest_buffers.size()}, step0, step1);
    layout_step0_ = step0;
    layout_step1_ = step1;
    layout_all_step_none_ = all_step_none;
    layout_valid_ = true;
    vertex_input_from_layout_ = false;
    return false;
}

void Rasterizer::BindVertexBuffers(const GraphicsPipeline* pipeline, u32 auto_vertex_limit) {
    auto& guest_buffers = vtx_guest_buffers_;
    guest_buffers.clear();
    const bool is_dyn = instance.IsVertexInputDynamicState();
    const bool layout_memo = vertex_layout_memo_ && is_dyn;

    const auto bind_dynamic_input = [&](const auto& input_bindings, const auto& input_attributes,
                                        bool from_layout) {
        // Update current vertex inputs, unless this command buffer already holds this layout.
        auto& skipcache = Skipcache::Framework::Instance();
        const u64 tick = scheduler.CurrentTick();
        const u64 foreign_gen = skipcache.ForeignPipelineGen(0);
        ++vinput_calls_;
        const bool active = skipcache.Active();
        const bool same_layout_epoch = from_layout && vertex_input_from_layout_ && active &&
                                       vertex_input_valid_ && vertex_input_tick_ == tick &&
                                       vertex_input_foreign_gen_ == foreign_gen;
        if (!same_layout_epoch &&
            (!active || !vertex_input_valid_ || vertex_input_tick_ != tick ||
             vertex_input_foreign_gen_ != foreign_gen ||
             !std::ranges::equal(input_bindings, vertex_input_bindings_) ||
             !std::ranges::equal(input_attributes, vertex_input_attributes_))) {
            scheduler.SetVertexInput(input_bindings, input_attributes);
            ++vinput_sets_;
            vertex_input_valid_ = active;
            vertex_input_tick_ = tick;
            vertex_input_foreign_gen_ = foreign_gen;
            vertex_input_bindings_.assign(input_bindings.begin(), input_bindings.end());
            vertex_input_attributes_.assign(input_attributes.begin(), input_attributes.end());
        }
        vertex_input_from_layout_ = from_layout && active;
    };

    if (active_stage_view_) {
        if (is_dyn) {
            auto& skipcache = Skipcache::Framework::Instance();
            if (!cache_vtx_input_dirty_ && !active_stage_view_->has_vtx_input &&
                skipcache.Active() && vertex_input_valid_ &&
                vertex_input_tick_ == scheduler.CurrentTick() &&
                vertex_input_foreign_gen_ == skipcache.ForeignPipelineGen(0)) {
                ++vinput_calls_;
                vertex_input_from_layout_ = false;
            } else {
                bind_dynamic_input(cache_vtx_bindings_, cache_vtx_attribs_, false);
                cache_vtx_input_dirty_ = !vertex_input_valid_;
            }
        }
        if (active_stage_view_->num_vtx_guest == 0) {
            return;
        }
        auto& ranges = vtx_ranges_;
        ranges.clear();
        const bool cp_prof = cp_prof_active_;
        const auto* const untracked_buf = runtime.GetUntrackedBuffer();
        std::optional<Core::MemoryManager::GuestCopyScope> vtx_copy_scope;
        const u64 stream_threshold = buffer_cache.GetStreamThreshold();
        const u64 storage_align = instance.StorageMinAlignment();
        for (u32 i = 0; i < active_stage_view_->num_vtx_ranges; ++i) {
            const auto& vr = active_stage_view_->vtx_ranges[i];
            const u64 size = vr.clamped_size;
            if (vr.front_offset != kInvalidFrontOffset && size > 0 &&
                !buffer_cache.IsRegionGpuModified(vr.base_address, size)) {
                ++cache_precopy_hits_;
                if (cp_prof) [[unlikely]] {
                    ++cp_prof_cur_.pre_vtx_cnt;
                    cp_prof_cur_.pre_vtx_bytes += size;
                    if (buffer_cache.IsUploadClean(vr.base_address, size)) {
                        ++cp_prof_cur_.pre_vtx_cln_cnt;
                        cp_prof_cur_.pre_vtx_cln_bytes += size;
                        if (ProbePreCopySeen(vr.base_address, static_cast<u32>(size))) {
                            ++cp_prof_cur_.pre_vtx_rep_cnt;
                            cp_prof_cur_.pre_vtx_rep_bytes += size;
                        }
                    }
                }
                ranges.push_back({vr.base_address, vr.end_address,
                                  active_stage_view_->front_stream_buf, vr.front_offset});
                continue;
            }
            if (vr.front_offset != kInvalidFrontOffset) {
                ++cache_precopy_veto_;
            }
            u64 resolved_size = 0;
            const auto [buffer, offset] = ObtainPreClampedReadOnlyCached(
                vr.base_address, size, stream_threshold, storage_align, vtx_copy_scope,
                resolved_size);
            if (buffer != untracked_buf && !buffer->is_stream_buffer &&
                !runtime.IsReadOnlyBufferCovered(buffer, offset, resolved_size,
                                                 vk::PipelineStageFlagBits2::eAllGraphics)) {
                CpMeasure(cp_prof, cp_prof_cur_.bbuf_acc_ticks, [&] {
                    needs_barrier |= runtime.IsBufferAccessed(
                        buffer, offset, resolved_size, false,
                        vk::PipelineStageFlagBits2::eAllGraphics, kGraphicsBufferReadAccess);
                    bound_buffers.emplace_back(buffer, offset, resolved_size,
                                               vk::AccessFlagBits2::eVertexAttributeRead);
                });
            }
            ranges.push_back({vr.base_address, vr.end_address, buffer, offset});
        }

        auto& host_buffers = vtx_host_buffers_;
        auto& host_offsets = vtx_host_offsets_;
        auto& host_sizes = vtx_host_sizes_;
        auto& host_strides = vtx_host_strides_;
        host_buffers.clear();
        host_offsets.clear();
        if (!is_dyn) {
            host_sizes.clear();
            host_strides.clear();
        }
        size_t last_range = 0;
        for (u32 idx = 0; idx < active_stage_view_->num_vtx_guest; ++idx) {
            const auto& vg = active_stage_view_->vtx_guest[idx];
            const u32 bsize = vg.bsize;
            if (vg.base_address != 0 && bsize > 0) {
                const VtxBufferRange* found = nullptr;
                if (ranges.size() == 1) {
                    found = &ranges[0];
                } else if (vg.base_address >= ranges[last_range].base_address &&
                           vg.base_address < ranges[last_range].end_address) {
                    found = &ranges[last_range];
                } else {
                    for (size_t ri = 0; ri < ranges.size(); ++ri) {
                        if (vg.base_address >= ranges[ri].base_address &&
                            vg.base_address < ranges[ri].end_address) {
                            last_range = ri;
                            found = &ranges[ri];
                            break;
                        }
                    }
                }
                ASSERT(found != nullptr);
                host_buffers.emplace_back(found->buffer->Handle());
                host_offsets.push_back(found->offset + vg.base_address - found->base_address);
            } else {
                host_buffers.emplace_back(VK_NULL_HANDLE);
                host_offsets.push_back(0);
            }
            if (!is_dyn) {
                host_sizes.push_back(bsize);
                host_strides.push_back(vg.stride);
            }
        }

        auto& skipcache = Skipcache::Framework::Instance();
        const u64 tick = scheduler.CurrentTick();
        const u64 foreign_gen = skipcache.ForeignPipelineGen(0);

        bool vbuffer_match = skipcache.Active() && vbuffer_valid_ && vbuffer_tick_ == tick &&
                             vbuffer_foreign_gen_ == foreign_gen &&
                             std::ranges::equal(host_buffers, vbuffer_buffers_) &&
                             std::ranges::equal(host_offsets, vbuffer_offsets_);
        if (vbuffer_match && !is_dyn) {
            vbuffer_match = std::ranges::equal(host_sizes, vbuffer_sizes_) &&
                            std::ranges::equal(host_strides, vbuffer_strides_);
        }

        if (!vbuffer_match) {
            scheduler.BindVertexBuffers(is_dyn, host_buffers, host_offsets, host_sizes,
                                        host_strides);
            vbuffer_valid_ = skipcache.Active();
            vbuffer_tick_ = tick;
            vbuffer_foreign_gen_ = foreign_gen;
            vbuffer_buffers_ = host_buffers;
            vbuffer_offsets_ = host_offsets;
            if (!is_dyn) {
                vbuffer_sizes_ = host_sizes;
                vbuffer_strides_ = host_strides;
            }
        }
        return;
    }

    const auto& regs = liverpool->regs;
    if (layout_memo) {
        ReadVertexLayout(pipeline, guest_buffers);
        bind_dynamic_input(layout_bindings_, layout_attributes_, true);
    } else {
        VertexInputs<vk::VertexInputAttributeDescription2EXT> attributes;
        VertexInputs<vk::VertexInputBindingDescription2EXT> bindings;
        VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
        pipeline->GetVertexInputs(attributes, bindings, divisors, guest_buffers,
                                  regs.vgt_instance_step_rate_0, regs.vgt_instance_step_rate_1);
        if (is_dyn) {
            bind_dynamic_input(bindings, attributes, false);
        }
    }

    // One sharp per fetch attribute, as many as there are bindings.
    if (guest_buffers.empty()) {
        // If there are no bindings, there is nothing further to do.
        return;
    }

    using BufferRange = VtxBufferRange;

    bool can_clamp_auto = auto_vertex_limit > 0;
    if (can_clamp_auto) {
        const auto& fetch = pipeline->GetFetchShader();
        if (fetch.Empty() || fetch.attributes.size() != guest_buffers.size()) {
            can_clamp_auto = false;
        } else if (layout_memo) {
            can_clamp_auto = layout_all_step_none_;
        } else {
            for (const auto& attrib : fetch.attributes) {
                if (attrib.GetStepRate() != Shader::Gcn::VertexAttribute::InstanceIdType::None) {
                    can_clamp_auto = false;
                    break;
                }
            }
        }
    }
    const auto clamped_size = [&](const AmdGpu::Buffer& buffer) -> u32 {
        u32 bsize = buffer.GetSize();
        if (can_clamp_auto && bsize > 0) {
            const u32 stride = buffer.GetStride();
            if (stride > 0) {
                const u32 bpp = AmdGpu::NumBitsPerBlock(buffer.GetDataFmt());
                const u64 elem_bytes = bpp > 0 ? ((u64{bpp} + 7ULL) >> 3) : u64{stride};
                const u64 need = (u64{auto_vertex_limit} - 1ULL) * u64{stride} +
                                 std::max<u64>(elem_bytes, stride);
                if (need < bsize) {
                    bsize = static_cast<u32>(need);
                }
            }
        }
        return bsize;
    };

    // Deduplicate subset intervals inline before sorting/merging in-place.
    auto& ranges = vtx_ranges_;
    auto& attr_sizes = vtx_attr_sizes_;
    ranges.clear();
    attr_sizes.clear();
    for (const auto& buffer : guest_buffers) {
        const u32 bsize = clamped_size(buffer);
        attr_sizes.push_back(bsize);
        if (buffer.base_address == 0 || bsize == 0) {
            continue;
        }
        const VAddr base = buffer.base_address;
        const VAddr end = base + bsize;
        if (!ranges.empty() && ranges.back().base_address <= base &&
            end <= ranges.back().end_address) {
            continue;
        }
        bool covered = false;
        for (const auto& existing : ranges) {
            if (existing.base_address <= base && end <= existing.end_address) {
                covered = true;
                break;
            }
        }
        if (!covered) {
            ranges.emplace_back(base, end);
        }
    }

    if (ranges.size() > 1) {
        for (size_t i = 1; i < ranges.size(); ++i) {
            const auto key = ranges[i];
            size_t j = i;
            while (j > 0 && ranges[j - 1].base_address > key.base_address) {
                ranges[j] = ranges[j - 1];
                --j;
            }
            ranges[j] = key;
        }
        size_t out = 0;
        for (size_t i = 1; i < ranges.size(); ++i) {
            if (ranges[out].end_address < ranges[i].base_address) {
                ranges[++out] = ranges[i];
            } else {
                ranges[out].end_address = std::max(ranges[out].end_address, ranges[i].end_address);
            }
        }
        ranges.resize(out + 1);
    }

    // Map buffers for merged ranges
    const bool cp_prof = cp_prof_active_;
    const auto* const untracked_buf = runtime.GetUntrackedBuffer();
    for (auto& range : ranges) {
        const void* resolved_backing = nullptr;
        const u64 size = CpMeasure(cp_prof, cp_prof_cur_.bbuf_clamp_ticks, [&] {
            return memory->ClampRangeAndResolve(range.base_address, range.GetSize(),
                                                resolved_backing);
        });
        std::tie(range.buffer, range.offset) =
            CpMeasure(cp_prof, cp_prof_cur_.bbuf_obtain_ticks, [&] {
                return buffer_cache.ObtainBufferResolved(range.base_address, size,
                                                         resolved_backing);
            });
        if (range.buffer != untracked_buf && !range.buffer->is_stream_buffer) {
            CpMeasure(cp_prof, cp_prof_cur_.bbuf_acc_ticks, [&] {
                needs_barrier |= runtime.IsBufferAccessed(range.buffer, range.offset, size, false,
                                                          vk::PipelineStageFlagBits2::eAllGraphics,
                                                          kGraphicsBufferReadAccess);
                bound_buffers.emplace_back(range.buffer, range.offset, size,
                                           vk::AccessFlagBits2::eVertexAttributeRead);
            });
        }
    }

    // Bind vertex buffers
    auto& host_buffers = vtx_host_buffers_;
    auto& host_offsets = vtx_host_offsets_;
    auto& host_sizes = vtx_host_sizes_;
    auto& host_strides = vtx_host_strides_;
    host_buffers.clear();
    host_offsets.clear();
    if (!is_dyn) {
        host_sizes.clear();
        host_strides.clear();
    }
    size_t last_range = 0;
    for (size_t idx = 0; idx < guest_buffers.size(); ++idx) {
        const auto& buffer = guest_buffers[idx];
        const u32 bsize = attr_sizes[idx];
        if (buffer.base_address != 0 && bsize > 0) {
            const BufferRange* found = nullptr;
            if (ranges.size() == 1) {
                found = &ranges[0];
            } else {
                if (buffer.base_address >= ranges[last_range].base_address &&
                    buffer.base_address < ranges[last_range].end_address) {
                    found = &ranges[last_range];
                } else {
                    for (size_t idx = 0; idx < ranges.size(); ++idx) {
                        if (buffer.base_address >= ranges[idx].base_address &&
                            buffer.base_address < ranges[idx].end_address) {
                            last_range = idx;
                            found = &ranges[idx];
                            break;
                        }
                    }
                }
            }
            ASSERT(found != nullptr);
            host_buffers.emplace_back(found->buffer->Handle());
            host_offsets.push_back(found->offset + buffer.base_address - found->base_address);
        } else {
            host_buffers.emplace_back(VK_NULL_HANDLE);
            host_offsets.push_back(0);
        }
        if (!is_dyn) {
            host_sizes.push_back(bsize);
            host_strides.push_back(buffer.GetStride());
        }
    }

    auto& skipcache = Skipcache::Framework::Instance();
    const u64 tick = scheduler.CurrentTick();
    const u64 foreign_gen = skipcache.ForeignPipelineGen(0);

    bool vbuffer_match = skipcache.Active() && vbuffer_valid_ && vbuffer_tick_ == tick &&
                         vbuffer_foreign_gen_ == foreign_gen &&
                         std::ranges::equal(host_buffers, vbuffer_buffers_) &&
                         std::ranges::equal(host_offsets, vbuffer_offsets_);
    if (vbuffer_match && !is_dyn) {
        vbuffer_match = std::ranges::equal(host_sizes, vbuffer_sizes_) &&
                        std::ranges::equal(host_strides, vbuffer_strides_);
    }

    if (!vbuffer_match) {
        scheduler.BindVertexBuffers(is_dyn, host_buffers, host_offsets, host_sizes, host_strides);
        vbuffer_valid_ = skipcache.Active();
        vbuffer_tick_ = tick;
        vbuffer_foreign_gen_ = foreign_gen;
        vbuffer_buffers_ = host_buffers;
        vbuffer_offsets_ = host_offsets;
        if (!is_dyn) {
            vbuffer_sizes_ = host_sizes;
            vbuffer_strides_ = host_strides;
        }
    }
}

void Rasterizer::BindIndexBuffer(u32 index_offset, bool is_indirect) {
    const auto& regs = CacheRegs();
    AmdGpu::IndexBufferType idx_type_reg = regs.index_buffer_type;
    VAddr base_address = regs.index_base_address.Address<VAddr>();
    u32 max_index_size = regs.max_index_size;
    u32 num_indices_reg = regs.num_indices;
    if (active_stage_view_) {
        if (!is_indirect && active_stage_view_->draw_payload) {
            const auto& p = *active_stage_view_->draw_payload;
            idx_type_reg = std::bit_cast<AmdGpu::IndexBufferType>(p.index_buffer_type_raw);
            base_address = p.index_base_address;
            max_index_size = p.max_index_size;
            num_indices_reg = p.num_indices_reg;
        } else if (is_indirect && active_stage_view_->draw_indir_payload) {
            const auto& p = *active_stage_view_->draw_indir_payload;
            idx_type_reg = std::bit_cast<AmdGpu::IndexBufferType>(p.index_buffer_type_raw);
            base_address = p.index_base_address;
            max_index_size = p.max_index_size;
            num_indices_reg = p.num_indices_reg;
        }
    }

    // Figure out index type and size.
    const bool is_index16 = idx_type_reg.index_type == AmdGpu::IndexType::Index16;
    const vk::IndexType index_type = is_index16 ? vk::IndexType::eUint16 : vk::IndexType::eUint32;
    const u32 index_size = is_index16 ? sizeof(u16) : sizeof(u32);
    const VAddr index_address = base_address + u64(index_offset) * index_size;

    // Bind index buffer.
    const bool cp_prof = cp_prof_active_;
    vk::Buffer index_buffer{};
    u64 buffer_offset{};
    u32 index_buffer_size{};
    if (active_stage_view_ && !is_indirect && active_stage_view_->draw_payload) {
        const auto& p = *active_stage_view_->draw_payload;
        index_buffer_size = p.index_clamped_size;
        if (index_buffer_size != 0) {
            if (p.index_front_offset != kInvalidFrontOffset &&
                !buffer_cache.IsRegionGpuModified(p.index_clamped_address, index_buffer_size)) {
                ++cache_precopy_hits_;
                if (cp_prof) [[unlikely]] {
                    ++cp_prof_cur_.pre_idx_cnt;
                    cp_prof_cur_.pre_idx_bytes += index_buffer_size;
                    if (buffer_cache.IsUploadClean(p.index_clamped_address, index_buffer_size)) {
                        ++cp_prof_cur_.pre_idx_cln_cnt;
                        cp_prof_cur_.pre_idx_cln_bytes += index_buffer_size;
                        if (ProbePreCopySeen(p.index_clamped_address, index_buffer_size)) {
                            ++cp_prof_cur_.pre_idx_rep_cnt;
                            cp_prof_cur_.pre_idx_rep_bytes += index_buffer_size;
                        }
                    }
                }
                index_buffer = active_stage_view_->front_stream_buf->Handle();
                buffer_offset = p.index_front_offset;
            } else {
                if (p.index_front_offset != kInvalidFrontOffset) {
                    ++cache_precopy_veto_;
                }
                std::optional<Core::MemoryManager::GuestCopyScope> idx_copy_scope;
                u64 resolved_size = 0;
                const auto [buffer, offset] = ObtainPreClampedReadOnlyCached(
                    p.index_clamped_address, index_buffer_size, buffer_cache.GetStreamThreshold(),
                    instance.StorageMinAlignment(), idx_copy_scope, resolved_size);
                index_buffer_size = static_cast<u32>(resolved_size);
                if (buffer != runtime.GetUntrackedBuffer() && !buffer->is_stream_buffer) {
                    CpMeasure(cp_prof, cp_prof_cur_.bbuf_acc_ticks, [&] {
                        needs_barrier |= runtime.IsBufferAccessed(
                            buffer, offset, index_buffer_size, false,
                            vk::PipelineStageFlagBits2::eAllGraphics, kGraphicsBufferReadAccess);
                        bound_buffers.emplace_back(buffer, offset, index_buffer_size,
                                                   vk::AccessFlagBits2::eIndexRead);
                    });
                }
                index_buffer = buffer->Handle();
                buffer_offset = offset;
            }
        } else if (!instance.IsMaintenance6Supported()) {
            const auto* null_buffer = buffer_cache.GetNullIndexBuffer();
            index_buffer_size = static_cast<u32>(null_buffer->SizeBytes());
            needs_barrier |= runtime.IsBufferAccessed(null_buffer, 0, index_buffer_size, false,
                                                      vk::PipelineStageFlagBits2::eAllGraphics,
                                                      kGraphicsBufferReadAccess);
            bound_buffers.emplace_back(null_buffer, 0, index_buffer_size,
                                       vk::AccessFlagBits2::eIndexRead);
            index_buffer = null_buffer->Handle();
        }
    } else {
        const u32 num_indices =
            is_indirect ? max_index_size : std::min(num_indices_reg, max_index_size);
        const u64 requested_size = u64(num_indices) * index_size;
        const void* resolved_backing = nullptr;
        const u64 mapped_size =
            base_address != 0
                ? CpMeasure(cp_prof, cp_prof_cur_.bbuf_clamp_ticks, [&] {
                      return memory->ClampRangeAndResolve(index_address, requested_size,
                                                          resolved_backing);
                  })
                : 0;
        index_buffer_size = static_cast<u32>(Common::AlignDown(mapped_size, index_size));
        if (index_buffer_size != 0) {
            const auto [buffer, offset] = CpMeasure(cp_prof, cp_prof_cur_.bbuf_obtain_ticks, [&] {
                return buffer_cache.ObtainBufferResolved(index_address, index_buffer_size,
                                                         resolved_backing);
            });
            if (buffer != runtime.GetUntrackedBuffer() && !buffer->is_stream_buffer) {
                CpMeasure(cp_prof, cp_prof_cur_.bbuf_acc_ticks, [&] {
                    needs_barrier |= runtime.IsBufferAccessed(
                        buffer, offset, index_buffer_size, false,
                        vk::PipelineStageFlagBits2::eAllGraphics, kGraphicsBufferReadAccess);
                    bound_buffers.emplace_back(buffer, offset, index_buffer_size,
                                               vk::AccessFlagBits2::eIndexRead);
                });
            }
            index_buffer = buffer->Handle();
            buffer_offset = offset;
        } else if (!instance.IsMaintenance6Supported()) {
            const auto* null_buffer = buffer_cache.GetNullIndexBuffer();
            index_buffer_size = static_cast<u32>(null_buffer->SizeBytes());
            needs_barrier |= runtime.IsBufferAccessed(null_buffer, 0, index_buffer_size, false,
                                                      vk::PipelineStageFlagBits2::eAllGraphics,
                                                      kGraphicsBufferReadAccess);
            bound_buffers.emplace_back(null_buffer, 0, index_buffer_size,
                                       vk::AccessFlagBits2::eIndexRead);
            index_buffer = null_buffer->Handle();
        }
    }

    auto& skipcache = Skipcache::Framework::Instance();
    const u64 tick = scheduler.CurrentTick();
    const u64 foreign_gen = skipcache.ForeignPipelineGen(0);

    const bool ibuffer_match = skipcache.Active() && ibuffer_valid_ && ibuffer_tick_ == tick &&
                               ibuffer_foreign_gen_ == foreign_gen &&
                               ibuffer_buffer_ == index_buffer &&
                               ibuffer_offset_ == buffer_offset &&
                               ibuffer_size_ == index_buffer_size &&
                               ibuffer_type_ == index_type;

    if (!ibuffer_match) {
        scheduler.BindIndexBuffer(instance.IsMaintenance5Supported(), index_buffer, buffer_offset,
                                  index_buffer_size, index_type);
        ibuffer_valid_ = skipcache.Active();
        ibuffer_tick_ = tick;
        ibuffer_foreign_gen_ = foreign_gen;
        ibuffer_buffer_ = index_buffer;
        ibuffer_offset_ = buffer_offset;
        ibuffer_size_ = index_buffer_size;
        ibuffer_type_ = index_type;
    }
}

void Rasterizer::ResetBindings(bool is_compute) {
    const bool cp_prof = cp_prof_active_;
    const u64 t0 = cp_prof ? Common::FencedRDTSC() : 0;
    for (auto& image_id : bound_images) {
        texture_cache.GetImage(image_id).binding = {};
    }
    for (const auto& [buffer, offset, size, atomic_tag, src_access] : bound_buffers) {
        const auto dst_stage = is_compute ? vk::PipelineStageFlagBits2::eComputeShader
                                          : vk::PipelineStageFlagBits2::eAllGraphics;
        runtime.AccessBuffer(buffer, offset, size, dst_stage, src_access, atomic_tag);
    }
    bound_images.clear();
    bound_buffers.clear();
    needs_barrier = false;
    if (cp_prof) [[unlikely]] {
        cp_prof_cur_.reset_ticks += Common::FencedRDTSC() - t0;
    }
}

bool Rasterizer::IsComputeMetaClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Most of the time when a metadata is updated with a shader it gets cleared. It means
    // we can skip the whole dispatch and update the tracked state instead. Also, it is not
    // intended to be consumed and in such rare cases (e.g. HTile introspection, CRAA) we
    // will need its full emulation anyways.
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);

    // Assume if a shader reads metadata, it is a copy shader.
    for (u32 i = 0; i < info.buffers.size(); ++i) {
        const auto& desc = info.buffers[i];
        const VAddr address = GetStageBufferSharp(info, i).base_address;
        if (!desc.IsSpecial() && !desc.is_written && texture_cache.IsMeta(address)) {
            return false;
        }
    }

    // Metadata surfaces are tiled and thus need address calculation to be written properly.
    // If a shader wants to encode HTILE, for example, from a depth image it will have to compute
    // proper tile address from dispatch invocation id. This address calculation contains an xor
    // operation so use it as a heuristic for metadata writes that are probably not clears.
    if (!info.has_bitwise_xor) {
        // Assume if a shader writes metadata without address calculation, it is a clear shader.
        for (u32 i = 0; i < info.buffers.size(); ++i) {
            const auto& desc = info.buffers[i];
            const VAddr address = GetStageBufferSharp(info, i).base_address;
            if (!desc.IsSpecial() && desc.is_written && texture_cache.ClearMeta(address)) {
                // Assume all slices were updates
                LOG_TRACE(Render_Vulkan, "Metadata update skipped");
                return true;
            }
        }
    }
    return false;
}

bool Rasterizer::IsComputeImageCopy(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers
    const auto& cs_pgm = ActiveCsRegs();
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() < 2 || info.buffers.size() > 3 ||
        !info.images.empty()) {
        return false;
    }

    // Those 2 buffers must both be formatted. One must be source and another destination.
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (!desc0.is_formatted || !desc1.is_formatted || desc0.is_written == desc1.is_written) {
        return false;
    }
    if (info.buffers.size() == 3 && info.buffers[2].buffer_type != Shader::BufferType::Flatbuf) {
        return false;
    }

    // Buffers must have the same size and each thread of the dispatch must copy 1 dword of data
    const AmdGpu::Buffer buf0 = GetStageBufferSharp(info, 0);
    const AmdGpu::Buffer buf1 = GetStageBufferSharp(info, 1);
    if (buf0.GetSize() != buf1.GetSize() || cs_pgm.dim_x != (buf0.GetSize() / 256)) {
        return false;
    }

    // Find images the buffer alias
    const auto image0_id = texture_cache.FindImageFromRange(buf0.base_address, buf0.GetSize());
    if (!image0_id) {
        return false;
    }
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);
    if (!image1_id) {
        return false;
    }

    // Image copy must be valid
    VideoCore::Image& image0 = texture_cache.GetImage(image0_id);
    VideoCore::Image& image1 = texture_cache.GetImage(image1_id);
    if (image0.info.guest_size != image1.info.guest_size ||
        image0.info.pitch != image1.info.pitch || image0.info.guest_size != buf0.GetSize() ||
        image0.info.num_bits != image1.info.num_bits) {
        return false;
    }

    // Perform image copy
    VideoCore::Image& src_image = desc0.is_written ? image1 : image0;
    VideoCore::Image& dst_image = desc0.is_written ? image0 : image1;
    runtime.CopyColorAndDepth(&src_image, &dst_image);
    buffer_cache.InvalidateC52fDedupRange(dst_image.info.ResidentAddress(),
                                          dst_image.info.ResidentSize());
    return true;
}

static bool FillBitsToClearColor(vk::Format fmt, u32 bits, vk::ClearColorValue& out) noexcept {
    if (bits == 0) {
        out = vk::ClearColorValue{};
        return true;
    }
    const auto all_bytes_equal = [](u32 v) noexcept {
        const u32 b = v & 0xFFu;
        return v == (b * 0x01010101u);
    };
    const auto halves_equal = [](u32 v) noexcept { return (v & 0xFFFFu) == (v >> 16); };
    const auto set_f = [&out](float r, float g, float b, float a) noexcept {
        out.float32[0] = r;
        out.float32[1] = g;
        out.float32[2] = b;
        out.float32[3] = a;
        return true;
    };
    const auto set_u = [&out](u32 r, u32 g, u32 b, u32 a) noexcept {
        out.uint32[0] = r;
        out.uint32[1] = g;
        out.uint32[2] = b;
        out.uint32[3] = a;
        return true;
    };
    const auto set_i = [&out](s32 r, s32 g, s32 b, s32 a) noexcept {
        out.int32[0] = r;
        out.int32[1] = g;
        out.int32[2] = b;
        out.int32[3] = a;
        return true;
    };

    switch (fmt) {
    case vk::Format::eR8Unorm:
        if (!all_bytes_equal(bits)) {
            return false;
        }
        return set_f(NumberUtils::U8ToUnorm(static_cast<u8>(bits & 0xFFu)), 0.0f, 0.0f, 1.0f);
    case vk::Format::eR8Snorm:
        if (!all_bytes_equal(bits)) {
            return false;
        }
        return set_f(NumberUtils::S8ToSnorm(static_cast<s8>(bits & 0xFFu)), 0.0f, 0.0f, 1.0f);
    case vk::Format::eR8Uint:
        if (!all_bytes_equal(bits)) {
            return false;
        }
        return set_u(bits & 0xFFu, 0u, 0u, 1u);
    case vk::Format::eR8Sint:
        if (!all_bytes_equal(bits)) {
            return false;
        }
        return set_i(static_cast<s32>(static_cast<s8>(bits & 0xFFu)), 0, 0, 1);
    case vk::Format::eR8G8Unorm:
        if (!halves_equal(bits)) {
            return false;
        }
        return set_f(NumberUtils::U8ToUnorm(static_cast<u8>(bits & 0xFFu)),
                     NumberUtils::U8ToUnorm(static_cast<u8>((bits >> 8) & 0xFFu)), 0.0f, 1.0f);
    case vk::Format::eR16Unorm:
        if (!halves_equal(bits)) {
            return false;
        }
        return set_f(NumberUtils::U16ToUnorm(static_cast<u16>(bits & 0xFFFFu)), 0.0f, 0.0f, 1.0f);
    case vk::Format::eR16Sfloat:
        if (!halves_equal(bits) || (bits & 0x7C00u) == 0x7C00u) {
            return false;
        }
        return set_f(NumberUtils::Uf16ToF32(static_cast<u16>(bits & 0xFFFFu)), 0.0f, 0.0f, 1.0f);
    case vk::Format::eR8G8B8A8Unorm:
        return set_f(NumberUtils::U8ToUnorm(static_cast<u8>(bits & 0xFFu)),
                     NumberUtils::U8ToUnorm(static_cast<u8>((bits >> 8) & 0xFFu)),
                     NumberUtils::U8ToUnorm(static_cast<u8>((bits >> 16) & 0xFFu)),
                     NumberUtils::U8ToUnorm(static_cast<u8>(bits >> 24)));
    case vk::Format::eB8G8R8A8Unorm:
        return set_f(NumberUtils::U8ToUnorm(static_cast<u8>((bits >> 16) & 0xFFu)),
                     NumberUtils::U8ToUnorm(static_cast<u8>((bits >> 8) & 0xFFu)),
                     NumberUtils::U8ToUnorm(static_cast<u8>(bits & 0xFFu)),
                     NumberUtils::U8ToUnorm(static_cast<u8>(bits >> 24)));
    case vk::Format::eB10G11R11UfloatPack32: {
        const u16 r = static_cast<u16>(bits & 0x7FFu);
        const u16 g = static_cast<u16>((bits >> 11) & 0x7FFu);
        const u16 b = static_cast<u16>((bits >> 22) & 0x3FFu);
        if ((r & 0x7C0u) == 0x7C0u || (g & 0x7C0u) == 0x7C0u || (b & 0x3E0u) == 0x3E0u) {
            return false;
        }
        return set_f(NumberUtils::Uf11ToF32(r), NumberUtils::Uf11ToF32(g),
                     NumberUtils::Uf10ToF32(b), 1.0f);
    }
    case vk::Format::eA2B10G10R10UnormPack32:
        return set_f(NumberUtils::U10ToUnorm(static_cast<u16>(bits & 0x3FFu)),
                     NumberUtils::U10ToUnorm(static_cast<u16>((bits >> 10) & 0x3FFu)),
                     NumberUtils::U10ToUnorm(static_cast<u16>((bits >> 20) & 0x3FFu)),
                     NumberUtils::U2ToUnorm(static_cast<u8>(bits >> 30)));
    case vk::Format::eR16G16Unorm:
        return set_f(NumberUtils::U16ToUnorm(static_cast<u16>(bits & 0xFFFFu)),
                     NumberUtils::U16ToUnorm(static_cast<u16>(bits >> 16)), 0.0f, 1.0f);
    case vk::Format::eR16G16Sfloat: {
        const u16 r = static_cast<u16>(bits & 0xFFFFu);
        const u16 g = static_cast<u16>(bits >> 16);
        if ((r & 0x7C00u) == 0x7C00u || (g & 0x7C00u) == 0x7C00u) {
            return false;
        }
        return set_f(NumberUtils::Uf16ToF32(r), NumberUtils::Uf16ToF32(g), 0.0f, 1.0f);
    }
    case vk::Format::eR32Uint:
        return set_u(bits, 0u, 0u, 1u);
    case vk::Format::eR32Sint:
        return set_i(static_cast<s32>(bits), 0, 0, 1);
    case vk::Format::eR32Sfloat:
        if ((bits & 0x7F800000u) == 0x7F800000u) {
            return false;
        }
        return set_f(std::bit_cast<float>(bits), 0.0f, 0.0f, 1.0f);
    default:
        return false;
    }
}

static bool PatternToClearColor(vk::Format fmt, std::span<const u32> pattern,
                                vk::ClearColorValue& out) noexcept {
    if (pattern.empty()) {
        return false;
    }
    const auto all_eq = [&](size_t n) {
        for (size_t i = 1; i < n; ++i) {
            if (pattern[i] != pattern[0]) {
                return false;
            }
        }
        return true;
    };
    const auto set_f = [&](float r, float g, float b, float a) {
        out.setFloat32({r, g, b, a});
        return true;
    };
    const auto set_u = [&](u32 r, u32 g, u32 b, u32 a) {
        out.setUint32({r, g, b, a});
        return true;
    };
    const auto set_i = [&](s32 r, s32 g, s32 b, s32 a) {
        out.setInt32({r, g, b, a});
        return true;
    };
    // Period-2 (8-byte) pixel formats: pattern must repeat every 2 dwords.
    const bool has_p2 = (pattern.size() == 1) ||
                        (pattern.size() == 2) ||
                        (pattern.size() == 4 && pattern[2] == pattern[0] &&
                         pattern[3] == pattern[1]);
    // Period-4 (16-byte) pixel formats: pattern must have 1 (broadcast), 2 (RG==BA), or 4 dwords.
    const u32 p0 = pattern[0];
    const u32 p1 = pattern.size() >= 2 ? pattern[1] : p0;
    const u32 p2 = pattern.size() >= 4 ? pattern[2] : p0;
    const u32 p3 = pattern.size() >= 4 ? pattern[3] : p1;
    switch (fmt) {
    case vk::Format::eR16G16B16A16Sfloat: {
        if (!has_p2) {
            return false;
        }
        const u16 r = static_cast<u16>(p0 & 0xFFFFu);
        const u16 g = static_cast<u16>(p0 >> 16);
        const u16 b = static_cast<u16>(p1 & 0xFFFFu);
        const u16 a = static_cast<u16>(p1 >> 16);
        if ((r & 0x7C00u) == 0x7C00u || (g & 0x7C00u) == 0x7C00u ||
            (b & 0x7C00u) == 0x7C00u || (a & 0x7C00u) == 0x7C00u) {
            return false;
        }
        return set_f(NumberUtils::Uf16ToF32(r), NumberUtils::Uf16ToF32(g),
                     NumberUtils::Uf16ToF32(b), NumberUtils::Uf16ToF32(a));
    }
    case vk::Format::eR16G16B16A16Unorm:
        if (!has_p2) {
            return false;
        }
        return set_f(NumberUtils::U16ToUnorm(static_cast<u16>(p0 & 0xFFFFu)),
                     NumberUtils::U16ToUnorm(static_cast<u16>(p0 >> 16)),
                     NumberUtils::U16ToUnorm(static_cast<u16>(p1 & 0xFFFFu)),
                     NumberUtils::U16ToUnorm(static_cast<u16>(p1 >> 16)));
    case vk::Format::eR16G16B16A16Uint:
        if (!has_p2) {
            return false;
        }
        return set_u(p0 & 0xFFFFu, p0 >> 16, p1 & 0xFFFFu, p1 >> 16);
    case vk::Format::eR16G16B16A16Sint:
        if (!has_p2) {
            return false;
        }
        return set_i(static_cast<s16>(p0 & 0xFFFFu), static_cast<s16>(p0 >> 16),
                     static_cast<s16>(p1 & 0xFFFFu), static_cast<s16>(p1 >> 16));
    case vk::Format::eR32G32Sfloat:
        if (!has_p2 || (p0 & 0x7F800000u) == 0x7F800000u || (p1 & 0x7F800000u) == 0x7F800000u) {
            return false;
        }
        return set_f(std::bit_cast<float>(p0), std::bit_cast<float>(p1), 0.0f, 1.0f);
    case vk::Format::eR32G32Uint:
        return has_p2 && set_u(p0, p1, 0u, 1u);
    case vk::Format::eR32G32Sint:
        return has_p2 && set_i(static_cast<s32>(p0), static_cast<s32>(p1), 0, 1);
    case vk::Format::eR32G32B32A32Sfloat:
        if (pattern.size() == 3 || (p0 & 0x7F800000u) == 0x7F800000u ||
            (p1 & 0x7F800000u) == 0x7F800000u || (p2 & 0x7F800000u) == 0x7F800000u ||
            (p3 & 0x7F800000u) == 0x7F800000u) {
            return false;
        }
        return set_f(std::bit_cast<float>(p0), std::bit_cast<float>(p1),
                     std::bit_cast<float>(p2), std::bit_cast<float>(p3));
    case vk::Format::eR32G32B32A32Uint:
        return pattern.size() != 3 && set_u(p0, p1, p2, p3);
    case vk::Format::eR32G32B32A32Sint:
        return pattern.size() != 3 && set_i(static_cast<s32>(p0), static_cast<s32>(p1),
                                            static_cast<s32>(p2), static_cast<s32>(p3));
    default:
        return all_eq(pattern.size()) && FillBitsToClearColor(fmt, p0, out);
    }
}

bool Rasterizer::TryClearImagePatternHLE(VAddr dst_addr, u64 write_bytes,
                                         std::span<const u32> pattern, u8* out_rej) {
    if (dst_addr == 0 || write_bytes == 0 || pattern.empty()) {
        if (out_rej) {
            *out_rej = 3;
        }
        return false;
    }
    const auto image_id = texture_cache.FindImageFromRange(dst_addr, write_bytes, false);
    if (!image_id) {
        if (out_rej) {
            *out_rej = 6;
        }
        return false;
    }
    VideoCore::Image& image = texture_cache.GetImage(image_id);
    if (image.info.guest_address != dst_addr || image.info.guest_size != write_bytes) {
        if (out_rej) {
            *out_rej = 7;
        }
        return false;
    }
    if (image.info.pixel_format == vk::Format::eUndefined || !image.backing ||
        image.info.props.is_depth || image.info.props.is_block ||
        image.info.num_samples != 1 || image.backing_num_samples != 1) {
        if (out_rej) {
            *out_rej = 8;
        }
        return false;
    }
    vk::ClearValue clear_value{};
    if (!PatternToClearColor(image.info.pixel_format, pattern, clear_value.color)) {
        if (out_rej) {
            *out_rej = 8;
        }
        return false;
    }
    // Re-arm page write tracking before clearing Dirty so subsequent CPU writes fault cleanly.
    texture_cache.TrackImage(image_id);
    const VideoCore::SubresourceRange range = {
        .base =
            {
                .level = 0,
                .layer = 0,
            },
        .extent = image.info.resources,
    };
    runtime.ClearImage(&image, range, clear_value);
    buffer_cache.InvalidateC52fDedupRange(image.info.ResidentAddress(), image.info.ResidentSize());
    return true;
}

bool Rasterizer::TryClearImageConstHLE(VAddr dst_addr, u64 write_bytes, u32 fill_bits, u8* out_rej) {
    const std::array<u32, 1> pat{fill_bits};
    return TryClearImagePatternHLE(dst_addr, write_bytes, pat, out_rej);
}

bool Rasterizer::TryFillBufferConstHLE(VAddr dst_addr, u64 write_bytes, u32 fill_bits) {
    if (dst_addr == 0 || (dst_addr & 3ULL) != 0 || write_bytes == 0 ||
        (write_bytes & 3ULL) != 0 ||
        memory->ClampRangeSize(dst_addr, write_bytes) != write_bytes) {
        return false;
    }
    texture_cache.InvalidateMemoryFromGPU(dst_addr, write_bytes, 0x9e9b33d6ULL, 1);
    buffer_cache.SetWriteSourceDebug(5, 0x9e9b33d6ULL);
    const auto [dst_buf, dst_off] = buffer_cache.ObtainBuffer(
        dst_addr, write_bytes,
        VideoCore::ObtainBufferFlags::IsWritten | VideoCore::ObtainBufferFlags::IgnoreStreamBuffer);
    runtime.FillBuffer(dst_buf, dst_off, write_bytes, fill_bits);
    buffer_cache.InvalidateC52fDedupRange(dst_addr, write_bytes);
    return true;
}

bool Rasterizer::IsComputeImageClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    const auto& cs_pgm = ActiveCsRegs();
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);

    if (info.pgm_hash == 0xd8efe5beULL) {
        if (cs_pgm.num_thread_x.full != 64 || cs_pgm.dim_y != 1 || cs_pgm.dim_z != 1 ||
            !info.images.empty() || info.buffers.size() != 1) {
            if (perf_log_) [[unlikely]] {
                ++perf_img_clr_.d8ef_miss;
            }
            return false;
        }
        const auto& desc0 = info.buffers[0];
        if (desc0.IsSpecial() || !desc0.is_written) {
            if (perf_log_) [[unlikely]] {
                ++perf_img_clr_.d8ef_miss;
            }
            return false;
        }
        const AmdGpu::Buffer buf0 = GetStageBufferSharp(info, 0);
        const u64 dispatch_bytes = u64{cs_pgm.dim_x} * 64ULL * 16ULL;
        const u64 write_bytes = std::min<u64>(dispatch_bytes, buf0.GetSize());
        const bool ok = TryClearImageConstHLE(buf0.base_address, write_bytes, 0);
        if (perf_log_) [[unlikely]] {
            if (ok) {
                ++perf_img_clr_.d8ef_hit;
            } else {
                ++perf_img_clr_.d8ef_miss;
            }
        }
        return ok;
    }

    if (info.pgm_hash == 0x9e9b33d6ULL) {
        if (!EmulatorSettings.IsComputeClear9e9bHleEnabled()) {
            return false;
        }
        const auto read_buf_bytes = [&](u32 slot_idx, VAddr addr, u8* dst, u64 nbytes) {
            if (active_stage_view_ && slot_idx != ~0u) {
                const auto& slot =
                    active_stage_view_->buf_slots[active_stage_view_->stage_buf_base + slot_idx];
                if (slot.kind == CpPreBufferSlot::Kind::PreCopied && slot.address == addr &&
                    slot.size >= nbytes && front_stream_buffer_ &&
                    !buffer_cache.IsRegionGpuModified(slot.address, slot.size)) {
                    std::memcpy(dst, front_stream_buffer_->mapped_data.data() + slot.front_offset,
                                nbytes);
                    return;
                }
            }
            memory->CopySparseMemory(addr, dst, nbytes);
        };
        const auto rec_9e9b_fail = [&](u8 rej) -> bool {
            if (perf_log_) [[unlikely]] {
                ++perf_img_clr_.miss_9e9b;
                if (rej < perf_img_clr_.rej_9e9b.size()) {
                    ++perf_img_clr_.rej_9e9b[rej];
                }
            }
            return false;
        };
        if (cs_pgm.num_thread_x.full != 64 || cs_pgm.dim_y != 1 || cs_pgm.dim_z != 1 ||
            !info.images.empty() || info.buffers.size() < 3 || info.buffers.size() > 4) {
            return rec_9e9b_fail(1);
        }
        u32 ctrl_idx = ~0u;
        u32 src_idx = ~0u;
        u32 dst_idx = ~0u;
        for (u32 i = 0; i < info.buffers.size(); ++i) {
            const auto& desc = info.buffers[i];
            if (desc.buffer_type == Shader::BufferType::Flatbuf) {
                continue;
            }
            if (desc.IsSpecial()) {
                return rec_9e9b_fail(2);
            }
            if (desc.is_written) {
                if (dst_idx != ~0u) {
                    return rec_9e9b_fail(2);
                }
                dst_idx = i;
            } else if (ctrl_idx == ~0u) {
                ctrl_idx = i;
            } else if (src_idx == ~0u) {
                src_idx = i;
            } else {
                return rec_9e9b_fail(2);
            }
        }
        if (ctrl_idx == ~0u || src_idx == ~0u || dst_idx == ~0u) {
            return rec_9e9b_fail(2);
        }
        const AmdGpu::Buffer buf0 = GetStageBufferSharp(info, ctrl_idx);
        const AmdGpu::Buffer buf1 = GetStageBufferSharp(info, src_idx);
        const AmdGpu::Buffer buf2 = GetStageBufferSharp(info, dst_idx);
        if (buf0.base_address == 0 || buf1.base_address == 0 || buf2.base_address == 0 ||
            buf0.GetSize() < 8 || memory->ClampRangeSize(buf0.base_address, 8) != 8) {
            return rec_9e9b_fail(3);
        }
        if (buf2.GetDataFmt() != AmdGpu::DataFormat::Format32 ||
            (buf2.GetStride() != 4 && buf2.GetStride() != 0)) {
            return rec_9e9b_fail(5);
        }
        if (buffer_cache.IsRegionGpuModified(buf0.base_address, 8)) {
            return rec_9e9b_fail(4);
        }
        u32 params[2]{};
        read_buf_bytes(ctrl_idx, buf0.base_address, reinterpret_cast<u8*>(params), sizeof(params));
        const u32 mask = params[1];
        if (mask != 0u && mask != 1u && mask != 3u) {
            return rec_9e9b_fail(5);
        }
        const u64 pattern_dwords = u64{mask} + 1ULL;
        const u64 pattern_bytes = pattern_dwords * 4ULL;
        if (buf1.GetSize() < pattern_bytes ||
            memory->ClampRangeSize(buf1.base_address, pattern_bytes) != pattern_bytes) {
            return rec_9e9b_fail(3);
        }
        if (buffer_cache.IsRegionGpuModified(buf1.base_address, pattern_bytes)) {
            return rec_9e9b_fail(4);
        }
        std::array<u32, 4> pattern{};
        read_buf_bytes(src_idx, buf1.base_address, reinterpret_cast<u8*>(pattern.data()),
                       pattern_bytes);
        bool all_equal = true;
        for (u64 pi = 1; pi < pattern_dwords; ++pi) {
            if (pattern[pi] != pattern[0]) {
                all_equal = false;
                break;
            }
        }
        const u64 max_dwords = std::min<u64>(
            {u64{cs_pgm.dim_x} * 64ULL, u64{params[0]}, u64{buf2.GetSize()} / 4ULL});
        const u64 write_bytes = max_dwords * 4ULL;
        const std::span<const u32> pat_span{pattern.data(), static_cast<size_t>(pattern_dwords)};
        u8 hle_rej = 0;
        if (TryClearImagePatternHLE(buf2.base_address, write_bytes, pat_span, &hle_rej)) {
            if (perf_log_) [[unlikely]] {
                ++perf_img_clr_.hit_9e9b;
            }
            return true;
        }
        if (all_equal && hle_rej == 6 &&
            TryFillBufferConstHLE(buf2.base_address, write_bytes, pattern[0])) {
            if (perf_log_) [[unlikely]] {
                ++perf_img_clr_.hit_9e9b_buf;
            }
            return true;
        }
        return rec_9e9b_fail(hle_rej ? hle_rej : 5);
    }

    // Ensure shader only has 2 bound buffers
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() < 2 || info.buffers.size() > 3 ||
        !info.images.empty()) {
        return false;
    }

    // From those 2 buffers, first must hold the clear vector and second the image being cleared
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (desc0.is_formatted || !desc1.is_formatted || desc0.is_written || !desc1.is_written) {
        return false;
    }
    if (info.buffers.size() == 3 && info.buffers[2].buffer_type != Shader::BufferType::Flatbuf) {
        return false;
    }

    // First buffer must have size of vec4 and second the size of a single layer
    const AmdGpu::Buffer buf0 = GetStageBufferSharp(info, 0);
    const AmdGpu::Buffer buf1 = GetStageBufferSharp(info, 1);
    const u32 buf1_bpp = AmdGpu::NumBitsPerBlock(buf1.GetDataFmt());
    if (buf0.GetSize() != 16 || (cs_pgm.dim_x * 128ULL * (buf1_bpp / 8)) != buf1.GetSize()) {
        return false;
    }

    // Find image the buffer alias
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);
    if (!image1_id) {
        return false;
    }

    // Image clear must be valid
    VideoCore::Image& image1 = texture_cache.GetImage(image1_id);
    if (image1.info.guest_size != buf1.GetSize() || image1.info.num_bits != buf1_bpp ||
        image1.info.props.is_depth) {
        return false;
    }

    // Perform image clear
    const float* values = active_stage_view_
                              ? reinterpret_cast<const float*>(GetStageBufferCpuPtr(0))
                              : reinterpret_cast<const float*>(buf0.base_address);
    const vk::ClearValue clear = {
        .color = {.float32 = std::array<float, 4>{values[0], values[1], values[2], values[3]}},
    };
    const VideoCore::SubresourceRange range = {
        .base =
            {
                .level = 0,
                .layer = 0,
            },
        .extent = image1.info.resources,
    };
    // Re-arm page write tracking before clearing Dirty so subsequent CPU writes fault cleanly.
    texture_cache.TrackImage(image1_id);
    runtime.ClearImage(&image1, range, clear);
    buffer_cache.InvalidateC52fDedupRange(image1.info.ResidentAddress(), image1.info.ResidentSize());
    if (perf_log_) [[unlikely]] {
        ++perf_img_clr_.hit_other;
    }
    return true;
}

struct FeedbackLoopTransitSpec {
    vk::ImageLayout layout;
    vk::PipelineStageFlags2 stage;
    vk::AccessFlags2 access;
};

static FeedbackLoopTransitSpec FeedbackLoopTransitArgs(bool use_fbl, bool is_target,
                                                       bool is_compute) noexcept {
    const auto layout = use_fbl ? vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT
                                : vk::ImageLayout::eGeneral;
    vk::PipelineStageFlags2 stage = is_compute ? vk::PipelineStageFlagBits2::eComputeShader
                                               : vk::PipelineStageFlagBits2::eAllGraphics;
    vk::AccessFlags2 access =
        vk::AccessFlagBits2::eShaderRead |
        (use_fbl ? vk::AccessFlagBits2::eNone : vk::AccessFlagBits2::eShaderWrite);
    if (is_target) {
        stage |= vk::PipelineStageFlagBits2::eColorAttachmentOutput;
        access |= vk::AccessFlagBits2::eColorAttachmentRead |
                  vk::AccessFlagBits2::eColorAttachmentWrite;
    }
    return {layout, stage, access};
}

static_assert(Shader::NUM_IMAGES + 2 * Shader::MaxStageTypes <= Pipeline::NUM_DESCRIPTOR_WRITES);
static_assert(Shader::NUM_IMAGES + Shader::NUM_BUFFERS / 2 + 2 * Shader::MaxStageTypes <=
              Pipeline::NUM_DESCRIPTOR_WRITES);

std::pair<const VideoCore::Buffer*, u64> Rasterizer::ObtainFallbackBufferResolved(
    VAddr addr, u64 raw_size, bool pre_clamped, VideoCore::ObtainBufferFlags flags,
    u64 stream_threshold, std::optional<Core::MemoryManager::GuestCopyScope>& copy_scope,
    u64& out_size, bool* out_fast_clean) {
    const bool cp_prof = cp_prof_active_;
    const bool is_written = True(flags & VideoCore::ObtainBufferFlags::IsWritten);
    const bool need_stream_backing =
        !is_written && (!pre_clamped || (raw_size > 0 && raw_size <= stream_threshold));
    const void* resolved_backing = nullptr;
    if (need_stream_backing) {
        if (batch_copy_lock_ && !copy_scope && !Core::MemoryManager::InGuestCopyScope()) {
            copy_scope.emplace(memory);
        }
        out_size = CpMeasure(cp_prof, cp_prof_cur_.bbuf_clamp_ticks, [&] {
            return memory->ClampRangeAndResolve(addr, raw_size, resolved_backing);
        });
    } else {
        out_size = raw_size;
    }
    return CpMeasure(cp_prof, cp_prof_cur_.bbuf_obtain_ticks, [&] {
        return buffer_cache.ObtainBufferResolved(addr, out_size, resolved_backing, flags,
                                                 out_fast_clean);
    });
}

const Rasterizer::BindBufCacheEntry* Rasterizer::ProbeBindBufCache(
    VAddr addr, u32 size, u8 is_formatted, u64 clean_epoch, u32 texel_epoch) noexcept {
    const size_t set = BindBufSetIndex(addr, size);
    const size_t base = set * kBindBufWays;
    for (size_t w = 0; w < kBindBufWays; ++w) {
        const auto& e = bind_buf_cache_[base + w];
        if (e.valid && e.clean_epoch == clean_epoch && e.texel_epoch == texel_epoch &&
            e.addr == addr && e.size == size && e.is_formatted == is_formatted) {
            if ((bind_buf_rr_[set] & (kBindBufWays - 1)) == w) {
                ++bind_buf_rr_[set];
            }
            return &e;
        }
    }
    return nullptr;
}

void Rasterizer::StoreBindBufCache(VAddr addr, u32 size, u8 is_formatted,
                                   const VideoCore::Buffer* buffer, u64 offset, u64 offset_aligned,
                                   u64 info_range, u32 adjust, u64 clean_epoch,
                                   u32 texel_epoch) noexcept {
    const size_t set = BindBufSetIndex(addr, size);
    const size_t way = bind_buf_rr_[set]++ & (kBindBufWays - 1);
    bind_buf_cache_[set * kBindBufWays + way] = BindBufCacheEntry{
        .addr = addr,
        .buffer = buffer,
        .vk_handle = buffer->Handle(),
        .offset = offset,
        .offset_aligned = offset_aligned,
        .info_range = info_range,
        .clean_epoch = clean_epoch,
        .size = size,
        .adjust = adjust,
        .texel_epoch = texel_epoch,
        .is_formatted = is_formatted,
        .valid = true,
    };
}

void Rasterizer::TryStoreBindBufCacheClean(VAddr addr, u64 raw_size, u64 stream_threshold,
                                           u8 is_formatted, const VideoCore::Buffer* buffer,
                                           u64 offset, u64 offset_aligned, u64 info_range,
                                           u32 adjust, u64 pre_c_ep, u32 pre_t_ep,
                                           u64* out_c_ep, u32* out_t_ep,
                                           bool allow_small_gpu_mod) noexcept {
    const bool valid_target = raw_size > 0 &&
                              (raw_size > stream_threshold || allow_small_gpu_mod) &&
                              raw_size <= std::numeric_limits<u32>::max() &&
                              buffer != runtime.GetUntrackedBuffer() && !buffer->is_stream_buffer &&
                              adjust % 4 == 0;
    if (!valid_target && !out_c_ep) {
        return;
    }
    const auto [c_ep, t_ep] = buffer_cache.ReadCleanFastEpochs();
    if (out_c_ep && out_t_ep) {
        *out_c_ep = c_ep;
        *out_t_ep = t_ep;
    }
    // Capture clean epochs before ObtainBufferImpl and verify they did not advance afterwards so
    // a concurrent CPU write/invalidation cannot be paired with stale buffer metadata.
    if (valid_target && pre_c_ep != 0 && (pre_t_ep & 1u) == 0 && c_ep == pre_c_ep &&
        t_ep == pre_t_ep) {
        StoreBindBufCache(addr, static_cast<u32>(raw_size), is_formatted, buffer, offset,
                          offset_aligned, info_range, adjust, c_ep, t_ep);
    }
}

std::pair<const VideoCore::Buffer*, u64> Rasterizer::ObtainPreClampedReadOnlyCached(
    VAddr addr, u64 raw_size, u64 stream_threshold, u64 alignment,
    std::optional<Core::MemoryManager::GuestCopyScope>& copy_scope, u64& out_size) {
    u64 pre_c_ep = 0;
    u32 pre_t_ep = 0;
    const bool cache_eligible =
        raw_size > 0 && raw_size > stream_threshold && raw_size <= std::numeric_limits<u32>::max();
    if (cache_eligible) {
        std::tie(pre_c_ep, pre_t_ep) = buffer_cache.ReadCleanFastEpochs();
        if (pre_c_ep != 0 && (pre_t_ep & 1u) == 0) {
            const u32 sz32 = static_cast<u32>(raw_size);
            if (const auto* e = ProbeBindBufCache(addr, sz32, 0, pre_c_ep, pre_t_ep)) {
                out_size = raw_size;
                return {e->buffer, e->offset};
            }
        }
    }
    bool fast_clean = false;
    const auto [buffer, offset] = ObtainFallbackBufferResolved(
        addr, raw_size, true, {}, stream_threshold, copy_scope, out_size, &fast_clean);
    if (fast_clean && cache_eligible && out_size == raw_size) {
        const u64 offset_aligned = offset & ~(alignment - 1);
        const u32 adjust = static_cast<u32>(offset - offset_aligned);
        TryStoreBindBufCacheClean(addr, raw_size, stream_threshold, 0, buffer, offset,
                                  offset_aligned, out_size + adjust, adjust, pre_c_ep, pre_t_ep);
    }
    return {buffer, offset};
}

void Rasterizer::BindBuffers(const Shader::Info& stage, Shader::Backend::Bindings& binding,
                             Shader::PushData& push_data) {
    // One shared-lock hold covers read-only guest V# resolution/stream copies in this stage;
    // armed lazily on the first read-only non-special V# so Flatbuf-only stages pay no lock.
    std::optional<Core::MemoryManager::GuestCopyScope> copy_scope;

    const u64 stream_threshold = buffer_cache.GetStreamThreshold();
    auto [bind_c_ep, bind_t_ep] = active_stage_view_ ? buffer_cache.ReadCleanFastEpochs()
                                                     : std::pair<u64, u32>{0, 0};
    bool bind_fast_valid = active_stage_view_ && bind_c_ep != 0 && (bind_t_ep & 1u) == 0;

    const u32 stage_binds = static_cast<u32>(stage.buffers.size());
    ++bindscratch_calls_;
    bindscratch_binds_ += stage_binds;
    bindscratch_bindmax_ = std::max<u64>(bindscratch_bindmax_, stage_binds);
    const bool cp_prof = cp_prof_active_;
    if (cp_prof) [[unlikely]] {
        ++cp_prof_cur_.bbuf_calls;
        cp_prof_cur_.bbuf_slots += stage_binds;
        if (active_stage_view_) {
            const size_t si = static_cast<size_t>(stage.sw_stage);
            if (si < prof_stage_vsh_.size()) {
                thread_local std::vector<StageVshKey> cur_keys;
                cur_keys.clear();
                for (u32 ki = 0; ki < stage_binds; ++ki) {
                    const auto& d = stage.buffers[ki];
                    if (d.IsSpecial()) {
                        continue;
                    }
                    const auto& pre =
                        active_stage_view_->buf_slots[active_stage_view_->stage_buf_base + ki];
                    if (pre.kind == CpPreBufferSlot::Kind::Null ||
                        (pre.kind == CpPreBufferSlot::Kind::PreCopied &&
                         !buffer_cache.IsRegionGpuModified(pre.address, pre.size))) {
                        continue;
                    }
                    cur_keys.push_back(StageVshKey{
                        .addr = pre.address,
                        .size = pre.size,
                        .flags = static_cast<u8>((d.is_written ? 1u : 0u) |
                                                 (d.is_formatted ? 2u : 0u)),
                        .kind = static_cast<u8>(pre.kind),
                    });
                }
                if (!cur_keys.empty()) {
                    cp_prof_cur_.bbuf_vsh_stage_cnt += static_cast<u32>(cur_keys.size());
                    auto& prev = prof_stage_vsh_[si];
                    if (prev.pgm_hash == stage.pgm_hash && prev.keys.size() == cur_keys.size() &&
                        std::memcmp(prev.keys.data(), cur_keys.data(),
                                    cur_keys.size() * sizeof(StageVshKey)) == 0) {
                        cp_prof_cur_.bbuf_vsh_stage_hit += static_cast<u32>(cur_keys.size());
                    }
                    prev.pgm_hash = stage.pgm_hash;
                    prev.keys = cur_keys;
                }
            }
        }
    }

    // Arena buffers never move once handed out, so one pass obtains and binds.
    const u32 first_info = buffer_info_n_;
    u32 info_n = first_info;
    const u32 first_binding = binding.unified;
    const u64 alignment = instance.StorageMinAlignment();
    const bool is_compute_stage = stage.sw_stage == Shader::SwStage::Compute;
    const vk::PipelineStageFlags2 dst_stage = is_compute_stage
                                                  ? vk::PipelineStageFlagBits2::eComputeShader
                                                  : vk::PipelineStageFlagBits2::eAllGraphics;
    const auto* const untracked_buf = runtime.GetUntrackedBuffer();
    const u64 stream_tick = scheduler.CurrentTick();
    for (u32 i = 0, n = static_cast<u32>(stage.buffers.size()); i < n; ++i) {
        // Every arm below appends exactly one info, so one check per iteration
        // reproduces the static_vector's per-append throw.
        if (info_n == buffer_infos.size()) [[unlikely]] {
            boost::container::throw_bad_alloc();
        }
        const auto& desc = stage.buffers[i];
        const u32 atomic_tag = (desc.is_written && !desc.IsSpecial() && !desc.is_formatted)
                                   ? stage.commuting_buf_tags[i]
                                   : 0u;
        const auto src_access =
            (atomic_tag != 0 ? vk::AccessFlagBits2::eNone : vk::AccessFlagBits2::eShaderRead) |
            (desc.is_written ? vk::AccessFlagBits2::eShaderWrite : vk::AccessFlagBits2::eNone);
        const vk::AccessFlags2 dst_access =
            (is_compute_stage ? vk::AccessFlagBits2::eShaderRead : kGraphicsBufferReadAccess) |
            (desc.is_written ? vk::AccessFlagBits2::eShaderWrite : vk::AccessFlagBits2::eNone);
        if (desc.IsSpecial()) {
            if (cp_prof) [[unlikely]] {
                ++cp_prof_cur_.bbuf_special;
            }
            if (desc.buffer_type == Shader::BufferType::GdsBuffer) {
                const auto* gds_buf = buffer_cache.GetGdsBuffer();
                buffer_infos[info_n++] =
                    vk::DescriptorBufferInfo{gds_buf->Handle(), 0, gds_buf->SizeBytes()};
                needs_barrier |= runtime.IsBufferAccessed(gds_buf, 0, gds_buf->SizeBytes(),
                                                          desc.is_written, dst_stage, dst_access);
                bound_buffers.emplace_back(gds_buf, 0, gds_buf->SizeBytes(), src_access);
            } else if (desc.buffer_type == Shader::BufferType::Flatbuf) {
                if (active_stage_view_) {
                    const auto& pre =
                        active_stage_view_->buf_slots[active_stage_view_->stage_buf_base + i];
                    if (pre.kind == CpPreBufferSlot::Kind::PreCopied) {
                        buffer_infos[info_n++] = vk::DescriptorBufferInfo{
                            active_stage_view_->front_stream_buf->Handle(), pre.front_offset,
                            pre.size};
                    } else {
                        buffer_infos[info_n++] =
                            vk::DescriptorBufferInfo{VK_NULL_HANDLE, 0, VK_WHOLE_SIZE};
                    }
                    ++binding.buffer;
                    continue;
                }
                auto& vk_buffer = buffer_cache.GetStreamBuffer();
                const u32 ubo_size = stage.srt_info.flattened_bufsize_dw * sizeof(u32);
                u64 offset{};
                if (ubo_size > 0 && ubo_size <= kFlatbufMemoMaxBytes) {
                    const u32 dw = stage.srt_info.flattened_bufsize_dw;
                    u64 h = u64{ubo_size} * 0x9e3779b97f4a7c15ULL;
                    for (u32 d = 0; d < dw; ++d) {
                        h ^= u64{stage.flat_ud[d]} + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
                    }
                    auto& slot = flatbuf_memo_[h & (kFlatbufMemoSlots - 1)];
                    const u64 wrap_epoch = vk_buffer.WrapEpoch();
                    if (slot.hash == h && slot.size == ubo_size && slot.align == alignment &&
                        slot.tick == stream_tick && slot.wrap_epoch == wrap_epoch &&
                        std::memcmp(slot.data.data(), stage.flat_ud, ubo_size) == 0) {
                        offset = slot.offset;
                    } else {
                        offset = vk_buffer.Copy(stage.flat_ud, ubo_size, alignment, stream_tick);
                        slot.hash = h;
                        slot.tick = stream_tick;
                        slot.wrap_epoch = vk_buffer.WrapEpoch();
                        slot.offset = offset;
                        slot.size = ubo_size;
                        slot.align = static_cast<u32>(alignment);
                        std::memcpy(slot.data.data(), stage.flat_ud, ubo_size);
                    }
                } else {
                    offset = vk_buffer.Copy(stage.flat_ud, ubo_size, alignment, stream_tick);
                }
                buffer_infos[info_n++] =
                    vk::DescriptorBufferInfo{vk_buffer.Handle(), offset, ubo_size};
            } else if (desc.buffer_type == Shader::BufferType::ClipPlanes) {
                if (active_stage_view_) {
                    const auto& pre =
                        active_stage_view_->buf_slots[active_stage_view_->stage_buf_base + i];
                    if (pre.kind == CpPreBufferSlot::Kind::PreCopied) {
                        buffer_infos[info_n++] = vk::DescriptorBufferInfo{
                            active_stage_view_->front_stream_buf->Handle(), pre.front_offset,
                            pre.size};
                    } else {
                        buffer_infos[info_n++] =
                            vk::DescriptorBufferInfo{VK_NULL_HANDLE, 0, VK_WHOLE_SIZE};
                    }
                    ++binding.buffer;
                    continue;
                }
                // Permutations compiled without enabled planes never read the buffer, so the
                // declared binding is satisfied with a null descriptor instead of a copy.
                if (liverpool->regs.clipper_control.user_clip_plane_enable == 0) {
                    buffer_infos[info_n++] =
                        vk::DescriptorBufferInfo{VK_NULL_HANDLE, 0, VK_WHOLE_SIZE};
                } else {
                    auto& vk_buffer = buffer_cache.GetStreamBuffer();
                    std::array<float, AmdGpu::NUM_CLIP_PLANES * 4> planes{};
                    for (u32 i = 0; i < AmdGpu::NUM_CLIP_PLANES; ++i) {
                        const auto& plane = liverpool->regs.clip_user_data[i];
                        planes[i * 4 + 0] = std::bit_cast<float>(plane.data_x);
                        planes[i * 4 + 1] = std::bit_cast<float>(plane.data_y);
                        planes[i * 4 + 2] = std::bit_cast<float>(plane.data_z);
                        planes[i * 4 + 3] = std::bit_cast<float>(plane.data_w);
                    }
                    const u32 ubo_size = static_cast<u32>(sizeof(planes));
                    const u64 offset =
                        vk_buffer.Copy(planes.data(), ubo_size, alignment, stream_tick);
                    buffer_infos[info_n++] =
                        vk::DescriptorBufferInfo{vk_buffer.Handle(), offset, ubo_size};
                }
            } else if (desc.buffer_type == Shader::BufferType::BdaPagetable) {
                const auto* bda_buffer = buffer_cache.GetBdaPageTableBuffer();
                buffer_infos[info_n++] =
                    vk::DescriptorBufferInfo{bda_buffer->Handle(), 0, bda_buffer->SizeBytes()};
            } else if (desc.buffer_type == Shader::BufferType::FaultBuffer) {
                const auto* fault_buffer = buffer_cache.GetFaultBuffer();
                buffer_infos[info_n++] =
                    vk::DescriptorBufferInfo{fault_buffer->Handle(), 0, fault_buffer->SizeBytes()};
            } else if (desc.buffer_type == Shader::BufferType::SharedMemory) {
                auto& lds_buffer = buffer_cache.GetStreamBuffer();
                const auto& cs_program = ActiveCsRegs();
                const auto lds_size = cs_program.SharedMemSize() * cs_program.NumWorkgroups();
                const auto [data, offset] = lds_buffer.Map(lds_size, alignment);
                std::memset(data, 0, lds_size);
                lds_buffer.Commit();
                buffer_infos[info_n++] =
                    vk::DescriptorBufferInfo{lds_buffer.Handle(), offset, lds_size};
            } else {
                UNREACHABLE_MSG("Unexpected buffer type {}", u32(desc.buffer_type));
            }
        } else {
            const auto bind_resolved = [&](VAddr addr, u64 raw_size, bool pre_clamped,
                                           bool allow_small_gpu_mod = false) {
                if (cp_prof) [[unlikely]] {
                    ++cp_prof_cur_.bbuf_vsharp;
                    if (desc.is_written) {
                        ++cp_prof_cur_.bbuf_written;
                    }
                }
                VideoCore::ObtainBufferFlags flags = {};
                if (desc.is_written) {
                    flags |= VideoCore::ObtainBufferFlags::IsWritten;
                    buffer_cache.SetWriteSourceDebug(is_compute_stage ? 2 : 1, stage.pgm_hash);
                    if (is_compute_stage && stage.pgm_hash == kLinearCopyShaderHash &&
                        raw_size > 0 && raw_size <= VideoCore::BufferCache::kReadbackWatchMaxBytes) {
                        flags |= VideoCore::ObtainBufferFlags::ReadbackWatch;
                    }
                }
                if (desc.is_formatted) {
                    flags |= VideoCore::ObtainBufferFlags::IsTexelBuffer;
                }
                u64 size = 0;
                bool fast_clean = false;
                u64 pre_c_ep = 0;
                u32 pre_t_ep = 0;
                const bool cache_eligible = !desc.is_written && active_stage_view_ && pre_clamped &&
                                            raw_size > 0 &&
                                            (raw_size > stream_threshold || allow_small_gpu_mod) &&
                                            raw_size <= std::numeric_limits<u32>::max();
                if (cache_eligible) {
                    std::tie(pre_c_ep, pre_t_ep) = buffer_cache.ReadCleanFastEpochs();
                }
                const auto [buffer, offset] = ObtainFallbackBufferResolved(
                    addr, raw_size, pre_clamped, flags, stream_threshold, copy_scope, size,
                    &fast_clean);
                // Power-of-two Vulkan alignment: the generic AlignDown emitted a
                // hardware divide here at binding rate.
                const u64 offset_aligned = offset & ~(alignment - 1);
                const u32 adjust = static_cast<u32>(offset - offset_aligned);
                if (adjust % 4 != 0) [[unlikely]] {
                    WarnUnalignedBufferBinding(i, stage.pgm_hash);
                }
                const vk::Buffer vk_handle = buffer->Handle();
                const u64 info_range = size + adjust;
                push_data.AddOffset(binding.buffer, adjust);
                buffer_infos[info_n++] =
                    vk::DescriptorBufferInfo{vk_handle, offset_aligned, info_range};
                if (cache_eligible && adjust % 4 == 0) {
                    if (fast_clean && size == raw_size) {
                        TryStoreBindBufCacheClean(
                            addr, raw_size, stream_threshold,
                            static_cast<u8>(desc.is_formatted ? 1u : 0u), buffer, offset,
                            offset_aligned, info_range, adjust, pre_c_ep, pre_t_ep, &bind_c_ep,
                            &bind_t_ep, allow_small_gpu_mod);
                    } else {
                        std::tie(bind_c_ep, bind_t_ep) = buffer_cache.ReadCleanFastEpochs();
                    }
                    bind_fast_valid = bind_c_ep != 0 && (bind_t_ep & 1u) == 0;
                }
                CpMeasure(cp_prof, cp_prof_cur_.bbuf_acc_ticks, [&] {
                    if (desc.is_written) {
                        bound_buffers.emplace_back(buffer, offset, size, src_access, atomic_tag);
                        needs_barrier |= runtime.IsBufferAccessed(buffer, offset, size, true,
                                                                  dst_stage, dst_access,
                                                                  atomic_tag);
                        // Raw storage-buffer writes can also make an aliased cached image stale.
                        texture_cache.InvalidateMemoryFromGPU(addr, size, stage.pgm_hash,
                                                              is_compute_stage ? 1 : 2);
                    } else if (buffer != untracked_buf && !buffer->is_stream_buffer &&
                               !runtime.IsReadOnlyBufferCovered(buffer, offset, size, dst_stage)) {
                        bound_buffers.emplace_back(buffer, offset, size, src_access, atomic_tag);
                        needs_barrier |= runtime.IsBufferAccessed(buffer, offset, size, false,
                                                                  dst_stage, dst_access,
                                                                  atomic_tag);
                    }
                });
            };
            if (active_stage_view_) {
                const auto& pre =
                    active_stage_view_->buf_slots[active_stage_view_->stage_buf_base + i];
                if (pre.kind == CpPreBufferSlot::Kind::Null) {
                    buffer_infos[info_n++] =
                        vk::DescriptorBufferInfo{VK_NULL_HANDLE, 0, VK_WHOLE_SIZE};
                } else {
                    const u64 pt0 = cp_prof ? Common::FencedRDTSC() : 0;
                    if (pre.kind == CpPreBufferSlot::Kind::PreCopied &&
                        !buffer_cache.IsRegionGpuModified(pre.address, pre.size)) {
                        ++cache_precopy_hits_;
                        if (cp_prof) [[unlikely]] {
                            ++cp_prof_cur_.bbuf_vsharp;
                            ++cp_prof_cur_.bbuf_pre_cnt;
                            ++cp_prof_cur_.pre_vsh_cnt;
                            cp_prof_cur_.pre_vsh_bytes += pre.size;
                            if (buffer_cache.IsUploadClean(pre.address, pre.size)) {
                                ++cp_prof_cur_.pre_vsh_cln_cnt;
                                cp_prof_cur_.pre_vsh_cln_bytes += pre.size;
                                if (ProbePreCopySeen(pre.address, pre.size)) {
                                    ++cp_prof_cur_.pre_vsh_rep_cnt;
                                    cp_prof_cur_.pre_vsh_rep_bytes += pre.size;
                                }
                            }
                        }
                        push_data.AddOffset(binding.buffer, 0);
                        buffer_infos[info_n++] = vk::DescriptorBufferInfo{
                            active_stage_view_->front_stream_buf->Handle(), pre.front_offset,
                            pre.size};
                        if (cp_prof) [[unlikely]] {
                            cp_prof_cur_.bbuf_pre_ticks += Common::FencedRDTSC() - pt0;
                        }
                    } else {
                        // A PreCopied slot rejected above is guaranteed GPU-modified, so it is
                        // safe to cache/probe its arena even when <= stream_threshold.
                        const bool is_veto = pre.kind == CpPreBufferSlot::Kind::PreCopied;
                        if (is_veto) {
                            ++cache_precopy_veto_;
                            NoteVetoHint(pre.address, pre.size);
                        }
                        const bool small_gpu_mod =
                            is_veto || (!desc.is_written && pre.size > 0 &&
                                        pre.size <= stream_threshold &&
                                        buffer_cache.IsRegionGpuModified(pre.address, pre.size));
                        bool cache_hit = false;
                        if (!desc.is_written && pre.size > 0 &&
                            (pre.size > stream_threshold || small_gpu_mod) && bind_fast_valid) {
                            const u8 is_fmt = static_cast<u8>(desc.is_formatted ? 1u : 0u);
                            if (const auto* e = ProbeBindBufCache(pre.address, pre.size, is_fmt,
                                                                  bind_c_ep, bind_t_ep)) {
                                if (cp_prof) [[unlikely]] {
                                    ++cp_prof_cur_.bbuf_vsharp;
                                    ++cp_prof_cur_.bbuf_res_cnt;
                                    ++cp_prof_cur_.bbuf_vsh_256_hit;
                                }
                                push_data.AddOffset(binding.buffer, e->adjust);
                                buffer_infos[info_n++] = vk::DescriptorBufferInfo{
                                    e->vk_handle, e->offset_aligned, e->info_range};
                                CpMeasure(cp_prof, cp_prof_cur_.bbuf_acc_ticks, [&] {
                                    if (!runtime.IsReadOnlyBufferCovered(e->buffer, e->offset,
                                                                         e->size, dst_stage)) {
                                        bound_buffers.emplace_back(e->buffer, e->offset, e->size,
                                                                   src_access);
                                        needs_barrier |= runtime.IsBufferAccessed(
                                            e->buffer, e->offset, e->size, false, dst_stage,
                                            dst_access);
                                    }
                                });
                                cache_hit = true;
                            }
                        }
                        if (!cache_hit) {
                            if (cp_prof) [[unlikely]] {
                                ++cp_prof_cur_.bbuf_res_cnt;
                            }
                            bind_resolved(pre.address, pre.size, true, small_gpu_mod);
                        }
                        if (cp_prof) [[unlikely]] {
                            cp_prof_cur_.bbuf_res_ticks += Common::FencedRDTSC() - pt0;
                        }
                    }
                }
            } else {
                const auto vsharp = desc.GetSharp(stage);
                if (vsharp.base_address == 0 || vsharp.GetSize() == 0) {
                    buffer_infos[info_n++] =
                        vk::DescriptorBufferInfo{VK_NULL_HANDLE, 0, VK_WHOLE_SIZE};
                } else {
                    bind_resolved(vsharp.base_address, vsharp.GetSize(), false);
                }
            }
        }

        ++binding.buffer;
    }

    buffer_info_n_ = info_n;
    const u64 stage_infos = info_n - first_info;
    bindscratch_infos_ += stage_infos;
    bindscratch_infomax_ = std::max<u64>(bindscratch_infomax_, stage_infos);

    binding.unified += static_cast<u32>(stage.buffers.size());
    if (active_stage_view_) {
        active_stage_view_->stage_buf_base += stage_binds;
    }
    // One info per binding, so the stage's infos are contiguous and in binding order;
    // each spanned binding is a descriptorCount-1 eStorageBuffer with this stage's flags.
    // descriptorCount 0 is illegal, hence the !empty() guard.
    if (!plan_hit_ && !stage.buffers.empty()) {
        auto& set_write = set_writes.Next();
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = first_binding;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = static_cast<u32>(stage.buffers.size());
        set_write.descriptorType = vk::DescriptorType::eStorageBuffer;
        set_write.pBufferInfo = buffer_infos.data() + first_info;
    }
}

// Every image info reaches the descriptor delta walk as 24 deterministic bytes: the four
// tail bytes are zeroed because a copy from a temporary may carry garbage into them. A
// writer that bypasses this fails toward a spurious miss, never a wrong skip.
template <typename Infos>
static void AppendImageInfo(Infos& infos, vk::Sampler sampler, vk::ImageView view,
                            vk::ImageLayout layout) {
    static_assert(sizeof(vk::DescriptorImageInfo) == 24);
    auto& info = infos.emplace_back(sampler, view, layout);
    std::memset(reinterpret_cast<u8*>(&info) + 20, 0, 4);
}

void Rasterizer::BindTextures(const Shader::Info& stage, Shader::Backend::Bindings& binding) {
    image_bindings.clear();
    image_descriptor_array_sizes.clear();
    const u32 first_image_idx = image_infos.size();
    // For loading/storing to explicit mip levels, when no native instruction support, bind an array
    // of descriptors consecutively, 1 for each mip level. The shader can index this with LOD
    // operand.
    // This array holds the size of each consecutive array with the number of bindings consumed.
    // This is currently always 1 for anything other than mip fallback arrays.

    AmdGpu::Image tsharp_scratch{};
    for (u32 img_i = 0; img_i < stage.images.size(); ++img_i) {
        const auto& image_desc = stage.images[img_i];
        if (active_stage_view_) {
            std::memcpy(
                &tsharp_scratch,
                &active_stage_view_->img_slots[active_stage_view_->stage_img_base + img_i]
                     .tsharp_raw,
                sizeof(tsharp_scratch));
        }
        const AmdGpu::Image& tsharp =
            active_stage_view_ ? tsharp_scratch : image_desc.GetSharpRef(stage, tsharp_scratch);
        // The reject paths below must consume the descriptor count the layout
        // declared for this image, or every later binding number in this stage
        // and in the stages after it drifts off the layout.
        const u32 num_bindings = image_desc.NumBindings(tsharp);
        const Shader::MipStorageFallbackMode mip_fallback_mode = image_desc.mip_fallback_mode;
        // A null or format-less T# is rejected in every mode: the memo cannot
        // hold one, and a scene of unbound slots must not depress its hit ratio.
        const auto data_fmt = tsharp.GetDataFmt();
        const auto num_fmt = tsharp.GetNumberFmt();
        const u32 df = static_cast<u32>(data_fmt);
        const u32 nf = static_cast<u32>(num_fmt);
        const bool valid_fmt = df < (1u << LiverpoolToVK::amd_gpu_data_format_bit_size) &&
                               nf < (1u << LiverpoolToVK::amd_gpu_number_format_bit_size) &&
                               LiverpoolToVK::surface_format_table[
                                   LiverpoolToVK::GetSurfaceFormatTableIndex(data_fmt, num_fmt)] !=
                                   vk::Format::eUndefined;

        if (tsharp.Address() == 0 || data_fmt == AmdGpu::DataFormat::FormatInvalid || !valid_fmt) {
            if (tsharp.Address() != 0 && data_fmt != AmdGpu::DataFormat::FormatInvalid) {
                LOG_WARNING(Render_Vulkan,
                            "Rejecting T# with invalid/unsupported format: address={:#x}, data_fmt={}, num_fmt={}",
                            tsharp.Address(), df, nf);
            }
            RejectImageBindings(num_bindings);
            continue;
        }

        // The rest of the validation is dead on a consumed memo hit (no valid entry holds a
        // failing T#); an eager-view (mip fallback) binding is gated here, before the view.
        if (!memo_first_ || mip_fallback_mode != Shader::MipStorageFallbackMode::None) {
            if (texture_cache.IsMeta(tsharp.Address())) [[unlikely]] {
                WarnMetadataTextureRead();
            }
            if (!memory->IsValidGpuMapping(tsharp.Address(), 0) ||
                !magic_enum::enum_contains(data_fmt) || !magic_enum::enum_contains(num_fmt)) {
                WarnInvalidTsharp(tsharp, data_fmt, num_fmt);
                RejectImageBindings(num_bindings);
                continue;
            }
        }

        for (u32 i = 0; i < num_bindings; i++) {
            // Mip fallback rewrites the view range before the memo probe, so
            // only fallback-free bindings defer the view build to a memo miss.
            // With bind_image_lean those prime the probe's inputs in place.
            ImageBinding* slot = &image_bindings.PrimeNext();
            if (bind_lean_ && mip_fallback_mode == Shader::MipStorageFallbackMode::None) {
                slot->desc.PrimeDeferred(tsharp, image_desc);
                DEBUG_ASSERT(!slot->desc.view_ready && texture_cache.BindNoopMemo());
                ++bindlean_primes_;
            } else {
                std::construct_at(&slot->desc, tsharp, image_desc,
                                  mip_fallback_mode == Shader::MipStorageFallbackMode::None);
                ++bindlean_full_;
            }
            auto& [image_id, desc] = *slot;

            if (mip_fallback_mode == Shader::MipStorageFallbackMode::ConstantIndex) {
                if (num_bindings != 1) [[unlikely]] {
                    BindAssertFailed();
                }
                desc.view_info.range.base.level += image_desc.constant_mip_index;
                desc.view_info.range.extent.levels = 1;
            } else if (mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex) {
                desc.view_info.range.base.level += i;
                desc.view_info.range.extent.levels = 1;
            }

            // Eager-view bindings never consume or populate the memo, so
            // they take no hint; they still consume the ordinal.
            u16* hint = nullptr;
            if (image_hint_cur_ != image_hint_end_) {
                hint = mip_fallback_mode == Shader::MipStorageFallbackMode::None ? image_hint_cur_
                                                                                 : nullptr;
                ++image_hint_cur_;
            }
            image_id = texture_cache.FindImageMemoized(desc, tsharp, hint);
            if (memo_first_ && !image_id) [[unlikely]] {
                // The gate rejected the T#: this binding stays null and the
                // rest of the array is filled the way the rejection arm does.
                plan_rejected_ = true;
                SkipImageHints(num_bindings - i - 1);
                for (u32 j = i + 1; j < num_bindings; ++j) {
                    image_bindings.emplace_back();
                }
                break;
            }
            auto* image = &texture_cache.GetImage(image_id);
            if (auto depth_image_id = texture_cache.GetAssociatedDepth(*image)) {
                // If this image has an associated depth image, it's a stencil attachment.
                // Redirect the access to the actual depth-stencil buffer.
                image_id = depth_image_id;
                image = &texture_cache.GetImage(image_id);
            }
            if (image->binding.is_bound) {
                // The image is already bound. In case if it is about to be used as storage we
                // need to force general layout on it.
                image->binding.force_general |= image_desc.is_written;
            }
            image->binding.is_bound = 1u;
            if (bind_prefetch_) {
                // Warms what pass two reads first. A storage binding never reads
                // props there, and after a stencil redirect the memo backing belongs
                // to the pre-redirect image, so its line is warmed for nothing.
                if (!image_desc.is_written) {
                    __builtin_prefetch(&image->info.props, 0, 3);
                }
                __builtin_prefetch(&image->backing, 0, 3);
                ++bindpf_img_;
                // Under the bind no-op memo the state line is read only on a
                // memo miss, so it is not warmed.
                if (!bind_noop_ && desc.memo_backing) {
                    __builtin_prefetch(&desc.memo_backing->state, 0, 3);
                    ++bindpf_backing_;
                }
            }
        }

        if (!plan_hit_) {
            image_descriptor_array_sizes.push_back(num_bindings);
        }
    }

    // Second pass to re-bind images that were updated after binding
    for (auto& [image_id, desc] : image_bindings) {
        bool is_storage = desc.type == VideoCore::TextureCache::BindingType::Storage;
        if (!image_id) {
            AppendImageInfo(image_infos, VK_NULL_HANDLE, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        } else {
            // One slot lookup per binding: the rebind path is the only one
            // that changes image_id, so only it refetches.
            VideoCore::Image* image_ptr = &texture_cache.GetImage(image_id);
            if (image_ptr->binding.needs_rebind) [[unlikely]] {
                image_ptr->binding = {};
                image_id = texture_cache.FindImage(desc);
                image_ptr = &texture_cache.GetImage(image_id);
            }

            bound_images.emplace_back(image_id);

            auto& image = *image_ptr;
            const vk::ImageView image_view = texture_cache.FindTexture(image_id, desc);
            if (is_storage || image.binding.force_general) {
                buffer_cache.InvalidateC52fDedupRange(image.info.ResidentAddress(),
                                                      image.info.ResidentSize());
            }
            vk::ImageLayout bound_layout;

            // The image is either bound as storage in a separate descriptor or bound as render
            // target in feedback loop. Depth images are excluded because they can't be bound as
            // storage and feedback loop doesn't make sense for them
            if ((image.binding.force_general || image.binding.is_target) &&
                !image.info.props.is_depth) {
                draw_samples_target_ = draw_samples_target_ || image.binding.is_target != 0;
                const bool use_fbl =
                    instance.IsAttachmentFeedbackLoopLayoutSupported() && image.binding.is_target;
                const auto spec = FeedbackLoopTransitArgs(
                    use_fbl, image.binding.is_target != 0,
                    stage.sw_stage == Shader::SwStage::Compute);
                if (runtime.Transit(&image, spec.layout, spec.stage, spec.access)) {
                    needs_barrier = true;
                    VideoCore::g_perf_stats.rt_img_fbl.fetch_add(1, std::memory_order_relaxed);
                }
                bound_layout = image.backing->state.layout;
            } else if (is_storage) {
                const auto dst_stage = (stage.sw_stage == Shader::SwStage::Compute)
                                           ? vk::PipelineStageFlagBits2::eComputeShader
                                           : vk::PipelineStageFlagBits2::eAllGraphics;
                if (runtime.Transit(
                        &image, vk::ImageLayout::eGeneral, dst_stage,
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite)) {
                    needs_barrier = true;
                    VideoCore::g_perf_stats.rt_img_stor.fetch_add(1, std::memory_order_relaxed);
                }
                bound_layout = image.backing->state.layout;
            } else {
                const auto new_layout = image.info.props.is_depth
                                            ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                            : vk::ImageLayout::eShaderReadOnlyOptimal;
                // A no-op under the backing's current epoch repeats with the layout it
                // recorded; the compare uses the live image, as a rebind re-resolve
                // moves memo_backing.
                if (bind_noop_ && desc.memo_bind_epoch != 0 &&
                    desc.memo_bind_epoch == image.backing_epoch &&
                    desc.memo_backing == image.backing) {
                    bound_layout = desc.memo_bind_layout;
                    ++bindnoop_hits_;
                } else {
                    // The stage mask is the one RecordBindNoop probes with.
                    // Transition the full resource to new_layout so that subresources are not
                    // fractured by single-mip view ranges, keeping BarriersNoop active and
                    // preventing renderpass interruptions.
                    if (runtime.Transit(&image, new_layout, VideoCore::Image::kShaderReadStages,
                                        vk::AccessFlagBits2::eShaderRead)) {
                        needs_barrier = true;
                        VideoCore::g_perf_stats.rt_img_tex.fetch_add(1, std::memory_order_relaxed);
                    }
                    bound_layout = image.backing->state.layout;
                    if (bind_noop_) {
                        if (desc.memo_slot != VideoCore::TextureCache::ImageDesc::NoMemoSlot) {
                            texture_cache.RecordBindNoop(image_id, desc, new_layout);
                        }
                        ++bindnoop_slow_;
                    }
                }
            }
            AppendImageInfo(image_infos, VK_NULL_HANDLE, image_view, bound_layout);
        }
    }

    // On a plan hit binding.unified is not advanced past the image arrays and
    // drifts for the rest of the bind; its only consumers are the dstBinding
    // stores the same gate skips, so any new consumer must restore the walk.
    if (!plan_hit_) {
        u32 image_info_idx = first_image_idx;
        u32 image_binding_idx = 0;
        for (u32 array_size : image_descriptor_array_sizes) {
            const auto& [_, desc] = image_bindings[image_binding_idx];
            const bool is_storage = desc.type == VideoCore::TextureCache::BindingType::Storage;
            auto& set_write = set_writes.Next();
            set_write.dstSet = VK_NULL_HANDLE;
            set_write.dstBinding = binding.unified;
            set_write.dstArrayElement = 0;
            set_write.descriptorCount = array_size;
            set_write.descriptorType =
                is_storage ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage;
            set_write.pImageInfo = &image_infos[image_info_idx];

            image_info_idx += array_size;
            image_binding_idx += array_size;
            binding.unified += array_size;
        }
    }

    // Both taken after the image writes have finished advancing binding.unified
    // and appending to image_infos.
    const u32 first_sampler_info = static_cast<u32>(image_infos.size());
    const u32 first_sampler_binding = binding.unified;
    const auto& ta_bc_base = CacheRegs().ta_bc_base;
    for (u32 smp_i = 0; smp_i < stage.samplers.size(); ++smp_i) {
        const auto& sampler = stage.samplers[smp_i];
        auto ssharp = active_stage_view_
                          ? std::bit_cast<AmdGpu::Sampler>(
                                active_stage_view_->smp_slots[active_stage_view_->stage_smp_base +
                                                                smp_i]
                                    .ssharp_raw)
                          : sampler.GetSharp(stage);
        if (!ssharp.Valid() || (ssharp.border_color_type.Value() == AmdGpu::BorderColor::Custom &&
                                ta_bc_base.Address() == 0)) {
            LOG_WARNING(Render_Vulkan,
                        "Rejecting invalid S# max_aniso={}, filter_mode={}, mip_filter={}, "
                        "border_color_type={}, border_color_base={:#x}",
                        static_cast<u32>(ssharp.max_aniso.Value()),
                        static_cast<u32>(ssharp.filter_mode.Value()),
                        static_cast<u32>(ssharp.mip_filter.Value()),
                        static_cast<u32>(ssharp.border_color_type.Value()),
                        ta_bc_base.Address());
            ssharp = AmdGpu::Sampler{};
        }
        const auto vk_sampler = texture_cache.GetSampler(ssharp, ta_bc_base, sampler.is_depth);
        AppendImageInfo(image_infos, vk_sampler, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
    }
    if (active_stage_view_) {
        active_stage_view_->stage_img_base += static_cast<u32>(stage.images.size());
        active_stage_view_->stage_smp_base += static_cast<u32>(stage.samplers.size());
    }

    // Each spanned binding is a descriptorCount-1 eSampler with this stage's flags.
    // descriptorCount 0 is illegal, hence the !empty() guard.
    binding.unified += static_cast<u32>(stage.samplers.size());
    if (!plan_hit_ && !stage.samplers.empty()) {
        auto& set_write = set_writes.Next();
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = first_sampler_binding;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = static_cast<u32>(stage.samplers.size());
        set_write.descriptorType = vk::DescriptorType::eSampler;
        set_write.pImageInfo = image_infos.data() + first_sampler_info;
    }
}

// ---- BeginRendering skip cache -------------------------------------------

// Veto buckets for the BR guard chain (named per cache, reported in SESSION).
enum BrVeto : u8 {
    BrVetoMetaClear = 0,
    BrVetoUid = 1,
    BrVetoRegistered = 2,
    BrVetoRebind = 3,
    BrVetoBacking = 4,
    BrVetoLayout = 5,
    BrVetoSubres = 6,
    BrVetoCtlBits = 7,
};

bool Rasterizer::BrGuardAttachment(const BrAttachmentGuard& g,
                                   VideoCore::Skipcache::CacheCounters& ctr) {
    // 1. Armed meta clear: compute clear shaders and FillBuffer arm CMASK/HTILE
    //    without any register write; the stamp cannot see them (read-only).
    if (g.meta_addr && texture_cache.IsMetaCleared(g.meta_addr, g.base_layer)) {
        ++ctr.veto[BrVetoMetaClear];
        return false;
    }
    if (!g.image_id) {
        return true; // masked slot
    }
    auto& image = texture_cache.GetImage(g.image_id);
    if (image.image_uid != g.image_uid) {
        ++ctr.veto[BrVetoUid];
        return false;
    }
    if (False(image.flags & VideoCore::ImageFlagBits::Registered)) {
        // Deleted-but-slot-not-yet-erased (the chance-overlap FreeImage path).
        ++ctr.veto[BrVetoRegistered];
        return false;
    }
    if (image.binding.needs_rebind) {
        ++ctr.veto[BrVetoRebind];
        return false;
    }
    if (static_cast<const void*>(image.backing) != g.backing) {
        // Backing swaps from copy/download paths that pipeline equality never
        // covered.
        ++ctr.veto[BrVetoBacking];
        return false;
    }
    if (image.backing->state.layout != g.expected_layout ||
        image.backing->state.access_mask != g.expected_access) {
        ++ctr.veto[BrVetoLayout];
        return false;
    }
    if (!image.backing->subresource_states.empty()) {
        // Ranged verify: every [mip][layer] in the cached view range must match
        // (partial-view render targets, e.g. cascade shadow slices).
        const u32 layers = image.info.resources.layers;
        for (u32 mip = g.base_level; mip < g.base_level + g.num_levels; ++mip) {
            for (u32 layer = g.base_layer; layer < g.base_layer + g.num_layers; ++layer) {
                const size_t idx = size_t(mip) * layers + layer;
                if (idx >= image.backing->subresource_states.size()) {
                    ++ctr.veto[BrVetoSubres];
                    return false;
                }
                const auto& st = image.backing->subresource_states[idx];
                if (st.layout != g.expected_layout || st.access_mask != g.expected_access) {
                    ++ctr.veto[BrVetoSubres];
                    return false;
                }
            }
        }
    }
    return true;
}

bool Rasterizer::BrProbe(const VideoCore::Skipcache::DrawToken& token,
                         const GraphicsPipeline* pipeline) {
    using namespace VideoCore::Skipcache;
    auto& ctr = Skipcache::Framework::Instance().Counters(CacheId::BeginRendering);
    const auto& c = br_cache_;
    if (!c.valid) {
        ++ctr.miss_cold;
        return false;
    }
    if (rt_state_stamp_ ? br_mrt_mask_ != pipeline->GetGraphicsKey().mrt_mask ||
                              br_color_samples_ != pipeline->GetGraphicsKey().color_samples
                        : c.pipeline != pipeline) { // the pointer is compared, never dereferenced
        ++ctr.miss_key;
        return false;
    }
    if (c.token.reg_stamp != token.reg_stamp) {
        ++ctr.miss_gen[LaneReg];
        return false;
    }
    if (c.token.tick != token.tick) {
        ++ctr.miss_gen[LaneTick];
        return false;
    }
    const bool mem_moved = c.token.mem_gen != token.mem_gen;
    if (mem_moved && !br_mem_fast_state_) {
        ++ctr.miss_gen[LaneMem];
        return false;
    }
    if (c.token.tex_gen != token.tex_gen) {
        ++ctr.miss_gen[LaneTex];
        return false;
    }
    if (c.token.pipe_gen != token.pipe_gen) {
        ++ctr.miss_gen[LanePipe];
        return false;
    }
    if (c.token.img_dirty_gen != token.img_dirty_gen) {
        ++ctr.miss_gen[LaneImgDirty];
        return false;
    }
    if (rt_state_stamp_) {
        // The control bits the body reads, and its one non-register input:
        // whether this draw binds a colour target as a texture. Each input
        // is counted on its own for the BRRT line.
        const auto& regs = CacheRegs();
        const bool depth_moved =
            ((std::bit_cast<u32>(regs.depth_control) ^ br_depth_bits_) & kRtDepthControlBits) != 0;
        const bool color_moved =
            ((std::bit_cast<u32>(regs.color_control) ^ br_color_bits_) & kRtColorControlBits) != 0;
        const bool fbl_moved = draw_samples_target_ != c.attachment_feedback_loop;
        if (depth_moved || color_moved || fbl_moved) {
            br_veto_depth_ += depth_moved;
            br_veto_color_ += color_moved;
            br_veto_fbl_ += fbl_moved;
            ++ctr.veto[BrVetoCtlBits];
            return false;
        }
    }
    if (mem_moved) {
        // The body's one memory input is UpdateImage on each attachment; its
        // no-op tier is decided by the image word alone, so read that word
        // per attachment in place of the global generation. After the tex
        // lane: the slot identities behind the guards are certified.
        for (u32 cb = 0; cb < c.cb_count; ++cb) {
            const auto id = c.cb_guard[cb].image_id;
            if (id && !texture_cache.IsImageUpdateNoop(id, token.tick)) {
                ++ctr.miss_gen[LaneMem];
                return false;
            }
        }
        if (c.has_db && !texture_cache.IsImageUpdateNoop(c.db_guard.image_id, token.tick)) {
            ++ctr.miss_gen[LaneMem];
            return false;
        }
        br_cache_.token.mem_gen = token.mem_gen;
        ++br_mem_recert_;
    }
    // Generation short-circuit: with the meta and layout lanes unchanged
    // since the last populate or verified pass, every per-attachment guard
    // below would pass identically (arming is meta_gen; uid/Registered/
    // rebind/backing identity are tex_gen in the token; layout, access,
    // subresource states and backing swaps are layout_gen). Three compares
    // replace the guard loop.
    auto& gens = Skipcache::Framework::Instance().Gens();
    if (c.meta_gen == gens.meta_gen && c.layout_gen == gens.layout_gen) {
        return true;
    }
    for (u32 cb = 0; cb < c.cb_count; ++cb) {
        if (!BrGuardAttachment(c.cb_guard[cb], ctr)) {
            return false;
        }
    }
    if (c.has_db && !BrGuardAttachment(c.db_guard, ctr)) {
        return false;
    }
    // The guard loop passed against the live world: re-stamp so subsequent
    // stamp-equal draws take the three-compare exit.
    br_cache_.meta_gen = gens.meta_gen;
    br_cache_.layout_gen = gens.layout_gen;
    return true;
}

const RenderState& Rasterizer::BrReplay(const GraphicsPipeline* pipeline) {
    // Consumed hit: replay the clear-free snapshot. The sample guard mirrors
    // the callee's early return from the image's own line: the callee reads
    // the last field of the 528-byte backing, which nothing else on the draw
    // path touches, so the every-draw re-assertion stays without the miss.
    const auto& key = pipeline->GetGraphicsKey();
    for (u32 cb = 0; cb < br_cache_.cb_count; ++cb) {
        const auto& g = br_cache_.cb_guard[cb];
        if (g.image_id) {
            auto& image = texture_cache.GetImage(g.image_id);
            const u32 samples = key.color_samples[cb];
            if (image.backing_num_samples != samples) {
                runtime.SetBackingSamples(&image, samples);
            }
        }
    }
    attachment_feedback_loop = br_cache_.attachment_feedback_loop;
    return br_cache_.state;
}

void Rasterizer::BrVerify(const RenderState& fresh, const VideoCore::Skipcache::DrawToken& token) {
    using namespace VideoCore::Skipcache;
    auto& sc = Skipcache::Framework::Instance();
    constexpr auto kBR = CacheId::BeginRendering;
    // Attributed sub-checks first (they name the leaked invalidation channel),
    // then the whole-struct closer. The snapshot is clear-free by refusal, so
    // a fresh clear flag on a would-hit IS the caught bug (raw compare).
    const char* diff = nullptr;
    for (u32 cb = 0; cb < fresh.num_color_attachments && !diff; ++cb) {
        if (fresh.color_attachments[cb].is_clear) {
            diff = "fresh color clear under would-hit (leaked arming channel)";
        }
    }
    if (!diff && (fresh.depth_stencil_attachment.depth_clear ||
                  fresh.depth_stencil_attachment.stencil_clear)) {
        diff = "fresh depth/stencil clear under would-hit";
    }
    if (!diff && (fresh.width != br_cache_.state.width || fresh.height != br_cache_.state.height ||
                  fresh.num_layers != br_cache_.state.num_layers ||
                  fresh.num_color_attachments != br_cache_.state.num_color_attachments)) {
        diff = "dims/counts";
    }
    if (!diff && !(fresh == br_cache_.state)) {
        diff = "whole-struct";
    }
    if (!diff && attachment_feedback_loop != br_cache_.attachment_feedback_loop) {
        diff = "attachment_feedback_loop";
    }
    if (!diff) {
        sc.RecordVerifyClean(kBR);
        return;
    }
    // Racing cross-thread invalidation between hit-check and compare is an
    // abort, not a divergence.
    const DrawToken t2 = sc.Capture(RtLaneStamp(), scheduler.CurrentTick());
    if (t2.mem_gen != token.mem_gen || t2.tex_gen != token.tex_gen ||
        t2.pipe_gen != token.pipe_gen) {
        sc.RecordVerifyAborted(kBR);
        br_cache_.valid = false;
        return;
    }
    sc.RecordDivergence(kBR, diff);
    br_cache_.valid = false;
}

void Rasterizer::BrPopulate(const RenderState& fresh, const VideoCore::Skipcache::DrawToken& token,
                            const GraphicsPipeline* pipeline) {
    using namespace VideoCore::Skipcache;
    auto& sc = Skipcache::Framework::Instance();
    auto& ctr = sc.Counters(CacheId::BeginRendering);
    // Self-invalidate first: any early exit leaves the cache off.
    br_cache_.valid = false;
    // Canonicalize-by-refusal: never store a snapshot carrying any clear flag.
    // The consumed-CMASK populating draw is skipped (one draw of lost populate
    // per pass); level-triggered register clears keep the flags set every draw
    // and are therefore never populated while armed.
    for (u32 cb = 0; cb < fresh.num_color_attachments; ++cb) {
        if (fresh.color_attachments[cb].is_clear) {
            ++ctr.populate_refused;
            return;
        }
    }
    if (fresh.depth_stencil_attachment.depth_clear ||
        fresh.depth_stencil_attachment.stencil_clear) {
        ++ctr.populate_refused;
        return;
    }
    // Capture per-attachment guards from post-Transit live state.
    br_cache_.cb_count = fresh.num_color_attachments;
    const auto& regs = CacheRegs();
    const auto fill = [this](BrAttachmentGuard& g, VideoCore::ImageId image_id,
                             const VideoCore::TextureCache::ImageDesc& desc, VAddr meta_addr) {
        auto& image = texture_cache.GetImage(image_id);
        g.meta_addr = meta_addr;
        g.image_id = image_id;
        g.image_uid = image.image_uid;
        g.backing = image.backing;
        g.expected_layout = image.backing->state.layout;
        g.expected_access = image.backing->state.access_mask;
        g.base_level = desc.view_info.range.base.level;
        g.base_layer = desc.view_info.range.base.layer;
        g.num_levels = desc.view_info.range.extent.levels;
        g.num_layers = desc.view_info.range.extent.layers;
    };
    for (u32 cb = 0; cb < fresh.num_color_attachments; ++cb) {
        auto& g = br_cache_.cb_guard[cb];
        g = {};
        const auto& [image_id, desc] = cb_descs[cb];
        if (!image_id) {
            continue;
        }
        if (br_readback_gate_) {
            const auto& image = texture_cache.GetImage(image_id);
            if (!image.info.props.is_tiled || image.info.size.width <= 8) {
                ++ctr.populate_refused;
                return;
            }
        }
        const auto& col_buf = regs.color_buffers[cb];
        fill(g, image_id, desc, col_buf.info.fast_clear ? col_buf.CmaskAddress() : 0);
    }
    br_cache_.has_db = bool(db_desc.image_id);
    if (br_cache_.has_db) {
        auto& g = br_cache_.db_guard;
        const auto& [image_id, desc] = db_desc;
        fill(g, image_id, desc, regs.depth_htile_data_base.GetAddress());
    }
    br_cache_.pipeline = pipeline;
    const auto& key = pipeline->GetGraphicsKey();
    br_mrt_mask_ = key.mrt_mask;
    br_color_samples_ = key.color_samples;
    br_depth_bits_ = std::bit_cast<u32>(regs.depth_control) & kRtDepthControlBits;
    br_color_bits_ = std::bit_cast<u32>(regs.color_control) & kRtColorControlBits;
    // The refused or invalid snapshot is still in place: a byte-equal rebuild
    // is a miss whose cause the body could not see. Consumed by the BRRT line;
    // is_rendering is read after the body's Transits.
    const bool same = fresh == br_cache_.state;
    br_same_state_ += same;
    br_same_open_ += same && scheduler.IsRendering();
    br_cache_.state = fresh;
    br_cache_.attachment_feedback_loop = attachment_feedback_loop;
    const auto& gens = sc.Gens();
    br_cache_.meta_gen = gens.meta_gen;
    br_cache_.layout_gen = gens.layout_gen;
    // Commit re-check: a cross-thread invalidation landing mid-build forces
    // the next probe to miss (seqlock consumer side).
    const DrawToken t2 = sc.Capture(RtLaneStamp(), scheduler.CurrentTick());
    if (t2.mem_gen != token.mem_gen || t2.tex_gen != token.tex_gen ||
        t2.pipe_gen != token.pipe_gen) {
        return; // br_cache_.valid stays false
    }
    br_cache_.token = token;
    br_cache_.valid = true;
    sc.NotifyPopulated(VideoCore::Skipcache::CacheId::BeginRendering);
}

const RenderState& Rasterizer::BeginRendering(const GraphicsPipeline* pipeline) {
    using VideoCore::Skipcache::CacheId;
    using VideoCore::Skipcache::DrawToken;
    auto& skipcache = VideoCore::Skipcache::Framework::Instance();
    const bool br_probing = skipcache.Active() && skipcache.ShouldProbe(CacheId::BeginRendering);
    DrawToken br_token{};
    bool br_would_hit = false;
    if (br_probing) {
        auto& ctr = skipcache.Counters(CacheId::BeginRendering);
        ++ctr.eligible;
        const bool timed = skipcache.SampleTimer(CacheId::BeginRendering);
        const u64 t0 = timed ? skipcache.Now() : 0;
        br_token = skipcache.Capture(RtLaneStamp(), scheduler.CurrentTick());
        br_would_hit = BrProbe(br_token, pipeline);
        if (timed) {
            ctr.guard_ns += skipcache.CorrectSample(skipcache.Now() - t0);
            ++ctr.guard_samples;
        }
        if (br_would_hit) {
            ++ctr.hits;
            if (skipcache.MayConsume(CacheId::BeginRendering) &&
                !skipcache.ShouldVerify(CacheId::BeginRendering)) {
                glue_br_ok_ = true;
                return BrReplay(pipeline);
            }
        }
    }
    const bool br_timed_miss =
        br_probing && !br_would_hit && skipcache.SampleTimer(CacheId::BeginRendering);
    const u64 br_miss_t0 = br_timed_miss ? skipcache.Now() : 0;

    attachment_feedback_loop = false;
    const auto& regs = CacheRegs();
    const auto& key = pipeline->GetGraphicsKey();
    // fresh_state_ is reused, so the reset is load-bearing: it zeroes the colour slots at and past
    // num_color_attachments (the producer invariant in vk_scheduler.h) and the depth attachment's
    // has_depth/depth_clear/has_stencil/stencil_clear, which are written only under
    // DepthValid()/StencilValid().
    RenderState& state = fresh_state_;
    state = {};
    state.width = instance.GetMaxFramebufferWidth();
    state.height = instance.GetMaxFramebufferHeight();
    state.num_layers = std::numeric_limits<u16>::max();
    state.num_color_attachments = std::bit_width(key.mrt_mask);
    for (auto cb = 0u; cb < state.num_color_attachments; ++cb) {
        auto& [image_id, desc] = cb_descs[cb];
        if (!image_id) {
            continue;
        }
        auto* image = &texture_cache.GetImage(image_id);
        if (image->binding.needs_rebind) {
            image_id = bound_images.emplace_back(texture_cache.FindImage(desc));
            image = &texture_cache.GetImage(image_id);
        }
        texture_cache.MaybeUpdateImage(image_id, VideoCore::RefreshSite::RT);
        if (cb == 0 && fg_hudless_pending_addr_ != 0 && !fg_hudless_captured_ &&
            image->info.guest_address == fg_hudless_pending_addr_) {
            fg_hudless_pending_id_ = image_id;
            fg_hudless_pending_uid_ = image->image_uid;
        }
        if (const u32 samples = key.color_samples[cb]; image->backing_num_samples != samples) {
            runtime.SetBackingSamples(image, samples);
        }
        const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
        buffer_cache.InvalidateC52fDedupRange(image->info.ResidentAddress(),
                                              image->info.ResidentSize());
        const auto slice = image_view.info.range.base.layer;
        const auto mip = image_view.info.range.base.level;

        const auto& col_buf = regs.color_buffers[cb];
        const VAddr cmask_addr = col_buf.info.fast_clear ? col_buf.CmaskAddress() : 0;
        const bool is_clear = cmask_addr && texture_cache.IsMetaCleared(cmask_addr, slice);
        if (cmask_addr) {
            texture_cache.TouchMeta(cmask_addr, slice, false);
        }

        if (image->binding.is_bound) {
            ASSERT_MSG(!image->binding.force_general,
                       "Having image both as storage and render target is unsupported");
            const auto spec = FeedbackLoopTransitArgs(
                instance.IsAttachmentFeedbackLoopLayoutSupported(), true, false);
            if (runtime.Transit(image, spec.layout, spec.stage, spec.access)) {
                needs_barrier = true;
                VideoCore::g_perf_stats.rt_img_fbl.fetch_add(1, std::memory_order_relaxed);
            }
            attachment_feedback_loop = true;
        } else {
            if (runtime.Transit(image, vk::ImageLayout::eColorAttachmentOptimal,
                                vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                vk::AccessFlagBits2::eColorAttachmentWrite |
                                    vk::AccessFlagBits2::eColorAttachmentRead,
                                desc.view_info.range)) {
                needs_barrier = true;
                VideoCore::g_perf_stats.rt_img_rt.fetch_add(1, std::memory_order_relaxed);
            }
        }

        state.width = std::min<u32>(state.width, std::max(image->info.size.width >> mip, 1u));
        state.height = std::min<u32>(state.height, std::max(image->info.size.height >> mip, 1u));
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);

        const auto clear_value =
            is_clear ? LiverpoolToVK::ColorBufferClearValue(col_buf) : vk::ClearValue{};
        auto& attachment = state.color_attachments[cb];
        attachment.image_view = *image_view.image_view;
        attachment.image_layout = image->backing->state.layout;
        attachment.clear_value = clear_value.color.uint32;
        attachment.is_clear = is_clear;

        image->usage.render_target = 1u;
    }

    if (auto image_id = db_desc.image_id; image_id) {
        auto& desc = db_desc.desc;
        const auto htile_address = regs.depth_htile_data_base.GetAddress();
        const auto& image_view = texture_cache.FindDepthTarget(image_id, desc);
        auto& image = texture_cache.GetImage(image_id);
        buffer_cache.InvalidateC52fDedupRange(image.info.ResidentAddress(),
                                              image.info.ResidentSize());

        const auto slice = image_view.info.range.base.layer;
        const bool is_depth_clear =
            (regs.depth_render_control.depth_clear_enable && regs.depth_control.depth_enable &&
             regs.depth_control.depth_write_enable) ||
            texture_cache.IsMetaCleared(htile_address, slice);
        const bool is_stencil_clear = regs.depth_render_control.stencil_clear_enable;
        texture_cache.TouchMeta(htile_address, slice, false);
        ASSERT(desc.view_info.range.extent.levels == 1 && !image.binding.needs_rebind);

        const bool has_stencil = image.info.props.has_stencil;
        const auto rw_layout = has_stencil ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                                           : vk::ImageLayout::eDepthAttachmentOptimal;
        auto new_layout = rw_layout;
        if (!desc.view_info.is_storage) {
            // Stay in the read/write attachment layout when depth writes are disabled unless the
            // depth buffer is also bound as a shader texture, avoiding needless renderpass breaks.
            bool already_rw = false;
            if (!image.binding.is_bound) {
                const auto& sub_states = image.backing->subresource_states;
                if (sub_states.empty()) {
                    already_rw = image.backing->state.layout == rw_layout;
                } else {
                    already_rw = true;
                    const u32 layers = image.info.resources.layers;
                    const auto& range = desc.view_info.range;
                    for (u32 mip = range.base.level;
                         mip < range.base.level + range.extent.levels && already_rw; ++mip) {
                        for (u32 layer = range.base.layer;
                             layer < range.base.layer + range.extent.layers; ++layer) {
                            const size_t idx = size_t{mip} * layers + layer;
                            if (idx >= sub_states.size() || sub_states[idx].layout != rw_layout) {
                                already_rw = false;
                                break;
                            }
                        }
                    }
                }
            }
            if (already_rw) {
                VideoCore::g_perf_stats.rt_db_kept_rw.fetch_add(1, std::memory_order_relaxed);
            } else {
                const bool stencil_write = has_stencil && regs.depth_control.stencil_enable;
                new_layout = stencil_write ? vk::ImageLayout::eDepthReadOnlyStencilAttachmentOptimal
                             : has_stencil ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                           : vk::ImageLayout::eDepthReadOnlyOptimal;
            }
        }
        if (runtime.Transit(&image, new_layout,
                            vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                vk::PipelineStageFlagBits2::eLateFragmentTests,
                            vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
                                vk::AccessFlagBits2::eDepthStencilAttachmentRead,
                            desc.view_info.range)) {
            needs_barrier = true;
            VideoCore::g_perf_stats.rt_img_db.fetch_add(1, std::memory_order_relaxed);
        }

        state.width = std::min<u32>(state.width, image.info.size.width);
        state.height = std::min<u32>(state.height, image.info.size.height);
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);

        auto& attachment = state.depth_stencil_attachment;
        attachment.image_view = *image_view.image_view;
        attachment.image_layout = image.backing->state.layout;
        attachment.clear_value = {};
        attachment.is_clear = 0;

        if (regs.depth_buffer.DepthValid()) {
            attachment.clear_value[0] = is_depth_clear ? std::bit_cast<u32>(regs.depth_clear) : 0u;
            attachment.has_depth = true;
            attachment.depth_clear = is_depth_clear;
        }
        if (regs.depth_buffer.StencilValid()) {
            attachment.clear_value[1] = is_stencil_clear ? regs.stencil_clear : 0u;
            attachment.has_stencil = true;
            attachment.stencil_clear = is_stencil_clear;
        }

        image.usage.depth_target = true;
    }

    if (state.num_layers == std::numeric_limits<u16>::max()) {
        state.num_layers = 1;
    }

    if (br_probing) {
        auto& ctr = skipcache.Counters(CacheId::BeginRendering);
        if (br_timed_miss) {
            ctr.miss_ns += skipcache.CorrectSample(skipcache.Now() - br_miss_t0);
            ++ctr.miss_samples;
        }
        if (!br_would_hit) {
            BrPopulate(state, br_token, pipeline);
        } else if (skipcache.GetState(CacheId::BeginRendering) !=
                   VideoCore::Skipcache::State::Learning) {
            BrVerify(state, br_token);
        }
    }
    glue_br_ok_ = glue_mode_ != 0 && br_probing && br_cache_.valid &&
                  skipcache.MayConsume(CacheId::BeginRendering);
    return state;
}

void Rasterizer::Resolve() {
    const auto& regs = CacheRegs();
    const auto& mrt0_hint = CacheCbExtent()[0];
    const auto& mrt1_hint = CacheCbExtent()[1];
    VideoCore::TextureCache::ImageDesc mrt0_desc{regs.color_buffers[0], mrt0_hint};
    VideoCore::TextureCache::ImageDesc mrt1_desc{regs.color_buffers[1], mrt1_hint};
    auto& mrt0_image = texture_cache.GetImage(texture_cache.FindImage(mrt0_desc, true));
    auto& mrt1_image = texture_cache.GetImage(texture_cache.FindImage(mrt1_desc, true));

    ScopeMarkerBegin(fmt::format("Resolve:MRT0={:#x}:MRT1={:#x}",
                                 regs.color_buffers[0].Address(),
                                 regs.color_buffers[1].Address()));
    runtime.ResolveImage(&mrt0_image, &mrt1_image, mrt0_desc.view_info.range,
                         mrt1_desc.view_info.range);
    buffer_cache.InvalidateC52fDedupRange(mrt1_image.info.ResidentAddress(),
                                          mrt1_image.info.ResidentSize());
    ScopeMarkerEnd();
}

void Rasterizer::DepthStencilCopy(bool is_depth, bool is_stencil) {
    auto& regs = CacheRegs();
    const auto& db_extent = CacheDbExtent();

    auto read_desc = VideoCore::TextureCache::ImageDesc(
        regs.depth_buffer, regs.depth_view, regs.depth_control,
        regs.depth_htile_data_base.GetAddress(), db_extent, false);
    auto write_desc = VideoCore::TextureCache::ImageDesc(
        regs.depth_buffer, regs.depth_view, regs.depth_control,
        regs.depth_htile_data_base.GetAddress(), db_extent, true);

    auto& read_image = texture_cache.GetImage(texture_cache.FindImage(read_desc));
    const auto write_id = texture_cache.FindImage(write_desc);
    auto& write_image = texture_cache.GetImage(write_id);
    // The copy destination is never bound as a target, so its stencil plane is linked here.
    texture_cache.AssociateStencil(write_id, write_desc.Info());

    VideoCore::SubresourceRange sub_range;
    sub_range.base.layer = regs.depth_view.slice_start;
    sub_range.extent.layers = regs.depth_view.NumSlices() - sub_range.base.layer;

    ScopeMarkerBegin(fmt::format(
        "DepthStencilCopy:DR={:#x}:SR={:#x}:DW={:#x}:SW={:#x}", regs.depth_buffer.DepthAddress(),
        regs.depth_buffer.StencilAddress(), regs.depth_buffer.DepthWriteAddress(),
        regs.depth_buffer.StencilWriteAddress()));

    runtime.CopyDepthStencil(&read_image, &write_image, sub_range);
    buffer_cache.InvalidateC52fDedupRange(write_image.info.ResidentAddress(),
                                          write_image.info.ResidentSize());

    ScopeMarkerEnd();
}

void Rasterizer::FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds) {
    if (cp_stage_stream_ && !Core::MemoryManager::OnCacheThreadFast()) {
        const bool fprof = front_prof_active_ && Core::MemoryManager::OnGpuThreadFast();
        const u64 fd0 = fprof ? Common::FencedRDTSC() : 0;
        const u64 syn0 = fprof ? front_prof_cur_.syn_ticks : 0;
        if (!is_gds && !IsMapped(address, num_bytes)) {
            RunOnCacheThreadSync([&] { FillBuffer(address, num_bytes, value, is_gds); },
                                 SyncWaitSite::DmaUnmapped);
            if (fprof) {
                const u64 dt = Common::FencedRDTSC() - fd0;
                const u64 syn_dt = front_prof_cur_.syn_ticks - syn0;
                front_prof_cur_.dma_ticks += dt > syn_dt ? (dt - syn_dt) : 0;
            }
            return;
        }
        if (!is_gds) {
            front_pending_dma_copy_ = true;
        }
        u8* dst =
            cp_stage_stream_->BeginPacket(CpStageOp::DmaFillBuffer, sizeof(CpDmaFillPayload));
        const CpDmaFillPayload payload{address, num_bytes, value, static_cast<u8>(is_gds)};
        std::memcpy(dst, &payload, sizeof(payload));
        cp_stage_stream_->CommitPacket(!in_packet_run_);
        if (fprof) {
            front_prof_cur_.dma_ticks += Common::FencedRDTSC() - fd0;
        }
        return;
    }
    scheduler.ResumeAsync();
    ScopedCpBucket cp_scope{cp_prof_active_, cp_prof_cur_.copy_fill_ticks};
    ASSERT_MSG(address % 4 == 0 && num_bytes % 4 == 0,
               "FillBuffer address and size must be a multiple of 4 bytes");
    if (!is_gds) {
        texture_cache.ClearMeta(address);
        if (!cp_async_ && !buffer_cache.IsRegionGpuModified(address, num_bytes)) {
            VideoCore::StreamCopyLane::Instance().DrainProducer();
            u32* buffer = std::bit_cast<u32*>(address);
            std::fill(buffer, buffer + (num_bytes / sizeof(u32)), value);
            return;
        }
    }
    const auto [buffer, offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (is_gds) {
            return {buffer_cache.GetGdsBuffer(), address};
        }
        buffer_cache.SetWriteSourceDebug(3, value);
        return buffer_cache.ObtainBuffer(address, num_bytes,
                                         VideoCore::ObtainBufferFlags::IsWritten);
    }();
    runtime.FillBuffer(buffer, offset, num_bytes, value);
}

void Rasterizer::CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds) {
    if (cp_stage_stream_ && !Core::MemoryManager::OnCacheThreadFast()) {
        const bool fprof = front_prof_active_ && Core::MemoryManager::OnGpuThreadFast();
        const u64 fd0 = fprof ? Common::FencedRDTSC() : 0;
        const u64 syn0 = fprof ? front_prof_cur_.syn_ticks : 0;
        if ((!dst_gds && !IsMapped(dst, num_bytes)) || (!src_gds && !IsMapped(src, num_bytes))) {
            RunOnCacheThreadSync([&] { CopyBuffer(dst, src, num_bytes, dst_gds, src_gds); },
                                 SyncWaitSite::DmaUnmapped);
            if (fprof) {
                const u64 dt = Common::FencedRDTSC() - fd0;
                const u64 syn_dt = front_prof_cur_.syn_ticks - syn0;
                front_prof_cur_.dma_ticks += dt > syn_dt ? (dt - syn_dt) : 0;
            }
            return;
        }
        if (!src_gds || !dst_gds) {
            front_pending_dma_copy_ = true;
        }
        u8* out = cp_stage_stream_->BeginPacket(CpStageOp::DmaCopyBuffer, sizeof(CpDmaCopyPayload));
        const CpDmaCopyPayload payload{dst, src, num_bytes, static_cast<u8>(dst_gds),
                                       static_cast<u8>(src_gds)};
        std::memcpy(out, &payload, sizeof(payload));
        cp_stage_stream_->CommitPacket(!in_packet_run_);
        if (fprof) {
            front_prof_cur_.dma_ticks += Common::FencedRDTSC() - fd0;
        }
        return;
    }
    scheduler.ResumeAsync();
    ScopedCpBucket cp_scope{cp_prof_active_, cp_prof_cur_.copy_fill_ticks};
    if (!dst_gds && !cp_async_ && !buffer_cache.IsRegionGpuModified(dst, num_bytes)) {
        if (!src_gds && !buffer_cache.IsRegionGpuModified(src, num_bytes) &&
            !texture_cache.FindImageFromRange(src, num_bytes)) {
            // Both buffers were not transferred to GPU yet. Can safely copy in host memory, once
            // the lane has read what earlier draws queued, as CpWriteOrCopy does.
            VideoCore::StreamCopyLane::Instance().DrainProducer();
            std::memcpy(std::bit_cast<void*>(dst), std::bit_cast<void*>(src), num_bytes);
            return;
        }
    }
    texture_cache.InvalidateMemoryFromGPU(dst, num_bytes, 0, 3);
    const auto* gds_buffer = buffer_cache.GetGdsBuffer();
    const auto [src_buffer, src_offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (src_gds) {
            return {gds_buffer, src};
        }
        return buffer_cache.ObtainBuffer(src, num_bytes,
                                         VideoCore::ObtainBufferFlags::IsTexelBuffer);
    }();
    const auto [dst_buffer, dst_offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (dst_gds) {
            return {gds_buffer, dst};
        }
        buffer_cache.SetWriteSourceDebug(4, src);
        return buffer_cache.ObtainBuffer(dst, num_bytes,
                                         VideoCore::ObtainBufferFlags::IsWritten |
                                             VideoCore::ObtainBufferFlags::IsTexelBuffer);
    }();
    const vk::BufferCopy copy = {
        .srcOffset = src_offset,
        .dstOffset = dst_offset,
        .size = num_bytes,
    };
    runtime.CopyBuffer(src_buffer, dst_buffer, std::span{&copy, 1});
    VideoCore::g_perf_stats.RecordCopyBufferSite(1, num_bytes);
}

u32 Rasterizer::ReadDataFromGds(u32 gds_offset) {
    if (cp_stage_stream_ && !Core::MemoryManager::OnCacheThreadFast()) {
        u32 value = 0;
        RunOnCacheThreadSync(
            [&] {
                FinishOnCacheThread();
                auto* gds_buf = buffer_cache.GetGdsBuffer();
                std::memcpy(&value, gds_buf->mapped_data.data() + gds_offset, sizeof(u32));
            },
            SyncWaitSite::GdsRead);
        return value;
    }
    auto* gds_buf = buffer_cache.GetGdsBuffer();
    u32 value;
    std::memcpy(&value, gds_buf->mapped_data.data() + gds_offset, sizeof(u32));
    return value;
}

bool Rasterizer::InvalidateMemory(VAddr addr, u64 size, bool assume_locks) {
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    buffer_cache.InvalidateMemory(addr, size, assume_locks);
    texture_cache.InvalidateMemory(addr, size);
    Skipcache::Framework::Instance().BumpMemGen();
    return true;
}

bool Rasterizer::TryCpWriteBacking(VAddr, const void*, u64) {
    // The sparse buffer manager cannot keep a CPU write's watcher armed, so
    // CP writes take the plain store and its fault.
    return false;
}

bool Rasterizer::ReadMemory(VAddr addr, u64 size, bool assume_locks) {
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    buffer_cache.ReadMemory(addr, size, false, false, assume_locks);
    Skipcache::Framework::Instance().BumpMemGen();
    return true;
}

bool Rasterizer::TryHandleDisjointReadFault(void* context, VAddr addr) noexcept {
    if (!buffer_cache.IsReadbackSubpageEnabled() || Core::MemoryManager::OnCacheThreadFast()) {
        return false;
    }
    if (!buffer_cache.HasSubpageWatch(addr & ~VideoCore::SubpageWatchTable::kPageMask)) {
        return false;
    }
    if (!IsMapped(addr, 1)) {
        return false;
    }
    return VideoCore::TryEmulateDisjointRead(context, addr, buffer_cache, *memory, perf_log_);
}

// Async-signal-safe per-thread cache of positive IsMapped intervals; no lock on the
// fast path. Map/Unmap bump the generation (release), an acquire load drops stale hits.
SHAD_NO_INLINE bool Rasterizer::IsMappedWorker(VAddr addr, u64 size) {
    const VAddr query_end = addr + size;
    thread_local std::array<MappedCacheEntry, kMappedCacheSize> tls_cache{};
    thread_local u64 tls_gen = ~u64{0};
    const bool cache_active = Skipcache::Framework::Instance().Active();
    if (cache_active) {
        const u64 cur_gen = mapped_ranges_gen_.load(std::memory_order_acquire);
        if (cur_gen == tls_gen) [[likely]] {
            for (const auto& e : tls_cache) {
                if (addr >= e.base && query_end <= e.limit) {
                    return true;
                }
            }
        } else {
            tls_cache.fill({0, 0});
            tls_gen = cur_gen;
        }
    }

    Common::RecursiveSharedLock lock{mapped_ranges_mutex};
    const auto it = mapped_ranges.find(addr);
    if (it == mapped_ranges.end()) {
        return false;
    }
    const VAddr lo = it->lower();
    const VAddr hi = it->upper();
    if (query_end > hi) {
        return false;
    }
    if (cache_active) {
        for (size_t i = kMappedCacheSize - 1; i > 0; --i) {
            tls_cache[i] = tls_cache[i - 1];
        }
        tls_cache[0] = MappedCacheEntry{lo, hi};
    }
    return true;
}

bool Rasterizer::IsMapped(VAddr addr, u64 size) {
    if (size == 0) {
        // There is no memory, so not mapped.
        return false;
    }
    const VAddr query_end = addr + size;
    if (query_end < addr) [[unlikely]] {
        // Wrapped the address space (a failed upstream resolve can pass -1);
        // a wrapped end would defeat the limit and straddle checks below.
        return false;
    }
    if (!Core::MemoryManager::OnGpuThreadFast()) [[unlikely]] {
        return IsMappedWorker(addr, size);
    }

    const bool cache_active = Skipcache::Framework::Instance().Active();
    if (cache_active) {
        const u64 cur_gen = mapped_ranges_gen_.load(std::memory_order_acquire);
        if (cur_gen == mapped_gpu_gen_) [[likely]] {
            const auto& last = mapped_gpu_cache_[mapped_gpu_last_];
            if (addr >= last.base && query_end <= last.limit) {
                return true;
            }
            for (u32 i = 0; i < kMappedCacheSize; ++i) {
                if (addr >= mapped_gpu_cache_[i].base && query_end <= mapped_gpu_cache_[i].limit) {
                    mapped_gpu_last_ = i;
                    return true;
                }
            }
        } else {
            mapped_gpu_cache_.fill({0, 0});
            mapped_gpu_gen_ = cur_gen;
            mapped_gpu_last_ = 0;
        }
    }

    // find(addr), not contains(range): the iterator hands back the containing bounds.
    Common::RecursiveSharedLock lock{mapped_ranges_mutex};
    const auto it = mapped_ranges.find(addr);
    if (it == mapped_ranges.end()) {
        return false;
    }
    const VAddr lo = it->lower();
    const VAddr hi = it->upper();
    if (query_end > hi) {
        // Inside a tracked interval but past its upper bound: not fully contained.
        return false;
    }
    if (cache_active) {
        for (size_t i = kMappedCacheSize - 1; i > 0; --i) {
            mapped_gpu_cache_[i] = mapped_gpu_cache_[i - 1];
        }
        mapped_gpu_cache_[0] = MappedCacheEntry{lo, hi};
        mapped_gpu_last_ = 0;
    }
    return true;
}

bool Rasterizer::QueryMappedRange(VAddr addr, VAddr& lo, VAddr& hi) {
    Common::RecursiveSharedLock lock{mapped_ranges_mutex};
    const auto it = mapped_ranges.find(addr);
    if (it == mapped_ranges.end()) {
        return false;
    }
    lo = it->lower();
    hi = it->upper();
    return true;
}

void Rasterizer::MapMemory(VAddr addr, u64 size) {
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges += decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
    // Bump after the mutation is committed; release pairs with IsMapped's
    // acquire load so a thread observing the new generation observes the
    // new interval.
    mapped_ranges_gen_.fetch_add(1, std::memory_order_release);
}

void Rasterizer::RegisterMemory(VAddr addr, u64 size) {
    page_manager.OnGpuMap(addr, size);
}

void Rasterizer::UnmapMemory(VAddr addr, u64 size) {
    if (cp_stage_stream_ && !Core::MemoryManager::OnCacheThreadFast()) {
        if (Core::MemoryManager::OnGpuThreadFast()) {
            DropCopyHold(hold_drops_wait_);
        }
        SendCacheCommandSync([this, addr, size] { UnmapMemory(addr, size); });
        return;
    }
    buffer_cache.InvalidateC52fDedupRange(addr, size);
    buffer_cache.DropGpuModified(addr, size);
    texture_cache.UnmapMemory(addr, size);
    page_manager.OnGpuUnmap(addr, size);
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges -= decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
    mapped_ranges_gen_.fetch_add(1, std::memory_order_release);
    Skipcache::Framework::Instance().BumpMemGen();
}

bool Rasterizer::DynMemoProbe(VideoCore::Skipcache::CacheCounters& ctr,
                              const GraphicsPipeline* pipeline, u32 flags, u64 reg_stamp,
                              u64 dyn_gen, u64 pipe_gen) {
    using namespace VideoCore::Skipcache;
    const auto& m = dyn_memo_;
    if (m.flags == 0) {
        ++ctr.miss_cold;
        return false;
    }
    if (m.reg_stamp != reg_stamp) {
        ++ctr.miss_gen[LaneReg];
        return false;
    }
    if (m.flags != flags ||
        (dyn_class_stamp_ ? m.write_masks != pipeline->GetGraphicsKey().write_masks
                          : m.pipeline != pipeline)) {
        ++ctr.miss_key;
        return false;
    }
    if (m.dyn_gen != dyn_gen) {
        ++ctr.miss_gen[LaneTick];
        return false;
    }
    if (m.pipe_gen != pipe_gen) {
        ++ctr.miss_gen[LanePipe];
        return false;
    }
    return true;
}

bool Rasterizer::UpdateDynamicState(const GraphicsPipeline* pipeline, const bool is_indexed) {
    using VideoCore::Skipcache::CacheId;
    // Null is the disabled path's stand-in: every dereference below sits under
    // probing or verifying, both false whenever it is null.
    auto* const skipcache = dyn_memo_enabled_ ? &Skipcache::Framework::Instance() : nullptr;
    auto& dynamic_state = scheduler.GetDynamicState();
    const bool probing =
        skipcache != nullptr && skipcache->Active() && skipcache->ShouldProbe(CacheId::DynState);
    // is_indexed stays keyed: the primitive-restart ASSERT_MSG is live in
    // release builds, so an indexed transition must re-evaluate it.
    const u32 flags = 1u | (u32(attachment_feedback_loop) << 1) | (u32(is_indexed) << 2);
    u64 dyn_stamp{}, dyn_gen{}, dyn_pipe_gen{};
    bool dyn_would_hit = false, verifying = false;
    if (probing) {
        auto& ctr = skipcache->Counters(CacheId::DynState);
        ++ctr.eligible;
        const bool timed = skipcache->SampleTimer(CacheId::DynState);
        const u64 t0 = timed ? skipcache->Now() : 0;
        dyn_stamp =
            dyn_class_stamp_ ? CacheDynStamp() : CacheGfxStamp();
        // Read live, never from a draw-entry token: the binds that run before
        // this can flush the command buffer and re-arm every dirty bit.
        dyn_gen = dynamic_state.invalidate_gen;
        dyn_pipe_gen = skipcache->Gens().pipe_gen.load(std::memory_order_acquire);
        dyn_would_hit = DynMemoProbe(ctr, pipeline, flags, dyn_stamp, dyn_gen, dyn_pipe_gen);
        if (timed) {
            ctr.guard_ns += skipcache->CorrectSample(skipcache->Now() - t0);
            ++ctr.guard_samples;
        }
        if (dyn_would_hit) {
            ++ctr.hits;
            verifying = skipcache->ShouldVerify(CacheId::DynState);
            if (skipcache->MayConsume(CacheId::DynState) && !verifying) {
                return glue_mode_ != 0;
            }
        }
    }
    const bool timed_miss = probing && !dyn_would_hit && skipcache->SampleTimer(CacheId::DynState);
    const u64 miss_t0 = timed_miss ? skipcache->Now() : 0;
    const u32 before = verifying ? dynamic_state.DirtyBits() : 0u;

    UpdateViewportScissorState();
    UpdateDepthStencilState();
    UpdatePrimitiveState(is_indexed);
    UpdateRasterizationState();
    UpdateColorBlendingState(pipeline);

    // Sampled before Commit, which clears every bit it emits.
    if (verifying) {
        if (dynamic_state.DirtyBits() != before) {
            skipcache->RecordDivergence(CacheId::DynState, "dirty bit set under would-hit");
            dyn_memo_.flags = 0;
        } else {
            skipcache->RecordVerifyClean(CacheId::DynState);
        }
    }
    scheduler.CommitDynamicState(instance);

    if (probing && !dyn_would_hit) {
        auto& ctr = skipcache->Counters(CacheId::DynState);
        if (timed_miss) {
            ctr.miss_ns += skipcache->CorrectSample(skipcache->Now() - miss_t0);
            ++ctr.miss_samples;
        }
        // The body writes no register and bumps neither generation, so all
        // three lanes still hold their probe-time values.
        dyn_memo_ = {dyn_stamp, dyn_gen, dyn_pipe_gen,
                     pipeline,  flags,   pipeline->GetGraphicsKey().write_masks};
        skipcache->NotifyPopulated(CacheId::DynState);
    }
    return glue_mode_ != 0 && probing && dyn_memo_.flags != 0 &&
           skipcache->MayConsume(CacheId::DynState);
}

void Rasterizer::UpdateViewportScissorState() const {
    const auto& regs = CacheRegs();

    const auto combined_scissor_value_tl = [](s16 scr, s16 win, s16 gen, s16 win_offset) {
        return std::max({scr, s16(win + win_offset), s16(gen + win_offset)});
    };
    const auto combined_scissor_value_br = [](s16 scr, s16 win, s16 gen, s16 win_offset) {
        return std::min({scr, s16(win + win_offset), s16(gen + win_offset)});
    };
    const bool enable_offset = !regs.window_scissor.window_offset_disable;

    AmdGpu::Scissor scsr{};
    scsr.top_left_x = combined_scissor_value_tl(
        regs.screen_scissor.top_left_x, s16(regs.window_scissor.top_left_x),
        s16(regs.generic_scissor.top_left_x),
        enable_offset ? regs.window_offset.window_x_offset : 0);
    scsr.top_left_y = combined_scissor_value_tl(
        regs.screen_scissor.top_left_y, s16(regs.window_scissor.top_left_y),
        s16(regs.generic_scissor.top_left_y),
        enable_offset ? regs.window_offset.window_y_offset : 0);
    scsr.bottom_right_x = combined_scissor_value_br(
        regs.screen_scissor.bottom_right_x, regs.window_scissor.bottom_right_x,
        regs.generic_scissor.bottom_right_x,
        enable_offset ? regs.window_offset.window_x_offset : 0);
    scsr.bottom_right_y = combined_scissor_value_br(
        regs.screen_scissor.bottom_right_y, regs.window_scissor.bottom_right_y,
        regs.generic_scissor.bottom_right_y,
        enable_offset ? regs.window_offset.window_y_offset : 0);

    boost::container::static_vector<vk::Viewport, AmdGpu::NUM_VIEWPORTS> viewports;
    boost::container::static_vector<vk::Rect2D, AmdGpu::NUM_VIEWPORTS> scissors;

    if (regs.polygon_control.enable_window_offset &&
        (regs.window_offset.window_x_offset != 0 || regs.window_offset.window_y_offset != 0)) {
        LOG_ERROR(Render_Vulkan,
                  "PA_SU_SC_MODE_CNTL.VTX_WINDOW_OFFSET_ENABLE support is not yet implemented.");
    }

    const auto& vp_ctl = regs.viewport_control;
    for (u32 i = 0; i < AmdGpu::NUM_VIEWPORTS; i++) {
        const auto& vp = regs.viewports[i];
        const auto& vp_d = regs.viewport_depths[i];
        if (vp.xscale == 0) {
            continue;
        }

        const auto zoffset = vp_ctl.zoffset_enable ? vp.zoffset : 0.f;
        const auto zscale = vp_ctl.zscale_enable ? vp.zscale : 1.f;

        vk::Viewport viewport{};

        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_pipeline_graphics.c#L688-689
        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_cmd_buffer.c#L3103-3109
        // When the clip space is ranged [-1...1], the zoffset is centered.
        // By reversing the above viewport calculations, we get the following:
        if (regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW) {
            viewport.minDepth = zoffset - zscale;
            viewport.maxDepth = zoffset + zscale;
        } else {
            viewport.minDepth = zoffset;
            viewport.maxDepth = zoffset + zscale;
        }

        if (!instance.IsDepthRangeUnrestrictedSupported()) {
            // Unrestricted depth range not supported by device. Restrict to valid range.
            viewport.minDepth = std::max(viewport.minDepth, 0.f);
            viewport.maxDepth = std::min(viewport.maxDepth, 1.f);
        }

        if (regs.IsClipDisabled()) {
            // In case if clipping is disabled we patch the shader to convert vertex position
            // from screen space coordinates to NDC by defining a render space as full hardware
            // window range [0..16383, 0..16383] and setting the viewport to its size.
            viewport.x = 0.f;
            viewport.y = 0.f;
            viewport.width = float(std::min<u32>(instance.GetMaxViewportWidth(), 16_KB));
            viewport.height = float(std::min<u32>(instance.GetMaxViewportHeight(), 16_KB));
        } else {
            const auto xoffset = vp_ctl.xoffset_enable ? vp.xoffset : 0.f;
            const auto xscale = vp_ctl.xscale_enable ? vp.xscale : 1.f;
            const auto yoffset = vp_ctl.yoffset_enable ? vp.yoffset : 0.f;
            const auto yscale = vp_ctl.yscale_enable ? vp.yscale : 1.f;

            viewport.x = xoffset - xscale;
            viewport.y = yoffset - yscale;
            viewport.width = xscale * 2.0f;
            viewport.height = yscale * 2.0f;
        }

        viewports.push_back(viewport);

        auto vp_scsr = scsr;
        if (regs.mode_control.vport_scissor_enable) {
            vp_scsr.top_left_x =
                std::max(vp_scsr.top_left_x, s16(regs.viewport_scissors[i].top_left_x));
            vp_scsr.top_left_y =
                std::max(vp_scsr.top_left_y, s16(regs.viewport_scissors[i].top_left_y));
            vp_scsr.bottom_right_x = std::min(AmdGpu::Scissor::Clamp(vp_scsr.bottom_right_x),
                                              regs.viewport_scissors[i].bottom_right_x);
            vp_scsr.bottom_right_y = std::min(AmdGpu::Scissor::Clamp(vp_scsr.bottom_right_y),
                                              regs.viewport_scissors[i].bottom_right_y);
        }
        const s32 sc_x = std::max<s32>(0, vp_scsr.top_left_x);
        const s32 sc_y = std::max<s32>(0, vp_scsr.top_left_y);
        const u32 sc_w =
            vp_scsr.bottom_right_x > sc_x ? static_cast<u32>(vp_scsr.bottom_right_x - sc_x) : 0u;
        const u32 sc_h =
            vp_scsr.bottom_right_y > sc_y ? static_cast<u32>(vp_scsr.bottom_right_y - sc_y) : 0u;
        scissors.push_back({
            .offset = {sc_x, sc_y},
            .extent = {sc_w, sc_h},
        });
    }

    if (viewports.empty()) {
        // Vulkan requires providing at least one viewport.
        constexpr vk::Viewport empty_viewport = {
            .x = -1.0f,
            .y = -1.0f,
            .width = 1.0f,
            .height = 1.0f,
            .minDepth = 0.0f,
            .maxDepth = 1.0f,
        };
        constexpr vk::Rect2D empty_scissor = {
            .offset = {0, 0},
            .extent = {1, 1},
        };
        viewports.push_back(empty_viewport);
        scissors.push_back(empty_scissor);
    }

    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetViewports(viewports);
    dynamic_state.SetScissors(scissors);
}

void Rasterizer::UpdateDepthStencilState() const {
    const auto& regs = CacheRegs();
    auto& dynamic_state = scheduler.GetDynamicState();

    const auto depth_test_enabled =
        regs.depth_control.depth_enable && regs.depth_buffer.DepthValid();
    dynamic_state.SetDepthTestEnabled(depth_test_enabled);
    if (depth_test_enabled) {
        dynamic_state.SetDepthWriteEnabled(regs.depth_control.depth_write_enable &&
                                           !regs.depth_render_control.depth_clear_enable);
        dynamic_state.SetDepthCompareOp(LiverpoolToVK::CompareOp(regs.depth_control.depth_func));
    }

    const auto depth_bounds_test_enabled = regs.depth_control.depth_bounds_enable;
    dynamic_state.SetDepthBoundsTestEnabled(depth_bounds_test_enabled);
    if (depth_bounds_test_enabled) {
        dynamic_state.SetDepthBounds(regs.depth_bounds_min, regs.depth_bounds_max);
    }

    const auto depth_bias_enabled = regs.polygon_control.NeedsBias();
    dynamic_state.SetDepthBiasEnabled(depth_bias_enabled);
    if (depth_bias_enabled) {
        const bool front = regs.polygon_control.enable_polygon_offset_front;
        dynamic_state.SetDepthBias(
            front ? regs.poly_offset.front_offset : regs.poly_offset.back_offset,
            regs.poly_offset.depth_bias,
            (front ? regs.poly_offset.front_scale : regs.poly_offset.back_scale) / 16.f);
    }

    const auto stencil_test_enabled =
        regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid();
    dynamic_state.SetStencilTestEnabled(stencil_test_enabled);
    if (stencil_test_enabled) {
        const StencilOps front_ops{
            .fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_fail_front),
            .pass_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zpass_front),
            .depth_fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zfail_front),
            .compare_op = LiverpoolToVK::CompareOp(regs.depth_control.stencil_ref_func),
        };
        const StencilOps back_ops = regs.depth_control.backface_enable ? StencilOps{
            .fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_fail_back),
            .pass_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zpass_back),
            .depth_fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zfail_back),
            .compare_op = LiverpoolToVK::CompareOp(regs.depth_control.stencil_bf_func),
        } : front_ops;
        dynamic_state.SetStencilOps(front_ops, back_ops);

        const bool stencil_clear = regs.depth_render_control.stencil_clear_enable;
        const auto front = regs.stencil_ref_front;
        const auto back =
            regs.depth_control.backface_enable ? regs.stencil_ref_back : regs.stencil_ref_front;
        // GCN REPLACE_OP writes DB_STENCILREFMASK.STENCILOPVAL, so a face whose stencil ops
        // include ReplaceOp takes its Vulkan reference from op_val.
        const auto& sc = regs.stencil_control;
        const auto uses_op_val = [](AmdGpu::StencilFunc fail, AmdGpu::StencilFunc zpass,
                                    AmdGpu::StencilFunc zfail) {
            return fail == AmdGpu::StencilFunc::ReplaceOp ||
                   zpass == AmdGpu::StencilFunc::ReplaceOp ||
                   zfail == AmdGpu::StencilFunc::ReplaceOp;
        };
        const bool front_op =
            uses_op_val(sc.stencil_fail_front, sc.stencil_zpass_front, sc.stencil_zfail_front);
        const bool back_op =
            regs.depth_control.backface_enable
                ? uses_op_val(sc.stencil_fail_back, sc.stencil_zpass_back, sc.stencil_zfail_back)
                : front_op;
        const auto ref_conflict = [](AmdGpu::CompareFunc func, const AmdGpu::StencilRefMask& ref) {
            return func != AmdGpu::CompareFunc::Always && func != AmdGpu::CompareFunc::Never &&
                   ref.stencil_test_val != ref.stencil_op_val;
        };
        if ((front_op && ref_conflict(regs.depth_control.stencil_ref_func, front)) ||
            (back_op && regs.depth_control.backface_enable &&
             ref_conflict(regs.depth_control.stencil_bf_func, back))) {
            LOG_WARNING(Render_Vulkan, "Stencil test requires test_val while ReplaceOp requires "
                                       "op_val; the stencil test will use op_val");
        }
        dynamic_state.SetStencilReferences(front_op ? front.stencil_op_val : front.stencil_test_val,
                                           back_op ? back.stencil_op_val : back.stencil_test_val);
        dynamic_state.SetStencilWriteMasks(!stencil_clear ? front.stencil_write_mask : 0U,
                                           !stencil_clear ? back.stencil_write_mask : 0U);
        dynamic_state.SetStencilCompareMasks(front.stencil_mask, back.stencil_mask);
    }
}

void Rasterizer::UpdatePrimitiveState(const bool is_indexed) const {
    const auto& regs = CacheRegs();
    auto& dynamic_state = scheduler.GetDynamicState();

    const auto is_list_topology = [](const AmdGpu::PrimitiveType type) {
        const auto topology = LiverpoolToVK::PrimitiveType(type);
        return topology == vk::PrimitiveTopology::ePointList ||
               topology == vk::PrimitiveTopology::eLineList ||
               topology == vk::PrimitiveTopology::eTriangleList ||
               topology == vk::PrimitiveTopology::eLineListWithAdjacency ||
               topology == vk::PrimitiveTopology::eTriangleListWithAdjacency;
    };
    const auto is_patch_list_topology = [](const AmdGpu::PrimitiveType type) {
        // Quad and rect lists are emulated using tessellation.
        return type == AmdGpu::PrimitiveType::PatchPrimitive ||
               type == AmdGpu::PrimitiveType::QuadList || type == AmdGpu::PrimitiveType::RectList;
    };

    const auto prim_restart =
        (regs.enable_primitive_restart & 1) != 0 &&
        (instance.IsListRestartSupported() || !is_list_topology(regs.primitive_type)) &&
        (instance.IsPatchListRestartSupported() || !is_patch_list_topology(regs.primitive_type));
    ASSERT_MSG(!is_indexed || !prim_restart || regs.primitive_restart_index == 0xFFFF ||
                   regs.primitive_restart_index == 0xFFFFFFFF,
               "Primitive restart index other than -1 is not supported yet");

    const auto cull_mode = LiverpoolToVK::IsPrimitiveCulled(regs.primitive_type)
                               ? LiverpoolToVK::CullMode(regs.polygon_control.CullingMode())
                               : vk::CullModeFlagBits::eNone;
    const auto front_face = LiverpoolToVK::FrontFace(regs.polygon_control.front_face);

    dynamic_state.SetPrimitiveRestartEnabled(prim_restart);
    dynamic_state.SetRasterizerDiscardEnabled(regs.clipper_control.dx_rasterization_kill);
    dynamic_state.SetCullMode(cull_mode);
    dynamic_state.SetFrontFace(front_face);
}

void Rasterizer::UpdateRasterizationState() const {
    const auto& regs = CacheRegs();
    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetLineWidth(regs.line_control.Width());
}

void Rasterizer::UpdateColorBlendingState(const GraphicsPipeline* pipeline) const {
    const auto& regs = CacheRegs();
    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetBlendConstants(regs.blend_constants);
    dynamic_state.SetColorWriteMasks(pipeline->GetGraphicsKey().write_masks);
    dynamic_state.SetAttachmentFeedbackLoopEnabled(attachment_feedback_loop);
}

void Rasterizer::BeforeStageWaitThunk(void* ctx) {
    static_cast<Rasterizer*>(ctx)->DropCopyHoldForStageWait();
}

void Rasterizer::SealFrontChunkThunk(void* ctx, u64 chunk_seq) {
    auto* self = static_cast<Rasterizer*>(ctx);
    if (!self->cp_stage_stream_) {
        return;
    }
    if (self->perf_log_) [[unlikely]] {
        self->perf_seal_chunk_cnt_.fetch_add(1, std::memory_order_relaxed);
    }
    u8* dst = self->cp_stage_stream_->BeginPacket(CpStageOp::SealFrontChunk,
                                                  sizeof(CpSealFrontChunkPayload));
    const CpSealFrontChunkPayload payload{chunk_seq};
    std::memcpy(dst, &payload, sizeof(payload));
    self->cp_stage_stream_->CommitPacket(true);
}

void Rasterizer::WakeCacheFromFrontThunk(void* ctx) {
    auto* self = static_cast<Rasterizer*>(ctx);
    if (self->cp_stage_stream_) {
        self->cp_stage_stream_->PublishAndWake();
    }
}

void Rasterizer::DropCopyHoldForStageWait() {
    DropCopyHold(hold_drops_wait_);
}

void Rasterizer::RunOnCacheThreadSync(Common::UniqueFunction<void> fn, SyncWaitSite site) {
    if (!cp_stage_stream_ || Core::MemoryManager::OnCacheThreadFast()) {
        fn();
        return;
    }
    const bool fprof = front_prof_active_ && Core::MemoryManager::OnGpuThreadFast();
    const bool prof = perf_log_;
    const u64 t0 = (prof || fprof) ? Common::FencedRDTSC() : 0;
    DropCopyHold(hold_drops_wait_);
    auto invoker = [](void* p) { (*static_cast<Common::UniqueFunction<void>*>(p))(); };
    cp_stage_stream_->RunSync(invoker, &fn);
    if (prof || fprof) [[unlikely]] {
        const u64 dt = Common::FencedRDTSC() - t0;
        if (prof) {
            const size_t idx = static_cast<size_t>(site);
            sync_wait_cnt_[idx].fetch_add(1, std::memory_order_relaxed);
            sync_wait_ticks_[idx].fetch_add(dt, std::memory_order_relaxed);
        }
        if (fprof) {
            front_prof_cur_.syn_ticks += dt;
        }
    }
}

void Rasterizer::SendCacheCommandSync(Common::UniqueFunction<void> fn) {
    if (!cp_stage_stream_ || Core::MemoryManager::OnCacheThreadFast()) {
        fn();
        return;
    }
    DropCopyHold(hold_drops_wait_);
    cp_stage_stream_->EnqueueCacheCommand<true>(std::move(fn));
}

void Rasterizer::WaitCacheIdle() {
    if (cp_stage_stream_) {
        cp_stage_stream_->WaitDrained();
    }
}

void Rasterizer::OnBeforeCpWrite() {
    if (cp_stage_stream_ && !Core::MemoryManager::OnCacheThreadFast() &&
        (front_pending_dma_copy_ || front_pending_fence_sync_ || !cp_async_sync_fence_)) {
        const bool fprof = front_prof_active_ && Core::MemoryManager::OnGpuThreadFast();
        const bool prof = perf_log_;
        const u64 t0 = (prof || fprof) ? Common::FencedRDTSC() : 0;
        DropCopyHold(hold_drops_wait_);
        cp_stage_stream_->WaitDrained();
        front_pending_dma_copy_ = false;
        front_pending_fence_sync_ = false;
        front_fence_from_c52f_seq_ = false;
        front_fence_from_rbw_ = false;
        if (prof || fprof) [[unlikely]] {
            const u64 dt = Common::FencedRDTSC() - t0;
            if (prof) {
                const size_t idx = static_cast<size_t>(SyncWaitSite::BeforeCpWrite);
                sync_wait_cnt_[idx].fetch_add(1, std::memory_order_relaxed);
                sync_wait_ticks_[idx].fetch_add(dt, std::memory_order_relaxed);
            }
            if (fprof) {
                front_prof_cur_.syn_ticks += dt;
            }
        }
    }
}

void Rasterizer::ResetCpCacheProbes() noexcept {
    static constexpr size_t kPreProbeSlots = 4096;
    if (prof_pre_probe_.size() != kPreProbeSlots) {
        prof_pre_probe_.assign(kPreProbeSlots, PreProbeEntry{});
        prof_pre_gen_ = 1;
    } else if (++prof_pre_gen_ == 0) {
        std::fill(prof_pre_probe_.begin(), prof_pre_probe_.end(), PreProbeEntry{});
        prof_pre_gen_ = 1;
    }
    for (auto& st : prof_stage_vsh_) {
        st.pgm_hash = 0;
        st.keys.clear();
    }
}

bool Rasterizer::ProbePreCopySeen(VAddr addr, u32 size) noexcept {
    const size_t mask = prof_pre_probe_.size() - 1;
    const size_t start = ((addr >> 4) ^ (addr >> 16) ^ size) & mask;
    for (size_t step = 0; step < 8; ++step) {
        auto& e = prof_pre_probe_[(start + step) & mask];
        if (e.gen != prof_pre_gen_) {
            e = PreProbeEntry{addr, size, prof_pre_gen_};
            return false;
        }
        if (e.addr == addr && e.size == size) {
            return true;
        }
    }
    return false;
}

bool Rasterizer::HasCacheWaiterWork() const noexcept {
    return front_stream_buffer_ && front_stream_buffer_->ShouldFlushForWaiter();
}

void Rasterizer::OnCacheWorkerIdlePoll() {
    if (front_stream_buffer_ && front_stream_buffer_->ShouldFlushForWaiter()) {
        scheduler.Flush(Scheduler::FlushReason::Drain);
    }
}

AmdGpu::Buffer Rasterizer::GetStageBufferSharp(const Shader::Info& stage, u32 buf_idx) const {
    if (active_stage_view_) {
        const auto& slot =
            active_stage_view_->buf_slots[active_stage_view_->stage_buf_base + buf_idx];
        return std::bit_cast<AmdGpu::Buffer>(slot.vsharp_raw);
    }
    return stage.buffers[buf_idx].GetSharp(stage);
}

const u8* Rasterizer::GetStageBufferCpuPtr(u32 buf_idx) {
    if (active_stage_view_) {
        const auto& slot =
            active_stage_view_->buf_slots[active_stage_view_->stage_buf_base + buf_idx];
        if (slot.kind == CpPreBufferSlot::Kind::PreCopied && front_stream_buffer_ &&
            !buffer_cache.IsRegionGpuModified(slot.address, slot.size)) {
            return front_stream_buffer_->mapped_data.data() + slot.front_offset;
        }
        return std::bit_cast<const u8*>(slot.address);
    }
    return nullptr;
}

u32 Rasterizer::ReadStageRoBufferDwords(const Shader::Info& stage, u32 stage_buf_base,
                                        u32 ro_target_idx, std::span<u32> dst_words,
                                        VAddr* out_addr, u32* out_size) {
    u32 ro_idx = 0;
    for (u32 bi = 0; bi < stage.buffers.size(); ++bi) {
        const auto& bdesc = stage.buffers[bi];
        if (bdesc.IsSpecial() || bdesc.is_written) {
            continue;
        }
        if (ro_idx++ != ro_target_idx) {
            continue;
        }

        VAddr addr = 0;
        u32 size = 0;
        const u8* cpu_src = nullptr;
        if (active_stage_view_) {
            const auto& pre = active_stage_view_->buf_slots[stage_buf_base + bi];
            addr = pre.address;
            size = pre.size;
            if (pre.kind == CpPreBufferSlot::Kind::PreCopied && front_stream_buffer_ &&
                !buffer_cache.IsRegionGpuModified(pre.address, pre.size)) {
                cpu_src = front_stream_buffer_->mapped_data.data() + pre.front_offset;
            }
        } else {
            const auto vsharp = bdesc.GetSharp(stage);
            addr = vsharp.base_address;
            size = static_cast<u32>(std::min<u64>(vsharp.GetSize(), UINT32_MAX));
        }

        if (out_addr) {
            *out_addr = addr;
        }
        if (out_size) {
            *out_size = size;
        }
        if (size < 4 || dst_words.empty()) {
            return 0;
        }

        const u32 copy_bytes = std::min<u32>(size, static_cast<u32>(dst_words.size() * sizeof(u32)));
        u32 actual = 0;
        if (cpu_src != nullptr) {
            std::memcpy(dst_words.data(), cpu_src, copy_bytes);
            actual = copy_bytes;
        } else if (addr != 0 && memory->IsValidGpuMapping(addr, copy_bytes)) {
            actual = static_cast<u32>(memory->ClampRangeSize(addr, copy_bytes));
            if (actual >= 4) {
                memory->CopySparseMemory(addr, reinterpret_cast<u8*>(dst_words.data()), actual);
            }
        }
        return actual / sizeof(u32);
    }
    return 0;
}

void Rasterizer::ObserveFsr3GraphicsStage(const Shader::Info& stage, u32 stage_buf_base) {
    if (!fsr3_pass_) {
        return;
    }
    if (stage.pgm_hash == Fsr3::kHashDepthLinearize ||
        stage.pgm_hash == Fsr3::kHashGenLinFloatDepth) {
        const VideoCore::ImageId depth_id =
            (image_bindings.n > 0) ? image_bindings.slots[0].image_id : VideoCore::ImageId{};
        std::array<u32, 128> cb0_dwords{};
        const u32 dw = ReadStageRoBufferDwords(stage, stage_buf_base, 0, cb0_dwords);
        fsr3_pass_->ObserveDepthLinearize(depth_id, std::span{cb0_dwords.data(), dw});
    }
    if (fsr3_pass_->IsFrameGenEnabled() && stage.sw_stage == Shader::SwStage::Fragment) {
        const u64 taa_seq = fsr3_pass_->GetTaaApplySeq();
        if (taa_seq != fg_hudless_taa_seq_) {
            fg_hudless_taa_seq_ = taa_seq;
            fg_hudless_tonemap_seen_ = false;
            fg_hudless_captured_ = false;
            fg_hudless_pending_addr_ = 0;
            fg_hudless_pending_id_ = {};
            fg_hudless_pending_uid_ = 0;
            fg_hudless_tonemap_hash_ = 0;
        }
        const auto& cb0 = CacheRegs().color_buffers[0];
        const VAddr rt0_addr = cb0.Address();
        if (!fg_hudless_tonemap_seen_ && fsr3_pass_->IsVideoOutAddress(rt0_addr)) {
            // First Fragment pass targeting a VideoOut surface after TAA_APPLY is the final
            // tonemap/composite pass (works across land, underwater, menus, HDR, etc.).
            fg_hudless_tonemap_seen_ = true;
            fg_hudless_tonemap_hash_ = stage.pgm_hash;
            fg_hudless_pending_addr_ = rt0_addr;
            fg_hudless_pending_id_ = {};
            fg_hudless_pending_uid_ = 0;
            fg_hudless_captured_ = false;
            static std::array<u64, 16> seen_tm{};
            static u32 seen_tm_count = 0;
            if (std::find(seen_tm.begin(), seen_tm.begin() + seen_tm_count, stage.pgm_hash) ==
                    (seen_tm.begin() + seen_tm_count) &&
                seen_tm_count < seen_tm.size()) {
                seen_tm[seen_tm_count++] = stage.pgm_hash;
                LOG_DEBUG(Render_Vulkan, "FSR3-FG VO tonemap pass detected: ps={:#018x} addr={:#x}",
                          stage.pgm_hash, rt0_addr);
            }
        } else if (fg_hudless_tonemap_seen_ && !fg_hudless_captured_ &&
                   rt0_addr == fg_hudless_pending_addr_ &&
                   stage.pgm_hash != fg_hudless_tonemap_hash_ && fg_hudless_pending_id_) {
            auto& vo_img = texture_cache.GetImage(fg_hudless_pending_id_);
            if (vo_img.image_uid == fg_hudless_pending_uid_ && vo_img.backing) {
                fsr3_pass_->CaptureHudlessSnapshot(vo_img);
            }
            fg_hudless_captured_ = true;
            fg_hudless_pending_addr_ = 0;
            fg_hudless_pending_id_ = {};
        }
    }
}

bool Rasterizer::TryExecuteFsr3Compute(const ComputePipeline& pipeline, u32 dim_x, u32 dim_y,
                                       u32 dim_z) {
    if (!fsr3_pass_) {
        return false;
    }
    const auto& cs = pipeline.GetStage(Shader::SwStage::Compute);
    if (cs.pgm_hash != Fsr3::kHashTaaApply && cs.pgm_hash != Fsr3::kHashTaaApplyUpsample &&
        cs.pgm_hash != Fsr3::kHashTaaSharpen && cs.pgm_hash != Fsr3::kHashMbDownsampleHalf) {
        return false;
    }

    std::array<Fsr3::BoundImageSlot, 16> img_slots{};
    u32 img_count = 0;
    u32 bind_flat_idx = 0;
    AmdGpu::Image tsharp_scratch{};
    for (u32 img_i = 0; img_i < cs.images.size(); ++img_i) {
        const auto& image_desc = cs.images[img_i];
        if (active_stage_view_) {
            std::memcpy(&tsharp_scratch, &active_stage_view_->img_slots[img_i].tsharp_raw,
                        sizeof(tsharp_scratch));
        }
        const AmdGpu::Image& tsharp =
            active_stage_view_ ? tsharp_scratch : image_desc.GetSharpRef(cs, tsharp_scratch);
        const u32 num_bindings = image_desc.NumBindings(tsharp);
        if (img_count < img_slots.size() && bind_flat_idx < image_bindings.n &&
            bind_flat_idx < image_infos.size()) {
            img_slots[img_count++] = Fsr3::BoundImageSlot{
                .image_id = image_bindings.slots[bind_flat_idx].image_id,
                .view = image_infos[bind_flat_idx].imageView,
                .is_written = image_desc.is_written,
                .slot_index = img_i,
            };
        }
        bind_flat_idx += num_bindings;
    }

    std::array<u32, 64> cb0_dwords{};
    const bool needs_cb0 =
        cs.pgm_hash == Fsr3::kHashTaaApply || cs.pgm_hash == Fsr3::kHashTaaApplyUpsample;
    const u32 cb0_count = needs_cb0 ? ReadStageRoBufferDwords(cs, 0, 0, cb0_dwords) : 0u;

    const Fsr3::ComputePassInput input{
        .pgm_hash = cs.pgm_hash,
        .dim_x = dim_x,
        .dim_y = dim_y,
        .dim_z = dim_z,
        .images = std::span{img_slots.data(), img_count},
        .cb0_dwords = std::span{cb0_dwords.data(), cb0_count},
    };
    return fsr3_pass_->TryExecuteCompute(input, fsr3_config_);
}

void Rasterizer::SyncFrontRtRegs() {
    const auto& regs = liverpool->regs;
    const u64 cur_gfx = liverpool->GetGfxStateStamp();
    const u64 cur_rt = liverpool->GetRtStateStamp();
    const bool stamp_active = liverpool->IsGfxStampActive();
    if (stamp_active && cur_gfx == front_gfx_stamp_) {
        return;
    }
    const u32 cb_ctl = std::bit_cast<u32>(regs.color_control);
    const u32 db_ctl = std::bit_cast<u32>(regs.depth_control);
    const u32 db_ovr = std::bit_cast<u32>(regs.depth_render_override);
    const u32 cb_msk = std::bit_cast<u32>(regs.color_shader_mask);
    const bool ext_changed =
        std::memcmp(front_cb_extent_.data(), liverpool->last_cb_extent.data(),
                    sizeof(front_cb_extent_)) != 0 ||
        std::memcmp(&front_db_extent_, &liverpool->last_db_extent, sizeof(front_db_extent_)) != 0;
    const bool rt_changed = !stamp_active || !rt_state_stamp_ || cur_rt != front_rt_stamp_ ||
                            cb_ctl != front_cb_ctl_ || db_ctl != front_db_ctl_ ||
                            db_ovr != front_db_ovr_ || cb_msk != front_cb_mask_ || ext_changed;
    if (!rt_changed) {
        return;
    }

    u8* dst = cp_stage_stream_->BeginPacket(CpStageOp::SyncRtRegs, sizeof(CpRtRegsPayload));
    CpRtRegsPayload p{};
    p.gfx_stamp = cur_gfx;
    p.rt_stamp = cur_rt;
    const u32* raw_regs = reinterpret_cast<const u32*>(&regs);
    u32 w = 0;
    for (const auto& blk : AmdGpu::kRtRegBlocks) {
        std::memcpy(p.rt_words.data() + w, raw_regs + blk.word, blk.count * sizeof(u32));
        w += blk.count;
    }
    p.color_control = cb_ctl;
    p.depth_control = db_ctl;
    p.depth_render_override = db_ovr;
    p.color_shader_mask = cb_msk;
    p.last_cb_extent = liverpool->last_cb_extent;
    p.last_db_extent = liverpool->last_db_extent;
    std::memcpy(dst, &p, sizeof(p));
    cp_stage_stream_->CommitPacket(false);

    front_rt_stamp_ = cur_rt;
    front_cb_ctl_ = cb_ctl;
    front_db_ctl_ = db_ctl;
    front_db_ovr_ = db_ovr;
    front_cb_mask_ = cb_msk;
    front_cb_extent_ = liverpool->last_cb_extent;
    front_db_extent_ = liverpool->last_db_extent;
}

void Rasterizer::SyncFrontDynRegs() {
    const auto& regs = liverpool->regs;
    const u64 cur_gfx = liverpool->GetGfxStateStamp();
    const u64 cur_dyn = dyn_class_stamp_ ? liverpool->GetDynStateStamp() : cur_gfx;
    const bool stamp_active = liverpool->IsGfxStampActive();
    if (stamp_active && cur_gfx == front_gfx_stamp_ && cur_dyn == front_dyn_stamp_) {
        return;
    }
    const u64 ta_bc_raw = std::bit_cast<u64>(regs.ta_bc_base);
    const u32 step0 = regs.vgt_instance_step_rate_0;
    const u32 step1 = regs.vgt_instance_step_rate_1;
    const bool dyn_changed = !stamp_active || !dyn_class_stamp_ || cur_dyn != front_dyn_stamp_ ||
                             ta_bc_raw != front_ta_bc_raw_ || step0 != front_step0_ ||
                             step1 != front_step1_;
    if (!dyn_changed) {
        return;
    }

    u8* dst = cp_stage_stream_->BeginPacket(CpStageOp::SyncDynRegs, sizeof(CpDynRegsPayload));
    CpDynRegsPayload p{};
    p.gfx_stamp = cur_gfx;
    p.dyn_stamp = cur_dyn;
    const u32* raw_regs = reinterpret_cast<const u32*>(&regs);
    u32 w = 0;
    for (const auto& blk : AmdGpu::kDynRegBlocks) {
        std::memcpy(p.dyn_words.data() + w, raw_regs + blk.word, blk.count * sizeof(u32));
        w += blk.count;
    }
    p.ta_bc_base_raw = ta_bc_raw;
    p.vgt_instance_step_rate_0 = step0;
    p.vgt_instance_step_rate_1 = step1;
    std::memcpy(dst, &p, sizeof(p));
    cp_stage_stream_->CommitPacket(false);

    front_dyn_stamp_ = cur_dyn;
    front_ta_bc_raw_ = ta_bc_raw;
    front_step0_ = step0;
    front_step1_ = step1;
}

namespace {

struct LinearCopyMatch {
    const CpPreBufferSlot* src{nullptr};
    const CpPreBufferSlot* dst{nullptr};
    u64 copy_size{0};
};

bool MatchLinearCopyC52f(const Shader::Info& cs_stage, const AmdGpu::ComputeProgram& cs_prog,
                         const CpPreBufferSlot* slots, u32 num_slots, u64 min_exclusive_size,
                         u64 max_inclusive_size, bool require_precopied, LinearCopyMatch& out,
                         u8* out_rej = nullptr) {
    const auto fail = [out_rej](u8 code) {
        if (out_rej) {
            *out_rej = code;
        }
        return false;
    };
    if (!cs_stage.images.empty() || !cs_stage.samplers.empty()) {
        return fail(1);
    }
    if (num_slots != cs_stage.buffers.size()) {
        return fail(2);
    }
    const CpPreBufferSlot* src_s = nullptr;
    const CpPreBufferSlot* dst_s = nullptr;
    bool src_formatted = false;
    bool dst_formatted = false;
    for (u32 i = 0; i < num_slots; ++i) {
        const auto& desc = cs_stage.buffers[i];
        if (desc.IsSpecial()) {
            return fail(3);
        }
        const auto& slot = slots[i];
        if (desc.is_written) {
            if (dst_s) {
                return fail(5);
            }
            dst_s = &slot;
            dst_formatted = desc.is_formatted;
        } else {
            if (src_s) {
                return fail(5);
            }
            src_s = &slot;
            src_formatted = desc.is_formatted;
        }
    }
    if (!src_s || !dst_s) {
        return fail(5);
    }
    if (src_formatted || dst_formatted) {
        const auto src_v = std::bit_cast<AmdGpu::Buffer>(src_s->vsharp_raw);
        const auto dst_v = std::bit_cast<AmdGpu::Buffer>(dst_s->vsharp_raw);
        const auto is_identity_vec4 = [](const AmdGpu::Buffer& v) {
            const auto nf = v.GetNumberFmt();
            return v.swizzle_enable == 0 && v.add_tid_enable == 0 &&
                   (v.GetStride() == 16 || v.GetStride() == 0) &&
                   v.GetDataFmt() == AmdGpu::DataFormat::Format32_32_32_32 &&
                   (nf == AmdGpu::NumberFormat::Uint || nf == AmdGpu::NumberFormat::Sint ||
                    nf == AmdGpu::NumberFormat::Float) &&
                   v.GetNumberConversion() == AmdGpu::NumberConversion::None &&
                   v.DstSelect() == AmdGpu::IdentityMapping;
        };
        if ((src_formatted && !is_identity_vec4(src_v)) ||
            (dst_formatted && !is_identity_vec4(dst_v)) ||
            (src_formatted && dst_formatted && src_v.GetNumberFmt() != dst_v.GetNumberFmt())) {
            return fail(4);
        }
    }
    if (!src_s->address || !dst_s->address ||
        (require_precopied && (src_s->kind != CpPreBufferSlot::Kind::PreCopied ||
                               src_s->front_offset == kInvalidFrontOffset))) {
        return fail(6);
    }
    const u64 total_groups = u64{cs_prog.dim_x} * u64{cs_prog.dim_y} * u64{cs_prog.dim_z};
    const u64 shader_span = total_groups * 64ULL * 16ULL;
    const u64 written_size = std::min<u64>(shader_span, dst_s->size);
    if (written_size == 0 || written_size <= min_exclusive_size) {
        return fail(7);
    }
    if (written_size > src_s->size) {
        return fail(8);
    }
    if (written_size > max_inclusive_size) {
        return fail(9);
    }
    if ((written_size & 0xFULL) != 0 || (src_s->address & 3ULL) != 0 ||
        (dst_s->address & 3ULL) != 0) {
        return fail(10);
    }
    if (out_rej) {
        *out_rej = 0;
    }
    out = {src_s, dst_s, written_size};
    return true;
}

bool MatchSmallLinearCopyC52f(const Shader::Info& cs_stage, const AmdGpu::ComputeProgram& cs_prog,
                              const CpPreBufferSlot* slots, u32 num_slots, u64 stream_threshold,
                              LinearCopyMatch& out, u8* out_rej = nullptr) {
    return MatchLinearCopyC52f(cs_stage, cs_prog, slots, num_slots, 0, stream_threshold, true, out,
                               out_rej);
}

} // namespace

bool Rasterizer::FrontHasPendingC52fWrite(VAddr addr, u64 size) {
    if (front_c52f_pending_.empty() || size == 0) {
        return false;
    }
    const u64 done = cache_c52f_done_seq_.load(std::memory_order_acquire);
    std::erase_if(front_c52f_pending_, [done](const PendingC52fWrite& w) { return w.seq <= done; });
    const VAddr end = (addr <= std::numeric_limits<VAddr>::max() - size)
                          ? (addr + size)
                          : std::numeric_limits<VAddr>::max();
    for (const auto& w : front_c52f_pending_) {
        if (w.start < end && addr < w.end) {
            return true;
        }
    }
    return false;
}

u64 Rasterizer::FrontRecordPendingC52fWrite(VAddr addr, u64 size) {
    const u64 done = cache_c52f_done_seq_.load(std::memory_order_acquire);
    std::erase_if(front_c52f_pending_, [done](const PendingC52fWrite& w) { return w.seq <= done; });
    const u64 seq = ++front_c52f_seq_;
    const VAddr end = (addr <= std::numeric_limits<VAddr>::max() - size)
                          ? (addr + size)
                          : std::numeric_limits<VAddr>::max();
    front_c52f_pending_.push_back({addr, end, seq});
    return seq;
}

void Rasterizer::FrontExtractResources(const Pipeline* pipeline) {
    front_buf_slots_.clear();
    front_img_slots_.clear();
    front_smp_slots_.clear();
    const u64 stream_threshold = buffer_cache.GetStreamThreshold();
    const u64 align_min = front_stream_buffer_->UniformAlignment();
    const auto reserve_front = [&](u64 size) -> VideoCore::FrontStreamBuffer::Allocation {
        VideoCore::FrontStreamBuffer::Allocation alloc{};
        front_stream_buffer_->Reserve(size, align_min, alloc, &Rasterizer::BeforeStageWaitThunk,
                                      &Rasterizer::SealFrontChunkThunk,
                                      &Rasterizer::WakeCacheFromFrontThunk, this);
        if (!run_copy_hold_) {
            ArmCopyHold();
        }
        return alloc;
    };

    auto& sc = Skipcache::Framework::Instance();
    if (sc.Active() && sc.ShouldProbe(Skipcache::CacheId::BindingSkipProbe)) [[unlikely]] {
        BindingSkipProbeBody(pipeline);
    }

    const u64 cur_chunk_seq = front_stream_buffer_->ActiveChunkSeq();
    if (front_memo_chunk_seq_ != cur_chunk_seq) {
        for (auto& e : flatbuf_memo_) {
            e.wrap_epoch = 0;
        }
        front_memo_chunk_seq_ = cur_chunk_seq;
    }

    const bool prof = front_prof_active_;
    const auto& regs = liverpool->regs;
    AmdGpu::Image tsharp_scratch{};
    for (const auto* stage : pipeline->GetStages()) {
        if (!stage) {
            continue;
        }
        for (const auto& desc : stage->buffers) {
            CpPreBufferSlot slot{};
            slot.special_type = static_cast<u8>(desc.buffer_type);
            slot.is_written = static_cast<u8>(desc.is_written);
            slot.is_formatted = static_cast<u8>(desc.is_formatted);
            slot.is_dma = static_cast<u8>(stage->uses_dma);
            if (desc.IsSpecial()) {
                if (desc.buffer_type == Shader::BufferType::Flatbuf) {
                    const u32 ubo_size = stage->srt_info.flattened_bufsize_dw * sizeof(u32);
                    if (ubo_size == 0) {
                        slot.kind = CpPreBufferSlot::Kind::Null;
                    } else if (ubo_size <= kFlatbufMemoMaxBytes && stage->flat_ud != nullptr) {
                        u64 h = u64{ubo_size} * 0x9e3779b97f4a7c15ULL;
                        const u32 dw = stage->srt_info.flattened_bufsize_dw;
                        for (u32 d = 0; d < dw; ++d) {
                            h ^= u64{stage->flat_ud[d]} + 0x9e3779b97f4a7c15ULL + (h << 6) +
                                 (h >> 2);
                        }
                        auto& memo = flatbuf_memo_[h & (kFlatbufMemoSlots - 1)];
                        const u64 chunk_tag = front_stream_buffer_->ActiveChunkSeq() + 1;
                        if (memo.wrap_epoch == chunk_tag && memo.size == ubo_size &&
                            memo.hash == h &&
                            std::memcmp(memo.data.data(), stage->flat_ud, ubo_size) == 0) {
                            slot.kind = CpPreBufferSlot::Kind::PreCopied;
                            slot.size = ubo_size;
                            slot.front_offset = memo.offset;
                            if (prof) {
                                ++front_prof_cur_.pre_flat_hit;
                            }
                        } else {
                            const auto alloc = reserve_front(ubo_size);
                            std::memcpy(alloc.dst, stage->flat_ud, ubo_size);
                            memo.hash = h;
                            memo.wrap_epoch = alloc.chunk_seq + 1;
                            front_memo_chunk_seq_ = alloc.chunk_seq;
                            memo.offset = alloc.offset;
                            memo.size = ubo_size;
                            std::memcpy(memo.data.data(), stage->flat_ud, ubo_size);
                            slot.kind = CpPreBufferSlot::Kind::PreCopied;
                            slot.size = ubo_size;
                            slot.front_offset = alloc.offset;
                            if (prof) {
                                ++front_prof_cur_.precopy_cnt;
                                front_prof_cur_.precopy_bytes += ubo_size;
                                ++front_prof_cur_.pre_flat_cnt;
                                front_prof_cur_.pre_flat_bytes += ubo_size;
                            }
                        }
                    } else if (stage->flat_ud != nullptr) {
                        const auto alloc = reserve_front(ubo_size);
                        std::memcpy(alloc.dst, stage->flat_ud, ubo_size);
                        front_memo_chunk_seq_ = alloc.chunk_seq;
                        slot.kind = CpPreBufferSlot::Kind::PreCopied;
                        slot.size = ubo_size;
                        slot.front_offset = alloc.offset;
                        if (prof) {
                            ++front_prof_cur_.precopy_cnt;
                            front_prof_cur_.precopy_bytes += ubo_size;
                            ++front_prof_cur_.pre_flat_cnt;
                            front_prof_cur_.pre_flat_bytes += ubo_size;
                        }
                    } else {
                        slot.kind = CpPreBufferSlot::Kind::Null;
                    }
                } else if (desc.buffer_type == Shader::BufferType::ClipPlanes) {
                    if (regs.clipper_control.user_clip_plane_enable == 0) {
                        slot.kind = CpPreBufferSlot::Kind::Null;
                    } else {
                        static constexpr u32 kClipBytes = AmdGpu::NUM_CLIP_PLANES * 4 * sizeof(float);
                        const auto alloc = reserve_front(kClipBytes);
                        front_memo_chunk_seq_ = alloc.chunk_seq;
                        auto* dst_planes = reinterpret_cast<float*>(alloc.dst);
                        for (u32 i = 0; i < AmdGpu::NUM_CLIP_PLANES; ++i) {
                            const auto& plane = regs.clip_user_data[i];
                            dst_planes[i * 4 + 0] = std::bit_cast<float>(plane.data_x);
                            dst_planes[i * 4 + 1] = std::bit_cast<float>(plane.data_y);
                            dst_planes[i * 4 + 2] = std::bit_cast<float>(plane.data_z);
                            dst_planes[i * 4 + 3] = std::bit_cast<float>(plane.data_w);
                        }
                        slot.kind = CpPreBufferSlot::Kind::PreCopied;
                        slot.size = kClipBytes;
                        slot.front_offset = alloc.offset;
                        if (prof) {
                            ++front_prof_cur_.precopy_cnt;
                            front_prof_cur_.precopy_bytes += kClipBytes;
                            ++front_prof_cur_.pre_clip_cnt;
                            front_prof_cur_.pre_clip_bytes += kClipBytes;
                        }
                    }
                } else {
                    slot.kind = CpPreBufferSlot::Kind::Special;
                }
            } else {
                const auto vsharp = desc.GetSharp(*stage);
                slot.vsharp_raw = std::bit_cast<std::array<u32, 4>>(vsharp);
                slot.stride = vsharp.GetStride();
                const u64 orig_size = vsharp.GetSize();
                slot.address = vsharp.base_address;
                if (orig_size == 0 || vsharp.base_address == 0) {
                    slot.kind = CpPreBufferSlot::Kind::Null;
                    slot.size = 0;
                } else {
                    const void* backing = nullptr;
                    const u64 clamped =
                        memory->ClampRangeAndResolve(vsharp.base_address, orig_size, backing);
                    slot.pre_clamped = 1;
                    slot.size = static_cast<u32>(clamped);
                    if (clamped == 0) {
                        slot.kind = CpPreBufferSlot::Kind::Resolve;
                    } else if (!desc.is_written && clamped <= stream_threshold &&
                               !HasVetoHint(vsharp.base_address, static_cast<u32>(clamped)) &&
                               !FrontHasPendingC52fWrite(vsharp.base_address, clamped)) {
                        const auto alloc = reserve_front(clamped);
                        front_memo_chunk_seq_ = alloc.chunk_seq;
                        if (backing != nullptr) {
                            std::memcpy(alloc.dst, backing, clamped);
                        } else {
                            memory->CopySparseMemory(vsharp.base_address, alloc.dst, clamped);
                        }
                        slot.kind = CpPreBufferSlot::Kind::PreCopied;
                        slot.front_offset = alloc.offset;
                        if (prof) {
                            ++front_prof_cur_.precopy_cnt;
                            front_prof_cur_.precopy_bytes += clamped;
                            ++front_prof_cur_.pre_vsh_cnt;
                            front_prof_cur_.pre_vsh_bytes += clamped;
                        }
                    } else {
                        slot.kind = CpPreBufferSlot::Kind::Resolve;
                    }
                }
            }
            front_buf_slots_.push_back(slot);
        }
        for (const auto& image_desc : stage->images) {
            const AmdGpu::Image& tsharp = image_desc.GetSharpRef(*stage, tsharp_scratch);
            CpPreImageSlot islot{};
            islot.tsharp_raw = std::bit_cast<std::array<u32, 8>>(tsharp);
            front_img_slots_.push_back(islot);
        }
        for (const auto& sampler : stage->samplers) {
            const AmdGpu::Sampler ssharp = sampler.GetSharp(*stage);
            CpPreSamplerSlot sslot{};
            sslot.ssharp_raw = std::bit_cast<std::array<u32, 4>>(ssharp);
            front_smp_slots_.push_back(sslot);
        }
    }
}

void Rasterizer::FrontExtractVertexAndIndex(
    const GraphicsPipeline* pipeline, bool is_indexed, bool is_indirect, u32 index_offset,
    u32 auto_vertex_limit, bool& out_has_vtx_input, u64& out_idx_base, u64& out_idx_clamped_addr,
    u32& out_idx_clamped_size, u64& out_idx_front_off, bool& out_idx_ok, u32& out_max_idx,
    u32& out_num_idx_reg, u32& out_idx_type_raw) {
    const auto& regs = liverpool->regs;
    const u64 stream_threshold = buffer_cache.GetStreamThreshold();
    const u64 align_min = front_stream_buffer_->UniformAlignment();
    const auto reserve_front = [&](u64 size) -> VideoCore::FrontStreamBuffer::Allocation {
        VideoCore::FrontStreamBuffer::Allocation alloc{};
        front_stream_buffer_->Reserve(size, align_min, alloc, &Rasterizer::BeforeStageWaitThunk,
                                      &Rasterizer::SealFrontChunkThunk,
                                      &Rasterizer::WakeCacheFromFrontThunk, this);
        if (!run_copy_hold_) {
            ArmCopyHold();
        }
        return alloc;
    };

    front_vtx_guest_.clear();
    front_vtx_ranges_.clear();
    front_guest_vtx_tmp_.clear();

    const bool is_dyn = instance.IsVertexInputDynamicState();
    const bool layout_memo = vertex_layout_memo_ && is_dyn;
    bool layout_matched = false;
    if (is_dyn) {
        if (layout_memo) {
            layout_matched = ReadVertexLayout(pipeline, front_guest_vtx_tmp_);
        } else {
            VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
            pipeline->GetVertexInputs(layout_attributes_, layout_bindings_, divisors,
                                      front_guest_vtx_tmp_, regs.vgt_instance_step_rate_0,
                                      regs.vgt_instance_step_rate_1);
        }
    } else {
        VertexInputs<vk::VertexInputBindingDescription2EXT> dummy_bindings;
        VertexInputs<vk::VertexInputAttributeDescription2EXT> dummy_attribs;
        VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
        pipeline->GetVertexInputs(dummy_attribs, dummy_bindings, divisors, front_guest_vtx_tmp_,
                                  regs.vgt_instance_step_rate_0, regs.vgt_instance_step_rate_1);
        layout_bindings_.clear();
        layout_attributes_.clear();
    }

    if (is_dyn && !(layout_matched && front_vtx_input_valid_) &&
        (!front_vtx_input_valid_ ||
         !std::ranges::equal(layout_bindings_, front_last_vtx_bindings_) ||
         !std::ranges::equal(layout_attributes_, front_last_vtx_attribs_))) {
        out_has_vtx_input = true;
        front_last_vtx_bindings_ = layout_bindings_;
        front_last_vtx_attribs_ = layout_attributes_;
        front_vtx_input_valid_ = true;
    } else {
        out_has_vtx_input = false;
    }

    const auto precopy_clean_memo = [&](VAddr addr, u32 bytes, const void* backing,
                                        u64& out_front_off, bool& out_copied) {
        const u64 cur_chunk_seq = front_stream_buffer_->ActiveChunkSeq();
        const u64 ep0 = buffer_cache.QueryCleanEpochPublic(addr, bytes);
        const size_t set = ((addr >> 4) ^ (addr >> 16) ^ bytes) & (kFrontPreCopySets - 1);
        const size_t base = set * kFrontPreCopyWays;
        if (ep0 != 0) {
            for (size_t w = 0; w < kFrontPreCopyWays; ++w) {
                const auto& e = front_precopy_memo_[base + w];
                if (e.chunk_seq == cur_chunk_seq && e.clean_epoch == ep0 && e.addr == addr &&
                    e.size == bytes) {
                    if ((front_precopy_rr_[set] & (kFrontPreCopyWays - 1)) == w) {
                        ++front_precopy_rr_[set];
                    }
                    out_front_off = e.front_offset;
                    out_copied = false;
                    return;
                }
            }
        }
        const auto alloc = reserve_front(bytes);
        front_memo_chunk_seq_ = alloc.chunk_seq;
        if (backing != nullptr) {
            std::memcpy(alloc.dst, backing, bytes);
        } else {
            memory->CopySparseMemory(addr, alloc.dst, bytes);
        }
        out_front_off = alloc.offset;
        out_copied = true;
        if (ep0 != 0 && buffer_cache.IsUploadCleanLockFree(addr, bytes) &&
            buffer_cache.QueryCleanEpochPublic(addr, bytes) == ep0) {
            const size_t way = front_precopy_rr_[set]++ & (kFrontPreCopyWays - 1);
            front_precopy_memo_[base + way] = FrontPreCopyEntry{
                .addr = addr,
                .clean_epoch = ep0,
                .front_offset = alloc.offset,
                .chunk_seq = alloc.chunk_seq,
                .size = bytes,
            };
        }
    };

    if (!front_guest_vtx_tmp_.empty()) {
        bool can_clamp_auto = auto_vertex_limit > 0;
        if (can_clamp_auto) {
            const auto& fetch = pipeline->GetFetchShader();
            if (fetch.Empty() || fetch.attributes.size() != front_guest_vtx_tmp_.size()) {
                can_clamp_auto = false;
            } else {
                for (const auto& attr : fetch.attributes) {
                    if (attr.GetStepRate() != Shader::Gcn::VertexAttribute::InstanceIdType::None) {
                        can_clamp_auto = false;
                        break;
                    }
                }
            }
        }
        for (const auto& buffer : front_guest_vtx_tmp_) {
            u32 bsize = buffer.GetSize();
            if (can_clamp_auto && bsize > 0) {
                const u32 stride = buffer.GetStride();
                if (stride > 0) {
                    const u32 bpp = AmdGpu::NumBitsPerBlock(buffer.GetDataFmt());
                    const u64 elem_bytes = bpp > 0 ? ((u64{bpp} + 7ULL) >> 3) : u64{stride};
                    const u64 need = (u64{auto_vertex_limit} - 1ULL) * u64{stride} +
                                     std::max<u64>(elem_bytes, stride);
                    if (need < bsize) {
                        bsize = static_cast<u32>(need);
                    }
                }
            }
            front_vtx_guest_.push_back({buffer.base_address, bsize, buffer.GetStride()});
            if (bsize > 0) {
                const VAddr base = buffer.base_address;
                const VAddr end = base + bsize;
                bool covered = false;
                for (const auto& existing : front_vtx_ranges_) {
                    if (existing.base_address <= base && end <= existing.end_address) {
                        covered = true;
                        break;
                    }
                }
                if (!covered) {
                    front_vtx_ranges_.push_back({base, end, kInvalidFrontOffset, 0});
                }
            }
        }
        if (front_vtx_ranges_.size() > 1) {
            std::sort(front_vtx_ranges_.begin(), front_vtx_ranges_.end(),
                      [](const CpVtxRange& a, const CpVtxRange& b) {
                          return a.base_address < b.base_address;
                      });
            size_t out = 0;
            for (size_t i = 1; i < front_vtx_ranges_.size(); ++i) {
                if (front_vtx_ranges_[out].end_address < front_vtx_ranges_[i].base_address) {
                    front_vtx_ranges_[++out] = front_vtx_ranges_[i];
                } else {
                    front_vtx_ranges_[out].end_address =
                        std::max(front_vtx_ranges_[out].end_address,
                                 front_vtx_ranges_[i].end_address);
                }
            }
            front_vtx_ranges_.resize(out + 1);
        }
        for (auto& r : front_vtx_ranges_) {
            const u64 req_size = r.end_address - r.base_address;
            const void* backing = nullptr;
            const u64 clamped =
                memory->ClampRangeAndResolve(r.base_address, req_size, backing);
            r.clamped_size = clamped;
            if (clamped > 0 && clamped <= stream_threshold &&
                !FrontHasPendingC52fWrite(r.base_address, clamped)) {
                bool copied_now = false;
                precopy_clean_memo(r.base_address, static_cast<u32>(clamped), backing,
                                   r.front_offset, copied_now);
                if (copied_now && front_prof_active_) {
                    ++front_prof_cur_.precopy_cnt;
                    front_prof_cur_.precopy_bytes += clamped;
                    ++front_prof_cur_.pre_vtx_cnt;
                    front_prof_cur_.pre_vtx_bytes += clamped;
                }
            }
        }
    }

    out_idx_base = regs.index_base_address.Address<VAddr>();
    out_max_idx = regs.max_index_size;
    out_num_idx_reg = regs.num_indices;
    out_idx_type_raw = std::bit_cast<u32>(regs.index_buffer_type);
    out_idx_clamped_addr = 0;
    out_idx_clamped_size = 0;
    out_idx_front_off = kInvalidFrontOffset;
    out_idx_ok = false;

    if (is_indexed && !is_indirect) {
        const bool is_index16 = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16;
        const u32 index_size = is_index16 ? sizeof(u16) : sizeof(u32);
        const VAddr index_address = out_idx_base + u64(index_offset) * index_size;
        const u32 num_idx = std::min(out_num_idx_reg, out_max_idx);
        const u64 requested_size = u64(num_idx) * index_size;
        const void* backing = nullptr;
        const u64 mapped = (index_address != 0 && requested_size != 0)
                               ? memory->ClampRangeAndResolve(index_address, requested_size, backing)
                               : 0;
        const u32 aligned_size = static_cast<u32>(Common::AlignDown(mapped, index_size));
        out_idx_clamped_addr = index_address;
        out_idx_clamped_size = aligned_size;
        if (aligned_size != 0) {
            out_idx_ok = true;
            if (aligned_size <= stream_threshold &&
                !FrontHasPendingC52fWrite(index_address, aligned_size)) {
                bool copied_now = false;
                precopy_clean_memo(index_address, aligned_size, backing, out_idx_front_off,
                                   copied_now);
                if (copied_now && front_prof_active_) {
                    ++front_prof_cur_.precopy_cnt;
                    front_prof_cur_.precopy_bytes += aligned_size;
                    ++front_prof_cur_.pre_idx_cnt;
                    front_prof_cur_.pre_idx_bytes += aligned_size;
                }
            }
        }
    }
}

void Rasterizer::FrontDraw(bool is_indexed, u32 index_offset) {
    const bool prof = front_prof_active_;
    const u64 t0 = prof ? Common::FencedRDTSC() : 0;
    if (prof) {
        ++front_prof_cur_.draws;
    }

    const auto& regs = liverpool->regs;
    const u64 gfx_stamp = liverpool->GetGfxStateStamp();
    if (!liverpool->IsGfxStampActive() || gfx_stamp != filter_true_stamp_) {
        bool depth_copy = false;
        bool stencil_copy = false;
        const auto kind = ClassifyFilterDraw(depth_copy, stencil_copy);
        if (kind == FrontFilterKind::Skip) {
            if (prof) {
                front_prof_cur_.pipe_ticks += Common::FencedRDTSC() - t0;
            }
            return;
        }
        if (kind != FrontFilterKind::Proceed) {
            SyncFrontRtRegs();
            SyncFrontDynRegs();
            u8* dst = cp_stage_stream_->BeginPacket(CpStageOp::FilterAction, 4);
            dst[0] = static_cast<u8>(kind);
            dst[1] = static_cast<u8>(depth_copy);
            dst[2] = static_cast<u8>(stencil_copy);
            dst[3] = 0;
            cp_stage_stream_->CommitPacket(false);
            if (prof) {
                front_prof_cur_.pipe_ticks += Common::FencedRDTSC() - t0;
            }
            return;
        }
        if (liverpool->IsGfxStampActive()) {
            filter_true_stamp_ = gfx_stamp;
        }
    }

    const DrawIndirectParams params = {.is_indirect = false};
    const GraphicsPipeline* pipeline = pipeline_cache.GetGraphicsPipeline(params);
    if (!pipeline) {
        if (prof) {
            front_prof_cur_.pipe_ticks += Common::FencedRDTSC() - t0;
        }
        return;
    }
    const bool owned_hold = !run_copy_hold_;
    if (owned_hold) {
        ArmCopyHold();
    }
    const u64 t1 = prof ? Common::FencedRDTSC() : 0;
    if (prof) {
        front_prof_cur_.pipe_ticks += t1 - t0;
    }

    SyncFrontRtRegs();
    SyncFrontDynRegs();
    front_gfx_stamp_ = gfx_stamp;
    const u64 t1r = prof ? Common::FencedRDTSC() : 0;
    if (prof) {
        front_prof_cur_.regs_ticks += t1r - t1;
    }

    const auto& vs_info = pipeline->GetStage(Shader::SwStage::Vertex);
    const auto& fetch_shader = pipeline->GetFetchShader();
    const auto [vertex_offset, instance_offset] = GetDrawOffsets(regs, vs_info, fetch_shader);
    u32 auto_vertex_limit = 0;
    if (clamp_auto_vtx_ && !is_indexed && regs.num_instances.NumInstances() <= 1 &&
        regs.num_indices > 0 && instance_offset == 0 && !fetch_shader.Empty()) {
        const u64 limit64 = u64{vertex_offset} + u64{regs.num_indices};
        if (limit64 <= std::numeric_limits<u32>::max()) {
            auto_vertex_limit = static_cast<u32>(limit64);
        }
    }

    FrontExtractResources(pipeline);
    const u64 t2 = prof ? Common::FencedRDTSC() : 0;
    if (prof) {
        front_prof_cur_.res_ticks += t2 - t1r;
    }

    bool has_vtx_input = false;
    u64 idx_base = 0;
    u64 idx_clamped_addr = 0;
    u32 idx_clamped_size = 0;
    u64 idx_front_off = kInvalidFrontOffset;
    bool idx_ok = false;
    u32 max_idx = 0;
    u32 num_idx_reg = 0;
    u32 idx_type_raw = 0;
    FrontExtractVertexAndIndex(pipeline, is_indexed, false, index_offset, auto_vertex_limit,
                               has_vtx_input, idx_base, idx_clamped_addr, idx_clamped_size,
                               idx_front_off, idx_ok, max_idx, num_idx_reg, idx_type_raw);
    if (prof) {
        front_prof_cur_.vtx_ticks += Common::FencedRDTSC() - t2;
    }

    const u32 bind_bytes = has_vtx_input
                               ? static_cast<u32>(front_last_vtx_bindings_.size() *
                                                      sizeof(vk::VertexInputBindingDescription2EXT) +
                                                  front_last_vtx_attribs_.size() *
                                                      sizeof(vk::VertexInputAttributeDescription2EXT))
                               : 0u;
    const u32 payload_bytes =
        sizeof(CpDrawPayload) + bind_bytes +
        static_cast<u32>(front_vtx_guest_.size() * sizeof(CpVtxGuest) +
                         front_vtx_ranges_.size() * sizeof(CpVtxRange) +
                         front_buf_slots_.size() * sizeof(CpPreBufferSlot) +
                         front_img_slots_.size() * sizeof(CpPreImageSlot) +
                         front_smp_slots_.size() * sizeof(CpPreSamplerSlot));
    const u64 tpkt = prof ? Common::FencedRDTSC() : 0;
    u8* dst = cp_stage_stream_->BeginPacket(CpStageOp::Draw, payload_bytes);
    const CpDrawPayload header{
        .pipeline = pipeline,
        .gfx_stamp = gfx_stamp,
        .index_base_address = idx_base,
        .index_clamped_address = idx_clamped_addr,
        .index_front_offset = idx_front_off,
        .index_clamped_size = idx_clamped_size,
        .index_offset = index_offset,
        .max_index_size = max_idx,
        .num_indices_reg = num_idx_reg,
        .index_buffer_type_raw = idx_type_raw,
        .num_indices = regs.num_indices,
        .num_instances = regs.num_instances.NumInstances(),
        .vertex_offset = vertex_offset,
        .instance_offset = instance_offset,
        .first_index = 0,
        .auto_vertex_limit = auto_vertex_limit,
        .is_indexed = static_cast<u8>(is_indexed),
        .index_clamped_ok = static_cast<u8>(idx_ok),
        .has_vtx_input = static_cast<u8>(has_vtx_input),
        .num_vtx_bindings = static_cast<u8>(has_vtx_input ? front_last_vtx_bindings_.size() : 0),
        .num_vtx_attribs = static_cast<u8>(has_vtx_input ? front_last_vtx_attribs_.size() : 0),
        .num_vtx_guest = static_cast<u8>(front_vtx_guest_.size()),
        .num_vtx_ranges = static_cast<u8>(front_vtx_ranges_.size()),
        .num_buf_slots = static_cast<u16>(front_buf_slots_.size()),
        .num_img_slots = static_cast<u16>(front_img_slots_.size()),
        .num_smp_slots = static_cast<u16>(front_smp_slots_.size()),
    };
    std::memcpy(dst, &header, sizeof(header));
    u8* cur = dst + sizeof(header);
    if (has_vtx_input) {
        const size_t bb =
            front_last_vtx_bindings_.size() * sizeof(vk::VertexInputBindingDescription2EXT);
        const size_t ab =
            front_last_vtx_attribs_.size() * sizeof(vk::VertexInputAttributeDescription2EXT);
        std::memcpy(cur, front_last_vtx_bindings_.data(), bb);
        cur += bb;
        std::memcpy(cur, front_last_vtx_attribs_.data(), ab);
        cur += ab;
    }
    const auto append_vec = [&](const auto& vec) {
        if (!vec.empty()) {
            const size_t bytes = vec.size() * sizeof(vec[0]);
            std::memcpy(cur, vec.data(), bytes);
            cur += bytes;
        }
    };
    append_vec(front_vtx_guest_);
    append_vec(front_vtx_ranges_);
    append_vec(front_buf_slots_);
    append_vec(front_img_slots_);
    append_vec(front_smp_slots_);
    if (owned_hold && !in_packet_run_) {
        DropCopyHold(hold_drops_cmd_);
    }
    front_stream_buffer_->FlushPendingNonCoherent();
    cp_stage_stream_->CommitPacket(false);
    if (prof) {
        front_prof_cur_.pkt_ticks += Common::FencedRDTSC() - tpkt;
    }
}

void Rasterizer::FrontDrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 stride,
                                   u32 max_count, VAddr count_address, u16 vertex_sgpr_offset,
                                   u16 instance_sgpr_offset) {
    ScopedCpBucket indir_guard{front_prof_active_, front_prof_cur_.indir_ticks};
    const u64 gfx_stamp = liverpool->GetGfxStateStamp();
    if (!liverpool->IsGfxStampActive() || gfx_stamp != filter_true_stamp_) {
        bool depth_copy = false;
        bool stencil_copy = false;
        const auto kind = ClassifyFilterDraw(depth_copy, stencil_copy);
        if (kind == FrontFilterKind::Skip) {
            return;
        }
        if (kind != FrontFilterKind::Proceed) {
            SyncFrontRtRegs();
            SyncFrontDynRegs();
            u8* dst = cp_stage_stream_->BeginPacket(CpStageOp::FilterAction, 4);
            dst[0] = static_cast<u8>(kind);
            dst[1] = static_cast<u8>(depth_copy);
            dst[2] = static_cast<u8>(stencil_copy);
            dst[3] = 0;
            cp_stage_stream_->CommitPacket(false);
            return;
        }
        if (liverpool->IsGfxStampActive()) {
            filter_true_stamp_ = gfx_stamp;
        }
    }

    const DrawIndirectParams params = {
        .vertex_sgpr_offset = vertex_sgpr_offset,
        .instance_sgpr_offset = instance_sgpr_offset,
        .is_indirect = true,
    };
    const GraphicsPipeline* pipeline = pipeline_cache.GetGraphicsPipeline(params);
    if (!pipeline) {
        return;
    }
    const bool owned_hold = !run_copy_hold_;
    if (owned_hold) {
        ArmCopyHold();
    }

    SyncFrontRtRegs();
    SyncFrontDynRegs();
    front_gfx_stamp_ = gfx_stamp;

    FrontExtractResources(pipeline);

    bool has_vtx_input = false;
    u64 idx_base = 0;
    u64 idx_clamped_addr = 0;
    u32 idx_clamped_size = 0;
    u64 idx_front_off = kInvalidFrontOffset;
    bool idx_ok = false;
    u32 max_idx = 0;
    u32 num_idx_reg = 0;
    u32 idx_type_raw = 0;
    FrontExtractVertexAndIndex(pipeline, is_indexed, true, 0, 0, has_vtx_input, idx_base,
                               idx_clamped_addr, idx_clamped_size, idx_front_off, idx_ok, max_idx,
                               num_idx_reg, idx_type_raw);

    const u32 bind_bytes = has_vtx_input
                               ? static_cast<u32>(front_last_vtx_bindings_.size() *
                                                      sizeof(vk::VertexInputBindingDescription2EXT) +
                                                  front_last_vtx_attribs_.size() *
                                                      sizeof(vk::VertexInputAttributeDescription2EXT))
                               : 0u;
    const u32 payload_bytes =
        sizeof(CpDrawIndirectPayload) + bind_bytes +
        static_cast<u32>(front_vtx_guest_.size() * sizeof(CpVtxGuest) +
                         front_vtx_ranges_.size() * sizeof(CpVtxRange) +
                         front_buf_slots_.size() * sizeof(CpPreBufferSlot) +
                         front_img_slots_.size() * sizeof(CpPreImageSlot) +
                         front_smp_slots_.size() * sizeof(CpPreSamplerSlot));
    u8* dst = cp_stage_stream_->BeginPacket(CpStageOp::DrawIndirect, payload_bytes);
    const CpDrawIndirectPayload header{
        .pipeline = pipeline,
        .gfx_stamp = gfx_stamp,
        .arg_address = arg_address,
        .count_address = count_address,
        .index_base_address = idx_base,
        .max_index_size = max_idx,
        .num_indices_reg = num_idx_reg,
        .index_buffer_type_raw = idx_type_raw,
        .offset = offset,
        .stride = stride,
        .max_count = max_count,
        .auto_vertex_limit = 0,
        .is_indexed = static_cast<u8>(is_indexed),
        .has_vtx_input = static_cast<u8>(has_vtx_input),
        .num_vtx_bindings = static_cast<u8>(has_vtx_input ? front_last_vtx_bindings_.size() : 0),
        .num_vtx_attribs = static_cast<u8>(has_vtx_input ? front_last_vtx_attribs_.size() : 0),
        .num_vtx_guest = static_cast<u8>(front_vtx_guest_.size()),
        .num_vtx_ranges = static_cast<u8>(front_vtx_ranges_.size()),
        .num_buf_slots = static_cast<u16>(front_buf_slots_.size()),
        .num_img_slots = static_cast<u16>(front_img_slots_.size()),
        .num_smp_slots = static_cast<u16>(front_smp_slots_.size()),
    };
    std::memcpy(dst, &header, sizeof(header));
    u8* cur = dst + sizeof(header);
    if (has_vtx_input) {
        const size_t bb =
            front_last_vtx_bindings_.size() * sizeof(vk::VertexInputBindingDescription2EXT);
        const size_t ab =
            front_last_vtx_attribs_.size() * sizeof(vk::VertexInputAttributeDescription2EXT);
        std::memcpy(cur, front_last_vtx_bindings_.data(), bb);
        cur += bb;
        std::memcpy(cur, front_last_vtx_attribs_.data(), ab);
        cur += ab;
    }
    const auto append_vec = [&](const auto& vec) {
        if (!vec.empty()) {
            const size_t bytes = vec.size() * sizeof(vec[0]);
            std::memcpy(cur, vec.data(), bytes);
            cur += bytes;
        }
    };
    append_vec(front_vtx_guest_);
    append_vec(front_vtx_ranges_);
    append_vec(front_buf_slots_);
    append_vec(front_img_slots_);
    append_vec(front_smp_slots_);
    if (owned_hold && !in_packet_run_) {
        DropCopyHold(hold_drops_cmd_);
    }
    front_stream_buffer_->FlushPendingNonCoherent();
    cp_stage_stream_->CommitPacket(false);
}

void Rasterizer::FrontDispatchDirect() {
    const bool prof = front_prof_active_;
    const u64 t0 = prof ? Common::FencedRDTSC() : 0;
    if (prof) {
        ++front_prof_cur_.dispatches;
    }

    const auto& cs_program = liverpool->GetCsRegs();
    const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline();
    if (!pipeline) {
        if (prof) {
            front_prof_cur_.pipe_ticks += Common::FencedRDTSC() - t0;
        }
        return;
    }
    const u64 t1 = prof ? Common::FencedRDTSC() : 0;
    if (prof) {
        front_prof_cur_.pipe_ticks += t1 - t0;
    }

    const bool owned_hold = !run_copy_hold_;
    if (owned_hold) {
        ArmCopyHold();
    }

    const auto& cs = pipeline->GetStage(Shader::SwStage::Compute);
    static constexpr u64 kHleCopyShaderHash = 0xfefebf9f;
    const u64 ctrl_bytes = u64{cs_program.dim_x} * sizeof(CpHleCopyCtrl);
    bool is_hle_copy = (cs.pgm_hash == kHleCopyShaderHash) && (ctrl_bytes <= 256_KB);
    front_hle_ctrls_.clear();
    if (is_hle_copy && cs.buffers.size() >= 1 && cs_program.dim_x > 0) {
        const auto ctl_sharp = cs.buffers[0].GetSharp(cs);
        if (ctl_sharp.base_address != 0 &&
            !FrontHasPendingC52fWrite(ctl_sharp.base_address, ctrl_bytes) &&
            memory->ClampRangeSize(ctl_sharp.base_address, ctrl_bytes) == ctrl_bytes) {
            const auto* ctl_ptr = reinterpret_cast<const CpHleCopyCtrl*>(ctl_sharp.base_address);
            front_hle_ctrls_.resize(cs_program.dim_x);
            std::memcpy(front_hle_ctrls_.data(), ctl_ptr, ctrl_bytes);
        } else {
            is_hle_copy = false;
        }
    }

    const u64 treg0 = prof ? Common::FencedRDTSC() : 0;
    SyncFrontDynRegs();
    const u64 treg1 = prof ? Common::FencedRDTSC() : 0;
    FrontExtractResources(pipeline);
    if (owned_hold && !in_packet_run_) {
        DropCopyHold(hold_drops_cmd_);
    }
    if (prof) {
        const u64 tdone = Common::FencedRDTSC();
        const u64 reg_dt = treg1 - treg0;
        const u64 tot_dt = tdone - t1;
        front_prof_cur_.regs_ticks += reg_dt;
        front_prof_cur_.res_ticks += tot_dt > reg_dt ? (tot_dt - reg_dt) : 0;
    }

    u64 c52f_seq = 0;
    bool matched_small_c52f = false;
    if (cs.pgm_hash == kLinearCopyShaderHash && EmulatorSettings.IsC52fCpuCopy()) {
        LinearCopyMatch m{};
        if (MatchSmallLinearCopyC52f(cs, cs_program, front_buf_slots_.data(),
                                     static_cast<u32>(front_buf_slots_.size()),
                                     buffer_cache.GetStreamThreshold(), m)) {
            c52f_seq = FrontRecordPendingC52fWrite(m.dst->address, m.copy_size);
            front_pending_fence_sync_ = true;
            front_fence_from_c52f_seq_ = true;
            matched_small_c52f = true;
        }
    }
    if (!matched_small_c52f) {
        FrontMarkComputeFenceSync(cs);
    }

    const u32 hle_bytes = static_cast<u32>(front_hle_ctrls_.size() * sizeof(CpHleCopyCtrl));
    const u32 payload_bytes =
        sizeof(CpDispatchPayload) +
        static_cast<u32>(front_buf_slots_.size() * sizeof(CpPreBufferSlot) +
                         front_img_slots_.size() * sizeof(CpPreImageSlot) +
                         front_smp_slots_.size() * sizeof(CpPreSamplerSlot)) +
        hle_bytes;
    const u64 tpkt = prof ? Common::FencedRDTSC() : 0;
    u8* dst = cp_stage_stream_->BeginPacket(CpStageOp::Dispatch, payload_bytes);
    const CpDispatchPayload header{
        .pipeline = pipeline,
        .cs_program = cs_program,
        .hle_ctrl_count = static_cast<u32>(front_hle_ctrls_.size()),
        .num_buf_slots = static_cast<u16>(front_buf_slots_.size()),
        .num_img_slots = static_cast<u16>(front_img_slots_.size()),
        .num_smp_slots = static_cast<u16>(front_smp_slots_.size()),
        .is_hle_copy = static_cast<u8>(is_hle_copy),
        .c52f_seq = c52f_seq,
    };
    std::memcpy(dst, &header, sizeof(header));
    u8* cur = dst + sizeof(header);
    const auto append_vec = [&](const auto& vec) {
        if (!vec.empty()) {
            const size_t bytes = vec.size() * sizeof(vec[0]);
            std::memcpy(cur, vec.data(), bytes);
            cur += bytes;
        }
    };
    append_vec(front_buf_slots_);
    append_vec(front_img_slots_);
    append_vec(front_smp_slots_);
    append_vec(front_hle_ctrls_);
    front_stream_buffer_->FlushPendingNonCoherent();
    cp_stage_stream_->CommitPacket(!in_packet_run_);
    if (prof) {
        front_prof_cur_.pkt_ticks += Common::FencedRDTSC() - tpkt;
    }
}

void Rasterizer::FrontMarkComputeFenceSync(const Shader::Info& cs) noexcept {
    if (cs.pgm_hash != kLinearCopyShaderHash) {
        return;
    }
    for (const auto& slot : front_buf_slots_) {
        if (slot.is_written && slot.size > 0 &&
            slot.size <= VideoCore::BufferCache::kReadbackWatchMaxBytes) {
            front_pending_fence_sync_ = true;
            front_fence_from_rbw_ = true;
            return;
        }
    }
}

void Rasterizer::FrontDispatchIndirect(VAddr address, u32 offset, u32 size) {
    ScopedCpBucket indir_guard{front_prof_active_, front_prof_cur_.indir_ticks};
    const auto& cs_program = liverpool->GetCsRegs();
    const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline();
    if (!pipeline) {
        return;
    }
    const bool owned_hold = !run_copy_hold_;
    if (owned_hold) {
        ArmCopyHold();
    }

    SyncFrontDynRegs();
    FrontExtractResources(pipeline);
    if (owned_hold && !in_packet_run_) {
        DropCopyHold(hold_drops_cmd_);
    }
    FrontMarkComputeFenceSync(pipeline->GetStage(Shader::SwStage::Compute));

    const u32 payload_bytes =
        sizeof(CpDispatchIndirectPayload) +
        static_cast<u32>(front_buf_slots_.size() * sizeof(CpPreBufferSlot) +
                         front_img_slots_.size() * sizeof(CpPreImageSlot) +
                         front_smp_slots_.size() * sizeof(CpPreSamplerSlot));
    u8* dst = cp_stage_stream_->BeginPacket(CpStageOp::DispatchIndirect, payload_bytes);
    const CpDispatchIndirectPayload header{
        .pipeline = pipeline,
        .cs_program = cs_program,
        .address = address,
        .offset = offset,
        .size = size,
        .num_buf_slots = static_cast<u16>(front_buf_slots_.size()),
        .num_img_slots = static_cast<u16>(front_img_slots_.size()),
        .num_smp_slots = static_cast<u16>(front_smp_slots_.size()),
    };
    std::memcpy(dst, &header, sizeof(header));
    u8* cur = dst + sizeof(header);
    const auto append_vec = [&](const auto& vec) {
        if (!vec.empty()) {
            const size_t bytes = vec.size() * sizeof(vec[0]);
            std::memcpy(cur, vec.data(), bytes);
            cur += bytes;
        }
    };
    append_vec(front_buf_slots_);
    append_vec(front_img_slots_);
    append_vec(front_smp_slots_);
    front_stream_buffer_->FlushPendingNonCoherent();
    cp_stage_stream_->CommitPacket(!in_packet_run_);
}

void Rasterizer::ExecCacheDraw(const CpDrawPayload& p, const u8* trailing) {
    scheduler.ResumeAsync();
    const bool cp_prof = cp_prof_active_;
    u64 cp_t = cp_prof ? Common::FencedRDTSC() : 0;
    const auto cp_take = [&](u64& bucket) {
        if (cp_prof) [[unlikely]] {
            const u64 now = Common::FencedRDTSC();
            bucket += now - cp_t;
            cp_t = now;
        }
    };
    if (cp_prof) [[unlikely]] {
        ++cp_prof_cur_.draws;
    }

    Skipcache::Framework::Instance().OnDraw();
    scheduler.PopPendingOperations();
    cp_take(cp_prof_cur_.pop_ops_ticks);

    cache_gfx_stamp_ = p.gfx_stamp;

    const u8* cur = trailing;
    if (p.has_vtx_input) {
        const auto* b = reinterpret_cast<const vk::VertexInputBindingDescription2EXT*>(cur);
        cur += p.num_vtx_bindings * sizeof(vk::VertexInputBindingDescription2EXT);
        const auto* a = reinterpret_cast<const vk::VertexInputAttributeDescription2EXT*>(cur);
        cur += p.num_vtx_attribs * sizeof(vk::VertexInputAttributeDescription2EXT);
        cache_vtx_bindings_.assign(b, b + p.num_vtx_bindings);
        cache_vtx_attribs_.assign(a, a + p.num_vtx_attribs);
        cache_vtx_input_dirty_ = true;
    }

    CpStageResourceView view{};
    view.vtx_guest = reinterpret_cast<const CpVtxGuest*>(cur);
    view.num_vtx_guest = p.num_vtx_guest;
    cur += p.num_vtx_guest * sizeof(CpVtxGuest);
    view.vtx_ranges = reinterpret_cast<const CpVtxRange*>(cur);
    view.num_vtx_ranges = p.num_vtx_ranges;
    cur += p.num_vtx_ranges * sizeof(CpVtxRange);
    view.buf_slots = reinterpret_cast<const CpPreBufferSlot*>(cur);
    view.num_buf_slots = p.num_buf_slots;
    cur += p.num_buf_slots * sizeof(CpPreBufferSlot);
    view.img_slots = reinterpret_cast<const CpPreImageSlot*>(cur);
    view.num_img_slots = p.num_img_slots;
    cur += p.num_img_slots * sizeof(CpPreImageSlot);
    view.smp_slots = reinterpret_cast<const CpPreSamplerSlot*>(cur);
    view.num_smp_slots = p.num_smp_slots;
    view.vtx_bindings = cache_vtx_bindings_.data();
    view.num_vtx_bindings = static_cast<u32>(cache_vtx_bindings_.size());
    view.vtx_attribs = cache_vtx_attribs_.data();
    view.num_vtx_attribs = static_cast<u32>(cache_vtx_attribs_.size());
    view.has_vtx_input = p.has_vtx_input != 0;
    view.draw_payload = &p;
    view.front_stream_buf = front_stream_buffer_.get();

    active_stage_view_ = &view;
    struct ClearViewGuard {
        CpStageResourceView*& ptr;
        ~ClearViewGuard() {
            ptr = nullptr;
        }
    } view_guard{active_stage_view_};
    cp_take(cp_prof_cur_.view_ticks);

    const GraphicsPipeline* pipeline = p.pipeline;
    auto& gens = Skipcache::Framework::Instance().Gens();
    const u64 gfx_stamp = CacheGfxStamp();
    bool glue = glue_.armed && gfx_stamp == glue_.gfx_stamp && pipeline == glue_.pipeline &&
                rt_memo_.valid &&
                gens.tex_gen.load(std::memory_order_acquire) == rt_memo_.tex_gen &&
                gens.pipe_gen.load(std::memory_order_acquire) == rt_memo_.pipe_gen;
    glue_.armed = false;
    const bool glue_shadow = glue_mode_ == 3;
    glue_probes_ += glue_mode_ != 0;
    bool rt_ok;
    if (glue && !glue_shadow) {
        RtMemoReplay();
        rt_ok = true;
    } else {
        glue_entry_miss_ += glue_mode_ != 0 && !glue;
        rt_ok = PrepareRenderState(pipeline);
    }
    cp_take(cp_prof_cur_.prep_rt_ticks);

    if (!BindResources(pipeline)) {
        return;
    }
    if (cp_prof) [[unlikely]] {
        cp_t = Common::FencedRDTSC();
    }

    if (glue) {
        const auto& c = br_cache_;
        const bool bind_ok = c.valid && scheduler.CurrentTick() == c.token.tick &&
                             gens.mem_gen.load(std::memory_order_acquire) == c.token.mem_gen &&
                             gens.tex_gen.load(std::memory_order_acquire) == c.token.tex_gen &&
                             gens.pipe_gen.load(std::memory_order_acquire) == c.token.pipe_gen &&
                             gens.img_dirty_gen == c.token.img_dirty_gen &&
                             gens.meta_gen == c.meta_gen && gens.layout_gen == c.layout_gen &&
                             draw_samples_target_ == c.attachment_feedback_loop;
        glue_bind_miss_ += !bind_ok;
        glue = bind_ok;
    }
    const RenderState* state_ptr;
    if (glue && !glue_shadow) {
        state_ptr = &BrReplay(pipeline);
        glue_br_ok_ = true;
    } else {
        state_ptr = &BeginRendering(pipeline);
    }
    cp_take(cp_prof_cur_.prep_rt_ticks);

    BindVertexBuffers(pipeline, p.auto_vertex_limit);
    if (p.is_indexed) {
        BindIndexBuffer(p.index_offset, false);
    }
    cp_take(cp_prof_cur_.vtx_idx_ticks);

    if (needs_barrier) {
        runtime.FlushBarriers();
    }
    cp_take(cp_prof_cur_.barriers_ticks);

    pipeline->BindResources({bind_writes_, bind_write_n_}, push_data, bind_buffer_n_,
                            bind_image_n_);
    cp_take(cp_prof_cur_.desc_ticks);

    if (glue) {
        const u32 flags = 1u | (u32(attachment_feedback_loop) << 1) | (u32(p.is_indexed != 0) << 2);
        const bool dyn_ok_term =
            dyn_memo_.flags == flags &&
            scheduler.GetDynamicState().invalidate_gen == dyn_memo_.dyn_gen &&
            gens.pipe_gen.load(std::memory_order_acquire) == dyn_memo_.pipe_gen;
        glue_dyn_miss_ += !dyn_ok_term;
        glue = dyn_ok_term;
    }
    const bool dyn_ok = (glue && !glue_shadow) || UpdateDynamicState(pipeline, p.is_indexed != 0);
    scheduler.BeginRendering(*state_ptr);
    if (scheduler.IsGpuProfActive()) [[unlikely]] {
        scheduler.ProfTagCurrentRenderPass(RenderPassTagHash(pipeline));
    }
    if (glue_shadow && glue && !(rt_ok && glue_br_ok_ && dyn_ok)) {
        ++glue_div_;
    }

    BindPipelineDedup(vk::PipelineBindPoint::eGraphics, pipeline->Handle());

    if (p.is_indexed) {
        scheduler.DrawIndexed(p.num_indices, p.num_instances, p.first_index, p.vertex_offset,
                              p.instance_offset);
    } else {
        scheduler.Draw(p.num_indices, p.num_instances, p.vertex_offset, p.instance_offset);
    }
    DebugState.IncDrawCall();

    glue_.armed = glue_mode_ != 0 && rt_ok && glue_br_ok_ && dyn_ok;
    glue_.gfx_stamp = gfx_stamp;
    glue_.pipeline = pipeline;
    glue_arms_ += glue_.armed;
    glue_hits_ += glue;
    cp_take(cp_prof_cur_.dyn_draw_ticks);

    ResetBindings(false);
    const u64 tfl = cp_prof ? Common::FencedRDTSC() : 0;
    if (front_stream_buffer_ && front_stream_buffer_->ShouldFlushForWaiter()) {
        scheduler.Flush(Scheduler::FlushReason::Drain);
    } else if (flush_draw_interval_ != 0) {
        MaybeIntervalFlush(false);
    }
    if (cp_prof) [[unlikely]] {
        cp_prof_cur_.flush_ticks += Common::FencedRDTSC() - tfl;
    }
}

void Rasterizer::ExecCacheDrawIndirect(const CpDrawIndirectPayload& p, const u8* trailing) {
    scheduler.ResumeAsync();
    scheduler.PopPendingOperations();
    cache_gfx_stamp_ = p.gfx_stamp;

    const u8* cur = trailing;
    if (p.has_vtx_input) {
        const auto* b = reinterpret_cast<const vk::VertexInputBindingDescription2EXT*>(cur);
        cur += p.num_vtx_bindings * sizeof(vk::VertexInputBindingDescription2EXT);
        const auto* a = reinterpret_cast<const vk::VertexInputAttributeDescription2EXT*>(cur);
        cur += p.num_vtx_attribs * sizeof(vk::VertexInputAttributeDescription2EXT);
        cache_vtx_bindings_.assign(b, b + p.num_vtx_bindings);
        cache_vtx_attribs_.assign(a, a + p.num_vtx_attribs);
        cache_vtx_input_dirty_ = true;
    }

    CpStageResourceView view{};
    view.vtx_guest = reinterpret_cast<const CpVtxGuest*>(cur);
    view.num_vtx_guest = p.num_vtx_guest;
    cur += p.num_vtx_guest * sizeof(CpVtxGuest);
    view.vtx_ranges = reinterpret_cast<const CpVtxRange*>(cur);
    view.num_vtx_ranges = p.num_vtx_ranges;
    cur += p.num_vtx_ranges * sizeof(CpVtxRange);
    view.buf_slots = reinterpret_cast<const CpPreBufferSlot*>(cur);
    view.num_buf_slots = p.num_buf_slots;
    cur += p.num_buf_slots * sizeof(CpPreBufferSlot);
    view.img_slots = reinterpret_cast<const CpPreImageSlot*>(cur);
    view.num_img_slots = p.num_img_slots;
    cur += p.num_img_slots * sizeof(CpPreImageSlot);
    view.smp_slots = reinterpret_cast<const CpPreSamplerSlot*>(cur);
    view.num_smp_slots = p.num_smp_slots;
    view.vtx_bindings = cache_vtx_bindings_.data();
    view.num_vtx_bindings = static_cast<u32>(cache_vtx_bindings_.size());
    view.vtx_attribs = cache_vtx_attribs_.data();
    view.num_vtx_attribs = static_cast<u32>(cache_vtx_attribs_.size());
    view.has_vtx_input = p.has_vtx_input != 0;
    view.draw_indir_payload = &p;
    view.front_stream_buf = front_stream_buffer_.get();

    active_stage_view_ = &view;
    struct ClearViewGuard {
        CpStageResourceView*& ptr;
        ~ClearViewGuard() {
            ptr = nullptr;
        }
    } view_guard{active_stage_view_};

    const GraphicsPipeline* pipeline = p.pipeline;
    glue_.armed = false;
    PrepareRenderState(pipeline);
    if (!BindResources(pipeline)) {
        return;
    }
    const RenderState& state = BeginRendering(pipeline);
    {
        std::optional<Core::MemoryManager::GuestCopyScope> vtx_copy_scope;
        if (batch_copy_lock_ && !Core::MemoryManager::InGuestCopyScope()) {
            vtx_copy_scope.emplace(memory);
        }
        BindVertexBuffers(pipeline);
        if (p.is_indexed) {
            BindIndexBuffer(0, true);
        }
    }

    const auto size = p.stride * p.max_count;
    const auto [buffer, base] = buffer_cache.ObtainBuffer(p.arg_address + p.offset, size);
    needs_barrier |= runtime.IsBufferAccessed(buffer, base, size, false,
                                              vk::PipelineStageFlagBits2::eAllGraphics,
                                              kGraphicsBufferReadAccess);
    bound_buffers.emplace_back(buffer, base, size, vk::AccessFlagBits2::eIndirectCommandRead);

    const VideoCore::Buffer* count_buffer = nullptr;
    u64 count_offset = 0;
    if (p.count_address != 0) {
        std::tie(count_buffer, count_offset) = buffer_cache.ObtainBuffer(p.count_address, 4);
        needs_barrier |= runtime.IsBufferAccessed(count_buffer, count_offset, 4, false,
                                                  vk::PipelineStageFlagBits2::eAllGraphics,
                                                  kGraphicsBufferReadAccess);
        bound_buffers.emplace_back(count_buffer, count_offset, 4,
                                   vk::AccessFlagBits2::eIndirectCommandRead);
    }

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    pipeline->BindResources({bind_writes_, bind_write_n_}, push_data, bind_buffer_n_,
                            bind_image_n_);
    UpdateDynamicState(pipeline, p.is_indexed != 0);
    scheduler.BeginRendering(state);
    if (scheduler.IsGpuProfActive()) [[unlikely]] {
        scheduler.ProfTagCurrentRenderPass(RenderPassTagHash(pipeline));
    }

    BindPipelineDedup(vk::PipelineBindPoint::eGraphics, pipeline->Handle());
    scheduler.DrawIndirect(p.is_indexed != 0, p.count_address != 0, buffer->Handle(), base,
                           p.count_address != 0 ? count_buffer->Handle() : vk::Buffer{},
                           p.count_address != 0 ? count_offset : 0, p.max_count, p.stride);
    DebugState.IncDrawCall();

    ResetBindings(false);
    if (front_stream_buffer_ && front_stream_buffer_->ShouldFlushForWaiter()) {
        scheduler.Flush(Scheduler::FlushReason::Drain);
    }
}

void Rasterizer::ExecCacheDispatch(const CpDispatchPayload& p, const u8* trailing) {
    scheduler.ResumeAsync();
    const bool cp_prof = cp_prof_active_;
    const u64 cp_t0 = cp_prof ? Common::FencedRDTSC() : 0;
    if (cp_prof) [[unlikely]] {
        ++cp_prof_cur_.dispatches;
    }

    scheduler.PopPendingOperations();

    const u8* cur = trailing;
    CpStageResourceView view{};
    view.buf_slots = reinterpret_cast<const CpPreBufferSlot*>(cur);
    view.num_buf_slots = p.num_buf_slots;
    cur += p.num_buf_slots * sizeof(CpPreBufferSlot);
    view.img_slots = reinterpret_cast<const CpPreImageSlot*>(cur);
    view.num_img_slots = p.num_img_slots;
    cur += p.num_img_slots * sizeof(CpPreImageSlot);
    view.smp_slots = reinterpret_cast<const CpPreSamplerSlot*>(cur);
    view.num_smp_slots = p.num_smp_slots;
    cur += p.num_smp_slots * sizeof(CpPreSamplerSlot);
    view.cs_program = &p.cs_program;
    view.front_stream_buf = front_stream_buffer_.get();

    if (p.is_hle_copy && p.num_buf_slots >= 3) {
        const auto ctl_sharp = std::bit_cast<AmdGpu::Buffer>(view.buf_slots[0].vsharp_raw);
        const auto src_sharp = std::bit_cast<AmdGpu::Buffer>(view.buf_slots[1].vsharp_raw);
        const auto dst_sharp = std::bit_cast<AmdGpu::Buffer>(view.buf_slots[2].vsharp_raw);
        const u32 buf_stride = src_sharp.GetStride();
        const auto* ctl = reinterpret_cast<const CpHleCopyCtrl*>(cur);
        std::vector<vk::BufferCopy> copies;
        copies.reserve(p.hle_ctrl_count);
        for (u32 i = 0; i < p.hle_ctrl_count; ++i) {
            copies.emplace_back(ctl[i].src_idx * buf_stride, ctl[i].dst_idx * buf_stride,
                                (ctl[i].end + 1) * buf_stride);
        }
        static constexpr vk::DeviceSize MaxDistanceForMerge = 64_MB;
        u32 batch_start = 0;
        u32 batch_end = 0;
        while (batch_end < copies.size()) {
            auto src_offset_min = copies[batch_start].srcOffset;
            auto src_offset_max = src_offset_min + copies[batch_start].size;
            auto dst_offset_min = copies[batch_start].dstOffset;
            auto dst_offset_max = dst_offset_min + copies[batch_start].size;
            for (++batch_end; batch_end < copies.size(); ++batch_end) {
                const auto& c = copies[batch_end];
                const auto n_smin = std::min(src_offset_min, c.srcOffset);
                const auto n_smax = std::max(src_offset_max, c.srcOffset + c.size);
                const auto n_dmin = std::min(dst_offset_min, c.dstOffset);
                const auto n_dmax = std::max(dst_offset_max, c.dstOffset + c.size);
                if (n_smax - n_smin > MaxDistanceForMerge ||
                    n_dmax - n_dmin > MaxDistanceForMerge) {
                    break;
                }
                src_offset_min = n_smin;
                src_offset_max = n_smax;
                dst_offset_min = n_dmin;
                dst_offset_max = n_dmax;
            }
            const auto [src_buf, src_buf_off] = buffer_cache.ObtainBuffer(
                src_sharp.base_address + src_offset_min, src_offset_max - src_offset_min);
            const auto [dst_buf, dst_buf_off] = buffer_cache.ObtainBuffer(
                dst_sharp.base_address + dst_offset_min, dst_offset_max - dst_offset_min,
                VideoCore::ObtainBufferFlags::IgnoreStreamBuffer);
            const auto vk_copies = std::span{copies}.subspan(batch_start, batch_end - batch_start);
            u64 batch_bytes = 0;
            for (auto& c : vk_copies) {
                c.srcOffset = c.srcOffset - src_offset_min + src_buf_off;
                c.dstOffset = c.dstOffset - dst_offset_min + dst_buf_off;
                batch_bytes += c.size;
            }
            runtime.CopyBuffer(src_buf, dst_buf, vk_copies);
            VideoCore::g_perf_stats.RecordCopyBufferSite(2, batch_bytes);
            batch_start = batch_end;
        }
        buffer_cache.SetWriteSourceDebug(5, 0xfefebf9fULL);
        for (u32 i = 0; i < p.hle_ctrl_count; ++i) {
            buffer_cache.MarkRegionAsGpuModified(dst_sharp.base_address + ctl[i].dst_idx * buf_stride,
                                                 (ctl[i].end + 1) * buf_stride);
        }
        if (cp_prof) [[unlikely]] {
            cp_prof_cur_.comp_ticks += Common::FencedRDTSC() - cp_t0;
        }
        return;
    }

    active_stage_view_ = &view;
    struct ClearViewGuard {
        CpStageResourceView*& ptr;
        ~ClearViewGuard() {
            ptr = nullptr;
        }
    } view_guard{active_stage_view_};

    const ComputePipeline* pipeline = p.pipeline;
    struct C52fSeqGuard {
        std::atomic<u64>& done_seq;
        u64 seq;
        ~C52fSeqGuard() noexcept {
            if (seq != 0) {
                done_seq.store(seq, std::memory_order_release);
            }
        }
    } c52f_guard{cache_c52f_done_seq_, p.c52f_seq};

    bool recorded_c52f = false;
    if (p.c52f_seq != 0 && pipeline && EmulatorSettings.IsC52fCpuCopy()) {
        const auto& cs_stage = pipeline->GetStage(Shader::SwStage::Compute);
        LinearCopyMatch m{};
        if (MatchSmallLinearCopyC52f(cs_stage, p.cs_program, view.buf_slots, view.num_buf_slots,
                                     buffer_cache.GetStreamThreshold(), m)) {
            const bool src_gpu = buffer_cache.IsRegionGpuModified(m.src->address, m.copy_size);
            const bool src_img =
                static_cast<bool>(texture_cache.FindImageFromRange(m.src->address, m.copy_size));
            const bool dst_img =
                static_cast<bool>(texture_cache.FindImageFromRange(m.dst->address, m.copy_size));
            const u8* src_ptr = front_stream_buffer_->mapped_data.data() + m.src->front_offset;
            const bool hle_ok = !src_gpu && !src_img && !dst_img &&
                                buffer_cache.TryHleCpuWrite(m.dst->address, src_ptr, m.copy_size);
            if (perf_log_) [[unlikely]] {
                const bool dst_gpu = hle_ok
                                         ? false
                                         : buffer_cache.IsRegionGpuModified(m.dst->address,
                                                                            m.copy_size);
                VideoCore::g_hle_copy_tracker.Record(
                    static_cast<uint32_t>(m.copy_size), src_gpu, true, dst_gpu, dst_img,
                    m.src->address, m.src->size, m.dst->address, m.dst->size, p.cs_program.dim_x,
                    view.num_buf_slots);
                VideoCore::g_hle_copy_tracker.RecordCpuHle(hle_ok);
                recorded_c52f = true;
            }
            if (hle_ok) {
                if (cp_prof) [[unlikely]] {
                    cp_prof_cur_.comp_ticks += Common::FencedRDTSC() - cp_t0;
                }
                return;
            }
        }
    }
    if (perf_log_ && !recorded_c52f && pipeline) [[unlikely]] {
        const auto& cs_stage = pipeline->GetStage(Shader::SwStage::Compute);
        if (cs_stage.pgm_hash == 0xc52f5136ULL) {
            const CpPreBufferSlot* src_s = nullptr;
            const CpPreBufferSlot* dst_s = nullptr;
            for (u32 i = 0, n = std::min<u32>(view.num_buf_slots,
                                              static_cast<u32>(cs_stage.buffers.size()));
                 i < n; ++i) {
                const auto& desc = cs_stage.buffers[i];
                if (desc.IsSpecial()) {
                    continue;
                }
                const auto& slot = view.buf_slots[i];
                if (desc.is_written) {
                    if (!dst_s) {
                        dst_s = &slot;
                    }
                } else if (!src_s) {
                    src_s = &slot;
                }
            }
            if (src_s && dst_s) {
                const u32 sz = std::min(src_s->size, dst_s->size);
                const bool s_gpu =
                    src_s->address && src_s->size &&
                    buffer_cache.IsRegionGpuModified(src_s->address, src_s->size);
                const bool d_gpu =
                    dst_s->address && dst_s->size &&
                    buffer_cache.IsRegionGpuModified(dst_s->address, dst_s->size);
                const bool d_img =
                    dst_s->address && dst_s->size &&
                    static_cast<bool>(texture_cache.FindImageFromRange(dst_s->address, dst_s->size));
                VideoCore::g_hle_copy_tracker.Record(
                    sz, s_gpu, src_s->kind == CpPreBufferSlot::Kind::PreCopied, d_gpu, d_img,
                    src_s->address, src_s->size, dst_s->address, dst_s->size, p.cs_program.dim_x,
                    view.num_buf_slots);
                if (sz <= 4096) {
                    u8 rej = 0;
                    LinearCopyMatch dummy{};
                    if (!MatchSmallLinearCopyC52f(cs_stage, p.cs_program, view.buf_slots,
                                                  view.num_buf_slots,
                                                  buffer_cache.GetStreamThreshold(), dummy,
                                                  &rej)) {
                        u8 fmt_mask = 0;
                        u8 spc_mask = 0;
                        const u32 bn = std::min<u32>(
                            8, std::min<u32>(view.num_buf_slots,
                                             static_cast<u32>(cs_stage.buffers.size())));
                        for (u32 bi = 0; bi < bn; ++bi) {
                            if (cs_stage.buffers[bi].is_formatted) {
                                fmt_mask |= static_cast<u8>(1u << bi);
                            }
                            if (cs_stage.buffers[bi].IsSpecial()) {
                                spc_mask |= static_cast<u8>(1u << bi);
                            }
                        }
                        const auto src_v = std::bit_cast<AmdGpu::Buffer>(src_s->vsharp_raw);
                        const auto dst_v = std::bit_cast<AmdGpu::Buffer>(dst_s->vsharp_raw);
                        VideoCore::g_hle_copy_tracker.RecordSmallReject(
                            rej, view.num_buf_slots,
                            static_cast<uint8_t>(std::min<size_t>(255, cs_stage.images.size())),
                            static_cast<uint8_t>(std::min<size_t>(255, cs_stage.samplers.size())),
                            fmt_mask, spc_mask, p.cs_program.dim_x, p.cs_program.dim_y,
                            p.cs_program.dim_z, p.cs_program.num_thread_x.full, src_s->size,
                            dst_s->size, static_cast<uint16_t>(src_v.GetStride()),
                            static_cast<uint16_t>(dst_v.GetStride()),
                            static_cast<uint8_t>(src_v.GetDataFmt()),
                            static_cast<uint8_t>(src_v.GetNumberFmt()),
                            static_cast<uint8_t>(dst_v.GetDataFmt()),
                            static_cast<uint8_t>(dst_v.GetNumberFmt()));
                    }
                }
            }
        }
    }
    LinearCopyMatch dedup_match{};
    bool is_dedup_candidate = false;
    const bool verify_dedup_hash = EmulatorSettings.IsC52fDedupHashEnabled();
    if (EmulatorSettings.IsC52fDedupEnabled() && pipeline) {
        const auto& cs_stage = pipeline->GetStage(Shader::SwStage::Compute);
        if (cs_stage.pgm_hash == kLinearCopyShaderHash) {
            const u64 min_excl = std::max<u64>(buffer_cache.GetStreamThreshold(),
                                               VideoCore::BufferCache::kReadbackWatchMaxBytes);
            if (MatchLinearCopyC52f(cs_stage, p.cs_program, view.buf_slots, view.num_buf_slots,
                                    min_excl, std::numeric_limits<u64>::max(), false,
                                    dedup_match)) {
                is_dedup_candidate = true;
                if (perf_log_) [[unlikely]] {
                    ++perf_c52f_big_calls_;
                }
                u8 miss_code = 0;
                bool hash_checked = false;
                const bool skipped = buffer_cache.TrySkipC52fDedup(
                    dedup_match.src->address, dedup_match.dst->address, dedup_match.copy_size,
                    verify_dedup_hash, perf_log_ ? &miss_code : nullptr,
                    perf_log_ ? &hash_checked : nullptr);
                if (perf_log_) [[unlikely]] {
                    if (hash_checked) {
                        ++perf_c52f_big_hash_chk_;
                    }
                    if (!skipped && miss_code == 8) {
                        ++perf_c52f_big_hash_miss_;
                    }
                }
                if (skipped) {
                    if (perf_log_) [[unlikely]] {
                        ++perf_c52f_big_skip_;
                    }
                    if (cp_prof) [[unlikely]] {
                        cp_prof_cur_.comp_ticks += Common::FencedRDTSC() - cp_t0;
                    }
                    return;
                }
            }
        }
    }
    if (!BindResources(pipeline)) {
        if (cp_prof) [[unlikely]] {
            cp_prof_cur_.comp_ticks += Common::FencedRDTSC() - cp_t0;
        }
        return;
    }

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    scheduler.EndRendering();
    if (TryExecuteFsr3Compute(*pipeline, p.cs_program.dim_x, p.cs_program.dim_y,
                              p.cs_program.dim_z)) {
        last_bound_pipeline_ = {};
        DebugState.IncDispatch();
        ResetBindings(true);
        FlushAfterComputeDispatch(true);
        if (cp_prof) [[unlikely]] {
            cp_prof_cur_.comp_ticks += Common::FencedRDTSC() - cp_t0;
        }
        return;
    }
    pipeline->BindResources({bind_writes_, bind_write_n_}, push_data, bind_buffer_n_,
                            bind_image_n_);
    scheduler.BindPipeline(vk::PipelineBindPoint::eCompute, pipeline->Handle());
    const auto& cs = pipeline->GetStage(Shader::SwStage::Compute);
    const u32 prof_zone = scheduler.IsGpuProfActive()
                              ? scheduler.ProfOpenZone(Scheduler::GpuProfKind::Compute, cs.pgm_hash,
                                                       p.cs_program.dim_x * p.cs_program.dim_y)
                              : Scheduler::kInvalidProfZone;
    scheduler.Dispatch(p.cs_program.dim_x, p.cs_program.dim_y, p.cs_program.dim_z);
    scheduler.ProfCloseZone(prof_zone);
    DebugState.IncDispatch();

    ResetBindings(true);
    FlushAfterComputeDispatch(true);
    if (is_dedup_candidate) {
        buffer_cache.RecordC52fDedup(dedup_match.src->address, dedup_match.dst->address,
                                     dedup_match.copy_size, verify_dedup_hash);
    }
    if (cp_prof) [[unlikely]] {
        cp_prof_cur_.comp_ticks += Common::FencedRDTSC() - cp_t0;
    }
}

void Rasterizer::ExecCacheDispatchIndirect(const CpDispatchIndirectPayload& p, const u8* trailing) {
    scheduler.ResumeAsync();
    const bool cp_prof = cp_prof_active_;
    const u64 cp_t0 = cp_prof ? Common::FencedRDTSC() : 0;
    if (cp_prof) [[unlikely]] {
        ++cp_prof_cur_.dispatches;
    }

    scheduler.PopPendingOperations();

    const u8* cur = trailing;
    CpStageResourceView view{};
    view.buf_slots = reinterpret_cast<const CpPreBufferSlot*>(cur);
    view.num_buf_slots = p.num_buf_slots;
    cur += p.num_buf_slots * sizeof(CpPreBufferSlot);
    view.img_slots = reinterpret_cast<const CpPreImageSlot*>(cur);
    view.num_img_slots = p.num_img_slots;
    cur += p.num_img_slots * sizeof(CpPreImageSlot);
    view.smp_slots = reinterpret_cast<const CpPreSamplerSlot*>(cur);
    view.num_smp_slots = p.num_smp_slots;
    view.cs_program = &p.cs_program;
    view.front_stream_buf = front_stream_buffer_.get();

    active_stage_view_ = &view;
    struct ClearViewGuard {
        CpStageResourceView*& ptr;
        ~ClearViewGuard() {
            ptr = nullptr;
        }
    } view_guard{active_stage_view_};

    const ComputePipeline* pipeline = p.pipeline;
    if (!BindResources(pipeline)) {
        if (cp_prof) [[unlikely]] {
            cp_prof_cur_.comp_ticks += Common::FencedRDTSC() - cp_t0;
        }
        return;
    }

    const auto [buffer, base] = buffer_cache.ObtainBuffer(p.address + p.offset, p.size);
    needs_barrier |= runtime.IsBufferAccessed(
        buffer, base, p.size, false,
        vk::PipelineStageFlagBits2::eDrawIndirect | vk::PipelineStageFlagBits2::eComputeShader,
        vk::AccessFlagBits2::eIndirectCommandRead | vk::AccessFlagBits2::eShaderRead);
    bound_buffers.emplace_back(buffer, base, p.size, vk::AccessFlagBits2::eIndirectCommandRead);

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    scheduler.EndRendering();
    pipeline->BindResources({bind_writes_, bind_write_n_}, push_data, bind_buffer_n_,
                            bind_image_n_);
    scheduler.BindPipeline(vk::PipelineBindPoint::eCompute, pipeline->Handle());
    const auto& cs = pipeline->GetStage(Shader::SwStage::Compute);
    const u32 prof_zone = scheduler.IsGpuProfActive()
                              ? scheduler.ProfOpenZone(Scheduler::GpuProfKind::Compute, cs.pgm_hash,
                                                       0)
                              : Scheduler::kInvalidProfZone;
    scheduler.DispatchIndirect(buffer->Handle(), base);
    scheduler.ProfCloseZone(prof_zone);
    DebugState.IncDispatch();

    ResetBindings(true);
    FlushAfterComputeDispatch(false);
    if (cp_prof) [[unlikely]] {
        cp_prof_cur_.comp_ticks += Common::FencedRDTSC() - cp_t0;
    }
}

void Rasterizer::ExecuteCpStagePacket(const CpStageHeader& hdr, const u8* payload) {
    switch (hdr.op) {
    case CpStageOp::SealFrontChunk: {
        CpSealFrontChunkPayload p{};
        std::memcpy(&p, payload, sizeof(p));
        if (front_stream_buffer_) {
            front_stream_buffer_->MarkChunkSealed(p.chunk_seq);
            if (front_stream_buffer_->ShouldFlushForWaiter()) {
                scheduler.Flush(Scheduler::FlushReason::Drain);
            }
        }
        break;
    }
    case CpStageOp::SyncRtRegs: {
        CpRtRegsPayload p{};
        std::memcpy(&p, payload, sizeof(p));
        cache_gfx_stamp_ = p.gfx_stamp;
        cache_rt_stamp_ = p.rt_stamp;
        u32* raw_regs = reinterpret_cast<u32*>(&cache_regs_);
        u32 w = 0;
        for (const auto& blk : AmdGpu::kRtRegBlocks) {
            std::memcpy(raw_regs + blk.word, p.rt_words.data() + w, blk.count * sizeof(u32));
            w += blk.count;
        }
        cache_regs_.color_control = std::bit_cast<AmdGpu::ColorControl>(p.color_control);
        cache_regs_.depth_control = std::bit_cast<AmdGpu::DepthControl>(p.depth_control);
        cache_regs_.depth_render_override =
            std::bit_cast<AmdGpu::DepthRenderOverride>(p.depth_render_override);
        cache_regs_.color_shader_mask = std::bit_cast<AmdGpu::ColorBufferMask>(p.color_shader_mask);
        cache_cb_extent_ = p.last_cb_extent;
        cache_db_extent_ = p.last_db_extent;
        break;
    }
    case CpStageOp::SyncDynRegs: {
        CpDynRegsPayload p{};
        std::memcpy(&p, payload, sizeof(p));
        cache_gfx_stamp_ = p.gfx_stamp;
        cache_dyn_stamp_ = p.dyn_stamp;
        u32* raw_regs = reinterpret_cast<u32*>(&cache_regs_);
        u32 w = 0;
        for (const auto& blk : AmdGpu::kDynRegBlocks) {
            std::memcpy(raw_regs + blk.word, p.dyn_words.data() + w, blk.count * sizeof(u32));
            w += blk.count;
        }
        cache_regs_.ta_bc_base = std::bit_cast<AmdGpu::BorderColorBuffer>(p.ta_bc_base_raw);
        cache_regs_.vgt_instance_step_rate_0 = p.vgt_instance_step_rate_0;
        cache_regs_.vgt_instance_step_rate_1 = p.vgt_instance_step_rate_1;
        break;
    }
    case CpStageOp::Draw: {
        CpDrawPayload p{};
        std::memcpy(&p, payload, sizeof(p));
        ExecCacheDraw(p, payload + sizeof(p));
        break;
    }
    case CpStageOp::DrawIndirect: {
        CpDrawIndirectPayload p{};
        std::memcpy(&p, payload, sizeof(p));
        ExecCacheDrawIndirect(p, payload + sizeof(p));
        break;
    }
    case CpStageOp::Dispatch: {
        CpDispatchPayload p{};
        std::memcpy(&p, payload, sizeof(p));
        ExecCacheDispatch(p, payload + sizeof(p));
        break;
    }
    case CpStageOp::DispatchIndirect: {
        CpDispatchIndirectPayload p{};
        std::memcpy(&p, payload, sizeof(p));
        ExecCacheDispatchIndirect(p, payload + sizeof(p));
        break;
    }
    case CpStageOp::FilterAction: {
        const auto kind = static_cast<FrontFilterKind>(payload[0]);
        const bool depth_copy = payload[1] != 0;
        const bool stencil_copy = payload[2] != 0;
        switch (kind) {
        case FrontFilterKind::EliminateFastClear:
            EliminateFastClear();
            break;
        case FrontFilterKind::FmaskDecompress:
            ScopedMarkerInsert("FmaskDecompress");
            EliminateFastClear();
            break;
        case FrontFilterKind::Resolve:
            Resolve();
            break;
        case FrontFilterKind::DepthStencilCopy:
            DepthStencilCopy(depth_copy, stencil_copy);
            break;
        default:
            break;
        }
        break;
    }
    case CpStageOp::DmaFillBuffer: {
        CpDmaFillPayload p{};
        std::memcpy(&p, payload, sizeof(p));
        FillBuffer(p.address, p.num_bytes, p.value, p.is_gds != 0);
        break;
    }
    case CpStageOp::DmaCopyBuffer: {
        CpDmaCopyPayload p{};
        std::memcpy(&p, payload, sizeof(p));
        CopyBuffer(p.dst, p.src, p.num_bytes, p.dst_gds != 0, p.src_gds != 0);
        break;
    }
    case CpStageOp::OnFence: {
        buffer_cache.BumpMegaSyncEpoch();
        texture_cache.ProcessDownloadImages();
        break;
    }
    case CpStageOp::OcclusionEvent: {
        CpOcclusionEventPayload p{};
        std::memcpy(&p, payload, sizeof(p));
        scheduler.OcclusionEvent(p.address, p.pairs);
        break;
    }
    case CpStageOp::DeferFenceAfterOcclusion: {
        CpDeferFencePayload p{};
        std::memcpy(&p, payload, sizeof(p));
        if (p.flush_occl) {
            Flush(Scheduler::FlushReason::Readback);
        }
        scheduler.DeferFenceAfterOcclusion(p.seq, p.write_addr, p.write_data, p.write_bytes,
                                           p.signal_irq != 0);
        break;
    }
    case CpStageOp::Flush: {
        CpFlushPayload p{};
        std::memcpy(&p, payload, sizeof(p));
        const auto reason = static_cast<Scheduler::FlushReason>(p.reason);
        Flush(reason);
        if (reason == Scheduler::FlushReason::EndFrame) {
            MaybeClearVetoHints();
        }
        if (p.end_frame_prof && reason == Scheduler::FlushReason::EndFrame &&
            !scheduler.IsGpuProfActive() && !scheduler.IsGpuProfPending()) {
            scheduler.ProfStartFrame();
            texture_cache.BeginUpimgProfile();
            cp_prof_cur_ = {};
            ResetCpCacheProbes();
            cp_prof_sleep_base_ = cp_stage_stream_ ? cp_stage_stream_->TotalSleepTicks() : 0;
            cp_prof_start_tsc_ = Common::FencedRDTSC();
            cp_prof_active_ = true;
            buffer_cache.SetObtainProfile(&cp_prof_cur_);
        }
        break;
    }
    case CpStageOp::TickFrame: {
        Skipcache::Framework::Instance().OnSubmit(DebugState.GetFrameNum(),
                                                  DebugState.IsGuestThreadsPaused());
        buffer_cache.BumpMegaSyncEpoch();
        buffer_cache.TickFrame();
        texture_cache.ProcessDownloadImages();
        texture_cache.RunGarbageCollector();
        runtime.TickFrame();
        break;
    }
    case CpStageOp::BumpMegaSyncEpoch: {
        buffer_cache.BumpMegaSyncEpoch();
        break;
    }
    case CpStageOp::ScopeMarker: {
        CpScopeMarkerPayload p{};
        std::memcpy(&p, payload, sizeof(p));
        const std::string_view sv(reinterpret_cast<const char*>(payload + sizeof(p)), p.len);
        const bool fg = p.from_guest != 0;
        if (p.kind == 0) {
            ScopeMarkerBegin(sv, fg);
        } else if (p.kind == 1) {
            ScopeMarkerEnd(fg);
        } else if (p.kind == 2) {
            ScopedMarkerInsert(sv, fg);
        } else {
            ScopedMarkerInsertColor(sv, p.color, fg);
        }
        break;
    }
    case CpStageOp::RunSync: {
        CpRunSyncPayload p{};
        std::memcpy(&p, payload, sizeof(p));
        p.fn(p.arg);
        p.waiter->NotifyDone();
        break;
    }
    case CpStageOp::Wrap:
        break;
    }
}

static void StageScopeMarkerPacket(CpStageStream& stream, u8 kind, bool from_guest, u32 color,
                                   const std::string_view& str) {
    const u32 len = static_cast<u32>(str.size());
    const u32 payload_bytes =
        sizeof(CpScopeMarkerPayload) + ((kind == 1 && len == 0) ? 0u : (len + 1u));
    u8* dst = stream.BeginPacket(CpStageOp::ScopeMarker, payload_bytes);
    const CpScopeMarkerPayload payload{kind, static_cast<u8>(from_guest), 0, color, len};
    std::memcpy(dst, &payload, sizeof(payload));
    if (len > 0) {
        std::memcpy(dst + sizeof(payload), str.data(), len);
    }
    if (payload_bytes > sizeof(payload)) {
        dst[sizeof(payload) + len] = '\0';
    }
    stream.CommitPacket(false);
}

void Rasterizer::ScopeMarkerBegin(const std::string_view& str, bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    if (cp_stage_stream_ && !Core::MemoryManager::OnCacheThreadFast()) {
        StageScopeMarkerPacket(*cp_stage_stream_, 0, from_guest, 0, str);
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.empty() ? "" : str.data(),
    });
}

void Rasterizer::ScopeMarkerEnd(bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    if (cp_stage_stream_ && !Core::MemoryManager::OnCacheThreadFast()) {
        StageScopeMarkerPacket(*cp_stage_stream_, 1, from_guest, 0, {});
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.endDebugUtilsLabelEXT();
}

void Rasterizer::ScopedMarkerInsert(const std::string_view& str, bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    if (cp_stage_stream_ && !Core::MemoryManager::OnCacheThreadFast()) {
        StageScopeMarkerPacket(*cp_stage_stream_, 2, from_guest, 0, str);
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.empty() ? "" : str.data(),
    });
}

void Rasterizer::ScopedMarkerInsertColor(const std::string_view& str, const u32 color,
                                         bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    if (cp_stage_stream_ && !Core::MemoryManager::OnCacheThreadFast()) {
        StageScopeMarkerPacket(*cp_stage_stream_, 3, from_guest, color, str);
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.empty() ? "" : str.data(),
        .color = std::array<f32, 4>(
            {(f32)((color >> 16) & 0xff) / 255.0f, (f32)((color >> 8) & 0xff) / 255.0f,
             (f32)(color & 0xff) / 255.0f, (f32)((color >> 24) & 0xff) / 255.0f})});
}

std::thread::id Rasterizer::GetGpuCommandProcessorThread() {
    return liverpool->GetGpuCommandProcessorThread();
}

#ifdef __linux__
u32 Rasterizer::GetGpuCommandProcessorThreadId() {
    return liverpool->GetGpuCommandProcessorThreadId();
}
#endif

} // namespace Vulkan
