/* SPDX-License-Identifier: GPL-3.0-or-later */
/* detect_hik.c — what a Hikvision camera detects (detect.h) over ISAPI:
 *   /ISAPI/System/Video/inputs/channels/<n>/motionDetection
 *   /ISAPI/Smart/LineDetection/<n>     lines crossed
 *   /ISAPI/Smart/FieldDetection/<n>    areas entered
 * each a document changed in place (hik_xml.h). What a detection does
 * then (the camera's own linkage, "notify the surveillance centre", which
 * its events come by) is the camera's to say and not touched.
 *
 * The formats are those of real cameras' answers that others published
 * (docs/hikvision.md); no Hikvision camera has been written to with this
 * yet. */
#define _DEFAULT_SOURCE
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "channel.h"
#include "detect.h"
#include "hik_isapi.h"

#define READ_MS  5000
#define WRITE_MS 10000

/* ---- motion ---- */

#define LAYOUT "MotionDetectionLayout/"
#define MAP    LAYOUT "layout/gridMap"
#define SENS   LAYOUT "sensitivityLevel"

/* Its grid: rows of hexadecimal digits, the first the top one, the
 * highest bit of each the leftmost cell. */
typedef struct {
    int  cols, rows, digits;
    char map[DET_GRID_MAX * 8 + 1];
} grid_t;

static int grid_of(hx_el_t v, grid_t *g)
{
    char type[16];
    memset(g, 0, sizeof *g);
    hx_text(v, "regionType", type, sizeof type);
    if ((type[0] && strcmp(type, "grid")) || hx_text(v, MAP, g->map, sizeof g->map) < 0) return 0;
    int rows = hx_num(v, "Grid/rowGranularity", 0), cols = hx_num(v, "Grid/columnGranularity", 0), n = (int)strlen(g->map);
    if (rows < 1 || rows > DET_GRID_MAX || cols < 1 || cols > DET_GRID_MAX || !n || n % rows ||
        strspn(g->map, "0123456789abcdefABCDEF") != (size_t)n)
        return 0;
    g->digits = n / rows;
    if (g->digits * 4 < cols || g->digits > 8) return 0;
    g->rows = rows;
    g->cols = cols;
    return 1;
}

static uint32_t row_get(const grid_t *g, int r)
{
    char t[9] = "";
    memcpy(t, g->map + r * g->digits, (size_t)g->digits);
    uint32_t v = (uint32_t)strtoul(t, NULL, 16), o = 0;
    for (int c = 0; c < g->cols; ++c)
        if (v >> (g->digits * 4 - 1 - c) & 1u) o |= 1u << c;
    return o;
}
static void row_put(grid_t *g, int r, uint32_t cells)
{
    char t[9];
    uint32_t v = 0;
    for (int c = 0; c < g->cols; ++c)
        if (cells >> c & 1u) v |= 1u << (g->digits * 4 - 1 - c);
    snprintf(t, sizeof t, "%0*x", g->digits, (unsigned)v);
    memcpy(g->map + r * g->digits, t, (size_t)g->digits);
}

/* The camera's levels: 0..100 on cameras, 1..6 on some devices. */
typedef struct {
    int lo, hi, step;
} levels_t;
static int levels_of(const det_hik_t *h, levels_t *l)
{
    char a[16], b[16], s[16];
    hx_el_t c = hx_root(&h->motion_caps);
    int v = hx_num(hx_root(&h->d[DET_HK_MOTION]), SENS, -1);
    *l = (levels_t){ 0, 100, 1 };
    if (hx_attr(c, SENS, "min", a, sizeof a) == 0 && hx_attr(c, SENS, "max", b, sizeof b) == 0) {
        l->lo = atoi(a);
        l->hi = atoi(b);
        l->step = hx_attr(c, SENS, "step", s, sizeof s) == 0 && atoi(s) > 0 ? atoi(s) : 1;
    } else if (v <= 6) {
        return 0;                       /* of which scale is not said */
    }
    return l->lo < l->hi && l->step <= l->hi - l->lo && v >= l->lo && v <= l->hi;
}

