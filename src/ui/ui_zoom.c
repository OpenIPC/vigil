/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_zoom.c — digital zoom of a video tile (ui_zoom.h). */
#include <math.h>
#include <stdio.h>

#include "icons.h"
#include "ui_app.h"
#include "ui_theme.h"
#include "ui_zoom.h"

#define DRAG_PX  UI_PX(8)       /* a press that moves less is a click */
#define SEL_MIN  UI_PX(16)      /* a smaller rectangle is no selection */
#define NEAR_1X  1.02           /* closer than this to 1x is 1x */

enum { DRAG_NONE, DRAG_MAYBE, DRAG_PAN, DRAG_SELECT };

/* ---- the rectangle ----------------------------------------------------------------------- */

void ui_zoom_none(ui_rect_t *z) { *z = (ui_rect_t){ 0, 0, UI_ZOOM_ONE, UI_ZOOM_ONE }; }

int ui_zoom_on(const ui_rect_t *z) { return z->w > 0 && z->w < UI_ZOOM_ONE; }

double ui_zoom_factor(const ui_rect_t *z) { return ui_zoom_on(z) ? (double)UI_ZOOM_ONE / z->w : 1.0; }

static int clampi(long v, long lo, long hi) { return (int)(v < lo ? lo : v > hi ? hi : v); }

/* A side `s` (UI_ZOOM_ONE units) at corner nx, ny, kept inside the tile. */
static void put(ui_rect_t *z, double nx, double ny, int s)
{
    if (s >= UI_ZOOM_ONE) {
        ui_zoom_none(z);
        return;
    }
    z->w = z->h = s;
    z->x = clampi(lround(nx), 0, UI_ZOOM_ONE - s);
    z->y = clampi(lround(ny), 0, UI_ZOOM_ONE - s);
}

static int side_of(double f)
{
    if (f > UI_ZOOM_MAX) f = UI_ZOOM_MAX;
    if (f < NEAR_1X) return UI_ZOOM_ONE;
    return (int)lround(UI_ZOOM_ONE / f);
}

void ui_zoom_scale(ui_rect_t *z, double f, int px, int py, int tw, int th)
{
    if (tw <= 0 || th <= 0) return;
    if (!ui_zoom_on(z)) ui_zoom_none(z);
    int s = side_of(ui_zoom_factor(z) * f);
    /* the point under px, py, in the tile's units, stays under it */
    double u = (double)px / tw, v = (double)py / th;
    double ax = z->x + u * z->w, ay = z->y + v * z->h;
    put(z, ax - u * s, ay - v * s, s);
}

void ui_zoom_wheel(ui_rect_t *z, int steps, int px, int py, int tw, int th)
{
    ui_zoom_scale(z, pow(2.0, (double)steps / UI_ZOOM_NOTCH), px, py, tw, th);
}

void ui_zoom_pan(ui_rect_t *z, int dx, int dy, int tw, int th)
{
    if (!ui_zoom_on(z) || tw <= 0 || th <= 0) return;
    put(z, z->x - (double)dx * z->w / tw, z->y - (double)dy * z->h / th, z->w);
}

void ui_zoom_area(ui_rect_t *z, int x, int y, int w, int h, int tw, int th)
{
    if (tw <= 0 || th <= 0 || w <= 0 || h <= 0) return;
    if (!ui_zoom_on(z)) ui_zoom_none(z);
    double sw = (double)w / tw * z->w, sh = (double)h / th * z->h, s = sw > sh ? sw : sh;
    double cx = z->x + (x + w / 2.0) / tw * z->w, cy = z->y + (y + h / 2.0) / th * z->h;
    int side = side_of(UI_ZOOM_ONE / s);
    put(z, cx - side / 2.0, cy - side / 2.0, side);
}

/* ---- the tile's gestures ------------------------------------------------------------------ */

static void tile_area(ui_zoom_t *zm, lv_area_t *a) { lv_obj_get_coords(zm->obj, a); }

static int usable(ui_zoom_t *zm) { return !zm->allowed || zm->allowed(zm->user); }

