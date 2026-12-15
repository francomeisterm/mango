#include "mango/input/xwayland-eavesdrop.h"
#include "mango/common/server.h"
#include "mango/config/parse.h"
#include <linux/input-event-codes.h>
#include <string.h>
#include <wayland-server-protocol.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_seat.h>

#ifdef XWAYLAND
#include <wlr/xwayland/server.h>
#include <wlr/xwayland/xwayland.h>

#define EAVESDROP_MAX_KEYS 32

static struct {
	uint32_t pressed[EAVESDROP_MAX_KEYS];
	int32_t npressed;
	struct wlr_keyboard_modifiers sent_mods;
	bool sent_mods_valid;
	struct wl_listener focus_change;
	bool initialized;
} eav;

static struct wl_client *xwayland_wl_client(void) {
	if (!server.xwayland || !server.xwayland->server)
		return NULL;
	return server.xwayland->server->client;
}

/* The Xwayland seat client, if eavesdropping applies right now. */
static struct wlr_seat_client *eavesdrop_target(void) {
	if (server.session_locked)
		return NULL;
	struct wl_client *xcl = xwayland_wl_client();
	if (!xcl)
		return NULL;
	struct wlr_seat_client *focused = server.seat->keyboard_state.focused_client;
	if (focused && focused->client == xcl)
		return NULL; /* Xwayland has focus: it gets the keys anyway */
	return wlr_seat_client_for_wl_client(server.seat, xcl);
}

static bool is_ime_keysym(xkb_keysym_t sym) {
	switch (sym) {
	case XKB_KEY_Multi_key:
	case XKB_KEY_Codeinput:
	case XKB_KEY_SingleCandidate:
	case XKB_KEY_MultipleCandidate:
	case XKB_KEY_PreviousCandidate:
	case XKB_KEY_Mode_switch:
		return true;
	}
	/* Kanji .. Eisu_toggle (Japanese) and the Hangul block. */
	return (sym >= XKB_KEY_Kanji && sym <= XKB_KEY_Eisu_toggle) ||
		   (sym >= XKB_KEY_Hangul && sym <= XKB_KEY_Hangul_Special);
}

/* Keys that type text (KWin: Qt keys below Key_Escape). */
static bool is_character_keysym(xkb_keysym_t sym) {
	uint32_t cp = xkb_keysym_to_utf32(sym);
	return cp >= 0x20 && cp != 0x7f;
}

static bool key_wanted(const xkb_keysym_t *syms, int32_t nsyms, uint32_t mods) {
	if (config.xwayland_eavesdrop >= 3)
		return true;
	xkb_keysym_t sym = nsyms > 0 ? syms[0] : XKB_KEY_NoSymbol;
	bool special = sym != XKB_KEY_NoSymbol && !is_character_keysym(sym) &&
				   !is_ime_keysym(sym);
	if (special)
		return true;
	return config.xwayland_eavesdrop >= 2 &&
		   (mods & (WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT | WLR_MODIFIER_LOGO));
}

static int32_t pressed_index(uint32_t keycode) {
	for (int32_t i = 0; i < eav.npressed; i++)
		if (eav.pressed[i] == keycode)
			return i;
	return -1;
}

static void send_key(struct wlr_seat_client *sc, uint32_t time, uint32_t key,
					 uint32_t state) {
	uint32_t serial = wlr_seat_client_next_serial(sc);
	struct wl_resource *res;
	wl_resource_for_each(res, &sc->keyboards) {
		if (wl_resource_get_user_data(res) == NULL)
			continue; /* inert */
		wl_keyboard_send_key(res, serial, time, key, state);
	}
}

static void send_modifiers(struct wlr_seat_client *sc,
						   const struct wlr_keyboard_modifiers *m) {
	uint32_t serial = wlr_seat_client_next_serial(sc);
	struct wl_resource *res;
	wl_resource_for_each(res, &sc->keyboards) {
		if (wl_resource_get_user_data(res) == NULL)
			continue;
		wl_keyboard_send_modifiers(res, serial, m->depressed, m->latched,
								   m->locked, m->group);
	}
	eav.sent_mods = *m;
	eav.sent_mods_valid = true;
}

