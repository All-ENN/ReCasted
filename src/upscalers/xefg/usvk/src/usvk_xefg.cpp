/*
 * Copyright (C) 2026 Q2RTX contributors
 * SPDX-License-Identifier: MIT
 *
 * XeSS Frame Generation: one network estimates motion between the two real
 * frames, coarse to fine; the game's own motion is scattered to the wanted
 * moment; and a second network blends the frames moved by both.
 */

#include "internal/usvk_xefg.h"
#include "internal/usvk_native.h"
#include "shaders/dlssg_transfer_spv.h"
#include "shaders/xefg_retime_spv.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <future>
#include <map>
#include <new>
#include <string>

using namespace usvk;

namespace {

constexpr uint32_t kSlots = 6;
constexpr uint32_t kMaxGenerated = USVK_FRAMEGEN_MAX_SLOTS - 1;
constexpr uint32_t kConstantStride = 256;

/* Where converted shaders expect outputs, and constant buffers; everything read comes before. */
constexpr uint32_t kOutput = 16, kConstants = 32;

struct Pass {
    const char *file;
    uint32_t firstTable; /* binding of the first of its fixed tables */
    uint32_t tables[3];  /* their sizes in bytes */
};

enum PassId : uint32_t {
    kLuminance, kCoarseDown1, kCoarseDown2, kCoarse0, kCoarseUp = kCoarse0 + 6, kCoarseResize, kCoarseExpand,
    kFeatures, kFineDown1, kFineDown2, kFine0, kFineUp = kFine0 + 6, kFlow,
    kSplat, kWarp, kBlend0, kOutputPass = kBlend0 + 12, kPassCount
};

constexpr Pass kPasses[kPassCount] = {
    {"luminance", 0, {}},
    {"coarse_down1", 1, {4608, 512, 512}},
    {"coarse_down2", 1, {225792, 896, 896}},
    {"coarse_a", 1, {451584, 896, 896}},
    {"coarse_b", 1, {451584, 896, 896}},
    {"coarse_a", 1, {451584, 896, 896}},
    {"coarse_a", 1, {451584, 896, 896}},
    {"coarse_a", 1, {451584, 896, 896}},
    {"coarse_a", 1, {451584, 896, 896}},
    {"coarse_up", 2, {4480, 80}},
    {"coarse_resize", 0, {}},
    {"coarse_expand", 0, {}},
    {"features", 0, {}},
    {"fine_down1", 1, {2304, 128, 128}},
    {"fine_down2", 1, {18432, 256, 256}},
    {"fine_a", 1, {36864, 256, 256}},
    {"fine_b", 1, {36864, 256, 256}},
    {"fine_b", 1, {36864, 256, 256}},
    {"fine_b", 1, {36864, 256, 256}},
    {"fine_b", 1, {36864, 256, 256}},
    {"fine_a", 1, {36864, 256, 256}},
    {"fine_up", 2, {1280, 80}},
    {"flow", 0, {}},
    {"splat", 0, {}},
    {"warp", kConstants + 2, {1280, 256, 256}}, /* and a 1024-byte dither texture */
    {"blend_down1", 1, {2304, 64, 64}},
    {"blend_down2", 1, {4608, 128, 128}},
    {"blend_down3", 1, {18432, 256, 256}},
    {"blend_down4", 1, {73728, 512, 512}},
    {"blend_middle", 1, {73728, 256, 256}},
    {"blend_up4", 1, {36864, 256, 256}},
    {"blend_mix4", 1, {18432, 128, 128}},
    {"blend_up3", 1, {9216, 128, 128}},
    {"blend_mix3", 1, {4608, 64, 64}},
    {"blend_up", 1, {2304, 64, 64}},
    {"blend_mix2", 1, {2304, 64, 64}},
    {"blend_up", 1, {2304, 64, 64}},
    {"output", 5, {320, 80, 80}},
};
constexpr uint32_t kDitherSize = 32;

/* Quantisation constants of the motion network's repeated layers. */
constexpr uint32_t kCoarseTail[6][2] = {{1987, 3855}, {68, 3598}, {262, 3855}, {323, 3855}, {328, 3855}, {378, 3855}};
constexpr uint32_t kFineTail[6][2] = {{252, 3855}, {115, 3598}, {38, 3598}, {68, 3598}, {69, 3598}, {330, 3855}};

/* The blending network: grid read and written, thread group size, output slices and a second input. */
struct BlendPass {
    uint32_t grid, groupX, groupY, slices;
    int skip; /* index of the pass whose output is added, -1 the warp's, -2 none */
};
constexpr uint32_t kBlendPasses = 12;
constexpr BlendPass kBlend[kBlendPasses] = {
    {1, 16, 16, 1, -2}, {2, 4, 16, 2, -2}, {3, 4, 8, 4, -2}, {4, 8, 4, 8, -2}, {4, 16, 16, 4, -2},
    {3, 8, 16, 4, 2}, {3, 16, 8, 2, -2}, {2, 32, 8, 2, 1}, {2, 8, 8, 1, -2}, {1, 16, 32, 1, 0},
    {1, 8, 8, 1, -2}, {0, 16, 32, 1, -1},
};

struct Variant {
    const char *suffix;
    PassId pass;
};
constexpr Variant kVariants[] = {
    {"_inverted", kSplat}, {"_inverted", kWarp}, {"_full", kWarp}, {"_full_inverted", kWarp}};
constexpr uint32_t kProgramCount = kPassCount + sizeof(kVariants) / sizeof(kVariants[0]);

struct Tensor {
    Image image;
    VkImageView flat = VK_NULL_HANDLE; /* the first slice seen as a plain 2D image */
};

struct DescriptorSlot {
    uint32_t binding;
    VkDescriptorType type;
};

struct Program {
    VkDescriptorSetLayout set = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    std::vector<DescriptorSlot> slots;
};

struct Binding {
    uint32_t binding;
    VkDescriptorImageInfo image;
    VkDescriptorBufferInfo buffer;
};

Binding bind(uint32_t at, VkImageView view, VkImageLayout layout = VK_IMAGE_LAYOUT_GENERAL)
{
    return {at, {VK_NULL_HANDLE, view, layout}, {}};
}

Binding bind(uint32_t at, const Buffer &buffer, VkDeviceSize offset = 0, VkDeviceSize size = VK_WHOLE_SIZE)
{
    return {at, {}, {buffer.buffer, offset, size}};
}

uint32_t groups(uint32_t size, uint32_t group) { return (size + group - 1u) / group; }
uint32_t up(uint32_t size, uint32_t multiple) { return groups(size, multiple) * multiple; }
UsVkExtent2D half(UsVkExtent2D size) { return {groups(size.width, 2), groups(size.height, 2)}; }

struct Constants {
    uint8_t bytes[kConstantStride] = {};
    uint32_t at = 0;
    Constants &u(std::initializer_list<uint32_t> values)
    {
        for (uint32_t v : values)
            put(bytes, 4u * at++, v);
        return *this;
    }
    Constants &f(std::initializer_list<float> values)
    {
        for (float v : values)
            put(bytes, 4u * at++, v);
        return *this;
    }
    Constants &inverse(UsVkExtent2D s) { return f({1.0f / float(s.width), 1.0f / float(s.height)}); }
};

/* Lists what a shader binds, so that its layout follows the converted file. */
bool reflect(const std::vector<uint8_t> &code, std::vector<DescriptorSlot> *out)
{
    std::vector<uint32_t> words(code.size() / 4u);
    std::memcpy(words.data(), code.data(), words.size() * 4u);
    if (words.size() < 5u || words[0] != 0x07230203u)
        return false;
    std::map<uint32_t, uint32_t> bindings, pointees;
    std::map<uint32_t, VkDescriptorType> opaque;
    for (size_t i = 5; i < words.size();) {
        const uint32_t count = words[i] >> 16, op = words[i] & 0xFFFFu;
        if (!count || i + count > words.size())
            return false;
        const uint32_t *w = &words[i];
        if (op == 71 && count > 3 && w[2] == 33)
            bindings[w[1]] = w[3];
        else if (op == 25 && count > 7)
            opaque[w[1]] = w[7] == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        else if (op == 26)
            opaque[w[1]] = VK_DESCRIPTOR_TYPE_SAMPLER;
        else if (op == 32 && count > 3)
            pointees[w[1]] = w[3];
        else if (op == 59 && count > 3 && bindings.count(w[2])) {
            const auto type = opaque.find(pointees[w[1]]);
            if (w[3] == 0 && type == opaque.end())
                return false;
            /* A buffer read at several widths appears once for each. */
            const uint32_t binding = bindings[w[2]];
            if (std::any_of(out->begin(), out->end(), [&](const DescriptorSlot &s) { return s.binding == binding; })) {
                i += count;
                continue;
            }
            out->push_back({binding, w[3] == 2 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                : w[3] == 12 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : type->second});
        }
        i += count;
    }
    return !out->empty();
}

} // namespace

