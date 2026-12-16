#ifndef __EXT_PROTOCOL_HDR_H__
#define __EXT_PROTOCOL_HDR_H__ 1

#include "mango/common/types.h"
#include "mango/config/parse.h"
#include "mango/dispatch/bind.h"
#include <drm_fourcc.h>
#include <stdbool.h>
#include <stdint.h>

#define ARRAY_SIZE(arr) (sizeof(arr) / sizeof((arr)[0]))

/* Declarations */

bool output_set_render_format(Monitor *m, uint32_t candidates[], size_t count,
							  struct wlr_output_state *state);
bool output_format_in_candidates(uint32_t format, uint32_t candidates[],
								 size_t count);
enum render_bit_depth bit_depth_from_format(uint32_t render_format);
bool output_supports_hdr(const Monitor *m, const char **reason);
void output_enable_hdr(Monitor *m, struct wlr_output_state *os, bool enabled,
					   bool silent);
void output_state_setup_hdr(Monitor *m, bool silent,
							struct wlr_output_state *state);
/* togglehdr[,on|off|toggle][,<monitor name>|all] -- apply to one output */
bool togglehdr_output(Monitor *target, bool want);
int32_t toggle_hdr(const Arg *arg);
/* SDR white level (PQ reference luminance) on HDR outputs, 80-1000 nits. */
void hdr_apply_sdr_nits(float nits);
float hdr_get_sdr_nits(void);
int32_t set_sdr_nits(const Arg *arg);
/* SDR gamut stretch on HDR outputs, 0 (sRGB) - 1 (panel native). */
void hdr_apply_sdr_gamut(float wideness);
float hdr_get_sdr_gamut(void);
int32_t set_sdr_gamut(const Arg *arg);

/* Accessibility colour filters (KWin-style), applied by the compositor in
 * linear light; on HDR outputs SDR games keep direct scanout through the
 * plane colour pipeline. */
enum hdr_color_filter {
	COLOR_FILTER_NONE = 0,
	COLOR_FILTER_GRAYSCALE,
	COLOR_FILTER_PROTANOPIA,
	COLOR_FILTER_DEUTERANOPIA,
	COLOR_FILTER_TRITANOPIA,
};
int32_t color_filter_from_name(const char *name);
const char *color_filter_name(int32_t filter);
void hdr_apply_color_filter(int32_t filter);
int32_t hdr_get_color_filter(void);
int32_t set_color_filter(const Arg *arg);
void hdr_apply_config(bool startup);
/* Luminance HDR clients are asked to target on this output: the monitor
 * rule's hdr_max_lum / hdr_max_avg_lum / hdr_min_lum, else the EDID's. */
void hdr_update_client_target(Monitor *m);

#endif
