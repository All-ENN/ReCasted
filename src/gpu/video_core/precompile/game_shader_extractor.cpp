// SPDX-FileCopyrightText: Copyright 2026 ReCasted Contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/precompile/game_shader_extractor.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <fstream>
#include <limits>
#include <unordered_set>
#include <miniz.h>

#include "common/logging/log.h"
#include "common/path_util.h"
#include "video_core/amdgpu/regs_shader.h"

namespace VideoCore::Precompile {
namespace {

constexpr u32 kOrbShdrToken = 0xBEEB03FFu;
constexpr u32 kTocMagic = 0x77AF12AFu;
constexpr u32 kDat1Magic = 0x44415431u; // "1TAD" in little-endian memory
constexpr u32 kSelfMagic = 0x1D3D154Fu;
constexpr u32 kElfMagic = 0x464C457Fu; // "\x7fELF"

constexpr u32 kSecArchives = 0x398ABFF0u;
constexpr u32 kSecAssetIds = 0x506D7B8Au;
constexpr u32 kSecAssetMeta = 0x65BCF461u;
constexpr u32 kSecReplicas = 0xDCD720B5u;

constexpr size_t kChunkHeaderSize = 36u;
constexpr size_t kMaxSaneFileSize = 512ULL * 1024ULL * 1024ULL;

template <typename T>
bool ReadPod(std::span<const u8> buf, size_t offset, T& out) noexcept {
    if (offset > buf.size() || sizeof(T) > buf.size() - offset) {
        return false;
    }
    std::memcpy(&out, buf.data() + offset, sizeof(T));
    return true;
}

bool ReadWholeFile(const std::filesystem::path& path, std::vector<u8>& out,
                   std::string& out_error) {
    std::error_code ec;
    const auto sz = std::filesystem::file_size(path, ec);
    if (ec || sz == 0 || sz > kMaxSaneFileSize) {
        out_error = "Invalid or unreadable file: " + Common::FS::PathToUTF8String(path);
        return false;
    }
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        out_error = "Failed to open file: " + Common::FS::PathToUTF8String(path);
        return false;
    }
    out.resize(static_cast<size_t>(sz));
    if (!ifs.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(sz))) {
        out.clear();
        out_error = "Failed while reading file: " + Common::FS::PathToUTF8String(path);
        return false;
    }
    return true;
}

bool InflateTruncatedZlib(std::span<const u8> src, u32 expected_size, std::vector<u8>& dst) {
    dst.resize(expected_size);
    mz_stream zs{};
    zs.next_in = src.data();
    zs.avail_in = static_cast<u32>(src.size());
    zs.next_out = dst.data();
    zs.avail_out = expected_size;

    if (mz_inflateInit(&zs) != MZ_OK) {
        dst.clear();
        return false;
    }
    const int rc = mz_inflate(&zs, MZ_SYNC_FLUSH);
    const mz_ulong total_out = zs.total_out;
    mz_inflateEnd(&zs);

    if ((rc != MZ_STREAM_END && rc != MZ_OK && rc != MZ_BUF_ERROR) || total_out != expected_size) {
        LOG_ERROR(Render_Vulkan, "InflateTruncatedZlib failed: rc={}, total_out={}, expected={}", rc,
                  total_out, expected_size);
        dst.clear();
        return false;
    }
    return true;
}

struct Dat1SectionView {
    u32 offset{};
    u32 size{};
};

bool FindDat1Section(std::span<const u8> dat1, u32 tag, Dat1SectionView& out) noexcept {
    u32 magic = 0;
    u16 sec_count = 0;
    if (!ReadPod(dat1, 0, magic) || magic != kDat1Magic || !ReadPod(dat1, 12, sec_count)) {
        return false;
    }
    const size_t table_off = 16u;
    if (table_off + static_cast<size_t>(sec_count) * 12u > dat1.size()) {
        return false;
    }
    for (u16 i = 0; i < sec_count; ++i) {
        const size_t entry_off = table_off + static_cast<size_t>(i) * 12u;
        u32 t = 0, off = 0, sz = 0;
        ReadPod(dat1, entry_off + 0, t);
        ReadPod(dat1, entry_off + 4, off);
        ReadPod(dat1, entry_off + 8, sz);
        if (t == tag) {
            if (off > dat1.size() || sz > dat1.size() - off) {
                return false;
            }
            out = {off, sz};
            return true;
        }
    }
    return false;
}

