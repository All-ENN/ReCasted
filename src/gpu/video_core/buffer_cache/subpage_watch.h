// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <limits>
#include <mutex>

#include "common/cpu_pause.h"
#include "common/types.h"

namespace VideoCore {

/// Lock-free (reader) / mutex-serialized (writer) sub-page dirty cache-line table for
/// ReadbackWatch 4 KiB pages. Each active watched page tracks 64 x 64-byte cache lines in a
/// single u64 bitmask so VEH read faults strictly outside GPU-written lines can be serviced
/// without tearing down PAGE_NOACCESS or blocking on unrelated GPU downloads.
class SubpageWatchTable {
public:
    static constexpr u64 kPageSize = 4096;
    static constexpr u64 kPageMask = kPageSize - 1;
    static constexpr u64 kLineShift = 6;
    static constexpr size_t kSets = 64;
    static constexpr size_t kWays = 8;
    static constexpr u32 kMaxDisjointStreak = 256;

    enum class QueryResult : u8 {
        NotWatched = 0,
        DisjointOk,
        OverlapsDirty,
        PendingOrBusy,
        StreakLimit,
    };

    [[nodiscard]] static constexpr u64 LineMaskForPageSpan(u64 off0, u64 off1) noexcept {
        const u32 l0 = static_cast<u32>(off0 >> kLineShift);
        const u32 l1 = static_cast<u32>(off1 >> kLineShift);
        const u64 hi = (l1 == 63) ? ~u64{0} : ((u64{1} << (l1 + 1)) - 1ULL);
        const u64 lo = (u64{1} << l0) - 1ULL;
        return hi & ~lo;
    }

    [[nodiscard]] static constexpr size_t SetIndex(VAddr page_addr) noexcept {
        return static_cast<size_t>(((page_addr >> 12) ^ (page_addr >> 18)) & (kSets - 1));
    }

    [[nodiscard]] bool HasPage(VAddr page_addr) const noexcept {
        const size_t s = SetIndex(page_addr);
        if ((active_sets_mask_.load(std::memory_order_acquire) & (u64{1} << s)) == 0) {
            return false;
        }
        const auto& set = sets_[s];
        for (const auto& slot : set) {
            for (;;) {
                const u64 s1 = slot.seq.load(std::memory_order_acquire);
                if (s1 & 1ULL) {
                    Common::CpuPause();
                    continue;
                }
                const u64 p = slot.page_addr.load(std::memory_order_relaxed);
                std::atomic_thread_fence(std::memory_order_acq_rel);
                const u64 s2 = slot.seq.load(std::memory_order_acquire);
                if (s1 != s2) {
                    continue;
                }
                if (p == page_addr) {
                    return true;
                }
                break;
            }
        }
        return false;
    }

    [[nodiscard]] QueryResult QueryDisjointRead(VAddr addr, u64 size, VAddr fault_page) noexcept {
        if (size == 0 || size > kPageSize || (addr & ~kPageMask) != fault_page ||
            ((addr + size - 1) & ~kPageMask) != fault_page) {
            return QueryResult::NotWatched;
        }
        const size_t s = SetIndex(fault_page);
        if ((active_sets_mask_.load(std::memory_order_acquire) & (u64{1} << s)) == 0) {
            return QueryResult::NotWatched;
        }
        const u64 req_mask = LineMaskForPageSpan(addr & kPageMask, (addr + size - 1) & kPageMask);
        auto& set = sets_[s];
        for (auto& slot : set) {
            u64 p = 0;
            u64 dirty = 0;
            u32 pend = 0;
            for (;;) {
                const u64 s1 = slot.seq.load(std::memory_order_acquire);
                if (s1 & 1ULL) {
                    Common::CpuPause();
                    continue;
                }
                p = slot.page_addr.load(std::memory_order_relaxed);
                dirty = slot.dirty_mask.load(std::memory_order_relaxed);
                pend = slot.pending.load(std::memory_order_relaxed);
                std::atomic_thread_fence(std::memory_order_acq_rel);
                const u64 s2 = slot.seq.load(std::memory_order_acquire);
                if (s1 == s2) {
                    break;
                }
            }
            if (p != fault_page) {
                continue;
            }
            if (pend != 0) {
                return QueryResult::PendingOrBusy;
            }
            if ((dirty & req_mask) != 0) {
                return QueryResult::OverlapsDirty;
            }
            if (slot.disj_streak.load(std::memory_order_relaxed) >= kMaxDisjointStreak) {
                return QueryResult::StreakLimit;
            }
            slot.disj_streak.fetch_add(1, std::memory_order_relaxed);
            return QueryResult::DisjointOk;
        }
        return QueryResult::NotWatched;
    }

