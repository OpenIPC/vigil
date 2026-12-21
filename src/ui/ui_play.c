/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_play.c — PLAYBACK (ui_play.h): the video of as many cameras as the
 * Mode's budget plays at once, the calendar and the cameras to play, one
 * bar of controls and four rows of tracks.
 *
 *   +--------------------------------------------------------------------+
 *   | < Back  Playback                                             clock |
 *   +----------------------------------------------------+---------------+
 *   |                                                    | calendar      |
 *   |   video: 1 camera, or the live view's square grids | cameras       |
 *   |                                                    | event card    |
 *   +----------------------------------------------------+---------------+
 *   | > [] <| |< >| << >> 1x | spk --o-- | scissors | Auto | filter |    |
 *   |   snapshot 24h                                   2026-11-26 14:37 |
 *   | 1 ====green====[blue]=====[yellow]=====     |                       |
 *   | 2 ...  four rows (more cameras: All, then the chosen and two after) |
 *   +--------------------------------------------------------------------+
 *
 * The video tiles are holes in the UI layer the decoders show through
 * (hal_ui_hole), as the live view's. The state the page polls (100 ms)
 * is the source's: the clock, each camera's state, the day's spans and
 * events once its query is answered. One page at a time.
 */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "fonts/vg_fonts.h"
#include "hal_ui.h"
#include "icons.h"
#include "ui_app.h"
#include "ui_calendar.h"
#include "ui_layout.h"
#include "ui_play.h"
#include "ui_settings.h"
#include "ui_theme.h"
#include "ui_zoom.h"

/* Geometry: the video at the left, the panel (the calendar, the
 * cameras) at the right of it, as high; under both one bar of
 * controls and the four tracks, the whole width. The panel, the controls
 * and the tracks take their size at the UI's size (ui_scale.h), the video
 * the rest of the screen: 1033x567 at 1280x720 and 80 % (974x528 at
 * 100 %). Set by geo_set when the page is built. */
static struct {
    int vid_x, vid_y, vid_w, vid_h;
    int side_x, side_w;
    int tr_y, tl_y, tl_h, sw;
} GEO;
#define VID_X     GEO.vid_x
#define VID_Y     GEO.vid_y
#define VID_W     GEO.vid_w
#define VID_H     GEO.vid_h
#define TR_Y      GEO.tr_y
#define TR_H      VG_SIZE_BUTTON
#define TL_Y      GEO.tl_y
#define CAL_CELL_W 36                   /* the calendar's days at 100 %: as narrow as stays legible */
#define CAL_CELL_H 28
#define TL_NAMES  UI_PX(28)             /* the tracks' numbers */
#define TL_AXIS   UI_PX(18)
#define TL_ROW    UI_PX(14)             /* a track's bar: about half the rows before (26) */
#define TL_GAP    1
#define TL_ROWS   4                     /* the tracks' rows: a camera each, or All and three */
#define ROW_ALL   (-2)                  /* tl_row_track: the row of every camera together */
#define POLL_MS   100
#define DAY_REFRESH_MS 10000            /* today's spans grow while it is recorded */
#define GAP_NOTE_MS    2500
#define SEEK_S    10
#define SEEK_BIG_S 60
#define FRAG_BACK_MS 2000               /* Previous this soon after a start: the one before */

enum { PREF_AUTO, PREF_MAIN, PREF_SUB };
enum { Z_24H, Z_6H, Z_1H, Z_10M, Z_N };
static const long long k_zoom_ms[Z_N] = { 86400000LL, 6 * 3600000LL, 3600000LL, 600000LL };
static const char *const k_zoom_name[Z_N] = { "24h", "6h", "1h", "10m" };

/* The tracks' kinds: the filter's words and colours, in drawing order. */
static const char *const k_kind_name[UI_PLAY_K_N] = { "Recording", "Alarm", "Motion", "Vehicle", "Human", "Animal" };
static const uint32_t k_kind_rgb[UI_PLAY_K_N] = { VG_COLOR_REC,           VG_COLOR_TRACK_ALARM, VG_COLOR_TRACK_MOTION,
                                                  VG_COLOR_TRACK_VEHICLE, VG_COLOR_TRACK_HUMAN, VG_COLOR_TRACK_ANIMAL };

typedef struct {
    int ch;
    int pref;                           /* PREF_* */
} sel_t;

/* What was chosen, kept for the next opening (the sound is muted at each). */
static struct {
    int      n;
    sel_t    sel[UI_PLAY_MAX];
    int      zoom;
    unsigned filter;                    /* bit UI_PLAY_K_*: shown on the tracks */
    int      volume;
} g_keep = { .zoom = Z_24H, .filter = UI_PLAY_K_ALL, .volume = 80 };

static const ui_play_src_t *g_src;

typedef struct {
    ui_page_t     *page;
    const ui_play_src_t *src;
    int            n;
    sel_t          sel[UI_PLAY_MAX];
    int            want[UI_PLAY_MAX];   /* the stream each is asked for: 0, 1, UI_PLAY_AUTO */
    int            stream[UI_PLAY_MAX]; /* the stream each plays now (Auto: as the player said) */
    int            speed, started;
    int            cur;                 /* the chosen tile: Snapshot, Stream, the sound, Save */
    /* the day on the tracks */
    long long      day0, day1;          /* local midnights */
    unsigned       q_id;
    int            q_wait;
    uint32_t       q_due;               /* lv_tick when today's spans are asked for again */
    ui_play_day_t *day;
    int            have_day;
    /* the tracks' window */
    int            zoom;
    long long      view0, view_len;
    int            drag;
    long long      drag_ms;
    long long      in_ms, out_ms;       /* the scissors' start and end; 0 not set */
    ui_play_status_t st;
    unsigned       gap_seen;
    uint32_t       gap_until;
    int            snap_id;
    int            heard;               /* the tile whose sound plays, -1 muted (as the source said) */
    /* A tile double-clicked: its camera's main stream alone at the same
     * moment; the cameras before kept to come back to (a double-click or
     * Back). */
    int            solo, solo_n, solo_cur;
    sel_t          solo_sel[UI_PLAY_MAX];
    uint32_t       click_ms;
    int            click_tile;
    int            rate_told;           /* the keyframes for the decoder's rate said */
    /* What the Mode's budget plays at once (ui_play_src_t.limits): from
     * the main streams, from the sub-streams (more than lim_main: every
     * camera Auto, its sub-stream where it has one). */
    int            lim_main, lim_sub;
    /* the All row's recording: every camera's spans, both streams, merged */
    ui_play_span_t *all;
    int            n_all;
    /* widgets */
    lv_obj_t      *video, *tile[UI_PLAY_MAX], *tile_state[UI_PLAY_MAX];
    ui_zoom_t      zoom_t[UI_PLAY_MAX];   /* each tile's digital zoom (obj NULL: none offered) */
    lv_obj_t      *note, *empty;
    ui_cal_t      *cal;                 /* the calendar, in the panel at the right */
    lv_obj_t      *cams, *cams_box;  /* the squares; them with their heading */
    int            n_cams;
    int            cam_ch[UI_MAX_CHANNELS];
    lv_obj_t      *cam_btn[UI_MAX_CHANNELS];
    lv_obj_t      *b_play, *b_stop, *b_rev, *b_prev, *b_next, *b_slower, *b_faster, *speed_lbl;
    lv_obj_t      *b_mute, *vol;
    lv_obj_t      *b_scis, *scis, *ta_in, *ta_out, *b_save;
    lv_obj_t      *b_stream, *b_files, *b_filter, *filter_lbl, *b_snap, *b_zoom, *date_lbl;
    lv_obj_t      *filter_row[UI_PLAY_K_N + 1];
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
    /* Lost things: a box drawn on the chosen tile, its search's panel */
    lv_obj_t      *b_lost;
    int            lost_mode;           /* LM_* */
    int            lost_slot, lost_ch;
    long long      lost_at_ms;
    lv_obj_t      *lost_catch, *lost_box, *lost_hint;
    lv_point_t     lost_down;
    ui_rect_t      lost_rect;           /* tile pixels */
    int            lost_drag;
    lv_obj_t      *lost_panel, *lost_title, *lost_lbl, *lost_btns, *lost_list;
    ui_lost_t      lost;                /* the search as last read */
    uint32_t       lost_next;
    int            lost_built_n, lost_built_state;
    lv_obj_t      *lost_pic[UI_LOST_MAX][2];
    lv_image_dsc_t lost_dsc[UI_LOST_MAX][2];
    char           lost_key[UI_LOST_MAX][2][48];
    int            lost_done[UI_LOST_MAX][2];
} pg_t;

static pg_t *G;

/* Lost things: drawing the box, choosing what to search, the panel. */
enum { LM_NONE, LM_DRAW, LM_RANGE, LM_PANEL };
static void lost_sync(pg_t *g);
static void lost_close(pg_t *g);
static void lost_disable(pg_t *g);
static void lost_layout_changed(pg_t *g);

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

/* "HH:MM[:SS]" (any separators), or "HHMM[SS]", on day `day0`: Unix ms,
 * or -1. */
static long long parse_hms(const char *s, long long day0)
{
    int v[3] = { 0, 0, 0 }, groups = 0, len[3] = { 0, 0, 0 }, in = 0;
    for (; *s; ++s) {
        if (*s < '0' || *s > '9') {
            in = 0;
            continue;
        }
        if (!in && groups++ == 3) return -1;
        in = 1;
        if (++len[groups - 1] > 6) return -1;
        v[groups - 1] = v[groups - 1] * 10 + (*s - '0');
    }
    if (!groups) return -1;
    if (groups == 1 && (len[0] == 4 || len[0] == 6)) {      /* HHMM, HHMMSS */
        int x = v[0];
        if (len[0] == 6) {
            v[2] = x % 100;
            x /= 100;
        }
        v[1] = x % 100;
        v[0] = x / 100;
    } else if (groups == 1 && len[0] > 2) {
        return -1;
    }
    if (v[0] > 23 || v[1] > 59 || v[2] > 59) return -1;
    return day0 + ((long long)v[0] * 3600 + v[1] * 60 + v[2]) * 1000;
}

/* ---- speeds ------------------------------------------------------------------------------ */

/* Forward, in quarters (playback.h's play_speeds): 1/4x .. 4x every
 * picture, 8x .. 64x every picture while the decoder keeps up, 128x
 * keyframes. Backwards the same from 1x, keyframes. */
static const int k_mag[] = { 1, 2, 4, 8, 16, 32, 64, 128, 256, 512 };
#define N_MAG   (int)(sizeof k_mag / sizeof k_mag[0])
#define REV_MIN 2                       /* backwards from 1x (k_mag[2]) */

static int speed_step(int speed, int dir)
{
    int a = speed < 0 ? -speed : speed, i = 0;
    while (i < N_MAG - 1 && k_mag[i] < a) ++i;
    i += dir;
    int lo = speed < 0 ? REV_MIN : 0;
    if (i < lo) i = lo;
    if (i >= N_MAG) i = N_MAG - 1;
    return speed < 0 ? -k_mag[i] : k_mag[i];
}

static void speed_text(int speed, char *out, size_t cap)
{
    int a = speed < 0 ? -speed : speed;
    const char *sign = speed < 0 ? "-" : "";
    if (a % UI_PLAY_Q == 0) snprintf(out, cap, "%s%dx", sign, a / UI_PLAY_Q);
    else snprintf(out, cap, "%s1/%dx", sign, UI_PLAY_Q / a);
}

/* ---- the tracks ---------------------------------------------------------------------- */

/* The Mode's budget plays lim_main cameras from their main streams: Auto
 * is the main stream while the cameras are no more, else the player's
 * Auto (UI_PLAY_AUTO: the sub-stream where it has video at the clock, a
 * fraction of the decoding; the main one where only that has). Main
 * chosen counts against lim_main, the first ones chosen keeping it. The
 * speed never changes the stream: a fast speed plays the same stream,
 * every picture or keyframes (playback.h). */
static int stream_for(const pg_t *g, int i)
{
    const sel_t *s = &g->sel[i];
    if (s->pref == PREF_SUB) return 1;
    if (g->n <= g->lim_main) return 0;
    if (s->pref == PREF_MAIN) {
        int mains = 0;
        for (int k = 0; k < i; ++k) mains += g->sel[k].pref == PREF_MAIN;
        if (mains < g->lim_main) return 0;
    }
    return UI_PLAY_AUTO;
}

/* Tracks chosen Main (another one too: `extra`) the Mode's budget plays. */
static int mains_fit(const pg_t *g, int extra)
{
    if (g->n <= g->lim_main) return 1;
    int mains = extra;
    for (int k = 0; k < g->n; ++k) mains += g->sel[k].pref == PREF_MAIN;
    return mains <= g->lim_main;
}

/* Whether track i plays (or may play) stream s. */
static int plays(const pg_t *g, int i, int s) { return g->want[i] == UI_PLAY_AUTO || g->stream[i] == s; }

/* Every tile at 1x, its selection dropped: before the tiles move, the
 * cameras change, or the decoders go back to the live view. */