struct Elf64EhdrMin {
    u8 e_ident[16];
    u16 e_type;
    u16 e_machine;
    u32 e_version;
    u64 e_entry;
    u64 e_phoff;
    u64 e_shoff;
    u32 e_flags;
    u16 e_ehsize;
    u16 e_phentsize;
    u16 e_phnum;
    u16 e_shentsize;
    u16 e_shnum;
    u16 e_shstrndx;
};
static_assert(sizeof(Elf64EhdrMin) == 64);

struct SelfEntryMin {
    u64 flags;
    u64 offset;
    u64 file_size;
    u64 mem_size;
};
static_assert(sizeof(SelfEntryMin) == 32);

struct TocReadTask {
    u32 archive_idx{};
    u32 byte_offset{};
    u32 span_size{};
    u64 asset_id{};
    bool is_patch{};
};

void ParseLayoutCsvMaterialGraphs(const std::filesystem::path& csv_path,
                                  std::unordered_set<u64>& out_asset_ids) {
    std::ifstream ifs(csv_path);
    if (!ifs.is_open()) {
        return;
    }
    std::string line;
    bool header_skipped = false;
    while (std::getline(ifs, line)) {
        if (!header_skipped) {
            header_skipped = true;
            if (line.find("materialgraph") == std::string::npos) {
                continue;
            }
        }
        if (line.find("materialgraph") == std::string::npos) {
            continue;
        }
        // layout.csv schema: asset_id,size,type,archive,...
        const size_t comma = line.find(',');
        if (comma == std::string::npos || comma == 0) {
            continue;
        }
        std::string_view token{line.data(), comma};
        while (!token.empty() && (token.front() == ' ' || token.front() == '\t')) {
            token.remove_prefix(1);
        }
        u64 id = 0;
        if (token.starts_with("0x") || token.starts_with("0X")) {
            token.remove_prefix(2);
            const auto res = std::from_chars(token.data(), token.data() + token.size(), id, 16);
            if (res.ec == std::errc{}) {
                out_asset_ids.insert(id);
            }
        } else {
            const auto res = std::from_chars(token.data(), token.data() + token.size(), id, 10);
            if (res.ec == std::errc{}) {
                out_asset_ids.insert(id);
            } else {
                const auto hres =
                    std::from_chars(token.data(), token.data() + token.size(), id, 16);
                if (hres.ec == std::errc{}) {
                    out_asset_ids.insert(id);
                }
            }
        }
    }
}

s8 PreferredBinTypeForHwStage(Shader::HwStage stage) noexcept {
    switch (stage) {
    case Shader::HwStage::Fragment:
        return 0;
    case Shader::HwStage::Vertex:
        return 1;
    case Shader::HwStage::Compute:
        return 4;
    default:
        return -1;
    }
}

} // namespace

