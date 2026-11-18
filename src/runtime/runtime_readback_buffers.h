#pragma once
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void runtime_readback_buffers_init(void);
void runtime_readback_buffers_install(unsigned char* image, size_t size, void* tramp_buf, size_t tramp_cap);
int runtime_readback_is_isolated(uintptr_t addr);
uint32_t runtime_readback_get_isolated_size(uintptr_t addr);

#ifdef __cplusplus
}
#endif
