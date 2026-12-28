// SPDX-License-Identifier: MIT
// Direct C++ port of UniversalScalers-Vulkan tools/extract_xess.py, pack_xefg.py::rebind,
// and tools/dxil_to_spirv.cpp (linked in-process via libs/dxil-spirv + libs/zstd).
#include "xess_extract.h"
#include "sha256.h"

#include "dxil_spirv_c.h"
#include "zstd.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace rc::fetch {

namespace {

constexpr const char* kXessSrSha256 = "251659dd84a3e84de67c886a4186e01f3eca49b00641906fe38bb6b807e5d5b7";
constexpr const char* kXessFgSha256 = "ec5e0c65e075570c6ede72618bb666d0be0c2e10b2ea9762c0fe8cb8e375ab27";
constexpr uint8_t kZstdMagic[4] = {0x28u, 0xB5u, 0x2Fu, 0xFDu};

struct RootConstSpec {
    bool used{false};
    unsigned space{0};
    unsigned index{0};
    unsigned offset{0};
    unsigned count{0};
};

void Place(dxil_spv_vulkan_binding& to, const dxil_spv_d3d_binding& from) {
    to.set = from.register_space;
    to.binding = from.register_index;
}

void PlaceBuffer(dxil_spv_vulkan_binding& to, const dxil_spv_d3d_binding& from) {
    Place(to, from);
    if (from.kind == DXIL_SPV_RESOURCE_KIND_STRUCTURED_BUFFER ||
        from.kind == DXIL_SPV_RESOURCE_KIND_RAW_BUFFER) {
        to.descriptor_type = DXIL_SPV_VULKAN_DESCRIPTOR_TYPE_SSBO;
    }
}

dxil_spv_bool MapSrv(void*, const dxil_spv_d3d_binding* from, dxil_spv_srv_vulkan_binding* to) {
    *to = {};
    PlaceBuffer(to->buffer_binding, *from);
    to->offset_binding.set = 15;
    return DXIL_SPV_TRUE;
}

dxil_spv_bool MapUav(void*, const dxil_spv_uav_d3d_binding* from, dxil_spv_uav_vulkan_binding* to) {
    *to = {};
    PlaceBuffer(to->buffer_binding, from->d3d_binding);
    to->offset_binding.set = 15;
    return DXIL_SPV_TRUE;
}

dxil_spv_bool MapSampler(void*, const dxil_spv_d3d_binding* from, dxil_spv_vulkan_binding* to) {
    *to = {};
    Place(*to, *from);
    return DXIL_SPV_TRUE;
}

dxil_spv_bool MapCbv(void* userdata, const dxil_spv_d3d_binding* from,
                     dxil_spv_cbv_vulkan_binding* to) {
    *to = {};
    const auto* rc = static_cast<const RootConstSpec*>(userdata);
    if (rc && rc->used && rc->space == from->register_space && rc->index == from->register_index) {
        to->push_constant = DXIL_SPV_TRUE;
        to->vulkan.push_constant.offset_in_words = rc->offset;
    } else {
        Place(to->vulkan.uniform_binding, *from);
    }
    return DXIL_SPV_TRUE;
}

void RebindSpirv(std::vector<uint32_t>& words) {
    constexpr uint32_t kBindingUav = 16u;
    constexpr uint32_t kBindingCbv = 32u;
    constexpr uint32_t kBindingSampler = 48u;

    std::unordered_map<uint32_t, std::pair<uint32_t, std::vector<uint32_t>>> types;
    std::unordered_set<uint32_t> readonly;
    std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> variables;
    std::vector<std::tuple<size_t, uint32_t, std::vector<uint32_t>>> insts;

    size_t at = 5;
    while (at < words.size()) {
        const uint32_t count = words[at] >> 16;
        const uint32_t op = words[at] & 0xFFFFu;
        if (count == 0 || at + count > words.size()) break;
        std::vector<uint32_t> w(words.begin() + static_cast<ptrdiff_t>(at),
                                words.begin() + static_cast<ptrdiff_t>(at + count));
        if (op == 25 || op == 26 || op == 32) {
            types[w[1]] = {op, w};
        } else if (op == 71 && w.size() >= 3 && w[2] == 24) {
            readonly.insert(w[1]);
        } else if (op == 59 && w.size() >= 4) {
            auto tit = types.find(w[1]);
            if (tit != types.end() && tit->second.second.size() >= 4) {
                variables[w[2]] = {tit->second.second[3], w[3]};
            }
        }
        insts.emplace_back(at, op, std::move(w));
        at += count;
    }

    for (const auto& [off, op, w] : insts) {
        if (op != 71 || w.size() < 4 || w[2] != 33) continue;
        auto vit = variables.find(w[1]);
        if (vit == variables.end()) continue;
        const auto [pointee, storage] = vit->second;
        if (storage == 2) {
            words[off + 3] += kBindingCbv;
        } else if (storage == 12) {
            words[off + 3] += readonly.count(w[1]) ? 0u : kBindingUav;
        } else {
            auto tit = types.find(pointee);
            if (tit != types.end()) {
                if (tit->second.first == 26) {
                    words[off + 3] += kBindingSampler;
                } else if (tit->second.second.size() >= 8 && tit->second.second[7] == 2) {
                    words[off + 3] += kBindingUav;
                }
            }
        }
    }
}

bool ConvertDxilToSpirv(const std::vector<uint8_t>& dxil, RootConstSpec rc,
                        std::vector<uint8_t>& out_spv, std::string* out_error) {
    dxil_spv_parsed_blob blob{};
    dxil_spv_converter converter{};
    if (dxil.empty() ||
        dxil_spv_parse_dxil_blob(dxil.data(), dxil.size(), &blob) != DXIL_SPV_SUCCESS ||
        dxil_spv_create_converter(blob, &converter) != DXIL_SPV_SUCCESS) {
        if (blob) dxil_spv_parsed_blob_free(blob);
        if (out_error) *out_error = "dxil-spirv failed to parse shader blob";
        return false;
    }

    dxil_spv_converter_set_srv_remapper(converter, MapSrv, nullptr);
    dxil_spv_converter_set_uav_remapper(converter, MapUav, nullptr);
    dxil_spv_converter_set_sampler_remapper(converter, MapSampler, nullptr);
    dxil_spv_converter_set_cbv_remapper(converter, MapCbv, &rc);
    dxil_spv_converter_set_root_constant_word_count(converter, rc.offset + rc.count);

    const dxil_spv_option_shader_i8_dot dot = {{DXIL_SPV_OPTION_SHADER_I8_DOT}, DXIL_SPV_TRUE};
    const dxil_spv_option_ssbo_alignment alignment = {{DXIL_SPV_OPTION_SSBO_ALIGNMENT}, 1};
    const dxil_spv_option_typed_uav_read_without_format reads = {
        {DXIL_SPV_OPTION_TYPED_UAV_READ_WITHOUT_FORMAT}, DXIL_SPV_TRUE};
    const dxil_spv_option_scalar_block_layout scalar = {
        {DXIL_SPV_OPTION_SCALAR_BLOCK_LAYOUT}, DXIL_SPV_TRUE, DXIL_SPV_TRUE};
    const dxil_spv_options_float_controls_2 floats = {{DXIL_SPV_OPTION_FLOAT_CONTROLS_2}, DXIL_SPV_TRUE};
    for (const dxil_spv_option_base* opt :
         {&dot.base, &alignment.base, &reads.base, &scalar.base, &floats.base}) {
        dxil_spv_converter_add_option(converter, opt);
    }

    dxil_spv_compiled_spirv spirv{};
    const bool ok = dxil_spv_converter_run(converter) == DXIL_SPV_SUCCESS &&
                    dxil_spv_converter_get_compiled_spirv(converter, &spirv) == DXIL_SPV_SUCCESS &&
                    spirv.data && spirv.size >= 20 && (spirv.size % 4u) == 0;
    if (ok) {
        std::vector<uint32_t> words(spirv.size / 4);
        std::memcpy(words.data(), spirv.data, spirv.size);
        RebindSpirv(words);
        out_spv.resize(words.size() * 4);
        std::memcpy(out_spv.data(), words.data(), out_spv.size());
    } else if (out_error) {
        *out_error = "dxil-spirv conversion failed";
    }
    dxil_spv_converter_free(converter);
    dxil_spv_parsed_blob_free(blob);
    return ok;
}

uint16_t ReadU16(const uint8_t* p) {
    uint16_t v = 0;
    std::memcpy(&v, p, 2);
    return v;
}
uint32_t ReadU32(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}
int32_t ReadI32(const uint8_t* p) {
    int32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}

bool DecompressZstd(const uint8_t* data, size_t max_len, const uint8_t* dict, size_t dict_len,
                    std::vector<uint8_t>& out, std::string* out_error) {
    const size_t frame_sz = ZSTD_findFrameCompressedSize(data, max_len);
    if (ZSTD_isError(frame_sz)) {
        if (out_error) *out_error = "ZSTD_findFrameCompressedSize failed";
        return false;
    }
    const unsigned long long content_sz = ZSTD_getFrameContentSize(data, frame_sz);
    if (content_sz == ZSTD_CONTENTSIZE_ERROR || content_sz == ZSTD_CONTENTSIZE_UNKNOWN ||
        content_sz > (1ull << 28)) {
        if (out_error) *out_error = "Invalid ZSTD frame content size";
        return false;
    }
    out.resize(static_cast<size_t>(content_sz));
    ZSTD_DCtx* dctx = ZSTD_createDCtx();
    const size_t got = ZSTD_decompress_usingDict(dctx, out.data(), out.size(), data, frame_sz,
                                                 dict, dict_len);
    ZSTD_freeDCtx(dctx);
    if (ZSTD_isError(got) || got != out.size()) {
        if (out_error) *out_error = "ZSTD decompression failed";
        return false;
    }
    return true;
}

struct PeSection {
    uint32_t vaddr{0};
    uint32_t vsize{0};
    uint32_t rsize{0};
    uint32_t roff{0};
};

struct PeDll {
    const std::vector<uint8_t>& data;
    std::vector<PeSection> sections;

