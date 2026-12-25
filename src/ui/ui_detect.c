/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_detect.c — a camera's own detection, in its camera settings
 * (Channels > the camera > Detection; docs/ui.md, Camera settings): which
 * kinds it detects (and "not supported by this camera" where it cannot),
 * each switched on or off and how sensitive, and, drawn on the camera's
 * picture, the motion cells (dragged on and off), lines (two ends and the
 * direction that counts) and fields (polygons). Read from the camera;
 * Save asks first, writes to the camera, reads it back and says whether
 * it took it. Events > Camera events' Area links lead here.
 *
 * What the cameras detect on their own chips: the recorder's own
 * detection is set in Events > Recorder events (recdet.h). Changing it
 * needs the cameras permission. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "icons.h"
#include "ui_app.h"
#include "ui_i18n.h"
#include "ui_settings.h"
#include "ui_theme.h"

/* The picture to draw on, 16:9: 576 x 324 at 100 %, larger at a smaller
 * UI size, where the column beside it (KINDS_W) and the rows under it
 * (BOX_ROOM) take less (det_box). */
#define BOX_W100   576
#define KINDS_W    UI_PX(372)
#define BOX_ROOM   UI_PX(720 - 324)
#define POLL_MS    250
#define HIT_END    UI_PX(16)            /* px: a press this near an end or corner takes it */
#define HIT_LINE   UI_PX(10)
#define LINE_MIN   UI_PX(20)            /* px: a shorter new line is a slip */
#define NAV_W      UI_PX(260)           /* ui_settings.c's left pane */

static const ui_ai_t *AI(void) { return ui_model()->ai; }

/* The detection kinds: UI_EV_* bits 0..5. */
static const struct {
    const char           *name;
    const lv_image_dsc_t *icon;
    uint32_t              color;
} K[UI_DET_KINDS] = {
    { N_("Motion"), &ui_icon_ev_motion, VG_COLOR_EV_MOTION },     { N_("People"), &ui_icon_ev_human, VG_COLOR_EV_HUMAN },
    { N_("Faces"), &ui_icon_ev_face, VG_COLOR_EV_HUMAN },         { N_("Vehicles"), &ui_icon_ev_vehicle, VG_COLOR_EV_VEHICLE },
    { N_("Line crossing"), &ui_icon_ev_line, VG_COLOR_EV_LINE }, { N_("Intrusion"), &ui_icon_ev_intrusion, VG_COLOR_EV_FIELD },
};

static lv_obj_t *hbox(lv_obj_t *parent)
{
    lv_obj_t *b = ui_set_hbox(parent);
    lv_obj_set_style_pad_column(b, VG_SPACE_SM, 0);
    return b;
}

