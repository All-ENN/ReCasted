// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>

#include "video_core/amdgpu/regs.h"

namespace AmdGpu {

// The register blocks the dynamic-state updaters in vk_rasterizer.cpp read;
// that file is the source of truth for this table. Every block is a context
// or uconfig register, so shader and config writes never move the dyn lane.
struct DynRegBlock {
    u32 word;
    u32 count;
};

#define RC_DYN_REG_BLOCK(member)                                                                   \
    DynRegBlock {                                                                                  \
        static_cast<u32>(offsetof(Regs, member) / (sizeof(u32))),                                  \
            static_cast<u32>(sizeof(Regs::member) / (sizeof(u32)))                                 \
    }

inline constexpr std::array kDynRegBlocks = {
    RC_DYN_REG_BLOCK(window_scissor),
    RC_DYN_REG_BLOCK(screen_scissor),
    RC_DYN_REG_BLOCK(generic_scissor),
    RC_DYN_REG_BLOCK(window_offset),
    RC_DYN_REG_BLOCK(polygon_control),
    RC_DYN_REG_BLOCK(viewport_control),
    RC_DYN_REG_BLOCK(viewports),
    RC_DYN_REG_BLOCK(viewport_depths),
    RC_DYN_REG_BLOCK(viewport_scissors),
    RC_DYN_REG_BLOCK(clipper_control),
    RC_DYN_REG_BLOCK(mode_control),
    RC_DYN_REG_BLOCK(depth_buffer),
    RC_DYN_REG_BLOCK(depth_control),
    RC_DYN_REG_BLOCK(depth_render_control),
    RC_DYN_REG_BLOCK(depth_bounds_min),
    RC_DYN_REG_BLOCK(depth_bounds_max),
    RC_DYN_REG_BLOCK(poly_offset),
    RC_DYN_REG_BLOCK(stencil_control),
    RC_DYN_REG_BLOCK(stencil_ref_front),
    RC_DYN_REG_BLOCK(stencil_ref_back),
    RC_DYN_REG_BLOCK(enable_primitive_restart),
    RC_DYN_REG_BLOCK(primitive_restart_index),
    RC_DYN_REG_BLOCK(primitive_type),
    RC_DYN_REG_BLOCK(line_control),
    RC_DYN_REG_BLOCK(blend_constants),
};

// The register blocks the render-target memo and the render-scope cache read.
// depth_control and color_control are left out on purpose: those consumers
// compare the bits they read themselves, so a change elsewhere in the two
// words moves neither cache.
inline constexpr std::array kRtRegBlocks = {
    RC_DYN_REG_BLOCK(color_buffers),         RC_DYN_REG_BLOCK(color_target_mask),
    RC_DYN_REG_BLOCK(depth_buffer),          RC_DYN_REG_BLOCK(depth_view),
    RC_DYN_REG_BLOCK(depth_htile_data_base), RC_DYN_REG_BLOCK(depth_render_control),
    RC_DYN_REG_BLOCK(depth_clear),           RC_DYN_REG_BLOCK(stencil_clear),
};

#undef RC_DYN_REG_BLOCK

consteval bool RegBlocksInRange(const auto& blocks) {
    for (const auto& block : blocks) {
        if (block.word < Regs::ContextRegWordOffset || block.word + block.count > Regs::NumRegs) {
            return false;
        }
    }
    return true;
}

static_assert(RegBlocksInRange(kDynRegBlocks));
static_assert(RegBlocksInRange(kRtRegBlocks));

} // namespace AmdGpu
