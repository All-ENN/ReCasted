// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/renderer_vulkan/vk_fsr3_backend.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

#include <vk_mem_alloc.h>

#include "common/alignment.h"
#include "common/logging/log.h"
#include "shader_recompiler/resource.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/host_shaders/fsr3_of_double_vec_comp.h"
#include "video_core/host_shaders/fsr3_post_mb_comp.h"
#include "video_core/host_shaders/fsr3_reactive_luna_comp.h"
#include "video_core/renderer_vulkan/vk_fsr3_shaders.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_resource_pool.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/skipcache/skipcache.h"

#ifndef FFX_CPU
#define FFX_CPU
#endif
#include <FidelityFX/gpu/ffx_core.h>
#include <FidelityFX/gpu/fsr1/ffx_fsr1.h>
#include <FidelityFX/gpu/fsr3upscaler/ffx_fsr3upscaler_resources.h>
#include <FidelityFX/host/ffx_assert.h>

namespace Vulkan::Fsr3 {
namespace {

constexpr u32 kDynamicSlotBase = 1024u;
constexpr u32 kPointSamplerBinding = 1000u;
constexpr u32 kLinearSamplerBinding = 1001u;
constexpr u32 kPermForceWave64Upscaler = (1u << 6);
constexpr u32 kPermForceWave64OpticalFlow = (1u << 0);
constexpr u32 kPermForceWave64FrameInterp = (1u << 3);

struct ResourceSlot {
    bool valid{false};
    bool is_internal{false};
    bool is_copy_sentinel{false};
    bool is_buffer{false};
    vk::Image image{};
    vk::Buffer buffer{};
    vk::DeviceSize buffer_size{0};
    VmaAllocation allocation{};
    vk::ImageView srv_view{};
    std::vector<vk::ImageView> mip_views;
    vk::Format vk_format{vk::Format::eUndefined};
    vk::ImageAspectFlags aspect{vk::ImageAspectFlagBits::eColor};
    u32 mip_levels{1};
    FfxResourceDescription desc{};
    vk::ImageLayout layout{vk::ImageLayout::eUndefined};
    vk::PipelineStageFlags2 stage{vk::PipelineStageFlagBits2::eNone};
    vk::AccessFlags2 access{vk::AccessFlagBits2::eNone};
    ExternalImageResource* external{nullptr};
};

struct PipelineObject {
    vk::Pipeline pipeline{};
    vk::PipelineLayout layout{};
    vk::DescriptorSetLayout set_layout{};
    std::string debug_name;
    SamplerLayout sampler_layout{SamplerLayout::PointAndLinear};
    std::vector<PassBindingSlot> srv_textures;
    std::vector<PassBindingSlot> uav_textures;
    std::vector<PassBindingSlot> srv_buffers;
    std::vector<PassBindingSlot> uav_buffers;
    std::vector<PassBindingSlot> constant_buffers;
};

struct StagedCb {
    std::vector<u8> cpu_copy;
    u32 requested_size{};
    u32 aligned_size{};
    vk::Buffer buffer{};
    vk::DeviceSize offset{};
};

std::string WideToAscii(const wchar_t* s) {
    if (!s) {
        return {};
    }
    std::string out;
    for (const wchar_t* p = s; *p != L'\0' && out.size() < 96; ++p) {
        const wchar_t ch = *p;
        out.push_back((ch >= 0x20 && ch < 0x7f) ? static_cast<char>(ch) : '?');
    }
    return out;
}

vk::Format ToVkFormat(FfxSurfaceFormat fmt) noexcept {
    switch (fmt) {
    case FFX_SURFACE_FORMAT_UNKNOWN:
        return vk::Format::eUndefined;
    case FFX_SURFACE_FORMAT_R32G32B32A32_TYPELESS:
    case FFX_SURFACE_FORMAT_R32G32B32A32_FLOAT:
        return vk::Format::eR32G32B32A32Sfloat;
    case FFX_SURFACE_FORMAT_R32G32B32A32_UINT:
        return vk::Format::eR32G32B32A32Uint;
    case FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT:
    case FFX_SURFACE_FORMAT_R16G16B16A16_TYPELESS:
        return vk::Format::eR16G16B16A16Sfloat;
    case FFX_SURFACE_FORMAT_R32G32B32_FLOAT:
        return vk::Format::eR32G32B32Sfloat;
    case FFX_SURFACE_FORMAT_R32G32_FLOAT:
    case FFX_SURFACE_FORMAT_R32G32_TYPELESS:
        return vk::Format::eR32G32Sfloat;
    case FFX_SURFACE_FORMAT_R8_UINT:
        return vk::Format::eR8Uint;
    case FFX_SURFACE_FORMAT_R32_UINT:
        return vk::Format::eR32Uint;
    case FFX_SURFACE_FORMAT_R8G8B8A8_TYPELESS:
    case FFX_SURFACE_FORMAT_R8G8B8A8_UNORM:
        return vk::Format::eR8G8B8A8Unorm;
    case FFX_SURFACE_FORMAT_R8G8B8A8_SNORM:
        return vk::Format::eR8G8B8A8Snorm;
    case FFX_SURFACE_FORMAT_R8G8B8A8_SRGB:
        return vk::Format::eR8G8B8A8Srgb;
    case FFX_SURFACE_FORMAT_B8G8R8A8_TYPELESS:
    case FFX_SURFACE_FORMAT_B8G8R8A8_UNORM:
        return vk::Format::eB8G8R8A8Unorm;
    case FFX_SURFACE_FORMAT_B8G8R8A8_SRGB:
        return vk::Format::eB8G8R8A8Srgb;
    case FFX_SURFACE_FORMAT_R11G11B10_FLOAT:
        return vk::Format::eB10G11R11UfloatPack32;
    case FFX_SURFACE_FORMAT_R10G10B10A2_UNORM:
    case FFX_SURFACE_FORMAT_R10G10B10A2_TYPELESS:
        return vk::Format::eA2B10G10R10UnormPack32;
    case FFX_SURFACE_FORMAT_R16G16_FLOAT:
    case FFX_SURFACE_FORMAT_R16G16_TYPELESS:
        return vk::Format::eR16G16Sfloat;
    case FFX_SURFACE_FORMAT_R16G16_UINT:
        return vk::Format::eR16G16Uint;
    case FFX_SURFACE_FORMAT_R16G16_SINT:
        return vk::Format::eR16G16Sint;
    case FFX_SURFACE_FORMAT_R16_FLOAT:
    case FFX_SURFACE_FORMAT_R16_TYPELESS:
        return vk::Format::eR16Sfloat;
    case FFX_SURFACE_FORMAT_R16_UINT:
        return vk::Format::eR16Uint;
    case FFX_SURFACE_FORMAT_R16_UNORM:
        return vk::Format::eR16Unorm;
    case FFX_SURFACE_FORMAT_R16_SNORM:
        return vk::Format::eR16Snorm;
    case FFX_SURFACE_FORMAT_R8_UNORM:
    case FFX_SURFACE_FORMAT_R8_TYPELESS:
        return vk::Format::eR8Unorm;
    case FFX_SURFACE_FORMAT_R8G8_UNORM:
    case FFX_SURFACE_FORMAT_R8G8_TYPELESS:
        return vk::Format::eR8G8Unorm;
    case FFX_SURFACE_FORMAT_R8G8_UINT:
        return vk::Format::eR8G8Uint;
    case FFX_SURFACE_FORMAT_R32_FLOAT:
    case FFX_SURFACE_FORMAT_R32_TYPELESS:
        return vk::Format::eR32Sfloat;
    case FFX_SURFACE_FORMAT_R9G9B9E5_SHAREDEXP:
        return vk::Format::eE5B9G9R9UfloatPack32;
    default:
        return vk::Format::eUndefined;
    }
}

bool IsUintFormat(vk::Format fmt) noexcept {
    switch (fmt) {
    case vk::Format::eR32G32B32A32Uint:
    case vk::Format::eR32Uint:
    case vk::Format::eR16G16Uint:
    case vk::Format::eR16Uint:
    case vk::Format::eR8G8Uint:
    case vk::Format::eR8Uint:
        return true;
    default:
        return false;
    }
}

bool IsSintFormat(vk::Format fmt) noexcept {
    return fmt == vk::Format::eR16G16Sint;
}

vk::ImageLayout StateToVkLayout(FfxResourceStates state) noexcept {
    switch (state) {
    case FFX_RESOURCE_STATE_UNORDERED_ACCESS:
        return vk::ImageLayout::eGeneral;
    case FFX_RESOURCE_STATE_COMPUTE_READ:
    case FFX_RESOURCE_STATE_PIXEL_READ:
    case FFX_RESOURCE_STATE_PIXEL_COMPUTE_READ:
        return vk::ImageLayout::eShaderReadOnlyOptimal;
    case FFX_RESOURCE_STATE_COPY_SRC:
        return vk::ImageLayout::eTransferSrcOptimal;
    case FFX_RESOURCE_STATE_COPY_DEST:
        return vk::ImageLayout::eTransferDstOptimal;
    case FFX_RESOURCE_STATE_GENERIC_READ:
    case FFX_RESOURCE_STATE_PRESENT:
        return vk::ImageLayout::eGeneral;
    case FFX_RESOURCE_STATE_RENDER_TARGET:
        return vk::ImageLayout::eColorAttachmentOptimal;
    case FFX_RESOURCE_STATE_DEPTH_ATTACHEMENT:
        return vk::ImageLayout::eDepthStencilReadOnlyOptimal;
    case FFX_RESOURCE_STATE_COMMON:
    default:
        return vk::ImageLayout::eGeneral;
    }
}

struct ReactivePushConstants {
    s32 render_size[2];
    float scale;
    float threshold;
    float max_reactive;
    u32 use_taa_mask;
};

struct PostMbPushConstants {
    s32 size[2];
    float strength;
    float max_radius_px;
    float camera_near;
    float camera_far;
    u32 has_hudless;
    u32 is_hdr;
    u32 is_real_frame;
};

struct alignas(16) RcasFsr3CbSubset {
    s32 iRenderSize[2]{};
    s32 iPreviousFrameRenderSize[2]{};
    s32 iUpscaleSize[2]{};
    s32 iPreviousFrameUpscaleSize[2]{};
    s32 iMaxRenderSize[2]{};
    s32 iMaxUpscaleSize[2]{};
    float fDeviceToViewDepth[4]{};
    float fJitter[2]{};
    float fPreviousFrameJitter[2]{};
    float fMotionVectorScale[2]{};
    float fDownscaleFactor[2]{};
    float fMotionVectorJitterCancellation[2]{};
    float fTanHalfFOV{};
    float fJitterSequenceLength{};
    float fDeltaTime{};
    float fDeltaPreExposure{};
    float fViewSpaceToMetersFactor{};
    float fFrameIndex{};
    float fVelocityFactor{};
    float fReactivenessScale{};
    float fShadingChangeScale{};
    float fAccumulationAddedPerFrame{};
    float fMinDisocclusionAccumulation{};
};

struct alignas(16) RcasCb {
    u32 config[4]{};
};

} // namespace

struct Backend::Impl {
    const Instance& instance;
    Scheduler& scheduler;
    Runtime& runtime;
    Backend& owner;

    vk::Sampler point_clamp_sampler{};
    vk::Sampler linear_clamp_sampler{};

    // Index 0 reserved as NULL handle. Indices 1..kDynamicSlotBase-1 are internal persistent
    // resources; indices >= kDynamicSlotBase are temporary per-dispatch external bindings.
    std::vector<ResourceSlot> internal_slots{ResourceSlot{}};
    std::vector<ResourceSlot> dynamic_slots;
    std::vector<PipelineObject*> owned_pipelines;
    std::vector<FfxGpuJobDescription> jobs;
    std::deque<StagedCb> staged_cbs;

    // Dedicated standalone helper pipelines & default 1x1 exposure texture
    vk::DescriptorSetLayout reactive_set_layout{};
    vk::PipelineLayout reactive_pipeline_layout{};
    vk::Pipeline reactive_pipeline{};

    vk::DescriptorSetLayout post_mb_set_layout{};
    vk::PipelineLayout post_mb_pipeline_layout{};
    vk::Pipeline post_mb_pipeline{};

    vk::DescriptorSetLayout of_scale_set_layout{};
    vk::PipelineLayout of_scale_pipeline_layout{};
    vk::Pipeline of_scale_pipeline{};

    PipelineObject* standalone_rcas_pipeline{};
    u32 default_exposure_slot{0};
    u32 default_uint2_slot{0};
    u32 active_effect_contexts{0};
    u32 next_effect_context_id{1};
    u64 dispatch_counter{0};
    std::unique_ptr<DescriptorHeap> desc_heap;

    static constexpr std::array<vk::DescriptorPoolSize, 5> kFsr3PoolSizes = {{
        {vk::DescriptorType::eUniformBuffer, 1024},
        {vk::DescriptorType::eStorageBuffer, 256},
        {vk::DescriptorType::eSampledImage, 4096},
        {vk::DescriptorType::eStorageImage, 2048},
        {vk::DescriptorType::eSampler, 1024},
    }};

    Impl(const Instance& instance_, Scheduler& scheduler_, Runtime& runtime_, Backend& owner_)
        : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, owner{owner_},
          desc_heap{std::make_unique<DescriptorHeap>(instance_, scheduler_.GetWorkSemaphore(),
                                                     kFsr3PoolSizes, 2048u)} {
        CreateSamplers();
        CreateReactivePipeline();
        CreatePostMbPipeline();
        CreateOfScalePipeline();
        CreateDefaultExposure();
        CreateDefaultUint2Texture();
    }

    ~Impl() {
        DestroyAll();
    }

    void CreateSamplers() {
        const auto device = instance.GetDevice();
        const vk::SamplerCreateInfo point_ci{
            .magFilter = vk::Filter::eNearest,
            .minFilter = vk::Filter::eNearest,
            .mipmapMode = vk::SamplerMipmapMode::eNearest,
            .addressModeU = vk::SamplerAddressMode::eClampToEdge,
            .addressModeV = vk::SamplerAddressMode::eClampToEdge,
            .addressModeW = vk::SamplerAddressMode::eClampToEdge,
            .maxLod = VK_LOD_CLAMP_NONE,
        };
        const vk::SamplerCreateInfo linear_ci{
            .magFilter = vk::Filter::eLinear,
            .minFilter = vk::Filter::eLinear,
            .mipmapMode = vk::SamplerMipmapMode::eLinear,
            .addressModeU = vk::SamplerAddressMode::eClampToEdge,
            .addressModeV = vk::SamplerAddressMode::eClampToEdge,
            .addressModeW = vk::SamplerAddressMode::eClampToEdge,
            .maxLod = VK_LOD_CLAMP_NONE,
        };
        point_clamp_sampler = device.createSampler(point_ci).value;
        linear_clamp_sampler = device.createSampler(linear_ci).value;
    }

