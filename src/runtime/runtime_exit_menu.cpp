#include "runtime_exit_menu.h"
#include "runtime.h"
#include "runtime_hook.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace {

// AOB signatures for Scaleform file opener, ExternalInterface dispatcher, and helpers.
// Wildcards ("??") mask sub rsp / stack frame offsets and RIP-relative / CALL rel32 displacements.
constexpr const char *kAob_OpenFile =
    "55 48 89 e5 41 57 41 56 53 48 81 ec ?? ?? ?? ?? 4c 8b 3d ?? ?? ?? ?? "
    "48 8d 0d ?? ?? ?? ?? 48 89 f3 49 8b 07 48 89 45 e0 48 8b 09 48 85 c9 "
    "74 25 4c 8d b5 ?? ?? ?? ?? 48 8d 15 ?? ?? ?? ?? be 00 02 00 00 31 c0";

constexpr const char *kAob_OpenFileTail =
    "48 c7 83 d8 00 00 00 00 00 00 00 e8 ?? ?? ?? ?? "
    "84 c0 75 14 48 89 df e8 ?? ?? ?? ?? 31 db eb 08 e8 ?? ?? ?? ??";

constexpr const char *kAob_MemoryFileClose =
    "55 48 89 e5 53 50 48 89 fb 48 89 f1 48 8d 35 ?? ?? ?? ?? "
    "bf 08 00 00 00 8b 53 30 ff ca 89 53 30";

constexpr const char *kAob_MemoryFileCloseHeap =
    "48 8b 73 28 48 85 f6 74 20 48 8d 05 ?? ?? ?? ?? 8b 53 20 b9 10 00 00 00";

constexpr const char *kAob_EICallback =
    "55 48 89 e5 41 57 41 56 41 55 41 54 53 48 81 ec ?? ?? ?? ?? "
    "48 8b 05 ?? ?? ?? ?? 48 89 8d ?? ?? ?? ?? 48 8d 0d ?? ?? ?? ?? "
    "44 89 85 ?? ?? ?? ?? 48 89 d3 48 8b 00 48 89 45 d0 f6 01 10";

constexpr uint8_t kExpected_OpenFile[6]   = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};
constexpr uint8_t kExpected_EICallback[6] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};
constexpr uint8_t kExpected_GFxRelease[6] = {0xb8, 0xff, 0xff, 0xff, 0xff, 0xf0};
constexpr uint8_t kExpected_GetCache[4]   = {0x55, 0x48, 0x89, 0xe5};

constexpr size_t kMaxGfxSize = 16 * 1024 * 1024;
constexpr const char *kExitCommand = "rcExitToDesktop";

enum class TargetKind {
    None,
    MainMenu,
    PauseMain,
};

using GFxOpenFileFn   = void *(ABI *)(void *self, const char *url, int32_t flags, int32_t mode);
using EICallbackFn    = void (ABI *)(void *self, void *movie_view, const char *method_name, void *args, uint32_t num_args);
using GetCacheFileFn  = void *(ABI *)(void *cache_entry);
using GFxReleaseFn    = void (ABI *)(void *obj);
using GFxIsValidFn    = uint8_t (ABI *)(void *file);
using GFxGetLengthFn  = int32_t (ABI *)(void *file);
using GFxReadFn       = int32_t (ABI *)(void *file, void *buf, int32_t num_bytes);
using GFxSeekFn       = int32_t (ABI *)(void *file, int32_t offset, int32_t origin);
using HeapAllocFn     = void *(ABI *)(void *allocator, size_t size, size_t align);
using HeapFreeFn      = void (ABI *)(void *allocator, void *ptr, size_t size, size_t align);

unsigned char *g_image              = nullptr;
uint64_t       g_offset_GetCacheFile = 0;
uint64_t       g_offset_GFxRelease   = 0;
uint64_t       g_offset_HeapPtr      = 0;
GFxOpenFileFn  orig_OpenFile         = nullptr;
EICallbackFn   orig_EICallback       = nullptr;

// ----------------------------------------------------------------------------
// Safe binary reader / writer helpers
// ----------------------------------------------------------------------------

struct BufReader {
    const uint8_t *data = nullptr;
    size_t size = 0;
    size_t pos  = 0;

    bool read_u8(uint8_t &out) {
        if (pos >= size) return false;
        out = data[pos++];
        return true;
    }

    bool read_u16(uint16_t &out) {
        if (pos + 2 > size) return false;
        out = static_cast<uint16_t>(data[pos]) |
              (static_cast<uint16_t>(data[pos + 1]) << 8);
        pos += 2;
        return true;
    }

    bool read_u32(uint32_t &out) {
        if (pos + 4 > size) return false;
        memcpy(&out, data + pos, 4);
        pos += 4;
        return true;
    }

    bool read_u30(uint32_t &out) {
        uint32_t val = 0;
        for (int shift = 0; shift < 35; shift += 7) {
            if (pos >= size) return false;
            uint8_t b = data[pos++];
            val |= static_cast<uint32_t>(b & 0x7fu) << shift;
            if ((b & 0x80u) == 0) {
                out = val;
                return true;
            }
        }
        return false;
    }

    bool read_s24(int32_t &out) {
        if (pos + 3 > size) return false;
        uint32_t v = static_cast<uint32_t>(data[pos]) |
                     (static_cast<uint32_t>(data[pos + 1]) << 8) |
                     (static_cast<uint32_t>(data[pos + 2]) << 16);
        if (v & 0x800000u) v |= 0xff000000u;
        out = static_cast<int32_t>(v);
        pos += 3;
        return true;
    }

    bool skip(size_t n) {
        if (n > size - pos) return false;
        pos += n;
        return true;
    }
};

void write_u30(std::vector<uint8_t> &out, uint32_t v) {
    for (;;) {
        uint8_t b = static_cast<uint8_t>(v & 0x7fu);
        v >>= 7;
        if (v != 0) {
            out.push_back(static_cast<uint8_t>(b | 0x80u));
        } else {
            out.push_back(b);
            break;
        }
    }
}

void write_u16(std::vector<uint8_t> &out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xffu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
}

void write_u32(std::vector<uint8_t> &out, uint32_t v) {
    uint8_t buf[4];
    memcpy(buf, &v, 4);
    out.insert(out.end(), buf, buf + 4);
}

void write_s24(std::vector<uint8_t> &out, int32_t v) {
    uint32_t u = static_cast<uint32_t>(v);
    out.push_back(static_cast<uint8_t>(u & 0xffu));
    out.push_back(static_cast<uint8_t>((u >> 8) & 0xffu));
    out.push_back(static_cast<uint8_t>((u >> 16) & 0xffu));
}

void append_bytes(std::vector<uint8_t> &out, const uint8_t *p, size_t n) {
    out.insert(out.end(), p, p + n);
}

// ----------------------------------------------------------------------------
// AVM2 instruction decoder and branch relocator
// ----------------------------------------------------------------------------

struct BranchRef {
    size_t  s24_off;
    size_t  base_off;
    int64_t target;
};

bool skip_u30(const std::vector<uint8_t> &code, size_t &pos) {
    for (int i = 0; i < 5; ++i) {
        if (pos >= code.size()) return false;
        uint8_t b = code[pos++];
        if ((b & 0x80u) == 0) return true;
    }
    return false;
}

