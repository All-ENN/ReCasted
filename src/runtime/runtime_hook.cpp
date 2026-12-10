#include "runtime_hook.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace rc::hook {

namespace {

struct ParsedPattern {
    std::vector<uint8_t> bytes;
    std::vector<uint8_t> mask; // 1 = exact byte, 0 = wildcard
};

bool ParseHexByte(const char *tok, size_t len, uint8_t &out) {
    if (len == 0 || len > 2) return false;
    uint32_t val = 0;
    for (size_t i = 0; i < len; ++i) {
        char c = tok[i];
        uint32_t nibble = 0;
        if (c >= '0' && c <= '9') nibble = static_cast<uint32_t>(c - '0');
        else if (c >= 'a' && c <= 'f') nibble = 10u + static_cast<uint32_t>(c - 'a');
        else if (c >= 'A' && c <= 'F') nibble = 10u + static_cast<uint32_t>(c - 'A');
        else return false;
        val = (val << 4) | nibble;
    }
    out = static_cast<uint8_t>(val);
    return true;
}

bool ParsePattern(const char *pattern_str, ParsedPattern &out) {
    out.bytes.clear();
    out.mask.clear();
    if (!pattern_str) return false;

    const char *p = pattern_str;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') ++p;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') ++p;
        size_t len = static_cast<size_t>(p - start);

        if ((len == 1 && start[0] == '?') ||
            (len == 2 && start[0] == '?' && start[1] == '?')) {
            out.bytes.push_back(0);
            out.mask.push_back(0);
        } else {
            uint8_t b = 0;
            if (!ParseHexByte(start, len, b)) return false;
            out.bytes.push_back(b);
            out.mask.push_back(1);
        }
    }
    return !out.bytes.empty();
}

void ScanRange(const unsigned char *base, uint64_t range_start, uint64_t range_end,
               const ParsedPattern &pat, std::vector<uint64_t> &out_offsets) {
    if (range_end <= range_start) return;
    uint64_t span = range_end - range_start;
    if (span < pat.bytes.size()) return;

    const size_t pat_len = pat.bytes.size();
    const uint64_t limit = range_start + (span - pat_len);

    // Anchor on the first non-wildcard byte for fast inner rejection.
    size_t anchor = 0;
    while (anchor < pat_len && pat.mask[anchor] == 0) ++anchor;
    if (anchor == pat_len) return; // Reject all-wildcard patterns cleanly.
    const uint8_t anchor_byte = pat.bytes[anchor];

    for (uint64_t off = range_start; off <= limit; ++off) {
        if (base[off + anchor] != anchor_byte) continue;
        bool matched = true;
        for (size_t j = 0; j < pat_len; ++j) {
            if (pat.mask[j] && base[off + j] != pat.bytes[j]) {
                matched = false;
                break;
            }
        }
        if (matched) {
            out_offsets.push_back(off);
        }
    }
}

} // namespace

bool IsOffsetMapped(const RcRuntimeSegment *segments, uint64_t ns,
                    uint64_t offset, uint64_t len, bool require_exec) {
    if (!segments || ns == 0 || len == 0) return false;
    for (uint64_t i = 0; i < ns; ++i) {
        if (require_exec && (segments[i].flags & 1ull) == 0) continue;
        uint64_t s = segments[i].address;
        uint64_t sz = segments[i].size;
        if (offset >= s && offset - s <= sz && len <= sz - (offset - s)) {
            return true;
        }
    }
    return false;
}

AobScanResult FindPatternAll(const unsigned char *image, size_t size,
                             const RcRuntimeSegment *segments, uint64_t ns,
                             const char *pattern_str, bool executable_only) {
    AobScanResult res;
    if (!image || size == 0 || !segments || ns == 0) {
        res.status = AobStatus::NotFound;
        return res;
    }

    ParsedPattern pat;
    if (!ParsePattern(pattern_str, pat)) {
        res.status = AobStatus::InvalidPattern;
        return res;
    }

    for (uint64_t s = 0; s < ns; ++s) {
        if (executable_only && (segments[s].flags & 1ull) == 0) continue;
        uint64_t seg_start = segments[s].address;
        uint64_t seg_size  = segments[s].size;
        if (seg_start >= size) continue;
        if (seg_size > size - seg_start) seg_size = size - seg_start;
        ScanRange(image, seg_start, seg_start + seg_size, pat, res.offsets);
    }

    if (res.offsets.empty()) {
        res.status = AobStatus::NotFound;
    } else if (res.offsets.size() == 1) {
        res.status = AobStatus::Unique;
    } else {
        res.status = AobStatus::Ambiguous;
    }
    return res;
}

