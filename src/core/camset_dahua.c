/* SPDX-License-Identifier: GPL-3.0-or-later */
/* camset_dahua.c — a Dahua camera's own settings (camset.h) over its
 * private protocol: the configuration tables its web page sets
 * (configManager.getConfig / setConfig, dahua_ctl.h), with what it can do
 * asked of it (devVideoInput.getCapsEx, encode.getConfigCaps).
 *
 * A table is a list with an entry per channel; the picture's have one per
 * profile in it (day, night, normal: VideoInMode says which is in force).
 * Only the profile in force is shown and written.
 *
 * The names and values are as cameras of three firmware lines (2.840 of
 * 2024, 3.120 of 2025 and 2026) answered them, and as Dahua's HTTP API
 * document names them.
 *
 * Not set here: the exposure's mode and times (numbers whose meaning no camera
 * said); privacy masks
 * where the camera has the PrivacyMasking service, whose masks were not
 * seen to cover anything: a mask that is only believed to cover is worse
 * than none. */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "camset.h"
#include "cJSON.h"
#include "dahua_ctl.h"

#define COORD 8191                      /* the tables' 0..8191 across the picture */
#define SET_SECS 10                     /* a new encoding takes longer than a question */

static const char *const TABLE[CS_DH_N] = {
    [CS_DH_COLOR] = "VideoColor", [CS_DH_SHARP] = "VideoInSharpness", [CS_DH_CONTROL] = "VideoImageControl",
    [CS_DH_DAYNIGHT] = "VideoInDayNight", [CS_DH_EXPOSURE] = "VideoInExposure", [CS_DH_BACKLIGHT] = "VideoInBacklight",
    [CS_DH_WB] = "VideoInWhiteBalance", [CS_DH_DENOISE] = "VideoInDenoise", [CS_DH_SCHEME] = "LightingScheme",
    [CS_DH_LIGHT] = "Lighting_V2", [CS_DH_ENCODE] = "Encode", [CS_DH_SMART] = "SmartEncode", [CS_DH_WIDGET] = "VideoWidget", [CS_DH_TITLE] = "ChannelTitle",
    [CS_DH_ROI] = "VideoEncodeROI", [CS_DH_MODE] = "VideoInMode", [CS_DH_STANDARD] = "VideoStandard",
};

/* ---- JSON ---- */

static cJSON *item(const cJSON *o, const char *k) { return cJSON_GetObjectItemCaseSensitive(o, k); }
static const char *str(const cJSON *o, const char *k)
{
    const cJSON *v = item(o, k);
    return cJSON_IsString(v) ? v->valuestring : "";
}
static int num(const cJSON *o, const char *k, int none)
{
    const cJSON *v = item(o, k);
    return cJSON_IsNumber(v) ? v->valueint : none;
}
static int truth(const cJSON *o, const char *k)
{
    const cJSON *v = item(o, k);
    return cJSON_IsBool(v) ? cJSON_IsTrue(v) : cJSON_IsNumber(v) ? v->valueint != 0 : 0;
}
/* The words of list `k`: 1 when `s` is one. */
static int lists(const cJSON *o, const char *k, const char *s)
{
    const cJSON *e;
    cJSON_ArrayForEach(e, item(o, k))
        if (cJSON_IsString(e) && !strcmp(e->valuestring, s)) return 1;
    return 0;
}
static void put(cJSON *o, const char *k, cJSON *v)
{
    if (!v) return;
    if (item(o, k)) cJSON_ReplaceItemInObjectCaseSensitive(o, k, v);
    else cJSON_AddItemToObject(o, k, v);
}
static void put_num(cJSON *o, const char *k, int v) { put(o, k, cJSON_CreateNumber(v)); }
static void put_str(cJSON *o, const char *k, const char *v) { put(o, k, cJSON_CreateString(v)); }
static void put_bool(cJSON *o, const char *k, int v) { put(o, k, cJSON_CreateBool(v)); }

/* Channel `ch`'s entry of a table (one that is no list is the only one's). */
static cJSON *of_ch(const cJSON *t, int ch)
{
    return cJSON_IsArray(t) ? cJSON_GetArrayItem(t, ch) : cJSON_IsObject(t) && ch == 0 ? (cJSON *)t : NULL;
}

/* ---- the profile in force ---- */

/* `tm` in "HH:MM:SS-HH:MM:SS Name": the name, NULL. */
static const char *section_name(const cJSON *e, const struct tm *tm)
{
    int a[3], b[3], at = 0;
    if (!cJSON_IsString(e) ||
        sscanf(e->valuestring, "%d:%d:%d-%d:%d:%d %n", &a[0], &a[1], &a[2], &b[0], &b[1], &b[2], &at) != 6 || !at)
        return NULL;
    int now = tm->tm_hour * 3600 + tm->tm_min * 60 + tm->tm_sec;
    if (now < a[0] * 3600 + a[1] * 60 + a[2] || now > b[0] * 3600 + b[1] * 60 + b[2]) return NULL;
    return e->valuestring[at] ? e->valuestring + at : NULL;
}

/* The profile VideoInMode has in force at `tm`: by its number (Mode 0), or
 * by the clock, a list of times a month, each with its profile's name. */
static const char *profile_name(const cJSON *mode, const struct tm *tm)
{
    static const char *const by_no[] = { "Day", "Night", "Normal" };
    if (num(mode, "Mode", 0) == 3) {
        const char *n;
        const cJSON *e, *v2 = item(mode, "TimeSectionV2");
        cJSON_ArrayForEach(e, cJSON_GetArrayItem(v2, tm->tm_mon))
            if ((n = section_name(e, tm)) != NULL) return n;
        cJSON_ArrayForEach(e, item(mode, "TimeSectionEX"))
            if ((n = section_name(e, tm)) != NULL) return n;
    }
    const cJSON *c = cJSON_GetArrayItem(item(mode, "Config"), 0);
    if (cJSON_IsNumber(c) && c->valueint >= 0 && c->valueint < 3) return by_no[c->valueint];
    return str(mode, "ConfigEx")[0] ? str(mode, "ConfigEx") : by_no[0];
}

/* Table `i`'s entry of the channel's profile in force; newer cameras name
 * them, the others have them in order. */
static cJSON *of_profile(const cs_dahua_t *d, int i, int ch, const struct tm *tm)
{
    cJSON *l = of_ch(d->t[i], ch);
    if (!cJSON_IsArray(l)) return cJSON_IsObject(l) ? l : NULL;
    const char *n = profile_name(of_ch(d->t[CS_DH_MODE], ch), tm);
    cJSON *e;
    cJSON_ArrayForEach(e, l)
        if (!strcmp(str(e, "Name"), n)) return e;
    return cJSON_GetArrayItem(l, !strcmp(n, "Night") ? 1 : !strcmp(n, "Normal") ? 2 : 0);
}

/* The first white light of the profile: what sets how bright it is, and
 * its present value; NULL when nothing does (it is off). */
