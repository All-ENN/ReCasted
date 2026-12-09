#ifndef RCGPU_H
#define RCGPU_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *title;          /* window title */
    const char *serial;         /* CUSA id, names the pipeline cache */
    const char *user_dir;       /* pipeline cache/logs directory */
    uint32_t sdk_version;       /* from the eboot's procparam */
    uint32_t psf_attributes;    /* param.sfo ATTRIBUTE */
    int32_t width, height;      /* initial window size */
} RcGpuConfig;

typedef RcGpuConfig BbGpuConfig;

/* Registers kernel event queues (needed with or without graphics). */
void rcgpu_register_kernel(void);
/* Creates window, Vulkan device, presenter and GPU command processor. */
int rcgpu_init(const RcGpuConfig *config);
/* Function for an imported NID ("NID#lib#mod"), or 0 when the GPU library does not provide it. */
uintptr_t rcgpu_resolve(const char *scoped_nid);
/* Called first by the loader's SIGSEGV handler: 1 when a GPU page-tracking fault was handled. */
int rcgpu_handle_fault(void *ucontext, void *address);
/* Prints the logged GPU-side writes to guest memory near the fault. */
void rcgpu_dump_guest_writes(void *ucontext);
/* Keyboard text entry through the game window (IME dialog). */
int rcgpu_text_input_begin(const char *initial_utf8, const char *prompt_utf8);
int rcgpu_text_input_poll(char *out_utf8, uint64_t size);
/* 1 while the overlay captures input: the game's pad input is held neutral. */
int rcgpu_overlay_captures_input(void);
/* Mouse look (runtime_pad.c). */
void rcgpu_mouse_take(double *dx, double *dy, int *wheel_up, int *wheel_down);
int rcgpu_mouse_captured(void);
void rcgpu_mouse_look_enable(int enabled);
/* Patches the loaded image before the game runs (image still writable). */
void rcgpu_patch_image(unsigned char *image, uint64_t size);
/* Number of symbols registered by the vendored libraries (diagnostics). */
unsigned rcgpu_symbol_count(void);

/* Waits for all queued GPU commands and submits to complete and drains Vulkan execution. */
void rcgpu_wait_idle(void);

/* Switches linear texture readbacks to synchronous mode (fallback when Hi-Z occlusion isolation fails). */
void rcgpu_disable_async_linear_readbacks(void);

/* Triggers in-game trophy toast overlay notification. */
void rcgpu_trophy_unlock(int trophy_id);

/* Backward compatibility aliases */
void bbgpu_wait_idle(void);
void bbgpu_register_kernel(void);
int bbgpu_init(const BbGpuConfig *config);
uintptr_t bbgpu_resolve(const char *scoped_nid);
int bbgpu_handle_fault(void *ucontext, void *address);
void bbgpu_dump_guest_writes(void *ucontext);
int bbgpu_text_input_begin(const char *initial_utf8, const char *prompt_utf8);
int bbgpu_text_input_poll(char *out_utf8, uint64_t size);
int bbgpu_overlay_captures_input(void);
void bbgpu_mouse_take(double *dx, double *dy, int *wheel_up, int *wheel_down);
int bbgpu_mouse_captured(void);
void bbgpu_mouse_look_enable(int enabled);
void bbgpu_patch_image(unsigned char *image, uint64_t size);
unsigned bbgpu_symbol_count(void);

#ifdef __cplusplus
}
#endif

#endif /* RCGPU_H */
