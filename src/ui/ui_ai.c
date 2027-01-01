/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_ai.c — AI (docs/ui.md, AI): the cameras' detections found again and
 * looked back on.
 *
 *   Event search by camera, kind, time and (one camera's) area of the
 *                picture: the events with the picture taken when they
 *                began; a click plays from a few seconds before, Back up
 *                copies them to a USB disk or a share. An area keeps the
 *                events with a detection's box in it (det_box.h).
 *   Licence plates  the plates the cameras read, by (part of) their text,
 *                camera and time: Latin and Cyrillic look-alikes are the
 *                same letter, so a Latin keyboard finds a Russian plate;
 *                each with the picture taken as it was read, Play and
 *                Back up as the event search's.
 *   Heatmap      where in a camera's picture things happened over a period
 *                (activity.h's grid), painted over its picture; a click on
 *                a hot spot searches the events there.
 *   Activity     counts per hour or day as stacked bars, people and
 *                vehicles in all, per camera, and the line crossings by
 *                the hour of the day.
 *
 * What the cameras detect is set in each camera's own settings (Channels >
 * the camera > Detection, ui_detect.c); the recorder's own detection in
 * Events > Recorder events (recdet.h); what both find is searched and
 * counted here. Needs the playback permission.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>

#include "icons.h"
#include "ui_ai_pic.h"
#include "ui_calendar.h"
#include "ui_app.h"
#include "ui_i18n.h"
#include "ui_settings.h"
#include "ui_theme.h"
#include "ui_week.h"

/* The picture to draw on, 16:9: 576 x 324 at 100 %, larger at a smaller
 * UI size, where the column beside it (KINDS_W) and the rows under it
 * (BOX_ROOM) take less (det_box). */
#define BOX_W100   576
#define KINDS_W    UI_PX(372)
#define BOX_ROOM   UI_PX(720 - 324)
#define POLL_MS    250
#define HIT_END    UI_PX(16)            /* px: a press this near an end or corner takes it */
#define HIT_LINE   UI_PX(10)
#define LINE_MIN   UI_PX(20)            /* px: a shorter new line is a slip */
/* Events per page: as many as the page holds without scrolling, 5 at
 * 100 %; the rows keep their pictures' size (THUMB_*), the rest above
 * them (LIST_TOP, at 100 %) gets smaller. */
#define ROWS_MAX   8
#define LIST_TOP   (290 + 24)
#define ROWS       rows_per_page()
#define FOUND_MAX  210
#define THUMB_W    96                   /* the events' pictures: not scaled, they are the content */
#define THUMB_H    54
/* The chart: 880 x 190 at 100 %; the pane's width less CHART_ROOM, and
 * what the page leaves of the screen's height (stats_open). */
#define CHART_W100 880
#define CHART_ROOM UI_PX(972 - 880)
#define CHART_REST UI_PX(720 - 190)
#define NAV_W      UI_PX(260)           /* ui_settings.c's left pane */

static const ui_ai_t *AI(void) { return ui_model()->ai; }

static int rows_per_page(void)
{
    int n = (lv_display_get_vertical_resolution(NULL) - UI_PX(LIST_TOP)) / (THUMB_H + UI_PX(10) + VG_SPACE_XS);
    return n < 5 ? 5 : n > ROWS_MAX ? ROWS_MAX : n;
}

/* The store's event types (1 motion .. 10 other). */
static const char *const TYPE_NAME[UI_BAK_EV_TYPES] = { "",        N_("Motion"),       N_("Person"),     N_("Face"),
                                                        N_("Vehicle"), N_("Line crossed"), N_("Intrusion"),  N_("Video loss"),
                                                        N_("Tamper"),  N_("Alarm input"),  N_("Other"),      N_("Disk"),
                                                        N_("Plate"),   N_("Animal"),       N_("Loitering") };
const char *ui_ai_type_name(int t) { return t > 0 && t < UI_BAK_EV_TYPES ? _(TYPE_NAME[t]) : _("Detection"); }
const lv_image_dsc_t *ui_ai_type_icon(int t)
{
    static const lv_image_dsc_t *const I[] = { NULL, &ui_icon_ev_motion, &ui_icon_ev_human, &ui_icon_ev_face,
                                               &ui_icon_ev_vehicle, &ui_icon_ev_line, &ui_icon_ev_intrusion,
                                               &ui_icon_ev_video_loss, &ui_icon_ev_tamper, &ui_icon_ev_alarm_in,
                                               &ui_icon_ev_other };
    if (t == 12) return &ui_icon_ev_vehicle;            /* a plate read: its vehicle */
    if (t == 13) return &ui_icon_ev_animal;
    if (t == 14) return &ui_icon_ev_loiter;
    return t > 0 && t <= 10 ? I[t] : &ui_icon_ev_other;
}
uint32_t ui_ai_type_color(int t)
{
    return t == 1 ? VG_COLOR_EV_MOTION : t == 2 || t == 3 || t == 14 ? VG_COLOR_EV_HUMAN : t == 4 || t == 12 ? VG_COLOR_EV_VEHICLE
         : t == 5 ? VG_COLOR_EV_LINE : t == 6 ? VG_COLOR_EV_FIELD : VG_COLOR_EV_OTHER;
}

static time_t now_s(void) { return ui_model()->now ? ui_model()->now() : time(NULL); }

static long long midnight(time_t t)
{
    struct tm tm;
    localtime_r(&t, &tm);
    tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
    tm.tm_isdst = -1;
    return (long long)mktime(&tm);
}

/* The channels with a camera (0-based), in order. */
static int cameras(int *out, int max)
{
    int n = 0;
    for (int c = 0; c < ui_model()->channels && c < UI_REC_CAMS && n < max; ++c)
        if (ui_channel(c)->configured) out[n++] = c;
    return n;
}

static lv_obj_t *hbox(lv_obj_t *parent)
{
    lv_obj_t *b = ui_set_hbox(parent);
    lv_obj_set_style_pad_column(b, VG_SPACE_SM, 0);
    return b;
}

/* ---- questions off the UI thread -------------------------------------------------------------
 * A search or a count reads the store and the logs: seconds on a busy
 * recorder's slow disk. It runs on the model's jobs worker (job_start);
 * meanwhile the page shows a turning mark, "Loading..." (with how far,
 * when the job says) and Cancel, and the screen keeps going. Leaving the
 * page, or asking again, drops the question being answered. run() is
 * called off the UI thread: it touches no LVGL object, only its arg. */

#define WAIT_POLL_MS 100
#define WAIT_DOTS    8

typedef struct wait_s wait_t;
typedef void (*wait_done_fn)(void *page, void *arg, int rc);   /* arg NULL, rc -2: cancelled */

struct wait_s {
    int          id;                    /* the job; 0 none */
    void        *arg, *page;
    void       (*drop)(void *arg);
    wait_done_fn done;
    ui_set_t    *s;
    lv_obj_t    *row, *mark, *lbl;
    lv_timer_t  *timer;
    unsigned     phase;
};

static void wait_mark_draw_cb(lv_event_t *e)
{
    wait_t *w = lv_event_get_user_data(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t c;
    lv_obj_get_coords(w->mark, &c);
    int cx = (c.x1 + c.x2) / 2, cy = (c.y1 + c.y2) / 2, r = lv_area_get_width(&c) / 2 - UI_PX(3);
    for (int i = 0; i < WAIT_DOTS; ++i) {
        double a = 2 * 3.14159265358979 * i / WAIT_DOTS;
        int x = cx + (int)lround(r * sin(a)), y = cy - (int)lround(r * cos(a)), d = UI_PX(3);
        lv_draw_rect_dsc_t dsc;
        lv_draw_rect_dsc_init(&dsc);
        dsc.radius = LV_RADIUS_CIRCLE;
        dsc.bg_color = UI_C(ACCENT);
        /* the dot of now bright, the ones behind it fading */
        unsigned age = (w->phase + WAIT_DOTS - (unsigned)i) % WAIT_DOTS;
        dsc.bg_opa = (lv_opa_t)(LV_OPA_COVER - age * (LV_OPA_COVER - LV_OPA_20) / WAIT_DOTS);
        lv_area_t a2 = { x - d, y - d, x + d, y + d };
        lv_draw_rect(layer, &dsc, &a2);
    }
}

static void wait_hide(wait_t *w)
{
    if (w->timer) lv_timer_delete(w->timer);
    w->timer = NULL;
    if (w->row) lv_obj_add_flag(w->row, LV_OBJ_FLAG_HIDDEN);
}

/* The question not wanted any more (leaving the page, a new one). */
static void wait_stop(wait_t *w)
{
    if (w->id > 0 && AI()->job_cancel) AI()->job_cancel(w->id);  /* the worker drops its arg */
    w->id = 0;
    w->arg = NULL;
    wait_hide(w);
}

/* The page is going (its widgets may be gone already): the question
 * dropped, the timer stopped, no widget touched. */
static void wait_gone(wait_t *w)
{
    if (w->id > 0 && AI()->job_cancel) AI()->job_cancel(w->id);
    w->id = 0;
    w->arg = NULL;
    if (w->timer) lv_timer_delete(w->timer);
    w->timer = NULL;
    w->row = w->mark = w->lbl = NULL;
}

static void wait_finish(wait_t *w, int rc)
{
    void *arg = w->arg;
    void (*drop)(void *) = w->drop;
    w->id = 0;
    w->arg = NULL;
    wait_hide(w);
    w->done(w->page, arg, rc);
    if (drop) drop(arg);
}

static void wait_text(wait_t *w, int pct)
{
    if (pct >= 0 && pct <= 100) lv_label_set_text_fmt(w->lbl, _("Loading... %d %%"), pct);
    else lv_label_set_text(w->lbl, _("Loading..."));
}

static void wait_poll_cb(lv_timer_t *t)
{
    wait_t *w = lv_timer_get_user_data(t);
    int rc = -1, pct = -1;
    int st = AI()->job_poll ? AI()->job_poll(w->id, &rc, &pct) : -1;
    if (st == 1) {
        wait_finish(w, rc);
        return;
    }
    if (st < 0) {           /* lost (cannot be): nothing to show for it */
        w->id = 0;
        w->arg = NULL;
        wait_hide(w);
        w->done(w->page, NULL, -1);
        return;
    }
    ++w->phase;
    lv_obj_invalidate(w->mark);
    wait_text(w, pct);
}

static void wait_cancel_cb(lv_event_t *e)
{
    wait_t *w = lv_event_get_user_data(e);
    if (!w->id) return;
    wait_stop(w);
    w->done(w->page, NULL, -2);
}

/* The row with the mark, made hidden at its place in the page (a hidden
 * object takes no room in a flex layout). */
static void wait_init(wait_t *w, ui_set_t *s, lv_obj_t *parent)
{
    w->row = hbox(parent);
    lv_obj_set_flex_align(w->row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    w->mark = lv_obj_create(w->row);
    ui_plain(w->mark);
    lv_obj_set_size(w->mark, UI_PX(28), UI_PX(28));
    lv_obj_add_event_cb(w->mark, wait_mark_draw_cb, LV_EVENT_DRAW_POST, w);
    w->lbl = ui_label(w->row, "", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_width(w->lbl, UI_PX(220));
    lv_obj_t *b = ui_set_button(s, w->row, LV_SYMBOL_CLOSE, _("Cancel"));
    lv_obj_add_event_cb(b, wait_cancel_cb, LV_EVENT_CLICKED, w);
    lv_obj_add_flag(w->row, LV_OBJ_FLAG_HIDDEN);
}

/* Ask: run(arg) off the UI thread, then done(page, arg, rc) on it and
 * drop(arg). The row with the mark goes at the end of `parent` (made
 * once). Without a worker (or none free) it runs here and now. */
static void wait_start(wait_t *w, ui_set_t *s, lv_obj_t *parent, int (*run)(void *), void *arg, void (*drop)(void *),
                       wait_done_fn done, void *page)
{
    wait_stop(w);
    w->done = done;
    w->page = page;
    w->drop = drop;
    w->s = s;
    if (!AI()->job_start) {
        /* no worker in this build: answered here and now */
        int rc = run(arg);
        w->arg = arg;
        wait_finish(w, rc);
        return;
    }
    int id = AI()->job_start(run, arg, drop);
    if (id <= 0) {
        /* none free: not run here (the screen would stop), said */
        if (drop) drop(arg);
        done(page, NULL, -1);
        return;
    }
    w->id = id;
    w->arg = arg;
    if (!w->row) wait_init(w, s, parent);
    lv_obj_remove_flag(w->row, LV_OBJ_FLAG_HIDDEN);
    w->phase = 0;
    wait_text(w, -1);
    w->timer = lv_timer_create(wait_poll_cb, WAIT_POLL_MS, w);
}

/* The search pages' filters: a panel of rows (cameras, kinds, when) a
 * VG_SPACE_SM apart, as a row's chips are when they wrap; a section's rows
 * (ui_set_row) bring their own padding, these do not. */
static lv_obj_t *filters(lv_obj_t *pane)
{
    lv_obj_t *f = ui_set_section(pane, NULL);
    lv_obj_set_style_pad_row(f, VG_SPACE_SM, 0);
    return f;
}

static lv_obj_t *wrap_row(lv_obj_t *parent)
{
    lv_obj_t *r = hbox(parent);
    lv_obj_set_width(r, LV_PCT(100));
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_row(r, VG_SPACE_SM, 0);
    return r;
}

static lv_obj_t *vbox(lv_obj_t *parent)
{
    lv_obj_t *b = lv_obj_create(parent);
    ui_plain(b);
    ui_ring_room(b);
    lv_obj_set_size(b, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_layout(b, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(b, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(b, VG_SPACE_SM, 0);
    return b;
}

/* A record field's value as the model's settings have it ("" none). */
static int setting_int(const char *sec_key, const char *key, int def)
{
    int sec = ui_set_section_index(sec_key);
    if (sec < 0) return def;
    const ui_section_t *s = &ui_model()->sections[sec];
    for (int f = 0; f < s->n_fields; ++f)
        if (!strcmp(s->fields[f].key, key)) {
            char v[32];
            ui_model()->get_value(sec, -1, f, v, sizeof v);
            return v[0] ? atoi(v) : def;
        }
    return def;
}

/* What a recording keeps before and after an event (record.pre_s,
 * record.post_s where this vigild has them). */
static int pre_s(void) { return setting_int("record", "pre_s", 5); }
static int post_s(void) { return setting_int("record", "post_s", 10); }

/* ======================================================================================= */
/* ======================================================================================= */
/* ---- Event search ---------------------------------------------------------------------- */

static const char *const RANGES = N_("Last hour\nToday\nYesterday\nLast 24 hours\nLast 7 days\nLast 30 days\nChosen days");
#define RANGE_DAYS 6                    /* "Chosen days": g_q.from_day .. to_day (the Heatmap's) */


/* Whole local days, first and last (y*10000 + m*100 + d; 0: today). */
typedef struct {
    long from_ymd, to_ymd;
} days_t;

static long ymd_of(time_t t)
{
    struct tm tm;
    localtime_r(&t, &tm);
    return (tm.tm_year + 1900) * 10000L + (tm.tm_mon + 1) * 100 + tm.tm_mday;
}

static long long ymd_midnight(long ymd)
{
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    tm.tm_year = (int)(ymd / 10000) - 1900;
    tm.tm_mon = (int)(ymd / 100 % 100) - 1;
    tm.tm_mday = (int)(ymd % 100);
    tm.tm_isdst = -1;
    return (long long)mktime(&tm);
}

static void days_range(const days_t *d, long long *from, long long *to)
{
    long today = ymd_of(now_s());
    long a = d->from_ymd ? d->from_ymd : today, b = d->to_ymd ? d->to_ymd : a;
    if (b < a) {
        long t = a;
        a = b;
        b = t;
    }
    *from = ymd_midnight(a);
    /* the day after the last one's midnight: a day of 23 or 25 hours too */
    *to = ymd_midnight(b) + 36 * 3600;
    *to = midnight((time_t)*to);
}

static void days_text(const days_t *d, char *out, size_t cap)
{
    long today = ymd_of(now_s());
    long a = d->from_ymd ? d->from_ymd : today, b = d->to_ymd ? d->to_ymd : a;
    char from[16], to[16];
    ui_ymd_text(a, 0, from, sizeof from);
    ui_ymd_text(b, 0, to, sizeof to);
    if (a == b) snprintf(out, cap, "%s", from);
    else snprintf(out, cap, "%s \xe2\x80\x93 %s", from, to);
}

/* What the search had, kept while vigild runs (like Backup's). An area
 * is drawn on one camera's picture: it goes when another is chosen. */
static struct {
    int            init, range, searched, page, total, n;
    uint64_t       cams;
    unsigned       types;
    days_t         days;                /* RANGE_DAYS */
    int            has_area, area_ch;   /* an area of channel area_ch's picture */
    ui_ai_area_t   area;
    int            run;                 /* search as the page opens (the Heatmap's click) */
    ui_ai_event_t  ev[FOUND_MAX];
} g_q;

static void range_of(int r, long long *from, long long *to)
{
    time_t now = now_s();
    long long day = midnight(now);
    *to = (long long)now + 1;
    switch (r) {
    case 0: *from = now - 3600; break;
    case 1: *from = day; break;
    case 2: *from = midnight((time_t)(day - 12 * 3600)), *to = day; break;
    case 3: *from = now - 86400; break;
    case 4: *from = day - 6 * 86400LL; break;
    case 5: *from = day - 29 * 86400LL; break;
    default: days_range(&g_q.days, from, to); break;
    }
}

/* The chips' kinds: the detections, and the rest as one. */
static const struct {
    const char *name;
    unsigned    types;
} KIND_CHIPS[] = {
    { N_("Motion"), 1u << 1 }, { N_("People"), 1u << 2 | 1u << 3 }, { N_("Vehicles"), 1u << 4 | 1u << 12 }, { N_("Lines"), 1u << 5 },
    { N_("Intrusion"), 1u << 6 }, { N_("Loitering"), 1u << 14 }, { N_("Other"), 1u << 7 | 1u << 8 | 1u << 9 | 1u << 10 | 1u << 13 },
};
#define N_KIND_CHIPS (int)(sizeof KIND_CHIPS / sizeof KIND_CHIPS[0])

typedef struct {
    ui_set_t      *s;
    int            chans[UI_REC_CAMS], n_chans;
    lv_obj_t      *cam_chip[UI_REC_CAMS + 1], *kind_chip[N_KIND_CHIPS + 1], *range_dd, *count, *list, *prev, *next, *pager;
    lv_obj_t      *area_btn, *area_lbl, *area_clr;
    int            row_ev[ROWS_MAX];
    lv_timer_t    *timer;
    lv_obj_t      *head;
    wait_t         wait;
} srch_t;

static srch_t *g_srch;

static void chip_style(lv_obj_t *b)
{
    lv_obj_add_style(b, &ui_st_btn_checked, LV_STATE_CHECKED);
}

/* A camera among the searches' chips: its number in a square. */
static lv_obj_t *cam_chip(ui_set_t *s, lv_obj_t *parent, int ch, lv_event_cb_t cb, void *user)
{
    lv_obj_t *b = ui_chan_btn(parent, ch);
    lv_group_add_obj(ui_set_group(s), b);
    /* An analog input too: its video loss, and what the recorder's own
     * detection finds on it (people, vehicles, plates), are its events. */
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, user);
    return b;
}

static void area_sync(srch_t *k);

static void chips_sync(srch_t *k)
{
    uint64_t all = 0;
    for (int i = 0; i < k->n_chans; ++i) all |= 1ull << k->chans[i];
    for (int i = 0; i < k->n_chans; ++i) {
        if (g_q.cams & (1ull << k->chans[i])) lv_obj_add_state(k->cam_chip[i + 1], LV_STATE_CHECKED);
        else lv_obj_remove_state(k->cam_chip[i + 1], LV_STATE_CHECKED);
    }
    if (!g_q.cams || (g_q.cams & all) == all) lv_obj_add_state(k->cam_chip[0], LV_STATE_CHECKED);
    else lv_obj_remove_state(k->cam_chip[0], LV_STATE_CHECKED);
    unsigned kall = 0;
    for (int i = 0; i < N_KIND_CHIPS; ++i) {
        kall |= KIND_CHIPS[i].types;
        if (g_q.types & KIND_CHIPS[i].types) lv_obj_add_state(k->kind_chip[i + 1], LV_STATE_CHECKED);
        else lv_obj_remove_state(k->kind_chip[i + 1], LV_STATE_CHECKED);
    }
    if (!g_q.types || (g_q.types & kall) == kall) lv_obj_add_state(k->kind_chip[0], LV_STATE_CHECKED);
    else lv_obj_remove_state(k->kind_chip[0], LV_STATE_CHECKED);
    area_sync(k);
}

static void cam_chip_cb(lv_event_t *e)
{
    srch_t *k = lv_event_get_user_data(e);
    lv_obj_t *b = lv_event_get_target(e);
    if (b == k->cam_chip[0]) {
        g_q.cams = 0;
    } else {
        for (int i = 0; i < k->n_chans; ++i)
            if (k->cam_chip[i + 1] == b) g_q.cams ^= 1ull << k->chans[i];
    }
    chips_sync(k);
}

static void kind_chip_cb(lv_event_t *e)
{
    srch_t *k = lv_event_get_user_data(e);
    lv_obj_t *b = lv_event_get_target(e);
    if (b == k->kind_chip[0]) {
        g_q.types = 0;
    } else {
        for (int i = 0; i < N_KIND_CHIPS; ++i)
            if (k->kind_chip[i + 1] == b) g_q.types ^= KIND_CHIPS[i].types;
    }
    chips_sync(k);
}

static void when_text(long long t, char *out, size_t cap)
{
    time_t tt = (time_t)t;
    struct tm tm;
    localtime_r(&tt, &tm);
    ui_format_datetime(&tm, 1, out, cap);
}

/* ---- pictures in the results: thumbnails, and the viewer ---------------------------------- */

static void pic_dsc(lv_image_dsc_t *dsc, const ui_pic_t *p)
{
    memset(dsc, 0, sizeof *dsc);
    dsc->header.magic = LV_IMAGE_HEADER_MAGIC;
    dsc->header.cf = LV_COLOR_FORMAT_XRGB8888;
    dsc->header.w = (uint32_t)p->w;
    dsc->header.h = (uint32_t)p->h;
    dsc->header.stride = (uint32_t)p->w * 4;
    dsc->data = (const uint8_t *)p->px;
    dsc->data_size = (uint32_t)(p->w * p->h * 4);
}

/* The key of an event's picture: what the camera sent (its target, else
 * its frame, or `pic` when given), else the snapshot taken; "" none. */
static void img_key(unsigned long long img, int pics, int pic, char *out, size_t cap)
{
    if (!pic) pic = pics & UI_AI_PIC_TARGET ? UI_AI_PIC_TARGET : pics & UI_AI_PIC_FULL ? UI_AI_PIC_FULL : UI_AI_PIC_PLATE;
    if (img && (pics & pic)) snprintf(out, cap, "img:%llu:%c", img, pic == UI_AI_PIC_FULL ? 'f' : pic == UI_AI_PIC_PLATE ? 'p' : 't');
    else if (cap) out[0] = 0;
}

/* An event's or a plate's picture in a list: the camera's (img_key), else
 * the snapshot taken, else the recording's, made as the row is shown: a
 * camera that only says "motion" sends none. */
void ui_ai_row_key(unsigned long long img, int pics, int pic, const char *snap, int recorded, int cam, long long t,
                   char *out, size_t cap)
{
    img_key(img, pics, pic, out, cap);
    if (out[0]) return;
    if (snap[0]) snprintf(out, cap, "%s", snap);
    else if (recorded) snprintf(out, cap, "rec:%d:%lld:all", cam, t);
}

static void thumb_icon(ui_thumb_t *t)
{
    lv_obj_center(ui_icon(t->box, t->icon, t->color));
    t->done = 1;
}

/* A thumbnail of `w` x `h` in `parent` for `key` ("" none: the icon). */
lv_obj_t *ui_thumb_make(ui_thumb_t *t, lv_obj_t *parent, int w, int h, const char *key, const lv_image_dsc_t *icon,
                        uint32_t color)
{
    memset(t, 0, sizeof *t);
    t->w = w;
    t->h = h;
    t->icon = icon;
    t->color = color;
    snprintf(t->key, sizeof t->key, "%s", key);
    t->box = lv_obj_create(parent);
    ui_plain(t->box);
    ui_inert(t->box);
    lv_obj_set_size(t->box, w, h);
    lv_obj_set_style_bg_color(t->box, UI_C(CHIP), 0);
    lv_obj_set_style_bg_opa(t->box, LV_OPA_COVER, 0);
    if (key[0]) {
        t->img = lv_image_create(t->box);
        ui_inert(t->img);
        lv_obj_center(t->img);
    } else {
        thumb_icon(t);
    }
    return t->box;
}

void ui_thumb_poll(ui_thumb_t *t)
{
    int (*picture)(const char *, int, int, ui_pic_t *) = t->picture ? t->picture : AI()->picture;
    if (!t->box || t->done || !picture) return;
    ui_pic_t p;
    int rc = picture(t->key, t->w, t->h, &p);
    if (rc == 0) return;
    t->done = 1;
    if (rc < 0) {
        thumb_icon(t);
        t->done = -1;
        return;
    }
    pic_dsc(&t->dsc, &p);
    lv_image_set_src(t->img, &t->dsc);
    lv_obj_center(t->img);
}

/* The viewer: a detection's frame with its target's box drawn on it, the
 * target beside it, and what the camera said. One at a time, on the
 * popup layer; closed by a click outside, Back or Close. */
#define VIEW_W100  900                  /* the window at 100 % */
#define VIEW_FW    UI_PX(560)           /* the frame's room, 16:9 */
#define VIEW_FH    UI_PX(315)
#define VIEW_TW    UI_PX(260)           /* the target's */
#define VIEW_TH    UI_PX(150)
#define VIEW_PH    UI_PX(64)            /* the plate's own picture, under it */

static struct {
    lv_obj_t      *panel, *full, *target, *plate, *fbox, *tbox, *pbox;
    lv_image_dsc_t fdsc, tdsc, pdsc;
    char           fkey[48], tkey[48], pkey[48];
    int            fdone, tdone, pdone, fw, fh;      /* the frame as shown */
    ui_ai_image_t  im;
    lv_timer_t    *timer;
    int            cam;
    long long      t;
    int            own;                 /* over the live view: its pictures are nobody else's */
} V;

int ui_ai_viewer_open(void) { return V.panel != NULL; }

static void view_poll(lv_timer_t *tm)
{
    (void)tm;
    ui_pic_t p;
    if (!V.fdone && V.fkey[0]) {
        int rc = AI()->picture(V.fkey, VIEW_FW, VIEW_FH, &p);
        if (rc) V.fdone = 1;
        if (rc > 0) {
            pic_dsc(&V.fdsc, &p);
            V.fw = p.w;
            V.fh = p.h;
            lv_image_set_src(V.full, &V.fdsc);
            lv_obj_center(V.full);
        } else if (rc < 0) {
            lv_obj_center(ui_label(V.fbox, _("The frame cannot be shown"), VG_FONT_SM_LV, UI_C(TEXT2)));
        }
    }
    if (!V.tdone && V.tkey[0]) {
        int rc = AI()->picture(V.tkey, VIEW_TW, VIEW_TH, &p);
        if (rc) V.tdone = 1;
        if (rc > 0) {
            pic_dsc(&V.tdsc, &p);
            lv_image_set_src(V.target, &V.tdsc);
            lv_obj_center(V.target);
        }
    }
    if (!V.pdone && V.pkey[0]) {
        int rc = AI()->picture(V.pkey, VIEW_TW, VIEW_PH, &p);
        if (rc) V.pdone = 1;
        if (rc > 0) {
            pic_dsc(&V.pdsc, &p);
            lv_image_set_src(V.plate, &V.pdsc);
            lv_obj_center(V.plate);
        }
    }
}

/* The target's box on the frame, in the frame's pixels scaled to what is shown. */
static void view_box_cb(lv_event_t *e)
{
    if (!V.fw || V.im.box_w <= 0 || V.im.full_w <= 0 || V.im.full_h <= 0) return;
    lv_obj_t *o = lv_event_get_target(e);
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    long fx = V.im.full_w, fy = V.im.full_h;
    /* A camera whose box is not in the frame's pixels but in XM's 0..8191. */
    if (V.im.box_x + V.im.box_w > fx || V.im.box_y + V.im.box_h > fy) fx = fy = 8192;
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.bg_opa = LV_OPA_TRANSP;
    d.border_color = UI_C(ACCENT);
    d.border_width = UI_PX(3) > 2 ? UI_PX(3) : 2;
    d.border_opa = LV_OPA_COVER;
    lv_area_t b = { a.x1 + (int32_t)(V.im.box_x * (long)V.fw / fx), a.y1 + (int32_t)(V.im.box_y * (long)V.fh / fy),
                    a.x1 + (int32_t)((V.im.box_x + V.im.box_w) * (long)V.fw / fx),
                    a.y1 + (int32_t)((V.im.box_y + V.im.box_h) * (long)V.fh / fy) };
    lv_draw_rect(lv_event_get_layer(e), &d, &b);
}

static void view_deleted_cb(lv_event_t *e)
{
    (void)e;
    if (V.timer) lv_timer_delete(V.timer);
    if (V.own && AI()->pictures_drop) AI()->pictures_drop();    /* no page is there to do it as it closes */
    memset(&V, 0, sizeof V);
}

static void view_close_cb(lv_event_t *e)
{
    (void)e;
    ui_popup_close();
}

static void view_play_cb(lv_event_t *e)
{
    (void)e;
    int cam = V.cam;
    long long t = V.t;
    ui_popup_close();
    if (!AI()->play) {
        ui_not_yet(_("Playback"));
        return;
    }
    AI()->play(cam - 1, t - pre_s());
}

static const char *const k_view_names[] = { N_("Plate"), N_("Colour"), N_("Confidence"), N_("Time"), N_("Camera"), N_("Object"), N_("Detection"), N_("Frame") };

static void view_line(lv_obj_t *col, const char *k, const char *v)
{
    if (!v || !v[0]) return;
    lv_obj_t *r = hbox(col);
    lv_obj_set_width(r, LV_PCT(100));
    lv_obj_t *l = ui_label(r, k, VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_set_width(l, ui_names_width(96, k_view_names, sizeof k_view_names / sizeof k_view_names[0]));
    l = ui_label(r, v, VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_flex_grow(l, 1);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
}

/* Detection `id`'s pictures, larger: `cam` and `t` (s) for Play. */
static void view_open(unsigned long long id, int cam, long long t)
{
    if (!AI()->image || !AI()->picture) return;
    ui_ai_image_t im;
    if (AI()->image(id, &im) < 0) {
        ui_toast(UI_TOAST_WARN, _("The pictures of that detection are gone"));
        return;
    }
    lv_obj_t *panel = ui_popup_open(NULL, VIEW_W100);
    if (!panel) return;
    memset(&V, 0, sizeof V);
    V.panel = panel;
    V.im = im;
    V.cam = cam;
    V.t = t;
    img_key(id, im.pics, UI_AI_PIC_FULL, V.fkey, sizeof V.fkey);
    img_key(id, im.pics, UI_AI_PIC_TARGET, V.tkey, sizeof V.tkey);
    img_key(id, im.pics, UI_AI_PIC_PLATE, V.pkey, sizeof V.pkey);
    lv_obj_set_flex_flow(panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(panel, VG_SPACE_SM, 0);
    char when[48], cam_s[48], title[160];
    when_text(im.time_ms / 1000, when, sizeof when);
    ui_chan_ref(im.cam - 1, cam_s, sizeof cam_s);
    const char *tn = ui_ai_type_name(im.type);
    snprintf(title, sizeof title, "%s   %s   %s%s%s", cam_s, when, tn, im.plate[0] ? " " : "", im.plate);
    lv_obj_t *head = hbox(panel);
    lv_obj_set_width(head, LV_PCT(100));
    ui_icon(head, ui_ai_type_icon(im.type), ui_ai_type_color(im.type));
    ui_label(head, title, VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_t *body = hbox(panel);
    lv_obj_set_width(body, LV_PCT(100));
    lv_obj_set_flex_align(body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    V.fbox = lv_obj_create(body);
    ui_plain(V.fbox);
    lv_obj_set_size(V.fbox, VIEW_FW, VIEW_FH);
    lv_obj_set_style_bg_color(V.fbox, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(V.fbox, LV_OPA_COVER, 0);
    if (V.fkey[0]) {
        V.full = lv_image_create(V.fbox);
        ui_inert(V.full);
        lv_obj_add_event_cb(V.full, view_box_cb, LV_EVENT_DRAW_POST, NULL);
    } else {
        lv_obj_center(ui_label(V.fbox, _("The camera sent no frame"), VG_FONT_SM_LV, UI_C(TEXT2)));
    }
    lv_obj_t *col = vbox(body);
    lv_obj_set_flex_grow(col, 1);
    lv_obj_set_style_pad_row(col, VG_SPACE_XS, 0);
    V.tbox = lv_obj_create(col);
    ui_plain(V.tbox);
    lv_obj_set_size(V.tbox, VIEW_TW, VIEW_TH);
    lv_obj_set_style_bg_color(V.tbox, UI_C(CHIP), 0);
    lv_obj_set_style_bg_opa(V.tbox, LV_OPA_COVER, 0);
    if (V.tkey[0]) {
        V.target = lv_image_create(V.tbox);
        ui_inert(V.target);
    } else {
        lv_obj_center(ui_label(V.tbox, _("No target picture"), VG_FONT_SM_LV, UI_C(TEXT2)));
    }
    if (V.pkey[0]) {
        V.pbox = lv_obj_create(col);
        ui_plain(V.pbox);
        lv_obj_set_size(V.pbox, VIEW_TW, VIEW_PH);
        lv_obj_set_style_bg_color(V.pbox, UI_C(CHIP), 0);
        lv_obj_set_style_bg_opa(V.pbox, LV_OPA_COVER, 0);
        V.plate = lv_image_create(V.pbox);
        ui_inert(V.plate);
    }
    char conf[16] = "", size[48] = "";
    if (im.conf >= 0) snprintf(conf, sizeof conf, "%d %%", im.conf);
    view_line(col, _("Plate"), im.plate);
    view_line(col, _("Colour"), im.color);
    view_line(col, _("Confidence"), conf);
    view_line(col, _("Time"), when);
    view_line(col, _("Camera"), cam_s);
    view_line(col, _("Object"), im.object);
    view_line(col, _("Detection"), im.detect);
    if (im.full_w) snprintf(size, sizeof size, "%d x %d", im.full_w, im.full_h);
    view_line(col, _("Frame"), size);
    lv_obj_t *btns = hbox(panel);
    lv_obj_set_width(btns, LV_PCT(100));
    lv_obj_set_flex_align(btns, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_t *pb = ui_btn(btns, LV_SYMBOL_PLAY, _("Play"));
    lv_obj_add_event_cb(pb, view_play_cb, LV_EVENT_CLICKED, NULL);
    ui_popup_focus_add(pb);
    lv_obj_t *cb = ui_btn(btns, LV_SYMBOL_CLOSE, _("Close"));
    lv_obj_add_event_cb(cb, view_close_cb, LV_EVENT_CLICKED, NULL);
    ui_popup_focus_add(cb);
    ui_popup_focus_obj(cb);
    lv_obj_add_event_cb(panel, view_deleted_cb, LV_EVENT_DELETE, NULL);
    ui_popup_place(NULL);
    V.timer = lv_timer_create(view_poll, POLL_MS / 2, NULL);
    view_poll(V.timer);
}

/* The thumbnail of a result with pictures: a click opens them. */
static void thumb_clickable(ui_thumb_t *t, ui_set_t *s, lv_event_cb_t cb, int i)
{
    lv_obj_remove_flag(t->box, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_add_flag(t->box, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(t->box, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
    lv_obj_set_style_border_color(t->box, UI_C(ACCENT), LV_STATE_HOVERED);
    lv_obj_set_style_border_width(t->box, 2, LV_STATE_HOVERED);
    lv_obj_add_style(t->box, &ui_st_focus, LV_STATE_FOCUSED);
    lv_obj_set_user_data(t->box, (void *)(intptr_t)i);
    lv_obj_add_event_cb(t->box, cb, LV_EVENT_CLICKED, NULL);
    lv_group_add_obj(ui_set_group(s), t->box);
}

static ui_thumb_t g_ev_thumb[ROWS_MAX];          /* the event search's rows' pictures */

static void results_build(srch_t *k);

/* ---- the area: a box drawn on one camera's picture -------------------------------------------- */

/* The one camera chosen (0-based), or -1 (none, or several). */
static int one_cam(void)
{
    uint64_t c = g_q.cams;
    return c && !(c & (c - 1)) ? __builtin_ctzll(c) : -1;
}

static void area_sync(srch_t *k)
{
    if (!k->area_btn) return;
    int ch = one_cam();
    if (g_q.has_area && ch != g_q.area_ch) g_q.has_area = 0;    /* drawn on another camera's picture */
    if (ch < 0) lv_obj_add_state(k->area_btn, LV_STATE_DISABLED);
    else lv_obj_remove_state(k->area_btn, LV_STATE_DISABLED);
    lv_label_set_text(k->area_lbl, g_q.has_area ? _("Area set") : ch < 0 ? _("Anywhere (one camera to draw)") : _("Anywhere"));
    if (g_q.has_area) lv_obj_remove_flag(k->area_clr, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(k->area_clr, LV_OBJ_FLAG_HIDDEN);
}

/* The window to draw it in: the camera's picture, a drag draws the box. */
#define AREA_W100 720                   /* the window at 100 % */
#define AREA_PW   UI_PX(640)            /* the picture's room, 16:9 */
#define AREA_PH   UI_PX(360)

static struct {
    lv_obj_t      *panel, *pic, *img, *nopic;
    lv_image_dsc_t dsc;
    int            ch, have_pic, dragging, set;
    lv_area_t      prect;               /* the picture inside `pic` */
    float          x0, y0, x1, y1;      /* the box, fractions */
    lv_timer_t    *timer;
    srch_t        *k;                   /* Event search's, or NULL (another page's: done) */
    void         (*done)(void *user, const ui_ai_area_t *a);
    void          *user;
} AR;

static void area_frac(lv_point_t p, float *x, float *y)
{
    lv_area_t a;
    lv_obj_get_coords(AR.pic, &a);
    int w = lv_area_get_width(&AR.prect), h = lv_area_get_height(&AR.prect);
    float fx = (float)(p.x - a.x1 - AR.prect.x1) / (w > 0 ? w : 1), fy = (float)(p.y - a.y1 - AR.prect.y1) / (h > 0 ? h : 1);
    *x = fx < 0 ? 0 : fx > 1 ? 1 : fx;
    *y = fy < 0 ? 0 : fy > 1 ? 1 : fy;
}

static void area_poll(lv_timer_t *t)
{
    (void)t;
    if (AR.have_pic || !AI()->picture) return;
    char key[16];
    snprintf(key, sizeof key, "live:%d", AR.ch);
    ui_pic_t p;
    int rc = AI()->picture(key, AREA_PW, AREA_PH, &p);
    if (rc == 0) return;
    AR.have_pic = 1;
    if (rc < 0) {
        lv_label_set_text(AR.nopic, _("No picture from this camera: draw on the whole frame."));
        return;
    }
    lv_obj_add_flag(AR.nopic, LV_OBJ_FLAG_HIDDEN);
    pic_dsc(&AR.dsc, &p);
    lv_image_set_src(AR.img, &AR.dsc);
    int x0 = (AREA_PW - p.w) / 2, y0 = (AREA_PH - p.h) / 2;
    lv_obj_set_pos(AR.img, x0, y0);
    lv_obj_remove_flag(AR.img, LV_OBJ_FLAG_HIDDEN);
    AR.prect = (lv_area_t){ x0, y0, x0 + p.w - 1, y0 + p.h - 1 };
    lv_obj_invalidate(AR.pic);
}

static void area_draw_cb(lv_event_t *e)
{
    if (!AR.set && !AR.dragging) return;
    lv_area_t a;
    lv_obj_get_coords(AR.pic, &a);
    int w = lv_area_get_width(&AR.prect), h = lv_area_get_height(&AR.prect);
    float x0 = AR.x0 < AR.x1 ? AR.x0 : AR.x1, x1 = AR.x0 < AR.x1 ? AR.x1 : AR.x0;
    float y0 = AR.y0 < AR.y1 ? AR.y0 : AR.y1, y1 = AR.y0 < AR.y1 ? AR.y1 : AR.y0;
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.bg_color = UI_C(ACCENT);
    d.bg_opa = LV_OPA_20;
    d.border_color = UI_C(ACCENT);
    d.border_width = UI_PX(3) > 2 ? UI_PX(3) : 2;
    d.border_opa = LV_OPA_COVER;
    lv_area_t b = { a.x1 + AR.prect.x1 + (int32_t)(x0 * w), a.y1 + AR.prect.y1 + (int32_t)(y0 * h),
                    a.x1 + AR.prect.x1 + (int32_t)(x1 * w), a.y1 + AR.prect.y1 + (int32_t)(y1 * h) };
    lv_draw_rect(lv_event_get_layer(e), &d, &b);
}

static void area_press_cb(lv_event_t *e)
{
    lv_indev_t *in = lv_indev_active();
    if (!in) return;
    lv_point_t p;
    lv_indev_get_point(in, &p);
    lv_event_code_t c = lv_event_get_code(e);
    if (c == LV_EVENT_PRESSED) {
        area_frac(p, &AR.x0, &AR.y0);
        AR.x1 = AR.x0;
        AR.y1 = AR.y0;
        AR.dragging = 1;
    } else if (AR.dragging) {
        area_frac(p, &AR.x1, &AR.y1);
        if (c != LV_EVENT_PRESSING) {
            AR.dragging = 0;
            /* a click, not a drag: no box */
            AR.set = (AR.x1 - AR.x0) * (AR.x1 - AR.x0) > 0.0004f && (AR.y1 - AR.y0) * (AR.y1 - AR.y0) > 0.0004f;
        }
    }
    lv_obj_invalidate(AR.pic);
}

static void area_deleted_cb(lv_event_t *e)
{
    (void)e;
    if (AR.timer) lv_timer_delete(AR.timer);
    if (AI() && AI()->pictures_drop) AI()->pictures_drop();
    srch_t *k = AR.k;
    memset(&AR, 0, sizeof AR);
    /* the results' thumbnails were dropped with the picture: asked again */
    if (k && g_srch == k) results_build(k);
}

static void area_ok_cb(lv_event_t *e)
{
    (void)e;
    if (!AR.set) {
        ui_toast(UI_TOAST_WARN, _("Drag across the picture to draw the area"));
        return;
    }
    ui_ai_area_t a = { AR.x0 < AR.x1 ? AR.x0 : AR.x1, AR.y0 < AR.y1 ? AR.y0 : AR.y1,
                       AR.x0 < AR.x1 ? AR.x1 - AR.x0 : AR.x0 - AR.x1, AR.y0 < AR.y1 ? AR.y1 - AR.y0 : AR.y0 - AR.y1 };
    srch_t *k = AR.k;
    void (*done)(void *, const ui_ai_area_t *) = AR.done;
    void *user = AR.user;
    int ch = AR.ch;
    ui_popup_close();
    if (done) {
        done(user, &a);
        return;
    }
    g_q.has_area = 1;
    g_q.area_ch = ch;
    g_q.area = a;
    if (k && g_srch == k) area_sync(k);
}

static void area_cancel_cb(lv_event_t *e)
{
    (void)e;
    ui_popup_close();
}

/* The window: channel ch's picture, `init` drawn (NULL none). */
static void area_window(int ch, const ui_ai_area_t *init, const char *title, const char *hint, srch_t *k,
                        void (*done)(void *, const ui_ai_area_t *), void *user)
{
    if (ch < 0 || !AI() || !AI()->picture) return;
    lv_obj_t *panel = ui_popup_open(NULL, AREA_W100);
    if (!panel) return;
    /* the results' thumbnails stay shown under it: their pictures kept
     * (the camera's is one more, all of them dropped as it closes) */
    memset(&AR, 0, sizeof AR);
    AR.panel = panel;
    AR.ch = ch;
    AR.k = k;
    AR.done = done;
    AR.user = user;
    if (init) {
        AR.set = 1;
        AR.x0 = init->x;
        AR.y0 = init->y;
        AR.x1 = init->x + init->w;
        AR.y1 = init->y + init->h;
    }
    ui_popup_modal();
    lv_obj_set_flex_flow(panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(panel, VG_SPACE_SM, 0);
    ui_label(panel, title, VG_FONT_MD_LV, UI_C(TEXT));
    AR.pic = lv_obj_create(panel);
    ui_plain(AR.pic);
    lv_obj_set_size(AR.pic, AREA_PW, AREA_PH);
    lv_obj_set_style_bg_color(AR.pic, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(AR.pic, LV_OPA_COVER, 0);
    lv_obj_add_flag(AR.pic, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_PRESS_LOCK);
    lv_obj_remove_flag(AR.pic, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_SCROLL_CHAIN_HOR | LV_OBJ_FLAG_SCROLL_CHAIN_VER);
    lv_obj_add_event_cb(AR.pic, area_draw_cb, LV_EVENT_DRAW_POST, NULL);
    lv_obj_add_event_cb(AR.pic, area_press_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(AR.pic, area_press_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(AR.pic, area_press_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(AR.pic, area_press_cb, LV_EVENT_PRESS_LOST, NULL);
    AR.img = lv_image_create(AR.pic);
    ui_inert(AR.img);
    lv_obj_add_flag(AR.img, LV_OBJ_FLAG_HIDDEN);
    AR.nopic = ui_label(AR.pic, _("Getting the camera's picture..."), VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_center(AR.nopic);
    AR.prect = (lv_area_t){ 0, 0, AREA_PW - 1, AREA_PH - 1 };
    ui_label(panel, hint, VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_t *btns = hbox(panel);
    lv_obj_set_width(btns, LV_PCT(100));
    lv_obj_set_flex_align(btns, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_t *cb = ui_btn(btns, LV_SYMBOL_CLOSE, TR(S_CANCEL));
    lv_obj_add_event_cb(cb, area_cancel_cb, LV_EVENT_CLICKED, NULL);
    ui_popup_focus_add(cb);
    lv_obj_t *ok = ui_btn(btns, LV_SYMBOL_OK, _("OK"));
    ui_btn_accent(ok);
    lv_obj_add_event_cb(ok, area_ok_cb, LV_EVENT_CLICKED, NULL);
    ui_popup_focus_add(ok);
    ui_popup_focus_obj(ok);
    lv_obj_add_event_cb(panel, area_deleted_cb, LV_EVENT_DELETE, NULL);
    ui_popup_place(NULL);
    AR.timer = lv_timer_create(area_poll, POLL_MS / 2, NULL);
    area_poll(AR.timer);
}

static void area_open_cb(lv_event_t *e)
{
    srch_t *k = lv_event_get_user_data(e);
    int ch = one_cam();
    char cam[48], title[96];
    ui_chan_ref(ch, cam, sizeof cam);
    snprintf(title, sizeof title, _("The area to search on %s"), cam);
    area_window(ch, g_q.has_area && g_q.area_ch == ch ? &g_q.area : NULL, title,
                _("Drag across the picture: only the events whose detections were in the box are listed."), k, NULL, NULL);
}

void ui_ai_area_pick(int ch, const ui_ai_area_t *init, const char *title, const char *hint,
                     void (*done)(void *user, const ui_ai_area_t *a), void *user)
{
    area_window(ch, init, title, hint, NULL, done, user);
}

static void area_clear_cb(lv_event_t *e)
{
    g_q.has_area = 0;
    area_sync(lv_event_get_user_data(e));
}

int ui_ai_area_open(void) { return AR.panel != NULL; }

static void play_ev(const ui_ai_event_t *ev)
{
    if (!AI()->play) {
        ui_not_yet(_("Playback"));
        return;
    }
    AI()->play(ev->cam - 1, ev->time - pre_s());
}

void ui_ai_event_open(const ui_ai_event_t *ev)
{
    if (ev->img && ev->img_pics) {
        view_open(ev->img, ev->cam, ev->time);
        if (V.panel) V.own = 1;
    } else {
        play_ev(ev);
    }
}

static void row_cb(lv_event_t *e)
{
    srch_t *k = lv_event_get_user_data(e);
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    (void)k;
    if (i >= 0 && i < g_q.n) play_ev(&g_q.ev[i]);
}

static void backup_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    if (i < 0 || i >= g_q.n) return;
    const ui_ai_event_t *ev = &g_q.ev[i];
    long long dur = ev->dur_ms ? (ev->dur_ms + 999) / 1000 : 1;
    unsigned long long from = (unsigned long long)(ev->time - pre_s()) * 1000000ull;
    unsigned long long to = (unsigned long long)(ev->time + dur + post_s()) * 1000000ull;
    ui_vbackup_range(ev->cam - 1, 0, from, to, _("around the event"));
}

static void page_cb(lv_event_t *e)
{
    srch_t *k = lv_event_get_user_data(e);
    int d = lv_obj_get_user_data(lv_event_get_target(e)) ? 1 : -1;
    int pages = (g_q.n + ROWS - 1) / ROWS;
    g_q.page += d;
    if (g_q.page < 0) g_q.page = 0;
    if (g_q.page >= pages) g_q.page = pages ? pages - 1 : 0;
    results_build(k);
}

typedef struct {
    uint64_t      cams;
    unsigned      types;
    long long     from, to;
    int           area;
    ui_ai_area_t  box;
    ui_ai_event_t ev[FOUND_MAX];
} srch_job_t;

/* Off the UI thread. */
static int srch_run(void *arg)
{
    srch_job_t *j = arg;
    return j->area         ? AI()->search_area(j->cams, j->types, j->from, j->to, &j->box, j->ev, FOUND_MAX)
           : AI()->search ? AI()->search(j->cams, j->types, j->from, j->to, j->ev, FOUND_MAX)
                           : -1;
}

static void srch_done(void *page, void *arg, int n)
{
    srch_t *k = page;
    srch_job_t *j = arg;
    if (!j) {
        g_q.searched = 0;
        results_build(k);
        if (n == -2) lv_label_set_text(k->count, _("Stopped. Search to look again."));
        return;
    }
    g_q.searched = 1;
    g_q.total = n;
    g_q.n = n < 0 ? 0 : n < FOUND_MAX ? n : FOUND_MAX;
    memcpy(g_q.ev, j->ev, (size_t)g_q.n * sizeof *g_q.ev);
    g_q.page = 0;
    results_build(k);
}

static void do_search(srch_t *k)
{
    long long from, to;
    g_q.range = (int)lv_dropdown_get_selected(k->range_dd);
    range_of(g_q.range, &from, &to);
    srch_job_t *j = malloc(sizeof *j);
    if (!j) return;
    /* Bit k: channel k, camera k + 1, as the model takes them. */
    j->cams = g_q.cams;
    j->types = g_q.types;
    j->from = from;
    j->to = to;
    j->area = g_q.has_area && one_cam() == g_q.area_ch && AI()->search_area;
    j->box = g_q.area;
    lv_label_set_text(k->count, "");
    lv_obj_add_flag(k->pager, LV_OBJ_FLAG_HIDDEN);
    wait_start(&k->wait, k->s, k->head, srch_run, j, free, srch_done, k);
}

static void search_cb(lv_event_t *e) { do_search(lv_event_get_user_data(e)); }

static void ev_view_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    if (i >= 0 && i < g_q.n && g_q.ev[i].img) view_open(g_q.ev[i].img, g_q.ev[i].cam, g_q.ev[i].time);
}

static void results_build(srch_t *k)
{
    /* The pictures go: the viewer showing one of them first. */
    if (V.panel) ui_popup_close();
    if (AI()->pictures_drop) AI()->pictures_drop();
    lv_obj_clean(k->list);
    memset(g_ev_thumb, 0, sizeof g_ev_thumb);
    if (!g_q.searched) {
        lv_label_set_text(k->count, _("Choose cameras, kinds and a time, then Search."));
        lv_obj_add_flag(k->pager, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (g_q.total < 0) {
        lv_label_set_text(k->count, _("The events cannot be read here."));
        lv_obj_add_flag(k->pager, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (g_q.total > g_q.n) lv_label_set_text_fmt(k->count, _("%d events, the newest %d shown"), g_q.total, g_q.n);
    else lv_label_set_text_fmt(k->count, ui_tn(g_q.total, "%d event", "%d events"), g_q.total);
    int pages = (g_q.n + ROWS - 1) / ROWS;
    if (g_q.page >= pages) g_q.page = pages ? pages - 1 : 0;      /* a page at another UI size */
    if (pages > 1) {
        lv_obj_remove_flag(k->pager, LV_OBJ_FLAG_HIDDEN);
        lv_obj_t *pl = lv_obj_get_child(k->pager, 1);
        lv_label_set_text_fmt(pl, "%d / %d", g_q.page + 1, pages);
    } else {
        lv_obj_add_flag(k->pager, LV_OBJ_FLAG_HIDDEN);
    }
    if (!g_q.n) {
        ui_label(k->list, _("Nothing in that time."), VG_FONT_MD_LV, UI_C(TEXT2));
        return;
    }
    for (int r = 0; r < ROWS; ++r) {
        int i = g_q.page * ROWS + r;
        k->row_ev[r] = -1;
        if (i >= g_q.n) break;
        k->row_ev[r] = i;
        const ui_ai_event_t *ev = &g_q.ev[i];
        lv_obj_t *row = lv_button_create(k->list);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, LV_PCT(100), THUMB_H + UI_PX(10));
        lv_obj_set_style_bg_color(row, UI_C(PANEL2), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(row, UI_C(HOVER), LV_STATE_HOVERED);
        lv_obj_set_style_radius(row, VG_RADIUS_SM, 0);
        lv_obj_set_style_pad_all(row, UI_PX(5), 0);
        lv_obj_set_style_pad_column(row, VG_SPACE_MD, 0);
        lv_obj_add_style(row, &ui_st_focus, LV_STATE_FOCUSED);
        lv_obj_set_layout(row, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_user_data(row, (void *)(intptr_t)i);
        lv_obj_add_event_cb(row, row_cb, LV_EVENT_CLICKED, k);
        lv_group_add_obj(ui_set_group(k->s), row);
        /* What the camera sent with it (the plate, the person; else its
         * frame), else the picture taken when it began, else the
         * recording's, else the kind's icon. */
        char key[72];
        ui_ai_row_key(ev->img, ev->img_pics, 0, ev->snapshot, ev->recorded, ev->cam, ev->time, key, sizeof key);
        ui_thumb_make(&g_ev_thumb[r], row, THUMB_W, THUMB_H, key, ui_ai_type_icon(ev->type), ui_ai_type_color(ev->type));
        if (ev->img && ev->img_pics) thumb_clickable(&g_ev_thumb[r], k->s, ev_view_cb, i);
        lv_obj_t *col = vbox(row);
        ui_inert(col);
        lv_obj_set_flex_grow(col, 1);
        lv_obj_set_style_pad_row(col, 2, 0);
        char when[48], cam[48], line[160];
        when_text(ev->time, when, sizeof when);
        ui_chan_ref(ev->cam - 1, cam, sizeof cam);
        snprintf(line, sizeof line, "%s   %s", when, cam);
        ui_label(col, line, VG_FONT_MD_LV, UI_C(TEXT));
        lv_obj_t *l2 = hbox(col);
        ui_inert(l2);
        ui_icon(l2, ui_ai_type_icon(ev->type), ui_ai_type_color(ev->type));
        const char *tn = ev->type > 0 && ev->type < UI_BAK_EV_TYPES ? _(TYPE_NAME[ev->type]) : _("Event");
        char dur[24] = "";
        if (ev->dur_ms) snprintf(dur, sizeof dur, _("   %u s"), (ev->dur_ms + 999) / 1000);
        if (ev->plate[0]) snprintf(dur, sizeof dur, " %.20s", ev->plate);
        snprintf(line, sizeof line, "%s%s   %s", tn, dur,
                 ev->from_log ? _("alarm log only") : ev->recorded ? _("recorded") : _("not recorded"));
        ui_label(l2, line, VG_FONT_SM_LV, UI_C(TEXT2));
        lv_obj_t *pb = ui_btn(row, LV_SYMBOL_PLAY, _("Play"));
        lv_obj_set_user_data(pb, (void *)(intptr_t)i);
        lv_obj_add_event_cb(pb, row_cb, LV_EVENT_CLICKED, k);
        lv_group_add_obj(ui_set_group(k->s), pb);
        lv_obj_t *bb = ui_btn(row, LV_SYMBOL_DOWNLOAD, _("Back up"));
        lv_obj_set_user_data(bb, (void *)(intptr_t)i);
        lv_obj_add_event_cb(bb, backup_cb, LV_EVENT_CLICKED, k);
        lv_group_add_obj(ui_set_group(k->s), bb);
        if (!ev->recorded) lv_obj_add_state(bb, LV_STATE_DISABLED);
    }
}

static void thumbs_cb(lv_timer_t *t)
{
    (void)t;
    for (int r = 0; r < ROWS; ++r) ui_thumb_poll(&g_ev_thumb[r]);
}

static lv_obj_t *chip(srch_t *k, lv_obj_t *parent, const char *text, lv_event_cb_t cb)
{
    lv_obj_t *b = ui_set_button(k->s, parent, NULL, text);
    chip_style(b);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, k);
    return b;
}

static void *srch_open(ui_set_t *s, lv_obj_t *pane)
{
    ui_set_hide_actions(s);
    if (!AI() || !AI()->search) {
        ui_set_note(pane, _("This vigild cannot search events."), UI_C(TEXT2));
        return NULL;
    }
    srch_t *k = calloc(1, sizeof *k);
    if (!k) return NULL;
    k->s = s;
    g_srch = k;
    if (!g_q.init) {
        g_q.init = 1;
        g_q.range = 1;                  /* today */
    }
    k->n_chans = cameras(k->chans, UI_REC_CAMS);
    lv_obj_t *f = filters(pane);
    lv_obj_t *r1 = wrap_row(f);
    lv_obj_t *l = ui_label(r1, _("Cameras"), VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_width(l, UI_PX(90));
    k->cam_chip[0] = chip(k, r1, _("All"), cam_chip_cb);
    for (int i = 0; i < k->n_chans; ++i) k->cam_chip[i + 1] = cam_chip(s, r1, k->chans[i], cam_chip_cb, k);
    lv_obj_t *r2 = wrap_row(f);
    l = ui_label(r2, _("Kinds"), VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_width(l, UI_PX(90));
    k->kind_chip[0] = chip(k, r2, _("All"), kind_chip_cb);
    for (int i = 0; i < N_KIND_CHIPS; ++i) k->kind_chip[i + 1] = chip(k, r2, _(KIND_CHIPS[i].name), kind_chip_cb);
    lv_obj_t *r3 = wrap_row(f);
    l = ui_label(r3, _("When"), VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_width(l, UI_PX(90));
    k->range_dd = ui_set_dropdown(s, r3, _(RANGES), g_q.range, 200);
    if (g_q.range == RANGE_DAYS) {
        char d[32];
        days_text(&g_q.days, d, sizeof d);
        ui_label(r3, d, VG_FONT_SM_LV, UI_C(TEXT2));
    }
    l = ui_label(r3, _("  Area"), VG_FONT_MD_LV, UI_C(TEXT));
    k->area_btn = ui_set_button(s, r3, LV_SYMBOL_EDIT, _("Draw on the picture"));
    lv_obj_add_event_cb(k->area_btn, area_open_cb, LV_EVENT_CLICKED, k);
    k->area_lbl = ui_label(r3, "", VG_FONT_SM_LV, UI_C(TEXT2));
    k->area_clr = ui_set_button(s, r3, LV_SYMBOL_CLOSE, _("Clear"));
    lv_obj_add_event_cb(k->area_clr, area_clear_cb, LV_EVENT_CLICKED, k);
    lv_obj_t *go = ui_set_button(s, r3, LV_SYMBOL_EYE_OPEN, _("Search"));
    ui_btn_accent(go);
    lv_obj_add_event_cb(go, search_cb, LV_EVENT_CLICKED, k);
    chips_sync(k);

    lv_obj_t *head = hbox(pane);
    lv_obj_set_width(head, LV_PCT(100));
    k->head = head;
    k->count = ui_label(head, "", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_flex_grow(k->count, 1);
    k->pager = hbox(head);
    k->prev = ui_set_button(s, k->pager, LV_SYMBOL_LEFT, NULL);
    lv_obj_add_event_cb(k->prev, page_cb, LV_EVENT_CLICKED, k);
    ui_label(k->pager, "", VG_FONT_MD_LV, UI_C(TEXT));
    k->next = ui_set_button(s, k->pager, LV_SYMBOL_RIGHT, NULL);
    lv_obj_set_user_data(k->next, (void *)1);
    lv_obj_add_event_cb(k->next, page_cb, LV_EVENT_CLICKED, k);
    wait_init(&k->wait, s, pane);
    k->list = lv_obj_create(pane);
    ui_plain(k->list);
    ui_ring_room(k->list);
    lv_obj_set_size(k->list, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(k->list, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(k->list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(k->list, VG_SPACE_XS, 0);
    for (int r = 0; r < ROWS; ++r) k->row_ev[r] = -1;
    results_build(k);
    k->timer = lv_timer_create(thumbs_cb, POLL_MS, k);
    if (g_q.run) {
        g_q.run = 0;
        do_search(k);
    }
    return k;
}

static void srch_close(void *st)
{
    srch_t *k = st;
    if (g_srch == k) g_srch = NULL;
    if (!k) return;
    wait_gone(&k->wait);
    if (k->timer) lv_timer_delete(k->timer);
    if (V.panel || AR.panel) ui_popup_close();
    if (AI() && AI()->pictures_drop) AI()->pictures_drop();
    memset(g_ev_thumb, 0, sizeof g_ev_thumb);
    free(k);
}

/* ======================================================================================= */
/* ---- Licence plates -------------------------------------------------------------------- */

/* What the plate search had, kept while vigild runs. */
static struct {
    int            init, range, searched, page, total, n;
    uint64_t       cams;
    char           text[24];
    ui_ai_plate_t  pl[FOUND_MAX];
} g_p;

typedef struct {
    ui_set_t      *s;
    int            chans[UI_REC_CAMS], n_chans;
    lv_obj_t      *ta, *cam_chip[UI_REC_CAMS + 1], *range_dd, *count, *list, *pager, *head;
    int            row_pl[ROWS_MAX];
    lv_timer_t    *timer;
    wait_t         wait;
} plates_t;

/* Each row's pictures: the car (or the one picture) and its plate. */
static ui_thumb_t g_pl_thumb[ROWS_MAX][3];

static void pl_build(plates_t *k);

static void pl_chips_sync(plates_t *k)
{
    uint64_t all = 0;
    for (int i = 0; i < k->n_chans; ++i) {
        all |= 1ull << k->chans[i];
        if (g_p.cams & (1ull << k->chans[i])) lv_obj_add_state(k->cam_chip[i + 1], LV_STATE_CHECKED);
        else lv_obj_remove_state(k->cam_chip[i + 1], LV_STATE_CHECKED);
    }
    if (!g_p.cams || (g_p.cams & all) == all) lv_obj_add_state(k->cam_chip[0], LV_STATE_CHECKED);
    else lv_obj_remove_state(k->cam_chip[0], LV_STATE_CHECKED);
}

static void pl_cam_cb(lv_event_t *e)
{
    plates_t *k = lv_event_get_user_data(e);
    lv_obj_t *b = lv_event_get_target(e);
    if (b == k->cam_chip[0]) {
        g_p.cams = 0;
    } else {
        for (int i = 0; i < k->n_chans; ++i)
            if (k->cam_chip[i + 1] == b) g_p.cams ^= 1ull << k->chans[i];
    }
    pl_chips_sync(k);
}

typedef struct {
    uint64_t      cams;
    char          text[24];
    long long     from, to;
    ui_ai_plate_t pl[FOUND_MAX];
} pl_job_t;

/* Off the UI thread. */
static int pl_run(void *arg)
{
    pl_job_t *j = arg;
    return AI()->plates(j->cams, j->text, j->from, j->to, j->pl, FOUND_MAX);
}

static void pl_done(void *page, void *arg, int n)
{
    plates_t *k = page;
    pl_job_t *j = arg;
    if (!j) {
        g_p.searched = 0;
        pl_build(k);
        if (n == -2) lv_label_set_text(k->count, _("Stopped. Search to look again."));
        return;
    }
    g_p.searched = 1;
    g_p.total = n;
    g_p.n = n < 0 ? 0 : n < FOUND_MAX ? n : FOUND_MAX;
    memcpy(g_p.pl, j->pl, (size_t)g_p.n * sizeof *g_p.pl);
    g_p.page = 0;
    pl_build(k);
}

static void pl_search(plates_t *k)
{
    long long from, to;
    g_p.range = (int)lv_dropdown_get_selected(k->range_dd);
    snprintf(g_p.text, sizeof g_p.text, "%s", lv_textarea_get_text(k->ta));
    range_of(g_p.range, &from, &to);
    pl_job_t *j = malloc(sizeof *j);
    if (!j) return;
    j->cams = g_p.cams;
    snprintf(j->text, sizeof j->text, "%s", g_p.text);
    j->from = from;
    j->to = to;
    lv_label_set_text(k->count, "");
    lv_obj_add_flag(k->pager, LV_OBJ_FLAG_HIDDEN);
    wait_start(&k->wait, k->s, k->head, pl_run, j, free, pl_done, k);
}

static void pl_search_cb(lv_event_t *e) { pl_search(lv_event_get_user_data(e)); }

static void pl_play_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    if (i < 0 || i >= g_p.n) return;
    if (!AI()->play) {
        ui_not_yet(_("Playback"));
        return;
    }
    AI()->play(g_p.pl[i].cam - 1, g_p.pl[i].time - pre_s());
}

static void pl_backup_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    if (i < 0 || i >= g_p.n) return;
    const ui_ai_plate_t *p = &g_p.pl[i];
    unsigned long long from = (unsigned long long)(p->time - pre_s()) * 1000000ull;
    unsigned long long to = (unsigned long long)(p->time + 1 + post_s()) * 1000000ull;
    ui_vbackup_range(p->cam - 1, 0, from, to, _("around the plate"));
}

static void pl_page_cb(lv_event_t *e)
{
    plates_t *k = lv_event_get_user_data(e);
    int d = lv_obj_get_user_data(lv_event_get_target(e)) ? 1 : -1;
    int pages = (g_p.n + ROWS - 1) / ROWS;
    g_p.page += d;
    if (g_p.page < 0) g_p.page = 0;
    if (g_p.page >= pages) g_p.page = pages ? pages - 1 : 0;
    pl_build(k);
}

static void pl_view_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    if (i >= 0 && i < g_p.n && g_p.pl[i].img) view_open(g_p.pl[i].img, g_p.pl[i].cam, g_p.pl[i].time);
}

static void pl_build(plates_t *k)
{
    if (V.panel) ui_popup_close();
    if (AI()->pictures_drop) AI()->pictures_drop();
    lv_obj_clean(k->list);
    memset(g_pl_thumb, 0, sizeof g_pl_thumb);
    for (int r = 0; r < ROWS_MAX; ++r) k->row_pl[r] = -1;
    lv_obj_add_flag(k->pager, LV_OBJ_FLAG_HIDDEN);
    if (!g_p.searched) {
        lv_label_set_text(k->count, _("Type a plate or part of it (or nothing for all), then Search."));
        return;
    }
    if (g_p.total < 0) {
        lv_label_set_text(k->count, _("The plates cannot be read here."));
        return;
    }
    if (g_p.total > g_p.n) lv_label_set_text_fmt(k->count, _("%d plates, the newest %d shown"), g_p.total, g_p.n);
    else lv_label_set_text_fmt(k->count, ui_tn(g_p.total, "%d plate", "%d plates"), g_p.total);
    int pages = (g_p.n + ROWS - 1) / ROWS;
    if (g_p.page >= pages) g_p.page = pages ? pages - 1 : 0;
    if (pages > 1) {
        lv_obj_remove_flag(k->pager, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text_fmt(lv_obj_get_child(k->pager, 1), "%d / %d", g_p.page + 1, pages);
    }
    if (!g_p.n) {
        ui_label(k->list, g_p.text[0] ? _("No such plate in that time.") : _("No plates in that time."), VG_FONT_MD_LV,
                 UI_C(TEXT2));
        return;
    }
    for (int r = 0; r < ROWS; ++r) {
        int i = g_p.page * ROWS + r;
        if (i >= g_p.n) break;
        k->row_pl[r] = i;
        const ui_ai_plate_t *p = &g_p.pl[i];
        lv_obj_t *row = lv_button_create(k->list);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, LV_PCT(100), THUMB_H + UI_PX(10));
        lv_obj_set_style_bg_color(row, UI_C(PANEL2), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(row, UI_C(HOVER), LV_STATE_HOVERED);
        lv_obj_set_style_radius(row, VG_RADIUS_SM, 0);
        lv_obj_set_style_pad_all(row, UI_PX(5), 0);
        lv_obj_set_style_pad_column(row, VG_SPACE_MD, 0);
        lv_obj_add_style(row, &ui_st_focus, LV_STATE_FOCUSED);
        lv_obj_set_layout(row, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_user_data(row, (void *)(intptr_t)i);
        lv_obj_add_event_cb(row, pl_play_cb, LV_EVENT_CLICKED, k);
        lv_group_add_obj(ui_set_group(k->s), row);
        /* The car and its plate, as the camera sent them, side by side (from
         * one that sends three: the frame, the car, the plate);
         * else the picture taken as it was read; else the recording's;
         * else the icon. */
        char key[72];
        int both = p->img && (p->img_pics & UI_AI_PIC_FULL) && (p->img_pics & UI_AI_PIC_TARGET);
        ui_ai_row_key(p->img, p->img_pics, both ? UI_AI_PIC_FULL : 0, p->snapshot, p->recorded, p->cam, p->time, key, sizeof key);
        ui_thumb_make(&g_pl_thumb[r][0], row, THUMB_W, THUMB_H, key, &ui_icon_nav_plates, VG_COLOR_EV_VEHICLE);
        if (p->img && p->img_pics) thumb_clickable(&g_pl_thumb[r][0], k->s, pl_view_cb, i);
        if (both) {
            img_key(p->img, p->img_pics, UI_AI_PIC_TARGET, key, sizeof key);
            ui_thumb_make(&g_pl_thumb[r][1], row, THUMB_W, THUMB_H, key, &ui_icon_nav_plates, VG_COLOR_EV_VEHICLE);
            thumb_clickable(&g_pl_thumb[r][1], k->s, pl_view_cb, i);
        }
        if (p->img && (p->img_pics & UI_AI_PIC_PLATE) && (p->img_pics & (UI_AI_PIC_FULL | UI_AI_PIC_TARGET))) {
            img_key(p->img, p->img_pics, UI_AI_PIC_PLATE, key, sizeof key);
            ui_thumb_make(&g_pl_thumb[r][2], row, THUMB_W, THUMB_H, key, &ui_icon_nav_plates, VG_COLOR_EV_VEHICLE);
            thumb_clickable(&g_pl_thumb[r][2], k->s, pl_view_cb, i);
        }
        lv_obj_t *col = vbox(row);
        ui_inert(col);
        lv_obj_set_flex_grow(col, 1);
        lv_obj_set_style_pad_row(col, 2, 0);
        lv_obj_t *pl = ui_label(col, p->plate, VG_FONT_LG_LV, UI_C(TEXT));
        lv_obj_set_style_text_letter_space(pl, UI_PX(2), 0);
        char when[48], cam[48], line[200], extra[48] = "";
        when_text(p->time, when, sizeof when);
        ui_chan_ref(p->cam - 1, cam, sizeof cam);
        if (p->country[0]) snprintf(extra, sizeof extra, "   %s", p->country);
        if (p->conf >= 0)
            snprintf(extra + strlen(extra), sizeof extra - strlen(extra), "   %d %%", p->conf);
        snprintf(line, sizeof line, "%s   %s%s   %s", when, cam, extra, p->recorded ? _("recorded") : _("not recorded"));
        ui_label(col, line, VG_FONT_SM_LV, UI_C(TEXT2));
        lv_obj_t *pb = ui_btn(row, LV_SYMBOL_PLAY, _("Play"));
        lv_obj_set_user_data(pb, (void *)(intptr_t)i);
        lv_obj_add_event_cb(pb, pl_play_cb, LV_EVENT_CLICKED, k);
        lv_group_add_obj(ui_set_group(k->s), pb);
        lv_obj_t *bb = ui_btn(row, LV_SYMBOL_DOWNLOAD, _("Back up"));
        lv_obj_set_user_data(bb, (void *)(intptr_t)i);
        lv_obj_add_event_cb(bb, pl_backup_cb, LV_EVENT_CLICKED, k);
        lv_group_add_obj(ui_set_group(k->s), bb);
        if (!p->recorded) lv_obj_add_state(bb, LV_STATE_DISABLED);
    }
}

static void pl_thumbs_cb(lv_timer_t *t)
{
    (void)t;
    for (int r = 0; r < ROWS; ++r)
        for (int j = 0; j < 3; ++j) ui_thumb_poll(&g_pl_thumb[r][j]);
}

static void *plates_open(ui_set_t *s, lv_obj_t *pane)
{
    ui_set_hide_actions(s);
    if (!AI() || !AI()->plates) {
        ui_set_note(pane, _("This vigild cannot search licence plates."), UI_C(TEXT2));
        return NULL;
    }
    plates_t *k = calloc(1, sizeof *k);
    if (!k) return NULL;
    k->s = s;
    if (!g_p.init) {
        g_p.init = 1;
        g_p.range = 1;                  /* today */
    }
    k->n_chans = cameras(k->chans, UI_REC_CAMS);
    lv_obj_t *f = filters(pane);
    lv_obj_t *r0 = hbox(f);
    lv_obj_set_width(r0, LV_PCT(100));
    lv_obj_t *l = ui_label(r0, _("Plate"), VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_width(l, UI_PX(90));
    k->ta = ui_set_text(s, r0, g_p.text, 20, 220);
    lv_textarea_set_placeholder_text(k->ta, _("A123BC"));
    lv_obj_add_event_cb(k->ta, pl_search_cb, LV_EVENT_READY, k);
    ui_label(r0, _("any part; Latin or Cyrillic letters; ? one character, * any number"), VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_t *r1 = wrap_row(f);
    l = ui_label(r1, _("Cameras"), VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_width(l, UI_PX(90));
    k->cam_chip[0] = ui_set_button(s, r1, NULL, _("All"));
    chip_style(k->cam_chip[0]);
    lv_obj_add_event_cb(k->cam_chip[0], pl_cam_cb, LV_EVENT_CLICKED, k);
    for (int i = 0; i < k->n_chans; ++i) k->cam_chip[i + 1] = cam_chip(s, r1, k->chans[i], pl_cam_cb, k);
    lv_obj_t *r2 = hbox(f);
    l = ui_label(r2, _("When"), VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_width(l, UI_PX(90));
    k->range_dd = ui_set_dropdown(s, r2, _(RANGES), g_p.range, 200);
    lv_obj_t *go = ui_set_button(s, r2, LV_SYMBOL_EYE_OPEN, _("Search"));
    ui_btn_accent(go);
    lv_obj_add_event_cb(go, pl_search_cb, LV_EVENT_CLICKED, k);
    pl_chips_sync(k);

    lv_obj_t *head = hbox(pane);
    lv_obj_set_width(head, LV_PCT(100));
    k->head = head;
    k->count = ui_label(head, "", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_flex_grow(k->count, 1);
    k->pager = hbox(head);
    lv_obj_t *prev = ui_set_button(s, k->pager, LV_SYMBOL_LEFT, NULL);
    lv_obj_add_event_cb(prev, pl_page_cb, LV_EVENT_CLICKED, k);
    ui_label(k->pager, "", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_t *next = ui_set_button(s, k->pager, LV_SYMBOL_RIGHT, NULL);
    lv_obj_set_user_data(next, (void *)1);
    lv_obj_add_event_cb(next, pl_page_cb, LV_EVENT_CLICKED, k);
    wait_init(&k->wait, s, pane);
    k->list = lv_obj_create(pane);
    ui_plain(k->list);
    ui_ring_room(k->list);
    lv_obj_set_size(k->list, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(k->list, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(k->list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(k->list, VG_SPACE_XS, 0);
    pl_build(k);
    k->timer = lv_timer_create(pl_thumbs_cb, POLL_MS, k);
    return k;
}

static void plates_close(void *st)
{
    plates_t *k = st;
    if (!k) return;
    wait_gone(&k->wait);
    if (k->timer) lv_timer_delete(k->timer);
    if (V.panel) ui_popup_close();
    if (AI() && AI()->pictures_drop) AI()->pictures_drop();
    memset(g_pl_thumb, 0, sizeof g_pl_thumb);
    free(k);
}

/* ======================================================================================= */
/* ---- Day summary ----------------------------------------------------------------------- */

/* A camera's day at a glance: a tile per person, vehicle, face, plate,
 * animal or loitering (day_sum.h: repeats of one thing in one spot
 * folded into one), oldest first, each with its picture, time and kind.
 * A click plays from a few seconds before. Pictures are made only for
 * the page shown (decoded off this thread, at most a page of them kept):
 * the camera's own, else the snapshot taken, cut around the box, else
 * the recording's, made and cached by the app. */
#define SUM_TW      UI_PX(152)          /* a tile's picture, 16:9 */
#define SUM_TH      UI_PX(86)
#define SUM_CAP_H   UI_PX(22)           /* its caption */
#define SUM_GAP     VG_SPACE_SM
#define SUM_TOP     UI_PX(250)          /* what the page takes above the tiles */
#define SUM_PAGE_MAX 32                 /* the pictures a page keeps (the bridge's 32) */

static const char *const SUM_DAYS = N_("Today\nYesterday\nChosen day");
static const char *const SUM_GAPS = N_("1 minute\n5 minutes\n15 minutes\nEvery event");
static const int SUM_GAP_S[] = { 60, 300, 900, 0 };

static struct {
    int           init, ch, day, gap, page, n, events, made;
    long          ymd;                  /* Chosen day */
    ui_ai_tile_t  t[UI_AI_TILES];
} g_s;

typedef struct {
    ui_set_t   *s;
    int         chans[UI_REC_CAMS], n_chans;
    lv_obj_t   *cam_dd, *day_dd, *gap_dd, *day_lbl, *count, *pager, *grid, *head;
    int         cols, rows;
    ui_thumb_t     th[SUM_PAGE_MAX];
    lv_timer_t *timer;
    ui_cal_t   *cal;
    wait_t      wait;
} sum_t;

static sum_t *g_sum;

static int sum_per_page(const sum_t *k) { return k->cols * k->rows; }

static void sum_range(long long *from, long long *to)
{
    time_t now = now_s();
    long long day = midnight(now);
    if (g_s.day == 1) day = midnight((time_t)(day - 12 * 3600));
    else if (g_s.day == 2 && g_s.ymd) day = ymd_midnight(g_s.ymd);
    *from = day;
    *to = midnight((time_t)(day + 36 * 3600));
}

/* The key of a tile's picture: the camera's target as it is; its frame or
 * the snapshot cut around the box; else the recording's; "" none. */
static void tile_key(const ui_ai_tile_t *t, char *out, size_t cap)
{
    char hx[12] = "all";
    if (t->has_box) snprintf(hx, sizeof hx, "%02x%02x%02x%02x", t->box[0], t->box[1], t->box[2], t->box[3]);
    char inner[80] = "";
    if (t->img && (t->img_pics & UI_AI_PIC_TARGET)) {
        snprintf(out, cap, "img:%llu:t", t->img);
        return;
    }
    if (t->img && (t->img_pics & UI_AI_PIC_FULL)) snprintf(inner, sizeof inner, "img:%llu:f", t->img);
    else if (t->snapshot[0]) snprintf(inner, sizeof inner, "%s", t->snapshot);
    if (inner[0]) {
        if (t->has_box) snprintf(out, cap, "crop:%s:%s", hx, inner);
        else snprintf(out, cap, "%s", inner);
    } else if (t->recorded) {
        snprintf(out, cap, "rec:%d:%lld:%s", t->cam, t->pic_time, hx);
    } else if (cap) {
        out[0] = 0;
    }
}

static void sum_tile_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_current_target(e));
    if (i < 0 || i >= g_s.n) return;
    if (!AI()->play) {
        ui_not_yet(_("Playback"));
        return;
    }
    AI()->play(g_s.t[i].cam - 1, g_s.t[i].time - pre_s());
}

static void sum_build(sum_t *k)
{
    if (AI()->pictures_drop) AI()->pictures_drop();
    lv_obj_clean(k->grid);
    memset(k->th, 0, sizeof k->th);
    char d[32] = "";
    if (g_s.day == 2 && g_s.ymd) ui_ymd_text(g_s.ymd, 1, d, sizeof d);
    lv_label_set_text(k->day_lbl, d);
    if (!g_s.made) {
        lv_label_set_text(k->count, _("Choose a camera and a day."));
        lv_obj_add_flag(k->pager, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (g_s.n < 0) {
        lv_label_set_text(k->count, _("The events cannot be read here."));
        lv_obj_add_flag(k->pager, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    int per = sum_per_page(k), pages = (g_s.n + per - 1) / per;
    if (g_s.page >= pages) g_s.page = pages ? pages - 1 : 0;
    lv_label_set_text_fmt(k->count, ui_tn(g_s.events, "%d seen, from %d event", "%d seen, from %d events"), g_s.n, g_s.events);
    if (pages > 1) {
        lv_obj_remove_flag(k->pager, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text_fmt(lv_obj_get_child(k->pager, 1), "%d / %d", g_s.page + 1, pages);
    } else {
        lv_obj_add_flag(k->pager, LV_OBJ_FLAG_HIDDEN);
    }
    if (!g_s.n) {
        ui_label(k->grid, _("Nobody and nothing seen that day."), VG_FONT_MD_LV, UI_C(TEXT2));
        return;
    }
    for (int r = 0; r < per; ++r) {
        int i = g_s.page * per + r;
        if (i >= g_s.n) break;
        const ui_ai_tile_t *t = &g_s.t[i];
        lv_obj_t *b = lv_button_create(k->grid);
        lv_obj_remove_style_all(b);
        lv_obj_set_size(b, SUM_TW + 2 * UI_PX(3), SUM_TH + SUM_CAP_H + 2 * UI_PX(3));
        lv_obj_set_style_pad_all(b, UI_PX(3), 0);
        lv_obj_set_style_bg_color(b, UI_C(PANEL2), 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(b, UI_C(HOVER), LV_STATE_HOVERED);
        lv_obj_set_style_radius(b, VG_RADIUS_SM, 0);
        lv_obj_add_style(b, &ui_st_focus, LV_STATE_FOCUSED);
        lv_obj_set_layout(b, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(b, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(b, 2, 0);
        lv_obj_set_user_data(b, (void *)(intptr_t)i);
        lv_obj_add_event_cb(b, sum_tile_cb, LV_EVENT_CLICKED, k);
        lv_group_add_obj(ui_set_group(k->s), b);
        char key[96];
        tile_key(t, key, sizeof key);
        ui_thumb_make(&k->th[r], b, SUM_TW, SUM_TH, key, ui_ai_type_icon(t->type), ui_ai_type_color(t->type));
        lv_obj_t *cap = hbox(b);
        ui_inert(cap);
        lv_obj_set_width(cap, SUM_TW);
        lv_obj_set_style_pad_column(cap, VG_SPACE_XS, 0);
        ui_icon(cap, ui_ai_type_icon(t->type), ui_ai_type_color(t->type));
        char line[64], hm[24];
        ui_time_clock(t->time, 1, hm, sizeof hm);
        if (t->plate[0]) snprintf(line, sizeof line, "%s %.12s", hm, t->plate);
        else if (t->events > 1) snprintf(line, sizeof line, "%s  x%d", hm, t->events);
        else snprintf(line, sizeof line, "%s", hm);
        lv_obj_t *l = ui_label(cap, line, VG_FONT_SM_LV, UI_C(TEXT));
        lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
        lv_obj_set_flex_grow(l, 1);
    }
}

typedef struct {
    int          ch, gap_s, events;
    long long    from, to;
    ui_ai_tile_t t[UI_AI_TILES];
} sum_job_t;

/* Off the UI thread. */
static int sum_run(void *arg)
{
    sum_job_t *j = arg;
    j->events = 0;
    return AI()->summary(j->ch, j->from, j->to, j->gap_s, j->t, UI_AI_TILES, &j->events);
}

static void sum_done(void *page, void *arg, int n)
{
    sum_t *k = page;
    sum_job_t *j = arg;
    if (!j) {
        g_s.made = 0;
        sum_build(k);
        if (n == -2) lv_label_set_text(k->count, _("Stopped."));
        return;
    }
    g_s.n = n;
    g_s.events = j->events;
    if (n > 0) memcpy(g_s.t, j->t, (size_t)(n < UI_AI_TILES ? n : UI_AI_TILES) * sizeof *g_s.t);
    g_s.made = 1;
    g_s.page = 0;
    sum_build(k);
}

static void sum_load(sum_t *k)
{
    long long from, to;
    sum_range(&from, &to);
    sum_job_t *j = malloc(sizeof *j);
    if (!j) return;
    j->ch = g_s.ch;
    j->gap_s = SUM_GAP_S[g_s.gap];
    j->from = from;
    j->to = to;
    lv_label_set_text(k->count, "");
    lv_obj_add_flag(k->pager, LV_OBJ_FLAG_HIDDEN);
    wait_start(&k->wait, k->s, k->head, sum_run, j, free, sum_done, k);
}

static void sum_cam_cb(lv_event_t *e)
{
    sum_t *k = lv_event_get_user_data(e);
    int sel = ui_chan_pick_get(k->cam_dd);
    if (sel < 0 || sel >= k->n_chans) return;
    g_s.ch = k->chans[sel];
    sum_load(k);
}

static void sum_gap_cb(lv_event_t *e)
{
    sum_t *k = lv_event_get_user_data(e);
    g_s.gap = (int)lv_dropdown_get_selected(k->gap_dd);
    sum_load(k);
}

static void sum_cal_day(void *user, int y, int m, int d)
{
    sum_t *k = user;
    g_s.ymd = y * 10000L + m * 100 + d;
    ui_popup_close();
    if (g_sum == k) sum_load(k);
}

static void sum_cal_deleted_cb(lv_event_t *e)
{
    sum_t *k = lv_event_get_user_data(e);
    if (g_sum == k) k->cal = NULL;
}

static void sum_day_cb(lv_event_t *e)
{
    sum_t *k = lv_event_get_user_data(e);
    g_s.day = (int)lv_dropdown_get_selected(k->day_dd);
    if (g_s.day != 2) {
        sum_load(k);
        return;
    }
    lv_obj_t *panel = ui_popup_open(NULL, 420);
    if (!panel) return;
    lv_obj_set_flex_flow(panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(panel, VG_SPACE_SM, 0);
    ui_label(panel, _("The day"), VG_FONT_MD_LV, UI_C(TEXT));
    ui_cal_cb_t cb = { .on_day = sum_cal_day, .user = k };
    k->cal = ui_cal_create(panel, ui_popup_group(), 52, 40, &cb);
    long today = ymd_of(now_s()), a = g_s.ymd ? g_s.ymd : today;
    ui_cal_show(k->cal, (int)(a / 10000), (int)(a / 100 % 100));
    ui_cal_today(k->cal, today);
    ui_cal_select(k->cal, a, a);
    lv_obj_add_event_cb(panel, sum_cal_deleted_cb, LV_EVENT_DELETE, k);
    ui_popup_place(NULL);
}

static void sum_page_cb(lv_event_t *e)
{
    sum_t *k = lv_event_get_user_data(e);
    int d = lv_obj_get_user_data(lv_event_get_target(e)) ? 1 : -1, per = sum_per_page(k);
    int pages = (g_s.n + per - 1) / per;
    g_s.page += d;
    if (g_s.page < 0) g_s.page = 0;
    if (g_s.page >= pages) g_s.page = pages ? pages - 1 : 0;
    sum_build(k);
}

static void sum_thumbs_cb(lv_timer_t *t)
{
    sum_t *k = lv_timer_get_user_data(t);
    for (int r = 0; r < SUM_PAGE_MAX; ++r) ui_thumb_poll(&k->th[r]);
}

static void *sum_open(ui_set_t *s, lv_obj_t *pane)
{
    ui_set_hide_actions(s);
    if (!AI() || !AI()->summary) {
        ui_set_note(pane, _("This vigild makes no day summaries."), UI_C(TEXT2));
        return NULL;
    }
    sum_t *k = calloc(1, sizeof *k);
    if (!k) return NULL;
    k->s = s;
    g_sum = k;
    k->n_chans = cameras(k->chans, UI_REC_CAMS);
    if (!k->n_chans) {
        ui_set_note(pane, _("No camera yet: add one under Camera."), UI_C(TEXT2));
        return k;
    }
    if (!g_s.init) {
        g_s.init = 1;
        g_s.ch = k->chans[0];
    }
    int sel = 0;
    for (int i = 0; i < k->n_chans; ++i)
        if (k->chans[i] == g_s.ch) sel = i;
    g_s.ch = k->chans[sel];
    /* as many tiles as the pane holds without scrolling, at most a page
     * of pictures */
    int sw = lv_display_get_horizontal_resolution(NULL), sh = lv_display_get_vertical_resolution(NULL);
    int tw = SUM_TW + 2 * UI_PX(3) + SUM_GAP, tht = SUM_TH + SUM_CAP_H + 2 * UI_PX(3) + SUM_GAP;
    k->cols = (sw - NAV_W - 2 * VG_SPACE_XL) / tw;
    if (k->cols < 1) k->cols = 1;

    lv_obj_t *f = filters(pane);
    lv_obj_t *r1 = hbox(f);
    ui_label(r1, _("Camera"), VG_FONT_MD_LV, UI_C(TEXT));
    k->cam_dd = ui_chan_pick(r1, ui_set_group(s), NULL, k->chans, k->n_chans, sel);
    lv_obj_add_event_cb(k->cam_dd, sum_cam_cb, LV_EVENT_VALUE_CHANGED, k);
    k->rows = (sh - SUM_TOP - ui_chan_pick_fit(k->cam_dd)) / tht;
    if (k->rows < 1) k->rows = 1;
    while (k->cols * k->rows > SUM_PAGE_MAX) --k->rows;
    lv_obj_t *r2 = hbox(f);
    ui_label(r2, _("Day"), VG_FONT_MD_LV, UI_C(TEXT));
    k->day_dd = ui_set_dropdown(s, r2, _(SUM_DAYS), g_s.day, 180);
    lv_obj_add_event_cb(k->day_dd, sum_day_cb, LV_EVENT_VALUE_CHANGED, k);
    k->day_lbl = ui_label(r2, "", VG_FONT_SM_LV, UI_C(TEXT2));
    ui_label(r2, _("  Repeats within"), VG_FONT_MD_LV, UI_C(TEXT));
    k->gap_dd = ui_set_dropdown(s, r2, _(SUM_GAPS), g_s.gap, 180);
    lv_obj_add_event_cb(k->gap_dd, sum_gap_cb, LV_EVENT_VALUE_CHANGED, k);

    lv_obj_t *head = hbox(pane);
    lv_obj_set_width(head, LV_PCT(100));
    k->head = head;
    k->count = ui_label(head, "", VG_FONT_MD_LV, UI_C(TEXT));
    ui_label(head, _("   A tile plays from a few seconds before it."), VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_t *fill = lv_obj_create(head);
    ui_plain(fill);
    lv_obj_set_size(fill, 1, 1);
    lv_obj_set_flex_grow(fill, 1);
    k->pager = hbox(head);
    lv_obj_t *prev = ui_set_button(s, k->pager, LV_SYMBOL_LEFT, NULL);
    lv_obj_add_event_cb(prev, sum_page_cb, LV_EVENT_CLICKED, k);
    ui_label(k->pager, "", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_t *next = ui_set_button(s, k->pager, LV_SYMBOL_RIGHT, NULL);
    lv_obj_set_user_data(next, (void *)1);
    lv_obj_add_event_cb(next, sum_page_cb, LV_EVENT_CLICKED, k);
    wait_init(&k->wait, s, pane);
    k->grid = lv_obj_create(pane);
    ui_plain(k->grid);
    ui_ring_room(k->grid);
    lv_obj_set_size(k->grid, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(k->grid, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(k->grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_row(k->grid, SUM_GAP, 0);
    lv_obj_set_style_pad_column(k->grid, SUM_GAP, 0);
    sum_load(k);
    k->timer = lv_timer_create(sum_thumbs_cb, POLL_MS, k);
    return k;
}

static void sum_close(void *st)
{
    sum_t *k = st;
    if (g_sum == k) g_sum = NULL;
    if (!k) return;
    wait_gone(&k->wait);
    if (k->timer) lv_timer_delete(k->timer);
    if (k->cal) ui_popup_close();
    if (AI() && AI()->pictures_drop) AI()->pictures_drop();
    free(k);
}

/* ======================================================================================= */
/* ---- Face search ----------------------------------------------------------------------- */

/* Faces found again by likeness (face_emb.h), where the recorder has a
 * face-recognition model: the faces of the last week to pick one from
 * (the face events with their pictures), then the faces like it, newest
 * first, each with how alike. A click on a result plays from a few
 * seconds before it. Without a model, why. */
#define FACE_DAYS   7
#define FACE_PICK   SUM_PAGE_MAX

static struct {
    int            n, picked, found, total;
    ui_ai_event_t  ev[FACE_PICK];
    ui_ai_face_t   hit[FACE_PICK];
    unsigned long long pick_img;
    int            pick_cam;
    long long      pick_ms;
} g_f;

typedef struct {
    ui_set_t   *s;
    lv_obj_t   *head, *grid, *back, *top;
    ui_thumb_t     th[FACE_PICK];
    lv_timer_t *timer;
    wait_t      wait;
} face_t;

/* The faces to pick from, or those like the one picked: off the UI thread. */
typedef struct {
    int           like;                 /* 0 the faces to pick from; 1 those like cam/time_ms */
    int           cam;
    long long     time_ms, now;
    ui_ai_event_t ev[FOUND_MAX];
    ui_ai_face_t  hit[FACE_PICK];
} face_job_t;

static int face_run(void *arg)
{
    face_job_t *j = arg;
    if (j->like)
        return AI()->face_search(j->cam, j->time_ms, j->now - 30LL * 86400, j->now + 1, 363, j->hit, FACE_PICK);
    return AI()->search(0, 1u << 3, j->now - FACE_DAYS * 86400LL, j->now + 1, j->ev, FOUND_MAX);
}

static face_t *g_face;
static void face_build(face_t *k);

static lv_obj_t *face_tile(face_t *k, int r, const char *key, const char *line, lv_event_cb_t cb, int i)
{
    lv_obj_t *b = lv_button_create(k->grid);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, SUM_TW + 2 * UI_PX(3), SUM_TH + SUM_CAP_H + 2 * UI_PX(3));
    lv_obj_set_style_pad_all(b, UI_PX(3), 0);
    lv_obj_set_style_bg_color(b, UI_C(PANEL2), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(b, UI_C(HOVER), LV_STATE_HOVERED);
    lv_obj_set_style_radius(b, VG_RADIUS_SM, 0);
    lv_obj_add_style(b, &ui_st_focus, LV_STATE_FOCUSED);
    lv_obj_set_layout(b, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(b, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(b, 2, 0);
    lv_obj_set_user_data(b, (void *)(intptr_t)i);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, k);
    lv_group_add_obj(ui_set_group(k->s), b);
    ui_thumb_make(&k->th[r], b, SUM_TW, SUM_TH, key, &ui_icon_ev_face, VG_COLOR_EV_HUMAN);
    lv_obj_t *l = ui_label(b, line, VG_FONT_SM_LV, UI_C(TEXT));
    ui_inert(l);
    lv_obj_set_width(l, SUM_TW);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    return b;
}

static void face_hit_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_current_target(e));
    if (i < 0 || i >= g_f.found || !AI()->play) return;
    AI()->play(g_f.hit[i].cam - 1, g_f.hit[i].time_ms / 1000 - pre_s());
}

static void face_done(void *page, void *arg, int n)
{
    face_t *k = page;
    face_job_t *j = arg;
    if (!j) {
        if (n == -2) lv_label_set_text(k->head, _("Stopped."));
        return;
    }
    if (j->like) {
        g_f.total = n;
        g_f.found = n < 0 ? 0 : n < FACE_PICK ? n : FACE_PICK;
        memcpy(g_f.hit, j->hit, (size_t)g_f.found * sizeof *g_f.hit);
        g_f.picked = 1;
    } else {
        g_f.n = 0;
        for (int i = 0; i < n && i < FOUND_MAX && g_f.n < FACE_PICK; ++i)
            if (j->ev[i].img && (j->ev[i].img_pics & UI_AI_PIC_TARGET)) g_f.ev[g_f.n++] = j->ev[i];
    }
    face_build(k);
}

static void face_pick_cb(lv_event_t *e)
{
    face_t *k = lv_event_get_user_data(e);
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_current_target(e));
    if (i < 0 || i >= g_f.n) return;
    ui_ai_image_t im;
    /* the likeness is kept by camera and the picture's time */
    if (!AI()->image || AI()->image(g_f.ev[i].img, &im) < 0) {
        ui_toast(UI_TOAST_WARN, _("This face's picture is gone"));
        return;
    }
    g_f.pick_img = g_f.ev[i].img;
    g_f.pick_cam = im.cam;
    g_f.pick_ms = im.time_ms;
    face_job_t *j = malloc(sizeof *j);
    if (!j) return;
    j->like = 1;
    j->cam = im.cam;
    j->time_ms = im.time_ms;
    j->now = (long long)now_s();
    lv_label_set_text(k->head, "");
    wait_start(&k->wait, k->s, k->top, face_run, j, free, face_done, k);
}

static void face_back_cb(lv_event_t *e)
{
    g_f.picked = 0;
    face_build(lv_event_get_user_data(e));
}

static void face_build(face_t *k)
{
    if (AI()->pictures_drop) AI()->pictures_drop();
    lv_obj_clean(k->grid);
    memset(k->th, 0, sizeof k->th);
    char key[96], line[64];
    if (!g_f.picked) {
        lv_obj_add_flag(k->back, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text_fmt(k->head, _("Pick a face (the last %d days' faces):"), FACE_DAYS);
        if (!g_f.n) ui_label(k->grid, _("No face kept in that time."), VG_FONT_MD_LV, UI_C(TEXT2));
        for (int i = 0; i < g_f.n; ++i) {
            const ui_ai_event_t *ev = &g_f.ev[i];
            img_key(ev->img, ev->img_pics, UI_AI_PIC_TARGET, key, sizeof key);
            char when[48];
            when_text(ev->time, when, sizeof when);
            snprintf(line, sizeof line, "CAM%d %s", ev->cam, when);
            face_tile(k, i, key, line, face_pick_cb, i);
        }
        return;
    }
    lv_obj_remove_flag(k->back, LV_OBJ_FLAG_HIDDEN);
    if (g_f.total == -2) lv_label_set_text(k->head, _("No likeness kept of that face: it was found before the model was here."));
    else if (g_f.total < 0) lv_label_set_text(k->head, _("No recording disk: no faces kept."));
    else lv_label_set_text_fmt(k->head, ui_tn(g_f.total, "%d face like it in the last 30 days, newest first%s:", "%d faces like it in the last 30 days, newest first%s:"), g_f.total, g_f.total > g_f.found ? _(" (the newest shown)") : "");
    for (int i = 0; i < g_f.found; ++i) {
        const ui_ai_face_t *h = &g_f.hit[i];
        img_key(h->img, h->img_pics, UI_AI_PIC_TARGET, key, sizeof key);
        time_t t = (time_t)(h->time_ms / 1000);
        struct tm tm;
        localtime_r(&t, &tm);
        char d[16], hm[24];
        ui_format_day(&tm, d, sizeof d);
        ui_format_time(&tm, 0, hm, sizeof hm);
        snprintf(line, sizeof line, "%d %% CAM%d %s %s", (h->sim + 5) / 10, h->cam, d, hm);
        face_tile(k, i, key, line, face_hit_cb, i);
    }
}

static void face_thumbs_cb(lv_timer_t *t)
{
    face_t *k = lv_timer_get_user_data(t);
    for (int r = 0; r < FACE_PICK; ++r) ui_thumb_poll(&k->th[r]);
}

static void *face_open(ui_set_t *s, lv_obj_t *pane)
{
    ui_set_hide_actions(s);
    char why[128] = "";
    if (!AI() || !AI()->face_search || !AI()->face_ready || !AI()->face_ready(why, sizeof why)) {
        ui_set_note(pane, why[0] ? ui_tm(why) : _("This vigild finds no faces by likeness."), UI_C(TEXT));
        ui_set_note(pane, _("Face search finds a person again by their face: where the recorder has a face-recognition "
                          "model, each face its own detection keeps (Events > Recorder events, Face) is kept with its "
                          "likeness, and a face picked here lists the faces like it, newest first."),
                    UI_C(TEXT2));
        return NULL;
    }
    face_t *k = calloc(1, sizeof *k);
    if (!k) return NULL;
    k->s = s;
    g_face = k;
    g_f.n = 0;
    g_f.picked = 0;
    lv_obj_t *top = hbox(pane);
    lv_obj_set_width(top, LV_PCT(100));
    k->top = top;
    k->back = ui_set_button(s, top, LV_SYMBOL_LEFT, _("Another face"));
    lv_obj_add_event_cb(k->back, face_back_cb, LV_EVENT_CLICKED, k);
    k->head = ui_label(top, "", VG_FONT_MD_LV, UI_C(TEXT));
    wait_init(&k->wait, s, pane);
    k->grid = lv_obj_create(pane);
    ui_plain(k->grid);
    ui_ring_room(k->grid);
    lv_obj_set_size(k->grid, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(k->grid, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(k->grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_row(k->grid, SUM_GAP, 0);
    lv_obj_set_style_pad_column(k->grid, SUM_GAP, 0);
    face_build(k);
    k->timer = lv_timer_create(face_thumbs_cb, POLL_MS, k);
    /* the faces to pick from: the face events with their pictures */
    face_job_t *j = malloc(sizeof *j);
    if (j) {
        j->like = 0;
        j->now = (long long)now_s();
        lv_label_set_text(k->head, "");
        lv_obj_clean(k->grid);
        wait_start(&k->wait, k->s, k->top, face_run, j, free, face_done, k);
    }
    return k;
}

static void face_close(void *st)
{
    face_t *k = st;
    if (g_face == k) g_face = NULL;
    if (!k) return;
    wait_gone(&k->wait);
    if (k->timer) lv_timer_delete(k->timer);
    if (AI() && AI()->pictures_drop) AI()->pictures_drop();
    free(k);
}

/* ======================================================================================= */
/* ---- Heatmap --------------------------------------------------------------------------- */

/* Where in a camera's picture things happened over a period: its activity
 * grid (UI_AI_HEAT_W x UI_AI_HEAT_H cells, each the seconds something of
 * the kind was there) painted over its picture, which takes all the page
 * leaves; under it the scale, 0 to the busiest cell's seconds. A
 * click on a cell with something in it searches the events there: Event
 * search with the camera, the period, the kind's types and the 3 x 3
 * cells around it as the area. */
#define HEAT_N     (UI_AI_HEAT_W * UI_AI_HEAT_H)
#define HEAT_RAMP_W UI_PX(200)
#define HEAT_MIN_H  UI_PX(180)          /* the picture's least height: with many cameras the page scrolls */

static const char *const HEAT_PERIODS = N_("Today\nYesterday\nLast 7 days\nCustom");
static const char *const HEAT_KINDS = N_("Motion\nPeople\nVehicles\nAll");

static struct {
    int    init, ch, period, kind;      /* ch: the channel (0-based); kind: UI_AI_HEAT_* */
    days_t days;                        /* Custom */
} g_h;

typedef struct {
    ui_set_t      *s;
    int            chans[UI_REC_CAMS], n_chans;
    lv_obj_t      *cam_dd, *period_dd, *kind_dd, *days_lbl, *pic, *img, *nopic, *scale, *max_lbl, *note;
    lv_image_dsc_t dsc;
    int            have_pic, box_w, box_h, ok, kept;
    lv_area_t      prect;
    unsigned       cells[HEAT_N], max;
    uint8_t       *grey;                /* the camera's picture in grey, a byte a pixel; NULL none */
    int            src_w, src_h;
    uint32_t      *buf;                 /* what is shown: the picture in grey, the heat over it */
    int            buf_w, buf_h;
    lv_timer_t    *timer;
    ui_cal_t      *cal;
    long           pick_from;           /* Custom: the first day clicked, 0 none */
    lv_obj_t      *wait_at;
    wait_t         wait;
} heat_t;

static heat_t *g_heat;

/* The thermal camera's palette: deep blue (nothing, or least) through
 * blue, cyan, green and yellow to orange (most). The web's is the same
 * (ai.js, HEAT_PAL). */
static const uint32_t HEAT_PAL[6] = { 0x0B1A5C, 0x1E50C8, 0x19B4DC, 0x3CC85A, 0xF0E13C, 0xFF8C1E };
#define HEAT_ALPHA 141                  /* of 256: the colour over the grey picture */

static uint32_t heat_pal(float t)
{
    float x = (t < 0 ? 0 : t > 1 ? 1 : t) * 5;
    int i = x >= 5 ? 4 : (int)x;
    float f = x - i;
    uint32_t a = HEAT_PAL[i], b = HEAT_PAL[i + 1];
    int r = (int)((a >> 16 & 255) + (((int)(b >> 16 & 255)) - (int)(a >> 16 & 255)) * f);
    int g = (int)((a >> 8 & 255) + (((int)(b >> 8 & 255)) - (int)(a >> 8 & 255)) * f);
    int bl = (int)((a & 255) + (((int)(b & 255)) - (int)(a & 255)) * f);
    return (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)bl;
}

static void legend_draw_cb(lv_event_t *e)
{
    lv_obj_t *o = lv_event_get_target(e);
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    int w = lv_area_get_width(&a);
    for (int i = 0; i < w; ++i) {
        lv_draw_rect_dsc_t d;
        lv_draw_rect_dsc_init(&d);
        d.bg_color = lv_color_hex(heat_pal((float)i / (w > 1 ? w - 1 : 1)));
        lv_area_t c = { a.x1 + i, a.y1, a.x1 + i, a.y2 };
        lv_draw_rect(lv_event_get_layer(e), &d, &c);
    }
}

/* The grid smoothed: a 1-2-1 blur each way, then each cell's share of the
 * busiest by its square root (light activity still a cool colour, not
 * gone), 0..1 in `t`. The web does the same (ai.js, heatGrid). */
static void heat_grid(const unsigned *cells, float *t)
{
    float a[HEAT_N], b[HEAT_N];
    for (int y = 0; y < UI_AI_HEAT_H; ++y)
        for (int x = 0; x < UI_AI_HEAT_W; ++x) {
            int l = x ? x - 1 : x, r = x < UI_AI_HEAT_W - 1 ? x + 1 : x;
            a[y * UI_AI_HEAT_W + x] = ((float)cells[y * UI_AI_HEAT_W + l] + 2.0f * cells[y * UI_AI_HEAT_W + x] +
                                       cells[y * UI_AI_HEAT_W + r]) / 4;
        }
    float mx = 0;
    for (int y = 0; y < UI_AI_HEAT_H; ++y)
        for (int x = 0; x < UI_AI_HEAT_W; ++x) {
            int u = y ? y - 1 : y, d = y < UI_AI_HEAT_H - 1 ? y + 1 : y;
            float v = (a[u * UI_AI_HEAT_W + x] + 2 * a[y * UI_AI_HEAT_W + x] + a[d * UI_AI_HEAT_W + x]) / 4;
            b[y * UI_AI_HEAT_W + x] = v;
            if (v > mx) mx = v;
        }
    for (int i = 0; i < HEAT_N; ++i) t[i] = mx > 0 ? sqrtf(b[i] / mx) : 0;
}

/* What is shown, made once (a camera, a period, a kind chosen; its picture
 * come), not on each frame: the picture in grey, the smoothed grid over it
 * bilinearly, through a 256-colour table. Without a
 * recording disk, the grey picture alone. */
static void heat_render(heat_t *k)
{
    /* as large as the box holds, a small picture enlarged */
    int w = k->box_w, h = k->box_h, sw = k->src_w, sh = k->src_h;
    if (k->grey && (long)sw * h > (long)w * sh) h = (int)((long)w * sh / sw);
    else if (k->grey) w = (int)((long)h * sw / sh);
    if (w <= 0 || h <= 0) return;
    if (!k->buf || k->buf_w != w || k->buf_h != h) {
        free(k->buf);
        k->buf = malloc((size_t)w * h * 4);
        k->buf_w = w;
        k->buf_h = h;
        if (!k->buf) return;
    }
    /* no contour lines: tried, they broke into dashes along a ridge where
     * the value hovers at a band's edge */
    uint32_t lut[256];
    for (int i = 0; i < 256; ++i) lut[i] = heat_pal(i / 255.0f);
    float t[HEAT_N];
    heat_grid(k->cells, t);
    int colour = k->ok && k->kept;
    /* each column's two grid cells and its weight, once */
    int16_t *cx = malloc((size_t)w * 2 * sizeof *cx);
    uint8_t *fx = malloc((size_t)w);
    if (!cx || !fx) {
        free(cx);
        free(fx);
        return;
    }
    for (int x = 0; x < w; ++x) {
        float g = (x + 0.5f) * UI_AI_HEAT_W / w - 0.5f;
        if (g < 0) g = 0;
        if (g > UI_AI_HEAT_W - 1) g = UI_AI_HEAT_W - 1;
        int i = (int)g;
        cx[2 * x] = (int16_t)i;
        cx[2 * x + 1] = (int16_t)(i < UI_AI_HEAT_W - 1 ? i + 1 : i);
        fx[x] = (uint8_t)((g - i) * 255);
    }
    for (int y = 0; y < h; ++y) {
        float g = (y + 0.5f) * UI_AI_HEAT_H / h - 0.5f;
        if (g < 0) g = 0;
        if (g > UI_AI_HEAT_H - 1) g = UI_AI_HEAT_H - 1;
        int r0 = (int)g, r1 = r0 < UI_AI_HEAT_H - 1 ? r0 + 1 : r0;
        float fy = g - r0;
        const float *a = &t[r0 * UI_AI_HEAT_W], *b = &t[r1 * UI_AI_HEAT_W];
        uint32_t *o = &k->buf[(size_t)y * w];
        /* the picture's two lines around this one, 1/256 of a line */
        int sy = k->grey && h > 1 ? (int)((long long)y * (sh - 1) * 256 / (h - 1)) : 0, vy = sy & 255;
        const uint8_t *p0 = k->grey ? k->grey + (size_t)(sy >> 8) * sw : NULL, *p1 = p0 && vy ? p0 + sw : p0;
        for (int x = 0; x < w; ++x) {
            unsigned grey = 0x28;
            if (p0) {
                int sx = w > 1 ? (int)((long long)x * (sw - 1) * 256 / (w - 1)) : 0, vx = sx & 255, i0 = sx >> 8;
                int i1 = vx ? i0 + 1 : i0;
                grey = ((p0[i0] * (256 - vx) + p0[i1] * vx) * (256 - vy) + (p1[i0] * (256 - vx) + p1[i1] * vx) * vy) >> 16;
            }
            if (!colour) {
                o[x] = 0xFF000000u | grey << 16 | grey << 8 | grey;
                continue;
            }
            float f = fx[x] / 255.0f;
            float top = a[cx[2 * x]] + (a[cx[2 * x + 1]] - a[cx[2 * x]]) * f;
            float bot = b[cx[2 * x]] + (b[cx[2 * x + 1]] - b[cx[2 * x]]) * f;
            uint32_t c = lut[(int)((top + (bot - top) * fy) * 255 + 0.5f) & 255];
            unsigned r = (grey * (256 - HEAT_ALPHA) + (c >> 16 & 255) * HEAT_ALPHA) >> 8;
            unsigned gg = (grey * (256 - HEAT_ALPHA) + (c >> 8 & 255) * HEAT_ALPHA) >> 8;
            unsigned bl = (grey * (256 - HEAT_ALPHA) + (c & 255) * HEAT_ALPHA) >> 8;
            o[x] = 0xFF000000u | r << 16 | gg << 8 | bl;
        }
    }
    free(cx);
    free(fx);
    memset(&k->dsc, 0, sizeof k->dsc);
    k->dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    k->dsc.header.cf = LV_COLOR_FORMAT_XRGB8888;
    k->dsc.header.w = (uint32_t)w;
    k->dsc.header.h = (uint32_t)h;
    k->dsc.header.stride = (uint32_t)w * 4;
    k->dsc.data = (const uint8_t *)k->buf;
    k->dsc.data_size = (uint32_t)(w * h * 4);
    lv_image_set_src(k->img, &k->dsc);
    lv_image_cache_drop(&k->dsc);
    int x0 = (k->box_w - w) / 2, y0 = (k->box_h - h) / 2;
    lv_obj_set_pos(k->img, x0, y0);
    lv_obj_remove_flag(k->img, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(k->nopic, LV_OBJ_FLAG_HIDDEN);
    k->prect = (lv_area_t){ x0, y0, x0 + w - 1, y0 + h - 1 };
    lv_obj_invalidate(k->pic);
}

static void heat_period(long long *from, long long *to)
{
    time_t now = now_s();
    long long day = midnight(now);
    switch (g_h.period) {
    case 0: *from = day; *to = (long long)now + 1; break;
    case 1: *from = midnight((time_t)(day - 12 * 3600)); *to = day; break;
    case 2: *from = day - 6 * 86400LL; *to = (long long)now + 1; break;
    default: days_range(&g_h.days, from, to); break;
    }
}

static void heat_picture(heat_t *k)
{
    if (k->have_pic || !AI()->picture) return;
    char key[16];
    snprintf(key, sizeof key, "live:%d", g_h.ch);
    ui_pic_t p;
    int rc = AI()->picture(key, k->box_w, k->box_h, &p);
    if (rc == 0) return;
    k->have_pic = 1;
    /* only its grey is kept, a quarter of the bridge's, given back at once */
    if (rc > 0 && p.w > 0 && p.h > 0 && (k->grey = malloc((size_t)p.w * p.h))) {
        k->src_w = p.w;
        k->src_h = p.h;
        for (size_t i = 0, n = (size_t)p.w * p.h; i < n; ++i) {
            uint32_t v = p.px[i];
            k->grey[i] = (uint8_t)(((v >> 16 & 255) * 77 + (v >> 8 & 255) * 150 + (v & 255) * 29) >> 8);
        }
    }
    if (AI()->pictures_drop) AI()->pictures_drop();
    heat_render(k);
}

static void heat_poll_cb(lv_timer_t *t) { heat_picture(lv_timer_get_user_data(t)); }

typedef struct {
    int       ch, kind;
    long long from, to;
    unsigned  cells[HEAT_N];
} heat_job_t;

/* Off the UI thread. */
static int heat_run(void *arg)
{
    heat_job_t *j = arg;
    return AI()->heatmap ? AI()->heatmap(j->ch, j->from, j->to, j->kind, j->cells) : -1;
}

static void heat_show(heat_t *k, int rc);

static void heat_done(void *page, void *arg, int rc)
{
    heat_t *k = page;
    heat_job_t *j = arg;
    if (!j) {
        lv_label_set_text(k->note, rc == -2 ? _("Stopped.") : _("The activity cannot be read here."));
        return;
    }
    memcpy(k->cells, j->cells, sizeof k->cells);
    heat_show(k, rc);
}

static void heat_build(heat_t *k)
{
    long long from, to;
    heat_period(&from, &to);
    heat_job_t *j = malloc(sizeof *j);
    if (!j) return;
    j->ch = g_h.ch;
    j->kind = g_h.kind;
    j->from = from;
    j->to = to;
    lv_label_set_text(k->note, "");
    wait_start(&k->wait, k->s, k->wait_at, heat_run, j, free, heat_done, k);
}

static void heat_show(heat_t *k, int rc)
{
    k->ok = rc >= 0;
    k->kept = rc > 0;
    k->max = 0;
    for (int i = 0; k->ok && i < HEAT_N; ++i)
        if (k->cells[i] > k->max) k->max = k->cells[i];
    if (g_h.period == 3) {
        char d[32];
        days_text(&g_h.days, d, sizeof d);
        lv_label_set_text(k->days_lbl, d);
    } else {
        lv_label_set_text(k->days_lbl, "");
    }
    lv_label_set_text_fmt(k->max_lbl, _("%d s"), (int)k->max);
    if (k->kept && k->max) lv_obj_remove_flag(k->scale, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(k->scale, LV_OBJ_FLAG_HIDDEN);
    if (!k->ok) lv_label_set_text(k->note, _("The activity cannot be read here."));
    else if (!k->kept)
        lv_label_set_text(k->note, _("The heatmap is kept with the recordings: it needs a recording disk, and there is "
                                   "none now."));
    else if (!k->max) lv_label_set_text(k->note, _("Nothing seen in that time."));
    else lv_label_set_text(k->note, "");
    if (k->have_pic) heat_render(k);
}

static void heat_switch(heat_t *k)
{
    k->have_pic = 0;
    free(k->grey);
    k->grey = NULL;
    lv_obj_add_flag(k->img, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(k->nopic, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(k->nopic, _("Getting the camera's picture..."));
    k->prect = (lv_area_t){ 0, 0, k->box_w - 1, k->box_h - 1 };
    if (AI()->pictures_drop) AI()->pictures_drop();
    heat_build(k);
    heat_picture(k);
}

static void heat_cam_cb(lv_event_t *e)
{
    heat_t *k = lv_event_get_user_data(e);
    int sel = ui_chan_pick_get(k->cam_dd);
    if (sel < 0 || sel >= k->n_chans) return;
    g_h.ch = k->chans[sel];
    heat_switch(k);
}

static void heat_kind_cb(lv_event_t *e)
{
    heat_t *k = lv_event_get_user_data(e);
    g_h.kind = (int)lv_dropdown_get_selected(k->kind_dd);
    heat_build(k);
}

/* Custom: a calendar, the first day clicked and the last. */
static void heat_cal_day(void *user, int y, int m, int d)
{
    heat_t *k = user;
    long ymd = y * 10000L + m * 100 + d;
    if (!k->pick_from) {
        k->pick_from = ymd;
        ui_cal_select(k->cal, ymd, ymd);
        return;
    }
    g_h.days.from_ymd = k->pick_from < ymd ? k->pick_from : ymd;
    g_h.days.to_ymd = k->pick_from < ymd ? ymd : k->pick_from;
    k->pick_from = 0;
    ui_popup_close();
    if (g_heat == k) heat_build(k);
}

static void heat_cal_deleted_cb(lv_event_t *e)
{
    heat_t *k = lv_event_get_user_data(e);
    if (g_heat == k) k->cal = NULL;
}

static void heat_days_open(heat_t *k)
{
    lv_obj_t *panel = ui_popup_open(NULL, 420);
    if (!panel) return;
    lv_obj_set_flex_flow(panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(panel, VG_SPACE_SM, 0);
    ui_label(panel, _("The first day, then the last"), VG_FONT_MD_LV, UI_C(TEXT));
    ui_cal_cb_t cb = { .on_day = heat_cal_day, .user = k };
    k->cal = ui_cal_create(panel, ui_popup_group(), 52, 40, &cb);
    k->pick_from = 0;
    long today = ymd_of(now_s());
    long a = g_h.days.from_ymd ? g_h.days.from_ymd : today;
    ui_cal_show(k->cal, (int)(a / 10000), (int)(a / 100 % 100));
    ui_cal_today(k->cal, today);
    ui_cal_select(k->cal, a, g_h.days.to_ymd ? g_h.days.to_ymd : a);
    lv_obj_add_event_cb(panel, heat_cal_deleted_cb, LV_EVENT_DELETE, k);
    ui_popup_place(NULL);
}

static void heat_period_cb(lv_event_t *e)
{
    heat_t *k = lv_event_get_user_data(e);
    g_h.period = (int)lv_dropdown_get_selected(k->period_dd);
    if (g_h.period == 3) heat_days_open(k);
    heat_build(k);
}

/* A click on the picture: the events of the 3 x 3 cells around it. */
static void heat_click_cb(lv_event_t *e)
{
    heat_t *k = lv_event_get_user_data(e);
    lv_indev_t *in = lv_indev_active();
    if (!in || !k->ok) return;
    lv_point_t p;
    lv_indev_get_point(in, &p);
    lv_area_t a;
    lv_obj_get_coords(k->pic, &a);
    int w = lv_area_get_width(&k->prect), h = lv_area_get_height(&k->prect);
    int x = (p.x - a.x1 - k->prect.x1) * UI_AI_HEAT_W / (w > 0 ? w : 1);
    int y = (p.y - a.y1 - k->prect.y1) * UI_AI_HEAT_H / (h > 0 ? h : 1);
    if (x < 0 || y < 0 || x >= UI_AI_HEAT_W || y >= UI_AI_HEAT_H) return;
    if (!k->cells[y * UI_AI_HEAT_W + x]) {
        ui_toast(UI_TOAST_WARN, _("Nothing was seen there in that time"));
        return;
    }
    int x0 = x > 0 ? x - 1 : 0, x1 = x < UI_AI_HEAT_W - 1 ? x + 1 : x;
    int y0 = y > 0 ? y - 1 : 0, y1 = y < UI_AI_HEAT_H - 1 ? y + 1 : y;
    static const unsigned TYPES[UI_AI_HEAT_ALL + 1] = { 1u << 1, 1u << 2 | 1u << 3, 1u << 4 | 1u << 12, 0 };
    g_q.init = 1;
    g_q.cams = 1ull << g_h.ch;
    g_q.types = TYPES[g_h.kind];
    g_q.has_area = 1;
    g_q.area_ch = g_h.ch;
    g_q.area = (ui_ai_area_t){ (float)x0 / UI_AI_HEAT_W, (float)y0 / UI_AI_HEAT_H, (float)(x1 - x0 + 1) / UI_AI_HEAT_W,
                               (float)(y1 - y0 + 1) / UI_AI_HEAT_H };
    long long from, to;
    heat_period(&from, &to);
    if (g_h.period == 0) g_q.range = 1;
    else if (g_h.period == 1) g_q.range = 2;
    else if (g_h.period == 2) g_q.range = 4;
    else {
        g_q.range = RANGE_DAYS;
        g_q.days = g_h.days;
    }
    g_q.run = 1;
    ui_set_goto(k->s, UI_AI_SEARCH);
}

static void *heat_open(ui_set_t *s, lv_obj_t *pane)
{
    ui_set_hide_actions(s);
    if (!AI() || !AI()->heatmap) {
        ui_set_note(pane, _("This vigild keeps no activity grids."), UI_C(TEXT2));
        return NULL;
    }
    heat_t *k = calloc(1, sizeof *k);
    if (!k) return NULL;
    k->s = s;
    g_heat = k;
    k->n_chans = cameras(k->chans, UI_REC_CAMS);
    if (!k->n_chans) {
        ui_set_note(pane, _("No camera yet: add one under Camera."), UI_C(TEXT2));
        return k;
    }
    if (!g_h.init) {
        g_h.init = 1;
        g_h.ch = k->chans[0];
        g_h.kind = UI_AI_HEAT_ALL;
    }
    int sel = 0;
    for (int i = 0; i < k->n_chans; ++i)
        if (k->chans[i] == g_h.ch) sel = i;
    g_h.ch = k->chans[sel];
    lv_obj_t *top = hbox(pane);
    lv_obj_t *l = ui_label(top, _("Camera"), VG_FONT_MD_LV, UI_C(TEXT));
    (void)l;
    k->cam_dd = ui_chan_pick(top, ui_set_group(s), NULL, k->chans, k->n_chans, sel);
    lv_obj_add_event_cb(k->cam_dd, heat_cam_cb, LV_EVENT_VALUE_CHANGED, k);
    ui_chan_pick_fit(k->cam_dd);
    lv_obj_t *r2 = hbox(pane);
    ui_label(r2, _("Period"), VG_FONT_MD_LV, UI_C(TEXT));
    k->period_dd = ui_set_dropdown(s, r2, _(HEAT_PERIODS), g_h.period, 180);
    lv_obj_add_event_cb(k->period_dd, heat_period_cb, LV_EVENT_VALUE_CHANGED, k);
    k->days_lbl = ui_label(r2, "", VG_FONT_SM_LV, UI_C(TEXT2));
    ui_label(r2, _("  Kind"), VG_FONT_MD_LV, UI_C(TEXT));
    k->kind_dd = ui_set_dropdown(s, r2, _(HEAT_KINDS), g_h.kind, 160);
    lv_obj_add_event_cb(k->kind_dd, heat_kind_cb, LV_EVENT_VALUE_CHANGED, k);

    /* the picture: the page's width, or what the rows above and the scale
     * under it leave of the height */
    lv_obj_t *main = vbox(pane);
    int foot = lv_font_get_line_height(VG_FONT_SM_LV);
    lv_obj_update_layout(pane);
    lv_area_t pa, ra;
    lv_obj_get_coords(pane, &pa);
    lv_obj_get_coords(r2, &ra);
    int w = lv_obj_get_content_width(pane) - 2 * VG_SPACE_XS;
    int hmax = pa.y2 - VG_SPACE_XL - ra.y2 - VG_SPACE_LG - VG_SPACE_SM - foot - 2 * VG_SPACE_XS;
    if (hmax < HEAT_MIN_H) hmax = HEAT_MIN_H;
    if (w * 9 / 16 > hmax) w = hmax * 16 / 9;
    k->box_w = w & ~1;
    k->box_h = k->box_w * 9 / 16;
    k->pic = lv_obj_create(main);
    ui_plain(k->pic);
    lv_obj_set_size(k->pic, k->box_w, k->box_h);
    lv_obj_set_style_bg_color(k->pic, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(k->pic, LV_OPA_COVER, 0);
    lv_obj_add_flag(k->pic, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(k->pic, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_SCROLL_ON_FOCUS);
    lv_obj_add_event_cb(k->pic, heat_click_cb, LV_EVENT_CLICKED, k);
    k->img = lv_image_create(k->pic);
    ui_inert(k->img);
    lv_obj_add_flag(k->img, LV_OBJ_FLAG_HIDDEN);
    k->nopic = ui_label(k->pic, "", VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_center(k->nopic);
    k->prect = (lv_area_t){ 0, 0, k->box_w - 1, k->box_h - 1 };

    /* "Loading..." over the picture: a row of its own would move it */
    wait_init(&k->wait, s, k->pic);
    lv_obj_set_style_bg_color(k->wait.row, UI_C(PANEL), 0);
    lv_obj_set_style_bg_opa(k->wait.row, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(k->wait.row, VG_SPACE_SM, 0);
    lv_obj_align(k->wait.row, LV_ALIGN_BOTTOM_MID, 0, -VG_SPACE_LG);
    k->wait_at = k->pic;

    lv_obj_t *under = hbox(main);
    lv_obj_set_width(under, k->box_w);
    k->scale = hbox(under);
    ui_label(k->scale, "0", VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_t *ramp = lv_obj_create(k->scale);
    ui_plain(ramp);
    lv_obj_set_size(ramp, HEAT_RAMP_W, UI_PX(12));
    lv_obj_add_event_cb(ramp, legend_draw_cb, LV_EVENT_DRAW_POST, NULL);
    k->max_lbl = ui_label(k->scale, "", VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_add_flag(k->scale, LV_OBJ_FLAG_HIDDEN);
    k->note = ui_label(under, "", VG_FONT_SM_LV, UI_C(TEXT));
    lv_obj_set_flex_grow(k->note, 1);
    lv_label_set_long_mode(k->note, LV_LABEL_LONG_WRAP);
    heat_switch(k);
    k->timer = lv_timer_create(heat_poll_cb, POLL_MS, k);
    return k;
}

static void heat_close(void *st)
{
    heat_t *k = st;
    if (g_heat == k) g_heat = NULL;
    if (!k) return;
    wait_gone(&k->wait);
    if (k->timer) lv_timer_delete(k->timer);
    if (k->cal) ui_popup_close();
    if (AI() && AI()->pictures_drop) AI()->pictures_drop();
    free(k->grey);
    free(k->buf);
    free(k);
}

int ui_ai_heat_area(lv_area_t *out)
{
    if (!g_heat || !g_heat->pic) return -1;
    lv_area_t a;
    lv_obj_get_coords(g_heat->pic, &a);
    *out = (lv_area_t){ a.x1 + g_heat->prect.x1, a.y1 + g_heat->prect.y1, a.x1 + g_heat->prect.x2,
                        a.y1 + g_heat->prect.y2 };
    return 0;
}

/* ---- drawing ---- */

static void draw_line(lv_layer_t *layer, lv_point_t a, lv_point_t b, lv_color_t c, int w, lv_opa_t opa)
{
    lv_draw_line_dsc_t l;
    lv_draw_line_dsc_init(&l);
    l.color = c;
    l.width = w;
    l.opa = opa;
    l.round_start = l.round_end = 1;
    l.p1 = (lv_point_precise_t){ a.x, a.y };
    l.p2 = (lv_point_precise_t){ b.x, b.y };
    lv_draw_line(layer, &l);
}

static void draw_text(lv_layer_t *layer, lv_point_t p, const char *t, lv_color_t c)
{
    lv_draw_label_dsc_t ld;
    lv_draw_label_dsc_init(&ld);
    ld.color = c;
    ld.font = VG_FONT_SM_LV;
    ld.text = t;
    lv_point_t sz;
    lv_text_get_size(&sz, t, ld.font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_draw_rect_dsc_t bg;
    lv_draw_rect_dsc_init(&bg);
    bg.bg_color = lv_color_hex(VG_COLOR_CHIP);
    bg.bg_opa = LV_OPA_70;
    bg.radius = UI_PX(3);
    lv_area_t ba = { p.x - UI_PX(3), p.y - 1, p.x + sz.x + UI_PX(2), p.y + sz.y };
    lv_draw_rect(layer, &bg, &ba);
    lv_area_t a = { p.x, p.y, p.x + sz.x, p.y + sz.y };
    lv_draw_label(layer, &ld, &a);
}

/* ---- Activity -------------------------------------------------------------------------- */

/* The events counted: per hour or day as stacked bars by kind, people and
 * vehicles in all, per camera; and the line crossings by the hour of the
 * day they happened in, over the whole range (where any were). */

/* The chart's series: the kinds folded into five, every one in one of
 * them (as Event search's chips group them), so a bar is all its events. */
static const struct {
    const char *name;
    uint32_t    color;
    unsigned    types;
} SERIES[] = {
    { N_("Motion"), VG_COLOR_EV_MOTION, 1u << 1 },
    { N_("People"), VG_COLOR_EV_HUMAN, 1u << 2 | 1u << 3 },
    { N_("Vehicles"), VG_COLOR_EV_VEHICLE, 1u << 4 | 1u << 12 },
    { N_("Lines and fields"), VG_COLOR_EV_LINE, 1u << 5 | 1u << 6 },
    { N_("Other"), VG_COLOR_EV_OTHER, 1u << 7 | 1u << 8 | 1u << 9 | 1u << 10 | 1u << 11 | 1u << 13 | 1u << 14 },
};
#define N_SERIES (int)(sizeof SERIES / sizeof SERIES[0])

static const char *const STAT_RANGES = N_("Today, by hour\nLast 24 hours, by hour\nLast 7 days\nLast 30 days");

typedef struct {
    ui_set_t      *s;
    int            chans[UI_REC_CAMS], n_chans;
    lv_obj_t      *range_dd, *cam_dd, *tiles, *chart, *axis, *table, *note, *lines, *lines_note, *lines_axis, *wait_at;
    ui_ai_stats_t *st;
    int            ok;
    int            chart_w, chart_h;
    wait_t         wait;
} stats_t;

typedef struct {
    uint64_t      cams;
    long long     from, to;
    int           bucket;
    ui_ai_stats_t st;
} stats_job_t;

static void stats_show(stats_t *k);

/* Off the UI thread. */
static int stats_run(void *arg)
{
    stats_job_t *j = arg;
    return AI()->stats(j->cams, j->from, j->to, j->bucket, &j->st);
}

static void stats_done(void *page, void *arg, int rc)
{
    stats_t *k = page;
    stats_job_t *j = arg;
    if (!j) {
        lv_label_set_text(k->note, rc == -2 ? _("Stopped. Refresh to count again.") : _("The events cannot be counted here."));
        return;
    }
    k->ok = rc == 0;
    if (k->ok) memcpy(k->st, &j->st, sizeof *k->st);
    stats_show(k);
}

static int g_stat_range = 2, g_stat_cam;      /* last 7 days; every camera */

static unsigned series_sum(const unsigned *counts, unsigned types)
{
    unsigned n = 0;
    for (int t = 0; t < UI_BAK_EV_TYPES; ++t)
        if (types & (1u << t)) n += counts[t];
    return n;
}

static void chart_draw_cb(lv_event_t *e)
{
    stats_t *k = lv_event_get_user_data(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    if (!k->ok || !k->st->n_buckets) return;
    lv_area_t c;
    lv_obj_get_coords(k->chart, &c);
    int n = k->st->n_buckets;
    unsigned max = 1;
    for (int b = 0; b < n; ++b) {
        unsigned s = 0;
        for (int i = 0; i < N_SERIES; ++i) s += series_sum(k->st->by_bucket[b], SERIES[i].types);
        if (s > max) max = s;
    }
    int top = c.y1 + UI_PX(20), bottom = c.y2 - 1, h = bottom - top;
    int slot = lv_area_get_width(&c) / n, bw = slot * 7 / 10 > 2 ? slot * 7 / 10 : 2;
    lv_color_t grid = lv_color_hex(VG_COLOR_LINE);
    for (int g = 0; g <= 4; ++g) {
        int y = bottom - h * g / 4;
        draw_line(layer, (lv_point_t){ c.x1, y }, (lv_point_t){ c.x2, y }, grid, 1, LV_OPA_COVER);
    }
    char t[32];
    snprintf(t, sizeof t, "%u", max);
    draw_text(layer, (lv_point_t){ c.x1 + UI_PX(2), c.y1 }, t, lv_color_hex(VG_COLOR_TEXT2));
    for (int b = 0; b < n; ++b) {
        int x = c.x1 + b * slot + (slot - bw) / 2, y = bottom;
        for (int i = 0; i < N_SERIES; ++i) {
            unsigned v = series_sum(k->st->by_bucket[b], SERIES[i].types);
            if (!v) continue;
            int hh = (int)((long)v * h / max);
            if (hh < 1) hh = 1;
            lv_draw_rect_dsc_t r;
            lv_draw_rect_dsc_init(&r);
            r.bg_color = lv_color_hex(SERIES[i].color);
            lv_area_t a = { x, y - hh + 1, x + bw - 1, y };
            lv_draw_rect(layer, &r, &a);
            y -= hh;
        }
    }
}

/* Line crossings by the hour of the day: 24 bars. */
static void lines_draw_cb(lv_event_t *e)
{
    stats_t *k = lv_event_get_user_data(e);
    if (!k->ok || !k->st->total[5]) return;
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t c;
    lv_obj_get_coords(k->lines, &c);
    unsigned max = 1;
    for (int h = 0; h < 24; ++h)
        if (k->st->by_hod[h][5] > max) max = k->st->by_hod[h][5];
    int top = c.y1 + UI_PX(16), bottom = c.y2 - 1, hh = bottom - top;
    int slot = lv_area_get_width(&c) / 24, bw = slot * 7 / 10 > 2 ? slot * 7 / 10 : 2;
    draw_line(layer, (lv_point_t){ c.x1, bottom }, (lv_point_t){ c.x2, bottom }, lv_color_hex(VG_COLOR_LINE), 1,
              LV_OPA_COVER);
    char t[32];
    snprintf(t, sizeof t, "%u", max);
    draw_text(layer, (lv_point_t){ c.x1 + UI_PX(2), c.y1 }, t, lv_color_hex(VG_COLOR_TEXT2));
    for (int h = 0; h < 24; ++h) {
        unsigned v = k->st->by_hod[h][5];
        if (!v) continue;
        int bh = (int)((long)v * hh / max);
        if (bh < 1) bh = 1;
        lv_draw_rect_dsc_t r;
        lv_draw_rect_dsc_init(&r);
        r.bg_color = lv_color_hex(VG_COLOR_EV_LINE);
        int x = c.x1 + h * slot + (slot - bw) / 2;
        lv_area_t a = { x, bottom - bh + 1, x + bw - 1, bottom };
        lv_draw_rect(layer, &r, &a);
    }
}

static lv_obj_t *tile(lv_obj_t *parent, const char *label, unsigned v, uint32_t color)
{
    lv_obj_t *t = lv_obj_create(parent);
    lv_obj_add_style(t, &ui_st_panel, 0);
    lv_obj_set_size(t, UI_PX(200), UI_PX(72));
    lv_obj_set_style_pad_all(t, VG_SPACE_SM, 0);
    lv_obj_remove_flag(t, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *n = ui_label(t, "", VG_FONT_XL_LV, lv_color_hex(color));
    lv_label_set_text_fmt(n, "%u", v);
    ui_tnum(n);
    lv_obj_t *l = ui_label(t, label, VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_align(l, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    return t;
}

static void stats_build(stats_t *k)
{
    g_stat_range = (int)lv_dropdown_get_selected(k->range_dd);
    g_stat_cam = ui_chan_pick_get(k->cam_dd);
    time_t now = now_s();
    long long day = midnight(now), from, to = (long long)now + 1;
    int bucket = 3600;
    switch (g_stat_range) {
    case 0: from = day; to = day + 86400; break;
    case 1: from = now - 23 * 3600; break;
    case 2: from = day - 6 * 86400LL; to = day + 86400; bucket = 86400; break;
    default: from = day - 29 * 86400LL; to = day + 86400; bucket = 86400; break;
    }
    uint64_t cams = g_stat_cam > 0 && g_stat_cam <= k->n_chans ? 1ull << k->chans[g_stat_cam - 1] : 0;
    stats_job_t *j = AI()->stats ? malloc(sizeof *j) : NULL;
    if (!j) {
        k->ok = 0;
        stats_show(k);
        return;
    }
    *j = (stats_job_t){ cams, from, to, bucket, { 0 } };
    lv_label_set_text(k->note, "");
    wait_start(&k->wait, k->s, k->wait_at, stats_run, j, free, stats_done, k);
}

static void stats_show(stats_t *k)
{
    lv_obj_clean(k->tiles);
    lv_obj_clean(k->axis);
    lv_obj_clean(k->table);
    if (!k->ok) {
        lv_label_set_text(k->note, _("The events cannot be counted here."));
        lv_obj_invalidate(k->chart);
        return;
    }
    const ui_ai_stats_t *st = k->st;
    lv_label_set_text(k->note, "");
    tile(k->tiles, _("Events"), st->events, VG_COLOR_TEXT);
    tile(k->tiles, _("People"), st->total[2] + st->total[3], VG_COLOR_EV_HUMAN);
    tile(k->tiles, _("Vehicles"), st->total[4], VG_COLOR_EV_VEHICLE);
    tile(k->tiles, _("Motion"), st->total[1], VG_COLOR_EV_MOTION);
    /* Under the bars: hours every third, days every one (every fifth past 10). */
    int n = st->n_buckets, every = st->bucket_s == 3600 ? 3 : n > 10 ? 5 : 1;
    int slot = n ? k->chart_w / n : k->chart_w;
    for (int b = 0; b < n; b += every) {
        time_t t = (time_t)st->start[b];
        struct tm tm;
        localtime_r(&t, &tm);
        char s[16];
        if (st->bucket_s == 3600) ui_format_hour(tm.tm_hour, s, sizeof s);
        else ui_format_day(&tm, s, sizeof s);
        lv_obj_t *l = ui_label(k->axis, s, VG_FONT_SM_LV, UI_C(TEXT2));
        lv_obj_set_pos(l, b * slot, 0);
    }
    lv_obj_invalidate(k->chart);
    /* Per camera. */
    lv_obj_t *hr = hbox(k->table);
    static const char *const COLS[] = { N_("Camera"), N_("Motion"), N_("People"), N_("Vehicles"), N_("Lines and fields"), N_("Other"), N_("All") };
    /* At 100 %; as wide as the chart is, in the same proportion. */
    static const int W100[] = { 220, 90, 90, 90, 140, 80, 80 };
    int W[7];
    for (int c = 0; c < 7; ++c) {
        W[c] = W100[c] * k->chart_w / CHART_W100;
        lv_obj_t *l = ui_label(hr, _(COLS[c]), VG_FONT_SM_LV, UI_C(TEXT2));
        lv_obj_set_width(l, W[c]);
    }
    int rows = 0;
    for (int cam = 1; cam <= UI_AI_CAMS; ++cam) {
        unsigned all = 0;
        for (int t = 1; t < UI_BAK_EV_TYPES; ++t) all += st->by_cam[cam][t];
        if (!all) continue;
        lv_obj_t *r = hbox(k->table);
        char t[48];
        ui_chan_ref(cam - 1, t, sizeof t);
        lv_obj_t *l = ui_label(r, t, VG_FONT_MD_LV, UI_C(TEXT));
        lv_obj_set_width(l, W[0]);
        for (int i = 0; i < N_SERIES; ++i) {
            l = ui_label(r, "", VG_FONT_MD_LV, UI_C(TEXT));
            lv_label_set_text_fmt(l, "%u", series_sum(st->by_cam[cam], SERIES[i].types));
            lv_obj_set_width(l, W[i + 1]);
        }
        l = ui_label(r, "", VG_FONT_MD_LV, UI_C(TEXT));
        lv_label_set_text_fmt(l, "%u", all);
        ++rows;
    }
    if (!rows) ui_label(k->table, _("No events in that time."), VG_FONT_MD_LV, UI_C(TEXT2));
    /* Line crossings by the hour of the day. */
    lv_obj_clean(k->lines_axis);
    if (st->total[5]) {
        lv_label_set_text_fmt(k->lines_note, ui_tn(st->total[5], "%u line crossing in that time, by the hour of the day", "%u line crossings in that time, by the hour of the day"), st->total[5]);
        lv_obj_remove_flag(k->lines, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(k->lines_axis, LV_OBJ_FLAG_HIDDEN);
        int ls = k->chart_w / 24;
        for (int h = 0; h < 24; h += 3) {
            char t[16];
            ui_format_hour(h, t, sizeof t);
            lv_obj_set_pos(ui_label(k->lines_axis, t, VG_FONT_SM_LV, UI_C(TEXT2)), h * ls, 0);
        }
    } else {
        lv_label_set_text(k->lines_note, _("No line crossings in this time."));
        lv_obj_add_flag(k->lines, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(k->lines_axis, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_invalidate(k->lines);
}

static void stats_cb(lv_event_t *e) { stats_build(lv_event_get_user_data(e)); }

static void *stats_open(ui_set_t *s, lv_obj_t *pane)
{
    ui_set_hide_actions(s);
    if (!AI() || !AI()->stats) {
        ui_set_note(pane, _("This vigild cannot count events."), UI_C(TEXT2));
        return NULL;
    }
    stats_t *k = calloc(1, sizeof *k);
    if (!k || !(k->st = malloc(sizeof *k->st))) {
        free(k);
        return NULL;
    }
    k->s = s;
    k->n_chans = cameras(k->chans, UI_REC_CAMS);
    lv_obj_t *top = hbox(pane);
    k->range_dd = ui_set_dropdown(s, top, _(STAT_RANGES), g_stat_range, 240);
    ui_label(top, _("  Camera"), VG_FONT_MD_LV, UI_C(TEXT));
    if (g_stat_cam > k->n_chans) g_stat_cam = 0;
    /* every camera, an analog input too (its video loss, the recorder's own detections) */
    k->cam_dd = ui_chan_pick(top, ui_set_group(s), _("All"), k->chans, k->n_chans, g_stat_cam);
    lv_obj_add_event_cb(k->range_dd, stats_cb, LV_EVENT_VALUE_CHANGED, k);
    lv_obj_add_event_cb(k->cam_dd, stats_cb, LV_EVENT_VALUE_CHANGED, k);
    lv_obj_t *rf = ui_set_button(s, top, LV_SYMBOL_REFRESH, _("Refresh"));
    lv_obj_add_event_cb(rf, stats_cb, LV_EVENT_CLICKED, k);
    int more = ui_chan_pick_fit(k->cam_dd);     /* the cameras' further rows */
    k->wait_at = pane;
    wait_init(&k->wait, s, pane);       /* "Loading..." under the choices while it counts */
    k->tiles = hbox(pane);
    lv_obj_set_style_pad_column(k->tiles, VG_SPACE_MD, 0);
    lv_obj_t *legend = hbox(pane);
    for (int i = 0; i < N_SERIES; ++i) {
        lv_obj_t *sq = lv_obj_create(legend);
        ui_plain(sq);
        lv_obj_set_size(sq, UI_PX(12), UI_PX(12));
        lv_obj_set_style_bg_color(sq, lv_color_hex(SERIES[i].color), 0);
        lv_obj_set_style_bg_opa(sq, LV_OPA_COVER, 0);
        lv_obj_t *l = ui_label(legend, _(SERIES[i].name), VG_FONT_SM_LV, UI_C(TEXT2));
        lv_obj_set_style_pad_right(l, VG_SPACE_MD, 0);
    }
    int sw = lv_display_get_horizontal_resolution(NULL), sh = lv_display_get_vertical_resolution(NULL);
    k->chart_w = sw - NAV_W - 2 * VG_SPACE_XL - CHART_ROOM;
    k->chart_h = sh - CHART_REST - more;
    k->chart = lv_obj_create(pane);
    ui_plain(k->chart);
    lv_obj_set_size(k->chart, k->chart_w, k->chart_h);
    lv_obj_add_event_cb(k->chart, chart_draw_cb, LV_EVENT_DRAW_POST, k);
    k->axis = lv_obj_create(pane);
    ui_plain(k->axis);
    lv_obj_set_size(k->axis, k->chart_w + UI_PX(40), UI_PX(20));
    lv_obj_set_style_pad_top(k->axis, 0, 0);
    k->note = ui_label(pane, "", VG_FONT_SM_LV, UI_C(TEXT2));
    k->table = vbox(pane);
    lv_obj_set_style_pad_row(k->table, UI_PX(4), 0);
    ui_label(pane, _("Line crossings by the hour of the day"), VG_FONT_MD_LV, UI_C(TEXT));
    k->lines_note = ui_label(pane, "", VG_FONT_SM_LV, UI_C(TEXT2));
    k->lines = lv_obj_create(pane);
    ui_plain(k->lines);
    lv_obj_set_size(k->lines, k->chart_w, UI_PX(90));
    lv_obj_add_event_cb(k->lines, lines_draw_cb, LV_EVENT_DRAW_POST, k);
    k->lines_axis = lv_obj_create(pane);
    ui_plain(k->lines_axis);
    lv_obj_set_size(k->lines_axis, k->chart_w + UI_PX(40), UI_PX(20));
    stats_build(k);
    return k;
}

static void stats_close(void *st)
{
    stats_t *k = st;
    if (!k) return;
    wait_gone(&k->wait);
    free(k->st);
    free(k);
}

/* ---- Lost things ------------------------------------------------------------------------- */

/* When did a thing go (docs/recording.md "Lost things"): one camera's
 * recording, a picture of it to find a moment the thing is there (a still
 * decoded on the side: no player), a box drawn round it, then the search
 * in vigild, its changes surest first with the pictures before and after;
 * a click plays from just before. The slider under the picture is the
 * day: green where it was recorded, the day's events over it, the changes
 * found in orange. */
/* The picture takes what the page has, 16:9: its width less the column of
 * the search and its changes, its height less the cameras' rows over it
 * (36 of them wrap: measured) and the day and the steps under it. */
#define LO_COL_W   UI_PX(290)
#define LO_BAR_H   UI_PX(36)           /* the hours' labels over the day's track */
#define LO_LBL_H   UI_PX(14)
#define LO_TW      ((LO_COL_W - UI_PX(26)) / 2)     /* a change's pictures, side by side */
#define LO_TH      (LO_TW * 9 / 16)
#define LO_SPANS   512
#define LO_EVENTS  400
#define LO_ASK_MS  250                  /* a picture asked this long after the last step */
#define LO_LEAD_S  3                    /* a change played from this long before it */
#define LO_MIN     0.02f                /* a box narrower or lower than this, of the picture: a slip */

static struct {
    int       init, ch;
    int       way, len;                 /* what to search: LO_WAY's, LO_LEN's */
    long long t;                        /* the moment shown, Unix s */
} g_lq;

/* What to search: which way from the picture drawn on, and how long (each
 * way, for Around). */
enum { LO_AFTER, LO_BEFORE, LO_AROUND };
static const char *const LO_WAY = N_("After\nBefore\nAround");
static const char *const LO_LEN = N_("1 hour\n3 hours\n6 hours\n12 hours\n24 hours\n3 days\n7 days\n30 days");
static const int LO_LEN_H[] = { 1, 3, 6, 12, 24, 72, 168, 720 };
#define LO_LEN_DEF 2

/* The stretch chosen, [from, to): at most 31 days, nothing after now. */
static void lo_range(long long *from, long long *to)
{
    long long len = LO_LEN_H[g_lq.len] * 3600LL, now = now_s();
    *from = g_lq.way == LO_AFTER ? g_lq.t : g_lq.t - len;
    /* to the picture itself and a little more: what is there at its end */
    *to = g_lq.way == LO_BEFORE ? g_lq.t + 120 : g_lq.t + len;
    if (*to > now) *to = now;
    if (*from < 0) *from = 0;
    if (*to - *from > 31LL * 86400) *from = *to - 31LL * 86400;
}

typedef struct {
    ui_set_t      *s;
    int            chans[UI_REC_CAMS], n_chans;
    long long      day0;                /* the slider's day: local midnight */
    int            pw, ph;              /* the picture's room */
    lv_obj_t      *cam_dd, *day_lbl, *pic, *img, *note, *bar, *time_lbl, *status, *way, *len, *go, *stop, *list;
    lv_image_dsc_t dsc;
    lv_area_t      prect;               /* the picture inside `pic` */
    int            have_pic, frame_id, frame_wait;
    uint32_t       ask_at;              /* lv_tick: ask for the picture then (0: asked) */
    int            has_box, dragging;
    float          x0, y0, x1, y1;      /* the box, fractions of the picture */
    int            bar_drag;
    /* the day: recorded spans and events, asked on the jobs' worker */
    int            job;
    long long      sp[2 * LO_SPANS];
    int            n_sp;
    ui_ai_event_t *ev;
    int            n_ev;
    /* the search */
    ui_lost_t      l;
    int            built_n, built_state;
    ui_thumb_t        th[UI_LOST_MAX][2];
    lv_timer_t    *timer;
} lo_t;

static lo_t *g_lo;

typedef struct {
    int            cam;
    long long      from, to;
    long long      sp[2 * LO_SPANS];
    int            n_sp;
    ui_ai_event_t *ev;
    int            n_ev;
} lo_job_t;

static int lo_load_run(void *arg)
{
    lo_job_t *j = arg;
    j->n_sp = AI()->spans ? AI()->spans(j->cam, j->from, j->to, j->sp, LO_SPANS) : -1;
    j->n_ev = AI()->search ? AI()->search(1ull << (j->cam - 1), 0, j->from, j->to, j->ev, LO_EVENTS) : -1;
    if (j->n_ev > LO_EVENTS) j->n_ev = LO_EVENTS;
    return 0;
}

static void lo_load_drop(void *arg)
{
    lo_job_t *j = arg;
    free(j->ev);
    free(j);
}

static void lo_load(lo_t *k)
{
    if (k->job > 0 && AI()->job_cancel) AI()->job_cancel(k->job);
    k->job = 0;
    k->n_sp = k->n_ev = 0;
    lo_job_t *j = calloc(1, sizeof *j);
    if (!j || !(j->ev = calloc(LO_EVENTS, sizeof *j->ev))) {
        free(j);
        return;
    }
    j->cam = g_lq.ch + 1;
    j->from = k->day0;
    j->to = midnight((time_t)(k->day0 + 36 * 3600));
    if (AI()->job_start) k->job = AI()->job_start(lo_load_run, j, lo_load_drop);
    if (k->job <= 0) {                  /* no worker: in place */
        k->job = 0;
        lo_load_run(j);
        memcpy(k->sp, j->sp, sizeof k->sp);
        k->n_sp = j->n_sp > 0 ? j->n_sp : 0;
        memcpy(k->ev, j->ev, sizeof *j->ev * (size_t)(j->n_ev > 0 ? j->n_ev : 0));
        k->n_ev = j->n_ev > 0 ? j->n_ev : 0;
        lo_load_drop(j);
    } else {
        lv_obj_set_user_data(k->bar, j);  /* the job's, read when it is done */
    }
    lv_obj_invalidate(k->bar);
}

static void lo_time_text(lo_t *k)
{
    char b[48], d[16];
    ui_time_clock(g_lq.t, 1, b, sizeof b);
    lv_label_set_text(k->time_lbl, b);
    time_t t = (time_t)k->day0;
    struct tm tm;
    localtime_r(&t, &tm);
    ui_format_date(&tm, d, sizeof d);
    lv_label_set_text_fmt(k->day_lbl, "%s %s", _(ui_week_day_names[(tm.tm_wday + 6) % 7]), d);
}

/* The moment shown: `t`, its day the slider's; the picture asked for a
 * moment later (a step after a step asks once). */
static void lo_set_time(lo_t *k, long long t)
{
    long long now = now_s();
    if (t > now) t = now;
    if (t < 0) t = 0;
    g_lq.t = t;
    long long d0 = midnight((time_t)t);
    if (d0 != k->day0) {
        k->day0 = d0;
        lo_load(k);
    }
    lo_time_text(k);
    k->ask_at = lv_tick_get() + LO_ASK_MS;
    if (!k->ask_at) k->ask_at = 1;
    lv_obj_invalidate(k->bar);
}

static void lo_step_cb(lv_event_t *e)
{
    lo_t *k = g_lo;
    if (!k) return;
    lo_set_time(k, g_lq.t + (long long)(intptr_t)lv_event_get_user_data(e));
}

static void lo_day_cb(lv_event_t *e)
{
    lo_t *k = g_lo;
    if (!k) return;
    int d = (int)(intptr_t)lv_event_get_user_data(e);
    time_t t = (time_t)k->day0;
    struct tm tm;
    localtime_r(&t, &tm);
    tm.tm_mday += d;
    tm.tm_isdst = -1;
    long long nd = (long long)mktime(&tm);
    lo_set_time(k, nd + (g_lq.t - k->day0));
}

static void lo_cam_cb(lv_event_t *e)
{
    lo_t *k = g_lo;
    if (!k) return;
    (void)e;
    int sel = ui_chan_pick_get(k->cam_dd);
    if (sel < 0 || sel >= k->n_chans) return;
    g_lq.ch = k->chans[sel];
    k->has_box = 0;                     /* drawn on the other camera's picture */
    lo_load(k);
    lo_set_time(k, g_lq.t);
    lv_obj_invalidate(k->pic);
}

/* ---- the picture and the box ---- */

static void lo_frac(lo_t *k, lv_point_t p, float *x, float *y)
{
    lv_area_t a;
    lv_obj_get_coords(k->pic, &a);
    int w = lv_area_get_width(&k->prect), h = lv_area_get_height(&k->prect);
    float fx = (float)(p.x - a.x1 - k->prect.x1) / (w > 0 ? w : 1), fy = (float)(p.y - a.y1 - k->prect.y1) / (h > 0 ? h : 1);
    *x = fx < 0 ? 0 : fx > 1 ? 1 : fx;
    *y = fy < 0 ? 0 : fy > 1 ? 1 : fy;
}

static void lo_pic_draw_cb(lv_event_t *e)
{
    lo_t *k = g_lo;
    if (!k || (!k->has_box && !k->dragging)) return;
    lv_area_t a;
    lv_obj_get_coords(k->pic, &a);
    int w = lv_area_get_width(&k->prect), h = lv_area_get_height(&k->prect);
    float x0 = k->x0 < k->x1 ? k->x0 : k->x1, x1 = k->x0 < k->x1 ? k->x1 : k->x0;
    float y0 = k->y0 < k->y1 ? k->y0 : k->y1, y1 = k->y0 < k->y1 ? k->y1 : k->y0;
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.bg_opa = LV_OPA_TRANSP;
    d.border_color = UI_C(WARN);
    d.border_width = UI_PX(3) > 2 ? UI_PX(3) : 2;
    d.border_opa = LV_OPA_COVER;
    lv_area_t b = { a.x1 + k->prect.x1 + (int32_t)(x0 * w), a.y1 + k->prect.y1 + (int32_t)(y0 * h),
                    a.x1 + k->prect.x1 + (int32_t)(x1 * w), a.y1 + k->prect.y1 + (int32_t)(y1 * h) };
    lv_draw_rect(lv_event_get_layer(e), &d, &b);
}

static void lo_go_sync(lo_t *k);

static void lo_pic_press_cb(lv_event_t *e)
{
    lo_t *k = g_lo;
    lv_indev_t *in = lv_indev_active();
    if (!k || !in) return;
    lv_point_t p;
    lv_indev_get_point(in, &p);
    lv_event_code_t c = lv_event_get_code(e);
    if (c == LV_EVENT_PRESSED) {
        lo_frac(k, p, &k->x0, &k->y0);
        k->x1 = k->x0;
        k->y1 = k->y0;
        k->dragging = 1;
        k->has_box = 0;
    } else if (k->dragging) {
        lo_frac(k, p, &k->x1, &k->y1);
        if (c != LV_EVENT_PRESSING) {
            k->dragging = 0;
            float bw = k->x1 > k->x0 ? k->x1 - k->x0 : k->x0 - k->x1, bh = k->y1 > k->y0 ? k->y1 - k->y0 : k->y0 - k->y1;
            k->has_box = bw >= LO_MIN && bh >= LO_MIN;
            if (!k->has_box) ui_toast(UI_TOAST_WARN, _("Drag a box round the thing on the picture"));
            lo_go_sync(k);
        }
    }
    lv_obj_invalidate(k->pic);
}

static void lo_frame_poll(lo_t *k)
{
    if (!AI()->frame_ask) return;
    if (k->ask_at && (int32_t)(lv_tick_get() - k->ask_at) >= 0) {
        k->ask_at = 0;
        k->frame_id = AI()->frame_ask(g_lq.ch + 1, g_lq.t, k->pw, k->ph);
        k->frame_wait = 1;
        lv_label_set_text(k->note, _("Getting the picture..."));
        lv_obj_remove_flag(k->note, LV_OBJ_FLAG_HIDDEN);
    }
    if (!k->frame_wait) return;
    ui_pic_t p;
    char why[96] = "";
    int rc = AI()->frame_get(k->frame_id, &p, why, sizeof why);
    if (rc == 0) return;
    k->frame_wait = 0;
    if (rc < 0) {
        char b[160];
        snprintf(b, sizeof b, _("No picture at this moment: %s"), why[0] ? ui_tm(why) : _("nothing recorded"));
        lv_label_set_text(k->note, b);
        lv_obj_remove_flag(k->note, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(k->img, LV_OBJ_FLAG_HIDDEN);
        k->have_pic = 0;
        lo_go_sync(k);
        return;
    }
    pic_dsc(&k->dsc, &p);
    lv_image_set_src(k->img, &k->dsc);
    /* as large as the room, its shape kept: a small sub-stream's too */
    int dw = k->pw, dh = p.w > 0 ? (int)((long long)k->pw * p.h / p.w) : k->ph;
    if (dh > k->ph) {
        dh = k->ph;
        dw = p.h > 0 ? (int)((long long)k->ph * p.w / p.h) : k->pw;
    }
    int x0 = (k->pw - dw) / 2, y0 = (k->ph - dh) / 2;
    lv_obj_set_pos(k->img, x0, y0);
    lv_obj_set_size(k->img, dw, dh);
    lv_image_set_inner_align(k->img, LV_IMAGE_ALIGN_STRETCH);
    lv_obj_remove_flag(k->img, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(k->note, LV_OBJ_FLAG_HIDDEN);
    k->prect = (lv_area_t){ x0, y0, x0 + dw - 1, y0 + dh - 1 };
    k->have_pic = 1;
    lo_go_sync(k);
    lv_obj_invalidate(k->pic);
}

/* ---- the slider: the day ---- */

static int lo_x_of(lv_area_t *a, long long day0, long long t)
{
    long long w = lv_area_get_width(a) - 1;
    long long d = t - day0;
    if (d < 0) d = 0;
    if (d > 86400) d = 86400;
    return a->x1 + (int)(d * w / 86400);
}

static void lo_rect(lv_layer_t *layer, int x1, int y1, int x2, int y2, lv_color_t c)
{
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.bg_color = c;
    d.bg_opa = LV_OPA_COVER;
    lv_area_t r = { x1, y1, x2 < x1 ? x1 : x2, y2 };
    lv_draw_rect(layer, &d, &r);
}

static void lo_bar_draw_cb(lv_event_t *e)
{
    lo_t *k = g_lo;
    if (!k) return;
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t a;
    lv_obj_get_coords(k->bar, &a);
    int ty = a.y1 + LO_LBL_H + UI_PX(2), by = a.y2 - UI_PX(2);
    lo_rect(layer, a.x1, ty, a.x2, by, UI_C(CHIP));
    long long d1 = k->day0 + 86400;
    for (int i = 0; i < k->n_sp; ++i) {
        long long f = k->sp[2 * i], t = k->sp[2 * i + 1];
        if (t <= k->day0 || f >= d1) continue;
        lo_rect(layer, lo_x_of(&a, k->day0, f), ty, lo_x_of(&a, k->day0, t), by, UI_C(REC));
    }
    for (int i = 0; i < k->n_ev; ++i) {
        const ui_ai_event_t *ev = &k->ev[i];
        if (ev->time < k->day0 || ev->time >= d1) continue;
        int x = lo_x_of(&a, k->day0, ev->time);
        lo_rect(layer, x, ty, x, ty + (by - ty) / 3, lv_color_hex(ui_ai_type_color(ev->type)));
    }
    if (k->l.ch == g_lq.ch)
        for (int i = 0; i < k->l.n; ++i) {
            long long t = k->l.c[i].after_ms / 1000;
            if (t < k->day0 || t >= d1) continue;
            int x = lo_x_of(&a, k->day0, t);
            lo_rect(layer, x - 1, ty, x + 1, by, UI_C(WARN));
        }
    /* what would be searched: a line under the day's track */
    long long f, t;
    lo_range(&f, &t);
    if (t > k->day0 && f < d1)
        lo_rect(layer, lo_x_of(&a, k->day0, f), by - UI_PX(4), lo_x_of(&a, k->day0, t), by, UI_C(ACCENT));
    /* the hours, labelled every three */
    lv_draw_label_dsc_t ld;
    lv_draw_label_dsc_init(&ld);
    ld.color = UI_C(TEXT2);
    ld.font = VG_FONT_SM_LV;
    for (int h = 0; h < 24; h += 3) {
        int x = lo_x_of(&a, k->day0, k->day0 + h * 3600);
        if (h) lo_rect(layer, x, ty, x, ty + UI_PX(4), UI_C(TEXT2));
        char b[16];
        ui_format_hour(h, b, sizeof b);
        ld.text = b;
        ld.text_local = 1;
        lv_area_t la = { x + UI_PX(2), a.y1, x + UI_PX(60), a.y1 + LO_LBL_H };
        lv_draw_label(layer, &ld, &la);
    }
    int x = lo_x_of(&a, k->day0, g_lq.t);
    lo_rect(layer, x - 1, ty - UI_PX(2), x + 1, a.y2, UI_C(ACCENT));
}

static void lo_bar_press_cb(lv_event_t *e)
{
    lo_t *k = g_lo;
    lv_indev_t *in = lv_indev_active();
    if (!k || !in) return;
    lv_point_t p;
    lv_indev_get_point(in, &p);
    lv_area_t a;
    lv_obj_get_coords(k->bar, &a);
    long long w = lv_area_get_width(&a) - 1, d = p.x - a.x1;
    if (d < 0) d = 0;
    if (d > w) d = w;
    lo_set_time(k, k->day0 + (w > 0 ? d * 86399 / w : 0));
}

static void lo_bar_key_cb(lv_event_t *e)
{
    lo_t *k = g_lo;
    if (!k) return;
    uint32_t key = lv_event_get_key(e);
    if (key == LV_KEY_LEFT) lo_set_time(k, g_lq.t - 60);
    else if (key == LV_KEY_RIGHT) lo_set_time(k, g_lq.t + 60);
}

/* ---- the search and its changes ---- */

static void lo_go_sync(lo_t *k)
{
    int running = k->l.state == UI_LOST_RUNNING;
    if (k->has_box && k->have_pic) lv_obj_remove_state(k->go, LV_STATE_DISABLED);
    else lv_obj_add_state(k->go, LV_STATE_DISABLED);
    /* one place for the two: Search, or Stop while it runs */
    if (running) {
        lv_obj_add_flag(k->go, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(k->stop, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_flag(k->go, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(k->stop, LV_OBJ_FLAG_HIDDEN);
    }
}

static void lo_go_cb(lv_event_t *e)
{
    (void)e;
    lo_t *k = g_lo;
    if (!k || !k->has_box) return;
    long long at = g_lq.t, from, to;
    lo_range(&from, &to);
    if (to <= from + 60) {
        ui_toast(UI_TOAST_WARN, _("Nothing to search after this moment yet"));
        return;
    }
    ui_ai_area_t b = { k->x0 < k->x1 ? k->x0 : k->x1, k->y0 < k->y1 ? k->y0 : k->y1,
                       k->x0 < k->x1 ? k->x1 - k->x0 : k->x0 - k->x1, k->y0 < k->y1 ? k->y1 - k->y0 : k->y0 - k->y1 };
    char err[160] = "";
    if (AI()->lost_start(g_lq.ch + 1, &b, at, from, to, err, sizeof err) < 0) {
        ui_toast(UI_TOAST_BAD, _("Lost things: %s"), ui_tm(err));
        return;
    }
    k->built_n = k->built_state = -1;
    AI()->lost_status(&k->l);
    lo_go_sync(k);
}

static void lo_what_cb(lv_event_t *e)
{
    (void)e;
    lo_t *k = g_lo;
    if (!k) return;
    g_lq.way = (int)lv_dropdown_get_selected(k->way);
    g_lq.len = (int)lv_dropdown_get_selected(k->len);
    lv_obj_invalidate(k->bar);
}

static void lo_stop_cb(lv_event_t *e)
{
    (void)e;
    if (AI()->lost_cancel) AI()->lost_cancel();
}

static void lo_play_cb(lv_event_t *e)
{
    lo_t *k = g_lo;
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (!k || i < 0 || i >= k->l.n) return;
    if (!AI()->play) {
        ui_not_yet(_("Playback"));
        return;
    }
    AI()->play(k->l.ch, k->l.c[i].before_ms / 1000 - LO_LEAD_S);
}

static void lo_show_cb(lv_event_t *e)
{
    lo_t *k = g_lo;
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (!k || i < 0 || i >= k->l.n) return;
    if (k->l.ch != g_lq.ch) {
        g_lq.ch = k->l.ch;
        for (int c = 0; c < k->n_chans; ++c)
            if (k->chans[c] == g_lq.ch) ui_chan_pick_set(k->cam_dd, c);
        lo_load(k);
    }
    lo_set_time(k, k->l.c[i].after_ms / 1000);
}

static const char *lo_kind(int kind)
{
    return kind == UI_LOST_GONE ? _("Gone") : kind == UI_LOST_BACK ? _("Returned") : _("Day/night");
}

static void lo_rows(lo_t *k)
{
    if (AI()->pictures_drop) AI()->pictures_drop();
    lv_obj_clean(k->list);
    memset(k->th, 0, sizeof k->th);
    for (int i = 0; i < k->l.n; ++i) {
        lv_obj_t *r = lv_obj_create(k->list);
        ui_plain(r);
        lv_obj_add_style(r, &ui_st_panel, 0);
        lv_obj_set_style_pad_all(r, VG_SPACE_XS, 0);
        lv_obj_set_style_pad_row(r, VG_SPACE_XS, 0);
        lv_obj_set_size(r, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_layout(r, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(r, LV_FLEX_FLOW_COLUMN);
        char when[48], cap[120];
        when_text(k->l.c[i].after_ms / 1000, when, sizeof when);
        snprintf(cap, sizeof cap, "%s  %s", lo_kind(k->l.c[i].kind), when);
        ui_label(r, cap, VG_FONT_SM_LV, UI_C(TEXT));
        if (k->l.c[i].gap || k->l.c[i].night)
            ui_label(r, k->l.c[i].gap ? _("In a gap of the recording") : _("At night"), VG_FONT_SM_LV, UI_C(TEXT2));
        lv_obj_t *pics = hbox(r);
        lv_obj_set_style_pad_column(pics, VG_SPACE_XS, 0);
        char key[64];
        snprintf(key, sizeof key, "rec:%d:%lld:%s", k->l.ch + 1, k->l.c[i].before_ms / 1000, k->l.box);
        ui_thumb_make(&k->th[i][0], pics, LO_TW, LO_TH, key, &ui_icon_nav_image, VG_COLOR_TEXT2);
        snprintf(key, sizeof key, "rec:%d:%lld:%s", k->l.ch + 1, k->l.c[i].after_ms / 1000, k->l.box);
        ui_thumb_make(&k->th[i][1], pics, LO_TW, LO_TH, key, &ui_icon_nav_image, VG_COLOR_TEXT2);
        lv_obj_t *br = hbox(r);
        lv_obj_t *pl = ui_set_button(k->s, br, LV_SYMBOL_PLAY, _("Play"));
        lv_obj_add_event_cb(pl, lo_play_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_t *sh = ui_set_button(k->s, br, NULL, _("Show"));
        lv_obj_add_event_cb(sh, lo_show_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    }
}

static void lo_status_poll(lo_t *k)
{
    if (!AI()->lost_status) return;
    AI()->lost_status(&k->l);
    const ui_lost_t *l = &k->l;
    if (l->state == UI_LOST_IDLE) return;
    char b[200], cam[48];
    ui_chan_ref(l->ch, cam, sizeof cam);
    int pct = l->total ? l->done * 100 / l->total : 0;
    switch (l->state) {
    case UI_LOST_RUNNING:
        if (!strcmp(l->phase, "refine"))
            snprintf(b, sizeof b, ui_tn(l->n, "%s: looking closer at %d change...", "%s: looking closer at %d changes..."), cam, l->n);
        else if (!strcmp(l->phase, "scan")) snprintf(b, sizeof b, _("%s: searching... %d%%"), cam, pct);
        else snprintf(b, sizeof b, _("%s: reading the picture drawn on..."), cam);
        break;
    case UI_LOST_DONE:
        if (l->n) snprintf(b, sizeof b, ui_tn(l->n, "%s: %d change found, surest first.", "%s: %d changes found, surest first."), cam, l->n);
        else snprintf(b, sizeof b, _("%s: no change found, it looks the same throughout."), cam);
        break;
    case UI_LOST_FAILED: snprintf(b, sizeof b, _("%s: the search failed: %s"), cam, ui_tm(l->err)); break;
    default: snprintf(b, sizeof b, ui_tn(l->n, "%s: stopped at %d%%; %d change found.", "%s: stopped at %d%%; %d changes found."), cam, pct, l->n);
    }
    lv_label_set_text(k->status, b);
    if (l->state != k->built_state) lo_go_sync(k);
    if (l->n != k->built_n || (l->state != k->built_state && l->state != UI_LOST_RUNNING)) {
        lo_rows(k);
        lv_obj_invalidate(k->bar);
    }
    k->built_n = l->n;
    k->built_state = l->state;
}

static void lo_poll_cb(lv_timer_t *t)
{
    lo_t *k = lv_timer_get_user_data(t);
    lo_frame_poll(k);
    if (k->job > 0 && AI()->job_poll) {
        int rc = 0, pct = 0;
        int r = AI()->job_poll(k->job, &rc, &pct);
        if (r != 0) {
            lo_job_t *j = lv_obj_get_user_data(k->bar);
            if (r > 0 && j) {
                memcpy(k->sp, j->sp, sizeof k->sp);
                k->n_sp = j->n_sp > 0 ? j->n_sp : 0;
                k->n_ev = j->n_ev > 0 ? j->n_ev : 0;
                memcpy(k->ev, j->ev, sizeof *k->ev * (size_t)k->n_ev);
                lo_load_drop(j);
            }
            lv_obj_set_user_data(k->bar, NULL);
            k->job = 0;
            lv_obj_invalidate(k->bar);
        }
    }
    lo_status_poll(k);
    for (int i = 0; i < k->l.n && i < UI_LOST_MAX; ++i) {
        ui_thumb_poll(&k->th[i][0]);
        ui_thumb_poll(&k->th[i][1]);
    }
}

static lv_obj_t *lo_btn(lo_t *k, lv_obj_t *row, const char *t, lv_event_cb_t cb, intptr_t v)
{
    lv_obj_t *b = ui_set_button(k->s, row, NULL, t);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, (void *)v);
    return b;
}

static void *lo_open(ui_set_t *s, lv_obj_t *pane)
{
    ui_set_hide_actions(s);
    if (!AI() || !AI()->lost_start || !AI()->frame_ask) {
        ui_set_note(pane, _("This vigild searches no recordings for lost things."), UI_C(TEXT2));
        return NULL;
    }
    lo_t *k = calloc(1, sizeof *k);
    if (!k || !(k->ev = calloc(LO_EVENTS, sizeof *k->ev))) {
        free(k);
        return NULL;
    }
    k->s = s;
    g_lo = k;
    k->built_n = k->built_state = -1;
    k->n_chans = cameras(k->chans, UI_REC_CAMS);
    if (!k->n_chans) {
        ui_set_note(pane, _("No camera yet: add one under Camera."), UI_C(TEXT2));
        return k;
    }
    if (!g_lq.init) {
        g_lq.init = 1;
        g_lq.ch = k->chans[0];
        g_lq.t = now_s() - 3600;
        g_lq.len = LO_LEN_DEF;
    }
    int sel = 0;
    for (int i = 0; i < k->n_chans; ++i)
        if (k->chans[i] == g_lq.ch) sel = i;
    g_lq.ch = k->chans[sel];

    lv_obj_t *f = filters(pane);
    lv_obj_t *r1 = hbox(f);
    lv_obj_set_width(r1, LV_PCT(100));
    ui_label(r1, _("Camera"), VG_FONT_MD_LV, UI_C(TEXT));
    k->cam_dd = ui_chan_pick(r1, ui_set_group(s), NULL, k->chans, k->n_chans, sel);
    ui_chan_pick_fit(k->cam_dd);
    lv_obj_add_event_cb(k->cam_dd, lo_cam_cb, LV_EVENT_VALUE_CHANGED, k);
    lv_obj_update_layout(pane);
    lv_area_t fa;
    lv_obj_get_coords(f, &fa);
    int sw = lv_display_get_horizontal_resolution(NULL), sh = lv_display_get_vertical_resolution(NULL);
    int room = sh - fa.y2 - LO_BAR_H - VG_SIZE_BUTTON - 5 * VG_SPACE_LG;
    k->pw = sw - NAV_W - 2 * VG_SPACE_XL - LO_COL_W - VG_SPACE_LG;
    k->ph = k->pw * 9 / 16;
    if (k->ph > room) {
        k->ph = room;
        k->pw = k->ph * 16 / 9;
    }

    lv_obj_t *main = hbox(pane);
    lv_obj_set_width(main, LV_PCT(100));
    lv_obj_set_flex_align(main, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_t *left = vbox(main);
    k->pic = lv_obj_create(left);
    ui_plain(k->pic);
    lv_obj_set_size(k->pic, k->pw, k->ph);
    lv_obj_set_style_bg_color(k->pic, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(k->pic, LV_OPA_COVER, 0);
    lv_obj_add_flag(k->pic, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_PRESS_LOCK);
    lv_obj_remove_flag(k->pic, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_SCROLL_CHAIN_HOR | LV_OBJ_FLAG_SCROLL_CHAIN_VER);
    lv_obj_add_event_cb(k->pic, lo_pic_draw_cb, LV_EVENT_DRAW_POST, NULL);
    lv_obj_add_event_cb(k->pic, lo_pic_press_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(k->pic, lo_pic_press_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(k->pic, lo_pic_press_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(k->pic, lo_pic_press_cb, LV_EVENT_PRESS_LOST, NULL);
    k->img = lv_image_create(k->pic);
    ui_inert(k->img);
    lv_obj_add_flag(k->img, LV_OBJ_FLAG_HIDDEN);
    k->note = ui_label(k->pic, "", VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_center(k->note);
    k->prect = (lv_area_t){ 0, 0, k->pw - 1, k->ph - 1 };
    /* the day */
    k->bar = lv_obj_create(left);
    ui_plain(k->bar);
    lv_obj_set_size(k->bar, k->pw, LO_BAR_H);
    lv_obj_add_flag(k->bar, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_PRESS_LOCK);
    lv_obj_remove_flag(k->bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_style(k->bar, &ui_st_focus, LV_STATE_FOCUS_KEY);
    lv_obj_add_event_cb(k->bar, lo_bar_draw_cb, LV_EVENT_DRAW_MAIN, NULL);
    lv_obj_add_event_cb(k->bar, lo_bar_press_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(k->bar, lo_bar_press_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(k->bar, lo_bar_key_cb, LV_EVENT_KEY, NULL);
    lv_group_add_obj(ui_set_group(s), k->bar);
    lv_obj_t *steps = hbox(left);
    lv_obj_set_width(steps, k->pw);
    lv_obj_set_style_pad_column(steps, VG_SPACE_XS, 0);
    lo_btn(k, steps, LV_SYMBOL_LEFT, lo_day_cb, -1);
    k->day_lbl = ui_label(steps, "", VG_FONT_MD_LV, UI_C(TEXT));
    lo_btn(k, steps, LV_SYMBOL_RIGHT, lo_day_cb, 1);
    lv_obj_t *fill = lv_obj_create(steps);
    ui_plain(fill);
    lv_obj_set_size(fill, 1, 1);
    lv_obj_set_flex_grow(fill, 1);
    lo_btn(k, steps, _("-10m"), lo_step_cb, -600);
    lo_btn(k, steps, _("-1m"), lo_step_cb, -60);
    lo_btn(k, steps, _("-10s"), lo_step_cb, -10);
    k->time_lbl = ui_label(steps, "", VG_FONT_MD_LV, UI_C(TEXT));
    ui_tnum(k->time_lbl);
    lo_btn(k, steps, _("+10s"), lo_step_cb, 10);
    lo_btn(k, steps, _("+1m"), lo_step_cb, 60);
    lo_btn(k, steps, _("+10m"), lo_step_cb, 600);

    /* the search, and what it found: a column beside the picture */
    lv_obj_t *right = vbox(main);
    lv_obj_set_flex_grow(right, 1);
    lv_obj_t *go = hbox(right);
    lv_obj_set_width(go, LV_PCT(100));
    lv_obj_set_style_pad_column(go, VG_SPACE_XS, 0);
    k->way = ui_set_dropdown(s, go, _(LO_WAY), g_lq.way, 90);
    k->len = ui_set_dropdown(s, go, _(LO_LEN), g_lq.len, 100);
    lv_obj_set_flex_grow(k->way, 1);
    lv_obj_set_flex_grow(k->len, 1);
    lv_obj_add_event_cb(k->way, lo_what_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(k->len, lo_what_cb, LV_EVENT_VALUE_CHANGED, NULL);
    k->go = ui_set_button(s, go, NULL, TR(S_SEARCH));
    ui_btn_accent(k->go);
    lv_obj_add_event_cb(k->go, lo_go_cb, LV_EVENT_CLICKED, NULL);
    k->stop = ui_set_button(s, go, NULL, _("Stop"));
    lv_obj_add_event_cb(k->stop, lo_stop_cb, LV_EVENT_CLICKED, NULL);
    k->status = ui_label(right, _("Find a moment the thing is there, drag a box round it on the picture, then Search."),
                         VG_FONT_SM_LV, UI_C(TEXT2));
    lv_label_set_long_mode(k->status, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(k->status, LV_PCT(100));
    k->list = lv_obj_create(right);
    ui_plain(k->list);
    lv_obj_set_size(k->list, LV_PCT(100), k->ph - UI_PX(20));
    lv_obj_set_layout(k->list, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(k->list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(k->list, VG_SPACE_XS, 0);
    lv_obj_add_flag(k->list, LV_OBJ_FLAG_SCROLLABLE);

    k->day0 = -1;
    lo_set_time(k, g_lq.t);
    k->ask_at = lv_tick_get();          /* the first picture at once */
    if (!k->ask_at) k->ask_at = 1;
    lo_go_sync(k);
    k->timer = lv_timer_create(lo_poll_cb, POLL_MS / 2, k);
    lo_poll_cb(k->timer);
    return k;
}

static void lo_close(void *st)
{
    lo_t *k = st;
    if (g_lo == k) g_lo = NULL;
    if (!k) return;
    if (k->timer) lv_timer_delete(k->timer);
    if (k->job > 0 && AI()->job_cancel) AI()->job_cancel(k->job);   /* its drop frees the job's arg */
    if (AI()->frame_drop) AI()->frame_drop();
    if (AI()->pictures_drop) AI()->pictures_drop();
    free(k->ev);
    free(k);
}

int ui_ai_lost_areas(lv_area_t *pic, lv_area_t *bar)
{
    if (!g_lo || !g_lo->pic) return -1;
    lv_obj_get_coords(g_lo->pic, pic);
    pic->x1 += g_lo->prect.x1;
    pic->y1 += g_lo->prect.y1;
    pic->x2 = pic->x1 + lv_area_get_width(&g_lo->prect) - 1;
    pic->y2 = pic->y1 + lv_area_get_height(&g_lo->prect) - 1;
    lv_obj_get_coords(g_lo->bar, bar);
    return 0;
}

/* ======================================================================================= */

static ui_set_item_t g_items[7];

void ui_ai_open(int first)
{
    if (!AI()) {
        ui_not_yet(_("AI"));
        return;
    }
    const ui_set_item_t items[] = {
        { N_("Event search"), &ui_icon_nav_search, srch_open, NULL, NULL, NULL, srch_close },
        { N_("Day summary"), &ui_icon_nav_summary, sum_open, NULL, NULL, NULL, sum_close },
        { N_("Licence plates"), &ui_icon_nav_plates, plates_open, NULL, NULL, NULL, plates_close },
        { N_("Heatmap"), &ui_icon_nav_image, heat_open, NULL, NULL, NULL, heat_close },
        { N_("Activity"), &ui_icon_nav_quota, stats_open, NULL, NULL, NULL, stats_close },
        { N_("Face search"), &ui_icon_nav_faces, face_open, NULL, NULL, NULL, face_close },
        { N_("Lost things"), &ui_icon_nav_lost, lo_open, NULL, NULL, NULL, lo_close },
    };
    memcpy(g_items, items, sizeof items);
    ui_settings_open(_("AI"), g_items, (int)(sizeof items / sizeof items[0]), first);
}
