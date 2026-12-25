/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_backup.c — BACKUP (docs/ui.md, "Backup"): find recordings and copy
 * them to a USB disk or a share.
 *
 *   Search   left, what to look for: cameras, stream, all recordings or
 *            only events (of a type), the days on a calendar that marks
 *            the days with video, the hours. Right, what was found: one
 *            row per segment (record.block: camera, start, end, length,
 *            size, kind: continuous, or the events) to tick, each one a
 *            file of its own, the total, the destination with its free room
 *            (a warning when it does not fit), the file layout, what
 *            happens to gaps, unmounting when done; Back up.
 *   Jobs     the backups vigild runs (bak_jobs.h), newest first: progress
 *            of the whole and of the file being written, speed, time
 *            left, Cancel; once done, the files and Unmount (safe to
 *            remove). They run in vigild, not in the page: leaving it
 *            leaves them running, and the page opens on them again.
 *
 * What the search found stays (in this file, on the UI thread) while
 * vigild runs: a look at Jobs and back finds it as it was. The live
 * view's context menu backs up the last minutes of one camera to the
 * first destination offered (ui_vbackup_quick); disks and shares that
 * recording uses are never offered (mgmt_backup.h).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "icons.h"
#include "ui_app.h"
#include "ui_calendar.h"
#include "ui_i18n.h"
#include "ui_settings.h"
#include "ui_theme.h"

#define FOUND_MAX  150              /* rows shown: widgets on a small heap */
#define DESTS      16
#define FILES_SHOWN 10
#define LEFT_W     UI_PX(336)
#define TICK_MS    500
#define DEST_MS    3000
#define LIST_H     UI_PX(264)      /* the results at least; more where the page has room */

enum { PAGE_SEARCH, PAGE_JOBS };

static const ui_vbackup_t *BK(void) { return ui_model()->vbackup; }

static const char *const EV_NAMES[UI_BAK_EV_TYPES] = { "",          N_("Motion"),      N_("Human"),  N_("Face"),
                                                       N_("Vehicle"),   N_("Line crossing"), N_("Intrusion"), N_("Video loss"),
                                                       N_("Tamper"),    N_("Alarm input"), N_("Other"), N_("Disk"),
                                                       N_("Plate"),     N_("Animal"),      N_("Loitering") };

/* ---- what the search had ---------------------------------------------------------------------- */

static struct {
    int          init;
    uint64_t     cams;              /* bit cam-1 */
    int          stream, type;      /* type: 0 every recording, 1 any event, k a type (k-1) */
    int          year, month;       /* the calendar's */
    long long    from_day, to_day;  /* local midnights */
    int          picking_to;        /* the next day clicked ends the range */
    char         from_hm[8], to_hm[8];
    int          searched, found, n;
    ui_bak_row_t rows[FOUND_MAX];
    unsigned char sel[FOUND_MAX];
    int          layout, gaps, eject, split;
    char         dest[32];
} g;

/* Split: the menu's sizes, MiB (0: auto, under 4 GiB on vfat). */
static const unsigned SPLITS[] = { 0, 512, 1024, 2048 };

static time_t now_s(void) { return ui_model()->now ? ui_model()->now() : time(NULL); }

static long long midnight(time_t t)
{
    struct tm tm;
    localtime_r(&t, &tm);
    tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
    tm.tm_isdst = -1;
    return (long long)mktime(&tm);
}

static long long day_at(int y, int m, int d)
{
    struct tm tm = { .tm_year = y - 1900, .tm_mon = m - 1, .tm_mday = d, .tm_isdst = -1 };
    return (long long)mktime(&tm);
}

static void state_init(void)
{
    if (g.init) return;
    g.init = 1;
    time_t t = now_s();
    struct tm tm;
    localtime_r(&t, &tm);
    g.year = tm.tm_year + 1900;
    g.month = tm.tm_mon + 1;
    g.from_day = g.to_day = midnight(t);
    snprintf(g.from_hm, sizeof g.from_hm, "00:00");
    snprintf(g.to_hm, sizeof g.to_hm, "23:59");
    for (int i = 0; i < ui_model()->channels && i < UI_REC_CAMS; ++i) {
        const ui_chan_t *c = ui_channel(i);
        if (c && c->configured) g.cams |= 1ull << i;
    }
}

/* "HH:MM" -> seconds into the day; -1 when it is not a time. */
static int hm_parse(const char *s)
{
    int h, m;
    char tail;
    if (sscanf(s, "%d:%d%c", &h, &m, &tail) != 2 || h < 0 || h > 23 || m < 0 || m > 59) return -1;
    return h * 3600 + m * 60;
}

static unsigned events_of(int type)
{
    if (type <= 0) return 0;
    if (type == 1) return ((1u << UI_BAK_EV_TYPES) - 1) & ~1u;
    return 1u << (type - 1);
}

static void date_text(long long t, char *out, size_t cap)
{
    time_t tt = (time_t)t;
    struct tm tm;
    localtime_r(&tt, &tm);
    char dt[48];
    ui_format_datetime(&tm, 0, dt, sizeof dt);
    char *sp = strstr(dt, "  ");
    if (sp) *sp = 0;
    snprintf(out, cap, "%s", dt);
}

/* The date and the time of `us`, apart ("2026-11-26", "14:32:05"). */
static void when_text(unsigned long long us, char *date, size_t dcap, char *tod, size_t tcap)
{
    time_t t = (time_t)(us / 1000000);
    struct tm tm;
    localtime_r(&t, &tm);
    char dt[48];
    ui_format_datetime(&tm, 1, dt, sizeof dt);
    char *sp = strstr(dt, "  ");
    if (sp) {
        *sp = 0;
        snprintf(tod, tcap, "%s", sp + 2);
    } else {
        snprintf(tod, tcap, "%s", dt);
    }
    snprintf(date, dcap, "%s", dt);
}

static void dur_text(long long s, char *out, size_t cap)
{
    if (s < 0) s = 0;
    if (s >= 3600) snprintf(out, cap, "%lld:%02lld:%02lld", s / 3600, s / 60 % 60, s % 60);
    else snprintf(out, cap, "%lld:%02lld", s / 60, s % 60);
}

static void cam_text(int cam, char *out, size_t cap)
{
    const ui_chan_t *c = ui_channel(cam - 1);
    if (c && c->name[0]) snprintf(out, cap, "CAM %d  %s", cam, c->name);
    else snprintf(out, cap, "CAM %d", cam);
}

/* ---- Search ----------------------------------------------------------------------------------- */