static cJSON *white_level(const cs_dahua_t *d, int ch, const struct tm *tm, const char **key)
{
    cJSON *l = of_ch(d->t[CS_DH_LIGHT], ch), *e;
    const char *n = profile_name(of_ch(d->t[CS_DH_MODE], ch), tm);
    l = cJSON_GetArrayItem(l, !strcmp(n, "Night") ? 1 : !strcmp(n, "Normal") ? 2 : 0);
    if (!cJSON_IsArray(l)) return NULL;
    cJSON_ArrayForEach(e, l) {
        if (strcmp(str(e, "LightType"), "WhiteLight")) continue;
        if (!strcmp(str(e, "Mode"), "Auto") && cJSON_IsNumber(item(e, "PercentOfMaxBrightness"))) {
            *key = "PercentOfMaxBrightness";
            return e;
        }
        if (!strcmp(str(e, "Mode"), "Manual")) {
            static const char *const group[] = { "NearLight", "MiddleLight", "FarLight" };
            *key = "Light";
            for (int i = 0; i < 3; ++i) {
                cJSON *b = cJSON_GetArrayItem(item(e, group[i]), 0);
                if (cJSON_IsNumber(item(b, "Light"))) return b;
            }
        }
        return NULL;
    }
    return NULL;
}

/* ---- choices: the camera's words by CS_* ---- */

static const char *const DN[CS_DN_N] = { [CS_DN_AUTO] = "Brightness", [CS_DN_DAY] = "Color", [CS_DN_NIGHT] = "BlackWhite" };
static const char *const LIGHTS[] = { "InfraredMode", "WhiteMode", "AIMode" };
static const char *const BACKLIGHT[] = { "Off", "Backlight", "SSA", "GlareInhibition", "WideDynamic" };
static const char *const WB[] = { "Auto", NULL, "Outdoor", "Natural", "StreetLamp" };
static const char *const STYLE[] = { "Standard", NULL, NULL, "Gentle", "Flamboyant" };
static const char *const MAINS[] = { "Outdoor", "50Hz", "60Hz" };     /* a number in the table */
static const char *const PROF[CS_PROF_N] = { "Baseline", "Main", "High" };
#define N(a) ((int)(sizeof a / sizeof a[0]))

static int word_of(const char *const *w, int n, const char *s)
{
    for (int i = 0; i < n; ++i)
        if (w[i] && !strcmp(w[i], s)) return i;
    return -1;
}
/* The bits of the words the camera lists. */
static unsigned offered(const cJSON *caps, const char *key, const char *const *w, int n)
{
    unsigned m = 0;
    for (int i = 0; i < n; ++i)
        if (w[i] && lists(caps, key, w[i])) m |= 1u << i;
    return m;
}

static void x_num(cs_caps_t *c, cs_set_t *s, int id, const cJSON *o, const char *k)
{
    int v = num(o, k, -1);
    if (v < 0 || v > 100) return;
    c->x.r[id] = (cs_range_t){ 0, 100 };
    s->x.v[id] = v;
}
static void x_choice(cs_caps_t *c, cs_set_t *s, int id, unsigned bits, int v)
{
    if (!(bits & (bits - 1))) return;           /* one is no choice */
    c->x.r[id] = (cs_range_t){ 0, cs_x_def(id)->n_opts - 1 };
    c->x.opts[id] = bits;
    s->x.v[id] = v;
}
static void pic_num(cs_range_t *r, int *v, const cJSON *o, const char *k)
{
    int n = num(o, k, -1);
    if (n < 0 || n > 100) return;
    *r = (cs_range_t){ 0, 100 };
    *v = n;
}

/* ---- encoding ---- */

typedef struct {
    const char *name;
    int w, h, h_ntsc;
} size_name_t;
static const size_name_t SIZES[] = {
    { "3M", 2048, 1536, 0 }, { "1080P", 1920, 1080, 0 }, { "UXGA", 1600, 1200, 0 }, { "SXGA", 1280, 1024, 0 },
    { "1_3M", 1280, 960, 0 }, { "720P", 1280, 720, 0 }, { "XVGA", 1024, 768, 0 }, { "SVGA", 800, 600, 0 },
    { "D1", 704, 576, 480 }, { "VGA", 640, 480, 0 }, { "CIF", 352, 288, 240 }, { "QCIF", 176, 144, 120 },
};

/* A ResolutionTypes word: its size and what to call it. */
static cs_res_t res_of(const char *word, int ntsc)
{
    cs_res_t r = { 0, 0, "" };
    int n = 0;
    if (sscanf(word, "%dx%d%n", &r.w, &r.h, &n) == 2 && !word[n] && r.w > 0 && r.h > 0) return r;
    r.w = r.h = 0;
    for (int i = 0; i < N(SIZES); ++i)
        if (!strcmp(word, SIZES[i].name)) {
            r.w = SIZES[i].w;
            r.h = ntsc && SIZES[i].h_ntsc ? SIZES[i].h_ntsc : SIZES[i].h;
        }
    snprintf(r.name, sizeof r.name, "%.15s", !strcmp(word, "1_3M") ? "1.3M" : word);
    return r;
}

static cJSON *stream_of(const cJSON *enc, int st) { return cJSON_GetArrayItem(item(enc, st ? "ExtraFormat" : "MainFormat"), 0); }
/* The smart codec's switch of stream `st`; NULL the camera has none. */
static cJSON *smart_of(cJSON *sm, int st)
{
    cJSON *v = st ? cJSON_GetArrayItem(item(sm, "Extra"), st - 1) : item(sm, "Enable");
    return cJSON_IsBool(v) ? v : NULL;
}
static int ntsc_of(const cs_dahua_t *d)
{
    const cJSON *t = d->t[CS_DH_STANDARD];
    return cJSON_IsString(t) && !strcmp(t->valuestring, "NTSC");
}
/* The channel's of encode.getConfigCaps' answer. */
static const cJSON *enc_caps_of(const cJSON *caps, int ch) { return of_ch(item(caps, "caps"), ch); }

/* What the camera takes between, for stream `f` as it is set now. */
static void enc_ranges(const cJSON *f, const cJSON *vc, cs_stream_caps_t *c)
{
    const cJSON *v = item(f, "Video"), *b = item(vc, "BitRateOptions"), *g = item(vc, "GOPCapsEnum"), *e;
    int fps = num(v, "FPS", 25), top = num(vc, "FPSMax", 0), gop = num(v, "GOP", 0);
    if (top > 0) c->fps = (cs_range_t){ 1, top > fps ? top : fps };
    const cJSON *lo = cJSON_GetArrayItem(b, 0), *hi = cJSON_GetArrayItem(b, 1);
    if (cJSON_IsNumber(lo) && cJSON_IsNumber(hi) && lo->valueint > 0 && hi->valueint >= lo->valueint)
        c->bitrate = (cs_range_t){ lo->valueint, hi->valueint };
    if (gop > 0) {
        /* A keyframe at least each second and at most 150 pictures apart,
         * as its own page has it, or the bounds it says. */
        cs_range_t r = { fps, 150 };
        if (cJSON_GetArraySize(g) > 0) {
            r = (cs_range_t){ 1 << 20, 0 };
            cJSON_ArrayForEach(e, g) {
                if (!cJSON_IsNumber(e) || e->valueint < 1) continue;
                if (e->valueint < r.min) r.min = e->valueint;
                if (e->valueint > r.max) r.max = e->valueint;
            }
        }
        if (gop < r.min) r.min = gop;
        if (gop > r.max) r.max = gop;
        c->gop = r;
    }
}

