/* SPDX-License-Identifier: GPL-3.0-or-later */
/* camset.c — the cameras' own settings (camset.h): the names, the checks
 * and comparisons, the channels' cameras and the calls to them one at a
 * time through the backends, the UI's worker, the API's JSON. The
 * protocols are camset_netip.c, camset_dahua.c, camset_hik.c and
 * camset_onvif.c. */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "camset.h"
#include "cJSON.h"
#include "clock_sync.h"
#include "log.h"
#include "vg_thread.h"

#define QUEUE (CS_CH_MAX + 8)           /* every channel at once (IPC Settings, All channels) */
#define WORKERS 4                       /* cameras asked side by side */
#define SPARE_SECS 600                  /* a second protocol that had nothing is not asked again for so long */
#define AREA_NEAR  150                  /* 1.5 %: cameras put an area on their own steps */

/* The protocols, best first when they fit a camera equally: a new one
 * (a vendor's own) is a camset_<name>.c and a line here. */
static const cs_ops_t *const k_backends[] = { &cs_netip_ops, &cs_dahua_ops, &cs_hik_ops, &cs_onvif_ops };
#define N_BACKENDS ((int)(sizeof k_backends / sizeof k_backends[0]))
#define BACKENDS_MAX 8

/* ---- names --------------------------------------------------------------------------- */

static const char *const PARTS[CS_NPARTS] = { "image", "encoding", "osd", "light", "params", "masks", "roi", "texts" };
static const char *const DNS[CS_DN_N] = { "auto", "day", "night", "smart", "white", "ir", "plate" };
static const char *const CODECS[CS_CODEC_N] = { "h264", "h264+", "h265", "h265+", "h265++" };
static const char *const RCS[CS_RC_N] = { "cbr", "vbr" };
static const char *const PROFS[CS_PROF_N] = { "baseline", "main", "high" };
static const char *const POSS[CS_POS_N] = { "top_left", "top_right", "bottom_left", "bottom_right", "custom" };
static const char *const STREAMS[CS_STREAMS] = { "main", "sub" };

static const char *name_of(const char *const *t, int n, int v) { return v >= 0 && v < n ? t[v] : ""; }
static int parse_of(const char *const *t, int n, const char *s)
{
    for (int i = 0; s && i < n; ++i)
        if (!strcmp(s, t[i])) return i;
    return -1;
}

const char *cs_part_name(int part) { return name_of(PARTS, CS_NPARTS, part); }
const char *cs_dn_name(int v) { return name_of(DNS, CS_DN_N, v); }
const char *cs_codec_name(int v) { return name_of(CODECS, CS_CODEC_N, v); }
const char *cs_rc_name(int v) { return name_of(RCS, CS_RC_N, v); }
const char *cs_prof_name(int v) { return name_of(PROFS, CS_PROF_N, v); }
const char *cs_pos_name(int v) { return name_of(POSS, CS_POS_N, v); }
int cs_dn_parse(const char *s) { return parse_of(DNS, CS_DN_N, s); }
int cs_codec_parse(const char *s) { return parse_of(CODECS, CS_CODEC_N, s); }
int cs_rc_parse(const char *s) { return parse_of(RCS, CS_RC_N, s); }
int cs_prof_parse(const char *s) { return parse_of(PROFS, CS_PROF_N, s); }
int cs_pos_parse(const char *s) { return parse_of(POSS, CS_POS_N, s); }

const char *cs_state_name(cs_state_t s)
{
    static const char *const n[] = { "off", "idle", "busy", "ready", "none", "error" };
    return (unsigned)s < sizeof n / sizeof n[0] ? n[s] : "error";
}

/* ---- light and parameters ------------------------------------------------------------- */

static const char *const WHITE[] = { "auto", "on", "timer", "off", "smart", "mood", "music" };
static const char *const DN_SWITCH[] = { "auto", "day", "night", "timer" };
static const char *const CORRIDOR[] = { "off", "corridor1", "mirrored", "corridor2" };
static const char *const BACKLIGHT[] = { "off", "on", "auto", "highlight", "wdr" };
static const char *const IRCUT[] = { "with_light", "auto" };
static const char *const METERING[] = { "average", "center" };
static const char *const SLOW[] = { "off", "low", "medium", "high" };
static const char *const WB[] = { "auto", "indoor", "outdoor", "natural", "street" };
static const char *const STYLE[] = { "default", "style1", "style2", "soft", "vivid" };
static const char *const LIGHTS[] = { "infrared", "white", "smart", "off" };
static const char *const MAINS[] = { "off", "50hz", "60hz" };

#define OPTS(a) a, (int)(sizeof a / sizeof a[0])
static const cs_x_def_t X[CS_X_N] = {
    [CS_X_WHITE] = { "white_light", "white light", CS_LIGHT, CS_K_CHOICE, OPTS(WHITE) },
    [CS_X_WHITE_FROM] = { "white_light_from", "white light from", CS_LIGHT, CS_K_TIME, NULL, 0 },
    [CS_X_WHITE_TO] = { "white_light_to", "white light to", CS_LIGHT, CS_K_TIME, NULL, 0 },
    [CS_X_WHITE_LEVEL] = { "white_light_brightness", "white light brightness", CS_LIGHT, CS_K_NUM, NULL, 0 },
    [CS_X_WHITE_SECS] = { "white_light_seconds", "white light seconds", CS_LIGHT, CS_K_NUM, NULL, 0 },
    [CS_X_WHITE_SENS] = { "white_light_sensitivity", "white light sensitivity", CS_LIGHT, CS_K_NUM, NULL, 0 },
    [CS_X_WHITE_HOURS] = { "white_light_hours", "white light by the clock", CS_LIGHT, CS_K_BOOL, NULL, 0 },
    [CS_X_BACKLIGHT] = { "backlight", "backlight", CS_LIGHT, CS_K_CHOICE, OPTS(BACKLIGHT) },
    [CS_X_OVEREXPOSURE] = { "over_exposure_guard", "over-exposure guard", CS_LIGHT, CS_K_BOOL, NULL, 0 },
    [CS_X_HIGHLIGHT] = { "highlight", "highlight suppression", CS_LIGHT, CS_K_NUM, NULL, 0 },
    [CS_X_IRCUT] = { "ir_cut", "IR-cut filter", CS_LIGHT, CS_K_CHOICE, OPTS(IRCUT) },
    [CS_X_IRCUT_SWAP] = { "ir_cut_swap", "IR-cut filter reversed", CS_LIGHT, CS_K_BOOL, NULL, 0 },
    [CS_X_DN_SWITCH] = { "day_night_switch", "day/night switching", CS_LIGHT, CS_K_CHOICE, OPTS(DN_SWITCH) },
    [CS_X_DAY_FROM] = { "day_from", "day from", CS_LIGHT, CS_K_TIME, NULL, 0 },
    [CS_X_DAY_TO] = { "day_to", "day to", CS_LIGHT, CS_K_TIME, NULL, 0 },
    [CS_X_DN_SENS] = { "day_night_sensitivity", "day/night sensitivity", CS_LIGHT, CS_K_NUM, NULL, 0 },
    [CS_X_SPECIAL_NIGHT] = { "special_night", "special night mode", CS_LIGHT, CS_K_BOOL, NULL, 0 },
    [CS_X_DN_LEVEL] = { "day_night_threshold", "day/night threshold", CS_LIGHT, CS_K_NUM, NULL, 0 },
    [CS_X_EXPOSURE] = { "exposure", "exposure", CS_PARAM, CS_K_SHUTTER, NULL, 0 },
    [CS_X_EXP_MIN] = { "exposure_min", "shortest exposure", CS_PARAM, CS_K_SHUTTER, NULL, 0 },
    [CS_X_EXP_MAX] = { "exposure_max", "longest exposure", CS_PARAM, CS_K_SHUTTER, NULL, 0 },
    [CS_X_EXP_LEVEL] = { "exposure_level", "exposure level", CS_PARAM, CS_K_NUM, NULL, 0 },
    [CS_X_AE_SPEED] = { "exposure_sensitivity", "exposure sensitivity", CS_PARAM, CS_K_NUM, NULL, 0 },
    [CS_X_METERING] = { "metering", "metering", CS_PARAM, CS_K_CHOICE, OPTS(METERING) },
    [CS_X_AGC] = { "auto_gain", "automatic gain", CS_PARAM, CS_K_BOOL, NULL, 0 },
    [CS_X_GAIN] = { "gain", "gain", CS_PARAM, CS_K_NUM, NULL, 0 },
    [CS_X_SLOW] = { "slow_shutter", "slow shutter", CS_PARAM, CS_K_CHOICE, OPTS(SLOW) },
    [CS_X_IRIS] = { "auto_iris", "automatic iris", CS_PARAM, CS_K_BOOL, NULL, 0 },
    [CS_X_WB] = { "white_balance", "white balance", CS_PARAM, CS_K_CHOICE, OPTS(WB) },
    [CS_X_FLICKER] = { "anti_flicker", "anti-flicker", CS_PARAM, CS_K_BOOL, NULL, 0 },
    [CS_X_NR_DAY] = { "noise_day", "noise reduction by day", CS_PARAM, CS_K_NUM, NULL, 0 },
    [CS_X_NR_NIGHT] = { "noise_night", "noise reduction by night", CS_PARAM, CS_K_NUM, NULL, 0 },
    [CS_X_DEFOG] = { "defog", "defog", CS_PARAM, CS_K_BOOL, NULL, 0 },
    [CS_X_DEFOG_LEVEL] = { "defog_level", "defog level", CS_PARAM, CS_K_NUM, NULL, 0 },
    [CS_X_DIS] = { "stabilise", "stabilisation", CS_PARAM, CS_K_BOOL, NULL, 0 },
    [CS_X_LDC] = { "lens_correction", "lens correction", CS_PARAM, CS_K_BOOL, NULL, 0 },
    [CS_X_LOW_LIGHT] = { "low_light", "low light mode", CS_PARAM, CS_K_BOOL, NULL, 0 },
    [CS_X_CORRIDOR] = { "corridor", "corridor mode", CS_PARAM, CS_K_CHOICE, OPTS(CORRIDOR) },
    [CS_X_STYLE] = { "style", "style", CS_PARAM, CS_K_CHOICE, OPTS(STYLE) },
    [CS_X_VOLUME] = { "speaker_volume", "speaker volume", CS_PARAM, CS_K_NUM, NULL, 0 },
    [CS_X_LIGHTS] = { "lights", "light", CS_LIGHT, CS_K_CHOICE, OPTS(LIGHTS) },
    [CS_X_WDR_LEVEL] = { "wdr_strength", "WDR level", CS_LIGHT, CS_K_NUM, NULL, 0 },
    [CS_X_MAINS] = { "mains", "anti-flicker", CS_PARAM, CS_K_CHOICE, OPTS(MAINS) },
    [CS_X_NR] = { "noise", "noise reduction", CS_PARAM, CS_K_NUM, NULL, 0 },
};

const cs_x_def_t *cs_x_def(int id) { return id >= 0 && id < CS_X_N ? &X[id] : NULL; }

int cs_x_shutter_ok(const cs_x_caps_t *c, int id, int us)
{
    if (id == CS_X_EXPOSURE && us == 0) return 1;
    int n = id == CS_X_EXPOSURE ? c->n_fixed : c->n_shutters;
    for (int i = 0; i < n && i < CS_SHUTTERS; ++i)
        if (c->shutter[i] == us) return 1;
    return 0;
}

static int x_offered(const cs_x_caps_t *c, int part)
{
    for (int i = 0; i < CS_X_N; ++i)
        if (X[i].part == part && CS_OFFERED(c->r[i])) return 1;
    return 0;
}

