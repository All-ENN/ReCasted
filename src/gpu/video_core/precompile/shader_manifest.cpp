// SPDX-FileCopyrightText: Copyright 2026 ReCasted Contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/precompile/shader_manifest.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <miniz.h>
#include <xxhash.h>

#include "common/logging/log.h"
#include "common/path_util.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/tessellation.h"
#include "shader_recompiler/profile.h"

namespace VideoCore::Precompile {
namespace {

constexpr std::array<u8, 8> kRcmMagic = {'R', 'C', 'M', 'N', '0', '0', '0', '1'};

struct RcmHeader {
    std::array<u8, 8> magic{};
    u32 format_version{};
    u32 flags{};
    u64 manifest_id{};
    u32 asset_hint_count{};
    u32 program_count{};
    u32 perm_count{};
    u32 gfx_pipe_count{};
    u32 cs_pipe_count{};
    u32 reserved{};
    u32 uncomp_payload_size{};
    u32 comp_payload_size{};
    u32 pad0{};
    u32 pad1{};
};
static_assert(sizeof(RcmHeader) == 64);

class ByteWriter {
public:
    template <typename T>
    void WritePod(const T& val) {
        const size_t off = buf_.size();
        buf_.resize(off + sizeof(T));
        std::memcpy(buf_.data() + off, &val, sizeof(T));
    }

    void WriteBytes(std::span<const u8> data) {
        if (data.empty()) {
            return;
        }
        buf_.insert(buf_.end(), data.begin(), data.end());
    }

    std::vector<u8>& Buffer() noexcept {
        return buf_;
    }

private:
    std::vector<u8> buf_{};
};

class ByteReader {
public:
    explicit ByteReader(std::span<const u8> src) noexcept : src_{src} {}

    template <typename T>
    bool ReadPod(T& val) noexcept {
        if (sizeof(T) > src_.size() - off_) {
            return false;
        }
        std::memcpy(&val, src_.data() + off_, sizeof(T));
        off_ += sizeof(T);
        return true;
    }

    bool ReadBytes(std::span<u8> dst) noexcept {
        if (dst.size() > src_.size() - off_) {
            return false;
        }
        if (!dst.empty()) {
            std::memcpy(dst.data(), src_.data() + off_, dst.size());
            off_ += dst.size();
        }
        return true;
    }

    bool ReadSlice(size_t len, std::span<const u8>& out) noexcept {
        if (len > src_.size() - off_) {
            return false;
        }
        out = src_.subspan(off_, len);
        off_ += len;
        return true;
    }

    bool AtEnd() const noexcept {
        return off_ == src_.size();
    }

private:
    std::span<const u8> src_{};
    size_t off_{};
};

template <typename Vec>
void WriteSpecVector(ByteWriter& w, const Vec& vec) {
    const u32 count = static_cast<u32>(vec.size());
    w.WritePod(count);
    for (const auto& elem : vec) {
        w.WritePod(elem);
    }
}

template <typename Vec>
bool ReadSpecVector(ByteReader& r, Vec& vec, u32 max_elems) {
    u32 count = 0;
    if (!r.ReadPod(count) || count > max_elems) {
        return false;
    }
    vec.clear();
    for (u32 i = 0; i < count; ++i) {
        vec.emplace_back();
        if (!r.ReadPod(vec.back())) {
            return false;
        }
    }
    return true;
}

bool ContainsSequence(std::span<const u8> haystack, std::span<const u8> needle) noexcept {
    if (needle.empty() || haystack.size() < needle.size()) {
        return false;
    }
    return std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end()) !=
           haystack.end();
}

} // namespace