static void zoom_reset_all(pg_t *g)
{
    for (int i = 0; i < UI_PLAY_MAX; ++i)
        if (g->zoom_t[i].obj) ui_zoom_reset(&g->zoom_t[i]);
}

static void tiles_place(pg_t *g)
{
    zoom_reset_all(g);
    ui_rect_t r[UI_PLAY_MAX];
    memset(r, 0, sizeof r);
    /* the live view's grids (ui_layout.h): 2x2 up to 4, 3x3 up to 9, 2+8
     * for 10, 4x4 up to 16, ... */
    static const int k_grow[] = { 1, 4, 9, 10, 16, 25, 36 };
    int layout = 36;
    for (size_t k = 0; k < sizeof k_grow / sizeof k_grow[0]; ++k)
        if (k_grow[k] >= g->n) {
            layout = k_grow[k];
            break;
        }
    /* the cells on a virtual area every grid up to 6 x 6 divides exactly
     * (the live view's 16-pixel edges are the screen's, not this area's),
     * scaled to the video's: a grid's tiles equal, edge to edge */
    enum { VW = 11520, VH = 1440 };
    ui_cell_t cells[UI_LAYOUT_MAX];
    int nc = g->n ? ui_layout_cells(VW, VH, layout, 0, g->n, cells) : 0;
    for (int i = 0; i < UI_PLAY_MAX; ++i) {
        lv_obj_t *t = g->tile[i];
        if (i >= g->n || i >= nc) {
            lv_obj_add_flag(t, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_remove_flag(t, LV_OBJ_FLAG_HIDDEN);
        int x0 = cells[i].x * VID_W / VW, x1 = (cells[i].x + cells[i].w) * VID_W / VW;
        int y0 = cells[i].y * VID_H / VH, y1 = (cells[i].y + cells[i].h) * VID_H / VH;
        r[i] = (ui_rect_t){ VID_X + x0, VID_Y + y0, x1 - x0, y1 - y0 };
        /* the state's words as large as the tile takes: by its share of the
         * width (a quarter or less small, a third medium, larger large) */
        const lv_font_t *sf = cells[i].w * 4 <= VW ? VG_FONT_SM_LV : cells[i].w * 3 <= VW ? VG_FONT_MD_LV
                                                                                       : VG_FONT_LG_LV;
        lv_obj_set_style_text_font(g->tile_state[i], sf, 0);
        lv_obj_set_pos(t, r[i].x - VID_X, r[i].y - VID_Y);
        lv_obj_set_size(t, r[i].w, r[i].h);
        lv_obj_set_style_border_width(t, i == g->cur && g->n > 1 ? 2 : 0, 0);
        g->zoom_t[i].select = g->n == 1;          /* an area drawn: one camera's view */
    }
    if (g->n) lv_obj_add_flag(g->empty, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_remove_flag(g->empty, LV_OBJ_FLAG_HIDDEN);
    if (g->src->tiles) g->src->tiles(r, g->n);
}

static void cams_sync(pg_t *g);

/* Play the chosen cameras from `at` (the clock kept, paused or not). */
static void restart(pg_t *g, long long at)
{
    lost_layout_changed(g);
    for (int i = 0; i < g->n; ++i) {
        g->want[i] = stream_for(g, i);
        /* Auto: what it plays is said by the player once it shows a picture */
        if (g->want[i] != UI_PLAY_AUTO) g->stream[i] = g->want[i];
    }
    if (g->cur >= g->n) g->cur = 0;
    tiles_place(g);
    if (!g->solo) {                     /* the cameras chosen, not one opened alone */
        g_keep.n = g->n;
        memcpy(g_keep.sel, g->sel, sizeof g->sel);
    }
    if (!g->n) {
        if (g->started && g->src->stop) g->src->stop();
        g->started = 0;
        return;
    }
    ui_play_track_t tr[UI_PLAY_MAX];
    for (int i = 0; i < g->n; ++i) tr[i] = (ui_play_track_t){ g->sel[i].ch, g->want[i] };
    int paused = g->started ? g->st.paused : 0;
    if (g->src->start && g->src->start(tr, g->n, at, g->speed, paused) == 0) g->started = 1;
    g->st.pos_ms = at;
    g->st.paused = paused;
}

/* ---- the day ------------------------------------------------------------------------- */

static uint64_t sel_mask(const pg_t *g)
{
    uint64_t m = 0;
    for (int i = 0; i < g->n; ++i) m |= 1ull << g->sel[i].ch;
    if (!m)
        for (int i = 0; i < g->n_cams; ++i) m |= 1ull << g->cam_ch[i];
    return m;
}

static void cal_marks(pg_t *g)
{
    if (!g->cal) return;
    int y, m;
    ui_cal_month(g->cal, &y, &m);
    uint32_t mask = 0;
    if (g->src->days) g->src->days(sel_mask(g), -1, y, m, &mask);
    ui_cal_marks(g->cal, mask);
}

static void cal_show(pg_t *g)
{
    if (!g->cal) return;
    long ymd = ymd_of(g->day0);
    ui_cal_show(g->cal, (int)(ymd / 10000), (int)(ymd / 100 % 100));
    ui_cal_select(g->cal, ymd, ymd);
    ui_cal_today(g->cal, ymd_of(now_ms()));
    cal_marks(g);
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

/* Show day `day0` (a local midnight) on the tracks. */
static void day_set(pg_t *g, long long day0)
{
    g->day0 = day0;
    g->day1 = day_add(day0, 1);
    cal_show(g);
    view_follow(g, g->st.pos_ms, 1);
    day_ask(g);
}

void ui_play_day_copy(ui_play_day_t *dst, const ui_play_day_t *src)
{
    int n = src->n_ch < 0 ? 0 : src->n_ch > UI_PLAY_MAX ? UI_PLAY_MAX : src->n_ch;
    memcpy(dst, src, offsetof(ui_play_day_t, cam));
    memcpy(dst->cam, src->cam, (size_t)n * sizeof src->cam[0]);
}

static int span_cmp(const void *a, const void *b)
{
    const ui_play_span_t *x = a, *y = b;
    return x->from_ms < y->from_ms ? -1 : x->from_ms > y->from_ms;
}

/* The All row's recording: every camera's spans of either stream, sorted
 * and merged, drawn once rather than a bar per camera over each other. */
static void all_merge(pg_t *g)
{
    free(g->all);
    g->all = NULL;
    g->n_all = 0;
    if (!g->have_day) return;
    int n = 0;
    for (int k = 0; k < g->day->n_ch; ++k) n += g->day->cam[k].n_spans[0] + g->day->cam[k].n_spans[1];
    if (!n || !(g->all = malloc((size_t)n * sizeof *g->all))) return;
    for (int k = 0, j = 0; k < g->day->n_ch; ++k)
        for (int st = 0; st < 2; ++st) {
            memcpy(g->all + j, g->day->cam[k].spans[st], (size_t)g->day->cam[k].n_spans[st] * sizeof *g->all);
            j += g->day->cam[k].n_spans[st];
        }
    qsort(g->all, (size_t)n, sizeof *g->all, span_cmp);
    int m = 0;
    for (int i = 1; i < n; ++i) {
        if (g->all[i].from_ms <= g->all[m].to_ms) {
            if (g->all[i].to_ms > g->all[m].to_ms) g->all[m].to_ms = g->all[i].to_ms;
        } else {
            g->all[++m] = g->all[i];
        }
    }
    g->n_all = m + 1;
}

/* The track a row of the timeline shows: its index in sel, ROW_ALL, or -1
 * none. Up to TL_ROWS cameras a row each; more, the first row all of
 * them, then the chosen tile's and those after it. */
static int tl_row_track(const pg_t *g, int row)
{
    if (row < 0 || row >= TL_ROWS) return -1;
    if (g->n <= TL_ROWS) return row < g->n ? row : -1;
    if (row == 0) return ROW_ALL;
    int w0 = g->cur > g->n - (TL_ROWS - 1) ? g->n - (TL_ROWS - 1) : g->cur;
    return w0 + row - 1;
}

/* The camera of an event is one played. */
static int ev_played(const pg_t *g, const ui_play_event_t *ev)
{
    if (ev->ch < 0) return 1;
    for (int i = 0; i < g->n; ++i)
        if (g->sel[i].ch == ev->ch) return 1;
    return 0;
}

/* The day's data of track `i`'s camera: its index in g->day, -1 none. */
static int day_k(const pg_t *g, int i)
{
    if (!g->have_day || i < 0 || i >= g->n) return -1;
    for (int j = 0; j < g->day->n_ch; ++j)
        if (g->day->ch[j] == g->sel[i].ch) return j;
    return -1;
}

/* ---- the tracks ------------------------------------------------------------------------ */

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

static void text_in(lv_layer_t *layer, const lv_font_t *f, int x, int y, int w, const char *s, lv_color_t c,
                    lv_text_align_t align)
{
    lv_draw_label_dsc_t d;
    lv_draw_label_dsc_init(&d);
    d.color = c;
    d.font = f;
    d.text = s;
    d.text_local = 1;
    d.align = align;
    lv_area_t a = { x, y, x + w - 1, y + lv_font_get_line_height(f) };
    lv_draw_label(layer, &d, &a);
}

static void text(lv_layer_t *layer, int x, int y, int w, const char *s, lv_color_t c, lv_text_align_t align)
{
    text_in(layer, VG_FONT_SM_LV, x, y, w, s, c, align);
}

/* The tracks' numbers: a font no taller than a track. */
static const lv_font_t *num_font(void) { return ui_scale_pct >= 100 ? &vg_font_12 : &vg_font_10; }

/* The axis' ticks: the step between labelled ones and between plain ones. */
static void axis_steps(long long len, long long *label, long long *tick)
{
    if (len > 12 * 3600000LL) *label = 2 * 3600000LL, *tick = 3600000LL;
    else if (len > 2 * 3600000LL) *label = 3600000LL, *tick = 900000LL;
    else if (len > 1800000LL) *label = 600000LL, *tick = 300000LL;
    else *label = 60000LL, *tick = 30000LL;
}

/* The first track's top; each is TL_ROW high, TL_GAP apart. */
static int tl_ry0(const lv_area_t *a) { return a->y1 + TL_AXIS + 2; }
#define ROW_Y(ry0, i) ((ry0) + (i) * (TL_ROW + TL_GAP))

/* [from, to) on a bar from x0 to x1 showing [v0, v0 + len), rows y0..y1:
 * clipped to the view, at least 2 px wide. */
static void bar(lv_layer_t *layer, int x0, int x1, int y0, int y1, long long v0, long long len, long long from,
                long long to, lv_color_t c, lv_opa_t opa)
{
    long long v1 = v0 + len;
    if (to < v0 || from > v1 || len <= 0) return;
    int xa = x0 + (int)(((from > v0 ? from : v0) - v0) * (x1 - x0) / len);
    int xb = x0 + (int)(((to < v1 ? to : v1) - v0) * (x1 - x0) / len);
    if (xb < xa + 1) xb = xa + 1;
    rect(layer, xa, y0, xb, y1, c, opa);
}

void ui_play_track_draw(lv_layer_t *layer, int x0, int x1, int y0, int y1, long long v0, long long len,
                        const ui_play_day_t *day, int k, int stream, unsigned filter)
{
    int s = stream ? 1 : 0;
    if (filter & 1u << UI_PLAY_K_REC) {
        /* The other stream's video dim under this one's: where Main (or
         * Sub) would play what this one has not. Auto plays both. */
        for (int j = 0; j < day->cam[k].n_spans[!s]; ++j)
            bar(layer, x0, x1, y0, y1, v0, len, day->cam[k].spans[!s][j].from_ms, day->cam[k].spans[!s][j].to_ms, UI_C(REC),
                stream == UI_PLAY_AUTO ? LV_OPA_COVER : LV_OPA_40);
        for (int j = 0; j < day->cam[k].n_spans[s]; ++j)
            bar(layer, x0, x1, y0, y1, v0, len, day->cam[k].spans[s][j].from_ms, day->cam[k].spans[s][j].to_ms, UI_C(REC),
                LV_OPA_COVER);
    }
    for (int kind = UI_PLAY_K_ALARM; kind < UI_PLAY_K_N; ++kind) {
        if (!(filter & 1u << kind)) continue;
        for (int j = 0; j < day->n_events; ++j) {
            const ui_play_event_t *ev = &day->ev[j];
            if (ev->kind != kind || (ev->ch != day->ch[k] && ev->ch >= 0)) continue;
            bar(layer, x0, x1, y0, y1, v0, len, ev->t_ms, ev->t_ms + ev->dur_ms, lv_color_hex(k_kind_rgb[kind]),
                LV_OPA_COVER);
        }
    }
}

static void tl_draw_cb(lv_event_t *e)
{
    pg_t *g = lv_event_get_user_data(e);
    lv_obj_t *o = lv_event_get_target(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    int x0 = tl_x0(&a), x1 = x0 + tl_w(&a);
    int ry0 = tl_ry0(&a), ry1 = ROW_Y(ry0, TL_ROWS) - TL_GAP;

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

    /* Four rows, one bar each: the recording, then the events' kinds
     * over it in their order (k_kind_rgb), those the filter shows. */
    unsigned f = g_keep.filter;
    for (int row = 0; row < TL_ROWS; ++row) {
        int y = ROW_Y(ry0, row), i = tl_row_track(g, row);
        rect(layer, x0, y, x1, y + TL_ROW - 1, UI_C(PANEL2), LV_OPA_COVER);
        if (i == ROW_ALL) {
            const lv_font_t *nf = num_font();
            text_in(layer, nf, a.x1 + UI_PX(2), y + (TL_ROW - lv_font_get_line_height(nf)) / 2, TL_NAMES - UI_PX(2),
                    "All", UI_C(TEXT2), LV_TEXT_ALIGN_CENTER);
            if (!g->have_day) continue;
            if (f & 1u << UI_PLAY_K_REC)
                for (int j = 0; j < g->n_all; ++j)
                    bar(layer, x0, x1, y, y + TL_ROW - 1, g->view0, g->view_len, g->all[j].from_ms, g->all[j].to_ms,
                        UI_C(REC), LV_OPA_COVER);
            /* every camera's events: one mark a pixel column a kind (36
             * cameras' marks would draw thousands of rects a frame) */
            for (int kind = UI_PLAY_K_ALARM; kind < UI_PLAY_K_N; ++kind) {
                if (!(f & 1u << kind)) continue;
                int last = -1;
                for (int j = 0; j < g->day->n_events; ++j) {
                    const ui_play_event_t *ev = &g->day->ev[j];
                    if (ev->kind != kind || !ev_played(g, ev)) continue;
                    if (ev->t_ms + ev->dur_ms < g->view0 || ev->t_ms > g->view0 + g->view_len) continue;
                    int xe = x_of(g, &a, ev->t_ms);
                    if (xe == last && ev->dur_ms * (long long)(x1 - x0) < g->view_len) continue;
                    last = xe;
                    bar(layer, x0, x1, y, y + TL_ROW - 1, g->view0, g->view_len, ev->t_ms, ev->t_ms + ev->dur_ms,
                        lv_color_hex(k_kind_rgb[kind]), LV_OPA_COVER);
                }
            }
            continue;
        }
        if (i < 0) continue;
        char num[16];
        snprintf(num, sizeof num, "%d", g->sel[i].ch + 1);
        if (i == g->cur && g->n > 1) rect(layer, a.x1 + 1, y, a.x1 + UI_PX(3), y + TL_ROW - 1, UI_C(ACCENT), LV_OPA_COVER);
        const lv_font_t *nf = num_font();
        text_in(layer, nf, a.x1 + UI_PX(4), y + (TL_ROW - lv_font_get_line_height(nf)) / 2, TL_NAMES - UI_PX(6), num,
                i == g->cur ? UI_C(TEXT) : UI_C(TEXT2), LV_TEXT_ALIGN_CENTER);
        int k = day_k(g, i);
        if (k >= 0)
            ui_play_track_draw(layer, x0, x1, y, y + TL_ROW - 1, g->view0, g->view_len, g->day, k, g->want[i], f);
    }
    if (!g->n) text(layer, x0, ry0 + 2, x1 - x0, "Choose the cameras to play at the top", UI_C(TEXT2),
                    LV_TEXT_ALIGN_CENTER);

    /* lost things: where the box changed, on its camera's row */
    if (g->lost_mode == LM_PANEL)
        for (int row = 0; row < TL_ROWS; ++row) {
            int i = tl_row_track(g, row), y = ROW_Y(ry0, row);
            if (i != ROW_ALL && (i < 0 || g->sel[i].ch != g->lost.ch)) continue;
            for (int k = 0; k < g->lost.n; ++k) {
                long long t = g->lost.c[k].after_ms;
                if (t < g->view0 || t > g->view0 + g->view_len) continue;
                int x = x_of(g, &a, t);
                rect(layer, x - 1, y - 2, x + 1, y + TL_ROW + 1, UI_C(WARN), LV_OPA_COVER);
            }
        }

    /* the scissors' start and end */
    if (g->in_ms && g->out_ms > g->in_ms) {
        int xa = x_of(g, &a, g->in_ms < g->view0 ? g->view0 : g->in_ms);
        int xb = x_of(g, &a, g->out_ms > g->view0 + g->view_len ? g->view0 + g->view_len : g->out_ms);
        rect(layer, xa, ry0, xb, ry1, UI_C(ACCENT), LV_OPA_30);
    }
    if (g->in_ms && g->in_ms >= g->view0 && g->in_ms <= g->view0 + g->view_len) {
        int x = x_of(g, &a, g->in_ms);
        rect(layer, x, ry0 - 2, x + 1, ry1 + 1, UI_C(ACCENT), LV_OPA_COVER);
    }
    if (g->out_ms && g->out_ms >= g->view0 && g->out_ms <= g->view0 + g->view_len) {
        int x = x_of(g, &a, g->out_ms);
        rect(layer, x - 1, ry0 - 2, x, ry1 + 1, UI_C(ACCENT), LV_OPA_COVER);
    }

    /* the playhead across the four, and where a drag would take it */
    long long ph = g->st.pos_ms;
    if (g->started && ph >= g->view0 && ph <= g->view0 + g->view_len) {
        int x = x_of(g, &a, ph);
        rect(layer, x - 1, a.y1 + TL_AXIS - UI_PX(8), x, ry1, UI_C(PLAYHEAD), LV_OPA_COVER);
    }
    if (g->drag) {
        int x = x_of(g, &a, g->drag_ms);
        rect(layer, x, a.y1 + TL_AXIS - UI_PX(8), x, ry1, UI_C(ACCENT), LV_OPA_COVER);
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

static void choose_tile(pg_t *g, int i);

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
    /* On a track's number: that tile chosen. */
    if (p.x < tl_x0(&a) && !g->drag) {
        int ry0 = tl_ry0(&a), row = p.y >= ry0 ? (p.y - ry0) / (TL_ROW + TL_GAP) : -1;
        int i = tl_row_track(g, row);
        if (code == LV_EVENT_RELEASED && i >= 0) choose_tile(g, i);
        return;
    }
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
    char t[24];
    snprintf(t, sizeof t, "%s " LV_SYMBOL_DOWN, k_zoom_name[z]);
    lv_label_set_text(ui_btn_label(g->b_zoom), t);
    view_follow(g, g->started ? g->st.pos_ms : g->day0, 1);
    lv_obj_invalidate(g->tl);
}

/* ---- the controls ---------------------------------------------------------------------- */

static void icon_set(lv_obj_t *btn, const lv_image_dsc_t *img)
{
    lv_obj_t *i = lv_obj_get_child(btn, 0);
    if (i && lv_obj_check_type(i, &lv_image_class)) lv_image_set_src(i, ui_icon_at(img, ui_scale_pct));
}

static void on_off(lv_obj_t *o, int on)
{
    if (on) lv_obj_add_state(o, LV_STATE_CHECKED);
    else lv_obj_remove_state(o, LV_STATE_CHECKED);
}

static void scis_sync(pg_t *g)
{
    char b[16];
    if (g->in_ms) hm_text(g->in_ms, 1, b, sizeof b);
    else b[0] = 0;
    if (lv_group_get_focused(g->page->group) != g->ta_in) lv_textarea_set_text(g->ta_in, b);
    if (g->out_ms) hm_text(g->out_ms, 1, b, sizeof b);
    else b[0] = 0;
    if (lv_group_get_focused(g->page->group) != g->ta_out) lv_textarea_set_text(g->ta_out, b);
}

static void transport_sync(pg_t *g)
{
    char sp[24], t[64];
    speed_text(g->speed, sp, sizeof sp);
    /* Keyframes, said: the picture jumps (backwards, 128x, or a decoder
     * that could not keep up with every picture). */
    int keys = g->started && !g->st.paused ? g->st.keyframes : g->speed < 0 || g->speed > 64 * UI_PLAY_Q;
    lv_label_set_text_fmt(g->speed_lbl, "%s%s", sp, keys ? " keyframes" : "");
    lv_obj_set_style_text_font(g->speed_lbl, keys ? VG_FONT_SM_LV : VG_FONT_MD_LV, 0);
    lv_obj_set_style_text_color(g->speed_lbl, (g->st.fell_back || g->st.rate_keys) && keys ? UI_C(WARN) : UI_C(TEXT),
                                0);
    icon_set(g->b_play, g->st.paused || !g->started ? &ui_icon_tb_play : &ui_icon_tb_pause);
    on_off(g->b_rev, g->speed < 0);
    if (g->started) time_text(g->st.pos_ms, 1, t, sizeof t);
    else time_text(g->day0, 0, t, sizeof t);
    lv_label_set_text(g->date_lbl, t);
    icon_set(g->b_mute, g->heard >= 0 ? &ui_icon_audio : &ui_icon_tb_mute);
}

static void do_pause(pg_t *g, int on)
{
    if (!g->started || !g->src->pause) return;
    g->src->pause(on);
    g->st.paused = on;
    transport_sync(g);
}

static void speed_to(pg_t *g, int speed)
{
    g->speed = speed;
    if (g->started && g->src->speed) g->src->speed(g->speed);
    if (g->st.paused) do_pause(g, 0);
    transport_sync(g);
}

static void do_speed(pg_t *g, int dir) { speed_to(g, speed_step(g->speed, dir)); }

/* Backwards and forwards again, at the same speed (backwards from 1x). */
static void do_reverse(pg_t *g)
{
    int a = g->speed < 0 ? -g->speed : g->speed;
    if (g->speed > 0 && a < UI_PLAY_Q) a = UI_PLAY_Q;
    speed_to(g, g->speed > 0 ? -a : a);
}

static void do_step(pg_t *g, int dir)
{
    if (!g->started || !g->src->step) return;
    g->src->step(dir);
    g->st.paused = 1;
    transport_sync(g);
}

static void do_play(pg_t *g)
{
    if (!g->started) restart(g, g->st.pos_ms ? g->st.pos_ms : now_ms() - 300000);
    else do_pause(g, !g->st.paused);
}

/* The day's first video of the cameras played (their streams), 0 none. */
static long long first_video(const pg_t *g)
{
    long long first = 0;
    for (int i = 0; i < g->n; ++i) {
        int k = day_k(g, i);
        for (int s = 0; s < 2 && k >= 0; ++s)
            if (plays(g, i, s) && g->day->cam[k].n_spans[s] && (!first || g->day->cam[k].spans[s][0].from_ms < first))
                first = g->day->cam[k].spans[s][0].from_ms;
    }
    return first;
}

/* Stop: paused at the scissors' start, else the day's first video. */
static void do_stop(pg_t *g)
{
    long long at = g->in_ms ? g->in_ms : first_video(g);
    if (!at) at = g->day0;
    if (!g->started) {
        g->st.pos_ms = at;
        lv_obj_invalidate(g->tl);
        return;
    }
    do_pause(g, 1);
    seek_to(g, at);
    transport_sync(g);
}

/* The previous or next start of a recorded span or of an event (of the
 * kinds shown) of the cameras played, on the day shown. */
static void do_fragment(pg_t *g, int dir)
{
    if (!g->started) return;
    long long pos = g->st.pos_ms, best = 0;
    long long lo = pos - FRAG_BACK_MS, hi = pos + 500;
    unsigned f = g_keep.filter;
#define CONSIDER(t)                                                                                \
    do {                                                                                           \
        long long t_ = (t);                                                                        \
        if (dir > 0 ? t_ > hi && (!best || t_ < best) : t_ < lo && (!best || t_ > best)) best = t_; \
    } while (0)
    for (int i = 0; i < g->n; ++i) {
        int k = day_k(g, i);
        if (k < 0) continue;
        for (int s = 0; s < 2; ++s)
            if ((f & 1u << UI_PLAY_K_REC) && plays(g, i, s))
                for (int j = 0; j < g->day->cam[k].n_spans[s]; ++j) CONSIDER(g->day->cam[k].spans[s][j].from_ms);
        for (int j = 0; j < g->day->n_events; ++j) {
            const ui_play_event_t *ev = &g->day->ev[j];
            if (ev->ch == g->sel[i].ch && ev->kind > UI_PLAY_K_REC && (f & 1u << ev->kind)) CONSIDER(ev->t_ms);
        }
    }
#undef CONSIDER
    if (!best) {
        ui_toast(UI_TOAST_WARN, "%s", dir > 0 ? "Nothing more this day" : "Nothing before this day");
        return;
    }
    seek_to(g, best);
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

static void scis_show(pg_t *g, int on)
{
    on_off(g->b_scis, on);
    if (on) lv_obj_remove_flag(g->scis, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(g->scis, LV_OBJ_FLAG_HIDDEN);
}

/* The scissors' start (out 0) or end from the clock; the two in order. */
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
    scis_show(g, 1);
    scis_sync(g);
    lv_obj_invalidate(g->tl);
}

/* What Save takes: the chosen tile's camera and stream, start..end. */
static struct { int ch, stream; long long from, to; } g_bak;

static void backup_now(void *arg)
{
    (void)arg;
    ui_vbackup_range(g_bak.ch, g_bak.stream, (unsigned long long)g_bak.from * 1000,
                     (unsigned long long)g_bak.to * 1000, NULL);
}

/* Start..end of the chosen tile's camera to the backup jobs (BACKUP's
 * Jobs follows it), as the live view's Back up CAM n does. */
static void do_backup(pg_t *g)
{
    if (!ui_model()->vbackup) {
        ui_not_yet("Backing up a range from here");
        return;
    }
    if (!g->n || !g->in_ms || g->out_ms <= g->in_ms) {
        ui_toast(UI_TOAST_WARN, "Save: set the start and the end first");
        scis_show(g, 1);
        return;
    }
    g_bak.ch = g->sel[g->cur].ch;
    g_bak.stream = g->stream[g->cur];
    g_bak.from = g->in_ms;
    g_bak.to = g->out_ms;
    ui_with_perm(UI_PERM_BACKUP, backup_now, NULL);
}

/* The chosen tile's recorded sound on HDMI (sound on), or none (muted):
 * one at a time, as live (the camera heard before is heard again when
 * the page closes). */
static int sound_on(pg_t *g, int quiet)
{
    if (!g->src->audio || !g->started || g->cur >= g->n) return -1;
    if (g->cur < g->st.n && !g->st.t[g->cur].acodec[0]) {
        if (!quiet) ui_toast(UI_TOAST_WARN, "No sound recorded for CAM%d here", g->sel[g->cur].ch + 1);
        return -1;
    }
    if (g->src->volume) g->src->volume(g_keep.volume);
    if (g->src->audio(g->cur, 1) < 0) {
        if (!quiet) ui_toast(UI_TOAST_WARN, "Sound: this recorder has no output for it");
        return -1;
    }
    g->heard = g->cur;
    return 0;
}

static void sound_off(pg_t *g)
{
    if (g->src->audio && g->heard >= 0) g->src->audio(-1, 0);
    g->heard = -1;
}

static void do_mute(pg_t *g)
{
    if (g->heard >= 0) sound_off(g);
    else sound_on(g, 0);
    transport_sync(g);
}

static void vol_cb(lv_event_t *e)
{
    pg_t *g = G;
    if (!g) return;
    g_keep.volume = lv_slider_get_value(g->vol);
    if (lv_event_get_code(e) == LV_EVENT_VALUE_CHANGED) {
        if (g->src->volume) g->src->volume(g_keep.volume);
        return;
    }
    /* Let go: a volume chosen while muted is heard. */
    if (g->heard < 0 && g_keep.volume > 0 && sound_on(g, 0) == 0) transport_sync(g);
}

enum {
    ACT_PLAY = 1, ACT_STOP, ACT_REV, ACT_PREV, ACT_NEXT, ACT_SLOWER, ACT_FASTER, ACT_MUTE, ACT_SCIS, ACT_SAVE,
    ACT_SNAP, ACT_LOST,
};

static void lost_begin(pg_t *g);

static void act_cb(lv_event_t *e)
{
    pg_t *g = G;
    if (!g) return;
    switch ((int)(intptr_t)lv_event_get_user_data(e)) {
    case ACT_PLAY: do_play(g); break;
    case ACT_STOP: do_stop(g); break;
    case ACT_REV: do_reverse(g); break;
    case ACT_PREV: do_fragment(g, -1); break;
    case ACT_NEXT: do_fragment(g, 1); break;
    case ACT_SLOWER: do_speed(g, -1); break;
    case ACT_FASTER: do_speed(g, 1); break;
    case ACT_MUTE: do_mute(g); break;
    case ACT_SCIS: scis_show(g, lv_obj_has_flag(g->scis, LV_OBJ_FLAG_HIDDEN)); break;
    case ACT_SAVE: do_backup(g); break;
    case ACT_SNAP: do_snapshot(g); break;
    case ACT_LOST: lost_begin(g); break;
    }
}

/* A field of the scissors: a click takes the clock; typed (with a
 * keyboard: Tab to it), Enter or leaving it takes what was typed. */
static void ta_click_cb(lv_event_t *e)
{
    pg_t *g = G;
    if (g) do_mark(g, lv_event_get_target(e) == g->ta_out);
}

static void ta_done_cb(lv_event_t *e)
{
    pg_t *g = G;
    if (!g) return;
    lv_obj_t *ta = lv_event_get_target(e);
    long long t = parse_hms(lv_textarea_get_text(ta), g->day0);
    if (t >= 0) {
        if (ta == g->ta_out) g->out_ms = t;
        else g->in_ms = t;
        if (g->in_ms && g->out_ms && g->out_ms < g->in_ms) {
            long long x = g->in_ms;
            g->in_ms = g->out_ms;
            g->out_ms = x;
        }
    } else if (lv_textarea_get_text(ta)[0]) {
        ui_toast(UI_TOAST_WARN, "A time is HH:MM:SS");
    }
    if (lv_event_get_code(e) == LV_EVENT_READY) lv_group_focus_next(g->page->group);
    scis_sync(g);
    lv_obj_invalidate(g->tl);
}

/* ---- the drop-downs: stream, events, zoom, day --------------------------------------------- */

static const char *const k_pref_name[] = { "Auto", "Main", "Sub" };

/* A drop-down's popup over the control bar, from button `b`. */
static lv_obj_t *drop_open(lv_obj_t *b, int w)
{
    lv_area_t a;
    lv_obj_get_coords(b, &a);
    lv_point_t at = { a.x1, a.y1 };
    return ui_popup_open(&at, w);
}

/* ... placed above it, once filled. */
static void drop_place(lv_obj_t *b, lv_obj_t *panel, lv_obj_t *first)
{
    lv_area_t a;
    lv_obj_get_coords(b, &a);
    lv_obj_update_layout(panel);
    lv_point_t at = { a.x1, a.y1 - lv_obj_get_height(panel) - VG_SPACE_XS };
    if (first) ui_popup_focus(panel, first, LV_GRIDNAV_CTRL_NONE);
    ui_popup_place(&at);
}

static lv_obj_t *drop_item(lv_obj_t *panel, const char *t, int on, lv_event_cb_t cb, int v)
{
    lv_obj_t *b = ui_btn(panel, NULL, t);
    lv_obj_set_width(b, LV_PCT(100));
    lv_obj_set_flex_align(b, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    on_off(b, on);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, (void *)(intptr_t)v);
    return b;
}

static void stream_pick_cb(lv_event_t *e)
{
    pg_t *g = G;
    int v = (int)(intptr_t)lv_event_get_user_data(e);
    ui_popup_close();
    if (!g || g->cur >= g->n) return;
    if (v == PREF_MAIN && g->sel[g->cur].pref != PREF_MAIN && !mains_fit(g, 1)) {
        ui_toast(UI_TOAST_WARN, "Main streams: %d at once (Operation > Mode)", g->lim_main);
        return;
    }
    g->sel[g->cur].pref = v;
    restart(g, g->started ? g->st.pos_ms : now_ms() - 300000);
    cams_sync(g);
    lv_obj_invalidate(g->tl);
}

static void stream_cb(lv_event_t *e)
{
    pg_t *g = G;
    if (!g) return;
    if (g->cur >= g->n) {
        ui_toast(UI_TOAST_WARN, "Choose a camera first");
        return;
    }
    lv_obj_t *b = lv_event_get_target(e);
    lv_obj_t *panel = drop_open(b, 150);
    char t[32];
    snprintf(t, sizeof t, "CAM%d's stream", g->sel[g->cur].ch + 1);
    ui_label(panel, t, VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_t *first = NULL;
    for (int i = 0; i < 3; ++i) {
        lv_obj_t *it = drop_item(panel, k_pref_name[i], g->sel[g->cur].pref == i, stream_pick_cb, i);
        if (g->sel[g->cur].pref == i || !first) first = it;
    }
    drop_place(b, panel, first);
}

/* The chosen tile's files: the day's segments of the stream it plays
 * (record.block), as a recorder lists them; a click plays one. */
static void files_pick_cb(lv_event_t *e)
{
    pg_t *g = G;
    long long t = (long long)(intptr_t)lv_event_get_user_data(e) * 1000;
    ui_popup_close();
    if (!g) return;
    if (g->started) seek_to(g, t);
    else restart(g, t);
}

static void files_cb(lv_event_t *e)
{
    pg_t *g = G;
    if (!g) return;
    int k = day_k(g, g->cur);
    if (g->cur >= g->n || k < 0) {
        ui_toast(UI_TOAST_WARN, g->cur >= g->n ? "Choose a camera first" : "Still reading the day");
        return;
    }
    int s = g->stream[g->cur], n = g->day->cam[k].n_segs[s];
    lv_obj_t *b = lv_event_get_target(e);
    lv_obj_t *panel = drop_open(b, 520);
    char t[64];
    snprintf(t, sizeof t, "CAM%d%s: %d file%s", g->sel[g->cur].ch + 1, s ? " (sub)" : "", n, n == 1 ? "" : "s");
    ui_label(panel, t, VG_FONT_SM_LV, UI_C(TEXT2));
    if (!n) {
        ui_label(panel, "Nothing recorded this day.", VG_FONT_MD_LV, UI_C(TEXT2));
        drop_place(b, panel, NULL);
        return;
    }
    lv_obj_t *list = lv_obj_create(panel);
    ui_plain(list);
    lv_obj_set_width(list, LV_PCT(100));
    lv_obj_set_height(list, LV_SIZE_CONTENT);
    lv_obj_set_style_max_height(list, UI_PX(320), 0);
    lv_obj_set_layout(list, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(list, VG_SPACE_XS, 0);
    lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *first = NULL;
    for (int i = 0; i < n; ++i) {
        const ui_play_seg_t *x = &g->day->cam[k].segs[s][i];
        char a[16], z[16], sz[24], kind[64];
        hm_text(x->from_ms, 1, a, sizeof a);
        hm_text(x->to_ms, 1, z, sizeof z);
        ui_set_size_text(x->bytes, sz, sizeof sz);
        snprintf(kind, sizeof kind, "%s", x->event ? "Event" : "Continuous");
        for (int j = 1, m = 0; j < UI_PLAY_K_N; ++j)
            if (x->kinds >> j & 1)
                snprintf(kind + strlen(kind), sizeof kind - strlen(kind), "%s%s", m++ ? ", " : ": ", k_kind_name[j]);
        char row[128];
        snprintf(row, sizeof row, "%s - %s   %s   %s", a, z, sz, kind);
        lv_obj_t *it = drop_item(list, row, g->st.pos_ms >= x->from_ms && g->st.pos_ms < x->to_ms, files_pick_cb,
                                 (int)(x->from_ms / 1000));
        ui_tnum(ui_btn_label(it));
        if (!first || (g->st.pos_ms >= x->from_ms && g->st.pos_ms < x->to_ms)) first = it;
    }
    drop_place(b, panel, NULL);
    ui_popup_focus(list, first, LV_GRIDNAV_CTRL_NONE);
    lv_obj_scroll_to_view(first, LV_ANIM_OFF);
}

static void filter_sync(pg_t *g)
{
    unsigned f = g_keep.filter;
    int n = 0;
    for (int k = 0; k < UI_PLAY_K_N; ++k) n += f >> k & 1;
    char t[24];
    if (n == UI_PLAY_K_N) snprintf(t, sizeof t, "All");
    else snprintf(t, sizeof t, "%d of %d", n, UI_PLAY_K_N);
    lv_label_set_text(g->filter_lbl, t);
    for (int i = 0; i <= UI_PLAY_K_N; ++i) {
        if (!g->filter_row[i]) continue;
        int on = i == 0 ? f == UI_PLAY_K_ALL : (int)(f >> (i - 1) & 1);
        lv_obj_t *cb = lv_obj_get_child(g->filter_row[i], 0);
        if (on) lv_obj_add_state(cb, LV_STATE_CHECKED);
        else lv_obj_remove_state(cb, LV_STATE_CHECKED);
    }
    lv_obj_invalidate(g->tl);
}

static void filter_pick_cb(lv_event_t *e)
{
    pg_t *g = G;
    if (!g) return;
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (i == 0) g_keep.filter = g_keep.filter == UI_PLAY_K_ALL ? 0 : UI_PLAY_K_ALL;
    else g_keep.filter ^= 1u << (i - 1);
    filter_sync(g);
}

static void filter_gone_cb(lv_event_t *e)
{
    pg_t *g = G;
    if (g) memset(g->filter_row, 0, sizeof g->filter_row);
    (void)e;
}

/* The events shown: a box per kind with its colour, and All. */
static void filter_cb(lv_event_t *e)
{
    pg_t *g = G;
    if (!g) return;
    lv_obj_t *b = lv_event_get_target(e);
    lv_obj_t *panel = drop_open(b, 190);
    lv_obj_add_event_cb(panel, filter_gone_cb, LV_EVENT_DELETE, NULL);
    for (int i = 0; i <= UI_PLAY_K_N; ++i) {
        lv_obj_t *row = ui_btn(panel, NULL, i ? k_kind_name[i - 1] : "All");
        lv_obj_set_width(row, LV_PCT(100));
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, VG_SPACE_SM, 0);
        lv_obj_set_style_bg_color(row, UI_C(PANEL), 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_t *cb = lv_checkbox_create(row);
        lv_checkbox_set_text(cb, "");
        lv_obj_remove_flag(cb, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(cb, LV_OBJ_FLAG_CLICK_FOCUSABLE);
        lv_obj_move_to_index(cb, 0);
        if (i) {
            lv_obj_t *sw = lv_obj_create(row);
            ui_plain(sw);
            ui_inert(sw);
            lv_obj_set_size(sw, UI_PX(18), UI_PX(12));
            lv_obj_set_style_bg_color(sw, lv_color_hex(k_kind_rgb[i - 1]), 0);
            lv_obj_set_style_bg_opa(sw, LV_OPA_COVER, 0);
            lv_obj_move_to_index(sw, 1);
        }
        lv_obj_add_event_cb(row, filter_pick_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        g->filter_row[i] = row;
    }
    filter_sync(g);
    drop_place(b, panel, g->filter_row[0]);
}

static void zoom_pick_cb(lv_event_t *e)
{
    pg_t *g = G;
    ui_popup_close();
    if (g) zoom_set(g, (int)(intptr_t)lv_event_get_user_data(e));
}

static void zoom_cb(lv_event_t *e)
{
    pg_t *g = G;
    if (!g) return;
    lv_obj_t *b = lv_event_get_target(e);
    lv_obj_t *panel = drop_open(b, 100);
    lv_obj_t *first = NULL;
    for (int i = 0; i < Z_N; ++i) {
        lv_obj_t *it = drop_item(panel, k_zoom_name[i], g->zoom == i, zoom_pick_cb, i);
        if (g->zoom == i) first = it;
    }
    drop_place(b, panel, first);
}

static void cal_day_cb(void *user, int y, int m, int d)
{
    pg_t *g = user;
    struct tm tm = { .tm_year = y - 1900, .tm_mon = m - 1, .tm_mday = d, .tm_isdst = -1 };
    long long day0 = (long long)mktime(&tm) * 1000;
    day_set(g, day0);
    /* From the day's start: the player goes on to its first video. */
    if (g->started) seek_to(g, day0);
    else if (g->n) restart(g, day0);
    transport_sync(g);
}

static void cal_month_cb(void *user, int y, int m)
{
    (void)y;
    (void)m;
    cal_marks(user);
}


/* ---- the cameras ----------------------------------------------------------------------- */

static int sel_index(const pg_t *g, int ch)
{
    for (int i = 0; i < g->n; ++i)
        if (g->sel[i].ch == ch) return i;
    return -1;
}

static void cams_sync(pg_t *g)
{
    for (int k = 0; k < g->n_cams; ++k) on_off(g->cam_btn[k], sel_index(g, g->cam_ch[k]) >= 0);
    /* The chosen tile's: what was chosen, and for Auto what it plays. */
    char t[40];
    if (g->cur < g->n && (g->sel[g->cur].pref == PREF_AUTO || g->want[g->cur] == UI_PLAY_AUTO))
        snprintf(t, sizeof t, "Auto (%s) " LV_SYMBOL_DOWN, g->stream[g->cur] ? "sub" : "main");
    else
        snprintf(t, sizeof t, "%s " LV_SYMBOL_DOWN, k_pref_name[g->cur < g->n ? g->sel[g->cur].pref : PREF_AUTO]);
    lv_label_set_text(ui_btn_label(g->b_stream), t);
}

static void cam_cb(lv_event_t *e)
{
    pg_t *g = G;
    if (!g) return;
    int k = (int)(intptr_t)lv_event_get_user_data(e), ch = g->cam_ch[k], i = sel_index(g, ch);
    long long at = g->started ? g->st.pos_ms : now_ms() - 300000;
    g->solo = 0;                        /* cameras chosen again: no way back to before */
    if (i >= 0) {
        memmove(&g->sel[i], &g->sel[i + 1], (size_t)(g->n - i - 1) * sizeof g->sel[0]);
        --g->n;
        if (g->heard >= 0) sound_off(g);
    } else if (g->n >= g->lim_sub) {
        ui_toast(UI_TOAST_WARN, "At most %d cameras at once (Operation > Mode)", g->lim_sub);
        cams_sync(g);
        return;
    } else {
        g->sel[g->n++] = (sel_t){ ch, PREF_AUTO };
    }
    restart(g, at);
    cams_sync(g);
    cal_marks(g);                       /* the days with video of the cameras chosen now */
    day_ask(g);
    transport_sync(g);
}

/* The chosen tile: Snapshot, Stream and Save take it, the sound follows it. */
static void choose_tile(pg_t *g, int i)
{
    if (i < 0 || i >= g->n) return;
    g->cur = i;
    for (int k = 0; k < UI_PLAY_MAX; ++k) lv_obj_set_style_border_width(g->tile[k], k == g->cur && g->n > 1 ? 2 : 0, 0);
    if (g->heard >= 0 && g->heard != i && sound_on(g, 1) < 0) sound_off(g);
    lv_obj_invalidate(g->tl);
    cams_sync(g);
    transport_sync(g);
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

/* ---- an event's pictures over the tracks ------------------------------------------------- */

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
    int ry0 = tl_ry0(&a), row = p.y >= ry0 ? (p.y - ry0) / (TL_ROW + TL_GAP) : -1;
    int i = tl_row_track(g, row);
    if (i == -1) return NULL;
    const ui_play_event_t *best = NULL;
    int bd = HOVER_PX + 1;
    for (int j = 0; j < g->day->n_events; ++j) {
        const ui_play_event_t *ev = &g->day->ev[j];
        if (!ev->img || !ev->img_pics || !(g_keep.filter & 1u << ev->kind)) continue;
        if (i == ROW_ALL ? !ev_played(g, ev) : ev->ch != g->sel[i].ch) continue;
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
    /* the lost-things panel has the room (and the pictures' cache) */
    const ui_play_event_t *ev = g->src->picture && g->lost_mode == LM_NONE ? hovered(g, &x) : NULL;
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
        static const char *const kind[] = { "Motion",     "Person", "Face",        "Vehicle", "Line crossed",
                                            "Intrusion",  "Video loss", "Tamper",  "Alarm input",
                                            "Other",      "Disk",   "Plate",       "Animal",  "Loitering" };
        char cap[96], hm[16];
        hm_text(ev->t_ms, 1, hm, sizeof hm);
        if (ev->plate) snprintf(cap, sizeof cap, "%s   Plate %s", hm, ev->text[0] ? ev->text : "");
        else
            snprintf(cap, sizeof cap, "%s   %s", hm,
                     ev->type >= 0 && ev->type < (int)(sizeof kind / sizeof kind[0]) ? kind[ev->type] : "Event");
        ui_label(g->card, cap, VG_FONT_SM_LV, UI_C(TEXT));
        lv_obj_update_layout(g->card);
        /* In the panel between the calendar and the cameras (over the
         * calendar's last rows when that room is short): nothing of the
         * video, the tracks, the controls or the channels covered. */
        int w = lv_obj_get_width(g->card), h = lv_obj_get_height(g->card);
        lv_area_t ka, ca;
        lv_obj_get_coords(ui_cal_obj(g->cal), &ka);
        lv_obj_get_coords(g->cams_box, &ca);
        int cx = GEO.side_x + (GEO.side_w - w) / 2, cy = ka.y2 + VG_SPACE_SM;
        if (cx + w > GEO.sw - VG_SPACE_SM) cx = GEO.sw - VG_SPACE_SM - w;
        if (cy + h > ca.y1 - VG_SPACE_SM) cy = ca.y1 - VG_SPACE_SM - h;
        if (cy < VID_Y) cy = VID_Y;
        (void)x;
        lv_obj_set_pos(g->card, cx, cy);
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

/* ---- lost things: when did a thing go (docs/ui.md, Playback) ------------------------------- *
 *
 * Lost (the magnifier) pauses the chosen tile, which is drawn on: a box
 * round the thing, at a moment it is there. Then what to search (from
 * then to now, that day, or the days round it), and the panel takes the
 * calendar's place: how far the search is, then its changes, surest
 * first, each with the picture before and after; a click plays from
 * just before. The changes are marked on the camera's track. Esc, or
 * the panel's close, ends it (a search still running goes on: Lost
 * shows it again). */

#define LOST_PIC_W  UI_PX(100)
#define LOST_PIC_H  UI_PX(56)
#define LOST_MIN_PX UI_PX(10)
#define LOST_POLL_MS 400
#define LOST_LEAD_MS 3000               /* a change played from this long before it */

static void lost_disable(pg_t *g) { lv_obj_add_state(g->b_lost, LV_STATE_DISABLED); }

/* Other cameras, another stream, one tile alone: a box being drawn is no
 * longer on its camera's picture (drawn again), and a search's box comes
 * off the tile (its panel stays). */
static void lost_layout_changed(pg_t *g)
{
    if (g->lost_mode == LM_DRAW || g->lost_mode == LM_RANGE) {
        lost_close(g);
        return;
    }
    if (g->lost_box) {
        lv_obj_delete(g->lost_box);
        g->lost_box = NULL;
    }
}

static void lost_pics_drop(pg_t *g)
{
    memset(g->lost_pic, 0, sizeof g->lost_pic);
    memset(g->lost_done, 0, sizeof g->lost_done);
    if (g->src->pictures_drop) g->src->pictures_drop();
}

static void lost_close(pg_t *g)
{
    if (g->lost_catch) lv_obj_delete(g->lost_catch);
    if (g->lost_box) lv_obj_delete(g->lost_box);
    if (g->lost_hint) lv_obj_delete(g->lost_hint);
    if (g->lost_panel) lv_obj_delete(g->lost_panel);
    g->lost_catch = g->lost_box = g->lost_hint = g->lost_panel = NULL;
    g->lost_title = g->lost_lbl = g->lost_btns = g->lost_list = NULL;
    lost_pics_drop(g);
    g->lost_mode = LM_NONE;
    on_off(g->b_lost, 0);
    lv_obj_invalidate(g->tl);
}

static lv_obj_t *lost_btn(pg_t *g, lv_obj_t *parent, const char *t, lv_event_cb_t cb, intptr_t v)
{
    lv_obj_t *b = ui_btn(parent, NULL, t);
    lv_obj_set_height(b, TR_H);
    lv_obj_set_style_min_height(b, 0, 0);
    lv_obj_set_style_pad_hor(b, VG_SPACE_SM, 0);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, (void *)v);
    lv_group_add_obj(g->page->group, b);
    return b;
}

static void lost_close_cb(lv_event_t *e)
{
    (void)e;
    if (G) lost_close(G);
}

static void lost_stop_cb(lv_event_t *e)
{
    (void)e;
    if (G && G->src->lost_cancel) G->src->lost_cancel();
}

static void lost_draw_start(pg_t *g);
static void lost_again_cb(lv_event_t *e)
{
    (void)e;
    pg_t *g = G;
    if (!g) return;
    lost_close(g);
    lost_begin(g);
}

/* The panel over the calendar, down to the cameras: the title, what it
 * is doing, its buttons, the changes. */
static void lost_panel(pg_t *g, const char *title)
{
    if (g->lost_panel) lv_obj_delete(g->lost_panel);
    lv_area_t ca;
    lv_obj_get_coords(g->cams_box, &ca);
    int h = ca.y1 - VG_SPACE_SM - VID_Y;
    if (h < UI_PX(200)) h = UI_PX(200);
    lv_obj_t *p = lv_obj_create(g->page->scr);
    ui_plain(p);
    lv_obj_add_style(p, &ui_st_panel, 0);
    lv_obj_set_style_pad_all(p, VG_SPACE_SM, 0);
    lv_obj_set_style_pad_row(p, VG_SPACE_SM, 0);
    lv_obj_set_pos(p, GEO.side_x, VID_Y);
    lv_obj_set_size(p, GEO.side_w, h);
    lv_obj_set_layout(p, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(p, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(p, LV_OBJ_FLAG_SCROLLABLE);
    g->lost_panel = p;
    lv_obj_t *top = lv_obj_create(p);
    ui_plain(top);
    lv_obj_set_size(top, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(top, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(top, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    g->lost_title = ui_label(top, title, VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_flex_grow(g->lost_title, 1);
    lost_btn(g, top, LV_SYMBOL_CLOSE, lost_close_cb, 0);
    g->lost_lbl = ui_label(p, "", VG_FONT_SM_LV, UI_C(TEXT2));
    lv_label_set_long_mode(g->lost_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(g->lost_lbl, LV_PCT(100));
    g->lost_btns = lv_obj_create(p);
    ui_plain(g->lost_btns);
    lv_obj_set_size(g->lost_btns, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(g->lost_btns, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(g->lost_btns, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_column(g->lost_btns, VG_SPACE_XS, 0);
    lv_obj_set_style_pad_row(g->lost_btns, VG_SPACE_XS, 0);
    g->lost_list = lv_obj_create(p);
    ui_plain(g->lost_list);
    lv_obj_set_width(g->lost_list, LV_PCT(100));
    lv_obj_set_flex_grow(g->lost_list, 1);
    lv_obj_set_layout(g->lost_list, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(g->lost_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(g->lost_list, VG_SPACE_SM, 0);
    lv_obj_add_flag(g->lost_list, LV_OBJ_FLAG_SCROLLABLE);
    g->lost_built_n = -1;
    g->lost_built_state = -1;
    lv_obj_move_foreground(p);
}

/* ---- the search's progress and changes ---- */

static void lost_pic_box(pg_t *g, int k, int j, lv_obj_t *parent, long long t_ms)
{
    lv_obj_t *box = lv_obj_create(parent);
    ui_plain(box);
    ui_inert(box);
    lv_obj_set_size(box, LOST_PIC_W, LOST_PIC_H);
    lv_obj_set_style_bg_color(box, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    g->lost_pic[k][j] = lv_image_create(box);
    ui_inert(g->lost_pic[k][j]);
    snprintf(g->lost_key[k][j], sizeof g->lost_key[k][j], "rec:%d:%lld:%s", g->lost.ch + 1, t_ms / 1000, g->lost.box);
    g->lost_done[k][j] = 0;
}

static void lost_play_cb(lv_event_t *e)
{
    pg_t *g = G;
    int k = (int)(intptr_t)lv_event_get_user_data(e);
    if (!g || k < 0 || k >= g->lost.n) return;
    if (sel_index(g, g->lost.ch) < 0) {
        ui_toast(UI_TOAST_WARN, "CAM%d is not among the cameras played", g->lost.ch + 1);
        return;
    }
    seek_to(g, g->lost.c[k].before_ms - LOST_LEAD_MS);
    if (g->st.paused) do_pause(g, 0);
}

static const char *lost_kind(int kind)
{
    return kind == UI_LOST_GONE ? "Gone" : kind == UI_LOST_BACK ? "Back" : "Day/night";
}

/* The changes as rows: what, when, the pictures before and after. */
static void lost_rows(pg_t *g)
{
    lost_pics_drop(g);
    lv_obj_clean(g->lost_list);
    for (int k = 0; k < g->lost.n; ++k) {
        lv_obj_t *r = lv_obj_create(g->lost_list);
        ui_plain(r);
        lv_obj_add_style(r, &ui_st_btn, 0);
        lv_obj_add_style(r, &ui_st_btn_hover, LV_STATE_HOVERED);
        lv_obj_add_flag(r, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_pad_all(r, VG_SPACE_XS, 0);
        lv_obj_set_style_pad_row(r, VG_SPACE_XS, 0);
        lv_obj_set_size(r, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_layout(r, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(r, LV_FLEX_FLOW_COLUMN);
        lv_obj_add_event_cb(r, lost_play_cb, LV_EVENT_CLICKED, (void *)(intptr_t)k);
        lv_obj_add_style(r, &ui_st_focus, LV_STATE_FOCUS_KEY);
        lv_group_add_obj(g->page->group, r);
        char hm[16], day[16], cap[96];
        hm_text(g->lost.c[k].after_ms, 1, hm, sizeof hm);
        time_t t = (time_t)(g->lost.c[k].after_ms / 1000);
        struct tm tm;
        localtime_r(&t, &tm);
        strftime(day, sizeof day, "%d %b", &tm);
        snprintf(cap, sizeof cap, "%s  %s %s%s%s", lost_kind(g->lost.c[k].kind), day, hm,
                 g->lost.c[k].gap ? "  (in a gap)" : "", g->lost.c[k].night ? "  night" : "");
        lv_obj_t *l = ui_label(r, cap, VG_FONT_SM_LV, k == 0 ? UI_C(TEXT) : UI_C(TEXT2));
        ui_inert(l);
        lv_obj_t *pics = lv_obj_create(r);
        ui_plain(pics);
        ui_inert(pics);
        lv_obj_set_size(pics, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_layout(pics, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(pics, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(pics, VG_SPACE_XS, 0);
        if (g->src->picture) {
            lost_pic_box(g, k, 0, pics, g->lost.c[k].before_ms);
            lost_pic_box(g, k, 1, pics, g->lost.c[k].after_ms);
        }
    }
    lv_obj_invalidate(g->tl);
}

static void lost_pics_sync(pg_t *g)
{
    for (int k = 0; k < g->lost.n && k < UI_LOST_MAX; ++k)
        for (int j = 0; j < 2; ++j) {
            if (!g->lost_pic[k][j] || g->lost_done[k][j]) continue;
            ui_pic_t p;
            int rc = g->src->picture(g->lost_key[k][j], LOST_PIC_W, LOST_PIC_H, &p);
            if (rc == 0) return;            /* one at a time: the rest next poll */
            g->lost_done[k][j] = 1;
            if (rc < 0) continue;
            lv_image_dsc_t *d = &g->lost_dsc[k][j];
            memset(d, 0, sizeof *d);
            d->header.magic = LV_IMAGE_HEADER_MAGIC;
            d->header.cf = LV_COLOR_FORMAT_XRGB8888;
            d->header.w = (uint32_t)p.w;
            d->header.h = (uint32_t)p.h;
            d->header.stride = (uint32_t)p.w * 4;
            d->data = (const uint8_t *)p.px;
            d->data_size = (uint32_t)(p.w * p.h * 4);
            lv_image_set_src(g->lost_pic[k][j], d);
            lv_obj_center(g->lost_pic[k][j]);
        }
}

static void lost_sync(pg_t *g)
{
    if (g->lost_mode != LM_PANEL || !g->src->lost_status) return;
    if ((int32_t)(lv_tick_get() - g->lost_next) >= 0) {
        g->lost_next = lv_tick_get() + LOST_POLL_MS;
        g->src->lost_status(&g->lost);
        char b[160];
        const ui_lost_t *l = &g->lost;
        int pct = l->total ? l->done * 100 / l->total : 0;
        switch (l->state) {
        case UI_LOST_RUNNING:
            if (!strcmp(l->phase, "refine")) snprintf(b, sizeof b, "Looking closer at %d change%s...", l->n, l->n == 1 ? "" : "s");
            else if (!strcmp(l->phase, "scan")) snprintf(b, sizeof b, "Searching... %d%%", pct);
            else snprintf(b, sizeof b, "Reading the picture drawn on...");
            break;
        case UI_LOST_DONE:
            if (l->n) snprintf(b, sizeof b, "%d change%s found, surest first. A click plays it.", l->n, l->n == 1 ? "" : "s");
            else snprintf(b, sizeof b, "No change found: it looks the same throughout.");
            break;
        case UI_LOST_FAILED: snprintf(b, sizeof b, "The search failed: %s", l->err); break;
        case UI_LOST_CANCELLED: snprintf(b, sizeof b, "Stopped at %d%%; %d change%s found.", pct, l->n, l->n == 1 ? "" : "s"); break;
        default: b[0] = 0;
        }
        lv_label_set_text(g->lost_lbl, b);
        if (l->state != g->lost_built_state) {
            /* the buttons for the state: Stop while it runs, else a new box */
            lv_obj_clean(g->lost_btns);
            if (l->state == UI_LOST_RUNNING) lost_btn(g, g->lost_btns, "Stop", lost_stop_cb, 0);
            else lost_btn(g, g->lost_btns, "New box", lost_again_cb, 0);
        }
        if (l->n != g->lost_built_n || (l->state != g->lost_built_state && l->state != UI_LOST_RUNNING)) lost_rows(g);
        g->lost_built_n = l->n;
        g->lost_built_state = l->state;
    }
    lost_pics_sync(g);
}

/* ---- choosing what to search ---- */

static void lost_go_cb(lv_event_t *e)
{
    pg_t *g = G;
    if (!g || g->lost_mode != LM_RANGE) return;
    int which = (int)(intptr_t)lv_event_get_user_data(e);
    long long now = now_ms(), at = g->lost_at_ms, d0 = midnight(at), from, to;
    if (which == 0) {                   /* from the picture drawn on to now */
        from = at;
        to = now;
    } else if (which == 1) {            /* its day */
        from = d0;
        to = day_add(d0, 1);
    } else {                            /* the day before it to the day after */
        from = day_add(d0, -1);
        to = day_add(d0, 2);
    }
    if (to > now) to = now;
    if (to - from > 31LL * 86400000) to = from + 31LL * 86400000;
    if (to <= from) {
        ui_toast(UI_TOAST_WARN, "Nothing to search after this moment yet");
        return;
    }
    char err[160] = "";
    int tw = lv_obj_get_width(g->tile[g->lost_slot]), th = lv_obj_get_height(g->tile[g->lost_slot]);
    if (g->src->lost_start(g->lost_slot, &g->lost_rect, tw, th, at, from, to, err, sizeof err) < 0) {
        ui_toast(UI_TOAST_BAD, "Lost things: %s", err);
        return;
    }
    if (g->lost_catch) lv_obj_delete(g->lost_catch);
    if (g->lost_hint) lv_obj_delete(g->lost_hint);
    g->lost_catch = g->lost_hint = NULL;
    g->lost_mode = LM_PANEL;
    g->lost_next = lv_tick_get();
    char t[64];
    snprintf(t, sizeof t, "Lost thing, CAM%d", g->lost_ch + 1);
    lv_label_set_text(g->lost_title, t);
    lv_obj_clean(g->lost_btns);
}

static void lost_range(pg_t *g)
{
    g->lost_mode = LM_RANGE;
    if (g->lost_hint) lv_obj_add_flag(g->lost_hint, LV_OBJ_FLAG_HIDDEN);   /* the panel asks now */
    char t[64], hm[16];
    hm_text(g->lost_at_ms, 1, hm, sizeof hm);
    snprintf(t, sizeof t, "Lost thing, CAM%d", g->lost_ch + 1);
    lost_panel(g, t);
    char b[160];
    snprintf(b, sizeof b, "It is in the box at %s. Search when it went:", hm);
    lv_label_set_text(g->lost_lbl, b);
    lv_obj_t *first = lost_btn(g, g->lost_btns, "From here to now", lost_go_cb, 0);
    lost_btn(g, g->lost_btns, "This day", lost_go_cb, 1);
    lost_btn(g, g->lost_btns, "Day before to day after", lost_go_cb, 2);
    lv_group_focus_obj(first);
}

/* ---- drawing the box ---- */

static void lost_box_show(pg_t *g)
{
    lv_obj_t *t = g->tile[g->lost_slot];
    if (!g->lost_box) {
        g->lost_box = lv_obj_create(t);
        ui_plain(g->lost_box);
        ui_inert(g->lost_box);
        lv_obj_set_style_border_color(g->lost_box, UI_C(WARN), 0);
        lv_obj_set_style_border_width(g->lost_box, UI_PX(2), 0);
        lv_obj_set_style_bg_opa(g->lost_box, LV_OPA_TRANSP, 0);
    }
    lv_obj_set_pos(g->lost_box, g->lost_rect.x, g->lost_rect.y);
    lv_obj_set_size(g->lost_box, g->lost_rect.w, g->lost_rect.h);
}

static void lost_catch_cb(lv_event_t *e)
{
    pg_t *g = G;
    if (!g || g->lost_mode == LM_NONE) return;
    lv_event_code_t c = lv_event_get_code(e);
    lv_point_t p;
    lv_area_t a;
    lv_indev_get_point(lv_indev_active(), &p);
    lv_obj_get_coords(g->tile[g->lost_slot], &a);
    int x = p.x - a.x1, y = p.y - a.y1, w = lv_area_get_width(&a), h = lv_area_get_height(&a);
    x = x < 0 ? 0 : x >= w ? w - 1 : x;
    y = y < 0 ? 0 : y >= h ? h - 1 : y;
    if (c == LV_EVENT_PRESSED) {
        if (g->lost_mode == LM_RANGE) {          /* drawn again: the range asked again after */
            if (g->lost_panel) lv_obj_delete(g->lost_panel);
            g->lost_panel = NULL;
            g->lost_mode = LM_DRAW;
            if (g->lost_hint) lv_obj_remove_flag(g->lost_hint, LV_OBJ_FLAG_HIDDEN);
        }
        g->lost_drag = 1;
        g->lost_down = (lv_point_t){ x, y };
        g->lost_rect = (ui_rect_t){ x, y, 1, 1 };
        lost_box_show(g);
        return;
    }
    if (!g->lost_drag) return;
    int x0 = g->lost_down.x < x ? g->lost_down.x : x, y0 = g->lost_down.y < y ? g->lost_down.y : y;
    g->lost_rect = (ui_rect_t){ x0, y0, abs(x - g->lost_down.x) + 1, abs(y - g->lost_down.y) + 1 };
    lost_box_show(g);
    if (c == LV_EVENT_RELEASED || c == LV_EVENT_PRESS_LOST) {
        g->lost_drag = 0;
        if (g->lost_rect.w < LOST_MIN_PX || g->lost_rect.h < LOST_MIN_PX) {
            ui_toast(UI_TOAST_WARN, "Draw a larger box round the thing");
            return;
        }
        lost_range(g);
    }
}

static void lost_draw_start(pg_t *g)
{
    int i = g->cur;
    lv_obj_t *t = g->tile[i];
    g->lost_mode = LM_DRAW;
    g->lost_slot = i;
    g->lost_ch = g->sel[i].ch;
    g->lost_at_ms = g->st.pos_ms;
    on_off(g->b_lost, 1);
    g->lost_catch = lv_obj_create(t);
    ui_plain(g->lost_catch);
    lv_obj_set_size(g->lost_catch, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_opa(g->lost_catch, LV_OPA_TRANSP, 0);
    lv_obj_add_flag(g->lost_catch, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(g->lost_catch, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(g->lost_catch, lost_catch_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(g->lost_catch, lost_catch_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(g->lost_catch, lost_catch_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(g->lost_catch, lost_catch_cb, LV_EVENT_PRESS_LOST, NULL);
    g->lost_hint = ui_osd_text(t, VG_FONT_MD_LV, VG_COLOR_TEXT, UI_OSD_BOX);
    lv_label_set_text(g->lost_hint, "Draw a box round the thing   (Esc: cancel)");
    lv_obj_align(g->lost_hint, LV_ALIGN_TOP_MID, 0, VG_SPACE_SM);
    lv_obj_move_foreground(g->lost_catch);
}

static void lost_begin(pg_t *g)
{
    if (!g->src->lost_start) return;
    if (g->lost_mode != LM_NONE) {          /* Lost again: off */
        lost_close(g);
        return;
    }
    /* a search that runs (or ran) shows again first */
    ui_lost_t l;
    g->src->lost_status(&l);
    if (l.state == UI_LOST_RUNNING) {
        char t[64];
        snprintf(t, sizeof t, "Lost thing, CAM%d", l.ch + 1);
        lost_panel(g, t);
        g->lost_mode = LM_PANEL;
        g->lost_next = lv_tick_get();
        on_off(g->b_lost, 1);
        return;
    }
    int i = g->cur;
    if (!g->started || i < 0 || i >= g->n || i >= g->st.n || g->st.t[i].state != UI_PLAY_T_SHOWING) {
        ui_toast(UI_TOAST_WARN, "Play the camera, pause where the thing is, then Lost");
        return;
    }
    if (!g->st.paused) do_pause(g, 1);
    zoom_reset_all(g);                  /* drawn at 1x: the box is the picture's */
    lost_draw_start(g);
}

int ui_play_card_shown(void) { return G && G->card != NULL; }

static void poll_cb(lv_timer_t *t)
{
    pg_t *g = lv_timer_get_user_data(t);
    card_sync(g);
    lost_sync(g);
    if (g->q_wait && g->src->day_result) {
        int r = g->src->day_result(g->q_id, g->day);
        if (r) {
            g->q_wait = 0;
            g->have_day = r > 0;
            all_merge(g);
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
    /* Auto: the stream each shows now (the Stream button, Files, Save). */
    int changed = 0;
    for (int i = 0; i < g->n && i < g->st.n; ++i)
        if (g->want[i] == UI_PLAY_AUTO && g->st.t[i].state == UI_PLAY_T_SHOWING && g->stream[i] != g->st.t[i].sub) {
            g->stream[i] = g->st.t[i].sub;
            changed = 1;
        }
    if (changed) cams_sync(g);
    for (int i = 0; i < g->n && i < g->st.n; ++i) {
        const char *w = state_word(g->st.t[i].state);
        if (g->st.at_end && g->st.t[i].state == UI_PLAY_T_NONE) w = "End of the recordings";
        /* over the Mode's largest picture: its sub-stream, or nothing where that was not recorded */
        char cw[80];
        if (g->st.t[i].capped && ui_model()->max_res[0]) {
            snprintf(cw, sizeof cw, g->st.t[i].state == UI_PLAY_T_NONE ? "%s mode: its sub-stream, not recorded here"
                                                                       : "%s mode: its sub-stream",
                     ui_model()->max_res);
            w = g->st.t[i].state == UI_PLAY_T_SHOWING || g->st.t[i].state == UI_PLAY_T_NONE ? cw : w;
        }
        ui_outlined_set_text(g->tile_state[i], w);
        if (w[0]) lv_obj_remove_flag(g->tile_state[i], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(g->tile_state[i], LV_OBJ_FLAG_HIDDEN);
    }
    g->heard = g->st.audio_slot;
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
    } else if (g->st.rate_keys && !g->rate_told) {
        /* more than the decoder keeps up with: keyframes, said for a while */
        char note[180];
        snprintf(note, sizeof note, "Keyframes only: every picture of these cameras is about %u %% of the decoder; "
                                    "fewer cameras or their sub-streams play every picture", g->st.rate_pct);
        ui_outlined_set_text(g->note, note);
        lv_obj_remove_flag(g->note, LV_OBJ_FLAG_HIDDEN);
        g->gap_until = lv_tick_get() + 3 * GAP_NOTE_MS;
        g->rate_told = 1;
    } else if (!lv_obj_has_flag(g->note, LV_OBJ_FLAG_HIDDEN) && (int32_t)(lv_tick_get() - g->gap_until) >= 0) {
        lv_obj_add_flag(g->note, LV_OBJ_FLAG_HIDDEN);
    }
    if (!g->st.rate_keys) g->rate_told = 0;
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
        do_play(g);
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
    case 'r':
        do_reverse(g);
        return 1;
    case 'x':
        do_stop(g);
        return 1;
    case '[':
    case ']':
        do_fragment(g, key == '[' ? -1 : 1);
        return 1;
    case LV_KEY_HOME:
        seek_to(g, g->day0);
        return 1;
    case LV_KEY_END: {
        /* The day's last video of any camera, else its end. */
        long long end = 0;
        for (int k = 0; g->have_day && k < g->day->n_ch; ++k)
            for (int s = 0; s < 2; ++s)
                if (g->day->cam[k].n_spans[s] && g->day->cam[k].spans[s][g->day->cam[k].n_spans[s] - 1].to_ms > end)
                    end = g->day->cam[k].spans[s][g->day->cam[k].n_spans[s] - 1].to_ms;
        seek_to(g, (end ? end : g->day1) - 5000);
        return 1;
    }
    case UI_KEY_PGUP:
    case UI_KEY_PGDN: {
        long long d = day_add(g->day0, key == UI_KEY_PGUP ? -1 : 1);
        day_set(g, d);
        seek_to(g, d);
        transport_sync(g);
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
        do_mute(g);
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
    if (p.x < a.x1 || p.x > a.x2 || p.y < a.y1 || p.y > a.y2) {
        /* Over a tile: its digital zoom about the pointer. */
        for (int i = 0; i < g->n; ++i)
            if (g->zoom_t[i].obj && ui_zoom_wheel_at(&g->zoom_t[i], steps, &p)) return 1;
        return 0;
    }
    zoom_set(g, g->zoom + (steps > 0 ? 1 : -1));
    return 1;
}

/* ---- the page ---------------------------------------------------------------------------- */

/* A square button with an icon, in the controls. */
static lv_obj_t *ibtn(lv_obj_t *row, lv_group_t *grp, const lv_image_dsc_t *img, int act)
{
    lv_obj_t *b = ui_btn(row, NULL, NULL);
    lv_obj_delete(lv_obj_get_child(b, 0));
    lv_obj_set_size(b, TR_H, TR_H);
    lv_obj_set_style_pad_all(b, 0, 0);
    lv_obj_set_style_min_height(b, 0, 0);
    lv_obj_center(ui_icon(b, img, VG_COLOR_TEXT));
    if (act) lv_obj_add_event_cb(b, act_cb, LV_EVENT_CLICKED, (void *)(intptr_t)act);
    lv_group_add_obj(grp, b);
    return b;
}

/* A drop-down's button: its text, a small arrow. */
static lv_obj_t *dbtn(lv_obj_t *row, lv_group_t *grp, const char *t, lv_event_cb_t cb)
{
    lv_obj_t *b = ui_btn(row, NULL, t);
    lv_obj_set_height(b, TR_H);
    lv_obj_set_style_min_height(b, 0, 0);
    lv_obj_set_style_pad_hor(b, VG_SPACE_SM, 0);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    lv_group_add_obj(grp, b);
    return b;
}

/* A thin line between the groups. */
static void divider(lv_obj_t *row)
{
    lv_obj_t *d = lv_obj_create(row);
    ui_plain(d);
    ui_inert(d);
    lv_obj_set_size(d, 1, TR_H - UI_PX(8));
    lv_obj_set_style_bg_color(d, UI_C(LINE), 0);
    lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
    lv_obj_set_style_margin_hor(d, UI_PX(2), 0);
}

static lv_obj_t *box_row(lv_obj_t *parent)
{
    lv_obj_t *r = lv_obj_create(parent);
    ui_plain(r);
    ui_ring_room(r);
    lv_obj_set_size(r, LV_SIZE_CONTENT, TR_H);
    lv_obj_set_layout(r, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(r, VG_SPACE_XS, 0);
    return r;
}

static lv_obj_t *time_field(lv_obj_t *row, lv_group_t *grp, const char *hint)
{
    lv_obj_t *ta = lv_textarea_create(row);
    lv_textarea_set_one_line(ta, 1);
    lv_textarea_set_accepted_chars(ta, "0123456789:");
    lv_textarea_set_max_length(ta, 8);
    lv_textarea_set_placeholder_text(ta, hint);
    lv_obj_set_size(ta, UI_PX(78), TR_H);
    lv_obj_set_style_pad_top(ta, (TR_H - lv_font_get_line_height(VG_FONT_SM_LV)) / 2 - 1, 0);
    lv_obj_set_style_pad_bottom(ta, 0, 0);
    lv_obj_set_style_pad_hor(ta, UI_PX(5), 0);
    lv_obj_set_style_text_font(ta, ui_tnum_font(VG_FONT_SM_LV), 0);
    lv_obj_remove_flag(ta, LV_OBJ_FLAG_CLICK_FOCUSABLE);     /* a click takes the clock; Tab types */
    lv_obj_remove_flag(ta, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(ta, ta_click_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(ta, ta_done_cb, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(ta, ta_done_cb, LV_EVENT_DEFOCUSED, NULL);
    ui_focus_style(ta);
    lv_group_add_obj(grp, ta);
    return ta;
}

/* A tile double-clicked: its camera's main stream alone, full size, from
 * the same moment (the others' decoders given to it); again, or Back, the
 * cameras before, from where it is then. */
static void solo_leave(pg_t *g)
{
    if (!g->solo) return;
    g->solo = 0;
    g->n = g->solo_n;
    memcpy(g->sel, g->solo_sel, sizeof g->sel);
    g->cur = g->solo_cur;
    if (g->heard >= 0) sound_off(g);
    restart(g, g->started ? g->st.pos_ms : now_ms() - 300000);
    cams_sync(g);
    cal_marks(g);
    day_ask(g);
    transport_sync(g);
}

static void solo_enter(pg_t *g, int i)
{
    if (g->solo || i < 0 || i >= g->n || g->n < 2) return;
    g->solo = 1;
    g->solo_n = g->n;
    memcpy(g->solo_sel, g->sel, sizeof g->sel);
    g->solo_cur = i;
    g->sel[0] = (sel_t){ g->sel[i].ch, PREF_MAIN };
    g->n = 1;
    g->cur = 0;
    if (g->heard >= 0) sound_off(g);
    restart(g, g->started ? g->st.pos_ms : now_ms() - 300000);
    cams_sync(g);
    cal_marks(g);
    day_ask(g);
    transport_sync(g);
    ui_toast(UI_TOAST_OK, "CAM%d's main stream alone: double-click or Back for the %d cameras", g->sel[0].ch + 1,
             g->solo_n);
}

static void tile_cb(lv_event_t *e)
{
    pg_t *g = G;
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    /* The end of a zoom's drag, or a click on its area: not the tile's. */
    if (!g || ui_zoom_click_taken(&g->zoom_t[i])) return;
    uint32_t now = lv_tick_get();
    int dbl = g->click_tile == i && lv_tick_elaps(g->click_ms) < 400;
    g->click_ms = now;
    g->click_tile = dbl ? -1 : i;
    if (dbl && g->solo) solo_leave(g);
    else if (dbl) solo_enter(g, i);
    else choose_tile(g, i);
}

static void zoom_apply(void *u, const ui_rect_t *z)
{
    pg_t *g = G;
    if (g && g->src->zoom) g->src->zoom((int)(intptr_t)u, z);
}

/* A picture to zoom, nothing over it (a list, the calendar). */
static int zoom_allowed(void *u)
{
    pg_t *g = G;
    int i = (int)(intptr_t)u;
    return g && g->started && i < g->n && i < g->st.n && g->st.t[i].state == UI_PLAY_T_SHOWING &&
           lv_screen_active() == g->page->scr && !ui_popup_is_open();
}

/* Esc or the right button: a tile's area or zoom first, then the page. */
static int page_back(ui_page_t *p)
{
    pg_t *g = p->user;
    int taken = 0;
    if (g->lost_mode != LM_NONE) {
        lost_close(g);
        return 1;
    }
    for (int i = 0; i < UI_PLAY_MAX; ++i)
        if (g->zoom_t[i].obj) taken |= ui_zoom_escape(&g->zoom_t[i]);
    if (!taken && g->solo) {
        solo_leave(g);
        taken = 1;
    }
    return taken;
}

static void page_closed(ui_page_t *p)
{
    pg_t *g = p->user;
    zoom_reset_all(g);                  /* no zoom left on the channels the live view takes back */
    if (g->timer) lv_timer_delete(g->timer);
    if (g->src->pictures_drop) g->src->pictures_drop();
    /* The live view's decoders back whether anything played or not. */
    if (g->src->stop) g->src->stop();
    free(g->all);
    free(g->day);
    free(g);
    if (G == g) G = NULL;
    ui_live_tiles_again();
}

static void geo_set(void)
{
    int sw = lv_display_get_horizontal_resolution(NULL), sh = lv_display_get_vertical_resolution(NULL);
    GEO.sw = sw;
    GEO.tl_h = TL_AXIS + 2 + TL_ROWS * (TL_ROW + TL_GAP) + UI_PX(4);
    GEO.vid_x = VG_SPACE_SM;
    GEO.vid_y = VG_SIZE_PAGE_HEADER + VG_SPACE_XS;
    /* The panel as wide as the calendar (ui_calendar.c's width). */
    GEO.side_w = ui_cal_width(CAL_CELL_W);
    GEO.side_x = sw - VG_SPACE_SM - GEO.side_w;
    GEO.vid_w = GEO.side_x - VG_SPACE_SM - GEO.vid_x;
    GEO.tl_y = sh - VG_SPACE_SM - GEO.tl_h;
    GEO.tr_y = GEO.tl_y - VG_SPACE_XS - TR_H;
    GEO.vid_h = GEO.tr_y - VG_SPACE_XS - GEO.vid_y;
}

/* The cameras, at the bottom of the panel under a "Channel:" heading: a
 * square per channel by its number (ui_chan_btn, as every channel
 * picker), eight to a row (the calendar is at least eight squares wide at
 * every size) up to the recorder's channels, those without a camera
 * greyed; the squares scroll when there are more rows than fit. The room
 * between them and the calendar is the event card's (card_sync). */
static void cams_build(pg_t *g, lv_obj_t *side, lv_group_t *grp, int max_h)
{
    lv_obj_t *gap = lv_obj_create(side);
    ui_plain(gap);
    ui_inert(gap);
    lv_obj_set_width(gap, 1);
    lv_obj_set_flex_grow(gap, 1);
    g->cams_box = lv_obj_create(side);
    ui_plain(g->cams_box);
    lv_obj_set_size(g->cams_box, GEO.side_w, LV_SIZE_CONTENT);
    lv_obj_set_layout(g->cams_box, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(g->cams_box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(g->cams_box, VG_SPACE_XS, 0);
    lv_obj_remove_flag(g->cams_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *head = ui_label(g->cams_box, "Channel:", VG_FONT_MD_LV, UI_C(TEXT2));
    lv_obj_update_layout(head);
    max_h -= lv_obj_get_height(head) + VG_SPACE_XS;
    g->cams = lv_obj_create(g->cams_box);
    ui_plain(g->cams);
    ui_ring_room(g->cams);
    lv_obj_set_size(g->cams, GEO.side_w, LV_SIZE_CONTENT);
    lv_obj_set_style_max_height(g->cams, max_h, 0);
    lv_obj_set_layout(g->cams, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(g->cams, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_row(g->cams, VG_SPACE_XS, 0);
    lv_obj_set_style_pad_column(g->cams, VG_SPACE_XS, 0);
    lv_obj_add_flag(g->cams, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(g->cams, LV_DIR_VER);
    ui_scrollbar(g->cams);
    int nch = ui_model()->channels < UI_MAX_CHANNELS ? ui_model()->channels : UI_MAX_CHANNELS;
    for (int ch = 0; ch < nch; ++ch) {
        lv_obj_t *b = ui_chan_btn(g->cams, ch);
        if (!ui_channel(ch)->configured) {
            lv_obj_add_state(b, LV_STATE_DISABLED);
            continue;
        }
        int k = g->n_cams++;
        g->cam_ch[k] = ch;
        lv_obj_add_event_cb(b, cam_cb, LV_EVENT_CLICKED, (void *)(intptr_t)k);
        g->cam_btn[k] = b;
    }
    if (!g->n_cams) ui_label(g->cams, "No cameras", VG_FONT_MD_LV, UI_C(TEXT2));
    ui_gridnav(g->cams, LV_GRIDNAV_CTRL_ROLLOVER);
    lv_group_add_obj(grp, g->cams);
}

static void build(pg_t *g)
{
    geo_set();
    ui_page_t *p = g->page;
    lv_group_t *grp = p->group;
    /* The page lays itself out: no flex body, no scrolling. */
    lv_obj_set_layout(p->body, LV_LAYOUT_NONE);
    lv_obj_remove_flag(p->body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(p->body, 0, 0);
    hal_ui_hole(&g->hole, &g->hole_opa);

    lv_obj_t *scr = p->scr;
    /* With alpha holes (not a colour key) the screen under the tiles must
     * be transparent too, as the live view's, or its background covers
     * the video: on an XM8536E (ARGB1555 UI) the playback decoded into
     * its VO channel and the page showed the background. */
    if (g->hole_opa < LV_OPA_COVER) lv_obj_set_style_bg_opa(scr, LV_OPA_TRANSP, 0);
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
        /* Nothing over the picture but what the tile is doing instead. */
        g->tile_state[i] = ui_osd_text(t, VG_FONT_LG_LV, VG_COLOR_TEXT, UI_OSD_BOX);
        lv_obj_center(g->tile_state[i]);
        lv_obj_add_flag(g->tile_state[i], LV_OBJ_FLAG_HIDDEN);
        /* Digital zoom: the wheel anywhere; an area in one camera's view. */
        if (g->src->zoom) {
            ui_zoom_attach(&g->zoom_t[i], t, 1, zoom_apply, zoom_allowed, (void *)(intptr_t)i);
            lv_obj_align(ui_zoom_chip(&g->zoom_t[i]), LV_ALIGN_TOP_RIGHT, -VG_SPACE_SM, VG_SPACE_SM);
        }
    }
    g->empty = ui_label(g->video, "Choose the cameras to play at the top", VG_FONT_LG_LV, UI_C(TEXT2));
    lv_obj_center(g->empty);
    g->note = ui_osd_text(g->video, VG_FONT_MD_LV, VG_COLOR_WARN, UI_OSD_BOX);
    lv_obj_align(g->note, LV_ALIGN_BOTTOM_MID, 0, -VG_SPACE_LG);
    lv_obj_add_flag(g->note, LV_OBJ_FLAG_HIDDEN);

    /* The controls, one bar: transport | sound | scissors | stream |
     * events | snapshot, zoom ... the day and the clock. */
    lv_obj_t *tr = box_row(scr);
    lv_obj_set_pos(tr, VID_X, TR_Y);
    lv_obj_set_width(tr, GEO.sw - 2 * VID_X);
    g->b_play = ibtn(tr, grp, &ui_icon_tb_pause, ACT_PLAY);
    ui_btn_accent(g->b_play);
    g->b_stop = ibtn(tr, grp, &ui_icon_pb_stop, ACT_STOP);
    g->b_rev = ibtn(tr, grp, &ui_icon_pb_reverse, ACT_REV);
    g->b_prev = ibtn(tr, grp, &ui_icon_pb_prev, ACT_PREV);
    g->b_next = ibtn(tr, grp, &ui_icon_pb_next, ACT_NEXT);
    g->b_slower = ibtn(tr, grp, &ui_icon_pb_slower, ACT_SLOWER);
    g->b_faster = ibtn(tr, grp, &ui_icon_pb_faster, ACT_FASTER);
    g->speed_lbl = ui_label(tr, "1x", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_width(g->speed_lbl, UI_PX(80));
    lv_obj_set_style_text_align(g->speed_lbl, LV_TEXT_ALIGN_CENTER, 0);
    divider(tr);
    g->b_mute = ibtn(tr, grp, &ui_icon_tb_mute, ACT_MUTE);
    g->vol = lv_slider_create(tr);
    lv_slider_set_range(g->vol, 0, 100);
    lv_slider_set_value(g->vol, g_keep.volume, LV_ANIM_OFF);
    lv_obj_set_size(g->vol, UI_PX(72), UI_PX(6));
    lv_obj_set_style_margin_hor(g->vol, VG_SPACE_SM, 0);
    ui_focus_style(g->vol);
    lv_obj_add_event_cb(g->vol, vol_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(g->vol, vol_cb, LV_EVENT_RELEASED, NULL);
    lv_group_add_obj(grp, g->vol);
    if (!g->src->audio) {
        lv_obj_add_state(g->b_mute, LV_STATE_DISABLED);
        lv_obj_add_state(g->vol, LV_STATE_DISABLED);
    }
    divider(tr);
    g->b_scis = ibtn(tr, grp, &ui_icon_pb_scissors, ACT_SCIS);
    g->scis = box_row(tr);
    g->ta_in = time_field(g->scis, grp, "start");
    ui_label(g->scis, "-", VG_FONT_MD_LV, UI_C(TEXT2));
    g->ta_out = time_field(g->scis, grp, "end");
    g->b_save = ibtn(g->scis, grp, &ui_icon_pb_save, ACT_SAVE);
    if (!ui_model()->vbackup) lv_obj_add_state(g->b_save, LV_STATE_DISABLED);
    lv_obj_add_flag(g->scis, LV_OBJ_FLAG_HIDDEN);
    divider(tr);
    g->b_stream = dbtn(tr, grp, "Auto " LV_SYMBOL_DOWN, stream_cb);
    g->b_files = dbtn(tr, grp, "Files " LV_SYMBOL_DOWN, files_cb);
    divider(tr);
    g->b_filter = dbtn(tr, grp, "", filter_cb);
    lv_obj_set_style_pad_column(g->b_filter, VG_SPACE_XS, 0);
    g->filter_lbl = ui_btn_label(g->b_filter);
    lv_obj_move_to_index(ui_icon(g->b_filter, &ui_icon_pb_filter, VG_COLOR_TEXT), 0);
    divider(tr);
    g->b_snap = ibtn(tr, grp, &ui_icon_tb_snapshot, ACT_SNAP);
    g->b_lost = ibtn(tr, grp, &ui_icon_search, ACT_LOST);
    if (!g->src->lost_start) lost_disable(g);
    g->b_zoom = dbtn(tr, grp, "24h " LV_SYMBOL_DOWN, zoom_cb);
    lv_obj_t *grow = lv_obj_create(tr);
    ui_plain(grow);
    ui_inert(grow);
    lv_obj_set_height(grow, 1);
    lv_obj_set_flex_grow(grow, 1);
    /* The clock: the day and the time played (the calendar chooses the day). */
    g->date_lbl = ui_label(tr, "", VG_FONT_MD_LV, UI_C(TEXT));
    ui_tnum(g->date_lbl);
    lv_obj_set_style_margin_right(g->date_lbl, VG_SPACE_XS, 0);

    /* The tracks. */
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
    lv_group_add_obj(grp, g->tl);

    /* The panel: the calendar at the top, always there, the cameras at
     * the bottom, and between them the pictures of the event the pointer
     * is on (card_sync). */
    lv_obj_t *side = lv_obj_create(scr);
    ui_plain(side);
    ui_ring_room(side);
    lv_obj_set_pos(side, GEO.side_x, VID_Y);
    lv_obj_set_size(side, GEO.side_w, VID_H);
    lv_obj_set_layout(side, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(side, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(side, VG_SPACE_SM, 0);
    ui_cal_cb_t cb = { cal_day_cb, cal_month_cb, g };
    g->cal = ui_cal_create(side, grp, CAL_CELL_W, CAL_CELL_H, &cb);
    lv_obj_update_layout(side);
    cams_build(g, side, grp, VID_H - lv_obj_get_height(ui_cal_obj(g->cal)) - VG_SPACE_SM);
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
    g->heard = -1;                      /* muted at each opening */
    g->lim_main = g->lim_sub = 4;
    if (src->limits) src->limits(&g->lim_main, &g->lim_sub);
    if (g->lim_sub > UI_PLAY_MAX) g->lim_sub = UI_PLAY_MAX;
    if (g->lim_sub < 1) g->lim_sub = 1;
    if (g->lim_main > g->lim_sub) g->lim_main = g->lim_sub;
    p->user = g;
    p->on_close = page_closed;
    p->on_back = page_back;
    build(g);

    /* The cameras: the one asked for, else those of the last time, else the first. */
    if (ch >= 0) {
        g->sel[0] = (sel_t){ ch, PREF_AUTO };
        g->n = 1;
        for (int i = 0; i < g_keep.n; ++i)
            if (g_keep.sel[i].ch == ch) g->sel[0].pref = g_keep.sel[i].pref;
    } else if (g_keep.n) {
        g->n = 0;
        for (int i = 0; i < g_keep.n && g->n < g->lim_sub; ++i)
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
    if (src->volume) src->volume(g_keep.volume);
    restart(g, at);
    cams_sync(g);
    filter_sync(g);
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
