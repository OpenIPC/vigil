/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_backup.c — BACKUP (docs/ui.md, "Backup"): find recordings and copy
 * them to a USB disk or a share.
 *
 *   Search   left, what to look for: cameras, stream, all recordings or
 *            only events (of a type), the days on a calendar that marks
 *            the days with video, the hours. Right, what was found: one
 *            row per recorded span (camera, start, end, length, size)
 *            to tick, the total, the destination with its free room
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
 * first destination that is not the recording disk (ui_vbackup_quick).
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

#define FOUND_MAX  150              /* rows shown: widgets on a small heap */
#define DESTS      16
#define FILES_SHOWN 10
#define LEFT_W     336
#define TICK_MS    500
#define DEST_MS    3000
#define LIST_H     264

enum { PAGE_SEARCH, PAGE_JOBS };

static const ui_vbackup_t *BK(void) { return ui_model()->vbackup; }

static const char *const EV_NAMES[UI_BAK_EV_TYPES] = { "",          "Motion",      "Human",  "Face",
                                                       "Vehicle",   "Line crossing", "Intrusion", "Video loss",
                                                       "Tamper",    "Alarm input", "Other", "Disk" };

/* ---- what the search had ---------------------------------------------------------------------- */

static struct {
    int          init;
    unsigned     cams;              /* bit cam-1 */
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
    for (int i = 0; i < ui_model()->channels && i < 16; ++i) {
        const ui_chan_t *c = ui_channel(i);
        if (c && c->configured) g.cams |= 1u << i;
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
    lv_obj_t     *chips, *chip[17];
    int           chip_cam[17], n_chips;
    lv_obj_t     *stream_dd, *type_dd;
    lv_obj_t     *cal_title, *cal_grid, *day[42];
    int           day_of[42];
    uint32_t      marked;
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

/* One line, cut at `w`. */
static lv_obj_t *cell_f(lv_obj_t *row, const char *text, int w, lv_color_t c, const lv_font_t *f)
{
    lv_obj_t *l = ui_label(row, text, f, c);
    lv_obj_set_size(l, w, lv_font_get_line_height(f));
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
    unsigned all = 0;
    for (int i = 1; i < k->n_chips; ++i) {
        all |= 1u << (k->chip_cam[i] - 1);
        if (g.cams & (1u << (k->chip_cam[i] - 1))) lv_obj_add_state(k->chip[i], LV_STATE_CHECKED);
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
    unsigned all = 0;
    for (int i = 1; i < k->n_chips; ++i) all |= 1u << (k->chip_cam[i] - 1);
    for (int i = 0; i < k->n_chips; ++i)
        if (k->chip[i] == b) {
            if (!i) g.cams = (g.cams & all) == all ? 0 : all;
            else g.cams ^= 1u << (k->chip_cam[i] - 1);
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

static void cal_build(search_t *k)
{
    static const char *const MONTHS[] = { "January", "February", "March",     "April",   "May",      "June",
                                          "July",    "August",   "September", "October", "November", "December" };
    lv_label_set_text_fmt(k->cal_title, "%s %d", MONTHS[g.month - 1], g.year);
    k->marked = 0;
    if (BK() && BK()->days && g.cams) BK()->days(g.cams, g.stream, g.year, g.month, &k->marked);
    long long first = day_at(g.year, g.month, 1);
    time_t ft = (time_t)first;
    struct tm tm;
    localtime_r(&ft, &tm);
    int lead = (tm.tm_wday + 6) % 7;            /* Monday first */
    int n = 31;
    while (n > 28) {
        long long t = day_at(g.year, g.month, n);
        time_t tt = (time_t)t;
        struct tm x;
        localtime_r(&tt, &x);
        if (x.tm_mon + 1 == g.month) break;
        --n;
    }
    long long today = midnight(now_s());
    for (int i = 0; i < 42; ++i) {
        lv_obj_t *b = k->day[i];
        int d = i - lead + 1;
        k->day_of[i] = d >= 1 && d <= n ? d : 0;
        if (!k->day_of[i]) {
            lv_obj_add_flag(b, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_remove_flag(b, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text_fmt(ui_btn_label(b), "%d", d);
        long long t = day_at(g.year, g.month, d);
        int in = t >= g.from_day && t <= g.to_day, rec = (k->marked >> (d - 1)) & 1;
        if (in) lv_obj_add_state(b, LV_STATE_CHECKED);
        else lv_obj_remove_state(b, LV_STATE_CHECKED);
        /* A day with video: the accent underneath it. */
        lv_obj_set_style_border_side(b, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_width(b, rec ? 3 : 0, 0);
        lv_obj_set_style_border_color(b, in ? UI_C(TEXT) : UI_C(ACCENT), 0);
        lv_obj_set_style_text_color(ui_btn_label(b), rec || in ? UI_C(TEXT) : UI_C(TEXT2), 0);
        lv_obj_set_style_outline_width(b, t == today ? 1 : 0, 0);
        lv_obj_set_style_outline_color(b, UI_C(TEXT2), 0);
        lv_obj_set_style_outline_pad(b, -1, 0);
    }
    range_sync(k);
}

static void month_cb(lv_event_t *e)
{
    search_t *k = lv_event_get_user_data(e);
    int d = lv_obj_get_user_data(lv_event_get_target(e)) ? 1 : -1;
    g.month += d;
    if (g.month < 1) g.month = 12, --g.year;
    if (g.month > 12) g.month = 1, ++g.year;
    cal_build(k);
}

static void day_cb(lv_event_t *e)
{
    search_t *k = lv_event_get_user_data(e);
    lv_obj_t *b = lv_event_get_target(e);
    for (int i = 0; i < 42; ++i)
        if (k->day[i] == b && k->day_of[i]) {
            long long t = day_at(g.year, g.month, k->day_of[i]);
            /* The first click: that day; the second: the range to it. */
            if (g.picking_to) {
                if (t < g.from_day) g.to_day = g.from_day, g.from_day = t;
                else g.to_day = t;
                g.picking_to = 0;
            } else {
                g.from_day = g.to_day = t;
                g.picking_to = 1;
            }
        }
    cal_build(k);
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
        ui_toast(UI_TOAST_WARN, "A time is HH:MM, 00:00 to 23:59");
        return;
    }
    if (!g.cams) {
        ui_toast(UI_TOAST_WARN, "Choose a camera first");
        return;
    }
    long long from = g.from_day + a, to = g.to_day + b + 60;
    if (to <= from) {
        ui_toast(UI_TOAST_WARN, "The range ends before it starts");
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

static int is_disk(const ui_bak_dest_t *d) { return d && d->removable && strcmp(d->id, "nas") && strcmp(d->id, "dir"); }

static void summary_sync(search_t *k)
{
    int n;
    unsigned long long b = chosen_bytes(&n);
    char t[24], f[24];
    ui_set_size_text(b, t, sizeof t);
    lv_label_set_text_fmt(k->sum, "%d of %d chosen, about %s", n, g.n, t);
    int all = g.n > 0;
    for (int i = 0; i < g.n; ++i) all &= g.sel[i];
    lv_label_set_text(ui_btn_label(k->selall), all ? "Choose none" : "Choose all");
    const ui_bak_dest_t *d = dest_cur(k);
    if (!d) {
        lv_label_set_text(k->dest_note, "No USB disk or share: plug in a disk (Storage > Disk Manager mounts it) or "
                                        "set up Network Storage.");
        lv_obj_set_style_text_color(k->dest_note, UI_C(WARN), 0);
    } else if (!d->usable) {
        lv_label_set_text_fmt(k->dest_note, LV_SYMBOL_WARNING "  %s", d->why);
        lv_obj_set_style_text_color(k->dest_note, UI_C(BAD), 0);
    } else if (b > d->avail) {
        ui_set_size_text(d->avail, f, sizeof f);
        lv_label_set_text_fmt(k->dest_note, LV_SYMBOL_WARNING "  Does not fit: about %s chosen, %s free", t, f);
        lv_obj_set_style_text_color(k->dest_note, UI_C(BAD), 0);
    } else {
        ui_set_size_text(d->avail, f, sizeof f);
        char extra[160] = "";
        if (d->recording) snprintf(extra, sizeof extra, "  " LV_SYMBOL_WARNING " %s", d->why);
        else if (!strcmp(d->fs, "vfat")) snprintf(extra, sizeof extra, "; vfat: files over 4 GB are split");
        lv_label_set_text_fmt(k->dest_note, "%s free, about %s needed%s", f, t, extra);
        lv_obj_set_style_text_color(k->dest_note, d->recording ? UI_C(WARN) : UI_C(TEXT2), 0);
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
    if (!BK()->available || !BK()->available()) snprintf(msg, sizeof msg, "No recordings to back up here yet.");
    else if (!g.searched) snprintf(msg, sizeof msg, "Choose cameras and days, then Search.");
    else if (g.found < 0) snprintf(msg, sizeof msg, "The recordings cannot be searched now.");
    else if (!g.found) snprintf(msg, sizeof msg, "Nothing recorded then.");
    if (msg[0]) {
        lv_obj_t *l = ui_label(k->list, msg, VG_FONT_MD_LV, UI_C(TEXT2));
        lv_obj_set_style_pad_all(l, VG_SPACE_MD, 0);
        lv_label_set_text(k->found, "Results");
    } else {
        unsigned long long all = 0;
        for (int i = 0; i < g.n; ++i) all += g.rows[i].bytes;
        char t[24];
        ui_set_size_text(all, t, sizeof t);
        if (g.found > g.n)
            lv_label_set_text_fmt(k->found, "Results: the first %d of %d spans, about %s", g.n, g.found, t);
        else lv_label_set_text_fmt(k->found, "Results: %d span%s, about %s", g.n, g.n == 1 ? "" : "s", t);
    }
    char prev[48] = "";
    for (int i = 0; i < g.n; ++i) {
        const ui_bak_row_t *r = &g.rows[i];
        lv_obj_t *b = ui_btn(k->list, NULL, NULL);
        lv_obj_delete(ui_btn_label(b));
        lv_obj_set_size(b, LV_PCT(100), 36);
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
        if (r->stream) snprintf(cam + strlen(cam), sizeof cam - strlen(cam), " (sub)");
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
        ui_tnum(cell_f(b, len, 60, UI_C(TEXT2), VG_FONT_SM_LV));
        ui_set_size_text(r->bytes, sz, sizeof sz);
        lv_obj_t *szl = cell_f(b, sz, 64, UI_C(TEXT2), VG_FONT_SM_LV);
        lv_obj_set_style_text_align(szl, LV_TEXT_ALIGN_RIGHT, 0);
        if (r->events) {
            char ev[64] = "";
            for (int t = 1; t < UI_BAK_EV_TYPES; ++t)
                if (r->events & (1u << t))
                    snprintf(ev + strlen(ev), sizeof ev - strlen(ev), "%s%s", ev[0] ? ", " : "", EV_NAMES[t]);
            lv_obj_t *el = small(b, ev, UI_C(WARN));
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
        lv_dropdown_set_options(k->dest_dd, "None");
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
        snprintf(opts + strlen(opts), 140, "%s%s  (%s, %s free)%s", i ? "\n" : "", d->label, d->fs[0] ? d->fs : "?",
                 f, !d->usable ? ", not usable" : d->recording ? ", recordings" : "");
        if (!strcmp(d->id, cur)) pick = i;
    }
    /* The one chosen before, else the first that is not the recording disk. */
    for (int i = 0; i < k->nd && pick < 0; ++i)
        if (k->d[i].usable && !k->d[i].recording) pick = i;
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

static search_t *g_search;              /* the Search sub-page shown, for the question's answer */

static void start_now(search_t *k, int force)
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
    ui_bak_req_t r = { rows, n, events_of(g.type), g.layout, g.gaps, g.eject && is_disk(d), force, SPLITS[g.split],
                       "", "" };
    snprintf(r.dest, sizeof r.dest, "%s", d->id);
    const char *who = ui_session_user();
    snprintf(r.user, sizeof r.user, "%s", who ? who : "");
    char err[200] = "";
    int id = BK()->start(&r, err, sizeof err);
    free(rows);
    if (id <= 0) {
        ui_toast(UI_TOAST_BAD, "%s", err[0] ? err : "The backup cannot start");
        return;
    }
    ui_toast(UI_TOAST_OK, "Backup %d to %s queued", id, d->label);
    ui_set_goto(k->s, PAGE_JOBS);
}

static void force_cb(void *user)
{
    (void)user;
    if (g_search) start_now(g_search, 1);
}

static void go_cb(lv_event_t *e)
{
    search_t *k = lv_event_get_user_data(e);
    const ui_bak_dest_t *d = dest_cur(k);
    if (!d || !d->usable) return;
    if (d->recording) {
        ui_confirm("Back up onto the disk that holds the recordings? The files take the room the oldest video "
                   "would have.", "Back up", force_cb, NULL);
        return;
    }
    start_now(k, 0);
}

/* -- the sub-page -- */

static lv_obj_t *dd(ui_set_t *s, lv_obj_t *parent, const char *opts, int sel, int w)
{
    lv_obj_t *d = ui_set_dropdown(s, parent, opts, sel, w);
    return d;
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
    g_search = k;

    /* Left: what to look for. */
    lv_obj_t *left = box(pane, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_width(left, LEFT_W);
    lv_obj_set_style_pad_row(left, VG_SPACE_SM, 0);
    small(left, "Cameras", UI_C(TEXT2));
    k->chips = box(left, LV_FLEX_FLOW_ROW_WRAP);
    k->chip[0] = ui_btn(k->chips, NULL, "All");
    k->n_chips = 1;
    int n_ch = ui_model()->channels < 16 ? ui_model()->channels : 16, any = 0;
    for (int i = 0; i < n_ch; ++i) any |= ui_channel(i) && ui_channel(i)->configured;
    for (int i = 0; i < n_ch; ++i) {
        if (any && !(ui_channel(i) && ui_channel(i)->configured)) continue;
        char t[12];
        snprintf(t, sizeof t, "%d", i + 1);
        k->chip[k->n_chips] = ui_btn(k->chips, NULL, t);
        k->chip_cam[k->n_chips++] = i + 1;
    }
    for (int i = 0; i < k->n_chips; ++i) {
        lv_obj_set_size(k->chip[i], i ? 52 : 64, 34);
        lit_when_checked(k->chip[i]);
        lv_obj_add_event_cb(k->chip[i], chip_cb, LV_EVENT_CLICKED, k);
    }
    ui_gridnav(k->chips, LV_GRIDNAV_CTRL_ROLLOVER);
    lv_group_add_obj(grp, k->chips);
    chips_sync(k);

    lv_obj_t *r = box(left, LV_FLEX_FLOW_ROW);
    k->stream_dd = dd(s, r, "Main stream\nSub-stream", g.stream, 140);
    k->type_dd = dd(s, r, "All recordings\nEvents: any\nMotion\nHuman\nFace\nVehicle\nLine crossing\n"
                          "Intrusion\nVideo loss\nTamper\nAlarm input\nOther", g.type, 186);

    /* The calendar: the days with video marked. */
    lv_obj_t *cal = box(left, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_style(cal, &ui_st_panel, 0);
    lv_obj_set_style_pad_all(cal, VG_SPACE_SM, 0);
    lv_obj_set_style_pad_row(cal, VG_SPACE_XS, 0);
    lv_obj_t *head = box(cal, LV_FLEX_FLOW_ROW);
    lv_obj_t *prev = ui_set_button(s, head, LV_SYMBOL_LEFT, NULL);
    lv_obj_set_size(prev, 40, 30);
    lv_obj_add_event_cb(prev, month_cb, LV_EVENT_CLICKED, k);
    k->cal_title = ui_label(head, "", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_flex_grow(k->cal_title, 1);
    lv_obj_set_style_text_align(k->cal_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_t *next = ui_set_button(s, head, LV_SYMBOL_RIGHT, NULL);
    lv_obj_set_size(next, 40, 30);
    lv_obj_set_user_data(next, (void *)1);
    lv_obj_add_event_cb(next, month_cb, LV_EVENT_CLICKED, k);
    lv_obj_t *wd = box(cal, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(wd, 2, 0);
    static const char *const WD[] = { "Mo", "Tu", "We", "Th", "Fr", "Sa", "Su" };
    for (int i = 0; i < 7; ++i) {
        lv_obj_t *l = small(wd, WD[i], UI_C(TEXT2));
        lv_obj_set_width(l, 44);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    }
    k->cal_grid = box(cal, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_column(k->cal_grid, 2, 0);
    lv_obj_set_style_pad_row(k->cal_grid, 2, 0);
    for (int i = 0; i < 42; ++i) {
        lv_obj_t *b = ui_btn(k->cal_grid, NULL, "");
        lv_obj_set_size(b, 44, 28);
        lv_obj_set_style_pad_all(b, 0, 0);
        lit_when_checked(b);
        lv_obj_add_event_cb(b, day_cb, LV_EVENT_CLICKED, k);
        k->day[i] = b;
    }
    ui_gridnav(k->cal_grid, LV_GRIDNAV_CTRL_NONE);
    lv_group_add_obj(grp, k->cal_grid);

    lv_obj_t *fr = box(left, LV_FLEX_FLOW_ROW);
    lv_obj_set_width(small(fr, "From", UI_C(TEXT2)), 44);
    k->from_lbl = ui_label(fr, "", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_width(k->from_lbl, 130);
    k->from_ta = ui_set_text(s, fr, g.from_hm, 5, 92);
    lv_obj_t *tr = box(left, LV_FLEX_FLOW_ROW);
    lv_obj_set_width(small(tr, "To", UI_C(TEXT2)), 44);
    k->to_lbl = ui_label(tr, "", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_width(k->to_lbl, 130);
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
    k->found = ui_label(top, "Results", VG_FONT_LG_LV, UI_C(TEXT));
    lv_obj_set_flex_grow(k->found, 1);
    lv_label_set_long_mode(k->found, LV_LABEL_LONG_DOT);
    k->selall = ui_set_button(s, top, NULL, "Choose all");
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
    lv_obj_set_width(small(dr, "To", UI_C(TEXT2)), 70);
    k->dest_dd = dd(s, dr, "None", 0, 520);
    lv_obj_add_event_cb(k->dest_dd, dest_cb, LV_EVENT_VALUE_CHANGED, k);
    k->dest_note = ui_set_note(right, "", UI_C(TEXT2));

    lv_obj_t *or = box(right, LV_FLEX_FLOW_ROW);
    lv_obj_set_width(small(or, "Files", UI_C(TEXT2)), 70);
    /* Classic MP4 only where the store makes it. */
    int fs = BK()->faststart && BK()->faststart();
    k->layout_dd = dd(s, or, fs ? "Fragmented MP4\nMP4 (index first)" : "Fragmented MP4", fs ? g.layout : 0, 196);
    if (!fs) lv_obj_add_state(k->layout_dd, LV_STATE_DISABLED);
    k->gaps_dd = dd(s, or, "Gaps kept\nGaps removed\nA file per span", g.gaps, 172);
    k->split_dd = dd(s, or, "Size: auto\nUp to 512 MB\nUp to 1 GB\nUp to 2 GB", g.split, 150);
    lv_obj_t *er = box(right, LV_FLEX_FLOW_ROW);
    lv_obj_set_width(small(er, "", UI_C(TEXT2)), 70);
    k->eject_sw = ui_set_switch(s, er, g.eject);
    ui_label(er, "Unmount when done (safe to remove)", VG_FONT_MD_LV, UI_C(TEXT));
    ui_set_note(right, "CAM<n>_<name>_<start>-<end>.mp4 in vigil-backup on the destination; each file plays "
                       "on its own (VLC, a browser).", UI_C(TEXT2));
    k->go = ui_set_button(s, right, LV_SYMBOL_DOWNLOAD, "Back up");
    ui_btn_accent(k->go);
    lv_obj_add_event_cb(k->go, go_cb, LV_EVENT_CLICKED, k);

    ui_set_hide_actions(s);
    cal_build(k);
    dests_load(k);
    results_build(k);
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
    if (g_search == k) g_search = NULL;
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
    case UI_BAK_QUEUED:  return "queued";
    case UI_BAK_RUNNING: return "under way";
    case UI_BAK_DONE:    return "done";
    case UI_BAK_FAILED:  return "failed";
    default:             return "cancelled";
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
    if (BK()->cancel(id) == 0) ui_toast(UI_TOAST_OK, "Backup %u cancelled", id);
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
    if (ok) ui_toast(UI_TOAST_OK, "%s", msg[0] ? msg : "Unmounted: safe to remove");
    else ui_toast(UI_TOAST_BAD, "%s", msg);
}

static void eject_cb(lv_event_t *e)
{
    jobs_t *J = lv_event_get_user_data(e);
    unsigned id = (unsigned)(uintptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    for (int i = 0; i < J->n; ++i)
        if (J->j[i].id == id) {
            char err[200] = "";
            int jid = BK()->eject(J->j[i].dest, err, sizeof err);
            if (jid <= 0) ui_toast(UI_TOAST_BAD, "%s", err[0] ? err : "Cannot unmount it");
            else ui_set_follow_job(J->s, jid, J->c[i].eject_lbl, eject_done, NULL);
        }
}

static void speed_text(unsigned bps, char *out, size_t cap)
{
    if (bps >= 1000000) snprintf(out, cap, "%.1f MB/s", bps / 1e6);
    else snprintf(out, cap, "%u KB/s", bps / 1000);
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
    lv_label_set_text_fmt(c->title, "Backup %u to %s: %s", j->id, j->label[0] ? j->label : j->dest,
                          state_word(j->state));
    lv_obj_set_style_text_color(c->title, state_color(j->state), 0);
    double pct = j->state == UI_BAK_DONE ? 100.0 : j->total ? (double)j->done * 100.0 / (double)j->total : 0;
    if (pct > 100) pct = 100;
    lv_obj_set_width(c->fill, LV_PCT((int)(pct + 0.5)));
    lv_obj_set_style_bg_color(c->fill, j->state == UI_BAK_FAILED ? UI_C(BAD) : j->state == UI_BAK_DONE ? UI_C(OK)
                                                                                                   : UI_C(ACCENT), 0);
    char a[24], b[24], sp[24], eta[24];
    ui_set_size_text(j->done, a, sizeof a);
    ui_set_size_text(j->total, b, sizeof b);
    if (j->state == UI_BAK_QUEUED) lv_label_set_text(c->stats, "Waiting for the backup before it");
    else if (j->state == UI_BAK_RUNNING && !j->planned) lv_label_set_text(c->stats, "Looking up the recordings");
    else if (j->state == UI_BAK_RUNNING) {
        speed_text(j->bps, sp, sizeof sp);
        eta_text(j->eta, eta, sizeof eta);
        lv_label_set_text_fmt(c->stats, "%s of %s   file %d of %d   %s   %s left%s", a, b,
                              j->cur >= 0 ? j->cur + 1 : j->files_done, j->n_files, sp, eta,
                              j->held ? "   waiting: recording is busy" : "");
    } else if (j->state == UI_BAK_DONE) {
        /* vigild's own summary: files, size, and what could not be read */
        lv_label_set_text(c->stats, j->msg[0] ? j->msg : "done");
    } else {
        lv_label_set_text_fmt(c->stats, "%d of %d file%s written, %s", j->files_done, j->n_files,
                              j->n_files == 1 ? "" : "s", a);
    }
    if (c->msg) {
        char m[240] = "";
        if (j->state != UI_BAK_DONE) snprintf(m, sizeof m, "%s", j->msg);
        else if (j->ejected && !strstr(j->msg, "safe to remove"))
            snprintf(m, sizeof m, "%s unmounted: safe to remove", j->dest);
        lv_label_set_text(c->msg, m);
        if (m[0]) lv_obj_remove_flag(c->msg, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(c->msg, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_text_color(c->msg, j->state == UI_BAK_DONE ? UI_C(OK) : j->state == UI_BAK_CANCELLED
                                                                                 ? UI_C(WARN) : UI_C(BAD), 0);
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
            char sz[56], line[160];
            if (f[k].state == UI_BAK_F_DONE) ui_set_size_text(f[k].bytes, sz, sizeof sz);
            else if (f[k].state == UI_BAK_F_WRITING) {
                char s1[24];
                ui_set_size_text(j->cur_bytes, s1, sizeof s1);
                ui_set_size_text(f[k].est, a, sizeof a);
                snprintf(sz, sizeof sz, "%s of %s", s1, a);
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
            small(c->files, j->n_files - n == 1 ? "and 1 more file" : "and more files", UI_C(TEXT2));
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
        ui_label(pane, "No backups yet.", VG_FONT_LG_LV, UI_C(TEXT));
        ui_set_note(pane, "Search finds the recordings: tick the spans, choose where they go, Back up. The backups "
                          "run in vigild and go on when this page is left.", UI_C(TEXT2));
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
        int disk = j->dest[0] && strcmp(j->dest, "nas") && strcmp(j->dest, "dir");
        if (j->state <= UI_BAK_RUNNING) {
            lv_obj_t *b = ui_set_button(J->s, top, LV_SYMBOL_STOP, "Cancel");
            lv_obj_set_user_data(b, (void *)(uintptr_t)j->id);
            lv_obj_add_event_cb(b, cancel_cb, LV_EVENT_CLICKED, J);
        } else {
            if (j->state == UI_BAK_DONE && disk && !j->ejected) {
                char t[64];
                snprintf(t, sizeof t, "Unmount %s", j->dest);
                lv_obj_t *b = ui_set_button(J->s, top, LV_SYMBOL_EJECT, t);
                lv_obj_set_user_data(b, (void *)(uintptr_t)j->id);
                lv_obj_add_event_cb(b, eject_cb, LV_EVENT_CLICKED, J);
            }
            lv_obj_t *b = ui_set_button(J->s, top, LV_SYMBOL_TRASH, "Remove");
            lv_obj_set_user_data(b, (void *)(uintptr_t)j->id);
            lv_obj_add_event_cb(b, forget_cb, LV_EVENT_CLICKED, J);
        }
        lv_obj_t *track = lv_obj_create(p);
        ui_plain(track);
        lv_obj_set_size(track, LV_PCT(100), 8);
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
        ui_not_yet("Backup");
        return;
    }
    const ui_set_item_t items[] = {
        { TR(S_SEARCH), &ui_icon_nav_search, search_open, NULL, NULL, NULL, search_close },
        { TR(S_JOBS), &ui_icon_nav_export, jobs_open, NULL, NULL, NULL, jobs_close },
    };
    memcpy(g_items, items, sizeof items);
    /* A backup under way: the page shows it first. */
    ui_settings_open(TR(S_BACKUP), g_items, 2, any_active() ? PAGE_JOBS : PAGE_SEARCH);
}

/* Back up [from, to) of channel `ch`: the job's id, or -1 (a toast says why). */
static int range_backup(int ch, unsigned long long from, unsigned long long to, const char *what)
{
    const ui_vbackup_t *b = BK();
    char cam[48];
    cam_text(ch + 1, cam, sizeof cam);
    if (!b || !b->available || !b->available()) {
        ui_toast(UI_TOAST_WARN, "No recordings to back up here");
        return -1;
    }
    ui_bak_dest_t d[DESTS];
    int nd = b->dests(d, DESTS), pick = -1;
    for (int i = 0; i < nd && pick < 0; ++i)
        if (d[i].usable && !d[i].recording) pick = i;
    if (pick < 0) {
        ui_toast(UI_TOAST_WARN, "No USB disk or share to back up to: plug one in");
        return -1;
    }
    ui_bak_row_t rows[32];
    int n = b->search(1u << ch, 0, from, to, 0, rows, 32);
    if (n <= 0) {
        ui_toast(UI_TOAST_WARN, "Nothing recorded on %s %s", cam, what);
        return -1;
    }
    /* Only the range asked for, not the whole spans around it. */
    for (int i = 0; i < n && i < 32; ++i) {
        if (rows[i].from_us < from) rows[i].from_us = from;
        if (rows[i].to_us > to) rows[i].to_us = to;
    }
    ui_bak_req_t r = { rows, n < 32 ? n : 32, 0, UI_BAK_LAYOUT_FRAG, UI_BAK_GAPS_KEEP, 0, 0, 0, "", "" };
    snprintf(r.dest, sizeof r.dest, "%s", d[pick].id);
    const char *who = ui_session_user();
    snprintf(r.user, sizeof r.user, "%s", who ? who : "");
    char err[200] = "";
    int id = b->start(&r, err, sizeof err);
    if (id <= 0) {
        ui_toast(UI_TOAST_BAD, "%s", err[0] ? err : "The backup cannot start");
        return -1;
    }
    ui_toast(UI_TOAST_OK, "Backing up %s %s to %s", cam, what, d[pick].label);
    return id;
}

int ui_vbackup_quick(int ch, int minutes)
{
    unsigned long long to = (unsigned long long)now_s() * 1000000, from = to - (unsigned long long)minutes * 60000000;
    char what[48];
    snprintf(what, sizeof what, "in the last %d minutes", minutes);
    return range_backup(ch, from, to, what);
}

int ui_vbackup_range(int ch, unsigned long long from_us, unsigned long long to_us)
{
    return range_backup(ch, from_us, to_us, "around the event");
}
