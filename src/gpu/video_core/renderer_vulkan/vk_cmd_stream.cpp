// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/renderer_vulkan/vk_cmd_stream.h"

#include <algorithm>
#include <chrono>
#include "common/arch.h"
#include "common/assert.h"
#include "common/cpu_pause.h"
#include "common/thread.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_resource_pool.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan {

namespace {

struct WriteDescStub {
    u32 dst_binding;
    u32 dst_array_element;
    u32 descriptor_count;
    vk::DescriptorType descriptor_type;
    u32 payload_offset;
};
static_assert(std::is_trivially_copyable_v<WriteDescStub>);

struct alignas(8) PipelineBarrierMeta {
    u32 dep_flags;
    u16 num_bufs;
    u16 num_imgs;
    u8 has_mem;
    u8 pad[7];
};
static_assert(sizeof(PipelineBarrierMeta) == 16);

struct BindPipelinePayload {
    vk::PipelineBindPoint bind_point;
    vk::Pipeline handle;
};

struct alignas(8) SetVertexInputMeta {
    u32 num_bindings;
    u32 num_attribs;
};

struct alignas(8) BindVertexBuffersMeta {
    u8 is_dyn;
    u8 count;
    u16 pad0;
    u32 pad1;
};

struct BindIndexBufferPayload {
    vk::Buffer buffer;
    vk::DeviceSize offset;
    vk::DeviceSize size;
    vk::IndexType index_type;
    u8 is_maint5;
};

struct PushConstantsPayload {
    vk::PipelineLayout layout;
    vk::PipelineBindPoint bind_point;
    vk::ShaderStageFlags stage_flags;
    u8 direct_push;
    Shader::PushData push_data;
};

struct alignas(8) PushDescMeta {
    vk::PipelineLayout layout;
    vk::PipelineBindPoint bind_point;
    vk::ShaderStageFlags stage_flags;
    u16 num_writes;
    u16 num_bufs;
    u16 num_imgs;
    u16 num_texels;
    u8 direct_push;
};

struct alignas(8) BindHeapDescMeta {
    DescriptorHeap* heap;
    vk::DescriptorSetLayout desc_layout;
    vk::PipelineLayout pipeline_layout;
    vk::PipelineBindPoint bind_point;
    u64 logical_tick;
    u16 num_writes;
    u16 num_bufs;
    u16 num_imgs;
    u16 num_texels;
};

struct ForgetDescLayoutPayload {
    DescriptorHeap* heap;
    vk::DescriptorSetLayout layout;
};

struct DrawPayload {
    u32 num_indices;
    u32 num_instances;
    u32 vertex_offset;
    u32 instance_offset;
};

struct DrawIndexedPayload {
    u32 num_indices;
    u32 num_instances;
    u32 first_index;
    s32 vertex_offset;
    u32 instance_offset;
};

struct DrawIndirectPayload {
    vk::Buffer buffer;
    u64 offset;
    vk::Buffer count_buffer;
    u64 count_offset;
    u32 max_count;
    u32 stride;
    u8 is_indexed;
    u8 has_count;
};

struct DispatchPayload {
    u32 dim_x;
    u32 dim_y;
    u32 dim_z;
};

struct DispatchIndirectPayload {
    vk::Buffer buffer;
    u64 offset;
};

struct alignas(8) CopyBufferMeta {
    vk::Buffer src;
    vk::Buffer dst;
    u32 count;
    u32 pad;
};

struct FillBufferPayload {
    vk::Buffer dst;
    u64 offset;
    u64 size;
    u32 value;
};

struct alignas(8) UpdateBufferMeta {
    vk::Buffer dst;
    u64 offset;
    u32 size;
    u32 pad;
};

struct alignas(8) CopyBufImgMeta {
    vk::Buffer buffer;
    vk::Image image;
    vk::ImageLayout layout;
    u32 count;
};
static_assert(sizeof(CopyBufImgMeta) % 8 == 0);

struct alignas(8) CopyImageMeta {
    vk::Image src;
    vk::Image dst;
    vk::ImageLayout src_layout;
    vk::ImageLayout dst_layout;
    u32 count;
    u32 pad;
};
static_assert(sizeof(CopyImageMeta) % 8 == 0);

struct alignas(8) ClearColorImageMeta {
    vk::Image image;
    vk::ImageLayout layout;
    u32 count;
    std::array<u32, 4> color;
};
static_assert(sizeof(ClearColorImageMeta) % 8 == 0);

struct SetViewportScissorPayload {
    vk::Viewport viewport;
    vk::Rect2D scissor;
};

struct alignas(8) SetDynStateHeader {
    u32 mask;
    u8 bool_bits;
    u8 vp_cnt;
    u8 sc_cnt;
    u8 pad;
};
static_assert(sizeof(SetDynStateHeader) == 8);
static_assert(sizeof(vk::Viewport) % 8 == 0 && alignof(vk::Viewport) <= 8);
static_assert(sizeof(vk::Rect2D) % 8 == 0 && alignof(vk::Rect2D) <= 8);

struct ProfEndFramePayload {
    u64 end_tick;
};

struct ProfZoneOpenPayload {
    u64 hash;
    u32 zone_idx;
    u32 extra;
    u8 kind;
};

struct ProfZoneClosePayload {
    u32 zone_idx;
};

struct ProfTagRpPayload {
    u64 ps_hash;
};

struct OcclusionEventPayload {
    VAddr address;
    u32 pairs;
};

struct DeferFencePayload {
    u64 seq;
    u64 write_addr;
    u64 write_data;
    u32 write_bytes;
    u8 signal_irq;
};

struct SubmitPayload {
    SubmitInfo info;
    u64 signal_tick;
    u8 reason;
};

constexpr u32 AlignUp8(u32 v) noexcept {
    return (v + 7u) & ~7u;
}

template <typename T>
inline void WritePOD(u8*& dst, const T& v) noexcept {
    static_assert(std::is_trivially_copyable_v<T>);
    std::memcpy(dst, &v, sizeof(T));
    dst += sizeof(T);
}

template <typename T>
inline T ReadPOD(const u8*& src) noexcept {
    static_assert(std::is_trivially_copyable_v<T>);
    T v;
    std::memcpy(&v, src, sizeof(T));
    src += sizeof(T);
    return v;
}

template <typename T>
inline void WriteArray(u8*& dst, const T* data, size_t count) noexcept {
    static_assert(std::is_trivially_copyable_v<T>);
    if (count > 0) {
        std::memcpy(dst, data, count * sizeof(T));
        dst += count * sizeof(T);
    }
}

void CountDescriptorPayloads(std::span<const vk::WriteDescriptorSet> writes, u16& num_bufs,
                             u16& num_imgs, u16& num_texels) {
    num_bufs = 0;
    num_imgs = 0;
    num_texels = 0;
    for (const auto& w : writes) {
        switch (w.descriptorType) {
        case vk::DescriptorType::eUniformBuffer:
        case vk::DescriptorType::eStorageBuffer:
            num_bufs += static_cast<u16>(w.descriptorCount);
            break;
        case vk::DescriptorType::eSampledImage:
        case vk::DescriptorType::eStorageImage:
        case vk::DescriptorType::eCombinedImageSampler:
        case vk::DescriptorType::eSampler:
            num_imgs += static_cast<u16>(w.descriptorCount);
            break;
        case vk::DescriptorType::eUniformTexelBuffer:
        case vk::DescriptorType::eStorageTexelBuffer:
            num_texels += static_cast<u16>(w.descriptorCount);
            break;
        default:
            UNREACHABLE_MSG("Unexpected descriptor type {}", vk::to_string(w.descriptorType));
        }
    }
}

u32 DescriptorPayloadBytes(u16 num_writes, u16 num_bufs, u16 num_imgs, u16 num_texels) noexcept {
    return AlignUp8(static_cast<u32>(num_writes * sizeof(WriteDescStub))) +
           static_cast<u32>(num_bufs * sizeof(vk::DescriptorBufferInfo) +
                            num_imgs * sizeof(vk::DescriptorImageInfo) +
                            num_texels * sizeof(vk::BufferView));
}

void PackDescriptorPayloads(u8* dst, std::span<const vk::WriteDescriptorSet> writes, u16 num_bufs,
                            u16 num_imgs) {
    auto* stubs = reinterpret_cast<WriteDescStub*>(dst);
    dst += AlignUp8(static_cast<u32>(writes.size() * sizeof(WriteDescStub)));
    auto* buf_out = reinterpret_cast<vk::DescriptorBufferInfo*>(dst);
    dst += num_bufs * sizeof(vk::DescriptorBufferInfo);
    auto* img_out = reinterpret_cast<vk::DescriptorImageInfo*>(dst);
    dst += num_imgs * sizeof(vk::DescriptorImageInfo);
    auto* tex_out = reinterpret_cast<vk::BufferView*>(dst);

    u32 boff = 0;
    u32 ioff = 0;
    u32 toff = 0;
    for (size_t i = 0; i < writes.size(); ++i) {
        const auto& w = writes[i];
        u32 poff = 0;
        switch (w.descriptorType) {
        case vk::DescriptorType::eUniformBuffer:
        case vk::DescriptorType::eStorageBuffer:
            poff = boff;
            if (w.descriptorCount > 0) {
                std::memcpy(buf_out + boff, w.pBufferInfo,
                            w.descriptorCount * sizeof(vk::DescriptorBufferInfo));
                boff += w.descriptorCount;
            }
            break;
        case vk::DescriptorType::eSampledImage:
        case vk::DescriptorType::eStorageImage:
        case vk::DescriptorType::eCombinedImageSampler:
        case vk::DescriptorType::eSampler:
            poff = ioff;
            if (w.descriptorCount > 0) {
                std::memcpy(img_out + ioff, w.pImageInfo,
                            w.descriptorCount * sizeof(vk::DescriptorImageInfo));
                ioff += w.descriptorCount;
            }
            break;
        case vk::DescriptorType::eUniformTexelBuffer:
        case vk::DescriptorType::eStorageTexelBuffer:
            poff = toff;
            if (w.descriptorCount > 0) {
                std::memcpy(tex_out + toff, w.pTexelBufferView,
                            w.descriptorCount * sizeof(vk::BufferView));
                toff += w.descriptorCount;
            }
            break;
        default:
            break;
        }
        stubs[i] = WriteDescStub{
            .dst_binding = w.dstBinding,
            .dst_array_element = w.dstArrayElement,
            .descriptor_count = w.descriptorCount,
            .descriptor_type = w.descriptorType,
            .payload_offset = poff,
        };
    }
}

void UnpackDescriptorPayloads(const u8* payload, u16 num_writes, u16 num_bufs, u16 num_imgs,
                              vk::DescriptorSet dst_set,
                              std::vector<vk::WriteDescriptorSet>& scratch) {
    const auto* stubs = reinterpret_cast<const WriteDescStub*>(payload);
    payload += AlignUp8(static_cast<u32>(num_writes * sizeof(WriteDescStub)));
    const auto* buf_infos = reinterpret_cast<const vk::DescriptorBufferInfo*>(payload);
    payload += num_bufs * sizeof(vk::DescriptorBufferInfo);
    const auto* img_infos = reinterpret_cast<const vk::DescriptorImageInfo*>(payload);
    payload += num_imgs * sizeof(vk::DescriptorImageInfo);
    const auto* tex_views = reinterpret_cast<const vk::BufferView*>(payload);

    if (scratch.size() < num_writes) {
        scratch.resize(num_writes);
    }
    for (u16 i = 0; i < num_writes; ++i) {
        const auto& s = stubs[i];
        auto& w = scratch[i];
        w.sType = vk::StructureType::eWriteDescriptorSet;
        w.pNext = nullptr;
        w.dstSet = dst_set;
        w.dstBinding = s.dst_binding;
        w.dstArrayElement = s.dst_array_element;
        w.descriptorCount = s.descriptor_count;
        w.descriptorType = s.descriptor_type;
        w.pBufferInfo = nullptr;
        w.pImageInfo = nullptr;
        w.pTexelBufferView = nullptr;
        switch (s.descriptor_type) {
        case vk::DescriptorType::eUniformBuffer:
        case vk::DescriptorType::eStorageBuffer:
            w.pBufferInfo = buf_infos + s.payload_offset;
            break;
        case vk::DescriptorType::eSampledImage:
        case vk::DescriptorType::eStorageImage:
        case vk::DescriptorType::eCombinedImageSampler:
        case vk::DescriptorType::eSampler:
            w.pImageInfo = img_infos + s.payload_offset;
            break;
        case vk::DescriptorType::eUniformTexelBuffer:
        case vk::DescriptorType::eStorageTexelBuffer:
            w.pTexelBufferView = tex_views + s.payload_offset;
            break;
        default:
            break;
        }
    }
}

} // namespace

