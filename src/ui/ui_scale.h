/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_scale.h — the on-screen UI's size (display.ui_scale): 100, 90, 80 or
 * 70 % of the layout drawn for the 1280x720 canvas.
 *
 * The canvas itself never changes (SigmaStar's fbdev buffer is fixed when
 * the module loads, and every platform scales the UI plane to the output);
 * what shrinks is the UI in it: every pixel size of the design tokens
 * (theme_tokens.h) and of the pages goes through UI_PX, and the fonts are
 * the Montserrat sizes theme.json gives for the scale. What has to stay
 * exact does not go through it: one-pixel lines and borders, the focus
 * ring, the video tiles and their colour-key holes, the pointer.
 *
 * The scale is set before the UI is built (ui_app.c), and a change
 * rebuilds it: nothing keeps a scaled size across ui_scale_set. */
#ifndef UI_SCALE_H
#define UI_SCALE_H

#include "lvgl.h"

/* The sizes the UI can take, largest first. */
#define UI_SCALES 4
extern const int ui_scales[UI_SCALES];      /* 100, 90, 80, 70 */
#define UI_SCALE_DEFAULT 80

/* The size in percent, one of ui_scales. */
extern int ui_scale_pct;

/* Set the size: `pct` is taken as the nearest of ui_scales. Returns the
 * one in force. */
int ui_scale_set(int pct);
/* The nearest of ui_scales to `pct`. */
int ui_scale_nearest(int pct);

/* `v` pixels at 100 % at the UI's size, rounded (half away from zero).
 * LVGL's special values (LV_PCT, LV_SIZE_CONTENT) pass through, so
 * UI_PX(LV_PCT(50)) is LV_PCT(50). */
static inline int32_t ui_px(int32_t v)
{
    if (LV_COORD_IS_SPEC(v)) return v;
    return v >= 0 ? (v * ui_scale_pct + 50) / 100 : -((-v * ui_scale_pct + 50) / 100);
}
#define UI_PX(v) ui_px(v)

/* The theme's font `i` (VG_FONT_I_SM ...: theme_tokens.h) at the UI's
 * size, and its size in pixels. */
const lv_font_t *ui_font(int i);
int              ui_font_px(int i);
/* A built-in Montserrat of `px` (the nearest compiled in). */
const lv_font_t *ui_montserrat(int px);

#endif /* UI_SCALE_H */