/* A value in words, as the API has it. */
static const char *x_text(int id, int v, char *out, size_t cap)
{
    const cs_x_def_t *d = &X[id];
    if (d->kind == CS_K_BOOL) snprintf(out, cap, "%s", v ? "on" : "off");
    else if (d->kind == CS_K_CHOICE) snprintf(out, cap, "%s", v >= 0 && v < d->n_opts ? d->opts[v] : "?");
    else if (d->kind == CS_K_TIME) snprintf(out, cap, "%02d:%02d", v / 60 % 24, v % 60);
    else if (d->kind == CS_K_SHUTTER && !v) snprintf(out, cap, "auto");
    else snprintf(out, cap, "%d%s", v, d->kind == CS_K_SHUTTER ? " us" : "");
    return out;
}

/* ---- the model ------------------------------------------------------------------------ */

/* The image's numbers and the streams', as tables: one loop for each
 * check, comparison and JSON field. */
typedef struct {
    const char *key, *words;
    size_t      v, c;                   /* offsets in the values' and the caps' structs */
} num_t;

#define IMG(k, w, f) { k, w, offsetof(cs_image_t, f), offsetof(cs_image_caps_t, f) }
static const num_t IMG_NUM[] = {
    IMG("brightness", "brightness", brightness), IMG("contrast", "contrast", contrast),
    IMG("saturation", "saturation", saturation), IMG("sharpness", "sharpness", sharpness),
    IMG("hue", "hue", hue), IMG("wdr_level", "WDR level", wdr_level),
};
#define N_IMG_NUM ((int)(sizeof IMG_NUM / sizeof IMG_NUM[0]))
#define STR(k, w, f) { k, w, offsetof(cs_stream_t, f), offsetof(cs_stream_caps_t, f) }
static const num_t STR_NUM[] = {
    STR("fps", "frame rate", fps), STR("bitrate", "bitrate", bitrate), STR("gop", "GOP", gop),
    STR("quality", "quality", quality),
};
#define N_STR_NUM ((int)(sizeof STR_NUM / sizeof STR_NUM[0]))

#define VAL(p, off) (*(int *)((char *)(p) + (off)))
#define CVAL(p, off) (*(const int *)((const char *)(p) + (off)))
#define RNG(p, off) (*(const cs_range_t *)((const char *)(p) + (off)))

static const cs_range_t NONE_RANGE = { 1, 0 };

void cs_caps_none(cs_caps_t *c)
{
    memset(c, 0, sizeof *c);
    for (int i = 0; i < N_IMG_NUM; ++i) *(cs_range_t *)((char *)&c->image + IMG_NUM[i].c) = NONE_RANGE;
    for (int s = 0; s < CS_STREAMS; ++s)
        for (int i = 0; i < N_STR_NUM; ++i) *(cs_range_t *)((char *)&c->stream[s] + STR_NUM[i].c) = NONE_RANGE;
    for (int i = 0; i < CS_X_N; ++i) c->x.r[i] = NONE_RANGE;
    c->masks.level = c->roi.level = NONE_RANGE;
}

void cs_set_none(cs_set_t *s)
{
    memset(s, 0, sizeof *s);
    s->image.daynight = -1;
    for (int i = 0; i < CS_STREAMS; ++i) {
        s->stream[i].codec = s->stream[i].rc = s->stream[i].profile = -1;
        s->stream[i].on = 1;
    }
    s->osd.title.pos = s->osd.time.pos = -1;
}

static int image_offered(const cs_image_caps_t *c)
{
    for (int i = 0; i < N_IMG_NUM; ++i)
        if (CS_OFFERED(RNG(c, IMG_NUM[i].c))) return 1;
    return c->daynight || c->mirror || c->flip || c->wdr;
}

static int osd_offered(const cs_osd_caps_t *c) { return c->name_len || c->name_switch || c->time_switch || c->positions; }

unsigned cs_parts_offered(const cs_caps_t *c)
{
    unsigned p = 0;
    if (image_offered(&c->image)) p |= CS_PART_IMAGE;
    if (c->stream[0].present || c->stream[1].present) p |= CS_PART_ENC;
    if (osd_offered(&c->osd)) p |= CS_PART_OSD;
    if (x_offered(&c->x, CS_LIGHT)) p |= CS_PART_LIGHT;
    if (x_offered(&c->x, CS_PARAM)) p |= CS_PART_PARAM;
    if (c->masks.max > 0) p |= CS_PART_MASKS;
    if (c->roi.max > 0) p |= CS_PART_ROI;
    if (c->texts.max > 0) p |= CS_PART_TEXTS;
    return p;
}

void cs_res_text(const cs_res_t *r, char *out, size_t cap)
{
    if (r->w > 0 && r->h > 0) snprintf(out, cap, "%dx%d", r->w, r->h);
    else snprintf(out, cap, "%s", r->name);
}

int cs_res_find(const cs_stream_caps_t *c, const cs_res_t *r)
{
    for (int i = 0; i < c->n_res; ++i) {
        const cs_res_t *o = &c->res[i];
        if (r->w > 0 && r->h > 0 && o->w == r->w && o->h == r->h) return i;
    }
    for (int i = 0; i < c->n_res; ++i)
        if (r->name[0] && !strcmp(c->res[i].name, r->name)) return i;
    return -1;
}

static int same_res(const cs_res_t *a, const cs_res_t *b)
{
    if (a->w > 0 && b->w > 0) return a->w == b->w && a->h == b->h;
    return !strcmp(a->name, b->name);
}

/* ---- the checks ------------------------------------------------------------------------ */

static void said(int *rc, char *why, size_t cap, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static void said(int *rc, char *why, size_t cap, const char *fmt, ...)
{
    if (*rc == 0 && why && cap) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(why, cap, fmt, ap);
        va_end(ap);
    }
    if (*rc == 0) *rc = 1;
}

static int fail(char *why, size_t cap, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static int fail(char *why, size_t cap, const char *fmt, ...)
{
    if (why && cap) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(why, cap, fmt, ap);
        va_end(ap);
    }
    return -1;
}

static void clamp_num(const cs_range_t *r, int *v, int keep, const char *words, int *rc, char *why, size_t cap)
{
    if (!CS_OFFERED(*r)) {
        *v = keep;
        return;
    }
    int n = *v < r->min ? r->min : *v > r->max ? r->max : *v;
    if (n != *v) said(rc, why, cap, "%s %d is outside %d..%d: %d", words, *v, r->min, r->max, n);
    *v = n;
}

static int check_image(const cs_image_caps_t *c, const cs_image_t *cur, cs_image_t *s, int *rc, char *why, size_t cap)
{
    for (int i = 0; i < N_IMG_NUM; ++i)
        clamp_num(&RNG(c, IMG_NUM[i].c), &VAL(s, IMG_NUM[i].v), CVAL(cur, IMG_NUM[i].v), IMG_NUM[i].words, rc, why,
                  cap);
    if (!c->daynight) s->daynight = cur->daynight;
    else if (s->daynight < 0 || s->daynight >= CS_DN_N || !(c->daynight & 1u << s->daynight))
        return fail(why, cap, "day/night: not a mode the camera offers");
    s->mirror = c->mirror ? !!s->mirror : cur->mirror;
    s->flip = c->flip ? !!s->flip : cur->flip;
    if (c->rotate_only && c->mirror && c->flip && s->mirror != s->flip)
        return fail(why, cap, "the camera turns its picture 180 degrees only: mirror and flip together");
    s->wdr = c->wdr ? !!s->wdr : cur->wdr;
    return 0;
}

static int check_stream(const char *sn, const cs_stream_caps_t *c, const cs_stream_t *cur, cs_stream_t *s, int *rc,
                        char *why, size_t cap)
{
    if (!c->present) {
        *s = *cur;
        return 0;
    }
    s->on = c->enable == CS_EN_SET ? !!s->on : c->enable == CS_EN_FIXED ? cur->on : 1;
    s->audio = c->audio ? !!s->audio : cur->audio;
    if (!s->on) {
        /* Off: nothing else of it means anything, its sound goes with it. */
        *s = *cur;
        s->on = 0;
        if (c->audio) s->audio = 0;
        return 0;
    }
    /* Switched on with no rate kept: a usual one, not the range's least. */
    if (!cur->on && s->fps <= 0) s->fps = CS_FPS_USUAL;
    if (!c->codecs) s->codec = cur->codec;
    else if (s->codec < 0 || s->codec >= CS_CODEC_N || !(c->codecs & 1u << s->codec))
        return fail(why, cap, "%s stream: a codec the camera does not offer", sn);
    if (!c->n_res) {
        s->res = cur->res;
    } else {
        int k = cs_res_find(c, &s->res);
        if (k < 0) {
            char t[32];
            cs_res_text(&s->res, t, sizeof t);
            return fail(why, cap, "%s stream: the camera does not offer %s", sn, t);
        }
        s->res = c->res[k];
    }
    char words[48];
    for (int i = 0; i < N_STR_NUM; ++i) {
        snprintf(words, sizeof words, "%s %s", sn, STR_NUM[i].words);
        clamp_num(&RNG(c, STR_NUM[i].c), &VAL(s, STR_NUM[i].v), CVAL(cur, STR_NUM[i].v), words, rc, why, cap);
    }
    if (!c->rcs) s->rc = cur->rc;
    else if (s->rc < 0 || s->rc >= CS_RC_N || !(c->rcs & 1u << s->rc))
        return fail(why, cap, "%s stream: a bitrate mode the camera does not offer", sn);
    unsigned pm = s->codec >= 0 && s->codec < CS_CODEC_N ? c->profiles[cs_codec_base(s->codec)] : 0;
    if (!pm) {
        s->profile = cs_codec_base(s->codec) == cs_codec_base(cur->codec) ? cur->profile : -1;
    } else if (s->profile < 0 || s->profile >= CS_PROF_N || !(pm & 1u << s->profile)) {
        /* A new codec without its own profile asked for: its main one. */
        if (s->profile != cur->profile && s->profile >= 0)
            return fail(why, cap, "%s stream: a profile the camera does not offer for %s", sn,
                        cs_codec_base(s->codec) == CS_CODEC_H265 ? "H.265" : "H.264");
        int p = pm & 1u << CS_PROF_MAIN ? CS_PROF_MAIN : __builtin_ctz(pm);
        if (s->profile >= 0) said(rc, why, cap, "%s stream: profile %s for the new codec", sn, cs_prof_name(p));
        s->profile = p;
    }
    return 0;
}

/* The streams against each other and their own bitrate (camset_enc.c). */
static int check_together(const cs_caps_t *caps, const cs_set_t *cur, cs_set_t *s, int *rc, char *why, size_t cap)
{
    const cs_stream_caps_t *c = &caps->stream[1];
    const cs_stream_t *a = &s->stream[1];
    int k = c->present && c->n_res ? cs_res_find(c, &a->res) : -1;
    char t[32], m[32];
    if (k >= 0 && a->on && !same_res(&a->res, &cur->stream[1].res) && !(cs_res_ok(caps, s, 1) & 1u << k)) {
        cs_res_text(&a->res, t, sizeof t);
        cs_res_text(&s->stream[0].res, m, sizeof m);
        return fail(why, cap, "sub stream: not %s with a main stream of %s", t, m);
    }
    /* The stream whose load changed gives way; both: the main one. */
    const cs_stream_t *x = &s->stream[0], *z = &cur->stream[0];
    int main_moved = x->on != z->on || x->fps != z->fps || !same_res(&x->res, &z->res);
    int asked[CS_STREAMS] = { x->bitrate, a->bitrate };
    unsigned did = cs_enc_fit(caps, cur, s, main_moved ? 0 : 1);
    if (did & CS_FIT_RES) {
        cs_res_text(&s->stream[1].res, t, sizeof t);
        cs_res_text(&s->stream[0].res, m, sizeof m);
        said(rc, why, cap, "sub resolution %s with a main stream of %s", t, m);
    }
    for (int i = 0; i < CS_STREAMS; ++i)
        if (did & (i ? CS_FIT_FPS_SUB : CS_FIT_FPS_MAIN))
            said(rc, why, cap, "%s frame rate %d: the most the camera encodes with these resolutions", STREAMS[i],
                 s->stream[i].fps);
    /* A bitrate asked for in VBR: not dropped without a word. */
    for (int i = 0; i < CS_STREAMS; ++i)
        if (asked[i] != s->stream[i].bitrate && asked[i] != cur->stream[i].bitrate)
            said(rc, why, cap, "%s bitrate %d: the quality's, in VBR", STREAMS[i], s->stream[i].bitrate);
    return 0;
}