    bool Parse() {
        if (data.size() < 0x40) return false;
        const uint32_t pe = ReadU32(data.data() + 60);
        if (uint64_t(pe) + 24 > data.size()) return false;
        const uint16_t count = ReadU16(data.data() + pe + 6);
        const uint16_t opt_hdr = ReadU16(data.data() + pe + 20);
        const size_t table = size_t(pe) + 24 + opt_hdr;
        if (table + size_t(count) * 40 > data.size()) return false;
        sections.reserve(count);
        for (uint16_t i = 0; i < count; ++i) {
            const uint8_t* s = data.data() + table + size_t(i) * 40 + 8;
            sections.push_back({ReadU32(s), ReadU32(s + 4), ReadU32(s + 8), ReadU32(s + 12)});
        }
        return !sections.empty();
    }

    // Matches Python struct.unpack_from("<4I", ..., +8): {vsize, vaddr, rsize, roff}.
    bool Offset(uint32_t rva, size_t& out_off) const {
        for (const auto& s : sections) {
            // Note: in PeSection we stored the 4 raw uint32s in order: vsize, vaddr, rsize, roff.
            const uint32_t vsize = s.vaddr;
            const uint32_t addr = s.vsize;
            const uint32_t start = s.roff;
            if (rva >= addr && rva < addr + vsize) {
                out_off = size_t(start) + (rva - addr);
                return out_off <= data.size();
            }
        }
        return false;
    }

