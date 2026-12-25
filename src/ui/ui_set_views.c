/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_set_views.c — Display > Views: split views of the user's own, put
 * together from windows of any size (docs/ui.md, "Views").
 *
 * The screen is drawn small, its windows dragged about on it; beside it the
 * shapes to drag in (or click): the usual 16:9, a panoramic camera's two
 * side by side, a corridor camera's upright one. Everything is edited in a
 * copy; the header's Save stores all the views. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "icons.h"
#include "ui_i18n.h"
#include "ui_layout.h"
#include "ui_scale.h"
#include "ui_settings.h"
#include "ui_theme.h"

#define G        UI_VIEW_GRID
#define N(a)     (int)(sizeof(a) / sizeof((a)[0]))
#define PAL_W    UI_PX(256)
#define HANDLE   UI_PX(12)
#define DRAG_MIN 5                      /* px: less is a click */
#define REACH    3                      /* units a dropped window may slip to fit */

enum { DRAG_NONE, DRAG_WAIT, DRAG_MOVE, DRAG_SIZE, DRAG_ADD };

typedef struct {
    ui_set_t      *s;
    lv_obj_t      *pane, *body;
    ui_view_t      v[UI_VIEWS_MAX], was[UI_VIEWS_MAX];
    int            origin[UI_VIEWS_MAX];    /* the stored view this one was read as, -1 new */
    int            n, n_was, cur, sel;
    lv_obj_t      *dd, *name, *canvas, *cam, *del_win, *ghost;
    int            uw, uh;                  /* a unit, px */
    int            drag, moved, ok, swap;
    ui_view_tile_t cand;
    lv_point_t     from;
    int            off_x, off_y;            /* the pointer in the window dragged, px */
} views_t;

static views_t *g_vw;           /* the page shown (the tests') */
static int      g_new;          /* open with a new view (the Split menu's) */

/* The shapes: windows in units, small to large. */
typedef struct {
    const char   *name;
    unsigned char s[4][2];
} shape_t;
static const shape_t k_shapes[] = {
    { N_("Normal 16:9"), { { 6, 6 }, { 8, 8 }, { 12, 12 }, { 18, 18 } } },
    { N_("Panoramic 32:9"), { { 12, 6 }, { 16, 8 }, { 24, 12 } } },
    { N_("Corridor 9:16"), { { 4, 12 }, { 6, 18 }, { 8, 24 } } },
};

/* The ready splits a view can start from (the 24 units divide so). */
static const int k_from[] = { 1, 4, 8, 9, 10, 16, 36 };

static void body_build(views_t *w);

static ui_view_t *cur_view(views_t *w) { return w->cur >= 0 && w->cur < w->n ? &w->v[w->cur] : NULL; }

static const char *shape_text(int w, int h) { return w == h ? "16:9" : w == 2 * h ? "32:9" : h == 3 * w ? "9:16" : ""; }

/* ---- the window selected ---------------------------------------------------------------- */

static void sel_sync(views_t *w)
{
    ui_view_t *v = cur_view(w);
    if (!v || !w->canvas) return;
    if (w->sel >= v->n) w->sel = v->n - 1;
    int on = w->sel >= 0;
    lv_dropdown_set_selected(w->cam, on ? v->t[w->sel].cam : 0);
    lv_obj_set_state(w->cam, LV_STATE_DISABLED, !on);
    lv_obj_set_state(w->del_win, LV_STATE_DISABLED, !on);
    lv_obj_invalidate(w->canvas);
}

static void put(views_t *w, int x, int y, int cw, int ch)
{
    ui_view_t *v = cur_view(w);
    if (v->n >= UI_VIEW_TILES) {
        ui_toast(UI_TOAST_WARN, _("%d windows at most"), UI_VIEW_TILES);
        return;
    }
    if (ui_view_fit(v, -1, &x, &y, cw, ch, G) < 0) {
        ui_toast(UI_TOAST_WARN, _("No room for this window"));
        return;
    }
    v->t[v->n] = (ui_view_tile_t){ (unsigned char)x, (unsigned char)y, (unsigned char)cw, (unsigned char)ch, 0 };
    w->sel = ui_view_sort(v, v->n++);
    sel_sync(w);
}

