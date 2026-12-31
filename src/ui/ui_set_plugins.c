/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_set_plugins.c — Network > Plugins (docs/plugins.md): the programs of
 * their own installed on this recorder: a list, each with its switch and
 * its state, and behind a name its page, its own settings and states as
 * its plugin.json describes them and who is connected through it (who
 * may: Account > Groups). In the menu only while one is installed. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ui_app.h"
#include "ui_i18n.h"
#include "ui_settings.h"
#include "ui_theme.h"

static const ui_mgmt_t *MG(void) { return ui_model()->mgmt; }

/* A QR code: its side and modules, drawn by qr_draw. */
typedef struct {
    int     n;
    uint8_t m[UI_QR_MAX * UI_QR_MAX];
} qr_t;

typedef struct {
    ui_set_t   *s;
    ui_plugin_t all[UI_PLUGINS];
    int         n, sel;                 /* sel: whose page; -1: the list */
    lv_obj_t   *state[UI_PLUGINS], *on[UI_PLUGINS];     /* the list's; a page's state: [0] */
    lv_obj_t   *who, *qr_box;
    lv_obj_t   *ctl[UI_PLUGIN_FIELDS], *row[UI_PLUGIN_FIELDS];
    lv_timer_t *timer;
    qr_t        qr;
} page_t;

static char g_open[24];                 /* whose page the next build is; "": the list */

const char *ui_plugins_lang(void)
{
    for (int i = 0; ui_i18n_code(i); ++i)
        if (!ui_i18n_other(ui_i18n_code(i))) return ui_i18n_code(i);
    return NULL;
}

static int is_on(lv_obj_t *o) { return o && lv_obj_has_state(o, LV_STATE_CHECKED); }

/* Field `f`'s value as its widget has it, a text. */
static void value(const page_t *p, int f, char *out, size_t cap)
{
    const ui_plugin_field_t *x = &p->all[p->sel].field[f];
    lv_obj_t *c = p->ctl[f];
    if (x->type == UI_PLUGIN_BOOL) snprintf(out, cap, "%d", is_on(c));
    else if (x->type == UI_PLUGIN_NUMBER && !x->empty[0]) snprintf(out, cap, "%d", ui_set_number_get(c));
    else if (x->type == UI_PLUGIN_LIST) {
        int k = (int)lv_dropdown_get_selected(c);
        snprintf(out, cap, "%s", k < x->n_opt ? x->opt[k].value : "");
    } else snprintf(out, cap, "%s", lv_textarea_get_text(c));
}

static int setting(const ui_plugin_field_t *x) { return x->type < UI_PLUGIN_STATE; }
static int is_state(const ui_plugin_field_t *x) { return x->type == UI_PLUGIN_STATE || x->type == UI_PLUGIN_QR; }

/* The rows that go with a switch of the plugin's. */
static void follow(page_t *p)
{
    const ui_plugin_t *g = &p->all[p->sel];
    for (int i = 0; i < g->n_fields; ++i) {
        if (!g->field[i].show_if[0] || !p->row[i]) continue;
        for (int k = 0; k < g->n_fields; ++k)
            if (g->field[k].type == UI_PLUGIN_BOOL && !strcmp(g->field[k].key, g->field[i].show_if)) {
                if (is_on(p->ctl[k])) lv_obj_remove_flag(p->row[i], LV_OBJ_FLAG_HIDDEN);
                else lv_obj_add_flag(p->row[i], LV_OBJ_FLAG_HIDDEN);
            }
    }
}

static void follow_cb(lv_event_t *e) { follow(lv_event_get_user_data(e)); }

/* The code's side: whole pixels a module, four modules of margin around. */
static int32_t qr_side(int n)
{
    int m = (n ? n : 21) + 8;
    return LV_MAX(UI_PX(260) / m, 2) * m;
}

static void show_state(lv_obj_t *l, const ui_plugin_t *g)
{
    static const char *const names[] = { N_("off"), N_("not installed"), N_("starting..."), N_("offline"), N_("online"),
                                         N_("error") };
    char t[300];
    int k = snprintf(t, sizeof t, "%s%s%s", _(names[g->state]), g->message[0] ? ": " : "", g->message);
    if (g->retry_in && k < (int)sizeof t - 1) {
        t[k++] = ' ';
        snprintf(t + k, sizeof t - (size_t)k, _("(again in %d s)"), g->retry_in);
    }
    lv_label_set_text(l, t);
    lv_obj_set_style_text_color(l,
                                g->state == UI_PLUGIN_ONLINE                                   ? UI_C(OK)
                                : g->state == UI_PLUGIN_OFF || g->state == UI_PLUGIN_STARTING  ? UI_C(TEXT2)
                                : g->state == UI_PLUGIN_OFFLINE                                ? UI_C(WARN)
                                                                                               : UI_C(BAD), 0);
}