    // Exact byte matcher for extract_xess.py's regex:
    // store = \xc7\x44\x24.(....)  (8 bytes)
    // load  = \x48\x8d\x05(....)\x48\x89\x44\x24. (12 bytes)
    // pattern = store + store + load + load + store + store (56 bytes total!)
    bool ExtractShaders(const std::unordered_set<std::string>& wanted,
                        std::unordered_map<std::string, std::vector<uint8_t>>& out_found,
                        std::string* out_error) const {
        if (sections.empty()) return false;
        const uint32_t code_addr = sections[0].vsize; // 2nd uint32 = VirtualAddress
        const uint32_t code_size = sections[0].rsize; // 3rd uint32 = SizeOfRawData
        const uint32_t code_start = sections[0].roff; // 4th uint32 = PointerToRawData
        if (uint64_t(code_start) + code_size > data.size()) return false;
        const uint8_t* code = data.data() + code_start;

        auto is_store = [](const uint8_t* p) {
            return p[0] == 0xC7 && p[1] == 0x44 && p[2] == 0x24;
        };
        auto is_load = [](const uint8_t* p) {
            return p[0] == 0x48 && p[1] == 0x8D && p[2] == 0x05 &&
                   p[7] == 0x48 && p[8] == 0x89 && p[9] == 0x44 && p[10] == 0x24;
        };

        std::unordered_map<size_t, std::vector<uint8_t>> dicts;
        for (size_t i = 0; i + 56 <= code_size; ++i) {
            const uint8_t* p = code + i;
            if (!is_store(p) || !is_store(p + 8) ||
                !is_load(p + 16) || !is_load(p + 28) ||
                !is_store(p + 40) || !is_store(p + 48)) {
                continue;
            }
            const uint32_t packed = ReadU32(p + 4);
            const uint32_t size = ReadU32(p + 12);
            const int32_t disp_data = ReadI32(p + 19);
            const int32_t disp_dict = ReadI32(p + 31);
            const uint32_t dict_size = ReadU32(p + 44);
            const uint32_t data_rva = uint32_t(int64_t(code_addr) + int64_t(i + 23) + disp_data);
            const uint32_t dict_rva = uint32_t(int64_t(code_addr) + int64_t(i + 35) + disp_dict);
            size_t data_off = 0, dict_off = 0;
            if (!Offset(data_rva, data_off) || !Offset(dict_rva, dict_off)) continue;
            if (data_off + packed > data.size()) continue;

            auto dit = dicts.find(dict_off);
            if (dit == dicts.end()) {
                std::vector<uint8_t> dbytes;
                if (!DecompressZstd(data.data() + dict_off, data.size() - dict_off,
                                    nullptr, 0, dbytes, out_error)) {
                    continue;
                }
                if (dbytes.size() != dict_size) continue;
                dit = dicts.emplace(dict_off, std::move(dbytes)).first;
            }

            std::vector<uint8_t> framed;
            framed.reserve(4 + packed);
            framed.insert(framed.end(), kZstdMagic, kZstdMagic + 4);
            framed.insert(framed.end(), data.data() + data_off, data.data() + data_off + packed);

            std::vector<uint8_t> shader;
            std::string zerr;
            if (!DecompressZstd(framed.data(), framed.size(),
                                dit->second.data(), dit->second.size(), shader, &zerr)) {
                continue;
            }
            if (shader.size() != size) continue;
            const std::string key = Sha256::DigestHex(shader.data(), shader.size()).substr(0, 16);
            if (wanted.count(key) && !out_found.count(key)) {
                std::vector<uint8_t> dxbc;
                dxbc.reserve(4 + shader.size());
                dxbc.insert(dxbc.end(), {'D', 'X', 'B', 'C'});
                dxbc.insert(dxbc.end(), shader.begin(), shader.end());
                out_found.emplace(key, std::move(dxbc));
            }
        }
        if (out_found.size() < wanted.size()) {
            if (out_error) {
                *out_error = "XeSS shader scan found " + std::to_string(out_found.size()) +
                             " of " + std::to_string(wanted.size()) + " required shaders";
            }
            return false;
        }
        return true;
    }

