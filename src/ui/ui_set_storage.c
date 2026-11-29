/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_set_storage.c — Storage: Basic, Schedule, Disk Manager, Disk
 * Maintenance (ui_set_maint.c), Disk Quota, Network Storage
 * (docs/management.md).
 *
 *   Basic            record.on_full, the segment length in minutes (the
 *                    file keeps seconds), the recording directory with the
 *                    mounted disks as shortcuts, allow_rootfs
 *   Schedule         a week per camera, half hours, painted on one grid
 *                    object (drawn, not 336 widgets: the LVGL heap is 1 MiB);
 *                    record.pre_s and post_s, the motion hours' seconds
 *                    before and after an event
 *   Disk Manager     the disks and partitions, Format (the name typed to
 *                    confirm), Mount, Unmount, a surface scan under way;
 *                    what is recorded onto (record_targets: Record, Read
 *                    only, Remove), each with its role, group, state,
 *                    health, use and oldest video; refreshed every 2 s
 *   Disk Groups      which cameras record onto which disks and shares
 *   Disk Quota       per camera: the most gigabytes and days of its main
 *                    stream, whether its sub-stream is recorded too
 *                    (cameras[].record_sub) and that one's gigabytes and
 *                    days; the sub-streams' share of a full pool
 *                    (record.sub_share)
 *   Network Storage  what the kernel can mount, the nas form, Test, and
 *                    "Record here"
 *
 * Settings go through model->save like every form: validated, saved
 * atomically, applied by the main loop. Disk work is a job of the
 * management layer, followed on a timer. */
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "icons.h"
#include "ui_i18n.h"
#include "ui_settings.h"
#include "ui_theme.h"
#include "ui_week.h"

#define VAL_MAX   512
#define FIELDS    16
#define CAMS      16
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
        ui_toast(UI_TOAST_WARN, "%s", errs->n ? errs->e[0].msg : "Saved, but may not survive a power cut");
        return 0;
    case UI_SAVE_STALE:
        ui_toast(UI_TOAST_WARN, "Not saved: the settings were changed elsewhere meanwhile. Showing them now.");
        return -1;
    default:
        ui_toast(UI_TOAST_BAD, "Not saved: %s", errs->n ? errs->e[0].msg : "error");
        return -1;
    }
}

/* The channels that have a camera, 1-based, with their names. */
static int cameras(int *ch, char names[][32], int max)
{
    rows_t r;
    if (rows_load(&r, "cameras") < 0) return 0;
    int n = 0;
    for (int i = 0; i < r.n_items && n < max; ++i) {
        const char *url = cell(&r, i, "url"), *name = cell(&r, i, "name");
        if (!url || !url[0]) continue;
        ch[n] = i + 1;
        if (name && name[0]) snprintf(names[n], 32, "%s", name);
        else snprintf(names[n], 32, "CAM %d", i + 1);
        ++n;
    }
    rows_free(&r);
    return n;
}

/* ---- Basic ------------------------------------------------------------------------ */

typedef struct {
    ui_set_t *s;
    rows_t    rec;
    unsigned  gen;
    int       seg_s, seg_min0, onfull0, rootfs0;
    char      path0[VAL_MAX];
    lv_obj_t *onfull, *seg, *path, *rootfs, *state, *pool;
    lv_timer_t *timer;
} basic_t;

static void rec_state_text(lv_obj_t *l);

