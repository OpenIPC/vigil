/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_play.c — PLAYBACK (ui_play.h): the video of up to four cameras, a
 * calendar, the cameras to play, the transport and the day's timeline.
 *
 *   +------------------------------------------------+-----------------+
 *   | < Back  Playback                        clock  |                 |
 *   +------------------------------------------------+-----------------+
 *   |                                                | calendar        |
 *   |   video: 1 camera, or 2..4 in 2x2              |                 |
 *   |                                                | cameras         |
 *   +------------------------------------------------+-----------------+
 *   | << |< > >| >>  1x   2026-11-28 14:37:12   24h 6h 1h 10m  In Out ...|
 *   | timeline: a row per camera, spans, events, the playhead            |
 *   +--------------------------------------------------------------------+
 *
 * The video tiles are holes in the UI layer the decoders show through
 * (hal_ui_hole), as the live view's. The state the page polls (100 ms)
 * is the source's: the clock, each camera's state, the day's spans and
 * events once its query is answered. One page at a time.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hal_ui.h"
#include "ui_app.h"
#include "ui_calendar.h"
#include "ui_play.h"
#include "ui_theme.h"

/* Geometry: the video at the left, the side panel at the right, the
 * transport and the timeline under both. The side panel, the transport
 * and the timeline take their size at the UI's size (ui_scale.h); the
 * video takes the rest of the screen: 880x495 (16:9) at 100 %, and about
 * 16:9 at the smaller sizes too, larger. Set by geo_set when the page is
 * built. */
static struct {
    int vid_x, vid_y, vid_w, vid_h;
    int side_x, side_w, tr_y, tl_y, tl_h, sw;
} GEO;
#define VID_X     GEO.vid_x
#define VID_Y     GEO.vid_y
#define VID_W     GEO.vid_w
#define VID_H     GEO.vid_h
#define SIDE_X    GEO.side_x
#define TR_Y      GEO.tr_y
#define TR_H      VG_SIZE_BUTTON
#define TL_Y      GEO.tl_y
#define TL_NAMES  UI_PX(112)            /* the timeline's column of names */
#define TL_AXIS   UI_PX(18)
#define POLL_MS   100
#define DAY_REFRESH_MS 10000            /* today's spans grow while it is recorded */
#define GAP_NOTE_MS    2500
#define SEEK_S    10
#define SEEK_BIG_S 60
#define CAM_SQ    UI_PX(38)             /* a camera's square: eight to a row in the side panel */
#define CAM_SQ_H  UI_PX(32)

enum { PREF_AUTO, PREF_MAIN, PREF_SUB };
enum { Z_24H, Z_6H, Z_1H, Z_10M, Z_N };
static const long long k_zoom_ms[Z_N] = { 86400000LL, 6 * 3600000LL, 3600000LL, 600000LL };
static const char *const k_zoom_name[Z_N] = { "24h", "6h", "1h", "10m" };

typedef struct {
    int ch;
    int pref;                           /* PREF_* */
} sel_t;

/* What was chosen, kept for the next opening. */
static struct {
    int   n;
    sel_t sel[UI_PLAY_MAX];
    int   zoom;
} g_keep = { .zoom = Z_24H };

static const ui_play_src_t *g_src;

typedef struct {
    ui_page_t     *page;
    const ui_play_src_t *src;
    int            n;
    sel_t          sel[UI_PLAY_MAX];
    int            stream[UI_PLAY_MAX]; /* the stream each plays */
    int            speed, started;
    int            cur;                 /* the tile Snapshot takes */
    /* the day on the timeline */
    long long      day0, day1;          /* local midnights */
    unsigned       q_id;
    int            q_wait;
    uint32_t       q_due;               /* lv_tick when today's spans are asked for again */
    ui_play_day_t *day;
    int            have_day;
    /* the timeline's window */
    int            zoom;
    long long      view0, view_len;
    int            drag;
    long long      drag_ms;
    long long      in_ms, out_ms;
    ui_play_status_t st;
    unsigned       gap_seen;
    uint32_t       gap_until;
    int            snap_id;
    /* widgets */
    lv_obj_t      *video, *tile[UI_PLAY_MAX], *tile_name[UI_PLAY_MAX], *tile_state[UI_PLAY_MAX];
    lv_obj_t      *note, *empty;
    ui_cal_t      *cal;
    lv_obj_t      *cams;
    int            n_cams;
    int            cam_ch[UI_MAX_CHANNELS];
    lv_obj_t      *cam_btn[UI_MAX_CHANNELS];
    lv_obj_t      *b_stream;            /* the chosen tile's stream: Auto, Main, Sub */
    lv_obj_t      *b_play, *b_slower, *b_faster, *b_back, *b_fwd;
    lv_obj_t      *speed_lbl, *time_lbl, *zoom_btn[Z_N], *b_in, *b_out, *b_snap, *b_backup, *b_audio;
    int            heard;               /* the tile whose sound plays, -1 none (as the source said) */
    lv_obj_t      *tl;
    /* the pictures of the event the pointer is on (card_sync) */
    lv_obj_t      *card, *card_pic[2];
    lv_image_dsc_t card_dsc[2];
    char           card_key[2][48];
    int            card_done[2];
    unsigned long long card_img;
    lv_timer_t    *timer;
    lv_color_t     hole;
    lv_opa_t       hole_opa;
} pg_t;

static pg_t *G;

void ui_play_set_source(const ui_play_src_t *src) { g_src = src; }
const ui_play_src_t *ui_play_source(void) { return g_src; }
int ui_play_is_open(void) { return G && ui_page_top() == G->page; }

/* ---- time ------------------------------------------------------------------------------ */

static long long now_ms(void) { return (long long)ui_model()->now() * 1000; }

static long long midnight(long long t_ms)
{
    time_t t = (time_t)(t_ms / 1000);
    struct tm tm;
    localtime_r(&t, &tm);
    tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
    tm.tm_isdst = -1;
    return (long long)mktime(&tm) * 1000;
}

/* The local midnight `days` days after the one of `day0`. */
static long long day_add(long long day0, int days)
{
    time_t t = (time_t)(day0 / 1000);
    struct tm tm;
    localtime_r(&t, &tm);
    tm.tm_mday += days;
    tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
    tm.tm_isdst = -1;
    return (long long)mktime(&tm) * 1000;
}

static long ymd_of(long long t_ms)
{
    time_t t = (time_t)(t_ms / 1000);
    struct tm tm;
    localtime_r(&t, &tm);
    return (long)(tm.tm_year + 1900) * 10000 + (tm.tm_mon + 1) * 100 + tm.tm_mday;
}

static void time_text(long long t_ms, int seconds, char *buf, size_t cap)
{
    time_t t = (time_t)(t_ms / 1000);
    struct tm tm;
    localtime_r(&t, &tm);
    ui_format_datetime(&tm, seconds, buf, cap);
}

