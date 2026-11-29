/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_zoom.h — digital zoom of a video tile: the pointer and the wheel
 * turned into the part of the tile to show (model->zoom, the platform's
 * hal_display_set_zoom), for the live view and PLAYBACK alike.
 *
 * The zoom is a rectangle of the tile in UI_ZOOM_ONE units of its width
 * and height, always as wide as high in those units, so the picture keeps
 * its shape: the whole tile is 1x, UI_ZOOM_ONE / 8 wide is 8x.
 *
 * Gestures (ui_zoom_attach on the tile's object):
 *   wheel             in or out about the point under the pointer, which
 *                     stays under it (ui_zoom_wheel_at; 3 notches double)
 *   left drag, 1x     with `select`: a rectangle drawn over the video; a
 *                     click inside it zooms to it (grown to the tile's
 *                     shape), a click outside or Esc drops it
 *   left drag, zoomed the picture follows the pointer (pan)
 *   chip              "2.0x" in a corner while zoomed: a click is 1x
 * A press that moves less than a few pixels is a click and goes on to
 * the tile (selecting it, double click); one that dragged, or that zoomed
 * to or dropped a selection, does not (ui_zoom_click_taken). */
#ifndef UI_ZOOM_H
#define UI_ZOOM_H

#include "lvgl.h"
#include "ui_model.h"

#define UI_ZOOM_ONE   65536
#define UI_ZOOM_MAX   8         /* times */
#define UI_ZOOM_NOTCH 3         /* wheel notches a doubling */

/* ---- the zoom rectangle, in a tw x th tile (its pixels, from its corner) ---- */

void   ui_zoom_none(ui_rect_t *z);
int    ui_zoom_on(const ui_rect_t *z);             /* not 1x */
double ui_zoom_factor(const ui_rect_t *z);         /* 1 .. UI_ZOOM_MAX */
/* f times larger (smaller below 1) about point px, py, between 1x and
 * UI_ZOOM_MAX, the point staying where it is unless an edge of the
 * picture would come inside the tile (it is kept inside). */
void   ui_zoom_scale(ui_rect_t *z, double f, int px, int py, int tw, int th);
/* `steps` wheel notches (> 0: in) about px, py. */
void   ui_zoom_wheel(ui_rect_t *z, int steps, int px, int py, int tw, int th);
/* The picture moved by dx, dy tile pixels (it follows the pointer),
 * inside its edges. */
void   ui_zoom_pan(ui_rect_t *z, int dx, int dy, int tw, int th);
/* To what the tile shows at x, y, w x h now, grown to the tile's shape
 * about its middle, at most UI_ZOOM_MAX, inside the picture. */
void   ui_zoom_area(ui_rect_t *z, int x, int y, int w, int h, int tw, int th);

/* ---- a tile's gestures ---------------------------------------------------- */

typedef struct {
    lv_obj_t  *obj;                         /* the tile: the video under it */
    ui_rect_t  z;
    /* The zoom changed: show it (model->zoom). */
    void     (*apply)(void *user, const ui_rect_t *z);
    /* Zoom may be used now (a picture there, nothing over it); NULL: always. */
    int      (*allowed)(void *user);
    void      *user;
    int        select;                      /* area selection offered (single view) */
    int        drag, taken;
    lv_point_t down, last;
    lv_area_t  sel;                         /* the selection, tile pixels; box shown */
    int        has_sel;
    lv_obj_t  *box, *chip, *chip_text;
} ui_zoom_t;

/* `zm` follows `tile`'s pointer events from now on (zm lives as long as
 * the tile does); the selection box and the chip are made inside it,
 * the chip hidden until a zoom, at the top left (move it with
 * ui_zoom_chip). Starts at 1x without calling apply. */
void      ui_zoom_attach(ui_zoom_t *zm, lv_obj_t *tile, int select, void (*apply)(void *user, const ui_rect_t *z),
                         int (*allowed)(void *user), void *user);
lv_obj_t *ui_zoom_chip(ui_zoom_t *zm);
/* The wheel at screen point `p`: 1 when it was over this tile and zoomed
 * (or would have: at the limit), 0 to pass it on. */
int       ui_zoom_wheel_at(ui_zoom_t *zm, int steps, const lv_point_t *p);
/* `steps` notches about the tile's middle (the keyboard's + and -). */
void      ui_zoom_step(ui_zoom_t *zm, int steps);
/* Esc: the selection dropped, or else the zoom back to 1x; 0 when there
 * was neither. */
int       ui_zoom_escape(ui_zoom_t *zm);
/* 1x, the selection dropped (apply called if it was zoomed). */
void      ui_zoom_reset(ui_zoom_t *zm);
/* The click LVGL is about to send the tile ended a drag or a selection:
 * 1 once, for the tile's own click handler to ignore it. */
int       ui_zoom_click_taken(ui_zoom_t *zm);

#endif /* UI_ZOOM_H */
