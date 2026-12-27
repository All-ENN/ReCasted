// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <queue>
#include <semaphore>
#include <thread>
#include <type_traits>

#include "common/cpu_pause.h"
#include "common/types.h"
#include "common/unique_function.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/amdgpu/regs.h"
#include "video_core/amdgpu/regs_blocks.h"
#include "video_core/amdgpu/resource.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

class ComputePipeline;
class GraphicsPipeline;
class Rasterizer;

enum class CpStageOp : u16 {
    Wrap = 0,
    SealFrontChunk,
    SyncRtRegs,
    SyncDynRegs,
    Draw,
    DrawIndirect,
    Dispatch,
    DispatchIndirect,
    FilterAction,
    DmaFillBuffer,
    DmaCopyBuffer,
    OnFence,
    OcclusionEvent,
    DeferFenceAfterOcclusion,
    Flush,
    TickFrame,
    BumpMegaSyncEpoch,
    ScopeMarker,
    RunSync,
};

struct CpStageHeader {
    CpStageOp op;
    u16 flags;
    u32 size; // aligned total packet bytes; 0 reserved for Wrap
};
static_assert(sizeof(CpStageHeader) == 8);

consteval u32 CountRegBlockWords(const auto& blocks) {
    u32 words = 0;
    for (const auto& blk : blocks) {
        words += blk.count;
    }
    return words;
}

inline constexpr u32 kRtBlockWords = CountRegBlockWords(AmdGpu::kRtRegBlocks);
inline constexpr u32 kDynBlockWords = CountRegBlockWords(AmdGpu::kDynRegBlocks);
inline constexpr u64 kInvalidFrontOffset = ~u64{0};

struct alignas(8) CpRtRegsPayload {
    u64 gfx_stamp;
    u64 rt_stamp;
    std::array<u32, kRtBlockWords> rt_words;
    u32 color_control;
    u32 depth_control;
    u32 depth_render_override;
    u32 color_shader_mask;
    std::array<AmdGpu::CbDbExtent, AmdGpu::NUM_COLOR_BUFFERS> last_cb_extent;
    AmdGpu::CbDbExtent last_db_extent;
    u32 pad;
};
static_assert(std::is_trivially_copyable_v<CpRtRegsPayload>);

struct alignas(8) CpDynRegsPayload {
    u64 gfx_stamp;
    u64 dyn_stamp;
    std::array<u32, kDynBlockWords> dyn_words;
    u64 ta_bc_base_raw;
    u32 vgt_instance_step_rate_0;
    u32 vgt_instance_step_rate_1;
};
static_assert(std::is_trivially_copyable_v<CpDynRegsPayload>);

struct alignas(8) CpSealFrontChunkPayload {
    u64 chunk_seq;
};
static_assert(std::is_trivially_copyable_v<CpSealFrontChunkPayload>);

struct alignas(8) CpVtxGuest {
    u64 base_address;
    u32 bsize;
    u32 stride;
};
static_assert(std::is_trivially_copyable_v<CpVtxGuest>);

struct alignas(8) CpVtxRange {
    u64 base_address;
    u64 end_address;
    u64 front_offset; // kInvalidFrontOffset when not pre-copied
    u64 clamped_size;
};
static_assert(std::is_trivially_copyable_v<CpVtxRange>);

struct alignas(8) CpPreBufferSlot {
    enum class Kind : u8 {
        Null = 0,
        PreCopied = 1,
        Resolve = 2,
        Special = 3,
    };
    Kind kind;
    u8 special_type;
    u8 is_written;
    u8 is_formatted;
    u8 is_dma;
    u8 pre_clamped;
    u8 pad[2];
    u32 stride;
    u32 size;
    u64 address;
    u64 front_offset;
    std::array<u32, 4> vsharp_raw;
};
static_assert(std::is_trivially_copyable_v<CpPreBufferSlot>);

struct alignas(8) CpPreImageSlot {
    std::array<u32, 8> tsharp_raw;
};
static_assert(std::is_trivially_copyable_v<CpPreImageSlot>);

struct alignas(8) CpPreSamplerSlot {
    std::array<u32, 4> ssharp_raw;
};
static_assert(std::is_trivially_copyable_v<CpPreSamplerSlot>);

struct alignas(8) CpHleCopyCtrl {
    u32 dst_idx;
    u32 src_idx;
    u32 end;
};
static_assert(std::is_trivially_copyable_v<CpHleCopyCtrl>);

