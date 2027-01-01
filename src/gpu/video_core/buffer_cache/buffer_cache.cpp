// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdio>
#include <mutex>
#include <magic_enum/magic_enum.hpp>
#include <xxhash.h>

#include "common/alignment.h"
#include "common/rdtsc.h"
#include "common/scope_exit.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/libraries/kernel/threads/exception.h"
#include "core/memory.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/buffer_cache/memory_tracker.h"
#include "video_core/buffer_cache/region_definitions.h"
#include "video_core/buffer_cache/stream_copy_lane.h"
#include "video_core/perf_stats.h"
#include "video_core/veh_tracker.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_resource_pool.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/skipcache/skipcache.h"
#include "video_core/texture_cache/texture_cache.h"

#include <vk_mem_alloc.h>

namespace VideoCore {

static constexpr size_t GDS_BUFFER_SIZE = 64_KB;
static constexpr size_t NULL_INDEX_BUFFER_SIZE = 16;
static constexpr size_t STREAM_BUFFER_SIZE = 512_MB;
constexpr std::optional<u32> CmaskColorExpandedValue(u32 num_samples) {
    switch (num_samples) {
    case 1:
        return 0xFFFFFFFF;
    case 2:
        return 0xDDDDDDDD;
    case 4:
        return 0xEEEEEEEE;
    case 8:
        return 0xFFFFFFFF;
    default:
        return 0;
    }
}
static_assert(CmaskColorExpandedValue(1) == 0xFFFFFFFF);
static_assert(CmaskColorExpandedValue(2) == 0xDDDDDDDD);
static_assert(CmaskColorExpandedValue(4) == 0xEEEEEEEE);
static_assert(CmaskColorExpandedValue(8) == 0xFFFFFFFF);

static constexpr auto ARENA_USAGE =
    vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst |
    vk::BufferUsageFlagBits::eUniformBuffer | vk::BufferUsageFlagBits::eStorageBuffer |
    vk::BufferUsageFlagBits::eIndexBuffer | vk::BufferUsageFlagBits::eVertexBuffer |
    vk::BufferUsageFlagBits::eIndirectBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress;

std::optional<u32> FindMemoryType(const vk::PhysicalDeviceMemoryProperties& properties,
                                  vk::MemoryPropertyFlags wanted, u32 memory_type_bits) {
    for (u32 i = 0; i < properties.memoryTypeCount; ++i) {
        if (((memory_type_bits >> i) & 1) == 0) {
            continue;
        }
        const auto flags = properties.memoryTypes[i].propertyFlags;
        if ((flags & wanted) == wanted) {
            return i;
        }
    }
    return std::nullopt;
}

BufferCache::BufferCache(const Vulkan::Instance& instance_, Vulkan::Scheduler& scheduler_,
                         Vulkan::Runtime& runtime_, AmdGpu::Liverpool* liverpool_,
                         TextureCache& texture_cache_, PageManager& tracker)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_},
      staging_pool{runtime_.GetStagingPool()}, liverpool{liverpool_},
      memory{Core::Memory::Instance()}, texture_cache{texture_cache_},
      memory_tracker{std::make_unique<MemoryTracker>(tracker)},
      stream_buffer{instance, scheduler, MemoryType::Stream, STREAM_BUFFER_SIZE},
      gds_buffer{instance, 0, GDS_BUFFER_SIZE, MemoryType::Stream, "GDS Buffer"},
      memory_semaphore{instance}, async_rb_semaphore_{instance} {
    const std::array sparse_queue_families = {
        instance.GetGraphicsQueueFamilyIndex(),
        instance.GetAsyncCopyQueueFamilyIndex(),
    };
    const bool concurrent_sparse = instance.HasDistinctAsyncCopyQueueFamily();
    const vk::BufferCreateInfo probe_ci = {
        .flags =
            vk::BufferCreateFlagBits::eSparseBinding | vk::BufferCreateFlagBits::eSparseResidency,
        .size = ARENA_PAGE_SIZE,
        .usage = ARENA_USAGE,
        .sharingMode =
            concurrent_sparse ? vk::SharingMode::eConcurrent : vk::SharingMode::eExclusive,
        .queueFamilyIndexCount = concurrent_sparse ? 2u : 0u,
        .pQueueFamilyIndices = concurrent_sparse ? sparse_queue_families.data() : nullptr,
    };
    const vk::DeviceBufferMemoryRequirements req_info = {
        .pCreateInfo = &probe_ci,
    };
    const auto device = instance.GetDevice();
    const auto reqs = device.getBufferMemoryRequirements(req_info).memoryRequirements;
    block_size = Common::AlignUp(std::max<u64>(reqs.alignment, MIN_BLOCK_SIZE), reqs.alignment);
    ASSERT_MSG(std::popcount(block_size) == 1, "Sparse block size {} is not a power of 2",
               block_size);
    block_shift = std::bit_width(block_size) - 1;
    blocks_per_arena_page = ARENA_PAGE_SIZE / block_size;
    blocks_per_arena_page_shift = ARENA_PAGE_BITS - block_shift;
    arena_memory_type_index =
        FindMemoryType(instance.GetMemoryProperties(), vk::MemoryPropertyFlagBits::eDeviceLocal,
                       reqs.memoryTypeBits)
            .value();
    arena_host_memory_type_index_ = FindMemoryType(
        instance.GetMemoryProperties(),
        vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent,
        reqs.memoryTypeBits);
    if (instance.IsLowVramMode()) {
        std::fprintf(stderr, "[VRAM] BufferCache sparse HOST_VISIBLE fallback: %s\n",
                     arena_host_memory_type_index_.has_value() ? "supported" : "UNSUPPORTED");
        std::fflush(stderr);
    }

    const u64 bda_pagetable_size =
        (blocks_per_arena_page * NUM_ARENA_PAGES) * sizeof(vk::DeviceAddress);
    fault_manager = std::make_unique<FaultManager>(instance, scheduler, *this, block_shift,
                                                   blocks_per_arena_page * NUM_ARENA_PAGES);
    bda_pagetable_buffer = std::make_unique<Buffer>(
        instance, 0, bda_pagetable_size, MemoryType::DeviceLocal, "BDA Page Table Buffer");
    runtime.FillBuffer(bda_pagetable_buffer.get(), 0u, bda_pagetable_size, 0u);
    if (!instance.IsMaintenance6Supported()) {
        null_index_buffer = std::make_unique<Buffer>(instance, 0, NULL_INDEX_BUFFER_SIZE,
                                                     MemoryType::DeviceLocal, "Null Index Buffer");
        runtime.FillBuffer(null_index_buffer.get(), 0u, NULL_INDEX_BUFFER_SIZE, 0u);
    }

    if (EmulatorSettings.IsResidencyBitmap()) {
        resident_bits.resize((u64{blocks_per_arena_page} * NUM_ARENA_PAGES + 63) / 64);
    }
    if (EmulatorSettings.IsStreamBarrierSkip()) {
        // ObtainBuffer hands the stream buffer out for read-only binds alone, and its one GPU
        // written part, compute shared memory, is bound without tracking.
        runtime.SetUntrackedBuffer(&stream_buffer);
    }
    clean_sync_peek = EmulatorSettings.IsCleanSyncPeek();
    stream_threshold = EmulatorSettings.GetStreamThreshold();
    const u64 uniform_align = instance.UniformMinAlignment();
    ASSERT(uniform_align == 0 || (uniform_align & (uniform_align - 1)) == 0);
    stream_lane_enabled_ =
        EmulatorSettings.GetStreamCopyWorkers() != 0 && stream_buffer.is_coherent;
    stream_lane_min_bytes_ = EmulatorSettings.GetStreamCopyMinBytes();
    readback_offload = EmulatorSettings.IsReadbackOffload();
#if defined(_WIN32) && defined(__x86_64__)
    readback_subpage_enabled_ =
        readback_offload && EmulatorSettings.IsReadbackSubpage() &&
        EmulatorSettings.GetReadbacksMode() == GpuReadbacksMode::Relaxed;
#else
    readback_subpage_enabled_ = false;
#endif
    track_write_sources_ = EmulatorSettings.IsPerfLog();
    mega_sync_enabled_ = [] {
        const char* env = std::getenv("RC_MEGA_SYNC_EPOCH");
        return !(env && env[0] == '0' && env[1] == '\0');
    }();
    if (track_write_sources_) {
        gpu_write_fine_srcs_.resize(kFineWriteBuckets);
        gpu_write_mid_srcs_.resize(kMidWriteBuckets);
    }
    readback_window_size = EmulatorSettings.GetReadbackWindow();
    if (readback_window_size > 0) {
        ASSERT_MSG(readback_window_size <= HIGHER_PAGE_SIZE && (HIGHER_PAGE_SIZE % readback_window_size == 0),
                   "Readback window size {} must divide HIGHER_PAGE_SIZE {}", readback_window_size, HIGHER_PAGE_SIZE);
        ASSERT_MSG(std::popcount(readback_window_size) == 1,
                   "Readback window size {} must be a power of 2", readback_window_size);
    }
    async_rb_enabled_ = readback_offload && instance.HasAsyncCopyQueue();
    if (async_rb_enabled_) {
        async_rb_staging_ = std::make_unique<Buffer>(
            instance, 0, u64{kAsyncStagingSlots} * kAsyncStagingSlotBytes,
            MemoryType::HostCached, "AsyncReadback Staging Ring");
        async_rb_cmd_pool_ = std::make_unique<Vulkan::CommandPool>(
            instance, &async_rb_semaphore_, instance.GetAsyncCopyQueueFamilyIndex());
    }
    texture_cache.SetC52fDedupInvalidator(this, [](void* ctx, VAddr addr, u64 size) noexcept {
        static_cast<BufferCache*>(ctx)->InvalidateC52fDedupRange(addr, size);
    });
}

BufferCache::~BufferCache() {
    texture_cache.SetC52fDedupInvalidator(nullptr, nullptr);
    if (async_rb_enabled_) {
        std::scoped_lock lk{async_copy_mutex_};
        if (instance.HasAsyncCopyQueue()) {
            [[maybe_unused]] const auto wait_res = instance.GetAsyncCopyQueue().waitIdle();
        }
        async_rb_cmd_pool_.reset();
        async_rb_staging_.reset();
    }
}

void BufferCache::TickFrame() {
    if (std::exchange(fault_process_pending, false)) {
        fault_manager->ProcessFaultBuffer();
    }
}

void BufferCache::InvalidateMemory(VAddr device_addr, u64 size, bool assume_locks) {
    VAddr guard_addr = device_addr;
    u64 guard_size = size;
    if (size <= 8 && size > 0) {
        const u64 window = EmulatorSettings.GetFaultWindow();
        if (window > BYTES_PER_PAGE) {
            const VAddr window_start = Common::AlignDown(device_addr, window);
            const VAddr orig_end = device_addr + size;
            guard_addr = std::min(device_addr, window_start);
            guard_size = std::max(orig_end, window_start + window) - guard_addr;
        }
    }
    CleanMutationGuard guard{clean_epochs_, guard_addr, guard_size};
    memory_tracker->InvalidateRegion(device_addr, size, [this, device_addr, size, assume_locks] {
        ReadMemory(device_addr, size, true, false, assume_locks);
    });
    if (size <= 8) {
        ExtendWriteFault(device_addr);
    }
}

void BufferCache::ExtendWriteFault(VAddr device_addr) {
    const u64 window = EmulatorSettings.GetFaultWindow();
    if (window <= BYTES_PER_PAGE) {
        return;
    }
    const VAddr window_start = Common::AlignDown(device_addr, window);
    memory_tracker->ExtendWriteFault(window_start, window);
}

void BufferCache::UnmarkRegionAsGpuModified(VAddr device_addr, u64 size, bool is_write) {
    CleanMutationGuard guard{clean_epochs_, device_addr, size};
    memory_tracker->UnmarkRegionAsGpuModified(device_addr, size, is_write);
    gpu_modified_ranges.Subtract(device_addr, size);
    if (readback_subpage_enabled_) {
        subpage_watch_.RetireRange(device_addr, size);
    }
}

void BufferCache::DropGpuModified(VAddr device_addr, u64 size) {
    const auto drop = [this, device_addr, size] {
        CleanMutationGuard guard{clean_epochs_, device_addr, size};
        gpu_modified_ranges.Subtract(device_addr, size);
        memory_tracker->UnmarkRegionAsGpuModified(device_addr, size, false);
        if (readback_subpage_enabled_) {
            subpage_watch_.RetireRange(device_addr, size);
        }
        memory_tracker->MarkRegionAsCpuModified(device_addr, size);
    };
    if (OnCacheThread()) {
        drop();
    } else {
        SendCacheCommandSync(std::move(drop));
    }
}

