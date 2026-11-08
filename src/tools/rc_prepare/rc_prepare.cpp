#include "rc_prepare.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <tuple>
#include <variant>
#include <vector>

namespace rc {
namespace {

// ============================================================================
// Cryptographic Hash Implementations (Self-contained SHA-1 & SHA-256)
// ============================================================================

inline uint32_t rotl32(uint32_t x, uint32_t n) {
    return (x << n) | (x >> (32 - n));
}

inline uint32_t rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32 - n));
}

class SHA1 {
public:
    SHA1() { reset(); }

    void reset() {
        h_[0] = 0x67452301;
        h_[1] = 0xefcdab89;
        h_[2] = 0x98badcfe;
        h_[3] = 0x10325476;
        h_[4] = 0xc3d2e1f0;
        total_len_ = 0;
        buf_len_ = 0;
    }

    void update(const void* data, size_t len) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(data);
        total_len_ += len;
        while (len > 0) {
            size_t to_copy = std::min(len, 64 - buf_len_);
            std::memcpy(buf_ + buf_len_, p, to_copy);
            buf_len_ += to_copy;
            p += to_copy;
            len -= to_copy;
            if (buf_len_ == 64) {
                process_block(buf_);
                buf_len_ = 0;
            }
        }
    }

    std::vector<uint8_t> finalize() {
        uint64_t total_bits = total_len_ * 8;
        uint8_t pad = 0x80;
        update(&pad, 1);
        uint8_t zero = 0x00;
        while (buf_len_ != 56) {
            update(&zero, 1);
        }
        uint8_t len_bytes[8];
        for (int i = 0; i < 8; ++i) {
            len_bytes[i] = static_cast<uint8_t>((total_bits >> ((7 - i) * 8)) & 0xff);
        }
        update(len_bytes, 8);

        std::vector<uint8_t> digest(20);
        for (int i = 0; i < 5; ++i) {
            digest[i * 4 + 0] = static_cast<uint8_t>((h_[i] >> 24) & 0xff);
            digest[i * 4 + 1] = static_cast<uint8_t>((h_[i] >> 16) & 0xff);
            digest[i * 4 + 2] = static_cast<uint8_t>((h_[i] >> 8) & 0xff);
            digest[i * 4 + 3] = static_cast<uint8_t>((h_[i] >> 0) & 0xff);
        }
        return digest;
    }

private:
    void process_block(const uint8_t* block) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            w[i] = (uint32_t(block[i * 4]) << 24) |
                   (uint32_t(block[i * 4 + 1]) << 16) |
                   (uint32_t(block[i * 4 + 2]) << 8) |
                   (uint32_t(block[i * 4 + 3]));
        }
        for (int i = 16; i < 80; ++i) {
            w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }

        uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20) {
                f = (b & c) | ((~b) & d);
                k = 0x5a827999;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ed9eba1;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8f1bbcdc;
            } else {
                f = b ^ c ^ d;
                k = 0xca62c1d6;
            }
            uint32_t temp = rotl32(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = rotl32(b, 30);
            b = a;
            a = temp;
        }

        h_[0] += a;
        h_[1] += b;
        h_[2] += c;
        h_[3] += d;
        h_[4] += e;
    }

    uint32_t h_[5];
    uint64_t total_len_;
    uint8_t buf_[64];
    size_t buf_len_;
};

class SHA256 {
public:
    SHA256() { reset(); }

    void reset() {
        h_[0] = 0x6a09e667;
        h_[1] = 0xbb67ae85;
        h_[2] = 0x3c6ef372;
        h_[3] = 0xa54ff53a;
        h_[4] = 0x510e527f;
        h_[5] = 0x9b05688c;
        h_[6] = 0x1f83d9ab;
        h_[7] = 0x5be0cd19;
        total_len_ = 0;
        buf_len_ = 0;
    }

    void update(const void* data, size_t len) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(data);
        total_len_ += len;
        while (len > 0) {
            size_t to_copy = std::min(len, 64 - buf_len_);
            std::memcpy(buf_ + buf_len_, p, to_copy);
            buf_len_ += to_copy;
            p += to_copy;
            len -= to_copy;
            if (buf_len_ == 64) {
                process_block(buf_);
                buf_len_ = 0;
            }
        }
    }

    std::vector<uint8_t> finalize() {
        uint64_t total_bits = total_len_ * 8;
        uint8_t pad = 0x80;
        update(&pad, 1);
        uint8_t zero = 0x00;
        while (buf_len_ != 56) {
            update(&zero, 1);
        }
        uint8_t len_bytes[8];
        for (int i = 0; i < 8; ++i) {
            len_bytes[i] = static_cast<uint8_t>((total_bits >> ((7 - i) * 8)) & 0xff);
        }
        update(len_bytes, 8);

        std::vector<uint8_t> digest(32);
        for (int i = 0; i < 8; ++i) {
            digest[i * 4 + 0] = static_cast<uint8_t>((h_[i] >> 24) & 0xff);
            digest[i * 4 + 1] = static_cast<uint8_t>((h_[i] >> 16) & 0xff);
            digest[i * 4 + 2] = static_cast<uint8_t>((h_[i] >> 8) & 0xff);
            digest[i * 4 + 3] = static_cast<uint8_t>((h_[i] >> 0) & 0xff);
        }
        return digest;
    }

    std::string hex_digest() {
        auto d = finalize();
        std::ostringstream ss;
        for (uint8_t b : d) {
            ss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(b);
        }
        return ss.str();
    }

    static std::string hash_bytes(const void* data, size_t len) {
        SHA256 ctx;
        ctx.update(data, len);
        return ctx.hex_digest();
    }

private:
    void process_block(const uint8_t* block) {
        static const uint32_t k[64] = {
            0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
            0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
            0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
            0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
            0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
            0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
            0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
            0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
        };

        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (uint32_t(block[i * 4]) << 24) |
                   (uint32_t(block[i * 4 + 1]) << 16) |
                   (uint32_t(block[i * 4 + 2]) << 8) |
                   (uint32_t(block[i * 4 + 3]));
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }

        uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3];
        uint32_t e = h_[4], f = h_[5], g = h_[6], h = h_[7];

        for (int i = 0; i < 64; ++i) {
            uint32_t s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t temp1 = h + s1 + ch + k[i] + w[i];
            uint32_t s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t temp2 = s0 + maj;

            h = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }

        h_[0] += a;
        h_[1] += b;
        h_[2] += c;
        h_[3] += d;
        h_[4] += e;
        h_[5] += f;
        h_[6] += g;
        h_[7] += h;
    }

    uint32_t h_[8];
    uint64_t total_len_;
    uint8_t buf_[64];
    size_t buf_len_;
};

// ============================================================================
// Endian & Binary Read/Write Helpers
// ============================================================================

inline uint16_t read_u16_le(const uint8_t* p) {
    return uint16_t(p[0]) | (uint16_t(p[1]) << 8);
}

inline uint32_t read_u32_le(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

inline uint64_t read_u64_le(const uint8_t* p) {
    return uint64_t(p[0]) | (uint64_t(p[1]) << 8) | (uint64_t(p[2]) << 16) | (uint64_t(p[3]) << 24) |
           (uint64_t(p[4]) << 32) | (uint64_t(p[5]) << 40) | (uint64_t(p[6]) << 48) | (uint64_t(p[7]) << 56);
}

inline int64_t read_i64_le(const uint8_t* p) {
    return static_cast<int64_t>(read_u64_le(p));
}

inline void write_u32_le(uint8_t* p, uint32_t val) {
    p[0] = static_cast<uint8_t>(val);
    p[1] = static_cast<uint8_t>(val >> 8);
    p[2] = static_cast<uint8_t>(val >> 16);
    p[3] = static_cast<uint8_t>(val >> 24);
}

inline void write_u64_le(uint8_t* p, uint64_t val) {
    for (int i = 0; i < 8; ++i) {
        p[i] = static_cast<uint8_t>(val >> (i * 8));
    }
}

inline void write_i64_le(uint8_t* p, int64_t val) {
    write_u64_le(p, static_cast<uint64_t>(val));
}

inline std::vector<uint8_t> read_file_bytes(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        throw std::runtime_error("failed to open file: " + path.string());
    }
    std::streamsize size = file.tellg();
    file.seekg(0, std::ios::beg);
    std::vector<uint8_t> buffer(static_cast<size_t>(size));
    if (size > 0 && !file.read(reinterpret_cast<char*>(buffer.data()), size)) {
        throw std::runtime_error("failed to read file: " + path.string());
    }
    return buffer;
}

