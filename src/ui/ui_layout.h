/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_layout.h — where the tiles of the live view are: 1, 4, 8, 9, 10,
 * 16, 25, 32, 36 or 64 windows over the whole screen. Plain C (no LVGL), shared by the
 * UI, which paints the tiles as holes, and the app, which places the
 * channels' video in the same rectangles (channels_set_tiles), so the two
 * always agree.
 *
 *   1, 4, 9, 16, 25, 36, 64   N x N grids
 *   8                 a 4 x 4 grid: one window 3 x 3 cells at the top
 *                     left, three down the right, four along the bottom
 *   10                a 4 x 4 grid: two windows 2 x 2 cells across the
 *                     top, then two rows of four
 *   32                a 6 x 6 grid, the last 4 cells left without a
 *                     channel (kept for the grid's aspect; offered
 *                     instead of 36 where the board has up to 32 channels)
 */
#ifndef UI_LAYOUT_H
#define UI_LAYOUT_H

#define UI_LAYOUT_MAX 64             /* cells of a page at most */

/* The views of the user's own (views[], the core's view_tiles.h): windows on
 * a grid of UI_VIEW_GRID x UI_VIEW_GRID units over the screen, each with its
 * camera (from 1) or the next in order (0). View i is the layout
 * UI_LAYOUT_VIEW + i of every function here, as ui_layout_views gave them. */
#define UI_LAYOUT_VIEW   1000
#define UI_VIEWS_MAX     12
#define UI_VIEW_TILES    36
#define UI_VIEW_GRID     24
#define UI_VIEW_TILE_MIN 3
typedef struct {
    unsigned char x, y, w, h, cam;
} ui_view_tile_t;
typedef struct {
    char           name[48];
    int            n;
    ui_view_tile_t t[UI_VIEW_TILES];
} ui_view_t;

typedef struct {
    int ch;                 /* channel shown in this cell (0-based), -1: none */
    int x, y, w, h;
} ui_cell_t;

/* The layouts, smallest first, and their number. */
extern const int ui_layouts[];
extern const int ui_n_layouts;

/* Is `layout` (windows per page) one of ui_layouts? */
int ui_layout_valid(int layout);

/* A short name of the grid: "1x1", "2x2", "1+7", "3x3", "2+8", "4x4", "5x5", "8x4", "6x6", "8x8".
 * The configuration's value; "8x4" is the 32 windows' (drawn 6 x 6 now,
 * the name kept so files and API clients keep working). */
const char *ui_layout_name(int layout);

/* What the screen calls it: the name, except "32" and "36" for the two
 * drawn 6 x 6 (the Split menu adds the grid). */
const char *ui_layout_label(int layout);

/* The grid a layout is drawn on, "6x6" for 32 and 36 ("1+7" for 8, "2+8" for 10). */
const char *ui_layout_grid(int layout);

/* Pages needed to show `n_ch` channels `layout` at a time (at least 1). */
int ui_layout_pages(int layout, int n_ch);

/* The cells of page `page` (clamped to the pages there are) on a sw x sh
 * screen: `layout` of them (36 for 32: its spare cells, always -1), the
 * large windows of 8 and 10 first and then row by row, channel page * layout + i
 * in cell i (-1 past n_ch). The cells
 * cover the screen exactly, with no gaps; vertical edges are on multiples
 * of 16 pixels and horizontal ones even, which every platform's video
 * layer can place exactly (SigmaStar's display windows start on 16-pixel
 * columns). Returns the number of cells, 0 for an invalid layout. */
int ui_layout_cells(int sw, int sh, int layout, int page, int n_ch, ui_cell_t *cells);

/* The page of `layout` that shows channel `ch`. */
int ui_layout_page_of(int layout, int ch);

/* The views there are now (copied; the UI's thread). */
void ui_layout_views(const ui_view_t *v, int n);

/* The channel (0-based, -1 none) each window of `v` shows on `page`: a
 * window's own camera on every page, the others' the remaining channels in
 * order. */
void ui_view_channels(const ui_view_t *v, int page, int n_ch, int *ch);

/* ---- making a view ------------------------------------------------------------------ */

/* Nothing but window `skip` (-1 none) in the rectangle, all on the grid. */
int ui_view_free(const ui_view_t *v, int skip, int x, int y, int w, int h);
/* The free place for w x h nearest to *x, *y, at most `reach` units away
 * either way; 0 with it in *x, *y, -1 none. */
int ui_view_fit(const ui_view_t *v, int skip, int *x, int *y, int w, int h, int reach);
/* *x, *y moved to the screen's edges, or a window's, less than the smallest
 * window away: a gap nothing fits in is not left by accident. */
void ui_view_snap(const ui_view_t *v, int skip, int *x, int *y, int w, int h);
/* The windows top to bottom, left to right: the order cameras take them.
 * Returns where window `sel` went. */
int ui_view_sort(ui_view_t *v, int sel);
/* `layout`'s windows as `v`'s; -1 when the grid does not divide so. */
int ui_view_from(ui_view_t *v, int layout);

#endif /* UI_LAYOUT_H */