bool DecompressLz4Block(std::span<const u8> src, std::span<u8> dst) noexcept {
    if (dst.empty()) {
        return src.empty();
    }
    const u8* ip = src.data();
    const u8* const iend = ip + src.size();
    u8* op = dst.data();
    u8* const oend = op + dst.size();

    while (ip < iend) {
        const u8 token = *ip++;
        size_t lit_len = token >> 4;
        if (lit_len == 15) {
            while (true) {
                if (ip >= iend) {
                    return false;
                }
                const u8 s = *ip++;
                if (lit_len > std::numeric_limits<size_t>::max() - s) {
                    return false;
                }
                lit_len += s;
                if (s != 255) {
                    break;
                }
            }
        }
        if (lit_len > static_cast<size_t>(iend - ip) || lit_len > static_cast<size_t>(oend - op)) {
            return false;
        }
        if (lit_len > 0) {
            std::memcpy(op, ip, lit_len);
            ip += lit_len;
            op += lit_len;
        }

        if (ip == iend) {
            break;
        }

        if (iend - ip < 2) {
            return false;
        }
        const size_t offset = static_cast<size_t>(ip[0]) | (static_cast<size_t>(ip[1]) << 8);
        ip += 2;
        if (offset == 0 || offset > static_cast<size_t>(op - dst.data())) {
            return false;
        }

        size_t match_len = (token & 0x0Fu) + 4u;
        if ((token & 0x0Fu) == 15u) {
            while (true) {
                if (ip >= iend) {
                    return false;
                }
                const u8 s = *ip++;
                if (match_len > std::numeric_limits<size_t>::max() - s) {
                    return false;
                }
                match_len += s;
                if (s != 255) {
                    break;
                }
            }
        }
        if (match_len > static_cast<size_t>(oend - op)) {
            return false;
        }
        for (size_t k = 0; k < match_len; ++k) {
            op[k] = op[k - offset];
        }
        op += match_len;
    }

    return op == oend;
}

void GameShaderIndex::AddBlob(ExtractedShaderBlob&& blob) {
    auto& list = by_hash_[blob.hash];
    for (const auto& existing : list) {
        if (existing.bin_type == blob.bin_type && existing.code_dwords == blob.code_dwords &&
            existing.words.size() == blob.words.size() &&
            std::memcmp(existing.words.data(), blob.words.data(),
                        blob.words.size() * sizeof(u32)) == 0) {
            return;
        }
    }
    if (blob.from_executable) {
        ++stats_.executable_blobs;
    } else {
        ++stats_.archive_blobs;
    }
    list.push_back(std::move(blob));
    stats_.unique_hashes = static_cast<u32>(by_hash_.size());
}

bool GameShaderIndex::ScanBufferForShaders(std::span<const u8> data, u64 source_asset_id,
                                           bool from_exec) {
    if (data.size() < 8 + sizeof(AmdGpu::BinaryInfo)) {
        return true;
    }
    bool found_any = false;
    const size_t limit = data.size() - 8;
    for (size_t off = 0; off <= limit; off += 4) {
        u32 tok = 0;
        std::memcpy(&tok, data.data() + off, sizeof(u32));
        if (tok != kOrbShdrToken) {
            continue;
        }
        u32 n = 0;
        std::memcpy(&n, data.data() + off + 4, sizeof(u32));
        if (n > 0x100000u) {
            continue;
        }
        const size_t info_rel = (static_cast<size_t>(n) + 1u) * 8u;
        if (info_rel > data.size() - off ||
            sizeof(AmdGpu::BinaryInfo) > data.size() - (off + info_rel)) {
            continue;
        }
        AmdGpu::BinaryInfo bininfo{};
        std::memcpy(&bininfo, data.data() + off + info_rel, sizeof(bininfo));
        if (!bininfo.Valid() || bininfo.length < 8u || (bininfo.length & 3u) != 0u ||
            bininfo.length > data.size() - off) {
            continue;
        }
        // BinaryInfo sits right after [s_endpgm + small alignment pad]; rejecting huge gaps prevents
        // an arbitrary 0xBEEB03FF immediate inside another shader from matching a later BinaryInfo.
        if (info_rel < bininfo.length || (info_rel - bininfo.length) > 256u) {
            continue;
        }

        const size_t total_span_bytes = std::max<size_t>(bininfo.length, info_rel + sizeof(bininfo));
        const size_t aligned_dwords = (total_span_bytes + 3u) / 4u;
        ExtractedShaderBlob blob{};
        blob.hash = bininfo.shader_hash;
        blob.source_asset_id = source_asset_id;
        blob.code_dwords = bininfo.length / sizeof(u32);
        blob.bin_type = static_cast<u8>(bininfo.type);
        blob.from_executable = from_exec;
        blob.words.resize(aligned_dwords, 0);
        std::memcpy(blob.words.data(), data.data() + off, total_span_bytes);

        AddBlob(std::move(blob));
        found_any = true;
    }
    return found_any;
}

