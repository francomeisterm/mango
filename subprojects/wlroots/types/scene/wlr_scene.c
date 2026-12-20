#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/backend.h>
#include <wlr/render/swapchain.h>
#include <wlr/render/drm_syncobj.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/render/wlr_object.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_color_management_v1.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_damage_ring.h>
#include <wlr/types/wlr_gamma_control_v1.h>
#include <wlr/types/wlr_linux_dmabuf_v1.h>
#include <wlr/types/wlr_presentation_time.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/log.h>
#include <wlr/util/region.h>
#include <wlr/util/transform.h>
#include "render/color.h"
#include "types/wlr_output.h"
#include "types/wlr_scene.h"
#include "util/array.h"
#include "util/env.h"
#include "util/matrix.h"
#include "util/time.h"

#include <wlr/config.h>

#if WLR_HAS_XWAYLAND
#include <wlr/xwayland/xwayland.h>
#endif

#define DMABUF_FEEDBACK_DEBOUNCE_FRAMES  30
#define HIGHLIGHT_DAMAGE_FADEOUT_TIME   250

struct wlr_scene_tree *wlr_scene_tree_from_node(struct wlr_scene_node *node) {
	assert(node->type == WLR_SCENE_NODE_TREE);
	struct wlr_scene_tree *tree = wl_container_of(node, tree, node);
	return tree;
}

struct wlr_scene_rect *wlr_scene_rect_from_node(struct wlr_scene_node *node) {
	assert(node->type == WLR_SCENE_NODE_RECT);
	struct wlr_scene_rect *rect = wl_container_of(node, rect, node);
	return rect;
}

struct wlr_scene_buffer *wlr_scene_buffer_from_node(
		struct wlr_scene_node *node) {
	assert(node->type == WLR_SCENE_NODE_BUFFER);
	struct wlr_scene_buffer *buffer = wl_container_of(node, buffer, node);
	return buffer;
}

struct wlr_scene_decoration *wlr_scene_decoration_from_node(struct wlr_scene_node *node) {
	assert(node->type == WLR_SCENE_NODE_DECORATION);
	struct wlr_scene_decoration *decoration = wl_container_of(node, decoration, node);
	return decoration;
}

static struct wlr_scene_shadow *scene_shadow_from_node(struct wlr_scene_node *node) {
	assert(node->type == WLR_SCENE_NODE_SHADOW);
	struct wlr_scene_shadow *shadow = wl_container_of(node, shadow, node);
	return shadow;
}

// Default callbacks
static bool default_fullscreen_global_enabled(void) {
	return false;
}

static bool default_overview_workspaces_enabled(void) {
	return false;
}

static bool default_node_at_tree(struct wlr_scene_tree *tree,
		double lx, double ly, struct wlr_scene_node_at_data *data) {
	return wlr_scene_node_at_children(tree, lx, ly, data);
}

static bool default_node_at(struct wlr_scene_node *node, double lx, double ly,
		struct wlr_scene_node_at_data *data) {
	double rx = data->lx - lx;
	double ry = data->ly - ly;

	if (node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_from_node(node);

		if (scene_buffer->point_accepts_input &&
				!scene_buffer->point_accepts_input(scene_buffer, &rx, &ry)) {
			return false;
		}
	}

	data->rx = rx;
	data->ry = ry;
	data->node = node;
	return true;
}

static bool default_workspace_data(struct wlr_scene_node *node, struct wlr_scene_workspace_data *data) {
	return false;
}

static bool default_view_data(struct wlr_surface *surface, struct wlr_scene_view_data *data) {
	data->total_scale = data->wscale = data->hscale = 1.0;
	data->radius_top = data->radius_bottom = 0.0f;
	return false;
}

static bool default_node_get_parent_total_scale(struct wlr_scene_node *node, double *scale) {
	*scale = -1.0;
	return true;
}

static double default_view_content_scale(struct wlr_surface *surface) {
	return 1.0;
}

static bool default_layer_surface_data(struct wlr_layer_surface_v1 *layer_surface,
		struct wlr_scene_layer_surface_data *data) {
	data->x = data->y = 0.0;
	data->width = layer_surface->current.desired_width;
	data->height = layer_surface->current.desired_height;
	return true;
}

static void default_animate(struct wlr_output *output) {
	return;
}

static bool default_output_needs_frame(struct wlr_output *output) {
	return false;
}

struct wlr_scene_callbacks scene_cbs = {
	.fullscreen_global_enabled = default_fullscreen_global_enabled,
	.overview_workspaces_enabled = default_overview_workspaces_enabled,
	.node_at_tree = default_node_at_tree,
	.node_at = default_node_at,
	.workspace_data = default_workspace_data,
	.view_data = default_view_data,
	.node_get_parent_total_scale = default_node_get_parent_total_scale,
	.view_content_scale = default_view_content_scale,
	.layer_surface_data = default_layer_surface_data,
	.animate = default_animate,
	.output_needs_frame = default_output_needs_frame,
};

struct wlr_scene *scene_node_get_root(struct wlr_scene_node *node) {
	struct wlr_scene_tree *tree;
	if (node->type == WLR_SCENE_NODE_TREE) {
		tree = wlr_scene_tree_from_node(node);
	} else {
		tree = node->parent;
	}

	while (tree->node.parent != NULL) {
		tree = tree->node.parent;
	}
	struct wlr_scene *scene = wl_container_of(tree, scene, tree);
	return scene;
}

static void scene_node_invalidate_bounding_box(struct wlr_scene_node *node) {
	if (node->type == WLR_SCENE_NODE_TREE) {
		struct wlr_scene_tree *tree = wlr_scene_tree_from_node(node);
		tree->bounding_box_valid = false;
		tree->bounding_box = (struct wlr_fbox){0};
	}

	if (node->parent && node->parent->bounding_box_valid) {
		scene_node_invalidate_bounding_box(&node->parent->node);
	}
}

static bool scene_node_get_bounding_box(struct wlr_scene_node *node,
		struct wlr_fbox *box) {
	*box = (struct wlr_fbox){0};
	if (!node->enabled) {
		return false;
	}

	switch (node->type) {
	case WLR_SCENE_NODE_TREE:;
		struct wlr_scene_tree *scene_tree = wlr_scene_tree_from_node(node);
		if (!scene_tree->bounding_box_valid) {
			struct wlr_scene_node *child;
			scene_tree->bounding_box = (struct wlr_fbox){0};

			wl_list_for_each(child, &scene_tree->children, link) {
				struct wlr_fbox child_box;
				scene_node_get_bounding_box(child, &child_box);
				child_box.x += child->x;
				child_box.y += child->y;
				wlr_fbox_bounds(&scene_tree->bounding_box,
						&scene_tree->bounding_box, &child_box);
			}

			scene_tree->bounding_box_valid = true;
		}
		*box = scene_tree->bounding_box;
		break;
	case WLR_SCENE_NODE_BUFFER:;
		struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_from_node(node);
		if (scene_buffer->dst_width > 0 && scene_buffer->dst_height > 0) {
			// TODO: If dst size is set without a buffer, does that mean that
			// the buffer should have extents?
			box->width = scene_buffer->dst_width;
			box->height = scene_buffer->dst_height;
		} else {
			int w = scene_buffer->buffer_width;
			int h = scene_buffer->buffer_height;
			wlr_output_transform_coords(scene_buffer->transform, &w, &h);
			box->width = w;
			box->height = h;
		}
		break;
	case WLR_SCENE_NODE_RECT:;
		struct wlr_scene_rect *scene_rect = wlr_scene_rect_from_node(node);
		box->width = scene_rect->width;
		box->height = scene_rect->height;
		break;
	case WLR_SCENE_NODE_DECORATION:;
		struct wlr_scene_decoration *scene_decoration = wlr_scene_decoration_from_node(node);
		box->width = scene_decoration->width;
		box->height = scene_decoration->height;
		break;
	case WLR_SCENE_NODE_SHADOW:;
		struct wlr_scene_shadow *scene_shadow = scene_shadow_from_node(node);
		box->width = scene_shadow->width;
		box->height = scene_shadow->height;
		break;
	}

	if (wlr_fbox_empty(box)) {
		*box = (struct wlr_fbox){0};
		return false;
	}
	return true;
}

// Converts a fractional box to the smallest integer box that contains it
static void scene_fbox_round_out(struct wlr_box *dest, const struct wlr_fbox *box) {
	double x1 = floor(box->x);
	double y1 = floor(box->y);
	double x2 = ceil(box->x + box->width);
	double y2 = ceil(box->y + box->height);
	*dest = (struct wlr_box){
		.x = x1,
		.y = y1,
		.width = x2 - x1,
		.height = y2 - y1,
	};
}

bool scene_node_get_extents(struct wlr_scene_node *node, struct wlr_box *box) {
	*box = (struct wlr_box){0};
	double lx, ly;
	if (!wlr_scene_node_coords(node, &lx, &ly)) {
		return false;
	}
	struct wlr_fbox fbox;
	if (!scene_node_get_bounding_box(node, &fbox)) {
		return false;
	}
	// Round outwards, so the integer box covers all of the fractional one
	fbox.x += lx;
	fbox.y += ly;
	scene_fbox_round_out(box, &fbox);
	return !wlr_box_empty(box);
}

static void scene_node_init(struct wlr_scene_node *node,
		enum wlr_scene_node_type type, struct wlr_scene_tree *parent) {
	*node = (struct wlr_scene_node){
		.type = type,
		.parent = parent,
		.enabled = true,
		.info = {
			.wlr_output = NULL,
			.workspace = NULL,
			.output_box = {0},
			.background = false
		},
	};

	scene_node_invalidate_bounding_box(node);

	wl_list_init(&node->link);

	wl_signal_init(&node->events.destroy);
	pixman_region32_init(&node->visible);

	if (parent != NULL) {
		wl_list_insert(parent->children.prev, &node->link);
	}

	wlr_addon_set_init(&node->addons);
}

struct highlight_region {
	pixman_region32_t region;
	struct timespec when;
	struct wl_list link;
};

static void scene_buffer_set_buffer(struct wlr_scene_buffer *scene_buffer,
	struct wlr_buffer *buffer);
static void scene_buffer_set_texture(struct wlr_scene_buffer *scene_buffer,
	struct wlr_texture *texture);

void wlr_scene_node_destroy(struct wlr_scene_node *node) {
	if (node == NULL) {
		return;
	}

	// We want to call the destroy listeners before we do anything else
	// in case the destroy signal would like to remove children before they
	// are recursively destroyed.
	wl_signal_emit_mutable(&node->events.destroy, NULL);
	wlr_addon_set_finish(&node->addons);

	wlr_scene_node_set_enabled(node, false);

	struct wlr_scene *scene = scene_node_get_root(node);
	if (node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_from_node(node);

		scene_buffer_set_buffer(scene_buffer, NULL);
		scene_buffer_set_texture(scene_buffer, NULL);
		pixman_region32_fini(&scene_buffer->opaque_region);
		pixman_region32_fini(&scene_buffer->blur_region);
		wlr_drm_syncobj_timeline_unref(scene_buffer->wait_timeline);

		assert(wl_list_empty(&scene_buffer->events.outputs_update.listener_list));
		assert(wl_list_empty(&scene_buffer->events.output_sample.listener_list));
		assert(wl_list_empty(&scene_buffer->events.frame_done.listener_list));
	} else if (node->type == WLR_SCENE_NODE_TREE) {
		struct wlr_scene_tree *scene_tree = wlr_scene_tree_from_node(node);

		if (scene_tree == &scene->tree) {
			assert(!node->parent);
			struct wlr_scene_output *scene_output, *scene_output_tmp;
			wl_list_for_each_safe(scene_output, scene_output_tmp, &scene->outputs, link) {
				wlr_scene_output_destroy(scene_output);
			}

			wl_list_remove(&scene->linux_dmabuf_v1_destroy.link);
			wl_list_remove(&scene->gamma_control_manager_v1_destroy.link);
			wl_list_remove(&scene->gamma_control_manager_v1_set_gamma.link);
		} else {
			assert(node->parent);
		}

		struct wlr_scene_node *child, *child_tmp;
		wl_list_for_each_safe(child, child_tmp,
				&scene_tree->children, link) {
			wlr_scene_node_destroy(child);
		}
	} else if (node->type == WLR_SCENE_NODE_DECORATION) {
		struct wlr_scene_decoration *decoration = wlr_scene_decoration_from_node(node);
		wlr_object_destroy(decoration->wlr_object);
	} else if (node->type == WLR_SCENE_NODE_SHADOW) {
		struct wlr_scene_shadow *shadow = scene_shadow_from_node(node);
		wlr_object_destroy(shadow->wlr_object);
	}

	assert(wl_list_empty(&node->events.destroy.listener_list));

	wl_list_remove(&node->link);
	pixman_region32_fini(&node->visible);
	free(node);
}

static void scene_tree_init(struct wlr_scene_tree *tree,
		struct wlr_scene_tree *parent) {
	*tree = (struct wlr_scene_tree){0};
	scene_node_init(&tree->node, WLR_SCENE_NODE_TREE, parent);
	wl_list_init(&tree->children);
}

void wlr_scene_set_callbacks(const struct wlr_scene_callbacks *callbacks) {
	scene_cbs = *callbacks;
}

struct wlr_scene *wlr_scene_create(void) {
	struct wlr_scene *scene = calloc(1, sizeof(*scene));
	if (scene == NULL) {
		return NULL;
	}

	scene_tree_init(&scene->tree, NULL);

	wl_list_init(&scene->outputs);
	wl_list_init(&scene->linux_dmabuf_v1_destroy.link);
	wl_list_init(&scene->gamma_control_manager_v1_destroy.link);
	wl_list_init(&scene->gamma_control_manager_v1_set_gamma.link);

	scene->restack_xwayland_surfaces = true;

	const char *debug_damage_options[] = {
		"none",
		"rerender",
		"highlight",
		NULL
	};

	scene->debug_damage_option = env_parse_switch("WLR_SCENE_DEBUG_DAMAGE", debug_damage_options);
	scene->direct_scanout = !env_parse_bool("WLR_SCENE_DISABLE_DIRECT_SCANOUT");
	scene->no_plane_color = env_parse_bool("WLR_SCENE_NO_PLANE_COLOR");
	scene->night_light_scanout = !env_parse_bool("WLR_SCENE_NIGHT_LIGHT_NO_SCANOUT");
	scene->night_light_plane = !env_parse_bool("WLR_SCENE_NO_NIGHT_LIGHT_PLANE");
	scene->calculate_visibility = !env_parse_bool("WLR_SCENE_DISABLE_VISIBILITY");
	scene->highlight_transparent_region = env_parse_bool("WLR_SCENE_HIGHLIGHT_TRANSPARENT_REGION");

	// Hyprland's defaults
	scene->blur.size = 5;
	scene->blur.contrast = 0.8916;
	scene->blur.brightness = 0.8172;
	scene->blur.vibrancy = 0.1696;
	scene->blur.noise = 0.0117;

	return scene;
}

struct wlr_scene_tree *wlr_scene_tree_create(struct wlr_scene_tree *parent) {
	assert(parent);

	struct wlr_scene_tree *tree = calloc(1, sizeof(*tree));
	if (tree == NULL) {
		return NULL;
	}

	scene_tree_init(tree, parent);
	return tree;
}

static bool _scene_nodes_in_box(struct wlr_scene_node *node, struct wlr_box *box,
		scene_node_box_iterator_func_t iterator, void *user_data, double lx, double ly) {
	if (!node->enabled) {
		return false;
	}

	switch (node->type) {
	case WLR_SCENE_NODE_TREE:;
		// Skip the whole subtree early if its bounding box doesn't intersect.
		// The bounding box is rounded outwards, so it always contains the
		// rounded boxes of its leaves checked below.
		struct wlr_fbox bounding_fbox;
		if (!scene_node_get_bounding_box(node, &bounding_fbox)) {
			return false;
		}
		bounding_fbox.x += lx;
		bounding_fbox.y += ly;
		struct wlr_box bounding_box;
		scene_fbox_round_out(&bounding_box, &bounding_fbox);
		if (!wlr_box_intersects(&bounding_box, box)) {
			return false;
		}

		struct wlr_scene_tree *scene_tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each_reverse(child, &scene_tree->children, link) {
			if (_scene_nodes_in_box(child, box, iterator, user_data, lx + child->x, ly + child->y)) {
				return true;
			}
		}
		break;
	case WLR_SCENE_NODE_RECT:
	case WLR_SCENE_NODE_BUFFER:
	case WLR_SCENE_NODE_DECORATION:
	case WLR_SCENE_NODE_SHADOW:;
		double width, height;
		scene_node_get_size(node, &width, &height);
		struct wlr_box node_box = {
			.x = round(lx),
			.y = round(ly),
			.width = round(lx + width) - round(lx),
			.height = round(ly + height) - round(ly)
		};

		if (wlr_box_intersects(&node_box, box) &&
				iterator(node, lx, ly, user_data)) {
			return true;
		}
		break;
	}

	return false;
}

bool scene_nodes_in_box(struct wlr_scene_node *node, struct wlr_box *box,
		scene_node_box_iterator_func_t iterator, void *user_data) {
	double x, y;
	wlr_scene_node_coords(node, &x, &y);

	return _scene_nodes_in_box(node, box, iterator, user_data, x, y);
}

static void scene_node_opaque_region(struct wlr_scene_node *node, int x, int y,
		pixman_region32_t *opaque) {
	double width, height;
	scene_node_get_size(node, &width, &height);

	if (node->type == WLR_SCENE_NODE_RECT) {
		struct wlr_scene_rect *scene_rect = wlr_scene_rect_from_node(node);
		if (scene_rect->color[3] != 1) {
			return;
		}
	} else if (node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_from_node(node);

		if (!scene_buffer->buffer) {
			return;
		}

		if (scene_buffer->opacity != 1) {
			return;
		}

		if (scene_buffer->radius_top > 0.0f || scene_buffer->radius_bottom > 0.0f) {
			return;
		}

		if (!scene_buffer->buffer_is_opaque) {
			pixman_region32_copy(opaque, &scene_buffer->opaque_region);
			pixman_region32_intersect_rect(opaque, opaque, 0, 0, round(width), round(height));
			pixman_region32_translate(opaque, x, y);
			return;
		}
	} else if (node->type == WLR_SCENE_NODE_DECORATION || node->type == WLR_SCENE_NODE_SHADOW) {
		return;
	}

	pixman_region32_fini(opaque);
	pixman_region32_init_rect(opaque, x, y, round(width), round(height));
}

struct scene_update_data {
	pixman_region32_t *visible;
	const pixman_region32_t *update_region;
	struct wlr_box update_box;
	struct wl_list *outputs;
	bool calculate_visibility;
	bool restack_xwayland_surfaces;

#if WLR_HAS_XWAYLAND
	struct wlr_xwayland_surface *restack_above;
#endif
};

static uint32_t region_area(const pixman_region32_t *region) {
	uint32_t area = 0;

	int nrects;
	pixman_box32_t *rects = pixman_region32_rectangles(region, &nrects);
	for (int i = 0; i < nrects; ++i) {
		area += (rects[i].x2 - rects[i].x1) * (rects[i].y2 - rects[i].y1);
	}

	return area;
}

static void scale_region(pixman_region32_t *region, float scale, bool round_up) {
	wlr_region_scale(region, region, scale);

	if (round_up && floor(scale) != scale) {
		wlr_region_expand(region, region, 1);
	}
}

struct render_data {
	enum wl_output_transform transform;
	float scale;
	struct wlr_box logical;
	int trans_width, trans_height;

	struct wlr_scene_output *output;

	// HDR night light factors while active (NULL otherwise), and whether a
	// buffer that can't take them in the plane pipeline may scan out
	// without them (fullscreen, see WLR_SCENE_NIGHT_LIGHT_NO_SCANOUT)
	const float *night_light;
	bool night_light_bypass;
	// Accessibility colour filter (wlr_color_get_filter), or NULL
	const float *color_filter;

	struct wlr_render_pass *render_pass;
	pixman_region32_t damage;
};

static void logical_to_buffer_coords(pixman_region32_t *region, const struct render_data *data,
		bool round_up) {
	enum wl_output_transform transform = wlr_output_transform_invert(data->transform);
	scale_region(region, data->scale, round_up);
	wlr_region_transform(region, region, transform, data->trans_width, data->trans_height);
}

static void output_to_buffer_coords(pixman_region32_t *damage, struct wlr_output *output) {
	int width, height;
	wlr_output_transformed_resolution(output, &width, &height);

	wlr_region_transform(damage, damage,
		wlr_output_transform_invert(output->transform), width, height);
}

static void scale_box(struct wlr_fbox *box, float scale) {
	box->width *= scale;
	box->height *= scale;
	box->x = box->x * scale;
	box->y = box->y * scale;
}

static void transform_output_box(struct wlr_fbox *box, const struct render_data *data) {
	enum wl_output_transform transform = wlr_output_transform_invert(data->transform);
	scale_box(box, data->scale);
	wlr_fbox_transform(box, box, transform, data->trans_width, data->trans_height);
}

static void scene_output_damage(struct wlr_scene_output *scene_output,
		const pixman_region32_t *damage) {
	struct wlr_output *output = scene_output->output;

	pixman_region32_t clipped;
	pixman_region32_init(&clipped);
	pixman_region32_intersect_rect(&clipped, damage, 0, 0, output->width, output->height);

	if (!pixman_region32_empty(&clipped)) {
		wlr_output_schedule_frame(scene_output->output);
		wlr_damage_ring_add(&scene_output->damage_ring, &clipped);

		pixman_region32_union(&scene_output->pending_commit_damage,
			&scene_output->pending_commit_damage, &clipped);
	}

	pixman_region32_fini(&clipped);
}

