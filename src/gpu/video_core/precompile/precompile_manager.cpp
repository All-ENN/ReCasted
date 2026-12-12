// SPDX-FileCopyrightText: Copyright 2026 ReCasted Contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/precompile/precompile_manager.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <thread>
#include <tsl/robin_map.h>
#include <xxhash.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "common/assert.h"
#include "common/hash.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/serdes.h"
#include "common/thread.h"
#include "core/emulator_settings.h"
#include "video_core/precompile/game_shader_extractor.h"
#include "video_core/precompile/shader_manifest.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_serialization.h"

namespace VideoCore::Precompile {
namespace {

constexpr u32 kJournalMagic = 0x5243504Au;  // "RCPJ"
constexpr u32 kSkiplistMagic = 0x52434B53u; // "RCKS"

struct JournalHeader {
    u32 magic = kJournalMagic;
    u32 num_slots{};
};
static_assert(sizeof(JournalHeader) == 8);

struct SkiplistHeader {
    u32 magic = kSkiplistMagic;
    u32 vendor_id{};
    u32 device_id{};
    u32 driver_id{};
    u32 driver_version{};
    u32 count{};
};
static_assert(sizeof(SkiplistHeader) == 24);

bool WriteFileAtomic(const std::filesystem::path& path, const void* data, size_t size) {
    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
    }
    auto tmp = path;
    tmp += ".tmp";
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return false;
        }
        if (size > 0) {
            ofs.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
        }
        ofs.close();
        if (ofs.fail()) {
            std::filesystem::remove(tmp, ec);
            return false;
        }
    }
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
}

bool DirectoryHasCacheFiles(const std::filesystem::path& dir) {
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) {
        return false;
    }
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        const auto ext = entry.path().extension();
        if (ext == ".meta" || ext == ".spv" || ext == ".key") {
            return true;
        }
    }
    return false;
}

std::filesystem::path ResolveFallbackExePath() {
    std::error_code ec;
    const auto exe_dir = Common::FS::GetExecutableDir();
    const auto cwd = std::filesystem::current_path(ec);
    const std::array<std::filesystem::path, 4> candidates = {
        cwd / "gamecore.so",
        exe_dir / "gamecore.so",
        cwd / "boot-linked.bin",
        exe_dir / "boot-linked.bin",
    };
    for (const auto& p : candidates) {
        if (!p.empty() && std::filesystem::exists(p, ec) &&
            std::filesystem::is_regular_file(p, ec)) {
            return p;
        }
    }
    return {};
}

bool HasUsableGameSource(const std::filesystem::path& game_dir,
                         const std::filesystem::path& fallback_exe) {
    std::error_code ec;
    if (!game_dir.empty()) {
        if (std::filesystem::exists(game_dir / "eboot.bin", ec) ||
            std::filesystem::exists(game_dir / "asset_archive" / "toc", ec)) {
            return true;
        }
    }
    return !fallback_exe.empty() && std::filesystem::exists(fallback_exe, ec);
}

bool IsResumeEntryValid(const std::filesystem::path& cache_dir, u64 pgm_hash, u32 perm_idx,
                        u64 perm_hash, const std::vector<u8>& expected_spec_bytes) {
    std::error_code ec;
    const auto spv_path = cache_dir / fmt::format("{:#018x}_{}.spv", pgm_hash, perm_idx);
    const auto meta_path = cache_dir / fmt::format("{:#018x}.meta", perm_hash);

    const auto spv_sz = std::filesystem::file_size(spv_path, ec);
    if (ec || spv_sz < 20u) {
        return false;
    }
    const auto meta_sz = std::filesystem::file_size(meta_path, ec);
    if (ec || meta_sz < 24u || meta_sz > 8u * 1024u * 1024u) {
        return false;
    }

    std::ifstream ifs(meta_path, std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }
    std::vector<u8> raw(static_cast<size_t>(meta_sz));
    if (!ifs.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(meta_sz))) {
        return false;
    }

    Serialization::Archive ar{std::move(raw)};
    Serialization::Reader meta{ar};
    u32 meta_ver = 0, bin_ver = 0;
    u64 f_perm_hash = 0;
    size_t f_perm_idx = 0;
    meta.Read(meta_ver);
    meta.Read(bin_ver);
    if (meta_ver != Serialization::ShaderMetaVersion ||
        bin_ver != Serialization::ShaderBinaryVersion) {
        return false;
    }
    meta.Read(f_perm_hash);
    meta.Read(f_perm_idx);
    if (f_perm_hash != perm_hash || f_perm_idx != perm_idx) {
        return false;
    }

    Shader::StageSpecialization disk_spec{};
    disk_spec.Deserialize(ar);
    return ShaderManifest::SerializeSpec(disk_spec) == expected_spec_bytes;
}

