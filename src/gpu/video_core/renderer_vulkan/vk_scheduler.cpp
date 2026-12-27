// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include "common/assert.h"
#include "common/debug.h"
#include "common/rdtsc.h"
#include "common/thread.h"
#include "core/emulator_settings.h"
#include "imgui/renderer/texture_manager.h"
#include "video_core/buffer_cache/stream_copy_lane.h"
#include "video_core/renderer_vulkan/vk_cmd_stream.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/skipcache/skipcache.h"

namespace Vulkan {

std::mutex Scheduler::submit_mutex;

Scheduler::Scheduler(const Instance& instance, bool async_backend)
    : instance{instance}, work_semaphore{instance}, command_pool{instance, &work_semaphore} {
#if TRACY_GPU_ENABLED
    profiler_scope = reinterpret_cast<tracy::VkCtxScope*>(std::malloc(sizeof(tracy::VkCtxScope)));
#endif
    pop_poll_throttle_ = std::max<u32>(EmulatorSettings.GetPendingPopThrottle(), 1u);
    if (EmulatorSettings.IsOcclusionQueriesEnabled() && !EmulatorSettings.IsOccludeAll()) {
        occlusion_ = std::make_unique<OcclusionQueries>(instance);
    }
    BeginSession();
    dynamic_state.Invalidate();
    if (async_backend) {
        cmd_stream_ = std::make_unique<VkCmdStream>(instance, *this,
                                                    EmulatorSettings.GetVkBackendSpinUs());
    }
    priority_pending_ops_thread =
        std::jthread(std::bind_front(&Scheduler::PriorityPendingOpsThread, this));
}

Scheduler::~Scheduler() {
    SyncBackendIfAny();
    priority_pending_ops_thread = {};
    occlusion_.reset();
    cmd_stream_.reset();
#if TRACY_GPU_ENABLED
    std::free(profiler_scope);
#endif
}

vk::CommandBuffer Scheduler::CommandBuffer() {
    if (cmd_stream_ && !direct_mode_) {
        SyncBackend();
        direct_mode_ = true;
    }
    return sessions.back().primary;
}

void Scheduler::SyncBackend() {
    if (cmd_stream_) {
        cmd_stream_->SyncAndPark();
    }
}

void Scheduler::BeginRendering(const RenderState& new_state) {
    ++rs_calls_;
#ifndef NDEBUG
    DEBUG_ASSERT((render_state == new_state) ==
                 (std::memcmp(&render_state, &new_state, sizeof(RenderState)) == 0));
#endif
    rs_interrupted_ += !is_rendering;
    if (is_rendering && render_state == new_state) {
        return;
    }
    ++rs_restarts_;
    ++open_sub_rp_;
    EndRendering();
    is_rendering = true;
    render_state = new_state;

    if (UseAsyncStream()) {
        cmd_stream_->PushBeginRendering(new_state);
    } else {
        BackendBeginRendering(new_state);
    }
}

void Scheduler::EndRendering() {
    if (!is_rendering) {
        return;
    }
    is_rendering = false;
    if (UseAsyncStream()) {
        cmd_stream_->PushEndRendering();
    } else {
        BackendEndRendering();
    }
}

void Scheduler::BackendBeginRendering(const RenderState& new_state) {
    BackendEndRendering();
    backend_is_rendering_ = true;

    if (backend_prof_active_) [[unlikely]] {
        const u32 extra =
            (static_cast<u32>(new_state.width) << 16) | static_cast<u32>(new_state.height);
        if (prof_next_q_ + 2 <= kGpuProfQueries - 1) {
            const u32 q_start = prof_next_q_++;
            const u32 idx = static_cast<u32>(prof_zones_.size());
            prof_zones_.push_back(GpuProfZone{
                .tag = kInvalidProfZone,
                .kind = GpuProfKind::RenderPass,
                .q_start = q_start,
                .q_end = kInvalidProfZone,
                .draws = 0,
                .extra = extra,
                .hash = 0,
            });
            sessions.back().primary.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe,
                                                   *prof_pool_, q_start);
            prof_active_rp_ = idx;
        } else {
            ++prof_drops_;
            prof_active_rp_ = kInvalidProfZone;
        }
    }

    std::array<vk::RenderingAttachmentInfo, 8> color_attachments;
    for (u32 i = 0; i < new_state.num_color_attachments; ++i) {
        const auto& cb = new_state.color_attachments[i];
        color_attachments[i] = vk::RenderingAttachmentInfo{
            .imageView = cb.image_view,
            .imageLayout = cb.image_layout,
            .loadOp = cb.is_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
            .storeOp = vk::AttachmentStoreOp::eStore,
            .clearValue = vk::ClearValue{.color = vk::ClearColorValue{.uint32 = cb.clear_value}},
        };
    }

    const auto& db = new_state.depth_stencil_attachment;
    const vk::RenderingAttachmentInfo depth_attachment = {
        .imageView = db.image_view,
        .imageLayout = db.image_layout,
        .loadOp = db.depth_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
        .storeOp = vk::AttachmentStoreOp::eStore,
        .clearValue =
            vk::ClearValue{.depthStencil = vk::ClearDepthStencilValue{.depth = std::bit_cast<float>(
                                                                          db.clear_value[0])}},
    };
    const vk::RenderingAttachmentInfo stencil_attachment = {
        .imageView = db.image_view,
        .imageLayout = db.image_layout,
        .loadOp = db.stencil_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
        .storeOp = vk::AttachmentStoreOp::eStore,
        .clearValue = vk::ClearValue{.depthStencil =
                                         vk::ClearDepthStencilValue{.stencil = db.clear_value[1]}},
    };

    const vk::RenderingInfo rendering_info = {
        .renderArea =
            {
                .offset = {0, 0},
                .extent = {new_state.width, new_state.height},
            },
        .layerCount = new_state.num_layers,
        .colorAttachmentCount = new_state.num_color_attachments,
        .pColorAttachments = color_attachments.data(),
        .pDepthAttachment = db.has_depth ? &depth_attachment : nullptr,
        .pStencilAttachment = db.has_stencil ? &stencil_attachment : nullptr,
    };

    sessions.back().primary.beginRendering(rendering_info);
    if (occlusion_ && occlusion_->IsStarted()) {
        occlusion_->OnBeginRenderPass(sessions.back().primary);
    }
}

void Scheduler::BackendEndRendering() {
    if (!backend_is_rendering_) {
        return;
    }
    backend_is_rendering_ = false;
    if (occlusion_ && occlusion_->IsStarted()) {
        occlusion_->OnEndRenderPass(sessions.back().primary);
    }
    sessions.back().primary.endRendering();
    if (occlusion_ && occlusion_->IsStarted()) {
        occlusion_->OnOutsideRenderPass(sessions.back().primary);
    }
    if (prof_active_rp_ != kInvalidProfZone && prof_active_rp_ < prof_zones_.size()) [[unlikely]] {
        auto& z = prof_zones_[prof_active_rp_];
        if (z.q_end == kInvalidProfZone && prof_pool_ && !sessions.empty()) {
            if (prof_next_q_ + 1 <= kGpuProfQueries - 1) {
                const u32 q_end = prof_next_q_++;
                z.q_end = q_end;
                sessions.back().primary.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe,
                                                       *prof_pool_, q_end);
            } else {
                ++prof_drops_;
            }
        }
        prof_active_rp_ = kInvalidProfZone;
    }
}

