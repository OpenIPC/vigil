/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mosaic_mode.c — hal_display.h's output mode where KMS keeps it: the one
 * hal_init started, the screen's size (rockchip, intel). A platform that
 * switches its output's mode provides these itself (xiongmai). */
#include "hal_display.h"
#include "mosaic.h"

int hal_display_modes(vg_mode_t *out, int max)
{
    vg_mode_t m;
    mosaic_screen(&m);
    if (max < 1 || !m.w) return 0;
    *out = m;
    return 1;
}

void hal_display_mode(vg_mode_t *cur) { mosaic_screen(cur); }

int hal_display_set_mode(const vg_mode_t *m)
{
    vg_mode_t cur;
    mosaic_screen(&cur);
    return m->w == cur.w && m->h == cur.h && m->hz == cur.hz ? 0 : -1;
}

/* The output keeps the screen's mode: the monitor's own is not asked. */
int hal_display_preferred(vg_mode_t *m)
{
    (void)m;
    return -1;
}