struct UsVkXefgContext : usvk::Device {
    UsVkExtent2D display{};
    UsVkXefgLayout layout{};
    bool invertedDepth = false;
    bool linearColour = false;
    bool initialised = false;
    bool ready = false; /* both real frames are present, so frames can be generated */
    uint32_t frame = 0;
    uint32_t generated = 0;
    float peak = 1.0f;

    Image scene[2]; /* swap between the current and the previous frame */
    Image luminance, warped[3], dither, result;
    Tensor coarseLuminance, coarse[8], fine[8], warpedTensor, blended[kBlendPasses];
    Buffer coarseFlow, coarseFlowResized, coarseFlowExpanded, features, fineFlow, flow, flowRetimed, splat;
    Buffer model, staging, constants;
    VkDeviceSize tables[kPassCount][3] = {};
    VkDeviceSize ditherOffset = 0;

    VkSampler linear = VK_NULL_HANDLE, nearest = VK_NULL_HANDLE;
    VkDescriptorSetLayout transferSetLayout = VK_NULL_HANDLE;
    VkPipelineLayout transferLayout = VK_NULL_HANDLE;
    VkPipeline transfer = VK_NULL_HANDLE;
    std::map<std::string, Program> programs;
    Program *program[kProgramCount] = {};
    Program *retime = nullptr;

    struct Slot {
        VkDescriptorPool pool = VK_NULL_HANDLE;
        std::vector<VkImageView> views;
        uint32_t constants = 0;
    } slots[kSlots];

    /* The game's images, valid until the frame's last dispatch. */
    struct {
        VkImageView depth = VK_NULL_HANDLE, motion = VK_NULL_HANDLE;
        VkImageLayout depthLayout = VK_IMAGE_LAYOUT_GENERAL, motionLayout = VK_IMAGE_LAYOUT_GENERAL;
        UsVkExtent2D size{};
        float scale[2] = {};
    } inputs;

    template <typename F>
    void eachImage(F f)
    {
        for (Image *image : {&scene[0], &scene[1], &coarseLuminance.image, &luminance, &warped[0], &warped[1], &warped[2],
                 &dither, &result, &warpedTensor.image})
            f(image);
        for (Tensor &t : coarse)
            f(&t.image);
        for (Tensor &t : fine)
            f(&t.image);
        for (Tensor &t : blended)
            f(&t.image);
    }
    template <typename F>
    void eachBuffer(F f)
    {
        for (Buffer *buffer : {&coarseFlow, &coarseFlowResized, &coarseFlowExpanded, &features, &fineFlow, &flow,
                 &flowRetimed, &splat, &model, &staging, &constants})
            f(buffer);
    }
};