void Scheduler::EnableTimestamps() {
    SyncBackendIfAny();
    if (ts_enabled_ || instance.GetTimestampValidBits() == 0 ||
        instance.GetTimestampPeriod() <= 0.0f) {
        return;
    }
    const vk::QueryPoolCreateInfo ci{
        .queryType = vk::QueryType::eTimestamp,
        .queryCount = kTsSlots * 2,
    };
    auto [res, pool] = instance.GetDevice().createQueryPoolUnique(ci);
    if (res != vk::Result::eSuccess) {
        LOG_WARNING(Render_Vulkan, "Failed to create timestamp query pool: {}",
                    vk::to_string(res));
        return;
    }
    ts_pool_ = std::move(pool);
    ts_enabled_ = true;
    const vk::QueryPoolCreateInfo prof_ci{
        .queryType = vk::QueryType::eTimestamp,
        .queryCount = kGpuProfQueries,
    };
    if (auto [pres, ppool] = instance.GetDevice().createQueryPoolUnique(prof_ci);
        pres == vk::Result::eSuccess) {
        prof_pool_ = std::move(ppool);
        prof_zones_.reserve(1024);
    }
    if (!is_rendering && !sessions.empty()) {
        BeginSessionTimestamp();
    }
}

void Scheduler::DrainTimestamps() {
    if (!ts_enabled_ || !ts_pool_) {
        return;
    }
    const u32 valid_bits = instance.GetTimestampValidBits();
    const u64 mask = valid_bits >= 64 ? ~0ULL : ((1ULL << valid_bits) - 1ULL);
    const double period = static_cast<double>(instance.GetTimestampPeriod());
    const vk::Device device = instance.GetDevice();
    while (ts_head_ != ts_tail_) {
        const u64 tick = ts_slots_[ts_head_].tick;
        if (tick == 0 || !work_semaphore.IsFree(tick)) {
            break;
        }
        std::array<u64, 2> stamps{};
        const vk::Result res = device.getQueryPoolResults(
            *ts_pool_, ts_head_ * 2, 2, sizeof(stamps), stamps.data(), sizeof(u64),
            vk::QueryResultFlagBits::e64);
        if (res == vk::Result::eNotReady) {
            break;
        }
        if (res == vk::Result::eSuccess) {
            const u64 delta = (stamps[1] - stamps[0]) & mask;
            gpu_exec_ns_.fetch_add(static_cast<u64>(static_cast<double>(delta) * period),
                                   std::memory_order_relaxed);
            gpu_ts_ok_.fetch_add(1, std::memory_order_relaxed);
        } else {
            gpu_ts_drop_.fetch_add(1, std::memory_order_relaxed);
        }
        ts_slots_[ts_head_].tick = 0;
        ts_head_ = (ts_head_ + 1) % kTsSlots;
    }
}

void Scheduler::BeginSessionTimestamp() {
    if (!ts_enabled_ || !ts_pool_ || active_ts_slot_ >= 0) {
        return;
    }
    DrainTimestamps();
    if ((ts_tail_ + 1) % kTsSlots == ts_head_) {
        work_semaphore.Refresh();
        DrainTimestamps();
        if ((ts_tail_ + 1) % kTsSlots == ts_head_) {
            gpu_ts_drop_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    const u32 slot = ts_tail_;
    ts_slots_[slot].tick = 0;
    ts_tail_ = (ts_tail_ + 1) % kTsSlots;
    active_ts_slot_ = static_cast<s32>(slot);
    const vk::CommandBuffer cmdbuf = sessions.back().primary;
    cmdbuf.resetQueryPool(*ts_pool_, slot * 2, 2);
    cmdbuf.writeTimestamp(vk::PipelineStageFlagBits::eTopOfPipe, *ts_pool_, slot * 2);
}

Scheduler::PerfSnapshot Scheduler::DrainPerfStats() {
    work_semaphore.Refresh();
    if (!cmd_stream_ || direct_mode_) {
        DrainTimestamps();
    }
    PerfSnapshot out;
    out.submits = submit_count_.exchange(0, std::memory_order_relaxed);
    for (size_t i = 0; i < flush_reason_counts_.size(); ++i) {
        out.flush_reasons[i] = flush_reason_counts_[i].exchange(0, std::memory_order_relaxed);
    }
    out.submit_cpu_ticks = submit_cpu_ticks_.exchange(0, std::memory_order_relaxed);
    out.gpu_exec_ns = gpu_exec_ns_.exchange(0, std::memory_order_relaxed);
    out.gpu_ts_ok = gpu_ts_ok_.exchange(0, std::memory_order_relaxed);
    out.gpu_ts_drop = gpu_ts_drop_.exchange(0, std::memory_order_relaxed);
    return out;
}

Scheduler::OpenSubmitInfo Scheduler::PeekOpenSubmitInfo() const noexcept {
    const u64 now = Common::FencedRDTSC();
    const u64 age = (open_sub_start_tsc_ != 0 && now >= open_sub_start_tsc_)
                        ? (now - open_sub_start_tsc_)
                        : 0;
    return OpenSubmitInfo{
        .draws = open_sub_draws_,
        .disp = open_sub_disp_,
        .rp = open_sub_rp_,
        .age_ticks = age,
        .prev_reason = last_flush_reason_,
    };
}

void Scheduler::ProfStartFrame() {
    if (!prof_pool_ || gpu_prof_active_ || gpu_prof_pending_ ||
        (!UseAsyncStream() && sessions.empty())) {
        return;
    }
    gpu_prof_active_ = true;
    prof_tag_seq_ = 1;
    if (UseAsyncStream()) {
        cmd_stream_->PushProfStartFrame();
    } else {
        BackendProfStartFrame();
    }
}

void Scheduler::ProfEndFrame(u64 end_tick) {
    if (!gpu_prof_active_) {
        return;
    }
    EndRendering();
    gpu_prof_active_ = false;
    gpu_prof_pending_ = true;
    prof_end_tick_ = end_tick;
    if (UseAsyncStream()) {
        cmd_stream_->PushProfEndFrame(end_tick);
    } else {
        BackendProfEndFrame(end_tick);
    }
}

u32 Scheduler::ProfOpenZone(GpuProfKind kind, u64 hash, u32 extra) {
    if (!gpu_prof_active_ || !prof_pool_ || (!UseAsyncStream() && sessions.empty())) {
        return kInvalidProfZone;
    }
    const u32 tag = prof_tag_seq_++;
    if (prof_tag_seq_ == kInvalidProfZone) {
        prof_tag_seq_ = 1;
    }
    if (UseAsyncStream()) {
        cmd_stream_->PushProfZoneOpen(tag, static_cast<u8>(kind), hash, extra);
    } else {
        BackendProfOpenZone(tag, kind, hash, extra);
    }
    return tag;
}

void Scheduler::ProfCloseZone(u32 zone_idx) {
    if (zone_idx == kInvalidProfZone) {
        return;
    }
    if (UseAsyncStream()) {
        cmd_stream_->PushProfZoneClose(zone_idx);
    } else {
        BackendProfCloseZone(zone_idx);
    }
}

void Scheduler::ProfTagCurrentRenderPass(u64 ps_hash) {
    if (!gpu_prof_active_) {
        return;
    }
    if (UseAsyncStream()) {
        cmd_stream_->PushProfTagRp(ps_hash);
    } else {
        BackendProfTagRp(ps_hash);
    }
}

void Scheduler::BackendProfStartFrame() {
    if (!prof_pool_ || sessions.empty()) {
        return;
    }
    const vk::CommandBuffer cmdbuf = sessions.back().primary;
    cmdbuf.resetQueryPool(*prof_pool_, 0, kGpuProfQueries);
    prof_zones_.clear();
    prof_next_q_ = 1;
    prof_drops_ = 0;
    prof_active_rp_ = kInvalidProfZone;
    prof_frame_q_start_ = 0;
    prof_frame_q_end_ = kGpuProfQueries - 1;
    backend_prof_active_ = true;
    cmdbuf.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, *prof_pool_,
                          prof_frame_q_start_);
}

void Scheduler::BackendProfEndFrame(u64 end_tick) {
    if (!backend_prof_active_) {
        return;
    }
    BackendEndRendering();
    if (prof_pool_ && !sessions.empty()) {
        sessions.back().primary.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe,
                                               *prof_pool_, prof_frame_q_end_);
    }
    backend_prof_active_ = false;
}

