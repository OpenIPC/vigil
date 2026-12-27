/* SPDX-License-Identifier: GPL-3.0-or-later */
/* camset_hik.c — a Hikvision camera's own settings (camset.h) over ISAPI:
 * the XML documents its web page sets, each with what it can be set to in
 * the document beside it (/capabilities).
 *
 *   /ISAPI/Image/channels/<n>                 picture, day and night, light,
 *                                             exposure; written by section
 *   /ISAPI/Image/channels/<n>/supplementLight which light, how bright
 *   /ISAPI/Streaming/channels/<n>01, 02       the encoding
 *   /ISAPI/System/Video/inputs/channels/<n>   the name
 *   .../overlays, .../privacyMask             name, time, texts; masks
 *   /ISAPI/Smart/ROI/channels/<n>01           regions encoded better
 *
 * A document is changed in place (hik_xml.h): what vigil does not know
 * stays as the camera gave it. Only the documents, and of the picture
 * only the sections, that a change is in are written.
 *
 * The formats are those of real cameras' answers that others published and
 * of the requests the cameras' own pages make (docs/hikvision.md); no
 * Hikvision camera has been written to with this yet. Heights are counted
 * from the picture's bottom edge. */
#define _DEFAULT_SOURCE
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "camset.h"
#include "hik_isapi.h"
#include "hik_proto.h"

#define READ_MS  5000
#define WRITE_MS 10000                  /* a new encoding takes longer than a question */
#define N(a) ((int)(sizeof a / sizeof a[0]))

/* ---- a document and what it can be ---- */

typedef struct {
    hx_el_t v, c;                       /* the values, the capabilities */
} doc_t;

/* What it can be alone: while a document is changed nothing of what it
 * said is kept, a change moves all of it. */
static doc_t caps_of(const cs_hik_t *h, int i) { return (doc_t){ { NULL, NULL, 0, 0 }, hx_root(&h->cap[i]) }; }
static doc_t doc_of(const cs_hik_t *h, int i) { return (doc_t){ hx_root(&h->d[i]), hx_root(&h->cap[i]) }; }

/* What the capabilities list at `path`; "" nothing. */
static const char *opts(doc_t d, const char *path, char *buf, size_t cap)
{
    if (hx_attr(d.c, path, "opt", buf, cap) < 0) buf[0] = 0;
    return buf;
}

/* Word `i` of a list "a,b,c": 1, 0 past its end. */
static int word(const char *list, int i, char *out, size_t cap)
{
    while (*list) {
        size_t n = strcspn(list, ",");
        if (!i--) {
            while (n && *list == ' ') ++list, --n;
            while (n && list[n - 1] == ' ') --n;
            snprintf(out, cap, "%.*s", (int)n, list);
            return 1;
        }
        list += n + (list[n] == ',');
    }
    return 0;
}
static int lists(const char *list, const char *w)
{
    char t[48];
    for (int i = 0; word(list, i, t, sizeof t); ++i)
        if (!strcasecmp(t, w)) return 1;
    return 0;
}
/* A switch that can be both; "ture" is how some firmware spells it. */
static int switchable(doc_t d, const char *path)
{
    char o[64];
    opts(d, path, o, sizeof o);
    return (lists(o, "true") || lists(o, "ture")) && lists(o, "false");
}

/* Its range: min and max, or the numbers it lists; min > max: neither. */
static cs_range_t range_of(doc_t d, const char *path)
{
    char a[16], b[16], o[512], t[48];
    if (hx_attr(d.c, path, "min", a, sizeof a) == 0 && hx_attr(d.c, path, "max", b, sizeof b) == 0 && a[0] && b[0])
        return (cs_range_t){ atoi(a), atoi(b) };
    cs_range_t r = { 1, 0 };
    opts(d, path, o, sizeof o);
    for (int i = 0; word(o, i, t, sizeof t); ++i) {
        char *e;
        long v = strtol(t, &e, 10);
        if (*e || !t[0]) return (cs_range_t){ 1, 0 };
        if (!i || v < r.min) r.min = (int)v;
        if (!i || v > r.max) r.max = (int)v;
    }
    return r;
}

/* A number there is, with its range: 1. `known`: 0..100 where the camera
 * says no range (firmware before capabilities). */
static int num_at(doc_t d, const char *path, int known, cs_range_t *r, int *v)
{
    int n = hx_num(d.v, path, -1);
    cs_range_t g = range_of(d, path);
    if (g.min > g.max && known && !d.c.p) g = (cs_range_t){ 0, 100 };
    if (n < 0 || g.min >= g.max) return 0;
    if (n < g.min) g.min = n;
    if (n > g.max) g.max = n;
    *r = g;
    *v = n;
    return 1;
}
static int x_num(doc_t d, const char *path, int id, cs_caps_t *c, cs_set_t *s)
{
    return num_at(d, path, 0, &c->x.r[id], &s->x.v[id]);
}
static void x_bool(doc_t d, const char *path, int id, cs_caps_t *c, cs_set_t *s)
{
    int v = hx_bool(d.v, path);
    if (v < 0 || !switchable(d, path)) return;
    c->x.r[id] = (cs_range_t){ 0, 1 };
    s->x.v[id] = v;
}
static void x_choice(cs_caps_t *c, cs_set_t *s, int id, unsigned bits, int v)
{
    if (!(bits & (bits - 1))) return;           /* one is no choice */
    c->x.r[id] = (cs_range_t){ 0, cs_x_def(id)->n_opts - 1 };
    c->x.opts[id] = bits;
    s->x.v[id] = v;
}
static unsigned offered(doc_t d, const char *path, const char *const *w, int n)
{
    char o[512];
    unsigned m = 0;
    opts(d, path, o, sizeof o);
    for (int i = 0; i < n; ++i)
        if (w[i] && lists(o, w[i])) m |= 1u << i;
    return m;
}
static int index_of(hx_el_t v, const char *path, const char *const *w, int n)
{
    char t[48];
    if (hx_text(v, path, t, sizeof t) < 0) return -1;
    for (int i = 0; i < n; ++i)
        if (w[i] && !strcasecmp(w[i], t)) return i;
    return -1;
}

/* ---- the camera's words, by CS_* ---- */

static const char *const DN[] = { "auto", "day", "night", "schedule" };                 /* CS_DN_*, day_night_switch */
static const char *const LIGHTS[] = { "irLight", "colorVuWhiteLight", "eventIntelligence", "close" };
static const char *const WB[] = { "auto1", "incandescentlight", NULL, "naturallight" };
static const char *const MAINS[] = { NULL, "50hz", "60hz" };
static const char *const PROF[CS_PROF_N] = { "Baseline", "Main", "High" };
static const char *const RC[CS_RC_N] = { "CBR", "VBR" };
static const char *const WAYS[] = { "any", "LEFTRIGHT", "UPDOWN", "CENTER" };            /* mirror 1, flip 2 */
enum { BL_OFF, BL_ON, BL_AUTO, BL_HIGHLIGHT, BL_WDR };                                   /* "backlight" */

/* ---- the picture ---- */

/* The sections of the picture's document vigil writes, each at an address of its own. */
enum { S_COLOR, S_SHARP, S_IRCUT, S_FLIP, S_WDR, S_BLC, S_HLC, S_WB, S_EXPOSURE, S_SHUTTER, S_GAIN, S_MAINS, S_NR, S_DEHAZE,
       S_EIS, S_LDC, S_CORRIDOR, S_N };
static const struct { const char *el, *at; } SECTION[S_N] = {
    [S_COLOR] = { "Color", "color" }, [S_SHARP] = { "Sharpness", "sharpness" }, [S_IRCUT] = { "IrcutFilter", "ircutFilter" },
    [S_FLIP] = { "ImageFlip", "imageFlip" }, [S_WDR] = { "WDR", "WDR" }, [S_BLC] = { "BLC", "BLC" }, [S_HLC] = { "HLC", "HLC" },
    [S_WB] = { "WhiteBalance", "whiteBalance" }, [S_EXPOSURE] = { "Exposure", "exposure" }, [S_SHUTTER] = { "Shutter", "Shutter" },
    [S_GAIN] = { "Gain", "Gain" }, [S_MAINS] = { "powerLineFrequency", "powerLineFrequency" },
    [S_NR] = { "NoiseReduce", "noiseReduce" }, [S_DEHAZE] = { "Dehaze", "dehaze" }, [S_EIS] = { "EIS", "EIS" },
    [S_LDC] = { "LensDistortionCorrection", "lensDistortionCorrection" }, [S_CORRIDOR] = { "corridor", "corridor" },
};

static int minutes(hx_el_t e, const char *path)
{
    char t[16];
    int h, m;
    if (hx_text(e, path, t, sizeof t) < 0 || sscanf(t, "%d:%d", &h, &m) != 2) return -1;
    return h < 0 || h > 24 || m < 0 || m > 59 ? -1 : (h * 60 + m) % (24 * 60);
}

