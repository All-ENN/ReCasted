// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum RcRedZoneMode {
    RC_REDZONE_OFF = 0,
    RC_REDZONE_FRAME = 1,  /* Frame-level transform + hardened per-instruction fallback */
    RC_REDZONE_LEGACY = 2, /* Per-instruction trampolines only */
} RcRedZoneMode;

/**
 * Ahead-Of-Time Windows System V AMD64 Red Zone static patcher.
 * Scans the executable segment of the guest image, analyzes Red Zone liveness
 * via DWARF EH frame function tables and Zydis disassembler, and protects
 * Red Zone accesses using the requested strategy.
 *
 * @param image           Pointer to the mapped guest image.
 * @param image_size      Total size of the mapped image in bytes.
 * @param text_vaddr      Virtual address offset of the executable .text segment.
 * @param text_size       Size of the executable .text segment in bytes.
 * @param tramp_buf       Pointer to executable memory reserved for trampolines.
 * @param tramp_cap       Capacity of the trampoline buffer in bytes.
 * @param mode            Protection strategy (RC_REDZONE_FRAME or RC_REDZONE_LEGACY).
 * @return true on success, false if patching failed.
 */
bool aot_patch_redzone_mode(unsigned char *image, size_t image_size,
                            uint64_t text_vaddr, uint64_t text_size,
                            unsigned char *tramp_buf, size_t tramp_cap,
                            RcRedZoneMode mode);

bool aot_patch_redzone(unsigned char *image, size_t image_size,
                       uint64_t text_vaddr, uint64_t text_size,
                       unsigned char *tramp_buf, size_t tramp_cap);

#ifdef __cplusplus
}
#endif
