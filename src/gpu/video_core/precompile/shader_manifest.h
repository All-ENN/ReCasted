// SPDX-FileCopyrightText: Copyright 2026 ReCasted Contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include <span>
#include <string>
#include <vector>
#include "common/types.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/runtime_info.h"
#include "shader_recompiler/specialization.h"
#include "video_core/precompile/game_shader_extractor.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"

namespace VideoCore::Precompile {

struct ManifestProgramEntry {
    u64 pgm_hash{};
    Shader::HwStage hw_stage{};
    Shader::SwStage sw_stage{};
    s8 bin_type = -1;
    bool has_fetch_shader{};
    u32 srt_flattened_bufsize_dw = 16;
    std::vector<u32> flat_ud{};
};

struct ManifestPermEntry {
    u32 program_idx{};
    u32 perm_idx{};
    std::vector<u32> custom_flat_ud{}; // Non-empty only if this perm requires distinct flat_ud
    Shader::StageSpecialization spec{};
    std::vector<u8> serialized_spec{}; // Canonical binary representation for fast load/compare
};

struct ManifestGraphicsPipelineEntry {
    Vulkan::GraphicsPipelineKey key{};
};

struct ManifestComputePipelineEntry {
    u64 pgm_hash{};
    u32 perm_idx{};
};

struct ShaderManifest {
    static constexpr u32 kCurrentFormatVersion = 1u;

    u32 format_version = kCurrentFormatVersion;
    u64 manifest_id{};
    std::vector<u64> asset_hints{};
    std::vector<ManifestProgramEntry> programs{};
    std::vector<ManifestPermEntry> perms{};
    std::vector<ManifestGraphicsPipelineEntry> gfx_pipelines{};
    std::vector<ManifestComputePipelineEntry> cs_pipelines{};

    bool LoadFromFile(const std::filesystem::path& path, std::string& out_error);
    bool SaveToFile(const std::filesystem::path& path, std::string& out_error);
    bool ReadHeaderOnly(const std::filesystem::path& path, u64& out_manifest_id,
                        u32& out_perm_count, u32& out_gfx_count, u32& out_cs_count,
                        std::string& out_error) const;

    bool DeserializeSpec(std::span<const u8> bytes, const Shader::Info& info,
                         Shader::StageSpecialization& out_spec) const;
    static std::vector<u8> SerializeSpec(const Shader::StageSpecialization& spec);

    /// Audits serialized buffer to confirm zero game code or asset payloads exist.
    static bool AuditZeroGameAssets(std::span<const u8> bytes, std::string& out_reason);
};

/// Resolves the first existing manifest path in priority order:
/// RC_MANIFEST_PATH -> <exe_dir>/recasted.rcm -> <exe_dir>/resources/recasted.rcm ->
/// ./recasted.rcm -> ./resources/recasted.rcm -> <exe_dir>/../../resources/recasted.rcm ->
/// <UserDir>/recasted.rcm
std::filesystem::path ResolveManifestPath();

/// Constructs a synthetic FetchSnapshot from a StageSpecialization's captured vertex attributes
/// and fetch shader layout, without dereferencing guest VMAs.
std::shared_ptr<const Shader::Gcn::FetchSnapshot> MakeOfflineFetchSnapshot(
    const Shader::StageSpecialization& spec);

/// Prepares offline Shader::Info and replays Stage 1 GCN -> SPIR-V translation cleanly on CPU
/// without accessing guest VMAs (works safely on both Linux and Windows).
bool ReplayTranslateToSpirv(const ExtractedShaderBlob& blob, const ManifestProgramEntry& prog,
                            const ManifestPermEntry& perm, const Shader::Profile& profile,
                            Shader::Pools& pools, Shader::Info& out_info,
                            Shader::StageSpecialization& out_spec, std::vector<u32>& out_spv,
                            std::string& out_error);

} // namespace VideoCore::Precompile