static void win_remove(views_t *w)
{
    ui_view_t *v = cur_view(w);
    if (!v || w->sel < 0 || w->sel >= v->n) return;
    memmove(&v->t[w->sel], &v->t[w->sel + 1], sizeof v->t[0] * (size_t)(v->n - w->sel - 1));
    --v->n;
    if (w->sel >= v->n) w->sel = v->n - 1;
    sel_sync(w);
}

static void del_win_cb(lv_event_t *e) { win_remove(lv_event_get_user_data(e)); }

static void cam_cb(lv_event_t *e)
{
    views_t *w = lv_event_get_user_data(e);
    ui_view_t *v = cur_view(w);
    if (!v || w->sel < 0 || w->sel >= v->n) return;
    int cam = (int)lv_dropdown_get_selected(w->cam);
    /* a camera has one window: the other one takes the next in order */
    for (int i = 0; cam && i < v->n; ++i)
        if (v->t[i].cam == cam) v->t[i].cam = 0;
    v->t[w->sel].cam = (unsigned char)cam;
    lv_obj_invalidate(w->canvas);
}

/* ---- the small screen --------------------------------------------------------------------- */

static void unit_area(const views_t *w, const lv_area_t *c, const ui_view_tile_t *t, lv_area_t *a)
{
    *a = (lv_area_t){ c->x1 + t->x * w->uw, c->y1 + t->y * w->uh, c->x1 + (t->x + t->w) * w->uw - 1,
                      c->y1 + (t->y + t->h) * w->uh - 1 };
}

static void draw_text(lv_layer_t *l, const lv_area_t *in, int dy, const char *text, const lv_font_t *f, lv_color_t c)
{
    int lh = lv_font_get_line_height(f), y = (in->y1 + in->y2 + 1 - lh) / 2 + dy;
    if (y < in->y1 || y + lh > in->y2 + 1) return;
    lv_draw_label_dsc_t d;
    lv_draw_label_dsc_init(&d);
    d.font = f;
    d.color = c;
    d.align = LV_TEXT_ALIGN_CENTER;
    d.text = text;
    d.text_local = 1;
    lv_area_t a = { in->x1 + 1, y, in->x2 - 1, y + lh };
    lv_draw_label(l, &d, &a);
}

static void draw_cb(lv_event_t *e)
{
    views_t *w = lv_event_get_user_data(e);
    const ui_view_t *v = cur_view(w);
    if (!v) return;
    lv_layer_t *l = lv_event_get_layer(e);
    lv_area_t c, a;
    lv_obj_get_coords(w->canvas, &c);
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    int busy = w->drag >= DRAG_MOVE;
    if (busy) {                                 /* the grid windows snap to */
        d.bg_color = UI_C(LINE);
        d.bg_opa = LV_OPA_50;
        for (int i = 1; i < G; ++i) {
            lv_area_t x = { c.x1 + i * w->uw, c.y1, c.x1 + i * w->uw, c.y2 };
            lv_area_t y = { c.x1, c.y1 + i * w->uh, c.x2, c.y1 + i * w->uh };
            lv_draw_rect(l, &d, &x);
            lv_draw_rect(l, &d, &y);
        }
    }
    int ch[UI_VIEW_TILES];
    ui_view_channels(v, 0, ui_model()->channels, ch);
    for (int i = 0; i < v->n; ++i) {
        const ui_view_tile_t *t = &v->t[i];
        int on = i == w->sel, away = on && (w->drag == DRAG_MOVE || w->drag == DRAG_SIZE);
        unit_area(w, &c, t, &a);
        lv_draw_rect_dsc_init(&d);
        d.bg_color = on ? UI_C(ACCENT) : UI_C(PANEL);
        d.bg_opa = away ? LV_OPA_20 : on ? LV_OPA_40 : LV_OPA_COVER;
        d.border_color = on ? UI_C(ACCENT) : UI_C(LINE);
        d.border_width = on ? 2 : 1;
        lv_draw_rect(l, &d, &a);
        if (away) continue;
        /* the camera kept here in bright letters, the one in order muted */
        char text[24] = "-";
        if (t->cam || ch[i] >= 0) snprintf(text, sizeof text, "CAM%d", t->cam ? t->cam : ch[i] + 1);
        const char *shape = shape_text(t->w, t->h);
        int lh = lv_font_get_line_height(VG_FONT_SM_LV), two = shape[0] && t->h * w->uh > 2 * lh + 4;
        draw_text(l, &a, two ? -lh / 2 : 0, text, VG_FONT_SM_LV, t->cam ? UI_C(TEXT) : UI_C(TEXT2));
        if (two) draw_text(l, &a, lh / 2, shape, VG_FONT_SM_LV, UI_C(TEXT2));
        if (on && !busy) {
            lv_draw_rect_dsc_init(&d);
            d.bg_color = UI_C(ACCENT);
            d.bg_opa = LV_OPA_COVER;
            lv_area_t k = { a.x2 - HANDLE + 1, a.y2 - HANDLE + 1, a.x2, a.y2 };
            lv_draw_rect(l, &d, &k);
        }
    }
    if (busy && w->cand.w) {
        unit_area(w, &c, &w->cand, &a);
        lv_draw_rect_dsc_init(&d);
        d.bg_color = d.border_color = w->ok ? UI_C(OK) : UI_C(BAD);
        d.bg_opa = LV_OPA_40;
        d.border_width = 2;
        lv_draw_rect(l, &d, &a);
        const char *shape = shape_text(w->cand.w, w->cand.h);
        if (shape[0]) draw_text(l, &a, 0, shape, VG_FONT_SM_LV, UI_C(TEXT));
    }
}