bool ShaderManifest::AuditZeroGameAssets(std::span<const u8> bytes, std::string& out_reason) {
    static constexpr std::array<u8, 7> kOrbShdr = {'O', 'r', 'b', 'S', 'h', 'd', 'r'};
    static constexpr std::array<u8, 4> kElf = {0x7F, 'E', 'L', 'F'};
    static constexpr std::array<u8, 4> kSelf = {0x4F, 0x15, 0x3D, 0x1D};
    static constexpr std::array<u8, 7> kRcProbe = {'R', 'C', 'P', 'R', 'O', 'B', 'E'};
    static constexpr std::array<u8, 7> kBbProbe = {'B', 'B', 'P', 'R', 'O', 'B', 'E'};

    if (ContainsSequence(bytes, kOrbShdr)) {
        out_reason = "Manifest payload contains forbidden OrbShdr signature";
        return false;
    }
    if (ContainsSequence(bytes, kElf)) {
        out_reason = "Manifest payload contains ELF magic signature";
        return false;
    }
    if (ContainsSequence(bytes, kSelf)) {
        out_reason = "Manifest payload contains SELF magic signature";
        return false;
    }
    if (ContainsSequence(bytes, kRcProbe) || ContainsSequence(bytes, kBbProbe)) {
        out_reason = "Manifest payload contains probe signature";
        return false;
    }
    // Check for any embedded SPIR-V header (magic 0x07230203 + SPIR-V 1.x version word + schema 0).
    for (size_t i = 0; i + 20 <= bytes.size(); i += 4) {
        u32 w0 = 0, w1 = 0, w3 = 0, w4 = 0;
        std::memcpy(&w0, bytes.data() + i + 0, 4);
        std::memcpy(&w1, bytes.data() + i + 4, 4);
        std::memcpy(&w3, bytes.data() + i + 12, 4);
        std::memcpy(&w4, bytes.data() + i + 16, 4);
        if (w0 == 0x07230203u && (w1 & 0xFFFF00FFu) == 0x00010000u && w3 > 0 && w4 == 0) {
            out_reason = "Manifest payload contains SPIR-V binary header";
            return false;
        }
    }
    return true;
}

std::vector<u8> ShaderManifest::SerializeSpec(const Shader::StageSpecialization& spec) {
    ByteWriter w;
    w.WritePod(spec.start);
    w.WritePod(spec.runtime_info);

    // Pack the 128-bit resource bitset compactly as 16 bytes (2 x u64 words)
    std::array<u64, 2> bits_words{};
    for (size_t b = 0; b < Shader::StageSpecialization::MaxStageResources; ++b) {
        if (spec.bitset.test(b)) {
            bits_words[b >> 6] |= (u64{1} << (b & 63u));
        }
    }
    w.WritePod(bits_words);

    const u8 has_fetch = spec.fetch_shader_data.Empty() ? 0u : 1u;
    w.WritePod(has_fetch);
    if (has_fetch) {
        w.WritePod(spec.fetch_shader_data.size);
        w.WritePod(spec.fetch_shader_data.vertex_offset_sgpr);
        w.WritePod(spec.fetch_shader_data.instance_offset_sgpr);
        WriteSpecVector(w, spec.fetch_shader_data.attributes);
    }

    WriteSpecVector(w, spec.vs_attribs);
    WriteSpecVector(w, spec.buffers);
    WriteSpecVector(w, spec.images);
    WriteSpecVector(w, spec.fmasks);
    WriteSpecVector(w, spec.samplers);
    return std::move(w.Buffer());
}

bool ShaderManifest::DeserializeSpec(std::span<const u8> bytes, const Shader::Info& info,
                                     Shader::StageSpecialization& out_spec) const {
    ByteReader r(bytes);
    out_spec = Shader::StageSpecialization{};
    out_spec.info = &info;

    if (!r.ReadPod(out_spec.start) || !r.ReadPod(out_spec.runtime_info)) {
        return false;
    }

    std::array<u64, 2> bits_words{};
    if (!r.ReadPod(bits_words)) {
        return false;
    }
    out_spec.bitset.reset();
    for (size_t b = 0; b < Shader::StageSpecialization::MaxStageResources; ++b) {
        if ((bits_words[b >> 6] >> (b & 63u)) & 1ULL) {
            out_spec.bitset.set(b);
        }
    }

    u8 has_fetch = 0;
    if (!r.ReadPod(has_fetch)) {
        return false;
    }
    if (has_fetch) {
        if (!r.ReadPod(out_spec.fetch_shader_data.size) ||
            !r.ReadPod(out_spec.fetch_shader_data.vertex_offset_sgpr) ||
            !r.ReadPod(out_spec.fetch_shader_data.instance_offset_sgpr) ||
            !ReadSpecVector(r, out_spec.fetch_shader_data.attributes, 64u)) {
            return false;
        }
    }

    if (!ReadSpecVector(r, out_spec.vs_attribs, 64u) ||
        !ReadSpecVector(r, out_spec.buffers, 128u) || !ReadSpecVector(r, out_spec.images, 128u) ||
        !ReadSpecVector(r, out_spec.fmasks, 64u) || !ReadSpecVector(r, out_spec.samplers, 128u)) {
        return false;
    }

    return r.AtEnd();
}