namespace {

constexpr uint32_t kConstantsPerSlot = kSplat + (kPassCount - kSplat) * kMaxGenerated;

bool readAsset(const UsVkAssetLoader *loader, const std::string &name, std::vector<uint8_t> *out)
{
    uint8_t *bytes = nullptr;
    size_t size = 0;
    if (!usvkAssetLoaderReadBinary(loader, (USVK_XEFG_ASSET_DIR + name).c_str(), &bytes, &size))
        return false;
    out->assign(bytes, bytes + size);
    usvkAssetLoaderFreeBinary(loader, bytes);
    return true;
}

bool createImages(UsVkXefgContext *c, VkFormat colourFormat)
{
    const UsVkXefgLayout &l = c->layout;
    const UsVkExtent2D full = c->display;
    const VkFormat narrow = VK_FORMAT_R32G32_UINT, wide = VK_FORMAT_R32G32B32A32_UINT;
    const bool bytes = !c->linearColour && colourFormat == VK_FORMAT_R8G8B8A8_UNORM;
    const VkFormat colour = bytes ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_R16G16B16A16_SFLOAT;
    for (Image *image : {&c->scene[0], &c->scene[1], &c->warped[0], &c->warped[1], &c->warped[2]})
        if (!createImage(c, full.width, full.height, colour, image))
            return false;
    if ((c->linearColour && !createImage(c, full.width, full.height, colour, &c->result)) ||
        !createImage(c, l.flow.width, l.flow.height, VK_FORMAT_R8G8_SINT, &c->luminance) ||
        !createImage(c, kDitherSize, kDitherSize, VK_FORMAT_R8_UNORM, &c->dither, 1, false))
        return false;
    const auto tensor = [c](Tensor *t, uint32_t width, uint32_t height, uint32_t slices, VkFormat format) {
        return createImage(c, width, height, format, &t->image, 1, true, slices);
    };
    for (uint32_t i = 0; i < 8; ++i) {
        const uint32_t height = 2u * l.coarse[i ? 1 : 0].height + 1u;
        if (!tensor(&c->coarse[i], i ? up(2u * l.coarse[1].width, i > 1 ? 16u : 8u) : 2u * l.coarse[0].width, height,
                i ? 28u : 16u, narrow) ||
            !tensor(&c->fine[i], i ? up(2u * l.fine[2].width, 16) : 2u * l.fine[1].width, l.fine[i ? 1 : 0].height + 1u,
                i ? 4u : 2u, wide))
            return false;
    }
    if (!tensor(&c->coarseLuminance, groups(full.width, 8), groups(full.height, 8), 1, VK_FORMAT_R8G8_UINT) ||
        !tensor(&c->warpedTensor, l.blend[0].width, l.blend[0].height, 1, wide))
        return false;
    for (uint32_t i = 0; i < kBlendPasses; ++i) {
        const UsVkExtent2D grid = l.blend[kBlend[i].grid];
        if (!tensor(&c->blended[i], grid.width, grid.height, kBlend[i].slices, wide))
            return false;
    }
    const auto flatten = [c](Tensor *t, VkFormat format) {
        VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view.image = t->image.image;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = format;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        return vkCreateImageView(c->device, &view, nullptr, &t->flat) == VK_SUCCESS;
    };
    /* Written as signed values and read back as bytes. */
    return flatten(&c->coarseLuminance, VK_FORMAT_R8G8_SINT) && flatten(&c->blended[kBlendPasses - 1], wide);
}

bool createBuffers(UsVkXefgContext *c, uint32_t renderWidth, uint32_t renderHeight)
{
    const UsVkXefgLayout &l = c->layout;
    const auto make = [c](Buffer *buffer, VkDeviceSize size, bool host = false) {
        return createBuffer(c, (size + 255u) & ~VkDeviceSize(255u), host, buffer);
    };
    const VkDeviceSize coarse = VkDeviceSize(up(l.coarse[0].width, 16)) * l.coarse[0].height;
    const VkDeviceSize eighth = VkDeviceSize(up(l.fine[2].width, 8)) * l.fine[2].height;
    const VkDeviceSize quarter = VkDeviceSize(up(l.fine[1].width, 16)) * l.fine[1].height;
    const VkDeviceSize most = VkDeviceSize(up(l.fine[0].width, 8)) * (l.fine[0].height + 1u);
    return make(&c->coarseFlow, coarse * 32u) && make(&c->coarseFlowResized, eighth * 64u) &&
        make(&c->coarseFlowExpanded, most * 64u) && make(&c->features, most * 16u) && make(&c->fineFlow, quarter * 16u) &&
        make(&c->flow, most * 32u) && make(&c->flowRetimed, most * 32u) &&
        make(&c->splat, VkDeviceSize(renderWidth) * renderHeight * 8u) &&
        make(&c->model, USVK_XEFG_WEIGHT_BYTES) && make(&c->staging, USVK_XEFG_WEIGHT_BYTES, true) &&
        make(&c->constants, VkDeviceSize(kConstantStride) * kConstantsPerSlot * kSlots, true);
}

bool createProgram(VkDevice device, const std::vector<uint8_t> &code, uint32_t pushBytes, bool wave32, Program *out)
{
    if (!reflect(code, &out->slots))
        return false;
    std::vector<VkDescriptorSetLayoutBinding> bindings;
    for (const DescriptorSlot &slot : out->slots)
        bindings.push_back({slot.binding, slot.type, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
    VkDescriptorSetLayoutCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    info.bindingCount = uint32_t(bindings.size());
    info.pBindings = bindings.data();
    return vkCreateDescriptorSetLayout(device, &info, nullptr, &out->set) == VK_SUCCESS &&
        createPipelineLayout(device, out->set, pushBytes, &out->layout) &&
        (out->pipeline = createPipeline(device, code.data(), code.size(), out->layout, wave32)) != VK_NULL_HANDLE;
}

UsVkResult createContext(UsVkXefgContext *c, const UsVkFrameGenCreateInfo *info, std::string *reason)
{
    c->physicalDevice = info->physicalDevice;
    c->device = info->device;
    c->display = {info->displayWidth, info->displayHeight};
    c->invertedDepth = (info->flags & USVK_FRAMEGEN_FLAG_DEPTH_INVERTED) != 0u;
    c->linearColour = (info->flags & USVK_FRAMEGEN_FLAG_LINEAR_COLOR) != 0u;
    if (!usvkXefgGetLayout(c->display.width, c->display.height, &c->layout)) {
        *reason = "unsupported output size";
        return USVK_ERROR_UNSUPPORTED;
    }

    std::vector<uint8_t> weights;
    if (!readAsset(info->assetLoader, "weights.bin", &weights) || weights.size() != USVK_XEFG_WEIGHT_BYTES) {
        *reason = "missing " USVK_XEFG_ASSET_DIR "weights.bin, or it has the wrong size";
        return USVK_ERROR_MISSING_ASSETS;
    }
    std::map<std::string, std::vector<uint8_t>> code;
    for (uint32_t i = 0; i < kProgramCount; ++i) {
        const std::string name = i < kPassCount ? kPasses[i].file
            : std::string(kPasses[kVariants[i - kPassCount].pass].file) + kVariants[i - kPassCount].suffix;
        if (!code.count(name) && !readAsset(info->assetLoader, name + ".spv", &code[name])) {
            *reason = "missing " USVK_XEFG_ASSET_DIR + name + ".spv";
            return USVK_ERROR_MISSING_ASSETS;
        }
        c->program[i] = &c->programs[name];
    }
    const auto *retime = reinterpret_cast<const uint8_t *>(kXefgRetimeSpirv);
    code["retime"].assign(retime, retime + sizeof(kXefgRetimeSpirv));
    c->retime = &c->programs["retime"];

    VkDeviceSize offset = 0;
    for (uint32_t i = 0; i < kPassCount; ++i) {
        for (uint32_t t = 0; t < 3; ++t) {
            c->tables[i][t] = offset;
            offset += up(kPasses[i].tables[t], 256);
        }
        if (i == kWarp) {
            c->ditherOffset = offset;
            offset += kDitherSize * kDitherSize;
        }
    }
    if (offset != USVK_XEFG_WEIGHT_BYTES)
        return USVK_ERROR_INTERNAL;

    *reason = "could not allocate its images and buffers";
    if (!createImages(c, info->colorFormat) || !createBuffers(c, info->maxRenderWidth, info->maxRenderHeight))
        return USVK_ERROR_OUT_OF_MEMORY;
    std::memcpy(c->staging.mapped, weights.data(), weights.size());

    *reason = "could not create its Vulkan objects";
    VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(c->device, &sampler, nullptr, &c->nearest) != VK_SUCCESS)
        return USVK_ERROR_VULKAN;
    sampler.magFilter = sampler.minFilter = VK_FILTER_LINEAR;
    if (vkCreateSampler(c->device, &sampler, nullptr, &c->linear) != VK_SUCCESS ||
        !createSetLayout(c->device, 1, 1, &c->transferSetLayout) ||
        !createPipelineLayout(c->device, c->transferSetLayout, 8, &c->transferLayout))
        return USVK_ERROR_VULKAN;

    const uint32_t passes = kConstantsPerSlot + kMaxGenerated;
    const VkDescriptorPoolSize sizes[] = {
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u + kMaxGenerated}, {VK_DESCRIPTOR_TYPE_SAMPLER, kMaxGenerated},
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, passes * 3u}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, passes * 2u},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, passes * 4u}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, passes * 2u}};
    VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool.maxSets = passes + 1u + kMaxGenerated;
    pool.poolSizeCount = sizeof(sizes) / sizeof(sizes[0]);
    pool.pPoolSizes = sizes;
    for (auto &slot : c->slots)
        if (vkCreateDescriptorPool(c->device, &pool, nullptr, &slot.pool) != VK_SUCCESS)
            return USVK_ERROR_VULKAN;

    *reason = "shaders failed to compile on this driver";
    UsVkGpuCapabilities caps;
    const bool wide = usvkQueryDeviceCapabilities(c->physicalDevice, &caps) && caps.needsWideDotProducts;
    std::vector<std::future<bool>> pending;
    for (auto &entry : code)
        pending.push_back(std::async(std::launch::async, createProgram, c->device, std::cref(entry.second), 8u,
            wide && entry.first == "fine_up", &c->programs[entry.first]));
    bool complete = true;
    for (auto &result : pending)
        complete = result.get() && complete;
    c->transfer = createPipeline(c->device, kDlssgTransferSpirv, sizeof(kDlssgTransferSpirv), c->transferLayout, false);
    return complete && c->transfer ? USVK_OK : USVK_ERROR_VULKAN;
}