static void parse_stream(const cJSON *f, const cJSON *fc, int st, int ntsc, cs_stream_caps_t *c, cs_stream_t *s)
{
    const cJSON *v = item(f, "Video"), *vc = item(fc, "Video"), *e;
    if (!cJSON_IsObject(v) || !cJSON_IsObject(vc)) return;
    c->present = 1;
    c->enable = st ? CS_EN_SET : CS_EN_FIXED;
    s->on = truth(f, "VideoEnable");
    c->audio = item(f, "AudioEnable") != NULL;
    s->audio = truth(f, "AudioEnable");
    if (lists(vc, "CompressionTypes", "H.264")) c->codecs |= 1u << CS_CODEC_H264;
    if (lists(vc, "CompressionTypes", "H.265")) c->codecs |= 1u << CS_CODEC_H265;
    const char *k = str(v, "Compression");
    s->codec = !strcmp(k, "H.264") ? CS_CODEC_H264 : !strcmp(k, "H.265") ? CS_CODEC_H265 : -1;
    cJSON_ArrayForEach(e, item(vc, "ResolutionTypes")) {
        if (!cJSON_IsString(e) || c->n_res >= CS_RES_MAX) continue;
        cs_res_t r = res_of(e->valuestring, ntsc);
        if (r.w) c->res[c->n_res++] = r;
    }
    s->res.w = num(v, "Width", 0);
    s->res.h = num(v, "Height", 0);
    int at = cs_res_find(c, &s->res);
    if (at >= 0) s->res = c->res[at];
    s->fps = num(v, "FPS", 0);
    s->bitrate = num(v, "BitRate", 0);
    s->gop = num(v, "GOP", 0);
    enc_ranges(f, vc, c);
    int top = num(v, "QualityRange", 0);
    if (num(v, "Quality", 0) > 0 && top > 1 && top <= 10) {
        c->quality = (cs_range_t){ 1, top };
        s->quality = num(v, "Quality", 0);
    }
    const cJSON *rcs = item(vc, "BitRateControl");
    if (!rcs || lists(vc, "BitRateControl", "CBR")) c->rcs |= 1u << CS_RC_CBR;
    if (!rcs || lists(vc, "BitRateControl", "VBR")) c->rcs |= 1u << CS_RC_VBR;
    s->rc = !strcmp(str(v, "BitRateControl"), "VBR") ? CS_RC_VBR : !strcmp(str(v, "BitRateControl"), "CBR") ? CS_RC_CBR : -1;
    c->profiles[CS_CODEC_H264] = offered(vc, "H264Profile", PROF, CS_PROF_N);
    s->profile = word_of(PROF, CS_PROF_N, str(v, "Profile"));
}

/* ---- areas ---- */

static int to_ours(int v) { return (v * CS_COORD + COORD / 2) / COORD; }
static int to_its(int v) { return (v * COORD + CS_COORD / 2) / CS_COORD; }

/* [left, top, right, bottom] in 0..8191: 1 an area. */
static int area_of(const cJSON *r, cs_area_t *a)
{
    int v[4];
    for (int i = 0; i < 4; ++i) {
        const cJSON *e = cJSON_GetArrayItem(r, i);
        if (!cJSON_IsNumber(e) || e->valueint < 0 || e->valueint > COORD + 1) return 0;
        v[i] = e->valueint > COORD ? COORD : e->valueint;
    }
    if (v[2] <= v[0] || v[3] <= v[1]) return 0;
    a->x = to_ours(v[0]);
    a->y = to_ours(v[1]);
    a->w = to_ours(v[2]) - a->x;
    a->h = to_ours(v[3]) - a->y;
    a->level = 0;
    return 1;
}
static cJSON *area_json(const cs_area_t *a)
{
    int v[4] = { to_its(a->x), to_its(a->y), to_its(a->x + a->w), to_its(a->y + a->h) };
    return cJSON_CreateIntArray(v, 4);
}
static int areas_same(const cs_areas_t *a, const cs_areas_t *b)
{
    if (a->n != b->n) return 0;
    for (int i = 0; i < a->n; ++i)
        if (a->a[i].x != b->a[i].x || a->a[i].y != b->a[i].y || a->a[i].w != b->a[i].w || a->a[i].h != b->a[i].h) return 0;
    return 1;
}

/* ---- the name, the time and the texts on the picture ---- */

/* Each is drawn in a box: the corners' edges as the cameras have them, a
 * text's size (the name and the time keep their own). */
enum { X_LEFT = 148, X_END = 7929, Y_TOP = 352, Y_LOW = 7511, BOX_W = 2610, BOX_H = 417, NEAR = 400 };
/* The texts: CustomTitle's a camera forgets at once (2.840). */
#define TEXTS    "UserDefinedTitle"
#define TEXT_LEN 45                     /* the cameras' MaxSizeOfCustomOSDTitle */
#define CORNERS  (1u << CS_POS_UL | 1u << CS_POS_UR | 1u << CS_POS_LL | 1u << CS_POS_LR)

static int box_of(const cJSON *o, int r[4])
{
    for (int i = 0; i < 4; ++i) {
        const cJSON *e = cJSON_GetArrayItem(item(o, "Rect"), i);
        if (!cJSON_IsNumber(e)) return 0;
        r[i] = e->valueint;
    }
    return 1;
}
static int drawn(const cJSON *o) { return truth(o, "EncodeBlend"); }

/* The corner a box is in, up to two others between it and the edge. */
static int corner_of(const int r[4])
{
    int right = r[2] >= X_END - NEAR / 2, left = abs(r[0] - X_LEFT) <= NEAR;
    int top = r[1] <= Y_TOP + 2 * BOX_H + NEAR, low = r[1] >= Y_LOW - 2 * BOX_H - NEAR;
    if (!(left || right) || !(top || low)) return CS_POS_CUSTOM;
    return top ? (left ? CS_POS_UL : CS_POS_UR) : left ? CS_POS_LL : CS_POS_LR;
}

static void osd_item(const cJSON *o, cs_osd_item_t *v)
{
    int r[4];
    if (!box_of(o, r)) return;
    v->on = drawn(o);
    v->pos = corner_of(r);
    v->x = to_ours(r[0]);
    v->y = to_ours(r[1]);
}

