// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <boost/container/small_vector.hpp>

#include "common/enum.h"
#include "common/interval_set.h"
#include "common/types.h"
#include "common/unique_function.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/fault_manager.h"
#include "video_core/buffer_cache/range_set.h"
#include "video_core/buffer_cache/subpage_watch.h"
#include "video_core/renderer_vulkan/vk_semaphore.h"
#include "video_core/texture_cache/image.h"

namespace AmdGpu {
struct Liverpool;
}

namespace Core {
class MemoryManager;
}

namespace Vulkan {
class CommandPool;
class GraphicsPipeline;
struct SubmitInfo;
class Runtime;
class StagingBufferPool;
struct StagingBufferRef;
} // namespace Vulkan

namespace VideoCore {

class TextureCache;
class MemoryTracker;
class PageManager;
struct CpFrameProfile;

enum class ObtainBufferFlags {
    None = 0,
    IsWritten = 1 << 0,
    IsTexelBuffer = 1 << 1,
    IgnoreStreamBuffer = 1 << 2,
    InvalidateTextureCache = 1 << 3,
    ReadbackWatch = 1 << 4,
};
DECLARE_ENUM_FLAG_OPERATORS(ObtainBufferFlags)

class BufferCache {
    static constexpr u64 ADDRESS_SPACE_BITS = 40;
    static constexpr u64 ARENA_PAGE_BITS = 32;
    static constexpr u64 ARENA_PAGE_SIZE = u64{1} << ARENA_PAGE_BITS;
    static constexpr u64 NUM_ARENA_PAGES = u64{1} << (ADDRESS_SPACE_BITS - ARENA_PAGE_BITS);
    static constexpr u64 MIN_BLOCK_SIZE = 16_KB;
    static constexpr u64 DEFAULT_STREAM_THRESHOLD = 16_KB;

public:
    explicit BufferCache(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
                         Vulkan::Runtime& runtime, AmdGpu::Liverpool* liverpool,
                         TextureCache& texture_cache, PageManager& tracker);
    ~BufferCache();

    /// Returns a pointer to GDS device local buffer.
    [[nodiscard]] const Buffer* GetGdsBuffer() const noexcept {
        return &gds_buffer;
    }

    [[nodiscard]] const Buffer* GetNullIndexBuffer() const noexcept {
        return null_index_buffer.get();
    }

    /// Retrieves the device local DBA page table buffer.
    [[nodiscard]] Buffer* GetBdaPageTableBuffer() noexcept {
        return bda_pagetable_buffer.get();
    }

    /// Retrieves the fault buffer.
    [[nodiscard]] Buffer* GetFaultBuffer() noexcept {
        return fault_manager->GetFaultBuffer();
    }

    /// Retrieves the stream buffer.
    [[nodiscard]] StreamBuffer& GetStreamBuffer() noexcept {
        return stream_buffer;
    }

    [[nodiscard]] u64 GetStreamThreshold() const noexcept {
        return stream_threshold;
    }

    struct CacheCommandSink {
        void* ctx{};
        bool (*on_thread)(void* ctx){};
        void (*send_sync)(void* ctx, Common::UniqueFunction<void> fn){};
        void (*send_async)(void* ctx, Common::UniqueFunction<void> fn){};
    };

    void SetCacheCommandSink(CacheCommandSink sink) noexcept {
        cache_cmd_sink_ = sink;
    }

private:
    CacheCommandSink cache_cmd_sink_{};
    bool OnCacheThread() const noexcept;
    void SendCacheCommandSync(Common::UniqueFunction<void> fn) const;
    void SendCacheCommandAsync(Common::UniqueFunction<void> fn) const;

public:

    /// Returns minimum granularity of a sparse memory bind.
    u32 GetSparsePageShift() const noexcept {
        return block_shift;
    }

    void TickFrame();

    /// Invalidates any buffer in the logical page range.
    void InvalidateMemory(VAddr device_addr, u64 size, bool assume_locks = false);