bool GameShaderIndex::ExtractExecutable(const std::filesystem::path& path, std::string& out_error) {
    std::vector<u8> raw;
    if (!ReadWholeFile(path, raw, out_error)) {
        return false;
    }
    if (raw.size() < 64) {
        out_error = "Executable file too small: " + Common::FS::PathToUTF8String(path);
        return false;
    }

    u32 magic = 0;
    std::memcpy(&magic, raw.data(), sizeof(u32));
    if (magic == kElfMagic) {
        ScanBufferForShaders(raw, 0, true);
        return true;
    }
    if (magic != kSelfMagic) {
        out_error = "Unsupported executable format (expected PS4 SELF or ELF): " +
                    Common::FS::PathToUTF8String(path);
        return false;
    }

    u16 seg_count = 0;
    std::memcpy(&seg_count, raw.data() + 24, sizeof(u16));
    const size_t elf_base = 32u + static_cast<size_t>(seg_count) * sizeof(SelfEntryMin);
    if (elf_base + sizeof(Elf64EhdrMin) > raw.size()) {
        out_error = "Corrupted SELF header in: " + Common::FS::PathToUTF8String(path);
        return false;
    }

    Elf64EhdrMin eh{};
    std::memcpy(&eh, raw.data() + elf_base, sizeof(eh));
    u32 elf_magic = 0;
    std::memcpy(&elf_magic, eh.e_ident, sizeof(u32));
    if (elf_magic != kElfMagic) {
        out_error = "Embedded ELF magic mismatch in SELF: " + Common::FS::PathToUTF8String(path);
        return false;
    }

    bool any_unencrypted = false;
    for (u16 i = 0; i < seg_count; ++i) {
        SelfEntryMin ent{};
        std::memcpy(&ent, raw.data() + 32u + static_cast<size_t>(i) * sizeof(SelfEntryMin),
                    sizeof(ent));
        if ((ent.flags & 0x800ULL) == 0) {
            continue;
        }
        if ((ent.flags & 0xAULL) != 0) {
            continue; // Encrypted or compressed segment unsupported directly
        }
        any_unencrypted = true;
        if (ent.offset > raw.size() || ent.file_size > raw.size() - ent.offset) {
            continue;
        }
        ScanBufferForShaders(std::span<const u8>{raw.data() + ent.offset, ent.file_size}, 0, true);
    }

    if (!any_unencrypted) {
        // Scan entire file as a defensive fallback if no flagged SELF blocks matched
        ScanBufferForShaders(raw, 0, true);
    }
    return true;
}

