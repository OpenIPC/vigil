/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_set_mode.c — Operation > Mode (docs/ui.md): the recorder's channel
 * mode. On an NVR, how many channels; on a board with analog inputs, a
 * DVR's table: a row per mode, a column per kind of input (the analog
 * resolutions, then the IP cameras' classes), each cell the channels of
 * that kind. Only the rows the platform can run are listed (the model's
 * catalogue, computed from its budgets), those not yet run on a board
 * marked. A row chosen says what applying it does (the cameras that move,
 * those that no longer fit, the memory split) above a red Apply: the
 * recorder saves it and reboots. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "icons.h"
#include "ui_settings.h"
#include "ui_theme.h"

typedef struct {
    ui_set_t      *s;
    ui_mode_cat_t *cat;
    lv_obj_t      *radio[UI_MODE_ROWS];
    int            sel;                 /* the row chosen, -1 none */
    lv_obj_t      *what, *moves, *dropped, *unverified, *apply, *status;
    lv_timer_t    *poll;                /* while it is being applied */
} mode_page_t;

static const ui_modes_t *MO(void) { return ui_model()->modes; }

enum { MC_PICK = 60, MC_CELL = 100, MC_NAME = 260, MC_MARK = 150 };

static lv_obj_t *cell(lv_obj_t *row, const char *text, int w, lv_color_t c)
{
    lv_obj_t *l = ui_label(row, text, VG_FONT_SM_LV, c);
    lv_obj_set_width(l, UI_PX(w));
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_obj_set_height(l, lv_font_get_line_height(VG_FONT_SM_LV));
    return l;
}