static int check_item(const char *what, const cs_osd_caps_t *c, int sw, const cs_osd_item_t *cur, cs_osd_item_t *s,
                      char *why, size_t cap)
{
    s->on = sw ? !!s->on : cur->on;
    if (!c->positions || s->pos == cur->pos) {
        s->pos = cur->pos;
        s->x = cur->x;
        s->y = cur->y;
        return 0;
    }
    if (s->pos < 0 || s->pos >= CS_POS_N || s->pos == CS_POS_CUSTOM || !(c->positions & 1u << s->pos))
        return fail(why, cap, "%s: a position the camera does not offer", what);
    return 0;
}

static int check_x(const cs_x_caps_t *c, const cs_x_t *cur, unsigned parts, cs_x_t *s, int *rc, char *why, size_t cap)
{
    for (int i = 0; i < CS_X_N; ++i) {
        const cs_x_def_t *d = &X[i];
        /* A value vigil has no name for stays as it is, whatever it is. */
        if (!(parts & 1u << d->part) || !CS_OFFERED(c->r[i]) || s->v[i] == cur->v[i]) {
            s->v[i] = cur->v[i];
            continue;
        }
        if (d->kind == CS_K_BOOL) {
            s->v[i] = !!s->v[i];
        } else if (d->kind == CS_K_CHOICE) {
            if (s->v[i] < 0 || s->v[i] >= d->n_opts || !(c->opts[i] & 1u << s->v[i]))
                return fail(why, cap, "%s: not a choice the camera offers", d->key);
        } else if (d->kind == CS_K_SHUTTER) {
            if (!cs_x_shutter_ok(c, i, s->v[i])) return fail(why, cap, "%s: not a time the camera offers", d->key);
        } else {
            clamp_num(&c->r[i], &s->v[i], cur->v[i], d->words, rc, why, cap);
        }
    }
    return 0;
}

static int check_areas(const char *what, const cs_areas_caps_t *c, const cs_areas_t *cur, cs_areas_t *s, int *rc,
                       char *why, size_t cap)
{
    if (c->max <= 0) {
        *s = *cur;
        return 0;
    }
    int most = c->max < CS_AREAS ? c->max : CS_AREAS;
    if (s->n < 0 || s->n > most) return fail(why, cap, "%s: the camera takes at most %d", what, most);
    for (int i = 0; i < CS_AREAS; ++i) {
        cs_area_t *a = &s->a[i];
        if (i >= s->n) {
            memset(a, 0, sizeof *a);
            continue;
        }
        if (a->x < 0 || a->y < 0 || a->w < 0 || a->h < 0 || a->x > CS_COORD || a->y > CS_COORD || a->w > CS_COORD ||
            a->h > CS_COORD)
            return fail(why, cap, "%s: area %d is outside the picture", what, i + 1);
        cs_area_t was = *a;
        if (a->w < CS_AREA_MIN) a->w = CS_AREA_MIN;
        if (a->h < CS_AREA_MIN) a->h = CS_AREA_MIN;
        if (a->x + a->w > CS_COORD) a->x = CS_COORD - a->w;
        if (a->y + a->h > CS_COORD) a->y = CS_COORD - a->h;
        if (memcmp(&was, a, sizeof was)) said(rc, why, cap, "%s: area %d made to fit the picture", what, i + 1);
        if (!CS_OFFERED(c->level)) a->level = 0;
        else clamp_num(&c->level, &a->level, 0, "level", rc, why, cap);
    }
    return 0;
}

static int check_texts(const cs_texts_caps_t *c, const cs_texts_t *cur, cs_texts_t *s, char *why, size_t cap)
{
    if (c->max <= 0) {
        *s = *cur;
        return 0;
    }
    int n = 0, first = c->positions ? __builtin_ctz(c->positions) : CS_POS_UL;
    cs_texts_t o;
    memset(&o, 0, sizeof o);
    for (int i = 0; i < CS_TEXTS_MAX; ++i) {
        size_t l = strnlen(s->t[i].s, sizeof s->t[i].s);
        if (!l) continue;
        if (n >= c->max) return fail(why, cap, "texts: the camera takes at most %d", c->max);
        if (l > (size_t)c->len) return fail(why, cap, "text %d: at most %d bytes", i + 1, c->len);
        int p = s->t[i].pos;
        if (p < 0 || p >= CS_POS_N) p = first;
        int has = c->positions >> p & 1;
        for (int k = 0; k < CS_TEXTS_MAX; ++k) has |= cur->t[k].s[0] && p == cur->t[k].pos;     /* the lines may have moved up */
        if (!has) return fail(why, cap, "text %d: a position the camera does not offer", i + 1);
        memcpy(o.t[n].s, s->t[i].s, l);
        o.t[n++].pos = p;
    }
    *s = o;
    return 0;
}

int cs_check(const cs_caps_t *caps, const cs_set_t *cur, unsigned parts, cs_set_t *s, char *why, size_t cap)
{
    int rc = 0;
    if (why && cap) why[0] = 0;
    if (!(parts & CS_PART_MASKS)) s->masks = cur->masks;
    else if (check_areas("masks", &caps->masks, &cur->masks, &s->masks, &rc, why, cap) < 0) return -1;
    if (!(parts & CS_PART_ROI)) s->roi = cur->roi;
    else if (check_areas("roi", &caps->roi, &cur->roi, &s->roi, &rc, why, cap) < 0) return -1;
    if (!(parts & CS_PART_TEXTS)) s->texts = cur->texts;
    else if (check_texts(&caps->texts, &cur->texts, &s->texts, why, cap) < 0) return -1;
    if (check_x(&caps->x, &cur->x, parts, &s->x, &rc, why, cap) < 0) return -1;
    if (!(parts & CS_PART_IMAGE)) s->image = cur->image;
    else if (check_image(&caps->image, &cur->image, &s->image, &rc, why, cap) < 0) return -1;
    for (int i = 0; i < CS_STREAMS; ++i) {
        if (!(parts & CS_PART_ENC)) s->stream[i] = cur->stream[i];
        else if (check_stream(STREAMS[i], &caps->stream[i], &cur->stream[i], &s->stream[i], &rc, why, cap) < 0)
            return -1;
    }
    if ((parts & CS_PART_ENC) && check_together(caps, cur, s, &rc, why, cap) < 0) return -1;
    if (!(parts & CS_PART_OSD)) {
        s->osd = cur->osd;
        return rc;
    }
    const cs_osd_caps_t *o = &caps->osd;
    if (!o->name_len) memcpy(s->osd.name, cur->osd.name, sizeof s->osd.name);
    else if (strnlen(s->osd.name, sizeof s->osd.name) > (size_t)o->name_len)
        return fail(why, cap, "the name: at most %d bytes", o->name_len);
    if (check_item("the name", o, o->name_switch, &cur->osd.title, &s->osd.title, why, cap) < 0 ||
        check_item("the time", o, o->time_switch, &cur->osd.time, &s->osd.time, why, cap) < 0)
        return -1;
    return rc;
}

/* ---- comparing --------------------------------------------------------------------------- */

typedef struct {
    char  *out;
    size_t cap, o;
    int    n;
} words_t;

