/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_set_raid.c — Storage > RAID (docs/management.md, "RAID"): arrays of
 * the recorder's disks through Linux md.
 *
 *   Arrays     each with its level, size, state (a resync's or rebuild's
 *              progress and time left) and members (by slot: ok,
 *              rebuilding, failed, missing; then spares). Replace puts a
 *              free disk in place of a failed, missing or chosen member,
 *              md rebuilding onto it; Delete asks first.
 *   New array  the level (those the kernel has, mirror first), the free
 *              whole disks ticked, what that gives (room, how many may
 *              fail); Create asks first, naming what is erased, then
 *              makes, formats and mounts it in one job.
 *
 * An array is one disk to the rest: recorded onto from the Disk Manager
 * (Record), its cameras chosen in Disk Groups. A redundant disk group is
 * the other way of keeping video when a disk dies, for chosen cameras and
 * anywhere (a share): the page says which is which. Refreshed every 2 s;
 * the work is jobs of the management layer. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ui_i18n.h"
#include "ui_settings.h"
#include "ui_theme.h"

#define DISKS      24
#define LEVELS     4
#define REFRESH_MS 2000
#define MIN_MEMBER (1024ull * 1024 * 1024)

static const ui_mgmt_t *MG(void) { return ui_model()->mgmt; }
static int managed(void) { return MG() && MG()->managed && MG()->managed(); }

typedef struct {
    ui_set_t   *s;
    int         supported;
    char        why[160];
    char        lv[LEVELS][8];
    int         nlv;
    ui_raid_t   a[UI_RAID_MAX];
    int         n;
    ui_disk_t   free[DISKS];        /* whole disks an array may take */
    int         nfree;
    lv_obj_t   *table, *job;
    /* the replace question */
    lv_obj_t   *rep, *rep_title, *rep_member, *rep_disk, *rep_go;
    char        rep_md[16];
    char        rep_members[UI_RAID_MEMBERS][32];
    int         n_rep_members;
    /* a new array */
    lv_obj_t   *new_sec, *level_dd, *disks_box, *info, *create;
    lv_obj_t   *cb[DISKS];
    char        cb_name[DISKS][32];
    int         ncb;
    lv_timer_t *timer;
} raid_page_t;

static const char *level_text(const char *level)
{
    if (!strcmp(level, "raid1")) return _("RAID 1 (mirror)");
    if (!strcmp(level, "raid0")) return _("RAID 0 (stripe)");
    if (!strcmp(level, "raid10")) return _("RAID 10 (mirrored pairs)");
    if (!strcmp(level, "raid5")) return _("RAID 5 (parity)");
    return level;
}

static int min_disks(const char *level)
{
    return !strcmp(level, "raid5") ? 3 : !strcmp(level, "raid10") ? 4 : 2;
}

static const char *member_state(int st)
{
    static const char *const n[] = { "ok", "rebuilding", "spare", "failed", "missing" };
    return st >= 0 && st <= UI_RAID_M_MISSING ? n[st] : "?";
}

static lv_color_t state_color(int st)
{
    return st == UI_RAID_CLEAN ? UI_C(OK) : st == UI_RAID_FAILED || st == UI_RAID_INACTIVE ? UI_C(BAD) : UI_C(WARN);
}

static void state_text(const ui_raid_t *a, char *out, size_t cap)
{
    static const char *const n[] = { "failed", N_("not running"), "degraded", "rebuilding", "resyncing", "checking",
                                     "clean" };
    const char *s = a->state >= 0 && a->state <= UI_RAID_CLEAN ? _(n[a->state]) : "?";
    if (a->progress < 0) {
        snprintf(out, cap, "%s", s);
        return;
    }
    if (a->eta >= 3600) snprintf(out, cap, _("%s %d.%d %%, %ld h %ld min left"), s, a->progress / 10, a->progress % 10,
                                 a->eta / 3600, a->eta / 60 % 60);
    else if (a->eta >= 0) snprintf(out, cap, _("%s %d.%d %%, %ld min left"), s, a->progress / 10, a->progress % 10,
                                   (a->eta + 59) / 60);
    else snprintf(out, cap, "%s %d.%d %%", s, a->progress / 10, a->progress % 10);
}

