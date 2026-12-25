/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_set_models.c — Events > Recorder events, Plate models (docs/ui.md,
 * Alarm; docs/detection.md, "Models"): the section under the page's
 * rules that says where the models are, which licence-plate sets are
 * installed and which one the recorder uses, the sets and face networks
 * in OpenIPC/nvtnpu-models' releases (or on its master), and a download.
 *
 *   Models directory   models.path (a directory of the user's, an NFS
 *                      mount), Apply; empty: the recording disk's
 *                      vigil-models. Where downloads go and the room
 *                      there.
 *   Installed          each set: its countries, where it came from, where
 *                      it is, its size; Use (models.plates), Remove (from
 *                      the directory downloads go to)
 *   On GitHub          Check (the catalogue), each set offered with what
 *                      is installed of it, Download; the download's
 *                      progress and Cancel
 *   Face models        the face detector (YuNet) and recognizer (SFace):
 *                      each one's state here and where it is offered (a
 *                      release, or master's files when no release has it
 *                      yet: "unreleased"), Download, Remove
 *
 * Its buttons act at once, as Actions' buzzer test does: they are not the
 * rules' edits, which wait for Save. Seeing it needs live, acting system
 * (as the API). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ui_i18n.h"
#include "ui_settings.h"
#include "ui_theme.h"

#define TICK_MS 1000

static const ui_models_t *MD(void) { return ui_model()->models; }

typedef struct {
    ui_set_t       *s;
    lv_obj_t       *path_ta, *body, *fill, *prog;
    lv_timer_t     *timer;
    ui_models_st_t  st;
    char            sig[1024];
    char            pending[80];        /* a Remove asked about: the set */
    char            pending_dir[256];   /* and the directory the question named */
    int             asking;             /* its question is up */
} models_t;

#define CONTENT_W100 (1280 - 260 - 2 * 24 - 2 * 16 - 2)   /* ui_settings.c: NAV_W, pane and section */
static int col_w(int w)
{
    int sw = lv_display_get_horizontal_resolution(NULL);
    int content = sw - UI_PX(260) - 2 * VG_SPACE_XL - 2 * VG_SPACE_LG - 2;
    return w * content / CONTENT_W100;
}

static lv_obj_t *cell(lv_obj_t *row, const char *text, int w, lv_color_t c)
{
    lv_obj_t *l = ui_label(row, text, VG_FONT_MD_LV, c);
    lv_obj_set_size(l, col_w(w), lv_font_get_line_height(VG_FONT_MD_LV));
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    return l;
}