    void MarkWatch(VAddr page_addr, u64 dirty_mask, bool is_pending) {
        std::scoped_lock lk{mutex_};
        const size_t s = SetIndex(page_addr);
        auto& set = sets_[s];
        Slot* match = nullptr;
        Slot* empty = nullptr;
        for (auto& slot : set) {
            const u64 p = slot.page_addr.load(std::memory_order_relaxed);
            if (p == page_addr) {
                match = &slot;
                break;
            }
            if (p == 0 && !empty) {
                empty = &slot;
            }
        }
        if (match) {
            BeginWrite(*match);
            const u64 prev_dirty = match->dirty_mask.load(std::memory_order_relaxed);
            match->dirty_mask.store(prev_dirty | dirty_mask, std::memory_order_relaxed);
            match->write_seq.store(std::numeric_limits<u64>::max(), std::memory_order_relaxed);
            if (is_pending) {
                match->pending.store(1, std::memory_order_relaxed);
            }
            match->disj_streak.store(0, std::memory_order_relaxed);
            EndWrite(*match);
            return;
        }
        Slot* target = empty ? empty : &set[evict_cursor_[s]++ & (kWays - 1)];
        const bool was_empty = target->page_addr.load(std::memory_order_relaxed) == 0;
        BeginWrite(*target);
        target->page_addr.store(page_addr, std::memory_order_relaxed);
        target->dirty_mask.store(dirty_mask, std::memory_order_relaxed);
        target->write_seq.store(std::numeric_limits<u64>::max(), std::memory_order_relaxed);
        target->pending.store(is_pending ? 1u : 0u, std::memory_order_relaxed);
        target->disj_streak.store(0, std::memory_order_relaxed);
        EndWrite(*target);
        if (was_empty) {
            if (set_active_cnt_[s]++ == 0) {
                active_sets_mask_.fetch_or(u64{1} << s, std::memory_order_release);
            }
        }
    }

    void SetWriteSeq(VAddr page_addr, u64 write_seq) {
        if ((active_sets_mask_.load(std::memory_order_acquire) & (u64{1} << SetIndex(page_addr))) ==
            0) {
            return;
        }
        std::scoped_lock lk{mutex_};
        for (auto& slot : sets_[SetIndex(page_addr)]) {
            if (slot.page_addr.load(std::memory_order_relaxed) == page_addr) {
                slot.write_seq.store(write_seq, std::memory_order_relaxed);
                return;
            }
        }
    }

    void NoteGpuWrite(VAddr addr, u64 size) {
        const VAddr end_addr = addr + size;
        ForEachMatchedSlot(addr, size, [addr, end_addr](Slot& slot, size_t) {
            const VAddr p = slot.page_addr.load(std::memory_order_relaxed);
            const u64 off0 = std::max(addr, p) - p;
            const u64 off1 = std::min(end_addr, p + kPageSize) - 1 - p;
            const u64 mask = LineMaskForPageSpan(off0, off1);
            BeginWrite(slot);
            const u64 prev = slot.dirty_mask.load(std::memory_order_relaxed);
            slot.dirty_mask.store(prev | mask, std::memory_order_relaxed);
            slot.write_seq.store(std::numeric_limits<u64>::max(), std::memory_order_relaxed);
            slot.disj_streak.store(0, std::memory_order_relaxed);
            EndWrite(slot);
        });
    }

    template <typename GetSeqFn>
    void UpdateWriteSeqRange(VAddr addr, u64 size, GetSeqFn&& get_seq) {
        ForEachMatchedSlot(addr, size, [&get_seq](Slot& slot, size_t) {
            const VAddr p = slot.page_addr.load(std::memory_order_relaxed);
            slot.write_seq.store(get_seq(p), std::memory_order_relaxed);
        });
    }

    void SetPendingRange(VAddr addr, u64 size, bool pending) {
        ForEachMatchedSlot(addr, size, [pending](Slot& slot, size_t) {
            BeginWrite(slot);
            slot.pending.store(pending ? 1u : 0u, std::memory_order_relaxed);
            EndWrite(slot);
        });
    }