    void CreateReactivePipeline() {
        const auto device = instance.GetDevice();
        const std::array bindings = {
            vk::DescriptorSetLayoutBinding{
                .binding = 0,
                .descriptorType = vk::DescriptorType::eSampledImage,
                .descriptorCount = 1,
                .stageFlags = vk::ShaderStageFlagBits::eCompute,
            },
            vk::DescriptorSetLayoutBinding{
                .binding = 1,
                .descriptorType = vk::DescriptorType::eSampledImage,
                .descriptorCount = 1,
                .stageFlags = vk::ShaderStageFlagBits::eCompute,
            },
            vk::DescriptorSetLayoutBinding{
                .binding = 2,
                .descriptorType = vk::DescriptorType::eSampledImage,
                .descriptorCount = 1,
                .stageFlags = vk::ShaderStageFlagBits::eCompute,
            },
            vk::DescriptorSetLayoutBinding{
                .binding = 3,
                .descriptorType = vk::DescriptorType::eStorageImage,
                .descriptorCount = 1,
                .stageFlags = vk::ShaderStageFlagBits::eCompute,
            },
        };
        const vk::DescriptorSetLayoutCreateInfo set_ci{
            .flags = vk::DescriptorSetLayoutCreateFlags{},
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        };
        reactive_set_layout = device.createDescriptorSetLayout(set_ci).value;

        const vk::PushConstantRange pc_range{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0,
            .size = sizeof(Shader::PushData),
        };
        const vk::PipelineLayoutCreateInfo layout_ci{
            .setLayoutCount = 1,
            .pSetLayouts = &reactive_set_layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &pc_range,
        };
        reactive_pipeline_layout = device.createPipelineLayout(layout_ci).value;

        const vk::ShaderModule mod = CompileSPV(FSR3_REACTIVE_LUNA_COMP, device);
        const vk::ComputePipelineCreateInfo pipe_ci{
            .stage =
                {
                    .stage = vk::ShaderStageFlagBits::eCompute,
                    .module = mod,
                    .pName = "main",
                },
            .layout = reactive_pipeline_layout,
        };
        reactive_pipeline = device.createComputePipeline({}, pipe_ci).value;
        device.destroyShaderModule(mod);
    }

    void CreatePostMbPipeline() {
        const auto device = instance.GetDevice();
        const std::array bindings = {
            vk::DescriptorSetLayoutBinding{0, vk::DescriptorType::eSampledImage, 1,
                                           vk::ShaderStageFlagBits::eCompute},
            vk::DescriptorSetLayoutBinding{1, vk::DescriptorType::eSampledImage, 1,
                                           vk::ShaderStageFlagBits::eCompute},
            vk::DescriptorSetLayoutBinding{2, vk::DescriptorType::eSampledImage, 1,
                                           vk::ShaderStageFlagBits::eCompute},
            vk::DescriptorSetLayoutBinding{3, vk::DescriptorType::eSampledImage, 1,
                                           vk::ShaderStageFlagBits::eCompute},
            vk::DescriptorSetLayoutBinding{4, vk::DescriptorType::eSampledImage, 1,
                                           vk::ShaderStageFlagBits::eCompute},
            vk::DescriptorSetLayoutBinding{5, vk::DescriptorType::eStorageImage, 1,
                                           vk::ShaderStageFlagBits::eCompute},
            vk::DescriptorSetLayoutBinding{6, vk::DescriptorType::eSampler, 1,
                                           vk::ShaderStageFlagBits::eCompute},
        };
        const vk::DescriptorSetLayoutCreateInfo set_ci{
            .flags = vk::DescriptorSetLayoutCreateFlags{},
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        };
        post_mb_set_layout = device.createDescriptorSetLayout(set_ci).value;

        const vk::PushConstantRange pc_range{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0,
            .size = sizeof(Shader::PushData),
        };
        const vk::PipelineLayoutCreateInfo layout_ci{
            .setLayoutCount = 1,
            .pSetLayouts = &post_mb_set_layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &pc_range,
        };
        post_mb_pipeline_layout = device.createPipelineLayout(layout_ci).value;

        const vk::ShaderModule mod = CompileSPV(FSR3_POST_MB_COMP, device);
        const vk::ComputePipelineCreateInfo pipe_ci{
            .stage =
                {
                    .stage = vk::ShaderStageFlagBits::eCompute,
                    .module = mod,
                    .pName = "main",
                },
            .layout = post_mb_pipeline_layout,
        };
        post_mb_pipeline = device.createComputePipeline({}, pipe_ci).value;
        device.destroyShaderModule(mod);
    }

    void CreateOfScalePipeline() {
        const auto device = instance.GetDevice();
        const std::array bindings = {
            vk::DescriptorSetLayoutBinding{0, vk::DescriptorType::eSampledImage, 1,
                                           vk::ShaderStageFlagBits::eCompute},
            vk::DescriptorSetLayoutBinding{1, vk::DescriptorType::eStorageImage, 1,
                                           vk::ShaderStageFlagBits::eCompute},
        };
        const vk::DescriptorSetLayoutCreateInfo set_ci{
            .flags = vk::DescriptorSetLayoutCreateFlags{},
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        };
        of_scale_set_layout = device.createDescriptorSetLayout(set_ci).value;

        const vk::PushConstantRange pc_range{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0,
            .size = sizeof(Shader::PushData),
        };
        const vk::PipelineLayoutCreateInfo layout_ci{
            .setLayoutCount = 1,
            .pSetLayouts = &of_scale_set_layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &pc_range,
        };
        of_scale_pipeline_layout = device.createPipelineLayout(layout_ci).value;

        const vk::ShaderModule mod = CompileSPV(FSR3_OF_DOUBLE_VEC_COMP, device);
        const vk::ComputePipelineCreateInfo pipe_ci{
            .stage =
                {
                    .stage = vk::ShaderStageFlagBits::eCompute,
                    .module = mod,
                    .pName = "main",
                },
            .layout = of_scale_pipeline_layout,
        };
        of_scale_pipeline = device.createComputePipeline({}, pipe_ci).value;
        device.destroyShaderModule(mod);
    }

    void CreateDefaultExposure() {
        const float default_exp[2] = {1.0f, 1.0f};
        FfxCreateResourceDescription desc{};
        desc.heapType = FFX_HEAP_TYPE_DEFAULT;
        desc.resourceDescription.type = FFX_RESOURCE_TYPE_TEXTURE2D;
        desc.resourceDescription.format = FFX_SURFACE_FORMAT_R32G32_FLOAT;
        desc.resourceDescription.width = 1;
        desc.resourceDescription.height = 1;
        desc.resourceDescription.depth = 1;
        desc.resourceDescription.mipCount = 1;
        desc.resourceDescription.usage = FFX_RESOURCE_USAGE_READ_ONLY;
        desc.initialState = FFX_RESOURCE_STATE_COMPUTE_READ;
        desc.name = L"FSR3_DefaultExposureStandalone";
        desc.initData = FfxResourceInitData::FfxResourceInitBuffer(sizeof(default_exp),
                                                                   const_cast<float*>(default_exp));

        FfxResourceInternal out_res{};
        if (CreateInternalResource(&desc, &out_res) == FFX_OK) {
            default_exposure_slot = out_res.internalIndex;
        }
    }

    void CreateDefaultUint2Texture() {
        const u8 zero[2] = {0, 0};
        FfxCreateResourceDescription desc{};
        desc.heapType = FFX_HEAP_TYPE_DEFAULT;
        desc.resourceDescription.type = FFX_RESOURCE_TYPE_TEXTURE2D;
        desc.resourceDescription.format = FFX_SURFACE_FORMAT_R8G8_UINT;
        desc.resourceDescription.width = 1;
        desc.resourceDescription.height = 1;
        desc.resourceDescription.depth = 1;
        desc.resourceDescription.mipCount = 1;
        desc.resourceDescription.usage = FFX_RESOURCE_USAGE_READ_ONLY;
        desc.initialState = FFX_RESOURCE_STATE_COMPUTE_READ;
        desc.name = L"FSR3_DefaultUint2";
        desc.initData =
            FfxResourceInitData::FfxResourceInitBuffer(sizeof(zero), const_cast<u8*>(zero));

        FfxResourceInternal out_res{};
        if (CreateInternalResource(&desc, &out_res) == FFX_OK) {
            default_uint2_slot = out_res.internalIndex;
        }
    }

    void EnsureStandaloneRcasPipeline() {
        if (standalone_rcas_pipeline) {
            return;
        }
        FfxPipelineState state{};
        if (CreateComputePipeline(FFX_EFFECT_FSR3UPSCALER, FFX_FSR3UPSCALER_PASS_RCAS, 0, nullptr,
                                  &state) == FFX_OK) {
            standalone_rcas_pipeline = reinterpret_cast<PipelineObject*>(state.pipeline);
        }
    }

    ResourceSlot* ResolveSlot(FfxResourceInternal res) noexcept {
        if (res.internalIndex == 0) {
            return nullptr;
        }
        if (res.internalIndex >= kDynamicSlotBase) {
            const u32 dyn_idx = res.internalIndex - kDynamicSlotBase;
            if (dyn_idx < dynamic_slots.size() && dynamic_slots[dyn_idx].valid) {
                return &dynamic_slots[dyn_idx];
            }
            return nullptr;
        }
        if (res.internalIndex < internal_slots.size() && internal_slots[res.internalIndex].valid) {
            return &internal_slots[res.internalIndex];
        }
        return nullptr;
    }

    void DestroySlotImmediate(ResourceSlot& slot) {
        if (!slot.valid || !slot.is_internal || slot.is_copy_sentinel) {
            slot.valid = false;
            return;
        }
        const auto device = instance.GetDevice();
        const auto allocator = instance.GetAllocator();
        for (vk::ImageView v : slot.mip_views) {
            if (v) {
                device.destroyImageView(v);
            }
        }
        slot.mip_views.clear();
        if (slot.srv_view) {
            device.destroyImageView(slot.srv_view);
            slot.srv_view = nullptr;
        }
        if (slot.image && slot.allocation) {
            vmaDestroyImage(allocator, static_cast<VkImage>(slot.image), slot.allocation);
            slot.image = nullptr;
            slot.allocation = nullptr;
        }
        if (slot.buffer && slot.allocation) {
            vmaDestroyBuffer(allocator, static_cast<VkBuffer>(slot.buffer), slot.allocation);
            slot.buffer = nullptr;
            slot.allocation = nullptr;
            slot.buffer_size = 0;
        }
        slot.is_buffer = false;
        slot.valid = false;
    }

    void DestroySlotDeferred(ResourceSlot& slot) {
        if (!slot.valid || !slot.is_internal || slot.is_copy_sentinel) {
            slot.valid = false;
            return;
        }
        const auto device = instance.GetDevice();
        const auto allocator = instance.GetAllocator();
        auto image = slot.image;
        auto buffer = slot.buffer;
        auto alloc = slot.allocation;
        auto srv_view = slot.srv_view;
        auto mip_views = std::move(slot.mip_views);
        slot.image = nullptr;
        slot.buffer = nullptr;
        slot.buffer_size = 0;
        slot.allocation = nullptr;
        slot.srv_view = nullptr;
        slot.mip_views.clear();
        slot.is_buffer = false;
        slot.valid = false;

        scheduler.DeferOperation([device, allocator, image, buffer, alloc, srv_view,
                                  views = std::move(mip_views)]() {
            for (vk::ImageView v : views) {
                if (v) {
                    device.destroyImageView(v);
                }
            }
            if (srv_view) {
                device.destroyImageView(srv_view);
            }
            if (image && alloc) {
                vmaDestroyImage(allocator, static_cast<VkImage>(image), alloc);
            } else if (buffer && alloc) {
                vmaDestroyBuffer(allocator, static_cast<VkBuffer>(buffer), alloc);
            }
        });
    }

    void DestroyPipelineObjectImmediate(PipelineObject* obj) {
        if (!obj) {
            return;
        }
        const auto device = instance.GetDevice();
        if (desc_heap && obj->set_layout) {
            desc_heap->Forget(obj->set_layout);
        }
        if (obj->pipeline) {
            device.destroyPipeline(obj->pipeline);
        }
        if (obj->layout) {
            device.destroyPipelineLayout(obj->layout);
        }
        if (obj->set_layout) {
            device.destroyDescriptorSetLayout(obj->set_layout);
        }
        delete obj;
    }

    void DestroyPipelineObjectDeferred(PipelineObject* obj) {
        if (!obj) {
            return;
        }
        const auto device = instance.GetDevice();
        auto pipe = obj->pipeline;
        auto layout = obj->layout;
        auto set_layout = obj->set_layout;
        delete obj;

        if (desc_heap && set_layout) {
            scheduler.ForgetDescLayout(desc_heap.get(), set_layout);
        }
        scheduler.DeferOperation([device, pipe, layout, set_layout]() {
            if (pipe) {
                device.destroyPipeline(pipe);
            }
            if (layout) {
                device.destroyPipelineLayout(layout);
            }
            if (set_layout) {
                device.destroyDescriptorSetLayout(set_layout);
            }
        });
    }

    void DestroyAll() {
        scheduler.SyncBackendIfAny();
        const auto device = instance.GetDevice();
        if (device) {
            (void)device.waitIdle();
        }
        jobs.clear();
        dynamic_slots.clear();
        staged_cbs.clear();

        for (u32 i = 1; i < internal_slots.size(); ++i) {
            DestroySlotImmediate(internal_slots[i]);
        }
        internal_slots.clear();
        default_exposure_slot = 0;
        default_uint2_slot = 0;

        for (PipelineObject* obj : owned_pipelines) {
            DestroyPipelineObjectImmediate(obj);
        }
        owned_pipelines.clear();
        standalone_rcas_pipeline = nullptr;

        if (of_scale_pipeline) {
            device.destroyPipeline(of_scale_pipeline);
            of_scale_pipeline = nullptr;
        }
        if (of_scale_pipeline_layout) {
            device.destroyPipelineLayout(of_scale_pipeline_layout);
            of_scale_pipeline_layout = nullptr;
        }
        if (of_scale_set_layout) {
            if (desc_heap) {
                desc_heap->Forget(of_scale_set_layout);
            }
            device.destroyDescriptorSetLayout(of_scale_set_layout);
            of_scale_set_layout = nullptr;
        }
        if (post_mb_pipeline) {
            device.destroyPipeline(post_mb_pipeline);
            post_mb_pipeline = nullptr;
        }
        if (post_mb_pipeline_layout) {
            device.destroyPipelineLayout(post_mb_pipeline_layout);
            post_mb_pipeline_layout = nullptr;
        }
        if (post_mb_set_layout) {
            if (desc_heap) {
                desc_heap->Forget(post_mb_set_layout);
            }
            device.destroyDescriptorSetLayout(post_mb_set_layout);
            post_mb_set_layout = nullptr;
        }
        if (reactive_pipeline) {
            device.destroyPipeline(reactive_pipeline);
            reactive_pipeline = nullptr;
        }
        if (reactive_pipeline_layout) {
            device.destroyPipelineLayout(reactive_pipeline_layout);
            reactive_pipeline_layout = nullptr;
        }
        if (reactive_set_layout) {
            if (desc_heap) {
                desc_heap->Forget(reactive_set_layout);
            }
            device.destroyDescriptorSetLayout(reactive_set_layout);
            reactive_set_layout = nullptr;
        }
        desc_heap.reset();
        if (point_clamp_sampler) {
            device.destroySampler(point_clamp_sampler);
            point_clamp_sampler = nullptr;
        }
        if (linear_clamp_sampler) {
            device.destroySampler(linear_clamp_sampler);
            linear_clamp_sampler = nullptr;
        }
    }

