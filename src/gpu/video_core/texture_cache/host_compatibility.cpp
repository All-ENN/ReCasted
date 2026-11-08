// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright © 2023 Skyline Team and Contributors (https://github.com/skyline-emu/)
// Copyright © 2015-2023 The Khronos Group Inc.
// Copyright © 2015-2023 Valve Corporation
// Copyright © 2015-2023 LunarG, Inc.

#include <array>
#include <unordered_map>
#include "common/enum.h"
#include "video_core/texture_cache/host_compatibility.h"

namespace VideoCore {

/**
 * @brief All classes of format compatibility according to the Vulkan specification
 * @url
 * https://github.com/KhronosGroup/Vulkan-ValidationLayers/blob/d37c676f/layers/generated/vk_format_utils.h#L47-L131
 */
enum class CompatibilityClass : u32 {
    NONE = 0,

    // 8-bit formats
    R8,
    R4G4,
    S8,

    // 16-bit formats
    R16,
    RG8,
    RGBA4,
    R5G6B5,
    R5G5B5A1,
    R10X6,
    R12X4,

    // 24-bit formats
    RGB8,
    BGR8,

    // 32-bit formats
    RGBA8,
    BGRA8,
    ABGR8,
    RG16,
    R32,
    A2B10G10R10,
    A2R10G10B10,
    B10G11R11,
    E5B9G9R9,
    R10X6G10X6,
    R12X4G12X4,

    // 48-bit formats
    RGB16,

    // 64-bit formats
    RGBA16,
    RG32,
    R64,

    // 96-bit formats
    RGB32,

    // 128-bit formats
    RGBA32,
    RG64,

    // 192-bit formats
    RGB64,

    // 256-bit formats
    RGBA64,

    // Block compressed formats
    BC1,
    BC2,
    BC3,
    BC4,
    BC5,
    BC6H,
    BC7,