bool ShaderManifest::ReadHeaderOnly(const std::filesystem::path& path, u64& out_manifest_id,
                                    u32& out_perm_count, u32& out_gfx_count, u32& out_cs_count,
                                    std::string& out_error) const {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        out_error = "Failed to open manifest: " + Common::FS::PathToUTF8String(path);
        return false;
    }
    RcmHeader hdr{};
    if (!ifs.read(reinterpret_cast<char*>(&hdr), sizeof(hdr))) {
        out_error = "Truncated manifest header: " + Common::FS::PathToUTF8String(path);
        return false;
    }
    if (hdr.magic != kRcmMagic || hdr.format_version != kCurrentFormatVersion) {
        out_error = "Unsupported or invalid manifest header/version";
        return false;
    }
    out_manifest_id = hdr.manifest_id;
    out_perm_count = hdr.perm_count;
    out_gfx_count = hdr.gfx_pipe_count;
    out_cs_count = hdr.cs_pipe_count;
    return true;
}

bool ShaderManifest::SaveToFile(const std::filesystem::path& path, std::string& out_error) {
    ByteWriter w;

    const u32 hint_cnt = static_cast<u32>(asset_hints.size());
    for (u64 h : asset_hints) {
        w.WritePod(h);
    }

    const u32 prog_cnt = static_cast<u32>(programs.size());
    for (const auto& p : programs) {
        w.WritePod(p.pgm_hash);
        const u8 hw = static_cast<u8>(p.hw_stage);
        const u8 sw = static_cast<u8>(p.sw_stage);
        const u8 fetch = p.has_fetch_shader ? 1u : 0u;
        w.WritePod(hw);
        w.WritePod(sw);
        w.WritePod(p.bin_type);
        w.WritePod(fetch);
        w.WritePod(p.srt_flattened_bufsize_dw);
        const u32 flat_dw = static_cast<u32>(p.flat_ud.size());
        w.WritePod(flat_dw);
        for (u32 dw : p.flat_ud) {
            w.WritePod(dw);
        }
    }

    const u32 perm_cnt = static_cast<u32>(perms.size());
    for (const auto& perm : perms) {
        w.WritePod(perm.program_idx);
        w.WritePod(perm.perm_idx);
        const u32 cust_dw = static_cast<u32>(perm.custom_flat_ud.size());
        w.WritePod(cust_dw);
        for (u32 dw : perm.custom_flat_ud) {
            w.WritePod(dw);
        }
        std::vector<u8> spec_bytes =
            perm.serialized_spec.empty() ? SerializeSpec(perm.spec) : perm.serialized_spec;
        const u32 spec_sz = static_cast<u32>(spec_bytes.size());
        w.WritePod(spec_sz);
        w.WriteBytes(spec_bytes);
    }

    const u32 gfx_cnt = static_cast<u32>(gfx_pipelines.size());
    for (const auto& g : gfx_pipelines) {
        w.WritePod(g.key);
    }

    const u32 cs_cnt = static_cast<u32>(cs_pipelines.size());
    for (const auto& c : cs_pipelines) {
        w.WritePod(c.pgm_hash);
        w.WritePod(c.perm_idx);
    }

    const auto& raw = w.Buffer();
    if (!AuditZeroGameAssets(raw, out_error)) {
        return false;
    }

    manifest_id = XXH3_64bits(raw.data(), raw.size());
    format_version = kCurrentFormatVersion;

    mz_ulong comp_bound = mz_compressBound(static_cast<mz_ulong>(raw.size()));
    std::vector<u8> comp(comp_bound);
    if (mz_compress2(comp.data(), &comp_bound, raw.data(), static_cast<mz_ulong>(raw.size()),
                     MZ_BEST_COMPRESSION) != MZ_OK) {
        out_error = "zlib compression failed while writing manifest";
        return false;
    }
    comp.resize(comp_bound);

    RcmHeader hdr{};
    hdr.magic = kRcmMagic;
    hdr.format_version = kCurrentFormatVersion;
    hdr.manifest_id = manifest_id;
    hdr.asset_hint_count = hint_cnt;
    hdr.program_count = prog_cnt;
    hdr.perm_count = perm_cnt;
    hdr.gfx_pipe_count = gfx_cnt;
    hdr.cs_pipe_count = cs_cnt;
    hdr.uncomp_payload_size = static_cast<u32>(raw.size());
    hdr.comp_payload_size = static_cast<u32>(comp.size());

    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
    }
    auto tmp_path = path;
    tmp_path += ".tmp";
    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            out_error =
                "Failed to open output manifest for writing: " + Common::FS::PathToUTF8String(path);
            return false;
        }
        ofs.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
        ofs.write(reinterpret_cast<const char*>(comp.data()),
                  static_cast<std::streamsize>(comp.size()));
        if (!ofs.good()) {
            ofs.close();
            std::filesystem::remove(tmp_path, ec);
            out_error = "Failed while writing manifest bytes";
            return false;
        }
    }
    std::filesystem::rename(tmp_path, path, ec);
    if (ec) {
        std::filesystem::remove(tmp_path, ec);
        out_error = "Failed to rename manifest file: " + ec.message();
        return false;
    }
    return true;
}