bool GameShaderIndex::ExtractFromArchives(const ExtractorOptions& opts, std::string& out_error) {
    const auto archive_dir = opts.game_dir / "asset_archive";
    const auto toc_path = archive_dir / "toc";
    std::error_code ec;
    if (!std::filesystem::exists(toc_path, ec)) {
        out_error = "Missing asset_archive/toc under " + Common::FS::PathToUTF8String(opts.game_dir);
        return false;
    }

    std::vector<u8> toc_raw;
    if (!ReadWholeFile(toc_path, toc_raw, out_error)) {
        return false;
    }
    if (toc_raw.size() < 12) {
        out_error = "Truncated asset_archive/toc";
        return false;
    }
    u32 toc_magic = 0, toc_usz = 0;
    std::memcpy(&toc_magic, toc_raw.data() + 0, sizeof(u32));
    std::memcpy(&toc_usz, toc_raw.data() + 4, sizeof(u32));
    if (toc_magic != kTocMagic || toc_usz == 0 || toc_usz > 64u * 1024u * 1024u) {
        out_error = "Unexpected asset_archive/toc header";
        return false;
    }

    std::vector<u8> toc_dat1;
    if (!InflateTruncatedZlib(std::span<const u8>{toc_raw.data() + 8, toc_raw.size() - 8}, toc_usz,
                              toc_dat1)) {
        out_error = "Failed to inflate asset_archive/toc";
        return false;
    }

    Dat1SectionView sec_archives{}, sec_ids{}, sec_meta{}, sec_reps{};
    if (!FindDat1Section(toc_dat1, kSecArchives, sec_archives) ||
        !FindDat1Section(toc_dat1, kSecAssetIds, sec_ids) ||
        !FindDat1Section(toc_dat1, kSecAssetMeta, sec_meta) ||
        !FindDat1Section(toc_dat1, kSecReplicas, sec_reps)) {
        out_error = "Missing required DAT1 sections in asset_archive/toc";
        return false;
    }

    const u32 num_archives = sec_archives.size / 24u;
    const u32 num_assets = sec_ids.size / 8u;
    const u32 num_meta = sec_meta.size / 12u;
    const u32 num_reps = sec_reps.size / 8u;
    if (num_archives == 0 || num_assets == 0 || num_assets != num_meta || num_reps == 0) {
        out_error = "Inconsistent DAT1 table sizes in asset_archive/toc";
        return false;
    }

    struct ArchiveInfo {
        std::string name{};
        bool is_patch{};
    };
    std::vector<ArchiveInfo> archives(num_archives);
    for (u32 i = 0; i < num_archives; ++i) {
        const size_t base = sec_archives.offset + static_cast<size_t>(i) * 24u;
        char buf[17]{};
        std::memcpy(buf, toc_dat1.data() + base + 8, 16);
        archives[i].name = std::string(buf);
        archives[i].is_patch = !archives[i].name.empty() && archives[i].name[0] == 'p';
    }

    std::vector<u64> asset_ids(num_assets);
    std::memcpy(asset_ids.data(), toc_dat1.data() + sec_ids.offset, sec_ids.size);

    struct AssetMeta {
        u32 replica_count{};
        u32 span_size{};
        u32 span_idx{};
    };
    std::vector<AssetMeta> metas(num_assets);
    for (u32 i = 0; i < num_assets; ++i) {
        const size_t base = sec_meta.offset + static_cast<size_t>(i) * 12u;
        std::memcpy(&metas[i].replica_count, toc_dat1.data() + base + 0, 4);
        std::memcpy(&metas[i].span_size, toc_dat1.data() + base + 4, 4);
        std::memcpy(&metas[i].span_idx, toc_dat1.data() + base + 8, 4);
    }

    struct Replica {
        u32 archive_idx{};
        u32 byte_offset{};
    };
    std::vector<Replica> replicas(num_reps);
    for (u32 i = 0; i < num_reps; ++i) {
        const size_t base = sec_reps.offset + static_cast<size_t>(i) * 8u;
        std::memcpy(&replicas[i].archive_idx, toc_dat1.data() + base + 0, 4);
        std::memcpy(&replicas[i].byte_offset, toc_dat1.data() + base + 4, 4);
    }

    std::unordered_set<u64> target_assets;
    for (const u64 hint : opts.asset_hints) {
        if (hint != 0) {
            target_assets.insert(hint);
        }
    }
    if (opts.fallback_full_scan || target_assets.empty()) {
        ParseLayoutCsvMaterialGraphs(archive_dir / "layout.csv", target_assets);
    }

    std::vector<TocReadTask> tasks;
    tasks.reserve(target_assets.size() * 2 + 1024);

    std::unordered_set<u64> queued_spans;
    const auto push_asset_idx = [&](u32 idx) {
        const auto& m = metas[idx];
        if (m.span_size <= kChunkHeaderSize || m.replica_count == 0 || m.span_idx >= num_reps) {
            return;
        }
        const u32 count = std::min(m.replica_count, num_reps - m.span_idx);
        // Prefer patch archives first when picking among duplicate replicas for the same asset_id,
        // or enqueue at most one patch replica and/or one base replica so all variants are covered.
        s64 best_patch = -1;
        s64 best_base = -1;
        for (u32 r = 0; r < count; ++r) {
            const auto& rep = replicas[m.span_idx + r];
            if (rep.archive_idx >= num_archives) {
                continue;
            }
            if (archives[rep.archive_idx].is_patch) {
                if (best_patch < 0 || static_cast<s64>(rep.archive_idx) > best_patch) {
                    best_patch = static_cast<s64>(m.span_idx + r);
                }
            } else if (best_base < 0) {
                best_base = static_cast<s64>(m.span_idx + r);
            }
        }
        const s64 chosen = best_patch >= 0 ? best_patch : best_base;
        if (chosen < 0) {
            return;
        }
        const auto& rep = replicas[static_cast<size_t>(chosen)];
        const u64 dedup_key = (static_cast<u64>(rep.archive_idx) << 32) | rep.byte_offset;
        if (queued_spans.insert(dedup_key).second) {
            tasks.push_back(TocReadTask{
                .archive_idx = rep.archive_idx,
                .byte_offset = rep.byte_offset,
                .span_size = m.span_size,
                .asset_id = asset_ids[idx],
                .is_patch = archives[rep.archive_idx].is_patch,
            });
        }
    };

    // Note: asset_ids in asset_archive/toc is NOT strictly monotonic (neither u64 nor s64),
    // so never binary-search it; a linear filter over ~194k entries takes <1 ms.
    if (!target_assets.empty()) {
        for (u32 idx = 0; idx < num_assets; ++idx) {
            if (target_assets.contains(asset_ids[idx])) {
                push_asset_idx(idx);
            }
        }
    }

    if (opts.fallback_full_scan || opts.asset_hints.empty()) {
        // Also scan all replicas stored in patch archives p*, regardless of layout.csv.
        for (u32 idx = 0; idx < num_assets; ++idx) {
            const auto& m = metas[idx];
            if (m.span_size <= kChunkHeaderSize || m.replica_count == 0 || m.span_idx >= num_reps) {
                continue;
            }
            const u32 count = std::min(m.replica_count, num_reps - m.span_idx);
            for (u32 r = 0; r < count; ++r) {
                const auto& rep = replicas[m.span_idx + r];
                if (rep.archive_idx < num_archives && archives[rep.archive_idx].is_patch) {
                    push_asset_idx(idx);
                    break;
                }
            }
        }
    }

    std::sort(tasks.begin(), tasks.end(), [](const TocReadTask& a, const TocReadTask& b) {
        if (a.archive_idx != b.archive_idx) {
            return a.archive_idx < b.archive_idx;
        }
        return a.byte_offset < b.byte_offset;
    });

    const u32 total_tasks = static_cast<u32>(tasks.size());
    std::vector<u8> chunk_buf;
    std::vector<u8> uncomp_buf;
    u32 open_archive_idx = std::numeric_limits<u32>::max();
    std::ifstream arch_ifs;

    for (u32 ti = 0; ti < total_tasks; ++ti) {
        if (opts.cancel_flag && opts.cancel_flag->load(std::memory_order_relaxed)) {
            out_error = "Cancelled";
            return false;
        }
        const auto& t = tasks[ti];
        if (t.archive_idx != open_archive_idx) {
            open_archive_idx = t.archive_idx;
            arch_ifs.close();
            arch_ifs.open(archive_dir / archives[open_archive_idx].name, std::ios::binary);
        }
        if (!arch_ifs.is_open()) {
            ++stats_.assets_failed;
            continue;
        }

        chunk_buf.resize(t.span_size);
        arch_ifs.seekg(static_cast<std::streamoff>(t.byte_offset), std::ios::beg);
        if (!arch_ifs.read(reinterpret_cast<char*>(chunk_buf.data()), t.span_size)) {
            arch_ifs.clear();
            ++stats_.assets_failed;
            continue;
        }

        u32 chunk_type = 0, uncomp_sz = 0;
        std::memcpy(&chunk_type, chunk_buf.data() + 0, 4);
        std::memcpy(&uncomp_sz, chunk_buf.data() + 4, 4);
        (void)chunk_type;
        if (uncomp_sz == 0 || uncomp_sz > 64u * 1024u * 1024u) {
            ++stats_.assets_failed;
            continue;
        }

        if (t.span_size == kChunkHeaderSize + uncomp_sz) {
            ScanBufferForShaders(
                std::span<const u8>{chunk_buf.data() + kChunkHeaderSize, uncomp_sz}, t.asset_id,
                false);
            ++stats_.assets_decoded;
        } else {
            uncomp_buf.resize(uncomp_sz);
            const std::span<const u8> payload{chunk_buf.data() + kChunkHeaderSize,
                                              t.span_size - kChunkHeaderSize};
            if (!DecompressLz4Block(payload, uncomp_buf)) {
                ++stats_.assets_failed;
                continue;
            }
            ScanBufferForShaders(uncomp_buf, t.asset_id, false);
            ++stats_.assets_decoded;
        }

        if (opts.progress_cb && ((ti & 31u) == 0u || ti + 1u == total_tasks)) {
            opts.progress_cb(ti + 1u, total_tasks);
        }
    }

    return true;
}