void ClampKeySamplesForInstance(Vulkan::GraphicsPipelineKey& key,
                                const Vulkan::Instance& instance) noexcept {
    u8 color_samples = 0;
    u8 num_samples = key.depth_samples;
    bool all_color_samples_same = true;
    for (u32 cb = 0; cb < key.num_color_attachments && cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
        const u8 cs = key.color_samples[cb];
        if (cs != 0) {
            all_color_samples_same &= (cs == color_samples || color_samples == 0);
            color_samples = cs;
        }
        num_samples = std::max(num_samples, cs);
    }
    key.num_samples = num_samples;

    const bool db_enabled = (key.z_format != AmdGpu::DepthBuffer::ZFormat::Invalid) ||
                            (key.stencil_format != AmdGpu::DepthBuffer::StencilFormat::Invalid);
    if (color_samples != 0) {
        const bool depth_mismatch = db_enabled && color_samples != key.depth_samples;
        if ((!all_color_samples_same && !instance.IsMixedAnySamplesSupported()) ||
            (all_color_samples_same && depth_mismatch && !instance.IsMixedDepthSamplesSupported())) {
            key.color_samples.fill(key.depth_samples);
            key.num_samples = key.depth_samples;
        }
    }
}

void WriteStage1ShaderFiles(const std::filesystem::path& cache_dir, u64 pgm_hash, u32 perm_idx,
                            u64 perm_hash, const Shader::Info& info,
                            const Shader::StageSpecialization& spec, std::span<const u32> spv) {
    Serialization::Archive ar;
    Serialization::Writer meta{ar};
    meta.Write(Serialization::ShaderMetaVersion);
    meta.Write(Serialization::ShaderBinaryVersion);
    meta.Write(size_t{perm_hash});
    meta.Write(size_t{perm_idx});
    spec.Serialize(ar);
    info.Serialize(ar);
    auto meta_bytes = ar.TakeOff();

    const auto spv_path = cache_dir / fmt::format("{:#018x}_{}.spv", pgm_hash, perm_idx);
    const auto meta_path = cache_dir / fmt::format("{:#018x}.meta", perm_hash);

    WriteFileAtomic(spv_path, spv.data(), spv.size_bytes());
    WriteFileAtomic(meta_path, meta_bytes.data(), meta_bytes.size());
}

void WriteGraphicsKeyFile(const std::filesystem::path& cache_dir,
                          const Vulkan::GraphicsPipelineKey& key, u64 key_hash) {
    Vulkan::GraphicsPipeline::SerializationSupport empty_sdata{};
    Serialization::Archive ar;
    Serialization::Writer pldata{ar};
    pldata.Write(Serialization::PipelineKeyVersion);
    pldata.Write(u32{0});
    key.Serialize(ar);
    empty_sdata.Serialize(ar);
    auto bytes = ar.TakeOff();
    const auto key_path = cache_dir / fmt::format("g_{:#018x}.key", key_hash);
    WriteFileAtomic(key_path, bytes.data(), bytes.size());
}

void WriteComputeKeyFile(const std::filesystem::path& cache_dir, u64 perm_hash) {
    Vulkan::ComputePipelineKey ckey{.value = perm_hash};
    Vulkan::ComputePipeline::SerializationSupport empty_sdata{};
    Serialization::Archive ar;
    Serialization::Writer pldata{ar};
    pldata.Write(Serialization::PipelineKeyVersion);
    pldata.Write(u32{1});
    ckey.Serialize(ar);
    empty_sdata.Serialize(ar);
    auto bytes = ar.TakeOff();
    const auto key_path = cache_dir / fmt::format("c_{:#018x}.key", perm_hash);
    WriteFileAtomic(key_path, bytes.data(), bytes.size());
}

} // namespace

CrashJournal::~CrashJournal() {
#ifdef _WIN32
    if (handle_ && handle_ != INVALID_HANDLE_VALUE) {
        CloseHandle(static_cast<HANDLE>(handle_));
        handle_ = nullptr;
    }
#else
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
#endif
}

