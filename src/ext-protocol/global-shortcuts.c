#include "mango/ext-protocol/global-shortcuts.h"
#include "hyprland-global-shortcuts-v1-protocol.h"
#include "mango/common/log.h"
#include "mango/common/server.h"
#include "mango/dispatch/bind.h"
#include <cjson/cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wayland-server-core.h>
#include <wlr/util/log.h>

struct global_shortcut {
	struct wl_list link;
	struct wl_resource *resource;
	char *id, *app_id, *description, *trigger_description;
	bool pressed;
	uint32_t keycode; /* key whose release ends the press; 0 = none */
};

static struct wl_list shortcuts; /* global_shortcut.link */
static uint32_t key_context; /* keycode of the press whose bindings run */
static struct wl_global *manager_global;

static void send_event(struct global_shortcut *s, bool pressed) {
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	uint64_t sec = (uint64_t)now.tv_sec;
	if (pressed)
		hyprland_global_shortcut_v1_send_pressed(s->resource, sec >> 32,
												 sec & 0xffffffff, now.tv_nsec);
	else
		hyprland_global_shortcut_v1_send_released(
			s->resource, sec >> 32, sec & 0xffffffff, now.tv_nsec);
	s->pressed = pressed;
}

static void shortcut_handle_destroy(struct wl_client *client,
									struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct hyprland_global_shortcut_v1_interface shortcut_impl = {
	.destroy = shortcut_handle_destroy,
};

static void shortcut_resource_destroy(struct wl_resource *resource) {
	struct global_shortcut *s = wl_resource_get_user_data(resource);
	if (!s)
		return;
	wlr_log(WLR_INFO, "global shortcut gone: %s:%s", s->app_id, s->id);
	wl_list_remove(&s->link);
	free(s->id);
	free(s->app_id);
	free(s->description);
	free(s->trigger_description);
	free(s);
}

static void manager_handle_register(struct wl_client *client,
									struct wl_resource *manager, uint32_t id,
									const char *shortcut_id, const char *app_id,
									const char *description,
									const char *trigger_description) {
	struct global_shortcut *s;
	wl_list_for_each(s, &shortcuts, link) {
		if (strcmp(s->id, shortcut_id) == 0 && strcmp(s->app_id, app_id) == 0) {
			wl_resource_post_error(
				manager, HYPRLAND_GLOBAL_SHORTCUTS_MANAGER_V1_ERROR_ALREADY_TAKEN,
				"%s:%s is already registered", app_id, shortcut_id);
			return;
		}
	}
	s = calloc(1, sizeof(*s));
	if (!s) {
		wl_client_post_no_memory(client);
		return;
	}
	s->resource = wl_resource_create(client, &hyprland_global_shortcut_v1_interface,
									 wl_resource_get_version(manager), id);
	if (!s->resource) {
		free(s);
		wl_client_post_no_memory(client);
		return;
	}
	s->id = strdup(shortcut_id);
	s->app_id = strdup(app_id);
	s->description = strdup(description ? description : "");
	s->trigger_description =
		strdup(trigger_description ? trigger_description : "");
	wl_resource_set_implementation(s->resource, &shortcut_impl, s,
								   shortcut_resource_destroy);
	wl_list_insert(shortcuts.prev, &s->link);
	wlr_log(WLR_INFO, "global shortcut registered: %s:%s (%s)", s->app_id,
			s->id, s->description);
}

static void manager_handle_destroy(struct wl_client *client,
								   struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct hyprland_global_shortcuts_manager_v1_interface manager_impl =
	{
		.register_shortcut = manager_handle_register,
		.destroy = manager_handle_destroy,
};

static void manager_bind(struct wl_client *client, void *data, uint32_t version,
						 uint32_t id) {
	struct wl_resource *resource = wl_resource_create(
		client, &hyprland_global_shortcuts_manager_v1_interface, version, id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &manager_impl, NULL, NULL);
}

/* Dispatcher: global,<app_id>:<id>. The app_id may contain ':' (rare), so
 * split on the last one. */
int32_t global_shortcut_trigger(const Arg *arg) {
	if (!arg->v || !manager_global)
		return 0;
	const char *sep = strrchr(arg->v, ':');
	if (!sep)
		return 0;
	size_t app_len = (size_t)(sep - arg->v);
	const char *sid = sep + 1;
	bool found = false;
	struct global_shortcut *s;
	wl_list_for_each(s, &shortcuts, link) {
		if (strlen(s->app_id) != app_len ||
			strncmp(s->app_id, arg->v, app_len) != 0 || strcmp(s->id, sid) != 0)
			continue;
		found = true;
		if (s->pressed)
			continue; /* key repeat */
		send_event(s, true);
		/* Mouse bindings and IPC have no key release to wait for. */
		s->keycode = key_context;
		if (!s->keycode)
			send_event(s, false);
	}
	if (!found)
		wlr_log(WLR_INFO, "global shortcut %s is not registered", arg->v);
	return 0;
}

void global_shortcuts_set_key_context(uint32_t keycode) {
	key_context = keycode;
}

void global_shortcuts_key_released(uint32_t keycode) {
	if (!manager_global)
		return;
	struct global_shortcut *s;
	wl_list_for_each(s, &shortcuts, link) {
		if (s->pressed && s->keycode == keycode) {
			send_event(s, false);
			s->keycode = 0;
		}
	}
}

cJSON *global_shortcuts_json(void) {
	cJSON *arr = cJSON_CreateArray();
	if (!manager_global)
		return arr;
	struct global_shortcut *s;
	wl_list_for_each(s, &shortcuts, link) {
		cJSON *o = cJSON_CreateObject();
		size_t n = strlen(s->app_id) + strlen(s->id) + 2;
		char *name = malloc(n);
		if (name) {
			snprintf(name, n, "%s:%s", s->app_id, s->id);
			cJSON_AddStringToObject(o, "name", name);
			free(name);
		}
		cJSON_AddStringToObject(o, "app_id", s->app_id);
		cJSON_AddStringToObject(o, "id", s->id);
		cJSON_AddStringToObject(o, "description", s->description);
		cJSON_AddStringToObject(o, "trigger_description",
								s->trigger_description);
		cJSON_AddBoolToObject(o, "pressed", s->pressed);
		cJSON_AddItemToArray(arr, o);
	}
	return arr;
}

void global_shortcuts_init(void) {
	wl_list_init(&shortcuts);
	manager_global = wl_global_create(
		server.display, &hyprland_global_shortcuts_manager_v1_interface, 1,
		NULL, manager_bind);
}

void global_shortcuts_finish(void) {
	if (manager_global) {
		wl_global_destroy(manager_global);
		manager_global = NULL;
	}
}