bool ShaderManifest::LoadFromFile(const std::filesystem::path& path, std::string& out_error) {
    asset_hints.clear();
    programs.clear();
    perms.clear();
    gfx_pipelines.clear();
    cs_pipelines.clear();

    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        out_error = "Failed to open manifest: " + Common::FS::PathToUTF8String(path);
        return false;
    }
    const auto file_sz = static_cast<size_t>(ifs.tellg());
    if (file_sz < sizeof(RcmHeader) || file_sz > 256u * 1024u * 1024u) {
        out_error = "Invalid manifest file size";
        return false;
    }
    ifs.seekg(0, std::ios::beg);
    RcmHeader hdr{};
    if (!ifs.read(reinterpret_cast<char*>(&hdr), sizeof(hdr))) {
        out_error = "Failed to read manifest header";
        return false;
    }
    if (hdr.magic != kRcmMagic || hdr.format_version != kCurrentFormatVersion) {
        out_error = "Unsupported manifest magic or format version";
        return false;
    }
    if (sizeof(RcmHeader) + hdr.comp_payload_size != file_sz ||
        hdr.uncomp_payload_size > 256u * 1024u * 1024u) {
        out_error = "Corrupted manifest payload size";
        return false;
    }

    std::vector<u8> comp(hdr.comp_payload_size);
    if (!ifs.read(reinterpret_cast<char*>(comp.data()),
                  static_cast<std::streamsize>(comp.size()))) {
        out_error = "Failed to read compressed manifest payload";
        return false;
    }

    std::vector<u8> raw(hdr.uncomp_payload_size);
    mz_ulong dst_len = hdr.uncomp_payload_size;
    if (mz_uncompress(raw.data(), &dst_len, comp.data(), static_cast<mz_ulong>(comp.size())) !=
            MZ_OK ||
        dst_len != hdr.uncomp_payload_size) {
        out_error = "Failed to decompress manifest payload";
        return false;
    }

    const u64 computed_id = XXH3_64bits(raw.data(), raw.size());
    if (computed_id != hdr.manifest_id) {
        out_error = "Manifest integrity checksum mismatch";
        return false;
    }
    if (!AuditZeroGameAssets(raw, out_error)) {
        return false;
    }

    format_version = hdr.format_version;
    manifest_id = hdr.manifest_id;

    ByteReader r(raw);
    asset_hints.resize(hdr.asset_hint_count);
    for (u32 i = 0; i < hdr.asset_hint_count; ++i) {
        if (!r.ReadPod(asset_hints[i])) {
            out_error = "Truncated asset hints";
            return false;
        }
    }

    programs.resize(hdr.program_count);
    for (u32 i = 0; i < hdr.program_count; ++i) {
        auto& p = programs[i];
        u8 hw = 0, sw = 0, fetch = 0;
        u32 flat_dw = 0;
        if (!r.ReadPod(p.pgm_hash) || !r.ReadPod(hw) || !r.ReadPod(sw) ||
            !r.ReadPod(p.bin_type) || !r.ReadPod(fetch) ||
            !r.ReadPod(p.srt_flattened_bufsize_dw) || !r.ReadPod(flat_dw) || flat_dw > 4096u) {
            out_error = "Truncated program entry in manifest";
            return false;
        }
        p.hw_stage = static_cast<Shader::HwStage>(hw);
        p.sw_stage = static_cast<Shader::SwStage>(sw);
        p.has_fetch_shader = (fetch != 0);
        p.flat_ud.resize(flat_dw);
        for (u32 k = 0; k < flat_dw; ++k) {
            if (!r.ReadPod(p.flat_ud[k])) {
                out_error = "Truncated program flat_ud";
                return false;
            }
        }
    }

    perms.resize(hdr.perm_count);
    Shader::Info dummy_info{};
    for (u32 i = 0; i < hdr.perm_count; ++i) {
        auto& perm = perms[i];
        u32 cust_dw = 0, spec_sz = 0;
        if (!r.ReadPod(perm.program_idx) || perm.program_idx >= hdr.program_count ||
            !r.ReadPod(perm.perm_idx) || !r.ReadPod(cust_dw) || cust_dw > 4096u) {
            out_error = "Corrupted permutation header in manifest";
            return false;
        }
        perm.custom_flat_ud.resize(cust_dw);
        for (u32 k = 0; k < cust_dw; ++k) {
            if (!r.ReadPod(perm.custom_flat_ud[k])) {
                out_error = "Truncated perm custom_flat_ud";
                return false;
            }
        }
        if (!r.ReadPod(spec_sz) || spec_sz > 1024u * 1024u) {
            out_error = "Corrupted permutation spec size in manifest";
            return false;
        }
        std::span<const u8> slice;
        if (!r.ReadSlice(spec_sz, slice)) {
            out_error = "Truncated permutation spec bytes in manifest";
            return false;
        }
        perm.serialized_spec.assign(slice.begin(), slice.end());
        if (!DeserializeSpec(perm.serialized_spec, dummy_info, perm.spec)) {
            out_error = "Failed to decode permutation specialization";
            return false;
        }
    }

    gfx_pipelines.resize(hdr.gfx_pipe_count);
    for (u32 i = 0; i < hdr.gfx_pipe_count; ++i) {
        if (!r.ReadPod(gfx_pipelines[i].key)) {
            out_error = "Truncated graphics pipeline key in manifest";
            return false;
        }
    }

    cs_pipelines.resize(hdr.cs_pipe_count);
    for (u32 i = 0; i < hdr.cs_pipe_count; ++i) {
        if (!r.ReadPod(cs_pipelines[i].pgm_hash) || !r.ReadPod(cs_pipelines[i].perm_idx)) {
            out_error = "Truncated compute pipeline key in manifest";
            return false;
        }
    }

    if (!r.AtEnd()) {
        out_error = "Unexpected trailing bytes in manifest payload";
        return false;
    }
    return true;
}