    // Matches extract_xess.py::tables(first, last).
    std::vector<std::vector<uint8_t>> ExtractTables(size_t first, size_t last) const {
        std::vector<std::vector<uint8_t>> tables;
        std::vector<uint8_t> current;
        size_t end = size_t(-1);
        int64_t prev_at = -2;
        for (size_t i = first; i < last; ) {
            const uint8_t* p = data.data() + i;
            size_t len = 0;
            uint32_t at = 0;
            uint8_t val = 0;
            if (i + 8 <= last && p[0] == 0xC6 && p[1] == 0x84 && p[2] == 0x24) {
                at = ReadU32(p + 3);
                val = p[7];
                len = 8;
            } else if (i + 5 <= last && p[0] == 0xC6 && p[1] == 0x44 && p[2] == 0x24) {
                at = p[3];
                val = p[4];
                len = 5;
            } else {
                ++i;
                continue;
            }
            if (i != end || int64_t(at) != prev_at + 1) {
                if (current.size() >= 16) tables.push_back(current);
                current.clear();
            }
            current.push_back(val);
            end = i + len;
            prev_at = int64_t(at);
            i += len;
        }
        if (current.size() >= 16) tables.push_back(std::move(current));
        return tables;
    }
};

std::vector<uint8_t> Transpose(const uint8_t* data, const std::vector<size_t>& shape,
                               const std::vector<size_t>& order) {
    std::vector<size_t> strides(shape.size(), 1);
    for (int i = int(shape.size()) - 2; i >= 0; --i) {
        strides[size_t(i)] = strides[size_t(i) + 1] * shape[size_t(i) + 1];
    }
    std::vector<size_t> places = {0};
    for (size_t axis : order) {
        std::vector<size_t> next;
        next.reserve(places.size() * shape[axis]);
        for (size_t p : places) {
            for (size_t k = 0; k < shape[axis]; ++k) {
                next.push_back(p + k * strides[axis]);
            }
        }
        places.swap(next);
    }
    std::vector<uint8_t> out(places.size());
    for (size_t i = 0; i < places.size(); ++i) out[i] = data[places[i]];
    return out;
}

std::vector<uint8_t> BlendWeights(const uint8_t* data, size_t len, size_t outputs) {
    const size_t inputs = len / 9 / outputs;
    const size_t blocks = std::max<size_t>(inputs / 16, 1);
    return Transpose(data, {outputs / 16, 16, blocks, inputs / blocks / 4, 4, 9},
                     {0, 2, 5, 3, 1, 4});
}

std::vector<uint8_t> WidenI16ToI32(const std::vector<uint8_t>& src) {
    const size_t count = src.size() / 2;
    std::vector<uint8_t> out(count * 4);
    for (size_t i = 0; i < count; ++i) {
        int16_t v = 0;
        std::memcpy(&v, src.data() + i * 2, 2);
        const int32_t w = v;
        std::memcpy(out.data() + i * 4, &w, 4);
    }
    return out;
}

std::vector<uint8_t> ForUnsignedInputs(const std::vector<uint8_t>& biases,
                                       const std::vector<uint8_t>& scales,
                                       const std::vector<uint8_t>& weights) {
    const size_t count = biases.size() / 4;
    const size_t group = weights.size() / count;
    std::vector<uint8_t> out(biases.size());
    for (size_t i = 0; i < count; ++i) {
        int32_t sum = 0;
        for (size_t k = 0; k < group; ++k) {
            sum += static_cast<int8_t>(weights[i * group + k]);
        }
        float s = 0.0f, b = 0.0f;
        std::memcpy(&s, scales.data() + i * 4, 4);
        std::memcpy(&b, biases.data() + i * 4, 4);
        const float prod = s * static_cast<float>(sum);
        const float nb = b + 128.0f * prod;
        std::memcpy(out.data() + i * 4, &nb, 4);
    }
    return out;
}

void AppendLe32(std::vector<uint8_t>& v, uint32_t x) {
    const uint8_t b[4] = {uint8_t(x), uint8_t(x >> 8), uint8_t(x >> 16), uint8_t(x >> 24)};
    v.insert(v.end(), b, b + 4);
}
void AppendLe64(std::vector<uint8_t>& v, uint64_t x) {
    AppendLe32(v, uint32_t(x));
    AppendLe32(v, uint32_t(x >> 32));
}

bool WriteBytes(const std::filesystem::path& path, const uint8_t* data, size_t size) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
    return static_cast<bool>(f);
}

