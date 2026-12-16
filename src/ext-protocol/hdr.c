#include "mango/ext-protocol/hdr.h"

static uint32_t output_formats_8bit[10];
static uint32_t output_formats_10bit[8];
#include "mango/common/log.h"
#include "mango/common/server.h"
#include "mango/manage/monitor.h"
#include <wlr/render/color.h>
#include <wlr/types/wlr_color_management_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>

bool output_set_render_format(Monitor *m, uint32_t candidates[], size_t count,
							  struct wlr_output_state *state) {
	for (size_t i = 0; i < count; i++) {
		struct wlr_output_state test_state = *state;
		wlr_output_state_set_render_format(&test_state, candidates[i]);
		if (wlr_output_test_state(m->wlr_output, &test_state)) {
			wlr_output_state_set_render_format(state, candidates[i]);
			return true;
		}
	}

	mango_error(true, WLR_DEBUG, "HDR: Failed to set render format");
	return false;
}

bool output_format_in_candidates(uint32_t format, uint32_t candidates[],
								 size_t count) {
	for (size_t i = 0; i < count; i++)
		if (candidates[i] == format)
			return true;
	return false;
}
enum render_bit_depth bit_depth_from_format(uint32_t render_format) {
	if (output_format_in_candidates(render_format, output_formats_10bit,
									ARRAY_SIZE(output_formats_10bit)))
		return MANGO_RENDER_BIT_DEPTH_10;
	if (output_format_in_candidates(render_format, output_formats_8bit,
									ARRAY_SIZE(output_formats_8bit)))
		return MANGO_RENDER_BIT_DEPTH_8;
	return MANGO_RENDER_BIT_DEPTH_DEFAULT;
}
bool output_supports_hdr(const Monitor *m, const char **reason) {
	const struct wlr_output *output = m->wlr_output;
	const char *r = NULL;

	// hdr_force skips the two EDID-derived checks, for panels that declare HDR
	// only inside a DisplayID 2.0 extension. It does not skip the third:
	// output_color_transform is a renderer capability, not an EDID claim.
	if (!m->hdr_force &&
		!(output->supported_primaries & WLR_COLOR_NAMED_PRIMARIES_BT2020))
		r = "BT2020 primaries not supported";
	else if (!m->hdr_force && !(output->supported_transfer_functions &
								WLR_COLOR_TRANSFER_FUNCTION_ST2084_PQ))
		r = "PQ transfer function not supported";
	else if (!server.renderer->features.output_color_transform)
		r = "renderer doesn't support output color transforms";
	if (reason)
		*reason = r;
	return !r;
}
void output_enable_hdr(Monitor *m, struct wlr_output_state *os, bool enabled,
					   bool silent) {
	if (!m->is_hdr_enabling && !enabled)
		return;

	if (!output_supports_hdr(m, NULL)) {
		m->is_hdr_enabling = false;
		return;
	}

	if (!enabled) {
		if (m->wlr_output->supported_primaries ||
			m->wlr_output->supported_transfer_functions) {
			if (!silent)
				mango_error(true, WLR_DEBUG, "Disabling HDR on output %s",
							m->wlr_output->name);
			wlr_output_state_set_image_description(os, NULL);
		}
		m->is_hdr_enabling = false;
		return;
	}

	if (!silent)
		mango_error(true, WLR_DEBUG, "Enabling HDR on output %s",
					m->wlr_output->name);
	struct wlr_output_image_description desc = {
		.primaries = WLR_COLOR_NAMED_PRIMARIES_BT2020,
		.transfer_function = WLR_COLOR_TRANSFER_FUNCTION_ST2084_PQ,
	};

	/*
	 * HDR_OUTPUT_METADATA. The vendored wlroots exposes the luminances the
	 * EDID asks HDR content to target (hdr_target_luminance) and the panel's
	 * native primaries. Like Scroll (and gamescope), describe the display
	 * itself and use the max frame-average for every level, so the panel
	 * does not tone-map SDR content down.
	 */
	const struct wlr_output *output = m->wlr_output;
	// The saved EDID values: output->hdr_target_luminance may hold the
	// rule's client target (hdr_update_client_target).
	float edid_max_fall = m->edid_target_max_fall;
	bool have_metadata = false;
	if (output->default_primaries != NULL && edid_max_fall > 0) {
		desc.mastering_display_primaries = *output->default_primaries;
		desc.mastering_luminance.min = m->edid_target_min;
		desc.mastering_luminance.max = edid_max_fall;
		desc.max_cll = edid_max_fall;
		desc.max_fall = edid_max_fall;
		have_metadata = true;
	}

	// Explicit monitor_rule values (cd/m²) override the EDID-derived ones, one
	// field at a time. hdr_min_lum < 0 and the others at 0 mean unset.
	if (!have_metadata &&
		(m->hdr_max_lum > 0 || m->hdr_max_avg_lum > 0 || m->hdr_min_lum >= 0)) {
		if (output->default_primaries != NULL)
			desc.mastering_display_primaries = *output->default_primaries;
		else
			wlr_color_primaries_from_named(&desc.mastering_display_primaries,
										   WLR_COLOR_NAMED_PRIMARIES_BT2020);
	}
	if (m->hdr_max_lum > 0) {
		desc.mastering_luminance.max = m->hdr_max_lum;
		desc.max_cll = m->hdr_max_lum;
	}
	if (m->hdr_max_avg_lum > 0)
		desc.max_fall = m->hdr_max_avg_lum;
	if (m->hdr_min_lum >= 0)
		desc.mastering_luminance.min = m->hdr_min_lum;

	m->is_hdr_enabling = true;
	wlr_output_state_set_image_description(os, &desc);
	hdr_update_client_target(m);
}