static int round_div(int a, int b) { return (a >= 0 ? a + b / 2 : a - b / 2) / b; }

/* Where the window dragged would go with its corner at px, py on the small
 * screen: there, or the nearest free place, or another's of its size (they
 * change places); not ok, where the pointer has it. */
static void aim(views_t *w, int px, int py, int cw, int ch, int skip, const lv_point_t *at)
{
    const ui_view_t *v = cur_view(w);
    int x = LV_CLAMP(0, round_div(px, w->uw), G - cw), y = LV_CLAMP(0, round_div(py, w->uh), G - ch);
    ui_view_snap(v, skip, &x, &y, cw, ch);
    w->swap = -1;
    w->ok = !ui_view_fit(v, skip, &x, &y, cw, ch, REACH);
    if (!w->ok && skip >= 0) {
        int ux = at->x / w->uw, uy = at->y / w->uh;
        for (int i = 0; i < v->n; ++i) {
            const ui_view_tile_t *t = &v->t[i];
            if (i == skip || t->w != cw || t->h != ch || ux < t->x || uy < t->y || ux >= t->x + cw || uy >= t->y + ch)
                continue;
            w->swap = i;
            w->ok = 1;
            x = t->x;
            y = t->y;
        }
    }
    w->cand = (ui_view_tile_t){ (unsigned char)x, (unsigned char)y, (unsigned char)cw, (unsigned char)ch, 0 };
}

