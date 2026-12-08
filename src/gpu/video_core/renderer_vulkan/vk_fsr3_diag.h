// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan::Fsr3Diag {

inline constexpr u64 kHashDepthLinearize = 0x000000000dac375bULL;
inline constexpr u64 kHashGenLinFloatDepth = 0x000000006809cccbULL;
inline constexpr u64 kHashVelocityGen = 0x000000002a0823d9ULL;
inline constexpr u64 kHashVelocityGenComposite = 0x0000000010d1c6abULL;
inline constexpr u64 kHashTaaApply = 0x000000004595ddd5ULL;
inline constexpr u64 kHashTaaApplyUpsample = 0x00000000282474e9ULL;
inline constexpr u64 kHashTaaSharpen = 0x0000000017f7e64aULL;

enum class MarkerKind : u8 {
    Push = 0,
    Pop = 1,
    Set = 2,
};

struct ImageSlotReport {
    u32 slot_index{};
    bool valid{};
    bool is_storage{};
    bool is_written{};
    bool is_depth{};
    VAddr guest_address{};
    vk::Format vk_format{vk::Format::eUndefined};
    vk::ImageLayout layout{vk::ImageLayout::eUndefined};
    u32 width{};
    u32 height{};
    u32 samples{1};
    u64 vk_image{};
    u32 tsharp_w{};
    u32 tsharp_h{};
    u32 tsharp_df{};
    u32 tsharp_nf{};
};

struct BufferSlotReport {
    u32 slot_index{};
    u8 pre_kind{};
    u8 special_type{};
    bool is_written{};
    VAddr address{};
    u32 size{};
    u32 stride{};
    u8 push_offset{};
};

struct StageSnapshot {
    u64 frame_num{};
    u64 pgm_hash{};
    bool is_compute{};
    u32 dim_x{};
    u32 dim_y{};
    u32 dim_z{};
    u32 threads_x{};
    u32 threads_y{};
    u32 threads_z{};

    u32 num_images{};
    std::array<ImageSlotReport, 16> images{};

    ImageSlotReport rt0{};
    ImageSlotReport rt1{};
    ImageSlotReport db{};

    u32 num_buffers{};
    std::array<BufferSlotReport, 8> buffers{};

    u32 cb0_dword_count{};
    std::array<u32, 128> cb0_dwords{};
    VAddr cb0_address{};
    u32 cb0_size{};

    u32 cb1_dword_count{};
    std::array<u32, 32> cb1_dwords{};
    VAddr cb1_address{};
    u32 cb1_size{};
};

/// Returns the diagnostic verbosity level parsed once from RC_FSR3_DIAG (0 = disabled).
int Mode() noexcept;

inline bool IsEnabled() noexcept {
    return Mode() > 0;
}

/// Returns true if the given shader hash is tracked for FSR 3.1 pipeline diagnostics.
bool IsTrackedHash(u64 pgm_hash) noexcept;

/// Checks whether the current shader or active guest marker should be inspected right now.
bool ShouldInspectStage(u64 pgm_hash) noexcept;

/// Records a guest Push/Pop/Set marker replayed in command submission order.
void OnGuestMarker(MarkerKind kind, std::string_view label);

/// Called once per frame boundary (on tick/submit replay) to manage sampling cadence.
void OnFrameBoundary(u64 frame_num);

/// Records and logs (subject to sampling cadence) a snapshot of a tracked draw/dispatch.
void RecordStage(const StageSnapshot& snap);

/// Returns true when RC_FSR3_SYNC=1 is enabled.
bool SyncModeEnabled() noexcept;

/// Increments the active FSR3 dispatch counter (after a handled TAA Apply pass).
void NotifyFsr3Dispatch() noexcept;

/// Returns the total handled FSR3 TAA Apply dispatches so far.
u64 CurrentFsr3Dispatch() noexcept;

/// Returns true when RC_FSR3_SYNC=1 and at least 1 FSR3 dispatch has started.
bool ShouldPostFsr3Sync() noexcept;

/// Appends a lightweight flight-recorder event (active when FSR3 or FSR3 diag/sync is enabled).
void RecordTrace(const char* tag, u64 hash = 0, u32 a0 = 0, u32 a1 = 0, u32 a2 = 0) noexcept;

/// Dumps recent flight-recorder events to stderr on Device Lost.
void DumpTraceRing(const char* reason) noexcept;

} // namespace Vulkan::Fsr3Diag