void Scheduler::BackendProfOpenZone(u32 tag, GpuProfKind kind, u64 hash, u32 extra) {
    if (!backend_prof_active_ || !prof_pool_ || sessions.empty()) {
        return;
    }
    if (prof_next_q_ + 2 > kGpuProfQueries - 1) {
        ++prof_drops_;
        return;
    }
    const u32 q_start = prof_next_q_++;
    prof_zones_.push_back(GpuProfZone{
        .tag = tag,
        .kind = kind,
        .q_start = q_start,
        .q_end = kInvalidProfZone,
        .draws = 0,
        .extra = extra,
        .hash = hash,
    });
    sessions.back().primary.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, *prof_pool_,
                                           q_start);
}

void Scheduler::BackendProfCloseZone(u32 tag) {
    if (!backend_prof_active_ || !prof_pool_ || sessions.empty() || tag == kInvalidProfZone) {
        return;
    }
    for (size_t i = prof_zones_.size(); i-- > 0;) {
        auto& z = prof_zones_[i];
        if (z.tag == tag && z.q_end == kInvalidProfZone) {
            if (prof_next_q_ + 1 > kGpuProfQueries - 1) {
                ++prof_drops_;
                return;
            }
            const u32 q_end = prof_next_q_++;
            z.q_end = q_end;
            sessions.back().primary.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe,
                                                   *prof_pool_, q_end);
            return;
        }
    }
}

void Scheduler::BackendProfTagRp(u64 ps_hash) {
    if (!backend_prof_active_ || prof_active_rp_ == kInvalidProfZone ||
        prof_active_rp_ >= prof_zones_.size()) {
        return;
    }
    auto& z = prof_zones_[prof_active_rp_];
    if (z.draws == 0) {
        z.hash = ps_hash;
    }
    ++z.draws;
}

bool Scheduler::TryCollectGpuProfile(GpuProfSummary& out) {
    if (!gpu_prof_pending_ || !prof_pool_ || prof_end_tick_ == 0) {
        return false;
    }
    if (cmd_stream_ && cmd_stream_->SubmittedTick() < prof_end_tick_) {
        return false;
    }
    if (!IsFree(prof_end_tick_)) {
        return false;
    }

    const u32 n_zone_q = prof_next_q_;
    std::array<u64, kGpuProfQueries> stamps{};
    const vk::Device device = instance.GetDevice();
    if (n_zone_q > 0) {
        const vk::Result r1 = device.getQueryPoolResults(
            *prof_pool_, 0, n_zone_q, n_zone_q * sizeof(u64), stamps.data(), sizeof(u64),
            vk::QueryResultFlagBits::e64);
        if (r1 == vk::Result::eNotReady) {
            return false;
        }
        if (r1 != vk::Result::eSuccess) {
            gpu_prof_pending_ = false;
            return false;
        }
    }
    u64 end_stamp = 0;
    const vk::Result r2 = device.getQueryPoolResults(
        *prof_pool_, prof_frame_q_end_, 1, sizeof(u64), &end_stamp, sizeof(u64),
        vk::QueryResultFlagBits::e64);
    if (r2 == vk::Result::eNotReady) {
        return false;
    }
    if (r2 != vk::Result::eSuccess) {
        gpu_prof_pending_ = false;
        return false;
    }
    stamps[prof_frame_q_end_] = end_stamp;

    const u32 valid_bits = instance.GetTimestampValidBits();
    const u64 mask = valid_bits >= 64 ? ~0ULL : ((1ULL << valid_bits) - 1ULL);
    const double ns_to_ms = static_cast<double>(instance.GetTimestampPeriod()) / 1'000'000.0;
    const auto delta_ms = [&](u32 a, u32 b) -> double {
        return static_cast<double>((stamps[b] - stamps[a]) & mask) * ns_to_ms;
    };

    out = {};
    out.valid = true;
    out.frame_ms = delta_ms(prof_frame_q_start_, prof_frame_q_end_);
    out.drops = prof_drops_;

    std::vector<GpuProfSummary::TopEntry> rp_agg;
    std::vector<GpuProfSummary::TopEntry> cs_agg;
    std::vector<GpuProfSummary::TopEntry> xfer_agg;
    const auto add_agg = [](std::vector<GpuProfSummary::TopEntry>& vec, u64 hash, u32 w, u32 h,
                            u32 draws, double ms) {
        for (auto& e : vec) {
            if (e.hash == hash && e.w == w && e.h == h) {
                ++e.count;
                e.draws += draws;
                e.ms += ms;
                return;
            }
        }
        vec.push_back(GpuProfSummary::TopEntry{
            .hash = hash,
            .count = 1,
            .draws = draws,
            .w = w,
            .h = h,
            .ms = ms,
        });
    };

    for (const auto& z : prof_zones_) {
        if (z.q_start == kInvalidProfZone || z.q_end == kInvalidProfZone) {
            continue;
        }
        const double ms = delta_ms(z.q_start, z.q_end);
        switch (z.kind) {
        case GpuProfKind::RenderPass: {
            out.gfx_ms += ms;
            ++out.rp_cnt;
            const u32 w = z.extra >> 16;
            const u32 h = z.extra & 0xFFFFu;
            add_agg(rp_agg, z.hash, w, h, z.draws, ms);
            break;
        }
        case GpuProfKind::Compute:
            if (z.hash == 0xDE711EULL || z.hash == 0x711EULL) {
                out.detile_ms += ms;
                ++out.detile_cnt;
            } else {
                out.comp_ms += ms;
                ++out.cs_cnt;
                add_agg(cs_agg, z.hash, 0, 0, z.draws, ms);
            }
            break;
        case GpuProfKind::Barrier:
            out.bar_ms += ms;
            ++out.bar_cnt;
            break;
        case GpuProfKind::Transfer: {
            out.xfer_ms += ms;
            ++out.xfer_cnt;
            if (z.extra < out.xfer_sub_ms.size()) {
                out.xfer_sub_ms[z.extra] += ms;
                ++out.xfer_sub_cnt[z.extra];
                out.xfer_sub_bytes[z.extra] += z.hash;
            }
            add_agg(xfer_agg, z.hash, z.extra, 0, 0, ms);
            break;
        }
        }
    }

    auto copy_top = [](std::vector<GpuProfSummary::TopEntry>& agg,
                       std::array<GpuProfSummary::TopEntry, 4>& dst) {
        std::sort(agg.begin(), agg.end(), [](const auto& a, const auto& b) { return a.ms > b.ms; });
        for (size_t i = 0; i < dst.size() && i < agg.size(); ++i) {
            dst[i] = agg[i];
        }
    };
    copy_top(rp_agg, out.top_rp);
    copy_top(cs_agg, out.top_cs);
    copy_top(xfer_agg, out.top_xfer);

    gpu_prof_pending_ = false;
    return true;
}