static void scene_output_damage_whole(struct wlr_scene_output *scene_output) {
	struct wlr_output *output = scene_output->output;

	pixman_region32_t damage;
	pixman_region32_init_rect(&damage, 0, 0, output->width, output->height);
	scene_output_damage(scene_output, &damage);
	pixman_region32_fini(&damage);
}

static void scene_damage_outputs(struct wlr_scene *scene, const pixman_region32_t *damage) {
	if (pixman_region32_empty(damage)) {
		return;
	}

	struct wlr_scene_output *scene_output;
	wl_list_for_each(scene_output, &scene->outputs, link) {
		pixman_region32_t output_damage;
		pixman_region32_init(&output_damage);
		pixman_region32_copy(&output_damage, damage);
		pixman_region32_translate(&output_damage,
			-scene_output->x, -scene_output->y);
		scale_region(&output_damage, scene_output->output->scale, true);
		output_to_buffer_coords(&output_damage, scene_output->output);
		scene_output_damage(scene_output, &output_damage);
		pixman_region32_fini(&output_damage);
	}
}

static void update_node_update_outputs(struct wlr_scene_node *node,
		struct wl_list *outputs, struct wlr_scene_output *ignore,
		struct wlr_scene_output *force) {
	if (node->type != WLR_SCENE_NODE_BUFFER) {
		return;
	}

	struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_from_node(node);

	// If tiled, we use the available information and skip all the checks
	struct wlr_output *wlr_output = wlr_scene_node_info_get_output(node);

	uint32_t largest_overlap = 0;
	struct wlr_scene_output *old_primary_output = scene_buffer->primary_output;
	scene_buffer->primary_output = NULL;

	size_t count = 0;
	uint64_t active_outputs = scene_buffer->active_outputs;

	if (!pixman_region32_empty(&node->visible)) {
		struct wlr_scene_output *scene_output;

		// Compute the region covered by all outputs, then intersect with the
		// node's visible region
		pixman_region32_t visible;
		pixman_region32_init(&visible);
		wl_list_for_each(scene_output, outputs, link) {
			int width, height;
			wlr_output_effective_resolution(scene_output->output, &width, &height);
			pixman_region32_union_rect(&visible, &visible,
				scene_output->x, scene_output->y, width, height);
		}
		pixman_region32_intersect(&visible, &visible, &node->visible);
		uint32_t visible_area = region_area(&visible);
		pixman_region32_fini(&visible);

		// let's update the outputs in two steps:
		//  - the primary outputs
		//  - the enter/leave signals
		// This ensures that the enter/leave signals can rely on the primary output
		// to have a reasonable value. Otherwise, they may get a value that's in
		// the middle of a calculation.
		wl_list_for_each(scene_output, outputs, link) {
			if (scene_output == ignore) {
				active_outputs = active_outputs & ~(1ull << scene_output->index);
				continue;
			}

			if (!scene_output->output->enabled) {
				active_outputs = active_outputs & ~(1ull << scene_output->index);
				continue;
			}

			if (scene_output->output == wlr_output) {
				active_outputs = 1ull << scene_output->index;
				scene_buffer->primary_output = scene_output;
				count = 1;
				continue;
			}

			if (wlr_output) {
				active_outputs = active_outputs & ~(1ull << scene_output->index);
				continue;
			}

			struct wlr_box output_box = {
				.x = scene_output->x,
				.y = scene_output->y,
			};
			wlr_output_effective_resolution(scene_output->output,
				&output_box.width, &output_box.height);

			pixman_region32_t intersection;
			pixman_region32_init(&intersection);
			pixman_region32_intersect_rect(&intersection, &node->visible,
				output_box.x, output_box.y, output_box.width, output_box.height);
			uint32_t overlap = region_area(&intersection);
			pixman_region32_fini(&intersection);

			// If the overlap accounts 10% of the visible node area or less,
			// ignore this output
			if (overlap > 0.1 * visible_area) {
				if (overlap >= largest_overlap) {
					largest_overlap = overlap;
					scene_buffer->primary_output = scene_output;
				}

				active_outputs |= 1ull << scene_output->index;
			} else if (overlap <= 0) {
				active_outputs = active_outputs & ~(1ull << scene_output->index);
			}
			if (active_outputs & 1ull << scene_output->index) {
				count++;
			}
		}
	}

	if (!scene_buffer->primary_output) {
		// When no output contains a big enough fraction of the buffer, it means
		// the primary output has been disconnected or we are exiting.
		return;
	}

	// Skip output update event if nothing was updated
	if (scene_buffer->active_outputs == active_outputs &&
			(!force || ((1ull << force->index) & ~active_outputs)) &&
			old_primary_output == scene_buffer->primary_output) {
		return;
	}

	struct wlr_scene_output *outputs_array[64];
	struct wlr_scene_outputs_update_event event = {
		.active = outputs_array,
		.size = count,
	};

	size_t i = 0;
	struct wlr_scene_output *scene_output;
	wl_list_for_each(scene_output, outputs, link) {
		if (~active_outputs & (1ull << scene_output->index)) {
			continue;
		}

		assert(i < count);
		outputs_array[i++] = scene_output;
	}

	scene_buffer->active_outputs = active_outputs;
	wl_signal_emit_mutable(&scene_buffer->events.outputs_update, &event);
}

#if WLR_HAS_XWAYLAND
static struct wlr_xwayland_surface *scene_node_try_get_managed_xwayland_surface(
		struct wlr_scene_node *node) {
	if (node->type != WLR_SCENE_NODE_BUFFER) {
		return NULL;
	}

	struct wlr_scene_buffer *buffer_node = wlr_scene_buffer_from_node(node);
	struct wlr_scene_surface *surface_node = wlr_scene_surface_try_from_buffer(buffer_node);
	if (!surface_node) {
		return NULL;
	}

	struct wlr_xwayland_surface *xwayland_surface =
		wlr_xwayland_surface_try_from_wlr_surface(surface_node->surface);
	if (!xwayland_surface || xwayland_surface->override_redirect) {
		return NULL;
	}

	return xwayland_surface;
}

static void restack_xwayland_surface(struct wlr_scene_node *node,
		struct wlr_box *box, struct scene_update_data *data) {
	struct wlr_xwayland_surface *xwayland_surface =
		scene_node_try_get_managed_xwayland_surface(node);
	if (!xwayland_surface) {
		return;
	}

	// ensure this node is entirely inside the update region. If not, we can't
	// restack this node since we're not considering the whole thing.
	if (wlr_box_contains_box(&data->update_box, box)) {
		if (data->restack_above) {
			wlr_xwayland_surface_restack(xwayland_surface, data->restack_above, XCB_STACK_MODE_BELOW);
		} else {
			wlr_xwayland_surface_restack(xwayland_surface, NULL, XCB_STACK_MODE_ABOVE);
		}
	}

	data->restack_above = xwayland_surface;
}
#endif

void *wlr_scene_node_info_get_workspace(struct wlr_scene_node *node) {
	return node->info.workspace;
}

void wlr_scene_node_info_set_workspace(struct wlr_scene_node *node,
		void *workspace) {
	node->info.workspace = workspace;
}

void wlr_scene_node_info_reset_workspace(struct wlr_scene_node *node,
		void *workspace) {
	if (node->info.workspace == workspace) {
		node->info.workspace = NULL;
	}
	if (node->type == WLR_SCENE_NODE_TREE) {
		struct wlr_scene_tree *tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each(child, &tree->children, link) {
			wlr_scene_node_info_reset_workspace(child, workspace);
		}
	}
}

struct wlr_output *wlr_scene_node_info_get_output(struct wlr_scene_node *node) {
	struct wlr_scene_tree *tree;
	if (node->type == WLR_SCENE_NODE_TREE) {
		tree = wlr_scene_tree_from_node(node);
	} else {
		tree = node->parent;
	}

	while (tree != NULL) {
		if (tree->node.info.wlr_output != NULL) {
			return tree->node.info.wlr_output;
		}
		tree = tree->node.parent;
	}
	return NULL;
}

static bool scene_node_get_background(struct wlr_scene_node *node) {
	struct wlr_scene_tree *tree;
	if (node->type == WLR_SCENE_NODE_TREE) {
		tree = wlr_scene_tree_from_node(node);
	} else {
		tree = node->parent;
	}

	while (tree != NULL) {
		if (tree->node.info.background) {
			return true;
		}
		tree = tree->node.parent;
	}
	return false;
}

struct wlr_box *wlr_scene_node_info_get_output_box(struct wlr_scene_node *node) {
	struct wlr_scene_tree *tree;
	if (node->type == WLR_SCENE_NODE_TREE) {
		tree = wlr_scene_tree_from_node(node);
	} else {
		tree = node->parent;
	}

	while (tree != NULL) {
		if (!wlr_box_empty(&tree->node.info.output_box)) {
			return &tree->node.info.output_box;
		}
		tree = tree->node.parent;
	}
	return NULL;
}

static void scene_node_apply_tiling_visibility(struct wlr_scene_node *node,
		struct wl_list *outputs) {
	struct wlr_output *wlr_output = wlr_scene_node_info_get_output(node);
	if (!wlr_output) {
		return;
	}
	struct wlr_scene_output *scene_output;
	wl_list_for_each(scene_output, outputs, link) {
		if (scene_output->output->enabled && scene_output->output != wlr_output) {
			// Substract output from visibility
			struct wlr_box output_box = {
				.x = scene_output->x,
				.y = scene_output->y,
			};
			wlr_output_effective_resolution(scene_output->output,
				&output_box.width, &output_box.height);

			pixman_region32_t output_region;
			pixman_region32_init_rect(&output_region, output_box.x, output_box.y, output_box.width, output_box.height);
			pixman_region32_subtract(&node->visible, &node->visible, &output_region);
			pixman_region32_fini(&output_region);
		}
	}
}

static void scene_node_apply_workspace_visibility(struct wlr_scene_node *node) {
	struct wlr_box *box = wlr_scene_node_info_get_output_box(node);
	if (box) {
		pixman_region32_intersect_rect(&node->visible, &node->visible, box->x, box->y, box->width, box->height);
	}
}

static bool scene_node_update_iterator(struct wlr_scene_node *node,
		double lx, double ly, void *_data) {
	struct scene_update_data *data = _data;

	double width, height;
	scene_node_get_size(node, &width, &height);
	struct wlr_box box = {
		.x = round(lx),
		.y = round(ly),
		.width = round(lx + width) - round(lx),
		.height = round(ly + height) - round(ly)
	};

	pixman_region32_subtract(&node->visible, &node->visible, data->update_region);
	pixman_region32_union(&node->visible, &node->visible, data->visible);
	pixman_region32_intersect_rect(&node->visible, &node->visible,
		box.x, box.y, box.width, box.height);

	scene_node_apply_tiling_visibility(node, data->outputs);
	scene_node_apply_workspace_visibility(node);

	if (data->calculate_visibility && !scene_cbs.overview_workspaces_enabled()) {
		pixman_region32_t opaque;
		pixman_region32_init(&opaque);
		scene_node_opaque_region(node, box.x, box.y, &opaque);
		pixman_region32_intersect(&opaque, &opaque, &node->visible);
		pixman_region32_subtract(data->visible, data->visible, &opaque);
		pixman_region32_fini(&opaque);
	}

	update_node_update_outputs(node, data->outputs, NULL, NULL);
#if WLR_HAS_XWAYLAND
	if (data->restack_xwayland_surfaces) {
		restack_xwayland_surface(node, &box, data);
	}
#endif

	return false;
}

static void scene_node_visibility(struct wlr_scene_node *node,
		pixman_region32_t *visible) {
	if (!node->enabled) {
		return;
	}

	if (node->type == WLR_SCENE_NODE_TREE) {
		struct wlr_scene_tree *scene_tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each(child, &scene_tree->children, link) {
			scene_node_visibility(child, visible);
		}
		return;
	}

	pixman_region32_union(visible, visible, &node->visible);
}

static void scene_node_boundary_region(struct wlr_scene_node *node,
		double x, double y, pixman_region32_t *visible) {
	if (!node->enabled) {
		return;
	}

	if (node->type == WLR_SCENE_NODE_TREE) {
		struct wlr_scene_tree *scene_tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each(child, &scene_tree->children, link) {
			scene_node_boundary_region(child, x + child->x, y + child->y, visible);
		}
		return;
	}

	double width, height;
	scene_node_get_size(node, &width, &height);
	pixman_region32_union_rect(visible, visible, floor(x), floor(y),
		ceil(x + width) - floor(x), ceil(y + height) - floor(y));
}

static void scene_update_region(struct wlr_scene *scene,
		const pixman_region32_t *update_region) {
	pixman_region32_t visible;
	pixman_region32_init(&visible);
	pixman_region32_copy(&visible, update_region);

	struct pixman_box32 *region_box = pixman_region32_extents(update_region);
	struct scene_update_data data = {
		.visible = &visible,
		.update_region = update_region,
		.update_box = {
			.x = region_box->x1,
			.y = region_box->y1,
			.width = region_box->x2 - region_box->x1,
			.height = region_box->y2 - region_box->y1,
		},
		.outputs = &scene->outputs,
		.calculate_visibility = scene->calculate_visibility,
		.restack_xwayland_surfaces = scene->restack_xwayland_surfaces,
	};

	// update node visibility and output enter/leave events
	scene_nodes_in_box(&scene->tree.node, &data.update_box, scene_node_update_iterator, &data);

	pixman_region32_fini(&visible);
}

static void scene_node_cleanup_when_disabled(struct wlr_scene_node *node,
		bool xwayland_restack, struct wl_list *outputs) {
	if (node->type == WLR_SCENE_NODE_TREE) {
		struct wlr_scene_tree *scene_tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each(child, &scene_tree->children, link) {
			if (!child->enabled) {
				continue;
			}

			scene_node_cleanup_when_disabled(child, xwayland_restack, outputs);
		}
		return;
	}

	pixman_region32_clear(&node->visible);
	update_node_update_outputs(node, outputs, NULL, NULL);

#if WLR_HAS_XWAYLAND
	if (xwayland_restack) {
		struct wlr_xwayland_surface *xwayland_surface =
			scene_node_try_get_managed_xwayland_surface(node);
		if (!xwayland_surface) {
			return;
		}

		wlr_xwayland_surface_restack(xwayland_surface, NULL, XCB_STACK_MODE_BELOW);
	}
#endif
}

/**
 * Updates the nodes visibility, xwayland restacking, send leave/enter events
 * and damages the screen. The damage region is used to not only damage the
 * screen, but to direct the update logic to only update certain parts of the
 * screen and not the whole thing. If a NULL damage is given, the damage is
 * assumed to be the previous nodes visibility.
 *
 * Currently, the only usage for an explicit damage is for update scenarios where
 * the scene node might be enabled/disabled. If the scene node is disabled, the
 * update logic will ignore the node. This is normally desirable as most update
 * scenarios like updating the color or whatever. However, it's not what we want
 * when disabling the node. Note that reparenting the node could lead to the node
 * being reparented to a disabled super tree.
 */
static void scene_node_update(struct wlr_scene_node *node,
		pixman_region32_t *damage) {
	struct wlr_scene *scene = scene_node_get_root(node);

	double x, y;
	if (!wlr_scene_node_coords(node, &x, &y)) {
		// We assume explicit damage on a disabled tree means the node was just
		// disabled.
		if (damage) {
			scene_node_cleanup_when_disabled(node, scene->restack_xwayland_surfaces, &scene->outputs);

			scene_update_region(scene, damage);
			scene_damage_outputs(scene, damage);
			pixman_region32_fini(damage);
		}

		return;
	}

	pixman_region32_t visible;
	if (!damage) {
		pixman_region32_init(&visible);
		scene_node_visibility(node, &visible);
		damage = &visible;
	}

	pixman_region32_t update_region;
	pixman_region32_init(&update_region);
	pixman_region32_copy(&update_region, damage);
	scene_node_boundary_region(node, x, y, &update_region);

	scene_update_region(scene, &update_region);
	pixman_region32_fini(&update_region);

	scene_node_visibility(node, damage);
	scene_damage_outputs(scene, damage);
	pixman_region32_fini(damage);
}

static void scene_node_update_info(struct wlr_scene_node *node,
		void (*apply)(struct wlr_scene_node *node, void *data), void *data) {
	double x, y;
	pixman_region32_t visible;
	pixman_region32_init(&visible);
	if (wlr_scene_node_coords(node, &x, &y)) {
		scene_node_visibility(node, &visible);
	}

	apply(node, data);

	scene_node_update(node, &visible);
}

static void apply_info_output(struct wlr_scene_node *node, void *data) {
	node->info.wlr_output = data;
}

void wlr_scene_node_info_set_output(struct wlr_scene_node *node,
		struct wlr_output *wlr_output) {
	if (node->info.wlr_output == wlr_output) {
		return;
	}
	scene_node_update_info(node, apply_info_output, wlr_output);
}

static void apply_info_output_box(struct wlr_scene_node *node, void *data) {
	const struct wlr_box *box = data;
	node->info.output_box = box ? *box : (struct wlr_box){0};
}

void wlr_scene_node_info_set_output_box(struct wlr_scene_node *node,
		const struct wlr_box *box) {
	if (wlr_box_equal(&node->info.output_box, box)) {
		return;
	}
	scene_node_update_info(node, apply_info_output_box, (void *)box);
}

struct wlr_scene_rect *wlr_scene_rect_create(struct wlr_scene_tree *parent,
		double width, double height, const float color[static 4]) {
	assert(parent);
	assert(width >= 0 && height >= 0);

	struct wlr_scene_rect *scene_rect = calloc(1, sizeof(*scene_rect));
	if (scene_rect == NULL) {
		return NULL;
	}
	scene_node_init(&scene_rect->node, WLR_SCENE_NODE_RECT, parent);

	scene_rect->width = width;
	scene_rect->height = height;
	memcpy(scene_rect->color, color, sizeof(scene_rect->color));

	scene_node_update(&scene_rect->node, NULL);

	return scene_rect;
}

void wlr_scene_rect_set_size(struct wlr_scene_rect *rect, double width, double height) {
	if (rect->width == width && rect->height == height) {
		return;
	}

	assert(width >= 0 && height >= 0);

	rect->width = width;
	rect->height = height;

	scene_node_invalidate_bounding_box(&rect->node);
	scene_node_update(&rect->node, NULL);
}

void wlr_scene_rect_set_color(struct wlr_scene_rect *rect, const float color[static 4]) {
	if (memcmp(rect->color, color, sizeof(rect->color)) == 0) {
		return;
	}

	memcpy(rect->color, color, sizeof(rect->color));
	scene_node_update(&rect->node, NULL);
}

static struct wlr_object *scene_decoration_get_object(
		struct wlr_scene_decoration *scene_decoration, struct wlr_renderer *renderer) {
	if (scene_decoration->wlr_object != NULL) {
		return scene_decoration->wlr_object;
	}

	struct wlr_object *object = wlr_object_with_owner(renderer, WLR_OBJECT_DECORATION,
		scene_decoration);
	scene_decoration->wlr_object = object;
	return object;
}

struct wlr_scene_decoration *wlr_scene_decoration_create(struct wlr_scene_tree *parent,
		void *view, double width, double height) {
	assert(parent);
	assert(view);
	assert(width >= 0 && height >= 0);

	struct wlr_scene_decoration *decoration = calloc(1, sizeof(*decoration));
	if (decoration == NULL) {
		return NULL;
	}
	scene_node_init(&decoration->node, WLR_SCENE_NODE_DECORATION, parent);

	decoration->view = view;
	decoration->width = width;
	decoration->height = height;

	scene_node_update(&decoration->node, NULL);

	return decoration;
}

void wlr_scene_decoration_set_size(struct wlr_scene_decoration *decoration, double width, double height) {
	if (decoration->width == width && decoration->height == height) {
		return;
	}

	assert(width >= 0 && height >= 0);

	decoration->width = width;
	decoration->height = height;

	scene_node_invalidate_bounding_box(&decoration->node);
	scene_node_update(&decoration->node, NULL);
}

void wlr_scene_decoration_set_border_enable(struct wlr_scene_decoration *decoration, bool enable) {
	if (decoration->border != enable) {
		decoration->border = enable;
		scene_node_update(&decoration->node, NULL);
	}
}

void wlr_scene_decoration_set_border_color(struct wlr_scene_decoration *decoration, const float top[static 4],
		const float bottom[static 4], const float left[static 4], const float right[static 4]) {
	if (memcmp(decoration->border_top_color, top, sizeof(decoration->border_top_color)) == 0 &&
		memcmp(decoration->border_bottom_color, bottom, sizeof(decoration->border_bottom_color)) == 0 &&
		memcmp(decoration->border_left_color, left, sizeof(decoration->border_left_color)) == 0 &&
		memcmp(decoration->border_right_color, right, sizeof(decoration->border_right_color)) == 0) {
		return;
	}

	memcpy(decoration->border_top_color, top, sizeof(decoration->border_top_color));
	memcpy(decoration->border_bottom_color, bottom, sizeof(decoration->border_bottom_color));
	memcpy(decoration->border_left_color, left, sizeof(decoration->border_left_color));
	memcpy(decoration->border_right_color, right, sizeof(decoration->border_right_color));
	scene_node_update(&decoration->node, NULL);
}

