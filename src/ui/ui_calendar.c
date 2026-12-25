/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_calendar.c — a month, the days with video marked (ui_calendar.h). */
#include <stdlib.h>
#include <time.h>

#include "ui_app.h"
#include "ui_calendar.h"
#include "ui_i18n.h"
#include "ui_theme.h"

struct ui_cal {
    lv_obj_t   *root, *title, *grid, *day[42];
    int         day_of[42];
    int         year, month;
    uint32_t    marks;
    long        from, to, today;
    ui_cal_cb_t cb;
};

static const char *const k_months[] = { N_("January"), N_("February"), N_("March"),     N_("April"),   N_("May"),      N_("June"),
                                        N_("July"),    N_("August"),   N_("September"), N_("October"), N_("November"), N_("December") };

/* The weekday of the month's first day (0 Monday) and its days, from the
 * calendar itself (no time zone involved: noon UTC). */
static void month_shape(int year, int month, int *lead, int *days)
{
    struct tm tm = { .tm_year = year - 1900, .tm_mon = month - 1, .tm_mday = 1, .tm_hour = 12 };
    time_t t = timegm(&tm);
    struct tm x;
    gmtime_r(&t, &x);
    *lead = (x.tm_wday + 6) % 7;
    int n = 28;
    for (int d = 29; d <= 31; ++d) {
        struct tm y = { .tm_year = year - 1900, .tm_mon = month - 1, .tm_mday = d, .tm_hour = 12 };
        time_t ty = timegm(&y);
        gmtime_r(&ty, &x);
        if (x.tm_mon == month - 1) n = d;
    }
    *days = n;
}