static void chip_update(ui_zoom_t *zm)
{
    if (!ui_zoom_on(&zm->z)) {
        lv_obj_add_flag(zm->chip, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    char t[16];
    snprintf(t, sizeof t, "%.1fx", ui_zoom_factor(&zm->z));
    lv_label_set_text(zm->chip_text, t);
    lv_obj_remove_flag(zm->chip, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(zm->chip);
}

static void changed(ui_zoom_t *zm, const ui_rect_t *was)
{
    if (was->x == zm->z.x && was->y == zm->z.y && was->w == zm->z.w && was->h == zm->z.h) return;
    chip_update(zm);
    if (zm->apply) zm->apply(zm->user, ui_zoom_on(&zm->z) ? &zm->z : NULL);
}

static void sel_drop(ui_zoom_t *zm)
{
    zm->has_sel = 0;
    lv_obj_add_flag(zm->box, LV_OBJ_FLAG_HIDDEN);
}

/* The box over tile pixels a (from the tile's corner); children sit in
 * the tile's content area, inside its divider. */
static void sel_show(ui_zoom_t *zm, const lv_area_t *a)
{
    lv_area_t t, c;
    tile_area(zm, &t);
    lv_obj_get_content_coords(zm->obj, &c);
    lv_obj_set_pos(zm->box, a->x1 - (c.x1 - t.x1), a->y1 - (c.y1 - t.y1));
    lv_obj_set_size(zm->box, lv_area_get_width(a), lv_area_get_height(a));
    lv_obj_remove_flag(zm->box, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(zm->box);
}

static int pointer_at(lv_point_t *p)
{
    lv_indev_t *in = lv_indev_active();
    if (!in || lv_indev_get_type(in) != LV_INDEV_TYPE_POINTER) return 0;
    lv_indev_get_point(in, p);
    return 1;
}

static void press_cb(lv_event_t *e)
{
    ui_zoom_t *zm = lv_event_get_user_data(e);
    lv_event_code_t code = lv_event_get_code(e);
    lv_point_t p;
    if (code == LV_EVENT_PRESSED) {
        zm->taken = 0;
        zm->drag = DRAG_NONE;
        if (!pointer_at(&p) || !usable(zm)) return;
        zm->down = zm->last = p;
        zm->drag = DRAG_MAYBE;
        return;
    }
    if (zm->drag == DRAG_NONE || !pointer_at(&p)) return;
    lv_area_t t;
    tile_area(zm, &t);
    int tw = lv_area_get_width(&t), th = lv_area_get_height(&t);
    if (code == LV_EVENT_PRESSING) {
        if (zm->drag == DRAG_MAYBE) {
            if (LV_ABS(p.x - zm->down.x) < DRAG_PX && LV_ABS(p.y - zm->down.y) < DRAG_PX) return;
            if (ui_zoom_on(&zm->z)) zm->drag = DRAG_PAN;
            else if (zm->select) zm->drag = DRAG_SELECT;
            else {
                zm->drag = DRAG_NONE;           /* a drag that means nothing here: still the tile's click */
                return;
            }
            if (zm->has_sel) sel_drop(zm);
        }
        if (zm->drag == DRAG_PAN) {
            ui_rect_t was = zm->z;
            ui_zoom_pan(&zm->z, p.x - zm->last.x, p.y - zm->last.y, tw, th);
            zm->last = p;
            changed(zm, &was);
        } else {
            lv_area_t a = { LV_MIN(zm->down.x, p.x), LV_MIN(zm->down.y, p.y), LV_MAX(zm->down.x, p.x),
                            LV_MAX(zm->down.y, p.y) };
            a.x1 = LV_MAX(a.x1, t.x1) - t.x1;
            a.y1 = LV_MAX(a.y1, t.y1) - t.y1;
            a.x2 = LV_MIN(a.x2, t.x2) - t.x1;
            a.y2 = LV_MIN(a.y2, t.y2) - t.y1;
            zm->sel = a;
            zm->has_sel = 1;
            sel_show(zm, &a);
        }
        return;
    }
    /* RELEASED (before CLICKED) or PRESS_LOST */
    int drag = zm->drag;
    zm->drag = DRAG_NONE;
    if (drag == DRAG_PAN) {
        zm->taken = 1;
    } else if (drag == DRAG_SELECT) {
        zm->taken = 1;
        if (lv_area_get_width(&zm->sel) < SEL_MIN || lv_area_get_height(&zm->sel) < SEL_MIN) sel_drop(zm);
    } else if (zm->has_sel && code == LV_EVENT_RELEASED) {
        /* a click with a selection up: inside, zoomed to it; either way it goes */
        zm->taken = 1;
        lv_area_t s = zm->sel;
        sel_drop(zm);
        int x = p.x - t.x1, y = p.y - t.y1;
        if (x >= s.x1 && x <= s.x2 && y >= s.y1 && y <= s.y2 && usable(zm)) {
            ui_rect_t was = zm->z;
            ui_zoom_area(&zm->z, s.x1, s.y1, lv_area_get_width(&s), lv_area_get_height(&s), tw, th);
            changed(zm, &was);
        }
    }
}

static void chip_cb(lv_event_t *e) { ui_zoom_reset(lv_event_get_user_data(e)); }

void ui_zoom_attach(ui_zoom_t *zm, lv_obj_t *tile, int select, void (*apply)(void *user, const ui_rect_t *z),
                    int (*allowed)(void *user), void *user)
{
    *zm = (ui_zoom_t){ .obj = tile, .apply = apply, .allowed = allowed, .user = user, .select = select };
    ui_zoom_none(&zm->z);
    lv_obj_add_event_cb(tile, press_cb, LV_EVENT_PRESSED, zm);
    lv_obj_add_event_cb(tile, press_cb, LV_EVENT_PRESSING, zm);
    lv_obj_add_event_cb(tile, press_cb, LV_EVENT_RELEASED, zm);
    lv_obj_add_event_cb(tile, press_cb, LV_EVENT_PRESS_LOST, zm);

    /* A thin opaque outline, nothing inside: the video shows through. */
    zm->box = lv_obj_create(tile);
    ui_plain(zm->box);
    ui_inert(zm->box);
    lv_obj_add_flag(zm->box, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_set_style_border_color(zm->box, UI_C(ACCENT), 0);
    lv_obj_set_style_border_width(zm->box, LV_MAX(1, UI_PX(2)), 0);
    lv_obj_add_flag(zm->box, LV_OBJ_FLAG_HIDDEN);

    /* The chip: opaque, as everything over the video (a translucent edge
     * over a colour-keyed hole shows the key). */
    lv_obj_t *c = lv_obj_create(tile);
    ui_plain(c);
    lv_obj_set_size(c, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_layout(c, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(c, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_hor(c, VG_SPACE_SM, 0);
    lv_obj_set_style_pad_ver(c, UI_PX(3), 0);
    lv_obj_set_style_pad_column(c, VG_SPACE_XS, 0);
    lv_obj_set_style_bg_color(c, UI_C(PANEL), 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(c, UI_C(LINE), 0);
    lv_obj_set_style_border_width(c, 1, 0);
    lv_obj_set_style_bg_color(c, UI_C(HOVER), LV_STATE_HOVERED);
    lv_obj_set_style_border_color(c, UI_C(ACCENT), LV_STATE_HOVERED);
    lv_obj_set_style_bg_color(c, UI_C(PANEL2), LV_STATE_PRESSED);
    lv_obj_add_flag(c, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_CLICK_FOCUSABLE);
    lv_obj_add_event_cb(c, chip_cb, LV_EVENT_CLICKED, zm);
    ui_icon(c, &ui_icon_zoom, VG_COLOR_ACCENT);
    zm->chip_text = ui_label(c, "1.0x", VG_FONT_SM_LV, UI_C(TEXT));
    ui_tnum(zm->chip_text);
    ui_icon(c, &ui_icon_tb_close, VG_COLOR_TEXT2);
    lv_obj_align(c, LV_ALIGN_TOP_LEFT, VG_SPACE_SM, VG_SPACE_SM);
    lv_obj_add_flag(c, LV_OBJ_FLAG_HIDDEN);
    zm->chip = c;
}

lv_obj_t *ui_zoom_chip(ui_zoom_t *zm) { return zm->chip; }

int ui_zoom_wheel_at(ui_zoom_t *zm, int steps, const lv_point_t *p)
{
    if (!zm->obj || !steps) return 0;
    lv_area_t t;
    tile_area(zm, &t);
    if (p->x < t.x1 || p->x > t.x2 || p->y < t.y1 || p->y > t.y2 || !usable(zm)) return 0;
    if (zm->has_sel) sel_drop(zm);
    ui_rect_t was = zm->z;
    ui_zoom_wheel(&zm->z, steps, p->x - t.x1, p->y - t.y1, lv_area_get_width(&t), lv_area_get_height(&t));
    changed(zm, &was);
    return 1;
}

void ui_zoom_step(ui_zoom_t *zm, int steps)
{
    if (!zm->obj || !usable(zm)) return;
    lv_area_t t;
    tile_area(zm, &t);
    int tw = lv_area_get_width(&t), th = lv_area_get_height(&t);
    ui_rect_t was = zm->z;
    ui_zoom_wheel(&zm->z, steps, tw / 2, th / 2, tw, th);
    changed(zm, &was);
}

int ui_zoom_escape(ui_zoom_t *zm)
{
    if (!zm->obj) return 0;
    if (zm->has_sel) {
        sel_drop(zm);
        return 1;
    }
    if (!ui_zoom_on(&zm->z)) return 0;
    ui_zoom_reset(zm);
    return 1;
}

void ui_zoom_reset(ui_zoom_t *zm)
{
    if (!zm->obj) return;
    if (zm->has_sel) sel_drop(zm);
    zm->drag = DRAG_NONE;
    ui_rect_t was = zm->z;
    ui_zoom_none(&zm->z);
    changed(zm, &was);
}

int ui_zoom_click_taken(ui_zoom_t *zm)
{
    int t = zm->taken;
    zm->taken = 0;
    return t;
}
