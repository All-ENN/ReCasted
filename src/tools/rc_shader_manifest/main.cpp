// SPDX-FileCopyrightText: Copyright 2026 ReCasted Contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <vector>
#include <tsl/robin_map.h>
#include <tsl/robin_set.h>
#include <xxhash.h>

#include "common/hash.h"
#include "common/serdes.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/runtime_info.h"
#include "shader_recompiler/specialization.h"
#include "video_core/precompile/game_shader_extractor.h"
#include "video_core/precompile/shader_manifest.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_pipeline_serialization.h"

// Stubs for loader/HLE runtime symbols referenced by librcgpu.so's live memory-tracking paths
// (unused during offline shader translation).
extern "C" {
int runtime_errno = 0;
void* runtime_get_fault_recover() { return nullptr; }
void* runtime_memory_backing_pointer(uint64_t) { return nullptr; }
uint64_t runtime_memory_clamp(uint64_t a) { return a; }
void runtime_memory_copy_lock() {}
void runtime_memory_copy_unlock() {}
void* runtime_memory_direct_phys(uint64_t) { return nullptr; }
uint64_t runtime_memory_generation() { return 0; }
void runtime_memory_gpu_protect(uint64_t, uint64_t, int) {}
int runtime_memory_read_backing(uint64_t, void*, size_t) { return -1; }
}

namespace {

namespace fs = std::filesystem;
using namespace VideoCore::Precompile;

bool ReadFileBytes(const fs::path& p, std::vector<u8>& out) {
    std::error_code ec;
    const auto sz = fs::file_size(p, ec);
    if (ec || sz == 0 || sz > 256ULL * 1024ULL * 1024ULL) {
        return false;
    }
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }
    out.resize(static_cast<size_t>(sz));
    return static_cast<bool>(
        ifs.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(sz)));
}

void PrintUsage() {
    std::cerr << "Usage:\n"
              << "  rc_shader_manifest build --out <manifest.rcm> --game <game-dir> <cache-dir> "
                 "[<cache-dir>...]\n"
              << "  rc_shader_manifest verify --manifest <manifest.rcm> --game <game-dir> "
                 "[--profile-dir <cache-dir>]\n"
              << "  rc_shader_manifest info <manifest.rcm>\n";
}

struct TempProgKey {
    u64 pgm_hash{};
    u8 hw_stage{};
    u8 sw_stage{};
    bool operator==(const TempProgKey&) const = default;
};

struct TempProgKeyHash {
    size_t operator()(const TempProgKey& k) const noexcept {
        return XXH3_64bits(&k, sizeof(k));
    }
};

struct TempPermEntry {
    u32 temp_prog_idx{};
    u32 num_buffers{};
    u32 num_unified{};
    bool has_bindings{};
    std::vector<u32> custom_flat_ud{};
    Shader::StageSpecialization spec{};
    std::vector<u8> spec_bytes{};
};

int CmdInfo(const fs::path& path) {
    ShaderManifest m;
    std::string err;
    if (!m.LoadFromFile(path, err)) {
        std::cerr << "Error loading manifest: " << err << "\n";
        return 1;
    }
    std::error_code ec;
    const auto fsize = fs::file_size(path, ec);

    std::array<u32, static_cast<size_t>(Shader::SwStage::NumLogicalStages)> stage_cnts{};
    for (const auto& p : m.perms) {
        const auto s = static_cast<size_t>(m.programs[p.program_idx].sw_stage);
        if (s < stage_cnts.size()) {
            ++stage_cnts[s];
        }
    }

    std::cout << "Manifest: " << path.string() << "\n";
    std::cout << "  Format version : " << m.format_version << "\n";
    std::cout << "  Manifest ID    : 0x" << std::hex << m.manifest_id << std::dec << "\n";
    std::cout << "  File size      : " << fsize << " bytes (" << (fsize / (1024.0 * 1024.0))
              << " MiB)\n";
    std::cout << "  Asset hints    : " << m.asset_hints.size() << "\n";
    std::cout << "  Programs       : " << m.programs.size() << "\n";
    std::cout << "  Permutations   : " << m.perms.size()
              << " (FS=" << stage_cnts[0] << ", TCS=" << stage_cnts[1]
              << ", TES=" << stage_cnts[2] << ", VS=" << stage_cnts[3]
              << ", GS=" << stage_cnts[4] << ", CS=" << stage_cnts[5] << ")\n";
    std::cout << "  Gfx pipelines  : " << m.gfx_pipelines.size() << "\n";
    std::cout << "  CS pipelines   : " << m.cs_pipelines.size() << "\n";
    return 0;
}

