/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_scale.c — the on-screen UI's size (see ui_scale.h). */
#include <stdlib.h>

#include "fonts/vg_fonts.h"
#include "theme_tokens.h"
#include "ui_scale.h"

const int ui_scales[UI_SCALES] = { 100, 90, 80, 70 };
int       ui_scale_pct = 100;

static const struct {
    int pct;
    int px[VG_FONT_N];
} k_fonts[VG_FONT_SCALES] = VG_FONT_TABLE;

static int g_font_row;              /* k_fonts' row of ui_scale_pct */

int ui_scale_nearest(int pct)
{
    int best = ui_scales[0];
    for (int i = 1; i < UI_SCALES; ++i)
        if (abs(ui_scales[i] - pct) < abs(best - pct)) best = ui_scales[i];
    return best;
}

int ui_scale_set(int pct)
{
    ui_scale_pct = ui_scale_nearest(pct);
    g_font_row = 0;
    for (int i = 0; i < VG_FONT_SCALES; ++i)
        if (abs(k_fonts[i].pct - ui_scale_pct) < abs(k_fonts[g_font_row].pct - ui_scale_pct)) g_font_row = i;
    return ui_scale_pct;
}

const lv_font_t *ui_montserrat(int px)
{
    /* The generated sizes (vg_fonts.h), smallest first. */
    static const struct {
        int              px;
        const lv_font_t *font;
    } k[] = {
        { 10, &vg_font_10 }, { 12, &vg_font_12 }, { 14, &vg_font_14 }, { 16, &vg_font_16 },
        { 18, &vg_font_18 }, { 20, &vg_font_20 }, { 22, &vg_font_22 }, { 24, &vg_font_24 },
    };
    int best = 0;
    for (int i = 1; i < (int)(sizeof k / sizeof k[0]); ++i)
        if (abs(k[i].px - px) < abs(k[best].px - px)) best = i;
    return k[best].font;
}

int ui_font_px(int i) { return i >= 0 && i < VG_FONT_N ? k_fonts[g_font_row].px[i] : 0; }

const lv_font_t *ui_font(int i) { return ui_montserrat(ui_font_px(i)); }
