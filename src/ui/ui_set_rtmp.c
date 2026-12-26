/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_set_rtmp.c — Network > RTMP: the cameras' streams pushed to RTMP
 * servers, YouTube, Twitch, a media server (vigil.yaml's rtmp_push list,
 * docs/rtmp.md).
 *
 * As Network > P2P: a table of the pushes with each one's state,
 * refreshed every second, the selected one's details under it (its
 * server, what it sends, the rate, frames dropped for a slow network),
 * Add, Edit and Remove. Add and Edit open a window with the entry's
 * fields; the stream key is shown as dots and kept when left as it is.
 * Saved through the store, as the API's PUT of /api/v1/config/rtmp_push:
 * vigild starts, stops or restarts only the push changed. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ui_i18n.h"
#include "ui_osk.h"
#include "ui_settings.h"
#include "ui_theme.h"

#define VAL_MAX    256
#define REFRESH_MS 1000

static const ui_mgmt_t *MG(void) { return ui_model()->mgmt; }

static unsigned generation(void)
{
    return ui_model()->config_generation ? ui_model()->config_generation() : 0;
}

typedef struct rtmp_page rtmp_page_t;

typedef struct {
    rtmp_page_t *p;
    int          item;              /* the entry edited, -1 a new one */
    lv_obj_t    *name, *ch, *stream, *url, *key, *audio, *en;
    lv_obj_t    *msg, *osk;
} rtmp_win_t;

struct rtmp_page {
    ui_set_t   *s;
    int         sec, n_fields, n_items;
    char      (*v)[VAL_MAX];        /* n_items x n_fields, as the model gives them */
    unsigned    gen;
    int         sel;
    lv_obj_t   *table, *detail, *edit, *remove;
    lv_obj_t   *row[UI_RTMP_MAX], *state[UI_RTMP_MAX];
    lv_timer_t *timer;
    rtmp_win_t *win;
};

static const char *const k_audio[] = { "camera", "silent", "off" };
#define AUDIO_OPTS "The camera's (AAC)\nSilence\nNone"

static int field_of(int sec, const char *key)
{
    const ui_section_t *s = &ui_model()->sections[sec];
    for (int i = 0; i < s->n_fields; ++i)
        if (!strcmp(s->fields[i].key, key)) return i;
    return -1;
}

static const char *cell(const rtmp_page_t *p, int item, const char *key)
{
    int f = field_of(p->sec, key);
    return f < 0 || item < 0 || item >= p->n_items ? "" : p->v[item * p->n_fields + f];
}

static void rows_free(rtmp_page_t *p)
{
    if (p->v) memset(p->v, 0, (size_t)(p->n_items ? p->n_items : 1) * (size_t)p->n_fields * VAL_MAX);
    free(p->v);
    p->v = NULL;
    p->n_items = 0;
}

static int rows_load(rtmp_page_t *p)
{
    rows_free(p);
    p->gen = generation();
    const ui_section_t *s = &ui_model()->sections[p->sec];
    p->n_fields = s->n_fields;
    p->n_items = ui_model()->item_count(p->sec);
    if (p->n_items > UI_RTMP_MAX) p->n_items = UI_RTMP_MAX;
    p->v = calloc((size_t)(p->n_items ? p->n_items : 1) * (size_t)p->n_fields, VAL_MAX);
    if (!p->v) return -1;
    for (int k = 0; k < p->n_items; ++k)
        for (int f = 0; f < p->n_fields; ++f)
            ui_model()->get_value(p->sec, k, f, p->v[k * p->n_fields + f], VAL_MAX);
    return 0;
}

/* ---- the table ---------------------------------------------------------------------- */

static const ui_rtmp_state_t *state_of(const rtmp_page_t *p, int i, const ui_rtmp_state_t *st, int n)
{
    for (int k = 0; k < n; ++k)
        if (!strcmp(st[k].name, cell(p, i, "name"))) return &st[k];
    return NULL;
}

