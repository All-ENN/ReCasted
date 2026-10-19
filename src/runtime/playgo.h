#pragma once

// RESEARCH tier, resolved: PlayGo with REAL fully-installed semantics.
// The dump holds every chunk locally, so progress == total always and
// ETA == 0. Chunk ids are validated against playgo-chunk.dat (u16 count
// at offset 10; Ratchet: 71, scenario 0). No init/open lifecycle: Ratchet
// imports neither, so the module is stateless and accepts any handle.
// Totals are 1/1 by design (gates check progress >= total; exact per-chunk
// sizes would need the full .dat entry layout — cosmetic only).

#include <stdint.h>

#ifndef ABI
#define ABI __attribute__((sysv_abi))
#endif

namespace rcps4::runtime {

struct PlayGoProgress {
    uint64_t progress_size;
    uint64_t total_size;
};

int32_t ABI playgo_close(uint32_t handle);
int32_t ABI playgo_get_eta(uint32_t handle, const uint16_t* ids, uint32_t n,
                           int64_t* eta);
int32_t ABI playgo_get_progress(uint32_t handle, const uint16_t* ids, uint32_t n,
                                PlayGoProgress* out);
int32_t ABI playgo_prefetch(uint32_t handle, const uint16_t* ids, uint32_t n,
                            int8_t locus);
int32_t ABI playgo_terminate();

} // namespace rcps4::runtime
