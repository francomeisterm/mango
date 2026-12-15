#ifndef __EXT_PROTOCOL_GLOBAL_SHORTCUTS_H__
#define __EXT_PROTOCOL_GLOBAL_SHORTCUTS_H__ 1

#include <stdint.h>

/*
 * hyprland-global-shortcuts-v1, the compositor side of the
 * org.freedesktop.portal.GlobalShortcuts backend in
 * xdg-desktop-portal-hyprland (KWin does the same through KGlobalAccel).
 * Apps register shortcuts through the portal; bind a key to one with
 *   bind=SUPER,F9,global,<app_id>:<id>
 * Pressed on the key press, released on its release (immediately for mouse
 * bindings and IPC). `mmsg get global-shortcuts` lists them.
 */
struct cJSON;

void global_shortcuts_init(void);
void global_shortcuts_finish(void);
/* The keycode whose press is running bindings now (0 after). */
void global_shortcuts_set_key_context(uint32_t keycode);
/* Call for every key release, before bindings are matched. */
void global_shortcuts_key_released(uint32_t keycode);
struct cJSON *global_shortcuts_json(void);

#endif