/* Records one frame's compute work out of a slot's descriptor sets and constants. */
struct Recorder {
    UsVkXefgContext *c;
    VkCommandBuffer cmd;
    UsVkXefgContext::Slot *slot;
    bool failed = false;

    void barrier() const
    {
        memoryBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    }

    VkImageView view(const UsVkFrameGenImage &image)
    {
        if (image.existingView != VK_NULL_HANDLE)
            return image.existingView;
        VkImageViewCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        info.image = image.image;
        info.viewType = VK_IMAGE_VIEW_TYPE_2D;
        info.format = image.format;
        info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView out = VK_NULL_HANDLE;
        if (vkCreateImageView(c->device, &info, nullptr, &out) != VK_SUCCESS)
            failed = true;
        else
            slot->views.push_back(out);
        return out;
    }

    static VkImageLayout layout(const UsVkFrameGenImage &image)
    {
        return image.layout == VK_IMAGE_LAYOUT_UNDEFINED ? VK_IMAGE_LAYOUT_GENERAL : image.layout;
    }

    VkDescriptorSet allocate(VkDescriptorSetLayout setLayout)
    {
        VkDescriptorSetAllocateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        info.descriptorPool = slot->pool;
        info.descriptorSetCount = 1;
        info.pSetLayouts = &setLayout;
        VkDescriptorSet set = VK_NULL_HANDLE;
        if (vkAllocateDescriptorSets(c->device, &info, &set) != VK_SUCCESS)
            failed = true;
        return set;
    }