    void OnVetoedRange(VAddr addr, u64 size) {
        ForEachMatchedSlot(addr, size, [](Slot& slot, size_t) {
            BeginWrite(slot);
            slot.dirty_mask.store(~u64{0}, std::memory_order_relaxed);
            slot.pending.store(0u, std::memory_order_relaxed);
            slot.disj_streak.store(0u, std::memory_order_relaxed);
            EndWrite(slot);
        });
    }

    void RetireRange(VAddr addr, u64 size) {
        ForEachMatchedSlot(addr, size,
                           [this](Slot& slot, size_t s) { ClearSlotLocked(slot, s); });
    }

    void RetireRangeIfSeq(VAddr addr, u64 size, u64 expected_write_seq) {
        ForEachMatchedSlot(addr, size, [this, expected_write_seq](Slot& slot, size_t s) {
            if (slot.write_seq.load(std::memory_order_relaxed) <= expected_write_seq) {
                ClearSlotLocked(slot, s);
            } else {
                BeginWrite(slot);
                slot.pending.store(0u, std::memory_order_relaxed);
                EndWrite(slot);
            }
        });
    }

private:
    struct alignas(64) Slot {
        std::atomic<u64> seq{0};
        std::atomic<u64> page_addr{0};
        std::atomic<u64> dirty_mask{0};
        std::atomic<u64> write_seq{0};
        std::atomic<u32> pending{0};
        std::atomic<u32> disj_streak{0};
    };

    static void BeginWrite(Slot& slot) noexcept {
        slot.seq.fetch_add(1, std::memory_order_acq_rel);
    }

    static void EndWrite(Slot& slot) noexcept {
        slot.seq.fetch_add(1, std::memory_order_release);
    }

    void ClearSlotLocked(Slot& slot, size_t s) noexcept {
        if (slot.page_addr.load(std::memory_order_relaxed) == 0) {
            return;
        }
        BeginWrite(slot);
        slot.page_addr.store(0, std::memory_order_relaxed);
        slot.dirty_mask.store(0, std::memory_order_relaxed);
        slot.write_seq.store(0, std::memory_order_relaxed);
        slot.pending.store(0, std::memory_order_relaxed);
        slot.disj_streak.store(0, std::memory_order_relaxed);
        EndWrite(slot);
        if (--set_active_cnt_[s] == 0) {
            active_sets_mask_.fetch_and(~(u64{1} << s), std::memory_order_release);
        }
    }

    [[nodiscard]] static u64 ComputeSetTestMask(VAddr first_page, VAddr last_page) noexcept {
        const u64 page_count = ((last_page - first_page) >> 12) + 1;
        if (page_count > 8) {
            return ~u64{0};
        }
        u64 mask = 0;
        for (VAddr p = first_page; p <= last_page; p += kPageSize) {
            mask |= (u64{1} << SetIndex(p));
        }
        return mask;
    }

    template <typename Fn>
    void ForEachMatchedSlot(VAddr addr, u64 size, Fn&& fn) {
        if (size == 0) {
            return;
        }
        const u64 active_mask = active_sets_mask_.load(std::memory_order_acquire);
        if (active_mask == 0) {
            return;
        }
        const VAddr first_page = addr & ~kPageMask;
        const VAddr last_page = (addr + size - 1) & ~kPageMask;
        const u64 test_mask = ComputeSetTestMask(first_page, last_page);
        if ((active_mask & test_mask) == 0) {
            return;
        }
        std::scoped_lock lk{mutex_};
        u64 scan = active_sets_mask_.load(std::memory_order_relaxed) & test_mask;
        while (scan != 0) {
            const size_t s = static_cast<size_t>(std::countr_zero(scan));
            scan &= scan - 1;
            for (auto& slot : sets_[s]) {
                const VAddr p = slot.page_addr.load(std::memory_order_relaxed);
                if (p != 0 && p >= first_page && p <= last_page) {
                    fn(slot, s);
                }
            }
        }
    }

    std::array<std::array<Slot, kWays>, kSets> sets_{};
    std::array<u16, kSets> set_active_cnt_{};
    std::array<u32, kSets> evict_cursor_{};
    std::atomic<u64> active_sets_mask_{0};
    std::mutex mutex_;
};

} // namespace VideoCore
