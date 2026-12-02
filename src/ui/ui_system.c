/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_system.c — Operation: what the box is and how it is doing (read-only,
 * refreshed every second: uptime, memory), every channel's state, and the
 * firmware upgrade (ui_set_fwup.c). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "icons.h"
#include "ui_app.h"
#include "ui_layout.h"
#include "ui_logs.h"
#include "ui_settings.h"
#include "ui_theme.h"

#define INFO_MAX 16

typedef struct {
    lv_obj_t *value[INFO_MAX];
    int       n;
    lv_obj_t *panel;
} sys_t;

/* Label and value rows in `panel`; the value labels into `value` (may be NULL). */
static void info_rows(lv_obj_t *panel, const ui_info_t *info, int n, lv_obj_t **value)
{
    for (int i = 0; i < n; ++i) {
        lv_obj_t *r = lv_obj_create(panel);
        ui_plain(r);
        ui_inert(r);
        lv_obj_set_size(r, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_style_pad_ver(r, VG_SPACE_MD, 0);
        lv_obj_set_style_border_color(r, UI_C(LINE), 0);
        lv_obj_set_style_border_side(r, LV_BORDER_SIDE_TOP, 0);
        lv_obj_set_style_border_width(r, i ? 1 : 0, 0);
        lv_obj_set_layout(r, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
        lv_obj_t *k = ui_label(r, info[i].label, VG_FONT_MD_LV, UI_C(TEXT2));
        lv_obj_set_width(k, UI_PX(320));
        lv_obj_t *v = ui_label(r, info[i].value, VG_FONT_MD_LV, UI_C(TEXT));
        lv_obj_set_flex_grow(v, 1);
        lv_label_set_long_mode(v, LV_LABEL_LONG_WRAP);
        if (value) value[i] = v;
    }
}

static lv_obj_t *info_panel(ui_page_t *p)
{
    lv_obj_t *panel = lv_obj_create(p->body);
    ui_plain(panel);
    lv_obj_add_style(panel, &ui_st_panel, 0);
    lv_obj_set_size(panel, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(panel, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(panel, 0, 0);
    return panel;
}

static void sys_fill(sys_t *s)
{
    ui_info_t info[INFO_MAX];
    int n = ui_model()->system_info ? ui_model()->system_info(info, INFO_MAX) : 0;
    for (int i = 0; i < n && i < s->n; ++i) lv_label_set_text(s->value[i], info[i].value);
}

static void sys_tick_cb(lv_timer_t *t)
{
    sys_fill(lv_timer_get_user_data(t));
}

/* ---- Channel info: every channel's state and stream --------------------------------------- */

#define CI_COLS 10
static const char *const k_ci_head[CI_COLS] = { "#", "Name", "State", "Stream", "Codec", "Resolution",
                                                "FPS", "Main stream", "Recording", "Events" };
static const int k_ci_w[CI_COLS] = { 40, 150, 170, 70, 70, 110, 50, 200, 140, 130 };   /* px at 100 % */

/* Column `c`'s width at the UI's size: the table keeps its width at 100 %,
 * what the smaller columns leave going to the texts that run long (the
 * name, the state, the main stream's state). */
static int ci_w(int c)
{
    static const int grow[CI_COLS] = { [1] = 1, [2] = 1, [7] = 1 };
    int sum = 0, scaled = 0, n = 0;
    for (int i = 0; i < CI_COLS; ++i) {
        sum += k_ci_w[i];
        scaled += UI_PX(k_ci_w[i]);
        n += grow[i];
    }
    return UI_PX(k_ci_w[c]) + (grow[c] ? (sum - scaled) / n : 0);
}

typedef struct {
    lv_obj_t *cell[UI_MAX_CHANNELS][CI_COLS];
    int       n;
} ci_t;

static const char *status_word(ui_ch_status_t status, int no_decoder, const char *state)
{
    switch (status) {
    case UI_CH_EMPTY:      return "-";
    case UI_CH_DISABLED:   return "Disabled";
    case UI_CH_CONNECTING: return "Connecting";
    case UI_CH_LIVE:       return no_decoder ? "Live, no decoder" : "Live";
    case UI_CH_NO_VIDEO:   return "No video";
    case UI_CH_OFFLINE:    return "Offline";
    case UI_CH_AUTH:       return "Authentication error";
    case UI_CH_CODEC:      return "Unsupported codec";
    default:               return state[0] ? state : "Error";
    }
}

const char *ui_chan_status_word(const ui_chan_t *st)
{
    return status_word(st->status, st->no_decoder, st->state);
}

static lv_color_t status_color(ui_ch_status_t s)
{
    return s == UI_CH_LIVE ? UI_C(OK) : s == UI_CH_EMPTY || s == UI_CH_DISABLED ? UI_C(TEXT2)
         : s == UI_CH_CONNECTING ? UI_C(WARN) : UI_C(BAD);
}

static void ci_fill(ci_t *ci)
{
    static const char *const ev[UI_EV_N] = { "motion", "human", "face", "vehicle", "line", "intrusion",
                                             "video loss", "tamper", "alarm in", "other", "animal" };
    for (int ch = 0; ch < ci->n; ++ch) {
        const ui_chan_t *st = ui_channel(ch);
        char v[CI_COLS][64];
        int live = st->status == UI_CH_LIVE;
        snprintf(v[0], sizeof v[0], "%d", ch + 1);
        if (st->status == UI_CH_EMPTY) snprintf(v[1], sizeof v[1], "-");
        else ui_chan_title(ch, v[1], sizeof v[1]);
        snprintf(v[2], sizeof v[2], "%s", ui_chan_status_word(st));
        snprintf(v[3], sizeof v[3], "%s", live && st->view[0] ? st->view : "-");
        snprintf(v[4], sizeof v[4], "%s", live && st->codec[0] ? st->codec : "-");
        if (live && st->width) snprintf(v[5], sizeof v[5], "%ux%u", st->width, st->height);
        else snprintf(v[5], sizeof v[5], "-");
        if (live) snprintf(v[6], sizeof v[6], "%u", st->fps);
        else snprintf(v[6], sizeof v[6], "-");
        /* The main stream (the recording's) even while a small tile shows
         * the sub-stream: its failure is said here, not on the tile. */
        int has_main = st->configured && st->status != UI_CH_DISABLED;
        snprintf(v[7], sizeof v[7], "%s", has_main ? status_word(st->main_status, 0, st->main_state) : "-");
        snprintf(v[8], sizeof v[8], "%s", st->rec_state[0] ? st->rec_state : "off");
        v[9][0] = 0;
        for (int b = 0; b < UI_EV_N; ++b)
            if (st->events & (1u << b)) {
                size_t n = strlen(v[9]);
                snprintf(v[9] + n, sizeof v[9] - n, "%s%s", n ? ", " : "", ev[b]);
            }
        if (!v[9][0]) snprintf(v[9], sizeof v[9], "-");
        for (int c = 0; c < CI_COLS; ++c)
            if (strcmp(lv_label_get_text(ci->cell[ch][c]), v[c])) lv_label_set_text(ci->cell[ch][c], v[c]);
        lv_obj_set_style_text_color(ci->cell[ch][2], status_color(st->status), 0);
        lv_obj_set_style_text_color(ci->cell[ch][7], has_main ? status_color(st->main_status) : UI_C(TEXT2), 0);
    }
}

static void ci_tick_cb(lv_timer_t *t) { ci_fill(lv_timer_get_user_data(t)); }

static void ci_close(ui_page_t *p)
{
    lv_timer_t *t = lv_obj_get_user_data(p->body);
    if (t) lv_timer_delete(t);
    lv_free(p->user);
}

static lv_obj_t *ci_row(lv_obj_t *table, int header)
{
    lv_obj_t *r = lv_obj_create(table);
    ui_plain(r);
    ui_inert(r);
    lv_obj_set_size(r, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_ver(r, header ? VG_SPACE_SM : VG_SPACE_XS, 0);
    lv_obj_set_style_border_color(r, UI_C(LINE), 0);
    lv_obj_set_style_border_side(r, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(r, 1, 0);
    lv_obj_set_layout(r, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
    return r;
}

void ui_channel_info_open(void)
{
    ci_t *ci = lv_malloc_zeroed(sizeof *ci);
    if (!ci) return;
    ui_page_t *p = ui_page_push("Channel info");
    if (!p) {
        lv_free(ci);
        return;
    }
    p->user = ci;
    p->on_close = ci_close;
    ci->n = ui_model()->channels < UI_MAX_CHANNELS ? ui_model()->channels : UI_MAX_CHANNELS;
    lv_obj_t *table = info_panel(p);
    lv_obj_set_style_pad_ver(table, VG_SPACE_SM, 0);
    lv_obj_t *r = ci_row(table, 1);
    for (int c = 0; c < CI_COLS; ++c) {
        lv_obj_t *l = ui_label(r, k_ci_head[c], VG_FONT_SM_LV, UI_C(TEXT2));
        lv_obj_set_width(l, ci_w(c));
    }
    for (int ch = 0; ch < ci->n; ++ch) {
        r = ci_row(table, 0);
        for (int c = 0; c < CI_COLS; ++c) {
            lv_obj_t *l = ui_label(r, "", VG_FONT_SM_LV, UI_C(TEXT));
            lv_obj_set_width(l, ci_w(c));
            /* One line, cut with "...": a label wraps unless its height is set. */
            lv_obj_set_height(l, lv_font_get_line_height(VG_FONT_SM_LV));
            lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
            ci->cell[ch][c] = l;
        }
    }
    lv_obj_t *note = ui_label(p->body, "Stream: the camera's stream on the screen (main, or sub in a small tile); "
                                       "state, codec, resolution and FPS are that stream's. Main stream: the one "
                                       "recorded. Events: what the camera reports now, until it says they "
                                       "are over (a moment's, a few seconds).",
                              VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_set_width(note, LV_PCT(100));
    ci_fill(ci);
    lv_obj_set_user_data(p->body, lv_timer_create(ci_tick_cb, 1000, ci));
    ui_page_ready(p);
}

static void channel_info_cb(lv_event_t *e)
{
    (void)e;
    ui_channel_info_open();
}

/* Operation > Information. */
static void *info_open(ui_set_t *st, lv_obj_t *pane)
{
    ui_set_hide_actions(st);
    sys_t *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    lv_obj_t *panel = lv_obj_create(pane);
    ui_plain(panel);
    lv_obj_add_style(panel, &ui_st_panel, 0);
    lv_obj_set_size(panel, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(panel, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(panel, 0, 0);
    lv_obj_set_style_pad_hor(panel, VG_SPACE_LG, 0);
    ui_info_t info[INFO_MAX];
    int n = ui_model()->system_info ? ui_model()->system_info(info, INFO_MAX) : 0;
    info_rows(panel, info, n, s->value);
    s->n = n;
    lv_obj_t *row = ui_set_hbox(pane);
    lv_obj_t *ci = ui_set_button(st, row, LV_SYMBOL_LIST, "Channel info");
    lv_obj_add_event_cb(ci, channel_info_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_set_user_data(panel, lv_timer_create(sys_tick_cb, 1000, s));
    s->panel = panel;
    return s;
}

static void info_close(void *st)
{
    sys_t *s = st;
    if (!s) return;
    lv_timer_t *t = lv_obj_get_user_data(s->panel);
    if (t) lv_timer_delete(t);
    free(s);
}

/* ---- Operation > Bitrate: every channel's streams and what they bring in ------------------- */

#define BR_COLS 5
#define BR_POLL 2000                    /* ms: the core's averages are over 2 s */
static const char *const k_br_head[BR_COLS] = { "#", "Main res", "Sub res", "State", "Bitrate" };
static const int k_br_w[BR_COLS] = { 50, 140, 140, 220, 220 };     /* px at 100 % */

typedef struct {
    lv_obj_t *cell[UI_MAX_CHANNELS][BR_COLS];
    lv_obj_t *total;
    lv_timer_t *timer;
    int       n;
} br_t;

static void res_text(char *out, size_t cap, unsigned w, unsigned h)
{
    if (w && h) snprintf(out, cap, "%ux%u", w, h);
    else snprintf(out, cap, "-");
}

static void kbps_text(char *out, size_t cap, unsigned kbps)
{
    if (kbps >= 1000) snprintf(out, cap, "%u.%02u Mbit/s", kbps / 1000, kbps % 1000 / 10);
    else snprintf(out, cap, "%u kbit/s", kbps);
}

static void br_fill(br_t *b)
{
    unsigned sum = 0;
    for (int ch = 0; ch < b->n; ++ch) {
        const ui_chan_t *st = ui_channel(ch);
        char v[BR_COLS][48];
        int on = st->configured && st->status != UI_CH_EMPTY;
        /* The connection's state: the main stream's (the recorded one). */
        ui_ch_status_t s = on ? st->main_status : UI_CH_EMPTY;
        unsigned kbps = st->main_kbps + st->sub_kbps;
        sum += kbps;
        snprintf(v[0], sizeof v[0], "%d", ch + 1);
        res_text(v[1], sizeof v[1], st->main_w, st->main_h);
        res_text(v[2], sizeof v[2], st->sub_w, st->sub_h);
        snprintf(v[3], sizeof v[3], "%s", s == UI_CH_LIVE ? "Connected" : status_word(s, 0, st->main_state));
        if (on && kbps) kbps_text(v[4], sizeof v[4], kbps);
        else snprintf(v[4], sizeof v[4], "-");
        for (int c = 0; c < BR_COLS; ++c)
            if (strcmp(lv_label_get_text(b->cell[ch][c]), v[c])) lv_label_set_text(b->cell[ch][c], v[c]);
        lv_obj_set_style_text_color(b->cell[ch][3], status_color(s), 0);
    }
    char t[32], line[48];
    kbps_text(t, sizeof t, sum);
    snprintf(line, sizeof line, "In all: %s", t);
    if (strcmp(lv_label_get_text(b->total), line)) lv_label_set_text(b->total, line);
}

static void br_tick_cb(lv_timer_t *t) { br_fill(lv_timer_get_user_data(t)); }

static void *bitrate_open(ui_set_t *st, lv_obj_t *pane)
{
    ui_set_hide_actions(st);
    br_t *b = calloc(1, sizeof *b);
    if (!b) return NULL;
    b->n = ui_model()->channels < UI_MAX_CHANNELS ? ui_model()->channels : UI_MAX_CHANNELS;
    lv_obj_t *table = lv_obj_create(pane);
    ui_plain(table);
    lv_obj_add_style(table, &ui_st_panel, 0);
    lv_obj_set_size(table, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(table, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(table, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(table, 0, 0);
    lv_obj_set_style_pad_hor(table, VG_SPACE_LG, 0);
    lv_obj_set_style_pad_ver(table, VG_SPACE_SM, 0);
    lv_obj_t *r = ci_row(table, 1);
    for (int c = 0; c < BR_COLS; ++c) lv_obj_set_width(ui_label(r, k_br_head[c], VG_FONT_SM_LV, UI_C(TEXT2)), UI_PX(k_br_w[c]));
    for (int ch = 0; ch < b->n; ++ch) {
        r = ci_row(table, 0);
        for (int c = 0; c < BR_COLS; ++c) {
            lv_obj_t *l = ui_label(r, "", VG_FONT_SM_LV, UI_C(TEXT));
            lv_obj_set_width(l, UI_PX(k_br_w[c]));
            lv_obj_set_height(l, lv_font_get_line_height(VG_FONT_SM_LV));
            lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
            b->cell[ch][c] = l;
        }
    }
    b->total = ui_label(pane, "", VG_FONT_MD_LV, UI_C(TEXT));
    br_fill(b);
    b->timer = lv_timer_create(br_tick_cb, BR_POLL, b);
    return b;
}

static void bitrate_close(void *st)
{
    br_t *b = st;
    if (!b) return;
    if (b->timer) lv_timer_delete(b->timer);
    free(b);
}

/* Operation > Logs: the system, alarm and operation logs in one pane
 * (ui_logs.c), the alarms first. */
static void *logs_open(ui_set_t *s, lv_obj_t *pane) { return ui_logs_pane_open(s, pane, UI_LOG_ALARMS); }

static const ui_mgmt_t *MG(void) { return ui_model()->mgmt; }

/* Operation > Maintenance: the scheduled reboot and the hardware
 * watchdog, what they do now (refreshed every second) above their
 * settings (the reboot and watchdog sections). */
typedef struct {
    ui_set_t  *s;
    ui_form_t *reboot, *wd;
    lv_obj_t  *next, *last, *wd_state, *wd_driver;
    lv_timer_t *timer;
} maint_t;

static void set_text(lv_obj_t *l, const char *t)
{
    if (l && strcmp(lv_label_get_text(l), t)) lv_label_set_text(l, t);
}

static void maint_fill(maint_t *m)
{
    ui_maint_t st;
    if (!MG() || !MG()->maint) return;
    MG()->maint(&st);
    char t[64], line[320];
    if (!st.reboot_on) {
        snprintf(line, sizeof line, "None: no reboot is scheduled.");
    } else if (st.reboot_held) {
        ui_set_time_text(st.reboot_held, t, sizeof t);
        snprintf(line, sizeof line, "%s, held: %s. It goes as soon as that ends (2 hours at most).", t,
                 st.reboot_why[0] ? st.reboot_why : "busy");
    } else {
        ui_set_time_text(st.reboot_next, t, sizeof t);
        snprintf(line, sizeof line, "%s", st.reboot_next ? t : "-");
    }
    set_text(m->next, line);
    set_text(m->last, st.reboot_last[0] ? st.reboot_last : "-");
    set_text(m->wd_state, st.wd_state[0] ? st.wd_state : (st.wd_enabled ? "not started" : "off"));
    lv_obj_set_style_text_color(m->wd_state,
                                st.wd_armed && !st.wd_fed ? UI_C(BAD) : st.wd_armed ? UI_C(OK) : UI_C(TEXT2), 0);
    if (st.wd_armed)
        snprintf(line, sizeof line, "%s, %d s%s", st.wd_driver[0] ? st.wd_driver : "/dev/watchdog", st.wd_timeout,
                 st.wd_magic_close ? "" : "; cannot be disarmed");
    else
        snprintf(line, sizeof line, "-");
    set_text(m->wd_driver, line);
}

static void maint_tick_cb(lv_timer_t *t) { maint_fill(lv_timer_get_user_data(t)); }

static void *maint_open(ui_set_t *s, lv_obj_t *pane)
{
    maint_t *m = calloc(1, sizeof *m);
    if (!m) return NULL;
    m->s = s;
    lv_obj_t *now = ui_set_section(pane, "Now");
    m->next = ui_set_info(now, "Next reboot", "");
    m->last = ui_set_info(now, "Last", "");
    m->wd_state = ui_set_info(now, "Watchdog", "");
    m->wd_driver = ui_set_info(now, "Driver", "");
    ui_label(pane, "Scheduled reboot", VG_FONT_LG_LV, UI_C(TEXT));
    m->reboot = ui_set_form(s, pane, "reboot");
    ui_label(pane, "Watchdog", VG_FONT_LG_LV, UI_C(TEXT));
    m->wd = ui_set_form(s, pane, "watchdog");
    maint_fill(m);
    m->timer = lv_timer_create(maint_tick_cb, 1000, m);
    return m;
}

static int maint_dirty(void *st)
{
    maint_t *m = st;
    return m && (ui_form_embed_dirty(m->reboot) || ui_form_embed_dirty(m->wd));
}

static int maint_save(void *st)
{
    maint_t *m = st;
    if (!m) return 0;
    int rc = 0;
    if (ui_form_embed_dirty(m->reboot) && ui_form_embed_save(m->reboot) < 0) rc = -1;
    if (ui_form_embed_dirty(m->wd) && ui_form_embed_save(m->wd) < 0) rc = -1;
    maint_fill(m);
    return rc;
}

static void maint_cancel(void *st)
{
    maint_t *m = st;
    if (!m) return;
    ui_form_embed_reset(m->reboot);
    ui_form_embed_reset(m->wd);
}

static void maint_close(void *st)
{
    maint_t *m = st;
    if (!m) return;
    if (m->timer) lv_timer_delete(m->timer);
    ui_form_embed_free(m->reboot);
    ui_form_embed_free(m->wd);
    free(m);
}

/* Operation's entries, in UI_OPERATION_* order (ui_settings.h). The
 * configuration's three (ui_set_backup.c) check their own permissions:
 * system and users, the accounts being part of it. */
static const ui_set_item_t g_items[] = {
    { "Status", &ui_icon_nav_status, ui_status_open, NULL, NULL, NULL, ui_status_close },
    { "Information", &ui_icon_nav_info, info_open, NULL, NULL, NULL, info_close },
    { "Bitrate", &ui_icon_nav_bitrate, bitrate_open, NULL, NULL, NULL, bitrate_close },
    { "Upgrade", &ui_icon_nav_upgrade, ui_fwup_open, NULL, NULL, NULL, ui_fwup_close },
    { "Maintenance", &ui_icon_nav_schedule, maint_open, maint_dirty, maint_save, maint_cancel, maint_close },
    { "Mode", &ui_icon_nav_encoding, ui_mode_open, NULL, NULL, NULL, ui_mode_close },
    { "Export", &ui_icon_nav_basic, ui_cfg_export_open, NULL, NULL, NULL, ui_cfg_export_close },
    { "Import", &ui_icon_nav_disks, ui_cfg_import_open, NULL, NULL, NULL, ui_cfg_import_close },
    { "Factory reset", &ui_icon_nav_maint, ui_cfg_reset_open, NULL, NULL, NULL, ui_cfg_reset_close },
    { "Logs", &ui_icon_nav_logs, logs_open, NULL, NULL, NULL, ui_logs_pane_close },
};

void ui_system_open(void) { ui_settings_open("Operation", g_items, (int)(sizeof g_items / sizeof g_items[0]), 0); }

void ui_operation_open(int first)
{
    ui_settings_open("Operation", g_items, (int)(sizeof g_items / sizeof g_items[0]), first);
}
