/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_status.c — Operation -> Status: how the box is doing, a tile per
 * part (CPU, memory, cameras, network, disks, recording, decoders, alarms,
 * the system), each with its figures and a graph of the last 10 minutes.
 *
 * The samples come from ui_model_t.status (vigild takes them every 2 s
 * from its start, off this thread); the page only reads them every 2 s and
 * draws. The graphs are drawn by hand, a line over a faint area per
 * series: no lv_chart, whose 300 points a series would cost more to keep
 * than to draw. A figure past a sensible limit turns amber, then red. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "icons.h"
#include "ui_app.h"
#include "ui_i18n.h"
#include "ui_settings.h"
#include "ui_theme.h"

#define POLL_MS   UI_STAT_MS
#define ROWS_MAX  3                     /* a list tile's rows (disks, targets) */
#define COLS      12                    /* the grid's: a row of one to four tiles divides them */
#define C_A       VG_COLOR_ACCENT       /* a graph's first series */
#define C_B       VG_COLOR_ICON_AI      /* its second */

/* Limits (amber, red). */
#define TEMP_WARN      80               /* the SoC, C */
#define TEMP_BAD       95
#define LOAD_WARN      850              /* tenths of a percent */
#define LOAD_BAD       950
#define MEM_WARN       850              /* RAM used, permille */
#define MEM_BAD        950
#define HEAP_WARN      100              /* media heap free, permille */
#define HEAP_BAD       30
#define DISK_TEMP_WARN 50
#define DISK_TEMP_BAD  60
#define FULL_WARN      900              /* a filesystem that is not a pool, permille used */
#define FULL_BAD       970
#define IN_WARN        900              /* the cameras' bitrate against the chip's rating, permille */
#define IN_BAD         1000

enum { L_OK, L_WARN, L_BAD, L_DIM };

static lv_color_t level_color(int l)
{
    return l == L_BAD ? UI_C(BAD) : l == L_WARN ? UI_C(WARN) : l == L_DIM ? UI_C(TEXT2) : UI_C(TEXT);
}

static int level(long long v, long long warn, long long bad) { return v >= bad ? L_BAD : v >= warn ? L_WARN : L_OK; }

/* ---- the graph ---------------------------------------------------------------------------- */

typedef struct {
    const ui_hist_t *h[2];
    uint32_t color[2];
    int32_t  max[2];                    /* the scale's top; 0: shared, the highest shown */
    int32_t  floor;                     /* the shared scale's least top */
    int      n;
    int      mirror;                    /* the second series downward from the middle */
    void   (*scale)(int32_t v, char *out, size_t cap);     /* the shared top, written in the corner */
} graph_t;

/* A round number at least v (1, 1.5, 2, 2.5, 3, 4, 5, 6, 8 times a power
 * of ten): the scale's top, close enough above the data to show its shape. */
static int32_t nice_top(int32_t v)
{
    static const int steps[] = { 10, 15, 20, 25, 30, 40, 50, 60, 80, 100 };
    long long p = 1;
    while (p * 10 < v) p *= 10;
    for (size_t i = 0; i < sizeof steps / sizeof steps[0]; ++i)
        if (steps[i] * p >= (long long)v * 10) {
            long long t = steps[i] * p / 10;
            return t < 1 ? 1 : t > INT32_MAX ? INT32_MAX : (int32_t)t;
        }
    return v;
}

static void hline(lv_layer_t *layer, int x1, int x2, int y, lv_color_t c)
{
    lv_draw_line_dsc_t l;
    lv_draw_line_dsc_init(&l);
    l.color = c;
    l.width = 1;
    l.p1 = (lv_point_precise_t){ x1, y };
    l.p2 = (lv_point_precise_t){ x2, y };
    lv_draw_line(layer, &l);
}

