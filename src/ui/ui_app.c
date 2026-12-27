/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_app.c — the screen stack, the model's snapshots as subjects, popups,
 * toasts and questions (see ui_app.h). */
#define _POSIX_C_SOURCE 200809L
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hal_ui.h"
#include "ui_app.h"
#include "ui_i18n.h"
#include "ui_play.h"
#include "ui_theme.h"
#include "src/draw/lv_draw_mask_private.h"
#include "src/misc/lv_area_private.h"

#define REFRESH_MS  250
#define STACK_MAX   8

static const ui_model_t *g_model;
static lv_obj_t         *g_live;
static ui_page_t        *g_stack[STACK_MAX];
static int               g_depth;
static lv_indev_t       *g_pointer, *g_keypad;
static int               g_kbd_used;    /* a key since the last keyboard came */

static ui_chan_t    g_status[UI_MAX_CHANNELS];
static lv_subject_t g_subj_ch[UI_MAX_CHANNELS];
lv_subject_t        ui_subj_config;
lv_subject_t        ui_subj_clock;
lv_subject_t        ui_subj_nav_pinned;
static char         g_clock[48], g_clock_prev[48];

static lv_obj_t   *g_popup;         /* the full-screen catcher; the panel is its child */
static lv_group_t *g_popup_group;
static lv_obj_t   *g_popup_panel, *g_sub, *g_sub_item;
static int         g_help;          /* the popup is the help */
#define SUB_OPENERS 4
static struct {
    lv_obj_t *item;
    void    (*open)(lv_obj_t *item);
} g_opener[SUB_OPENERS];            /* the popup's items with a submenu */
static int         g_n_openers;
static lv_timer_t *g_hover_timer;   /* paused, or acting for g_hover_item */
static lv_obj_t   *g_hover_item;
static lv_obj_t   *g_toast;
static lv_timer_t *g_toast_timer;

const ui_model_t *ui_model(void) { return g_model; }
lv_subject_t *ui_subject_channel(int ch) { return &g_subj_ch[ch]; }
const ui_chan_t *ui_channel(int ch) { return &g_status[ch]; }
static void hover_cb(lv_event_t *e);
static void scale_sync(void);
static void scale_read(void);

/* A widget being disabled makes LVGL reset the pointer, which then forgets
 * what it hovers: that one is never told the pointer left, and stays lit.
 * Told here, once the pointer is over something else. */
static lv_obj_t *g_hovered;
static void hover_left_cb(lv_event_t *ev)
{
    lv_obj_t *now = lv_event_get_param(ev), *was = g_hovered;
    if (now == was) return;
    g_hovered = now;
    if (was && lv_obj_is_valid(was) && lv_obj_has_state(was, LV_STATE_HOVERED))
        lv_obj_send_event(was, LV_EVENT_HOVER_LEAVE, lv_event_get_target(ev));
}

void ui_app_set_pointer(lv_indev_t *indev)
{
    if (indev == g_pointer) return;
    g_pointer = indev;
    /* On the indev, not on each item: every pointer (a USB mouse, the zero
     * channel's) reaches LVGL through it. */
    if (!indev) return;
    lv_indev_add_event_cb(indev, hover_cb, LV_EVENT_HOVER_OVER, NULL);
    lv_indev_add_event_cb(indev, hover_left_cb, LV_EVENT_HOVER_OVER, NULL);
    lv_indev_add_event_cb(indev, hover_left_cb, LV_EVENT_PRESSED, NULL);
}
int ui_keyboard_in_use(void) { return g_kbd_used; }

/* Over the live view, a panel's rounded corners would blend with the
 * tiles' key colour (a fringe on the video): square there. */
static void over_video(lv_obj_t *o)
{
    if (!ui_page_top()) lv_obj_set_style_radius(o, 0, 0);
}

/* ---- focus ------------------------------------------------------------------------ */

static lv_group_t *focus_group(void)
{
    if (g_popup) return g_popup_group;
    ui_page_t *p = ui_page_top();
    return p ? p->group : ui_ptz_is_open() ? ui_ptz_group() : ui_live_group();
}

/* The keypad works on the topmost thing: a popup, the page, the live view. */
static void focus_sync(void)
{
    if (g_keypad) lv_indev_set_group(g_keypad, focus_group());
}

void ui_app_set_keypad(lv_indev_t *indev)
{
    g_keypad = indev;
    focus_sync();
}

/* A press with the pointer on an item: it becomes the keyboard's item,
 * so Enter after a click means what was clicked and only one thing has
 * the ring. */
static void item_pressed_cb(lv_event_t *e)
{
    lv_indev_t *in = lv_indev_active();
    if (!in || lv_indev_get_type(in) != LV_INDEV_TYPE_POINTER) return;
    lv_obj_t *item = lv_event_get_current_target(e);
    lv_obj_t *cont = lv_obj_get_parent(item);
    if (cont && lv_obj_has_flag(item, LV_OBJ_FLAG_CLICKABLE)) ui_gridnav_focus(cont, item);
}

static void item_hook(lv_obj_t *item)
{
    /* LVGL marks a clicked object outside a group focused by itself; the
     * gridnav's item must move there, or two would have the ring. */
    lv_obj_add_event_cb(item, item_pressed_cb, LV_EVENT_PRESSED, NULL);
}

static void child_created_cb(lv_event_t *e)
{
    lv_obj_t *child = lv_event_get_target(e);
    if (lv_obj_get_parent(child) == lv_event_get_current_target(e)) item_hook(child);
}

void ui_gridnav(lv_obj_t *o, lv_gridnav_ctrl_t ctrl)
{
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) item_hook(lv_obj_get_child(o, (int32_t)i));
    lv_obj_add_event_cb(o, child_created_cb, LV_EVENT_CHILD_CREATED, NULL);
    /* Last: on LV_EVENT_DELETE gridnav removes its own callback while
     * LVGL 9.2 walks the list, which skips the next callback and runs the
     * last one twice; nothing after it may handle DELETE (an observer's
     * unsubscribe would be run twice). */
    lv_gridnav_add(o, ctrl);
    lv_obj_add_flag(o, UI_FLAG_ARROWS);
}

void ui_gridnav_focus(lv_obj_t *cont, lv_obj_t *item)
{
    if (!lv_obj_has_flag(cont, UI_FLAG_ARROWS)) return;    /* not (yet) a gridnav container */
    lv_gridnav_set_focused(cont, item, LV_ANIM_OFF);
    if (!lv_obj_has_state(cont, LV_STATE_FOCUSED)) lv_obj_remove_state(item, LV_STATE_FOCUSED | LV_STATE_FOCUS_KEY);
}

void ui_inert(lv_obj_t *o)
{
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICK_FOCUSABLE);
}

#define WHEEL_PX UI_PX(72)          /* a notch: two table rows */

void ui_app_wheel(int steps)
{
    if (ui_fwup_blocking()) return;
    lv_point_t p;
    if (!steps || !ui_pointer(&p)) return;
    if (!g_popup && !ui_page_top() && ui_ptz_wheel(steps)) return;
    if (!g_popup && ui_play_wheel(steps)) return;
    if (!g_popup && !ui_page_top() && ui_live_wheel(steps)) return;
    /* A popup on the top layer covers the screen: only it scrolls. */
    lv_obj_t *o = lv_indev_search_obj(lv_layer_top(), &p);
    if (!o || o == lv_layer_top()) o = lv_indev_search_obj(lv_screen_active(), &p);
    for (; o; o = lv_obj_get_parent(o)) {
        if (!lv_obj_has_flag(o, LV_OBJ_FLAG_SCROLLABLE) || !(lv_obj_get_scroll_dir(o) & LV_DIR_VER)) continue;
        if ((steps > 0 ? lv_obj_get_scroll_top(o) : lv_obj_get_scroll_bottom(o)) <= 0) continue;
        lv_obj_scroll_by_bounded(o, 0, steps * WHEEL_PX, LV_ANIM_OFF);
        return;
    }
}

int ui_pointer(lv_point_t *p)
{
    if (!g_pointer) return 0;
    lv_indev_get_point(g_pointer, p);
    return 1;
}

void ui_chan_title(int ch, char *buf, size_t cap)
{
    if (ch >= 0 && ch < UI_MAX_CHANNELS && g_status[ch].name[0])
        snprintf(buf, cap, "%s", g_status[ch].name);
    else
        snprintf(buf, cap, "CAM %d", ch + 1);
}

void ui_chan_ref(int ch, char *buf, size_t cap) { snprintf(buf, cap, "CAM%d", ch + 1); }

static int chan_is_analog(int ch) { return g_model && g_model->chan_analog && ch >= 0 && g_model->chan_analog(ch); }

void ui_chan_num(int ch, char *buf, size_t cap)
{
    int analog = chan_is_analog(ch), no = 1;
    for (int i = 0; i < ch; ++i) no += chan_is_analog(i) == analog;
    snprintf(buf, cap, "%c%02d", analog ? 'A' : 'D', no);
}