static void state_text(const ui_rtmp_state_t *s, int enabled, char *out, size_t cap, lv_color_t *c)
{
    *c = UI_C(TEXT2);
    if (!enabled || !s || s->state == UI_RTMP_OFF) {
        snprintf(out, cap, _("off"));
        return;
    }
    switch (s->state) {
    case UI_RTMP_LIVE:
        snprintf(out, cap, _("live, %u kbit/s"), s->kbps);
        *c = UI_C(OK);
        break;
    case UI_RTMP_ERROR:
        if (s->retry_in > 0) snprintf(out, cap, _("again in %d s: %s"), s->retry_in, s->message);
        else snprintf(out, cap, "%s", s->message[0] ? s->message : _("error"));
        *c = UI_C(BAD);
        break;
    case UI_RTMP_WAITING:
        snprintf(out, cap, "%s", s->message[0] ? s->message : _("waiting for the camera"));
        *c = UI_C(WARN);
        break;
    default:
        snprintf(out, cap, _("connecting..."));
        *c = UI_C(WARN);
    }
}

static void bytes_text(long long b, char *out, size_t cap)
{
    if (b >= 1000000000LL) snprintf(out, cap, _("%.1f GB"), (double)b / 1e9);
    else if (b >= 1000000LL) snprintf(out, cap, _("%.1f MB"), (double)b / 1e6);
    else snprintf(out, cap, _("%lld KB"), b / 1000);
}

static void detail_text(rtmp_page_t *p, const ui_rtmp_state_t *st, int n)
{
    if (p->sel < 0) {
        lv_label_set_text(p->detail, "");
        return;
    }
    const ui_rtmp_state_t *s = state_of(p, p->sel, st, n);
    char t[640], sent[24];
    int l = snprintf(t, sizeof t, _("Server: %s"), s && s->server[0] ? s->server : cell(p, p->sel, "url"));
    if (s && s->state == UI_RTMP_LIVE) {
        bytes_text(s->bytes, sent, sizeof sent);
        l += snprintf(t + l, sizeof t - (size_t)l, _("\n%s, sound: %s   Sent %s in %lld min"), s->video, s->audio, sent,
                      s->live_s / 60);
        if (s->dropped && l < (int)sizeof t - 80)
            l += snprintf(t + l, sizeof t - (size_t)l, _("\n%u frames dropped: the network takes the stream more "
                          "slowly than the camera sends it"), s->dropped);
    }
    if (s && s->reconnects && l < (int)sizeof t - 32)
        snprintf(t + l, sizeof t - (size_t)l, _("   Connected again: %u"), s->reconnects);
    lv_label_set_text(p->detail, t);
}

static void states(rtmp_page_t *p)
{
    ui_rtmp_state_t st[UI_RTMP_MAX];
    memset(st, 0, sizeof st);
    int n = MG() && MG()->rtmp_states ? MG()->rtmp_states(st, UI_RTMP_MAX) : 0;
    for (int i = 0; i < p->n_items; ++i) {
        if (!p->state[i]) continue;
        char t[240];
        lv_color_t c;
        state_text(state_of(p, i, st, n), !strcmp(cell(p, i, "enabled"), "1"), t, sizeof t, &c);
        lv_label_set_text(p->state[i], t);
        lv_obj_set_style_text_color(p->state[i], c, 0);
    }
    detail_text(p, st, n);
}

static void enable_if(lv_obj_t *o, int on)
{
    if (on) lv_obj_remove_state(o, LV_STATE_DISABLED);
    else lv_obj_add_state(o, LV_STATE_DISABLED);
}

static void select_row(rtmp_page_t *p, int i)
{
    p->sel = i >= 0 && i < p->n_items ? i : -1;
    for (int k = 0; k < p->n_items; ++k) {
        if (!p->row[k]) continue;
        if (k == p->sel) lv_obj_add_state(p->row[k], LV_STATE_CHECKED);
        else lv_obj_remove_state(p->row[k], LV_STATE_CHECKED);
    }
    enable_if(p->edit, p->sel >= 0);
    enable_if(p->remove, p->sel >= 0);
    states(p);
}

