// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <bit>
#include <numeric>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#endif

#include "common/adaptive_mutex.h"
#include "common/cpu_pause.h"
#include "common/types.h"
#include "core/emulator_settings.h"
#include "video_core/buffer_cache/region_definitions.h"
#include "video_core/page_manager.h"

namespace VideoCore {

#ifdef _WIN32
struct WinSrwLock {
    SRWLOCK inner_ = SRWLOCK_INIT;
    void lock() noexcept {
        AcquireSRWLockExclusive(&inner_);
    }
    bool try_lock() noexcept {
        return TryAcquireSRWLockExclusive(&inner_) != 0;
    }
    void unlock() noexcept {
        ReleaseSRWLockExclusive(&inner_);
    }
};
using LockType = WinSrwLock;
#elif defined(PTHREAD_ADAPTIVE_MUTEX_INITIALIZER_NP)
using LockType = Common::AdaptiveMutex;
#else
using LockType = std::mutex;
#endif

/**
 * The region lock: a bounded spin (tracker_lock_spin_rounds, see that setting for why) in
 * front of the blocking acquire.
 *
 * Counter invariant: every increment sits inside the `rounds != 0` gate and
 * must never be hoisted out of it; gpu_spin_rounds is non-zero on the
 * GpuCommandProcessor thread alone (latched once in Liverpool::Process), and
 * Drain() is called from Rasterizer::OnSubmit on that same thread. The
 * counters are therefore GPU-command-thread confined and need no atomics.
 */
class RegionLock {
public:
    void lock() noexcept {
        const u32 rounds = default_spin_rounds.load(std::memory_order_relaxed);
        if (rounds == 0) {
            inner_.lock();
            return;
        }
        if (inner_.try_lock()) {
            return;
        }
        const bool is_gpu = IsGpuThread();
        if (is_gpu) ++contended_;
        for (u32 r = 0; r < rounds; ++r) {
            for (int p = 0; p < SPINS_PER_ROUND; ++p) {
                Common::CpuPause();
            }
            if (inner_.try_lock()) {
                if (is_gpu) {
                    rounds_used_ += r + 1;
                    ++spun_;
                }
                return;
            }
        }
        if (is_gpu) {
            rounds_used_ += rounds;
            ++blocked_;
        }
        inner_.lock();
    }

    void unlock() {
        inner_.unlock();
    }

    struct Stats {
        u64 contended;
        u64 spun;
        u64 blocked;
        u64 rounds_used;
    };
    static Stats Drain() {
        return Stats{std::exchange(contended_, u64{0}), std::exchange(spun_, u64{0}),
                     std::exchange(blocked_, u64{0}), std::exchange(rounds_used_, u64{0})};
    }

    static void SetGpuThread() noexcept {
#if defined(_WIN32) && defined(__x86_64__)
        uintptr_t teb;
        __asm__("movq %%gs:0x30, %0" : "=r"(teb));
        gpu_thread_token_.store(teb, std::memory_order_relaxed);
#else
        is_gpu_thread = true;
#endif
    }

    static bool IsGpuThread() noexcept {
#if defined(_WIN32) && defined(__x86_64__)
        const uintptr_t tok = gpu_thread_token_.load(std::memory_order_relaxed);
        uintptr_t teb;
        __asm__("movq %%gs:0x30, %0" : "=r"(teb));
        return tok != 0 && teb == tok;
#else
        return is_gpu_thread;
#endif
    }

    static inline std::atomic<u32> default_spin_rounds{32};
    static inline thread_local bool is_gpu_thread{false};

private:
    static constexpr int SPINS_PER_ROUND = 16;

    static inline std::atomic<uintptr_t> gpu_thread_token_{0};

