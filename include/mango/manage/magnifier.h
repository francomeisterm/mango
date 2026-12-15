#ifndef __MANAGE_MAGNIFIER_H__
#define __MANAGE_MAGNIFIER_H__ 1

#include "mango/common/types.h"

/*
 * Screen magnifier, after KWin's zoom effect in "proportional" tracking:
 * the monitor under the cursor is magnified so that the point under the
 * cursor stays where it is, so input needs no remapping. The cursor is
 * magnified along. Dispatcher: magnify,<+d|-d|absolute> (1 or 0 = off).
 * ("zoom" is dwl's swap-with-master.)
 */
void magnifier_init(void);
void magnifier_finish(void);
/* Call after the cursor moved. */
void magnifier_cursor_moved(void);
/* Zoom of the monitor under the cursor (1 if none). */
float magnifier_cursor_scale(void);

#endif