bool CrashJournal::Open(const std::filesystem::path& journal_path, u32 num_slots) {
    path_ = journal_path;
    num_slots_ = num_slots;

    std::vector<u8> init_buf(sizeof(JournalHeader) + static_cast<size_t>(num_slots) * sizeof(u64),
                             0);
    JournalHeader hdr{.magic = kJournalMagic, .num_slots = num_slots};
    std::memcpy(init_buf.data(), &hdr, sizeof(hdr));

#ifdef _WIN32
    HANDLE h = CreateFileW(journal_path.c_str(), GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD written = 0;
    WriteFile(h, init_buf.data(), static_cast<DWORD>(init_buf.size()), &written, nullptr);
    handle_ = h;
    return written == init_buf.size();
#else
    fd_ = ::open(journal_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd_ < 0) {
        return false;
    }
    const ssize_t wr = ::pwrite(fd_, init_buf.data(), init_buf.size(), 0);
    return wr == static_cast<ssize_t>(init_buf.size());
#endif
}

void CrashJournal::SetSlot(u32 slot, u64 key_hash) noexcept {
    if (slot >= num_slots_) {
        return;
    }
    const u64 off = sizeof(JournalHeader) + static_cast<u64>(slot) * sizeof(u64);
#ifdef _WIN32
    if (!handle_) {
        return;
    }
    std::scoped_lock lock{mutex_};
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(off);
    SetFilePointerEx(static_cast<HANDLE>(handle_), li, nullptr, FILE_BEGIN);
    DWORD written = 0;
    WriteFile(static_cast<HANDLE>(handle_), &key_hash, sizeof(u64), &written, nullptr);
#else
    if (fd_ < 0) {
        return;
    }
    (void)::pwrite(fd_, &key_hash, sizeof(u64), static_cast<off_t>(off));
#endif
}

void CrashJournal::ClearSlot(u32 slot) noexcept {
    SetSlot(slot, 0ULL);
}

void CrashJournal::CloseAndDelete() noexcept {
#ifdef _WIN32
    if (handle_ && handle_ != INVALID_HANDLE_VALUE) {
        CloseHandle(static_cast<HANDLE>(handle_));
        handle_ = nullptr;
    }
#else
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
#endif
    if (!path_.empty()) {
        std::error_code ec;
        std::filesystem::remove(path_, ec);
    }
}

void CrashJournal::RecoverToSkiplist(const std::filesystem::path& journal_path,
                                     const std::filesystem::path& skiplist_path,
                                     const Vulkan::Instance& instance) {
    std::error_code ec;
    if (!std::filesystem::exists(journal_path, ec)) {
        return;
    }
    std::ifstream ifs(journal_path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        std::filesystem::remove(journal_path, ec);
        return;
    }
    const size_t sz = static_cast<size_t>(ifs.tellg());
    ifs.seekg(0, std::ios::beg);
    if (sz < sizeof(JournalHeader) || sz > 4096u) {
        ifs.close();
        std::filesystem::remove(journal_path, ec);
        return;
    }
    std::vector<u8> raw(sz);
    ifs.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(sz));
    ifs.close();
    std::filesystem::remove(journal_path, ec);

    JournalHeader hdr{};
    std::memcpy(&hdr, raw.data(), sizeof(hdr));
    if (hdr.magic != kJournalMagic) {
        return;
    }
    const size_t slots =
        std::min<size_t>(hdr.num_slots, (sz - sizeof(JournalHeader)) / sizeof(u64));
    tsl::robin_set<u64> crashed;
    for (size_t i = 0; i < slots; ++i) {
        u64 h = 0;
        std::memcpy(&h, raw.data() + sizeof(JournalHeader) + i * sizeof(u64), sizeof(u64));
        if (h != 0) {
            crashed.insert(h);
        }
    }
    if (crashed.empty()) {
        return;
    }

    auto existing = LoadSkiplist(skiplist_path, instance);
    for (const u64 h : crashed) {
        LOG_WARNING(Render_Vulkan,
                    "Previous pipeline precompile crashed on key {:#018x}; adding to driver "
                    "skiplist",
                    h);
        existing.insert(h);
    }
    SaveSkiplist(skiplist_path, instance, existing);
}

tsl::robin_set<u64> LoadSkiplist(const std::filesystem::path& skiplist_path,
                                 const Vulkan::Instance& instance) {
    tsl::robin_set<u64> out;
    std::ifstream ifs(skiplist_path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        return out;
    }
    const size_t sz = static_cast<size_t>(ifs.tellg());
    if (sz < sizeof(SkiplistHeader) || sz > 1024u * 1024u) {
        return out;
    }
    ifs.seekg(0, std::ios::beg);
    std::vector<u8> raw(sz);
    ifs.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(sz));

    SkiplistHeader hdr{};
    std::memcpy(&hdr, raw.data(), sizeof(hdr));
    if (hdr.magic != kSkiplistMagic || hdr.vendor_id != instance.GetVendorID() ||
        hdr.device_id != instance.GetDeviceID() ||
        hdr.driver_id != static_cast<u32>(instance.GetDriverID()) ||
        hdr.driver_version != instance.GetDriverVersion()) {
        return out;
    }
    const size_t n = std::min<size_t>(hdr.count, (sz - sizeof(SkiplistHeader)) / sizeof(u64));
    for (size_t i = 0; i < n; ++i) {
        u64 h = 0;
        std::memcpy(&h, raw.data() + sizeof(SkiplistHeader) + i * sizeof(u64), sizeof(u64));
        if (h != 0) {
            out.insert(h);
        }
    }
    return out;
}

void SaveSkiplist(const std::filesystem::path& skiplist_path, const Vulkan::Instance& instance,
                  const tsl::robin_set<u64>& hashes) {
    SkiplistHeader hdr{
        .magic = kSkiplistMagic,
        .vendor_id = instance.GetVendorID(),
        .device_id = instance.GetDeviceID(),
        .driver_id = static_cast<u32>(instance.GetDriverID()),
        .driver_version = instance.GetDriverVersion(),
        .count = static_cast<u32>(hashes.size()),
    };
    std::vector<u8> raw(sizeof(SkiplistHeader) + hashes.size() * sizeof(u64));
    std::memcpy(raw.data(), &hdr, sizeof(hdr));
    size_t i = 0;
    for (const u64 h : hashes) {
        std::memcpy(raw.data() + sizeof(SkiplistHeader) + i * sizeof(u64), &h, sizeof(u64));
        ++i;
    }
    WriteFileAtomic(skiplist_path, raw.data(), raw.size());
}

u32 ResolvePrecompileWorkerCount() {
    const u32 req = EmulatorSettings.GetPrecompileThreads();
    if (req != 0) {
        return std::clamp(req, 1u, 16u);
    }
    const u32 hw = std::thread::hardware_concurrency();
    if (hw <= 2) {
        return std::max(1u, hw);
    }
    return std::clamp(hw - 1u, 2u, 8u);
}

std::filesystem::path ResolveGameDir() {
    for (const char* env_name : {"RC_GAME_DIR", "RC_APP0"}) {
        if (const char* v = std::getenv(env_name); v && v[0] != '\0') {
            return std::filesystem::path{v};
        }
    }
    return {};
}

