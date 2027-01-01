/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_lapse.c — BACKUP > Timelapse: a camera's days as one short MP4 (the
 * core's lapse.h) written to a USB disk or a share by the backup jobs.
 * Left: the camera, its stream, the days on the calendar (a click a day, a
 * second one the range to it) and the times it starts and ends. Right:
 * the hours of each day, how long it is to be or how fast (each follows
 * the other), what it would be, where it goes. What it would be is looked
 * up by a thread of the model's (ui_vbackup_t.lapse_ask), asked for as
 * the fields change. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "icons.h"
#include "ui_app.h"
#include "ui_calendar.h"
#include "ui_i18n.h"
#include "ui_lapse.h"
#include "ui_settings.h"
#include "ui_theme.h"

#define DESTS     16
#define LEFT_W    UI_PX(336)
#define TICK_MS   250
#define LEN_MAX   1440                  /* s: 24 min, the core's most */
#define SPEED_MAX 1000000

/* What was chosen stays for the next time. */
static struct {
    int       init, ch, stream, year, month, picking_to, from_s, to_s, all_day, a, b, length, speed, by_speed;
    long long from_day, to_day, x_from, x_to;  /* x_: what ui_lapse_preset was given, to the second */
    char      dest[32];
} g;

typedef struct {
    ui_set_t       *s;
    int             chans[64], n;
    lv_obj_t       *cam, *stream, *from_lbl, *to_lbl, *from_ta, *to_ta, *day, *hours, *a_ta, *b_ta, *len_ta, *spd_ta, *info,
                   *dest, *note, *go;
    ui_cal_t       *cal;
    ui_bak_dest_t   d[DESTS];
    int             nd, ticks;
    char            sig[DESTS * 34];
    ui_lapse_t      seen, asked;        /* as the fields were a tick ago; asked for */
    ui_lapse_info_t r;
    lv_timer_t     *timer;
} page_t;

static const ui_vbackup_t *BK(void) { return ui_model()->vbackup; }

static time_t now_s(void) { return ui_model()->now ? ui_model()->now() : time(NULL); }

static long long day_at(int y, int m, int d)
{
    struct tm tm = { .tm_year = y - 1900, .tm_mon = m - 1, .tm_mday = d, .tm_isdst = -1 };
    return (long long)mktime(&tm);
}

static void ymd(long long t, int *y, int *m, int *d)
{
    time_t tt = (time_t)t;
    struct tm tm;
    localtime_r(&tt, &tm);
    *y = tm.tm_year + 1900;
    *m = tm.tm_mon + 1;
    *d = tm.tm_mday;
}

static long ymd_of(long long t)
{
    int y, m, d;
    ymd(t, &y, &m, &d);
    return y * 10000L + m * 100 + d;
}

/* A time of the clock on a day; a day may have 23 or 25 hours. */
static long long clock_on(long long day, int sec)
{
    time_t t = (time_t)day;
    struct tm tm;
    localtime_r(&t, &tm);
    tm.tm_hour = sec / 3600;
    tm.tm_min = sec / 60 % 60;
    tm.tm_sec = 0;
    tm.tm_isdst = -1;
    return (long long)mktime(&tm);
}

static int clock_of(long long at)
{
    time_t t = (time_t)at;
    struct tm tm;
    localtime_r(&t, &tm);
    return tm.tm_hour * 3600 + tm.tm_min * 60;
}

static void state_init(void)
{
    if (g.init) return;
    int y, m, d;
    ymd(now_s(), &y, &m, &d);
    g.init = 1;
    g.year = y;
    g.month = m;
    g.from_day = g.to_day = day_at(y, m, d);
    g.to_s = 23 * 3600 + 59 * 60;
    g.all_day = 1;
    g.a = 8 * 60;
    g.b = 18 * 60;
    g.length = 60;
}