static void addf(words_t *w, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void addf(words_t *w, const char *fmt, ...)
{
    ++w->n;
    if (!w->out || w->o + 1 >= w->cap) return;
    if (w->o) {
        int m = snprintf(w->out + w->o, w->cap - w->o, ", ");
        if (m > 0) w->o += (size_t)m;
        if (w->o + 1 >= w->cap) {
            w->o = w->cap - 1;
            return;
        }
    }
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(w->out + w->o, w->cap - w->o, fmt, ap);
    va_end(ap);
    if (m > 0) w->o += (size_t)m;
    if (w->o >= w->cap) w->o = w->cap - 1;
}

static int near_(int a, int b) { return abs(a - b) <= AREA_NEAR; }

/* Areas `want` and `got` differ in, when `want` is not `base` (NULL: whatever it is). */
static void compare_areas(const char *what, const cs_areas_caps_t *c, const cs_areas_t *base, const cs_areas_t *want,
                          const cs_areas_t *got, words_t *w)
{
    if (c->max <= 0 || (base && !memcmp(base, want, sizeof *want))) return;
    if (want->n != got->n) {
        addf(w, "%s %d -> %d", what, want->n, got->n);
        return;
    }
    for (int i = 0; i < want->n && i < CS_AREAS; ++i) {
        const cs_area_t *a = &want->a[i], *b = &got->a[i];
        /* What reads back after a write is in the camera's own steps; against what was read, any change is one. */
        int same = base ? near_(a->x, b->x) && near_(a->y, b->y) && near_(a->w, b->w) && near_(a->h, b->h)
                        : a->x == b->x && a->y == b->y && a->w == b->w && a->h == b->h;
        if (!same) addf(w, "%s: area %d", what, i + 1);
        else if (CS_OFFERED(c->level) && a->level != b->level) addf(w, "%s: level %d -> %d", what, a->level, b->level);
    }
}

/* Compare the settings `want` changes from `base` (every one when NULL);
 * into `w` when given. The number of differences. */
static int compare(const cs_caps_t *caps, unsigned parts, const cs_set_t *base, const cs_set_t *want,
                   const cs_set_t *got, words_t *w)
{
    words_t none = { NULL, 0, 0, 0 };
    if (!w) w = &none;
    int n0 = w->n;
#define ASKED(expr) (!base || (expr))
    if (parts & CS_PART_IMAGE) {
        const cs_image_caps_t *c = &caps->image;
        const cs_image_t *a = &want->image, *b = &got->image, *z = base ? &base->image : NULL;
        for (int i = 0; i < N_IMG_NUM; ++i) {
            size_t f = IMG_NUM[i].v;
            if (CS_OFFERED(RNG(c, IMG_NUM[i].c)) && ASKED(CVAL(a, f) != CVAL(z, f)) && CVAL(a, f) != CVAL(b, f))
                addf(w, "%s %d -> %d", IMG_NUM[i].words, CVAL(a, f), CVAL(b, f));
        }
        if (c->daynight && ASKED(a->daynight != z->daynight) && a->daynight != b->daynight)
            addf(w, "day/night %s -> %s", cs_dn_name(a->daynight), cs_dn_name(b->daynight));
        if (c->mirror && ASKED(a->mirror != z->mirror) && a->mirror != b->mirror)
            addf(w, "mirror %s", b->mirror ? "on" : "off");
        if (c->flip && ASKED(a->flip != z->flip) && a->flip != b->flip) addf(w, "flip %s", b->flip ? "on" : "off");
        if (c->wdr && ASKED(a->wdr != z->wdr) && a->wdr != b->wdr) addf(w, "WDR %s", b->wdr ? "on" : "off");
    }
    if (parts & CS_PART_ENC) {
        for (int s = 0; s < CS_STREAMS; ++s) {
            const cs_stream_caps_t *c = &caps->stream[s];
            const cs_stream_t *a = &want->stream[s], *b = &got->stream[s], *z = base ? &base->stream[s] : NULL;
            if (!c->present) continue;
            const char *sn = STREAMS[s];
            if (c->enable == CS_EN_SET && ASKED(a->on != z->on) && a->on != b->on)
                addf(w, "%s stream %s", sn, b->on ? "on" : "off");
            if (c->audio && ASKED(a->audio != z->audio) && a->audio != b->audio)
                addf(w, "%s sound %s", sn, b->audio ? "on" : "off");
            if (c->codecs && ASKED(a->codec != z->codec) && a->codec != b->codec)
                addf(w, "%s codec %s -> %s", sn, cs_codec_name(a->codec), cs_codec_name(b->codec));
            if (c->n_res && ASKED(!same_res(&a->res, &z->res)) && !same_res(&a->res, &b->res)) {
                char x[32], y[32];
                cs_res_text(&a->res, x, sizeof x);
                cs_res_text(&b->res, y, sizeof y);
                addf(w, "%s resolution %s -> %s", sn, x, y);
            }
            for (int i = 0; i < N_STR_NUM; ++i) {
                size_t f = STR_NUM[i].v;
                /* VBR's bitrate follows the quality: a camera may round it its own way. */
                if (f == offsetof(cs_stream_t, bitrate) && cs_vbr_fixed(caps, s, a) && a->rc == b->rc) continue;
                if (CS_OFFERED(RNG(c, STR_NUM[i].c)) && ASKED(CVAL(a, f) != CVAL(z, f)) && CVAL(a, f) != CVAL(b, f))
                    addf(w, "%s %s %d -> %d", sn, STR_NUM[i].words, CVAL(a, f), CVAL(b, f));
            }
            if (c->rcs && ASKED(a->rc != z->rc) && a->rc != b->rc)
                addf(w, "%s bitrate mode %s -> %s", sn, cs_rc_name(a->rc), cs_rc_name(b->rc));
            if (a->codec >= 0 && a->codec < CS_CODEC_N && c->profiles[cs_codec_base(a->codec)] && ASKED(a->profile != z->profile) &&
                a->profile != b->profile)
                addf(w, "%s profile %s -> %s", sn, cs_prof_name(a->profile), cs_prof_name(b->profile));
        }
    }
    if (parts & CS_PART_OSD) {
        const cs_osd_caps_t *c = &caps->osd;
        const cs_osd_t *a = &want->osd, *b = &got->osd, *z = base ? &base->osd : NULL;
        if (c->name_len && ASKED(strcmp(a->name, z->name)) && strcmp(a->name, b->name))
            addf(w, "name \"%.40s\" -> \"%.40s\"", a->name, b->name);
        if (c->name_switch && ASKED(a->title.on != z->title.on) && a->title.on != b->title.on)
            addf(w, "name %s", b->title.on ? "shown" : "hidden");
        if (c->time_switch && ASKED(a->time.on != z->time.on) && a->time.on != b->time.on)
            addf(w, "time %s", b->time.on ? "shown" : "hidden");
        if (c->positions && ASKED(a->title.pos != z->title.pos) && a->title.pos != b->title.pos)
            addf(w, "name at %s", cs_pos_name(b->title.pos));
        if (c->positions && ASKED(a->time.pos != z->time.pos) && a->time.pos != b->time.pos)
            addf(w, "time at %s", cs_pos_name(b->time.pos));
    }
    if (parts & CS_PART_MASKS)
        compare_areas("masks", &caps->masks, base ? &base->masks : NULL, &want->masks, &got->masks, w);
    if (parts & CS_PART_ROI) compare_areas("roi", &caps->roi, base ? &base->roi : NULL, &want->roi, &got->roi, w);
    for (int i = 0; (parts & CS_PART_TEXTS) && i < CS_TEXTS_MAX && i < caps->texts.max; ++i) {
        const char *a = want->texts.t[i].s, *b = got->texts.t[i].s, *z = base ? base->texts.t[i].s : NULL;
        if (ASKED(strcmp(a, z)) && strcmp(a, b)) addf(w, "text \"%.40s\" -> \"%.40s\"", a, b);
        else if (a[0] && ASKED(want->texts.t[i].pos != base->texts.t[i].pos) && want->texts.t[i].pos != got->texts.t[i].pos)
            addf(w, "text %d at %s", i + 1, cs_pos_name(got->texts.t[i].pos));
    }
    for (int i = 0; i < CS_X_N; ++i) {
        int a = want->x.v[i], b = got->x.v[i];
        if (!(parts & 1u << X[i].part) || !CS_OFFERED(caps->x.r[i]) || a == b || !ASKED(a != base->x.v[i])) continue;
        char x[24], y[24];
        addf(w, "%s %s -> %s", X[i].words, x_text(i, a, x, sizeof x), x_text(i, b, y, sizeof y));
    }
#undef ASKED
    return w->n - n0;
}

unsigned cs_differ(const cs_caps_t *caps, unsigned parts, const cs_set_t *a, const cs_set_t *b)
{
    unsigned d = 0;
    for (int p = 0; p < CS_NPARTS; ++p)
        if ((parts & 1u << p) && compare(caps, 1u << p, NULL, a, b, NULL)) d |= 1u << p;
    return d;
}

int cs_diff(const cs_caps_t *caps, unsigned parts, const cs_set_t *base, const cs_set_t *want, const cs_set_t *got,
            char *out, size_t cap)
{
    words_t w = { out, cap, 0, 0 };
    if (out && cap) out[0] = 0;
    return compare(caps, parts, base, want, got, &w);
}

void cs_merge(const cs_set_t *base, const cs_set_t *want, cs_set_t *now)
{
#define MERGE(f) do { if (want->f != base->f) now->f = want->f; } while (0)
    for (int i = 0; i < N_IMG_NUM; ++i) {
        size_t f = IMG_NUM[i].v;
        if (CVAL(&want->image, f) != CVAL(&base->image, f)) VAL(&now->image, f) = CVAL(&want->image, f);
    }
    MERGE(image.daynight);
    MERGE(image.mirror);
    MERGE(image.flip);
    MERGE(image.wdr);
    for (int s = 0; s < CS_STREAMS; ++s) {
        MERGE(stream[s].on);
        MERGE(stream[s].audio);
        MERGE(stream[s].codec);
        if (!same_res(&want->stream[s].res, &base->stream[s].res)) now->stream[s].res = want->stream[s].res;
        for (int i = 0; i < N_STR_NUM; ++i) {
            size_t f = STR_NUM[i].v;
            if (CVAL(&want->stream[s], f) != CVAL(&base->stream[s], f)) VAL(&now->stream[s], f) = CVAL(&want->stream[s], f);
        }
        MERGE(stream[s].rc);
        MERGE(stream[s].profile);
    }
    if (strcmp(want->osd.name, base->osd.name)) memcpy(now->osd.name, want->osd.name, sizeof now->osd.name);
    MERGE(osd.title.on);
    MERGE(osd.time.on);
    if (want->osd.title.pos != base->osd.title.pos) now->osd.title = (cs_osd_item_t){ now->osd.title.on, want->osd.title.pos, want->osd.title.x, want->osd.title.y };
    if (want->osd.time.pos != base->osd.time.pos) now->osd.time = (cs_osd_item_t){ now->osd.time.on, want->osd.time.pos, want->osd.time.x, want->osd.time.y };
    for (int i = 0; i < CS_X_N; ++i) MERGE(x.v[i]);
#undef MERGE
    /* A list is one setting: which area is which another client may have changed. */
    if (memcmp(&want->masks, &base->masks, sizeof base->masks)) now->masks = want->masks;
    if (memcmp(&want->roi, &base->roi, sizeof base->roi)) now->roi = want->roi;
    if (memcmp(&want->texts, &base->texts, sizeof base->texts)) now->texts = want->texts;
}

void cs_refuse(char refused[][160], int max, int *n, const char *fmt, ...)
{
    if (*n < max) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(refused[*n], 160, fmt, ap);
        va_end(ap);
    }
    ++*n;
}

/* ---- the channels -------------------------------------------------------------------------- */

typedef struct {
    cs_camera_t     cam;                /* under g_mu */
    cs_info_t       info;               /* under g_mu */
} chan_t;

typedef struct {
    int      ch, write, title;          /* title: only whether it draws a name */
    unsigned parts;
    cs_set_t base, want;
} job_t;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cv = PTHREAD_COND_INITIALIZER;
static pthread_once_t  g_once = PTHREAD_ONCE_INIT;
static chan_t          g_ch[CS_CH_MAX];
/* Apart from g_ch, so that what every channel needs at the start (a
 * mutex, a count) does not make all of g_ch's ~140 KiB resident: only
 * the channels with a camera touch theirs. */
static pthread_mutex_t g_call[CS_CH_MAX];   /* a channel's calls, one at a time */
static int             g_queued[CS_CH_MAX]; /* g_mu: its jobs in g_q */
static time_t          g_spare[CS_CH_MAX];  /* g_mu: when its second protocol had nothing; 0 not so */
static unsigned char   g_gave[CS_CH_MAX];   /* g_mu: its second protocol had something the last time */
static int             g_n;
static const cs_ops_t *g_test_ops[BACKENDS_MAX];
static int             g_n_test;
static job_t           g_q[QUEUE];
static int             g_qn, g_workers, g_quit_flag;     /* g_mu */
static unsigned char   g_at_it[CS_CH_MAX];  /* g_mu: a worker has a job of its */
static volatile int    g_quit;
static void          (*g_reconnect)(int ch, unsigned streams);
/* Which cameras draw a name (cs_draws_name), all under g_mu. */
typedef struct {
    time_t   at;                        /* when it was asked, steady; 0 never */
    unsigned char known, draws, back, queued;   /* back: it was away since */
} title_t;
static title_t         g_title[CS_CH_MAX];
#define TITLE_RETRY 300                 /* s: one that did not answer is asked again */
#define TITLE_AGAIN 3600                /* ... one that did: its name can be changed at the camera */
#define TITLE_BACK  60                  /* ... one that comes back, not at every drop of a bad link */

static void init_once(void)
{
    for (int i = 0; i < CS_CH_MAX; ++i) pthread_mutex_init(&g_call[i], NULL);
}

void cs_set_ops_for_tests(const cs_ops_t *const *ops, int n)
{
    pthread_mutex_lock(&g_mu);
    g_n_test = ops && n > 0 ? (n > BACKENDS_MAX ? BACKENDS_MAX : n) : 0;
    for (int i = 0; i < g_n_test; ++i) g_test_ops[i] = ops[i];
    pthread_mutex_unlock(&g_mu);
}

void cs_set_reconnect(void (*fn)(int ch, unsigned streams))
{
    pthread_mutex_lock(&g_mu);
    g_reconnect = fn;
    pthread_mutex_unlock(&g_mu);
}

static void info_init(cs_info_t *i)
{
    memset(i, 0, sizeof *i);
    cs_caps_none(&i->caps);
    cs_set_none(&i->set);
    i->verified = -1;
}

void cs_apply(const cs_camera_t *cams, int n)
{
    pthread_once(&g_once, init_once);
    if (n > CS_CH_MAX) n = CS_CH_MAX;
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < CS_CH_MAX; ++i) {
        cs_camera_t c;
        memset(&c, 0, sizeof c);
        if (i < n) c = cams[i];
        chan_t *ch = &g_ch[i];
        if (memcmp(&c, &ch->cam, sizeof c)) {
            ch->cam = c;
            unsigned gen = ch->info.gen;
            info_init(&ch->info);
            ch->info.state = cam_addr_set(&c.addr) && c.enabled ? CS_IDLE : CS_OFF;
            ch->info.gen = gen + 1;
            g_spare[i] = 0;
            g_gave[i] = 0;
            unsigned char queued = g_title[i].queued;
            memset(&g_title[i], 0, sizeof g_title[i]);
            g_title[i].queued = queued;
        }
    }
    g_n = n;
    pthread_mutex_unlock(&g_mu);
}

void cs_forget(int ch)
{
    if (ch < 0 || ch >= CS_CH_MAX) return;
    pthread_mutex_lock(&g_mu);
    chan_t *c = &g_ch[ch];
    int there = c->info.state != CS_OFF;
    if (there) {
        unsigned gen = c->info.gen;
        info_init(&c->info);
        c->info.state = CS_IDLE;
        c->info.gen = gen + 1;
        g_spare[ch] = 0;
    }
    void (*fn)(int, unsigned) = g_reconnect;
    pthread_mutex_unlock(&g_mu);
    if (there && fn) fn(ch, (1u << CS_STREAMS) - 1);
}

static void wipe(void *p, size_t n)
{
    volatile unsigned char *q = p;
    while (n--) *q++ = 0;
}

