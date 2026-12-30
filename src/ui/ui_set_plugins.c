/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_set_plugins.c — Network > Plugins (docs/plugins.md): the programs of
 * their own installed on this recorder. Which one, whether it runs, its
 * own settings and states as its plugin.json describes them, who is
 * connected through it (who may: Account > Groups). In the list only
 * while one is installed. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ui_app.h"
#include "ui_i18n.h"
#include "ui_settings.h"
#include "ui_theme.h"

static const ui_mgmt_t *MG(void) { return ui_model()->mgmt; }

typedef struct {
    ui_set_t   *s;
    ui_plugin_t all[UI_PLUGINS];
    int         n, sel;
    lv_obj_t   *state, *on, *who;
    lv_obj_t   *ctl[UI_PLUGIN_FIELDS], *row[UI_PLUGIN_FIELDS];
    lv_timer_t *timer;
    /* the QR code: its modules, drawn by qr_draw */
    uint8_t     qr[UI_QR_MAX * UI_QR_MAX];
    int         qr_n, quiet;            /* quiet: the State row only where something is wrong */
    lv_obj_t   *qr_box, *main;
} page_t;

static char g_last[24], g_want[24];     /* the one shown, kept over a rebuild; the one asked for */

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
    else if (x->type == UI_PLUGIN_NUMBER) snprintf(out, cap, "%d", ui_set_number_get(c));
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