std::filesystem::path ResolveManifestPath() {
    std::error_code ec;
    const auto check = [&](const std::filesystem::path& p) -> std::filesystem::path {
        if (!p.empty() && std::filesystem::exists(p, ec) && std::filesystem::is_regular_file(p, ec)) {
            return p;
        }
        return {};
    };

    if (const char* env = std::getenv("RC_MANIFEST_PATH"); env && env[0] != '\0') {
        if (auto p = check(std::filesystem::path{env}); !p.empty()) {
            return p;
        }
    }

    const auto exe_dir = Common::FS::GetExecutableDir();
    const auto cwd = std::filesystem::current_path(ec);
    const auto user_dir = Common::FS::GetUserPath(Common::FS::PathType::UserDir);

    const std::array<std::filesystem::path, 7> candidates = {
        exe_dir / "recasted.rcm",
        exe_dir / "resources" / "recasted.rcm",
        cwd / "recasted.rcm",
        cwd / "resources" / "recasted.rcm",
        exe_dir / ".." / ".." / "resources" / "recasted.rcm",
        exe_dir / ".." / ".." / ".." / "resources" / "recasted.rcm",
        user_dir / "recasted.rcm",
    };

    for (const auto& c : candidates) {
        if (auto p = check(c); !p.empty()) {
            return std::filesystem::weakly_canonical(p, ec);
        }
    }
    return {};
}

std::shared_ptr<const Shader::Gcn::FetchSnapshot> MakeOfflineFetchSnapshot(
    const Shader::StageSpecialization& spec) {
    auto snap = std::make_shared<Shader::Gcn::FetchSnapshot>();
    snap->data = spec.fetch_shader_data;
    snap->sharps.reserve(spec.vs_attribs.size());
    for (const auto& vs : spec.vs_attribs) {
        AmdGpu::Buffer b = AmdGpu::Buffer::Null();
        b.num_records = 64;
        b.data_format = static_cast<u32>(AmdGpu::DataFormat::Format32_32_32_32);
        switch (vs.num_class) {
        case AmdGpu::NumberClass::Sint:
            b.num_format = static_cast<u32>(AmdGpu::NumberFormat::Sint);
            break;
        case AmdGpu::NumberClass::Uint:
            b.num_format = static_cast<u32>(AmdGpu::NumberFormat::Uint);
            break;
        case AmdGpu::NumberClass::Float:
        default:
            b.num_format = static_cast<u32>(AmdGpu::NumberFormat::Float);
            break;
        }
        b.dst_sel_x = static_cast<u32>(vs.dst_select.r);
        b.dst_sel_y = static_cast<u32>(vs.dst_select.g);
        b.dst_sel_z = static_cast<u32>(vs.dst_select.b);
        b.dst_sel_w = static_cast<u32>(vs.dst_select.a);
        snap->sharps.push_back(b);
    }
    return snap;
}