static void canvas_press_cb(lv_event_t *e)
{
    views_t *w = lv_event_get_user_data(e);
    ui_view_t *v = cur_view(w);
    lv_indev_t *in = lv_indev_active();
    if (!v || !in || lv_indev_get_type(in) != LV_INDEV_TYPE_POINTER) return;
    lv_point_t p;
    lv_indev_get_point(in, &p);
    lv_area_t a;
    lv_obj_get_coords(w->canvas, &a);
    p.x -= a.x1;
    p.y -= a.y1;
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        w->drag = DRAG_NONE;
        int hit = -1;
        for (int i = 0; i < v->n; ++i) {
            const ui_view_tile_t *t = &v->t[i];
            if (p.x >= t->x * w->uw && p.x < (t->x + t->w) * w->uw && p.y >= t->y * w->uh && p.y < (t->y + t->h) * w->uh)
                hit = i;
        }
        w->sel = hit;
        if (hit >= 0) {
            const ui_view_tile_t *t = &v->t[hit];
            w->from = p;
            w->off_x = p.x - t->x * w->uw;
            w->off_y = p.y - t->y * w->uh;
            w->cand = *t;
            w->ok = 1;
            w->swap = -1;
            w->drag = w->off_x >= t->w * w->uw - HANDLE - 4 && w->off_y >= t->h * w->uh - HANDLE - 4 ? DRAG_SIZE : DRAG_WAIT;
        }
        sel_sync(w);
        return;
    }
    if (w->drag == DRAG_NONE || w->drag == DRAG_ADD) return;
    ui_view_tile_t *t = &v->t[w->sel];
    if (code == LV_EVENT_PRESSING) {
        if (w->drag == DRAG_WAIT && LV_ABS(p.x - w->from.x) < DRAG_MIN && LV_ABS(p.y - w->from.y) < DRAG_MIN) return;
        if (w->drag == DRAG_WAIT) w->drag = DRAG_MOVE;
        if (w->drag == DRAG_MOVE) {
            aim(w, p.x - w->off_x, p.y - w->off_y, t->w, t->h, w->sel, &p);
        } else {
            int cw = LV_CLAMP(UI_VIEW_TILE_MIN, round_div(p.x, w->uw) - t->x, G - t->x);
            int ch = LV_CLAMP(UI_VIEW_TILE_MIN, round_div(p.y, w->uh) - t->y, G - t->y);
            /* up to its neighbours, never over them */
            if (ui_view_free(v, w->sel, t->x, t->y, cw, ch)) {
                w->cand.w = (unsigned char)cw;
                w->cand.h = (unsigned char)ch;
            }
        }
        lv_obj_invalidate(w->canvas);
        return;
    }
    if (code == LV_EVENT_RELEASED && w->drag != DRAG_WAIT && w->ok) {
        if (w->swap >= 0) {
            ui_view_tile_t *o = &v->t[w->swap];
            o->x = t->x;
            o->y = t->y;
        }
        t->x = w->cand.x;
        t->y = w->cand.y;
        t->w = w->cand.w;
        t->h = w->cand.h;
        w->sel = ui_view_sort(v, w->sel);
    }
    w->drag = DRAG_NONE;
    sel_sync(w);
}

/* The keyboard: the arrows move the window selected, + and - size it in its
 * shape, Enter the next window, Delete takes it away. */
static void canvas_key_cb(lv_event_t *e)
{
    views_t *w = lv_event_get_user_data(e);
    ui_view_t *v = cur_view(w);
    if (!v || !v->n) return;
    if (w->drag != DRAG_NONE) {         /* the mouse has the window: it must stay the one selected */
        lv_event_stop_processing(e);
        return;
    }
    uint32_t k = lv_event_get_key(e);
    if (w->sel < 0) w->sel = 0;
    ui_view_tile_t *t = &v->t[w->sel];
    int x = t->x, y = t->y, cw = t->w, ch = t->h, d = k == '+' || k == '=' ? 1 : -1;
    switch (k) {
    case LV_KEY_LEFT: --x; break;
    case LV_KEY_RIGHT: ++x; break;
    case LV_KEY_UP: --y; break;
    case LV_KEY_DOWN: ++y; break;
    case '+': case '=': case '-':
        if (cw == 2 * ch) cw += 2 * d, ch += d;
        else if (ch == 3 * cw) cw += d, ch += 3 * d;
        else cw += d, ch += d;
        break;
    case LV_KEY_ENTER: w->sel = (w->sel + 1) % v->n; break;
    case LV_KEY_DEL: win_remove(w); break;
    default: return;
    }
    lv_event_stop_processing(e);
    if (k != LV_KEY_ENTER && k != LV_KEY_DEL && ui_view_free(v, w->sel, x, y, cw, ch)) {
        *t = (ui_view_tile_t){ (unsigned char)x, (unsigned char)y, (unsigned char)cw, (unsigned char)ch, t->cam };
        w->sel = ui_view_sort(v, w->sel);
    }
    sel_sync(w);
}

/* ---- the shapes --------------------------------------------------------------------------- */

/* A shape's button: dragged onto the small screen, a frame of the window's
 * own size under the pointer until it is over it; or clicked. */