struct alignas(8) CpDrawPayload {
    const GraphicsPipeline* pipeline;
    u64 gfx_stamp;
    u64 index_base_address;
    u64 index_clamped_address;
    u64 index_front_offset;
    u32 index_clamped_size;
    u32 index_offset;
    u32 max_index_size;
    u32 num_indices_reg;
    u32 index_buffer_type_raw;
    u32 num_indices;
    u32 num_instances;
    u32 vertex_offset;
    u32 instance_offset;
    u32 first_index;
    u32 auto_vertex_limit;
    u8 is_indexed;
    u8 index_clamped_ok;
    u8 has_vtx_input;
    u8 num_vtx_bindings;
    u8 num_vtx_attribs;
    u8 num_vtx_guest;
    u8 num_vtx_ranges;
    u8 pad0;
    u16 num_buf_slots;
    u16 num_img_slots;
    u16 num_smp_slots;
    u16 pad1;
};
static_assert(std::is_trivially_copyable_v<CpDrawPayload>);

struct alignas(8) CpDrawIndirectPayload {
    const GraphicsPipeline* pipeline;
    u64 gfx_stamp;
    u64 arg_address;
    u64 count_address;
    u64 index_base_address;
    u32 max_index_size;
    u32 num_indices_reg;
    u32 index_buffer_type_raw;
    u32 offset;
    u32 stride;
    u32 max_count;
    u32 auto_vertex_limit;
    u8 is_indexed;
    u8 has_vtx_input;
    u8 num_vtx_bindings;
    u8 num_vtx_attribs;
    u8 num_vtx_guest;
    u8 num_vtx_ranges;
    u16 num_buf_slots;
    u16 num_img_slots;
    u16 num_smp_slots;
    u32 pad0;
};
static_assert(std::is_trivially_copyable_v<CpDrawIndirectPayload>);

struct alignas(8) CpDispatchPayload {
    const ComputePipeline* pipeline;
    AmdGpu::ComputeProgram cs_program;
    u32 hle_ctrl_count;
    u16 num_buf_slots;
    u16 num_img_slots;
    u16 num_smp_slots;
    u8 is_hle_copy;
    u8 pad[5];
    u64 c52f_seq;
};
static_assert(std::is_trivially_copyable_v<CpDispatchPayload>);

struct alignas(8) CpDispatchIndirectPayload {
    const ComputePipeline* pipeline;
    AmdGpu::ComputeProgram cs_program;
    u64 address;
    u32 offset;
    u32 size;
    u16 num_buf_slots;
    u16 num_img_slots;
    u16 num_smp_slots;
    u16 pad;
};
static_assert(std::is_trivially_copyable_v<CpDispatchIndirectPayload>);

struct alignas(8) CpDmaFillPayload {
    u64 address;
    u32 num_bytes;
    u32 value;
    u8 is_gds;
    u8 pad[7];
};
static_assert(std::is_trivially_copyable_v<CpDmaFillPayload>);

struct alignas(8) CpDmaCopyPayload {
    u64 dst;
    u64 src;
    u32 num_bytes;
    u8 dst_gds;
    u8 src_gds;
    u8 pad[2];
};
static_assert(std::is_trivially_copyable_v<CpDmaCopyPayload>);

struct alignas(8) CpDeferFencePayload {
    u64 seq;
    u64 write_addr;
    u64 write_data;
    u32 write_bytes;
    u8 flush_occl;
    u8 signal_irq;
    u8 pad[2];
};
static_assert(std::is_trivially_copyable_v<CpDeferFencePayload>);

struct alignas(8) CpFlushPayload {
    u8 reason;
    u8 end_frame_prof;
    u8 pad[6];
};
static_assert(std::is_trivially_copyable_v<CpFlushPayload>);

struct alignas(8) CpOcclusionEventPayload {
    VAddr address;
    u32 pairs;
    u32 pad;
};
static_assert(std::is_trivially_copyable_v<CpOcclusionEventPayload>);

struct SyncWaiter {
    std::atomic<u32> state{0}; // 0=busy, 1=waiting, 2=done
    std::binary_semaphore sem{0};

    void NotifyDone() noexcept {
        if (state.exchange(2u, std::memory_order_acq_rel) == 1u) {
            sem.release();
        }
    }

    void WaitSpinFirst() noexcept {
        for (u32 spin = 0; spin < 1024; ++spin) {
            if (state.load(std::memory_order_acquire) == 2u) {
                return;
            }
            Common::CpuPause();
        }
        u32 expected = 0u;
        if (state.compare_exchange_strong(expected, 1u, std::memory_order_acq_rel)) {
            sem.acquire();
        }
    }
};

struct alignas(8) CpRunSyncPayload {
    void (*fn)(void*);
    void* arg;
    SyncWaiter* waiter;
};
static_assert(std::is_trivially_copyable_v<CpRunSyncPayload>);

struct alignas(8) CpScopeMarkerPayload {
    u8 kind; // 0 = Begin, 1 = End, 2 = Insert, 3 = InsertColor
    u8 from_guest;
    u16 pad;
    u32 color;
    u32 len;
};
static_assert(std::is_trivially_copyable_v<CpScopeMarkerPayload>);