    /// Extends a write fault by unprotecting non-GPU-modified pages across a window
    void ExtendWriteFault(VAddr device_addr);

    /// Unmark a region as modified from the GPU.
    void UnmarkRegionAsGpuModified(VAddr device_addr, u64 size, bool is_write = false);

    /// Drop GPU modified tracking on an unmapped region without downloading it.
    void DropGpuModified(VAddr device_addr, u64 size);

    /// Flushes any GPU modified buffer in the logical page range back to CPU memory.
    void ReadMemory(VAddr device_addr, u64 size, bool is_write = false, bool async = false,
                    bool assume_locks = false);

    /// Flushes GPU modified ranges of the uncovered part of the edge pages of an image.
    void ReadEdgeImagePages(const Image& image);

    /// Finds a buffer for the specified region.
    [[nodiscard]] std::pair<const Buffer*, u64> ObtainBuffer(
        VAddr device_addr, u32 size, ObtainBufferFlags flags = ObtainBufferFlags::None);

    /// Variant of ObtainBuffer that consumes a pre-resolved backing pointer for stream copies.
    [[nodiscard]] std::pair<const Buffer*, u64> ObtainBufferResolved(
        VAddr device_addr, u32 size, const void* resolved_backing,
        ObtainBufferFlags flags = ObtainBufferFlags::None, bool* out_fast_clean = nullptr);

    /// Attempts to obtain a buffer without modifying the cache contents.
    [[nodiscard]] std::pair<const Buffer*, u64> ObtainBufferForImage(VAddr device_addr, u32 size);

    /// Return true when a region is modified from the CPU
    [[nodiscard]] bool IsRegionCpuModified(VAddr addr, size_t size);

    /// Return true when a region is modified from the GPU
    [[nodiscard]] bool IsRegionGpuModified(VAddr addr, size_t size);

    /// Return true only when every page in `[addr, addr + size)` is modified from the GPU
    [[nodiscard]] bool IsRegionFullyGpuModified(VAddr addr, u64 size) noexcept;

    /// True when no page in `[addr, addr + size)` has a pending CPU upload.
    [[nodiscard]] bool IsUploadClean(VAddr addr, u64 size) noexcept;

    /// Thread-safe variant of `IsUploadClean` safe to call concurrently from CP-Front.
    [[nodiscard]] bool IsUploadCleanLockFree(VAddr addr, u64 size) noexcept;

    /// Lock-free query of clean bucket mutation epoch for `[addr, addr + size)`.
    [[nodiscard]] u64 QueryCleanEpochPublic(VAddr addr, u64 size) const noexcept {
        return QueryCleanEpoch(addr, size);
    }

    /// Returns global clean and texel alias epochs used by `ObtainBufferImpl`'s fast path.
    [[nodiscard]] std::pair<u64, u32> ReadCleanFastEpochs() const noexcept;

    /// Invalidates any cached large `0xc52f5136` slice copies overlapping `[addr, addr + size)`.
    /// Must only be called on the command-recording thread.
    void InvalidateC52fDedupRange(VAddr addr, u64 size) noexcept;

    /// Returns true if a large non-overlapping `0xc52f5136` linear copy `(src -> dst, size)`
    /// matches a previously executed copy whose source and destination have not been mutated.
    /// Must only be called on the command-recording thread.
    [[nodiscard]] bool TrySkipC52fDedup(VAddr src, VAddr dst, u64 size, bool verify_hash = false,
                                        u8* out_miss = nullptr,
                                        bool* out_hash_checked = nullptr) noexcept;

    /// Records a completed large non-overlapping `0xc52f5136` linear copy `(src -> dst, size)`
    /// for subsequent redundancy skipping. Must only be called on the command-recording thread.
    void RecordC52fDedup(VAddr src, VAddr dst, u64 size, bool compute_hash = false) noexcept;

    /// Mark region as modified from the GPU
    void MarkRegionAsGpuModified(VAddr addr, size_t size);

    static constexpr u64 kReadbackWatchMaxBytes = 64_KB;