// ============================================================================
// NID & Base64 / ID Encoding
// ============================================================================

inline std::string base64_encode_8bytes_nid(const uint8_t* data) {
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    std::string res;
    res.reserve(11);
    // 3 bytes -> 4 chars
    res.push_back(alphabet[(data[0] >> 2) & 0x3f]);
    res.push_back(alphabet[((data[0] & 0x03) << 4) | ((data[1] >> 4) & 0x0f)]);
    res.push_back(alphabet[((data[1] & 0x0f) << 2) | ((data[2] >> 6) & 0x03)]);
    res.push_back(alphabet[data[2] & 0x3f]);
    // 3 bytes -> 4 chars
    res.push_back(alphabet[(data[3] >> 2) & 0x3f]);
    res.push_back(alphabet[((data[3] & 0x03) << 4) | ((data[4] >> 4) & 0x0f)]);
    res.push_back(alphabet[((data[4] & 0x0f) << 2) | ((data[5] >> 6) & 0x03)]);
    res.push_back(alphabet[data[5] & 0x3f]);
    // 2 bytes -> 3 chars (stripping '=' padding)
    res.push_back(alphabet[(data[6] >> 2) & 0x3f]);
    res.push_back(alphabet[((data[6] & 0x03) << 4) | ((data[7] >> 4) & 0x0f)]);
    res.push_back(alphabet[(data[7] & 0x0f) << 2]);
    return res;
}

inline std::string compute_nid(const std::string& name) {
    static const uint8_t salt[16] = {
        0x51, 0x8d, 0x64, 0xa6, 0x35, 0xde, 0xd8, 0xc1,
        0xe6, 0xb0, 0x39, 0xb1, 0xc3, 0xe5, 0x52, 0x30
    };
    SHA1 ctx;
    ctx.update(name.data(), name.size());
    ctx.update(salt, 16);
    auto digest = ctx.finalize();
    uint8_t rev[8];
    for (int i = 0; i < 8; ++i) {
        rev[i] = digest[7 - i];
    }
    return base64_encode_8bytes_nid(rev);
}

inline std::string encode_id(uint64_t value) {
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    std::string result;
    result.push_back(alphabet[value & 63]);
    value >>= 6;
    while (value != 0) {
        result.push_back(alphabet[value & 63]);
        value >>= 6;
    }
    std::reverse(result.begin(), result.end());
    return result;
}

// ============================================================================
// SFO Parsing
// ============================================================================

std::map<std::string, std::variant<std::string, uint32_t>> parse_sfo(const std::vector<uint8_t>& data) {
    std::map<std::string, std::variant<std::string, uint32_t>> result;
    if (data.size() < 20) return result;
    if (std::memcmp(data.data(), "\0PSF", 4) != 0) {
        throw std::runtime_error("bad SFO signature");
    }
    uint32_t keys = read_u32_le(data.data() + 8);
    uint32_t values = read_u32_le(data.data() + 12);
    uint32_t count = read_u32_le(data.data() + 16);

    for (uint32_t i = 0; i < count; ++i) {
        size_t entry_off = 20 + i * 16;
        if (entry_off + 16 > data.size()) break;
        uint16_t key_off = read_u16_le(data.data() + entry_off);
        uint16_t fmt = read_u16_le(data.data() + entry_off + 2);
        uint32_t size = read_u32_le(data.data() + entry_off + 4);
        uint32_t val_off = read_u32_le(data.data() + entry_off + 12);

        size_t k_pos = keys + key_off;
        if (k_pos >= data.size()) continue;
        const char* k_start = reinterpret_cast<const char*>(data.data() + k_pos);
        const char* k_end = reinterpret_cast<const char*>(std::memchr(k_start, 0, data.size() - k_pos));
        if (!k_end) continue;
        std::string k(k_start, k_end - k_start);

        size_t v_pos = values + val_off;
        if (v_pos + size > data.size()) continue;

        if (fmt == 0x404) {
            if (size >= 4) {
                result[k] = read_u32_le(data.data() + v_pos);
            }
        } else {
            const char* v_start = reinterpret_cast<const char*>(data.data() + v_pos);
            size_t actual_len = size;
            while (actual_len > 0 && v_start[actual_len - 1] == '\0') {
                actual_len--;
            }
            result[k] = std::string(v_start, actual_len);
        }
    }
    return result;
}

// ============================================================================
// ELF & SELF Structures
// ============================================================================

struct Elf64_Phdr {
    uint32_t type = 0;
    uint32_t flags = 0;
    uint64_t offset = 0;
    uint64_t vaddr = 0;
    uint64_t paddr = 0;
    uint64_t filesz = 0;
    uint64_t memsz = 0;
    uint64_t align = 0;
};

struct Elf64_Ehdr {
    uint8_t ident[16] = {0};
    uint16_t type = 0;
    uint16_t machine = 0;
    uint32_t version = 0;
    uint64_t entry = 0;
    uint64_t phoff = 0;
    uint64_t shoff = 0;
    uint32_t flags = 0;
    uint16_t ehsize = 0;
    uint16_t phentsize = 0;
    uint16_t phnum = 0;
    uint16_t shentsize = 0;
    uint16_t shnum = 0;
    uint16_t shstrndx = 0;
};

struct SymbolIdentity {
    std::string nid;
    std::pair<std::string, uint16_t> lib;
    std::pair<std::string, uint16_t> mod;

    bool operator==(const SymbolIdentity& o) const {
        return nid == o.nid && lib == o.lib && mod == o.mod;
    }
    bool operator<(const SymbolIdentity& o) const {
        if (nid != o.nid) return nid < o.nid;
        if (lib != o.lib) return lib < o.lib;
        return mod < o.mod;
    }
};

struct Symbol {
    std::string name;
    uint8_t type = 0;
    uint8_t binding = 0;
    uint16_t section = 0;
    uint64_t value = 0;
    uint64_t size = 0;
    std::optional<SymbolIdentity> identity;
};

struct SegmentEntry {
    uint64_t vaddr = 0;
    uint64_t memsz = 0;
    uint64_t flags = 0;
};

struct RelocEntry {
    uint64_t target = 0;
    uint64_t kind = 0;
    int64_t sym_or_val = 0;
    int64_t addend = 0;
};

struct ParsedModule {
    std::vector<uint8_t> source;
    std::vector<uint8_t> elf;
    Elf64_Ehdr header;
    std::vector<Elf64_Phdr> ph;
    std::map<uint64_t, uint64_t> tags;
    std::vector<std::pair<uint64_t, uint64_t>> dynamic_tags;
    std::map<std::string, std::pair<std::string, uint16_t>> libraries;
    std::map<std::string, std::pair<std::string, uint16_t>> modules;
    std::vector<Symbol> symbols;
    std::vector<std::tuple<uint64_t, uint64_t, uint64_t, int64_t>> relocs; // target, kind, sym, addend
    std::string sha256;
    std::vector<int> missing;

    std::optional<SymbolIdentity> get_identity(const std::string& name) const {
        auto p1 = name.find('#');
        if (p1 == std::string::npos) return std::nullopt;
        auto p2 = name.find('#', p1 + 1);
        if (p2 == std::string::npos) return std::nullopt;
        if (name.find('#', p2 + 1) != std::string::npos) return std::nullopt;

        std::string n = name.substr(0, p1);
        std::string lib_key = name.substr(p1 + 1, p2 - p1 - 1);
        std::string mod_key = name.substr(p2 + 1);

        auto it_lib = libraries.find(lib_key);
        auto it_mod = modules.find(mod_key);
        if (it_lib == libraries.end() || it_mod == modules.end()) {
            return std::nullopt;
        }
        return SymbolIdentity{n, it_lib->second, it_mod->second};
    }
};

