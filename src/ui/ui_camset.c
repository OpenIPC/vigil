/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_camset.c — IPC Settings: a camera's own settings, in a window over
 * the page that opened it (docs/ui.md, IPC Settings). The camera is
 * chosen in the header; the sub-pages: Encode, Light, Image
 * and OSD, each built from what the camera offers (ui_camset_t: its
 * ranges, its choices; nothing it lacks shown; on Encode, what each
 * choice leaves of the others), Privacy masks and ROI, drawn on its
 * picture (ui_areas.c), Detection (ui_detect.c), Maintenance (its log, a
 * newer firmware, a reboot, its maker's settings again) and Info.
 *
 * The camera is read when the window opens and when another is chosen (a
 * worker: the header shows it is reading), and again with Read again.
 * Save writes what the sub-page shown changed to the camera, after asking
 * (the camera's own settings change), and reads it back: the toast and a
 * line over the settings say what was taken, what the camera refused and
 * what reads back otherwise. Saving needs the cameras permission. */
#define _DEFAULT_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "icons.h"
#include "ui_camset_int.h"
#include "ui_fmt.h"
#include "ui_i18n.h"
#include "ui_play.h"
#include "ui_settings.h"
#include "ui_theme.h"

#define POLL_MS   200
#define BINDS_MAX 48
#define PREVIEW_W 400                   /* the sub-pages' list with the picture under it */
#define PREVIEW_MS 250
#define MAP_MAX   64
#define FPS_ALL   60                    /* a longer range of frame rates: the usual ones only */

enum { B_NUM, B_SW, B_DD, B_TEXT, B_RES, B_ROT, B_TIME, B_SLIDE };

/* What each sub-page writes. */
static const unsigned TAB_PARTS[UI_CAMSET_N] = {
    [UI_CAMSET_ENCODING] = UI_CS_PART_ENC,
    [UI_CAMSET_LIGHT] = UI_CS_PART_IMAGE | UI_CS_PART_LIGHT,
    [UI_CAMSET_IMAGE] = UI_CS_PART_IMAGE | UI_CS_PART_PARAM,
    [UI_CAMSET_OSD] = UI_CS_PART_OSD | UI_CS_PART_TEXTS,
    [UI_CAMSET_MASKS] = UI_CS_PART_MASKS,
    [UI_CAMSET_ROI] = UI_CS_PART_ROI,
};

typedef struct {
    lv_obj_t *w;
    int       kind;
    void     *v;                        /* int *, char * (B_TEXT), ui_cs_stream_t * (B_RES) */
    int       map[MAP_MAX];             /* B_DD: option -> value; B_RES: -> the camera's res[] */
    int       n_map;
    int       x;                        /* UI_CSX_*, or -1 */
    size_t    cap;                      /* B_TEXT */
    unsigned  seen;                     /* what the widget said when it was last looked at */
} bind_t;

/* A stream's widgets on Encode, by what they set; NULL: none. */
enum { E_ON, E_AUDIO, E_CODEC, E_RES, E_FPS, E_RC, E_BITRATE, E_GOP, E_PROFILE, E_QUALITY, E_N };
typedef struct {
    lv_obj_t *w[E_N];
} enc_t;

typedef struct {
    ui_set_t   *s;
    int         tab;                    /* the sub-page shown: UI_CAMSET_* */
    lv_timer_t *timer;
    bind_t      b[BINDS_MAX];
    int         n;
    int         bad_time;               /* a time typed is not one */
    enc_t       enc[UI_CS_STREAMS];
    int         filling;                /* the page sets its own widgets */
    ui_areas_t *areas;                  /* Privacy masks, ROI */
} page_t;

/* The camera of the window, across its sub-pages. */
static struct {
    ui_set_t   *s;
    lv_obj_t   *dd, *again, *state;     /* the header's: the camera, Read again, how it goes */
    lv_obj_t   *all;                    /* All channels: on Encode and Light */
    int         chans[64], n_chans;     /* the cameras to choose from */
    int         ch;
    ui_cs_t     cur;                    /* as last read */
    ui_cs_set_t edit;                   /* what the widgets say */
    unsigned    gen;                    /* of the result waited for */
    int         waiting;                /* out: a read (1), a write (2), a read under what was read before (3) */
    char        result[480];            /* what the last write came to */
    int         result_bad;
    page_t     *page;
    ui_cs_set_t sent;                   /* what the write under way asked for, or was shown as a read began: edits go on meanwhile */
    int         again_save;             /* Save clicked meanwhile */
    lv_obj_t   *pic, *pic_why;          /* its sub-stream, live, under the sub-pages' list */
    int         pic_ch;                 /* the camera shown there, -1 none yet */
} g;

static const ui_camset_t *CS(void) { return ui_model()->camset; }

static const char *const DN_WORDS[UI_DN_N] = {
    N_("Auto"), N_("Color"), N_("B/W"), N_("Smart Alert"), N_("Warm Light"), N_("Infrared"),
    N_("Licence plates"),
};
static const char *const CODEC_WORDS[UI_CODEC_N] = { "H.264", "H.264+", "H.265", "H.265+", "H.265++" };
static const char *const QUALITY_WORDS[7] = { "-", N_("Lowest"), N_("Low"), N_("Medium"), N_("Good"), N_("High"), N_("Best") };
static const char *const RC_WORDS[UI_RC_N] = { N_("Constant (CBR)"), N_("Variable (VBR)") };
static const char *const PROF_WORDS[UI_PROF_N] = { N_("Baseline"), N_("Main"), N_("High") };
static const char *const POS_WORDS[UI_CSPOS_N] = { N_("Top left"), N_("Top right"), N_("Bottom left"), N_("Bottom right"),
                                                   N_("Where the camera has it") };

/* The light's and the parameters' settings: a name, and, a choice's,
 * the words of its values. The rest of them are told by their id. */
enum { K_NUM, K_SW, K_DD, K_SHUTTER, K_TIME, K_SLIDE };
typedef struct {
    const char *label;
    int         kind;
    const char *words[UI_WHITE_N];
} x_row_t;
static const x_row_t X[UI_CSX_N] = {
    [UI_CSX_WHITE] = { N_("Warm Light"), K_DD, { N_("Auto"), N_("On"), N_("By time"), N_("Off"), N_("Smart light"),
                                                 N_("Mood light"), N_("Music light") } },
    [UI_CSX_WHITE_FROM] = { N_("On from"), K_TIME, { 0 } },
    [UI_CSX_WHITE_TO] = { N_("On until"), K_TIME, { 0 } },
    [UI_CSX_WHITE_LEVEL] = { N_("Brightness"), K_NUM, { 0 } },
    [UI_CSX_WHITE_SECS] = { N_("Stays on, s"), K_NUM, { 0 } },
    [UI_CSX_WHITE_SENS] = { N_("Sensitivity"), K_NUM, { 0 } },
    [UI_CSX_WHITE_HOURS] = { N_("By time"), K_SW, { 0 } },
    [UI_CSX_BACKLIGHT] = { N_("Backlight mode"), K_DD, { N_("Off"), N_("On"), N_("Auto"), N_("Highlights"), "WDR" } },
    [UI_CSX_OVEREXPOSURE] = { N_("Overexposure guard"), K_SW, { 0 } },
    [UI_CSX_HIGHLIGHT] = { N_("Highlight suppression"), K_NUM, { 0 } },
    [UI_CSX_IRCUT] = { N_("IR-cut filter"), K_DD, { N_("With the infrared light"), N_("Auto") } },
    [UI_CSX_IRCUT_SWAP] = { N_("IR-cut reversed"), K_SW, { 0 } },
    [UI_CSX_DN_SWITCH] = { N_("Switching"), K_DD, { N_("Auto"), N_("Day"), N_("Night"), N_("By time") } },
    [UI_CSX_DAY_FROM] = { N_("Day from"), K_TIME, { 0 } },
    [UI_CSX_DAY_TO] = { N_("Day until"), K_TIME, { 0 } },
    [UI_CSX_DN_SENS] = { N_("Switching sensitivity"), K_NUM, { 0 } },
    [UI_CSX_SPECIAL_NIGHT] = { N_("Special night mode"), K_SW, { 0 } },
    [UI_CSX_DN_LEVEL] = { N_("Switching threshold"), K_NUM, { 0 } },
    [UI_CSX_EXPOSURE] = { N_("Shutter"), K_SHUTTER, { 0 } },
    [UI_CSX_EXP_MIN] = { N_("Shortest"), K_SHUTTER, { 0 } },
    [UI_CSX_EXP_MAX] = { N_("Longest"), K_SHUTTER, { 0 } },
    [UI_CSX_EXP_LEVEL] = { N_("Exposure level"), K_NUM, { 0 } },
    [UI_CSX_AE_SPEED] = { N_("Exposure sensitivity"), K_NUM, { 0 } },
    [UI_CSX_METERING] = { N_("Metering"), K_DD, { N_("Whole picture"), N_("Center") } },
    [UI_CSX_AGC] = { N_("Auto gain (AGC)"), K_SW, { 0 } },
    [UI_CSX_GAIN] = { N_("Gain"), K_SLIDE, { 0 } },
    [UI_CSX_SLOW] = { N_("Slow shutter"), K_DD, { N_("Off"), N_("Low"), N_("Medium"), N_("High") } },
    [UI_CSX_IRIS] = { N_("Auto iris"), K_SW, { 0 } },
    [UI_CSX_WB] = { N_("White balance"), K_DD, { N_("Auto"), N_("Indoor"), N_("Outdoor"), N_("Natural"), N_("Street lamps") } },
    [UI_CSX_FLICKER] = { N_("Anti-flicker"), K_SW, { 0 } },
    [UI_CSX_NR_DAY] = { N_("By day"), K_NUM, { 0 } },
    [UI_CSX_NR_NIGHT] = { N_("By night"), K_NUM, { 0 } },
    [UI_CSX_DEFOG] = { N_("Defog"), K_SW, { 0 } },
    [UI_CSX_DEFOG_LEVEL] = { N_("Defog level"), K_NUM, { 0 } },
    [UI_CSX_DIS] = { N_("Stabilization"), K_SW, { 0 } },
    [UI_CSX_LDC] = { N_("Lens correction"), K_SW, { 0 } },
    [UI_CSX_LOW_LIGHT] = { N_("Low light mode"), K_SW, { 0 } },
    [UI_CSX_CORRIDOR] = { N_("Corridor mode"), K_DD, { N_("Off"), N_("Corridor 1"), N_("Mirrored"), N_("Corridor 2") } },
    [UI_CSX_STYLE] = { N_("Style"), K_DD, { N_("Default"), N_("Style 1"), N_("Style 2"), N_("Soft"), N_("Vivid") } },
    [UI_CSX_VOLUME] = { N_("Speaker volume"), K_SLIDE, { 0 } },
    [UI_CSX_LIGHTS] = { N_("Light"), K_DD, { N_("Infrared"), N_("Warm Light"), N_("Smart Alert"), N_("Off") } },
    [UI_CSX_WDR_LEVEL] = { N_("WDR level"), K_NUM, { 0 } },
    [UI_CSX_MAINS] = { N_("Anti-flicker"), K_DD, { N_("Off"), N_("50 Hz"), N_("60 Hz") } },
    [UI_CSX_NR] = { N_("Level"), K_NUM, { 0 } },
};

static const char *word_of(const char *const *w, int n, int v) { return v >= 0 && v < n && w[v] ? _(w[v]) : "-"; }
const char *ui_camset_dn_word(int v) { return word_of(DN_WORDS, UI_DN_N, v); }
const char *ui_camset_codec_word(int v) { return v >= 0 && v < UI_CODEC_N ? CODEC_WORDS[v] : "-"; }
const char *ui_camset_quality_word(int v) { return v > 0 ? word_of(QUALITY_WORDS, 7, v) : "-"; }
const char *ui_camset_x_word(int id, int v) { return word_of(X[id].words, UI_WHITE_N, v); }
const char *ui_camset_x_label(int id) { return X[id].label; }

static int offered(ui_range_t r) { return r.min <= r.max; }

/* ---- widgets bound to the settings ---------------------------------------------------- */

/* What a widget says, for telling whether it was changed: one that cannot
 * show the camera's value (a number out of its range, a longer name) says
 * another from the start, which nobody chose. */
static unsigned says(const bind_t *b)
{
    switch (b->kind) {
    case B_NUM: return (unsigned)ui_set_number_get(b->w);
    case B_SLIDE: return (unsigned)lv_slider_get_value(b->w);
    case B_ROT: return lv_obj_has_state(b->w, LV_STATE_CHECKED);
    case B_TIME: return (unsigned)ui_read_clock(lv_textarea_get_text(b->w));
    case B_TEXT: {
        unsigned h = 2166136261u;
        for (const char *t = lv_textarea_get_text(b->w); *t; ++t) h = (h ^ (unsigned char)*t) * 16777619u;
        return h;
    }
    default: return 0;                  /* a switch, a list: whatever it is, it shows */
    }
}

static bind_t *bind(page_t *p, lv_obj_t *w, int kind, void *v)
{
    if (p->n >= BINDS_MAX) return NULL;
    bind_t *b = &p->b[p->n++];
    memset(b, 0, sizeof *b);
    b->w = w;
    b->kind = kind;
    b->v = v;
    b->x = -1;
    b->seen = says(b);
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
    p->bad_time = 0;
    for (int i = 0; i < p->n; ++i) {
        bind_t *b = &p->b[i];
        unsigned now = says(b);
        if (b->kind == B_TIME && (int)now < 0) p->bad_time = 1;
        if (b->kind != B_SW && b->kind != B_DD && b->kind != B_RES && now == b->seen) continue;
        b->seen = now;
        switch (b->kind) {
        case B_NUM: *(int *)b->v = ui_set_number_get(b->w); break;
        case B_SLIDE: *(int *)b->v = lv_slider_get_value(b->w); break;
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
            if (k >= 0 && k < b->n_map && b->map[k] >= 0 && b->map[k] < c->n_res) st->res = c->res[b->map[k]];
            break;
        }
        case B_TIME: {
            int t = (int)now;
            if (t >= 0) *(int *)b->v = t / 60;
            break;
        }
        case B_TEXT: snprintf(b->v, b->cap, "%s", lv_textarea_get_text(b->w)); break;
        }
    }
}

/* A drop-down of values, `v` selected; one that is none of them (the
 * camera's own, unnamed) is kept, as "-". */
static lv_obj_t *values(page_t *p, lv_obj_t *box, const char *opts, const int *map, int n, int *v, int w)
{
    char all[1024];
    bind_t t = { 0 };
    int sel = -1;
    for (int i = 0; i < n; ++i)
        if (map[i] == *v) sel = i;
    int other = sel < 0;
    if (other) t.map[t.n_map++] = *v;
    for (int i = 0; i < n && t.n_map < MAP_MAX; ++i) t.map[t.n_map++] = map[i];
    snprintf(all, sizeof all, "%s%s", other ? "-\n" : "", opts);
    lv_obj_t *d = ui_set_dropdown(p->s, box, all, other ? 0 : sel, w);
    bind_t *b = bind(p, d, B_DD, v);
    if (b) {
        memcpy(b->map, t.map, sizeof b->map);
        b->n_map = t.n_map;
    }
    return d;
}

/* A drop-down of the choices in `mask`, `v` selected; "where the camera
 * has it" kept when that is what it is now. */
static lv_obj_t *choices(page_t *p, lv_obj_t *box, const char *const *words, int n, unsigned mask, int *v, int w)
{
    char opts[512] = "";
    int map[8], m = 0;
    for (int i = 0; i < n && m < 8; ++i) {
        if (!(mask & 1u << i) && i != *v) continue;
        snprintf(opts + strlen(opts), sizeof opts - strlen(opts), "%s%s", opts[0] ? "\n" : "", _(words[i]));
        map[m++] = i;
    }
    return values(p, box, opts, map, m, v, w);
}

/* A shutter time: "1/50 s". */
static void shutter_text(int us, char *out, size_t cap)
{
    if (us <= 0) snprintf(out, cap, "%s", _("Auto"));
    else if (us >= 1000000) snprintf(out, cap, _("%d s"), us / 1000000);
    else snprintf(out, cap, _("1/%d s"), (1000000 + us / 2) / us);
}

static void number_row(page_t *p, lv_obj_t *sect, const char *label, const char *help, ui_range_t r, int *v)
{
    if (!offered(r)) return;
    lv_obj_t *box = ui_set_row(sect, label, help);
    bind(p, ui_set_number(p->s, box, *v, r.min, r.max), B_NUM, v);
}

static void slider_row(page_t *p, lv_obj_t *sect, const char *label, ui_range_t r, int *v)
{
    bind(p, ui_set_slider(p->s, ui_set_row(sect, label, NULL), *v, r.min, r.max), B_SLIDE, v);
}

static void switch_row(page_t *p, lv_obj_t *sect, const char *label, const char *help, int *v)
{
    lv_obj_t *box = ui_set_row(sect, label, help);
    bind(p, ui_set_switch(p->s, box, *v), B_SW, v);
}

/* A section made with its first row: none when the camera has nothing in it. */
typedef struct {
    lv_obj_t   *pane;
    const char *title;
    lv_obj_t   *box;
} sect_t;

static lv_obj_t *sect(sect_t *t)
{
    if (!t->box) t->box = ui_set_section(t->pane, t->title);
    return t->box;
}

static int on(ui_cs_x_t *v, int id) { return offered(g.cur.caps.x.r[id]) ? v->v[id] : -1; }

static void set_dead(const bind_t *b, int dead)
{
    /* a number's - and + with it */
    lv_obj_t *box = b->kind == B_NUM ? lv_obj_get_parent(b->w) : NULL;
    int n = box ? (int)lv_obj_get_child_count(box) : 1;
    for (int k = 0; k < n; ++k) {
        lv_obj_t *w = box ? lv_obj_get_child(box, k) : b->w;
        if (dead) lv_obj_add_state(w, LV_STATE_DISABLED);
        else lv_obj_remove_state(w, LV_STATE_DISABLED);
    }
}

/* What has no effect as the others stand cannot be changed. */
static void sync_x(page_t *p)
{
    ui_cs_x_t *v = &g.edit.x;
    for (int i = 0; i < p->n; ++i) {
        const bind_t *b = &p->b[i];
        int dead;
        switch (b->x) {
        case UI_CSX_WHITE_FROM:
        case UI_CSX_WHITE_TO:
            dead = on(v, UI_CSX_WHITE) != UI_WHITE_TIMER && on(v, UI_CSX_WHITE_HOURS) <= 0;
            break;
        case UI_CSX_DAY_FROM:
        case UI_CSX_DAY_TO: dead = on(v, UI_CSX_DN_SWITCH) != 3; break;
        /* One of the two, by the day/night mode; neither when it is not
         * the camera that switches. */
        case UI_CSX_DN_LEVEL:
        case UI_CSX_DN_SENS: {
            int lights = g.edit.image.daynight >= UI_DN_SMART;
            dead = on(v, UI_CSX_DN_SWITCH) > 0 ||
                   (offered(g.cur.caps.x.r[b->x == UI_CSX_DN_SENS ? UI_CSX_DN_LEVEL : UI_CSX_DN_SENS]) &&
                    lights != (b->x == UI_CSX_DN_SENS));
            break;
        }
        case UI_CSX_EXP_MIN:
        case UI_CSX_EXP_MAX: dead = on(v, UI_CSX_EXPOSURE) > 0; break;
        /* a level that is one of the backlight modes' */
        case UI_CSX_HIGHLIGHT: dead = (g.cur.caps.x.opts[UI_CSX_BACKLIGHT] & 1u << 3) && on(v, UI_CSX_BACKLIGHT) != 3; break;
        case UI_CSX_WDR_LEVEL: dead = on(v, UI_CSX_BACKLIGHT) != 4; break;
        case UI_CSX_DEFOG_LEVEL: dead = on(v, UI_CSX_DEFOG) == 0; break;
        case UI_CSX_N: dead = g.cur.caps.image.wdr && !g.edit.image.wdr; break;     /* WDR's level */
        default: continue;
        }
        set_dead(b, dead);
    }
}

static void sync_cb(lv_event_t *e)
{
    page_t *p = lv_event_get_user_data(e);
    collect(p);
    sync_x(p);
}

/* Setting `id` in `t`, where the camera offers it. */
static void x_row(page_t *p, sect_t *t, int id)
{
    const ui_cs_x_caps_t *c = &g.cur.caps.x;
    const x_row_t *d = &X[id];
    int *v = &g.edit.x.v[id], n0 = p->n;
    if (!offered(c->r[id])) return;
    if (d->kind == K_NUM) {
        number_row(p, sect(t), _(d->label), NULL, c->r[id], v);
    } else if (d->kind == K_SLIDE) {
        slider_row(p, sect(t), _(d->label), c->r[id], v);
    } else if (d->kind == K_SW) {
        switch_row(p, sect(t), _(d->label), NULL, v);
    } else if (d->kind == K_DD) {
        int n = 0;
        while (n < UI_WHITE_N && d->words[n]) ++n;
        choices(p, ui_set_row(sect(t), _(d->label), NULL), d->words, n, c->opts[id], v, 200);
    } else if (d->kind == K_TIME) {
        char s[24];
        ui_format_min(*v < 0 ? 0 : *v, s, sizeof s);
        bind(p, ui_set_text(p->s, ui_set_row(sect(t), _(d->label), NULL), s, 12, ui_fmt_12h() ? 116 : 90), B_TIME, v);
    } else {
        char opts[MAP_MAX * 16] = "", w[24];
        int map[MAP_MAX], m = 0, lim = id == UI_CSX_EXPOSURE ? c->n_fixed : c->n_shutters;
        if (id == UI_CSX_EXPOSURE) map[m++] = 0;
        for (int i = 0; i < lim && i < UI_CS_SHUTTERS; ++i) map[m++] = c->shutter[i];
        for (int i = 0; i < m; ++i) {
            shutter_text(map[i], w, sizeof w);
            snprintf(opts + strlen(opts), sizeof opts - strlen(opts), "%s%s", i ? "\n" : "", w);
        }
        values(p, ui_set_row(sect(t), _(d->label), NULL), opts, map, m, v, 160);
    }
    if (p->n > n0) {
        p->b[p->n - 1].x = id;
        if (d->kind != K_NUM && d->kind != K_TIME && d->kind != K_SLIDE)
            lv_obj_add_event_cb(p->b[p->n - 1].w, sync_cb, LV_EVENT_VALUE_CHANGED, p);
    }
}

static void x_rows(page_t *p, sect_t *t, const int *ids, size_t n)
{
    for (size_t i = 0; i < n; ++i) x_row(p, t, ids[i]);
}
#define X_ROWS(p, t, ...) x_rows(p, t, (const int[]){ __VA_ARGS__ }, sizeof((const int[]){ __VA_ARGS__ }) / sizeof(int))

/* ---- the camera: its state, reading, writing ------------------------------------------------ */

static void reopen_async(void *u)
{
    (void)u;
    ui_set_reopen(g.s);
}

static void start_read(void)
{
    int shown = g.cur.state == UI_CS_READY;
    ui_cs_t now;
    CS()->get(g.ch, &now);
    g.gen = now.gen;
    g.waiting = shown ? 3 : 1;
    g.sent = g.cur.set;
    if (CS()->read(g.ch) < 0) g.waiting = 0;
}

/* A write that came to nothing: the camera is still what was read of it. */
int ui_camset_failed(const ui_cs_t *got) { return got->state != UI_CS_READY || (!got->written && got->error[0]); }

static void result_of_write(int ch, const ui_cs_t *got)
{
    char cam[48];
    ui_chan_ref(ch, cam, sizeof cam);
    g.result[0] = 0;
    g.result_bad = 0;
    if (ui_camset_failed(got)) {
        snprintf(g.result, sizeof g.result, _("Not written: %s"), got->error[0] ? ui_tm(got->error) : _("the camera refused"));
        g.result_bad = 1;
        ui_toast(UI_TOAST_BAD, "%s: %s", cam, got->error[0] ? ui_tm(got->error) : _("the camera refused the settings"));
        return;
    }
    if (!got->written) {
        ui_toast(UI_TOAST_OK, _("%s already has these settings"), cam);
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
    if (!g.result[0] && got->restarting) ui_toast(UI_TOAST_OK, _("Written to %s: it restarts now"), cam);
    else if (!g.result[0]) ui_toast(UI_TOAST_OK, _("Written to %s and read back"), cam);
    else if (got->n_refused) ui_toast(UI_TOAST_WARN, _("%s refused part of it: %s"), cam, ui_tm(got->refused[0]));
    else ui_toast(UI_TOAST_WARN, _("%s answered, but reads back otherwise: %s"), cam, got->mismatch);
}

/* A write under way whose camera is no longer the one shown, or whose
 * window is closed: what it came to is still told. */
typedef struct {
    int      ch;
    unsigned gen;
} left_t;

static void left_cb(lv_timer_t *t)
{
    left_t *l = lv_timer_get_user_data(t);
    ui_cs_t got;
    if (CS()) CS()->get(l->ch, &got);
    if (CS() && (got.state == UI_CS_BUSY || got.gen == l->gen)) return;
    if (CS() && (got.written || got.error[0])) {
        char was[sizeof g.result];
        int bad = g.result_bad;
        memcpy(was, g.result, sizeof was);
        result_of_write(l->ch, &got);
        memcpy(g.result, was, sizeof was);      /* the page's own line stays */
        g.result_bad = bad;
    }
    lv_timer_delete(t);
    free(l);
}

static void write_left(void)
{
    if (g.waiting != 2) return;
    g.waiting = 0;
    left_t *l = malloc(sizeof *l);
    if (!l) return;
    *l = (left_t){ g.ch, g.gen };
    lv_timer_create(left_cb, POLL_MS, l);
}

/* Field by field: a resolution is the same size, or the same name. */
static int res_same(const ui_cs_res_t *a, const ui_cs_res_t *b)
{
    return a->w > 0 && b->w > 0 ? a->w == b->w && a->h == b->h : !strcmp(a->name, b->name);
}

static int stream_same(const ui_cs_stream_t *a, const ui_cs_stream_t *b)
{
    return res_same(&a->res, &b->res) && a->on == b->on && a->audio == b->audio && a->codec == b->codec && a->fps == b->fps && a->bitrate == b->bitrate && a->rc == b->rc &&
           a->gop == b->gop && a->profile == b->profile && a->quality == b->quality;
}

/* The camera keeps an area in its own steps: so near is the same, and less
 * than a pixel on the page. */
static int areas_same(const ui_cs_areas_t *a, const ui_cs_areas_t *b)
{
    if (a->n != b->n) return 0;
    for (int i = 0; i < a->n && i < UI_CS_AREAS; ++i) {
        const ui_cs_area_t *p = &a->a[i], *q = &b->a[i];
        if (abs(p->x - q->x) > 3 || abs(p->y - q->y) > 3 || abs(p->w - q->w) > 3 || abs(p->h - q->h) > 3 ||
            p->level != q->level)
            return 0;
    }
    return 1;
}

static int text_same(const ui_cs_texts_t *a, const ui_cs_texts_t *b, int i)
{
    return !strcmp(a->t[i].s, b->t[i].s) && (!a->t[i].s[0] || a->t[i].pos == b->t[i].pos);
}

/* The parts `a` and `b` set differently. */
static unsigned parts_of_diff(const ui_cs_set_t *a, const ui_cs_set_t *b)
{
    unsigned m = 0;
    if (memcmp(&a->image, &b->image, sizeof a->image)) m |= UI_CS_PART_IMAGE;
    for (int k = 0; k < UI_CS_STREAMS; ++k)
        if (!stream_same(&a->stream[k], &b->stream[k])) m |= UI_CS_PART_ENC;
    if (strcmp(a->osd.name, b->osd.name) || memcmp(&a->osd.title, &b->osd.title, sizeof a->osd.title) ||
        memcmp(&a->osd.time, &b->osd.time, sizeof a->osd.time))
        m |= UI_CS_PART_OSD;
    for (int i = 0; i < UI_CSX_N; ++i)
        if (a->x.v[i] != b->x.v[i]) m |= i <= UI_CSX_DN_LEVEL ? UI_CS_PART_LIGHT : UI_CS_PART_PARAM;
    if (!areas_same(&a->masks, &b->masks)) m |= UI_CS_PART_MASKS;
    if (!areas_same(&a->roi, &b->roi)) m |= UI_CS_PART_ROI;
    for (int i = 0; i < UI_CS_TEXTS; ++i)
        if (!text_same(&a->texts, &b->texts, i)) m |= UI_CS_PART_TEXTS;
    return m;
}

/* What was changed on the page since the write `g.sent` went out, over
 * what the camera answered. */
static void keep_edits(ui_cs_set_t *got)
{
    const ui_cs_set_t *e = &g.edit, *s = &g.sent;
#define KEEP(f) do { if (e->f != s->f) got->f = e->f; } while (0)
    int *gi = (int *)&got->image;
    const int *ei = (const int *)&e->image, *si = (const int *)&s->image;
    for (size_t i = 0; i < sizeof e->image / sizeof(int); ++i)
        if (ei[i] != si[i]) gi[i] = ei[i];
    for (int k = 0; k < UI_CS_STREAMS; ++k) {
        if (!res_same(&e->stream[k].res, &s->stream[k].res)) got->stream[k].res = e->stream[k].res;
        KEEP(stream[k].on);
        KEEP(stream[k].audio);
        KEEP(stream[k].codec);
        KEEP(stream[k].fps);
        KEEP(stream[k].bitrate);
        KEEP(stream[k].rc);
        KEEP(stream[k].gop);
        KEEP(stream[k].profile);
        KEEP(stream[k].quality);
    }
    if (strcmp(e->osd.name, s->osd.name)) memcpy(got->osd.name, e->osd.name, sizeof got->osd.name);
    KEEP(osd.title.on);
    KEEP(osd.title.pos);
    KEEP(osd.time.on);
    KEEP(osd.time.pos);
    for (int i = 0; i < UI_CSX_N; ++i) KEEP(x.v[i]);
#undef KEEP
    if (!areas_same(&e->masks, &s->masks)) got->masks = e->masks;
    if (!areas_same(&e->roi, &s->roi)) got->roi = e->roi;
    for (int i = 0; i < UI_CS_TEXTS; ++i)
        if (!text_same(&e->texts, &s->texts, i)) got->texts.t[i] = e->texts.t[i];
}

static void     head_state(const char *text, int busy);
static unsigned changed(int tab);
static void     write_now(page_t *p);

static void poll_cb(lv_timer_t *t)
{
    page_t *p = lv_timer_get_user_data(t);
    if (!g.waiting) return;
    ui_cs_t got;
    CS()->get(g.ch, &got);
    if (got.state == UI_CS_BUSY || got.gen == g.gen) return;
    int was = g.waiting, noted = g.result[0] != 0, rebuild = 1;
    if (was != 1) collect(p);
    g.waiting = 0;
    if (was == 2) result_of_write(g.ch, &got);
    int failed = was == 2 && ui_camset_failed(&got);
    if (was == 1 || (was == 3 && got.state != UI_CS_READY)) {
        g.cur = got;
        g.edit = got.set;
    } else if (failed) {
        if (got.state == UI_CS_READY) g.cur = got;      /* what was set stays on the page, to be saved again */
    } else if (got.state == UI_CS_READY) {
        /* The page shows what was asked for: it is made anew only when the
         * camera has something else, or something to say. */
        ui_cs_set_t now = got.set;
        keep_edits(&now);
        rebuild = noted || g.result[0] || memcmp(&got.caps, &g.cur.caps, sizeof got.caps) || parts_of_diff(&now, &g.edit);
        g.cur = got;
        g.edit = now;
    }
    int more = g.again_save && !failed && got.state == UI_CS_READY && !p->bad_time && changed(p->tab);
    g.again_save = 0;
    if (rebuild) lv_async_call(reopen_async, NULL);
    else head_state("", 0);
    if (more) write_now(p);
}

/* The camera's settings as last read, shown at once, and asked for again:
 * they may be old. */
static void load(void)
{
    memset(&g.cur, 0, sizeof g.cur);
    g.result[0] = 0;
    g.waiting = 0;
    g.again_save = 0;
    CS()->get(g.ch, &g.cur);
    g.edit = g.cur.set;
    start_read();
}

static void again_go(void *u)
{
    (void)u;
    load();
    lv_async_call(reopen_async, NULL);
}

/* The parts sub-page `tab` changed: from what the camera has, or, while a
 * write is out, from what that asked for. */
static unsigned changed(int tab)
{
    return parts_of_diff(&g.edit, g.waiting == 2 ? &g.sent : &g.cur.set) & TAB_PARTS[tab];
}

/* ---- the window's header: the camera, Read again, how it goes ------------------------------- */

static void head_state(const char *text, int busy)
{
    lv_label_set_text(g.state, text);
    if (busy) lv_obj_add_state(g.again, LV_STATE_DISABLED);
    else lv_obj_remove_state(g.again, LV_STATE_DISABLED);
}

static void again_cb(lv_event_t *e)
{
    (void)e;
    /* a sub-page of its own (Detection, Maintenance, Info) does not wait for the reading */
    if (!g.waiting || !g.page) ui_set_ask(g.s, again_go, NULL);
}

static void ch_go(void *u)
{
    int i = (int)(intptr_t)u;
    lv_dropdown_set_selected(g.dd, (uint32_t)i);
    write_left();
    g.ch = g.chans[i];
    again_go(NULL);
}

static void ch_cb(lv_event_t *e)
{
    (void)e;
    int i = (int)lv_dropdown_get_selected(g.dd), cur = 0;
    while (cur < g.n_chans - 1 && g.chans[cur] != g.ch) ++cur;
    if (i == cur) return;
    lv_dropdown_set_selected(g.dd, (uint32_t)cur);      /* till the question is answered */
    ui_set_ask(g.s, ch_go, (void *)(intptr_t)i);
}

/* All channels closed: the camera shown may have been written. */
static void all_closed(int wrote)
{
    if (wrote && g.page && g.s) again_go(NULL);
}

/* The cameras All channels lists: not those switched off in Channels. */
static int all_chans(int *out)
{
    int n = 0, sec = ui_set_section_index("cameras"), en = -1;
    const ui_section_t *cs = sec < 0 ? NULL : &ui_model()->sections[sec];
    for (int f = 0; cs && f < cs->n_fields; ++f)
        if (!strcmp(cs->fields[f].key, "enabled")) en = f;
    for (int i = 0; i < g.n_chans; ++i) {
        char v[8] = "";
        if (en >= 0) ui_model()->get_value(sec, g.chans[i], en, v, sizeof v);
        if (strcmp(v, "0")) out[n++] = g.chans[i];
    }
    return n;
}

static void all_go(void *u)
{
    (void)u;
    int on[64], n = all_chans(on);
    if (g.page) ui_camset_all_open(g.page->tab == UI_CAMSET_LIGHT, on, n, all_closed);
}

static void all_cb(lv_event_t *e)
{
    (void)e;
    ui_set_ask(g.s, all_go, NULL);
}

static void head_gone(lv_event_t *e)
{
    (void)e;
    write_left();
}

static void window_head(ui_set_t *s, lv_obj_t *box)
{
    char opts[64 * 56] = "";
    int sel = 0;
    for (int i = 0; i < g.n_chans; ++i) {
        char name[48];
        ui_chan_label(g.chans[i], name, sizeof name);
        size_t o = strlen(opts);
        snprintf(opts + o, sizeof opts - o, "%s%s", i ? "\n" : "", name);
        if (g.chans[i] == g.ch) sel = i;
    }
    g.s = s;
    g.dd = ui_set_dropdown(s, box, opts, sel, 260);
    lv_obj_set_style_max_width(g.dd, UI_PX(360), 0);
    lv_obj_add_event_cb(g.dd, ch_cb, LV_EVENT_VALUE_CHANGED, NULL);
    g.again = ui_set_button(s, box, LV_SYMBOL_REFRESH, NULL);
    lv_obj_add_event_cb(g.again, again_cb, LV_EVENT_CLICKED, NULL);
    g.all = ui_set_button(s, box, NULL, _("All channels"));
    lv_obj_add_event_cb(g.all, all_cb, LV_EVENT_CLICKED, NULL);
    g.state = ui_label(box, "", VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_add_event_cb(g.state, head_gone, LV_EVENT_DELETE, NULL);
}

/* Its button, on the sub-pages that have such a table. */
static void all_shown(int yes)
{
    int on[64];
    if (yes && all_chans(on)) lv_obj_remove_flag(g.all, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(g.all, LV_OBJ_FLAG_HIDDEN);
}

/* The camera's sub-stream as it is now, in a hole under the list of
 * sub-pages; while there is no picture, why. */
static void preview_cb(lv_timer_t *t)
{
    (void)t;
    if (g.pic_ch != g.ch) {
        ui_rect_t r[UI_MAX_CHANNELS];
        lv_area_t a;
        memset(r, 0, sizeof r);
        lv_obj_update_layout(g.pic);
        lv_obj_get_coords(g.pic, &a);
        r[g.ch] = (ui_rect_t){ a.x1, a.y1, lv_area_get_width(&a), lv_area_get_height(&a) };
        ui_live_tiles_lend(r, UI_MAX_CHANNELS);
        g.pic_ch = g.ch;
    }
    ui_chan_t st;
    ui_model()->chan_status(g.ch, &st);
    if (st.live) lv_obj_add_flag(g.pic_why, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_remove_flag(g.pic_why, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(g.pic_why, ui_chan_status_word(&st));
}

static void preview_gone(lv_event_t *e)
{
    lv_timer_delete(lv_event_get_user_data(e));
    g.pic = NULL;
    ui_live_tiles_again();
}

static void preview_make(ui_set_t *s)
{
    if (!ui_model()->show_tiles || ui_model()->fixed_tiles || ui_model()->menus_only) return;
    lv_obj_t *box = ui_set_under_nav(s, PREVIEW_W);
    g.pic = lv_obj_create(box);
    ui_plain(g.pic);
    ui_inert(g.pic);
    lv_obj_update_layout(box);
    lv_obj_set_size(g.pic, LV_PCT(100), lv_obj_get_content_width(box) * 9 / 16);
    ui_hole(g.pic);
    g.pic_why = ui_osd_text(g.pic, VG_FONT_MD_LV, VG_COLOR_TEXT, UI_OSD_BOX);
    lv_obj_center(g.pic_why);
    lv_obj_add_flag(g.pic_why, LV_OBJ_FLAG_HIDDEN);
    g.pic_ch = -1;
    lv_timer_t *t = lv_timer_create(preview_cb, PREVIEW_MS, NULL);
    lv_obj_add_event_cb(g.pic, preview_gone, LV_EVENT_DELETE, t);
    preview_cb(t);
}

/* The header's state, then whatever stops the page. 1 when the settings
 * can be shown. */
static int head(lv_obj_t *pane)
{
    char t[224];
    head_state(g.waiting == 2 ? _("Writing to the camera...") : g.waiting ? _("Reading the camera...") : "", g.waiting);
    if (!ui_allowed(UI_PERM_CAMERAS))
        ui_set_note(pane, _(LV_SYMBOL_WARNING "  Changing a camera's settings needs the cameras permission."), UI_C(WARN));
    if (g.result[0]) ui_set_note(pane, ui_tm(g.result), g.result_bad ? UI_C(WARN) : UI_C(TEXT2));
    /* Nothing to edit while the camera is read: what comes back replaces
     * it. A write leaves the page as it is. */
    if (g.waiting == 1) return 0;
    if (g.cur.state == UI_CS_OFF || g.cur.state == UI_CS_IDLE) {
        ui_set_note(pane, g.cur.state == UI_CS_OFF ? _("No camera on this channel, or it is switched off.")
                                                   : _("Not read yet."), UI_C(TEXT2));
        return 0;
    }
    if (g.cur.state != UI_CS_READY) {
        snprintf(t, sizeof t, g.cur.state == UI_CS_NONE ? _("The camera has no settings vigil can set: %s")
                                                        : _("The camera cannot be read: %s"), ui_tm(g.cur.error));
        ui_set_note(pane, t, UI_C(WARN));
        return 0;
    }
    return 1;
}

/* Said when no row was made. */
static void none_here(const page_t *p, lv_obj_t *pane)
{
    if (!p->n && !p->areas) ui_set_note(pane, _("This camera has none of these settings."), UI_C(TEXT2));
}

/* ---- the sub-pages ------------------------------------------------------------------------- */

static page_t *page_new(ui_set_t *s, int tab)
{
    page_t *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->s = s;
    p->tab = tab;
    g.page = p;
    all_shown(tab == UI_CAMSET_ENCODING || tab == UI_CAMSET_LIGHT);
    p->timer = lv_timer_create(poll_cb, POLL_MS, p);
    return p;
}

static void *light_open(ui_set_t *s, lv_obj_t *pane)
{
    page_t *p = page_new(s, UI_CAMSET_LIGHT);
    if (!p || !head(pane)) return p;
    lv_obj_t *col[2];
    ui_set_columns(pane, col);
    sect_t dn = { col[0], _("Day and night"), NULL }, bl = { col[0], _("Backlight"), NULL };
    sect_t wl = { col[1], _("Warm Light"), NULL };
    if (g.cur.caps.image.daynight) {
        choices(p, ui_set_row(sect(&dn), _("Mode"), NULL), DN_WORDS, UI_DN_N, g.cur.caps.image.daynight,
                &g.edit.image.daynight, 220);
        lv_obj_add_event_cb(p->b[p->n - 1].w, sync_cb, LV_EVENT_VALUE_CHANGED, p);
    }
    X_ROWS(p, &dn, UI_CSX_LIGHTS, UI_CSX_DN_SWITCH, UI_CSX_DAY_FROM, UI_CSX_DAY_TO, UI_CSX_DN_SENS, UI_CSX_DN_LEVEL,
           UI_CSX_SPECIAL_NIGHT, UI_CSX_IRCUT, UI_CSX_IRCUT_SWAP);
    X_ROWS(p, &bl, UI_CSX_BACKLIGHT, UI_CSX_OVEREXPOSURE, UI_CSX_HIGHLIGHT, UI_CSX_WDR_LEVEL);
    X_ROWS(p, &wl, UI_CSX_WHITE, UI_CSX_WHITE_HOURS, UI_CSX_WHITE_FROM, UI_CSX_WHITE_TO, UI_CSX_WHITE_LEVEL, UI_CSX_WHITE_SECS,
           UI_CSX_WHITE_SENS);
    sync_x(p);
    none_here(p, pane);
    return p;
}

static void *image_open(ui_set_t *s, lv_obj_t *pane)
{
    page_t *p = page_new(s, UI_CAMSET_IMAGE);
    if (!p || !head(pane)) return p;
    const ui_cs_image_caps_t *c = &g.cur.caps.image;
    ui_cs_image_t *v = &g.edit.image;
    lv_obj_t *col[2];
    ui_set_columns(pane, col);
    /* What XM's cameras call WDR is done in software: DWDR. */
    int dwdr = !strcmp(g.cur.backend[0], "netip");
    sect_t pic = { col[0], _("Picture"), NULL }, ex = { col[0], _("Exposure"), NULL }, ga = { col[0], _("Gain"), NULL };
    sect_t o = { col[1], _("Orientation"), NULL }, wd = { col[1], dwdr ? "DWDR" : "WDR", NULL };
    sect_t nr = { col[1], _("Noise reduction"), NULL }, en = { col[1], _("Enhancement"), NULL };
    sect_t so = { col[1], _("Sound"), NULL };
    const struct {
        const char *label;
        ui_range_t  r;
        int        *v;
    } k[] = {
        { _("Brightness"), c->brightness, &v->brightness }, { _("Contrast"), c->contrast, &v->contrast },
        { _("Saturation"), c->saturation, &v->saturation }, { _("Sharpness"), c->sharpness, &v->sharpness },
        { _("Hue"), c->hue, &v->hue },
    };
    for (size_t i = 0; i < sizeof k / sizeof k[0]; ++i)
        if (offered(k[i].r)) slider_row(p, sect(&pic), k[i].label, k[i].r, k[i].v);
    x_row(p, &pic, UI_CSX_STYLE);
    X_ROWS(p, &ex, UI_CSX_EXPOSURE, UI_CSX_EXP_MIN, UI_CSX_EXP_MAX, UI_CSX_EXP_LEVEL, UI_CSX_AE_SPEED, UI_CSX_METERING,
           UI_CSX_SLOW, UI_CSX_IRIS, UI_CSX_FLICKER, UI_CSX_MAINS);
    X_ROWS(p, &ga, UI_CSX_AGC, UI_CSX_GAIN);
    if (c->rotate_only && c->mirror && c->flip) {
        bind(p, ui_set_switch(s, ui_set_row(sect(&o), _("Turned 180 degrees"), NULL), v->mirror && v->flip), B_ROT, NULL);
    } else {
        if (c->mirror) switch_row(p, sect(&o), _("Mirror"), NULL, &v->mirror);
        if (c->flip) switch_row(p, sect(&o), _("Flip"), NULL, &v->flip);
    }
    x_row(p, &o, UI_CSX_CORRIDOR);
    if (c->wdr) {
        switch_row(p, sect(&wd), _("Enabled"), NULL, &v->wdr);
        lv_obj_add_event_cb(p->b[p->n - 1].w, sync_cb, LV_EVENT_VALUE_CHANGED, p);
    }
    if (offered(c->wdr_level)) {
        number_row(p, sect(&wd), _("Level"), NULL, c->wdr_level, &v->wdr_level);
        p->b[p->n - 1].x = UI_CSX_N;
    }
    X_ROWS(p, &nr, UI_CSX_NR_DAY, UI_CSX_NR_NIGHT, UI_CSX_NR);
    X_ROWS(p, &en, UI_CSX_WB, UI_CSX_DEFOG, UI_CSX_DEFOG_LEVEL, UI_CSX_DIS, UI_CSX_LDC, UI_CSX_LOW_LIGHT);
    X_ROWS(p, &so, UI_CSX_VOLUME);
    sync_x(p);
    none_here(p, pane);
    return p;
}

/* ---- Encode ------------------------------------------------------------------------------- */

static bind_t *bind_of(page_t *p, const lv_obj_t *w)
{
    for (int i = 0; w && i < p->n; ++i)
        if (p->b[i].w == w) return &p->b[i];
    return NULL;
}

/* A drop-down's options again: `n` of them, each one's value and text. */
typedef struct {
    int    map[MAP_MAX], n;
    char   text[2048];
} opts_t;

static void opt(opts_t *o, int value, const char *text)
{
    size_t l = strlen(o->text);
    if (o->n >= MAP_MAX || l + strlen(text) + 2 > sizeof o->text) return;
    snprintf(o->text + l, sizeof o->text - l, "%s%s", o->n ? "\n" : "", text);
    o->map[o->n++] = value;
}

/* `now` selected; one that is none of them stays first, as `other`. */
static void refill(page_t *p, lv_obj_t *w, const opts_t *o, int now, const char *other)
{
    bind_t *b = bind_of(p, w);
    if (!b) return;
    opts_t all = { { 0 }, 0, "" };
    int sel = -1;
    for (int i = 0; i < o->n; ++i)
        if (o->map[i] == now) sel = i;
    if (sel < 0 && other) {
        opt(&all, now, other);
        sel = 0;
        for (const char *t = o->text; all.n <= o->n && all.n < MAP_MAX;) {
            const char *e = strchr(t, '\n');
            char one[64];
            snprintf(one, sizeof one, "%.*s", e ? (int)(e - t) : (int)strlen(t), t);
            opt(&all, o->map[all.n - 1], one);
            if (!e) break;
            t = e + 1;
        }
        o = &all;
    }
    memcpy(b->map, o->map, sizeof b->map);
    b->n_map = o->n;
    if (strcmp(lv_dropdown_get_options(w), o->text)) lv_dropdown_set_options(w, o->text);
    lv_dropdown_set_selected(w, (uint32_t)(sel < 0 ? 0 : sel));
}

/* The frame rates up to `max`: each, or of a long range the usual ones. */
static void fps_options(opts_t *o, int min, int max)
{
    static const int usual[] = { 1, 2, 3, 5, 6, 8, 10, 12, 15, 18, 20, 25, 30, 40, 50, 60, 90, 100, 120 };
    char t[16];
    if (max - min < FPS_ALL) {
        for (int f = min; f <= max; ++f) {
            snprintf(t, sizeof t, "%d", f);
            opt(o, f, t);
        }
        return;
    }
    for (size_t i = 0; i < sizeof usual / sizeof usual[0]; ++i)
        if (usual[i] >= min && usual[i] <= max) {
            snprintf(t, sizeof t, "%d", usual[i]);
            opt(o, usual[i], t);
        }
}

/* The widgets after what was chosen: what each may still be, what has no
 * effect as the others stand greyed. */
static void enc_show(page_t *p)
{
    char t[48];
    const ui_cs_caps_t *caps = &g.cur.caps;
    p->filling = 1;
    for (int s = 0; s < UI_CS_STREAMS; ++s) {
        const ui_cs_stream_caps_t *c = &caps->stream[s];
        ui_cs_stream_t *v = &g.edit.stream[s];
        lv_obj_t *const *w = p->enc[s].w;
        if (!c->present) continue;
        if (w[E_RES]) {
            opts_t o = { { 0 }, 0, "" };
            unsigned ok = CS()->res_ok(caps, &g.edit, s);
            for (int i = 0; i < c->n_res; ++i)
                if (ok & 1u << i) {
                    res_text(&c->res[i], t, sizeof t);
                    opt(&o, i, t);
                }
            res_text(&v->res, t, sizeof t);
            refill(p, w[E_RES], &o, res_index(c, &v->res), t);
        }
        if (w[E_FPS]) {
            opts_t o = { { 0 }, 0, "" };
            fps_options(&o, c->fps.min, CS()->fps_max(caps, &g.edit, s));
            snprintf(t, sizeof t, "%d", v->fps);
            refill(p, w[E_FPS], &o, v->fps, t);
        }
        if (w[E_PROFILE]) {
            opts_t o = { { 0 }, 0, "" };
            unsigned m = CS()->codec_profiles(caps, &g.edit, s);
            if (m && (v->profile < 0 || v->profile >= UI_PROF_N || !(m & 1u << v->profile)))
                v->profile = m & 1u << UI_PROF_MAIN ? UI_PROF_MAIN : __builtin_ctz(m);
            for (int k = 0; k < UI_PROF_N; ++k)
                if (m & 1u << k) opt(&o, k, _(PROF_WORDS[k]));
            if (!m) opt(&o, v->profile, "-");
            refill(p, w[E_PROFILE], &o, v->profile, "-");
        }
        int fixed = CS()->rate_by_quality(caps, &g.edit, s);
        if (w[E_BITRATE] && fixed) {
            snprintf(t, sizeof t, "%d", v->bitrate);
            if (strcmp(lv_textarea_get_text(w[E_BITRATE]), t)) lv_textarea_set_text(w[E_BITRATE], t);
        }
        for (int k = 0; k < E_N; ++k) {
            const bind_t *b = bind_of(p, w[k]);
            if (!b) continue;
            int dead = k == E_ON ? c->enable != UI_CS_EN_SET : !v->on;
            if (k == E_BITRATE) dead |= fixed;
            if (k == E_QUALITY) dead |= caps->vbr_fps > 0 && v->rc == UI_RC_CBR;
            if (k == E_PROFILE) dead |= !CS()->codec_profiles(caps, &g.edit, s);
            set_dead(b, dead);
        }
    }
    p->filling = 0;
    for (int i = 0; i < p->n; ++i) p->b[i].seen = says(&p->b[i]);
}

static void enc_cb(lv_event_t *e)
{
    page_t *p = lv_event_get_user_data(e);
    if (p->filling) return;
    collect(p);
    const lv_obj_t *t = lv_event_get_target(e);
    int s = 0;
    for (int k = 0; k < E_N; ++k)
        if (p->enc[1].w[k] == t) s = 1;
    CS()->fit(&g.cur.caps, &g.cur.set, &g.edit, s);
    enc_show(p);
}

static void stream_section(page_t *p, lv_obj_t *pane, int s)
{
    const ui_cs_stream_caps_t *c = &g.cur.caps.stream[s];
    ui_cs_stream_t *v = &g.edit.stream[s];
    lv_obj_t **w = p->enc[s].w;
    if (!c->present) return;
    lv_obj_t *sec = ui_set_section(pane, s ? _("Sub-stream") : _("Main stream"));
#define ROW(l) ui_set_row(sec, l, NULL)
    if (c->enable != UI_CS_EN_NONE) bind(p, w[E_ON] = ui_set_switch(p->s, ROW(_("Enabled")), v->on), B_SW, &v->on);
    if (c->audio) bind(p, w[E_AUDIO] = ui_set_switch(p->s, ROW(_("Sound")), v->audio), B_SW, &v->audio);
    if (c->codecs) w[E_CODEC] = choices(p, ROW(_("Codec")), CODEC_WORDS, UI_CODEC_N, c->codecs, &v->codec, 160);
    /* These three filled by enc_show. */
    if (c->n_res) bind(p, w[E_RES] = ui_set_dropdown(p->s, ROW(_("Resolution")), "-", 0, 200), B_RES, v);
    if (offered(c->fps)) bind(p, w[E_FPS] = ui_set_dropdown(p->s, ROW(_("Frame rate")), "-", 0, 100), B_DD, &v->fps);
    if (c->rcs) w[E_RC] = choices(p, ROW(_("Bitrate mode")), RC_WORDS, UI_RC_N, c->rcs, &v->rc, 200);
    if (offered(c->quality)) {
        if (c->quality.min == 1 && c->quality.max == 6) {
            w[E_QUALITY] = choices(p, ROW(_("Quality")), QUALITY_WORDS, 7, 0x7E, &v->quality, 160);
        } else {
            number_row(p, sec, _("Quality"), NULL, c->quality, &v->quality);
            w[E_QUALITY] = p->b[p->n - 1].w;
        }
    }
    if (offered(c->bitrate)) {
        number_row(p, sec, _("Bitrate, kbit/s"), NULL, c->bitrate, &v->bitrate);
        w[E_BITRATE] = p->b[p->n - 1].w;
    }
    if (offered(c->gop)) {
        number_row(p, sec, c->gop_secs ? _("GOP, s") : _("GOP, frames"), NULL, c->gop, &v->gop);
        w[E_GOP] = p->b[p->n - 1].w;
    }
    if (c->profiles[UI_CODEC_H264] || c->profiles[UI_CODEC_H265])
        bind(p, w[E_PROFILE] = ui_set_dropdown(p->s, ROW(_("Profile")), "-", 0, 160), B_DD, &v->profile);
#undef ROW
    for (int k = 0; k < E_N; ++k)
        if (w[k]) lv_obj_add_event_cb(w[k], enc_cb, LV_EVENT_VALUE_CHANGED, p);
}

static void *enc_open(ui_set_t *s, lv_obj_t *pane)
{
    page_t *p = page_new(s, UI_CAMSET_ENCODING);
    if (!p || !head(pane)) return p;
    if (!g.cur.caps.stream[0].present) {
        none_here(p, pane);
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
    lv_obj_t *col[2];
    ui_set_columns(pane, col);
    stream_section(p, col[0], 0);
    stream_section(p, col[1], 1);
    enc_show(p);
    return p;
}

static void position_row(page_t *p, lv_obj_t *sec, unsigned mask, int *pos)
{
    if (!mask) return;
    choices(p, ui_set_row(sec, _("Position"), NULL), POS_WORDS, UI_CSPOS_N, mask, pos, 300);
}

static void *osd_open(ui_set_t *s, lv_obj_t *pane)
{
    page_t *p = page_new(s, UI_CAMSET_OSD);
    if (!p || !head(pane)) return p;
    const ui_cs_osd_caps_t *c = &g.cur.caps.osd;
    const ui_cs_texts_caps_t *tc = &g.cur.caps.texts;
    ui_cs_osd_t *v = &g.edit.osd;
    int own = c->name_len || c->name_switch || c->time_switch || c->positions;
    lv_obj_t *sec = own ? ui_set_section(pane, _("Channel name")) : NULL;
    if (c->name_len) {
        lv_obj_t *box = ui_set_row(sec, _("Name"), NULL);
        bind_t *b = bind(p, ui_set_text(s, box, v->name, c->name_len, 360), B_TEXT, v->name);
        if (b) b->cap = sizeof v->name;
    }
    if (c->name_switch) switch_row(p, sec, _("Shown"), NULL, &v->title.on);
    if (own) {
        position_row(p, sec, c->positions, &v->title.pos);
        sec = ui_set_section(pane, _("Date and time"));
        if (c->time_switch) switch_row(p, sec, _("Shown"), NULL, &v->time.on);
        position_row(p, sec, c->positions, &v->time.pos);
    }
    if (tc->max > 0) sec = ui_set_section(pane, _("Text"));
    for (int i = 0; i < tc->max && i < UI_CS_TEXTS; ++i) {
        char l[32], *t = g.edit.texts.t[i].s;
        int *pos = &g.edit.texts.t[i].pos;
        snprintf(l, sizeof l, _("Line %d"), i + 1);
        lv_obj_t *box = ui_set_hbox(ui_set_row(sec, l, NULL));
        bind_t *b = bind(p, ui_set_text(s, box, t, tc->len, 360), B_TEXT, t);
        if (b) b->cap = sizeof g.edit.texts.t[i].s;
        if (tc->positions && !t[0] && !(tc->positions & 1u << *pos)) *pos = __builtin_ctz(tc->positions);
        if (tc->positions) choices(p, box, POS_WORDS, UI_CSPOS_N, tc->positions, pos, 200);
    }
    none_here(p, pane);
    return p;
}

static void *areas_open(ui_set_t *s, lv_obj_t *pane, int tab, const ui_cs_areas_caps_t *c, ui_cs_areas_t *v)
{
    page_t *p = page_new(s, tab);
    if (!p || !head(pane)) return p;
    if (c->max > 0) p->areas = ui_areas_open(s, pane, g.ch, c, v, tab == UI_CAMSET_MASKS);
    else none_here(p, pane);
    return p;
}

static void *masks_open(ui_set_t *s, lv_obj_t *pane)
{
    return areas_open(s, pane, UI_CAMSET_MASKS, &g.cur.caps.masks, &g.edit.masks);
}

static void *roi_open(ui_set_t *s, lv_obj_t *pane)
{
    return areas_open(s, pane, UI_CAMSET_ROI, &g.cur.caps.roi, &g.edit.roi);
}

static int dirty(void *st)
{
    page_t *p = st;
    if (!p || g.cur.state != UI_CS_READY) return 0;
    /* What a write took is the camera's now, whatever it answers. */
    if (g.waiting == 1) return 0;
    collect(p);
    return changed(p->tab) != 0 || p->bad_time;
}

static void write_now(page_t *p)
{
    ui_cs_t now;
    CS()->get(g.ch, &now);
    if (CS()->write(g.ch, changed(p->tab), g.waiting == 2 ? &g.sent : &g.cur.set, &g.edit) < 0) {
        ui_toast(UI_TOAST_BAD, _("The camera is busy: try again"));
        return;
    }
    g.gen = now.gen;
    g.waiting = 2;
    g.sent = g.edit;
    head_state(_("Writing to the camera..."), 1);
}

static int save(void *st)
{
    page_t *p = st;
    if (!p || g.waiting == 1 || g.cur.state != UI_CS_READY) return -1;
    if (!ui_allowed(UI_PERM_CAMERAS)) {
        ui_toast(UI_TOAST_WARN, _("Changing a camera's settings needs the cameras permission"));
        return -1;
    }
    collect(p);
    if (p->bad_time) {
        char hint[24];
        ui_time_hint(0, hint, sizeof hint);
        ui_toast(UI_TOAST_WARN, _("Enter the time as %s"), hint);
        return -1;
    }
    if (!changed(p->tab)) return 0;
    if (g.waiting) g.again_save = 1;    /* after the one under way */
    else write_now(p);
    return 1;
}

static void cancel(void *st)
{
    page_t *p = st;
    if (!p || g.waiting == 1) return;
    g.edit = g.waiting ? g.sent : g.cur.set;
    g.again_save = 0;
    lv_async_call(reopen_async, NULL);
}

static void close_page(void *st)
{
    page_t *p = st;
    if (!p) return;
    lv_async_call_cancel(reopen_async, NULL);
    ui_areas_close(p->areas);
    if (p->timer) lv_timer_delete(p->timer);
    if (g.page == p) g.page = NULL;
    free(p);
}

/* Detection: the camera's own (ui_detect.c), read and written apart. */
static void *det_open(ui_set_t *s, lv_obj_t *pane)
{
    head_state("", 0);
    all_shown(0);
    return ui_det_open(s, pane, g.ch);
}

static void det_close(void *st)
{
    lv_async_call_cancel(reopen_async, NULL);
    ui_det_close(st);
}

/* ---- Maintenance and Info: asked of the camera one at a time ------------------------------- */

#define LOG_PAGE 50                     /* lines shown at once */

typedef struct {
    ui_set_t    *s;
    int         ch;                     /* the camera asked, whichever the header is at by then */
    int          info;                  /* the Info sub-page, not Maintenance */
    lv_timer_t  *timer;
    unsigned     want;                  /* bits 1 << UI_CM_* still to ask for */
    unsigned     id;                    /* asked, its answer waited for; 0 none */
    int          what;
    int          days, from, n;         /* the log: its range, the first line shown, how many */
    ui_cm_log_t *log;
    lv_obj_t    *range, *newer, *pos, *older, *table, *up_btn, *up_msg, *rb_btn, *rb_msg, *df_btn, *df_msg, *pane;
} maint_t;

static const int DAYS[] = { 1, 3, 7, 30 };

static void able(lv_obj_t *w, int yes)
{
    if (yes) lv_obj_remove_state(w, LV_STATE_DISABLED);
    else lv_obj_add_state(w, LV_STATE_DISABLED);
}

/* "2026-05-25 14:45:45", the camera's, in the chosen format. */
static void when_text(const char *iso, char *out, size_t cap)
{
    struct tm tm = { 0 };
    if (sscanf(iso, "%d-%d-%d %d:%d:%d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec) == 6 &&
        tm.tm_mon >= 1 && tm.tm_mon <= 12) {
        tm.tm_year -= 1900;
        --tm.tm_mon;
        ui_format_datetime(&tm, 1, out, cap);
    } else {
        snprintf(out, cap, "%s", iso);
    }
}

static lv_obj_t *log_cell(lv_obj_t *row, const char *text, int w, int head)
{
    lv_obj_t *c = ui_label(row, text, VG_FONT_SM_LV, head ? UI_C(TEXT2) : UI_C(TEXT));
    if (w) lv_obj_set_width(c, UI_PX(w));
    else {
        lv_obj_set_width(c, 0);
        lv_obj_set_flex_grow(c, 1);
    }
    lv_obj_set_height(c, lv_font_get_line_height(VG_FONT_SM_LV));
    lv_label_set_long_mode(c, LV_LABEL_LONG_DOT);
    return c;
}

static void log_row(lv_obj_t *table, const char *when, const char *type, const char *user, const char *text, int head)
{
    lv_obj_t *r = lv_obj_create(table);
    ui_plain(r);
    ui_inert(r);
    lv_obj_set_size(r, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_ver(r, UI_PX(3), 0);
    lv_obj_set_style_pad_column(r, VG_SPACE_MD, 0);
    lv_obj_set_style_border_color(r, UI_C(LINE), 0);
    lv_obj_set_style_border_side(r, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(r, 1, 0);
    lv_obj_set_layout(r, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
    ui_tnum(log_cell(r, when, ui_fmt_12h() ? 230 : 200, head));
    log_cell(r, type, 130, head);
    log_cell(r, user, 100, head);
    log_cell(r, text, 0, head);
}

static void log_show(maint_t *m)
{
    lv_obj_clean(m->table);
    log_row(m->table, _("Time"), _("Type"), _("User"), _("Details"), 1);
    int end = m->from + LOG_PAGE < m->n ? m->from + LOG_PAGE : m->n;
    for (int i = m->from; i < end; ++i) {
        const ui_cm_log_t *l = &m->log[i];
        char t[48];
        when_text(l->time, t, sizeof t);
        log_row(m->table, t, l->type, l->user, l->text, 0);
    }
    if (!m->n && m->log) ui_set_empty(m->table, _("No entries."));
    able(m->newer, m->from > 0);
    able(m->older, end < m->n);
    char t[48] = "";
    if (m->n) snprintf(t, sizeof t, _("%d-%d of %d"), m->from + 1, end, m->n);
    lv_label_set_text(m->pos, t);
}

static void log_page_cb(lv_event_t *e)
{
    maint_t *m = lv_event_get_user_data(e);
    m->from += lv_event_get_target(e) == m->older ? LOG_PAGE : -LOG_PAGE;
    if (m->from < 0) m->from = 0;
    log_show(m);
    lv_obj_scroll_to_y(m->pane, 0, LV_ANIM_OFF);
}

static void info_fill(maint_t *m, const ui_cm_info_t *i)
{
    char now[48], built[48], run[48] = "-";
    when_text(i->time, now, sizeof now);
    when_text(i->built, built, sizeof built);
    if (i->run_min >= 1440) snprintf(run, sizeof run, _("%lld d %02lld h"), i->run_min / 1440, i->run_min / 60 % 24);
    else if (i->run_min >= 0) snprintf(run, sizeof run, _("%lld h %02lld min"), i->run_min / 60, i->run_min % 60);
    lv_obj_t *col[2];
    ui_set_columns(m->pane, col);
    lv_obj_t *a = ui_set_section(col[0], _("Device")), *b = ui_set_section(col[1], _("Network and time"));
    const struct {
        lv_obj_t   *in;
        const char *label, *v;
    } k[] = {
        { a, _("Model"), i->model }, { a, _("Hardware"), i->hardware }, { a, _("Firmware"), i->firmware },
        { a, _("Build date"), built }, { a, _("Serial no."), i->serial }, { b, _("IP address"), i->ip },
        { b, "MAC", i->mac }, { b, _("Camera time"), now }, { b, _("Run time"), run },
    };
    for (size_t n = 0; n < sizeof k / sizeof k[0]; ++n) ui_set_info(k[n].in, k[n].label, k[n].v[0] ? k[n].v : "-");
}

static void maint_answer(maint_t *m, const ui_cm_t *r)
{
    int ok = r->state == UI_CM_DONE;
    char t[768];
    if (m->what == UI_CM_INFO) {
        if (ok) info_fill(m, &r->info);
        else ui_set_note(m->pane, ui_tm(r->error), UI_C(WARN));
    } else if (m->what == UI_CM_LOG) {
        m->n = m->from = 0;
        free(m->log);
        m->log = ok ? malloc(sizeof *m->log * (size_t)(r->n_log > 0 ? r->n_log : 1)) : NULL;
        if (m->log) m->n = CS()->maint_log(0, m->log, r->n_log);
        log_show(m);
        if (!ok) ui_set_empty(m->table, ui_tm(r->error));
    } else if (m->what == UI_CM_UPDATE) {
        able(m->up_btn, 1);
        if (!ok) {
            snprintf(t, sizeof t, "%s", ui_tm(r->error));
        } else if (!r->update.newer) {
            snprintf(t, sizeof t, "%s", _("No update found"));
        } else {
            int o = snprintf(t, sizeof t, _("Newer firmware: %s"), r->update.version);
            char sz[32];
            ui_set_size_text((unsigned long long)r->update.size, sz, sizeof sz);
            if (r->update.date[0]) o += snprintf(t + o, sizeof t - (size_t)o, ", %s", r->update.date);
            if (r->update.size > 0) o += snprintf(t + o, sizeof t - (size_t)o, ", %s", sz);
            if (r->update.notes[0]) snprintf(t + o, sizeof t - (size_t)o, "\n%s", r->update.notes);
        }
        lv_label_set_text(m->up_msg, t);
        lv_obj_set_style_text_color(m->up_msg, ok ? UI_C(TEXT) : UI_C(WARN), 0);
    } else if (m->what == UI_CM_REBOOT) {
        able(m->rb_btn, 1);
        lv_label_set_text(m->rb_msg, ok ? _("The camera restarts") : ui_tm(r->error));
        lv_obj_set_style_text_color(m->rb_msg, ok ? UI_C(TEXT) : UI_C(WARN), 0);
    } else if (m->what == UI_CM_DEFAULTS) {
        able(m->df_btn, 1);
        lv_label_set_text(m->df_msg, ok ? _("Defaults restored") : ui_tm(r->error));
        lv_obj_set_style_text_color(m->df_msg, ok ? UI_C(TEXT) : UI_C(WARN), 0);
        if (ok) {                       /* what the other sub-pages show is no more */
            memset(&g.cur, 0, sizeof g.cur);
            g.result[0] = 0;
            start_read();
        }
    }
}

/* One question at a time, what changes the camera first. */
static void maint_next(maint_t *m)
{
    static const int order[] = { UI_CM_DEFAULTS, UI_CM_REBOOT, UI_CM_UPDATE, UI_CM_LOG, UI_CM_INFO };
    for (size_t i = 0; i < sizeof order / sizeof order[0] && !m->id; ++i) {
        if (!(m->want & 1u << order[i])) continue;
        m->want &= ~(1u << order[i]);
        m->what = order[i];
        m->id = CS()->maint(m->ch, m->what, m->days);
    }
    head_state(m->id ? _("Asking the camera...") : "", m->id != 0);
}

static void maint_tick(lv_timer_t *t)
{
    maint_t *m = lv_timer_get_user_data(t);
    if (m->id) {
        ui_cm_t r;
        CS()->maint_get(&r);
        if (r.id == m->id && r.state == UI_CM_BUSY) return;
        unsigned id = m->id;
        m->id = 0;
        if (r.id == id) maint_answer(m, &r);
    }
    maint_next(m);
}

static void range_cb(lv_event_t *e)
{
    maint_t *m = lv_event_get_user_data(e);
    m->days = DAYS[lv_dropdown_get_selected(m->range) & 3];
    m->want |= 1u << UI_CM_LOG;
}

static void update_cb(lv_event_t *e)
{
    maint_t *m = lv_event_get_user_data(e);
    m->want |= 1u << UI_CM_UPDATE;
    able(m->up_btn, 0);
    lv_label_set_text(m->up_msg, _("Checking..."));
    lv_obj_set_style_text_color(m->up_msg, UI_C(TEXT2), 0);
}

static void reboot_yes(void *u)
{
    maint_t *m = u;
    m->want |= 1u << UI_CM_REBOOT;
    able(m->rb_btn, 0);
}

static void defaults_yes(void *u)
{
    maint_t *m = u;
    m->want |= 1u << UI_CM_DEFAULTS;
    able(m->df_btn, 0);
}

/* Both asked about: neither can be taken back. */
static void reboot_cb(lv_event_t *e)
{
    maint_t *m = lv_event_get_user_data(e);
    int df = lv_event_get_target(e) == m->df_btn;
    if (!ui_allowed(UI_PERM_CAMERAS)) {
        ui_toast(UI_TOAST_WARN, _("Changing a camera's settings needs the cameras permission"));
        return;
    }
    static char q[256];
    char cam[48];
    ui_chan_ref(m->ch, cam, sizeof cam);
    snprintf(q, sizeof q, df ? _("Restore the default settings of %s? Its address and password stay.")
                             : _("Reboot the camera %s?"), cam);
    ui_confirm(q, df ? _("Restore") : _("Reboot"), df ? defaults_yes : reboot_yes, m);
}

static maint_t *maint_new(ui_set_t *s, lv_obj_t *pane, int info)
{
    ui_set_hide_actions(s);
    maint_t *m = calloc(1, sizeof *m);
    if (!m) return NULL;
    m->s = s;
    m->ch = g.ch;
    m->pane = pane;
    m->info = info;
    m->days = DAYS[0];
    m->want = 1u << (info ? UI_CM_INFO : UI_CM_LOG);
    m->timer = lv_timer_create(maint_tick, POLL_MS, m);
    head_state(_("Asking the camera..."), 1);
    all_shown(0);
    return m;
}

/* A row's message beside its button. */
static lv_obj_t *message(lv_obj_t *box)
{
    lv_obj_t *l = ui_label(box, "", VG_FONT_SM_LV, UI_C(TEXT));
    lv_obj_set_width(l, 0);
    lv_obj_set_flex_grow(l, 1);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    return l;
}

static void *maint_open(ui_set_t *s, lv_obj_t *pane)
{
    maint_t *m = maint_new(s, pane, 0);
    if (!m) return NULL;
    lv_obj_t *top = ui_set_section(pane, _("Maintenance"));
    lv_obj_set_style_pad_row(top, VG_SPACE_SM, 0);
    lv_obj_t *r = ui_set_hbox(top);
    lv_obj_set_width(r, LV_PCT(100));
    m->up_btn = ui_set_button(s, r, LV_SYMBOL_DOWNLOAD, _("Check updates"));
    lv_obj_add_event_cb(m->up_btn, update_cb, LV_EVENT_CLICKED, m);
    m->up_msg = message(r);
    r = ui_set_hbox(top);
    lv_obj_set_width(r, LV_PCT(100));
    m->rb_btn = ui_set_button(s, r, LV_SYMBOL_POWER, _("Reboot"));
    lv_obj_add_event_cb(m->rb_btn, reboot_cb, LV_EVENT_CLICKED, m);
    m->rb_msg = message(r);
    r = ui_set_hbox(top);
    lv_obj_set_width(r, LV_PCT(100));
    m->df_btn = ui_set_button(s, r, LV_SYMBOL_LOOP, _("Restore defaults"));
    lv_obj_add_event_cb(m->df_btn, reboot_cb, LV_EVENT_CLICKED, m);
    m->df_msg = message(r);

    lv_obj_t *lg = ui_set_section(pane, _("Camera log"));
    lv_obj_set_style_pad_row(lg, VG_SPACE_SM, 0);
    r = ui_set_hbox(lg);
    m->range = ui_set_dropdown(s, r, _("Today\n3 days\n7 days\n30 days"), 0, 150);
    lv_obj_add_event_cb(m->range, range_cb, LV_EVENT_VALUE_CHANGED, m);
    m->newer = ui_set_button(s, r, LV_SYMBOL_LEFT, _("Newer"));
    lv_obj_add_event_cb(m->newer, log_page_cb, LV_EVENT_CLICKED, m);
    m->pos = ui_label(r, "", VG_FONT_SM_LV, UI_C(TEXT2));
    ui_tnum(m->pos);
    lv_obj_set_style_min_width(m->pos, UI_PX(120), 0);
    lv_obj_set_style_text_align(m->pos, LV_TEXT_ALIGN_CENTER, 0);
    m->older = ui_set_button(s, r, NULL, _("Older " LV_SYMBOL_RIGHT));
    lv_obj_add_event_cb(m->older, log_page_cb, LV_EVENT_CLICKED, m);
    m->table = lv_obj_create(lg);
    ui_plain(m->table);
    ui_inert(m->table);
    lv_obj_set_size(m->table, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(m->table, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(m->table, LV_FLEX_FLOW_COLUMN);
    log_show(m);
    return m;
}

static void *info_open(ui_set_t *s, lv_obj_t *pane) { return maint_new(s, pane, 1); }

static void maint_close(void *st)
{
    maint_t *m = st;
    lv_async_call_cancel(reopen_async, NULL);
    if (!m) return;
    lv_timer_delete(m->timer);
    /* What was said yes to goes out all the same. */
    if (m->want & 1u << UI_CM_DEFAULTS) CS()->maint(m->ch, UI_CM_DEFAULTS, 0);
    else if (m->want & 1u << UI_CM_REBOOT) CS()->maint(m->ch, UI_CM_REBOOT, 0);
    CS()->maint_forget();
    free(m->log);
    free(m);
}

static const ui_set_item_t k_items[UI_CAMSET_N] = {
    [UI_CAMSET_ENCODING] = { N_("Encode"), &ui_icon_nav_encoding, enc_open, dirty, save, cancel, close_page },
    [UI_CAMSET_LIGHT] = { N_("Light"), &ui_icon_nav_light, light_open, dirty, save, cancel, close_page },
    [UI_CAMSET_IMAGE] = { N_("Image"), &ui_icon_nav_image, image_open, dirty, save, cancel, close_page },
    [UI_CAMSET_OSD] = { N_("OSD"), &ui_icon_nav_osd, osd_open, dirty, save, cancel, close_page },
    [UI_CAMSET_MASKS] = { N_("Privacy masks"), &ui_icon_nav_masks, masks_open, dirty, save, cancel, close_page },
    [UI_CAMSET_ROI] = { N_("ROI"), &ui_icon_nav_roi, roi_open, dirty, save, cancel, close_page },
    [UI_CAMSET_DETECTION] = { N_("Detection"), &ui_icon_nav_cam_events, det_open, ui_det_dirty, ui_det_save,
                              ui_det_cancel, det_close },
    [UI_CAMSET_MAINT] = { N_("Maintenance"), &ui_icon_nav_maint, maint_open, NULL, NULL, NULL, maint_close },
    [UI_CAMSET_INFO] = { N_("Info"), &ui_icon_nav_info, info_open, NULL, NULL, NULL, maint_close },
};

void ui_camset_open(int ch, int first)
{
    if (!CS()) {
        ui_not_yet(_("IPC Settings"));
        return;
    }
    char why[96];
    if (ch >= 0 && ui_chan_lacks(ch, UI_CAP_CAMSET, why, sizeof why)) {
        ui_toast(UI_TOAST_WARN, "%s", ui_tm(why));
        return;
    }
    int all[64];
    uint64_t cams = 0;
    int n = ui_set_channels(all, 64, &cams), found = 0;
    g.n_chans = 0;
    for (int i = 0; i < n; ++i) {
        if (all[i] != ch && (!(cams >> all[i] & 1) || ui_chan_lacks(all[i], UI_CAP_CAMSET, NULL, 0))) continue;
        g.chans[g.n_chans++] = all[i];
        found |= all[i] == ch;
    }
    if (!g.n_chans) {
        ui_toast(UI_TOAST_WARN, _("No cameras yet"));
        return;
    }
    g.ch = found ? ch : g.chans[0];
    load();
    ui_settings_open_win(_("IPC Settings"), k_items, UI_CAMSET_N, first, window_head, preview_make);
}