    static inline u64 contended_{};
    static inline u64 spun_{};
    static inline u64 blocked_{};
    static inline u64 rounds_used_{};
    LockType inner_;
};

/**
 * Allows tracking CPU and GPU modification of pages in a contigious virtual address region.
 * Information is stored in bitsets for spacial locality and fast update of single pages.
 */
class RegionManager {
public:
    explicit RegionManager(PageManager* tracker_, VAddr cpu_addr_)
        : tracker{tracker_}, cpu_addr{cpu_addr_},
          readbacks_mode{EmulatorSettings.GetReadbacksMode()},
          readback_offload{EmulatorSettings.IsReadbackOffload()} {
        cpu.Fill(true);
        gpu.Fill(false);
        gpu_read.Fill(false);
    }
    explicit RegionManager() = default;

    void SetCpuAddress(VAddr new_cpu_addr) {
        cpu_addr = new_cpu_addr;
    }

    static constexpr Bounds GetBounds(u64 offset, u64 size) {
        const u64 end_address = offset + size - 1;
        return Bounds{
            .start_word = offset / BYTES_PER_WORD,
            .start_page = (offset) / BYTES_PER_PAGE,
            .end_word = end_address / BYTES_PER_WORD,
            .end_page = (end_address) / BYTES_PER_PAGE,
        };
    }

    static constexpr std::pair<u64, u64> GetMasks(u64 start_page, u64 end_page) {
        const u64 start_mask = ~u64{0} << (start_page & (PAGES_PER_WORD - 1));
        const u64 end_mask = ~u64{0} >> (63 - (end_page & (PAGES_PER_WORD - 1)));
        return std::make_pair(start_mask, end_mask);
    }

    static constexpr void IterateWords(Bounds bounds, auto&& func) {
        const auto [start_word, start_page, end_word, end_page] = bounds;
        const auto [start_mask, end_mask] = GetMasks(start_page, end_page);
        if (start_word == end_word) [[likely]] {
            func(start_word, start_mask & end_mask);
        } else {
            func(start_word, start_mask);
            for (s64 i = start_word + 1; i < end_word; ++i) {
                func(i, ~0ULL);
            }
            func(end_word, end_mask);
        }
    }

    static constexpr void IteratePages(u64 word, auto&& func) {
        u64 offset{};
        while (word != 0) {
            const u64 empty_bits = std::countr_zero(word);
            offset += empty_bits;
            word >>= empty_bits;
            const u64 set_bits = std::countr_one(word);
            func(offset, set_bits);
            word = set_bits < PAGES_PER_WORD ? (word >> set_bits) : 0;
            offset += set_bits;
        }
    }

    template <StateOp cpu_op, StateOp gpu_op, bool locked = true>
    void ChangeRegionState(u64 offset, u64 size) {
        auto bounds = GetBounds(offset, size);
        if (!HasEffect<cpu_op, gpu_op>(bounds)) {
            return;
        }
        bool update_watchers{};
        RegionBits write_prot;
        RegionBits read_prot;
        Bounds watcher_bounds = MIN_BOUNDS;
        if constexpr (locked) {
            mutex.lock();
        }
        IterateWords(bounds, [&](u64 index, u64 mask) {
            update_watchers |= UpdateProtection<cpu_op, gpu_op>(write_prot, read_prot,
                                                                watcher_bounds, index, mask);
        });
        const auto write_op = GetPageOp<Type::CPU>(cpu_op);
        const auto read_op = ResolveGpuPageOp<gpu_op>();
        update_watchers &= write_op != PageOp::None || read_op != PageOp::None;
        if (update_watchers) {
            tracker->UpdatePageWatchersForRegion(cpu_addr, watcher_bounds, write_prot, read_prot,
                                                 write_op, read_op);
        }
        IterateWords(bounds,
                     [&](u64 index, u64 mask) { UpdateState<cpu_op, gpu_op>(index, mask); });
        if constexpr (locked) {
            mutex.unlock();
        }
    }

