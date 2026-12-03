#include "mango/workspace_overview/client_effects.h"
#include "mango/animation/client.h"
#include "mango/common/util.h"
#include "mango/config/parse.h"
#include "mango/manage/client.h"
#include <math.h>
#include <stdlib.h>
#include <wlr/types/wlr_scene.h>

/*
 * Effects of a live client projection in the workspace overview, built from
 * the vendored wlroots scene (the same primitives as the real windows):
 *
 *   clip      tree clipped (output_box) to the preview cell / monitor, so the
 *             shadow and the border never paint outside their workspace
 *   shadow    sibling of the decoration; wlroots cuts the window out of it
 *   border    decoration: rounded border band, also gives the shadow its
 *             corner radius
 *
 * Rounded corners and blur are flags on the projected surface buffers
 * (wsov_live_effects_apply_surface). All sizes are scaled to the preview.
 */
struct wsov_live_effects {
	Client *client;
	struct wlr_scene_tree *clip;
	struct wlr_scene_decoration *border;
	struct wlr_scene_shadow *shadow;
};

static bool wsov_client_has_shadow(const Client *client) {
	if (!client || client->no_shadow || client->isfullscreen)
		return false;
	return config.shadows &&
		   (!config.shadow_only_floating || client->isfloating);
}

static double wsov_scaled_radius(Client *client, double scale) {
	if (!client || !isfinite(scale) || scale <= 0.0)
		return 0.0;
	return (double)lround(client_corner_radius(client) * scale);
}

struct wsov_live_effects *
wsov_live_effects_create(struct wlr_scene_tree *parent, struct Client *client) {
	if (!parent || !client)
		return NULL;

	struct wsov_live_effects *effects = calloc(1, sizeof(*effects));
	if (!effects)
		return NULL;
	effects->client = client;

	effects->clip = wlr_scene_tree_create(parent);
	if (!effects->clip)
		goto fail;
	/* Below the projected surfaces, which are added to parent later. */
	wlr_scene_node_lower_to_bottom(&effects->clip->node);
	wlr_scene_node_set_enabled(&effects->clip->node, false);

	effects->border = wlr_scene_decoration_create(effects->clip, client, 0, 0);
	if (!effects->border)
		goto fail;
	effects->shadow = wlr_scene_shadow_create(effects->clip, effects->border);
	if (!effects->shadow)
		goto fail;
	wlr_scene_node_lower_to_bottom(&effects->shadow->node);
	wlr_scene_node_set_enabled(&effects->shadow->node, false);
	return effects;

fail:
	wsov_live_effects_destroy(effects);
	return NULL;
}

bool wsov_live_effects_has_border(struct wsov_live_effects *effects) {
	return effects && effects->border;
}

void wsov_live_effects_apply_surface(struct wsov_live_effects *effects,
									 struct wlr_scene_buffer *buffer,
									 double scale) {
	if (!effects || !buffer)
		return;
	Client *client = effects->client;
	float radius = (float)wsov_scaled_radius(client, scale);
	wlr_scene_buffer_set_radius(buffer, radius, radius);

	/* Blur behind the translucent part of the main surface, like the real
	 * window (see client_apply_surface_effects). */
	struct wlr_scene_surface *scene_surface =
		wlr_scene_surface_try_from_buffer(buffer);
	bool main_surface =
		scene_surface && scene_surface->surface == client_surface(client);
	wlr_scene_buffer_set_blur(buffer, main_surface && config.blur &&
										  !client->no_blur);
}

void wsov_live_effects_update(struct wsov_live_effects *effects,
							  const struct wlr_box *window_box,
							  const struct wlr_box *monitor_clip,
							  double scale) {
	if (!effects)
		return;
	if (!window_box || !monitor_clip || window_box->width <= 0 ||
		window_box->height <= 0 || monitor_clip->width <= 0 ||
		monitor_clip->height <= 0 || !isfinite(scale) || scale <= 0.0) {
		wlr_scene_node_set_enabled(&effects->clip->node, false);
		return;
	}

	Client *client = effects->client;

	/* monitor_clip is in the parent's coordinates; output_box is in layout
	 * coordinates. */
	double lx = 0, ly = 0;
	wlr_scene_node_coords(&effects->clip->node, &lx, &ly);
	struct wlr_box clip = {
		.x = monitor_clip->x + (int)lround(lx),
		.y = monitor_clip->y + (int)lround(ly),
		.width = monitor_clip->width,
		.height = monitor_clip->height,
	};
	wlr_scene_node_info_set_output_box(&effects->clip->node, &clip);

	double radius = wsov_scaled_radius(client, scale);

	/* Border. The decoration stays enabled without a border: the shadow
	 * takes its box and radius from it. */
	int32_t bw = client->bw > 0
					 ? MANGO_MAX(1, (int32_t)lround(client->bw * scale))
					 : 0;
	if (bw > window_box->width / 2)
		bw = window_box->width / 2;
	if (bw > window_box->height / 2)
		bw = window_box->height / 2;
	wlr_scene_node_set_position(&effects->border->node, window_box->x,
								window_box->y);
	wlr_scene_decoration_set_size(effects->border, window_box->width,
								  window_box->height);
	wlr_scene_decoration_set_border_enable(effects->border, bw > 0);
	wlr_scene_decoration_set_border_width(effects->border, bw);
	wlr_scene_decoration_set_border_radius(effects->border, radius);
	float color[4];
	color_premultiply(get_border_color(client), 1.0f, color);
	wlr_scene_decoration_set_border_color(effects->border, color, color, color,
										  color);

	/* Shadow. */
	if (wsov_client_has_shadow(client)) {
		double size = config.shadows_size * scale;
		double offset[2] = {config.shadows_position_x * scale,
							config.shadows_position_y * scale};
		float shadow_color[4];
		color_premultiply(config.shadowscolor, 1.0f, shadow_color);
		wlr_scene_node_set_position(&effects->shadow->node,
									window_box->x + offset[0] - size,
									window_box->y + offset[1] - size);
		wlr_scene_shadow_set_properties(
			effects->shadow, window_box->width + 2.0 * size,
			window_box->height + 2.0 * size, true, false, size,
			config.shadows_blur * scale, offset, shadow_color);
		wlr_scene_node_set_enabled(&effects->shadow->node, true);
	} else {
		wlr_scene_node_set_enabled(&effects->shadow->node, false);
	}

	wlr_scene_node_set_enabled(&effects->clip->node, true);
}

void wsov_live_effects_destroy(struct wsov_live_effects *effects) {
	if (!effects)
		return;
	/* The shadow references the decoration: destroy it first. */
	if (effects->shadow)
		wlr_scene_node_destroy(&effects->shadow->node);
	if (effects->border)
		wlr_scene_node_destroy(&effects->border->node);
	if (effects->clip)
		wlr_scene_node_destroy(&effects->clip->node);
	free(effects);
}
