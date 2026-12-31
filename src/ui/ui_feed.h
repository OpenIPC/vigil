/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_feed.h — the AI events beside the live view (ui_feed.c). */
#ifndef UI_FEED_H
#define UI_FEED_H

#include "ui_app.h"

int  ui_feed_offered(void);             /* this build finds events again */
/* The bar's width on a screen `sw` wide: what is left of it is a multiple
 * of 16, as the tiles' edges are (ui_layout.h). */
int  ui_feed_width(int sw);
/* The bar at the right edge of `scr`; its cross calls on_close. */
void ui_feed_open(lv_obj_t *scr, int sw, int sh, void (*on_close)(void));
void ui_feed_close(void);
int  ui_feed_is_open(void);

#endif /* UI_FEED_H */
