#ifndef RC_RUNTIME_HOST_GLYPHS_H
#define RC_RUNTIME_HOST_GLYPHS_H

#include <stddef.h>
#include <stdint.h>
#include "runtime_hook.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Installs the in-memory virtual TOC redirection hook for host button glyphs
 * when RC_GLYPHS is set ("xbox" / "1" or "kbm" / "kb" / "keyboard" / "pc").
 * Leaves game archives on disk completely untouched.
 */
void runtime_host_glyphs_install(unsigned char *image, size_t size,
                                 const RcRuntimeSegment *segments, uint64_t ns,
                                 void *tramp_buf, size_t tramp_cap);

#ifdef __cplusplus
}
#endif

#endif // RC_RUNTIME_HOST_GLYPHS_H