VkCmdStream::VkCmdStream(const Instance& instance, Scheduler& scheduler, u32 spin_us)
    : instance_{instance}, scheduler_{scheduler}, spin_us_{spin_us},
      ring_{std::make_unique<u8[]>(kCapacity)} {
    scratch_writes_.resize(128);
    worker_ = std::jthread([this](std::stop_token stoken) { WorkerLoop(stoken); });
}

VkCmdStream::~VkCmdStream() {
    stop_.store(true, std::memory_order_seq_cst);
    worker_.request_stop();
    want_park_gen_.fetch_add(2, std::memory_order_seq_cst);
    want_park_gen_.notify_all();
    wake_seq_.fetch_add(1, std::memory_order_seq_cst);
    wake_seq_.notify_all();
}

void VkCmdStream::WakeConsumer() {
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (sleeping_.load(std::memory_order_relaxed)) {
        wake_seq_.fetch_add(1, std::memory_order_seq_cst);
        wake_seq_.notify_one();
    }
}

void VkCmdStream::WaitForSpace(u64 at, u64 needed) {
    if (at + needed - cached_tail_ <= kCapacity) {
        return;
    }
    published_head_.store(head_, std::memory_order_release);
    WakeConsumer();
    cached_tail_ = consumed_tail_.load(std::memory_order_acquire);
    while (at + needed - cached_tail_ > kCapacity) {
        Common::CpuPause();
        cached_tail_ = consumed_tail_.load(std::memory_order_acquire);
    }
}

u8* VkCmdStream::BeginPacket(VkCmdOp op, u32 payload_bytes, u16 flags) {
    if (is_parked_) {
        Unpark();
    }
    const u32 total = Align8(sizeof(VkCmdHeader) + payload_bytes);
    ASSERT_MSG(total <= kMaxPacketBytes, "VkCmdStream packet too large: {} bytes", total);

    const u64 offset = head_ % kCapacity;
    if (offset + total + sizeof(VkCmdHeader) > kCapacity) {
        const u64 rem = kCapacity - offset;
        WaitForSpace(head_, rem);
        auto* wrap = reinterpret_cast<VkCmdHeader*>(ring_.get() + offset);
        wrap->op = VkCmdOp::Wrap;
        wrap->flags = 0;
        wrap->size = 0;
        head_ += rem;
        published_head_.store(head_, std::memory_order_release);
    }

    WaitForSpace(head_, total);
    pending_total_ = total;
    auto* hdr = reinterpret_cast<VkCmdHeader*>(ring_.get() + (head_ % kCapacity));
    hdr->op = op;
    hdr->flags = flags;
    hdr->size = total;
    return reinterpret_cast<u8*>(hdr + 1);
}

void VkCmdStream::CommitPacket(u32 aligned_total, bool wake_now) {
    head_ += aligned_total;
    published_head_.store(head_, std::memory_order_release);
    if (wake_now || (head_ - last_woke_head_) >= kWakeBatchBytes) {
        last_woke_head_ = head_;
        WakeConsumer();
    }
}