void ui_lapse_preset(int ch, long long from, long long to)
{
    state_init();
    g.ch = ch;
    int y, m, d;
    ymd(from, &y, &m, &d);
    g.year = y;
    g.month = m;
    g.from_day = day_at(y, m, d);
    g.from_s = clock_of(from);
    ymd(to - 1, &y, &m, &d);
    g.to_day = day_at(y, m, d);
    g.to_s = clock_of(to - 1);
    g.x_from = from;
    g.x_to = to;
    g.picking_to = 0;
}

static void hide(lv_obj_t *o, int on)
{
    if (on) lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
}

/* ---- the days ---- */

static int cam_of(const page_t *k)
{
    int i = ui_chan_pick_get(k->cam);
    return i >= 0 && i < k->n ? k->chans[i] : 0;
}

static void cal_build(page_t *k)
{
    uint32_t marked = 0;
    if (BK()->days) BK()->days(1ull << g.ch, g.stream, g.year, g.month, &marked);
    ui_cal_show(k->cal, g.year, g.month);
    ui_cal_marks(k->cal, marked);
    ui_cal_select(k->cal, ymd_of(g.from_day), ymd_of(g.to_day));
    ui_cal_today(k->cal, ymd_of(now_s()));
    char t[48];
    ui_time_date(g.from_day, t, sizeof t);
    lv_label_set_text(k->from_lbl, t);
    ui_time_date(g.to_day, t, sizeof t);
    lv_label_set_text(k->to_lbl, t);
}

static void month_cb(void *user, int y, int m)
{
    g.year = y;
    g.month = m;
    cal_build(user);
}

static void day_cb(void *user, int y, int m, int d)
{
    long long t = day_at(y, m, d);
    if (g.picking_to) {
        if (t < g.from_day) g.to_day = g.from_day, g.from_day = t;
        else g.to_day = t;
        g.picking_to = 0;
    } else {
        g.from_day = g.to_day = t;
        g.picking_to = 1;
    }
    cal_build(user);
}

/* ---- where it goes ---- */

static const ui_bak_dest_t *dest_cur(const page_t *k)
{
    uint32_t i = lv_dropdown_get_selected(k->dest);
    return i < (uint32_t)k->nd ? &k->d[i] : NULL;
}

static void dests_load(page_t *k)
{
    k->nd = BK()->dests ? BK()->dests(k->d, DESTS) : 0;
    char sig[sizeof k->sig] = "-";
    for (int i = 0; i < k->nd; ++i)
        snprintf(sig + strlen(sig), sizeof sig - strlen(sig), "%s%s|", k->d[i].id, k->d[i].usable ? "" : "!");
    if (!strcmp(sig, k->sig)) return;
    snprintf(k->sig, sizeof k->sig, "%s", sig);
    char opts[DESTS * 100] = "", f[24];
    int pick = -1;
    for (int i = 0; i < k->nd; ++i) {
        ui_set_size_text(k->d[i].avail, f, sizeof f);
        snprintf(opts + strlen(opts), sizeof opts - strlen(opts), _("%s%s  (%s, %s free)%s"), i ? "\n" : "", k->d[i].label,
                 k->d[i].fs[0] ? k->d[i].fs : "?", f, !k->d[i].usable ? _(", not usable") : "");
        if (!strcmp(k->d[i].id, g.dest)) pick = i;
    }
    for (int i = 0; i < k->nd && pick < 0; ++i)
        if (k->d[i].usable) pick = i;
    lv_dropdown_set_options(k->dest, k->nd ? opts : _("None"));
    lv_dropdown_set_selected(k->dest, (uint32_t)(pick < 0 ? 0 : pick));
}

/* ---- what it would be ---- */

static void dur_text(double sec, char *out, size_t cap)
{
    long long s = (long long)(sec + 0.5);
    if (s >= 3600) snprintf(out, cap, "%lld:%02lld:%02lld", s / 3600, s / 60 % 60, s % 60);
    else snprintf(out, cap, "%lld:%02lld", s / 60, s % 60);
}