static void refresh_preferred_iter(struct wlr_scene_buffer *buffer, int sx,
								   int sy, void *data) {
	struct wlr_scene_surface *surface =
		wlr_scene_surface_try_from_buffer(buffer);
	if (surface)
		wlr_scene_surface_update_preferred_image_description(surface);
}

/*
 * Like KWin's "peak brightness" override: the EDID's desired content
 * luminance is often the conservative HDR400 figure (446 nits here) while the
 * panel goes brighter. hdr_max_lum already sets the HDR_OUTPUT_METADATA sent
 * to the monitor; this makes clients (mpv, games, browsers) target the same
 * peak through wp_color_management target_luminance / max_cll / max_fall.
 * Unset rule fields fall back to the EDID values.
 */
void hdr_update_client_target(Monitor *m) {
	struct wlr_output *o = m->wlr_output;
	float min = m->hdr_min_lum >= 0 ? m->hdr_min_lum : m->edid_target_min;
	float max = m->hdr_max_lum > 0 ? m->hdr_max_lum : m->edid_target_max;
	float fall =
		m->hdr_max_avg_lum > 0 ? m->hdr_max_avg_lum : m->edid_target_max_fall;
	if (fall > max && max > 0)
		fall = max;

	if (o->hdr_target_luminance.min == min &&
		o->hdr_target_luminance.max == max &&
		o->hdr_target_luminance.max_frame_average == fall)
		return;

	o->hdr_target_luminance.min = min;
	o->hdr_target_luminance.max = max;
	o->hdr_target_luminance.max_frame_average = fall;
	mango_error(true, WLR_INFO,
				"HDR client target on %s: min %.4f max %.0f max-fall %.0f",
				o->name, min, max, fall);

	if (!server.scene || !server.scene->color_manager_v1)
		return;
	// Visible surfaces get their new preferred description now; hidden ones
	// recompute it when they are shown again (scene outputs_update).
	wlr_scene_node_for_each_buffer(&server.scene->tree.node,
								   refresh_preferred_iter, NULL);
	// wp_color_management_output_v1 descriptions are built on request from
	// the live output; tell their clients to re-fetch (same as sdr_nits).
	wlr_color_manager_v1_notify_preferred_changed(
		server.scene->color_manager_v1);
}
void output_state_setup_hdr(Monitor *m, bool silent,
							struct wlr_output_state *state) {
	uint32_t render_format = m->wlr_output->render_format;
	const char *unsupported_reason = NULL;
	bool hdr_supported = output_supports_hdr(m, &unsupported_reason);
	bool hdr_succeeded = false;

	if (!hdr_supported) {
		if (!silent)
			mango_error(true, WLR_INFO, "HDR not supported on output %s: %s",
						m->wlr_output->name, unsupported_reason);
		return;
	}

	enum render_bit_depth depth = config.hdr_depth;
	if (depth == MANGO_RENDER_BIT_DEPTH_DEFAULT)
		depth = bit_depth_from_format(render_format);

	if (depth == MANGO_RENDER_BIT_DEPTH_10 &&
		bit_depth_from_format(render_format) == depth) {
		hdr_succeeded = true; // 10-bit was already set successfully last time;
							  // reuse it directly.
	} else if (depth == MANGO_RENDER_BIT_DEPTH_10) {
		hdr_succeeded = output_set_render_format(
			m, output_formats_10bit, ARRAY_SIZE(output_formats_10bit), state);
		if (!hdr_succeeded) {
			if (!silent)
				mango_error(true, WLR_INFO,
							"No 10 bit color formats supported, HDR disabled.");
			hdr_succeeded = output_set_render_format(
				m, output_formats_8bit, ARRAY_SIZE(output_formats_8bit), state);
			if (!hdr_succeeded) {
				if (!silent)
					mango_error(true, WLR_ERROR,
								"No 8 bit color formats supported!");
			}
		}
	} else {
		// Explicitly requires 8-bit or falls back automatically.
		hdr_succeeded = output_set_render_format(
			m, output_formats_8bit, ARRAY_SIZE(output_formats_8bit), state);
		if (!hdr_succeeded) {
			if (!silent)
				mango_error(true, WLR_ERROR,
							"No 8 bit color formats supported!");
		}
	}

	output_enable_hdr(m, state, hdr_succeeded, silent);
}
/* togglehdr[,on|off|toggle][,<monitor name>|all] -- apply to one output */
bool togglehdr_output(Monitor *target, bool want) {
	if (!target || !target->wlr_output->enabled || !target->scene_output)
		return false;

	if (want == target->hdr_enable)
		return false;

	// Check before mutating, so a refusal leaves the state untouched. This is
	// also what makes the "all" form safe when some outputs are SDR.
	const char *reason = NULL;
	if (want && !output_supports_hdr(target, &reason)) {
		wlr_log(WLR_INFO, "togglehdr: HDR unavailable on %s: %s",
				target->wlr_output->name, reason);
		return false;
	}

	// Snapshot both flags: output_enable_hdr() writes is_hdr_enabling before
	// the commit is attempted, so a failed commit must restore both or the two
	// disagree -- mango would render SDR on a connector still in PQ.
	bool prev_enable = target->hdr_enable;
	bool prev_enabling = target->is_hdr_enabling;

	target->hdr_enable = want;

	if (want)
		output_state_setup_hdr(target, false, &target->pending);
	else
		output_enable_hdr(target, &target->pending, false, false);

	// wlroots damages the whole output for a geometry, transform, scale or
	// rendered gamma LUT change, but not for an image description change, which
	// also changes how every pixel is encoded. Without this, anything left
	// undamaged keeps the luminance mapping it had when last drawn.
	wlr_output_schedule_frame(target->wlr_output);
	wlr_damage_ring_add_whole(&target->scene_output->damage_ring);

	// Swapping the image description reconfigures the output; wlroots refuses
	// such a commit unless the disruption is explicitly allowed.
	target->pending.allow_reconfiguration = true;

	if (!mango_scene_output_commit(target->scene_output, &target->pending)) {
		wlr_log(WLR_ERROR, "togglehdr: commit failed on %s, reverting",
				target->wlr_output->name);
		target->hdr_enable = prev_enable;
		target->is_hdr_enabling = prev_enabling;
		// The commit helper only recycles pending on success.
		wlr_output_state_finish(&target->pending);
		wlr_output_state_init(&target->pending);
		return false;
	}

	wlr_output_effective_resolution(target->wlr_output, &target->m.width,
									&target->m.height);
	return true;
}
/* Every pixel's mapping changes: redraw whole outputs. */
static void hdr_damage_all_outputs(void) {
	Monitor *m = NULL;
	wl_list_for_each(m, &server.monitors, link) {
		if (!m->scene_output)
			continue;
		wlr_scene_output_damage_whole(m->scene_output);
		wlr_output_schedule_frame(m->wlr_output);
	}
}