/* ---- the table ------------------------------------------------------------------------ */

enum { RC_NAME = 70, RC_LEVEL = 70, RC_SIZE = 80, RC_STATE = 200, RC_DISKS = 230,
       RC_SUM = RC_NAME + RC_LEVEL + RC_SIZE + RC_STATE + RC_DISKS };

/* A column `w` wide at 100 %, sharing what a smaller UI leaves (as the
 * Disk Manager's tables do). */
static lv_obj_t *col(lv_obj_t *row, const char *text, int w, lv_color_t c)
{
    int sw = lv_display_get_horizontal_resolution(NULL);
    lv_obj_t *l = ui_label(row, text, VG_FONT_SM_LV, c);
    lv_obj_set_width(l, UI_PX(w) + (sw - UI_PX(sw)) * 9 / 10 * w / RC_SUM);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_obj_set_height(l, lv_font_get_line_height(VG_FONT_SM_LV));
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

static void rep_show(raid_page_t *p, int i);
static void refresh(raid_page_t *p, int force);

static void job_done(void *user, int ok, const char *msg)
{
    raid_page_t *p = user;
    ui_toast(ok ? UI_TOAST_OK : UI_TOAST_BAD, "%s", msg && *msg ? ui_tm(msg) : ok ? _("Done") : _("Failed"));
    refresh(p, 1);
}

static void follow(raid_page_t *p, int rc, const char *err, const char *what)
{
    if (rc <= 0) {
        ui_toast(UI_TOAST_BAD, "%s", rc == UI_MGMT_EUNMANAGED ? _("vigild does not manage this system") : ui_tm(err));
        return;
    }
    lv_label_set_text_fmt(p->job, LV_SYMBOL_REFRESH "  %s...", what);
    ui_set_follow_job(p->s, rc, p->job, job_done, p);
}

static struct {
    raid_page_t *p;
    char md[16];
} g_del;

static void delete_yes(void *user)
{
    (void)user;
    raid_page_t *p = g_del.p;
    if (!p) return;
    char err[200] = "", what[64];
    int rc = MG()->raid_delete(g_del.md, err, sizeof err);
    snprintf(what, sizeof what, _("Deleting %s"), g_del.md);
    follow(p, rc, err, what);
}

enum { RA_REPLACE, RA_DELETE };

static void act_cb(lv_event_t *e)
{
    raid_page_t *p = lv_event_get_user_data(e);
    intptr_t code = (intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    int i = (int)(code / 2), act = (int)(code % 2);
    if (i < 0 || i >= p->n) return;
    if (act == RA_REPLACE) {
        rep_show(p, i);
        return;
    }
    const ui_raid_t *a = &p->a[i];
    char q[240], disks[96] = "";
    for (int k = 0; k < a->n; ++k) {
        if (!a->m[k].disk[0]) continue;
        size_t l = strlen(disks);
        snprintf(disks + l, sizeof disks - l, "%s%s", l ? ", " : "", a->m[k].disk);
    }
    snprintf(q, sizeof q, _("Delete %s? Everything on it is lost, its recordings too; %s become free disks."), a->name,
             disks[0] ? disks : _("its disks"));
    g_del.p = p;
    snprintf(g_del.md, sizeof g_del.md, "%s", a->name);
    ui_confirm(q, _("Delete"), delete_yes, NULL);
}

static void table_build(raid_page_t *p)
{
    lv_obj_t *foc = lv_group_get_focused(ui_set_group(p->s)), *refocus = NULL;
    intptr_t foc_code = -1;
    if (foc && lv_obj_get_parent(foc) && lv_obj_get_parent(lv_obj_get_parent(foc)) == p->table)
        foc_code = (intptr_t)lv_obj_get_user_data(foc);
    lv_obj_clean(p->table);
    lv_obj_t *h = trow(p->table);
    lv_obj_set_height(h, UI_PX(30));
    col(h, _("Array"), RC_NAME, UI_C(TEXT2));
    col(h, _("Level"), RC_LEVEL, UI_C(TEXT2));
    col(h, _("Size"), RC_SIZE, UI_C(TEXT2));
    col(h, _("State"), RC_STATE, UI_C(TEXT2));
    col(h, _("Disks"), RC_DISKS, UI_C(TEXT2));
    if (!p->n) {
        ui_set_empty(p->table, _("No array yet: tick two disks or more below to make one."));
        return;
    }
    int ok = managed();
    for (int i = 0; i < p->n; ++i) {
        const ui_raid_t *a = &p->a[i];
        lv_obj_t *r = trow(p->table);
        char lvl[16], size[24], st[64], disks[160] = "";
        snprintf(lvl, sizeof lvl, "RAID %s", !strncmp(a->level, "raid", 4) ? a->level + 4 : a->level);
        if (a->size) ui_set_size_text(a->size, size, sizeof size);
        else snprintf(size, sizeof size, "-");
        state_text(a, st, sizeof st);
        /* The members by name; empty slots beyond the failed ones (a disk
         * unplugged) counted. */
        int failed = 0, missing = 0;
        for (int k = 0; k < a->n; ++k) {
            const ui_raid_member_t *m = &a->m[k];
            failed += m->state == UI_RAID_M_FAILED;
            missing += m->state == UI_RAID_M_MISSING;
            if (!m->disk[0]) continue;
            size_t l = strlen(disks);
            snprintf(disks + l, sizeof disks - l, "%s%s %s", l ? ", " : "", m->disk, member_state(m->state));
        }
        if (missing > failed) {
            size_t l = strlen(disks);
            snprintf(disks + l, sizeof disks - l, _("%s%d missing"), l ? ", " : "", missing - failed);
        }
        int failing = failed || missing;
        col(r, a->name, RC_NAME, UI_C(TEXT));
        col(r, lvl, RC_LEVEL, UI_C(TEXT));
        col(r, size, RC_SIZE, UI_C(TEXT));
        col(r, st, RC_STATE, state_color(a->state));
        col(r, disks, RC_DISKS, failing ? UI_C(WARN) : UI_C(TEXT));
        /* Replace: not for RAID 0 (nothing to rebuild from), nor an array
         * that is lost or stopped. */
        int can_rep = strcmp(a->level, "raid0") && a->state != UI_RAID_FAILED && a->state != UI_RAID_INACTIVE;
        struct { int on, act; const char *text; } b[] = {
            { can_rep, RA_REPLACE, _("Replace disk") },
            { 1, RA_DELETE, _("Delete") },
        };
        for (size_t k = 0; k < sizeof b / sizeof b[0]; ++k) {
            if (!b[k].on) continue;
            lv_obj_t *bt = ui_set_button(p->s, r, NULL, b[k].text);
            lv_obj_set_height(bt, UI_PX(32));
            intptr_t code = (intptr_t)i * 2 + b[k].act;
            lv_obj_set_user_data(bt, (void *)code);
            lv_obj_add_event_cb(bt, act_cb, LV_EVENT_CLICKED, p);
            if (!ok) lv_obj_add_state(bt, LV_STATE_DISABLED);
            if (code == foc_code) refocus = bt;
        }
    }
    if (refocus) lv_group_focus_obj(refocus);
}

/* ---- replacing a member ------------------------------------------------------------------- */

static void rep_hide(raid_page_t *p)
{
    lv_obj_add_flag(p->rep, LV_OBJ_FLAG_HIDDEN);
    p->rep_md[0] = 0;
}

static void rep_cancel_cb(lv_event_t *e) { rep_hide(lv_event_get_user_data(e)); }

static void rep_go_cb(lv_event_t *e)
{
    raid_page_t *p = lv_event_get_user_data(e);
    int mi = (int)lv_dropdown_get_selected(p->rep_member), di = (int)lv_dropdown_get_selected(p->rep_disk);
    if (di < 0 || di >= p->nfree || mi < 0 || mi >= p->n_rep_members) return;
    char err[200] = "", what[96], md[16];
    snprintf(md, sizeof md, "%s", p->rep_md);
    int rc = MG()->raid_replace(md, p->rep_members[mi], p->free[di].name, err, sizeof err);
    snprintf(what, sizeof what, _("%s: %s going in"), md, p->free[di].name);
    if (rc > 0) rep_hide(p);
    follow(p, rc, err, what);
}

static void disk_text(const ui_disk_t *d, char *out, size_t cap)
{
    char size[24];
    ui_set_size_text(d->size, size, sizeof size);
    snprintf(out, cap, "%s  %s  %.40s%s", d->name, size, d->model[0] ? d->model : _("disk"), d->usb ? " (USB)" : "");
}

static void rep_show(raid_page_t *p, int i)
{
    const ui_raid_t *a = &p->a[i];
    if (!p->nfree) {
        ui_toast(UI_TOAST_WARN, _("No free disk to put in: connect one (its contents are erased)"));
        return;
    }
    snprintf(p->rep_md, sizeof p->rep_md, "%s", a->name);
    lv_label_set_text_fmt(p->rep_title, _(LV_SYMBOL_REFRESH "  Replace a disk of %s"), a->name);
    /* The failed and missing first (""), then each good member: one
     * whose SMART says failing may go before it fails. */
    char opts[UI_RAID_MEMBERS * 48] = "";
    p->n_rep_members = 0;
    int failing = 0;
    for (int k = 0; k < a->n; ++k) failing |= a->m[k].state == UI_RAID_M_FAILED || a->m[k].state == UI_RAID_M_MISSING;
    if (failing) {
        snprintf(opts, sizeof opts, _("the failed and missing ones"));
        p->rep_members[p->n_rep_members++][0] = 0;
    }
    for (int k = 0; k < a->n && p->n_rep_members < UI_RAID_MEMBERS; ++k) {
        const ui_raid_member_t *m = &a->m[k];
        if (!m->disk[0] || m->state == UI_RAID_M_FAILED) continue;
        size_t l = strlen(opts);
        snprintf(opts + l, sizeof opts - l, "%s%s (%s)", l ? "\n" : "", m->disk, member_state(m->state));
        snprintf(p->rep_members[p->n_rep_members++], 32, "%s", m->disk);
    }
    if (!p->n_rep_members) {
        snprintf(opts, sizeof opts, "-");
        p->rep_members[p->n_rep_members++][0] = 0;
    }
    lv_dropdown_set_options(p->rep_member, opts);
    lv_dropdown_set_selected(p->rep_member, 0);
    char dopts[DISKS * 80] = "";
    for (int k = 0; k < p->nfree; ++k) {
        char t[96];
        disk_text(&p->free[k], t, sizeof t);
        size_t l = strlen(dopts);
        snprintf(dopts + l, sizeof dopts - l, "%s%s", k ? "\n" : "", t);
    }
    lv_dropdown_set_options(p->rep_disk, dopts);
    lv_dropdown_set_selected(p->rep_disk, 0);
    lv_obj_remove_flag(p->rep, LV_OBJ_FLAG_HIDDEN);
    lv_obj_scroll_to_view_recursive(p->rep, LV_ANIM_OFF);
    lv_group_focus_obj(p->rep_member);
}

/* ---- a new array ---------------------------------------------------------------------------- */

static const char *level_sel(raid_page_t *p)
{
    int i = p->nlv ? (int)lv_dropdown_get_selected(p->level_dd) : -1;
    return i >= 0 && i < p->nlv ? p->lv[i] : "";
}

static int ticked(raid_page_t *p, const char **names, unsigned long long *smallest)
{
    int n = 0;
    *smallest = 0;
    for (int k = 0; k < p->ncb; ++k)
        if (lv_obj_has_state(p->cb[k], LV_STATE_CHECKED)) {
            for (int f = 0; f < p->nfree; ++f)
                if (!strcmp(p->free[f].name, p->cb_name[k]) && (!*smallest || p->free[f].size < *smallest))
                    *smallest = p->free[f].size;
            if (names) names[n] = p->cb_name[k];
            ++n;
        }
    return n;
}

/* What the ticked disks would give at the chosen level. */
static void new_info(raid_page_t *p)
{
    if (!p->info) return;
    const char *lv = level_sel(p);
    unsigned long long small;
    int n = ticked(p, NULL, &small), min = min_disks(lv), ok = 0;
    char t[200], room[24];
    if (n < min) {
        snprintf(t, sizeof t, _("%s takes %d disks or more: %d ticked."), level_text(lv), min, n);
    } else if (!strcmp(lv, "raid10") && n % 2) {
        snprintf(t, sizeof t, _("RAID 10 takes an even number of disks (mirrored pairs): %d ticked."), n);
    } else {
        unsigned long long cap = !strcmp(lv, "raid1") ? small : !strcmp(lv, "raid5") ? small * (unsigned)(n - 1)
                                 : !strcmp(lv, "raid10") ? small * (unsigned)n / 2 : small * (unsigned)n;
        ui_set_size_text(cap, room, sizeof room);
        if (!strcmp(lv, "raid0"))
            snprintf(t, sizeof t, _("%d disks: %s, and no copy: one disk failing loses all its video."), n, room);
        else if (!strcmp(lv, "raid1"))
            snprintf(t, sizeof t, ui_tn(n - 1, "%d disks: %s; recording goes on while %d of them fails.", "%d disks: %s; recording goes on while %d of them fail."), n, room, n - 1);
        else if (!strcmp(lv, "raid10"))
            snprintf(t, sizeof t, _("%d disks: %s; recording goes on while one disk of each pair fails."), n, room);
        else
            snprintf(t, sizeof t, _("%d disks: %s; recording goes on while one of them fails."), n, room);
        ok = 1;
    }
    lv_label_set_text(p->info, t);
    lv_obj_set_style_text_color(p->info, ok ? UI_C(TEXT2) : UI_C(WARN), 0);
    if (ok && managed() && p->supported) lv_obj_remove_state(p->create, LV_STATE_DISABLED);
    else lv_obj_add_state(p->create, LV_STATE_DISABLED);
}

static void new_change_cb(lv_event_t *e) { new_info(lv_event_get_user_data(e)); }

static struct {
    raid_page_t *p;
    char level[8];
    char names[UI_RAID_MEMBERS][32];
    int  n;
} g_new;

static void create_yes(void *user)
{
    (void)user;
    raid_page_t *p = g_new.p;
    if (!p) return;
    const char *d[UI_RAID_MEMBERS];
    for (int i = 0; i < g_new.n; ++i) d[i] = g_new.names[i];
    char err[200] = "", what[64];
    int rc = MG()->raid_create(g_new.level, d, g_new.n, err, sizeof err);
    snprintf(what, sizeof what, _("Making a %s"), level_text(g_new.level));
    if (rc > 0)
        for (int k = 0; k < p->ncb; ++k) lv_obj_remove_state(p->cb[k], LV_STATE_CHECKED);
    follow(p, rc, err, what);
}

static void create_cb(lv_event_t *e)
{
    raid_page_t *p = lv_event_get_user_data(e);
    const char *names[DISKS];
    unsigned long long small;
    int n = ticked(p, names, &small);
    if (n < 2 || n > UI_RAID_MEMBERS) return;
    g_new.p = p;
    snprintf(g_new.level, sizeof g_new.level, "%s", level_sel(p));
    g_new.n = n;
    char list[200] = "";
    for (int i = 0; i < n; ++i) {
        snprintf(g_new.names[i], sizeof g_new.names[i], "%s", names[i]);
        size_t l = strlen(list);
        snprintf(list + l, sizeof list - l, "%s%s", i ? (i + 1 == n ? _(" and ") : ", ") : "", names[i]);
    }
    char q[384];
    snprintf(q, sizeof q, _("Make a %s of %s? Everything on these disks is erased. The array is formatted and mounted; "
                          "record onto it in Disk Manager."), level_text(g_new.level), list);
    ui_confirm(q, _("Create"), create_yes, NULL);
}

/* The free disks' checkboxes, kept ticked across refreshes. */
static void disks_build(raid_page_t *p)
{
    char was[DISKS][32];
    int nwas = 0;
    for (int k = 0; k < p->ncb; ++k)
        if (lv_obj_has_state(p->cb[k], LV_STATE_CHECKED)) snprintf(was[nwas++], 32, "%s", p->cb_name[k]);
    lv_obj_clean(p->disks_box);
    p->ncb = 0;
    if (!p->nfree) {
        ui_label(p->disks_box, _("No free disk: an array takes whole disks that are in no other array."),
                 VG_FONT_SM_LV, UI_C(TEXT2));
        return;
    }
    for (int k = 0; k < p->nfree && p->ncb < DISKS; ++k) {
        char t[96];
        disk_text(&p->free[k], t, sizeof t);
        lv_obj_t *cb = lv_checkbox_create(p->disks_box);
        lv_checkbox_set_text(cb, t);
        ui_focus_style(cb);
        lv_group_add_obj(ui_set_group(p->s), cb);
        for (int w = 0; w < nwas; ++w)
            if (!strcmp(was[w], p->free[k].name)) lv_obj_add_state(cb, LV_STATE_CHECKED);
        lv_obj_add_event_cb(cb, new_change_cb, LV_EVENT_VALUE_CHANGED, p);
        snprintf(p->cb_name[p->ncb], sizeof p->cb_name[0], "%s", p->free[k].name);
        p->cb[p->ncb++] = cb;
    }
}

/* ---- the page --------------------------------------------------------------------------------- */

static int usable(const ui_disk_t *d)
{
    return !d->is_part && !d->raid && !d->system && !d->ro && !d->array[0] && d->size >= MIN_MEMBER;
}

static void refresh(raid_page_t *p, int force)
{
    ui_raid_t a[UI_RAID_MAX];
    memset(a, 0, sizeof a);
    int n = MG()->raids ? MG()->raids(a, UI_RAID_MAX) : 0;
    ui_disk_t d[DISKS], f[DISKS];
    memset(d, 0, sizeof d);
    memset(f, 0, sizeof f);
    int nd = MG()->disks ? MG()->disks(d, DISKS) : 0, nf = 0;
    for (int i = 0; i < nd; ++i)
        if (usable(&d[i])) f[nf++] = d[i];
    if (force || n != p->n || memcmp(a, p->a, sizeof a[0] * (size_t)n)) {
        memcpy(p->a, a, sizeof a);
        p->n = n;
        table_build(p);
    }
    if (force || nf != p->nfree || memcmp(f, p->free, sizeof f[0] * (size_t)nf)) {
        memcpy(p->free, f, sizeof f);
        p->nfree = nf;
        if (p->disks_box) disks_build(p);
        new_info(p);
    }
}

static void tick(lv_timer_t *t) { refresh(lv_timer_get_user_data(t), 0); }

void *ui_raid_open(ui_set_t *s, lv_obj_t *pane)
{
    ui_set_hide_actions(s);
    if (!MG() || !MG()->raids || !MG()->disks) {
        ui_set_note(pane, _("This build has no RAID page."), UI_C(WARN));
        return NULL;
    }
    raid_page_t *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->s = s;
    p->supported = MG()->raid_supported && MG()->raid_supported(p->why, sizeof p->why) == 0;
    p->nlv = p->supported && MG()->raid_levels ? MG()->raid_levels(p->lv, LEVELS) : 0;
    if (!managed())
        ui_set_note(pane, _(LV_SYMBOL_WARNING "  vigild does not manage this system (it is not OpenIPC firmware): "
                          "arrays are shown, not changed."), UI_C(WARN));
    else if (!p->supported)
        ui_set_note(pane, ui_tm(p->why), UI_C(WARN));

    lv_obj_t *panel = ui_set_section(pane, NULL);
    lv_obj_set_style_pad_hor(panel, VG_SPACE_SM, 0);
    p->table = lv_obj_create(panel);
    ui_plain(p->table);
    ui_ring_room(p->table);
    lv_obj_set_size(p->table, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(p->table, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(p->table, LV_FLEX_FLOW_COLUMN);
    p->job = ui_set_note(pane, "", UI_C(TEXT2));

    /* Replace: in the pane, so the keyboard's Tab reaches its fields. */
    p->rep = ui_set_section(pane, NULL);
    lv_obj_set_style_border_color(p->rep, UI_C(ACCENT), 0);
    p->rep_title = ui_label(p->rep, "", VG_FONT_LG_LV, UI_C(TEXT));
    ui_set_note(p->rep, _("md rebuilds the array onto the new disk while recording goes on; everything on the new "
                        "disk is erased. A good member chosen here is taken out first."), UI_C(TEXT2));
    p->rep_member = ui_set_dropdown(s, ui_set_row(p->rep, _("In place of"), NULL), "-", 0, 360);
    p->rep_disk = ui_set_dropdown(s, ui_set_row(p->rep, _("New disk"), NULL), "-", 0, 360);
    lv_obj_t *btns = ui_set_hbox(p->rep);
    lv_obj_t *cancel = ui_set_button(s, btns, LV_SYMBOL_CLOSE, TR(S_CANCEL));
    lv_obj_add_event_cb(cancel, rep_cancel_cb, LV_EVENT_CLICKED, p);
    p->rep_go = ui_set_button(s, btns, LV_SYMBOL_REFRESH, _("Replace and rebuild"));
    ui_btn_accent(p->rep_go);
    lv_obj_add_event_cb(p->rep_go, rep_go_cb, LV_EVENT_CLICKED, p);
    rep_hide(p);

    if (p->nlv) {
        p->new_sec = ui_set_section(pane, _("New array"));
        char opts[LEVELS * 32] = "";
        for (int i = 0; i < p->nlv; ++i) {
            size_t l = strlen(opts);
            snprintf(opts + l, sizeof opts - l, "%s%s", i ? "\n" : "", level_text(p->lv[i]));
        }
        p->level_dd = ui_set_dropdown(s, ui_set_row(p->new_sec, _("Level"),
                                                    _("RAID 1 keeps a copy on each disk; RAID 10 stripes over "
                                                    "mirrored pairs; RAID 5 keeps parity, one disk's room; RAID 0 "
                                                    "keeps none.")),
                                      opts, 0, 320);
        lv_obj_add_event_cb(p->level_dd, new_change_cb, LV_EVENT_VALUE_CHANGED, p);
        lv_obj_t *box = ui_set_row(p->new_sec, _("Disks"), _("Whole disks; the smallest sets the size of each part."));
        p->disks_box = lv_obj_create(box);
        ui_plain(p->disks_box);
        ui_ring_room(p->disks_box);
        lv_obj_set_size(p->disks_box, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_layout(p->disks_box, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(p->disks_box, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(p->disks_box, VG_SPACE_SM, 0);
        p->info = ui_set_note(p->new_sec, "", UI_C(TEXT2));
        lv_obj_t *bar = ui_set_hbox(p->new_sec);
        lv_obj_set_style_pad_top(bar, VG_SPACE_SM, 0);     /* off the line saying what the disks give */
        p->create = ui_set_button(s, bar, LV_SYMBOL_PLUS, _("Create array"));
        ui_btn_accent(p->create);
        lv_obj_add_event_cb(p->create, create_cb, LV_EVENT_CLICKED, p);
    }
    ui_set_note(pane, _("An array is one disk to the rest: record onto it in Disk Manager. For a second copy of "
                      "chosen cameras on another disk or a network share, use a redundant group in Disk Groups "
                      "instead; the two combine."), UI_C(TEXT2));
    refresh(p, 1);
    p->timer = lv_timer_create(tick, REFRESH_MS, p);
    return p;
}

void ui_raid_close(void *st)
{
    raid_page_t *p = st;
    if (!p) return;
    lv_timer_delete(p->timer);
    if (g_del.p == p) g_del.p = NULL;
    if (g_new.p == p) g_new.p = NULL;
    free(p);
}