    /// Marks [offset, offset + size) as GPU-modified and arms targeted CPU read-watch on its
    /// pages even in Relaxed readbacks mode, so pure-CPU reads of copy-to-CPU targets trigger
    /// readback downloads without enabling global Precise tracking.
    void MarkReadWatch(u64 offset, u64 size) {
        if (size == 0 || readbacks_mode == GpuReadbacksMode::Disabled) {
            return;
        }
        if (readbacks_mode == GpuReadbacksMode::Precise) {
            ChangeRegionState<StateOp::Clear, StateOp::Set>(offset, size);
            return;
        }
        const auto bounds = GetBounds(offset, size);
        RegionBits write_prot;
        RegionBits read_prot;
        Bounds watcher_bounds = MIN_BOUNDS;
        bool has_write_prot = false;
        bool has_read_prot = false;

        mutex.lock();
        IterateWords(bounds, [&](u64 index, u64 mask) {
            const u64 w_delta = cpu[index] & mask;
            const u64 r_delta = (~gpu_read[index]) & mask;
            write_prot[index] = w_delta;
            read_prot[index] = r_delta;
            has_write_prot |= (w_delta != 0);
            has_read_prot |= (r_delta != 0);
            const u64 prot_word = w_delta | r_delta;
            if (prot_word) {
                ExtendBounds(watcher_bounds, index, prot_word);
            }
            // Update state under mutex before arming PROT_NONE so concurrent lock-free
            // IsRegionGpuModified checks after a read fault observe gpu == 1.
            if (w_delta) {
                std::atomic_ref<u64>(cpu[index]).store(cpu[index] & ~w_delta,
                                                       std::memory_order_release);
                UpdateSummaries(cpu, index);
            }
            gpu[index] |= mask;
            ++gpu_write_seq[index];
            UpdateSummaries(gpu, index);
            if (r_delta) {
                gpu_read[index] |= r_delta;
                UpdateSummaries(gpu_read, index);
            }
        });

        const PageOp write_op = has_write_prot ? PageOp::Track : PageOp::None;
        const PageOp read_op = has_read_prot ? PageOp::Track : PageOp::None;
        if (write_op != PageOp::None || read_op != PageOp::None) {
            tracker->UpdatePageWatchersForRegion(cpu_addr, watcher_bounds, write_prot, read_prot,
                                                 write_op, read_op);
        }
        mutex.unlock();
    }

    template <Type type, StateOp cpu_op, StateOp gpu_op, bool locked = true>
    void ForEachModifiedRange(u64 offset, s64 size, auto&& func) {
        auto bounds = GetBounds(offset, size);
        if (!HasEffect<cpu_op, gpu_op, type>(bounds)) {
            return;
        }
        auto& state = GetRegionBits<type>();
        bool update_watchers{};
        RegionBits write_prot;
        RegionBits read_prot;
        u64 start_page{};
        u64 end_page{};
        Bounds watcher_bounds = MIN_BOUNDS;
        if constexpr (locked) {
            mutex.lock();
        }
        IterateWords(bounds, [&](u64 index, u64 mask) {
            const u64 base_page = index * PAGES_PER_WORD;
            const u64 word = state[index] & mask;
            update_watchers |= UpdateProtection<cpu_op, gpu_op>(write_prot, read_prot,
                                                                watcher_bounds, index, mask);
            IteratePages(word, [&](u64 pages_offset, u64 pages_size) {
                if (end_page == base_page + pages_offset) {
                    end_page += pages_size;
                    return;
                }
                if (end_page) {
                    func(cpu_addr + start_page * BYTES_PER_PAGE,
                         (end_page - start_page) * BYTES_PER_PAGE);
                }
                start_page = base_page + pages_offset;
                end_page = start_page + pages_size;
            });
        });
        if (end_page) {
            func(cpu_addr + start_page * BYTES_PER_PAGE, (end_page - start_page) * BYTES_PER_PAGE);
        }
        const auto write_op = GetPageOp<Type::CPU>(cpu_op);
        const auto read_op = ResolveGpuPageOp<gpu_op>();
        update_watchers &= write_op != PageOp::None || read_op != PageOp::None;
        if (update_watchers) {
            tracker->UpdatePageWatchersForRegion(cpu_addr, watcher_bounds, write_prot, read_prot,
                                                 write_op, read_op);
        }
        IterateWords(bounds,
                     [&](u64 index, u64 mask) { UpdateState<cpu_op, gpu_op>(index, mask); });
        if constexpr (locked) {
            mutex.unlock();
        }
    }