static void shape_cb(lv_event_t *e)
{
    views_t *w = lv_event_get_user_data(e);
    lv_obj_t *b = lv_event_get_target(e);
    int id = (int)(intptr_t)lv_obj_get_user_data(b);
    int cw = k_shapes[id / 4].s[id % 4][0], ch = k_shapes[id / 4].s[id % 4][1];
    lv_event_code_t code = lv_event_get_code(e);
    if (!cur_view(w)) return;
    if (code == LV_EVENT_CLICKED) {
        if (!w->moved) put(w, 0, 0, cw, ch);
        w->moved = 0;
        return;
    }
    lv_indev_t *in = lv_indev_active();
    if (!in || lv_indev_get_type(in) != LV_INDEV_TYPE_POINTER) return;
    lv_point_t p;
    lv_indev_get_point(in, &p);
    if (code == LV_EVENT_PRESSED) {
        w->from = p;
        w->moved = 0;
        return;
    }
    if (code == LV_EVENT_PRESSING) {
        if (!w->moved && LV_ABS(p.x - w->from.x) < DRAG_MIN && LV_ABS(p.y - w->from.y) < DRAG_MIN) return;
        w->moved = 1;
        w->drag = DRAG_ADD;
        lv_area_t a;
        lv_obj_get_coords(w->canvas, &a);
        int in_it = p.x >= a.x1 && p.x <= a.x2 && p.y >= a.y1 && p.y <= a.y2;
        if (!w->ghost) {
            w->ghost = lv_obj_create(lv_layer_top());
            ui_plain(w->ghost);
            ui_inert(w->ghost);
            lv_obj_set_style_border_color(w->ghost, UI_C(ACCENT), 0);
            lv_obj_set_style_border_width(w->ghost, 2, 0);
            lv_obj_set_size(w->ghost, cw * w->uw, ch * w->uh);
        }
        if (in_it) lv_obj_add_flag(w->ghost, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_remove_flag(w->ghost, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(w->ghost, p.x - cw * w->uw / 2, p.y - ch * w->uh / 2);
        w->cand.w = 0;
        lv_point_t at = { p.x - a.x1, p.y - a.y1 };
        if (in_it) aim(w, at.x - cw * w->uw / 2, at.y - ch * w->uh / 2, cw, ch, -1, &at);
        lv_obj_invalidate(w->canvas);
        return;
    }
    /* released, or the press lost */
    if (w->ghost) lv_obj_delete(w->ghost);
    w->ghost = NULL;
    if (w->drag == DRAG_ADD && code == LV_EVENT_RELEASED && w->cand.w) {
        if (w->ok) put(w, w->cand.x, w->cand.y, cw, ch);
        else ui_toast(UI_TOAST_WARN, _("No room for this window"));
    }
    w->drag = DRAG_NONE;
    lv_obj_invalidate(w->canvas);
}

static lv_obj_t *vbox(lv_obj_t *parent, int gap)
{
    lv_obj_t *o = lv_obj_create(parent);
    ui_plain(o);
    ui_ring_room(o);
    lv_obj_set_layout(o, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(o, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(o, gap, 0);
    lv_obj_set_height(o, LV_SIZE_CONTENT);
    return o;
}

static void shapes_build(views_t *w, lv_obj_t *col)
{
    for (int i = 0; i < N(k_shapes); ++i) {
        lv_obj_t *l = ui_label(col, _(k_shapes[i].name), VG_FONT_SM_LV, UI_C(TEXT2));
        if (i) lv_obj_set_style_pad_top(l, VG_SPACE_SM, 0);
        lv_obj_t *r = ui_set_hbox(col);
        lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
        for (int k = 0; k < 4 && k_shapes[i].s[k][0]; ++k) {
            lv_obj_t *b = lv_button_create(r);
            lv_obj_remove_style_all(b);
            lv_obj_set_size(b, k_shapes[i].s[k][0] * UI_PX(9) / 2, k_shapes[i].s[k][1] * UI_PX(9) * 9 / 32);
            lv_obj_set_style_bg_color(b, UI_C(PANEL), 0);
            lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
            lv_obj_set_style_border_color(b, UI_C(TEXT2), 0);
            lv_obj_set_style_border_width(b, 2, 0);
            lv_obj_set_style_border_color(b, UI_C(ACCENT), LV_STATE_HOVERED);
            ui_focus_style(b);
            lv_obj_set_user_data(b, (void *)(intptr_t)(i * 4 + k));
            lv_obj_add_flag(b, LV_OBJ_FLAG_PRESS_LOCK);
            lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLL_CHAIN_HOR | LV_OBJ_FLAG_SCROLL_CHAIN_VER);
            static const lv_event_code_t ev[] = { LV_EVENT_PRESSED, LV_EVENT_PRESSING, LV_EVENT_RELEASED,
                                                  LV_EVENT_PRESS_LOST, LV_EVENT_CLICKED };
            for (int q = 0; q < N(ev); ++q) lv_obj_add_event_cb(b, shape_cb, ev[q], w);
            lv_group_add_obj(ui_set_group(w->s), b);
        }
    }
}

/* ---- the views ---------------------------------------------------------------------------- */

static void names_sync(views_t *w)
{
    char o[UI_VIEWS_MAX * (sizeof w->v[0].name + 1)] = "";
    for (int i = 0; i < w->n; ++i) {
        size_t l = strlen(o);
        snprintf(o + l, sizeof o - l, "%s%s", i ? "\n" : "", w->v[i].name);
    }
    lv_dropdown_set_options(w->dd, o);
    if (w->cur >= 0) lv_dropdown_set_selected(w->dd, (uint32_t)w->cur);
}

static void name_cb(lv_event_t *e)
{
    views_t *w = lv_event_get_user_data(e);
    ui_view_t *v = cur_view(w);
    if (!v) return;
    snprintf(v->name, sizeof v->name, "%s", lv_textarea_get_text(w->name));
    names_sync(w);
}

/* After the event: the widget it came from goes with the body. */
static void rebuild_async(void *u)
{
    if (g_vw && g_vw == u) body_build(g_vw);
}

static void pick_cb(lv_event_t *e)
{
    views_t *w = lv_event_get_user_data(e);
    w->cur = (int)lv_dropdown_get_selected(w->dd);
    w->sel = 0;
    lv_async_call(rebuild_async, w);
}

static int view_add(views_t *w)
{
    if (w->n >= UI_VIEWS_MAX) {
        ui_toast(UI_TOAST_WARN, _("%d views at most"), UI_VIEWS_MAX);
        return -1;
    }
    ui_view_t *v = &w->v[w->n];
    memset(v, 0, sizeof *v);
    for (int k = 1, used = 1; used; ++k) {
        snprintf(v->name, sizeof v->name, _("View %d"), k);
        used = 0;
        for (int i = 0; i < w->n; ++i) used |= !strcmp(w->v[i].name, v->name);
    }
    w->origin[w->n] = -1;
    w->cur = w->n++;
    w->sel = -1;
    return 0;
}

static void add_cb(lv_event_t *e)
{
    views_t *w = lv_event_get_user_data(e);
    if (!view_add(w)) lv_async_call(rebuild_async, w);
}

static void remove_cb(lv_event_t *e)
{
    views_t *w = lv_event_get_user_data(e);
    if (!cur_view(w)) return;
    size_t after = (size_t)(w->n - w->cur - 1);
    memmove(&w->v[w->cur], &w->v[w->cur + 1], sizeof w->v[0] * after);
    memmove(&w->origin[w->cur], &w->origin[w->cur + 1], sizeof w->origin[0] * after);
    --w->n;
    if (w->cur >= w->n) w->cur = w->n - 1;
    w->sel = 0;
    lv_async_call(rebuild_async, w);
}

static void from_cb(lv_event_t *e)
{
    views_t *w = lv_event_get_user_data(e);
    ui_view_t *v = cur_view(w);
    lv_obj_t *d = lv_event_get_target(e);
    int i = (int)lv_dropdown_get_selected(d);
    if (!v) return;
    if (i > 0) ui_view_from(v, k_from[i - 1]);
    else v->n = 0;
    w->sel = v->n ? 0 : -1;
    sel_sync(w);
}

static void body_build(views_t *w)
{
    w->canvas = w->name = w->cam = w->del_win = NULL;
    lv_obj_clean(w->body);
    lv_obj_t *r = ui_set_hbox(w->body);
    if (w->n) {
        w->dd = ui_set_dropdown(w->s, r, "", 0, 260);
        names_sync(w);
        lv_obj_add_event_cb(w->dd, pick_cb, LV_EVENT_VALUE_CHANGED, w);
    }
    lv_obj_add_event_cb(ui_set_button(w->s, r, LV_SYMBOL_PLUS, _("Add")), add_cb, LV_EVENT_CLICKED, w);
    ui_view_t *v = cur_view(w);
    if (!v) {
        ui_set_note(w->body,
                    _("No views yet. A view is a split of your own: windows of any size, a wide one for a panoramic "
                      "camera, an upright one for a corridor camera. It appears in the Split menu."),
                    UI_C(TEXT2));
        return;
    }
    lv_obj_add_event_cb(ui_set_button(w->s, r, LV_SYMBOL_TRASH, _("Remove")), remove_cb, LV_EVENT_CLICKED, w);

    r = ui_set_hbox(w->body);
    ui_label(r, _("Name"), VG_FONT_MD_LV, UI_C(TEXT));
    w->name = ui_set_text(w->s, r, v->name, 23, 260);
    lv_obj_add_event_cb(w->name, name_cb, LV_EVENT_VALUE_CHANGED, w);
    lv_obj_t *l = ui_label(r, _("Start from"), VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_style_pad_left(l, VG_SPACE_LG, 0);
    char o[160];
    snprintf(o, sizeof o, "%s", _("Empty"));
    for (int i = 0; i < N(k_from); ++i) {
        size_t n = strlen(o);
        snprintf(o + n, sizeof o - n, "\n%s", ui_layout_label(k_from[i]));
    }
    l = ui_set_dropdown(w->s, r, o, 0, 130);
    lv_obj_add_event_cb(l, from_cb, LV_EVENT_VALUE_CHANGED, w);

    /* the small screen, as large as the page leaves it, and the shapes */
    lv_obj_update_layout(w->pane);
    int cw = lv_obj_get_content_width(w->body) - PAL_W - VG_SPACE_LG - UI_PX(8);
    int most = (lv_obj_get_content_height(w->pane) - UI_PX(150)) * 16 / 9;
    if (cw > most && most > UI_PX(400)) cw = most;
    w->uw = cw / G;
    w->uh = w->uw * 9 / 16;
    r = ui_set_hbox(w->body);
    lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_column(r, VG_SPACE_LG, 0);
    lv_obj_t *c = w->canvas = lv_obj_create(r);
    ui_plain(c);
    lv_obj_set_size(c, w->uw * G, w->uh * G);
    lv_obj_set_style_bg_color(c, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_add_style(c, &ui_st_focus, LV_STATE_FOCUSED);
    lv_obj_add_flag(c, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_PRESS_LOCK | UI_FLAG_ARROWS);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_SCROLL_CHAIN_HOR | LV_OBJ_FLAG_SCROLL_CHAIN_VER |
                              LV_OBJ_FLAG_SCROLL_ON_FOCUS);
    lv_obj_add_event_cb(c, draw_cb, LV_EVENT_DRAW_MAIN_END, w);
    static const lv_event_code_t ev[] = { LV_EVENT_PRESSED, LV_EVENT_PRESSING, LV_EVENT_RELEASED, LV_EVENT_PRESS_LOST };
    for (int i = 0; i < N(ev); ++i) lv_obj_add_event_cb(c, canvas_press_cb, ev[i], w);
    lv_obj_add_event_cb(c, canvas_key_cb, LV_EVENT_KEY | LV_EVENT_PREPROCESS, w);

    lv_obj_t *col = vbox(r, VG_SPACE_XS);
    lv_obj_set_width(col, PAL_W);
    shapes_build(w, col);
    lv_group_add_obj(ui_set_group(w->s), c);
    l = ui_label(col, _("Window's camera"), VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_set_style_pad_top(l, VG_SPACE_SM, 0);
    char cams[UI_MAX_CHANNELS * 8 + 64];
    snprintf(cams, sizeof cams, "%s", _("In order"));
    for (int i = 0; i < ui_model()->channels; ++i) {
        size_t n = strlen(cams);
        snprintf(cams + n, sizeof cams - n, "\nCAM%d", i + 1);
    }
    w->cam = ui_set_dropdown(w->s, col, cams, 0, 200);
    lv_obj_add_event_cb(w->cam, cam_cb, LV_EVENT_VALUE_CHANGED, w);
    w->del_win = ui_set_button(w->s, col, LV_SYMBOL_TRASH, _("Remove window"));
    lv_obj_add_event_cb(w->del_win, del_win_cb, LV_EVENT_CLICKED, w);

    ui_set_note(w->body, _("Drag a shape onto the screen, or click it. Drag a window to move it, its corner to size it."),
                UI_C(TEXT2));
    sel_sync(w);
}

/* ---- the page ----------------------------------------------------------------------------- */

static void views_load(views_t *w)
{
    memset(w->v, 0, sizeof w->v);
    w->n = ui_model()->views_get ? ui_model()->views_get(w->v, UI_VIEWS_MAX) : 0;
    memcpy(w->was, w->v, sizeof w->was);
    w->n_was = w->n;
    for (int i = 0; i < UI_VIEWS_MAX; ++i) w->origin[i] = i < w->n ? i : -1;
    if (w->cur >= w->n) w->cur = w->n - 1;
    if (w->cur < 0 && w->n) w->cur = 0;
    w->sel = 0;
}

static void *views_open(ui_set_t *s, lv_obj_t *pane)
{
    views_t *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    w->s = s;
    w->pane = pane;
    w->body = vbox(pane, VG_SPACE_SM);
    lv_obj_set_width(w->body, LV_PCT(100));
    g_vw = w;
    views_load(w);
    if (g_new) view_add(w);
    g_new = 0;
    body_build(w);
    return w;
}

static int same(const ui_view_t *a, const ui_view_t *b)
{
    return a->n == b->n && !strcmp(a->name, b->name) && !memcmp(a->t, b->t, sizeof a->t[0] * (size_t)a->n);
}

static int views_dirty(void *st)
{
    const views_t *w = st;
    if (w->n != w->n_was) return 1;
    for (int i = 0; i < w->n; ++i)
        if (!same(&w->v[i], &w->was[i])) return 1;
    return 0;
}

static int views_save(void *st)
{
    views_t *w = st;
    for (int i = 0; i < w->n; ++i)
        if (!w->v[i].n) {
            ui_toast(UI_TOAST_WARN, _("%s has no windows yet"), w->v[i].name);
            return -1;
        }
    char err[160] = "";
    if (!ui_model()->views_save || ui_model()->views_save(w->v, w->n, w->origin, err, sizeof err) < 0) {
        ui_toast(UI_TOAST_BAD, _("Not saved: %s"), ui_tm(err));
        return -1;
    }
    ui_toast(UI_TOAST_OK, "%s", TR(S_SAVED));
    memcpy(w->was, w->v, sizeof w->was);
    w->n_was = w->n;
    for (int i = 0; i < w->n; ++i) w->origin[i] = i;
    return 0;
}

static void views_cancel(void *st)
{
    views_load(st);
    body_build(st);
}

static void views_close(void *st)
{
    views_t *w = st;
    if (w->ghost) lv_obj_delete(w->ghost);
    lv_async_call_cancel(rebuild_async, w);
    g_vw = NULL;
    free(w);
}

const ui_set_item_t ui_views_item = { N_("Views"), &ui_icon_nav_summary, views_open, views_dirty, views_save, views_cancel,
                                      views_close };

void ui_views_new(void)
{
    g_new = 1;
    ui_display_open_at(UI_DISPLAY_VIEWS);
}

int ui_views_canvas(lv_area_t *a)
{
    if (!g_vw || !g_vw->canvas) return -1;
    lv_obj_get_coords(g_vw->canvas, a);
    return 0;
}
