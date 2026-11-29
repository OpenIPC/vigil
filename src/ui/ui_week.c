/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_week.c — a week of half hours, drawn and painted (ui_week.h). */
#include <stdio.h>
#include <stdlib.h>

#include "ui_app.h"
#include "ui_theme.h"
#include "ui_week.h"

#define SLOTS   UI_WEEK_SLOTS
#define CELL_W  (w->cell_w)
#define CELL_H  UI_PX(26)
#define DAY_W   UI_PX(52)
#define HEAD_H  UI_PX(22)

const char *const ui_week_day_names[7] = { "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun" };

static void draw_cb(lv_event_t *e)
{
    ui_week_t *w = lv_event_get_user_data(e);
    lv_obj_t *o = lv_event_get_target(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    lv_draw_label_dsc_t ld;
    lv_draw_label_dsc_init(&ld);
    ld.font = VG_FONT_SM_LV;
    ld.color = UI_C(TEXT2);
    char t[8];
    for (int h = 0; h <= 24; h += 2) {
        snprintf(t, sizeof t, "%d", h);
        ld.text = t;
        int x = a.x1 + DAY_W + h * 2 * CELL_W;
        lv_area_t la = { x - UI_PX(12), a.y1, x + UI_PX(12), a.y1 + HEAD_H - UI_PX(4) };
        ld.align = LV_TEXT_ALIGN_CENTER;
        lv_draw_label(layer, &ld, &la);
    }
    lv_draw_rect_dsc_t rd;
    lv_draw_rect_dsc_init(&rd);
    rd.radius = 0;
    for (int d = 0; d < 7; ++d) {
        int y = a.y1 + HEAD_H + d * CELL_H;
        ld.text = ui_week_day_names[d];
        ld.align = LV_TEXT_ALIGN_LEFT;
        ld.color = d == w->cy ? UI_C(TEXT) : UI_C(TEXT2);
        lv_area_t la = { a.x1, y + UI_PX(4), a.x1 + DAY_W - UI_PX(4), y + CELL_H - 2 };
        lv_draw_label(layer, &ld, &la);
        for (int k = 0; k < SLOTS; ++k) {
            int x = a.x1 + DAY_W + k * CELL_W;
            /* A gap between hours, a thinner one between half hours. */
            lv_area_t ca = { x + (k % 2 ? 0 : 1), y + 1, x + CELL_W - 1, y + CELL_H - 2 };
            rd.bg_color = w->color(w->week[d][k]);
            rd.bg_opa = LV_OPA_COVER;
            rd.border_width = 0;
            lv_draw_rect(layer, &rd, &ca);
        }
    }
    /* The keyboard's cell, while the grid has the focus. */
    if (lv_obj_has_state(o, LV_STATE_FOCUSED) && ui_keyboard_in_use()) {
        int x = a.x1 + DAY_W + w->cx * CELL_W, y = a.y1 + HEAD_H + w->cy * CELL_H;
        lv_area_t ca = { x - 1, y - 1, x + CELL_W, y + CELL_H - 1 };
        rd.bg_opa = LV_OPA_TRANSP;
        rd.border_color = UI_C(FOCUS);
        rd.border_width = 2;
        rd.border_opa = LV_OPA_COVER;
        lv_draw_rect(layer, &rd, &ca);
    }
}

static void paint(ui_week_t *w, int d, int k)
{
    if (d < 0 || d > 6 || k < 0 || k >= SLOTS) return;
    w->cx = k;
    w->cy = d;
    w->week[d][k] = w->brush;
    lv_obj_invalidate(w->obj);
    if (w->changed) w->changed(w->user);
}

static void press_cb(lv_event_t *e)
{
    ui_week_t *w = lv_event_get_user_data(e);
    lv_indev_t *in = lv_indev_active();
    if (!in || lv_indev_get_type(in) != LV_INDEV_TYPE_POINTER) return;
    lv_point_t p;
    lv_indev_get_point(in, &p);
    lv_area_t a;
    lv_obj_get_coords(w->obj, &a);
    int x = p.x - a.x1 - DAY_W, y = p.y - a.y1 - HEAD_H;
    if (x < 0 || y < 0) return;
    paint(w, y / CELL_H, x / CELL_W);
}

static void key_cb(lv_event_t *e)
{
    ui_week_t *w = lv_event_get_user_data(e);
    uint32_t k = lv_event_get_key(e);
    switch (k) {
    case LV_KEY_LEFT: w->cx = w->cx > 0 ? w->cx - 1 : SLOTS - 1; break;
    case LV_KEY_RIGHT: w->cx = (w->cx + 1) % SLOTS; break;
    case LV_KEY_UP: w->cy = w->cy > 0 ? w->cy - 1 : 6; break;
    case LV_KEY_DOWN: w->cy = (w->cy + 1) % 7; break;
    case LV_KEY_ENTER:
    case ' ':
        paint(w, w->cy, w->cx);
        break;
    default:
        return;
    }
    lv_obj_invalidate(w->obj);
    lv_event_stop_processing(e);
}

static void focus_cb(lv_event_t *e)
{
    ui_week_t *w = lv_event_get_user_data(e);
    lv_obj_invalidate(w->obj);
}

static void delete_cb(lv_event_t *e) { free(lv_event_get_user_data(e)); }

ui_week_t *ui_week_create(lv_obj_t *parent, lv_group_t *group, char (*week)[UI_WEEK_SLOTS + 1],
                          lv_color_t (*color)(char letter))
{
    ui_week_t *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    w->week = week;
    w->color = color;
    w->brush = week[0][0];
    /* The row of 48 half hours across the parent (18 px each in the
     * settings pane at 100 %), wider in the room a smaller UI size leaves;
     * never narrower than 18 px at the UI's size. */
    lv_obj_update_layout(parent);
    int room = (lv_obj_get_content_width(parent) - DAY_W - UI_PX(14)) / SLOTS;
    w->cell_w = room > UI_PX(18) ? room : UI_PX(18);
    w->obj = lv_obj_create(parent);
    ui_plain(w->obj);
    lv_obj_remove_flag(w->obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(w->obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(w->obj, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
    /* Room right of the last half hour for the "24" above it. */
    lv_obj_set_size(w->obj, DAY_W + SLOTS * CELL_W + UI_PX(14), HEAD_H + 7 * CELL_H);
    lv_obj_add_style(w->obj, &ui_st_focus, LV_STATE_FOCUSED);
    lv_obj_add_flag(w->obj, UI_FLAG_ARROWS);
    lv_obj_add_event_cb(w->obj, draw_cb, LV_EVENT_DRAW_MAIN, w);
    lv_obj_add_event_cb(w->obj, press_cb, LV_EVENT_PRESSED, w);
    lv_obj_add_event_cb(w->obj, press_cb, LV_EVENT_PRESSING, w);
    lv_obj_add_event_cb(w->obj, key_cb, LV_EVENT_KEY | LV_EVENT_PREPROCESS, w);
    lv_obj_add_event_cb(w->obj, focus_cb, LV_EVENT_FOCUSED, w);
    lv_obj_add_event_cb(w->obj, focus_cb, LV_EVENT_DEFOCUSED, w);
    lv_obj_add_event_cb(w->obj, delete_cb, LV_EVENT_DELETE, w);
    if (group) lv_group_add_obj(group, w->obj);
    return w;
}

void ui_week_show(ui_week_t *w, char (*week)[UI_WEEK_SLOTS + 1])
{
    w->week = week;
    lv_obj_invalidate(w->obj);
}