    /// Synchronizes all buffers needed for DMA.
    void SynchronizeDmaBuffers();

    /// Commits pending sparse buffer memory binds. Must be called before every scheduler submit.
    void SubmitPendingArenaBinds(Vulkan::SubmitInfo& info);

    /// residency_bitmap and clean_sync_peek telemetry, reset on read.
    struct FastPathStats {
        u64 resident_checks;
        u64 resident_hits;
        u64 sync_peeks;
        u64 sync_clean;
    };
    FastPathStats DrainFastPathStats() {
        return std::exchange(fast_stats, {});
    }
    struct VramStats {
        u64 sparse_bytes{};
        u64 sparse_host_bytes{};
        u64 sparse_allocs{};
        u64 stream_bytes{};
        u64 bda_bytes{};
        u64 fault_bytes{};
        u64 async_rb_bytes{};
    };
    [[nodiscard]] VramStats GetVramStats() const noexcept {
        return VramStats{
            .sparse_bytes = sparse_resident_bytes_,
            .sparse_host_bytes = sparse_host_bytes_,
            .sparse_allocs = sparse_alloc_count_,
            .stream_bytes = stream_buffer.SizeBytes(),
            .bda_bytes = bda_pagetable_buffer ? bda_pagetable_buffer->SizeBytes() : 0,
            .fault_bytes = fault_manager ? fault_manager->GetFaultBuffer()->SizeBytes() : 0,
            .async_rb_bytes = async_rb_staging_ ? async_rb_staging_->SizeBytes() : 0,
        };
    }

    void BumpMegaSyncEpoch() noexcept {
        mega_sync_epoch_.fetch_add(1, std::memory_order_release);
    }

    [[nodiscard]] const FastPathStats& PeekFastPathStats() const noexcept {
        return fast_stats;
    }
    void SetObtainProfile(CpFrameProfile* prof) noexcept {
        obtain_prof_ = prof;
    }
    void SetWriteSourceDebug(u8 kind, u64 hash) noexcept {
        cur_write_kind_ = kind;
        cur_write_hash_ = hash;
    }
    /// Performs an HLE CPU write directly to backing memory when destination pages are CPU-owned.
    bool TryHleCpuWrite(VAddr dst_addr, const void* src_ptr, u64 size);
    bool ConsumePendingReadbackWatchFlush() noexcept {
        return std::exchange(pending_readback_watch_flush_, false);
    }
    [[nodiscard]] std::pair<VAddr, u64> PeekReadbackWatchTarget() const noexcept {
        return {last_rbw_addr_, last_rbw_size_};
    }
    [[nodiscard]] bool IsReadbackSubpageEnabled() const noexcept {
        return readback_subpage_enabled_;
    }
    [[nodiscard]] bool HasSubpageWatch(VAddr page_addr) const noexcept {
        return subpage_watch_.HasPage(page_addr);
    }
    [[nodiscard]] SubpageWatchTable::QueryResult QuerySubpageDisjointRead(
        VAddr addr, u64 size, VAddr fault_page) noexcept {
        return subpage_watch_.QueryDisjointRead(addr, size, fault_page);
    }

private:
    struct ArenaBinds {
        const Buffer* arena;
        boost::container::small_vector<vk::SparseMemoryBind, 32> binds;
    };

    ArenaBinds* BindsForArena(const Buffer* arena) {
        auto it = std::ranges::find(pending_binds, arena, &ArenaBinds::arena);
        if (it != pending_binds.end()) {
            return std::addressof(*it);
        }
        return &pending_binds.emplace_back(arena);
    }

    const Buffer* GetArena(u64 first_block, u64 last_block);

    void EnsureResident(const Buffer* arena, u64 first_block, u64 last_block);

    /// True when every block in [first_block, last_block] has its residency bit set.
    bool AllResident(u64 first_block, u64 last_block) const;

    void DownloadMemory(const Buffer* arena, VAddr device_addr, u64 size, bool is_write,
                        bool async);

    struct Readback;
    using DownloadCopies = boost::container::small_vector<vk::BufferCopy, 1>;