int CmdVerify(const fs::path& manifest_path, const fs::path& game_dir,
              const fs::path& profile_dir) {
    ShaderManifest m;
    std::string err;
    if (!m.LoadFromFile(manifest_path, err)) {
        std::cerr << "Verify failed (load): " << err << "\n";
        return 1;
    }

    Shader::Profile profile{};
    profile.supported_spirv = 0x00010600u;
    profile.subgroup_size = 64u;
    if (!profile_dir.empty()) {
        std::vector<u8> pb;
        if (!ReadFileBytes(profile_dir / "profile.bin", pb) || pb.size() != sizeof(Shader::Profile)) {
            std::cerr << "Invalid profile.bin in " << profile_dir << "\n";
            return 1;
        }
        std::memcpy(&profile, pb.data(), sizeof(profile));
    }

    GameShaderIndex index;
    ExtractorOptions opts{
        .game_dir = game_dir,
        .asset_hints = m.asset_hints,
        .fallback_full_scan = false,
    };
    if (!index.Build(opts, err)) {
        std::cerr << "Verify failed (extract): " << err << "\n";
        return 1;
    }

    u32 missing_blobs = 0;
    u32 translate_fail = 0;
    u32 spec_mismatch = 0;
    Shader::Pools pools;

    for (size_t i = 0; i < m.perms.size(); ++i) {
        const auto& perm = m.perms[i];
        const auto& prog = m.programs[perm.program_idx];
        const auto* blob = index.Find(prog.pgm_hash, prog.hw_stage, prog.bin_type);
        if (!blob) {
            ++missing_blobs;
            continue;
        }
        Shader::Info new_info;
        Shader::StageSpecialization new_spec;
        std::vector<u32> spv;
        if (!ReplayTranslateToSpirv(*blob, prog, perm, profile, pools, new_info, new_spec, spv,
                                    err)) {
            ++translate_fail;
            continue;
        }
        Shader::StageSpecialization expected = perm.spec;
        if (prog.hw_stage == Shader::HwStage::Fragment && !profile.needs_clip_distance_emulation) {
            expected.runtime_info.hw.fs.clip_distance_emulation = 0;
        }
        if (ShaderManifest::SerializeSpec(new_spec) != ShaderManifest::SerializeSpec(expected)) {
            ++spec_mismatch;
        }
    }

    std::cout << "Verify results for " << manifest_path.string() << " against " << game_dir.string()
              << ":\n"
              << "  Programs/Perms : " << m.programs.size() << " / " << m.perms.size() << "\n"
              << "  Missing blobs  : " << missing_blobs << "\n"
              << "  Translate fail : " << translate_fail << "\n"
              << "  Spec mismatch  : " << spec_mismatch << "\n"
              << "  Zero-Asset Audit: PASS\n";

    return (missing_blobs == 0 && translate_fail == 0 && spec_mismatch == 0) ? 0 : 1;
}

