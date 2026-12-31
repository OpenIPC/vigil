/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_feed.c — the AI events beside the live view (docs/ui.md, AI events).
 *
 * A bar at the right edge, turned on and off in the context menu
 * (live.ai_events): what the cameras detected, the newest on top, as many
 * as the screen is high. Each has its picture (the plate, the person where
 * the camera sent that), what it is, a plate's text, the time and the
 * camera; a click opens the pictures larger, or plays the recording. The
 * windows keep the rest of the screen (ui_live.c), nothing lies over them.
 *
 * The events are Event search's (ui_ai_t.search), asked for off this
 * thread: the last hour first, then the last day while the bar has room (a
 * day of a busy recorder is seconds of a slow disk). After that only the
 * last WINDOW_S, when a camera reported something (ui_ai_t.detections), and
 * for a while after it: the camera's picture comes seconds behind its
 * event, and a recording's can be made only once it is on the disk.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "icons.h"
#include "ui_ai_pic.h"
#include "ui_feed.h"
#include "ui_fmt.h"
#include "ui_i18n.h"
#include "ui_theme.h"

#define FEED_W     UI_PX(208)
#define HEAD_H     UI_PX(32)
#define PIC_W      (F.w - 2 * VG_SPACE_SM)
#define PIC_H      (PIC_W * 9 / 16)
#define ROWS_MAX   16
#define TICK_MS    250
#define ASK_MS     2000         /* between two questions at least: a busy recorder's cameras report all the time */
#define AGAIN_MS   5000         /* ... while an event still waits for its picture */
#define WINDOW_S   90           /* what is asked for again */
#define PICS_S     40           /* an event's picture may come this long after it (ai_events.h's AI_SNAP_WINDOW, and some) */
#define REC_S      12           /* a recording's picture made this long after: the camera's own first, and it is written */
#define FRESH_S    8            /* the picture now is still the event's */
#define AWAY_S     3600         /* not looked at for longer: from the start again */

typedef struct {
    ui_ai_event_t ev;
    char          key[96];      /* its picture's; "" none yet */
} row_t;

typedef struct {
    long long     from, to;
    int           max;
    ui_ai_event_t ev[ROWS_MAX];
} ask_t;

static struct {
    lv_obj_t   *scr, *bar, *list;
    lv_timer_t *timer;
    void      (*on_close)(void);
    int         w, rows;                /* its width; how many fit */
    row_t       row[ROWS_MAX];
    ui_thumb_t  thumb[ROWS_MAX];
    int         n, shown;               /* shown: the list was built */
    int         job;
    ask_t      *ask;
    int         span;                   /* the first questions: the last `span` s; 0 done */
    long long   looked;                 /* up to when the events are known */
    uint32_t    asked_ms;
    int         asked;
    unsigned    seen;                   /* ui_ai_t.detections as last asked */
} F;

static const ui_ai_t *AI(void) { return ui_model()->ai; }
static long long now_s(void) { return (long long)(ui_model()->now ? ui_model()->now() : time(NULL)); }

int ui_feed_offered(void) { return AI() && AI()->search && AI()->feed_picture && AI()->feed_keep; }
int ui_feed_width(int sw) { return sw - ((sw - FEED_W) & ~15); }
int ui_feed_is_open(void) { return F.bar != NULL; }

/* ---- the rows ------------------------------------------------------------------------------ */

/* The row's picture as the event is known now. With nowhere to have one
 * from (no recording disk), what the camera shows as the event comes. */
static void row_pic(row_t *r, long long now)
{
    const ui_ai_event_t *e = &r->ev;
    char k[sizeof r->key];
    ui_ai_row_key(e->img, e->img_pics, 0, e->snapshot, e->recorded && now - e->time >= REC_S, e->cam, e->time, k, sizeof k);
    if (k[0]) snprintf(r->key, sizeof r->key, "%s", k);
    else if (!r->key[0] && e->from_log && llabs(now - e->time) <= FRESH_S)
        snprintf(r->key, sizeof r->key, "now:%d:%lld:%d", e->cam - 1, e->time, e->type);
}

static void open_now(void *u)
{
    ui_ai_event_open(u);
}

