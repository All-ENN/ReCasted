#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint64_t address;
    uint64_t size;
    uint64_t flags;
} LoaderSegment;

/**
 * Applies active TOML patches from patches_dir (or active.txt therein).
 *
 * @param patches_dir Path to the patches directory (e.g. "patches") or active.txt file.
 * @param image Base pointer of mapped game executable.
 * @param size Total image size in bytes.
 * @param segments Array of loaded segments (from probe.c).
 * @param ns Number of segments.
 * @return Number of patch rules successfully applied, or -1 on error.
 */
int apply_toml_patches(const char* patches_dir,
                       unsigned char* image,
                       size_t size,
                       const LoaderSegment* segments,
                       uint64_t ns);

#ifdef __cplusplus
}
#endif
