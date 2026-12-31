/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_set_display.c — Display: the output resolution, and what the live
 * view draws over the video (the clock, the camera names, the status
 * icons), from vigil.yaml's `display` section (docs/ui.md).
 *
 * Output: "Auto" (the monitor's own mode, or the board's default without
 * one: ui_model_t.out_auto) and the board's modes (out_modes). Save
 * switches to the one chosen at once and asks "Keep this resolution?";
 * without an answer within KEEP_SECS, or with Undo, Esc or a click
 * outside, the old mode comes back, so a monitor that cannot show the new
 * one gets its picture back by itself. Only a kept mode is saved
 * (display.output: the mode, or "auto"); Auto that changes nothing on the
 * output is saved at once, as is a mode the board takes only when it
 * starts again (out_set's 1: Novatek's of another size than the planes').
 *
 * Below it the UI's size (display.ui_scale: 100, 90, 80, 70 %), saved
 * at once, the UI then made again at that size (ui_app_rescale) and this
 * page opened again; where the board has the choice (ui_model_t.ui_depth),
 * the UI's colours (display.ui_format: 32 or 16 bits a pixel), saved at
 * once and in force after a reboot. Then, where the board has them (ui_model_t.out_adj_caps):
 * the picture preset, the margins (overscan) and the volume (in the Output
 * section: HDMI and the line out at once), each put in
 * force as it changes (a slider while it is dragged) and saved at once (a
 * slider when it is let go), without the page's Save.
 *
 * OSD: what the live view draws over the video, on one page that scrolls,
 * a section each: Clock, Camera names, Status icons, Video, Tiles.
 * Drop-downs of display.* (and the clock's format, ui.date_format and
 * ui.time_format, which System -> General also sets) and switches
 * (display.rec_icon, alarm_icons, tile_dividers, alert_frame); one Save
 * for the page, one write per section changed (display, ui). The live
 * view follows a save at once.
 *
 * AI Events: whether the live view has that bar (live.ai_events), and what
 * it may show: cameras, kinds, how close repeats are one entry
 * (ai_feed.*, the web's bar too). */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "icons.h"
#include "ui_ai_pic.h"
#include "ui_feed.h"
#include "ui_i18n.h"
#include "ui_settings.h"
#include "ui_theme.h"

#define KEEP_SECS 15

/* ---- saving fields of an object section ------------------------------------------- */

#define SEC_FIELDS_MAX 32

/* Section `key` with the fields in `keys` set to `vals` (n of them), the
 * others as stored. 0, or -1 with a toast. */
static int save_fields(const char *key, const char *const *keys, const char *const *vals, int n)
{
    int sec = ui_set_section_index(key);
    if (sec < 0) return -1;
    const ui_section_t *u = &ui_model()->sections[sec];
    if (u->n_fields > SEC_FIELDS_MAX) {         /* the section outgrew this page: save nothing */
        ui_toast(UI_TOAST_BAD, _("Not saved: %s has more than %d settings"), key, SEC_FIELDS_MAX);
        return -1;
    }
    static char buf[SEC_FIELDS_MAX][192];       /* this thread's alone, large */
    const char *v[SEC_FIELDS_MAX];
    unsigned gen = ui_model()->config_generation ? ui_model()->config_generation() : 0;
    for (int f = 0; f < u->n_fields && f < SEC_FIELDS_MAX; ++f) {
        ui_model()->get_value(sec, -1, f, buf[f], sizeof buf[f]);
        for (int k = 0; k < n; ++k)
            if (!strcmp(u->fields[f].key, keys[k])) snprintf(buf[f], sizeof buf[f], "%s", vals[k]);
        v[f] = buf[f];
    }
    ui_errors_t errs;
    memset(&errs, 0, sizeof errs);
    ui_save_rc_t rc = ui_model()->save(sec, 1, v, NULL, gen, &errs);
    if (rc == UI_SAVE_OK || rc == UI_SAVE_UNSYNCED) return 0;
    ui_toast(UI_TOAST_BAD, _("Not saved: %s"), errs.n ? ui_tm(errs.e[0].msg) : _("the settings changed meanwhile"));
    return -1;
}

static void stored(const char *sec_key, const char *key, char *out, size_t cap)
{
    out[0] = 0;
    int sec = ui_set_section_index(sec_key);
    if (sec < 0) return;
    const ui_section_t *u = &ui_model()->sections[sec];
    for (int f = 0; f < u->n_fields; ++f)
        if (!strcmp(u->fields[f].key, key)) ui_model()->get_value(sec, -1, f, out, cap);
}

static int dd_sel(lv_obj_t *d) { return (int)lv_dropdown_get_selected(d); }

static void adj_open(ui_set_t *s, lv_obj_t *pane, lv_obj_t *out_sect);

/* ---- Output --------------------------------------------------------------------------- */

typedef struct {
    ui_set_t *s;
    ui_mode_t modes[UI_MODES_MAX];
    int       n;
    int       autos;                    /* 1: the list starts with "Auto" (out_auto) */
    int       cur;                      /* the list's entry in force (-1: none of them) */
    lv_obj_t *dd, *now;
} out_t;

static out_t *g_out;                    /* the sub-page while it is open */

/* The question outlives the sub-page: the user may not get to see either. */
static struct {
    ui_mode_t   old, now;
    int         autom;                  /* Keep saves "auto", not `now` */
    uint32_t    since;
    lv_timer_t *timer;
    lv_obj_t   *label;
} g_keep;

static void mode_text(const ui_mode_t *m, char *out, size_t cap)
{
    snprintf(out, cap, _("%d x %d, %d Hz"), m->w, m->h, m->hz);
}

static int same_mode(const ui_mode_t *a, const ui_mode_t *b)
{
    return a->w == b->w && a->h == b->h && a->hz == b->hz;
}

static void out_load(out_t *o)
{
    ui_mode_t cur;
    ui_model()->out_mode(&cur);
    char v[24];
    stored("display", "output", v, sizeof v);
    o->cur = -1;
    if (o->autos && !strcmp(v, "auto")) o->cur = 0;
    /* a mode saved for the next start (out_set's 1), else the one in use */
    unsigned sw, sh, shz;
    if (o->cur < 0 && sscanf(v, "%ux%u@%u", &sw, &sh, &shz) == 3)
        for (int i = 0; i < o->n && o->cur < 0; ++i)
            if (o->modes[i].w == (int)sw && o->modes[i].h == (int)sh && o->modes[i].hz == (int)shz &&
                (o->modes[i].w != cur.w || o->modes[i].h != cur.h))
                o->cur = o->autos + i;
    for (int i = 0; i < o->n && o->cur < 0; ++i)
        if (same_mode(&o->modes[i], &cur)) o->cur = o->autos + i;
    if (o->dd && o->cur >= 0) lv_dropdown_set_selected(o->dd, (uint32_t)o->cur);
    if (o->now) {
        char t[48];
        mode_text(&cur, t, sizeof t);
        lv_label_set_text(o->now, cur.w ? t : "-");
    }
}

static void keep_end(int keep)
{
    if (!g_keep.timer) return;
    lv_timer_delete(g_keep.timer);
    g_keep.timer = NULL;
    lv_obj_t *label = g_keep.label;
    g_keep.label = NULL;
    char t[48];
    if (keep) {
        char key[24];
        snprintf(key, sizeof key, "%dx%d@%d", g_keep.now.w, g_keep.now.h, g_keep.now.hz);
        if (g_keep.autom) snprintf(key, sizeof key, _("auto"));
        const char *k = "output", *v = key;
        mode_text(&g_keep.now, t, sizeof t);
        if (save_fields("display", &k, &v, 1) == 0) ui_toast(UI_TOAST_OK, _("Resolution %s kept"), t);
    } else {
        mode_text(&g_keep.old, t, sizeof t);
        if (ui_model()->out_set(&g_keep.old) < 0) ui_toast(UI_TOAST_BAD, _("Could not go back to %s"), t);
        else ui_toast(UI_TOAST_WARN, _("Back to %s"), t);
    }
    if (label) ui_popup_close();
    if (g_out) out_load(g_out);
}

static void keep_tick(lv_timer_t *t)
{
    (void)t;
    int left = KEEP_SECS - (int)(lv_tick_elaps(g_keep.since) / 1000);
    if (left <= 0) {
        keep_end(0);
        return;
    }
    if (g_keep.label) lv_label_set_text_fmt(g_keep.label, _("Going back to the old resolution in %d s."), left);
}

static void keep_cb(lv_event_t *e) { keep_end((int)(intptr_t)lv_event_get_user_data(e)); }

/* The popup went without an answer (Esc, the right button, a click
 * outside it, a logout): the old mode, now. */
static void keep_gone_cb(lv_event_t *e)
{
    (void)e;
    g_keep.label = NULL;
    if (g_keep.timer) keep_end(0);
}

static void keep_ask(void)
{
    lv_obj_t *p = ui_popup_open(NULL, 560);
    if (!p) return;
    lv_obj_set_style_pad_all(p, VG_SPACE_LG, 0);
    lv_obj_set_style_pad_row(p, VG_SPACE_MD, 0);
    lv_obj_set_style_border_color(p, UI_C(ACCENT), 0);
    char t[48], q[96];
    mode_text(&g_keep.now, t, sizeof t);
    snprintf(q, sizeof q, _("Keep this resolution (%s)?"), t);
    ui_label(p, q, VG_FONT_LG_LV, UI_C(TEXT));
    g_keep.label = ui_label(p, "", VG_FONT_MD_LV, UI_C(TEXT2));
    lv_obj_t *row = ui_set_hbox(p);
    lv_obj_t *undo = ui_btn(row, LV_SYMBOL_REFRESH, TR(S_UNDO));
    lv_obj_add_event_cb(undo, keep_cb, LV_EVENT_CLICKED, (void *)0);
    lv_obj_t *keep = ui_btn(row, LV_SYMBOL_OK, TR(S_KEEP));
    ui_btn_accent(keep);
    lv_obj_add_event_cb(keep, keep_cb, LV_EVENT_CLICKED, (void *)1);
    lv_obj_add_event_cb(p, keep_gone_cb, LV_EVENT_DELETE, NULL);
    ui_popup_place(NULL);
    /* Enter at once keeps nothing: the user has to see the picture to keep it. */
    ui_popup_focus(row, undo, LV_GRIDNAV_CTRL_NONE);
    keep_tick(NULL);
}

/* ---- Output: the UI's size (display.ui_scale: saved and in force at once) ------------ */

static lv_obj_t *g_size_dd;             /* while the Output sub-page is open */

static void size_deleted_cb(lv_event_t *e)
{
    if (g_size_dd == lv_event_get_target(e)) g_size_dd = NULL;
}

/* Back on this page after the UI was made again at the new size, on the
 * same drop-down. */
static void size_reopen(void)
{
    ui_display_open_at(UI_DISPLAY_OUTPUT);
    if (g_size_dd && ui_keyboard_in_use()) lv_group_focus_obj(g_size_dd);
}

static void size_cb(lv_event_t *e)
{
    lv_obj_t *dd = lv_event_get_target(e);
    int sel = dd_sel(dd);
    if (sel < 0 || sel >= UI_SCALES || ui_scales[sel] == ui_scale_pct) return;
    char v[8];
    snprintf(v, sizeof v, "%d", ui_scales[sel]);
    const char *k = "ui_scale", *vp = v;
    if (save_fields("display", &k, &vp, 1) < 0) {
        for (int i = 0; i < UI_SCALES; ++i)
            if (ui_scales[i] == ui_scale_pct) lv_dropdown_set_selected(dd, (uint32_t)i);
        return;
    }
    ui_app_rescale(size_reopen);
}

/* ---- Output: the UI's colours (display.ui_format: saved at once, in force after a reboot) ---- */

static const char *const k_fmt_keys[] = { "argb8888", "argb1555" };
#define FMT_OPTS "ARGB8888 (32 bits)\nARGB1555 (16 bits)"

static int fmt_index(const char *v) { return !strcmp(v, k_fmt_keys[1]); }

/* The note under the drop-down: shown while the saved one is not in force. */
static void fmt_note(lv_obj_t *note, int pending)
{
    if (pending) lv_obj_remove_flag(note, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(note, LV_OBJ_FLAG_HIDDEN);
}

static void fmt_cb(lv_event_t *e)
{
    lv_obj_t *dd = lv_event_get_target(e);
    lv_obj_t *note = lv_event_get_user_data(e);
    int sel = dd_sel(dd);
    char v[16];
    stored("display", "ui_format", v, sizeof v);
    int now = ui_model()->ui_depth() == 16;
    if (sel < 0 || sel > 1) return;
    if (sel == fmt_index(v)) {                  /* saved already (the web's, meanwhile): the note as it is */
        if (note) fmt_note(note, sel != now);
        return;
    }
    const char *k = "ui_format", *vp = k_fmt_keys[sel];
    if (save_fields("display", &k, &vp, 1) < 0) {
        lv_dropdown_set_selected(dd, (uint32_t)fmt_index(v));
        return;
    }
    if (note) fmt_note(note, sel != now);
    ui_toast(UI_TOAST_OK, sel == now ? _("UI colours: %s") : _("UI colours: %s, in force after a reboot"),
             sel ? _("ARGB1555") : _("ARGB8888"));
}

static void fmt_open(ui_set_t *s, lv_obj_t *sect)
{
    const ui_model_t *m = ui_model();
    int bits = m->ui_depth ? m->ui_depth() : 0;
    if (bits <= 0) return;
    char v[16];
    stored("display", "ui_format", v, sizeof v);
    lv_obj_t *box = ui_set_row(sect, _("UI colours"),
                               _("ARGB8888: smooth edges and see-through shades over the video. ARGB1555: half "
                               "the display's memory reads for the UI (about 200 MB/s less at 1080p60) and 4 MB "
                               "less video memory, for a picture that tears or drops out under load; the UI is "
                               "opaque or a hole over the video, text edges are harder and colours dithered. "
                               "In force after a reboot."));
    lv_obj_t *dd = ui_set_dropdown(s, box, FMT_OPTS, fmt_index(v), 320);
    lv_obj_t *note = ui_set_note(box, _("In force after a reboot."), UI_C(WARN));
    fmt_note(note, fmt_index(v) != (bits == 16));
    lv_obj_add_event_cb(dd, fmt_cb, LV_EVENT_VALUE_CHANGED, note);
}

static void size_open(ui_set_t *s, lv_obj_t *pane)
{
    lv_obj_t *sect = ui_set_section(pane, _("Menus"));
    lv_obj_t *box = ui_set_row(sect, _("UI size"),
                               _("The menus, panels, buttons and text on this screen; smaller leaves more of it "
                               "to the video. In force at once. The web interface keeps its own size."));
    char opts[UI_SCALES * 8] = "";
    int sel = 0;
    for (int i = 0; i < UI_SCALES; ++i) {
        size_t l = strlen(opts);
        snprintf(opts + l, sizeof opts - l, "%s%d %%", i ? "\n" : "", ui_scales[i]);
        if (ui_scales[i] == ui_scale_pct) sel = i;
    }
    g_size_dd = ui_set_dropdown(s, box, opts, sel, 320);
    lv_obj_add_event_cb(g_size_dd, size_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(g_size_dd, size_deleted_cb, LV_EVENT_DELETE, NULL);
    fmt_open(s, sect);
}

static void *out_open(ui_set_t *s, lv_obj_t *pane)
{
    const ui_model_t *m = ui_model();
    out_t *o = calloc(1, sizeof *o);
    if (!o) return NULL;
    o->s = s;
    o->n = m->out_modes && m->out_mode && m->out_set ? m->out_modes(o->modes, UI_MODES_MAX) : 0;
    ui_mode_t am;
    int mon = 0;
    o->autos = o->n > 1 && m->out_auto;
    if (o->autos) mon = m->out_auto(&am);
    lv_obj_t *sect = ui_set_section(pane, _("Output"));
    ui_mode_t cur = { 0, 0, 0 };
    if (m->out_mode) m->out_mode(&cur);
    char t[48];
    mode_text(&cur, t, sizeof t);
    o->now = ui_set_info(sect, _("In use"), cur.w ? t : "-");
    if (o->n > 1) {
        char opts[(UI_MODES_MAX + 1) * 24] = "";
        if (o->autos) {
            mode_text(&am, t, sizeof t);
            snprintf(opts, sizeof opts, _("Auto (%s)"), t);
        }
        for (int i = 0; i < o->n; ++i) {
            mode_text(&o->modes[i], t, sizeof t);
            size_t l = strlen(opts);
            snprintf(opts + l, sizeof opts - l, "%s%s", l ? "\n" : "", t);
        }
        lv_obj_t *box = ui_set_row(sect, _("Resolution"),
                                   !o->autos ? _("HDMI and VGA. After Save the new one has to be kept within 15 s, "
                                               "or the old one comes back by itself.")
                                   : mon ? _("HDMI and VGA. Auto: the monitor's own. After Save the new one has "
                                           "to be kept within 15 s, or the old one comes back by itself.")
                                         : _("HDMI and VGA. Auto: the monitor did not say its own, so the board's "
                                           "default. After Save the new one has to be kept within 15 s, or "
                                           "the old one comes back by itself."));
        o->dd = ui_set_dropdown(s, box, opts, 0, 320);
        ui_set_note(pane,
                    _("The menus keep their layout and are scaled to the output, stretched on a 4:3 or "
                    "5:4 monitor; the video is shown at the output's own resolution."),
                    UI_C(TEXT2));
    } else {
        ui_set_hide_actions(s);
        ui_set_note(pane, o->n ? _("This board's output has one resolution.") : _("This board has no display output."),
                    UI_C(TEXT2));
    }
    size_open(s, pane);
    adj_open(s, pane, sect);
    g_out = o;
    out_load(o);
    return o;
}

static int out_dirty(void *st)
{
    out_t *o = st;
    return o && o->dd && dd_sel(o->dd) != o->cur;
}

static int out_save(void *st)
{
    out_t *o = st;
    if (!o || !o->dd || g_keep.timer) return -1;
    int sel = dd_sel(o->dd);
    if (sel == o->cur || sel < 0 || sel >= o->autos + o->n) return 0;
    ui_model()->out_mode(&g_keep.old);
    g_keep.autom = o->autos && sel == 0;
    char t[48];
    if (g_keep.autom) ui_model()->out_auto(&g_keep.now);
    else g_keep.now = o->modes[sel - o->autos];
    /* nothing to see (Auto at the mode in use, or the mode in use instead
     * of one saved for the next boot): saved at once */
    int pending = o->cur >= o->autos && !same_mode(&o->modes[o->cur - o->autos], &g_keep.old);
    if (same_mode(&g_keep.now, &g_keep.old) && (g_keep.autom || pending)) {
        char key[24];
        snprintf(key, sizeof key, "%dx%d@%d", g_keep.now.w, g_keep.now.h, g_keep.now.hz);
        if (g_keep.autom) snprintf(key, sizeof key, _("auto"));
        const char *k = "output", *v = key;
        mode_text(&g_keep.now, t, sizeof t);
        if (save_fields("display", &k, &v, 1) == 0)
            ui_toast(UI_TOAST_OK, g_keep.autom ? _("Resolution: auto (%s)") : _("Resolution %s"), t);
        out_load(o);
        return 0;
    }
    mode_text(&g_keep.now, t, sizeof t);
    int rc = ui_model()->out_set(&g_keep.now);
    if (rc < 0) {
        ui_toast(UI_TOAST_BAD, _("The output did not take %s"), t);
        out_load(o);
        return -1;
    }
    if (rc > 0) {
        /* taken only when the board starts again: nothing to look at now, so
         * saved at once, and the output stays as it is until then */
        char key[24];
        snprintf(key, sizeof key, "%dx%d@%d", g_keep.now.w, g_keep.now.h, g_keep.now.hz);
        if (g_keep.autom) snprintf(key, sizeof key, _("auto"));    /* Auto stays Auto */
        const char *k = "output", *v = key;
        if (save_fields("display", &k, &v, 1) == 0)
            ui_toast(UI_TOAST_OK, _("Resolution %s%s saved: in force after a reboot"), g_keep.autom ? _("auto, ") : "", t);
        out_load(o);
        return 0;
    }
    g_keep.since = lv_tick_get();
    g_keep.timer = lv_timer_create(keep_tick, 250, NULL);
    out_load(o);
    keep_ask();
    return 0;
}

static void out_cancel(void *st)
{
    if (st) out_load(st);
}

static void out_close(void *st)
{
    if (g_out == st) g_out = NULL;
    free(st);
}

/* ---- Output: picture, margins, HDMI sound (in force as they change, saved at once) ---- */

#define MARGIN_MAX 10                   /* display.margin_*: % (OVERSCAN_MAX_PCT) */
static const char *const k_margin_keys[4] = { "margin_top", "margin_bottom", "margin_left", "margin_right" };
static const char *const k_margin_names[4] = { N_("Top"), N_("Bottom"), N_("Left"), N_("Right") };
static const char *const k_picture_keys[] = { "standard", "bright", "soft", "vivid" };
static const char *const k_tv_keys[] = { "off", "pal", "ntsc" };
#define N_TV 3
#define N_PICTURES 4

typedef struct {
    lv_obj_t *margin[4], *margin_val[4];
    int       margin0[4];               /* as stored */
    lv_obj_t *picture;
    int       picture0;
    lv_obj_t *tv, *tv_margin, *tv_margin_val;   /* the TV output's standard and margin */
    int       tv0, tv_margin0;          /* as stored */
    lv_obj_t *volume, *volume_val;      /* HDMI and the line out at once; 0 is silent */
    int       volume0, mute0;           /* as stored (display.hdmi_mute: cleared by a change) */
} adj_t;

static adj_t *g_adj;                    /* while the Output sub-page is open */

static int stored_int(const char *key, int def)
{
    char v[16];
    stored("display", key, v, sizeof v);
    return *v ? atoi(v) : def;
}

static void adj_label(lv_obj_t *l, int v, const char *unit)
{
    if (l) lv_label_set_text_fmt(l, "%d%s", v, unit);
}

static void adj_load(adj_t *a)
{
    for (int i = 0; i < 4 && a->margin[0]; ++i) {
        a->margin0[i] = stored_int(k_margin_keys[i], 0);
        lv_slider_set_value(a->margin[i], a->margin0[i], LV_ANIM_OFF);
        adj_label(a->margin_val[i], a->margin0[i], " %");
    }
    if (a->picture) {
        char v[16];
        stored("display", "picture", v, sizeof v);
        a->picture0 = 0;
        for (int k = 0; k < N_PICTURES; ++k)
            if (!strcmp(v, k_picture_keys[k])) a->picture0 = k;
        lv_dropdown_set_selected(a->picture, (uint32_t)a->picture0);
    }
    if (a->tv) {
        char v[16];
        stored("display", "tv_standard", v, sizeof v);
        a->tv0 = 0;                     /* off, the default */
        for (int k = 0; k < N_TV; ++k)
            if (!strcmp(v, k_tv_keys[k])) a->tv0 = k;
        lv_dropdown_set_selected(a->tv, (uint32_t)a->tv0);
        a->tv_margin0 = stored_int("tv_margin", 0);
        lv_slider_set_value(a->tv_margin, a->tv_margin0, LV_ANIM_OFF);
        adj_label(a->tv_margin_val, a->tv_margin0, " %");
    }
    if (a->volume) {
        a->volume0 = stored_int("hdmi_volume", 80);
        char v[16];
        stored("display", "hdmi_mute", v, sizeof v);
        a->mute0 = !strcmp(v, "1");
        /* An old mute shows as 0, what is heard. */
        lv_slider_set_value(a->volume, a->mute0 ? 0 : a->volume0, LV_ANIM_OFF);
        adj_label(a->volume_val, a->mute0 ? 0 : a->volume0, "");
    }
}

/* What the page shows, in force (not saved). */
static void adj_preview_margins(const adj_t *a)
{
    if (ui_model()->out_margins)
        ui_model()->out_margins(lv_slider_get_value(a->margin[0]), lv_slider_get_value(a->margin[1]),
                                lv_slider_get_value(a->margin[2]), lv_slider_get_value(a->margin[3]));
}

static void adj_preview_volume(const adj_t *a)
{
    if (ui_model()->out_volume)
        ui_model()->out_volume(lv_slider_get_value(a->volume), 0);
}

/* The stored values back in force and on the page (a save that failed). */
static void adj_revert(adj_t *a)
{
    adj_load(a);
    if (a->margin[0]) adj_preview_margins(a);
    if (a->picture && ui_model()->out_picture) ui_model()->out_picture(k_picture_keys[a->picture0]);
    if (a->volume) adj_preview_volume(a);
    if (a->tv && ui_model()->out_tv) ui_model()->out_tv(k_tv_keys[a->tv0], a->tv_margin0);
}

static void margins_save(adj_t *a)
{
    char buf[4][8];
    const char *vals[4];
    int changed = 0;
    for (int i = 0; i < 4; ++i) {
        int v = lv_slider_get_value(a->margin[i]);
        changed |= v != a->margin0[i];
        snprintf(buf[i], sizeof buf[i], "%d", v);
        vals[i] = buf[i];
    }
    if (!changed) return;
    if (save_fields("display", k_margin_keys, vals, 4) < 0) adj_revert(a);
    else for (int i = 0; i < 4; ++i) a->margin0[i] = lv_slider_get_value(a->margin[i]);
}

static void volume_save(adj_t *a)
{
    int v = lv_slider_get_value(a->volume), m = 0;
    if (v == a->volume0 && m == a->mute0) return;
    char vb[8];
    snprintf(vb, sizeof vb, "%d", v);
    const char *keys[2] = { "hdmi_volume", "hdmi_mute" }, *vals[2] = { vb, m ? "1" : "0" };
    if (save_fields("display", keys, vals, 2) < 0) {
        adj_revert(a);
        return;
    }
    a->volume0 = v;
    a->mute0 = m;
}

/* A slider moved: in force now; saved now from the keyboard, when it is
 * let go from the mouse (released, or dragged off). */
static void margin_cb(lv_event_t *e)
{
    adj_t *a = g_adj;
    if (!a) return;
    lv_obj_t *sl = lv_event_get_target(e);
    if (lv_event_get_code(e) == LV_EVENT_VALUE_CHANGED) {
        for (int i = 0; i < 4; ++i) adj_label(a->margin_val[i], lv_slider_get_value(a->margin[i]), " %");
        adj_preview_margins(a);
        if (lv_obj_has_state(sl, LV_STATE_PRESSED)) return;
    }
    margins_save(a);
}

static void margins_reset_cb(lv_event_t *e)
{
    (void)e;
    adj_t *a = g_adj;
    if (!a) return;
    for (int i = 0; i < 4; ++i) {
        lv_slider_set_value(a->margin[i], 0, LV_ANIM_OFF);
        adj_label(a->margin_val[i], 0, " %");
    }
    adj_preview_margins(a);
    margins_save(a);
}

static void picture_cb(lv_event_t *e)
{
    (void)e;
    adj_t *a = g_adj;
    if (!a) return;
    int sel = dd_sel(a->picture);
    if (sel < 0 || sel >= N_PICTURES || sel == a->picture0) return;
    if (ui_model()->out_picture) ui_model()->out_picture(k_picture_keys[sel]);
    const char *k = "picture", *v = k_picture_keys[sel];
    if (save_fields("display", &k, &v, 1) < 0) adj_revert(a);
    else a->picture0 = sel;
}

/* The TV output's standard and margin: in force at once, saved together. */
static void tv_save(adj_t *a)
{
    int sel = dd_sel(a->tv), mg = lv_slider_get_value(a->tv_margin);
    if (sel < 0 || sel >= N_TV || (sel == a->tv0 && mg == a->tv_margin0)) return;
    char mb[8];
    snprintf(mb, sizeof mb, "%d", mg);
    const char *keys[2] = { "tv_standard", "tv_margin" }, *vals[2] = { k_tv_keys[sel], mb };
    if (save_fields("display", keys, vals, 2) < 0) {
        adj_revert(a);
        return;
    }
    a->tv0 = sel;
    a->tv_margin0 = mg;
}

static void tv_cb(lv_event_t *e)
{
    adj_t *a = g_adj;
    if (!a) return;
    lv_obj_t *t = lv_event_get_target(e);
    int sel = dd_sel(a->tv);
    if (lv_event_get_code(e) == LV_EVENT_VALUE_CHANGED) {
        adj_label(a->tv_margin_val, lv_slider_get_value(a->tv_margin), " %");
        if (ui_model()->out_tv && sel >= 0 && sel < N_TV)
            ui_model()->out_tv(k_tv_keys[sel], lv_slider_get_value(a->tv_margin));
        if (t == a->tv_margin && lv_obj_has_state(t, LV_STATE_PRESSED)) return;
    }
    tv_save(a);
}

static void volume_cb(lv_event_t *e)
{
    adj_t *a = g_adj;
    if (!a) return;
    lv_obj_t *t = lv_event_get_target(e);
    if (lv_event_get_code(e) == LV_EVENT_VALUE_CHANGED) {
        adj_label(a->volume_val, lv_slider_get_value(a->volume), "");
        adj_preview_volume(a);
        if (t == a->volume && lv_obj_has_state(t, LV_STATE_PRESSED)) return;
    }
    volume_save(a);
}

static void adj_deleted_cb(lv_event_t *e)
{
    adj_t *a = lv_event_get_user_data(e);
    if (g_adj == a) g_adj = NULL;
    free(a);
}

/* A slider 0..max with its value beside it, in `box`. */
static lv_obj_t *adj_slider(ui_set_t *s, lv_obj_t *box, int max, lv_obj_t **val, lv_event_cb_t cb)
{
    lv_obj_t *h = ui_set_hbox(box);
    lv_obj_set_height(h, VG_SIZE_BUTTON);            /* centred on the row's label, as a drop-down is */
    lv_obj_t *sl = lv_slider_create(h);
    lv_slider_set_range(sl, 0, max);
    lv_obj_set_width(sl, UI_PX(300));
    lv_obj_set_style_margin_hor(sl, VG_SPACE_MD, 0);
    ui_focus_style(sl);
    lv_group_add_obj(ui_set_group(s), sl);
    *val = ui_label(h, "", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_width(*val, UI_PX(64));
    lv_obj_add_event_cb(sl, cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(sl, cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(sl, cb, LV_EVENT_PRESS_LOST, NULL);
    return sl;
}

static void adj_open(ui_set_t *s, lv_obj_t *pane, lv_obj_t *out_sect)
{
    const ui_model_t *m = ui_model();
    unsigned caps = m->out_adj_caps ? m->out_adj_caps() : 0;
    if (!caps) return;
    adj_t *a = calloc(1, sizeof *a);
    if (!a) return;
    lv_obj_t *first = NULL;
    if (caps & UI_OUT_PICTURE) {
        lv_obj_t *sect = first = ui_set_section(pane, _("Picture"));
        lv_obj_t *box = ui_set_row(sect, _("Picture mode"),
                                   _("HDMI and VGA, at once. Standard: as the display starts. Bright: brighter, "
                                   "more contrast. Soft: less contrast, colour and sharpening. Vivid: "
                                   "stronger colour and contrast."));
        a->picture = ui_set_dropdown(s, box, _("Standard\nBright\nSoft\nVivid"), 0, 320);
        lv_obj_add_event_cb(a->picture, picture_cb, LV_EVENT_VALUE_CHANGED, NULL);
    }
    if (caps & UI_OUT_MARGINS) {
        lv_obj_t *sect = ui_set_section(pane, _("Margins (overscan)"));
        if (!first) first = sect;
        for (int i = 0; i < 4; ++i) {
            lv_obj_t *box = ui_set_row(sect, _(k_margin_names[i]), NULL);
            a->margin[i] = adj_slider(s, box, MARGIN_MAX, &a->margin_val[i], margin_cb);
        }
        lv_obj_t *box = ui_set_row(sect, "",
                                   _("For a TV that cuts off the edges of the picture: move each edge in until "
                                   "it shows whole. The video, the menus and the pointer all shrink into what "
                                   "is left, black around it; % of the output, so it holds at every resolution. "
                                   "Saved as you let go."));
        lv_obj_t *reset = ui_set_button(s, box, LV_SYMBOL_REFRESH, _("No margins"));
        lv_obj_add_event_cb(reset, margins_reset_cb, LV_EVENT_CLICKED, NULL);
    }
    if (caps & UI_OUT_TV) {
        lv_obj_t *sect = ui_set_section(pane, _("TV out (CVBS)"));
        if (!first) first = sect;
        lv_obj_t *box = ui_set_row(sect, _("Standard"),
                                   _("The composite output: the same picture as HDMI and VGA, menus and all, "
                                   "scaled to the TV. PAL: 720x576, 50 Hz; NTSC: 720x480, 60 Hz."));
        a->tv = ui_set_dropdown(s, box, _("Off\nPAL\nNTSC"), 0, 320);
        lv_obj_add_event_cb(a->tv, tv_cb, LV_EVENT_VALUE_CHANGED, NULL);
        box = ui_set_row(sect, _("Margin"),
                         _("For a TV that cuts off the edges: the picture shrinks by this much from every "
                         "edge, black around it. HDMI and VGA keep theirs. Saved as you let go."));
        a->tv_margin = adj_slider(s, box, MARGIN_MAX, &a->tv_margin_val, tv_cb);
    }
    if (caps & UI_OUT_AUDIO) {
        /* In the Output section: HDMI and the line out play together. */
        if (!first) first = out_sect;
        lv_obj_t *box = ui_set_row(out_sect, _("Volume"), NULL);
        a->volume = adj_slider(s, box, 100, &a->volume_val, volume_cb);
    }
    g_adj = a;
    lv_obj_add_event_cb(first, adj_deleted_cb, LV_EVENT_DELETE, a);
    adj_load(a);
}

/* ---- OSD: drop-downs and switches of display.* (and ui.*'s clock format) ---------- */

typedef struct {
    const char        *sec, *key;
    const char        *label, *help;
    const char *const *values;          /* as stored */
    const char *const *names;           /* as shown */
    int                n;
    int                sw;              /* a switch of a boolean: values k_bool, no names */
} drow_t;

#define DROWS_MAX 16

typedef struct {
    const drow_t *rows[DROWS_MAX];      /* k_osd's, in the page's order */
    int           n;
    lv_obj_t     *dd[DROWS_MAX];        /* a drop-down, or a switch (drow_t.sw) */
    int           sel0[DROWS_MAX];      /* what is stored */
} dpage_t;

/* A boolean as the model has it, by the switch's state. */
static const char *const k_bool[] = { "0", "1" };

static int row_sel(const dpage_t *d, int i)
{
    if (d->rows[i]->sw) return lv_obj_has_state(d->dd[i], LV_STATE_CHECKED);
    return dd_sel(d->dd[i]);
}

static void row_set(dpage_t *d, int i, int sel)
{
    if (!d->rows[i]->sw) lv_dropdown_set_selected(d->dd[i], (uint32_t)sel);
    else if (sel) lv_obj_add_state(d->dd[i], LV_STATE_CHECKED);
    else lv_obj_remove_state(d->dd[i], LV_STATE_CHECKED);
}

static const char *const k_pos_names[UI_N_POS] = { N_("Off"), N_("Top left"), N_("Top centre"), N_("Top right"), N_("Bottom left"),
                                                   N_("Bottom centre"), N_("Bottom right") };
static const char *const k_corner_keys[] = { "top-left", "top-right", "bottom-left", "bottom-right" };
static const char *const k_corner_names[] = { N_("Top left"), N_("Top right"), N_("Bottom left"), N_("Bottom right") };
static const char *const k_name_keys[] = { "auto", "off", "top-left", "top-right", "bottom-left", "bottom-right" };
static const char *const k_name_names[] = { N_("Auto"), N_("Off"), N_("Top left"), N_("Top right"), N_("Bottom left"), N_("Bottom right") };
static const char *const k_size_names[UI_N_SIZES] = { N_("Small"), N_("Medium"), N_("Large"), N_("Extra large") };
static const char *const k_bg_names[UI_N_BGS] = { N_("Outline"), N_("None"), N_("Box") };
static const char *const k_datefmts[] = { "YYYY-MM-DD", "DD.MM.YYYY", "MM/DD/YYYY" };
static const char *const k_timefmts[] = { "24h", "12h" };
static const char *const k_timefmt_names[] = { N_("24-hour"), N_("12-hour (AM/PM)") };

#define BG_HELP "Outline: a thin dark edge around the text, readable on any picture. None: the text alone. " \
                "Box: on a dark box."
#define SIZE_HELP "In the UI's font, Montserrat (the only one built in)."

static const drow_t k_clock_rows[] = {
    { "display", "clock_position", N_("Position"), N_("Off hides it. The navigation bar has its own."), ui_pos_keys,
      k_pos_names, UI_N_POS },
    { "display", "clock_size", N_("Size"), N_(SIZE_HELP), ui_size_keys, k_size_names, UI_N_SIZES },
    { "display", "clock_background", N_("Background"), N_(BG_HELP), ui_bg_keys, k_bg_names, UI_N_BGS },
    { "ui", "date_format", N_("Date"), N_("Also in System, General: the UI's dates everywhere."), k_datefmts, k_datefmts, 3 },
    { "ui", "time_format", N_("Time"), NULL, k_timefmts, k_timefmt_names, 2 },
};
static const drow_t k_name_rows[] = {
    { "display", "name_position", N_("Position"), N_("Auto: not where the camera draws its own name."), k_name_keys,
      k_name_names, 6 },
    { "display", "name_size", N_("Size"), N_(SIZE_HELP " A size smaller in small tiles."), ui_size_keys, k_size_names,
      UI_N_SIZES },
    { "display", "name_background", N_("Background"), N_(BG_HELP), ui_bg_keys, k_bg_names, UI_N_BGS },
};
/* A corner, no Off: REC and the events each have a switch. */
static const drow_t k_icon_rows[] = {
    { "display", "rec_icon", N_("REC"), N_("While the channel records."), k_bool, NULL, 2, 1 },
    { "display", "alarm_icons", N_("Alarms"),
      N_("The events the camera reports (motion, people, vehicles, line crossing, video loss, tamper, alarm "
      "input, ...), while they last."), k_bool, NULL, 2, 1 },
    { "display", "icons_position", N_("Position"),
      N_("The corner of each tile with REC and the camera's events; in the names' corner they go just above "
      "the name (below it at the top)."),
      k_corner_keys, k_corner_names, 4 },
    { "display", "icons_background", N_("Background"), N_(BG_HELP), ui_bg_keys, k_bg_names, UI_N_BGS },
};

static const char *const k_aspect_keys[] = { "fit", "stretch", "fill" };
static const char *const k_aspect_names[] = { N_("Fit (keep its shape)"), N_("Stretch to the tile"), N_("Fill (crop to the tile)") };
static const drow_t k_video_rows[] = {
    { "display", "video_aspect", N_("Video aspect"),
      N_("Stretch (the default, as recorders show it): the whole picture fills its tile, whatever its "
      "shape. Fit: each camera's picture keeps its shape in its tile and full screen, with black bars "
      "where the shapes differ; a sub-stream is shown at its main stream's shape. Fill: the picture "
      "keeps its shape and covers the whole tile, the part that overflows cut off (top and bottom of a "
      "4:3 camera in a 16:9 tile)."),
      k_aspect_keys, k_aspect_names, 3 },
};

static const drow_t k_tile_rows[] = {
    { "display", "tile_dividers", N_("Lines between tiles"),
      N_("A thin line around each tile. Off: the pictures touch."), k_bool, NULL, 2, 1 },
    { "display", "alert_frame", N_("Alarm frame"),
      N_("A red frame, blinking, inside the edge of a tile while its camera reports an event; none "
      "otherwise."), k_bool, NULL, 2, 1 },
};

#define N(a) (int)(sizeof(a) / sizeof((a)[0]))

/* OSD: every setting of what is drawn over the video on one page, a
 * section each, saved together. */
typedef struct {
    const char   *title;
    const drow_t *rows;
    int           n;
} dgroup_t;

static const dgroup_t k_osd[] = {
    { N_("Clock"), k_clock_rows, N(k_clock_rows) },
    { N_("Camera names"), k_name_rows, N(k_name_rows) },
    { N_("Status icons"), k_icon_rows, N(k_icon_rows) },
    { N_("Video"), k_video_rows, N(k_video_rows) },
    { N_("Tiles"), k_tile_rows, N(k_tile_rows) },
};
_Static_assert(N(k_clock_rows) + N(k_name_rows) + N(k_icon_rows) + N(k_video_rows) + N(k_tile_rows) <= DROWS_MAX,
               "the OSD page's rows fit dpage_t");

static void dpage_load(dpage_t *d)
{
    for (int i = 0; i < d->n; ++i) {
        char v[32];
        stored(d->rows[i]->sec, d->rows[i]->key, v, sizeof v);
        d->sel0[i] = 0;
        for (int k = 0; k < d->rows[i]->n; ++k)
            if (!strcmp(d->rows[i]->values[k], v)) d->sel0[i] = k;
        row_set(d, i, d->sel0[i]);
    }
}

static void *osd_open(ui_set_t *s, lv_obj_t *pane)
{
    dpage_t *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    for (int g = 0; g < N(k_osd); ++g) {
        lv_obj_t *sect = ui_set_section(pane, _(k_osd[g].title));
        for (int r = 0; r < k_osd[g].n && d->n < DROWS_MAX; ++r) {
            const drow_t *row = &k_osd[g].rows[r];
            int i = d->n++;
            d->rows[i] = row;
            lv_obj_t *box = ui_set_row(sect, _(row->label), _(row->help));
            if (row->sw) {
                d->dd[i] = ui_set_switch(s, box, 0);
                continue;
            }
            char opts[256] = "";
            for (int k = 0; k < row->n; ++k) {
                size_t l = strlen(opts);
                snprintf(opts + l, sizeof opts - l, "%s%s", k ? "\n" : "", _(row->names[k]));
            }
            d->dd[i] = ui_set_dropdown(s, box, opts, 0, 320);
        }
    }
    dpage_load(d);
    return d;
}

static int dpage_dirty(void *st)
{
    dpage_t *d = st;
    for (int i = 0; d && i < d->n; ++i)
        if (row_sel(d, i) != d->sel0[i]) return 1;
    return 0;
}

/* One write per settings section the page shows (display, then ui for
 * the clock's format), each only when one of its rows changed. */
static int dpage_save(void *st)
{
    dpage_t *d = st;
    if (!d) return 0;
    int failed = 0;
    for (int i = 0; i < d->n; ++i) {
        int first = 1;
        for (int j = 0; j < i; ++j)
            if (!strcmp(d->rows[j]->sec, d->rows[i]->sec)) first = 0;
        if (!first) continue;
        const char *keys[DROWS_MAX], *vals[DROWS_MAX];
        int k = 0, changed = 0;
        for (int j = i; j < d->n; ++j) {
            if (strcmp(d->rows[j]->sec, d->rows[i]->sec)) continue;
            keys[k] = d->rows[j]->key;
            vals[k++] = d->rows[j]->values[row_sel(d, j)];
            changed |= row_sel(d, j) != d->sel0[j];
        }
        if (!changed) continue;
        if (save_fields(d->rows[i]->sec, keys, vals, k) < 0) {
            failed = 1;
            continue;
        }
        for (int j = i; j < d->n; ++j)         /* saved: no longer a change, whatever the others do */
            if (!strcmp(d->rows[j]->sec, d->rows[i]->sec)) d->sel0[j] = row_sel(d, j);
    }
    if (failed) return -1;
    ui_toast(UI_TOAST_OK, "%s", TR(S_SAVED));
    dpage_load(d);
    return 0;
}

static void dpage_cancel(void *st)
{
    if (st) dpage_load(st);
}

static void dpage_close(void *st) { free(st); }

/* ---- AI Events: what the live view's bar may show (ui_feed.c) ------------------------- */

static const int REPEATS[] = { 0, 10, 30, 60, 300, 900 };
#define KINDS_MAX 16
typedef struct {
    ui_set_t *s;
    lv_obj_t *on, *cams, *kinds, *kind[KINDS_MAX], *all, *rep;
    int       n;
    /* as stored */
    int       on0, rep0;
    uint64_t  cams0, every;             /* every: the channels there are */
    unsigned  kinds0;
} aipage_t;

static uint64_t cams_bits(const char *v, uint64_t every)
{
    if (!strcmp(v, "all")) return every;
    uint64_t m = 0;
    for (const char *p = v; *p;) {
        char *end;
        long n = strtol(p, &end, 10);
        if (end == p) ++p;
        else {
            if (n >= 1 && n <= 64) m |= 1ull << (n - 1);
            p = end;
        }
    }
    return m;
}

static unsigned ai_kinds(const aipage_t *a)
{
    unsigned t = 0;
    int type;
    for (int i = 0; i < a->n; ++i)
        if (ui_feed_kind(i, &type) && lv_obj_has_state(a->kind[i], LV_STATE_CHECKED)) t |= 1u << type;
    return t;
}

static void ai_kinds_sync(aipage_t *a) { lv_obj_set_state(a->all, LV_STATE_CHECKED, ai_kinds(a) == UI_AI_FEED_TYPES); }

static void ai_kind_cb(lv_event_t *e)
{
    aipage_t *a = lv_event_get_user_data(e);
    lv_obj_t *b = lv_event_get_target(e);
    if (b == a->all) {
        int on = ai_kinds(a) != UI_AI_FEED_TYPES;
        for (int i = 0; i < a->n; ++i) lv_obj_set_state(a->kind[i], LV_STATE_CHECKED, on);
    } else {
        lv_obj_set_state(b, LV_STATE_CHECKED, !lv_obj_has_state(b, LV_STATE_CHECKED));
    }
    ai_kinds_sync(a);
}

static void ai_load(aipage_t *a)
{
    char v[192];
    int type;
    stored("live", "ai_events", v, sizeof v);
    a->on0 = v[0] == '1';
    lv_obj_set_state(a->on, LV_STATE_CHECKED, a->on0);
    stored("ai_feed", "cameras", v, sizeof v);
    a->cams0 = cams_bits(v, a->every) & a->every;
    ui_chan_multi_set(a->cams, a->cams0);
    stored("ai_feed", "kinds", v, sizeof v);
    a->kinds0 = ui_feed_types(v);
    for (int i = 0; i < a->n; ++i)
        if (ui_feed_kind(i, &type)) lv_obj_set_state(a->kind[i], LV_STATE_CHECKED, !!(a->kinds0 & 1u << type));
    ai_kinds_sync(a);
    stored("ai_feed", "repeat_s", v, sizeof v);
    a->rep0 = 0;
    while (a->rep0 < N(REPEATS) && REPEATS[a->rep0] != atoi(v)) ++a->rep0;
    char opts[200];
    int o = snprintf(opts, sizeof opts, "%s\n%s\n%s\n%s\n%s\n%s", _("Off"), _("10 s"), _("30 s"), _("1 min"), _("5 min"), _("15 min"));
    if (a->rep0 == N(REPEATS))                  /* one set elsewhere: "45 s" */
        snprintf(opts + o, sizeof opts - (size_t)o, "\n%d%s", atoi(v), _("30 s") + 2);
    lv_dropdown_set_options(a->rep, opts);
    lv_dropdown_set_selected(a->rep, (uint32_t)a->rep0);
}

static void *ai_open(ui_set_t *s, lv_obj_t *pane)
{
    if (!ui_feed_offered()) {
        ui_set_hide_actions(s);
        ui_set_note(pane, _("This vigild cannot search events."), UI_C(TEXT2));
        return NULL;
    }
    aipage_t *a = calloc(1, sizeof *a);
    if (!a) return NULL;
    a->s = s;
    int chans[64], n = ui_set_channels(chans, 64, NULL), type;
    for (int i = 0; i < n; ++i) a->every |= 1ull << chans[i];
    lv_obj_t *sect = ui_set_section(pane, _("AI Events"));
    a->on = ui_set_switch(s, ui_set_row(sect, _("Show"), _("In a bar beside the live view, on this screen.")), 0);
    a->cams = ui_set_chan_multi(ui_set_group(s), ui_set_row(sect, _("Cameras"), NULL), 0, TR(S_ALL));
    ui_chan_pick_fit(a->cams);
    lv_obj_t *box = ui_set_row(sect, _("Events"), NULL);
    a->kinds = ui_set_hbox(box);
    lv_obj_set_width(a->kinds, LV_PCT(100));
    lv_obj_set_flex_flow(a->kinds, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_row(a->kinds, VG_SPACE_XS, 0);
    for (; a->n < KINDS_MAX && ui_feed_kind(a->n, &type); ++a->n) a->kind[a->n] = ui_set_button(s, a->kinds, NULL, ui_ai_type_name(type));
    a->all = ui_set_button(s, a->kinds, NULL, TR(S_ALL));
    for (int i = 0; i <= a->n; ++i) {
        lv_obj_t *b = i < a->n ? a->kind[i] : a->all;
        lv_obj_add_style(b, &ui_st_btn_checked, LV_STATE_CHECKED);
        lv_obj_add_event_cb(b, ai_kind_cb, LV_EVENT_CLICKED, a);
    }
    a->rep = ui_set_dropdown(s, ui_set_row(sect, _("Group repeats"),
                                           _("The same from the same camera again within this time is one entry with a count.")),
                             "", 0, 160);
    ai_load(a);
    return a;
}

static int ai_dirty(void *st)
{
    aipage_t *a = st;
    return a && (lv_obj_has_state(a->on, LV_STATE_CHECKED) != a->on0 || ui_chan_multi_get(a->cams) != a->cams0 ||
                 ai_kinds(a) != a->kinds0 || dd_sel(a->rep) != a->rep0);
}

static int ai_save(void *st)
{
    aipage_t *a = st;
    if (!a) return 0;
    uint64_t c = ui_chan_multi_get(a->cams);
    unsigned k = ai_kinds(a);
    int on = lv_obj_has_state(a->on, LV_STATE_CHECKED), rep = dd_sel(a->rep);
    if (c != a->cams0 || k != a->kinds0 || rep != a->rep0) {
        char cams[192] = "", kinds[128], secs[16];
        size_t o = 0;
        if (c == a->every) snprintf(cams, sizeof cams, "all");
        else
            for (int i = 0; i < 64; ++i)
                if (c >> i & 1 && o < sizeof cams) o += (size_t)snprintf(cams + o, sizeof cams - o, "%s%d", o ? "," : "", i + 1);
        if (k == UI_AI_FEED_TYPES) snprintf(kinds, sizeof kinds, "all");
        else ui_feed_list(k, kinds, sizeof kinds);
        /* only what was changed here: the rest may have been changed elsewhere meanwhile */
        const char *keys[3], *vals[3];
        int n = 0;
        if (c != a->cams0) keys[n] = "cameras", vals[n++] = cams;
        if (k != a->kinds0) keys[n] = "kinds", vals[n++] = kinds;
        if (rep != a->rep0 && rep < N(REPEATS)) {
            snprintf(secs, sizeof secs, "%d", REPEATS[rep]);
            keys[n] = "repeat_s";
            vals[n++] = secs;
        }
        if (save_fields("ai_feed", keys, vals, n) < 0) return -1;
    }
    if (on != a->on0) {
        const char *key = "ai_events", *val = on ? "1" : "0";
        if (save_fields("live", &key, &val, 1) < 0) return -1;
    }
    ui_toast(UI_TOAST_OK, "%s", TR(S_SAVED));
    ai_load(a);
    return 0;
}

static void ai_cancel(void *st)
{
    if (st) ai_load(st);
}

static ui_set_item_t g_items[] = {
    { N_("Output"), &ui_icon_nav_output, out_open, out_dirty, out_save, out_cancel, out_close },
    { N_("OSD"), &ui_icon_nav_osd, osd_open, dpage_dirty, dpage_save, dpage_cancel, dpage_close },
    { N_("AI Events"), &ui_icon_nav_ai_events, ai_open, ai_dirty, ai_save, ai_cancel, dpage_close },
    { 0 },                              /* ui_views_item */
};

void ui_display_open(void) { ui_display_open_at(UI_DISPLAY_OUTPUT); }

void ui_display_open_at(int first)
{
    g_items[UI_DISPLAY_VIEWS] = ui_views_item;
    /* a platform whose tiles are fixed has no splits */
    ui_settings_open(_("Display"), g_items, N(g_items) - (ui_model()->fixed_tiles ? 1 : 0), first);
}