/* The pool (docs/recording.md): size, chunks, oldest video, a rebuild. */
static void pool_text(basic_t *b)
{
    char text[1536] = "";
    int n = MG() && MG()->rec_pool ? MG()->rec_pool(text, sizeof text) : 0;
    if (n) lv_label_set_text(b->pool, text);
    if (n) lv_obj_remove_flag(b->pool, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(b->pool, LV_OBJ_FLAG_HIDDEN);
}

static void basic_tick(lv_timer_t *t)
{
    basic_t *b = lv_timer_get_user_data(t);
    rec_state_text(b->state);
    pool_text(b);
}

static void rec_state_text(lv_obj_t *l)
{
    const char *states[UI_MAX_CHANNELS];
    int counts[UI_MAX_CHANNELS], n = 0;
    for (int ch = 0; ch < ui_model()->channels && ch < UI_MAX_CHANNELS; ++ch) {
        const ui_chan_t *st = ui_channel(ch);
        if (!st->configured || !st->rec_state[0]) continue;
        int k = 0;
        while (k < n && strcmp(states[k], st->rec_state)) ++k;
        if (k == n) {
            states[n] = st->rec_state;
            counts[n++] = 0;
        }
        ++counts[k];
    }
    char text[256] = "";
    for (int k = 0; k < n; ++k) {
        size_t len = strlen(text);
        snprintf(text + len, sizeof text - len, "%s%c%s: %d camera%s.", k ? "  " : "",
                 toupper((unsigned char)states[k][0]), states[k] + 1, counts[k], counts[k] == 1 ? "" : "s");
    }
    lv_label_set_text_fmt(l, LV_SYMBOL_DRIVE "  %s", n ? text : "Not recording: no directory set.");
}

static void path_pick_cb(lv_event_t *e)
{
    basic_t *b = lv_event_get_user_data(e);
    lv_obj_t *btn = lv_event_get_target(e);
    lv_textarea_set_text(b->path, lv_label_get_text(ui_btn_label(btn)));
}

static void basic_fill(basic_t *b)
{
    lv_dropdown_set_selected(b->onfull, (uint32_t)b->onfull0);
    char m[16];
    snprintf(m, sizeof m, "%d", b->seg_min0);
    lv_textarea_set_text(b->seg, m);
    lv_textarea_set_text(b->path, b->path0);
    lv_obj_remove_state(b->path, LV_STATE_USER_1);
    if (b->rootfs0) lv_obj_add_state(b->rootfs, LV_STATE_CHECKED);
    else lv_obj_remove_state(b->rootfs, LV_STATE_CHECKED);
}

static int basic_load(basic_t *b)
{
    rows_free(&b->rec);
    b->gen = generation();
    if (rows_load(&b->rec, "record") < 0) return -1;
    const char *of = cell(&b->rec, 0, "on_full"), *seg = cell(&b->rec, 0, "segment");
    const char *path = cell(&b->rec, 0, "path"), *rf = cell(&b->rec, 0, "allow_rootfs");
    b->onfull0 = of && !strcmp(of, "stop");
    b->seg_s = seg ? atoi(seg) : 60;
    b->seg_min0 = (b->seg_s + 30) / 60;
    if (b->seg_min0 < 1) b->seg_min0 = 1;
    if (b->seg_min0 > 60) b->seg_min0 = 60;
    snprintf(b->path0, sizeof b->path0, "%s", path ? path : "");
    b->rootfs0 = rf && !strcmp(rf, "1");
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
        ui_set_note(pane, "This build has no recording settings.", UI_C(WARN));
        return NULL;
    }
    b->state = ui_label(pane, "", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_width(b->state, LV_PCT(100));
    lv_label_set_long_mode(b->state, LV_LABEL_LONG_WRAP);
    rec_state_text(b->state);
    b->pool = ui_label(pane, "", VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_set_width(b->pool, LV_PCT(100));
    lv_label_set_long_mode(b->pool, LV_LABEL_LONG_WRAP);
    pool_text(b);
    b->timer = lv_timer_create(basic_tick, REFRESH_MS, b);

    lv_obj_t *sec = ui_set_section(pane, NULL);
    b->onfull = ui_set_dropdown(s, ui_set_row(sec, "When the disk is full",
                                              "Overwrite: the oldest recordings, whichever camera made them, "
                                              "make room. Stop: nothing is deleted; recording stops with the "
                                              "event \"REC disk full\" until there is room again."),
                                "Overwrite\nStop", 0, 240);
    char help[160] = "Local inputs only (cameras go into the pool): a new file starts at the first keyframe "
                     "after this long.";
    if (b->seg_s % 60)
        snprintf(help, sizeof help, "Local inputs only (cameras go into the pool): a new file starts at the first "
                                    "keyframe after this long. Stored: %d s.",
                 b->seg_s);
    b->seg = ui_set_number(s, ui_set_row(sec, "Segment length (min)", help), b->seg_min0, 1, 60);

    lv_obj_t *pbox = ui_set_row(sec, "Recording directory",
                                "Recording goes only onto a disk: with none mounted where the path leads, it "
                                "waits. Empty: no recording.");
    b->path = ui_set_text(s, pbox, b->path0, 191, 0);
    /* The mounted disks and the network storage as shortcuts. */
    ui_disk_t *d = calloc(DISKS, sizeof *d);
    int nd = d && MG() && MG()->disks ? MG()->disks(d, DISKS) : 0;
    for (int i = 0; i < nd; ++i) {
        if (!d[i].mnt[0] || d[i].system || d[i].ro) continue;
        char p[160];
        snprintf(p, sizeof p, "%.120s/rec", d[i].mnt);
        lv_obj_t *bt = ui_set_button(s, pbox, NULL, p);
        lv_obj_add_event_cb(bt, path_pick_cb, LV_EVENT_CLICKED, b);
    }
    free(d);
    if (MG() && MG()->nas_mounted && MG()->nas_mounted()) {
        lv_obj_t *bt = ui_set_button(s, pbox, NULL, "/mnt/nas/rec");
        lv_obj_add_event_cb(bt, path_pick_cb, LV_EVENT_CLICKED, b);
    }
    b->rootfs = ui_set_switch(s, ui_set_row(sec, "Record onto the root filesystem",
                                            "Off: never onto the root filesystem (on a board, its flash). On "
                                            "only where the root filesystem is itself a disk."),
                              0);
    basic_fill(b);
    return b;
}

static int basic_dirty(void *st)
{
    basic_t *b = st;
    if (!b) return 0;
    return (int)lv_dropdown_get_selected(b->onfull) != b->onfull0 || ui_set_number_get(b->seg) != b->seg_min0 ||
           strcmp(lv_textarea_get_text(b->path), b->path0) ||
           lv_obj_has_state(b->rootfs, LV_STATE_CHECKED) != b->rootfs0;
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
    /* Minutes only when changed: a stored 90 s is not rounded by a save
     * of something else. */
    int min = ui_set_number_get(b->seg);
    if ((f = field_of(b->rec.sec, "segment")) >= 0 && min != b->seg_min0) snprintf(v[f], VAL_MAX, "%d", min * 60);
    if ((f = field_of(b->rec.sec, "path")) >= 0) snprintf(v[f], VAL_MAX, "%s", lv_textarea_get_text(b->path));
    if ((f = field_of(b->rec.sec, "allow_rootfs")) >= 0)
        snprintf(v[f], VAL_MAX, "%d", lv_obj_has_state(b->rootfs, LV_STATE_CHECKED) ? 1 : 0);
    ui_errors_t errs;
    int rc = save_rows(b->rec.sec, 1, v, b->gen, &errs);
    free(v);
    if (rc < 0) {
        int pf = field_of(b->rec.sec, "path");
        for (int i = 0; i < errs.n; ++i)
            if (errs.e[i].field == pf) lv_obj_add_state(b->path, LV_STATE_USER_1);
        if (errs.n) return -1;
    }
    /* Saved, or stale: what is stored now. */
    basic_load(b);
    basic_fill(b);
    rec_state_text(b->state);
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
    if (b->timer) lv_timer_delete(b->timer);
    rows_free(&b->rec);
    free(b);
}

/* ---- Schedule ---------------------------------------------------------------------- */

#define SLOTS   UI_WEEK_SLOTS

static const char *const k_days[7] = { "mon", "tue", "wed", "thu", "fri", "sat", "sun" };
#define k_day_names ui_week_day_names

typedef struct {
    ui_set_t  *s;
    int        sec;
    unsigned   gen;
    int        n, cur;
    int        ch[CAMS];
    char       names[CAMS][32];
    char       week[CAMS][7][SLOTS + 1];
    char       stored[CAMS][7][SLOTS + 1];
    ui_week_t *grid;
    lv_obj_t  *cam, *brush_btn[3];
    lv_obj_t  *pre, *post;          /* record.pre_s, post_s; NULL without them */
    int        pre0, post0;
} sched_t;

static const char k_brushes[3] = { 'C', 'M', '-' };

static lv_color_t slot_color(char c)
{
    return c == 'C' ? UI_C(OK) : c == 'M' ? UI_C(WARN) : UI_C(PANEL2);
}

static void brush_set(sched_t *sc, int i)
{
    sc->grid->brush = k_brushes[i];
    for (int k = 0; k < 3; ++k) {
        if (k == i) lv_obj_add_state(sc->brush_btn[k], LV_STATE_CHECKED);
        else lv_obj_remove_state(sc->brush_btn[k], LV_STATE_CHECKED);
    }
}

static void brush_cb(lv_event_t *e)
{
    sched_t *sc = lv_event_get_user_data(e);
    lv_obj_t *b = lv_event_get_target(e);
    for (int i = 0; i < 3; ++i)
        if (sc->brush_btn[i] == b) brush_set(sc, i);
}

static void cam_cb(lv_event_t *e)
{
    sched_t *sc = lv_event_get_user_data(e);
    sc->cur = (int)lv_dropdown_get_selected(sc->cam);
    ui_week_show(sc->grid, sc->week[sc->cur]);
}

enum { ACT_COPY_DAY, ACT_COPY_CAMS, ACT_ALWAYS, ACT_NEVER };

static void act_cb(lv_event_t *e)
{
    sched_t *sc = lv_event_get_user_data(e);
    int act = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    char(*w)[SLOTS + 1] = sc->week[sc->cur];
    switch (act) {
    case ACT_COPY_DAY:
        for (int d = 0; d < 7; ++d)
            if (d != sc->grid->cy) memcpy(w[d], w[sc->grid->cy], SLOTS + 1);
        ui_toast(UI_TOAST_OK, "%s copied to every day", k_day_names[sc->grid->cy]);
        break;
    case ACT_COPY_CAMS:
        for (int c = 0; c < sc->n; ++c)
            if (c != sc->cur) memcpy(sc->week[c], w, sizeof sc->week[c]);
        ui_toast(UI_TOAST_OK, "This week copied to every camera");
        break;
    case ACT_ALWAYS:
    case ACT_NEVER:
        for (int d = 0; d < 7; ++d) {
            memset(w[d], act == ACT_ALWAYS ? 'C' : '-', SLOTS);
            w[d][SLOTS] = 0;
        }
        break;
    }
    lv_obj_invalidate(sc->grid->obj);
}

static lv_obj_t *act_btn(sched_t *sc, lv_obj_t *row, const char *sym, const char *text, int act)
{
    lv_obj_t *b = ui_set_button(sc->s, row, sym, text);
    lv_obj_set_user_data(b, (void *)(intptr_t)act);
    lv_obj_add_event_cb(b, act_cb, LV_EVENT_CLICKED, sc);
    return b;
}

static void sched_load(sched_t *sc)
{
    sc->gen = generation();
    rows_t r;
    for (int c = 0; c < sc->n; ++c)
        for (int d = 0; d < 7; ++d) {
            memset(sc->week[c][d], 'C', SLOTS);
            sc->week[c][d][SLOTS] = 0;
        }
    if (rows_load(&r, "schedule") == 0) {
        for (int i = 0; i < r.n_items; ++i) {
            const char *cs = cell(&r, i, "camera");
            int ch = cs ? atoi(cs) : 0;
            for (int c = 0; c < sc->n; ++c) {
                if (sc->ch[c] != ch) continue;
                for (int d = 0; d < 7; ++d) {
                    const char *v = cell(&r, i, k_days[d]);
                    if (v && strlen(v) == SLOTS) memcpy(sc->week[c][d], v, SLOTS + 1);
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
}

static void legend(lv_obj_t *row, lv_color_t c, const char *text)
{
    lv_obj_t *sw = lv_obj_create(row);
    ui_plain(sw);
    lv_obj_set_size(sw, UI_PX(16), UI_PX(16));
    lv_obj_set_style_bg_color(sw, c, 0);
    lv_obj_set_style_bg_opa(sw, LV_OPA_COVER, 0);
    ui_label(row, text, VG_FONT_SM_LV, UI_C(TEXT2));
}

static void *sched_open(ui_set_t *s, lv_obj_t *pane)
{
    sched_t *sc = calloc(1, sizeof *sc);
    if (!sc) return NULL;
    sc->s = s;
    sc->sec = ui_set_section_index("schedule");
    sc->n = cameras(sc->ch, sc->names, CAMS);
    if (sc->sec < 0 || !sc->n) {
        ui_set_hide_actions(s);
        ui_set_note(pane, sc->sec < 0 ? "This build has no recording schedule."
                                      : "No cameras yet: a schedule is per camera.", UI_C(TEXT2));
        free(sc);
        return NULL;
    }
    sched_load(sc);

    lv_obj_t *top = ui_set_hbox(pane);
    ui_label(top, "Camera", VG_FONT_MD_LV, UI_C(TEXT));
    char opts[CAMS * 40] = "";
    for (int c = 0; c < sc->n; ++c) {
        size_t l = strlen(opts);
        snprintf(opts + l, sizeof opts - l, "%s%s", c ? "\n" : "", sc->names[c]);
    }
    sc->cam = ui_set_dropdown(s, top, opts, 0, 260);
    lv_obj_add_event_cb(sc->cam, cam_cb, LV_EVENT_VALUE_CHANGED, sc);
    lv_obj_t *sp = ui_label(top, "", VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_set_width(sp, VG_SPACE_XL);
    static const char *const brush_names[3] = { "Continuous", "Motion only", "Off" };
    for (int i = 0; i < 3; ++i) {
        sc->brush_btn[i] = ui_set_button(s, top, NULL, brush_names[i]);
        lv_obj_add_event_cb(sc->brush_btn[i], brush_cb, LV_EVENT_CLICKED, sc);
    }

    lv_obj_t *panel = ui_set_section(pane, NULL);
    sc->grid = ui_week_create(panel, ui_set_group(s), sc->week[0], slot_color);
    if (!sc->grid) {
        free(sc);
        return NULL;
    }
    brush_set(sc, 0);
    lv_obj_t *leg = ui_set_hbox(panel);
    lv_obj_set_style_pad_column(leg, VG_SPACE_SM, 0);
    legend(leg, UI_C(OK), "Continuous   ");
    legend(leg, UI_C(WARN), "Motion only   ");
    legend(leg, UI_C(PANEL2), "Off");

    lv_obj_t *acts = ui_set_hbox(pane);
    act_btn(sc, acts, LV_SYMBOL_COPY, "Copy the day to all days", ACT_COPY_DAY);
    act_btn(sc, acts, LV_SYMBOL_COPY, "Copy to all cameras", ACT_COPY_CAMS);
    act_btn(sc, acts, NULL, "Always", ACT_ALWAYS);
    act_btn(sc, acts, NULL, "Never", ACT_NEVER);
    ui_set_note(pane, "Click or drag over the half hours to paint them with the chosen kind; with a "
                      "keyboard, the arrows move over the grid and Space paints. \"Copy the day\" copies the "
                      "day last painted.", UI_C(TEXT2));
    ui_set_note(pane, "Motion only records while the camera reports a detection (motion, a person, a vehicle, a "
                      "line crossed, ...) or an alarm whose rule records (Alarm), with the seconds before and "
                      "after set here; events closer than both together are one recording.", UI_C(TEXT2));
    rows_t r;
    if (rows_load(&r, "record") == 0) {
        int has = field_of(r.sec, "pre_s") >= 0 && field_of(r.sec, "post_s") >= 0;
        rows_free(&r);
        if (has) {
            lv_obj_t *sec = ui_set_section(pane, NULL);
            sc->pre = ui_set_number(s, ui_set_row(sec, "Before an event (s)",
                                                  "Motion only: the recording starts this long before the "
                                                  "detection, from the last seconds kept in memory (whole GOPs: "
                                                  "up to one more)."),
                                    sc->pre0, 0, 30);
            sc->post = ui_set_number(s, ui_set_row(sec, "After it ends (s)",
                                                   "Motion only: the recording goes on this long after the last "
                                                   "detection ends (an alarm keeps its own record time, the longer "
                                                   "counts)."),
                                     sc->post0, 0, 3600);
        }
    }
    return sc;
}

static int numbers_dirty(const sched_t *sc)
{
    return (sc->pre && ui_set_number_get(sc->pre) != sc->pre0) ||
           (sc->post && ui_set_number_get(sc->post) != sc->post0);
}

static int sched_dirty(void *st)
{
    sched_t *sc = st;
    return sc && (memcmp(sc->week, sc->stored, sizeof sc->week) != 0 || numbers_dirty(sc));
}

/* record.pre_s and post_s into the record section as it is now (the
 * schedule's save before has changed the generation). */
static int numbers_save(sched_t *sc)
{
    rows_t r;
    if (!numbers_dirty(sc)) return 0;
    unsigned gen = generation();
    if (rows_load(&r, "record") < 0) return -1;
    int f;
    if (sc->pre && (f = field_of(r.sec, "pre_s")) >= 0) snprintf(r.v[f], VAL_MAX, "%d", ui_set_number_get(sc->pre));
    if (sc->post && (f = field_of(r.sec, "post_s")) >= 0)
        snprintf(r.v[f], VAL_MAX, "%d", ui_set_number_get(sc->post));
    ui_errors_t errs;
    int rc = save_rows(r.sec, 1, r.v, gen, &errs);
    rows_free(&r);
    return rc;
}

static int all_on(char w[7][SLOTS + 1])
{
    for (int d = 0; d < 7; ++d)
        if (strspn(w[d], "C") != SLOTS) return 0;
    return 1;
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
        int ch = cs ? atoi(cs) : 0, shown = 0;
        for (int c = 0; c < sc->n; ++c) shown |= sc->ch[c] == ch;
        if (shown) continue;
        memcpy(v[n * nf], r.v[i * nf], (size_t)nf * VAL_MAX);
        ++n;
    }
    for (int c = 0; c < sc->n && n < max; ++c) {
        if (all_on(sc->week[c])) continue;          /* no entry: always on */
        for (int f = 0; f < nf; ++f) {
            const char *key = ui_model()->sections[sc->sec].fields[f].key;
            if (!strcmp(key, "camera")) snprintf(v[n * nf + f], VAL_MAX, "%d", sc->ch[c]);
            for (int d = 0; d < 7; ++d)
                if (!strcmp(key, k_days[d])) snprintf(v[n * nf + f], VAL_MAX, "%s", sc->week[c][d]);
        }
        ++n;
    }
    rows_free(&r);
    ui_errors_t errs;
    memset(&errs, 0, sizeof errs);
    int rc = memcmp(sc->week, sc->stored, sizeof sc->week) ? save_rows(sc->sec, n, v, sc->gen, &errs) : 0;
    free(v);
    if (rc == 0) rc = numbers_save(sc);
    if (rc == 0 || !errs.n) {
        int cur = sc->cur;
        sched_load(sc);
        sc->cur = cur;
        sched_numbers(sc);
        lv_obj_invalidate(sc->grid->obj);
    }
    return rc;
}

static void sched_cancel(void *st)
{
    sched_t *sc = st;
    if (!sc) return;
    memcpy(sc->week, sc->stored, sizeof sc->week);
    sched_numbers(sc);
    lv_obj_invalidate(sc->grid->obj);
}

static void free_st(void *st) { free(st); }

/* ---- Disk Manager ------------------------------------------------------------------- */

#define TARGETS 8

/* A row of the recording section: a target, or a disk or share that
 * could be one. */
typedef struct {
    int  target;                    /* index in dk->t, or -1: a candidate */
    char name[32];                  /* the candidate's: a device or "nas" */
    char ident[80];                 /* its record_targets entry: "uuid:...", or a path */
} rec_row_t;

typedef struct {
    ui_set_t   *s;
    ui_disk_t   d[DISKS];
    int         n;
    ui_rec_target_t t[TARGETS];
    int         nt;
    rec_row_t   rr[TARGETS + DISKS + 1];
    int         nrr;
    lv_obj_t   *rec;
    lv_obj_t   *table, *job, *scan;
    lv_obj_t   *fmt, *fmt_title, *fmt_fs, *fmt_name, *fmt_go;
    char        target[32], scan_disk[32];
    lv_timer_t *timer, *later;
} disks_t;

static void disks_build(disks_t *dk);
static void rec_build(disks_t *dk);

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

static void refresh(disks_t *dk, int force)
{
    ui_disk_t now[DISKS];
    memset(now, 0, sizeof now);
    int n = MG() && MG()->disks ? MG()->disks(now, DISKS) : 0;
    /* A surface scan under way: a line above the table, and its disk's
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
    int dchg = force || n != dk->n || memcmp(now, dk->d, sizeof now[0] * (size_t)n);
    int tchg = dchg || nt != dk->nt || memcmp(tn, dk->t, sizeof tn[0] * (size_t)nt);
    if (dchg) {
        memcpy(dk->d, now, sizeof now);
        dk->n = n;
        disks_build(dk);
    }
    if (tchg) {
        memcpy(dk->t, tn, sizeof tn);
        dk->nt = nt;
        rec_build(dk);
    }
}

static void disks_tick(lv_timer_t *t) { refresh(lv_timer_get_user_data(t), 0); }

static void disk_job_done(void *user, int ok, const char *msg)
{
    disks_t *dk = user;
    ui_toast(ok ? UI_TOAST_OK : UI_TOAST_BAD, "%s", msg && *msg ? msg : ok ? "Done" : "Failed");
    refresh(dk, 1);
}

static void fmt_hide(disks_t *dk)
{
    lv_obj_add_flag(dk->fmt, LV_OBJ_FLAG_HIDDEN);
    dk->target[0] = 0;
}

static void fmt_check(disks_t *dk)
{
    if (!strcmp(lv_textarea_get_text(dk->fmt_name), dk->target)) lv_obj_remove_state(dk->fmt_go, LV_STATE_DISABLED);
    else lv_obj_add_state(dk->fmt_go, LV_STATE_DISABLED);
}

static void fmt_name_cb(lv_event_t *e) { fmt_check(lv_event_get_user_data(e)); }

static void fmt_cancel_cb(lv_event_t *e) { fmt_hide(lv_event_get_user_data(e)); }

static void fmt_go_cb(lv_event_t *e)
{
    disks_t *dk = lv_event_get_user_data(e);
    char fs[16], err[200] = "";
    lv_dropdown_get_selected_str(dk->fmt_fs, fs, sizeof fs);
    int rc = MG()->disk_format(dk->target, fs, lv_textarea_get_text(dk->fmt_name), err, sizeof err);
    if (rc <= 0) {
        ui_toast(UI_TOAST_BAD, "Not formatted: %s", rc == UI_MGMT_EUNMANAGED ? "vigild does not manage this system"
                                                                           : err);
        return;
    }
    char t[64];
    snprintf(t, sizeof t, "%s", dk->target);
    fmt_hide(dk);
    lv_label_set_text_fmt(dk->job, LV_SYMBOL_REFRESH "  Formatting %s...", t);
    ui_set_follow_job(dk->s, rc, dk->job, disk_job_done, dk);
}

static void fmt_show(disks_t *dk, const char *name)
{
    snprintf(dk->target, sizeof dk->target, "%s", name);
    lv_label_set_text_fmt(dk->fmt_title, LV_SYMBOL_WARNING "  Format %s", name);
    lv_textarea_set_text(dk->fmt_name, "");
    lv_textarea_set_placeholder_text(dk->fmt_name, name);
    fmt_check(dk);
    lv_obj_remove_flag(dk->fmt, LV_OBJ_FLAG_HIDDEN);
    lv_obj_scroll_to_view_recursive(dk->fmt, LV_ANIM_OFF);
    lv_group_focus_obj(dk->fmt_fs);
}

enum { DA_FORMAT, DA_MOUNT, DA_UNMOUNT };

static void disk_act_cb(lv_event_t *e)
{
    disks_t *dk = lv_event_get_user_data(e);
    lv_obj_t *b = lv_event_get_target(e);
    intptr_t code = (intptr_t)lv_obj_get_user_data(b);
    int i = (int)(code / 4), act = (int)(code % 4);
    if (i < 0 || i >= dk->n) return;
    const char *name = dk->d[i].name;
    if (act == DA_FORMAT) {
        fmt_show(dk, name);
        return;
    }
    char err[200] = "";
    int rc = act == DA_MOUNT ? MG()->disk_mount(name, err, sizeof err) : MG()->disk_unmount(name, err, sizeof err);
    if (rc <= 0) {
        ui_toast(UI_TOAST_BAD, "%s", rc == UI_MGMT_EUNMANAGED ? "vigild does not manage this system" : err);
        return;
    }
    lv_label_set_text_fmt(dk->job, LV_SYMBOL_REFRESH "  %s %s...", act == DA_MOUNT ? "Mounting" : "Unmounting",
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

#define DISK_COLS 660                   /* the disk table's columns at 100 % */

static lv_obj_t *col(lv_obj_t *row, const char *text, int w, lv_color_t c)
{
    lv_obj_t *l = ui_label(row, text, VG_FONT_SM_LV, c);
    lv_obj_set_width(l, w);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    return l;
}

static lv_obj_t *trow(lv_obj_t *table)
{
    lv_obj_t *r = lv_obj_create(table);
    ui_plain(r);
    ui_ring_room(r);
    lv_obj_set_size(r, LV_PCT(100), UI_PX(40));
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

static lv_color_t state_color(const char *st)
{
    if (!strcmp(st, "recording") || !strcmp(st, "mounted")) return UI_C(OK);
    if (!strcmp(st, "error") || !strcmp(st, "read-only")) return UI_C(BAD);
    if (!strcmp(st, "system")) return UI_C(TEXT2);
    return UI_C(WARN);
}

static void disks_build(disks_t *dk)
{
    /* The focused button, to give the focus back to its successor. */
    lv_obj_t *foc = lv_group_get_focused(ui_set_group(dk->s));
    intptr_t foc_code = -1;
    if (foc && lv_obj_get_parent(foc) && lv_obj_get_parent(lv_obj_get_parent(foc)) == dk->table)
        foc_code = (intptr_t)lv_obj_get_user_data(foc);
    lv_obj_clean(dk->table);
    lv_obj_t *h = trow(dk->table);
    lv_obj_set_height(h, UI_PX(30));
    col(h, "Device", col_w(110, DISK_COLS), UI_C(TEXT2));
    col(h, "Model / filesystem", col_w(180, DISK_COLS), UI_C(TEXT2));
    col(h, "Size", col_w(80, DISK_COLS), UI_C(TEXT2));
    col(h, "Free", col_w(80, DISK_COLS), UI_C(TEXT2));
    col(h, "Mounted at", col_w(110, DISK_COLS), UI_C(TEXT2));
    col(h, "State", col_w(100, DISK_COLS), UI_C(TEXT2));
    if (!dk->n) {
        ui_set_note(dk->table, "No disk: plug in a USB disk, or connect a SATA one.", UI_C(TEXT2));
        return;
    }
    lv_obj_t *refocus = NULL;
    int ok = managed();
    for (int i = 0; i < dk->n; ++i) {
        const ui_disk_t *d = &dk->d[i];
        lv_obj_t *r = trow(dk->table);
        char name[48], what[96], size[24], avail[24];
        snprintf(name, sizeof name, "%s%.31s", d->is_part ? "    " : "", d->name);
        if (d->is_part || !d->model[0]) snprintf(what, sizeof what, "%s", d->fs[0] ? d->fs : "-");
        else snprintf(what, sizeof what, "%s%s", d->model, d->removable || d->usb ? " (USB)" : "");
        ui_set_size_text(d->size, size, sizeof size);
        if (d->mnt[0]) ui_set_size_text(d->avail, avail, sizeof avail);
        else snprintf(avail, sizeof avail, "-");
        col(r, name, col_w(110, DISK_COLS), UI_C(TEXT));
        col(r, what, col_w(180, DISK_COLS), UI_C(TEXT));
        col(r, size, col_w(80, DISK_COLS), UI_C(TEXT));
        col(r, avail, col_w(80, DISK_COLS), UI_C(TEXT));
        col(r, d->mnt[0] ? d->mnt : "-", col_w(110, DISK_COLS), UI_C(TEXT));
        const char *st = d->state[0] ? d->state : (has_parts(dk, d->name) ? "" : "-");
        if (!d->is_part && dk->scan_disk[0] && !strcmp(d->name, dk->scan_disk)) st = "scanning";
        col(r, st, col_w(100, DISK_COLS), state_color(st));
        int whole_parts = !d->is_part && has_parts(dk, d->name);
        int can_format = !d->system && !(!d->is_part && has_system_part(dk, d->name));
        int can_mount = !d->system && !whole_parts && d->fs[0] && !d->mnt[0];
        int can_umount = !d->system && d->mnt[0];
        struct { int on, act; const char *sym, *text; } b[] = {
            { can_format, DA_FORMAT, NULL, TR(S_FORMAT) },
            { can_mount, DA_MOUNT, NULL, TR(S_MOUNT) },
            { can_umount, DA_UNMOUNT, NULL, TR(S_UNMOUNT) },
        };
        for (size_t k = 0; k < sizeof b / sizeof b[0]; ++k) {
            if (!b[k].on) continue;
            lv_obj_t *bt = ui_set_button(dk->s, r, b[k].sym, b[k].text);
            lv_obj_set_height(bt, UI_PX(32));
            intptr_t code = (intptr_t)i * 4 + b[k].act;
            lv_obj_set_user_data(bt, (void *)code);
            lv_obj_add_event_cb(bt, disk_act_cb, LV_EVENT_CLICKED, dk);
            if (!ok) lv_obj_add_state(bt, LV_STATE_DISABLED);
            if (code == foc_code) refocus = bt;
        }
    }
    if (refocus) lv_group_focus_obj(refocus);
}

/* ---- Disk Manager: what is recorded onto ---------------------------------------------
 * The recording targets (record_targets; without any, record.path is the
 * one, "main") and the mounted disks and the share that could be one.
 * Record / Read only / Remove edit record_targets; the first edit turns
 * record.path into the target "main" on the disk that holds it. */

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

static int is_target(const disks_t *dk, const char *dev, const char *ident, const char *mnt)
{
    for (int i = 0; i < dk->nt; ++i) {
        const ui_rec_target_t *t = &dk->t[i];
        if (dev[0] && !strcmp(t->dev, dev)) return 1;
        if (t->disk[0] ? !strcasecmp(t->disk, ident) : mnt[0] && !strncmp(t->path, mnt, strlen(mnt)) &&
                                                       (t->path[strlen(mnt)] == '/' || !t->path[strlen(mnt)]))
            return 1;
    }
    return 0;
}

static void rec_rows(disks_t *dk)
{
    dk->nrr = 0;
    for (int i = 0; i < dk->nt; ++i) dk->rr[dk->nrr++] = (rec_row_t){ .target = i };
    for (int i = 0; i < dk->n; ++i) {
        const ui_disk_t *d = &dk->d[i];
        if (d->system || !d->mnt[0] || (!d->is_part && has_parts(dk, d->name))) continue;
        rec_row_t r = { .target = -1 };
        snprintf(r.name, sizeof r.name, "%s", d->name);
        ident_of(d, r.ident, sizeof r.ident);
        if (!is_target(dk, d->name, r.ident, d->mnt)) dk->rr[dk->nrr++] = r;
    }
    if (MG() && MG()->nas_mounted && MG()->nas_mounted() && !is_target(dk, "", "", "/mnt/nas"))
        dk->rr[dk->nrr++] = (rec_row_t){ .target = -1, .name = "nas", .ident = "/mnt/nas/rec" };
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
    }
}

static void rec_later_cb(lv_timer_t *t)
{
    disks_t *dk = lv_timer_get_user_data(t);
    dk->later = NULL;
    refresh(dk, 1);
}

static void rec_act_cb(lv_event_t *e)
{
    disks_t *dk = lv_event_get_user_data(e);
    intptr_t code = (intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    int i = (int)(code / 4), act = (int)(code % 4);
    if (i < 0 || i >= dk->nrr) return;
    const rec_row_t *row = &dk->rr[i];
    rows_t r, rp;
    if (rows_load(&r, "record_targets") < 0) {
        ui_toast(UI_TOAST_BAD, "This build has no recording targets");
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
        /* record.path, the one target so far: "main", on its disk. */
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
    char msg[160] = "";
    if (row->target >= 0) {
        const char *id = dk->t[row->target].id;
        int k = -1;
        for (int j = 0; j < n && k < 0; ++j)
            if (!strcmp(cell(&view, j, "id"), id)) k = j;
        if (k < 0) {
            ui_toast(UI_TOAST_BAD, "%s is not in record_targets", id);
        } else if (act == RA_REMOVE) {
            memmove(v[k * nf], v[(k + 1) * nf], (size_t)(n - k - 1) * (size_t)nf * VAL_MAX);
            --n;
            snprintf(msg, sizeof msg, "%s: no longer recorded onto", id);
        } else {
            field_set(&view, k, "role", act == RA_READONLY ? "read-only" : "record");
            snprintf(msg, sizeof msg, "%s: %s", id, act == RA_READONLY ? "read only" : "recorded onto");
        }
    } else if (n < max) {
        item_defaults(r.sec, v, n);
        /* A name of its own: the device's, numbered if taken. */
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
        snprintf(msg, sizeof msg, "%s: %s", id, act == RA_READONLY ? "read only (playback)" : "recorded onto");
    } else {
        ui_toast(UI_TOAST_BAD, "At most %d recording targets", max);
    }
    ui_errors_t errs;
    if (msg[0] && save_rows(r.sec, n, v, gen, &errs) == 0) {
        ui_toast(UI_TOAST_OK, "%s", msg);
        if (!n && rec_path[0] && rows_load(&rp, "record") == 0) {
            /* The last one removed: record.path would be it again. */
            field_set(&rp, 0, "path", "");
            save_rows(rp.sec, 1, rp.v, generation(), &errs);
            rows_free(&rp);
        }
    }
    free(v);
    rows_free(&r);
    /* Built again just after: the button clicked is in the rows. */
    if (!dk->later) {
        dk->later = lv_timer_create(rec_later_cb, 0, dk);
        lv_timer_set_repeat_count(dk->later, 1);
    }
}

static const char *health_text(int h)
{
    return h == UI_SMART_GOOD ? "good" : h == UI_SMART_WARN ? "warning" : h == UI_SMART_FAIL ? "failing" : "-";
}

static lv_color_t health_color(int h)
{
    return h == UI_SMART_GOOD ? UI_C(OK) : h == UI_SMART_WARN ? UI_C(WARN) : h == UI_SMART_FAIL ? UI_C(BAD)
                                                                                                  : UI_C(TEXT2);
}

static lv_color_t rec_state_color(const char *st)
{
    if (!strcmp(st, "recording") || !strcmp(st, "ready")) return UI_C(OK);
    if (!strcmp(st, "read-only") || !strcmp(st, "candidate")) return UI_C(TEXT2);
    if (!strcmp(st, "error") || !strcmp(st, "offline")) return UI_C(BAD);
    return UI_C(WARN);
}

/* The recording section's columns: what fits beside two buttons. */
enum { RC_NAME = 70, RC_WHERE = 100, RC_ROLE = 110, RC_STATE = 92, RC_HEALTH = 60, RC_USED = 90, RC_OLDEST = 150,
       RC_SUM = RC_NAME + RC_WHERE + RC_ROLE + RC_STATE + RC_HEALTH + RC_USED + RC_OLDEST };

/* A column of one line, cut with dots; `w` at 100 % (col_w). */
static lv_obj_t *rcol(lv_obj_t *row, const char *text, int w, lv_color_t c)
{
    lv_obj_t *l = col(row, text, col_w(w, RC_SUM), c);
    lv_obj_set_height(l, lv_font_get_line_height(VG_FONT_SM_LV));
    return l;
}

/* "612/980 GB": both in the unit of the larger. */
static void used_text(unsigned long long used, unsigned long long size, char *out, size_t cap)
{
    double div = size >= 1000000000000ull ? 1e12 : size >= 1000000000ull ? 1e9 : 1e6;
    const char *unit = div == 1e12 ? "TB" : div == 1e9 ? "GB" : "MB";
    if (div == 1e12) snprintf(out, cap, "%.1f/%.1f %s", (double)used / div, (double)size / div, unit);
    else snprintf(out, cap, "%.0f/%.0f %s", (double)used / div, (double)size / div, unit);
}

static void rec_build(disks_t *dk)
{
    if (!dk->rec) return;
    rec_rows(dk);
    /* The focused button, to give the focus back to its successor. */
    lv_obj_t *foc = lv_group_get_focused(ui_set_group(dk->s)), *refocus = NULL;
    intptr_t foc_code = -1;
    if (foc && lv_obj_get_parent(foc) && lv_obj_get_parent(lv_obj_get_parent(foc)) == dk->rec)
        foc_code = (intptr_t)lv_obj_get_user_data(foc);
    lv_obj_clean(dk->rec);
    lv_obj_t *h = trow(dk->rec);
    lv_obj_set_height(h, UI_PX(30));
    rcol(h, "Target", RC_NAME, UI_C(TEXT2));
    rcol(h, "Disk / share", RC_WHERE, UI_C(TEXT2));
    rcol(h, "Role, group", RC_ROLE, UI_C(TEXT2));
    rcol(h, "State", RC_STATE, UI_C(TEXT2));
    rcol(h, "Health", RC_HEALTH, UI_C(TEXT2));
    rcol(h, "Used", RC_USED, UI_C(TEXT2));
    rcol(h, "Oldest video", RC_OLDEST, UI_C(TEXT2));
    if (!dk->nrr) {
        ui_set_note(dk->rec, "Nothing is recorded: mount a disk, or set up network storage.", UI_C(TEXT2));
        return;
    }
    /* Settings, not disk work: allowed where vigild does not manage the system too. */
    for (int i = 0; i < dk->nrr; ++i) {
        const rec_row_t *rr = &dk->rr[i];
        lv_obj_t *r = trow(dk->rec);
        char where[200], rg[64], used[48], old[40];
        const char *state, *role = NULL;
        int health = -1;
        if (rr->target >= 0) {
            const ui_rec_target_t *t = &dk->t[rr->target];
            if (t->dev[0]) snprintf(where, sizeof where, "%s", t->dev);
            else if (t->disk[0]) snprintf(where, sizeof where, "%s", t->disk);
            else snprintf(where, sizeof where, "%.95s", t->path);
            snprintf(rg, sizeof rg, "%s, %s", t->role, t->group[0] ? t->group : "main");
            if (t->size) used_text(t->used, t->size, used, sizeof used);
            else snprintf(used, sizeof used, "-");
            if (t->oldest) ui_set_time_text(t->oldest, old, sizeof old);
            else snprintf(old, sizeof old, "-");
            state = t->state;
            health = t->health;
            role = t->role;
            rcol(r, t->id, RC_NAME, UI_C(TEXT));
        } else {
            snprintf(where, sizeof where, "%s", rr->ident[0] == '/' ? rr->ident : rr->name);
            snprintf(rg, sizeof rg, "-");
            snprintf(used, sizeof used, "-");
            snprintf(old, sizeof old, "-");
            state = "candidate";
            rcol(r, "-", RC_NAME, UI_C(TEXT2));
        }
        rcol(r, where, RC_WHERE, UI_C(TEXT));
        rcol(r, rg, RC_ROLE, UI_C(TEXT));
        rcol(r, !strcmp(state, "candidate") ? "not used" : state, RC_STATE, rec_state_color(state));
        rcol(r, health_text(health), RC_HEALTH, health_color(health));
        rcol(r, used, RC_USED, UI_C(TEXT));
        rcol(r, old, RC_OLDEST, UI_C(TEXT));
        struct { int on, act; const char *text; } bt[] = {
            { !role || strcmp(role, "record"), RA_RECORD, "Record" },
            { !role || strcmp(role, "read-only"), RA_READONLY, "Read only" },
            { role != NULL, RA_REMOVE, "Remove" },
        };
        int shown = 0;
        for (size_t k = 0; k < sizeof bt / sizeof bt[0]; ++k) {
            if (!bt[k].on || shown == 2) continue;
            lv_obj_t *btn = ui_set_button(dk->s, r, NULL, bt[k].text);
            lv_obj_set_height(btn, UI_PX(32));
            lv_obj_set_user_data(btn, (void *)((intptr_t)i * 4 + bt[k].act));
            lv_obj_add_event_cb(btn, rec_act_cb, LV_EVENT_CLICKED, dk);
            if ((intptr_t)i * 4 + bt[k].act == foc_code) refocus = btn;
            ++shown;
        }
    }
    if (refocus) lv_group_focus_obj(refocus);
}

static void *disks_open(ui_set_t *s, lv_obj_t *pane)
{
    ui_set_hide_actions(s);
    if (!MG() || !MG()->disks) {
        ui_set_note(pane, "This build has no disk manager.", UI_C(WARN));
        return NULL;
    }
    disks_t *dk = calloc(1, sizeof *dk);
    if (!dk) return NULL;
    dk->s = s;
    if (!managed())
        ui_set_note(pane, LV_SYMBOL_WARNING "  vigild does not manage this system (it is not OpenIPC "
                                            "firmware): the disks are shown, not changed.", UI_C(WARN));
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
    dk->job = ui_set_note(pane, "", UI_C(TEXT2));
    if (MG()->rec_targets) {
        lv_obj_t *rp = ui_set_section(pane, NULL);
        lv_obj_set_style_pad_hor(rp, VG_SPACE_SM, 0);
        dk->rec = lv_obj_create(rp);
        ui_plain(dk->rec);
        ui_ring_room(dk->rec);
        lv_obj_set_size(dk->rec, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_layout(dk->rec, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(dk->rec, LV_FLEX_FLOW_COLUMN);
        ui_set_note(rp, "Record: new chunks go to the group's disk with the most room; when all are full, the "
                        "group's oldest video goes first. Read only: its recordings are played, nothing is "
                        "written. A disk is known by its filesystem's UUID wherever it is mounted. Groups "
                        "(which cameras record onto which disks): Disk Groups.", UI_C(TEXT2));
    }

    /* The format question: in the pane, so the on-screen keyboard and
     * the keyboard's Tab reach its fields. */
    dk->fmt = ui_set_section(pane, NULL);
    lv_obj_set_style_border_color(dk->fmt, UI_C(BAD), 0);
    dk->fmt_title = ui_label(dk->fmt, "", VG_FONT_LG_LV, UI_C(BAD));
    ui_set_note(dk->fmt, "Everything on it is erased. Recording onto it pauses while it is formatted.",
                UI_C(TEXT));
    char fss[4][8], opts[48] = "";
    int nf = MG()->disk_formats ? MG()->disk_formats(fss, 4) : 0;
    for (int i = 0; i < nf; ++i) {
        size_t l = strlen(opts);
        snprintf(opts + l, sizeof opts - l, "%s%s", i ? "\n" : "", fss[i]);
    }
    dk->fmt_fs = ui_set_dropdown(s, ui_set_row(dk->fmt, "Filesystem",
                                               "ext4 (the default where the firmware can make it) keeps a "
                                               "journal: a power cut costs the open segment, not the disk. "
                                               "exFAT where a computer must read the disk; FAT32 for old "
                                               "devices."),
                                 nf ? opts : "exfat", 0, 200);
    lv_obj_t *nbox = ui_set_row(dk->fmt, "Type the name to confirm", NULL);
    dk->fmt_name = ui_set_text(s, nbox, "", 31, 200);
    lv_obj_add_event_cb(dk->fmt_name, fmt_name_cb, LV_EVENT_VALUE_CHANGED, dk);
    lv_obj_t *btns = ui_set_hbox(dk->fmt);
    lv_obj_t *cancel = ui_set_button(s, btns, LV_SYMBOL_CLOSE, TR(S_CANCEL));
    lv_obj_add_event_cb(cancel, fmt_cancel_cb, LV_EVENT_CLICKED, dk);
    dk->fmt_go = ui_set_button(s, btns, LV_SYMBOL_TRASH, TR(S_FORMAT));
    lv_obj_set_style_bg_color(dk->fmt_go, UI_C(BAD), 0);
    lv_obj_set_style_bg_opa(dk->fmt_go, LV_OPA_COVER, 0);
    lv_obj_add_event_cb(dk->fmt_go, fmt_go_cb, LV_EVENT_CLICKED, dk);
    fmt_hide(dk);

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
    free(dk);
}

/* ---- Disk Groups ---------------------------------------------------------------------
 * Which cameras record onto which targets: each record target belongs to
 * a group (record_targets[].group), each camera to one group
 * (record_groups[].cameras); a group whose targets are all redundant
 * holds a copy of the cameras ticked there. A camera in no group records
 * into the first one, which the page shows ticked there. */

#define GROUPS 8

typedef struct {
    ui_set_t *s;
    int       tsec, gsec;
    unsigned  gen;
    int       ncam, ch[CAMS];
    char      names[CAMS][32];
    int       nt;
    char      tid[TARGETS][24], trole[TARGETS][12];
    int       tgroup[TARGETS], tgroup0[TARGETS];
    int       ng, ng0;
    char      gname[GROUPS][24];
    uint32_t  gcams[GROUPS], gcams0[GROUPS];
    lv_obj_t *body;
    lv_obj_t *cb[GROUPS][CAMS];
    lv_timer_t *later;              /* the page built again out of the event that changed it */
} groups_t;

static int grp_index(groups_t *g, const char *name)
{
    const char *n = name && name[0] ? name : "main";
    for (int i = 0; i < g->ng; ++i)
        if (!strcmp(g->gname[i], n)) return i;
    if (g->ng >= GROUPS) return 0;
    snprintf(g->gname[g->ng], sizeof g->gname[0], "%.23s", n);
    g->gcams[g->ng] = 0;
    return g->ng++;
}

static int grp_redundant(const groups_t *g, int gi)
{
    int copies = 0, writers = 0;
    for (int t = 0; t < g->nt; ++t) {
        if (g->tgroup[t] != gi || !strcmp(g->trole[t], "read-only")) continue;
        if (!strcmp(g->trole[t], "redundant")) ++copies;
        else ++writers;
    }
    return copies && !writers;
}

static uint32_t cams_bits(const char *s)
{
    if (!strcmp(s, "all")) return 0xFFFFFFFFu;
    uint32_t m = 0;
    for (const char *p = s; *p;) {
        char *end;
        long n = strtol(p, &end, 10);
        if (end == p) {
            ++p;
            continue;
        }
        if (n >= 1 && n <= 32) m |= 1u << (n - 1);
        p = end;
    }
    return m;
}

static void groups_load(groups_t *g)
{
    g->gen = generation();
    g->nt = g->ng = 0;
    rows_t r;
    if (rows_load(&r, "record_targets") == 0) {
        /* The record targets' groups first: the first is where a camera of no group records. */
        for (int pass = 0; pass < 2; ++pass)
            for (int i = 0; i < r.n_items; ++i) {
                const char *role = cell(&r, i, "role");
                int rec = role && strcmp(role, "redundant") && strcmp(role, "read-only");
                if (pass == !rec) grp_index(g, cell(&r, i, "group"));
            }
        for (int i = 0; i < r.n_items && g->nt < TARGETS; ++i) {
            snprintf(g->tid[g->nt], sizeof g->tid[0], "%.23s", cell(&r, i, "id"));
            snprintf(g->trole[g->nt], sizeof g->trole[0], "%.11s", cell(&r, i, "role"));
            g->tgroup[g->nt] = grp_index(g, cell(&r, i, "group"));
            ++g->nt;
        }
        rows_free(&r);
    }
    if (rows_load(&r, "record_groups") == 0) {
        for (int i = 0; i < r.n_items; ++i) {
            int gi = grp_index(g, cell(&r, i, "name"));
            g->gcams[gi] |= cams_bits(cell(&r, i, "cameras"));
        }
        rows_free(&r);
    }
    if (!g->ng) grp_index(g, "main");
    /* Every camera in one group that records: the first that lists it, else the first. */
    uint32_t seen = 0;
    for (int gi = 0; gi < g->ng; ++gi) {
        if (grp_redundant(g, gi)) continue;
        g->gcams[gi] &= ~seen;
        seen |= g->gcams[gi];
    }
    for (int gi = 0; gi < g->ng; ++gi)
        if (!grp_redundant(g, gi)) {
            g->gcams[gi] |= ~seen;
            break;
        }
    g->ng0 = g->ng;
    memcpy(g->gcams0, g->gcams, sizeof g->gcams);
    memcpy(g->tgroup0, g->tgroup, sizeof g->tgroup);
}

static void groups_marks(groups_t *g)
{
    for (int gi = 0; gi < g->ng; ++gi)
        for (int c = 0; c < g->ncam; ++c) {
            lv_obj_t *b = g->cb[gi][c];
            if (!b) continue;
            if (g->gcams[gi] >> (g->ch[c] - 1) & 1) lv_obj_add_state(b, LV_STATE_CHECKED);
            else lv_obj_remove_state(b, LV_STATE_CHECKED);
        }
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

static void grp_cam_cb(lv_event_t *e)
{
    groups_t *g = lv_event_get_user_data(e);
    intptr_t code = (intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    int gi = (int)(code / CAMS), c = (int)(code % CAMS);
    uint32_t bit = 1u << (g->ch[c] - 1);
    if (grp_redundant(g, gi)) {
        g->gcams[gi] ^= bit;
    } else {
        /* a camera records in one group */
        for (int k = 0; k < g->ng; ++k)
            if (!grp_redundant(g, k)) g->gcams[k] &= ~bit;
        g->gcams[gi] |= bit;
    }
    groups_marks(g);
}

static void grp_target_cb(lv_event_t *e)
{
    groups_t *g = lv_event_get_user_data(e);
    lv_obj_t *dd = lv_event_get_target(e);
    int t = (int)(intptr_t)lv_obj_get_user_data(dd);
    if (t >= 0 && t < g->nt) g->tgroup[t] = (int)lv_dropdown_get_selected(dd);
    groups_rebuild_soon(g);
}

static void grp_add_cb(lv_event_t *e)
{
    groups_t *g = lv_event_get_user_data(e);
    if (g->ng >= GROUPS) {
        ui_toast(UI_TOAST_WARN, "At most %d groups", GROUPS);
        return;
    }
    char name[24];
    for (int k = g->ng + 1;; ++k) {
        snprintf(name, sizeof name, "group%d", k % 100);
        int taken = 0;
        for (int i = 0; i < g->ng; ++i) taken |= !strcmp(g->gname[i], name);
        if (!taken) break;
    }
    grp_index(g, name);
    groups_rebuild_soon(g);
}

static void groups_build(groups_t *g)
{
    lv_obj_clean(g->body);
    memset(g->cb, 0, sizeof g->cb);
    char opts[GROUPS * 26] = "";
    for (int gi = 0; gi < g->ng; ++gi) {
        size_t l = strlen(opts);
        snprintf(opts + l, sizeof opts - l, "%s%s", gi ? "\n" : "", g->gname[gi]);
    }
    lv_obj_t *sec = ui_set_section(g->body, "Disks and shares");
    for (int t = 0; t < g->nt; ++t) {
        char label[64];
        snprintf(label, sizeof label, "%s (%s)", g->tid[t], g->trole[t]);
        lv_obj_t *box = ui_set_row(sec, label, NULL);
        if (!strcmp(g->trole[t], "read-only")) {
            ui_label(box, "playback only: in no group", VG_FONT_SM_LV, UI_C(TEXT2));
            continue;
        }
        lv_obj_t *dd = ui_set_dropdown(g->s, box, opts, g->tgroup[t], 200);
        lv_obj_set_user_data(dd, (void *)(intptr_t)t);
        lv_obj_add_event_cb(dd, grp_target_cb, LV_EVENT_VALUE_CHANGED, g);
    }
    lv_obj_t *add = ui_set_button(g->s, ui_set_hbox(sec), LV_SYMBOL_PLUS, "Add group");
    lv_obj_add_event_cb(add, grp_add_cb, LV_EVENT_CLICKED, g);

    sec = ui_set_section(g->body, "Cameras");
    for (int gi = 0; gi < g->ng; ++gi) {
        char label[80], tl[64] = "";
        for (int t = 0; t < g->nt; ++t)
            if (g->tgroup[t] == gi && strcmp(g->trole[t], "read-only")) {
                size_t l = strlen(tl);
                snprintf(tl + l, sizeof tl - l, "%s%.20s", l ? ", " : "", g->tid[t]);
            }
        snprintf(label, sizeof label, "%s%s", g->gname[gi], grp_redundant(g, gi) ? " (copy)" : "");
        lv_obj_t *box = ui_set_row(sec, label, tl[0] ? tl : "no disk: its cameras are not recorded");
        lv_obj_t *row = ui_set_hbox(box);
        lv_obj_set_style_pad_column(row, UI_PX(4), 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW_WRAP);
        for (int c = 0; c < g->ncam; ++c) {
            char n[8];
            snprintf(n, sizeof n, "%d", g->ch[c]);
            lv_obj_t *b = ui_set_button(g->s, row, NULL, n);
            lv_obj_set_size(b, UI_PX(44), UI_PX(32));
            lv_obj_set_user_data(b, (void *)(intptr_t)(gi * CAMS + c));
            lv_obj_add_event_cb(b, grp_cam_cb, LV_EVENT_CLICKED, g);
            g->cb[gi][c] = b;
        }
    }
    groups_marks(g);
}

static void *groups_open(ui_set_t *s, lv_obj_t *pane)
{
    groups_t *g = calloc(1, sizeof *g);
    if (!g) return NULL;
    g->s = s;
    g->tsec = ui_set_section_index("record_targets");
    g->gsec = ui_set_section_index("record_groups");
    g->ncam = cameras(g->ch, g->names, CAMS);
    if (g->tsec < 0 || g->gsec < 0) {
        ui_set_hide_actions(s);
        ui_set_note(pane, "This build has no disk groups.", UI_C(TEXT2));
        free(g);
        return NULL;
    }
    groups_load(g);
    if (!g->nt) {
        ui_set_hide_actions(s);
        ui_set_note(pane, "Every camera records into the recording directory (Basic). Add disks or a share on "
                          "Disk Manager (Record) to put them in groups.", UI_C(TEXT2));
        free(g);
        return NULL;
    }
    ui_set_note(pane, "A group is one ring over its disks: its cameras' video goes to the disk with the most room, "
                      "and when all are full the group's oldest video makes room. A group whose disks are all "
                      "redundant keeps a second copy of the cameras ticked there.", UI_C(TEXT2));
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
    return g && (g->ng != g->ng0 || memcmp(g->gcams, g->gcams0, sizeof g->gcams) ||
                 memcmp(g->tgroup, g->tgroup0, sizeof g->tgroup));
}

static void cams_text(const groups_t *g, uint32_t bits, char *out, size_t cap)
{
    out[0] = 0;
    for (int c = 0; c < g->ncam; ++c)
        if (bits >> (g->ch[c] - 1) & 1) {
            size_t l = strlen(out);
            snprintf(out + l, cap - l, "%s%d", l ? "," : "", g->ch[c]);
        }
}

static int groups_save(void *st)
{
    groups_t *g = st;
    if (!g) return 0;
    rows_t r;
    if (rows_load(&r, "record_targets") < 0) return -1;
    for (int t = 0; t < g->nt && t < r.n_items; ++t) {
        char *c = cell(&r, t, "group");
        if (c) snprintf(c, VAL_MAX, "%s", !strcmp(g->trole[t], "read-only") ? c : g->gname[g->tgroup[t]]);
    }
    ui_errors_t errs;
    int rc = save_rows(r.sec, r.n_items, r.v, g->gen, &errs);
    rows_free(&r);
    if (rc == 0 && rows_load(&r, "record_groups") == 0) {
        int nf = r.n_fields, n = 0;
        char(*v)[VAL_MAX] = calloc((size_t)GROUPS * (size_t)nf, VAL_MAX);
        for (int gi = 0; v && gi < g->ng; ++gi) {
            int used = 0;
            for (int t = 0; t < g->nt; ++t) used |= g->tgroup[t] == gi;
            if (!used && !g->gcams[gi]) continue;
            for (int f = 0; f < nf; ++f) {
                const char *key = ui_model()->sections[r.sec].fields[f].key;
                if (!strcmp(key, "name")) snprintf(v[n * nf + f], VAL_MAX, "%s", g->gname[gi]);
                else if (!strcmp(key, "cameras")) cams_text(g, g->gcams[gi], v[n * nf + f], VAL_MAX);
            }
            ++n;
        }
        rc = v ? save_rows(r.sec, n, v, generation(), &errs) : -1;
        free(v);
        rows_free(&r);
    }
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

/* ---- Disk Quota -------------------------------------------------------------------- */

/* Per camera: [0] the main stream's, [1] the sub-stream's. */
typedef struct {
    ui_set_t *s;
    int       sec;
    unsigned  gen;
    int       n;
    int       ch[CAMS];
    char      names[CAMS][32];
    int       gb0[CAMS][2], days0[CAMS][2], sub0[CAMS], share0;
    int       has_sub;                  /* this build has cameras[].record_sub and the sub quotas */
    lv_obj_t *gb[CAMS][2], *days[CAMS][2], *sub[CAMS], *share;
} quota_t;

static int switch_on(lv_obj_t *sw) { return lv_obj_has_state(sw, LV_STATE_CHECKED); }

static void switch_set(lv_obj_t *sw, int on)
{
    if (on) lv_obj_add_state(sw, LV_STATE_CHECKED);
    else lv_obj_remove_state(sw, LV_STATE_CHECKED);
}

static void quota_load(quota_t *q)
{
    q->gen = generation();
    memset(q->gb0, 0, sizeof q->gb0);
    memset(q->days0, 0, sizeof q->days0);
    memset(q->sub0, 0, sizeof q->sub0);
    q->share0 = 0;
    rows_t r;
    if (rows_load(&r, "quota") == 0) {
        q->has_sub = field_of(r.sec, "sub_max_gb") >= 0;
        for (int i = 0; i < r.n_items; ++i) {
            const char *cs = cell(&r, i, "camera");
            const char *v[2][2] = { { cell(&r, i, "max_gb"), cell(&r, i, "max_days") },
                                    { cell(&r, i, "sub_max_gb"), cell(&r, i, "sub_max_days") } };
            int ch = cs ? atoi(cs) : 0;
            for (int c = 0; c < q->n; ++c)
                if (q->ch[c] == ch)
                    for (int k = 0; k < 2; ++k) {
                        q->gb0[c][k] = v[k][0] ? atoi(v[k][0]) : 0;
                        q->days0[c][k] = v[k][1] ? atoi(v[k][1]) : 0;
                    }
        }
        rows_free(&r);
    }
    if (rows_load(&r, "cameras") == 0) {
        if (field_of(r.sec, "record_sub") < 0) q->has_sub = 0;
        for (int c = 0; c < q->n; ++c) {
            const char *v = q->ch[c] - 1 < r.n_items ? cell(&r, q->ch[c] - 1, "record_sub") : NULL;
            q->sub0[c] = v && !strcmp(v, "on");
        }
        rows_free(&r);
    }
    if (rows_load(&r, "record") == 0) {
        const char *v = cell(&r, 0, "sub_share");
        if (!v) q->has_sub = 0;
        q->share0 = v ? atoi(v) : 0;
        rows_free(&r);
    }
}

static void number_set(lv_obj_t *ta, int v)
{
    char b[16];
    snprintf(b, sizeof b, "%d", v);
    lv_textarea_set_text(ta, b);
}

static void quota_fill(quota_t *q)
{
    for (int c = 0; c < q->n; ++c)
        for (int k = 0; k < (q->has_sub ? 2 : 1); ++k) {
            number_set(q->gb[c][k], q->gb0[c][k]);
            number_set(q->days[c][k], q->days0[c][k]);
        }
    if (!q->has_sub) return;
    for (int c = 0; c < q->n; ++c) switch_set(q->sub[c], q->sub0[c]);
    number_set(q->share, q->share0);
}

/* A label and its number, wrapping together. */
static lv_obj_t *quota_number(ui_set_t *s, lv_obj_t *box, const char *label, int v, int max)
{
    lv_obj_t *h = ui_set_hbox(box);
    lv_obj_t *l = ui_label(h, label, VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_set_width(l, UI_PX(100));
    return ui_set_number(s, h, v, 0, max);
}

static void *quota_open(ui_set_t *s, lv_obj_t *pane)
{
    quota_t *q = calloc(1, sizeof *q);
    if (!q) return NULL;
    q->s = s;
    q->sec = ui_set_section_index("quota");
    q->n = cameras(q->ch, q->names, CAMS);
    if (q->sec < 0 || !q->n) {
        ui_set_hide_actions(s);
        ui_set_note(pane, q->sec < 0 ? "This build has no disk quotas." : "No cameras yet: a quota is per camera.",
                    UI_C(TEXT2));
        free(q);
        return NULL;
    }
    quota_load(q);
    ui_set_note(pane, "The most space and the most days of recordings each camera may keep; beyond them its "
                      "oldest recordings are deleted (checked once a minute). 0: no limit; the disk's own "
                      "rule (Basic: when the disk is full) applies either way.", UI_C(TEXT2));
    if (q->has_sub) {
        lv_obj_t *top = ui_set_section(pane, NULL);
        q->share = ui_set_number(s, ui_set_row(top, "Sub-streams' share (%)",
                                               "When the disk is full, the recorded sub-streams keep up to this "
                                               "part of it, the main streams the rest, each losing its own oldest "
                                               "first: the low-resolution copy outlives the full one. 0: the "
                                               "oldest video goes first, whichever stream."),
                                 q->share0, 0, 90);
    }
    lv_obj_t *sec = ui_set_section(pane, NULL);
    for (int c = 0; c < q->n; ++c) {
        lv_obj_t *box = ui_set_row(sec, q->names[c], NULL);
        q->gb[c][0] = quota_number(s, box, "Max size (GB)", q->gb0[c][0], 100000);
        q->days[c][0] = quota_number(s, box, "Max days", q->days0[c][0], 3650);
        if (!q->has_sub) continue;
        /* Its sub-stream on a row of its own: recorded or not, and its limits. */
        char name[48];
        snprintf(name, sizeof name, "%s: sub-stream", q->names[c]);
        box = ui_set_row(sec, name, NULL);
        lv_obj_t *h = ui_set_hbox(box);
        lv_obj_set_width(h, LV_PCT(100));
        lv_obj_t *l = ui_label(h, "Recorded", VG_FONT_SM_LV, UI_C(TEXT2));
        lv_obj_set_width(l, UI_PX(100));
        q->sub[c] = ui_set_switch(s, h, q->sub0[c]);
        q->gb[c][1] = quota_number(s, box, "Max size (GB)", q->gb0[c][1], 100000);
        q->days[c][1] = quota_number(s, box, "Max days", q->days0[c][1], 3650);
    }
    quota_fill(q);
    return q;
}

static int quota_rows_dirty(const quota_t *q)
{
    for (int c = 0; c < q->n; ++c)
        for (int k = 0; k < (q->has_sub ? 2 : 1); ++k)
            if (ui_set_number_get(q->gb[c][k]) != q->gb0[c][k] || ui_set_number_get(q->days[c][k]) != q->days0[c][k])
                return 1;
    return 0;
}

static int quota_subs_dirty(const quota_t *q)
{
    for (int c = 0; q->has_sub && c < q->n; ++c)
        if (switch_on(q->sub[c]) != q->sub0[c]) return 1;
    return 0;
}

static int quota_share_dirty(const quota_t *q) { return q->has_sub && ui_set_number_get(q->share) != q->share0; }

static int quota_dirty(void *st)
{
    quota_t *q = st;
    return q && (quota_rows_dirty(q) || quota_subs_dirty(q) || quota_share_dirty(q));
}

static int quota_save_rows(quota_t *q, unsigned gen)
{
    rows_t r;
    if (rows_load(&r, "quota") < 0) return -1;
    int nf = r.n_fields, max = ui_model()->sections[q->sec].max_items;
    char(*v)[VAL_MAX] = calloc((size_t)(max ? max : 1) * (size_t)nf, VAL_MAX);
    if (!v) {
        rows_free(&r);
        return -1;
    }
    int n = 0;
    for (int i = 0; i < r.n_items && n < max; ++i) {
        const char *cs = cell(&r, i, "camera");
        int ch = cs ? atoi(cs) : 0, shown = 0;
        for (int c = 0; c < q->n; ++c) shown |= q->ch[c] == ch;
        if (shown) continue;
        memcpy(v[n * nf], r.v[i * nf], (size_t)nf * VAL_MAX);
        ++n;
    }
    for (int c = 0; c < q->n && n < max; ++c) {
        int g[2] = { 0 }, d[2] = { 0 };
        for (int k = 0; k < (q->has_sub ? 2 : 1); ++k) {
            g[k] = ui_set_number_get(q->gb[c][k]);
            d[k] = ui_set_number_get(q->days[c][k]);
        }
        if (!g[0] && !d[0] && !g[1] && !d[1]) continue;
        for (int f = 0; f < nf; ++f) {
            const char *key = ui_model()->sections[q->sec].fields[f].key;
            int val = -1;
            if (!strcmp(key, "camera")) val = q->ch[c];
            else if (!strcmp(key, "max_gb")) val = g[0];
            else if (!strcmp(key, "max_days")) val = d[0];
            else if (!strcmp(key, "sub_max_gb")) val = g[1];
            else if (!strcmp(key, "sub_max_days")) val = d[1];
            if (val >= 0) snprintf(v[n * nf + f], VAL_MAX, "%d", val);
        }
        ++n;
    }
    rows_free(&r);
    ui_errors_t errs;
    int rc = save_rows(q->sec, n, v, gen, &errs);
    free(v);
    return rc;
}

/* cameras[] again with record_sub as the switches say: every other
 * field as it is read (a redacted URL keeps its password: `origin`). */
static int quota_save_subs(quota_t *q, unsigned gen)
{
    int sec = ui_set_section_index("cameras");
    if (sec < 0) return -1;
    const ui_section_t *s = &ui_model()->sections[sec];
    int nf = s->n_fields, items = ui_model()->item_count(sec), fr = field_of(sec, "record_sub");
    if (fr < 0) return -1;
    if (items > UI_MAX_ITEMS) items = UI_MAX_ITEMS;
    char(*v)[VAL_MAX] = calloc((size_t)(items ? items : 1) * (size_t)nf, VAL_MAX);
    const char **p = calloc((size_t)(items ? items : 1) * (size_t)nf, sizeof *p);
    int origin[UI_MAX_ITEMS];
    if (!v || !p) {
        free(v);
        free(p);
        return -1;
    }
    for (int k = 0; k < items; ++k) {
        origin[k] = k;
        for (int f = 0; f < nf; ++f) {
            ui_model()->get_value(sec, k, f, v[k * nf + f], VAL_MAX);
            p[k * nf + f] = v[k * nf + f];
        }
    }
    for (int c = 0; c < q->n; ++c)
        if (q->ch[c] - 1 < items)
            snprintf(v[(q->ch[c] - 1) * nf + fr], VAL_MAX, "%s", switch_on(q->sub[c]) ? "on" : "off");
    ui_errors_t errs;
    memset(&errs, 0, sizeof errs);
    ui_save_rc_t rc = ui_model()->save(sec, items, p, origin, gen, &errs);
    memset(v, 0, (size_t)(items ? items : 1) * (size_t)nf * VAL_MAX);   /* camera passwords */
    free(v);
    free(p);
    switch (rc) {
    case UI_SAVE_OK:
    case UI_SAVE_UNSYNCED:
        ui_toast(UI_TOAST_OK, "%s", TR(S_SAVED));
        return 0;
    case UI_SAVE_STALE:
        ui_toast(UI_TOAST_WARN, "Not saved: the settings were changed elsewhere meanwhile. Showing them now.");
        return -1;
    default:
        ui_toast(UI_TOAST_BAD, "Not saved: %s", errs.n ? errs.e[0].msg : "error");
        return -1;
    }
}

static int quota_save_share(quota_t *q, unsigned gen)
{
    rows_t r;
    if (rows_load(&r, "record") < 0) return -1;
    char *v = cell(&r, 0, "sub_share");
    if (v) snprintf(v, VAL_MAX, "%d", ui_set_number_get(q->share));
    ui_errors_t errs;
    int rc = v ? save_rows(r.sec, 1, r.v, gen, &errs) : -1;
    rows_free(&r);
    return rc;
}

/* Up to three sections, each only when changed: the first saved against
 * what the page was read from, the next against what that save left. */
static int quota_save(void *st)
{
    quota_t *q = st;
    if (!q) return 0;
    int rc = 0, saved = 0;
    if (quota_rows_dirty(q)) {
        rc = quota_save_rows(q, q->gen);
        saved = 1;
    }
    if (rc == 0 && quota_subs_dirty(q)) {
        rc = quota_save_subs(q, saved ? generation() : q->gen);
        saved = 1;
    }
    if (rc == 0 && quota_share_dirty(q)) rc = quota_save_share(q, saved ? generation() : q->gen);
    quota_load(q);
    quota_fill(q);
    return rc;
}

static void quota_cancel(void *st)
{
    quota_t *q = st;
    if (!q) return;
    quota_load(q);
    quota_fill(q);
}

/* ---- Network Storage --------------------------------------------------------------- */

typedef struct {
    ui_set_t  *s;
    ui_form_t *form;
    lv_obj_t  *job, *mounted;
} nas_t;

static void nas_mounted_text(nas_t *n)
{
    int m = MG() && MG()->nas_mounted && MG()->nas_mounted();
    lv_label_set_text(n->mounted, m ? "Mounted at /mnt/nas" : "Not mounted (/mnt/nas)");
    lv_obj_set_style_text_color(n->mounted, m ? UI_C(OK) : UI_C(TEXT2), 0);
}

static void nas_done(void *user, int ok, const char *msg)
{
    nas_t *n = user;
    ui_toast(ok ? UI_TOAST_OK : UI_TOAST_BAD, "%s", msg && *msg ? msg : ok ? "The share works" : "Test failed");
    nas_mounted_text(n);
}

static void nas_test_cb(lv_event_t *e)
{
    nas_t *n = lv_event_get_user_data(e);
    if (ui_form_embed_dirty(n->form)) {
        ui_toast(UI_TOAST_WARN, "Save the settings first: the test uses the saved ones");
        return;
    }
    int id = MG() && MG()->nas_test ? MG()->nas_test() : -1;
    if (id <= 0) {
        ui_toast(UI_TOAST_BAD, "%s", id == UI_MGMT_EUNMANAGED ? "vigild does not manage this system"
                                                              : "Cannot test now");
        return;
    }
    ui_set_follow_job(n->s, id, n->job, nas_done, n);
}

static void nas_record_cb(lv_event_t *e)
{
    (void)e;
    rows_t r;
    if (rows_load(&r, "record") < 0) return;
    char *p = cell(&r, 0, "path");
    if (p) snprintf(p, VAL_MAX, "/mnt/nas/rec");
    ui_errors_t errs;
    if (save_rows(r.sec, 1, r.v, generation(), &errs) == 0)
        ui_toast(UI_TOAST_OK, "Recording into /mnt/nas/rec");
    rows_free(&r);
}

static void support_line(lv_obj_t *sec, const char *label, const char *type)
{
    char why[256] = "";
    int ok = MG() && MG()->nas_support ? MG()->nas_support(type, why, sizeof why) : 0;
    lv_obj_t *v = ui_set_info(sec, label, ok ? "can be mounted" : why[0] ? why : "not available");
    lv_obj_set_style_text_color(v, ok ? UI_C(OK) : UI_C(WARN), 0);
    lv_obj_set_width(v, LV_PCT(100));
    lv_label_set_long_mode(v, LV_LABEL_LONG_WRAP);
}

static void *nas_open(ui_set_t *s, lv_obj_t *pane)
{
    nas_t *n = calloc(1, sizeof *n);
    if (!n) return NULL;
    n->s = s;
    lv_obj_t *sup = ui_set_section(pane, NULL);
    support_line(sup, "SMB (CIFS)", "cifs");
    support_line(sup, "NFS", "nfs");
    lv_obj_t *row = ui_set_hbox(pane);
    n->mounted = ui_label(row, "", VG_FONT_MD_LV, UI_C(TEXT2));
    nas_mounted_text(n);
    lv_obj_t *test = ui_btn(row, LV_SYMBOL_UPLOAD, TR(S_TEST));
    lv_obj_t *rec = ui_btn(row, LV_SYMBOL_DRIVE, "Record here");
    n->job = ui_set_note(pane, "", UI_C(TEXT2));
    n->form = ui_set_form(s, pane, "nas");
    /* After the form in the keyboard's order: the settings come first. */
    lv_obj_add_event_cb(test, nas_test_cb, LV_EVENT_CLICKED, n);
    lv_obj_add_event_cb(rec, nas_record_cb, LV_EVENT_CLICKED, n);
    lv_group_add_obj(ui_set_group(s), test);
    lv_group_add_obj(ui_set_group(s), rec);
    return n;
}

static int nas_dirty(void *st) { return st && ui_form_embed_dirty(((nas_t *)st)->form); }
static int nas_save(void *st) { return st ? ui_form_embed_save(((nas_t *)st)->form) : 0; }
static void nas_cancel(void *st)
{
    if (st) ui_form_embed_reset(((nas_t *)st)->form);
}
static void nas_close(void *st)
{
    if (!st) return;
    ui_form_embed_free(((nas_t *)st)->form);
    free(st);
}

/* ---- the screen ------------------------------------------------------------------------ */

static ui_set_item_t g_items[7];

void ui_storage_open(int first)
{
    const ui_set_item_t items[] = {
        { TR(S_BASIC), &ui_icon_nav_basic, basic_open, basic_dirty, basic_save, basic_cancel, basic_close },
        { TR(S_SCHEDULE), &ui_icon_nav_schedule, sched_open, sched_dirty, sched_save, sched_cancel, free_st },
        { TR(S_DISK_MANAGER), &ui_icon_nav_disks, disks_open, NULL, NULL, NULL, disks_close },
        { TR(S_DISK_GROUPS), &ui_icon_nav_disk_groups, groups_open, groups_dirty, groups_save, groups_cancel,
          groups_close },
        { TR(S_DISK_MAINT), &ui_icon_nav_maint, ui_maint_open, NULL, NULL, NULL, ui_maint_close },
        { TR(S_DISK_QUOTA), &ui_icon_nav_quota, quota_open, quota_dirty, quota_save, quota_cancel, free_st },
        { TR(S_NET_STORAGE), &ui_icon_nav_nas, nas_open, nas_dirty, nas_save, nas_cancel, nas_close },
    };
    memcpy(g_items, items, sizeof items);
    ui_settings_open(TR(S_STORAGE), g_items, 7, first);
}