void wlr_scene_decoration_set_border_radius(struct wlr_scene_decoration *decoration, double radius) {
	if (decoration->border_radius == radius) {
		return;
	}
	decoration->border_radius = radius;
	scene_node_update(&decoration->node, NULL);
}

void wlr_scene_decoration_set_border_width(struct wlr_scene_decoration *decoration, double width) {
	if (!decoration->border) {
		return;
	}
	if (decoration->border_width == width) {
		return;
	}
	decoration->border_width = width;
	scene_node_update(&decoration->node, NULL);
}

void wlr_scene_decoration_set_title_bar(struct wlr_scene_decoration *decoration, bool enable,
		double height, double border_radius) {
	if (decoration->title_bar == enable &&
		decoration->title_bar_height == height &&
		decoration->title_bar_border_radius == border_radius) {
		return;
	}
	decoration->title_bar = enable;
	decoration->title_bar_height = height;
	decoration->title_bar_border_radius = border_radius;
	scene_node_update(&decoration->node, NULL);
}

void wlr_scene_decoration_set_title_bar_color(struct wlr_scene_decoration *decoration,
	const float color[static 4]) {
	if (memcmp(decoration->title_bar_color, color, sizeof(decoration->title_bar_color)) == 0) {
		return;
	}
	memcpy(decoration->title_bar_color, color, sizeof(decoration->title_bar_color));
	scene_node_update(&decoration->node, NULL);
}

void wlr_scene_decoration_set_dimming(struct wlr_scene_decoration *decoration,
		bool dim, const float color[static 4]) {
	if (decoration->dim) {
		if (dim) {
			if (memcmp(decoration->dim_color, color, sizeof(decoration->dim_color)) == 0) {
				return;
			}
			memcpy(decoration->dim_color, color, sizeof(decoration->dim_color));
		} else {
			decoration->dim = dim;
		}
	} else {
		if (dim) {
			decoration->dim = dim;
			memcpy(decoration->dim_color, color, sizeof(decoration->dim_color));
		} else {
			return;
		}
	}
	scene_node_update(&decoration->node, NULL);
}

static struct wlr_object *scene_shadow_get_object(
		struct wlr_scene_shadow *scene_shadow, struct wlr_renderer *renderer) {
	if (scene_shadow->wlr_object != NULL) {
		return scene_shadow->wlr_object;
	}

	struct wlr_object *object = wlr_object_with_owner(renderer, WLR_OBJECT_SHADOW,
		scene_shadow);
	scene_shadow->wlr_object = object;
	return object;
}

struct wlr_scene_shadow *wlr_scene_shadow_create(struct wlr_scene_tree *parent,
		struct wlr_scene_decoration *decoration) {
	assert(parent);
	assert(decoration);
	assert(decoration->view);

	struct wlr_scene_shadow *shadow = calloc(1, sizeof(*shadow));
	if (shadow == NULL) {
		return NULL;
	}
	scene_node_init(&shadow->node, WLR_SCENE_NODE_SHADOW, parent);

	shadow->decoration = decoration;

	scene_node_update(&shadow->node, NULL);

	return shadow;
}

void wlr_scene_shadow_set_properties(struct wlr_scene_shadow *shadow,
		double parent_width, double parent_height, bool enabled, bool dynamic,
		double size, double blur, const double offset[static 2], float color[4]) {
	if (shadow->enabled) {
		if (enabled) {
			if (shadow->width == parent_width && shadow->height == parent_height &&
				shadow->dynamic == dynamic && shadow->size == size &&
				shadow->blur == blur &&
				memcmp(shadow->offset, offset, sizeof(shadow->offset)) == 0 &&
				memcmp(shadow->color, color, sizeof(shadow->color)) == 0) {
				return;
			}
		}
	} else {
		if (!enabled) {
			return;
		}
	}
	shadow->enabled = enabled;
	shadow->width = parent_width;
	shadow->height = parent_height;
	shadow->dynamic = dynamic;
	shadow->size = size;
	shadow->blur = blur;
	memcpy(shadow->offset, offset, sizeof(shadow->offset));
	memcpy(shadow->color, color, sizeof(shadow->color));

	scene_node_invalidate_bounding_box(&shadow->node);
	scene_node_update(&shadow->node, NULL);
}

static void scene_buffer_handle_buffer_release(struct wl_listener *listener,
		void *data) {
	struct wlr_scene_buffer *scene_buffer =
		wl_container_of(listener, scene_buffer, buffer_release);

	scene_buffer->buffer = NULL;
	wl_list_remove(&scene_buffer->buffer_release.link);
	wl_list_init(&scene_buffer->buffer_release.link);
}

static void scene_buffer_set_buffer(struct wlr_scene_buffer *scene_buffer,
		struct wlr_buffer *buffer) {
	scene_node_invalidate_bounding_box(&scene_buffer->node);

	wl_list_remove(&scene_buffer->buffer_release.link);
	wl_list_init(&scene_buffer->buffer_release.link);
	if (scene_buffer->own_buffer) {
		wlr_buffer_unlock(scene_buffer->buffer);
	}
	scene_buffer->buffer = NULL;
	scene_buffer->own_buffer = false;
	scene_buffer->buffer_width = scene_buffer->buffer_height = 0;
	scene_buffer->buffer_is_opaque = false;

	if (!buffer) {
		return;
	}

	scene_buffer->own_buffer = true;
	scene_buffer->buffer = wlr_buffer_lock(buffer);
	scene_buffer->buffer_width = buffer->width;
	scene_buffer->buffer_height = buffer->height;
	scene_buffer->buffer_is_opaque = wlr_buffer_is_opaque(buffer);

	scene_buffer->buffer_release.notify = scene_buffer_handle_buffer_release;
	wl_signal_add(&buffer->events.release, &scene_buffer->buffer_release);
}

static void scene_buffer_handle_renderer_destroy(struct wl_listener *listener,
		void *data) {
	struct wlr_scene_buffer *scene_buffer = wl_container_of(listener, scene_buffer, renderer_destroy);
	scene_buffer_set_texture(scene_buffer, NULL);
}

static void scene_buffer_set_texture(struct wlr_scene_buffer *scene_buffer,
		struct wlr_texture *texture) {
	wl_list_remove(&scene_buffer->renderer_destroy.link);
	wlr_texture_destroy(scene_buffer->texture);
	scene_buffer->texture = texture;

	if (texture != NULL) {
		scene_buffer->renderer_destroy.notify = scene_buffer_handle_renderer_destroy;
		wl_signal_add(&texture->renderer->events.destroy, &scene_buffer->renderer_destroy);
	} else {
		wl_list_init(&scene_buffer->renderer_destroy.link);
	}
}

static void scene_buffer_set_wait_timeline(struct wlr_scene_buffer *scene_buffer,
		struct wlr_drm_syncobj_timeline *timeline, uint64_t point) {
	wlr_drm_syncobj_timeline_unref(scene_buffer->wait_timeline);
	if (timeline != NULL) {
		scene_buffer->wait_timeline = wlr_drm_syncobj_timeline_ref(timeline);
		scene_buffer->wait_point = point;
	} else {
		scene_buffer->wait_timeline = NULL;
		scene_buffer->wait_point = 0;
	}
}

struct wlr_scene_buffer *wlr_scene_buffer_create(struct wlr_scene_tree *parent,
		struct wlr_buffer *buffer) {
	struct wlr_scene_buffer *scene_buffer = calloc(1, sizeof(*scene_buffer));
	if (scene_buffer == NULL) {
		return NULL;
	}
	assert(parent);
	scene_node_init(&scene_buffer->node, WLR_SCENE_NODE_BUFFER, parent);
	pixman_region32_init(&scene_buffer->blur_region);

	wl_signal_init(&scene_buffer->events.outputs_update);
	wl_signal_init(&scene_buffer->events.output_sample);
	wl_signal_init(&scene_buffer->events.frame_done);

	pixman_region32_init(&scene_buffer->opaque_region);
	wl_list_init(&scene_buffer->buffer_release.link);
	wl_list_init(&scene_buffer->renderer_destroy.link);
	scene_buffer->opacity = 1;

	scene_buffer_set_buffer(scene_buffer, buffer);
	scene_node_update(&scene_buffer->node, NULL);

	return scene_buffer;
}

void wlr_scene_buffer_set_buffer_with_options(struct wlr_scene_buffer *scene_buffer,
		struct wlr_buffer *buffer, const struct wlr_scene_buffer_set_buffer_options *options) {
	const struct wlr_scene_buffer_set_buffer_options default_options = {0};
	if (options == NULL) {
		options = &default_options;
	}

	// specifying a region for a NULL buffer doesn't make sense. We need to know
	// about the buffer to scale the buffer local coordinates down to scene
	// coordinates.
	assert(buffer || !options->damage);

	bool mapped = buffer != NULL;
	bool prev_mapped = scene_buffer->buffer != NULL || scene_buffer->texture != NULL;

	if (!mapped && !prev_mapped) {
		// unmapping already unmapped buffer - noop
		return;
	}

	// if this node used to not be mapped or its previous displayed
	// buffer region will be different from what the new buffer would
	// produce we need to update the node.
	bool update = mapped != prev_mapped;
	if (buffer != NULL && scene_buffer->dst_width == 0 && scene_buffer->dst_height == 0) {
		update = update || scene_buffer->buffer_width != buffer->width ||
			scene_buffer->buffer_height != buffer->height;
	}

	// If this is a buffer change, check if it's a single pixel buffer.
	// Cache that so we can still apply rendering optimisations even when
	// the original buffer has been freed after texture upload.
	if (buffer != scene_buffer->buffer) {
		scene_buffer->is_single_pixel_buffer = false;
		struct wlr_client_buffer *client_buffer = NULL;
		if (buffer != NULL) {
			client_buffer = wlr_client_buffer_get(buffer);
		}
		if (client_buffer != NULL && client_buffer->source != NULL) {
			struct wlr_single_pixel_buffer_v1 *single_pixel_buffer =
				wlr_single_pixel_buffer_v1_try_from_buffer(client_buffer->source);
			if (single_pixel_buffer != NULL) {
				scene_buffer->is_single_pixel_buffer = true;
				scene_buffer->single_pixel_buffer_color[0] = single_pixel_buffer->r;
				scene_buffer->single_pixel_buffer_color[1] = single_pixel_buffer->g;
				scene_buffer->single_pixel_buffer_color[2] = single_pixel_buffer->b;
				scene_buffer->single_pixel_buffer_color[3] = single_pixel_buffer->a;
			}
		}
	}

	scene_buffer_set_buffer(scene_buffer, buffer);
	scene_buffer_set_texture(scene_buffer, NULL);
	scene_buffer_set_wait_timeline(scene_buffer,
		options->wait_timeline, options->wait_point);

	if (update) {
		scene_node_update(&scene_buffer->node, NULL);
		// updating the node will already damage the whole node for us. Return
		// early to not damage again
		return;
	}

	double lx, ly;
	if (!wlr_scene_node_coords(&scene_buffer->node, &lx, &ly)) {
		return;
	}

	pixman_region32_t fallback_damage;
	pixman_region32_init_rect(&fallback_damage, 0, 0, buffer->width, buffer->height);
	const pixman_region32_t *damage = options->damage;
	if (!damage) {
		damage = &fallback_damage;
	}

	struct wlr_fbox box = scene_buffer->src_box;
	if (wlr_fbox_empty(&box)) {
		box.x = 0;
		box.y = 0;
		box.width = buffer->width;
		box.height = buffer->height;
	}

	wlr_fbox_transform(&box, &box, scene_buffer->transform,
		buffer->width, buffer->height);

	double scale_x, scale_y;
	if (scene_buffer->dst_width || scene_buffer->dst_height) {
		scale_x = scene_buffer->dst_width / box.width;
		scale_y = scene_buffer->dst_height / box.height;
	} else {
		scale_x = buffer->width / box.width;
		scale_y = buffer->height / box.height;
	}

	pixman_region32_t trans_damage;
	pixman_region32_init(&trans_damage);
	wlr_region_transform(&trans_damage, damage,
		scene_buffer->transform, buffer->width, buffer->height);
	pixman_region32_intersect_rect(&trans_damage, &trans_damage,
		box.x, box.y, box.width, box.height);
	pixman_region32_translate(&trans_damage, -box.x, -box.y);

	struct wlr_scene *scene = scene_node_get_root(&scene_buffer->node);
	struct wlr_scene_output *scene_output;
	wl_list_for_each(scene_output, &scene->outputs, link) {
		double output_scale = scene_output->output->scale;
		double output_scale_x = output_scale * scale_x;
		double output_scale_y = output_scale * scale_y;
		pixman_region32_t output_damage;
		pixman_region32_init(&output_damage);
		wlr_region_scale_xy(&output_damage, &trans_damage,
			output_scale_x, output_scale_y);

		// One output pixel will match (buffer_scale_x)x(buffer_scale_y) buffer pixels.
		// If the buffer is upscaled on the given axis (output_scale_* > 1.0,
		// buffer_scale_* < 1.0), its contents will bleed into adjacent
		// (ceil(output_scale_* / 2)) output pixels because of linear filtering.
		// Additionally, if the buffer is downscaled (output_scale_* < 1.0,
		// buffer_scale_* > 1.0), and one output pixel matches a non-integer number of
		// buffer pixels, its contents will bleed into neighboring output pixels.
		// Handle both cases by computing buffer_scale_{x,y} and checking if they are
		// integer numbers; ceilf() is used to ensure that the distance is at least 1.
		double buffer_scale_x = 1.0 / output_scale_x;
		double buffer_scale_y = 1.0 / output_scale_y;
		int dist_x = floor(buffer_scale_x) != buffer_scale_x ?
			(int)ceilf(output_scale_x / 2.0) : 0;
		int dist_y = floor(buffer_scale_y) != buffer_scale_y ?
			(int)ceilf(output_scale_y / 2.0) : 0;
		// TODO: expand with per-axis distances
		wlr_region_expand(&output_damage, &output_damage,
			dist_x >= dist_y ? dist_x : dist_y);

		pixman_region32_t cull_region;
		pixman_region32_init(&cull_region);
		pixman_region32_copy(&cull_region, &scene_buffer->node.visible);
		scale_region(&cull_region, output_scale, true);
		pixman_region32_translate(&cull_region, -lx * output_scale, -ly * output_scale);
		pixman_region32_intersect(&output_damage, &output_damage, &cull_region);
		pixman_region32_fini(&cull_region);

		pixman_region32_translate(&output_damage,
			round((lx - scene_output->x) * output_scale),
			round((ly - scene_output->y) * output_scale));
		output_to_buffer_coords(&output_damage, scene_output->output);
		scene_output_damage(scene_output, &output_damage);
		pixman_region32_fini(&output_damage);
	}

	pixman_region32_fini(&trans_damage);
	pixman_region32_fini(&fallback_damage);
}

void wlr_scene_buffer_set_buffer_with_damage(struct wlr_scene_buffer *scene_buffer,
		struct wlr_buffer *buffer, const pixman_region32_t *damage) {
	const struct wlr_scene_buffer_set_buffer_options options = {
		.damage = damage,
	};
	wlr_scene_buffer_set_buffer_with_options(scene_buffer, buffer, &options);
}

void wlr_scene_buffer_set_buffer(struct wlr_scene_buffer *scene_buffer,
		struct wlr_buffer *buffer)  {
	wlr_scene_buffer_set_buffer_with_options(scene_buffer, buffer, NULL);
}

void wlr_scene_buffer_set_opaque_region(struct wlr_scene_buffer *scene_buffer,
		const pixman_region32_t *region) {
	if (pixman_region32_equal(&scene_buffer->opaque_region, region)) {
		return;
	}

	pixman_region32_copy(&scene_buffer->opaque_region, region);

	double x, y;
	if (!wlr_scene_node_coords(&scene_buffer->node, &x, &y)) {
		return;
	}

	pixman_region32_t update_region;
	pixman_region32_init(&update_region);
	scene_node_boundary_region(&scene_buffer->node, x, y, &update_region);
	scene_update_region(scene_node_get_root(&scene_buffer->node), &update_region);
	pixman_region32_fini(&update_region);
}

void wlr_scene_buffer_set_source_box(struct wlr_scene_buffer *scene_buffer,
		const struct wlr_fbox *box) {
	if (wlr_fbox_equal(&scene_buffer->src_box, box)) {
		return;
	}

	if (box != NULL) {
		assert(box->x >= 0 && box->y >= 0 && box->width >= 0 && box->height >= 0);
		scene_buffer->src_box = *box;
	} else {
		scene_buffer->src_box = (struct wlr_fbox){0};
	}

	scene_node_update(&scene_buffer->node, NULL);
}

void wlr_scene_buffer_set_dest_size(struct wlr_scene_buffer *scene_buffer,
		double width, double height) {
	if (scene_buffer->dst_width == width && scene_buffer->dst_height == height) {
		return;
	}

	assert(width >= 0 && height >= 0);
	scene_buffer->dst_width = width;
	scene_buffer->dst_height = height;

	scene_node_invalidate_bounding_box(&scene_buffer->node);
	scene_node_update(&scene_buffer->node, NULL);
}

void wlr_scene_buffer_set_radius(struct wlr_scene_buffer *scene_buffer,
	float radius_top, float radius_bottom) {
	if (scene_buffer->radius_top == radius_top && scene_buffer->radius_bottom == radius_bottom) {
		return;
	}

	assert(radius_top >= 0 && radius_bottom >= 0);
	scene_buffer->radius_top = radius_top;
	scene_buffer->radius_bottom = radius_bottom;
	scene_node_update(&scene_buffer->node, NULL);
}

void wlr_scene_buffer_set_transform(struct wlr_scene_buffer *scene_buffer,
		enum wl_output_transform transform) {
	if (scene_buffer->transform == transform) {
		return;
	}

	scene_buffer->transform = transform;

	scene_node_invalidate_bounding_box(&scene_buffer->node);
	scene_node_update(&scene_buffer->node, NULL);
}

void wlr_scene_buffer_send_frame_done(struct wlr_scene_buffer *scene_buffer,
		struct wlr_scene_frame_done_event *event) {
	if (!pixman_region32_empty(&scene_buffer->node.visible)) {
		wl_signal_emit_mutable(&scene_buffer->events.frame_done, event);
	}
}

void wlr_scene_buffer_set_blur(struct wlr_scene_buffer *scene_buffer, bool blur) {
	if (scene_buffer->blur == blur) {
		return;
	}
	scene_buffer->blur = blur;
	scene_node_update(&scene_buffer->node, NULL);
}

void wlr_scene_buffer_set_blur_region(struct wlr_scene_buffer *scene_buffer,
		const pixman_region32_t *region) {
	if (pixman_region32_equal(&scene_buffer->blur_region, region)) {
		return;
	}
	pixman_region32_copy(&scene_buffer->blur_region, region);
	scene_node_update(&scene_buffer->node, NULL);
}

void wlr_scene_buffer_set_blur_lens(struct wlr_scene_buffer *scene_buffer, bool lens) {
	if (scene_buffer->blur_lens == lens) {
		return;
	}
	scene_buffer->blur_lens = lens;
	scene_node_update(&scene_buffer->node, NULL);
}

void wlr_scene_set_blur_lens(struct wlr_scene *scene, float strength, float width,
		float chroma) {
	if (strength < 0) {
		strength = 0;
	}
	if (chroma < 0) {
		chroma = 0;
	} else if (chroma > 1) {
		chroma = 1;
	}
	if (scene->blur.lens_strength == strength && scene->blur.lens_width == width &&
			scene->blur.lens_chroma == chroma) {
		return;
	}
	scene->blur.lens_strength = strength;
	scene->blur.lens_width = width;
	scene->blur.lens_chroma = chroma;
	scene_node_update(&scene->tree.node, NULL);
}

void wlr_scene_set_blur_lens_light(struct wlr_scene *scene, float edge_light,
		float magnify) {
	edge_light = edge_light < 0 ? 0 : edge_light;
	magnify = magnify < 0 ? 0 : magnify > 0.5f ? 0.5f : magnify;
	if (scene->blur.lens_edge_light == edge_light && scene->blur.lens_magnify == magnify) {
		return;
	}
	scene->blur.lens_edge_light = edge_light;
	scene->blur.lens_magnify = magnify;
	scene_node_update(&scene->tree.node, NULL);
}

void wlr_scene_set_blur_lens_legibility(struct wlr_scene *scene, float legibility,
		float luma) {
	legibility = legibility < 0 ? 0 : legibility > 1 ? 1 : legibility;
	luma = luma < 0 ? 0 : luma > 1 ? 1 : luma;
	if (scene->blur.lens_legibility == legibility && scene->blur.lens_luma == luma) {
		return;
	}
	scene->blur.lens_legibility = legibility;
	scene->blur.lens_luma = luma;
	scene_node_update(&scene->tree.node, NULL);
}

void wlr_scene_set_blur_lens_passes(struct wlr_scene *scene, int passes) {
	passes = passes < 0 ? 0 : passes;
	if (scene->blur.lens_passes == passes) {
		return;
	}
	scene->blur.lens_passes = passes;
	scene_node_update(&scene->tree.node, NULL);
}

void wlr_scene_set_blur_passes(struct wlr_scene *scene, int passes) {
	if (scene->blur.passes == passes) {
		return;
	}
	scene->blur.passes = passes;
	scene_node_update(&scene->tree.node, NULL);
}