/* `o` into a corner, clear of what else is drawn there. */
static void to_corner(cJSON *widget, cJSON *o, int pos)
{
    cJSON *all[2 + 8], *e;
    int n = 0, own[4], bw = BOX_W;
    if ((o == item(widget, "ChannelTitle") || o == item(widget, "TimeTitle")) && box_of(o, own) &&
        own[2] - own[0] >= NEAR && own[2] - own[0] <= X_END - X_LEFT)
        bw = own[2] - own[0];
    all[n++] = item(widget, "ChannelTitle");
    all[n++] = item(widget, "TimeTitle");
    cJSON_ArrayForEach(e, item(widget, TEXTS))
        if (n < N(all)) all[n++] = e;
    int low = pos == CS_POS_LL || pos == CS_POS_LR, x = pos == CS_POS_UR || pos == CS_POS_LR ? X_END - bw : X_LEFT;
    int y = low ? Y_LOW : Y_TOP;
    for (int k = 0, moved = 1; moved && k < n; ++k) {
        moved = 0;
        for (int i = 0; i < n; ++i) {
            int r[4];
            if (all[i] == o || !drawn(all[i]) || !box_of(all[i], r)) continue;
            if (r[0] < x + bw && r[2] > x && r[1] < y + BOX_H && r[3] > y) {
                y = low ? r[1] - BOX_H - 1 : r[3] + 1;
                moved = 1;
            }
        }
    }
    if (y < 0 || y + BOX_H > COORD) y = low ? Y_LOW : Y_TOP;
    int r[4] = { x, y, x + bw, y + BOX_H };
    put(o, "Rect", cJSON_CreateIntArray(r, 4));
}

/* The texts' entries, those with something in them first. Their number. */
static int text_items(const cJSON *widget, cJSON *out[CS_TEXTS_MAX], int *used)
{
    int n = 0, r[4];
    cJSON *e;
    for (int k = 0; k < 2; ++k) {
        cJSON_ArrayForEach(e, item(widget, TEXTS))
            if (n < CS_TEXTS_MAX && box_of(e, r) && (drawn(e) && str(e, "Text")[0]) == !k) out[n++] = e;
        if (!k) *used = n;
    }
    return n;
}

static void parse_osd(const cs_dahua_t *d, int ch, cs_caps_t *c, cs_set_t *s)
{
    const cJSON *w = of_ch(d->t[CS_DH_WIDGET], ch), *t = of_ch(d->t[CS_DH_TITLE], ch);
    int r[4], used = 0;
    if (cJSON_IsString(item(t, "Name"))) {
        c->osd.name_len = CS_NAME_MAX - 1;
        snprintf(s->osd.name, sizeof s->osd.name, "%s", str(t, "Name"));
    }
    if (!box_of(item(w, "ChannelTitle"), r) || !box_of(item(w, "TimeTitle"), r)) return;
    c->osd.name_switch = c->osd.time_switch = 1;
    c->osd.positions = CORNERS;
    osd_item(item(w, "ChannelTitle"), &s->osd.title);
    osd_item(item(w, "TimeTitle"), &s->osd.time);
    cJSON *e[CS_TEXTS_MAX];
    c->texts.max = text_items(w, e, &used);
    c->texts.len = TEXT_LEN;
    c->texts.positions = CORNERS;
    for (int i = 0; i < used; ++i) {
        cs_osd_item_t v = { 0, 0, 0, 0 };
        osd_item(e[i], &v);
        snprintf(s->texts.t[i].s, sizeof s->texts.t[i].s, "%s", str(e[i], "Text"));
        s->texts.t[i].pos = v.pos;
    }
}

/* One of the two: 1 changed. */
static int put_item(cJSON *widget, const char *key, const cs_osd_item_t *a, const cs_osd_item_t *b)
{
    cJSON *o = item(widget, key);
    if (!o || (a->on == b->on && a->pos == b->pos)) return 0;
    put_bool(o, "EncodeBlend", b->on);
    put_bool(o, "PreviewBlend", b->on);
    if (b->pos != a->pos && b->pos != CS_POS_CUSTOM) to_corner(widget, o, b->pos);
    return 1;
}

static unsigned apply_osd(cs_dahua_t *d, int ch, const cs_caps_t *c, const cs_set_t *cur, const cs_set_t *w)
{
    cJSON *g = of_ch(d->t[CS_DH_WIDGET], ch), *t = of_ch(d->t[CS_DH_TITLE], ch), *e[CS_TEXTS_MAX];
    unsigned did = 0;
    int used = 0;
    if (c->osd.name_len && strcmp(cur->osd.name, w->osd.name)) {
        put_str(t, "Name", w->osd.name);
        did |= 1u << CS_DH_TITLE;
    }
    if (!c->osd.positions) return did;
    if (put_item(g, "ChannelTitle", &cur->osd.title, &w->osd.title)) did |= 1u << CS_DH_WIDGET;
    if (put_item(g, "TimeTitle", &cur->osd.time, &w->osd.time)) did |= 1u << CS_DH_WIDGET;
    int n = text_items(g, e, &used);
    for (int i = 0; i < n; ++i) {
        const char *a = cur->texts.t[i].s, *b = w->texts.t[i].s;
        int from = cur->texts.t[i].pos, to = w->texts.t[i].pos;
        if (!strcmp(a, b) && (!b[0] || from == to)) continue;
        put_str(e[i], "Text", b);
        put_bool(e[i], "EncodeBlend", b[0] != 0);
        put_bool(e[i], "PreviewBlend", b[0] != 0);
        if (b[0] && to != CS_POS_CUSTOM && (!a[0] || from != to)) to_corner(g, e[i], to);
        did |= 1u << CS_DH_WIDGET;
    }
    return did;
}

/* ---- the whole ---- */

