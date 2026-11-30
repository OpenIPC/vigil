/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_calendar.h — a month on the screen, the days with video marked: what
 * PLAYBACK chooses its day with (and BACKUP its range, which has the same
 * look). Monday first; the month's name and arrows above; a day with video
 * has the accent under it, today an outline, the chosen days are lit. The
 * owner gives the marks for the month shown (the store's days query) when
 * on_month says it changed. LVGL thread only. */
#ifndef UI_CALENDAR_H
#define UI_CALENDAR_H

#include <stdint.h>

#include "lvgl.h"

typedef struct ui_cal ui_cal_t;

typedef struct {
    void (*on_day)(void *user, int year, int month, int day);  /* a day clicked */
    void (*on_month)(void *user, int year, int month);         /* the month shown changed */
    void *user;
} ui_cal_cb_t;

/* In `parent`, days `cell_w` x `cell_h` px at 100 % (scaled to the UI's
 * size here, ui_scale.h); its grid joins `grp` (the
 * arrows move among the days). Freed with its objects. */
ui_cal_t *ui_cal_create(lv_obj_t *parent, lv_group_t *grp, int cell_w, int cell_h, const ui_cal_cb_t *cb);
/* The calendar's width at the UI's size, its days `cell_w` px at 100 %. */
int ui_cal_width(int cell_w);
lv_obj_t *ui_cal_obj(ui_cal_t *c);
/* Show `year`-`month` (on_month is not called for it). */
void ui_cal_show(ui_cal_t *c, int year, int month);
void ui_cal_month(const ui_cal_t *c, int *year, int *month);
/* The month's days with video: bit d-1 for day d. */
void ui_cal_marks(ui_cal_t *c, uint32_t mask);
/* The chosen days, lit: [from, to] as y*10000 + m*100 + d (0: none). */
void ui_cal_select(ui_cal_t *c, long from_ymd, long to_ymd);
/* Today, outlined (y*10000 + m*100 + d). */
void ui_cal_today(ui_cal_t *c, long ymd);
/* The day button of `day` in the month shown (NULL: none), for the focus. */
lv_obj_t *ui_cal_day_obj(ui_cal_t *c, int day);

#endif /* UI_CALENDAR_H */