    /// Moves the GPU modified ranges of a span out of gpu_modified_ranges into copies from the
    /// arena, packed from offset 0. Returns the packed size.
    u64 CollectDownloads(const Buffer* arena, VAddr device_addr, u64 size, DownloadCopies& copies);

    /// Downloads a request inside one readback window while the GPU thread keeps running.
    /// Returns false when the request has to take the synchronous download.
    bool OffloadReadback(VAddr device_addr, u64 size, bool is_write);

    /// Records and submits the download of a readback window. Runs on the GPU thread.
    void RecordReadback(Readback& job);

    /// Snapshots per-256KB-word GPU write sequences when a readback spans multiple tracker words.
    void CaptureWatchWordSeqs(Readback& job, u64 win_size) noexcept;

    /// Writes a signaled readback to guest memory and unmarks its window if no GPU write was
    /// marked in it since the copy. Returns true if the window was unmarked.
    bool FinishReadback(const Readback& job);

    /// True when a list of readback windows overlaps [addr, addr + size). Requires readback_mutex.
    bool IsWindowListPending(const std::vector<VAddr>& windows, VAddr addr, u64 size) const;

    /// True when a pending readback window overlaps the range. Requires readback_mutex.
    bool IsReadbackPending(VAddr addr, u64 size) const;

    /// Merges the vetoed readback ranges back into gpu_modified_ranges. Requires readback_mutex.
    void MergeReadbackReturns();

    [[nodiscard]] bool HasPendingBindFor(const Buffer* arena) const noexcept;
    void SubmitAsyncCopyJob(Readback& job);
    void RecordGpuWriteTick(VAddr addr, u64 size, u64 tick) noexcept;
    [[nodiscard]] u64 QueryMaxGpuWriteTick(VAddr addr, u64 size) const noexcept;
    void FenceAsyncReadbacksForGpuWrite(VAddr addr, u64 size);
    void NoteGpuBufferWrite(VAddr addr, u64 size);
    void ArmSubpageReadWatch(VAddr device_addr, u64 size);

    struct GpuWriteSourceInfo {
        u64 hash{0};
        u64 addr{0};
        u64 size{0};
        u64 tick{0};
        u8 kind{0};
    };
    [[nodiscard]] GpuWriteSourceInfo QueryLatestWriteSource(VAddr addr, u64 size) const noexcept;

    bool SynchronizeMemory(const Buffer* arena, VAddr device_addr, u32 size, bool is_written,
                           bool is_texel_buffer, u64* uploaded_bytes = nullptr);

    bool SynchronizeMemoryFromImage(const Buffer* arena, VAddr device_addr, u32 size);

    /// Streams a read-only range through the copy lane. Returns the stream buffer offset, or
    /// nullopt when the range must be copied inline.
    std::optional<u64> StreamViaLane(VAddr device_addr, u32 size);

    std::pair<const Buffer*, u64> ObtainBufferImpl(VAddr device_addr, u32 size,
                                                   const void* resolved_backing,
                                                   ObtainBufferFlags flags,
                                                   bool* out_fast_clean = nullptr);

    struct CleanArenaEntry {
        VAddr addr{0};
        u64 epoch{0};
        const Buffer* arena{nullptr};
        u64 offset{0};
        u32 size{0};
        u32 texel_epoch{0};
        u32 fast_gen{0};
    };
    static constexpr size_t kCleanEpochShift = 18; // 256 KB granularity (matches RC_FAULT_WINDOW)
    static constexpr size_t kCleanEpochBuckets = 8192; // 2 GB wrap period
    static constexpr size_t kCleanMemoMaxBuckets = 32; // memoize fine ranges up to 8 MB
    static constexpr size_t kCleanSuperShift = 25;     // 32 MB granularity for large V# pools
    static constexpr size_t kCleanSuperBuckets = 1024; // 32 GB wrap period
    static constexpr size_t kCleanSuperMaxBuckets = 129; // covers all u32 sizes up to 4 GB
    static constexpr size_t kCleanArenaSets = 4096;
    static constexpr size_t kCleanArenaWays = 4;

