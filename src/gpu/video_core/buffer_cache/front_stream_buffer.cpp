// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/assert.h"
#include "common/cpu_pause.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace VideoCore {

FrontStreamBuffer::FrontStreamBuffer(const Vulkan::Instance& instance,
                                     Vulkan::Scheduler& scheduler)
    : Buffer{instance, 0, kTotalSize, MemoryType::Stream, "FrontStreamBuffer"},
      scheduler_{scheduler} {
    is_stream_buffer = true;
    min_align_ = std::max<u64>(
        {static_cast<u64>(instance.UniformMinAlignment()),
         static_cast<u64>(instance.StorageMinAlignment()), u64{64}});
}

void FrontStreamBuffer::AdvanceAndReserve(u64 size, u64 alignment, Allocation& out,
                                          void (*before_wait_cb)(void*),
                                          void (*seal_cb)(void*, u64),
                                          void (*wake_cache_cb)(void*), void* ctx) {
    ASSERT_MSG(size <= kChunkSize, "FrontStreamBuffer allocation {} exceeds chunk size", size);
    FlushPendingNonCoherent();

    const u64 closing_seq = active_chunk_seq_;
    if (seal_cb) {
        seal_cb(ctx, closing_seq);
    }

    const u64 next_seq = closing_seq + 1;
    const u64 slot = next_seq & (kChunkCount - 1);
    if (next_seq >= kChunkCount) {
        const u64 prev_seq = next_seq - kChunkCount;
        if (chunk_done_seq_[slot].load(std::memory_order_acquire) <= prev_seq) {
            if (before_wait_cb) {
                before_wait_cb(ctx);
            }
            chunk_flush_hint_seq_.store(prev_seq + 1, std::memory_order_release);
            if (wake_cache_cb) {
                wake_cache_cb(ctx);
            }
            for (u32 spins = 0;
                 chunk_done_seq_[slot].load(std::memory_order_acquire) <= prev_seq; ++spins) {
                if (spins < 1024) {
                    Common::CpuPause();
                } else {
                    const u64 seen = chunk_done_seq_[slot].load(std::memory_order_acquire);
                    if (seen > prev_seq) {
                        break;
                    }
                    chunk_done_seq_[slot].wait(seen, std::memory_order_acquire);
                }
            }
        }
        const u64 gpu_tick = chunk_gpu_tick_[slot].load(std::memory_order_acquire);
        auto* sem = scheduler_.GetWorkSemaphore();
        if (gpu_tick != 0 && !sem->IsFree(gpu_tick)) {
            sem->Refresh();
            if (!sem->IsFree(gpu_tick)) {
                if (before_wait_cb) {
                    before_wait_cb(ctx);
                }
                scheduler_.WaitSubmittedOnly(gpu_tick);
                sem->Wait(gpu_tick);
            }
        }
    }

    active_chunk_seq_ = next_seq;
    chunk_base_ = slot * kChunkSize;
    chunk_cursor_ = size;
    dirty_start_ = 0;

    out = {mapped_data.data() + chunk_base_, chunk_base_, next_seq};
    (void)alignment;
}

} // namespace VideoCore
