#ifndef RC_RUNTIME_EXIT_MENU_H
#define RC_RUNTIME_EXIT_MENU_H

#include "runtime_hook.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Installs Scaleform UI Exit-to-Desktop hooks (enabled by default; set RC_EXIT_MENU=0 to disable).
 * Resolves all target functions and helpers dynamically via unique AOB signatures and
 * stages hooks transactionally; if any signature fails, leaves guest code untouched.
 * Must be called before guest code segments are protected read-only/RX.
 */
void runtime_exit_menu_install(unsigned char *image, size_t size,
                               const RcRuntimeSegment *segments, uint64_t ns,
                               void *tramp_buf, size_t tramp_cap);

#ifdef __cplusplus
}
#endif

#endif /* RC_RUNTIME_EXIT_MENU_H */