static void info_sync(page_t *k, const char *bad)
{
    char t[320] = "";
    const ui_lapse_info_t *r = &k->r;
    int ok = !bad && r->state == 2, warn = bad || r->state < 0;
    if (bad) snprintf(t, sizeof t, "%s", bad);
    else if (r->state < 0) snprintf(t, sizeof t, "%s", ui_tm(r->why));
    else if (!ok) snprintf(t, sizeof t, "%s", _("Looking up the recordings..."));
    else {
        char a[24], b[24], c[24];
        dur_text(r->recorded_s, a, sizeof a);
        dur_text(r->length_s, b, sizeof b);
        ui_set_size_text(r->bytes, c, sizeof c);
        int o = snprintf(t, sizeof t, _("%s recorded: %s of video, about %s"), a, b, c);
        if (o > 0 && o < (int)sizeof t && r->speed <= r->slowest * 1.05)
            o += snprintf(t + o, sizeof t - (size_t)o, _("\nThis is the slowest: %dx"), (int)(r->speed + 0.5));
        if (o > 0 && o < (int)sizeof t && r->files > 1)
            snprintf(t + o, sizeof t - (size_t)o, _("\nThe video changes format: %d files"), r->files);
    }
    if (strcmp(lv_label_get_text(k->info), t)) lv_label_set_text(k->info, t);
    lv_obj_set_style_text_color(k->info, warn ? UI_C(WARN) : UI_C(TEXT), 0);

    const ui_bak_dest_t *d = dest_cur(k);
    char f[24];
    int fits = d && d->usable && (!ok || r->bytes <= d->avail);
    if (!d) snprintf(t, sizeof t, "%s", _("No USB disk or share: plug in a disk (Storage > Disk Manager mounts it) or "
                                          "set up Network Storage."));
    else if (!d->usable) snprintf(t, sizeof t, LV_SYMBOL_WARNING "  %s", ui_tm(d->why));
    else {
        ui_set_size_text(d->avail, f, sizeof f);
        snprintf(t, sizeof t, _(LV_SYMBOL_WARNING "  Does not fit: %s free"), f);
    }
    hide(k->note, fits);                /* the drop-down says how much is free */
    if (strcmp(lv_label_get_text(k->note), t)) lv_label_set_text(k->note, t);
    if (ok && fits) lv_obj_remove_state(k->go, LV_STATE_DISABLED);
    else lv_obj_add_state(k->go, LV_STATE_DISABLED);
}

/* The fields into `g` and `l`: NULL, or what is wrong with them. */
static const char *fields(page_t *k, ui_lapse_t *l)
{
    static char hint[96];
    memset(l, 0, sizeof *l);
    int ch = cam_of(k), st = (int)lv_dropdown_get_selected(k->stream);
    if (ch != g.ch || st != g.stream) {
        g.ch = ch;
        g.stream = st;
        cal_build(k);
    }
    int day = lv_obj_has_state(k->day, LV_STATE_CHECKED);
    if (day != g.all_day) {
        g.all_day = day;
        hide(k->hours, day);
    }
    int len = ui_set_number_get(k->len_ta), spd = ui_set_number_get(k->spd_ta);
    if (len != g.length) g.length = len, g.by_speed = 0;
    if (spd != g.speed) g.speed = spd, g.by_speed = 1;
    int a = ui_read_clock(lv_textarea_get_text(k->from_ta)), b = ui_read_clock(lv_textarea_get_text(k->to_ta));
    int ha = ui_read_clock(lv_textarea_get_text(k->a_ta)), hb = ui_read_clock(lv_textarea_get_text(k->b_ta));
    if (a < 0 || b < 0 || (!day && (ha < 0 || hb < 0))) {
        char t[24];
        ui_time_hint(0, t, sizeof t);
        snprintf(hint, sizeof hint, _("Type a time as %s"), t);
        return hint;
    }
    g.from_s = a;
    g.to_s = b;
    if (!day) g.a = ha / 60, g.b = hb / 60;
    long long from = clock_on(g.from_day, a), to = clock_on(g.to_day, b) + 60;
    /* The fields show minutes: one left as it was is Playback's mark itself. */
    if (g.x_from && from == g.x_from / 60 * 60) from = g.x_from;
    if (g.x_to && to - 60 == (g.x_to - 1) / 60 * 60) to = g.x_to;
    if (to <= from) return _("The range ends before it starts");
    *l = (ui_lapse_t){ .cam = ch + 1, .stream = st, .from_us = (unsigned long long)from * 1000000,
                       .to_us = (unsigned long long)to * 1000000, .day_a = day ? 0 : g.a, .day_b = day ? 0 : g.b };
    if (g.by_speed) l->speed = spd;
    else l->length_s = len;
    return NULL;
}

