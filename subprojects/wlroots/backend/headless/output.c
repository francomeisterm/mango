#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <wlr/render/color.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/types/wlr_output_layer.h>
#include <wlr/util/log.h>
#include "backend/headless.h"
#include "types/wlr_output.h"

static const uint32_t SUPPORTED_OUTPUT_STATE =
	WLR_OUTPUT_STATE_BACKEND_OPTIONAL |
	WLR_OUTPUT_STATE_BUFFER |
	WLR_OUTPUT_STATE_ENABLED |
	WLR_OUTPUT_STATE_MODE;

static size_t last_output_num = 0;

// Test-only: WLR_HEADLESS_HDR=1 makes headless outputs accept BT.2020/PQ image
// descriptions and render formats, with fake EDID HDR luminances
// (WLR_HEADLESS_HDR_PEAK, default 446), so HDR paths can be tested headless.
static bool headless_vblank_clock(void) {
	const char *env = getenv("WLR_HEADLESS_VBLANK");
	return env != NULL && strcmp(env, "1") == 0;
}

static int64_t headless_now_ns(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static bool headless_hdr(void) {
	const char *env = getenv("WLR_HEADLESS_HDR");
	return env != NULL && strcmp(env, "1") == 0;
}

static struct wlr_headless_output *headless_output_from_output(
		struct wlr_output *wlr_output) {
	assert(wlr_output_is_headless(wlr_output));
	struct wlr_headless_output *output = wl_container_of(wlr_output, output, wlr_output);
	return output;
}

static void output_update_refresh(struct wlr_headless_output *output,
		int32_t refresh) {
	if (refresh <= 0) {
		refresh = HEADLESS_DEFAULT_REFRESH;
	}

	output->frame_delay = 1000000 / refresh;
}

static size_t output_get_gamma_size(struct wlr_output *wlr_output) {
	return headless_hdr() ? 256 : 0;
}

static bool output_test(struct wlr_output *wlr_output,
		const struct wlr_output_state *state) {
	uint32_t supported = SUPPORTED_OUTPUT_STATE;
	if (headless_hdr()) {
		// COLOR_TRANSFORM: a fake KMS gamma LUT (accepted, not applied).
		supported |= WLR_OUTPUT_STATE_IMAGE_DESCRIPTION |
			WLR_OUTPUT_STATE_RENDER_FORMAT | WLR_OUTPUT_STATE_COLOR_TRANSFORM;
	}
	uint32_t unsupported = state->committed & ~supported;
	if (unsupported != 0) {
		wlr_log(WLR_DEBUG, "Unsupported output state fields: 0x%"PRIx32,
			unsupported);
		return false;
	}

	if (state->committed & WLR_OUTPUT_STATE_MODE) {
		assert(state->mode_type == WLR_OUTPUT_STATE_MODE_CUSTOM);
	}

	if (state->committed & WLR_OUTPUT_STATE_LAYERS) {
		for (size_t i = 0; i < state->layers_len; i++) {
			state->layers[i].accepted = true;
		}
	}

	return true;
}

static bool output_commit(struct wlr_output *wlr_output,
		const struct wlr_output_state *state) {
	struct wlr_headless_output *output =
		headless_output_from_output(wlr_output);

	if (!output_test(wlr_output, state)) {
		return false;
	}

	if (state->committed & WLR_OUTPUT_STATE_MODE) {
		output_update_refresh(output, state->custom_mode.refresh);
	}

	if (output_pending_enabled(wlr_output, state) && headless_vblank_clock()) {
		int32_t mhz = state->committed & WLR_OUTPUT_STATE_MODE ?
			state->custom_mode.refresh : wlr_output->refresh;
		int64_t period = 1000000000000LL / (mhz > 0 ? mhz : HEADLESS_DEFAULT_REFRESH);
		int64_t now = headless_now_ns();
		int64_t next = (now / period + 1) * period;
		output->pending_vblank_ns = next;
		output->pending_commit_seq = wlr_output->commit_seq + 1;
		int delay_ms = (int)((next - now + 999999) / 1000000);
		wl_event_source_timer_update(output->frame_timer, delay_ms > 0 ? delay_ms : 1);
	} else if (output_pending_enabled(wlr_output, state)) {
		struct wlr_output_event_present present_event = {
			.commit_seq = wlr_output->commit_seq + 1,
			.presented = true,
		};
		output_defer_present(wlr_output, present_event);

		wl_event_source_timer_update(output->frame_timer, output->frame_delay);
	}

	return true;
}

static bool output_set_cursor(struct wlr_output *wlr_output,
		struct wlr_buffer *buffer, int hotspot_x, int hotspot_y) {
	return true;
}

static bool output_move_cursor(struct wlr_output *wlr_output, int x, int y) {
	return true;
}

static void output_destroy(struct wlr_output *wlr_output) {
	struct wlr_headless_output *output = headless_output_from_output(wlr_output);

	wlr_output_finish(wlr_output);

	wl_list_remove(&output->link);
	wl_event_source_remove(output->frame_timer);
	free(output);
}

static const struct wlr_output_impl output_impl = {
	.destroy = output_destroy,
	.test = output_test,
	.get_gamma_size = output_get_gamma_size,
	.commit = output_commit,
	.set_cursor = output_set_cursor,
	.move_cursor = output_move_cursor,
};

bool wlr_output_is_headless(const struct wlr_output *wlr_output) {
	return wlr_output->impl == &output_impl;
}

static int signal_frame(void *data) {
	struct wlr_headless_output *output = data;
	if (output->pending_vblank_ns) {
		int32_t mhz = output->wlr_output.refresh;
		struct wlr_output_event_present present_event = {
			.commit_seq = output->pending_commit_seq,
			.presented = true,
			.when = {
				.tv_sec = output->pending_vblank_ns / 1000000000LL,
				.tv_nsec = output->pending_vblank_ns % 1000000000LL,
			},
			.refresh = (int)(1000000000000LL / (mhz > 0 ? mhz : HEADLESS_DEFAULT_REFRESH)),
		};
		output->pending_vblank_ns = 0;
		wlr_output_send_present(&output->wlr_output, &present_event);
	}
	wlr_output_send_frame(&output->wlr_output);
	return 0;
}

struct wlr_output *wlr_headless_add_output(struct wlr_backend *wlr_backend,
		unsigned int width, unsigned int height) {
	struct wlr_headless_backend *backend =
		headless_backend_from_backend(wlr_backend);

	struct wlr_headless_output *output = calloc(1, sizeof(*output));
	if (output == NULL) {
		wlr_log(WLR_ERROR, "Failed to allocate wlr_headless_output");
		return NULL;
	}
	output->backend = backend;
	struct wlr_output *wlr_output = &output->wlr_output;

	struct wlr_output_state state;
	wlr_output_state_init(&state);
	wlr_output_state_set_custom_mode(&state, width, height, 0);

	wlr_output_init(wlr_output, &backend->backend, &output_impl, backend->event_loop, &state);
	wlr_output_state_finish(&state);

	output_update_refresh(output, 0);

	if (headless_hdr()) {
		const char *peak_env = getenv("WLR_HEADLESS_HDR_PEAK");
		float peak = peak_env != NULL ? strtof(peak_env, NULL) : 446.0f;
		wlr_output->supported_primaries =
			WLR_COLOR_NAMED_PRIMARIES_SRGB | WLR_COLOR_NAMED_PRIMARIES_BT2020;
		wlr_output->supported_transfer_functions =
			WLR_COLOR_TRANSFER_FUNCTION_SRGB | WLR_COLOR_TRANSFER_FUNCTION_GAMMA22 |
			WLR_COLOR_TRANSFER_FUNCTION_ST2084_PQ;
		wlr_output->hdr_target_luminance.min = 0.1043f;
		wlr_output->hdr_target_luminance.max = peak;
		wlr_output->hdr_target_luminance.max_frame_average = peak;
		// A P3-like native gamut, so the SDR gamut boost paths run too.
		static const struct wlr_color_primaries p3 = {
			.red = { 0.680, 0.320 }, .green = { 0.265, 0.690 },
			.blue = { 0.150, 0.060 }, .white = { 0.3127, 0.3290 },
		};
		wlr_output->default_primaries = &p3;
	}

	size_t output_num = ++last_output_num;

	char name[64];
	snprintf(name, sizeof(name), "HEADLESS-%zu", output_num);
	wlr_output_set_name(wlr_output, name);

	char description[128];
	snprintf(description, sizeof(description), "Headless output %zu", output_num);
	wlr_output_set_description(wlr_output, description);

	output->frame_timer = wl_event_loop_add_timer(backend->event_loop, signal_frame, output);

	wl_list_insert(&backend->outputs, &output->link);

	if (backend->started) {
		wl_signal_emit_mutable(&backend->backend.events.new_output, wlr_output);
	}

	return wlr_output;
}
