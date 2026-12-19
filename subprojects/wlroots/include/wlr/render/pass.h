/*
 * This an unstable interface of wlroots. No guarantees are made regarding the
 * future consistency of this API.
 */
#ifndef WLR_USE_UNSTABLE
#error "Add -DWLR_USE_UNSTABLE to enable unstable wlroots features"
#endif

#ifndef WLR_RENDER_PASS_H
#define WLR_RENDER_PASS_H

#include <pixman.h>
#include <stdint.h>
#include <wayland-server-core.h>
#include <wlr/render/color.h>
#include <wlr/util/box.h>

struct wlr_renderer;
struct wlr_buffer;

/**
 * A render pass accumulates drawing operations until submitted to the GPU.
 */
struct wlr_render_pass;

/**
 * An object that can be queried after a render to get the duration of the render.
 */
struct wlr_render_timer;

struct wlr_buffer_pass_options {
	/* Timer to measure the duration of the render pass */
	struct wlr_render_timer *timer;
	/* Color transform to apply to the output of the render pass.
	 * Leave NULL to indicate the default transform (Gamma 2.2 encoding for
	 * sRGB monitors) */
	struct wlr_color_transform *color_transform;

	/* Signal a timeline synchronization point when the render pass completes.
	 *
	 * When a compositor provides a signal timeline, the renderer may skip
	 * implicit signal synchronization.
	 *
	 * Support for this feature is advertised by features.timeline in
	 * struct wlr_renderer.
	 */
	struct wlr_drm_syncobj_timeline *signal_timeline;
	uint64_t signal_point;
};

/**
 * Begin a new render pass with the supplied destination buffer.
 *
 * Callers must call wlr_render_pass_submit() once they are done with the
 * render pass.
 */
struct wlr_render_pass *wlr_renderer_begin_buffer_pass(struct wlr_renderer *renderer,
	struct wlr_buffer *buffer, const struct wlr_buffer_pass_options *options);

/**
 * Submit the render pass.
 *
 * The render pass cannot be used after this function is called.
 */
bool wlr_render_pass_submit(struct wlr_render_pass *render_pass);

/**
 * Blend modes.
 */
enum wlr_render_blend_mode {
	/* Pre-multiplied alpha (default) */
	WLR_RENDER_BLEND_MODE_PREMULTIPLIED,
	/* Blending is disabled */
	WLR_RENDER_BLEND_MODE_NONE,
};

/**
 * Filter modes.
 */
enum wlr_scale_filter_mode {
	/* bilinear texture filtering (default) */
	WLR_SCALE_FILTER_BILINEAR,
	/* nearest texture filtering */
	WLR_SCALE_FILTER_NEAREST,
};

/**
 * Values up to knee are kept. Above it, max(R, G, B) is compressed so that
 * in_max lands on out_max: y = knee + d / (1 + d * (1 / (out_max - knee) -
 * 1 / (in_max - knee))), d = x - knee, with slope 1 at the knee. RGB is scaled
 * by y / x, keeping hue. If bt2020_max is set, the maximum is taken over the
 * BT.2020 components (the blend space being sRGB primaries), i.e. what a
 * BT.2020 output clips on.
 */
struct wlr_render_tone_map {
	float knee, in_max, out_max;
	bool bt2020_max;
};

struct wlr_render_texture_options {
	/* Output transformation */
	bool swap_xy;
	bool flip_x, flip_y;
	/* Radii for the top and bottom edge of the texture */
	float radius_top;
	float radius_bottom;
	/* Source texture */
	struct wlr_texture *texture;
	/* Source coordinates, leave empty to render the whole texture */
	struct wlr_fbox src_box;
	/* Destination coordinates, width/height default to the texture size */
	struct wlr_box dst_box;
	/* Opacity between 0 (transparent) and 1 (opaque), leave NULL for opaque */
	const float *alpha;
	/* Clip region, leave NULL to disable clipping */
	const pixman_region32_t *clip;
	/* Transform applied to the source texture */
	enum wl_output_transform transform;
	/* Filtering */
	enum wlr_scale_filter_mode filter_mode;
	/* Blend mode */
	enum wlr_render_blend_mode blend_mode;
	/* Transfer function the source texture is encoded with */
	enum wlr_color_transfer_function transfer_function;
	/* Primaries describing the color volume of the source texture */
	const struct wlr_color_primaries *primaries;
	// Destination primaries of the blend space, sRGB if NULL
	const struct wlr_color_primaries *dst_primaries;
	/* Color encoding of the source texture for YCbCr conversion to RGB */
	enum wlr_color_encoding color_encoding;
	/* Color range of the source texture */
	enum wlr_color_range color_range;
	/* Default: 1.0 */
	const float *luminance_multiplier;
	/*
	 * Row-major 3x3 matrix applied to the decoded (linear) source before the
	 * primaries conversion, in the source primaries. Leave NULL for none.
	 * Only implemented by the Vulkan renderer.
	 */
	const float *src_color_matrix;
	/*
	 * Highlight compression, applied after luminance_multiplier and the
	 * primaries conversion, in those units (blend space: 1.0 = SDR white).
	 * Leave NULL to disable. Only implemented by the Vulkan renderer.
	 */
	const struct wlr_render_tone_map *tone_map;