    struct GpuCleanEntry {
        VAddr addr{0};
        u32 size{0};
        u32 epoch{0};
        u64 mod_global{0}; // 0 when caching clean (modified==false); global clean epoch when modified==true
    };
    static constexpr size_t kGpuCleanShift = 18; // 256 KB buckets
    static constexpr size_t kGpuCleanBuckets = 4096;
    static constexpr size_t kGpuCleanMemoSets = 1024;
    static constexpr size_t kGpuCleanMemoWays = 4;
    struct GpuCleanBucket {
        u32 epoch{1};
    };
    std::array<GpuCleanEntry, kGpuCleanMemoSets * kGpuCleanMemoWays> gpu_clean_memo_{};
    u8 gpu_clean_rr_[kGpuCleanMemoSets]{};
    std::array<GpuCleanBucket, kGpuCleanBuckets> gpu_clean_buckets_{};
    u32 gpu_clean_multi_epoch_{1};

    void InvalidateAllGpuCleanMemo() noexcept {
        for (auto& entry : gpu_clean_memo_) {
            entry.epoch = 0;
        }
        for (auto& bucket : gpu_clean_buckets_) {
            bucket.epoch = 1;
        }
        gpu_clean_multi_epoch_ = 1;
    }

    void BumpGpuCleanEpoch(VAddr addr, u64 size) noexcept {
        if (size == 0) {
            return;
        }
        const u32 next_multi = (gpu_clean_multi_epoch_ + 1u) & 0x7FFF'FFFFu;
        if (next_multi == 0) [[unlikely]] {
            InvalidateAllGpuCleanMemo();
            return;
        }
        gpu_clean_multi_epoch_ = next_multi;
        const u64 b0 = addr >> kGpuCleanShift;
        const u64 b1 = (addr + size - 1) >> kGpuCleanShift;
        const size_t n = std::min<u64>(b1 - b0 + 1, kGpuCleanBuckets);
        for (size_t i = 0; i < n; ++i) {
            auto& bucket = gpu_clean_buckets_[(b0 + i) & (kGpuCleanBuckets - 1)];
            const u32 next = (bucket.epoch + 1u) & 0x7FFF'FFFFu;
            if (next == 0) [[unlikely]] {
                InvalidateAllGpuCleanMemo();
                return;
            }
            bucket.epoch = next;
        }
    }
    struct CleanEpochBucket {
        // Low 16 bits hold active_writers; high 48 bits hold the mutation epoch.
        std::atomic<u64> state{u64{2} << 16};
    };
    struct CleanEpochState {
        std::array<CleanEpochBucket, kCleanEpochBuckets> fine{};
        std::array<CleanEpochBucket, kCleanSuperBuckets> super{};
        std::atomic<u64> global_state{u64{2} << 16};
    };
    std::array<CleanArenaEntry, kCleanArenaSets * kCleanArenaWays> clean_arena_memo_{};
    u8 clean_arena_rr_[kCleanArenaSets]{};
    u64 clean_fast_global_{0};
    u32 clean_fast_texel_{0};
    u32 clean_fast_gen_{1};
    CleanEpochState clean_epochs_{};

    static constexpr size_t CleanBucketIndex(VAddr addr) noexcept {
        return (addr >> kCleanEpochShift) & (kCleanEpochBuckets - 1);
    }

    u64 ReadCleanGlobalEpoch() const noexcept {
        const u64 gs = clean_epochs_.global_state.load(std::memory_order_acquire);
        return (gs & 0xFFFFULL) == 0 ? (gs >> 16) : 0;
    }

