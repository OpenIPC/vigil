/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_ai.c — AI (docs/ui.md, AI): what the cameras detect, and their
 * detections found again.
 *
 *   Detection    per camera: which kinds it detects (and "not supported
 *                by this camera" where it cannot), each switched on or off
 *                and how sensitive, and, drawn on the camera's picture,
 *                the motion cells (dragged on and off), lines (two ends
 *                and the direction that counts) and fields (polygons).
 *                Read from the camera; Save asks first, writes to the
 *                camera, reads it back and says whether it took it.
 *   Event search by camera, kind and time: the events with the picture
 *                taken when they began; a click plays from a few seconds
 *                before (the playback screen, once there is one), Back up
 *                copies them to a USB disk or a share.
 *   Licence plates  the plates the cameras read, by (part of) their text,
 *                camera and time: Latin and Cyrillic look-alikes are the
 *                same letter, so a Latin keyboard finds a Russian plate;
 *                each with the picture taken as it was read, Play and
 *                Back up as the event search's.
 *   Statistics   counts per hour or day as stacked bars, people and
 *                vehicles in all, per camera.
 *
 * Detection is what the cameras detect on their own chips: this page sets
 * them and reads what they reported. The recorder's own detection, on a
 * board with a neural-network engine, is set in Events > Recorder events
 * (recdet.h); what it finds is the camera's events, searched and counted
 * here with them. Seeing it needs the playback permission, changing a
 * camera's detection cameras.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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
/* Events per page: as many as the page holds without scrolling, 5 at
 * 100 %; the rows keep their pictures' size (THUMB_*), the rest above
 * them (LIST_TOP, at 100 %) gets smaller. */
#define ROWS_MAX   8
#define LIST_TOP   (290 + 24)
#define ROWS       rows_per_page()
#define FOUND_MAX  210
#define THUMB_W    96                   /* the events' pictures: not scaled, they are the content */
#define THUMB_H    54
/* The chart: 880 x 190 at 100 %; the pane's width less CHART_ROOM, and
 * what the page leaves of the screen's height (stats_open). */
#define CHART_W100 880
#define CHART_ROOM UI_PX(972 - 880)
#define CHART_REST UI_PX(720 - 190)
#define NAV_W      UI_PX(260)           /* ui_settings.c's left pane */

static const ui_ai_t *AI(void) { return ui_model()->ai; }

static int rows_per_page(void)
{
    int n = (lv_display_get_vertical_resolution(NULL) - UI_PX(LIST_TOP)) / (THUMB_H + UI_PX(10) + VG_SPACE_XS);
    return n < 5 ? 5 : n > ROWS_MAX ? ROWS_MAX : n;
}

/* The detection kinds: UI_EV_* bits 0..5. */
static const struct {
    const char           *name;
    const lv_image_dsc_t *icon;
    uint32_t              color;
} K[UI_DET_KINDS] = {
    { "Motion", &ui_icon_ev_motion, VG_COLOR_EV_MOTION },     { "People", &ui_icon_ev_human, VG_COLOR_EV_HUMAN },
    { "Faces", &ui_icon_ev_face, VG_COLOR_EV_HUMAN },         { "Vehicles", &ui_icon_ev_vehicle, VG_COLOR_EV_VEHICLE },
    { "Line crossing", &ui_icon_ev_line, VG_COLOR_EV_LINE }, { "Intrusion", &ui_icon_ev_intrusion, VG_COLOR_EV_FIELD },
};

/* The store's event types (1 motion .. 10 other). */
static const char *const TYPE_NAME[UI_BAK_EV_TYPES] = { "",        "Motion",       "Person",     "Face",
                                                        "Vehicle", "Line crossed", "Intrusion",  "Video loss",
                                                        "Tamper",  "Alarm input",  "Other",      "Disk",
                                                        "Plate",   "Animal" };
static const lv_image_dsc_t *type_icon(int t)
{
    static const lv_image_dsc_t *const I[] = { NULL, &ui_icon_ev_motion, &ui_icon_ev_human, &ui_icon_ev_face,
                                               &ui_icon_ev_vehicle, &ui_icon_ev_line, &ui_icon_ev_intrusion,
                                               &ui_icon_ev_video_loss, &ui_icon_ev_tamper, &ui_icon_ev_alarm_in,
                                               &ui_icon_ev_other };
    if (t == 12) return &ui_icon_ev_vehicle;            /* a plate read: its vehicle */
    if (t == 13) return &ui_icon_ev_animal;
    return t > 0 && t <= 10 ? I[t] : &ui_icon_ev_other;
}
static uint32_t type_color(int t)
{
    return t == 1 ? VG_COLOR_EV_MOTION : t == 2 || t == 3 ? VG_COLOR_EV_HUMAN : t == 4 || t == 12 ? VG_COLOR_EV_VEHICLE
         : t == 5 ? VG_COLOR_EV_LINE : t == 6 ? VG_COLOR_EV_FIELD : VG_COLOR_EV_OTHER;
}

static time_t now_s(void) { return ui_model()->now ? ui_model()->now() : time(NULL); }

static long long midnight(time_t t)
{
    struct tm tm;
    localtime_r(&t, &tm);
    tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
    tm.tm_isdst = -1;
    return (long long)mktime(&tm);
}

/* The channels with a camera (0-based), in order. */
static int cameras(int *out, int max)
{
    int n = 0;
    for (int c = 0; c < ui_model()->channels && c < UI_REC_CAMS && n < max; ++c)
        if (ui_channel(c)->configured) out[n++] = c;
    return n;
}

static lv_obj_t *hbox(lv_obj_t *parent)
{
    lv_obj_t *b = ui_set_hbox(parent);
    lv_obj_set_style_pad_column(b, VG_SPACE_SM, 0);
    return b;
}

/* The search pages' filters: a panel of rows (cameras, kinds, when) a
 * VG_SPACE_SM apart, as a row's chips are when they wrap; a section's rows
 * (ui_set_row) bring their own padding, these do not. */
static lv_obj_t *filters(lv_obj_t *pane)
{
    lv_obj_t *f = ui_set_section(pane, NULL);
    lv_obj_set_style_pad_row(f, VG_SPACE_SM, 0);
    return f;
}

static lv_obj_t *wrap_row(lv_obj_t *parent)
{
    lv_obj_t *r = hbox(parent);
    lv_obj_set_width(r, LV_PCT(100));
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_row(r, VG_SPACE_SM, 0);
    return r;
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

/* A record field's value as the model's settings have it ("" none). */
static int setting_int(const char *sec_key, const char *key, int def)
{
    int sec = ui_set_section_index(sec_key);
    if (sec < 0) return def;
    const ui_section_t *s = &ui_model()->sections[sec];
    for (int f = 0; f < s->n_fields; ++f)
        if (!strcmp(s->fields[f].key, key)) {
            char v[32];
            ui_model()->get_value(sec, -1, f, v, sizeof v);
            return v[0] ? atoi(v) : def;
        }
    return def;
}

/* What a recording keeps before and after an event (record.pre_s,
 * record.post_s where this vigild has them). */
static int pre_s(void) { return setting_int("record", "pre_s", 5); }
static int post_s(void) { return setting_int("record", "post_s", 10); }

/* ======================================================================================= */
/* ---- Detection ------------------------------------------------------------------------ */

enum { M_CELLS, M_LINES, M_FIELDS };
enum { D_NONE, D_PAINT, D_END_A, D_END_B, D_LINE_MOVE, D_NEW_LINE, D_VERTEX, D_FIELD_MOVE, D_CLICK };

typedef struct {
    ui_set_t     *s;
    int           chans[UI_REC_CAMS], n_chans, ch;
    ui_det_t      cur, edit;            /* as the camera has it; as edited */
    unsigned      gen;
    int           writing;              /* a write queued: its result says how it went */
    int           mode, sel_line, sel_field, adding;
    int           new_n;                /* the field being drawn */
    ui_pt_t       new_p[UI_DET_PTS];
    int           drag, drag_i, drag_k, paint, moved;
    ui_pt_t       grab;                 /* where a move started (picture units) */
    ui_det_t      grab_shape;
    lv_obj_t     *cam_dd /* a ui_chan_pick */, *state, *pic, *img, *nopic, *verify, *perm_note;
    lv_obj_t     *kind_sw[UI_DET_KINDS], *sens[UI_DET_KINDS], *sens_val[UI_DET_KINDS];
    lv_obj_t     *kinds_box, *mode_row, *mode_btn[3], *tools[3], *hint, *dir_btn, *new_line, *new_field, *finish;
    lv_image_dsc_t dsc;
    int           have_pic;
    lv_area_t     prect;                /* the picture inside `pic` */
    int           box_w, box_h;         /* `pic`'s size (det_box) */
    lv_timer_t   *timer;
} det_t;

static int g_det_ch = -1;               /* the camera chosen last, kept while vigild runs */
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
        const char *w = "Both ways";
        if (d->sel_line >= 0 && d->sel_line < x->n_lines)
            w = x->lines[d->sel_line].dir == UI_DIR_AB ? "A to B" : x->lines[d->sel_line].dir == UI_DIR_BA ? "B to A"
                                                                                                         : "Both ways";
        lv_label_set_text_fmt(ui_btn_label(d->dir_btn), LV_SYMBOL_LOOP "  %s", w);
        if (d->sel_line >= 0 && x->line_dir) lv_obj_remove_state(d->dir_btn, LV_STATE_DISABLED);
        else lv_obj_add_state(d->dir_btn, LV_STATE_DISABLED);
    }
    if (d->hint) {
        const char *h = "";
        if (d->mode == M_CELLS)
            h = "Drag across the cells: from a cell not watched, the cells passed are watched; from a watched one, "
                "they are not.";
        else if (d->mode == M_LINES)
            h = d->adding ? "Drag across the picture from A to B." : "Drag an end to move it, the line to move it "
                                                                     "whole; a click on a line picks it.";
        else
            h = d->adding ? "Click the corners; click the first corner again (or Finish) to close the field."
                          : "Drag a corner to move it, the field to move it whole; a click in a field picks it.";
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
        ui_toast(UI_TOAST_WARN, "The camera takes no more lines");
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
        ui_toast(UI_TOAST_WARN, "Click a line first");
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
        ui_toast(UI_TOAST_WARN, "The camera takes no more fields");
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
        ui_toast(UI_TOAST_WARN, "Click a field first");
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
    ui_label(d->kinds_box, "WHAT IT DETECTS", VG_FONT_SM_LV, UI_C(TEXT2));
    for (int k = 0; k < UI_DET_KINDS; ++k) {
        lv_obj_t *row = hbox(d->kinds_box);
        lv_obj_set_width(row, LV_PCT(100));
        lv_obj_set_height(row, UI_PX(36));
        int sup = x->state == UI_DET_READY && (x->supported & bit(k));
        ui_icon(row, K[k].icon, sup ? K[k].color : VG_COLOR_TEXT2);
        lv_obj_t *n = ui_label(row, K[k].name, VG_FONT_MD_LV, UI_C(TEXT));
        lv_obj_set_width(n, UI_PX(116));
        if (x->state != UI_DET_READY) continue;
        if (!sup) {
            ui_label(row, "Not supported by this camera", VG_FONT_SM_LV, UI_C(TEXT2));
            continue;
        }
        if (x->switchable & bit(k)) {
            d->kind_sw[k] = ui_set_switch(d->s, row, !!(x->enabled & bit(k)));
            lv_obj_add_event_cb(d->kind_sw[k], kind_sw_cb, LV_EVENT_VALUE_CHANGED, d);
        } else {
            const char *how = k == 4 ? "while a line is drawn" : k == 5 ? "while a field is drawn" : "set in the camera";
            lv_obj_t *l = ui_label(row, "", VG_FONT_SM_LV, x->enabled & bit(k) ? UI_C(OK) : UI_C(TEXT2));
            lv_label_set_text_fmt(l, "%s (%s)", x->enabled & bit(k) ? "On" : "Off", how);
        }
        if (x->sensitive & bit(k)) {
            lv_obj_t *sr = hbox(d->kinds_box);
            lv_obj_set_style_pad_left(sr, UI_PX(28), 0);
            lv_obj_set_height(sr, UI_PX(30));
            lv_obj_t *t = ui_label(sr, "Sensitivity", VG_FONT_SM_LV, UI_C(TEXT2));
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
    case UI_DET_OFF: return "No camera on this channel, or it is disabled.";
    case UI_DET_IDLE:
    case UI_DET_BUSY: return "Asking the camera...";
    case UI_DET_NONE: return "This camera has no detection settings vigil can set.";
    case UI_DET_ERROR: return "The camera could not be read.";
    default: return "";
    }
}

/* Show what is known: the state line, the kinds, the tools, the picture. */
static void det_show(det_t *d)
{
    const ui_det_t *x = &d->edit;
    char t[240];
    if (d->writing) {
        snprintf(t, sizeof t, LV_SYMBOL_REFRESH "  Writing to the camera, then reading it back...");
    } else if (d->cur.state == UI_DET_READY) {
        snprintf(t, sizeof t, LV_SYMBOL_OK "  Read from the camera over %s", !strcmp(x->backend, "netip") ? "NETIP"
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
    else lv_label_set_text(d->hint, x->state == UI_DET_READY ? "No area, line or field is set on this camera "
                                                               "from here." : "");
    if (d->cur.verified == 0 && d->cur.mismatch[0]) {
        lv_label_set_text_fmt(d->verify, LV_SYMBOL_WARNING "  The camera reads back otherwise: %s", d->cur.mismatch);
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
        lv_label_set_text(d->nopic, "No picture from this camera: the areas are drawn on the whole frame.");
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
            if (got.verified == 1) ui_toast(UI_TOAST_OK, "Written to %s and read back", cam);
            else ui_toast(UI_TOAST_WARN, "%s answered, but reads back otherwise: %s", cam, got.mismatch);
        } else {
            /* Nothing written: the edits stay, to try again. */
            d->cur.state = got.state;
            snprintf(d->cur.error, sizeof d->cur.error, "%s", got.error);
            ui_toast(UI_TOAST_BAD, "%s: %s", cam, got.error[0] ? got.error : "the camera refused the settings");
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
    g_det_ch = ch;
    d->have_pic = 0;
    d->writing = 0;
    d->prect = (lv_area_t){ 0, 0, d->box_w - 1, d->box_h - 1 };
    lv_obj_add_flag(d->img, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(d->nopic, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(d->nopic, "Getting the camera's picture...");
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

static void cam_dd_cb(lv_event_t *e)
{
    det_t *d = lv_event_get_user_data(e);
    int sel = ui_chan_pick_get(d->cam_dd);
    if (sel < 0 || sel >= d->n_chans || d->chans[sel] == d->ch) return;
    if (det_dirty_(d)) {
        /* Back to the camera shown until the question is answered. */
        for (int i = 0; i < d->n_chans; ++i)
            if (d->chans[i] == d->ch) ui_chan_pick_set(d->cam_dd, i);
        g_ask = (det_ask_t){ d, d->chans[sel] };
        ui_confirm("Discard the changes to this camera's detection?", "Discard", det_switch_yes, &g_ask);
        return;
    }
    det_switch(d, d->chans[sel]);
}

static void reload_cb(lv_event_t *e)
{
    det_t *d = lv_event_get_user_data(e);
    if (d->writing) return;
    if (det_dirty_(d)) {
        g_ask = (det_ask_t){ d, -1 };
        ui_confirm("Discard the changes and read the camera again?", "Discard", det_switch_yes, &g_ask);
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

static void *det_open(ui_set_t *s, lv_obj_t *pane)
{
    if (!AI() || !AI()->det_get) {
        ui_set_hide_actions(s);
        ui_set_note(pane, "This vigild cannot set the cameras' detection.", UI_C(TEXT2));
        return NULL;
    }
    det_t *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->s = s;
    d->sel_line = d->sel_field = -1;
    det_box(d);
    g_det = d;
    d->n_chans = cameras(d->chans, UI_REC_CAMS);
    if (!d->n_chans) {
        ui_set_hide_actions(s);
        ui_set_note(pane, "No camera yet: add one under Camera.", UI_C(TEXT2));
        return d;
    }
    /* The cameras' own detection: an analog input has none (greyed). */
    int sel = -1;
    for (int i = 0; i < d->n_chans; ++i)
        if (d->chans[i] == g_det_ch && !ui_chan_lacks(d->chans[i], UI_CAP_ANALYTICS, NULL, 0)) sel = i;
    for (int i = 0; i < d->n_chans && sel < 0; ++i)
        if (!ui_chan_lacks(d->chans[i], UI_CAP_ANALYTICS, NULL, 0)) sel = i;
    if (sel < 0) {
        ui_set_hide_actions(s);
        ui_set_note(pane, "No IP camera yet: analog inputs have no camera detection.", UI_C(TEXT2));
        return d;
    }
    g_det_ch = d->chans[sel];
    lv_obj_t *top = hbox(pane);
    lv_obj_set_width(top, LV_PCT(100));
    ui_label(top, "Camera", VG_FONT_MD_LV, UI_C(TEXT));
    d->cam_dd = ui_chan_pick(top, ui_set_group(s), NULL, d->chans, d->n_chans, sel);
    ui_chan_pick_need(d->cam_dd, 0, d->chans, d->n_chans, UI_CAP_ANALYTICS);
    lv_obj_add_event_cb(d->cam_dd, cam_dd_cb, LV_EVENT_VALUE_CHANGED, d);
    d->state = ui_label(top, "", VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_set_flex_grow(d->state, 1);
    lv_label_set_long_mode(d->state, LV_LABEL_LONG_DOT);
    lv_obj_t *rb = ui_set_button(s, top, LV_SYMBOL_REFRESH, "Read again");
    lv_obj_add_event_cb(rb, reload_cb, LV_EVENT_CLICKED, d);
    if (!ui_allowed(UI_PERM_CAMERAS))
        d->perm_note = ui_set_note(pane, LV_SYMBOL_WARNING "  Changing a camera's detection needs the cameras "
                                         "permission.", UI_C(WARN));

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
    static const char *const MODES[3] = { "Motion area", "Lines", "Fields" };
    for (int m = 0; m < 3; ++m) {
        d->mode_btn[m] = ui_set_button(s, d->mode_row, NULL, MODES[m]);
        lv_obj_add_style(d->mode_btn[m], &ui_st_btn_checked, LV_STATE_CHECKED);
        lv_obj_add_event_cb(d->mode_btn[m], mode_cb, LV_EVENT_CLICKED, d);
    }
    d->tools[M_CELLS] = hbox(left);
    tool_btn(d, d->tools[M_CELLS], NULL, "All", cells_cb, 0);
    tool_btn(d, d->tools[M_CELLS], NULL, "None", cells_cb, 1);
    tool_btn(d, d->tools[M_CELLS], NULL, "Invert", cells_cb, 2);
    d->tools[M_LINES] = hbox(left);
    d->new_line = tool_btn(d, d->tools[M_LINES], LV_SYMBOL_PLUS, "New line", new_line_cb, 0);
    lv_obj_add_style(d->new_line, &ui_st_btn_checked, LV_STATE_CHECKED);
    d->dir_btn = tool_btn(d, d->tools[M_LINES], LV_SYMBOL_LOOP, "Both ways", dir_cb, 0);
    tool_btn(d, d->tools[M_LINES], LV_SYMBOL_TRASH, "Delete", del_line_cb, 0);
    d->tools[M_FIELDS] = hbox(left);
    d->new_field = tool_btn(d, d->tools[M_FIELDS], LV_SYMBOL_PLUS, "New field", new_field_cb, 0);
    lv_obj_add_style(d->new_field, &ui_st_btn_checked, LV_STATE_CHECKED);
    d->finish = tool_btn(d, d->tools[M_FIELDS], LV_SYMBOL_OK, "Finish", finish_cb, 0);
    tool_btn(d, d->tools[M_FIELDS], LV_SYMBOL_TRASH, "Delete", del_field_cb, 0);
    d->hint = ui_label(left, "", VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_set_width(d->hint, d->box_w);
    lv_label_set_long_mode(d->hint, LV_LABEL_LONG_WRAP);

    d->kinds_box = vbox(main);
    lv_obj_set_flex_grow(d->kinds_box, 1);
    lv_obj_set_style_pad_row(d->kinds_box, 2, 0);

    d->verify = ui_set_note(pane, "", UI_C(WARN));
    lv_obj_add_flag(d->verify, LV_OBJ_FLAG_HIDDEN);
    ui_set_note(pane, "The cameras detect on their own chips; the recorder only sets them and takes their events. "
                      "Save writes to the camera (after asking) and reads it back.", UI_C(TEXT2));
    det_switch(d, d->chans[sel]);
    d->timer = lv_timer_create(det_poll_cb, POLL_MS, d);
    return d;
}

static int det_dirty(void *st) { return st && det_dirty_(st); }

static void det_write_yes(void *u)
{
    det_t *d = u;
    if (g_det != d) return;
    ui_det_t got;
    AI()->det_get(d->ch, &got);
    if (AI()->det_write(d->ch, &d->edit) < 0) {
        ui_toast(UI_TOAST_BAD, "The camera is busy: try again");
        return;
    }
    d->gen = got.gen;
    d->writing = 1;
    det_show(d);
}

static int det_save(void *st)
{
    det_t *d = st;
    if (!d || !d->n_chans || d->writing) return -1;
    if (!ui_allowed(UI_PERM_CAMERAS)) {
        ui_toast(UI_TOAST_WARN, "Changing a camera's detection needs the cameras permission");
        return -1;
    }
    if (!det_dirty_(d)) return 0;
    if (d->adding && d->mode == M_FIELDS) close_new_field(d);
    static char q[200];
    char cam[48];
    ui_chan_ref(d->ch, cam, sizeof cam);
    snprintf(q, sizeof q, "Write these detection settings to %s? The camera's own settings change: what it "
                          "detects, where, how sensitive.", cam);
    ui_confirm(q, "Write to the camera", det_write_yes, d);
    return 1;
}

static void det_cancel(void *st)
{
    det_t *d = st;
    if (!d || d->writing) return;
    det_load(d, &d->cur);
}

static void det_close(void *st)
{
    det_t *d = st;
    if (g_det == d) g_det = NULL;
    if (!d) return;
    if (d->timer) lv_timer_delete(d->timer);
    if (AI() && AI()->pictures_drop) AI()->pictures_drop();
    free(d);
}

int ui_ai_picture_area(lv_area_t *out)
{
    if (!g_det || !g_det->pic) return -1;
    pic_area(g_det, out);
    return 0;
}

/* ======================================================================================= */
/* ---- Event search ---------------------------------------------------------------------- */

static const char *const RANGES = "Last hour\nToday\nYesterday\nLast 24 hours\nLast 7 days\nLast 30 days";

static void range_of(int r, long long *from, long long *to)
{
    time_t now = now_s();
    long long day = midnight(now);
    *to = (long long)now + 1;
    switch (r) {
    case 0: *from = now - 3600; break;
    case 1: *from = day; break;
    case 2: *from = midnight((time_t)(day - 12 * 3600)), *to = day; break;
    case 3: *from = now - 86400; break;
    case 4: *from = day - 6 * 86400LL; break;
    default: *from = day - 29 * 86400LL; break;
    }
}

/* What the search had, kept while vigild runs (like Backup's). */
static struct {
    int            init, range, searched, page, total, n;
    uint64_t       cams;
    unsigned       types;
    ui_ai_event_t  ev[FOUND_MAX];
} g_q;

/* The chips' kinds: the detections, and the rest as one. */
static const struct {
    const char *name;
    unsigned    types;
} KIND_CHIPS[] = {
    { "Motion", 1u << 1 }, { "People", 1u << 2 | 1u << 3 }, { "Vehicles", 1u << 4 | 1u << 12 }, { "Lines", 1u << 5 },
    { "Intrusion", 1u << 6 }, { "Other", 1u << 7 | 1u << 8 | 1u << 9 | 1u << 10 },
};
#define N_KIND_CHIPS (int)(sizeof KIND_CHIPS / sizeof KIND_CHIPS[0])

typedef struct {
    ui_set_t      *s;
    int            chans[UI_REC_CAMS], n_chans;
    lv_obj_t      *cam_chip[UI_REC_CAMS + 1], *kind_chip[N_KIND_CHIPS + 1], *range_dd, *count, *list, *prev, *next, *pager;
    int            row_ev[ROWS_MAX];
    lv_timer_t    *timer;
} srch_t;

static srch_t *g_srch;

static void chip_style(lv_obj_t *b)
{
    lv_obj_add_style(b, &ui_st_btn_checked, LV_STATE_CHECKED);
}

/* A camera among the searches' chips: its number in a square. */
static lv_obj_t *cam_chip(ui_set_t *s, lv_obj_t *parent, int ch, lv_event_cb_t cb, void *user)
{
    lv_obj_t *b = ui_chan_btn(parent, ch);
    lv_group_add_obj(ui_set_group(s), b);
    char why[96];
    /* What the cameras' AI found: none from an analog input. */
    if (ui_chan_lacks(ch, UI_CAP_ANALYTICS, why, sizeof why)) ui_chan_btn_refuse(b, why);
    else lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, user);
    return b;
}

static void chips_sync(srch_t *k)
{
    uint64_t all = 0;
    for (int i = 0; i < k->n_chans; ++i) all |= 1ull << k->chans[i];
    for (int i = 0; i < k->n_chans; ++i) {
        if (g_q.cams & (1ull << k->chans[i])) lv_obj_add_state(k->cam_chip[i + 1], LV_STATE_CHECKED);
        else lv_obj_remove_state(k->cam_chip[i + 1], LV_STATE_CHECKED);
    }
    if (!g_q.cams || (g_q.cams & all) == all) lv_obj_add_state(k->cam_chip[0], LV_STATE_CHECKED);
    else lv_obj_remove_state(k->cam_chip[0], LV_STATE_CHECKED);
    unsigned kall = 0;
    for (int i = 0; i < N_KIND_CHIPS; ++i) {
        kall |= KIND_CHIPS[i].types;
        if (g_q.types & KIND_CHIPS[i].types) lv_obj_add_state(k->kind_chip[i + 1], LV_STATE_CHECKED);
        else lv_obj_remove_state(k->kind_chip[i + 1], LV_STATE_CHECKED);
    }
    if (!g_q.types || (g_q.types & kall) == kall) lv_obj_add_state(k->kind_chip[0], LV_STATE_CHECKED);
    else lv_obj_remove_state(k->kind_chip[0], LV_STATE_CHECKED);
}

static void cam_chip_cb(lv_event_t *e)
{
    srch_t *k = lv_event_get_user_data(e);
    lv_obj_t *b = lv_event_get_target(e);
    if (b == k->cam_chip[0]) {
        g_q.cams = 0;
    } else {
        for (int i = 0; i < k->n_chans; ++i)
            if (k->cam_chip[i + 1] == b) g_q.cams ^= 1ull << k->chans[i];
    }
    chips_sync(k);
}

static void kind_chip_cb(lv_event_t *e)
{
    srch_t *k = lv_event_get_user_data(e);
    lv_obj_t *b = lv_event_get_target(e);
    if (b == k->kind_chip[0]) {
        g_q.types = 0;
    } else {
        for (int i = 0; i < N_KIND_CHIPS; ++i)
            if (k->kind_chip[i + 1] == b) g_q.types ^= KIND_CHIPS[i].types;
    }
    chips_sync(k);
}

static void when_text(long long t, char *out, size_t cap)
{
    time_t tt = (time_t)t;
    struct tm tm;
    localtime_r(&tt, &tm);
    ui_format_datetime(&tm, 1, out, cap);
}

/* ---- pictures in the results: thumbnails, and the viewer ---------------------------------- */

/* A result's picture: decoded off this thread (AI()->picture), the kind's
 * icon until then and where there is none. A detection's pictures the
 * camera sent (img) are clickable: the viewer. */
typedef struct {
    lv_obj_t             *box, *img;
    lv_image_dsc_t        dsc;
    char                  key[72];
    int                   w, h, done;
    const lv_image_dsc_t *icon;
    uint32_t              color;
} thumb_t;

static void pic_dsc(lv_image_dsc_t *dsc, const ui_pic_t *p)
{
    memset(dsc, 0, sizeof *dsc);
    dsc->header.magic = LV_IMAGE_HEADER_MAGIC;
    dsc->header.cf = LV_COLOR_FORMAT_XRGB8888;
    dsc->header.w = (uint32_t)p->w;
    dsc->header.h = (uint32_t)p->h;
    dsc->header.stride = (uint32_t)p->w * 4;
    dsc->data = (const uint8_t *)p->px;
    dsc->data_size = (uint32_t)(p->w * p->h * 4);
}

/* The key of an event's picture: what the camera sent (its target, else
 * its frame, or `pic` when given), else the snapshot taken; "" none. */
static void img_key(unsigned long long img, int pics, int pic, char *out, size_t cap)
{
    if (!pic) pic = pics & UI_AI_PIC_TARGET ? UI_AI_PIC_TARGET : UI_AI_PIC_FULL;
    if (img && (pics & pic)) snprintf(out, cap, "img:%llu:%c", img, pic == UI_AI_PIC_FULL ? 'f' : 't');
    else if (cap) out[0] = 0;
}

static void thumb_icon(thumb_t *t)
{
    lv_obj_center(ui_icon(t->box, t->icon, t->color));
    t->done = 1;
}

/* A thumbnail of `w` x `h` in `parent` for `key` ("" none: the icon). */
static lv_obj_t *thumb_make(thumb_t *t, lv_obj_t *parent, int w, int h, const char *key, const lv_image_dsc_t *icon,
                            uint32_t color)
{
    memset(t, 0, sizeof *t);
    t->w = w;
    t->h = h;
    t->icon = icon;
    t->color = color;
    snprintf(t->key, sizeof t->key, "%s", key);
    t->box = lv_obj_create(parent);
    ui_plain(t->box);
    ui_inert(t->box);
    lv_obj_set_size(t->box, w, h);
    lv_obj_set_style_bg_color(t->box, UI_C(CHIP), 0);
    lv_obj_set_style_bg_opa(t->box, LV_OPA_COVER, 0);
    if (key[0]) {
        t->img = lv_image_create(t->box);
        ui_inert(t->img);
        lv_obj_center(t->img);
    } else {
        thumb_icon(t);
    }
    return t->box;
}

static void thumb_poll(thumb_t *t)
{
    if (!t->box || t->done || !AI()->picture) return;
    ui_pic_t p;
    int rc = AI()->picture(t->key, t->w, t->h, &p);
    if (rc == 0) return;
    t->done = 1;
    if (rc < 0) {
        thumb_icon(t);
        return;
    }
    pic_dsc(&t->dsc, &p);
    lv_image_set_src(t->img, &t->dsc);
    lv_obj_center(t->img);
}

/* The viewer: a detection's frame with its target's box drawn on it, the
 * target beside it, and what the camera said. One at a time, on the
 * popup layer; closed by a click outside, Back or Close. */
#define VIEW_W100  900                  /* the window at 100 % */
#define VIEW_FW    UI_PX(560)           /* the frame's room, 16:9 */
#define VIEW_FH    UI_PX(315)
#define VIEW_TW    UI_PX(260)           /* the target's */
#define VIEW_TH    UI_PX(150)

static struct {
    lv_obj_t      *panel, *full, *target, *fbox, *tbox;
    lv_image_dsc_t fdsc, tdsc;
    char           fkey[48], tkey[48];
    int            fdone, tdone, fw, fh;        /* the frame as shown */
    ui_ai_image_t  im;
    lv_timer_t    *timer;
    int            cam;
    long long      t;
} V;

int ui_ai_viewer_open(void) { return V.panel != NULL; }

static void view_poll(lv_timer_t *tm)
{
    (void)tm;
    ui_pic_t p;
    if (!V.fdone && V.fkey[0]) {
        int rc = AI()->picture(V.fkey, VIEW_FW, VIEW_FH, &p);
        if (rc) V.fdone = 1;
        if (rc > 0) {
            pic_dsc(&V.fdsc, &p);
            V.fw = p.w;
            V.fh = p.h;
            lv_image_set_src(V.full, &V.fdsc);
            lv_obj_center(V.full);
        } else if (rc < 0) {
            lv_obj_center(ui_label(V.fbox, "The frame cannot be shown", VG_FONT_SM_LV, UI_C(TEXT2)));
        }
    }
    if (!V.tdone && V.tkey[0]) {
        int rc = AI()->picture(V.tkey, VIEW_TW, VIEW_TH, &p);
        if (rc) V.tdone = 1;
        if (rc > 0) {
            pic_dsc(&V.tdsc, &p);
            lv_image_set_src(V.target, &V.tdsc);
            lv_obj_center(V.target);
        }
    }
}

/* The target's box on the frame, in the frame's pixels scaled to what is shown. */
static void view_box_cb(lv_event_t *e)
{
    if (!V.fw || V.im.box_w <= 0 || V.im.full_w <= 0 || V.im.full_h <= 0) return;
    lv_obj_t *o = lv_event_get_target(e);
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    long fx = V.im.full_w, fy = V.im.full_h;
    /* A camera whose box is not in the frame's pixels but in XM's 0..8191. */
    if (V.im.box_x + V.im.box_w > fx || V.im.box_y + V.im.box_h > fy) fx = fy = 8192;
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.bg_opa = LV_OPA_TRANSP;
    d.border_color = UI_C(ACCENT);
    d.border_width = UI_PX(3) > 2 ? UI_PX(3) : 2;
    d.border_opa = LV_OPA_COVER;
    lv_area_t b = { a.x1 + (int32_t)(V.im.box_x * (long)V.fw / fx), a.y1 + (int32_t)(V.im.box_y * (long)V.fh / fy),
                    a.x1 + (int32_t)((V.im.box_x + V.im.box_w) * (long)V.fw / fx),
                    a.y1 + (int32_t)((V.im.box_y + V.im.box_h) * (long)V.fh / fy) };
    lv_draw_rect(lv_event_get_layer(e), &d, &b);
}

static void view_deleted_cb(lv_event_t *e)
{
    (void)e;
    if (V.timer) lv_timer_delete(V.timer);
    memset(&V, 0, sizeof V);
}

static void view_close_cb(lv_event_t *e)
{
    (void)e;
    ui_popup_close();
}

static void view_play_cb(lv_event_t *e)
{
    (void)e;
    int cam = V.cam;
    long long t = V.t;
    ui_popup_close();
    if (!AI()->play) {
        ui_not_yet("Playback");
        return;
    }
    AI()->play(cam - 1, t - pre_s());
}

static void view_line(lv_obj_t *col, const char *k, const char *v)
{
    if (!v || !v[0]) return;
    lv_obj_t *r = hbox(col);
    lv_obj_set_width(r, LV_PCT(100));
    lv_obj_t *l = ui_label(r, k, VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_set_width(l, UI_PX(96));
    l = ui_label(r, v, VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_flex_grow(l, 1);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
}

/* Detection `id`'s pictures, larger: `cam` and `t` (s) for Play. */
static void view_open(unsigned long long id, int cam, long long t)
{
    if (!AI()->image || !AI()->picture) return;
    ui_ai_image_t im;
    if (AI()->image(id, &im) < 0) {
        ui_toast(UI_TOAST_WARN, "The pictures of that detection are gone");
        return;
    }
    lv_obj_t *panel = ui_popup_open(NULL, VIEW_W100);
    if (!panel) return;
    memset(&V, 0, sizeof V);
    V.panel = panel;
    V.im = im;
    V.cam = cam;
    V.t = t;
    img_key(id, im.pics, UI_AI_PIC_FULL, V.fkey, sizeof V.fkey);
    img_key(id, im.pics, UI_AI_PIC_TARGET, V.tkey, sizeof V.tkey);
    lv_obj_set_flex_flow(panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(panel, VG_SPACE_SM, 0);
    char when[48], cam_s[48], title[160];
    when_text(im.time_ms / 1000, when, sizeof when);
    ui_chan_ref(im.cam - 1, cam_s, sizeof cam_s);
    const char *tn = im.type > 0 && im.type < UI_BAK_EV_TYPES ? TYPE_NAME[im.type] : "Detection";
    snprintf(title, sizeof title, "%s   %s   %s%s%s", cam_s, when, tn, im.plate[0] ? " " : "", im.plate);
    lv_obj_t *head = hbox(panel);
    lv_obj_set_width(head, LV_PCT(100));
    ui_icon(head, type_icon(im.type), type_color(im.type));
    ui_label(head, title, VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_t *body = hbox(panel);
    lv_obj_set_width(body, LV_PCT(100));
    lv_obj_set_flex_align(body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    V.fbox = lv_obj_create(body);
    ui_plain(V.fbox);
    lv_obj_set_size(V.fbox, VIEW_FW, VIEW_FH);
    lv_obj_set_style_bg_color(V.fbox, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(V.fbox, LV_OPA_COVER, 0);
    if (V.fkey[0]) {
        V.full = lv_image_create(V.fbox);
        ui_inert(V.full);
        lv_obj_add_event_cb(V.full, view_box_cb, LV_EVENT_DRAW_POST, NULL);
    } else {
        lv_obj_center(ui_label(V.fbox, "The camera sent no frame", VG_FONT_SM_LV, UI_C(TEXT2)));
    }
    lv_obj_t *col = vbox(body);
    lv_obj_set_flex_grow(col, 1);
    lv_obj_set_style_pad_row(col, VG_SPACE_XS, 0);
    V.tbox = lv_obj_create(col);
    ui_plain(V.tbox);
    lv_obj_set_size(V.tbox, VIEW_TW, VIEW_TH);
    lv_obj_set_style_bg_color(V.tbox, UI_C(CHIP), 0);
    lv_obj_set_style_bg_opa(V.tbox, LV_OPA_COVER, 0);
    if (V.tkey[0]) {
        V.target = lv_image_create(V.tbox);
        ui_inert(V.target);
    } else {
        lv_obj_center(ui_label(V.tbox, "No target picture", VG_FONT_SM_LV, UI_C(TEXT2)));
    }
    char conf[16] = "", size[48] = "";
    if (im.conf >= 0) snprintf(conf, sizeof conf, "%d %%", im.conf);
    view_line(col, "Plate", im.plate);
    view_line(col, "Colour", im.color);
    view_line(col, "Confidence", conf);
    view_line(col, "Time", when);
    view_line(col, "Camera", cam_s);
    view_line(col, "Object", im.object);
    view_line(col, "Detection", im.detect);
    if (im.full_w) snprintf(size, sizeof size, "%d x %d", im.full_w, im.full_h);
    view_line(col, "Frame", size);
    lv_obj_t *btns = hbox(panel);
    lv_obj_set_width(btns, LV_PCT(100));
    lv_obj_set_flex_align(btns, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_t *pb = ui_btn(btns, LV_SYMBOL_PLAY, "Play");
    lv_obj_add_event_cb(pb, view_play_cb, LV_EVENT_CLICKED, NULL);
    ui_popup_focus_add(pb);
    lv_obj_t *cb = ui_btn(btns, LV_SYMBOL_CLOSE, "Close");
    lv_obj_add_event_cb(cb, view_close_cb, LV_EVENT_CLICKED, NULL);
    ui_popup_focus_add(cb);
    ui_popup_focus_obj(cb);
    lv_obj_add_event_cb(panel, view_deleted_cb, LV_EVENT_DELETE, NULL);
    ui_popup_place(NULL);
    V.timer = lv_timer_create(view_poll, POLL_MS / 2, NULL);
    view_poll(V.timer);
}

/* The thumbnail of a result with pictures: a click opens them. */
static void thumb_clickable(thumb_t *t, ui_set_t *s, lv_event_cb_t cb, int i)
{
    lv_obj_remove_flag(t->box, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_add_flag(t->box, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(t->box, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
    lv_obj_set_style_border_color(t->box, UI_C(ACCENT), LV_STATE_HOVERED);
    lv_obj_set_style_border_width(t->box, 2, LV_STATE_HOVERED);
    lv_obj_add_style(t->box, &ui_st_focus, LV_STATE_FOCUSED);
    lv_obj_set_user_data(t->box, (void *)(intptr_t)i);
    lv_obj_add_event_cb(t->box, cb, LV_EVENT_CLICKED, NULL);
    lv_group_add_obj(ui_set_group(s), t->box);
}

static thumb_t g_ev_thumb[ROWS_MAX];          /* the event search's rows' pictures */

static void results_build(srch_t *k);

static void play_ev(const ui_ai_event_t *ev)
{
    if (!AI()->play) {
        ui_not_yet("Playback");
        return;
    }
    AI()->play(ev->cam - 1, ev->time - pre_s());
}

static void row_cb(lv_event_t *e)
{
    srch_t *k = lv_event_get_user_data(e);
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    (void)k;
    if (i >= 0 && i < g_q.n) play_ev(&g_q.ev[i]);
}

static void backup_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    if (i < 0 || i >= g_q.n) return;
    const ui_ai_event_t *ev = &g_q.ev[i];
    long long dur = ev->dur_ms ? (ev->dur_ms + 999) / 1000 : 1;
    unsigned long long from = (unsigned long long)(ev->time - pre_s()) * 1000000ull;
    unsigned long long to = (unsigned long long)(ev->time + dur + post_s()) * 1000000ull;
    ui_vbackup_range(ev->cam - 1, 0, from, to, "around the event");
}

static void page_cb(lv_event_t *e)
{
    srch_t *k = lv_event_get_user_data(e);
    int d = lv_obj_get_user_data(lv_event_get_target(e)) ? 1 : -1;
    int pages = (g_q.n + ROWS - 1) / ROWS;
    g_q.page += d;
    if (g_q.page < 0) g_q.page = 0;
    if (g_q.page >= pages) g_q.page = pages ? pages - 1 : 0;
    results_build(k);
}

static void do_search(srch_t *k)
{
    long long from, to;
    g_q.range = (int)lv_dropdown_get_selected(k->range_dd);
    range_of(g_q.range, &from, &to);
    /* Bit k: channel k, camera k + 1, as the model takes them. */
    int n = AI()->search ? AI()->search(g_q.cams, g_q.types, from, to, g_q.ev, FOUND_MAX) : -1;
    g_q.searched = 1;
    g_q.total = n;
    g_q.n = n < 0 ? 0 : n < FOUND_MAX ? n : FOUND_MAX;
    g_q.page = 0;
    results_build(k);
}

static void search_cb(lv_event_t *e) { do_search(lv_event_get_user_data(e)); }

static void ev_view_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    if (i >= 0 && i < g_q.n && g_q.ev[i].img) view_open(g_q.ev[i].img, g_q.ev[i].cam, g_q.ev[i].time);
}

static void results_build(srch_t *k)
{
    /* The pictures go: the viewer showing one of them first. */
    if (V.panel) ui_popup_close();
    if (AI()->pictures_drop) AI()->pictures_drop();
    lv_obj_clean(k->list);
    memset(g_ev_thumb, 0, sizeof g_ev_thumb);
    if (!g_q.searched) {
        lv_label_set_text(k->count, "Choose cameras, kinds and a time, then Search.");
        lv_obj_add_flag(k->pager, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (g_q.total < 0) {
        lv_label_set_text(k->count, "The events cannot be read here.");
        lv_obj_add_flag(k->pager, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (g_q.total > g_q.n) lv_label_set_text_fmt(k->count, "%d events, the newest %d shown", g_q.total, g_q.n);
    else lv_label_set_text_fmt(k->count, "%d event%s", g_q.total, g_q.total == 1 ? "" : "s");
    int pages = (g_q.n + ROWS - 1) / ROWS;
    if (g_q.page >= pages) g_q.page = pages ? pages - 1 : 0;      /* a page at another UI size */
    if (pages > 1) {
        lv_obj_remove_flag(k->pager, LV_OBJ_FLAG_HIDDEN);
        lv_obj_t *pl = lv_obj_get_child(k->pager, 1);
        lv_label_set_text_fmt(pl, "%d / %d", g_q.page + 1, pages);
    } else {
        lv_obj_add_flag(k->pager, LV_OBJ_FLAG_HIDDEN);
    }
    if (!g_q.n) {
        ui_label(k->list, "Nothing in that time.", VG_FONT_MD_LV, UI_C(TEXT2));
        return;
    }
    for (int r = 0; r < ROWS; ++r) {
        int i = g_q.page * ROWS + r;
        k->row_ev[r] = -1;
        if (i >= g_q.n) break;
        k->row_ev[r] = i;
        const ui_ai_event_t *ev = &g_q.ev[i];
        lv_obj_t *row = lv_button_create(k->list);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, LV_PCT(100), THUMB_H + UI_PX(10));
        lv_obj_set_style_bg_color(row, UI_C(PANEL2), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(row, UI_C(HOVER), LV_STATE_HOVERED);
        lv_obj_set_style_radius(row, VG_RADIUS_SM, 0);
        lv_obj_set_style_pad_all(row, UI_PX(5), 0);
        lv_obj_set_style_pad_column(row, VG_SPACE_MD, 0);
        lv_obj_add_style(row, &ui_st_focus, LV_STATE_FOCUSED);
        lv_obj_set_layout(row, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_user_data(row, (void *)(intptr_t)i);
        lv_obj_add_event_cb(row, row_cb, LV_EVENT_CLICKED, k);
        lv_group_add_obj(ui_set_group(k->s), row);
        /* What the camera sent with it (the plate, the person; else its
         * frame), else the picture taken when it began, else the kind's
         * icon. */
        char key[72];
        img_key(ev->img, ev->img_pics, 0, key, sizeof key);
        if (!key[0]) snprintf(key, sizeof key, "%s", ev->snapshot);
        thumb_make(&g_ev_thumb[r], row, THUMB_W, THUMB_H, key, type_icon(ev->type), type_color(ev->type));
        if (ev->img && ev->img_pics) thumb_clickable(&g_ev_thumb[r], k->s, ev_view_cb, i);
        lv_obj_t *col = vbox(row);
        ui_inert(col);
        lv_obj_set_flex_grow(col, 1);
        lv_obj_set_style_pad_row(col, 2, 0);
        char when[48], cam[48], line[160];
        when_text(ev->time, when, sizeof when);
        ui_chan_ref(ev->cam - 1, cam, sizeof cam);
        snprintf(line, sizeof line, "%s   %s", when, cam);
        ui_label(col, line, VG_FONT_MD_LV, UI_C(TEXT));
        lv_obj_t *l2 = hbox(col);
        ui_inert(l2);
        ui_icon(l2, type_icon(ev->type), type_color(ev->type));
        const char *tn = ev->type > 0 && ev->type < UI_BAK_EV_TYPES ? TYPE_NAME[ev->type] : "Event";
        char dur[24] = "";
        if (ev->dur_ms) snprintf(dur, sizeof dur, "   %u s", (ev->dur_ms + 999) / 1000);
        if (ev->plate[0]) snprintf(dur, sizeof dur, " %.20s", ev->plate);
        snprintf(line, sizeof line, "%s%s   %s", tn, dur,
                 ev->from_log ? "alarm log only" : ev->recorded ? "recorded" : "not recorded");
        ui_label(l2, line, VG_FONT_SM_LV, UI_C(TEXT2));
        lv_obj_t *pb = ui_btn(row, LV_SYMBOL_PLAY, "Play");
        lv_obj_set_user_data(pb, (void *)(intptr_t)i);
        lv_obj_add_event_cb(pb, row_cb, LV_EVENT_CLICKED, k);
        lv_group_add_obj(ui_set_group(k->s), pb);
        lv_obj_t *bb = ui_btn(row, LV_SYMBOL_DOWNLOAD, "Back up");
        lv_obj_set_user_data(bb, (void *)(intptr_t)i);
        lv_obj_add_event_cb(bb, backup_cb, LV_EVENT_CLICKED, k);
        lv_group_add_obj(ui_set_group(k->s), bb);
        if (!ev->recorded) lv_obj_add_state(bb, LV_STATE_DISABLED);
    }
}

static void thumbs_cb(lv_timer_t *t)
{
    (void)t;
    for (int r = 0; r < ROWS; ++r) thumb_poll(&g_ev_thumb[r]);
}

static lv_obj_t *chip(srch_t *k, lv_obj_t *parent, const char *text, lv_event_cb_t cb)
{
    lv_obj_t *b = ui_set_button(k->s, parent, NULL, text);
    chip_style(b);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, k);
    return b;
}

static void *srch_open(ui_set_t *s, lv_obj_t *pane)
{
    ui_set_hide_actions(s);
    if (!AI() || !AI()->search) {
        ui_set_note(pane, "This vigild cannot search events.", UI_C(TEXT2));
        return NULL;
    }
    srch_t *k = calloc(1, sizeof *k);
    if (!k) return NULL;
    k->s = s;
    g_srch = k;
    if (!g_q.init) {
        g_q.init = 1;
        g_q.range = 1;                  /* today */
    }
    k->n_chans = cameras(k->chans, UI_REC_CAMS);
    lv_obj_t *f = filters(pane);
    lv_obj_t *r1 = wrap_row(f);
    lv_obj_t *l = ui_label(r1, "Cameras", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_width(l, UI_PX(90));
    k->cam_chip[0] = chip(k, r1, "All", cam_chip_cb);
    for (int i = 0; i < k->n_chans; ++i) k->cam_chip[i + 1] = cam_chip(s, r1, k->chans[i], cam_chip_cb, k);
    lv_obj_t *r2 = wrap_row(f);
    l = ui_label(r2, "Kinds", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_width(l, UI_PX(90));
    k->kind_chip[0] = chip(k, r2, "All", kind_chip_cb);
    for (int i = 0; i < N_KIND_CHIPS; ++i) k->kind_chip[i + 1] = chip(k, r2, KIND_CHIPS[i].name, kind_chip_cb);
    lv_obj_t *r3 = hbox(f);
    l = ui_label(r3, "When", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_width(l, UI_PX(90));
    k->range_dd = ui_set_dropdown(s, r3, RANGES, g_q.range, 200);
    lv_obj_t *go = ui_set_button(s, r3, LV_SYMBOL_EYE_OPEN, "Search");
    ui_btn_accent(go);
    lv_obj_add_event_cb(go, search_cb, LV_EVENT_CLICKED, k);
    chips_sync(k);

    lv_obj_t *head = hbox(pane);
    lv_obj_set_width(head, LV_PCT(100));
    k->count = ui_label(head, "", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_flex_grow(k->count, 1);
    k->pager = hbox(head);
    k->prev = ui_set_button(s, k->pager, LV_SYMBOL_LEFT, NULL);
    lv_obj_add_event_cb(k->prev, page_cb, LV_EVENT_CLICKED, k);
    ui_label(k->pager, "", VG_FONT_MD_LV, UI_C(TEXT));
    k->next = ui_set_button(s, k->pager, LV_SYMBOL_RIGHT, NULL);
    lv_obj_set_user_data(k->next, (void *)1);
    lv_obj_add_event_cb(k->next, page_cb, LV_EVENT_CLICKED, k);
    k->list = lv_obj_create(pane);
    ui_plain(k->list);
    ui_ring_room(k->list);
    lv_obj_set_size(k->list, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(k->list, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(k->list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(k->list, VG_SPACE_XS, 0);
    for (int r = 0; r < ROWS; ++r) k->row_ev[r] = -1;
    results_build(k);
    k->timer = lv_timer_create(thumbs_cb, POLL_MS, k);
    return k;
}

static void srch_close(void *st)
{
    srch_t *k = st;
    if (g_srch == k) g_srch = NULL;
    if (!k) return;
    if (k->timer) lv_timer_delete(k->timer);
    if (V.panel) ui_popup_close();
    if (AI() && AI()->pictures_drop) AI()->pictures_drop();
    memset(g_ev_thumb, 0, sizeof g_ev_thumb);
    free(k);
}

/* ======================================================================================= */
/* ---- Licence plates -------------------------------------------------------------------- */

/* What the plate search had, kept while vigild runs. */
static struct {
    int            init, range, searched, page, total, n;
    uint64_t       cams;
    char           text[24];
    ui_ai_plate_t  pl[FOUND_MAX];
} g_p;

typedef struct {
    ui_set_t      *s;
    int            chans[UI_REC_CAMS], n_chans;
    lv_obj_t      *ta, *cam_chip[UI_REC_CAMS + 1], *range_dd, *count, *list, *pager;
    int            row_pl[ROWS_MAX];
    lv_timer_t    *timer;
} plates_t;

/* Each row's pictures: the car (or the one picture) and its plate. */
static thumb_t g_pl_thumb[ROWS_MAX][2];

static void pl_build(plates_t *k);

static void pl_chips_sync(plates_t *k)
{
    uint64_t all = 0;
    for (int i = 0; i < k->n_chans; ++i) {
        all |= 1ull << k->chans[i];
        if (g_p.cams & (1ull << k->chans[i])) lv_obj_add_state(k->cam_chip[i + 1], LV_STATE_CHECKED);
        else lv_obj_remove_state(k->cam_chip[i + 1], LV_STATE_CHECKED);
    }
    if (!g_p.cams || (g_p.cams & all) == all) lv_obj_add_state(k->cam_chip[0], LV_STATE_CHECKED);
    else lv_obj_remove_state(k->cam_chip[0], LV_STATE_CHECKED);
}

static void pl_cam_cb(lv_event_t *e)
{
    plates_t *k = lv_event_get_user_data(e);
    lv_obj_t *b = lv_event_get_target(e);
    if (b == k->cam_chip[0]) {
        g_p.cams = 0;
    } else {
        for (int i = 0; i < k->n_chans; ++i)
            if (k->cam_chip[i + 1] == b) g_p.cams ^= 1ull << k->chans[i];
    }
    pl_chips_sync(k);
}

static void pl_search(plates_t *k)
{
    long long from, to;
    g_p.range = (int)lv_dropdown_get_selected(k->range_dd);
    snprintf(g_p.text, sizeof g_p.text, "%s", lv_textarea_get_text(k->ta));
    range_of(g_p.range, &from, &to);
    int n = AI()->plates(g_p.cams, g_p.text, from, to, g_p.pl, FOUND_MAX);
    g_p.searched = 1;
    g_p.total = n;
    g_p.n = n < 0 ? 0 : n < FOUND_MAX ? n : FOUND_MAX;
    g_p.page = 0;
    pl_build(k);
}

static void pl_search_cb(lv_event_t *e) { pl_search(lv_event_get_user_data(e)); }

static void pl_play_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    if (i < 0 || i >= g_p.n) return;
    if (!AI()->play) {
        ui_not_yet("Playback");
        return;
    }
    AI()->play(g_p.pl[i].cam - 1, g_p.pl[i].time - pre_s());
}

static void pl_backup_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    if (i < 0 || i >= g_p.n) return;
    const ui_ai_plate_t *p = &g_p.pl[i];
    unsigned long long from = (unsigned long long)(p->time - pre_s()) * 1000000ull;
    unsigned long long to = (unsigned long long)(p->time + 1 + post_s()) * 1000000ull;
    ui_vbackup_range(p->cam - 1, 0, from, to, "around the plate");
}

static void pl_page_cb(lv_event_t *e)
{
    plates_t *k = lv_event_get_user_data(e);
    int d = lv_obj_get_user_data(lv_event_get_target(e)) ? 1 : -1;
    int pages = (g_p.n + ROWS - 1) / ROWS;
    g_p.page += d;
    if (g_p.page < 0) g_p.page = 0;
    if (g_p.page >= pages) g_p.page = pages ? pages - 1 : 0;
    pl_build(k);
}

static void pl_view_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    if (i >= 0 && i < g_p.n && g_p.pl[i].img) view_open(g_p.pl[i].img, g_p.pl[i].cam, g_p.pl[i].time);
}

static void pl_build(plates_t *k)
{
    if (V.panel) ui_popup_close();
    if (AI()->pictures_drop) AI()->pictures_drop();
    lv_obj_clean(k->list);
    memset(g_pl_thumb, 0, sizeof g_pl_thumb);
    for (int r = 0; r < ROWS_MAX; ++r) k->row_pl[r] = -1;
    lv_obj_add_flag(k->pager, LV_OBJ_FLAG_HIDDEN);
    if (!g_p.searched) {
        lv_label_set_text(k->count, "Type a plate or part of it (or nothing for all), then Search.");
        return;
    }
    if (g_p.total < 0) {
        lv_label_set_text(k->count, "The plates cannot be read here.");
        return;
    }
    if (g_p.total > g_p.n) lv_label_set_text_fmt(k->count, "%d plates, the newest %d shown", g_p.total, g_p.n);
    else lv_label_set_text_fmt(k->count, "%d plate%s", g_p.total, g_p.total == 1 ? "" : "s");
    int pages = (g_p.n + ROWS - 1) / ROWS;
    if (g_p.page >= pages) g_p.page = pages ? pages - 1 : 0;
    if (pages > 1) {
        lv_obj_remove_flag(k->pager, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text_fmt(lv_obj_get_child(k->pager, 1), "%d / %d", g_p.page + 1, pages);
    }
    if (!g_p.n) {
        ui_label(k->list, g_p.text[0] ? "No such plate in that time." : "No plates in that time.", VG_FONT_MD_LV,
                 UI_C(TEXT2));
        return;
    }
    for (int r = 0; r < ROWS; ++r) {
        int i = g_p.page * ROWS + r;
        if (i >= g_p.n) break;
        k->row_pl[r] = i;
        const ui_ai_plate_t *p = &g_p.pl[i];
        lv_obj_t *row = lv_button_create(k->list);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, LV_PCT(100), THUMB_H + UI_PX(10));
        lv_obj_set_style_bg_color(row, UI_C(PANEL2), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(row, UI_C(HOVER), LV_STATE_HOVERED);
        lv_obj_set_style_radius(row, VG_RADIUS_SM, 0);
        lv_obj_set_style_pad_all(row, UI_PX(5), 0);
        lv_obj_set_style_pad_column(row, VG_SPACE_MD, 0);
        lv_obj_add_style(row, &ui_st_focus, LV_STATE_FOCUSED);
        lv_obj_set_layout(row, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_user_data(row, (void *)(intptr_t)i);
        lv_obj_add_event_cb(row, pl_play_cb, LV_EVENT_CLICKED, k);
        lv_group_add_obj(ui_set_group(k->s), row);
        /* The car and its plate, as the camera sent them, side by side;
         * else the picture taken as it was read; else the icon. */
        char key[72];
        int both = p->img && (p->img_pics & UI_AI_PIC_FULL) && (p->img_pics & UI_AI_PIC_TARGET);
        img_key(p->img, p->img_pics, both ? UI_AI_PIC_FULL : 0, key, sizeof key);
        if (!key[0]) snprintf(key, sizeof key, "%s", p->snapshot);
        thumb_make(&g_pl_thumb[r][0], row, THUMB_W, THUMB_H, key, &ui_icon_nav_plates, VG_COLOR_EV_VEHICLE);
        if (p->img && p->img_pics) thumb_clickable(&g_pl_thumb[r][0], k->s, pl_view_cb, i);
        if (both) {
            img_key(p->img, p->img_pics, UI_AI_PIC_TARGET, key, sizeof key);
            thumb_make(&g_pl_thumb[r][1], row, THUMB_W, THUMB_H, key, &ui_icon_nav_plates, VG_COLOR_EV_VEHICLE);
            thumb_clickable(&g_pl_thumb[r][1], k->s, pl_view_cb, i);
        }
        lv_obj_t *col = vbox(row);
        ui_inert(col);
        lv_obj_set_flex_grow(col, 1);
        lv_obj_set_style_pad_row(col, 2, 0);
        lv_obj_t *pl = ui_label(col, p->plate, VG_FONT_LG_LV, UI_C(TEXT));
        lv_obj_set_style_text_letter_space(pl, UI_PX(2), 0);
        char when[48], cam[48], line[200], extra[48] = "";
        when_text(p->time, when, sizeof when);
        ui_chan_ref(p->cam - 1, cam, sizeof cam);
        if (p->country[0]) snprintf(extra, sizeof extra, "   %s", p->country);
        if (p->conf >= 0)
            snprintf(extra + strlen(extra), sizeof extra - strlen(extra), "   %d %%", p->conf);
        snprintf(line, sizeof line, "%s   %s%s   %s", when, cam, extra, p->recorded ? "recorded" : "not recorded");
        ui_label(col, line, VG_FONT_SM_LV, UI_C(TEXT2));
        lv_obj_t *pb = ui_btn(row, LV_SYMBOL_PLAY, "Play");
        lv_obj_set_user_data(pb, (void *)(intptr_t)i);
        lv_obj_add_event_cb(pb, pl_play_cb, LV_EVENT_CLICKED, k);
        lv_group_add_obj(ui_set_group(k->s), pb);
        lv_obj_t *bb = ui_btn(row, LV_SYMBOL_DOWNLOAD, "Back up");
        lv_obj_set_user_data(bb, (void *)(intptr_t)i);
        lv_obj_add_event_cb(bb, pl_backup_cb, LV_EVENT_CLICKED, k);
        lv_group_add_obj(ui_set_group(k->s), bb);
        if (!p->recorded) lv_obj_add_state(bb, LV_STATE_DISABLED);
    }
}

static void pl_thumbs_cb(lv_timer_t *t)
{
    (void)t;
    for (int r = 0; r < ROWS; ++r)
        for (int j = 0; j < 2; ++j) thumb_poll(&g_pl_thumb[r][j]);
}

static void *plates_open(ui_set_t *s, lv_obj_t *pane)
{
    ui_set_hide_actions(s);
    if (!AI() || !AI()->plates) {
        ui_set_note(pane, "This vigild cannot search licence plates.", UI_C(TEXT2));
        return NULL;
    }
    plates_t *k = calloc(1, sizeof *k);
    if (!k) return NULL;
    k->s = s;
    if (!g_p.init) {
        g_p.init = 1;
        g_p.range = 1;                  /* today */
    }
    k->n_chans = cameras(k->chans, UI_REC_CAMS);
    lv_obj_t *f = filters(pane);
    lv_obj_t *r0 = hbox(f);
    lv_obj_set_width(r0, LV_PCT(100));
    lv_obj_t *l = ui_label(r0, "Plate", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_width(l, UI_PX(90));
    k->ta = ui_set_text(s, r0, g_p.text, 20, 220);
    lv_textarea_set_placeholder_text(k->ta, "A123BC");
    lv_obj_add_event_cb(k->ta, pl_search_cb, LV_EVENT_READY, k);
    ui_label(r0, "any part; Latin or Cyrillic letters; ? any one character", VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_t *r1 = wrap_row(f);
    l = ui_label(r1, "Cameras", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_width(l, UI_PX(90));
    k->cam_chip[0] = ui_set_button(s, r1, NULL, "All");
    chip_style(k->cam_chip[0]);
    lv_obj_add_event_cb(k->cam_chip[0], pl_cam_cb, LV_EVENT_CLICKED, k);
    for (int i = 0; i < k->n_chans; ++i) k->cam_chip[i + 1] = cam_chip(s, r1, k->chans[i], pl_cam_cb, k);
    lv_obj_t *r2 = hbox(f);
    l = ui_label(r2, "When", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_width(l, UI_PX(90));
    k->range_dd = ui_set_dropdown(s, r2, RANGES, g_p.range, 200);
    lv_obj_t *go = ui_set_button(s, r2, LV_SYMBOL_EYE_OPEN, "Search");
    ui_btn_accent(go);
    lv_obj_add_event_cb(go, pl_search_cb, LV_EVENT_CLICKED, k);
    pl_chips_sync(k);

    lv_obj_t *head = hbox(pane);
    lv_obj_set_width(head, LV_PCT(100));
    k->count = ui_label(head, "", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_flex_grow(k->count, 1);
    k->pager = hbox(head);
    lv_obj_t *prev = ui_set_button(s, k->pager, LV_SYMBOL_LEFT, NULL);
    lv_obj_add_event_cb(prev, pl_page_cb, LV_EVENT_CLICKED, k);
    ui_label(k->pager, "", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_t *next = ui_set_button(s, k->pager, LV_SYMBOL_RIGHT, NULL);
    lv_obj_set_user_data(next, (void *)1);
    lv_obj_add_event_cb(next, pl_page_cb, LV_EVENT_CLICKED, k);
    k->list = lv_obj_create(pane);
    ui_plain(k->list);
    ui_ring_room(k->list);
    lv_obj_set_size(k->list, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(k->list, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(k->list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(k->list, VG_SPACE_XS, 0);
    pl_build(k);
    k->timer = lv_timer_create(pl_thumbs_cb, POLL_MS, k);
    return k;
}

static void plates_close(void *st)
{
    plates_t *k = st;
    if (!k) return;
    if (k->timer) lv_timer_delete(k->timer);
    if (V.panel) ui_popup_close();
    if (AI() && AI()->pictures_drop) AI()->pictures_drop();
    memset(g_pl_thumb, 0, sizeof g_pl_thumb);
    free(k);
}

/* ======================================================================================= */
/* ---- Statistics ------------------------------------------------------------------------ */

/* The chart's series: the kinds folded into five. */
static const struct {
    const char *name;
    uint32_t    color;
    unsigned    types;
} SERIES[] = {
    { "Motion", VG_COLOR_EV_MOTION, 1u << 1 },
    { "People", VG_COLOR_EV_HUMAN, 1u << 2 | 1u << 3 },
    { "Vehicles", VG_COLOR_EV_VEHICLE, 1u << 4 },
    { "Lines and fields", VG_COLOR_EV_LINE, 1u << 5 | 1u << 6 },
    { "Other", VG_COLOR_EV_OTHER, 1u << 7 | 1u << 8 | 1u << 9 | 1u << 10 },
};
#define N_SERIES (int)(sizeof SERIES / sizeof SERIES[0])

static const char *const STAT_RANGES = "Today, by hour\nLast 24 hours, by hour\nLast 7 days\nLast 30 days";

typedef struct {
    ui_set_t      *s;
    int            chans[UI_REC_CAMS], n_chans;
    lv_obj_t      *range_dd, *cam_dd, *tiles, *chart, *axis, *table, *note;
    ui_ai_stats_t *st;
    int            ok;
    int            chart_w, chart_h;
} stats_t;

static int g_stat_range = 2, g_stat_cam;      /* last 7 days; every camera */

static unsigned series_sum(const unsigned *counts, unsigned types)
{
    unsigned n = 0;
    for (int t = 0; t < UI_BAK_EV_TYPES; ++t)
        if (types & (1u << t)) n += counts[t];
    return n;
}

static void chart_draw_cb(lv_event_t *e)
{
    stats_t *k = lv_event_get_user_data(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    if (!k->ok || !k->st->n_buckets) return;
    lv_area_t c;
    lv_obj_get_coords(k->chart, &c);
    int n = k->st->n_buckets;
    unsigned max = 1;
    for (int b = 0; b < n; ++b) {
        unsigned s = 0;
        for (int i = 0; i < N_SERIES; ++i) s += series_sum(k->st->by_bucket[b], SERIES[i].types);
        if (s > max) max = s;
    }
    int top = c.y1 + UI_PX(20), bottom = c.y2 - 1, h = bottom - top;
    int slot = lv_area_get_width(&c) / n, bw = slot * 7 / 10 > 2 ? slot * 7 / 10 : 2;
    lv_color_t grid = lv_color_hex(VG_COLOR_LINE);
    for (int g = 0; g <= 4; ++g) {
        int y = bottom - h * g / 4;
        draw_line(layer, (lv_point_t){ c.x1, y }, (lv_point_t){ c.x2, y }, grid, 1, LV_OPA_COVER);
    }
    char t[32];
    snprintf(t, sizeof t, "%u", max);
    draw_text(layer, (lv_point_t){ c.x1 + UI_PX(2), c.y1 }, t, lv_color_hex(VG_COLOR_TEXT2));
    for (int b = 0; b < n; ++b) {
        int x = c.x1 + b * slot + (slot - bw) / 2, y = bottom;
        for (int i = 0; i < N_SERIES; ++i) {
            unsigned v = series_sum(k->st->by_bucket[b], SERIES[i].types);
            if (!v) continue;
            int hh = (int)((long)v * h / max);
            if (hh < 1) hh = 1;
            lv_draw_rect_dsc_t r;
            lv_draw_rect_dsc_init(&r);
            r.bg_color = lv_color_hex(SERIES[i].color);
            lv_area_t a = { x, y - hh + 1, x + bw - 1, y };
            lv_draw_rect(layer, &r, &a);
            y -= hh;
        }
    }
}

static lv_obj_t *tile(lv_obj_t *parent, const char *label, unsigned v, uint32_t color)
{
    lv_obj_t *t = lv_obj_create(parent);
    lv_obj_add_style(t, &ui_st_panel, 0);
    lv_obj_set_size(t, UI_PX(200), UI_PX(72));
    lv_obj_set_style_pad_all(t, VG_SPACE_SM, 0);
    lv_obj_remove_flag(t, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *n = ui_label(t, "", VG_FONT_XL_LV, lv_color_hex(color));
    lv_label_set_text_fmt(n, "%u", v);
    ui_tnum(n);
    lv_obj_t *l = ui_label(t, label, VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_align(l, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    return t;
}

static void stats_build(stats_t *k)
{
    g_stat_range = (int)lv_dropdown_get_selected(k->range_dd);
    g_stat_cam = ui_chan_pick_get(k->cam_dd);
    time_t now = now_s();
    long long day = midnight(now), from, to = (long long)now + 1;
    int bucket = 3600;
    switch (g_stat_range) {
    case 0: from = day; to = day + 86400; break;
    case 1: from = now - 23 * 3600; break;
    case 2: from = day - 6 * 86400LL; to = day + 86400; bucket = 86400; break;
    default: from = day - 29 * 86400LL; to = day + 86400; bucket = 86400; break;
    }
    uint64_t cams = g_stat_cam > 0 && g_stat_cam <= k->n_chans ? 1ull << k->chans[g_stat_cam - 1] : 0;
    k->ok = AI()->stats && AI()->stats(cams, from, to, bucket, k->st) == 0;
    lv_obj_clean(k->tiles);
    lv_obj_clean(k->axis);
    lv_obj_clean(k->table);
    if (!k->ok) {
        lv_label_set_text(k->note, "The events cannot be counted here.");
        lv_obj_invalidate(k->chart);
        return;
    }
    const ui_ai_stats_t *st = k->st;
    lv_label_set_text(k->note, "");
    tile(k->tiles, "Events", st->events, VG_COLOR_TEXT);
    tile(k->tiles, "People", st->total[2] + st->total[3], VG_COLOR_EV_HUMAN);
    tile(k->tiles, "Vehicles", st->total[4], VG_COLOR_EV_VEHICLE);
    tile(k->tiles, "Motion", st->total[1], VG_COLOR_EV_MOTION);
    /* Under the bars: hours every third, days every one (every fifth past 10). */
    int n = st->n_buckets, every = st->bucket_s == 3600 ? 3 : n > 10 ? 5 : 1;
    int slot = n ? k->chart_w / n : k->chart_w;
    for (int b = 0; b < n; b += every) {
        time_t t = (time_t)st->start[b];
        struct tm tm;
        localtime_r(&t, &tm);
        char s[16];
        if (st->bucket_s == 3600) snprintf(s, sizeof s, "%02d", tm.tm_hour);
        else snprintf(s, sizeof s, "%d.%02d", tm.tm_mday, tm.tm_mon + 1);
        lv_obj_t *l = ui_label(k->axis, s, VG_FONT_SM_LV, UI_C(TEXT2));
        lv_obj_set_pos(l, b * slot, 0);
    }
    lv_obj_invalidate(k->chart);
    /* Per camera. */
    lv_obj_t *hr = hbox(k->table);
    static const char *const COLS[] = { "Camera", "Motion", "People", "Vehicles", "Lines and fields", "Other", "All" };
    /* At 100 %; as wide as the chart is, in the same proportion. */
    static const int W100[] = { 220, 90, 90, 90, 140, 80, 80 };
    int W[7];
    for (int c = 0; c < 7; ++c) {
        W[c] = W100[c] * k->chart_w / CHART_W100;
        lv_obj_t *l = ui_label(hr, COLS[c], VG_FONT_SM_LV, UI_C(TEXT2));
        lv_obj_set_width(l, W[c]);
    }
    int rows = 0;
    for (int cam = 1; cam <= UI_AI_CAMS; ++cam) {
        unsigned all = 0;
        for (int t = 1; t < UI_BAK_EV_TYPES; ++t) all += st->by_cam[cam][t];
        if (!all) continue;
        lv_obj_t *r = hbox(k->table);
        char t[48];
        ui_chan_ref(cam - 1, t, sizeof t);
        lv_obj_t *l = ui_label(r, t, VG_FONT_MD_LV, UI_C(TEXT));
        lv_obj_set_width(l, W[0]);
        for (int i = 0; i < N_SERIES; ++i) {
            l = ui_label(r, "", VG_FONT_MD_LV, UI_C(TEXT));
            lv_label_set_text_fmt(l, "%u", series_sum(st->by_cam[cam], SERIES[i].types));
            lv_obj_set_width(l, W[i + 1]);
        }
        l = ui_label(r, "", VG_FONT_MD_LV, UI_C(TEXT));
        lv_label_set_text_fmt(l, "%u", all);
        ++rows;
    }
    if (!rows) ui_label(k->table, "No events in that time.", VG_FONT_MD_LV, UI_C(TEXT2));
}

static void stats_cb(lv_event_t *e) { stats_build(lv_event_get_user_data(e)); }

static void *stats_open(ui_set_t *s, lv_obj_t *pane)
{
    ui_set_hide_actions(s);
    if (!AI() || !AI()->stats) {
        ui_set_note(pane, "This vigild cannot count events.", UI_C(TEXT2));
        return NULL;
    }
    stats_t *k = calloc(1, sizeof *k);
    if (!k || !(k->st = malloc(sizeof *k->st))) {
        free(k);
        return NULL;
    }
    k->s = s;
    k->n_chans = cameras(k->chans, UI_REC_CAMS);
    lv_obj_t *top = hbox(pane);
    k->range_dd = ui_set_dropdown(s, top, STAT_RANGES, g_stat_range, 240);
    ui_label(top, "  Camera", VG_FONT_MD_LV, UI_C(TEXT));
    if (g_stat_cam > k->n_chans || (g_stat_cam > 0 && ui_chan_lacks(k->chans[g_stat_cam - 1], UI_CAP_ANALYTICS, NULL, 0)))
        g_stat_cam = 0;
    k->cam_dd = ui_chan_pick(top, ui_set_group(s), "All", k->chans, k->n_chans, g_stat_cam);
    ui_chan_pick_need(k->cam_dd, 1, k->chans, k->n_chans, UI_CAP_ANALYTICS);
    lv_obj_add_event_cb(k->range_dd, stats_cb, LV_EVENT_VALUE_CHANGED, k);
    lv_obj_add_event_cb(k->cam_dd, stats_cb, LV_EVENT_VALUE_CHANGED, k);
    lv_obj_t *rf = ui_set_button(s, top, LV_SYMBOL_REFRESH, "Refresh");
    lv_obj_add_event_cb(rf, stats_cb, LV_EVENT_CLICKED, k);
    k->tiles = hbox(pane);
    lv_obj_set_style_pad_column(k->tiles, VG_SPACE_MD, 0);
    lv_obj_t *legend = hbox(pane);
    for (int i = 0; i < N_SERIES; ++i) {
        lv_obj_t *sq = lv_obj_create(legend);
        ui_plain(sq);
        lv_obj_set_size(sq, UI_PX(12), UI_PX(12));
        lv_obj_set_style_bg_color(sq, lv_color_hex(SERIES[i].color), 0);
        lv_obj_set_style_bg_opa(sq, LV_OPA_COVER, 0);
        lv_obj_t *l = ui_label(legend, SERIES[i].name, VG_FONT_SM_LV, UI_C(TEXT2));
        lv_obj_set_style_pad_right(l, VG_SPACE_MD, 0);
    }
    int sw = lv_display_get_horizontal_resolution(NULL), sh = lv_display_get_vertical_resolution(NULL);
    k->chart_w = sw - NAV_W - 2 * VG_SPACE_XL - CHART_ROOM;
    k->chart_h = sh - CHART_REST;
    k->chart = lv_obj_create(pane);
    ui_plain(k->chart);
    lv_obj_set_size(k->chart, k->chart_w, k->chart_h);
    lv_obj_add_event_cb(k->chart, chart_draw_cb, LV_EVENT_DRAW_POST, k);
    k->axis = lv_obj_create(pane);
    ui_plain(k->axis);
    lv_obj_set_size(k->axis, k->chart_w + UI_PX(40), UI_PX(20));
    lv_obj_set_style_pad_top(k->axis, 0, 0);
    k->note = ui_label(pane, "", VG_FONT_SM_LV, UI_C(TEXT2));
    k->table = vbox(pane);
    lv_obj_set_style_pad_row(k->table, UI_PX(4), 0);
    stats_build(k);
    return k;
}

static void stats_close(void *st)
{
    stats_t *k = st;
    if (!k) return;
    free(k->st);
    free(k);
}

/* ======================================================================================= */

static ui_set_item_t g_items[4];

void ui_ai_open(int first)
{
    if (!AI()) {
        ui_not_yet("AI detection");
        return;
    }
    const ui_set_item_t items[] = {
        { "Detection", &ui_icon_nav_cam_events, det_open, det_dirty, det_save, det_cancel, det_close },
        { "Event search", &ui_icon_nav_search, srch_open, NULL, NULL, NULL, srch_close },
        { "Licence plates", &ui_icon_nav_plates, plates_open, NULL, NULL, NULL, plates_close },
        { "Statistics", &ui_icon_nav_quota, stats_open, NULL, NULL, NULL, stats_close },
    };
    memcpy(g_items, items, sizeof items);
    ui_settings_open("AI", g_items, 4, first);
}
