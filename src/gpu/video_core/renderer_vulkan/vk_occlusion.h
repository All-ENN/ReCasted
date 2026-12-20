// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

class Instance;

/// Translates PS4 EventWrite(ZpassDone) occlusion counter dumps into Vulkan occlusion queries.
///
/// Query segments run across graphics render passes and split at every ZpassDone event.
/// At command-buffer submit time, completed segments are packaged into a ResolveBatch; once the
/// submission's timeline semaphore signals, the scheduler's priority-pending-ops thread reads
/// the counts via vkGetQueryPoolResults (no GPU-side copyQueryPoolResults eWait stall),
/// accumulates the running sample total, and writes the per-block 64-bit counters (valid bit 63
/// set) back to guest memory.
class OcclusionQueries {
public:
    explicit OcclusionQueries(const Instance& instance);
    ~OcclusionQueries();

    OcclusionQueries(const OcclusionQueries&) = delete;
    OcclusionQueries& operator=(const OcclusionQueries&) = delete;

    struct PendingEvent {
        VAddr address;
        u32 pairs;
        u64 upto;
    };

    struct ResolveBatch {
        u64 from_seg{};
        u64 to_seg{};
        u64 end_event_seq{};
        std::vector<PendingEvent> events;
    };

    [[nodiscard]] bool IsStarted() const noexcept {
        return started_;
    }

    [[nodiscard]] bool NeedsInitialReset() const noexcept {
        return reset_until_ == 0;
    }

    [[nodiscard]] u64 QueuedEventCount() const noexcept {
        return queued_events_.load(std::memory_order_acquire);
    }

    [[nodiscard]] u64 SubmittedEventCount() const noexcept {
        return submitted_events_.load(std::memory_order_acquire);
    }

    [[nodiscard]] u64 CompletedEventCount() const noexcept {
        return completed_events_.load(std::memory_order_acquire);
    }

    void OnBeginRenderPass(vk::CommandBuffer cmdbuf);
    void OnEndRenderPass(vk::CommandBuffer cmdbuf);
    void OnOutsideRenderPass(vk::CommandBuffer cmdbuf);
    void RecordEvent(vk::CommandBuffer cmdbuf, bool inside_render_pass, VAddr address, u32 pairs);

    /// Must be called outside any active render pass before closing the command buffer.
    [[nodiscard]] std::optional<ResolveBatch> RecordResolve();

    /// Runs on the scheduler priority-pending-ops thread after the associated submit completes.
    void CompleteResolve(ResolveBatch batch);

    /// Blocks until all submitted events up to `target_seq` have been written to guest memory.
    void WaitForEvents(u64 target_seq);

private:
    static constexpr u32 NumSlots = 8192;
    static constexpr u32 ResetBatch = 1024;

    void BeginSegment(vk::CommandBuffer cmdbuf, bool inside_render_pass);
    void EndSegment(vk::CommandBuffer cmdbuf);
    void ResetAhead(vk::CommandBuffer cmdbuf);

    const Instance& instance_;
    vk::UniqueQueryPool pool_;
    std::vector<PendingEvent> pending_;
    std::vector<u64> readback_tmp_;
    u64 begun_{0};
    u64 ended_{0};
    u64 copied_{0};
    u64 reset_until_{0};
    u64 running_total_{0};
    u64 starved_{0};
    std::atomic<u64> completed_until_{0};
    std::atomic<u64> queued_events_{0};
    std::atomic<u64> submitted_events_{0};
    std::atomic<u64> completed_events_{0};
    std::mutex resolve_mutex_;
    std::condition_variable resolve_cv_;
    bool started_{false};
    bool active_{false};
    bool precise_{false};
    bool host_reset_{false};
};

} // namespace Vulkan
