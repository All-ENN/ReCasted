#pragma once

// Loader-facing resolver: the single HLE entry the probe calls per import.
// Order: rcps4 delta -> stock bbport (translated key) -> bbgpu (key as-is).
// Returns 0 when nothing knows the import (the loader installs its trap).
// C linkage so the C loader TU links without C++ headers.

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

uintptr_t rcps4_loader_resolve(const char* name, int is_data);
unsigned char* rcps4_get_guest_image(void);

#ifdef __cplusplus
}
#endif