void ui_chan_label(int ch, char *buf, size_t cap)
{
    const char *name = ch >= 0 && ch < UI_MAX_CHANNELS ? g_status[ch].name : "";
    char num[16];
    ui_chan_num(ch, num, sizeof num);
    snprintf(buf, cap, "%s%s%s", num, name[0] ? "-" : "", name);
}

lv_obj_t *ui_chan_btn(lv_obj_t *parent, int ch)
{
    char num[12];
    snprintf(num, sizeof num, "%d", ch + 1);
    lv_obj_t *b = ui_btn(parent, NULL, num);
    /* One size for "1" and "64": a square as high as a button. */
    lv_obj_set_size(b, VG_SIZE_BUTTON, VG_SIZE_BUTTON);
    lv_obj_set_style_min_height(b, 0, 0);
    lv_obj_set_style_pad_all(b, 0, 0);
    /* lit while chosen, under the pointer too (the hover's colour would win) */
    lv_obj_set_style_bg_color(b, UI_C(ACCENT), LV_STATE_CHECKED | LV_STATE_HOVERED);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_STATE_CHECKED | LV_STATE_HOVERED);
    return b;
}

void ui_chan_btn_unset(lv_obj_t *b)
{
    lv_obj_set_style_bg_opa(b, LV_OPA_TRANSP, 0);
    lv_obj_set_style_text_color(b, UI_C(TEXT2), 0);
    lv_obj_set_style_text_opa(b, LV_OPA_60, 0);
    /* the button's own colours back while chosen or under the pointer */
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_STATE_CHECKED);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_STATE_HOVERED);
    lv_obj_set_style_text_color(b, UI_C(TEXT), LV_STATE_CHECKED);
    lv_obj_set_style_text_opa(b, LV_OPA_70, LV_STATE_CHECKED);     /* still told apart while lit */
}

/* ---- a tip under a control; channels that cannot be chosen ------------------------------- */

static lv_obj_t *g_tip, *g_tip_anchor;

void ui_tip_hide(void)
{
    if (g_tip) lv_obj_delete(g_tip);
    g_tip = g_tip_anchor = NULL;
}