void parse_elf_headers(const uint8_t* data, size_t size, size_t base,
                       Elf64_Ehdr& header, std::vector<Elf64_Phdr>& ph) {
    if (base + 64 > size) {
        throw std::runtime_error("ELF header out of bounds");
    }
    const uint8_t* p = data + base;
    std::memcpy(header.ident, p, 16);
    static const uint8_t elf_ident_prefix[7] = { 0x7f, 'E', 'L', 'F', 0x02, 0x01, 0x01 };
    if (std::memcmp(header.ident, elf_ident_prefix, 7) != 0 || read_u16_le(p + 18) != 62) {
        throw std::runtime_error("expected little-endian x86-64 ELF");
    }
    header.type = read_u16_le(p + 16);
    header.machine = read_u16_le(p + 18);
    header.version = read_u32_le(p + 20);
    header.entry = read_u64_le(p + 24);
    header.phoff = read_u64_le(p + 32);
    header.shoff = read_u64_le(p + 40);
    header.flags = read_u32_le(p + 48);
    header.ehsize = read_u16_le(p + 52);
    header.phentsize = read_u16_le(p + 54);
    header.phnum = read_u16_le(p + 56);
    header.shentsize = read_u16_le(p + 58);
    header.shnum = read_u16_le(p + 60);
    header.shstrndx = read_u16_le(p + 62);

    if (header.phentsize != 56 || header.phnum == 0 || header.phnum >= 256) {
        throw std::runtime_error("unsupported program headers");
    }

    if (base + header.phoff + header.phnum * 56 > size) {
        throw std::runtime_error("program headers out of bounds");
    }

    ph.resize(header.phnum);
    for (uint16_t i = 0; i < header.phnum; ++i) {
        const uint8_t* ph_ptr = data + base + header.phoff + i * 56;
        ph[i].type = read_u32_le(ph_ptr);
        ph[i].flags = read_u32_le(ph_ptr + 4);
        ph[i].offset = read_u64_le(ph_ptr + 8);
        ph[i].vaddr = read_u64_le(ph_ptr + 16);
        ph[i].paddr = read_u64_le(ph_ptr + 24);
        ph[i].filesz = read_u64_le(ph_ptr + 32);
        ph[i].memsz = read_u64_le(ph_ptr + 40);
        ph[i].align = read_u64_le(ph_ptr + 48);
    }
}

void parse_self_or_elf(const std::vector<uint8_t>& data,
                       std::vector<uint8_t>& elf,
                       Elf64_Ehdr& header,
                       std::vector<Elf64_Phdr>& ph,
                       std::vector<int>& missing) {
    if (data.size() < 4) {
        throw std::runtime_error("file too short");
    }
    missing.clear();

    static const uint8_t elf_magic[4] = { 0x7f, 'E', 'L', 'F' };
    if (std::memcmp(data.data(), elf_magic, 4) == 0) {
        parse_elf_headers(data.data(), data.size(), 0, header, ph);
        uint64_t end = header.phoff + header.phnum * 56;
        for (const auto& p : ph) {
            end = std::max(end, p.offset + p.filesz);
        }
        if (end > 512 * 1024 * 1024) {
            throw std::runtime_error("probe image exceeds 512 MiB limit");
        }
        if (end > data.size()) {
            throw std::runtime_error("ELF image truncated");
        }
        elf.assign(data.begin(), data.begin() + end);
        return;
    }

    static const uint8_t self_magic[4] = { 0x4f, 0x15, 0x3d, 0x1d };
    if (std::memcmp(data.data(), self_magic, 4) != 0) {
        throw std::runtime_error("expected PS4 SELF or ELF (eboot.bin is neither: encrypted or damaged dump?)");
    }
    if (data.size() < 32) {
        throw std::runtime_error("SELF header truncated");
    }
    uint16_t count = read_u16_le(data.data() + 24);
    size_t base = 32 + count * 32;

    parse_elf_headers(data.data(), data.size(), base, header, ph);

    uint64_t end = 0;
    for (const auto& p : ph) {
        end = std::max(end, p.offset + p.filesz);
    }
    if (end > 512 * 1024 * 1024) {
        throw std::runtime_error("probe image exceeds 512 MiB limit");
    }

    elf.assign(end, 0);
    uint64_t header_end = header.phoff + header.phnum * 56;
    if (base + header_end > data.size()) {
        throw std::runtime_error("SELF header end out of bounds");
    }
    std::memcpy(elf.data(), data.data() + base, header_end);

    std::vector<std::pair<uint64_t, uint64_t>> covered;
    covered.push_back({0, header_end});

    for (uint16_t i = 0; i < count; ++i) {
        size_t ent_off = 32 + i * 32;
        if (ent_off + 32 > data.size()) {
            throw std::runtime_error("SELF segment entry out of bounds");
        }
        uint64_t flags = read_u64_le(data.data() + ent_off);
        uint64_t off = read_u64_le(data.data() + ent_off + 8);
        uint64_t size = read_u64_le(data.data() + ent_off + 16);
        uint64_t mem = read_u64_le(data.data() + ent_off + 24);

        if (!(flags & 0x800)) continue;
        if (flags & 10) {
            throw std::runtime_error("encrypted/compressed SELF segment is unsupported");
        }
        size_t index = (flags >> 20) & 4095;
        if (index >= ph.size()) {
            throw std::runtime_error("invalid segment index");
        }
        const auto& p = ph[index];
        if (size != p.filesz || size != mem) {
            throw std::runtime_error("unsupported blocked segment layout");
        }
        if (off + size > data.size() || p.offset + size > elf.size()) {
            throw std::runtime_error("SELF segment copy out of bounds");
        }
        std::memcpy(elf.data() + p.offset, data.data() + off, size);
        covered.push_back({p.offset, p.offset + size});
    }

    for (size_t i = 0; i < ph.size(); ++i) {
        const auto& p = ph[i];
        if (p.filesz > 0) {
            bool is_covered = false;
            for (const auto& [a, z] : covered) {
                if (a <= p.offset && p.offset + p.filesz <= z) {
                    is_covered = true;
                    break;
                }
            }
            if (!is_covered) {
                missing.push_back(static_cast<int>(i));
                if (p.type == 1 || p.type == 2 || p.type == 0x61000000 || p.type == 0x61000010) {
                    throw std::runtime_error("required segment " + std::to_string(i) + " is unavailable");
                }
            }
        }
    }
}