bool read_u30_vec(const std::vector<uint8_t> &code, size_t &pos, uint32_t &val) {
    val = 0;
    for (int shift = 0; shift < 35; shift += 7) {
        if (pos >= code.size()) return false;
        uint8_t b = code[pos++];
        val |= static_cast<uint32_t>(b & 0x7fu) << shift;
        if ((b & 0x80u) == 0) return true;
    }
    return false;
}

bool read_s24_vec(const std::vector<uint8_t> &code, size_t pos, int32_t &val) {
    if (pos + 3 > code.size()) return false;
    uint32_t v = static_cast<uint32_t>(code[pos]) |
                 (static_cast<uint32_t>(code[pos + 1]) << 8) |
                 (static_cast<uint32_t>(code[pos + 2]) << 16);
    if (v & 0x800000u) v |= 0xff000000u;
    val = static_cast<int32_t>(v);
    return true;
}

bool insn_len_and_branches(const std::vector<uint8_t> &code, size_t p,
                           size_t &out_len, std::vector<BranchRef> &branches) {
    branches.clear();
    if (p >= code.size()) return false;
    uint8_t op = code[p];
    size_t q = p + 1;

    switch (op) {
        // 0 operands
        case 0x01: case 0x02: case 0x03: case 0x07: case 0x09:
        case 0x1C: case 0x1D: case 0x1E: case 0x1F:
        case 0x20: case 0x21: case 0x23: case 0x26: case 0x27:
        case 0x28: case 0x29: case 0x2A: case 0x2B: case 0x30:
        case 0x35: case 0x36: case 0x37: case 0x38: case 0x39:
        case 0x3A: case 0x3B: case 0x3C: case 0x3D: case 0x3E: case 0x3F:
        case 0x47: case 0x48: case 0x50: case 0x51: case 0x52: case 0x57:
        case 0x64:
        case 0x70: case 0x71: case 0x72: case 0x73: case 0x74:
        case 0x75: case 0x76: case 0x77: case 0x78:
        case 0x81: case 0x82: case 0x83: case 0x84: case 0x85: case 0x87: case 0x89:
        case 0x90: case 0x91: case 0x93: case 0x95: case 0x96: case 0x97:
        case 0xA0: case 0xA1: case 0xA2: case 0xA3: case 0xA4:
        case 0xA5: case 0xA6: case 0xA7: case 0xA8: case 0xA9:
        case 0xAA: case 0xAB: case 0xAC: case 0xAD: case 0xAE:
        case 0xAF: case 0xB0: case 0xB1: case 0xB3: case 0xB4:
        case 0xC0: case 0xC1: case 0xC4: case 0xC5: case 0xC6: case 0xC7:
        case 0xD0: case 0xD1: case 0xD2: case 0xD3:
        case 0xD4: case 0xD5: case 0xD6: case 0xD7:
            break;

        // 1 byte operand
        case 0x24: case 0x65: case 0xF3:
            if (q >= code.size()) return false;
            q += 1;
            break;

        // s24 branch relative to end of instruction
        case 0x0C: case 0x0D: case 0x0E: case 0x0F:
        case 0x10: case 0x11: case 0x12: case 0x13:
        case 0x14: case 0x15: case 0x16: case 0x17:
        case 0x18: case 0x19: case 0x1A: {
            int32_t d = 0;
            if (!read_s24_vec(code, q, d)) return false;
            size_t endq = q + 3;
            branches.push_back({q, endq, static_cast<int64_t>(endq) + d});
            q = endq;
            break;
        }

        // lookupswitch: s24 default, u30 case_count, (case_count + 1) * s24 relative to opcode p
        case 0x1B: {
            int32_t dflt = 0;
            if (!read_s24_vec(code, q, dflt)) return false;
            branches.push_back({q, p, static_cast<int64_t>(p) + dflt});
            size_t pos = q + 3;
            uint32_t cnt = 0;
            if (!read_u30_vec(code, pos, cnt)) return false;
            if (cnt > 0x10000u) return false;
            size_t num_cases = static_cast<size_t>(cnt) + 1;
            if (pos + num_cases * 3 > code.size()) return false;
            for (size_t i = 0; i < num_cases; ++i) {
                size_t coff = pos + i * 3;
                int32_t d = 0;
                if (!read_s24_vec(code, coff, d)) return false;
                branches.push_back({coff, p, static_cast<int64_t>(p) + d});
            }
            q = pos + num_cases * 3;
            break;
        }

        // 1x u30 operand
        case 0x04: case 0x05: case 0x06: case 0x08:
        case 0x25: case 0x2C: case 0x2D: case 0x2E: case 0x2F: case 0x31:
        case 0x40: case 0x41: case 0x42: case 0x49:
        case 0x53: case 0x55: case 0x56: case 0x58: case 0x59: case 0x5A:
        case 0x5D: case 0x5E: case 0x5F:
        case 0x60: case 0x61: case 0x62: case 0x63: case 0x66:
        case 0x68: case 0x6A: case 0x6C: case 0x6D: case 0x6E: case 0x6F:
        case 0x80: case 0x86: case 0x92: case 0x94: case 0xB2:
        case 0xC2: case 0xC3:
        case 0xF0: case 0xF1: case 0xF2:
            if (!skip_u30(code, q)) return false;
            break;

        // 2x u30 operands
        case 0x32: case 0x43: case 0x44: case 0x45: case 0x46:
        case 0x4A: case 0x4C: case 0x4E: case 0x4F:
            if (!skip_u30(code, q) || !skip_u30(code, q)) return false;
            break;

        // debug: u8, u30, u8, u30
        case 0xEF:
            if (q >= code.size()) return false;
            q += 1;
            if (!skip_u30(code, q)) return false;
            if (q >= code.size()) return false;
            q += 1;
            if (!skip_u30(code, q)) return false;
            break;

        default:
            return false;
    }

    out_len = q - p;
    return true;
}

struct AbcException {
    uint32_t from = 0;
    uint32_t to = 0;
    uint32_t target = 0;
    uint32_t exc_type = 0;
    uint32_t var_name = 0;
};

bool splice_abc_code(std::vector<uint8_t> &code, size_t ins_pos,
                     const std::vector<uint8_t> &ins_bytes,
                     bool redirect_to_insert,
                     std::vector<AbcException> &excs) {
    if (ins_pos > code.size()) return false;
    const size_t L = ins_bytes.size();

    auto remap_pos = [ins_pos, L, redirect_to_insert](int64_t off, bool is_jump_target) -> int64_t {
        if (off < static_cast<int64_t>(ins_pos)) return off;
        if (off > static_cast<int64_t>(ins_pos)) return off + static_cast<int64_t>(L);
        return (is_jump_target && redirect_to_insert)
                   ? static_cast<int64_t>(ins_pos)
                   : static_cast<int64_t>(ins_pos + L);
    };

    std::vector<uint8_t> next;
    next.reserve(code.size() + L);
    next.insert(next.end(), code.begin(), code.begin() + static_cast<ptrdiff_t>(ins_pos));
    next.insert(next.end(), ins_bytes.begin(), ins_bytes.end());
    next.insert(next.end(), code.begin() + static_cast<ptrdiff_t>(ins_pos), code.end());

    size_t p = 0;
    bool found_boundary = (ins_pos == code.size());
    std::vector<BranchRef> branches;
    while (p < code.size()) {
        if (p == ins_pos) found_boundary = true;
        size_t ln = 0;
        if (!insn_len_and_branches(code, p, ln, branches)) return false;
        int64_t new_insn_pos = remap_pos(static_cast<int64_t>(p), false);
        for (const BranchRef &br : branches) {
            int64_t new_s24_off = new_insn_pos + static_cast<int64_t>(br.s24_off - p);
            int64_t new_base = (br.base_off == p)
                                   ? new_insn_pos
                                   : (new_insn_pos + static_cast<int64_t>(ln));
            int64_t new_target = remap_pos(br.target, true);
            int64_t delta = new_target - new_base;
            if (delta < -0x800000 || delta > 0x7fffff ||
                new_s24_off < 0 || static_cast<size_t>(new_s24_off + 3) > next.size()) {
                return false;
            }
            uint32_t u = static_cast<uint32_t>(static_cast<int32_t>(delta));
            next[static_cast<size_t>(new_s24_off + 0)] = static_cast<uint8_t>(u & 0xffu);
            next[static_cast<size_t>(new_s24_off + 1)] = static_cast<uint8_t>((u >> 8) & 0xffu);
            next[static_cast<size_t>(new_s24_off + 2)] = static_cast<uint8_t>((u >> 16) & 0xffu);
        }
        p += ln;
    }

    if (!found_boundary) return false;

    for (AbcException &ex : excs) {
        ex.from   = static_cast<uint32_t>(remap_pos(ex.from, true));
        ex.to     = static_cast<uint32_t>(remap_pos(ex.to, false));
        ex.target = static_cast<uint32_t>(remap_pos(ex.target, true));
    }

    code.swap(next);
    return true;
}