void Scheduler::Flush(SubmitInfo& info, FlushReason reason) {
    open_sub_draws_ = 0;
    open_sub_disp_ = 0;
    open_sub_rp_ = 0;
    last_flush_reason_ = reason;
    open_sub_start_tsc_ = Common::FencedRDTSC();
    if (UseAsyncStream()) {
        if (submit_hook_) {
            submit_hook_(submit_hook_user_);
        }
        VideoCore::StreamCopyLane::Instance().DrainProducer();
        const u64 signal_value = work_semaphore.NextTick();
        VideoCore::Skipcache::Framework::Instance().InvalidateAll();
        if (on_submit) {
            on_submit(info);
        }
        EndRendering();
        dynamic_state.Invalidate();
        cmd_stream_->PushSubmit(info, signal_value, static_cast<u8>(reason));
        PopPendingOperations();
        return;
    }
    SubmitExecution(info, reason);
    if (cmd_stream_) {
        direct_mode_ = false;
        cmd_stream_->Unpark();
    }
    PopPendingOperations();
}

void Scheduler::Flush(FlushReason reason) {
    SubmitInfo info{};
    Flush(info, reason);
}

void Scheduler::Finish() {
    // When finishing, we need to wait for the submission to have executed on the device.
    const u64 presubmit_tick = CurrentTick();
    SubmitInfo info{};
    Flush(info, FlushReason::Finish);
    const u64 t0 = Common::FencedRDTSC();
    Wait(presubmit_tick);
    RecordWait(WaitSite::Finish, Common::FencedRDTSC() - t0);
}

u64 Scheduler::WaitTagged(u64 tick, WaitSite site) {
    if (work_semaphore.IsFree(tick)) {
        Wait(tick); // still needs the flush path; it will not block
        return 0;
    }
    const u64 t0 = Common::FencedRDTSC();
    Wait(tick);
    const u64 blocked = Common::FencedRDTSC() - t0;
    RecordWait(site, blocked);
    return blocked;
}

void Scheduler::Wait(u64 tick) {
    if (tick >= work_semaphore.CurrentTick()) {
        // Make sure we are not waiting for the current tick without signalling
        SubmitInfo info{};
        Flush(info, FlushReason::Wait);
    }
    if (cmd_stream_) {
        cmd_stream_->WaitSubmitted(tick);
    }
    work_semaphore.Wait(tick);
}

void Scheduler::WaitSubmittedOnly(u64 tick) const {
    if (cmd_stream_) {
        cmd_stream_->WaitSubmitted(tick);
    }
}

u64 Scheduler::SubmittedTick() const noexcept {
    return cmd_stream_ ? cmd_stream_->SubmittedTick() : work_semaphore.CurrentTick();
}

void Scheduler::PopPendingOperations() {
    // Callers poll at draw rate and the queue is empty in steady state; the
    // count gate spares those polls the lock and the semaphore query ioctl.
    // Waiters needing a fresher tick refresh on their own miss paths.
    if (pending_ops_count.load(std::memory_order_acquire) == 0) {
        return;
    }
    // While an op waits out its GPU tick the queue stays non-empty and every
    // draw would otherwise take the lock and issue a SYNCOBJ_QUERY ioctl;
    // the ops polled here are latency-tolerant (deferred frees; writebacks
    // that must land first go through DrainPendingOperations), so attempt the
    // pop once per N non-empty polls instead. An op retires at most N draws
    // late. A 0 setting latches as 1.
    if (++pop_poll_counter_ < pop_poll_throttle_) {
        return;
    }
    pop_poll_counter_ = 0;
    DrainPendingOperations();
}

void Scheduler::DrainPendingOperations() {
    if (pending_ops_count.load(std::memory_order_acquire) == 0) {
        return;
    }
    std::unique_lock lk(pending_ops_mutex);
    work_semaphore.Refresh();
    while (!pending_ops.empty() && work_semaphore.IsFree(pending_ops.front().gpu_tick)) {
        pending_ops.front().callback();
        pending_ops.pop();
        pending_ops_count.fetch_sub(1, std::memory_order_release);
    }
}

void Scheduler::BeginSession() {
    EndSession();

    auto& session = sessions.emplace_back();

    const vk::CommandBufferBeginInfo begin_info = {
        .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
    };
    session.primary = command_pool.Commit();
    Check(session.primary.begin(begin_info));

    BeginSessionTimestamp();
    if (occlusion_ && (occlusion_->IsStarted() || occlusion_->NeedsInitialReset())) {
        occlusion_->OnOutsideRenderPass(session.primary);
    }

#if TRACY_GPU_ENABLED
    auto* profiler_ctx = instance.GetProfilerContext();
    if (profiler_ctx) {
        static const auto scope_loc =
            GPU_SCOPE_LOCATION("Guest Frame", MarkersPalette::GpuMarkerColor);
        new (profiler_scope) tracy::VkCtxScope{profiler_ctx, &scope_loc, session.primary, true};
    }
#endif
}

void Scheduler::EndSession() {
    if (sessions.empty()) {
        return;
    }

    if (on_session) {
        on_session();
    }

    const auto& session = sessions.back();
    if (session.upload) {
        Check(session.upload.end());
    }

    BackendEndRendering();
    if (occlusion_ && occlusion_->IsStarted()) {
        pending_occl_batch_ = occlusion_->RecordResolve();
    }
    if (active_ts_slot_ >= 0 && ts_pool_) {
        session.primary.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, *ts_pool_,
                                       static_cast<u32>(active_ts_slot_) * 2 + 1);
    }
    Check(session.primary.end());
}