    template <Type type>
    bool IsRegionModified(u64 offset, u64 size) noexcept {
        const auto& state = GetRegionBits<type>();
        if (state.set_summary == 0) [[likely]] {
            return false;
        }
        const auto [start_word, start_page, end_word, end_page] = GetBounds(offset, size);
        const auto [start_mask, end_mask] = GetMasks(start_page, end_page);
        if (start_word == end_word) [[likely]] {
            return state[start_word] & (start_mask & end_mask);
        }
        if (state[start_word] & start_mask) {
            return true;
        }
        if (end_word > start_word + 1) {
            const u64 interior_mask = (u64{1} << end_word) - (u64{2} << start_word);
            if (state.set_summary & interior_mask) {
                return true;
            }
        }
        return state[end_word] & end_mask;
    }

    template <Type type>
    bool IsRegionFullyModified(u64 offset, u64 size) noexcept {
        const auto& state = GetRegionBits<type>();
        if (state.clear_summary == 0) {
            return true;
        }
        const auto [start_word, start_page, end_word, end_page] = GetBounds(offset, size);
        const auto [start_mask, end_mask] = GetMasks(start_page, end_page);
        if (start_word == end_word) [[likely]] {
            const u64 mask = start_mask & end_mask;
            return (state[start_word] & mask) == mask;
        }
        if ((state[start_word] & start_mask) != start_mask) {
            return false;
        }
        if (end_word > start_word + 1) {
            const u64 interior_mask = (u64{1} << end_word) - (u64{2} << start_word);
            if (state.clear_summary & interior_mask) {
                return false;
            }
        }
        return (state[end_word] & end_mask) == end_mask;
    }

    [[nodiscard]] bool IsRegionCpuModifiedLockFree(u64 offset, u64 size) noexcept {
        const auto [start_word, start_page, end_word, end_page] = GetBounds(offset, size);
        const auto [start_mask, end_mask] = GetMasks(start_page, end_page);
        if (start_word == end_word) [[likely]] {
            const u64 w = std::atomic_ref<u64>(cpu[start_word]).load(std::memory_order_acquire);
            return (w & (start_mask & end_mask)) != 0;
        }
        if ((std::atomic_ref<u64>(cpu[start_word]).load(std::memory_order_acquire) & start_mask) !=
            0) {
            return true;
        }
        for (u64 i = start_word + 1; i < end_word; ++i) {
            if (std::atomic_ref<u64>(cpu[i]).load(std::memory_order_acquire) != 0) {
                return true;
            }
        }
        return (std::atomic_ref<u64>(cpu[end_word]).load(std::memory_order_acquire) & end_mask) !=
               0;
    }

    /// Sums the GPU write sequences of the words covering a range. Each sequence only grows, so
    /// the sum changes whenever a GPU write is marked in the range.
    u64 GpuWriteSeq(u64 offset, u64 size) const noexcept {
        const auto bounds = GetBounds(offset, size);
        return std::accumulate(gpu_write_seq.begin() + bounds.start_word,
                               gpu_write_seq.begin() + bounds.end_word + 1, u64{0});
    }

    void Lock(const Bounds& bounds) noexcept {
        mutex.lock();
    }

    void Unlock(const Bounds& bounds) noexcept {
        mutex.unlock();
    }