ParsedModule parse_module(const std::filesystem::path& path) {
    ParsedModule m;
    m.source = read_file_bytes(path);
    m.sha256 = SHA256::hash_bytes(m.source.data(), m.source.size());

    parse_self_or_elf(m.source, m.elf, m.header, m.ph, m.missing);

    auto it_dyn = std::find_if(m.ph.begin(), m.ph.end(), [](const Elf64_Phdr& p) { return p.type == 2; });
    if (it_dyn == m.ph.end()) {
        throw std::runtime_error("missing PT_DYNAMIC in " + path.filename().string());
    }

    for (size_t pos = it_dyn->offset; pos + 16 <= it_dyn->offset + it_dyn->filesz; pos += 16) {
        uint64_t tag = read_u64_le(m.elf.data() + pos);
        uint64_t val = read_u64_le(m.elf.data() + pos + 8);
        if (tag == 0) break;
        m.dynamic_tags.push_back({tag, val});
        m.tags[tag] = val;
    }

    auto it_lib = std::find_if(m.ph.begin(), m.ph.end(), [](const Elf64_Phdr& p) { return p.type == 0x61000000; });
    if (it_lib == m.ph.end()) {
        throw std::runtime_error("missing PT_SCE_DYNLIBDATA in " + path.filename().string());
    }

    if (it_lib->offset + it_lib->filesz > m.elf.size()) {
        throw std::runtime_error("PT_SCE_DYNLIBDATA out of bounds in " + path.filename().string());
    }

    const uint8_t* blob = m.elf.data() + it_lib->offset;
    size_t blob_sz = it_lib->filesz;

    uint64_t str_off = m.tags[0x61000035];
    uint64_t str_sz = m.tags[0x61000037];
    if (str_off + str_sz > blob_sz) {
        throw std::runtime_error("string table out of bounds in " + path.filename().string());
    }
    const uint8_t* strings = blob + str_off;

    auto get_string = [&](uint32_t offset) -> std::string {
        if (offset >= str_sz) {
            throw std::runtime_error("string offset out of bounds in " + path.filename().string());
        }
        const char* s = reinterpret_cast<const char*>(strings + offset);
        const char* end = reinterpret_cast<const char*>(std::memchr(s, 0, str_sz - offset));
        if (!end) {
            throw std::runtime_error("unterminated string in " + path.filename().string());
        }
        return std::string(s, end - s);
    };

    for (const auto& [tag, val] : m.dynamic_tags) {
        if (tag == 0x61000013 || tag == 0x61000015 || tag == 0x6100000d || tag == 0x6100000f) {
            bool is_lib = (tag == 0x61000013 || tag == 0x61000015);
            std::string key = encode_id(val >> 48);
            std::pair<std::string, uint16_t> identity = {get_string(val & 0xffffffff), static_cast<uint16_t>((val >> 32) & 0xffff)};
            if (is_lib) {
                auto it = m.libraries.find(key);
                if (it != m.libraries.end() && it->second != identity) {
                    throw std::runtime_error("conflicting library IDs in " + path.filename().string());
                }
                m.libraries[key] = identity;
            } else {
                auto it = m.modules.find(key);
                if (it != m.modules.end() && it->second != identity) {
                    throw std::runtime_error("conflicting module IDs in " + path.filename().string());
                }
                m.modules[key] = identity;
            }
        }
    }

    uint64_t sym_off = m.tags[0x61000039];
    uint64_t sym_sz = m.tags[0x6100003f];
    if (sym_sz % 24 != 0 || sym_off + sym_sz > blob_sz) {
        throw std::runtime_error("bad symbol table in " + path.filename().string());
    }
    const uint8_t* syms = blob + sym_off;
    for (size_t pos = 0; pos < sym_sz; pos += 24) {
        uint32_t n = read_u32_le(syms + pos);
        uint8_t info = syms[pos + 4];
        uint8_t other = syms[pos + 5];
        uint16_t section = read_u16_le(syms + pos + 6);
        uint64_t value = read_u64_le(syms + pos + 8);
        uint64_t size = read_u64_le(syms + pos + 16);
        (void)other;

        std::string name = get_string(n);
        auto identity = (!name.empty()) ? m.get_identity(name) : std::nullopt;
        m.symbols.push_back(Symbol{name, uint8_t(info & 0xf), uint8_t(info >> 4), section, value, size, identity});
    }

    static const std::pair<uint64_t, uint64_t> rela_pairs[2] = {
        {0x61000029, 0x6100002d},
        {0x6100002f, 0x61000031}
    };
    for (const auto& [ot, st] : rela_pairs) {
        uint64_t off = m.tags[ot];
        uint64_t sz = m.tags[st];
        if (sz % 24 != 0 || off + sz > blob_sz) {
            throw std::runtime_error("bad relocation table in " + path.filename().string());
        }
        const uint8_t* table = blob + off;
        for (size_t pos = 0; pos < sz; pos += 24) {
            uint64_t target = read_u64_le(table + pos);
            uint64_t info = read_u64_le(table + pos + 8);
            int64_t addend = read_i64_le(table + pos + 16);
            m.relocs.push_back({target, info & 0xffffffff, info >> 32, addend});
        }
    }

    return m;
}

// ============================================================================
// FS_LOAD Patching (fs: -> gs:)
// ============================================================================

uint64_t patch_fs_loads(std::vector<uint8_t>& image, const std::vector<Elf64_Phdr>& ph, uint64_t base) {
    static const uint8_t FS_LOAD[9] = { 0x64, 0x48, 0x8b, 0x04, 0x25, 0x00, 0x00, 0x00, 0x00 };
    uint64_t patched = 0;
    for (const auto& p : ph) {
        if (p.type != 1 || !(p.flags & 1)) continue;
        uint64_t start = base + p.vaddr;
        uint64_t end = base + p.vaddr + p.filesz;
        if (end > image.size()) end = image.size();
        if (start >= end) continue;

        size_t at = start;
        while (at + sizeof(FS_LOAD) <= end) {
            if (std::memcmp(image.data() + at, FS_LOAD, sizeof(FS_LOAD)) == 0) {
                image[at] = 0x65;
                patched++;
                at += sizeof(FS_LOAD);
            } else {
                at++;
            }
        }
    }
    return patched;
}

// ============================================================================
// inspect_libc
// ============================================================================