/// Binary POD SPSC ring + priority CacheCommandQueue driving rcgpu:CacheWorker (CP-Cache).
class CpStageStream {
public:
    static constexpr u64 kCapacity = 16ull << 20; // 16 MiB
    static constexpr u32 kMaxPacketBytes = 512u << 10;
    static constexpr u64 kWakeBatchBytes = 16u << 10;

    using BeforeWaitFn = void (*)(void*);

    CpStageStream(Rasterizer& rasterizer, u32 spin_us, BeforeWaitFn before_wait,
                  void* before_wait_user);
    ~CpStageStream();

    CpStageStream(const CpStageStream&) = delete;
    CpStageStream& operator=(const CpStageStream&) = delete;

    // --- Producer (CP-Front) API ---
    u8* BeginPacket(CpStageOp op, u32 payload_bytes, u16 flags = 0);
    void CommitPacket(bool wake_now = false);
    void PublishAndWake();
    void WakeFromAnyThread();

    void RunSync(void (*fn)(void*), void* arg);
    void SyncAndPark();
    void Unpark();
    void WaitDrained();

    // --- Priority Cache Command Queue (VEH, Readback, Unmap, etc.) ---
    template <bool wait_done = false>
    void EnqueueCacheCommand(Common::UniqueFunction<void> fn) {
        if constexpr (wait_done) {
            if (before_wait_) {
                before_wait_(before_wait_user_);
            }
            SyncWaiter waiter{};
            {
                std::scoped_lock lk{cmd_mutex_};
                cmd_queue_.emplace([&waiter, &fn] {
                    fn();
                    waiter.NotifyDone();
                });
                pending_cmds_.fetch_add(1, std::memory_order_seq_cst);
            }
            WakeFromAnyThread();
            waiter.WaitSpinFirst();
        } else {
            {
                std::scoped_lock lk{cmd_mutex_};
                cmd_queue_.emplace(std::move(fn));
                pending_cmds_.fetch_add(1, std::memory_order_seq_cst);
            }
            WakeFromAnyThread();
        }
    }

    struct PerfStats {
        u64 worker_active_ticks{};
        u64 worker_sleep_ticks{};
        u64 wait_space_count{};
        u64 wait_space_ticks{};
        u64 sync_wait_count{};
        u64 sync_wait_ticks{};
        u64 packets_executed{};
        u64 commands_executed{};
    };
    PerfStats DrainPerfStats() noexcept;

    [[nodiscard]] u64 TotalSleepTicks() const noexcept {
        return total_sleep_ticks_.load(std::memory_order_relaxed);
    }

    [[nodiscard]] bool IsParked() const noexcept {
        return is_parked_;
    }

private:
    static constexpr u32 Align8(u32 bytes) noexcept {
        return (bytes + 7u) & ~7u;
    }

    void WaitForSpace(u64 at, u64 needed);
    void DrainCacheCommands();
    void WorkerLoop(std::stop_token stoken);

    Rasterizer& rasterizer_;
    u32 spin_us_;
    BeforeWaitFn before_wait_;
    void* before_wait_user_;
    std::unique_ptr<u8[]> ring_;

    // Producer-local state (CP-Front)
    u64 head_{0};
    u64 cached_tail_{0};
    u64 last_woke_head_{0};
    u32 pending_total_{0};
    u64 park_gen_{0};
    bool is_parked_{false};

    // Producer telemetry
    u64 prod_wait_space_count_{0};
    u64 prod_wait_space_ticks_{0};
    u64 prod_sync_wait_count_{0};
    u64 prod_sync_wait_ticks_{0};

    // Shared ring cursors & wakeup
    alignas(64) std::atomic<u64> published_head_{0};
    alignas(64) std::atomic<u64> consumed_tail_{0};
    alignas(64) std::atomic<u32> wake_seq_{0};
    std::atomic<bool> sleeping_{false};
    std::atomic<bool> worker_idle_{true};
    std::atomic<u32> drain_waiters_{0};
    std::atomic<bool> ready_{false};
    std::atomic<bool> stop_{false};

    alignas(64) std::atomic<u64> want_park_gen_{0};
    std::atomic<u64> ack_park_gen_{0};
    std::atomic<u64> park_target_head_{0};

    // Priority CacheCommandQueue (MPSC -> CP-Cache)
    alignas(64) std::mutex cmd_mutex_{};
    std::queue<Common::UniqueFunction<void>> cmd_queue_{};
    std::atomic<u32> pending_cmds_{0};

    // Worker telemetry
    alignas(64) std::atomic<u64> stat_active_ticks_{0};
    std::atomic<u64> stat_sleep_ticks_{0};
    std::atomic<u64> total_sleep_ticks_{0};
    std::atomic<u64> stat_packets_{0};
    std::atomic<u64> stat_commands_{0};

    std::jthread worker_;
};

} // namespace Vulkan