/* "1/25" in microseconds; 0 not a time. */
static int shutter_us(const char *t)
{
    char *e;
    double a = strtod(t, &e), b = 1;
    if (e == t) return 0;
    if (*e == '/') {
        t = e + 1;
        b = strtod(t, &e);
    }
    return *e || !(a > 0 && a < 1000) || !(b > 0 && b < 1e7) ? 0 : (int)lround(a / b * 1e6);
}
static int shutter_at(doc_t d, const char *path)
{
    char t[32];
    return hx_text(d.v, path, t, sizeof t) == 0 ? shutter_us(t) : 0;
}
/* The camera's word for one of its times. */
static int shutter_word(doc_t d, const char *path, int us, char *out, size_t cap)
{
    char o[512];
    opts(d, path, o, sizeof o);
    for (int i = 0; word(o, i, out, cap); ++i)
        if (shutter_us(out) == us) return 1;
    return 0;
}

/* Whether its exposure can be fixed as well as left to it. */
#define SHUT  "Shutter/ShutterLevel"
#define LONG_ "Shutter/maxShutterLevelLimit"
#define SHORT "Shutter/minShutterLevelLimit"
static int exposure_modes(doc_t d)
{
    char o[128];
    opts(d, "Exposure/ExposureType", o, sizeof o);
    return lists(o, "auto") && lists(o, "manual") && shutter_at(d, SHUT) > 0;
}

static void parse_exposure(doc_t d, cs_caps_t *c, cs_set_t *s)
{
    char o[512], t[48];
    int *n = &c->x.n_shutters, now = shutter_at(d, SHUT), us;
    opts(d, SHUT, o, sizeof o);
    for (int i = 0; *n < CS_SHUTTERS && word(o, i, t, sizeof t); ++i)
        if ((us = shutter_us(t)) > 0) c->x.shutter[(*n)++] = us;
    if (!*n || !now) return;
    cs_range_t any = { 0, c->x.shutter[0] };
    if (!exposure_modes(d)) {
        /* One time: the longest it exposes for. */
        c->x.r[CS_X_EXP_MAX] = any;
        s->x.v[CS_X_EXP_MAX] = now;
        return;
    }
    hx_text(d.v, "Exposure/ExposureType", t, sizeof t);
    c->x.n_fixed = *n;
    c->x.r[CS_X_EXPOSURE] = any;
    s->x.v[CS_X_EXPOSURE] = !strcasecmp(t, "auto") ? 0 : !strcasecmp(t, "manual") ? now : -1;
    int hi = shutter_at(d, LONG_), lo = shutter_at(d, SHORT);
    if (hi && lo) {
        c->x.r[CS_X_EXP_MAX] = c->x.r[CS_X_EXP_MIN] = any;
        s->x.v[CS_X_EXP_MAX] = hi;
        s->x.v[CS_X_EXP_MIN] = lo;
    }
}

/* Backlight, WDR and highlight suppression are one choice, as on its own
 * page: a camera refuses most of them together. */
static int backlight_of(hx_el_t v)
{
    char t[16];
    hx_text(v, "WDR/mode", t, sizeof t);
    return !strcasecmp(t, "open") ? BL_WDR : !strcasecmp(t, "auto") ? BL_AUTO : hx_bool(v, "HLC/enabled") == 1 ? BL_HIGHLIGHT
         : hx_bool(v, "BLC/enabled") == 1 ? BL_ON : BL_OFF;
}

static void parse_image(const cs_hik_t *h, cs_caps_t *c, cs_set_t *s)
{
    doc_t d = doc_of(h, CS_HK_IMAGE);
    char o[256];
    if (!d.v.p) return;
    num_at(d, "Color/brightnessLevel", 1, &c->image.brightness, &s->image.brightness);
    num_at(d, "Color/contrastLevel", 1, &c->image.contrast, &s->image.contrast);
    num_at(d, "Color/saturationLevel", 1, &c->image.saturation, &s->image.saturation);
    num_at(d, "Color/hueLevel", 0, &c->image.hue, &s->image.hue);
    num_at(d, "Sharpness/SharpnessLevel", 1, &c->image.sharpness, &s->image.sharpness);
    /* It turns by its way: all three, or 180 degrees alone. */
    opts(d, "ImageFlip/ImageFlipStyle", o, sizeof o);
    int on = hx_bool(d.v, "ImageFlip/enabled"), both = lists(o, "CENTER"), way = lists(o, "LEFTRIGHT") && lists(o, "UPDOWN");
    if (on >= 0 && switchable(d, "ImageFlip/enabled") && (both || !o[0])) {
        int w = way ? index_of(d.v, "ImageFlip/ImageFlipStyle", WAYS, N(WAYS)) : 3;
        c->image.mirror = c->image.flip = 1;
        c->image.rotate_only = !way;
        s->image.mirror = on && w > 0 && (w & 1);
        s->image.flip = on && w > 0 && (w & 2);
    }
    /* Day and night: by itself, fixed, or by the clock. */
    unsigned dn = offered(d, "IrcutFilter/IrcutFilterType", DN, N(DN));
    int now = index_of(d.v, "IrcutFilter/IrcutFilterType", DN, N(DN));
    if (dn & 1u << 3) {
        int from = minutes(d.v, "IrcutFilter/Schedule/TimeRange/beginTime"), to = minutes(d.v, "IrcutFilter/Schedule/TimeRange/endTime");
        if (from < 0 || to < 0) {
            from = minutes(d.c, "IrcutFilter/Schedule/TimeRange/beginTime");
            to = minutes(d.c, "IrcutFilter/Schedule/TimeRange/endTime");
        }
        x_choice(c, s, CS_X_DN_SWITCH, dn, now);
        if (from >= 0 && to >= 0) {
            c->x.r[CS_X_DAY_FROM] = c->x.r[CS_X_DAY_TO] = (cs_range_t){ 0, 24 * 60 - 1 };
            s->x.v[CS_X_DAY_FROM] = from;
            s->x.v[CS_X_DAY_TO] = to;
        }
    } else if ((dn & (dn - 1)) && now >= 0) {
        c->image.daynight = dn;
        s->image.daynight = now;
    }
    x_num(d, "IrcutFilter/nightToDayFilterLevel", CS_X_DN_LEVEL, c, s);
    /* backlight */
    char wdr[64];
    unsigned b = 1u << BL_OFF;
    opts(d, "WDR/mode", wdr, sizeof wdr);
    if (hx_at(d.v, "WDR/mode").p && lists(wdr, "close"))
        b |= (lists(wdr, "open") ? 1u << BL_WDR : 0) | (lists(wdr, "auto") ? 1u << BL_AUTO : 0);
    if (hx_at(d.v, "HLC/enabled").p && switchable(d, "HLC/enabled")) b |= 1u << BL_HIGHLIGHT;
    if (hx_at(d.v, "BLC/enabled").p && switchable(d, "BLC/enabled")) b |= 1u << BL_ON;
    x_choice(c, s, CS_X_BACKLIGHT, b, backlight_of(d.v));
    if (b & 1u << BL_WDR) x_num(d, "WDR/WDRLevel", CS_X_WDR_LEVEL, c, s);
    if (b & 1u << BL_HIGHLIGHT) x_num(d, "HLC/HLCLevel", CS_X_HIGHLIGHT, c, s);
    x_bool(d, "Exposure/OverexposeSuppress/enabled", CS_X_OVEREXPOSURE, c, s);
    /* parameters */
    parse_exposure(d, c, s);
    if (!x_num(d, "Gain/GainLevel", CS_X_GAIN, c, s)) x_num(d, "Gain/GainLimit", CS_X_GAIN, c, s);
    x_choice(c, s, CS_X_WB, offered(d, "WhiteBalance/WhiteBalanceStyle", WB, N(WB)),
             index_of(d.v, "WhiteBalance/WhiteBalanceStyle", WB, N(WB)));
    x_choice(c, s, CS_X_MAINS, offered(d, "powerLineFrequency/powerLineFrequencyMode", MAINS, N(MAINS)),
             index_of(d.v, "powerLineFrequency/powerLineFrequencyMode", MAINS, N(MAINS)));
    hx_text(d.v, "NoiseReduce/mode", o, sizeof o);
    if (!strcasecmp(o, "general")) x_num(d, "NoiseReduce/GeneralMode/generalLevel", CS_X_NR, c, s);
    opts(d, "Dehaze/DehazeMode", o, sizeof o);
    if (lists(o, "close") && (lists(o, "open") || lists(o, "auto")) && hx_text(d.v, "Dehaze/DehazeMode", o, sizeof o) == 0) {
        c->x.r[CS_X_DEFOG] = (cs_range_t){ 0, 1 };
        s->x.v[CS_X_DEFOG] = strcasecmp(o, "close") != 0;
        x_num(d, "Dehaze/DehazeLevel", CS_X_DEFOG_LEVEL, c, s);
    }
    x_bool(d, "EIS/enabled", CS_X_DIS, c, s);
    x_bool(d, "LensDistortionCorrection/enabled", CS_X_LDC, c, s);
    if (hx_bool(d.v, "corridor/enabled") >= 0 && switchable(d, "corridor/enabled"))
        x_choice(c, s, CS_X_CORRIDOR, 3, hx_bool(d.v, "corridor/enabled"));
}

