/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_areas.c — a camera's picture to draw on, as large as an IPC Settings
 * sub-page has room for (ui_campic_t: Detection's, too), and the
 * rectangles drawn on it: the privacy masks and the regions of interest
 * (docs/ui.md, IPC Settings). A drag over the free picture makes one, a
 * drag of one moves it, of its corner sizes it. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ui_i18n.h"
#include "ui_settings.h"
#include "ui_theme.h"

#define BOX_MIN  UI_PX(400)
#define BOX_ROOM UI_PX(100)             /* the rows over and under the picture */
#define HIT      UI_PX(16)              /* px: a press this near a corner takes it */
#define SIDE_MIN UI_PX(14)              /* px: a smaller new one is a slip */
#define LEAST    100                    /* a side's least, of UI_CS_COORD: the core's CS_AREA_MIN */
#define POLL_MS  250

/* ---- the picture ---------------------------------------------------------------------- */

void ui_campic_make(ui_campic_t *c, ui_set_t *s, lv_obj_t *parent, int ch, int beside)
{
    c->ch = ch;
    c->pic = lv_obj_create(parent);
    ui_plain(c->pic);
    ui_campic_size(c, s, beside);
    lv_obj_set_size(c->pic, c->w, c->h);
    lv_obj_set_style_bg_color(c->pic, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(c->pic, LV_OPA_COVER, 0);
    lv_obj_add_flag(c->pic, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_PRESS_LOCK);
    lv_obj_remove_flag(c->pic, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_SCROLL_CHAIN_HOR | LV_OBJ_FLAG_SCROLL_CHAIN_VER |
                                   LV_OBJ_FLAG_SCROLL_ON_FOCUS);
    c->img = lv_image_create(c->pic);
    ui_inert(c->img);
    lv_obj_add_flag(c->img, LV_OBJ_FLAG_HIDDEN);
    c->none = ui_label(c->pic, _("Getting the camera's picture..."), VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_center(c->none);
    const ui_ai_t *ai = ui_model()->ai;
    if (ai && ai->pictures_drop) ai->pictures_drop();
}

void ui_campic_size(ui_campic_t *c, ui_set_t *s, int beside)
{
    int32_t pw, ph;
    ui_set_pane_size(s, &pw, &ph);
    int w = pw - beside, hmax = ph - BOX_ROOM;
    if (w * 9 / 16 > hmax) w = hmax * 16 / 9;
    if (w < BOX_MIN) w = BOX_MIN;
    c->w = w & ~1;
    c->h = c->w * 9 / 16;
    c->in = (lv_area_t){ 0, 0, c->w - 1, c->h - 1 };
}

void ui_campic_poll(ui_campic_t *c)
{
    const ui_ai_t *ai = ui_model()->ai;
    if (c->have) return;
    char key[16];
    snprintf(key, sizeof key, "live:%d", c->ch);
    ui_pic_t p;
    int rc = ai && ai->picture ? ai->picture(key, c->w, c->h, &p) : -1;
    if (rc == 0) return;
    c->have = 1;
    if (rc < 0 || p.w < 1 || p.h < 1) {
        lv_label_set_text(c->none, _("No picture from this camera: the areas are drawn on the whole frame."));
        return;
    }
    lv_obj_add_flag(c->none, LV_OBJ_FLAG_HIDDEN);
    memset(&c->dsc, 0, sizeof c->dsc);
    c->dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    c->dsc.header.cf = LV_COLOR_FORMAT_XRGB8888;
    c->dsc.header.w = (uint32_t)p.w;
    c->dsc.header.h = (uint32_t)p.h;
    c->dsc.header.stride = (uint32_t)p.w * 4;
    c->dsc.data = (const uint8_t *)p.px;
    c->dsc.data_size = (uint32_t)(p.w * p.h * 4);
    lv_image_set_src(c->img, &c->dsc);
    lv_obj_remove_flag(c->img, LV_OBJ_FLAG_HIDDEN);
    /* Fitted: a picture smaller than the box is enlarged. */
    int w = c->w, h = p.h * c->w / p.w;
    if (h > c->h) h = c->h, w = p.w * c->h / p.h;
    int x0 = (c->w - w) / 2, y0 = (c->h - h) / 2;
    lv_image_set_pivot(c->img, 0, 0);
    lv_image_set_scale(c->img, (uint32_t)((w * LV_SCALE_NONE + p.w - 1) / p.w));
    lv_obj_set_pos(c->img, x0, y0);
    c->in = (lv_area_t){ x0, y0, x0 + w - 1, y0 + h - 1 };
    lv_obj_invalidate(c->pic);
}

void ui_campic_area(const ui_campic_t *c, lv_area_t *a)
{
    lv_area_t o;
    lv_obj_get_coords(c->pic, &o);
    *a = (lv_area_t){ o.x1 + c->in.x1, o.y1 + c->in.y1, o.x1 + c->in.x2, o.y1 + c->in.y2 };
}

void ui_campic_drop(void)
{
    const ui_ai_t *ai = ui_model()->ai;
    if (ai && ai->pictures_drop) ai->pictures_drop();
}

void ui_draw_dot(lv_layer_t *layer, lv_point_t p, int r, lv_color_t fill, lv_color_t border)
{
    lv_draw_rect_dsc_t dd;
    lv_draw_rect_dsc_init(&dd);
    dd.bg_color = fill;
    dd.radius = LV_RADIUS_CIRCLE;
    dd.border_color = border;
    dd.border_width = UI_PX(2);
    lv_area_t a = { p.x - r, p.y - r, p.x + r, p.y + r };
    lv_draw_rect(layer, &dd, &a);
}

/* On a dark chip, so it reads over any picture. */
void ui_draw_tag(lv_layer_t *layer, lv_point_t p, const char *t, lv_color_t c)
{
    lv_draw_label_dsc_t ld;
    lv_draw_label_dsc_init(&ld);
    ld.color = c;
    ld.font = VG_FONT_SM_LV;
    ld.text = t;
    ld.text_local = 1;                  /* the caller's buffer: gone before it is drawn */
    lv_point_t sz;
    lv_text_get_size(&sz, t, ld.font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_draw_rect_dsc_t bg;
    lv_draw_rect_dsc_init(&bg);
    bg.bg_color = lv_color_hex(VG_COLOR_CHIP);
    bg.bg_opa = LV_OPA_70;
    bg.radius = UI_PX(3);
    lv_area_t ba = { p.x - UI_PX(3), p.y - 1, p.x + sz.x + UI_PX(2), p.y + sz.y };
    lv_draw_rect(layer, &bg, &ba);
    lv_area_t a = { p.x, p.y, p.x + sz.x, p.y + sz.y };
    lv_draw_label(layer, &ld, &a);
}

/* ---- the rectangles ------------------------------------------------------------------- */

struct ui_areas {
    ui_campic_t    cp;
    ui_cs_areas_t *v;                   /* edited in place */
    int            max, mask;           /* a mask: drawn as what it hides */
    ui_range_t     level;
    int            sel;
    int            drag;                /* 0 none, 1 a new one, 2 moved, 3 a corner */
    int            ax, ay;              /* 1, 3: the corner that stays; 2: where it was taken */
    ui_cs_area_t   was;                 /* 2 */
    lv_obj_t      *del, *clear, *count, *lvl;
    int            filling;
    lv_timer_t    *timer;
};

static ui_areas_t *g_areas;             /* the one shown (the tests') */

static lv_area_t on_screen(const lv_area_t *a, const ui_cs_area_t *r)
{
    long w = lv_area_get_width(a) - 1, h = lv_area_get_height(a) - 1;
    return (lv_area_t){ a->x1 + (int32_t)(r->x * w / UI_CS_COORD), a->y1 + (int32_t)(r->y * h / UI_CS_COORD),
                        a->x1 + (int32_t)((r->x + r->w) * w / UI_CS_COORD),
                        a->y1 + (int32_t)((r->y + r->h) * h / UI_CS_COORD) };
}

static int clamp(long v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : (int)v; }

static void sync(ui_areas_t *e)
{
    int picked = e->sel >= 0 && e->sel < e->v->n;
    lv_obj_t *const b[] = { e->del, e->clear };
    const int yes[] = { picked, e->v->n > 0 };
    for (int i = 0; i < 2; ++i) {
        if (yes[i]) lv_obj_remove_state(b[i], LV_STATE_DISABLED);
        else lv_obj_add_state(b[i], LV_STATE_DISABLED);
    }
    lv_label_set_text_fmt(e->count, _("%d of %d"), e->v->n, e->max);
    if (e->lvl) {
        lv_obj_t *box = lv_obj_get_parent(e->lvl);
        for (uint32_t i = 0; i < lv_obj_get_child_count(box); ++i) {
            if (picked) lv_obj_remove_state(lv_obj_get_child(box, (int32_t)i), LV_STATE_DISABLED);
            else lv_obj_add_state(lv_obj_get_child(box, (int32_t)i), LV_STATE_DISABLED);
        }
        char t[16];
        snprintf(t, sizeof t, "%d", picked ? e->v->a[e->sel].level : e->level.min);
        e->filling = 1;
        if (strcmp(lv_textarea_get_text(e->lvl), t)) lv_textarea_set_text(e->lvl, t);
        e->filling = 0;
    }
    lv_obj_invalidate(e->cp.pic);
}

static void draw_cb(lv_event_t *ev)
{
    ui_areas_t *e = lv_event_get_user_data(ev);
    lv_layer_t *layer = lv_event_get_layer(ev);
    lv_area_t a;
    ui_campic_area(&e->cp, &a);
    for (int i = 0; i < e->v->n; ++i) {
        int sel = i == e->sel;
        lv_area_t r = on_screen(&a, &e->v->a[i]);
        lv_color_t c = lv_color_hex(sel ? VG_COLOR_ACCENT : e->mask ? VG_COLOR_TEXT : VG_COLOR_OK);
        lv_draw_rect_dsc_t d;
        lv_draw_rect_dsc_init(&d);
        d.bg_color = e->mask ? lv_color_black() : c;
        d.bg_opa = e->mask ? LV_OPA_80 : LV_OPA_20;
        d.border_color = c;
        d.border_width = UI_PX(sel ? 3 : 2);
        lv_draw_rect(layer, &d, &r);
        char t[24];
        if (e->lvl) snprintf(t, sizeof t, "%d: %d", i + 1, e->v->a[i].level);
        else snprintf(t, sizeof t, "%d", i + 1);
        ui_draw_tag(layer, (lv_point_t){ r.x1 + UI_PX(10), r.y1 + UI_PX(7) }, t, lv_color_hex(VG_COLOR_TEXT));
        const lv_point_t k[4] = { { r.x1, r.y1 }, { r.x2, r.y1 }, { r.x1, r.y2 }, { r.x2, r.y2 } };
        for (int n = 0; sel && n < 4; ++n) ui_draw_dot(layer, k[n], UI_PX(6), c, lv_color_hex(VG_COLOR_TEXT));
    }
}

/* A new region's: the middle of its range. */
static int level_new(const ui_areas_t *e) { return e->lvl ? (e->level.min + e->level.max + 1) / 2 : 0; }

/* The corner of `r` a press at `q` takes, 0..3; -1 none. */
static int corner_at(const lv_area_t *r, lv_point_t q)
{
    const lv_point_t k[4] = { { r->x1, r->y1 }, { r->x2, r->y1 }, { r->x1, r->y2 }, { r->x2, r->y2 } };
    for (int i = 0; i < 4; ++i)
        if (LV_ABS(k[i].x - q.x) <= HIT && LV_ABS(k[i].y - q.y) <= HIT) return i;
    return -1;
}

static void press(ui_areas_t *e, const lv_area_t *a, lv_point_t q, int x, int y)
{
    int hit = -1, corner = -1;
    /* The picked one's corners first, then the topmost under the mouse. */
    if (e->sel >= 0 && e->sel < e->v->n) {
        lv_area_t r = on_screen(a, &e->v->a[e->sel]);
        if ((corner = corner_at(&r, q)) >= 0) hit = e->sel;
    }
    for (int i = e->v->n - 1; i >= 0 && hit < 0; --i) {
        lv_area_t r = on_screen(a, &e->v->a[i]);
        if ((corner = corner_at(&r, q)) >= 0 || (q.x >= r.x1 && q.x <= r.x2 && q.y >= r.y1 && q.y <= r.y2)) hit = i;
    }
    e->sel = hit;
    if (hit >= 0) {
        const ui_cs_area_t *r = &e->v->a[hit];
        e->was = *r;
        e->drag = corner >= 0 ? 3 : 2;
        e->ax = corner < 0 ? x : corner & 1 ? r->x : r->x + r->w;
        e->ay = corner < 0 ? y : corner & 2 ? r->y : r->y + r->h;
    } else if (e->v->n < e->max && e->v->n < UI_CS_AREAS) {
        e->sel = e->v->n++;
        e->v->a[e->sel] = (ui_cs_area_t){ x, y, 0, 0, level_new(e) };
        e->drag = 1;
        e->ax = x;
        e->ay = y;
    }
}

static void drag_to(ui_areas_t *e, int x, int y)
{
    ui_cs_area_t *r = &e->v->a[e->sel];
    if (e->drag == 2) {
        r->x = clamp((long)e->was.x + x - e->ax, 0, UI_CS_COORD - r->w);
        r->y = clamp((long)e->was.y + y - e->ay, 0, UI_CS_COORD - r->h);
        return;
    }
    r->x = LV_MIN(x, e->ax);
    r->y = LV_MIN(y, e->ay);
    r->w = LV_ABS(x - e->ax);
    r->h = LV_ABS(y - e->ay);
    if (e->drag == 3) {                 /* not below what the camera takes, nor out of the picture */
        r->w = LV_MAX(r->w, LEAST);
        r->h = LV_MAX(r->h, LEAST);
        r->x = LV_MIN(r->x, UI_CS_COORD - r->w);
        r->y = LV_MIN(r->y, UI_CS_COORD - r->h);
    }
}

static void remove_at(ui_areas_t *e, int i)
{
    if (i < 0 || i >= e->v->n) return;
    memmove(&e->v->a[i], &e->v->a[i + 1], (size_t)(e->v->n - i - 1) * sizeof e->v->a[0]);
    memset(&e->v->a[--e->v->n], 0, sizeof e->v->a[0]);
    e->sel = -1;
}

static void press_cb(lv_event_t *ev)
{
    ui_areas_t *e = lv_event_get_user_data(ev);
    lv_event_code_t code = lv_event_get_code(ev);
    lv_indev_t *in = lv_indev_active();
    if (!in) return;
    lv_point_t q;
    lv_indev_get_point(in, &q);
    lv_area_t a;
    ui_campic_area(&e->cp, &a);
    int w = lv_area_get_width(&a) - 1, h = lv_area_get_height(&a) - 1;
    if (w < 1 || h < 1) return;
    int x = clamp((long)(q.x - a.x1) * UI_CS_COORD / w, 0, UI_CS_COORD);
    int y = clamp((long)(q.y - a.y1) * UI_CS_COORD / h, 0, UI_CS_COORD);
    if (code == LV_EVENT_PRESSED) {
        e->drag = 0;
        press(e, &a, q, x, y);
    } else if (!e->drag || e->sel < 0 || e->sel >= e->v->n) {
        return;
    } else if (code == LV_EVENT_PRESSING) {
        drag_to(e, x, y);
        lv_obj_invalidate(e->cp.pic);
        return;
    } else {
        if (e->drag == 1) {
            lv_area_t r = on_screen(&a, &e->v->a[e->sel]);
            if (lv_area_get_width(&r) < SIDE_MIN || lv_area_get_height(&r) < SIDE_MIN) remove_at(e, e->sel);
        }
        e->drag = 0;
    }
    sync(e);
}

static void del_cb(lv_event_t *ev)
{
    ui_areas_t *e = lv_event_get_user_data(ev);
    if (lv_event_get_target(ev) == e->clear) {
        memset(e->v, 0, sizeof *e->v);
        e->sel = -1;
    } else {
        remove_at(e, e->sel);
    }
    sync(e);
}

static void level_cb(lv_event_t *ev)
{
    ui_areas_t *e = lv_event_get_user_data(ev);
    if (e->filling || e->sel < 0 || e->sel >= e->v->n) return;
    e->v->a[e->sel].level = ui_set_number_get(e->lvl);
    lv_obj_invalidate(e->cp.pic);
}

static void tick(lv_timer_t *t)
{
    ui_areas_t *e = lv_timer_get_user_data(t);
    ui_campic_poll(&e->cp);
}

ui_areas_t *ui_areas_open(ui_set_t *s, lv_obj_t *pane, int ch, const ui_cs_areas_caps_t *c, ui_cs_areas_t *v, int mask)
{
    ui_areas_t *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    e->v = v;
    e->max = c->max;
    e->mask = mask;
    e->level = c->level;
    e->sel = -1;
    lv_obj_t *bar = ui_set_hbox(pane);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_width(bar, LV_PCT(100));
    e->count = ui_label(bar, "", VG_FONT_MD_LV, UI_C(TEXT));
    ui_tnum(e->count);
    lv_obj_set_style_min_width(e->count, UI_PX(80), 0);
    e->del = ui_set_button(s, bar, LV_SYMBOL_TRASH, _("Delete"));
    lv_obj_add_event_cb(e->del, del_cb, LV_EVENT_CLICKED, e);
    e->clear = ui_set_button(s, bar, NULL, _("Delete all"));
    lv_obj_add_event_cb(e->clear, del_cb, LV_EVENT_CLICKED, e);
    if (c->level.min <= c->level.max) {
        lv_obj_set_style_margin_left(ui_label(bar, _("Level"), VG_FONT_MD_LV, UI_C(TEXT)), VG_SPACE_LG, 0);
        e->lvl = ui_set_number(s, bar, c->level.min, c->level.min, c->level.max);
        lv_obj_add_event_cb(e->lvl, level_cb, LV_EVENT_VALUE_CHANGED, e);
    }
    ui_campic_make(&e->cp, s, pane, ch, 0);
    lv_obj_add_event_cb(e->cp.pic, draw_cb, LV_EVENT_DRAW_POST, e);
    static const lv_event_code_t CODE[] = { LV_EVENT_PRESSED, LV_EVENT_PRESSING, LV_EVENT_RELEASED, LV_EVENT_PRESS_LOST };
    for (size_t i = 0; i < sizeof CODE / sizeof CODE[0]; ++i) lv_obj_add_event_cb(e->cp.pic, press_cb, CODE[i], e);
    ui_set_note(pane, _("Drag over the picture to add an area; drag one to move it, its corner to size it."), UI_C(TEXT2));
    e->timer = lv_timer_create(tick, POLL_MS, e);
    g_areas = e;
    ui_campic_poll(&e->cp);
    sync(e);
    return e;
}

void ui_areas_close(ui_areas_t *e)
{
    if (!e) return;
    if (g_areas == e) g_areas = NULL;
    lv_timer_delete(e->timer);
    ui_campic_drop();
    free(e);
}

int ui_areas_picture(lv_area_t *out)
{
    if (!g_areas) return -1;
    ui_campic_area(&g_areas->cp, out);
    return !g_areas->cp.have;
}
