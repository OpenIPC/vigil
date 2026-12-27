/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_set_storage.c — Storage: Basic, Schedule, Record Mode, Disk Manager, RAID
 * (ui_set_raid.c), Disk Groups, Disk Quota, Disk Maintenance (ui_set_maint.c), Network Storage
 * (docs/management.md).
 *
 *   Basic            record.on_full, Block size (record.block: the
 *                    segments' block_min or block_mb), the event images' share; no
 *                    directory: each disk recorded onto has its own
 *   Schedule         per channel (or All), a Record week and a Snapshot
 *                    week (tabs), each day a row per kind of event
 *                    (continuous, motion, alarm, AI, POS), half hours
 *                    painted on one grid object (ui_week);
 *                    record.pre_s and post_s, the event rows' seconds
 *                    before and after an event; snapshot.interval
 *   Record Mode      per channel (or All): main stream and sub-stream
 *                    Auto (the Record week), Manual, Stop; snapshots On
 *                    or Off (cameras[].record_main, record_sub, snapshots)
 *   Disk Manager     the disks and partitions, Format (the name typed to
 *                    confirm), Mount, Unmount, a surface scan under way;
 *                    what is recorded onto (record_targets: Record, Read
 *                    only, Remove), each with its role, group, state,
 *                    health, use and oldest video; refreshed every 2 s
 *   RAID             arrays of the disks (ui_set_raid.c)
 *   Disk Groups      the groups (made, renamed, deleted), their disks and
 *                    shares, and per channel the group of its main stream,
 *                    its sub-stream and its snapshots
 *   Disk Quota       per camera: the most gigabytes and days of its main
 *                    stream and of its recorded sub-stream
 *   Disk Maintenance SMART and the surface scan (ui_set_maint.c)
 *   Network Storage  the shares (nas: SMB, NFS and FTP), each with its state;
 *                    Add and Edit in a window (the type's fields, Test,
 *                    what the kernel cannot mount), Remove asks first
 *
 * Settings go through model->save like every form: validated, saved
 * atomically, applied by the main loop. Disk work is a job of the
 * management layer, followed on a timer. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "icons.h"
#include "ui_i18n.h"
#include "ui_osk.h"
#include "ui_settings.h"
#include "ui_theme.h"
#include "ui_week.h"

#define VAL_MAX   512
#define FIELDS    16
#define CAMS      UI_REC_CAMS
#define DISKS     24
#define REFRESH_MS 2000

static const ui_mgmt_t *MG(void) { return ui_model()->mgmt; }
static int managed(void) { return MG() && MG()->managed && MG()->managed(); }

/* ---- the model's settings, as text ------------------------------------------------ */

static int field_of(int sec, const char *key)
{
    const ui_section_t *s = &ui_model()->sections[sec];
    for (int i = 0; i < s->n_fields; ++i)
        if (!strcmp(s->fields[i].key, key)) return i;
    return -1;
}

static unsigned generation(void)
{
    return ui_model()->config_generation ? ui_model()->config_generation() : 0;
}

/* An array or object section's items as text: n_items x n_fields. */
typedef struct {
    int    sec, n_fields, n_items;
    char (*v)[VAL_MAX];             /* n_items * n_fields */
} rows_t;

static int rows_load(rows_t *r, const char *key)
{
    memset(r, 0, sizeof *r);
    r->sec = ui_set_section_index(key);
    if (r->sec < 0) return -1;
    const ui_section_t *s = &ui_model()->sections[r->sec];
    r->n_fields = s->n_fields;
    r->n_items = s->is_array ? ui_model()->item_count(r->sec) : 1;
    r->v = calloc((size_t)(r->n_items ? r->n_items : 1) * (size_t)r->n_fields, VAL_MAX);
    if (!r->v) return -1;
    for (int k = 0; k < r->n_items; ++k)
        for (int f = 0; f < r->n_fields; ++f)
            ui_model()->get_value(r->sec, s->is_array ? k : -1, f, r->v[k * r->n_fields + f], VAL_MAX);
    return 0;
}

static void rows_free(rows_t *r)
{
    free(r->v);
    r->v = NULL;
}

static char *cell(rows_t *r, int item, const char *key)
{
    int f = field_of(r->sec, key);
    return f < 0 ? NULL : r->v[item * r->n_fields + f];
}

/* Save `n` items of `vals` (n x n_fields strings) into section `sec`;
 * a toast says how it went. 0 when saved. */
static int save_rows(int sec, int n, char (*vals)[VAL_MAX], unsigned gen, ui_errors_t *errs)
{
    const ui_section_t *s = &ui_model()->sections[sec];
    const char **p = calloc((size_t)(n ? n : 1) * (size_t)s->n_fields, sizeof *p);
    if (!p) return -1;
    for (int i = 0; i < n * s->n_fields; ++i) p[i] = vals[i];
    memset(errs, 0, sizeof *errs);
    ui_save_rc_t rc = ui_model()->save(sec, n, p, NULL, gen, errs);
    free(p);
    switch (rc) {
    case UI_SAVE_OK:
        ui_toast(UI_TOAST_OK, "%s", TR(S_SAVED));
        return 0;
    case UI_SAVE_UNSYNCED:
        ui_toast(UI_TOAST_WARN, "%s", errs->n ? ui_tm(errs->e[0].msg) : _("Saved, but may not survive a power cut"));
        return 0;
    case UI_SAVE_STALE:
        ui_toast(UI_TOAST_WARN, _("Not saved: the settings were changed elsewhere meanwhile. Showing them now."));
        return -1;
    default:
        ui_toast(UI_TOAST_BAD, _("Not saved: %s"), errs->n ? ui_tm(errs->e[0].msg) : _("error"));
        return -1;
    }
}

/* ---- Basic ------------------------------------------------------------------------
 * Settings only. Where recording goes is not one of them: each disk,
 * array or share set to Record in Disk Manager holds its own pool in a
 * directory of its own (record_targets[].dir, "rec"). record.path and
 * record.allow_rootfs stay in the file for older files and the host
 * tests; the recorder never records onto its own flash. */

typedef struct {
    ui_set_t *s;
    rows_t    rec;
    unsigned  gen;
    int       onfull0, img0;
    int       blk0, mb0, min0;          /* record.block (0 time, 1 size), block_mb, block_min; -1 not in this build */
    lv_obj_t *onfull, *img;
    lv_obj_t *blk, *mb, *min;           /* Block size: the drop-down, then the number its choice takes */
} basic_t;

/* Block size's number: megabytes or minutes, as the drop-down says. */
static void blk_show(basic_t *b)
{
    int time = lv_dropdown_get_selected(b->blk) == 0;
    lv_obj_t *on = time ? b->min : b->mb, *off = time ? b->mb : b->min;
    lv_obj_remove_flag(lv_obj_get_parent(on), LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(lv_obj_get_parent(off), LV_OBJ_FLAG_HIDDEN);
}

static void blk_cb(lv_event_t *e) { blk_show(lv_event_get_user_data(e)); }

static void basic_fill(basic_t *b)
{
    lv_dropdown_set_selected(b->onfull, (uint32_t)b->onfull0);
    char m[16];
    if (b->blk) {
        lv_dropdown_set_selected(b->blk, (uint32_t)b->blk0);
        snprintf(m, sizeof m, "%d", b->mb0);
        lv_textarea_set_text(b->mb, m);
        snprintf(m, sizeof m, "%d", b->min0);
        lv_textarea_set_text(b->min, m);
        blk_show(b);
    }
    if (b->img) {
        snprintf(m, sizeof m, "%d", b->img0);
        lv_textarea_set_text(b->img, m);
    }
}

static int basic_load(basic_t *b)
{
    rows_free(&b->rec);
    b->gen = generation();
    if (rows_load(&b->rec, "record") < 0) return -1;
    const char *of = cell(&b->rec, 0, "on_full");
    b->onfull0 = of && !strcmp(of, "stop");
    const char *ip = cell(&b->rec, 0, "images_pct");
    b->img0 = ip ? atoi(ip) : -1;
    const char *bl = cell(&b->rec, 0, "block"), *cm = cell(&b->rec, 0, "block_mb"), *bm = cell(&b->rec, 0, "block_min");
    b->blk0 = bl && cm && bm ? !strcmp(bl, "size") : -1;
    b->mb0 = cm ? atoi(cm) : 0;
    b->min0 = bm ? atoi(bm) : 0;
    return 0;
}

static void *basic_open(ui_set_t *s, lv_obj_t *pane)
{
    basic_t *b = calloc(1, sizeof *b);
    if (!b) return NULL;
    b->s = s;
    if (basic_load(b) < 0) {
        free(b);
        ui_set_hide_actions(s);
        ui_set_note(pane, _("This build has no recording settings."), UI_C(WARN));
        return NULL;
    }
    lv_obj_t *sec = ui_set_section(pane, NULL);
    b->onfull = ui_set_dropdown(s, ui_set_row(sec, _("When the disk is full"),
                                              _("Overwrite: the oldest recordings, whichever camera made them, "
                                              "make room. Stop: nothing is deleted; recording stops with the "
                                              "event \"REC disk full\" until there is room again.")),
                                _("Overwrite\nStop"), 0, 240);
    /* The recordings' segments: what playback, search and backup list. */
    if (b->blk0 >= 0) {
        lv_obj_t *box = ui_set_row(sec, _("Block size"),
                                   _("A continuous recording is cut into segments of this length (Time) or "
                                   "size (Size), each a file in playback's and backup's lists and backed "
                                   "up as a file of its own. A segment also ends where recording stops "
                                   "and where it changes from continuous to event recording."));
        b->blk = ui_set_dropdown(s, box, _("Time\nSize"), 0, 140);
        b->mb = ui_set_number(s, box, b->mb0, 16, 8192);
        b->min = ui_set_number(s, box, b->min0, 1, 120);
        ui_label(lv_obj_get_parent(b->mb), _("MB"), VG_FONT_SM_LV, UI_C(TEXT2));
        ui_label(lv_obj_get_parent(b->min), _("min"), VG_FONT_SM_LV, UI_C(TEXT2));
        lv_obj_add_event_cb(b->blk, blk_cb, LV_EVENT_VALUE_CHANGED, b);
    }
    /* The cameras' AI pictures: their share of the recording disk. */
    if (b->img0 >= 0)
        b->img = ui_set_number(s, ui_set_row(sec, _("Event images (% of the disk)"),
                                             _("The pictures the cameras send with their detections (a car and its "
                                             "plate, a person), kept beside the recordings; the oldest day goes when "
                                             "they take more. A pool made before is not made smaller: the share is "
                                             "then what is free beside it. 0: none kept.")),
                               b->img0, 0, 20);
    basic_fill(b);
    return b;
}

static int basic_dirty(void *st)
{
    basic_t *b = st;
    if (!b) return 0;
    return (int)lv_dropdown_get_selected(b->onfull) != b->onfull0 || (b->img && ui_set_number_get(b->img) != b->img0) ||
           (b->blk && ((int)lv_dropdown_get_selected(b->blk) != b->blk0 || ui_set_number_get(b->mb) != b->mb0 ||
                       ui_set_number_get(b->min) != b->min0));
}

static int basic_save(void *st)
{
    basic_t *b = st;
    if (!b) return 0;
    char(*v)[VAL_MAX] = calloc((size_t)b->rec.n_fields, VAL_MAX);
    if (!v) return -1;
    memcpy(v, b->rec.v, (size_t)b->rec.n_fields * VAL_MAX);
    int f;
    if ((f = field_of(b->rec.sec, "on_full")) >= 0)
        snprintf(v[f], VAL_MAX, "%s", lv_dropdown_get_selected(b->onfull) ? "stop" : "overwrite");
    if (b->img && (f = field_of(b->rec.sec, "images_pct")) >= 0)
        snprintf(v[f], VAL_MAX, "%d", ui_set_number_get(b->img));
    if (b->blk) {
        if ((f = field_of(b->rec.sec, "block")) >= 0)
            snprintf(v[f], VAL_MAX, "%s", lv_dropdown_get_selected(b->blk) ? "size" : "time");
        if ((f = field_of(b->rec.sec, "block_mb")) >= 0) snprintf(v[f], VAL_MAX, "%d", ui_set_number_get(b->mb));
        if ((f = field_of(b->rec.sec, "block_min")) >= 0) snprintf(v[f], VAL_MAX, "%d", ui_set_number_get(b->min));
    }
    ui_errors_t errs;
    int rc = save_rows(b->rec.sec, 1, v, b->gen, &errs);
    free(v);
    if (rc < 0 && errs.n) return -1;
    /* Saved, or stale: what is stored now. */
    basic_load(b);
    basic_fill(b);
    return rc;
}

static void basic_cancel(void *st)
{
    basic_t *b = st;
    if (!b) return;
    basic_load(b);
    basic_fill(b);
}

static void basic_close(void *st)
{
    basic_t *b = st;
    if (!b) return;
    rows_free(&b->rec);
    free(b);
}

/* ---- Schedule ----------------------------------------------------------------------
 * Two weeks per channel, Record and Snapshot (a tab each, the same grid):
 * each day a row per kind of event, painted on one drawn object (not
 * 1680 widgets: the LVGL heap is 1 MiB). An entry of the schedule is one
 * such row of one channel's week (rec_sched.h, config_sched_t). */

#define SLOTS   UI_WEEK_SLOTS
#define EVK     5                       /* kinds of event: a day's rows */
#define WROWS   (7 * EVK)

static const char *const k_days[7] = { "mon", "tue", "wed", "thu", "fri", "sat", "sun" };
#define k_day_names ui_week_day_names
/* The rows' letters and the schedule's event names, SCHED_EV_* order. */
static const char        k_ev_letters[EVK + 1] = "CMAIP";
static const char *const k_ev_keys[EVK] = { "continuous", "motion", "alarm", "ai", "pos" };

enum { TAB_REC, TAB_SNAP, TABS };
static const char *const k_tab_keys[TABS] = { "record", "snapshot" };

typedef char week_t[WROWS][SLOTS + 1];

typedef struct {
    ui_set_t  *s;
    int        sec;
    unsigned   gen;
    int        n, cur, last, tab;       /* cur: a channel's index, or n for All; last: the channel shown before */
    int        ch[CAMS];                /* every channel, 1-based: a week can be set before its camera */
    uint64_t   has_cam;                 /* bit c: channel c + 1 has a camera */
    week_t     week[TABS][CAMS];
    week_t     stored[TABS][CAMS];
    week_t     all;                     /* All's: once painted, every channel's */
    ui_week_t *grid;
    lv_obj_t  *cam, *tab_btn[TABS], *brush_btn[2];
    lv_obj_t  *day_dd;                  /* the day Copy copies: the day last painted, or picked */
    lv_obj_t  *kind_dd;                 /* the rows Always and Clear fill: a kind, or every kind */
    lv_obj_t  *rec_box, *snap_box;      /* what only one tab has */
    lv_obj_t  *pre, *post;              /* record.pre_s, post_s; NULL without them */
    int        pre0, post0;
    lv_obj_t  *every;                   /* snapshot.interval; NULL without it */
    int        every0;
} sched_t;

/* The kinds' colours: the playback's tracks where it has them (the
 * recording, alarm, motion, a person), a colour of their own for POS. */
static lv_color_t slot_color(char c)
{
    switch (c) {
    case 'C': return UI_C(REC);
    case 'M': return UI_C(TRACK_MOTION);
    case 'A': return UI_C(TRACK_ALARM);
    case 'I': return UI_C(TRACK_HUMAN);
    case 'P': return UI_C(ICON_DISPLAY);
    default: return UI_C(PANEL2);
    }
}

static void week_default(week_t w, int tab)
{
    for (int r = 0; r < WROWS; ++r) {
        memset(w[r], tab == TAB_REC && r % EVK == 0 ? 'C' : '-', SLOTS);
        w[r][SLOTS] = 0;
    }
}

static int week_is_default(week_t w, int tab)
{
    week_t d;
    week_default(d, tab);
    return !memcmp(d, w, sizeof d);
}

static int row_empty(const char *row) { return strspn(row, "-") == SLOTS; }

static char (*shown(sched_t *sc))[SLOTS + 1]
{
    return sc->cur >= sc->n ? sc->all : sc->week[sc->tab][sc->cur];
}

/* All shows the channel shown before it; painted, it is every channel's. */
static void sched_show(sched_t *sc)
{
    if (sc->cur >= sc->n) memcpy(sc->all, sc->week[sc->tab][sc->last], sizeof sc->all);
    ui_week_show(sc->grid, shown(sc));
    for (int t = 0; t < TABS; ++t) lv_obj_set_state(sc->tab_btn[t], LV_STATE_CHECKED, t == sc->tab);
    if (sc->rec_box) lv_obj_update_flag(sc->rec_box, LV_OBJ_FLAG_HIDDEN, sc->tab != TAB_REC);
    if (sc->snap_box) lv_obj_update_flag(sc->snap_box, LV_OBJ_FLAG_HIDDEN, sc->tab != TAB_SNAP);
}

static void all_apply(sched_t *sc)
{
    if (sc->cur < sc->n) return;
    for (int c = 0; c < sc->n; ++c) memcpy(sc->week[sc->tab][c], sc->all, sizeof sc->all);
}

/* A paint: All's week to every channel, and Copy's day follows it. */
static void painted(void *user)
{
    sched_t *sc = user;
    all_apply(sc);
    if (sc->day_dd) lv_dropdown_set_selected(sc->day_dd, (uint32_t)(sc->grid->cy / EVK));
}

static void brush_set(sched_t *sc, int i)
{
    sc->grid->brush = i == 0 ? 'C' : '-';
    for (int k = 0; k < 2; ++k) lv_obj_set_state(sc->brush_btn[k], LV_STATE_CHECKED, k == i);
}

static void brush_cb(lv_event_t *e)
{
    sched_t *sc = lv_event_get_user_data(e);
    lv_obj_t *b = lv_event_get_target(e);
    for (int i = 0; i < 2; ++i)
        if (sc->brush_btn[i] == b) brush_set(sc, i);
}

static void tab_cb(lv_event_t *e)
{
    sched_t *sc = lv_event_get_user_data(e);
    lv_obj_t *b = lv_event_get_target(e);
    for (int t = 0; t < TABS; ++t)
        if (sc->tab_btn[t] == b) sc->tab = t;
    sched_show(sc);
}

static void cam_cb(lv_event_t *e)
{
    sched_t *sc = lv_event_get_user_data(e);
    if (sc->cur < sc->n) sc->last = sc->cur;
    sc->cur = ui_chan_pick_get(sc->cam);
    sched_show(sc);
}

enum { ACT_COPY_DAY, ACT_ALWAYS, ACT_CLEAR };

/* Copy: the picked day's rows (every kind) to the other six days. Always
 * and Clear: the picked kind's rows all week, drawn or empty, the other
 * kinds' as they are; "All events" every kind's (Always: each row its own
 * letter all week). */
static void act_cb(lv_event_t *e)
{
    sched_t *sc = lv_event_get_user_data(e);
    int act = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    char(*w)[SLOTS + 1] = shown(sc);
    int day = sc->day_dd ? (int)lv_dropdown_get_selected(sc->day_dd) : sc->grid->cy / EVK;
    int kind = sc->kind_dd ? (int)lv_dropdown_get_selected(sc->kind_dd) : EVK;
    if (day < 0 || day > 6) day = 0;
    switch (act) {
    case ACT_COPY_DAY:
        for (int d = 0; d < 7; ++d)
            if (d != day) memcpy(w[d * EVK], w[day * EVK], (size_t)EVK * (SLOTS + 1));
        ui_toast(UI_TOAST_OK, _("%s copied to every day"), _(k_day_names[day]));
        break;
    case ACT_ALWAYS:
    case ACT_CLEAR:
        for (int d = 0; d < 7; ++d)
            for (int k = 0; k < EVK; ++k)
                if (kind >= EVK || k == kind)
                    memset(w[d * EVK + k], act == ACT_ALWAYS ? k_ev_letters[k] : '-', SLOTS);
        break;
    }
    all_apply(sc);
    lv_obj_invalidate(sc->grid->obj);
}

static lv_obj_t *act_btn(sched_t *sc, lv_obj_t *row, const char *sym, const char *text, int act)
{
    lv_obj_t *b = ui_set_button(sc->s, row, sym, text);
    lv_obj_set_user_data(b, (void *)(intptr_t)act);
    lv_obj_add_event_cb(b, act_cb, LV_EVENT_CLICKED, sc);
    return b;
}

/* The bits an entry's letter stands for: its event's, or an older
 * entry's C (continuous) and M (motion, AI and alarms). */
static unsigned entry_bits(const char *event, char l)
{
    if (l == '-' || !l) return 0;
    if (!event || !event[0]) return l == 'M' ? 1u << 1 | 1u << 2 | 1u << 3 : 1u;
    for (int k = 0; k < EVK; ++k)
        if (!strcmp(event, k_ev_keys[k])) return 1u << k;
    return 0;
}

static int sched_tab_of(const char *kind) { return kind && !strcmp(kind, "snapshot") ? TAB_SNAP : TAB_REC; }

static void sched_load(sched_t *sc)
{
    sc->gen = generation();
    rows_t r;
    for (int t = 0; t < TABS; ++t)
        for (int c = 0; c < sc->n; ++c) week_default(sc->week[t][c], t);
    if (rows_load(&r, "schedule") == 0) {
        uint64_t seen[TABS] = { 0 };    /* a channel's week given: its default goes */
        for (int i = 0; i < r.n_items; ++i) {
            const char *cs = cell(&r, i, "camera"), *ev = cell(&r, i, "event");
            int ch = cs ? atoi(cs) : 0, t = sched_tab_of(cell(&r, i, "kind"));
            for (int c = 0; c < sc->n; ++c) {
                if (sc->ch[c] != ch) continue;
                if (!(seen[t] >> c & 1))
                    for (int k = 0; k < WROWS; ++k) memset(sc->week[t][c][k], '-', SLOTS);
                seen[t] |= 1ull << c;
                for (int d = 0; d < 7; ++d) {
                    const char *v = cell(&r, i, k_days[d]);
                    if (!v || strlen(v) != SLOTS) continue;
                    for (int h = 0; h < SLOTS; ++h) {
                        unsigned b = entry_bits(ev, v[h]);
                        for (int k = 0; k < EVK; ++k)
                            if (b >> k & 1) sc->week[t][c][d * EVK + k][h] = k_ev_letters[k];
                    }
                }
            }
        }
        rows_free(&r);
    }
    memcpy(sc->stored, sc->week, sizeof sc->stored);
    sc->pre0 = 5;
    sc->post0 = 10;
    if (rows_load(&r, "record") == 0) {
        const char *pre = cell(&r, 0, "pre_s"), *post = cell(&r, 0, "post_s");
        if (pre) sc->pre0 = atoi(pre);
        if (post) sc->post0 = atoi(post);
        rows_free(&r);
    }
    sc->every0 = 60;
    if (rows_load(&r, "snapshot") == 0) {
        const char *iv = cell(&r, 0, "interval");
        if (iv) sc->every0 = atoi(iv);
        rows_free(&r);
    }
}

/* The numbers as stored. */
static void sched_numbers(sched_t *sc)
{
    char v[16];
    if (sc->pre) {
        snprintf(v, sizeof v, "%d", sc->pre0);
        lv_textarea_set_text(sc->pre, v);
    }
    if (sc->post) {
        snprintf(v, sizeof v, "%d", sc->post0);
        lv_textarea_set_text(sc->post, v);
    }
    if (sc->every) {
        snprintf(v, sizeof v, "%d", sc->every0);
        lv_textarea_set_text(sc->every, v);
    }
}

/* A legend's dot and its word. */
static void legend(lv_obj_t *row, lv_color_t c, const char *text)
{
    lv_obj_t *sw = lv_obj_create(row);
    ui_plain(sw);
    lv_obj_set_size(sw, UI_PX(12), UI_PX(12));
    lv_obj_set_style_radius(sw, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(sw, c, 0);
    lv_obj_set_style_bg_opa(sw, LV_OPA_COVER, 0);
    lv_obj_t *l = ui_label(row, text, VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_set_style_pad_right(l, VG_SPACE_MD, 0);
}

static void *sched_open(ui_set_t *s, lv_obj_t *pane)
{
    sched_t *sc = calloc(1, sizeof *sc);
    if (!sc) return NULL;
    sc->s = s;
    sc->sec = ui_set_section_index("schedule");
    if (sc->sec < 0 || field_of(sc->sec, "event") < 0) {
        ui_set_hide_actions(s);
        ui_set_note(pane, _("This build has no recording schedule."), UI_C(TEXT2));
        free(sc);
        return NULL;
    }
    sc->n = ui_set_channels(sc->ch, CAMS, &sc->has_cam);
    for (int c = 0; c < sc->n; ++c) ++sc->ch[c];
    sched_load(sc);

    /* The channels and All after them, on a row of their own (sixteen
     * squares and the tabs do not fit one). */
    lv_obj_t *top = ui_set_hbox(pane);
    ui_label(top, TR(S_CHANNEL), VG_FONT_MD_LV, UI_C(TEXT));
    sc->cam = ui_set_chan_pick(s, top, NULL, 0, 0);
    ui_chan_pick_add_last(sc->cam, TR(S_ALL));
    lv_obj_add_event_cb(sc->cam, cam_cb, LV_EVENT_VALUE_CHANGED, sc);
    ui_chan_pick_fit(sc->cam);
    top = ui_set_hbox(pane);
    static const ui_str_t tab_text[TABS] = { S_RECORD, S_SNAPSHOT };
    for (int t = 0; t < TABS; ++t) {
        sc->tab_btn[t] = ui_set_button(s, top, NULL, TR(tab_text[t]));
        lv_obj_add_event_cb(sc->tab_btn[t], tab_cb, LV_EVENT_CLICKED, sc);
    }
    lv_obj_t *brushes = ui_set_hbox(top);
    lv_obj_set_style_pad_left(brushes, VG_SPACE_XL, 0);
    sc->brush_btn[0] = ui_set_button(s, brushes, LV_SYMBOL_EDIT, TR(S_DRAW));
    sc->brush_btn[1] = ui_set_button(s, brushes, LV_SYMBOL_CLOSE, TR(S_ERASE));
    for (int i = 0; i < 2; ++i) lv_obj_add_event_cb(sc->brush_btn[i], brush_cb, LV_EVENT_CLICKED, sc);

    lv_obj_t *panel = ui_set_section(pane, NULL);
    lv_obj_set_style_pad_row(panel, VG_SPACE_MD, 0);     /* the legend off the grid's last row */
    sc->grid = ui_week_create(panel, ui_set_group(s), sc->week[0][0], slot_color);
    if (!sc->grid) {
        free(sc);
        return NULL;
    }
    ui_week_rows(sc->grid, EVK, k_ev_letters);
    sc->grid->changed = painted;
    sc->grid->user = sc;
    brush_set(sc, 0);
    lv_obj_t *leg = ui_set_hbox(panel);
    lv_obj_set_style_pad_column(leg, VG_SPACE_SM, 0);
    static const ui_str_t ev_text[EVK] = { S_EV_CONTINUOUS, S_EV_MOTION, S_EV_ALARM, S_EV_AI, S_EV_POS };
    for (int k = 0; k < EVK; ++k) legend(leg, slot_color(k_ev_letters[k]), TR(ev_text[k]));

    /* Copy: a day picked (the day last painted, by default) to the other
     * days. Always and Clear: the rows of the kind picked, or of every one. */
    lv_obj_t *acts = ui_set_hbox(pane);
    char days[7 * 24] = "";
    for (int d = 0; d < 7; ++d) {
        size_t l = strlen(days);
        snprintf(days + l, sizeof days - l, "%s%s", d ? "\n" : "", _(k_day_names[d]));
    }
    sc->day_dd = ui_set_dropdown(s, acts, days, 0, 110);
    act_btn(sc, acts, LV_SYMBOL_COPY, TR(S_COPY_DAY), ACT_COPY_DAY);
    lv_obj_t *fill = ui_set_hbox(acts);
    lv_obj_set_style_pad_left(fill, VG_SPACE_XL, 0);
    char kinds[256] = "";
    for (int k = 0; k < EVK; ++k) {
        size_t l = strlen(kinds);
        snprintf(kinds + l, sizeof kinds - l, "%s\n", TR(ev_text[k]));
    }
    size_t kl = strlen(kinds);
    snprintf(kinds + kl, sizeof kinds - kl, "%s", _("All events"));
    sc->kind_dd = ui_set_dropdown(s, fill, kinds, 0, 190);
    act_btn(sc, fill, NULL, TR(S_ALWAYS), ACT_ALWAYS);
    act_btn(sc, fill, NULL, TR(S_CLEAR), ACT_CLEAR);
    ui_set_note(pane, _("Each day has a row per kind of event: a half hour records (takes pictures) when its "
                      "Continuous row is drawn, or the row of an event that goes on. Draw or Erase with a click or "
                      "a drag; with a keyboard the arrows move over the rows and Space paints. Copy copies the day "
                      "picked (the day last drawn on) to the other days; Always and Clear fill or empty the rows of "
                      "the kind picked, or of every kind, all week. All: what is drawn is every channel's. A "
                      "channel with nothing drawn on Record records all the time."),
                UI_C(TEXT2));
    rows_t r;
    if (rows_load(&r, "record") == 0) {
        int has = field_of(r.sec, "pre_s") >= 0 && field_of(r.sec, "post_s") >= 0;
        rows_free(&r);
        if (has) {
            sc->rec_box = ui_set_section(pane, NULL);
            sc->pre = ui_set_number(s, ui_set_row(sc->rec_box, _("Before an event (s)"),
                                                  _("Event rows: the recording starts this long before the event, "
                                                  "from the last seconds kept in memory (whole GOPs: up to one "
                                                  "more).")),
                                    sc->pre0, 0, 30);
            sc->post = ui_set_number(s, ui_set_row(sc->rec_box, _("After it ends (s)"),
                                                   _("Event rows: the recording goes on this long after the event "
                                                   "ends (an alarm keeps its own record time, the longer counts).")),
                                     sc->post0, 0, 3600);
        }
    }
    if (rows_load(&r, "snapshot") == 0) {
        int has = field_of(r.sec, "interval") >= 0;
        rows_free(&r);
        if (has) {
            sc->snap_box = ui_set_section(pane, NULL);
            sc->every = ui_set_number(s, ui_set_row(sc->snap_box, TR(S_SNAP_EVERY),
                                                    _("Event rows take Pictures per event (Events > Actions) as the "
                                                    "event starts.")),
                                      sc->every0, 5, 86400);
        }
    }
    sched_show(sc);
    return sc;
}

static int numbers_dirty(const sched_t *sc)
{
    return (sc->pre && ui_set_number_get(sc->pre) != sc->pre0) ||
           (sc->post && ui_set_number_get(sc->post) != sc->post0) ||
           (sc->every && ui_set_number_get(sc->every) != sc->every0);
}

static int sched_dirty(void *st)
{
    sched_t *sc = st;
    return sc && (memcmp(sc->week, sc->stored, sizeof sc->week) != 0 || numbers_dirty(sc));
}

/* One number of an object section, saved into it as it is now. */
static int number_save(const char *section, const char *key, lv_obj_t *ta, int was)
{
    rows_t r;
    if (!ta || ui_set_number_get(ta) == was) return 0;
    unsigned gen = generation();
    if (rows_load(&r, section) < 0) return -1;
    int f = field_of(r.sec, key), rc = 0;
    if (f >= 0) {
        snprintf(r.v[f], VAL_MAX, "%d", ui_set_number_get(ta));
        ui_errors_t errs;
        rc = save_rows(r.sec, 1, r.v, gen, &errs);
    }
    rows_free(&r);
    return rc;
}

/* An entry of the schedule: channel `ch`'s row `k` of week `t`. */
static void entry_put(sched_t *sc, char (*v)[VAL_MAX], int ch, int t, int k, week_t w)
{
    const ui_section_t *sec = &ui_model()->sections[sc->sec];
    for (int f = 0; f < sec->n_fields; ++f) {
        const char *key = sec->fields[f].key;
        snprintf(v[f], VAL_MAX, "%s", sec->fields[f].def ? sec->fields[f].def : "");
        if (!strcmp(key, "camera")) snprintf(v[f], VAL_MAX, "%d", ch);
        else if (!strcmp(key, "kind")) snprintf(v[f], VAL_MAX, "%s", k_tab_keys[t]);
        else if (!strcmp(key, "event")) snprintf(v[f], VAL_MAX, "%s", k_ev_keys[k]);
        for (int d = 0; d < 7; ++d)
            if (!strcmp(key, k_days[d])) snprintf(v[f], VAL_MAX, "%s", w[d * EVK + k]);
    }
}

static int sched_save(void *st)
{
    sched_t *sc = st;
    if (!sc) return 0;
    rows_t r;
    if (rows_load(&r, "schedule") < 0) return -1;
    int nf = r.n_fields, max = ui_model()->sections[sc->sec].max_items;
    char(*v)[VAL_MAX] = calloc((size_t)(max ? max : 1) * (size_t)nf, VAL_MAX);
    if (!v) {
        rows_free(&r);
        return -1;
    }
    int n = 0;
    /* Entries of channels not on this page (a camera removed since) stay. */
    for (int i = 0; i < r.n_items && n < max; ++i) {
        const char *cs = cell(&r, i, "camera");
        int ch = cs ? atoi(cs) : 0, on_page = 0;
        for (int c = 0; c < sc->n; ++c) on_page |= sc->ch[c] == ch;
        if (on_page) continue;
        memcpy(v[n * nf], r.v[i * nf], (size_t)nf * VAL_MAX);
        ++n;
    }
    rows_free(&r);
    /* A week as it is by default is no entry; a Record week with nothing
     * drawn is its continuous row, empty (without it: always on). */
    for (int t = 0; t < TABS; ++t)
        for (int c = 0; c < sc->n; ++c) {
            if (week_is_default(sc->week[t][c], t)) continue;
            int used[EVK], any = 0;
            for (int k = 0; k < EVK; ++k) {
                used[k] = 0;
                for (int d = 0; d < 7; ++d) used[k] |= !row_empty(sc->week[t][c][d * EVK + k]);
                any |= used[k];
            }
            if (!any) used[0] = 1;      /* a Record week with nothing drawn (a Snapshot one is the default) */
            for (int k = 0; k < EVK && n < max; ++k)
                if (used[k]) entry_put(sc, &v[n++ * nf], sc->ch[c], t, k, sc->week[t][c]);
        }
    ui_errors_t errs;
    memset(&errs, 0, sizeof errs);
    int rc = memcmp(sc->week, sc->stored, sizeof sc->week) ? save_rows(sc->sec, n, v, sc->gen, &errs) : 0;
    free(v);
    if (rc == 0) rc = number_save("record", "pre_s", sc->pre, sc->pre0);
    if (rc == 0) rc = number_save("record", "post_s", sc->post, sc->post0);
    if (rc == 0) rc = number_save("snapshot", "interval", sc->every, sc->every0);
    if (rc == 0 || !errs.n) {
        sched_load(sc);
        sched_numbers(sc);
        sched_show(sc);
    }
    return rc;
}

static void sched_cancel(void *st)
{
    sched_t *sc = st;
    if (!sc) return;
    memcpy(sc->week, sc->stored, sizeof sc->week);
    sched_numbers(sc);
    sched_show(sc);
}

static void free_st(void *st) { free(st); }

/* ---- Record Mode ---------------------------------------------------------------------
 * Per channel, whether the main stream and the sub-stream are recorded by
 * the Record week (Auto), all the time (Manual) or never (Stop), and
 * whether pictures are taken by the Snapshot week: radio buttons in a
 * table, a column per channel and All before them, drawn on one object
 * as the schedule's grid is. Kept in cameras[] (record_main, record_sub,
 * snapshots), an empty slot made for a channel without a camera. */

enum { RM_MAIN, RM_SUB, RM_SNAP, RM_PARTS };
static const char *const k_rm_keys[RM_PARTS] = { "record_main", "record_sub", "snapshots" };
/* The values, a row each, and their defaults (cameras[]'s). */
static const char *const k_rm_vals[RM_PARTS][3] = { { "auto", "manual", "stop" },
                                                    { "auto", "manual", "stop" },
                                                    { "on", "off", NULL } };
static const int k_rm_rows[RM_PARTS] = { 3, 3, 2 };
static const unsigned char k_rm_def[RM_PARTS] = { 0, 2, 0 };
#define RM_SEL 8                        /* the rows to choose in */

typedef struct {
    ui_set_t      *s;
    int            n;
    int            ch[CAMS];
    uint64_t       has_cam;
    int            has[RM_PARTS];       /* the field is in this build */
    unsigned char  v[RM_PARTS][CAMS], v0[RM_PARTS][CAMS];
    lv_obj_t      *obj;
    int            cx, cy;              /* the keyboard's cell: column (0 All), row of RM_SEL */
    int            label_w, col_w;
} rmode_t;

#define RM_ROW_H UI_PX(30)

/* Selectable row `i` (of RM_SEL): its part and value. */
static void rm_row(int i, int *part, int *val)
{
    *part = 0;
    while (*part < RM_PARTS - 1 && i >= k_rm_rows[*part]) i -= k_rm_rows[(*part)++];
    *val = i;
}

/* The y of selectable row `i`, under the header and its part's title. */
static int rm_row_y(int i)
{
    int part, val;
    rm_row(i, &part, &val);
    return RM_ROW_H * (1 + i + part + 1);
}

static int rm_chosen(const rmode_t *m, int part, int val, int col)
{
    if (col > 0) return m->v[part][col - 1] == val;
    for (int c = 0; c < m->n; ++c)
        if (m->v[part][c] != val) return 0;
    return m->n > 0;
}

static void rm_draw_cb(lv_event_t *e)
{
    rmode_t *m = lv_event_get_user_data(e);
    lv_obj_t *o = lv_event_get_target(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    lv_draw_label_dsc_t ld;
    lv_draw_label_dsc_init(&ld);
    ld.font = VG_FONT_SM_LV;
    int lh = lv_font_get_line_height(VG_FONT_SM_LV);
    char t[8];
    /* The header: All, then the channels (dimmed without a camera). */
    for (int col = 0; col <= m->n; ++col) {
        int x = a.x1 + m->label_w + col * m->col_w;
        if (col) snprintf(t, sizeof t, "%d", m->ch[col - 1] + 1);
        ld.text = col ? t : TR(S_ALL);
        ld.align = LV_TEXT_ALIGN_CENTER;
        ld.color = !col || m->has_cam >> m->ch[col - 1] & 1 ? UI_C(TEXT) : UI_C(TEXT2);
        lv_area_t la = { x, a.y1 + (RM_ROW_H - lh) / 2, x + m->col_w - 1, a.y1 + (RM_ROW_H + lh) / 2 };
        lv_draw_label(layer, &ld, &la);
    }
    static const ui_str_t titles[RM_PARTS] = { S_MAIN_STREAM, S_SUB_STREAM, S_SNAPSHOT };
    static const ui_str_t words[RM_PARTS][3] = { { S_AUTO, S_MANUAL, S_STOP }, { S_AUTO, S_MANUAL, S_STOP },
                                            { S_ON, S_OFF, S_OFF } };
    lv_draw_rect_dsc_t rd;
    lv_draw_rect_dsc_init(&rd);
    for (int i = 0, part = -1; i < RM_SEL; ++i) {
        int p, val;
        rm_row(i, &p, &val);
        int y = a.y1 + rm_row_y(i);
        if (p != part) {
            part = p;
            ld.font = VG_FONT_MD_LV;
            ld.color = m->has[p] ? UI_C(TEXT) : UI_C(TEXT2);
            ld.align = LV_TEXT_ALIGN_LEFT;
            ld.text = TR(titles[p]);
            int mh = lv_font_get_line_height(VG_FONT_MD_LV);
            lv_area_t la = { a.x1, y - RM_ROW_H + (RM_ROW_H - mh) / 2, a.x2, y - RM_ROW_H + (RM_ROW_H + mh) / 2 };
            lv_draw_label(layer, &ld, &la);
            ld.font = VG_FONT_SM_LV;
        }
        ld.color = UI_C(TEXT2);
        ld.align = LV_TEXT_ALIGN_LEFT;
        ld.text = TR(words[p][val]);
        lv_area_t la = { a.x1 + UI_PX(16), y + (RM_ROW_H - lh) / 2, a.x1 + m->label_w - 1, y + (RM_ROW_H + lh) / 2 };
        lv_draw_label(layer, &ld, &la);
        if (!m->has[p]) continue;
        for (int col = 0; col <= m->n; ++col) {
            int cx = a.x1 + m->label_w + col * m->col_w + m->col_w / 2, cy = y + RM_ROW_H / 2, r = UI_PX(8);
            int on = rm_chosen(m, p, val, col);
            lv_area_t ra = { cx - r, cy - r, cx + r - 1, cy + r - 1 };
            rd.radius = LV_RADIUS_CIRCLE;
            rd.bg_opa = LV_OPA_TRANSP;
            rd.border_width = 2;
            rd.border_opa = LV_OPA_COVER;
            rd.border_color = on ? UI_C(ACCENT) : UI_C(TEXT2);
            lv_draw_rect(layer, &rd, &ra);
            if (on) {
                int d = UI_PX(4);
                lv_area_t da = { cx - d, cy - d, cx + d - 1, cy + d - 1 };
                rd.bg_opa = LV_OPA_COVER;
                rd.bg_color = UI_C(ACCENT);
                rd.border_width = 0;
                lv_draw_rect(layer, &rd, &da);
            }
        }
    }
    /* The keyboard's cell, while the table has the focus. */
    if (lv_obj_has_state(o, LV_STATE_FOCUSED) && ui_keyboard_in_use()) {
        int x = a.x1 + m->label_w + m->cx * m->col_w, y = a.y1 + rm_row_y(m->cy);
        lv_area_t ca = { x + 1, y + 1, x + m->col_w - 2, y + RM_ROW_H - 2 };
        rd.radius = 0;
        rd.bg_opa = LV_OPA_TRANSP;
        rd.border_color = UI_C(FOCUS);
        rd.border_width = 2;
        rd.border_opa = LV_OPA_COVER;
        lv_draw_rect(layer, &rd, &ca);
    }
}

/* Choose row `i`'s value in column `col` (0: every channel). */
static void rm_choose(rmode_t *m, int col, int i)
{
    int p, val;
    rm_row(i, &p, &val);
    if (!m->has[p]) return;
    m->cx = col;
    m->cy = i;
    for (int c = 0; c < m->n; ++c)
        if (!col || c == col - 1) m->v[p][c] = (unsigned char)val;
    lv_obj_invalidate(m->obj);
}

static void rm_press_cb(lv_event_t *e)
{
    rmode_t *m = lv_event_get_user_data(e);
    lv_indev_t *in = lv_indev_active();
    if (!in || lv_indev_get_type(in) != LV_INDEV_TYPE_POINTER) return;
    lv_point_t pt;
    lv_indev_get_point(in, &pt);
    lv_area_t a;
    lv_obj_get_coords(m->obj, &a);
    int x = pt.x - a.x1 - m->label_w, y = pt.y - a.y1;
    if (x < 0 || x / m->col_w > m->n) return;
    for (int i = 0; i < RM_SEL; ++i)
        if (y >= rm_row_y(i) && y < rm_row_y(i) + RM_ROW_H) rm_choose(m, x / m->col_w, i);
}

static void rm_key_cb(lv_event_t *e)
{
    rmode_t *m = lv_event_get_user_data(e);
    switch (lv_event_get_key(e)) {
    case LV_KEY_LEFT: m->cx = m->cx > 0 ? m->cx - 1 : m->n; break;
    case LV_KEY_RIGHT: m->cx = m->cx < m->n ? m->cx + 1 : 0; break;
    case LV_KEY_UP: m->cy = m->cy > 0 ? m->cy - 1 : RM_SEL - 1; break;
    case LV_KEY_DOWN: m->cy = (m->cy + 1) % RM_SEL; break;
    case LV_KEY_ENTER:
    case ' ':
        rm_choose(m, m->cx, m->cy);
        break;
    default:
        return;
    }
    lv_obj_invalidate(m->obj);
    lv_event_stop_processing(e);
}

static void rm_focus_cb(lv_event_t *e) { lv_obj_invalidate(lv_event_get_target(e)); }

static void rm_load(rmode_t *m)
{
    rows_t r;
    for (int p = 0; p < RM_PARTS; ++p)
        for (int c = 0; c < m->n; ++c) m->v[p][c] = k_rm_def[p];
    if (rows_load(&r, "cameras") == 0) {
        for (int p = 0; p < RM_PARTS; ++p) m->has[p] = field_of(r.sec, k_rm_keys[p]) >= 0;
        for (int c = 0; c < m->n; ++c) {
            int k = m->ch[c];
            for (int p = 0; k < r.n_items && p < RM_PARTS; ++p) {
                const char *v = m->has[p] ? cell(&r, k, k_rm_keys[p]) : NULL;
                for (int val = 0; v && val < k_rm_rows[p]; ++val)
                    if (!strcmp(v, k_rm_vals[p][val])) m->v[p][c] = (unsigned char)val;
            }
        }
        rows_free(&r);
    }
    memcpy(m->v0, m->v, sizeof m->v0);
}

static void *rmode_open(ui_set_t *s, lv_obj_t *pane)
{
    rmode_t *m = calloc(1, sizeof *m);
    if (!m) return NULL;
    m->s = s;
    m->n = ui_set_channels(m->ch, CAMS, &m->has_cam);
    rm_load(m);
    if (!m->has[RM_MAIN] && !m->has[RM_SUB] && !m->has[RM_SNAP]) {
        ui_set_hide_actions(s);
        ui_set_note(pane, _("This build has no Record Mode."), UI_C(TEXT2));
        free(m);
        return NULL;
    }
    lv_obj_t *panel = ui_set_section(pane, NULL);
    lv_obj_update_layout(panel);
    m->label_w = UI_PX(150);
    int room = (lv_obj_get_content_width(panel) - m->label_w) / (m->n + 1);
    m->col_w = room < UI_PX(48) ? room : UI_PX(48);
    if (m->col_w < UI_PX(28)) m->col_w = UI_PX(28);
    m->obj = lv_obj_create(panel);
    ui_plain(m->obj);
    lv_obj_remove_flag(m->obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(m->obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(m->obj, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
    lv_obj_set_size(m->obj, m->label_w + (m->n + 1) * m->col_w, rm_row_y(RM_SEL - 1) + RM_ROW_H);
    lv_obj_add_style(m->obj, &ui_st_focus, LV_STATE_FOCUSED);
    lv_obj_add_flag(m->obj, UI_FLAG_ARROWS);
    lv_obj_add_event_cb(m->obj, rm_draw_cb, LV_EVENT_DRAW_MAIN, m);
    lv_obj_add_event_cb(m->obj, rm_press_cb, LV_EVENT_CLICKED, m);
    lv_obj_add_event_cb(m->obj, rm_key_cb, LV_EVENT_KEY | LV_EVENT_PREPROCESS, m);
    lv_obj_add_event_cb(m->obj, rm_focus_cb, LV_EVENT_FOCUSED, m);
    lv_obj_add_event_cb(m->obj, rm_focus_cb, LV_EVENT_DEFOCUSED, m);
    lv_group_add_obj(ui_set_group(s), m->obj);
    ui_set_note(pane, _("Auto: recorded by the schedule's Record week; Manual: all the time; Stop: never. The sub "
                      "stream is recorded beside the main one, into chunks of its own: for playback over slow links "
                      "and many cameras at once, and kept longer where Disk Quota says so. Snapshot On: pictures by "
                      "the schedule's Snapshot week. All sets every channel; a channel without a camera keeps its "
                      "own for the camera added later."),
                UI_C(TEXT2));
    ui_set_note(pane, _("A recorded sub-stream lets Playback play many cameras at once (Operation > Mode, Playback). It "
                      "takes about a tenth to a fifth more disk."),
                UI_C(TEXT2));
    return m;
}

static int rmode_dirty(void *st)
{
    rmode_t *m = st;
    return m && memcmp(m->v, m->v0, sizeof m->v) != 0;
}

/* cameras[] again with the modes as the page has them, every other field
 * as it is read (a redacted password is kept: `origin`). A channel
 * without a camera keeps them in its empty slot, made where there is
 * none yet and they are not the defaults: the camera added there later
 * is put into that slot. */
static int rmode_save(void *st)
{
    rmode_t *m = st;
    if (!rmode_dirty(m)) return 0;
    int sec = ui_set_section_index("cameras");
    if (sec < 0) return -1;
    unsigned gen = generation();
    const ui_section_t *s = &ui_model()->sections[sec];
    int nf = s->n_fields, items = ui_model()->item_count(sec), fp = field_of(sec, "protocol"), fr[RM_PARTS];
    if (fp < 0) return -1;
    for (int p = 0; p < RM_PARTS; ++p) fr[p] = field_of(sec, k_rm_keys[p]);
    if (items > UI_MAX_ITEMS) items = UI_MAX_ITEMS;
    int n = items, max = s->max_items < UI_MAX_ITEMS ? s->max_items : UI_MAX_ITEMS;
    for (int c = 0; c < m->n; ++c) {
        int k = m->ch[c], other = 0;
        for (int p = 0; p < RM_PARTS; ++p) other |= fr[p] >= 0 && m->v[p][c] != k_rm_def[p];
        if (other && k + 1 > n && k < max) n = k + 1;
    }
    char(*v)[VAL_MAX] = calloc((size_t)(n ? n : 1) * (size_t)nf, VAL_MAX);
    const char **pv = calloc((size_t)(n ? n : 1) * (size_t)nf, sizeof *pv);
    int origin[UI_MAX_ITEMS];
    if (!v || !pv) {
        free(v);
        free(pv);
        return -1;
    }
    for (int k = 0; k < n; ++k) {
        origin[k] = k < items ? k : -1;
        for (int f = 0; f < nf; ++f) {
            if (k < items) ui_model()->get_value(sec, k, f, v[k * nf + f], VAL_MAX);
            else snprintf(v[k * nf + f], VAL_MAX, "%s", f == fp ? "" : s->fields[f].def ? s->fields[f].def : "");
            pv[k * nf + f] = v[k * nf + f];
        }
    }
    for (int c = 0; c < m->n; ++c) {
        int k = m->ch[c];
        for (int p = 0; k < n && p < RM_PARTS; ++p)
            if (fr[p] >= 0) snprintf(v[k * nf + fr[p]], VAL_MAX, "%s", k_rm_vals[p][m->v[p][c]]);
    }
    ui_errors_t errs;
    memset(&errs, 0, sizeof errs);
    ui_save_rc_t rc = ui_model()->save(sec, n, pv, origin, gen, &errs);
    memset(v, 0, (size_t)(n ? n : 1) * (size_t)nf * VAL_MAX);   /* camera passwords */
    free(v);
    free(pv);
    switch (rc) {
    case UI_SAVE_OK:
    case UI_SAVE_UNSYNCED:
        ui_toast(UI_TOAST_OK, "%s", TR(S_SAVED));
        rm_load(m);
        lv_obj_invalidate(m->obj);
        return 0;
    case UI_SAVE_STALE:
        ui_toast(UI_TOAST_WARN, _("Not saved: the settings were changed elsewhere meanwhile. Showing them now."));
        rm_load(m);
        lv_obj_invalidate(m->obj);
        return -1;
    default:
        ui_toast(UI_TOAST_BAD, _("Not saved: %s"), errs.n ? ui_tm(errs.e[0].msg) : _("error"));
        return -1;
    }
}

static void rmode_cancel(void *st)
{
    rmode_t *m = st;
    if (!m) return;
    memcpy(m->v, m->v0, sizeof m->v);
    lv_obj_invalidate(m->obj);
}

/* ---- Disk Manager -------------------------------------------------------------------
 * One list of everything that can hold recordings: a row per disk (its
 * one partition on the same row; a partition of its own only where a disk
 * has more than one, or one that leaves much of the disk out), the RAID
 * arrays as disks, the network shares, and a disk recorded onto that is
 * not connected now. Each row says how it is used (Record, Read only,
 * Not used: record_targets), its group, state, health (a link to its
 * SMART in Disk Maintenance), use, and under it the span of its video,
 * with Format and Mount / Unmount. Refreshed every 2 s. */

#define TARGETS 8
#define ROWS    (DISKS + TARGETS + UI_NAS_MAX)

typedef struct {
    int  d;                         /* index in dk->d of the disk or partition named; -1 none */
    int  fs;                        /* index in dk->d of what holds its filesystem; -1 none */
    int  part;                      /* a partition listed under its disk */
    int  share;                     /* index in dk->ns; -1 not a share */
    int  target;                    /* index in dk->t; -1 not recorded onto */
    char name[32];                  /* a new record_targets entry's id comes from it */
    char ident[80];                 /* what that entry names it by: "uuid:...", a share's path */
} drow_t;

typedef struct {
    ui_set_t   *s;
    ui_disk_t   d[DISKS];
    int         n;
    ui_rec_target_t t[TARGETS];
    int         nt;
    ui_nas_state_t ns[UI_NAS_MAX];
    int         nns;
    drow_t      rows[ROWS];
    int         nrows;
    lv_obj_t   *table, *job, *scan;
    lv_obj_t   *fmt, *fmt_title, *fmt_what, *fmt_fs, *fmt_cancel, *fmt_go;
    lv_obj_t   *lim, *lim_title, *lim_gb, *lim_cancel;   /* a target's size limit */
    char        lim_id[24];
    char        target[32], scan_disk[32];
    lv_timer_t *timer, *later;
    lv_obj_t   *depth_title, *depth_box, *depth;   /* Estimated depth: its title, panel and table */
    char       *depth_sig;              /* what the table shows now, to build it only on a change */
} disks_t;

static void list_build(disks_t *dk);

static int has_system_part(const disks_t *dk, const char *disk)
{
    for (int i = 0; i < dk->n; ++i)
        if (!strcmp(dk->d[i].parent, disk) && dk->d[i].system) return 1;
    return 0;
}

static int has_parts(const disks_t *dk, const char *disk)
{
    for (int i = 0; i < dk->n; ++i)
        if (!strcmp(dk->d[i].parent, disk)) return 1;
    return 0;
}

static void depth_refresh(disks_t *dk);

static void refresh(disks_t *dk, int force)
{
    depth_refresh(dk);
    ui_disk_t now[DISKS];
    memset(now, 0, sizeof now);
    int n = MG() && MG()->disks ? MG()->disks(now, DISKS) : 0;
    /* A surface scan under way: a line above the list, and its disk's
     * state says so. */
    char line[200], sd[32];
    ui_maint_scan_line(line, sizeof line, sd, sizeof sd);
    lv_label_set_text(dk->scan, line);
    if (line[0]) lv_obj_remove_flag(dk->scan, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(dk->scan, LV_OBJ_FLAG_HIDDEN);
    if (strcmp(sd, dk->scan_disk)) {
        snprintf(dk->scan_disk, sizeof dk->scan_disk, "%s", sd);
        force = 1;
    }
    ui_rec_target_t tn[TARGETS];
    memset(tn, 0, sizeof tn);
    int nt = MG() && MG()->rec_targets ? MG()->rec_targets(tn, TARGETS) : 0;
    ui_nas_state_t ns[UI_NAS_MAX];
    memset(ns, 0, sizeof ns);
    int nns = MG() && MG()->nas_states ? MG()->nas_states(ns, UI_NAS_MAX) : 0;
    /* The time of a share's last attempt moves without anything shown changing. */
    for (int i = 0; i < nns; ++i) ns[i].last = 0;
    if (!force && n == dk->n && !memcmp(now, dk->d, sizeof now[0] * (size_t)n) && nt == dk->nt &&
        !memcmp(tn, dk->t, sizeof tn[0] * (size_t)nt) && nns == dk->nns &&
        !memcmp(ns, dk->ns, sizeof ns[0] * (size_t)nns))
        return;
    memcpy(dk->d, now, sizeof now);
    dk->n = n;
    memcpy(dk->t, tn, sizeof tn);
    dk->nt = nt;
    memcpy(dk->ns, ns, sizeof ns);
    dk->nns = nns;
    list_build(dk);
}

static void disks_tick(lv_timer_t *t) { refresh(lv_timer_get_user_data(t), 0); }

static void disk_job_done(void *user, int ok, const char *msg)
{
    disks_t *dk = user;
    ui_toast(ok ? UI_TOAST_OK : UI_TOAST_BAD, "%s", msg && *msg ? ui_tm(msg) : ok ? _("Done") : _("Failed"));
    refresh(dk, 1);
}

static void fmt_hide(disks_t *dk)
{
    lv_obj_add_flag(dk->fmt, LV_OBJ_FLAG_HIDDEN);
    dk->target[0] = 0;
}

static void fmt_cancel_cb(lv_event_t *e) { fmt_hide(lv_event_get_user_data(e)); }

static void fmt_go_cb(lv_event_t *e)
{
    disks_t *dk = lv_event_get_user_data(e);
    char fs[16], err[200] = "";
    lv_dropdown_get_selected_str(dk->fmt_fs, fs, sizeof fs);
    /* The management layer still wants the name, a guard against a format
     * asked by mistake: the red button is the user's word. */
    int rc = MG()->disk_format(dk->target, fs, dk->target, err, sizeof err);
    if (rc <= 0) {
        ui_toast(UI_TOAST_BAD, _("Not formatted: %s"), rc == UI_MGMT_EUNMANAGED ? _("vigild does not manage this system")
                                                                           : ui_tm(err));
        return;
    }
    char t[64];
    snprintf(t, sizeof t, "%s", dk->target);
    fmt_hide(dk);
    lv_label_set_text_fmt(dk->job, _(LV_SYMBOL_REFRESH "  Formatting %s..."), t);
    ui_set_follow_job(dk->s, rc, dk->job, disk_job_done, dk);
}

static void fmt_show(disks_t *dk, const ui_disk_t *d)
{
    snprintf(dk->target, sizeof dk->target, "%s", d->name);
    lv_label_set_text_fmt(dk->fmt_title, _(LV_SYMBOL_WARNING "  Format %s?"), d->name);
    /* Which disk, so the warning cannot be read as another's. */
    const ui_disk_t *whole = d;
    for (int i = 0; d->is_part && i < dk->n; ++i)
        if (!strcmp(dk->d[i].name, d->parent)) whole = &dk->d[i];
    char size[24];
    ui_set_size_text(d->size, size, sizeof size);
    lv_label_set_text_fmt(dk->fmt_what, _("%s%s%s%s, %s. Everything on it is erased: its partitions, files and "
                          "recordings. Recording onto it pauses while it is formatted. It cannot be undone."),
                          d->is_part ? _("A partition of ") : "", whole->model[0] ? whole->model : _("a disk"),
                          d->is_part ? " " : "", d->is_part ? whole->name : "", size);
    lv_obj_remove_flag(dk->fmt, LV_OBJ_FLAG_HIDDEN);
    lv_obj_scroll_to_view_recursive(dk->fmt, LV_ANIM_OFF);
    /* Enter right away keeps the disk as it is. */
    lv_group_focus_obj(dk->fmt_cancel);
}

/* What a row's control does, with the row: row * DA_N + DA_*. */
enum { DA_FORMAT, DA_MOUNT, DA_UNMOUNT, DA_MODE, DA_HEALTH, DA_LIMIT, DA_TAKEOVER, DA_N };

static void lim_show(disks_t *dk, const ui_rec_target_t *t, const char *name);


/* ---- Disk Manager: another recorder's disk ---------------------------------------------
 * A disk set to Record whose pool another recorder made (its vigil-rec.id
 * names another owner) is mounted for playback only, by design: a disk
 * moved from another box is never written over without being asked. Its
 * row says whose it is, and Take over asks first, then makes it this
 * recorder's (rec_takeover, the store's own path, as the API's). */

static char g_tko_id[24];               /* the target asked about (the question outlives no page) */

static void takeover_yes(void *user)
{
    (void)user;
    char err[160] = "";
    if (!MG()->rec_takeover || MG()->rec_takeover(g_tko_id, ui_session_user(), err, sizeof err) < 0) {
        ui_toast(UI_TOAST_BAD, _("Not taken over: %s"), err[0] ? ui_tm(err) : _("this build cannot"));
        return;
    }
    ui_toast(UI_TOAST_OK, _("Taking over %s: recording onto it starts in a moment"), g_tko_id);
}

/* The other recorder's name, as its pool says: its host name, else its MAC. */
static const char *owner_of(const ui_rec_target_t *t)
{
    return t->owner_host[0] ? t->owner_host : t->owner[0] ? t->owner : _("another recorder");
}

static void takeover_ask(const ui_rec_target_t *t, const char *name)
{
    snprintf(g_tko_id, sizeof g_tko_id, "%s", t->id);
    char q[600];
    snprintf(q, sizeof q,
             _("Take over %s from %s?\n\nThe recordings already on it stay and can still be played. From now on "
             "this recorder records onto it, and when the disk is full the oldest recordings, the other "
             "recorder's included, are overwritten."),
             name[0] ? name : t->id, owner_of(t));
    ui_confirm_danger(q, TR(S_TAKE_OVER), takeover_yes, NULL);
}

static void disk_act_cb(lv_event_t *e)
{
    disks_t *dk = lv_event_get_user_data(e);
    lv_obj_t *b = lv_event_get_target(e);
    intptr_t code = (intptr_t)lv_obj_get_user_data(b);
    int r = (int)(code / DA_N), act = (int)(code % DA_N);
    if (r < 0 || r >= dk->nrows) return;
    const drow_t *row = &dk->rows[r];
    if (act == DA_LIMIT) {
        if (row->target >= 0) lim_show(dk, &dk->t[row->target], row->name);
        return;
    }
    if (act == DA_TAKEOVER) {
        /* named as its row shows it */
        if (row->target >= 0 && dk->t[row->target].foreign)
            takeover_ask(&dk->t[row->target], row->d >= 0 ? dk->d[row->d].name : row->share >= 0 ? row->name : "");
        return;
    }
    int i = act == DA_FORMAT ? row->d : row->fs;
    if (i < 0 || i >= dk->n) return;
    const char *name = dk->d[i].name;
    if (act == DA_FORMAT) {
        fmt_show(dk, &dk->d[i]);
        return;
    }
    char err[200] = "";
    int rc = act == DA_MOUNT ? MG()->disk_mount(name, err, sizeof err) : MG()->disk_unmount(name, err, sizeof err);
    if (rc <= 0) {
        ui_toast(UI_TOAST_BAD, "%s", rc == UI_MGMT_EUNMANAGED ? _("vigild does not manage this system") : ui_tm(err));
        return;
    }
    lv_label_set_text_fmt(dk->job, LV_SYMBOL_REFRESH "  %s %s...", act == DA_MOUNT ? _("Mounting") : _("Unmounting"),
                          name);
    ui_set_follow_job(dk->s, rc, dk->job, disk_job_done, dk);
}

/* A column `w` pixels wide at 100 % of a table whose columns add up to
 * `sum` there: scaled to the UI's size (ui_scale.h), and with most of the
 * width a smaller UI leaves in the pane shared out among the columns by
 * their widths, so the table still spans it (a little is left for the
 * buttons, whose text does not shrink quite as much). */
static int col_w(int w, int sum)
{
    int sw = lv_display_get_horizontal_resolution(NULL);
    return UI_PX(w) + (sw - UI_PX(sw)) * 9 / 10 * w / sum;
}

/* The list's columns at 100 %: what fits beside Format and Unmount. The
 * name's column holds the model under it ("WDC WD40PURZ, ext4"). */
enum { DC_NAME = 215, DC_SIZE = 70, DC_USED = 70, DC_MODE = 120, DC_GROUP = 70, DC_STATE = 115, DC_HEALTH = 70,
       DC_SUM = DC_NAME + DC_SIZE + DC_USED + DC_MODE + DC_GROUP + DC_STATE + DC_HEALTH };

/* What the list's columns share out by their widths (list_build): the
 * row, less its buttons where they are beside them. */
static int g_dc_room;
static int dc_w(int w) { return g_dc_room * w / DC_SUM; }

/* A column of one line, cut with dots. */
static lv_obj_t *col(lv_obj_t *row, const char *text, int w, lv_color_t c)
{
    lv_obj_t *l = ui_label(row, text, VG_FONT_SM_LV, c);
    lv_obj_set_width(l, dc_w(w));
    lv_obj_set_height(l, lv_font_get_line_height(VG_FONT_SM_LV));
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    return l;
}

static lv_obj_t *trow(lv_obj_t *table, int h)
{
    lv_obj_t *r = lv_obj_create(table);
    ui_plain(r);
    ui_ring_room(r);
    lv_obj_set_size(r, LV_PCT(100), UI_PX(h));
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

/* A cell of its own width holding something else: two lines, a drop-down. */
static lv_obj_t *cell_box(lv_obj_t *row, int w)
{
    lv_obj_t *b = lv_obj_create(row);
    ui_plain(b);
    ui_ring_room(b);
    lv_obj_set_size(b, dc_w(w), LV_SIZE_CONTENT);
    lv_obj_set_layout(b, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(b, LV_FLEX_FLOW_COLUMN);
    return b;
}

static lv_color_t state_color(const char *st)
{
    if (!strcmp(st, "recording") || !strcmp(st, "mounted") || !strcmp(st, "ready")) return UI_C(OK);
    if (!strcmp(st, "error") || !strcmp(st, "offline") || !strcmp(st, "read-only")) return UI_C(BAD);
    if (!strcmp(st, "system") || !strcmp(st, "raid member") || !strcmp(st, "-") || !st[0]) return UI_C(TEXT2);
    return UI_C(WARN);
}

static const char *health_text(int h)
{
    return h == UI_SMART_GOOD ? _("good") : h == UI_SMART_WARN ? _("warning") : h == UI_SMART_FAIL ? _("failing") : "-";
}

static lv_color_t health_color(int h)
{
    return h == UI_SMART_GOOD ? UI_C(OK) : h == UI_SMART_WARN ? UI_C(WARN) : h == UI_SMART_FAIL ? UI_C(BAD)
                                                                                                  : UI_C(TEXT2);
}

/* ---- Disk Manager: how each is used --------------------------------------------------
 * record_targets (without any, record.path is the one, "main"): a row's
 * Mode drop-down adds it there (Record, Read only), changes its role, or
 * takes it out (Not used); the first change makes record.path the entry
 * "main" on the disk that holds it. */

enum { RA_RECORD, RA_READONLY, RA_REMOVE };

static void ident_of(const ui_disk_t *d, char *out, size_t cap)
{
    if (d->uuid[0]) snprintf(out, cap, "uuid:%s", d->uuid);
    else if (d->label[0] && !strpbrk(d->label, " \t")) snprintf(out, cap, "label:%s", d->label);
    else snprintf(out, cap, "dev:%s", d->name);
}

/* The mounted disk holding `path`, or NULL. */
static const ui_disk_t *disk_holding(const disks_t *dk, const char *path)
{
    const ui_disk_t *best = NULL;
    for (int i = 0; i < dk->n; ++i) {
        size_t l = strlen(dk->d[i].mnt);
        if (l && !strncmp(path, dk->d[i].mnt, l) && (path[l] == '/' || !path[l]) &&
            (!best || l > strlen(best->mnt)))
            best = &dk->d[i];
    }
    return best;
}

/* The entry of record_targets on device `dev`, named `ident`, or under
 * `mnt`, not taken by a row before (`taken`); -1 none. */
static int target_of(const disks_t *dk, const char *dev, const char *ident, const char *mnt, uint32_t *taken)
{
    size_t ml = strlen(mnt);
    for (int i = 0; i < dk->nt; ++i) {
        const ui_rec_target_t *t = &dk->t[i];
        if (*taken >> i & 1) continue;
        int on = (dev[0] && !strcmp(t->dev, dev)) || (t->disk[0] && ident[0] && !strcasecmp(t->disk, ident)) ||
                 (!t->disk[0] && ml && !strncmp(t->path, mnt, ml) && (t->path[ml] == '/' || !t->path[ml]));
        if (on) {
            *taken |= 1u << i;
            return i;
        }
    }
    return -1;
}

static void add_row(disks_t *dk, int d, int fs, int part, uint32_t *taken)
{
    if (dk->nrows >= ROWS) return;
    drow_t *r = &dk->rows[dk->nrows++];
    *r = (drow_t){ .d = d, .fs = fs, .part = part, .share = -1, .target = -1 };
    if (fs < 0) return;
    const ui_disk_t *f = &dk->d[fs];
    memcpy(r->name, f->name, sizeof r->name);         /* both char[32] */
    r->name[sizeof r->name - 1] = 0;
    ident_of(f, r->ident, sizeof r->ident);
    if (!f->system) r->target = target_of(dk, f->name, r->ident, f->mnt, taken);
}

static void list_rows(disks_t *dk)
{
    uint32_t taken = 0;
    dk->nrows = 0;
    for (int i = 0; i < dk->n; ++i) {
        const ui_disk_t *d = &dk->d[i];
        if (d->is_part && d->parent[0]) {
            int orphan = 1;
            for (int k = 0; k < dk->n; ++k) orphan &= !(!dk->d[k].is_part && !strcmp(dk->d[k].name, d->parent));
            if (orphan) add_row(dk, i, i, 0, &taken);
            continue;
        }
        int nparts = 0, p = -1;
        for (int k = 0; k < dk->n; ++k)
            if (!strcmp(dk->d[k].parent, d->name)) {
                ++nparts;
                p = k;
            }
        /* One partition over (nearly) the whole disk is the disk to its
         * user: one row. Anything else is shown as it is. */
        if (nparts == 1 && !dk->d[p].system && dk->d[p].size >= d->size / 10 * 9) {
            add_row(dk, i, p, 0, &taken);
            continue;
        }
        add_row(dk, i, nparts ? -1 : i, 0, &taken);
        for (int k = 0; k < dk->n; ++k)
            if (!strcmp(dk->d[k].parent, d->name)) add_row(dk, k, k, 1, &taken);
    }
    for (int i = 0; i < dk->nns && dk->nrows < ROWS; ++i) {
        const ui_nas_state_t *ns = &dk->ns[i];
        if (ns->ftp) continue;                  /* uploaded to, never recorded onto */
        int t = target_of(dk, "", "", ns->mount, &taken);
        if (t < 0 && !ns->mounted) continue;
        drow_t *r = &dk->rows[dk->nrows++];
        *r = (drow_t){ .d = -1, .fs = -1, .share = i, .target = t };
        snprintf(r->name, sizeof r->name, "%.23s", ns->name);
        snprintf(r->ident, sizeof r->ident, "%.70s/rec", ns->mount);
    }
    /* Recorded onto, not here now: a disk unplugged, a path elsewhere. */
    for (int i = 0; i < dk->nt && dk->nrows < ROWS; ++i)
        if (!(taken >> i & 1)) dk->rows[dk->nrows++] = (drow_t){ .d = -1, .fs = -1, .share = -1, .target = i };
}

static int field_set(rows_t *r, int item, const char *key, const char *v)
{
    char *c = cell(r, item, key);
    if (!c) return -1;
    snprintf(c, VAL_MAX, "%s", v);
    return 0;
}

/* A new item at the end of `v` (n items of nf fields), its fields at their defaults. */
static void item_defaults(int sec, char (*v)[VAL_MAX], int item)
{
    const ui_section_t *s = &ui_model()->sections[sec];
    for (int f = 0; f < s->n_fields; ++f) {
        char *c = v[item * s->n_fields + f];
        c[0] = 0;
        if (!strcmp(s->fields[f].key, "dir")) snprintf(c, VAL_MAX, "rec");
        else if (!strcmp(s->fields[f].key, "role")) snprintf(c, VAL_MAX, "record");
        else if (!strcmp(s->fields[f].key, "size_gb")) snprintf(c, VAL_MAX, "0");
    }
}

static void list_later_cb(lv_timer_t *t)
{
    disks_t *dk = lv_timer_get_user_data(t);
    dk->later = NULL;
    refresh(dk, 1);
}

/* Built again just after: the control changed is in the rows. */
static void list_rebuild_soon(disks_t *dk)
{
    if (dk->later) return;
    dk->later = lv_timer_create(list_later_cb, 0, dk);
    lv_timer_set_repeat_count(dk->later, 1);
}

/* ---- Disk Manager: a target's size limit ----------------------------------------------
 * record_targets[].size_gb: for a share (or a disk) that holds other
 * things too, the most its recordings take there. */

static void lim_hide(disks_t *dk)
{
    lv_obj_add_flag(dk->lim, LV_OBJ_FLAG_HIDDEN);
    dk->lim_id[0] = 0;
}

static void lim_cancel_cb(lv_event_t *e) { lim_hide(lv_event_get_user_data(e)); }

static void lim_save_cb(lv_event_t *e)
{
    disks_t *dk = lv_event_get_user_data(e);
    rows_t r;
    if (!dk->lim_id[0] || rows_load(&r, "record_targets") < 0) return;
    unsigned gen = generation();
    int k = -1;
    for (int j = 0; j < r.n_items && k < 0; ++j)
        if (!strcmp(cell(&r, j, "id"), dk->lim_id)) k = j;
    char gb[16];
    snprintf(gb, sizeof gb, "%d", ui_set_number_get(dk->lim_gb));
    ui_errors_t errs;
    if (k < 0)
        ui_toast(UI_TOAST_BAD, _("%s is not in the settings: set its Mode first"), dk->lim_id);
    else if (field_set(&r, k, "size_gb", gb) == 0 && save_rows(r.sec, r.n_items, r.v, gen, &errs) == 0)
        lim_hide(dk);
    rows_free(&r);
    list_rebuild_soon(dk);
}

static void lim_show(disks_t *dk, const ui_rec_target_t *t, const char *name)
{
    snprintf(dk->lim_id, sizeof dk->lim_id, "%s", t->id);
    lv_label_set_text_fmt(dk->lim_title, _("Size limit: %s"), name[0] ? name : t->id);
    char v[16];
    snprintf(v, sizeof v, "%llu", t->limit / 1000000000ull);
    lv_textarea_set_text(dk->lim_gb, v);
    lv_obj_remove_flag(dk->lim, LV_OBJ_FLAG_HIDDEN);
    lv_obj_scroll_to_view_recursive(dk->lim, LV_ANIM_OFF);
    lv_group_focus_obj(dk->lim_gb);
}

static void set_mode(disks_t *dk, int ri, int act)
{
    const drow_t *row = &dk->rows[ri];
    rows_t r, rp;
    if (rows_load(&r, "record_targets") < 0) {
        ui_toast(UI_TOAST_BAD, _("This build cannot change what is recorded onto"));
        return;
    }
    unsigned gen = generation();
    int nf = r.n_fields, max = ui_model()->sections[r.sec].max_items;
    char(*v)[VAL_MAX] = calloc((size_t)(max ? max : 1) * (size_t)nf, VAL_MAX);
    int n = r.n_items;
    if (!v) {
        rows_free(&r);
        return;
    }
    memcpy(v, r.v, (size_t)n * (size_t)nf * VAL_MAX);
    rows_t view = r;
    view.v = v;
    char rec_path[VAL_MAX] = "";
    if (rows_load(&rp, "record") == 0) {
        const char *p = cell(&rp, 0, "path");
        snprintf(rec_path, sizeof rec_path, "%s", p ? p : "");
        rows_free(&rp);
    }
    if (!n && rec_path[0] && n < max) {
        /* record.path, the one entry so far: "main", on its disk. */
        item_defaults(r.sec, v, n);
        field_set(&view, n, "id", "main");
        const ui_disk_t *d = disk_holding(dk, rec_path);
        char ident[80];
        if (d && d->mnt[0] && (d->uuid[0] || d->label[0])) {
            ident_of(d, ident, sizeof ident);
            field_set(&view, n, "disk", ident);
            const char *rest = rec_path + strlen(d->mnt);
            while (*rest == '/') ++rest;
            field_set(&view, n, "dir", rest);
        } else {
            field_set(&view, n, "path", rec_path);
        }
        ++n;
    }
    char msg[160] = "", what[40];
    snprintf(what, sizeof what, "%s", row->target >= 0 && row->d < 0 && row->share < 0 ? dk->t[row->target].id
                                                                                        : row->name);
    if (row->target >= 0) {
        const char *id = dk->t[row->target].id;
        int k = -1;
        for (int j = 0; j < n && k < 0; ++j)
            if (!strcmp(cell(&view, j, "id"), id)) k = j;
        if (k < 0) {
            ui_toast(UI_TOAST_BAD, _("%s is not in the settings any more"), what);
        } else if (act == RA_REMOVE) {
            memmove(v[k * nf], v[(k + 1) * nf], (size_t)(n - k - 1) * (size_t)nf * VAL_MAX);
            --n;
            snprintf(msg, sizeof msg, _("%s: no longer recorded onto"), what);
        } else {
            field_set(&view, k, "role", act == RA_READONLY ? "read-only" : "record");
            snprintf(msg, sizeof msg, "%s: %s", what, act == RA_READONLY ? _("read only (playback)") : _("recorded onto"));
        }
    } else if (act == RA_REMOVE) {
        /* not used, and not used it stays */
    } else if (n < max) {
        item_defaults(r.sec, v, n);
        /* A name of its own: the device's or the share's, numbered if taken. */
        char id[24];
        snprintf(id, sizeof id, "%.20s", row->name);
        for (int k = 2, taken = 1; taken; ++k) {
            taken = 0;
            for (int j = 0; j < n; ++j) taken |= !strcmp(cell(&view, j, "id"), id);
            if (taken) snprintf(id, sizeof id, "%.18s-%d", row->name, k % 10);
        }
        field_set(&view, n, "id", id);
        field_set(&view, n, row->ident[0] == '/' ? "path" : "disk", row->ident);
        field_set(&view, n, "role", act == RA_READONLY ? "read-only" : "record");
        ++n;
        snprintf(msg, sizeof msg, "%s: %s", what, act == RA_READONLY ? _("read only (playback)") : _("recorded onto"));
    } else {
        ui_toast(UI_TOAST_BAD, _("At most %d disks and shares recorded onto"), max);
    }
    ui_errors_t errs;
    if (msg[0] && save_rows(r.sec, n, v, gen, &errs) == 0) {
        ui_toast(UI_TOAST_OK, "%s", ui_tm(msg));
        if (!n && rec_path[0] && rows_load(&rp, "record") == 0) {
            /* The last one taken out: record.path would be it again. */
            field_set(&rp, 0, "path", "");
            save_rows(rp.sec, 1, rp.v, generation(), &errs);
            rows_free(&rp);
        }
    }
    free(v);
    rows_free(&r);
    list_rebuild_soon(dk);
}

static void mode_cb(lv_event_t *e)
{
    disks_t *dk = lv_event_get_user_data(e);
    lv_obj_t *dd = lv_event_get_target(e);
    int r = (int)((intptr_t)lv_obj_get_user_data(dd) / DA_N), sel = (int)lv_dropdown_get_selected(dd);
    if (r < 0 || r >= dk->nrows) return;
    /* 0 Record, 1 Read only, 2 Not used; 3 Copy (a redundant one's), left as it is */
    if (sel <= RA_REMOVE) set_mode(dk, r, sel);
    else list_rebuild_soon(dk);
}

/* "612 GB": used by recordings on a disk recorded onto, else by files. */
static void used_of(const disks_t *dk, const drow_t *r, char *out, size_t cap)
{
    const ui_rec_target_t *t = r->target >= 0 ? &dk->t[r->target] : NULL;
    const ui_disk_t *f = r->fs >= 0 ? &dk->d[r->fs] : NULL;
    if (t && t->size) ui_set_size_text(t->used, out, cap);
    else if (f && f->mnt[0] && f->total >= f->avail) ui_set_size_text(f->total - f->avail, out, cap);
    else snprintf(out, cap, "-");
}

/* The name's second line: what it is. */
static void what_of(const disks_t *dk, const drow_t *r, char *out, size_t cap)
{
    const ui_disk_t *d = r->d >= 0 ? &dk->d[r->d] : NULL, *f = r->fs >= 0 ? &dk->d[r->fs] : NULL;
    if (r->share >= 0) {
        const ui_nas_state_t *ns = &dk->ns[r->share];
        snprintf(out, cap, "%s%s", ns->mounted ? _("network share, ") : _("network share, not mounted"),
                 ns->mounted ? (ns->proto[0] ? ns->proto : _("mounted")) : "");
    } else if (!d) {
        const ui_rec_target_t *t = &dk->t[r->target];
        snprintf(out, cap, "%s", t->disk[0] ? _("not connected") : t->path);
    } else if (d->is_part || !d->model[0]) {
        snprintf(out, cap, "%s", d->fs[0] ? d->fs : "-");
    } else if (d->array[0]) {
        snprintf(out, cap, _("%s, in %s"), d->model, d->array);
    } else {
        snprintf(out, cap, "%s%s%s%s", d->model, d->removable || d->usb ? " (USB)" : "",
                 f && f->fs[0] ? ", " : "", f && f->fs[0] ? f->fs : "");
    }
}

/* What the row is doing now, in a word. */
static const char *state_of(const disks_t *dk, const drow_t *r)
{
    const ui_disk_t *d = r->d >= 0 ? &dk->d[r->d] : NULL, *f = r->fs >= 0 ? &dk->d[r->fs] : NULL;
    if (d && !d->is_part && dk->scan_disk[0] && !strcmp(d->name, dk->scan_disk)) return "scanning";
    int here = (f && f->mnt[0]) || (r->share >= 0 && dk->ns[r->share].mounted);
    if (r->target >= 0) {
        const char *st = dk->t[r->target].state;
        if (dk->t[r->target].foreign) return _("playback only");
        /* Read only is its mode; its state is whether it is there. */
        if (!strcmp(st, "read-only")) return here ? "mounted" : "offline";
        return st;
    }
    if (r->share >= 0) return here ? "mounted" : "not mounted";
    if (f && f->state[0]) return f->state;
    if (d && d->state[0]) return d->state;
    return d && !d->is_part && has_parts(dk, d->name) ? "" : "-";
}

/* The whole disk a row's health is of (its SMART): "" for a share, an
 * array, a disk not connected. */
static const char *smart_disk(const disks_t *dk, const drow_t *r)
{
    const ui_disk_t *d = r->d >= 0 ? &dk->d[r->d] : NULL;
    if (!d || d->raid) return "";
    return d->is_part && d->parent[0] ? d->parent : d->name;
}

static void health_cb(lv_event_t *e)
{
    disks_t *dk = lv_event_get_user_data(e);
    int r = (int)((intptr_t)lv_obj_get_user_data(lv_event_get_target(e)) / DA_N);
    if (r < 0 || r >= dk->nrows || !smart_disk(dk, &dk->rows[r])[0]) return;
    ui_maint_select(smart_disk(dk, &dk->rows[r]));
    ui_set_goto(dk->s, UI_STORAGE_MAINT);
}

/* "Video 2026-11-11  12:26 ... 2026-12-01  17:40": what a disk recorded
 * onto holds, a line under its row; "" none. */
static void video_span(const ui_rec_target_t *t, char *out, size_t cap)
{
    char a[40] = "", b[40] = "";
    out[0] = 0;
    if (!t || (!t->oldest && !t->newest)) return;
    if (t->oldest) ui_set_time_text(t->oldest, a, sizeof a);
    if (t->newest) ui_set_time_text(t->newest, b, sizeof b);
    if (a[0] && b[0]) snprintf(out, cap, _("Video %s ... %s"), a, b);
    else snprintf(out, cap, _("Video %s"), a[0] ? a : b);
}

/* The line of video_span(), a partition's set in as its name is. */
static lv_obj_t *span_label(lv_obj_t *parent, int part, const char *span)
{
    char line[110];
    snprintf(line, sizeof line, "%s%s", part ? "    " : "", span);
    lv_obj_t *l = ui_label(parent, line, VG_FONT_SM_LV, UI_C(TEXT2));
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    return l;
}

/* The width of a row's button of that text. */
static int btn_w(const char *text)
{
    return lv_text_get_width(text, (uint32_t)strlen(text), VG_FONT_MD_LV, 0) + 2 * VG_SPACE_MD + 2;
}

static void list_build(disks_t *dk)
{
    list_rows(dk);
    /* The focused control, to give the focus back to its successor. */
    lv_obj_t *foc = lv_group_get_focused(ui_set_group(dk->s)), *refocus = NULL;
    intptr_t foc_code = -1;
    for (lv_obj_t *o = foc; o; o = lv_obj_get_parent(o))
        if (lv_obj_get_parent(o) == dk->table) foc_code = (intptr_t)lv_obj_get_user_data(foc);
    lv_obj_clean(dk->table);
    /* The buttons beside the columns while the language's words leave them
     * the room, else under them. */
    lv_obj_update_layout(dk->table);
    int room = lv_obj_get_content_width(dk->table) - 8 * VG_SPACE_SM;      /* less the gaps and the sides */
    int btns = 2 * VG_SPACE_SM + btn_w(TR(S_FORMAT)) + LV_MAX(btn_w(TR(S_MOUNT)), btn_w(TR(S_UNMOUNT)));
    int below = UI_PX(DC_SUM) + btns > room;
    g_dc_room = below ? room : room - btns;
    lv_obj_t *h = trow(dk->table, 30);
    col(h, TR(S_DISK), DC_NAME, UI_C(TEXT2));
    col(h, TR(S_CAPACITY), DC_SIZE, UI_C(TEXT2));
    col(h, TR(S_USED), DC_USED, UI_C(TEXT2));
    col(h, TR(S_MODE), DC_MODE, UI_C(TEXT2));
    col(h, TR(S_GROUP), DC_GROUP, UI_C(TEXT2));
    col(h, TR(S_STATE), DC_STATE, UI_C(TEXT2));
    col(h, TR(S_HEALTH), DC_HEALTH, UI_C(TEXT2));
    if (!dk->nrows) {
        ui_set_empty(dk->table, _("No disk: plug in a USB disk, or connect a SATA one."));
        return;
    }
    int ok = managed(), modes = MG()->rec_targets != NULL;
    for (int i = 0; i < dk->nrows; ++i) {
        const drow_t *rw = &dk->rows[i];
        const ui_disk_t *d = rw->d >= 0 ? &dk->d[rw->d] : NULL, *f = rw->fs >= 0 ? &dk->d[rw->fs] : NULL;
        const ui_rec_target_t *t = rw->target >= 0 ? &dk->t[rw->target] : NULL;
        char name[48], what[96], size[24], used[24], span[96];
        video_span(t, span, sizeof span);
        int foreign = t && t->foreign;
        /* With video on it, a second line under the cells, in the row;
         * another recorder's disk, a line saying so with Take over. */
        int member = d && (d->array[0] || !strcmp(d->state, "raid member"));
        int whole_parts = d && !d->is_part && has_parts(dk, d->name) && rw->fs != rw->d;
        int can_format = d && !d->system && !(!d->is_part && has_system_part(dk, d->name)) && !d->array[0];
        int can_mount = f && !f->system && !(whole_parts && f == d) && f->fs[0] && !f->mnt[0] && !member;
        int can_umount = f && !f->system && f->mnt[0];
        int low = below && (can_format || can_mount || can_umount);
        lv_obj_t *outer = trow(dk->table, 44), *r = outer, *br;
        if (span[0] || foreign || low) {
            lv_obj_set_height(outer, LV_SIZE_CONTENT);
            lv_obj_set_flex_flow(outer, LV_FLEX_FLOW_COLUMN);
            lv_obj_set_flex_align(outer, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
            lv_obj_set_style_pad_hor(outer, 0, 0);
            lv_obj_set_style_pad_bottom(outer, VG_SPACE_SM, 0);
            r = trow(outer, 42);
            lv_obj_set_style_border_width(r, 0, 0);
        }

        if (d) snprintf(name, sizeof name, "%s%.31s", rw->part ? "    " : "", d->name);
        else snprintf(name, sizeof name, "%.31s", rw->share >= 0 ? rw->name : t->id);
        what_of(dk, rw, what, sizeof what);
        lv_obj_t *nb = cell_box(r, DC_NAME);
        col(nb, name, DC_NAME, UI_C(TEXT));
        col(nb, what, DC_NAME, UI_C(TEXT2));
        if (d) ui_set_size_text(d->size, size, sizeof size);
        else if (t && t->size) ui_set_size_text(t->size, size, sizeof size);
        else snprintf(size, sizeof size, "-");
        if (modes && t && strcmp(t->role, "read-only")) {
            /* Recorded onto: a link to its size limit, the limit under it. */
            lv_obj_t *cb = cell_box(r, DC_SIZE);
            lv_obj_t *cl = col(cb, size, DC_SIZE, UI_C(TEXT));
            lv_obj_add_flag(cl, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_style_text_decor(cl, LV_TEXT_DECOR_UNDERLINE, 0);
            ui_focus_style(cl);
            lv_group_add_obj(ui_set_group(dk->s), cl);
            intptr_t code = (intptr_t)i * DA_N + DA_LIMIT;
            lv_obj_set_user_data(cl, (void *)code);
            lv_obj_add_event_cb(cl, disk_act_cb, LV_EVENT_CLICKED, dk);
            if (code == foc_code) refocus = cl;
            if (t->limit) {
                char lt[64], sz[24];
                ui_set_size_text(t->limit, sz, sizeof sz);
                snprintf(lt, sizeof lt, _("limit %s"), sz);
                col(cb, lt, DC_SIZE, UI_C(TEXT2));
            }
        } else {
            col(r, size, DC_SIZE, UI_C(TEXT));
        }
        used_of(dk, rw, used, sizeof used);
        col(r, used, DC_USED, UI_C(TEXT));

        /* How it is used: what it can be is offered. A disk with
         * partitions of its own, a system or RAID member's, or one not
         * mounted cannot be recorded onto. */
        int can_use = modes && (t || (rw->share >= 0 && dk->ns[rw->share].mounted) ||
                                (f && f->mnt[0] && !f->system && !f->ro && !member));
        lv_obj_t *mb = cell_box(r, DC_MODE);
        if (can_use) {
            int redundant = t && !strcmp(t->role, "redundant");
            int sel = !t ? RA_REMOVE : redundant ? 3 : !strcmp(t->role, "read-only") ? RA_READONLY : RA_RECORD;
            char opts[96];
            snprintf(opts, sizeof opts, "%s\n%s\n%s%s%s", TR(S_RECORD), TR(S_READ_ONLY), TR(S_NOT_USED),
                     redundant ? "\n" : "", redundant ? TR(S_COPY) : "");
            lv_obj_t *dd = ui_set_dropdown(dk->s, mb, opts, sel, DC_MODE);
            lv_obj_set_width(dd, LV_PCT(100));
            lv_obj_set_height(dd, UI_PX(32));
            lv_obj_set_user_data(dd, (void *)((intptr_t)i * DA_N + DA_MODE));
            lv_obj_add_event_cb(dd, mode_cb, LV_EVENT_VALUE_CHANGED, dk);
            if ((intptr_t)i * DA_N + DA_MODE == foc_code) refocus = dd;
        } else {
            col(mb, "-", DC_MODE, UI_C(TEXT2));
        }
        col(r, t && strcmp(t->role, "read-only") ? (t->group[0] ? t->group : "main") : "-", DC_GROUP, UI_C(TEXT));
        const char *st = state_of(dk, rw);
        col(r, ui_tm(st), DC_STATE, state_color(st));
        int health = t ? t->health : -1;
        lv_obj_t *hl = col(r, health_text(health), DC_HEALTH, health_color(health));
        if (smart_disk(dk, rw)[0] && MG()->smart_get) {
            /* A link: its SMART in Disk Maintenance, by mouse or Enter. */
            lv_obj_add_flag(hl, LV_OBJ_FLAG_CLICKABLE);
            if (health >= 0) lv_obj_set_style_text_decor(hl, LV_TEXT_DECOR_UNDERLINE, 0);
            ui_focus_style(hl);
            lv_group_add_obj(ui_set_group(dk->s), hl);
            intptr_t code = (intptr_t)i * DA_N + DA_HEALTH;
            lv_obj_set_user_data(hl, (void *)code);
            lv_obj_add_event_cb(hl, health_cb, LV_EVENT_CLICKED, dk);
            if (code == foc_code) refocus = hl;
        }

        struct { int on, act; const char *text; } b[] = {
            { can_format, DA_FORMAT, TR(S_FORMAT) },
            { can_mount, DA_MOUNT, TR(S_MOUNT) },
            { can_umount, DA_UNMOUNT, TR(S_UNMOUNT) },
        };
        br = r;
        if (low) {
            /* The video's line and the buttons at its right. */
            br = trow(outer, foreign ? 44 : 36);
            lv_obj_set_style_border_width(br, 0, 0);
            lv_obj_set_flex_grow(span_label(br, rw->part, span), 1);
        }
        for (size_t k = 0; k < sizeof b / sizeof b[0]; ++k) {
            if (!b[k].on) continue;
            lv_obj_t *bt = ui_set_button(dk->s, br, NULL, b[k].text);
            lv_obj_set_height(bt, UI_PX(32));
            intptr_t code = (intptr_t)i * DA_N + b[k].act;
            lv_obj_set_user_data(bt, (void *)code);
            lv_obj_add_event_cb(bt, disk_act_cb, LV_EVENT_CLICKED, dk);
            if (!ok) lv_obj_add_state(bt, LV_STATE_DISABLED);
            if (code == foc_code) refocus = bt;
        }
        if (foreign) {
            lv_obj_t *fl = lv_obj_create(outer);
            ui_plain(fl);
            ui_ring_room(fl);
            lv_obj_set_size(fl, LV_PCT(100), LV_SIZE_CONTENT);
            lv_obj_set_style_pad_hor(fl, VG_SPACE_SM, 0);
            lv_obj_set_style_pad_column(fl, VG_SPACE_SM, 0);
            lv_obj_set_layout(fl, LV_LAYOUT_FLEX);
            lv_obj_set_flex_flow(fl, LV_FLEX_FLOW_ROW);
            lv_obj_set_flex_align(fl, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
            char line[288];
            snprintf(line, sizeof line,
                     _(LV_SYMBOL_WARNING "  Another recorder's disk (%.63s): its recordings are played back, "
                     "nothing is recorded onto it."), owner_of(t));
            lv_obj_t *wl = ui_label(fl, line, VG_FONT_SM_LV, UI_C(WARN));
            lv_obj_set_flex_grow(wl, 1);
            lv_label_set_long_mode(wl, LV_LABEL_LONG_WRAP);
            lv_obj_t *bt = ui_set_button(dk->s, fl, NULL, TR(S_TAKE_OVER));
            lv_obj_set_height(bt, UI_PX(32));
            intptr_t code = (intptr_t)i * DA_N + DA_TAKEOVER;
            lv_obj_set_user_data(bt, (void *)code);
            lv_obj_add_event_cb(bt, disk_act_cb, LV_EVENT_CLICKED, dk);
            if (!MG()->rec_takeover) lv_obj_add_state(bt, LV_STATE_DISABLED);
            if (code == foc_code) refocus = bt;
        }
        if (span[0] && !low) {
            lv_obj_t *vl = span_label(outer, rw->part, span);
            lv_obj_set_width(vl, LV_PCT(100));
            lv_obj_set_style_pad_hor(vl, VG_SPACE_SM, 0);
        }
    }
    if (refocus) lv_group_focus_obj(refocus);
}

/* ---- Disk Manager: Estimated depth ----------------------------------------------------
 * Under the list: what each recorded channel's streams bring in (their
 * average over about 5 minutes), in megabytes an hour and gigabytes a day,
 * the total, and the days each disk group keeps at that rate
 * (rec_depth.h). Facts, not settings: built again only when what it
 * shows changes. */

enum { EC_NAME = 250, EC_A = 120, EC_B = 120, EC_C = 120, EC_D = 120 };

static void ecol(lv_obj_t *row, const char *text, int w, lv_color_t c)
{
    lv_obj_t *l = ui_label(row, text, VG_FONT_SM_LV, c);
    lv_obj_set_width(l, col_w(w, EC_NAME + EC_A + EC_B + EC_C + EC_D));
    lv_obj_set_height(l, lv_font_get_line_height(VG_FONT_SM_LV));
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
}

static void days_text(double days, char *out, size_t cap)
{
    if (days <= 0) snprintf(out, cap, "-");
    else if (days < 10) snprintf(out, cap, "%.1f %s", days, days == 1.0 ? _("day") : _("days"));
    else snprintf(out, cap, _("%.0f days"), days);
}

/* The table's cells, row by row (5 cells a row, '\t' between them,
 * '\n' after a row): what is drawn, and what tells a change. */
static void depth_cells(const ui_rec_depth_t *d, char *out, size_t cap)
{
    size_t l = 0;
#define ADD(...) (l += (size_t)snprintf(out + l, l < cap ? cap - l : 0, __VA_ARGS__))
    out[0] = 0;
    ADD("%s\t%s\t%s\t%s\t%s\n", TR(S_CHANNEL), _("Recorded"), _("Mbit/s"), _("MB/h"), _("GB/day"));
    for (int i = 0; i < d->n; ++i) {
        const ui_depth_ch_t *c = &d->ch[i];
        unsigned kbps = (c->rec_main ? c->main_kbps : 0) + (c->rec_sub ? c->sub_kbps : 0);
        char num[16], name[56];
        ui_chan_num(c->ch - 1, num, sizeof num);
        snprintf(name, sizeof name, "%s%s%.31s", num, c->name[0] ? "-" : "", c->name);
        const char *what = c->rec_main && c->rec_sub ? _("main + sub") : c->rec_sub ? _("sub") : _("main");
        if (!kbps) ADD("%s\t%s\t%s\t-\t-\n", name, what, _("no video"));
        else
            ADD("%s\t%s\t%.1f\t%.0f\t%.1f\n", name, what, kbps / 1000.0, (double)c->bytes_day / 24 / 1e6,
                (double)c->bytes_day / 1e9);
    }
    ADD("%s\t\t%.1f\t%.0f\t%.1f\n", _("Total"), (double)d->bytes_day / 86400 * 8 / 1e6, (double)d->bytes_day / 24 / 1e6,
        (double)d->bytes_day / 1e9);
    ADD("%s\t%s\t%s\t%s\t%s\n", TR(S_GROUP), TR(S_CAPACITY), _("Takes a day"), "", _("Depth"));
    for (int k = 0; k < d->ng; ++k) {
        char size[24], days[24], day[24];
        if (d->g[k].size) ui_set_size_text(d->g[k].size, size, sizeof size);
        else snprintf(size, sizeof size, _("no disk"));
        if (d->g[k].bytes_day) ui_set_size_text(d->g[k].bytes_day, day, sizeof day);
        else snprintf(day, sizeof day, "-");
        days_text(d->g[k].days, days, sizeof days);
        ADD("%s%s\t%s\t%s\t\t%s\n", d->g[k].name[0] ? d->g[k].name : "main", d->g[k].redundant ? " (copy)" : "",
            size, day, days);
    }
#undef ADD
}

static void depth_build(disks_t *dk, const char *cells, const ui_rec_depth_t *d)
{
    lv_obj_clean(dk->depth);
    static const int w[5] = { EC_NAME, EC_A, EC_B, EC_C, EC_D };
    int row = 0;
    const char *p = cells;
    while (*p) {
        const char *e = strchr(p, '\n');
        if (!e) break;
        /* The two headers (the channels', the groups') dimmed; the total under a heavier line. */
        int head = row == 0 || row == d->n + 2, total = row == d->n + 1;
        lv_obj_t *r = trow(dk->depth, head ? 30 : 28);
        if (total) lv_obj_set_style_border_width(r, 2, 0);
        for (int c = 0; c < 5 && p < e; ++c) {
            const char *t = memchr(p, '\t', (size_t)(e - p));
            if (!t) t = e;
            char text[64];
            snprintf(text, sizeof text, "%.*s", (int)(t - p), p);
            ecol(r, text, w[c], head ? UI_C(TEXT2) : UI_C(TEXT));
            p = t < e ? t + 1 : e;
        }
        p = e + 1;
        ++row;
    }
}

static void depth_refresh(disks_t *dk)
{
    if (!dk->depth || !MG()->rec_depth) return;
    ui_rec_depth_t *d = malloc(sizeof *d);
    char *cells = malloc(4096);
    if (d && cells) {
        MG()->rec_depth(d);
        depth_cells(d, cells, 4096);
        int none = !d->n;
        lv_obj_t *objs[2] = { dk->depth_title, dk->depth_box };
        for (int i = 0; i < 2; ++i) {
            if (none) lv_obj_add_flag(objs[i], LV_OBJ_FLAG_HIDDEN);
            else lv_obj_remove_flag(objs[i], LV_OBJ_FLAG_HIDDEN);
        }
        if (!none && (!dk->depth_sig || strcmp(dk->depth_sig, cells))) {
            depth_build(dk, cells, d);
            free(dk->depth_sig);
            dk->depth_sig = cells;
            cells = NULL;
        }
    }
    free(cells);
    free(d);
}

static void *disks_open(ui_set_t *s, lv_obj_t *pane)
{
    ui_set_hide_actions(s);
    if (!MG() || !MG()->disks) {
        ui_set_note(pane, _("This build has no disk manager."), UI_C(WARN));
        return NULL;
    }
    disks_t *dk = calloc(1, sizeof *dk);
    if (!dk) return NULL;
    dk->s = s;
    if (!managed())
        ui_set_note(pane, _(LV_SYMBOL_WARNING "  vigild does not manage this system (it is not OpenIPC "
                                            "firmware): the disks are shown, not changed."), UI_C(WARN));
    dk->scan = ui_set_note(pane, "", UI_C(WARN));
    lv_obj_add_flag(dk->scan, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *panel = ui_set_section(pane, NULL);
    lv_obj_set_style_pad_hor(panel, VG_SPACE_SM, 0);
    dk->table = lv_obj_create(panel);
    ui_plain(dk->table);
    ui_ring_room(dk->table);
    lv_obj_set_size(dk->table, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(dk->table, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(dk->table, LV_FLEX_FLOW_COLUMN);
    if (MG()->rec_targets) {
        lv_obj_t *note = ui_set_note(panel, TR(S_DISKS_NOTE), UI_C(TEXT2));
        lv_obj_set_style_pad_top(note, VG_SPACE_SM, 0);     /* off the last row's line */
    }
    dk->job = ui_set_note(pane, "", UI_C(TEXT2));

    /* The format question: in the pane, so the keyboard's Tab reaches its
     * fields; a warning naming the disk and a red button, never a word
     * typed to confirm. */
    dk->fmt = ui_set_section(pane, NULL);
    lv_obj_set_style_border_color(dk->fmt, UI_C(BAD), 0);
    lv_obj_set_style_border_width(dk->fmt, 2, 0);
    dk->fmt_title = ui_label(dk->fmt, "", VG_FONT_LG_LV, UI_C(BAD));
    dk->fmt_what = ui_set_note(dk->fmt, "", UI_C(TEXT));
    char fss[4][8], opts[48] = "";
    int nf = MG()->disk_formats ? MG()->disk_formats(fss, 4) : 0;
    for (int i = 0; i < nf; ++i) {
        size_t l = strlen(opts);
        snprintf(opts + l, sizeof opts - l, "%s%s", i ? "\n" : "", fss[i]);
    }
    dk->fmt_fs = ui_set_dropdown(s, ui_set_row(dk->fmt, _("Filesystem"),
                                               _("ext4 (the default where the firmware can make it) keeps a "
                                               "journal: a power cut costs the open segment, not the disk. "
                                               "exFAT where a computer must read the disk; FAT32 for old "
                                               "devices.")),
                                 nf ? opts : "exfat", 0, 200);
    lv_obj_t *btns = ui_set_hbox(dk->fmt);
    lv_obj_set_style_pad_ver(btns, VG_SPACE_SM, 0);
    dk->fmt_cancel = ui_set_button(s, btns, LV_SYMBOL_CLOSE, TR(S_CANCEL));
    lv_obj_add_event_cb(dk->fmt_cancel, fmt_cancel_cb, LV_EVENT_CLICKED, dk);
    dk->fmt_go = ui_set_button(s, btns, LV_SYMBOL_TRASH, _("Format the disk"));
    lv_obj_set_style_bg_color(dk->fmt_go, UI_C(BAD), 0);
    lv_obj_set_style_bg_opa(dk->fmt_go, LV_OPA_COVER, 0);
    lv_obj_add_event_cb(dk->fmt_go, fmt_go_cb, LV_EVENT_CLICKED, dk);
    fmt_hide(dk);

    /* A target's size limit: in the pane too, as the format question is. */
    if (MG()->rec_targets) {
        dk->lim = ui_set_section(pane, NULL);
        dk->lim_title = ui_label(dk->lim, "", VG_FONT_LG_LV, UI_C(TEXT));
        dk->lim_gb = ui_set_number(s, ui_set_row(dk->lim, _("Size limit (GB)"),
                                                 _("The most its recordings take there, for a share or a disk that "
                                                 "holds other things too. Lowered below what they take now, the "
                                                 "space is given back at once: the video in the part cut off is "
                                                 "deleted. 0: no limit (all of it but a reserve).")),
                                   0, 0, 1000000);
        lv_obj_t *lb = ui_set_hbox(dk->lim);
        lv_obj_set_style_pad_ver(lb, VG_SPACE_SM, 0);
        dk->lim_cancel = ui_set_button(s, lb, LV_SYMBOL_CLOSE, TR(S_CANCEL));
        lv_obj_add_event_cb(dk->lim_cancel, lim_cancel_cb, LV_EVENT_CLICKED, dk);
        lv_obj_t *sv = ui_set_button(s, lb, LV_SYMBOL_SAVE, TR(S_SAVE));
        lv_obj_add_event_cb(sv, lim_save_cb, LV_EVENT_CLICKED, dk);
        lim_hide(dk);
    }

    /* What the disks keep at the rate the cameras send now: facts, under the list. */
    if (MG()->rec_depth) {
        dk->depth_title = ui_label(pane, _("Estimated depth"), VG_FONT_LG_LV, UI_C(TEXT));
        lv_obj_t *dp = dk->depth_box = ui_set_section(pane, NULL);
        lv_obj_set_style_pad_hor(dp, VG_SPACE_SM, 0);
        dk->depth = lv_obj_create(dp);
        ui_plain(dk->depth);
        lv_obj_set_size(dk->depth, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_layout(dk->depth, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(dk->depth, LV_FLEX_FLOW_COLUMN);
        lv_obj_t *note = ui_set_note(dp, _("From what each recorded stream brings in now (over about 5 minutes), "
                                         "as if recorded all the time: motion-only hours keep more."),
                                     UI_C(TEXT2));
        lv_obj_set_style_pad_top(note, VG_SPACE_SM, 0);
    }

    refresh(dk, 1);
    dk->timer = lv_timer_create(disks_tick, REFRESH_MS, dk);
    return dk;
}

static void disks_close(void *st)
{
    disks_t *dk = st;
    if (!dk) return;
    lv_timer_delete(dk->timer);
    if (dk->later) lv_timer_delete(dk->later);
    free(dk->depth_sig);
    free(dk);
}

/* ---- Disk Groups ---------------------------------------------------------------------
 * The groups (record_groups), made, renamed and deleted here; each disk,
 * array and share recorded onto in one (record_targets[].group); and per
 * channel, the group its main stream, its sub-stream and its snapshots
 * go to (record_groups[].cameras, sub, snap), every channel the platform
 * has, one without a camera dimmed. A group whose disks are all redundant
 * holds a copy: the Copy column, shown when there is one. What the file
 * leaves unset is shown as the store takes it: a main stream in no group
 * in the first, a sub-stream beside its main stream, snapshots in the
 * first group. */

#define GROUPS 8
enum { GC_MAIN, GC_SUB, GC_SNAP, GC_COPY, GC_COLS };

/* What the page edits, compared whole for Save. */
typedef struct {
    int    ng;
    char   gname[GROUPS][24];
    int    tgroup[TARGETS];
    int8_t sel[GC_COLS][CAMS];          /* group per channel; GC_COPY: -1 none */
} grp_state_t;

typedef struct {
    ui_set_t   *s;
    int         tsec, gsec;
    unsigned    gen;
    int         ncam, ch[CAMS];         /* every channel, 1-based: a group can be set before its camera */
    uint64_t    has_cam;
    int         nt;
    char        tid[TARGETS][24], trole[TARGETS][12];
    grp_state_t st, st0;
    int         rm;                     /* the group asked about */
    lv_obj_t   *body;
    lv_obj_t   *name_ta[GROUPS];
    lv_obj_t   *dd[GC_COLS][CAMS];
    lv_obj_t   *tdd[TARGETS];
    lv_timer_t *later;                  /* the page built again out of the event that changed it */
} groups_t;

static int grp_index(groups_t *g, const char *name)
{
    const char *n = name && name[0] ? name : "main";
    for (int i = 0; i < g->st.ng; ++i)
        if (!strcmp(g->st.gname[i], n)) return i;
    if (g->st.ng >= GROUPS) return 0;
    snprintf(g->st.gname[g->st.ng], sizeof g->st.gname[0], "%.23s", n);
    return g->st.ng++;
}

static int grp_redundant(const groups_t *g, int gi)
{
    int copies = 0, writers = 0;
    for (int t = 0; t < g->nt; ++t) {
        if (g->st.tgroup[t] != gi || !strcmp(g->trole[t], "read-only")) continue;
        if (!strcmp(g->trole[t], "redundant")) ++copies;
        else ++writers;
    }
    return copies && !writers;
}

/* The groups a stream records in (not redundant), or the copy groups: their indexes. */
static int grp_kind(const groups_t *g, int copy, int *out)
{
    int n = 0;
    for (int gi = 0; gi < g->st.ng; ++gi)
        if (grp_redundant(g, gi) == copy) out[n++] = gi;
    return n;
}

static uint64_t cams_bits(const char *s)
{
    if (!s) return 0;
    if (!strcmp(s, "all")) return ~0ull;
    uint64_t m = 0;
    for (const char *p = s; *p;) {
        char *end;
        long n = strtol(p, &end, 10);
        if (end == p) {
            ++p;
            continue;
        }
        if (n >= 1 && n <= 64) m |= 1ull << (n - 1);
        p = end;
    }
    return m;
}

/* Every channel's choices among the groups there are now: a record
 * group for each stream (the first one when its own went or became a
 * copy), for the snapshots a record group or Default (-1: where they went
 * before groups, snap_where; never turned into a group by itself), a copy
 * group or none. */
static void groups_fix(groups_t *g)
{
    int rec[GROUPS], nrec = grp_kind(g, 0, rec);
    for (int c = 0; c < g->ncam; ++c) {
        for (int k = GC_MAIN; k <= GC_SUB; ++k) {
            int v = g->st.sel[k][c];
            if (v < 0 || v >= g->st.ng || grp_redundant(g, v))
                g->st.sel[k][c] = (int8_t)(nrec ? (k == GC_SUB ? g->st.sel[GC_MAIN][c] : rec[0]) : -1);
        }
        int sv = g->st.sel[GC_SNAP][c];
        if (sv >= g->st.ng || (sv >= 0 && grp_redundant(g, sv))) g->st.sel[GC_SNAP][c] = -1;
        int v = g->st.sel[GC_COPY][c];
        if (v >= g->st.ng || (v >= 0 && !grp_redundant(g, v))) g->st.sel[GC_COPY][c] = -1;
    }
}

static void groups_load(groups_t *g)
{
    g->gen = generation();
    g->nt = 0;
    memset(&g->st, 0, sizeof g->st);
    memset(g->st.sel, -1, sizeof g->st.sel);
    rows_t r;
    if (rows_load(&r, "record_targets") == 0) {
        /* The record targets' groups first: the first is where a channel of no group records. */
        for (int pass = 0; pass < 2; ++pass)
            for (int i = 0; i < r.n_items; ++i) {
                const char *role = cell(&r, i, "role");
                int rec = role && strcmp(role, "redundant") && strcmp(role, "read-only");
                if (pass == !rec) grp_index(g, cell(&r, i, "group"));
            }
        for (int i = 0; i < r.n_items && g->nt < TARGETS; ++i) {
            snprintf(g->tid[g->nt], sizeof g->tid[0], "%.23s", cell(&r, i, "id"));
            snprintf(g->trole[g->nt], sizeof g->trole[0], "%.11s", cell(&r, i, "role"));
            g->st.tgroup[g->nt] = grp_index(g, cell(&r, i, "group"));
            ++g->nt;
        }
        rows_free(&r);
    }
    uint64_t bits[GROUPS][3] = { { 0 } };
    if (rows_load(&r, "record_groups") == 0) {
        for (int i = 0; i < r.n_items; ++i) {
            int gi = grp_index(g, cell(&r, i, "name"));
            bits[gi][GC_MAIN] |= cams_bits(cell(&r, i, "cameras"));
            bits[gi][GC_SUB] |= cams_bits(cell(&r, i, "sub"));
            bits[gi][GC_SNAP] |= cams_bits(cell(&r, i, "snap"));
        }
        rows_free(&r);
    }
    if (!g->st.ng) grp_index(g, "main");
    /* The first group that lists a channel has it, as the store takes them. */
    for (int c = 0; c < g->ncam; ++c) {
        uint64_t bit = 1ull << (g->ch[c] - 1);
        for (int gi = 0; gi < g->st.ng; ++gi) {
            int copy = grp_redundant(g, gi);
            for (int k = GC_MAIN; k <= GC_SNAP; ++k) {
                if (!(bits[gi][k] & bit)) continue;
                int col = copy ? (k == GC_MAIN ? GC_COPY : -1) : k;
                if (col >= 0 && g->st.sel[col][c] < 0) g->st.sel[col][c] = (int8_t)gi;
            }
        }
    }
    groups_fix(g);
    g->st0 = g->st;
}

static void groups_build(groups_t *g);

static void groups_later_cb(lv_timer_t *t)
{
    groups_t *g = lv_timer_get_user_data(t);
    g->later = NULL;
    groups_build(g);
}

/* An event's own object must not be deleted under it: the page is built
 * again just after. */
static void groups_rebuild_soon(groups_t *g)
{
    if (g->later) return;
    g->later = lv_timer_create(groups_later_cb, 0, g);
    lv_timer_set_repeat_count(g->later, 1);
}

static void grp_target_cb(lv_event_t *e)
{
    groups_t *g = lv_event_get_user_data(e);
    lv_obj_t *dd = lv_event_get_target(e);
    int t = (int)(intptr_t)lv_obj_get_user_data(dd);
    if (t >= 0 && t < g->nt) g->st.tgroup[t] = (int)lv_dropdown_get_selected(dd);
    groups_fix(g);
    groups_rebuild_soon(g);
}

static int grp_option_of(const groups_t *g, int col, int gi);
static const char *grp_none(int col);

/* A channel's drop-down: its column and channel in the user data. Its
 * sub-stream and snapshots go along with its main stream where they were
 * in the same group. */
static void grp_sel_cb(lv_event_t *e)
{
    groups_t *g = lv_event_get_user_data(e);
    lv_obj_t *dd = lv_event_get_target(e);
    intptr_t code = (intptr_t)lv_obj_get_user_data(dd);
    int col = (int)(code / CAMS), c = (int)(code % CAMS), list[GROUPS];
    int n = grp_kind(g, col == GC_COPY, list), sel = (int)lv_dropdown_get_selected(dd);
    if (grp_none(col)) {
        g->st.sel[col][c] = (int8_t)(sel > 0 && sel <= n ? list[sel - 1] : -1);
        return;
    }
    if (sel >= n) return;
    int old = g->st.sel[col][c];
    g->st.sel[col][c] = (int8_t)list[sel];
    for (int k = GC_SUB; col == GC_MAIN && k <= GC_SNAP; ++k)
        if (g->st.sel[k][c] == old) {
            g->st.sel[k][c] = (int8_t)list[sel];
            if (g->dd[k][c]) lv_dropdown_set_selected(g->dd[k][c], (uint32_t)grp_option_of(g, k, list[sel]));
        }
}

static int grp_name_ok(const char *n)
{
    size_t k = strspn(n, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_");
    return k && !n[k] && k <= 23;
}

static void grp_options(const groups_t *g, int col, char *out, size_t cap);

/* The drop-downs' options again, after a rename, their choices kept. */
static void grp_relabel(groups_t *g)
{
    char all[GROUPS * 26] = "", opts[GC_COLS][GROUPS * 26 + 8];
    for (int gi = 0; gi < g->st.ng; ++gi) {
        size_t l = strlen(all);
        snprintf(all + l, sizeof all - l, "%s%s", gi ? "\n" : "", g->st.gname[gi]);
    }
    for (int k = 0; k < GC_COLS; ++k) grp_options(g, k, opts[k], sizeof opts[k]);
    for (int t = 0; t < g->nt; ++t)
        if (g->tdd[t]) {
            uint32_t sel = lv_dropdown_get_selected(g->tdd[t]);
            lv_dropdown_set_options(g->tdd[t], all);
            lv_dropdown_set_selected(g->tdd[t], sel);
        }
    for (int k = 0; k < GC_COLS; ++k)
        for (int c = 0; c < g->ncam; ++c)
            if (g->dd[k][c]) {
                uint32_t sel = lv_dropdown_get_selected(g->dd[k][c]);
                lv_dropdown_set_options(g->dd[k][c], opts[k]);
                lv_dropdown_set_selected(g->dd[k][c], sel);
            }
}

/* A name typed: taken when it is one (letters, digits, - and _, not
 * another group's), the drop-downs showing it; Save refuses one that is not. */
static void grp_name_cb(lv_event_t *e)
{
    groups_t *g = lv_event_get_user_data(e);
    lv_obj_t *ta = lv_event_get_target(e);
    int gi = (int)(intptr_t)lv_obj_get_user_data(ta);
    if (gi < 0 || gi >= g->st.ng) return;
    const char *n = lv_textarea_get_text(ta);
    int taken = 0;
    for (int k = 0; k < g->st.ng; ++k) taken |= k != gi && !strcmp(g->st.gname[k], n);
    if (!grp_name_ok(n) || taken || !strcmp(n, g->st.gname[gi])) return;
    snprintf(g->st.gname[gi], sizeof g->st.gname[0], "%s", n);
    grp_relabel(g);
}

static void grp_add_cb(lv_event_t *e)
{
    groups_t *g = lv_event_get_user_data(e);
    if (g->st.ng >= GROUPS) {
        ui_toast(UI_TOAST_WARN, _("At most %d groups"), GROUPS);
        return;
    }
    char name[24];
    for (int k = g->st.ng + 1;; ++k) {
        snprintf(name, sizeof name, "group%d", k % 100);
        int taken = 0;
        for (int i = 0; i < g->st.ng; ++i) taken |= !strcmp(g->st.gname[i], name);
        if (!taken) break;
    }
    grp_index(g, name);
    groups_rebuild_soon(g);
}

/* The group goes: its disks into the first other group, the channels set
 * to it into the first group that records (groups_fix). */
static void grp_delete_yes(void *user)
{
    groups_t *g = user;
    int gi = g->rm;
    g->rm = -1;
    if (gi < 0 || gi >= g->st.ng || g->st.ng < 2) return;
    for (int t = 0; t < g->nt; ++t) {
        if (g->st.tgroup[t] == gi) g->st.tgroup[t] = 0;     /* the first of the others, once it goes */
        else if (g->st.tgroup[t] > gi) --g->st.tgroup[t];
    }
    for (int k = 0; k < GC_COLS; ++k)
        for (int c = 0; c < g->ncam; ++c) {
            int v = g->st.sel[k][c];
            g->st.sel[k][c] = (int8_t)(v == gi ? (grp_none(k) ? -1 : 0) : v > gi ? v - 1 : v);
        }
    memmove(g->st.gname[gi], g->st.gname[gi + 1], (size_t)(g->st.ng - gi - 1) * sizeof g->st.gname[0]);
    --g->st.ng;
    groups_fix(g);
    groups_rebuild_soon(g);
}

static void grp_delete_cb(lv_event_t *e)
{
    groups_t *g = lv_event_get_user_data(e);
    int gi = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    if (gi < 0 || gi >= g->st.ng) return;
    if (g->st.ng < 2) {
        ui_toast(UI_TOAST_WARN, _("The last group stays: every disk recorded onto is in one"));
        return;
    }
    g->rm = gi;
    char text[416];
    snprintf(text, sizeof text,
             _("Delete the group %s? Its disks go into %s, and the channels set to it record into the first group "
             "(once saved). The video already recorded stays."),
             g->st.gname[gi], g->st.gname[gi == 0 ? 1 : 0]);
    ui_confirm_danger(text, _("Delete"), grp_delete_yes, g);
}

/* The drop-down options of the record groups, or of none and the copy groups. */
/* A column's first option that is no group: the copy's None, the
 * snapshots' Default (where they went before groups). */
static const char *grp_none(int col) { return col == GC_COPY ? _("None") : col == GC_SNAP ? _("Default") : NULL; }

/* Column `col`'s options: its first (grp_none), then the copy groups for
 * the copy, the record groups for the others. */
static void grp_options(const groups_t *g, int col, char *out, size_t cap)
{
    int list[GROUPS], n = grp_kind(g, col == GC_COPY, list);
    const char *none = grp_none(col);
    snprintf(out, cap, "%s", none ? none : n ? "" : "-");
    for (int i = 0; i < n; ++i) {
        size_t l = strlen(out);
        snprintf(out + l, cap - l, "%s%s", l ? "\n" : "", g->st.gname[list[i]]);
    }
}

static int grp_option_of(const groups_t *g, int col, int gi)
{
    int list[GROUPS], n = grp_kind(g, col == GC_COPY, list), off = grp_none(col) != NULL;
    for (int i = 0; i < n; ++i)
        if (list[i] == gi) return i + off;
    return 0;
}

/* The channels' table: its columns at 100 %. */
enum { GW_CH = 150, GW_DD = 170 };

static void groups_build(groups_t *g)
{
    lv_obj_clean(g->body);
    memset(g->name_ta, 0, sizeof g->name_ta);
    memset(g->dd, 0, sizeof g->dd);
    memset(g->tdd, 0, sizeof g->tdd);
    g->rm = -1;
    char all[GROUPS * 26] = "";
    for (int gi = 0; gi < g->st.ng; ++gi) {
        size_t l = strlen(all);
        snprintf(all + l, sizeof all - l, "%s%s", gi ? "\n" : "", g->st.gname[gi]);
    }

    lv_obj_t *sec = ui_set_section(g->body, _("Groups"));
    for (int gi = 0; gi < g->st.ng; ++gi) {
        char label[32], help[128] = "";
        for (int t = 0; t < g->nt; ++t)
            if (g->st.tgroup[t] == gi && strcmp(g->trole[t], "read-only")) {
                size_t l = strlen(help);
                snprintf(help + l, sizeof help - l, "%s%.20s", l ? ", " : _("Disks: "), g->tid[t]);
            }
        if (!help[0]) snprintf(help, sizeof help, _("No disk: what is set to it is not recorded"));
        else if (grp_redundant(g, gi)) snprintf(help + strlen(help), sizeof help - strlen(help), _(" (a copy)"));
        snprintf(label, sizeof label, _("Group %d"), gi + 1);
        lv_obj_t *box = ui_set_row(sec, label, help);
        lv_obj_t *row = ui_set_hbox(box);
        lv_obj_t *ta = ui_set_text(g->s, row, g->st.gname[gi], 23, 240);
        lv_obj_set_user_data(ta, (void *)(intptr_t)gi);
        lv_obj_add_event_cb(ta, grp_name_cb, LV_EVENT_VALUE_CHANGED, g);
        g->name_ta[gi] = ta;
        lv_obj_t *del = ui_set_button(g->s, row, LV_SYMBOL_TRASH, _("Delete"));
        lv_obj_set_style_text_color(del, UI_C(BAD), 0);
        lv_obj_set_user_data(del, (void *)(intptr_t)gi);
        lv_obj_add_event_cb(del, grp_delete_cb, LV_EVENT_CLICKED, g);
    }
    lv_obj_t *add = ui_set_button(g->s, ui_set_hbox(sec), LV_SYMBOL_PLUS, _("Add group"));
    lv_obj_add_event_cb(add, grp_add_cb, LV_EVENT_CLICKED, g);

    sec = ui_set_section(g->body, _("Disks and shares"));
    for (int t = 0; t < g->nt; ++t) {
        char label[64];
        snprintf(label, sizeof label, "%s (%s)", g->tid[t], g->trole[t]);
        lv_obj_t *box = ui_set_row(sec, label, NULL);
        if (!strcmp(g->trole[t], "read-only")) {
            ui_label(box, _("playback only: in no group"), VG_FONT_SM_LV, UI_C(TEXT2));
            continue;
        }
        lv_obj_t *dd = ui_set_dropdown(g->s, box, all, g->st.tgroup[t], 240);
        lv_obj_set_user_data(dd, (void *)(intptr_t)t);
        lv_obj_add_event_cb(dd, grp_target_cb, LV_EVENT_VALUE_CHANGED, g);
        g->tdd[t] = dd;
    }

    int copies[GROUPS], ncols = grp_kind(g, 1, copies) ? GC_COLS : GC_COPY;
    static const char *const heads[GC_COLS] = { N_("Main stream"), N_("Sub-stream"), N_("Snapshots"), N_("Copy") };
    char opts[GC_COLS][GROUPS * 26 + 8];
    for (int k = 0; k < GC_COLS; ++k) grp_options(g, k, opts[k], sizeof opts[k]);
    sec = ui_set_section(g->body, _("Channels"));
    lv_obj_set_style_pad_row(sec, 0, 0);
    lv_obj_t *h = trow(sec, 34);
    lv_obj_t *l = ui_label(h, TR(S_CHANNEL), VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_set_width(l, UI_PX(GW_CH));
    for (int k = 0; k < ncols; ++k) {
        l = ui_label(h, _(heads[k]), VG_FONT_SM_LV, UI_C(TEXT2));
        lv_obj_set_width(l, UI_PX(GW_DD));
    }
    for (int c = 0; c < g->ncam; ++c) {
        lv_obj_t *r = trow(sec, 46);
        char name[16];
        snprintf(name, sizeof name, "CAM%d", g->ch[c]);
        int has = g->ch[c] - 1 < 64 && (g->has_cam >> (g->ch[c] - 1) & 1);
        l = ui_label(r, name, VG_FONT_MD_LV, has ? UI_C(TEXT) : UI_C(TEXT2));
        lv_obj_set_width(l, UI_PX(GW_CH));
        for (int k = 0; k < ncols; ++k) {
            lv_obj_t *dd = ui_set_dropdown(g->s, r, opts[k], grp_option_of(g, k, g->st.sel[k][c]), GW_DD);
            if (!has) lv_obj_set_style_text_color(dd, UI_C(TEXT2), 0);
            lv_obj_set_user_data(dd, (void *)(intptr_t)(k * CAMS + c));
            lv_obj_add_event_cb(dd, grp_sel_cb, LV_EVENT_VALUE_CHANGED, g);
            g->dd[k][c] = dd;
        }
    }
}

static void *groups_open(ui_set_t *s, lv_obj_t *pane)
{
    groups_t *g = calloc(1, sizeof *g);
    if (!g) return NULL;
    g->s = s;
    g->rm = -1;
    g->tsec = ui_set_section_index("record_targets");
    g->gsec = ui_set_section_index("record_groups");
    g->ncam = ui_set_channels(g->ch, CAMS, &g->has_cam);
    for (int c = 0; c < g->ncam; ++c) ++g->ch[c];
    if (g->tsec < 0 || g->gsec < 0) {
        ui_set_hide_actions(s);
        ui_set_note(pane, _("This build has no disk groups."), UI_C(TEXT2));
        free(g);
        return NULL;
    }
    groups_load(g);
    if (!g->nt) {
        ui_set_hide_actions(s);
        /* A file of before record_targets: its record.path is the one disk. */
        rows_t r;
        int legacy = 0;
        if (rows_load(&r, "record") == 0) {
            const char *p = cell(&r, 0, "path");
            legacy = p && p[0];
            rows_free(&r);
        }
        ui_set_note(pane, legacy ? _("Every camera records onto the one disk recorded onto. Set more disks or a share "
                                   "to Record in Disk Manager to put the cameras in groups.")
                                 : _("No disk or share is set to Record yet: set one to Record in Disk Manager. With "
                                   "two or more, the cameras can be put in groups, each recording onto its own "
                                   "disks."),
                    UI_C(TEXT2));
        free(g);
        return NULL;
    }
    ui_set_note(pane, _("Each channel's main stream, sub-stream and snapshots go to a group's disks: the video to the "
                      "disk with the most room, the oldest of the group making room when all are full; snapshots "
                      "beside the group's recordings. A group whose disks are all redundant keeps a second copy "
                      "of the channels set to it (Copy)."), UI_C(TEXT2));
    g->body = lv_obj_create(pane);
    ui_plain(g->body);
    lv_obj_set_size(g->body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(g->body, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(g->body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(g->body, VG_SPACE_MD, 0);
    groups_build(g);
    return g;
}

static int groups_dirty(void *st)
{
    groups_t *g = st;
    if (!g) return 0;
    for (int gi = 0; gi < g->st.ng; ++gi)
        if (g->name_ta[gi] && strcmp(lv_textarea_get_text(g->name_ta[gi]), g->st.gname[gi])) return 1;
    return memcmp(&g->st, &g->st0, sizeof g->st) != 0;
}

/* The channels whose column `k` is group `gi` ("all": every one), as a list. */
static void cams_text(const groups_t *g, int k, int gi, char *out, size_t cap)
{
    int n = 0;
    out[0] = 0;
    for (int c = 0; c < g->ncam; ++c)
        if (g->st.sel[k][c] == gi) {
            size_t l = strlen(out);
            snprintf(out + l, cap - l, "%s%d", l ? "," : "", g->ch[c]);
            ++n;
        }
    if (n && n == g->ncam) snprintf(out, cap, "all");
}

static int groups_save(void *st)
{
    groups_t *g = st;
    if (!g) return 0;
    for (int gi = 0; gi < g->st.ng; ++gi)
        if (g->name_ta[gi] && strcmp(lv_textarea_get_text(g->name_ta[gi]), g->st.gname[gi])) {
            ui_toast(UI_TOAST_BAD, _("Not saved: %s is not a group's name (letters, digits, - and _, each once)"),
                     lv_textarea_get_text(g->name_ta[gi]));
            return -1;
        }
    rows_t r, was;
    if (rows_load(&r, "record_targets") < 0) return -1;
    int have_was = rows_load(&was, "record_targets") == 0;
    for (int t = 0; t < g->nt && t < r.n_items; ++t) {
        char *c = cell(&r, t, "group");
        if (c && strcmp(g->trole[t], "read-only")) snprintf(c, VAL_MAX, "%s", g->st.gname[g->st.tgroup[t]]);
    }
    ui_errors_t errs;
    int rc = save_rows(r.sec, r.n_items, r.v, g->gen, &errs);
    int targets_saved = rc == 0;
    rows_free(&r);
    if (rc == 0 && rows_load(&r, "record_groups") == 0) {
        int nf = r.n_fields;
        char(*v)[VAL_MAX] = calloc((size_t)GROUPS * (size_t)nf, VAL_MAX);
        for (int gi = 0; v && gi < g->st.ng; ++gi) {
            int copy = grp_redundant(g, gi);
            for (int f = 0; f < nf; ++f) {
                const char *key = ui_model()->sections[r.sec].fields[f].key;
                char *o = v[gi * nf + f];
                if (!strcmp(key, "name")) snprintf(o, VAL_MAX, "%s", g->st.gname[gi]);
                /* a copy group copies both streams of the channels set to it */
                else if (!strcmp(key, "cameras")) cams_text(g, copy ? GC_COPY : GC_MAIN, gi, o, VAL_MAX);
                else if (!strcmp(key, "sub")) cams_text(g, copy ? GC_COPY : GC_SUB, gi, o, VAL_MAX);
                else if (!strcmp(key, "snap") && !copy) cams_text(g, GC_SNAP, gi, o, VAL_MAX);
            }
        }
        rc = v ? save_rows(r.sec, g->st.ng, v, generation(), &errs) : -1;
        free(v);
        rows_free(&r);
    }
    /* The groups refused: the disks' groups back as they were, not half
     * of the change. */
    if (rc != 0 && targets_saved && have_was) {
        ui_errors_t e2;
        save_rows(was.sec, was.n_items, was.v, generation(), &e2);
    }
    if (have_was) rows_free(&was);
    groups_load(g);
    groups_build(g);
    return rc;
}

static void groups_cancel(void *st)
{
    groups_t *g = st;
    if (!g) return;
    groups_load(g);
    groups_build(g);
}

static void groups_close(void *st)
{
    groups_t *g = st;
    if (!g) return;
    if (g->later) lv_timer_delete(g->later);
    free(g);
}

/* ---- Disk Quota --------------------------------------------------------------------
 * Quotas added like groups (vigil.yaml's quota list): each a name, its
 * channels (a channel in one quota at most) and its limits, the main
 * streams' and the sub-streams': its channels' recordings of a kind
 * together stay within its size, the oldest of them going first, and none
 * is kept longer than its days. Add and Edit open the editor in place of
 * the list (Done keeps it on the page, Save writes it); Remove asks
 * first. Whether a channel's sub-stream is recorded at all is the
 * Schedule's (cameras[].record_sub); the sub-streams' share of a full
 * pool (record.sub_share) is the file's and the API's only. */

#define QUOTAS CAMS

typedef struct {
    char     name[24];
    uint64_t cams;                      /* bit c: channel c + 1 */
    int      gb[2], days[2];            /* [0] main streams, [1] sub-streams; 0 no limit */
} qent_t;

typedef struct {
    ui_set_t   *s;
    int         sec;
    unsigned    gen;
    int         has_sub;                /* this build has the sub-streams' limits */
    int         nch, ch[CAMS];          /* every channel, 0-based */
    uint64_t    has_cam;
    qent_t      q[QUOTAS], q0[QUOTAS], qb[QUOTAS];  /* the page's, as stored, before the editor opened */
    int         n, n0, nb;
    int         edit, edit_new, rm;     /* the quota edited (-1 none), made by Add; the one Remove asks about */
    lv_obj_t   *body;
    lv_obj_t   *ed_name, *ed_gb[2], *ed_days[2];
    lv_timer_t *later;
} quota_t;

static void quota_load(quota_t *q)
{
    q->gen = generation();
    q->n = 0;
    memset(q->q, 0, sizeof q->q);
    rows_t r;
    if (rows_load(&r, "quota") == 0) {
        q->has_sub = field_of(r.sec, "sub_max_gb") >= 0;
        uint64_t seen = 0;
        for (int i = 0; i < r.n_items && q->n < QUOTAS; ++i) {
            qent_t *e = &q->q[q->n++];
            const char *name = cell(&r, i, "name"), *cams = cell(&r, i, "cameras");
            snprintf(e->name, sizeof e->name, "%.23s", name ? name : "");
            /* a channel in two (a file written by hand) is the first's, as the recorder has it */
            e->cams = cams_bits(cams ? cams : "") & ~seen;
            seen |= e->cams;
            static const char *const keys[2][2] = { { "max_gb", "max_days" }, { "sub_max_gb", "sub_max_days" } };
            for (int k = 0; k < 2; ++k) {
                const char *g = cell(&r, i, keys[k][0]), *d = cell(&r, i, keys[k][1]);
                e->gb[k] = g ? atoi(g) : 0;
                e->days[k] = d ? atoi(d) : 0;
            }
        }
        rows_free(&r);
    }
    memcpy(q->q0, q->q, sizeof q->q);
    q->n0 = q->n;
}

/* "1, 3", or none */
static void chans_text(uint64_t cams, char *out, size_t cap)
{
    out[0] = 0;
    for (int c = 0; c < 64; ++c)
        if (cams >> c & 1) {
            size_t l = strlen(out);
            snprintf(out + l, cap - l, "%s%d", l ? ", " : "", c + 1);
        }
    if (!out[0]) snprintf(out, cap, "%s", TR(S_NONE));
}

/* "50 GB, 30 days", "no limit" */
static void limit_text(int gb, int days, char *out, size_t cap)
{
    if (gb && days) snprintf(out, cap, _("%d GB, %d %s"), gb, days, TR(S_DAYS));
    else if (gb) snprintf(out, cap, _("%d GB"), gb);
    else if (days) snprintf(out, cap, "%d %s", days, TR(S_DAYS));
    else snprintf(out, cap, "%s", TR(S_NO_LIMIT));
}

static void quota_build(quota_t *q);

static void quota_later_cb(lv_timer_t *t)
{
    quota_t *q = lv_timer_get_user_data(t);
    q->later = NULL;
    quota_build(q);
}

/* An event's own object must not be deleted under it: built again just after. */
static void quota_rebuild_soon(quota_t *q)
{
    if (q->later) return;
    q->later = lv_timer_create(quota_later_cb, 0, q);
    lv_timer_set_repeat_count(q->later, 1);
}

/* The editor's fields into the quota edited (its channels go in as they
 * are clicked). */
static void editor_read(quota_t *q)
{
    if (q->edit < 0 || !q->ed_name) return;
    qent_t *e = &q->q[q->edit];
    snprintf(e->name, sizeof e->name, "%s", lv_textarea_get_text(q->ed_name));
    for (int k = 0; k < (q->has_sub ? 2 : 1); ++k) {
        e->gb[k] = ui_set_number_get(q->ed_gb[k]);
        e->days[k] = ui_set_number_get(q->ed_days[k]);
    }
}

static void editor_open(quota_t *q, int i)
{
    memcpy(q->qb, q->q, sizeof q->q);
    q->nb = q->n;
    q->edit_new = i < 0;
    if (i < 0) {
        if (q->n >= QUOTAS) {
            ui_toast(UI_TOAST_WARN, _("At most %d quotas"), QUOTAS);
            return;
        }
        i = q->n++;
        qent_t *e = &q->q[i];
        memset(e, 0, sizeof *e);
        /* A name of its own: quotaN, the first N not taken. */
        for (int k = i + 1;; ++k) {
            snprintf(e->name, sizeof e->name, "quota%d", k % 100);
            int taken = 0;
            for (int j = 0; j < q->n; ++j) taken |= j != i && !strcmp(q->q[j].name, e->name);
            if (!taken) break;
        }
    }
    q->edit = i;
    quota_rebuild_soon(q);
}

static void add_cb(lv_event_t *e) { editor_open(lv_event_get_user_data(e), -1); }

static void edit_cb(lv_event_t *e)
{
    editor_open(lv_event_get_user_data(e), (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e)));
}

static void remove_yes(void *user)
{
    quota_t *q = user;
    if (q->rm < 0 || q->rm >= q->n) return;
    memmove(&q->q[q->rm], &q->q[q->rm + 1], (size_t)(q->n - q->rm - 1) * sizeof q->q[0]);
    --q->n;
    q->rm = -1;
    quota_rebuild_soon(q);
}

static void remove_cb(lv_event_t *e)
{
    quota_t *q = lv_event_get_user_data(e);
    q->rm = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    if (q->rm < 0 || q->rm >= q->n) return;
    char text[224];
    snprintf(text, sizeof text, _("Remove the quota %s? Its channels are then limited only by the disk (once saved)."),
             q->q[q->rm].name);
    ui_confirm(text, TR(S_REMOVE), remove_yes, q);
}

static int name_ok(quota_t *q)
{
    const char *name = q->q[q->edit].name;
    for (int j = 0; j < q->n; ++j)
        if (j != q->edit && !strcmp(q->q[j].name, name)) {
            ui_toast(UI_TOAST_WARN, _("There is a quota %s already"), name);
            return 0;
        }
    if (!name[0]) ui_toast(UI_TOAST_WARN, _("The quota needs a name"));
    return name[0] != 0;
}

static void done_cb(lv_event_t *e)
{
    quota_t *q = lv_event_get_user_data(e);
    editor_read(q);
    if (!name_ok(q)) return;
    q->edit = -1;
    quota_rebuild_soon(q);
}

static void cancel_cb(lv_event_t *e)
{
    quota_t *q = lv_event_get_user_data(e);
    memcpy(q->q, q->qb, sizeof q->q);
    q->n = q->nb;
    q->edit = -1;
    quota_rebuild_soon(q);
}

/* A channel of the quota edited: in it, and out of any other. */
static void ed_chan_cb(lv_event_t *e)
{
    quota_t *q = lv_event_get_user_data(e);
    lv_obj_t *b = lv_event_get_target(e);
    int c = (int)(intptr_t)lv_obj_get_user_data(b);
    if (q->edit < 0) return;
    uint64_t bit = 1ull << c;
    if (q->q[q->edit].cams & bit) {
        q->q[q->edit].cams &= ~bit;
        lv_obj_remove_state(b, LV_STATE_CHECKED);
        return;
    }
    for (int j = 0; j < q->n; ++j) q->q[j].cams &= ~bit;
    q->q[q->edit].cams |= bit;
    lv_obj_add_state(b, LV_STATE_CHECKED);
}

/* A row of channel squares that wraps. */
static lv_obj_t *chan_row(lv_obj_t *box)
{
    lv_obj_t *row = ui_set_hbox(box);
    lv_obj_set_style_pad_column(row, VG_SPACE_XS, 0);
    lv_obj_set_style_pad_row(row, VG_SPACE_XS, 0);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW_WRAP);
    return row;
}

/* A label and its number, wrapping together. */
static lv_obj_t *quota_number(ui_set_t *s, lv_obj_t *box, const char *label, int v, int max)
{
    lv_obj_t *h = ui_set_hbox(box);
    lv_obj_t *l = ui_label(h, label, VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_set_width(l, UI_PX(100));
    return ui_set_number(s, h, v, 0, max);
}

/* The list's columns at 100 %. */
enum { QC_NAME = 170, QC_CHANS = 200, QC_MAIN = 180, QC_SUB = 180, QC_SUM = QC_NAME + QC_CHANS + QC_MAIN + QC_SUB };

static void qcol(lv_obj_t *row, const char *text, int w, lv_color_t c)
{
    lv_obj_t *l = ui_label(row, text, VG_FONT_SM_LV, c);
    lv_obj_set_width(l, col_w(w, QC_SUM));
    lv_obj_set_height(l, lv_font_get_line_height(VG_FONT_SM_LV));
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
}

static void list_view(quota_t *q)
{
    lv_obj_t *sec = ui_set_section(q->body, TR(S_QUOTAS));
    lv_obj_set_style_pad_row(sec, 0, 0);
    lv_obj_t *h = trow(sec, 30);
    qcol(h, TR(S_NAME), QC_NAME, UI_C(TEXT2));
    qcol(h, TR(S_CHANNELS), QC_CHANS, UI_C(TEXT2));
    qcol(h, TR(S_MAIN_STREAMS), QC_MAIN, UI_C(TEXT2));
    if (q->has_sub) qcol(h, TR(S_SUB_STREAMS), QC_SUB, UI_C(TEXT2));
    for (int i = 0; i < q->n; ++i) {
        const qent_t *e = &q->q[i];
        lv_obj_t *r = trow(sec, 44);
        char t[96];
        qcol(r, e->name, QC_NAME, UI_C(TEXT));
        chans_text(e->cams, t, sizeof t);
        qcol(r, t, QC_CHANS, e->cams ? UI_C(TEXT) : UI_C(TEXT2));
        limit_text(e->gb[0], e->days[0], t, sizeof t);
        qcol(r, t, QC_MAIN, UI_C(TEXT));
        if (q->has_sub) {
            limit_text(e->gb[1], e->days[1], t, sizeof t);
            qcol(r, t, QC_SUB, UI_C(TEXT));
        }
        lv_obj_t *ed = ui_set_button(q->s, r, LV_SYMBOL_EDIT, TR(S_EDIT));
        lv_obj_set_height(ed, UI_PX(32));
        lv_obj_set_user_data(ed, (void *)(intptr_t)i);
        lv_obj_add_event_cb(ed, edit_cb, LV_EVENT_CLICKED, q);
        lv_obj_t *rm = ui_set_button(q->s, r, LV_SYMBOL_TRASH, TR(S_REMOVE));
        lv_obj_set_height(rm, UI_PX(32));
        lv_obj_set_user_data(rm, (void *)(intptr_t)i);
        lv_obj_add_event_cb(rm, remove_cb, LV_EVENT_CLICKED, q);
    }
    if (!q->n) ui_set_empty(sec, TR(S_NO_QUOTAS));
    lv_obj_t *bar = ui_set_hbox(sec);
    lv_obj_set_style_pad_top(bar, VG_SPACE_SM, 0);
    lv_obj_t *add = ui_set_button(q->s, bar, LV_SYMBOL_PLUS, TR(S_ADD_QUOTA));
    lv_obj_add_event_cb(add, add_cb, LV_EVENT_CLICKED, q);
}

static void editor_view(quota_t *q)
{
    qent_t *e = &q->q[q->edit];
    char title[64];
    snprintf(title, sizeof title, "%s", q->edit_new ? TR(S_NEW_QUOTA) : e->name);
    lv_obj_t *sec = ui_set_section(q->body, title);
    q->ed_name = ui_set_text(q->s, ui_set_row(sec, TR(S_NAME), _("Letters, digits, - and _.")), e->name, 23, 240);
    lv_obj_t *box = ui_set_row(sec, TR(S_CHANNELS), TR(S_QUOTA_CHANNELS_HELP));
    lv_obj_t *row = chan_row(box);
    for (int c = 0; c < q->nch; ++c) {
        lv_obj_t *b = ui_set_chan_btn(row, q->ch[c], q->has_cam, 0);
        lv_group_add_obj(ui_set_group(q->s), b);
        lv_obj_set_user_data(b, (void *)(intptr_t)q->ch[c]);
        lv_obj_add_event_cb(b, ed_chan_cb, LV_EVENT_CLICKED, q);
        if (e->cams >> q->ch[c] & 1) lv_obj_add_state(b, LV_STATE_CHECKED);
    }
    static const char *const help[2] = {
        N_("Their main streams' recordings together; beyond it the oldest of them are deleted, whichever channel "
        "recorded them. Days: none is kept longer. 0: no limit."),
        N_("The same for their recorded sub-streams (Record Mode)."),
    };
    for (int k = 0; k < (q->has_sub ? 2 : 1); ++k) {
        box = ui_set_row(sec, k ? TR(S_SUB_STREAMS) : TR(S_MAIN_STREAMS), _(help[k]));
        q->ed_gb[k] = quota_number(q->s, box, TR(S_MAX_SIZE_GB), e->gb[k], 1000000);
        q->ed_days[k] = quota_number(q->s, box, TR(S_MAX_DAYS), e->days[k], 3650);
    }
    lv_obj_t *bar = ui_set_hbox(sec);
    lv_obj_set_style_pad_ver(bar, VG_SPACE_SM, 0);
    lv_obj_t *done = ui_set_button(q->s, bar, LV_SYMBOL_OK, TR(S_DONE));
    ui_btn_accent(done);
    lv_obj_add_event_cb(done, done_cb, LV_EVENT_CLICKED, q);
    lv_obj_t *cancel = ui_set_button(q->s, bar, LV_SYMBOL_CLOSE, TR(S_CANCEL));
    lv_obj_add_event_cb(cancel, cancel_cb, LV_EVENT_CLICKED, q);
    ui_set_note(sec, _("Done keeps it on this page; Save writes the page."), UI_C(TEXT2));
    lv_group_focus_obj(q->ed_name);
}

static void quota_build(quota_t *q)
{
    lv_obj_clean(q->body);
    q->ed_name = NULL;
    if (q->edit >= 0) editor_view(q);
    else list_view(q);
}

static void *quota_open(ui_set_t *s, lv_obj_t *pane)
{
    quota_t *q = calloc(1, sizeof *q);
    if (!q) return NULL;
    q->s = s;
    q->edit = q->rm = -1;
    q->sec = ui_set_section_index("quota");
    if (q->sec < 0 || field_of(q->sec, "cameras") < 0) {
        ui_set_hide_actions(s);
        ui_set_note(pane, _("This build has no disk quotas."), UI_C(TEXT2));
        free(q);
        return NULL;
    }
    q->nch = ui_set_channels(q->ch, CAMS, &q->has_cam);
    quota_load(q);
    ui_set_note(pane, TR(S_QUOTA_NOTE), UI_C(TEXT2));
    q->body = lv_obj_create(pane);
    ui_plain(q->body);
    lv_obj_set_size(q->body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(q->body, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(q->body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(q->body, VG_SPACE_MD, 0);
    quota_build(q);
    return q;
}

static int quota_rows_dirty(quota_t *q)
{
    editor_read(q);
    return q->n != q->n0 || memcmp(q->q, q->q0, sizeof q->q[0] * (size_t)q->n);
}

static int quota_dirty(void *st)
{
    quota_t *q = st;
    return q && quota_rows_dirty(q);
}

static int quota_save_rows(quota_t *q, unsigned gen)
{
    int nf = ui_model()->sections[q->sec].n_fields;
    char(*v)[VAL_MAX] = calloc((size_t)(q->n ? q->n : 1) * (size_t)nf, VAL_MAX);
    if (!v) return -1;
    for (int i = 0; i < q->n; ++i) {
        const qent_t *e = &q->q[i];
        for (int f = 0; f < nf; ++f) {
            const char *key = ui_model()->sections[q->sec].fields[f].key;
            char *c = v[i * nf + f];
            if (!strcmp(key, "name")) snprintf(c, VAL_MAX, "%s", e->name);
            else if (!strcmp(key, "cameras")) {
                c[0] = 0;
                for (int k = 0; k < 64; ++k)
                    if (e->cams >> k & 1) snprintf(c + strlen(c), VAL_MAX - strlen(c), "%s%d", c[0] ? "," : "", k + 1);
            } else if (!strcmp(key, "max_gb")) snprintf(c, VAL_MAX, "%d", e->gb[0]);
            else if (!strcmp(key, "max_days")) snprintf(c, VAL_MAX, "%d", e->days[0]);
            else if (!strcmp(key, "sub_max_gb")) snprintf(c, VAL_MAX, "%d", e->gb[1]);
            else if (!strcmp(key, "sub_max_days")) snprintf(c, VAL_MAX, "%d", e->days[1]);
        }
    }
    ui_errors_t errs;
    int rc = save_rows(q->sec, q->n, v, gen, &errs);
    free(v);
    return rc;
}

static void quota_show_stored(quota_t *q)
{
    quota_load(q);
    q->edit = -1;
    quota_rebuild_soon(q);
}

static int quota_save(void *st)
{
    quota_t *q = st;
    if (!q) return 0;
    if (q->edit >= 0) {
        editor_read(q);
        if (!name_ok(q)) return -1;
    }
    int rc = quota_rows_dirty(q) ? quota_save_rows(q, q->gen) : 0;
    quota_show_stored(q);
    return rc;
}

static void quota_cancel(void *st)
{
    quota_t *q = st;
    if (!q) return;
    quota_show_stored(q);
}

static void quota_close(void *st)
{
    quota_t *q = st;
    if (!q) return;
    if (q->later) lv_timer_delete(q->later);
    free(q);
}

/* ---- Network Storage ------------------------------------------------------------------- */

/* The shares (vigil.yaml's nas list) as a table with each one's state, and
 * Add, Edit and Remove under it; Add and Edit open a window with the
 * share's form, Test and OK. */

typedef struct nas_page nas_page_t;

typedef struct {
    nas_page_t *p;
    int         item;               /* the share edited, -1 a new one */
    char        stored[24];         /* its saved name ("" new) */
    lv_obj_t   *type, *name, *server, *share, *user, *pass, *guest, *v3, *v4, *opts;
    lv_obj_t   *port, *path, *anon;                       /* FTP */
    lv_obj_t   *up_cams[2], *up_ev[2][EVK], *up_rows[2][2]; /* FTP: what is uploaded, UP_* */
    int         up_n;                                      /* the channels the pickers list */
    lv_obj_t   *support, *msg, *ok, *osk;
} nas_win_t;

struct nas_page {
    ui_set_t   *s;
    rows_t      rows;               /* the saved shares, as text */
    unsigned    gen;
    int         sel;                /* the selected row, -1 none */
    lv_obj_t   *table, *edit, *remove;
    lv_obj_t   *row[UI_NAS_MAX], *state[UI_NAS_MAX];
    lv_timer_t *timer;
    nas_win_t  *win;
};

static int is_nfs(const char *type) { return !strcmp(type, "nfs"); }
static int is_ftp(const char *type) { return !strcmp(type, "ftp"); }

static const char *nas_cell(nas_page_t *p, int i, const char *key)
{
    const char *c = cell(&p->rows, i, key);
    return c ? c : "";
}

static void nas_state_text(nas_page_t *p, int i, const ui_nas_state_t *st, int nst)
{
    const ui_nas_state_t *s = NULL;
    for (int k = 0; k < nst && !s; ++k)
        if (!strcmp(st[k].name, nas_cell(p, i, "name"))) s = &st[k];
    lv_obj_t *l = p->state[i];
    if (s && s->ftp) {
        /* Not mounted: how its uploads go. */
        int on = (cams_bits(nas_cell(p, i, "video_cameras")) && nas_cell(p, i, "video_events")[0]) ||
                 (cams_bits(nas_cell(p, i, "snapshot_cameras")) && nas_cell(p, i, "snapshot_events")[0]);
        if (s->fails && s->result[0]) {
            lv_label_set_text(l, ui_tm(s->result));
            lv_obj_set_style_text_color(l, UI_C(BAD), 0);
        } else if (!on) {
            lv_label_set_text(l, _("uploads off"));
            lv_obj_set_style_text_color(l, UI_C(TEXT2), 0);
        } else if (s->done || s->queued) {
            lv_label_set_text_fmt(l, _("%u uploaded%s"), s->done, s->queued ? _(", sending...") : "");
            lv_obj_set_style_text_color(l, UI_C(OK), 0);
        } else {
            lv_label_set_text(l, _("nothing to upload yet"));
            lv_obj_set_style_text_color(l, UI_C(TEXT2), 0);
        }
        return;
    }
    if (s && s->mounted) {
        lv_label_set_text_fmt(l, _("mounted%s%s"), s->proto[0] ? ", " : "", s->proto);
        lv_obj_set_style_text_color(l, UI_C(OK), 0);
    } else if (s && s->last && !s->ok) {
        /* "cannot mount 10.0.0.6:/export: the server did not answer": the why. */
        const char *why = s->result, *c = strstr(why, "cannot mount ") == why ? strrchr(why, ':') : NULL;
        lv_label_set_text(l, c && c[1] == ' ' ? c + 2 : ui_tm(why));
        lv_obj_set_style_text_color(l, UI_C(BAD), 0);
    } else {
        lv_label_set_text(l, s && s->last ? _("not mounted: trying again") : _("mounting..."));
        lv_obj_set_style_text_color(l, s && s->last ? UI_C(WARN) : UI_C(TEXT2), 0);
    }
}

static void nas_states(nas_page_t *p)
{
    ui_nas_state_t st[UI_NAS_MAX];
    memset(st, 0, sizeof st);
    int n = MG() && MG()->nas_states ? MG()->nas_states(st, UI_NAS_MAX) : 0;
    for (int i = 0; i < p->rows.n_items && i < UI_NAS_MAX; ++i) nas_state_text(p, i, st, n);
}

static void nas_select(nas_page_t *p, int i)
{
    p->sel = i >= 0 && i < p->rows.n_items ? i : -1;
    for (int k = 0; k < p->rows.n_items && k < UI_NAS_MAX; ++k) {
        if (k == p->sel) lv_obj_add_state(p->row[k], LV_STATE_CHECKED);
        else lv_obj_remove_state(p->row[k], LV_STATE_CHECKED);
    }
    if (p->sel < 0) {
        lv_obj_add_state(p->edit, LV_STATE_DISABLED);
        lv_obj_add_state(p->remove, LV_STATE_DISABLED);
    } else {
        lv_obj_remove_state(p->edit, LV_STATE_DISABLED);
        lv_obj_remove_state(p->remove, LV_STATE_DISABLED);
    }
}

static void nas_row_cb(lv_event_t *e)
{
    nas_page_t *p = lv_event_get_user_data(e);
    lv_obj_t *r = lv_event_get_current_target(e);
    for (int i = 0; i < p->rows.n_items && i < UI_NAS_MAX; ++i)
        if (p->row[i] == r) nas_select(p, i);
}

/* A row of the table: the header, or a share's (a button, selected by a
 * click or Enter). */
static lv_obj_t *nas_trow(nas_page_t *p, int header)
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
    lv_obj_add_event_cb(r, nas_row_cb, LV_EVENT_CLICKED, p);
    lv_group_add_obj(ui_set_group(p->s), r);
    return r;
}

/* A cell `pct` % of the row wide (0: the rest), one line cut with "...". */
static lv_obj_t *nas_tcell(lv_obj_t *row, const char *text, int pct, lv_color_t c)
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

static void nas_build(nas_page_t *p)
{
    lv_obj_clean(p->table);
    memset(p->row, 0, sizeof p->row);
    memset(p->state, 0, sizeof p->state);
    if (!p->rows.n_items) {
        ui_set_empty(p->table, _("No network storage yet: Add one."));
        nas_select(p, -1);
        return;
    }
    lv_obj_t *h = nas_trow(p, 1);
    static const char *const head[] = { N_("Name"), N_("Type"), N_("Server / share"), N_("State") };
    static const int pct[] = { 16, 10, 32, 0 };
    for (int k = 0; k < 4; ++k) nas_tcell(h, _(head[k]), pct[k], UI_C(TEXT2));
    for (int i = 0; i < p->rows.n_items && i < UI_NAS_MAX; ++i) {
        const char *type = nas_cell(p, i, "type"), *srv = nas_cell(p, i, "server"), *sh = nas_cell(p, i, "share");
        char where[200];
        if (is_ftp(type)) {
            const char *port = nas_cell(p, i, "port"), *path = nas_cell(p, i, "path");
            snprintf(where, sizeof where, "ftp://%s%s%s/%s", srv, strcmp(port, "21") && port[0] ? ":" : "",
                     strcmp(port, "21") ? port : "", path[0] == '/' ? path + 1 : path);
        } else if (is_nfs(type)) snprintf(where, sizeof where, "%s:%s", srv, sh);
        else snprintf(where, sizeof where, "//%s/%s", srv, sh[0] == '/' ? sh + 1 : sh);
        lv_obj_t *r = p->row[i] = nas_trow(p, 0);
        nas_tcell(r, nas_cell(p, i, "name"), pct[0], UI_C(TEXT));
        nas_tcell(r, is_ftp(type)   ? _("FTP")
                     : is_nfs(type) ? (!strcmp(nas_cell(p, i, "nfs_version"), "3") ? _("NFSv3") : _("NFSv4"))
                                    : _("SMB"),
                  pct[1], UI_C(TEXT));
        nas_tcell(r, where, pct[2], UI_C(TEXT));
        p->state[i] = nas_tcell(r, "", pct[3], UI_C(TEXT2));
    }
    nas_states(p);
    nas_select(p, p->sel < p->rows.n_items ? p->sel : p->rows.n_items - 1);
}

static int nas_load(nas_page_t *p)
{
    rows_free(&p->rows);
    p->gen = generation();
    return rows_load(&p->rows, "nas");
}

static void nas_tick(lv_timer_t *t)
{
    nas_page_t *p = lv_timer_get_user_data(t);
    if (p->win) return;
    if (generation() != p->gen) {
        if (nas_load(p) == 0) nas_build(p);
        return;
    }
    nas_states(p);
}

/* Save the list as `vals` (n items), item k read from stored item
 * origin[k] (-1 new); the window's message line, or a toast, says why
 * not. 0 when saved. */
static int nas_save_list(nas_page_t *p, int n, char (*vals)[VAL_MAX], const int *origin, lv_obj_t *msg)
{
    const ui_section_t *sec = &ui_model()->sections[p->rows.sec];
    const char **v = calloc((size_t)(n ? n : 1) * (size_t)sec->n_fields, sizeof *v);
    if (!v) return -1;
    for (int i = 0; i < n * sec->n_fields; ++i) v[i] = vals[i];
    ui_errors_t errs;
    memset(&errs, 0, sizeof errs);
    ui_save_rc_t rc = ui_model()->save(p->rows.sec, n, v, origin, p->gen, &errs);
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

/* An FTP share's two uploads: its video (the recordings: event clips,
 * continuous pieces) and its snapshots, each a channel picker and the
 * schedule's kinds of event. */
enum { UP_VIDEO, UP_SNAP };
static const char *const k_up_keys[2][2] = { { "video_cameras", "video_events" },
                                             { "snapshot_cameras", "snapshot_events" } };

/* "motion,ai" as SCHED_EV_* bits (k_ev_keys' order). */
static unsigned events_bits(const char *s)
{
    unsigned b = 0;
    for (const char *p = s; p && *p;) {
        p += strspn(p, ", ");
        size_t n = strcspn(p, ", ");
        for (int k = 0; n && k < EVK; ++k)
            if (strlen(k_ev_keys[k]) == n && !strncmp(p, k_ev_keys[k], n)) b |= 1u << k;
        p += n;
    }
    return b;
}

/* A kind of event's box: the box, the schedule's dot and its name (a
 * click on the name ticks it too). */
static void ev_name_cb(lv_event_t *e)
{
    lv_obj_t *cb = lv_event_get_user_data(e);
    if (lv_obj_has_state(cb, LV_STATE_CHECKED)) lv_obj_remove_state(cb, LV_STATE_CHECKED);
    else lv_obj_add_state(cb, LV_STATE_CHECKED);
    lv_obj_send_event(cb, LV_EVENT_VALUE_CHANGED, NULL);
}

/* The Type list's order: SMB, NFS, FTP. */
static int win_nfs(const nas_win_t *w) { return lv_dropdown_get_selected(w->type) == 1; }
static int win_ftp(const nas_win_t *w) { return lv_dropdown_get_selected(w->type) == 2; }
static int checked(lv_obj_t *o) { return lv_obj_has_state(o, LV_STATE_CHECKED); }

static void win_entry(const nas_win_t *w, ui_nas_t *n)
{
    memset(n, 0, sizeof *n);
    snprintf(n->type, sizeof n->type, "%s", win_ftp(w) ? "ftp" : win_nfs(w) ? "nfs" : "smb");
    snprintf(n->name, sizeof n->name, "%s", lv_textarea_get_text(w->name));
    snprintf(n->server, sizeof n->server, "%s", lv_textarea_get_text(w->server));
    snprintf(n->share, sizeof n->share, "%s", lv_textarea_get_text(w->share));
    snprintf(n->user, sizeof n->user, "%s", lv_textarea_get_text(w->user));
    snprintf(n->password, sizeof n->password, "%s", lv_textarea_get_text(w->pass));
    snprintf(n->options, sizeof n->options, "%s", lv_textarea_get_text(w->opts));
    n->guest = lv_obj_has_state(w->guest, LV_STATE_CHECKED);
    n->nfs_version = lv_obj_has_state(w->v3, LV_STATE_CHECKED) ? 3 : 4;
    snprintf(n->path, sizeof n->path, "%s", lv_textarea_get_text(w->path));
    n->port = atoi(lv_textarea_get_text(w->port));
    n->anonymous = checked(w->anon);
}

/* What the window's upload `u` (UP_*) says, as the configuration's text. */
static void win_up_text(const nas_win_t *w, int u, char *cams, size_t ccap, char *events, size_t ecap)
{
    uint64_t m = ui_chan_multi_get(w->up_cams[u]);
    cams[0] = 0;
    if (w->up_n && (int)__builtin_popcountll(m) == w->up_n) {
        snprintf(cams, ccap, "all");
    } else {
        for (int c = 0; c < w->up_n; ++c)
            if (m >> c & 1) {
                size_t l = strlen(cams);
                snprintf(cams + l, ccap - l, "%s%d", l ? "," : "", c + 1);
            }
    }
    events[0] = 0;
    for (int k = 0; k < EVK; ++k)
        if (checked(w->up_ev[u][k])) {
            size_t l = strlen(events);
            snprintf(events + l, ecap - l, "%s%s", l ? "," : "", k_ev_keys[k]);
        }
}

/* The row (label and widgets) a widget made by ui_set_row's box is in. */
static lv_obj_t *row_of(lv_obj_t *w)
{
    return lv_obj_get_parent(lv_obj_get_parent(lv_obj_get_parent(w)));
}

static void show_if(lv_obj_t *o, int on)
{
    if (on) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

static void enable_if(lv_obj_t *o, int on)
{
    if (on) lv_obj_remove_state(o, LV_STATE_DISABLED);
    else lv_obj_add_state(o, LV_STATE_DISABLED);
}

/* The fields of the type chosen; User and Password greyed for a guest or
 * an anonymous login; what the kernel cannot mount said, and OK refused. */
static void win_sync(nas_win_t *w)
{
    int nfs = win_nfs(w), ftp = win_ftp(w), smb = !nfs && !ftp;
    int guest = smb ? checked(w->guest) : ftp ? checked(w->anon) : 0;
    show_if(row_of(w->share), !ftp);
    show_if(row_of(w->port), ftp);
    show_if(row_of(w->path), ftp);
    show_if(row_of(w->user), !nfs);
    show_if(row_of(w->pass), !nfs);
    show_if(row_of(w->guest), smb);
    show_if(row_of(w->anon), ftp);
    show_if(row_of(w->v3), nfs);
    show_if(row_of(w->opts), nfs);
    for (int u = 0; u < 2; ++u)
        for (int r = 0; r < 2; ++r) show_if(w->up_rows[u][r], ftp);
    /* laid out only once shown */
    for (int u = 0; ftp && u < 2; ++u) ui_chan_pick_fit(w->up_cams[u]);
    enable_if(w->user, !guest);
    enable_if(w->pass, !guest);
    lv_obj_t *ul = lv_obj_get_child(row_of(w->user), 0), *pl = lv_obj_get_child(row_of(w->pass), 0);
    lv_obj_set_style_text_color(ul, guest ? UI_C(TEXT2) : UI_C(TEXT), 0);
    lv_obj_set_style_text_color(pl, guest ? UI_C(TEXT2) : UI_C(TEXT), 0);
    char why[160] = "";
    int ok = MG() && MG()->nas_support &&
             MG()->nas_support(ftp ? "ftp" : nfs ? "nfs" : "smb", nfs ? (lv_obj_has_state(w->v3, LV_STATE_CHECKED) ? 3 : 4) : 0,
                               why, sizeof why);
    lv_label_set_text_fmt(w->support, LV_SYMBOL_WARNING "  %s", why[0] ? ui_tm(why) : _("Not available"));
    show_if(w->support, !ok);
    enable_if(w->ok, ok);
}

static void win_sync_cb(lv_event_t *e) { win_sync(lv_event_get_user_data(e)); }

static void win_radio_cb(lv_event_t *e)
{
    nas_win_t *w = lv_event_get_user_data(e);
    lv_obj_t *on = lv_event_get_target(e);
    lv_obj_add_state(on, LV_STATE_CHECKED);
    lv_obj_remove_state(on == w->v3 ? w->v4 : w->v3, LV_STATE_CHECKED);
    win_sync(w);
}

static void win_ta_click_cb(lv_event_t *e)
{
    nas_win_t *w = lv_event_get_user_data(e);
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

static lv_obj_t *win_text(nas_win_t *w, lv_obj_t *box, const char *value, int max_len, int password)
{
    lv_obj_t *ta = lv_textarea_create(box);
    lv_textarea_set_one_line(ta, 1);
    lv_textarea_set_max_length(ta, (uint32_t)max_len);
    lv_textarea_set_text(ta, value);
    lv_obj_set_width(ta, LV_PCT(100));
    lv_obj_add_event_cb(ta, win_ta_click_cb, LV_EVENT_CLICKED, w);
    lv_obj_add_event_cb(ta, win_ta_ready_cb, LV_EVENT_READY, w);
    ui_focus_style(ta);
    ui_popup_focus_add(ta);
    if (password) ui_popup_focus_add(ui_secret(ta));
    return ta;
}

static lv_obj_t *win_check(lv_obj_t *box, const char *text, int on, int radio)
{
    lv_obj_t *cb = lv_checkbox_create(box);
    lv_checkbox_set_text(cb, text);
    if (on) lv_obj_add_state(cb, LV_STATE_CHECKED);
    if (radio) {
        /* A radio button: a ring, and a dot in it when chosen. */
        lv_obj_set_style_radius(cb, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
        lv_obj_set_style_bg_image_src(cb, NULL, LV_PART_INDICATOR | LV_STATE_CHECKED);
        lv_obj_set_style_border_color(cb, UI_C(PANEL), LV_PART_INDICATOR | LV_STATE_CHECKED);
        lv_obj_set_style_border_width(cb, VG_SIZE_FOCUS_RING, LV_PART_INDICATOR | LV_STATE_CHECKED);
        lv_obj_set_style_outline_color(cb, UI_C(ACCENT), LV_PART_INDICATOR | LV_STATE_CHECKED);
        lv_obj_set_style_outline_width(cb, VG_SIZE_FOCUS_GAP, LV_PART_INDICATOR | LV_STATE_CHECKED);
        lv_obj_set_style_outline_pad(cb, 0, LV_PART_INDICATOR | LV_STATE_CHECKED);
    }
    ui_focus_style(cb);
    ui_popup_focus_add(cb);
    return cb;
}

static void win_free_cb(lv_event_t *e)
{
    nas_win_t *w = lv_event_get_user_data(e);
    if (w->p->win == w) w->p->win = NULL;
    free(w);
}

static void win_cancel_cb(lv_event_t *e)
{
    (void)e;
    ui_popup_close();
}

static void win_test_done(void *user, int ok, const char *msg)
{
    (void)user;
    ui_toast(ok ? UI_TOAST_OK : UI_TOAST_BAD, "%s", msg && *msg ? ui_tm(msg) : ok ? _("The share works") : _("Test failed"));
}

static void win_test_cb(lv_event_t *e)
{
    nas_win_t *w = lv_event_get_user_data(e);
    ui_nas_t n;
    win_entry(w, &n);
    int id = MG() && MG()->nas_test ? MG()->nas_test(&n, w->stored) : -1;
    memset(&n, 0, sizeof n);
    if (id <= 0) {
        lv_label_set_text(w->msg, id == UI_MGMT_EUNMANAGED ? _(LV_SYMBOL_WARNING "  vigild does not manage this system")
                                                           : _(LV_SYMBOL_WARNING "  Cannot test now"));
        lv_obj_set_style_text_color(w->msg, UI_C(BAD), 0);
        return;
    }
    ui_set_follow_job(w->p->s, id, w->msg, win_test_done, w);
}

static void win_ok_cb(lv_event_t *e)
{
    nas_win_t *w = lv_event_get_user_data(e);
    nas_page_t *p = w->p;
    const ui_section_t *sec = &ui_model()->sections[p->rows.sec];
    int nf = sec->n_fields, n = p->rows.n_items + (w->item < 0), at = w->item < 0 ? n - 1 : w->item;
    char (*v)[VAL_MAX] = calloc((size_t)n * (size_t)nf, VAL_MAX);
    int *origin = calloc((size_t)n, sizeof *origin);
    if (!v || !origin) {
        free(v);
        free(origin);
        return;
    }
    memcpy(v, p->rows.v, (size_t)p->rows.n_items * (size_t)nf * VAL_MAX);
    for (int k = 0; k < n; ++k) origin[k] = k < p->rows.n_items ? k : -1;
    if (w->item < 0) item_defaults(p->rows.sec, v, at);
    ui_nas_t x;
    win_entry(w, &x);
    char ver[4], guest[4], port[8], anon[4], cams[2][96], evs[2][48];
    snprintf(ver, sizeof ver, "%d", x.nfs_version);
    snprintf(guest, sizeof guest, "%d", x.guest);
    snprintf(port, sizeof port, "%d", x.port > 0 ? x.port : 21);
    snprintf(anon, sizeof anon, "%d", x.anonymous);
    for (int u = 0; u < 2; ++u) win_up_text(w, u, cams[u], sizeof cams[u], evs[u], sizeof evs[u]);
    const char *kv[][2] = { { "name", x.name }, { "type", x.type }, { "server", x.server }, { "share", x.share },
                            { "nfs_version", ver }, { "user", x.user }, { "password", x.password },
                            { "guest", guest }, { "options", x.options }, { "port", port },
                            { "anonymous", anon }, { "path", x.path },
                            { k_up_keys[UP_VIDEO][0], cams[UP_VIDEO] }, { k_up_keys[UP_VIDEO][1], evs[UP_VIDEO] },
                            { k_up_keys[UP_SNAP][0], cams[UP_SNAP] }, { k_up_keys[UP_SNAP][1], evs[UP_SNAP] } };
    for (size_t k = 0; k < sizeof kv / sizeof kv[0]; ++k) {
        int f = field_of(p->rows.sec, kv[k][0]);
        if (f >= 0) snprintf(v[at * nf + f], VAL_MAX, "%s", kv[k][1]);
    }
    memset(&x, 0, sizeof x);
    int rc = nas_save_list(p, n, v, origin, w->msg);
    memset(v, 0, (size_t)n * (size_t)nf * VAL_MAX);
    free(v);
    free(origin);
    if (rc < 0) return;
    p->sel = at;
    ui_popup_close();
    if (nas_load(p) == 0) nas_build(p);
}

static void nas_window(nas_page_t *p, int item)
{
    nas_win_t *w = calloc(1, sizeof *w);
    if (!w) return;
    w->p = p;
    w->item = item;
    const char *val[] = { "name",          "type",         "server",           "share",          "nfs_version",
                          "user",          "password",     "guest",            "options",        "port",
                          "anonymous",     "path",         "video_cameras",    "video_events",   "snapshot_cameras",
                          "snapshot_events" };
    enum { NV = sizeof val / sizeof val[0] };
    /* A new share: the schema's defaults (port 21; every channel's event
     * clips, every snapshot). */
    static const char *const def[NV] = { "", "", "", "", "4", "", "", "0", "", "21", "0", "",
                                         "all", "motion,alarm,ai,pos", "all", "continuous,motion,alarm,ai,pos" };
    const char *v[NV];
    for (int k = 0; k < NV; ++k) v[k] = item >= 0 ? nas_cell(p, item, val[k]) : def[k];
    if (item >= 0) snprintf(w->stored, sizeof w->stored, "%s", v[0]);
    int nfs = item >= 0 && is_nfs(v[1]), ftp = item >= 0 && is_ftp(v[1]), v3 = item >= 0 && !strcmp(v[4], "3"),
        guest = item >= 0 && !strcmp(v[7], "1");

    /* Wide enough for the five kinds of event on a line (at 100 %:
     * ui_popup_open scales it). */
    lv_obj_t *panel = ui_popup_open(NULL, 1040);
    ui_popup_modal();
    /* More channels than that, or a small screen: it scrolls, the focused
     * field kept in view. */
    lv_obj_set_style_max_height(panel, LV_PCT(96), 0);
    lv_obj_add_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(panel, LV_DIR_VER);
    ui_scrollbar(panel);
    p->win = w;
    lv_obj_set_style_pad_all(panel, VG_SPACE_XL, 0);
    lv_obj_set_style_pad_row(panel, VG_SPACE_MD, 0);
    lv_obj_set_style_border_color(panel, UI_C(ACCENT), 0);
    lv_obj_set_style_text_font(panel, VG_FONT_MD_LV, 0);     /* the fields as on the settings pages */
    lv_obj_add_event_cb(panel, win_free_cb, LV_EVENT_DELETE, w);
    ui_label(panel, item >= 0 ? _("Edit network storage") : _("Add network storage"), VG_FONT_LG_LV, UI_C(TEXT));

    lv_obj_t *sec = ui_set_section(panel, NULL);
    w->type = lv_dropdown_create(ui_set_row(sec, _("Type"), NULL));
    lv_dropdown_set_options(w->type, _("SMB\nNFS\nFTP"));
    lv_dropdown_set_selected(w->type, ftp ? 2 : nfs);
    lv_obj_set_width(w->type, LV_PCT(100));
    ui_focus_style(w->type);
    ui_popup_focus_add(w->type);
    lv_obj_add_event_cb(w->type, win_sync_cb, LV_EVENT_VALUE_CHANGED, w);
    w->name = win_text(w, ui_set_row(sec, _("Name"), NULL), v[0], 16, 0);
    lv_textarea_set_accepted_chars(w->name, "abcdefghijklmnopqrstuvwxyz0123456789-_");
    lv_textarea_set_placeholder_text(w->name, _("office"));
    w->server = win_text(w, ui_set_row(sec, _("Server"), NULL), v[2], 63, 0);
    lv_textarea_set_placeholder_text(w->server, "192.168.1.10");
    w->port = win_text(w, ui_set_row(sec, _("Port"), NULL), v[9], 5, 0);
    lv_textarea_set_accepted_chars(w->port, "0123456789");
    w->share = win_text(w, ui_set_row(sec, _("Share"), NULL), v[3], 127, 0);
    lv_textarea_set_placeholder_text(w->share, nfs ? "/export/nvr" : _("video"));
    w->path = win_text(w, ui_set_row(sec, _("Path"), NULL), v[11], 127, 0);
    lv_textarea_set_placeholder_text(w->path, _("/nvr (empty: the login's folder)"));
    w->user = win_text(w, ui_set_row(sec, _("User"), NULL), v[5], 63, 0);
    w->pass = win_text(w, ui_set_row(sec, _("Password"), NULL), v[6], 63, 1);
    w->guest = win_check(ui_set_row(sec, "", NULL), _("Guest"), guest, 0);
    lv_obj_add_event_cb(w->guest, win_sync_cb, LV_EVENT_VALUE_CHANGED, w);
    w->anon = win_check(ui_set_row(sec, "", NULL), _("Anonymous"), !strcmp(v[10], "1"), 0);
    lv_obj_add_event_cb(w->anon, win_sync_cb, LV_EVENT_VALUE_CHANGED, w);
    lv_obj_t *vb = ui_set_row(sec, _("Version"), NULL);
    w->v3 = win_check(vb, _("NFSv3"), v3, 1);
    w->v4 = win_check(vb, _("NFSv4"), !v3, 1);
    lv_obj_add_event_cb(w->v3, win_radio_cb, LV_EVENT_VALUE_CHANGED, w);
    lv_obj_add_event_cb(w->v4, win_radio_cb, LV_EVENT_VALUE_CHANGED, w);
    lv_obj_set_style_pad_column(vb, VG_SPACE_XL, 0);
    w->opts = win_text(w, ui_set_row(sec, _("Mount options"), NULL), v[8], 127, 0);
    lv_textarea_set_placeholder_text(w->opts, _("optional"));
    /* What is uploaded: Video and Snapshots, each the Schedule's channel
     * picker (every channel, All after them) and kinds of event. */
    int chans[UI_MAX_CHANNELS];
    w->up_n = ui_set_channels(chans, UI_MAX_CHANNELS, NULL);
    static const ui_str_t ev_text[EVK] = { S_EV_CONTINUOUS, S_EV_MOTION, S_EV_ALARM, S_EV_AI, S_EV_POS };
    static const char *const up_label[2] = { N_("Upload video"), N_("Upload snapshots") };
    for (int u = 0; u < 2; ++u) {
        uint64_t cams = cams_bits(v[12 + 2 * u]);
        uint64_t on = 0;
        for (int c = 0; c < w->up_n; ++c)
            if (cams >> c & 1) on |= 1ull << c;
        w->up_cams[u] = ui_set_chan_multi(ui_popup_group(), ui_set_row(sec, _(up_label[u]), NULL), on, TR(S_ALL));
        w->up_rows[u][0] = row_of(w->up_cams[u]);
        lv_obj_t *eb = ui_set_row(sec, "", NULL);
        w->up_rows[u][1] = lv_obj_get_parent(lv_obj_get_parent(eb));
        lv_obj_set_style_border_width(w->up_rows[u][1], 0, 0);    /* one block with its channels */
        lv_obj_set_style_pad_top(w->up_rows[u][1], 0, 0);
        lv_obj_set_style_pad_column(eb, VG_SPACE_SM, 0);
        unsigned ev = events_bits(v[13 + 2 * u]);
        for (int k = 0; k < EVK; ++k) {
            lv_obj_t *one = ui_set_hbox(eb);
            lv_obj_set_style_pad_column(one, VG_SPACE_XS, 0);
            lv_obj_set_flex_align(one, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
            w->up_ev[u][k] = win_check(one, "", ev >> k & 1, 0);
            legend(one, slot_color(k_ev_letters[k]), TR(ev_text[k]));
            lv_obj_t *name = lv_obj_get_child(one, -1);
            lv_obj_add_flag(name, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(name, ev_name_cb, LV_EVENT_CLICKED, w->up_ev[u][k]);
        }
    }

    w->support = ui_set_note(panel, "", UI_C(WARN));
    w->msg = ui_set_note(panel, "", UI_C(TEXT2));

    lv_obj_t *row = lv_obj_create(panel);
    ui_plain(row);
    ui_ring_room(row);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(row, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, VG_SPACE_MD, 0);
    lv_obj_t *test = ui_btn(row, LV_SYMBOL_UPLOAD, TR(S_TEST));
    lv_obj_add_event_cb(test, win_test_cb, LV_EVENT_CLICKED, w);
    lv_obj_t *gap = lv_obj_create(row);
    ui_plain(gap);
    lv_obj_set_size(gap, 0, 1);
    lv_obj_set_flex_grow(gap, 1);
    ui_inert(gap);
    lv_obj_t *no = ui_btn(row, LV_SYMBOL_CLOSE, TR(S_CANCEL));
    lv_obj_add_event_cb(no, win_cancel_cb, LV_EVENT_CLICKED, w);
    w->ok = ui_btn(row, LV_SYMBOL_OK, _("OK"));
    ui_btn_accent(w->ok);
    lv_obj_add_event_cb(w->ok, win_ok_cb, LV_EVENT_CLICKED, w);
    ui_popup_focus(row, w->ok, LV_GRIDNAV_CTRL_ROLLOVER);
    ui_popup_focus_obj(item >= 0 ? w->server : w->type);

    /* The on-screen keyboard over the window, gone with it. */
    w->osk = ui_osk_create(lv_obj_get_parent(panel));
    if (w->osk) {
        lv_obj_add_event_cb(w->osk, win_osk_done_cb, LV_EVENT_READY, NULL);
        lv_obj_add_event_cb(w->osk, win_osk_done_cb, LV_EVENT_CANCEL, NULL);
    }
    win_sync(w);
    ui_popup_place(NULL);
}

static void nas_add_cb(lv_event_t *e)
{
    nas_page_t *p = lv_event_get_user_data(e);
    if (p->rows.n_items >= UI_NAS_MAX) {
        ui_toast(UI_TOAST_WARN, _("At most %d network storages"), UI_NAS_MAX);
        return;
    }
    nas_window(p, -1);
}

static void nas_edit_cb(lv_event_t *e)
{
    nas_page_t *p = lv_event_get_user_data(e);
    if (p->sel >= 0) nas_window(p, p->sel);
}

static void nas_remove_yes(void *user)
{
    nas_page_t *p = user;
    if (p->sel < 0 || p->sel >= p->rows.n_items) return;
    int nf = p->rows.n_fields, n = p->rows.n_items - 1;
    char (*v)[VAL_MAX] = calloc((size_t)(n ? n : 1) * (size_t)nf, VAL_MAX);
    int *origin = calloc((size_t)(n ? n : 1), sizeof *origin);
    if (v && origin) {
        for (int k = 0, j = 0; k < p->rows.n_items; ++k) {
            if (k == p->sel) continue;
            memcpy(v[j * nf], p->rows.v[k * nf], (size_t)nf * VAL_MAX);
            origin[j++] = k;
        }
        if (nas_save_list(p, n, v, origin, NULL) == 0 && nas_load(p) == 0) nas_build(p);
    }
    free(v);
    free(origin);
}

static void nas_remove_cb(lv_event_t *e)
{
    nas_page_t *p = lv_event_get_user_data(e);
    if (p->sel < 0) return;
    char q[160];
    snprintf(q, sizeof q, _("Remove %s? %s; its files stay."), nas_cell(p, p->sel, "name"),
             is_ftp(nas_cell(p, p->sel, "type")) ? _("Nothing more is uploaded to it") : _("It is unmounted"));
    ui_confirm(q, TR(S_REMOVE), nas_remove_yes, p);
}

static void *nas_open(ui_set_t *s, lv_obj_t *pane)
{
    nas_page_t *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->s = s;
    p->sel = 0;
    if (nas_load(p) < 0) {
        free(p);
        ui_set_note(pane, _("This build has no network storage settings."), UI_C(WARN));
        return NULL;
    }
    p->table = ui_set_section(pane, NULL);
    lv_obj_set_style_pad_row(p->table, 0, 0);
    lv_obj_t *bar = ui_set_hbox(pane);
    lv_obj_t *add = ui_set_button(s, bar, LV_SYMBOL_PLUS, TR(S_ADD));
    p->edit = ui_set_button(s, bar, LV_SYMBOL_EDIT, TR(S_EDIT));
    p->remove = ui_set_button(s, bar, LV_SYMBOL_TRASH, TR(S_REMOVE));
    lv_obj_add_event_cb(add, nas_add_cb, LV_EVENT_CLICKED, p);
    lv_obj_add_event_cb(p->edit, nas_edit_cb, LV_EVENT_CLICKED, p);
    lv_obj_add_event_cb(p->remove, nas_remove_cb, LV_EVENT_CLICKED, p);
    nas_build(p);
    p->timer = lv_timer_create(nas_tick, REFRESH_MS, p);
    return p;
}

static void nas_close(void *st)
{
    nas_page_t *p = st;
    if (!p) return;
    if (p->win) ui_popup_close();
    lv_timer_delete(p->timer);
    rows_free(&p->rows);
    free(p);
}

/* ---- the screen ------------------------------------------------------------------------ */

static ui_set_item_t g_items[9];

void ui_storage_open(int first)
{
    const ui_set_item_t items[] = {
        { N_("Basic"), &ui_icon_nav_basic, basic_open, basic_dirty, basic_save, basic_cancel, basic_close },
        { N_("Schedule"), &ui_icon_nav_schedule, sched_open, sched_dirty, sched_save, sched_cancel, free_st },
        { N_("Record Mode"), &ui_icon_nav_rec_mode, rmode_open, rmode_dirty, rmode_save, rmode_cancel, free_st },
        { N_("Disk Manager"), &ui_icon_nav_disks, disks_open, NULL, NULL, NULL, disks_close },
        { N_("RAID"), &ui_icon_nav_raid, ui_raid_open, NULL, NULL, NULL, ui_raid_close },
        { N_("Disk Groups"), &ui_icon_nav_disk_groups, groups_open, groups_dirty, groups_save, groups_cancel,
          groups_close },
        { N_("Disk Quota"), &ui_icon_nav_quota, quota_open, quota_dirty, quota_save, quota_cancel, quota_close },
        { N_("Disk Maintenance"), &ui_icon_nav_maint, ui_maint_open, NULL, NULL, NULL, ui_maint_close },
        { N_("Network Storage"), &ui_icon_nav_nas, nas_open, NULL, NULL, NULL, nas_close },
    };
    memcpy(g_items, items, sizeof items);
    ui_settings_open(TR(S_STORAGE), g_items, 9, first);
}