    bool BuildTransitionBarrier(ResourceSlot& slot, vk::ImageLayout target_layout,
                                vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access,
                                vk::ImageMemoryBarrier2& out_barrier) {
        const bool was_written = bool(
            slot.access & (vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eTransferWrite |
                           vk::AccessFlagBits2::eColorAttachmentWrite |
                           vk::AccessFlagBits2::eDepthStencilAttachmentWrite));
        const bool needs_write = bool(
            dst_access & (vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eTransferWrite |
                          vk::AccessFlagBits2::eColorAttachmentWrite |
                          vk::AccessFlagBits2::eDepthStencilAttachmentWrite));
        const bool need_barrier =
            (slot.layout != target_layout) || was_written ||
            (needs_write && slot.stage != vk::PipelineStageFlagBits2::eNone);

        if (!need_barrier) {
            slot.stage |= dst_stage;
            slot.access |= dst_access;
            return false;
        }

        out_barrier = vk::ImageMemoryBarrier2{
            .srcStageMask = slot.stage != vk::PipelineStageFlagBits2::eNone
                                ? slot.stage
                                : vk::PipelineStageFlagBits2::eTopOfPipe,
            .srcAccessMask = slot.access,
            .dstStageMask = dst_stage,
            .dstAccessMask = dst_access,
            .oldLayout = slot.layout,
            .newLayout = target_layout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = slot.image,
            .subresourceRange =
                {
                    .aspectMask = slot.aspect,
                    .baseMipLevel = 0,
                    .levelCount = slot.mip_levels,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                },
        };

        slot.layout = target_layout;
        slot.stage = dst_stage;
        slot.access = dst_access;
        if (slot.external) {
            slot.external->layout = target_layout;
            slot.external->stage = dst_stage;
            slot.external->access = dst_access;
        }
        return true;
    }

    void TransitionSlot(ResourceSlot& slot, vk::ImageLayout target_layout,
                        vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access) {
        vk::ImageMemoryBarrier2 barrier{};
        if (BuildTransitionBarrier(slot, target_layout, dst_stage, dst_access, barrier)) {
            scheduler.PipelineBarrier2(nullptr, {}, std::span{&barrier, 1});
        }
    }

    static void TransitionExternal(Scheduler& sched, ExternalImageResource& ext,
                                   vk::ImageLayout target_layout,
                                   vk::PipelineStageFlags2 dst_stage,
                                   vk::AccessFlags2 dst_access) {
        const bool was_written = bool(
            ext.access & (vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eTransferWrite |
                          vk::AccessFlagBits2::eColorAttachmentWrite |
                          vk::AccessFlagBits2::eDepthStencilAttachmentWrite));
        const bool needs_write = bool(
            dst_access & (vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eTransferWrite |
                          vk::AccessFlagBits2::eColorAttachmentWrite |
                          vk::AccessFlagBits2::eDepthStencilAttachmentWrite));
        const bool need_barrier = (ext.layout != target_layout) || was_written || needs_write;
        if (!need_barrier) {
            ext.stage |= dst_stage;
            ext.access |= dst_access;
            return;
        }

        const vk::ImageMemoryBarrier2 barrier{
            .srcStageMask = ext.stage != vk::PipelineStageFlagBits2::eNone
                                ? ext.stage
                                : vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = ext.access,
            .dstStageMask = dst_stage,
            .dstAccessMask = dst_access,
            .oldLayout = ext.layout,
            .newLayout = target_layout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = ext.image,
            .subresourceRange =
                {
                    .aspectMask = ext.aspect,
                    .baseMipLevel = 0,
                    .levelCount = VK_REMAINING_MIP_LEVELS,
                    .baseArrayLayer = 0,
                    .layerCount = VK_REMAINING_ARRAY_LAYERS,
                },
        };
        sched.PipelineBarrier2(nullptr, {}, std::span{&barrier, 1});
        ext.layout = target_layout;
        ext.stage = dst_stage;
        ext.access = dst_access;
    }

    bool BuildBufferBarrier(ResourceSlot& slot, vk::PipelineStageFlags2 dst_stage,
                            vk::AccessFlags2 dst_access, vk::BufferMemoryBarrier2& out_barrier) {
        const bool was_written = bool(
            slot.access & (vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eTransferWrite));
        const bool needs_write =
            bool(dst_access &
                 (vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eTransferWrite));
        const bool need_barrier =
            was_written || (needs_write && slot.stage != vk::PipelineStageFlagBits2::eNone);

        if (!need_barrier) {
            slot.stage |= dst_stage;
            slot.access |= dst_access;
            return false;
        }

        out_barrier = vk::BufferMemoryBarrier2{
            .srcStageMask = slot.stage != vk::PipelineStageFlagBits2::eNone
                                ? slot.stage
                                : vk::PipelineStageFlagBits2::eTopOfPipe,
            .srcAccessMask = slot.access,
            .dstStageMask = dst_stage,
            .dstAccessMask = dst_access,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = slot.buffer,
            .offset = 0,
            .size = VK_WHOLE_SIZE,
        };
        slot.stage = dst_stage;
        slot.access = dst_access;
        return true;
    }

