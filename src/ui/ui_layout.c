/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_layout.c — live view geometry (see ui_layout.h). */
#include "ui_layout.h"

#include <string.h>

static ui_view_t g_views[UI_VIEWS_MAX];
static int       g_n_views;

static const ui_view_t *view_of(int layout)
{
    int i = layout - UI_LAYOUT_VIEW;
    return i >= 0 && i < g_n_views ? &g_views[i] : NULL;
}

void ui_layout_views(const ui_view_t *v, int n)
{
    g_n_views = n < 0 ? 0 : n > UI_VIEWS_MAX ? UI_VIEWS_MAX : n;
    if (g_n_views) memcpy(g_views, v, sizeof *v * (size_t)g_n_views);
}

const int ui_layouts[] = { 1, 4, 8, 9, 10, 16, 25, 32, 36, 64 };
const int ui_n_layouts = (int)(sizeof ui_layouts / sizeof ui_layouts[0]);

/* 8: windows as (column, row, columns, rows) of a 4 x 4 grid. */
static const unsigned char k_eight[8][4] = {
    { 0, 0, 3, 3 }, { 3, 0, 1, 1 }, { 3, 1, 1, 1 }, { 3, 2, 1, 1 },
    { 0, 3, 1, 1 }, { 1, 3, 1, 1 }, { 2, 3, 1, 1 }, { 3, 3, 1, 1 },
};

/* 10: two windows 2 x 2 cells across the top of a 4 x 4 grid, then four
 * small ones in each of the two rows under them. */
static const unsigned char k_ten[10][4] = {
    { 0, 0, 2, 2 }, { 2, 0, 2, 2 }, { 0, 2, 1, 1 }, { 1, 2, 1, 1 }, { 2, 2, 1, 1 },
    { 3, 2, 1, 1 }, { 0, 3, 1, 1 }, { 1, 3, 1, 1 }, { 2, 3, 1, 1 }, { 3, 3, 1, 1 },
};

/* The grid a layout is cut from. */
static int grid_of(int layout, int *cols, int *rows)
{
    switch (layout) {
    case 1:  *cols = *rows = 1; return 1;
    case 4:  *cols = *rows = 2; return 1;
    case 8:  *cols = *rows = 4; return 1;
    case 9:  *cols = *rows = 3; return 1;
    case 10: *cols = *rows = 4; return 1;
    case 16: *cols = *rows = 4; return 1;
    case 25: *cols = *rows = 5; return 1;
    case 32: *cols = *rows = 6; return 1;   /* 4 spare cells */
    case 36: *cols = *rows = 6; return 1;
    case 64: *cols = *rows = 8; return 1;
    }
    return 0;
}

int ui_layout_valid(int layout)
{
    int c, r;
    return view_of(layout) || grid_of(layout, &c, &r);
}

const char *ui_layout_name(int layout)
{
    if (view_of(layout)) return view_of(layout)->name;
    switch (layout) {
    case 1:  return "1x1";
    case 4:  return "2x2";
    case 8:  return "1+7";
    case 9:  return "3x3";
    case 10: return "2+8";
    case 16: return "4x4";
    case 25: return "5x5";
    case 32: return "8x4";
    case 36: return "6x6";
    case 64: return "8x8";
    }
    return "?";
}

const char *ui_layout_label(int layout)
{
    return layout == 32 ? "32" : layout == 36 ? "36" : ui_layout_name(layout);
}

const char *ui_layout_grid(int layout)
{
    return layout == 32 || layout == 36 ? "6x6" : ui_layout_name(layout);
}

int ui_layout_pages(int layout, int n_ch)
{
    if (!ui_layout_valid(layout) || n_ch <= 0) return 1;
    if (view_of(layout)) {
        /* the windows without a camera of their own, over the cameras
         * without a window of theirs */
        const ui_view_t *v = view_of(layout);
        int rest = n_ch, own = 0;
        for (int i = 0; i < v->n; ++i) {
            own += v->t[i].cam != 0;
            rest -= v->t[i].cam && v->t[i].cam <= n_ch;
        }
        int slots = v->n - own;
        return slots && rest > 0 ? (rest + slots - 1) / slots : 1;
    }
    return (n_ch + layout - 1) / layout;
}