static lv_obj_t *trow(lv_obj_t *parent, int header)
{
    lv_obj_t *r = lv_obj_create(parent);
    ui_plain(r);
    ui_ring_room(r);
    lv_obj_set_size(r, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_min_height(r, UI_PX(40), 0);
    lv_obj_set_style_pad_ver(r, header ? VG_SPACE_XS : 2, 0);
    lv_obj_set_style_border_color(r, UI_C(LINE), 0);
    lv_obj_set_style_border_side(r, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(r, 1, 0);
    lv_obj_set_layout(r, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(r, VG_SPACE_MD, 0);
    return r;
}

static lv_obj_t *column(lv_obj_t *parent)
{
    lv_obj_t *c = lv_obj_create(parent);
    ui_plain(c);
    ui_ring_room(c);
    lv_obj_set_size(c, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(c, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(c, VG_SPACE_SM, 0);
    return c;
}

/* "ru,cn,nl" as "RU CN NL"; "-" for none. */
static void countries(const char *codes, char *out, size_t cap)
{
    size_t o = 0;
    for (const char *c = codes; *c && o + 2 < cap; ++c)
        out[o++] = *c == ',' ? ' ' : (*c >= 'a' && *c <= 'z') ? (char)(*c - 32) : *c;
    out[o] = 0;
    if (!o) snprintf(out, cap, "-");
}

static const char *where_text(const char *w)
{
    return !strcmp(w, "custom") ? _("your directory") : !strcmp(w, "disk") ? _("the disk") : !strcmp(w, "firmware") ? _("firmware") : w;
}

static const char *state_text(const char *s)
{
    return !strcmp(s, "same") ? _("installed") : !strcmp(s, "differs") ? _("another release") : !strcmp(s, "partial") ? _("incomplete")
           : !strcmp(s, "installed") ? _("installed (copied)") : "-";
}

static int may_change(void)
{
    if (ui_allowed(UI_PERM_SYSTEM)) return 1;
    ui_toast(UI_TOAST_WARN, _("Changing the models needs the system permission"));
    return 0;
}

static void signature(const ui_models_st_t *st, char *out, size_t cap)
{
    int n = snprintf(out, cap, "%s|%s|%s|%s|%d|%lld|%s|%s|%s|%s|%s|", st->path, st->plates, st->install_dir,
                     st->install_error, st->checking, st->checked, st->check_error, st->dl_state, st->dl_id, st->dl_msg,
                     st->plates_why);
    for (int i = 0; i < st->n_installed && n > 0 && (size_t)n < cap; ++i)
        n += snprintf(out + n, cap - (size_t)n, "%s%d%d%s%s;", st->installed[i].name, st->installed[i].complete,
                      st->installed[i].selected, st->installed[i].where, st->installed[i].release);
    for (int i = 0; i < st->n_offers && n > 0 && (size_t)n < cap; ++i)
        n += snprintf(out + n, cap - (size_t)n, "%s%s;", st->offers[i].id, st->offers[i].state);
    for (int i = 0; i < st->n_faces && n > 0 && (size_t)n < cap; ++i)
        n += snprintf(out + n, cap - (size_t)n, "%s%d%s%s%llu;", st->faces[i].name, st->faces[i].complete,
                      st->faces[i].where, st->faces[i].release, st->faces[i].bytes);
}

static void build(models_t *p);

static void refresh(models_t *p)
{
    if (!MD()) return;
    MD()->status(&p->st);
    char sig[sizeof p->sig];
    signature(&p->st, sig, sizeof sig);
    if (strcmp(sig, p->sig)) {
        snprintf(p->sig, sizeof p->sig, "%s", sig);
        build(p);
        return;
    }
    if (p->fill && p->prog) {
        lv_obj_set_width(p->fill, LV_PCT(p->st.dl_percent));
        char t[320], a[24], b[24];
        ui_set_size_text(p->st.dl_done, a, sizeof a);
        ui_set_size_text(p->st.dl_total, b, sizeof b);
        snprintf(t, sizeof t, _("%s: %s of %s (%d %%), file %d of %d: %s"), p->st.dl_id, a, b, p->st.dl_percent,
                 p->st.dl_file_no, p->st.dl_files, p->st.dl_file);
        lv_label_set_text(p->prog, t);
    }
}

static void tick(lv_timer_t *t) { refresh(lv_timer_get_user_data(t)); }

static void apply_cb(lv_event_t *e)
{
    models_t *p = lv_event_get_user_data(e);
    if (!may_change()) return;
    char err[200];
    if (MD()->set(lv_textarea_get_text(p->path_ta), p->st.plates, err, sizeof err) < 0)
        ui_toast(UI_TOAST_BAD, "%s", ui_tm(err));
    else
        ui_toast(UI_TOAST_OK, _("Saved"));
    refresh(p);
}

static void use_cb(lv_event_t *e)
{
    models_t *p = lv_event_get_user_data(e);
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    if (!may_change() || i < 0 || i >= p->st.n_installed) return;
    char err[200];
    const char *name = p->st.installed[i].selected ? "" : p->st.installed[i].name;
    if (MD()->set(p->st.path, name, err, sizeof err) < 0) ui_toast(UI_TOAST_BAD, "%s", ui_tm(err));
    else if (*name) ui_toast(UI_TOAST_OK, _("The recorder reads plates with %s"), name);
    else ui_toast(UI_TOAST_OK, _("No plate model set in use"));
    refresh(p);
}

static void remove_yes(void *user)
{
    models_t *p = user;
    p->asking = 0;
    char err[200];
    if (MD()->remove(p->pending, p->pending_dir, err, sizeof err) < 0) ui_toast(UI_TOAST_BAD, "%s", ui_tm(err));
    else ui_toast(UI_TOAST_OK, _("%s removed"), p->pending);
    refresh(p);
}

/* A Remove's user data: a plate set's index, or a face network's past FACE_BASE. */
#define FACE_BASE 1000

static void remove_cb(lv_event_t *e)
{
    models_t *p = lv_event_get_user_data(e);
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    int face = i >= FACE_BASE;
    if (face) i -= FACE_BASE;
    if (!may_change() || i < 0 || i >= (face ? p->st.n_faces : p->st.n_installed)) return;
    snprintf(p->pending, sizeof p->pending, "%s", face ? p->st.faces[i].name : p->st.installed[i].name);
    snprintf(p->pending_dir, sizeof p->pending_dir, "%s", p->st.install_dir);
    char q[400];
    snprintf(q, sizeof q, _("Remove %.60s from %.200s? It can be downloaded again."), p->pending, p->st.install_dir);
    p->asking = 1;
    ui_confirm_danger(q, _("Remove"), remove_yes, p);
}

static void check_cb(lv_event_t *e)
{
    models_t *p = lv_event_get_user_data(e);
    if (!may_change()) return;
    char err[200];
    if (MD()->check(err, sizeof err) < 0) ui_toast(UI_TOAST_BAD, "%s", ui_tm(err));
    refresh(p);
}

static void download_cb(lv_event_t *e)
{
    models_t *p = lv_event_get_user_data(e);
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    if (!may_change() || i < 0 || i >= p->st.n_offers) return;
    char err[240];
    if (MD()->download(p->st.offers[i].id, 0, err, sizeof err) < 0) ui_toast(UI_TOAST_BAD, "%s", ui_tm(err));
    refresh(p);
}

static void cancel_cb(lv_event_t *e)
{
    models_t *p = lv_event_get_user_data(e);
    if (!may_change()) return;
    MD()->cancel();
    refresh(p);
}

static void installed_build(models_t *p, lv_obj_t *sec)
{
    const ui_models_st_t *st = &p->st;
    lv_obj_t *t = column(sec);
    lv_obj_set_style_pad_row(t, 0, 0);
    lv_obj_t *h = trow(t, 1);
    cell(h, _("Installed"), 190, UI_C(TEXT2));
    cell(h, _("Countries"), 200, UI_C(TEXT2));
    cell(h, _("Release"), 80, UI_C(TEXT2));
    cell(h, _("Where"), 120, UI_C(TEXT2));
    cell(h, _("Size"), 80, UI_C(TEXT2));
    if (!st->n_installed) {
        ui_set_empty(t, _("No plate model set installed: download one below, or copy one into the models directory."));
        return;
    }
    for (int i = 0; i < st->n_installed; ++i) {
        const ui_model_set_t *s = &st->installed[i];
        lv_obj_t *r = trow(t, 0);
        char c[80], size[24], name[80];
        snprintf(name, sizeof name, "%s%s", s->selected ? LV_SYMBOL_OK " " : "", s->name);
        cell(r, name, 190, s->selected ? UI_C(OK) : UI_C(TEXT));
        countries(s->countries, c, sizeof c);
        cell(r, s->fixed ? _("RU (fixed names)") : c, 200, UI_C(TEXT));
        cell(r, s->release[0] ? s->release : _("copied"), 80, UI_C(TEXT2));
        cell(r, where_text(s->where), 120, UI_C(TEXT2));
        if (s->complete) ui_set_size_text(s->bytes, size, sizeof size);
        else snprintf(size, sizeof size, _("incomplete"));
        cell(r, size, 80, s->complete ? UI_C(TEXT2) : UI_C(WARN));
        lv_obj_t *u = ui_set_button(p->s, r, NULL, s->selected ? _("Stop using") : _("Use"));
        lv_obj_set_user_data(u, (void *)(intptr_t)i);
        lv_obj_add_event_cb(u, use_cb, LV_EVENT_CLICKED, p);
        if (!s->complete && !s->selected) lv_obj_add_state(u, LV_STATE_DISABLED);
        if (s->removable) {
            lv_obj_t *b = ui_set_button(p->s, r, LV_SYMBOL_TRASH, _("Remove"));
            lv_obj_set_user_data(b, (void *)(intptr_t)i);
            lv_obj_add_event_cb(b, remove_cb, LV_EVENT_CLICKED, p);
        }
    }
}

static void offers_build(models_t *p, lv_obj_t *sec)
{
    const ui_models_st_t *st = &p->st;
    lv_obj_t *row = ui_set_hbox(sec);
    lv_obj_t *btn = ui_set_button(p->s, row, LV_SYMBOL_REFRESH, st->checking ? _("Checking...") : _("Check GitHub"));
    lv_obj_add_event_cb(btn, check_cb, LV_EVENT_CLICKED, p);
    if (st->checking) lv_obj_add_state(btn, LV_STATE_DISABLED);
    char t[320], when[32];
    if (!st->checked) {
        ui_label(row, _("  The plate model sets in OpenIPC/nvtnpu-models' releases."), VG_FONT_SM_LV, UI_C(TEXT2));
        return;
    }
    ui_set_time_text(st->checked, when, sizeof when);
    if (st->check_error[0]) {
        snprintf(t, sizeof t, _(LV_SYMBOL_WARNING "  The check at %s failed: %s"), when, st->check_error);
        ui_set_note(sec, t, UI_C(WARN));
        return;
    }
    int sets = 0, master = 0;
    for (int i = 0; i < st->n_offers; ++i)
        if (!strcmp(st->offers[i].kind, "plates")) {
            ++sets;
            master |= st->offers[i].unreleased;
        }
    snprintf(t, sizeof t, ui_tn(sets, "  Checked %s: %d set in OpenIPC/nvtnpu-models' releases%s.", "  Checked %s: %d sets in OpenIPC/nvtnpu-models' releases%s."), when, sets,
             master ? _(" and on its master") : "");
    ui_label(row, t, VG_FONT_SM_LV, UI_C(TEXT2));
    if (!sets) return;
    lv_obj_t *tb = column(sec);
    lv_obj_set_style_pad_row(tb, 0, 0);
    lv_obj_t *h = trow(tb, 1);
    cell(h, _("On GitHub"), 190, UI_C(TEXT2));
    cell(h, _("Countries"), 200, UI_C(TEXT2));
    cell(h, _("Release"), 80, UI_C(TEXT2));
    cell(h, _("Here"), 120, UI_C(TEXT2));
    cell(h, _("Size"), 80, UI_C(TEXT2));
    int busy = !strcmp(st->dl_state, "downloading");
    for (int i = 0; i < st->n_offers; ++i) {
        const ui_model_set_t *s = &st->offers[i];
        if (strcmp(s->kind, "plates")) continue;
        lv_obj_t *r = trow(tb, 0);
        char c[80], size[24];
        cell(r, s->name, 190, UI_C(TEXT));
        countries(s->countries, c, sizeof c);
        cell(r, s->fixed ? _("RU (fixed names)") : c, 200, UI_C(TEXT));
        cell(r, s->unreleased ? "master*" : s->release, 80, s->unreleased ? UI_C(WARN) : UI_C(TEXT2));
        cell(r, ui_tm(state_text(s->state)), 120, !strcmp(s->state, "same") ? UI_C(OK) : UI_C(TEXT2));
        ui_set_size_text(s->bytes, size, sizeof size);
        cell(r, size, 80, UI_C(TEXT2));
        lv_obj_t *b = ui_set_button(p->s, r, LV_SYMBOL_DOWNLOAD, !strcmp(s->state, "same") ? _("Again") : _("Download"));
        lv_obj_set_user_data(b, (void *)(intptr_t)i);
        lv_obj_add_event_cb(b, download_cb, LV_EVENT_CLICKED, p);
        if (busy || !st->install_dir[0]) lv_obj_add_state(b, LV_STATE_DISABLED);
        else if (strcmp(s->state, "same")) ui_btn_accent(b);
    }
    if (master) ui_set_note(sec, _("* From master (unreleased): in no release of nvtnpu-models yet."), UI_C(TEXT2));
}

/* The face networks: each one's state here and where the catalogue offers it. */
static void faces_build(models_t *p, lv_obj_t *sec)
{
    const ui_models_st_t *st = &p->st;
    static const struct {
        const char *kind, *name, *what;
    } k[UI_MODEL_FACES] = { { "face", "yunet-160x160", N_("Face detection") }, { "face_embed", "sface-112", N_("Face search") } };
    lv_obj_t *tb = column(sec);
    lv_obj_set_style_pad_row(tb, 0, 0);
    lv_obj_t *h = trow(tb, 1);
    cell(h, _("Face models"), 190, UI_C(TEXT2));
    cell(h, _("For"), 140, UI_C(TEXT2));
    cell(h, _("Offered"), 140, UI_C(TEXT2));
    cell(h, _("Here"), 120, UI_C(TEXT2));
    cell(h, _("Size"), 80, UI_C(TEXT2));
    int busy = !strcmp(st->dl_state, "downloading");
    for (int f = 0; f < UI_MODEL_FACES; ++f) {
        const ui_model_set_t *in = NULL, *of = NULL;
        int ii = -1, oi = -1;
        for (int i = 0; i < st->n_faces && !in; ++i)
            if (!strcmp(st->faces[i].kind, k[f].kind)) in = &st->faces[ii = i];
        for (int i = 0; i < st->n_offers && !of; ++i)
            if (!strcmp(st->offers[i].kind, k[f].kind)) of = &st->offers[oi = i];
        lv_obj_t *r = trow(tb, 0);
        char src[64], size[24];
        cell(r, in ? in->name : of ? of->name : k[f].name, 190, in ? UI_C(TEXT) : UI_C(TEXT2));
        cell(r, k[f].what, 140, UI_C(TEXT));
        if (of && of->unreleased) snprintf(src, sizeof src, _("master (unreleased)"));
        else if (of) snprintf(src, sizeof src, _("release %s"), of->release);
        else snprintf(src, sizeof src, "%s", !st->checked ? "-" : st->check_error[0] ? _("not known") : _("not published yet"));
        cell(r, src, 140, of && of->unreleased ? UI_C(WARN) : UI_C(TEXT2));
        cell(r, in ? where_text(in->where) : "-", 120, in ? UI_C(OK) : UI_C(TEXT2));
        if (in || of) ui_set_size_text(in ? in->bytes : of->bytes, size, sizeof size);
        else snprintf(size, sizeof size, "-");
        cell(r, size, 80, UI_C(TEXT2));
        if (of) {
            int same = !strcmp(of->state, "same");
            lv_obj_t *b = ui_set_button(p->s, r, LV_SYMBOL_DOWNLOAD, same ? _("Again") : _("Download"));
            lv_obj_set_user_data(b, (void *)(intptr_t)oi);
            lv_obj_add_event_cb(b, download_cb, LV_EVENT_CLICKED, p);
            if (busy || !st->install_dir[0]) lv_obj_add_state(b, LV_STATE_DISABLED);
            else if (!same) ui_btn_accent(b);
        }
        if (in && in->removable) {
            lv_obj_t *b = ui_set_button(p->s, r, LV_SYMBOL_TRASH, _("Remove"));
            lv_obj_set_user_data(b, (void *)(intptr_t)(FACE_BASE + ii));
            lv_obj_add_event_cb(b, remove_cb, LV_EVENT_CLICKED, p);
        }
    }
}

static void download_build(models_t *p, lv_obj_t *sec)
{
    const ui_models_st_t *st = &p->st;
    if (!strcmp(st->dl_state, "idle")) return;
    char t[400];
    if (!strcmp(st->dl_state, "downloading")) {
        lv_obj_t *track = lv_obj_create(sec);
        ui_plain(track);
        lv_obj_set_size(track, LV_PCT(100), 14);
        lv_obj_set_style_bg_color(track, UI_C(PANEL2), 0);
        lv_obj_set_style_bg_opa(track, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(track, 4, 0);
        lv_obj_remove_flag(track, LV_OBJ_FLAG_SCROLLABLE);
        p->fill = lv_obj_create(track);
        ui_plain(p->fill);
        lv_obj_set_size(p->fill, LV_PCT(st->dl_percent), LV_PCT(100));
        lv_obj_set_style_bg_color(p->fill, UI_C(OK), 0);
        lv_obj_set_style_bg_opa(p->fill, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(p->fill, 4, 0);
        lv_obj_t *hb = ui_set_hbox(sec);
        p->prog = ui_label(hb, "", VG_FONT_MD_LV, UI_C(TEXT2));
        lv_obj_t *c = ui_set_button(p->s, hb, LV_SYMBOL_CLOSE, _("Cancel"));
        lv_obj_add_event_cb(c, cancel_cb, LV_EVENT_CLICKED, p);
        return;
    }
    int ok = !strcmp(st->dl_state, "done");
    snprintf(t, sizeof t, "%s%s %s: %s", ok ? LV_SYMBOL_OK : LV_SYMBOL_WARNING, ok ? "" : " ", st->dl_id, st->dl_msg);
    ui_set_note(sec, t, ok ? UI_C(OK) : !strcmp(st->dl_state, "failed") ? UI_C(WARN) : UI_C(TEXT2));
}

static void build(models_t *p)
{
    lv_obj_clean(p->body);
    p->fill = p->prog = NULL;
    const ui_models_st_t *st = &p->st;
    char t[400], free_t[24];
    if (st->install_dir[0]) {
        ui_set_size_text(st->free_bytes, free_t, sizeof free_t);
        snprintf(t, sizeof t, _("Downloads go to %s (%s), %s free."), st->install_dir,
                 !strcmp(st->install_kind, "custom") ? _("your directory") : _("the recording disk"), free_t);
        ui_set_note(p->body, t, UI_C(TEXT2));
    } else {
        snprintf(t, sizeof t, _(LV_SYMBOL_WARNING "  Nowhere to download to: %s"), st->install_error);
        ui_set_note(p->body, t, UI_C(WARN));
    }
    int there = 0;
    for (int i = 0; i < st->n_installed; ++i) there |= st->installed[i].selected && st->installed[i].complete;
    if (st->plates[0]) {
        /* not there: the whole sets that are, to Use one of instead */
        char others[200] = "";
        for (int i = 0, n = 0; !there && i < st->n_installed; ++i) {
            if (!st->installed[i].complete) continue;
            size_t l = strlen(others);
            snprintf(others + l, sizeof others - l, "%s%.47s", n++ ? ", " : "", st->installed[i].name);
        }
        snprintf(t, sizeof t, _("%s%s is the plate model set in use%s.%s%s%s"), there ? "" : LV_SYMBOL_WARNING "  ",
                 st->plates, there ? (st->engine_plates ? _(", read by the engine now") : "") : _(", but it is not installed"),
                 others[0] ? _(" Installed: ") : "", others, others[0] ? _(" (Use, below).") : "");
        ui_set_note(p->body, t, there ? UI_C(TEXT) : UI_C(WARN));
    }
    /* a set there and still no plates read: the board's reason (memory,
     * the networks refused), not a model to download */
    if (st->engine && !st->engine_plates && st->plates_why[0] && st->n_installed && (there || !st->plates[0])) {
        snprintf(t, sizeof t, _(LV_SYMBOL_WARNING "  The recorder does not read plates: %s."), ui_tm(st->plates_why));
        ui_set_note(p->body, t, UI_C(WARN));
    }
    installed_build(p, p->body);
    offers_build(p, p->body);
    faces_build(p, p->body);
    download_build(p, p->body);
    if (p->prog) refresh(p);
}

void *ui_models_open(ui_set_t *s, lv_obj_t *pane)
{
    if (!MD()) return NULL;
    models_t *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->s = s;
    MD()->status(&p->st);
    lv_obj_t *sec = ui_set_section(pane, _("Plate models"));
    lv_obj_set_style_pad_row(sec, VG_SPACE_SM, 0);
    lv_obj_t *box = ui_set_row(sec, _("Models directory"), NULL);
    lv_obj_t *hb = ui_set_hbox(box);
    p->path_ta = ui_set_text(s, hb, p->st.path, 159, 420);
    lv_textarea_set_placeholder_text(p->path_ta, _("the recording disk's vigil-models"));
    lv_obj_t *ap = ui_set_button(s, hb, LV_SYMBOL_OK, _("Apply"));
    lv_obj_add_event_cb(ap, apply_cb, LV_EVENT_CLICKED, p);
    p->body = column(sec);
    signature(&p->st, p->sig, sizeof p->sig);
    build(p);
    ui_set_note(pane, _("The licence-plate networks are too big for the firmware's flash: they live on the recording "
                      "disk (vigil-models), or in a directory of your own such as a mounted NFS share, looked in "
                      "first. Download takes a set or a face model from OpenIPC/nvtnpu-models' releases (one no "
                      "release has yet, from its master), each file checked against its size and sha256; one "
                      "stopped half way continues where it was."),
                UI_C(TEXT2));
    p->timer = lv_timer_create(tick, TICK_MS, p);
    return p;
}

void ui_models_close(void *st)
{
    models_t *p = st;
    if (!p) return;
    lv_timer_delete(p->timer);
    /* the question is this page's: it goes with it */
    if (p->asking) ui_popup_close();
    free(p);
}
