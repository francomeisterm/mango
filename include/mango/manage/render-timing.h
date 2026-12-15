#ifndef __MANAGE_RENDER_TIMING_H__
#define __MANAGE_RENDER_TIMING_H__ 1

#include "mango/common/types.h"
#include <stdbool.h>
#include <stdint.h>

struct wlr_scene_output_state_options;

/*
 * Late compositing, after KWin's RenderLoop (and sway's max_render_time):
 * instead of compositing right after a vblank, wait until just before the
 * next one, leaving the predicted render time plus a margin, so the frame
 * shows the newest client buffers and cursor position.
 *
 * max_render_time: 0 off (default), -1 auto (KWin-like: max of the last 32
 * measured CPU+GPU frame times plus a margin that grows on missed vblanks),
 * N > 0 a fixed budget in ms. Skipped while VRR or tearing is active.
 */
void render_timing_monitor_init(Monitor *m);
void render_timing_monitor_finish(Monitor *m);
/* From the output frame event: true if the frame was deferred (the
 * callback renders it later). */
bool render_timing_defer(Monitor *m);
/* Around mango_scene_output_commit. */
void render_timing_before_commit(Monitor *m,
								 struct wlr_scene_output_state_options *opts);
void render_timing_after_commit(Monitor *m, bool committed);
struct cJSON;
/* Adds "render_timing" (mode, budget, last 10 s window) for mmsg. */
void render_timing_json(Monitor *m, struct cJSON *resp);

#endif