    /* Every binding the shader declares must be given; extra ones are ignored. */
    void dispatch(const Program &program, const std::vector<Binding> &bindings, uint32_t x, uint32_t y, uint32_t z)
    {
        const VkDescriptorSet set = failed ? VK_NULL_HANDLE : allocate(program.set);
        if (failed)
            return;
        std::vector<VkWriteDescriptorSet> writes;
        const VkDescriptorImageInfo sampler{c->linear, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
        for (const DescriptorSlot &want : program.slots) {
            VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            write.dstSet = set;
            write.dstBinding = want.binding;
            write.descriptorCount = 1;
            write.descriptorType = want.type;
            const auto given = std::find_if(bindings.begin(), bindings.end(),
                [&](const Binding &b) { return b.binding == want.binding; });
            if (want.type == VK_DESCRIPTOR_TYPE_SAMPLER) {
                write.pImageInfo = &sampler;
            } else if (given == bindings.end()) {
                failed = true;
                return;
            } else {
                write.pImageInfo = &given->image;
                write.pBufferInfo = &given->buffer;
            }
            writes.push_back(write);
        }
        vkUpdateDescriptorSets(c->device, uint32_t(writes.size()), writes.data(), 0, nullptr);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, program.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, program.layout, 0, 1, &set, 0, nullptr);
        vkCmdDispatch(cmd, x, y, z);
        barrier();
    }

    void run(uint32_t pass, const Constants &constants, std::vector<Binding> bindings, uint32_t x, uint32_t y,
        uint32_t z = 1, uint32_t constantBinding = kConstants, uint32_t program = UINT32_MAX)
    {
        if (failed || slot->constants >= kConstantsPerSlot) {
            failed = true;
            return;
        }
        const VkDeviceSize at = VkDeviceSize(uint32_t(slot - c->slots) * kConstantsPerSlot + slot->constants++) * kConstantStride;
        std::memcpy(static_cast<uint8_t *>(c->constants.mapped) + at, constants.bytes, kConstantStride);
        bindings.push_back(bind(constantBinding, c->constants, at, kConstantStride));
        for (uint32_t t = 0; t < 3 && kPasses[pass].tables[t]; ++t)
            bindings.push_back(bind(kPasses[pass].firstTable + t, c->model, c->tables[pass][t], kPasses[pass].tables[t]));
        dispatch(*c->program[program == UINT32_MAX ? pass : program], bindings, x, y, z);
    }

    void convert(const ImageBinding &from, VkImageView to, VkImageLayout toLayout, uint32_t mode)
    {
        const VkDescriptorSet set = failed ? VK_NULL_HANDLE : allocate(c->transferSetLayout);
        if (failed)
            return;
        const ImageBinding images[2] = {from, {VK_NULL_HANDLE, to, toLayout}};
        writeSet(c->device, set, images, 1, 1);
        const struct { uint32_t mode; float peak; } arguments{mode, c->peak};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c->transfer);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c->transferLayout, 0, 1, &set, 0, nullptr);
        vkCmdPushConstants(cmd, c->transferLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(arguments), &arguments);
        vkCmdDispatch(cmd, groups(c->display.width, 8), groups(c->display.height, 8), 1);
        barrier();
    }
};

/* A strided or plain layer of the motion network. */
void convolve(Recorder &r, uint32_t pass, const Tensor &source, const Tensor &target, uint32_t sourceStride,
    UsVkExtent2D from, UsVkExtent2D to, uint32_t slices, uint32_t zero, uint32_t scale)
{
    Constants k;
    k.u({sourceStride, from.height + 1u, from.width, from.height, to.width, to.height, 0, 0, 32, zero, scale, 63});
    r.run(pass, k, {bind(0, source.image.view), bind(kOutput, target.image.view)}, groups(to.width, 8),
        groups(to.height, 8), slices);
}