static void graph_draw_cb(lv_event_t *e)
{
    const graph_t *g = lv_event_get_user_data(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t c;
    lv_obj_get_coords(lv_event_get_target(e), &c);
    int w = lv_area_get_width(&c), h = lv_area_get_height(&c);
    if (w < 8 || h < 8 || !g->n) return;
    int base = g->mirror ? c.y1 + h / 2 : c.y2;
    int room = g->mirror ? h / 2 - 1 : h - 1;
    hline(layer, c.x1, c.x2, base, UI_C(LINE));
    int32_t shared = g->floor > 0 ? g->floor : 1;
    for (int s = 0; s < g->n; ++s)
        for (int i = 0; g->h[s] && !g->max[s] && i < g->h[s]->n; ++i)
            if (g->h[s]->v[i] != UI_STAT_NONE && g->h[s]->v[i] > shared) shared = g->h[s]->v[i];
    shared = nice_top(shared);
    /* The 10 minutes span the width, the newest at the right: a graph
     * still filling grows from there. Several samples to a pixel: their
     * highest, so a short peak still shows. */
    int step = (UI_STAT_N + w - 1) / w;
    for (int s = 0; s < g->n; ++s) {
        const ui_hist_t *hs = g->h[s];
        if (!hs || !hs->n) continue;
        int32_t top = g->max[s] ? g->max[s] : shared;
        int down = g->mirror && s == 1, fill = g->mirror || s == 0;
        lv_color_t col = lv_color_hex(g->color[s]);
        lv_draw_line_dsc_t ld;
        lv_draw_line_dsc_init(&ld);
        ld.color = col;
        ld.width = UI_PX(2) > 1 ? UI_PX(2) : 1;
        ld.round_start = ld.round_end = 1;
        lv_draw_rect_dsc_t rd;
        lv_draw_rect_dsc_init(&rd);
        rd.bg_color = col;
        rd.bg_opa = LV_OPA_20;
        int have = 0, px = 0, py = 0;
        for (int k = 0;; ++k) {
            int hi = hs->n - k * step;
            if (hi <= 0) break;
            int lo = hi - step > 0 ? hi - step : 0;
            int32_t v = UI_STAT_NONE;
            for (int i = lo; i < hi; ++i)
                if (hs->v[i] != UI_STAT_NONE && (v == UI_STAT_NONE || hs->v[i] > v)) v = hs->v[i];
            int x = c.x2 - (int)((long long)k * step * (w - 1) / (UI_STAT_N - 1));
            if (v == UI_STAT_NONE) {
                have = 0;
                continue;
            }
            if (v < 0) v = 0;
            if (v > top) v = top;
            int dy = (int)((long long)v * room / top), y = down ? base + dy : base - dy;
            if (fill && dy > 0) {
                lv_area_t a = { x, down ? base + 1 : y, have && px - 1 > x ? px - 1 : x, down ? y : base - 1 };
                lv_draw_rect(layer, &rd, &a);
            }
            if (have) {
                ld.p1 = (lv_point_precise_t){ px, py };
                ld.p2 = (lv_point_precise_t){ x, y };
                lv_draw_line(layer, &ld);
            }
            have = 1;
            px = x;
            py = y;
        }
    }
    if (g->scale) {
        char t[32];
        g->scale(shared, t, sizeof t);
        lv_draw_label_dsc_t l;
        lv_draw_label_dsc_init(&l);
        l.color = UI_C(TEXT2);
        l.font = VG_FONT_SM_LV;
        l.text = t;
        l.text_local = 1;
        lv_area_t a = { c.x1 + UI_PX(2), c.y1, c.x2, c.y1 + lv_font_get_line_height(l.font) };
        lv_draw_label(layer, &l, &a);
    }
}

static lv_obj_t *graph_create(lv_obj_t *parent, graph_t *g)
{
    lv_obj_t *o = lv_obj_create(parent);
    ui_plain(o);
    ui_inert(o);
    lv_obj_add_event_cb(o, graph_draw_cb, LV_EVENT_DRAW_POST, g);
    return o;
}

/* ---- texts -------------------------------------------------------------------------------- */

static void kbit_text(int32_t kbps, char *out, size_t cap)
{
    if (kbps >= 100000) snprintf(out, cap, _("%d Mbit/s"), (kbps + 500) / 1000);
    else if (kbps >= 1000) snprintf(out, cap, _("%d.%d Mbit/s"), kbps / 1000, kbps % 1000 / 100);
    else snprintf(out, cap, _("%d kbit/s"), kbps);
}

static void kib_text(int32_t kib, char *out, size_t cap)
{
    if (kib >= 1024) snprintf(out, cap, _("%d.%d MB/s"), kib / 1024, kib % 1024 * 10 / 1024);
    else snprintf(out, cap, _("%d KB/s"), kib);
}

static void mib_text(unsigned long long b, char *out, size_t cap) { snprintf(out, cap, _("%llu MB"), b >> 20); }

/* "820 KB", "37 MB", "4.2 GB". */
static void bytes_text(unsigned long long b, char *out, size_t cap)
{
    if (b >= (10ull << 30)) snprintf(out, cap, _("%llu GB"), b >> 30);
    else if (b >= (1ull << 30)) snprintf(out, cap, _("%llu.%llu GB"), b >> 30, (b & ((1ull << 30) - 1)) * 10 >> 30);
    else if (b >= (1ull << 20)) snprintf(out, cap, _("%llu MB"), b >> 20);
    else snprintf(out, cap, _("%llu KB"), (b + 1023) >> 10);
}

/* "12 d 04 h", "3 h 12 min", "12 min". */
static void age_text(long long s, char *out, size_t cap)
{
    if (s < 0) s = 0;
    if (s >= 86400) snprintf(out, cap, _("%lld d %02lld h"), s / 86400, s / 3600 % 24);
    else if (s >= 3600) snprintf(out, cap, _("%lld h %02lld min"), s / 3600, s / 60 % 60);
    else snprintf(out, cap, _("%lld min"), s / 60);
}

static void uptime_text(long long s, char *out, size_t cap)
{
    if (s < 0) snprintf(out, cap, "-");
    else snprintf(out, cap, _("%lld d %02lld:%02lld"), s / 86400, s / 3600 % 24, s / 60 % 60);
}

static void set_text(lv_obj_t *l, const char *t)
{
    if (l && strcmp(lv_label_get_text(l), t)) lv_label_set_text(l, t);
}

static void set_color(lv_obj_t *l, int lvl)
{
    if (l) lv_obj_set_style_text_color(l, level_color(lvl), 0);
}

/* ---- tiles -------------------------------------------------------------------------------- */

enum { T_CPU, T_MEM, T_CAM, T_DEC, T_DISK, T_SHARE, T_REC, T_ALARM, T_SYS, T_N };

typedef struct {
    lv_obj_t *box, *head, *fig, *fig2, *line1, *line2, *rows, *graph;
    graph_t   g;
} tile_t;

typedef struct {
    lv_obj_t *name, *l1, *l2, *graph;
    graph_t   g;
    char      key[32];
} row_t;

typedef struct {
    ui_status_t *st;
    int          ok;                    /* st holds a sample */
    lv_timer_t  *timer;
    lv_obj_t    *grid;
    tile_t       t[T_N];
    tile_t       net[UI_STAT_IFS];      /* one per interface; at least one */
    int          n_net;
    int32_t      grid_rows[8];
    row_t        disk[ROWS_MAX], rec[ROWS_MAX];
    int          n_disk, n_rec;
    lv_obj_t    *none_disk, *none_rec;
} stat_t;

/* A small square in a series' colour before a figure: the graph's legend. */
static void swatch(lv_obj_t *parent, uint32_t color)
{
    lv_obj_t *sq = lv_obj_create(parent);
    ui_plain(sq);
    lv_obj_set_size(sq, UI_PX(10), UI_PX(10));
    lv_obj_set_style_radius(sq, UI_PX(2), 0);
    lv_obj_set_style_bg_color(sq, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(sq, LV_OPA_COVER, 0);
}

static lv_obj_t *hbox(lv_obj_t *parent)
{
    lv_obj_t *b = lv_obj_create(parent);
    ui_plain(b);
    lv_obj_set_size(b, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(b, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(b, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(b, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(b, VG_SPACE_SM, 0);
    return b;
}

static lv_obj_t *line_label(lv_obj_t *parent, const lv_font_t *f, lv_color_t c)
{
    lv_obj_t *l = ui_label(parent, "", f, c);
    lv_obj_set_width(l, LV_PCT(100));
    lv_obj_set_height(l, lv_font_get_line_height(f));
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    return l;
}

/* A tile: its title (and `head`, a figure on the title's right), then
 * what the caller adds. */
static tile_t *tile(stat_t *s, tile_t *t, const char *title)
{
    t->box = lv_obj_create(s->grid);
    ui_plain(t->box);
    ui_inert(t->box);
    lv_obj_add_style(t->box, &ui_st_panel, 0);
    lv_obj_set_style_pad_all(t->box, VG_SPACE_MD, 0);
    lv_obj_set_style_pad_row(t->box, UI_PX(3), 0);
    lv_obj_set_layout(t->box, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(t->box, LV_FLEX_FLOW_COLUMN);
    lv_obj_t *h = hbox(t->box);
    lv_obj_set_flex_align(h, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    ui_label(h, title, VG_FONT_SM_LV, UI_C(TEXT2));
    t->head = ui_label(h, "", VG_FONT_SM_LV, UI_C(TEXT2));
    return t;
}

/* The big figure (with the first series' swatch when `sw`) and a smaller one beside it. */
static void figures(tile_t *t, uint32_t sw, uint32_t sw2)
{
    lv_obj_t *b = hbox(t->box);
    lv_obj_set_flex_align(b, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER);
    if (sw) swatch(b, sw);
    t->fig = ui_label(b, "-", VG_FONT_XL_LV, UI_C(TEXT));
    if (sw2) swatch(b, sw2);
    t->fig2 = ui_label(b, "", VG_FONT_MD_LV, UI_C(TEXT2));
    lv_obj_set_flex_grow(t->fig2, 1);
    lv_obj_set_height(t->fig2, lv_font_get_line_height(VG_FONT_MD_LV));
    lv_label_set_long_mode(t->fig2, LV_LABEL_LONG_DOT);
}

static void tile_graph(tile_t *t)
{
    t->graph = graph_create(t->box, &t->g);
    lv_obj_set_width(t->graph, LV_PCT(100));
    lv_obj_set_flex_grow(t->graph, 1);
    lv_obj_set_style_margin_top(t->graph, VG_SPACE_XS, 0);
}

/* A list tile's rows go here. */
static void tile_rows(tile_t *t)
{
    t->rows = lv_obj_create(t->box);
    ui_plain(t->rows);
    lv_obj_set_width(t->rows, LV_PCT(100));
    lv_obj_set_flex_grow(t->rows, 1);
    lv_obj_set_layout(t->rows, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(t->rows, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(t->rows, VG_SPACE_SM, 0);
}

/* A row: its name and two lines on the left, its graph on the right. */
static void row_make(lv_obj_t *rows, row_t *r)
{
    lv_obj_t *b = lv_obj_create(rows);
    ui_plain(b);
    lv_obj_set_width(b, LV_PCT(100));
    lv_obj_set_flex_grow(b, 1);
    lv_obj_set_layout(b, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(b, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(b, VG_SPACE_SM, 0);
    lv_obj_t *txt = lv_obj_create(b);
    ui_plain(txt);
    lv_obj_set_size(txt, LV_PCT(54), LV_PCT(100));
    lv_obj_set_layout(txt, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(txt, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(txt, 0, 0);
    r->name = line_label(txt, VG_FONT_MD_LV, UI_C(TEXT));
    r->l1 = line_label(txt, VG_FONT_SM_LV, UI_C(TEXT));
    r->l2 = line_label(txt, VG_FONT_SM_LV, UI_C(TEXT2));
    r->graph = graph_create(b, &r->g);
    lv_obj_set_height(r->graph, LV_PCT(100));
    lv_obj_set_flex_grow(r->graph, 1);
}

/* The rows of a list tile for `n` items named by `key(i)`: made again
 * when the items change (a disk plugged in), kept otherwise. */
static int rows_sync(tile_t *t, row_t *rows, int *have, lv_obj_t **none, int n, const char *const keys[],
                     const char *empty)
{
    if (n > ROWS_MAX) n = ROWS_MAX;
    int same = n == *have && (n || *none);
    for (int i = 0; same && i < n; ++i) same = !strcmp(rows[i].key, keys[i]);
    if (same) return n;
    lv_obj_clean(t->rows);
    *none = NULL;
    for (int i = 0; i < n; ++i) {
        memset(&rows[i], 0, sizeof rows[i]);
        snprintf(rows[i].key, sizeof rows[i].key, "%s", keys[i]);
        row_make(t->rows, &rows[i]);
    }
    if (!n) *none = ui_label(t->rows, empty, VG_FONT_SM_LV, UI_C(TEXT2));
    *have = n;
    return n;
}

/* ---- filling them ----------------------------------------------------------------------- */

static void fill_cpu(stat_t *s)
{
    tile_t *t = &s->t[T_CPU];
    const ui_status_t *st = s->st;
    char a[48], b[48];
    if (!s->ok) return;
    if (st->temp == UI_STAT_NONE) {
        set_text(t->fig, _("No sensor"));
        set_color(t->fig, L_DIM);
    } else {
        snprintf(a, sizeof a, "%d C", st->temp);
        set_text(t->fig, a);
        set_color(t->fig, level(st->temp, TEMP_WARN, TEMP_BAD));
    }
    if (st->load >= 0) snprintf(b, sizeof b, _("Load %d %%"), (st->load + 5) / 10);
    else snprintf(b, sizeof b, _("Load -"));
    set_text(t->fig2, b);
    set_color(t->fig2, st->load >= 0 ? level(st->load, LOAD_WARN, LOAD_BAD) : L_DIM);
    t->g = (graph_t){ .h = { &st->load_h, &st->temp_h }, .color = { C_A, C_B }, .max = { 1000, 100 }, .n = 2 };
    if (st->temp == UI_STAT_NONE) t->g.n = 1;
}

static void fill_mem(stat_t *s)
{
    tile_t *t = &s->t[T_MEM];
    const ui_status_t *st = s->st;
    char a[96], u[24], tot[24];
    if (!s->ok || !st->mem_total) return;
    int pm = (int)(st->mem_used * 1000 / st->mem_total);
    snprintf(a, sizeof a, "%d %%", (pm + 5) / 10);
    set_text(t->fig, a);
    set_color(t->fig, level(pm, MEM_WARN, MEM_BAD));
    mib_text(st->mem_used, u, sizeof u);
    mib_text(st->mem_total, tot, sizeof tot);
    snprintf(a, sizeof a, "%llu / %s", st->mem_used >> 20, tot);
    set_text(t->fig2, a);
    if (st->heap_total > 0 && st->heap_free >= 0) {
        int fpm = (int)(st->heap_free * 1000 / st->heap_total);
        mib_text((unsigned long long)st->heap_free, u, sizeof u);
        mib_text((unsigned long long)st->heap_total, tot, sizeof tot);
        snprintf(a, sizeof a, _("Heap free %llu / %s"), (unsigned long long)st->heap_free >> 20, tot);
        set_text(t->line1, a);
        set_color(t->line1, fpm <= HEAP_BAD ? L_BAD : fpm <= HEAP_WARN ? L_WARN : L_OK);
    } else {
        set_text(t->line1, _("No media heap"));
        set_color(t->line1, L_DIM);
    }
    t->g = (graph_t){ .h = { &st->mem_h, &st->heap_h }, .color = { C_A, C_B }, .max = { 1000, 1000 }, .n = 2 };
}

static void fill_cam(stat_t *s)
{
    tile_t *t = &s->t[T_CAM];
    const ui_status_t *st = s->st;
    int added = 0, online = 0, n = ui_model()->channels;
    unsigned kbps = 0;
    char off[96] = "", a[96], r[24], m[24];
    for (int ch = 0; ch < n; ++ch) {
        const ui_chan_t *c = ui_channel(ch);
        if (!c->configured || c->status == UI_CH_DISABLED || c->status == UI_CH_EMPTY) continue;
        ++added;
        kbps += c->main_kbps + c->sub_kbps;
        if (c->status == UI_CH_LIVE || c->main_status == UI_CH_LIVE) {
            ++online;
        } else {
            size_t l = strlen(off);
            char ref[16];
            ui_chan_ref(ch, ref, sizeof ref);
            snprintf(off + l, sizeof off - l, "%s%s", l ? ", " : _("Offline: "), ref);
        }
    }
    snprintf(a, sizeof a, "%d / %d", online, added);
    set_text(t->fig, a);
    set_color(t->fig, added && online < added ? L_WARN : L_OK);
    set_text(t->fig2, added ? _("online") : _("no camera added"));
    unsigned max = ui_model()->max_in_kbps;
    kbit_text((int32_t)kbps, r, sizeof r);
    if (max) {
        kbit_text((int32_t)max, m, sizeof m);
        snprintf(a, sizeof a, _("In %s of %s"), r, m);
        set_color(t->line1, level((long long)kbps * 1000 / max, IN_WARN, IN_BAD + 1));
    } else {
        snprintf(a, sizeof a, _("In %s"), r);
        set_color(t->line1, L_OK);
    }
    set_text(t->line1, a);
    set_text(t->line2, off);
    if (!s->ok) return;
    t->g = (graph_t){ .h = { &st->in_h }, .color = { C_A }, .max = { (int32_t)max }, .floor = 1000, .n = 1,
                      .scale = max ? NULL : kbit_text };
}

static void nets_place(stat_t *s, int n);

/* A tile per interface: its name on the right, what comes in (upward in
 * the graph) and goes out. */
static void fill_net(stat_t *s)
{
    const ui_status_t *st = s->st;
    int n = s->ok ? st->n_ifs : 0;
    if (n > UI_STAT_IFS) n = UI_STAT_IFS;
    if ((n ? n : 1) != s->n_net) nets_place(s, n ? n : 1);
    if (!n) {
        tile_t *t = &s->net[0];
        set_text(t->head, "");
        set_text(t->fig, s->ok ? _("No interface") : _("Collecting..."));
        set_text(t->fig2, "");
        set_color(t->fig, L_DIM);
        t->g.n = 0;
    }
    for (int i = 0; i < n; ++i) {
        tile_t *t = &s->net[i];
        const ui_stat_if_t *f = &st->ifs[i];
        char a[48], v[24];
        set_text(t->head, f->name);
        kbit_text((int32_t)(f->rx * 8 / 1000), v, sizeof v);
        snprintf(a, sizeof a, LV_SYMBOL_DOWN " %s", v);
        set_text(t->fig, a);
        lv_obj_set_style_text_color(t->fig, lv_color_hex(C_A), 0);
        kbit_text((int32_t)(f->tx * 8 / 1000), v, sizeof v);
        snprintf(a, sizeof a, LV_SYMBOL_UP " %s", v);
        set_text(t->fig2, a);
        t->g = (graph_t){ .h = { &f->rx_h, &f->tx_h }, .color = { C_A, C_B }, .floor = 1000, .n = 2, .mirror = 1,
                          .scale = kbit_text };
    }
}

static void fill_disk(stat_t *s)
{
    tile_t *t = &s->t[T_DISK];
    const ui_status_t *st = s->st;
    const char *keys[UI_STAT_DISKS];
    int n = s->ok ? st->n_disks : 0;
    for (int i = 0; i < n; ++i) keys[i] = st->disk[i].name;
    n = rows_sync(t, s->disk, &s->n_disk, &s->none_disk, n, keys, s->ok ? _("No disk") : _("Collecting..."));
    for (int i = 0; i < n; ++i) {
        row_t *r = &s->disk[i];
        const ui_stat_disk_t *d = &st->disk[i];
        char a[96], u[24], z[24];
        snprintf(a, sizeof a, "%s%s%s", d->name, d->what[0] ? "  " : "", d->what);
        set_text(r->name, a);
        /* A pool is full by design (its chunks are made up front): its
         * own figures, never a warning about room. */
        int lvl = L_OK;
        ui_set_size_text(d->used, u, sizeof u);
        ui_set_size_text(d->size, z, sizeof z);
        if (d->pool && d->size) {
            snprintf(a, sizeof a, _("Pool %s of %s"), u, z);
        } else if (d->size) {
            int pm = (int)(d->used * 1000 / d->size);
            snprintf(a, sizeof a, _("%s of %s used"), u, z);
            lvl = level(pm, FULL_WARN, FULL_BAD);
        } else {
            snprintf(a, sizeof a, "%s", d->state[0] ? ui_tm(d->state) : "-");
            lvl = L_DIM;
        }
        set_text(r->l1, a);
        set_color(r->l1, lvl);
        /* Health: SMART's verdict and the temperature it read, a fault. */
        static const char *const verdict[] = { N_("SMART good"), N_("SMART warning"), N_("SMART failing"), N_("SMART unknown") };
        lvl = L_DIM;
        if (d->fault && d->size) {
            snprintf(a, sizeof a, "%s", ui_tm(d->state));
            lvl = L_BAD;
        } else if (d->health >= 0 && d->health <= 3) {
            if (d->temp >= 0) snprintf(a, sizeof a, "%s, %d C", _(verdict[d->health]), d->temp);
            else snprintf(a, sizeof a, "%s", _(verdict[d->health]));
            int v = d->health == 2 ? L_BAD : d->health == 1 ? L_WARN : L_OK;
            int tl = d->temp >= 0 ? level(d->temp, DISK_TEMP_WARN, DISK_TEMP_BAD) : L_OK;
            lvl = v > tl ? v : tl;
            if (lvl == L_OK) lvl = L_DIM;
        } else {
            snprintf(a, sizeof a, "%s", d->state[0] && strcmp(d->state, "not mounted") ? ui_tm(d->state) : _("SMART not read"));
            lvl = !strcmp(d->state, "read-only") ? L_WARN : L_DIM;
        }
        set_text(r->l2, a);
        set_color(r->l2, lvl);
        r->g = (graph_t){ .h = { &d->wr, &d->rd }, .color = { C_A, C_B }, .floor = 1024, .n = 2, .mirror = 1,
                          .scale = kib_text };
    }
    if (s->ok && n < st->n_disks) {
        char h[32];
        snprintf(h, sizeof h, _("%d of %d"), n, st->n_disks);
        set_text(t->head, h);
    }
}

static void fill_rec(stat_t *s)
{
    tile_t *t = &s->t[T_REC];
    const ui_status_t *st = s->st;
    const char *keys[UI_STAT_TARGETS];
    int n = s->ok ? st->n_targets : 0;
    for (int i = 0; i < n; ++i) keys[i] = st->target[i].id;
    n = rows_sync(t, s->rec, &s->n_rec, &s->none_rec, n, keys, s->ok ? _("No recording target") : _("Collecting..."));
    if (!s->ok) return;
    char a[96], v[24];
    kbit_text((int32_t)(st->rec_rate * 8 / 1000), v, sizeof v);
    snprintf(a, sizeof a, _("Writing %s"), v);
    /* The cameras' AI pictures: what their share of the disk holds. */
    if (st->img_ready) {
        char u[16], l[16];
        bytes_text(st->img_used, u, sizeof u);
        bytes_text(st->img_limit, l, sizeof l);
        snprintf(a + strlen(a), sizeof a - strlen(a), _("   Images %s of %s"), u, l);
    }
    set_text(t->head, a);
    for (int i = 0; i < n; ++i) {
        row_t *r = &s->rec[i];
        const ui_stat_target_t *g = &st->target[i];
        set_text(r->name, g->id);
        /* The record depth: how far back its recordings go. */
        if (g->oldest > 0) {
            age_text(st->now - g->oldest, v, sizeof v);
            snprintf(a, sizeof a, _("%s back"), v);
        } else {
            snprintf(a, sizeof a, _("Nothing recorded"));
        }
        set_text(r->l1, a);
        kbit_text((int32_t)(g->rate * 8 / 1000), v, sizeof v);
        snprintf(a, sizeof a, "%s, %s", ui_tm(g->state), v);
        set_text(r->l2, a);
        int lvl = g->fault ? L_BAD : !strcmp(g->state, "recording") || !strcmp(g->state, "ready") ? L_DIM : L_WARN;
        set_color(r->l2, lvl);
        r->g = (graph_t){ .h = { &g->rate_h }, .color = { C_A }, .floor = 1000, .n = 1, .scale = kbit_text };
    }
}

static void fill_dec(stat_t *s)
{
    tile_t *t = &s->t[T_DEC];
    const ui_status_t *st = s->st;
    char a[32];
    if (!s->ok) return;
    if (!st->dec_max && !st->dec_open) {
        set_text(t->fig, _("None"));
        set_color(t->fig, L_DIM);
        set_text(t->fig2, "");
        t->g.n = 0;
        return;
    }
    if (st->dec_max) snprintf(a, sizeof a, "%d / %d", st->dec_open, st->dec_max);
    else snprintf(a, sizeof a, "%d", st->dec_open);
    set_text(t->fig, a);
    set_color(t->fig, st->dec_max && st->dec_open >= st->dec_max ? L_WARN : L_OK);
    set_text(t->fig2, _("in use"));
    t->g = (graph_t){ .h = { &st->dec_h }, .color = { C_A }, .max = { st->dec_max }, .floor = 4, .n = 1 };
    if (st->npu) {
        char e[96];
        snprintf(e, sizeof e, _("Detection engine: %d %% used"), st->npu_pct);
        set_text(t->line1, e);
        lv_obj_remove_flag(t->line1, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(t->line1, LV_OBJ_FLAG_HIDDEN);
    }
}

static void fill_alarm(stat_t *s)
{
    tile_t *t = &s->t[T_ALARM];
    const ui_status_t *st = s->st;
    char a[96] = "";
    const ui_alarms_t *al = ui_model()->alarms;
    if (al && al->list) {
        ui_alarm_t l[8];
        int n = al->list(l, 8), shown = 0;
        for (int i = n - 1; i >= 0 && shown < 3; --i) {
            if (!l[i].active || l[i].acked) continue;
            size_t k = strlen(a);
            char ref[16] = "";
            if (l[i].ch > 0) ui_chan_ref(l[i].ch - 1, ref, sizeof ref);
            snprintf(a + k, sizeof a - k, "%s%s%s%s", k ? ", " : "", al->source_label(l[i].src), ref[0] ? " " : "",
                     ref);
            ++shown;
        }
    }
    set_text(t->line1, a);
    if (!s->ok) return;
    snprintf(a, sizeof a, "%d", st->alarms);
    set_text(t->fig, a);
    set_color(t->fig, st->alarms ? L_BAD : L_OK);
    set_text(t->fig2, _("active"));
    t->g = (graph_t){ .h = { &st->alarm_h }, .color = { VG_COLOR_BAD }, .floor = 2, .n = 1 };
}

static void fill_sys(stat_t *s)
{
    tile_t *t = &s->t[T_SYS];
    const ui_status_t *st = s->st;
    char a[96], v[24];
    if (!s->ok) return;
    uptime_text(st->uptime, v, sizeof v);
    set_text(t->fig, v);
    set_text(t->fig2, _("uptime"));
    uptime_text(st->running, v, sizeof v);
    snprintf(a, sizeof a, _("vigild running %s"), v);
    set_text(t->line1, a);
    /* The P2P networks (Network > P2P): connected of set, when any is. */
    a[0] = 0;
    if (s->ok && st->p2p_set) snprintf(a, sizeof a, _("P2P: %d / %d connected"), st->p2p_up, st->p2p_set);
    set_text(t->line2, a);
    set_color(t->line2, st->p2p_up < st->p2p_set ? L_WARN : L_DIM);
}

/* The network shares: mounted of set; their room matters (backups,
 * snapshots) unless a recording pool is on one. */
static void fill_share(stat_t *s)
{
    tile_t *t = &s->t[T_SHARE];
    const ui_status_t *st = s->st;
    char a[96] = "", b[96] = "";
    if (!s->ok) return;
    if (!st->n_shares) {
        set_text(t->fig, _("None"));
        set_color(t->fig, L_DIM);
        set_text(t->fig2, "");
        set_text(t->line1, _("Storage > Network Storage adds them"));
        set_color(t->line1, L_DIM);
        set_text(t->line2, "");
        t->g.n = 0;
        return;
    }
    int up = 0, full = -1, full_pm = -1;
    for (int i = 0; i < st->n_shares; ++i) {
        const ui_stat_share_t *h = &st->share[i];
        if (h->mounted) ++up;
        else {
            size_t l = strlen(a);
            snprintf(a + l, sizeof a - l, "%s%s", l ? ", " : _("Not mounted: "), h->name);
        }
        if (h->mounted && !h->pool && h->size) {
            int pm = (int)(h->used * 1000 / h->size);
            if (pm > full_pm) {
                full_pm = pm;
                full = i;
            }
        }
    }
    snprintf(b, sizeof b, "%d / %d", up, st->n_shares);
    set_text(t->fig, b);
    set_color(t->fig, up < st->n_shares ? L_WARN : L_OK);
    set_text(t->fig2, _("mounted"));
    set_text(t->line1, a);
    set_color(t->line1, L_WARN);
    if (full >= 0) {
        snprintf(b, sizeof b, _("%s: %d %% full"), st->share[full].name, (full_pm + 5) / 10);
        set_text(t->line2, b);
        set_color(t->line2, level(full_pm, FULL_WARN, FULL_BAD) == L_OK ? L_DIM : level(full_pm, FULL_WARN, FULL_BAD));
    } else {
        set_text(t->line2, "");
    }
    t->g = (graph_t){ .h = { &st->share_h }, .color = { C_A }, .max = { st->n_shares }, .n = 1 };
}

static void fill(stat_t *s)
{
    fill_cpu(s);
    fill_mem(s);
    fill_cam(s);
    fill_net(s);
    fill_disk(s);
    fill_rec(s);
    fill_dec(s);
    fill_alarm(s);
    fill_sys(s);
    fill_share(s);
    for (int i = 0; i < T_N; ++i)
        if (s->t[i].graph) lv_obj_invalidate(s->t[i].graph);
    for (int i = 0; i < s->n_disk; ++i) lv_obj_invalidate(s->disk[i].graph);
    for (int i = 0; i < s->n_net; ++i) lv_obj_invalidate(s->net[i].graph);
    for (int i = 0; i < s->n_rec; ++i) lv_obj_invalidate(s->rec[i].graph);
}

/* The tiles' places with `n` interfaces. One sits beside the disks; more
 * have a row of their own (from five, two) under the first. */
static void nets_place(stat_t *s, int n)
{
    while (s->n_net > n) {
        tile_t *t = &s->net[--s->n_net];
        lv_obj_delete(t->box);
        memset(t, 0, sizeof *t);
    }
    for (; s->n_net < n; ++s->n_net) {
        tile_t *t = tile(s, &s->net[s->n_net], _("Network"));
        lv_obj_set_style_text_color(t->head, UI_C(TEXT), 0);
        lv_obj_set_style_text_font(t->head, VG_FONT_MD_LV, 0);
        lv_obj_t *b = hbox(t->box);
        t->fig = line_label(b, VG_FONT_MD_LV, lv_color_hex(C_A));
        t->fig2 = line_label(b, VG_FONT_MD_LV, lv_color_hex(C_B));
        lv_obj_set_width(t->fig, 0);
        lv_obj_set_width(t->fig2, 0);
        lv_obj_set_flex_grow(t->fig, 1);
        lv_obj_set_flex_grow(t->fig2, 1);
        tile_graph(t);
    }
    int own = n < 2 ? 0 : n > 4 ? 2 : 1, first = own == 2 ? (n + 1) / 2 : n, r = 0;
    /* the interfaces' rows lower: two figures and a graph */
    s->grid_rows[r++] = LV_GRID_FR(4);
    for (int i = 0; i < own; ++i) s->grid_rows[r++] = LV_GRID_FR(3);
    s->grid_rows[r++] = LV_GRID_FR(4);
    s->grid_rows[r++] = LV_GRID_FR(4);
    s->grid_rows[r] = LV_GRID_TEMPLATE_LAST;
    lv_obj_set_style_grid_row_dsc_array(s->grid, s->grid_rows, 0);
    lv_obj_set_style_min_height(s->grid, own ? UI_PX(155 * 3 + 110 * own) : 0, 0);
#define AT(o, row, col, span) lv_obj_set_grid_cell(o, LV_GRID_ALIGN_STRETCH, col, span, LV_GRID_ALIGN_STRETCH, row, 1)
    for (int i = 0; i < 4; ++i) AT(s->t[T_CPU + i].box, 0, i * 3, 3);
    for (int i = 0; i < n; ++i) {
        int low = i >= first, k = low ? n - first : first;
        AT(s->net[i].box, 1 + low, (low ? i - first : i) * (COLS / k), own ? COLS / k : 3);
    }
    int d = 1 + own;
    AT(s->t[T_DISK].box, d, own ? 0 : 3, 6);
    AT(s->t[T_SHARE].box, d, own ? 6 : 9, 3);
    AT(s->t[T_ALARM].box, own ? d : d + 1, own ? 9 : 6, 3);
    AT(s->t[T_REC].box, d + 1, 0, own ? 9 : 6);
    AT(s->t[T_SYS].box, d + 1, 9, 3);
#undef AT
    lv_obj_invalidate(s->grid);
}

static void tick_cb(lv_timer_t *tm)
{
    stat_t *s = lv_timer_get_user_data(tm);
    s->ok = ui_model()->status && ui_model()->status(s->st) == 0;
    fill(s);
}

/* ---- the page ----------------------------------------------------------------------------- */

void *ui_status_open(ui_set_t *set, lv_obj_t *pane)
{
    ui_set_hide_actions(set);
    stat_t *s = calloc(1, sizeof *s);
    if (s) s->st = malloc(sizeof *s->st);
    if (!s || !s->st) {
        if (s) free(s);
        return NULL;
    }
    /* Four by three (a row or two more with several interfaces, nets_place),
     * filling the pane at any UI size; the disks and the recording targets
     * wider, for their rows. */
    static int32_t cols[COLS + 1];
    for (int i = 0; i < COLS; ++i) cols[i] = LV_GRID_FR(1);
    cols[COLS] = LV_GRID_TEMPLATE_LAST;
    s->grid = lv_obj_create(pane);
    ui_plain(s->grid);
    lv_obj_set_width(s->grid, LV_PCT(100));
    lv_obj_set_flex_grow(s->grid, 1);
    s->grid_rows[0] = LV_GRID_TEMPLATE_LAST;
    lv_obj_set_grid_dsc_array(s->grid, cols, s->grid_rows);
    lv_obj_set_layout(s->grid, LV_LAYOUT_GRID);
    lv_obj_set_style_pad_column(s->grid, VG_SPACE_MD, 0);
    lv_obj_set_style_pad_row(s->grid, VG_SPACE_MD, 0);

    tile_t *t = tile(s, &s->t[T_CPU], _("CPU"));
    figures(t, C_B, C_A);
    tile_graph(t);
    t = tile(s, &s->t[T_MEM], _("Memory"));
    figures(t, C_A, 0);
    /* The heap's line, with its swatch. */
    lv_obj_t *hb = hbox(t->box);
    swatch(hb, C_B);
    t->line1 = ui_label(hb, "", VG_FONT_SM_LV, UI_C(TEXT));
    lv_obj_set_flex_grow(t->line1, 1);
    lv_obj_set_height(t->line1, lv_font_get_line_height(VG_FONT_SM_LV));
    lv_label_set_long_mode(t->line1, LV_LABEL_LONG_DOT);
    tile_graph(t);
    t = tile(s, &s->t[T_CAM], _("Cameras"));
    figures(t, 0, 0);
    t->line1 = line_label(t->box, VG_FONT_SM_LV, UI_C(TEXT));
    t->line2 = line_label(t->box, VG_FONT_SM_LV, UI_C(WARN));
    tile_graph(t);
    t = tile(s, &s->t[T_DEC], _("Decoders"));
    figures(t, 0, 0);
    /* the recorder's detection engine (Events > Recorder events), where there is one */
    t->line1 = line_label(t->box, VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_add_flag(t->line1, LV_OBJ_FLAG_HIDDEN);
    tile_graph(t);
    t = tile(s, &s->t[T_DISK], _("Disks"));
    tile_rows(t);
    t = tile(s, &s->t[T_SHARE], _("Network shares"));
    figures(t, 0, 0);
    t->line1 = line_label(t->box, VG_FONT_SM_LV, UI_C(WARN));
    t->line2 = line_label(t->box, VG_FONT_SM_LV, UI_C(TEXT2));
    tile_graph(t);
    t = tile(s, &s->t[T_REC], _("Recording"));
    tile_rows(t);
    t = tile(s, &s->t[T_ALARM], _("Alarms"));
    figures(t, 0, 0);
    t->line1 = line_label(t->box, VG_FONT_SM_LV, UI_C(BAD));
    tile_graph(t);
    t = tile(s, &s->t[T_SYS], _("System"));
    figures(t, 0, 0);
    t->line1 = line_label(t->box, VG_FONT_SM_LV, UI_C(TEXT2));
    t->line2 = line_label(t->box, VG_FONT_SM_LV, UI_C(TEXT2));

    s->ok = ui_model()->status && ui_model()->status(s->st) == 0;
    fill(s);
    s->timer = lv_timer_create(tick_cb, POLL_MS, s);
    return s;
}

void ui_status_close(void *st)
{
    stat_t *s = st;
    if (!s) return;
    if (s->timer) lv_timer_delete(s->timer);
    free(s->st);
    free(s);
}