void cs_dahua_parse(const cs_dahua_t *d, int ch, const struct tm *tm, cs_caps_t *c, cs_set_t *s)
{
    const cJSON *o, *k;
    /* picture */
    o = of_profile(d, CS_DH_COLOR, ch, tm);
    pic_num(&c->image.brightness, &s->image.brightness, o, "Brightness");
    pic_num(&c->image.contrast, &s->image.contrast, o, "Contrast");
    pic_num(&c->image.saturation, &s->image.saturation, o, "Saturation");
    x_choice(c, s, CS_X_STYLE, offered(item(item(d->caps, "VideoInColor"), "Style"), "SupportList", STYLE, N(STYLE)),
             word_of(STYLE, N(STYLE), str(o, "Style")));
    pic_num(&c->image.sharpness, &s->image.sharpness, of_profile(d, CS_DH_SHARP, ch, tm), "Sharpness");
    o = of_ch(d->t[CS_DH_CONTROL], ch);
    k = item(d->caps, "VideoImageControl");
    if ((c->image.mirror = o && truth(k, "Mirror"))) s->image.mirror = truth(o, "Mirror");
    if ((c->image.flip = o && truth(k, "Flip"))) s->image.flip = truth(o, "Flip");
    if (o && truth(k, "Rotate90")) {
        static const int turn[] = { 0, 1, 3 };          /* off, corridor1, corridor2 */
        int r = num(o, "Rotate90", 0);
        x_choice(c, s, CS_X_CORRIDOR, 1u << 0 | 1u << 1 | 1u << 3, r >= 0 && r < 3 ? turn[r] : -1);
    }
    o = of_profile(d, CS_DH_DAYNIGHT, ch, tm);
    k = item(d->caps, "VideoInDayNight");
    unsigned dn = offered(k, "Modes", DN, CS_DN_N);
    if (o && (dn & (dn - 1))) {
        c->image.daynight = dn;
        s->image.daynight = word_of(DN, CS_DN_N, str(o, "Mode"));
    }
    const cJSON *lo = cJSON_GetArrayItem(item(k, "SensitivityRangeWithNum"), 0);
    const cJSON *hi = cJSON_GetArrayItem(item(k, "SensitivityRangeWithNum"), 1);
    if ((dn & 1u << CS_DN_AUTO) && cJSON_IsNumber(lo) && cJSON_IsNumber(hi) && num(o, "Sensitivity", -1) >= 0) {
        c->x.r[CS_X_DN_SENS] = (cs_range_t){ lo->valueint, hi->valueint };
        s->x.v[CS_X_DN_SENS] = num(o, "Sensitivity", 0);
    }
    /* light */
    o = of_profile(d, CS_DH_SCHEME, ch, tm);
    if (o)
        x_choice(c, s, CS_X_LIGHTS, offered(item(d->caps, "LightingMixSolution"), "LightingScheme", LIGHTS, N(LIGHTS)),
                 word_of(LIGHTS, N(LIGHTS), str(o, "LightingMode")));
    const char *key = "";
    o = white_level(d, ch, tm, &key);
    x_num(c, s, CS_X_WHITE_LEVEL, o, key);
    o = of_profile(d, CS_DH_BACKLIGHT, ch, tm);
    if (o) {
        unsigned b = offered(item(d->caps, "VideoInBacklight"), "Modes", BACKLIGHT, N(BACKLIGHT));
        x_choice(c, s, CS_X_BACKLIGHT, b, word_of(BACKLIGHT, N(BACKLIGHT), str(o, "Mode")));
        if (b & 1u << 3) x_num(c, s, CS_X_HIGHLIGHT, o, "GlareInhibition");
        if (b & 1u << 4) x_num(c, s, CS_X_WDR_LEVEL, o, "WideDynamicRange");
    }
    /* parameters */
    o = of_profile(d, CS_DH_EXPOSURE, ch, tm);
    x_num(c, s, CS_X_EXP_LEVEL, o, "Compensation");
    if (o) {
        int m = num(o, "AntiFlicker", -1);
        x_choice(c, s, CS_X_MAINS, offered(item(item(d->caps, "VideoInExposure"), "AntiFlicker"), "SupportList", MAINS, N(MAINS)),
                 m >= 0 && m < N(MAINS) ? m : -1);
    }
    o = of_profile(d, CS_DH_WB, ch, tm);
    if (o)
        x_choice(c, s, CS_X_WB, offered(item(d->caps, "VideoInWhiteBalance"), "Modes", WB, N(WB)),
                 word_of(WB, N(WB), str(o, "Mode")));
    o = of_profile(d, CS_DH_DENOISE, ch, tm);
    if (!strcmp(str(o, "3DType"), "Auto")) x_num(c, s, CS_X_NR, item(o, "3DAutoType"), "AutoLevel");
    else if (!strcmp(str(o, "3DType"), "Manual")) x_num(c, s, CS_X_NR, item(o, "3DManulType"), "SnfLevel");
    /* encoding */
    const cJSON *enc = of_ch(d->t[CS_DH_ENCODE], ch), *ec = enc_caps_of(d->enc, ch);
    for (int i = 0; i < CS_STREAMS; ++i) {
        cs_stream_caps_t *sc = &c->stream[i];
        parse_stream(stream_of(enc, i), stream_of(ec, i), i, ntsc_of(d), sc, &s->stream[i]);
        const cJSON *sm = smart_of(of_ch(d->t[CS_DH_SMART], ch), i);
        if (!sc->present || !sm) continue;
        if (sc->codecs & 1u << CS_CODEC_H264) sc->codecs |= 1u << CS_CODEC_H264P;
        if (sc->codecs & 1u << CS_CODEC_H265) sc->codecs |= 1u << CS_CODEC_H265P;
        sc->profiles[CS_CODEC_H264P] = sc->profiles[CS_CODEC_H264];
        if (cJSON_IsTrue(sm) && s->stream[i].codec >= 0) s->stream[i].codec = cs_codec_with(s->stream[i].codec, 1);
    }
    parse_osd(d, ch, c, s);
    /* areas */
    const cJSON *e;
    if (d->covers > 0) {
        const cJSON *l = item(of_ch(d->t[CS_DH_WIDGET], ch), "Covers");
        int max = cJSON_GetArraySize(l) < d->covers ? cJSON_GetArraySize(l) : d->covers;
        c->masks.max = max < CS_AREAS ? max : CS_AREAS;
        s->masks.n = 0;
        cJSON_ArrayForEach(e, l)
            if ((truth(e, "EncodeBlend") || truth(e, "PreviewBlend")) && s->masks.n < c->masks.max &&
                area_of(item(e, "Rect"), &s->masks.a[s->masks.n]))
                ++s->masks.n;
    }
    o = of_ch(d->t[CS_DH_ROI], ch);
    int most = num(item(stream_of(ec, 0), "Video"), "MaxROICount", 0);
    if (cJSON_IsObject(o) && most > 0) {
        c->roi.max = most < CS_AREAS ? most : CS_AREAS;
        s->roi.n = 0;
        if (truth(o, "Main"))
            cJSON_ArrayForEach(e, item(o, "Regions"))
                if (s->roi.n < c->roi.max && area_of(e, &s->roi.a[s->roi.n])) ++s->roi.n;
    }
}

/* A resolution as this camera writes it: by its word, or as "704x576"
 * where its other streams have that for one with a word. */
static void put_res(cJSON *enc, const cJSON *ec, int st, const cs_res_t *r, int ntsc)
{
    cJSON *v = item(stream_of(enc, st), "Video");
    int by_size = 0;
    for (int i = 0; i < CS_STREAMS; ++i) {
        const cJSON *o = item(stream_of(enc, i), "Video");
        cs_res_t now = { num(o, "Width", 0), num(o, "Height", 0), "" };
        char t[32];
        snprintf(t, sizeof t, "%dx%d", now.w, now.h);
        if (!strcmp(str(o, "CustomResolutionName"), t) &&
            !lists(item(stream_of(ec, i), "Video"), "ResolutionTypes", t))
            by_size = 1;
    }
    char name[32];
    snprintf(name, sizeof name, "%dx%d", r->w, r->h);
    const cJSON *e;
    if (!by_size)
        cJSON_ArrayForEach(e, item(item(stream_of(ec, st), "Video"), "ResolutionTypes")) {
            if (!cJSON_IsString(e)) continue;
            cs_res_t q = res_of(e->valuestring, ntsc);
            if (q.w == r->w && q.h == r->h) snprintf(name, sizeof name, "%.31s", e->valuestring);
        }
    put_num(v, "Width", r->w);
    put_num(v, "Height", r->h);
    if (item(v, "CustomResolutionName")) put_str(v, "CustomResolutionName", name);
}