void BufferCache::ReadMemory(VAddr device_addr, u64 size, bool is_write, bool async,
                             bool assume_locks) {
    const bool on_cache = assume_locks || OnCacheThread();
    if (readback_offload && !on_cache && OffloadReadback(device_addr, size, is_write)) {
        return;
    }
    const auto flush_request = [this, device_addr, size, is_write, async] {
        if (is_write && !async) {
            const VAddr page_begin = Common::AlignDown(device_addr, BYTES_PER_PAGE);
            const VAddr page_end = Common::AlignUp(device_addr + size, BYTES_PER_PAGE);
            const u64 page_len = page_end - page_begin;

            u64 page_gpu_bytes = 0;
            gpu_modified_ranges.ForEachInRange(page_begin, page_len, [&](VAddr start, VAddr end) {
                page_gpu_bytes += end - start;
            });

            if (page_gpu_bytes == 0) {
                CleanMutationGuard guard{clean_epochs_, page_begin, page_len};
                memory_tracker->UnmarkRegionAsGpuModified(page_begin, page_len, false);
                if (readback_subpage_enabled_) {
                    subpage_watch_.RetireRange(page_begin, page_len);
                }
                memory_tracker->MarkRegionAsCpuModified(device_addr, size);
                return;
            }
        }
        const u32 first_block = device_addr >> block_shift;
        const u32 last_block = (device_addr + size - 1) >> block_shift;
        const auto* arena = GetArena(first_block, last_block);

        // GPU-modified ranges come as many small scattered islands,
        // so the download is widened to a window around the request if configured.
        const VAddr arena_end = arena->cpu_addr + arena->size_bytes;
        VAddr window_start = device_addr;
        VAddr window_end = std::min<VAddr>(device_addr + size, arena_end);
        if (readback_window_size > 0) {
            window_start =
                std::max<VAddr>(Common::AlignDown(device_addr, readback_window_size), arena->cpu_addr);
            window_end = std::min<VAddr>(
                std::max<VAddr>(window_start + readback_window_size, device_addr + size), arena_end);
        }
        DownloadMemory(arena, window_start, window_end - window_start, is_write, async);
    };
    if (on_cache) {
        flush_request();
    } else {
        g_perf_stats.dlbuf_sync_cnt.fetch_add(1, std::memory_order_relaxed);
        const u64 t0 = Common::FencedRDTSC();
        SendCacheCommandSync(std::move(flush_request));
        g_perf_stats.dlbuf_sync_ticks.fetch_add(Common::FencedRDTSC() - t0,
                                                std::memory_order_relaxed);
    }
}

u64 BufferCache::CollectDownloads(const Buffer* arena, VAddr device_addr, u64 size,
                                  DownloadCopies& copies) {
    u64 total_size_bytes = 0;
    const VAddr arena_base = arena->cpu_addr;
    memory_tracker->ForEachDownloadRange<false>(device_addr, size, [&](u64 address, u64 size) {
        const auto add_download = [&](VAddr start, VAddr end) {
            const u64 new_offset = start - arena_base;
            const u64 new_size = end - start;
            copies.push_back(vk::BufferCopy{
                .srcOffset = new_offset,
                .dstOffset = total_size_bytes,
                .size = new_size,
            });
            // Align up to avoid cache conflicts
            constexpr u64 align = 64ULL;
            constexpr u64 mask = ~(align - 1ULL);
            total_size_bytes += (new_size + align - 1) & mask;
        };
        gpu_modified_ranges.ForEachInRange(address, size, add_download);
        gpu_modified_ranges.Subtract(address, size);
    });
    return total_size_bytes;
}

void BufferCache::DownloadMemory(const Buffer* arena, VAddr device_addr, u64 size, bool is_write,
                                 bool async) {
    if (readback_offload) {
        // A pending readback owns the GPU modified pages of its window until it finishes.
        std::unique_lock lk{readback_mutex};
        if (IsReadbackPending(device_addr, size)) {
            g_perf_stats.live_readback_waiters.fetch_add(1, std::memory_order_relaxed);
            readback_cv.wait(lk, [&] { return !IsReadbackPending(device_addr, size); });
            g_perf_stats.live_readback_waiters.fetch_sub(1, std::memory_order_relaxed);
        }
        MergeReadbackReturns();
    }
    DownloadCopies copies;
    const VAddr arena_base = arena->cpu_addr;
    const u64 total_size_bytes = CollectDownloads(arena, device_addr, size, copies);
    if (total_size_bytes == 0) {
        CleanMutationGuard guard{clean_epochs_, device_addr, size};
        memory_tracker->UnmarkRegionAsGpuModified(device_addr, size, false);
        if (readback_subpage_enabled_) {
            subpage_watch_.RetireRange(device_addr, size);
        }
        if (is_write) {
            memory_tracker->MarkRegionAsCpuModified(device_addr, size);
        }
        return;
    }
    const auto download =
        staging_pool.Request(total_size_bytes, VideoCore::MemoryType::HostCached, 16, async);
    for (auto& copy : copies) {
        copy.dstOffset += download.offset;
    }
    runtime.CopyBuffer(arena, download.buffer, copies);
    g_perf_stats.RecordCopyBufferSite(3, total_size_bytes);

    const auto write_data = [this, arena_base, device_addr, size, download, is_write, async,
                             copies = std::move(copies)] {
        download.Invalidate();
        for (const auto& copy : copies) {
            auto* dst_addr = std::bit_cast<u8*>(arena_base + copy.srcOffset);
            memory->TryWriteBacking(dst_addr, download.mapped + (copy.dstOffset - download.offset),
                                    copy.size);
        }
        Skipcache::Framework::Instance().BumpMemGen();
        {
            CleanMutationGuard guard{clean_epochs_, device_addr, size};
            memory_tracker->UnmarkRegionAsGpuModified(device_addr, size, false);
            if (readback_subpage_enabled_) {
                subpage_watch_.RetireRange(device_addr, size);
            }
            if (is_write) {
                memory_tracker->MarkRegionAsCpuModified(device_addr, size);
            }
        }

        if (async) {
            staging_pool.FreeDeferred(download);
        }
    };

    if (async) {
        scheduler.DeferOperation(std::move(write_data));
    } else {
        scheduler.Finish();
        write_data();
    }
}

struct BufferCache::Readback {
    VAddr window{};
    VAddr req_addr{};
    u64 req_size{};
    DownloadCopies copies{};
    Vulkan::StagingBufferRef staging{};
    VAddr arena_base{};
    const Buffer* arena{};
    u64 write_seq{};
    VAddr watch_seq_base_word{};
    u8 watch_word_count{0};
    std::array<u64, NUM_REGION_WORDS + 1> watch_word_seqs{};
    u64 tick{};
    u64 wait_tick{};
    s32 async_slot{-1};
    bool is_write{};
    bool async_queue{};
    bool needs_async_submit{};
    bool async_used_work_wait{};
    bool busy{};
    u16 dbg_cp_off{0};
    u16 dbg_cp_sz{0};
    u8 dbg_wr_kind{0};
    u64 dbg_wr_hash{0};
    u64 dbg_wr_addr{0};
    u64 dbg_wr_size{0};
};