int ui_layout_page_of(int layout, int ch)
{
    if (!ui_layout_valid(layout) || ch < 0) return 0;
    if (view_of(layout)) {
        const ui_view_t *v = view_of(layout);
        int k = ch, slots = 0;
        for (int i = 0; i < v->n; ++i) {
            if (v->t[i].cam == ch + 1) return 0;        /* on every page */
            k -= v->t[i].cam && v->t[i].cam <= ch;
            slots += !v->t[i].cam;
        }
        return slots ? k / slots : 0;
    }
    return ch / layout;
}

/* Edge k of n across `size`: aligned as the video layers want them, the
 * last one the screen's edge, so the cells add up with no gap. */
static int edge(int k, int n, int size, int align)
{
    return k >= n ? size : (k * size / n) & ~(align - 1);
}

void ui_view_channels(const ui_view_t *v, int page, int n_ch, int *ch)
{
    unsigned long long own = 0;
    int slots = 0;
    for (int i = 0; i < v->n; ++i) {
        if (v->t[i].cam) own |= 1ull << (v->t[i].cam - 1);
        else ++slots;
    }
    int next = 0;
    for (int skip = page * slots; next < n_ch && skip > 0; ++next) skip -= !(own >> next & 1);
    for (int i = 0; i < v->n; ++i) {
        if (v->t[i].cam) {
            ch[i] = v->t[i].cam <= n_ch ? v->t[i].cam - 1 : -1;
            continue;
        }
        while (next < n_ch && own >> next & 1) ++next;
        ch[i] = next < n_ch ? next++ : -1;
    }
}

static int view_cells(const ui_view_t *v, int sw, int sh, int page, int n_ch, ui_cell_t *cells)
{
    int ch[UI_VIEW_TILES];
    ui_view_channels(v, page, n_ch, ch);
    for (int i = 0; i < v->n; ++i) {
        const ui_view_tile_t *t = &v->t[i];
        int x0 = edge(t->x, UI_VIEW_GRID, sw, 16), y0 = edge(t->y, UI_VIEW_GRID, sh, 2);
        cells[i] = (ui_cell_t){ ch[i], x0, y0, edge(t->x + t->w, UI_VIEW_GRID, sw, 16) - x0,
                                edge(t->y + t->h, UI_VIEW_GRID, sh, 2) - y0 };
    }
    return v->n;
}

int ui_layout_cells(int sw, int sh, int layout, int page, int n_ch, ui_cell_t *cells)
{
    int cols, rows;
    if (view_of(layout)) {
        int np = ui_layout_pages(layout, n_ch);
        return view_cells(view_of(layout), sw, sh, page < 0 ? 0 : page >= np ? np - 1 : page, n_ch, cells);
    }
    if (!grid_of(layout, &cols, &rows)) return 0;
    int pages = ui_layout_pages(layout, n_ch);
    if (page < 0) page = 0;
    if (page >= pages) page = pages - 1;
    int n = layout == 8 || layout == 10 ? layout : cols * rows;
    for (int i = 0; i < n; ++i) {
        int c = i % cols, r = i / cols, w = 1, h = 1;
        if (layout == 8 || layout == 10) {
            const unsigned char *k = layout == 8 ? k_eight[i] : k_ten[i];
            c = k[0];
            r = k[1];
            w = k[2];
            h = k[3];
        }
        int x0 = edge(c, cols, sw, 16), x1 = edge(c + w, cols, sw, 16);
        int y0 = edge(r, rows, sh, 2), y1 = edge(r + h, rows, sh, 2);
        int ch = page * layout + i;
        cells[i].ch = i < layout && ch < n_ch ? ch : -1;
        cells[i].x = x0;
        cells[i].y = y0;
        cells[i].w = x1 - x0;
        cells[i].h = y1 - y0;
    }
    return n;
}