void Scheduler::SubmitExecution(SubmitInfo& info, FlushReason reason) {
    if (submit_hook_) {
        submit_hook_(submit_hook_user_);
    }
    VideoCore::StreamCopyLane::Instance().DrainProducer();
    const u64 signal_value = work_semaphore.NextTick();
    VideoCore::Skipcache::Framework::Instance().InvalidateAll();
    if (on_submit) {
        on_submit(info);
    }
    EndRendering();
    dynamic_state.Invalidate();
    BackendSubmit(info, signal_value, reason);
    if (cmd_stream_) {
        cmd_stream_->NoteDirectSubmit(signal_value);
    }
}

void Scheduler::BackendSubmit(SubmitInfo& info, u64 signal_value, FlushReason reason) {
#if TRACY_GPU_ENABLED
    auto* profiler_ctx = instance.GetProfilerContext();
    if (profiler_ctx) {
        profiler_scope->~VkCtxScope();
        if (!sessions.empty()) {
            TracyVkCollect(profiler_ctx, sessions.back().primary);
        }
    }
#endif

    EndSession();

    std::vector<vk::CommandBuffer> cmd_buffers;
    cmd_buffers.reserve(sessions.size() * 2);

    for (const auto& session : sessions) {
        if (session.upload) {
            cmd_buffers.push_back(session.upload);
        }
        cmd_buffers.push_back(session.primary);
    }
    sessions.clear();

    const vk::Semaphore timeline = work_semaphore.Handle();
    info.AddSignal(timeline, signal_value);

    std::array<vk::PipelineStageFlags, std::tuple_size_v<decltype(info.wait_semas)>>
        wait_stage_masks;
    wait_stage_masks.fill(vk::PipelineStageFlagBits::eAllCommands);

    const vk::TimelineSemaphoreSubmitInfo timeline_si = {
        .waitSemaphoreValueCount = info.num_wait_semas,
        .pWaitSemaphoreValues = info.wait_ticks.data(),
        .signalSemaphoreValueCount = info.num_signal_semas,
        .pSignalSemaphoreValues = info.signal_ticks.data(),
    };

    const vk::SubmitInfo submit_info = {
        .pNext = &timeline_si,
        .waitSemaphoreCount = info.num_wait_semas,
        .pWaitSemaphores = info.wait_semas.data(),
        .pWaitDstStageMask = wait_stage_masks.data(),
        .commandBufferCount = static_cast<u32>(cmd_buffers.size()),
        .pCommandBuffers = cmd_buffers.data(),
        .signalSemaphoreCount = info.num_signal_semas,
        .pSignalSemaphores = info.signal_semas.data(),
    };

    ImGui::Core::TextureManager::Submit();
    const u64 sub_t0 = Common::FencedRDTSC();
    vk::Result submit_result{};
    {
        std::scoped_lock lk{submit_mutex};
        submit_result = instance.GetGraphicsQueue().submit(submit_info, info.fence);
    }
    submit_cpu_ticks_.fetch_add(Common::FencedRDTSC() - sub_t0, std::memory_order_relaxed);
    submit_count_.fetch_add(1, std::memory_order_relaxed);
    flush_reason_counts_[static_cast<size_t>(reason)].fetch_add(1, std::memory_order_relaxed);
    if (active_ts_slot_ >= 0) {
        ts_slots_[active_ts_slot_].tick = signal_value;
        active_ts_slot_ = -1;
    }
    ASSERT_MSG(submit_result != vk::Result::eErrorDeviceLost, "Device lost during submit");
    if (pending_occl_batch_) {
        last_occl_tick_.store(signal_value, std::memory_order_release);
        DeferPriorityOperationAt(signal_value,
                                 [this, batch = std::move(*pending_occl_batch_)]() mutable {
                                     occlusion_->CompleteResolve(std::move(batch));
                                 });
        pending_occl_batch_.reset();
    }

    work_semaphore.Refresh();
    DrainTimestamps();
    BeginSession();
}

void Scheduler::BindPipeline(vk::PipelineBindPoint point, vk::Pipeline handle) {
    if (UseAsyncStream()) {
        cmd_stream_->PushBindPipeline(point, handle);
    } else {
        CommandBuffer().bindPipeline(point, handle);
    }
}

void Scheduler::SetVertexInput(
    std::span<const vk::VertexInputBindingDescription2EXT> bindings,
    std::span<const vk::VertexInputAttributeDescription2EXT> attributes) {
    if (UseAsyncStream()) {
        cmd_stream_->PushSetVertexInput(bindings, attributes);
    } else {
        CommandBuffer().setVertexInputEXT(
            static_cast<u32>(bindings.size()), bindings.data(),
            static_cast<u32>(attributes.size()), attributes.data());
    }
}

void Scheduler::BindVertexBuffers(bool is_dyn, std::span<const vk::Buffer> buffers,
                                  std::span<const vk::DeviceSize> offsets,
                                  std::span<const vk::DeviceSize> sizes,
                                  std::span<const vk::DeviceSize> strides) {
    if (UseAsyncStream()) {
        cmd_stream_->PushBindVertexBuffers(is_dyn, buffers, offsets, sizes, strides);
    } else {
        const auto cmdbuf = CommandBuffer();
        const u32 num_buffers = static_cast<u32>(buffers.size());
        if (is_dyn) {
            cmdbuf.bindVertexBuffers(0, num_buffers, buffers.data(), offsets.data());
        } else {
            cmdbuf.bindVertexBuffers2(0, num_buffers, buffers.data(), offsets.data(), sizes.data(),
                                      strides.data());
        }
    }
}

void Scheduler::BindIndexBuffer(bool is_maint5, vk::Buffer buffer, vk::DeviceSize offset,
                                vk::DeviceSize size, vk::IndexType index_type) {
    if (UseAsyncStream()) {
        cmd_stream_->PushBindIndexBuffer(is_maint5, buffer, offset, size, index_type);
    } else {
        const auto cmdbuf = CommandBuffer();
        if (is_maint5) {
            cmdbuf.bindIndexBuffer2KHR(buffer, offset, size, index_type);
        } else {
            cmdbuf.bindIndexBuffer(buffer, offset, index_type);
        }
    }
}

void Scheduler::CommitDynamicState(const Instance& inst) {
    if (UseAsyncStream()) {
        cmd_stream_->PushDynamicState(dynamic_state, dynamic_state.color_write_mask_skips_);
    } else {
        dynamic_state.Commit(inst, CommandBuffer());
    }
}

void Scheduler::PushConstants(bool direct_push, vk::PipelineBindPoint bind_point,
                              vk::PipelineLayout layout, vk::ShaderStageFlags stage_flags,
                              const Shader::PushData& push_data) {
    if (UseAsyncStream()) {
        cmd_stream_->PushConstants(direct_push, bind_point, layout, stage_flags, push_data);
    } else if (direct_push) {
        const vk::PushConstantsInfo info{
            .pNext = nullptr,
            .layout = layout,
            .stageFlags = stage_flags,
            .offset = 0u,
            .size = sizeof(push_data),
            .pValues = &push_data,
        };
        CommandBuffer().pushConstants2(info);
    } else {
        CommandBuffer().pushConstants(layout, stage_flags, 0u, sizeof(push_data), &push_data);
    }
}