void hdr_apply_sdr_nits(float nits) {
	if (nits < 80.0f)
		nits = 80.0f;
	if (nits > 1000.0f)
		nits = 1000.0f;
	if (nits == wlr_color_get_pq_reference_luminance())
		return;

	wlr_color_set_pq_reference_luminance(nits);
	if (server.scene && server.scene->color_manager_v1)
		wlr_color_manager_v1_notify_preferred_changed(
			server.scene->color_manager_v1);

	hdr_damage_all_outputs();
}

float hdr_get_sdr_nits(void) { return wlr_color_get_pq_reference_luminance(); }

/* How far SDR content on PQ outputs is stretched from sRGB towards the
 * panel's native primaries: 0 = accurate, 1 = native (gamescope-like, the
 * wlroots default). PQ content is never stretched. */
void hdr_apply_sdr_gamut(float wideness) {
	if (wideness < 0.0f)
		wideness = 0.0f;
	if (wideness > 1.0f)
		wideness = 1.0f;
	if (wideness == wlr_color_get_sdr_gamut_wideness())
		return;
	wlr_color_set_sdr_gamut_wideness(wideness);
	hdr_damage_all_outputs();
}

float hdr_get_sdr_gamut(void) { return wlr_color_get_sdr_gamut_wideness(); }