bool LoadStateRecord(const std::filesystem::path& cache_dir, PrecompileStateRecord& out) {
    std::ifstream ifs(cache_dir / "precompile_state.bin", std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        return false;
    }
    const size_t sz = static_cast<size_t>(ifs.tellg());
    if (sz != sizeof(PrecompileStateRecord)) {
        return false;
    }
    ifs.seekg(0, std::ios::beg);
    ifs.read(reinterpret_cast<char*>(&out), sizeof(out));
    return ifs.good() && out.magic == PrecompileStateRecord::kMagic &&
           out.record_version == PrecompileStateRecord::kRecordVersion;
}

bool SaveStateRecord(const std::filesystem::path& cache_dir, const PrecompileStateRecord& rec) {
    return WriteFileAtomic(cache_dir / "precompile_state.bin", &rec, sizeof(rec));
}

bool WriteProfileBlob(const std::filesystem::path& cache_dir, const Shader::Profile& profile) {
    return WriteFileAtomic(cache_dir / "profile.bin", &profile, sizeof(profile));
}

PrecompilePlan EvaluatePrecompilePlan(const Vulkan::Instance& instance,
                                      const Shader::Profile& profile,
                                      const std::filesystem::path& cache_dir,
                                      const std::filesystem::path& vk_pipeline_file) {
    PrecompilePlan plan{};
    plan.cache_dir = cache_dir;
    plan.vk_pipeline_file = vk_pipeline_file;
    plan.game_dir = ResolveGameDir();
    plan.fallback_exe = ResolveFallbackExePath();
    plan.profile_hash = XXH3_64bits(&profile, sizeof(profile));

    if (!EmulatorSettings.IsPipelineCacheEnabled()) {
        plan.reason = "Pipeline cache is disabled (RC_PIPELINE_CACHE=0)";
        return plan;
    }
    if (!EmulatorSettings.IsPrecompileEnabled()) {
        plan.reason = "Shader precompilation is disabled (RC_PRECOMPILE=0)";
        return plan;
    }

    plan.manifest_path = ResolveManifestPath();
    if (plan.manifest_path.empty()) {
        plan.reason = "Shader manifest (recasted.rcm) not found";
        return plan;
    }

    ShaderManifest tmp_manifest;
    u32 perm_cnt = 0, gfx_cnt = 0, cs_cnt = 0;
    std::string err;
    if (!tmp_manifest.ReadHeaderOnly(plan.manifest_path, plan.manifest_id, perm_cnt, gfx_cnt,
                                     cs_cnt, err)) {
        plan.reason = err;
        return plan;
    }
    (void)perm_cnt;
    (void)gfx_cnt;
    (void)cs_cnt;

    PrecompileStateRecord prev{};
    const bool has_prev = LoadStateRecord(cache_dir, prev);

    PrecompileStateRecord next{};
    next.meta_version = Serialization::ShaderMetaVersion;
    next.binary_version = Serialization::ShaderBinaryVersion;
    next.key_version = Serialization::PipelineKeyVersion;
    next.manifest_id = plan.manifest_id;
    next.profile_hash = plan.profile_hash;
    next.vendor_id = instance.GetVendorID();
    next.device_id = instance.GetDeviceID();
    next.driver_id = static_cast<u32>(instance.GetDriverID());
    next.driver_version = instance.GetDriverVersion();
    const auto uuid = instance.GetPipelineCacheUUID();
    std::copy_n(uuid.data(), next.pipeline_cache_uuid.size(), next.pipeline_cache_uuid.data());
    plan.next_state = next;

    const bool force = EmulatorSettings.IsPrecompileForce();
    const bool has_game_src = HasUsableGameSource(plan.game_dir, plan.fallback_exe);

    std::error_code ec;
    const auto vk_cache_sz = std::filesystem::file_size(vk_pipeline_file, ec);
    const bool vk_cache_ok = !ec && vk_cache_sz > 32u;

    if (force) {
        if (!has_game_src) {
            plan.reason = "RC_PRECOMPILE_FORCE requested, but game files (--app0) were not found";
            return plan;
        }
        plan.reset_disk_cache = true;
        plan.reset_vk_pipeline_cache = true;
        plan.run_stage1 = true;
        plan.run_stage2 = true;
        plan.reason = "Forced rebuild via RC_PRECOMPILE_FORCE=1";
        return plan;
    }

    if (!has_prev) {
        if (!has_game_src) {
            plan.reason = "Precompile skipped: game files (--app0) were not found";
            return plan;
        }
        plan.backup_pre_precompile = DirectoryHasCacheFiles(cache_dir);
        plan.reset_vk_pipeline_cache = true;
        plan.run_stage1 = true;
        plan.run_stage2 = true;
        plan.reason = plan.backup_pre_precompile ? "Initial precompile (backing up pre-existing cache)"
                                                 : "Initial precompile (empty cache)";
        return plan;
    }

    const bool profile_changed = prev.profile_hash != next.profile_hash;
    const bool shader_ver_changed =
        prev.meta_version != next.meta_version || prev.binary_version != next.binary_version;
    const bool manifest_changed = prev.manifest_id != next.manifest_id;
    const bool key_ver_changed = prev.key_version != next.key_version;
    const bool driver_changed = prev.vendor_id != next.vendor_id || prev.device_id != next.device_id ||
                                prev.driver_id != next.driver_id ||
                                prev.driver_version != next.driver_version ||
                                prev.pipeline_cache_uuid != next.pipeline_cache_uuid;

    if (profile_changed || shader_ver_changed || manifest_changed || key_ver_changed ||
        !prev.stage1_done) {
        if (!has_game_src) {
            plan.reason = "Shader rebuild needed, but game files (--app0) were not found";
            return plan;
        }
        if (manifest_changed) {
            plan.backup_manifest_change = true;
        } else if (profile_changed || shader_ver_changed || key_ver_changed) {
            plan.reset_disk_cache = true;
        } else {
            plan.stage1_was_partial = true;
        }
        plan.reset_vk_pipeline_cache =
            profile_changed || shader_ver_changed || manifest_changed || driver_changed ||
            !vk_cache_ok;
        plan.run_stage1 = true;
        plan.run_stage2 = true;
        if (profile_changed) {
            plan.reason = "GPU profile changed";
        } else if (shader_ver_changed) {
            plan.reason = "Shader binary/meta format version changed";
        } else if (manifest_changed) {
            plan.reason = "Shader manifest updated";
        } else if (key_ver_changed) {
            plan.reason = "Pipeline key format version changed";
        } else {
            plan.reason = "Resuming incomplete Stage 1 shader translation";
        }
        return plan;
    }

    if (driver_changed || !vk_cache_ok || !prev.stage2_done) {
        plan.run_stage1 = false;
        plan.run_stage2 = true;
        plan.reset_vk_pipeline_cache = driver_changed;
        plan.next_state.stage1_done = 1;
        if (driver_changed) {
            plan.reason = "GPU driver changed; rebuilding Vulkan pipeline cache";
        } else if (!vk_cache_ok) {
            plan.reason = "Vulkan pipeline cache missing; rebuilding pipelines";
        } else {
            plan.reason = "Resuming incomplete Stage 2 pipeline compilation";
        }
        return plan;
    }

    plan.reason = "Shader and Vulkan pipeline cache are up to date";
    return plan;
}