bool GameShaderIndex::Build(const ExtractorOptions& opts, std::string& out_error) {
    by_hash_.clear();
    stats_ = {};

    std::error_code ec;
    const auto eboot_path = opts.game_dir / "eboot.bin";
    if (!opts.game_dir.empty() && std::filesystem::exists(eboot_path, ec)) {
        if (!ExtractExecutable(eboot_path, out_error)) {
            return false;
        }
    } else if (!opts.fallback_executable.empty() &&
               std::filesystem::exists(opts.fallback_executable, ec)) {
        if (!ExtractExecutable(opts.fallback_executable, out_error)) {
            return false;
        }
    }

    if (opts.cancel_flag && opts.cancel_flag->load(std::memory_order_relaxed)) {
        out_error = "Cancelled";
        return false;
    }

    if (!opts.game_dir.empty() &&
        std::filesystem::exists(opts.game_dir / "asset_archive" / "toc", ec)) {
        if (!ExtractFromArchives(opts, out_error)) {
            return false;
        }
    } else if (by_hash_.empty()) {
        out_error = "Neither eboot.bin nor asset_archive/toc found for shader extraction";
        return false;
    }

    LOG_INFO(Render_Vulkan,
             "Extracted game shader index: {} unique hashes ({} exec, {} archive, {} assets "
             "decoded, {} failed)",
             stats_.unique_hashes, stats_.executable_blobs, stats_.archive_blobs,
             stats_.assets_decoded, stats_.assets_failed);
    return true;
}