void xwayland_eavesdrop_key(struct wlr_keyboard_key_event *event,
							const xkb_keysym_t *syms, int32_t nsyms,
							uint32_t mods) {
	if (config.xwayland_eavesdrop <= 0 && eav.npressed == 0)
		return;
	struct wlr_seat_client *sc = eavesdrop_target();
	if (!sc)
		return;

	int32_t idx = pressed_index(event->keycode);
	if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
		if (idx >= 0 || config.xwayland_eavesdrop <= 0 ||
			!key_wanted(syms, nsyms, mods) ||
			eav.npressed >= EAVESDROP_MAX_KEYS)
			return;
		eav.pressed[eav.npressed++] = event->keycode;
	} else {
		/* Only release what was sent: an active keystroke always ends. */
		if (idx < 0)
			return;
		eav.pressed[idx] = eav.pressed[--eav.npressed];
	}
	send_key(sc, event->time_msec, event->keycode, event->state);
}

void xwayland_eavesdrop_modifiers(const struct wlr_keyboard_modifiers *mods) {
	if (config.xwayland_eavesdrop <= 0)
		return;
	struct wlr_seat_client *sc = eavesdrop_target();
	if (!sc)
		return;
	if (eav.sent_mods_valid &&
		memcmp(&eav.sent_mods, mods, sizeof(*mods)) == 0)
		return;
	send_modifiers(sc, mods);
}

void xwayland_eavesdrop_button(struct wlr_pointer_button_event *event) {
	if (!config.xwayland_eavesdrop_mouse)
		return;
	if (event->button == BTN_LEFT || event->button == BTN_RIGHT ||
		event->button == BTN_MIDDLE)
		return;
	if (server.session_locked)
		return;
	struct wl_client *xcl = xwayland_wl_client();
	if (!xcl)
		return;
	struct wlr_seat_client *focused = server.seat->pointer_state.focused_client;
	if (focused && focused->client == xcl)
		return;
	struct wlr_seat_client *sc = wlr_seat_client_for_wl_client(server.seat, xcl);
	if (!sc)
		return;
	uint32_t serial = wlr_seat_client_next_serial(sc);
	uint32_t state = event->state == WL_POINTER_BUTTON_STATE_PRESSED
						 ? WL_POINTER_BUTTON_STATE_PRESSED
						 : WL_POINTER_BUTTON_STATE_RELEASED;
	struct wl_resource *res;
	wl_resource_for_each(res, &sc->pointers) {
		if (wl_resource_get_user_data(res) == NULL)
			continue;
		wl_pointer_send_button(res, serial, event->time_msec, event->button,
							   state);
		if (wl_resource_get_version(res) >= WL_POINTER_FRAME_SINCE_VERSION)
			wl_pointer_send_frame(res);
	}
}

static void handle_focus_change(struct wl_listener *listener, void *data) {
	struct wlr_seat_keyboard_focus_change_event *event = data;
	struct wl_client *xcl = xwayland_wl_client();
	if (!xcl || !event->new_surface ||
		wl_resource_get_client(event->new_surface->resource) != xcl)
		return;
	/* Xwayland gets the real pressed keys and modifiers with enter, which
	 * resyncs its state; forget what was eavesdropped. */
	eav.npressed = 0;
	eav.sent_mods_valid = false;
}

void xwayland_eavesdrop_init(void) {
	if (eav.initialized)
		return;
	eav.focus_change.notify = handle_focus_change;
	wl_signal_add(&server.seat->keyboard_state.events.focus_change,
				  &eav.focus_change);
	eav.initialized = true;
}

void xwayland_eavesdrop_finish(void) {
	if (!eav.initialized)
		return;
	wl_list_remove(&eav.focus_change.link);
	eav.initialized = false;
}

#else

void xwayland_eavesdrop_init(void) {}
void xwayland_eavesdrop_finish(void) {}
void xwayland_eavesdrop_key(struct wlr_keyboard_key_event *event,
							const xkb_keysym_t *syms, int32_t nsyms,
							uint32_t mods) {}
void xwayland_eavesdrop_modifiers(const struct wlr_keyboard_modifiers *mods) {}
void xwayland_eavesdrop_button(struct wlr_pointer_button_event *event) {}

#endif