bool find_insn_pattern(const std::vector<uint8_t> &code, const std::vector<uint8_t> &pat,
                       size_t &out_offset, size_t *out_prev_debugline = nullptr) {
    if (pat.empty() || code.size() < pat.size()) return false;
    size_t p = 0;
    std::vector<BranchRef> branches;
    std::vector<size_t> branch_targets;
    while (p < code.size()) {
        if (p + pat.size() <= code.size() && memcmp(code.data() + p, pat.data(), pat.size()) == 0) {
            out_offset = p;
            if (out_prev_debugline) {
                // Check if immediately preceding instruction is a debugline (0xF0) that jumps target.
                size_t q = 0;
                size_t prev_p = 0;
                bool has_prev = false;
                while (q < p) {
                    prev_p = q;
                    size_t ln = 0;
                    if (!insn_len_and_branches(code, q, ln, branches)) return false;
                    has_prev = true;
                    q += ln;
                }
                *out_prev_debugline = p;
                if (has_prev && code[prev_p] == 0xF0) {
                    if (std::find(branch_targets.begin(), branch_targets.end(), prev_p) != branch_targets.end()) {
                        *out_prev_debugline = prev_p;
                    }
                }
            }
            return true;
        }
        size_t ln = 0;
        if (!insn_len_and_branches(code, p, ln, branches)) return false;
        for (const BranchRef &br : branches) {
            if (br.target >= 0) branch_targets.push_back(static_cast<size_t>(br.target));
        }
        p += ln;
    }
    return false;
}

// ----------------------------------------------------------------------------
// ABC Parser & Patcher
// ----------------------------------------------------------------------------

struct AbcMultiname {
    uint8_t kind = 0;
    std::string ns;
    std::string name;
};

struct AbcMethodBody {
    uint32_t mid = 0;
    uint32_t max_stack = 0;
    uint32_t local_count = 0;
    uint32_t init_scope_depth = 0;
    uint32_t max_scope_depth = 0;
    std::vector<uint8_t> code;
    std::vector<AbcException> exceptions;
    std::vector<uint8_t> traits_raw;
};

struct ClassTraitMethod {
    std::string cls_ns;
    std::string cls_name;
    std::string trait_name;
    uint32_t mid = 0;
};

bool skip_traits(BufReader &r, const std::vector<AbcMultiname> &mns,
                 const std::string &cls_ns, const std::string &cls_name,
                 std::vector<ClassTraitMethod> *out_methods) {
    uint32_t tcnt = 0;
    if (!r.read_u30(tcnt)) return false;
    for (uint32_t i = 0; i < tcnt; ++i) {
        uint32_t nm = 0;
        uint8_t tattr = 0;
        if (!r.read_u30(nm) || !r.read_u8(tattr)) return false;
        uint8_t kind = tattr & 0x0fu;
        if (kind == 0 || kind == 6) {
            uint32_t slot = 0, tp = 0, vidx = 0;
            if (!r.read_u30(slot) || !r.read_u30(tp) || !r.read_u30(vidx)) return false;
            if (vidx != 0) {
                uint8_t vkind = 0;
                if (!r.read_u8(vkind)) return false;
            }
        } else if (kind == 1 || kind == 2 || kind == 3) {
            uint32_t disp = 0, mid = 0;
            if (!r.read_u30(disp) || !r.read_u30(mid)) return false;
            if (out_methods && nm < mns.size()) {
                out_methods->push_back({cls_ns, cls_name, mns[nm].name, mid});
            }
        } else if (kind == 4 || kind == 5) {
            uint32_t slot = 0, val = 0;
            if (!r.read_u30(slot) || !r.read_u30(val)) return false;
        } else {
            return false;
        }
        if (tattr & 0x40u) {
            uint32_t mc = 0;
            if (!r.read_u30(mc)) return false;
            for (uint32_t m = 0; m < mc; ++m) {
                uint32_t md = 0;
                if (!r.read_u30(md)) return false;
            }
        }
    }
    return true;
}