    static u64 ReadBucketSpanEpoch(const CleanEpochBucket* buckets, size_t num_buckets, u64 b0,
                                   size_t nb) noexcept {
        const size_t mask = num_buckets - 1;
        if (nb == 1) [[likely]] {
            const u64 s = buckets[b0 & mask].state.load(std::memory_order_acquire);
            return (s & 0xFFFFULL) == 0 ? (s >> 16) : 0;
        }
        u64 sum = 0;
        for (size_t i = 0; i < nb; ++i) {
            const u64 s = buckets[(b0 + i) & mask].state.load(std::memory_order_acquire);
            if ((s & 0xFFFFULL) != 0) {
                return 0;
            }
            sum += (s >> 16);
        }
        for (size_t i = 0; i < nb; ++i) {
            if ((buckets[(b0 + i) & mask].state.load(std::memory_order_acquire) & 0xFFFFULL) != 0) {
                return 0;
            }
        }
        return sum;
    }

    u64 ReadCleanBucketEpoch(u64 b0, size_t nb, bool use_super) const noexcept {
        return use_super ? ReadBucketSpanEpoch(clean_epochs_.super.data(), kCleanSuperBuckets, b0, nb)
                         : ReadBucketSpanEpoch(clean_epochs_.fine.data(), kCleanEpochBuckets, b0, nb);
    }

    [[nodiscard]] u64 QueryCleanEpoch(VAddr addr, u64 size) const noexcept {
        if (size == 0) {
            return 0;
        }
        const u64 f0 = addr >> kCleanEpochShift;
        const u64 f1 = (addr + size - 1) >> kCleanEpochShift;
        if (f1 - f0 + 1 <= kCleanMemoMaxBuckets) {
            return ReadCleanBucketEpoch(f0, static_cast<size_t>(f1 - f0 + 1), false);
        }
        const u64 s0 = addr >> kCleanSuperShift;
        const u64 s1 = (addr + size - 1) >> kCleanSuperShift;
        if (s1 - s0 + 1 <= kCleanSuperMaxBuckets) {
            return ReadCleanBucketEpoch(s0, static_cast<size_t>(s1 - s0 + 1), true);
        }
        return 0;
    }

    struct C52fDedupEntry {
        VAddr dst{0};
        VAddr dst_end{0};
        VAddr src{0};
        VAddr src_end{0};
        u64 src_clean_epoch{0};
        u64 dst_clean_epoch{0};
        u64 src_hash{0};
        u32 last_used_seq{0};
        bool has_src_hash{false};
        bool valid{false};
    };
    static constexpr size_t kC52fDedupSets = 64;
    static constexpr size_t kC52fDedupWays = 4;
    std::array<C52fDedupEntry, kC52fDedupSets * kC52fDedupWays> c52f_dedup_entries_{};
    u64 c52f_dedup_bloom_{0};
    u32 c52f_dedup_active_{0};
    u32 c52f_dedup_seq_{0};

    void EvictC52fDedupEntry(C52fDedupEntry& e) noexcept {
        if (e.valid) {
            e.valid = false;
            --c52f_dedup_active_;
            RebuildC52fBloom();
        }
    }

    static constexpr u64 C52fBloomMask(VAddr addr, u64 size) noexcept {
        if (size == 0) {
            return 0;
        }
        const u64 b0 = addr >> 20;
        const u64 b1 = (addr + size - 1) >> 20;
        if (b1 - b0 >= 63) {
            return ~u64{0};
        }
        u64 mask = 0;
        for (u64 b = b0; b <= b1; ++b) {
            mask |= u64{1} << (b & 63);
        }
        return mask;
    }

    static constexpr size_t C52fDedupSetIndex(VAddr dst, u64 size) noexcept {
        return ((dst >> 8) ^ (dst >> 18) ^ (size >> 8)) & (kC52fDedupSets - 1);
    }

    void RebuildC52fBloom() noexcept {
        u64 bloom = 0;
        for (const auto& e : c52f_dedup_entries_) {
            if (e.valid) {
                bloom |= C52fBloomMask(e.dst, e.dst_end - e.dst);
                bloom |= C52fBloomMask(e.src, e.src_end - e.src);
            }
        }
        c52f_dedup_bloom_ = bloom;
    }