static void parse_motion(const det_hik_t *h, det_caps_t *c, det_set_t *s)
{
    hx_el_t v = hx_root(&h->d[DET_HK_MOTION]);
    int on = hx_bool(v, "enabled");
    grid_t g;
    levels_t l;
    if (on < 0) return;
    c->supported |= CH_EV_MOTION;
    c->switchable |= CH_EV_MOTION;
    if (on) s->enabled |= CH_EV_MOTION;
    if (levels_of(h, &l)) {
        int span = l.hi - l.lo;
        c->sensitive |= CH_EV_MOTION;
        c->sens_step[0] = l.step * 100 / span > 0 ? l.step * 100 / span : 1;
        s->sens[0] = (int)lround((hx_num(v, SENS, l.lo) - l.lo) * 100.0 / span);
    }
    if (grid_of(v, &g)) {
        c->cols = g.cols;
        c->rows = g.rows;
        for (int r = 0; r < g.rows; ++r) s->grid[r] = row_get(&g, r);
    }
}

static int apply_motion(det_hik_t *h, const det_set_t *w)
{
    hx_doc_t *d = &h->d[DET_HK_MOTION];
    grid_t g;
    levels_t l;
    int did = 0, turned = 0;
    if (hx_bool(hx_root(d), "enabled") < 0) return 0;
    did |= hx_set_bool(d, "enabled", (w->enabled & CH_EV_MOTION) != 0) > 0;
    if (w->sens[0] >= 0 && levels_of(h, &l)) {
        int v = l.lo + (int)lround(w->sens[0] * (double)(l.hi - l.lo) / 100 / l.step) * l.step;
        did |= hx_set_num(d, SENS, v > l.hi ? l.hi : v) > 0;
    }
    if (!grid_of(hx_root(d), &g)) return did;
    for (int r = 0; r < g.rows; ++r) {
        uint32_t cells = w->grid[r] & (uint32_t)((1ull << g.cols) - 1);
        if (cells == row_get(&g, r)) continue;
        row_put(&g, r, cells);
        turned = 1;
    }
    if (turned && hx_set(d, MAP, g.map) > 0) {
        /* The same area again as a polygon, on newer ones: no longer true. */
        hx_remove(d, LAYOUT "layout/RegionList");
        did = 1;
    }
    return did;
}

/* ---- lines and fields ---- */

typedef struct {
    int         doc, kind;              /* the CH_EV_* bit's index */
    const char *list, *el, *pts, *pt;
    int         min, max;               /* points */
} shapes_t;
static const shapes_t LINES = { DET_HK_LINE, 4, "LineItemList", "LineItem", "CoordinatesList", "Coordinates", 2, 2 };
static const shapes_t FIELDS = { DET_HK_FIELD, 5, "FieldDetectionRegionList", "FieldDetectionRegion", "RegionCoordinatesList",
                                 "RegionCoordinates", 3, DET_PTS_MAX };
static const char *const DIRS[] = { "any", "left-right", "right-left" };        /* DET_DIR_* */

static const char *at(const shapes_t *k, int i, const char *what)
{
    static _Thread_local char p[96];
    snprintf(p, sizeof p, "%s/%s[%d]%s", k->list, k->el, i, what);
    return p;
}

/* Item `i`'s points: how many, 0 it is not drawn (none, or all one). */
static int points_of(hx_el_t v, const shapes_t *k, int i, int (*xy)[2])
{
    int w, h, n, same = 1;
    hx_screen(v, 1000, 1000, &w, &h);
    n = hx_points(hx_at(hx_at(v, at(k, i, "")), k->pts), k->pt, w, h, xy, k->max);
    for (int j = 1; j < n; ++j) same &= xy[j][0] == xy[0][0] && xy[j][1] == xy[0][1];
    return n < k->min || same ? 0 : n;
}

/* The items in use, each's place in the camera's list. With the detection
 * off, those drawn: some cameras keep a first one drawn and off. */
static int used_of(hx_el_t v, const shapes_t *k, int *idx, int max)
{
    int all = hx_count(hx_at(v, k->list), k->el), on = hx_bool(v, "enabled") == 1, n = 0, xy[DET_PTS_MAX][2];
    for (int i = 0; i < all && n < max; ++i)
        if (points_of(v, k, i, xy) && (!on || hx_bool(hx_at(v, at(k, i, "")), "enabled") != 0)) idx[n++] = i;
    return n;
}