bool patch_abc(const uint8_t *abc, size_t abc_len, TargetKind kind, std::vector<uint8_t> &out) {
    BufReader r{abc, abc_len, 0};
    if (!r.skip(4)) return false; // minor(u16) + major(u16)

    // Skip int / uint / double pools
    for (int p = 0; p < 2; ++p) {
        uint32_t cnt = 0;
        if (!r.read_u30(cnt)) return false;
        for (uint32_t i = 1; i < cnt; ++i) {
            uint32_t dummy = 0;
            if (!r.read_u30(dummy)) return false;
        }
    }
    {
        uint32_t dcnt = 0;
        if (!r.read_u30(dcnt)) return false;
        if (dcnt > 1 && !r.skip(static_cast<size_t>(dcnt - 1) * 8)) return false;
    }

    // String pool
    size_t str_cnt_off = r.pos;
    uint32_t old_str_cnt = 0;
    if (!r.read_u30(old_str_cnt) || old_str_cnt == 0) return false;
    size_t str_data_start = r.pos;
    std::vector<std::string> strs(old_str_cnt);
    for (uint32_t i = 1; i < old_str_cnt; ++i) {
        uint32_t slen = 0;
        if (!r.read_u30(slen) || r.pos + slen > r.size) return false;
        strs[i].assign(reinterpret_cast<const char *>(r.data + r.pos), slen);
        r.pos += slen;
    }
    size_t str_end_off = r.pos;

    // Namespaces
    uint32_t ns_cnt = 0;
    if (!r.read_u30(ns_cnt)) return false;
    std::vector<std::string> ns_names(std::max<uint32_t>(1, ns_cnt));
    for (uint32_t i = 1; i < ns_cnt; ++i) {
        uint8_t nk = 0;
        uint32_t nm = 0;
        if (!r.read_u8(nk) || !r.read_u30(nm) || nm >= strs.size()) return false;
        ns_names[i] = strs[nm];
    }

    // Namespace sets
    uint32_t nsset_cnt = 0;
    if (!r.read_u30(nsset_cnt)) return false;
    for (uint32_t i = 1; i < nsset_cnt; ++i) {
        uint32_t c = 0;
        if (!r.read_u30(c)) return false;
        for (uint32_t j = 0; j < c; ++j) {
            uint32_t idx = 0;
            if (!r.read_u30(idx)) return false;
        }
    }

    // Multinames
    uint32_t mn_cnt = 0;
    if (!r.read_u30(mn_cnt)) return false;
    std::vector<AbcMultiname> mns(std::max<uint32_t>(1, mn_cnt));
    for (uint32_t i = 1; i < mn_cnt; ++i) {
        uint8_t mk = 0;
        if (!r.read_u8(mk)) return false;
        mns[i].kind = mk;
        if (mk == 7 || mk == 13) {
            uint32_t ns_i = 0, nm_i = 0;
            if (!r.read_u30(ns_i) || !r.read_u30(nm_i) ||
                ns_i >= ns_names.size() || nm_i >= strs.size()) return false;
            mns[i].ns = ns_names[ns_i];
            mns[i].name = strs[nm_i];
        } else if (mk == 15 || mk == 16) {
            uint32_t nm_i = 0;
            if (!r.read_u30(nm_i) || nm_i >= strs.size()) return false;
            mns[i].name = strs[nm_i];
        } else if (mk == 17 || mk == 18) {
            // no extra fields
        } else if (mk == 9 || mk == 14) {
            uint32_t nm_i = 0, nsi = 0;
            if (!r.read_u30(nm_i) || !r.read_u30(nsi) || nm_i >= strs.size()) return false;
            mns[i].name = strs[nm_i];
        } else if (mk == 27 || mk == 28) {
            uint32_t nsi = 0;
            if (!r.read_u30(nsi)) return false;
        } else if (mk == 29) {
            uint32_t q = 0, c = 0;
            if (!r.read_u30(q) || !r.read_u30(c)) return false;
            for (uint32_t j = 0; j < c; ++j) {
                uint32_t a = 0;
                if (!r.read_u30(a)) return false;
            }
        } else {
            return false;
        }
    }

    auto find_str = [&strs](const char *s, uint32_t &idx) -> bool {
        for (uint32_t i = 1; i < strs.size(); ++i) {
            if (strs[i] == s) { idx = i; return true; }
        }
        return false;
    };

    auto find_qname = [&mns](const char *ns, const char *nm, uint32_t &idx) -> bool {
        for (uint32_t i = 1; i < mns.size(); ++i) {
            if ((mns[i].kind == 7 || mns[i].kind == 13) &&
                mns[i].ns == ns && mns[i].name == nm) {
                idx = i;
                return true;
            }
        }
        return false;
    };

    auto find_mn = [&mns](const char *nm, uint32_t &idx) -> bool {
        for (uint32_t i = 1; i < mns.size(); ++i) {
            if (mns[i].kind == 9 && mns[i].name == nm) { idx = i; return true; }
        }
        for (uint32_t i = 1; i < mns.size(); ++i) {
            if (mns[i].kind == 7 && mns[i].ns.empty() && mns[i].name == nm) {
                idx = i;
                return true;
            }
        }
        return false;
    };

    // Methods
    size_t method_cnt_off = r.pos;
    uint32_t old_mcnt = 0;
    if (!r.read_u30(old_mcnt)) return false;
    size_t method_data_start = r.pos;
    for (uint32_t i = 0; i < old_mcnt; ++i) {
        uint32_t pc = 0, rt = 0, nm = 0;
        uint8_t fl = 0;
        if (!r.read_u30(pc) || !r.read_u30(rt)) return false;
        for (uint32_t j = 0; j < pc; ++j) {
            uint32_t pt = 0;
            if (!r.read_u30(pt)) return false;
        }
        if (!r.read_u30(nm) || !r.read_u8(fl)) return false;
        if (fl & 0x08u) {
            uint32_t oc = 0;
            if (!r.read_u30(oc)) return false;
            for (uint32_t j = 0; j < oc; ++j) {
                uint32_t val = 0;
                uint8_t vk = 0;
                if (!r.read_u30(val) || !r.read_u8(vk)) return false;
            }
        }
        if (fl & 0x80u) {
            for (uint32_t j = 0; j < pc; ++j) {
                uint32_t pn = 0;
                if (!r.read_u30(pn)) return false;
            }
        }
    }
    size_t method_end_off = r.pos;

    // Metadata
    uint32_t metacnt = 0;
    if (!r.read_u30(metacnt)) return false;
    for (uint32_t i = 0; i < metacnt; ++i) {
        uint32_t nm = 0, ic = 0;
        if (!r.read_u30(nm) || !r.read_u30(ic)) return false;
        for (uint32_t j = 0; j < ic * 2; ++j) {
            uint32_t kv = 0;
            if (!r.read_u30(kv)) return false;
        }
    }

    // Instances
    uint32_t ccnt = 0;
    if (!r.read_u30(ccnt)) return false;
    std::vector<ClassTraitMethod> cls_methods;
    for (uint32_t i = 0; i < ccnt; ++i) {
        uint32_t nm = 0, sup = 0, ic = 0, iinit = 0;
        uint8_t fl = 0;
        if (!r.read_u30(nm) || !r.read_u30(sup) || !r.read_u8(fl)) return false;
        if (fl & 0x08u) {
            uint32_t prot = 0;
            if (!r.read_u30(prot)) return false;
        }
        if (!r.read_u30(ic)) return false;
        for (uint32_t j = 0; j < ic; ++j) {
            uint32_t iface = 0;
            if (!r.read_u30(iface)) return false;
        }
        if (!r.read_u30(iinit)) return false;
        std::string cns = (nm < mns.size()) ? mns[nm].ns : std::string();
        std::string cnm = (nm < mns.size()) ? mns[nm].name : std::string();
        if (!skip_traits(r, mns, cns, cnm, &cls_methods)) return false;
    }

    // Classes + scripts
    for (uint32_t i = 0; i < ccnt; ++i) {
        uint32_t cinit = 0;
        if (!r.read_u30(cinit)) return false;
        if (!skip_traits(r, mns, "", "", nullptr)) return false;
    }
    uint32_t scnt = 0;
    if (!r.read_u30(scnt)) return false;
    for (uint32_t i = 0; i < scnt; ++i) {
        uint32_t sinit = 0;
        if (!r.read_u30(sinit)) return false;
        if (!skip_traits(r, mns, "", "", nullptr)) return false;
    }

    // Method bodies
    size_t bodies_cnt_off = r.pos;
    uint32_t bcnt = 0;
    if (!r.read_u30(bcnt)) return false;
    std::vector<AbcMethodBody> bodies(bcnt);
    for (uint32_t i = 0; i < bcnt; ++i) {
        AbcMethodBody &b = bodies[i];
        uint32_t clen = 0, ecnt = 0;
        if (!r.read_u30(b.mid) || !r.read_u30(b.max_stack) ||
            !r.read_u30(b.local_count) || !r.read_u30(b.init_scope_depth) ||
            !r.read_u30(b.max_scope_depth) || !r.read_u30(clen) ||
            r.pos + clen > r.size) return false;
        b.code.assign(r.data + r.pos, r.data + r.pos + clen);
        r.pos += clen;
        if (!r.read_u30(ecnt)) return false;
        b.exceptions.resize(ecnt);
        for (uint32_t j = 0; j < ecnt; ++j) {
            if (!r.read_u30(b.exceptions[j].from) ||
                !r.read_u30(b.exceptions[j].to) ||
                !r.read_u30(b.exceptions[j].target) ||
                !r.read_u30(b.exceptions[j].exc_type) ||
                !r.read_u30(b.exceptions[j].var_name)) return false;
        }
        size_t tr_start = r.pos;
        if (!skip_traits(r, mns, "", "", nullptr)) return false;
        b.traits_raw.assign(r.data + tr_start, r.data + r.pos);
    }

    if (r.pos != r.size) return false;

    auto find_cls_method = [&cls_methods](const char *cns, const char *cnm, const char *tn, uint32_t &mid) -> bool {
        for (const ClassTraitMethod &m : cls_methods) {
            if (m.cls_ns == cns && m.cls_name == cnm && m.trait_name == tn) {
                mid = m.mid;
                return true;
            }
        }
        return false;
    };

    auto find_body = [&bodies](uint32_t mid) -> AbcMethodBody * {
        for (AbcMethodBody &b : bodies) {
            if (b.mid == mid) return &b;
        }
        return nullptr;
    };

    uint32_t mn_EI = 0, mn_call = 0, mn_push = 0, str_label = 0;
    if (!find_qname("flash.external", "ExternalInterface", mn_EI) ||
        !find_qname("", "call", mn_call) ||
        !find_qname("http://adobe.com/AS3/2006/builtin", "push", mn_push) ||
        !find_str("label", str_label)) {
        return false;
    }

    std::vector<std::string> extra_strs;
    auto add_str = [&extra_strs, old_str_cnt](const char *s) -> uint32_t {
        uint32_t idx = old_str_cnt + static_cast<uint32_t>(extra_strs.size());
        extra_strs.emplace_back(s);
        return idx;
    };

    std::vector<uint8_t> extra_methods_raw;
    uint32_t new_mcnt = old_mcnt;

    if (kind == TargetKind::MainMenu) {
        uint32_t mid_show = 0, mid_btnA = 0;
        uint32_t str_avail = 0, str_enum = 0, mn_enum = 0, mn_mode = 0, mn_MODE_NONE = 0;
        if (!find_cls_method("lobby.menus", "MainMenu", "ShowGameTypeSelection", mid_show) ||
            !find_cls_method("lobby.menus", "MainMenu", "ButtonA", mid_btnA) ||
            !find_str("available", str_avail) ||
            !find_str("enum", str_enum) ||
            !find_mn("enum", mn_enum) ||
            !find_qname("lobby.menus:MainMenu", "_mode", mn_mode) ||
            !find_qname("lobby.menus:MainMenu", "MODE_NONE", mn_MODE_NONE)) {
            return false;
        }

        AbcMethodBody *b_show = find_body(mid_show);
        AbcMethodBody *b_btnA = find_body(mid_btnA);
        if (!b_show || !b_btnA) return false;

        uint32_t str_exit_label = add_str("Exit to Desktop");
        uint32_t str_exit_cmd   = add_str(kExitCommand);

        // 1. Append { label: "Exit to Desktop", available: true, enum: 3 } to list_data after New Game push
        std::vector<uint8_t> call_push{0x4f};
        write_u30(call_push, mn_push);
        call_push.push_back(0x01);

        std::vector<uint8_t> show_pat{0x24, 0x00, 0x55, 0x03};
        show_pat.insert(show_pat.end(), call_push.begin(), call_push.end());

        size_t pat_off = 0;
        if (!find_insn_pattern(b_show->code, show_pat, pat_off)) return false;
        size_t ins_pos = pat_off + show_pat.size();

        std::vector<uint8_t> show_ins;
        show_ins.push_back(0xd1); // getlocal1 (list_data)
        show_ins.push_back(0x2c); write_u30(show_ins, str_label);
        show_ins.push_back(0x2c); write_u30(show_ins, str_exit_label);
        show_ins.push_back(0x2c); write_u30(show_ins, str_avail);
        show_ins.push_back(0x26); // pushtrue
        show_ins.push_back(0x2c); write_u30(show_ins, str_enum);
        show_ins.push_back(0x24); show_ins.push_back(0x03); // pushbyte 3
        show_ins.push_back(0x55); show_ins.push_back(0x03); // newobject 3
        show_ins.insert(show_ins.end(), call_push.begin(), call_push.end());

        if (!splice_abc_code(b_show->code, ins_pos, show_ins, false, b_show->exceptions)) return false;
        b_show->max_stack = std::max<uint32_t>(b_show->max_stack, 9);

        // 2. Intercept enum == 3 right after `setlocal3` in MainMenu::ButtonA
        std::vector<uint8_t> btnA_pat{0x66};
        write_u30(btnA_pat, mn_enum);
        btnA_pat.push_back(0xd7); // setlocal3

        size_t btnA_pat_off = 0;
        if (!find_insn_pattern(b_btnA->code, btnA_pat, btnA_pat_off)) return false;
        size_t btnA_ins_pos = btnA_pat_off + btnA_pat.size();

        std::vector<uint8_t> then_blk;
        then_blk.push_back(0xd0); // getlocal0
        then_blk.push_back(0xd0); // getlocal0
        then_blk.push_back(0x66); write_u30(then_blk, mn_MODE_NONE);
        then_blk.push_back(0x68); write_u30(then_blk, mn_mode);
        then_blk.push_back(0x60); write_u30(then_blk, mn_EI);
        then_blk.push_back(0x2c); write_u30(then_blk, str_exit_cmd);
        then_blk.push_back(0x4f); write_u30(then_blk, mn_call); then_blk.push_back(0x01);
        then_blk.push_back(0x47); // returnvoid

        std::vector<uint8_t> btnA_ins;
        btnA_ins.push_back(0xd3); // getlocal3
        btnA_ins.push_back(0x24); btnA_ins.push_back(0x03); // pushbyte 3
        btnA_ins.push_back(0x1a); // ifstrictne
        write_s24(btnA_ins, static_cast<int32_t>(then_blk.size()));
        btnA_ins.insert(btnA_ins.end(), then_blk.begin(), then_blk.end());

        if (!splice_abc_code(b_btnA->code, btnA_ins_pos, btnA_ins, false, b_btnA->exceptions)) return false;
        b_btnA->max_stack = std::max<uint32_t>(b_btnA->max_stack, 5);
    } else if (kind == TargetKind::PauseMain) {
        uint32_t mid_intro = 0, mid_btnA = 0;
        uint32_t str_menu = 0, str_command = 0, str_quit = 0, str_playSound = 0, str_selectSnd = 0;
        uint32_t mn_undefined = 0, mn_menuItems = 0, mn_command = 0;
        uint32_t mn_alertManager = 0, mn_AlertMenu = 0, mn_DANGER = 0, mn_OK_CANCEL = 0, mn_ShowAlert = 0;
        uint32_t mn_Keys = 0, mn_BUTTON_A = 0;

        if (!find_cls_method("pause.menus", "PauseMain", "Intro", mid_intro) ||
            !find_cls_method("pause.menus", "PauseMain", "ButtonA", mid_btnA) ||
            !find_str("menu", str_menu) ||
            !find_str("command", str_command) ||
            !find_str("quit", str_quit) ||
            !find_str("playSound", str_playSound) ||
            !find_str("UIMenuSelectEvent", str_selectSnd) ||
            !find_qname("", "undefined", mn_undefined) ||
            !find_qname("pause.menus:PauseMain", "_menuItems", mn_menuItems) ||
            !find_mn("command", mn_command) ||
            !find_qname("", "alertManager", mn_alertManager) ||
            !find_qname("overlay.alerts", "AlertMenu", mn_AlertMenu) ||
            !find_qname("", "SEVERITY_DANGER", mn_DANGER) ||
            !find_qname("", "TYPE_OK_CANCEL", mn_OK_CANCEL) ||
            !find_qname("interfaces:IAlertManager", "ShowAlert", mn_ShowAlert) ||
            !find_mn("Keys", mn_Keys) ||
            !find_qname("", "BUTTON_A", mn_BUTTON_A)) {
            return false;
        }

        AbcMethodBody *b_intro = find_body(mid_intro);
        AbcMethodBody *b_btnA  = find_body(mid_btnA);
        if (!b_intro || !b_btnA) return false;

        uint32_t str_exit_label    = add_str("Exit to Desktop");
        uint32_t str_exit_desc_cmd = add_str("exit_desktop");
        uint32_t str_confirm_msg   = add_str("Are you sure you want to exit to desktop? Any unsaved progress will be lost.");
        uint32_t str_exit_cmd      = add_str(kExitCommand);

        // Append confirmation callback method_info: param_count=1, ret=0(*), param0=0(*), name=1(""), flags=0
        uint32_t new_cb_mid = old_mcnt;
        extra_methods_raw = {0x01, 0x00, 0x00, 0x01, 0x00};
        new_mcnt = old_mcnt + 1;

        // 1. Append { label: "Exit to Desktop", menu: undefined, command: "exit_desktop" } after "quit" in PauseMain::Intro
        std::vector<uint8_t> call_push{0x4f};
        write_u30(call_push, mn_push);
        call_push.push_back(0x01);

        std::vector<uint8_t> intro_pat{0x2c};
        write_u30(intro_pat, str_quit);
        intro_pat.push_back(0x55);
        intro_pat.push_back(0x03);
        intro_pat.insert(intro_pat.end(), call_push.begin(), call_push.end());

        size_t intro_pat_off = 0;
        if (!find_insn_pattern(b_intro->code, intro_pat, intro_pat_off)) return false;
        size_t intro_ins_pos = intro_pat_off + intro_pat.size();

        std::vector<uint8_t> intro_ins;
        intro_ins.push_back(0xd0); // getlocal0
        intro_ins.push_back(0x66); write_u30(intro_ins, mn_menuItems);
        intro_ins.push_back(0x2c); write_u30(intro_ins, str_label);
        intro_ins.push_back(0x2c); write_u30(intro_ins, str_exit_label);
        intro_ins.push_back(0x2c); write_u30(intro_ins, str_menu);
        intro_ins.push_back(0x60); write_u30(intro_ins, mn_undefined);
        intro_ins.push_back(0x2c); write_u30(intro_ins, str_command);
        intro_ins.push_back(0x2c); write_u30(intro_ins, str_exit_desc_cmd);
        intro_ins.push_back(0x55); intro_ins.push_back(0x03); // newobject 3
        intro_ins.insert(intro_ins.end(), call_push.begin(), call_push.end());

        if (!splice_abc_code(b_intro->code, intro_ins_pos, intro_ins, false, b_intro->exceptions)) return false;
        b_intro->max_stack = std::max<uint32_t>(b_intro->max_stack, 9);

        // 2. Intercept command == "exit_desktop" before `if (command == "quit")` in PauseMain::ButtonA
        std::vector<uint8_t> btnA_pat{0x65, 0x01, 0x6c, 0x02, 0x66};
        write_u30(btnA_pat, mn_command);
        btnA_pat.push_back(0x2c);
        write_u30(btnA_pat, str_quit);

        size_t pat_off = 0;
        size_t btnA_ins_pos = 0;
        if (!find_insn_pattern(b_btnA->code, btnA_pat, pat_off, &btnA_ins_pos)) return false;

        std::vector<uint8_t> then_blk;
        then_blk.push_back(0x60); write_u30(then_blk, mn_EI);
        then_blk.push_back(0x2c); write_u30(then_blk, str_playSound);
        then_blk.push_back(0x2c); write_u30(then_blk, str_selectSnd);
        then_blk.push_back(0x4f); write_u30(then_blk, mn_call); then_blk.push_back(0x02);
        then_blk.push_back(0x60); write_u30(then_blk, mn_alertManager);
        then_blk.push_back(0x2c); write_u30(then_blk, str_exit_label);
        then_blk.push_back(0x2c); write_u30(then_blk, str_confirm_msg);
        then_blk.push_back(0x40); write_u30(then_blk, new_cb_mid);
        then_blk.push_back(0x60); write_u30(then_blk, mn_AlertMenu);
        then_blk.push_back(0x66); write_u30(then_blk, mn_DANGER);
        then_blk.push_back(0x60); write_u30(then_blk, mn_AlertMenu);
        then_blk.push_back(0x66); write_u30(then_blk, mn_OK_CANCEL);
        then_blk.push_back(0x4f); write_u30(then_blk, mn_ShowAlert); then_blk.push_back(0x05);
        then_blk.push_back(0x47); // returnvoid

        std::vector<uint8_t> btnA_ins{0x65, 0x01, 0x6c, 0x02, 0x66};
        write_u30(btnA_ins, mn_command);
        btnA_ins.push_back(0x2c);
        write_u30(btnA_ins, str_exit_desc_cmd);
        btnA_ins.push_back(0x1a); // ifstrictne
        write_s24(btnA_ins, static_cast<int32_t>(then_blk.size()));
        btnA_ins.insert(btnA_ins.end(), then_blk.begin(), then_blk.end());

        if (!splice_abc_code(b_btnA->code, btnA_ins_pos, btnA_ins, true, b_btnA->exceptions)) return false;
        b_btnA->max_stack = std::max<uint32_t>(b_btnA->max_stack, 6);

        // 3. Append callback body
        std::vector<uint8_t> cb_then;
        cb_then.push_back(0x60); write_u30(cb_then, mn_EI);
        cb_then.push_back(0x2c); write_u30(cb_then, str_exit_cmd);
        cb_then.push_back(0x4f); write_u30(cb_then, mn_call); cb_then.push_back(0x01);

        AbcMethodBody cb_body;
        cb_body.mid              = new_cb_mid;
        cb_body.max_stack        = 3;
        cb_body.local_count      = 2;
        cb_body.init_scope_depth = b_btnA->init_scope_depth;
        cb_body.max_scope_depth  = b_btnA->init_scope_depth;
        cb_body.code.push_back(0xd1); // getlocal1 (key)
        cb_body.code.push_back(0x60); write_u30(cb_body.code, mn_Keys);
        cb_body.code.push_back(0x66); write_u30(cb_body.code, mn_BUTTON_A);
        cb_body.code.push_back(0x14); // ifne
        write_s24(cb_body.code, static_cast<int32_t>(cb_then.size()));
        cb_body.code.insert(cb_body.code.end(), cb_then.begin(), cb_then.end());
        cb_body.code.push_back(0x47); // returnvoid
        cb_body.traits_raw = {0x00};

        bodies.push_back(std::move(cb_body));
    } else {
        return false;
    }

    // Rebuild ABC byte stream
    out.clear();
    out.reserve(abc_len + 512);

    append_bytes(out, abc, str_cnt_off);
    write_u30(out, old_str_cnt + static_cast<uint32_t>(extra_strs.size()));
    append_bytes(out, abc + str_data_start, str_end_off - str_data_start);
    for (const std::string &s : extra_strs) {
        write_u30(out, static_cast<uint32_t>(s.size()));
        append_bytes(out, reinterpret_cast<const uint8_t *>(s.data()), s.size());
    }

    append_bytes(out, abc + str_end_off, method_cnt_off - str_end_off);
    write_u30(out, new_mcnt);
    append_bytes(out, abc + method_data_start, method_end_off - method_data_start);
    if (!extra_methods_raw.empty()) {
        append_bytes(out, extra_methods_raw.data(), extra_methods_raw.size());
    }

    append_bytes(out, abc + method_end_off, bodies_cnt_off - method_end_off);
    write_u30(out, static_cast<uint32_t>(bodies.size()));
    for (const AbcMethodBody &b : bodies) {
        write_u30(out, b.mid);
        write_u30(out, b.max_stack);
        write_u30(out, b.local_count);
        write_u30(out, b.init_scope_depth);
        write_u30(out, b.max_scope_depth);
        write_u30(out, static_cast<uint32_t>(b.code.size()));
        append_bytes(out, b.code.data(), b.code.size());
        write_u30(out, static_cast<uint32_t>(b.exceptions.size()));
        for (const AbcException &ex : b.exceptions) {
            write_u30(out, ex.from);
            write_u30(out, ex.to);
            write_u30(out, ex.target);
            write_u30(out, ex.exc_type);
            write_u30(out, ex.var_name);
        }
        append_bytes(out, b.traits_raw.data(), b.traits_raw.size());
    }

    return true;
}