    FfxErrorCode CreateInternalResource(const FfxCreateResourceDescription* desc,
                                        FfxResourceInternal* out_res) {
        if (!desc || !out_res) {
            return FFX_ERROR_INVALID_ARGUMENT;
        }
        if (desc->resourceDescription.type == FFX_RESOURCE_TYPE_BUFFER) {
            const vk::DeviceSize buf_size =
                std::max<vk::DeviceSize>(desc->resourceDescription.width, 4u);
            const VkBufferCreateInfo buf_ci{
                .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                .size = buf_size,
                .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                         VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            };
            const VmaAllocationCreateInfo alloc_ci{
                .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
            };
            VkBuffer raw_buf = VK_NULL_HANDLE;
            VmaAllocation alloc = VK_NULL_HANDLE;
            const VkResult vres = vmaCreateBuffer(instance.GetAllocator(), &buf_ci, &alloc_ci,
                                                  &raw_buf, &alloc, nullptr);
            if (vres != VK_SUCCESS || !raw_buf) {
                LOG_ERROR(Render_Vulkan, "FSR3 vmaCreateBuffer failed: {}", static_cast<s32>(vres));
                return FFX_ERROR_OUT_OF_MEMORY;
            }
            const vk::Buffer vk_buf{raw_buf};
            ResourceSlot slot{};
            slot.valid = true;
            slot.is_internal = true;
            slot.is_buffer = true;
            slot.buffer = vk_buf;
            slot.buffer_size = buf_size;
            slot.allocation = alloc;
            slot.desc = desc->resourceDescription;
            slot.stage = vk::PipelineStageFlagBits2::eNone;
            slot.access = vk::AccessFlagBits2::eNone;

            // Zero-initialize buffer contents (e.g. FI_Counters).
            const vk::DeviceSize fill_size = Common::AlignDown(buf_size, 4u);
            if (fill_size > 0) {
                scheduler.FillBuffer(vk_buf, 0, fill_size, 0u);
                slot.stage = vk::PipelineStageFlagBits2::eTransfer;
                slot.access = vk::AccessFlagBits2::eTransferWrite;
            }
            if ((desc->initData.type == FFX_RESOURCE_INIT_DATA_TYPE_BUFFER &&
                 desc->initData.buffer != nullptr && desc->initData.size > 0) ||
                (desc->initData.type == FFX_RESOURCE_INIT_DATA_TYPE_VALUE &&
                 desc->initData.size > 0)) {
                vk::BufferMemoryBarrier2 clear_to_copy{};
                if (BuildBufferBarrier(slot, vk::PipelineStageFlagBits2::eTransfer,
                                       vk::AccessFlagBits2::eTransferWrite, clear_to_copy)) {
                    scheduler.PipelineBarrier2(nullptr, std::span{&clear_to_copy, 1}, {});
                }
                const u32 copy_bytes =
                    static_cast<u32>(std::min<vk::DeviceSize>(desc->initData.size, buf_size));
                auto staging = runtime.GetStagingPool().Request(
                    copy_bytes, VideoCore::MemoryType::HostUncached, 16u);
                if (desc->initData.type == FFX_RESOURCE_INIT_DATA_TYPE_BUFFER) {
                    std::memcpy(staging.mapped, desc->initData.buffer, copy_bytes);
                } else {
                    std::memset(staging.mapped, desc->initData.value, copy_bytes);
                }
                staging.Flush();
                const vk::BufferCopy region{
                    .srcOffset = staging.offset,
                    .dstOffset = 0,
                    .size = copy_bytes,
                };
                scheduler.CopyBuffer(staging.buffer->Handle(), vk_buf, std::span{&region, 1});
                slot.stage = vk::PipelineStageFlagBits2::eTransfer;
                slot.access = vk::AccessFlagBits2::eTransferWrite;
            }

            vk::BufferMemoryBarrier2 ready_barrier{};
            if (BuildBufferBarrier(slot, vk::PipelineStageFlagBits2::eComputeShader,
                                   vk::AccessFlagBits2::eShaderRead |
                                       vk::AccessFlagBits2::eShaderWrite,
                                   ready_barrier)) {
                scheduler.PipelineBarrier2(nullptr, std::span{&ready_barrier, 1}, {});
            }

            const u32 slot_idx = static_cast<u32>(internal_slots.size());
            internal_slots.push_back(std::move(slot));
            if (desc->initData.type == FFX_RESOURCE_INIT_DATA_TYPE_BUFFER ||
                desc->initData.type == FFX_RESOURCE_INIT_DATA_TYPE_VALUE) {
                ResourceSlot sentinel{};
                sentinel.valid = true;
                sentinel.is_internal = true;
                sentinel.is_copy_sentinel = true;
                internal_slots.push_back(std::move(sentinel));
            }
            out_res->internalIndex = static_cast<s32>(slot_idx);
            return FFX_OK;
        }
        const vk::Format vk_format = ToVkFormat(desc->resourceDescription.format);
        if (vk_format == vk::Format::eUndefined) {
            LOG_ERROR(Render_Vulkan, "FSR3 CreateResource unsupported format {}",
                      static_cast<u32>(desc->resourceDescription.format));
            return FFX_ERROR_INVALID_ARGUMENT;
        }
        const u32 width = std::max(desc->resourceDescription.width, 1u);
        const u32 height = std::max(desc->resourceDescription.height, 1u);
        const u32 mip_levels = desc->resourceDescription.mipCount == 0
                                   ? static_cast<u32>(std::bit_width(std::max(width, height)))
                                   : desc->resourceDescription.mipCount;

        vk::ImageUsageFlags usage = vk::ImageUsageFlagBits::eSampled |
                                    vk::ImageUsageFlagBits::eTransferSrc |
                                    vk::ImageUsageFlagBits::eTransferDst;
        if (desc->resourceDescription.usage & FFX_RESOURCE_USAGE_UAV) {
            usage |= vk::ImageUsageFlagBits::eStorage;
        }
        if (desc->resourceDescription.usage & FFX_RESOURCE_USAGE_RENDERTARGET) {
            usage |= vk::ImageUsageFlagBits::eColorAttachment;
        }

        const VkImageCreateInfo image_ci{
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = static_cast<VkFormat>(vk_format),
            .extent = {width, height, 1u},
            .mipLevels = mip_levels,
            .arrayLayers = 1u,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = static_cast<VkImageUsageFlags>(usage),
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
        const VmaAllocationCreateInfo alloc_ci{
            .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        };
        VkImage raw_image = VK_NULL_HANDLE;
        VmaAllocation alloc = VK_NULL_HANDLE;
        const VkResult vres =
            vmaCreateImage(instance.GetAllocator(), &image_ci, &alloc_ci, &raw_image, &alloc, nullptr);
        if (vres != VK_SUCCESS || !raw_image) {
            LOG_ERROR(Render_Vulkan, "FSR3 vmaCreateImage failed: {}", static_cast<s32>(vres));
            return FFX_ERROR_OUT_OF_MEMORY;
        }

        const auto device = instance.GetDevice();
        const vk::Image vk_img{raw_image};

        const vk::ImageViewCreateInfo srv_ci{
            .image = vk_img,
            .viewType = vk::ImageViewType::e2D,
            .format = vk_format,
            .subresourceRange =
                {
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .baseMipLevel = 0,
                    .levelCount = mip_levels,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                },
        };
        vk::ImageView srv_view = device.createImageView(srv_ci).value;

        std::vector<vk::ImageView> mip_views;
        if (desc->resourceDescription.usage & FFX_RESOURCE_USAGE_UAV) {
            mip_views.reserve(mip_levels);
            for (u32 m = 0; m < mip_levels; ++m) {
                const vk::ImageViewCreateInfo uav_ci{
                    .image = vk_img,
                    .viewType = vk::ImageViewType::e2D,
                    .format = vk_format,
                    .subresourceRange =
                        {
                            .aspectMask = vk::ImageAspectFlagBits::eColor,
                            .baseMipLevel = m,
                            .levelCount = 1,
                            .baseArrayLayer = 0,
                            .layerCount = 1,
                        },
                };
                mip_views.push_back(device.createImageView(uav_ci).value);
            }
        }

        ResourceSlot slot{};
        slot.valid = true;
        slot.is_internal = true;
        slot.image = vk_img;
        slot.allocation = alloc;
        slot.srv_view = srv_view;
        slot.mip_views = std::move(mip_views);
        slot.vk_format = vk_format;
        slot.aspect = vk::ImageAspectFlagBits::eColor;
        slot.mip_levels = mip_levels;
        slot.desc = desc->resourceDescription;
        slot.desc.mipCount = mip_levels;
        slot.layout = vk::ImageLayout::eUndefined;
        slot.stage = vk::PipelineStageFlagBits2::eNone;
        slot.access = vk::AccessFlagBits2::eNone;

        // Always zero-initialize internal textures on creation (mitigates Intel undefined-content hangs).
        TransitionSlot(slot, vk::ImageLayout::eTransferDstOptimal,
                       vk::PipelineStageFlagBits2::eTransfer,
                       vk::AccessFlagBits2::eTransferWrite);
        vk::ClearColorValue zero_clear{};
        if (IsUintFormat(vk_format)) {
            zero_clear.uint32 = std::array<u32, 4>{0u, 0u, 0u, 0u};
        } else if (IsSintFormat(vk_format)) {
            zero_clear.int32 = std::array<s32, 4>{0, 0, 0, 0};
        } else {
            zero_clear.float32 = std::array<float, 4>{0.f, 0.f, 0.f, 0.f};
        }
        const vk::ImageSubresourceRange full_range{
            .aspectMask = vk::ImageAspectFlagBits::eColor,
            .baseMipLevel = 0,
            .levelCount = mip_levels,
            .baseArrayLayer = 0,
            .layerCount = 1,
        };
        scheduler.ClearColorImage(vk_img, vk::ImageLayout::eTransferDstOptimal, zero_clear,
                                  std::span{&full_range, 1});

        if ((desc->initData.type == FFX_RESOURCE_INIT_DATA_TYPE_BUFFER &&
             desc->initData.buffer != nullptr && desc->initData.size > 0) ||
            (desc->initData.type == FFX_RESOURCE_INIT_DATA_TYPE_VALUE && desc->initData.size > 0 &&
             desc->initData.value != 0)) {
            const vk::ImageMemoryBarrier2 clear_to_copy{
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = vk::ImageLayout::eTransferDstOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = vk_img,
                .subresourceRange = full_range,
            };
            scheduler.PipelineBarrier2(nullptr, {}, std::span{&clear_to_copy, 1});

            // CopyBufferToImage requires bufferOffset aligned to a multiple of the texel block
            // size (and 4/16 bytes optimal for DMA).
            auto staging = runtime.GetStagingPool().Request(
                desc->initData.size, VideoCore::MemoryType::HostUncached, 16u);
            if (desc->initData.type == FFX_RESOURCE_INIT_DATA_TYPE_BUFFER) {
                std::memcpy(staging.mapped, desc->initData.buffer, desc->initData.size);
            } else {
                std::memset(staging.mapped, desc->initData.value, desc->initData.size);
            }
            staging.Flush();

            const vk::BufferImageCopy region{
                .bufferOffset = staging.offset,
                .bufferRowLength = 0,
                .bufferImageHeight = 0,
                .imageSubresource =
                    {
                        .aspectMask = vk::ImageAspectFlagBits::eColor,
                        .mipLevel = 0,
                        .baseArrayLayer = 0,
                        .layerCount = 1,
                    },
                .imageOffset = {0, 0, 0},
                .imageExtent = {width, height, 1u},
            };
            scheduler.CopyBufferToImage(staging.buffer->Handle(), vk_img,
                                        vk::ImageLayout::eTransferDstOptimal,
                                        std::span{&region, 1});
        }

        const vk::ImageLayout init_layout = StateToVkLayout(desc->initialState);
        const vk::PipelineStageFlags2 init_stage = vk::PipelineStageFlagBits2::eComputeShader;
        const vk::AccessFlags2 init_access =
            init_layout == vk::ImageLayout::eGeneral
                ? (vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite)
                : vk::AccessFlagBits2::eShaderRead;
        TransitionSlot(slot, init_layout, init_stage, init_access);

        const u32 slot_idx = static_cast<u32>(internal_slots.size());
        internal_slots.push_back(std::move(slot));

        // SDK calls ffxSafeReleaseCopyResource(idx + 1) during cleanup for initialized resources;
        // reserve a dedicated sentinel at idx + 1 so neighboring resources are never hit.
        if (desc->initData.type == FFX_RESOURCE_INIT_DATA_TYPE_BUFFER ||
            desc->initData.type == FFX_RESOURCE_INIT_DATA_TYPE_VALUE) {
            ResourceSlot sentinel{};
            sentinel.valid = true;
            sentinel.is_internal = true;
            sentinel.is_copy_sentinel = true;
            internal_slots.push_back(std::move(sentinel));
        }

        out_res->internalIndex = static_cast<s32>(slot_idx);
        return FFX_OK;
    }

    FfxErrorCode CreateComputePipeline(FfxEffect effect, FfxPass pass, u32 permutation_options,
                                       const FfxPipelineDescription* desc,
                                       FfxPipelineState* out_pipeline) {
        PassShaderInfo shader_info{};
        bool found = false;
        u32 force64_mask = kPermForceWave64Upscaler;
        const char* effect_tag = "FSR3";
        switch (effect) {
        case FFX_EFFECT_FSR3UPSCALER:
            found = GetPassShaderInfo(static_cast<FfxFsr3UpscalerPass>(pass), permutation_options,
                                      shader_info);
            force64_mask = kPermForceWave64Upscaler;
            effect_tag = "FSR3";
            break;
        case FFX_EFFECT_OPTICALFLOW:
            found = GetOpticalFlowPassShaderInfo(static_cast<FfxOpticalflowPass>(pass),
                                                 permutation_options, shader_info);
            force64_mask = kPermForceWave64OpticalFlow;
            effect_tag = "FSR3-OF";
            break;
        case FFX_EFFECT_FRAMEINTERPOLATION:
            found = GetFrameInterpolationPassShaderInfo(
                static_cast<FfxFrameInterpolationPass>(pass), permutation_options, shader_info);
            force64_mask = kPermForceWave64FrameInterp;
            effect_tag = "FSR3-FI";
            break;
        default:
            found = false;
            break;
        }
        if (!found) {
            LOG_ERROR(Render_Vulkan, "{} missing SPIR-V shader for pass {}", effect_tag,
                      static_cast<u32>(pass));
            return FFX_ERROR_INVALID_ARGUMENT;
        }

        std::vector<vk::DescriptorSetLayoutBinding> bindings;
        bindings.reserve(shader_info.srv_textures.size() + shader_info.uav_textures.size() +
                         shader_info.srv_buffers.size() + shader_info.uav_buffers.size() +
                         shader_info.constant_buffers.size() + 2);

        for (const auto& s : shader_info.srv_textures) {
            bindings.push_back({
                .binding = s.binding,
                .descriptorType = vk::DescriptorType::eSampledImage,
                .descriptorCount = 1,
                .stageFlags = vk::ShaderStageFlagBits::eCompute,
            });
        }
        for (const auto& u : shader_info.uav_textures) {
            bindings.push_back({
                .binding = u.binding,
                .descriptorType = vk::DescriptorType::eStorageImage,
                .descriptorCount = 1,
                .stageFlags = vk::ShaderStageFlagBits::eCompute,
            });
        }
        for (const auto& sb : shader_info.srv_buffers) {
            bindings.push_back({
                .binding = sb.binding,
                .descriptorType = vk::DescriptorType::eStorageBuffer,
                .descriptorCount = 1,
                .stageFlags = vk::ShaderStageFlagBits::eCompute,
            });
        }
        for (const auto& ub : shader_info.uav_buffers) {
            bindings.push_back({
                .binding = ub.binding,
                .descriptorType = vk::DescriptorType::eStorageBuffer,
                .descriptorCount = 1,
                .stageFlags = vk::ShaderStageFlagBits::eCompute,
            });
        }
        for (const auto& cb : shader_info.constant_buffers) {
            bindings.push_back({
                .binding = cb.binding,
                .descriptorType = vk::DescriptorType::eUniformBuffer,
                .descriptorCount = 1,
                .stageFlags = vk::ShaderStageFlagBits::eCompute,
            });
        }
        if (shader_info.sampler_layout == SamplerLayout::PointAndLinear) {
            bindings.push_back({
                .binding = kPointSamplerBinding,
                .descriptorType = vk::DescriptorType::eSampler,
                .descriptorCount = 1,
                .stageFlags = vk::ShaderStageFlagBits::eCompute,
            });
            bindings.push_back({
                .binding = kLinearSamplerBinding,
                .descriptorType = vk::DescriptorType::eSampler,
                .descriptorCount = 1,
                .stageFlags = vk::ShaderStageFlagBits::eCompute,
            });
        } else if (shader_info.sampler_layout == SamplerLayout::LinearOnlyAt1000) {
            bindings.push_back({
                .binding = kPointSamplerBinding, // FI declares s_LinearClamp at binding 1000
                .descriptorType = vk::DescriptorType::eSampler,
                .descriptorCount = 1,
                .stageFlags = vk::ShaderStageFlagBits::eCompute,
            });
        }

        const auto device = instance.GetDevice();
        const vk::DescriptorSetLayoutCreateInfo set_ci{
            .flags = vk::DescriptorSetLayoutCreateFlags{},
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        };
        vk::DescriptorSetLayout set_layout = device.createDescriptorSetLayout(set_ci).value;

        const vk::PipelineLayoutCreateInfo layout_ci{
            .setLayoutCount = 1,
            .pSetLayouts = &set_layout,
        };
        vk::PipelineLayout pipe_layout = device.createPipelineLayout(layout_ci).value;

        const vk::ShaderModule mod = CompileSPV(shader_info.spirv, device);
        const bool want_wave64 =
            instance.IsComputeSubgroupSize64Supported() && (permutation_options & force64_mask) != 0;
        const vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo subgroup_size_ci{
            .requiredSubgroupSize = 64,
        };
        const vk::ComputePipelineCreateInfo pipe_ci{
            .stage =
                {
                    .pNext = want_wave64 ? &subgroup_size_ci : nullptr,
                    .stage = vk::ShaderStageFlagBits::eCompute,
                    .module = mod,
                    .pName = "main",
                },
            .layout = pipe_layout,
        };
        auto [pipe_res, vk_pipeline] = device.createComputePipeline({}, pipe_ci);
        device.destroyShaderModule(mod);
        if (pipe_res != vk::Result::eSuccess || !vk_pipeline) {
            device.destroyPipelineLayout(pipe_layout);
            device.destroyDescriptorSetLayout(set_layout);
            LOG_ERROR(Render_Vulkan, "{} createComputePipeline failed for pass {}: {}", effect_tag,
                      static_cast<u32>(pass), vk::to_string(pipe_res));
            return FFX_ERROR_BACKEND_API_ERROR;
        }

        auto copy_wide_name = [](wchar_t (&dst)[FFX_RESOURCE_NAME_SIZE], const wchar_t* src) {
            if (!src) {
                dst[0] = L'\0';
                return;
            }
            std::wcsncpy(dst, src, FFX_RESOURCE_NAME_SIZE - 1);
            dst[FFX_RESOURCE_NAME_SIZE - 1] = L'\0';
        };

        auto* obj = new PipelineObject();
        obj->pipeline = vk_pipeline;
        obj->layout = pipe_layout;
        obj->set_layout = set_layout;
        obj->sampler_layout = shader_info.sampler_layout;
        obj->debug_name = (desc && desc->name[0] != L'\0')
                              ? WideToAscii(desc->name)
                              : (std::string(effect_tag) + "-PASS-" +
                                 std::to_string(static_cast<u32>(pass)));
        obj->srv_textures.assign(shader_info.srv_textures.begin(), shader_info.srv_textures.end());
        obj->uav_textures.assign(shader_info.uav_textures.begin(), shader_info.uav_textures.end());
        obj->srv_buffers.assign(shader_info.srv_buffers.begin(), shader_info.srv_buffers.end());
        obj->uav_buffers.assign(shader_info.uav_buffers.begin(), shader_info.uav_buffers.end());
        obj->constant_buffers.assign(shader_info.constant_buffers.begin(),
                                     shader_info.constant_buffers.end());
        owned_pipelines.push_back(obj);

        *out_pipeline = {};
        out_pipeline->rootSignature =
            reinterpret_cast<FfxRootSignature>(static_cast<VkPipelineLayout>(pipe_layout));
        out_pipeline->pipeline = reinterpret_cast<FfxPipeline>(obj);
        out_pipeline->passId = static_cast<u32>(pass);
        out_pipeline->srvTextureCount = static_cast<u32>(shader_info.srv_textures.size());
        out_pipeline->uavTextureCount = static_cast<u32>(shader_info.uav_textures.size());
        out_pipeline->srvBufferCount = static_cast<u32>(shader_info.srv_buffers.size());
        out_pipeline->uavBufferCount = static_cast<u32>(shader_info.uav_buffers.size());
        out_pipeline->constCount = static_cast<u32>(shader_info.constant_buffers.size());

        for (u32 i = 0; i < out_pipeline->srvTextureCount; ++i) {
            out_pipeline->srvTextureBindings[i].slotIndex = shader_info.srv_textures[i].binding;
            out_pipeline->srvTextureBindings[i].arrayIndex = 0;
            copy_wide_name(out_pipeline->srvTextureBindings[i].name,
                           shader_info.srv_textures[i].name);
        }
        for (u32 i = 0; i < out_pipeline->uavTextureCount; ++i) {
            out_pipeline->uavTextureBindings[i].slotIndex = shader_info.uav_textures[i].binding;
            out_pipeline->uavTextureBindings[i].arrayIndex = 0;
            copy_wide_name(out_pipeline->uavTextureBindings[i].name,
                           shader_info.uav_textures[i].name);
        }
        for (u32 i = 0; i < out_pipeline->srvBufferCount; ++i) {
            out_pipeline->srvBufferBindings[i].slotIndex = shader_info.srv_buffers[i].binding;
            out_pipeline->srvBufferBindings[i].arrayIndex = 0;
            copy_wide_name(out_pipeline->srvBufferBindings[i].name,
                           shader_info.srv_buffers[i].name);
        }
        for (u32 i = 0; i < out_pipeline->uavBufferCount; ++i) {
            out_pipeline->uavBufferBindings[i].slotIndex = shader_info.uav_buffers[i].binding;
            out_pipeline->uavBufferBindings[i].arrayIndex = 0;
            copy_wide_name(out_pipeline->uavBufferBindings[i].name,
                           shader_info.uav_buffers[i].name);
        }
        for (u32 i = 0; i < out_pipeline->constCount; ++i) {
            out_pipeline->constantBufferBindings[i].slotIndex =
                shader_info.constant_buffers[i].binding;
            out_pipeline->constantBufferBindings[i].arrayIndex = 0;
            copy_wide_name(out_pipeline->constantBufferBindings[i].name,
                           shader_info.constant_buffers[i].name);
        }
        if (desc) {
            copy_wide_name(out_pipeline->name, desc->name);
        }
        return FFX_OK;
    }

    std::tuple<vk::Buffer, vk::DeviceSize, u32> StageUniformBytes(const void* data, u32 bytes) {
        // GLSL std140 UBOs (notably cbFSR3Upscaler at 148->160 bytes) round block size to 16B.
        const u32 aligned_size = Common::AlignUp(std::max(bytes, 16u), 16u);
        auto staging = runtime.GetStagingPool().Request(
            aligned_size, VideoCore::MemoryType::HostUncached, instance.UniformMinAlignment());
        if (staging.mapped) {
            if (bytes > 0 && data) {
                std::memcpy(staging.mapped, data, bytes);
            }
            if (aligned_size > bytes) {
                std::memset(staging.mapped + bytes, 0, aligned_size - bytes);
            }
        }
        staging.Flush();
        return {staging.buffer->Handle(), staging.offset, aligned_size};
    }

    std::tuple<vk::Buffer, vk::DeviceSize, u32> ResolveConstantBuffer(const FfxConstantBuffer& cb) {
        const u32 bytes = cb.num32BitEntries * sizeof(u32);
        const u32 aligned_bytes = Common::AlignUp(std::max(bytes, 16u), 16u);
        const u8* ptr = reinterpret_cast<const u8*>(cb.data);
        for (auto it = staged_cbs.rbegin(); it != staged_cbs.rend(); ++it) {
            if (it->cpu_copy.data() == ptr && it->aligned_size >= aligned_bytes) {
                return {it->buffer, it->offset, aligned_bytes};
            }
        }
        return StageUniformBytes(cb.data, bytes);
    }

    void BindAndPushCompute(vk::Pipeline vk_pipeline, vk::PipelineLayout layout,
                            vk::DescriptorSetLayout set_layout, SamplerLayout sampler_layout,
                            std::span<const vk::WriteDescriptorSet> writes,
                            const Shader::PushData* push_data = nullptr) {
        // FSR3 pipelines bind set 0 / compute pipeline directly via Scheduler, so notify
        // Skipcache that guest compute pipeline & descriptor delta state were overwritten.
        auto& sc = VideoCore::Skipcache::Framework::Instance();
        sc.BumpForeignPipelineGen(1);
        scheduler.BindPipeline(vk::PipelineBindPoint::eCompute, vk_pipeline);
        if (push_data) {
            scheduler.PushConstants(instance.IsMaintenance6Supported(),
                                    vk::PipelineBindPoint::eCompute, layout,
                                    vk::ShaderStageFlagBits::eCompute, *push_data);
        }
        std::array<vk::DescriptorImageInfo, 2> sampler_infos = {{
            {.sampler = point_clamp_sampler},
            {.sampler = linear_clamp_sampler},
        }};
        std::array<vk::WriteDescriptorSet, 48> all_writes{};
        u32 total_writes =
            static_cast<u32>(std::min<size_t>(writes.size(), all_writes.size() - 2));
        for (u32 i = 0; i < total_writes; ++i) {
            all_writes[i] = writes[i];
        }
        if (sampler_layout == SamplerLayout::PointAndLinear) {
            all_writes[total_writes++] = vk::WriteDescriptorSet{
                .dstBinding = kPointSamplerBinding,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eSampler,
                .pImageInfo = &sampler_infos[0],
            };
            all_writes[total_writes++] = vk::WriteDescriptorSet{
                .dstBinding = kLinearSamplerBinding,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eSampler,
                .pImageInfo = &sampler_infos[1],
            };
        } else if (sampler_layout == SamplerLayout::LinearOnlyAt1000) {
            all_writes[total_writes++] = vk::WriteDescriptorSet{
                .dstBinding = kPointSamplerBinding, // FI binds s_LinearClamp at binding 1000
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eSampler,
                .pImageInfo = &sampler_infos[1],
            };
        }
        if (total_writes > 0 && desc_heap) {
            sc.BumpForeignPushGen(1);
            scheduler.BindHeapDescSet(desc_heap.get(), set_layout, layout,
                                      vk::PipelineBindPoint::eCompute, scheduler.CurrentTick(),
                                      std::span{all_writes.data(), total_writes});
        }
    }

    void ExecuteClearJob(const FfxClearFloatJobDescription& job) {
        ResourceSlot* slot = ResolveSlot(job.target);
        if (!slot) {
            return;
        }
        if (slot->is_buffer) {
            if (!slot->buffer || slot->buffer_size < 4) {
                return;
            }
            vk::BufferMemoryBarrier2 b{};
            if (BuildBufferBarrier(*slot, vk::PipelineStageFlagBits2::eTransfer,
                                   vk::AccessFlagBits2::eTransferWrite, b)) {
                scheduler.PipelineBarrier2(nullptr, std::span{&b, 1}, {});
            }
            u32 clear_u32 = 0;
            std::memcpy(&clear_u32, &job.color[0], sizeof(u32));
            scheduler.FillBuffer(slot->buffer, 0, Common::AlignDown(slot->buffer_size, 4u),
                                 clear_u32);
            return;
        }
        if (!slot->image) {
            return;
        }
        TransitionSlot(*slot, vk::ImageLayout::eTransferDstOptimal,
                       vk::PipelineStageFlagBits2::eTransfer,
                       vk::AccessFlagBits2::eTransferWrite);

        vk::ClearColorValue clear_val{};
        if (IsUintFormat(slot->vk_format)) {
            std::array<u32, 4> uval{};
            for (size_t i = 0; i < 4; ++i) {
                u32 bits = 0;
                std::memcpy(&bits, &job.color[i], sizeof(u32));
                uval[i] = bits;
            }
            clear_val.uint32 = uval;
        } else if (IsSintFormat(slot->vk_format)) {
            std::array<s32, 4> ival{};
            for (size_t i = 0; i < 4; ++i) {
                s32 bits = 0;
                std::memcpy(&bits, &job.color[i], sizeof(s32));
                ival[i] = bits;
            }
            clear_val.int32 = ival;
        } else {
            clear_val.float32 =
                std::array<float, 4>{job.color[0], job.color[1], job.color[2], job.color[3]};
        }
        const vk::ImageSubresourceRange range{
            .aspectMask = slot->aspect,
            .baseMipLevel = 0,
            .levelCount = slot->mip_levels,
            .baseArrayLayer = 0,
            .layerCount = 1,
        };
        scheduler.ClearColorImage(slot->image, vk::ImageLayout::eTransferDstOptimal, clear_val,
                                  std::span{&range, 1});
    }

    void ExecuteCopyJob(const FfxCopyJobDescription& job) {
        ResourceSlot* src = ResolveSlot(job.src);
        ResourceSlot* dst = ResolveSlot(job.dst);
        if (!src || !dst) {
            return;
        }
        if (src->is_buffer && dst->is_buffer) {
            if (!src->buffer || !dst->buffer) {
                return;
            }
            std::array<vk::BufferMemoryBarrier2, 2> bufs{};
            u32 bc = 0;
            if (BuildBufferBarrier(*src, vk::PipelineStageFlagBits2::eTransfer,
                                   vk::AccessFlagBits2::eTransferRead, bufs[bc])) {
                ++bc;
            }
            if (BuildBufferBarrier(*dst, vk::PipelineStageFlagBits2::eTransfer,
                                   vk::AccessFlagBits2::eTransferWrite, bufs[bc])) {
                ++bc;
            }
            if (bc > 0) {
                scheduler.PipelineBarrier2(nullptr, std::span{bufs.data(), bc}, {});
            }
            const vk::BufferCopy region{
                .srcOffset = 0,
                .dstOffset = 0,
                .size = std::min(src->buffer_size, dst->buffer_size),
            };
            scheduler.CopyBuffer(src->buffer, dst->buffer, std::span{&region, 1});
            return;
        }
        if (!src->image || !dst->image) {
            return;
        }
        TransitionSlot(*src, vk::ImageLayout::eTransferSrcOptimal,
                       vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
        TransitionSlot(*dst, vk::ImageLayout::eTransferDstOptimal,
                       vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite);
        const vk::ImageCopy region{
            .srcSubresource = {.aspectMask = src->aspect, .mipLevel = 0, .layerCount = 1},
            .dstSubresource = {.aspectMask = dst->aspect, .mipLevel = 0, .layerCount = 1},
            .extent = {std::min(src->desc.width, dst->desc.width),
                       std::min(src->desc.height, dst->desc.height), 1u},
        };
        scheduler.CopyImage(src->image, vk::ImageLayout::eTransferSrcOptimal, dst->image,
                            vk::ImageLayout::eTransferDstOptimal, std::span{&region, 1});
    }

    void ExecuteComputeJob(const FfxComputeJobDescription& job) {
        auto* pipe = reinterpret_cast<PipelineObject*>(job.pipeline.pipeline);
        if (!pipe || !pipe->pipeline) {
            LOG_ERROR(Render_Vulkan, "FSR3 compute job has null pipeline");
            return;
        }
        if (job.dimensions[0] == 0 || job.dimensions[1] == 0 || job.dimensions[2] == 0) {
            return;
        }

        std::array<vk::DescriptorImageInfo, 32> img_infos{};
        std::array<vk::DescriptorBufferInfo, 12> buf_infos{};
        std::array<vk::WriteDescriptorSet, 44> writes{};
        std::array<ResourceSlot*, 16> transitioned_uavs{};
        std::array<vk::ImageMemoryBarrier2, 32> job_barriers{};
        std::array<vk::BufferMemoryBarrier2, 8> buf_barriers{};
        std::array<ResourceSlot*, 32> batched_slots{};
        u32 img_count = 0;
        u32 buf_count = 0;
        u32 write_count = 0;
        u32 uav_slot_count = 0;
        u32 barrier_count = 0;
        u32 buf_barrier_count = 0;
        u32 batched_slot_count = 0;

        const auto queue_transition =
            [&](ResourceSlot& slot, vk::ImageLayout desired, vk::PipelineStageFlags2 dst_stage,
                vk::AccessFlags2 dst_access) {
                vk::ImageMemoryBarrier2 barrier{};
                if (!BuildTransitionBarrier(slot, desired, dst_stage, dst_access, barrier)) {
                    return;
                }
                bool conflict = (barrier_count >= job_barriers.size());
                for (u32 b = 0; !conflict && b < batched_slot_count; ++b) {
                    if (batched_slots[b] == &slot) {
                        conflict = true;
                    }
                }
                if (conflict && barrier_count > 0) {
                    scheduler.PipelineBarrier2(
                        nullptr, {}, std::span{job_barriers.data(), barrier_count});
                    barrier_count = 0;
                    batched_slot_count = 0;
                }
                job_barriers[barrier_count++] = barrier;
                if (batched_slot_count < batched_slots.size()) {
                    batched_slots[batched_slot_count++] = &slot;
                }
            };

        for (u32 i = 0; i < job.pipeline.srvTextureCount; ++i) {
            ResourceSlot* slot = ResolveSlot(job.srvTextures[i].resource);
            if (!slot && job.srvTextures[i].resource.internalIndex == 0 &&
                default_uint2_slot > 0 && default_uint2_slot < internal_slots.size() &&
                std::wcscmp(job.pipeline.srvTextureBindings[i].name,
                            L"r_optical_flow_confidence") == 0) {
                // FSR 3.1.4 leaves r_optical_flow_confidence unbound (legacy utexture2D slot).
                slot = &internal_slots[default_uint2_slot];
            }
            if (!slot || !slot->srv_view) {
                LOG_ERROR(Render_Vulkan, "FSR3 '{}' missing SRV binding {} (idx={}, internal={})",
                          pipe->debug_name, job.pipeline.srvTextureBindings[i].slotIndex, i,
                          job.srvTextures[i].resource.internalIndex);
                return;
            }
            const vk::ImageLayout desired =
                (slot->aspect & vk::ImageAspectFlagBits::eDepth)
                    ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                    : vk::ImageLayout::eShaderReadOnlyOptimal;
            queue_transition(*slot, desired, vk::PipelineStageFlagBits2::eComputeShader,
                             vk::AccessFlagBits2::eShaderRead);
            img_infos[img_count] = vk::DescriptorImageInfo{
                .imageView = slot->srv_view,
                .imageLayout = slot->layout,
            };
            writes[write_count++] = vk::WriteDescriptorSet{
                .dstBinding = job.pipeline.srvTextureBindings[i].slotIndex,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eSampledImage,
                .pImageInfo = &img_infos[img_count],
            };
            ++img_count;
        }

        for (u32 i = 0; i < job.pipeline.uavTextureCount; ++i) {
            ResourceSlot* slot = ResolveSlot(job.uavTextures[i].resource);
            if (!slot) {
                LOG_ERROR(Render_Vulkan,
                          "FSR3 '{}' missing UAV slot binding {} (idx={}, internal={})",
                          pipe->debug_name, job.pipeline.uavTextureBindings[i].slotIndex, i,
                          job.uavTextures[i].resource.internalIndex);
                return;
            }
            vk::ImageView uav_view{};
            if (!slot->mip_views.empty()) {
                const u32 mip = std::min<u32>(job.uavTextures[i].mip,
                                              static_cast<u32>(slot->mip_views.size()) - 1u);
                uav_view = slot->mip_views[mip];
            } else if (slot->external && slot->external->uav_view) {
                uav_view = slot->external->uav_view;
            } else {
                uav_view = slot->srv_view;
            }
            if (!uav_view) {
                LOG_ERROR(Render_Vulkan, "FSR3 '{}' null UAV view binding {} (idx={})",
                          pipe->debug_name, job.pipeline.uavTextureBindings[i].slotIndex, i);
                return;
            }
            bool already_transitioned = false;
            for (u32 u = 0; u < uav_slot_count; ++u) {
                if (transitioned_uavs[u] == slot) {
                    already_transitioned = true;
                    break;
                }
            }
            if (!already_transitioned) {
                queue_transition(*slot, vk::ImageLayout::eGeneral,
                                 vk::PipelineStageFlagBits2::eComputeShader,
                                 vk::AccessFlagBits2::eShaderRead |
                                     vk::AccessFlagBits2::eShaderWrite);
                if (uav_slot_count < transitioned_uavs.size()) {
                    transitioned_uavs[uav_slot_count++] = slot;
                }
            }
            img_infos[img_count] = vk::DescriptorImageInfo{
                .imageView = uav_view,
                .imageLayout = vk::ImageLayout::eGeneral,
            };
            writes[write_count++] = vk::WriteDescriptorSet{
                .dstBinding = job.pipeline.uavTextureBindings[i].slotIndex,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eStorageImage,
                .pImageInfo = &img_infos[img_count],
            };
            ++img_count;
        }

        for (u32 i = 0; i < job.pipeline.srvBufferCount; ++i) {
            ResourceSlot* slot = ResolveSlot(job.srvBuffers[i].resource);
            if (!slot || !slot->is_buffer || !slot->buffer) {
                LOG_ERROR(Render_Vulkan,
                          "FSR3 '{}' missing SRV buffer binding {} (idx={}, internal={})",
                          pipe->debug_name, job.pipeline.srvBufferBindings[i].slotIndex, i,
                          job.srvBuffers[i].resource.internalIndex);
                return;
            }
            if (buf_barrier_count < buf_barriers.size() &&
                BuildBufferBarrier(*slot, vk::PipelineStageFlagBits2::eComputeShader,
                                   vk::AccessFlagBits2::eShaderRead,
                                   buf_barriers[buf_barrier_count])) {
                ++buf_barrier_count;
            }
            buf_infos[buf_count] = vk::DescriptorBufferInfo{
                .buffer = slot->buffer,
                .offset = 0,
                .range = VK_WHOLE_SIZE,
            };
            writes[write_count++] = vk::WriteDescriptorSet{
                .dstBinding = job.pipeline.srvBufferBindings[i].slotIndex,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eStorageBuffer,
                .pBufferInfo = &buf_infos[buf_count],
            };
            ++buf_count;
        }

        for (u32 i = 0; i < job.pipeline.uavBufferCount; ++i) {
            ResourceSlot* slot = ResolveSlot(job.uavBuffers[i].resource);
            if (!slot || !slot->is_buffer || !slot->buffer) {
                LOG_ERROR(Render_Vulkan,
                          "FSR3 '{}' missing UAV buffer binding {} (idx={}, internal={})",
                          pipe->debug_name, job.pipeline.uavBufferBindings[i].slotIndex, i,
                          job.uavBuffers[i].resource.internalIndex);
                return;
            }
            if (buf_barrier_count < buf_barriers.size() &&
                BuildBufferBarrier(*slot, vk::PipelineStageFlagBits2::eComputeShader,
                                   vk::AccessFlagBits2::eShaderRead |
                                       vk::AccessFlagBits2::eShaderWrite,
                                   buf_barriers[buf_barrier_count])) {
                ++buf_barrier_count;
            }
            buf_infos[buf_count] = vk::DescriptorBufferInfo{
                .buffer = slot->buffer,
                .offset = 0,
                .range = VK_WHOLE_SIZE,
            };
            writes[write_count++] = vk::WriteDescriptorSet{
                .dstBinding = job.pipeline.uavBufferBindings[i].slotIndex,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eStorageBuffer,
                .pBufferInfo = &buf_infos[buf_count],
            };
            ++buf_count;
        }

        if (barrier_count > 0 || buf_barrier_count > 0) {
            scheduler.PipelineBarrier2(nullptr,
                                       std::span{buf_barriers.data(), buf_barrier_count},
                                       std::span{job_barriers.data(), barrier_count});
        }

        for (u32 i = 0; i < job.pipeline.constCount; ++i) {
            const u32 bytes = job.cbs[i].num32BitEntries * sizeof(u32);
            if (bytes == 0) {
                LOG_ERROR(Render_Vulkan, "FSR3 '{}' zero-sized CB binding {} (idx={})",
                          pipe->debug_name, job.pipeline.constantBufferBindings[i].slotIndex, i);
                return;
            }
            auto [vk_buf, offset, aligned_range] = ResolveConstantBuffer(job.cbs[i]);
            buf_infos[buf_count] = vk::DescriptorBufferInfo{
                .buffer = vk_buf,
                .offset = offset,
                .range = aligned_range,
            };
            writes[write_count++] = vk::WriteDescriptorSet{
                .dstBinding = job.pipeline.constantBufferBindings[i].slotIndex,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eUniformBuffer,
                .pBufferInfo = &buf_infos[buf_count],
            };
            ++buf_count;
        }

        BindAndPushCompute(pipe->pipeline, pipe->layout, pipe->set_layout, pipe->sampler_layout,
                           std::span{writes.data(), write_count});
        scheduler.Dispatch(job.dimensions[0], job.dimensions[1], job.dimensions[2]);
    }
};

namespace {

Backend::Impl* GetImpl(FfxInterface* iface) noexcept {
    if (!iface || !iface->scratchBuffer) {
        return nullptr;
    }
    return static_cast<Backend::Impl*>(iface->scratchBuffer);
}

FfxVersionNumber CallbackGetSdkVersion(FfxInterface*) {
    return FFX_SDK_MAKE_VERSION(FFX_SDK_VERSION_MAJOR, FFX_SDK_VERSION_MINOR, FFX_SDK_VERSION_PATCH);
}

FfxErrorCode CallbackCreateBackendContext(FfxInterface* iface, FfxEffect,
                                          FfxEffectBindlessConfig*, FfxUInt32* out_ctx_id) {
    auto* impl = GetImpl(iface);
    if (!impl || !out_ctx_id) {
        return FFX_ERROR_INVALID_ARGUMENT;
    }
    ++impl->active_effect_contexts;
    *out_ctx_id = impl->next_effect_context_id++;
    return FFX_OK;
}

FfxErrorCode CallbackDestroyBackendContext(FfxInterface* iface, FfxUInt32) {
    auto* impl = GetImpl(iface);
    if (!impl) {
        return FFX_ERROR_INVALID_ARGUMENT;
    }
    if (impl->active_effect_contexts > 0) {
        --impl->active_effect_contexts;
    }
    if (impl->active_effect_contexts == 0) {
        impl->jobs.clear();
        impl->dynamic_slots.clear();
        impl->staged_cbs.clear();
    }
    return FFX_OK;
}

FfxErrorCode CallbackGetDeviceCapabilities(FfxInterface* iface, FfxDeviceCapabilities* out_caps) {
    auto* impl = GetImpl(iface);
    if (!impl || !out_caps) {
        return FFX_ERROR_INVALID_ARGUMENT;
    }
    const auto& inst = impl->instance;
    const u32 min_lanes = inst.MinSubgroupSize();
    u32 max_lanes = inst.MaxSubgroupSize();
    if (max_lanes >= 64u && min_lanes < 64u && !inst.IsComputeSubgroupSize64Supported()) {
        max_lanes = inst.SubgroupSize();
    }

    *out_caps = {};
    out_caps->maximumSupportedShaderModel = FFX_SHADER_MODEL_6_6;
    out_caps->waveLaneCountMin = min_lanes;
    out_caps->waveLaneCountMax = max_lanes;
    out_caps->fp16Supported = inst.IsShaderFloat16Supported() && impl->owner.AllowFp16();
    out_caps->raytracingSupported = false;
    out_caps->deviceCoherentMemorySupported = false;
    out_caps->dedicatedAllocationSupported = true;
    out_caps->bufferMarkerSupported = false;
    out_caps->extendedSynchronizationSupported = true;
    out_caps->shaderStorageBufferArrayNonUniformIndexing = true;
    return FFX_OK;
}

FfxErrorCode CallbackCreateResource(FfxInterface* iface, const FfxCreateResourceDescription* desc,
                                    FfxUInt32, FfxResourceInternal* out_res) {
    auto* impl = GetImpl(iface);
    if (!impl) {
        return FFX_ERROR_INVALID_ARGUMENT;
    }
    return impl->CreateInternalResource(desc, out_res);
}

FfxErrorCode CallbackRegisterResource(FfxInterface* iface, const FfxResource* in_res, FfxUInt32,
                                      FfxResourceInternal* out_res) {
    auto* impl = GetImpl(iface);
    if (!impl || !out_res) {
        return FFX_ERROR_INVALID_ARGUMENT;
    }
    if (!in_res || !in_res->resource) {
        out_res->internalIndex = FFX_FSR3UPSCALER_RESOURCE_IDENTIFIER_NULL;
        return FFX_OK;
    }
    auto* ext = static_cast<ExternalImageResource*>(in_res->resource);
    if (!ext->image || !ext->srv_view) {
        out_res->internalIndex = FFX_FSR3UPSCALER_RESOURCE_IDENTIFIER_NULL;
        return FFX_OK;
    }

    ResourceSlot slot{};
    slot.valid = true;
    slot.is_internal = false;
    slot.image = ext->image;
    slot.srv_view = ext->srv_view;
    slot.vk_format = ext->vk_format;
    slot.aspect = ext->aspect;
    slot.mip_levels = 1;
    slot.desc = in_res->description;
    slot.layout = ext->layout;
    slot.stage = ext->stage;
    slot.access = ext->access;
    slot.external = ext;

    const u32 dyn_idx = static_cast<u32>(impl->dynamic_slots.size());
    impl->dynamic_slots.push_back(std::move(slot));
    out_res->internalIndex = static_cast<s32>(kDynamicSlotBase + dyn_idx);
    return FFX_OK;
}

FfxResource CallbackGetResource(FfxInterface* iface, FfxResourceInternal res) {
    auto* impl = GetImpl(iface);
    FfxResource out{};
    if (!impl) {
        return out;
    }
    ResourceSlot* slot = impl->ResolveSlot(res);
    if (!slot) {
        return out;
    }
    out.description = slot->desc;
    out.resource = slot->external;
    return out;
}

FfxErrorCode CallbackUnregisterResources(FfxInterface* iface, FfxCommandList, FfxUInt32) {
    auto* impl = GetImpl(iface);
    if (!impl) {
        return FFX_ERROR_INVALID_ARGUMENT;
    }
    impl->dynamic_slots.clear();
    return FFX_OK;
}

FfxResourceDescription CallbackGetResourceDescription(FfxInterface* iface,
                                                      FfxResourceInternal res) {
    auto* impl = GetImpl(iface);
    if (!impl) {
        return {};
    }
    ResourceSlot* slot = impl->ResolveSlot(res);
    return slot ? slot->desc : FfxResourceDescription{};
}

FfxErrorCode CallbackDestroyResource(FfxInterface* iface, FfxResourceInternal res, FfxUInt32) {
    auto* impl = GetImpl(iface);
    if (!impl) {
        return FFX_ERROR_INVALID_ARGUMENT;
    }
    const s32 idx = res.internalIndex;
    if (idx <= 0 || idx >= static_cast<s32>(kDynamicSlotBase)) {
        return FFX_OK;
    }
    if (static_cast<u32>(idx) < impl->internal_slots.size()) {
        impl->DestroySlotDeferred(impl->internal_slots[idx]);
    }
    return FFX_OK;
}

FfxErrorCode CallbackStageConstantBufferData(FfxInterface* iface, void* data, FfxUInt32 size,
                                             FfxConstantBuffer* out_cb) {
    auto* impl = GetImpl(iface);
    if (!impl || !data || !out_cb || size == 0) {
        return FFX_ERROR_INVALID_ARGUMENT;
    }
    auto [vk_buf, vk_off, aligned_size] = impl->StageUniformBytes(data, size);

    StagedCb entry{};
    entry.cpu_copy.resize(size);
    std::memcpy(entry.cpu_copy.data(), data, size);
    entry.requested_size = size;
    entry.aligned_size = aligned_size;
    entry.buffer = vk_buf;
    entry.offset = vk_off;
    impl->staged_cbs.push_back(std::move(entry));

    out_cb->num32BitEntries = (size + sizeof(u32) - 1u) / sizeof(u32);
    out_cb->data = reinterpret_cast<u32*>(impl->staged_cbs.back().cpu_copy.data());
    return FFX_OK;
}

FfxErrorCode CallbackCreatePipeline(FfxInterface* iface, FfxEffect effect, FfxPass pass,
                                    uint32_t permutation_options,
                                    const FfxPipelineDescription* desc, FfxUInt32,
                                    FfxPipelineState* out_pipeline) {
    auto* impl = GetImpl(iface);
    if (!impl || !out_pipeline) {
        return FFX_ERROR_INVALID_ARGUMENT;
    }
    return impl->CreateComputePipeline(effect, pass, permutation_options, desc, out_pipeline);
}

FfxErrorCode CallbackDestroyPipeline(FfxInterface* iface, FfxPipelineState* pipeline, FfxUInt32) {
    auto* impl = GetImpl(iface);
    if (!impl || !pipeline || !pipeline->pipeline) {
        return FFX_OK;
    }
    auto* obj = reinterpret_cast<PipelineObject*>(pipeline->pipeline);
    auto it = std::find(impl->owned_pipelines.begin(), impl->owned_pipelines.end(), obj);
    if (it != impl->owned_pipelines.end()) {
        impl->owned_pipelines.erase(it);
        impl->DestroyPipelineObjectDeferred(obj);
    }
    *pipeline = {};
    return FFX_OK;
}

FfxErrorCode CallbackScheduleGpuJob(FfxInterface* iface, const FfxGpuJobDescription* job) {
    auto* impl = GetImpl(iface);
    if (!impl || !job) {
        return FFX_ERROR_INVALID_ARGUMENT;
    }
    impl->jobs.push_back(*job);
    return FFX_OK;
}

FfxErrorCode CallbackExecuteGpuJobs(FfxInterface* iface, FfxCommandList, FfxUInt32) {
    auto* impl = GetImpl(iface);
    if (!impl) {
        return FFX_ERROR_INVALID_ARGUMENT;
    }
    ++impl->dispatch_counter;

    for (const auto& job : impl->jobs) {
        switch (job.jobType) {
        case FFX_GPU_JOB_CLEAR_FLOAT:
            impl->ExecuteClearJob(job.clearJobDescriptor);
            break;
        case FFX_GPU_JOB_COPY:
            impl->ExecuteCopyJob(job.copyJobDescriptor);
            break;
        case FFX_GPU_JOB_COMPUTE:
            impl->ExecuteComputeJob(job.computeJobDescriptor);
            break;
        case FFX_GPU_JOB_DISCARD:
        case FFX_GPU_JOB_BARRIER:
            break;
        default:
            break;
        }
    }
    impl->jobs.clear();
    impl->staged_cbs.clear();
    return FFX_OK;
}

} // namespace

Backend::Backend(const Instance& instance, Scheduler& scheduler, Runtime& runtime, bool allow_fp16)
    : impl_{std::make_unique<Impl>(instance, scheduler, runtime, *this)}, allow_fp16_{allow_fp16} {}

Backend::~Backend() = default;

FfxInterface Backend::MakeFfxInterface() {
    FfxInterface iface{};
    iface.fpGetSDKVersion = CallbackGetSdkVersion;
    iface.fpCreateBackendContext = CallbackCreateBackendContext;
    iface.fpGetDeviceCapabilities = CallbackGetDeviceCapabilities;
    iface.fpDestroyBackendContext = CallbackDestroyBackendContext;
    iface.fpCreateResource = CallbackCreateResource;
    iface.fpRegisterResource = CallbackRegisterResource;
    iface.fpGetResource = CallbackGetResource;
    iface.fpUnregisterResources = CallbackUnregisterResources;
    iface.fpGetResourceDescription = CallbackGetResourceDescription;
    iface.fpDestroyResource = CallbackDestroyResource;
    iface.fpStageConstantBufferDataFunc = CallbackStageConstantBufferData;
    iface.fpCreatePipeline = CallbackCreatePipeline;
    iface.fpDestroyPipeline = CallbackDestroyPipeline;
    iface.fpScheduleGpuJob = CallbackScheduleGpuJob;
    iface.fpExecuteGpuJobs = CallbackExecuteGpuJobs;
    iface.scratchBuffer = impl_.get();
    iface.scratchBufferSize = sizeof(Impl);
    iface.device = reinterpret_cast<FfxDevice>(static_cast<VkDevice>(impl_->instance.GetDevice()));
    return iface;
}

bool Backend::DispatchLunaReactiveMask(ExternalImageResource& post_alpha_srv,
                                       ExternalImageResource& post_opaque_srv,
                                       ExternalImageResource& taa_mask_srv,
                                       ExternalImageResource& out_reactive_uav, u32 width,
                                       u32 height, bool use_taa_mask, float scale, float threshold,
                                       float max_reactive) {
    if (!impl_->reactive_pipeline || !post_alpha_srv.srv_view || !post_opaque_srv.srv_view ||
        !out_reactive_uav.uav_view || width == 0 || height == 0) {
        return false;
    }

    Impl::TransitionExternal(impl_->scheduler, post_alpha_srv,
                             vk::ImageLayout::eShaderReadOnlyOptimal,
                             vk::PipelineStageFlagBits2::eComputeShader,
                             vk::AccessFlagBits2::eShaderRead);
    Impl::TransitionExternal(impl_->scheduler, post_opaque_srv,
                             vk::ImageLayout::eShaderReadOnlyOptimal,
                             vk::PipelineStageFlagBits2::eComputeShader,
                             vk::AccessFlagBits2::eShaderRead);
    if (use_taa_mask && taa_mask_srv.srv_view) {
        Impl::TransitionExternal(impl_->scheduler, taa_mask_srv,
                                 vk::ImageLayout::eShaderReadOnlyOptimal,
                                 vk::PipelineStageFlagBits2::eComputeShader,
                                 vk::AccessFlagBits2::eShaderRead);
    }
    Impl::TransitionExternal(impl_->scheduler, out_reactive_uav, vk::ImageLayout::eGeneral,
                             vk::PipelineStageFlagBits2::eComputeShader,
                             vk::AccessFlagBits2::eShaderWrite);

    const std::array img_infos = {
        vk::DescriptorImageInfo{
            .imageView = post_alpha_srv.srv_view,
            .imageLayout = post_alpha_srv.layout,
        },
        vk::DescriptorImageInfo{
            .imageView = post_opaque_srv.srv_view,
            .imageLayout = post_opaque_srv.layout,
        },
        vk::DescriptorImageInfo{
            .imageView = (use_taa_mask && taa_mask_srv.srv_view) ? taa_mask_srv.srv_view
                                                                 : post_alpha_srv.srv_view,
            .imageLayout =
                (use_taa_mask && taa_mask_srv.srv_view) ? taa_mask_srv.layout : post_alpha_srv.layout,
        },
        vk::DescriptorImageInfo{
            .imageView = out_reactive_uav.uav_view,
            .imageLayout = vk::ImageLayout::eGeneral,
        },
    };
    const std::array writes = {
        vk::WriteDescriptorSet{
            .dstBinding = 0,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eSampledImage,
            .pImageInfo = &img_infos[0],
        },
        vk::WriteDescriptorSet{
            .dstBinding = 1,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eSampledImage,
            .pImageInfo = &img_infos[1],
        },
        vk::WriteDescriptorSet{
            .dstBinding = 2,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eSampledImage,
            .pImageInfo = &img_infos[2],
        },
        vk::WriteDescriptorSet{
            .dstBinding = 3,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eStorageImage,
            .pImageInfo = &img_infos[3],
        },
    };

    const ReactivePushConstants pc{
        .render_size = {static_cast<s32>(width), static_cast<s32>(height)},
        .scale = scale,
        .threshold = threshold,
        .max_reactive = max_reactive,
        .use_taa_mask = (use_taa_mask && taa_mask_srv.srv_view) ? 1u : 0u,
    };
    const Shader::PushData push_data = [&] {
        Shader::PushData pd{};
        static_assert(std::is_trivially_copyable_v<Shader::PushData>);
        static_assert(sizeof(pc) <= sizeof(pd));
        std::memcpy(reinterpret_cast<u8*>(&pd), &pc, sizeof(pc));
        return pd;
    }();

    impl_->BindAndPushCompute(impl_->reactive_pipeline, impl_->reactive_pipeline_layout,
                              impl_->reactive_set_layout, SamplerLayout::None, writes, &push_data);
    impl_->scheduler.Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1u);
    return true;
}

bool Backend::DispatchPostMotionBlur(ExternalImageResource& color_inplace,
                                     ExternalImageResource& present_srv,
                                     ExternalImageResource* hudless_srv,
                                     ExternalImageResource& dilated_mv_srv,
                                     ExternalImageResource& dilated_depth_srv,
                                     ManagedImage& scratch, FfxSurfaceFormat format, u32 width,
                                     u32 height, float strength, float max_radius_px,
                                     float camera_near, float camera_far, bool is_hdr,
                                     bool is_real_frame) {
    if (!impl_->post_mb_pipeline || !color_inplace.image || !color_inplace.srv_view ||
        !present_srv.image || !present_srv.srv_view || !dilated_mv_srv.image ||
        !dilated_mv_srv.srv_view || !dilated_depth_srv.image || !dilated_depth_srv.srv_view ||
        width == 0 || height == 0 || strength <= 0.001f) {
        return false;
    }

    FfxCreateResourceDescription sdesc{};
    sdesc.heapType = FFX_HEAP_TYPE_DEFAULT;
    sdesc.resourceDescription.type = FFX_RESOURCE_TYPE_TEXTURE2D;
    sdesc.resourceDescription.format = format;
    sdesc.resourceDescription.width = width;
    sdesc.resourceDescription.height = height;
    sdesc.resourceDescription.depth = 1;
    sdesc.resourceDescription.mipCount = 1;
    sdesc.resourceDescription.usage = FFX_RESOURCE_USAGE_UAV;
    sdesc.initialState = FFX_RESOURCE_STATE_UNORDERED_ACCESS;
    sdesc.name = L"FSR3_PostMbScratch";
    if (!EnsureManagedImage(scratch, sdesc)) {
        return false;
    }

    const bool has_hudless = hudless_srv && hudless_srv->image && hudless_srv->srv_view;
    ExternalImageResource& hl_ref = has_hudless ? *hudless_srv : present_srv;

    impl_->scheduler.EndRendering();
    Impl::TransitionExternal(impl_->scheduler, color_inplace,
                             vk::ImageLayout::eShaderReadOnlyOptimal,
                             vk::PipelineStageFlagBits2::eComputeShader,
                             vk::AccessFlagBits2::eShaderRead);
    if (&present_srv != &color_inplace) {
        Impl::TransitionExternal(impl_->scheduler, present_srv,
                                 vk::ImageLayout::eShaderReadOnlyOptimal,
                                 vk::PipelineStageFlagBits2::eComputeShader,
                                 vk::AccessFlagBits2::eShaderRead);
    }
    if (has_hudless && &hl_ref != &color_inplace && &hl_ref != &present_srv) {
        Impl::TransitionExternal(impl_->scheduler, hl_ref, vk::ImageLayout::eShaderReadOnlyOptimal,
                                 vk::PipelineStageFlagBits2::eComputeShader,
                                 vk::AccessFlagBits2::eShaderRead);
    }
    Impl::TransitionExternal(impl_->scheduler, dilated_mv_srv,
                             vk::ImageLayout::eShaderReadOnlyOptimal,
                             vk::PipelineStageFlagBits2::eComputeShader,
                             vk::AccessFlagBits2::eShaderRead);
    Impl::TransitionExternal(impl_->scheduler, dilated_depth_srv,
                             vk::ImageLayout::eShaderReadOnlyOptimal,
                             vk::PipelineStageFlagBits2::eComputeShader,
                             vk::AccessFlagBits2::eShaderRead);
    Impl::TransitionExternal(impl_->scheduler, scratch.res, vk::ImageLayout::eGeneral,
                             vk::PipelineStageFlagBits2::eComputeShader,
                             vk::AccessFlagBits2::eShaderWrite);

    const std::array<vk::DescriptorImageInfo, 7> img_infos = {{
        {.imageView = color_inplace.srv_view, .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal},
        {.imageView = present_srv.srv_view, .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal},
        {.imageView = hl_ref.srv_view, .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal},
        {.imageView = dilated_mv_srv.srv_view, .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal},
        {.imageView = dilated_depth_srv.srv_view, .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal},
        {.imageView = scratch.res.uav_view, .imageLayout = vk::ImageLayout::eGeneral},
        {.sampler = impl_->linear_clamp_sampler},
    }};
    const std::array<vk::WriteDescriptorSet, 7> writes = {{
        {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &img_infos[0]},
        {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &img_infos[1]},
        {.dstBinding = 2, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &img_infos[2]},
        {.dstBinding = 3, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &img_infos[3]},
        {.dstBinding = 4, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &img_infos[4]},
        {.dstBinding = 5, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &img_infos[5]},
        {.dstBinding = 6, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &img_infos[6]},
    }};

    const PostMbPushConstants pc{
        .size = {static_cast<s32>(width), static_cast<s32>(height)},
        .strength = strength,
        .max_radius_px = max_radius_px,
        .camera_near = camera_near,
        .camera_far = camera_far,
        .has_hudless = has_hudless ? 1u : 0u,
        .is_hdr = is_hdr ? 1u : 0u,
        .is_real_frame = is_real_frame ? 1u : 0u,
    };
    const Shader::PushData push_data = [&] {
        Shader::PushData pd{};
        static_assert(sizeof(pc) <= sizeof(pd));
        std::memcpy(reinterpret_cast<u8*>(&pd), &pc, sizeof(pc));
        return pd;
    }();

    impl_->BindAndPushCompute(impl_->post_mb_pipeline, impl_->post_mb_pipeline_layout,
                              impl_->post_mb_set_layout, SamplerLayout::None, writes, &push_data);
    impl_->scheduler.Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1u);