/* The light's document; its choices are in the picture's capabilities, or
 * in its own. */
static doc_t light_of(const cs_hik_t *h)
{
    doc_t d = doc_of(h, CS_HK_LIGHT);
    if (!d.c.p) d.c = hx_at(hx_root(&h->cap[CS_HK_IMAGE]), "SupplementLight");
    return d;
}
/* Where the white light's brightness is set as it stands; NULL the camera
 * sets it by itself, or it is not on. */
#define SMART_CFG "EventIntelligenceModeCfg/"
static const char *white_level(hx_el_t v)
{
    char m[32], by[16];
    hx_text(v, "supplementLightMode", m, sizeof m);
    int smart = !strcasecmp(m, LIGHTS[2]);
    if (!smart && strcasecmp(m, LIGHTS[1])) return NULL;
    hx_text(v, smart ? SMART_CFG "brightnessRegulatMode" : "mixedLightBrightnessRegulatMode", by, sizeof by);
    if (!strcasecmp(by, "auto")) return NULL;
    return smart ? SMART_CFG "whiteLightBrightness" : "whiteLightBrightness";
}

static void parse_light(const cs_hik_t *h, cs_caps_t *c, cs_set_t *s)
{
    doc_t d = light_of(h);
    if (!d.v.p) return;
    int now = index_of(d.v, "supplementLightMode", LIGHTS, N(LIGHTS));
    x_choice(c, s, CS_X_LIGHTS, offered(d, "supplementLightMode", LIGHTS, N(LIGHTS)), now);
    const char *at = white_level(d.v);
    if (at) x_num(d, at, CS_X_WHITE_LEVEL, c, s);
    if (now == 2) x_num(d, SMART_CFG "whiteLightTime", CS_X_WHITE_SECS, c, s);
}

/* ---- encoding ---- */

#define V "Video/"
static const char *rate_at(int rc) { return rc == CS_RC_CBR ? V "constantBitRate" : V "vbrUpperCap"; }

/* The frame rates are in hundredths; one below a picture a second is 1
 * here. */
static int fps_of(int hundredths) { return hundredths <= 0 ? 0 : hundredths < 100 ? 1 : hundredths / 100; }

static int quality_at(const char *list, int v)
{
    char t[16];
    int best = 0, far = 1 << 30;
    for (int i = 0; word(list, i, t, sizeof t); ++i)
        if (abs(atoi(t) - v) < far) far = abs(atoi(t) - v), best = i + 1;
    return best;
}

static void parse_stream(const cs_hik_t *h, int st, cs_stream_caps_t *c, cs_stream_t *s)
{
    doc_t d = doc_of(h, st ? CS_HK_SUB : CS_HK_MAIN);
    char w[256], hh[256], a[16], b[16], o[512];
    if (!hx_at(d.v, "Video").p || !hx_at(d.c, "Video").p) return;
    c->present = 1;
    c->enable = st && switchable(d, "enabled") ? CS_EN_SET : CS_EN_FIXED;
    s->on = hx_bool(d.v, "enabled") != 0;
    c->audio = hx_bool(d.v, "Audio/enabled") >= 0 && switchable(d, "Audio/enabled");
    s->audio = hx_bool(d.v, "Audio/enabled") == 1;
    opts(d, V "videoCodecType", o, sizeof o);
    if (lists(o, "H.264")) c->codecs |= 1u << CS_CODEC_H264;
    if (lists(o, "H.265")) c->codecs |= 1u << CS_CODEC_H265;
    hx_text(d.v, V "videoCodecType", o, sizeof o);
    s->codec = !strcasecmp(o, "H.264") ? CS_CODEC_H264 : !strcasecmp(o, "H.265") ? CS_CODEC_H265 : -1;
    c->profiles[CS_CODEC_H264] = offered(d, V "H264Profile", PROF, N(PROF));
    c->profiles[CS_CODEC_H265] = offered(d, V "H265Profile", PROF, N(PROF));
    for (int i = CS_CODEC_H264; i <= CS_CODEC_H265; i += CS_CODEC_H265 - CS_CODEC_H264)
        if (!(c->profiles[i] & (c->profiles[i] - 1))) c->profiles[i] = 0;       /* one is no choice */
    s->profile = index_of(d.v, s->codec == CS_CODEC_H265 ? V "H265Profile" : V "H264Profile", PROF, N(PROF));
    int smart = hx_bool(d.v, V "SmartCodec/enabled");
    if (smart >= 0) {
        if (c->codecs & 1u << CS_CODEC_H264) c->codecs |= 1u << CS_CODEC_H264P;
        if (c->codecs & 1u << CS_CODEC_H265) c->codecs |= 1u << CS_CODEC_H265P;
        c->profiles[CS_CODEC_H264P] = c->profiles[CS_CODEC_H264];
        c->profiles[CS_CODEC_H265P] = c->profiles[CS_CODEC_H265];
        if (smart && s->codec >= 0) s->codec = cs_codec_with(s->codec, 1);
    }
    /* The widths and the heights are two lists in one order. */
    opts(d, V "videoResolutionWidth", w, sizeof w);
    opts(d, V "videoResolutionHeight", hh, sizeof hh);
    s->res = (cs_res_t){ hx_num(d.v, V "videoResolutionWidth", 0), hx_num(d.v, V "videoResolutionHeight", 0), "" };
    int nw = 0, nh = 0;
    while (word(w, nw, a, sizeof a)) ++nw;
    while (word(hh, nh, a, sizeof a)) ++nh;
    for (int i = 0; nw == nh && c->n_res < CS_RES_MAX && word(w, i, a, sizeof a) && word(hh, i, b, sizeof b); ++i) {
        cs_res_t r = { atoi(a), atoi(b), "" };
        if (r.w > 0 && r.h > 0 && cs_res_find(c, &r) < 0) c->res[c->n_res++] = r;
    }
    if (s->res.w > 0 && c->n_res < CS_RES_MAX && cs_res_find(c, &s->res) < 0) c->res[c->n_res++] = s->res;
    cs_range_t f = range_of(d, V "maxFrameRate");
    int fps = hx_num(d.v, V "maxFrameRate", 0);
    if (f.min <= f.max && f.max >= 100) {
        if (!fps) fps = f.max;                  /* 0: as many as there are */
        c->fps = (cs_range_t){ 1, fps_of(fps > f.max ? fps : f.max) };
    }
    s->fps = fps_of(fps);
    c->rcs = offered(d, V "videoQualityControlType", RC, N(RC));
    s->rc = index_of(d.v, V "videoQualityControlType", RC, N(RC));
    num_at(d, rate_at(s->rc), 0, &c->bitrate, &s->bitrate);
    num_at(d, V "GovLength", 0, &c->gop, &s->gop);
    opts(d, V "fixedQuality", o, sizeof o);
    int n = 0, q = hx_num(d.v, V "fixedQuality", -1);
    while (word(o, n, a, sizeof a)) ++n;
    if (n > 1 && q >= 0) {
        c->quality = (cs_range_t){ 1, n };
        s->quality = quality_at(o, q);
    }
}

/* `v` at a path under Video, put in where the camera left it out. */
static int put_video(hx_doc_t *d, const char *path, const char *el, int v)
{
    char x[96];
    int r = hx_set_num(d, path, v);
    if (r >= 0) return r;
    snprintf(x, sizeof x, "<%s>%d</%s>", el, v, el);
    return hx_append(d, "Video", x);
}

