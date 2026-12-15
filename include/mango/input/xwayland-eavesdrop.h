#ifndef __INPUT_XWAYLAND_EAVESDROP_H__
#define __INPUT_XWAYLAND_EAVESDROP_H__ 1

#include <stdint.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_pointer.h>
#include <xkbcommon/xkbcommon.h>

/*
 * Like KWin's "Legacy X11 app support": copy some input to Xwayland while a
 * Wayland window has focus, so X11 apps' global hotkeys (push-to-talk, OBS)
 * still fire. config.xwayland_eavesdrop: 0 off, 1 non-character keys
 * (F-keys, modifiers, media keys...), 2 also any key with Ctrl/Alt/Super
 * held, 3 all keys. config.xwayland_eavesdrop_mouse: extra mouse buttons.
 * Never while the session is locked.
 */
void xwayland_eavesdrop_init(void);
void xwayland_eavesdrop_finish(void);
void xwayland_eavesdrop_key(struct wlr_keyboard_key_event *event,
							const xkb_keysym_t *syms, int32_t nsyms,
							uint32_t mods);
void xwayland_eavesdrop_modifiers(const struct wlr_keyboard_modifiers *mods);
void xwayland_eavesdrop_button(struct wlr_pointer_button_event *event);

#endif