/* What changes by itself: the states, their values, who is connected. */
static void show(page_t *p)
{
    if (p->sel < 0) {
        for (int i = 0; i < p->n; ++i) {
            show_state(p->state[i], &p->all[i]);
            if (p->all[i].enabled) lv_obj_add_state(p->on[i], LV_STATE_CHECKED);
            else lv_obj_remove_state(p->on[i], LV_STATE_CHECKED);
        }
        return;
    }
    const ui_plugin_t *g = &p->all[p->sel];
    show_state(p->state[0], g);
    for (int i = 0; i < g->n_fields; ++i) {
        if (!p->ctl[i]) continue;
        if (g->field[i].type == UI_PLUGIN_QR) {
            int n = MG()->qr ? MG()->qr(g->field[i].value, p->qr.m) : 0;
            if (n != p->qr.n) lv_obj_set_size(p->qr_box, qr_side(n), qr_side(n));
            p->qr.n = n;
            lv_obj_invalidate(p->qr_box);
        }
        if (is_state(&g->field[i]))
            lv_label_set_text(p->ctl[i], g->field[i].value[0] ? g->field[i].value : "-");
        if (g->field[i].type == UI_PLUGIN_BUTTON) {
            if (g->state >= UI_PLUGIN_STARTING && g->state <= UI_PLUGIN_ONLINE)
                lv_obj_remove_state(p->ctl[i], LV_STATE_DISABLED);
            else lv_obj_add_state(p->ctl[i], LV_STATE_DISABLED);
        }
    }
    if (!p->who) return;
    ui_plugin_client_t c[16];
    int n = MG()->plugin_clients ? MG()->plugin_clients(c, 16) : 0;
    char w[16 * 100] = "";
    for (int i = 0, k = 0; i < n && k < (int)sizeof w - 100; ++i) {
        k += snprintf(w + k, sizeof w - (size_t)k, "%s%s  %s  ", i ? "\n" : "", c[i].user, c[i].from);
        k += snprintf(w + k, sizeof w - (size_t)k, ui_tn(c[i].streams, "%d stream", "%d streams"), c[i].streams);
    }
    lv_label_set_text(p->who, n ? w : _("Nobody."));
}

static void refresh(page_t *p)
{
    ui_plugin_t *now = calloc(UI_PLUGINS, sizeof *now);
    if (!now) return;
    int n = MG()->plugins(now, UI_PLUGINS, ui_plugins_lang()), same = n == p->n;
    for (int i = 0; same && i < n; ++i) same = !strcmp(now[i].id, p->all[i].id);
    if (p->sel < 0) {
        if (same) memcpy(p->all, now, sizeof p->all);
        free(now);
        if (same) show(p);
        else ui_set_reopen_later(p->s); /* one came or went */
        return;
    }
    ui_plugin_t *g = &p->all[p->sel];
    for (int i = 0; i < n; ++i) {
        if (strcmp(now[i].id, g->id)) continue;
        g->state = now[i].state;
        g->retry_in = now[i].retry_in;
        memcpy(g->message, now[i].message, sizeof g->message);
        for (int k = 0; k < g->n_fields && k < now[i].n_fields; ++k)
            if (is_state(&g->field[k]) && !strcmp(g->field[k].key, now[i].field[k].key))
                memcpy(g->field[k].value, now[i].field[k].value, sizeof g->field[k].value);
    }
    free(now);
    show(p);
}

static void tick(lv_timer_t *t) { refresh(lv_timer_get_user_data(t)); }

/* `user`: the screen, not the page, which discarding its changes frees. */
static void go_list(void *user)
{
    g_open[0] = 0;
    ui_set_reopen_later(user);
}

static void back_cb(lv_event_t *e)
{
    page_t *p = lv_event_get_user_data(e);
    ui_set_ask(p->s, go_list, p->s);
}

static int at(lv_event_t *e) { return (int)(intptr_t)lv_obj_get_user_data(lv_event_get_current_target(e)); }

