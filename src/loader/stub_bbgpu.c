/* CPU-only experiment stub for the GPU library (gpu/ is unbuilt here:
 * no glslang/submodules on this host). Same C ABI as gpu/bbgpu.h.
 * Resolve answers nothing (the HLE chain falls through to traps);
 * faults/patches are no-ops. Text input and mouse report "no window". */
#include <stdint.h>

void bbgpu_register_kernel(void) {}
int bbgpu_init(const void *config) { (void)config; return 0; }
uintptr_t bbgpu_resolve(const char *scoped_nid) { (void)scoped_nid; return 0; }
int bbgpu_handle_fault(void *ucontext, void *address) {
    (void)ucontext; (void)address; return 0;
}
void bbgpu_dump_guest_writes(void *ucontext) { (void)ucontext; }
int bbgpu_text_input_begin(const char *a, const char *b) {
    (void)a; (void)b; return 1;
}
int bbgpu_text_input_poll(char *out, uint64_t size) {
    (void)out; (void)size; return 2;
}
int bbgpu_overlay_captures_input(void) { return 0; }
void bbgpu_mouse_take(double *dx, double *dy, int *up, int *down) {
    if (dx) *dx = 0; if (dy) *dy = 0; if (up) *up = 0; if (down) *down = 0;
}
int bbgpu_mouse_captured(void) { return 0; }
void bbgpu_mouse_look_enable(int enabled) { (void)enabled; }
void bbgpu_patch_image(unsigned char *image, uint64_t size) {
    (void)image; (void)size;
}
unsigned bbgpu_symbol_count(void) { return 0; }

/* Excluded TU: runtime_ajm.c (third_party/LibAtrac9 submodule missing here).
 * Audio-decoder imports fall through to unresolved traps until then. */
#include <stdint.h>
uintptr_t runtime_ajm_resolve(const char *name) { (void)name; return 0; }
void runtime_ajm_report(void) {}
