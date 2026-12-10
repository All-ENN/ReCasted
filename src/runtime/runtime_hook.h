#ifndef RC_RUNTIME_HOOK_H
#define RC_RUNTIME_HOOK_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Segment descriptor matching LoaderSegment / Segment in probe.c.
 * flags bit 0 (1): executable segment (RX).
 */
typedef struct RcRuntimeSegment {
    uint64_t address;
    uint64_t size;
    uint64_t flags;
} RcRuntimeSegment;

#ifdef __cplusplus
} // extern "C"

#include <vector>

namespace rc::hook {

enum class AobStatus {
    Unique,
    NotFound,
    Ambiguous,
    InvalidPattern,
};

struct AobScanResult {
    AobStatus status = AobStatus::InvalidPattern;
    std::vector<uint64_t> offsets;
};

/**
 * Scans mapped segments for a hex AOB pattern with "??" / "?" wildcards.
 * Continues scanning across all matching segments so callers can verify uniqueness.
 */
AobScanResult FindPatternAll(const unsigned char *image, size_t size,
                             const RcRuntimeSegment *segments, uint64_t ns,
                             const char *pattern_str, bool executable_only = true);

/**
 * Requires an AOB pattern to match EXACTLY once across executable (or all) segments.
 * Returns true and stores the single guest offset only when match count == 1.
 */
bool FindUniquePattern(const char *log_tag, const char *symbol_name,
                       const unsigned char *image, size_t size,
                       const RcRuntimeSegment *segments, uint64_t ns,
                       const char *pattern_str, uint64_t *out_offset,
                       bool executable_only = true);

/**
 * Scans a bounded [range_start, range_end) slice inside image for an AOB pattern
 * and succeeds only when it matches EXACTLY once inside that range.
 */
bool FindUniquePatternInRange(const char *log_tag, const char *symbol_name,
                              const unsigned char *image, size_t size,
                              uint64_t range_start, uint64_t range_end,
                              const char *pattern_str, uint64_t *out_offset);

/**
 * Decodes an x86-64 RIP-relative disp32 or CALL/JMP rel32 target from an instruction
 * at insn_offset, validating that the resolved target lies inside the mapped image
 * (and executable segment if must_be_executable is true).
 */
bool ResolveRel32Target(const char *log_tag, const char *symbol_name,
                        const unsigned char *image, size_t size,
                        const RcRuntimeSegment *segments, uint64_t ns,
                        uint64_t insn_offset, size_t disp_offset_in_insn, size_t insn_len,
                        uint64_t *out_target, bool must_be_executable);

/**
 * Checks whether [offset, offset + len) lies within a mapped segment
 * (and is executable if require_exec is true).
 */
bool IsOffsetMapped(const RcRuntimeSegment *segments, uint64_t ns,
                    uint64_t offset, uint64_t len, bool require_exec);

/**
 * Staged all-or-nothing inline hook installer.
 * Validate-all precedes mutate-any: no guest bytes or trampoline pointers are written
 * until every added hook passes prologue, range, non-overlap, and relay checks.
 */
class HookTransaction {
public:
    HookTransaction(const char *log_tag, unsigned char *image, size_t size,
                    void *tramp_buf, size_t tramp_cap);

    void Add(const char *name, uint64_t target_offset,
             const uint8_t *expected_prologue, size_t patch_len,
             void *hook_fn, void **orig_trampoline);

    bool Commit(size_t *out_tramp_used = nullptr);

private:
    struct Entry {
        const char    *name;
        uint64_t       target_offset;
        const uint8_t *expected_prologue;
        size_t         patch_len;
        void          *hook_fn;
        void         **orig_trampoline;
    };

    const char    *log_tag_;
    unsigned char *image_;
    size_t         size_;
    uint8_t       *tramp_buf_;
    size_t         tramp_cap_;
    bool           aborted_ = false;
    std::vector<Entry> entries_;
};

} // namespace rc::hook
#endif /* __cplusplus */

#endif /* RC_RUNTIME_HOOK_H */