static lv_obj_t *trow(lv_obj_t *table, int h)
{
    lv_obj_t *r = lv_obj_create(table);
    ui_plain(r);
    ui_ring_room(r);
    lv_obj_set_size(r, LV_SIZE_CONTENT, UI_PX(h));
    lv_obj_set_style_min_width(r, LV_PCT(100), 0);
    lv_obj_set_style_pad_hor(r, VG_SPACE_SM, 0);
    lv_obj_set_style_pad_column(r, VG_SPACE_SM, 0);
    lv_obj_set_style_border_color(r, UI_C(LINE), 0);
    lv_obj_set_style_border_side(r, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(r, 1, 0);
    lv_obj_set_layout(r, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    return r;
}

/* A radio button: a ring, and a dot in it when chosen. */
static lv_obj_t *radio(mode_page_t *m, lv_obj_t *box, const char *text, int w)
{
    lv_obj_t *cb = lv_checkbox_create(box);
    lv_checkbox_set_text(cb, text);
    lv_obj_set_width(cb, UI_PX(w));
    lv_obj_set_style_radius(cb, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
    lv_obj_set_style_bg_image_src(cb, NULL, LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_border_color(cb, UI_C(PANEL), LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_border_width(cb, VG_SIZE_FOCUS_RING, LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_outline_color(cb, UI_C(ACCENT), LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_outline_width(cb, VG_SIZE_FOCUS_GAP, LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_outline_pad(cb, 0, LV_PART_INDICATOR | LV_STATE_CHECKED);
    ui_focus_style(cb);
    lv_group_add_obj(ui_set_group(m->s), cb);
    return cb;
}

static void show(lv_obj_t *o, int on)
{
    if (on) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

/* What applying the row chosen would do. */
static void explain(mode_page_t *m)
{
    const ui_mode_row_t *r = m->sel >= 0 ? &m->cat->rows[m->sel] : NULL;
    /* The mode in force again: only to give the zero channel's stream
     * the split it needs. */
    int change = r && (!r->current || m->cat->resplit);
    show(m->what, change);
    show(m->moves, 0);
    show(m->dropped, 0);
    show(m->unverified, change && !r->verified);
    show(lv_obj_get_parent(m->apply), change);
    if (!change) return;
    ui_mode_plan_t p;
    char err[200] = "", t[700];
    if (MO()->plan(r->id, &p, err, sizeof err) < 0) {
        lv_label_set_text_fmt(m->what, LV_SYMBOL_WARNING "  %s cannot run here: %s", r->name, err);
        lv_obj_set_style_text_color(m->what, UI_C(BAD), 0);
        show(lv_obj_get_parent(m->apply), 0);
        return;
    }
    lv_obj_set_style_text_color(m->what, UI_C(WARN), 0);
    if (m->cat->restart && p.os_mb)
        snprintf(t, sizeof t,
                 LV_SYMBOL_WARNING "  Applying %s restarts the recorder: the mode is saved, Linux gets %u MB and "
                                   "the video %u MB of the memory, and the recorder reboots. Nothing is recorded "
                                   "until it is back, about a minute.",
                 r->name, p.os_mb, p.mmz_mb);
    else if (m->cat->restart)
        snprintf(t, sizeof t,
                 LV_SYMBOL_WARNING "  Applying %s restarts the recorder: the mode is saved and the recorder reboots. "
                                   "Nothing is recorded until it is back, about a minute.",
                 r->name);
    else
        snprintf(t, sizeof t,
                 LV_SYMBOL_WARNING "  Applying %s saves it; vigild does not reboot this system, so restart vigild "
                                   "for the new channels.",
                 r->name);
    lv_label_set_text(m->what, t);
    if (p.moved) {
        snprintf(t, sizeof t, "Analog inputs come first: %s.", p.moves);
        lv_label_set_text(m->moves, t);
        show(m->moves, 1);
    }
    if (p.n_dropped) {
        size_t k = (size_t)snprintf(t, sizeof t, LV_SYMBOL_CLOSE "  No room for %s IP camera%s, taken off the "
                                                 "channels (their recordings stay on the disk): ",
                                    p.n_dropped == 1 ? "this" : "these", p.n_dropped == 1 ? "" : "s");
        for (int i = 0; i < p.n_dropped && k < sizeof t; ++i)
            k += (size_t)snprintf(t + k, sizeof t - k, "%s%s", i ? ", " : "", p.dropped[i]);
        lv_label_set_text(m->dropped, t);
        show(m->dropped, 1);
    }
}

static void pick_cb(lv_event_t *e)
{
    mode_page_t *m = lv_event_get_user_data(e);
    lv_obj_t *cb = lv_event_get_target(e);
    for (int i = 0; i < m->cat->n_rows; ++i) {
        if (m->radio[i] == cb) m->sel = i;
        if (m->radio[i]) lv_obj_set_state(m->radio[i], LV_STATE_CHECKED, m->radio[i] == cb);
    }
    explain(m);
    /* What it does and Apply, in sight. */
    lv_obj_scroll_to_view_recursive(m->apply, LV_ANIM_OFF);
}

/* Applying runs away from the UI (the model's worker): its outcome is
 * polled, Apply off meanwhile. */
static void poll_cb(lv_timer_t *t)
{
    mode_page_t *m = lv_timer_get_user_data(t);
    char msg[240] = "";
    int rc = MO()->apply_poll(msg, sizeof msg);
    if (rc == 1) return;
    lv_timer_delete(m->poll);
    m->poll = NULL;
    if (rc < 0) {
        lv_obj_remove_state(m->apply, LV_STATE_DISABLED);
        show(m->status, 0);
        ui_toast(UI_TOAST_BAD, "Not applied: %s", msg);
        return;
    }
    lv_label_set_text(m->status, msg[0] ? msg : LV_SYMBOL_REFRESH "  Saved: the recorder reboots...");
}

static void apply_yes(void *user)
{
    mode_page_t *m = user;
    if (m->sel < 0 || m->poll) return;
    char msg[240] = "";
    if (MO()->apply(m->cat->rows[m->sel].id, msg, sizeof msg) < 0) {
        ui_toast(UI_TOAST_BAD, "Not applied: %s", msg);
        return;
    }
    lv_obj_add_state(m->apply, LV_STATE_DISABLED);
    lv_label_set_text(m->status, LV_SYMBOL_REFRESH "  Applying...");
    lv_obj_set_style_text_color(m->status, UI_C(TEXT2), 0);
    show(m->status, 1);
    m->poll = lv_timer_create(poll_cb, 100, m);
}

static void apply_cb(lv_event_t *e)
{
    mode_page_t *m = lv_event_get_user_data(e);
    if (m->sel < 0) return;
    const ui_mode_row_t *r = &m->cat->rows[m->sel];
    char q[300];
    snprintf(q, sizeof q, "Apply %s? %s", r->name,
             m->cat->restart ? "The recorder reboots; recording stops until it is back." :
                               "The channels change at once.");
    ui_confirm_danger(q, m->cat->restart ? "Apply and reboot" : "Apply", apply_yes, m);
}

void *ui_mode_open(ui_set_t *s, lv_obj_t *pane)
{
    ui_set_hide_actions(s);
    if (!MO() || !MO()->apply_poll) {
        ui_set_note(pane, "This build has no channel modes.", UI_C(TEXT2));
        return NULL;
    }
    mode_page_t *m = calloc(1, sizeof *m);
    ui_mode_cat_t *cat = m ? malloc(sizeof *cat) : NULL;
    if (!cat || MO()->catalogue(cat) < 0) {
        free(cat);
        free(m);
        ui_set_note(pane, "The modes cannot be read.", UI_C(BAD));
        return NULL;
    }
    m->s = s;
    m->cat = cat;
    m->sel = -1;

    lv_obj_t *now = ui_set_section(pane, "Now");
    char cur[96];
    snprintf(cur, sizeof cur, "%s%s", cat->current_name, cat->chosen ? "" : " (the platform's own: none chosen yet)");
    ui_set_info(now, "Mode", cur);

    lv_obj_t *sec = ui_set_section(pane, cat->dvr ? "Channel modes" : "Channels");
    ui_set_note(sec,
                cat->dvr ? "Each row is a mode: how many channels of each kind it runs. Analog inputs are always the "
                           "first channels (CAM1 on), the IP cameras after them. Only the modes this recorder can "
                           "run are listed."
                         : "How many channels the recorder runs, as many as it can decode.",
                UI_C(TEXT2));
    lv_obj_t *table = lv_obj_create(sec);
    ui_plain(table);
    ui_ring_room(table);
    lv_obj_set_size(table, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(table, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(table, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_top(table, VG_SPACE_SM, 0);
    if (cat->dvr) {
        lv_obj_t *h = trow(table, 30);
        cell(h, "", MC_PICK, UI_C(TEXT2));
        for (int c = 0; c < cat->n_cols; ++c) cell(h, cat->cols[c], MC_CELL, UI_C(TEXT2));
        cell(h, "Frame rate", MC_CELL, UI_C(TEXT2));
        cell(h, "", MC_MARK, UI_C(TEXT2));
    }
    for (int i = 0; i < cat->n_rows; ++i) {
        const ui_mode_row_t *r = &cat->rows[i];
        lv_obj_t *row = trow(table, 40);
        m->radio[i] = radio(m, row, cat->dvr ? "" : r->name, cat->dvr ? MC_PICK : MC_NAME);
        if (r->current) {
            lv_obj_add_state(m->radio[i], LV_STATE_CHECKED);
            m->sel = i;
        }
        lv_obj_add_event_cb(m->radio[i], pick_cb, LV_EVENT_VALUE_CHANGED, m);
        for (int c = 0; cat->dvr && c < cat->n_cols; ++c) {
            char n[8] = "";
            if (r->cells[c]) snprintf(n, sizeof n, "%d", r->cells[c]);
            cell(row, n, MC_CELL, UI_C(TEXT));
        }
        if (cat->dvr) {
            /* Past the encoder a row keeps every input at a lower rate
             * (chmode_analog_fps): said in its own colour. */
            char f[12] = "";
            if (r->fps) snprintf(f, sizeof f, "%d fps", r->fps);
            cell(row, f, MC_CELL, r->fps && r->fps < 25 ? UI_C(WARN) : UI_C(TEXT));
        }
        if (r->current) cell(row, "In force", MC_MARK, UI_C(OK));
        else if (r->no_zero) cell(row, "Stream: no room", MC_MARK, UI_C(TEXT2));
        else if (!r->verified) cell(row, "Not verified", MC_MARK, UI_C(TEXT2));
        else cell(row, "", MC_MARK, UI_C(TEXT2));
    }
    if (!cat->n_rows) ui_set_empty(table, "No mode fits this recorder.");

    if (cat->zero_note[0]) ui_set_note(pane, cat->zero_note, UI_C(WARN));
    m->what = ui_set_note(pane, "", UI_C(WARN));
    m->moves = ui_set_note(pane, "", UI_C(TEXT));
    m->dropped = ui_set_note(pane, "", UI_C(BAD));
    m->unverified = ui_set_note(pane, "Not verified: this mode fits what the recorder's chips are rated for, but "
                                      "has not been run on such a board yet.", UI_C(TEXT2));
    lv_obj_t *box = ui_set_hbox(pane);
    lv_obj_set_style_pad_ver(box, VG_SPACE_SM, 0);
    m->apply = ui_set_button(s, box, LV_SYMBOL_REFRESH, cat->restart ? "Apply and reboot" : "Apply");
    lv_obj_set_style_bg_color(m->apply, UI_C(BAD), 0);
    lv_obj_set_style_bg_color(m->apply, lv_color_lighten(UI_C(BAD), LV_OPA_20), LV_STATE_HOVERED);
    lv_obj_set_style_bg_opa(m->apply, LV_OPA_COVER, 0);
    lv_obj_add_event_cb(m->apply, apply_cb, LV_EVENT_CLICKED, m);
    m->status = ui_set_note(pane, "", UI_C(TEXT2));
    show(m->status, 0);
    explain(m);
    return m;
}

void ui_mode_close(void *st)
{
    mode_page_t *m = st;
    if (!m) return;
    if (m->poll) lv_timer_delete(m->poll);      /* the worker finishes alone; its outcome waits */
    free(m->cat);
    free(m);
}
