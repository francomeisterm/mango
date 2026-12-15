#include "mango/manage/magnifier.h"
#include "mango/input/shake-cursor.h"
#include "mango/common/server.h"
#include "mango/config/parse.h"
#include <math.h>
#include <time.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_seat.h>

#define SHAKE_HISTORY 64
#define SHAKE_INTERVAL_MS 1000
#define SHAKE_MIN_DIAGONAL 100.0
#define SHAKE_HOLD_MS 2000
#define SHAKE_ANIM_MS 200
#define SHAKE_TICK_MS 8
#define SHAKE_MAX_MAGNIFICATION 8.0

struct shake_point {
	double x, y;
	uint32_t time;
};

static struct {
	struct shake_point hist[SHAKE_HISTORY];
	int32_t n;
	double current, target, from;
	int64_t anim_start;
	struct wl_event_source *anim_timer, *deflate_timer;
} shake = {.current = 1.0, .target = 1.0};

static int64_t now_msec(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void apply_scale(double s) {
	shake.current = s;
	if (server.cursor && server.output_layout)
		wlr_cursor_set_scale(server.cursor,
							 (float)s * magnifier_cursor_scale());
}

static double ease_in_out_cubic(double t) {
	return t < 0.5 ? 4 * t * t * t : 1 - pow(-2 * t + 2, 3) / 2;
}

static int32_t anim_tick(void *data) {
	double t = (double)(now_msec() - shake.anim_start) / SHAKE_ANIM_MS;
	if (t >= 1.0) {
		apply_scale(shake.target);
		return 0;
	}
	apply_scale(shake.from + (shake.target - shake.from) * ease_in_out_cubic(t));
	wl_event_source_timer_update(shake.anim_timer, SHAKE_TICK_MS);
	return 0;
}

static void animate_to(double target) {
	if (target == shake.target)
		return;
	shake.from = shake.current;
	shake.target = target;
	shake.anim_start = now_msec();
	anim_tick(NULL);
}

static int32_t deflate(void *data) {
	animate_to(1.0);
	return 0;
}

static bool same_sign(double a, double b) {
	const double tol = 1; /* tiny moves count as any direction */
	return (a >= -tol && b >= -tol) || (a <= tol && b <= tol);
}

/* KWin's ShakeDetector::update. */
static bool detect(double x, double y, uint32_t time) {
	int32_t keep = 0;
	while (keep < shake.n && time - shake.hist[keep].time >= SHAKE_INTERVAL_MS)
		keep++;
	if (keep > 0) {
		for (int32_t i = keep; i < shake.n; i++)
			shake.hist[i - keep] = shake.hist[i];
		shake.n -= keep;
	}

	if (shake.n >= 2) {
		struct shake_point *last = &shake.hist[shake.n - 1];
		struct shake_point *prev = &shake.hist[shake.n - 2];
		if (same_sign(last->x - prev->x, x - last->x) &&
			same_sign(last->y - prev->y, y - last->y)) {
			*last = (struct shake_point){x, y, time};
			return false;
		}
	}
	if (shake.n == SHAKE_HISTORY) {
		for (int32_t i = 1; i < shake.n; i++)
			shake.hist[i - 1] = shake.hist[i];
		shake.n--;
	}
	shake.hist[shake.n++] = (struct shake_point){x, y, time};

	double left = shake.hist[0].x, right = left;
	double top = shake.hist[0].y, bottom = top, distance = 0;
	for (int32_t i = 1; i < shake.n; i++) {
		double dx = shake.hist[i].x - shake.hist[i - 1].x;
		double dy = shake.hist[i].y - shake.hist[i - 1].y;
		distance += sqrt(dx * dx + dy * dy);
		left = fmin(left, shake.hist[i].x);
		right = fmax(right, shake.hist[i].x);
		top = fmin(top, shake.hist[i].y);
		bottom = fmax(bottom, shake.hist[i].y);
	}
	double diagonal = hypot(right - left, bottom - top);
	if (diagonal < SHAKE_MIN_DIAGONAL)
		return false;
	if (distance / diagonal > config.shake_cursor_sensitivity) {
		shake.n = 0;
		return true;
	}
	return false;
}

void shake_cursor_motion(uint32_t time_msec) {
	if (!config.shake_cursor || !shake.anim_timer)
		return;
	/* KWin: not while dragging, nor with a locked/confined pointer. */
	if (server.seat->pointer_state.button_count > 0 ||
		server.active_constraint || server.session_locked) {
		shake.n = 0;
		return;
	}
	if (!time_msec)
		time_msec = (uint32_t)now_msec();
	if (!detect(server.cursor->x, server.cursor->y, time_msec))
		return;

	double mag = shake.target == 1.0 ? config.shake_cursor_magnification
									 : shake.target + 1.0;
	animate_to(fmin(mag, SHAKE_MAX_MAGNIFICATION));
	wl_event_source_timer_update(shake.deflate_timer, SHAKE_HOLD_MS);
}

void shake_cursor_refresh(void) { apply_scale(shake.current); }

void shake_cursor_reset(void) {
	shake.n = 0;
	if (shake.deflate_timer)
		wl_event_source_timer_update(shake.deflate_timer, 0);
	if (shake.anim_timer)
		wl_event_source_timer_update(shake.anim_timer, 0);
	shake.target = 1.0;
	if (shake.current != 1.0)
		apply_scale(1.0);
}

void shake_cursor_init(void) {
	struct wl_event_loop *loop = wl_display_get_event_loop(server.display);
	shake.anim_timer = wl_event_loop_add_timer(loop, anim_tick, NULL);
	shake.deflate_timer = wl_event_loop_add_timer(loop, deflate, NULL);
}

void shake_cursor_finish(void) {
	if (shake.anim_timer)
		wl_event_source_remove(shake.anim_timer);
	if (shake.deflate_timer)
		wl_event_source_remove(shake.deflate_timer);
	shake.anim_timer = shake.deflate_timer = NULL;
}