void wlr_scene_set_blur_style(struct wlr_scene *scene, float size, float contrast,
		float brightness, float vibrancy, float noise) {
	scene->blur.size = size;
	scene->blur.contrast = contrast;
	scene->blur.brightness = brightness;
	scene->blur.vibrancy = vibrancy;
	scene->blur.noise = noise;
	scene_node_update(&scene->tree.node, NULL);
}

void wlr_scene_buffer_set_opacity(struct wlr_scene_buffer *scene_buffer,
		float opacity) {
	if (scene_buffer->opacity == opacity) {
		return;
	}

	assert(opacity >= 0 && opacity <= 1);
	scene_buffer->opacity = opacity;
	scene_node_update(&scene_buffer->node, NULL);
}

void wlr_scene_buffer_set_filter_mode(struct wlr_scene_buffer *scene_buffer,
		enum wlr_scale_filter_mode filter_mode) {
	if (scene_buffer->filter_mode == filter_mode) {
		return;
	}

	scene_buffer->filter_mode = filter_mode;
	scene_node_update(&scene_buffer->node, NULL);
}

void wlr_scene_buffer_set_transfer_function(struct wlr_scene_buffer *scene_buffer,
		enum wlr_color_transfer_function transfer_function) {
	if (scene_buffer->transfer_function == transfer_function) {
		return;
	}

	scene_buffer->transfer_function = transfer_function;
	scene_node_update(&scene_buffer->node, NULL);
}

void wlr_scene_buffer_set_primaries(struct wlr_scene_buffer *scene_buffer,
		enum wlr_color_named_primaries primaries) {
	if (scene_buffer->primaries == primaries) {
		return;
	}

	scene_buffer->primaries = primaries;
	scene_node_update(&scene_buffer->node, NULL);
}

void wlr_scene_buffer_set_content_peak(struct wlr_scene_buffer *scene_buffer,
		float content_peak) {
	if (scene_buffer->content_peak == content_peak) {
		return;
	}

	scene_buffer->content_peak = content_peak;
	scene_node_update(&scene_buffer->node, NULL);
}

void wlr_scene_buffer_set_color_encoding(struct wlr_scene_buffer *scene_buffer,
		enum wlr_color_encoding color_encoding) {
	if (scene_buffer->color_encoding == color_encoding) {
		return;
	}

	scene_buffer->color_encoding = color_encoding;
	scene_node_update(&scene_buffer->node, NULL);
}

void wlr_scene_buffer_set_color_range(struct wlr_scene_buffer *scene_buffer,
		enum wlr_color_range color_range) {
	if (scene_buffer->color_range == color_range) {
		return;
	}

	scene_buffer->color_range = color_range;
	scene_node_update(&scene_buffer->node, NULL);
}

static struct wlr_texture *scene_buffer_get_texture(
		struct wlr_scene_buffer *scene_buffer, struct wlr_renderer *renderer) {
	if (scene_buffer->buffer == NULL || scene_buffer->texture != NULL) {
		return scene_buffer->texture;
	}

	struct wlr_client_buffer *client_buffer =
		wlr_client_buffer_get(scene_buffer->buffer);
	if (client_buffer != NULL) {
		return client_buffer->texture;
	}

	struct wlr_texture *texture =
		wlr_texture_from_buffer(renderer, scene_buffer->buffer);
	if (texture != NULL && scene_buffer->own_buffer) {
		scene_buffer->own_buffer = false;
		wlr_buffer_unlock(scene_buffer->buffer);
	}
	scene_buffer_set_texture(scene_buffer, texture);
	return texture;
}

void scene_node_get_size(struct wlr_scene_node *node,
		double *width, double *height) {
	struct wlr_fbox box;
	scene_node_get_bounding_box(node, &box);
	*width = box.width;
	*height = box.height;
}

void wlr_scene_node_set_enabled(struct wlr_scene_node *node, bool enabled) {
	if (node->enabled == enabled) {
		return;
	}

	double x, y;
	pixman_region32_t visible;
	pixman_region32_init(&visible);
	if (wlr_scene_node_coords(node, &x, &y)) {
		scene_node_visibility(node, &visible);
	}

	node->enabled = enabled;

	scene_node_invalidate_bounding_box(node);
	scene_node_update(node, &visible);
}

void wlr_scene_node_set_position(struct wlr_scene_node *node, double x, double y) {
	// Check if there is a scaled popup/view parent
	double scale;
	bool is_parent = scene_cbs.node_get_parent_total_scale(node, &scale);
	if (scale > 0.0 && !is_parent) {
		// We want to correct the coordinates of nodes descending from a popup/view,
		// but not the popup/view node itself, because it contains the coordinates
		// of the parent view/view
		// For unamanaged Xwayland surfaces (popups), the coordinates are absolute,
		// so we set them as parents in scene_node_get_parent_total_scale() and
		// don't correct them.
		x *= scale;
		y *= scale;
	}
	if (node->x == x && node->y == y) {
		return;
	}

	node->x = x;
	node->y = y;

	scene_node_invalidate_bounding_box(node);
	scene_node_update(node, NULL);
}

void wlr_scene_node_place_above(struct wlr_scene_node *node,
		struct wlr_scene_node *sibling) {
	assert(node != sibling);
	assert(node->parent == sibling->parent);

	if (node->link.prev == &sibling->link) {
		return;
	}

	wl_list_remove(&node->link);
	wl_list_insert(&sibling->link, &node->link);
	scene_node_update(node, NULL);
}

void wlr_scene_node_place_below(struct wlr_scene_node *node,
		struct wlr_scene_node *sibling) {
	assert(node != sibling);
	assert(node->parent == sibling->parent);

	if (node->link.next == &sibling->link) {
		return;
	}

	wl_list_remove(&node->link);
	wl_list_insert(sibling->link.prev, &node->link);
	scene_node_update(node, NULL);
}

void wlr_scene_node_raise_to_top(struct wlr_scene_node *node) {
	struct wlr_scene_node *current_top = wl_container_of(
		node->parent->children.prev, current_top, link);
	if (node == current_top) {
		return;
	}
	wlr_scene_node_place_above(node, current_top);
}

void wlr_scene_node_lower_to_bottom(struct wlr_scene_node *node) {
	struct wlr_scene_node *current_bottom = wl_container_of(
		node->parent->children.next, current_bottom, link);
	if (node == current_bottom) {
		return;
	}
	wlr_scene_node_place_below(node, current_bottom);
}

void wlr_scene_node_reparent(struct wlr_scene_node *node,
		struct wlr_scene_tree *new_parent) {
	assert(new_parent != NULL);

	if (node->parent == new_parent) {
		return;
	}

	/* Ensure that a node cannot become its own ancestor */
	for (struct wlr_scene_tree *ancestor = new_parent; ancestor != NULL;
			ancestor = ancestor->node.parent) {
		assert(&ancestor->node != node);
	}

	double x, y;
	pixman_region32_t visible;
	pixman_region32_init(&visible);
	if (wlr_scene_node_coords(node, &x, &y)) {
		scene_node_visibility(node, &visible);
	}

	scene_node_invalidate_bounding_box(node);

	wl_list_remove(&node->link);
	node->parent = new_parent;
	wl_list_insert(new_parent->children.prev, &node->link);

	scene_node_invalidate_bounding_box(node);
	scene_node_update(node, &visible);
}

bool wlr_scene_node_coords(struct wlr_scene_node *node,
		double *lx_ptr, double *ly_ptr) {
	assert(node);

	double lx = 0, ly = 0;
	bool enabled = true;
	while (true) {
		lx += node->x;
		ly += node->y;
		enabled = enabled && node->enabled;
		if (node->parent == NULL) {
			break;
		}

		node = &node->parent->node;
	}

	*lx_ptr = lx;
	*ly_ptr = ly;
	return enabled;
}

static void scene_node_for_each_scene_buffer(struct wlr_scene_node *node,
		double lx, double ly, wlr_scene_buffer_iterator_func_t user_iterator,
		void *user_data) {
	if (!node->enabled) {
		return;
	}

	lx += node->x;
	ly += node->y;

	if (node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_from_node(node);
		user_iterator(scene_buffer, lx, ly, user_data);
	} else if (node->type == WLR_SCENE_NODE_TREE) {
		struct wlr_scene_tree *scene_tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each(child, &scene_tree->children, link) {
			scene_node_for_each_scene_buffer(child, lx, ly, user_iterator, user_data);
		}
	}
}

void wlr_scene_node_for_each_buffer(struct wlr_scene_node *node,
		wlr_scene_buffer_iterator_func_t user_iterator, void *user_data) {
	scene_node_for_each_scene_buffer(node, 0, 0, user_iterator, user_data);
}

static const struct wlr_fbox *scene_tree_get_bounding_box(
		struct wlr_scene_tree *tree) {
	if (!tree->bounding_box_valid) {
		// Most times, the box is cached by the tree
		struct wlr_fbox box;
		scene_node_get_bounding_box(&tree->node, &box);
	}
	return &tree->bounding_box;
}

static bool scene_fbox_contains_pixel(const struct wlr_fbox *box,
		double lx, double ly, int px, int py) {
	if (box->width <= 0 || box->height <= 0) {
		return false;
	}
	const double x = box->x + lx;
	const double y = box->y + ly;
	return x < px + 1.0 && x + box->width > px &&
		y < py + 1.0 && y + box->height > py;
}

static bool scene_node_at_pixel(struct wlr_scene_node *node, int px, int py,
		struct wlr_scene_node_at_data *data, double lx, double ly) {
	if (!node->enabled) {
		return false;
	}

	if (node->type != WLR_SCENE_NODE_TREE) {
		double width, height;
		scene_node_get_size(node, &width, &height);
		struct wlr_box node_box = {
			.x = round(lx),
			.y = round(ly),
			.width = round(lx + width) - round(lx),
			.height = round(ly + height) - round(ly)
		};
		return px >= node_box.x && px < node_box.x + node_box.width &&
			py >= node_box.y && py < node_box.y + node_box.height &&
			scene_cbs.node_at(node, lx, ly, data);
	}

	// Skip the whole subtree if the pixel is not in its bounding box.
	struct wlr_scene_tree *scene_tree = wlr_scene_tree_from_node(node);
	if (!scene_fbox_contains_pixel(scene_tree_get_bounding_box(scene_tree),
			lx, ly, px, py)) {
		return false;
	}

	// The compositor may decide to leave parts of the tree out of the search
	return scene_cbs.node_at_tree(scene_tree, lx, ly, data);
}

bool wlr_scene_node_at_children(struct wlr_scene_tree *tree,
		double lx, double ly, struct wlr_scene_node_at_data *data) {
	const int px = floor(data->lx);
	const int py = floor(data->ly);

	struct wlr_scene_node *child;
	wl_list_for_each_reverse(child, &tree->children, link) {
		if (scene_node_at_pixel(child, px, py, data,
				lx + child->x, ly + child->y)) {
			return true;
		}
	}
	return false;
}

struct wlr_scene_node *wlr_scene_node_at(struct wlr_scene_node *node,
		double lx, double ly, double *nx, double *ny, void *data) {
	struct wlr_scene_node_at_data node_data = {
		.lx = lx,
		.ly = ly,
		.data = data,
	};

	double x, y;
	wlr_scene_node_coords(node, &x, &y);

	if (scene_node_at_pixel(node, floor(lx), floor(ly), &node_data, x, y)) {
		if (nx) {
			*nx = node_data.rx;
		}
		if (ny) {
			*ny = node_data.ry;
		}
		return node_data.node;
	}

	return NULL;
}

static void query_transform(enum wl_output_transform transform, bool *swap_xy,
		bool *flip_x, bool *flip_y) {
	switch (transform) {
	case WL_OUTPUT_TRANSFORM_NORMAL:
		*swap_xy = false;
		*flip_x = false;
		*flip_y = false;
		break;
	case WL_OUTPUT_TRANSFORM_90:
		*swap_xy = true;
		*flip_x = false;
		*flip_y = true;
		break;
	case WL_OUTPUT_TRANSFORM_180:
		*swap_xy = false;
		*flip_x = true;
		*flip_y = true;
		break;
	case WL_OUTPUT_TRANSFORM_270:
		*swap_xy = true;
		*flip_x = true;
		*flip_y = false;
		break;
	case WL_OUTPUT_TRANSFORM_FLIPPED:
		*swap_xy = false;
		*flip_x = true;
		*flip_y = false;
		break;
	case WL_OUTPUT_TRANSFORM_FLIPPED_90:
		*swap_xy = true;
		*flip_x = false;
		*flip_y = false;
		break;
	case WL_OUTPUT_TRANSFORM_FLIPPED_180:
		*swap_xy = false;
		*flip_x = false;
		*flip_y = true;
		break;
	case WL_OUTPUT_TRANSFORM_FLIPPED_270:
		*swap_xy = true;
		*flip_x = true;
		*flip_y = true;
		break;
	default:
		wlr_log(WLR_ERROR, "query_transform(): Unknown transform type %d", transform);
		*swap_xy = false;
		*flip_x = false;
		*flip_y = false;
		break;
	}
}

struct render_list_entry {
	struct wlr_scene_node *node;
	bool highlight_transparent_region;
	double x, y;
};

static float get_luminance_multiplier(const struct wlr_color_luminances *src_lum,
		const struct wlr_color_luminances *dst_lum) {
	return (dst_lum->reference / src_lum->reference) * (src_lum->max / dst_lum->max);
}

/**
 * Like KWin's ColorPipeline::create: PQ content whose declared peak is above
 * the output's target peak (hdr_target_luminance.max, which the compositor
 * may override from the user's settings) gets its highlights compressed into
 * it. Content without metadata is left alone: games and mpv tone-map to the
 * target we advertise themselves. Units are the blend space, 1.0 = SDR white
 * (the PQ reference luminance). WLR_SCENE_NO_TONEMAP=1 disables it.
 */
static bool get_hdr_tone_map(const struct wlr_scene_buffer *scene_buffer,
		const struct wlr_output *output, struct wlr_render_tone_map *out) {
	static int disabled = -1;
	if (disabled < 0) {
		const char *env = getenv("WLR_SCENE_NO_TONEMAP");
		disabled = env != NULL && strcmp(env, "1") == 0;
	}
	const struct wlr_output_image_description *img_desc = output->image_description;
	if (disabled || img_desc == NULL ||
			img_desc->transfer_function != WLR_COLOR_TRANSFER_FUNCTION_ST2084_PQ ||
			scene_buffer->transfer_function != WLR_COLOR_TRANSFER_FUNCTION_ST2084_PQ) {
		return false;
	}
	// The same peak clients are told (wlr_color_management_v1: target
	// luminance is never below SDR white), so content that tone-maps to the
	// advertised target is not compressed a second time.
	float ref = wlr_color_get_pq_reference_luminance();
	float target = output->hdr_target_luminance.max;
	if (target <= 0) {
		return false;
	}
	target = fmaxf(target, ref);
	float peak = scene_buffer->content_peak;
	if (peak <= target * 1.001f) {
		return false;
	}
	*out = (struct wlr_render_tone_map){
		.knee = 0.75f * target / ref,
		.in_max = peak / ref,
		.out_max = target / ref,
		.bt2020_max = true,
	};
	return true;
}

/**
 * Like gamescope, interpret SDR content on an HDR output as having the display's
 * native primaries instead of sRGB ones. It's a saturation boost, not accuracy.
 * HDR content is left alone. Returns false if the content should be rendered as-is.
 */
static bool get_sdr_on_hdr_primaries(const struct wlr_scene_buffer *scene_buffer,
		const struct wlr_output *output, struct wlr_color_primaries *out) {
	switch (scene_buffer->transfer_function) {
	case 0:
	case WLR_COLOR_TRANSFER_FUNCTION_SRGB:
	case WLR_COLOR_TRANSFER_FUNCTION_GAMMA22:
	case WLR_COLOR_TRANSFER_FUNCTION_BT1886:
		break;
	default:
		return false;
	}
	if (scene_buffer->primaries != 0 &&
			scene_buffer->primaries != WLR_COLOR_NAMED_PRIMARIES_SRGB) {
		return false;
	}

	return output_get_sdr_gamut_primaries(output, out);
}

static int scene_blur_margin(const struct wlr_scene *scene) {
	// The lens samples up to strength * (1 + chroma) further in, plus the
	// magnification of up to half an output (1024 px covers 4K at scale 1)
	double lens = scene->blur.lens_strength * (1 + scene->blur.lens_chroma) +
		scene->blur.lens_magnify * 1024;
	int passes = scene->blur.lens_passes > scene->blur.passes ?
		scene->blur.lens_passes : scene->blur.passes;
	return ceil(2 * scene->blur.size * (1 << passes) + lens) + 1;
}

/*
 * Ext-background-effect regions come as bands of rectangles, the rounded
 * corners as rows of their own. Split the region into its connected parts and
 * take each as a rounded box: its extents, with as many rounded rows as come
 * before the first and after the last full-width row. Parts without a
 * full-width row aren't boxes and get no lens. Edges at the border of the
 * buffer are pushed out of it, there is nothing past them to bend around.
 *
 * The radius is the larger of the number of rounded rows and what the inset of
 * the first (or last) row implies: rasterizers round the rows near the end of
 * the arc to full width, so the row count alone reads radius 20 as 16.
 */
#define SCENE_BLUR_LENS_MAX_RECTS 8192

// At most once every 10 s: it runs for every lensed buffer on every frame
static void scene_blur_lens_log_limit(int rects_len, bool boxes) {
	static int64_t last_ms = -10000;
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	int64_t now_ms = timespec_to_msec(&now);
	if (now_ms - last_ms < 10000) {
		return;
	}
	last_ms = now_ms;
	if (rects_len > SCENE_BLUR_LENS_MAX_RECTS) {
		wlr_log(WLR_INFO, "blur lens: region has %d rectangles, more than %d: "
			"no lens on it", rects_len, SCENE_BLUR_LENS_MAX_RECTS);
	} else if (boxes) {
		wlr_log(WLR_INFO, "blur lens: region has more than %d parts, "
			"the rest get no lens", WLR_RENDER_BLUR_LENS_MAX);
	}
}

static float scene_blur_lens_radius_from_inset(int inset) {
	// Row centre 0.5 px in: inset = r - sqrt(r - 0.25), so r = i + 0.5 + sqrt(i)
	return inset > 0 ? inset + 0.5f + sqrtf(inset) : 0;
}

// The shell's glass tiles (ii GlassTile) draw continuous corners: from the
// nominal radius r and half the shorter side h, s = smoothstep(0.5, 1, r / h),
// the corner reaches e = r * (1.5 - 0.5 * s) along each edge with exponent
// 3.2 - 1.2 * s (a capsule stays a circle). Their blur region carries that
// shape as rows (inset rounded up, like subtract_rounded_corners).
static float scene_blur_lens_smoothstep(float a, float b, float x) {
	float t = (x - a) / (b - a);
	t = t < 0 ? 0 : t > 1 ? 1 : t;
	return t * t * (3 - 2 * t);
}

static void scene_blur_lens_squircle(float r, float half_min, float *extent,
		float *exponent) {
	r = r < half_min ? r : half_min;
	float s = scene_blur_lens_smoothstep(0.5f, 1.0f, r / half_min);
	float e = r * (1.5f - 0.5f * s);
	*extent = e < half_min ? e : half_min;
	*exponent = 3.2f - 1.2f * s;
}

// Inset of the first row of a corner reaching e px with that exponent
static int scene_blur_lens_first_inset(float e, float exponent) {
	float dy = e - 0.5f;
	if (dy <= 0) {
		return 0;
	}
	float u = e * powf(1 - powf(dy / e, exponent), 1 / exponent);
	return (int)ceilf(e - u - 1e-4f);
}

// Rows of rounded corner and the first row's inset: a squircle tile region,
// or not (then the exponent stays 2)
static void scene_blur_lens_corner_shape(int rows, int inset, float half_min,
		float *radius, float *exponent) {
	*exponent = 2;
	if (rows < 4 || rows > half_min) {
		return;
	}
	// The extent grows with r: find the r that gives these rows
	float lo = 0, hi = half_min, e = 0, n = 2;
	for (int i = 0; i < 24; i++) {
		float mid = (lo + hi) * 0.5f;
		scene_blur_lens_squircle(mid, half_min, &e, &n);
		if (e < rows) {
			lo = mid;
		} else {
			hi = mid;
		}
	}
	scene_blur_lens_squircle(hi, half_min, &e, &n);
	if (n < 2.05f) {
		return;
	}
	int squircle = scene_blur_lens_first_inset(rows, n);
	int circle = scene_blur_lens_first_inset(rows, 2);
	if (abs(inset - squircle) < abs(inset - circle)) {
		*radius = rows;
		*exponent = n;
	}
}

