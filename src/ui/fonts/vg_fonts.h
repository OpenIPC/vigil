/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vg_fonts.h — the on-screen UI's fonts (scripts/gen-fonts.sh): Montserrat
 * with Latin, Cyrillic and LVGL's symbols at 10 to 24 px, each falling back
 * when VG_FONT_CJK to the menus' Chinese near its size, then to the 16 px
 * font of the common characters. */
#ifndef VG_FONTS_H
#define VG_FONTS_H

#include "lvgl.h"

LV_FONT_DECLARE(vg_font_10)
LV_FONT_DECLARE(vg_font_12)
LV_FONT_DECLARE(vg_font_14)
LV_FONT_DECLARE(vg_font_16)
LV_FONT_DECLARE(vg_font_18)
LV_FONT_DECLARE(vg_font_20)
LV_FONT_DECLARE(vg_font_22)
LV_FONT_DECLARE(vg_font_24)

#endif