/* Its switch, its sensitivity (the first item in use's) and how many there
 * can be: 0 the camera has none. */
static int parse_shapes(const det_hik_t *h, const shapes_t *k, det_caps_t *c, det_set_t *s, int *idx, int *n, int most)
{
    hx_el_t v = hx_root(&h->d[k->doc]);
    char sz[8];
    int on = hx_bool(v, "enabled"), all = hx_count(hx_at(v, k->list), k->el);
    int max = hx_attr(v, k->list, "size", sz, sizeof sz) == 0 ? atoi(sz) : 0;
    if (on < 0) return 0;
    c->supported |= 1u << k->kind;
    c->switchable |= 1u << k->kind;
    if (on) s->enabled |= 1u << k->kind;
    if (max < all) max = all;
    *n = used_of(v, k, idx, most);
    int sens = hx_num(hx_at(v, at(k, *n ? idx[0] : 0, "")), "sensitivityLevel", -1);
    if (sens >= 0 && sens <= 100) {
        c->sensitive |= 1u << k->kind;
        s->sens[k->kind] = sens;
    }
    return max < most ? max : most;
}

void det_hik_parse(const det_hik_t *h, det_caps_t *c, det_set_t *s)
{
    int idx[DET_LINES_MAX > DET_FIELDS_MAX ? DET_LINES_MAX : DET_FIELDS_MAX], n = 0, xy[DET_PTS_MAX][2];
    memset(c, 0, sizeof *c);
    memset(s, 0, sizeof *s);
    for (int k = 0; k < DET_KINDS; ++k) {
        s->sens[k] = -1;
        c->sens_step[k] = 1;
    }
    parse_motion(h, c, s);
    hx_el_t v = hx_root(&h->d[DET_HK_LINE]);
    c->max_lines = parse_shapes(h, &LINES, c, s, idx, &n, DET_LINES_MAX);
    c->line_dir = c->max_lines > 0;
    for (int i = 0; i < n && c->max_lines; ++i) {
        char dir[16];
        points_of(v, &LINES, idx[i], xy);
        hx_text(hx_at(v, at(&LINES, idx[i], "")), "directionSensitivity", dir, sizeof dir);
        det_line_t *l = &s->lines[s->n_lines++];
        *l = (det_line_t){ { xy[0][0], xy[0][1] }, { xy[1][0], xy[1][1] }, DET_DIR_BOTH };
        for (int j = 0; j < 3; ++j)
            if (!strcmp(dir, DIRS[j])) l->dir = j;
    }
    v = hx_root(&h->d[DET_HK_FIELD]);
    n = 0;
    c->max_fields = parse_shapes(h, &FIELDS, c, s, idx, &n, DET_FIELDS_MAX);
    c->field_pts = c->max_fields ? DET_PTS_MAX : 0;
    for (int i = 0; i < n && c->max_fields; ++i) {
        det_field_t *f = &s->fields[s->n_fields++];
        f->n = points_of(v, &FIELDS, idx[i], xy);
        for (int j = 0; j < f->n; ++j) f->p[j] = (det_pt_t){ xy[j][0], xy[j][1] };
    }
}

/* Item `i` drawn so and switched. 1 changed. */
static int put_shape(hx_doc_t *d, const shapes_t *k, int i, const int (*xy)[2], int n, int on)
{
    int w, h, did = 0, was[DET_PTS_MAX][2], m = points_of(hx_root(d), k, i, was), same = m == n;
    char x[DET_PTS_MAX * 120], full[sizeof x + 64], p[96];
    hx_screen(hx_root(d), 1000, 1000, &w, &h);
    /* In the camera's own steps: what it has is not set again. */
    for (int j = 0; same && j < n; ++j)
        same = hx_to_x(was[j][0], w) == hx_to_x(xy[j][0], w) && hx_to_y(was[j][1], h) == hx_to_y(xy[j][1], h);
    if (!same && hx_points_xml(k->pt, w, h, xy, n, x, sizeof x) == 0) {
        snprintf(p, sizeof p, "%s", at(k, i, "/"));
        snprintf(p + strlen(p), sizeof p - strlen(p), "%s", k->pts);
        if (hx_set_xml(d, p, x) < 0) {
            snprintf(full, sizeof full, "<%s>%s</%s>", k->pts, x, k->pts);
            /* Where the camera itself has it: before its targets. */
            if (hx_after(d, at(k, i, "/timeThreshold"), full) < 0) hx_append(d, at(k, i, ""), full);
        }
        did = 1;
    }
    return did | (hx_set_bool(d, at(k, i, "/enabled"), on) > 0);
}