static int apply_stream(cs_hik_t *h, int st, const cs_stream_caps_t *c, const cs_stream_t *a, const cs_stream_t *b)
{
    int i = st ? CS_HK_SUB : CS_HK_MAIN, did = 0;
    hx_doc_t *d = &h->d[i];
    doc_t k = caps_of(h, i);
    char o[512], t[16];
    if (!c->present) return 0;
#define DID(x) do { if ((x) > 0) did = 1; } while (0)
    if (c->enable == CS_EN_SET && a->on != b->on) DID(hx_set_bool(d, "enabled", b->on));
    if (!b->on) return did;
    if (c->audio && a->audio != b->audio) DID(hx_set_bool(d, "Audio/enabled", b->audio));
    if (a->codec != b->codec && b->codec >= 0) {
        DID(hx_set(d, V "videoCodecType", cs_codec_base(b->codec) == CS_CODEC_H265 ? "H.265" : "H.264"));
        DID(hx_set_bool(d, V "SmartCodec/enabled", cs_codec_smart(b->codec) > 0));
    }
    if ((a->profile != b->profile || a->codec != b->codec) && b->profile >= 0 && b->profile < CS_PROF_N && c->profiles[b->codec]) {
        const char *el = cs_codec_base(b->codec) == CS_CODEC_H265 ? "H265Profile" : "H264Profile";
        char p[32], x[80];
        snprintf(p, sizeof p, V "%s", el);
        int r = hx_set(d, p, PROF[b->profile]);
        snprintf(x, sizeof x, "<%s>%s</%s>", el, PROF[b->profile], el);
        DID(r < 0 ? hx_append(d, "Video", x) : r);
    }
    if (a->res.w != b->res.w || a->res.h != b->res.h) {
        DID(hx_set_num(d, V "videoResolutionWidth", b->res.w));
        DID(hx_set_num(d, V "videoResolutionHeight", b->res.h));
    }
    int fps = hx_num(hx_root(d), V "maxFrameRate", 0), paced = 0;
    if (a->fps != b->fps && CS_OFFERED(c->fps)) {
        /* The nearest it has: it lists 20 and 22, not 21. */
        int best = b->fps * 100, far = 1 << 30;
        opts(k, V "maxFrameRate", o, sizeof o);
        for (int n = 0; word(o, n, t, sizeof t); ++n)
            if (abs(atoi(t) - b->fps * 100) < far) far = abs(atoi(t) - b->fps * 100), best = atoi(t);
        DID(hx_set_num(d, V "maxFrameRate", fps = best));
        paced = 1;
    }
    if (a->gop != b->gop && CS_OFFERED(c->gop)) {
        /* A camera has it twice in one document, both the same. */
        for (int n = hx_count(hx_at(hx_root(d), "Video"), "GovLength"); n-- > 0;) {
            snprintf(o, sizeof o, V "GovLength[%d]", n);
            DID(hx_set_num(d, o, b->gop));
        }
        paced = 1;
    }
    /* The same distance in milliseconds, which it keeps beside. */
    if (paced && b->gop > 0 && fps > 0 && hx_at(hx_root(d), V "keyFrameInterval").p)
        DID(hx_set_num(d, V "keyFrameInterval", (int)lround(b->gop * 100000.0 / fps)));
    if (a->rc != b->rc && b->rc >= 0) DID(hx_set(d, V "videoQualityControlType", RC[b->rc]));
    if ((a->rc != b->rc || a->bitrate != b->bitrate) && b->bitrate > 0 && CS_OFFERED(c->bitrate)) {
        DID(put_video(d, rate_at(b->rc), rate_at(b->rc) + strlen(V), b->bitrate));
        /* The smart codecs' mean has to stay below it. */
        if (hx_num(hx_root(d), V "vbrAverageCap", 0) >= b->bitrate) DID(hx_set_num(d, V "vbrAverageCap", b->bitrate / 2));
    }
    if (a->quality != b->quality && CS_OFFERED(c->quality)) {
        opts(k, V "fixedQuality", o, sizeof o);
        if (word(o, b->quality - 1, t, sizeof t)) DID(hx_set(d, V "fixedQuality", t));
    }
#undef DID
    return did;
}

/* ---- the picture's own changes ---- */

/* Which sections changed; *first those switched off: before the others,
 * a camera checks each against what is on. */
static unsigned apply_image(cs_hik_t *h, const cs_caps_t *c, const cs_set_t *a, const cs_set_t *b, unsigned *first)
{
    hx_doc_t *d = &h->d[CS_HK_IMAGE];
    doc_t k = caps_of(h, CS_HK_IMAGE);
    unsigned did = 0;
    char t[64], o[256], x[512];
    if (!d->s) return 0;
#define DID(sec, x) do { if ((x) > 0) did |= 1u << (sec); } while (0)
#define NUM(sec, r, f, path) do { if (CS_OFFERED(r) && a->f != b->f) DID(sec, hx_set_num(d, path, b->f)); } while (0)
#define X_(id) (CS_OFFERED(c->x.r[id]) && a->x.v[id] != b->x.v[id] && b->x.v[id] >= 0)
#define XNUM(sec, id, path) do { if (X_(id)) DID(sec, hx_set_num(d, path, b->x.v[id])); } while (0)
#define XBOOL(sec, id, path) do { if (X_(id)) DID(sec, hx_set_bool(d, path, b->x.v[id])); } while (0)
#define XWORD(sec, id, w, path) do { if (X_(id) && b->x.v[id] < N(w) && w[b->x.v[id]]) DID(sec, hx_set(d, path, w[b->x.v[id]])); } while (0)
    NUM(S_COLOR, c->image.brightness, image.brightness, "Color/brightnessLevel");
    NUM(S_COLOR, c->image.contrast, image.contrast, "Color/contrastLevel");
    NUM(S_COLOR, c->image.saturation, image.saturation, "Color/saturationLevel");
    NUM(S_COLOR, c->image.hue, image.hue, "Color/hueLevel");
    NUM(S_SHARP, c->image.sharpness, image.sharpness, "Sharpness/SharpnessLevel");
    if (c->image.mirror && (a->image.mirror != b->image.mirror || a->image.flip != b->image.flip)) {
        int w = (b->image.mirror ? 1 : 0) | (b->image.flip ? 2 : 0);
        DID(S_FLIP, hx_set_bool(d, "ImageFlip/enabled", w != 0));
        /* Its way is left out while it is off. */
        if (w && opts(k, "ImageFlip/ImageFlipStyle", o, sizeof o)[0]) {
            int r = hx_set(d, "ImageFlip/ImageFlipStyle", WAYS[w]);
            snprintf(x, sizeof x, "<ImageFlipStyle>%s</ImageFlipStyle>", WAYS[w]);
            DID(S_FLIP, r < 0 ? hx_after(d, "ImageFlip/enabled", x) : r);
        }
    }
    if (c->image.daynight && a->image.daynight != b->image.daynight && b->image.daynight >= 0 && b->image.daynight < 3)
        DID(S_IRCUT, hx_set(d, "IrcutFilter/IrcutFilterType", DN[b->image.daynight]));
    XWORD(S_IRCUT, CS_X_DN_SWITCH, DN, "IrcutFilter/IrcutFilterType");
    if (X_(CS_X_DAY_FROM) || X_(CS_X_DAY_TO) || (X_(CS_X_DN_SWITCH) && b->x.v[CS_X_DN_SWITCH] == 3 && CS_OFFERED(c->x.r[CS_X_DAY_FROM]))) {
        int f = b->x.v[CS_X_DAY_FROM], e = b->x.v[CS_X_DAY_TO];
        snprintf(t, sizeof t, "%02d:%02d:00", f / 60, f % 60);
        snprintf(o, sizeof o, "%02d:%02d:00", e / 60, e % 60);
        if (hx_at(hx_root(d), "IrcutFilter/Schedule/TimeRange/endTime").p) {
            DID(S_IRCUT, hx_set(d, "IrcutFilter/Schedule/TimeRange/beginTime", t));
            DID(S_IRCUT, hx_set(d, "IrcutFilter/Schedule/TimeRange/endTime", o));
        } else {
            snprintf(x, sizeof x, "<Schedule><scheduleType>day</scheduleType><TimeRange><beginTime>%s</beginTime><endTime>%s</endTime>"
                                  "</TimeRange></Schedule>", t, o);
            DID(S_IRCUT, hx_append(d, "IrcutFilter", x));
        }
    }
    XNUM(S_IRCUT, CS_X_DN_LEVEL, "IrcutFilter/nightToDayFilterLevel");
    if (X_(CS_X_BACKLIGHT)) {
        int v = b->x.v[CS_X_BACKLIGHT];
        const struct { int sec, on, did; } SW[] = {
            { S_WDR, v == BL_WDR || v == BL_AUTO, hx_set(d, "WDR/mode", v == BL_WDR ? "open" : v == BL_AUTO ? "auto" : "close") },
            { S_HLC, v == BL_HIGHLIGHT, hx_set_bool(d, "HLC/enabled", v == BL_HIGHLIGHT) },
            { S_BLC, v == BL_ON, hx_set_bool(d, "BLC/enabled", v == BL_ON) } };
        for (int i = 0; i < N(SW); ++i) {
            DID(SW[i].sec, SW[i].did);
            if (SW[i].did > 0 && !SW[i].on) *first |= 1u << SW[i].sec;
        }
        /* Switched on, it wants to know where: anywhere, else the middle. */
        opts(k, "BLC/BLCMode", o, sizeof o);
        if (v == BL_ON && (lists(o, "AUTO") || lists(o, "CENTER"))) {
            const char *m = lists(o, "AUTO") ? "AUTO" : "CENTER";
            if (hx_text(hx_root(d), "BLC/BLCMode", t, sizeof t) < 0) {
                snprintf(x, sizeof x, "<BLCMode>%s</BLCMode>", m);
                DID(S_BLC, hx_after(d, "BLC/enabled", x));
            } else if (!strcasecmp(t, "CLOSE")) {
                DID(S_BLC, hx_set(d, "BLC/BLCMode", m));
            }
        }
    }
    XNUM(S_WDR, CS_X_WDR_LEVEL, "WDR/WDRLevel");
    XNUM(S_HLC, CS_X_HIGHLIGHT, "HLC/HLCLevel");
    XBOOL(S_EXPOSURE, CS_X_OVEREXPOSURE, "Exposure/OverexposeSuppress/enabled");
    if (X_(CS_X_EXPOSURE)) {
        int us = b->x.v[CS_X_EXPOSURE];
        DID(S_EXPOSURE, hx_set(d, "Exposure/ExposureType", us ? "manual" : "auto"));
        if (us && shutter_word(k, SHUT, us, t, sizeof t)) DID(S_SHUTTER, hx_set(d, SHUT, t));
    }
    const char *lng = c->x.n_fixed ? LONG_ : SHUT;
    if (X_(CS_X_EXP_MAX) && shutter_word(k, SHUT, b->x.v[CS_X_EXP_MAX], t, sizeof t)) DID(S_SHUTTER, hx_set(d, lng, t));
    if (X_(CS_X_EXP_MIN) && shutter_word(k, SHUT, b->x.v[CS_X_EXP_MIN], t, sizeof t)) DID(S_SHUTTER, hx_set(d, SHORT, t));
    cs_range_t g;
    int v;
    XNUM(S_GAIN, CS_X_GAIN, num_at((doc_t){ hx_root(d), k.c }, "Gain/GainLevel", 0, &g, &v) ? "Gain/GainLevel" : "Gain/GainLimit");
    XWORD(S_WB, CS_X_WB, WB, "WhiteBalance/WhiteBalanceStyle");
    XWORD(S_MAINS, CS_X_MAINS, MAINS, "powerLineFrequency/powerLineFrequencyMode");
    XNUM(S_NR, CS_X_NR, "NoiseReduce/GeneralMode/generalLevel");
    if (X_(CS_X_DEFOG)) {
        opts(k, "Dehaze/DehazeMode", o, sizeof o);
        DID(S_DEHAZE, hx_set(d, "Dehaze/DehazeMode", !b->x.v[CS_X_DEFOG] ? "close" : lists(o, "open") ? "open" : "auto"));
        if (!b->x.v[CS_X_DEFOG]) *first |= did & 1u << S_DEHAZE;
    }
    XNUM(S_DEHAZE, CS_X_DEFOG_LEVEL, "Dehaze/DehazeLevel");
    XBOOL(S_EIS, CS_X_DIS, "EIS/enabled");
    XBOOL(S_LDC, CS_X_LDC, "LensDistortionCorrection/enabled");
    XBOOL(S_CORRIDOR, CS_X_CORRIDOR, "corridor/enabled");
    return did;
}

