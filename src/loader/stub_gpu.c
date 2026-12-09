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
    if (dx) {
        *dx = 0;
    }
    if (dy) {
        *dy = 0;
    }
    if (up) {
        *up = 0;
    }
    if (down) {
        *down = 0;
    }
}
int bbgpu_mouse_captured(void) { return 0; }
void bbgpu_mouse_look_enable(int enabled) { (void)enabled; }
void bbgpu_patch_image(unsigned char *image, uint64_t size) {
    (void)image; (void)size;
}
unsigned bbgpu_symbol_count(void) { return 0; }
void bbgpu_wait_idle(void) {}

void rcgpu_register_kernel(void) {}
int rcgpu_init(const void *config) { (void)config; return 0; }
uintptr_t rcgpu_resolve(const char *scoped_nid) { (void)scoped_nid; return 0; }
int rcgpu_handle_fault(void *ucontext, void *address) {
    (void)ucontext; (void)address; return 0;
}
void rcgpu_dump_guest_writes(void *ucontext) { (void)ucontext; }
int rcgpu_text_input_begin(const char *a, const char *b) {
    (void)a; (void)b; return 1;
}
int rcgpu_text_input_poll(char *out, uint64_t size) {
    (void)out; (void)size; return 2;
}
int rcgpu_overlay_captures_input(void) { return 0; }
void rcgpu_mouse_take(double *dx, double *dy, int *up, int *down) {
    if (dx) *dx = 0;
    if (dy) *dy = 0;
    if (up) *up = 0;
    if (down) *down = 0;
}
int rcgpu_mouse_captured(void) { return 0; }
void rcgpu_mouse_look_enable(int enabled) { (void)enabled; }
void rcgpu_patch_image(unsigned char *image, uint64_t size) {
    (void)image; (void)size;
}
unsigned rcgpu_symbol_count(void) { return 0; }
void rcgpu_drain_stream_copies(void) {}
void rcgpu_wait_idle(void) {}
void rcgpu_disable_async_linear_readbacks(void) {}
void rcgpu_trophy_unlock(int trophy_id) { (void)trophy_id; }