/* ---- making a view ---------------------------------------------------------------------- */

int ui_view_free(const ui_view_t *v, int skip, int x, int y, int w, int h)
{
    if (x < 0 || y < 0 || w < UI_VIEW_TILE_MIN || h < UI_VIEW_TILE_MIN || x + w > UI_VIEW_GRID || y + h > UI_VIEW_GRID)
        return 0;
    for (int i = 0; i < v->n; ++i) {
        const ui_view_tile_t *t = &v->t[i];
        if (i != skip && x < t->x + t->w && t->x < x + w && y < t->y + t->h && t->y < y + h) return 0;
    }
    return 1;
}

int ui_view_fit(const ui_view_t *v, int skip, int *x, int *y, int w, int h, int reach)
{
    int best = -1, bx = 0, by = 0;
    for (int ny = 0; ny + h <= UI_VIEW_GRID; ++ny)
        for (int nx = 0; nx + w <= UI_VIEW_GRID; ++nx) {
            int dx = nx - *x, dy = ny - *y, d = dx * dx + dy * dy;
            if (dx > reach || dx < -reach || dy > reach || dy < -reach || (best >= 0 && d >= best)) continue;
            if (!ui_view_free(v, skip, nx, ny, w, h)) continue;
            best = d;
            bx = nx;
            by = ny;
        }
    if (best < 0) return -1;
    *x = bx;
    *y = by;
    return 0;
}

/* `p` with its length `len` to the nearest of the edges in `e`. */
static int snap(int p, int len, const int *e, int n)
{
    int best = p, far = UI_VIEW_TILE_MIN;
    for (int i = 0; i < n; ++i)
        for (int k = 0; k < 2; ++k) {
            int q = k ? e[i] - len : e[i], d = q > p ? q - p : p - q;
            if (q < 0 || q + len > UI_VIEW_GRID || d >= far) continue;
            far = d;
            best = q;
        }
    return best;
}

void ui_view_snap(const ui_view_t *v, int skip, int *x, int *y, int w, int h)
{
    int ex[2 + 2 * UI_VIEW_TILES] = { 0, UI_VIEW_GRID }, ey[2 + 2 * UI_VIEW_TILES] = { 0, UI_VIEW_GRID }, n = 2;
    for (int i = 0; i < v->n; ++i) {
        if (i == skip) continue;
        ex[n] = v->t[i].x;
        ey[n++] = v->t[i].y;
        ex[n] = v->t[i].x + v->t[i].w;
        ey[n++] = v->t[i].y + v->t[i].h;
    }
    *x = snap(*x, w, ex, n);
    *y = snap(*y, h, ey, n);
}

int ui_view_sort(ui_view_t *v, int sel)
{
    for (int i = 1; i < v->n; ++i)
        for (int k = i; k > 0; --k) {
            ui_view_tile_t a = v->t[k - 1], b = v->t[k];
            if (a.y < b.y || (a.y == b.y && a.x <= b.x)) break;
            v->t[k - 1] = b;
            v->t[k] = a;
            if (sel == k) sel = k - 1;
            else if (sel == k - 1) sel = k;
        }
    return sel;
}

int ui_view_from(ui_view_t *v, int layout)
{
    int cols, rows;
    if (!grid_of(layout, &cols, &rows) || layout > UI_VIEW_TILES || layout == 32 || UI_VIEW_GRID % cols) return -1;
    enum { K = 16 };                    /* the edges' step, so none is moved */
    ui_cell_t c[UI_LAYOUT_MAX];
    v->n = ui_layout_cells(UI_VIEW_GRID * K, UI_VIEW_GRID * K, layout, 0, layout, c);
    for (int i = 0; i < v->n; ++i)
        v->t[i] = (ui_view_tile_t){ (unsigned char)(c[i].x / K), (unsigned char)(c[i].y / K),
                                    (unsigned char)(c[i].w / K), (unsigned char)(c[i].h / K), 0 };
    return 0;
}