static void row_cb(lv_event_t *e)
{
    rtmp_page_t *p = lv_event_get_user_data(e);
    lv_obj_t *r = lv_event_get_current_target(e);
    for (int i = 0; i < p->n_items; ++i)
        if (p->row[i] == r) select_row(p, i);
}

static lv_obj_t *trow(rtmp_page_t *p, int header)
{
    lv_obj_t *r = header ? lv_obj_create(p->table) : lv_button_create(p->table);
    lv_obj_remove_style_all(r);
    lv_obj_set_size(r, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_ver(r, VG_SPACE_SM, 0);
    lv_obj_set_style_pad_hor(r, VG_SPACE_SM, 0);
    lv_obj_set_style_pad_column(r, VG_SPACE_MD, 0);
    lv_obj_set_style_border_color(r, UI_C(LINE), 0);
    lv_obj_set_style_border_side(r, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(r, 1, 0);
    lv_obj_set_layout(r, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    if (header) {
        ui_inert(r);
        return r;
    }
    lv_obj_set_style_radius(r, VG_RADIUS_SM, 0);
    lv_obj_set_style_bg_color(r, UI_C(HOVER), LV_STATE_HOVERED);
    lv_obj_set_style_bg_opa(r, LV_OPA_COVER, LV_STATE_HOVERED);
    lv_obj_set_style_bg_color(r, UI_C(CARD_HOVER), LV_STATE_CHECKED);
    lv_obj_set_style_bg_opa(r, LV_OPA_COVER, LV_STATE_CHECKED);
    lv_obj_add_style(r, &ui_st_focus, LV_STATE_FOCUSED);
    lv_obj_add_event_cb(r, row_cb, LV_EVENT_CLICKED, p);
    lv_group_add_obj(ui_set_group(p->s), r);
    return r;
}

/* A cell `pct` % of the row wide (0: the rest), one line cut with "...". */
static lv_obj_t *tcell(lv_obj_t *row, const char *text, int pct, lv_color_t c)
{
    lv_obj_t *l = ui_label(row, text, VG_FONT_MD_LV, c);
    if (pct) {
        lv_obj_set_width(l, LV_PCT(pct));
    } else {
        lv_obj_set_width(l, 0);
        lv_obj_set_flex_grow(l, 1);
    }
    lv_obj_set_height(l, lv_font_get_line_height(VG_FONT_MD_LV));
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    return l;
}

/* "3 · Gate" for channel `ch` (1-based): the number, the name when it has one. */
static void channel_text(int ch, char *out, size_t cap)
{
    const ui_chan_t *c = ui_channel(ch - 1);
    if (c && c->name[0]) snprintf(out, cap, "%d \xc2\xb7 %s", ch, c->name);
    else snprintf(out, cap, "%d", ch);
}

static void build(rtmp_page_t *p)
{
    lv_obj_clean(p->table);
    memset(p->row, 0, sizeof p->row);
    memset(p->state, 0, sizeof p->state);
    if (!p->n_items) {
        ui_set_empty(p->table, _("No pushes yet: Add one."));
        select_row(p, -1);
        return;
    }
    lv_obj_t *h = trow(p, 1);
    static const char *const head[] = { N_("Name"), N_("Channel"), N_("State") };
    static const int pct[] = { 22, 22, 0 };
    for (int k = 0; k < 3; ++k) tcell(h, _(head[k]), pct[k], UI_C(TEXT2));
    for (int i = 0; i < p->n_items; ++i) {
        char ch[64];
        channel_text(atoi(cell(p, i, "channel")), ch, sizeof ch);
        if (!strcmp(cell(p, i, "stream"), "sub")) strncat(ch, _(" sub"), sizeof ch - strlen(ch) - 1);
        lv_obj_t *r = p->row[i] = trow(p, 0);
        tcell(r, cell(p, i, "name"), pct[0], UI_C(TEXT));
        tcell(r, ch, pct[1], UI_C(TEXT));
        p->state[i] = tcell(r, "", pct[2], UI_C(TEXT2));
    }
    select_row(p, p->sel < p->n_items ? p->sel : p->n_items - 1);
}

static void tick(lv_timer_t *t)
{
    rtmp_page_t *p = lv_timer_get_user_data(t);
    if (p->win) return;
    if (generation() != p->gen) {
        if (rows_load(p) == 0) build(p);
        return;
    }
    states(p);
}

/* Save the list as `vals` (n items), item k from stored item origin[k]
 * (-1 new); the window's message line, or a toast, says why not. */
static int save_list(rtmp_page_t *p, int n, char (*vals)[VAL_MAX], const int *origin, lv_obj_t *msg)
{
    const ui_section_t *sec = &ui_model()->sections[p->sec];
    const char **v = calloc((size_t)(n ? n : 1) * (size_t)sec->n_fields, sizeof *v);
    if (!v) return -1;
    for (int i = 0; i < n * sec->n_fields; ++i) v[i] = vals[i];
    ui_errors_t errs;
    memset(&errs, 0, sizeof errs);
    ui_save_rc_t rc = ui_model()->save(p->sec, n, v, origin, p->gen, &errs);
    free(v);
    if (rc == UI_SAVE_OK || rc == UI_SAVE_UNSYNCED) {
        ui_toast(rc == UI_SAVE_OK ? UI_TOAST_OK : UI_TOAST_WARN, "%s",
                 rc == UI_SAVE_OK ? TR(S_SAVED) : errs.n ? ui_tm(errs.e[0].msg) : _("Saved, but may not survive a power cut"));
        return 0;
    }
    char why[200];
    const ui_error_t *e = errs.n ? &errs.e[0] : NULL;
    if (rc == UI_SAVE_STALE) snprintf(why, sizeof why, _("Changed elsewhere meanwhile: open it again"));
    else if (e && e->field >= 0) snprintf(why, sizeof why, "%s: %.150s", _(sec->fields[e->field].label), ui_tm(e->msg));
    else snprintf(why, sizeof why, "%.190s", e ? e->msg : _("error"));
    if (msg) {
        lv_label_set_text_fmt(msg, LV_SYMBOL_WARNING "  %s", ui_tm(why));
        lv_obj_set_style_text_color(msg, UI_C(BAD), 0);
    } else {
        ui_toast(UI_TOAST_BAD, _("Not saved: %s"), ui_tm(why));
    }
    return -1;
}

/* ---- the Add / Edit window ---- */

static void win_ta_click_cb(lv_event_t *e)
{
    rtmp_win_t *w = lv_event_get_user_data(e);
    if (!ui_keyboard_in_use() && w->osk) ui_osk_show(w->osk, lv_event_get_target(e), 0);
}

/* Enter from a keyboard: the next field (the on-screen keyboard's OK
 * only closes it). */
static void win_ta_ready_cb(lv_event_t *e)
{
    lv_indev_t *in = lv_indev_active();
    if (!in || lv_indev_get_type(in) != LV_INDEV_TYPE_KEYPAD) return;
    lv_indev_wait_release(in);
    lv_group_focus_next(lv_obj_get_group(lv_event_get_target(e)));
}

static void win_osk_done_cb(lv_event_t *e) { ui_osk_hide(lv_event_get_target(e)); }

static lv_obj_t *win_text(rtmp_win_t *w, lv_obj_t *box, const char *value, int max_len, int password,
                          const char *hint)
{
    lv_obj_t *ta = lv_textarea_create(box);
    lv_textarea_set_one_line(ta, 1);
    lv_textarea_set_max_length(ta, (uint32_t)max_len);
    lv_textarea_set_text(ta, value);
    if (hint) lv_textarea_set_placeholder_text(ta, hint);
    lv_obj_set_width(ta, LV_PCT(100));
    lv_obj_add_event_cb(ta, win_ta_click_cb, LV_EVENT_CLICKED, w);
    lv_obj_add_event_cb(ta, win_ta_ready_cb, LV_EVENT_READY, w);
    ui_focus_style(ta);
    ui_popup_focus_add(ta);
    if (password) ui_popup_focus_add(ui_secret(ta));
    return ta;
}

static void win_free_cb(lv_event_t *e)
{
    rtmp_win_t *w = lv_event_get_user_data(e);
    if (w->p->win == w) w->p->win = NULL;
    free(w);
}

static void win_cancel_cb(lv_event_t *e)
{
    (void)e;
    ui_popup_close();
}

static lv_obj_t *win_dropdown(lv_obj_t *box, const char *opts, int sel)
{
    lv_obj_t *d = lv_dropdown_create(box);
    lv_dropdown_set_options(d, opts);
    lv_dropdown_set_selected(d, (uint32_t)(sel < 0 ? 0 : sel));
    lv_obj_set_width(d, LV_PCT(100));
    ui_focus_style(d);
    ui_popup_focus_add(d);
    return d;
}

static void win_ok_cb(lv_event_t *e)
{
    rtmp_win_t *w = lv_event_get_user_data(e);
    rtmp_page_t *p = w->p;
    const ui_section_t *sec = &ui_model()->sections[p->sec];
    int nf = p->n_fields, n = p->n_items + (w->item < 0), at = w->item < 0 ? n - 1 : w->item;
    char (*v)[VAL_MAX] = calloc((size_t)n * (size_t)nf, VAL_MAX);
    int *origin = calloc((size_t)n, sizeof *origin);
    if (!v || !origin) {
        free(v);
        free(origin);
        return;
    }
    if (p->n_items) memcpy(v, p->v, (size_t)p->n_items * (size_t)nf * VAL_MAX);
    for (int k = 0; k < n; ++k) origin[k] = k < p->n_items ? k : -1;
    if (w->item < 0)
        for (int f = 0; f < nf; ++f) snprintf(v[at * nf + f], VAL_MAX, "%s", sec->fields[f].def ? sec->fields[f].def : "");
    char ch[8];
    snprintf(ch, sizeof ch, "%u", lv_dropdown_get_selected(w->ch) + 1);
    uint32_t au = lv_dropdown_get_selected(w->audio);
    const char *kv[][2] = { { "name", lv_textarea_get_text(w->name) },
                            { "channel", ch },
                            { "stream", lv_dropdown_get_selected(w->stream) ? "sub" : "main" },
                            { "url", lv_textarea_get_text(w->url) },
                            { "key", lv_textarea_get_text(w->key) },
                            { "audio", k_audio[au < 3 ? au : 0] },
                            { "enabled", lv_obj_has_state(w->en, LV_STATE_CHECKED) ? "1" : "0" } };
    for (size_t k = 0; k < sizeof kv / sizeof kv[0]; ++k) {
        int f = field_of(p->sec, kv[k][0]);
        if (f >= 0) snprintf(v[at * nf + f], VAL_MAX, "%s", kv[k][1]);
    }
    int rc = save_list(p, n, v, origin, w->msg);
    memset(v, 0, (size_t)n * (size_t)nf * VAL_MAX);
    free(v);
    free(origin);
    if (rc < 0) return;
    p->sel = at;
    ui_popup_close();
    if (rows_load(p) == 0) build(p);
}

static void window(rtmp_page_t *p, int item)
{
    rtmp_win_t *w = calloc(1, sizeof *w);
    if (!w) return;
    w->p = p;
    w->item = item;
    lv_obj_t *panel = ui_popup_open(NULL, 720);    /* at 100 %: ui_popup_open scales it */
    ui_popup_modal();
    p->win = w;
    lv_obj_set_style_pad_all(panel, VG_SPACE_XL, 0);
    lv_obj_set_style_pad_row(panel, VG_SPACE_MD, 0);
    lv_obj_set_style_border_color(panel, UI_C(ACCENT), 0);
    lv_obj_set_style_text_font(panel, VG_FONT_MD_LV, 0);
    lv_obj_add_event_cb(panel, win_free_cb, LV_EVENT_DELETE, w);
    ui_label(panel, item >= 0 ? _("Edit push") : _("Add push"), VG_FONT_LG_LV, UI_C(TEXT));

    lv_obj_t *sec = ui_set_section(panel, NULL);
    w->name = win_text(w, ui_set_row(sec, _("Name"), NULL), item >= 0 ? cell(p, item, "name") : "", 23, 0, "youtube");
    lv_textarea_set_accepted_chars(w->name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 ._-");
    /* Every channel, as in the other pickers; the configured ones named. */
    int nch = ui_model()->channels > 0 ? ui_model()->channels : 1;
    size_t cap = (size_t)nch * 40 + 1, at = 0;
    char *opts = malloc(cap);
    if (opts) {
        opts[0] = 0;
        for (int c = 1; c <= nch; ++c) {
            char t[40];
            channel_text(c, t, sizeof t);
            at += (size_t)snprintf(opts + at, cap - at, "%s%s", c > 1 ? "\n" : "", t);
        }
    }
    int ch = item >= 0 ? atoi(cell(p, item, "channel")) : 1;
    w->ch = win_dropdown(ui_set_row(sec, _("Channel"), NULL), opts ? opts : "1", ch - 1 < nch ? ch - 1 : 0);
    free(opts);
    w->stream = win_dropdown(ui_set_row(sec, _("Stream"), NULL), _("Main\nSub"),
                             item >= 0 && !strcmp(cell(p, item, "stream"), "sub"));
    w->url = win_text(w, ui_set_row(sec, _("Server"), NULL), item >= 0 ? cell(p, item, "url") : "", 255, 0,
                      "rtmp://a.rtmp.youtube.com/live2");
    /* The key: dots, its stored value "***" (kept unless typed over). */
    w->key = win_text(w, ui_set_row(sec, _("Stream key"), NULL), item >= 0 ? cell(p, item, "key") : "", 255, 1,
                      _("the service's stream key"));
    int au = 0;
    for (int k = 0; item >= 0 && k < 3; ++k)
        if (!strcmp(cell(p, item, "audio"), k_audio[k])) au = k;
    w->audio = win_dropdown(ui_set_row(sec, _("Sound"), NULL), AUDIO_OPTS, au);
    w->en = lv_checkbox_create(ui_set_row(sec, "", NULL));
    lv_checkbox_set_text(w->en, _("Enabled"));
    if (item < 0 || !strcmp(cell(p, item, "enabled"), "1")) lv_obj_add_state(w->en, LV_STATE_CHECKED);
    ui_focus_style(w->en);
    ui_popup_focus_add(w->en);

    w->msg = ui_set_note(panel, "", UI_C(TEXT2));

    lv_obj_t *row = lv_obj_create(panel);
    ui_plain(row);
    ui_ring_room(row);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(row, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, VG_SPACE_MD, 0);
    lv_obj_t *no = ui_btn(row, LV_SYMBOL_CLOSE, TR(S_CANCEL));
    lv_obj_add_event_cb(no, win_cancel_cb, LV_EVENT_CLICKED, w);
    lv_obj_t *ok = ui_btn(row, LV_SYMBOL_OK, _("OK"));
    ui_btn_accent(ok);
    lv_obj_add_event_cb(ok, win_ok_cb, LV_EVENT_CLICKED, w);
    ui_popup_focus(row, ok, LV_GRIDNAV_CTRL_ROLLOVER);
    ui_popup_focus_obj(w->name);

    w->osk = ui_osk_create(lv_obj_get_parent(panel));
    if (w->osk) {
        lv_obj_add_event_cb(w->osk, win_osk_done_cb, LV_EVENT_READY, NULL);
        lv_obj_add_event_cb(w->osk, win_osk_done_cb, LV_EVENT_CANCEL, NULL);
    }
    ui_popup_place(NULL);
}

static void add_cb(lv_event_t *e)
{
    rtmp_page_t *p = lv_event_get_user_data(e);
    if (p->n_items >= UI_RTMP_MAX) {
        ui_toast(UI_TOAST_WARN, _("At most %d pushes"), UI_RTMP_MAX);
        return;
    }
    window(p, -1);
}

static void edit_cb(lv_event_t *e)
{
    rtmp_page_t *p = lv_event_get_user_data(e);
    if (p->sel >= 0) window(p, p->sel);
}

static void remove_yes(void *user)
{
    rtmp_page_t *p = user;
    if (p->sel < 0 || p->sel >= p->n_items) return;
    int nf = p->n_fields, n = p->n_items - 1;
    char (*v)[VAL_MAX] = calloc((size_t)(n ? n : 1) * (size_t)nf, VAL_MAX);
    int *origin = calloc((size_t)(n ? n : 1), sizeof *origin);
    if (v && origin) {
        for (int k = 0, j = 0; k < p->n_items; ++k) {
            if (k == p->sel) continue;
            memcpy(v[j * nf], p->v[k * nf], (size_t)nf * VAL_MAX);
            origin[j++] = k;
        }
        if (save_list(p, n, v, origin, NULL) == 0 && rows_load(p) == 0) build(p);
    }
    if (v) memset(v, 0, (size_t)(n ? n : 1) * (size_t)nf * VAL_MAX);
    free(v);
    free(origin);
}

static void remove_cb(lv_event_t *e)
{
    rtmp_page_t *p = lv_event_get_user_data(e);
    if (p->sel < 0) return;
    char q[160];
    snprintf(q, sizeof q, _("Remove %s? Its stream stops."), cell(p, p->sel, "name"));
    ui_confirm(q, TR(S_REMOVE), remove_yes, p);
}

void *ui_rtmp_open(ui_set_t *s, lv_obj_t *pane)
{
    ui_set_hide_actions(s);
    rtmp_page_t *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->s = s;
    p->sec = ui_set_section_index("rtmp_push");
    if (p->sec < 0 || rows_load(p) < 0) {
        free(p);
        ui_set_note(pane, _("This build has no RTMP settings."), UI_C(WARN));
        return NULL;
    }
    int tls = 0, aac = 0;
    if (MG() && MG()->rtmp_caps) MG()->rtmp_caps(&tls, &aac);
    ui_set_note(pane, _("The cameras' streams to YouTube, Twitch or a media server, as the cameras send them. "
                      "Each takes the upload's bandwidth of its stream."), UI_C(TEXT2));
    if (!tls || !aac)
        ui_set_note(pane, !tls && !aac ? _(LV_SYMBOL_WARNING "  This build has no rtmps:// and no AAC encoder: "
                                         "a camera's G.711 goes as silence.")
                          : !tls     ? _(LV_SYMBOL_WARNING "  This build has no rtmps://.")
                                     : _(LV_SYMBOL_WARNING "  This build has no AAC encoder: a camera's G.711 "
                                                         "goes as silence."), UI_C(WARN));
    p->sel = 0;
    p->table = ui_set_section(pane, NULL);
    lv_obj_set_style_pad_row(p->table, 0, 0);
    p->detail = ui_set_note(pane, "", UI_C(TEXT2));
    lv_obj_t *bar = ui_set_hbox(pane);
    lv_obj_t *add = ui_set_button(s, bar, LV_SYMBOL_PLUS, TR(S_ADD));
    p->edit = ui_set_button(s, bar, LV_SYMBOL_EDIT, TR(S_EDIT));
    p->remove = ui_set_button(s, bar, LV_SYMBOL_TRASH, TR(S_REMOVE));
    lv_obj_add_event_cb(add, add_cb, LV_EVENT_CLICKED, p);
    lv_obj_add_event_cb(p->edit, edit_cb, LV_EVENT_CLICKED, p);
    lv_obj_add_event_cb(p->remove, remove_cb, LV_EVENT_CLICKED, p);
    build(p);
    p->timer = lv_timer_create(tick, REFRESH_MS, p);
    return p;
}

void ui_rtmp_close(void *st)
{
    rtmp_page_t *p = st;
    if (!p) return;
    if (p->win) ui_popup_close();
    lv_timer_delete(p->timer);
    rows_free(p);
    free(p);
}