void Pad256(std::vector<uint8_t>& dst, const std::vector<uint8_t>& part) {
    dst.insert(dst.end(), part.begin(), part.end());
    const size_t rem = part.size() % 256;
    if (rem != 0) dst.insert(dst.end(), 256 - rem, 0);
}

} // namespace

bool ExtractXessSrFromSdkBytes(const std::vector<uint8_t>& dll_bytes,
                               const std::filesystem::path& out_dir,
                               const std::function<void(const std::string&)>& log,
                               std::string* out_error) {
    const std::string digest = Sha256::DigestHex(dll_bytes.data(), dll_bytes.size());
    if (digest != kXessSrSha256) {
        if (out_error) *out_error = "Unexpected libxess.dll SHA-256: " + digest;
        return false;
    }

    PeDll dll{dll_bytes, {}};
    if (!dll.Parse()) {
        if (out_error) *out_error = "Invalid PE header in libxess.dll";
        return false;
    }
    // Fix field ordering cleanly (PeSection stored raw {vsize, vaddr, rsize, roff}).
    struct SrShader { const char* key; unsigned reg; unsigned words; };
    static constexpr SrShader kSrShaders[14] = {
        {"b3e2831dedcc0606", 0, 28}, {"df92d5b1c1bb9b54", 3, 20},
        {"e0e4e342662e7a44", 0, 4},  {"d4199c755d804101", 0, 4},
        {"c683eb9e49d8ee4f", 0, 4},  {"80c7dbcb104e3510", 0, 4},
        {"44fc10315bbc074b", 0, 4},  {"4077830db57034cd", 0, 4},
        {"5e8e2d9aabb63ede", 0, 4},  {"23ea6204f29027de", 0, 4},
        {"5abe975bda776101", 0, 4},  {"e05ac5dd5c11f96c", 0, 4},
        {"8b7a3ae4814c4821", 0, 4},  {"84d0cc8e6baea770", 0, 4},
    };
    struct SrLayer { size_t outputs, inputs, scales_off, biases_off; };
    static constexpr SrLayer kSrLayers[12] = {
        {16, 16, 0x354F20, 0x3D9810}, {32, 16, 0x354F60, 0x3D9850},
        {64, 32, 0x354FE0, 0x3D98D0}, {128, 64, 0x3550E0, 0x3D99D0},
        {64, 128, 0x3552E0, 0x3D9BD0}, {64, 64, 0x3553E0, 0x354BD0},
        {32, 64, 0x3554E0, 0x354CD0}, {32, 32, 0x355560, 0x354D50},
        {16, 32, 0x3555E0, 0x354DD0}, {16, 16, 0x355620, 0x354E10},
        {16, 16, 0x355660, 0x354E50}, {16, 16, 0x3556F0, 0x354EE0},
    };

    std::unordered_set<std::string> wanted;
    for (const auto& s : kSrShaders) wanted.insert(s.key);
    std::unordered_map<std::string, std::vector<uint8_t>> dxil_map;
    if (log) log("Scanning libxess.dll for Zstd-compressed DXIL shaders...");
    if (!dll.ExtractShaders(wanted, dxil_map, out_error)) return false;

    std::vector<std::vector<uint8_t>> shaders(14);
    for (size_t i = 0; i < 14; ++i) {
        if (log) log("Converting XeSS shader " + std::to_string(i + 1) + "/14");
        RootConstSpec rc{true, 0, kSrShaders[i].reg, 0, kSrShaders[i].words};
        if (!ConvertDxilToSpirv(dxil_map.at(kSrShaders[i].key), rc, shaders[i], out_error)) {
            return false;
        }
    }

    std::vector<std::vector<uint8_t>> parts;
    parts.push_back(shaders[0]);
    parts.push_back(shaders[1]);
    size_t at = 0x39CAD0;
    for (size_t i = 0; i < 12; ++i) {
        const auto& l = kSrLayers[i];
        const size_t wlen = l.outputs * l.inputs * 9;
        std::vector<uint8_t> w(dll_bytes.begin() + static_cast<ptrdiff_t>(at),
                               dll_bytes.begin() + static_cast<ptrdiff_t>(at + wlen));
        at += wlen;
        std::vector<uint8_t> scales(dll_bytes.begin() + static_cast<ptrdiff_t>(l.scales_off),
                                    dll_bytes.begin() + static_cast<ptrdiff_t>(l.scales_off + l.outputs * 4));
        std::vector<uint8_t> biases(dll_bytes.begin() + static_cast<ptrdiff_t>(l.biases_off),
                                    dll_bytes.begin() + static_cast<ptrdiff_t>(l.biases_off + l.outputs * 4));
        if (i == 0) biases = ForUnsignedInputs(biases, scales, w);
        parts.push_back(shaders[2 + i]);
        parts.push_back(BlendWeights(w.data(), w.size(), l.outputs));
        parts.push_back(std::move(scales));
        parts.push_back(std::move(biases));
    }
    const std::array<std::tuple<size_t, size_t, size_t>, 3> resolve_cbvs = {{
        {at, 16, 512}, {0x3556A0, 4, 256}, {0x354E90, 4, 256}
    }};
    for (const auto& [start, sz, padded] : resolve_cbvs) {
        auto tr = Transpose(dll_bytes.data() + start, {5, 2, 2, sz}, {2, 1, 0, 3});
        tr.resize(padded, 0);
        parts.push_back(std::move(tr));
    }

    std::vector<uint8_t> model = {'X', 'E', 'S', 'S', 'V', 'K', '1', 0};
    AppendLe32(model, 2u);
    AppendLe32(model, static_cast<uint32_t>(parts.size()));
    std::vector<uint8_t> body;
    const size_t header_sz = model.size() + 24 * parts.size();
    for (const auto& part : parts) {
        const size_t pad = (16 - ((header_sz + body.size()) % 16)) % 16;
        body.insert(body.end(), pad, 0);
        AppendLe64(model, header_sz + body.size());
        AppendLe64(model, part.size());
        AppendLe32(model, Crc32(part.data(), part.size()));
        AppendLe32(model, 0u);
        body.insert(body.end(), part.begin(), part.end());
    }
    model.insert(model.end(), body.begin(), body.end());

    std::error_code ec;
    std::filesystem::create_directories(out_dir, ec);
    const auto out_path = out_dir / "xess-quality-1.xessvk";
    if (!WriteBytes(out_path, model.data(), model.size())) {
        if (out_error) *out_error = "Failed to write " + out_path.string();
        return false;
    }
    if (log) log("XeSS 2.0.2 ready: 14 shaders, " + std::to_string(model.size()) + " bytes");
    return true;
}