    // Depth formats
    D16,
    D16S8,
    D24,
    D24S8,
    D32,
    D32S8,
};

/**
 * @brief The format compatibility class according to the Vulkan specification
 * @url
 * https://registry.khronos.org/vulkan/specs/1.3-extensions/html/vkspec.html#formats-compatibility-classes
 * @url
 * https://github.com/KhronosGroup/Vulkan-ValidationLayers/blob/d37c676f/layers/generated/vk_format_utils.cpp#L70-L812
 */
static const std::unordered_map<vk::Format, CompatibilityClass> FORMAT_TABLE = {
    {vk::Format::eA1R5G5B5UnormPack16, CompatibilityClass::R5G5B5A1},
    {vk::Format::eA2B10G10R10SintPack32, CompatibilityClass::A2B10G10R10},
    {vk::Format::eA2B10G10R10SnormPack32, CompatibilityClass::A2B10G10R10},
    {vk::Format::eA2B10G10R10SscaledPack32, CompatibilityClass::A2B10G10R10},
    {vk::Format::eA2B10G10R10UintPack32, CompatibilityClass::A2B10G10R10},
    {vk::Format::eA2B10G10R10UnormPack32, CompatibilityClass::A2B10G10R10},
    {vk::Format::eA2B10G10R10UscaledPack32, CompatibilityClass::A2B10G10R10},
    {vk::Format::eA2R10G10B10SintPack32, CompatibilityClass::A2R10G10B10},
    {vk::Format::eA2R10G10B10SnormPack32, CompatibilityClass::A2R10G10B10},
    {vk::Format::eA2R10G10B10SscaledPack32, CompatibilityClass::A2R10G10B10},
    {vk::Format::eA2R10G10B10UintPack32, CompatibilityClass::A2R10G10B10},
    {vk::Format::eA2R10G10B10UnormPack32, CompatibilityClass::A2R10G10B10},
    {vk::Format::eA2R10G10B10UscaledPack32, CompatibilityClass::A2R10G10B10},
    {vk::Format::eA4B4G4R4UnormPack16, CompatibilityClass::RGBA4},
    {vk::Format::eA4R4G4B4UnormPack16, CompatibilityClass::RGBA4},
    {vk::Format::eA8B8G8R8SintPack32, CompatibilityClass::ABGR8},
    {vk::Format::eA8B8G8R8SnormPack32, CompatibilityClass::ABGR8},
    {vk::Format::eA8B8G8R8SrgbPack32, CompatibilityClass::ABGR8},
    {vk::Format::eA8B8G8R8SscaledPack32, CompatibilityClass::ABGR8},
    {vk::Format::eA8B8G8R8UintPack32, CompatibilityClass::ABGR8},
    {vk::Format::eA8B8G8R8UnormPack32, CompatibilityClass::ABGR8},
    {vk::Format::eA8B8G8R8UscaledPack32, CompatibilityClass::ABGR8},
    {vk::Format::eB10G11R11UfloatPack32, CompatibilityClass::B10G11R11},
    {vk::Format::eB4G4R4A4UnormPack16, CompatibilityClass::RGBA4},
    {vk::Format::eB5G5R5A1UnormPack16, CompatibilityClass::R5G5B5A1},
    {vk::Format::eB5G6R5UnormPack16, CompatibilityClass::R5G6B5},
    {vk::Format::eB8G8R8A8Sint, CompatibilityClass::BGRA8},
    {vk::Format::eB8G8R8A8Snorm, CompatibilityClass::BGRA8},
    {vk::Format::eB8G8R8A8Srgb, CompatibilityClass::BGRA8},
    {vk::Format::eB8G8R8A8Sscaled, CompatibilityClass::BGRA8},
    {vk::Format::eB8G8R8A8Uint, CompatibilityClass::BGRA8},
    {vk::Format::eB8G8R8A8Unorm, CompatibilityClass::BGRA8},
    {vk::Format::eB8G8R8A8Uscaled, CompatibilityClass::BGRA8},
    {vk::Format::eB8G8R8Sint, CompatibilityClass::BGR8},
    {vk::Format::eB8G8R8Snorm, CompatibilityClass::BGR8},
    {vk::Format::eB8G8R8Srgb, CompatibilityClass::BGR8},
    {vk::Format::eB8G8R8Sscaled, CompatibilityClass::BGR8},
    {vk::Format::eB8G8R8Uint, CompatibilityClass::BGR8},
    {vk::Format::eB8G8R8Unorm, CompatibilityClass::BGR8},
    {vk::Format::eB8G8R8Uscaled, CompatibilityClass::BGR8},
    {vk::Format::eBc1RgbaSrgbBlock, CompatibilityClass::BC1},
    {vk::Format::eBc1RgbaUnormBlock, CompatibilityClass::BC1},
    {vk::Format::eBc1RgbSrgbBlock, CompatibilityClass::BC1},
    {vk::Format::eBc1RgbUnormBlock, CompatibilityClass::BC1},
    {vk::Format::eBc2SrgbBlock, CompatibilityClass::BC2},
    {vk::Format::eBc2UnormBlock, CompatibilityClass::BC2},
    {vk::Format::eBc3SrgbBlock, CompatibilityClass::BC3},
    {vk::Format::eBc3UnormBlock, CompatibilityClass::BC3},
    {vk::Format::eBc4SnormBlock, CompatibilityClass::BC4},
    {vk::Format::eBc4UnormBlock, CompatibilityClass::BC4},
    {vk::Format::eBc5SnormBlock, CompatibilityClass::BC5},
    {vk::Format::eBc5UnormBlock, CompatibilityClass::BC5},
    {vk::Format::eBc6HSfloatBlock, CompatibilityClass::BC6H},
    {vk::Format::eBc6HUfloatBlock, CompatibilityClass::BC6H},
    {vk::Format::eBc7SrgbBlock, CompatibilityClass::BC7},
    {vk::Format::eBc7UnormBlock, CompatibilityClass::BC7},
    {vk::Format::eD16Unorm, CompatibilityClass::D16},
    {vk::Format::eD16UnormS8Uint, CompatibilityClass::D16S8},
    {vk::Format::eD24UnormS8Uint, CompatibilityClass::D24S8},
    {vk::Format::eD32Sfloat, CompatibilityClass::D32},
    {vk::Format::eD32SfloatS8Uint, CompatibilityClass::D32S8},
    {vk::Format::eE5B9G9R9UfloatPack32, CompatibilityClass::E5B9G9R9},
    {vk::Format::eR10X6G10X6Unorm2Pack16, CompatibilityClass::R10X6G10X6},
    {vk::Format::eR10X6UnormPack16, CompatibilityClass::R10X6},
    {vk::Format::eR12X4G12X4Unorm2Pack16, CompatibilityClass::R12X4G12X4},
    {vk::Format::eR12X4UnormPack16, CompatibilityClass::R12X4},
    {vk::Format::eR16G16B16A16Sfloat, CompatibilityClass::RGBA16},
    {vk::Format::eR16G16B16A16Sint, CompatibilityClass::RGBA16},
    {vk::Format::eR16G16B16A16Snorm, CompatibilityClass::RGBA16},
    {vk::Format::eR16G16B16A16Sscaled, CompatibilityClass::RGBA16},
    {vk::Format::eR16G16B16A16Uint, CompatibilityClass::RGBA16},
    {vk::Format::eR16G16B16A16Unorm, CompatibilityClass::RGBA16},
    {vk::Format::eR16G16B16A16Uscaled, CompatibilityClass::RGBA16},
    {vk::Format::eR16G16B16Sfloat, CompatibilityClass::RGB16},
    {vk::Format::eR16G16B16Sint, CompatibilityClass::RGB16},
    {vk::Format::eR16G16B16Snorm, CompatibilityClass::RGB16},
    {vk::Format::eR16G16B16Sscaled, CompatibilityClass::RGB16},
    {vk::Format::eR16G16B16Uint, CompatibilityClass::RGB16},
    {vk::Format::eR16G16B16Unorm, CompatibilityClass::RGB16},
    {vk::Format::eR16G16B16Uscaled, CompatibilityClass::RGB16},
    {vk::Format::eR16G16Sfloat, CompatibilityClass::RG16},
    {vk::Format::eR16G16Sint, CompatibilityClass::RG16},
    {vk::Format::eR16G16Snorm, CompatibilityClass::RG16},
    {vk::Format::eR16G16Sscaled, CompatibilityClass::RG16},
    {vk::Format::eR16G16Uint, CompatibilityClass::RG16},
    {vk::Format::eR16G16Unorm, CompatibilityClass::RG16},
    {vk::Format::eR16G16Uscaled, CompatibilityClass::RG16},
    {vk::Format::eR16Sfloat, CompatibilityClass::R16},
    {vk::Format::eR16Sint, CompatibilityClass::R16},
    {vk::Format::eR16Snorm, CompatibilityClass::R16},
    {vk::Format::eR16Sscaled, CompatibilityClass::R16},
    {vk::Format::eR16Uint, CompatibilityClass::R16},
    {vk::Format::eR16Unorm, CompatibilityClass::R16},
    {vk::Format::eR16Uscaled, CompatibilityClass::R16},
    {vk::Format::eR32G32B32A32Sfloat, CompatibilityClass::RGBA32},
    {vk::Format::eR32G32B32A32Sint, CompatibilityClass::RGBA32},
    {vk::Format::eR32G32B32A32Uint, CompatibilityClass::RGBA32},
    {vk::Format::eR32G32B32Sfloat, CompatibilityClass::RGB32},
    {vk::Format::eR32G32B32Sint, CompatibilityClass::RGB32},
    {vk::Format::eR32G32B32Uint, CompatibilityClass::RGB32},
    {vk::Format::eR32G32Sfloat, CompatibilityClass::RG32},
    {vk::Format::eR32G32Sint, CompatibilityClass::RG32},
    {vk::Format::eR32G32Uint, CompatibilityClass::RG32},
    {vk::Format::eR32Sfloat, CompatibilityClass::R32},
    {vk::Format::eR32Sint, CompatibilityClass::R32},
    {vk::Format::eR32Uint, CompatibilityClass::R32},
    {vk::Format::eR4G4B4A4UnormPack16, CompatibilityClass::RGBA4},
    {vk::Format::eR4G4UnormPack8, CompatibilityClass::R4G4},
    {vk::Format::eR5G5B5A1UnormPack16, CompatibilityClass::R5G5B5A1},
    {vk::Format::eR5G6B5UnormPack16, CompatibilityClass::R5G6B5},
    {vk::Format::eR64G64B64A64Sfloat, CompatibilityClass::RGBA64},
    {vk::Format::eR64G64B64A64Sint, CompatibilityClass::RGBA64},
    {vk::Format::eR64G64B64A64Uint, CompatibilityClass::RGBA64},
    {vk::Format::eR64G64B64Sfloat, CompatibilityClass::RGB64},
    {vk::Format::eR64G64B64Sint, CompatibilityClass::RGB64},
    {vk::Format::eR64G64B64Uint, CompatibilityClass::RGB64},
    {vk::Format::eR64G64Sfloat, CompatibilityClass::RG64},
    {vk::Format::eR64G64Sint, CompatibilityClass::RG64},
    {vk::Format::eR64G64Uint, CompatibilityClass::RG64},
    {vk::Format::eR64Sfloat, CompatibilityClass::R64},
    {vk::Format::eR64Sint, CompatibilityClass::R64},
    {vk::Format::eR64Uint, CompatibilityClass::R64},
    {vk::Format::eR8G8B8A8Sint, CompatibilityClass::RGBA8},
    {vk::Format::eR8G8B8A8Snorm, CompatibilityClass::RGBA8},
    {vk::Format::eR8G8B8A8Srgb, CompatibilityClass::RGBA8},
    {vk::Format::eR8G8B8A8Sscaled, CompatibilityClass::RGBA8},
    {vk::Format::eR8G8B8A8Uint, CompatibilityClass::RGBA8},
    {vk::Format::eR8G8B8A8Unorm, CompatibilityClass::RGBA8},
    {vk::Format::eR8G8B8A8Uscaled, CompatibilityClass::RGBA8},
    {vk::Format::eR8G8B8Sint, CompatibilityClass::RGB8},
    {vk::Format::eR8G8B8Snorm, CompatibilityClass::RGB8},
    {vk::Format::eR8G8B8Srgb, CompatibilityClass::RGB8},
    {vk::Format::eR8G8B8Sscaled, CompatibilityClass::RGB8},
    {vk::Format::eR8G8B8Uint, CompatibilityClass::RGB8},
    {vk::Format::eR8G8B8Unorm, CompatibilityClass::RGB8},
    {vk::Format::eR8G8B8Uscaled, CompatibilityClass::RGB8},
    {vk::Format::eR8G8Sint, CompatibilityClass::RG8},
    {vk::Format::eR8G8Snorm, CompatibilityClass::RG8},
    {vk::Format::eR8G8Srgb, CompatibilityClass::RG8},
    {vk::Format::eR8G8Sscaled, CompatibilityClass::RG8},
    {vk::Format::eR8G8Uint, CompatibilityClass::RG8},
    {vk::Format::eR8G8Unorm, CompatibilityClass::RG8},
    {vk::Format::eR8G8Uscaled, CompatibilityClass::RG8},
    {vk::Format::eR8Sint, CompatibilityClass::R8},
    {vk::Format::eR8Snorm, CompatibilityClass::R8},
    {vk::Format::eR8Srgb, CompatibilityClass::R8},
    {vk::Format::eR8Sscaled, CompatibilityClass::R8},
    {vk::Format::eR8Uint, CompatibilityClass::R8},
    {vk::Format::eR8Unorm, CompatibilityClass::R8},
    {vk::Format::eR8Uscaled, CompatibilityClass::R8},
    {vk::Format::eS8Uint, CompatibilityClass::S8},
    {vk::Format::eX8D24UnormPack32, CompatibilityClass::D24},
    {vk::Format::eUndefined, CompatibilityClass::NONE},
};

// Flat array over the core format range: the map paid two hash probes per
// candidate in the FindImage match loop. Built once from FORMAT_TABLE so the
// data stays in one place; formats outside the array keep the original map
// lookup.
static const std::array<CompatibilityClass, 256> FORMAT_CLASS_FLAT = [] {
    std::array<CompatibilityClass, 256> table{};
    for (const auto& [fmt, cls] : FORMAT_TABLE) {
        const auto index = static_cast<u32>(fmt);
        if (index < table.size()) {
            table[index] = cls;
        }
    }
    return table;
}();

static CompatibilityClass FormatClass(vk::Format format) {
    const auto index = static_cast<u32>(format);
    if (index < FORMAT_CLASS_FLAT.size()) [[likely]] {
        return FORMAT_CLASS_FLAT[index];
    }
    const auto it = FORMAT_TABLE.find(format);
    if (it != FORMAT_TABLE.end()) {
        return it->second;
    }
    return CompatibilityClass::NONE;
}

bool IsVulkanFormatCompatible(vk::Format base, vk::Format view) {
    if (base == view) {
        return true;
    }
    const auto base_comp = FormatClass(base);
    const auto view_comp = FormatClass(view);
    if (base_comp == CompatibilityClass::NONE || view_comp == CompatibilityClass::NONE) {
        return false;
    }
    return base_comp == view_comp;
}

} // namespace VideoCore
