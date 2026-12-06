// SPDX-FileCopyrightText: Copyright 2026 ReCasted Contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>
#include <tsl/robin_set.h>
#include "common/types.h"
#include "shader_recompiler/profile.h"
#include "video_core/precompile/precompile_splash.h"

namespace Vulkan {
class Instance;
}

namespace VideoCore::Precompile {

struct PrecompileStateRecord {
    static constexpr u32 kMagic = 0x52435053u; // "RCPS"
    static constexpr u32 kRecordVersion = 1u;

    u32 magic = kMagic;
    u32 record_version = kRecordVersion;
    u32 meta_version{};
    u32 binary_version{};
    u32 key_version{};
    u64 manifest_id{};
    u64 profile_hash{};
    u32 vendor_id{};
    u32 device_id{};
    u32 driver_id{};
    u32 driver_version{};
    std::array<u8, 16> pipeline_cache_uuid{};
    u8 stage1_done{};
    u8 stage2_done{};
    std::array<u8, 6> reserved{};
};

struct PrecompilePlan {
    bool run_stage1{};
    bool run_stage2{};
    bool reset_disk_cache{};
    bool backup_pre_precompile{};
    bool backup_manifest_change{};
    bool reset_vk_pipeline_cache{};
    bool stage1_was_partial{};
    std::filesystem::path cache_dir{};
    std::filesystem::path vk_pipeline_file{};
    std::filesystem::path manifest_path{};
    std::filesystem::path game_dir{};
    std::filesystem::path fallback_exe{};
    u64 manifest_id{};
    u64 profile_hash{};
    PrecompileStateRecord next_state{};
    std::string reason{};
};

class CrashJournal {
public:
    ~CrashJournal();

    bool Open(const std::filesystem::path& journal_path, u32 num_slots);
    void SetSlot(u32 slot, u64 key_hash) noexcept;
    void ClearSlot(u32 slot) noexcept;
    void CloseAndDelete() noexcept;

    /// Inspects a leftover journal from an earlier crash, appends offending keys to
    /// precompile_skiplist.bin for the current driver, and removes the stale journal.
    static void RecoverToSkiplist(const std::filesystem::path& journal_path,
                                  const std::filesystem::path& skiplist_path,
                                  const Vulkan::Instance& instance);

private:
    std::filesystem::path path_{};
    u32 num_slots_{};
#ifdef _WIN32
    void* handle_ = nullptr; // HANDLE
    std::mutex mutex_{};
#else
    int fd_ = -1;
#endif
};

tsl::robin_set<u64> LoadSkiplist(const std::filesystem::path& skiplist_path,
                                 const Vulkan::Instance& instance);
void SaveSkiplist(const std::filesystem::path& skiplist_path, const Vulkan::Instance& instance,
                  const tsl::robin_set<u64>& hashes);

u32 ResolvePrecompileWorkerCount();
std::filesystem::path ResolveGameDir();

PrecompilePlan EvaluatePrecompilePlan(const Vulkan::Instance& instance,
                                      const Shader::Profile& profile,
                                      const std::filesystem::path& cache_dir,
                                      const std::filesystem::path& vk_pipeline_file);

bool PrepareCacheDirectoriesForPlan(const PrecompilePlan& plan, std::string& out_error);

bool LoadStateRecord(const std::filesystem::path& cache_dir, PrecompileStateRecord& out);
bool SaveStateRecord(const std::filesystem::path& cache_dir, const PrecompileStateRecord& rec);
bool WriteProfileBlob(const std::filesystem::path& cache_dir, const Shader::Profile& profile);

/// Stage 1: loads manifest + extracts game OrbShdr + translates SPIR-V on N worker threads +
/// emits normalized .meta, .spv, .key files directly into plan.cache_dir.
bool RunPrecompileStage1(const PrecompilePlan& plan, const Vulkan::Instance& instance,
                         const Shader::Profile& profile, u32 worker_count,
                         PrecompileProgress& progress, std::string& out_error);

} // namespace VideoCore::Precompile
