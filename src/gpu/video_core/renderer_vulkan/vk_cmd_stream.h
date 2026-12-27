// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <memory>
#include <span>
#include <thread>
#include <vector>

#include "common/types.h"
#include "shader_recompiler/resource.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

class DescriptorHeap;
struct DynamicState;
class Instance;
struct RenderState;
class Scheduler;
struct SubmitInfo;

enum class VkCmdOp : u16 {
    Wrap = 0,
    BeginRendering,
    EndRendering,
    PipelineBarrier2,
    BindPipeline,
    SetVertexInput,
    BindVertexBuffers,
    BindIndexBuffer,
    SetDynamicState,
    PushConstants,
    PushDescriptors,
    BindHeapDescSet,
    ForgetDescLayout,
    Draw,
    DrawIndexed,
    DrawIndirect,
    Dispatch,
    DispatchIndirect,
    CopyBuffer,
    FillBuffer,
    UpdateBuffer,
    CopyBufferToImage,
    CopyImageToBuffer,
    CopyImage,
    ResolveImage,
    ClearColorImage,
    SetViewportScissor,
    ProfStartFrame,
    ProfEndFrame,
    ProfZoneOpen,
    ProfZoneClose,
    ProfTagRp,
    OcclusionEvent,
    DeferFenceAfterOcclusion,
    Submit,
};

struct VkCmdHeader {
    VkCmdOp op;
    u16 flags;
    u32 size; // aligned total packet bytes; 0 reserved for Wrap
};
static_assert(sizeof(VkCmdHeader) == 8);

struct VkDynStateMask {
    static constexpr u32 Viewports = 1u << 0;
    static constexpr u32 Scissors = 1u << 1;
    static constexpr u32 DepthTestEnable = 1u << 2;
    static constexpr u32 DepthWriteEnable = 1u << 3;
    static constexpr u32 DepthCompareOp = 1u << 4;
    static constexpr u32 DepthBoundsTestEnable = 1u << 5;
    static constexpr u32 DepthBounds = 1u << 6;
    static constexpr u32 DepthBiasEnable = 1u << 7;
    static constexpr u32 DepthBias = 1u << 8;
    static constexpr u32 StencilTestEnable = 1u << 9;
    static constexpr u32 StencilFrontOps = 1u << 10;
    static constexpr u32 StencilBackOps = 1u << 11;
    static constexpr u32 StencilBothOps = 1u << 12;
    static constexpr u32 StencilFrontRef = 1u << 13;
    static constexpr u32 StencilBackRef = 1u << 14;
    static constexpr u32 StencilBothRef = 1u << 15;
    static constexpr u32 StencilFrontWriteMask = 1u << 16;
    static constexpr u32 StencilBackWriteMask = 1u << 17;
    static constexpr u32 StencilBothWriteMask = 1u << 18;
    static constexpr u32 StencilFrontCompareMask = 1u << 19;
    static constexpr u32 StencilBackCompareMask = 1u << 20;
    static constexpr u32 StencilBothCompareMask = 1u << 21;
    static constexpr u32 PrimitiveRestartEnable = 1u << 22;
    static constexpr u32 RasterizerDiscardEnable = 1u << 23;
    static constexpr u32 CullMode = 1u << 24;
    static constexpr u32 FrontFace = 1u << 25;
    static constexpr u32 BlendConstants = 1u << 26;
    static constexpr u32 ColorWriteMasks = 1u << 27;
    static constexpr u32 LineWidth = 1u << 28;
    static constexpr u32 FeedbackLoopEnable = 1u << 29;
};

class VkCmdStream {
public:
    static constexpr u64 kCapacity = 16ull << 20; // 16 MiB binary POD ring
    static constexpr u32 kMaxPacketBytes = 512u << 10;
    static constexpr u64 kWakeBatchBytes = 32u << 10;

    VkCmdStream(const Instance& instance, Scheduler& scheduler, u32 spin_us);
    ~VkCmdStream();

    VkCmdStream(const VkCmdStream&) = delete;
    VkCmdStream& operator=(const VkCmdStream&) = delete;