bool ExtractXefgFromSdkBytes(const std::vector<uint8_t>& dll_bytes,
                             const std::filesystem::path& out_dir,
                             const std::function<void(const std::string&)>& log,
                             std::string* out_error) {
    const std::string digest = Sha256::DigestHex(dll_bytes.data(), dll_bytes.size());
    if (digest != kXessFgSha256) {
        if (out_error) *out_error = "Unexpected libxess_fg.dll SHA-256: " + digest;
        return false;
    }

    PeDll dll{dll_bytes, {}};
    if (!dll.Parse()) {
        if (out_error) *out_error = "Invalid PE header in libxess_fg.dll";
        return false;
    }

    static constexpr std::pair<const char*, const char*> kFgShaders[33] = {
        {"luminance", "30547ffa52eb154c"}, {"coarse_down1", "5967af2e13c3a432"},
        {"coarse_down2", "52e8be0b65b290f3"}, {"coarse_a", "353eea934f9e3aa5"},
        {"coarse_b", "9e8ea1076c158a32"}, {"coarse_up", "c325d40e95160417"},
        {"coarse_resize", "d94ff9002b058e21"}, {"coarse_expand", "1bc7cc7331286073"},
        {"features", "c741c4ac1cdb7ca9"}, {"fine_down1", "0259b6958cc8591b"},
        {"fine_down2", "1f633a4fca323999"}, {"fine_a", "4c20b4b79174fac4"},
        {"fine_b", "6ff4695f5d869f04"}, {"fine_up", "607261022512bb85"},
        {"flow", "74fbf30d2793684a"}, {"splat", "bf0980b8fdd1f503"},
        {"warp", "6da21ba0b4d18769"}, {"blend_down1", "0ac484f31ebe83c9"},
        {"blend_down2", "063f906a012c531f"}, {"blend_down3", "78db07bfd7e89431"},
        {"blend_down4", "e9465e2c79b93d15"}, {"blend_middle", "c6bb3af2108d6379"},
        {"blend_up4", "84c45780712849ad"}, {"blend_mix4", "77c575de36591226"},
        {"blend_up3", "eac0c1351ba45668"}, {"blend_mix3", "f6abdf892670464d"},
        {"blend_up", "085c060827e438e2"}, {"blend_mix2", "2cd452d82f2da842"},
        {"output", "b5ccfee1b750263e"}, {"splat_inverted", "bf34ed4d2addd357"},
        {"warp_inverted", "f593b67debb60005"}, {"warp_full", "8053749b30d6ee18"},
        {"warp_full_inverted", "8053749b30d6ee18"},
    };

    const auto tables = dll.ExtractTables(0xC2EE8, 0xF00BD);
    size_t ti = 0;
    auto next_table = [&]() -> const std::vector<uint8_t>& { return tables.at(ti++); };
    size_t at = 0x257270;
    auto take = [&](size_t sz) -> const uint8_t* {
        const uint8_t* p = dll_bytes.data() + at;
        at += sz;
        return p;
    };

    std::vector<uint8_t> weights;
    auto add_motion = [&](size_t outer, size_t outputs, size_t inputs) {
        auto second = WidenI16ToI32(next_table());
        const auto& first = next_table();
        const uint8_t* w = take(outer * outputs * inputs * 576);
        Pad256(weights, Transpose(w, {outer, outputs, 4, inputs, 4, 4, 9}, {0, 3, 1, 6, 4, 2, 5}));
        Pad256(weights, first);
        Pad256(weights, second);
    };
    auto add_upsample = [&](size_t channels) {
        const uint8_t* w = take(channels * 20);
        Pad256(weights, Transpose(w, {5, 4, channels / 4, 4}, {2, 0, 1, 3}));
        Pad256(weights, next_table());
    };
    auto add_blend = [&](size_t outputs, size_t inputs, bool is_unsigned = false) {
        const uint8_t* w = take(outputs * inputs * 9);
        const auto& scales = next_table();
        std::vector<uint8_t> biases = next_table();
        if (is_unsigned) {
            std::vector<uint8_t> wv(w, w + outputs * inputs * 9);
            biases = ForUnsignedInputs(biases, scales, wv);
        }
        Pad256(weights, BlendWeights(w, outputs * inputs * 9, outputs));
        Pad256(weights, scales);
        Pad256(weights, biases);
    };

    // First coarse layer: 3 inputs -> padded to 4, 112 outputs -> padded to 128.
    auto c_second = WidenI16ToI32(next_table());
    auto c_first = next_table();
    const uint8_t* c_w = take(3024);
    std::vector<uint8_t> c_wp;
    c_wp.reserve(4608);
    for (size_t i = 0; i < 3024; i += 27) {
        c_wp.insert(c_wp.end(), c_w + i, c_w + i + 27);
        c_wp.insert(c_wp.end(), 9, 0);
    }
    c_wp.resize(4608, 0);
    c_first.resize(512, 0);
    c_second.resize(512, 0);
    Pad256(weights, Transpose(c_wp.data(), {32, 4, 4, 9}, {0, 3, 1, 2}));
    Pad256(weights, c_first);
    Pad256(weights, c_second);
    add_motion(28, 2, 7);
    for (int i = 0; i < 6; ++i) add_motion(28, 2, 14);
    add_upsample(224);

    auto f_second = WidenI16ToI32(next_table());
    const auto& f_first = next_table();
    Pad256(weights, Transpose(take(2304), {8, 4, 2, 4, 9}, {0, 4, 2, 1, 3}));
    Pad256(weights, f_first);
    Pad256(weights, f_second);
    add_motion(4, 4, 2);
    for (int i = 0; i < 6; ++i) add_motion(4, 4, 4);
    add_upsample(64);

    // Warp's small layer: 16 rows of 76 bytes padded to 80 bytes.
    const uint8_t* ww = take(1216);
    std::vector<uint8_t> wext(ww, ww + 1216);
    wext.insert(wext.end(), 4, 0);
    std::vector<uint8_t> wrows;
    wrows.reserve(16 * 80);
    for (size_t r = 0; r < 16; ++r) {
        wrows.insert(wrows.end(), wext.begin() + static_cast<ptrdiff_t>(76 * r),
                     wext.begin() + static_cast<ptrdiff_t>(76 * r + 80));
    }
    const auto& w_scales = next_table();
    const auto& w_biases = next_table();
    Pad256(weights, Transpose(wrows.data(), {16, 20, 4}, {1, 0, 2}));
    Pad256(weights, w_scales);
    Pad256(weights, ForUnsignedInputs(w_biases, w_scales, wrows));
    Pad256(weights, std::vector<uint8_t>(dll_bytes.begin() + 0xF41650,
                                         dll_bytes.begin() + 0xF41650 + 1024));

    add_blend(16, 16, true);
    const std::array<std::pair<size_t, size_t>, 10> blends = {{
        {32, 16}, {64, 32}, {128, 64}, {64, 128}, {64, 64},
        {32, 64}, {32, 32}, {16, 32}, {16, 16}, {16, 16},
    }};
    for (const auto& [o, i] : blends) add_blend(o, i);
    const uint8_t* out_w = take(320);
    add_blend(16, 16);
    Pad256(weights, std::vector<uint8_t>(out_w, out_w + 320));
    Pad256(weights, next_table());
    Pad256(weights, next_table());

    std::unordered_set<std::string> wanted;
    for (const auto& [name, key] : kFgShaders) wanted.insert(key);
    std::unordered_map<std::string, std::vector<uint8_t>> dxil_map;
    if (log) log("Scanning libxess_fg.dll for Zstd-compressed DXIL shaders...");
    if (!dll.ExtractShaders(wanted, dxil_map, out_error)) return false;

    std::error_code ec;
    std::filesystem::create_directories(out_dir, ec);

    std::unordered_map<std::string, std::vector<uint8_t>> spv_cache;
    for (size_t i = 0; i < 33; ++i) {
        const auto [name, key] = kFgShaders[i];
        auto it = spv_cache.find(key);
        if (it == spv_cache.end()) {
            std::vector<uint8_t> spv;
            if (!ConvertDxilToSpirv(dxil_map.at(key), {}, spv, out_error)) return false;
            it = spv_cache.emplace(key, std::move(spv)).first;
        }
        if (!WriteBytes(out_dir / (std::string(name) + ".spv"), it->second.data(), it->second.size())) {
            if (out_error) *out_error = std::string("Failed to write ") + name + ".spv";
            return false;
        }
    }
    if (!WriteBytes(out_dir / "weights.bin", weights.data(), weights.size())) {
        if (out_error) *out_error = "Failed to write weights.bin";
        return false;
    }
    if (log) log("XeFG 1.3 ready: 33 shaders, " + std::to_string(weights.size()) + " bytes weights");
    return true;
}

} // namespace rc::fetch