static int same(const ui_lapse_t *a, const ui_lapse_t *b)
{
    return a->cam == b->cam && a->stream == b->stream && a->from_us == b->from_us && a->to_us == b->to_us &&
           a->day_a == b->day_a && a->day_b == b->day_b && a->speed == b->speed && a->length_s == b->length_s;
}

static void number_set(lv_obj_t *ta, int v, int *kept)
{
    char t[16];
    if (lv_obj_has_state(ta, LV_STATE_EDITED) || ui_set_number_get(ta) == v) return;
    snprintf(t, sizeof t, "%d", v);
    lv_textarea_set_text(ta, t);
    *kept = ui_set_number_get(ta);
}

static void tick(lv_timer_t *t)
{
    page_t *k = lv_timer_get_user_data(t);
    if (!(k->ticks++ % 12)) dests_load(k);
    const ui_bak_dest_t *d = dest_cur(k);
    if (d) snprintf(g.dest, sizeof g.dest, "%s", d->id);
    ui_lapse_t l;
    const char *bad = fields(k, &l);
    /* asked once the fields rest: not at each digit */
    int rest = same(&l, &k->seen);
    k->seen = l;
    if (!bad && !same(&l, &k->asked)) {
        k->r.state = 1;
        if (rest) {
            k->asked = l;
            BK()->lapse_ask(&l);
        }
    } else if (!bad && k->r.state == 1) {
        BK()->lapse_get(&k->r);
        if (k->r.state == 2) {
            /* the other one follows: how fast for that length, how long at that speed */
            if (g.by_speed) number_set(k->len_ta, (int)(k->r.length_s + 0.5), &g.length);
            else number_set(k->spd_ta, (int)(k->r.speed + 0.5), &g.speed);
        }
    }
    info_sync(k, bad);
}

static void go_cb(lv_event_t *e)
{
    page_t *k = lv_event_get_user_data(e);
    const ui_bak_dest_t *d = dest_cur(k);
    ui_lapse_t l;
    if (!d || !d->usable || k->r.state != 2 || fields(k, &l) || !same(&l, &k->asked)) return;
    char err[200] = "";
    int id = BK()->lapse_start(&l, d->id, ui_session_user(), err, sizeof err);
    if (id <= 0) {
        ui_toast(UI_TOAST_BAD, "%s", err[0] ? ui_tm(err) : _("The backup cannot start"));
        return;
    }
    ui_toast(UI_TOAST_OK, _("Backup %d to %s queued"), id, d->label);
    ui_set_goto(k->s, UI_LAPSE_JOBS_PAGE);
}

/* ---- the page ---- */