void Scheduler::PushDescriptors(bool direct_push, vk::PipelineBindPoint bind_point,
                                vk::PipelineLayout layout, vk::ShaderStageFlags stage_flags,
                                std::span<const vk::WriteDescriptorSet> writes) {
    if (UseAsyncStream()) {
        cmd_stream_->PushDescriptors(direct_push, bind_point, layout, stage_flags, writes);
    } else if (direct_push) {
        const vk::PushDescriptorSetInfo info{
            .pNext = nullptr,
            .stageFlags = stage_flags,
            .layout = layout,
            .set = 0u,
            .descriptorWriteCount = static_cast<u32>(writes.size()),
            .pDescriptorWrites = writes.data(),
        };
        CommandBuffer().pushDescriptorSet2(info);
    } else {
        CommandBuffer().pushDescriptorSetKHR(
            bind_point, layout, 0u,
            vk::ArrayProxy<const vk::WriteDescriptorSet>(static_cast<u32>(writes.size()),
                                                         writes.data()));
    }
}

void Scheduler::BindHeapDescSet(DescriptorHeap* heap, vk::DescriptorSetLayout desc_layout,
                                vk::PipelineLayout pipeline_layout,
                                vk::PipelineBindPoint bind_point, u64 logical_tick,
                                std::span<const vk::WriteDescriptorSet> writes) {
    if (UseAsyncStream()) {
        cmd_stream_->PushBindHeapDescSet(heap, desc_layout, pipeline_layout, bind_point,
                                         logical_tick, writes);
    } else {
        const auto desc_set = heap->CommitAtTick(desc_layout, logical_tick);
        // Callers passing non-const span expect dstSet populated or use writes scratch.
        auto* mutable_writes = const_cast<vk::WriteDescriptorSet*>(writes.data());
        for (size_t i = 0; i < writes.size(); ++i) {
            mutable_writes[i].dstSet = desc_set;
        }
        instance.GetDevice().updateDescriptorSets(
            vk::ArrayProxy<const vk::WriteDescriptorSet>(static_cast<u32>(writes.size()),
                                                         writes.data()),
            {});
        CommandBuffer().bindDescriptorSets(bind_point, pipeline_layout, 0, desc_set, {});
    }
}

void Scheduler::ForgetDescLayout(DescriptorHeap* heap, vk::DescriptorSetLayout desc_layout) {
    if (UseAsyncStream()) {
        cmd_stream_->PushForgetDescLayout(heap, desc_layout);
    } else {
        SyncBackendIfAny();
        heap->Forget(desc_layout);
    }
}

void Scheduler::PipelineBarrier2(const vk::MemoryBarrier2* mem,
                                 std::span<const vk::BufferMemoryBarrier2> bufs,
                                 std::span<const vk::ImageMemoryBarrier2> imgs,
                                 vk::DependencyFlags dep_flags) {
    if (UseAsyncStream()) {
        cmd_stream_->PushPipelineBarrier2(mem, bufs, imgs, dep_flags);
    } else {
        vk::DependencyInfo dep_info{};
        dep_info.dependencyFlags = dep_flags;
        if (mem) {
            dep_info.memoryBarrierCount = 1u;
            dep_info.pMemoryBarriers = mem;
        }
        if (!bufs.empty()) {
            dep_info.bufferMemoryBarrierCount = static_cast<u32>(bufs.size());
            dep_info.pBufferMemoryBarriers = bufs.data();
        }
        if (!imgs.empty()) {
            dep_info.imageMemoryBarrierCount = static_cast<u32>(imgs.size());
            dep_info.pImageMemoryBarriers = imgs.data();
        }
        CommandBuffer().pipelineBarrier2(dep_info);
    }
}

void Scheduler::Draw(u32 num_indices, u32 num_instances, u32 vertex_offset, u32 instance_offset) {
    ++open_sub_draws_;
    if (UseAsyncStream()) {
        cmd_stream_->PushDraw(num_indices, num_instances, vertex_offset, instance_offset);
    } else {
        CommandBuffer().draw(num_indices, num_instances, vertex_offset, instance_offset);
    }
}

void Scheduler::DrawIndexed(u32 num_indices, u32 num_instances, u32 first_index, s32 vertex_offset,
                            u32 instance_offset) {
    ++open_sub_draws_;
    if (UseAsyncStream()) {
        cmd_stream_->PushDrawIndexed(num_indices, num_instances, first_index, vertex_offset,
                                     instance_offset);
    } else {
        CommandBuffer().drawIndexed(num_indices, num_instances, first_index, vertex_offset,
                                    instance_offset);
    }
}

void Scheduler::DrawIndirect(bool is_indexed, bool has_count, vk::Buffer buffer, u64 offset,
                             vk::Buffer count_buffer, u64 count_offset, u32 max_count, u32 stride) {
    ++open_sub_draws_;
    if (UseAsyncStream()) {
        cmd_stream_->PushDrawIndirect(is_indexed, has_count, buffer, offset, count_buffer,
                                      count_offset, max_count, stride);
    } else {
        const auto cmdbuf = CommandBuffer();
        if (is_indexed) {
            if (has_count) {
                cmdbuf.drawIndexedIndirectCount(buffer, offset, count_buffer, count_offset,
                                                max_count, stride);
            } else {
                cmdbuf.drawIndexedIndirect(buffer, offset, max_count, stride);
            }
        } else {
            if (has_count) {
                cmdbuf.drawIndirectCount(buffer, offset, count_buffer, count_offset, max_count,
                                         stride);
            } else {
                cmdbuf.drawIndirect(buffer, offset, max_count, stride);
            }
        }
    }
}

void Scheduler::Dispatch(u32 dim_x, u32 dim_y, u32 dim_z) {
    ++open_sub_disp_;
    if (UseAsyncStream()) {
        cmd_stream_->PushDispatch(dim_x, dim_y, dim_z);
    } else {
        CommandBuffer().dispatch(dim_x, dim_y, dim_z);
    }
}

void Scheduler::DispatchIndirect(vk::Buffer buffer, u64 offset) {
    ++open_sub_disp_;
    if (UseAsyncStream()) {
        cmd_stream_->PushDispatchIndirect(buffer, offset);
    } else {
        CommandBuffer().dispatchIndirect(buffer, offset);
    }
}

void Scheduler::CopyBuffer(vk::Buffer src, vk::Buffer dst, std::span<const vk::BufferCopy> copies) {
    if (UseAsyncStream()) {
        cmd_stream_->PushCopyBuffer(src, dst, copies);
    } else {
        CommandBuffer().copyBuffer(src, dst, copies);
    }
}

void Scheduler::FillBuffer(vk::Buffer dst, u64 offset, u64 size, u32 value) {
    if (UseAsyncStream()) {
        cmd_stream_->PushFillBuffer(dst, offset, size, value);
    } else {
        CommandBuffer().fillBuffer(dst, offset, size, value);
    }
}