bool FindUniquePattern(const char *log_tag, const char *symbol_name,
                       const unsigned char *image, size_t size,
                       const RcRuntimeSegment *segments, uint64_t ns,
                       const char *pattern_str, uint64_t *out_offset,
                       bool executable_only) {
    if (!out_offset) return false;
    *out_offset = 0;

    AobScanResult res = FindPatternAll(image, size, segments, ns, pattern_str, executable_only);
    if (res.status == AobStatus::Unique) {
        *out_offset = res.offsets[0];
        return true;
    }

    if (res.status == AobStatus::NotFound) {
        fprintf(stderr, "[%s] AOB '%s': 0 matches found.\n", log_tag, symbol_name);
    } else if (res.status == AobStatus::Ambiguous) {
        fprintf(stderr, "[%s] AOB '%s': ambiguous (%zu matches) — aborting safely.\n",
                log_tag, symbol_name, res.offsets.size());
    } else {
        fprintf(stderr, "[%s] AOB '%s': invalid pattern specification.\n",
                log_tag, symbol_name);
    }
    return false;
}

bool FindUniquePatternInRange(const char *log_tag, const char *symbol_name,
                              const unsigned char *image, size_t size,
                              uint64_t range_start, uint64_t range_end,
                              const char *pattern_str, uint64_t *out_offset) {
    if (!image || !out_offset || range_start >= size) return false;
    *out_offset = 0;

    ParsedPattern pat;
    if (!ParsePattern(pattern_str, pat)) {
        fprintf(stderr, "[%s] Range AOB '%s': invalid pattern.\n", log_tag, symbol_name);
        return false;
    }

    uint64_t clamped_end = (range_end > size) ? static_cast<uint64_t>(size) : range_end;
    std::vector<uint64_t> hits;
    ScanRange(image, range_start, clamped_end, pat, hits);

    if (hits.size() == 1) {
        *out_offset = hits[0];
        return true;
    }
    fprintf(stderr, "[%s] Range AOB '%s' [+0x%llx..+0x%llx]: expected 1 match, got %zu.\n",
            log_tag, symbol_name,
            static_cast<unsigned long long>(range_start),
            static_cast<unsigned long long>(clamped_end),
            hits.size());
    return false;
}

bool ResolveRel32Target(const char *log_tag, const char *symbol_name,
                        const unsigned char *image, size_t size,
                        const RcRuntimeSegment *segments, uint64_t ns,
                        uint64_t insn_offset, size_t disp_offset_in_insn, size_t insn_len,
                        uint64_t *out_target, bool must_be_executable) {
    if (!image || !out_target || insn_len < disp_offset_in_insn + 4) return false;
    *out_target = 0;
    if (insn_offset + insn_len > size) {
        fprintf(stderr, "[%s] Resolve '%s': instruction +0x%llx out of image bounds.\n",
                log_tag, symbol_name, static_cast<unsigned long long>(insn_offset));
        return false;
    }

    int32_t disp = 0;
    memcpy(&disp, image + insn_offset + disp_offset_in_insn, sizeof(disp));
    int64_t target = static_cast<int64_t>(insn_offset + insn_len) + static_cast<int64_t>(disp);
    if (target < 0 || static_cast<uint64_t>(target) >= size) {
        fprintf(stderr, "[%s] Resolve '%s': decoded target +0x%llx out of image bounds.\n",
                log_tag, symbol_name, static_cast<unsigned long long>(target));
        return false;
    }

    uint64_t u_target = static_cast<uint64_t>(target);
    if (segments && ns > 0 &&
        !IsOffsetMapped(segments, ns, u_target, must_be_executable ? 6 : 8, must_be_executable)) {
        fprintf(stderr, "[%s] Resolve '%s': decoded target +0x%llx not in valid %s segment.\n",
                log_tag, symbol_name, static_cast<unsigned long long>(u_target),
                must_be_executable ? "executable" : "mapped");
        return false;
    }

    *out_target = u_target;
    return true;
}

HookTransaction::HookTransaction(const char *log_tag, unsigned char *image, size_t size,
                                 void *tramp_buf, size_t tramp_cap)
    : log_tag_(log_tag),
      image_(image),
      size_(size),
      tramp_buf_(static_cast<uint8_t *>(tramp_buf)),
      tramp_cap_(tramp_cap) {}

void HookTransaction::Add(const char *name, uint64_t target_offset,
                          const uint8_t *expected_prologue, size_t patch_len,
                          void *hook_fn, void **orig_trampoline) {
    if (!name || !hook_fn || !orig_trampoline || patch_len < 5 || patch_len > 15) {
        fprintf(stderr, "[%s] Transaction error: invalid hook descriptor.\n", log_tag_);
        aborted_ = true;
        return;
    }
    entries_.push_back({name, target_offset, expected_prologue, patch_len, hook_fn, orig_trampoline});
}

