#include "mango/manage/render-timing.h"
#include "mango/common/server.h"
#include "mango/config/parse.h"
#include "mango/ext-protocol/tearing.h"
#include "mango/manage/monitor.h"
#include <stdlib.h>
#include <string.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/log.h>
#include <cjson/cJSON.h>

#define RT_SAMPLES 32
#define RT_MIN_DELAY_NS 300000		   /* not worth a timer below 0.3 ms */
#define RT_BASE_MARGIN_NS 1500000	   /* KWin-like safety margin */
#define RT_MARGIN_STEP_NS 500000	   /* added per missed vblank */
#define RT_MAX_EXTRA_MARGIN_NS 4000000 /* cap of the learned extra margin */
#define RT_STATS_NS 10000000000LL	   /* debug stats every 10 s */

struct render_timing {
	Monitor *m;
	int timer_fd;
	struct wl_event_source *timer_source;
	bool deferred;

	struct wl_listener present;
	int64_t last_present_ns;
	int64_t refresh_ns;

	struct wlr_scene_timer scene_timer;
	bool scene_timer_armed;
	int64_t commit_start_ns, commit_cpu_ns;
	int64_t samples[RT_SAMPLES];
	int32_t nsamples, sample_idx;

	/* Set when a delayed frame was committed: the vblank it aimed at. */
	int64_t aimed_vblank_ns;
	int64_t extra_margin_ns;

	/* debug stats */
	int64_t stats_start_ns;
	uint32_t stats_frames, stats_delayed, stats_missed, stats_presented;
	int64_t stats_latency_sum_ns;
	int64_t composite_start_ns; /* last committed frame's composite start */
	/* the last complete 10 s window, for mmsg get monitor */
	uint32_t last_frames, last_delayed, last_missed;
	double last_latency_ms, last_budget_ms;
	uint64_t missed_total;
	int64_t stats_delay_sum_ns, stats_budget_sum_ns;
};

void handle_output_frame_render(Monitor *m);