/* Apply the sdr_nits / sdr_gamut options. At startup they always apply. On a
 * config reload they apply only if the option's value in the config changed,
 * so a value set live (mmsg dispatch sdr_nits, the brightness slider) survives
 * reloads. Re-applying the config value on every reload dropped SDR white back
 * to the default 203 nits until something set it again: a visible brightness
 * flicker on each reload (Super+F12, saving any config file, ...). */
void hdr_apply_config(bool startup) {
	static float applied_nits, applied_gamut;
	static int32_t applied_filter;

	if (startup || config.sdr_nits != applied_nits)
		hdr_apply_sdr_nits(config.sdr_nits);
	if (startup || config.sdr_gamut != applied_gamut)
		hdr_apply_sdr_gamut(config.sdr_gamut);
	if (startup || config.color_filter != applied_filter)
		hdr_apply_color_filter(config.color_filter);
	applied_nits = config.sdr_nits;
	applied_gamut = config.sdr_gamut;
	applied_filter = config.color_filter;
}

/* Row-major 3x3 matrices in linear sRGB. Grayscale is BT.709 luminance; the
 * colour-blindness ones are daltonisation (Fidaner et al., the method KWin's
 * colour blindness correction uses): x + E * (x - simulate(x)), folded into
 * one matrix. Rows sum to 1, so white and greys are unchanged. */
static const struct {
	const char *name;
	float matrix[9];
} color_filters[] = {
	[COLOR_FILTER_NONE] = {"none", {0}},
	[COLOR_FILTER_GRAYSCALE] = {"grayscale",
								{0.2126f, 0.7152f, 0.0722f, 0.2126f, 0.7152f,
								 0.0722f, 0.2126f, 0.7152f, 0.0722f}},
	[COLOR_FILTER_PROTANOPIA] = {"protanopia",
								 {1.0f, 0.0f, 0.0f, 0.508949f, 0.491054f,
								  0.000001f, 0.617327f, -0.617323f, 1.000001f}},
	[COLOR_FILTER_DEUTERANOPIA] = {"deuteranopia",
								   {1.0f, 0.0f, 0.0f, 0.202325f, 0.797674f,
									0.0f, 0.517411f, -0.517413f, 1.0f}},
	[COLOR_FILTER_TRITANOPIA] = {"tritanopia",
								 {1.0f, 0.0f, 0.0f, -0.138536f, 1.138538f,
								  0.0f, 3.365585f, -3.365629f, 0.999995f}},
};

#define COLOR_FILTER_COUNT (sizeof(color_filters) / sizeof(color_filters[0]))

static int32_t current_color_filter = COLOR_FILTER_NONE;

int32_t color_filter_from_name(const char *name) {
	if (name == NULL || name[0] == '\0' || strcmp(name, "off") == 0)
		return COLOR_FILTER_NONE;
	if (strcmp(name, "greyscale") == 0)
		return COLOR_FILTER_GRAYSCALE;
	for (size_t i = 0; i < COLOR_FILTER_COUNT; i++) {
		if (strcmp(name, color_filters[i].name) == 0)
			return (int32_t)i;
	}
	return -1;
}

const char *color_filter_name(int32_t filter) {
	if (filter < 0 || (size_t)filter >= COLOR_FILTER_COUNT)
		return "none";
	return color_filters[filter].name;
}