static lv_obj_t *column(lv_obj_t *parent)
{
    lv_obj_t *c = lv_obj_create(parent);
    ui_plain(c);
    lv_obj_set_height(c, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(c, VG_SPACE_SM, 0);
    return c;
}

static lv_obj_t *when_row(page_t *k, lv_obj_t *left, const char *word, int32_t w, int sec, lv_obj_t **ta)
{
    lv_obj_t *r = ui_set_hbox(left);
    lv_obj_set_width(ui_label(r, word, VG_FONT_SM_LV, UI_C(TEXT2)), w);
    lv_obj_t *lbl = ui_label(r, "", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_width(lbl, UI_PX(130));
    char hm[24];
    ui_format_min(sec / 60, hm, sizeof hm);
    *ta = ui_set_text(k->s, r, hm, 12, ui_fmt_12h() ? 116 : 92);
    return lbl;
}

void *ui_lapse_page_open(ui_set_t *s, lv_obj_t *pane)
{
    ui_set_hide_actions(s);
    if (!BK() || !BK()->lapse_ask) {
        ui_set_note(pane, _("No recordings to back up here"), UI_C(TEXT2));
        return NULL;
    }
    state_init();
    page_t *k = calloc(1, sizeof *k);
    if (!k) return NULL;
    k->s = s;
    lv_obj_set_flex_flow(pane, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(pane, VG_SPACE_XL, 0);
    lv_obj_t *left = column(pane);
    lv_obj_set_width(left, LEFT_W);
    ui_label(left, _("Camera"), VG_FONT_SM_LV, UI_C(TEXT2));
    k->n = ui_set_channels(k->chans, 64, NULL);
    int sel = 0;
    for (int i = 0; i < k->n; ++i)
        if (k->chans[i] == g.ch) sel = i;
    k->cam = ui_set_chan_pick(s, left, NULL, sel, 0);
    lv_obj_set_width(k->cam, LV_PCT(100));
    k->stream = ui_set_dropdown(s, left, _("Main stream\nSub-stream"), g.stream, 150);
    ui_cal_cb_t cb = { day_cb, month_cb, k };
    k->cal = ui_cal_create(left, ui_set_group(s), 40, 30, &cb);
    lv_obj_set_width(ui_cal_obj(k->cal), LV_PCT(100));
    static const char *const span[] = { N_("From"), N_("To") };
    int32_t w = ui_names_width(44, span, 2);
    k->from_lbl = when_row(k, left, _("From"), w, g.from_s, &k->from_ta);
    k->to_lbl = when_row(k, left, _("To"), w, g.to_s, &k->to_ta);

    lv_obj_t *right = column(pane);
    lv_obj_set_width(right, 0);
    lv_obj_set_flex_grow(right, 1);
    lv_obj_t *sect = ui_set_section(right, _("Timelapse"));
    lv_obj_t *r = ui_set_hbox(ui_set_row(sect, _("All day"), NULL));
    k->day = ui_set_switch(s, r, g.all_day);
    k->hours = ui_set_hbox(r);
    lv_obj_set_width(k->hours, LV_SIZE_CONTENT);
    char hm[24];
    ui_format_min(g.a, hm, sizeof hm);
    k->a_ta = ui_set_text(s, k->hours, hm, 12, ui_fmt_12h() ? 116 : 92);
    ui_label(k->hours, "-", VG_FONT_MD_LV, UI_C(TEXT2));
    ui_format_min(g.b, hm, sizeof hm);
    k->b_ta = ui_set_text(s, k->hours, hm, 12, ui_fmt_12h() ? 116 : 92);
    hide(k->hours, g.all_day);
    k->len_ta = ui_set_number(s, ui_set_row(sect, _("Length, s"), NULL), g.length, 1, LEN_MAX);
    if (g.speed < 1) g.speed = 1;
    k->spd_ta = ui_set_number(s, ui_set_row(sect, _("Speed, x"), NULL), g.speed, 1, SPEED_MAX);
    k->info = ui_set_note(sect, _("Looking up the recordings..."), UI_C(TEXT));
    lv_obj_t *to = ui_set_section(right, _("Copy to"));
    k->dest = ui_set_dropdown(s, to, _("None"), 0, 520);
    lv_obj_set_style_pad_row(to, VG_SPACE_SM, 0);
    k->note = ui_set_note(to, "", UI_C(WARN));
    k->go = ui_set_button(s, to, LV_SYMBOL_DOWNLOAD, _("Back up"));
    ui_btn_accent(k->go);
    lv_obj_add_state(k->go, LV_STATE_DISABLED);
    lv_obj_add_event_cb(k->go, go_cb, LV_EVENT_CLICKED, k);
    cal_build(k);
    k->timer = lv_timer_create(tick, TICK_MS, k);
    tick(k->timer);
    return k;
}

void ui_lapse_page_close(void *st)
{
    page_t *k = st;
    if (!k) return;
    lv_timer_delete(k->timer);
    free(k);
}