void estimateMotion(Recorder &r)
{
    UsVkXefgContext *c = r.c;
    const UsVkXefgLayout &l = c->layout;
    const UsVkExtent2D full = c->display, *fine = l.fine, *coarse = l.coarse;
    const uint32_t now = c->frame & 1u;

    Constants k;
    k.u({0, 0, full.width, full.height, 0, 0, full.width, full.height, l.padding[0], l.padding[1]});
    r.run(kLuminance, k, {bind(0, c->scene[now ^ 1u].view), bind(1, c->scene[now].view),
        bind(kOutput, c->coarseLuminance.flat), bind(kOutput + 1, c->luminance.view)},
        groups(l.flow.width, 16), groups(l.flow.height, 16));

    k = {};
    k.u({fine[2].width, fine[2].height, fine[2].width, fine[2].height, coarse[0].width, coarse[0].height,
        l.coarsePadding[0], l.coarsePadding[1], 4, 201, 3855, 63});
    r.run(kCoarseDown1, k, {bind(0, c->coarseLuminance.image.view), bind(kOutput, c->coarse[0].image.view)},
        groups(coarse[0].width, 8), groups(coarse[0].height, 8), 16);
    convolve(r, kCoarseDown2, c->coarse[0], c->coarse[1], up(coarse[0].width, 8), coarse[0], coarse[1], 28, 21, 3598);
    for (uint32_t i = 0; i < 6; ++i)
        convolve(r, kCoarse0 + i, c->coarse[1 + i], c->coarse[2 + i], up(coarse[1].width, i ? 16 : 8), coarse[1], coarse[1],
            28, kCoarseTail[i][0], kCoarseTail[i][1]);

    k = {};
    k.u({up(coarse[1].width, 16), coarse[1].height + 1u, up(coarse[0].width, 16), coarse[0].height,
        coarse[0].width, coarse[0].height, 32, 73, 14});
    r.run(kCoarseUp, k, {bind(0, c->coarse[7].image.view), bind(1, c->coarse[1].image.view), bind(kOutput, c->coarseFlow)},
        groups(coarse[1].width, 8), groups(coarse[1].height, 8));

    k = {};
    k.u({up(coarse[0].width, 16), coarse[0].height, coarse[0].width, coarse[0].height, up(fine[2].width, 8), fine[2].height,
        fine[2].width, fine[2].height});
    k.f({float(coarse[0].width) / float(fine[2].width), float(coarse[0].height) / float(fine[2].height),
        float(fine[2].width) / float(coarse[0].width), float(fine[2].height) / float(coarse[0].height)});
    k.u({up(coarse[0].width, 16)});
    r.run(kCoarseResize, k, {bind(0, c->coarseFlow), bind(kOutput, c->coarseFlowResized)},
        groups(fine[2].width, 8), groups(fine[2].height, 8));

    const uint32_t stride = up(fine[0].width, 8), gx = groups(fine[0].width, 8), gy = groups(fine[0].height, 8);
    k = {};
    k.u({up(fine[2].width, 8), fine[2].height, fine[2].width, fine[2].height, stride, fine[0].height + 1u,
        fine[0].width, fine[0].height, 0, 0}).f({0.25f, 0.25f, 4.0f, 4.0f});
    r.run(kCoarseExpand, k, {bind(0, c->coarseFlowResized), bind(kOutput, c->coarseFlowExpanded)}, gx, gy);

    k = {};
    k.u({fine[0].width, fine[0].height, stride, fine[0].height + 1u});
    r.run(kFeatures, k, {bind(0, c->luminance.view), bind(1, c->coarseFlowExpanded), bind(kOutput, c->features)}, gx, gy);

    k = {};
    k.u({stride, fine[0].height + 1u, fine[0].width, fine[0].height, fine[1].width, fine[1].height, 0, 0, 8, 69, 3598, 63});
    r.run(kFineDown1, k, {bind(0, c->coarseFlowExpanded), bind(4, c->features), bind(kOutput, c->fine[0].image.view)},
        groups(fine[1].width, 8), groups(fine[1].height, 8), 2);
    convolve(r, kFineDown2, c->fine[0], c->fine[1], up(fine[1].width, 16), fine[1], fine[2], 4, 36, 3598);
    for (uint32_t i = 0; i < 6; ++i)
        convolve(r, kFine0 + i, c->fine[1 + i], c->fine[2 + i], up(fine[2].width, i ? 16 : 8), fine[2], fine[2], 4,
            kFineTail[i][0], kFineTail[i][1]);

    k = {};
    k.u({up(fine[2].width, 16), fine[2].height + 1u, up(fine[1].width, 16), fine[1].height, fine[1].width, fine[1].height,
        32, 50, 14});
    r.run(kFineUp, k, {bind(0, c->fine[7].image.view), bind(1, c->fine[1].image.view), bind(kOutput, c->fineFlow)},
        groups(fine[2].width, 8), groups(fine[2].height, 8));

    k = {};
    k.u({up(fine[1].width, 16), fine[1].height, fine[1].width, fine[1].height, fine[0].width, fine[0].height,
        fine[0].width, fine[0].height}).f({0.5f, 0.5f, 2.0f, 2.0f}).u({fine[0].width});
    r.run(kFlow, k, {bind(0, c->fineFlow), bind(1, c->coarseFlowExpanded), bind(kOutput, c->flow)}, gx, gy);
}