    struct CleanMutationGuard {
        template <size_t NumBuckets>
        struct Span {
            size_t first{0};
            size_t count{0};
            void Begin(std::array<CleanEpochBucket, NumBuckets>& buckets, VAddr addr, u64 size,
                       size_t shift) noexcept {
                const u64 b0 = addr >> shift;
                const u64 b1 = (addr + size - 1) >> shift;
                const u64 n = b1 - b0 + 1;
                if (n >= NumBuckets) {
                    first = 0;
                    count = NumBuckets;
                } else {
                    first = static_cast<size_t>(b0) & (NumBuckets - 1);
                    count = static_cast<size_t>(n);
                }
                for (size_t i = 0; i < count; ++i) {
                    auto& bucket = buckets[(first + i) & (NumBuckets - 1)];
                    bucket.state.fetch_add((u64{1} << 16) + 1ULL, std::memory_order_acq_rel);
                }
            }
            void End(std::array<CleanEpochBucket, NumBuckets>& buckets) noexcept {
                for (size_t i = 0; i < count; ++i) {
                    auto& bucket = buckets[(first + i) & (NumBuckets - 1)];
                    bucket.state.fetch_add((u64{1} << 16) - 1ULL, std::memory_order_release);
                }
            }
        };

        CleanEpochState& state;
        Span<kCleanEpochBuckets> fine_span{};
        Span<kCleanSuperBuckets> super_span{};
        bool active{false};

        CleanMutationGuard(CleanEpochState& s, VAddr addr, u64 size) noexcept : state{s} {
            if (size == 0) {
                return;
            }
            active = true;
            state.global_state.fetch_add((u64{1} << 16) + 1ULL, std::memory_order_acq_rel);
            fine_span.Begin(state.fine, addr, size, kCleanEpochShift);
            super_span.Begin(state.super, addr, size, kCleanSuperShift);
        }
        ~CleanMutationGuard() noexcept {
            if (!active) {
                return;
            }
            fine_span.End(state.fine);
            super_span.End(state.super);
            state.global_state.fetch_add((u64{1} << 16) - 1ULL, std::memory_order_release);
        }
    };

    CpFrameProfile* obtain_prof_{nullptr};

    const Vulkan::Instance& instance;
    Vulkan::Scheduler& scheduler;
    Vulkan::Runtime& runtime;
    Vulkan::StagingBufferPool& staging_pool;
    AmdGpu::Liverpool* liverpool;
    Core::MemoryManager* memory;
    TextureCache& texture_cache;
    std::unique_ptr<MemoryTracker> memory_tracker;

    StreamBuffer stream_buffer;
    u64 stream_threshold{DEFAULT_STREAM_THRESHOLD};
    u32 stream_lane_min_bytes_{0};
    bool stream_lane_enabled_{false};
    Buffer gds_buffer;
    std::unique_ptr<Buffer> null_index_buffer;
    RangeSet gpu_modified_ranges;

    std::unique_ptr<FaultManager> fault_manager;
    std::unique_ptr<Buffer> bda_pagetable_buffer;
    bool fault_process_pending{};

    std::array<const Buffer*, NUM_ARENA_PAGES> address_space{};
    std::deque<Buffer> arenas;
    std::vector<ArenaBinds> pending_binds;
    Vulkan::Semaphore memory_semaphore;

    struct Backing : public Interval {
        vk::DeviceMemory memory;
        u64 offset;
        constexpr bool CanMergeWith(const Backing& other) const noexcept {
            return memory == other.memory && offset + (end - start) == other.offset;
        }
        constexpr Backing SubRange(u64 a, u64 b) const noexcept {
            return {{a, b}, memory, offset + (a - start)};
        }
    };
    IntervalList<Backing> resident_ranges;

    u32 arena_memory_type_index{};
    std::optional<u32> arena_host_memory_type_index_{};
    u32 block_size{};
    u32 block_shift{};
    u32 blocks_per_arena_page{};
    u32 blocks_per_arena_page_shift{};
    u64 sparse_resident_bytes_{};
    u64 sparse_host_bytes_{};
    u64 sparse_alloc_count_{};
    bool logged_sparse_host_fallback_{false};