    void PushBeginRendering(const RenderState& state);
    void PushEndRendering();
    void PushPipelineBarrier2(const vk::MemoryBarrier2* mem,
                              std::span<const vk::BufferMemoryBarrier2> bufs,
                              std::span<const vk::ImageMemoryBarrier2> imgs,
                              vk::DependencyFlags dep_flags = {});
    void PushBindPipeline(vk::PipelineBindPoint bind_point, vk::Pipeline pipeline);
    void PushSetVertexInput(
        std::span<const vk::VertexInputBindingDescription2EXT> bindings,
        std::span<const vk::VertexInputAttributeDescription2EXT> attributes);
    void PushBindVertexBuffers(bool is_dyn, std::span<const vk::Buffer> buffers,
                               std::span<const vk::DeviceSize> offsets,
                               std::span<const vk::DeviceSize> sizes,
                               std::span<const vk::DeviceSize> strides);
    void PushBindIndexBuffer(bool is_maint5, vk::Buffer buffer, vk::DeviceSize offset,
                             vk::DeviceSize size, vk::IndexType index_type);
    void PushDynamicState(DynamicState& state, u64& color_write_mask_skips);
    void PushConstants(bool direct_push, vk::PipelineBindPoint bind_point,
                       vk::PipelineLayout layout, vk::ShaderStageFlags stage_flags,
                       const Shader::PushData& push_data);
    void PushDescriptors(bool direct_push, vk::PipelineBindPoint bind_point,
                         vk::PipelineLayout layout, vk::ShaderStageFlags stage_flags,
                         std::span<const vk::WriteDescriptorSet> writes);
    void PushBindHeapDescSet(DescriptorHeap* heap, vk::DescriptorSetLayout desc_layout,
                             vk::PipelineLayout pipeline_layout, vk::PipelineBindPoint bind_point,
                             u64 logical_tick, std::span<const vk::WriteDescriptorSet> writes);
    void PushForgetDescLayout(DescriptorHeap* heap, vk::DescriptorSetLayout desc_layout);
    void PushDraw(u32 num_indices, u32 num_instances, u32 vertex_offset, u32 instance_offset);
    void PushDrawIndexed(u32 num_indices, u32 num_instances, u32 first_index, s32 vertex_offset,
                         u32 instance_offset);
    void PushDrawIndirect(bool is_indexed, bool has_count, vk::Buffer buffer, u64 offset,
                          vk::Buffer count_buffer, u64 count_offset, u32 max_count, u32 stride);
    void PushDispatch(u32 dim_x, u32 dim_y, u32 dim_z);
    void PushDispatchIndirect(vk::Buffer buffer, u64 offset);
    void PushCopyBuffer(vk::Buffer src, vk::Buffer dst, std::span<const vk::BufferCopy> copies);
    void PushFillBuffer(vk::Buffer dst, u64 offset, u64 size, u32 value);
    void PushUpdateBuffer(vk::Buffer dst, u64 offset, u32 size, const void* data);
    void PushCopyBufferToImage(vk::Buffer src, vk::Image dst, vk::ImageLayout layout,
                               std::span<const vk::BufferImageCopy> regions);
    void PushCopyImageToBuffer(vk::Image src, vk::ImageLayout layout, vk::Buffer dst,
                               std::span<const vk::BufferImageCopy> regions);
    void PushCopyImage(vk::Image src, vk::ImageLayout src_layout, vk::Image dst,
                       vk::ImageLayout dst_layout, std::span<const vk::ImageCopy> regions);
    void PushResolveImage(vk::Image src, vk::ImageLayout src_layout, vk::Image dst,
                          vk::ImageLayout dst_layout, std::span<const vk::ImageResolve> regions);
    void PushClearColorImage(vk::Image image, vk::ImageLayout layout,
                             const vk::ClearColorValue& color,
                             std::span<const vk::ImageSubresourceRange> ranges);
    void PushSetViewportScissor(const vk::Viewport& viewport, const vk::Rect2D& scissor);
    void PushProfStartFrame();
    void PushProfEndFrame(u64 end_tick);
    void PushProfZoneOpen(u32 zone_idx, u8 kind, u64 hash, u32 extra);
    void PushProfZoneClose(u32 zone_idx);
    void PushProfTagRp(u64 ps_hash);
    void PushOcclusionEvent(VAddr address, u32 pairs);
    void PushDeferFenceAfterOcclusion(u64 seq, u64 write_addr, u64 write_data, u32 write_bytes,
                                      bool signal_irq);
    void PushSubmit(const SubmitInfo& info, u64 signal_tick, u8 reason);

    /// Producer (`CP`): wait until `VkBackend` has drained all queued packets and is parked.
    void SyncAndPark();
    /// Producer (`CP`): release a previously parked `VkBackend` so async consumption resumes.
    void Unpark();
    /// Any waiter thread: ensure `VkBackend` has executed `vkQueueSubmit` for `tick`.
    void WaitSubmitted(u64 tick);

    [[nodiscard]] u64 SubmittedTick() const noexcept {
        return submitted_tick_.load(std::memory_order_acquire);
    }
    void NoteDirectSubmit(u64 tick) noexcept {
        u64 prev = submitted_tick_.load(std::memory_order_relaxed);
        while (prev < tick &&
               !submitted_tick_.compare_exchange_weak(prev, tick, std::memory_order_release)) {
        }
        submitted_tick_.notify_all();
    }
    [[nodiscard]] bool IsParked() const noexcept {
        return is_parked_;
    }

private:
    static constexpr u32 Align8(u32 bytes) noexcept {
        return (bytes + 7u) & ~7u;
    }

    u8* BeginPacket(VkCmdOp op, u32 payload_bytes, u16 flags = 0);
    void CommitPacket(u32 aligned_total, bool wake_now = false);
    void WakeConsumer();
    void WaitForSpace(u64 at, u64 needed);
    void PushDescriptorCommand(VkCmdOp op, u16 flags, const void* meta, u32 meta_bytes,
                               std::span<const vk::WriteDescriptorSet> writes);

    void WorkerLoop(std::stop_token stoken);
    void ExecutePacket(const VkCmdHeader* header, const u8* payload);

    const Instance& instance_;
    Scheduler& scheduler_;
    u32 spin_us_;
    std::unique_ptr<u8[]> ring_;

    // Producer-confined (CP thread). Kept off consumer cache lines.
    alignas(64) u64 head_{0};
    u64 cached_tail_{0};
    u64 last_woke_head_{0};
    u32 pending_total_{0};
    u64 park_gen_{0};
    bool is_parked_{false};

    // Shared synchronization between CP and VkBackend.
    alignas(64) std::atomic<u64> published_head_{0};
    alignas(64) std::atomic<u64> consumed_tail_{0};
    alignas(64) std::atomic<u64> submitted_tick_{0};
    alignas(64) std::atomic<u32> wake_seq_{0};
    std::atomic<bool> sleeping_{false};
    alignas(64) std::atomic<u64> want_park_gen_{0};
    std::atomic<u64> park_target_head_{0};
    std::atomic<u64> ack_park_gen_{0};
    std::atomic<bool> stop_{false};

    // Consumer-confined scratch arrays (`VkBackend` thread only).
    std::vector<vk::WriteDescriptorSet> scratch_writes_;

    std::jthread worker_;
};

} // namespace Vulkan
