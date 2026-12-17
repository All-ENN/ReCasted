// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <memory>
#include <optional>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace VideoCore {
struct Buffer;
} // namespace VideoCore

namespace Vulkan {

class Instance;

/// Translates PS4 EventWrite(ZpassDone) occlusion counter dumps into Vulkan occlusion queries.
///
/// Query segments run across graphics render passes and split at every ZpassDone event.
/// At command-buffer submit time, completed segments are copied via vkCmdCopyQueryPoolResults
/// into a host-cached ring buffer; once the submission's timeline semaphore signals, the
/// scheduler's priority-pending-ops thread accumulates the running sample total and writes
/// the per-block 64-bit counters (valid bit 63 set) back to guest memory.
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
        std::vector<PendingEvent> events;
    };

    [[nodiscard]] bool IsStarted() const noexcept {
        return started_;
    }

    void OnBeginRenderPass(vk::CommandBuffer cmdbuf);
    void OnEndRenderPass(vk::CommandBuffer cmdbuf);
    void OnOutsideRenderPass(vk::CommandBuffer cmdbuf);
    void RecordEvent(vk::CommandBuffer cmdbuf, bool inside_render_pass, VAddr address, u32 pairs);

    /// Must be called outside any active render pass before closing the command buffer.
    [[nodiscard]] std::optional<ResolveBatch> RecordResolve(vk::CommandBuffer cmdbuf);

    /// Runs on the scheduler priority-pending-ops thread after the associated submit completes.
    void CompleteResolve(ResolveBatch batch);

private:
    static constexpr u32 NumSlots = 8192;
    static constexpr u32 ResetBatch = 512;

    void BeginSegment(vk::CommandBuffer cmdbuf, bool inside_render_pass);
    void EndSegment(vk::CommandBuffer cmdbuf);
    void ResetAhead(vk::CommandBuffer cmdbuf, bool inside_render_pass);

    const Instance& instance_;
    vk::UniqueQueryPool pool_;
    std::unique_ptr<VideoCore::Buffer> results_buf_;
    std::vector<PendingEvent> pending_;
    u64 begun_{0};
    u64 ended_{0};
    u64 copied_{0};
    u64 reset_until_{0};
    std::atomic<u64> completed_until_{0};
    u64 running_total_{0};
    u64 starved_{0};
    bool started_{false};
    bool active_{false};
    bool precise_{false};
    bool host_reset_{false};
};

} // namespace Vulkan