bool patch_gfx_buffer(const std::vector<uint8_t> &raw, TargetKind kind, std::vector<uint8_t> &out) {
    if (raw.size() < 24) return false;
    // Uncompressed Scaleform GFX/SWF ("GFX" or "FWS")
    if ((memcmp(raw.data(), "GFX", 3) != 0 && memcmp(raw.data(), "FWS", 3) != 0)) {
        fprintf(stderr, "[ExitMenu] Unsupported SWF/GFX signature '%c%c%c' (compressed?)\n",
                raw[0], raw[1], raw[2]);
        return false;
    }

    uint8_t nbits = raw[8] >> 3;
    size_t rect_bytes = (5u + 4u * static_cast<size_t>(nbits) + 7u) / 8u;
    size_t pos = 8u + rect_bytes + 4u;
    if (pos > raw.size()) return false;

    while (pos + 2 <= raw.size()) {
        size_t tag_start = pos;
        uint16_t hdr = static_cast<uint16_t>(raw[pos]) | (static_cast<uint16_t>(raw[pos + 1]) << 8);
        pos += 2;
        uint16_t code = hdr >> 6;
        uint32_t tlen = hdr & 0x3fu;
        if (tlen == 0x3fu) {
            if (pos + 4 > raw.size()) return false;
            memcpy(&tlen, raw.data() + pos, 4);
            pos += 4;
        }
        if (pos + tlen > raw.size()) return false;

        if (code == 82) { // DoABC
            if (tlen <= 5) return false;
            const uint8_t *tag_body = raw.data() + pos;
            const void *nul = memchr(tag_body + 4, '\0', tlen - 4);
            if (!nul) return false;
            size_t abc_hdr_len = static_cast<size_t>(static_cast<const uint8_t *>(nul) - tag_body) + 1;
            const uint8_t *abc_ptr = tag_body + abc_hdr_len;
            size_t abc_len = tlen - abc_hdr_len;

            std::vector<uint8_t> patched_abc;
            if (!patch_abc(abc_ptr, abc_len, kind, patched_abc)) return false;

            size_t new_tlen = abc_hdr_len + patched_abc.size();
            if (new_tlen > 0xffffffffu) return false;

            out.clear();
            out.reserve(raw.size() + (patched_abc.size() - abc_len) + 16);
            append_bytes(out, raw.data(), tag_start);
            uint16_t long_hdr = static_cast<uint16_t>((82u << 6) | 0x3fu);
            write_u16(out, long_hdr);
            write_u32(out, static_cast<uint32_t>(new_tlen));
            append_bytes(out, tag_body, abc_hdr_len);
            append_bytes(out, patched_abc.data(), patched_abc.size());
            size_t next_pos = pos + tlen;
            append_bytes(out, raw.data() + next_pos, raw.size() - next_pos);

            uint32_t total_len = static_cast<uint32_t>(out.size());
            memcpy(out.data() + 4, &total_len, 4);
            return true;
        }

        pos += tlen;
    }

    return false;
}

