#include "mango/manage/magnifier.h"
#include "mango/common/server.h"
#include "mango/dispatch/bind.h"
#include "mango/input/shake-cursor.h"
#include "mango/manage/monitor.h"
#include <math.h>
#include <time.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>

#define ZOOM_MIN 1.0f
#define ZOOM_MAX 16.0f
#define ZOOM_ANIM_MS 150
#define ZOOM_TICK_MS 8

static struct wl_event_source *zoom_timer;

static int64_t now_msec(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static float mon_zoom(Monitor *m) { return m->zoom > 1.0f ? m->zoom : 1.0f; }

static void update_view(Monitor *m) {
	if (!m || !m->scene_output || !m->wlr_output || !m->wlr_output->enabled)
		return;
	float z = mon_zoom(m);
	if (z <= 1.0f) {
		wlr_scene_output_set_zoom(m->scene_output, 1.0f, 0, 0);
		wlr_output_schedule_frame(m->wlr_output);
		return;
	}
	/* Proportional: the layout point under the cursor keeps its place. */
	double px = fmin(fmax(server.cursor->x, m->m.x), m->m.x + m->m.width);
	double py = fmin(fmax(server.cursor->y, m->m.y), m->m.y + m->m.height);
	double vx = px - (px - m->m.x) / z;
	double vy = py - (py - m->m.y) / z;
	wlr_scene_output_set_zoom(m->scene_output, z, vx, vy);
	wlr_output_schedule_frame(m->wlr_output);
}

float magnifier_cursor_scale(void) {
	if (!server.cursor)
		return 1.0f;
	Monitor *m = monitor_at_point(server.cursor->x, server.cursor->y);
	return m ? mon_zoom(m) : 1.0f;
}

void magnifier_cursor_moved(void) {
	Monitor *m;
	bool any = false;
	wl_list_for_each(m, &server.monitors, link) {
		if (mon_zoom(m) > 1.0f) {
			update_view(m);
			any = true;
		}
	}
	if (any)
		shake_cursor_refresh();
}

static double ease_out_cubic(double t) { return 1 - pow(1 - t, 3); }

static int32_t zoom_tick(void *data) {
	bool running = false;
	int64_t now = now_msec();
	Monitor *m;
	wl_list_for_each(m, &server.monitors, link) {
		if (m->zoom == m->zoom_target)
			continue;
		double t = (double)(now - m->zoom_anim_start) / ZOOM_ANIM_MS;
		if (t >= 1.0) {
			m->zoom = m->zoom_target;
		} else {
			m->zoom = m->zoom_from +
					  (m->zoom_target - m->zoom_from) * ease_out_cubic(t);
			running = true;
		}
		update_view(m);
	}
	shake_cursor_refresh();
	if (running)
		wl_event_source_timer_update(zoom_timer, ZOOM_TICK_MS);
	return 0;
}

static void zoom_monitor_to(Monitor *m, float target) {
	target = fminf(fmaxf(target, ZOOM_MIN), ZOOM_MAX);
	if (m->zoom < 1.0f)
		m->zoom = 1.0f;
	if (target == m->zoom_target && target == m->zoom)
		return;
	m->zoom_from = m->zoom;
	m->zoom_target = target;
	m->zoom_anim_start = now_msec();
	if (zoom_timer)
		zoom_tick(NULL);
}

int32_t magnifier_zoom(const Arg *arg) {
	Monitor *m = server.cursor
					 ? monitor_at_point(server.cursor->x, server.cursor->y)
					 : NULL;
	if (!m)
		m = server.selected_monitor;
	if (!m)
		return 0;
	float base = m->zoom_target > 1.0f ? m->zoom_target : 1.0f;
	float target = arg->i ? base + arg->f : arg->f;
	zoom_monitor_to(m, target);
	return 0;
}

void magnifier_init(void) {
	zoom_timer = wl_event_loop_add_timer(
		wl_display_get_event_loop(server.display), zoom_tick, NULL);
}

void magnifier_finish(void) {
	if (zoom_timer)
		wl_event_source_remove(zoom_timer);
	zoom_timer = NULL;
}