void generate(Recorder &r, float phase, VkImageView output, VkImageLayout outputLayout)
{
    UsVkXefgContext *c = r.c;
    const UsVkXefgLayout &l = c->layout;
    const UsVkExtent2D full = c->display, half0 = l.blend[0], size = c->inputs.size;
    const VkImageView before = c->scene[(c->frame & 1u) ^ 1u].view, now = c->scene[c->frame & 1u].view;
    const Binding motion = bind(0, c->inputs.motion, c->inputs.motionLayout), depth = bind(1, c->inputs.depth, c->inputs.depthLayout);
    /* From the generated moment to the current frame. */
    const float scaleX = c->inputs.scale[0] * (1.0f - phase), scaleY = c->inputs.scale[1] * (1.0f - phase);

    VkMemoryBarrier clear{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
        VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT};
    vkCmdPipelineBarrier(r.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
        1, &clear, 0, nullptr, 0, nullptr);
    vkCmdFillBuffer(r.cmd, c->splat.buffer, 0, VkDeviceSize(size.width) * size.height * 8u, 0);
    memoryBarrier(r.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);

    Constants k;
    k.u({size.width, size.height, size.width, size.height}).f({scaleX, scaleY}).u({0, 0, 0, 0});
    r.run(kSplat, k, {motion, depth, bind(kOutput, c->splat)}, groups(size.width, 8), groups(size.height, 8), 1, kConstants,
        c->invertedDepth ? kPassCount : UINT32_MAX);

    const Buffer *flow = &c->flow;
    if (std::fabs(phase - 0.5f) > 1e-4f) {
        const struct { uint32_t count; float phase; } arguments{l.fine[0].width * l.fine[0].height, phase};
        vkCmdPushConstants(r.cmd, c->retime->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(arguments), &arguments);
        r.dispatch(*c->retime, {bind(0, c->flow), bind(kOutput, c->flowRetimed)}, groups(arguments.count, 64), 1, 1);
        flow = &c->flowRetimed;
    }

    const bool fullMotion = size.width == full.width && size.height == full.height;
    k = {};
    k.u({0, 0, full.width, full.height, 0, 0, full.width, full.height, full.width, full.height}).inverse(full)
        .u({size.width, size.height}).inverse(size).u({size.width, size.height}).inverse(size)
        .f({scaleX, scaleY, 0.0f, 0.0f, 0.0f, 0.0f, float(full.width) / float(size.width), float(full.height) / float(size.height)})
        .u({half0.width, half0.height, half0.width, half0.height, 0, 0, 0, 0, l.fine[0].width, l.fine[0].height,
            full.width, full.height}).inverse(full).inverse(full).inverse(full)
        .u({l.fine[0].width}).f({4.0f}).u({0, fullMotion}).f({phase});
    r.run(kWarp, k, {bind(0, *flow), bind(8, c->splat), bind(2, before), bind(3, now),
        bind(4, c->inputs.motion, c->inputs.motionLayout), bind(5, c->inputs.depth, c->inputs.depthLayout), bind(6, c->dither.view),
        bind(kOutput, c->warpedTensor.image.view), bind(kOutput + 1, c->warped[0].view), bind(kOutput + 2, c->warped[1].view),
        bind(kOutput + 3, c->warped[2].view)}, groups(half0.width, 8), groups(half0.height, 16), 1, kConstants + 6,
        fullMotion ? kPassCount + (c->invertedDepth ? 3u : 2u) : c->invertedDepth ? kPassCount + 1u : UINT32_MAX);

    for (uint32_t i = 0; i < kBlendPasses; ++i) {
        const BlendPass &pass = kBlend[i];
        const Tensor &source = i ? c->blended[i - 1] : c->warpedTensor;
        const Tensor &skip = pass.skip == -2 ? source : pass.skip == -1 ? c->warpedTensor : c->blended[pass.skip];
        const UsVkExtent2D to = l.blend[pass.grid];
        k = {};
        /* The layers that halve the grid are told the size they read. */
        const UsVkExtent2D told = i < 4 ? l.blend[pass.grid - 1u] : to;
        k.u({told.width, told.height});
        r.run(kBlend0 + i, k, {bind(0, source.image.view), bind(4, skip.image.view),
            bind(kOutput, c->blended[i].image.view)}, groups(to.width, pass.groupX), groups(to.height, pass.groupY));
    }

    k = {};
    k.u({0, 0, 0, 0, 0, 0, 0, 0, 0, 0, half0.width, half0.height, full.width, full.height, 1, 0, 0, half0.width});
    r.run(kOutputPass, k, {bind(0, c->blended[kBlendPasses - 1].flat), bind(1, c->warped[0].view), bind(2, c->warped[1].view),
        bind(3, c->warped[2].view), bind(8, now), bind(9, now), bind(10, now), bind(11, before), bind(12, now),
        bind(kOutput, output, outputLayout)}, groups(full.width, 8), groups(full.height, 8));
}

void upload(UsVkXefgContext *c, VkCommandBuffer cmd)
{
    std::vector<const Image *> images;
    c->eachImage([&](Image *image) {
        if (image->image)
            images.push_back(image);
    });
    clearImages(cmd, images);
    memoryBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    const VkBufferCopy copy{0, 0, USVK_XEFG_WEIGHT_BYTES};
    vkCmdCopyBuffer(cmd, c->staging.buffer, c->model.buffer, 1, &copy);
    VkMemoryBarrier again{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &again, 0, nullptr, 0, nullptr);
    VkBufferImageCopy dither{};
    dither.bufferOffset = c->ditherOffset;
    dither.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    dither.imageExtent = {kDitherSize, kDitherSize, 1};
    vkCmdCopyBufferToImage(cmd, c->staging.buffer, c->dither.image, VK_IMAGE_LAYOUT_GENERAL, 1, &dither);
    VkMemoryBarrier done{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &done, 0, nullptr, 0, nullptr);
    c->initialised = true;
}

} // namespace

bool usvkXefgGetLayout(uint32_t displayWidth, uint32_t displayHeight, UsVkXefgLayout *out)
{
    if (!out || displayWidth < 256u || displayHeight < 256u || displayWidth > 8192u || displayHeight > 8192u)
        return false;
    *out = {};
    out->blend[0] = half({displayWidth, displayHeight});
    for (uint32_t i = 1; i < 5; ++i)
        out->blend[i] = half(out->blend[i - 1]);
    out->flow = {up(out->blend[0].width, 8), up(out->blend[0].height, 8)};
    out->padding[0] = (out->flow.width * 2u - displayWidth) / 2u;
    out->padding[1] = (out->flow.height * 2u - displayHeight) / 2u;
    for (uint32_t i = 0; i < 3; ++i)
        out->fine[i] = {out->flow.width >> (i + 1u), out->flow.height >> (i + 1u)};
    out->coarse[0] = {up(groups(out->fine[2].width, 2), 2), up(groups(out->fine[2].height, 2), 2)};
    out->coarse[1] = {out->coarse[0].width / 2u, out->coarse[0].height / 2u};
    out->coarsePadding[0] = (out->coarse[0].width * 2u - out->fine[2].width) / 2u;
    out->coarsePadding[1] = (out->coarse[0].height * 2u - out->fine[2].height) / 2u;
    return true;
}