static void open_cb(lv_event_t *e)
{
    page_t *p = lv_event_get_user_data(e);
    memcpy(g_open, p->all[at(e)].id, sizeof g_open);
    ui_set_reopen_later(p->s);
}

/* The list's switch: at once, as there is nothing else to save there. */
static void switch_cb(lv_event_t *e)
{
    page_t *p = lv_event_get_user_data(e);
    const ui_plugin_t *g = &p->all[at(e)];
    char field[32] = "", err[160] = "";
    int on = is_on(lv_event_get_current_target(e));
    if (!MG()->plugin_save || MG()->plugin_save(g->id, on, 0, NULL, NULL, field, sizeof field, err, sizeof err) < 0)
        ui_toast(UI_TOAST_BAD, _("Not saved: %s"), ui_tm(err));
    refresh(p);
}

static void press_cb(lv_event_t *e)
{
    page_t *p = lv_event_get_user_data(e);
    lv_obj_t *b = lv_event_get_current_target(e);
    const ui_plugin_t *g = &p->all[p->sel];
    for (int i = 0; i < g->n_fields; ++i) {
        if (p->ctl[i] != b) continue;
        if (MG()->plugin_press && MG()->plugin_press(g->id, g->field[i].key) == 0) ui_toast(UI_TOAST_OK, "%s", _("Sent"));
        else ui_toast(UI_TOAST_BAD, "%s", _("The plugin does not run"));
    }
}

/* May who is at the screen see it? One that names a right of the
 * plugin's takes it (everyone, while the screen asks for no login). */
static int may(const ui_plugin_t *g, const ui_plugin_field_t *x)
{
    char r[48];
    if (!x->right[0] || !ui_login_required() || !MG()->right_user) return 1;
    snprintf(r, sizeof r, "%s.%s", g->id, x->right);
    return MG()->right_user(ui_session_user(), r, x->right_def) != UI_RIGHT_OFF;
}

/* The code on white, dark modules as runs of a line, whatever the theme:
 * a phone reads dark on light. */