static int apply_light(cs_hik_t *h, const cs_caps_t *c, const cs_set_t *a, const cs_set_t *b)
{
    hx_doc_t *d = &h->d[CS_HK_LIGHT];
    int did = 0;
    const char *at = white_level(hx_root(d));
    if (X_(CS_X_WHITE_LEVEL) && at) did |= hx_set_num(d, at, b->x.v[CS_X_WHITE_LEVEL]) > 0;
    if (X_(CS_X_WHITE_SECS)) did |= hx_set_num(d, SMART_CFG "whiteLightTime", b->x.v[CS_X_WHITE_SECS]) > 0;
    if (X_(CS_X_LIGHTS) && b->x.v[CS_X_LIGHTS] < N(LIGHTS)) did |= hx_set(d, "supplementLightMode", LIGHTS[b->x.v[CS_X_LIGHTS]]) > 0;
    return did;
}

/* ---- the name, the time and the texts on the picture ---- */

#define TIME_EL  "DateTimeOverlay"
#define NAME_EL  "channelNameOverlay"
#define TEXT_EL  "TextOverlayList/TextOverlay"
#define TEXT_LEN 44                     /* the most a line takes */
#define NAME_LEN 32
#define TIME_COLS 23                    /* "01-01-2026 Thu 12:00:00" */
#define CORNERS  (1u << CS_POS_UL | 1u << CS_POS_UR | 1u << CS_POS_LL | 1u << CS_POS_LR)

/* A line's width in the grid, its letters as wide as the small stream's:
 * nothing says how wide the camera draws it. */
static int cols(const char *s)
{
    int n = 0;
    for (; *s; ++s)
        if (((unsigned char)*s & 0xc0) != 0x80) n += (unsigned char)*s >= 0xe0 ? 2 : 1;
    return n;
}
static int width_of(int n, int w) { return n * w / 88; }

/* What is drawn, and where: its top left corner. */
typedef struct {
    char path[48];
    int  x, y, w;
} drawn_t;

static int corner_of(int x, int y, int wide, int w, int h)
{
    int left = x <= w / 11, right = x * 10 >= w * 6 || x + wide >= w - w / 11;
    int top = y >= h - h * 2 / 9, low = y <= h * 5 / 18;
    if (!(left || right) || !(top || low)) return CS_POS_CUSTOM;
    return top ? (left ? CS_POS_UL : CS_POS_UR) : left ? CS_POS_LL : CS_POS_LR;
}

static int drawn_all(hx_el_t v, const char *name, int w, drawn_t *out, int max)
{
    int n = 0;
    char p[80], t[CS_NAME_MAX];
    int lines = hx_count(hx_at(v, "TextOverlayList"), "TextOverlay");
    for (int i = -2; i < lines && n < max; ++i) {
        drawn_t *o = &out[n];
        if (i < 0) snprintf(o->path, sizeof o->path, "%s", i == -2 ? NAME_EL : TIME_EL);
        else snprintf(o->path, sizeof o->path, TEXT_EL "[%d]", i);
        hx_el_t e = hx_at(v, o->path);
        if (hx_bool(e, "enabled") != 1) continue;
        o->x = hx_num(e, "positionX", -1);
        o->y = hx_num(e, "positionY", -1);
        if (o->x < 0 || o->y < 0) continue;
        snprintf(p, sizeof p, "displayText");
        if (i >= 0) hx_text(e, p, t, sizeof t);
        o->w = width_of(i == -1 ? TIME_COLS : cols(i == -2 ? name : t), w);
        ++n;
    }
    return n;
}

/* The element at `path` into a corner, clear of what else is drawn there. */
static void to_corner(hx_doc_t *d, const char *path, int pos, int wide, const char *name)
{
    int w, h, low = pos == CS_POS_LL || pos == CS_POS_LR, right = pos == CS_POS_UR || pos == CS_POS_LR;
    hx_el_t v = hx_root(d);
    hx_screen(v, 704, 576, &w, &h);
    int row = h / 18, y = low ? 2 * row : h - row, x = right && wide < w ? (w - wide) / 16 * 16 : 0;
    drawn_t o[16];
    int n = drawn_all(v, name, w, o, N(o));
    for (int k = 0, moved = 1; moved && k <= n; ++k) {
        moved = 0;
        for (int i = 0; i < n; ++i)
            if (strcmp(o[i].path, path) && o[i].x < x + wide && o[i].x + o[i].w > x && abs(o[i].y - y) < row) {
                y = low ? o[i].y + row : o[i].y - row;
                moved = 1;
            }
    }
    if (y < row || y > h) y = low ? 2 * row : h - row;
    char p[80];
    snprintf(p, sizeof p, "%s/positionX", path);
    hx_set_num(d, p, x);
    snprintf(p, sizeof p, "%s/positionY", path);
    hx_set_num(d, p, y);
}

/* The lines' places in the camera's list, those with something in them first. */
static int text_items(hx_el_t v, int out[CS_TEXTS_MAX], int *used)
{
    char t[CS_NAME_MAX];
    hx_el_t l = hx_at(v, "TextOverlayList");
    int n = 0, all = hx_count(l, "TextOverlay");
    for (int k = 0; k < 2; ++k) {
        for (int i = 0; i < all && n < CS_TEXTS_MAX; ++i) {
            char p[32];
            snprintf(p, sizeof p, "TextOverlay[%d]", i);
            hx_el_t e = hx_at(l, p);
            hx_text(e, "displayText", t, sizeof t);
            if (hx_at(e, "displayText").p && (hx_bool(e, "enabled") == 1 && t[0]) == !k) out[n++] = i;
        }
        if (!k) *used = n;
    }
    return n;
}

