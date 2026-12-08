// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

#include <FidelityFX/host/ffx_fsr3upscaler.h>

namespace Vulkan::Fsr3 {

struct PassBindingSlot {
    u32 binding;
    const wchar_t* name;
};

struct PassShaderInfo {
    std::span<const u32> spirv;
    std::span<const PassBindingSlot> srv_textures;
    std::span<const PassBindingSlot> uav_textures;
    std::span<const PassBindingSlot> constant_buffers;
};

/// Returns the precompiled SPIR-V bytecode and static descriptor layout for an FSR 3.1.4 pass.
bool GetPassShaderInfo(FfxFsr3UpscalerPass pass, u32 permutation_flags, PassShaderInfo& out_info);

} // namespace Vulkan::Fsr3