void Scheduler::UpdateBuffer(vk::Buffer dst, u64 offset, u32 size, const void* data) {
    if (UseAsyncStream()) {
        cmd_stream_->PushUpdateBuffer(dst, offset, size, data);
    } else {
        CommandBuffer().updateBuffer(dst, offset, size, data);
    }
}

void Scheduler::CopyBufferToImage(vk::Buffer src, vk::Image dst, vk::ImageLayout layout,
                                  std::span<const vk::BufferImageCopy> regions) {
    if (UseAsyncStream()) {
        cmd_stream_->PushCopyBufferToImage(src, dst, layout, regions);
    } else {
        CommandBuffer().copyBufferToImage(src, dst, layout, static_cast<u32>(regions.size()),
                                          regions.data());
    }
}

void Scheduler::CopyImageToBuffer(vk::Image src, vk::ImageLayout layout, vk::Buffer dst,
                                  std::span<const vk::BufferImageCopy> regions) {
    if (UseAsyncStream()) {
        cmd_stream_->PushCopyImageToBuffer(src, layout, dst, regions);
    } else {
        CommandBuffer().copyImageToBuffer(src, layout, dst, static_cast<u32>(regions.size()),
                                          regions.data());
    }
}

void Scheduler::CopyImage(vk::Image src, vk::ImageLayout src_layout, vk::Image dst,
                          vk::ImageLayout dst_layout, std::span<const vk::ImageCopy> regions) {
    if (UseAsyncStream()) {
        cmd_stream_->PushCopyImage(src, src_layout, dst, dst_layout, regions);
    } else {
        CommandBuffer().copyImage(src, src_layout, dst, dst_layout,
                                  static_cast<u32>(regions.size()), regions.data());
    }
}

void Scheduler::ResolveImage(vk::Image src, vk::ImageLayout src_layout, vk::Image dst,
                             vk::ImageLayout dst_layout, std::span<const vk::ImageResolve> regions) {
    if (UseAsyncStream()) {
        cmd_stream_->PushResolveImage(src, src_layout, dst, dst_layout, regions);
    } else {
        CommandBuffer().resolveImage(src, src_layout, dst, dst_layout,
                                     static_cast<u32>(regions.size()), regions.data());
    }
}

void Scheduler::ClearColorImage(vk::Image image, vk::ImageLayout layout,
                                const vk::ClearColorValue& color,
                                std::span<const vk::ImageSubresourceRange> ranges) {
    if (UseAsyncStream()) {
        cmd_stream_->PushClearColorImage(image, layout, color, ranges);
    } else {
        CommandBuffer().clearColorImage(image, layout, &color, static_cast<u32>(ranges.size()),
                                        ranges.data());
    }
}

void Scheduler::OcclusionEvent(VAddr address, u32 pairs) {
    if (UseAsyncStream()) {
        cmd_stream_->PushOcclusionEvent(address, pairs);
    } else {
        BackendOcclusionEvent(address, pairs);
    }
}

void Scheduler::DeferFenceAfterOcclusion(u64 seq, u64 write_addr, u64 write_data, u32 write_bytes,
                                         bool signal_irq) {
    if (UseAsyncStream()) {
        cmd_stream_->PushDeferFenceAfterOcclusion(seq, write_addr, write_data, write_bytes,
                                                  signal_irq);
    } else {
        BackendDeferFenceAfterOcclusion(seq, write_addr, write_data, write_bytes, signal_irq);
    }
}

void Scheduler::BackendDeferFenceAfterOcclusion(u64 seq, u64 write_addr, u64 write_data,
                                                u32 write_bytes, bool signal_irq) {
    if (!deferred_eop_hook_) {
        return;
    }
    const u64 target_tick = std::max(last_occl_tick_.load(std::memory_order_acquire),
                                     last_deferred_eop_tick_.load(std::memory_order_acquire));
    if (target_tick == 0) {
        deferred_eop_hook_(deferred_eop_hook_user_, seq, write_addr, write_data, write_bytes,
                           signal_irq);
        return;
    }
    last_deferred_eop_tick_.store(target_tick, std::memory_order_release);
    DeferPriorityOperationAt(
        target_tick, [hook = deferred_eop_hook_, user = deferred_eop_hook_user_, seq, write_addr,
                      write_data, write_bytes, signal_irq] {
            hook(user, seq, write_addr, write_data, write_bytes, signal_irq);
        });
}

void Scheduler::BackendOcclusionEvent(VAddr address, u32 pairs) {
    if (!occlusion_) {
        return;
    }
    if (!sessions.empty()) {
        occlusion_->RecordEvent(sessions.back().primary, backend_is_rendering_, address, pairs);
    }
}

void Scheduler::SetViewportScissor(const vk::Viewport& viewport, const vk::Rect2D& scissor) {
    if (UseAsyncStream()) {
        cmd_stream_->PushSetViewportScissor(viewport, scissor);
    } else {
        const auto cmdbuf = CommandBuffer();
        cmdbuf.setViewportWithCount(viewport);
        cmdbuf.setScissorWithCount(scissor);
    }
}

void Scheduler::PriorityPendingOpsThread(std::stop_token stoken) {
    Common::SetCurrentThreadName("shadPS4:GpuSchedPriorityPendingOpsRunner");

    while (!stoken.stop_requested()) {
        PendingOp op;
        {
            std::unique_lock lk(priority_pending_ops_mutex);
            priority_pending_ops_cv.wait(lk, stoken,
                                         [this] { return !priority_pending_ops.empty(); });
            if (stoken.stop_requested()) {
                break;
            }

            // Pick the earliest gpu_tick (preserving FIFO order for ties) so a later-tick
            // deferred op can never block an earlier-tick occlusion resolve.
            auto best = priority_pending_ops.begin();
            for (auto it = std::next(best); it != priority_pending_ops.end(); ++it) {
                if (it->gpu_tick < best->gpu_tick) {
                    best = it;
                }
            }
            op = std::move(*best);
            priority_pending_ops.erase(best);
        }

        if (cmd_stream_) {
            cmd_stream_->WaitSubmitted(op.gpu_tick);
        }
        work_semaphore.Wait(op.gpu_tick);
        if (stoken.stop_requested()) {
            break;
        }

        op.callback();
    }
}