/* The backends for `cam`, best first. */
static int backends(const cs_camera_t *cam, const cs_ops_t **out)
{
    const cs_ops_t *all[BACKENDS_MAX];
    int n = 0;
    pthread_mutex_lock(&g_mu);
    if (g_n_test)
        for (int i = 0; i < g_n_test; ++i) all[n++] = g_test_ops[i];
    pthread_mutex_unlock(&g_mu);
    if (!n)
        for (int i = 0; i < N_BACKENDS && i < BACKENDS_MAX; ++i) all[n++] = k_backends[i];
    int m = 0;
    for (int want = 2; want >= 1; --want)
        for (int i = 0; i < n; ++i)
            if (all[i]->fits(cam) == want) out[m++] = all[i];
    return m;
}

static const cs_ops_t *backend_named(const cs_camera_t *cam, const char *name)
{
    const cs_ops_t *b[BACKENDS_MAX];
    int n = backends(cam, b);
    for (int i = 0; i < n; ++i)
        if (!strcmp(b[i]->name, name)) return b[i];
    return NULL;
}

/* Copy part `p` of (c, s) into the info. */
static void take_part(cs_info_t *i, int p, const cs_caps_t *c, const cs_set_t *s, const char *backend)
{
    if (p == CS_IMAGE) {
        i->caps.image = c->image;
        i->set.image = s->image;
    } else if (p == CS_ENC) {
        memcpy(i->caps.stream, c->stream, sizeof i->caps.stream);
        memcpy(i->set.stream, s->stream, sizeof i->set.stream);
        i->caps.power = c->power;
        i->caps.vbr_fps = c->vbr_fps;
    } else if (p == CS_OSD) {
        i->caps.osd = c->osd;
        i->set.osd = s->osd;
    } else if (p == CS_MASKS) {
        i->caps.masks = c->masks;
        i->set.masks = s->masks;
    } else if (p == CS_ROI) {
        i->caps.roi = c->roi;
        i->set.roi = s->roi;
    } else if (p == CS_TEXTS) {
        i->caps.texts = c->texts;
        i->set.texts = s->texts;
    } else {
        for (int k = 0; k < CS_X_N; ++k)
            if (X[k].part == p) {
                i->caps.x.r[k] = c->x.r[k];
                i->caps.x.opts[k] = c->x.opts[k];
                i->set.x.v[k] = s->x.v[k];
            }
        if (p == CS_PARAM) {
            i->caps.x.n_fixed = c->x.n_fixed;
            i->caps.x.n_shutters = c->x.n_shutters;
            memcpy(i->caps.x.shutter, c->x.shutter, sizeof i->caps.x.shutter);
        }
    }
    snprintf(i->backend[p], sizeof i->backend[p], "%s", backend);
}

static void do_read(const cs_camera_t *cam, int ch, cs_info_t *out)
{
    info_init(out);
    const cs_ops_t *b[BACKENDS_MAX];
    int n = backends(cam, b);
    unsigned have = 0;
    int answered = 0;
    char err[160] = "", why[160];
    size_t eo = 0;
    cs_caps_t *c = malloc(sizeof *c);
    cs_set_t *s = malloc(sizeof *s);
    pthread_mutex_lock(&g_mu);
    int spare = !g_spare[ch] || clock_sync_mono() - g_spare[ch] >= SPARE_SECS;
    pthread_mutex_unlock(&g_mu);
    for (int k = 0; c && s && k < n && have != CS_PARTS && !g_quit; ++k) {
        if (b[k]->parts && !(b[k]->parts & ~have)) continue;
        if (have && !spare) break;
        unsigned had = have;
        cs_caps_none(c);
        cs_set_none(s);
        why[0] = 0;
        int rc = b[k]->read(cam, &g_quit, CS_PARTS & ~have, c, s, why, sizeof why);
        if (had && !g_quit) {
            /* one call that failed, of a protocol known to have some, is not
             * yet that it has none: the next one is */
            int some = rc == 0 && (cs_parts_offered(c) & ~have);
            pthread_mutex_lock(&g_mu);
            if (!some && (rc >= 0 || !g_gave[ch])) g_spare[ch] = clock_sync_mono();
            g_gave[ch] = some;
            pthread_mutex_unlock(&g_mu);
        }
        if (rc != 0) {
            /* Every protocol's reason, the channel's own first. */
            if (eo < sizeof err)
                eo += (size_t)snprintf(err + eo, sizeof err - eo, "%s%s: %s", eo ? "; " : "", b[k]->name, why);
            answered |= rc > 0;
            continue;
        }
        unsigned got = cs_parts_offered(c) & ~have;
        for (int p = 0; p < CS_NPARTS; ++p)
            if (got & 1u << p) take_part(out, p, c, s, b[k]->name);
        have |= got;
    }
    free(c);
    free(s);
    if (have) {
        out->state = CS_READY;
    } else {
        /* NONE: a protocol answered and has nothing vigil sets; ERROR: none could be asked. */
        out->state = answered || !n ? CS_NONE : CS_ERROR;
        snprintf(out->error, sizeof out->error, "%s", err[0] ? err : "vigil has no settings over this camera's protocol");
    }
}

int cs_camera(int ch, cs_camera_t *out)
{
    pthread_mutex_lock(&g_mu);
    int ok = ch >= 0 && ch < g_n && cam_addr_set(&g_ch[ch].cam.addr) && g_ch[ch].cam.enabled;
    if (ok) *out = g_ch[ch].cam;
    pthread_mutex_unlock(&g_mu);
    return ok ? 0 : -1;
}

/* Channel `ch`'s camera as just read (g_mu held). A name that cannot be
 * told to be shown is not counted on: the recorder's stays. */
static void title_keep(int ch, const cs_osd_caps_t *c, const cs_osd_t *v)
{
    g_title[ch].draws = c->name_switch && v->title.on && v->name[strspn(v->name, " ")];
    g_title[ch].known = 1;
}

/* Only that part of the camera's settings, only in its own protocol. */
static void title_read(int ch)
{
    cs_camera_t cam;
    cs_caps_t *c = malloc(sizeof *c);
    cs_set_t *s = malloc(sizeof *s);
    if (c && s && cs_camera(ch, &cam) == 0) {
        const cs_ops_t *b[BACKENDS_MAX];
        int n = backends(&cam, b), rc = 1;
        char why[160] = "";
        cs_caps_none(c);
        cs_set_none(s);
        pthread_mutex_lock(&g_call[ch]);
        if (n && !g_quit) rc = b[0]->read(&cam, &g_quit, CS_PART_OSD, c, s, why, sizeof why);
        pthread_mutex_unlock(&g_call[ch]);
        pthread_mutex_lock(&g_mu);
        if (rc >= 0 && !memcmp(&g_ch[ch].cam, &cam, sizeof cam)) {
            if (rc) {                   /* it answered and has none */
                cs_caps_none(c);
                cs_set_none(s);
            }
            title_keep(ch, &c->osd, &s->osd);
        }
        pthread_mutex_unlock(&g_mu);
        wipe(&cam, sizeof cam);
    }
    free(c);
    free(s);
}

/* Keep what a call found, unless the camera was changed meanwhile. */
static void publish(int ch, const cs_camera_t *cam, cs_info_t *i)
{
    pthread_mutex_lock(&g_mu);
    chan_t *c = &g_ch[ch];
    if (!memcmp(&c->cam, cam, sizeof *cam)) {
        i->gen = c->info.gen + 1;
        c->info = *i;
        if (i->state == CS_READY && osd_offered(&i->caps.osd)) title_keep(ch, &i->caps.osd, &i->set.osd);
    }
    pthread_mutex_unlock(&g_mu);
}

int cs_read(int ch, cs_info_t *out)
{
    pthread_once(&g_once, init_once);
    info_init(out);
    if (ch < 0 || ch >= CS_CH_MAX) return -1;
    cs_camera_t cam;
    if (cs_camera(ch, &cam) < 0) {
        out->state = CS_OFF;
        snprintf(out->error, sizeof out->error, "no camera on this channel, or it is disabled");
        return 0;
    }
    pthread_mutex_lock(&g_call[ch]);
    do_read(&cam, ch, out);
    pthread_mutex_unlock(&g_call[ch]);
    publish(ch, &cam, out);
    wipe(&cam, sizeof cam);
    return 0;
}

/* The streams whose encoding `a` and `b` set differently (bit 0 main). */
static unsigned streams_changed(const cs_caps_t *caps, const cs_set_t *a, const cs_set_t *b)
{
    unsigned m = 0;
    for (int s = 0; s < CS_STREAMS; ++s) {
        cs_caps_t one = *caps;
        for (int o = 0; o < CS_STREAMS; ++o)
            if (o != s) one.stream[o].present = 0;
        if (compare(&one, CS_PART_ENC, NULL, a, b, NULL)) m |= 1u << s;
    }
    return m;
}

/* What was last read of the camera, when a write of `parts` can start
 * from it: the backends put only what changed into what the camera has.
 * Not what a write left unconfirmed. */
static int last_read(const cs_camera_t *cam, int ch, unsigned parts, cs_info_t *out)
{
    pthread_mutex_lock(&g_mu);
    int ok = !memcmp(&g_ch[ch].cam, cam, sizeof *cam) && g_ch[ch].info.state == CS_READY && g_ch[ch].info.verified != 0;
    if (ok) *out = g_ch[ch].info;
    pthread_mutex_unlock(&g_mu);
    if (!ok || (parts & ~cs_parts_offered(&out->caps))) return 0;
    for (int p = 0; p < CS_NPARTS; ++p) {
        if (!(parts & 1u << p)) continue;
        const cs_ops_t *b = backend_named(cam, out->backend[p]);
        if (!b || !b->save) return 0;
    }
    out->written = 0;
    out->n_refused = 0;
    out->restarting = 0;
    out->verified = -1;
    out->mismatch[0] = out->adjusted[0] = out->error[0] = 0;
    return 1;
}