bool PrepareCacheDirectoriesForPlan(const PrecompilePlan& plan, std::string& out_error) {
    std::error_code ec;
    const auto parent = plan.cache_dir.parent_path();
    const auto serial_name = plan.cache_dir.filename();

    if (plan.backup_pre_precompile && std::filesystem::exists(plan.cache_dir, ec)) {
        auto backup = parent / serial_name;
        backup += ".pre-precompile";
        if (!std::filesystem::exists(backup, ec)) {
            std::filesystem::rename(plan.cache_dir, backup, ec);
            if (ec) {
                LOG_WARNING(Render_Vulkan, "Could not rename {} to {}: {}",
                            Common::FS::PathToUTF8String(plan.cache_dir),
                            Common::FS::PathToUTF8String(backup), ec.message());
                std::filesystem::remove_all(plan.cache_dir, ec);
            } else {
                LOG_INFO(Render_Vulkan, "Backed up pre-precompile user cache to {}",
                         Common::FS::PathToUTF8String(backup));
            }
        } else {
            std::filesystem::remove_all(plan.cache_dir, ec);
        }
    } else if (plan.backup_manifest_change && std::filesystem::exists(plan.cache_dir, ec)) {
        auto backup = parent / serial_name;
        backup += ".bak";
        std::filesystem::remove_all(backup, ec);
        std::filesystem::rename(plan.cache_dir, backup, ec);
        if (ec) {
            std::filesystem::remove_all(plan.cache_dir, ec);
        }
    } else if (plan.reset_disk_cache && std::filesystem::exists(plan.cache_dir, ec)) {
        std::filesystem::remove_all(plan.cache_dir, ec);
    }

    std::filesystem::create_directories(plan.cache_dir, ec);
    if (ec) {
        out_error = "Failed to create cache directory: " + ec.message();
        return false;
    }

    if (plan.reset_vk_pipeline_cache && std::filesystem::exists(plan.vk_pipeline_file, ec)) {
        std::filesystem::remove(plan.vk_pipeline_file, ec);
        std::filesystem::remove(plan.cache_dir / "precompile_skiplist.bin", ec);
    }

    return true;
}

