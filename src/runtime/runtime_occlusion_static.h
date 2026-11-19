#pragma once
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void runtime_occlusion_static_init(void);
void runtime_occlusion_static_install(unsigned char* image, size_t size, void* tramp_buf, size_t tramp_cap);
int runtime_texture_is_isolated_occlusion(uintptr_t addr);
uint32_t runtime_texture_get_isolated_occlusion_size(uintptr_t addr);

#ifdef __cplusplus
}
#endif
