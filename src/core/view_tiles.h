/* SPDX-License-Identifier: GPL-3.0-or-later */
/* view_tiles.h — a split view of the user's own (views[], docs/ui.md
 * "Views"): where its windows are.
 *
 * The screen is a grid of VIEW_GRID x VIEW_GRID units, so a unit is a
 * 24th of the width by a 24th of the height: a window as many units high
 * as wide has the screen's shape (16:9), twice as wide as high is two of
 * them side by side (a panoramic camera's 32:9), and three times as high
 * as wide a camera turned on its side (9:16, within 5 %). 24 is what the
 * splits by 2, 3, 4, 6 and 8 have in common.
 *
 * Written "x,y,w,h" or "x,y,w,h,CAM" a window, spaces between: CAM (from
 * 1) stays in that window on every page; the others take the remaining
 * cameras in order. What no window covers stays black. */
#ifndef VIEW_TILES_H
#define VIEW_TILES_H

#include <stddef.h>

#define VIEW_GRID      24
#define VIEW_TILE_MIN  3                /* units, either way: a window of the 8 x 8 split */
#define VIEW_TILES_MAX 36

typedef struct {
    unsigned char x, y, w, h;           /* units */
    unsigned char cam;                  /* 1..; 0: the next in order */
} view_tile_t;

/* The windows of `s` into `t` (VIEW_TILES_MAX of them): their number, or
 * -1 with `msg`: none, too many, outside the grid, one over another, a
 * camera in two. */
int view_tiles_parse(const char *s, view_tile_t *t, char *msg, size_t cap);

/* `n` windows as text. */
void view_tiles_text(const view_tile_t *t, int n, char *out, size_t cap);

#endif /* VIEW_TILES_H */