    // Copy blurred result from scratch back into color_inplace.
    Impl::TransitionExternal(impl_->scheduler, scratch.res, vk::ImageLayout::eTransferSrcOptimal,
                             vk::PipelineStageFlagBits2::eTransfer,
                             vk::AccessFlagBits2::eTransferRead);
    Impl::TransitionExternal(impl_->scheduler, color_inplace, vk::ImageLayout::eTransferDstOptimal,
                             vk::PipelineStageFlagBits2::eTransfer,
                             vk::AccessFlagBits2::eTransferWrite);
    const vk::ImageCopy region{
        .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
        .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
        .extent = {width, height, 1u},
    };
    impl_->scheduler.CopyImage(scratch.res.image, vk::ImageLayout::eTransferSrcOptimal,
                               color_inplace.image, vk::ImageLayout::eTransferDstOptimal,
                               std::span{&region, 1});
    Impl::TransitionExternal(impl_->scheduler, color_inplace, vk::ImageLayout::eGeneral,
                             vk::PipelineStageFlagBits2::eTransfer,
                             vk::AccessFlagBits2::eTransferRead);
    return true;
}

bool Backend::DispatchScaleOfVector(ExternalImageResource& src_srv,
                                    ExternalImageResource& dst_uav, u32 width, u32 height,
                                    s32 scale) {
    if (!impl_->of_scale_pipeline || !src_srv.image || !src_srv.srv_view || !dst_uav.image ||
        !dst_uav.uav_view || width == 0 || height == 0) {
        return false;
    }
    impl_->scheduler.EndRendering();
    Impl::TransitionExternal(impl_->scheduler, src_srv, vk::ImageLayout::eShaderReadOnlyOptimal,
                             vk::PipelineStageFlagBits2::eComputeShader,
                             vk::AccessFlagBits2::eShaderRead);
    Impl::TransitionExternal(impl_->scheduler, dst_uav, vk::ImageLayout::eGeneral,
                             vk::PipelineStageFlagBits2::eComputeShader,
                             vk::AccessFlagBits2::eShaderWrite);

    const std::array<vk::DescriptorImageInfo, 2> img_infos = {{
        {.imageView = src_srv.srv_view, .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal},
        {.imageView = dst_uav.uav_view, .imageLayout = vk::ImageLayout::eGeneral},
    }};
    const std::array<vk::WriteDescriptorSet, 2> writes = {{
        {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &img_infos[0]},
        {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &img_infos[1]},
    }};
    struct {
        s32 size[2];
        s32 scale;
        s32 pad;
    } pc{{static_cast<s32>(width), static_cast<s32>(height)}, scale, 0};
    const Shader::PushData push_data = [&] {
        Shader::PushData pd{};
        static_assert(sizeof(pc) <= sizeof(pd));
        std::memcpy(reinterpret_cast<u8*>(&pd), &pc, sizeof(pc));
        return pd;
    }();
    impl_->BindAndPushCompute(impl_->of_scale_pipeline, impl_->of_scale_pipeline_layout,
                              impl_->of_scale_set_layout, SamplerLayout::None, writes, &push_data);
    impl_->scheduler.Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1u);
    return true;
}