static int write_locked(const cs_camera_t *cam, int ch, unsigned parts, const cs_set_t *base, const cs_set_t *want,
                        cs_info_t *out)
{
    cs_info_t *before = malloc(sizeof *before);
    cs_set_t *w = malloc(sizeof *w), *got = malloc(sizeof *got);
    cs_caps_t *gc = malloc(sizeof *gc);
    if (!before || !w || !got || !gc) {
        free(before);
        free(w);
        free(got);
        free(gc);
        snprintf(out->error, sizeof out->error, "out of memory");
        return -1;
    }
    int kept = last_read(cam, ch, parts, before), rc = -1;
    char why[160];
again:
    if (!kept) do_read(cam, ch, before);
    if (before->state != CS_READY) {
        *out = *before;
        goto done;
    }
    if (base) {
        /* what was changed, over what the camera has now */
        *w = before->set;
        cs_merge(base, want, w);
    } else {
        *w = *want;
    }
    unsigned offered = cs_parts_offered(&before->caps);
    if (parts & ~offered) {
        *out = *before;
        snprintf(out->error, sizeof out->error, "the camera has no %s settings vigil can set",
                 cs_part_name(__builtin_ctz(parts & ~offered)));
        goto done;
    }
    int chk = cs_check(&before->caps, &before->set, parts, w, why, sizeof why);
    if (chk < 0) {
        *out = *before;
        snprintf(out->error, sizeof out->error, "%s", why);
        goto done;
    }
    unsigned left = cs_differ(&before->caps, parts, &before->set, w), written = 0, back = 0;
    if (!left && kept) {
        /* as asked by what was read a while ago: is it still? */
        kept = 0;
        goto again;
    }
    *out = *before;
    char refused[CS_REFUSED][160];
    int n_refused = 0, tried = 0, failed = 0, restarts = 0;
    char first_err[160] = "";
    /* Each backend once, with every part that came from it. */
    for (int p = 0; p < CS_NPARTS; ++p) {
        if (!(left & 1u << p)) continue;
        unsigned mine = 0;
        for (int q = p; q < CS_NPARTS; ++q)
            if ((left & 1u << q) && !strcmp(before->backend[q], before->backend[p])) mine |= 1u << q;
        left &= ~mine;
        const cs_ops_t *b = backend_named(cam, before->backend[p]);
        if (!b) continue;
        int k = n_refused;
        int r;
        if (b->save) {
            unsigned have = 0;
            r = b->save(cam, &g_quit, mine, &before->set, w, gc, got, &have, refused, CS_REFUSED, &n_refused);
            for (int q = 0; q < CS_NPARTS; ++q)
                if ((have & 1u << q) && !strcmp(before->backend[q], b->name)) take_part(out, q, gc, got, b->name);
            back |= have & CS_PARTS;
            if (have & CS_RESTARTS) restarts = 1;
        } else {
            r = b->write(cam, &g_quit, mine, &before->set, w, refused, CS_REFUSED, &n_refused);
        }
        ++tried;
        written |= mine;
        if (r < 0) {
            ++failed;
            if (!first_err[0] && n_refused > k && k < CS_REFUSED) snprintf(first_err, sizeof first_err, "%s", refused[k]);
        }
        char what[64] = "";
        for (int q = 0; q < CS_NPARTS; ++q)
            if (mine & 1u << q)
                snprintf(what + strlen(what), sizeof what - strlen(what), "%s%s", what[0] ? ", " : "", PARTS[q]);
        vg_log("camera settings: CAM%d: %s written over %s%s", ch + 1, what, b->name,
               r < 0 ? ": failed" : r > 0 ? ": partly refused" : "");
    }
    if (!written) {
        /* Nothing differed: the camera is as asked. */
        *out = *before;
        out->written = 0;
        out->verified = 1;
        snprintf(out->adjusted, sizeof out->adjusted, "%s", chk > 0 ? why : "");
        rc = 0;
        goto done;
    }
    if (tried && failed == tried) {
        *out = *before;
        snprintf(out->error, sizeof out->error, "%s", first_err[0] ? first_err : "the camera could not be written");
        goto done;
    }
    if (written & ~back) do_read(cam, ch, out);
    /* a part whose protocol did not answer this time: as asked, not confirmed */
    unsigned lost = out->state == CS_READY ? offered & ~cs_parts_offered(&out->caps) : 0;
    for (int p = 0; p < CS_NPARTS; ++p)
        if (lost & 1u << p) take_part(out, p, &before->caps, w, before->backend[p]);
    if (lost & written) {
        out->verified = 0;
        snprintf(out->mismatch, sizeof out->mismatch, "could not read it back: %s", cs_part_name(__builtin_ctz(lost & written)));
    } else if (out->state == CS_READY) {
        int d = cs_diff(&out->caps, written, &before->set, w, &out->set, out->mismatch, sizeof out->mismatch);
        out->verified = d == 0;
        if (d) vg_log("camera settings: CAM%d: the camera reads back otherwise: %s", ch + 1, out->mismatch);
    } else {
        out->verified = 0;
        snprintf(out->mismatch, sizeof out->mismatch, "could not read it back: %.200s", out->error);
        out->state = CS_READY;
        out->caps = before->caps;
        out->set = *w;
        memcpy(out->backend, before->backend, sizeof out->backend);
        out->error[0] = 0;
    }
    out->written = written;
    out->restarting = restarts;
    if (restarts) vg_log("camera settings: CAM%d: the camera restarts to put them in force", ch + 1);
    snprintf(out->adjusted, sizeof out->adjusted, "%s", chk > 0 ? why : "");
    out->n_refused = n_refused < CS_REFUSED ? n_refused : CS_REFUSED;
    memcpy(out->refused, refused, sizeof out->refused);
    for (int k = 0; k < out->n_refused; ++k)
        vg_log("camera settings: CAM%d: refused: %s", ch + 1, out->refused[k]);
    if (written & CS_PART_ENC) {
        unsigned streams = streams_changed(&before->caps, &before->set, w);
        pthread_mutex_lock(&g_mu);
        void (*fn)(int, unsigned) = g_reconnect;
        pthread_mutex_unlock(&g_mu);
        if (streams && fn) fn(ch, streams);
    }
    rc = 0;
done:
    free(before);
    free(w);
    free(got);
    free(gc);
    return rc;
}

int cs_write(int ch, unsigned parts, const cs_set_t *base, const cs_set_t *want, cs_info_t *out)
{
    pthread_once(&g_once, init_once);
    info_init(out);
    if (ch < 0 || ch >= CS_CH_MAX) return -2;
    cs_camera_t cam;
    if (cs_camera(ch, &cam) < 0) {
        out->state = CS_OFF;
        snprintf(out->error, sizeof out->error, "no camera on this channel, or it is disabled");
        return -1;
    }
    pthread_mutex_lock(&g_call[ch]);
    int rc = write_locked(&cam, ch, parts & CS_PARTS, base, want, out);
    pthread_mutex_unlock(&g_call[ch]);
    publish(ch, &cam, out);
    wipe(&cam, sizeof cam);
    return rc;
}

/* ---- the UI's workers --------------------------------------------------------------------- */

/* The first job of a channel no other worker is at: a channel's jobs run
 * in the order they were asked. g_mu held; 0: none. */
static int job_take(job_t *j)
{
    for (int k = 0; k < g_qn; ++k) {
        if (g_at_it[g_q[k].ch]) continue;
        *j = g_q[k];
        --g_qn;
        memmove(&g_q[k], &g_q[k + 1], (size_t)(g_qn - k) * sizeof g_q[0]);
        g_at_it[j->ch] = 1;
        return 1;
    }
    return 0;
}

/* There while there is something to do: none waits idle. */
static void *worker(void *arg)
{
    vg_thread_name("camset");
    (void)arg;
    cs_info_t *i = malloc(sizeof *i);
    job_t *j = malloc(sizeof *j);
    pthread_mutex_lock(&g_mu);
    while (i && j && !g_quit_flag && job_take(j)) {
        pthread_mutex_unlock(&g_mu);
        if (j->title) title_read(j->ch);
        else if (j->write) cs_write(j->ch, j->parts, &j->base, &j->want, i);
        else cs_read(j->ch, i);
        pthread_mutex_lock(&g_mu);
        g_at_it[j->ch] = 0;
        if (j->title) g_title[j->ch].queued = 0;
        else if (g_queued[j->ch] > 0) --g_queued[j->ch];
    }
    if ((!i || !j) && g_workers == 1) {
        /* no memory and nobody else to do them: not left as busy for good */
        for (int k = 0; k < g_qn; ++k) g_queued[g_q[k].ch] = g_title[g_q[k].ch].queued = 0;
        g_qn = 0;
    }
    --g_workers;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
    free(i);
    free(j);
    return NULL;
}

static int enqueue(int ch, int write, int title, unsigned parts, const cs_set_t *base, const cs_set_t *want)
{
    pthread_once(&g_once, init_once);
    if (ch < 0 || ch >= CS_CH_MAX) return -1;
    pthread_mutex_lock(&g_mu);
    int rc = -1;
    if (ch < g_n && g_qn < QUEUE && !g_quit_flag) {
        if (g_workers < WORKERS) {
            pthread_t t;
            pthread_attr_t a;
            pthread_attr_init(&a);
            pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
            if (pthread_create(&t, &a, worker, NULL) == 0) ++g_workers;
            pthread_attr_destroy(&a);
        }
        if (g_workers) {
            job_t *j = &g_q[g_qn++];
            memset(j, 0, sizeof *j);
            j->ch = ch;
            j->write = write;
            j->title = title;
            j->parts = parts;
            if (want) {
                j->want = *want;
                j->base = *base;
            }
            if (title) g_title[ch].queued = 1;      /* nobody waits for it: the channel is not busy */
            else ++g_queued[ch];
            rc = 0;
        }
    }
    pthread_mutex_unlock(&g_mu);
    return rc;
}

int cs_request_read(int ch) { return enqueue(ch, 0, 0, 0, NULL, NULL); }
int cs_request_write(int ch, unsigned parts, const cs_set_t *base, const cs_set_t *want)
{
    return enqueue(ch, 1, 0, parts, base, want);
}

int cs_titles_poll(int on, const unsigned char *live, int n, time_t now)
{
    int ask = -1;
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < CS_CH_MAX; ++i) {
        title_t *t = &g_title[i];
        if (!on) {
            t->known = t->draws = 0;
            t->at = 0;
            continue;
        }
        if (i >= n || !live[i]) {
            t->back = 1;
            continue;
        }
        time_t wait = t->back ? TITLE_BACK : t->known ? TITLE_AGAIN : TITLE_RETRY;
        if (ask < 0 && !t->queued && (!t->at || now - t->at >= wait) && i < g_n && cam_addr_set(&g_ch[i].cam.addr) &&
            g_ch[i].cam.enabled)
            ask = i;
    }
    if (ask >= 0) {
        g_title[ask].at = now;
        g_title[ask].back = 0;
    }
    pthread_mutex_unlock(&g_mu);
    if (ask >= 0) enqueue(ask, 0, 1, 0, NULL, NULL);
    return ask;
}

int cs_draws_name(int ch)
{
    if (ch < 0 || ch >= CS_CH_MAX) return 0;
    pthread_mutex_lock(&g_mu);
    int draws = g_title[ch].draws;
    pthread_mutex_unlock(&g_mu);
    return draws;
}

void cs_poll(int ch, cs_info_t *out)
{
    info_init(out);
    if (ch < 0 || ch >= CS_CH_MAX) return;
    pthread_mutex_lock(&g_mu);
    *out = g_ch[ch].info;
    if (g_queued[ch]) out->state = CS_BUSY;
    pthread_mutex_unlock(&g_mu);
}

void cs_shutdown(void)
{
    pthread_mutex_lock(&g_mu);
    g_quit_flag = 1;
    g_quit = 1;
    while (g_workers) pthread_cond_wait(&g_cv, &g_mu);
    g_qn = 0;
    g_quit_flag = 0;
    g_quit = 0;
    memset(g_queued, 0, sizeof g_queued);
    for (int i = 0; i < CS_CH_MAX; ++i) g_title[i].queued = 0;
    pthread_mutex_unlock(&g_mu);
}

/* ---- JSON ---------------------------------------------------------------------------------- */

static void num_json(cJSON *o, const char *key, int v, cs_range_t r, const char *unit)
{
    if (!CS_OFFERED(r)) return;
    cJSON *n = cJSON_AddObjectToObject(o, key);
    cJSON_AddNumberToObject(n, "value", v);
    cJSON_AddNumberToObject(n, "min", r.min);
    cJSON_AddNumberToObject(n, "max", r.max);
    if (unit) cJSON_AddStringToObject(n, "unit", unit);
}

static void choice_json(cJSON *o, const char *key, int v, unsigned mask, const char *(*name)(int), int n)
{
    if (!mask) return;
    cJSON *c = cJSON_AddObjectToObject(o, key);
    if (v >= 0 && v < n) cJSON_AddStringToObject(c, "value", name(v));
    else cJSON_AddNullToObject(c, "value");
    cJSON *a = cJSON_AddArrayToObject(c, "options");
    for (int i = 0; i < n; ++i)
        if (mask & 1u << i) cJSON_AddItemToArray(a, cJSON_CreateString(name(i)));
}

static void bool_json(cJSON *o, const char *key, int offered, int v)
{
    if (!offered) return;
    cJSON *b = cJSON_AddObjectToObject(o, key);
    cJSON_AddBoolToObject(b, "value", v);
}

static cJSON *image_json(const cs_image_caps_t *c, const cs_image_t *v)
{
    cJSON *o = cJSON_CreateObject();
    for (int i = 0; i < N_IMG_NUM; ++i) num_json(o, IMG_NUM[i].key, CVAL(v, IMG_NUM[i].v), RNG(c, IMG_NUM[i].c), NULL);
    choice_json(o, "day_night", v->daynight, c->daynight, cs_dn_name, CS_DN_N);
    bool_json(o, "mirror", c->mirror, v->mirror);
    bool_json(o, "flip", c->flip, v->flip);
    if (c->rotate_only && c->mirror && c->flip) cJSON_AddBoolToObject(o, "mirror_and_flip_together", 1);
    bool_json(o, "wdr", c->wdr, v->wdr);
    return o;
}