bool inspect_libc_init_env_is_ret(const std::filesystem::path& path) {
    if (!std::filesystem::is_regular_file(path)) {
        return true;
    }
    std::vector<uint8_t> source = read_file_bytes(path);
    std::vector<uint8_t> elf;
    Elf64_Ehdr header;
    std::vector<Elf64_Phdr> ph;
    std::vector<int> missing;
    parse_self_or_elf(source, elf, header, ph, missing);

    auto it_dyn = std::find_if(ph.begin(), ph.end(), [](const Elf64_Phdr& p) { return p.type == 2; });
    if (it_dyn == ph.end()) return false;
    std::map<uint64_t, uint64_t> tags;
    for (size_t pos = it_dyn->offset; pos + 16 <= it_dyn->offset + it_dyn->filesz; pos += 16) {
        uint64_t tag = read_u64_le(elf.data() + pos);
        uint64_t val = read_u64_le(elf.data() + pos + 8);
        if (tag == 0) break;
        tags[tag] = val;
    }

    auto it_lib = std::find_if(ph.begin(), ph.end(), [](const Elf64_Phdr& p) { return p.type == 0x61000000; });
    if (it_lib == ph.end()) return false;
    const uint8_t* blob = elf.data() + it_lib->offset;
    const uint8_t* strings = blob + tags[0x61000035];
    size_t str_sz = tags[0x61000037];
    const uint8_t* syms = blob + tags[0x61000039];
    size_t sym_sz = tags[0x6100003f];

    std::string init_env_nid = compute_nid("_init_env");

    for (size_t pos = 0; pos < sym_sz; pos += 24) {
        uint32_t n = read_u32_le(syms + pos);
        uint8_t info = syms[pos + 4];
        uint16_t section = read_u16_le(syms + pos + 6);
        uint64_t value = read_u64_le(syms + pos + 8);
        uint64_t size = read_u64_le(syms + pos + 16);

        if (n >= str_sz) continue;
        const char* s_start = reinterpret_cast<const char*>(strings + n);
        const char* s_end = reinterpret_cast<const char*>(std::memchr(s_start, 0, str_sz - n));
        if (!s_end) continue;
        std::string symbol(s_start, s_end - s_start);
        std::string key = symbol.substr(0, symbol.find('#'));

        if (key == init_env_nid && section != 0 && (info & 0xf) == 2) {
            auto it_p = std::find_if(ph.begin(), ph.end(), [&](const Elf64_Phdr& p) {
                return p.type == 1 && (p.flags & 1) && p.vaddr <= value && value < p.vaddr + p.filesz;
            });
            if (it_p != ph.end()) {
                size_t code_off = it_p->offset + value - it_p->vaddr;
                if (code_off + size <= elf.size()) {
                    if (size == 1 && elf[code_off] == 0xc3) {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

// ============================================================================
// prepare_base (RCPROBE2)
// ============================================================================

struct BaseResult {
    uint64_t size = 0;
    uint64_t entry = 0;
    size_t num_imports = 0;
    size_t num_relocs = 0;
    uint64_t flags = 0;
    std::vector<SegmentEntry> segments;
    std::vector<std::string> names;
    std::vector<RelocEntry> relocs;
    std::vector<uint8_t> image;
};

BaseResult prepare_base(const std::filesystem::path& game_dir, const std::filesystem::path& out_dir) {
    BaseResult res;
    std::filesystem::path eboot_path = game_dir / "eboot.bin";
    std::vector<uint8_t> source = read_file_bytes(eboot_path);
    std::vector<uint8_t> elf;
    Elf64_Ehdr header;
    std::vector<Elf64_Phdr> ph;
    std::vector<int> missing;
    parse_self_or_elf(source, elf, header, ph, missing);

    std::vector<Elf64_Phdr> loads;
    for (const auto& p : ph) {
        if (p.type == 1 || p.type == 0x61000010) {
            loads.push_back(p);
        }
    }

    auto mapped = [&](uint64_t addr, uint64_t len = 8) -> bool {
        for (const auto& p : loads) {
            if (p.vaddr <= addr && addr + len <= p.vaddr + p.memsz) return true;
        }
        return false;
    };

    uint64_t size = 0;
    for (const auto& p : loads) {
        size = std::max(size, p.vaddr + p.memsz);
    }
    if (size > 512 * 1024 * 1024 || !mapped(header.entry, 1)) {
        throw std::runtime_error("invalid memory image");
    }

    std::vector<uint8_t> image(size, 0);
    for (const auto& p : loads) {
        if (p.filesz > p.memsz) {
            throw std::runtime_error("segment file size exceeds memory size");
        }
        if (p.vaddr + p.filesz > image.size() || p.offset + p.filesz > elf.size()) {
            throw std::runtime_error("segment copy out of bounds");
        }
        std::memcpy(image.data() + p.vaddr, elf.data() + p.offset, p.filesz);
    }

    auto it_dyn = std::find_if(ph.begin(), ph.end(), [](const Elf64_Phdr& p) { return p.type == 2; });
    if (it_dyn == ph.end()) throw std::runtime_error("missing PT_DYNAMIC");
    std::map<uint64_t, uint64_t> tags;
    for (size_t pos = it_dyn->offset; pos + 16 <= it_dyn->offset + it_dyn->filesz; pos += 16) {
        uint64_t tag = read_u64_le(elf.data() + pos);
        uint64_t val = read_u64_le(elf.data() + pos + 8);
        if (tag == 0) break;
        tags[tag] = val;
    }

    auto it_lib = std::find_if(ph.begin(), ph.end(), [](const Elf64_Phdr& p) { return p.type == 0x61000000; });
    if (it_lib == ph.end()) throw std::runtime_error("missing PT_SCE_DYNLIBDATA");
    const uint8_t* blob = elf.data() + it_lib->offset;
    const uint8_t* strings = blob + tags[0x61000035];
    size_t str_sz = tags[0x61000037];
    const uint8_t* syms = blob + tags[0x61000039];
    size_t sym_sz = tags[0x6100003f];
    if (sym_sz % 24 != 0) throw std::runtime_error("bad symbol table size");

    auto get_string = [&](uint32_t offset) -> std::string {
        if (offset >= str_sz) throw std::runtime_error("string offset out of bounds");
        const char* s = reinterpret_cast<const char*>(strings + offset);
        const char* end = reinterpret_cast<const char*>(std::memchr(s, 0, str_sz - offset));
        if (!end) throw std::runtime_error("unterminated string");
        return std::string(s, end - s);
    };

    std::vector<Symbol> symbols;
    for (size_t pos = 0; pos < sym_sz; pos += 24) {
        uint32_t n = read_u32_le(syms + pos);
        uint8_t info = syms[pos + 4];
        uint16_t section = read_u16_le(syms + pos + 6);
        uint64_t value = read_u64_le(syms + pos + 8);
        uint64_t sz = read_u64_le(syms + pos + 16);
        symbols.push_back(Symbol{get_string(n), uint8_t(info & 0xf), uint8_t(info >> 4), section, value, sz, std::nullopt});
    }

    std::vector<RelocEntry> relocs;
    std::map<uint32_t, size_t> imports;
    std::vector<uint32_t> import_indices;

    static const std::pair<uint64_t, uint64_t> rela_pairs[2] = {
        {0x61000029, 0x6100002d},
        {0x6100002f, 0x61000031}
    };
    for (const auto& [ot, st] : rela_pairs) {
        uint64_t off = tags[ot];
        uint64_t sz = tags[st];
        if (sz % 24 != 0) throw std::runtime_error("bad relocation table size");
        const uint8_t* table = blob + off;
        for (size_t pos = 0; pos < sz; pos += 24) {
            uint64_t target = read_u64_le(table + pos);
            uint64_t info = read_u64_le(table + pos + 8);
            int64_t addend = read_i64_le(table + pos + 16);
            uint64_t kind = info & 0xffffffff;
            uint32_t sym = static_cast<uint32_t>(info >> 32);

            if (!mapped(target, 8)) {
                throw std::runtime_error("relocation outside mapped segments");
            }

            if (kind == 8) {
                relocs.push_back({target, 0, addend, 0});
            } else if (kind == 1 || kind == 6 || kind == 7) {
                const auto& symbol = symbols[sym];
                if (symbol.section != 0) {
                    if (symbol.section == 0xfff1) {
                        write_u64_le(image.data() + target, symbol.value + addend);
                    } else {
                        relocs.push_back({target, 0, static_cast<int64_t>(symbol.value + addend), 0});
                    }
                } else {
                    auto it_imp = imports.find(sym);
                    size_t imp_idx;
                    if (it_imp == imports.end()) {
                        imp_idx = import_indices.size();
                        imports[sym] = imp_idx;
                        import_indices.push_back(sym);
                    } else {
                        imp_idx = it_imp->second;
                    }
                    uint64_t rk = (symbol.type == 1) ? 2 : 1;
                    if ((rk == 1 && addend != 0) || (addend < 0 || addend >= 4096)) {
                        throw std::runtime_error("unsupported import addend");
                    }
                    relocs.push_back({target, rk, static_cast<int64_t>(imp_idx), addend});
                }
            } else {
                throw std::runtime_error("unsupported relocation " + std::to_string(kind));
            }
        }
    }

    std::vector<std::string> names;
    for (uint32_t idx : import_indices) {
        names.push_back(symbols[idx].name);
    }

    bool init_env_is_ret = inspect_libc_init_env_is_ret(game_dir / "sce_module" / "libc.prx");
    uint64_t flags = init_env_is_ret ? 1 : 0;

    std::filesystem::create_directories(out_dir);

    // Write boot.bin
    {
        std::ofstream f(out_dir / "boot.bin", std::ios::binary);
        if (!f) throw std::runtime_error("failed to open " + (out_dir / "boot.bin").string());

        uint8_t hdr[56];
        std::memcpy(hdr, "RCPROBE2", 8);
        write_u64_le(hdr + 8, size);
        write_u64_le(hdr + 16, header.entry);
        write_u64_le(hdr + 24, loads.size());
        write_u64_le(hdr + 32, relocs.size());
        write_u64_le(hdr + 40, names.size());
        write_u64_le(hdr + 48, flags);
        f.write(reinterpret_cast<const char*>(hdr), 56);

        for (const auto& p : loads) {
            uint8_t seg[24];
            write_u64_le(seg, p.vaddr);
            write_u64_le(seg + 8, p.memsz);
            write_u64_le(seg + 16, p.flags);
            f.write(reinterpret_cast<const char*>(seg), 24);
        }

        for (const auto& name : names) {
            uint8_t buf[128] = {0};
            if (name.size() >= 128) throw std::runtime_error("import name too long");
            std::memcpy(buf, name.data(), name.size());
            f.write(reinterpret_cast<const char*>(buf), 128);
        }

        for (const auto& r : relocs) {
            uint8_t rel[32];
            write_u64_le(rel, r.target);
            write_u64_le(rel + 8, r.kind);
            write_i64_le(rel + 16, r.sym_or_val);
            write_i64_le(rel + 24, r.addend);
            f.write(reinterpret_cast<const char*>(rel), 32);
        }

        f.write(reinterpret_cast<const char*>(image.data()), image.size());
    }

    res.size = size;
    res.entry = header.entry;
    res.num_imports = names.size();
    res.num_relocs = relocs.size();
    res.flags = flags;
    for (const auto& p : loads) {
        res.segments.push_back({p.vaddr, p.memsz, p.flags});
    }
    res.names = std::move(names);
    res.relocs = std::move(relocs);
    res.image = std::move(image);

    return res;
}

// ============================================================================
// link_probe (RCPROBE5)
// ============================================================================

struct ModuleTableEntry {
    std::string file;
    uint64_t base = 0;
    uint64_t size = 0;
    uint64_t init = 0;
    uint64_t tls_address = 0;
    uint64_t tls_memsz = 0;
    uint64_t tls_filesz = 0;
    uint64_t tls_module = 0;
    uint64_t tls_relocations = 0;
    uint64_t exports = 0;
    std::string sha256;
};

struct BindingEntry {
    uint64_t index = 0;
    uint64_t address = 0;
    uint64_t type = 0;
};

struct ExportValue {
    uint64_t address = 0;
    uint64_t type = 0;
    std::string filename;
};

struct LinkResult {
    std::vector<ModuleTableEntry> table;
    size_t num_bindings = 0;
    size_t num_unresolved = 0;
    uint64_t fs_patched = 0;
};

LinkResult link_probe(const std::filesystem::path& game_dir,
                      const std::filesystem::path& out_dir,
                      BaseResult& base_data,
                      const std::vector<std::string>& module_names = {"libc.prx", "libSceFios2.prx"}) {
    LinkResult res;
    ParsedModule main = parse_module(game_dir / "eboot.bin");

    uint64_t size = base_data.size;
    uint64_t entry = base_data.entry;
    uint64_t flags = base_data.flags;
    std::vector<SegmentEntry> segments = std::move(base_data.segments);
    std::vector<std::string> names = std::move(base_data.names);
    std::vector<RelocEntry> relocs = std::move(base_data.relocs);
    std::vector<uint8_t> image = std::move(base_data.image);

    std::vector<std::optional<SymbolIdentity>> index_to_identity;
    index_to_identity.reserve(names.size() + 256);
    std::map<SymbolIdentity, size_t> identity_to_index;

    for (size_t i = 0; i < names.size(); ++i) {
        auto id = main.get_identity(names[i]);
        index_to_identity.push_back(id);
        if (id.has_value()) {
            identity_to_index[*id] = i;
        }
    }

    std::map<std::pair<std::string, uint16_t>, std::string> main_libraries;
    for (const auto& [k, v] : main.libraries) main_libraries[v] = k;

    std::map<std::pair<std::string, uint16_t>, std::string> main_modules;
    for (const auto& [k, v] : main.modules) main_modules[v] = k;

    auto imported = [&](const Symbol& symbol) -> size_t {
        const auto& key = *symbol.identity;
        auto it = identity_to_index.find(key);
        if (it != identity_to_index.end()) {
            return it->second;
        }
        std::string name;
        auto it_lib = main_libraries.find(key.lib);
        auto it_mod = main_modules.find(key.mod);
        if (it_lib != main_libraries.end() && it_mod != main_modules.end()) {
            name = key.nid + "#" + it_lib->second + "#" + it_mod->second;
        } else {
            name = key.nid + "#" + key.lib.first;
        }
        size_t new_idx = names.size();
        identity_to_index[key] = new_idx;
        index_to_identity.push_back(key);
        names.push_back(name);
        return new_idx;
    };

    std::map<SymbolIdentity, ExportValue> exports;
    std::map<std::pair<std::string, std::string>, std::vector<ExportValue>> by_nid;
    std::vector<ModuleTableEntry> table;

    uint64_t base = (size + 65535) & ~uint64_t(65535);
    uint64_t fs_patched = patch_fs_loads(image, main.ph, 0);
    uint64_t tls_module = 2;

    for (const auto& filename : module_names) {
        ParsedModule m = parse_module(game_dir / "sce_module" / filename);
        std::vector<Elf64_Phdr> loads;
        for (const auto& p : m.ph) {
            if (p.type == 1 || p.type == 0x61000010) {
                loads.push_back(p);
            }
        }
        uint64_t modsize = 0;
        for (const auto& p : loads) {
            modsize = std::max(modsize, p.vaddr + p.memsz);
        }
        if (base + modsize > 512 * 1024 * 1024) {
            throw std::runtime_error("linked image exceeds probe limit");
        }
        if (image.size() < base + modsize) {
            image.resize(base + modsize, 0);
        }

        auto mapped = [&](uint64_t addr, uint64_t len = 8) -> bool {
            for (const auto& p : loads) {
                if (p.vaddr <= addr && addr + len <= p.vaddr + p.memsz) return true;
            }
            return false;
        };

        for (const auto& p : loads) {
            if (p.filesz > p.memsz) {
                throw std::runtime_error(filename + ": invalid segment size");
            }
            std::memcpy(image.data() + base + p.vaddr, m.elf.data() + p.offset, p.filesz);
            segments.push_back({base + p.vaddr, p.memsz, p.flags});
        }

        auto it_tls = std::find_if(m.ph.begin(), m.ph.end(), [](const Elf64_Phdr& p) { return p.type == 7; });
        const Elf64_Phdr* tls = (it_tls != m.ph.end()) ? &(*it_tls) : nullptr;
        uint64_t module_id = 0;
        if (tls) {
            if (tls->filesz > tls->memsz || !mapped(tls->vaddr, tls->memsz)) {
                throw std::runtime_error(filename + ": unsupported TLS layout");
            }
            module_id = tls_module++;
        }

        uint64_t tls_relocations = 0;
        for (const auto& [target_orig, kind, symid, addend] : m.relocs) {
            if (!mapped(target_orig, 8)) {
                throw std::runtime_error(filename + ": relocation outside image");
            }
            uint64_t target = target_orig + base;
            if (kind == 8) {
                relocs.push_back({target, 0, static_cast<int64_t>(base + addend), 0});
            } else if (kind == 16) {
                const auto& symbol = m.symbols[symid];
                if (!symbol.name.empty() || symbol.type != 3 || addend != 0 || !module_id) {
                    throw std::runtime_error(filename + ": unsupported external TLS relocation");
                }
                write_u64_le(image.data() + target, module_id);
                tls_relocations++;
            } else if (kind == 1 || kind == 6 || kind == 7) {
                const auto& symbol = m.symbols[symid];
                if (symbol.section != 0) {
                    if (symbol.section == 0xfff1) {
                        write_u64_le(image.data() + target, symbol.value + addend);
                    } else {
                        relocs.push_back({target, 0, static_cast<int64_t>(base + symbol.value + addend), 0});
                    }
                } else if (!symbol.identity.has_value() && symbol.binding == 2) {
                    write_u64_le(image.data() + target, 0);
                } else {
                    uint64_t rk = (symbol.type == 1) ? 2 : 1;
                    if ((rk == 1 && addend != 0) || (addend < 0 || addend >= 4096)) {
                        throw std::runtime_error(filename + ": unsupported import addend");
                    }
                    relocs.push_back({target, rk, static_cast<int64_t>(imported(symbol)), addend});
                }
            } else {
                throw std::runtime_error(filename + ": unsupported relocation type " + std::to_string(kind));
            }
        }

        uint64_t count = 0;
        for (const auto& s : m.symbols) {
            if (s.section != 0 && (s.binding == 1 || s.binding == 2) && s.identity.has_value() && (s.type == 1 || s.type == 2)) {
                if (!mapped(s.value, std::max((uint64_t)1, s.size))) {
                    throw std::runtime_error(filename + ": export outside load segments");
                }
                if (exports.contains(*s.identity)) {
                    throw std::runtime_error(filename + ": ambiguous export");
                }
                ExportValue entry_val = {base + s.value, (s.type == 1 ? 2ULL : 1ULL), filename};
                exports[*s.identity] = entry_val;
                by_nid[{s.identity->nid, s.identity->lib.first}].push_back(entry_val);
                count++;
            }
        }

        fs_patched += patch_fs_loads(image, m.ph, base);

        uint64_t init_tag = m.tags.count(12) ? m.tags.at(12) : 0;
        uint64_t init = base + init_tag;
        uint64_t tls_address = tls ? base + tls->vaddr : 0;
        uint64_t tls_memsz = tls ? tls->memsz : 0;
        uint64_t tls_filesz = tls ? tls->filesz : 0;

        table.push_back(ModuleTableEntry{
            filename, base, modsize, init, tls_address, tls_memsz, tls_filesz, module_id, tls_relocations, count, m.sha256
        });

        base = (base + modsize + 65535) & ~uint64_t(65535);
    }

    std::vector<BindingEntry> bindings;
    std::vector<std::string> unresolved;
    for (size_t index = 0; index < index_to_identity.size(); ++index) {
        const auto& id_opt = index_to_identity[index];
        const ExportValue* found = nullptr;
        if (id_opt.has_value()) {
            auto it = exports.find(*id_opt);
            if (it != exports.end()) {
                found = &it->second;
            } else if (id_opt->lib.first == "libSceLibcInternal") {
                auto it_cands = by_nid.find({id_opt->nid, "libc"});
                if (it_cands != by_nid.end() && it_cands->second.size() == 1) {
                    found = &it_cands->second[0];
                }
            }
        }
        if (found) {
            bindings.push_back({index, found->address, found->type});
        } else {
            unresolved.push_back(names[index]);
        }
    }

    auto it_mtls = std::find_if(main.ph.begin(), main.ph.end(), [](const Elf64_Phdr& p) { return p.type == 7; });
    const Elf64_Phdr* main_tls = (it_mtls != main.ph.end()) ? &(*it_mtls) : nullptr;
    uint64_t main_tls_values[4] = {
        main_tls ? main_tls->vaddr : 0,
        main_tls ? main_tls->filesz : 0,
        main_tls ? main_tls->memsz : 0,
        main_tls ? main_tls->align : 0
    };
    if (main_tls && (main_tls->filesz > main_tls->memsz || main_tls->memsz > 1024 * 1024 ||
                     main_tls->vaddr + main_tls->filesz > size)) {
        throw std::runtime_error("unsupported eboot TLS layout");
    }

    auto it_proc = std::find_if(main.ph.begin(), main.ph.end(), [](const Elf64_Phdr& p) { return p.type == 0x61000001; });
    if (it_proc == main.ph.end()) throw std::runtime_error("missing PT_SCE_PROGPARAM");
    uint64_t procparam = it_proc->vaddr;

    // Write gamecore.so
    {
        std::ofstream f(out_dir / "gamecore.so", std::ios::binary);
        if (!f) throw std::runtime_error("failed to open " + (out_dir / "gamecore.so").string());

        uint8_t hdr[56];
        std::memcpy(hdr, "RCPROBE5", 8);
        write_u64_le(hdr + 8, image.size());
        write_u64_le(hdr + 16, entry);
        write_u64_le(hdr + 24, segments.size());
        write_u64_le(hdr + 32, relocs.size());
        write_u64_le(hdr + 40, names.size());
        write_u64_le(hdr + 48, flags);
        f.write(reinterpret_cast<const char*>(hdr), 56);

        uint8_t proc_buf[8];
        write_u64_le(proc_buf, procparam);
        f.write(reinterpret_cast<const char*>(proc_buf), 8);

        uint8_t tls_buf[32];
        for (int i = 0; i < 4; ++i) {
            write_u64_le(tls_buf + i * 8, main_tls_values[i]);
        }
        f.write(reinterpret_cast<const char*>(tls_buf), 32);

        uint8_t nt_buf[8];
        write_u64_le(nt_buf, table.size());
        f.write(reinterpret_cast<const char*>(nt_buf), 8);

        for (const auto& t : table) {
            uint8_t mod_buf[56];
            write_u64_le(mod_buf, t.base);
            write_u64_le(mod_buf + 8, t.size);
            write_u64_le(mod_buf + 16, t.init);
            write_u64_le(mod_buf + 24, t.tls_address);
            write_u64_le(mod_buf + 32, t.tls_memsz);
            write_u64_le(mod_buf + 40, t.tls_filesz);
            write_u64_le(mod_buf + 48, t.tls_module);
            f.write(reinterpret_cast<const char*>(mod_buf), 56);
        }

        uint8_t nb_buf[8];
        write_u64_le(nb_buf, bindings.size());
        f.write(reinterpret_cast<const char*>(nb_buf), 8);

        for (const auto& b : bindings) {
            uint8_t b_buf[24];
            write_u64_le(b_buf, b.index);
            write_u64_le(b_buf + 8, b.address);
            write_u64_le(b_buf + 16, b.type);
            f.write(reinterpret_cast<const char*>(b_buf), 24);
        }

        for (const auto& s : segments) {
            uint8_t s_buf[24];
            write_u64_le(s_buf, s.vaddr);
            write_u64_le(s_buf + 8, s.memsz);
            write_u64_le(s_buf + 16, s.flags);
            f.write(reinterpret_cast<const char*>(s_buf), 24);
        }

        for (const auto& name : names) {
            uint8_t buf[128] = {0};
            if (name.size() >= 128) throw std::runtime_error("name too long");
            std::memcpy(buf, name.data(), name.size());
            f.write(reinterpret_cast<const char*>(buf), 128);
        }

        for (const auto& r : relocs) {
            uint8_t rel[32];
            write_u64_le(rel, r.target);
            write_u64_le(rel + 8, r.kind);
            write_i64_le(rel + 16, r.sym_or_val);
            write_i64_le(rel + 24, r.addend);
            f.write(reinterpret_cast<const char*>(rel), 32);
        }

        f.write(reinterpret_cast<const char*>(image.data()), image.size());
    }

    res.table = std::move(table);
    res.num_bindings = bindings.size();
    res.num_unresolved = unresolved.size();
    res.fs_patched = fs_patched;
    return res;
}

// ============================================================================
// rcps4-link.json Metadata
// ============================================================================

void write_rcps4_meta(const std::filesystem::path& game_dir,
                      const std::filesystem::path& out_dir,
                      const std::vector<std::string>& module_names = {"libc.prx", "libSceFios2.prx"}) {
    std::ostringstream json;
    json << "[\n";
    for (size_t i = 0; i < module_names.size(); ++i) {
        const auto& filename = module_names[i];
        uint64_t preinit = 0;
        uint64_t preinit_count = 0;
        uint64_t init_array = 0;
        uint64_t init_count = 0;

        try {
            std::vector<uint8_t> src = read_file_bytes(game_dir / "sce_module" / filename);
            std::vector<uint8_t> elf;
            Elf64_Ehdr header;
            std::vector<Elf64_Phdr> ph;
            std::vector<int> missing;
            parse_self_or_elf(src, elf, header, ph, missing);

            auto it_dp = std::find_if(ph.begin(), ph.end(), [](const Elf64_Phdr& p) { return p.type == 2; });
            if (it_dp != ph.end()) {
                for (size_t pos = it_dp->offset; pos + 16 <= it_dp->offset + it_dp->filesz; pos += 16) {
                    uint64_t tag = read_u64_le(elf.data() + pos);
                    uint64_t value = read_u64_le(elf.data() + pos + 8);
                    if (tag == 0) break;
                    if (tag == 25) init_array = value;
                    else if (tag == 27) init_count = value;
                    else if (tag == 32) preinit = value;
                    else if (tag == 33) preinit_count = value;
                }
            }
        } catch (...) {
            // Ignore module parsing failure for meta fallback
        }

        json << "  {\n";
        json << "    \"file\": \"" << filename << "\",\n";
        json << "    \"preinit\": " << preinit << ",\n";
        json << "    \"preinit_count\": " << preinit_count << ",\n";
        json << "    \"init_array\": " << init_array << ",\n";
        json << "    \"init_count\": " << init_count << "\n";
        json << "  }" << (i + 1 < module_names.size() ? "," : "") << "\n";
    }
    json << "]\n";

    std::ofstream f(out_dir / "rcps4-link.json", std::ios::binary);
    if (!f) throw std::runtime_error("failed to open rcps4-link.json");
    std::string s = json.str();
    f.write(s.data(), s.size());
}

// ============================================================================
// content.bin (RCCONT01 format)
// ============================================================================

void write_content_bin(const std::filesystem::path& out_dir,
                       const std::map<std::string, std::variant<std::string, uint32_t>>& info) {
    uint8_t buf[28] = {0};
    std::memcpy(buf, "RCCONT01", 8);
    write_u32_le(buf + 8, 3);
    for (int i = 1; i <= 4; ++i) {
        std::string key = "USER_DEFINED_PARAM_" + std::to_string(i);
        uint32_t val = 0;
        auto it = info.find(key);
        if (it != info.end() && std::holds_alternative<uint32_t>(it->second)) {
            val = std::get<uint32_t>(it->second);
        }
        write_u32_le(buf + 8 + i * 4, val);
    }

    std::ofstream f(out_dir / "content.bin", std::ios::binary);
    if (!f) throw std::runtime_error("failed to open content.bin");
    f.write(reinterpret_cast<const char*>(buf), 28);
}

// ============================================================================
// Trophy icon extraction (unencrypted PNG entries in trophy00.trp)
// ============================================================================

inline uint32_t bswap32_custom(uint32_t x) {
    return ((x >> 24) & 0xff) | ((x >> 8) & 0xff00) | ((x << 8) & 0xff0000) | ((x << 24) & 0xff000000);
}

inline uint64_t bswap64_custom(uint64_t x) {
    return ((x >> 56) & 0xffULL) | ((x >> 40) & 0xff00ULL) | ((x >> 24) & 0xff0000ULL) | ((x >> 8) & 0xff000000ULL) |
           ((x << 8) & 0xff00000000ULL) | ((x << 24) & 0xff0000000000ULL) | ((x << 40) & 0xff000000000000ULL) | ((x << 56) & 0xff00000000000000ULL);
}

void extract_trophy_icons(const std::filesystem::path& game_dir, const std::filesystem::path& out_dir,
                          const std::function<void(const std::string&)>& log) {
    std::filesystem::path trp_path = game_dir / "sce_sys" / "trophy" / "trophy00.trp";
    if (!std::filesystem::exists(trp_path)) {
        return;
    }
    std::ifstream file(trp_path, std::ios::binary);
    if (!file) return;

    uint32_t magic = 0, version = 0, entry_num = 0, entry_size = 0;
    uint64_t file_size = 0;
    file.read(reinterpret_cast<char*>(&magic), 4);
    file.read(reinterpret_cast<char*>(&version), 4);
    file.read(reinterpret_cast<char*>(&file_size), 8);
    file.read(reinterpret_cast<char*>(&entry_num), 4);
    file.read(reinterpret_cast<char*>(&entry_size), 4);

    magic = bswap32_custom(magic);
    entry_num = bswap32_custom(entry_num);
    entry_size = bswap32_custom(entry_size);

    if (magic != 0xdca24d00 || entry_size < 48) {
        return;
    }

    std::filesystem::path icons_dir = out_dir / "trophies" / "icons";
    std::error_code ec;
    std::filesystem::create_directories(icons_dir, ec);

    int extracted = 0;
    for (uint32_t i = 0; i < entry_num; ++i) {
        file.seekg(96 + i * entry_size, std::ios::beg);
        char entry_name[32] = {};
        uint64_t pos = 0, len = 0;
        uint32_t flag = 0;

        file.read(entry_name, 32);
        file.read(reinterpret_cast<char*>(&pos), 8);
        file.read(reinterpret_cast<char*>(&len), 8);
        file.read(reinterpret_cast<char*>(&flag), 4);

        pos = bswap64_custom(pos);
        len = bswap64_custom(len);
        flag = bswap32_custom(flag);

        std::string name(entry_name);
        if (flag == 0 && name.ends_with(".PNG") && len > 0) {
            file.seekg(pos, std::ios::beg);
            std::vector<char> buf(len);
            file.read(buf.data(), len);

            std::ofstream out_file(icons_dir / name, std::ios::binary);
            if (out_file) {
                out_file.write(buf.data(), len);
                extracted++;
            }
        }
    }
    if (extracted > 0 && log) {
        log("  Extracted " + std::to_string(extracted) + " trophy icons to " + icons_dir.string());
    }
}

} // anonymous namespace

// ============================================================================
// Public API: PrepareGame
// ============================================================================

bool PrepareGame(const std::filesystem::path& game_dir,
                 const std::filesystem::path& out_dir,
                 std::string* error_msg,
                 std::function<void(const std::string&)> log_cb) {
    auto log = [&](const std::string& msg) {
        if (log_cb) {
            log_cb(msg);
        }
    };

    try {
        std::filesystem::path eboot_path = game_dir / "eboot.bin";
        if (!std::filesystem::is_regular_file(eboot_path)) {
            if (error_msg) *error_msg = "eboot.bin not found in " + game_dir.string();
            return false;
        }

        std::filesystem::path sfo_path = game_dir / "sce_sys" / "param.sfo";
        std::map<std::string, std::variant<std::string, uint32_t>> info;
        if (std::filesystem::is_regular_file(sfo_path)) {
            try {
                info = parse_sfo(read_file_bytes(sfo_path));
            } catch (...) {
            }
        }

        std::string title = "UNKNOWN";
        if (info.count("TITLE_ID") && std::holds_alternative<std::string>(info["TITLE_ID"])) {
            title = std::get<std::string>(info["TITLE_ID"]);
        }
        std::string title_name = "Ratchet & Clank";
        if (info.count("TITLE") && std::holds_alternative<std::string>(info["TITLE"])) {
            title_name = std::get<std::string>(info["TITLE"]);
        }

        log("=== ReCasted Offline Preparation ===");
        log("Target: " + title_name + " [" + title + "]");

        if (title != "CUSA01073") {
            log("[NOTICE] Title ID '" + title + "' differs from expected 'CUSA01073'. Proceeding anyway.");
        }

        // Image hash check
        {
            std::vector<uint8_t> src = read_file_bytes(eboot_path);
            std::vector<uint8_t> elf;
            Elf64_Ehdr header;
            std::vector<Elf64_Phdr> ph;
            std::vector<int> missing;
            parse_self_or_elf(src, elf, header, ph, missing);

            std::vector<Elf64_Phdr> loads;
            uint64_t max_size = 0;
            for (const auto& p : ph) {
                if (p.type == 1 || p.type == 0x61000010) {
                    loads.push_back(p);
                    max_size = std::max(max_size, p.vaddr + p.memsz);
                }
            }
            std::vector<uint8_t> test_img(max_size, 0);
            for (const auto& p : loads) {
                std::memcpy(test_img.data() + p.vaddr, elf.data() + p.offset, p.filesz);
            }
            std::string image_hash = SHA256::hash_bytes(test_img.data(), test_img.size());
            const std::string REFERENCE_IMAGE_SHA256 = "9de90bfe9a4ea80202325259fb04f62c12bf52acb5b5c4d2c3c3bd8a4cfda958";
            if (image_hash == REFERENCE_IMAGE_SHA256) {
                log("[OK] Verified reference CUSA01073 v1.09 image (SHA256: " + image_hash.substr(0, 12) + "...)");
            } else {
                log("[INFO] Image SHA256: " + image_hash.substr(0, 12) + "... (custom or modified dump; proceeding)");
            }
        }

        // 1. Base boot.bin preparation (RCPROBE2)
        log("Preparing base boot image (RCPROBE2)...");
        BaseResult base_data = prepare_base(game_dir, out_dir);
        {
            std::ostringstream ss;
            ss << "  Entry: 0x" << std::hex << base_data.entry << std::dec
               << " | Size: " << base_data.size << " bytes"
               << " | Imports: " << base_data.num_imports
               << " | Relocations: " << base_data.num_relocs;
            log(ss.str());
        }

        // 2. Module linking (RCPROBE5)
        log("Linking system modules (RCPROBE5)...");
        LinkResult link_data = link_probe(game_dir, out_dir, base_data);
        {
            std::ostringstream ss;
            ss << "  Linked modules: ";
            for (size_t i = 0; i < link_data.table.size(); ++i) {
                if (i > 0) ss << ", ";
                ss << link_data.table[i].file << "@0x" << std::hex << link_data.table[i].base << std::dec;
            }
            log(ss.str());
        }
        {
            std::ostringstream ss;
            ss << "  Native bindings: " << link_data.num_bindings
               << " | Host imports: " << link_data.num_unresolved
               << " | fs->gs patched: " << link_data.fs_patched;
            log(ss.str());
        }

        // 3. rcps4-link.json init arrays
        write_rcps4_meta(game_dir, out_dir);

        // 4. content.bin AppContent profile
        write_content_bin(out_dir, info);

        // 5. Extract unencrypted trophy PNG icons from trophy00.trp (if present)
        extract_trophy_icons(game_dir, out_dir, log);

        log("\n[SUCCESS] Successfully generated boot assets in " + out_dir.string() + ":");
        log("  - " + (out_dir / "gamecore.so").string());
        log("  - " + (out_dir / "content.bin").string());
        log("  - " + (out_dir / "rcps4-link.json").string());

        return true;
    } catch (const std::exception& ex) {
        if (error_msg) *error_msg = ex.what();
        return false;
    }
}

} // namespace rc