UsVkResult usvkXefgCreate(const UsVkFrameGenCreateInfo *info, UsVkXefgContext **outContext)
{
    if (!info || !outContext || !info->assetLoader)
        return USVK_ERROR_INVALID_ARGUMENT;
    *outContext = nullptr;
    auto *context = new (std::nothrow) UsVkXefgContext();
    if (!context)
        return USVK_ERROR_OUT_OF_MEMORY;
    std::string reason;
    UsVkResult result;
    try {
        result = createContext(context, info, &reason);
    } catch (const std::exception &error) {
        reason = error.what();
        result = USVK_ERROR_INTERNAL;
    }
    if (result != USVK_OK) {
        std::fprintf(stderr, "XeSS Frame Generation: %s\n", reason.c_str());
        usvkXefgDestroy(context);
        return result;
    }
    *outContext = context;
    return USVK_OK;
}

UsVkResult usvkXefgPrepare(UsVkXefgContext *c, const UsVkFrameGenPrepareDesc *d)
{
    if (!c || !d || !d->commandBuffer)
        return USVK_ERROR_INVALID_ARGUMENT;
    ++c->frame;
    c->generated = 0;
    c->peak = d->transferFunction == USVK_FRAMEGEN_TRANSFER_SCRGB ? std::max(d->maxLuminance, 80.0f) / 80.0f : 1.0f;
    auto &slot = c->slots[c->frame % kSlots];
    vkResetDescriptorPool(c->device, slot.pool, 0);
    for (VkImageView view : slot.views)
        vkDestroyImageView(c->device, view, nullptr);
    slot.views.clear();
    slot.constants = 0;

    if (!c->initialised)
        upload(c, d->commandBuffer);
    const bool reset = d->reset || !c->ready;

    Recorder r{c, d->commandBuffer, &slot};
    r.barrier();
    r.convert({c->nearest, r.view(d->color), r.layout(d->color)}, c->scene[c->frame & 1u].view, VK_IMAGE_LAYOUT_GENERAL,
        c->linearColour ? 0 : 2);
    c->inputs.motion = r.view(d->motionVectors);
    c->inputs.motionLayout = r.layout(d->motionVectors);
    c->inputs.depth = r.view(d->depth);
    c->inputs.depthLayout = r.layout(d->depth);
    c->inputs.size = {d->renderWidth, d->renderHeight};
    c->inputs.scale[0] = d->motionVectorScaleX;
    c->inputs.scale[1] = d->motionVectorScaleY;
    if (!reset)
        estimateMotion(r);
    c->ready = !r.failed;
    if (reset)
        c->generated = kMaxGenerated; /* nothing to interpolate from yet */
    return r.failed ? USVK_ERROR_VULKAN : USVK_OK;
}

UsVkResult usvkXefgDispatch(UsVkXefgContext *c, const UsVkFrameGenDispatchDesc *d)
{
    if (!c || !d || !d->commandBuffer)
        return USVK_ERROR_INVALID_ARGUMENT;
    Recorder r{c, d->commandBuffer, &c->slots[c->frame % kSlots]};
    const VkImageView output = r.view(d->output);
    if (d->reset || !c->ready || c->generated >= kMaxGenerated) {
        r.convert({c->nearest, r.view(d->color), r.layout(d->color)}, output, r.layout(d->output), 2);
        return r.failed ? USVK_ERROR_VULKAN : USVK_OK;
    }
    ++c->generated;
    const float phase = d->interpolationPhase > 0.0f && d->interpolationPhase < 1.0f ? d->interpolationPhase : 0.5f;
    if (c->linearColour) {
        generate(r, phase, c->result.view, VK_IMAGE_LAYOUT_GENERAL);
        r.convert({c->nearest, c->result.view}, output, r.layout(d->output), 1);
    } else {
        generate(r, phase, output, r.layout(d->output));
    }
    return r.failed ? USVK_ERROR_VULKAN : USVK_OK;
}

uint64_t usvkXefgGetDeviceBytes(const UsVkXefgContext *context)
{
    return context ? context->bytes : 0u;
}

void usvkXefgDestroy(UsVkXefgContext *c)
{
    if (!c)
        return;
    if (c->device) {
        for (auto &entry : c->programs) {
            vkDestroyPipeline(c->device, entry.second.pipeline, nullptr);
            vkDestroyPipelineLayout(c->device, entry.second.layout, nullptr);
            vkDestroyDescriptorSetLayout(c->device, entry.second.set, nullptr);
        }
        vkDestroyPipeline(c->device, c->transfer, nullptr);
        vkDestroyPipelineLayout(c->device, c->transferLayout, nullptr);
        vkDestroyDescriptorSetLayout(c->device, c->transferSetLayout, nullptr);
        for (auto &slot : c->slots) {
            vkDestroyDescriptorPool(c->device, slot.pool, nullptr);
            for (VkImageView view : slot.views)
                vkDestroyImageView(c->device, view, nullptr);
        }
        vkDestroySampler(c->device, c->linear, nullptr);
        vkDestroySampler(c->device, c->nearest, nullptr);
        vkDestroyImageView(c->device, c->coarseLuminance.flat, nullptr);
        vkDestroyImageView(c->device, c->blended[kBlendPasses - 1].flat, nullptr);
        c->eachImage([c](Image *image) { usvk::destroy(c->device, image); });
        c->eachBuffer([c](Buffer *buffer) { usvk::destroy(c->device, buffer); });
    }
    delete c;
}
