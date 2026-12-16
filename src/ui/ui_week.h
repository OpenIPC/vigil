/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_week.h — a week of half hours on one drawn object (not 336 widgets:
 * the LVGL heap is 1 MiB): the days down, 00:00 to 24:00 across, each
 * half hour in the colour of its letter. Click or drag paints with the
 * brush; with a keyboard the arrows move a cursor and Space or Enter
 * paints. The recording schedule (Storage) and the alarm rules' arming
 * (Events) are this grid.
 *
 * A day can have rows of its own (ui_week_rows): the schedule's kinds of
 * event, each a row under its day with a dot of its colour, its letter
 * painted where the brush is not '-'. */
#ifndef UI_WEEK_H
#define UI_WEEK_H

#include "lvgl.h"

#define UI_WEEK_SLOTS 48

typedef struct ui_week {
    lv_obj_t *obj;
    char    (*week)[UI_WEEK_SLOTS + 1];     /* 7 days (7 * rows), the caller's */
    char      brush;
    int       cx, cy;                       /* the keyboard's cell (a row); cy / rows also the day last painted */
    int       rows;                         /* rows a day: 1, or ui_week_rows' */
    const char *letters;                    /* rows > 1: each row's letter */
    int       cell_w;                       /* a half hour's width, px */
    lv_color_t (*color)(char letter);
    void     (*changed)(void *user);        /* after a paint (may be NULL) */
    void     *user;
} ui_week_t;

/* The grid in `parent`, joining `group`, showing `week`. Freed with its
 * object. */
ui_week_t *ui_week_create(lv_obj_t *parent, lv_group_t *group, char (*week)[UI_WEEK_SLOTS + 1],
                          lv_color_t (*color)(char letter));
/* `n` rows a day (week[d * n + r]), row r painted with letters[r] (any
 * brush but '-'); the grid sized again. */
void ui_week_rows(ui_week_t *w, int n, const char *letters);
/* The centre of day `day`'s row `r`, px below the grid's top (where a
 * test clicks). */
int  ui_week_row_y(const ui_week_t *w, int day, int r);

/* Show another week (or the same, changed). */
void ui_week_show(ui_week_t *w, char (*week)[UI_WEEK_SLOTS + 1]);

/* "Mon" .. "Sun" */
extern const char *const ui_week_day_names[7];

#endif /* UI_WEEK_H */