// ----------------------------------------------------------------------------
// Guest hooks
// ----------------------------------------------------------------------------

TargetKind classify_gfx_url(const char *url) {
    if (!url) return TargetKind::None;
    char norm[512];
    size_t len = 0;
    for (const char *p = url; *p && len + 1 < sizeof(norm); ++p) {
        char c = *p;
        if (c == '\\') c = '/';
        else c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        norm[len++] = c;
    }
    norm[len] = '\0';

    auto ends_with_rel = [&norm, len](const char *suffix) -> bool {
        size_t slen = strlen(suffix);
        if (len < slen) return false;
        if (memcmp(norm + len - slen, suffix, slen) != 0) return false;
        return len == slen || norm[len - slen - 1] == '/';
    };

    if (ends_with_rel("lobby/main.gfx"))      return TargetKind::MainMenu;
    if (ends_with_rel("pause/pausemain.gfx")) return TargetKind::PauseMain;
    return TargetKind::None;
}

void *wrap_in_scaleform_memory_file(const std::vector<uint8_t> &buf) {
    void **allocator = *reinterpret_cast<void ***>(g_image + g_offset_HeapPtr);
    if (!allocator || !*allocator) return nullptr;

    void **alloc_vptr = *reinterpret_cast<void ***>(allocator);
    auto alloc_fn = reinterpret_cast<HeapAllocFn>(alloc_vptr[0x20 / 8]);
    auto free_fn  = reinterpret_cast<HeapFreeFn>(alloc_vptr[0x28 / 8]);

    void *entry = alloc_fn(allocator, 0x38, 0x10);
    if (!entry) return nullptr;
    memset(entry, 0, 0x38);

    void *mem = alloc_fn(allocator, buf.size(), 0x10);
    if (!mem) {
        free_fn(allocator, entry, 0x38, 0x10);
        return nullptr;
    }
    memcpy(mem, buf.data(), buf.size());

    *reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(entry) + 0x20) =
        static_cast<uint32_t>(buf.size());
    *reinterpret_cast<void **>(static_cast<uint8_t *>(entry) + 0x28) = mem;

    auto get_cache_file = reinterpret_cast<GetCacheFileFn>(g_image + g_offset_GetCacheFile);
    void *mem_file = get_cache_file(entry);
    if (!mem_file) {
        free_fn(allocator, mem, buf.size(), 0x10);
        free_fn(allocator, entry, 0x38, 0x10);
        return nullptr;
    }
    return mem_file;
}