bool HookTransaction::Commit(size_t *out_tramp_used) {
    if (out_tramp_used) *out_tramp_used = 0;
    if (aborted_ || !image_ || !tramp_buf_ || entries_.empty()) {
        return false;
    }

    // Phase 1: Validate every staged hook before modifying a single byte in guest memory.
    size_t needed_tramp = 0;
    for (size_t i = 0; i < entries_.size(); ++i) {
        const Entry &e = entries_[i];
        if (e.target_offset + e.patch_len > size_) {
            fprintf(stderr, "[%s] Hook '%s' offset +0x%llx exceeds image size 0x%zx.\n",
                    log_tag_, e.name, static_cast<unsigned long long>(e.target_offset), size_);
            return false;
        }
        unsigned char *target = image_ + e.target_offset;
        if (e.expected_prologue && memcmp(target, e.expected_prologue, e.patch_len) != 0) {
            fprintf(stderr, "[%s] Hook '%s' prologue mismatch at +0x%llx "
                    "(got %02x %02x %02x %02x %02x %02x).\n",
                    log_tag_, e.name, static_cast<unsigned long long>(e.target_offset),
                    target[0], target[1], target[2], target[3], target[4], target[5]);
            return false;
        }
        for (size_t j = 0; j < i; ++j) {
            const Entry &prev = entries_[j];
            uint64_t a0 = e.target_offset, a1 = e.target_offset + e.patch_len;
            uint64_t b0 = prev.target_offset, b1 = prev.target_offset + prev.patch_len;
            if (a0 < b1 && b0 < a1) {
                fprintf(stderr, "[%s] Hooks '%s' and '%s' overlap at +0x%llx!\n",
                        log_tag_, e.name, prev.name, static_cast<unsigned long long>(a0));
                return false;
            }
        }

        // Each entry reserves 16 bytes for relay + 32 bytes for trampoline.
        if (needed_tramp + 48 > tramp_cap_) {
            fprintf(stderr, "[%s] Trampoline buffer exhausted (cap=%zu bytes)!\n",
                    log_tag_, tramp_cap_);
            return false;
        }

        uint8_t *relay = tramp_buf_ + needed_tramp;
        int64_t rel64 = static_cast<int64_t>(reinterpret_cast<uintptr_t>(relay)) -
                        static_cast<int64_t>(reinterpret_cast<uintptr_t>(target + 5));
        if (rel64 < -0x7fffffffLL || rel64 > 0x7fffffffLL) {
            fprintf(stderr, "[%s] Hook '%s' relay out of +/-2 GiB jump range!\n",
                    log_tag_, e.name);
            return false;
        }
        needed_tramp += 48;
    }

    // Phase 2: All checks passed — write trampolines, relays, orig pointers, and E9 prologues.
    size_t tramp_used = 0;
    for (const Entry &e : entries_) {
        unsigned char *target = image_ + e.target_offset;

        uint8_t *relay = tramp_buf_ + tramp_used;
        tramp_used += 16;
        relay[0] = 0xff; relay[1] = 0x25;
        relay[2] = 0x00; relay[3] = 0x00; relay[4] = 0x00; relay[5] = 0x00;
        uint64_t hook_addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(e.hook_fn));
        memcpy(relay + 6, &hook_addr, sizeof(hook_addr));

        uint8_t *tramp = tramp_buf_ + tramp_used;
        tramp_used += 32;
        memcpy(tramp, target, e.patch_len);
        tramp[e.patch_len + 0] = 0xff; tramp[e.patch_len + 1] = 0x25;
        tramp[e.patch_len + 2] = 0x00; tramp[e.patch_len + 3] = 0x00;
        tramp[e.patch_len + 4] = 0x00; tramp[e.patch_len + 5] = 0x00;
        uint64_t resume_addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(target + e.patch_len));
        memcpy(tramp + e.patch_len + 6, &resume_addr, sizeof(resume_addr));
        *e.orig_trampoline = tramp;

        int64_t rel64 = static_cast<int64_t>(reinterpret_cast<uintptr_t>(relay)) -
                        static_cast<int64_t>(reinterpret_cast<uintptr_t>(target + 5));
        int32_t rel32 = static_cast<int32_t>(rel64);
        target[0] = 0xe9;
        memcpy(target + 1, &rel32, sizeof(rel32));
        for (size_t k = 5; k < e.patch_len; ++k) {
            target[k] = 0x90;
        }
    }

    if (out_tramp_used) *out_tramp_used = tramp_used;
    return true;
}

} // namespace rc::hook