static cJSON *stream_json(const cs_stream_caps_t *c, const cs_stream_t *v, const cs_stream_caps_t *main)
{
    cJSON *o = cJSON_CreateObject();
    bool_json(o, "enabled", c->enable != CS_EN_NONE, v->on);
    if (c->enable == CS_EN_FIXED) cJSON_AddBoolToObject(cJSON_GetObjectItemCaseSensitive(o, "enabled"), "fixed", 1);
    bool_json(o, "audio", c->audio, v->audio);
    choice_json(o, "codec", v->codec, c->codecs, cs_codec_name, CS_CODEC_N);
    if (c->n_res) {
        cJSON *r = cJSON_AddObjectToObject(o, "resolution");
        char t[32];
        cs_res_text(&v->res, t, sizeof t);
        cJSON_AddStringToObject(r, "value", t);
        cJSON *a = cJSON_AddArrayToObject(r, "options");
        for (int i = 0; i < c->n_res; ++i) {
            cs_res_text(&c->res[i], t, sizeof t);
            cJSON_AddItemToArray(a, cJSON_CreateString(t));
        }
        a = cJSON_AddArrayToObject(r, "names");
        for (int i = 0; i < c->n_res; ++i) cJSON_AddItemToArray(a, cJSON_CreateString(c->res[i].name));
        cJSON *by = NULL;
        for (int m = 0; m < main->n_res; ++m) {
            if (!c->with_main[m]) continue;
            if (!by) by = cJSON_AddObjectToObject(r, "with_main");
            cs_res_text(&main->res[m], t, sizeof t);
            cJSON *l = cJSON_AddArrayToObject(by, t);
            for (int i = 0; i < c->n_res; ++i) {
                if (!(c->with_main[m] & 1u << i)) continue;
                cs_res_text(&c->res[i], t, sizeof t);
                cJSON_AddItemToArray(l, cJSON_CreateString(t));
            }
        }
    }
    num_json(o, "fps", v->fps, c->fps, NULL);
    num_json(o, "bitrate", v->bitrate, c->bitrate, "kbit/s");
    choice_json(o, "bitrate_mode", v->rc, c->rcs, cs_rc_name, CS_RC_N);
    num_json(o, "gop", v->gop, c->gop, c->gop_secs ? "s" : "frames");
    unsigned pm = v->codec >= 0 && v->codec < CS_CODEC_N ? c->profiles[cs_codec_base(v->codec)] : 0;
    choice_json(o, "profile", v->profile, pm, cs_prof_name, CS_PROF_N);
    num_json(o, "quality", v->quality, c->quality, NULL);
    return o;
}

static cJSON *x_json(int part, const cs_x_caps_t *c, const cs_x_t *s)
{
    cJSON *o = cJSON_CreateObject();
    for (int i = 0; i < CS_X_N; ++i) {
        const cs_x_def_t *d = &X[i];
        int v = s->v[i];
        if (d->part != part || !CS_OFFERED(c->r[i])) continue;
        if (d->kind == CS_K_NUM) {
            num_json(o, d->key, v, c->r[i], i == CS_X_WHITE_SECS ? "s" : NULL);
            continue;
        }
        if (d->kind == CS_K_BOOL) {
            bool_json(o, d->key, 1, v);
            continue;
        }
        cJSON *n = cJSON_AddObjectToObject(o, d->key);
        if (d->kind == CS_K_TIME) {
            char t[8];
            snprintf(t, sizeof t, "%02d:%02d", v / 60 % 24, v % 60);
            cJSON_AddStringToObject(n, "value", t);
            continue;
        }
        if (v < 0) cJSON_AddNullToObject(n, "value");
        else if (d->kind == CS_K_CHOICE) cJSON_AddStringToObject(n, "value", v < d->n_opts ? d->opts[v] : "");
        else cJSON_AddNumberToObject(n, "value", v);
        cJSON *a = cJSON_AddArrayToObject(n, "options");
        if (d->kind == CS_K_CHOICE) {
            for (int k = 0; k < d->n_opts; ++k)
                if (c->opts[i] & 1u << k) cJSON_AddItemToArray(a, cJSON_CreateString(d->opts[k]));
            continue;
        }
        cJSON_AddStringToObject(n, "unit", "us");
        if (i == CS_X_EXPOSURE) cJSON_AddItemToArray(a, cJSON_CreateNumber(0));
        for (int k = 0; k < c->n_shutters; ++k)
            if (cs_x_shutter_ok(c, i, c->shutter[k])) cJSON_AddItemToArray(a, cJSON_CreateNumber(c->shutter[k]));
    }
    return o;
}

static cJSON *osd_json(const cs_osd_caps_t *c, const cs_osd_t *v)
{
    cJSON *o = cJSON_CreateObject();
    if (c->name_len) {
        cJSON *n = cJSON_AddObjectToObject(o, "name");
        cJSON_AddStringToObject(n, "value", v->name);
        cJSON_AddNumberToObject(n, "max_length", c->name_len);
    }
    bool_json(o, "name_shown", c->name_switch, v->title.on);
    unsigned pm = c->positions;
    if (pm) {
        /* "custom": where the camera has it now, kept, not chosen. */
        choice_json(o, "name_position", v->title.pos, pm | (v->title.pos == CS_POS_CUSTOM ? 1u << CS_POS_CUSTOM : 0),
                    cs_pos_name, CS_POS_N);
        choice_json(o, "time_position", v->time.pos, pm | (v->time.pos == CS_POS_CUSTOM ? 1u << CS_POS_CUSTOM : 0),
                    cs_pos_name, CS_POS_N);
    }
    bool_json(o, "time_shown", c->time_switch, v->time.on);
    return o;
}

static cJSON *areas_json(const cs_areas_caps_t *c, const cs_areas_t *v)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "max", c->max < CS_AREAS ? c->max : CS_AREAS);
    if (CS_OFFERED(c->level)) {
        cJSON *l = cJSON_AddObjectToObject(o, "level");
        cJSON_AddNumberToObject(l, "min", c->level.min);
        cJSON_AddNumberToObject(l, "max", c->level.max);
    }
    cJSON *a = cJSON_AddArrayToObject(o, "areas");
    for (int i = 0; i < v->n && i < CS_AREAS; ++i) {
        const cs_area_t *r = &v->a[i];
        cJSON *e = cJSON_CreateObject();
        cJSON_AddNumberToObject(e, "x", r->x / (double)CS_COORD);
        cJSON_AddNumberToObject(e, "y", r->y / (double)CS_COORD);
        cJSON_AddNumberToObject(e, "width", r->w / (double)CS_COORD);
        cJSON_AddNumberToObject(e, "height", r->h / (double)CS_COORD);
        if (CS_OFFERED(c->level)) cJSON_AddNumberToObject(e, "level", r->level);
        cJSON_AddItemToArray(a, e);
    }
    return o;
}

static cJSON *texts_json(const cs_texts_caps_t *c, const cs_texts_t *v)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "max", c->max);
    cJSON_AddNumberToObject(o, "max_length", c->len);
    cJSON *p = cJSON_AddArrayToObject(o, "positions");
    for (int i = 0; i < CS_POS_N; ++i)
        if (c->positions & 1u << i) cJSON_AddItemToArray(p, cJSON_CreateString(cs_pos_name(i)));
    cJSON *a = cJSON_AddArrayToObject(o, "lines");
    for (int i = 0; i < CS_TEXTS_MAX && v->t[i].s[0]; ++i) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "text", v->t[i].s);
        cJSON_AddStringToObject(e, "position", cs_pos_name(v->t[i].pos));
        cJSON_AddItemToArray(a, e);
    }
    return o;
}

/* What the page works the rest out from as something is chosen: the power
 * the streams share, and VBR's bitrates (camset_enc.c's rule). */
static void enc_rules_json(cJSON *e, const cs_caps_t *c)
{
    if (c->power > 0) cJSON_AddNumberToObject(e, "power", (double)c->power);
    if (c->vbr_fps <= 0) return;
    cJSON *v = cJSON_AddObjectToObject(e, "vbr");
    cJSON_AddNumberToObject(v, "fps", c->vbr_fps);
    cJSON_AddNumberToObject(v, "h265_pct", CS_VBR_H265);
    cJSON_AddNumberToObject(v, "i_frame", CS_VBR_I);
    cJSON *r = cJSON_AddObjectToObject(v, "rates");
    for (int s = 0; s < CS_STREAMS; ++s)
        for (int i = 0; i < c->stream[s].n_res; ++i) {
            char t[32];
            cs_res_text(&c->stream[s].res[i], t, sizeof t);
            if (cJSON_GetObjectItemCaseSensitive(r, t) || !cs_vbr_rate(&c->stream[s].res[i], 1)) continue;
            cJSON *a = cJSON_AddArrayToObject(r, t);
            for (int q = 1; q <= 6; ++q) cJSON_AddItemToArray(a, cJSON_CreateNumber(cs_vbr_rate(&c->stream[s].res[i], q)));
        }
}

cJSON *cs_info_json(int ch, const cs_info_t *i)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "channel", ch);
    cJSON_AddStringToObject(o, "state", cs_state_name(i->state));
    cJSON_AddStringToObject(o, "error", i->error);
    if (i->state != CS_READY) return o;
    unsigned parts = cs_parts_offered(&i->caps);
    cJSON *b = cJSON_AddObjectToObject(o, "backend");
    for (int p = 0; p < CS_NPARTS; ++p)
        if (parts & 1u << p) cJSON_AddStringToObject(b, PARTS[p], i->backend[p]);
    if (parts & CS_PART_IMAGE) cJSON_AddItemToObject(o, "image", image_json(&i->caps.image, &i->set.image));
    if (parts & CS_PART_ENC) {
        cJSON *e = cJSON_AddObjectToObject(o, "encoding");
        for (int s = 0; s < CS_STREAMS; ++s)
            if (i->caps.stream[s].present)
                cJSON_AddItemToObject(e, STREAMS[s], stream_json(&i->caps.stream[s], &i->set.stream[s], &i->caps.stream[0]));
        enc_rules_json(e, &i->caps);
    }
    if (parts & CS_PART_OSD) cJSON_AddItemToObject(o, "osd", osd_json(&i->caps.osd, &i->set.osd));
    if (parts & CS_PART_LIGHT) cJSON_AddItemToObject(o, "light", x_json(CS_LIGHT, &i->caps.x, &i->set.x));
    if (parts & CS_PART_PARAM) cJSON_AddItemToObject(o, "params", x_json(CS_PARAM, &i->caps.x, &i->set.x));
    if (parts & CS_PART_MASKS) cJSON_AddItemToObject(o, "masks", areas_json(&i->caps.masks, &i->set.masks));
    if (parts & CS_PART_ROI) cJSON_AddItemToObject(o, "roi", areas_json(&i->caps.roi, &i->set.roi));
    if (parts & CS_PART_TEXTS) cJSON_AddItemToObject(o, "texts", texts_json(&i->caps.texts, &i->set.texts));
    if (i->verified >= 0) {
        cJSON *w = cJSON_AddArrayToObject(o, "written");
        for (int p = 0; p < CS_NPARTS; ++p)
            if (i->written & 1u << p) cJSON_AddItemToArray(w, cJSON_CreateString(PARTS[p]));
        cJSON *r = cJSON_AddArrayToObject(o, "refused");
        for (int k = 0; k < i->n_refused && k < CS_REFUSED; ++k) cJSON_AddItemToArray(r, cJSON_CreateString(i->refused[k]));
        cJSON_AddBoolToObject(o, "verified", i->verified);
        cJSON_AddStringToObject(o, "mismatch", i->mismatch);
        if (i->restarting) cJSON_AddBoolToObject(o, "restarting", 1);
        if (i->adjusted[0]) cJSON_AddStringToObject(o, "adjusted", i->adjusted);
    }
    return o;
}

/* ---- a PUT's body ----------------------------------------------------------------------------- */