/* What changes by itself: the state, its values, who is connected. */
static void show(page_t *p)
{
    static const char *const names[] = { N_("off"), N_("not installed"), N_("starting..."), N_("offline"), N_("online"),
                                         N_("error") };
    const ui_plugin_t *g = &p->all[p->sel];
    char t[300];
    int l = snprintf(t, sizeof t, "%s%s%s", _(names[g->state]), g->message[0] ? ": " : "", g->message);
    if (g->retry_in && l < (int)sizeof t - 1) {
        t[l++] = ' ';
        snprintf(t + l, sizeof t - (size_t)l, _("(again in %d s)"), g->retry_in);
    }
    lv_label_set_text(p->state, t);
    lv_obj_t *row = lv_obj_get_parent(lv_obj_get_parent(p->state));
    while (lv_obj_get_parent(row) != p->main) row = lv_obj_get_parent(row);
    if (p->quiet && !g->message[0] && g->state != UI_PLUGIN_ERROR && g->state != UI_PLUGIN_MISSING)
        lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_remove_flag(row, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_text_color(p->state,
                                g->state == UI_PLUGIN_ONLINE                                   ? UI_C(OK)
                                : g->state == UI_PLUGIN_OFF || g->state == UI_PLUGIN_STARTING  ? UI_C(TEXT2)
                                : g->state == UI_PLUGIN_OFFLINE                                ? UI_C(WARN)
                                                                                               : UI_C(BAD), 0);
    for (int i = 0; i < g->n_fields; ++i) {
        if (!p->ctl[i]) continue;
        if (g->field[i].type == UI_PLUGIN_QR) {
            int n = MG()->qr ? MG()->qr(g->field[i].value, p->qr) : 0;
            if (n != p->qr_n) lv_obj_set_size(p->qr_box, qr_side(n), qr_side(n));
            p->qr_n = n;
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

static void tick(lv_timer_t *t)
{
    page_t *p = lv_timer_get_user_data(t);
    ui_plugin_t *now = calloc(UI_PLUGINS, sizeof *now);
    if (!now) return;
    int n = MG()->plugins(now, UI_PLUGINS, ui_plugins_lang());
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

/* `user`: the screen, not the page, which discarding its changes frees. */
static void go_pick(void *user)
{
    memcpy(g_last, g_want, sizeof g_last);
    ui_set_reopen(user);
}

static void pick_cb(lv_event_t *e)
{
    page_t *p = lv_event_get_user_data(e);
    int k = (int)lv_dropdown_get_selected(lv_event_get_target(e));
    if (k == p->sel || k >= p->n) return;
    memcpy(g_want, p->all[k].id, sizeof g_want);
    lv_dropdown_set_selected(lv_event_get_target(e), (uint32_t)p->sel);     /* until the changes may go */
    ui_set_ask(p->s, go_pick, p->s);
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
    return MG()->right_user(ui_session_user(), r) != UI_RIGHT_OFF;
}

/* The code on white, dark modules as runs of a line, whatever the theme:
 * a phone reads dark on light. */
static void qr_draw(lv_event_t *e)
{
    const page_t *p = lv_event_get_user_data(e);
    lv_obj_t *o = lv_event_get_current_target(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    if (!p->qr_n) return;
    int px = lv_area_get_width(&a) / (p->qr_n + 8), at = (lv_area_get_width(&a) - px * p->qr_n) / 2;
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.bg_color = lv_color_black();
    for (int y = 0; y < p->qr_n; ++y)
        for (int x = 0, to; x < p->qr_n; x = to + 1) {
            const uint8_t *l = p->qr + y * p->qr_n;
            for (to = x; to < p->qr_n && l[to]; ++to) {}
            if (to == x) continue;
            lv_area_t r = { a.x1 + at + x * px, a.y1 + at + y * px, a.x1 + at + to * px - 1, a.y1 + at + (y + 1) * px - 1 };
            lv_draw_rect(layer, &d, &r);
        }
}

static void qr(page_t *p, lv_obj_t *sect, int i)
{
    lv_obj_t *c = lv_obj_create(sect);
    ui_plain(c);
    lv_obj_set_size(c, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(c, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(c, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_ver(c, VG_SPACE_SM, 0);
    lv_obj_set_style_pad_row(c, VG_SPACE_SM, 0);
    p->qr_box = lv_obj_create(c);
    ui_plain(p->qr_box);
    lv_obj_set_style_bg_opa(p->qr_box, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(p->qr_box, lv_color_white(), 0);
    lv_obj_set_size(p->qr_box, qr_side(0), qr_side(0));
    lv_obj_add_event_cb(p->qr_box, qr_draw, LV_EVENT_DRAW_MAIN_END, p);
    lv_obj_t *t = lv_obj_create(c);
    ui_plain(t);
    lv_obj_set_size(t, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_layout(t, LV_LAYOUT_FLEX);
    lv_obj_set_style_pad_column(t, VG_SPACE_SM, 0);
    ui_label(t, p->all[p->sel].field[i].label, VG_FONT_MD_LV, UI_C(TEXT2));
    p->ctl[i] = ui_label(t, "-", VG_FONT_MD_LV, UI_C(TEXT));
    p->row[i] = c;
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
    for (int i = 0; i < p->n; ++i)
        if (!strcmp(p->all[i].id, g_last)) p->sel = i;
    const ui_plugin_t *g = &p->all[p->sel];
    if (p->n > 1) {
        char t[UI_PLUGINS * 50] = "";
        for (int i = 0, l = 0; i < p->n; ++i)
            l += snprintf(t + l, sizeof t - (size_t)l, "%s%s", i ? "\n" : "", p->all[i].name);
        lv_obj_t *d = ui_set_dropdown(s, ui_set_row(ui_set_section(pane, NULL), _("Plugin"), NULL), t, p->sel, 0);
        lv_obj_add_event_cb(d, pick_cb, LV_EVENT_VALUE_CHANGED, p);
    }
    char head[80];
    snprintf(head, sizeof head, "%s %s", g->name, g->version);
    lv_obj_t *sect = p->main = ui_set_section(pane, head);
    /* A QR code, what one comes to the page for, goes first, the switch
     * under it; its blocks say how each part does. */
    int q = 0;
    while (q < g->n_fields && g->field[q].type != UI_PLUGIN_QR) ++q;
    p->quiet = q < g->n_fields;
    if (p->quiet) qr(p, sect, q);
    else if (g->about[0]) ui_set_note(sect, g->about, UI_C(TEXT2));
    p->on = ui_set_switch(s, ui_set_row(sect, _("Enabled"), NULL), g->enabled);
    p->state = ui_set_info(sect, _("State"), "");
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
    if (!p || !p->n) return 0;
    const ui_plugin_t *g = &p->all[p->sel];
    if (is_on(p->on) != !!g->enabled) return 1;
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
    if (!p || !p->n || !MG()->plugin_save) return 0;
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
    int rc = MG()->plugin_save(g->id, is_on(p->on), n, key, val, field_, sizeof field_, err, sizeof err);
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
    ui_set_reopen(p->s);
    return 0;
}

void ui_plugins_cancel(void *st)
{
    page_t *p = st;
    if (p) ui_set_reopen(p->s);
}

void ui_plugins_close(void *st)
{
    page_t *p = st;
    if (!p) return;
    if (p->timer) lv_timer_delete(p->timer);
    memset(p, 0, sizeof *p);
    free(p);
}