bool ReplayTranslateToSpirv(const ExtractedShaderBlob& blob, const ManifestProgramEntry& prog,
                            const ManifestPermEntry& perm, const Shader::Profile& profile,
                            Shader::Pools& pools, Shader::Info& out_info,
                            Shader::StageSpecialization& out_spec, std::vector<u32>& out_spv,
                            std::string& out_error) {
    const std::vector<u32>& src_flat =
        !perm.custom_flat_ud.empty() ? perm.custom_flat_ud : prog.flat_ud;

    std::array<u32, Shader::NUM_USER_DATA_REGS> dummy_ud{};
    const size_t ud_copy = std::min<size_t>(src_flat.size(), dummy_ud.size());
    if (ud_copy > 0) {
        std::copy_n(src_flat.data(), ud_copy, dummy_ud.data());
    }

    const Shader::ShaderParams params{
        .user_data = dummy_ud,
        .code = blob.CodeSpan(),
        .hash = prog.pgm_hash,
    };

    out_info = Shader::Info(prog.hw_stage, prog.sw_stage, params);
    if (prog.srt_flattened_bufsize_dw > 0) {
        out_info.pre_flattened_ud = src_flat;
        out_info.pre_flattened_ud.resize(prog.srt_flattened_bufsize_dw, 0);
    }

    const auto& spec_in = perm.spec;
    if (prog.has_fetch_shader || !spec_in.fetch_shader_data.Empty()) {
        out_info.fetch_snapshot = MakeOfflineFetchSnapshot(spec_in);
    }

    if (prog.sw_stage == Shader::SwStage::TessellationControl ||
        prog.sw_stage == Shader::SwStage::TessellationEval) {
        Shader::TessellationDataConstantBuffer tess_cb{};
        if (prog.sw_stage == Shader::SwStage::TessellationControl) {
            tess_cb.ls_stride = spec_in.runtime_info.sw.tcs.ls_stride;
            tess_cb.hs_cp_stride = spec_in.runtime_info.sw.tcs.hs_output_cp_stride;
            tess_cb.hs_output_base = spec_in.runtime_info.sw.tcs.hs_output_base;
        } else {
            tess_cb.hs_cp_stride = spec_in.runtime_info.sw.tes.hs_output_cp_stride;
        }
        out_info.offline_tess_constants = tess_cb;
    }

    Shader::RuntimeInfo ri = spec_in.runtime_info;
    // Normalize vendor-specific flags to the target GPU's active profile.
    if (prog.hw_stage == Shader::HwStage::Fragment && !profile.needs_clip_distance_emulation) {
        ri.hw.fs.clip_distance_emulation = 0;
    }

    pools.ReleaseContents();
    const auto ir_program =
        Shader::TranslateProgram(blob.CodeSpan(), pools, out_info, ri, profile);
    if (out_info.translation_failed) {
        out_error = "Shader translation failed";
        return false;
    }
    out_info.ResolveDirectReads();

    Shader::Backend::Bindings bindings = spec_in.start;
    out_spv = Shader::Backend::SPIRV::EmitSPIRV(profile, ri, ir_program, bindings);
    if (out_spv.empty()) {
        out_error = "EmitSPIRV returned empty SPIR-V";
        return false;
    }

    out_spec = Shader::StageSpecialization(out_info, ri, profile, spec_in.start);
    if (out_info.flattened_ud_buf.empty() && out_info.srt_info.flattened_bufsize_dw > 0) {
        const size_t dw = out_info.srt_info.flattened_bufsize_dw;
        out_info.flattened_ud_buf.resize(dw, 0);
        const size_t copy_dw = std::min(dw, dummy_ud.size());
        std::copy_n(dummy_ud.data(), copy_dw, out_info.flattened_ud_buf.data());
    }
    out_info.user_data = {};
    out_info.flat_ud = out_info.flattened_ud_buf.empty() ? nullptr : out_info.flattened_ud_buf.data();
    out_info.fetch_snapshot.reset();
    out_info.offline_tess_constants.reset();
    return true;
}

} // namespace VideoCore::Precompile