	/* Wait for a timeline synchronization point before texturing.
	 *
	 * When a compositor provides a wait timeline, the renderer may skip
	 * implicit wait synchronization.
	 *
	 * Support for this feature is advertised by features.timeline in
	 * struct wlr_renderer.
	 */
	struct wlr_drm_syncobj_timeline *wait_timeline;
	uint64_t wait_point;
};

/**
 * Render a texture.
 */
void wlr_render_pass_add_texture(struct wlr_render_pass *render_pass,
	const struct wlr_render_texture_options *options);

/**
 * A color value.
 *
 * Each channel has values between 0 and 1 inclusive. The R, G, B
 * channels need to be pre-multiplied by A.
 */
struct wlr_render_color {
	float r, g, b, a;
};

struct wlr_render_rect_options {
	/* Rectangle coordinates */
	struct wlr_box box;
	/* Source color */
	struct wlr_render_color color;
	/* Clip region, leave NULL to disable clipping */
	const pixman_region32_t *clip;
	/* Blend mode */
	enum wlr_render_blend_mode blend_mode;
};

/**
 * Render a rectangle.
 */
void wlr_render_pass_add_rect(struct wlr_render_pass *render_pass,
	const struct wlr_render_rect_options *options);

struct wlr_render_decoration_options {
	/* Rectangle coordinates */
	struct wlr_box box;
	/* Clip region, leave NULL to disable clipping */
	const pixman_region32_t *clip;
	/* Output transformation */
	bool swap_xy;
	bool flip_x, flip_y;
	/* Blend mode */
	enum wlr_render_blend_mode blend_mode;
	struct wlr_object *object;

	bool border;
	double border_radius;
	double border_width;
	struct wlr_render_color border_top_color, border_bottom_color, border_left_color, border_right_color;
	bool title_bar;
	double title_bar_height;
	double title_bar_border_radius;
	struct wlr_render_color title_bar_color;
	bool dim;
	struct wlr_render_color dim_color;
};

/**
 * Render a view decoration.
 */
void wlr_render_pass_add_decoration(struct wlr_render_pass *render_pass,
	const struct wlr_render_decoration_options *options);

struct wlr_render_shadow_options {
	/* Rectangle coordinates */
	struct wlr_box box;
	/* Clip region, leave NULL to disable clipping */
	const pixman_region32_t *clip;
	/* Output transformation */
	bool swap_xy;
	bool flip_x, flip_y;
	/* Blend mode */
	enum wlr_render_blend_mode blend_mode;
	struct wlr_object *object;

	bool enabled;
	double radius_top;
	double radius_bottom;
	double blur;
	struct wlr_render_color color;
};

/**
 * Render a view shadow.
 */
void wlr_render_pass_add_shadow(struct wlr_render_pass *render_pass,
	const struct wlr_render_shadow_options *options);

#define WLR_RENDER_BLUR_LENS_MAX 32

/**
 * Liquid glass: near the edge of each rounded box, the blur is sampled from
 * further inside, as if seen through a thick glass rim. Each colour channel is
 * bent by a slightly different amount. Only the sample position moves, so
 * colours are left as they are.
 */
struct wlr_render_blur_lens {
	// In buffer coordinates. A side may lie far outside the buffer, which
	// leaves that edge flat.
	struct {
		int x1, y1, x2, y2;
		float radius;
	} boxes[WLR_RENDER_BLUR_LENS_MAX];
	int boxes_len;
	// Sample offset at the edge, in pixels
	float strength;
	// How far in from the edge the rim reaches, in pixels
	float width;
	// Red is bent by 1 + chroma times as much, blue by 1 - chroma
	float chroma;
	// Light gathered in the bevel: the edge is brightened by up to this much
	// of its own colour
	float edge_light;
	// The whole box magnifies what's behind it by this fraction
	float magnify;
	// Readability: pulls the brightness (gamma-encoded luma) towards luma by
	// this much, keeping the colour, and tames it at the rim. 0 leaves it.
	float legibility, luma;
};

struct wlr_render_blur_options {
	// Region to replace with a blurred copy of what's been rendered so far
	const pixman_region32_t *clip;
	// Each pass doubles the blur size
	int passes;
	// Sample offset of each pass, in half pixels
	float size;
	// How far outside clip pixels are read
	int margin;
	float contrast, brightness, vibrancy, noise;
	// May be NULL. margin has to cover its strength on top of the blur.
	const struct wlr_render_blur_lens *lens;
};

/**
 * Blur what's been rendered so far. Renderers without support leave it as is.
 */
void wlr_render_pass_add_blur(struct wlr_render_pass *render_pass,
	const struct wlr_render_blur_options *options);

#endif