__attribute__((noinline))
void *patch_opened_gfx_file(void *orig_file, const char *url, TargetKind kind) {
    void **vptr = *reinterpret_cast<void ***>(orig_file);
    auto is_valid_fn   = reinterpret_cast<GFxIsValidFn>(vptr[3]);   // +0x18
    auto get_length_fn = reinterpret_cast<GFxGetLengthFn>(vptr[8]); // +0x40
    auto read_fn       = reinterpret_cast<GFxReadFn>(vptr[11]);     // +0x58
    auto seek_fn       = reinterpret_cast<GFxSeekFn>(vptr[15]);     // +0x78

    if (!is_valid_fn(orig_file)) {
        return orig_file;
    }

    int32_t orig_len = get_length_fn(orig_file);
    if (orig_len < 24 || static_cast<size_t>(orig_len) > kMaxGfxSize) {
        return orig_file;
    }

    std::vector<uint8_t> orig_buf(static_cast<size_t>(orig_len));
    size_t total = 0;
    while (total < orig_buf.size()) {
        int32_t want = static_cast<int32_t>(orig_buf.size() - total);
        int32_t got  = read_fn(orig_file, orig_buf.data() + total, want);
        if (got <= 0) break;
        total += static_cast<size_t>(got);
    }
    if (total != orig_buf.size()) {
        seek_fn(orig_file, 0, 0);
        return orig_file;
    }

    std::vector<uint8_t> patched_buf;
    if (!patch_gfx_buffer(orig_buf, kind, patched_buf)) {
        fprintf(stderr, "[ExitMenu] Warning: DoABC patch failed for '%s', falling back to original.\n", url);
        seek_fn(orig_file, 0, 0);
        return orig_file;
    }

    void *mem_file = wrap_in_scaleform_memory_file(patched_buf);
    if (!mem_file) {
        fprintf(stderr, "[ExitMenu] Warning: Failed to wrap patched '%s' in ScaleformMemoryFile.\n", url);
        seek_fn(orig_file, 0, 0);
        return orig_file;
    }

    auto release_fn = reinterpret_cast<GFxReleaseFn>(g_image + g_offset_GFxRelease);
    release_fn(orig_file);

    printf("[ExitMenu] Patched '%s' in memory (%zu -> %zu bytes)\n",
           url, orig_buf.size(), patched_buf.size());
    fflush(stdout);
    return mem_file;
}

