/* Auto-rotate: with SYSTEM > AUTO-ROTATE on ("auto_rotate", default off)
 * and the keyboard detached, tilt picks landscape or portrait. With the
 * keyboard attached the screen is forced back to landscape. Off: nothing
 * runs, the screen stays in whatever orientation it's already in. */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Call about once a second (the status bar does). */
void deck_orient_tick(void);

/* Saved setting ("auto_rotate"). */
bool deck_orient_enabled(void);
void deck_orient_set_enabled(bool on);

#ifdef __cplusplus
}
#endif