static void row_cb(lv_event_t *e)
{
    static ui_ai_event_t ev;            /* the row may be gone before a login ends */
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (i >= F.n) return;
    ev = F.row[i].ev;
    ui_with_perm(UI_PERM_PLAYBACK, open_now, &ev);
}

static lv_obj_t *line(lv_obj_t *parent)
{
    lv_obj_t *l = lv_obj_create(parent);
    ui_plain(l);
    ui_inert(l);
    lv_obj_set_size(l, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(l, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(l, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(l, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(l, VG_SPACE_XS, 0);
    return l;
}

/* The time alone today, the day before it on another. */
static void when_text(long long t, char *out, size_t cap)
{
    time_t a = (time_t)t, b = (time_t)now_s();
    struct tm ta, tb;
    localtime_r(&a, &ta);
    localtime_r(&b, &tb);
    if (ta.tm_yday == tb.tm_yday && ta.tm_year == tb.tm_year) {
        ui_format_time(&ta, 1, out, cap);
        return;
    }
    char d[16], c[16];
    ui_format_day(&ta, d, sizeof d);
    ui_format_time(&ta, 0, c, sizeof c);
    snprintf(out, cap, "%s %s", d, c);
}

static int row_h(void)
{
    return PIC_H + (int)lv_font_get_line_height(VG_FONT_MD_LV) + (int)lv_font_get_line_height(VG_FONT_SM_LV) +
           2 * VG_SPACE_XS + 2 * VG_SPACE_XS;
}

/* Only the rows' pictures kept. */
static void keep(void)
{
    const char *keys[ROWS_MAX];
    for (int i = 0; i < F.n; ++i) keys[i] = F.row[i].key;
    AI()->feed_keep(keys, F.n);
}

static void build(void)
{
    lv_obj_clean(F.list);
    for (int i = 0; i < ROWS_MAX; ++i)
        if (F.thumb[i].dsc.data) lv_image_cache_drop(&F.thumb[i].dsc);
    memset(F.thumb, 0, sizeof F.thumb);
    F.shown = 1;
    for (int i = 0; i < F.n; ++i) {
        const ui_ai_event_t *e = &F.row[i].ev;
        lv_obj_t *r = lv_obj_create(F.list);
        ui_plain(r);
        lv_obj_set_size(r, F.w, row_h());
        lv_obj_set_style_pad_hor(r, VG_SPACE_SM, 0);
        lv_obj_set_style_pad_ver(r, VG_SPACE_XS, 0);
        lv_obj_set_style_pad_row(r, VG_SPACE_XS, 0);
        lv_obj_set_layout(r, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(r, LV_FLEX_FLOW_COLUMN);
        lv_obj_add_flag(r, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(r, LV_OBJ_FLAG_CLICK_FOCUSABLE);
        lv_obj_set_style_bg_color(r, UI_C(HOVER), LV_STATE_HOVERED);
        lv_obj_set_style_bg_opa(r, LV_OPA_COVER, LV_STATE_HOVERED);
        lv_obj_add_event_cb(r, row_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        ui_thumb_make(&F.thumb[i], r, PIC_W, PIC_H, F.row[i].key, ui_ai_type_icon(e->type), ui_ai_type_color(e->type));
        F.thumb[i].picture = AI()->feed_picture;
        lv_obj_t *l = line(r);
        ui_icon(l, ui_ai_type_icon(e->type), ui_ai_type_color(e->type));
        lv_obj_t *t = ui_label(l, ui_ai_type_name(e->type), VG_FONT_MD_LV, UI_C(TEXT));
        lv_obj_set_height(t, lv_font_get_line_height(VG_FONT_MD_LV));
        lv_obj_set_flex_grow(t, 1);
        lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
        if (e->plate[0]) ui_label(l, e->plate, VG_FONT_MD_LV, UI_C(ACCENT));
        l = line(r);
        char s[48];
        when_text(e->time, s, sizeof s);
        ui_tnum(ui_label(l, s, VG_FONT_SM_LV, UI_C(TEXT)));
        ui_chan_ref(e->cam - 1, s, sizeof s);
        t = ui_label(l, s, VG_FONT_SM_LV, UI_C(TEXT2));
        lv_obj_set_height(t, lv_font_get_line_height(VG_FONT_SM_LV));
        lv_obj_set_flex_grow(t, 1);
        lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_RIGHT, 0);
        lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
    }
    if (!F.n) {
        lv_obj_t *t = ui_label(F.list, F.span ? _("Loading...") : _("No events yet"), VG_FONT_SM_LV, UI_C(TEXT2));
        lv_obj_set_style_pad_all(t, VG_SPACE_SM, 0);
    }
    keep();                                     /* the old rows' go now that nothing shows them */
    for (int i = 0; i < F.n; ++i) ui_thumb_poll(&F.thumb[i]);
}

/* ---- the questions ------------------------------------------------------------------------- */

static int ask_run(void *arg)                   /* off this thread */
{
    ask_t *a = arg;
    return AI()->search(0, UI_AI_FEED_TYPES, a->from, a->to, a->ev, a->max);
}

/* What is known from a->from on is the answer's now; what was before it
 * stays under it. */
static void answer(ask_t *a, int rc)
{
    long long now = now_s();
    int first = F.span;
    if (rc >= 0) {
        row_t was[ROWS_MAX];
        int n = 0, n_was = F.n;
        memcpy(was, F.row, sizeof was);
        memset(F.row, 0, sizeof F.row);
        for (int i = 0; i < rc && i < a->max; ++i) {
            row_t *r = &F.row[n++];
            r->ev = a->ev[i];
            for (int k = 0; k < n_was; ++k)
                if (was[k].ev.time == r->ev.time && was[k].ev.cam == r->ev.cam && was[k].ev.type == r->ev.type &&
                    !strcmp(was[k].ev.plate, r->ev.plate)) {
                    memcpy(r->key, was[k].key, sizeof r->key);
                    break;
                }
            row_pic(r, now);
        }
        for (int k = 0; k < n_was && n < F.rows; ++k)
            if (was[k].ev.time < a->from) F.row[n++] = was[k];
        F.n = n;
        F.looked = a->to - 1;
        if (F.span) F.span = n >= F.rows || F.span >= 86400 ? 0 : 86400;
        int same = F.shown && n == n_was && first == F.span;
        for (int i = 0; same && i < n; ++i)
            same = was[i].ev.time == F.row[i].ev.time && was[i].ev.cam == F.row[i].ev.cam &&
                   was[i].ev.type == F.row[i].ev.type && !strcmp(was[i].ev.plate, F.row[i].ev.plate) &&
                   !strcmp(was[i].key, F.row[i].key);
        if (same) return;
    } else if (F.span) {
        F.span = 0;                             /* cannot be read here: said as none, live ones still asked for */
        F.looked = now;
    }
    build();
}

static void ask(long long now)
{
    if (F.looked && (now - F.looked > AWAY_S || now < F.looked)) F.span = 3600;     /* or the clock was set back */
    ask_t *a = calloc(1, sizeof *a);
    if (!a) return;
    a->to = now + 1;
    a->from = F.span ? now - F.span : now - WINDOW_S < F.looked - WINDOW_S ? now - WINDOW_S : F.looked - WINDOW_S;
    a->max = F.rows;
    F.asked_ms = lv_tick_get();
    F.asked = 1;
    F.seen = AI()->detections ? AI()->detections() : 0;
    if (!AI()->job_start) {                     /* no worker in this build */
        int rc = ask_run(a);
        answer(a, rc);
        free(a);
        return;
    }
    int id = AI()->job_start(ask_run, a, free);
    if (id <= 0) {                              /* none free: at the next look */
        free(a);
        return;
    }
    F.job = id;
    F.ask = a;
}

static int waits_for_picture(long long now)
{
    for (int i = 0; i < F.n; ++i) {
        row_t *r = &F.row[i];
        if (now - r->ev.time > PICS_S) break;
        if (!strncmp(r->key, "rec:", 4) && F.thumb[i].done < 0) {
            r->key[0] = 0;                      /* not on the disk yet: asked for anew with the next answer */
            keep();
        }
        if (!r->key[0] || !strncmp(r->key, "now:", 4)) return 1;
    }
    return 0;
}

static void tick_cb(lv_timer_t *t)
{
    (void)t;
    if (F.job) {
        int rc = -1, pct;
        int st = AI()->job_poll(F.job, &rc, &pct);
        if (st == 0) return;
        ask_t *a = F.ask;
        F.job = 0;
        F.ask = NULL;
        if (st == 1) {
            answer(a, rc);
            free(a);
        }
    }
    if (lv_screen_active() != F.scr) return;    /* nobody sees it: looked at when it is back */
    for (int i = 0; i < F.n; ++i) ui_thumb_poll(&F.thumb[i]);
    long long now = now_s();
    uint32_t ms = lv_tick_elaps(F.asked_ms);
    unsigned seen = AI()->detections ? AI()->detections() : 0;
    if (!F.asked || (ms >= ASK_MS && (F.span || seen != F.seen || now < F.looked)) ||
        (ms >= AGAIN_MS && (waits_for_picture(now) || !AI()->detections)))
        ask(now);
}

/* ---- the bar ------------------------------------------------------------------------------- */

static void close_async(void *u)
{
    (void)u;
    if (F.bar && F.on_close) F.on_close();
}

static void close_cb(lv_event_t *e)
{
    (void)e;
    lv_async_call(close_async, NULL);           /* the button is the bar's */
}

/* However it goes (its screen deleted, the size of the UI changed). */
static void deleted_cb(lv_event_t *e)
{
    (void)e;
    if (F.timer) lv_timer_delete(F.timer);
    if (F.job && AI() && AI()->job_cancel) AI()->job_cancel(F.job);     /* the worker frees the question */
    if (AI() && AI()->feed_keep) AI()->feed_keep(NULL, 0);
    memset(&F, 0, sizeof F);
}

void ui_feed_open(lv_obj_t *scr, int sw, int sh, void (*on_close)(void))
{
    if (F.bar || !ui_feed_offered()) return;
    memset(&F, 0, sizeof F);
    F.scr = scr;
    F.on_close = on_close;
    F.w = ui_feed_width(sw);
    F.span = 3600;
    F.bar = lv_obj_create(scr);
    ui_plain(F.bar);
    lv_obj_add_flag(F.bar, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_set_pos(F.bar, sw - F.w, 0);
    lv_obj_set_size(F.bar, F.w, sh);
    lv_obj_set_style_bg_color(F.bar, UI_C(PANEL), 0);
    lv_obj_set_style_bg_opa(F.bar, LV_OPA_COVER, 0);
    lv_obj_add_flag(F.bar, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(F.bar, LV_OBJ_FLAG_CLICK_FOCUSABLE);
    lv_obj_add_event_cb(F.bar, deleted_cb, LV_EVENT_DELETE, NULL);
    lv_obj_t *h = ui_label(F.bar, _("AI events"), VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_align(h, LV_ALIGN_TOP_LEFT, VG_SPACE_SM, (HEAD_H - (int)lv_font_get_line_height(VG_FONT_MD_LV)) / 2);
    lv_obj_t *x = ui_label(F.bar, LV_SYMBOL_CLOSE, VG_FONT_MD_LV, UI_C(TEXT2));
    lv_obj_align(x, LV_ALIGN_TOP_RIGHT, -VG_SPACE_SM, (HEAD_H - (int)lv_font_get_line_height(VG_FONT_MD_LV)) / 2);
    lv_obj_add_flag(x, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(x, LV_OBJ_FLAG_CLICK_FOCUSABLE);
    lv_obj_set_ext_click_area(x, VG_SPACE_SM);
    lv_obj_set_style_text_color(x, UI_C(TEXT), LV_STATE_HOVERED);
    lv_obj_add_event_cb(x, close_cb, LV_EVENT_CLICKED, NULL);
    F.list = lv_obj_create(F.bar);
    ui_plain(F.list);
    lv_obj_set_pos(F.list, 0, HEAD_H);
    lv_obj_set_size(F.list, F.w, sh - HEAD_H);
    lv_obj_set_layout(F.list, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(F.list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(F.list, VG_SPACE_XS, 0);
    F.rows = (sh - HEAD_H + VG_SPACE_XS) / (row_h() + VG_SPACE_XS);
    F.rows = F.rows < 1 ? 1 : F.rows > ROWS_MAX ? ROWS_MAX : F.rows;
    build();
    F.timer = lv_timer_create(tick_cb, TICK_MS, NULL);
}

void ui_feed_close(void)
{
    if (F.bar) lv_obj_delete(F.bar);
}