unsigned cs_dahua_apply(cs_dahua_t *d, int ch, const struct tm *tm, const cs_caps_t *c, const cs_set_t *cur,
                        const cs_set_t *w)
{
    unsigned did = 0;
    cJSON *o;
/* `v` of `o` where it is offered and another now. */
#define NUM(t, r, f, key) do { if (o && CS_OFFERED(r) && w->f != cur->f) { put_num(o, key, w->f); did |= 1u << (t); } } while (0)
#define XNUM(t, id, key) NUM(t, c->x.r[id], x.v[id], key)
#define XWORD(t, id, words, key) do { if (o && CS_OFFERED(c->x.r[id]) && w->x.v[id] != cur->x.v[id] && \
        w->x.v[id] >= 0 && w->x.v[id] < N(words) && words[w->x.v[id]]) { \
        put_str(o, key, words[w->x.v[id]]); did |= 1u << (t); } } while (0)
    o = of_profile(d, CS_DH_COLOR, ch, tm);
    NUM(CS_DH_COLOR, c->image.brightness, image.brightness, "Brightness");
    NUM(CS_DH_COLOR, c->image.contrast, image.contrast, "Contrast");
    NUM(CS_DH_COLOR, c->image.saturation, image.saturation, "Saturation");
    XWORD(CS_DH_COLOR, CS_X_STYLE, STYLE, "Style");
    o = of_profile(d, CS_DH_SHARP, ch, tm);
    NUM(CS_DH_SHARP, c->image.sharpness, image.sharpness, "Sharpness");
    o = of_ch(d->t[CS_DH_CONTROL], ch);
    if (o && c->image.mirror && w->image.mirror != cur->image.mirror) {
        put_bool(o, "Mirror", w->image.mirror);
        did |= 1u << CS_DH_CONTROL;
    }
    if (o && c->image.flip && w->image.flip != cur->image.flip) {
        put_bool(o, "Flip", w->image.flip);
        did |= 1u << CS_DH_CONTROL;
    }
    if (o && CS_OFFERED(c->x.r[CS_X_CORRIDOR]) && w->x.v[CS_X_CORRIDOR] != cur->x.v[CS_X_CORRIDOR]) {
        put_num(o, "Rotate90", w->x.v[CS_X_CORRIDOR] == 3 ? 2 : w->x.v[CS_X_CORRIDOR] == 1 ? 1 : 0);
        did |= 1u << CS_DH_CONTROL;
    }
    o = of_profile(d, CS_DH_DAYNIGHT, ch, tm);
    int dn = w->image.daynight;
    if (o && c->image.daynight && dn != cur->image.daynight && dn >= 0 && dn < CS_DN_N && DN[dn]) {
        put_str(o, "Mode", DN[dn]);
        did |= 1u << CS_DH_DAYNIGHT;
    }
    XNUM(CS_DH_DAYNIGHT, CS_X_DN_SENS, "Sensitivity");
    o = of_profile(d, CS_DH_SCHEME, ch, tm);
    XWORD(CS_DH_SCHEME, CS_X_LIGHTS, LIGHTS, "LightingMode");
    const char *key = "";
    o = white_level(d, ch, tm, &key);
    XNUM(CS_DH_LIGHT, CS_X_WHITE_LEVEL, key);
    o = of_profile(d, CS_DH_BACKLIGHT, ch, tm);
    XWORD(CS_DH_BACKLIGHT, CS_X_BACKLIGHT, BACKLIGHT, "Mode");
    XNUM(CS_DH_BACKLIGHT, CS_X_HIGHLIGHT, "GlareInhibition");
    XNUM(CS_DH_BACKLIGHT, CS_X_WDR_LEVEL, "WideDynamicRange");
    o = of_profile(d, CS_DH_EXPOSURE, ch, tm);
    XNUM(CS_DH_EXPOSURE, CS_X_EXP_LEVEL, "Compensation");
    XNUM(CS_DH_EXPOSURE, CS_X_MAINS, "AntiFlicker");
    o = of_profile(d, CS_DH_WB, ch, tm);
    XWORD(CS_DH_WB, CS_X_WB, WB, "Mode");
    o = of_profile(d, CS_DH_DENOISE, ch, tm);
    int man = !strcmp(str(o, "3DType"), "Manual");
    o = item(o, man ? "3DManulType" : "3DAutoType");
    XNUM(CS_DH_DENOISE, CS_X_NR, man ? "SnfLevel" : "AutoLevel");
    if (man) XNUM(CS_DH_DENOISE, CS_X_NR, "TnfLevel");

    cJSON *enc = of_ch(d->t[CS_DH_ENCODE], ch);
    for (int i = 0; i < CS_STREAMS; ++i) {
        const cs_stream_caps_t *sc = &c->stream[i];
        const cs_stream_t *a = &cur->stream[i], *b = &w->stream[i];
        cJSON *f = stream_of(enc, i);
        o = item(f, "Video");
        if (!sc->present || !o) continue;
        unsigned bit = 1u << CS_DH_ENCODE;
        if (sc->enable == CS_EN_SET && b->on != a->on) put_bool(f, "VideoEnable", b->on), did |= bit;
        if (sc->audio && b->audio != a->audio) put_bool(f, "AudioEnable", b->audio), did |= bit;
        int base = cs_codec_base(b->codec), smart = cs_codec_smart(b->codec) > 0;
        if (base != cs_codec_base(a->codec) && (base == CS_CODEC_H264 || base == CS_CODEC_H265))
            put_str(o, "Compression", base == CS_CODEC_H264 ? "H.264" : "H.265"), did |= bit;
        cJSON *sm = of_ch(d->t[CS_DH_SMART], ch), *sw = smart_of(sm, i);
        if (sw && smart != (cs_codec_smart(a->codec) > 0)) {
            if (i) cJSON_ReplaceItemInArray(item(sm, "Extra"), i - 1, cJSON_CreateBool(smart));
            else put_bool(sm, "Enable", smart);
            did |= 1u << CS_DH_SMART;
        }
        if (b->res.w > 0 && (b->res.w != a->res.w || b->res.h != a->res.h))
            put_res(enc, enc_caps_of(d->enc, ch), i, &b->res, ntsc_of(d)), did |= bit;
        NUM(CS_DH_ENCODE, sc->fps, stream[i].fps, "FPS");
        NUM(CS_DH_ENCODE, sc->bitrate, stream[i].bitrate, "BitRate");
        NUM(CS_DH_ENCODE, sc->gop, stream[i].gop, "GOP");
        NUM(CS_DH_ENCODE, sc->quality, stream[i].quality, "Quality");
        if (b->rc != a->rc && b->rc >= 0) put_str(o, "BitRateControl", b->rc == CS_RC_VBR ? "VBR" : "CBR"), did |= bit;
        if (b->profile != a->profile && b->profile >= 0 && b->profile < CS_PROF_N)
            put_str(o, "Profile", PROF[b->profile]), did |= bit;
    }

    did |= apply_osd(d, ch, c, cur, w);
    if (c->masks.max > 0 && !areas_same(&cur->masks, &w->masks)) {
        int i = 0;
        cJSON *e;
        cJSON_ArrayForEach(e, item(of_ch(d->t[CS_DH_WIDGET], ch), "Covers")) {
            int on = i < w->masks.n;
            put_bool(e, "EncodeBlend", on);
            put_bool(e, "PreviewBlend", on);
            if (on) put(e, "Rect", area_json(&w->masks.a[i]));
            ++i;
        }
        did |= 1u << CS_DH_WIDGET;
    }
    o = of_ch(d->t[CS_DH_ROI], ch);
    if (o && c->roi.max > 0 && !areas_same(&cur->roi, &w->roi)) {
        cJSON *l = cJSON_CreateArray();
        for (int i = 0; i < w->roi.n; ++i) cJSON_AddItemToArray(l, area_json(&w->roi.a[i]));
        put_bool(o, "Main", w->roi.n > 0);
        put(o, "Regions", l);
        did |= 1u << CS_DH_ROI;
    }
    return did;