static int osd_item(hx_el_t v, const char *el, int wide, int w, int h, cs_osd_item_t *o)
{
    hx_el_t e = hx_at(v, el);
    int on = hx_bool(e, "enabled"), x = hx_num(e, "positionX", -1), y = hx_num(e, "positionY", -1);
    if (on < 0) return 0;
    o->on = on;
    o->pos = x < 0 || y < 0 ? CS_POS_CUSTOM : corner_of(x, y, wide, w, h);
    o->x = x < 0 ? 0 : hx_from_x(x, w);
    o->y = y < 0 ? 0 : hx_from_y(y, h);
    return 1;
}

/* Where the name is kept: the input's, else the overlay's own. */
static int name_doc(const cs_hik_t *h, const char **path)
{
    *path = "name";
    if (hx_at(hx_root(&h->d[CS_HK_INPUT]), "name").p) return CS_HK_INPUT;
    *path = NAME_EL "/name";
    return hx_at(hx_root(&h->d[CS_HK_OVERLAY]), *path).p ? CS_HK_OVERLAY : -1;
}

static void parse_osd(const cs_hik_t *h, cs_caps_t *c, cs_set_t *s)
{
    hx_el_t v = hx_root(&h->d[CS_HK_OVERLAY]);
    const char *at;
    int w, hh, i = name_doc(h, &at), used = 0, it[CS_TEXTS_MAX];
    if (i >= 0) {
        c->osd.name_len = NAME_LEN;
        hx_text(hx_root(&h->d[i]), at, s->osd.name, sizeof s->osd.name);
    }
    if (!v.p) return;
    hx_screen(v, 704, 576, &w, &hh);
    c->osd.name_switch = osd_item(v, NAME_EL, width_of(cols(s->osd.name), w), w, hh, &s->osd.title);
    c->osd.time_switch = osd_item(v, TIME_EL, width_of(TIME_COLS, w), w, hh, &s->osd.time);
    if (c->osd.name_switch && c->osd.time_switch) c->osd.positions = CORNERS;
    /* It says how many lines there can be, and lists those it has. */
    hx_el_t l = hx_at(v, "TextOverlayList");
    char sz[8];
    if (!l.p) return;
    int n = text_items(v, it, &used), max = hx_attr(l, "", "size", sz, sizeof sz) == 0 ? atoi(sz) : 0;
    c->texts.max = max < n ? n : max > CS_TEXTS_MAX ? CS_TEXTS_MAX : max;
    c->texts.len = TEXT_LEN;
    c->texts.positions = CORNERS;
    for (int k = 0; k < used; ++k) {
        char p[48];
        cs_osd_item_t o = { 0, 0, 0, 0 };
        snprintf(p, sizeof p, TEXT_EL "[%d]", it[k]);
        hx_text(hx_at(v, p), "displayText", s->texts.t[k].s, sizeof s->texts.t[k].s);
        osd_item(v, p, width_of(cols(s->texts.t[k].s), w), w, hh, &o);
        s->texts.t[k].pos = o.pos;
    }
}

static int put_item(hx_doc_t *d, const char *el, const cs_osd_item_t *a, const cs_osd_item_t *b, int wide, const char *name)
{
    char p[48];
    int did = 0;
    snprintf(p, sizeof p, "%s/enabled", el);
    if (a->on != b->on) did = hx_set_bool(d, p, b->on) > 0;
    if (a->pos != b->pos && b->pos >= 0 && b->pos < CS_POS_CUSTOM) {
        to_corner(d, el, b->pos, wide, name);
        did = 1;
    }
    return did;
}

static unsigned apply_osd(cs_hik_t *h, const cs_caps_t *c, const cs_set_t *a, const cs_set_t *b)
{
    hx_doc_t *d = &h->d[CS_HK_OVERLAY];
    unsigned did = 0, bit = 1u << CS_HK_OVERLAY;
    const char *at;
    int w, hh, i = name_doc(h, &at), used = 0, it[CS_TEXTS_MAX];
    if (c->osd.name_len && i >= 0 && strcmp(a->osd.name, b->osd.name) && hx_set(&h->d[i], at, b->osd.name) > 0) did |= 1u << i;
    if (!d->s) return did;
    hx_screen(hx_root(d), 704, 576, &w, &hh);
    if (c->osd.name_switch && put_item(d, NAME_EL, &a->osd.title, &b->osd.title, width_of(cols(b->osd.name), w), b->osd.name)) did |= bit;
    if (c->osd.time_switch && put_item(d, TIME_EL, &a->osd.time, &b->osd.time, width_of(TIME_COLS, w), b->osd.name)) did |= bit;
    int n = text_items(hx_root(d), it, &used);
    for (int k = 0; k < c->texts.max; ++k) {
        const char *p0 = a->texts.t[k].s, *p1 = b->texts.t[k].s;
        int from = a->texts.t[k].pos, to = b->texts.t[k].pos;
        char p[48], q[80];
        if (!strcmp(p0, p1) && (!p1[0] || from == to)) continue;
        if (k >= n) {
            /* One it does not list yet, with a number of its own. */
            int id = 1, all = hx_count(hx_at(hx_root(d), "TextOverlayList"), "TextOverlay");
            for (int j = 0; j < all; ++j) {
                snprintf(q, sizeof q, TEXT_EL "[%d]/id", j);
                int v = hx_num(hx_root(d), q, 0);
                if (v >= id) id = v + 1;
            }
            char x[256];
            snprintf(x, sizeof x, "<TextOverlay><id>%d</id><enabled>false</enabled><positionX>0</positionX><positionY>%d</positionY>"
                                  "<displayText></displayText></TextOverlay>", id, hh - hh / 18);
            if (hx_append(d, "TextOverlayList", x) < 0) continue;
            it[k] = all;
            n = k + 1;
        }
        snprintf(p, sizeof p, TEXT_EL "[%d]", it[k]);
        snprintf(q, sizeof q, "%s/displayText", p);
        hx_set(d, q, p1);
        snprintf(q, sizeof q, "%s/enabled", p);
        hx_set_bool(d, q, p1[0] != 0);
        if (p1[0] && to >= 0 && to < CS_POS_CUSTOM && (!p0[0] || from != to)) to_corner(d, p, to, width_of(cols(p1), w), b->osd.name);
        did |= bit;
    }
    return did;
}

/* ---- areas ---- */

typedef struct {
    int         doc;
    const char *list, *el;
    int         w, h;                   /* its usual grid */
} areas_t;
static const areas_t MASKS = { CS_HK_MASK, "PrivacyMaskRegionList", "PrivacyMaskRegion", 704, 576 };
static const areas_t ROIS = { CS_HK_ROI, "ROIRegionList", "ROIRegion", 704, 576 };

/* The rectangle around a region's points: 1, 0 it has none. */
static int area_of(hx_el_t e, int w, int h, cs_area_t *a)
{
    int xy[32][2], n = hx_points(hx_at(e, "RegionCoordinatesList"), "RegionCoordinates", w, h, xy, N(xy));
    int x0 = CS_COORD, y0 = CS_COORD, x1 = 0, y1 = 0;
    for (int i = 0; i < n; ++i) {
        if (xy[i][0] < x0) x0 = xy[i][0];
        if (xy[i][0] > x1) x1 = xy[i][0];
        if (xy[i][1] < y0) y0 = xy[i][1];
        if (xy[i][1] > y1) y1 = xy[i][1];
    }
    if (n < 3 || x1 <= x0 || y1 <= y0) return 0;
    *a = (cs_area_t){ x0, y0, x1 - x0, y1 - y0, hx_num(e, "qualityLevelOfROI", 0) };
    return 1;
}

/* Those in force, and which of its list each is. */
static int areas_read(hx_el_t v, const areas_t *k, cs_areas_t *s, int idx[CS_AREAS])
{
    int w, h, n = 0;
    char p[64];
    hx_screen(v, k->w, k->h, &w, &h);
    if (hx_bool(v, "enabled") != 1) return 0;           /* none of them is, whatever they say */
    int all = hx_count(hx_at(v, k->list), k->el);
    for (int i = 0; i < all && n < CS_AREAS; ++i) {
        snprintf(p, sizeof p, "%s/%s[%d]", k->list, k->el, i);
        hx_el_t e = hx_at(v, p);
        if (hx_bool(e, "enabled") != 0 && area_of(e, w, h, &s->a[n])) idx[n++] = i;
    }
    return n;
}

