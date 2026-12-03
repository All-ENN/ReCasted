// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/renderer_vulkan/cp_stage_stream.h"

#include <chrono>

#include "common/assert.h"
#include "common/cpu_pause.h"
#include "common/rdtsc.h"
#include "common/thread.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "video_core/buffer_cache/region_manager.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"

namespace Vulkan {

CpStageStream::CpStageStream(Rasterizer& rasterizer, u32 spin_us, BeforeWaitFn before_wait,
                             void* before_wait_user)
    : rasterizer_{rasterizer}, spin_us_{spin_us}, before_wait_{before_wait},
      before_wait_user_{before_wait_user}, ring_{std::make_unique<u8[]>(kCapacity)} {
    worker_ = std::jthread([this](std::stop_token stoken) { WorkerLoop(stoken); });
    while (!ready_.load(std::memory_order_acquire)) {
        Common::CpuPause();
    }
}

CpStageStream::~CpStageStream() {
    stop_.store(true, std::memory_order_seq_cst);
    worker_.request_stop();
    want_park_gen_.fetch_add(2, std::memory_order_seq_cst);
    want_park_gen_.notify_all();
    wake_seq_.fetch_add(1, std::memory_order_seq_cst);
    wake_seq_.notify_all();
    worker_idle_.store(true, std::memory_order_release);
    worker_idle_.notify_all();
}

void CpStageStream::WakeFromAnyThread() {
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (sleeping_.load(std::memory_order_seq_cst)) {
        wake_seq_.fetch_add(1, std::memory_order_seq_cst);
        wake_seq_.notify_all();
    }
}

void CpStageStream::WaitForSpace(u64 at, u64 needed) {
    if (at + needed - cached_tail_ <= kCapacity) [[likely]] {
        return;
    }
    const u64 t0 = Common::FencedRDTSC();
    ++prod_wait_space_count_;
    if (before_wait_) {
        before_wait_(before_wait_user_);
    }
    published_head_.store(head_, std::memory_order_release);
    WakeFromAnyThread();
    cached_tail_ = consumed_tail_.load(std::memory_order_acquire);
    while (at + needed - cached_tail_ > kCapacity) {
        Common::CpuPause();
        cached_tail_ = consumed_tail_.load(std::memory_order_acquire);
    }
    prod_wait_space_ticks_ += Common::FencedRDTSC() - t0;
}

u8* CpStageStream::BeginPacket(CpStageOp op, u32 payload_bytes, u16 flags) {
    if (is_parked_) {
        Unpark();
    }
    const u32 total = Align8(sizeof(CpStageHeader) + payload_bytes);
    ASSERT_MSG(total <= kMaxPacketBytes, "CpStageStream packet too large: {} bytes", total);

    const u64 offset = head_ % kCapacity;
    if (offset + total + sizeof(CpStageHeader) > kCapacity) {
        const u64 rem = kCapacity - offset;
        WaitForSpace(head_, rem);
        auto* wrap = reinterpret_cast<CpStageHeader*>(ring_.get() + offset);
        wrap->op = CpStageOp::Wrap;
        wrap->flags = 0;
        wrap->size = 0;
        head_ += rem;
        published_head_.store(head_, std::memory_order_release);
    }

    WaitForSpace(head_, total);
    pending_total_ = total;
    auto* hdr = reinterpret_cast<CpStageHeader*>(ring_.get() + (head_ % kCapacity));
    hdr->op = op;
    hdr->flags = flags;
    hdr->size = total;
    return reinterpret_cast<u8*>(hdr + 1);
}

void CpStageStream::CommitPacket(bool wake_now) {
    head_ += pending_total_;
    pending_total_ = 0;
    published_head_.store(head_, std::memory_order_release);
    if (wake_now || (head_ - last_woke_head_) >= kWakeBatchBytes) {
        last_woke_head_ = head_;
        WakeFromAnyThread();
    }
}

void CpStageStream::PublishAndWake() {
    published_head_.store(head_, std::memory_order_release);
    last_woke_head_ = head_;
    WakeFromAnyThread();
}

void CpStageStream::RunSync(void (*fn)(void*), void* arg) {
    const u64 t0 = Common::FencedRDTSC();
    ++prod_sync_wait_count_;
    if (before_wait_) {
        before_wait_(before_wait_user_);
    }
    SyncWaiter waiter{};
    u8* dst = BeginPacket(CpStageOp::RunSync, sizeof(CpRunSyncPayload));
    const CpRunSyncPayload payload{fn, arg, &waiter};
    std::memcpy(dst, &payload, sizeof(payload));
    CommitPacket(true);
    waiter.WaitSpinFirst();
    prod_sync_wait_ticks_ += Common::FencedRDTSC() - t0;
}

void CpStageStream::SyncAndPark() {
    if (is_parked_) {
        return;
    }
    if (before_wait_) {
        before_wait_(before_wait_user_);
    }
    const u64 target = head_;
    published_head_.store(target, std::memory_order_release);
    park_target_head_.store(target, std::memory_order_release);
    const u64 gen = ++park_gen_;
    want_park_gen_.store(gen, std::memory_order_seq_cst);
    WakeFromAnyThread();
    for (u32 spins = 0; ack_park_gen_.load(std::memory_order_acquire) != gen; ++spins) {
        if (spins < 1024) {
            Common::CpuPause();
        } else {
            const u64 seen = ack_park_gen_.load(std::memory_order_acquire);
            if (seen == gen) {
                break;
            }
            ack_park_gen_.wait(seen, std::memory_order_acquire);
        }
    }
    is_parked_ = true;
}

void CpStageStream::Unpark() {
    if (!is_parked_) {
        return;
    }
    is_parked_ = false;
    const u64 gen = ++park_gen_;
    want_park_gen_.store(gen, std::memory_order_seq_cst);
    want_park_gen_.notify_all();
}

void CpStageStream::WaitDrained() {
    if (before_wait_) {
        before_wait_(before_wait_user_);
    }
    drain_waiters_.fetch_add(1, std::memory_order_seq_cst);
    WakeFromAnyThread();
    for (u32 spins = 0;; ++spins) {
        const u64 target = published_head_.load(std::memory_order_acquire);
        if (consumed_tail_.load(std::memory_order_acquire) >= target &&
            pending_cmds_.load(std::memory_order_acquire) == 0 &&
            worker_idle_.load(std::memory_order_acquire)) {
            break;
        }
        if (stop_.load(std::memory_order_acquire)) {
            break;
        }
        if (spins < 1024) {
            Common::CpuPause();
        } else if (!worker_idle_.load(std::memory_order_acquire)) {
            worker_idle_.wait(false, std::memory_order_acquire);
        } else {
            WakeFromAnyThread();
            std::this_thread::yield();
        }
    }
    drain_waiters_.fetch_sub(1, std::memory_order_release);
}

CpStageStream::PerfStats CpStageStream::DrainPerfStats() noexcept {
    PerfStats out{};
    out.worker_active_ticks = stat_active_ticks_.exchange(0, std::memory_order_relaxed);
    out.worker_sleep_ticks = stat_sleep_ticks_.exchange(0, std::memory_order_relaxed);
    out.wait_space_count = std::exchange(prod_wait_space_count_, 0);
    out.wait_space_ticks = std::exchange(prod_wait_space_ticks_, 0);
    out.sync_wait_count = std::exchange(prod_sync_wait_count_, 0);
    out.sync_wait_ticks = std::exchange(prod_sync_wait_ticks_, 0);
    out.packets_executed = stat_packets_.exchange(0, std::memory_order_relaxed);
    out.commands_executed = stat_commands_.exchange(0, std::memory_order_relaxed);
    return out;
}

void CpStageStream::DrainCacheCommands() {
    while (pending_cmds_.load(std::memory_order_acquire) != 0) {
        Common::UniqueFunction<void> fn{};
        {
            std::scoped_lock lk{cmd_mutex_};
            if (cmd_queue_.empty()) {
                break;
            }
            fn = std::move(cmd_queue_.front());
            cmd_queue_.pop();
            pending_cmds_.fetch_sub(1, std::memory_order_seq_cst);
        }
        fn();
        stat_commands_.fetch_add(1, std::memory_order_relaxed);
    }
}

void CpStageStream::WorkerLoop(std::stop_token stoken) {
    Common::SetCurrentThreadName("rcgpu:CacheWorker");
    if (const u64 strip_mask = Common::GetExclusionStripMask(); strip_mask != 0) {
        Common::SetCurrentThreadAffinityMask(~strip_mask);
    }
    VideoCore::RegionLock::default_spin_rounds.store(EmulatorSettings.GetTrackerLockSpinRounds(),
                                                     std::memory_order_relaxed);
    VideoCore::RegionLock::is_gpu_thread = true;
    VideoCore::RegionLock::SetGpuThread();
    Core::MemoryManager::RegisterCacheThread();
    ready_.store(true, std::memory_order_release);

    const auto spin_duration = std::chrono::microseconds(spin_us_);
    u64 at = 0;

    while (!stoken.stop_requested() && !stop_.load(std::memory_order_relaxed)) {
        DrainCacheCommands();

        const u64 park_gen = want_park_gen_.load(std::memory_order_acquire);
        if ((park_gen & 1u) != 0u) {
            const u64 target = park_target_head_.load(std::memory_order_acquire);
            if (at == target && pending_cmds_.load(std::memory_order_acquire) == 0) {
                worker_idle_.store(true, std::memory_order_release);
                worker_idle_.notify_all();
                ack_park_gen_.store(park_gen, std::memory_order_seq_cst);
                ack_park_gen_.notify_all();
                while (!stoken.stop_requested() && !stop_.load(std::memory_order_relaxed) &&
                       want_park_gen_.load(std::memory_order_acquire) == park_gen) {
                    want_park_gen_.wait(park_gen, std::memory_order_acquire);
                }
                worker_idle_.store(false, std::memory_order_relaxed);
                continue;
            }
        }

        u64 available = published_head_.load(std::memory_order_acquire);
        if (available == at && pending_cmds_.load(std::memory_order_acquire) == 0) {
            rasterizer_.OnCacheWorkerIdlePoll();
            worker_idle_.store(true, std::memory_order_seq_cst);
            if (drain_waiters_.load(std::memory_order_seq_cst) != 0) {
                worker_idle_.notify_all();
            }
            const u64 sleep_t0 = Common::FencedRDTSC();
            const auto spin_until = std::chrono::steady_clock::now() + spin_duration;
            for (u32 spins = 1;
                 available == at && pending_cmds_.load(std::memory_order_acquire) == 0; ++spins) {
                if (stoken.stop_requested() || stop_.load(std::memory_order_relaxed)) {
                    return;
                }
                if (rasterizer_.HasCacheWaiterWork()) {
                    worker_idle_.store(false, std::memory_order_relaxed);
                    rasterizer_.OnCacheWorkerIdlePoll();
                    break;
                }
                const u64 pg = want_park_gen_.load(std::memory_order_acquire);
                if ((pg & 1u) != 0u && at == park_target_head_.load(std::memory_order_acquire)) {
                    break;
                }
                Common::CpuPause();
                if (spin_us_ == 0 ||
                    (!(spins & 255u) && std::chrono::steady_clock::now() >= spin_until)) {
                    const u32 seen = wake_seq_.load(std::memory_order_acquire);
                    sleeping_.store(true, std::memory_order_seq_cst);
                    if (published_head_.load(std::memory_order_seq_cst) == at &&
                        pending_cmds_.load(std::memory_order_seq_cst) == 0 &&
                        !rasterizer_.HasCacheWaiterWork() && !stoken.stop_requested() &&
                        !stop_.load(std::memory_order_relaxed)) {
                        const u64 pg2 = want_park_gen_.load(std::memory_order_acquire);
                        if ((pg2 & 1u) == 0u ||
                            at != park_target_head_.load(std::memory_order_acquire)) {
                            wake_seq_.wait(seen, std::memory_order_acquire);
                        }
                    }
                    sleeping_.store(false, std::memory_order_relaxed);
                    if (rasterizer_.HasCacheWaiterWork()) {
                        worker_idle_.store(false, std::memory_order_relaxed);
                        rasterizer_.OnCacheWorkerIdlePoll();
                    }
                    break;
                }
                available = published_head_.load(std::memory_order_acquire);
            }
            worker_idle_.store(false, std::memory_order_relaxed);
            const u64 sleep_dt = Common::FencedRDTSC() - sleep_t0;
            stat_sleep_ticks_.fetch_add(sleep_dt, std::memory_order_relaxed);
            total_sleep_ticks_.fetch_add(sleep_dt, std::memory_order_relaxed);
            available = published_head_.load(std::memory_order_acquire);
            DrainCacheCommands();
            if (available == at) {
                continue;
            }
        }

        worker_idle_.store(false, std::memory_order_relaxed);
        const u64 act_t0 = Common::FencedRDTSC();
        while (at < available) {
            if (pending_cmds_.load(std::memory_order_acquire) != 0) {
                DrainCacheCommands();
            }
            const auto* hdr = reinterpret_cast<const CpStageHeader*>(ring_.get() + (at % kCapacity));
            if (hdr->op == CpStageOp::Wrap || hdr->size == 0) {
                at += kCapacity - (at % kCapacity);
                consumed_tail_.store(at, std::memory_order_release);
                continue;
            }
            rasterizer_.ExecuteCpStagePacket(*hdr, reinterpret_cast<const u8*>(hdr + 1));
            at += hdr->size;
            consumed_tail_.store(at, std::memory_order_release);
            stat_packets_.fetch_add(1, std::memory_order_relaxed);
        }
        stat_active_ticks_.fetch_add(Common::FencedRDTSC() - act_t0, std::memory_order_relaxed);
    }
}

} // namespace Vulkan