static void scene_blur_lens_boxes(const pixman_region32_t *region, int width,
		int height, struct wlr_render_blur_lens *lens) {
	int rects_len;
	const pixman_box32_t *rects = pixman_region32_rectangles(region, &rects_len);
	lens->boxes_len = 0;
	if (rects_len == 0) {
		return;
	}
	if (rects_len > SCENE_BLUR_LENS_MAX_RECTS) {
		scene_blur_lens_log_limit(rects_len, false);
		return;
	}
	int *parent = malloc(rects_len * sizeof(*parent));
	if (parent == NULL) {
		return;
	}
	for (int i = 0; i < rects_len; i++) {
		parent[i] = i;
	}
	for (int i = 0; i < rects_len; i++) {
		for (int j = i + 1; j < rects_len; j++) {
			bool below = rects[j].y1 == rects[i].y2;
			bool beside = rects[j].y1 == rects[i].y1 &&
				(rects[j].x1 == rects[i].x2 || rects[i].x1 == rects[j].x2);
			if (rects[j].y1 > rects[i].y2) {
				break;
			}
			if (!beside && !(below && rects[j].x1 < rects[i].x2 &&
					rects[i].x1 < rects[j].x2)) {
				continue;
			}
			int a = i, b = j;
			while (parent[a] != a) {
				a = parent[a];
			}
			while (parent[b] != b) {
				b = parent[b];
			}
			if (a != b) {
				parent[b > a ? b : a] = b > a ? a : b;
			}
		}
	}

	bool too_many = false;
	for (int root = 0; root < rects_len; root++) {
		if (parent[root] != root) {
			continue;
		}
		if (lens->boxes_len == WLR_RENDER_BLUR_LENS_MAX) {
			too_many = true;
			break;
		}
		pixman_box32_t ext = { INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN };
		for (int i = root; i < rects_len; i++) {
			int r = i;
			while (parent[r] != r) {
				r = parent[r];
			}
			if (r != root) {
				continue;
			}
			ext.x1 = rects[i].x1 < ext.x1 ? rects[i].x1 : ext.x1;
			ext.y1 = rects[i].y1 < ext.y1 ? rects[i].y1 : ext.y1;
			ext.x2 = rects[i].x2 > ext.x2 ? rects[i].x2 : ext.x2;
			ext.y2 = rects[i].y2 > ext.y2 ? rects[i].y2 : ext.y2;
		}
		int first_full = -1, last_full = -1;
		int top_inset = 0, bottom_inset = 0;
		for (int i = root; i < rects_len; i++) {
			int r = i;
			while (parent[r] != r) {
				r = parent[r];
			}
			if (r != root) {
				continue;
			}
			if (rects[i].y1 == ext.y1 && rects[i].x1 - ext.x1 > top_inset) {
				top_inset = rects[i].x1 - ext.x1;
			}
			if (rects[i].y2 == ext.y2 && rects[i].x1 - ext.x1 > bottom_inset) {
				bottom_inset = rects[i].x1 - ext.x1;
			}
			if (rects[i].x1 == ext.x1 && rects[i].x2 == ext.x2) {
				if (first_full < 0) {
					first_full = rects[i].y1;
				}
				last_full = rects[i].y2;
			}
		}
		if (first_full < 0) {
			continue;
		}
		int top = first_full - ext.y1, bottom = ext.y2 - last_full;
		float rows = top > bottom ? top : bottom;
		int inset = top_inset > bottom_inset ? top_inset : bottom_inset;
		float half_min = (ext.x2 - ext.x1 < ext.y2 - ext.y1 ?
			ext.x2 - ext.x1 : ext.y2 - ext.y1) * 0.5f;
		float squircle_radius = rows, exponent = 2;
		scene_blur_lens_corner_shape(rows, inset, half_min, &squircle_radius,
			&exponent);
		float from_inset = scene_blur_lens_radius_from_inset(
			top_inset > bottom_inset ? top_inset : bottom_inset);
		// Never more than the rounded rows allow
		if (from_inset > rows && from_inset < rows * 1.5f + 2) {
			rows = from_inset;
		}
		const int far = 1 << 16;
		lens->boxes[lens->boxes_len].x1 = ext.x1 <= 1 ? -far : ext.x1;
		lens->boxes[lens->boxes_len].y1 = ext.y1 <= 1 ? -far : ext.y1;
		lens->boxes[lens->boxes_len].x2 = ext.x2 >= width - 1 ? far : ext.x2;
		lens->boxes[lens->boxes_len].y2 = ext.y2 >= height - 1 ? far : ext.y2;
		lens->boxes[lens->boxes_len].radius = exponent > 2 ? squircle_radius : rows;
		lens->boxes[lens->boxes_len].exponent = exponent;
		lens->boxes_len++;
	}
	free(parent);
	if (too_many) {
		scene_blur_lens_log_limit(rects_len, true);
	}
}

static void subtract_rounded_corners(pixman_region32_t *region, const struct wlr_box *box,
		int radius, bool top) {
	for (int y = 0; y < radius; y++) {
		// How far the arc is from the box edge on this row
		double dy = radius - y - 0.5;
		int inset = ceil(radius - sqrt(radius * radius - dy * dy));
		int row = top ? box->y + y : box->y + box->height - 1 - y;
		pixman_region32_t corners;
		pixman_region32_init_rect(&corners, box->x, row, inset, 1);
		pixman_region32_union_rect(&corners, &corners,
			box->x + box->width - inset, row, inset, 1);
		pixman_region32_subtract(region, region, &corners);
		pixman_region32_fini(&corners);
	}
}

static void scene_buffer_render_blur(const struct wlr_scene_buffer *scene_buffer,
		const struct render_data *data, const struct render_list_entry *entry,
		const pixman_region32_t *render_region, const pixman_region32_t *translucent,
		const struct wlr_box *dst_box, double scale, int dx, int dy, bool workspace) {
	int passes = data->output->scene->blur.passes;
	if (scene_buffer->blur_lens && data->output->scene->blur.lens_passes > 0 &&
			!pixman_region32_empty(&scene_buffer->blur_region)) {
		passes = data->output->scene->blur.lens_passes;
	}
	if (passes <= 0 || scene_buffer->opacity <= 0 ||
			(!scene_buffer->blur && pixman_region32_empty(&scene_buffer->blur_region))) {
		return;
	}

	pixman_region32_t region;
	pixman_region32_init(&region);
	struct wlr_render_blur_lens lens = {0};
	const struct wlr_scene *scene = data->output->scene;
	if (!pixman_region32_empty(&scene_buffer->blur_region)) {
		pixman_region32_copy(&region, &scene_buffer->blur_region);
		pixman_region32_translate(&region, round(entry->x - data->logical.x),
			round(entry->y - data->logical.y));
		if (workspace) {
			scale_region(&region, scale, false);
			pixman_region32_translate(&region, dx, dy);
		}
		logical_to_buffer_coords(&region, data, false);
		// The whole shape, not just the part being rendered
		if (scene_buffer->blur_lens && scene->blur.lens_strength > 0 &&
				scene->blur.lens_width > 0) {
			scene_blur_lens_boxes(&region, data->output->output->width,
				data->output->output->height, &lens);
			lens.strength = scene->blur.lens_strength * data->scale;
			lens.width = scene->blur.lens_width * data->scale;
			lens.chroma = scene->blur.lens_chroma;
			lens.edge_light = scene->blur.lens_edge_light;
			lens.magnify = scene->blur.lens_magnify;
			lens.legibility = scene->blur.lens_legibility;
			lens.luma = scene->blur.lens_luma;
		}
		pixman_region32_intersect(&region, &region, render_region);
	}
	if (scene_buffer->blur) {
		pixman_region32_t rounded;
		pixman_region32_init(&rounded);
		pixman_region32_copy(&rounded, translucent);
		double radius_scale = data->scale * scale;
		subtract_rounded_corners(&rounded, dst_box,
			round(scene_buffer->radius_top * radius_scale), true);
		subtract_rounded_corners(&rounded, dst_box,
			round(scene_buffer->radius_bottom * radius_scale), false);
		pixman_region32_union(&region, &region, &rounded);
		pixman_region32_fini(&rounded);
	}

	if (!pixman_region32_empty(&region)) {
		wlr_render_pass_add_blur(data->render_pass, &(struct wlr_render_blur_options) {
			.clip = &region,
			.passes = passes,
			.size = data->output->scene->blur.size,
			.margin = scene_blur_margin(data->output->scene),
			.contrast = data->output->scene->blur.contrast,
			.brightness = data->output->scene->blur.brightness,
			.vibrancy = data->output->scene->blur.vibrancy,
			.noise = data->output->scene->blur.noise,
			.lens = lens.boxes_len > 0 ? &lens : NULL,
		});
	}
	pixman_region32_fini(&region);
}

/*
 * The shadow is a full rounded box under the window. Translucent windows would
 * show it, so only render the part outside of the window.
 */
static void scene_shadow_clip_window(pixman_region32_t *region,
		const struct wlr_scene_shadow *shadow, const struct render_data *data,
		const struct render_list_entry *entry, double scale, int dx, int dy,
		bool workspace, int radius_top, int radius_bottom) {
	const struct wlr_scene_decoration *decoration = shadow->decoration;
	// They are siblings
	struct wlr_fbox fbox = {
		.x = entry->x - data->logical.x + decoration->node.x - shadow->node.x,
		.y = entry->y - data->logical.y + decoration->node.y - shadow->node.y,
		.width = decoration->width,
		.height = decoration->height,
	};
	if (workspace) {
		fbox.x = ceil(fbox.x * scale + dx);
		fbox.y = ceil(fbox.y * scale + dy);
		fbox.width = ceil(fbox.width * scale);
		fbox.height = ceil(fbox.height * scale);
	}
	transform_output_box(&fbox, data);
	struct wlr_box box = {
		.x = round(fbox.x),
		.y = round(fbox.y),
		.width = round(fbox.width),
		.height = round(fbox.height),
	};

	pixman_region32_t window;
	pixman_region32_init_rect(&window, box.x, box.y, box.width, box.height);
	subtract_rounded_corners(&window, &box, radius_top, true);
	subtract_rounded_corners(&window, &box, radius_bottom, false);
	pixman_region32_subtract(region, region, &window);
	pixman_region32_fini(&window);
}

static void update_unboosted_region(struct wlr_scene_node *node, struct wlr_output *output,
		const pixman_region32_t *region) {
	// Borders and shadows are drawn over window content, they don't change
	// what it is
	if (node->type != WLR_SCENE_NODE_BUFFER) {
		return;
	}

	struct wlr_color_primaries primaries;
	if (get_sdr_on_hdr_primaries(wlr_scene_buffer_from_node(node), output, &primaries)) {
		pixman_region32_subtract(&output->unboosted_region, &output->unboosted_region, region);
	} else {
		pixman_region32_union(&output->unboosted_region, &output->unboosted_region, region);
	}
}

/**
 * A blurred surface is rendered from what's around it and under it. The blend
 * buffer holds the composited frame there, with everything above the surface
 * already in it, so all of that has to be rendered again from the bottom.
 */
static void expand_damage_for_blur(struct render_list_entry *list, int list_len,
		struct render_data *data, const struct wlr_buffer *buffer) {
	const struct wlr_scene *scene = data->output->scene;
	if (scene->blur.passes <= 0) {
		return;
	}
	int margin = scene_blur_margin(scene);

	// Twice, for blurred surfaces that overlap
	for (int pass = 0; pass < 2; pass++) {
		for (int i = 0; i < list_len; i++) {
			struct wlr_scene_node *node = list[i].node;
			if (node->type != WLR_SCENE_NODE_BUFFER) {
				continue;
			}
			struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_from_node(node);
			if (!scene_buffer->blur && pixman_region32_empty(&scene_buffer->blur_region)) {
				continue;
			}

			struct wlr_scene_workspace_data workspace_data;
			bool workspace = scene_cbs.workspace_data(node, &workspace_data);

			pixman_region32_t region;
			pixman_region32_init(&region);
			pixman_region32_copy(&region, &node->visible);
			pixman_region32_translate(&region, -data->logical.x, -data->logical.y);
			if (workspace) {
				scale_region(&region, workspace_data.scale, false);
				pixman_region32_translate(&region, workspace_data.x, workspace_data.y);
			}
			logical_to_buffer_coords(&region, data, true);
			wlr_region_expand(&region, &region, margin);
			pixman_region32_intersect_rect(&region, &region, 0, 0, buffer->width, buffer->height);

			pixman_region32_t touched;
			pixman_region32_init(&touched);
			pixman_region32_intersect(&touched, &region, &data->damage);
			if (!pixman_region32_empty(&touched)) {
				pixman_region32_union(&data->damage, &data->damage, &region);
			}
			pixman_region32_fini(&touched);
			pixman_region32_fini(&region);
		}
	}
}

static void scene_entry_render(struct render_list_entry *entry, const struct render_data *data) {
	struct wlr_scene_node *node = entry->node;

	struct wlr_scene_workspace_data workspace_data;
	bool workspace = scene_cbs.workspace_data(node, &workspace_data);
	double scale = workspace ? workspace_data.scale : 1.0;
	double dx = workspace ? workspace_data.x : 0;
	double dy = workspace ? workspace_data.y : 0;

	pixman_region32_t render_region;
	pixman_region32_init(&render_region);
	pixman_region32_copy(&render_region, &node->visible);
	pixman_region32_translate(&render_region, -data->logical.x, -data->logical.y);
	if (workspace) {
		pixman_region32_translate(&render_region, -workspace_data.wx, -workspace_data.wy);
		scale_region(&render_region, scale, false);
		pixman_region32_translate(&render_region, dx, dy);
		// Clip against "mini-workspace"
		pixman_region32_intersect_rect(&render_region, &render_region, dx, dy,
			workspace_data.width, workspace_data.height);
	}
	logical_to_buffer_coords(&render_region, data, true);
	pixman_region32_intersect(&render_region, &render_region, &data->damage);
	if (pixman_region32_empty(&render_region)) {
		pixman_region32_fini(&render_region);
		return;
	}
	update_unboosted_region(node, data->output->output, &render_region);
	double x = entry->x - data->logical.x;
	double y = entry->y - data->logical.y;

	struct wlr_fbox dst_fbox = {
		.x = x,
		.y = y,
	};
	scene_node_get_size(node, &dst_fbox.width, &dst_fbox.height);
	if (workspace) {
		dst_fbox.x = ceil((dst_fbox.x - workspace_data.wx) * scale + dx);
		dst_fbox.y = ceil((dst_fbox.y - workspace_data.wy) * scale + dy);
		dst_fbox.width = ceil(dst_fbox.width * scale);
		dst_fbox.height = ceil(dst_fbox.height * scale);
	}
	transform_output_box(&dst_fbox, data);

	pixman_region32_t opaque;
	pixman_region32_init(&opaque);
	scene_node_opaque_region(node, x, y, &opaque);
	if (workspace) {
		pixman_region32_translate(&opaque, -workspace_data.wx, -workspace_data.wy);
		scale_region(&opaque, scale, false);
		pixman_region32_translate(&opaque, dx, dy);
		pixman_region32_intersect_rect(&opaque, &opaque, dx, dy,
			workspace_data.width, workspace_data.height);
	}
	logical_to_buffer_coords(&opaque, data, false);
	pixman_region32_subtract(&opaque, &render_region, &opaque);

	struct wlr_box dst_box = {
		.x = round(dst_fbox.x),
		.y = round(dst_fbox.y),
		.width = round(dst_fbox.width),
		.height = round(dst_fbox.height)
	};

	switch (node->type) {
	case WLR_SCENE_NODE_TREE:
		assert(false);
		break;
	case WLR_SCENE_NODE_RECT:;
		struct wlr_scene_rect *scene_rect = wlr_scene_rect_from_node(node);

		wlr_render_pass_add_rect(data->render_pass, &(struct wlr_render_rect_options){
			.box = dst_box,
			.color = {
				.r = scene_rect->color[0],
				.g = scene_rect->color[1],
				.b = scene_rect->color[2],
				.a = scene_rect->color[3],
			},
			.clip = &render_region,
		});
		break;
	case WLR_SCENE_NODE_BUFFER:;
		struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_from_node(node);

		if (scene_buffer->is_single_pixel_buffer) {
			// Render the buffer as a rect, this is likely to be more efficient
			wlr_render_pass_add_rect(data->render_pass, &(struct wlr_render_rect_options){
				.box = dst_box,
				// Single-pixel buffer colours are premultiplied: scale all
				// four channels by the opacity, not only alpha (the Vulkan
				// renderer divides by alpha, so a fading-in buffer went white)
				.color = {
					.r = (float)scene_buffer->single_pixel_buffer_color[0] /
						(float)UINT32_MAX * scene_buffer->opacity,
					.g = (float)scene_buffer->single_pixel_buffer_color[1] /
						(float)UINT32_MAX * scene_buffer->opacity,
					.b = (float)scene_buffer->single_pixel_buffer_color[2] /
						(float)UINT32_MAX * scene_buffer->opacity,
					.a = (float)scene_buffer->single_pixel_buffer_color[3] /
						(float)UINT32_MAX * scene_buffer->opacity,
				},
				.clip = &render_region,
			});
			break;
		}

		struct wlr_texture *texture = scene_buffer_get_texture(scene_buffer,
			data->output->output->renderer);
		if (texture == NULL) {
			scene_output_damage(data->output, &render_region);
			break;
		}

		enum wl_output_transform transform =
			wlr_output_transform_invert(scene_buffer->transform);
		transform = wlr_output_transform_compose(transform, data->transform);

		struct wlr_color_primaries primaries = {0};
		bool has_primaries = false;
		if (get_sdr_on_hdr_primaries(scene_buffer, data->output->output, &primaries)) {
			has_primaries = true;
		} else if (scene_buffer->primaries != 0) {
			wlr_color_primaries_from_named(&primaries, scene_buffer->primaries);
			has_primaries = true;
		}

		struct wlr_color_luminances src_lum, srgb_lum;
		wlr_color_transfer_function_get_default_luminance(
			scene_buffer->transfer_function, &src_lum);
		wlr_color_transfer_function_get_default_luminance(
			WLR_COLOR_TRANSFER_FUNCTION_SRGB, &srgb_lum);
		float luminance_multiplier = get_luminance_multiplier(&src_lum, &srgb_lum);

		struct wlr_render_tone_map tone_map;
		bool use_tone_map = get_hdr_tone_map(scene_buffer, data->output->output, &tone_map);

		scene_buffer_render_blur(scene_buffer, data, entry, &render_region, &opaque,
			&dst_box, scale, dx, dy, workspace);

		bool swap_xy, flip_x, flip_y;
		query_transform(data->transform, &swap_xy, &flip_x, &flip_y);
		wlr_render_pass_add_texture(data->render_pass, &(struct wlr_render_texture_options) {
			.swap_xy = swap_xy,
			.flip_x = flip_x,
			.flip_y = flip_y,
			.radius_top = round(scene_buffer->radius_top * data->scale * scale),
			.radius_bottom = round(scene_buffer->radius_bottom * data->scale * scale),
			.texture = texture,
			.src_box = scene_buffer->src_box,
			.dst_box = dst_box,
			.transform = transform,
			.clip = &render_region,
			.alpha = &scene_buffer->opacity,
			.filter_mode = scene_buffer->filter_mode,
			.blend_mode = !data->output->scene->calculate_visibility ||
					!pixman_region32_empty(&opaque) ?
				WLR_RENDER_BLEND_MODE_PREMULTIPLIED : WLR_RENDER_BLEND_MODE_NONE,
			.transfer_function = scene_buffer->transfer_function,
			.primaries = has_primaries ? &primaries : NULL,
			.color_encoding = scene_buffer->color_encoding,
			.color_range = scene_buffer->color_range,
			.luminance_multiplier = &luminance_multiplier,
			.tone_map = use_tone_map ? &tone_map : NULL,
			.wait_timeline = scene_buffer->wait_timeline,
			.wait_point = scene_buffer->wait_point,
		});

		struct wlr_scene_output_sample_event sample_event = {
			.output = data->output,
			.direct_scanout = false,
			.release_timeline = data->output->in_timeline,
			.release_point = data->output->in_point,
		};
		wl_signal_emit_mutable(&scene_buffer->events.output_sample, &sample_event);

		if (entry->highlight_transparent_region) {
			wlr_render_pass_add_rect(data->render_pass, &(struct wlr_render_rect_options){
				.box = dst_box,
				.color = { .r = 0, .g = 0.3, .b = 0, .a = 0.3 },
				.clip = &opaque,
			});
		}

		break;
	case WLR_SCENE_NODE_DECORATION: {
		struct wlr_scene_decoration *scene_decoration = wlr_scene_decoration_from_node(node);
		struct wlr_object *object = scene_decoration_get_object(scene_decoration,
			data->output->output->renderer);
		bool swap_xy, flip_x, flip_y;
		query_transform(data->transform, &swap_xy, &flip_x, &flip_y);
		wlr_render_pass_add_decoration(data->render_pass, &(struct wlr_render_decoration_options){
			.box = dst_box,
			.clip = &render_region,
			.swap_xy = swap_xy,
			.flip_x = flip_x,
			.flip_y = flip_y,
			.object = object,
			.border = scene_decoration->border,
			.border_radius = round(scene_decoration->border_radius * data->scale * scale),
			.border_width = fmax(1.0, round(scene_decoration->border_width * data->scale * scale)),
			.border_top_color = {
				.r = scene_decoration->border_top_color[0],
				.g = scene_decoration->border_top_color[1],
				.b = scene_decoration->border_top_color[2],
				.a = scene_decoration->border_top_color[3],
			},
			.border_bottom_color = {
				.r = scene_decoration->border_bottom_color[0],
				.g = scene_decoration->border_bottom_color[1],
				.b = scene_decoration->border_bottom_color[2],
				.a = scene_decoration->border_bottom_color[3],
			},
			.border_left_color = {
				.r = scene_decoration->border_left_color[0],
				.g = scene_decoration->border_left_color[1],
				.b = scene_decoration->border_left_color[2],
				.a = scene_decoration->border_left_color[3],
			},
			.border_right_color = {
				.r = scene_decoration->border_right_color[0],
				.g = scene_decoration->border_right_color[1],
				.b = scene_decoration->border_right_color[2],
				.a = scene_decoration->border_right_color[3],
			},
			.title_bar = scene_decoration->title_bar,
			.title_bar_height = scene_decoration->title_bar_height * data->scale * scale,
			.title_bar_border_radius = scene_decoration->title_bar_border_radius * data->scale * scale,
			.title_bar_color = {
				.r = scene_decoration->title_bar_color[0],
				.g = scene_decoration->title_bar_color[1],
				.b = scene_decoration->title_bar_color[2],
				.a = scene_decoration->title_bar_color[3],
			},
			.dim = scene_decoration->dim,
			.dim_color = {
				.r = scene_decoration->dim_color[0],
				.g = scene_decoration->dim_color[1],
				.b = scene_decoration->dim_color[2],
				.a = scene_decoration->dim_color[3],
			},
		});
		break;
	}
	case WLR_SCENE_NODE_SHADOW: {
		struct wlr_scene_shadow *scene_shadow = scene_shadow_from_node(node);
		struct wlr_object *object = scene_shadow_get_object(scene_shadow,
			data->output->output->renderer);
		bool swap_xy, flip_x, flip_y;
		query_transform(data->transform, &swap_xy, &flip_x, &flip_y);
		int radius_top = round((scene_shadow->decoration->title_bar ?
			scene_shadow->decoration->title_bar_border_radius :
			scene_shadow->decoration->border_radius) * data->scale * scale);
		int radius_bottom = round(scene_shadow->decoration->border_radius * data->scale * scale);
		scene_shadow_clip_window(&render_region, scene_shadow, data, entry, scale, dx, dy,
			workspace, radius_top, radius_bottom);
		if (pixman_region32_empty(&render_region)) {
			break;
		}
		wlr_render_pass_add_shadow(data->render_pass, &(struct wlr_render_shadow_options){
			.box = dst_box,
			.clip = &render_region,
			.object = object,
			.swap_xy = swap_xy,
			.flip_x = flip_x,
			.flip_y = flip_y,
			.radius_top = radius_top,
			.radius_bottom = radius_bottom,
			.enabled = scene_shadow->enabled,
			.blur = scene_shadow->blur,
			.color = {
				.r = scene_shadow->color[0],
				.g = scene_shadow->color[1],
				.b = scene_shadow->color[2],
				.a = scene_shadow->color[3],
			},
		});
		break;
	}
	}

	pixman_region32_fini(&opaque);
	pixman_region32_fini(&render_region);
}