static void parse_areas(const cs_hik_t *h, const areas_t *k, cs_areas_caps_t *c, cs_areas_t *s)
{
    doc_t d = doc_of(h, k->doc);
    char sz[8], p[80];
    int idx[CS_AREAS];
    hx_el_t l = hx_at(d.v, k->list);
    if (!l.p || !hx_at(d.v, "enabled").p) return;
    int n = hx_count(l, k->el), max = hx_attr(l, "", "size", sz, sizeof sz) == 0 ? atoi(sz) : 0;
    if (hx_attr(d.c, k->list, "size", sz, sizeof sz) == 0 && atoi(sz) > max) max = atoi(sz);
    if (max < n) max = n;
    if (!max) max = 4;                          /* it lists none: every one takes these */
    c->max = max < CS_AREAS ? max : CS_AREAS;
    snprintf(p, sizeof p, "%s/%s/qualityLevelOfROI", k->list, k->el);
    if (k == &ROIS) {
        cs_range_t r = range_of(d, p);
        if (r.min > r.max) r = range_of(d, "qualityLevelOfROI");
        if (r.min < r.max) c->level = r;
    }
    s->n = areas_read(d.v, k, s, idx);
}

static int same_area(const cs_area_t *a, const cs_area_t *b)
{
    return a->x == b->x && a->y == b->y && a->w == b->w && a->h == b->h && a->level == b->level;
}

static int apply_areas(cs_hik_t *h, const areas_t *k, const cs_areas_caps_t *c, const cs_areas_t *b)
{
    hx_doc_t *d = &h->d[k->doc];
    cs_areas_t a = { 0, { { 0, 0, 0, 0, 0 } } };
    int idx[CS_AREAS], w, hh, did = 0;
    char p[96], x[1024];
    if (c->max <= 0) return 0;
    a.n = areas_read(hx_root(d), k, &a, idx);
    hx_screen(hx_root(d), k->w, k->h, &w, &hh);
    int all = hx_count(hx_at(hx_root(d), k->list), k->el);
#define AT(i, what) (snprintf(p, sizeof p, "%s/%s[%d]" what, k->list, k->el, i), p)
    /* All were off together: one set now must not bring the others back. */
    for (int i = 0; !a.n && b->n && i < all; ++i) hx_set_bool(d, AT(i, "/enabled"), 0);
    for (int i = 0; i < b->n; ++i) {
        const cs_area_t *r = &b->a[i];
        if (i < a.n && same_area(&a.a[i], r)) continue;
        int at = i < a.n ? idx[i] : -1, id = 1;
        for (int j = 0; at < 0 && j < all; ++j)
            if (hx_bool(hx_root(d), AT(j, "/enabled")) == 0) at = j;
        for (int j = 0; j < all; ++j)
            if (hx_num(hx_root(d), AT(j, "/id"), 0) >= id) id = hx_num(hx_root(d), p, 0) + 1;
        if (at < 0) {
            snprintf(x, sizeof x, "<%s><id>%d</id><enabled>true</enabled>%s<RegionCoordinatesList></RegionCoordinatesList></%s>", k->el, id,
                     k == &ROIS ? "<name></name><qualityLevelOfROI>3</qualityLevelOfROI>" : "", k->el);
            if (hx_append(d, k->list, x) < 0) return did;
            at = all++;
        }
        hx_set_bool(d, AT(at, "/enabled"), 1);
        /* From the bottom left, around by the right. */
        const int xy[4][2] = { { r->x, r->y + r->h }, { r->x + r->w, r->y + r->h }, { r->x + r->w, r->y }, { r->x, r->y } };
        hx_points_xml("RegionCoordinates", w, hh, xy, 4, x, sizeof x);
        if (hx_set_xml(d, AT(at, "/RegionCoordinatesList"), x) < 0) {
            char full[1100];
            snprintf(full, sizeof full, "<RegionCoordinatesList>%s</RegionCoordinatesList>", x);
            hx_append(d, AT(at, ""), full);
        }
        if (CS_OFFERED(c->level) && r->level > 0) hx_set_num(d, AT(at, "/qualityLevelOfROI"), r->level);
        did = 1;
    }
    for (int i = b->n; i < a.n; ++i) did |= hx_set_bool(d, AT(idx[i], "/enabled"), 0) >= 0;
#undef AT
    if (did) hx_set_bool(d, "enabled", b->n > 0);
    return did;
}

/* A mask taken away is left out of the list, as its page does it. */
static void drop_unused(hx_doc_t *d)
{
    char p[80];
    for (int i = hx_count(hx_at(hx_root(d), MASKS.list), MASKS.el) - 1; i >= 0; --i) {
        snprintf(p, sizeof p, "%s/%s[%d]", MASKS.list, MASKS.el, i);
        if (hx_bool(hx_at(hx_root(d), p), "enabled") == 0) hx_remove(d, p);
    }
}

/* ---- the whole ---- */

void cs_hik_free(cs_hik_t *h)
{
    for (int i = 0; i < CS_HK_N; ++i) {
        hx_doc_free(&h->d[i]);
        hx_doc_free(&h->cap[i]);
    }
}

void cs_hik_parse(const cs_hik_t *h, cs_caps_t *c, cs_set_t *s)
{
    parse_image(h, c, s);
    parse_light(h, c, s);
    for (int i = 0; i < CS_STREAMS; ++i) parse_stream(h, i, &c->stream[i], &s->stream[i]);
    parse_osd(h, c, s);
    parse_areas(h, &MASKS, &c->masks, &s->masks);
    parse_areas(h, &ROIS, &c->roi, &s->roi);
}

static int areas_same(const cs_areas_t *a, const cs_areas_t *b)
{
    int same = a->n == b->n;
    for (int i = 0; same && i < a->n; ++i) same = same_area(&a->a[i], &b->a[i]);
    return same;
}

unsigned cs_hik_apply(cs_hik_t *h, const cs_caps_t *c, const cs_set_t *cur, const cs_set_t *w, unsigned *sections, unsigned *first)
{
    unsigned did = 0;
    *first = 0;
    if ((*sections = apply_image(h, c, cur, w, first)) != 0) did |= 1u << CS_HK_IMAGE;
    if (apply_light(h, c, cur, w)) did |= 1u << CS_HK_LIGHT;
    for (int i = 0; i < CS_STREAMS; ++i)
        if (apply_stream(h, i, &c->stream[i], &cur->stream[i], &w->stream[i])) did |= 1u << (i ? CS_HK_SUB : CS_HK_MAIN);
    did |= apply_osd(h, c, cur, w);
    if (!areas_same(&cur->masks, &w->masks) && apply_areas(h, &MASKS, &c->masks, &w->masks)) {
        drop_unused(&h->d[CS_HK_MASK]);
        did |= 1u << CS_HK_MASK;
    }
    if (!areas_same(&cur->roi, &w->roi) && apply_areas(h, &ROIS, &c->roi, &w->roi)) did |= 1u << CS_HK_ROI;
    return did;
}

const char *cs_hik_section(int i, const char **at)
{
    if (i < 0 || i >= S_N) return NULL;
    *at = SECTION[i].at;
    return SECTION[i].el;
}

/* ---- asking the camera ---- */

/* Each document, in the order they are written: a stream's names the
 * channel too, so the name comes after. */
static const struct { const char *at, *words; unsigned parts; } DOC[CS_HK_N] = {
    [CS_HK_IMAGE] = { "/ISAPI/Image/channels/%d", "image", CS_PART_IMAGE | CS_PART_LIGHT | CS_PART_PARAM },
    [CS_HK_LIGHT] = { "/ISAPI/Image/channels/%d/supplementLight", "light", CS_PART_IMAGE | CS_PART_LIGHT | CS_PART_PARAM },
    [CS_HK_MAIN] = { "/ISAPI/Streaming/channels/%d01", "main stream", CS_PART_ENC },
    [CS_HK_SUB] = { "/ISAPI/Streaming/channels/%d02", "sub stream", CS_PART_ENC },
    [CS_HK_INPUT] = { "/ISAPI/System/Video/inputs/channels/%d", "name", CS_PART_OSD | CS_PART_TEXTS },
    [CS_HK_OVERLAY] = { "/ISAPI/System/Video/inputs/channels/%d/overlays", "text on the picture", CS_PART_OSD | CS_PART_TEXTS },
    [CS_HK_MASK] = { "/ISAPI/System/Video/inputs/channels/%d/privacyMask", "privacy masks", CS_PART_MASKS },
    [CS_HK_ROI] = { "/ISAPI/Smart/ROI/channels/%d01", "regions of interest", CS_PART_ROI },
};

static void path_of(int i, int ch, char *out, size_t cap)
{
    char f[96];
    snprintf(f, sizeof f, "%s", DOC[i].at);
    char *d = strstr(f, "%d");
    *d = 0;
    snprintf(out, cap, "%s%d%s", f, ch, d + 2);
}

/* One document: 0, 1 the camera has it not, -1 it is no use asking on. */
static int get(hik_conn_t *c, const char *path, hx_doc_t *d, char *err, size_t cap)
{
    int status = 0;
    hik_rc_t rc = hik_get_xml(c, path, READ_MS, d, &status, err, cap);
    if (rc == HIK_OK) return 0;
    return rc == HIK_ENOTSUP || (rc == HIK_EFAIL && status) ? 1 : -1;
}