static void build(ui_cal_t *c)
{
    lv_label_set_text_fmt(c->title, "%s %d", _(k_months[c->month - 1]), c->year);
    int lead, n;
    month_shape(c->year, c->month, &lead, &n);
    for (int i = 0; i < 42; ++i) {
        lv_obj_t *b = c->day[i];
        int d = i - lead + 1;
        c->day_of[i] = d >= 1 && d <= n ? d : 0;
        if (d < 1) {
            /* Before the 1st: a blank that keeps its place (a hidden object
             * takes none in the flex row, and the month would start on a
             * Monday). */
            lv_obj_remove_flag(b, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_opa(b, LV_OPA_TRANSP, 0);
            lv_obj_remove_flag(b, LV_OBJ_FLAG_CLICKABLE);
            continue;
        }
        if (!c->day_of[i]) {
            lv_obj_add_flag(b, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_remove_flag(b, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_opa(b, LV_OPA_COVER, 0);
        lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
        lv_label_set_text_fmt(ui_btn_label(b), "%d", d);
        long ymd = (long)c->year * 10000 + c->month * 100 + d;
        int in = c->from && ymd >= c->from && ymd <= (c->to ? c->to : c->from), rec = (c->marks >> (d - 1)) & 1;
        if (in) lv_obj_add_state(b, LV_STATE_CHECKED);
        else lv_obj_remove_state(b, LV_STATE_CHECKED);
        /* A day with video: filled with the accent. The day (or days)
         * chosen: outlined, with video or without. */
        if (rec) lv_obj_set_style_bg_color(b, UI_C(ACCENT), 0);
        else lv_obj_remove_local_style_prop(b, LV_STYLE_BG_COLOR, 0);
        lv_obj_set_style_border_side(b, LV_BORDER_SIDE_FULL, 0);
        lv_obj_set_style_border_width(b, in ? 2 : 0, 0);
        lv_obj_set_style_border_color(b, UI_C(TEXT), 0);
        lv_obj_set_style_text_color(ui_btn_label(b), rec || in ? UI_C(TEXT) : UI_C(TEXT2), 0);
        lv_obj_set_style_outline_width(b, ymd == c->today ? 1 : 0, 0);
        lv_obj_set_style_outline_color(b, UI_C(TEXT2), 0);
        lv_obj_set_style_outline_pad(b, -1, 0);
    }
}

static void month_cb(lv_event_t *e)
{
    ui_cal_t *c = lv_event_get_user_data(e);
    int d = lv_obj_get_user_data(lv_event_get_target(e)) ? 1 : -1;
    c->month += d;
    if (c->month < 1) c->month = 12, --c->year;
    if (c->month > 12) c->month = 1, ++c->year;
    c->marks = 0;
    build(c);
    if (c->cb.on_month) c->cb.on_month(c->cb.user, c->year, c->month);
}

static void day_cb(lv_event_t *e)
{
    ui_cal_t *c = lv_event_get_user_data(e);
    lv_obj_t *b = lv_event_get_target(e);
    for (int i = 0; i < 42; ++i)
        if (c->day[i] == b && c->day_of[i] && c->cb.on_day) c->cb.on_day(c->cb.user, c->year, c->month, c->day_of[i]);
}

static void deleted_cb(lv_event_t *e) { free(lv_event_get_user_data(e)); }

/* Between two days: a real gap, so two days never read as one button. */
#define GAP VG_SPACE_XS

int ui_cal_width(int cell_w) { return 7 * UI_PX(cell_w) + 6 * GAP + 2 * VG_SPACE_SM + 2; }

static lv_obj_t *row(lv_obj_t *parent)
{
    lv_obj_t *r = lv_obj_create(parent);
    ui_plain(r);
    ui_ring_room(r);
    lv_obj_set_size(r, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(r, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(r, GAP, 0);
    return r;
}

ui_cal_t *ui_cal_create(lv_obj_t *parent, lv_group_t *grp, int cell_w, int cell_h, const ui_cal_cb_t *cb)
{
    ui_cal_t *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    if (cb) c->cb = *cb;
    int cell_w100 = cell_w;
    cell_w = UI_PX(cell_w);                 /* given at 100 % */
    cell_h = UI_PX(cell_h);
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    c->year = tm.tm_year + 1900;
    c->month = tm.tm_mon + 1;

    c->root = lv_obj_create(parent);
    ui_plain(c->root);
    lv_obj_add_style(c->root, &ui_st_panel, 0);
    lv_obj_set_size(c->root, ui_cal_width(cell_w100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(c->root, VG_SPACE_SM, 0);
    lv_obj_set_style_pad_row(c->root, VG_SPACE_XS, 0);
    lv_obj_set_layout(c->root, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(c->root, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_event_cb(c->root, deleted_cb, LV_EVENT_DELETE, c);

    lv_obj_t *head = row(c->root);
    lv_obj_t *prev = ui_btn(head, LV_SYMBOL_LEFT, NULL);
    lv_obj_set_size(prev, UI_PX(40), UI_PX(28));
    lv_obj_set_style_min_height(prev, 0, 0);
    lv_obj_add_event_cb(prev, month_cb, LV_EVENT_CLICKED, c);
    c->title = ui_label(head, "", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_flex_grow(c->title, 1);
    lv_obj_set_style_text_align(c->title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_t *next = ui_btn(head, LV_SYMBOL_RIGHT, NULL);
    lv_obj_set_size(next, UI_PX(40), UI_PX(28));
    lv_obj_set_style_min_height(next, 0, 0);
    lv_obj_set_user_data(next, (void *)1);
    lv_obj_add_event_cb(next, month_cb, LV_EVENT_CLICKED, c);
    if (grp) {
        lv_group_add_obj(grp, prev);
        lv_group_add_obj(grp, next);
    }

    lv_obj_t *wd = row(c->root);
    static const char *const WD[] = { N_("Mo"), N_("Tu"), N_("We"), N_("Th"), N_("Fr"), N_("Sa"), N_("Su") };
    for (int i = 0; i < 7; ++i) {
        lv_obj_t *l = ui_label(wd, _(WD[i]), VG_FONT_SM_LV, UI_C(TEXT2));
        lv_obj_set_width(l, cell_w);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    }
    c->grid = row(c->root);
    lv_obj_set_flex_flow(c->grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_row(c->grid, GAP, 0);
    for (int i = 0; i < 42; ++i) {
        lv_obj_t *b = ui_btn(c->grid, NULL, "");
        lv_obj_set_size(b, cell_w, cell_h);
        lv_obj_set_style_min_height(b, 0, 0);
        lv_obj_set_style_pad_all(b, 0, 0);
        /* chosen: the outline refresh() gives it, not a fill (the fill
         * says the day has video) */
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_remove_style(b, &ui_st_btn_checked, LV_STATE_CHECKED);
        lv_obj_add_event_cb(b, day_cb, LV_EVENT_CLICKED, c);
        c->day[i] = b;
    }
    ui_gridnav(c->grid, LV_GRIDNAV_CTRL_NONE);
    if (grp) lv_group_add_obj(grp, c->grid);
    build(c);
    return c;
}

lv_obj_t *ui_cal_obj(ui_cal_t *c) { return c->root; }

void ui_cal_show(ui_cal_t *c, int year, int month)
{
    if (month < 1 || month > 12) return;
    if (c->year != year || c->month != month) c->marks = 0;
    c->year = year;
    c->month = month;
    build(c);
}

void ui_cal_month(const ui_cal_t *c, int *year, int *month)
{
    *year = c->year;
    *month = c->month;
}

void ui_cal_marks(ui_cal_t *c, uint32_t mask)
{
    if (mask == c->marks) return;
    c->marks = mask;
    build(c);
}

void ui_cal_select(ui_cal_t *c, long from_ymd, long to_ymd)
{
    c->from = from_ymd;
    c->to = to_ymd;
    build(c);
}

void ui_cal_today(ui_cal_t *c, long ymd)
{
    if (c->today == ymd) return;
    c->today = ymd;
    build(c);
}

lv_obj_t *ui_cal_day_obj(ui_cal_t *c, int day)
{
    for (int i = 0; i < 42; ++i)
        if (c->day_of[i] == day) return c->day[i];
    return NULL;
}