ABI void *Hook_GFxFileOpener_OpenFile(void *self, const char *url, int32_t flags, int32_t mode) {
    TargetKind kind = classify_gfx_url(url);
    void *orig_file = orig_OpenFile(self, url, flags, mode);
    if (kind == TargetKind::None || !orig_file) {
        return orig_file;
    }
    return patch_opened_gfx_file(orig_file, url, kind);
}

ABI void Hook_ExternalInterface_Callback(void *self, void *movie_view, const char *method_name,
                                         void *args, uint32_t num_args) {
    if (method_name && strcmp(method_name, kExitCommand) == 0) {
        printf("[ExitMenu] Exit to Desktop requested by Scaleform UI.\n");
        fflush(stdout);
        runtime_exit_to_desktop();
        return;
    }
    orig_EICallback(self, movie_view, method_name, args, num_args);
}

} // namespace

extern "C" {

void runtime_exit_menu_install(unsigned char *image, size_t size,
                               const RcRuntimeSegment *segments, uint64_t ns,
                               void *tramp_buf, size_t tramp_cap) {
    if (!image || !tramp_buf) return;

    const char *env_disabled = getenv("RC_EXIT_MENU");
    if (env_disabled && env_disabled[0] == '0') {
        printf("[ExitMenu] RC_EXIT_MENU=0: Exit to Desktop UI hooks disabled.\n");
        return;
    }

    uint64_t off_openfile = 0;
    uint64_t off_tail     = 0;
    uint64_t off_close    = 0;
    uint64_t off_heap_ref = 0;
    uint64_t off_ei_cb    = 0;
    uint64_t off_release  = 0;
    uint64_t off_cache    = 0;
    uint64_t off_heap_ptr = 0;

    if (!rc::hook::FindUniquePattern("ExitMenu", "GFxFileOpener::OpenFile",
                                     image, size, segments, ns, kAob_OpenFile, &off_openfile) ||
        !rc::hook::FindUniquePatternInRange("ExitMenu", "GFxFileOpener::OpenFile tail",
                                            image, size, off_openfile, off_openfile + 0x200u,
                                            kAob_OpenFileTail, &off_tail) ||
        !rc::hook::ResolveRel32Target("ExitMenu", "GRefCountBase::Release",
                                      image, size, segments, ns,
                                      off_tail + 23u, 1u, 5u, &off_release, true) ||
        !rc::hook::ResolveRel32Target("ExitMenu", "GetCacheFile",
                                      image, size, segments, ns,
                                      off_tail + 32u, 1u, 5u, &off_cache, true) ||
        !rc::hook::FindUniquePattern("ExitMenu", "ScaleformMemoryFile::Close",
                                     image, size, segments, ns, kAob_MemoryFileClose, &off_close) ||
        !rc::hook::FindUniquePatternInRange("ExitMenu", "ScaleformMemoryFile::Close heap",
                                            image, size, off_close, off_close + 0x90u,
                                            kAob_MemoryFileCloseHeap, &off_heap_ref) ||
        !rc::hook::ResolveRel32Target("ExitMenu", "ScaleformHeapPtr",
                                      image, size, segments, ns,
                                      off_heap_ref + 9u, 3u, 7u, &off_heap_ptr, false) ||
        !rc::hook::FindUniquePattern("ExitMenu", "ExternalInterface::Callback",
                                     image, size, segments, ns, kAob_EICallback, &off_ei_cb)) {
        fprintf(stderr, "[ExitMenu] Required Scaleform AOB resolution failed — leaving UI untouched.\n");
        return;
    }

    if (memcmp(image + off_release, kExpected_GFxRelease, sizeof(kExpected_GFxRelease)) != 0 ||
        memcmp(image + off_cache, kExpected_GetCache, sizeof(kExpected_GetCache)) != 0) {
        fprintf(stderr, "[ExitMenu] Decoded Scaleform helper signature mismatch — leaving UI untouched.\n");
        return;
    }

    rc::hook::HookTransaction tx("ExitMenu", image, size, tramp_buf, tramp_cap);
    tx.Add("GFxFileOpener::OpenFile", off_openfile, kExpected_OpenFile, 6,
           reinterpret_cast<void *>(Hook_GFxFileOpener_OpenFile),
           reinterpret_cast<void **>(&orig_OpenFile));
    tx.Add("ExternalInterface::Callback", off_ei_cb, kExpected_EICallback, 6,
           reinterpret_cast<void *>(Hook_ExternalInterface_Callback),
           reinterpret_cast<void **>(&orig_EICallback));

    size_t tramp_used = 0;
    if (!tx.Commit(&tramp_used)) {
        fprintf(stderr, "[ExitMenu] Transactional hook commit aborted — leaving UI untouched.\n");
        return;
    }

    g_image               = image;
    g_offset_GetCacheFile = off_cache;
    g_offset_GFxRelease   = off_release;
    g_offset_HeapPtr      = off_heap_ptr;

    printf("[ExitMenu] Installed AOB hooks: OpenFile=+0x%llx EICallback=+0x%llx GetCacheFile=+0x%llx "
           "Release=+0x%llx HeapPtr=+0x%llx (tramp=%zu/%zu bytes)\n",
           static_cast<unsigned long long>(off_openfile),
           static_cast<unsigned long long>(off_ei_cb),
           static_cast<unsigned long long>(off_cache),
           static_cast<unsigned long long>(off_release),
           static_cast<unsigned long long>(off_heap_ptr),
           tramp_used, tramp_cap);
}

} // extern "C"