static lv_obj_t *vbox(lv_obj_t *parent)
{
    lv_obj_t *b = lv_obj_create(parent);
    ui_plain(b);
    ui_ring_room(b);
    lv_obj_set_size(b, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_layout(b, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(b, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(b, VG_SPACE_SM, 0);
    return b;
}

enum { M_CELLS, M_LINES, M_FIELDS };
enum { D_NONE, D_PAINT, D_END_A, D_END_B, D_LINE_MOVE, D_NEW_LINE, D_VERTEX, D_FIELD_MOVE, D_CLICK };

typedef struct {
    ui_set_t     *s;
    int           ch, ready;            /* the camera; its page built (not a note) */
    ui_det_t      cur, edit;            /* as the camera has it; as edited */
    unsigned      gen;
    int           writing;              /* a write queued: its result says how it went */
    int           mode, sel_line, sel_field, adding;
    int           new_n;                /* the field being drawn */
    ui_pt_t       new_p[UI_DET_PTS];
    int           drag, drag_i, drag_k, paint, moved;
    ui_pt_t       grab;                 /* where a move started (picture units) */
    ui_det_t      grab_shape;
    lv_obj_t     *state, *pic, *img, *nopic, *verify, *perm_note;
    lv_obj_t     *kind_sw[UI_DET_KINDS], *sens[UI_DET_KINDS], *sens_val[UI_DET_KINDS];
    lv_obj_t     *kinds_box, *mode_row, *mode_btn[3], *tools[3], *hint, *dir_btn, *new_line, *new_field, *finish;
    lv_image_dsc_t dsc;
    int           have_pic;
    lv_area_t     prect;                /* the picture inside `pic` */
    int           box_w, box_h;         /* `pic`'s size (det_box) */
    lv_timer_t   *timer;
} det_t;

static det_t *g_det;                    /* the sub-page shown (the tests') */

static void det_build_kinds(det_t *d);
static void det_tools_sync(det_t *d);

static unsigned bit(int k) { return 1u << k; }

/* The parts the user edits, with the unused tails cleared, for comparing. */
static void det_norm(ui_det_t *x)
{
    for (int i = x->n_lines < 0 ? 0 : x->n_lines; i < UI_DET_LINES; ++i) memset(&x->lines[i], 0, sizeof x->lines[i]);
    for (int i = x->n_fields < 0 ? 0 : x->n_fields; i < UI_DET_FIELDS; ++i)
        memset(&x->fields[i], 0, sizeof x->fields[i]);
    for (int i = 0; i < x->n_fields && i < UI_DET_FIELDS; ++i)
        for (int k = x->fields[i].n; k < UI_DET_PTS; ++k) x->fields[i].p[k] = (ui_pt_t){ 0, 0 };
    for (int r = x->rows; r < UI_DET_GRID; ++r) x->grid[r] = 0;
}

static int det_dirty_(det_t *d)
{
    if (d->cur.state != UI_DET_READY) return 0;
    ui_det_t a = d->cur, b = d->edit;
    det_norm(&a);
    det_norm(&b);
    return a.enabled != b.enabled || memcmp(a.sens, b.sens, sizeof a.sens) || memcmp(a.grid, b.grid, sizeof a.grid) ||
           a.n_lines != b.n_lines || memcmp(a.lines, b.lines, sizeof a.lines) || a.n_fields != b.n_fields ||
           memcmp(a.fields, b.fields, sizeof a.fields);
}

/* ---- the picture's coordinates ---- */

static void pic_area(det_t *d, lv_area_t *a)
{
    lv_area_t c;
    lv_obj_get_coords(d->pic, &c);
    a->x1 = c.x1 + d->prect.x1;
    a->y1 = c.y1 + d->prect.y1;
    a->x2 = c.x1 + d->prect.x2;
    a->y2 = c.y1 + d->prect.y2;
}

static lv_point_t to_px(const lv_area_t *a, ui_pt_t p)
{
    int w = lv_area_get_width(a) - 1, h = lv_area_get_height(a) - 1;
    return (lv_point_t){ a->x1 + (int32_t)((long)p.x * w / UI_DET_COORD), a->y1 + (int32_t)((long)p.y * h / UI_DET_COORD) };
}

static ui_pt_t to_pt(const lv_area_t *a, lv_point_t q)
{
    int w = lv_area_get_width(a) - 1, h = lv_area_get_height(a) - 1;
    long x = w > 0 ? (long)(q.x - a->x1) * UI_DET_COORD / w : 0, y = h > 0 ? (long)(q.y - a->y1) * UI_DET_COORD / h : 0;
    if (x < 0) x = 0;
    if (x > UI_DET_COORD) x = UI_DET_COORD;
    if (y < 0) y = 0;
    if (y > UI_DET_COORD) y = UI_DET_COORD;
    return (ui_pt_t){ (int)x, (int)y };
}

static long dist2(lv_point_t a, lv_point_t b) { return (long)(a.x - b.x) * (a.x - b.x) + (long)(a.y - b.y) * (a.y - b.y); }

/* The squared distance from q to the segment a..b. */
static long seg_dist2(lv_point_t q, lv_point_t a, lv_point_t b)
{
    long dx = b.x - a.x, dy = b.y - a.y, l2 = dx * dx + dy * dy;
    if (!l2) return dist2(q, a);
    long t = ((long)(q.x - a.x) * dx + (long)(q.y - a.y) * dy) * 1000 / l2;
    if (t < 0) t = 0;
    if (t > 1000) t = 1000;
    lv_point_t p = { (int32_t)(a.x + dx * t / 1000), (int32_t)(a.y + dy * t / 1000) };
    return dist2(q, p);
}

static int inside(const ui_det_field_t *f, ui_pt_t p)
{
    int in = 0;
    for (int i = 0, j = f->n - 1; i < f->n; j = i++) {
        const ui_pt_t *a = &f->p[i], *b = &f->p[j];
        if ((a->y > p.y) != (b->y > p.y) &&
            p.x < (long)(b->x - a->x) * (p.y - a->y) / (b->y - a->y ? b->y - a->y : 1) + a->x)
            in = !in;
    }
    return in;
}

/* ---- drawing on the picture ---- */

static void draw_line(lv_layer_t *layer, lv_point_t a, lv_point_t b, lv_color_t c, int w, lv_opa_t opa)
{
    lv_draw_line_dsc_t l;
    lv_draw_line_dsc_init(&l);
    l.color = c;
    l.width = w;
    l.opa = opa;
    l.round_start = l.round_end = 1;
    l.p1 = (lv_point_precise_t){ a.x, a.y };
    l.p2 = (lv_point_precise_t){ b.x, b.y };
    lv_draw_line(layer, &l);
}

static void draw_dot(lv_layer_t *layer, lv_point_t p, int r, lv_color_t fill, lv_color_t border)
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

/* A short label on the picture, on a dark chip so it reads over any picture. */
static void draw_text(lv_layer_t *layer, lv_point_t p, const char *t, lv_color_t c)
{
    lv_draw_label_dsc_t ld;
    lv_draw_label_dsc_init(&ld);
    ld.color = c;
    ld.font = VG_FONT_SM_LV;
    ld.text = t;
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

static long isqrt(long v)
{
    long r = 0;
    while ((r + 1) * (r + 1) <= v) ++r;
    return r;
}

/* An arrow from the middle of a..b to its side `sign` (+1: the right side
 * walking from a to b), the side a crossing goes to. */
static void draw_arrow(lv_layer_t *layer, lv_point_t a, lv_point_t b, int sign, lv_color_t c)
{
    long dx = b.x - a.x, dy = b.y - a.y;
    long len = isqrt(dx * dx + dy * dy);
    if (len < 1) return;
    lv_point_t m = { (a.x + b.x) / 2, (a.y + b.y) / 2 };
    /* The right-hand normal in screen coordinates (y down) is (-dy, dx). */
    long L = UI_PX(28), B = UI_PX(10), H = UI_PX(7);
    int lw = UI_PX(3);
    lv_point_t tip = { (int32_t)(m.x + sign * -dy * L / len), (int32_t)(m.y + sign * dx * L / len) };
    draw_line(layer, m, tip, c, lw, LV_OPA_COVER);
    lv_point_t l1 = { (int32_t)(tip.x - sign * -dy * B / len + dx * H / len),
                      (int32_t)(tip.y - sign * dx * B / len + dy * H / len) };
    lv_point_t l2 = { (int32_t)(tip.x - sign * -dy * B / len - dx * H / len),
                      (int32_t)(tip.y - sign * dx * B / len - dy * H / len) };
    draw_line(layer, tip, l1, c, lw, LV_OPA_COVER);
    draw_line(layer, tip, l2, c, lw, LV_OPA_COVER);
}

static void fill_polygon(lv_layer_t *layer, const lv_point_t *p, int n, lv_color_t c, lv_opa_t opa)
{
    lv_draw_triangle_dsc_t t;
    lv_draw_triangle_dsc_init(&t);
    t.bg_color = c;
    t.bg_opa = opa;
    for (int i = 1; i + 1 < n; ++i) {
        t.p[0] = (lv_point_precise_t){ p[0].x, p[0].y };
        t.p[1] = (lv_point_precise_t){ p[i].x, p[i].y };
        t.p[2] = (lv_point_precise_t){ p[i + 1].x, p[i + 1].y };
        lv_draw_triangle(layer, &t);
    }
}

static void pic_draw_cb(lv_event_t *e)
{
    det_t *d = lv_event_get_user_data(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    const ui_det_t *x = &d->edit;
    if (d->cur.state != UI_DET_READY) return;
    lv_area_t a;
    pic_area(d, &a);
    int w = lv_area_get_width(&a), h = lv_area_get_height(&a);
    /* The motion cells: those watched tinted, the grid while they are edited. */
    if (x->cols > 0 && x->rows > 0) {
        lv_draw_rect_dsc_t r;
        lv_draw_rect_dsc_init(&r);
        r.bg_color = lv_color_hex(VG_COLOR_EV_MOTION);
        r.bg_opa = d->mode == M_CELLS ? LV_OPA_40 : LV_OPA_20;
        for (int row = 0; row < x->rows; ++row)
            for (int c = 0; c < x->cols; ++c) {
                if (!(x->grid[row] >> c & 1)) continue;
                lv_area_t cell = { a.x1 + c * w / x->cols, a.y1 + row * h / x->rows, a.x1 + (c + 1) * w / x->cols - 1,
                                   a.y1 + (row + 1) * h / x->rows - 1 };
                lv_draw_rect(layer, &r, &cell);
            }
        if (d->mode == M_CELLS) {
            lv_color_t g = lv_color_hex(VG_COLOR_TEXT);
            for (int c = 1; c < x->cols; ++c) {
                int32_t gx = a.x1 + c * w / x->cols;
                draw_line(layer, (lv_point_t){ gx, a.y1 }, (lv_point_t){ gx, a.y2 }, g, 1, LV_OPA_30);
            }
            for (int row = 1; row < x->rows; ++row) {
                int32_t gy = a.y1 + row * h / x->rows;
                draw_line(layer, (lv_point_t){ a.x1, gy }, (lv_point_t){ a.x2, gy }, g, 1, LV_OPA_30);
            }
        }
    }
    /* Fields. */
    for (int i = 0; i < x->n_fields; ++i) {
        lv_point_t p[UI_DET_PTS];
        for (int k = 0; k < x->fields[i].n; ++k) p[k] = to_px(&a, x->fields[i].p[k]);
        int sel = d->mode == M_FIELDS && i == d->sel_field;
        lv_color_t c = lv_color_hex(VG_COLOR_EV_FIELD);
        fill_polygon(layer, p, x->fields[i].n, c, sel ? LV_OPA_40 : LV_OPA_20);
        for (int k = 0; k < x->fields[i].n; ++k)
            draw_line(layer, p[k], p[(k + 1) % x->fields[i].n], c, UI_PX(sel ? 3 : 2), LV_OPA_COVER);
        if (d->mode == M_FIELDS)
            for (int k = 0; k < x->fields[i].n; ++k)
                draw_dot(layer, p[k], UI_PX(sel ? 6 : 4), c, lv_color_hex(sel ? VG_COLOR_TEXT : VG_COLOR_OUTLINE));
        char t[16];
        snprintf(t, sizeof t, "%d", i + 1);
        draw_text(layer, (lv_point_t){ p[0].x + UI_PX(6), p[0].y + UI_PX(4) }, t, lv_color_hex(VG_COLOR_TEXT));
    }
    if (d->mode == M_FIELDS && d->adding && d->new_n) {
        lv_point_t p[UI_DET_PTS];
        for (int k = 0; k < d->new_n; ++k) p[k] = to_px(&a, d->new_p[k]);
        for (int k = 0; k + 1 < d->new_n; ++k)
            draw_line(layer, p[k], p[k + 1], lv_color_hex(VG_COLOR_EV_FIELD), UI_PX(2), LV_OPA_COVER);
        for (int k = 0; k < d->new_n; ++k)
            draw_dot(layer, p[k], UI_PX(k ? 4 : 7), lv_color_hex(VG_COLOR_EV_FIELD), lv_color_hex(VG_COLOR_TEXT));
    }
    /* Lines, their ends A and B, and the side a crossing counts toward. */
    for (int i = 0; i < x->n_lines; ++i) {
        lv_point_t p = to_px(&a, x->lines[i].a), q = to_px(&a, x->lines[i].b);
        int sel = d->mode == M_LINES && i == d->sel_line;
        lv_color_t c = lv_color_hex(VG_COLOR_EV_LINE);
        draw_line(layer, p, q, c, UI_PX(sel ? 4 : 3), LV_OPA_COVER);
        int dir = x->lines[i].dir;
        if (dir == UI_DIR_BOTH || dir == UI_DIR_AB) draw_arrow(layer, p, q, 1, c);
        if (dir == UI_DIR_BOTH || dir == UI_DIR_BA) draw_arrow(layer, p, q, -1, c);
        lv_color_t ring = lv_color_hex(sel ? VG_COLOR_TEXT : VG_COLOR_OUTLINE);
        draw_dot(layer, p, UI_PX(sel ? 7 : 5), c, ring);
        draw_dot(layer, q, UI_PX(sel ? 7 : 5), c, ring);
        char t[16];
        snprintf(t, sizeof t, "A%d", i + 1);
        draw_text(layer, (lv_point_t){ p.x + UI_PX(8), p.y - UI_PX(20) }, t, lv_color_hex(VG_COLOR_TEXT));
        snprintf(t, sizeof t, "B%d", i + 1);
        draw_text(layer, (lv_point_t){ q.x + UI_PX(8), q.y - UI_PX(20) }, t, lv_color_hex(VG_COLOR_TEXT));
    }
}

/* ---- editing on the picture ---- */

static int shapes_full(const det_t *d, int lines)
{
    const ui_det_t *x = &d->edit;
    if (x->max_shapes > 0 && x->n_lines + x->n_fields >= x->max_shapes) return 1;
    return lines ? x->n_lines >= x->max_lines || x->n_lines >= UI_DET_LINES
                 : x->n_fields >= x->max_fields || x->n_fields >= UI_DET_FIELDS;
}

static void changed(det_t *d)
{
    lv_obj_invalidate(d->pic);
    det_tools_sync(d);
}

static void paint_at(det_t *d, const lv_area_t *a, lv_point_t q)
{
    ui_det_t *x = &d->edit;
    int w = lv_area_get_width(a), h = lv_area_get_height(a);
    if (q.x < a->x1 || q.y < a->y1 || q.x > a->x2 || q.y > a->y2 || x->cols <= 0) return;
    int c = (q.x - a->x1) * x->cols / w, r = (q.y - a->y1) * x->rows / h;
    if (c >= x->cols || r >= x->rows) return;
    uint32_t b = 1u << c;
    uint32_t v = d->paint ? x->grid[r] | b : x->grid[r] & ~b;
    if (v != x->grid[r]) {
        x->grid[r] = v;
        lv_obj_invalidate(d->pic);
    }
}

static void close_new_field(det_t *d)
{
    ui_det_t *x = &d->edit;
    if (d->new_n >= 3 && !shapes_full(d, 0)) {
        ui_det_field_t *f = &x->fields[x->n_fields];
        memset(f, 0, sizeof *f);
        f->n = d->new_n;
        memcpy(f->p, d->new_p, sizeof f->p);
        d->sel_field = x->n_fields++;
        if (x->switchable & UI_EV_INTRUSION) x->enabled |= UI_EV_INTRUSION;
        det_build_kinds(d);
    }
    d->adding = 0;
    d->new_n = 0;
}

static void pic_press_cb(lv_event_t *e)
{
    det_t *d = lv_event_get_user_data(e);
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *in = lv_indev_active();
    if (!in || d->cur.state != UI_DET_READY || d->writing) return;
    lv_point_t q;
    lv_indev_get_point(in, &q);
    lv_area_t a;
    pic_area(d, &a);
    ui_det_t *x = &d->edit;
    ui_pt_t p = to_pt(&a, q);
    if (code == LV_EVENT_PRESSED) {
        d->drag = D_NONE;
        d->moved = 0;
        if (d->mode == M_CELLS && x->cols > 0) {
            if (q.x < a.x1 || q.y < a.y1 || q.x > a.x2 || q.y > a.y2) return;
            int c = (q.x - a.x1) * x->cols / lv_area_get_width(&a), r = (q.y - a.y1) * x->rows / lv_area_get_height(&a);
            if (c >= x->cols || r >= x->rows) return;
            d->paint = !(x->grid[r] >> c & 1);
            d->drag = D_PAINT;
            paint_at(d, &a, q);
        } else if (d->mode == M_LINES) {
            if (d->adding) {
                if (shapes_full(d, 1)) {
                    d->adding = 0;
                    return;
                }
                ui_det_line_t *l = &x->lines[x->n_lines];
                *l = (ui_det_line_t){ p, p, UI_DIR_BOTH };
                d->drag_i = d->sel_line = x->n_lines++;
                d->drag = D_NEW_LINE;
                changed(d);
                return;
            }
            d->sel_line = -1;
            for (int i = 0; i < x->n_lines && d->drag == D_NONE; ++i) {
                if (dist2(q, to_px(&a, x->lines[i].a)) <= HIT_END * HIT_END) d->drag = D_END_A;
                else if (dist2(q, to_px(&a, x->lines[i].b)) <= HIT_END * HIT_END) d->drag = D_END_B;
                else if (seg_dist2(q, to_px(&a, x->lines[i].a), to_px(&a, x->lines[i].b)) <= HIT_LINE * HIT_LINE)
                    d->drag = D_LINE_MOVE;
                if (d->drag != D_NONE) d->drag_i = d->sel_line = i;
            }
            d->grab = p;
            d->grab_shape = *x;
            changed(d);
        } else if (d->mode == M_FIELDS) {
            if (d->adding) {
                d->drag = D_CLICK;
                return;
            }
            d->sel_field = -1;
            for (int i = 0; i < x->n_fields && d->drag == D_NONE; ++i)
                for (int k = 0; k < x->fields[i].n; ++k)
                    if (dist2(q, to_px(&a, x->fields[i].p[k])) <= HIT_END * HIT_END) {
                        d->drag = D_VERTEX;
                        d->drag_i = d->sel_field = i;
                        d->drag_k = k;
                        break;
                    }
            for (int i = x->n_fields - 1; i >= 0 && d->drag == D_NONE; --i)
                if (inside(&x->fields[i], p)) {
                    d->drag = D_FIELD_MOVE;
                    d->drag_i = d->sel_field = i;
                }
            d->grab = p;
            d->grab_shape = *x;
            changed(d);
        }
        return;
    }
    if (code == LV_EVENT_PRESSING) {
        if (d->drag == D_NONE) return;
        d->moved = 1;
        switch (d->drag) {
        case D_PAINT:
            paint_at(d, &a, q);
            return;
        case D_END_A: x->lines[d->drag_i].a = p; break;
        case D_END_B:
        case D_NEW_LINE: x->lines[d->drag_i].b = p; break;
        case D_VERTEX: x->fields[d->drag_i].p[d->drag_k] = p; break;
        case D_LINE_MOVE:
        case D_FIELD_MOVE: {
            int dx = p.x - d->grab.x, dy = p.y - d->grab.y;
            ui_pt_t *pts = d->drag == D_LINE_MOVE ? &d->grab_shape.lines[d->drag_i].a : d->grab_shape.fields[d->drag_i].p;
            int n = d->drag == D_LINE_MOVE ? 2 : d->grab_shape.fields[d->drag_i].n;
            /* The whole shape moves, as far as it stays inside the picture. */
            for (int k = 0; k < n; ++k) {
                ui_pt_t s = d->drag == D_LINE_MOVE ? (k ? d->grab_shape.lines[d->drag_i].b : pts[0]) : pts[k];
                if (s.x + dx < 0) dx = -s.x;
                if (s.x + dx > UI_DET_COORD) dx = UI_DET_COORD - s.x;
                if (s.y + dy < 0) dy = -s.y;
                if (s.y + dy > UI_DET_COORD) dy = UI_DET_COORD - s.y;
            }
            if (d->drag == D_LINE_MOVE) {
                const ui_det_line_t *o = &d->grab_shape.lines[d->drag_i];
                x->lines[d->drag_i].a = (ui_pt_t){ o->a.x + dx, o->a.y + dy };
                x->lines[d->drag_i].b = (ui_pt_t){ o->b.x + dx, o->b.y + dy };
            } else {
                for (int k = 0; k < n; ++k) x->fields[d->drag_i].p[k] = (ui_pt_t){ pts[k].x + dx, pts[k].y + dy };
            }
            break;
        }
        default:
            return;
        }
        lv_obj_invalidate(d->pic);
        return;
    }
    if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        if (d->drag == D_NEW_LINE) {
            ui_det_line_t *l = &x->lines[d->drag_i];
            if (dist2(to_px(&a, l->a), to_px(&a, l->b)) < LINE_MIN * LINE_MIN) {
                --x->n_lines;                   /* a click, not a line */
                d->sel_line = -1;
            } else if (x->switchable & UI_EV_LINE) {
                x->enabled |= UI_EV_LINE;
                det_build_kinds(d);
            }
            d->adding = 0;
        } else if (d->drag == D_CLICK && code == LV_EVENT_RELEASED) {
            /* Drawing a field: a corner per click; the first corner again closes it. */
            if (d->new_n >= 3 && dist2(q, to_px(&a, d->new_p[0])) <= HIT_END * HIT_END) {
                close_new_field(d);
            } else if (d->new_n < UI_DET_PTS && d->new_n < (x->field_pts > 0 ? x->field_pts : UI_DET_PTS)) {
                d->new_p[d->new_n++] = p;
                if (d->new_n == (x->field_pts > 0 && x->field_pts < UI_DET_PTS ? x->field_pts : UI_DET_PTS))
                    close_new_field(d);
            }
        }
        d->drag = D_NONE;
        changed(d);
    }
}

/* ---- the controls ---- */

static void det_tools_sync(det_t *d)
{
    for (int m = 0; m < 3; ++m) {
        if (!d->mode_btn[m]) continue;
        if (m == d->mode) lv_obj_add_state(d->mode_btn[m], LV_STATE_CHECKED);
        else lv_obj_remove_state(d->mode_btn[m], LV_STATE_CHECKED);
        if (d->tools[m]) {
            if (m == d->mode) lv_obj_remove_flag(d->tools[m], LV_OBJ_FLAG_HIDDEN);
            else lv_obj_add_flag(d->tools[m], LV_OBJ_FLAG_HIDDEN);
        }
    }
    const ui_det_t *x = &d->edit;
    if (d->new_line) {
        if (shapes_full(d, 1)) lv_obj_add_state(d->new_line, LV_STATE_DISABLED);
        else lv_obj_remove_state(d->new_line, LV_STATE_DISABLED);
        if (d->adding && d->mode == M_LINES) lv_obj_add_state(d->new_line, LV_STATE_CHECKED);
        else lv_obj_remove_state(d->new_line, LV_STATE_CHECKED);
    }
    if (d->new_field) {
        if (shapes_full(d, 0)) lv_obj_add_state(d->new_field, LV_STATE_DISABLED);
        else lv_obj_remove_state(d->new_field, LV_STATE_DISABLED);
        if (d->adding && d->mode == M_FIELDS) lv_obj_add_state(d->new_field, LV_STATE_CHECKED);
        else lv_obj_remove_state(d->new_field, LV_STATE_CHECKED);
    }
    if (d->dir_btn) {
        const char *w = _("Both ways");
        if (d->sel_line >= 0 && d->sel_line < x->n_lines)
            w = x->lines[d->sel_line].dir == UI_DIR_AB ? _("A to B") : x->lines[d->sel_line].dir == UI_DIR_BA ? _("B to A")
                                                                                                         : _("Both ways");
        lv_label_set_text_fmt(ui_btn_label(d->dir_btn), LV_SYMBOL_LOOP "  %s", w);
        if (d->sel_line >= 0 && x->line_dir) lv_obj_remove_state(d->dir_btn, LV_STATE_DISABLED);
        else lv_obj_add_state(d->dir_btn, LV_STATE_DISABLED);
    }
    if (d->hint) {
        const char *h = "";
        if (d->mode == M_CELLS)
            h = _("Drag across the cells: from a cell not watched, the cells passed are watched; from a watched one, "
                "they are not.");
        else if (d->mode == M_LINES)
            h = d->adding ? _("Drag across the picture from A to B.") : _("Drag an end to move it, the line to move it "
                                                                     "whole; a click on a line picks it.");
        else
            h = d->adding ? _("Click the corners; click the first corner again (or Finish) to close the field.")
                          : _("Drag a corner to move it, the field to move it whole; a click in a field picks it.");
        lv_label_set_text(d->hint, h);
    }
    if (d->finish) {
        if (d->adding && d->new_n >= 3) lv_obj_remove_state(d->finish, LV_STATE_DISABLED);
        else lv_obj_add_state(d->finish, LV_STATE_DISABLED);
    }
}

static void mode_cb(lv_event_t *e)
{
    det_t *d = lv_event_get_user_data(e);
    lv_obj_t *b = lv_event_get_target(e);
    for (int m = 0; m < 3; ++m)
        if (d->mode_btn[m] == b) {
            d->mode = m;
            d->adding = 0;
            d->new_n = 0;
        }
    changed(d);
}

static void cells_cb(lv_event_t *e)
{
    det_t *d = lv_event_get_user_data(e);
    int op = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    ui_det_t *x = &d->edit;
    uint32_t mask = x->cols >= 32 ? 0xFFFFFFFFu : (1u << x->cols) - 1;
    for (int r = 0; r < x->rows; ++r) x->grid[r] = op == 0 ? mask : op == 1 ? 0 : ~x->grid[r] & mask;
    changed(d);
}

static void new_line_cb(lv_event_t *e)
{
    det_t *d = lv_event_get_user_data(e);
    if (shapes_full(d, 1)) {
        ui_toast(UI_TOAST_WARN, _("The camera takes no more lines"));
        return;
    }
    d->adding = !d->adding;
    changed(d);
}

static void del_line_cb(lv_event_t *e)
{
    det_t *d = lv_event_get_user_data(e);
    ui_det_t *x = &d->edit;
    int i = d->sel_line;
    if (i < 0 || i >= x->n_lines) {
        ui_toast(UI_TOAST_WARN, _("Click a line first"));
        return;
    }
    memmove(&x->lines[i], &x->lines[i + 1], (size_t)(x->n_lines - i - 1) * sizeof x->lines[0]);
    --x->n_lines;
    d->sel_line = -1;
    if (!x->n_lines && (x->switchable & UI_EV_LINE)) {
        x->enabled &= ~(unsigned)UI_EV_LINE;
        det_build_kinds(d);
    }
    changed(d);
}

static void dir_cb(lv_event_t *e)
{
    det_t *d = lv_event_get_user_data(e);
    ui_det_t *x = &d->edit;
    if (d->sel_line < 0 || d->sel_line >= x->n_lines) return;
    int *dir = &x->lines[d->sel_line].dir;
    *dir = *dir == UI_DIR_BOTH ? UI_DIR_AB : *dir == UI_DIR_AB ? UI_DIR_BA : UI_DIR_BOTH;
    changed(d);
}

static void new_field_cb(lv_event_t *e)
{
    det_t *d = lv_event_get_user_data(e);
    if (shapes_full(d, 0)) {
        ui_toast(UI_TOAST_WARN, _("The camera takes no more fields"));
        return;
    }
    d->adding = !d->adding;
    d->new_n = 0;
    changed(d);
}

static void finish_cb(lv_event_t *e)
{
    det_t *d = lv_event_get_user_data(e);
    close_new_field(d);
    changed(d);
}

static void del_field_cb(lv_event_t *e)
{
    det_t *d = lv_event_get_user_data(e);
    ui_det_t *x = &d->edit;
    int i = d->sel_field;
    if (i < 0 || i >= x->n_fields) {
        ui_toast(UI_TOAST_WARN, _("Click a field first"));
        return;
    }
    memmove(&x->fields[i], &x->fields[i + 1], (size_t)(x->n_fields - i - 1) * sizeof x->fields[0]);
    --x->n_fields;
    d->sel_field = -1;
    if (!x->n_fields && (x->switchable & UI_EV_INTRUSION)) {
        x->enabled &= ~(unsigned)UI_EV_INTRUSION;
        det_build_kinds(d);
    }
    changed(d);
}

static void kind_sw_cb(lv_event_t *e)
{
    det_t *d = lv_event_get_user_data(e);
    lv_obj_t *sw = lv_event_get_target(e);
    for (int k = 0; k < UI_DET_KINDS; ++k)
        if (d->kind_sw[k] == sw) {
            if (lv_obj_has_state(sw, LV_STATE_CHECKED)) d->edit.enabled |= bit(k);
            else d->edit.enabled &= ~bit(k);
        }
}

static void sens_cb(lv_event_t *e)
{
    det_t *d = lv_event_get_user_data(e);
    lv_obj_t *sl = lv_event_get_target(e);
    for (int k = 0; k < UI_DET_KINDS; ++k)
        if (d->sens[k] == sl) {
            int step = d->edit.sens_step[k] > 1 ? d->edit.sens_step[k] : 1;
            int v = ((int)lv_slider_get_value(sl) + step / 2) / step * step;
            if (v > 100) v = 100;
            d->edit.sens[k] = v;
            lv_label_set_text_fmt(d->sens_val[k], "%d", v);
            if (lv_event_get_code(e) != LV_EVENT_VALUE_CHANGED) lv_slider_set_value(sl, v, LV_ANIM_OFF);
        }
}

static void det_build_kinds(det_t *d)
{
    lv_obj_clean(d->kinds_box);
    memset(d->kind_sw, 0, sizeof d->kind_sw);
    memset(d->sens, 0, sizeof d->sens);
    const ui_det_t *x = &d->edit;
    ui_label(d->kinds_box, _("WHAT IT DETECTS"), VG_FONT_SM_LV, UI_C(TEXT2));
    for (int k = 0; k < UI_DET_KINDS; ++k) {
        lv_obj_t *row = hbox(d->kinds_box);
        lv_obj_set_width(row, LV_PCT(100));
        lv_obj_set_height(row, UI_PX(36));
        int sup = x->state == UI_DET_READY && (x->supported & bit(k));
        ui_icon(row, K[k].icon, sup ? K[k].color : VG_COLOR_TEXT2);
        lv_obj_t *n = ui_label(row, _(K[k].name), VG_FONT_MD_LV, UI_C(TEXT));
        lv_obj_set_width(n, UI_PX(116));
        if (x->state != UI_DET_READY) continue;
        if (!sup) {
            ui_label(row, _("Not supported by this camera"), VG_FONT_SM_LV, UI_C(TEXT2));
            continue;
        }
        if (x->switchable & bit(k)) {
            d->kind_sw[k] = ui_set_switch(d->s, row, !!(x->enabled & bit(k)));
            lv_obj_add_event_cb(d->kind_sw[k], kind_sw_cb, LV_EVENT_VALUE_CHANGED, d);
        } else {
            const char *how = k == 4 ? _("while a line is drawn") : k == 5 ? _("while a field is drawn") : _("set in the camera");
            lv_obj_t *l = ui_label(row, "", VG_FONT_SM_LV, x->enabled & bit(k) ? UI_C(OK) : UI_C(TEXT2));
            lv_label_set_text_fmt(l, "%s (%s)", x->enabled & bit(k) ? _("On") : _("Off"), how);
        }
        if (x->sensitive & bit(k)) {
            lv_obj_t *sr = hbox(d->kinds_box);
            lv_obj_set_style_pad_left(sr, UI_PX(28), 0);
            lv_obj_set_height(sr, UI_PX(30));
            lv_obj_t *t = ui_label(sr, _("Sensitivity"), VG_FONT_SM_LV, UI_C(TEXT2));
            lv_obj_set_width(t, UI_PX(90));
            lv_obj_t *sl = lv_slider_create(sr);
            lv_slider_set_range(sl, 0, 100);
            lv_slider_set_value(sl, x->sens[k] < 0 ? 50 : x->sens[k], LV_ANIM_OFF);
            lv_obj_set_width(sl, UI_PX(150));
            lv_obj_set_style_margin_hor(sl, VG_SPACE_SM, 0);
            ui_focus_style(sl);
            lv_group_add_obj(ui_set_group(d->s), sl);
            d->sens[k] = sl;
            d->sens_val[k] = ui_label(sr, "", VG_FONT_SM_LV, UI_C(TEXT));
            lv_label_set_text_fmt(d->sens_val[k], "%d", x->sens[k] < 0 ? 50 : x->sens[k]);
            lv_obj_add_event_cb(sl, sens_cb, LV_EVENT_VALUE_CHANGED, d);
            lv_obj_add_event_cb(sl, sens_cb, LV_EVENT_RELEASED, d);
        }
    }
}

static const char *state_words(const ui_det_t *x)
{
    switch (x->state) {
    case UI_DET_OFF: return _("No camera on this channel, or it is disabled.");
    case UI_DET_IDLE:
    case UI_DET_BUSY: return _("Asking the camera...");
    case UI_DET_NONE: return _("This camera has no detection settings vigil can set.");
    case UI_DET_ERROR: return _("The camera could not be read.");
    default: return "";
    }
}

/* Show what is known: the state line, the kinds, the tools, the picture. */
static void det_show(det_t *d)
{
    const ui_det_t *x = &d->edit;
    char t[240];
    if (d->writing) {
        snprintf(t, sizeof t, _(LV_SYMBOL_REFRESH "  Writing to the camera, then reading it back..."));
    } else if (d->cur.state == UI_DET_READY) {
        snprintf(t, sizeof t, _(LV_SYMBOL_OK "  Read from the camera over %s"), !strcmp(x->backend, "netip") ? "NETIP"
                                                                         : !strcmp(x->backend, "onvif") ? "ONVIF"
                                                                                                        : x->backend);
    } else {
        snprintf(t, sizeof t, "%s%s%s", state_words(&d->cur), d->cur.error[0] ? " " : "", d->cur.error);
    }
    lv_label_set_text(d->state, t);
    lv_obj_set_style_text_color(d->state, d->cur.state == UI_DET_ERROR ? UI_C(BAD)
                                          : d->cur.state == UI_DET_NONE ? UI_C(WARN) : UI_C(TEXT2), 0);
    det_build_kinds(d);
    /* The modes the camera has. */
    int has[3] = { x->state == UI_DET_READY && x->cols > 0 && x->rows > 0,
                   x->state == UI_DET_READY && x->max_lines > 0, x->state == UI_DET_READY && x->max_fields > 0 };
    int any = 0;
    for (int m = 0; m < 3; ++m) {
        if (has[m]) lv_obj_remove_flag(d->mode_btn[m], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(d->mode_btn[m], LV_OBJ_FLAG_HIDDEN);
        any |= has[m];
    }
    if (!has[d->mode])
        for (int m = 0; m < 3; ++m)
            if (has[m]) {
                d->mode = m;
                break;
            }
    if (any) lv_obj_remove_flag(d->mode_row, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(d->mode_row, LV_OBJ_FLAG_HIDDEN);
    for (int m = 0; m < 3; ++m)
        if (!any) lv_obj_add_flag(d->tools[m], LV_OBJ_FLAG_HIDDEN);
    if (any) det_tools_sync(d);
    else lv_label_set_text(d->hint, x->state == UI_DET_READY ? _("No area, line or field is set on this camera "
                                                               "from here.") : "");
    if (d->cur.verified == 0 && d->cur.mismatch[0]) {
        lv_label_set_text_fmt(d->verify, _(LV_SYMBOL_WARNING "  The camera reads back otherwise: %s"), d->cur.mismatch);
        lv_obj_remove_flag(d->verify, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(d->verify, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_invalidate(d->pic);
}

/* The picture: the camera's, fitted into the box (its aspect kept). */
static void det_picture(det_t *d)
{
    if (d->have_pic || !AI()->picture) return;
    char key[16];
    snprintf(key, sizeof key, "live:%d", d->ch);
    ui_pic_t p;
    int rc = AI()->picture(key, d->box_w, d->box_h, &p);
    if (rc == 0) return;
    d->have_pic = 1;
    if (rc < 0) {
        lv_label_set_text(d->nopic, _("No picture from this camera: the areas are drawn on the whole frame."));
        return;
    }
    lv_obj_add_flag(d->nopic, LV_OBJ_FLAG_HIDDEN);
    memset(&d->dsc, 0, sizeof d->dsc);
    d->dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    d->dsc.header.cf = LV_COLOR_FORMAT_XRGB8888;
    d->dsc.header.w = (uint32_t)p.w;
    d->dsc.header.h = (uint32_t)p.h;
    d->dsc.header.stride = (uint32_t)p.w * 4;
    d->dsc.data = (const uint8_t *)p.px;
    d->dsc.data_size = (uint32_t)(p.w * p.h * 4);
    lv_image_set_src(d->img, &d->dsc);
    lv_obj_remove_flag(d->img, LV_OBJ_FLAG_HIDDEN);
    int x0 = (d->box_w - p.w) / 2, y0 = (d->box_h - p.h) / 2;
    lv_obj_set_pos(d->img, x0, y0);
    d->prect = (lv_area_t){ x0, y0, x0 + p.w - 1, y0 + p.h - 1 };
    lv_obj_invalidate(d->pic);
}

static void det_load(det_t *d, const ui_det_t *got)
{
    d->cur = *got;
    d->edit = *got;
    d->sel_line = d->sel_field = -1;
    d->adding = 0;
    d->new_n = 0;
    det_show(d);
}

static void det_poll_cb(lv_timer_t *t)
{
    det_t *d = lv_timer_get_user_data(t);
    det_picture(d);
    ui_det_t got;
    AI()->det_get(d->ch, &got);
    if (got.state == UI_DET_BUSY || got.gen == d->gen) return;
    d->gen = got.gen;
    char cam[48];
    ui_chan_ref(d->ch, cam, sizeof cam);
    if (d->writing) {
        d->writing = 0;
        if (got.state == UI_DET_READY) {
            det_load(d, &got);
            if (got.verified == 1) ui_toast(UI_TOAST_OK, _("Written to %s and read back"), cam);
            else ui_toast(UI_TOAST_WARN, _("%s answered, but reads back otherwise: %s"), cam, got.mismatch);
        } else {
            /* Nothing written: the edits stay, to try again. */
            d->cur.state = got.state;
            snprintf(d->cur.error, sizeof d->cur.error, "%s", got.error);
            ui_toast(UI_TOAST_BAD, "%s: %s", cam, got.error[0] ? ui_tm(got.error) : _("the camera refused the settings"));
            det_show(d);
            d->cur.state = UI_DET_READY;
        }
        return;
    }
    if (det_dirty_(d)) return;          /* the user's edits are not thrown away by a read */
    det_load(d, &got);
}

static void det_switch(det_t *d, int ch)
{
    d->ch = ch;
    d->have_pic = 0;
    d->writing = 0;
    d->prect = (lv_area_t){ 0, 0, d->box_w - 1, d->box_h - 1 };
    lv_obj_add_flag(d->img, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(d->nopic, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(d->nopic, _("Getting the camera's picture..."));
    if (AI()->pictures_drop) AI()->pictures_drop();
    ui_det_t z;
    memset(&z, 0, sizeof z);
    z.state = UI_DET_BUSY;
    z.verified = -1;
    det_load(d, &z);
    /* The generation before asking: the read's result moves it, however
     * soon it comes. */
    ui_det_t got;
    AI()->det_get(ch, &got);
    d->gen = got.gen;
    AI()->det_read(ch);
    det_picture(d);
}

typedef struct {
    det_t *d;
    int    ch;                          /* -1: read the same one again */
} det_ask_t;

static det_ask_t g_ask;

static void det_switch_yes(void *u)
{
    det_ask_t *a = u;
    if (g_det != a->d) return;
    det_switch(a->d, a->ch < 0 ? a->d->ch : a->ch);
}

static void reload_cb(lv_event_t *e)
{
    det_t *d = lv_event_get_user_data(e);
    if (d->writing) return;
    if (det_dirty_(d)) {
        g_ask = (det_ask_t){ d, -1 };
        ui_confirm(_("Discard the changes and read the camera again?"), _("Discard"), det_switch_yes, &g_ask);
        return;
    }
    det_switch(d, d->ch);
}

static lv_obj_t *tool_btn(det_t *d, lv_obj_t *row, const char *sym, const char *text, lv_event_cb_t cb, intptr_t ud)
{
    lv_obj_t *b = ui_set_button(d->s, row, sym, text);
    lv_obj_set_user_data(b, (void *)ud);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, d);
    return b;
}

/* The picture's box: what the pane leaves beside the column of kinds, and
 * above the rows under the picture, 16:9; 576 x 324 at 100 %. */
static void det_box(det_t *d)
{
    int sw = lv_display_get_horizontal_resolution(NULL), sh = lv_display_get_vertical_resolution(NULL);
    int w = sw - NAV_W - 2 * VG_SPACE_XL - VG_SPACE_XL - KINDS_W;
    int hmax = sh - BOX_ROOM;
    if (w * 9 / 16 > hmax) w = hmax * 16 / 9;
    if (w < BOX_W100) w = BOX_W100;
    d->box_w = w & ~1;
    d->box_h = d->box_w * 9 / 16;
}

void *ui_det_open(ui_set_t *s, lv_obj_t *pane, int ch)
{
    if (!AI() || !AI()->det_get) {
        ui_set_hide_actions(s);
        ui_set_note(pane, _("This vigild cannot set the cameras' detection."), UI_C(TEXT2));
        return NULL;
    }
    det_t *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->s = s;
    d->ch = ch;
    d->sel_line = d->sel_field = -1;
    det_box(d);
    g_det = d;
    /* The cameras' own detection: an analog input has none. */
    char why[96];
    if (ui_chan_lacks(ch, UI_CAP_ANALYTICS, why, sizeof why)) {
        ui_set_hide_actions(s);
        ui_set_note(pane, why[0] ? ui_tm(why) : _("This channel has no camera detection."), UI_C(TEXT2));
        return d;
    }
    d->ready = 1;
    lv_obj_t *top = hbox(pane);
    lv_obj_set_width(top, LV_PCT(100));
    d->state = ui_label(top, "", VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_set_flex_grow(d->state, 1);
    lv_label_set_long_mode(d->state, LV_LABEL_LONG_DOT);
    lv_obj_t *rb = ui_set_button(s, top, LV_SYMBOL_REFRESH, _("Read again"));
    lv_obj_add_event_cb(rb, reload_cb, LV_EVENT_CLICKED, d);
    if (!ui_allowed(UI_PERM_CAMERAS))
        d->perm_note = ui_set_note(pane, _(LV_SYMBOL_WARNING "  Changing a camera's detection needs the cameras "
                                         "permission."), UI_C(WARN));

    lv_obj_t *main = hbox(pane);
    lv_obj_set_width(main, LV_PCT(100));
    lv_obj_set_flex_align(main, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_column(main, VG_SPACE_XL, 0);
    lv_obj_t *left = vbox(main);
    /* The picture, and what is drawn on it. */
    d->pic = lv_obj_create(left);
    ui_plain(d->pic);
    lv_obj_set_size(d->pic, d->box_w, d->box_h);
    lv_obj_set_style_bg_color(d->pic, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(d->pic, LV_OPA_COVER, 0);
    lv_obj_add_flag(d->pic, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_PRESS_LOCK);
    lv_obj_remove_flag(d->pic, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_SCROLL_CHAIN_HOR | LV_OBJ_FLAG_SCROLL_CHAIN_VER |
                                   LV_OBJ_FLAG_SCROLL_ON_FOCUS);
    lv_obj_add_event_cb(d->pic, pic_draw_cb, LV_EVENT_DRAW_POST, d);
    lv_obj_add_event_cb(d->pic, pic_press_cb, LV_EVENT_PRESSED, d);
    lv_obj_add_event_cb(d->pic, pic_press_cb, LV_EVENT_PRESSING, d);
    lv_obj_add_event_cb(d->pic, pic_press_cb, LV_EVENT_RELEASED, d);
    lv_obj_add_event_cb(d->pic, pic_press_cb, LV_EVENT_PRESS_LOST, d);
    d->img = lv_image_create(d->pic);
    ui_inert(d->img);
    lv_obj_add_flag(d->img, LV_OBJ_FLAG_HIDDEN);
    d->nopic = ui_label(d->pic, "", VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_center(d->nopic);
    d->prect = (lv_area_t){ 0, 0, d->box_w - 1, d->box_h - 1 };

    d->mode_row = hbox(left);
    static const char *const MODES[3] = { N_("Motion area"), N_("Lines"), N_("Fields") };
    for (int m = 0; m < 3; ++m) {
        d->mode_btn[m] = ui_set_button(s, d->mode_row, NULL, _(MODES[m]));
        lv_obj_add_style(d->mode_btn[m], &ui_st_btn_checked, LV_STATE_CHECKED);
        lv_obj_add_event_cb(d->mode_btn[m], mode_cb, LV_EVENT_CLICKED, d);
    }
    d->tools[M_CELLS] = hbox(left);
    tool_btn(d, d->tools[M_CELLS], NULL, _("All"), cells_cb, 0);
    tool_btn(d, d->tools[M_CELLS], NULL, _("None"), cells_cb, 1);
    tool_btn(d, d->tools[M_CELLS], NULL, _("Invert"), cells_cb, 2);
    d->tools[M_LINES] = hbox(left);
    d->new_line = tool_btn(d, d->tools[M_LINES], LV_SYMBOL_PLUS, _("New line"), new_line_cb, 0);
    lv_obj_add_style(d->new_line, &ui_st_btn_checked, LV_STATE_CHECKED);
    d->dir_btn = tool_btn(d, d->tools[M_LINES], LV_SYMBOL_LOOP, _("Both ways"), dir_cb, 0);
    tool_btn(d, d->tools[M_LINES], LV_SYMBOL_TRASH, _("Delete"), del_line_cb, 0);
    d->tools[M_FIELDS] = hbox(left);
    d->new_field = tool_btn(d, d->tools[M_FIELDS], LV_SYMBOL_PLUS, _("New field"), new_field_cb, 0);
    lv_obj_add_style(d->new_field, &ui_st_btn_checked, LV_STATE_CHECKED);
    d->finish = tool_btn(d, d->tools[M_FIELDS], LV_SYMBOL_OK, _("Finish"), finish_cb, 0);
    tool_btn(d, d->tools[M_FIELDS], LV_SYMBOL_TRASH, _("Delete"), del_field_cb, 0);
    d->hint = ui_label(left, "", VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_set_width(d->hint, d->box_w);
    lv_label_set_long_mode(d->hint, LV_LABEL_LONG_WRAP);

    d->kinds_box = vbox(main);
    lv_obj_set_flex_grow(d->kinds_box, 1);
    lv_obj_set_style_pad_row(d->kinds_box, 2, 0);

    d->verify = ui_set_note(pane, "", UI_C(WARN));
    lv_obj_add_flag(d->verify, LV_OBJ_FLAG_HIDDEN);
    ui_set_note(pane, _("The cameras detect on their own chips; the recorder only sets them and takes their events. "
                      "Save writes to the camera (after asking) and reads it back."), UI_C(TEXT2));
    det_switch(d, d->ch);
    d->timer = lv_timer_create(det_poll_cb, POLL_MS, d);
    return d;
}

int ui_det_dirty(void *st) { return st && det_dirty_(st); }

static void det_write_yes(void *u)
{
    det_t *d = u;
    if (g_det != d) return;
    ui_det_t got;
    AI()->det_get(d->ch, &got);
    if (AI()->det_write(d->ch, &d->edit) < 0) {
        ui_toast(UI_TOAST_BAD, _("The camera is busy: try again"));
        return;
    }
    d->gen = got.gen;
    d->writing = 1;
    det_show(d);
}

int ui_det_save(void *st)
{
    det_t *d = st;
    if (!d || !d->ready || d->writing) return -1;
    if (!ui_allowed(UI_PERM_CAMERAS)) {
        ui_toast(UI_TOAST_WARN, _("Changing a camera's detection needs the cameras permission"));
        return -1;
    }
    if (!det_dirty_(d)) return 0;
    if (d->adding && d->mode == M_FIELDS) close_new_field(d);
    static char q[352];
    char cam[48];
    ui_chan_ref(d->ch, cam, sizeof cam);
    snprintf(q, sizeof q, _("Write these detection settings to %s? The camera's own settings change: what it "
                          "detects, where, how sensitive."), cam);
    ui_confirm(q, _("Write to the camera"), det_write_yes, d);
    return 1;
}

void ui_det_cancel(void *st)
{
    det_t *d = st;
    if (!d || !d->ready || d->writing) return;
    det_load(d, &d->cur);
}

void ui_det_close(void *st)
{
    det_t *d = st;
    if (g_det == d) g_det = NULL;
    if (!d) return;
    if (d->timer) lv_timer_delete(d->timer);
    if (AI() && AI()->pictures_drop) AI()->pictures_drop();
    free(d);
}

int ui_det_picture_area(lv_area_t *out)
{
    if (!g_det || !g_det->pic) return -1;
    pic_area(g_det, out);
    return 0;
}