static void hm_text(long long t_ms, int secs, char *buf, size_t cap)
{
    time_t t = (time_t)(t_ms / 1000);
    struct tm tm;
    localtime_r(&t, &tm);
    if (secs) snprintf(buf, cap, "%02d:%02d:%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
    else snprintf(buf, cap, "%02d:%02d", tm.tm_hour, tm.tm_min);
}

static void speed_text(int speed, char *out, size_t cap)
{
    int a = speed < 0 ? -speed : speed;
    const char *sign = speed < 0 ? "-" : "";
    if (a % UI_PLAY_Q == 0) snprintf(out, cap, "%s%dx", sign, a / UI_PLAY_Q);
    else snprintf(out, cap, "%s1/%dx", sign, UI_PLAY_Q / a);
}

/* The speeds, as playback.h's play_speeds: reverse keyframes, 1/4x..4x
 * every picture, 8x..64x keyframes. */
static const int k_speeds[] = { -256, -128, -64, -32, -16, -8, -4, 1, 2, 4, 8, 16, 32, 64, 128, 256 };
#define N_SPEEDS (int)(sizeof k_speeds / sizeof k_speeds[0])

static int speed_step(int speed, int dir)
{
    int i = 0;
    while (i < N_SPEEDS - 1 && k_speeds[i] < speed) ++i;
    i += dir;
    return k_speeds[i < 0 ? 0 : i >= N_SPEEDS ? N_SPEEDS - 1 : i];
}

/* ---- the tracks ---------------------------------------------------------------------- */

/* Sub where it was recorded that day when more than one camera plays (a
 * quarter of the video each: what the live view shows small tiles with),
 * else main; or what was chosen. */
static int stream_for(const pg_t *g, const sel_t *s)
{
    if (s->pref == PREF_MAIN) return 0;
    if (s->pref == PREF_SUB) return 1;
    if (g->n < 2 || !g->src->days) return 0;
    time_t t = (time_t)(g->day0 / 1000);
    struct tm tm;
    localtime_r(&t, &tm);
    uint32_t m = 0;
    if (g->src->days(1u << s->ch, 1, tm.tm_year + 1900, tm.tm_mon + 1, &m) < 0) return 0;
    return (m >> (tm.tm_mday - 1)) & 1;
}

/* Each tile's camera, its stream, and the speaker on the one heard. */
static void tile_names(pg_t *g)
{
    for (int i = 0; i < g->n && i < UI_PLAY_MAX; ++i) {
        char name[40], label[56];
        ui_chan_ref(g->sel[i].ch, name, sizeof name);
        snprintf(label, sizeof label, "%s  %s%s", name, g->stream[i] ? "sub" : "main",
                 i == g->heard ? "  " LV_SYMBOL_VOLUME_MAX : "");
        ui_outlined_set_text(g->tile_name[i], label);
    }
}

static void tiles_place(pg_t *g)
{
    ui_rect_t r[UI_PLAY_MAX];
    memset(r, 0, sizeof r);
    int hw = VID_W / 2, hh = VID_H / 2;
    for (int i = 0; i < UI_PLAY_MAX; ++i) {
        lv_obj_t *t = g->tile[i];
        if (i >= g->n) {
            lv_obj_add_flag(t, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_remove_flag(t, LV_OBJ_FLAG_HIDDEN);
        if (g->n == 1) r[i] = (ui_rect_t){ VID_X, VID_Y, VID_W, VID_H };
        else r[i] = (ui_rect_t){ VID_X + (i % 2) * hw, VID_Y + (i / 2) * hh, hw, hh };
        lv_obj_set_pos(t, r[i].x - VID_X, r[i].y - VID_Y);
        lv_obj_set_size(t, r[i].w, r[i].h);
    }
    tile_names(g);
    if (g->n) lv_obj_add_flag(g->empty, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_remove_flag(g->empty, LV_OBJ_FLAG_HIDDEN);
    if (g->src->tiles) g->src->tiles(r, g->n);
}

static void day_ask(pg_t *g);

/* Play the chosen cameras from `at` (the clock kept, paused or not). */
static void restart(pg_t *g, long long at)
{
    for (int i = 0; i < g->n; ++i) g->stream[i] = stream_for(g, &g->sel[i]);
    if (g->cur >= g->n) g->cur = 0;
    tiles_place(g);
    g_keep.n = g->n;
    memcpy(g_keep.sel, g->sel, sizeof g->sel);
    if (!g->n) {
        if (g->started && g->src->stop) g->src->stop();
        g->started = 0;
        return;
    }
    ui_play_track_t tr[UI_PLAY_MAX];
    for (int i = 0; i < g->n; ++i) tr[i] = (ui_play_track_t){ g->sel[i].ch, g->stream[i] };
    int paused = g->started ? g->st.paused : 0;
    if (g->src->start && g->src->start(tr, g->n, at, g->speed, paused) == 0) g->started = 1;
    g->st.pos_ms = at;
    g->st.paused = paused;
}

/* ---- the day ------------------------------------------------------------------------- */

static unsigned sel_mask(const pg_t *g)
{
    unsigned m = 0;
    for (int i = 0; i < g->n; ++i) m |= 1u << g->sel[i].ch;
    if (!m)
        for (int i = 0; i < g->n_cams; ++i) m |= 1u << g->cam_ch[i];
    return m;
}

static void cal_marks(pg_t *g)
{
    int y, m;
    ui_cal_month(g->cal, &y, &m);
    uint32_t mask = 0;
    if (g->src->days) g->src->days(sel_mask(g), -1, y, m, &mask);
    ui_cal_marks(g->cal, mask);
}

static void day_ask(pg_t *g)
{
    g->have_day = 0;
    g->q_wait = 0;
    if (!g->src->day_query || !g->n) {
        lv_obj_invalidate(g->tl);
        return;
    }
    int chs[UI_PLAY_MAX];
    for (int i = 0; i < g->n; ++i) chs[i] = g->sel[i].ch;
    g->q_id = g->src->day_query(chs, g->n, g->day0, g->day1);
    g->q_wait = 1;
    g->q_due = lv_tick_get() + DAY_REFRESH_MS;
}

static void view_follow(pg_t *g, long long pos, int force);

/* Show day `day0` (a local midnight) on the timeline and the calendar. */
static void day_set(pg_t *g, long long day0)
{
    g->day0 = day0;
    g->day1 = day_add(day0, 1);
    long ymd = ymd_of(day0);
    ui_cal_show(g->cal, (int)(ymd / 10000), (int)(ymd / 100 % 100));
    ui_cal_select(g->cal, ymd, ymd);
    ui_cal_today(g->cal, ymd_of(now_ms()));
    cal_marks(g);
    view_follow(g, g->st.pos_ms, 1);
    day_ask(g);
}

/* ---- the timeline ------------------------------------------------------------------------ */

static void view_follow(pg_t *g, long long pos, int force)
{
    long long len = k_zoom_ms[g->zoom], day = g->day1 - g->day0;
    if (len >= day) {
        g->view0 = g->day0;
        g->view_len = day;
        return;
    }
    g->view_len = len;
    if (force || pos < g->view0 + len / 10 || pos > g->view0 + len - len / 10) g->view0 = pos - len / 2;
    if (g->view0 < g->day0) g->view0 = g->day0;
    if (g->view0 + len > g->day1) g->view0 = g->day1 - len;
}

static int tl_x0(const lv_area_t *a) { return a->x1 + TL_NAMES; }
static int tl_w(const lv_area_t *a) { return lv_area_get_width(a) - TL_NAMES - VG_SPACE_SM; }

static int x_of(const pg_t *g, const lv_area_t *a, long long t)
{
    long long w = tl_w(a);
    return tl_x0(a) + (int)((t - g->view0) * w / (g->view_len ? g->view_len : 1));
}

static long long t_of(const pg_t *g, const lv_area_t *a, int x)
{
    int w = tl_w(a);
    if (x < tl_x0(a)) x = tl_x0(a);
    if (x > tl_x0(a) + w) x = tl_x0(a) + w;
    return g->view0 + (long long)(x - tl_x0(a)) * g->view_len / (w ? w : 1);
}

static lv_color_t ev_color(int type)
{
    static const uint32_t c[] = { VG_COLOR_EV_MOTION, VG_COLOR_EV_HUMAN,      VG_COLOR_EV_FACE,   VG_COLOR_EV_VEHICLE,
                                  VG_COLOR_EV_LINE,   VG_COLOR_EV_INTRUSION,  VG_COLOR_EV_VIDEO_LOSS,
                                  VG_COLOR_EV_TAMPER, VG_COLOR_EV_ALARM_IN,   VG_COLOR_EV_OTHER,  VG_COLOR_EV_DISK };
    return lv_color_hex(type >= 0 && type < (int)(sizeof c / sizeof c[0]) ? c[type] : VG_COLOR_EV_OTHER);
}

static void rect(lv_layer_t *layer, int x1, int y1, int x2, int y2, lv_color_t c, lv_opa_t opa)
{
    if (x2 < x1 || y2 < y1) return;
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.radius = 0;
    d.bg_color = c;
    d.bg_opa = opa;
    lv_area_t a = { x1, y1, x2, y2 };
    lv_draw_rect(layer, &d, &a);
}

static void text(lv_layer_t *layer, int x, int y, int w, const char *s, lv_color_t c, lv_text_align_t align)
{
    lv_draw_label_dsc_t d;
    lv_draw_label_dsc_init(&d);
    d.color = c;
    d.font = VG_FONT_SM_LV;
    d.text = s;
    d.text_local = 1;
    d.align = align;
    lv_area_t a = { x, y, x + w - 1, y + VG_FONT_SM + 2 };
    lv_draw_label(layer, &d, &a);
}

/* The axis' ticks: the step between labelled ones and between plain ones. */
static void axis_steps(long long len, long long *label, long long *tick)
{
    if (len > 12 * 3600000LL) *label = 2 * 3600000LL, *tick = 3600000LL;
    else if (len > 2 * 3600000LL) *label = 3600000LL, *tick = 900000LL;
    else if (len > 1800000LL) *label = 600000LL, *tick = 300000LL;
    else *label = 60000LL, *tick = 30000LL;
}

/* The rows' height and the first one's top. */
static int tl_rows(const pg_t *g, const lv_area_t *a, int *ry0)
{
    int rows = g->n ? g->n : 1;
    int rh = (lv_area_get_height(a) - TL_AXIS - VG_SPACE_XS) / rows;
    if (rh > UI_PX(26)) rh = UI_PX(26);
    *ry0 = a->y1 + TL_AXIS + 2;
    return rh;
}

static void tl_draw_cb(lv_event_t *e)
{
    pg_t *g = lv_event_get_user_data(e);
    lv_obj_t *o = lv_event_get_target(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    int x0 = tl_x0(&a), x1 = x0 + tl_w(&a);
    int rows = g->n ? g->n : 1, ry0;
    int rh = tl_rows(g, &a, &ry0);
    rect(layer, x0, ry0, x1, ry0 + rows * rh - 2, UI_C(PANEL2), LV_OPA_COVER);

    /* the axis: local times */
    long long lab, tick;
    axis_steps(g->view_len, &lab, &tick);
    long long t = g->view0 - (g->view0 - g->day0) % tick;
    for (; t <= g->view0 + g->view_len; t += tick) {
        if (t < g->view0) continue;
        int x = x_of(g, &a, t);
        int major = (t - g->day0) % lab == 0;
        rect(layer, x, a.y1 + TL_AXIS - UI_PX(major ? 6 : 3), x, a.y1 + TL_AXIS, UI_C(TEXT2), LV_OPA_COVER);
        if (major && x + UI_PX(40) < x1 + UI_PX(20)) {
            char b[16];
            hm_text(t, g->view_len <= 1800000LL, b, sizeof b);
            text(layer, x - UI_PX(30), a.y1, UI_PX(60), b, UI_C(TEXT2), LV_TEXT_ALIGN_CENTER);
        }
    }

    /* each camera: its name, its spans, its events */
    for (int i = 0; i < g->n; ++i) {
        int y = ry0 + i * rh;
        char name[40];
        ui_chan_ref(g->sel[i].ch, name, sizeof name);
        text(layer, a.x1 + VG_SPACE_XS, y + (rh - VG_FONT_SM) / 2 - 2, TL_NAMES - VG_SPACE_SM, name,
             i == g->cur ? UI_C(TEXT) : UI_C(TEXT2), LV_TEXT_ALIGN_LEFT);
        if (!g->have_day) continue;
        int k = -1;
        for (int j = 0; j < g->day->n_ch; ++j)
            if (g->day->ch[j] == g->sel[i].ch) k = j;
        if (k < 0) continue;
        int s = g->stream[i];
        lv_color_t sc = s ? UI_C(REC_SUB) : UI_C(REC);
        /* The other stream's video, a line under the row: where Main (or
         * Sub) would play what this one has not. */
        for (int j = 0; j < g->day->n_spans[k][!s]; ++j) {
            const ui_play_span_t *sp = &g->day->spans[k][!s][j];
            if (sp->to_ms <= g->view0 || sp->from_ms >= g->view0 + g->view_len) continue;
            int xa = x_of(g, &a, sp->from_ms > g->view0 ? sp->from_ms : g->view0);
            int xb = x_of(g, &a, sp->to_ms < g->view0 + g->view_len ? sp->to_ms : g->view0 + g->view_len);
            rect(layer, xa, y + rh - 2, xb > xa ? xb : xa, y + rh - 1, s ? UI_C(REC) : UI_C(REC_SUB), LV_OPA_COVER);
        }
        for (int j = 0; j < g->day->n_spans[k][s]; ++j) {
            const ui_play_span_t *sp = &g->day->spans[k][s][j];
            if (sp->to_ms <= g->view0 || sp->from_ms >= g->view0 + g->view_len) continue;
            int xa = x_of(g, &a, sp->from_ms > g->view0 ? sp->from_ms : g->view0);
            int xb = x_of(g, &a, sp->to_ms < g->view0 + g->view_len ? sp->to_ms : g->view0 + g->view_len);
            rect(layer, xa, y + UI_PX(6), xb > xa ? xb : xa, y + rh - 3, sc, LV_OPA_COVER);   /* clear of the 2 px line */
        }
        for (int j = 0; j < g->day->n_events; ++j) {
            const ui_play_event_t *ev = &g->day->ev[j];
            if (ev->ch != g->sel[i].ch) continue;
            long long end = ev->t_ms + ev->dur_ms;
            if (end < g->view0 || ev->t_ms > g->view0 + g->view_len) continue;
            int xa = x_of(g, &a, ev->t_ms > g->view0 ? ev->t_ms : g->view0);
            int xb = x_of(g, &a, end < g->view0 + g->view_len ? end : g->view0 + g->view_len);
            if (xb < xa + 1) xb = xa + 1;
            rect(layer, xa, y, xb, y + UI_PX(4), ev_color(ev->type), LV_OPA_COVER);
        }
    }
    if (!g->n) text(layer, x0, ry0 + 2, x1 - x0, "Choose the cameras to play on the right", UI_C(TEXT2),
                    LV_TEXT_ALIGN_CENTER);

    /* In and Out */
    if (g->in_ms && g->out_ms > g->in_ms) {
        int xa = x_of(g, &a, g->in_ms < g->view0 ? g->view0 : g->in_ms);
        int xb = x_of(g, &a, g->out_ms > g->view0 + g->view_len ? g->view0 + g->view_len : g->out_ms);
        rect(layer, xa, ry0, xb, ry0 + rows * rh - 2, UI_C(ACCENT), LV_OPA_30);
    }
    if (g->in_ms >= g->view0 && g->in_ms <= g->view0 + g->view_len) {
        int x = x_of(g, &a, g->in_ms);
        rect(layer, x, ry0 - 2, x + 1, ry0 + rows * rh, UI_C(ACCENT), LV_OPA_COVER);
    }
    if (g->out_ms >= g->view0 && g->out_ms <= g->view0 + g->view_len) {
        int x = x_of(g, &a, g->out_ms);
        rect(layer, x - 1, ry0 - 2, x, ry0 + rows * rh, UI_C(ACCENT), LV_OPA_COVER);
    }

    /* the playhead, and where a drag would take it */
    long long ph = g->st.pos_ms;
    if (g->started && ph >= g->view0 && ph <= g->view0 + g->view_len) {
        int x = x_of(g, &a, ph);
        rect(layer, x - 1, a.y1 + TL_AXIS - UI_PX(8), x, ry0 + rows * rh, UI_C(PLAYHEAD), LV_OPA_COVER);
    }
    if (g->drag) {
        int x = x_of(g, &a, g->drag_ms);
        rect(layer, x, a.y1 + TL_AXIS - UI_PX(8), x, ry0 + rows * rh, UI_C(ACCENT), LV_OPA_COVER);
        char b[16];
        hm_text(g->drag_ms, 1, b, sizeof b);
        int lw = UI_PX(70);
        int lx = x + UI_PX(4) + lw > x1 ? x - UI_PX(4) - lw : x + UI_PX(4);
        rect(layer, lx - 2, a.y1, lx + lw - 2, a.y1 + VG_FONT_SM + 2, UI_C(BG), LV_OPA_COVER);
        text(layer, lx, a.y1, lw, b, UI_C(TEXT), LV_TEXT_ALIGN_LEFT);
    }
}

static void seek_to(pg_t *g, long long t)
{
    if (!g->started || !g->src->seek) return;
    if (t < 0) t = 0;
    g->src->seek(t);
    g->st.pos_ms = t;
    g->st.at_end = 0;
    if (t < g->day0 || t >= g->day1) day_set(g, midnight(t));
    view_follow(g, t, 0);
    lv_obj_invalidate(g->tl);
}

static void tl_press_cb(lv_event_t *e)
{
    pg_t *g = lv_event_get_user_data(e);
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *in = lv_indev_active();
    if (!in || lv_indev_get_type(in) != LV_INDEV_TYPE_POINTER) return;
    lv_point_t p;
    lv_indev_get_point(in, &p);
    lv_area_t a;
    lv_obj_get_coords(g->tl, &a);
    long long t = t_of(g, &a, p.x);
    if (code == LV_EVENT_PRESSED || code == LV_EVENT_PRESSING) {
        g->drag = 1;
        g->drag_ms = t;
        lv_obj_invalidate(g->tl);
    } else if (code == LV_EVENT_RELEASED) {
        g->drag = 0;
        seek_to(g, t);
    } else if (code == LV_EVENT_PRESS_LOST) {
        g->drag = 0;
        lv_obj_invalidate(g->tl);
    }
}

static void zoom_set(pg_t *g, int z)
{
    if (z < 0) z = 0;
    if (z >= Z_N) z = Z_N - 1;
    g->zoom = g_keep.zoom = z;
    for (int i = 0; i < Z_N; ++i) {
        if (i == z) lv_obj_add_state(g->zoom_btn[i], LV_STATE_CHECKED);
        else lv_obj_remove_state(g->zoom_btn[i], LV_STATE_CHECKED);
    }
    view_follow(g, g->started ? g->st.pos_ms : g->day0, 1);
    lv_obj_invalidate(g->tl);
}

static void zoom_cb(lv_event_t *e)
{
    pg_t *g = G;
    int z = (int)(intptr_t)lv_event_get_user_data(e);
    if (g) zoom_set(g, z);
}

/* ---- the transport --------------------------------------------------------------------- */

static void transport_sync(pg_t *g)
{
    char sp[24], t[64];
    speed_text(g->speed, sp, sizeof sp);
    /* Keyframes only, said: the picture jumps. */
    lv_label_set_text_fmt(g->speed_lbl, "%s%s", sp, g->speed < 0 || g->speed > 4 * UI_PLAY_Q ? " key" : "");
    lv_label_set_text(ui_btn_label(g->b_play), g->st.paused || !g->started ? LV_SYMBOL_PLAY : LV_SYMBOL_PAUSE);
    if (g->started) time_text(g->st.pos_ms, 1, t, sizeof t);
    else snprintf(t, sizeof t, "-");
    lv_label_set_text(g->time_lbl, t);
    lv_obj_t *st_dep[] = { g->b_back, g->b_fwd };
    for (int i = 0; i < 2; ++i) {
        if (g->started && g->st.paused) lv_obj_remove_state(st_dep[i], LV_STATE_DISABLED);
        else lv_obj_add_state(st_dep[i], LV_STATE_DISABLED);
    }
}

static void do_pause(pg_t *g, int on)
{
    if (!g->started || !g->src->pause) return;
    g->src->pause(on);
    g->st.paused = on;
    transport_sync(g);
}

static void do_speed(pg_t *g, int dir)
{
    g->speed = speed_step(g->speed, dir);
    if (g->started && g->src->speed) g->src->speed(g->speed);
    if (g->st.paused) do_pause(g, 0);
    transport_sync(g);
}

static void do_step(pg_t *g, int dir)
{
    if (!g->started || !g->src->step) return;
    g->src->step(dir);
    g->st.paused = 1;
    transport_sync(g);
}

static void do_snapshot(pg_t *g)
{
    if (!g->started || !g->src->snapshot) {
        ui_toast(UI_TOAST_WARN, "Snapshot: nothing playing");
        return;
    }
    g->snap_id = g->src->snapshot(g->cur);
    if (g->snap_id < 0) ui_toast(UI_TOAST_WARN, "Snapshot: busy, try again");
}

static void do_mark(pg_t *g, int out)
{
    if (!g->started) return;
    if (out) g->out_ms = g->st.pos_ms;
    else g->in_ms = g->st.pos_ms;
    if (g->in_ms && g->out_ms && g->out_ms < g->in_ms) {
        long long t = g->in_ms;
        g->in_ms = g->out_ms;
        g->out_ms = t;
    }
    lv_obj_invalidate(g->tl);
}

/* What Back up takes: the chosen tile's camera and stream, In..Out. */
static struct { int ch, stream; long long from, to; } g_bak;

static void backup_now(void *arg)
{
    (void)arg;
    ui_vbackup_range(g_bak.ch, g_bak.stream, (unsigned long long)g_bak.from * 1000,
                     (unsigned long long)g_bak.to * 1000, NULL);
}

/* In..Out of the chosen tile's camera to the backup jobs (BACKUP's
 * Jobs follows it), as the live view's Back up CAM n does. */
static void do_backup(pg_t *g)
{
    if (!ui_model()->vbackup) {
        ui_not_yet("Backing up a range from here");
        return;
    }
    if (!g->n || !g->in_ms || g->out_ms <= g->in_ms) {
        ui_toast(UI_TOAST_WARN, "Back up: mark In and Out on the timeline first");
        return;
    }
    g_bak.ch = g->sel[g->cur].ch;
    g_bak.stream = g->stream[g->cur];
    g_bak.from = g->in_ms;
    g_bak.to = g->out_ms;
    ui_with_perm(UI_PERM_BACKUP, backup_now, NULL);
}

/* The chosen tile's recorded sound on HDMI, or off: one at a time, as
 * live (the camera heard before is heard again when the page closes). */
static void do_audio(pg_t *g)
{
    if (!g->src->audio || !g->started || g->cur >= g->n) return;
    if (g->heard == g->cur) {
        g->src->audio(-1, 0);
        g->heard = -1;
        return;
    }
    if (g->cur < g->st.n && !g->st.t[g->cur].acodec[0]) {
        char name[40];
        ui_chan_ref(g->sel[g->cur].ch, name, sizeof name);
        ui_toast(UI_TOAST_WARN, "No sound recorded for %s here", name);
        return;
    }
    if (g->src->audio(g->cur, 1) < 0) ui_toast(UI_TOAST_WARN, "Sound: this recorder has no output for it");
    else g->heard = g->cur;
}

enum { ACT_PLAY = 1, ACT_SLOWER, ACT_FASTER, ACT_BACK, ACT_FWD, ACT_IN, ACT_OUT, ACT_SNAP, ACT_BACKUP, ACT_AUDIO };

static void act_cb(lv_event_t *e)
{
    pg_t *g = G;
    if (!g) return;
    switch ((int)(intptr_t)lv_event_get_user_data(e)) {
    case ACT_PLAY:
        if (!g->started) restart(g, g->st.pos_ms ? g->st.pos_ms : now_ms() - 300000);
        else do_pause(g, !g->st.paused);
        break;
    case ACT_SLOWER: do_speed(g, -1); break;
    case ACT_FASTER: do_speed(g, 1); break;
    case ACT_BACK: do_step(g, -1); break;
    case ACT_FWD: do_step(g, 1); break;
    case ACT_IN: do_mark(g, 0); break;
    case ACT_OUT: do_mark(g, 1); break;
    case ACT_SNAP: do_snapshot(g); break;
    case ACT_BACKUP: do_backup(g); break;
    case ACT_AUDIO: do_audio(g); break;
    }
}

/* ---- the cameras ----------------------------------------------------------------------- */

static const char *const k_pref_name[] = { "Auto", "Main", "Sub" };

static int sel_index(const pg_t *g, int ch)
{
    for (int i = 0; i < g->n; ++i)
        if (g->sel[i].ch == ch) return i;
    return -1;
}

static void cams_sync(pg_t *g)
{
    for (int k = 0; k < g->n_cams; ++k) {
        int i = sel_index(g, g->cam_ch[k]);
        if (i >= 0) lv_obj_add_state(g->cam_btn[k], LV_STATE_CHECKED);
        else lv_obj_remove_state(g->cam_btn[k], LV_STATE_CHECKED);
    }
    /* The stream playing is on its tile; here, what was chosen for the
     * chosen tile's camera. */
    if (g->b_stream) {
        char t[40];
        if (g->cur < g->n) {
            char cam[16];
            ui_chan_ref(g->sel[g->cur].ch, cam, sizeof cam);
            snprintf(t, sizeof t, "%s: %s", cam, k_pref_name[g->sel[g->cur].pref]);
        } else {
            snprintf(t, sizeof t, "%s", k_pref_name[PREF_AUTO]);
        }
        lv_label_set_text(ui_btn_label(g->b_stream), t);
    }
}

static void cam_cb(lv_event_t *e)
{
    pg_t *g = G;
    if (!g) return;
    int k = (int)(intptr_t)lv_event_get_user_data(e), ch = g->cam_ch[k], i = sel_index(g, ch);
    long long at = g->started ? g->st.pos_ms : now_ms() - 300000;
    if (i >= 0) {
        memmove(&g->sel[i], &g->sel[i + 1], (size_t)(g->n - i - 1) * sizeof g->sel[0]);
        --g->n;
    } else if (g->n >= UI_PLAY_MAX) {
        ui_toast(UI_TOAST_WARN, "At most %d cameras at once (the decoders)", UI_PLAY_MAX);
        cams_sync(g);
        return;
    } else {
        g->sel[g->n++] = (sel_t){ ch, PREF_AUTO };
    }
    restart(g, at);
    cams_sync(g);
    cal_marks(g);
    day_ask(g);
}

/* Stream: the chosen tile's camera's, Auto -> Main -> Sub. */
static void str_cb(lv_event_t *e)
{
    (void)e;
    pg_t *g = G;
    if (!g) return;
    int i = g->cur;
    if (i < 0 || i >= g->n) {
        ui_toast(UI_TOAST_WARN, "Choose a camera first");
        return;
    }
    g->sel[i].pref = (g->sel[i].pref + 1) % 3;
    restart(g, g->started ? g->st.pos_ms : now_ms() - 300000);
    cams_sync(g);
}

/* ---- the calendar's answers ------------------------------------------------------------- */

static void cal_day_cb(void *user, int y, int m, int d)
{
    pg_t *g = user;
    struct tm tm = { .tm_year = y - 1900, .tm_mon = m - 1, .tm_mday = d, .tm_isdst = -1 };
    long long day0 = (long long)mktime(&tm) * 1000;
    day_set(g, day0);
    /* From the day's start: the player goes on to its first video. */
    if (g->started) seek_to(g, day0);
    else if (g->n) restart(g, day0);
}

static void cal_month_cb(void *user, int y, int m)
{
    (void)y;
    (void)m;
    cal_marks(user);
}

/* ---- polling ----------------------------------------------------------------------------- */

static const char *state_word(int s)
{
    switch (s) {
    case UI_PLAY_T_READING: return "Loading...";
    case UI_PLAY_T_NONE: return "No recording";
    case UI_PLAY_T_NODEC: return "No decoder free";
    case UI_PLAY_T_OFFLINE: return "Disk offline";
    default: return "";
    }
}

/* ---- an event's pictures over the timeline ----------------------------------------------- */

#define CARD_FW  UI_PX(176)             /* the frame's room, 16:9 */
#define CARD_FH  UI_PX(99)
#define CARD_TW  UI_PX(72)              /* the target's */
#define HOVER_PX UI_PX(5)               /* a pointer this near an event's mark is on it */

static void card_hide(pg_t *g)
{
    if (!g->card) return;
    lv_obj_delete(g->card);
    g->card = NULL;
    g->card_img = 0;
    if (g->src->pictures_drop) g->src->pictures_drop();
}

/* The event under the pointer that the camera sent pictures with; NULL
 * none. *x: its mark's middle. */
static const ui_play_event_t *hovered(pg_t *g, int *x)
{
    lv_point_t p;
    lv_area_t a;
    if (!g->have_day || !ui_pointer(&p) || ui_popup_is_open()) return NULL;
    lv_obj_get_coords(g->tl, &a);
    if (p.x < tl_x0(&a) || p.x > a.x2 || p.y < a.y1 || p.y > a.y2) return NULL;
    int ry0, rh = tl_rows(g, &a, &ry0), row = rh > 0 && p.y >= ry0 ? (p.y - ry0) / rh : -1;
    if (row < 0 || row >= g->n) return NULL;
    const ui_play_event_t *best = NULL;
    int bd = HOVER_PX + 1;
    for (int j = 0; j < g->day->n_events; ++j) {
        const ui_play_event_t *ev = &g->day->ev[j];
        if (!ev->img || !ev->img_pics || ev->ch != g->sel[row].ch) continue;
        int xa = x_of(g, &a, ev->t_ms), xb = x_of(g, &a, ev->t_ms + ev->dur_ms);
        int d = p.x < xa ? xa - p.x : p.x > xb ? p.x - xb : 0;
        if (d < bd) {
            bd = d;
            best = ev;
            *x = (xa + xb) / 2;
        }
    }
    return best;
}

static void card_pic(pg_t *g, int k, lv_obj_t *parent, int w, int h, const char *key)
{
    lv_obj_t *box = lv_obj_create(parent);
    ui_plain(box);
    ui_inert(box);
    lv_obj_set_size(box, w, h);
    lv_obj_set_style_bg_color(box, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    g->card_pic[k] = lv_image_create(box);
    ui_inert(g->card_pic[k]);
    snprintf(g->card_key[k], sizeof g->card_key[k], "%s", key);
    g->card_done[k] = 0;
}

/* Show (or keep, or hide) the card of the event the pointer is on: its
 * frame and its target as the camera sent them, its time and kind. */
static void card_sync(pg_t *g)
{
    int x = 0;
    const ui_play_event_t *ev = g->src->picture ? hovered(g, &x) : NULL;
    if (!ev) {
        card_hide(g);
        return;
    }
    if (ev->img != g->card_img) {
        card_hide(g);
        g->card_img = ev->img;
        g->card = lv_obj_create(g->page->scr);
        ui_plain(g->card);
        ui_inert(g->card);
        lv_obj_add_style(g->card, &ui_st_panel, 0);
        lv_obj_set_style_pad_all(g->card, VG_SPACE_XS, 0);
        lv_obj_set_style_pad_row(g->card, VG_SPACE_XS, 0);
        lv_obj_set_size(g->card, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_layout(g->card, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(g->card, LV_FLEX_FLOW_COLUMN);
        lv_obj_t *row = lv_obj_create(g->card);
        ui_plain(row);
        ui_inert(row);
        lv_obj_set_size(row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_layout(row, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(row, VG_SPACE_XS, 0);
        char key[48];
        g->card_pic[0] = g->card_pic[1] = NULL;
        g->card_key[0][0] = g->card_key[1][0] = 0;
        if (ev->img_pics & UI_AI_PIC_FULL) {
            snprintf(key, sizeof key, "img:%llu:f", ev->img);
            card_pic(g, 0, row, CARD_FW, CARD_FH, key);
        }
        if (ev->img_pics & UI_AI_PIC_TARGET) {
            snprintf(key, sizeof key, "img:%llu:t", ev->img);
            card_pic(g, 1, row, ev->img_pics & UI_AI_PIC_FULL ? CARD_TW : CARD_FW, CARD_FH, key);
        }
        static const char *const kind[] = { "Motion", "Person", "Face", "Vehicle", "Line crossed", "Intrusion",
                                            "Video loss", "Tamper", "Alarm input", "Other", "Disk" };
        char cap[96], hm[16];
        hm_text(ev->t_ms, 1, hm, sizeof hm);
        if (ev->plate) snprintf(cap, sizeof cap, "%s   Plate %s", hm, ev->text[0] ? ev->text : "");
        else snprintf(cap, sizeof cap, "%s   %s", hm, ev->type >= 0 && ev->type <= 10 ? kind[ev->type] : "Event");
        ui_label(g->card, cap, VG_FONT_SM_LV, UI_C(TEXT));
        lv_obj_update_layout(g->card);
        int w = lv_obj_get_width(g->card), h = lv_obj_get_height(g->card);
        int cx = x - w / 2, sw = lv_display_get_horizontal_resolution(NULL);
        if (cx + w > sw - VG_SPACE_SM) cx = sw - VG_SPACE_SM - w;
        if (cx < VG_SPACE_SM) cx = VG_SPACE_SM;
        /* Over the video's bottom, above the transport: the timeline and
         * its buttons stay to be used. */
        lv_obj_set_pos(g->card, cx, TR_Y - h - VG_SPACE_XS);
        lv_obj_move_foreground(g->card);
    }
    for (int k = 0; k < 2; ++k) {
        if (!g->card_pic[k] || g->card_done[k]) continue;
        ui_pic_t p;
        lv_obj_t *box = lv_obj_get_parent(g->card_pic[k]);
        int rc = g->src->picture(g->card_key[k], lv_obj_get_width(box), lv_obj_get_height(box), &p);
        if (rc == 0) continue;
        g->card_done[k] = 1;
        if (rc < 0) continue;
        lv_image_dsc_t *d = &g->card_dsc[k];
        memset(d, 0, sizeof *d);
        d->header.magic = LV_IMAGE_HEADER_MAGIC;
        d->header.cf = LV_COLOR_FORMAT_XRGB8888;
        d->header.w = (uint32_t)p.w;
        d->header.h = (uint32_t)p.h;
        d->header.stride = (uint32_t)p.w * 4;
        d->data = (const uint8_t *)p.px;
        d->data_size = (uint32_t)(p.w * p.h * 4);
        lv_image_set_src(g->card_pic[k], d);
        lv_obj_center(g->card_pic[k]);
    }
}

int ui_play_card_shown(void) { return G && G->card != NULL; }

static void poll_cb(lv_timer_t *t)
{
    pg_t *g = lv_timer_get_user_data(t);
    card_sync(g);
    if (g->q_wait && g->src->day_result) {
        int r = g->src->day_result(g->q_id, g->day);
        if (r) {
            g->q_wait = 0;
            g->have_day = r > 0;
            cams_sync(g);
            lv_obj_invalidate(g->tl);
        }
    }
    /* Today grows while it is recorded. */
    if (!g->q_wait && g->n && now_ms() < g->day1 && (int32_t)(lv_tick_get() - g->q_due) >= 0) day_ask(g);
    if (!g->started || !g->src->status) {
        transport_sync(g);
        return;
    }
    long long before = g->st.pos_ms;
    g->src->status(&g->st);
    if (!g->st.running) g->started = 0;
    for (int i = 0; i < g->n && i < g->st.n; ++i) {
        const char *w = state_word(g->st.t[i].state);
        if (g->st.at_end && g->st.t[i].state == UI_PLAY_T_NONE) w = "End of the recordings";
        ui_outlined_set_text(g->tile_state[i], w);
        if (w[0]) lv_obj_remove_flag(g->tile_state[i], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(g->tile_state[i], LV_OBJ_FLAG_HIDDEN);
    }
    /* The sound: the tile heard says so, the button too. */
    if (g->st.audio_slot != g->heard) {
        g->heard = g->st.audio_slot;
        tile_names(g);
    }
    if (g->b_audio)
        lv_label_set_text(ui_btn_label(g->b_audio), g->heard >= 0 ? LV_SYMBOL_VOLUME_MAX : LV_SYMBOL_MUTE);
    /* A gap jumped: said for a moment. */
    if (g->st.gap_seq != g->gap_seen) {
        g->gap_seen = g->st.gap_seq;
        char b[32];
        hm_text(g->st.gap_to_ms, 1, b, sizeof b);
        char note[64];
        int off = 0;
        for (int i = 0; i < g->st.n; ++i) off |= g->st.t[i].state == UI_PLAY_T_OFFLINE;
        snprintf(note, sizeof note, "%s: on to %s", off ? "Disk offline" : "No recording", b);
        ui_outlined_set_text(g->note, note);
        lv_obj_remove_flag(g->note, LV_OBJ_FLAG_HIDDEN);
        g->gap_until = lv_tick_get() + GAP_NOTE_MS;
    } else if (!lv_obj_has_flag(g->note, LV_OBJ_FLAG_HIDDEN) && (int32_t)(lv_tick_get() - g->gap_until) >= 0) {
        lv_obj_add_flag(g->note, LV_OBJ_FLAG_HIDDEN);
    }
    /* The day follows the clock (played past midnight). */
    if (!g->drag && (g->st.pos_ms < g->day0 || g->st.pos_ms >= g->day1)) day_set(g, midnight(g->st.pos_ms));
    if (!g->drag) view_follow(g, g->st.pos_ms, 0);
    if (g->st.pos_ms != before || g->drag) lv_obj_invalidate(g->tl);
    if (g->snap_id > 0 && ui_model()->snapshot_result) {
        char msg[160];
        int r = ui_model()->snapshot_result(g->snap_id, msg, sizeof msg);
        if (r) {
            if (r > 0) ui_toast(UI_TOAST_OK, "Snapshot kept: %s", msg);
            else ui_toast(UI_TOAST_BAD, "Snapshot: %s", msg);
            g->snap_id = 0;
        }
    }
    transport_sync(g);
}

/* ---- keys ------------------------------------------------------------------------------- */

int ui_play_key(uint32_t key, unsigned mods)
{
    pg_t *g = G;
    if (!g || !ui_play_is_open()) return 0;
    lv_obj_t *foc = lv_group_get_focused(g->page->group);
    int arrows_taken = foc && foc != g->tl && lv_obj_has_flag(foc, UI_FLAG_ARROWS);
    long long pos = g->st.pos_ms;
    switch (key) {
    case ' ':
        if (!g->started) restart(g, pos ? pos : now_ms() - 300000);
        else do_pause(g, !g->st.paused);
        return 1;
    case LV_KEY_LEFT:
    case LV_KEY_RIGHT:
        if (arrows_taken) return 0;
        seek_to(g, pos + (key == LV_KEY_LEFT ? -1 : 1) * (mods & UI_MOD_SHIFT ? SEEK_BIG_S : SEEK_S) * 1000LL);
        return 1;
    case LV_KEY_UP:
    case LV_KEY_DOWN:
        if (foc != g->tl) return 0;
        zoom_set(g, g->zoom + (key == LV_KEY_UP ? 1 : -1));
        return 1;
    case '+':
    case '=':
        do_speed(g, 1);
        return 1;
    case '-':
    case '_':
        do_speed(g, -1);
        return 1;
    case LV_KEY_HOME:
        seek_to(g, g->day0);
        return 1;
    case LV_KEY_END: {
        /* The day's last video of any camera, else its end. */
        long long end = 0;
        for (int k = 0; g->have_day && k < g->day->n_ch; ++k)
            for (int s = 0; s < 2; ++s)
                if (g->day->n_spans[k][s] && g->day->spans[k][s][g->day->n_spans[k][s] - 1].to_ms > end)
                    end = g->day->spans[k][s][g->day->n_spans[k][s] - 1].to_ms;
        seek_to(g, (end ? end : g->day1) - 5000);
        return 1;
    }
    case UI_KEY_PGUP:
    case UI_KEY_PGDN: {
        long long d = day_add(g->day0, key == UI_KEY_PGUP ? -1 : 1);
        day_set(g, d);
        seek_to(g, d);
        return 1;
    }
    case ',':
    case '.':
        do_step(g, key == ',' ? -1 : 1);
        return 1;
    case 'i':
    case 'o':
        do_mark(g, key == 'o');
        return 1;
    case 's':
        do_snapshot(g);
        return 1;
    case 'a':
        do_audio(g);
        return 1;
    case 'z':
        zoom_set(g, (g->zoom + 1) % Z_N);
        return 1;
    }
    return 0;
}

int ui_play_wheel(int steps)
{
    pg_t *g = G;
    lv_point_t p;
    if (!g || !ui_play_is_open() || !ui_pointer(&p)) return 0;
    lv_area_t a;
    lv_obj_get_coords(g->tl, &a);
    if (p.x < a.x1 || p.x > a.x2 || p.y < a.y1 || p.y > a.y2) return 0;
    zoom_set(g, g->zoom + (steps > 0 ? 1 : -1));
    return 1;
}

/* ---- the page ---------------------------------------------------------------------------- */

static lv_obj_t *tbtn(lv_obj_t *row, lv_group_t *grp, const char *sym, const char *txt, int act, int w)
{
    lv_obj_t *b = ui_btn(row, sym, txt);
    if (w) lv_obj_set_width(b, UI_PX(w));
    lv_obj_set_height(b, TR_H - UI_PX(4));
    lv_obj_add_event_cb(b, act_cb, LV_EVENT_CLICKED, (void *)(intptr_t)act);
    lv_group_add_obj(grp, b);
    return b;
}

static void tile_cb(lv_event_t *e)
{
    pg_t *g = G;
    if (!g) return;
    g->cur = (int)(intptr_t)lv_event_get_user_data(e);
    for (int i = 0; i < UI_PLAY_MAX; ++i)
        lv_obj_set_style_border_width(g->tile[i], i == g->cur && g->n > 1 ? 2 : 0, 0);
    lv_obj_invalidate(g->tl);
    cams_sync(g);
}

static void page_closed(ui_page_t *p)
{
    pg_t *g = p->user;
    if (g->timer) lv_timer_delete(g->timer);
    if (g->src->pictures_drop) g->src->pictures_drop();
    /* The live view's decoders back whether anything played or not. */
    if (g->src->stop) g->src->stop();
    free(g->day);
    free(g);
    if (G == g) G = NULL;
    ui_live_tiles_again();
}

static void geo_set(void)
{
    int sw = lv_display_get_horizontal_resolution(NULL), sh = lv_display_get_vertical_resolution(NULL);
    GEO.sw = sw;
    GEO.vid_x = VG_SPACE_LG;
    GEO.vid_y = VG_SIZE_PAGE_HEADER + VG_SPACE_SM;
    GEO.side_w = UI_PX(352);            /* the calendar, eight camera squares a row */
    GEO.tl_h = UI_PX(101);
    GEO.vid_w = sw - 3 * VG_SPACE_LG - GEO.side_w;
    GEO.vid_h = sh - GEO.vid_y - VG_SPACE_SM - TR_H - VG_SPACE_XS - GEO.tl_h - VG_SPACE_SM;
    GEO.side_x = GEO.vid_x + GEO.vid_w + VG_SPACE_LG;
    GEO.tr_y = GEO.vid_y + GEO.vid_h + VG_SPACE_SM;
    GEO.tl_y = GEO.tr_y + TR_H + VG_SPACE_XS;
}

static void build(pg_t *g)
{
    geo_set();
    ui_page_t *p = g->page;
    /* The page lays itself out: no flex body, no scrolling. */
    lv_obj_set_layout(p->body, LV_LAYOUT_NONE);
    lv_obj_remove_flag(p->body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(p->body, 0, 0);
    hal_ui_hole(&g->hole, &g->hole_opa);

    lv_obj_t *scr = p->scr;
    g->video = lv_obj_create(scr);
    ui_plain(g->video);
    ui_inert(g->video);
    lv_obj_set_pos(g->video, VID_X, VID_Y);
    lv_obj_set_size(g->video, VID_W, VID_H);
    lv_obj_set_style_bg_color(g->video, g->hole, 0);
    lv_obj_set_style_bg_opa(g->video, g->hole_opa, 0);
    for (int i = 0; i < UI_PLAY_MAX; ++i) {
        lv_obj_t *t = lv_obj_create(g->video);
        ui_plain(t);
        lv_obj_add_flag(t, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_color(t, g->hole, 0);
        lv_obj_set_style_bg_opa(t, g->hole_opa, 0);
        lv_obj_set_style_border_color(t, UI_C(ACCENT), 0);
        lv_obj_set_style_border_width(t, 0, 0);
        lv_obj_add_event_cb(t, tile_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        g->tile[i] = t;
        g->tile_name[i] = ui_osd_text(t, VG_FONT_SM_LV, VG_COLOR_TEXT, UI_OSD_BOX);
        lv_obj_align(g->tile_name[i], LV_ALIGN_TOP_LEFT, VG_SPACE_SM, VG_SPACE_SM);
        g->tile_state[i] = ui_osd_text(t, VG_FONT_LG_LV, VG_COLOR_TEXT, UI_OSD_BOX);
        lv_obj_center(g->tile_state[i]);
        lv_obj_add_flag(g->tile_state[i], LV_OBJ_FLAG_HIDDEN);
    }
    g->empty = ui_label(g->video, "Choose the cameras to play on the right", VG_FONT_LG_LV, UI_C(TEXT2));
    lv_obj_center(g->empty);
    g->note = ui_osd_text(g->video, VG_FONT_MD_LV, VG_COLOR_WARN, UI_OSD_BOX);
    lv_obj_align(g->note, LV_ALIGN_BOTTOM_MID, 0, -VG_SPACE_LG);
    lv_obj_add_flag(g->note, LV_OBJ_FLAG_HIDDEN);

    /* The side: the calendar, the cameras. */
    lv_obj_t *side = lv_obj_create(scr);
    ui_plain(side);
    ui_ring_room(side);
    lv_obj_set_pos(side, SIDE_X, VID_Y);
    lv_obj_set_size(side, GEO.side_w, VID_H);
    lv_obj_set_layout(side, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(side, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(side, VG_SPACE_SM, 0);
    ui_cal_cb_t cb = { cal_day_cb, cal_month_cb, g };
    g->cal = ui_cal_create(side, p->group, 44, 30, &cb);
    ui_label(side, "Cameras (up to 4)", VG_FONT_SM_LV, UI_C(TEXT2));
    /* A square per channel, by its number, eight to a row; the channels
     * without a camera greyed. */
    g->cams = lv_obj_create(side);
    ui_plain(g->cams);
    ui_ring_room(g->cams);
    lv_obj_set_width(g->cams, LV_PCT(100));
    lv_obj_set_flex_grow(g->cams, 1);
    lv_obj_set_layout(g->cams, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(g->cams, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_row(g->cams, VG_SPACE_XS, 0);
    lv_obj_set_style_pad_column(g->cams, VG_SPACE_XS, 0);
    lv_obj_add_flag(g->cams, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(g->cams, LV_DIR_VER);
    ui_scrollbar(g->cams);
    int nch = ui_model()->channels < UI_MAX_CHANNELS ? ui_model()->channels : UI_MAX_CHANNELS;
    for (int ch = 0; ch < nch; ++ch) {
        char num[8];
        snprintf(num, sizeof num, "%d", ch + 1);
        lv_obj_t *b = ui_btn(g->cams, NULL, num);
        lv_obj_set_size(b, CAM_SQ, CAM_SQ_H);
        lv_obj_set_style_pad_hor(b, 0, 0);
        lv_obj_set_flex_align(b, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        if (!ui_channel(ch)->configured) {
            lv_obj_add_state(b, LV_STATE_DISABLED);
            continue;
        }
        int k = g->n_cams++;
        g->cam_ch[k] = ch;
        /* lit while chosen, under the pointer too */
        lv_obj_set_style_bg_color(b, UI_C(ACCENT), LV_STATE_CHECKED);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_STATE_CHECKED);
        lv_obj_set_style_bg_color(b, UI_C(ACCENT), LV_STATE_CHECKED | LV_STATE_HOVERED);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_STATE_CHECKED | LV_STATE_HOVERED);
        lv_obj_add_event_cb(b, cam_cb, LV_EVENT_CLICKED, (void *)(intptr_t)k);
        g->cam_btn[k] = b;
    }
    if (!g->n_cams) ui_label(g->cams, "No cameras", VG_FONT_MD_LV, UI_C(TEXT2));
    ui_gridnav(g->cams, LV_GRIDNAV_CTRL_ROLLOVER);
    lv_group_add_obj(p->group, g->cams);
    /* The stream of the chosen tile's camera. */
    lv_obj_t *srow = lv_obj_create(side);
    ui_plain(srow);
    ui_ring_room(srow);
    lv_obj_set_size(srow, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(srow, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(srow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(srow, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(srow, VG_SPACE_SM, 0);
    ui_label(srow, "Stream", VG_FONT_SM_LV, UI_C(TEXT2));
    g->b_stream = ui_btn(srow, NULL, "Auto");
    lv_obj_set_size(g->b_stream, UI_PX(140), UI_PX(32));
    lv_obj_add_event_cb(g->b_stream, str_cb, LV_EVENT_CLICKED, NULL);
    lv_group_add_obj(p->group, g->b_stream);

    /* The transport. */
    lv_obj_t *tr = lv_obj_create(scr);
    ui_plain(tr);
    ui_ring_room(tr);
    lv_obj_set_pos(tr, VID_X, TR_Y);
    lv_obj_set_size(tr, GEO.sw - 2 * VID_X, TR_H);
    lv_obj_set_layout(tr, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(tr, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(tr, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(tr, VG_SPACE_XS, 0);
    g->b_slower = tbtn(tr, p->group, LV_SYMBOL_LEFT LV_SYMBOL_LEFT, NULL, ACT_SLOWER, 52);
    g->b_back = tbtn(tr, p->group, LV_SYMBOL_PREV, NULL, ACT_BACK, 44);
    g->b_play = tbtn(tr, p->group, LV_SYMBOL_PAUSE, NULL, ACT_PLAY, 56);
    ui_btn_accent(g->b_play);
    g->b_fwd = tbtn(tr, p->group, LV_SYMBOL_NEXT, NULL, ACT_FWD, 44);
    g->b_faster = tbtn(tr, p->group, LV_SYMBOL_RIGHT LV_SYMBOL_RIGHT, NULL, ACT_FASTER, 52);
    g->speed_lbl = ui_label(tr, "1x", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_width(g->speed_lbl, UI_PX(76));
    lv_obj_set_style_text_align(g->speed_lbl, LV_TEXT_ALIGN_CENTER, 0);
    g->time_lbl = ui_label(tr, "", VG_FONT_LG_LV, UI_C(TEXT));
    ui_tnum(g->time_lbl);
    lv_obj_set_flex_grow(g->time_lbl, 1);
    for (int i = 0; i < Z_N; ++i) {
        lv_obj_t *b = ui_btn(tr, NULL, k_zoom_name[i]);
        lv_obj_set_size(b, UI_PX(50), TR_H - UI_PX(4));
        /* lit while chosen, under the pointer too */
        lv_obj_set_style_bg_color(b, UI_C(ACCENT), LV_STATE_CHECKED);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_STATE_CHECKED);
        lv_obj_set_style_bg_color(b, UI_C(ACCENT), LV_STATE_CHECKED | LV_STATE_HOVERED);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_STATE_CHECKED | LV_STATE_HOVERED);
        lv_obj_add_event_cb(b, zoom_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_group_add_obj(p->group, b);
        g->zoom_btn[i] = b;
    }
    g->b_in = tbtn(tr, p->group, NULL, "In", ACT_IN, 48);
    g->b_out = tbtn(tr, p->group, NULL, "Out", ACT_OUT, 52);
    g->b_snap = tbtn(tr, p->group, LV_SYMBOL_IMAGE, NULL, ACT_SNAP, 44);
    g->b_backup = tbtn(tr, p->group, LV_SYMBOL_DOWNLOAD, NULL, ACT_BACKUP, 44);
    if (g->src->audio) g->b_audio = tbtn(tr, p->group, LV_SYMBOL_MUTE, NULL, ACT_AUDIO, 44);
    if (!ui_model()->vbackup) lv_obj_set_style_text_color(g->b_backup, UI_C(TEXT2), 0);

    /* The timeline. */
    g->tl = lv_obj_create(scr);
    ui_plain(g->tl);
    lv_obj_add_style(g->tl, &ui_st_panel, 0);
    lv_obj_set_pos(g->tl, VID_X, TL_Y);
    lv_obj_set_size(g->tl, GEO.sw - 2 * VID_X, GEO.tl_h);
    lv_obj_add_flag(g->tl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(g->tl, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(g->tl, UI_FLAG_ARROWS);
    lv_obj_add_style(g->tl, &ui_st_focus, LV_STATE_FOCUS_KEY);
    lv_obj_add_event_cb(g->tl, tl_draw_cb, LV_EVENT_DRAW_MAIN, g);
    lv_obj_add_event_cb(g->tl, tl_press_cb, LV_EVENT_PRESSED, g);
    lv_obj_add_event_cb(g->tl, tl_press_cb, LV_EVENT_PRESSING, g);
    lv_obj_add_event_cb(g->tl, tl_press_cb, LV_EVENT_RELEASED, g);
    lv_obj_add_event_cb(g->tl, tl_press_cb, LV_EVENT_PRESS_LOST, g);
    lv_group_add_obj(p->group, g->tl);
}

/* What ui_play_open asked for (a login may come between). */
static struct { int ch; long long at; } g_req;

static void open_now(void *arg)
{
    (void)arg;
    const ui_play_src_t *src = g_src;
    int ch = g_req.ch;
    long long at = g_req.at;
    if (!src) {
        ui_not_yet("Playback");
        return;
    }
    char why[200] = "";
    if (src->available && !src->available(why, sizeof why)) {
        ui_toast(UI_TOAST_WARN, "Playback: %s", why[0] ? why : "no recordings");
        return;
    }
    if (G) return;                      /* one at a time */
    pg_t *g = calloc(1, sizeof *g);
    if (!g || !(g->day = calloc(1, sizeof *g->day))) {
        free(g);
        return;
    }
    ui_page_t *p = ui_page_push("Playback");
    if (!p) {
        free(g->day);
        free(g);
        return;
    }
    G = g;
    g->page = p;
    g->src = src;
    g->speed = UI_PLAY_Q;
    g->zoom = g_keep.zoom;
    g->heard = -1;
    p->user = g;
    p->on_close = page_closed;
    build(g);

    /* The cameras: the one asked for, else those of the last time, else the first. */
    if (ch >= 0) {
        g->sel[0] = (sel_t){ ch, PREF_AUTO };
        g->n = 1;
        for (int i = 0; i < g_keep.n; ++i)
            if (g_keep.sel[i].ch == ch) g->sel[0].pref = g_keep.sel[i].pref;
    } else if (g_keep.n) {
        g->n = 0;
        for (int i = 0; i < g_keep.n; ++i)
            for (int k = 0; k < g->n_cams; ++k)
                if (g->cam_ch[k] == g_keep.sel[i].ch) g->sel[g->n++] = g_keep.sel[i];
    }
    if (!g->n && g->n_cams) {
        g->sel[0] = (sel_t){ g->cam_ch[0], PREF_AUTO };
        g->n = 1;
    }
    if (!at) at = now_ms() - 300000;
    g->st.pos_ms = at;
    day_set(g, midnight(at));
    zoom_set(g, g->zoom);
    restart(g, at);
    cams_sync(g);
    transport_sync(g);
    g->timer = lv_timer_create(poll_cb, POLL_MS, g);
    ui_page_ready(p);
}

void ui_play_open(int ch, long long at_ms)
{
    g_req.ch = ch;
    g_req.at = at_ms;
    ui_with_perm(UI_PERM_PLAYBACK, open_now, NULL);
}