    void ExtendWriteFault(u64 offset, u64 size) {
        const auto bounds = GetBounds(offset, size);
        const auto [start_word, start_page, end_word, end_page] = bounds;
        const auto [start_mask, end_mask] = GetMasks(start_page, end_page);

        RegionBits write_prot;
        write_prot.Fill(false);
        RegionBits read_prot;
        read_prot.Fill(false);
        Bounds watcher_bounds = MIN_BOUNDS;
        bool update_watchers = false;

        mutex.lock();
        for (u64 i = start_word; i <= end_word; ++i) {
            u64 mask = ~0ULL;
            if (i == start_word) mask &= start_mask;
            if (i == end_word) mask &= end_mask;

            const u64 target = (~cpu[i]) & (~gpu[i]) & mask;
            if (!target) continue;

            write_prot[i] = target;
            ExtendBounds(watcher_bounds, i, target);
            update_watchers = true;

            const u64 next_cpu =
                std::atomic_ref<u64>(cpu[i]).load(std::memory_order_relaxed) | target;
            std::atomic_ref<u64>(cpu[i]).store(next_cpu, std::memory_order_release);
            UpdateSummaries(cpu, i);
        }

        if (update_watchers) {
            tracker->UpdatePageWatchersForRegion(cpu_addr, watcher_bounds, write_prot, read_prot,
                                                 PageOp::Untrack, PageOp::None);
        }
        mutex.unlock();
    }

private:
    static constexpr void ExtendBounds(Bounds& bounds, u64 index, u64 prot_word) noexcept {
        if (index <= bounds.start_word) {
            bounds.start_word = index;
            bounds.start_page = std::countr_zero(prot_word);
        }
        if (index >= bounds.end_word) {
            bounds.end_word = index;
            bounds.end_page = PAGES_PER_WORD - std::countl_zero(prot_word) - 1;
        }
    }

    static constexpr void UpdateSummaries(RegionBits& bits, u64 index) noexcept {
        const u64 summary_bit = u64{1} << index;
        bits.set_summary =
            bits[index] ? (bits.set_summary | summary_bit) : (bits.set_summary & ~summary_bit);
        bits.clear_summary = bits[index] != ~u64{0} ? (bits.clear_summary | summary_bit)
                                                    : (bits.clear_summary & ~summary_bit);
    }

    template <StateOp gpu_op>
    constexpr PageOp ResolveGpuPageOp() const noexcept {
        if (readbacks_mode == GpuReadbacksMode::Precise) {
            return GetPageOp<Type::GPU>(gpu_op);
        }
        if constexpr (gpu_op == StateOp::Clear) {
            if (readbacks_mode == GpuReadbacksMode::Relaxed && gpu_read.set_summary != 0) {
                return PageOp::Untrack;
            }
        }
        return PageOp::None;
    }

    template <StateOp op>
    constexpr static u64 Apply(u64 word, u64 mask) {
        if constexpr (op == StateOp::Clear) {
            return word &= ~mask;
        } else if constexpr (op == StateOp::Set) {
            return word |= mask;
        } else {
            static_assert(false);
        }
    }

    template <StateOp cpu_op, StateOp gpu_op>
    constexpr bool UpdateProtection(RegionBits& write_prot, RegionBits& read_prot, Bounds& bounds,
                                    u64 index, u64 mask) {
        u64 prot_word = 0;
        if constexpr (cpu_op != StateOp::None) {
            const u64 prev = cpu[index];
            const u64 next = Apply<cpu_op>(prev, mask);
            write_prot[index] = (next ^ prev) & mask;
            prot_word |= write_prot[index];
        }
        if constexpr (gpu_op != StateOp::None) {
            if (readbacks_mode == GpuReadbacksMode::Precise) {
                const u64 prev = gpu[index];
                const u64 next = Apply<gpu_op>(prev, mask);
                read_prot[index] = (next ^ prev) & mask;
                prot_word |= read_prot[index];
            } else if constexpr (gpu_op == StateOp::Clear) {
                const u64 clear_rw = gpu_read[index] & mask;
                read_prot[index] = clear_rw;
                prot_word |= clear_rw;
            } else {
                read_prot[index] = 0;
            }
        }
        if (prot_word) {
            ExtendBounds(bounds, index, prot_word);
            return true;
        }
        return false;
    }

