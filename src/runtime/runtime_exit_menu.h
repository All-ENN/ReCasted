#ifndef RC_RUNTIME_EXIT_MENU_H
#define RC_RUNTIME_EXIT_MENU_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Installs experimental Scaleform UI Exit-to-Desktop hooks when RC_EXIT_MENU=1 is set.
 * Patches lobby/Main.gfx and pause/PauseMain.gfx DoABC AS3 bytecode in memory on load
 * and handles the "rcExitToDesktop" ExternalInterface callback without touching game files.
 * Must be called before guest code segments are protected read-only/RX.
 */
void runtime_exit_menu_install(unsigned char *image, size_t size, void *tramp_buf, size_t tramp_cap);

#ifdef __cplusplus
}
#endif

#endif /* RC_RUNTIME_EXIT_MENU_H */