bool Backend::SnapshotExternalImage(ExternalImageResource& src, ManagedImage& dst,
                                    FfxSurfaceFormat format, u32 width, u32 height,
                                    const wchar_t* name) {
    if (!impl_ || !src.image || width == 0 || height == 0) {
        return false;
    }

    FfxCreateResourceDescription desc{};
    desc.heapType = FFX_HEAP_TYPE_DEFAULT;
    desc.resourceDescription.type = FFX_RESOURCE_TYPE_TEXTURE2D;
    desc.resourceDescription.format = format;
    desc.resourceDescription.width = width;
    desc.resourceDescription.height = height;
    desc.resourceDescription.depth = 1u;
    desc.resourceDescription.mipCount = 1u;
    desc.resourceDescription.usage = FFX_RESOURCE_USAGE_READ_ONLY;
    desc.initialState = FFX_RESOURCE_STATE_COMPUTE_READ;
    desc.name = name;
    if (!EnsureManagedImage(dst, desc)) {
        return false;
    }

    const vk::ImageLayout restore_layout =
        (src.layout == vk::ImageLayout::eUndefined ||
         src.layout == vk::ImageLayout::ePreinitialized)
            ? vk::ImageLayout::eShaderReadOnlyOptimal
            : src.layout;

    Impl::TransitionExternal(impl_->scheduler, src, vk::ImageLayout::eTransferSrcOptimal,
                             vk::PipelineStageFlagBits2::eTransfer,
                             vk::AccessFlagBits2::eTransferRead);
    Impl::TransitionExternal(impl_->scheduler, dst.res, vk::ImageLayout::eTransferDstOptimal,
                             vk::PipelineStageFlagBits2::eTransfer,
                             vk::AccessFlagBits2::eTransferWrite);

    const vk::ImageCopy region{
        .srcSubresource = {.aspectMask = src.aspect, .mipLevel = 0, .baseArrayLayer = 0, .layerCount = 1},
        .srcOffset = {0, 0, 0},
        .dstSubresource = {.aspectMask = dst.res.aspect, .mipLevel = 0, .baseArrayLayer = 0, .layerCount = 1},
        .dstOffset = {0, 0, 0},
        .extent = {width, height, 1u},
    };
    impl_->scheduler.CopyImage(src.image, vk::ImageLayout::eTransferSrcOptimal, dst.res.image,
                               vk::ImageLayout::eTransferDstOptimal, std::span{&region, 1});

    Impl::TransitionExternal(impl_->scheduler, src, restore_layout,
                             vk::PipelineStageFlagBits2::eComputeShader,
                             vk::AccessFlagBits2::eShaderRead);
    Impl::TransitionExternal(impl_->scheduler, dst.res, vk::ImageLayout::eShaderReadOnlyOptimal,
                             vk::PipelineStageFlagBits2::eComputeShader,
                             vk::AccessFlagBits2::eShaderRead);
    return true;
}

