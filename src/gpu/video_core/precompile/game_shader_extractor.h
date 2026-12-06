// SPDX-FileCopyrightText: Copyright 2026 ReCasted Contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <vector>
#include <boost/container/small_vector.hpp>
#include <tsl/robin_map.h>
#include "common/types.h"
#include "shader_recompiler/runtime_info.h"

namespace VideoCore::Precompile {

struct ExtractedShaderBlob {
    u64 hash{};
    u64 source_asset_id{}; // 0 when extracted from eboot.bin / ELF
    u32 code_dwords{};
    u8 bin_type{};
    bool from_executable{};
    // Aligned to 4 bytes and padded through BinaryInfo so AmdGpu::SearchBinaryInfo is safe.
    std::vector<u32> words{};

    std::span<const u32> CodeSpan() const noexcept {
        return std::span<const u32>{words.data(), code_dwords};
    }
};

struct ExtractorOptions {
    std::filesystem::path game_dir{};
    std::filesystem::path fallback_executable{}; // Optional gamecore.so / boot.bin fallback
    std::span<const u64> asset_hints{};          // Sorted/unsorted TOC asset IDs for fast lookup
    bool fallback_full_scan = false;             // Scan layout.csv materialgraphs + p* patches
    const std::atomic<bool>* cancel_flag = nullptr;
    std::function<void(u32 done, u32 total)> progress_cb{};
};

struct ExtractorStats {
    u32 executable_blobs{};
    u32 archive_blobs{};
    u32 unique_hashes{};
    u32 assets_decoded{};
    u32 assets_failed{};
};

class GameShaderIndex {
public:
    bool Build(const ExtractorOptions& opts, std::string& out_error);

    /// Returns best matching shader blob for (pgm_hash, hw_stage, expected_bin_type).
    /// Pass expected_bin_type < 0 if unknown.
    const ExtractedShaderBlob* Find(u64 pgm_hash, Shader::HwStage hw_stage,
                                    s8 expected_bin_type = -1) const noexcept;

    /// Returns all distinct blobs indexed under pgm_hash (useful during manifest validation).
    std::span<const ExtractedShaderBlob> FindAll(u64 pgm_hash) const noexcept;

    std::vector<u64> CollectSourceAssetHints() const;

    const ExtractorStats& Stats() const noexcept {
        return stats_;
    }

    size_t UniqueHashCount() const noexcept {
        return by_hash_.size();
    }

private:
    void AddBlob(ExtractedShaderBlob&& blob);
    bool ScanBufferForShaders(std::span<const u8> data, u64 source_asset_id, bool from_exec);
    bool ExtractExecutable(const std::filesystem::path& path, std::string& out_error);
    bool ExtractFromArchives(const ExtractorOptions& opts, std::string& out_error);

    tsl::robin_map<u64, boost::container::small_vector<ExtractedShaderBlob, 2>> by_hash_{};
    ExtractorStats stats_{};
};

/// Self-contained raw LZ4 block decompressor (exposed for unit testing).
bool DecompressLz4Block(std::span<const u8> src, std::span<u8> dst) noexcept;

} // namespace VideoCore::Precompile
