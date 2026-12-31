/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_feed.h — the AI events beside the live view (ui_feed.c). */
#ifndef UI_FEED_H
#define UI_FEED_H

#include "ui_app.h"

int  ui_feed_offered(void);             /* this build finds events again */
/* The bar's width on a screen `sw` wide: what is left of it is a multiple
 * of 16, as the tiles' edges are (ui_layout.h). */
int  ui_feed_width(int sw);
/* The bar at the right edge of `scr`; its cross calls on_close. `show`:
 * the kinds chosen in its list (names, "human,plate"; "" all), on_show
 * when others are. */
void ui_feed_open(lv_obj_t *scr, int sw, int sh, const char *show, void (*on_close)(void),
                  void (*on_show)(const char *show));
void ui_feed_close(void);
int  ui_feed_is_open(void);
/* The configuration changed (ai_feed.*, `show` as above): looked for anew
 * when it is this bar's. */
void ui_feed_config(const char *show);

/* The kinds it knows: type `*type` (UI_AI_FEED_TYPES' bits), the name the
 * settings have; NULL after the last. The types of a list of them ("all"). */
const char *ui_feed_kind(int i, int *type);
unsigned    ui_feed_types(const char *list);
void        ui_feed_list(unsigned types, char *out, size_t cap);

#endif /* UI_FEED_H */