static void qr_draw(lv_event_t *e)
{
    const qr_t *q = lv_event_get_user_data(e);
    lv_obj_t *o = lv_event_get_current_target(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    if (!q->n) return;
    int px = lv_area_get_width(&a) / (q->n + 8), at = (lv_area_get_width(&a) - px * q->n) / 2;
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.bg_color = lv_color_black();
    for (int y = 0; y < q->n; ++y)
        for (int x = 0, to; x < q->n; x = to + 1) {
            const uint8_t *l = q->m + y * q->n;
            for (to = x; to < q->n && l[to]; ++to) {}
            if (to == x) continue;
            lv_area_t r = { a.x1 + at + x * px, a.y1 + at + y * px, a.x1 + at + to * px - 1, a.y1 + at + (y + 1) * px - 1 };
            lv_draw_rect(layer, &d, &r);
        }
}

static void qr_free(lv_event_t *e) { free(lv_event_get_user_data(e)); }
static void qr_close(lv_event_t *e)
{
    (void)e;
    ui_popup_close();
}

/* Large over the page, for a phone's camera across the room: three times
 * as wide, or what the screen has. Any click or back closes it. */
static void qr_large(lv_event_t *e)
{
    const qr_t *from = lv_event_get_user_data(e);
    qr_t *q = from->n ? malloc(sizeof *q) : NULL;
    if (!q) return;
    *q = *from;                         /* its own: the page may go first */
    int32_t room = LV_MIN(lv_display_get_horizontal_resolution(NULL), lv_display_get_vertical_resolution(NULL)) - 2 * VG_SPACE_LG;
    int m = q->n + 8;
    int32_t side = LV_MIN(3 * qr_side(q->n), room) / m * m;
    lv_obj_t *panel = ui_popup_open(NULL, 100);
    lv_obj_set_size(panel, side, side);
    lv_obj_set_style_pad_all(panel, 0, 0);
    lv_obj_set_style_border_width(panel, 0, 0);
    lv_obj_set_style_radius(panel, 0, 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(panel, lv_color_white(), 0);
    lv_obj_add_event_cb(panel, qr_draw, LV_EVENT_DRAW_MAIN_END, q);
    lv_obj_add_event_cb(panel, qr_close, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(panel, qr_free, LV_EVENT_DELETE, q);
    lv_obj_center(panel);
}

static lv_obj_t *flex(lv_obj_t *parent, lv_flex_flow_t flow, lv_flex_align_t cross, int32_t gap)
{
    lv_obj_t *c = lv_obj_create(parent);
    ui_plain(c);
    lv_obj_set_size(c, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_layout(c, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(c, flow);
    lv_obj_set_flex_align(c, LV_FLEX_ALIGN_START, cross, cross);
    lv_obj_set_style_pad_gap(c, gap, 0);
    return c;
}

/* The code, its text under its middle; beside them how the plugin does
 * and what it is for. */
static void qr(page_t *p, lv_obj_t *sect, int i)
{
    lv_obj_t *c = flex(sect, LV_FLEX_FLOW_ROW, LV_FLEX_ALIGN_CENTER, VG_SPACE_XL);
    lv_obj_set_width(c, LV_PCT(100));
    lv_obj_set_style_pad_ver(c, VG_SPACE_MD, 0);
    lv_obj_t *l = flex(c, LV_FLEX_FLOW_COLUMN, LV_FLEX_ALIGN_CENTER, VG_SPACE_SM);
    ui_ring_room(l);
    p->qr_box = lv_obj_create(l);
    ui_plain(p->qr_box);
    lv_obj_set_style_bg_opa(p->qr_box, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(p->qr_box, lv_color_white(), 0);
    lv_obj_set_style_radius(p->qr_box, VG_RADIUS_MD, 0);
    lv_obj_set_size(p->qr_box, qr_side(0), qr_side(0));
    lv_obj_add_event_cb(p->qr_box, qr_draw, LV_EVENT_DRAW_MAIN_END, &p->qr);
    lv_obj_add_flag(p->qr_box, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(p->qr_box, qr_large, LV_EVENT_CLICKED, &p->qr);
    lv_group_add_obj(ui_set_group(p->s), p->qr_box);
    ui_focus_style(p->qr_box);
    p->ctl[i] = ui_label(l, "-", VG_FONT_MD_LV, UI_C(TEXT));
    p->row[i] = c;
    lv_obj_t *t = flex(c, LV_FLEX_FLOW_COLUMN, LV_FLEX_ALIGN_START, VG_SPACE_SM);
    lv_obj_set_width(t, 0);
    lv_obj_set_flex_grow(t, 1);
    p->state[0] = ui_label(t, "", VG_FONT_LG_LV, UI_C(TEXT));
    lv_obj_set_width(p->state[0], LV_PCT(100));
    lv_label_set_long_mode(p->state[0], LV_LABEL_LONG_WRAP);
    if (p->all[p->sel].about[0]) ui_set_note(t, p->all[p->sel].about, UI_C(TEXT2));
}

static void field(page_t *p, lv_obj_t *sect, int i)
{
    const ui_plugin_field_t *x = &p->all[p->sel].field[i];
    if (x->type == UI_PLUGIN_STATE) {
        p->ctl[i] = ui_set_info(sect, x->label, "-");
        p->row[i] = lv_obj_get_parent(p->ctl[i]);
        return;
    }
    lv_obj_t *box = ui_set_row(sect, x->type == UI_PLUGIN_BUTTON ? "" : x->label, x->hint[0] ? x->hint : NULL);
    p->row[i] = lv_obj_get_parent(box);
    if (x->type == UI_PLUGIN_BOOL) {
        p->ctl[i] = ui_set_switch(p->s, box, x->value[0] == '1');
        lv_obj_add_event_cb(p->ctl[i], follow_cb, LV_EVENT_VALUE_CHANGED, p);
    } else if (x->type == UI_PLUGIN_NUMBER && x->empty[0]) {
        p->ctl[i] = ui_set_text(p->s, box, x->value, snprintf(NULL, 0, "%d", x->max), 110);
        lv_obj_add_flag(p->ctl[i], LV_OBJ_FLAG_USER_2);         /* numeric keyboard */
        lv_textarea_set_accepted_chars(p->ctl[i], x->min < 0 ? "-0123456789" : "0123456789");
    } else if (x->type == UI_PLUGIN_NUMBER) {
        p->ctl[i] = ui_set_number(p->s, box, atoi(x->value), x->min, x->max);
    } else if (x->type == UI_PLUGIN_LIST) {
        char t[UI_PLUGIN_OPTS * 50] = "";
        int sel = 0, l = 0;
        for (int k = 0; k < x->n_opt; ++k) {
            l += snprintf(t + l, sizeof t - (size_t)l, "%s%s", k ? "\n" : "", x->opt[k].label);
            if (!strcmp(x->opt[k].value, x->value)) sel = k;
        }
        p->ctl[i] = ui_set_dropdown(p->s, box, t, sel, 0);
    } else if (x->type == UI_PLUGIN_BUTTON) {
        p->ctl[i] = ui_set_button(p->s, box, NULL, x->label);
        lv_obj_add_event_cb(p->ctl[i], press_cb, LV_EVENT_CLICKED, p);
    } else if (x->type == UI_PLUGIN_PASSWORD) {
        p->ctl[i] = ui_set_password(p->s, box, x->max, 320);
        lv_textarea_set_text(p->ctl[i], x->value);
    } else {
        p->ctl[i] = ui_set_text(p->s, box, x->value, x->max, 320);
    }
    if (x->empty[0] && lv_obj_check_type(p->ctl[i], &lv_textarea_class)) lv_textarea_set_placeholder_text(p->ctl[i], x->empty);
}

/* A plugin of the list: its name, a way to its page, what it is for under
 * it; its state; its switch. */
static void entry(page_t *p, lv_obj_t *sect, int i)
{
    const ui_plugin_t *g = &p->all[i];
    char v[24];
    lv_obj_t *r = flex(sect, LV_FLEX_FLOW_ROW, LV_FLEX_ALIGN_CENTER, VG_SPACE_LG);
    ui_ring_room(r);
    lv_obj_set_width(r, LV_PCT(100));
    lv_obj_set_style_pad_ver(r, VG_SPACE_XS, 0);
    lv_obj_set_style_border_color(r, UI_C(LINE), 0);
    lv_obj_set_style_border_side(r, LV_BORDER_SIDE_TOP, 0);
    lv_obj_set_style_border_width(r, i ? 1 : 0, 0);
    lv_obj_t *b = flex(r, LV_FLEX_FLOW_COLUMN, LV_FLEX_ALIGN_START, VG_SPACE_XS);
    lv_obj_set_width(b, 0);
    lv_obj_set_flex_grow(b, 1);
    lv_obj_set_style_pad_all(b, VG_SPACE_SM, 0);
    lv_obj_set_style_radius(b, VG_RADIUS_SM, 0);
    lv_obj_set_style_bg_color(b, UI_C(HOVER), LV_STATE_HOVERED);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_STATE_HOVERED);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_user_data(b, (void *)(intptr_t)i);
    lv_obj_add_event_cb(b, open_cb, LV_EVENT_CLICKED, p);
    lv_group_add_obj(ui_set_group(p->s), b);
    ui_focus_style(b);
    lv_obj_t *n = flex(b, LV_FLEX_FLOW_ROW, LV_FLEX_ALIGN_CENTER, VG_SPACE_SM);
    ui_inert(n);                        /* a click is the entry's */
    ui_label(n, g->name, VG_FONT_MD_LV, UI_C(TEXT));
    snprintf(v, sizeof v, "(v%s)", g->version);
    if (g->version[0]) ui_label(n, v, VG_FONT_MD_LV, UI_C(TEXT2));
    ui_label(n, LV_SYMBOL_RIGHT, VG_FONT_SM_LV, UI_C(TEXT2));
    if (g->about[0]) ui_set_note(b, g->about, UI_C(TEXT2));
    p->state[i] = ui_label(r, "", VG_FONT_MD_LV, UI_C(TEXT2));
    lv_obj_set_style_max_width(p->state[i], LV_PCT(40), 0);
    lv_label_set_long_mode(p->state[i], LV_LABEL_LONG_WRAP);
    p->on[i] = ui_set_switch(p->s, r, g->enabled);
    lv_obj_set_user_data(p->on[i], (void *)(intptr_t)i);
    lv_obj_add_event_cb(p->on[i], switch_cb, LV_EVENT_VALUE_CHANGED, p);
}

void *ui_plugins_open(ui_set_t *s, lv_obj_t *pane)
{
    if (!MG() || !MG()->plugins) return NULL;
    page_t *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->s = s;
    p->n = MG()->plugins(p->all, UI_PLUGINS, ui_plugins_lang());
    if (!p->n) {
        ui_set_note(pane, _("No plugins."), UI_C(TEXT2));
        ui_set_hide_actions(s);
        return p;
    }
    p->sel = -1;
    for (int i = 0; i < p->n; ++i)
        if (g_open[0] && !strcmp(p->all[i].id, g_open)) p->sel = i;
    g_open[0] = 0;                      /* come back to from elsewhere: the list */
    if (p->sel < 0) {
        lv_obj_t *l = ui_set_section(pane, NULL);
        for (int i = 0; i < p->n; ++i) entry(p, l, i);
        ui_set_hide_actions(s);
        show(p);
        p->timer = lv_timer_create(tick, 1000, p);
        return p;
    }
    const ui_plugin_t *g = &p->all[p->sel];
    lv_obj_t *head = ui_set_hbox(pane);
    lv_obj_set_style_pad_column(head, VG_SPACE_MD, 0);
    lv_obj_add_event_cb(ui_set_button(s, head, LV_SYMBOL_LEFT, _("Plugins")), back_cb, LV_EVENT_CLICKED, p);
    ui_label(head, g->name, VG_FONT_LG_LV, UI_C(TEXT));
    lv_obj_t *sect = ui_set_section(pane, NULL);
    /* A QR code, what one comes to the page for, goes first. */
    int q = 0;
    while (q < g->n_fields && (g->field[q].type != UI_PLUGIN_QR || !may(g, &g->field[q]))) ++q;
    if (q < g->n_fields) qr(p, sect, q);
    else {
        if (g->about[0]) ui_set_note(sect, g->about, UI_C(TEXT2));
        p->state[0] = ui_set_info(sect, _("State"), "");
    }
    for (int i = 0; i < g->n_fields; ++i) {
        if (i == q || g->field[i].type == UI_PLUGIN_QR || !may(g, &g->field[i])) continue;
        if (g->field[i].type == UI_PLUGIN_BLOCK) sect = ui_set_section(pane, g->field[i].label);
        else field(p, sect, i);
    }
    follow(p);
    if (g->clients) p->who = ui_set_note(ui_set_section(pane, _("Connected")), "", UI_C(TEXT));
    show(p);
    p->timer = lv_timer_create(tick, 1000, p);
    return p;
}

int ui_plugins_dirty(void *st)
{
    const page_t *p = st;
    if (!p || !p->n || p->sel < 0) return 0;
    const ui_plugin_t *g = &p->all[p->sel];
    for (int i = 0; i < g->n_fields; ++i) {
        char v[128];
        if (!setting(&g->field[i]) || !p->ctl[i]) continue;
        value(p, i, v, sizeof v);
        if (strcmp(v, g->field[i].value)) return 1;
    }
    return 0;
}

int ui_plugins_save(void *st)
{
    page_t *p = st;
    if (!p || !p->n || p->sel < 0 || !MG()->plugin_save) return 0;
    ui_plugin_t *g = &p->all[p->sel];
    char v[UI_PLUGIN_FIELDS][128], field_[32] = "", err[160] = "";
    const char *key[UI_PLUGIN_FIELDS], *val[UI_PLUGIN_FIELDS];
    int n = 0;
    for (int i = 0; i < g->n_fields; ++i) {
        if (!setting(&g->field[i]) || !p->ctl[i]) continue;
        value(p, i, v[n], sizeof v[n]);
        key[n] = g->field[i].key;
        val[n] = v[n];
        ++n;
    }
    int rc = MG()->plugin_save(g->id, -1, n, key, val, field_, sizeof field_, err, sizeof err);
    memset(v, 0, sizeof v);
    if (rc < 0) {
        const char *label = "";
        for (int i = 0; i < g->n_fields; ++i)
            if (!strcmp(g->field[i].key, field_)) label = g->field[i].label;
        if (label[0]) ui_toast(UI_TOAST_BAD, "%s: %s", label, ui_tm(err));
        else ui_toast(UI_TOAST_BAD, _("Not saved: %s"), ui_tm(err));
        return -1;
    }
    ui_toast(UI_TOAST_OK, "%s", TR(S_SAVED));
    memcpy(g_open, g->id, sizeof g_open);
    ui_set_reopen(p->s);
    return 0;
}

void ui_plugins_cancel(void *st)
{
    page_t *p = st;
    if (!p) return;
    if (p->n && p->sel >= 0) memcpy(g_open, p->all[p->sel].id, sizeof g_open);
    ui_set_reopen(p->s);
}

void ui_plugins_close(void *st)
{
    page_t *p = st;
    if (!p) return;
    if (p->timer) lv_timer_delete(p->timer);
    memset(p, 0, sizeof *p);
    free(p);
}