bool Backend::BlitExternalImage(ExternalImageResource& src, ManagedImage& dst,
                                FfxSurfaceFormat format, u32 src_w, u32 src_h, u32 dst_w,
                                u32 dst_h, const wchar_t* name) {
    if (!impl_ || !src.image || src_w == 0 || src_h == 0 || dst_w == 0 || dst_h == 0) {
        return false;
    }
    if (src_w == dst_w && src_h == dst_h) {
        return SnapshotExternalImage(src, dst, format, src_w, src_h, name);
    }

    using FF2 = vk::FormatFeatureFlagBits2;
    const vk::Format dst_vk_fmt = ToVkFormat(format);
    if (dst_vk_fmt == vk::Format::eUndefined ||
        !impl_->instance.IsOptimalFormatSupported(src.vk_format, FF2::eBlitSrc) ||
        !impl_->instance.IsOptimalFormatSupported(dst_vk_fmt, FF2::eBlitDst)) {
        return false;
    }
    const vk::Filter filter =
        impl_->instance.IsOptimalFormatSupported(src.vk_format, FF2::eSampledImageFilterLinear)
            ? vk::Filter::eLinear
            : vk::Filter::eNearest;

    FfxCreateResourceDescription desc{};
    desc.heapType = FFX_HEAP_TYPE_DEFAULT;
    desc.resourceDescription.type = FFX_RESOURCE_TYPE_TEXTURE2D;
    desc.resourceDescription.format = format;
    desc.resourceDescription.width = dst_w;
    desc.resourceDescription.height = dst_h;
    desc.resourceDescription.depth = 1u;
    desc.resourceDescription.mipCount = 1u;
    desc.resourceDescription.usage = FFX_RESOURCE_USAGE_UAV;
    desc.initialState = FFX_RESOURCE_STATE_COMPUTE_READ;
    desc.name = name;
    if (!EnsureManagedImage(dst, desc)) {
        return false;
    }

    impl_->scheduler.EndRendering();
    const vk::ImageLayout restore_layout =
        (src.layout == vk::ImageLayout::eUndefined ||
         src.layout == vk::ImageLayout::ePreinitialized)
            ? vk::ImageLayout::eShaderReadOnlyOptimal
            : src.layout;

    const vk::ImageSubresourceRange range{src.aspect, 0, 1, 0, 1};
    const vk::ImageSubresourceRange dst_range{dst.res.aspect, 0, 1, 0, 1};
    const std::array pre{
        vk::ImageMemoryBarrier2{
            .srcStageMask = src.stage != vk::PipelineStageFlagBits2::eNone
                                ? src.stage
                                : vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = src.access,
            .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
            .oldLayout = src.layout,
            .newLayout = vk::ImageLayout::eTransferSrcOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = src.image,
            .subresourceRange = range,
        },
        vk::ImageMemoryBarrier2{
            .srcStageMask = dst.res.stage != vk::PipelineStageFlagBits2::eNone
                                ? dst.res.stage
                                : vk::PipelineStageFlagBits2::eTopOfPipe,
            .srcAccessMask = dst.res.access,
            .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .oldLayout = dst.res.layout,
            .newLayout = vk::ImageLayout::eTransferDstOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = dst.res.image,
            .subresourceRange = dst_range,
        },
    };
    impl_->scheduler.PipelineBarrier2(nullptr, {}, pre);

    const vk::ImageBlit blit_region{
        .srcSubresource = {src.aspect, 0, 0, 1},
        .srcOffsets =
            std::array{vk::Offset3D{0, 0, 0},
                       vk::Offset3D{static_cast<s32>(src_w), static_cast<s32>(src_h), 1}},
        .dstSubresource = {dst.res.aspect, 0, 0, 1},
        .dstOffsets =
            std::array{vk::Offset3D{0, 0, 0},
                       vk::Offset3D{static_cast<s32>(dst_w), static_cast<s32>(dst_h), 1}},
    };
    impl_->scheduler.CommandBuffer().blitImage(src.image, vk::ImageLayout::eTransferSrcOptimal,
                                               dst.res.image, vk::ImageLayout::eTransferDstOptimal,
                                               blit_region, filter);

    const std::array post{
        vk::ImageMemoryBarrier2{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferRead,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
            .oldLayout = vk::ImageLayout::eTransferSrcOptimal,
            .newLayout = restore_layout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = src.image,
            .subresourceRange = range,
        },
        vk::ImageMemoryBarrier2{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
            .oldLayout = vk::ImageLayout::eTransferDstOptimal,
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = dst.res.image,
            .subresourceRange = dst_range,
        },
    };
    impl_->scheduler.PipelineBarrier2(nullptr, {}, post);
    src.layout = restore_layout;
    src.stage = vk::PipelineStageFlagBits2::eComputeShader;
    src.access = vk::AccessFlagBits2::eShaderRead;
    dst.res.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    dst.res.stage = vk::PipelineStageFlagBits2::eComputeShader;
    dst.res.access = vk::AccessFlagBits2::eShaderRead;
    return true;
}