/* No longer drawn: a line's points all 0, as an unused one's are. */
static void drop_shape(hx_doc_t *d, const shapes_t *k, int i)
{
    static const int none[2][2] = { { 0, HX_COORD }, { 0, HX_COORD } };
    char p[96], x[256];
    snprintf(p, sizeof p, "%s", at(k, i, "/"));
    snprintf(p + strlen(p), sizeof p - strlen(p), "%s", k->pts);
    hx_set_bool(d, at(k, i, "/enabled"), 0);
    if (k == &LINES && hx_points_xml(k->pt, 1000, 1000, none, 2, x, sizeof x) == 0) hx_set_xml(d, p, x);
    else hx_remove(d, p);
}

/* One more, like the last there is, with a number of its own. -1 none can be. */
static int add_shape(hx_doc_t *d, const shapes_t *k)
{
    int all = hx_count(hx_at(hx_root(d), k->list), k->el), id = 1;
    for (int i = 0; i < all; ++i) {
        int v = hx_num(hx_root(d), at(k, i, "/id"), 0);
        if (v >= id) id = v + 1;
    }
    char x[256];
    if (k == &LINES)
        snprintf(x, sizeof x, "<LineItem><id>%d</id><enabled>true</enabled><sensitivityLevel>50</sensitivityLevel>"
                              "<directionSensitivity>any</directionSensitivity><CoordinatesList></CoordinatesList></LineItem>", id);
    else
        snprintf(x, sizeof x, "<FieldDetectionRegion><id>%d</id><enabled>true</enabled><sensitivityLevel>50</sensitivityLevel>"
                              "<timeThreshold>0</timeThreshold></FieldDetectionRegion>", id);
    return hx_append(d, k->list, x) > 0 ? all : -1;
}

static int apply_shapes(det_hik_t *h, const shapes_t *k, const det_set_t *w)
{
    hx_doc_t *d = &h->d[k->doc];
    int idx[DET_LINES_MAX > DET_FIELDS_MAX ? DET_LINES_MAX : DET_FIELDS_MAX], did = 0;
    int n = k == &LINES ? w->n_lines : w->n_fields, on = (w->enabled >> k->kind & 1u) != 0;
    if (hx_bool(hx_root(d), "enabled") < 0) return 0;
    int have = used_of(hx_root(d), k, idx, (int)(sizeof idx / sizeof idx[0]));
    for (int i = have - 1; i >= n; --i) {
        drop_shape(d, k, idx[i]);
        did = 1;
    }
    for (int i = 0; i < n; ++i) {
        int slot = i < have ? idx[i] : -1, xy[DET_PTS_MAX][2], tmp[DET_PTS_MAX][2], m = 2;
        int all = hx_count(hx_at(hx_root(d), k->list), k->el);
        /* A free one: not drawn; else one more. */
        for (int j = 0; slot < 0 && j < all; ++j)
            if (!points_of(hx_root(d), k, j, tmp)) slot = j;
        if (slot < 0) slot = add_shape(d, k);
        if (slot < 0) break;
        if (k == &LINES) {
            const det_line_t *l = &w->lines[i];
            xy[0][0] = l->a.x, xy[0][1] = l->a.y, xy[1][0] = l->b.x, xy[1][1] = l->b.y;
            if (l->dir >= 0 && l->dir < 3) did |= hx_set(d, at(k, slot, "/directionSensitivity"), DIRS[l->dir]) > 0;
        } else {
            m = w->fields[i].n;
            for (int j = 0; j < m; ++j) xy[j][0] = w->fields[i].p[j].x, xy[j][1] = w->fields[i].p[j].y;
        }
        /* One the camera keeps drawn and off stays off with the whole. */
        int off = i < have && !on && hx_bool(hx_root(d), at(k, slot, "/enabled")) == 0;
        did |= put_shape(d, k, slot, (const int (*)[2])xy, m, !off);
        if (w->sens[k->kind] >= 0) did |= hx_set_num(d, at(k, slot, "/sensitivityLevel"), w->sens[k->kind]) > 0;
    }
    return did | (hx_set_bool(d, "enabled", on) > 0);
}