#undef NUM
#undef XNUM
#undef XWORD
}

/* What a new resolution leaves of the rest: `caps` the camera's answer for
 * the table as it is to be. */
void cs_dahua_fit(cs_dahua_t *d, int ch, const cJSON *caps)
{
    cJSON *enc = of_ch(d->t[CS_DH_ENCODE], ch);
    for (int i = 0; i < CS_STREAMS; ++i) {
        cJSON *f = stream_of(enc, i), *v = item(f, "Video");
        const cJSON *vc = item(stream_of(enc_caps_of(caps, ch), i), "Video");
        if (!v || !vc) continue;
        int top = num(vc, "FPSMax", 0);
        if (top > 0 && num(v, "FPS", 0) > top) put_num(v, "FPS", top);
        cs_stream_caps_t c;
        memset(&c, 0, sizeof c);
        c.bitrate = (cs_range_t){ 1, 0 };
        enc_ranges(f, vc, &c);
        int b = num(v, "BitRate", 0);
        if (CS_OFFERED(c.bitrate) && b < c.bitrate.min) put_num(v, "BitRate", c.bitrate.min);
        if (CS_OFFERED(c.bitrate) && b > c.bitrate.max) put_num(v, "BitRate", c.bitrate.max);
    }
}

/* ---- the camera ---- */

static void raw_free(cs_dahua_t *d)
{
    for (int i = 0; i < CS_DH_N; ++i) cJSON_Delete(d->t[i]);
    cJSON_Delete(d->caps);
    cJSON_Delete(d->enc);
    memset(d, 0, sizeof *d);
}

/* encode.getConfigCaps for the Encode table there is: its params. */
static cJSON *enc_caps(dahua_ctl_t *c, const cJSON *table, char *err, size_t cap)
{
    char *t = cJSON_PrintUnformatted(table), *p = NULL;
    cJSON *got = NULL;
    size_t need = t ? strlen(t) + 64 : 0;
    if (t && (p = malloc(need)) != NULL) {
        snprintf(p, need, "{\"config\":%s,\"channel\":%d}", t, c->channel);
        cJSON *r = dahua_ctl_rpc(c, "encode.getConfigCaps", p, 0, 5, NULL, err, cap);
        got = cJSON_DetachItemFromObjectCaseSensitive(r, "params");
        cJSON_Delete(r);
    }
    free(p);
    free(t);
    return got;
}

/* Its picture's abilities, and how many covers it draws (0 where the
 * PrivacyMasking service has taken their place). */
static void video_caps(dahua_ctl_t *c, cs_dahua_t *d)
{
    char e[160], p[48];
    snprintf(p, sizeof p, "{\"channel\":%d}", c->channel);
    cJSON *r = dahua_ctl_rpc(c, "devVideoInput.factory.instance", p, 0, 5, NULL, e, sizeof e);
    const cJSON *id = item(r, "result");
    long obj = cJSON_IsNumber(id) ? (long)id->valuedouble : 0;
    cJSON_Delete(r);
    if (!obj) return;
    r = dahua_ctl_rpc(c, "devVideoInput.getCapsEx", "{\"type\":\"VideoInExposure\"}", obj, 5, NULL, e, sizeof e);
    d->caps = cJSON_DetachItemFromObjectCaseSensitive(item(r, "params"), "caps");
    cJSON_Delete(r);
    r = dahua_ctl_rpc(c, "devVideoInput.getCaps", NULL, obj, 5, NULL, e, sizeof e);
    int covers = num(item(item(r, "params"), "caps"), "CoverCount", 0);
    cJSON_Delete(r);
    cJSON_Delete(dahua_ctl_rpc(c, "devVideoInput.destroy", NULL, obj, 5, NULL, e, sizeof e));
    if (covers > 0) {
        int code = 0;
        r = dahua_ctl_rpc(c, "PrivacyMasking.listMethod", NULL, 0, 5, &code, e, sizeof e);
        d->covers = !r && code ? covers : 0;
        cJSON_Delete(r);
    }
}

/* The camera's own clock, which its profiles go by (it may be in another
 * time zone than the recorder); the recorder's when it does not say. */
static void clock_of(dahua_ctl_t *c, struct tm *tm)
{
    char e[160];
    time_t t = time(NULL);
    localtime_r(&t, tm);
    if (c->fd < 0) return;
    cJSON *r = dahua_ctl_rpc(c, "global.getCurrentTime", NULL, 0, 5, NULL, e, sizeof e);
    const char *s = str(item(r, "params"), "time");
    int y, mo, d, h, mi, sec;
    if (sscanf(s[0] ? s : str(r, "result"), "%d-%d-%d %d:%d:%d", &y, &mo, &d, &h, &mi, &sec) == 6 && mo >= 1 && mo <= 12 &&
        h >= 0 && h < 24 && mi >= 0 && mi < 60 && sec >= 0 && sec < 61) {
        tm->tm_mon = mo - 1;
        tm->tm_mday = d;
        tm->tm_hour = h;
        tm->tm_min = mi;
        tm->tm_sec = sec;
    }
    cJSON_Delete(r);
}

/* Log in and read everything. 0, 1 the camera has none of these tables, -1. */
static int raw_read(dahua_ctl_t *c, cs_dahua_t *d, const cs_camera_t *cam, struct tm *tm, const volatile int *quit,
                    char *err, size_t cap)
{
    memset(d, 0, sizeof *d);
    if (dahua_ctl_init(c, &cam->addr, quit, err, cap) < 0) return -1;
    if (dahua_ctl_login(c, NULL, NULL, err, cap) < 0) return -1;
    int n = 0;
    for (int i = 0; i < CS_DH_N; ++i) {
        d->t[i] = dahua_ctl_get_config(c, TABLE[i], err, cap);
        if (!d->t[i] && c->fd < 0) return -1;
        n += d->t[i] && i < CS_DH_MODE;
    }
    if (!n) return 1;
    clock_of(c, tm);
    video_caps(c, d);
    char e[160];
    if (d->t[CS_DH_ENCODE]) d->enc = enc_caps(c, d->t[CS_DH_ENCODE], e, sizeof e);
    return 0;
}

