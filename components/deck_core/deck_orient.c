/*
 * Auto-rotate decision: reads the accelerometer through deck_hal, debounces
 * a sustained tilt, and swaps the display between landscape and portrait.
 * Modeled on deck_saver.c's shape (its own hal_cfg-backed setting, ticked
 * once a second from the shared status-bar timer).
 */
#include "deck_orient.h"

#include "deck_boot.h"
#include "deck_hal.h"
#include "deck_saver.h"
#include "deck_shell.h"

#define ORIENT_ON_MG        700  /* ~44 degrees of tilt toward an edge */
#define ORIENT_MARGIN_MG    200  /* dominant axis must beat the other by this */
#define ORIENT_STABLE_TICKS 2    /* consecutive agreeing ticks before committing */

static int s_cand = -1; /* candidate hal_orient_t, -1 = none yet */
static int s_streak;

bool deck_orient_enabled(void) { return hal_cfg_get_i32("auto_rotate", 0) != 0; }

void deck_orient_set_enabled(bool on)
{
    hal_cfg_set_i32("auto_rotate", on ? 1 : 0);
    s_cand   = -1;
    s_streak = 0;
}

static void commit(hal_orient_t o)
{
    s_cand   = -1;
    s_streak = 0;
    if (hal_display_orient() == o) return;
    if (hal_display_set_orient(o)) deck_shell_rebuild();
}

/* -1 = no opinion (flat, diagonal, or neither edge is clearly down): hold. */
static int decide(const hal_imu_t *a)
{
    int ax = a->x_mg < 0 ? -a->x_mg : a->x_mg;
    int ay = a->y_mg < 0 ? -a->y_mg : a->y_mg;
    if (a->x_mg >= ORIENT_ON_MG && ax >= ay + ORIENT_MARGIN_MG) return HAL_ORIENT_PORTRAIT;
    if (a->y_mg >= ORIENT_ON_MG && ay >= ax + ORIENT_MARGIN_MG) return HAL_ORIENT_LANDSCAPE;
    return -1;
}

void deck_orient_tick(void)
{
    if (!deck_orient_enabled()) {
        s_cand   = -1;
        s_streak = 0;
        return;
    }
    /* Not while something is covering the screen anyway: a rebuild mid-boot,
     * mid-sleep or mid-screensaver would just fight those states. */
    if (deck_boot_active() || deck_shell_sleeping() || deck_saver_active()) return;

    if (hal_kbd_present()) {
        /* Keyboard attached: landscape, no debounce -- snap back immediately. */
        if (hal_display_orient() != HAL_ORIENT_LANDSCAPE) commit(HAL_ORIENT_LANDSCAPE);
        s_cand   = -1;
        s_streak = 0;
        return;
    }

    hal_imu_t a;
    hal_imu_read(&a);
    int want = a.valid ? decide(&a) : -1;
    if (want < 0 || want == (int)hal_display_orient()) {
        s_cand   = -1;
        s_streak = 0;
        return;
    }
    if (want != s_cand) {
        s_cand   = want;
        s_streak = 1;
        return;
    }
    if (++s_streak >= ORIENT_STABLE_TICKS) commit((hal_orient_t)want);
}