void hdr_apply_color_filter(int32_t filter) {
	if (filter < 0 || (size_t)filter >= COLOR_FILTER_COUNT)
		filter = COLOR_FILTER_NONE;
	if (filter == current_color_filter)
		return;
	current_color_filter = filter;
	wlr_color_set_filter(filter == COLOR_FILTER_NONE
							 ? NULL
							 : color_filters[filter].matrix);
	hdr_damage_all_outputs();
}

int32_t hdr_get_color_filter(void) { return current_color_filter; }

/* color_filter,<none|grayscale|protanopia|deuteranopia|tritanopia>: naming
 * the active filter again turns it off, so one keybind toggles it. */
int32_t set_color_filter(const Arg *arg) {
	if (arg->i < 0) {
		wlr_log(WLR_ERROR, "color_filter: unknown filter");
		return 0;
	}
	hdr_apply_color_filter(arg->i == current_color_filter ? COLOR_FILTER_NONE
														  : arg->i);
	return 0;
}

/* sdr_gamut,<0-1> */
int32_t set_sdr_gamut(const Arg *arg) {
	if (!(arg->f >= 0.0f && arg->f <= 1.0f)) {
		wlr_log(WLR_ERROR, "sdr_gamut: expected a value from 0 to 1, got %f",
				arg->f);
		return 0;
	}
	hdr_apply_sdr_gamut(arg->f);
	return 0;
}

/* sdr_nits,<80-1000>: SDR white level on HDR (PQ) outputs, applied live. */
int32_t set_sdr_nits(const Arg *arg) {
	if (!(arg->f >= 80.0f && arg->f <= 1000.0f)) {
		wlr_log(WLR_ERROR, "sdr_nits: expected a value from 80 to 1000, got %f",
				arg->f);
		return 0;
	}
	hdr_apply_sdr_nits(arg->f);
	return 0;
}

int32_t toggle_hdr(const Arg *arg) {
	// arg->i: 1 = on, 0 = off, -1 = toggle (also the default when no argument
	// was given, so a bare `togglehdr` binding does the obvious thing).
	if (arg->v && strcmp(arg->v, "all") == 0) {
		Monitor *m = NULL;
		bool want;

		if (arg->i < 0) {
			// One decision for every output: flipping each against its own
			// state would leave a multi-monitor desk half on and half off, and
			// the next press would swap the halves instead of converging.
			bool any_on = false;
			wl_list_for_each(m, &server.monitors, link) {
				if (m->wlr_output->enabled && m->hdr_enable) {
					any_on = true;
					break;
				}
			}
			want = !any_on;
		} else {
			want = arg->i != 0;
		}

		wl_list_for_each(m, &server.monitors, link) togglehdr_output(m, want);
		return 0;
	}

	Monitor *m = NULL, *target = NULL;

	if (arg->v && *arg->v) {
		wl_list_for_each(m, &server.monitors, link) {
			if (m->wlr_output->enabled &&
				strcmp(m->wlr_output->name, arg->v) == 0) {
				target = m;
				break;
			}
		}
		if (!target) {
			wlr_log(WLR_ERROR, "togglehdr: no enabled output named %s", arg->v);
			return 0;
		}
	} else {
		target = server.selected_monitor;
	}

	if (!target)
		return 0;

	togglehdr_output(target, arg->i < 0 ? !target->hdr_enable : (arg->i != 0));
	return 0;
}

static uint32_t output_formats_8bit[] = {
	DRM_FORMAT_XRGB8888, DRM_FORMAT_XBGR8888, DRM_FORMAT_RGBX8888,
	DRM_FORMAT_BGRX8888, DRM_FORMAT_ARGB8888, DRM_FORMAT_ABGR8888,
	DRM_FORMAT_RGBA8888, DRM_FORMAT_BGRA8888, DRM_FORMAT_RGB888,
	DRM_FORMAT_BGR888,
};

static uint32_t output_formats_10bit[] = {
	DRM_FORMAT_XRGB2101010, DRM_FORMAT_XBGR2101010, DRM_FORMAT_RGBX1010102,
	DRM_FORMAT_BGRX1010102, DRM_FORMAT_ARGB2101010, DRM_FORMAT_ABGR2101010,
	DRM_FORMAT_RGBA1010102, DRM_FORMAT_BGRA1010102,
};