static int dfits(const cs_camera_t *cam) { return cam_is(&cam->addr, "dahua") ? 2 : 0; }

static int dread(const cs_camera_t *cam, const volatile int *quit, unsigned parts, cs_caps_t *caps, cs_set_t *set,
                 char *err, size_t cap)
{
    (void)parts;
    dahua_ctl_t c;
    cs_dahua_t d;
    memset(&c, 0, sizeof c);
    c.fd = -1;
    struct tm tm;
    int rc = raw_read(&c, &d, cam, &tm, quit, err, cap);
    if (rc == 0) cs_dahua_parse(&d, c.channel, &tm, caps, set);
    raw_free(&d);
    dahua_ctl_close(&c);
    return rc;
}

/* 1 it took it but only a restart puts it in force, 0, -1. */
int cs_dahua_set(dahua_ctl_t *c, const char *name, const cJSON *table, char *err, size_t cap)
{
    char *t = cJSON_PrintUnformatted(table), *p = NULL;
    size_t need = t ? strlen(t) + strlen(name) + 40 : 0;
    int rc = -1;
    if (t && (p = malloc(need)) != NULL) {
        snprintf(p, need, "{\"name\":\"%s\",\"table\":%s}", name, t);
        cJSON *r = dahua_ctl_rpc(c, "configManager.setConfig", p, 0, SET_SECS, NULL, err, cap);
        if (r) rc = lists(item(r, "params"), "options", "NeedReboot");
        cJSON_Delete(r);
    } else {
        snprintf(err, cap, "out of memory");
    }
    free(p);
    free(t);
    return rc;
}

int cs_dahua_smart_restarts(dahua_ctl_t *c)
{
    char e[160];
    cJSON *r = dahua_ctl_rpc(c, "magicBox.getProductDefinition", NULL, 0, 5, NULL, e, sizeof e);
    int yes = truth(item(item(r, "params"), "definition"), "SmartEncodeChangeNeedReboot");
    cJSON_Delete(r);
    return yes;
}

int cs_dahua_restart(dahua_ctl_t *c, char *err, size_t cap)
{
    int code = 0;
    cJSON *r = dahua_ctl_rpc(c, "magicBox.reboot", NULL, 0, 10, &code, err, cap);
    /* Gone before it answered: it is restarting. */
    int rc = r || (!code && c->fd < 0) ? 0 : -1;
    cJSON_Delete(r);
    return rc;
}

static int dsave(const cs_camera_t *cam, const volatile int *quit, unsigned parts, const cs_set_t *base,
                 const cs_set_t *want, cs_caps_t *caps_out, cs_set_t *got, unsigned *back, char refused[][160], int max,
                 int *n_refused)
{
    dahua_ctl_t c;
    cs_dahua_t d;
    char err[160] = "";
    *back = 0;
    memset(&c, 0, sizeof c);
    c.fd = -1;
    int bad = 0, sent = 0, restart = 0;
    cs_caps_t *caps = malloc(sizeof *caps);
    cs_set_t *now = malloc(sizeof *now), *w = malloc(sizeof *w);
    struct tm tm;
    int rc = raw_read(&c, &d, cam, &tm, quit, err, sizeof err);
    if (rc != 0 || !caps || !now || !w) {
        cs_refuse(refused, max, n_refused, "dahua: %s", rc ? err : "out of memory");
        bad = sent = 1;
        goto done;
    }
    cs_caps_none(caps);
    cs_set_none(now);
    cs_dahua_parse(&d, c.channel, &tm, caps, now);
    *w = *now;
    cs_merge(base, want, w);
    unsigned changed = cs_dahua_apply(&d, c.channel, &tm, caps, now, w);
    if (changed & 1u << CS_DH_ENCODE) {
        cJSON *k = enc_caps(&c, d.t[CS_DH_ENCODE], err, sizeof err);
        if (k) cs_dahua_fit(&d, c.channel, k);
        cJSON_Delete(k);
    }
    for (int i = 0; i < CS_DH_N && c.fd >= 0; ++i) {
        if (!(changed & 1u << i)) continue;
        ++sent;
        int r = cs_dahua_set(&c, TABLE[i], d.t[i], err, sizeof err);
        if (r < 0) {
            ++bad;
            cs_refuse(refused, max, n_refused, "%s: %s", TABLE[i], err);
        } else if (i == CS_DH_SMART && (r > 0 || cs_dahua_smart_restarts(&c))) {
            restart = 1;                        /* last, once it is read back */
        } else if (r > 0) {
            cs_refuse(refused, max, n_refused, "%s: in force once the camera restarts", TABLE[i]);
        }
    }
    /* Read back at once; one that says otherwise may still be putting it
     * in, and is asked once more. */
    for (int k = 0; k < 2 && c.fd >= 0; ++k) {
        int ok = 1;
        for (int i = 0; ok && i < CS_DH_N; ++i) {
            if (!(changed & 1u << i)) continue;
            cJSON *t = dahua_ctl_get_config(&c, TABLE[i], err, sizeof err);
            if (!t) {
                ok = 0;
                break;
            }
            cJSON_Delete(d.t[i]);
            d.t[i] = t;
        }
        if (ok && (changed & 1u << CS_DH_ENCODE)) {
            cJSON *e = enc_caps(&c, d.t[CS_DH_ENCODE], err, sizeof err);
            if (e) {
                cJSON_Delete(d.enc);
                d.enc = e;
            }
        }
        if (!ok) break;
        cs_caps_none(caps_out);
        cs_set_none(got);
        cs_dahua_parse(&d, c.channel, &tm, caps_out, got);
        *back = parts & cs_parts_offered(caps_out);
        if (bad || !cs_diff(caps_out, parts, base, want, got, NULL, 0)) break;
        for (int i = 0; !k && i < 5 && !*quit; ++i) usleep(100 * 1000);
    }
    if (restart && !*quit) {
        if (c.fd >= 0 && cs_dahua_restart(&c, err, sizeof err) == 0) *back |= CS_RESTARTS;
        else cs_refuse(refused, max, n_refused, "%s: in force once the camera restarts", TABLE[CS_DH_SMART]);
    }
done:
    free(caps);
    free(now);
    free(w);
    raw_free(&d);
    dahua_ctl_close(&c);
    return sent && bad == sent ? -1 : bad;
}

const cs_ops_t cs_dahua_ops = { "dahua", dfits, dread, NULL,
                                CS_PART_IMAGE | CS_PART_ENC | CS_PART_LIGHT | CS_PART_PARAM | CS_PART_MASKS | CS_PART_ROI |
                                    CS_PART_OSD | CS_PART_TEXTS, dsave };
