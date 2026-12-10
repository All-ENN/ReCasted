#ifndef RC_RUNTIME_MOUSE_CAMERA_H
#define RC_RUNTIME_MOUSE_CAMERA_H

#include "runtime_hook.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Installs AOT inline hooks on Luna Engine's third-person and first-person
 * camera angle integrators when RC_MOUSE_RAW=1 is set.
 * Resolves all 7 hooks via unique AOB signatures transactionally before patching.
 * Must be called before guest code segments are protected read-only/RX.
 */
void runtime_mouse_camera_install(unsigned char *image, size_t size,
                                  const RcRuntimeSegment *segments, uint64_t ns,
                                  void *tramp_buf, size_t tramp_cap);

/**
 * Feeds raw relative mouse deltas (pixels) and pad look state sampled on the
 * pad/window thread into the direct 1:1 camera accumulator.
 */
void runtime_mouse_camera_feed(double dx, double dy, float sensitivity, int invert_y,
                               int pad_look_active, uint64_t now_us);

/**
 * Clears any pending unconsumed raw mouse deltas (e.g. when focus is lost or
 * an overlay menu captures input).
 */
void runtime_mouse_camera_reset(void);

/**
 * Returns 1 if RC_MOUSE_RAW hooks are enabled/installed and a direct camera
 * hook has ticked within the recent active window (500 ms), 0 otherwise
 * (allowing stick emulation fallback in rail-shooter spaceship or menu scenes).
 */
int runtime_mouse_camera_is_active(uint64_t now_us);

#ifdef __cplusplus
}
#endif

#endif /* RC_RUNTIME_MOUSE_CAMERA_H */