static void scene_handle_linux_dmabuf_v1_destroy(struct wl_listener *listener,
		void *data) {
	struct wlr_scene *scene =
		wl_container_of(listener, scene, linux_dmabuf_v1_destroy);
	wl_list_remove(&scene->linux_dmabuf_v1_destroy.link);
	wl_list_init(&scene->linux_dmabuf_v1_destroy.link);
	scene->linux_dmabuf_v1 = NULL;
}

void wlr_scene_set_linux_dmabuf_v1(struct wlr_scene *scene,
		struct wlr_linux_dmabuf_v1 *linux_dmabuf_v1) {
	assert(scene->linux_dmabuf_v1 == NULL);
	scene->linux_dmabuf_v1 = linux_dmabuf_v1;
	scene->linux_dmabuf_v1_destroy.notify = scene_handle_linux_dmabuf_v1_destroy;
	wl_signal_add(&linux_dmabuf_v1->events.destroy, &scene->linux_dmabuf_v1_destroy);
}

static void scene_handle_gamma_control_manager_v1_set_gamma(struct wl_listener *listener,
		void *data) {
	const struct wlr_gamma_control_manager_v1_set_gamma_event *event = data;
	struct wlr_scene *scene =
		wl_container_of(listener, scene, gamma_control_manager_v1_set_gamma);
	struct wlr_scene_output *output = wlr_scene_get_scene_output(scene, event->output);
	if (!output) {
		// this scene might not own this output.
		return;
	}

	output->gamma_lut_changed = true;
	output->gamma_lut = event->control;
	wlr_color_transform_unref(output->gamma_lut_color_transform);
	output->gamma_lut_color_transform = wlr_gamma_control_v1_get_color_transform(event->control);
	wlr_output_schedule_frame(output->output);
}

static void scene_handle_gamma_control_manager_v1_destroy(struct wl_listener *listener,
		void *data) {
	struct wlr_scene *scene =
		wl_container_of(listener, scene, gamma_control_manager_v1_destroy);
	wl_list_remove(&scene->gamma_control_manager_v1_destroy.link);
	wl_list_init(&scene->gamma_control_manager_v1_destroy.link);
	wl_list_remove(&scene->gamma_control_manager_v1_set_gamma.link);
	wl_list_init(&scene->gamma_control_manager_v1_set_gamma.link);
	scene->gamma_control_manager_v1 = NULL;

	struct wlr_scene_output *output;
	wl_list_for_each(output, &scene->outputs, link) {
		output->gamma_lut_changed = false;
		output->gamma_lut = NULL;
		wlr_color_transform_unref(output->gamma_lut_color_transform);
		output->gamma_lut_color_transform = NULL;
	}
}

void wlr_scene_set_gamma_control_manager_v1(struct wlr_scene *scene,
	    struct wlr_gamma_control_manager_v1 *gamma_control) {
	assert(scene->gamma_control_manager_v1 == NULL);
	scene->gamma_control_manager_v1 = gamma_control;

	scene->gamma_control_manager_v1_destroy.notify =
		scene_handle_gamma_control_manager_v1_destroy;
	wl_signal_add(&gamma_control->events.destroy, &scene->gamma_control_manager_v1_destroy);
	scene->gamma_control_manager_v1_set_gamma.notify =
		scene_handle_gamma_control_manager_v1_set_gamma;
	wl_signal_add(&gamma_control->events.set_gamma, &scene->gamma_control_manager_v1_set_gamma);
}

static void scene_handle_color_manager_v1_destroy(struct wl_listener *listener, void *data) {
	struct wlr_scene *scene = wl_container_of(listener, scene, color_manager_v1_destroy);
	wl_list_remove(&scene->color_manager_v1_destroy.link);
	wl_list_init(&scene->color_manager_v1_destroy.link);
	scene->color_manager_v1 = NULL;
}

void wlr_scene_set_color_manager_v1(struct wlr_scene *scene, struct wlr_color_manager_v1 *manager) {
	assert(scene->color_manager_v1 == NULL);
	scene->color_manager_v1 = manager;

	scene->color_manager_v1_destroy.notify = scene_handle_color_manager_v1_destroy;
	wl_signal_add(&manager->events.destroy, &scene->color_manager_v1_destroy);
}

static void scene_output_handle_destroy(struct wlr_addon *addon) {
	struct wlr_scene_output *scene_output =
		wl_container_of(addon, scene_output, addon);
	wlr_scene_output_destroy(scene_output);
}

static const struct wlr_addon_interface output_addon_impl = {
	.name = "wlr_scene_output",
	.destroy = scene_output_handle_destroy,
};

static void scene_node_output_update(struct wlr_scene_node *node,
		struct wl_list *outputs, struct wlr_scene_output *ignore,
		struct wlr_scene_output *force) {
	if (node->type == WLR_SCENE_NODE_TREE) {
		struct wlr_scene_tree *scene_tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each(child, &scene_tree->children, link) {
			scene_node_output_update(child, outputs, ignore, force);
		}
		return;
	}

	update_node_update_outputs(node, outputs, ignore, force);
}

static void scene_output_update_geometry(struct wlr_scene_output *scene_output,
		bool force_update) {
	scene_output_damage_whole(scene_output);

	scene_node_output_update(&scene_output->scene->tree.node,
			&scene_output->scene->outputs, NULL, force_update ? scene_output : NULL);
}

static void scene_output_handle_commit(struct wl_listener *listener, void *data) {
	struct wlr_scene_output *scene_output = wl_container_of(listener,
		scene_output, output_commit);
	struct wlr_output_event_commit *event = data;
	const struct wlr_output_state *state = event->state;

	// if the output has been committed with a certain damage, we know that region
	// will be acknowledged by the backend so we don't need to keep track of it
	// anymore
	if (state->committed & WLR_OUTPUT_STATE_BUFFER) {
		if (state->committed & WLR_OUTPUT_STATE_DAMAGE) {
			pixman_region32_subtract(&scene_output->pending_commit_damage,
				&scene_output->pending_commit_damage, &state->damage);
		} else {
			pixman_region32_fini(&scene_output->pending_commit_damage);
			pixman_region32_init(&scene_output->pending_commit_damage);
		}
	}

	// IMAGE_DESCRIPTION: re-run outputs_update so surfaces get a new
	// preferred image description when HDR is toggled on this output.
	bool force_update = state->committed & (
		WLR_OUTPUT_STATE_TRANSFORM |
		WLR_OUTPUT_STATE_SCALE |
		WLR_OUTPUT_STATE_SUBPIXEL |
		WLR_OUTPUT_STATE_IMAGE_DESCRIPTION);

	if (force_update || state->committed & (WLR_OUTPUT_STATE_MODE |
			WLR_OUTPUT_STATE_ENABLED)) {
		scene_output_update_geometry(scene_output, force_update);
	}

	if (scene_output->scene->debug_damage_option == WLR_SCENE_DEBUG_DAMAGE_HIGHLIGHT &&
			!wl_list_empty(&scene_output->damage_highlight_regions)) {
		wlr_output_schedule_frame(scene_output->output);
	}

	// Next time the output is enabled, try to re-apply the gamma LUT
	if (scene_output->scene->gamma_control_manager_v1 &&
			(state->committed & WLR_OUTPUT_STATE_ENABLED) &&
			!scene_output->output->enabled) {
		scene_output->gamma_lut_changed = true;
	}
}

static void scene_output_handle_damage(struct wl_listener *listener, void *data) {
	struct wlr_scene_output *scene_output = wl_container_of(listener,
		scene_output, output_damage);
	struct wlr_output *output = scene_output->output;
	struct wlr_output_event_damage *event = data;

	int width, height;
	wlr_output_transformed_resolution(output, &width, &height);

	pixman_region32_t damage;
	pixman_region32_init(&damage);
	pixman_region32_copy(&damage, event->damage);
	wlr_region_transform(&damage, &damage,
		wlr_output_transform_invert(output->transform), width, height);
	scene_output_damage(scene_output, &damage);
	pixman_region32_fini(&damage);
}

static void scene_output_handle_needs_frame(struct wl_listener *listener, void *data) {
	struct wlr_scene_output *scene_output = wl_container_of(listener,
		scene_output, output_needs_frame);
	wlr_output_schedule_frame(scene_output->output);
}

struct wlr_scene_output *wlr_scene_output_create(struct wlr_scene *scene,
		struct wlr_output *output) {
	struct wlr_scene_output *scene_output = calloc(1, sizeof(*scene_output));
	if (scene_output == NULL) {
		return NULL;
	}

	scene_output->output = output;
	scene_output->scene = scene;
	for (int i = 0; i < 3; i++) {
		scene_output->prev_hdr_gamma_factors[i] = 1.0f;
		scene_output->seen_hdr_gamma_factors[i] = 1.0f;
	}
	scene_output->zoom = 1.0f;
	wlr_addon_init(&scene_output->addon, &output->addons, scene, &output_addon_impl);

	wlr_damage_ring_init(&scene_output->damage_ring);
	pixman_region32_init(&scene_output->pending_commit_damage);
	wl_list_init(&scene_output->damage_highlight_regions);

	int prev_output_index = -1;
	struct wl_list *prev_output_link = &scene->outputs;

	struct wlr_scene_output *current_output;
	wl_list_for_each(current_output, &scene->outputs, link) {
		if (prev_output_index + 1 != current_output->index) {
			break;
		}

		prev_output_index = current_output->index;
		prev_output_link = &current_output->link;
	}

	int drm_fd = wlr_backend_get_drm_fd(output->backend);
	if (drm_fd >= 0 && output->backend->features.timeline &&
			output->renderer != NULL && output->renderer->features.timeline) {
		scene_output->in_timeline = wlr_drm_syncobj_timeline_create(drm_fd);
		scene_output->out_timeline = wlr_drm_syncobj_timeline_create(drm_fd);
		if (scene_output->in_timeline == NULL || scene_output->out_timeline == NULL) {
			wlr_drm_syncobj_timeline_unref(scene_output->in_timeline);
			wlr_drm_syncobj_timeline_unref(scene_output->out_timeline);
			return NULL;
		}
	}

	scene_output->index = prev_output_index + 1;
	assert(scene_output->index < 64);
	wl_list_insert(prev_output_link, &scene_output->link);

	wl_signal_init(&scene_output->events.destroy);

	scene_output->output_commit.notify = scene_output_handle_commit;
	wl_signal_add(&output->events.commit, &scene_output->output_commit);

	scene_output->output_damage.notify = scene_output_handle_damage;
	wl_signal_add(&output->events.damage, &scene_output->output_damage);

	scene_output->output_needs_frame.notify = scene_output_handle_needs_frame;
	wl_signal_add(&output->events.needs_frame, &scene_output->output_needs_frame);

	scene_output_update_geometry(scene_output, false);

	return scene_output;
}

static void highlight_region_destroy(struct highlight_region *damage) {
	wl_list_remove(&damage->link);
	pixman_region32_fini(&damage->region);
	free(damage);
}

void wlr_scene_output_destroy(struct wlr_scene_output *scene_output) {
	if (scene_output == NULL) {
		return;
	}

	wl_signal_emit_mutable(&scene_output->events.destroy, NULL);

	scene_node_output_update(&scene_output->scene->tree.node,
		&scene_output->scene->outputs, scene_output, NULL);

	assert(wl_list_empty(&scene_output->events.destroy.listener_list));

	struct highlight_region *damage, *tmp_damage;
	wl_list_for_each_safe(damage, tmp_damage, &scene_output->damage_highlight_regions, link) {
		highlight_region_destroy(damage);
	}

	wlr_addon_finish(&scene_output->addon);
	wlr_damage_ring_finish(&scene_output->damage_ring);
	pixman_region32_fini(&scene_output->pending_commit_damage);
	wl_list_remove(&scene_output->link);
	wl_list_remove(&scene_output->output_commit.link);
	wl_list_remove(&scene_output->output_damage.link);
	wl_list_remove(&scene_output->output_needs_frame.link);
	if (scene_output->in_timeline != NULL) {
		wlr_drm_syncobj_timeline_signal(scene_output->in_timeline, UINT64_MAX);
		wlr_drm_syncobj_timeline_unref(scene_output->in_timeline);
	}
	if (scene_output->out_timeline != NULL) {
		wlr_drm_syncobj_timeline_signal(scene_output->out_timeline, UINT64_MAX);
		wlr_drm_syncobj_timeline_unref(scene_output->out_timeline);
	}
	wlr_color_transform_unref(scene_output->gamma_lut_color_transform);
	wlr_color_transform_unref(scene_output->prev_gamma_lut_color_transform);
	wlr_color_transform_unref(scene_output->prev_supplied_color_transform);
	wlr_color_transform_unref(scene_output->combined_color_transform);
	wl_array_release(&scene_output->render_list);
	free(scene_output);
}

struct wlr_scene_output *wlr_scene_get_scene_output(struct wlr_scene *scene,
		struct wlr_output *output) {
	struct wlr_addon *addon =
		wlr_addon_find(&output->addons, scene, &output_addon_impl);
	if (addon == NULL) {
		return NULL;
	}
	struct wlr_scene_output *scene_output =
		wl_container_of(addon, scene_output, addon);
	return scene_output;
}

void wlr_scene_output_set_zoom(struct wlr_scene_output *scene_output,
		float zoom, double view_x, double view_y) {
	if (!(zoom > 1.0f)) {
		zoom = 1.0f;
		view_x = view_y = 0;
	}
	if (zoom == scene_output->zoom && view_x == scene_output->zoom_x &&
			view_y == scene_output->zoom_y) {
		return;
	}
	scene_output->zoom = zoom;
	scene_output->zoom_x = view_x;
	scene_output->zoom_y = view_y;
	scene_output_damage_whole(scene_output);
}

void wlr_scene_output_set_position(struct wlr_scene_output *scene_output,
		int lx, int ly) {
	if (scene_output->x == lx && scene_output->y == ly) {
		return;
	}

	scene_output->x = lx;
	scene_output->y = ly;

	scene_output_update_geometry(scene_output, false);
}

static bool scene_node_invisible(struct wlr_scene_node *node) {
	if (node->type == WLR_SCENE_NODE_TREE) {
		return true;
	} else if (node->type == WLR_SCENE_NODE_RECT) {
		struct wlr_scene_rect *rect = wlr_scene_rect_from_node(node);

		return rect->color[3] == 0.f;
	} else if (node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_buffer *buffer = wlr_scene_buffer_from_node(node);

		return buffer->buffer == NULL && buffer->texture == NULL;
	} else if (node->type == WLR_SCENE_NODE_DECORATION) {
		struct wlr_scene_decoration *decoration = wlr_scene_decoration_from_node(node);
		if (decoration->title_bar && decoration->title_bar_color[3] != 0.f) {
			return false;
		}
		if (decoration->dim && decoration->dim_color[3] != 0.f) {
			return false;
		}
		if (decoration->border) {
			if (decoration->border_width <= 0.0 ||
				(decoration->border_top_color[3] == 0.f && decoration->border_bottom_color[3] == 0.f &&
				 decoration->border_left_color[3] == 0.f && decoration->border_right_color[3] == 0.f)) {
				return true;
			} else {
				return false;
			}
		} else {
			return true;
		}
	} else if (node->type == WLR_SCENE_NODE_SHADOW) {
		struct wlr_scene_shadow *shadow = scene_shadow_from_node(node);
		if (shadow->color[3] == 0.f || !shadow->enabled) {
			return true;
		}
	}

	return false;
}

struct render_list_constructor_data {
	struct wlr_box box;
	struct wl_array *render_list;
	bool calculate_visibility;
	bool highlight_transparent_region;
	bool fractional_scale;
};

static bool scene_buffer_is_black_opaque(struct wlr_scene_buffer *scene_buffer) {
	return scene_buffer->is_single_pixel_buffer &&
		scene_buffer->single_pixel_buffer_color[0] == 0 &&
		scene_buffer->single_pixel_buffer_color[1] == 0 &&
		scene_buffer->single_pixel_buffer_color[2] == 0 &&
		scene_buffer->single_pixel_buffer_color[3] == UINT32_MAX &&
		scene_buffer->opacity == 1.0;
}

static bool construct_render_list_iterator(struct wlr_scene_node *node,
		double lx, double ly, void *_data) {
	struct render_list_constructor_data *data = _data;

	if (scene_node_invisible(node)) {
		return false;
	}

	// While rendering, the background should always be black. If we see a
	// black rect, we can ignore rendering everything under the rect, and
	// unless fractional scale is used even the rect itself (to avoid running
	// into issues regarding damage region expansion).
	if (node->type == WLR_SCENE_NODE_RECT && data->calculate_visibility &&
			(!data->fractional_scale || data->render_list->size == 0)) {
		struct wlr_scene_rect *rect = wlr_scene_rect_from_node(node);
		float *black = (float[4]){ 0.f, 0.f, 0.f, 1.f };

		if (memcmp(rect->color, black, sizeof(float) * 4) == 0) {
			return false;
		}
	}

	// Apply the same special-case to black opaque single-pixel buffers
	if (node->type == WLR_SCENE_NODE_BUFFER && data->calculate_visibility &&
			(!data->fractional_scale || data->render_list->size == 0)) {
		struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_from_node(node);

		if (scene_buffer_is_black_opaque(scene_buffer)) {
			return false;
		}
	}

	pixman_region32_t intersection;
	pixman_region32_init(&intersection);
	pixman_region32_intersect_rect(&intersection, &node->visible,
			data->box.x, data->box.y,
			round(data->box.width), round(data->box.height));
	if (pixman_region32_empty(&intersection)) {
		pixman_region32_fini(&intersection);
		return false;
	}

	pixman_region32_fini(&intersection);

	struct render_list_entry *entry = wl_array_add(data->render_list, sizeof(*entry));
	if (!entry) {
		return false;
	}

	*entry = (struct render_list_entry){
		.node = node,
		.x = lx,
		.y = ly,
		.highlight_transparent_region = data->highlight_transparent_region,
	};

	return false;
}

static void scene_buffer_send_dmabuf_feedback(const struct wlr_scene *scene,
		struct wlr_scene_buffer *scene_buffer,
		const struct wlr_linux_dmabuf_feedback_v1_init_options *options) {
	if (!scene->linux_dmabuf_v1) {
		return;
	}

	struct wlr_scene_surface *surface = wlr_scene_surface_try_from_buffer(scene_buffer);
	if (!surface) {
		return;
	}

	// compare to the previous options so that we don't send
	// duplicate feedback events.
	if (memcmp(options, &scene_buffer->prev_feedback_options, sizeof(*options)) == 0) {
		return;
	}

	scene_buffer->prev_feedback_options = *options;

	struct wlr_linux_dmabuf_feedback_v1 feedback = {0};
	if (!wlr_linux_dmabuf_feedback_v1_init_with_options(&feedback, options)) {
		return;
	}

	enum wl_output_transform preferred_buffer_transform = WL_OUTPUT_TRANSFORM_NORMAL;
	if (options->scanout_primary_output != NULL) {
		preferred_buffer_transform = options->scanout_primary_output->transform;
	}

	// TODO: also send wl_surface.preferred_buffer_transform when running with
	// pure software rendering
	wlr_surface_set_preferred_buffer_transform(surface->surface, preferred_buffer_transform);
	wlr_linux_dmabuf_v1_set_surface_feedback(scene->linux_dmabuf_v1,
		surface->surface, &feedback);

	wlr_linux_dmabuf_feedback_v1_finish(&feedback);
}

