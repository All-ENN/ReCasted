// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/renderer_vulkan/vk_occlusion.h"

#include <algorithm>
#include <cstdio>

#include "common/assert.h"
#include "core/memory.h"
#include "video_core/renderer_vulkan/vk_instance.h"

namespace Vulkan {

namespace {
constexpr u64 kOcclusionValidMask = 0x8000000000000000ULL;
constexpr u64 kOcclusionCountMask = 0x7FFFFFFFFFFFFFFFULL;
} // namespace

OcclusionQueries::OcclusionQueries(const Instance& instance)
    : instance_{instance}, precise_{instance.IsOcclusionQueryPrecise()},
      host_reset_{instance.IsHostQueryResetSupported()} {
    const vk::Device device = instance_.GetDevice();
    pool_ = Check(device.createQueryPoolUnique({
        .queryType = vk::QueryType::eOcclusion,
        .queryCount = NumSlots,
    }));
    if (host_reset_) {
        device.resetQueryPool(*pool_, 0, NumSlots);
        reset_until_ = NumSlots;
    }
    readback_tmp_.reserve(ResetBatch);
    std::printf("GPU: ZpassDone occlusion queries enabled (%s counts)\n",
                precise_ ? "exact" : "approximate");
    std::fflush(stdout);
}

OcclusionQueries::~OcclusionQueries() = default;

void OcclusionQueries::OnBeginRenderPass(vk::CommandBuffer cmdbuf) {
    if (started_ && !active_) {
        BeginSegment(cmdbuf, true);
    }
}

void OcclusionQueries::OnEndRenderPass(vk::CommandBuffer cmdbuf) {
    if (active_) {
        EndSegment(cmdbuf);
    }
}

void OcclusionQueries::OnOutsideRenderPass(vk::CommandBuffer cmdbuf) {
    if (started_ || reset_until_ == 0) {
        ResetAhead(cmdbuf);
    }
}

void OcclusionQueries::RecordEvent(vk::CommandBuffer cmdbuf, bool inside_render_pass,
                                   VAddr address, u32 pairs) {
    if (!started_) {
        started_ = true;
        if (!inside_render_pass) {
            ResetAhead(cmdbuf);
        }
    }
    if (active_) {
        EndSegment(cmdbuf);
    }
    pending_.push_back(PendingEvent{
        .address = address,
        .pairs = pairs,
        .upto = ended_,
    });
    queued_events_.fetch_add(1, std::memory_order_release);
    if (inside_render_pass) {
        BeginSegment(cmdbuf, true);
    }
}

void OcclusionQueries::BeginSegment(vk::CommandBuffer cmdbuf, bool inside_render_pass) {
    if (begun_ == reset_until_) {
        if (!inside_render_pass) {
            ResetAhead(cmdbuf);
        }
        if (begun_ == reset_until_) {
            // Never call host resetQueryPool while recording inside a render pass.
            ++starved_;
            return;
        }
    }
    const u32 slot = static_cast<u32>(begun_ % NumSlots);
    cmdbuf.beginQuery(*pool_, slot,
                      precise_ ? vk::QueryControlFlagBits::ePrecise : vk::QueryControlFlags{});
    ++begun_;
    active_ = true;
}

void OcclusionQueries::EndSegment(vk::CommandBuffer cmdbuf) {
    ASSERT(active_ && ended_ < begun_);
    const u32 slot = static_cast<u32>(ended_ % NumSlots);
    cmdbuf.endQuery(*pool_, slot);
    ++ended_;
    active_ = false;
}

void OcclusionQueries::ResetAhead(vk::CommandBuffer cmdbuf) {
    reset_until_ = std::max(reset_until_, begun_);
    const u64 done = completed_until_.load(std::memory_order_acquire);
    const u64 max_reset = done + NumSlots;
    const u64 target = std::min<u64>(begun_ + ResetBatch, max_reset);
    if (target <= reset_until_) {
        return;
    }
    if (begun_ != reset_until_ && reset_until_ - begun_ >= ResetBatch / 2) {
        return;
    }
    const u32 first = static_cast<u32>(reset_until_ % NumSlots);
    const u32 count = static_cast<u32>(target - reset_until_);
    const u32 head = std::min(count, NumSlots - first);
    cmdbuf.resetQueryPool(*pool_, first, head);
    if (count > head) {
        cmdbuf.resetQueryPool(*pool_, 0, count - head);
    }
    reset_until_ = target;
}

std::optional<OcclusionQueries::ResolveBatch> OcclusionQueries::RecordResolve() {
    ASSERT(!active_);
    if (!started_ || (ended_ == copied_ && pending_.empty())) {
        return std::nullopt;
    }
    const u64 from = copied_;
    const u64 to = ended_;
    const u64 end_event_seq = queued_events_.load(std::memory_order_acquire);
    copied_ = to;
    submitted_events_.store(end_event_seq, std::memory_order_release);
    ResolveBatch batch{
        .from_seg = from,
        .to_seg = to,
        .end_event_seq = end_event_seq,
        .events = std::move(pending_),
    };
    pending_.clear();
    return batch;
}

void OcclusionQueries::CompleteResolve(ResolveBatch batch) {
    const u64 count = batch.to_seg - batch.from_seg;
    ASSERT(count <= NumSlots);
    const u64* slots = nullptr;
    if (count > 0) {
        readback_tmp_.resize(static_cast<size_t>(count));
        const vk::Device device = instance_.GetDevice();
        const u32 first = static_cast<u32>(batch.from_seg % NumSlots);
        const u32 head = std::min<u32>(static_cast<u32>(count), NumSlots - first);
        auto read_range = [&](u32 start_slot, u32 n, u64* dst) {
            const vk::Result res = device.getQueryPoolResults(
                *pool_, start_slot, n, n * sizeof(u64), dst, sizeof(u64),
                vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWait);
            if (res != vk::Result::eSuccess) {
                std::fill_n(dst, n, 0ULL);
            }
        };
        read_range(first, head, readback_tmp_.data());
        if (count > head) {
            read_range(0, static_cast<u32>(count - head), readback_tmp_.data() + head);
        }
        slots = readback_tmp_.data();
    }

    auto* memory = Core::Memory::Instance();
    u64 sum = running_total_;
    u64 seg = batch.from_seg;

    for (const auto& ev : batch.events) {
        while (seg < ev.upto && seg < batch.to_seg) {
            if (slots) {
                sum += slots[seg - batch.from_seg];
            }
            ++seg;
        }
        if (ev.pairs > 0) {
            const u64 first_val = (sum & kOcclusionCountMask) | kOcclusionValidMask;
            memory->TryWriteBacking(reinterpret_cast<void*>(ev.address), &first_val, sizeof(u64));
            for (u32 i = 1; i < ev.pairs; ++i) {
                const u64 zero_val = kOcclusionValidMask;
                memory->TryWriteBacking(reinterpret_cast<void*>(ev.address + u64(i) * 16),
                                        &zero_val, sizeof(u64));
            }
        }
    }

    while (seg < batch.to_seg) {
        if (slots) {
            sum += slots[seg - batch.from_seg];
        }
        ++seg;
    }

    running_total_ = sum;
    completed_until_.store(batch.to_seg, std::memory_order_release);
    if (batch.end_event_seq > completed_events_.load(std::memory_order_acquire)) {
        {
            std::scoped_lock lk{resolve_mutex_};
            completed_events_.store(batch.end_event_seq, std::memory_order_release);
        }
        resolve_cv_.notify_all();
    }
}

void OcclusionQueries::WaitForEvents(u64 target_seq) {
    if (completed_events_.load(std::memory_order_acquire) >= target_seq) {
        return;
    }
    std::unique_lock lk{resolve_mutex_};
    resolve_cv_.wait(lk, [this, target_seq] {
        return completed_events_.load(std::memory_order_acquire) >= target_seq;
    });
}

} // namespace Vulkan