void DynamicState::Commit(const Instance& instance, const vk::CommandBuffer& cmdbuf) {
    if (dirty_state.viewports) {
        dirty_state.viewports = false;
        cmdbuf.setViewportWithCount(viewports);
    }
    if (dirty_state.scissors) {
        dirty_state.scissors = false;
        cmdbuf.setScissorWithCount(scissors);
    }
    if (dirty_state.depth_test_enabled) {
        dirty_state.depth_test_enabled = false;
        cmdbuf.setDepthTestEnable(depth_test_enabled);
    }
    if (dirty_state.depth_write_enabled) {
        dirty_state.depth_write_enabled = false;
        // Note that this must be set in a command buffer even if depth test is disabled.
        cmdbuf.setDepthWriteEnable(depth_write_enabled);
    }
    if (depth_test_enabled && dirty_state.depth_compare_op) {
        dirty_state.depth_compare_op = false;
        cmdbuf.setDepthCompareOp(depth_compare_op);
    }
    if (dirty_state.depth_bounds_test_enabled) {
        dirty_state.depth_bounds_test_enabled = false;
        if (instance.IsDepthBoundsSupported()) {
            cmdbuf.setDepthBoundsTestEnable(depth_bounds_test_enabled);
        }
    }
    if (depth_bounds_test_enabled && dirty_state.depth_bounds) {
        dirty_state.depth_bounds = false;
        if (instance.IsDepthBoundsSupported()) {
            cmdbuf.setDepthBounds(depth_bounds_min, depth_bounds_max);
        }
    }
    if (dirty_state.depth_bias_enabled) {
        dirty_state.depth_bias_enabled = false;
        cmdbuf.setDepthBiasEnable(depth_bias_enabled);
    }
    if (depth_bias_enabled && dirty_state.depth_bias) {
        dirty_state.depth_bias = false;
        cmdbuf.setDepthBias(depth_bias_constant, depth_bias_clamp, depth_bias_slope);
    }
    if (dirty_state.stencil_test_enabled) {
        dirty_state.stencil_test_enabled = false;
        cmdbuf.setStencilTestEnable(stencil_test_enabled);
    }
    if (stencil_test_enabled) {
        if (dirty_state.stencil_front_ops && dirty_state.stencil_back_ops &&
            stencil_front_ops == stencil_back_ops) {
            dirty_state.stencil_front_ops = false;
            dirty_state.stencil_back_ops = false;
            cmdbuf.setStencilOp(vk::StencilFaceFlagBits::eFrontAndBack, stencil_front_ops.fail_op,
                                stencil_front_ops.pass_op, stencil_front_ops.depth_fail_op,
                                stencil_front_ops.compare_op);
        } else {
            if (dirty_state.stencil_front_ops) {
                dirty_state.stencil_front_ops = false;
                cmdbuf.setStencilOp(vk::StencilFaceFlagBits::eFront, stencil_front_ops.fail_op,
                                    stencil_front_ops.pass_op, stencil_front_ops.depth_fail_op,
                                    stencil_front_ops.compare_op);
            }
            if (dirty_state.stencil_back_ops) {
                dirty_state.stencil_back_ops = false;
                cmdbuf.setStencilOp(vk::StencilFaceFlagBits::eBack, stencil_back_ops.fail_op,
                                    stencil_back_ops.pass_op, stencil_back_ops.depth_fail_op,
                                    stencil_back_ops.compare_op);
            }
        }
        if (dirty_state.stencil_front_reference && dirty_state.stencil_back_reference &&
            stencil_front_reference == stencil_back_reference) {
            dirty_state.stencil_front_reference = false;
            dirty_state.stencil_back_reference = false;
            cmdbuf.setStencilReference(vk::StencilFaceFlagBits::eFrontAndBack,
                                       stencil_front_reference);
        } else {
            if (dirty_state.stencil_front_reference) {
                dirty_state.stencil_front_reference = false;
                cmdbuf.setStencilReference(vk::StencilFaceFlagBits::eFront,
                                           stencil_front_reference);
            }
            if (dirty_state.stencil_back_reference) {
                dirty_state.stencil_back_reference = false;
                cmdbuf.setStencilReference(vk::StencilFaceFlagBits::eBack, stencil_back_reference);
            }
        }
        if (dirty_state.stencil_front_write_mask && dirty_state.stencil_back_write_mask &&
            stencil_front_write_mask == stencil_back_write_mask) {
            dirty_state.stencil_front_write_mask = false;
            dirty_state.stencil_back_write_mask = false;
            cmdbuf.setStencilWriteMask(vk::StencilFaceFlagBits::eFrontAndBack,
                                       stencil_front_write_mask);
        } else {
            if (dirty_state.stencil_front_write_mask) {
                dirty_state.stencil_front_write_mask = false;
                cmdbuf.setStencilWriteMask(vk::StencilFaceFlagBits::eFront,
                                           stencil_front_write_mask);
            }
            if (dirty_state.stencil_back_write_mask) {
                dirty_state.stencil_back_write_mask = false;
                cmdbuf.setStencilWriteMask(vk::StencilFaceFlagBits::eBack, stencil_back_write_mask);
            }
        }
        if (dirty_state.stencil_front_compare_mask && dirty_state.stencil_back_compare_mask &&
            stencil_front_compare_mask == stencil_back_compare_mask) {
            dirty_state.stencil_front_compare_mask = false;
            dirty_state.stencil_back_compare_mask = false;
            cmdbuf.setStencilCompareMask(vk::StencilFaceFlagBits::eFrontAndBack,
                                         stencil_front_compare_mask);
        } else {
            if (dirty_state.stencil_front_compare_mask) {
                dirty_state.stencil_front_compare_mask = false;
                cmdbuf.setStencilCompareMask(vk::StencilFaceFlagBits::eFront,
                                             stencil_front_compare_mask);
            }
            if (dirty_state.stencil_back_compare_mask) {
                dirty_state.stencil_back_compare_mask = false;
                cmdbuf.setStencilCompareMask(vk::StencilFaceFlagBits::eBack,
                                             stencil_back_compare_mask);
            }
        }
    }
    if (dirty_state.primitive_restart_enable) {
        dirty_state.primitive_restart_enable = false;
        cmdbuf.setPrimitiveRestartEnable(primitive_restart_enable);
    }
    if (dirty_state.rasterizer_discard_enable) {
        dirty_state.rasterizer_discard_enable = false;
        cmdbuf.setRasterizerDiscardEnable(rasterizer_discard_enable);
    }
    if (dirty_state.cull_mode) {
        dirty_state.cull_mode = false;
        cmdbuf.setCullMode(cull_mode);
    }
    if (dirty_state.front_face) {
        dirty_state.front_face = false;
        cmdbuf.setFrontFace(front_face);
    }
    if (dirty_state.blend_constants) {
        dirty_state.blend_constants = false;
        cmdbuf.setBlendConstants(blend_constants.data());
    }
    if (dirty_state.color_write_masks) {
        dirty_state.color_write_masks = false;
        if (instance.IsDynamicColorWriteMaskEnabled()) {
            cmdbuf.setColorWriteMaskEXT(0, color_write_masks);
        } else {
            ++color_write_mask_skips_;
        }
    }
    if (dirty_state.line_width) {
        dirty_state.line_width = false;
        cmdbuf.setLineWidth(line_width);
    }
    if (dirty_state.feedback_loop_enabled && instance.IsAttachmentFeedbackLoopLayoutSupported()) {
        dirty_state.feedback_loop_enabled = false;
        cmdbuf.setAttachmentFeedbackLoopEnableEXT(feedback_loop_enabled
                                                      ? vk::ImageAspectFlagBits::eColor
                                                      : vk::ImageAspectFlagBits::eNone);
    }
}

} // namespace Vulkan