    /// One bit per sparse block that has backing (residency_bitmap). Residency only grows, so
    /// EnsureResident sets bits and nothing clears them.
    std::vector<u64> resident_bits;
    bool clean_sync_peek{};
    FastPathStats fast_stats{};

    bool readback_offload{};
    bool readback_subpage_enabled_{false};
    u64 readback_window_size{};
    SubpageWatchTable subpage_watch_;
    std::mutex readback_mutex;
    std::condition_variable readback_cv;
    /// Readback windows with a submitted download that the faulting thread has yet to finish,
    /// at most one per window.
    std::vector<VAddr> pending_readbacks;
    /// Readback windows claimed by an OffloadReadback thread before SendCacheCommandSync returns.
    /// Checked only by OffloadReadback so CP-Cache waiters never deadlock on an unqueued claim.
    std::vector<VAddr> claiming_windows;
    /// Ranges of vetoed readbacks, merged back into gpu_modified_ranges on the GPU thread.
    std::vector<std::pair<VAddr, u64>> readback_returns;

    static constexpr u32 kFineWriteBuckets = 16384;
    static constexpr u32 kMidWriteBuckets = 8192;
    static constexpr size_t kLargeWriteSlots = 128;
    struct LargeWriteEntry {
        VAddr start{0};
        VAddr end{0};
        u64 tick{0};
    };
    std::array<u64, kFineWriteBuckets> gpu_write_fine_ticks_{};
    std::array<u64, kMidWriteBuckets> gpu_write_mid_ticks_{};
    std::array<LargeWriteEntry, kLargeWriteSlots> large_gpu_writes_{};
    u32 large_gpu_write_cursor_{0};
    u64 large_gpu_write_overflow_tick_{0};
    bool track_write_sources_{false};
    bool mega_sync_enabled_{true};
    std::atomic<u64> mega_sync_epoch_{1};
    static constexpr size_t kMegaSyncMemoSlots = 8;
    struct MegaSyncEntry {
        VAddr addr{0};
        u64 size{0};
        u64 epoch{0};
        u64 clean_epoch{0};
        u32 texel_global{0};
        const Buffer* arena{nullptr};
        u64 offset{0};
    };
    std::array<MegaSyncEntry, kMegaSyncMemoSlots> mega_sync_memo_{};
    u32 mega_sync_rr_{0};
    void InvalidateMegaSyncRange(VAddr addr, u64 size) noexcept {
        if (size == 0) {
            return;
        }
        const VAddr end = addr + size;
        for (auto& e : mega_sync_memo_) {
            if (e.epoch != 0 && e.addr < end && addr < e.addr + e.size) {
                e.epoch = 0;
            }
        }
    }
    u8 cur_write_kind_{0};
    u64 cur_write_hash_{0};
    std::vector<GpuWriteSourceInfo> gpu_write_fine_srcs_{};
    std::vector<GpuWriteSourceInfo> gpu_write_mid_srcs_{};

    static constexpr u32 kAsyncStagingSlots = 64;
    static constexpr u64 kAsyncStagingSlotBytes = 32_KB;
    struct AsyncReadbackSlot {
        VAddr window{0};
        u64 win_size{0};
        u64 rb_tick{0};
        bool gpu_submitted{false};
        bool active{false};
    };
    bool async_rb_enabled_{false};
    Vulkan::Semaphore async_rb_semaphore_;
    std::unique_ptr<Buffer> async_rb_staging_;
    std::unique_ptr<Vulkan::CommandPool> async_rb_cmd_pool_;
    std::mutex async_copy_mutex_;
    std::array<AsyncReadbackSlot, kAsyncStagingSlots> async_slots_{};
    u64 async_slot_busy_mask_{0};
    std::atomic<u64> async_slot_busy_atomic_{0};
    u64 pending_async_rb_wait_tick_{0};
    bool pending_readback_watch_flush_{false};
    VAddr last_rbw_addr_{0};
    u64 last_rbw_size_{0};
};

} // namespace VideoCore
