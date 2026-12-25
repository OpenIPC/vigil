/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_camset.c — a camera's own settings, from Channels (docs/ui.md,
 * Camera settings): the settings screen with Image, Encoding and OSD, each
 * built from what the camera offers (ui_camset_t: its ranges, its
 * choices; nothing it lacks shown), and Detection (ui_detect.c: what the
 * camera detects, where, how sensitive).
 *
 * The camera is read when the screen opens (a worker: the page shows it
 * is reading), and again with Read again. Save writes the sub-page shown
 * to the camera, after asking (the camera's own settings change), and
 * reads it back: the toast and the line under the camera's name say what
 * was taken, what the camera refused and what reads back otherwise.
 * Saving needs the cameras permission. */
#define _DEFAULT_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "icons.h"
#include "ui_i18n.h"
#include "ui_settings.h"
#include "ui_theme.h"

#define POLL_MS   200
#define BINDS_MAX 48

enum { P_IMAGE, P_ENC, P_OSD };
enum { B_NUM, B_SW, B_DD, B_TEXT, B_RES, B_ROT };

typedef struct {
    lv_obj_t *w;
    int       kind;
    void     *v;                        /* int *, char * (B_TEXT), ui_cs_stream_t * (B_RES) */
    int       map[8];                   /* B_DD: option -> value */
    int       n_map;
    size_t    cap;                      /* B_TEXT */
} bind_t;

typedef struct {
    ui_set_t   *s;
    int         part;                   /* the sub-page shown: P_* */
    lv_timer_t *timer;
    bind_t      b[BINDS_MAX];
    int         n;
    lv_obj_t   *prof[UI_CS_STREAMS], *codec[UI_CS_STREAMS];
} page_t;

/* The camera of the screen, across its sub-pages. */
static struct {
    int         ch;
    ui_cs_t     cur;                    /* as last read */
    ui_cs_set_t edit;                   /* what the widgets say */
    unsigned    gen;                    /* of the result waited for */
    int         waiting;                /* a read (1) or a write (2) is out */
    char        result[480];            /* what the last write came to */
    int         result_bad;
    char        title[64];
    page_t     *page;
} g;

static const ui_camset_t *CS(void) { return ui_model()->camset; }

static const char *const DN_WORDS[UI_DN_N] = { N_("Auto"), N_("Day (colour)"), N_("Night (black and white)") };
static const char *const CODEC_WORDS[UI_CODEC_N] = { "H.264", "H.265" };
static const char *const RC_WORDS[UI_RC_N] = { N_("Constant (CBR)"), N_("Variable (VBR)") };
static const char *const PROF_WORDS[UI_PROF_N] = { N_("Baseline"), N_("Main"), N_("High") };
static const char *const POS_WORDS[UI_CSPOS_N] = { N_("Top left"), N_("Top right"), N_("Bottom left"), N_("Bottom right"),
                                                   N_("Where the camera has it") };

static int offered(ui_range_t r) { return r.min <= r.max; }

/* ---- widgets bound to the settings ---------------------------------------------------- */

static bind_t *bind(page_t *p, lv_obj_t *w, int kind, void *v)
{
    if (p->n >= BINDS_MAX) return NULL;
    bind_t *b = &p->b[p->n++];
    memset(b, 0, sizeof *b);
    b->w = w;
    b->kind = kind;
    b->v = v;
    return b;
}

static void res_text(const ui_cs_res_t *r, char *out, size_t cap)
{
    if (r->w > 0 && r->h > 0 && r->name[0]) snprintf(out, cap, "%dx%d (%s)", r->w, r->h, r->name);
    else if (r->w > 0 && r->h > 0) snprintf(out, cap, "%dx%d", r->w, r->h);
    else snprintf(out, cap, "%s", r->name);
}

static int res_index(const ui_cs_stream_caps_t *c, const ui_cs_res_t *r)
{
    for (int i = 0; i < c->n_res; ++i) {
        const ui_cs_res_t *o = &c->res[i];
        if ((r->w > 0 && o->w == r->w && o->h == r->h) || (r->name[0] && !strcmp(o->name, r->name))) return i;
    }
    return -1;
}

static void collect(page_t *p)
{
    for (int i = 0; i < p->n; ++i) {
        bind_t *b = &p->b[i];
        switch (b->kind) {
        case B_NUM: *(int *)b->v = ui_set_number_get(b->w); break;
        case B_SW: *(int *)b->v = lv_obj_has_state(b->w, LV_STATE_CHECKED); break;
        case B_ROT: {
            int on = lv_obj_has_state(b->w, LV_STATE_CHECKED);
            g.edit.image.mirror = g.edit.image.flip = on;
            break;
        }
        case B_DD: {
            int k = (int)lv_dropdown_get_selected(b->w);
            if (k >= 0 && k < b->n_map) *(int *)b->v = b->map[k];
            break;
        }
        case B_RES: {
            ui_cs_stream_t *st = b->v;
            const ui_cs_stream_caps_t *c = &g.cur.caps.stream[st == &g.edit.stream[0] ? 0 : 1];
            int k = (int)lv_dropdown_get_selected(b->w);
            if (k >= 0 && k < c->n_res) st->res = c->res[k];
            break;
        }
        case B_TEXT: snprintf(b->v, b->cap, "%s", lv_textarea_get_text(b->w)); break;
        }
    }
}

/* A drop-down of the choices in `mask`, `v` selected; "where the camera
 * has it" kept when that is what it is now. */
static lv_obj_t *choices(page_t *p, lv_obj_t *box, const char *const *words, int n, unsigned mask, int *v, int w)
{
    char opts[512] = "";
    bind_t tmp = { 0 };
    int sel = -1;
    for (int i = 0; i < n && tmp.n_map < 8; ++i) {
        if (!(mask & 1u << i) && i != *v) continue;
        if (i == *v) sel = tmp.n_map;
        snprintf(opts + strlen(opts), sizeof opts - strlen(opts), "%s%s", opts[0] ? "\n" : "", _(words[i]));
        tmp.map[tmp.n_map++] = i;
    }
    lv_obj_t *d = ui_set_dropdown(p->s, box, opts, sel, w);
    bind_t *b = bind(p, d, B_DD, v);
    if (b) {
        memcpy(b->map, tmp.map, sizeof b->map);
        b->n_map = tmp.n_map;
    }
    return d;
}

static void number_row(page_t *p, lv_obj_t *sect, const char *label, const char *help, ui_range_t r, int *v)
{
    if (!offered(r)) return;
    lv_obj_t *box = ui_set_row(sect, label, help);
    bind(p, ui_set_number(p->s, box, *v, r.min, r.max), B_NUM, v);
}

static void switch_row(page_t *p, lv_obj_t *sect, const char *label, const char *help, int *v)
{
    lv_obj_t *box = ui_set_row(sect, label, help);
    bind(p, ui_set_switch(p->s, box, *v), B_SW, v);
}

/* ---- the camera: its state, reading, writing ------------------------------------------------ */

static void reopen_async(void *u)
{
    (void)u;
    if (g.page && g.page->s) ui_set_reopen(g.page->s);
}

static const char *part_words(int part) { return part == P_IMAGE ? _("image") : part == P_ENC ? _("encoding") : _("OSD"); }

static void start_read(void)
{
    ui_cs_t now;
    CS()->get(g.ch, &now);
    g.gen = now.gen;
    g.waiting = 1;
    if (CS()->read(g.ch) < 0) g.waiting = 0;
}

static void result_of_write(const ui_cs_t *got, int part)
{
    char cam[48];
    ui_chan_ref(g.ch, cam, sizeof cam);
    g.result[0] = 0;
    g.result_bad = 0;
    if (got->state != UI_CS_READY) {
        snprintf(g.result, sizeof g.result, _("Not written: %s"), got->error[0] ? ui_tm(got->error) : _("the camera refused"));
        g.result_bad = 1;
        ui_toast(UI_TOAST_BAD, "%s: %s", cam, got->error[0] ? ui_tm(got->error) : _("the camera refused the settings"));
        return;
    }
    if (!got->written) {
        ui_toast(UI_TOAST_OK, _("%s already has these %s settings"), cam, part_words(part));
        return;
    }
    /* snprintf says what it would have written: four long refusals add up
     * past the buffer, and the next one would start beyond it. */
    size_t o = 0;
    for (int k = 0; k < got->n_refused && k < UI_CS_REFUSED && o < sizeof g.result - 1; ++k) {
        int w = snprintf(g.result + o, sizeof g.result - o, "%s%s", k ? "; " : _("The camera refused: "),
                         got->refused[k]);
        if (w < 0) break;
        o += (size_t)w;
    }
    if (o > sizeof g.result - 1) o = sizeof g.result - 1;
    if (o < sizeof g.result - 1 && got->verified == 0 && got->mismatch[0])
        snprintf(g.result + o, sizeof g.result - o, _("%sIt reads back otherwise: %s"), o ? ". " : "", got->mismatch);
    g.result_bad = g.result[0] != 0;
    if (!g.result[0]) ui_toast(UI_TOAST_OK, _("Written to %s and read back"), cam);
    else if (got->n_refused) ui_toast(UI_TOAST_WARN, _("%s refused part of it: %s"), cam, ui_tm(got->refused[0]));
    else ui_toast(UI_TOAST_WARN, _("%s answered, but reads back otherwise: %s"), cam, got->mismatch);
}

static void poll_cb(lv_timer_t *t)
{
    page_t *p = lv_timer_get_user_data(t);
    if (!g.waiting) return;
    ui_cs_t got;
    CS()->get(g.ch, &got);
    if (got.state == UI_CS_BUSY || got.gen == g.gen) return;
    int was = g.waiting;
    g.waiting = 0;
    if (was == 2) result_of_write(&got, p->part);
    if (got.state == UI_CS_READY || was == 1) {
        g.cur = got;
        g.edit = got.set;
    }
    lv_async_call(reopen_async, NULL);
}

static void reload_yes(void *u)
{
    (void)u;
    g.result[0] = 0;
    start_read();
    lv_async_call(reopen_async, NULL);
}

/* Field by field: a resolution is the same size, or the same name. */
static int stream_same(const ui_cs_stream_t *a, const ui_cs_stream_t *b)
{
    int res = a->res.w > 0 && b->res.w > 0 ? a->res.w == b->res.w && a->res.h == b->res.h
                                           : !strcmp(a->res.name, b->res.name);
    return res && a->codec == b->codec && a->fps == b->fps && a->bitrate == b->bitrate && a->rc == b->rc &&
           a->gop == b->gop && a->profile == b->profile && a->quality == b->quality;
}

static int part_dirty(int part)
{
    if (part == P_IMAGE) return memcmp(&g.edit.image, &g.cur.set.image, sizeof g.edit.image) != 0;
    if (part == P_ENC) {
        for (int k = 0; k < UI_CS_STREAMS; ++k)
            if (!stream_same(&g.edit.stream[k], &g.cur.set.stream[k])) return 1;
        return 0;
    }
    return strcmp(g.edit.osd.name, g.cur.set.osd.name) ||
           memcmp(&g.edit.osd.title, &g.cur.set.osd.title, sizeof g.edit.osd.title) ||
           memcmp(&g.edit.osd.time, &g.cur.set.osd.time, sizeof g.edit.osd.time);
}

static void reload_cb(lv_event_t *e)
{
    page_t *p = lv_event_get_user_data(e);
    if (g.waiting) return;
    collect(p);
    if (part_dirty(p->part)) {
        ui_confirm(_("Discard the changes and read the camera again?"), _("Discard"), reload_yes, NULL);
        return;
    }
    reload_yes(NULL);
}

/* The camera, its state, Read again; then whatever stops the page. 1
 * when the settings can be shown. */
static int head(page_t *p, lv_obj_t *pane)
{
    lv_obj_t *top = ui_set_hbox(pane);
    lv_obj_set_width(top, LV_PCT(100));
    char cam[48], name[48], t[224];
    ui_chan_ref(g.ch, cam, sizeof cam);
    ui_chan_title(g.ch, name, sizeof name);
    snprintf(t, sizeof t, strcmp(cam, name) ? "%s  %s" : "%s", cam, name);
    ui_label(top, t, VG_FONT_MD_LV, UI_C(TEXT));
    const char *be = g.cur.backend[p->part];
    if (g.waiting == 2) snprintf(t, sizeof t, _(LV_SYMBOL_REFRESH "  Writing to the camera..."));
    else if (g.waiting) snprintf(t, sizeof t, _(LV_SYMBOL_REFRESH "  Reading the camera..."));
    else if (g.cur.state == UI_CS_READY && be[0])
        snprintf(t, sizeof t, _("Read from the camera over %s"), !strcmp(be, "netip") ? "NETIP" : !strcmp(be, "onvif") ? "ONVIF" : be);
    else t[0] = 0;
    lv_obj_t *st = ui_label(top, t, VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_set_flex_grow(st, 1);
    lv_label_set_long_mode(st, LV_LABEL_LONG_DOT);
    lv_obj_t *rb = ui_set_button(p->s, top, LV_SYMBOL_REFRESH, _("Read again"));
    lv_obj_add_event_cb(rb, reload_cb, LV_EVENT_CLICKED, p);
    if (g.waiting) lv_obj_add_state(rb, LV_STATE_DISABLED);
    if (!ui_allowed(UI_PERM_CAMERAS))
        ui_set_note(pane, _(LV_SYMBOL_WARNING "  Changing a camera's settings needs the cameras permission."), UI_C(WARN));
    if (g.result[0]) ui_set_note(pane, ui_tm(g.result), g.result_bad ? UI_C(WARN) : UI_C(TEXT2));
    /* Nothing to edit while the camera is being asked: what comes back
     * replaces it. */
    if (g.waiting) return 0;
    if (g.cur.state == UI_CS_OFF || g.cur.state == UI_CS_IDLE) {
        ui_set_note(pane, g.cur.state == UI_CS_OFF ? _("No camera on this channel, or it is switched off.")
                                                   : _("Not read yet."), UI_C(TEXT2));
        return 0;
    }
    if (g.cur.state != UI_CS_READY) {
        snprintf(t, sizeof t, "%s%s", g.cur.state == UI_CS_NONE ? _("The camera has no settings vigil can set: ")
                                                                : _("The camera cannot be read: "), g.cur.error);
        ui_set_note(pane, t, UI_C(WARN));
        return 0;
    }
    return 1;
}

static void none_here(lv_obj_t *pane, const char *what)
{
    char t[160];
    snprintf(t, sizeof t, _("The camera offers no %s settings over NETIP or ONVIF."), what);
    ui_set_note(pane, t, UI_C(TEXT2));
}

/* ---- the sub-pages ------------------------------------------------------------------------- */

static page_t *page_new(ui_set_t *s, int part)
{
    page_t *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->s = s;
    p->part = part;
    g.page = p;
    p->timer = lv_timer_create(poll_cb, POLL_MS, p);
    return p;
}

static void *image_open(ui_set_t *s, lv_obj_t *pane)
{
    page_t *p = page_new(s, P_IMAGE);
    if (!p || !head(p, pane)) return p;
    const ui_cs_image_caps_t *c = &g.cur.caps.image;
    ui_cs_image_t *v = &g.edit.image;
    if (!(g.cur.caps.image.daynight || g.cur.caps.image.mirror || g.cur.caps.image.flip || g.cur.caps.image.wdr ||
          offered(c->brightness) || offered(c->contrast) || offered(c->saturation) || offered(c->sharpness) ||
          offered(c->hue) || offered(c->wdr_level))) {
        none_here(pane, "picture");
        return p;
    }
    if (offered(c->brightness) || offered(c->contrast) || offered(c->saturation) || offered(c->sharpness) ||
        offered(c->hue)) {
        lv_obj_t *sec = ui_set_section(pane, _("Picture"));
        number_row(p, sec, _("Brightness"), NULL, c->brightness, &v->brightness);
        number_row(p, sec, _("Contrast"), NULL, c->contrast, &v->contrast);
        number_row(p, sec, _("Saturation"), NULL, c->saturation, &v->saturation);
        number_row(p, sec, _("Sharpness"), NULL, c->sharpness, &v->sharpness);
        number_row(p, sec, _("Hue"), NULL, c->hue, &v->hue);
    }
    if (c->daynight || c->mirror || c->flip) {
        lv_obj_t *sec = ui_set_section(pane, _("Day, night and orientation"));
        if (c->daynight)
            choices(p, ui_set_row(sec, _("Day and night"), _("Auto: the camera switches its IR-cut filter by the light.")),
                    DN_WORDS, UI_DN_N, c->daynight, &v->daynight, 320);
        if (c->rotate_only && c->mirror && c->flip) {
            lv_obj_t *box = ui_set_row(sec, _("Turned 180 degrees"), _("Mirrored and flipped at once: the camera turns "
                                                                  "its picture, it does not do one alone."));
            bind(p, ui_set_switch(s, box, v->mirror && v->flip), B_ROT, NULL);
        } else {
            if (c->mirror) switch_row(p, sec, _("Mirror"), _("Left and right swapped."), &v->mirror);
            if (c->flip) switch_row(p, sec, _("Flip"), _("Upside down."), &v->flip);
        }
    }
    if (c->wdr || offered(c->wdr_level)) {
        lv_obj_t *sec = ui_set_section(pane, _("Wide dynamic range"));
        if (c->wdr) switch_row(p, sec, _("WDR"), _("Bright and dark parts both visible (a window behind a person)."), &v->wdr);
        number_row(p, sec, _("Level"), NULL, c->wdr_level, &v->wdr_level);
    }
    return p;
}

/* The profiles of the codec chosen. */
static void profiles_fill(page_t *p, int s)
{
    lv_obj_t *d = p->prof[s];
    if (!d) return;
    ui_cs_stream_t *v = &g.edit.stream[s];
    unsigned m = v->codec >= 0 && v->codec < UI_CODEC_N ? g.cur.caps.stream[s].profiles[v->codec] : 0;
    if (m && (v->profile < 0 || v->profile >= UI_PROF_N || !(m & 1u << v->profile)))
        v->profile = m & 1u << UI_PROF_MAIN ? UI_PROF_MAIN : __builtin_ctz(m);
    for (int i = 0; i < p->n; ++i) {
        bind_t *b = &p->b[i];
        if (b->w != d) continue;
        char opts[128] = "";
        b->n_map = 0;
        int sel = 0;
        for (int k = 0; k < UI_PROF_N; ++k)
            if (m & 1u << k) {
                if (k == v->profile) sel = b->n_map;
                snprintf(opts + strlen(opts), sizeof opts - strlen(opts), "%s%s", opts[0] ? "\n" : "", _(PROF_WORDS[k]));
                b->map[b->n_map++] = k;
            }
        lv_dropdown_set_options(d, m ? opts : "-");
        lv_dropdown_set_selected(d, (uint32_t)sel);
        if (m) lv_obj_remove_state(d, LV_STATE_DISABLED);
        else lv_obj_add_state(d, LV_STATE_DISABLED);
    }
}

static void codec_cb(lv_event_t *e)
{
    page_t *p = lv_event_get_user_data(e);
    collect(p);
    for (int s = 0; s < UI_CS_STREAMS; ++s)
        if (p->codec[s] == lv_event_get_target(e)) profiles_fill(p, s);
}

static void stream_section(page_t *p, lv_obj_t *pane, int s)
{
    const ui_cs_stream_caps_t *c = &g.cur.caps.stream[s];
    ui_cs_stream_t *v = &g.edit.stream[s];
    if (!c->present) return;
    lv_obj_t *sec = ui_set_section(pane, s ? _("Sub-stream") : _("Main stream"));
    if (c->codecs) {
        p->codec[s] = choices(p, ui_set_row(sec, _("Codec"), NULL), CODEC_WORDS, UI_CODEC_N, c->codecs, &v->codec, 200);
        lv_obj_add_event_cb(p->codec[s], codec_cb, LV_EVENT_VALUE_CHANGED, p);
    }
    if (c->n_res) {
        char opts[UI_CS_RES_MAX * 32] = "", t[48];
        for (int i = 0; i < c->n_res; ++i) {
            res_text(&c->res[i], t, sizeof t);
            snprintf(opts + strlen(opts), sizeof opts - strlen(opts), "%s%s", i ? "\n" : "", t);
        }
        lv_obj_t *d = ui_set_dropdown(p->s, ui_set_row(sec, _("Resolution"), NULL), opts, res_index(c, &v->res), 320);
        bind(p, d, B_RES, v);
    }
    number_row(p, sec, _("Frame rate"), _("Frames a second."), c->fps, &v->fps);
    if (c->rcs) choices(p, ui_set_row(sec, _("Bitrate mode"), NULL), RC_WORDS, UI_RC_N, c->rcs, &v->rc, 260);
    number_row(p, sec, _("Bitrate"), _("kbit/s; with a variable bitrate, its most."), c->bitrate, &v->bitrate);
    number_row(p, sec, _("GOP"), c->gop_secs ? _("Seconds between keyframes.") : _("Frames between keyframes."), c->gop,
               &v->gop);
    if (c->profiles[0] || c->profiles[1]) {
        lv_obj_t *box = ui_set_row(sec, _("Profile"), NULL);
        p->prof[s] = ui_set_dropdown(p->s, box, "-", 0, 200);
        bind(p, p->prof[s], B_DD, &v->profile);
        profiles_fill(p, s);
    }
    number_row(p, sec, _("Quality"), _("Higher is better; with a variable bitrate."), c->quality, &v->quality);
}

static void *enc_open(ui_set_t *s, lv_obj_t *pane)
{
    page_t *p = page_new(s, P_ENC);
    if (!p || !head(p, pane)) return p;
    if (!g.cur.caps.stream[0].present) {
        none_here(pane, "encoding");
        return p;
    }
    /* A main stream over the Mode's largest picture: shown from the
     * sub-stream; the sizes that would show it themselves. */
    const ui_chan_t *st = ui_channel(g.ch);
    const ui_model_t *um = ui_model();
    if (st && st->main_capped && um->max_res[0]) {
        char t[480], fit[160] = "";
        const ui_cs_stream_caps_t *c = &g.cur.caps.stream[0];
        for (int i = 0, n = 0; i < c->n_res && n < 4; ++i)
            if (c->res[i].w && (unsigned long long)c->res[i].w * c->res[i].h <=
                                   (unsigned long long)um->max_res_w * um->max_res_h) {
                char r[48];
                res_text(&c->res[i], r, sizeof r);
                snprintf(fit + strlen(fit), sizeof fit - strlen(fit), "%s%s", n++ ? ", " : "", r);
            }
        snprintf(t, sizeof t,
                 _(LV_SYMBOL_WARNING "  %s mode (Operation > Mode): this camera's %ux%u main stream is over it, so "
                                   "full screen and playback show its sub-stream. %s%s%s"),
                 um->max_res, st->main_w, st->main_h,
                 fit[0] ? _("Lower its resolution below to show the main stream: ") : _("Its resolutions are all over it."),
                 fit, fit[0] ? "." : "");
        ui_set_note(pane, t, UI_C(WARN));
    }
    stream_section(p, pane, 0);
    stream_section(p, pane, 1);
    ui_set_note(pane, _("After a change the recorder connects to the camera again and records the new stream."),
                UI_C(TEXT2));
    return p;
}

static void position_row(page_t *p, lv_obj_t *sec, unsigned mask, int *pos)
{
    if (!mask) return;
    choices(p, ui_set_row(sec, _("Position"), NULL), POS_WORDS, UI_CSPOS_N, mask, pos, 300);
}

static void *osd_open(ui_set_t *s, lv_obj_t *pane)
{
    page_t *p = page_new(s, P_OSD);
    if (!p || !head(p, pane)) return p;
    const ui_cs_osd_caps_t *c = &g.cur.caps.osd;
    ui_cs_osd_t *v = &g.edit.osd;
    if (!c->name_len && !c->name_switch && !c->time_switch && !c->positions) {
        none_here(pane, _("OSD"));
        return p;
    }
    lv_obj_t *sec = ui_set_section(pane, _("Channel name"));
    if (c->name_len) {
        lv_obj_t *box = ui_set_row(sec, _("Name"), _("What the camera writes on its picture (the recordings too)."));
        bind_t *b = bind(p, ui_set_text(s, box, v->name, c->name_len, 360), B_TEXT, v->name);
        if (b) b->cap = sizeof v->name;
    }
    if (c->name_switch) switch_row(p, sec, _("Shown"), NULL, &v->title.on);
    position_row(p, sec, c->positions, &v->title.pos);
    sec = ui_set_section(pane, _("Date and time"));
    if (c->time_switch) switch_row(p, sec, _("Shown"), NULL, &v->time.on);
    position_row(p, sec, c->positions, &v->time.pos);
    return p;
}

static int dirty(void *st)
{
    page_t *p = st;
    if (!p || g.cur.state != UI_CS_READY) return 0;
    /* What a write took is the camera's now, whatever it answers. */
    if (g.waiting) return 0;
    collect(p);
    return part_dirty(p->part);
}

static void write_yes(void *u)
{
    page_t *p = u;
    if (g.page != p || g.waiting) return;
    ui_cs_t now;
    CS()->get(g.ch, &now);
    unsigned parts = p->part == P_IMAGE ? UI_CS_PART_IMAGE : p->part == P_ENC ? UI_CS_PART_ENC : UI_CS_PART_OSD;
    if (CS()->write(g.ch, parts, &g.edit) < 0) {
        ui_toast(UI_TOAST_BAD, _("The camera is busy: try again"));
        return;
    }
    g.gen = now.gen;
    g.waiting = 2;
    g.result[0] = 0;
    lv_async_call(reopen_async, NULL);
}

static int save(void *st)
{
    page_t *p = st;
    if (!p || g.waiting || g.cur.state != UI_CS_READY) return -1;
    if (!ui_allowed(UI_PERM_CAMERAS)) {
        ui_toast(UI_TOAST_WARN, _("Changing a camera's settings needs the cameras permission"));
        return -1;
    }
    collect(p);
    if (!part_dirty(p->part)) return 0;
    static char q[256];
    char cam[48];
    ui_chan_ref(g.ch, cam, sizeof cam);
    snprintf(q, sizeof q, _("Write these %s settings to %s? The camera's own settings change%s."), part_words(p->part),
             cam, p->part == P_ENC ? _(", and its stream connects again") : "");
    ui_confirm(q, _("Write to the camera"), write_yes, p);
    return 1;
}

static void cancel(void *st)
{
    page_t *p = st;
    if (!p || g.waiting) return;
    g.edit = g.cur.set;
    lv_async_call(reopen_async, NULL);
}

static void close_page(void *st)
{
    page_t *p = st;
    if (!p) return;
    lv_async_call_cancel(reopen_async, NULL);
    if (p->timer) lv_timer_delete(p->timer);
    if (g.page == p) g.page = NULL;
    free(p);
}

/* Detection: the camera's own (ui_detect.c), read and written apart. */
static void *det_open(ui_set_t *s, lv_obj_t *pane) { return ui_det_open(s, pane, g.ch); }

static const ui_set_item_t k_items[] = {
    { N_("Image"), &ui_icon_nav_image, image_open, dirty, save, cancel, close_page },
    { N_("Encoding"), &ui_icon_nav_encoding, enc_open, dirty, save, cancel, close_page },
    { N_("OSD"), &ui_icon_nav_osd, osd_open, dirty, save, cancel, close_page },
    { N_("Detection"), &ui_icon_nav_cam_events, det_open, ui_det_dirty, ui_det_save, ui_det_cancel, ui_det_close },
};

void ui_camset_open(int ch, int first)
{
    if (!CS()) {
        ui_not_yet(_("Camera settings"));
        return;
    }
    char why[96];
    if (ui_chan_lacks(ch, UI_CAP_CAMSET, why, sizeof why)) {
        ui_toast(UI_TOAST_WARN, "%s", ui_tm(why));
        return;
    }
    memset(&g.cur, 0, sizeof g.cur);
    g.ch = ch;
    g.result[0] = 0;
    g.waiting = 0;
    CS()->get(ch, &g.cur);
    g.edit = g.cur.set;
    /* What was read before may be old: read it now. */
    start_read();
    char cam[48];
    ui_chan_ref(ch, cam, sizeof cam);
    snprintf(g.title, sizeof g.title, _("%s camera settings"), cam);
    ui_settings_open(g.title, k_items, (int)(sizeof k_items / sizeof k_items[0]), first);
}