bool Backend::DispatchStandaloneRcas(ExternalImageResource& input_srv,
                                     ExternalImageResource& output_uav, u32 width, u32 height,
                                     float sharpness) {
    impl_->EnsureStandaloneRcasPipeline();
    PipelineObject* pipe = impl_->standalone_rcas_pipeline;
    if (!pipe || !pipe->pipeline || !input_srv.srv_view || !output_uav.uav_view || width == 0 ||
        height == 0 || impl_->default_exposure_slot == 0) {
        return false;
    }

    ResourceSlot& exp_slot = impl_->internal_slots[impl_->default_exposure_slot];
    impl_->TransitionSlot(exp_slot, vk::ImageLayout::eShaderReadOnlyOptimal,
                          vk::PipelineStageFlagBits2::eComputeShader,
                          vk::AccessFlagBits2::eShaderRead);
    Impl::TransitionExternal(impl_->scheduler, input_srv, vk::ImageLayout::eShaderReadOnlyOptimal,
                             vk::PipelineStageFlagBits2::eComputeShader,
                             vk::AccessFlagBits2::eShaderRead);
    Impl::TransitionExternal(impl_->scheduler, output_uav, vk::ImageLayout::eGeneral,
                             vk::PipelineStageFlagBits2::eComputeShader,
                             vk::AccessFlagBits2::eShaderWrite);

    RcasFsr3CbSubset fsr3_cb{};
    fsr3_cb.iRenderSize[0] = static_cast<s32>(width);
    fsr3_cb.iRenderSize[1] = static_cast<s32>(height);
    fsr3_cb.iUpscaleSize[0] = static_cast<s32>(width);
    fsr3_cb.iUpscaleSize[1] = static_cast<s32>(height);
    fsr3_cb.iMaxRenderSize[0] = static_cast<s32>(width);
    fsr3_cb.iMaxRenderSize[1] = static_cast<s32>(height);
    fsr3_cb.iMaxUpscaleSize[0] = static_cast<s32>(width);
    fsr3_cb.iMaxUpscaleSize[1] = static_cast<s32>(height);
    fsr3_cb.fDeltaPreExposure = 1.0f;
    fsr3_cb.fViewSpaceToMetersFactor = 1.0f;

    RcasCb rcas_cb{};
    const float clamped_sharp = std::clamp(sharpness, 0.0f, 1.0f);
    const float remapped = (-2.0f * clamped_sharp) + 2.0f;
    FsrRcasCon(rcas_cb.config, remapped);

    auto [fsr3_buf, fsr3_off, fsr3_range] = impl_->StageUniformBytes(&fsr3_cb, sizeof(fsr3_cb));
    auto [rcas_buf, rcas_off, rcas_range] = impl_->StageUniformBytes(&rcas_cb, sizeof(rcas_cb));

    const std::array img_infos = {
        vk::DescriptorImageInfo{
            .imageView = exp_slot.srv_view,
            .imageLayout = exp_slot.layout,
        },
        vk::DescriptorImageInfo{
            .imageView = input_srv.srv_view,
            .imageLayout = input_srv.layout,
        },
        vk::DescriptorImageInfo{
            .imageView = output_uav.uav_view,
            .imageLayout = vk::ImageLayout::eGeneral,
        },
    };
    const std::array buf_infos = {
        vk::DescriptorBufferInfo{
            .buffer = fsr3_buf,
            .offset = fsr3_off,
            .range = fsr3_range,
        },
        vk::DescriptorBufferInfo{
            .buffer = rcas_buf,
            .offset = rcas_off,
            .range = rcas_range,
        },
    };
    const std::array writes = {
        vk::WriteDescriptorSet{
            .dstBinding = 0,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eSampledImage,
            .pImageInfo = &img_infos[0],
        },
        vk::WriteDescriptorSet{
            .dstBinding = 1,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eSampledImage,
            .pImageInfo = &img_infos[1],
        },
        vk::WriteDescriptorSet{
            .dstBinding = 2,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eStorageImage,
            .pImageInfo = &img_infos[2],
        },
        vk::WriteDescriptorSet{
            .dstBinding = 3,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eUniformBuffer,
            .pBufferInfo = &buf_infos[0],
        },
        vk::WriteDescriptorSet{
            .dstBinding = 4,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eUniformBuffer,
            .pBufferInfo = &buf_infos[1],
        },
    };

    impl_->BindAndPushCompute(pipe->pipeline, pipe->layout, pipe->set_layout,
                              SamplerLayout::PointAndLinear, writes);
    impl_->scheduler.Dispatch((width + 15u) / 16u, (height + 15u) / 16u, 1u);
    return true;
}

void Backend::Shutdown() {
    if (impl_) {
        impl_->DestroyAll();
    }
}

bool Backend::EnsureManagedImage(ManagedImage& tex, const FfxCreateResourceDescription& desc) {
    const u32 width = std::max(desc.resourceDescription.width, 1u);
    const u32 height = std::max(desc.resourceDescription.height, 1u);
    const FfxSurfaceFormat fmt = desc.resourceDescription.format;
    const vk::Format vk_fmt = ToVkFormat(fmt);
    if (!impl_ || vk_fmt == vk::Format::eUndefined) {
        return false;
    }
    if (tex.res.image && tex.width == width && tex.height == height && tex.format == fmt) {
        return true;
    }
    DestroyManagedImage(tex);

    FfxCreateResourceDescription local_desc = desc;
    local_desc.resourceDescription.width = width;
    local_desc.resourceDescription.height = height;
    local_desc.resourceDescription.mipCount = 1u;

    vk::ImageUsageFlags usage = vk::ImageUsageFlagBits::eSampled |
                                vk::ImageUsageFlagBits::eTransferSrc |
                                vk::ImageUsageFlagBits::eTransferDst |
                                vk::ImageUsageFlagBits::eStorage;
    if (local_desc.resourceDescription.usage & FFX_RESOURCE_USAGE_RENDERTARGET) {
        usage |= vk::ImageUsageFlagBits::eColorAttachment;
    }

    const VkImageCreateInfo image_ci{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = static_cast<VkFormat>(vk_fmt),
        .extent = {width, height, 1u},
        .mipLevels = 1u,
        .arrayLayers = 1u,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = static_cast<VkImageUsageFlags>(usage),
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    const VmaAllocationCreateInfo alloc_ci{
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
    };
    VkImage raw_image = VK_NULL_HANDLE;
    VmaAllocation alloc = VK_NULL_HANDLE;
    if (vmaCreateImage(impl_->instance.GetAllocator(), &image_ci, &alloc_ci, &raw_image, &alloc,
                       nullptr) != VK_SUCCESS ||
        !raw_image) {
        return false;
    }

    const auto device = impl_->instance.GetDevice();
    const vk::ImageViewCreateInfo view_ci{
        .image = vk::Image{raw_image},
        .viewType = vk::ImageViewType::e2D,
        .format = vk_fmt,
        .subresourceRange =
            {
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
    };
    const vk::ImageView view = device.createImageView(view_ci).value;

    tex.res.image = vk::Image{raw_image};
    tex.res.srv_view = view;
    tex.res.uav_view = view;
    tex.res.vk_format = vk_fmt;
    tex.res.aspect = vk::ImageAspectFlagBits::eColor;
    tex.res.layout = vk::ImageLayout::eUndefined;
    tex.res.stage = vk::PipelineStageFlagBits2::eNone;
    tex.res.access = vk::AccessFlagBits2::eNone;
    tex.allocation = alloc;
    tex.width = width;
    tex.height = height;
    tex.format = fmt;

    Impl::TransitionExternal(impl_->scheduler, tex.res, vk::ImageLayout::eTransferDstOptimal,
                               vk::PipelineStageFlagBits2::eTransfer,
                               vk::AccessFlagBits2::eTransferWrite);
    vk::ClearColorValue zero{};
    if (IsUintFormat(vk_fmt)) {
        zero.uint32 = std::array<u32, 4>{0u, 0u, 0u, 0u};
    } else if (IsSintFormat(vk_fmt)) {
        zero.int32 = std::array<s32, 4>{0, 0, 0, 0};
    } else {
        zero.float32 = std::array<float, 4>{0.f, 0.f, 0.f, 0.f};
    }
    const vk::ImageSubresourceRange range{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
    impl_->scheduler.ClearColorImage(tex.res.image, vk::ImageLayout::eTransferDstOptimal, zero,
                                     std::span{&range, 1});
    Impl::TransitionExternal(impl_->scheduler, tex.res, vk::ImageLayout::eGeneral,
                               vk::PipelineStageFlagBits2::eComputeShader,
                               vk::AccessFlagBits2::eShaderRead |
                                   vk::AccessFlagBits2::eShaderWrite);
    return true;
}

void Backend::DestroyManagedImage(ManagedImage& tex) {
    if (!tex.res.image && !tex.res.srv_view) {
        return;
    }
    if (!impl_) {
        tex = {};
        return;
    }
    const auto device = impl_->instance.GetDevice();
    const auto allocator = impl_->instance.GetAllocator();
    const auto view = tex.res.srv_view;
    const auto image = tex.res.image;
    const auto alloc = tex.allocation;
    tex = {};

    impl_->scheduler.DeferOperation([device, allocator, view, image, alloc]() {
        if (view) {
            device.destroyImageView(view);
        }
        if (image && alloc) {
            vmaDestroyImage(allocator, static_cast<VkImage>(image), alloc);
        }
    });
}

bool CheckDeviceSupport(const Instance& instance, std::string* out_reason) {
    const auto fail = [&](std::string reason) {
        if (out_reason) {
            *out_reason = std::move(reason);
        }
        return false;
    };

    if (!instance.IsStorageImageWriteWithoutFormatSupported()) {
        return fail("GPU lacks shaderStorageImageWriteWithoutFormat");
    }
    if (!instance.IsStorageImageExtendedFormatsSupported()) {
        return fail("GPU lacks shaderStorageImageExtendedFormats");
    }

    using FF2 = vk::FormatFeatureFlagBits2;
    static constexpr vk::FormatFeatureFlags2 kStorageSampled =
        FF2::eSampledImage | FF2::eTransferSrc | FF2::eTransferDst | FF2::eStorageImage;
    static constexpr vk::FormatFeatureFlags2 kRenderStorage = kStorageSampled | FF2::eColorAttachment;
    static constexpr vk::FormatFeatureFlags2 kReadOnlyLut = FF2::eSampledImage | FF2::eTransferDst;

    struct FormatReq {
        vk::Format format;
        vk::FormatFeatureFlags2 flags;
    };
    static constexpr std::array<FormatReq, 11> kRequiredFormats{{
        {vk::Format::eR8Unorm, kRenderStorage},
        {vk::Format::eR16Sfloat, kRenderStorage},
        {vk::Format::eR16G16B16A16Sfloat, kRenderStorage},
        {vk::Format::eR16G16Sfloat, kStorageSampled},
        {vk::Format::eR32Sfloat, kStorageSampled},
        {vk::Format::eR8G8B8A8Unorm, kStorageSampled},
        {vk::Format::eR32G32B32A32Sfloat, kStorageSampled},
        {vk::Format::eB10G11R11UfloatPack32, kStorageSampled},
        {vk::Format::eR32Uint, kStorageSampled | FF2::eStorageImageAtomic},
        {vk::Format::eR16Snorm, kReadOnlyLut},
        {vk::Format::eR32G32Sfloat, kReadOnlyLut},
    }};
    for (const auto& req : kRequiredFormats) {
        if (!instance.IsOptimalFormatSupported(req.format, req.flags)) {
            return fail(
                "unsupported optimal image format features for " + vk::to_string(req.format));
        }
    }
    return true;
}

bool CheckFrameGenSupport(const Instance& instance, std::string* out_reason) {
    if (!CheckDeviceSupport(instance, out_reason)) {
        return false;
    }
    const auto fail = [&](std::string reason) {
        if (out_reason) {
            *out_reason = std::move(reason);
        }
        return false;
    };
    using FF2 = vk::FormatFeatureFlagBits2;
    static constexpr vk::FormatFeatureFlags2 kStorageSampled =
        FF2::eSampledImage | FF2::eTransferSrc | FF2::eTransferDst | FF2::eStorageImage;
    struct FormatReq {
        vk::Format format;
        vk::FormatFeatureFlags2 flags;
    };
    static constexpr std::array<FormatReq, 4> kFgFormats{{
        {vk::Format::eR8Uint, kStorageSampled},
        {vk::Format::eR8G8Unorm, kStorageSampled},
        {vk::Format::eR16G16Sint, kStorageSampled},
        {vk::Format::eR32Uint, kStorageSampled | FF2::eStorageImageAtomic},
    }};
    for (const auto& req : kFgFormats) {
        if (!instance.IsOptimalFormatSupported(req.format, req.flags)) {
            return fail("unsupported FG optimal image format features for " +
                        vk::to_string(req.format));
        }
    }
    return true;
}

bool IsFrameGenStorageFormatSupported(const Instance& instance, vk::Format fmt) {
    using FF2 = vk::FormatFeatureFlagBits2;
    return instance.IsOptimalFormatSupported(fmt, FF2::eSampledImage | FF2::eTransferSrc |
                                                      FF2::eTransferDst | FF2::eStorageImage);
}

FfxResource MakeExternalFfxResource(ExternalImageResource* ext, FfxSurfaceFormat format, u32 width,
                                    u32 height, FfxResourceUsage usage, const wchar_t* name) {
    FfxResource res{};
    if (!ext || !ext->image) {
        return res;
    }
    res.resource = ext;
    res.description.type = FFX_RESOURCE_TYPE_TEXTURE2D;
    res.description.format = format;
    res.description.width = width;
    res.description.height = height;
    res.description.depth = 1;
    res.description.mipCount = 1;
    res.description.flags = FFX_RESOURCE_FLAGS_NONE;
    res.description.usage = usage;
    res.state = (usage & FFX_RESOURCE_USAGE_UAV) ? FFX_RESOURCE_STATE_UNORDERED_ACCESS
                                                 : FFX_RESOURCE_STATE_COMPUTE_READ;
    if (name) {
        std::wcsncpy(res.name, name, FFX_RESOURCE_NAME_SIZE - 1);
        res.name[FFX_RESOURCE_NAME_SIZE - 1] = L'\0';
    }
    return res;
}

} // namespace Vulkan::Fsr3