static bool color_management_is_scanout_allowed(const struct wlr_output_image_description *img_desc,
		const struct wlr_scene_buffer *buffer) {
	// Disallow scanout if the output has colorimetry information but buffer
	// doesn't; allow it only if the output also lacks it.
	if (buffer->transfer_function == 0 && buffer->primaries == 0) {
		return img_desc == NULL;
	}

	// If the output has colorimetry information, the buffer must match it for
	// direct scanout to be allowed.
	if (img_desc != NULL) {
		return img_desc->transfer_function == buffer->transfer_function &&
				img_desc->primaries == buffer->primaries;
	}
	// If the output doesn't have colorimetry image description set, we can only
	// scan out buffers with default colorimetry (gamma2.2 transfer and sRGB
	// primaries) used in wlroots.
	return buffer->transfer_function == WLR_COLOR_TRANSFER_FUNCTION_GAMMA22 &&
			buffer->primaries == WLR_COLOR_NAMED_PRIMARIES_SRGB;
}

/**
 * For an SDR buffer on a PQ output, compute the conversion the composited
 * path would do (see the texture and output passes) so that the display
 * hardware can do it through the plane colour pipeline instead:
 * EOTF -> x multiplier (PQ 125 units, 1.0 = 80 nits) -> primaries -> PQ.
 */
static bool scene_buffer_get_sdr_to_pq(const struct wlr_scene_buffer *buffer,
		const struct wlr_output *output,
		const struct wlr_output_image_description *img_desc,
		const float *night_light, const float *color_filter,
		struct wlr_output_buffer_color *out) {
	if (img_desc == NULL ||
			img_desc->transfer_function != WLR_COLOR_TRANSFER_FUNCTION_ST2084_PQ) {
		return false;
	}
	enum wlr_color_transfer_function tf = buffer->transfer_function;
	if (tf == 0) {
		tf = WLR_COLOR_TRANSFER_FUNCTION_GAMMA22; // same default as the renderer
	}
	if (tf != WLR_COLOR_TRANSFER_FUNCTION_GAMMA22 &&
			tf != WLR_COLOR_TRANSFER_FUNCTION_SRGB) {
		return false;
	}
	if (buffer->primaries != 0 && buffer->primaries != WLR_COLOR_NAMED_PRIMARIES_SRGB) {
		return false;
	}
	if (buffer->color_encoding != WLR_COLOR_ENCODING_NONE &&
			buffer->color_encoding != WLR_COLOR_ENCODING_IDENTITY) {
		return false; // YUV
	}

	struct wlr_color_primaries src, dst;
	if (!get_sdr_on_hdr_primaries(buffer, output, &src)) {
		wlr_color_primaries_from_named(&src, WLR_COLOR_NAMED_PRIMARIES_SRGB);
	}
	wlr_color_primaries_from_named(&dst, img_desc->primaries);

	struct wlr_color_luminances src_lum, srgb_lum, dst_lum;
	wlr_color_transfer_function_get_default_luminance(tf, &src_lum);
	wlr_color_transfer_function_get_default_luminance(
		WLR_COLOR_TRANSFER_FUNCTION_SRGB, &srgb_lum);
	wlr_color_transfer_function_get_default_luminance(
		img_desc->transfer_function, &dst_lum);
	// Texture pass, then output pass; the output pass's value is in PQ units
	// where 1.0 = 10000 nits, so x125 for the PQ 125 scale.
	float multiplier = get_luminance_multiplier(&src_lum, &srgb_lum) *
		get_luminance_multiplier(&srgb_lum, &dst_lum) * 125.0f;

	*out = (struct wlr_output_buffer_color){
		.sdr_to_pq = true,
		.eotf = tf,
		.multiplier = multiplier,
	};
	if (night_light == NULL && color_filter == NULL) {
		wlr_color_primaries_transform_absolute_colorimetric(&src, &dst, out->matrix);
		return true;
	}

	// Night light / colour filter: the same chain as composition, the
	// texture pass to sRGB then the output pass (native->dst *
	// diag(factors) * sRGB->native, times the filter in linear sRGB; see
	// scene_output_combine_color_transforms)
	struct wlr_color_primaries srgb;
	wlr_color_primaries_from_named(&srgb, WLR_COLOR_NAMED_PRIMARIES_SRGB);
	float src_to_srgb[9], output_pass[9];
	wlr_color_primaries_transform_absolute_colorimetric(&src, &srgb, src_to_srgb);
	if (night_light != NULL) {
		const struct wlr_color_primaries *native =
			output->default_primaries != NULL ? output->default_primaries : &srgb;
		float to_native[9], from_native[9], scaled[9];
		wlr_color_primaries_transform_absolute_colorimetric(&srgb, native, to_native);
		wlr_color_primaries_transform_absolute_colorimetric(native, &dst, from_native);
		for (int i = 0; i < 9; i++) {
			scaled[i] = to_native[i] * night_light[i / 3];
		}
		wlr_matrix_multiply(output_pass, from_native, scaled);
	} else {
		wlr_color_primaries_transform_absolute_colorimetric(&srgb, &dst, output_pass);
	}
	if (color_filter != NULL) {
		float filtered[9];
		wlr_matrix_multiply(filtered, output_pass, color_filter);
		memcpy(output_pass, filtered, sizeof(output_pass));
	}
	wlr_matrix_multiply(out->matrix, output_pass, src_to_srgb);
	return true;
}

/*
 * Whether a render list entry is a buffer covering the whole output, i.e. a
 * fullscreen surface with nothing else visible on the output.
 */
static bool scene_entry_covers_output(const struct render_list_entry *entry,
		const struct wlr_scene_output *scene_output) {
	if (entry->node->type != WLR_SCENE_NODE_BUFFER) {
		return false;
	}
	double width, height;
	int output_width, output_height;
	scene_node_get_size(entry->node, &width, &height);
	wlr_output_effective_resolution(scene_output->output, &output_width, &output_height);
	return round(entry->x - scene_output->x) == 0 &&
		round(entry->y - scene_output->y) == 0 &&
		round(width) == output_width && round(height) == output_height;
}

enum scene_direct_scanout_result {
	// This scene node is not a candidate for scanout
	SCANOUT_INELIGIBLE,

	// This scene node is a candidate for scanout, but is currently
	// incompatible due to e.g. buffer mismatch, and if possible we'd like to
	// resolve this incompatibility.
	SCANOUT_CANDIDATE,

	// Scanout is successful.
	SCANOUT_SUCCESS,
};

static enum scene_direct_scanout_result scene_entry_try_direct_scanout(
		struct render_list_entry *entry, struct wlr_output_state *state,
		const struct render_data *data) {
	struct wlr_scene_output *scene_output = data->output;
	struct wlr_scene_node *node = entry->node;

	if (scene_cbs.fullscreen_global_enabled()) {
		return SCANOUT_INELIGIBLE;
	}

	if (!scene_output->scene->direct_scanout) {
		return SCANOUT_INELIGIBLE;
	}

	if (node->type != WLR_SCENE_NODE_BUFFER) {
		return SCANOUT_INELIGIBLE;
	}

	if (state->committed & (WLR_OUTPUT_STATE_MODE |
			WLR_OUTPUT_STATE_ENABLED |
			WLR_OUTPUT_STATE_RENDER_FORMAT)) {
		// Legacy DRM will explode if we try to modeset with a direct scanout buffer
		return SCANOUT_INELIGIBLE;
	}

	if (!wlr_output_is_direct_scanout_allowed(scene_output->output)) {
		return SCANOUT_INELIGIBLE;
	}

	struct wlr_scene_buffer *buffer = wlr_scene_buffer_from_node(node);
	if (buffer->buffer == NULL) {
		return SCANOUT_INELIGIBLE;
	}

	// The native size of the buffer after any transform is applied
	int default_width = buffer->buffer->width;
	int default_height = buffer->buffer->height;
	wlr_output_transform_coords(buffer->transform, &default_width, &default_height);
	struct wlr_fbox default_box = {
		.width = default_width,
		.height = default_height,
	};

	if (buffer->transform != data->transform) {
		return SCANOUT_INELIGIBLE;
	}

	const struct wlr_output_image_description *img_desc = output_pending_image_description(scene_output->output, state);
	struct wlr_output_buffer_color buffer_color = {0};
	const float *night_light = data->night_light;
	if (night_light != NULL && !scene_output->scene->night_light_plane) {
		if (!data->night_light_bypass) {
			return SCANOUT_INELIGIBLE;
		}
		night_light = NULL;
	}
	// A buffer the output takes as is can't carry night light: it scans
	// out without it only where the bypass allows (fullscreen). Nor can it
	// carry the colour filter, which never gets bypassed.
	bool as_is = color_management_is_scanout_allowed(img_desc, buffer) &&
		(night_light == NULL || data->night_light_bypass) &&
		data->color_filter == NULL;
	if (!as_is && (scene_output->scene->no_plane_color ||
			!scene_buffer_get_sdr_to_pq(buffer, scene_output->output, img_desc,
				night_light, data->color_filter, &buffer_color))) {
		return SCANOUT_INELIGIBLE;
	}

	// We want to ensure optimal buffer selection, but as direct-scanout can be enabled and disabled
	// on a frame-by-frame basis, we wait for a few frames to send the new format recommendations.
	// Maybe we should only send feedback in this case if tests fail.
	if (scene_output->dmabuf_feedback_debounce >= DMABUF_FEEDBACK_DEBOUNCE_FRAMES
			&& buffer->primary_output == scene_output) {
		struct wlr_linux_dmabuf_feedback_v1_init_options options = {
			.main_renderer = scene_output->output->renderer,
			.scanout_primary_output = scene_output->output,
		};

		scene_buffer_send_dmabuf_feedback(scene_output->scene, buffer, &options);
	}

	struct wlr_output_state pending;
	wlr_output_state_init(&pending);
	if (!wlr_output_state_copy(&pending, state)) {
		return SCANOUT_CANDIDATE;
	}

	if (!wlr_fbox_empty(&buffer->src_box) &&
			!wlr_fbox_equal(&buffer->src_box, &default_box)) {
		pending.buffer_src_box = buffer->src_box;
	}

	// Translate the position from scene coordinates to output coordinates
	struct wlr_fbox buffer_dst_box = {
		.x = entry->x - scene_output->x,
		.y = entry->y - scene_output->y
	};
	scene_node_get_size(node, &buffer_dst_box.width, &buffer_dst_box.height);
	transform_output_box(&buffer_dst_box, data);
	pending.buffer_dst_box.x = round(buffer_dst_box.x);
	pending.buffer_dst_box.y = round(buffer_dst_box.y);
	pending.buffer_dst_box.width = round(buffer_dst_box.x + buffer_dst_box.width) - round(buffer_dst_box.x);
	pending.buffer_dst_box.height = round(buffer_dst_box.y + buffer_dst_box.height) - round (buffer_dst_box.y);

	struct wlr_buffer *wlr_buffer = buffer->buffer;
	struct wlr_client_buffer *client_buffer = wlr_client_buffer_get(wlr_buffer);
	if (client_buffer != NULL && client_buffer->source != NULL && client_buffer->source->n_locks > 0) {
		wlr_buffer = client_buffer->source;
	}

	wlr_output_state_set_buffer(&pending, wlr_buffer);
	pending.buffer_color = buffer_color;
	if (buffer->wait_timeline != NULL) {
		wlr_output_state_set_wait_timeline(&pending, buffer->wait_timeline, buffer->wait_point);
	}

	if (scene_output->out_timeline) {
		scene_output->out_point++;
		wlr_output_state_set_signal_timeline(&pending, scene_output->out_timeline, scene_output->out_point);
	}

	if (buffer->color_encoding == WLR_COLOR_ENCODING_IDENTITY &&
			buffer->color_range == WLR_COLOR_RANGE_FULL) {
		// IDENTITY+FULL (used for RGB formats) is equivalent to no color
		// representation being set at all.
		wlr_output_state_set_color_encoding_and_range(&pending,
			WLR_COLOR_ENCODING_NONE, WLR_COLOR_RANGE_NONE);
	} else {
		wlr_output_state_set_color_encoding_and_range(&pending,
			buffer->color_encoding, buffer->color_range);
	}

	if (!wlr_output_test_state(scene_output->output, &pending)) {
		wlr_output_state_finish(&pending);
		return SCANOUT_CANDIDATE;
	}

	if (!wlr_output_state_copy(state, &pending)) {
		wlr_output_state_finish(&pending);
		return SCANOUT_CANDIDATE;
	}
	wlr_output_state_finish(&pending);

	struct wlr_scene_output_sample_event sample_event = {
		.output = scene_output,
		.direct_scanout = true,
		.release_timeline = data->output->out_timeline,
		.release_point = data->output->out_point,
	};
	wl_signal_emit_mutable(&buffer->events.output_sample, &sample_event);
	return SCANOUT_SUCCESS;
}

void wlr_scene_output_damage_whole(struct wlr_scene_output *scene_output) {
	scene_output_damage_whole(scene_output);
}

bool wlr_scene_output_needs_frame(struct wlr_scene_output *scene_output) {
	return scene_output->output->needs_frame ||
		!pixman_region32_empty(&scene_output->pending_commit_damage) ||
		scene_output->gamma_lut_changed ||
		scene_cbs.output_needs_frame(scene_output->output);
}

bool wlr_scene_output_commit(struct wlr_scene_output *scene_output,
		const struct wlr_scene_output_state_options *options) {
	if (!wlr_scene_output_needs_frame(scene_output)) {
		return true;
	}

	bool ok = false;
	struct wlr_output_state state;
	wlr_output_state_init(&state);
	if (!wlr_scene_output_build_state(scene_output, &state, options)) {
		goto out;
	}

	ok = wlr_output_commit_state(scene_output->output, &state);
	if (!ok) {
		goto out;
	}

out:
	wlr_output_state_finish(&state);
	return ok;
}

static void scene_output_state_attempt_gamma(struct wlr_scene_output *scene_output,
		struct wlr_output_state *state) {
	if (!scene_output->gamma_lut_changed) {
		return;
	}

	struct wlr_output_state gamma_pending = {0};
	if (!wlr_output_state_copy(&gamma_pending, state)) {
		return;
	}

	wlr_output_state_set_color_transform(&gamma_pending, scene_output->gamma_lut_color_transform);
	scene_output->gamma_lut_changed = false;

	if (!wlr_output_test_state(scene_output->output, &gamma_pending)) {
		wlr_gamma_control_v1_send_failed_and_destroy(scene_output->gamma_lut);

		scene_output->gamma_lut = NULL;
		wlr_color_transform_unref(scene_output->gamma_lut_color_transform);
		scene_output->gamma_lut_color_transform = NULL;
		wlr_output_state_finish(&gamma_pending);
		return;
	}

	if (!wlr_output_state_copy(state, &gamma_pending)) {
		scene_output->gamma_lut_changed = true;
	} else {
		scene_output->kms_gamma_applied = scene_output->gamma_lut_color_transform != NULL;
	}
	wlr_output_state_finish(&gamma_pending);
}

/*
 * Night light on HDR (PQ) outputs, like KWin: a gamma LUT is made for
 * gamma-encoded SDR signals, so applying it to PQ code values (in KMS or after
 * the inverse EOTF) tints and clips wrongly. Instead take the LUT's value at
 * full scale per channel, i.e. gammastep's white point x brightness, as linear
 * RGB factors (gamma 2.2) and apply them before encoding. Returns false if
 * there is no LUT or it is (close to) identity.
 */
static bool scene_output_hdr_gamma_factors(struct wlr_scene_output *scene_output,
		float factors[static 3]) {
	factors[0] = factors[1] = factors[2] = 1.0f;
	struct wlr_color_transform *lut = scene_output->gamma_lut_color_transform;
	if (lut == NULL) {
		return false;
	}
	const float one[3] = {1.0f, 1.0f, 1.0f};
	float enc[3];
	wlr_color_transform_eval(lut, enc, one);
	bool identity = true;
	for (int i = 0; i < 3; i++) {
		float e = enc[i] < 0 ? 0 : (enc[i] > 1 ? 1 : enc[i]);
		factors[i] = powf(e, 2.2f);
		if (fabsf(factors[i] - 1.0f) > 1e-3f) {
			identity = false;
		}
	}
	if (identity) {
		factors[0] = factors[1] = factors[2] = 1.0f;
	} else if (memcmp(factors, scene_output->seen_hdr_gamma_factors, sizeof(float[3])) != 0) {
		wlr_log(WLR_DEBUG, "HDR night light on %s: linear RGB factors %.4f %.4f %.4f",
			scene_output->output->name, factors[0], factors[1], factors[2]);
	}
	return !identity;
}

static bool scene_output_combine_color_transforms(
		struct wlr_scene_output *scene_output, struct wlr_color_transform *supplied,
		const struct wlr_output_image_description *img_desc, bool render_gamma_lut,
		const float hdr_gamma_factors[static 3], const float *color_filter) {
	bool result = false;
	struct wlr_color_transform *color_matrix = NULL;
	struct wlr_color_transform *inv_eotf = NULL;
	struct wlr_color_transform *user_gamma = NULL;

	if (img_desc != NULL) {
		assert(supplied == NULL);
		struct wlr_color_primaries primaries_srgb;
		wlr_color_primaries_from_named(&primaries_srgb, WLR_COLOR_NAMED_PRIMARIES_SRGB);
		struct wlr_color_primaries primaries;
		wlr_color_primaries_from_named(&primaries, img_desc->primaries);
		float matrix[9];
		if (hdr_gamma_factors[0] != 1.0f || hdr_gamma_factors[1] != 1.0f ||
				hdr_gamma_factors[2] != 1.0f) {
			// Night light on PQ: scale the panel's own channels, as a KMS
			// gamma LUT does on SDR: native->dst * diag(factors) *
			// sRGB->native. With no native primaries, sRGB stands in.
			const struct wlr_color_primaries *native =
				scene_output->output->default_primaries != NULL ?
				scene_output->output->default_primaries : &primaries_srgb;
			float to_native[9], from_native[9], scaled[9];
			wlr_color_primaries_transform_absolute_colorimetric(&primaries_srgb, native, to_native);
			wlr_color_primaries_transform_absolute_colorimetric(native, &primaries, from_native);
			for (int i = 0; i < 9; i++) {
				scaled[i] = to_native[i] * hdr_gamma_factors[i / 3];
			}
			wlr_matrix_multiply(matrix, from_native, scaled);
		} else {
			wlr_color_primaries_transform_absolute_colorimetric(&primaries_srgb, &primaries, matrix);
		}
		if (color_filter != NULL) {
			float filtered[9];
			wlr_matrix_multiply(filtered, matrix, color_filter);
			memcpy(matrix, filtered, sizeof(matrix));
		}

		struct wlr_color_luminances srgb_lum, dst_lum;
		wlr_color_transfer_function_get_default_luminance(
			WLR_COLOR_TRANSFER_FUNCTION_SRGB, &srgb_lum);
		wlr_color_transfer_function_get_default_luminance(img_desc->transfer_function, &dst_lum);
		float luminance_multiplier = get_luminance_multiplier(&srgb_lum, &dst_lum);
		for (int i = 0; i < 9; ++i) {
			matrix[i] *= luminance_multiplier;
		}

		color_matrix = wlr_color_transform_init_matrix(matrix);
		inv_eotf = wlr_color_transform_init_linear_to_inverse_eotf(img_desc->transfer_function);
		if (color_matrix == NULL || inv_eotf == NULL) {
			goto cleanup_transforms;
		}
	} else if (supplied != NULL) {
		inv_eotf = wlr_color_transform_ref(supplied);
	} else {
		inv_eotf = wlr_color_transform_init_linear_to_inverse_eotf(
			WLR_COLOR_TRANSFER_FUNCTION_GAMMA22);
		if (inv_eotf == NULL) {
			goto cleanup_transforms;
		}
	}
	if (img_desc == NULL && color_filter != NULL) {
		// SDR output: composition is linear sRGB before the inverse EOTF
		color_matrix = wlr_color_transform_init_matrix(color_filter);
		if (color_matrix == NULL) {
			goto cleanup_transforms;
		}
	}

	struct wlr_color_transform *gamma_lut = scene_output->gamma_lut_color_transform;
	bool hdr_out = img_desc != NULL &&
		img_desc->transfer_function == WLR_COLOR_TRANSFER_FUNCTION_ST2084_PQ;
	if (gamma_lut != NULL && render_gamma_lut && !hdr_out) {
		user_gamma = wlr_color_transform_ref(gamma_lut);
	}

	struct wlr_color_transform *combined;
	struct wlr_color_transform *transforms[] = {
		color_matrix,
		inv_eotf,
		user_gamma,
	};
	const size_t transforms_len = sizeof(transforms) / sizeof(transforms[0]);
	if (!wlr_color_transform_compose(&combined, transforms, transforms_len)) {
		goto cleanup_transforms;
	}

	wlr_color_transform_unref(scene_output->prev_gamma_lut_color_transform);
	scene_output->prev_gamma_lut_color_transform = gamma_lut ? wlr_color_transform_ref(gamma_lut) : NULL;
	wlr_color_transform_unref(scene_output->prev_supplied_color_transform);
	scene_output->prev_supplied_color_transform = supplied ? wlr_color_transform_ref(supplied) : NULL;
	wlr_color_transform_unref(scene_output->combined_color_transform);
	scene_output->combined_color_transform = combined;
	scene_output->prev_pq_reference_luminance = wlr_color_get_pq_reference_luminance();
	memcpy(scene_output->prev_hdr_gamma_factors, hdr_gamma_factors,
		sizeof(scene_output->prev_hdr_gamma_factors));
	scene_output->prev_color_filter_active = color_filter != NULL;
	if (color_filter != NULL) {
		memcpy(scene_output->prev_color_filter, color_filter,
			sizeof(scene_output->prev_color_filter));
	}

	result = true;

cleanup_transforms:
	wlr_color_transform_unref(color_matrix);
	wlr_color_transform_unref(inv_eotf);
	wlr_color_transform_unref(user_gamma);
	return result;
}