void det_hik_free(det_hik_t *h)
{
    for (int i = 0; i < DET_HK_N; ++i) hx_doc_free(&h->d[i]);
    hx_doc_free(&h->motion_caps);
}

unsigned det_hik_apply(det_hik_t *h, const det_set_t *w)
{
    return (apply_motion(h, w) ? 1u << DET_HK_MOTION : 0) | (apply_shapes(h, &LINES, w) ? 1u << DET_HK_LINE : 0) |
           (apply_shapes(h, &FIELDS, w) ? 1u << DET_HK_FIELD : 0);
}

/* ---- asking the camera ---- */

static const struct { const char *path, *words; } DOC[DET_HK_N] = {
    { "/ISAPI/System/Video/inputs/channels/%d/motionDetection", "motion" },
    { "/ISAPI/Smart/LineDetection/%d", "lines" },
    { "/ISAPI/Smart/FieldDetection/%d", "fields" },
};
static void path_of(int i, int ch, char *out, size_t cap)
{
    const char *f = DOC[i].path, *d = strstr(f, "%d");
    snprintf(out, cap, "%.*s%d%s", (int)(d - f), f, ch, d + 2);
}

/* 0, 1 it has none of them, -1. */
static int read_all(hik_conn_t *c, int ch, det_hik_t *h, char *err, size_t cap)
{
    char path[112];
    int had = 0, status;
    for (int i = 0; i <= DET_HK_N; ++i) {
        if (i == DET_HK_N && !h->d[DET_HK_MOTION].s) break;
        path_of(i < DET_HK_N ? i : DET_HK_MOTION, ch, path, sizeof path);
        if (i == DET_HK_N) strcat(path, "/capabilities");
        status = 0;
        hik_rc_t rc = hik_get_xml(c, path, READ_MS, i < DET_HK_N ? &h->d[i] : &h->motion_caps, &status, err, cap);
        if (rc == HIK_OK) had = 1;
        else if (rc != HIK_ENOTSUP && !(rc == HIK_EFAIL && status)) return -1;
    }
    if (!had) snprintf(err, cap, "no detection to set");
    return had ? 0 : 1;
}

static int open_all(hik_conn_t *c, const det_camera_t *cam, const volatile int *quit, det_hik_t *h, char *err, size_t cap)
{
    memset(h, 0, sizeof *h);
    if (hik_conn_init(c, &cam->addr, quit) < 0) {
        snprintf(err, cap, "no address to ask");
        return -1;
    }
    return read_all(c, cam->addr.channel + 1, h, err, cap);
}

static int hread(const det_camera_t *cam, int ch, const volatile int *quit, det_caps_t *caps, det_set_t *set, char *err,
                 size_t cap)
{
    (void)ch;
    hik_conn_t c;
    det_hik_t h;
    int rc = open_all(&c, cam, quit, &h, err, cap);
    det_hik_parse(&h, caps, set);
    if (rc == 0 && !caps->supported) {
        snprintf(err, cap, "no detection to set");
        rc = 1;
    }
    det_hik_free(&h);
    hik_conn_wipe(&c);
    return rc;
}

static int hwrite(const det_camera_t *cam, int ch, const volatile int *quit, const det_set_t *want, char *err, size_t cap)
{
    (void)ch;
    hik_conn_t c;
    det_hik_t h;
    char path[112], e[128];
    int rc = open_all(&c, cam, quit, &h, err, cap);
    unsigned did = rc == 0 ? det_hik_apply(&h, want) : 0;
    for (int i = 0; i < DET_HK_N; ++i) {
        if (!(did & 1u << i)) continue;
        path_of(i, cam->addr.channel + 1, path, sizeof path);
        if (hik_put_xml(&c, path, h.d[i].s, WRITE_MS, NULL, e, sizeof e) == HIK_OK || rc < 0) continue;
        snprintf(err, cap, "%s: %s", DOC[i].words, e);
        rc = -1;
    }
    det_hik_free(&h);
    hik_conn_wipe(&c);
    return rc;
}

const det_ops_t det_hik_ops = { hread, hwrite };