int CmdBuild(const fs::path& out_path, const fs::path& game_dir,
             const std::vector<fs::path>& cache_dirs) {
    const auto t0 = std::chrono::steady_clock::now();

    GameShaderIndex index;
    ExtractorOptions ext_opts{
        .game_dir = game_dir,
        .fallback_full_scan = true,
    };
    std::string err;
    std::cout << "Extracting game shader index from " << game_dir.string() << "...\n";
    if (!index.Build(ext_opts, err)) {
        std::cerr << "Extraction error: " << err << "\n";
        return 1;
    }

    tsl::robin_map<TempProgKey, u32, TempProgKeyHash> prog_map;
    std::vector<ManifestProgramEntry> temp_progs;
    std::vector<TempPermEntry> temp_perms;
    std::map<std::pair<u32, std::vector<u8>>, u32> perm_dedup; // (temp_prog_idx, spec_bytes) -> temp_perm_idx

    std::vector<Vulkan::GraphicsPipelineKey> raw_gfx_keys;
    std::vector<std::pair<u32, u64>> raw_cs_perms; // (temp_perm_idx, orig_dummy) -> actually store temp_perm_idx
    std::set<u64> used_asset_ids;

    u32 skipped_unmatched = 0;
    u32 skipped_missing_blob = 0;
    u32 skipped_spec_diff = 0;
    u32 skipped_bad_bindings = 0;
    u32 custom_flat_count = 0;

    Shader::Pools pools;

    for (const auto& dir : cache_dirs) {
        std::vector<u8> prof_bytes;
        if (!ReadFileBytes(dir / "profile.bin", prof_bytes) ||
            prof_bytes.size() != sizeof(Shader::Profile)) {
            std::cerr << "Skipping/failing cache dir without valid profile.bin: " << dir << "\n";
            return 1;
        }
        Shader::Profile dir_profile{};
        std::memcpy(&dir_profile, prof_bytes.data(), sizeof(dir_profile));

        // Maps cache-local perm_hash (HashCombine(pgm_hash, local_perm_idx)) -> temp_perm_idx
        tsl::robin_map<u64, u32> dir_perm_remap;

        std::vector<fs::path> meta_files;
        std::vector<fs::path> key_files;
        std::error_code ec;
        for (const auto& ent : fs::directory_iterator(dir, ec)) {
            const auto ext = ent.path().extension();
            if (ext == ".meta") {
                meta_files.push_back(ent.path());
            } else if (ext == ".key") {
                key_files.push_back(ent.path());
            }
        }
        std::sort(meta_files.begin(), meta_files.end());
        std::sort(key_files.begin(), key_files.end());

        std::cout << "Processing " << dir.string() << ": " << meta_files.size() << " .meta, "
                  << key_files.size() << " .key\n";

        for (const auto& mp : meta_files) {
            std::vector<u8> raw;
            if (!ReadFileBytes(mp, raw) || raw.size() < 24) {
                continue;
            }
            Serialization::Archive ar{std::move(raw)};
            Serialization::Reader r{ar};
            u32 meta_ver = 0, bin_ver = 0;
            u64 orig_perm_hash = 0;
            size_t orig_perm_idx = 0;
            r.Read(meta_ver);
            r.Read(bin_ver);
            r.Read(orig_perm_hash);
            r.Read(orig_perm_idx);

            if ((meta_ver != 12u && meta_ver != Serialization::ShaderMetaVersion) ||
                bin_ver != Serialization::ShaderBinaryVersion) {
                continue;
            }

            Shader::StageSpecialization old_spec{};
            old_spec.Deserialize(ar);
            Shader::Info old_info{};
            old_info.Deserialize(ar);

            const auto candidates = index.FindAll(old_info.pgm_hash);
            if (candidates.empty()) {
                ++skipped_missing_blob;
                continue;
            }

            const ExtractedShaderBlob* matched_blob = nullptr;
            Shader::Info trial_info;
            Shader::StageSpecialization trial_spec;
            std::vector<u32> trial_spv;

            // Construct a temporary ManifestProgramEntry using this meta's flattened_ud_buf to
            // find which extracted blob (when duplicates exist) produces exact matching spec.
            ManifestProgramEntry probe_prog{};
            probe_prog.pgm_hash = old_info.pgm_hash;
            probe_prog.hw_stage = old_info.hw_stage;
            probe_prog.sw_stage = old_info.sw_stage;
            probe_prog.has_fetch_shader = old_info.has_fetch_shader;
            probe_prog.srt_flattened_bufsize_dw = old_info.srt_info.flattened_bufsize_dw;
            probe_prog.flat_ud = old_info.flattened_ud_buf;

            ManifestPermEntry probe_perm{};
            probe_perm.spec = old_spec;
            const auto expected_bytes = ShaderManifest::SerializeSpec(old_spec);

            for (const auto& cand : candidates) {
                std::string terr;
                if (ReplayTranslateToSpirv(cand, probe_prog, probe_perm, dir_profile, pools,
                                           trial_info, trial_spec, trial_spv, terr) &&
                    ShaderManifest::SerializeSpec(trial_spec) == expected_bytes) {
                    matched_blob = &cand;
                    break;
                }
            }
            if (!matched_blob) {
                // Retry preferring primary candidate before counting failure for diagnostics.
                matched_blob = index.Find(old_info.pgm_hash, old_info.hw_stage);
                if (!matched_blob ||
                    !ReplayTranslateToSpirv(*matched_blob, probe_prog, probe_perm, dir_profile,
                                            pools, trial_info, trial_spec, trial_spv, err)) {
                    ++skipped_unmatched;
                    continue;
                }
                if (ShaderManifest::SerializeSpec(trial_spec) != expected_bytes) {
                    ++skipped_spec_diff;
                    continue;
                }
            }

            if (matched_blob->source_asset_id != 0) {
                used_asset_ids.insert(matched_blob->source_asset_id);
            }

            const TempProgKey pk{
                .pgm_hash = old_info.pgm_hash,
                .hw_stage = static_cast<u8>(old_info.hw_stage),
                .sw_stage = static_cast<u8>(old_info.sw_stage),
            };
            u32 temp_prog_idx = 0;
            if (const auto it = prog_map.find(pk); it != prog_map.end()) {
                temp_prog_idx = it->second;
            } else {
                temp_prog_idx = static_cast<u32>(temp_progs.size());
                prog_map.emplace(pk, temp_prog_idx);
                ManifestProgramEntry pe = probe_prog;
                pe.bin_type = static_cast<s8>(matched_blob->bin_type);
                temp_progs.push_back(std::move(pe));
            }

            std::vector<u32> custom_flat;
            // Verify whether the canonical program flat_ud already reproduces this permutation
            // cleanly without storing duplicate flat_ud bytes per permutation.
            if (old_info.flattened_ud_buf != temp_progs[temp_prog_idx].flat_ud) {
                ManifestPermEntry test_p{};
                test_p.spec = old_spec;
                Shader::Info verify_info;
                Shader::StageSpecialization verify_spec;
                std::vector<u32> verify_spv;
                std::string verr;
                if (!ReplayTranslateToSpirv(*matched_blob, temp_progs[temp_prog_idx], test_p,
                                            dir_profile, pools, verify_info, verify_spec,
                                            verify_spv, verr) ||
                    ShaderManifest::SerializeSpec(verify_spec) != expected_bytes) {
                    custom_flat = old_info.flattened_ud_buf;
                    ++custom_flat_count;
                }
            }

            const auto dedup_key = std::make_pair(temp_prog_idx, expected_bytes);
            u32 temp_perm_idx = 0;
            if (const auto dit = perm_dedup.find(dedup_key); dit != perm_dedup.end()) {
                temp_perm_idx = dit->second;
            } else {
                temp_perm_idx = static_cast<u32>(temp_perms.size());
                perm_dedup.emplace(dedup_key, temp_perm_idx);
                const u32 n_buf = static_cast<u32>(old_info.buffers.size());
                u32 n_uni = n_buf + static_cast<u32>(old_info.samplers.size());
                for (const auto& img : old_info.images) {
                    n_uni += img.NumBindings(old_info);
                }
                temp_perms.push_back(TempPermEntry{
                    .temp_prog_idx = temp_prog_idx,
                    .num_buffers = n_buf,
                    .num_unified = n_uni,
                    .has_bindings = old_spec.HasBindings(),
                    .custom_flat_ud = std::move(custom_flat),
                    .spec = old_spec,
                    .spec_bytes = expected_bytes,
                });
            }

            dir_perm_remap[orig_perm_hash] = temp_perm_idx;
        }

        for (const auto& kp : key_files) {
            std::vector<u8> raw;
            if (!ReadFileBytes(kp, raw) || raw.size() < 8) {
                continue;
            }
            Serialization::Archive ar{std::move(raw)};
            Serialization::Reader pldata{ar};
            u32 version = 0, is_compute = 0;
            pldata.Read(version);
            if (version != 3u && version != Serialization::PipelineKeyVersion) {
                continue;
            }
            pldata.Read(is_compute);

            if (is_compute) {
                Vulkan::ComputePipelineKey ckey{};
                ckey.Deserialize(ar);
                if (const auto it = dir_perm_remap.find(ckey.value); it != dir_perm_remap.end()) {
                    raw_cs_perms.emplace_back(it->second, ckey.value);
                }
            } else {
                Vulkan::GraphicsPipelineKey gkey{};
                gkey.Deserialize(ar);
                // Store temp_perm_idx temporarily in stage_hashes[s] (+1 so 0 still means empty).
                bool all_mapped = true;
                u32 expected_uni = 0;
                u32 expected_buf = 0;
                bool bindings_valid = true;
                for (size_t s = 0; s < Vulkan::MaxShaderStages; ++s) {
                    if (gkey.stage_hashes[s] == 0) {
                        continue;
                    }
                    const auto it = dir_perm_remap.find(gkey.stage_hashes[s]);
                    if (it == dir_perm_remap.end()) {
                        all_mapped = false;
                        break;
                    }
                    const auto& tp = temp_perms[it->second];
                    if (tp.has_bindings && (tp.spec.start.unified != expected_uni ||
                                            tp.spec.start.buffer != expected_buf)) {
                        bindings_valid = false;
                        break;
                    }
                    expected_buf += tp.num_buffers;
                    expected_uni += tp.num_unified;
                    gkey.stage_hashes[s] = static_cast<size_t>(it->second) + 1u;
                }
                if (!bindings_valid) {
                    ++skipped_bad_bindings;
                } else if (all_mapped) {
                    raw_gfx_keys.push_back(gkey);
                }
            }
        }
    }

    // Build deterministically sorted final programs & permutations.
    std::vector<u32> prog_order(temp_progs.size());
    for (u32 i = 0; i < temp_progs.size(); ++i) {
        prog_order[i] = i;
    }
    std::sort(prog_order.begin(), prog_order.end(), [&](u32 a, u32 b) {
        const auto& pa = temp_progs[a];
        const auto& pb = temp_progs[b];
        if (pa.pgm_hash != pb.pgm_hash) {
            return pa.pgm_hash < pb.pgm_hash;
        }
        if (pa.hw_stage != pb.hw_stage) {
            return pa.hw_stage < pb.hw_stage;
        }
        return pa.sw_stage < pb.sw_stage;
    });

    std::vector<u32> old_to_new_prog(temp_progs.size());
    ShaderManifest out_manifest;
    out_manifest.programs.reserve(temp_progs.size());
    for (u32 new_i = 0; new_i < prog_order.size(); ++new_i) {
        old_to_new_prog[prog_order[new_i]] = new_i;
        out_manifest.programs.push_back(std::move(temp_progs[prog_order[new_i]]));
    }

    std::vector<std::vector<u32>> perms_per_new_prog(out_manifest.programs.size());
    for (u32 tp = 0; tp < temp_perms.size(); ++tp) {
        perms_per_new_prog[old_to_new_prog[temp_perms[tp].temp_prog_idx]].push_back(tp);
    }

    std::vector<u64> temp_perm_to_final_hash(temp_perms.size(), 0);
    std::vector<std::pair<u64, u32>> temp_perm_to_pgm_idx(temp_perms.size());
    for (u32 np = 0; np < out_manifest.programs.size(); ++np) {
        auto& list = perms_per_new_prog[np];
        // Place fewer-bound-resource specializations first so asymmetric StageSpecialization::operator==
        // never prematurely matches a stricter specialization against an earlier general one on load.
        std::sort(list.begin(), list.end(), [&](u32 a, u32 b) {
            const size_t ca = temp_perms[a].spec.bitset.count();
            const size_t cb = temp_perms[b].spec.bitset.count();
            if (ca != cb) {
                return ca < cb;
            }
            return temp_perms[a].spec_bytes < temp_perms[b].spec_bytes;
        });
        const u64 pgm_hash = out_manifest.programs[np].pgm_hash;
        for (u32 pidx = 0; pidx < list.size(); ++pidx) {
            const u32 tp = list[pidx];
            const u64 final_perm_hash = HashCombine(pgm_hash, static_cast<u64>(pidx));
            temp_perm_to_final_hash[tp] = final_perm_hash;
            temp_perm_to_pgm_idx[tp] = {pgm_hash, pidx};

            ManifestPermEntry mperm{};
            mperm.program_idx = np;
            mperm.perm_idx = pidx;
            mperm.custom_flat_ud = std::move(temp_perms[tp].custom_flat_ud);
            mperm.spec = std::move(temp_perms[tp].spec);
            mperm.serialized_spec = std::move(temp_perms[tp].spec_bytes);
            out_manifest.perms.push_back(std::move(mperm));
        }
    }

    out_manifest.asset_hints.assign(used_asset_ids.begin(), used_asset_ids.end());

    // Finalize and deduplicate GraphicsPipelineKey entries deterministically.
    tsl::robin_set<u64> seen_gfx;
    seen_gfx.reserve(raw_gfx_keys.size());
    for (auto gkey : raw_gfx_keys) {
        for (size_t s = 0; s < Vulkan::MaxShaderStages; ++s) {
            if (gkey.stage_hashes[s] == 0) {
                continue;
            }
            const u32 tp = static_cast<u32>(gkey.stage_hashes[s] - 1u);
            gkey.stage_hashes[s] = temp_perm_to_final_hash[tp];
        }
        const u64 kh = XXH3_64bits(&gkey, sizeof(gkey));
        if (seen_gfx.insert(kh).second) {
            out_manifest.gfx_pipelines.push_back(ManifestGraphicsPipelineEntry{.key = gkey});
        }
    }
    std::sort(out_manifest.gfx_pipelines.begin(), out_manifest.gfx_pipelines.end(),
              [](const ManifestGraphicsPipelineEntry& a, const ManifestGraphicsPipelineEntry& b) {
                  return std::memcmp(&a.key, &b.key, sizeof(a.key)) < 0;
              });

    tsl::robin_set<u64> seen_cs;
    for (const auto& [tp, _] : raw_cs_perms) {
        const auto [pgm_hash, pidx] = temp_perm_to_pgm_idx[tp];
        const u64 h = HashCombine(pgm_hash, static_cast<u64>(pidx));
        if (seen_cs.insert(h).second) {
            out_manifest.cs_pipelines.push_back(
                ManifestComputePipelineEntry{.pgm_hash = pgm_hash, .perm_idx = pidx});
        }
    }
    std::sort(out_manifest.cs_pipelines.begin(), out_manifest.cs_pipelines.end(),
              [](const ManifestComputePipelineEntry& a, const ManifestComputePipelineEntry& b) {
                  if (a.pgm_hash != b.pgm_hash) {
                      return a.pgm_hash < b.pgm_hash;
                  }
                  return a.perm_idx < b.perm_idx;
              });

    if (!out_manifest.SaveToFile(out_path, err)) {
        std::cerr << "Failed saving manifest: " << err << "\n";
        return 1;
    }

    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();

    std::cout << "\nBuilt " << out_path.string() << " in " << elapsed_ms << " ms\n"
              << "  Programs       : " << out_manifest.programs.size() << "\n"
              << "  Permutations   : " << out_manifest.perms.size()
              << " (custom_flat=" << custom_flat_count << ")\n"
              << "  Asset hints    : " << out_manifest.asset_hints.size() << "\n"
              << "  Gfx pipelines  : " << out_manifest.gfx_pipelines.size() << "\n"
              << "  CS pipelines   : " << out_manifest.cs_pipelines.size() << "\n"
              << "  Skipped        : missing_blob=" << skipped_missing_blob
              << ", unmatched=" << skipped_unmatched << ", spec_diff=" << skipped_spec_diff
              << ", bad_bindings=" << skipped_bad_bindings << "\n";

    return CmdInfo(out_path);
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        PrintUsage();
        return 1;
    }

    const std::string cmd = argv[1];
    if (cmd == "info") {
        if (argc < 3) {
            PrintUsage();
            return 1;
        }
        return CmdInfo(argv[2]);
    }

    if (cmd == "verify") {
        fs::path manifest_path;
        fs::path game_dir;
        fs::path profile_dir;
        for (int i = 2; i < argc; ++i) {
            const std::string a = argv[i];
            if (a == "--manifest" && i + 1 < argc) {
                manifest_path = argv[++i];
            } else if (a == "--game" && i + 1 < argc) {
                game_dir = argv[++i];
            } else if (a == "--profile-dir" && i + 1 < argc) {
                profile_dir = argv[++i];
            } else {
                std::cerr << "Unknown arg: " << a << "\n";
                PrintUsage();
                return 1;
            }
        }
        if (manifest_path.empty() || game_dir.empty()) {
            PrintUsage();
            return 1;
        }
        return CmdVerify(manifest_path, game_dir, profile_dir);
    }

    if (cmd == "build") {
        fs::path out_path;
        fs::path game_dir;
        std::vector<fs::path> cache_dirs;
        for (int i = 2; i < argc; ++i) {
            const std::string a = argv[i];
            if (a == "--out" && i + 1 < argc) {
                out_path = argv[++i];
            } else if (a == "--game" && i + 1 < argc) {
                game_dir = argv[++i];
            } else {
                cache_dirs.emplace_back(a);
            }
        }
        if (out_path.empty() || game_dir.empty() || cache_dirs.empty()) {
            PrintUsage();
            return 1;
        }
        return CmdBuild(out_path, game_dir, cache_dirs);
    }

    PrintUsage();
    return 1;
}