void ui_tip_show(lv_obj_t *anchor, const char *text)
{
    if (!g_tip) {
        g_tip = lv_label_create(lv_layer_top());
        lv_obj_set_style_bg_color(g_tip, UI_C(PANEL), 0);
        lv_obj_set_style_bg_opa(g_tip, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(g_tip, UI_C(LINE), 0);
        lv_obj_set_style_border_width(g_tip, 1, 0);
        lv_obj_set_style_radius(g_tip, VG_RADIUS_SM, 0);
        lv_obj_set_style_pad_hor(g_tip, VG_SPACE_SM, 0);
        lv_obj_set_style_pad_ver(g_tip, VG_SPACE_XS, 0);
        lv_obj_set_style_text_font(g_tip, VG_FONT_SM_LV, 0);
        lv_obj_set_style_text_color(g_tip, UI_C(TEXT), 0);
        lv_obj_remove_flag(g_tip, LV_OBJ_FLAG_CLICKABLE);
    }
    g_tip_anchor = anchor;
    lv_label_set_text(g_tip, text);
    lv_obj_update_layout(g_tip);
    lv_area_t a;
    lv_obj_get_coords(anchor, &a);
    int32_t sw = lv_display_get_horizontal_resolution(NULL), sh = lv_display_get_vertical_resolution(NULL);
    int32_t w = lv_obj_get_width(g_tip), h = lv_obj_get_height(g_tip);
    int32_t x = a.x1, y = a.y2 + VG_SPACE_XS;
    if (x + w > sw) x = sw - w;
    if (x < 0) x = 0;
    if (y + h > sh) y = a.y1 - VG_SPACE_XS - h;     /* above it, at the bottom of the screen */
    lv_obj_set_pos(g_tip, x, y);
}

/* ---- the whole text of a label cut short ------------------------------------------------ */

/* Any label cut with "..." (LV_LABEL_LONG_DOT) shows its whole text in a
 * tip while the pointer rests on it, on every page: a table's column,
 * a device's model, a channel's name. Labels take no pointer events (not
 * clickable: the row under them does), so a timer looks at what is
 * under the pointer itself. */
#define CUT_TIP_MS 200

static lv_obj_t *g_cut_under, *g_cut_shown;

/* The deepest object at `p` in `o` that is not hidden, clickable or not. */
static lv_obj_t *under(lv_obj_t *o, const lv_point_t *p)
{
    if (!o || o == g_tip || lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return NULL;
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    if (p->x < a.x1 || p->x > a.x2 || p->y < a.y1 || p->y > a.y2) return NULL;
    for (int i = (int)lv_obj_get_child_count(o) - 1; i >= 0; --i) {
        lv_obj_t *c = under(lv_obj_get_child(o, i), p);
        if (c) return c;
    }
    return o;
}

/* The whole text of `l` into `out` when the label shows less of it; 0
 * when it shows all. LVGL writes the dots into the label's own text and
 * puts it back when the long mode changes: read it there. */
static int cut_text(lv_obj_t *l, char *out, size_t cap)
{
    if (lv_label_get_long_mode(l) != LV_LABEL_LONG_DOT) return 0;
    lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
    snprintf(out, cap, "%s", lv_label_get_text(l));
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    return out[0] && strcmp(out, lv_label_get_text(l)) != 0;
}

static void cut_tip_cb(lv_timer_t *t)
{
    (void)t;
    lv_indev_t *in = NULL;
    while ((in = lv_indev_get_next(in)) && lv_indev_get_type(in) != LV_INDEV_TYPE_POINTER) {}
    lv_obj_t *l = NULL;
    if (in) {
        lv_point_t p;
        lv_indev_get_point(in, &p);
        /* The top layer first: a popup or a menu covers the page. */
        lv_obj_t *o = under(lv_layer_top(), &p);
        if (o == lv_layer_top()) o = NULL;
        if (!o) o = under(lv_screen_active(), &p);
        if (o && lv_obj_check_type(o, &lv_label_class)) l = o;
    }
    if (l != g_cut_under) {                     /* moved: wait for it to rest */
        g_cut_under = l;
        if (g_cut_shown && g_tip_anchor == g_cut_shown) ui_tip_hide();
        g_cut_shown = NULL;
        return;
    }
    if (!l || l == g_cut_shown) return;
    /* Looked at once while it rests there, cut or not (changing its
     * long mode redraws it). */
    char text[512];
    g_cut_shown = l;
    if (cut_text(l, text, sizeof text)) ui_tip_show(l, text);
}

typedef struct {
    char why[96];
} refuse_t;

static void refuse_ev_cb(lv_event_t *e)
{
    lv_obj_t *b = lv_event_get_current_target(e);
    refuse_t *r = lv_event_get_user_data(e);
    switch (lv_event_get_code(e)) {
    case LV_EVENT_HOVER_OVER:
    case LV_EVENT_FOCUSED:
    case LV_EVENT_CLICKED: ui_tip_show(b, r->why); break;
    case LV_EVENT_HOVER_LEAVE:
    case LV_EVENT_DEFOCUSED:
        if (g_tip_anchor == b) ui_tip_hide();
        break;
    case LV_EVENT_DELETE:
        if (g_tip_anchor == b) ui_tip_hide();
        free(r);
        break;
    default: break;
    }
}

void ui_chan_btn_refuse(lv_obj_t *b, const char *why)
{
    if (ui_chan_btn_refused(b)) return;
    refuse_t *r = calloc(1, sizeof *r);
    if (!r) return;
    snprintf(r->why, sizeof r->why, "%s", why);
    lv_obj_set_style_bg_opa(b, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_TRANSP, LV_STATE_HOVERED);
    lv_obj_set_style_border_color(b, UI_C(LINE), 0);
    lv_obj_set_style_border_width(b, 1, 0);
    lv_obj_set_style_text_color(b, UI_C(TEXT2), 0);
    lv_obj_set_style_text_color(b, UI_C(TEXT2), LV_STATE_HOVERED);
    lv_obj_set_style_text_opa(b, LV_OPA_50, 0);
    /* Struck through: told apart from a channel without a camera yet,
     * which is hollow too but can be chosen. */
    lv_obj_set_style_text_decor(b, LV_TEXT_DECOR_STRIKETHROUGH, 0);
    lv_obj_add_event_cb(b, refuse_ev_cb, LV_EVENT_ALL, r);
}

int ui_chan_btn_refused(lv_obj_t *b)
{
    uint32_t n = lv_obj_get_event_count(b);
    for (uint32_t i = 0; i < n; ++i) {
        lv_event_dsc_t *d = lv_obj_get_event_dsc(b, i);
        if (d && lv_event_dsc_get_cb(d) == refuse_ev_cb) return 1;
    }
    return 0;
}

int ui_chan_lacks(int ch, unsigned need, char *why, size_t cap)
{
    const ui_model_t *m = ui_model();
    if (!need || !m->chan_caps) return 0;
    unsigned lack = need & ~m->chan_caps(ch);
    if (!lack) return 0;
    const char *what = lack & UI_CAP_ANALYTICS  ? _("no camera analytics")
                       : lack & UI_CAP_CAMSET   ? _("no camera settings")
                       : lack & UI_CAP_PTZ      ? _("no PTZ")
                       : lack & UI_CAP_TALK     ? _("no talk")
                       : lack & UI_CAP_COAX     ? _("no UTC control")
                       : lack & UI_CAP_PICTURE  ? _("no color adjustments")
                                                : _("no camera events");
    int analog = m->chan_analog && m->chan_analog(ch);
    if (why && cap) snprintf(why, cap, "CAM%d: %s, %s", ch + 1, analog ? _("analog input") : _("this channel"), what);
    return 1;
}

/* ui_chan_pick's row: the chosen one's index in its user data. */
static void pick_show(lv_obj_t *row, int sel)
{
    lv_obj_set_user_data(row, (void *)(intptr_t)sel);
    for (uint32_t i = 0; i < lv_obj_get_child_count(row); ++i) {
        lv_obj_t *b = lv_obj_get_child(row, (int32_t)i);
        if ((int)i == sel) lv_obj_add_state(b, LV_STATE_CHECKED);
        else lv_obj_remove_state(b, LV_STATE_CHECKED);
    }
}

static void pick_cb(lv_event_t *e)
{
    lv_obj_t *b = lv_event_get_current_target(e), *row = lv_obj_get_parent(b);
    int sel = (int)lv_obj_get_index(b);
    if (ui_chan_btn_refused(b)) {
        pick_show(row, ui_chan_pick_get(row));  /* the choice stays where it was */
        return;
    }
    if (sel == ui_chan_pick_get(row)) {
        pick_show(row, sel);                    /* a click on the chosen one leaves it chosen */
        return;
    }
    pick_show(row, sel);
    lv_obj_send_event(row, LV_EVENT_VALUE_CHANGED, NULL);
}

/* The row of squares both pickers are. */
static lv_obj_t *pick_row(lv_obj_t *parent)
{
    lv_obj_t *row = lv_obj_create(parent);
    ui_plain(row);
    ui_ring_room(row);
    lv_obj_set_size(row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_layout(row, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, VG_SPACE_XS, 0);
    lv_obj_set_style_pad_row(row, VG_SPACE_XS, 0);
    return row;
}

lv_obj_t *ui_chan_pick(lv_obj_t *parent, lv_group_t *grp, const char *first, const int *chans, int n, int sel)
{
    lv_obj_t *row = pick_row(parent);
    if (first) {
        lv_obj_t *b = ui_btn(row, NULL, first);
        lv_obj_add_event_cb(b, pick_cb, LV_EVENT_CLICKED, NULL);
    }
    for (int i = 0; i < n; ++i) lv_obj_add_event_cb(ui_chan_btn(row, chans[i]), pick_cb, LV_EVENT_CLICKED, NULL);
    pick_show(row, sel >= 0 && sel < (int)lv_obj_get_child_count(row) ? sel : 0);
    ui_gridnav(row, LV_GRIDNAV_CTRL_ROLLOVER);
    if (grp) lv_group_add_obj(grp, row);
    return row;
}

int ui_chan_pick_get(lv_obj_t *row) { return (int)(intptr_t)lv_obj_get_user_data(row); }

void ui_chan_pick_add_last(lv_obj_t *row, const char *text)
{
    lv_obj_t *b = ui_btn(row, NULL, text);
    lv_obj_add_event_cb(b, pick_cb, LV_EVENT_CLICKED, NULL);
    pick_show(row, ui_chan_pick_get(row));
}

void ui_chan_pick_need(lv_obj_t *row, int has_first, const int *chans, int n, unsigned need)
{
    char why[96];
    int first_ok = -1;
    for (int i = 0; i < n; ++i) {
        lv_obj_t *b = lv_obj_get_child(row, i + (has_first ? 1 : 0));
        if (!b) break;
        if (ui_chan_lacks(chans[i], need, why, sizeof why)) ui_chan_btn_refuse(b, why);
        else if (first_ok < 0) first_ok = i + (has_first ? 1 : 0);
    }
    lv_obj_t *cur = lv_obj_get_child(row, ui_chan_pick_get(row));
    if (cur && ui_chan_btn_refused(cur) && first_ok >= 0) pick_show(row, first_ok);
}

void ui_chan_pick_set(lv_obj_t *row, int sel)
{
    if (sel >= 0 && sel < (int)lv_obj_get_child_count(row)) pick_show(row, sel);
}

int ui_chan_pick_fit(lv_obj_t *row)
{
    lv_obj_t *line = lv_obj_get_parent(row);
    lv_obj_update_layout(row);
    int w = lv_obj_get_width(row), h = lv_obj_get_height(row);
    /* a line as wide as what is in it: the room is what holds the line */
    int own = lv_obj_get_style_width(line, LV_PART_MAIN) == LV_SIZE_CONTENT;
    int room = own ? lv_obj_get_content_width(lv_obj_get_parent(line)) - (lv_obj_get_width(line) - lv_obj_get_content_width(line))
                   : lv_obj_get_content_width(line);
    /* beside it on the line; a line that wraps gives it one of its own */
    if (lv_obj_get_style_flex_flow(line, LV_PART_MAIN) != LV_FLEX_FLOW_ROW_WRAP) {
        int gap = lv_obj_get_style_pad_column(line, LV_PART_MAIN);
        for (uint32_t i = 0; i < lv_obj_get_child_count(line); ++i) {
            lv_obj_t *o = lv_obj_get_child(line, (int32_t)i);
            if (o != row && !lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) room -= lv_obj_get_width(o) + gap;
        }
    }
    if (w <= room || room < 2 * VG_SIZE_BUTTON) return 0;
    lv_obj_set_width(row, room);        /* a width of its own: it wraps */
    /* its neighbours level with its first line, not its middle */
    if (lv_obj_get_style_flex_flow(line, LV_PART_MAIN) != LV_FLEX_FLOW_ROW_WRAP) {
        lv_obj_set_flex_align(line, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        for (uint32_t i = 0; i < lv_obj_get_child_count(line); ++i) {
            lv_obj_t *o = lv_obj_get_child(line, (int32_t)i);
            int d = (h - lv_obj_get_height(o)) / 2;
            if (o != row && d > 0) lv_obj_set_style_margin_top(o, d, 0);
        }
    }
    lv_obj_update_layout(row);
    return lv_obj_get_height(row) - h;
}

/* ui_chan_multi's row: its channels' count in its user data, All (when
 * there) after them, lit while every channel is. */
static void multi_all_show(lv_obj_t *row)
{
    int n = (int)(intptr_t)lv_obj_get_user_data(row);
    lv_obj_t *all = lv_obj_get_child(row, n);
    if (!all) return;
    if (n && (int)__builtin_popcountll(ui_chan_multi_get(row)) == n) lv_obj_add_state(all, LV_STATE_CHECKED);
    else lv_obj_remove_state(all, LV_STATE_CHECKED);
}

static void multi_cb(lv_event_t *e)
{
    lv_obj_t *b = lv_event_get_current_target(e), *row = lv_obj_get_parent(b);
    int i = (int)lv_obj_get_index(b), n = (int)(intptr_t)lv_obj_get_user_data(row);
    if (i < n) {
        if (ui_chan_btn_refused(b)) return;
        if (lv_obj_has_state(b, LV_STATE_CHECKED)) lv_obj_remove_state(b, LV_STATE_CHECKED);
        else lv_obj_add_state(b, LV_STATE_CHECKED);
    } else {
        /* All: every channel, or none when every one was. */
        int every = (int)__builtin_popcountll(ui_chan_multi_get(row)) == n;
        for (int k = 0; k < n; ++k) {
            lv_obj_t *c = lv_obj_get_child(row, k);
            if (every || ui_chan_btn_refused(c)) lv_obj_remove_state(c, LV_STATE_CHECKED);
            else lv_obj_add_state(c, LV_STATE_CHECKED);
        }
    }
    multi_all_show(row);
    lv_obj_send_event(row, LV_EVENT_VALUE_CHANGED, NULL);
}

lv_obj_t *ui_chan_multi(lv_obj_t *parent, lv_group_t *grp, const int *chans, int n, uint64_t on, const char *all)
{
    lv_obj_t *row = pick_row(parent);
    if (n > 64) n = 64;
    lv_obj_set_user_data(row, (void *)(intptr_t)n);
    for (int i = 0; i < n; ++i) {
        lv_obj_t *b = ui_chan_btn(row, chans[i]);
        lv_obj_add_event_cb(b, multi_cb, LV_EVENT_CLICKED, NULL);
        if (on >> i & 1) lv_obj_add_state(b, LV_STATE_CHECKED);
    }
    if (all) lv_obj_add_event_cb(ui_btn(row, NULL, all), multi_cb, LV_EVENT_CLICKED, NULL);
    multi_all_show(row);
    ui_gridnav(row, LV_GRIDNAV_CTRL_ROLLOVER);
    if (grp) lv_group_add_obj(grp, row);
    return row;
}

uint64_t ui_chan_multi_get(lv_obj_t *row)
{
    int n = (int)(intptr_t)lv_obj_get_user_data(row);
    uint64_t m = 0;
    for (int i = 0; i < n; ++i)
        if (lv_obj_has_state(lv_obj_get_child(row, i), LV_STATE_CHECKED)) m |= 1ull << i;
    return m;
}

void ui_chan_multi_set(lv_obj_t *row, uint64_t on)
{
    int n = (int)(intptr_t)lv_obj_get_user_data(row);
    for (int i = 0; i < n; ++i) {
        lv_obj_t *b = lv_obj_get_child(row, i);
        if (on >> i & 1) lv_obj_add_state(b, LV_STATE_CHECKED);
        else lv_obj_remove_state(b, LV_STATE_CHECKED);
    }
    multi_all_show(row);
}

/* ---- snapshots ------------------------------------------------------------------ */

/* ui.date_format, ui.time_format and ui.language, read again when the
 * configuration's generation moves. */
static unsigned g_fmt_gen;

static void formats_sync(void)
{
    unsigned gen = g_model->config_generation ? g_model->config_generation() : 0;
    if (gen == g_fmt_gen && gen) return;
    g_fmt_gen = gen;
    char date[16] = "", clock[8] = "";
    int login = 0, idle = 0;
    for (int i = 0; i < g_model->n_sections; ++i) {
        const ui_section_t *sec = &g_model->sections[i];
        if (strcmp(sec->key, "ui") != 0) continue;
        for (int f = 0; f < sec->n_fields; ++f) {
            char v[32];
            g_model->get_value(i, -1, f, v, sizeof v);
            if (!strcmp(sec->fields[f].key, "date_format")) snprintf(date, sizeof date, "%.15s", v);
            else if (!strcmp(sec->fields[f].key, "time_format")) snprintf(clock, sizeof clock, "%.7s", v);
            else if (!strcmp(sec->fields[f].key, "login")) login = !strcmp(v, "1");
            else if (!strcmp(sec->fields[f].key, "idle_logout")) idle = atoi(v);
        }
    }
    ui_fmt_set(date, clock);
    ui_session_config(login, idle);
}

static void clock_text(char *buf, size_t cap)
{
    time_t now = g_model->now ? g_model->now() : time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    formats_sync();
    ui_format_datetime(&tm, 1, buf, cap);
}

void ui_app_refresh(void)
{
    int n = g_model->channels < UI_MAX_CHANNELS ? g_model->channels : UI_MAX_CHANNELS;
    for (int i = 0; i < n; ++i) {
        ui_chan_t st;
        memset(&st, 0, sizeof st);
        g_model->chan_status(i, &st);
        st.analog = g_model->chan_analog && g_model->chan_analog(i);
        if (memcmp(&st, &g_status[i], sizeof st)) {
            g_status[i] = st;
            lv_subject_notify(&g_subj_ch[i]);
        }
    }
    ui_event_t ev;
    while (g_model->next_event && g_model->next_event(&ev)) ui_live_event(&ev);
    if (g_model->alarms) {
        static unsigned alarm_gen;
        ui_alarm_note_t an;
        while (g_model->alarms->next_note(&an)) ui_live_alarm(&an);
        unsigned g = g_model->alarms->gen();
        if (g != alarm_gen) {
            alarm_gen = g;
            ui_bell_sync();
        }
    }
    if (g_model->config_generation) {
        int gen = (int)g_model->config_generation();
        if (gen != lv_subject_get_int(&ui_subj_config)) lv_subject_set_int(&ui_subj_config, gen);
    }
    char clk[48];
    clock_text(clk, sizeof clk);
    if (strcmp(clk, lv_subject_get_string(&ui_subj_clock))) lv_subject_copy_string(&ui_subj_clock, clk);
    char mode[48];
    if (g_model->modes && g_model->modes->auto_split && g_model->modes->auto_split(mode, sizeof mode))
        ui_toast(UI_TOAST_WARN, "%s %s: %s", TR(S_AUTO_SPLIT), mode, TR(S_RESTARTING));
    ui_fwup_tick();
    scale_sync();
}

void ui_app_flush(void) { ui_live_flush(); }

static void refresh_cb(lv_timer_t *t)
{
    (void)t;
    ui_app_refresh();
}

/* ---- popups ------------------------------------------------------------------------ */

static void hover_timer_cb(lv_timer_t *t);

static void popup_outside_cb(lv_event_t *e)
{
    if (lv_event_get_target(e) == lv_event_get_current_target(e)) ui_popup_close();
}

lv_obj_t *ui_popup_open(const lv_point_t *at, int w)
{
    ui_popup_close();
    /* A transparent catcher over the whole screen: a click outside the
     * panel closes it. Transparent objects draw nothing, so the video
     * holes stay holes. */
    g_popup = lv_obj_create(lv_layer_top());
    ui_plain(g_popup);
    lv_obj_set_size(g_popup, LV_PCT(100), LV_PCT(100));
    lv_obj_add_flag(g_popup, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(g_popup, popup_outside_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *panel = lv_obj_create(g_popup);
    ui_plain(panel);
    lv_obj_add_style(panel, &ui_st_panel, 0);
    lv_obj_set_style_pad_all(panel, VG_SPACE_SM, 0);
    lv_obj_set_style_pad_row(panel, VG_SPACE_XS, 0);
    lv_obj_set_width(panel, UI_PX(w));
    lv_obj_set_height(panel, LV_SIZE_CONTENT);
    lv_obj_set_layout(panel, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_flag(panel, LV_OBJ_FLAG_CLICKABLE);      /* clicks on it are not "outside" */
    if (at) lv_obj_set_pos(panel, at->x, at->y);
    else lv_obj_center(panel);
    g_popup_panel = panel;
    over_video(panel);
    g_popup_group = lv_group_create();
    g_hover_timer = lv_timer_create(hover_timer_cb, VG_DURATION_SUBMENU_OPEN, NULL);
    lv_timer_pause(g_hover_timer);
    focus_sync();
    return panel;
}

void ui_popup_modal(void)
{
    if (g_popup) lv_obj_remove_event_cb(g_popup, popup_outside_cb);
}

lv_group_t *ui_popup_group(void) { return g_popup ? g_popup_group : NULL; }

void ui_popup_focus_add(lv_obj_t *o)
{
    if (g_popup_group) lv_group_add_obj(g_popup_group, o);
}

void ui_popup_focus_obj(lv_obj_t *o)
{
    if (g_popup_group && lv_obj_get_group(o) == g_popup_group) lv_group_focus_obj(o);
}

void ui_popup_focus(lv_obj_t *cont, lv_obj_t *first, lv_gridnav_ctrl_t ctrl)
{
    if (!g_popup_group) return;
    ui_gridnav(cont, ctrl);
    lv_group_add_obj(g_popup_group, cont);
    if (first) ui_gridnav_focus(cont, first);
}

void ui_popup_place(const lv_point_t *at)
{
    if (!g_popup) return;
    lv_obj_t *panel = lv_obj_get_child(g_popup, 0);
    lv_obj_update_layout(panel);
    if (!at) {
        lv_obj_center(panel);
        return;
    }
    int sw = lv_display_get_horizontal_resolution(NULL), sh = lv_display_get_vertical_resolution(NULL);
    int w = lv_obj_get_width(panel), h = lv_obj_get_height(panel);
    int x = at->x, y = at->y;
    if (x + w > sw) x = sw - w;
    if (y + h > sh) y = sh - h;
    lv_obj_set_pos(panel, x < 0 ? 0 : x, y < 0 ? 0 : y);
}

lv_obj_t *ui_popup_sub(lv_obj_t *item, int w)
{
    if (!g_popup) return NULL;
    ui_popup_sub_close();
    g_sub_item = item;
    g_sub = lv_obj_create(g_popup);
    ui_plain(g_sub);
    lv_obj_add_style(g_sub, &ui_st_panel, 0);
    lv_obj_set_style_pad_all(g_sub, VG_SPACE_SM, 0);
    lv_obj_set_style_pad_row(g_sub, VG_SPACE_XS, 0);
    lv_obj_set_style_border_color(g_sub, UI_C(ACCENT), 0);
    lv_obj_set_width(g_sub, UI_PX(w));
    lv_obj_set_height(g_sub, LV_SIZE_CONTENT);
    lv_obj_set_layout(g_sub, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(g_sub, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_flag(g_sub, LV_OBJ_FLAG_CLICKABLE);      /* clicks on it are not "outside" */
    over_video(g_sub);
    return g_sub;
}

/* Left in a submenu: back to the menu (after the key's processing: the
 * submenu goes away). */
static void sub_close_async(void *u)
{
    (void)u;
    ui_popup_sub_close();
}

static void sub_key_cb(lv_event_t *e)
{
    if (lv_event_get_key(e) == LV_KEY_LEFT) lv_async_call(sub_close_async, NULL);
}

/* Beside the item, to the right of the menu, or to its left when there is
 * no room; kept on the screen. */
void ui_popup_sub_place(lv_obj_t *first)
{
    if (!g_sub) return;
    lv_obj_update_layout(g_sub);
    lv_area_t item, menu;
    lv_obj_get_coords(g_sub_item, &item);
    lv_obj_get_coords(g_popup_panel, &menu);
    int sw = lv_display_get_horizontal_resolution(NULL), sh = lv_display_get_vertical_resolution(NULL);
    int w = lv_obj_get_width(g_sub), h = lv_obj_get_height(g_sub);
    int x = menu.x2 + VG_SPACE_XS, y = item.y1 - VG_SPACE_SM;
    if (x + w > sw) x = menu.x1 - VG_SPACE_XS - w;
    if (y + h > sh) y = sh - h;
    lv_obj_set_pos(g_sub, x < 0 ? 0 : x, y < 0 ? 0 : y);
    ui_gridnav(g_sub, LV_GRIDNAV_CTRL_ROLLOVER | LV_GRIDNAV_CTRL_VERTICAL_MOVE_ONLY);
    lv_obj_add_event_cb(g_sub, sub_key_cb, LV_EVENT_KEY, NULL);
    lv_group_add_obj(g_popup_group, g_sub);
    lv_group_focus_obj(g_sub);
    if (first) ui_gridnav_focus(g_sub, first);
}

void ui_popup_sub_close(void)
{
    if (!g_sub) return;
    lv_group_remove_obj(g_sub);
    /* Async: this usually runs inside an event of one of its items. */
    lv_obj_delete_async(g_sub);
    g_sub = NULL;
    if (g_popup_group && lv_obj_get_group(g_popup_panel) == g_popup_group) lv_group_focus_obj(g_popup_panel);
}

int ui_popup_sub_is_open(void) { return g_sub != NULL; }

/* ---- submenus under the pointer ---------------------------------------------------------- */

static void (*opener_of(lv_obj_t *item))(lv_obj_t *)
{
    for (int i = 0; i < g_n_openers; ++i)
        if (g_opener[i].item == item) return g_opener[i].open;
    return NULL;
}

static int sub_open_on(lv_obj_t *item) { return g_sub && g_sub_item == item; }

static void hover_cancel(void)
{
    g_hover_item = NULL;
    if (g_hover_timer) lv_timer_pause(g_hover_timer);
}

static void hover_start(lv_obj_t *item, uint32_t ms)
{
    g_hover_item = item;
    lv_timer_set_period(g_hover_timer, ms);
    lv_timer_reset(g_hover_timer);
    lv_timer_resume(g_hover_timer);
}

static void sub_open_now(lv_obj_t *item)
{
    void (*open)(lv_obj_t *) = opener_of(item);
    hover_cancel();
    if (open && !sub_open_on(item)) open(item);
}

/* The pointer rested on g_hover_item: its submenu, or none. */
static void hover_timer_cb(lv_timer_t *t)
{
    lv_obj_t *item = g_hover_item;
    lv_timer_pause(t);
    g_hover_item = NULL;
    if (opener_of(item)) sub_open_now(item);
    else ui_popup_sub_close();
}

static int inside(lv_obj_t *o, lv_obj_t *anc)
{
    for (; o; o = lv_obj_get_parent(o))
        if (o == anc) return 1;
    return 0;
}

/* LVGL's HOVER_OVER for the object now under the pointer (it comes only
 * while no button is down, when the pointer moves to another object). */
static void hover_cb(lv_event_t *e)
{
    lv_obj_t *o = lv_event_get_param(e);
    if (!g_popup || !g_n_openers) return;
    if (g_sub && inside(o, g_sub)) {        /* reached the submenu: it stays */
        hover_cancel();
        return;
    }
    lv_obj_t *item = o;
    while (item && lv_obj_get_parent(item) != g_popup_panel) item = lv_obj_get_parent(item);
    if (!item) {
        /* Between two items (the panel's own padding): what is pending
         * goes on. Outside both menus: nothing changes. */
        if (o != g_popup_panel) hover_cancel();
        return;
    }
    if (item == g_hover_item) return;
    if (sub_open_on(item) || (!g_sub && !opener_of(item))) {
        hover_cancel();
        return;
    }
    /* With a submenu open, the longer delay: the pointer may only be
     * crossing this item on its way to the submenu. */
    hover_start(item, g_sub ? VG_DURATION_SUBMENU_CLOSE : VG_DURATION_SUBMENU_OPEN);
}

static void sub_item_click_cb(lv_event_t *e) { sub_open_now(lv_event_get_current_target(e)); }

static void sub_item_key_cb(lv_event_t *e)
{
    lv_obj_t *item = lv_event_get_current_target(e);
    if (lv_event_get_key(e) == LV_KEY_RIGHT && !g_sub) sub_open_now(item);
}

void ui_popup_sub_item(lv_obj_t *item, void (*open)(lv_obj_t *item))
{
    if (!g_popup || g_n_openers >= SUB_OPENERS) return;
    g_opener[g_n_openers].item = item;
    g_opener[g_n_openers++].open = open;
    lv_obj_add_event_cb(item, sub_item_click_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(item, sub_item_key_cb, LV_EVENT_KEY, NULL);
}

void ui_popup_close(void)
{
    if (!g_popup) return;
    lv_obj_delete_async(g_popup);
    g_popup = NULL;
    g_popup_panel = g_sub = g_sub_item = NULL;
    g_help = 0;
    g_n_openers = 0;
    g_hover_item = NULL;
    lv_timer_delete(g_hover_timer);
    g_hover_timer = NULL;
    lv_group_delete(g_popup_group);
    g_popup_group = NULL;
    focus_sync();
}

int ui_popup_is_open(void) { return g_popup != NULL; }

/* ---- toasts and questions ----------------------------------------------------------------- */

/* A toast answers what the user just did, so it shows at once, in place
 * of the one before. Small, at the bottom right above where the live
 * view's bar comes up: the middle of the screen is the user's. */
static void toast_done_cb(lv_timer_t *t)
{
    (void)t;
    if (g_toast) lv_obj_delete(g_toast);
    g_toast = NULL;
    g_toast_timer = NULL;
}

static void toast_show(ui_toast_t kind, const char *text)
{
    if (g_toast) lv_obj_delete(g_toast);
    if (g_toast_timer) lv_timer_delete(g_toast_timer);

    lv_color_t c = kind == UI_TOAST_OK ? UI_C(OK) : kind == UI_TOAST_WARN ? UI_C(WARN) : UI_C(BAD);
    g_toast = lv_obj_create(lv_layer_top());
    ui_plain(g_toast);
    lv_obj_add_style(g_toast, &ui_st_panel, 0);
    lv_obj_set_style_border_color(g_toast, c, 0);
    lv_obj_set_style_border_width(g_toast, 2, 0);
    lv_obj_set_style_pad_hor(g_toast, VG_SPACE_LG, 0);
    lv_obj_set_style_pad_ver(g_toast, VG_SPACE_SM, 0);
    lv_obj_set_size(g_toast, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_max_width(g_toast, UI_PX(640), 0);
    lv_obj_remove_flag(g_toast, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *l = ui_label(g_toast, "", VG_FONT_SM_LV, UI_C(TEXT));
    const char *sym = kind == UI_TOAST_OK ? LV_SYMBOL_OK : LV_SYMBOL_WARNING;
    lv_label_set_text_fmt(l, "%s  %s", sym, text);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_max_width(l, UI_PX(600), 0);
    lv_obj_align(g_toast, LV_ALIGN_BOTTOM_RIGHT, -VG_SPACE_XL, -(VG_SIZE_NAVBAR + VG_SPACE_LG));
    over_video(g_toast);
    g_toast_timer = lv_timer_create(toast_done_cb, VG_DURATION_TOAST, NULL);
    lv_timer_set_repeat_count(g_toast_timer, 1);
}

void ui_toast(ui_toast_t kind, const char *fmt, ...)
{
    char text[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    toast_show(kind, text);
}

typedef struct {
    void (*on_yes)(void *);
    void *user;
} confirm_t;

static void confirm_cb(lv_event_t *e)
{
    confirm_t *c = lv_event_get_user_data(e);
    int yes = lv_obj_get_user_data(lv_event_get_target(e)) != NULL;
    void (*fn)(void *) = c->on_yes;
    void *user = c->user;
    ui_popup_close();
    if (yes && fn) fn(user);
}

static void confirm_free_cb(lv_event_t *e) { free(lv_event_get_user_data(e)); }

static void confirm_open(const char *text, const char *yes, void (*on_yes)(void *), void *user, int danger);

void ui_confirm(const char *text, const char *yes, void (*on_yes)(void *), void *user)
{
    confirm_open(text, yes, on_yes, user, 0);
}

void ui_confirm_danger(const char *text, const char *yes, void (*on_yes)(void *), void *user)
{
    confirm_open(text, yes, on_yes, user, 1);
}

static void confirm_open(const char *text, const char *yes, void (*on_yes)(void *), void *user, int danger)
{
    confirm_t *c = malloc(sizeof *c);
    if (!c) return;
    c->on_yes = on_yes;
    c->user = user;
    lv_obj_t *panel = ui_popup_open(NULL, 520);
    lv_obj_set_style_pad_all(panel, VG_SPACE_XL, 0);
    lv_obj_set_style_pad_row(panel, VG_SPACE_XL, 0);
    lv_obj_set_style_border_color(panel, danger ? UI_C(BAD) : UI_C(ACCENT), 0);
    if (danger) lv_obj_set_style_border_width(panel, 2, 0);
    lv_obj_add_event_cb(panel, confirm_free_cb, LV_EVENT_DELETE, c);
    lv_obj_t *l = ui_label(panel, text, VG_FONT_LG_LV, UI_C(TEXT));
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, LV_PCT(100));
    lv_obj_t *row = lv_obj_create(panel);
    ui_plain(row);
    ui_ring_room(row);                  /* the focus ring */
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(row, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, VG_SPACE_MD, 0);
    lv_obj_t *no = ui_btn(row, NULL, _("Cancel"));
    lv_obj_add_event_cb(no, confirm_cb, LV_EVENT_CLICKED, c);
    lv_obj_t *ok = ui_btn(row, NULL, yes);
    ui_btn_accent(ok);
    if (danger) {
        lv_obj_set_style_bg_color(ok, UI_C(BAD), 0);
        lv_obj_set_style_bg_color(ok, lv_color_lighten(UI_C(BAD), LV_OPA_20), LV_STATE_HOVERED);
    }
    lv_obj_set_user_data(ok, (void *)1);
    lv_obj_add_event_cb(ok, confirm_cb, LV_EVENT_CLICKED, c);
    /* Enter right away keeps things as they are: a removal or a discard
     * takes a deliberate move to its button. */
    ui_popup_focus(row, no, LV_GRIDNAV_CTRL_ROLLOVER);
    ui_popup_place(NULL);
}

static void close_cb(lv_event_t *e)
{
    (void)e;
    ui_popup_close();
}

void ui_not_yet(const char *what)
{
    lv_obj_t *panel = ui_popup_open(NULL, 520);
    lv_obj_set_style_pad_all(panel, VG_SPACE_XL, 0);
    lv_obj_set_style_pad_row(panel, VG_SPACE_XL, 0);
    lv_obj_set_style_border_color(panel, UI_C(ACCENT), 0);
    lv_obj_t *l = ui_label(panel, "", VG_FONT_LG_LV, UI_C(TEXT));
    lv_label_set_text_fmt(l, _(LV_SYMBOL_WARNING "  %s is not available yet."), what);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, LV_PCT(100));
    ui_label(panel, _("It is planned; this version of vigil does not have it."), VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_t *row = lv_obj_create(panel);
    ui_plain(row);
    ui_ring_room(row);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_t *ok = ui_btn(row, NULL, _("Close"));
    lv_obj_align(ok, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_add_event_cb(ok, close_cb, LV_EVENT_CLICKED, NULL);
    ui_popup_focus(row, ok, LV_GRIDNAV_CTRL_ROLLOVER);
    ui_popup_place(NULL);
}

/* ---- help ------------------------------------------------------------------------------- */

static const char *const k_help[][2] = {
    { NULL, N_("Live view") },
    { N_("Arrows"), N_("Select a camera") },
    { N_("Enter"), N_("Selected camera full screen, and back") },
    { "1  4  8  9  0", N_("Split: 1, 4, 8, 9, 16 windows") },
    { N_("PgUp PgDn   [ ]"), N_("Previous, next page") },
    { "M   F2", N_("Main menu") },
    { "A", N_("Sound from the selected camera, and off") },
    { "S   F12", N_("Snapshot of the selected camera") },
    { "Q", N_("Quick playback of the selected camera") },
    { N_("Menu   Shift+F10"), N_("Context menu (Right: Split)") },
    { "P", N_("PTZ of the selected camera") },
    { N_("+ -   Esc"), N_("Zoom the selected camera in, out; 1x") },
    { NULL, N_("Playback") },
    { N_("Left Right   Shift"), N_("Back, forward 10 s; with Shift 1 min") },
    { N_("Space   + -   , ."), N_("Pause; slower, faster; a picture back, on") },
    { N_("Home End   PgUp PgDn"), N_("The day's start, end; the day before, after") },
    { "R   X   [ ]", N_("Backwards; stop; previous, next fragment") },
    { "I O   A   S   Z", N_("Scissors' start, end; sound; snapshot; zoom") },
    { NULL, "PTZ" },
    { N_("Arrows   + -"), N_("Move, zoom (while held)") },
    { N_("PgUp PgDn"), N_("Focus far, near") },
    { N_("1 .. 9   0   Home"), N_("Preset 1 to 9, 10; home position") },
    { N_("Esc"), N_("Close (the camera stops)") },
    { NULL, N_("Everywhere") },
    { N_("Tab   Shift+Tab"), N_("Next, previous item") },
    { N_("Arrows"), N_("Move; change a list or a number") },
    { N_("Enter   Space"), N_("Activate; turn a switch on or off") },
    { N_("Enter in a text field"), N_("Next field") },
    { N_("Ctrl+S"), N_("Save the page") },
    { "F9", N_("Acknowledge the alarms") },
    { N_("Esc"), N_("Back, close (asks before losing changes)") },
    { "F1   ?", N_("This help") },
};

void ui_help_toggle(void)
{
    if (g_help) {
        ui_popup_close();
        return;
    }
    /* As wide as the longest line of the language. */
    int32_t wide = 0;
    for (size_t i = 0; i < sizeof k_help / sizeof k_help[0]; ++i) {
        lv_point_t sz;
        lv_text_get_size(&sz, _(k_help[i][1]), VG_FONT_MD_LV, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        if (k_help[i][0]) wide = LV_MAX(wide, sz.x);
    }
    lv_obj_t *panel = ui_popup_open(NULL, 620);
    int32_t need = wide + UI_PX(230) + 2 * VG_SPACE_XL + 4;
    if (need > UI_PX(620)) lv_obj_set_width(panel, LV_MIN(need, lv_display_get_horizontal_resolution(NULL)));
    g_help = 1;
    lv_obj_set_style_pad_all(panel, VG_SPACE_XL, 0);
    lv_obj_set_style_border_color(panel, UI_C(ACCENT), 0);
    ui_label(panel, _(LV_SYMBOL_KEYBOARD "  Keyboard shortcuts"), VG_FONT_LG_LV, UI_C(TEXT));
    for (size_t i = 0; i < sizeof k_help / sizeof k_help[0]; ++i) {
        if (!k_help[i][0]) {
            lv_obj_t *h = ui_label(panel, _(k_help[i][1]), VG_FONT_SM_LV, UI_C(ACCENT));
            lv_obj_set_style_pad_top(h, VG_SPACE_SM, 0);
            continue;
        }
        if (!strcmp(k_help[i][0], "A") && !ui_model()->audio_select) continue;     /* no sound here */
        lv_obj_t *r = lv_obj_create(panel);
        ui_plain(r);
        ui_inert(r);
        lv_obj_set_size(r, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_t *k = ui_label(r, _(k_help[i][0]), VG_FONT_MD_LV, UI_C(TEXT));
        lv_obj_set_width(k, UI_PX(220));
        lv_obj_t *v = ui_label(r, _(k_help[i][1]), VG_FONT_MD_LV, UI_C(TEXT2));
        lv_obj_set_pos(v, UI_PX(230), 0);
    }
    lv_obj_t *row = lv_obj_create(panel);
    ui_plain(row);
    ui_ring_room(row);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_top(row, VG_SPACE_MD, 0);
    lv_obj_t *close = ui_btn(row, NULL, _("Close"));
    lv_obj_align(close, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_add_event_cb(close, close_cb, LV_EVENT_CLICKED, NULL);
    ui_popup_focus(row, close, LV_GRIDNAV_CTRL_ROLLOVER);
    ui_popup_place(NULL);
}

/* ---- the page stack --------------------------------------------------------------------- */

ui_page_t *ui_page_top(void) { return g_depth ? g_stack[g_depth - 1] : NULL; }

static void back_btn_cb(lv_event_t *e)
{
    (void)e;
    ui_app_back();
}

static void page_deleted_cb(lv_event_t *e)
{
    ui_page_t *p = lv_event_get_user_data(e);
    if (p->on_close) p->on_close(p);
    lv_group_delete(p->group);
    free(p);
}

/* The LVGL screen a page is on: its own, or, a window's, the page's under it. */
static lv_obj_t *page_screen(const ui_page_t *p) { return lv_obj_get_screen(p->scr); }

#define WIN_PCT 92                      /* of the screen, each way */

/* The pixels of `o` transparent again. Drawing transparent leaves what is
 * under it, and LVGL has no such draw task but its rectangle mask, which
 * clears all of the clip area outside a rectangle: the clip area is the
 * hole, the rectangle a line of it, then another, so both go too. */
static void hole_cb(lv_event_t *e)
{
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t a, clip = layer->_clip_area;
    lv_obj_get_coords(lv_event_get_target(e), &a);
    if (!lv_area_intersect(&a, &a, &clip)) return;
    int rows = lv_area_get_height(&a) > 1;
    if (!rows && lv_area_get_width(&a) < 2) return;
    lv_draw_mask_rect_dsc_t d;
    lv_draw_mask_rect_dsc_init(&d);
    layer->_clip_area = a;
    for (int i = 0; i < 2; ++i) {
        d.area = a;
        if (rows) d.area.y1 = d.area.y2 = i ? a.y2 : a.y1;
        else d.area.x1 = d.area.x2 = i ? a.x2 : a.x1;
        lv_draw_mask_rect(layer, &d);
    }
    layer->_clip_area = clip;
}

void ui_hole(lv_obj_t *o)
{
    lv_color_t c;
    lv_opa_t opa;
    hal_ui_hole(&c, &opa);
    lv_obj_set_style_radius(o, 0, 0);
    lv_obj_set_style_bg_color(o, c, 0);
    lv_obj_set_style_bg_opa(o, opa, 0);
    if (opa < LV_OPA_COVER) lv_obj_add_event_cb(o, hole_cb, LV_EVENT_DRAW_MAIN_BEGIN, NULL);
}

/* The keyboard's item of page `p` shown as such, or, under a window, not:
 * one thing on the screen has the ring. */
static void ring_show(const ui_page_t *p, int on)
{
    lv_obj_t *o = lv_group_get_focused(p->group);
    if (o && on) lv_obj_add_state(o, LV_STATE_FOCUSED);
    else if (o) lv_obj_remove_state(o, LV_STATE_FOCUSED);
}

static ui_page_t *page_push(const char *title, int win)
{
    if (g_depth == STACK_MAX) return NULL;
    /* A layout waiting to be saved, saved before a page can take the
     * configuration's generation: its own save would find it moved. */
    ui_live_flush();
    ui_page_t *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    ui_popup_close();
    p->group = lv_group_create();
    /* A window: on the screen of the page under it, which it covers with
     * a sheet that shows it and takes its clicks. */
    int over = win && g_depth > 0;
    p->scr = lv_obj_create(over ? page_screen(g_stack[g_depth - 1]) : NULL);
    ui_plain(p->scr);
    if (over) {
        lv_obj_set_size(p->scr, LV_PCT(100), LV_PCT(100));
        lv_obj_add_flag(p->scr, LV_OBJ_FLAG_CLICKABLE);
        ring_show(g_stack[g_depth - 1], 0);
    } else {
        lv_obj_add_style(p->scr, &ui_st_screen, 0);
    }
    lv_obj_add_event_cb(p->scr, page_deleted_cb, LV_EVENT_DELETE, p);
    int32_t h = lv_display_get_vertical_resolution(NULL);
    lv_obj_t *root = p->scr;
    if (win) {
        h = h * WIN_PCT / 100;
        root = lv_obj_create(p->scr);
        ui_plain(root);
        lv_obj_add_style(root, &ui_st_screen, 0);
        lv_obj_set_size(root, LV_PCT(WIN_PCT), h);
        lv_obj_center(root);
        lv_obj_set_style_border_color(root, UI_C(ACCENT), 0);
        lv_obj_set_style_border_width(root, 1, 0);
        h -= 2;
    }

    p->header = lv_obj_create(root);
    ui_plain(p->header);
    lv_obj_set_size(p->header, LV_PCT(100), VG_SIZE_PAGE_HEADER);
    lv_obj_set_style_bg_color(p->header, UI_C(PANEL), 0);
    lv_obj_set_style_bg_opa(p->header, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(p->header, UI_C(LINE), 0);
    lv_obj_set_style_border_width(p->header, 1, 0);
    lv_obj_set_style_border_side(p->header, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_pad_hor(p->header, VG_SPACE_LG, 0);
    lv_obj_set_layout(p->header, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(p->header, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(p->header, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(p->header, VG_SPACE_LG, 0);

    lv_obj_t *back = win ? ui_btn(p->header, LV_SYMBOL_CLOSE, NULL) : ui_btn(p->header, LV_SYMBOL_LEFT, _("Back"));
    lv_obj_add_event_cb(back, back_btn_cb, LV_EVENT_CLICKED, NULL);
    /* First in the order: what a mouse user's page has focused (shown as
     * nothing), and Shift+Tab from the first field. */
    lv_group_add_obj(p->group, back);
    p->title = ui_label(p->header, title, VG_FONT_LG_LV, UI_C(TEXT));
    if (win) {
        p->tools = lv_obj_create(p->header);
        ui_plain(p->tools);
        ui_ring_room(p->tools);
        lv_obj_set_size(p->tools, LV_SIZE_CONTENT, LV_PCT(100));
        lv_obj_set_layout(p->tools, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(p->tools, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(p->tools, VG_SPACE_SM, 0);
        lv_obj_set_flex_align(p->tools, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_t *gap = lv_obj_create(p->header);
        ui_plain(gap);
        ui_inert(gap);
        lv_obj_set_height(gap, 1);
        lv_obj_set_flex_grow(gap, 1);
    } else {
        lv_obj_set_flex_grow(p->title, 1);
    }
    p->actions = lv_obj_create(p->header);
    ui_plain(p->actions);
    ui_ring_room(p->actions);            /* the focus ring */
    lv_obj_set_size(p->actions, LV_SIZE_CONTENT, LV_PCT(100));
    lv_obj_set_layout(p->actions, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(p->actions, LV_FLEX_FLOW_ROW);
    /* START: a content-sized row aligned to its end is measured wrongly
     * (the overflow to the left is not counted). The title's grow pushes
     * it to the right anyway. */
    lv_obj_set_flex_align(p->actions, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(p->actions, VG_SPACE_SM, 0);
    if (win) {
        lv_obj_move_to_index(back, -1);         /* at the right, as a window's */
    } else {
        lv_obj_t *clk = ui_label(p->header, "", VG_FONT_SM_LV, UI_C(TEXT2));
        ui_tnum(clk);
        lv_label_bind_text(clk, &ui_subj_clock, NULL);
    }

    p->body = lv_obj_create(root);
    ui_plain(p->body);
    lv_obj_add_flag(p->body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(p->body, LV_DIR_VER);
    lv_obj_set_pos(p->body, 0, VG_SIZE_PAGE_HEADER);
    lv_obj_set_size(p->body, LV_PCT(100), h - VG_SIZE_PAGE_HEADER);
    lv_obj_set_style_pad_all(p->body, VG_SPACE_XL, 0);
    lv_obj_set_style_pad_row(p->body, VG_SPACE_LG, 0);
    lv_obj_set_layout(p->body, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(p->body, LV_FLEX_FLOW_COLUMN);

    g_stack[g_depth++] = p;
    if (!over) lv_screen_load(p->scr);
    focus_sync();
    return p;
}

ui_page_t *ui_page_push(const char *title) { return page_push(title, 0); }
ui_page_t *ui_page_push_win(const char *title) { return page_push(title, 1); }

ui_page_t *ui_page_push_plain(void)
{
    if (g_depth == STACK_MAX) return NULL;
    ui_live_flush();                    /* as ui_page_push */
    ui_page_t *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    ui_popup_close();
    p->group = lv_group_create();
    p->scr = lv_obj_create(NULL);
    ui_plain(p->scr);
    lv_obj_add_style(p->scr, &ui_st_screen, 0);
    lv_obj_add_event_cb(p->scr, page_deleted_cb, LV_EVENT_DELETE, p);
    p->body = lv_obj_create(p->scr);
    ui_plain(p->body);
    lv_obj_set_size(p->body, LV_PCT(100), LV_PCT(100));
    g_stack[g_depth++] = p;
    lv_screen_load(p->scr);
    focus_sync();
    return p;
}

void ui_page_ready(ui_page_t *p)
{
    uint32_t n = p->actions ? lv_obj_get_child_count(p->actions) : 0;
    for (uint32_t i = 0; i < n; ++i) lv_group_add_obj(p->group, lv_obj_get_child(p->actions, (int32_t)i));
    if (g_kbd_used && p->header) lv_group_focus_next(p->group);   /* from Back to the first */
}

void ui_page_close(ui_page_t *p)
{
    if (!g_depth || g_stack[g_depth - 1] != p) return;
    ui_popup_close();
    --g_depth;
    lv_obj_t *to = g_depth ? page_screen(g_stack[g_depth - 1]) : g_live;
    if (to != lv_screen_active()) lv_screen_load(to);
    else if (g_depth) ring_show(g_stack[g_depth - 1], 1);
    focus_sync();
    /* Async: this usually runs inside an event of one of its widgets. */
    lv_obj_delete_async(p->scr);
}

void ui_app_back(void)
{
    if (ui_fwup_blocking()) return;     /* nothing to go back to under an upgrade */
    if (g_sub) {
        ui_popup_sub_close();
        return;
    }
    if (g_popup) {
        ui_popup_close();
        return;
    }
    ui_page_t *p = ui_page_top();
    if (p) {
        if (p->on_back && p->on_back(p)) return;
        ui_page_close(p);
        return;
    }
    if (ui_ptz_is_open()) {
        ui_ptz_close();
        return;
    }
    lv_point_t at;
    if (ui_pointer(&at))
        ui_live_context_menu(&at);
    else
        ui_live_context_menu(NULL);
}

/* ---- keyboard ------------------------------------------------------------------------- */

static void help_async(void *u)
{
    (void)u;
    ui_help_toggle();
}

static void save_async(void *u)
{
    (void)u;
    ui_page_t *p = ui_page_top();
    if (p && p->save && !g_popup) lv_obj_send_event(p->save, LV_EVENT_CLICKED, NULL);
}

/* Esc: back, as the right button, but on the live view it only closes
 * (a menu that opens on Esc would be a surprise). */
static void esc_async(void *u)
{
    (void)u;
    if (g_popup || ui_page_top()) ui_app_back();
    else ui_live_key(LV_KEY_ESC, 0);
}

static int is_type(lv_obj_t *o, const lv_obj_class_t *c) { return o && lv_obj_check_type(o, c); }

static void alarm_ack_async(void *u)
{
    (void)u;
    ui_live_alarm_ack();
}

uint32_t ui_app_key(uint32_t key, unsigned mods)
{
    if (ui_fwup_blocking()) return 0;
    if (!g_kbd_used) {
        g_kbd_used = 1;
        ui_theme_focus_visible(1);
    }
    lv_group_t *grp = focus_group();
    lv_obj_t *foc = grp ? lv_group_get_focused(grp) : NULL;
    int typing = is_type(foc, &lv_textarea_class);
    int dd = is_type(foc, &lv_dropdown_class), dd_open = dd && lv_dropdown_is_open(foc);
    int up = key == LV_KEY_UP || key == LV_KEY_LEFT;

    if (key == UI_KEY_F(1) || (key == '?' && !typing && !(mods & (UI_MOD_CTRL | UI_MOD_ALT)))) {
        lv_async_call(help_async, NULL);
        return 0;
    }
    if (mods & (UI_MOD_CTRL | UI_MOD_ALT)) {
        if (mods == UI_MOD_CTRL && key == 's') lv_async_call(save_async, NULL);
        return 0;
    }
    /* Acknowledge every alarm (and silence the buzzer), from any screen. */
    if (key == UI_KEY_F(9)) {
        lv_async_call(alarm_ack_async, NULL);
        return 0;
    }
    if (key == UI_KEY_F(10) && (mods & UI_MOD_SHIFT)) key = UI_KEY_MENU;
    if (key == LV_KEY_ESC) {
        if (dd_open) return key;                /* the list closes */
        lv_async_call(esc_async, NULL);
        return 0;
    }
    if (!g_popup && !ui_page_top()) {
        if (ui_live_key(key, mods)) return 0;
        return key >= UI_KEY_BASE ? 0 : key;
    }
    /* Playback's keys (seek, pause, speed) before Space and the arrows move
     * the focus. */
    if (!g_popup && ui_play_is_open() && !typing && !dd_open && ui_play_key(key, mods)) return 0;
    if (key >= UI_KEY_BASE) return 0;
    if (key == ' ' && !typing) return LV_KEY_ENTER;
    if (dd && !dd_open && (key == LV_KEY_UP || key == LV_KEY_DOWN || key == LV_KEY_LEFT || key == LV_KEY_RIGHT)) {
        /* A closed list changes in place, as a <select> does. */
        uint32_t sel = lv_dropdown_get_selected(foc), n = lv_dropdown_get_option_count(foc);
        if (up ? sel > 0 : sel + 1 < n) {
            lv_dropdown_set_selected(foc, up ? sel - 1 : sel + 1);
            lv_obj_send_event(foc, LV_EVENT_VALUE_CHANGED, NULL);
        }
        return 0;
    }
    if (key == LV_KEY_UP || key == LV_KEY_DOWN) {
        if (!foc || dd_open || lv_obj_has_flag(foc, UI_FLAG_ARROWS)) return key;
        if (up) lv_group_focus_prev(grp);
        else lv_group_focus_next(grp);
        return 0;
    }
    if ((key == LV_KEY_LEFT || key == LV_KEY_RIGHT) && is_type(foc, &lv_button_class)) {
        if (up) lv_group_focus_prev(grp);
        else lv_group_focus_next(grp);
        return 0;
    }
    return key;
}

void ui_app_key_up(uint32_t key) { ui_ptz_key_up(key); }

void ui_app_focus_changed(void) { focus_sync(); }

void ui_app_keyboards(int n)
{
    if (n) return;
    g_kbd_used = 0;
    ui_theme_focus_visible(0);
}

/* ---- the UI's size and language (display.ui_scale, ui.language) --------------------------- */

static int      g_scale_want = UI_SCALE_DEFAULT;    /* as stored, the nearest of ui_scales */
static char     g_lang_want[8];                     /* ... the language's code */
static unsigned g_scale_gen;
static int      g_rebuilding;                       /* a rebuild waits for lv_async_call */
static void   (*g_rebuild_then)(void);

static void scale_read(void)
{
    unsigned gen = g_model->config_generation ? g_model->config_generation() : 0;
    if (gen == g_scale_gen && gen) return;
    g_scale_gen = gen;
    for (int i = 0; i < g_model->n_sections; ++i) {
        const ui_section_t *sec = &g_model->sections[i];
        int lang = !strcmp(sec->key, "ui");
        if (!lang && strcmp(sec->key, "display") != 0) continue;
        for (int f = 0; f < sec->n_fields; ++f) {
            if (strcmp(sec->fields[f].key, lang ? "language" : "ui_scale") != 0) continue;
            if (lang) {
                g_model->get_value(i, -1, f, g_lang_want, sizeof g_lang_want);
                continue;
            }
            char v[16];
            g_model->get_value(i, -1, f, v, sizeof v);
            g_scale_want = ui_scale_nearest(*v ? atoi(v) : UI_SCALE_DEFAULT);
        }
    }
}

/* Everything made again at the stored size and in the stored language: every page and popup closed
 * (as Back would, without its questions), the live view too, the styles
 * set again, the live view back; the main menu again when it was open,
 * then g_rebuild_then. The objects hold sizes in pixels and their texts,
 * so nothing short of this changes them all. */
static void rebuild_now(void *u)
{
    (void)u;
    void (*then)(void) = g_rebuild_then;
    g_rebuild_then = NULL;
    g_rebuilding = 0;
    if (ui_fwup_blocking()) return;
    scale_read();
    int menu = g_depth && ui_menu_is(g_stack[0]);
    ui_popup_close();
    if (g_toast_timer) lv_timer_delete(g_toast_timer);
    if (g_toast) lv_obj_delete(g_toast);
    g_toast = NULL;
    g_toast_timer = NULL;
    if (ui_ptz_is_open()) ui_ptz_close();
    /* An empty screen meanwhile: LVGL needs an active one. */
    lv_obj_t *blank = lv_obj_create(NULL);
    lv_screen_load(blank);
    while (g_depth) lv_obj_delete(g_stack[--g_depth]->scr);
    ui_live_destroy();
    g_live = NULL;

    ui_i18n_set(g_lang_want);
    ui_scale_set(g_scale_want);
    ui_theme_drop_images();
    ui_theme_init(lv_display_get_default());
    g_live = ui_live_create();
    lv_screen_load(g_live);
    lv_obj_delete(blank);
    focus_sync();
    if (menu) ui_menu_open();
    if (then) then();
}

void ui_app_rescale(void (*then)(void))
{
    g_rebuild_then = then;
    if (g_rebuilding) return;
    g_rebuilding = 1;
    lv_async_call(rebuild_now, NULL);
}

/* display.ui_scale or ui.language changed elsewhere (the API, the web
 * interface): the
 * live view is made again as soon as nothing else is open, so no page's
 * unsaved changes are lost to it. */
static void scale_sync(void)
{
    scale_read();
    if ((g_scale_want != ui_scale_pct || ui_i18n_other(g_lang_want)) && !g_rebuilding && !g_depth && !g_popup && !ui_ptz_is_open() &&
        !ui_fwup_blocking())
        ui_app_rescale(NULL);
}

void ui_app_create(const ui_model_t *m)
{
    g_model = m;
    for (int i = 0; i < UI_MAX_CHANNELS; ++i) lv_subject_init_pointer(&g_subj_ch[i], &g_status[i]);
    lv_subject_init_int(&ui_subj_config, m->config_generation ? (int)m->config_generation() : 0);
    scale_read();
    ui_i18n_set(g_lang_want);
    clock_text(g_clock, sizeof g_clock);
    lv_subject_init_string(&ui_subj_clock, g_clock, g_clock_prev, sizeof g_clock, g_clock);
    lv_subject_init_int(&ui_subj_nav_pinned, 0);
    ui_notes_init();

    ui_scale_set(g_scale_want);
    ui_theme_init(lv_display_get_default());
    g_live = ui_live_create();
    lv_screen_load(g_live);
    focus_sync();
    ui_app_refresh();
    lv_timer_create(refresh_cb, REFRESH_MS, NULL);
    lv_timer_create(cut_tip_cb, CUT_TIP_MS, NULL);
    ui_session_init();
}