const ExtractedShaderBlob* GameShaderIndex::Find(u64 pgm_hash, Shader::HwStage hw_stage,
                                                 s8 expected_bin_type) const noexcept {
    const auto it = by_hash_.find(pgm_hash);
    if (it == by_hash_.end() || it->second.empty()) {
        return nullptr;
    }
    const auto& list = it->second;
    if (list.size() == 1) {
        return &list[0];
    }
    if (expected_bin_type >= 0) {
        for (const auto& b : list) {
            if (b.bin_type == static_cast<u8>(expected_bin_type)) {
                return &b;
            }
        }
    }
    const s8 pref = PreferredBinTypeForHwStage(hw_stage);
    if (pref >= 0) {
        for (const auto& b : list) {
            if (b.bin_type == static_cast<u8>(pref)) {
                return &b;
            }
        }
    }
    return &list[0];
}

std::span<const ExtractedShaderBlob> GameShaderIndex::FindAll(u64 pgm_hash) const noexcept {
    const auto it = by_hash_.find(pgm_hash);
    if (it == by_hash_.end()) {
        return {};
    }
    return it->second;
}

std::vector<u64> GameShaderIndex::CollectSourceAssetHints() const {
    std::unordered_set<u64> uniq;
    for (const auto& [hash, list] : by_hash_) {
        (void)hash;
        for (const auto& b : list) {
            if (b.source_asset_id != 0) {
                uniq.insert(b.source_asset_id);
            }
        }
    }
    std::vector<u64> out(uniq.begin(), uniq.end());
    std::sort(out.begin(), out.end());
    return out;
}

} // namespace VideoCore::Precompile