bool RunPrecompileStage1(const PrecompilePlan& plan, const Vulkan::Instance& instance,
                         const Shader::Profile& profile, u32 worker_count,
                         PrecompileProgress& progress, std::string& out_error) {
    ShaderManifest manifest;
    if (!manifest.LoadFromFile(plan.manifest_path, out_error)) {
        return false;
    }

    progress.phase.store(PrecompilePhase::ScanningArchives, std::memory_order_release);
    progress.step_done.store(0, std::memory_order_relaxed);
    progress.step_total.store(static_cast<u32>(manifest.asset_hints.size()),
                              std::memory_order_relaxed);

    GameShaderIndex shader_index;
    ExtractorOptions ext_opts{
        .game_dir = plan.game_dir,
        .fallback_executable = plan.fallback_exe,
        .asset_hints = manifest.asset_hints,
        .fallback_full_scan = false,
        .cancel_flag = &progress.cancel_requested,
        .progress_cb =
            [&](u32 done, u32 total) {
                progress.step_total.store(total, std::memory_order_relaxed);
                progress.step_done.store(done, std::memory_order_relaxed);
            },
    };
    if (!shader_index.Build(ext_opts, out_error)) {
        return false;
    }

    // Check if any manifest program hash is missing after fast hinted extraction; if so, do a full
    // fallback discovery scan over layout.csv + patch archives.
    bool any_missing_code = false;
    for (const auto& prog : manifest.programs) {
        if (shader_index.Find(prog.pgm_hash, prog.hw_stage, prog.bin_type) == nullptr) {
            any_missing_code = true;
            break;
        }
    }
    if (any_missing_code && !progress.cancel_requested.load(std::memory_order_acquire)) {
        LOG_INFO(Render_Vulkan,
                 "Some manifest shaders were missing via asset hints; scanning layout/patch "
                 "archives");
        ext_opts.fallback_full_scan = true;
        if (!shader_index.Build(ext_opts, out_error)) {
            return false;
        }
    }
    if (progress.cancel_requested.load(std::memory_order_acquire)) {
        out_error = "Cancelled";
        return false;
    }

    // On GPUs lacking VK_EXT_depth_clip_control, track whether each Vertex permutation is drawn
    // with MinusWToW and/or ZeroToW so Stage 1 emits the exact emulate_depth_negative_one_to_one
    // variant(s) expected at runtime.
    const bool has_depth_clip_ctrl = instance.IsDepthClipControlSupported();
    tsl::robin_map<u64, u8> vs_clip_space_mask;
    if (!has_depth_clip_ctrl) {
        const size_t vs_idx = static_cast<size_t>(Shader::SwStage::Vertex);
        for (const auto& entry : manifest.gfx_pipelines) {
            const u64 h = entry.key.stage_hashes[vs_idx];
            if (h != 0) {
                vs_clip_space_mask[h] |=
                    entry.key.clip_space == AmdGpu::ClipSpace::MinusWToW ? u8{2} : u8{1};
            }
        }
    }

    // Normalize permutations for the target GPU's profile and deduplicate if vendor differences
    // (such as clip_distance_emulation == 0 on AMD/Intel) collapse two permutations into one.
    struct WorkItem {
        u32 manifest_perm_idx{};
        u32 program_idx{};
        u32 target_perm_idx{};
        u64 target_perm_hash{};
        u64 original_perm_hash{};
        bool emulate_depth_neg1_to_1{};
        std::vector<u8> normalized_spec_bytes{};
        std::vector<u8> post_spec_bytes{};
    };

    std::vector<std::vector<u32>> perms_by_prog(manifest.programs.size());
    for (u32 i = 0; i < manifest.perms.size(); ++i) {
        perms_by_prog[manifest.perms[i].program_idx].push_back(i);
    }

    std::vector<WorkItem> items;
    items.reserve(manifest.perms.size());
    tsl::robin_map<u64, u64> perm_hash_remap;
    perm_hash_remap.reserve(manifest.perms.size());
    tsl::robin_map<u64, u64> vs_emu_hash_remap;

    for (u32 p_idx = 0; p_idx < manifest.programs.size(); ++p_idx) {
        const auto& prog = manifest.programs[p_idx];
        auto& list = perms_by_prog[p_idx];
        std::sort(list.begin(), list.end(), [&](u32 a, u32 b) {
            return manifest.perms[a].perm_idx < manifest.perms[b].perm_idx;
        });

        struct KeptPerm {
            u64 target_hash{};
            std::vector<u8> spec_bytes{};
        };
        std::vector<KeptPerm> kept;
        for (const u32 mp_idx : list) {
            const auto& mp = manifest.perms[mp_idx];
            const u64 orig_hash = HashCombine(prog.pgm_hash, static_cast<u64>(mp.perm_idx));

            std::array<bool, 2> emu_modes = {false, false};
            u32 emu_count = 1;
            if (prog.hw_stage == Shader::HwStage::Vertex) {
                if (has_depth_clip_ctrl) {
                    emu_modes[0] = false;
                } else {
                    const auto it_mask = vs_clip_space_mask.find(orig_hash);
                    const u8 mask = it_mask != vs_clip_space_mask.end() ? it_mask->second : u8{1};
                    emu_count = 0;
                    if (mask & 1u) {
                        emu_modes[emu_count++] = false;
                    }
                    if (mask & 2u) {
                        emu_modes[emu_count++] = true;
                    }
                    if (emu_count == 0) {
                        emu_modes[emu_count++] = false;
                    }
                }
            }

            for (u32 ei = 0; ei < emu_count; ++ei) {
                const bool emu_depth = emu_modes[ei];
                Shader::StageSpecialization norm_spec = mp.spec;
                if (prog.hw_stage == Shader::HwStage::Fragment &&
                    !profile.needs_clip_distance_emulation) {
                    norm_spec.runtime_info.hw.fs.clip_distance_emulation = 0;
                }
                if (prog.hw_stage == Shader::HwStage::Vertex) {
                    norm_spec.runtime_info.hw.vs.emulate_depth_negative_one_to_one = emu_depth;
                }
                auto norm_bytes = ShaderManifest::SerializeSpec(norm_spec);

                u64 resolved_target_hash = 0;
                for (const auto& k : kept) {
                    if (k.spec_bytes == norm_bytes) {
                        resolved_target_hash = k.target_hash;
                        break;
                    }
                }
                if (resolved_target_hash == 0) {
                    const u32 target_idx = static_cast<u32>(kept.size());
                    resolved_target_hash = HashCombine(prog.pgm_hash, static_cast<u64>(target_idx));

                    WorkItem item{};
                    item.manifest_perm_idx = mp_idx;
                    item.program_idx = p_idx;
                    item.target_perm_idx = target_idx;
                    item.target_perm_hash = resolved_target_hash;
                    item.original_perm_hash = orig_hash;
                    item.emulate_depth_neg1_to_1 = emu_depth;
                    item.normalized_spec_bytes = norm_bytes;

                    kept.push_back(KeptPerm{
                        .target_hash = resolved_target_hash,
                        .spec_bytes = std::move(norm_bytes),
                    });
                    items.push_back(std::move(item));
                }

                if (ei == 0) {
                    perm_hash_remap[orig_hash] = resolved_target_hash;
                }
                if (prog.hw_stage == Shader::HwStage::Vertex && !has_depth_clip_ctrl) {
                    vs_emu_hash_remap[HashCombine(orig_hash, emu_depth ? 1ULL : 0ULL)] =
                        resolved_target_hash;
                }
            }
        }
    }

    WriteProfileBlob(plan.cache_dir, profile);

    // Save initial incomplete state before starting workers.
    PrecompileStateRecord state_in_prog = plan.next_state;
    state_in_prog.stage1_done = 0;
    state_in_prog.stage2_done = 0;
    SaveStateRecord(plan.cache_dir, state_in_prog);

    const u32 total_items = static_cast<u32>(items.size());
    progress.step_done.store(0, std::memory_order_relaxed);
    progress.step_total.store(total_items, std::memory_order_relaxed);
    progress.phase.store(PrecompilePhase::Stage1Spirv, std::memory_order_release);

    std::atomic<u32> next_idx{0};
    std::atomic<u32> missing_count{0};
    std::atomic<u32> failed_count{0};
    std::vector<u8> item_ok(items.size(), 0);

    const u32 n_threads = std::min<u32>(std::max<u32>(1u, worker_count),
                                        std::max<u32>(1u, total_items));
    {
        std::vector<std::jthread> workers;
        workers.reserve(n_threads);
        for (u32 w = 0; w < n_threads; ++w) {
            workers.emplace_back([&, w] {
                Common::SetCurrentThreadName(fmt::format("rc:precompile_spv_{}", w).c_str());
                Shader::Pools pools;
                Shader::Info new_info;
                Shader::StageSpecialization new_spec;
                std::vector<u32> spv;
                std::string local_err;

                for (;;) {
                    if (progress.cancel_requested.load(std::memory_order_relaxed)) {
                        break;
                    }
                    const u32 idx = next_idx.fetch_add(1u, std::memory_order_relaxed);
                    if (idx >= total_items) {
                        break;
                    }

                    auto& item = items[idx];
                    const auto& prog = manifest.programs[item.program_idx];
                    const auto& mp = manifest.perms[item.manifest_perm_idx];

                    if (plan.stage1_was_partial &&
                        IsResumeEntryValid(plan.cache_dir, prog.pgm_hash, item.target_perm_idx,
                                           item.target_perm_hash, item.normalized_spec_bytes)) {
                        item.post_spec_bytes = item.normalized_spec_bytes;
                        item_ok[idx] = 1;
                        progress.step_done.fetch_add(1u, std::memory_order_relaxed);
                        continue;
                    }

                    const auto* blob =
                        shader_index.Find(prog.pgm_hash, prog.hw_stage, prog.bin_type);
                    if (!blob) {
                        missing_count.fetch_add(1u, std::memory_order_relaxed);
                        progress.step_done.fetch_add(1u, std::memory_order_relaxed);
                        continue;
                    }

                    ManifestPermEntry norm_perm = mp;
                    if (prog.hw_stage == Shader::HwStage::Fragment &&
                        !profile.needs_clip_distance_emulation) {
                        norm_perm.spec.runtime_info.hw.fs.clip_distance_emulation = 0;
                    }
                    if (prog.hw_stage == Shader::HwStage::Vertex) {
                        norm_perm.spec.runtime_info.hw.vs.emulate_depth_negative_one_to_one =
                            item.emulate_depth_neg1_to_1;
                    }

                    if (!ReplayTranslateToSpirv(*blob, prog, norm_perm, profile, pools, new_info,
                                                new_spec, spv, local_err)) {
                        failed_count.fetch_add(1u, std::memory_order_relaxed);
                        progress.step_done.fetch_add(1u, std::memory_order_relaxed);
                        continue;
                    }

                    item.post_spec_bytes = ShaderManifest::SerializeSpec(new_spec);
                    WriteStage1ShaderFiles(plan.cache_dir, prog.pgm_hash, item.target_perm_idx,
                                           item.target_perm_hash, new_info, new_spec, spv);
                    item_ok[idx] = 1;
                    progress.step_done.fetch_add(1u, std::memory_order_relaxed);
                }
            });
        }
    }

    // Deduplicate any post-translation permutations that collapsed identically under the target GPU's
    // active Shader::Profile so Stage 2 never sees duplicate specs on distinct permutation indices.
    tsl::robin_map<u64, u64> post_hash_redirect;
    {
        u32 cur_prog = std::numeric_limits<u32>::max();
        std::vector<size_t> prog_kept_indices;
        for (size_t i = 0; i < items.size(); ++i) {
            if (item_ok[i] == 0) {
                continue;
            }
            if (items[i].program_idx != cur_prog) {
                cur_prog = items[i].program_idx;
                prog_kept_indices.clear();
            }
            bool dup = false;
            for (const size_t ki : prog_kept_indices) {
                if (items[ki].post_spec_bytes == items[i].post_spec_bytes) {
                    post_hash_redirect[items[i].target_perm_hash] = items[ki].target_perm_hash;
                    item_ok[i] = 0;
                    std::error_code ec_rm;
                    const u64 pgm_hash = manifest.programs[cur_prog].pgm_hash;
                    std::filesystem::remove(
                        plan.cache_dir /
                            fmt::format("{:#018x}_{}.spv", pgm_hash, items[i].target_perm_idx),
                        ec_rm);
                    std::filesystem::remove(
                        plan.cache_dir / fmt::format("{:#018x}.meta", items[i].target_perm_hash),
                        ec_rm);
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                prog_kept_indices.push_back(i);
            }
        }
        if (!post_hash_redirect.empty()) {
            for (auto it = perm_hash_remap.begin(); it != perm_hash_remap.end(); ++it) {
                if (const auto rit = post_hash_redirect.find(it->second);
                    rit != post_hash_redirect.end()) {
                    it.value() = rit->second;
                }
            }
            for (auto it = vs_emu_hash_remap.begin(); it != vs_emu_hash_remap.end(); ++it) {
                if (const auto rit = post_hash_redirect.find(it->second);
                    rit != post_hash_redirect.end()) {
                    it.value() = rit->second;
                }
            }
        }
    }

    tsl::robin_set<u64> ready_perm_hashes;
    ready_perm_hashes.reserve(items.size());
    for (size_t i = 0; i < items.size(); ++i) {
        if (item_ok[i] != 0) {
            ready_perm_hashes.insert(items[i].target_perm_hash);
        }
    }

    // Emit pipeline keys for all complete shader groups present on disk (so partial runs are still
    // warmable by WarmUp / Stage 2).
    tsl::robin_set<u64> emitted_gfx_keys;
    emitted_gfx_keys.reserve(manifest.gfx_pipelines.size());
    for (const auto& entry : manifest.gfx_pipelines) {
        Vulkan::GraphicsPipelineKey key = entry.key;
        bool all_stages_ready = true;
        for (size_t s = 0; s < Vulkan::MaxShaderStages; ++s) {
            if (key.stage_hashes[s] == 0) {
                continue;
            }
            u64 resolved = 0;
            bool found = false;
            if (s == static_cast<size_t>(Shader::SwStage::Vertex) && !has_depth_clip_ctrl) {
                const u64 emu_key = HashCombine(
                    key.stage_hashes[s],
                    key.clip_space == AmdGpu::ClipSpace::MinusWToW ? 1ULL : 0ULL);
                if (const auto eit = vs_emu_hash_remap.find(emu_key);
                    eit != vs_emu_hash_remap.end()) {
                    resolved = eit->second;
                    found = true;
                }
            }
            if (!found) {
                const auto it = perm_hash_remap.find(key.stage_hashes[s]);
                if (it != perm_hash_remap.end()) {
                    resolved = it->second;
                    found = true;
                }
            }
            if (!found || !ready_perm_hashes.contains(resolved)) {
                all_stages_ready = false;
                break;
            }
            key.stage_hashes[s] = resolved;
        }
        if (!all_stages_ready) {
            continue;
        }
        ClampKeySamplesForInstance(key, instance);
        const u64 key_hash = XXH3_64bits(&key, sizeof(key));
        if (emitted_gfx_keys.insert(key_hash).second) {
            WriteGraphicsKeyFile(plan.cache_dir, key, key_hash);
        }
    }

    tsl::robin_set<u64> emitted_cs_keys;
    emitted_cs_keys.reserve(manifest.cs_pipelines.size());
    for (const auto& entry : manifest.cs_pipelines) {
        const u64 orig_hash = HashCombine(entry.pgm_hash, static_cast<u64>(entry.perm_idx));
        const auto it = perm_hash_remap.find(orig_hash);
        if (it == perm_hash_remap.end() || !ready_perm_hashes.contains(it->second)) {
            continue;
        }
        if (emitted_cs_keys.insert(it->second).second) {
            WriteComputeKeyFile(plan.cache_dir, it->second);
        }
    }

    const bool cancelled = progress.cancel_requested.load(std::memory_order_acquire);
    LOG_INFO(Render_Vulkan,
             "Precompile Stage 1 {}: {}/{} shaders materialized (missing={}, failed={}, "
             "gfx_keys={}, cs_keys={})",
             cancelled ? "cancelled" : "completed", ready_perm_hashes.size(), total_items,
             missing_count.load(), failed_count.load(), emitted_gfx_keys.size(),
             emitted_cs_keys.size());

    if (!cancelled) {
        PrecompileStateRecord done_state = plan.next_state;
        done_state.stage1_done = 1;
        done_state.stage2_done = 0;
        SaveStateRecord(plan.cache_dir, done_state);
        return true;
    }

    out_error = "Cancelled";
    return false;
}

} // namespace VideoCore::Precompile
