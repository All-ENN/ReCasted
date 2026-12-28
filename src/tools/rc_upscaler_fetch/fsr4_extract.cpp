// SPDX-License-Identifier: MIT
// Direct C++ port of UniversalScalers-Vulkan tools/extract_fsr412_vk.py (SDK 2.4.0 path).
#include "fsr4_extract.h"
#include "fsr412_sdk_table.h"
#include "sha256.h"

#include "miniz.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <unordered_map>
#include <unordered_set>

namespace rc::fetch {

namespace {

constexpr uint32_t kSpvMagic = 0x07230203u;
constexpr uint32_t kOpName = 5u;
constexpr uint32_t kOpEntryPoint = 15u;
constexpr uint32_t kOpTypeFloat = 22u;
constexpr uint32_t kOpTypeVector = 23u;
constexpr uint32_t kOpTypeImage = 25u;
constexpr uint32_t kOpTypeSampledImage = 27u;
constexpr uint32_t kOpTypePointer = 32u;
constexpr uint32_t kOpTypeFunction = 33u;
constexpr uint32_t kOpConstant = 43u;
constexpr uint32_t kOpFunction = 54u;
constexpr uint32_t kOpDecorate = 71u;
constexpr uint32_t kOpCompositeConstruct = 80u;
constexpr uint32_t kOpCompositeExtract = 81u;
constexpr uint32_t kOpImageSampleImplicitLod = 87u;
constexpr uint32_t kOpImageRead = 98u;
constexpr uint32_t kOpImageWrite = 99u;
constexpr uint32_t kOpFConvert = 115u;
constexpr uint32_t kDecorationBinding = 33u;

bool HasNoResultType(uint32_t op) {
    switch (op) {
    case 0: case 1: case 2: case 3: case 4: case 5: case 6: case 7: case 8: case 9: case 10:
    case 14: case 15: case 16: case 17:
    case 19: case 20: case 21: case 22: case 23: case 24: case 25: case 26: case 27: case 28:
    case 29: case 30: case 31: case 32: case 33: case 34: case 35: case 36: case 37: case 38: case 39:
    case 48: case 55: case 56: case 60: case 62: case 63:
    case 71: case 72: case 73: case 74: case 75:
    case 99: case 224: case 225: case 245: case 246: case 247: case 248: case 249: case 250:
    case 252: case 253: case 254: case 255:
        return true;
    default:
        return false;
    }
}

using Inst = std::vector<uint32_t>;

bool ParseSpirv(const std::vector<uint32_t>& words, std::vector<Inst>& out_insts) {
    if (words.size() < 5 || words[0] != kSpvMagic) {
        return false;
    }
    out_insts.clear();
    size_t off = 5;
    while (off < words.size()) {
        const uint32_t cnt = words[off] >> 16;
        if (cnt == 0 || off + cnt > words.size()) {
            return false;
        }
        out_insts.emplace_back(words.begin() + static_cast<ptrdiff_t>(off),
                               words.begin() + static_cast<ptrdiff_t>(off + cnt));
        off += cnt;
    }
    return true;
}

bool DecompressFxzf(const uint8_t* data, size_t size, std::vector<uint32_t>& out_words,
                    std::string* out_error) {
    if (size >= 8 && std::memcmp(data, "FXZF", 4) == 0) {
        uint32_t expected = 0;
        std::memcpy(&expected, data + 4, 4);
        if (expected == 0 || expected > 32u * 1024u * 1024u || (expected % 4u) != 0) {
            if (out_error) *out_error = "Invalid FXZF uncompressed size";
            return false;
        }
        std::vector<uint8_t> raw(expected);
        mz_ulong dest_len = expected;
        const int rc = mz_uncompress(raw.data(), &dest_len, data + 8, static_cast<mz_ulong>(size - 8));
        if (rc != MZ_OK || dest_len != expected) {
            if (out_error) *out_error = "FXZF zlib decompression failed (rc=" + std::to_string(rc) + ")";
            return false;
        }
        out_words.resize(expected / 4);
        std::memcpy(out_words.data(), raw.data(), expected);
        return true;
    }
    if (size < 20 || (size % 4u) != 0) {
        if (out_error) *out_error = "Invalid raw SPIR-V blob size";
        return false;
    }
    out_words.resize(size / 4);
    std::memcpy(out_words.data(), data, size);
    return true;
}

bool NormalizeHalfImageIO(std::vector<uint32_t>& words) {
    std::vector<Inst> insts;
    if (!ParseSpirv(words, insts)) return false;

    std::unordered_set<uint32_t> half_types;
    uint32_t float_type = 0;
    for (const auto& ins : insts) {
        if ((ins[0] & 0xFFFFu) == kOpTypeFloat && ins.size() == 3) {
            if (ins[2] == 16) half_types.insert(ins[1]);
            else if (ins[2] == 32) float_type = ins[1];
        }
    }
    bool has_half_img = false;
    for (const auto& ins : insts) {
        if ((ins[0] & 0xFFFFu) == kOpTypeImage && ins.size() >= 9 && half_types.count(ins[2])) {
            has_half_img = true;
            break;
        }
    }
    if (!has_half_img || float_type == 0) return true;

    uint32_t next_id = words[3];
    std::vector<Inst> decls;
    std::unordered_map<uint32_t, uint32_t> promoted_types;
    for (uint32_t ht : half_types) promoted_types[ht] = float_type;

    std::unordered_map<uint32_t, uint32_t> float_vec_types;
    for (const auto& ins : insts) {
        if ((ins[0] & 0xFFFFu) == kOpTypeVector && ins.size() == 4 && ins[2] == float_type) {
            float_vec_types.emplace(ins[3], ins[1]);
        }
    }
    for (const auto& ins : insts) {
        if ((ins[0] & 0xFFFFu) == kOpTypeVector && ins.size() == 4 && half_types.count(ins[2])) {
            uint32_t promoted = 0;
            auto it = float_vec_types.find(ins[3]);
            if (it != float_vec_types.end()) {
                promoted = it->second;
            } else {
                promoted = next_id++;
                decls.push_back({(4u << 16) | kOpTypeVector, promoted, float_type, ins[3]});
            }
            promoted_types[ins[1]] = promoted;
        }
    }

    std::unordered_map<uint32_t, uint32_t> half_value_types;
    for (const auto& ins : insts) {
        const uint32_t op = ins[0] & 0xFFFFu;
        if (!HasNoResultType(op) && ins.size() >= 3 && promoted_types.count(ins[1])) {
            half_value_types[ins[2]] = ins[1];
        }
    }

    std::unordered_map<uint32_t, uint32_t> aliases;
    auto resolve = [&](uint32_t tid) {
        auto it = aliases.find(tid);
        return it != aliases.end() ? it->second : tid;
    };

    std::vector<Inst> canonical;
    for (auto& ins : insts) {
        const uint32_t op = ins[0] & 0xFFFFu;
        if (op == kOpTypeImage && ins.size() >= 9) {
            if (half_types.count(ins[2])) ins[2] = float_type;
        } else if (op == kOpTypeSampledImage && ins.size() == 3) {
            ins[2] = resolve(ins[2]);
        } else if (op == kOpTypePointer && ins.size() == 4) {
            ins[3] = resolve(ins[3]);
        } else {
            continue;
        }
        uint32_t found = 0;
        for (const auto& cand : canonical) {
            if (cand[0] == ins[0] && cand.size() == ins.size() &&
                std::equal(cand.begin() + 2, cand.end(), ins.begin() + 2)) {
                found = cand[1];
                break;
            }
        }
        if (found != 0) aliases[ins[1]] = found;
        else canonical.push_back(ins);
    }

    for (auto& ins : insts) {
        const uint32_t op = ins[0] & 0xFFFFu;
        if (!HasNoResultType(op) && ins.size() >= 3) ins[1] = resolve(ins[1]);
        if ((op == kOpName || op == kOpDecorate) && ins.size() >= 3) ins[1] = resolve(ins[1]);
        if (op == kOpTypeFunction) {
            for (size_t i = 2; i < ins.size(); ++i) ins[i] = resolve(ins[i]);
        }
    }

    std::vector<uint32_t> out(words.begin(), words.begin() + 5);
    bool decls_added = false;
    for (const auto& ins : insts) {
        const uint32_t op = ins[0] & 0xFFFFu;
        if ((op == kOpTypeImage || op == kOpTypeSampledImage || op == kOpTypePointer) &&
            ins.size() >= 2 && aliases.count(ins[1])) {
            continue;
        }
        if (op == kOpFunction && !decls_added) {
            for (const auto& d : decls) out.insert(out.end(), d.begin(), d.end());
            decls_added = true;
        }
        if (op >= kOpImageSampleImplicitLod && op <= kOpImageRead &&
            ins.size() >= 4 && promoted_types.count(ins[1])) {
            const uint32_t tmp = next_id++;
            Inst new_ins = ins;
            new_ins[1] = promoted_types[ins[1]];
            new_ins[2] = tmp;
            out.insert(out.end(), new_ins.begin(), new_ins.end());
            out.push_back((4u << 16) | kOpFConvert);
            out.push_back(ins[1]);
            out.push_back(ins[2]);
            out.push_back(tmp);
            continue;
        }
        if (op == kOpImageWrite && ins.size() >= 4) {
            auto hit = half_value_types.find(ins[3]);
            if (hit != half_value_types.end()) {
                const uint32_t tmp = next_id++;
                out.push_back((4u << 16) | kOpFConvert);
                out.push_back(promoted_types[hit->second]);
                out.push_back(tmp);
                out.push_back(ins[3]);
                Inst new_ins = ins;
                new_ins[3] = tmp;
                out.insert(out.end(), new_ins.begin(), new_ins.end());
                continue;
            }
        }
        out.insert(out.end(), ins.begin(), ins.end());
    }
    out[3] = next_id;
    words.swap(out);
    return true;
}

void PromoteImageWriteTexelsToVec4(std::vector<uint32_t>& words) {
    std::vector<Inst> insts;
    if (!ParseSpirv(words, insts)) return;

    bool has_write = false;
    uint32_t float_type = 0;
    for (const auto& ins : insts) {
        const uint32_t op = ins[0] & 0xFFFFu;
        if (op == kOpImageWrite) has_write = true;
        if (op == kOpTypeFloat && ins.size() == 3 && ins[2] == 32 && float_type == 0) float_type = ins[1];
    }
    if (!has_write || float_type == 0) return;

    uint32_t v3float = 0, v4float = 0;
    for (const auto& ins : insts) {
        if ((ins[0] & 0xFFFFu) == kOpTypeVector && ins.size() == 4 && ins[2] == float_type) {
            if (ins[3] == 3 && v3float == 0) v3float = ins[1];
            if (ins[3] == 4 && v4float == 0) v4float = ins[1];
        }
    }
    if (v3float == 0) return;

    uint32_t next_id = words[3];
    std::vector<Inst> decls;
    if (v4float == 0) {
        v4float = next_id++;
        decls.push_back({(4u << 16) | kOpTypeVector, v4float, float_type, 4u});
    }
    const uint32_t float_1_bits = 0x3F800000u;
    uint32_t const_1 = 0;
    for (const auto& ins : insts) {
        if ((ins[0] & 0xFFFFu) == kOpConstant && ins.size() == 4 && ins[1] == float_type && ins[3] == float_1_bits) {
            const_1 = ins[2];
            break;
        }
    }
    if (const_1 == 0) {
        const_1 = next_id++;
        decls.push_back({(4u << 16) | kOpConstant, float_type, const_1, float_1_bits});
    }

    std::unordered_map<uint32_t, uint32_t> val_types;
    for (const auto& ins : insts) {
        const uint32_t op = ins[0] & 0xFFFFu;
        if (!HasNoResultType(op) && ins.size() >= 3) val_types[ins[2]] = ins[1];
    }

    std::vector<uint32_t> out(words.begin(), words.begin() + 5);
    bool decls_added = false;
    for (const auto& ins : insts) {
        const uint32_t op = ins[0] & 0xFFFFu;
        if (op == kOpFunction && !decls_added) {
            for (const auto& d : decls) out.insert(out.end(), d.begin(), d.end());
            decls_added = true;
        }
        if (op == kOpImageWrite && ins.size() >= 4) {
            const uint32_t texel = ins[3];
            auto it = val_types.find(texel);
            if (it != val_types.end() && it->second == v3float) {
                const uint32_t tx = next_id, ty = next_id + 1, tz = next_id + 2, tv4 = next_id + 3;
                next_id += 4;
                out.insert(out.end(), {(5u << 16) | kOpCompositeExtract, float_type, tx, texel, 0u});
                out.insert(out.end(), {(5u << 16) | kOpCompositeExtract, float_type, ty, texel, 1u});
                out.insert(out.end(), {(5u << 16) | kOpCompositeExtract, float_type, tz, texel, 2u});
                out.insert(out.end(), {(7u << 16) | kOpCompositeConstruct, v4float, tv4, tx, ty, tz, const_1});
                Inst new_ins = ins;
                new_ins[3] = tv4;
                out.insert(out.end(), new_ins.begin(), new_ins.end());
                continue;
            }
        }
        out.insert(out.end(), ins.begin(), ins.end());
    }
    out[3] = next_id;
    words.swap(out);
}

enum class PassKind { Pre, Model, Post, Rcas, Spd };

void NormalizeEntryPointAndBindings(std::vector<uint32_t>& words, PassKind kind) {
    std::vector<uint32_t> out(words.begin(), words.begin() + 5);
    size_t off = 5;
    while (off < words.size()) {
        const uint32_t cnt = words[off] >> 16;
        const uint32_t op = words[off] & 0xFFFFu;
        if (cnt == 0 || off + cnt > words.size()) break;
        Inst ins(words.begin() + static_cast<ptrdiff_t>(off),
                 words.begin() + static_cast<ptrdiff_t>(off + cnt));
        off += cnt;

        if (op == kOpEntryPoint && ins.size() >= 4) {
            size_t str_end = 3;
            while (str_end < ins.size()) {
                const uint32_t w = ins[str_end++];
                if ((w & 0xFFu) == 0 || (w & 0xFF00u) == 0 || (w & 0xFF0000u) == 0 || (w & 0xFF000000u) == 0) {
                    break;
                }
            }
            Inst new_ins = {0u, ins[1], ins[2], 0x6E69616Du, 0x00000000u};
            new_ins.insert(new_ins.end(), ins.begin() + static_cast<ptrdiff_t>(str_end), ins.end());
            new_ins[0] = (static_cast<uint32_t>(new_ins.size()) << 16) | kOpEntryPoint;
            out.insert(out.end(), new_ins.begin(), new_ins.end());
            continue;
        }
        if (op == kOpDecorate && ins.size() == 4 && ins[2] == kDecorationBinding) {
            uint32_t b = ins[3];
            switch (kind) {
            case PassKind::Model:
                if (b == 21) b = 1;
                else if (b == 141) b = 2;
                else if (b == 256) b = 4;
                break;
            case PassKind::Pre:
            case PassKind::Post:
                if (b == 17) b = 6;
                else if (b == 21) b = 33;
                else if (b == 141) b = 32;
                else if (b >= 128 && b <= 140) b = (b - 128) + 21;
                else if (b == 256 || b == 257) b = 43;
                else if (b == 320) b = 35;
                break;
            case PassKind::Spd:
                if (b >= 128 && b <= 140) b = (b - 128) + 21;
                else if (b == 256) b = 43;
                break;
            case PassKind::Rcas:
                if (b == 17) b = 6;
                else if (b == 11) b = 32;
                else if (b == 0) b = 43;
                break;
            }
            ins[3] = b;
        }
        out.insert(out.end(), ins.begin(), ins.end());
    }
    words.swap(out);
}

void FixRecurrentFormat(std::vector<uint32_t>& words) {
    size_t off = 5;
    while (off < words.size()) {
        const uint32_t cnt = words[off] >> 16;
        if (cnt == 0 || off + cnt > words.size()) break;
        if ((words[off] & 0xFFFFu) == kOpTypeImage && cnt >= 9 &&
            words[off + 7] == 2u && words[off + 8] == 1u) {
            words[off + 8] = 4u;
        }
        off += cnt;
    }
}

bool WriteBytes(const std::filesystem::path& path, const uint8_t* data, size_t size) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
    return static_cast<bool>(f);
}

} // namespace