bool wlr_scene_output_build_state(struct wlr_scene_output *scene_output,
		struct wlr_output_state *state, const struct wlr_scene_output_state_options *options) {
	struct wlr_scene_output_state_options default_options = {0};
	if (!options) {
		options = &default_options;
	}
	struct wlr_scene_timer *timer = options->timer;
	struct timespec start_time;
	if (timer) {
		clock_gettime(CLOCK_MONOTONIC, &start_time);
		wlr_scene_timer_finish(timer);
		*timer = (struct wlr_scene_timer){0};
	}

	if ((state->committed & WLR_OUTPUT_STATE_ENABLED) && !state->enabled) {
		// if the state is being disabled, do nothing.
		return true;
	}

	scene_cbs.animate(scene_output->output);

	struct wlr_output *output = scene_output->output;
	enum wlr_scene_debug_damage_option debug_damage =
		scene_output->scene->debug_damage_option;

	bool render_gamma_lut = false;
	if (wlr_output_get_gamma_size(output) == 0 && output->renderer->features.output_color_transform) {
		if (scene_output->gamma_lut_color_transform != scene_output->prev_gamma_lut_color_transform) {
			scene_output_damage_whole(scene_output);
		}
		if (scene_output->gamma_lut_color_transform != NULL) {
			render_gamma_lut = true;
		}
	}
	// On HDR outputs the gamma LUT never goes to KMS: it becomes linear
	// factors in the composite matrix (see scene_output_hdr_gamma_factors),
	// which also keeps direct scanout off while night light is active.
	const struct wlr_output_image_description *pending_desc =
		output_pending_image_description(output, state);
	bool hdr_out = pending_desc != NULL &&
		pending_desc->transfer_function == WLR_COLOR_TRANSFER_FUNCTION_ST2084_PQ &&
		output->renderer->features.output_color_transform;
	float hdr_gamma_factors[3] = {1.0f, 1.0f, 1.0f};
	const float *color_filter = wlr_color_get_filter();
	if (hdr_out) {
		render_gamma_lut = scene_output_hdr_gamma_factors(scene_output, hdr_gamma_factors);
		if (memcmp(hdr_gamma_factors, scene_output->seen_hdr_gamma_factors,
				sizeof(hdr_gamma_factors)) != 0) {
			scene_output_damage_whole(scene_output);
			memcpy(scene_output->seen_hdr_gamma_factors, hdr_gamma_factors,
				sizeof(hdr_gamma_factors));
		}
		if (scene_output->kms_gamma_applied) {
			wlr_output_state_set_color_transform(state, NULL);
			scene_output->kms_gamma_applied = false;
			// Re-apply it to KMS if the output goes back to SDR.
			scene_output->gamma_lut_changed = true;
		}
		// The LUT is read as factors above and never goes to KMS on PQ, so
		// don't leave gamma_lut_changed set: it keeps needs_frame true and
		// the output re-commits on every frame event (thousands per second
		// with tearing page flips). Re-apply it to KMS back on SDR.
		if (scene_output->gamma_lut_changed) {
			scene_output->gamma_lut_changed = false;
			scene_output->hdr_gamma_deferred = true;
		}
	} else if (scene_output->hdr_gamma_deferred) {
		scene_output->hdr_gamma_deferred = false;
		scene_output->gamma_lut_changed = true;
	}
	if (scene_cbs.overview_workspaces_enabled()) {
		scene_output_damage_whole(scene_output);
	}

	struct render_data render_data = {
		.transform = output->transform,
		.scale = output->scale,
		.logical = { .x = scene_output->x, .y = scene_output->y },
		.output = scene_output,
	};

	int resolution_width, resolution_height;
	output_pending_resolution(output, state,
		&resolution_width, &resolution_height);

	if (state->committed & WLR_OUTPUT_STATE_TRANSFORM) {
		if (render_data.transform != state->transform) {
			scene_output_damage_whole(scene_output);
		}

		render_data.transform = state->transform;
	}

	if (state->committed & WLR_OUTPUT_STATE_SCALE) {
		if (render_data.scale != state->scale) {
			scene_output_damage_whole(scene_output);
		}

		render_data.scale = state->scale;
	}

	render_data.trans_width = resolution_width;
	render_data.trans_height = resolution_height;
	wlr_output_transform_coords(render_data.transform,
		&render_data.trans_width, &render_data.trans_height);

	bool zoomed = scene_output->zoom > 1.0f;
	if (zoomed) {
		// Damage tracking is in unzoomed output coordinates: redraw all.
		render_data.scale *= scene_output->zoom;
		render_data.logical.x = (int)floor(scene_output->zoom_x);
		render_data.logical.y = (int)floor(scene_output->zoom_y);
		scene_output_damage_whole(scene_output);
	}

	render_data.logical.width = render_data.trans_width / render_data.scale;
	render_data.logical.height = render_data.trans_height / render_data.scale;

	struct render_list_constructor_data list_con = {
		.box = render_data.logical,
		.render_list = &scene_output->render_list,
		.calculate_visibility = scene_output->scene->calculate_visibility,
		.highlight_transparent_region = scene_output->scene->highlight_transparent_region,
		.fractional_scale = floor(render_data.scale) != render_data.scale,
	};

	list_con.render_list->size = 0;
	scene_nodes_in_box(&scene_output->scene->tree.node, &list_con.box,
		construct_render_list_iterator, &list_con);
	array_realloc(list_con.render_list, list_con.render_list->size);

	struct render_list_entry *list_data = list_con.render_list->data;
	int list_len = list_con.render_list->size / sizeof(*list_data);

	if (debug_damage == WLR_SCENE_DEBUG_DAMAGE_RERENDER) {
		scene_output_damage_whole(scene_output);
	}

	struct timespec now;
	if (debug_damage == WLR_SCENE_DEBUG_DAMAGE_HIGHLIGHT) {
		struct wl_list *regions = &scene_output->damage_highlight_regions;
		clock_gettime(CLOCK_MONOTONIC, &now);

		// add the current frame's damage if there is damage
		if (!pixman_region32_empty(&scene_output->damage_ring.current)) {
			struct highlight_region *current_damage = calloc(1, sizeof(*current_damage));
			if (current_damage) {
				pixman_region32_init(&current_damage->region);
				pixman_region32_copy(&current_damage->region,
					&scene_output->damage_ring.current);
				current_damage->when = now;
				wl_list_insert(regions, &current_damage->link);
			}
		}

		pixman_region32_t acc_damage;
		pixman_region32_init(&acc_damage);
		struct highlight_region *damage, *tmp_damage;
		wl_list_for_each_safe(damage, tmp_damage, regions, link) {
			// remove overlapping damage regions
			pixman_region32_subtract(&damage->region, &damage->region, &acc_damage);
			pixman_region32_union(&acc_damage, &acc_damage, &damage->region);

			// if this damage is too old or has nothing in it, get rid of it
			struct timespec time_diff;
			timespec_sub(&time_diff, &now, &damage->when);
			if (timespec_to_msec(&time_diff) >= HIGHLIGHT_DAMAGE_FADEOUT_TIME ||
					pixman_region32_empty(&damage->region)) {
				highlight_region_destroy(damage);
			}
		}

		scene_output_damage(scene_output, &acc_damage);
		pixman_region32_fini(&acc_damage);
	}

	wlr_output_state_set_damage(state, &scene_output->pending_commit_damage);

	// We only want to try direct scanout if:
	// - There is only one entry in the render list
	// - There are no color transforms that need to be applied
	// - Damage highlight debugging is not enabled
	// - On HDR outputs, night light is folded into the plane pipeline's
	//   matrix like into the composite one; a buffer that scans out as is
	//   (PQ) can't carry it, so only a fullscreen one does, without it
	enum scene_direct_scanout_result scanout_result = SCANOUT_INELIGIBLE;
	// On HDR outputs night light goes into the plane pipeline's matrix
	// (SDR buffers), so only a non-HDR output's gamma blocks scanout here
	bool night_light_blocks = render_gamma_lut && !hdr_out;
	render_data.color_filter = color_filter;
	if (render_gamma_lut && hdr_out) {
		render_data.night_light = hdr_gamma_factors;
		render_data.night_light_bypass = scene_output->scene->night_light_scanout &&
			list_len == 1 && scene_entry_covers_output(&list_data[0], scene_output);
	}
	if (options->color_transform == NULL && !night_light_blocks && !zoomed && list_len == 1
			&& debug_damage != WLR_SCENE_DEBUG_DAMAGE_HIGHLIGHT) {
		scanout_result = scene_entry_try_direct_scanout(&list_data[0], state, &render_data);
	}

	if (scanout_result == SCANOUT_INELIGIBLE) {
		if (scene_output->dmabuf_feedback_debounce > 0) {
			// We cannot scan out, so count down towards sending composition dmabuf feedback
			scene_output->dmabuf_feedback_debounce--;
		}
	} else if (scene_output->dmabuf_feedback_debounce < DMABUF_FEEDBACK_DEBOUNCE_FRAMES) {
		// We either want to scan out or successfully scanned out, so count up towards sending
		// scanout dmabuf feedback
		scene_output->dmabuf_feedback_debounce++;
	}

	bool scanout = scanout_result == SCANOUT_SUCCESS;
	if (scanout) {
		// Only content matching the output scans out, so it has no boost
		pixman_region32_fini(&output->unboosted_region);
		pixman_region32_init_rect(&output->unboosted_region, 0, 0,
			output->width, output->height);
	}
	if (scene_output->prev_scanout != scanout) {
		scene_output->prev_scanout = scanout;
		wlr_log(WLR_DEBUG, "Direct scan-out %s",
			scanout ? "enabled" : "disabled");
	}

	if (scanout) {
		// HDR outputs never take the gamma LUT in KMS (see above)
		if (!hdr_out) {
			scene_output_state_attempt_gamma(scene_output, state);
		}

		if (timer) {
			struct timespec end_time, duration;
			clock_gettime(CLOCK_MONOTONIC, &end_time);
			timespec_sub(&duration, &end_time, &start_time);
			timer->pre_render_duration = timespec_to_nsec(&duration);
		}
		return true;
	}

	struct wlr_swapchain *swapchain = options->swapchain;
	if (!swapchain) {
		if (!wlr_output_configure_primary_swapchain(output, state, &output->swapchain)) {
			return false;
		}

		swapchain = output->swapchain;
	}

	struct wlr_buffer *buffer = wlr_swapchain_acquire(swapchain);
	if (buffer == NULL) {
		return false;
	}

	assert(buffer->width == resolution_width && buffer->height == resolution_height);

	if (timer) {
		timer->render_timer = wlr_render_timer_create(output->renderer);

		struct timespec end_time, duration;
		clock_gettime(CLOCK_MONOTONIC, &end_time);
		timespec_sub(&duration, &end_time, &start_time);
		timer->pre_render_duration = timespec_to_nsec(&duration);
	}

	if ((render_gamma_lut
			&& scene_output->gamma_lut_color_transform != scene_output->prev_gamma_lut_color_transform)
			|| scene_output->prev_supplied_color_transform != options->color_transform
			|| scene_output->prev_pq_reference_luminance != wlr_color_get_pq_reference_luminance()
			|| memcmp(hdr_gamma_factors, scene_output->prev_hdr_gamma_factors,
				sizeof(hdr_gamma_factors)) != 0
			|| scene_output->prev_color_filter_active != (color_filter != NULL)
			|| (color_filter != NULL && memcmp(color_filter,
				scene_output->prev_color_filter, sizeof(float[9])) != 0)
			|| (state->committed & WLR_OUTPUT_STATE_IMAGE_DESCRIPTION)) {
		const struct wlr_output_image_description *output_description =
			output_pending_image_description(output, state);
		if (!scene_output_combine_color_transforms(scene_output, options->color_transform,
				output_description, render_gamma_lut, hdr_gamma_factors, color_filter)) {
			wlr_buffer_unlock(buffer);
			return false;
		}
	}

	scene_output->in_point++;
	struct wlr_render_pass *render_pass = wlr_renderer_begin_buffer_pass(output->renderer, buffer,
			&(struct wlr_buffer_pass_options){
		.timer = timer ? timer->render_timer : NULL,
		.color_transform = scene_output->combined_color_transform,
		.signal_timeline = scene_output->in_timeline,
		.signal_point = scene_output->in_point,
	});
	if (render_pass == NULL) {
		wlr_buffer_unlock(buffer);
		return false;
	}

	render_data.render_pass = render_pass;

	pixman_region32_init(&render_data.damage);
	wlr_damage_ring_rotate_buffer(&scene_output->damage_ring, buffer,
		&render_data.damage);
	expand_damage_for_blur(list_data, list_len, &render_data, buffer);
	pixman_region32_subtract(&output->unboosted_region, &output->unboosted_region,
		&render_data.damage);

	pixman_region32_t background;
	pixman_region32_init(&background);
	pixman_region32_copy(&background, &render_data.damage);

	// Cull areas of the background that are occluded by opaque regions of
	// scene nodes above. Those scene nodes will just render atop having us
	// never see the background.
	if (scene_output->scene->calculate_visibility) {
		for (int i = list_len - 1; i >= 0; i--) {
			struct render_list_entry *entry = &list_data[i];

			if (scene_cbs.overview_workspaces_enabled() && scene_node_get_background(entry->node)) {
				// If we are in workspaces overview and the node is the wallpaper
				// (layer_shell ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND), we want to
				// reset the calculated visibility to avoid having remains of the
				// un-scaled nodes that are part of the workspace.
				pixman_region32_fini(&entry->node->visible);
				pixman_region32_init_rect(&entry->node->visible, render_data.logical.x,
					render_data.logical.y, render_data.logical.width, render_data.logical.height);
			}
			if (!scene_cbs.overview_workspaces_enabled()) {
				// We must only cull opaque regions that are visible by the node.
				// The node's visibility will have the knowledge of a black rect
				// that may have been omitted from the render list via the black
				// rect optimization. In order to ensure we don't cull background
				// rendering in that black rect region, consider the node's visibility.
				pixman_region32_t opaque;
				pixman_region32_init(&opaque);
				scene_node_opaque_region(entry->node, entry->x, entry->y, &opaque);
				pixman_region32_intersect(&opaque, &opaque, &entry->node->visible);

				pixman_region32_translate(&opaque, -render_data.logical.x,
					-render_data.logical.y);
				logical_to_buffer_coords(&opaque, &render_data, false);
				pixman_region32_subtract(&background, &background, &opaque);
				pixman_region32_fini(&opaque);
			}
		}

		if (floor(render_data.scale) != render_data.scale) {
			wlr_region_expand(&background, &background, 1);

			// reintersect with the damage because we never want to render
			// outside of the damage region
			pixman_region32_intersect(&background, &background, &render_data.damage);
		}
	}

	wlr_render_pass_add_rect(render_pass, &(struct wlr_render_rect_options){
		.box = { .width = buffer->width, .height = buffer->height },
		.color = { .r = 0, .g = 0, .b = 0, .a = 1 },
		.clip = &background,
	});
	pixman_region32_fini(&background);

	for (int i = list_len - 1; i >= 0; i--) {
		struct render_list_entry *entry = &list_data[i];
		scene_entry_render(entry, &render_data);

		if (entry->node->type == WLR_SCENE_NODE_BUFFER) {
			struct wlr_scene_buffer *buffer = wlr_scene_buffer_from_node(entry->node);

			// Direct scanout counts up to DMABUF_FEEDBACK_DEBOUNCE_FRAMES before sending new dmabuf
			// feedback, and on composition we wait until it hits zero again. If we knew that an
			// entry could never be a scanout candidate, we could send feedback to it
			// unconditionally without debounce, but for now it is all or nothing
			if (scene_output->dmabuf_feedback_debounce == 0 && buffer->primary_output == scene_output) {
				struct wlr_linux_dmabuf_feedback_v1_init_options options = {
					.main_renderer = output->renderer,
					.scanout_primary_output = NULL,
				};

				scene_buffer_send_dmabuf_feedback(scene_output->scene, buffer, &options);
			}
		}
	}

	if (debug_damage == WLR_SCENE_DEBUG_DAMAGE_HIGHLIGHT) {
		struct highlight_region *damage;
		wl_list_for_each(damage, &scene_output->damage_highlight_regions, link) {
			struct timespec time_diff;
			timespec_sub(&time_diff, &now, &damage->when);
			int64_t time_diff_ms = timespec_to_msec(&time_diff);
			float alpha = 1.0 - (double)time_diff_ms / HIGHLIGHT_DAMAGE_FADEOUT_TIME;

			wlr_render_pass_add_rect(render_pass, &(struct wlr_render_rect_options){
				.box = { .width = buffer->width, .height = buffer->height },
				.color = { .r = alpha * 0.5, .g = 0, .b = 0, .a = alpha * 0.5 },
				.clip = &damage->region,
			});
		}
	}

	wlr_output_add_software_cursors_to_render_pass(output, render_pass, &render_data.damage);
	pixman_region32_fini(&render_data.damage);

	if (!wlr_render_pass_submit(render_pass)) {
		wlr_buffer_unlock(buffer);

		// if we failed to render the buffer, it will have undefined contents
		// Trash the damage ring
		wlr_damage_ring_add_whole(&scene_output->damage_ring);
		return false;
	}

	wlr_output_state_set_buffer(state, buffer);
	wlr_buffer_unlock(buffer);

	if (scene_output->in_timeline != NULL) {
		wlr_output_state_set_wait_timeline(state, scene_output->in_timeline,
			scene_output->in_point);
		scene_output->out_point++;
		wlr_output_state_set_signal_timeline(state, scene_output->out_timeline,
			scene_output->out_point);
	}

	if (!render_gamma_lut && !hdr_out) {
		scene_output_state_attempt_gamma(scene_output, state);
	}

	return true;
}

int64_t wlr_scene_timer_get_duration_ns(struct wlr_scene_timer *timer) {
	int64_t pre_render = timer->pre_render_duration;
	if (!timer->render_timer) {
		return pre_render;
	}
	int64_t render = wlr_render_timer_get_duration_ns(timer->render_timer);
	return render != -1 ? pre_render + render : -1;
}

void wlr_scene_timer_finish(struct wlr_scene_timer *timer) {
	if (timer->render_timer) {
		wlr_render_timer_destroy(timer->render_timer);
	}
}

static void scene_node_send_frame_done(struct wlr_scene_node *node,
		struct wlr_scene_output *scene_output, struct timespec *now) {
	if (!node->enabled) {
		return;
	}

	if (node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_buffer *scene_buffer =
			wlr_scene_buffer_from_node(node);

		struct wlr_scene_frame_done_event event = {
			.output = scene_output,
			.when = *now,
		};
		wlr_scene_buffer_send_frame_done(scene_buffer, &event);
	} else if (node->type == WLR_SCENE_NODE_TREE) {
		struct wlr_scene_tree *scene_tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each(child, &scene_tree->children, link) {
			scene_node_send_frame_done(child, scene_output, now);
		}
	}
}

void wlr_scene_output_send_frame_done(struct wlr_scene_output *scene_output,
		struct timespec *now) {
	scene_node_send_frame_done(&scene_output->scene->tree.node,
		scene_output, now);
}

static void scene_output_for_each_scene_buffer(const struct wlr_box *output_box,
		struct wlr_scene_node *node, double lx, double ly,
		wlr_scene_buffer_iterator_func_t user_iterator, void *user_data) {
	if (!node->enabled) {
		return;
	}

	lx += node->x;
	ly += node->y;

	if (node->type == WLR_SCENE_NODE_BUFFER) {
		double width, height;
		scene_node_get_size(node, &width, &height);
		struct wlr_box node_box = {
			.x = round(lx),
			.y = round(ly),
			.width = round(lx + width) - round(lx),
			.height = round(ly + height) - round(ly)
		};

		if (wlr_box_intersects(output_box, &node_box)) {
			struct wlr_scene_buffer *scene_buffer =
				wlr_scene_buffer_from_node(node);
			user_iterator(scene_buffer, lx, ly, user_data);
		}
	} else if (node->type == WLR_SCENE_NODE_TREE) {
		struct wlr_scene_tree *scene_tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each(child, &scene_tree->children, link) {
			scene_output_for_each_scene_buffer(output_box, child, lx, ly,
				user_iterator, user_data);
		}
	}
}

void wlr_scene_output_for_each_buffer(struct wlr_scene_output *scene_output,
		wlr_scene_buffer_iterator_func_t iterator, void *user_data) {
	struct wlr_box box = { .x = scene_output->x, .y = scene_output->y };
	wlr_output_effective_resolution(scene_output->output,
		&box.width, &box.height);
	scene_output_for_each_scene_buffer(&box, &scene_output->scene->tree.node, 0, 0,
		iterator, user_data);
}
