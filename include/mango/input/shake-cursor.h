#ifndef __INPUT_SHAKE_CURSOR_H__
#define __INPUT_SHAKE_CURSOR_H__ 1

#include <stdint.h>

/*
 * Shake to find the cursor, after KWin's shakecursor effect: a pointer path
 * much longer than its bounding box within 1 s magnifies the cursor (any
 * image: theme or client surface) for 2 s. Options: shake_cursor (0/1),
 * shake_cursor_sensitivity (path / diagonal, default 4),
 * shake_cursor_magnification (default 3; each further shake adds 1, max 8).
 */
void shake_cursor_init(void);
void shake_cursor_finish(void);
void shake_cursor_motion(uint32_t time_msec);
/* Drop any magnification right away (config reload, cursor theme change). */
void shake_cursor_reset(void);
/* Re-apply the cursor scale (shake x magnifier zoom). */
void shake_cursor_refresh(void);

#endif