bool BufferCache::OffloadReadback(VAddr device_addr, u64 size, bool is_write) {
    const u64 win_size = readback_window_size ? readback_window_size : BYTES_PER_PAGE;
    const VAddr window = Common::AlignDown(device_addr, win_size);
    if (device_addr + size > window + win_size) {
        return false;
    }
    const u64 call_t0 = Common::FencedRDTSC();
    g_perf_stats.dlbuf_off_calls.fetch_add(1, std::memory_order_relaxed);
    if (is_write) {
        g_perf_stats.dlbuf_off_wr_calls.fetch_add(1, std::memory_order_relaxed);
    }
    u32 call_busy = 0;
    u32 call_veto = 0;
    u16 dbg_cp_off = 0;
    u16 dbg_cp_sz = 0;
    u8 dbg_wr_kind = 0;
    u64 dbg_wr_hash = 0;
    u64 dbg_wr_addr = 0;
    u64 dbg_wr_size = 0;
    const u16 req_off = static_cast<u16>(device_addr - window);
    // Guest signals stay pending until the readback is done: other threads that fault on the
    // window wait for this one, and a guest handler could wait for them.
    Libraries::Kernel::Sigset all_signals;
    Libraries::Kernel::Sigset old_sigmask{};
    Libraries::Kernel::posix_sigfillset(&all_signals);
    Libraries::Kernel::posix_pthread_sigmask(POSIX_SIG_SETMASK, &all_signals, &old_sigmask);
    SCOPE_EXIT {
        Libraries::Kernel::posix_pthread_sigmask(POSIX_SIG_SETMASK, &old_sigmask, nullptr);
    };
    // A request still GPU modified after two rounds of its own takes the synchronous download,
    // which copies and unmarks in one GPU thread command.
    u32 attempts = 0;
    u32 total_rounds = 0;
    const auto wait_window_busy = [&](std::unique_lock<std::mutex>& lk, bool check_claiming,
                                      std::atomic<uint64_t>& bucket_cnt,
                                      std::atomic<uint64_t>& bucket_ticks) {
        ++call_busy;
        g_perf_stats.dlbuf_off_busy_cnt.fetch_add(1, std::memory_order_relaxed);
        bucket_cnt.fetch_add(1, std::memory_order_relaxed);
        g_perf_stats.live_readback_waiters.fetch_add(1, std::memory_order_relaxed);
        const u64 w0 = Common::FencedRDTSC();
        readback_cv.wait(lk, [&] {
            return !IsReadbackPending(window, win_size) &&
                   (!check_claiming || !IsWindowListPending(claiming_windows, window, win_size));
        });
        const u64 dt = Common::FencedRDTSC() - w0;
        g_perf_stats.live_readback_waiters.fetch_sub(1, std::memory_order_relaxed);
        g_perf_stats.dlbuf_off_wait_ticks.fetch_add(dt, std::memory_order_relaxed);
        bucket_ticks.fetch_add(dt, std::memory_order_relaxed);
    };
    while (attempts < 2 && total_rounds < 6) {
        ++total_rounds;
        g_perf_stats.dlbuf_off_rounds.fetch_add(1, std::memory_order_relaxed);
        bool waited_pending = false;
        bool atomic_resolved = false;
        {
            std::unique_lock lk{readback_mutex};
            if (IsReadbackPending(window, win_size) ||
                IsWindowListPending(claiming_windows, window, win_size)) {
                waited_pending = true;
                wait_window_busy(lk, true, g_perf_stats.dlbuf_off_pre_busy_cnt,
                                 g_perf_stats.dlbuf_off_pre_busy_ticks);
            } else {
                claiming_windows.push_back(window);
            }
        }
        if (!waited_pending) {
            Readback job{
                .window = window,
                .req_addr = device_addr,
                .req_size = size,
                .is_write = is_write,
            };
            const u64 s0 = Common::FencedRDTSC();
            SendCacheCommandSync([this, &job] { RecordReadback(job); });
            g_perf_stats.dlbuf_off_send_ticks.fetch_add(Common::FencedRDTSC() - s0,
                                                        std::memory_order_relaxed);
            if (job.busy) {
                std::unique_lock lk{readback_mutex};
                wait_window_busy(lk, false, g_perf_stats.dlbuf_off_rec_busy_cnt,
                                 g_perf_stats.dlbuf_off_rec_busy_ticks);
            } else {
                ++attempts;
                if (!job.copies.empty()) {
                    dbg_cp_off = job.dbg_cp_off;
                    dbg_cp_sz = job.dbg_cp_sz;
                    dbg_wr_kind = job.dbg_wr_kind;
                    dbg_wr_hash = job.dbg_wr_hash;
                    dbg_wr_addr = job.dbg_wr_addr;
                    dbg_wr_size = job.dbg_wr_size;
                    g_perf_stats.dlbuf_off_cnt.fetch_add(1, std::memory_order_relaxed);
                    u64 copy_bytes = 0;
                    for (const auto& c : job.copies) {
                        copy_bytes += c.size;
                    }
                    g_perf_stats.dlbuf_off_bytes.fetch_add(copy_bytes, std::memory_order_relaxed);
                    if (job.async_queue) {
                        const u64 w0 = Common::FencedRDTSC();
                        if (job.needs_async_submit) {
                            scheduler.WaitSubmittedOnly(job.wait_tick);
                            g_perf_stats.dlbuf_async_b2_sub_ticks.fetch_add(
                                Common::FencedRDTSC() - w0, std::memory_order_relaxed);
                            SubmitAsyncCopyJob(job);
                            {
                                std::scoped_lock lk{readback_mutex};
                                async_slots_[job.async_slot].rb_tick = job.tick;
                                async_slots_[job.async_slot].gpu_submitted = true;
                            }
                            readback_cv.notify_all();
                        }
                        g_perf_stats.live_readback_waiters.fetch_add(1, std::memory_order_relaxed);
                        const u64 sem0 = Common::FencedRDTSC();
                        async_rb_semaphore_.Wait(job.tick);
                        const u64 w1 = Common::FencedRDTSC();
                        g_perf_stats.live_readback_waiters.fetch_sub(1, std::memory_order_relaxed);
                        g_perf_stats.dlbuf_off_wait_ticks.fetch_add(w1 - w0,
                                                                    std::memory_order_relaxed);
                        g_perf_stats.dlbuf_off_sem_ticks.fetch_add(w1 - w0,
                                                                   std::memory_order_relaxed);
                        g_perf_stats.dlbuf_async_ok_cnt.fetch_add(1, std::memory_order_relaxed);
                        g_perf_stats.dlbuf_async_sem_ticks.fetch_add(w1 - w0,
                                                                     std::memory_order_relaxed);
                        if (job.async_used_work_wait) {
                            g_perf_stats.dlbuf_async_wait_ticks.fetch_add(
                                w1 - sem0, std::memory_order_relaxed);
                        } else {
                            g_perf_stats.dlbuf_async_free_ticks.fetch_add(
                                w1 - sem0, std::memory_order_relaxed);
                        }
                        const bool unmarked = FinishReadback(job);
                        g_perf_stats.dlbuf_off_fin_ticks.fetch_add(Common::FencedRDTSC() - w1,
                                                                   std::memory_order_relaxed);
                        if (!unmarked) {
                            ++call_veto;
                        } else if (is_write) {
                            atomic_resolved = true;
                        }
                    } else {
                        if (scheduler.SubmittedTick() < job.tick) {
                            g_perf_stats.dlbuf_off_unsub_cnt.fetch_add(1,
                                                                       std::memory_order_relaxed);
                        }
                        g_perf_stats.live_readback_waiters.fetch_add(1, std::memory_order_relaxed);
                        const u64 w0 = Common::FencedRDTSC();
                        scheduler.WaitSubmittedOnly(job.tick);
                        scheduler.GetWorkSemaphore()->Wait(job.tick);
                        const u64 w1 = Common::FencedRDTSC();
                        g_perf_stats.live_readback_waiters.fetch_sub(1, std::memory_order_relaxed);
                        g_perf_stats.dlbuf_off_wait_ticks.fetch_add(w1 - w0,
                                                                    std::memory_order_relaxed);
                        g_perf_stats.dlbuf_off_sem_ticks.fetch_add(w1 - w0,
                                                                   std::memory_order_relaxed);
                        const bool unmarked = FinishReadback(job);
                        g_perf_stats.dlbuf_off_fin_ticks.fetch_add(Common::FencedRDTSC() - w1,
                                                                   std::memory_order_relaxed);
                        if (!unmarked) {
                            ++call_veto;
                        } else if (is_write) {
                            atomic_resolved = true;
                        }
                    }
                } else {
                    g_perf_stats.dlbuf_off_empty_cnt.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        bool resolved = true;
        if (!atomic_resolved) {
            if (is_write) {
                // Marks the range CPU modified if it is GPU clean.
                CleanMutationGuard guard{clean_epochs_, device_addr, size};
                memory_tracker->InvalidateRegion(device_addr, size,
                                                 [&resolved] { resolved = false; });
            } else {
                resolved = !memory_tracker->IsRegionGpuModified(device_addr, size);
            }
        }
        if (resolved) {
            g_dlbuf_tracker.Record(window, Common::FencedRDTSC() - call_t0,
                                   static_cast<uint32_t>(std::min<u64>(size, 0xFFFF'FFFFu)),
                                   is_write, call_busy, call_veto, dbg_cp_off, dbg_cp_sz,
                                   req_off, dbg_wr_kind, dbg_wr_hash, dbg_wr_addr, dbg_wr_size);
            return true;
        }
        g_perf_stats.dlbuf_off_retry_cnt.fetch_add(1, std::memory_order_relaxed);
    }
    g_perf_stats.dlbuf_off_fail_cnt.fetch_add(1, std::memory_order_relaxed);
    g_dlbuf_tracker.Record(window, Common::FencedRDTSC() - call_t0,
                           static_cast<uint32_t>(std::min<u64>(size, 0xFFFF'FFFFu)), is_write,
                           call_busy, call_veto, dbg_cp_off, dbg_cp_sz, req_off, dbg_wr_kind,
                           dbg_wr_hash, dbg_wr_addr, dbg_wr_size);
    return false;
}

void BufferCache::RecordReadback(Readback& job) {
    const u64 win_size = readback_window_size ? readback_window_size : BYTES_PER_PAGE;
    {
        bool already_pending = false;
        {
            std::scoped_lock lk{readback_mutex};
            if (IsReadbackPending(job.window, win_size)) {
                std::erase(claiming_windows, job.window);
                job.busy = true;
                already_pending = true;
            } else {
                MergeReadbackReturns();
            }
        }
        if (already_pending) {
            readback_cv.notify_all();
            return;
        }
    }
    const u64 block = job.window >> block_shift;
    const auto* arena = GetArena(block, block);
    if (readback_subpage_enabled_) {
        subpage_watch_.SetPendingRange(job.window, win_size, true);
    }
    const u64 total_size_bytes =
        CollectDownloads(arena, job.window, win_size, job.copies);
    if (total_size_bytes == 0) {
        CleanMutationGuard guard{clean_epochs_, job.window, win_size};
        memory_tracker->UnmarkRegionAsGpuModified(job.window, win_size, false);
        {
            std::scoped_lock lk{readback_mutex};
            if (readback_subpage_enabled_) {
                subpage_watch_.RetireRange(job.window, win_size);
            }
            std::erase(claiming_windows, job.window);
        }
        readback_cv.notify_all();
        return;
    }

    if (job.req_size > 0) {
        const VAddr req_end = job.req_addr + job.req_size;
        const VAddr base = arena->cpu_addr;
        bool overlaps = false;
        for (const auto& c : job.copies) {
            const VAddr c_start = base + c.srcOffset;
            const VAddr c_end = c_start + c.size;
            if (c_start < req_end && job.req_addr < c_end) {
                overlaps = true;
                break;
            }
        }
        if (overlaps) {
            g_perf_stats.dlbuf_ovlp_cnt.fetch_add(1, std::memory_order_relaxed);
        } else {
            g_perf_stats.dlbuf_disjoint_cnt.fetch_add(1, std::memory_order_relaxed);
        }
        if (track_write_sources_) {
            const auto& first = job.copies[0];
            const VAddr c_start = base + first.srcOffset;
            job.dbg_cp_off = static_cast<u16>(c_start >= job.window ? (c_start - job.window) : 0);
            job.dbg_cp_sz = static_cast<u16>(std::min<u64>(first.size, 0xFFFFu));
            const auto src = QueryLatestWriteSource(job.window, win_size);
            job.dbg_wr_kind = src.kind;
            job.dbg_wr_hash = src.hash;
            job.dbg_wr_addr = src.addr;
            job.dbg_wr_size = src.size;
        }
    }

    const u64 curr_tick = scheduler.CurrentTick();
    const u64 write_tick = QueryMaxGpuWriteTick(job.window, win_size);
    const bool size_ok = total_size_bytes <= kAsyncStagingSlotBytes;
    if (async_rb_enabled_ && size_ok && write_tick >= curr_tick) {
        g_perf_stats.dlbuf_async_curr_cnt.fetch_add(1, std::memory_order_relaxed);
    }
    if (async_rb_enabled_ && size_ok && write_tick < curr_tick && !HasPendingBindFor(arena)) {
        s32 slot_idx = -1;
        {
            std::scoped_lock lk{readback_mutex};
            const u64 free_mask = ~async_slot_busy_mask_;
            if (free_mask != 0) {
                const u32 idx = static_cast<u32>(std::countr_zero(free_mask));
                if (idx < kAsyncStagingSlots) {
                    async_slot_busy_mask_ |= (u64{1} << idx);
                    async_slot_busy_atomic_.store(async_slot_busy_mask_, std::memory_order_release);
                    async_slots_[idx] = AsyncReadbackSlot{
                        .window = job.window,
                        .win_size = win_size,
                        .rb_tick = 0,
                        .gpu_submitted = false,
                        .active = true,
                    };
                    slot_idx = static_cast<s32>(idx);
                }
            }
        }
        if (slot_idx >= 0) {
            const u64 slot_off = static_cast<u64>(slot_idx) * kAsyncStagingSlotBytes;
            job.async_queue = true;
            job.async_slot = slot_idx;
            job.arena = arena;
            job.arena_base = arena->cpu_addr;
            job.wait_tick = write_tick;
            job.write_seq = memory_tracker->GpuWriteSeq(job.window, win_size);
            CaptureWatchWordSeqs(job, win_size);
            job.staging = Vulkan::StagingBufferRef{
                .buffer = async_rb_staging_.get(),
                .offset = slot_off,
                .size = total_size_bytes,
                .mapped = async_rb_staging_->mapped_data.data() + slot_off,
                .type = MemoryType::HostCached,
            };
            for (auto& copy : job.copies) {
                copy.dstOffset += slot_off;
            }
            if (scheduler.SubmittedTick() >= write_tick || scheduler.IsFree(write_tick)) {
                SubmitAsyncCopyJob(job);
                {
                    std::scoped_lock lk{readback_mutex};
                    async_slots_[slot_idx].rb_tick = job.tick;
                    async_slots_[slot_idx].gpu_submitted = true;
                    std::erase(claiming_windows, job.window);
                    pending_readbacks.push_back(job.window);
                }
                readback_cv.notify_all();
            } else {
                job.needs_async_submit = true;
                g_perf_stats.dlbuf_async_b2_cnt.fetch_add(1, std::memory_order_relaxed);
                {
                    std::scoped_lock lk{readback_mutex};
                    std::erase(claiming_windows, job.window);
                    pending_readbacks.push_back(job.window);
                }
                readback_cv.notify_all();
            }
            return;
        }
    }

    // Held until FinishReadback releases it; the pool reuses it once the GPU passes that release.
    job.staging = staging_pool.Request(total_size_bytes, MemoryType::HostCached, 0, true);
    for (auto& copy : job.copies) {
        copy.dstOffset += job.staging.offset;
    }
    job.arena_base = arena->cpu_addr;
    job.write_seq = memory_tracker->GpuWriteSeq(job.window, win_size);
    CaptureWatchWordSeqs(job, win_size);
    runtime.CopyBuffer(arena, job.staging.buffer, job.copies);
    g_perf_stats.RecordCopyBufferSite(3, total_size_bytes);
    job.tick = scheduler.CurrentTick();
    scheduler.Flush(Vulkan::Scheduler::FlushReason::Readback);
    std::scoped_lock lk{readback_mutex};
    std::erase(claiming_windows, job.window);
    pending_readbacks.push_back(job.window);
}

void BufferCache::SubmitAsyncCopyJob(Readback& job) {
    std::scoped_lock lk{async_copy_mutex_};
    const bool need_work_wait = job.wait_tick > 0 && !scheduler.IsFree(job.wait_tick);
    job.async_used_work_wait = need_work_wait;
    if (!need_work_wait) {
        g_perf_stats.dlbuf_async_free_cnt.fetch_add(1, std::memory_order_relaxed);
    } else {
        g_perf_stats.dlbuf_async_wait_cnt.fetch_add(1, std::memory_order_relaxed);
    }
    const vk::CommandBuffer cmd = async_rb_cmd_pool_->Commit();
    static constexpr vk::CommandBufferBeginInfo begin_info = {
        .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
    };
    const auto begin_res = cmd.begin(begin_info);
    ASSERT_MSG(begin_res == vk::Result::eSuccess, "Failed to begin async readback cmdbuf: {}",
               vk::to_string(begin_res));
    cmd.copyBuffer(job.arena->Handle(), async_rb_staging_->Handle(), job.copies);
    static constexpr vk::MemoryBarrier2 host_barrier = {
        .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eHost,
        .dstAccessMask = vk::AccessFlagBits2::eHostRead,
    };
    static constexpr vk::DependencyInfo dep_info = {
        .memoryBarrierCount = 1u,
        .pMemoryBarriers = &host_barrier,
    };
    cmd.pipelineBarrier2(dep_info);
    const auto end_res = cmd.end();
    ASSERT_MSG(end_res == vk::Result::eSuccess, "Failed to end async readback cmdbuf: {}",
               vk::to_string(end_res));

    const u64 signal_tick = async_rb_semaphore_.NextTick();
    job.tick = signal_tick;

    const vk::Semaphore work_sema = scheduler.GetWorkSemaphore()->Handle();
    const vk::Semaphore rb_sema = async_rb_semaphore_.Handle();
    static constexpr vk::PipelineStageFlags wait_stage = vk::PipelineStageFlagBits::eTransfer;
    const vk::TimelineSemaphoreSubmitInfo timeline_si = {
        .waitSemaphoreValueCount = need_work_wait ? 1u : 0u,
        .pWaitSemaphoreValues = need_work_wait ? &job.wait_tick : nullptr,
        .signalSemaphoreValueCount = 1u,
        .pSignalSemaphoreValues = &signal_tick,
    };
    const vk::SubmitInfo submit_info = {
        .pNext = &timeline_si,
        .waitSemaphoreCount = need_work_wait ? 1u : 0u,
        .pWaitSemaphores = need_work_wait ? &work_sema : nullptr,
        .pWaitDstStageMask = need_work_wait ? &wait_stage : nullptr,
        .commandBufferCount = 1u,
        .pCommandBuffers = &cmd,
        .signalSemaphoreCount = 1u,
        .pSignalSemaphores = &rb_sema,
    };
    const vk::Result submit_res = instance.GetAsyncCopyQueue().submit(submit_info, vk::Fence{});
    ASSERT_MSG(submit_res != vk::Result::eErrorDeviceLost,
               "Device lost during async readback submit");
}

bool BufferCache::FinishReadback(const Readback& job) {
    const u64 win_size = readback_window_size ? readback_window_size : BYTES_PER_PAGE;
    job.staging.Invalidate();
    // The write-back runs ahead of the verdict: other downloads of the window wait while this one
    // is pending, and a vetoed window stays GPU modified.
    for (const auto& copy : job.copies) {
        auto* dst_addr = std::bit_cast<u8*>(job.arena_base + copy.srcOffset);
        memory->TryWriteBacking(
            dst_addr, job.staging.mapped + (copy.dstOffset - job.staging.offset), copy.size);
    }
    bool unmarked = false;
    {
        CleanMutationGuard guard{clean_epochs_, job.window, win_size};
        unmarked = memory_tracker->TryUnmarkRegionAsGpuModified(
            job.window, win_size, job.write_seq, job.is_write);
    }
    if (!unmarked) {
        g_perf_stats.dlbuf_off_veto_cnt.fetch_add(1, std::memory_order_relaxed);
    }
    {
        std::scoped_lock lk{readback_mutex};
        if (readback_subpage_enabled_) {
            if (unmarked) {
                subpage_watch_.RetireRangeIfSeq(job.window, win_size, [&job](VAddr p) -> u64 {
                    if (job.watch_word_count == 0) {
                        return job.write_seq;
                    }
                    const u64 w = (p >> 18) - job.watch_seq_base_word;
                    return w < job.watch_word_count ? job.watch_word_seqs[w] : 0;
                });
            } else {
                subpage_watch_.OnVetoedRange(job.window, win_size);
            }
        }
        if (!unmarked) {
            for (const auto& copy : job.copies) {
                readback_returns.emplace_back(job.arena_base + copy.srcOffset, copy.size);
            }
        }
        if (job.async_slot >= 0) {
            async_slots_[job.async_slot].active = false;
            async_slot_busy_mask_ &= ~(u64{1} << job.async_slot);
            async_slot_busy_atomic_.store(async_slot_busy_mask_, std::memory_order_release);
        }
        std::erase(pending_readbacks, job.window);
    }
    readback_cv.notify_all();
    if (!job.async_queue) {
        // The staging pool belongs to the GPU thread.
        SendCacheCommandAsync([this, staging = job.staging] { staging_pool.FreeDeferred(staging); });
    }
    return unmarked;
}

void BufferCache::CaptureWatchWordSeqs(Readback& job, u64 win_size) noexcept {
    constexpr u64 kWordShift = 18;
    static_assert((u64{1} << kWordShift) == BYTES_PER_WORD);
    const VAddr w0 = job.window >> kWordShift;
    const VAddr w1 = (job.window + win_size - 1) >> kWordShift;
    if (!readback_subpage_enabled_ || w0 == w1) {
        job.watch_word_count = 0;
        return;
    }
    const u64 cnt = std::min<u64>(w1 - w0 + 1, job.watch_word_seqs.size());
    job.watch_seq_base_word = w0;
    job.watch_word_count = static_cast<u8>(cnt);
    for (u64 i = 0; i < cnt; ++i) {
        const VAddr sample_addr = std::max<VAddr>((w0 + i) << kWordShift, job.window);
        const u64 sample_size =
            std::min<u64>(SubpageWatchTable::kPageSize, (job.window + win_size) - sample_addr);
        job.watch_word_seqs[i] = memory_tracker->GpuWriteSeq(sample_addr, sample_size);
    }
}

bool BufferCache::TryHleCpuWrite(VAddr dst_addr, const void* src_ptr, u64 size) {
    if (!dst_addr || !src_ptr || size == 0) {
        return false;
    }
    if (memory->ClampRangeSize(dst_addr, size) != size) {
        return false;
    }
    {
        std::scoped_lock lk{readback_mutex};
        if (IsReadbackPending(dst_addr, size) ||
            IsWindowListPending(claiming_windows, dst_addr, size)) {
            return false;
        }
    }
    CleanMutationGuard guard{clean_epochs_, dst_addr, size};
    if (memory_tracker->IsRegionGpuModified(dst_addr, size)) {
        return false;
    }
    if (!memory->TryWriteBacking(std::bit_cast<void*>(dst_addr), src_ptr, size)) {
        return false;
    }
    memory_tracker->MarkRegionAsCpuModified(dst_addr, size);
    if (mega_sync_enabled_) {
        if (OnCacheThread()) {
            InvalidateMegaSyncRange(dst_addr, size);
        } else {
            BumpMegaSyncEpoch();
        }
    }
    return true;
}

bool BufferCache::IsWindowListPending(const std::vector<VAddr>& windows, VAddr addr,
                                      u64 size) const {
    const u64 win_size = readback_window_size ? readback_window_size : BYTES_PER_PAGE;
    return std::ranges::any_of(windows, [&](VAddr window) {
        return window < addr + size && addr < window + win_size;
    });
}

bool BufferCache::IsReadbackPending(VAddr addr, u64 size) const {
    return IsWindowListPending(pending_readbacks, addr, size);
}

void BufferCache::MergeReadbackReturns() {
    for (const auto& [addr, size] : readback_returns) {
        gpu_modified_ranges.Add(addr, size);
        BumpGpuCleanEpoch(addr, size);
    }
    readback_returns.clear();
}

std::pair<const Buffer*, u64> BufferCache::ObtainBuffer(VAddr device_addr, u32 size,
                                                        ObtainBufferFlags flags) {
    return ObtainBufferImpl(device_addr, size, nullptr, flags);
}

std::pair<const Buffer*, u64> BufferCache::ObtainBufferResolved(VAddr device_addr, u32 size,
                                                                const void* resolved_backing,
                                                                ObtainBufferFlags flags,
                                                                bool* out_fast_clean) {
    return ObtainBufferImpl(device_addr, size, resolved_backing, flags, out_fast_clean);
}

SHAD_FORCE_INLINE std::pair<const Buffer*, u64> BufferCache::ObtainBufferImpl(
    VAddr device_addr, u32 size, const void* resolved_backing, ObtainBufferFlags flags,
    bool* out_fast_clean) {
    if (out_fast_clean) {
        *out_fast_clean = false;
    }
    CpFrameProfile* const prof = obtain_prof_;
    const u64 t0 = prof ? Common::FencedRDTSC() : 0;
    const bool is_written = True(flags & ObtainBufferFlags::IsWritten);
    const bool is_texel_buffer = True(flags & ObtainBufferFlags::IsTexelBuffer);
    const bool skip_stream_buffer = True(flags & ObtainBufferFlags::IgnoreStreamBuffer);
    // For read-only buffers use device local stream buffer to reduce renderpass breaks.
    // Check this before computing CleanArenaMemo buckets so the high-frequency stream path pays none of it.
    if (!is_written && !skip_stream_buffer && size <= stream_threshold &&
        !IsRegionGpuModified(device_addr, size)) {
        if (stream_lane_enabled_ && size >= stream_lane_min_bytes_) {
            if (const auto lane_offset = StreamViaLane(device_addr, size)) {
                if (prof) [[unlikely]] {
                    ++prof->obt_lane_cnt;
                    prof->obt_lane_bytes += size;
                    prof->obt_lane_ticks += Common::FencedRDTSC() - t0;
                }
                return {&stream_buffer, *lane_offset};
            }
        }
        const u64 uniform_align = instance.UniformMinAlignment();
        const u64 tick = scheduler.CurrentTick();
        u8* data = nullptr;
        u64 offset = 0;
        const auto copy_src = [&](u8* dst) {
            if (resolved_backing) [[likely]] {
                std::memcpy(dst, resolved_backing, size);
            } else {
                memory->CopySparseMemory(device_addr, dst, size);
            }
        };
        if (stream_buffer.TryFastReserveCommitPow2(size, uniform_align, tick, data, offset)) {
            copy_src(data);
        } else {
            Core::MemoryManager::PauseGuestCopyScope pause;
            std::tie(data, offset) = stream_buffer.Map(size, uniform_align);
            memory->CopySparseMemory(device_addr, data, size);
            stream_buffer.Commit();
        }
        if (prof) [[unlikely]] {
            ++prof->obt_inl_cnt;
            prof->obt_inl_bytes += size;
            prof->obt_inl_ticks += Common::FencedRDTSC() - t0;
        }
        return {&stream_buffer, offset};
    }
    // Stream path above already handled !is_written && !skip_stream_buffer &&
    // size <= stream_threshold && !IsRegionGpuModified. Any small read-only buffer
    // reaching here is GPU-modified, so memoizing its arena avoids repeated
    // PauseGuestCopyScope + SynchronizeMemory calls with zero uploaded bytes.
    const bool fast_arena_eligible = !is_written && size > 0;
    const size_t memo_set =
        fast_arena_eligible
            ? ((device_addr >> 4) ^ (device_addr >> 16) ^ (device_addr >> 28) ^ size ^
               (size >> 12)) &
                  (kCleanArenaSets - 1)
            : 0;
    const u64 pre_global_epoch = fast_arena_eligible ? ReadCleanGlobalEpoch() : 0;
    const u32 pre_texel_global =
        fast_arena_eligible ? texture_cache.ReadTexelGlobalEpoch() : 0;
    const bool global_clean_valid = pre_global_epoch != 0 && (pre_texel_global & 1u) == 0;
    if (global_clean_valid) {
        if (pre_global_epoch != clean_fast_global_ || pre_texel_global != clean_fast_texel_) {
            clean_fast_global_ = pre_global_epoch;
            clean_fast_texel_ = pre_texel_global;
            if (++clean_fast_gen_ == 0) {
                for (auto& entry : clean_arena_memo_) {
                    entry.fast_gen = 0;
                }
                clean_fast_gen_ = 1;
            }
        }
        const size_t base = memo_set * kCleanArenaWays;
        for (size_t w = 0; w < kCleanArenaWays; ++w) {
            const auto& e = clean_arena_memo_[base + w];
            if (e.fast_gen == clean_fast_gen_ && e.addr == device_addr && e.size == size &&
                (!is_texel_buffer || e.texel_epoch != 0)) {
                if ((clean_arena_rr_[memo_set] & (kCleanArenaWays - 1)) == w) {
                    ++clean_arena_rr_[memo_set];
                }
                if (out_fast_clean) {
                    *out_fast_clean = true;
                }
                if (prof) [[unlikely]] {
                    ++prof->obt_arena_cnt;
                    ++prof->obt_arena_hit;
                    prof->obt_arena_ticks += Common::FencedRDTSC() - t0;
                }
                return {e.arena, e.offset};
            }
        }
    }
    if (mega_sync_enabled_ && !is_written && size >= 1_MB && pre_global_epoch != 0) {
        const u64 cur_mega_epoch = mega_sync_epoch_.load(std::memory_order_acquire);
        if (!is_texel_buffer || (pre_texel_global & 1u) == 0) {
            for (const auto& e : mega_sync_memo_) {
                if (e.epoch == cur_mega_epoch && e.clean_epoch == pre_global_epoch &&
                    e.addr == device_addr && e.size == size &&
                    (!is_texel_buffer || e.texel_global == pre_texel_global)) {
                    // Do not set *out_fast_clean here: mega_sync_memo_ is only valid within
                    // mega_sync_epoch_ and must never populate cross-submit bind_buf_cache_.
                    if (prof) [[unlikely]] {
                        ++prof->obt_arena_cnt;
                        ++prof->obt_arena_hit;
                        prof->obt_arena_ticks += Common::FencedRDTSC() - t0;
                    }
                    return {e.arena, e.offset};
                }
            }
        }
    }
    u64 memo_b0 = 0;
    size_t memo_nb = 0;
    bool memo_super = false;
    if (size > 0) {
        const u64 f0 = device_addr >> kCleanEpochShift;
        const u64 f1 = (device_addr + size - 1) >> kCleanEpochShift;
        if (f1 - f0 + 1 <= kCleanMemoMaxBuckets) {
            memo_b0 = f0;
            memo_nb = static_cast<size_t>(f1 - f0 + 1);
        } else {
            const u64 s0 = device_addr >> kCleanSuperShift;
            const u64 s1 = (device_addr + size - 1) >> kCleanSuperShift;
            if (s1 - s0 + 1 <= kCleanSuperMaxBuckets) {
                memo_b0 = s0;
                memo_nb = static_cast<size_t>(s1 - s0 + 1);
                memo_super = true;
            }
        }
    }
    const bool allow_arena_memo = !is_written && memo_nb > 0;
    const u32 req_texel_epoch =
        (allow_arena_memo && is_texel_buffer)
            ? texture_cache.ReadTexelAliasEpoch(memo_b0, memo_nb, memo_super)
            : 0;
    u64 arena_epoch = 0;
    if (allow_arena_memo) {
        arena_epoch = ReadCleanBucketEpoch(memo_b0, memo_nb, memo_super);
        if (arena_epoch != 0) {
            const size_t base = memo_set * kCleanArenaWays;
            for (size_t w = 0; w < kCleanArenaWays; ++w) {
                auto& e = clean_arena_memo_[base + w];
                if (e.epoch == arena_epoch && e.texel_epoch == req_texel_epoch &&
                    e.addr == device_addr && e.size == size) {
                    if (global_clean_valid && ReadCleanGlobalEpoch() == clean_fast_global_ &&
                        texture_cache.ReadTexelGlobalEpoch() == clean_fast_texel_) {
                        e.fast_gen = clean_fast_gen_;
                        if (out_fast_clean) {
                            *out_fast_clean = true;
                        }
                    }
                    if ((clean_arena_rr_[memo_set] & (kCleanArenaWays - 1)) == w) {
                        ++clean_arena_rr_[memo_set];
                    }
                    if (prof) [[unlikely]] {
                        ++prof->obt_arena_cnt;
                        ++prof->obt_arena_hit;
                        prof->obt_arena_ticks += Common::FencedRDTSC() - t0;
                    }
                    return {e.arena, e.offset};
                }
            }
        }
    }
    Core::MemoryManager::PauseGuestCopyScope pause;
    const u64 first_block = device_addr >> block_shift;
    const u64 last_block = (device_addr + size - 1) >> block_shift;
    const auto* arena = GetArena(first_block, last_block);
    EnsureResident(arena, first_block, last_block);
    if (is_written) {
        texture_cache.MarkAsMaybeGpuDirty(device_addr, size);
        if (readback_subpage_enabled_) {
            if (True(flags & ObtainBufferFlags::ReadbackWatch)) {
                ArmSubpageReadWatch(device_addr, size);
            } else {
                subpage_watch_.NoteGpuWrite(device_addr, size);
            }
        }
    }
    const u64 pre_mega_epoch = (mega_sync_enabled_ && !is_written && size >= 1_MB)
                                   ? mega_sync_epoch_.load(std::memory_order_acquire)
                                   : 0;
    u64 uploaded_bytes = 0;
    const bool synced_from_image = SynchronizeMemory(arena, device_addr, size, is_written,
                                                     is_texel_buffer, prof ? &uploaded_bytes : nullptr);
    if (is_written) {
        if (mega_sync_enabled_) {
            InvalidateMegaSyncRange(device_addr, size);
        }
        if (True(flags & ObtainBufferFlags::ReadbackWatch)) {
            memory_tracker->MarkRegionAsGpuReadWatch(device_addr, size);
            pending_readback_watch_flush_ = true;
            last_rbw_addr_ = device_addr;
            last_rbw_size_ = size;
        }
        gpu_modified_ranges.Add(device_addr, size);
        if (readback_subpage_enabled_) {
            subpage_watch_.UpdateWriteSeqRange(device_addr, size, [this](VAddr p) {
                return memory_tracker->GpuWriteSeq(p, SubpageWatchTable::kPageSize);
            });
        }
        BumpGpuCleanEpoch(device_addr, size);
        NoteGpuBufferWrite(device_addr, size);
    }
    const u64 arena_offset = arena->Offset(device_addr);
    const bool texel_clear =
        !is_texel_buffer ||
        (allow_arena_memo &&
         req_texel_epoch == texture_cache.ReadTexelAliasEpoch(memo_b0, memo_nb, memo_super) &&
         texture_cache.IsRangeClearOfImagesAndMeta(device_addr, size));
    if (mega_sync_enabled_ && !is_written && size >= 1_MB && !synced_from_image &&
        pre_global_epoch != 0 && pre_mega_epoch != 0 &&
        ReadCleanGlobalEpoch() == pre_global_epoch &&
        mega_sync_epoch_.load(std::memory_order_acquire) == pre_mega_epoch) {
        const u32 cur_texel_global = is_texel_buffer ? texture_cache.ReadTexelGlobalEpoch() : 0;
        const bool mega_clear =
            (!is_texel_buffer ||
             ((cur_texel_global & 1u) == 0 &&
              texture_cache.IsRangeClearOfImagesAndMeta(device_addr, size)));
        if (mega_clear) {
            const size_t mslot = mega_sync_rr_++ & (kMegaSyncMemoSlots - 1);
            mega_sync_memo_[mslot] = MegaSyncEntry{
                .addr = device_addr,
                .size = size,
                .epoch = pre_mega_epoch,
                .clean_epoch = pre_global_epoch,
                .texel_global = cur_texel_global,
                .arena = arena,
                .offset = arena_offset,
            };
        }
    }
    if (allow_arena_memo && arena_epoch != 0 && !synced_from_image &&
        texel_clear && ReadCleanBucketEpoch(memo_b0, memo_nb, memo_super) == arena_epoch) {
        const u32 fast_gen =
            (global_clean_valid && ReadCleanGlobalEpoch() == clean_fast_global_ &&
             texture_cache.ReadTexelGlobalEpoch() == clean_fast_texel_)
                ? clean_fast_gen_
                : 0;
        const size_t way = (clean_arena_rr_[memo_set]++ & (kCleanArenaWays - 1));
        clean_arena_memo_[memo_set * kCleanArenaWays + way] = CleanArenaEntry{
            .addr = device_addr,
            .epoch = arena_epoch,
            .arena = arena,
            .offset = arena_offset,
            .size = size,
            .texel_epoch = req_texel_epoch,
            .fast_gen = fast_gen,
        };
        if (out_fast_clean && fast_gen != 0) {
            *out_fast_clean = true;
        }
    }
    if (prof) [[unlikely]] {
        ++prof->obt_arena_cnt;
        if (uploaded_bytes == 0) {
            ++prof->obt_arena_clean;
            if (is_written) {
                ++prof->obt_cln_wr;
            } else if (!skip_stream_buffer && size <= stream_threshold) {
                ++prof->obt_cln_small;
            } else if (memo_nb == 0) {
                ++prof->obt_cln_big;
            } else if (is_texel_buffer && (synced_from_image || !texel_clear)) {
                ++prof->obt_cln_tex;
            } else {
                ++prof->obt_cln_cold;
            }
        } else {
            ++prof->obt_arena_sync_cnt;
            prof->obt_arena_sync_bytes += uploaded_bytes;
        }
        prof->obt_arena_ticks += Common::FencedRDTSC() - t0;
    }
    return {arena, arena_offset};
}

std::optional<u64> BufferCache::StreamViaLane(VAddr device_addr, u32 size) {
    // Workers read the never-protected backing view and every queued byte lands before the submit
    // that reads it (see StreamCopyLane). Commit's flush would run before the workers write, so
    // non-coherent rings copy inline, and the lane has a single producer, the GPU thread.
    auto& lane = StreamCopyLane::Instance();
    if (!lane.Enabled() || size < lane.MinLaneBytes() || !stream_buffer.is_coherent ||
        !OnCacheThread()) {
        return std::nullopt;
    }
    Core::MemoryManager::BackingSpan spans[2];
    const bool hardened = lane.Hardened();
    const u32 num_spans = memory->ResolveBackingSpans(device_addr, size, spans, 2, hardened);
    if (num_spans == 0) {
        lane.NoteInlineUnresolved();
        return std::nullopt;
    }
    // 64-byte slots keep each job's cache lines on one core.
    const u64 alignment = std::max<u64>(instance.UniformMinAlignment(), 64);
    auto [dst, offset] = stream_buffer.Map(size, alignment);
    bool queued = true;
    for (u32 i = 0; i < num_spans; ++i) {
        if (queued) {
            queued = lane.Push(spans[i].ptr, dst, static_cast<u32>(spans[i].size));
        }
        if (!queued) {
            std::memcpy(dst, spans[i].ptr, spans[i].size);
        }
        dst += spans[i].size;
    }
    if (hardened) {
        Core::MemoryManager::EndBackingPush();
    }
    stream_buffer.Commit();
    return offset;
}

std::pair<const Buffer*, u64> BufferCache::ObtainBufferForImage(VAddr device_addr, u32 size) {
    if (IsRegionGpuModified(device_addr, size)) {
        return ObtainBuffer(device_addr, size);
    }
    const auto staging = staging_pool.Request(size, VideoCore::MemoryType::HostUncached,
                                              instance.StorageMinAlignment());
    memory->CopySparseMemory(device_addr, staging.mapped, staging.size);
    staging.Flush();
    return {staging.buffer, staging.offset};
}

bool BufferCache::IsRegionCpuModified(VAddr addr, size_t size) {
    return memory_tracker->IsRegionCpuModified(addr, size);
}

bool BufferCache::IsUploadClean(VAddr addr, u64 size) noexcept {
    return size == 0 || memory_tracker->IsUploadClean(addr, size);
}

bool BufferCache::IsUploadCleanLockFree(VAddr addr, u64 size) noexcept {
    return size == 0 || memory_tracker->IsUploadCleanLockFree(addr, size);
}

std::pair<u64, u32> BufferCache::ReadCleanFastEpochs() const noexcept {
    return {ReadCleanGlobalEpoch(), texture_cache.ReadTexelGlobalEpoch()};
}

bool BufferCache::IsRegionFullyGpuModified(VAddr addr, u64 size) noexcept {
    return size > 0 && memory_tracker->IsRegionFullyGpuModified(addr, size);
}

bool BufferCache::IsRegionGpuModified(VAddr addr, size_t size) {
    if (size == 0) [[unlikely]] {
        return false;
    }
    if (!Core::MemoryManager::OnCacheThreadFast() || size > std::numeric_limits<u32>::max())
        [[unlikely]] {
        return memory_tracker->IsRegionGpuModified(addr, size);
    }
    const u32 sz32 = static_cast<u32>(size);
    const u64 b0 = addr >> kGpuCleanShift;
    const u64 b1 = (addr + size - 1) >> kGpuCleanShift;
    const u32 key_epoch =
        (b0 == b1) ? gpu_clean_buckets_[b0 & (kGpuCleanBuckets - 1)].epoch
                   : (gpu_clean_multi_epoch_ | 0x8000'0000u);
    const size_t set =
        ((addr >> 4) ^ (addr >> 15) ^ (addr >> 26) ^ sz32 ^ (sz32 >> 10)) & (kGpuCleanMemoSets - 1);
    const size_t base = set * kGpuCleanMemoWays;
    u64 cur_global = 0;
    bool global_loaded = false;
    for (size_t w = 0; w < kGpuCleanMemoWays; ++w) {
        const auto& e = gpu_clean_memo_[base + w];
        if (e.epoch == key_epoch && e.addr == addr && e.size == sz32) {
            if (e.mod_global == 0) {
                return false;
            }
            if (!global_loaded) {
                cur_global = ReadCleanGlobalEpoch();
                global_loaded = true;
            }
            if (cur_global != 0 && e.mod_global == cur_global) {
                return true;
            }
        }
    }
    const bool modified = memory_tracker->IsRegionGpuModified(addr, size);
    if (modified && !global_loaded) {
        cur_global = ReadCleanGlobalEpoch();
    }
    if (!modified || cur_global != 0) {
        const size_t way = (gpu_clean_rr_[set]++ & (kGpuCleanMemoWays - 1));
        gpu_clean_memo_[base + way] = GpuCleanEntry{
            .addr = addr,
            .size = sz32,
            .epoch = key_epoch,
            .mod_global = modified ? cur_global : 0,
        };
    }
    return modified;
}

void BufferCache::ArmSubpageReadWatch(VAddr device_addr, u64 size) {
    if (size == 0) {
        return;
    }
    if (readback_offload) {
        std::scoped_lock lk{readback_mutex};
        if (!readback_returns.empty()) {
            MergeReadbackReturns();
        }
    }
    const VAddr first_page = device_addr & ~SubpageWatchTable::kPageMask;
    const VAddr last_page = (device_addr + size - 1) & ~SubpageWatchTable::kPageMask;
    const VAddr end_addr = device_addr + size;
    for (VAddr p = first_page; p <= last_page; p += SubpageWatchTable::kPageSize) {
        const u64 off0 = std::max(device_addr, p) - p;
        const u64 off1 = std::min(end_addr, p + SubpageWatchTable::kPageSize) - 1 - p;
        u64 mask = SubpageWatchTable::LineMaskForPageSpan(off0, off1);
        u64 existing = 0;
        gpu_modified_ranges.ForEachInRange(p, SubpageWatchTable::kPageSize, [&](VAddr s, VAddr e) {
            existing |= SubpageWatchTable::LineMaskForPageSpan(s - p, e - 1 - p);
        });
        if (existing == 0 && memory_tracker->IsRegionGpuModified(p, SubpageWatchTable::kPageSize)) {
            existing = ~u64{0};
        }
        if (readback_offload) {
            std::scoped_lock lk{readback_mutex};
            const bool is_pending = IsReadbackPending(p, SubpageWatchTable::kPageSize);
            subpage_watch_.MarkWatch(p, mask | existing, is_pending);
        } else {
            subpage_watch_.MarkWatch(p, mask | existing, false);
        }
    }
}

void BufferCache::MarkRegionAsGpuModified(VAddr addr, size_t size) {
    if (mega_sync_enabled_) {
        InvalidateMegaSyncRange(addr, size);
    }
    texture_cache.MarkAsMaybeGpuDirty(addr, size);
    if (readback_subpage_enabled_) {
        subpage_watch_.NoteGpuWrite(addr, size);
    }
    memory_tracker->MarkRegionAsGpuModified(addr, size);
    gpu_modified_ranges.Add(addr, size);
    if (readback_subpage_enabled_) {
        subpage_watch_.UpdateWriteSeqRange(addr, size, [this](VAddr p) {
            return memory_tracker->GpuWriteSeq(p, SubpageWatchTable::kPageSize);
        });
    }
    BumpGpuCleanEpoch(addr, size);
    NoteGpuBufferWrite(addr, size);
}

bool BufferCache::HasPendingBindFor(const Buffer* arena) const noexcept {
    return std::ranges::any_of(pending_binds,
                               [arena](const ArenaBinds& b) { return b.arena == arena; });
}

void BufferCache::RecordGpuWriteTick(VAddr addr, u64 size, u64 tick) noexcept {
    if (size == 0) {
        return;
    }
    const GpuWriteSourceInfo src_info{
        .hash = cur_write_hash_,
        .addr = addr,
        .size = size,
        .tick = tick,
        .kind = cur_write_kind_,
    };
    const u64 first_page = addr >> 12;
    const u64 last_page = (addr + size - 1) >> 12;
    if (last_page - first_page < 16) {
        for (u64 p = first_page; p <= last_page; ++p) {
            const u64 idx = p & (kFineWriteBuckets - 1);
            auto& slot = gpu_write_fine_ticks_[idx];
            if (slot < tick) {
                slot = tick;
            }
            if (track_write_sources_) {
                gpu_write_fine_srcs_[idx] = src_info;
            }
        }
        return;
    }
    const u64 first_mid = addr >> 16;
    const u64 last_mid = (addr + size - 1) >> 16;
    if (last_mid - first_mid < 64) {
        for (u64 m = first_mid; m <= last_mid; ++m) {
            const u64 idx = m & (kMidWriteBuckets - 1);
            auto& slot = gpu_write_mid_ticks_[idx];
            if (slot < tick) {
                slot = tick;
            }
            if (track_write_sources_) {
                gpu_write_mid_srcs_[idx] = src_info;
            }
        }
        return;
    }
    const VAddr end = addr + size;
    for (auto& entry : large_gpu_writes_) {
        if (entry.start == addr && entry.end == end) {
            if (entry.tick < tick) {
                entry.tick = tick;
            }
            return;
        }
    }
    auto& slot = large_gpu_writes_[large_gpu_write_cursor_++ & (kLargeWriteSlots - 1)];
    if (slot.tick > 0) {
        g_perf_stats.dlbuf_async_ovf_cnt.fetch_add(1, std::memory_order_relaxed);
        if (slot.tick > large_gpu_write_overflow_tick_) {
            large_gpu_write_overflow_tick_ = slot.tick;
        }
    }
    slot = LargeWriteEntry{
        .start = addr,
        .end = end,
        .tick = tick,
    };
}

u64 BufferCache::QueryMaxGpuWriteTick(VAddr addr, u64 size) const noexcept {
    if (size == 0) {
        return 0;
    }
    u64 max_tick = large_gpu_write_overflow_tick_;
    const u64 first_page = addr >> 12;
    const u64 last_page = (addr + size - 1) >> 12;
    for (u64 p = first_page; p <= last_page; ++p) {
        max_tick = std::max(max_tick, gpu_write_fine_ticks_[p & (kFineWriteBuckets - 1)]);
    }
    const u64 first_mid = addr >> 16;
    const u64 last_mid = (addr + size - 1) >> 16;
    for (u64 m = first_mid; m <= last_mid; ++m) {
        max_tick = std::max(max_tick, gpu_write_mid_ticks_[m & (kMidWriteBuckets - 1)]);
    }
    const VAddr end = addr + size;
    for (const auto& entry : large_gpu_writes_) {
        if (entry.tick > max_tick && entry.end > addr && end > entry.start) {
            max_tick = entry.tick;
        }
    }
    return max_tick;
}

BufferCache::GpuWriteSourceInfo BufferCache::QueryLatestWriteSource(VAddr addr,
                                                                    u64 size) const noexcept {
    GpuWriteSourceInfo best{};
    if (!track_write_sources_ || size == 0) {
        return best;
    }
    const u64 first_page = addr >> 12;
    const u64 last_page = (addr + size - 1) >> 12;
    for (u64 p = first_page; p <= last_page; ++p) {
        const auto& s = gpu_write_fine_srcs_[p & (kFineWriteBuckets - 1)];
        if (s.tick >= best.tick && s.addr < addr + size && addr < s.addr + s.size) {
            best = s;
        }
    }
    const u64 first_mid = addr >> 16;
    const u64 last_mid = (addr + size - 1) >> 16;
    for (u64 m = first_mid; m <= last_mid; ++m) {
        const auto& s = gpu_write_mid_srcs_[m & (kMidWriteBuckets - 1)];
        if (s.tick >= best.tick && s.addr < addr + size && addr < s.addr + s.size) {
            best = s;
        }
    }
    return best;
}

void BufferCache::FenceAsyncReadbacksForGpuWrite(VAddr addr, u64 size) {
    std::unique_lock lk{readback_mutex};
    u64 mask = async_slot_busy_mask_;
    const VAddr end = addr + size;
    while (mask != 0) {
        const u32 idx = static_cast<u32>(std::countr_zero(mask));
        mask &= mask - 1;
        auto& slot = async_slots_[idx];
        if (!slot.active) {
            continue;
        }
        if (slot.window < end && addr < slot.window + slot.win_size) {
            if (!slot.gpu_submitted) {
                readback_cv.wait(lk, [&] { return !slot.active || slot.gpu_submitted; });
            }
            if (slot.active && slot.gpu_submitted) {
                pending_async_rb_wait_tick_ = std::max(pending_async_rb_wait_tick_, slot.rb_tick);
            }
        }
    }
}

void BufferCache::NoteGpuBufferWrite(VAddr addr, u64 size) {
    if (size == 0) {
        return;
    }
    InvalidateC52fDedupRange(addr, size);
    if (async_slot_busy_atomic_.load(std::memory_order_acquire) != 0) {
        FenceAsyncReadbacksForGpuWrite(addr, size);
    }
    RecordGpuWriteTick(addr, size, scheduler.CurrentTick());
}

void BufferCache::InvalidateC52fDedupRange(VAddr addr, u64 size) noexcept {
    if (c52f_dedup_active_ == 0 || size == 0) {
        return;
    }
    const u64 mask = C52fBloomMask(addr, size);
    if ((c52f_dedup_bloom_ & mask) == 0) {
        return;
    }
    const VAddr end = (addr <= std::numeric_limits<VAddr>::max() - size)
                          ? (addr + size)
                          : std::numeric_limits<VAddr>::max();
    bool removed = false;
    for (auto& e : c52f_dedup_entries_) {
        if (!e.valid) {
            continue;
        }
        if ((addr < e.dst_end && e.dst < end) || (addr < e.src_end && e.src < end)) {
            e.valid = false;
            --c52f_dedup_active_;
            removed = true;
        }
    }
    if (removed) {
        RebuildC52fBloom();
    }
}

static bool HashGuestBackingXXH3(Core::MemoryManager* memory, VAddr src, u64 size,
                                u64& out_hash) noexcept {
    Core::MemoryManager::GuestCopyScope copy_scope{memory};
    const void* backing = nullptr;
    if (memory->ClampRangeAndResolve(src, size, backing) != size || !backing) {
        return false;
    }
    out_hash = XXH3_64bits(backing, size);
    return true;
}

bool BufferCache::TrySkipC52fDedup(VAddr src, VAddr dst, u64 size, bool verify_hash, u8* out_miss,
                                   bool* out_hash_checked) noexcept {
    if (out_hash_checked) {
        *out_hash_checked = false;
    }
    const auto miss = [out_miss](u8 code) noexcept {
        if (out_miss) {
            *out_miss = code;
        }
        return false;
    };
    if (size == 0 || src == 0 || dst == 0) {
        return miss(2);
    }
    if (c52f_dedup_active_ == 0) {
        return miss(1);
    }
    const u64 src_end = src + size;
    const u64 dst_end = dst + size;
    if (src_end < src || dst_end < dst || (src < dst_end && dst < src_end)) {
        return miss(2);
    }
    const size_t base = C52fDedupSetIndex(dst, size) * kC52fDedupWays;
    for (size_t w = 0; w < kC52fDedupWays; ++w) {
        auto& e = c52f_dedup_entries_[base + w];
        if (!e.valid || e.dst != dst || e.dst_end != dst_end || e.src != src ||
            e.src_end != src_end) {
            continue;
        }
        const u64 se = QueryCleanEpoch(src, size);
        if (se == 0 || se != e.src_clean_epoch) {
            EvictC52fDedupEntry(e);
            return miss(3);
        }
        const u64 de = QueryCleanEpoch(dst, size);
        if (de == 0 || de != e.dst_clean_epoch) {
            EvictC52fDedupEntry(e);
            return miss(4);
        }
        if (IsRegionGpuModified(src, size)) {
            EvictC52fDedupEntry(e);
            return miss(5);
        }
        if (!IsUploadClean(src, size)) {
            EvictC52fDedupEntry(e);
            return miss(6);
        }
        if (!IsRegionFullyGpuModified(dst, size)) {
            EvictC52fDedupEntry(e);
            return miss(7);
        }
        if (verify_hash) {
            if (!e.has_src_hash) {
                EvictC52fDedupEntry(e);
                return miss(8);
            }
            u64 cur_hash = 0;
            const bool resolved = HashGuestBackingXXH3(memory, src, size, cur_hash);
            if (resolved && out_hash_checked) {
                *out_hash_checked = true;
            }
            if (!resolved || cur_hash != e.src_hash) {
                EvictC52fDedupEntry(e);
                if (resolved && cur_hash != e.src_hash) {
                    // Source mutated in guest backing without tripping VA write protection;
                    // mark src CPU-dirty so BindResources uploads fresh bytes on fallback.
                    InvalidateMemory(src, size, false);
                }
                return miss(8);
            }
        }
        e.last_used_seq = ++c52f_dedup_seq_;
        return true;
    }
    return miss(2);
}

void BufferCache::RecordC52fDedup(VAddr src, VAddr dst, u64 size, bool compute_hash) noexcept {
    if (size == 0 || src == 0 || dst == 0) {
        return;
    }
    const u64 src_end = src + size;
    const u64 dst_end = dst + size;
    if (src_end < src || dst_end < dst || (src < dst_end && dst < src_end)) {
        return;
    }
    const auto state_ready = [&]() noexcept {
        return !IsRegionGpuModified(src, size) && IsUploadClean(src, size) &&
               IsRegionFullyGpuModified(dst, size);
    };
    if (!state_ready()) {
        return;
    }
    const u64 se = QueryCleanEpoch(src, size);
    const u64 de = QueryCleanEpoch(dst, size);
    if (se == 0 || de == 0) {
        return;
    }
    u64 src_hash = 0;
    bool has_hash = false;
    if (compute_hash) {
        has_hash = HashGuestBackingXXH3(memory, src, size, src_hash);
        if (!has_hash || QueryCleanEpoch(src, size) != se || QueryCleanEpoch(dst, size) != de ||
            !state_ready()) {
            return;
        }
    }
    const size_t base = C52fDedupSetIndex(dst, size) * kC52fDedupWays;
    size_t target_w = 0;
    u32 oldest_seq = std::numeric_limits<u32>::max();
    for (size_t w = 0; w < kC52fDedupWays; ++w) {
        auto& e = c52f_dedup_entries_[base + w];
        if (e.valid && e.dst == dst && e.dst_end == dst_end) {
            target_w = w;
            break;
        }
        if (!e.valid) {
            target_w = w;
            oldest_seq = 0;
            break;
        }
        if (e.last_used_seq < oldest_seq) {
            oldest_seq = e.last_used_seq;
            target_w = w;
        }
    }
    auto& slot = c52f_dedup_entries_[base + target_w];
    if (!slot.valid) {
        ++c52f_dedup_active_;
    }
    slot = C52fDedupEntry{
        .dst = dst,
        .dst_end = dst_end,
        .src = src,
        .src_end = src_end,
        .src_clean_epoch = se,
        .dst_clean_epoch = de,
        .src_hash = src_hash,
        .last_used_seq = ++c52f_dedup_seq_,
        .has_src_hash = has_hash,
        .valid = true,
    };
    c52f_dedup_bloom_ |= C52fBloomMask(dst, size) | C52fBloomMask(src, size);
}

void BufferCache::ReadEdgeImagePages(const Image& image) {
    // May happen that after downloading the image and invalidating region,
    // that there were GPU modified ranges that are lost due to CPU reuploading.
    // This doesn't change tracker state and it is spected to call DownloadImageMemory after this.
    const VAddr image_addr = image.info.guest_address;
    const u64 image_size = image.info.guest_size;
    const VAddr image_end = image_addr + image_size;
    const VAddr page_start = PageManager::GetPageAddr(image_addr);
    const VAddr page_end = PageManager::GetNextPageAddr(image_end - 1);
    if (readback_offload) {
        // A pending readback of these pages writes guest memory and may return its ranges, so it
        // finishes before the edges are collected and the image download writes the pages.
        std::unique_lock lk{readback_mutex};
        readback_cv.wait(lk, [&] { return !IsReadbackPending(page_start, page_end - page_start); });
        MergeReadbackReturns();
    }
    boost::container::small_vector<vk::BufferCopy, 2> copies;
    u64 total_size_bytes = 0;
    const auto [buffer, offset] = ObtainBuffer(page_start, page_end - page_start);
    const auto add_download = [&](VAddr start, VAddr end) {
        const u64 new_offset = start - buffer->CpuAddr();
        const u64 new_size = end - start;
        copies.push_back(vk::BufferCopy{
            .srcOffset = new_offset,
            .dstOffset = total_size_bytes,
            .size = new_size,
        });
        // Align up to avoid cache conflicts
        constexpr u64 align = 64ULL;
        constexpr u64 mask = ~(align - 1ULL);
        total_size_bytes += (new_size + align - 1) & mask;
    };
    {
        CleanMutationGuard guard{clean_epochs_, page_start, page_end - page_start};
        gpu_modified_ranges.ForEachInRange(page_start, image_addr - page_start, add_download);
        gpu_modified_ranges.ForEachInRange(image_end, page_end - image_end, add_download);
        gpu_modified_ranges.Subtract(page_start, page_end - page_start);
    }
    if (readback_subpage_enabled_) {
        subpage_watch_.OnVetoedRange(page_start, page_end - page_start);
    }
    if (total_size_bytes == 0) {
        return;
    }
    const auto download =
        staging_pool.Request(total_size_bytes, VideoCore::MemoryType::HostCached, 16, true);
    for (auto& copy : copies) {
        // Modify copies to have the staging offset in mind
        copy.dstOffset += download.offset;
    }
    scheduler.EndRendering();
    runtime.CopyBuffer(buffer, download.buffer, copies);
    g_perf_stats.RecordCopyBufferSite(3, total_size_bytes);
    scheduler.DeferOperation(
        [this, base = buffer->CpuAddr(), page_start, page_end, download,
         copies = std::move(copies)]() {
            download.Invalidate();
            auto* memory = Core::Memory::Instance();
            CleanMutationGuard guard{clean_epochs_, page_start, page_end - page_start};
            for (const auto& copy : copies) {
                const VAddr copy_device_addr = base + copy.srcOffset;
                const u64 dst_offset = copy.dstOffset - download.offset;
                memory->TryWriteBacking(std::bit_cast<u8*>(copy_device_addr),
                                        download.mapped + dst_offset, copy.size);
            }
            Skipcache::Framework::Instance().BumpMemGen();
            staging_pool.FreeDeferred(download);
        });
}

void BufferCache::SynchronizeDmaBuffers() {
    fault_process_pending = true;
    for (const auto& range : resident_ranges) {
        const u64 page = range.start >> (ARENA_PAGE_BITS - block_shift);
        const VAddr device_addr = range.start << block_shift;
        const u64 size = (range.end - range.start) << block_shift;
        SynchronizeMemory(address_space[page], device_addr, size, false, false);
    }
}

const Buffer* BufferCache::GetArena(u64 first_block, u64 last_block) {
    const u64 first_page = first_block >> blocks_per_arena_page_shift;
    const u64 last_page = last_block >> blocks_per_arena_page_shift;
    ASSERT_MSG(last_page - first_page <= 1,
               "Buffer request cannot span more than two VA arena pages");

    const auto* first_arena = address_space[first_page];
    const auto* last_arena = address_space[last_page];
    if (first_arena == last_arena) {
        if (!first_arena) {
            const u64 base_block = Common::AlignDownPow2<u64>(first_block, blocks_per_arena_page);
            const u64 num_pages = last_page - first_page + 1;
            const auto* new_arena =
                &arenas.emplace_back(instance, base_block << block_shift,
                                     num_pages << ARENA_PAGE_BITS, MemoryType::Sparse);
            address_space[first_page] = new_arena;
            address_space[last_page] = new_arena;
        }
        return address_space[first_page];
    }

    LOG_WARNING(Render, "Migrating arena");

    const u64 first_addr = first_arena ? first_arena->cpu_addr : (first_page << ARENA_PAGE_BITS);
    const u64 first_size = first_arena ? first_arena->size_bytes : ARENA_PAGE_SIZE;
    const u64 last_size = last_arena ? last_arena->size_bytes : ARENA_PAGE_SIZE;

    const u64 base_block = first_addr >> block_shift;
    const u64 total_size = first_size + last_size;
    const u64 end_block = (first_addr + total_size) >> block_shift;
    auto* new_arena = &arenas.emplace_back(instance, first_addr, total_size, MemoryType::Sparse);
    auto* bind = BindsForArena(new_arena);
    resident_ranges.ForEachInRange(base_block, end_block, [&](const Backing& backing) {
        const u64 start = std::max(base_block, backing.start);
        const u64 end = std::min(end_block, backing.end);
        bind->binds.push_back(vk::SparseMemoryBind{
            .resourceOffset = (start - base_block) << block_shift,
            .size = (end - start) << block_shift,
            .memory = backing.memory,
            .memoryOffset = (backing.offset + start - backing.start) << block_shift,
        });
    });

    u64 base_page = first_addr >> ARENA_PAGE_BITS;
    for (u32 page = 0; page < (first_size >> ARENA_PAGE_BITS); ++page) {
        address_space[base_page + page] = new_arena;
    }
    base_page = last_page;
    for (u32 page = 0; page < (last_size >> ARENA_PAGE_BITS); ++page) {
        address_space[base_page + page] = new_arena;
    }
    for (auto& bucket : clean_epochs_.fine) {
        bucket.state.fetch_add(u64{1} << 16, std::memory_order_release);
    }
    for (auto& bucket : clean_epochs_.super) {
        bucket.state.fetch_add(u64{1} << 16, std::memory_order_release);
    }
    return new_arena;
}

bool BufferCache::AllResident(u64 first_block, u64 last_block) const {
    if (last_block >= resident_bits.size() * 64) {
        return false;
    }
    for (u64 word = first_block >> 6; word <= last_block >> 6; ++word) {
        u64 mask = ~u64{0};
        if (word == first_block >> 6) {
            mask &= ~u64{0} << (first_block & 63);
        }
        if (word == last_block >> 6) {
            mask &= ~u64{0} >> (63 - (last_block & 63));
        }
        if ((resident_bits[word] & mask) != mask) {
            return false;
        }
    }
    return true;
}

void BufferCache::EnsureResident(const Buffer* arena, u64 first_block, u64 last_block) {
    if (!resident_bits.empty()) {
        ++fast_stats.resident_checks;
        if (AllResident(first_block, last_block)) {
            ++fast_stats.resident_hits;
            return;
        }
    }
    u32 resident_blocks{};
    IntervalList bind_ranges;
    resident_ranges.ForEachGap(first_block, last_block + 1, [&](u64 start, u64 end) {
        resident_blocks += end - start;
        bind_ranges.Add({start, end});
    });

    if (bind_ranges.Empty()) {
        return;
    }

    const u64 alloc_size = static_cast<u64>(resident_blocks) << block_shift;
    const vk::MemoryAllocateFlagsInfo alloc_flags = {
        .flags = vk::MemoryAllocateFlagBits::eDeviceAddress,
    };
    const bool prefer_host_proactive =
        arena_host_memory_type_index_.has_value() && instance.ShouldPreferHostSparse(alloc_size);
    const bool sim_hard_fail = !instance.CheckSimulatedSparseAlloc(alloc_size);
    const bool try_device = !prefer_host_proactive && !sim_hard_fail;

    vk::MemoryAllocateInfo alloc_info = {
        .pNext = &alloc_flags,
        .allocationSize = alloc_size,
        .memoryTypeIndex =
            try_device ? arena_memory_type_index : arena_host_memory_type_index_.value_or(arena_memory_type_index),
    };
    bool allocated_device_local = try_device;
    vk::ResultValue<vk::DeviceMemory> alloc_res =
        sim_hard_fail && !arena_host_memory_type_index_.has_value()
            ? vk::ResultValue<vk::DeviceMemory>(vk::Result::eErrorOutOfDeviceMemory, {})
            : instance.GetDevice().allocateMemory(alloc_info);
    if (alloc_res.result == vk::Result::eErrorOutOfDeviceMemory && allocated_device_local &&
        arena_host_memory_type_index_.has_value()) {
        allocated_device_local = false;
        alloc_info.memoryTypeIndex = *arena_host_memory_type_index_;
        alloc_res = instance.GetDevice().allocateMemory(alloc_info);
    }
    if (!allocated_device_local && !logged_sparse_host_fallback_ &&
        alloc_res.result == vk::Result::eSuccess) {
        logged_sparse_host_fallback_ = true;
        std::fprintf(
            stderr,
            "[VRAM] BufferCache sparse fallback to HOST_VISIBLE active (reason=%s, dev_local=%llu MiB)\n",
            sim_hard_fail ? "sim_hard_oom"
                          : (prefer_host_proactive ? "low_vram_reserve" : "driver_oom"),
            static_cast<unsigned long long>(instance.GetTrackedDeviceLocalBytes() / 1_MB));
        std::fflush(stderr);
    }
    if (alloc_res.result != vk::Result::eSuccess) {
        std::fprintf(
            stderr,
            "[VRAM] BufferCache::EnsureResident allocation failed: result=%s, req=%llu KiB, dev_local=%llu MiB\n",
            vk::to_string(alloc_res.result).c_str(),
            static_cast<unsigned long long>(alloc_size / 1_KB),
            static_cast<unsigned long long>(instance.GetTrackedDeviceLocalBytes() / 1_MB));
        std::fflush(stderr);
    }
    const auto device_memory = Vulkan::Check(std::move(alloc_res));
    instance.TrackSparseAlloc(alloc_size, allocated_device_local);
    if (allocated_device_local) {
        sparse_resident_bytes_ += alloc_size;
    } else {
        sparse_host_bytes_ += alloc_size;
    }
    ++sparse_alloc_count_;

    boost::container::small_vector<vk::BufferCopy, 8> copies;
    const auto staging =
        staging_pool.Request(resident_blocks * sizeof(vk::DeviceAddress), MemoryType::HostUncached);

    u64 memory_offset{};
    ArenaBinds* binds = BindsForArena(arena);
    auto* bda_addrs = reinterpret_cast<vk::DeviceAddress*>(staging.mapped);
    u64 offset = staging.offset;
    for (const auto& range : bind_ranges) {
        Backing backing;
        backing.start = range.start;
        backing.end = range.end;
        backing.memory = device_memory;
        backing.offset = memory_offset >> block_shift;
        resident_ranges.Add(backing);
        for (u64 block = range.start; block < range.end && !resident_bits.empty(); ++block) {
            resident_bits[block >> 6] |= u64{1} << (block & 63);
        }

        LOG_INFO(Render, "Making range start={}, end={} resident", backing.start, backing.end);

        const auto& bind = binds->binds.emplace_back(vk::SparseMemoryBind{
            .resourceOffset = (range.start << block_shift) - arena->cpu_addr,
            .size = (range.end - range.start) << block_shift,
            .memory = device_memory,
            .memoryOffset = memory_offset,
        });
        memory_offset += bind.size;

        for (u32 block = 0; block < bind.size; block += block_size) {
            *(bda_addrs++) = arena->BufferDeviceAddress() + bind.resourceOffset + block;
        }
        const u64 copy_size = (backing.end - backing.start) * sizeof(vk::DeviceAddress);
        copies.emplace_back(offset, backing.start * sizeof(vk::DeviceAddress), copy_size);
        offset += copy_size;
    }

    staging.Flush();
    runtime.CopyBuffer(staging.buffer, bda_pagetable_buffer.get(), copies);
    g_perf_stats.RecordCopyBufferSite(4, offset);
}

bool BufferCache::SynchronizeMemory(const Buffer* arena, VAddr device_addr, u32 size,
                                    bool is_written, bool is_texel_buffer, u64* uploaded_bytes) {
    boost::container::small_vector<vk::BufferCopy, 4> copies;
    size_t total_size_bytes{};
    // A read-only bind over pages without a CPU write uploads nothing and moves no page state.
    bool clean = false;
    if (clean_sync_peek && !is_written) {
        ++fast_stats.sync_peeks;
        clean = memory_tracker->IsUploadClean(device_addr, size);
        fast_stats.sync_clean += clean;
    }
    if (!clean) {
        memory_tracker->ForEachUploadRange(device_addr, size, is_written, [&](u64 addr, u64 csize) {
            if (!copies.empty()) {
                auto& prev = copies.back();
                if (prev.dstOffset + prev.size == addr) {
                    prev.size += csize;
                    total_size_bytes += csize;
                    return;
                }
            }
            copies.emplace_back(total_size_bytes, addr, csize);
            total_size_bytes += csize;
        });
    }
    if (!copies.empty()) {
        constexpr u64 CHUNK_LIMIT = 16_MB;
        size_t batch_start = 0;
        while (batch_start < copies.size()) {
            u64 batch_bytes = 0;
            size_t copy_idx = batch_start;
            while (copy_idx < copies.size()) {
                const u64 copy_size = copies[copy_idx].size;
                if (batch_bytes > 0 && batch_bytes + copy_size > CHUNK_LIMIT) {
                    break;
                }
                batch_bytes += copy_size;
                ++copy_idx;
            }
            const auto staging = staging_pool.Request(batch_bytes, MemoryType::HostUncached);
            u64 staging_cur = 0;
            for (size_t i = batch_start; i < copy_idx; ++i) {
                auto& copy = copies[i];
                const VAddr copy_guest_addr = copy.dstOffset;
                InvalidateC52fDedupRange(copy_guest_addr, copy.size);
                memory->CopySparseMemory(copy_guest_addr, staging.mapped + staging_cur,
                                         copy.size);
                copy.srcOffset = staging.offset + staging_cur;
                copy.dstOffset -= arena->cpu_addr;
                staging_cur += copy.size;
            }
            staging.Flush();
            runtime.CopyBuffer(staging.buffer, arena,
                               std::span{&copies[batch_start], copy_idx - batch_start});
            g_perf_stats.RecordCopyBufferSite(0, batch_bytes);
            batch_start = copy_idx;
        }
        NoteGpuBufferWrite(device_addr, size);
    }
    if (uploaded_bytes) {
        *uploaded_bytes = total_size_bytes;
    }
    if (is_texel_buffer && !is_written) {
        return SynchronizeMemoryFromImage(arena, device_addr, size);
    }
    return false;
}

bool BufferCache::SynchronizeMemoryFromImage(const Buffer* arena, VAddr device_addr, u32 size) {
    if (const auto meta = texture_cache.GetMetaInfo(device_addr)) {
        if (meta->type == TextureCache::MetaType::HTile) {
            static constexpr u32 ZmaskUncompressed = 0xf;
            runtime.FillBuffer(arena, arena->Offset(device_addr), size, ZmaskUncompressed);
            NoteGpuBufferWrite(device_addr, size);
            return true;
        } else if (meta->type == TextureCache::MetaType::CMask) {
            const auto expanded_value = CmaskColorExpandedValue(meta->num_samples);
            if (!expanded_value) {
                LOG_WARNING(Render_Vulkan,
                            "Unsupported CMask sample count: address={:#x}, size={:#x}, "
                            "samples={}, owner={}:{}",
                            device_addr, size, meta->num_samples, meta->owner_id.index,
                            meta->owner_uid);
                return false;
            }
            runtime.FillBuffer(arena, arena->Offset(device_addr), size, *expanded_value);
            NoteGpuBufferWrite(device_addr, size);
            return true;
        } else {
            LOG_WARNING(Render_Vulkan, "Unhandled metadata type {}",
                        magic_enum::enum_name(meta->type));
        }
    }
    const ImageId image_id = texture_cache.FindImageFromRange(device_addr, size);
    if (!image_id) {
        return false;
    }
    Image& image = texture_cache.GetImage(image_id);
    ASSERT_MSG(device_addr == image.info.ResidentAddress(),
               "Texel buffer aliases image subresources {:x} : {:x}", device_addr,
               image.info.ResidentAddress());
    const u64 arena_offset = arena->Offset(device_addr);
    const u32 resident_offset = image.info.resident_offset;
    boost::container::small_vector<vk::BufferImageCopy, 8> buffer_copies;
    for (u32 mip = image.info.base_level; mip < image.info.resources.levels; mip++) {
        const auto& mip_info = image.info.mips_layout[mip];
        const u32 rel_offset = mip_info.offset - resident_offset;
        const u32 width = std::max(image.info.size.width >> mip, 1u);
        const u32 height = std::max(image.info.size.height >> mip, 1u);
        const u32 depth = std::max(image.info.size.depth >> mip, 1u);
        if (arena_offset + rel_offset + mip_info.size > arena->size_bytes) {
            break;
        }
        buffer_copies.push_back(vk::BufferImageCopy{
            .bufferOffset = rel_offset,
            .bufferRowLength = mip_info.pitch,
            .bufferImageHeight = mip_info.height,
            .imageSubresource{
                .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = mip,
                .baseArrayLayer = 0,
                .layerCount = image.info.resources.layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {width, height, depth},
        });
    }
    if (buffer_copies.empty()) {
        return false;
    }
    auto& tile_manager = texture_cache.GetTileManager();
    tile_manager.TileImage(image, buffer_copies, arena, arena_offset);
    InvalidateC52fDedupRange(device_addr, size);
    return true;
}

void BufferCache::SubmitPendingArenaBinds(Vulkan::SubmitInfo& info) {
    if (pending_async_rb_wait_tick_ > 0) {
        if (!async_rb_semaphore_.IsFree(pending_async_rb_wait_tick_)) {
            async_rb_semaphore_.Refresh();
        }
        if (!async_rb_semaphore_.IsFree(pending_async_rb_wait_tick_)) {
            if (info.num_wait_semas < info.wait_semas.size()) {
                info.AddWait(async_rb_semaphore_.Handle(), pending_async_rb_wait_tick_);
            } else {
                async_rb_semaphore_.Wait(pending_async_rb_wait_tick_);
            }
        }
        pending_async_rb_wait_tick_ = 0;
    }
    if (pending_binds.empty()) {
        return;
    }

    std::vector<vk::SparseBufferMemoryBindInfo> buffer_binds;
    buffer_binds.reserve(pending_binds.size());

    for (const auto& binds : pending_binds) {
        buffer_binds.emplace_back(vk::SparseBufferMemoryBindInfo{
            .buffer = binds.arena->Handle(),
            .bindCount = static_cast<u32>(binds.binds.size()),
            .pBinds = binds.binds.data(),
        });
    }

    const u64 signal_tick = memory_semaphore.NextTick();
    const auto signal_sema = memory_semaphore.Handle();

    const vk::TimelineSemaphoreSubmitInfo timeline_si = {
        .signalSemaphoreValueCount = 1u,
        .pSignalSemaphoreValues = &signal_tick,
    };

    const vk::BindSparseInfo sparse_info = {
        .pNext = &timeline_si,
        .bufferBindCount = static_cast<u32>(buffer_binds.size()),
        .pBufferBinds = buffer_binds.data(),
        .signalSemaphoreCount = 1u,
        .pSignalSemaphores = &signal_sema,
    };

    info.AddWait(signal_sema, signal_tick);
    vk::Result submit_result{};
    {
        std::scoped_lock lk{Vulkan::Scheduler::submit_mutex};
        submit_result = instance.GetGraphicsQueue().bindSparse(sparse_info);
    }
    ASSERT_MSG(submit_result != vk::Result::eErrorDeviceLost, "Device lost during submit");

    pending_binds.clear();
}

bool BufferCache::OnCacheThread() const noexcept {
    if (cache_cmd_sink_.ctx) {
        return cache_cmd_sink_.on_thread(cache_cmd_sink_.ctx);
    }
    return liverpool->OnGpuThread();
}

void BufferCache::SendCacheCommandSync(Common::UniqueFunction<void> fn) const {
    if (cache_cmd_sink_.ctx) {
        cache_cmd_sink_.send_sync(cache_cmd_sink_.ctx, std::move(fn));
        return;
    }
    liverpool->SendCommand<true>(std::move(fn));
}

void BufferCache::SendCacheCommandAsync(Common::UniqueFunction<void> fn) const {
    if (cache_cmd_sink_.ctx) {
        cache_cmd_sink_.send_async(cache_cmd_sink_.ctx, std::move(fn));
        return;
    }
    liverpool->SendCommand(std::move(fn));
}

} // namespace VideoCore