/* The documents of `want` (bits). 0, 1 it has none, -1. */
static int raw_read(hik_conn_t *c, cs_hik_t *h, int ch, unsigned want, int caps, char *err, size_t cap)
{
    int n = 0, asked = 0;
    char path[128];
    for (int i = 0; i < CS_HK_N; ++i) {
        if (!(want & 1u << i)) continue;
        /* Which light is a choice of cameras with two, and in their picture's document. */
        if (i == CS_HK_LIGHT && caps && h->cap[CS_HK_IMAGE].s && !hx_at(hx_root(&h->cap[CS_HK_IMAGE]), "SupplementLight").p) continue;
        ++asked;
        path_of(i, ch, path, sizeof path);
        int rc = get(c, path, &h->d[i], err, cap);
        if (rc < 0) return -1;
        n += !rc;
        if (rc || !caps || i == CS_HK_INPUT || i == CS_HK_OVERLAY || i == CS_HK_MASK) continue;
        if (i == CS_HK_LIGHT && hx_at(hx_root(&h->cap[CS_HK_IMAGE]), "SupplementLight/supplementLightMode").p) continue;
        strcat(path, "/capabilities");
        if (get(c, path, &h->cap[i], err, cap) < 0) return -1;
    }
    return n || !asked ? 0 : 1;
}

static unsigned docs_of(unsigned parts)
{
    unsigned m = 0;
    for (int i = 0; i < CS_HK_N; ++i)
        if (DOC[i].parts & parts) m |= 1u << i;
    return m;
}

static int hfits(const cs_camera_t *cam) { return cam_is(&cam->addr, "hikvision") ? 2 : 0; }
static int hopen(hik_conn_t *c, const cs_camera_t *cam, const volatile int *quit, char *err, size_t cap)
{
    if (hik_conn_init(c, &cam->addr, quit) == 0) return 0;
    snprintf(err, cap, "no address to ask");
    return -1;
}
static int chan(const cs_camera_t *cam) { return cam->addr.channel > 0 ? cam->addr.channel + 1 : 1; }

static int hread(const cs_camera_t *cam, const volatile int *quit, unsigned parts, cs_caps_t *caps, cs_set_t *set, char *err,
                 size_t cap)
{
    hik_conn_t c;
    cs_hik_t h;
    memset(&h, 0, sizeof h);
    int rc = hopen(&c, cam, quit, err, cap);
    if (rc == 0) rc = raw_read(&c, &h, chan(cam), docs_of(parts), 1, err, cap);
    if (rc == 0) cs_hik_parse(&h, caps, set);
    cs_hik_free(&h);
    hik_conn_wipe(&c);
    return rc;
}

/* A section of the picture's document as one of its own. */
static char *section_xml(const cs_hik_t *h, int i)
{
    hx_el_t v = hx_root(&h->d[CS_HK_IMAGE]), e = hx_at(v, SECTION[i].el);
    char ns[128], has[128];
    if (!e.p) return NULL;
    size_t nl = strlen(SECTION[i].el), cap = e.n + sizeof ns + 128;
    char *x = malloc(cap);
    if (!x) return NULL;
    const char *rest = memchr(e.p, '>', e.n);
    int own = hx_attr(e, "", "xmlns", has, sizeof has) == 0;
    if (own || hx_attr(v, "", "xmlns", ns, sizeof ns) < 0 || rest[-1] == '/' || strncmp(e.p + 1, SECTION[i].el, nl))
        snprintf(x, cap, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>%.*s", (int)e.n, e.p);
    else
        snprintf(x, cap, "<?xml version=\"1.0\" encoding=\"UTF-8\"?><%s version=\"2.0\" xmlns=\"%s\"%.*s", SECTION[i].el, ns,
                 (int)(e.n - (size_t)(rest - e.p)), rest);
    return x;
}

typedef struct {
    int sent, bad, restart;             /* restart: a stream's */
    char (*refused)[160];
    int max, *n;
} put_t;

static hik_rc_t put(hik_conn_t *c, put_t *p, const char *path, const char *xml, const char *words, int stream, int quiet)
{
    char err[160];
    int again = 0;
    hik_rc_t rc = hik_put_xml(c, path, xml, WRITE_MS, &again, err, sizeof err);
    if (rc != HIK_OK && quiet) return rc;
    ++p->sent;
    if (rc != HIK_OK) {
        ++p->bad;
        cs_refuse(p->refused, p->max, p->n, "%s: %s", words, err);
    } else if (again && stream) {
        p->restart = 1;                         /* last, once it is read back */
    } else if (again) {
        cs_refuse(p->refused, p->max, p->n, "%s: in force once the camera restarts", words);
    }
    return rc;
}

/* The picture, by section; whole where a camera has no such address. */
static void put_image(hik_conn_t *c, put_t *p, const cs_hik_t *h, int ch, unsigned sections, unsigned first)
{
    char base[96], path[160];
    path_of(CS_HK_IMAGE, ch, base, sizeof base);
    for (int k = 0; k < 2; ++k)
        for (int i = 0; i < S_N; ++i) {
            if (!(sections & 1u << i) || !!(first & 1u << i) == k) continue;
            char *x = section_xml(h, i);
            snprintf(path, sizeof path, "%s/%s", base, SECTION[i].at);
            hik_rc_t rc = x ? put(c, p, path, x, SECTION[i].el, 0, 1) : HIK_ENOTSUP;
            free(x);
            if (rc == HIK_OK) continue;
            /* All of it at once then: every change is in it. */
            put(c, p, base, h->d[CS_HK_IMAGE].s, DOC[CS_HK_IMAGE].words, 0, 0);
            return;
        }
}

static int hsave(const cs_camera_t *cam, const volatile int *quit, unsigned parts, const cs_set_t *base, const cs_set_t *want,
                 cs_caps_t *caps_out, cs_set_t *got, unsigned *back, char refused[][160], int max, int *n_refused)
{
    hik_conn_t c;
    cs_hik_t h;
    char err[160] = "", path[128];
    put_t p = { 0, 0, 0, refused, max, n_refused };
    unsigned sections = 0, first = 0;
    int ch = chan(cam);
    memset(&h, 0, sizeof h);
    *back = 0;
    cs_caps_t *caps = malloc(sizeof *caps);
    cs_set_t *now = malloc(sizeof *now), *w = malloc(sizeof *w);
    int rc = hopen(&c, cam, quit, err, sizeof err);
    if (rc == 0) rc = raw_read(&c, &h, ch, docs_of(parts), 1, err, sizeof err);
    if (rc != 0 || !caps || !now || !w) {
        cs_refuse(refused, max, n_refused, "%s", rc ? err : "out of memory");
        p.bad = p.sent = 1;
        goto done;
    }
    cs_caps_none(caps);
    cs_set_none(now);
    cs_hik_parse(&h, caps, now);
    *w = *now;
    cs_merge(base, want, w);
    unsigned changed = cs_hik_apply(&h, caps, now, w, &sections, &first);
    for (int i = 0; i < CS_HK_N && !*quit; ++i) {
        if (!(changed & 1u << i)) continue;
        path_of(i, ch, path, sizeof path);
        if (i == CS_HK_IMAGE) put_image(&c, &p, &h, ch, sections, first);
        else put(&c, &p, path, h.d[i].s, DOC[i].words, i == CS_HK_MAIN || i == CS_HK_SUB, 0);
    }
    /* Read back at once; one that says otherwise may still be putting it
     * in, and is asked once more. */
    for (int k = 0; k < 2 && !*quit; ++k) {
        if (raw_read(&c, &h, ch, changed ? changed : docs_of(parts), 0, err, sizeof err) != 0) break;
        cs_caps_none(caps_out);
        cs_set_none(got);
        cs_hik_parse(&h, caps_out, got);
        *back = parts & cs_parts_offered(caps_out);
        if (p.bad || !cs_diff(caps_out, parts, base, want, got, NULL, 0)) break;
        for (int i = 0; !k && i < 5 && !*quit; ++i) usleep(100 * 1000);
    }
    /* A recorder is not restarted for one of its cameras. */
    if (p.restart && !*quit) {
        if (!hik_is_recorder(&c) && hik_put_xml(&c, "/ISAPI/System/reboot", NULL, WRITE_MS, NULL, err, sizeof err) == HIK_OK)
            *back |= CS_RESTARTS;
        else cs_refuse(refused, max, n_refused, "encoding: in force once the camera restarts");
    }
done:
    free(caps);
    free(now);
    free(w);
    cs_hik_free(&h);
    hik_conn_wipe(&c);
    return p.sent && p.bad == p.sent ? -1 : p.bad;
}

const cs_ops_t cs_hik_ops = { "isapi", hfits, hread, NULL, CS_PARTS, hsave };