void VkCmdStream::SyncAndPark() {
    if (is_parked_) {
        return;
    }
    const u64 target = head_;
    published_head_.store(target, std::memory_order_release);
    park_target_head_.store(target, std::memory_order_release);
    const u64 gen = ++park_gen_;
    want_park_gen_.store(gen, std::memory_order_seq_cst);
    WakeConsumer();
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

void VkCmdStream::Unpark() {
    if (!is_parked_) {
        return;
    }
    is_parked_ = false;
    const u64 gen = ++park_gen_;
    want_park_gen_.store(gen, std::memory_order_seq_cst);
    want_park_gen_.notify_one();
}

void VkCmdStream::WaitSubmitted(u64 tick) {
    if (submitted_tick_.load(std::memory_order_acquire) >= tick) {
        return;
    }
    WakeConsumer();
    for (u32 spins = 0; submitted_tick_.load(std::memory_order_acquire) < tick; ++spins) {
        if (spins < 2048) {
            Common::CpuPause();
        } else {
            const u64 seen = submitted_tick_.load(std::memory_order_acquire);
            if (seen >= tick) {
                break;
            }
            submitted_tick_.wait(seen, std::memory_order_acquire);
        }
    }
}

void VkCmdStream::PushBeginRendering(const RenderState& state) {
    u8* dst = BeginPacket(VkCmdOp::BeginRendering, sizeof(RenderState));
    WritePOD(dst, state);
    CommitPacket(pending_total_);
}

void VkCmdStream::PushEndRendering() {
    BeginPacket(VkCmdOp::EndRendering, 0);
    CommitPacket(pending_total_);
}

void VkCmdStream::PushPipelineBarrier2(const vk::MemoryBarrier2* mem,
                                       std::span<const vk::BufferMemoryBarrier2> bufs,
                                       std::span<const vk::ImageMemoryBarrier2> imgs,
                                       vk::DependencyFlags dep_flags) {
    const bool has_mem = mem != nullptr;
    const u32 payload_bytes =
        sizeof(PipelineBarrierMeta) + (has_mem ? sizeof(vk::MemoryBarrier2) : 0u) +
        static_cast<u32>(bufs.size_bytes() + imgs.size_bytes());
    u8* dst = BeginPacket(VkCmdOp::PipelineBarrier2, payload_bytes);
    const PipelineBarrierMeta meta{
        .dep_flags = static_cast<u32>(dep_flags),
        .num_bufs = static_cast<u16>(bufs.size()),
        .num_imgs = static_cast<u16>(imgs.size()),
        .has_mem = has_mem,
        .pad = {},
    };
    WritePOD(dst, meta);
    if (has_mem) {
        WritePOD(dst, *mem);
    }
    WriteArray(dst, bufs.data(), bufs.size());
    WriteArray(dst, imgs.data(), imgs.size());
    CommitPacket(pending_total_);
}

void VkCmdStream::PushBindPipeline(vk::PipelineBindPoint bind_point, vk::Pipeline pipeline) {
    u8* dst = BeginPacket(VkCmdOp::BindPipeline, sizeof(BindPipelinePayload));
    WritePOD(dst, BindPipelinePayload{bind_point, pipeline});
    CommitPacket(pending_total_);
}

void VkCmdStream::PushSetVertexInput(
    std::span<const vk::VertexInputBindingDescription2EXT> bindings,
    std::span<const vk::VertexInputAttributeDescription2EXT> attributes) {
    const u32 payload_bytes =
        sizeof(SetVertexInputMeta) +
        static_cast<u32>(bindings.size_bytes() + attributes.size_bytes());
    u8* dst = BeginPacket(VkCmdOp::SetVertexInput, payload_bytes);
    WritePOD(dst, SetVertexInputMeta{static_cast<u32>(bindings.size()),
                                     static_cast<u32>(attributes.size())});
    WriteArray(dst, bindings.data(), bindings.size());
    WriteArray(dst, attributes.data(), attributes.size());
    CommitPacket(pending_total_);
}

void VkCmdStream::PushBindVertexBuffers(bool is_dyn, std::span<const vk::Buffer> buffers,
                                        std::span<const vk::DeviceSize> offsets,
                                        std::span<const vk::DeviceSize> sizes,
                                        std::span<const vk::DeviceSize> strides) {
    const size_t n = buffers.size();
    const u32 payload_bytes =
        sizeof(BindVertexBuffersMeta) +
        static_cast<u32>(n * (sizeof(vk::Buffer) + sizeof(vk::DeviceSize) +
                              (is_dyn ? 0 : 2 * sizeof(vk::DeviceSize))));
    u8* dst = BeginPacket(VkCmdOp::BindVertexBuffers, payload_bytes);
    WritePOD(dst, BindVertexBuffersMeta{static_cast<u8>(is_dyn), static_cast<u8>(n), 0, 0});
    WriteArray(dst, buffers.data(), n);
    WriteArray(dst, offsets.data(), n);
    if (!is_dyn) {
        WriteArray(dst, sizes.data(), n);
        WriteArray(dst, strides.data(), n);
    }
    CommitPacket(pending_total_);
}

void VkCmdStream::PushBindIndexBuffer(bool is_maint5, vk::Buffer buffer, vk::DeviceSize offset,
                                      vk::DeviceSize size, vk::IndexType index_type) {
    u8* dst = BeginPacket(VkCmdOp::BindIndexBuffer, sizeof(BindIndexBufferPayload));
    WritePOD(dst, BindIndexBufferPayload{
                      .buffer = buffer,
                      .offset = offset,
                      .size = size,
                      .index_type = index_type,
                      .is_maint5 = static_cast<u8>(is_maint5),
                  });
    CommitPacket(pending_total_);
}

void VkCmdStream::PushDynamicState(DynamicState& ds, u64& color_write_mask_skips) {
    auto& d = ds.dirty_state;
    alignas(8) std::array<u8, 1024> scratch{};
    u8* out = scratch.data() + sizeof(SetDynStateHeader);
    u32 mask = 0;
    u8 bool_bits = 0;
    u8 vp_cnt = 0;
    u8 sc_cnt = 0;

    if (d.viewports) {
        d.viewports = false;
        mask |= VkDynStateMask::Viewports;
        vp_cnt = static_cast<u8>(ds.viewports.size());
        WriteArray(out, ds.viewports.data(), vp_cnt);
    }
    if (d.scissors) {
        d.scissors = false;
        mask |= VkDynStateMask::Scissors;
        sc_cnt = static_cast<u8>(ds.scissors.size());
        WriteArray(out, ds.scissors.data(), sc_cnt);
    }
    if (d.depth_test_enabled) {
        d.depth_test_enabled = false;
        mask |= VkDynStateMask::DepthTestEnable;
        if (ds.depth_test_enabled) {
            bool_bits |= 1u << 0;
        }
    }
    if (d.depth_write_enabled) {
        d.depth_write_enabled = false;
        mask |= VkDynStateMask::DepthWriteEnable;
        if (ds.depth_write_enabled) {
            bool_bits |= 1u << 1;
        }
    }
    if (ds.depth_test_enabled && d.depth_compare_op) {
        d.depth_compare_op = false;
        mask |= VkDynStateMask::DepthCompareOp;
        WritePOD(out, ds.depth_compare_op);
    }
    if (d.depth_bounds_test_enabled) {
        d.depth_bounds_test_enabled = false;
        if (instance_.IsDepthBoundsSupported()) {
            mask |= VkDynStateMask::DepthBoundsTestEnable;
            if (ds.depth_bounds_test_enabled) {
                bool_bits |= 1u << 2;
            }
        }
    }
    if (ds.depth_bounds_test_enabled && d.depth_bounds) {
        d.depth_bounds = false;
        if (instance_.IsDepthBoundsSupported()) {
            mask |= VkDynStateMask::DepthBounds;
            WritePOD(out, ds.depth_bounds_min);
            WritePOD(out, ds.depth_bounds_max);
        }
    }
    if (d.depth_bias_enabled) {
        d.depth_bias_enabled = false;
        mask |= VkDynStateMask::DepthBiasEnable;
        if (ds.depth_bias_enabled) {
            bool_bits |= 1u << 3;
        }
    }
    if (ds.depth_bias_enabled && d.depth_bias) {
        d.depth_bias = false;
        mask |= VkDynStateMask::DepthBias;
        WritePOD(out, ds.depth_bias_constant);
        WritePOD(out, ds.depth_bias_clamp);
        WritePOD(out, ds.depth_bias_slope);
    }
    if (d.stencil_test_enabled) {
        d.stencil_test_enabled = false;
        mask |= VkDynStateMask::StencilTestEnable;
        if (ds.stencil_test_enabled) {
            bool_bits |= 1u << 4;
        }
    }
    if (ds.stencil_test_enabled) {
        if (d.stencil_front_ops && d.stencil_back_ops &&
            ds.stencil_front_ops == ds.stencil_back_ops) {
            d.stencil_front_ops = false;
            d.stencil_back_ops = false;
            mask |= VkDynStateMask::StencilBothOps;
            WritePOD(out, ds.stencil_front_ops);
        } else {
            if (d.stencil_front_ops) {
                d.stencil_front_ops = false;
                mask |= VkDynStateMask::StencilFrontOps;
                WritePOD(out, ds.stencil_front_ops);
            }
            if (d.stencil_back_ops) {
                d.stencil_back_ops = false;
                mask |= VkDynStateMask::StencilBackOps;
                WritePOD(out, ds.stencil_back_ops);
            }
        }
        if (d.stencil_front_reference && d.stencil_back_reference &&
            ds.stencil_front_reference == ds.stencil_back_reference) {
            d.stencil_front_reference = false;
            d.stencil_back_reference = false;
            mask |= VkDynStateMask::StencilBothRef;
            WritePOD(out, ds.stencil_front_reference);
        } else {
            if (d.stencil_front_reference) {
                d.stencil_front_reference = false;
                mask |= VkDynStateMask::StencilFrontRef;
                WritePOD(out, ds.stencil_front_reference);
            }
            if (d.stencil_back_reference) {
                d.stencil_back_reference = false;
                mask |= VkDynStateMask::StencilBackRef;
                WritePOD(out, ds.stencil_back_reference);
            }
        }
        if (d.stencil_front_write_mask && d.stencil_back_write_mask &&
            ds.stencil_front_write_mask == ds.stencil_back_write_mask) {
            d.stencil_front_write_mask = false;
            d.stencil_back_write_mask = false;
            mask |= VkDynStateMask::StencilBothWriteMask;
            WritePOD(out, ds.stencil_front_write_mask);
        } else {
            if (d.stencil_front_write_mask) {
                d.stencil_front_write_mask = false;
                mask |= VkDynStateMask::StencilFrontWriteMask;
                WritePOD(out, ds.stencil_front_write_mask);
            }
            if (d.stencil_back_write_mask) {
                d.stencil_back_write_mask = false;
                mask |= VkDynStateMask::StencilBackWriteMask;
                WritePOD(out, ds.stencil_back_write_mask);
            }
        }
        if (d.stencil_front_compare_mask && d.stencil_back_compare_mask &&
            ds.stencil_front_compare_mask == ds.stencil_back_compare_mask) {
            d.stencil_front_compare_mask = false;
            d.stencil_back_compare_mask = false;
            mask |= VkDynStateMask::StencilBothCompareMask;
            WritePOD(out, ds.stencil_front_compare_mask);
        } else {
            if (d.stencil_front_compare_mask) {
                d.stencil_front_compare_mask = false;
                mask |= VkDynStateMask::StencilFrontCompareMask;
                WritePOD(out, ds.stencil_front_compare_mask);
            }
            if (d.stencil_back_compare_mask) {
                d.stencil_back_compare_mask = false;
                mask |= VkDynStateMask::StencilBackCompareMask;
                WritePOD(out, ds.stencil_back_compare_mask);
            }
        }
    }
    if (d.primitive_restart_enable) {
        d.primitive_restart_enable = false;
        mask |= VkDynStateMask::PrimitiveRestartEnable;
        if (ds.primitive_restart_enable) {
            bool_bits |= 1u << 5;
        }
    }
    if (d.rasterizer_discard_enable) {
        d.rasterizer_discard_enable = false;
        mask |= VkDynStateMask::RasterizerDiscardEnable;
        if (ds.rasterizer_discard_enable) {
            bool_bits |= 1u << 6;
        }
    }
    if (d.cull_mode) {
        d.cull_mode = false;
        mask |= VkDynStateMask::CullMode;
        WritePOD(out, ds.cull_mode);
    }
    if (d.front_face) {
        d.front_face = false;
        mask |= VkDynStateMask::FrontFace;
        WritePOD(out, ds.front_face);
    }
    if (d.blend_constants) {
        d.blend_constants = false;
        mask |= VkDynStateMask::BlendConstants;
        WritePOD(out, ds.blend_constants);
    }
    if (d.color_write_masks) {
        d.color_write_masks = false;
        if (instance_.IsDynamicColorWriteMaskEnabled()) {
            mask |= VkDynStateMask::ColorWriteMasks;
            WritePOD(out, ds.color_write_masks);
        } else {
            ++color_write_mask_skips;
        }
    }
    if (d.line_width) {
        d.line_width = false;
        mask |= VkDynStateMask::LineWidth;
        WritePOD(out, ds.line_width);
    }
    if (d.feedback_loop_enabled && instance_.IsAttachmentFeedbackLoopLayoutSupported()) {
        d.feedback_loop_enabled = false;
        mask |= VkDynStateMask::FeedbackLoopEnable;
        if (ds.feedback_loop_enabled) {
            bool_bits |= 1u << 7;
        }
    }

    if (mask == 0) {
        return;
    }

    u8* hdr = scratch.data();
    WritePOD(hdr, SetDynStateHeader{mask, bool_bits, vp_cnt, sc_cnt, 0});
    const u32 bytes = static_cast<u32>(out - scratch.data());
    u8* dst = BeginPacket(VkCmdOp::SetDynamicState, bytes);
    std::memcpy(dst, scratch.data(), bytes);
    CommitPacket(pending_total_);
}

void VkCmdStream::PushConstants(bool direct_push, vk::PipelineBindPoint bind_point,
                                vk::PipelineLayout layout, vk::ShaderStageFlags stage_flags,
                                const Shader::PushData& push_data) {
    u8* dst = BeginPacket(VkCmdOp::PushConstants, sizeof(PushConstantsPayload));
    WritePOD(dst, PushConstantsPayload{
                      .layout = layout,
                      .bind_point = bind_point,
                      .stage_flags = stage_flags,
                      .direct_push = static_cast<u8>(direct_push),
                      .push_data = push_data,
                  });
    CommitPacket(pending_total_);
}

void VkCmdStream::PushDescriptors(bool direct_push, vk::PipelineBindPoint bind_point,
                                  vk::PipelineLayout layout, vk::ShaderStageFlags stage_flags,
                                  std::span<const vk::WriteDescriptorSet> writes) {
    u16 num_bufs = 0;
    u16 num_imgs = 0;
    u16 num_texels = 0;
    CountDescriptorPayloads(writes, num_bufs, num_imgs, num_texels);
    const u16 nw = static_cast<u16>(writes.size());
    const u32 payload_bytes =
        sizeof(PushDescMeta) + DescriptorPayloadBytes(nw, num_bufs, num_imgs, num_texels);
    u8* dst = BeginPacket(VkCmdOp::PushDescriptors, payload_bytes);
    WritePOD(dst, PushDescMeta{
                      .layout = layout,
                      .bind_point = bind_point,
                      .stage_flags = stage_flags,
                      .num_writes = nw,
                      .num_bufs = num_bufs,
                      .num_imgs = num_imgs,
                      .num_texels = num_texels,
                      .direct_push = static_cast<u8>(direct_push),
                  });
    PackDescriptorPayloads(dst, writes, num_bufs, num_imgs);
    CommitPacket(pending_total_);
}

void VkCmdStream::PushBindHeapDescSet(DescriptorHeap* heap, vk::DescriptorSetLayout desc_layout,
                                      vk::PipelineLayout pipeline_layout,
                                      vk::PipelineBindPoint bind_point, u64 logical_tick,
                                      std::span<const vk::WriteDescriptorSet> writes) {
    u16 num_bufs = 0;
    u16 num_imgs = 0;
    u16 num_texels = 0;
    CountDescriptorPayloads(writes, num_bufs, num_imgs, num_texels);
    const u16 nw = static_cast<u16>(writes.size());
    const u32 payload_bytes =
        sizeof(BindHeapDescMeta) + DescriptorPayloadBytes(nw, num_bufs, num_imgs, num_texels);
    u8* dst = BeginPacket(VkCmdOp::BindHeapDescSet, payload_bytes);
    WritePOD(dst, BindHeapDescMeta{
                      .heap = heap,
                      .desc_layout = desc_layout,
                      .pipeline_layout = pipeline_layout,
                      .bind_point = bind_point,
                      .logical_tick = logical_tick,
                      .num_writes = nw,
                      .num_bufs = num_bufs,
                      .num_imgs = num_imgs,
                      .num_texels = num_texels,
                  });
    PackDescriptorPayloads(dst, writes, num_bufs, num_imgs);
    CommitPacket(pending_total_);
}

void VkCmdStream::PushForgetDescLayout(DescriptorHeap* heap, vk::DescriptorSetLayout desc_layout) {
    u8* dst = BeginPacket(VkCmdOp::ForgetDescLayout, sizeof(ForgetDescLayoutPayload));
    WritePOD(dst, ForgetDescLayoutPayload{heap, desc_layout});
    CommitPacket(pending_total_);
}

void VkCmdStream::PushDraw(u32 num_indices, u32 num_instances, u32 vertex_offset,
                           u32 instance_offset) {
    u8* dst = BeginPacket(VkCmdOp::Draw, sizeof(DrawPayload));
    WritePOD(dst, DrawPayload{num_indices, num_instances, vertex_offset, instance_offset});
    CommitPacket(pending_total_);
}

void VkCmdStream::PushDrawIndexed(u32 num_indices, u32 num_instances, u32 first_index,
                                  s32 vertex_offset, u32 instance_offset) {
    u8* dst = BeginPacket(VkCmdOp::DrawIndexed, sizeof(DrawIndexedPayload));
    WritePOD(dst, DrawIndexedPayload{num_indices, num_instances, first_index, vertex_offset,
                                     instance_offset});
    CommitPacket(pending_total_);
}

void VkCmdStream::PushDrawIndirect(bool is_indexed, bool has_count, vk::Buffer buffer, u64 offset,
                                   vk::Buffer count_buffer, u64 count_offset, u32 max_count,
                                   u32 stride) {
    u8* dst = BeginPacket(VkCmdOp::DrawIndirect, sizeof(DrawIndirectPayload));
    WritePOD(dst, DrawIndirectPayload{
                      .buffer = buffer,
                      .offset = offset,
                      .count_buffer = count_buffer,
                      .count_offset = count_offset,
                      .max_count = max_count,
                      .stride = stride,
                      .is_indexed = static_cast<u8>(is_indexed),
                      .has_count = static_cast<u8>(has_count),
                  });
    CommitPacket(pending_total_);
}

void VkCmdStream::PushDispatch(u32 dim_x, u32 dim_y, u32 dim_z) {
    u8* dst = BeginPacket(VkCmdOp::Dispatch, sizeof(DispatchPayload));
    WritePOD(dst, DispatchPayload{dim_x, dim_y, dim_z});
    CommitPacket(pending_total_);
}

void VkCmdStream::PushDispatchIndirect(vk::Buffer buffer, u64 offset) {
    u8* dst = BeginPacket(VkCmdOp::DispatchIndirect, sizeof(DispatchIndirectPayload));
    WritePOD(dst, DispatchIndirectPayload{buffer, offset});
    CommitPacket(pending_total_);
}

void VkCmdStream::PushCopyBuffer(vk::Buffer src, vk::Buffer dst,
                                 std::span<const vk::BufferCopy> copies) {
    const u32 payload_bytes = sizeof(CopyBufferMeta) + static_cast<u32>(copies.size_bytes());
    u8* out = BeginPacket(VkCmdOp::CopyBuffer, payload_bytes);
    WritePOD(out, CopyBufferMeta{src, dst, static_cast<u32>(copies.size()), 0});
    WriteArray(out, copies.data(), copies.size());
    CommitPacket(pending_total_);
}

void VkCmdStream::PushFillBuffer(vk::Buffer dst, u64 offset, u64 size, u32 value) {
    u8* out = BeginPacket(VkCmdOp::FillBuffer, sizeof(FillBufferPayload));
    WritePOD(out, FillBufferPayload{dst, offset, size, value});
    CommitPacket(pending_total_);
}

void VkCmdStream::PushUpdateBuffer(vk::Buffer dst, u64 offset, u32 size, const void* data) {
    const u32 payload_bytes = sizeof(UpdateBufferMeta) + size;
    u8* out = BeginPacket(VkCmdOp::UpdateBuffer, payload_bytes);
    WritePOD(out, UpdateBufferMeta{dst, offset, size, 0});
    if (size > 0) {
        std::memcpy(out, data, size);
    }
    CommitPacket(pending_total_);
}

void VkCmdStream::PushCopyBufferToImage(vk::Buffer src, vk::Image dst, vk::ImageLayout layout,
                                        std::span<const vk::BufferImageCopy> regions) {
    const u32 payload_bytes = sizeof(CopyBufImgMeta) + static_cast<u32>(regions.size_bytes());
    u8* out = BeginPacket(VkCmdOp::CopyBufferToImage, payload_bytes);
    WritePOD(out, CopyBufImgMeta{src, dst, layout, static_cast<u32>(regions.size())});
    WriteArray(out, regions.data(), regions.size());
    CommitPacket(pending_total_);
}

void VkCmdStream::PushCopyImageToBuffer(vk::Image src, vk::ImageLayout layout, vk::Buffer dst,
                                        std::span<const vk::BufferImageCopy> regions) {
    const u32 payload_bytes = sizeof(CopyBufImgMeta) + static_cast<u32>(regions.size_bytes());
    u8* out = BeginPacket(VkCmdOp::CopyImageToBuffer, payload_bytes);
    WritePOD(out, CopyBufImgMeta{dst, src, layout, static_cast<u32>(regions.size())});
    WriteArray(out, regions.data(), regions.size());
    CommitPacket(pending_total_);
}

void VkCmdStream::PushCopyImage(vk::Image src, vk::ImageLayout src_layout, vk::Image dst,
                                vk::ImageLayout dst_layout,
                                std::span<const vk::ImageCopy> regions) {
    const u32 payload_bytes = sizeof(CopyImageMeta) + static_cast<u32>(regions.size_bytes());
    u8* out = BeginPacket(VkCmdOp::CopyImage, payload_bytes);
    WritePOD(out, CopyImageMeta{src, dst, src_layout, dst_layout,
                                static_cast<u32>(regions.size()), 0});
    WriteArray(out, regions.data(), regions.size());
    CommitPacket(pending_total_);
}

void VkCmdStream::PushResolveImage(vk::Image src, vk::ImageLayout src_layout, vk::Image dst,
                                   vk::ImageLayout dst_layout,
                                   std::span<const vk::ImageResolve> regions) {
    const u32 payload_bytes = sizeof(CopyImageMeta) + static_cast<u32>(regions.size_bytes());
    u8* out = BeginPacket(VkCmdOp::ResolveImage, payload_bytes);
    WritePOD(out, CopyImageMeta{src, dst, src_layout, dst_layout,
                                static_cast<u32>(regions.size()), 0});
    WriteArray(out, regions.data(), regions.size());
    CommitPacket(pending_total_);
}

void VkCmdStream::PushClearColorImage(vk::Image image, vk::ImageLayout layout,
                                      const vk::ClearColorValue& color,
                                      std::span<const vk::ImageSubresourceRange> ranges) {
    const u32 payload_bytes = sizeof(ClearColorImageMeta) + static_cast<u32>(ranges.size_bytes());
    u8* out = BeginPacket(VkCmdOp::ClearColorImage, payload_bytes);
    std::array<u32, 4> raw_color;
    std::memcpy(&raw_color, &color, sizeof(raw_color));
    WritePOD(out, ClearColorImageMeta{image, layout, static_cast<u32>(ranges.size()), raw_color});
    WriteArray(out, ranges.data(), ranges.size());
    CommitPacket(pending_total_);
}

void VkCmdStream::PushSetViewportScissor(const vk::Viewport& viewport, const vk::Rect2D& scissor) {
    u8* out = BeginPacket(VkCmdOp::SetViewportScissor, sizeof(SetViewportScissorPayload));
    WritePOD(out, SetViewportScissorPayload{viewport, scissor});
    CommitPacket(pending_total_);
}

void VkCmdStream::PushProfStartFrame() {
    BeginPacket(VkCmdOp::ProfStartFrame, 0);
    CommitPacket(pending_total_);
}

void VkCmdStream::PushProfEndFrame(u64 end_tick) {
    u8* out = BeginPacket(VkCmdOp::ProfEndFrame, sizeof(ProfEndFramePayload));
    WritePOD(out, ProfEndFramePayload{end_tick});
    CommitPacket(pending_total_);
}

void VkCmdStream::PushProfZoneOpen(u32 zone_idx, u8 kind, u64 hash, u32 extra) {
    u8* out = BeginPacket(VkCmdOp::ProfZoneOpen, sizeof(ProfZoneOpenPayload));
    WritePOD(out, ProfZoneOpenPayload{hash, zone_idx, extra, kind});
    CommitPacket(pending_total_);
}

void VkCmdStream::PushProfZoneClose(u32 zone_idx) {
    u8* out = BeginPacket(VkCmdOp::ProfZoneClose, sizeof(ProfZoneClosePayload));
    WritePOD(out, ProfZoneClosePayload{zone_idx});
    CommitPacket(pending_total_);
}

void VkCmdStream::PushProfTagRp(u64 ps_hash) {
    u8* out = BeginPacket(VkCmdOp::ProfTagRp, sizeof(ProfTagRpPayload));
    WritePOD(out, ProfTagRpPayload{ps_hash});
    CommitPacket(pending_total_);
}

void VkCmdStream::PushOcclusionEvent(VAddr address, u32 pairs) {
    u8* out = BeginPacket(VkCmdOp::OcclusionEvent, sizeof(OcclusionEventPayload));
    WritePOD(out, OcclusionEventPayload{address, pairs});
    CommitPacket(pending_total_);
}

void VkCmdStream::PushDeferFenceAfterOcclusion(u64 seq, u64 write_addr, u64 write_data,
                                               u32 write_bytes, bool signal_irq) {
    u8* out = BeginPacket(VkCmdOp::DeferFenceAfterOcclusion, sizeof(DeferFencePayload));
    WritePOD(out, DeferFencePayload{seq, write_addr, write_data, write_bytes,
                                    static_cast<u8>(signal_irq ? 1u : 0u)});
    CommitPacket(pending_total_, true);
}

void VkCmdStream::PushSubmit(const SubmitInfo& info, u64 signal_tick, u8 reason) {
    u8* out = BeginPacket(VkCmdOp::Submit, sizeof(SubmitPayload));
    WritePOD(out, SubmitPayload{info, signal_tick, reason});
    CommitPacket(pending_total_, true);
}

void VkCmdStream::ExecutePacket(const VkCmdHeader* header, const u8* payload) {
    const vk::CommandBuffer cmdbuf = scheduler_.BackendCmdBuf();
    switch (header->op) {
    case VkCmdOp::BeginRendering: {
        const auto state = ReadPOD<RenderState>(payload);
        scheduler_.BackendBeginRendering(state);
        break;
    }
    case VkCmdOp::EndRendering: {
        scheduler_.BackendEndRendering();
        break;
    }
    case VkCmdOp::PipelineBarrier2: {
        const auto meta = ReadPOD<PipelineBarrierMeta>(payload);
        vk::DependencyInfo dep_info{};
        dep_info.dependencyFlags = static_cast<vk::DependencyFlags>(meta.dep_flags);
        if (meta.has_mem) {
            dep_info.memoryBarrierCount = 1u;
            dep_info.pMemoryBarriers = reinterpret_cast<const vk::MemoryBarrier2*>(payload);
            payload += sizeof(vk::MemoryBarrier2);
        }
        if (meta.num_bufs > 0) {
            dep_info.bufferMemoryBarrierCount = meta.num_bufs;
            dep_info.pBufferMemoryBarriers =
                reinterpret_cast<const vk::BufferMemoryBarrier2*>(payload);
            payload += meta.num_bufs * sizeof(vk::BufferMemoryBarrier2);
        }
        if (meta.num_imgs > 0) {
            dep_info.imageMemoryBarrierCount = meta.num_imgs;
            dep_info.pImageMemoryBarriers =
                reinterpret_cast<const vk::ImageMemoryBarrier2*>(payload);
        }
        cmdbuf.pipelineBarrier2(dep_info);
        break;
    }
    case VkCmdOp::BindPipeline: {
        const auto p = ReadPOD<BindPipelinePayload>(payload);
        cmdbuf.bindPipeline(p.bind_point, p.handle);
        break;
    }
    case VkCmdOp::SetVertexInput: {
        const auto meta = ReadPOD<SetVertexInputMeta>(payload);
        const auto* bindings =
            reinterpret_cast<const vk::VertexInputBindingDescription2EXT*>(payload);
        payload += meta.num_bindings * sizeof(vk::VertexInputBindingDescription2EXT);
        const auto* attribs =
            reinterpret_cast<const vk::VertexInputAttributeDescription2EXT*>(payload);
        cmdbuf.setVertexInputEXT(meta.num_bindings, bindings, meta.num_attribs, attribs);
        break;
    }
    case VkCmdOp::BindVertexBuffers: {
        const auto meta = ReadPOD<BindVertexBuffersMeta>(payload);
        const auto* buffers = reinterpret_cast<const vk::Buffer*>(payload);
        payload += meta.count * sizeof(vk::Buffer);
        const auto* offsets = reinterpret_cast<const vk::DeviceSize*>(payload);
        payload += meta.count * sizeof(vk::DeviceSize);
        if (meta.is_dyn) {
            cmdbuf.bindVertexBuffers(0, meta.count, buffers, offsets);
        } else {
            const auto* sizes = reinterpret_cast<const vk::DeviceSize*>(payload);
            payload += meta.count * sizeof(vk::DeviceSize);
            const auto* strides = reinterpret_cast<const vk::DeviceSize*>(payload);
            cmdbuf.bindVertexBuffers2(0, meta.count, buffers, offsets, sizes, strides);
        }
        break;
    }
    case VkCmdOp::BindIndexBuffer: {
        const auto p = ReadPOD<BindIndexBufferPayload>(payload);
        if (p.is_maint5) {
            cmdbuf.bindIndexBuffer2KHR(p.buffer, p.offset, p.size, p.index_type);
        } else {
            cmdbuf.bindIndexBuffer(p.buffer, p.offset, p.index_type);
        }
        break;
    }
    case VkCmdOp::SetDynamicState: {
        const auto hdr = ReadPOD<SetDynStateHeader>(payload);
        const u32 mask = hdr.mask;
        const u8 bool_bits = hdr.bool_bits;
        if (mask & VkDynStateMask::Viewports) {
            const auto* vps = reinterpret_cast<const vk::Viewport*>(payload);
            payload += hdr.vp_cnt * sizeof(vk::Viewport);
            cmdbuf.setViewportWithCount(hdr.vp_cnt, vps);
        }
        if (mask & VkDynStateMask::Scissors) {
            const auto* scs = reinterpret_cast<const vk::Rect2D*>(payload);
            payload += hdr.sc_cnt * sizeof(vk::Rect2D);
            cmdbuf.setScissorWithCount(hdr.sc_cnt, scs);
        }
        if (mask & VkDynStateMask::DepthTestEnable) {
            cmdbuf.setDepthTestEnable((bool_bits & (1u << 0)) != 0);
        }
        if (mask & VkDynStateMask::DepthWriteEnable) {
            cmdbuf.setDepthWriteEnable((bool_bits & (1u << 1)) != 0);
        }
        if (mask & VkDynStateMask::DepthCompareOp) {
            cmdbuf.setDepthCompareOp(ReadPOD<vk::CompareOp>(payload));
        }
        if (mask & VkDynStateMask::DepthBoundsTestEnable) {
            cmdbuf.setDepthBoundsTestEnable((bool_bits & (1u << 2)) != 0);
        }
        if (mask & VkDynStateMask::DepthBounds) {
            const float lo = ReadPOD<float>(payload);
            const float hi = ReadPOD<float>(payload);
            cmdbuf.setDepthBounds(lo, hi);
        }
        if (mask & VkDynStateMask::DepthBiasEnable) {
            cmdbuf.setDepthBiasEnable((bool_bits & (1u << 3)) != 0);
        }
        if (mask & VkDynStateMask::DepthBias) {
            const float c = ReadPOD<float>(payload);
            const float clamp = ReadPOD<float>(payload);
            const float slope = ReadPOD<float>(payload);
            cmdbuf.setDepthBias(c, clamp, slope);
        }
        if (mask & VkDynStateMask::StencilTestEnable) {
            cmdbuf.setStencilTestEnable((bool_bits & (1u << 4)) != 0);
        }
        if (mask & VkDynStateMask::StencilBothOps) {
            const auto ops = ReadPOD<StencilOps>(payload);
            cmdbuf.setStencilOp(vk::StencilFaceFlagBits::eFrontAndBack, ops.fail_op, ops.pass_op,
                                ops.depth_fail_op, ops.compare_op);
        } else {
            if (mask & VkDynStateMask::StencilFrontOps) {
                const auto ops = ReadPOD<StencilOps>(payload);
                cmdbuf.setStencilOp(vk::StencilFaceFlagBits::eFront, ops.fail_op, ops.pass_op,
                                    ops.depth_fail_op, ops.compare_op);
            }
            if (mask & VkDynStateMask::StencilBackOps) {
                const auto ops = ReadPOD<StencilOps>(payload);
                cmdbuf.setStencilOp(vk::StencilFaceFlagBits::eBack, ops.fail_op, ops.pass_op,
                                    ops.depth_fail_op, ops.compare_op);
            }
        }
        if (mask & VkDynStateMask::StencilBothRef) {
            cmdbuf.setStencilReference(vk::StencilFaceFlagBits::eFrontAndBack, ReadPOD<u32>(payload));
        } else {
            if (mask & VkDynStateMask::StencilFrontRef) {
                cmdbuf.setStencilReference(vk::StencilFaceFlagBits::eFront, ReadPOD<u32>(payload));
            }
            if (mask & VkDynStateMask::StencilBackRef) {
                cmdbuf.setStencilReference(vk::StencilFaceFlagBits::eBack, ReadPOD<u32>(payload));
            }
        }
        if (mask & VkDynStateMask::StencilBothWriteMask) {
            cmdbuf.setStencilWriteMask(vk::StencilFaceFlagBits::eFrontAndBack, ReadPOD<u32>(payload));
        } else {
            if (mask & VkDynStateMask::StencilFrontWriteMask) {
                cmdbuf.setStencilWriteMask(vk::StencilFaceFlagBits::eFront, ReadPOD<u32>(payload));
            }
            if (mask & VkDynStateMask::StencilBackWriteMask) {
                cmdbuf.setStencilWriteMask(vk::StencilFaceFlagBits::eBack, ReadPOD<u32>(payload));
            }
        }
        if (mask & VkDynStateMask::StencilBothCompareMask) {
            cmdbuf.setStencilCompareMask(vk::StencilFaceFlagBits::eFrontAndBack,
                                         ReadPOD<u32>(payload));
        } else {
            if (mask & VkDynStateMask::StencilFrontCompareMask) {
                cmdbuf.setStencilCompareMask(vk::StencilFaceFlagBits::eFront,
                                             ReadPOD<u32>(payload));
            }
            if (mask & VkDynStateMask::StencilBackCompareMask) {
                cmdbuf.setStencilCompareMask(vk::StencilFaceFlagBits::eBack, ReadPOD<u32>(payload));
            }
        }
        if (mask & VkDynStateMask::PrimitiveRestartEnable) {
            cmdbuf.setPrimitiveRestartEnable((bool_bits & (1u << 5)) != 0);
        }
        if (mask & VkDynStateMask::RasterizerDiscardEnable) {
            cmdbuf.setRasterizerDiscardEnable((bool_bits & (1u << 6)) != 0);
        }
        if (mask & VkDynStateMask::CullMode) {
            cmdbuf.setCullMode(ReadPOD<vk::CullModeFlags>(payload));
        }
        if (mask & VkDynStateMask::FrontFace) {
            cmdbuf.setFrontFace(ReadPOD<vk::FrontFace>(payload));
        }
        if (mask & VkDynStateMask::BlendConstants) {
            const auto bc = ReadPOD<std::array<float, 4>>(payload);
            cmdbuf.setBlendConstants(bc.data());
        }
        if (mask & VkDynStateMask::ColorWriteMasks) {
            const auto masks = ReadPOD<ColorWriteMasks>(payload);
            cmdbuf.setColorWriteMaskEXT(0, masks);
        }
        if (mask & VkDynStateMask::LineWidth) {
            cmdbuf.setLineWidth(ReadPOD<float>(payload));
        }
        if (mask & VkDynStateMask::FeedbackLoopEnable) {
            cmdbuf.setAttachmentFeedbackLoopEnableEXT((bool_bits & (1u << 7)) != 0
                                                          ? vk::ImageAspectFlagBits::eColor
                                                          : vk::ImageAspectFlagBits::eNone);
        }
        break;
    }
    case VkCmdOp::PushConstants: {
        const auto p = ReadPOD<PushConstantsPayload>(payload);
        if (p.direct_push) {
            const vk::PushConstantsInfo info{
                .pNext = nullptr,
                .layout = p.layout,
                .stageFlags = p.stage_flags,
                .offset = 0u,
                .size = sizeof(p.push_data),
                .pValues = &p.push_data,
            };
            cmdbuf.pushConstants2(info);
        } else {
            cmdbuf.pushConstants(p.layout, p.stage_flags, 0u, sizeof(p.push_data), &p.push_data);
        }
        break;
    }
    case VkCmdOp::PushDescriptors: {
        const auto meta = ReadPOD<PushDescMeta>(payload);
        UnpackDescriptorPayloads(payload, meta.num_writes, meta.num_bufs, meta.num_imgs,
                                 VK_NULL_HANDLE, scratch_writes_);
        if (meta.direct_push) {
            const vk::PushDescriptorSetInfo info{
                .pNext = nullptr,
                .stageFlags = meta.stage_flags,
                .layout = meta.layout,
                .set = 0u,
                .descriptorWriteCount = meta.num_writes,
                .pDescriptorWrites = scratch_writes_.data(),
            };
            cmdbuf.pushDescriptorSet2(info);
        } else {
            cmdbuf.pushDescriptorSetKHR(
                meta.bind_point, meta.layout, 0u,
                vk::ArrayProxy<const vk::WriteDescriptorSet>(meta.num_writes,
                                                             scratch_writes_.data()));
        }
        break;
    }
    case VkCmdOp::BindHeapDescSet: {
        const auto meta = ReadPOD<BindHeapDescMeta>(payload);
        const vk::DescriptorSet desc_set =
            meta.heap->CommitAtTick(meta.desc_layout, meta.logical_tick);
        UnpackDescriptorPayloads(payload, meta.num_writes, meta.num_bufs, meta.num_imgs, desc_set,
                                 scratch_writes_);
        instance_.GetDevice().updateDescriptorSets(
            vk::ArrayProxy<const vk::WriteDescriptorSet>(meta.num_writes, scratch_writes_.data()),
            {});
        cmdbuf.bindDescriptorSets(meta.bind_point, meta.pipeline_layout, 0, desc_set, {});
        break;
    }
    case VkCmdOp::ForgetDescLayout: {
        const auto p = ReadPOD<ForgetDescLayoutPayload>(payload);
        p.heap->Forget(p.layout);
        break;
    }
    case VkCmdOp::Draw: {
        const auto p = ReadPOD<DrawPayload>(payload);
        cmdbuf.draw(p.num_indices, p.num_instances, p.vertex_offset, p.instance_offset);
        break;
    }
    case VkCmdOp::DrawIndexed: {
        const auto p = ReadPOD<DrawIndexedPayload>(payload);
        cmdbuf.drawIndexed(p.num_indices, p.num_instances, p.first_index, p.vertex_offset,
                           p.instance_offset);
        break;
    }
    case VkCmdOp::DrawIndirect: {
        const auto p = ReadPOD<DrawIndirectPayload>(payload);
        if (p.is_indexed) {
            if (p.has_count) {
                cmdbuf.drawIndexedIndirectCount(p.buffer, p.offset, p.count_buffer, p.count_offset,
                                                p.max_count, p.stride);
            } else {
                cmdbuf.drawIndexedIndirect(p.buffer, p.offset, p.max_count, p.stride);
            }
        } else {
            if (p.has_count) {
                cmdbuf.drawIndirectCount(p.buffer, p.offset, p.count_buffer, p.count_offset,
                                         p.max_count, p.stride);
            } else {
                cmdbuf.drawIndirect(p.buffer, p.offset, p.max_count, p.stride);
            }
        }
        break;
    }
    case VkCmdOp::Dispatch: {
        const auto p = ReadPOD<DispatchPayload>(payload);
        cmdbuf.dispatch(p.dim_x, p.dim_y, p.dim_z);
        break;
    }
    case VkCmdOp::DispatchIndirect: {
        const auto p = ReadPOD<DispatchIndirectPayload>(payload);
        cmdbuf.dispatchIndirect(p.buffer, p.offset);
        break;
    }
    case VkCmdOp::CopyBuffer: {
        const auto meta = ReadPOD<CopyBufferMeta>(payload);
        const auto* copies = reinterpret_cast<const vk::BufferCopy*>(payload);
        cmdbuf.copyBuffer(meta.src, meta.dst, meta.count, copies);
        break;
    }
    case VkCmdOp::FillBuffer: {
        const auto p = ReadPOD<FillBufferPayload>(payload);
        cmdbuf.fillBuffer(p.dst, p.offset, p.size, p.value);
        break;
    }
    case VkCmdOp::UpdateBuffer: {
        const auto meta = ReadPOD<UpdateBufferMeta>(payload);
        cmdbuf.updateBuffer(meta.dst, meta.offset, meta.size, payload);
        break;
    }
    case VkCmdOp::CopyBufferToImage: {
        const auto meta = ReadPOD<CopyBufImgMeta>(payload);
        const auto* regions = reinterpret_cast<const vk::BufferImageCopy*>(payload);
        cmdbuf.copyBufferToImage(meta.buffer, meta.image, meta.layout, meta.count, regions);
        break;
    }
    case VkCmdOp::CopyImageToBuffer: {
        const auto meta = ReadPOD<CopyBufImgMeta>(payload);
        const auto* regions = reinterpret_cast<const vk::BufferImageCopy*>(payload);
        cmdbuf.copyImageToBuffer(meta.image, meta.layout, meta.buffer, meta.count, regions);
        break;
    }
    case VkCmdOp::CopyImage: {
        const auto meta = ReadPOD<CopyImageMeta>(payload);
        const auto* regions = reinterpret_cast<const vk::ImageCopy*>(payload);
        cmdbuf.copyImage(meta.src, meta.src_layout, meta.dst, meta.dst_layout, meta.count, regions);
        break;
    }
    case VkCmdOp::ResolveImage: {
        const auto meta = ReadPOD<CopyImageMeta>(payload);
        const auto* regions = reinterpret_cast<const vk::ImageResolve*>(payload);
        cmdbuf.resolveImage(meta.src, meta.src_layout, meta.dst, meta.dst_layout, meta.count,
                            regions);
        break;
    }
    case VkCmdOp::ClearColorImage: {
        const auto meta = ReadPOD<ClearColorImageMeta>(payload);
        const auto* ranges = reinterpret_cast<const vk::ImageSubresourceRange*>(payload);
        const vk::ClearColorValue color{.uint32 = meta.color};
        cmdbuf.clearColorImage(meta.image, meta.layout, &color, meta.count, ranges);
        break;
    }
    case VkCmdOp::SetViewportScissor: {
        const auto p = ReadPOD<SetViewportScissorPayload>(payload);
        cmdbuf.setViewportWithCount(p.viewport);
        cmdbuf.setScissorWithCount(p.scissor);
        break;
    }
    case VkCmdOp::ProfStartFrame: {
        scheduler_.BackendProfStartFrame();
        break;
    }
    case VkCmdOp::ProfEndFrame: {
        const auto p = ReadPOD<ProfEndFramePayload>(payload);
        scheduler_.BackendProfEndFrame(p.end_tick);
        break;
    }
    case VkCmdOp::ProfZoneOpen: {
        const auto p = ReadPOD<ProfZoneOpenPayload>(payload);
        scheduler_.BackendProfOpenZone(p.zone_idx, static_cast<Scheduler::GpuProfKind>(p.kind),
                                       p.hash, p.extra);
        break;
    }
    case VkCmdOp::ProfZoneClose: {
        const auto p = ReadPOD<ProfZoneClosePayload>(payload);
        scheduler_.BackendProfCloseZone(p.zone_idx);
        break;
    }
    case VkCmdOp::ProfTagRp: {
        const auto p = ReadPOD<ProfTagRpPayload>(payload);
        scheduler_.BackendProfTagRp(p.ps_hash);
        break;
    }
    case VkCmdOp::OcclusionEvent: {
        const auto p = ReadPOD<OcclusionEventPayload>(payload);
        scheduler_.BackendOcclusionEvent(p.address, p.pairs);
        break;
    }
    case VkCmdOp::DeferFenceAfterOcclusion: {
        const auto p = ReadPOD<DeferFencePayload>(payload);
        scheduler_.BackendDeferFenceAfterOcclusion(p.seq, p.write_addr, p.write_data,
                                                   p.write_bytes, p.signal_irq != 0);
        break;
    }
    case VkCmdOp::Submit: {
        auto p = ReadPOD<SubmitPayload>(payload);
        scheduler_.BackendSubmit(p.info, p.signal_tick,
                                 static_cast<Scheduler::FlushReason>(p.reason));
        submitted_tick_.store(p.signal_tick, std::memory_order_release);
        submitted_tick_.notify_all();
        break;
    }
    case VkCmdOp::Wrap:
        break;
    }
}

void VkCmdStream::WorkerLoop(std::stop_token stoken) {
    Common::SetCurrentThreadName("rcgpu:VkBackend");
    if (const u64 strip = Common::GetExclusionStripMask(); strip != 0) {
        Common::SetCurrentThreadAffinityMask(~strip);
    }
    const auto spin_duration = std::chrono::microseconds(spin_us_);
    u64 at = 0;

    while (!stoken.stop_requested() && !stop_.load(std::memory_order_relaxed)) {
        const u64 park_gen = want_park_gen_.load(std::memory_order_acquire);
        if ((park_gen & 1u) != 0u) {
            const u64 target = park_target_head_.load(std::memory_order_acquire);
            if (at == target) {
                ack_park_gen_.store(park_gen, std::memory_order_seq_cst);
                ack_park_gen_.notify_all();
                while (!stoken.stop_requested() && !stop_.load(std::memory_order_relaxed) &&
                       want_park_gen_.load(std::memory_order_acquire) == park_gen) {
                    want_park_gen_.wait(park_gen, std::memory_order_acquire);
                }
                continue;
            }
        }

        u64 available = published_head_.load(std::memory_order_acquire);
        if (available == at) {
            const auto spin_until = std::chrono::steady_clock::now() + spin_duration;
            for (u32 spins = 1; available == at; ++spins) {
                if (stoken.stop_requested() || stop_.load(std::memory_order_relaxed)) {
                    return;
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
                        !stoken.stop_requested() && !stop_.load(std::memory_order_relaxed)) {
                        const u64 pg2 = want_park_gen_.load(std::memory_order_acquire);
                        if ((pg2 & 1u) == 0u ||
                            at != park_target_head_.load(std::memory_order_acquire)) {
                            wake_seq_.wait(seen, std::memory_order_acquire);
                        }
                    }
                    sleeping_.store(false, std::memory_order_relaxed);
                    break;
                }
                available = published_head_.load(std::memory_order_acquire);
            }
            available = published_head_.load(std::memory_order_acquire);
            if (available == at) {
                continue;
            }
        }

        while (at < available) {
            const auto* header = reinterpret_cast<const VkCmdHeader*>(ring_.get() + (at % kCapacity));
            if (header->op == VkCmdOp::Wrap || header->size == 0) {
                at += kCapacity - (at % kCapacity);
                consumed_tail_.store(at, std::memory_order_release);
                continue;
            }
            ExecutePacket(header, reinterpret_cast<const u8*>(header + 1));
            at += header->size;
            consumed_tail_.store(at, std::memory_order_release);
        }
    }
}

} // namespace Vulkan
