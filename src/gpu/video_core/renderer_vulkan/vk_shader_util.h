// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

/**
 * @brief Enables runtime subgroup reduction rewrites for supported shader stages.
 */
void ConfigureAtomicReduce(bool allow_compute, bool allow_fragment) noexcept;

/**
 * @brief Rewrites 64-lane SoA slice-AABB atomic min/max bursts to subgroup-reduced atomics.
 * @return true if @p out contains rewritten SPIR-V bytecode.
 */
bool TryRewriteSliceBoundsAtomics(std::span<const u32> code, std::vector<u32>& out,
                                  bool allow_compute, bool allow_fragment);

/**
 * @brief Creates a vulkan shader module from SPIR-V bytecode.
 * @param code The SPIR-V bytecode data.
 * @param device The vulkan device handle
 */
vk::ShaderModule CompileSPV(std::span<const u32> code, vk::Device device);

} // namespace Vulkan