static int64_t now_ns(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static int64_t ts_ns(const struct timespec *ts) {
	return (int64_t)ts->tv_sec * 1000000000LL + ts->tv_nsec;
}

static int64_t refresh_period_ns(struct render_timing *rt) {
	if (rt->refresh_ns > 0)
		return rt->refresh_ns;
	int32_t mhz = rt->m->wlr_output->refresh;
	return mhz > 0 ? 1000000000000LL / mhz : 0;
}

static int64_t budget_ns(struct render_timing *rt) {
	if (config.max_render_time > 0)
		return (int64_t)(config.max_render_time * 1000000.0f);
	/* auto */
	int64_t worst = 0;
	for (int32_t i = 0; i < rt->nsamples; i++)
		if (rt->samples[i] > worst)
			worst = rt->samples[i];
	if (rt->nsamples < 4)
		return 0; /* not enough data yet: render immediately */
	return worst + RT_BASE_MARGIN_NS + rt->extra_margin_ns;
}

static int timer_fired(int fd, uint32_t mask, void *data) {
	struct render_timing *rt = data;
	uint64_t expirations;
	if (read(fd, &expirations, sizeof(expirations)) < 0) {
		/* EAGAIN when disarmed in between */
	}
	if (!rt->deferred)
		return 0;
	rt->deferred = false;
	handle_output_frame_render(rt->m);
	return 0;
}

static void stats_tick(struct render_timing *rt, int64_t now) {
	if (rt->stats_start_ns == 0)
		rt->stats_start_ns = now;
	if (now - rt->stats_start_ns < RT_STATS_NS)
		return;
	if (rt->stats_frames > 0)
		wlr_log(WLR_DEBUG,
				"render timing %s: %u frames, composite->vblank %.2f ms, %u "
				"delayed (avg %.2f ms, budget %.2f ms), %u missed vblanks, "
				"extra margin %.2f ms",
				rt->m->wlr_output->name, rt->stats_frames,
				rt->stats_presented
					? rt->stats_latency_sum_ns / 1e6 / rt->stats_presented
					: 0.0,
				rt->stats_delayed,
				rt->stats_delayed ? rt->stats_delay_sum_ns / 1e6 /
										rt->stats_delayed
								  : 0.0,
				rt->stats_delayed ? rt->stats_budget_sum_ns / 1e6 /
										rt->stats_delayed
								  : 0.0,
				rt->stats_missed, rt->extra_margin_ns / 1e6);
	rt->last_frames = rt->stats_frames;
	rt->last_delayed = rt->stats_delayed;
	rt->last_missed = rt->stats_missed;
	rt->last_latency_ms =
		rt->stats_presented
			? rt->stats_latency_sum_ns / 1e6 / rt->stats_presented
			: 0.0;
	rt->last_budget_ms = rt->stats_delayed ? rt->stats_budget_sum_ns / 1e6 /
												 rt->stats_delayed
										   : 0.0;
	rt->stats_start_ns = now;
	rt->stats_frames = rt->stats_delayed = rt->stats_missed = 0;
	rt->stats_delay_sum_ns = rt->stats_budget_sum_ns = 0;
	rt->stats_presented = 0;
	rt->stats_latency_sum_ns = 0;
}

bool render_timing_defer(Monitor *m) {
	struct render_timing *rt = m->rt;
	if (!rt)
		return false;
	if (rt->deferred)
		return true; /* already waiting for this frame */

	int64_t now = now_ns();
	rt->stats_frames++;
	stats_tick(rt, now);
	if (config.max_render_time == 0)
		return false;

	struct wlr_output *o = m->wlr_output;
	/* KWin: no delay with VRR (the vblank follows us) or tearing. */
	if (o->adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED ||
		check_tearing_frame_allow(m))
		return false;

	int64_t period = refresh_period_ns(rt);
	int64_t budget = budget_ns(rt);
	if (period <= 0 || budget <= 0 || rt->last_present_ns == 0)
		return false;
	if (budget >= period)
		return false;

	/* The next vblank after now, from the last presentation. */
	int64_t next = rt->last_present_ns + period;
	while (next <= now)
		next += period;
	int64_t start = next - budget;
	if (start - now < RT_MIN_DELAY_NS)
		return false;

	struct itimerspec its = {0};
	its.it_value.tv_sec = start / 1000000000LL;
	its.it_value.tv_nsec = start % 1000000000LL;
	if (timerfd_settime(rt->timer_fd, TFD_TIMER_ABSTIME, &its, NULL) != 0)
		return false;
	rt->deferred = true;
	rt->aimed_vblank_ns = next;
	rt->stats_delayed++;
	rt->stats_delay_sum_ns += start - now;
	rt->stats_budget_sum_ns += budget;
	return true;
}

void render_timing_before_commit(Monitor *m,
								 struct wlr_scene_output_state_options *opts) {
	struct render_timing *rt = m->rt;
	if (!rt)
		return;
	rt->composite_start_ns = now_ns();
	if (config.max_render_time >= 0)
		return; /* only auto mode measures render times */

	/* The previous frame's GPU work is done by now (its vblank passed). */
	if (rt->scene_timer_armed) {
		int64_t gpu_total = rt->scene_timer.render_timer
								? wlr_scene_timer_get_duration_ns(&rt->scene_timer)
								: rt->scene_timer.pre_render_duration;
		if (gpu_total >= 0) {
			int64_t sample = gpu_total - rt->scene_timer.pre_render_duration +
							 rt->commit_cpu_ns;
			rt->samples[rt->sample_idx] = sample;
			rt->sample_idx = (rt->sample_idx + 1) % RT_SAMPLES;
			if (rt->nsamples < RT_SAMPLES)
				rt->nsamples++;
		}
		wlr_scene_timer_finish(&rt->scene_timer);
		rt->scene_timer_armed = false;
	}
	memset(&rt->scene_timer, 0, sizeof(rt->scene_timer));
	opts->timer = &rt->scene_timer;
	rt->scene_timer_armed = true;
	rt->commit_start_ns = now_ns();
}

void render_timing_after_commit(Monitor *m, bool committed) {
	struct render_timing *rt = m->rt;
	if (!rt)
		return;
	if (rt->scene_timer_armed && rt->commit_start_ns)
		rt->commit_cpu_ns = now_ns() - rt->commit_start_ns;
	rt->commit_start_ns = 0;
	if (!committed) {
		rt->aimed_vblank_ns = 0;
		rt->composite_start_ns = 0;
	}
}

static void handle_present(struct wl_listener *listener, void *data) {
	struct render_timing *rt = wl_container_of(listener, rt, present);
	struct wlr_output_event_present *event = data;
	if (!event->presented)
		return;
	int64_t when = ts_ns(&event->when);
	if (rt->composite_start_ns && when > rt->composite_start_ns) {
		rt->stats_latency_sum_ns += when - rt->composite_start_ns;
		rt->stats_presented++;
	}
	rt->composite_start_ns = 0;
	if (event->refresh > 0)
		rt->refresh_ns = event->refresh;
	int64_t period = refresh_period_ns(rt);

	if (rt->aimed_vblank_ns && period > 0) {
		if (when - rt->aimed_vblank_ns > period / 2) {
			rt->stats_missed++;
			rt->missed_total++;
			if (config.max_render_time < 0 &&
				rt->extra_margin_ns < RT_MAX_EXTRA_MARGIN_NS) {
				rt->extra_margin_ns += RT_MARGIN_STEP_NS;
				wlr_log(WLR_INFO,
						"render timing %s: missed a vblank by %.2f ms, margin "
						"+%.2f ms",
						rt->m->wlr_output->name,
						(when - rt->aimed_vblank_ns) / 1e6,
						rt->extra_margin_ns / 1e6);
			}
		} else if (config.max_render_time < 0 && rt->extra_margin_ns > 0 &&
				   rt->stats_frames % 600 == 0) {
			rt->extra_margin_ns -= RT_MARGIN_STEP_NS / 5; /* slow decay */
			if (rt->extra_margin_ns < 0)
				rt->extra_margin_ns = 0;
		}
	}
	rt->aimed_vblank_ns = 0;
	rt->last_present_ns = when;
}

void render_timing_monitor_init(Monitor *m) {
	struct render_timing *rt = calloc(1, sizeof(*rt));
	if (!rt)
		return;
	rt->m = m;
	rt->timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
	if (rt->timer_fd < 0) {
		free(rt);
		return;
	}
	rt->timer_source = wl_event_loop_add_fd(
		wl_display_get_event_loop(server.display), rt->timer_fd,
		WL_EVENT_READABLE, timer_fired, rt);
	rt->present.notify = handle_present;
	wl_signal_add(&m->wlr_output->events.present, &rt->present);
	m->rt = rt;
}

void render_timing_monitor_finish(Monitor *m) {
	struct render_timing *rt = m->rt;
	if (!rt)
		return;
	wl_list_remove(&rt->present.link);
	if (rt->timer_source)
		wl_event_source_remove(rt->timer_source);
	close(rt->timer_fd);
	if (rt->scene_timer_armed)
		wlr_scene_timer_finish(&rt->scene_timer);
	free(rt);
	m->rt = NULL;
}

void render_timing_json(Monitor *m, cJSON *resp) {
	struct render_timing *rt = m->rt;
	cJSON *o = cJSON_CreateObject();
	cJSON_AddStringToObject(o, "mode",
							config.max_render_time == 0  ? "off"
							: config.max_render_time < 0 ? "auto"
														 : "fixed");
	if (rt) {
		cJSON_AddNumberToObject(o, "budget_ms",
								config.max_render_time != 0
									? budget_ns(rt) / 1e6
									: 0.0);
		cJSON_AddNumberToObject(o, "extra_margin_ms", rt->extra_margin_ns / 1e6);
		cJSON_AddNumberToObject(o, "missed_vblanks_total",
								(double)rt->missed_total);
		cJSON *w = cJSON_CreateObject();
		cJSON_AddNumberToObject(w, "frames", rt->last_frames);
		cJSON_AddNumberToObject(w, "delayed", rt->last_delayed);
		cJSON_AddNumberToObject(w, "missed", rt->last_missed);
		cJSON_AddNumberToObject(w, "composite_to_vblank_ms",
								rt->last_latency_ms);
		cJSON_AddNumberToObject(w, "avg_budget_ms", rt->last_budget_ms);
		cJSON_AddItemToObject(o, "last_10s", w);
	}
	cJSON_AddItemToObject(resp, "render_timing", o);
}