static int get_int(const cJSON *v, const char *key, int *out, char *why, size_t cap)
{
    if (!cJSON_IsNumber(v) || v->valuedouble < -1e9 || v->valuedouble > 1e9)
        return fail(why, cap, "%s: a number", key);
    *out = (int)(v->valuedouble + (v->valuedouble < 0 ? -0.5 : 0.5));
    return 0;
}

static int get_bool(const cJSON *v, const char *key, int *out, char *why, size_t cap)
{
    if (!cJSON_IsBool(v)) return fail(why, cap, "%s: true or false", key);
    *out = cJSON_IsTrue(v);
    return 0;
}

static int get_choice(const cJSON *v, const char *key, int (*parse)(const char *), int *out, char *why, size_t cap)
{
    int k = cJSON_IsString(v) ? parse(v->valuestring) : -1;
    if (k < 0) return fail(why, cap, "%s: not one of its options", key);
    *out = k;
    return 0;
}

static int image_from(const cJSON *o, cs_image_t *s, char *why, size_t cap)
{
    const cJSON *it;
    cJSON_ArrayForEach(it, o) {
        const char *k = it->string;
        int done = 0;
        for (int i = 0; i < N_IMG_NUM && !done; ++i)
            if (!strcmp(k, IMG_NUM[i].key)) {
                if (get_int(it, k, &VAL(s, IMG_NUM[i].v), why, cap) < 0) return -1;
                done = 1;
            }
        if (done) continue;
        if (!strcmp(k, "day_night")) {
            if (get_choice(it, k, cs_dn_parse, &s->daynight, why, cap) < 0) return -1;
        } else if (!strcmp(k, "mirror")) {
            if (get_bool(it, k, &s->mirror, why, cap) < 0) return -1;
        } else if (!strcmp(k, "flip")) {
            if (get_bool(it, k, &s->flip, why, cap) < 0) return -1;
        } else if (!strcmp(k, "wdr")) {
            if (get_bool(it, k, &s->wdr, why, cap) < 0) return -1;
        } else {
            return fail(why, cap, "image.%s: no such setting", k);
        }
    }
    return 0;
}

/* "1920x1080", or a camera's name for one ("1080P"). */
static int res_from(const cJSON *v, cs_res_t *r, char *why, size_t cap)
{
    if (!cJSON_IsString(v) || !v->valuestring[0] || strlen(v->valuestring) >= sizeof r->name)
        return fail(why, cap, "resolution: \"WIDTHxHEIGHT\" or the camera's name for it");
    memset(r, 0, sizeof *r);
    int w, h, n = 0;
    if (sscanf(v->valuestring, "%dx%d%n", &w, &h, &n) == 2 && !v->valuestring[n] && w > 0 && h > 0) {
        r->w = w;
        r->h = h;
    } else {
        snprintf(r->name, sizeof r->name, "%s", v->valuestring);
    }
    return 0;
}

static int stream_from(const cJSON *o, cs_stream_t *s, char *why, size_t cap)
{
    const cJSON *it;
    cJSON_ArrayForEach(it, o) {
        const char *k = it->string;
        int done = 0;
        for (int i = 0; i < N_STR_NUM && !done; ++i)
            if (!strcmp(k, STR_NUM[i].key)) {
                if (get_int(it, k, &VAL(s, STR_NUM[i].v), why, cap) < 0) return -1;
                done = 1;
            }
        if (done) continue;
        if (!strcmp(k, "enabled")) {
            if (get_bool(it, k, &s->on, why, cap) < 0) return -1;
        } else if (!strcmp(k, "audio")) {
            if (get_bool(it, k, &s->audio, why, cap) < 0) return -1;
        } else if (!strcmp(k, "codec")) {
            if (get_choice(it, k, cs_codec_parse, &s->codec, why, cap) < 0) return -1;
        } else if (!strcmp(k, "resolution")) {
            if (res_from(it, &s->res, why, cap) < 0) return -1;
        } else if (!strcmp(k, "bitrate_mode")) {
            if (get_choice(it, k, cs_rc_parse, &s->rc, why, cap) < 0) return -1;
        } else if (!strcmp(k, "profile")) {
            if (get_choice(it, k, cs_prof_parse, &s->profile, why, cap) < 0) return -1;
        } else {
            return fail(why, cap, "encoding: %s: no such setting", k);
        }
    }
    return 0;
}

static int osd_from(const cJSON *o, cs_osd_t *s, char *why, size_t cap)
{
    const cJSON *it;
    cJSON_ArrayForEach(it, o) {
        const char *k = it->string;
        if (!strcmp(k, "name")) {
            if (!cJSON_IsString(it) || strlen(it->valuestring) >= sizeof s->name)
                return fail(why, cap, "osd.name: text of at most %d bytes", (int)sizeof s->name - 1);
            snprintf(s->name, sizeof s->name, "%s", it->valuestring);
        } else if (!strcmp(k, "name_shown")) {
            if (get_bool(it, k, &s->title.on, why, cap) < 0) return -1;
        } else if (!strcmp(k, "time_shown")) {
            if (get_bool(it, k, &s->time.on, why, cap) < 0) return -1;
        } else if (!strcmp(k, "name_position")) {
            if (get_choice(it, k, cs_pos_parse, &s->title.pos, why, cap) < 0) return -1;
        } else if (!strcmp(k, "time_position")) {
            if (get_choice(it, k, cs_pos_parse, &s->time.pos, why, cap) < 0) return -1;
        } else {
            return fail(why, cap, "osd.%s: no such setting", k);
        }
    }
    return 0;
}

static int x_from(const cJSON *o, int part, cs_x_t *s, char *why, size_t cap)
{
    const cJSON *it;
    cJSON_ArrayForEach(it, o) {
        int i = 0;
        while (i < CS_X_N && (X[i].part != part || strcmp(X[i].key, it->string))) ++i;
        if (i == CS_X_N) return fail(why, cap, "%s.%s: no such setting", PARTS[part], it->string);
        const cs_x_def_t *d = &X[i];
        if (d->kind == CS_K_BOOL) {
            if (get_bool(it, d->key, &s->v[i], why, cap) < 0) return -1;
        } else if (d->kind == CS_K_CHOICE) {
            int k = cJSON_IsString(it) ? parse_of(d->opts, d->n_opts, it->valuestring) : -1;
            if (k < 0) return fail(why, cap, "%s: not one of its options", d->key);
            s->v[i] = k;
        } else if (d->kind == CS_K_TIME) {
            int h, m, n = 0;
            if (!cJSON_IsString(it) || sscanf(it->valuestring, "%2d:%2d%n", &h, &m, &n) != 2 || it->valuestring[n] ||
                h < 0 || h > 23 || m < 0 || m > 59)
                return fail(why, cap, "%s: \"HH:MM\"", d->key);
            s->v[i] = h * 60 + m;
        } else if (get_int(it, d->key, &s->v[i], why, cap) < 0) {
            return -1;
        }
    }
    return 0;
}

/* { "areas": [{"x", "y", "width", "height" in 0..1, "level"}] }: the whole list. */
static int areas_from(const cJSON *o, const char *part, cs_areas_t *s, char *why, size_t cap)
{
    const cJSON *l = NULL, *it;
    cJSON_ArrayForEach(it, o) {
        if (strcmp(it->string, "areas")) return fail(why, cap, "%s.%s: no such setting", part, it->string);
        l = it;
    }
    if (!cJSON_IsArray(l) || cJSON_GetArraySize(l) > CS_AREAS)
        return fail(why, cap, "%s.areas: a list of at most %d", part, CS_AREAS);
    memset(s, 0, sizeof *s);
    cJSON_ArrayForEach(it, l) {
        cs_area_t *a = &s->a[s->n];
        const struct { const char *k; int *v; } F[] = { { "x", &a->x }, { "y", &a->y }, { "width", &a->w }, { "height", &a->h } };
        for (int i = 0; i < 4; ++i) {
            const cJSON *v = cJSON_GetObjectItemCaseSensitive(it, F[i].k);
            if (!cJSON_IsNumber(v) || !(v->valuedouble >= 0 && v->valuedouble <= 1))
                return fail(why, cap, "%s.areas[%d].%s: a number in 0..1", part, s->n, F[i].k);
            *F[i].v = (int)(v->valuedouble * CS_COORD + 0.5);
        }
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(it, "level");
        if (v && get_int(v, "level", &a->level, why, cap) < 0) return -1;
        ++s->n;
    }
    return 0;
}

/* { "lines": [{"text", "position"}] }: every line. */
static int texts_from(const cJSON *o, cs_texts_t *s, char *why, size_t cap)
{
    const cJSON *l = NULL, *it;
    cJSON_ArrayForEach(it, o) {
        if (strcmp(it->string, "lines")) return fail(why, cap, "texts.%s: no such setting", it->string);
        l = it;
    }
    if (!cJSON_IsArray(l) || cJSON_GetArraySize(l) > CS_TEXTS_MAX)
        return fail(why, cap, "texts.lines: a list of at most %d", CS_TEXTS_MAX);
    memset(s, 0, sizeof *s);
    int n = 0;
    cJSON_ArrayForEach(it, l) {
        const cJSON *t = cJSON_GetObjectItemCaseSensitive(it, "text"), *p = cJSON_GetObjectItemCaseSensitive(it, "position");
        if (!cJSON_IsString(t) || strlen(t->valuestring) >= sizeof s->t[n].s)
            return fail(why, cap, "texts.lines[%d].text: text of at most %d bytes", n, (int)sizeof s->t[n].s - 1);
        snprintf(s->t[n].s, sizeof s->t[n].s, "%s", t->valuestring);
        s->t[n].pos = -1;
        if (p && get_choice(p, "position", cs_pos_parse, &s->t[n].pos, why, cap) < 0) return -1;
        ++n;
    }
    return 0;
}

int cs_set_from_json(const cJSON *o, const cs_caps_t *caps, cs_set_t *s, unsigned *parts, char *why, size_t cap)
{
    (void)caps;
    *parts = 0;
    if (!cJSON_IsObject(o)) return fail(why, cap, "the settings: an object");
    const cJSON *it;
    cJSON_ArrayForEach(it, o) {
        const char *k = it->string;
        if (!cJSON_IsObject(it)) return fail(why, cap, "%s: an object", k);
        if (!strcmp(k, "image")) {
            if (image_from(it, &s->image, why, cap) < 0) return -1;
            *parts |= CS_PART_IMAGE;
        } else if (!strcmp(k, "encoding")) {
            const cJSON *st;
            cJSON_ArrayForEach(st, it) {
                int n = parse_of(STREAMS, CS_STREAMS, st->string);
                if (n < 0 || !cJSON_IsObject(st)) return fail(why, cap, "encoding: \"main\" and \"sub\" objects");
                if (stream_from(st, &s->stream[n], why, cap) < 0) return -1;
            }
            *parts |= CS_PART_ENC;
        } else if (!strcmp(k, "osd")) {
            if (osd_from(it, &s->osd, why, cap) < 0) return -1;
            *parts |= CS_PART_OSD;
        } else if (!strcmp(k, "light")) {
            if (x_from(it, CS_LIGHT, &s->x, why, cap) < 0) return -1;
            *parts |= CS_PART_LIGHT;
        } else if (!strcmp(k, "params")) {
            if (x_from(it, CS_PARAM, &s->x, why, cap) < 0) return -1;
            *parts |= CS_PART_PARAM;
        } else if (!strcmp(k, "masks")) {
            if (areas_from(it, k, &s->masks, why, cap) < 0) return -1;
            *parts |= CS_PART_MASKS;
        } else if (!strcmp(k, "roi")) {
            if (areas_from(it, k, &s->roi, why, cap) < 0) return -1;
            *parts |= CS_PART_ROI;
        } else if (!strcmp(k, "texts")) {
            if (texts_from(it, &s->texts, why, cap) < 0) return -1;
            *parts |= CS_PART_TEXTS;
        } else {
            return fail(why, cap, "%s: not a part of the camera's settings (image, encoding, osd, light, params, masks, "
                                  "roi, texts)", k);
        }
    }
    if (!*parts) return fail(why, cap, "nothing to write: image, encoding, osd, light, params, masks, roi or texts");
    return 0;
}