    template <StateOp cpu_op, StateOp gpu_op>
    constexpr void UpdateState(u64 index, u64 mask) {
        if constexpr (cpu_op != StateOp::None) {
            std::atomic_ref<u64>(cpu[index]).store(Apply<cpu_op>(cpu[index], mask),
                                                   std::memory_order_release);
            UpdateSummaries(cpu, index);
        }
        if constexpr (gpu_op != StateOp::None) {
            gpu[index] = Apply<gpu_op>(gpu[index], mask);
            if constexpr (gpu_op == StateOp::Set) {
                ++gpu_write_seq[index];
            }
            UpdateSummaries(gpu, index);
            if constexpr (gpu_op == StateOp::Clear) {
                if (gpu_read[index] & mask) {
                    gpu_read[index] &= ~mask;
                    UpdateSummaries(gpu_read, index);
                }
            }
        }
    }

    template <StateOp cpu_op, StateOp gpu_op, Type iter_type = Type::None>
    constexpr bool HasEffect(const Bounds& bounds) const noexcept {
        const auto [start_mask, end_mask] = GetMasks(bounds.start_page, bounds.end_page);
        const u64 interior_mask = (u64{1} << bounds.end_word) - (u64{2} << bounds.start_word);

        const auto any_set = [&](const RegionBits& state) -> bool {
            if (bounds.start_word == bounds.end_word) {
                const u64 mask = start_mask & end_mask;
                return state[bounds.start_word] & mask;
            }
            return (state[bounds.start_word] & start_mask) || (state[bounds.end_word] & end_mask) ||
                   (state.set_summary & interior_mask);
        };

        const auto any_clear = [&](const RegionBits& state) -> bool {
            if (bounds.start_word == bounds.end_word) {
                const u64 mask = start_mask & end_mask;
                return (state[bounds.start_word] & mask) != mask;
            }
            return (state[bounds.start_word] & start_mask) != start_mask ||
                   (state[bounds.end_word] & end_mask) != end_mask ||
                   (state.clear_summary & interior_mask);
        };

        if constexpr (iter_type == Type::CPU) {
            if (any_set(cpu)) {
                return true;
            }
        } else if constexpr (cpu_op == StateOp::Set) {
            if (any_clear(cpu)) {
                return true;
            }
        } else if constexpr (cpu_op == StateOp::Clear) {
            if (any_set(cpu)) {
                return true;
            }
        }

        if constexpr (iter_type == Type::GPU) {
            return any_set(gpu);
        } else if constexpr (gpu_op == StateOp::Set) {
            // With readback_offload a mark of pages already GPU modified still advances
            // gpu_write_seq, so it is never skipped.
            return readback_offload || any_clear(gpu);
        } else if constexpr (gpu_op == StateOp::Clear) {
            return any_set(gpu) || (gpu_read.set_summary != 0 && any_set(gpu_read));
        } else {
            return false;
        }
    }

    template <Type type>
        requires(std::popcount(std::to_underlying(type)) == 1)
    constexpr PageOp GetPageOp(StateOp state_op) const noexcept {
        if constexpr (type == Type::CPU) {
            if (state_op == StateOp::Set) {
                return PageOp::Untrack;
            } else if (state_op == StateOp::Clear) {
                return PageOp::Track;
            }
        } else if (type == Type::GPU && readbacks_mode == GpuReadbacksMode::Precise) {
            if (state_op == StateOp::Set) {
                return PageOp::Track;
            } else if (state_op == StateOp::Clear) {
                return PageOp::Untrack;
            }
        }
        return PageOp::None;
    }

    template <Type type>
        requires(std::popcount(std::to_underlying(type)) == 1)
    RegionBits& GetRegionBits() noexcept {
        if constexpr (type == Type::CPU) {
            return cpu;
        } else if constexpr (type == Type::GPU) {
            return gpu;
        }
    }

    PageManager* tracker;
    VAddr cpu_addr{};
    u32 readbacks_mode;
    bool readback_offload{};
    RegionBits gpu;
    RegionBits gpu_read;
    RegionBits cpu;
    /// Advanced by every GPU mark of a word, including marks of pages already GPU modified.
    std::array<u64, NUM_REGION_WORDS> gpu_write_seq{};
    RegionLock mutex;
};

} // namespace VideoCore