typedef struct {
    ui_set_t     *s;
    lv_obj_t     *chips, *chip[UI_REC_CAMS + 1];
    int           chip_cam[UI_REC_CAMS + 1], n_chips;
    lv_obj_t     *stream_dd, *type_dd;
    ui_cal_t     *cal;
    lv_obj_t     *from_lbl, *to_lbl, *from_ta, *to_ta;
    lv_obj_t     *found, *list, *selall, *sum, *dest_dd, *dest_note, *layout_dd, *gaps_dd, *split_dd, *eject_sw, *go;
    lv_obj_t     *row[FOUND_MAX], *mark[FOUND_MAX];
    ui_bak_dest_t d[DESTS];
    int           nd;
    char          dest_sig[DESTS * 34];
    lv_timer_t   *timer;
} search_t;

static void results_build(search_t *k);
static void summary_sync(search_t *k);

static lv_obj_t *box(lv_obj_t *parent, lv_flex_flow_t flow)
{
    lv_obj_t *b = lv_obj_create(parent);
    ui_plain(b);
    ui_ring_room(b);
    lv_obj_set_size(b, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(b, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(b, flow);
    lv_obj_set_style_pad_row(b, VG_SPACE_SM, 0);
    lv_obj_set_style_pad_column(b, VG_SPACE_SM, 0);
    if (flow == LV_FLEX_FLOW_ROW || flow == LV_FLEX_FLOW_ROW_WRAP)
        lv_obj_set_flex_align(b, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    return b;
}

static lv_obj_t *small(lv_obj_t *parent, const char *text, lv_color_t c)
{
    return ui_label(parent, text, VG_FONT_SM_LV, c);
}

/* One line, cut at `w` (px at 100 %). */
static lv_obj_t *cell_f(lv_obj_t *row, const char *text, int w, lv_color_t c, const lv_font_t *f)
{
    lv_obj_t *l = ui_label(row, text, f, c);
    lv_obj_set_size(l, UI_PX(w), lv_font_get_line_height(f));
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    return l;
}

static lv_obj_t *cell(lv_obj_t *row, const char *text, int w, lv_color_t c)
{
    return cell_f(row, text, w, c, VG_FONT_MD_LV);
}

/* A button that stays lit while chosen (cameras, days, rows). */
static void lit_when_checked(lv_obj_t *b)
{
    lv_obj_set_style_bg_color(b, UI_C(ACCENT), LV_STATE_CHECKED);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_STATE_CHECKED);
}

/* -- cameras -- */

static void chips_sync(search_t *k)
{
    uint64_t all = 0;
    for (int i = 1; i < k->n_chips; ++i) {
        all |= 1ull << (k->chip_cam[i] - 1);
        if (g.cams & (1ull << (k->chip_cam[i] - 1))) lv_obj_add_state(k->chip[i], LV_STATE_CHECKED);
        else lv_obj_remove_state(k->chip[i], LV_STATE_CHECKED);
    }
    if (all && (g.cams & all) == all) lv_obj_add_state(k->chip[0], LV_STATE_CHECKED);
    else lv_obj_remove_state(k->chip[0], LV_STATE_CHECKED);
}

static void cal_build(search_t *k);

static void chip_cb(lv_event_t *e)
{
    search_t *k = lv_event_get_user_data(e);
    lv_obj_t *b = lv_event_get_target(e);
    uint64_t all = 0;
    for (int i = 1; i < k->n_chips; ++i) all |= 1ull << (k->chip_cam[i] - 1);
    for (int i = 0; i < k->n_chips; ++i)
        if (k->chip[i] == b) {
            if (!i) g.cams = (g.cams & all) == all ? 0 : all;
            else g.cams ^= 1ull << (k->chip_cam[i] - 1);
        }
    chips_sync(k);
    cal_build(k);
}

/* -- the calendar -- */

static void range_sync(search_t *k)
{
    char a[48], b[48];
    date_text(g.from_day, a, sizeof a);
    date_text(g.to_day, b, sizeof b);
    lv_label_set_text(k->from_lbl, a);
    lv_label_set_text(k->to_lbl, b);
}

static long ymd_of(long long t)
{
    time_t tt = (time_t)t;
    struct tm tm;
    localtime_r(&tt, &tm);
    return (long)(tm.tm_year + 1900) * 10000 + (tm.tm_mon + 1) * 100 + tm.tm_mday;
}

/* The month shown (ui_calendar.c): the days with video of the cameras
 * chosen, the range lit, today. */
static void cal_build(search_t *k)
{
    uint32_t marked = 0;
    if (BK() && BK()->days && g.cams) BK()->days(g.cams, g.stream, g.year, g.month, &marked);
    ui_cal_show(k->cal, g.year, g.month);
    ui_cal_marks(k->cal, marked);
    ui_cal_select(k->cal, ymd_of(g.from_day), ymd_of(g.to_day));
    ui_cal_today(k->cal, ymd_of(midnight(now_s())));
    range_sync(k);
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
    /* The first click: that day; the second: the range to it. */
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

/* -- searching -- */

static void search_cb(lv_event_t *e)
{
    search_t *k = lv_event_get_user_data(e);
    snprintf(g.from_hm, sizeof g.from_hm, "%s", lv_textarea_get_text(k->from_ta));
    snprintf(g.to_hm, sizeof g.to_hm, "%s", lv_textarea_get_text(k->to_ta));
    g.stream = (int)lv_dropdown_get_selected(k->stream_dd);
    g.type = (int)lv_dropdown_get_selected(k->type_dd);
    g.picking_to = 0;
    int a = hm_parse(g.from_hm), b = hm_parse(g.to_hm);
    if (a < 0 || b < 0) {
        ui_toast(UI_TOAST_WARN, _("A time is HH:MM, 00:00 to 23:59"));
        return;
    }
    if (!g.cams) {
        ui_toast(UI_TOAST_WARN, _("Choose a camera first"));
        return;
    }
    long long from = g.from_day + a, to = g.to_day + b + 60;
    if (to <= from) {
        ui_toast(UI_TOAST_WARN, _("The range ends before it starts"));
        return;
    }
    ui_bak_row_t *rows = malloc(FOUND_MAX * sizeof *rows);
    int n = rows ? BK()->search(g.cams, g.stream, (unsigned long long)from * 1000000,
                                (unsigned long long)to * 1000000, events_of(g.type), rows, FOUND_MAX)
                 : -1;
    g.searched = 1;
    g.found = n;
    g.n = n < 0 ? 0 : n < FOUND_MAX ? n : FOUND_MAX;
    if (g.n) memcpy(g.rows, rows, (size_t)g.n * sizeof *rows);
    /* Everything found is chosen to begin with. */
    memset(g.sel, 1, sizeof g.sel);
    free(rows);
    results_build(k);
}

/* -- the results -- */

static void row_sync(search_t *k, int i)
{
    if (g.sel[i]) lv_obj_add_state(k->row[i], LV_STATE_CHECKED);
    else lv_obj_remove_state(k->row[i], LV_STATE_CHECKED);
    lv_label_set_text(k->mark[i], g.sel[i] ? LV_SYMBOL_OK : "");
}

static void row_cb(lv_event_t *e)
{
    search_t *k = lv_event_get_user_data(e);
    lv_obj_t *b = lv_event_get_target(e);
    for (int i = 0; i < g.n; ++i)
        if (k->row[i] == b) {
            g.sel[i] = !g.sel[i];
            row_sync(k, i);
        }
    summary_sync(k);
}

static void selall_cb(lv_event_t *e)
{
    search_t *k = lv_event_get_user_data(e);
    int all = 1;
    for (int i = 0; i < g.n; ++i) all &= g.sel[i];
    for (int i = 0; i < g.n; ++i) {
        g.sel[i] = !all;
        row_sync(k, i);
    }
    summary_sync(k);
}

static unsigned long long chosen_bytes(int *n)
{
    unsigned long long b = 0;
    int c = 0;
    for (int i = 0; i < g.n; ++i)
        if (g.sel[i]) {
            b += g.rows[i].bytes;
            ++c;
        }
    if (n) *n = c;
    return b;
}

static const ui_bak_dest_t *dest_cur(search_t *k)
{
    if (!k->nd) return NULL;
    uint32_t i = lv_dropdown_get_selected(k->dest_dd);
    return i < (uint32_t)k->nd ? &k->d[i] : NULL;
}

static int is_disk(const ui_bak_dest_t *d) { return d && d->removable && strncmp(d->id, "nas:", 4) && strcmp(d->id, "dir"); }

static void summary_sync(search_t *k)
{
    int n;
    unsigned long long b = chosen_bytes(&n);
    char t[24], f[24];
    ui_set_size_text(b, t, sizeof t);
    lv_label_set_text_fmt(k->sum, _("%d of %d chosen, about %s"), n, g.n, t);
    int all = g.n > 0;
    for (int i = 0; i < g.n; ++i) all &= g.sel[i];
    lv_label_set_text(ui_btn_label(k->selall), all ? _("Choose none") : _("Choose all"));
    const ui_bak_dest_t *d = dest_cur(k);
    if (!d) {
        lv_label_set_text(k->dest_note, _("No USB disk or share: plug in a disk (Storage > Disk Manager mounts it) or "
                                        "set up Network Storage."));
        lv_obj_set_style_text_color(k->dest_note, UI_C(WARN), 0);
    } else if (!d->usable) {
        lv_label_set_text_fmt(k->dest_note, LV_SYMBOL_WARNING "  %s", ui_tm(d->why));
        lv_obj_set_style_text_color(k->dest_note, UI_C(BAD), 0);
    } else if (b > d->avail) {
        ui_set_size_text(d->avail, f, sizeof f);
        lv_label_set_text_fmt(k->dest_note, _(LV_SYMBOL_WARNING "  Does not fit: about %s chosen, %s free"), t, f);
        lv_obj_set_style_text_color(k->dest_note, UI_C(BAD), 0);
    } else {
        ui_set_size_text(d->avail, f, sizeof f);
        char extra[160] = "";
        if (!strcmp(d->fs, "vfat")) snprintf(extra, sizeof extra, _("; vfat: files over 4 GB are split"));
        lv_label_set_text_fmt(k->dest_note, _("%s free, about %s needed%s"), f, t, extra);
        lv_obj_set_style_text_color(k->dest_note, UI_C(TEXT2), 0);
    }
    if (is_disk(d)) lv_obj_remove_state(k->eject_sw, LV_STATE_DISABLED);
    else {
        lv_obj_add_state(k->eject_sw, LV_STATE_DISABLED);
        lv_obj_remove_state(k->eject_sw, LV_STATE_CHECKED);
    }
    int can = n && d && d->usable && b <= d->avail;
    if (can) lv_obj_remove_state(k->go, LV_STATE_DISABLED);
    else lv_obj_add_state(k->go, LV_STATE_DISABLED);
}

static void results_build(search_t *k)
{
    lv_obj_clean(k->list);
    memset(k->row, 0, sizeof k->row);
    char msg[160] = "";
    if (!BK()->available || !BK()->available()) snprintf(msg, sizeof msg, _("No recordings to back up here yet."));
    else if (!g.searched) snprintf(msg, sizeof msg, _("Choose cameras and days, then Search."));
    else if (g.found < 0) snprintf(msg, sizeof msg, _("The recordings cannot be searched now."));
    else if (!g.found) snprintf(msg, sizeof msg, _("Nothing recorded then."));
    if (msg[0]) {
        lv_obj_t *l = ui_label(k->list, ui_tm(msg), VG_FONT_MD_LV, UI_C(TEXT2));
        lv_obj_set_style_pad_all(l, VG_SPACE_MD, 0);
        lv_label_set_text(k->found, _("Results"));
    } else {
        unsigned long long all = 0;
        for (int i = 0; i < g.n; ++i) all += g.rows[i].bytes;
        char t[24];
        ui_set_size_text(all, t, sizeof t);
        if (g.found > g.n)
            lv_label_set_text_fmt(k->found, _("Results: the first %d of %d segments, about %s"), g.n, g.found, t);
        else lv_label_set_text_fmt(k->found, ui_tn(g.n, "Results: %d segment, about %s", "Results: %d segments, about %s"), g.n, t);
    }
    /* The lengths' column as wide as the longest ("24:00:00"), at every
     * UI size: the small fonts are a little larger than the scale. */
    lv_point_t dz;
    lv_text_get_size(&dz, "24:00:00", ui_tnum_font(VG_FONT_SM_LV), 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    int dur_w = LV_MAX(60, (dz.x + 1) * 100 / ui_scale_pct);
    char prev[48] = "";
    for (int i = 0; i < g.n; ++i) {
        const ui_bak_row_t *r = &g.rows[i];
        lv_obj_t *b = ui_btn(k->list, NULL, NULL);
        lv_obj_delete(ui_btn_label(b));
        lv_obj_set_size(b, LV_PCT(100), UI_PX(36));
        lv_obj_set_style_radius(b, 0, 0);
        lv_obj_set_style_pad_hor(b, VG_SPACE_SM, 0);
        lv_obj_set_style_pad_column(b, VG_SPACE_SM, 0);
        lv_obj_set_layout(b, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(b, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(b, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_bg_color(b, UI_C(PANEL2), LV_STATE_CHECKED);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_STATE_CHECKED);
        lv_obj_set_style_border_width(b, 0, LV_STATE_CHECKED);
        lv_obj_add_event_cb(b, row_cb, LV_EVENT_CLICKED, k);
        k->row[i] = b;
        k->mark[i] = cell(b, "", 20, UI_C(ACCENT));
        char cam[48], date[48], a[48], z[48], dz[48], len[32], sz[24];
        cam_text(r->cam, cam, sizeof cam);
        if (r->stream) snprintf(cam + strlen(cam), sizeof cam - strlen(cam), _(" (sub)"));
        cell(b, cam, 124, UI_C(TEXT));
        when_text(r->from_us, date, sizeof date, a, sizeof a);
        when_text(r->to_us, dz, sizeof dz, z, sizeof z);
        /* The date once per day, as a list of the day's spans reads. */
        cell_f(b, strcmp(date, prev) ? date : "", 92, UI_C(TEXT2), VG_FONT_SM_LV);
        snprintf(prev, sizeof prev, "%s", date);
        /* A span to the end of the day ends at 24:00, not at 00:00 the next. */
        long long to_s = (long long)(r->to_us / 1000000), from_s = (long long)(r->from_us / 1000000);
        int day_end = to_s > from_s && midnight((time_t)to_s) == to_s && midnight((time_t)(to_s - 1)) ==
                                                                          midnight((time_t)from_s);
        char span[112];
        if (day_end) snprintf(span, sizeof span, "%s - 24:00:00", a);
        else snprintf(span, sizeof span, "%s - %s%s", a, z, strcmp(date, dz) ? " +1" : "");
        lv_obj_t *sl = cell(b, span, 186, UI_C(TEXT));
        ui_tnum(sl);
        dur_text((long long)((r->to_us - r->from_us) / 1000000), len, sizeof len);
        ui_tnum(cell_f(b, len, dur_w, UI_C(TEXT2), VG_FONT_SM_LV));
        ui_set_size_text(r->bytes, sz, sizeof sz);
        lv_obj_t *szl = cell_f(b, sz, 64, UI_C(TEXT2), VG_FONT_SM_LV);
        lv_obj_set_style_text_align(szl, LV_TEXT_ALIGN_RIGHT, 0);
        /* Its kind, and the events in it. */
        {
            char ev[80];
            snprintf(ev, sizeof ev, "%s", r->event ? _("Event") : _("Continuous"));
            for (int t = 1, n = 0; t < UI_BAK_EV_TYPES; ++t)
                if (r->events & (1u << t))
                    snprintf(ev + strlen(ev), sizeof ev - strlen(ev), "%s%s", n++ ? ", " : ": ", _(EV_NAMES[t]));
            lv_obj_t *el = small(b, ev, r->event || r->events ? UI_C(WARN) : UI_C(TEXT2));
            lv_obj_set_flex_grow(el, 1);
            lv_label_set_long_mode(el, LV_LABEL_LONG_DOT);
        }
        row_sync(k, i);
    }
    lv_obj_scroll_to_y(k->list, 0, LV_ANIM_OFF);
    summary_sync(k);
}

/* -- destinations -- */

static void dests_load(search_t *k)
{
    char cur[32];
    snprintf(cur, sizeof cur, "%s", k->nd ? k->d[lv_dropdown_get_selected(k->dest_dd)].id : g.dest);
    k->nd = BK()->dests ? BK()->dests(k->d, DESTS) : 0;
    char sig[sizeof k->dest_sig] = "";
    for (int i = 0; i < k->nd; ++i)
        snprintf(sig + strlen(sig), sizeof sig - strlen(sig), "%s%s|", k->d[i].id, k->d[i].usable ? "" : "!");
    if (!strcmp(sig, k->dest_sig) && k->dest_sig[0]) return;
    snprintf(k->dest_sig, sizeof k->dest_sig, "%s", sig);
    if (!k->nd) {
        lv_dropdown_set_options(k->dest_dd, _("None"));
        lv_obj_add_state(k->dest_dd, LV_STATE_DISABLED);
        return;
    }
    lv_obj_remove_state(k->dest_dd, LV_STATE_DISABLED);
    char *opts = malloc((size_t)k->nd * 140 + 1);
    if (!opts) return;
    opts[0] = 0;
    int pick = -1;
    for (int i = 0; i < k->nd; ++i) {
        const ui_bak_dest_t *d = &k->d[i];
        char f[24];
        ui_set_size_text(d->avail, f, sizeof f);
        snprintf(opts + strlen(opts), 140, _("%s%s  (%s, %s free)%s"), i ? "\n" : "", d->label, d->fs[0] ? d->fs : "?",
                 f, !d->usable ? _(", not usable") : "");
        if (!strcmp(d->id, cur)) pick = i;
    }
    /* The one chosen before, else the first usable (recording disks are
     * never offered). */
    for (int i = 0; i < k->nd && pick < 0; ++i)
        if (k->d[i].usable) pick = i;
    lv_dropdown_set_options(k->dest_dd, opts);
    lv_dropdown_set_selected(k->dest_dd, (uint32_t)(pick < 0 ? 0 : pick));
    free(opts);
}

static void dest_cb(lv_event_t *e)
{
    search_t *k = lv_event_get_user_data(e);
    const ui_bak_dest_t *d = dest_cur(k);
    if (d) snprintf(g.dest, sizeof g.dest, "%s", d->id);
    summary_sync(k);
}

static void dest_tick(lv_timer_t *t)
{
    search_t *k = lv_timer_get_user_data(t);
    dests_load(k);
    summary_sync(k);
}

/* -- Back up -- */

static void start_now(search_t *k)
{
    const ui_bak_dest_t *d = dest_cur(k);
    if (!d) return;
    ui_bak_row_t *rows = malloc(FOUND_MAX * sizeof *rows);
    if (!rows) return;
    int n = 0;
    for (int i = 0; i < g.n; ++i)
        if (g.sel[i]) rows[n++] = g.rows[i];
    g.layout = (int)lv_dropdown_get_selected(k->layout_dd);
    g.gaps = (int)lv_dropdown_get_selected(k->gaps_dd);
    g.split = (int)lv_dropdown_get_selected(k->split_dd);
    g.eject = lv_obj_has_state(k->eject_sw, LV_STATE_CHECKED);
    ui_bak_req_t r = { rows, n, events_of(g.type), g.layout, g.gaps, g.eject && is_disk(d), SPLITS[g.split],
                       "", "" };
    snprintf(r.dest, sizeof r.dest, "%s", d->id);
    const char *who = ui_session_user();
    snprintf(r.user, sizeof r.user, "%s", who ? who : "");
    char err[200] = "";
    int id = BK()->start(&r, err, sizeof err);
    free(rows);
    if (id <= 0) {
        ui_toast(UI_TOAST_BAD, "%s", err[0] ? ui_tm(err) : _("The backup cannot start"));
        return;
    }
    ui_toast(UI_TOAST_OK, _("Backup %d to %s queued"), id, d->label);
    ui_set_goto(k->s, PAGE_JOBS);
}

static void go_cb(lv_event_t *e)
{
    search_t *k = lv_event_get_user_data(e);
    const ui_bak_dest_t *d = dest_cur(k);
    if (!d || !d->usable) return;
    start_now(k);
}

/* -- the sub-page -- */

static lv_obj_t *dd(ui_set_t *s, lv_obj_t *parent, const char *opts, int sel, int w)
{
    return ui_set_dropdown(s, parent, opts, sel, w);
}

static void *search_open(ui_set_t *s, lv_obj_t *pane)
{
    state_init();
    search_t *k = calloc(1, sizeof *k);
    if (!k) return NULL;
    k->s = s;
    lv_group_t *grp = ui_set_group(s);
    lv_obj_set_flex_flow(pane, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(pane, VG_SPACE_XL, 0);

    /* Left: what to look for. */
    lv_obj_t *left = box(pane, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_width(left, LEFT_W);
    lv_obj_set_style_pad_row(left, VG_SPACE_SM, 0);
    small(left, _("Cameras"), UI_C(TEXT2));
    k->chips = box(left, LV_FLEX_FLOW_ROW_WRAP);
    k->chip[0] = ui_btn(k->chips, NULL, _("All"));
    k->n_chips = 1;
    int n_ch = ui_model()->channels < UI_REC_CAMS ? ui_model()->channels : UI_REC_CAMS, any = 0;
    for (int i = 0; i < n_ch; ++i) any |= ui_channel(i) && ui_channel(i)->configured;
    for (int i = 0; i < n_ch; ++i) {
        if (any && !(ui_channel(i) && ui_channel(i)->configured)) continue;
        k->chip[k->n_chips] = ui_chan_btn(k->chips, i);
        k->chip_cam[k->n_chips++] = i + 1;
    }
    for (int i = 0; i < k->n_chips; ++i) {
        lit_when_checked(k->chip[i]);
        lv_obj_add_event_cb(k->chip[i], chip_cb, LV_EVENT_CLICKED, k);
    }
    ui_gridnav(k->chips, LV_GRIDNAV_CTRL_ROLLOVER);
    lv_group_add_obj(grp, k->chips);
    chips_sync(k);

    lv_obj_t *r = box(left, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW_WRAP);      /* longer words: a second line */
    k->stream_dd = dd(s, r, _("Main stream\nSub-stream"), g.stream, 150);
    k->type_dd = dd(s, r, _("All recordings\nEvents: any\nMotion\nHuman\nFace\nVehicle\nLine crossing\n"
                          "Intrusion\nVideo loss\nTamper\nAlarm input\nOther"), g.type, 176);

    /* The calendar: the days with video marked (ui_calendar.c, PLAYBACK's too). */
    ui_cal_cb_t cb = { day_cb, month_cb, k };
    /* Seven columns inside the 336-px (at 100 %) column, its panel's padding,
     * border and the gaps between days taken off, at every size (42-px days
     * wrapped Sunday to the next row at 80 %, a pixel rounded up). */
    k->cal = ui_cal_create(left, grp, 40, 30, &cb);
    lv_obj_set_width(ui_cal_obj(k->cal), LV_PCT(100));

    lv_obj_t *fr = box(left, LV_FLEX_FLOW_ROW);
    static const char *const span[] = { N_("From"), N_("To") }, *const dest[] = { N_("Copy to"), N_("Files") };
    int32_t span_w = ui_names_width(44, span, 2), dest_w = ui_names_width(70, dest, 2);
    lv_obj_set_width(small(fr, _("From"), UI_C(TEXT2)), span_w);
    k->from_lbl = ui_label(fr, "", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_width(k->from_lbl, UI_PX(130));
    k->from_ta = ui_set_text(s, fr, g.from_hm, 5, 92);
    lv_obj_t *tr = box(left, LV_FLEX_FLOW_ROW);
    lv_obj_set_width(small(tr, _("To"), UI_C(TEXT2)), span_w);
    k->to_lbl = ui_label(tr, "", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_width(k->to_lbl, UI_PX(130));
    k->to_ta = ui_set_text(s, tr, g.to_hm, 5, 92);
    lv_obj_t *sb = ui_set_button(s, left, LV_SYMBOL_REFRESH, TR(S_SEARCH));
    ui_btn_accent(sb);
    lv_obj_set_width(sb, LV_PCT(100));
    lv_obj_add_event_cb(sb, search_cb, LV_EVENT_CLICKED, k);

    /* Right: what was found, where it goes. */
    lv_obj_t *right = box(pane, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_width(right, 0);
    lv_obj_set_flex_grow(right, 1);
    lv_obj_t *top = box(right, LV_FLEX_FLOW_ROW);
    k->found = ui_label(top, _("Results"), VG_FONT_LG_LV, UI_C(TEXT));
    lv_obj_set_flex_grow(k->found, 1);
    lv_label_set_long_mode(k->found, LV_LABEL_LONG_DOT);
    k->selall = ui_set_button(s, top, NULL, _("Choose all"));
    lv_obj_add_event_cb(k->selall, selall_cb, LV_EVENT_CLICKED, k);
    k->list = lv_obj_create(right);
    ui_plain(k->list);
    lv_obj_add_style(k->list, &ui_st_panel, 0);
    lv_obj_set_style_pad_all(k->list, 2, 0);
    lv_obj_set_size(k->list, LV_PCT(100), LIST_H);
    lv_obj_set_layout(k->list, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(k->list, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_flag(k->list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(k->list, LV_DIR_VER);
    ui_scrollbar(k->list);
    ui_gridnav(k->list, LV_GRIDNAV_CTRL_SCROLL_FIRST);
    lv_group_add_obj(grp, k->list);
    k->sum = ui_label(right, "", VG_FONT_MD_LV, UI_C(TEXT));

    lv_obj_t *dr = box(right, LV_FLEX_FLOW_ROW);
    lv_obj_set_width(small(dr, _("Copy to"), UI_C(TEXT2)), dest_w);
    k->dest_dd = dd(s, dr, _("None"), 0, 520);
    lv_obj_add_event_cb(k->dest_dd, dest_cb, LV_EVENT_VALUE_CHANGED, k);
    k->dest_note = ui_set_note(right, "", UI_C(TEXT2));

    lv_obj_t *or = box(right, LV_FLEX_FLOW_ROW);
    lv_obj_set_width(small(or, _("Files"), UI_C(TEXT2)), dest_w);
    /* Classic MP4 only where the store makes it. */
    int fs = BK()->faststart && BK()->faststart();
    lv_obj_set_flex_flow(or, LV_FLEX_FLOW_ROW_WRAP);      /* longer words: a second line */
    k->layout_dd = dd(s, or, fs ? _("Fragmented MP4\nMP4 (index first)") : _("Fragmented MP4"), fs ? g.layout : 0, 196);
    if (!fs) lv_obj_add_state(k->layout_dd, LV_STATE_DISABLED);
    k->gaps_dd = dd(s, or, _("Gaps kept\nGaps removed\nA file per span"), g.gaps, 172);
    k->split_dd = dd(s, or, _("Size: auto\nUp to 512 MB\nUp to 1 GB\nUp to 2 GB"), g.split, 150);
    lv_obj_t *er = box(right, LV_FLEX_FLOW_ROW);
    lv_obj_set_width(small(er, "", UI_C(TEXT2)), dest_w);
    k->eject_sw = ui_set_switch(s, er, g.eject);
    ui_label(er, _("Unmount when done (safe to remove)"), VG_FONT_MD_LV, UI_C(TEXT));
    ui_set_note(right, _("CAM<n>_<name>_<start>-<end>.mp4 in vigil-backup on the destination; each file plays "
                       "on its own (VLC, a browser)."), UI_C(TEXT2));
    k->go = ui_set_button(s, right, LV_SYMBOL_DOWNLOAD, _("Back up"));
    ui_btn_accent(k->go);
    lv_obj_add_event_cb(k->go, go_cb, LV_EVENT_CLICKED, k);

    ui_set_hide_actions(s);
    cal_build(k);
    dests_load(k);
    results_build(k);
    /* The results take what the pane has left below them: at a smaller
     * UI size (ui_scale.h) the rest shrinks and the list grows. */
    lv_obj_update_layout(pane);
    int32_t room = lv_obj_get_content_height(pane) - lv_obj_get_height(right);
    if (room > 0) lv_obj_set_height(k->list, LIST_H + room);
    k->timer = lv_timer_create(dest_tick, DEST_MS, k);
    return k;
}

static void search_close(void *st)
{
    search_t *k = st;
    if (!k) return;
    /* What was typed stays for the next time. */
    snprintf(g.from_hm, sizeof g.from_hm, "%s", lv_textarea_get_text(k->from_ta));
    snprintf(g.to_hm, sizeof g.to_hm, "%s", lv_textarea_get_text(k->to_ta));
    g.stream = (int)lv_dropdown_get_selected(k->stream_dd);
    g.type = (int)lv_dropdown_get_selected(k->type_dd);
    g.layout = (int)lv_dropdown_get_selected(k->layout_dd);
    g.gaps = (int)lv_dropdown_get_selected(k->gaps_dd);
    g.split = (int)lv_dropdown_get_selected(k->split_dd);
    g.eject = lv_obj_has_state(k->eject_sw, LV_STATE_CHECKED);
    lv_timer_delete(k->timer);
    free(k);
}

/* ---- Jobs --------------------------------------------------------------------------------------- */

typedef struct {
    unsigned  id;
    int       state, ejected;
    lv_obj_t *title, *fill, *stats, *file, *msg, *files, *eject_lbl;
} card_t;

typedef struct {
    ui_set_t     *s;
    lv_obj_t     *pane;
    int           n;
    ui_bak_job_t  j[UI_BAK_JOBS];
    card_t        c[UI_BAK_JOBS];
    char          sig[UI_BAK_JOBS * 32];
    lv_timer_t   *timer;
} jobs_t;

static const char *state_word(int st)
{
    switch (st) {
    case UI_BAK_QUEUED:  return _("queued");
    case UI_BAK_RUNNING: return _("under way");
    case UI_BAK_DONE:    return _("done");
    case UI_BAK_FAILED:  return _("failed");
    default:             return _("cancelled");
    }
}

static lv_color_t state_color(int st)
{
    return st == UI_BAK_DONE ? UI_C(OK) : st == UI_BAK_FAILED ? UI_C(BAD) : st == UI_BAK_CANCELLED ? UI_C(WARN)
                                                                                              : UI_C(TEXT);
}

static void jobs_build(jobs_t *J);

static void cancel_cb(lv_event_t *e)
{
    jobs_t *J = lv_event_get_user_data(e);
    unsigned id = (unsigned)(uintptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    if (BK()->cancel(id) == 0) ui_toast(UI_TOAST_OK, _("Backup %u cancelled"), id);
    (void)J;
}

static void forget_cb(lv_event_t *e)
{
    jobs_t *J = lv_event_get_user_data(e);
    unsigned id = (unsigned)(uintptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    BK()->forget(id);
    J->sig[0] = 0;                      /* rebuilt at the next tick */
}

static void eject_done(void *user, int ok, const char *msg)
{
    (void)user;
    if (ok) ui_toast(UI_TOAST_OK, "%s", msg[0] ? ui_tm(msg) : _("Unmounted: safe to remove"));
    else ui_toast(UI_TOAST_BAD, "%s", ui_tm(msg));
}

static void eject_cb(lv_event_t *e)
{
    jobs_t *J = lv_event_get_user_data(e);
    unsigned id = (unsigned)(uintptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    for (int i = 0; i < J->n; ++i)
        if (J->j[i].id == id) {
            char err[200] = "";
            int jid = BK()->eject(J->j[i].dest, err, sizeof err);
            if (jid <= 0) ui_toast(UI_TOAST_BAD, "%s", err[0] ? ui_tm(err) : _("Cannot unmount it"));
            else ui_set_follow_job(J->s, jid, J->c[i].eject_lbl, eject_done, NULL);
        }
}

static void speed_text(unsigned bps, char *out, size_t cap)
{
    if (bps >= 1000000) snprintf(out, cap, _("%.1f MB/s"), bps / 1e6);
    else snprintf(out, cap, _("%u KB/s"), bps / 1000);
}

static void eta_text(long s, char *out, size_t cap)
{
    if (s < 0) snprintf(out, cap, "-");
    else if (s >= 3600) snprintf(out, cap, "%ld:%02ld:%02ld", s / 3600, s / 60 % 60, s % 60);
    else snprintf(out, cap, "%ld:%02ld", s / 60, s % 60);
}

static void card_sync(jobs_t *J, int i)
{
    const ui_bak_job_t *j = &J->j[i];
    card_t *c = &J->c[i];
    lv_label_set_text_fmt(c->title, _("Backup %u to %s: %s"), j->id, j->label[0] ? j->label : j->dest,
                          ui_tm(state_word(j->state)));
    lv_obj_set_style_text_color(c->title, state_color(j->state), 0);
    double pct = j->state == UI_BAK_DONE ? 100.0 : j->total ? (double)j->done * 100.0 / (double)j->total : 0;
    if (pct > 100) pct = 100;
    lv_obj_set_width(c->fill, LV_PCT((int)(pct + 0.5)));
    lv_obj_set_style_bg_color(c->fill, j->state == UI_BAK_FAILED ? UI_C(BAD) : j->state == UI_BAK_DONE ? UI_C(OK)
                                                                                                   : UI_C(ACCENT), 0);
    char a[24], b[24], sp[24], eta[24];
    ui_set_size_text(j->done, a, sizeof a);
    ui_set_size_text(j->total, b, sizeof b);
    if (j->state == UI_BAK_QUEUED) lv_label_set_text(c->stats, _("Waiting for the backup before it"));
    else if (j->state == UI_BAK_RUNNING && !j->planned) lv_label_set_text(c->stats, _("Looking up the recordings"));
    else if (j->state == UI_BAK_RUNNING) {
        speed_text(j->bps, sp, sizeof sp);
        eta_text(j->eta, eta, sizeof eta);
        lv_label_set_text_fmt(c->stats, _("%s of %s   file %d of %d   %s   %s left%s"), a, b,
                              j->cur >= 0 ? j->cur + 1 : j->files_done, j->n_files, sp, eta,
                              j->held ? _("   waiting: recording is busy") : "");
    } else if (j->state == UI_BAK_DONE) {
        if (j->files_failed)
            lv_label_set_text_fmt(c->stats, _("%d of %d files, %s; %d could not be read"), j->files_done, j->n_files, a,
                                  j->files_failed);
        else
            lv_label_set_text_fmt(c->stats, ui_tn(j->files_done, "%d file, %s", "%d files, %s"), j->files_done, a);
    } else {
        lv_label_set_text_fmt(c->stats, ui_tn(j->n_files, "%d of %d file written, %s", "%d of %d files written, %s"), j->files_done, j->n_files, a);
    }
    if (c->msg) {
        char m[240] = "";
        /* the unmount asked for did not come off: mgmt_backup.c says why */
        const char *left = NULL;
        if (j->state != UI_BAK_DONE) snprintf(m, sizeof m, "%s", ui_tm(j->msg));
        else if (j->ejected)
            snprintf(m, sizeof m, _("%s unmounted: safe to remove"), j->dest);
        else if ((left = strstr(j->msg, "not unmounted: ")))
            snprintf(m, sizeof m, "%s", ui_tm(left));
        lv_label_set_text(c->msg, m);
        if (m[0]) lv_obj_remove_flag(c->msg, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(c->msg, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_text_color(c->msg, left || j->state == UI_BAK_CANCELLED ? UI_C(WARN)
                                            : j->state == UI_BAK_DONE            ? UI_C(OK) : UI_C(BAD), 0);
    }
    if (c->files) {
        /* The files around the one being written. */
        ui_bak_file_t f[FILES_SHOWN];
        ui_bak_job_t x;
        int first = j->cur > 2 ? j->cur - 2 : 0, n = 0;
        if (first + FILES_SHOWN > j->n_files) first = j->n_files > FILES_SHOWN ? j->n_files - FILES_SHOWN : 0;
        BK()->job(j->id, &x, f, first, FILES_SHOWN, &n);
        lv_obj_clean(c->files);
        for (int k = 0; k < n; ++k) {
            static const char *const SYM[] = { " ", LV_SYMBOL_RIGHT, LV_SYMBOL_OK, LV_SYMBOL_CLOSE, "-" };
            char sz[96], line[160];
            if (f[k].state == UI_BAK_F_DONE) ui_set_size_text(f[k].bytes, sz, sizeof sz);
            else if (f[k].state == UI_BAK_F_WRITING) {
                char s1[24];
                ui_set_size_text(j->cur_bytes, s1, sizeof s1);
                ui_set_size_text(f[k].est, a, sizeof a);
                snprintf(sz, sizeof sz, _("%s of %s"), s1, a);
            } else ui_set_size_text(f[k].est, sz, sizeof sz);
            snprintf(line, sizeof line, "%s  %.96s", SYM[f[k].state >= 0 && f[k].state <= 4 ? f[k].state : 0],
                     f[k].name);
            lv_obj_t *r = box(c->files, LV_FLEX_FLOW_ROW);
            lv_obj_t *l = ui_label(r, line, VG_FONT_SM_LV,
                                   f[k].state == UI_BAK_F_DONE ? UI_C(OK) : f[k].state == UI_BAK_F_FAILED ? UI_C(BAD)
                                   : f[k].state == UI_BAK_F_WRITING ? UI_C(TEXT) : UI_C(TEXT2));
            lv_obj_set_flex_grow(l, 1);
            lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
            small(r, sz, UI_C(TEXT2));
        }
        if (j->n_files > n && n)
            small(c->files, j->n_files - n == 1 ? _("and 1 more file") : _("and more files"), UI_C(TEXT2));
    }
}

static void jobs_tick(lv_timer_t *t)
{
    jobs_t *J = lv_timer_get_user_data(t);
    J->n = BK()->jobs(J->j, UI_BAK_JOBS);
    char sig[sizeof J->sig] = "";
    for (int i = 0; i < J->n; ++i)
        snprintf(sig + strlen(sig), sizeof sig - strlen(sig), "%u.%d.%d.%zu|", J->j[i].id, J->j[i].state,
                 J->j[i].ejected, strlen(J->j[i].msg));
    if (strcmp(sig, J->sig)) {
        snprintf(J->sig, sizeof J->sig, "%s", sig);
        jobs_build(J);
        return;
    }
    /* Only what moves: an ended job changes with its state (rebuilt above). */
    for (int i = 0; i < J->n; ++i)
        if (J->j[i].state <= UI_BAK_RUNNING) card_sync(J, i);
}

static void jobs_build(jobs_t *J)
{
    lv_obj_t *pane = J->pane;
    lv_group_t *grp = ui_set_group(J->s);
    lv_obj_clean(pane);
    memset(J->c, 0, sizeof J->c);
    if (!J->n) {
        ui_label(pane, _("No backups yet."), VG_FONT_LG_LV, UI_C(TEXT));
        ui_set_note(pane, _("Search finds the recordings: tick the spans, choose where they go, Back up. The backups "
                          "run in vigild and go on when this page is left."), UI_C(TEXT2));
        return;
    }
    for (int i = 0; i < J->n; ++i) {
        const ui_bak_job_t *j = &J->j[i];
        card_t *c = &J->c[i];
        c->id = j->id;
        c->state = j->state;
        lv_obj_t *p = ui_set_section(pane, NULL);
        lv_obj_set_style_pad_row(p, VG_SPACE_XS, 0);
        lv_obj_t *top = box(p, LV_FLEX_FLOW_ROW);
        c->title = ui_label(top, "", VG_FONT_MD_LV, UI_C(TEXT));
        lv_obj_set_flex_grow(c->title, 1);
        lv_label_set_long_mode(c->title, LV_LABEL_LONG_DOT);
        int disk = j->dest[0] && strncmp(j->dest, "nas:", 4) && strcmp(j->dest, "dir");
        if (j->state <= UI_BAK_RUNNING) {
            lv_obj_t *b = ui_set_button(J->s, top, LV_SYMBOL_STOP, _("Cancel"));
            lv_obj_set_user_data(b, (void *)(uintptr_t)j->id);
            lv_obj_add_event_cb(b, cancel_cb, LV_EVENT_CLICKED, J);
        } else {
            if (j->state == UI_BAK_DONE && disk && !j->ejected) {
                char t[64];
                snprintf(t, sizeof t, _("Unmount %s"), j->dest);
                lv_obj_t *b = ui_set_button(J->s, top, LV_SYMBOL_EJECT, t);
                lv_obj_set_user_data(b, (void *)(uintptr_t)j->id);
                lv_obj_add_event_cb(b, eject_cb, LV_EVENT_CLICKED, J);
            }
            lv_obj_t *b = ui_set_button(J->s, top, LV_SYMBOL_TRASH, _("Remove"));
            lv_obj_set_user_data(b, (void *)(uintptr_t)j->id);
            lv_obj_add_event_cb(b, forget_cb, LV_EVENT_CLICKED, J);
        }
        lv_obj_t *track = lv_obj_create(p);
        ui_plain(track);
        lv_obj_set_size(track, LV_PCT(100), UI_PX(8));
        lv_obj_set_style_bg_color(track, UI_C(PANEL2), 0);
        lv_obj_set_style_bg_opa(track, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(track, VG_RADIUS_SM, 0);
        c->fill = lv_obj_create(track);
        ui_plain(c->fill);
        lv_obj_set_size(c->fill, 0, LV_PCT(100));
        lv_obj_set_style_bg_opa(c->fill, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(c->fill, VG_RADIUS_SM, 0);
        c->stats = ui_label(p, "", VG_FONT_SM_LV, UI_C(TEXT2));
        ui_tnum(c->stats);
        if (j->state >= UI_BAK_DONE) c->msg = ui_set_note(p, "", UI_C(TEXT2));
        c->eject_lbl = small(p, "", UI_C(TEXT2));
        /* The newest one's files. */
        if (i == 0 && j->n_files) {
            c->files = box(p, LV_FLEX_FLOW_COLUMN);
            lv_obj_set_style_pad_row(c->files, 2, 0);
        }
        card_sync(J, i);
    }
    (void)grp;
}

static int any_active(void)
{
    ui_bak_job_t j[UI_BAK_JOBS];
    int n = BK() && BK()->jobs ? BK()->jobs(j, UI_BAK_JOBS) : 0;
    for (int i = 0; i < n; ++i)
        if (j[i].state <= UI_BAK_RUNNING) return 1;
    return 0;
}

static void *jobs_open(ui_set_t *s, lv_obj_t *pane)
{
    jobs_t *J = calloc(1, sizeof *J);
    if (!J) return NULL;
    J->s = s;
    J->pane = pane;
    ui_set_hide_actions(s);
    J->n = BK()->jobs(J->j, UI_BAK_JOBS);
    for (int i = 0; i < J->n; ++i)
        snprintf(J->sig + strlen(J->sig), sizeof J->sig - strlen(J->sig), "%u.%d.%d.%zu|", J->j[i].id,
                 J->j[i].state, J->j[i].ejected, strlen(J->j[i].msg));
    jobs_build(J);
    J->timer = lv_timer_create(jobs_tick, TICK_MS, J);
    return J;
}

static void jobs_close(void *st)
{
    jobs_t *J = st;
    if (!J) return;
    lv_timer_delete(J->timer);
    free(J);
}

/* ---- opening ----------------------------------------------------------------------------------- */

static ui_set_item_t g_items[2];

void ui_vbackup_open(void)
{
    if (!BK()) {
        ui_not_yet(_("Backup"));
        return;
    }
    const ui_set_item_t items[] = {
        { N_("Search"), &ui_icon_nav_search, search_open, NULL, NULL, NULL, search_close },
        { N_("Jobs"), &ui_icon_nav_export, jobs_open, NULL, NULL, NULL, jobs_close },
    };
    memcpy(g_items, items, sizeof items);
    /* A backup under way: the page shows it first. */
    ui_settings_open(TR(S_BACKUP), g_items, 2, any_active() ? PAGE_JOBS : PAGE_SEARCH);
}

/* Channel `ch`'s (0-based) `stream` in [from, to) to the first destination
 * that is not the recording disk: the job's id, or -1 (a toast says why);
 * `what` says which part in the toasts. */
static int vbackup_range(int ch, int stream, unsigned long long from, unsigned long long to, const char *what)
{
    const ui_vbackup_t *b = BK();
    char cam[64];
    cam_text(ch + 1, cam, sizeof cam);
    if (!b || !b->available || !b->available()) {
        ui_toast(UI_TOAST_WARN, _("No recordings to back up here"));
        return -1;
    }
    ui_bak_dest_t d[DESTS];
    int nd = b->dests(d, DESTS), pick = -1;
    for (int i = 0; i < nd && pick < 0; ++i)
        if (d[i].usable) pick = i;
    if (pick < 0) {
        ui_toast(UI_TOAST_WARN, _("No USB disk or share to back up to: plug one in"));
        return -1;
    }
    ui_bak_row_t rows[32];
    int n = b->search(1ull << ch, stream, from, to, 0, rows, 32);
    if (n <= 0) {
        ui_toast(UI_TOAST_WARN, _("Nothing recorded on %s %s"), cam, what);
        return -1;
    }
    /* Only the range asked for, not the whole spans around it. */
    for (int i = 0; i < n && i < 32; ++i) {
        if (rows[i].from_us < from) rows[i].from_us = from;
        if (rows[i].to_us > to) rows[i].to_us = to;
    }
    ui_bak_req_t r = { rows, n < 32 ? n : 32, 0, UI_BAK_LAYOUT_FRAG, UI_BAK_GAPS_KEEP, 0, 0, "", "" };
    snprintf(r.dest, sizeof r.dest, "%s", d[pick].id);
    const char *who = ui_session_user();
    snprintf(r.user, sizeof r.user, "%s", who ? who : "");
    char err[200] = "";
    int id = b->start(&r, err, sizeof err);
    if (id <= 0) {
        ui_toast(UI_TOAST_BAD, "%s", err[0] ? ui_tm(err) : _("The backup cannot start"));
        return -1;
    }
    ui_toast(UI_TOAST_OK, _("Backing up %s %s to %s"), cam, what, d[pick].label);
    return id;
}

int ui_vbackup_quick(int ch, int minutes)
{
    unsigned long long to = (unsigned long long)now_s() * 1000000, from = to - (unsigned long long)minutes * 60000000;
    char what[64];
    snprintf(what, sizeof what, _("in the last %d minutes"), minutes);
    return vbackup_range(ch, 0, from, to, what);
}

int ui_vbackup_range(int ch, int stream, unsigned long long from_us, unsigned long long to_us, const char *what)
{
    if (to_us <= from_us) return -1;
    char t[96], a[16], b[16];
    if (!what) {
        time_t fa = (time_t)(from_us / 1000000), tb = (time_t)(to_us / 1000000);
        struct tm tm;
        localtime_r(&fa, &tm);
        strftime(a, sizeof a, "%H:%M:%S", &tm);
        localtime_r(&tb, &tm);
        strftime(b, sizeof b, "%H:%M:%S", &tm);
        snprintf(t, sizeof t, _("from %s to %s"), a, b);
        what = t;
    }
    return vbackup_range(ch, stream, from_us, to_us, what);
}