bool ExtractFsr4FromSdkBytes(const std::vector<uint8_t>& dll_bytes,
                             const std::filesystem::path& out_dir,
                             const std::function<void(const std::string&)>& log,
                             std::string* out_error) {
    const std::string digest = Sha256::DigestHex(dll_bytes.data(), dll_bytes.size());
    if (digest != fsr4_sdk::kSdkSha256) {
        if (out_error) {
            *out_error = "Unexpected FSR4 SDK DLL SHA-256: " + digest +
                         " (expected " + fsr4_sdk::kSdkSha256 + ")";
        }
        return false;
    }

    std::error_code ec;
    std::filesystem::create_directories(out_dir, ec);
    if (ec) {
        if (out_error) *out_error = "Failed to create output directory: " + out_dir.string();
        return false;
    }

    // Deduplicate identical payloads using hard links (19 MB total vs ~2 GB).
    std::unordered_map<std::string, std::filesystem::path> written_by_hash;
    bool hardlink_warned = false;
    auto store = [&](const std::filesystem::path& path, const uint8_t* data, size_t size) -> bool {
        std::error_code lec;
        std::filesystem::remove(path, lec);
        const std::string h = Sha256::DigestHex(data, size);
        auto it = written_by_hash.find(h);
        if (it != written_by_hash.end()) {
            std::filesystem::create_hard_link(it->second, path, lec);
            if (!lec) return true;
            if (!hardlink_warned) {
                hardlink_warned = true;
                if (out_error) {
                    *out_error = "Filesystem does not support hard links; aborting FSR 4.1.2 extraction to avoid ~2 GB duplicate files";
                }
                return false;
            }
        }
        if (!WriteBytes(path, data, size)) {
            if (out_error) *out_error = "Failed to write " + path.string();
            return false;
        }
        written_by_hash.emplace(h, path);
        return true;
    };

    std::unordered_map<uint64_t, std::vector<uint8_t>> spv_cache;
    auto get_spv = [&](fsr4_sdk::Span sp, PassKind kind, const std::vector<uint8_t>*& out_ptr) -> bool {
        const uint64_t key = (uint64_t(sp.offset) << 32) | (uint64_t(sp.size) << 3) | uint64_t(kind);
        auto it = spv_cache.find(key);
        if (it != spv_cache.end()) {
            out_ptr = &it->second;
            return true;
        }
        if (uint64_t(sp.offset) + uint64_t(sp.size) > dll_bytes.size()) {
            if (out_error) *out_error = "FSR4 shader span out of bounds";
            return false;
        }
        std::vector<uint32_t> words;
        if (!DecompressFxzf(dll_bytes.data() + sp.offset, sp.size, words, out_error)) {
            return false;
        }
        if (!NormalizeHalfImageIO(words)) {
            if (out_error) *out_error = "NormalizeHalfImageIO failed";
            return false;
        }
        PromoteImageWriteTexelsToVec4(words);
        NormalizeEntryPointAndBindings(words, kind);
        if (kind == PassKind::Pre || kind == PassKind::Post) {
            FixRecurrentFormat(words);
        }
        std::vector<uint8_t> bytes(words.size() * 4);
        std::memcpy(bytes.data(), words.data(), bytes.size());
        auto [ins_it, _] = spv_cache.emplace(key, std::move(bytes));
        out_ptr = &ins_it->second;
        return true;
    };

    static constexpr const char* kPresets[6] = {
        "native", "quality", "balanced", "performance", "drs", "ultraperf"
    };
    static constexpr const char* kTiers[3] = {"1080", "2160", "4320"};

    size_t shader_files = 0;
    size_t init_files = 0;
    for (const auto& v : fsr4_sdk::kVariants) {
        if (log) log(std::string("Extracting FSR 4.1.2 variant: ") + v.name);
        for (int pi = 0; pi < 6; ++pi) {
            const bool is_up = (pi == 5);
            const fsr4_sdk::Span init_sp = is_up ? v.init_ultraperf : v.init_default;
            if (uint64_t(init_sp.offset) + uint64_t(init_sp.size) > dll_bytes.size()) {
                if (out_error) *out_error = "FSR4 initializer span out of bounds";
                return false;
            }
            const std::filesystem::path init_path =
                out_dir / (std::string("fsr4_model_412_") + v.name + "_" + kPresets[pi] + "_initializers.bin");
            if (!store(init_path, dll_bytes.data() + init_sp.offset, init_sp.size)) {
                return false;
            }
            ++init_files;

            for (int ti = 0; ti < 3; ++ti) {
                const fsr4_sdk::Span* passes = v.shaders[(is_up ? 3 : 0) + ti];
                for (uint32_t pid = 0; pid < v.pass_count; ++pid) {
                    PassKind kind = PassKind::Model;
                    std::string fname = std::string("fsr4_model_412_") + v.name + "_" +
                                        kPresets[pi] + "_" + kTiers[ti] + "_";
                    if (pid == 0) {
                        kind = PassKind::Pre;
                        fname += "pre.spv";
                    } else if (pid == v.pass_count - 1) {
                        kind = PassKind::Post;
                        fname += "post.spv";
                    } else {
                        fname += "pass" + std::to_string(pid) + ".spv";
                    }
                    const std::vector<uint8_t>* spv = nullptr;
                    if (!get_spv(passes[pid], kind, spv)) return false;
                    if (!store(out_dir / fname, spv->data(), spv->size())) return false;
                    ++shader_files;
                }
            }
        }
    }

    const std::vector<uint8_t>* rcas_spv = nullptr;
    const std::vector<uint8_t>* spd_spv = nullptr;
    if (!get_spv(fsr4_sdk::kRcas, PassKind::Rcas, rcas_spv)) return false;
    if (!get_spv(fsr4_sdk::kSpd, PassKind::Spd, spd_spv)) return false;
    if (!WriteBytes(out_dir / "rcas_412.spv", rcas_spv->data(), rcas_spv->size()) ||
        !WriteBytes(out_dir / "spd_auto_exposure_412.spv", spd_spv->data(), spd_spv->size()) ||
        !WriteBytes(out_dir / "rcas.spv", rcas_spv->data(), rcas_spv->size()) ||
        !WriteBytes(out_dir / "spd_auto_exposure.spv", spd_spv->data(), spd_spv->size())) {
        if (out_error) *out_error = "Failed to write RCAS/SPD shaders";
        return false;
    }
    shader_files += 2;

    if (log) {
        log("FSR 4.1.2 ready: " + std::to_string(shader_files) + " shaders, " +
            std::to_string(init_files) + " initializers (" +
            std::to_string(spv_cache.size()) + " unique SPIR-V)");
    }
    return true;
}

} // namespace rc::fetch
