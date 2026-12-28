// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <span>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/image.h"

namespace Vulkan::HostPasses {

class SmaaPass {
public:
    enum class Preset : u32 {
        Low = 0,
        Medium = 1,
        High = 2,
        Ultra = 3,
    };

    struct Settings {
        bool enable{false};
        Preset preset{Preset::High};
        float threshold{-1.0f}; // < 0 uses preset default
    };

    SmaaPass() = default;
    ~SmaaPass();
    SmaaPass(const SmaaPass&) = delete;
    SmaaPass& operator=(const SmaaPass&) = delete;

    static const char* PresetName(Preset preset);
    static float DefaultThreshold(Preset preset);

    void Create(vk::Device device, VmaAllocator allocator, u32 num_images);

    /// Runs SMAA 1x on `input` (expected in eShaderReadOnlyOptimal) and returns the antialiased
    /// view in eShaderReadOnlyOptimal. Returns `input` unchanged if disabled, too small, or failed.
    vk::ImageView Render(vk::CommandBuffer cmdbuf, vk::ImageView input, vk::Extent2D size,
                         Settings settings, bool linear_input);

private:
    struct Constants {
        float metrics[4]; // 1 / width, 1 / height, width, height
        float edge_threshold;
        u32 linear_input;
        u32 pad0;
        u32 pad1;
    };
    static_assert(sizeof(Constants) == 32);

    struct Target {
        VideoCore::UniqueImage image;
        vk::UniqueImageView view;
    };

    bool EnsurePipelines(Preset preset);
    vk::UniquePipeline MakePipeline(std::span<const u32> code, const char* name);
    void RecreateTargets(vk::Extent2D size);
    void MakeTarget(Target& target, vk::Extent2D size, vk::Format format, vk::ImageUsageFlags usage,
                    const char* name);
    bool UploadTables(vk::CommandBuffer cmdbuf);
    void Dispatch(vk::CommandBuffer cmdbuf, vk::Pipeline pipeline, vk::Extent2D size,
                  const Constants& constants, std::span<const vk::DescriptorImageInfo> images,
                  std::span<const u32> bindings);

    vk::Device device{};
    VmaAllocator allocator{};

    vk::UniqueSampler linear_sampler;
    vk::UniqueSampler point_sampler;
    vk::UniqueDescriptorSetLayout set_layout;
    vk::UniquePipelineLayout pipeline_layout;
    vk::UniquePipeline edges_pipeline;
    std::array<vk::UniquePipeline, 4> weights_pipelines;
    vk::UniquePipeline blend_pipeline;
    std::array<bool, 4> preset_failed{};
    bool failed{false};

    std::vector<Target> outputs;
    u32 current_output{0};
    Target edges;
    Target weights;
    vk::Extent2D target_size{};

    Target area_texture;
    Target search_texture;
    VkBuffer staging_buffer{};
    VmaAllocation staging_allocation{};
    bool tables_uploaded{false};
};

} // namespace Vulkan::HostPasses
