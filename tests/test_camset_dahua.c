/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_camset_dahua.c — a Dahua camera's settings (camset_dahua.c), its
 * motion switch (detect_dahua.c) and what it says of itself
 * (cam_maint_dahua.c), from what three cameras answered
 * (tests/data/dahua_settings.json): read, written into the same tables,
 * only what changed and only in the profile in force. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cam_maint.h"
#include "camset.h"
#include "cJSON.h"
#include "detect.h"
#include "hal_capture.h"

static int g_fail, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

int hal_cap_start(int in, int ch, hal_cap_cb cb, void *user) { (void)in; (void)ch; (void)cb; (void)user; return -1; }
void hal_cap_stop(int in) { (void)in; }
int  hal_cap_sub_start(int in, hal_cap_cb cb, void *user) { (void)in; (void)cb; (void)user; return -1; }
void hal_cap_sub_stop(int in) { (void)in; }
int  hal_cap_force_idr(int in, int sub) { (void)in; (void)sub; return -1; }
void hal_cap_status(int in, hal_cap_status_t *st) { (void)in; *st = (hal_cap_status_t){ 0 }; }

static cJSON *g_doc;
static const char *const NAME[CS_DH_N] = {
    [CS_DH_COLOR] = "VideoColor", [CS_DH_SHARP] = "VideoInSharpness", [CS_DH_CONTROL] = "VideoImageControl",
    [CS_DH_DAYNIGHT] = "VideoInDayNight", [CS_DH_EXPOSURE] = "VideoInExposure", [CS_DH_BACKLIGHT] = "VideoInBacklight",
    [CS_DH_WB] = "VideoInWhiteBalance", [CS_DH_DENOISE] = "VideoInDenoise", [CS_DH_SCHEME] = "LightingScheme",
    [CS_DH_LIGHT] = "Lighting_V2", [CS_DH_ENCODE] = "Encode", [CS_DH_SMART] = "SmartEncode", [CS_DH_WIDGET] = "VideoWidget", [CS_DH_TITLE] = "ChannelTitle",
    [CS_DH_ROI] = "VideoEncodeROI", [CS_DH_MODE] = "VideoInMode", [CS_DH_STANDARD] = "VideoStandard",
};

static cJSON *get(const cJSON *o, const char *k) { return cJSON_GetObjectItemCaseSensitive(o, k); }
static cJSON *at(const cJSON *o, int i) { return cJSON_GetArrayItem(o, i); }

/* Camera `name` of the samples; freed with drop(). */
static cs_dahua_t load(const char *name)
{
    cs_dahua_t d;
    memset(&d, 0, sizeof d);
    const cJSON *c = get(g_doc, name);
    for (int i = 0; i < CS_DH_N; ++i) d.t[i] = cJSON_Duplicate(get(get(c, "tables"), NAME[i]), 1);
    d.caps = cJSON_Duplicate(get(c, "getCapsEx"), 1);
    d.enc = cJSON_Duplicate(get(c, "getConfigCaps"), 1);
    d.covers = cJSON_IsTrue(get(c, "PrivacyMasking")) ? 0 : get(c, "CoverCount")->valueint;
    return d;
}
static void drop(cs_dahua_t *d)
{
    for (int i = 0; i < CS_DH_N; ++i) cJSON_Delete(d->t[i]);
    cJSON_Delete(d->caps);
    cJSON_Delete(d->enc);
    memset(d, 0, sizeof *d);
}

static struct tm g_tm = { .tm_year = 126, .tm_mon = 11, .tm_mday = 27, .tm_hour = 14 };

static void parse(const cs_dahua_t *d, cs_caps_t *c, cs_set_t *s)
{
    cs_caps_none(c);
    cs_set_none(s);
    cs_dahua_parse(d, 0, &g_tm, c, s);
}

static void test_read(void)
{
    cs_caps_t c;
    cs_set_t s;
    cs_dahua_t d = load("2840_ir_white");
    parse(&d, &c, &s);
    CHECK(cs_parts_offered(&c) == CS_PARTS,
          "the parts: %x", cs_parts_offered(&c));
    CHECK(c.image.brightness.max == 100 && s.image.brightness == 50 && s.image.sharpness == 50 && !CS_OFFERED(c.image.hue),
          "the picture's numbers");
    CHECK(c.image.daynight == (1u << CS_DN_AUTO | 1u << CS_DN_DAY | 1u << CS_DN_NIGHT) && s.image.daynight == CS_DN_DAY,
          "day and night: %x %d", c.image.daynight, s.image.daynight);
    CHECK(c.image.mirror && c.image.flip && !s.image.mirror && !c.image.wdr, "mirror and flip");
    CHECK(c.x.opts[CS_X_LIGHTS] == 7 && s.x.v[CS_X_LIGHTS] == 0, "its lights: %x %d", c.x.opts[CS_X_LIGHTS], s.x.v[CS_X_LIGHTS]);
    CHECK(c.x.opts[CS_X_BACKLIGHT] == (1u | 2u | 8u | 16u) && s.x.v[CS_X_BACKLIGHT] == 0 && s.x.v[CS_X_WDR_LEVEL] == 50 &&
              s.x.v[CS_X_HIGHLIGHT] == 50, "backlight, no SSA: %x", c.x.opts[CS_X_BACKLIGHT]);
    CHECK(c.x.r[CS_X_DN_SENS].min == 0 && c.x.r[CS_X_DN_SENS].max == 4 && s.x.v[CS_X_DN_SENS] == 2, "the switch's sensitivity");
    CHECK(s.x.v[CS_X_WHITE_LEVEL] == 100 && s.x.v[CS_X_NR] == 50 && s.x.v[CS_X_MAINS] == 0 && s.x.v[CS_X_EXP_LEVEL] == 50 &&
              s.x.v[CS_X_WB] == 0 && s.x.v[CS_X_STYLE] == 0 && s.x.v[CS_X_CORRIDOR] == 0, "the rest");
    const cs_stream_caps_t *m = &c.stream[0], *b = &c.stream[1];
    CHECK(m->present && m->n_res == 8 && s.stream[0].res.w == 2880 && s.stream[0].res.h == 1620 && s.stream[0].codec == CS_CODEC_H265 &&
              m->fps.max == 20 && m->bitrate.min == 768 && m->bitrate.max == 6144 && s.stream[0].bitrate == 3072 &&
              m->quality.max == 6 && m->gop.min == 20 && m->gop.max == 150 && s.stream[0].rc == CS_RC_CBR,
          "main: %d sizes, %dx%d", m->n_res, s.stream[0].res.w, s.stream[0].res.h);
    CHECK(m->profiles[CS_CODEC_H264] == 3 && m->enable == CS_EN_FIXED && m->audio && s.stream[0].audio, "main: profiles, sound");
    CHECK(b->enable == CS_EN_SET && b->n_res == 3 && s.stream[1].res.w == 704 && s.stream[1].res.h == 576 &&
              !strcmp(s.stream[1].res.name, "D1") && !s.stream[1].audio && b->codecs == 0xfu,
          "sub: no MJPEG, D1 by its word");
    CHECK(c.osd.name_len == 63 && !strcmp(s.osd.name, "IPC") && s.osd.title.on && s.osd.title.pos == CS_POS_LL && s.osd.time.on &&
              s.osd.time.pos == CS_POS_UR && c.osd.positions == 15 && c.texts.max == 1 && !s.texts.t[0].s[0],
          "the name at the bottom left, the time at the top right: %d %d, texts %d", s.osd.title.pos, s.osd.time.pos, c.texts.max);
    CHECK(c.masks.max == 3 && s.masks.n == 0 && c.roi.max == 4 && s.roi.n == 0, "masks %d, regions %d", c.masks.max, c.roi.max);
    drop(&d);

    d = load("3120_ir_white");
    parse(&d, &c, &s);
    CHECK(s.x.v[CS_X_LIGHTS] == 2 && (c.x.opts[CS_X_BACKLIGHT] & 4u) && c.masks.max == 0, "the second: its light, SSA, no masks");
    CHECK(c.stream[0].gop.min == 25 && c.stream[0].gop.max == 50 && c.stream[1].gop.max == 150 && s.stream[1].res.w == 704 &&
              s.x.v[CS_X_NR] == 50, "... its GOPs, its noise reduction by hand");
    drop(&d);

    d = load("3120_white");
    parse(&d, &c, &s);
    CHECK(c.image.daynight == (1u << CS_DN_DAY | 1u << CS_DN_NIGHT) && !CS_OFFERED(c.x.r[CS_X_DN_SENS]) &&
              c.x.opts[CS_X_LIGHTS] == 6 && s.x.v[CS_X_LIGHTS] == 1 && s.x.v[CS_X_WHITE_LEVEL] == 20,
          "one without infrared: no Auto, no infrared, no sensitivity");
    drop(&d);

    /* nothing answered, a table of another shape: nothing offered, no crash */
    memset(&d, 0, sizeof d);
    parse(&d, &c, &s);
    CHECK(!cs_parts_offered(&c), "nothing read: nothing offered");
    for (int i = 0; i < CS_DH_N; ++i) d.t[i] = cJSON_Parse(i & 1 ? "[[7],null]" : "{\"MainFormat\":3,\"Mode\":3,\"Covers\":\"x\"}");
    d.caps = cJSON_Parse("[1]");
    d.enc = cJSON_Parse("{\"caps\":[{\"MainFormat\":[4]}]}");
    d.covers = 4;
    parse(&d, &c, &s);
    CHECK(!(cs_parts_offered(&c) & (CS_PART_IMAGE | CS_PART_ENC)), "other shapes: nothing offered");
    drop(&d);
}

/* The tables that differ from the sample's, bits. */
static unsigned differs(const cs_dahua_t *d, const char *name)
{
    unsigned m = 0;
    for (int i = 0; i < CS_DH_N; ++i)
        if (!cJSON_Compare(d->t[i], get(get(get(g_doc, name), "tables"), NAME[i]), 1) && d->t[i]) m |= 1u << i;
    return m;
}

static void test_write(void)
{
    cs_caps_t c, c2;
    cs_set_t s, w, r;
    char why[160];
    const char *n = "3120_ir_white";
    cs_dahua_t d = load(n);
    parse(&d, &c, &s);
    CHECK(cs_dahua_apply(&d, 0, &g_tm, &c, &s, &s) == 0 && !differs(&d, n), "nothing changed: no table touched");
    w = s;
    w.image.brightness = 55;
    unsigned did = cs_dahua_apply(&d, 0, &g_tm, &c, &s, &w);
    CHECK(did == 1u << CS_DH_COLOR && differs(&d, n) == did, "the brightness: one table (%x)", did);
    const cJSON *p = at(d.t[CS_DH_COLOR], 0);
    CHECK(get(at(p, 0), "Brightness")->valueint == 55 && get(at(p, 1), "Brightness")->valueint == 50 &&
              get(at(p, 2), "Brightness")->valueint == 50, "... in the day's profile only");
    drop(&d);

    /* the night's profile, by the camera's own timetable */
    d = load(n);
    cJSON *v2 = get(at(d.t[CS_DH_MODE], 0), "TimeSectionV2");
    cJSON_ReplaceItemInArray(v2, 11, cJSON_Parse("[\"00:00:00-13:59:59 Day\",\"14:00:00-24:00:00 Night\"]"));
    parse(&d, &c, &s);
    w = s;
    w.image.contrast = 40;
    cs_dahua_apply(&d, 0, &g_tm, &c, &s, &w);
    p = at(d.t[CS_DH_COLOR], 0);
    CHECK(get(at(p, 1), "Contrast")->valueint == 40 && get(at(p, 0), "Contrast")->valueint == 50, "the night's by the clock");
    drop(&d);

    /* everything at once, and read back as asked */
    d = load(n);
    parse(&d, &c, &s);
    w = s;
    w.image.daynight = CS_DN_AUTO;
    w.image.mirror = 1;
    w.x.v[CS_X_LIGHTS] = 0;
    w.x.v[CS_X_WHITE_LEVEL] = 30;
    w.x.v[CS_X_BACKLIGHT] = 4;
    w.x.v[CS_X_WDR_LEVEL] = 70;
    w.x.v[CS_X_MAINS] = 1;
    w.x.v[CS_X_WB] = 4;
    w.x.v[CS_X_NR] = 20;
    w.x.v[CS_X_STYLE] = 4;
    w.x.v[CS_X_CORRIDOR] = 3;
    w.stream[0].codec = CS_CODEC_H264;
    w.stream[0].profile = CS_PROF_HIGH;
    w.stream[0].rc = CS_RC_VBR;
    w.stream[0].quality = 5;
    w.stream[1].on = 0;
    w.stream[1].audio = 1;
    w.roi.n = 1;
    w.roi.a[0] = (cs_area_t){ 1000, 2000, 3000, 4000, 0 };
    CHECK(cs_check(&c, &s, CS_PARTS, &w, why, sizeof why) == 0, "taken as asked: %s", why);
    did = cs_dahua_apply(&d, 0, &g_tm, &c, &s, &w);
    CHECK(differs(&d, n) == did, "only the tables it says: %x %x", did, differs(&d, n));
    parse(&d, &c2, &r);
    CHECK(cs_diff(&c2, CS_PARTS, &s, &w, &r, why, sizeof why) == 0, "read back: %s", why);
    CHECK(get(get(at(at(d.t[CS_DH_DENOISE], 0), 0), "3DManulType"), "TnfLevel")->valueint == 20, "by hand: both its levels");
    CHECK(cJSON_IsTrue(get(at(d.t[CS_DH_ROI], 0), "Main")), "the regions switched on");
    w.roi.n = 0;
    cs_dahua_apply(&d, 0, &g_tm, &c2, &r, &w);
    CHECK(cJSON_IsFalse(get(at(d.t[CS_DH_ROI], 0), "Main")), "... and off with the last");
    drop(&d);

    /* smart codecs: their own table, each stream's switch where it has one */
    d = load("2840_ir_white");
    parse(&d, &c, &s);
    w = s;
    w.stream[0].codec = CS_CODEC_H265P;
    w.stream[1].codec = CS_CODEC_H264P;
    CHECK(cs_dahua_apply(&d, 0, &g_tm, &c, &s, &w) == (1u << CS_DH_SMART | 1u << CS_DH_ENCODE), "smart codecs");
    parse(&d, &c2, &r);
    CHECK(r.stream[0].codec == CS_CODEC_H265P && r.stream[1].codec == CS_CODEC_H264P, "... read back %d %d", r.stream[0].codec,
          r.stream[1].codec);
    CHECK(cs_dahua_apply(&d, 0, &g_tm, &c2, &r, &s) == (1u << CS_DH_SMART | 1u << CS_DH_ENCODE) && !differs(&d, "2840_ir_white"),
          "... and off again, all as it was");
    drop(&d);
    d = load(n);
    parse(&d, &c, &s);
    CHECK((c.stream[0].codecs & 1u << CS_CODEC_H265P) && !(c.stream[1].codecs & 1u << CS_CODEC_H265P), "no switch for its sub-stream");
    drop(&d);

    /* a resolution as each camera writes its own */
    static const struct { const char *cam, *word; int st, w, h; } RES[] = {
        { "2840_ir_white", "VGA", 1, 640, 480 }, { "3120_ir_white", "640x480", 1, 640, 480 }, { "3120_white", "1080P", 0, 1920, 1080 },
    };
    for (int k = 0; k < 3; ++k) {
        d = load(RES[k].cam);
        parse(&d, &c, &s);
        w = s;
        w.stream[RES[k].st].res = (cs_res_t){ RES[k].w, RES[k].h, "" };
        CHECK(cs_dahua_apply(&d, 0, &g_tm, &c, &s, &w) == 1u << CS_DH_ENCODE, "%s: a resolution", RES[k].cam);
        const cJSON *v = get(at(get(at(d.t[CS_DH_ENCODE], 0), RES[k].st ? "ExtraFormat" : "MainFormat"), 0), "Video");
        CHECK(!strcmp(get(v, "CustomResolutionName")->valuestring, RES[k].word) && get(v, "Width")->valueint == RES[k].w &&
                  get(v, "Height")->valueint == RES[k].h, "... %s", get(v, "CustomResolutionName")->valuestring);
        /* what the camera then takes */
        cJSON *caps = cJSON_Duplicate(d.enc, 1);
        cJSON *vc = get(at(get(at(get(caps, "caps"), 0), "MainFormat"), 0), "Video");
        cJSON_ReplaceItemInObject(vc, "BitRateOptions", cJSON_Parse("[256,2048]"));
        cJSON_ReplaceItemInObject(vc, "FPSMax", cJSON_CreateNumber(15));
        cs_dahua_fit(&d, 0, caps);
        v = get(at(get(at(d.t[CS_DH_ENCODE], 0), "MainFormat"), 0), "Video");
        CHECK(get(v, "BitRate")->valueint == 2048 && get(v, "FPS")->valueint == 15, "... its bitrate and rate within that size's");
        cJSON_Delete(caps);
        drop(&d);
    }

    /* masks: the covers it draws, nothing else on the picture touched */
    d = load("2840_ir_white");
    parse(&d, &c, &s);
    w = s;
    w.masks.n = 2;
    w.masks.a[0] = (cs_area_t){ 0, 0, 5000, 5000, 0 };
    w.masks.a[1] = (cs_area_t){ 9000, 9000, 1000, 1000, 0 };
    CHECK(cs_dahua_apply(&d, 0, &g_tm, &c, &s, &w) == 1u << CS_DH_WIDGET, "masks: the widgets' table");
    p = get(at(d.t[CS_DH_WIDGET], 0), "Covers");
    CHECK(cJSON_IsTrue(get(at(p, 1), "EncodeBlend")) && cJSON_IsTrue(get(at(p, 1), "PreviewBlend")) &&
              cJSON_IsFalse(get(at(p, 2), "EncodeBlend")) && at(get(at(p, 0), "Rect"), 2)->valueint == 4096 &&
              at(get(at(p, 1), "Rect"), 3)->valueint == 8191, "two on, the third off");
    CHECK(cJSON_Compare(get(at(d.t[CS_DH_WIDGET], 0), "ChannelTitle"),
                        get(at(get(get(get(g_doc, "2840_ir_white"), "tables"), "VideoWidget"), 0), "ChannelTitle"), 1), "the name left alone");
    parse(&d, &c2, &r);
    CHECK(cs_diff(&c2, CS_PART_MASKS, &s, &w, &r, why, sizeof why) == 0, "read back: %s", why);
    drop(&d);
}

static const cJSON *box(const cs_dahua_t *d, int i)     /* text i's */
{
    return get(at(get(at(d->t[CS_DH_WIDGET], 0), "UserDefinedTitle"), i), "Rect");
}

static void test_osd(void)
{
    cs_caps_t c, c2;
    cs_set_t s, w, r, r2;
    char why[160];
    const char *n = "3120_ir_white";
    cs_dahua_t d = load(n);
    parse(&d, &c, &s);
    CHECK(c.texts.max == 4 && c.texts.len == 45, "texts: %d of %d bytes", c.texts.max, c.texts.len);
    w = s;
    snprintf(w.osd.name, sizeof w.osd.name, "Gate");
    CHECK(cs_dahua_apply(&d, 0, &g_tm, &c, &s, &w) == 1u << CS_DH_TITLE && !strcmp(get(at(d.t[CS_DH_TITLE], 0), "Name")->valuestring, "Gate"),
          "a name: its own table");
    w.osd.title.pos = CS_POS_UL;
    w.osd.time.on = 0;
    snprintf(w.texts.t[0].s, sizeof w.texts.t[0].s, "one");
    w.texts.t[0].pos = CS_POS_UL;
    snprintf(w.texts.t[1].s, sizeof w.texts.t[1].s, "two");
    w.texts.t[1].pos = CS_POS_LR;
    CHECK(cs_check(&c, &s, CS_PARTS, &w, why, sizeof why) == 0, "taken: %s", why);
    cs_dahua_apply(&d, 0, &g_tm, &c, &s, &w);
    parse(&d, &c2, &r);
    CHECK(cs_diff(&c2, CS_PARTS, &s, &w, &r, why, sizeof why) == 0, "read back: %s", why);
    const cJSON *t = get(get(at(d.t[CS_DH_WIDGET], 0), "ChannelTitle"), "Rect");
    CHECK(at(t, 0)->valueint == 148 && at(t, 2)->valueint == 1773, "the name's box as wide as it was");
    CHECK(at(t, 1)->valueint == 352 && at(box(&d, 0), 1)->valueint > at(t, 3)->valueint, "the text under the name, not over it");
    /* the first one gone: the second is where it was */
    w = r;
    w.texts.t[0] = r.texts.t[1];
    memset(&w.texts.t[1], 0, sizeof w.texts.t[1]);
    cs_dahua_apply(&d, 0, &g_tm, &c2, &r, &w);
    parse(&d, &c2, &r2);
    CHECK(!strcmp(r2.texts.t[0].s, "two") && r2.texts.t[0].pos == CS_POS_LR && !r2.texts.t[1].s[0], "one left: %s", r2.texts.t[0].s);
    drop(&d);
    /* a camera that has only the name */
    d = load(n);
    cJSON_Delete(d.t[CS_DH_WIDGET]);
    d.t[CS_DH_WIDGET] = NULL;
    parse(&d, &c, &s);
    CHECK(c.osd.name_len == 63 && !c.osd.name_switch && !c.texts.max, "no widgets: the name alone");
    drop(&d);
}

static void test_detect(void)
{
    cJSON *m = cJSON_Duplicate(at(get(get(get(g_doc, "2840_ir_white"), "tables"), "MotionDetect"), 0), 1);
    det_caps_t c;
    det_set_t s;
    memset(&c, 0, sizeof c);
    memset(&s, 0, sizeof s);
    s.enabled = CH_EV_MOTION | CH_EV_LINE;          /* ONVIF's */
    CHECK(det_dahua_parse(m, &c, &s) == 0 && s.enabled == CH_EV_LINE && s.sens[0] == 60 && (c.switchable & CH_EV_MOTION) &&
              (c.sensitive & CH_EV_MOTION), "motion off, its sensitivity");
    CHECK(det_dahua_apply(m, &s) == 0, "as it is: nothing to write");
    s.enabled |= CH_EV_MOTION;
    s.sens[0] = 75;
    CHECK(det_dahua_apply(m, &s) == 1 && cJSON_IsTrue(get(m, "Enable")) &&
              get(at(get(m, "MotionDetectWindow"), 0), "Sensitive")->valueint == 75 &&
              get(at(get(m, "MotionDetectWindow"), 1), "Sensitive")->valueint == 60, "on, the window in use only");
    CHECK(c.cols == 22 && c.rows == 18 && s.grid[0] == 0x3fffff && s.grid[17] == 0x3fffff, "its area: all of the picture");
    /* two areas, one cell each: shown as one; what is taken away is taken from both */
    cJSON *w1 = at(get(m, "MotionDetectWindow"), 1);
    cJSON_ReplaceItemInArray(get(w1, "Region"), 3, cJSON_CreateNumber(1));
    for (int i = 0; i < 18; ++i) s.grid[i] = 0;
    CHECK(det_dahua_apply(m, &s) == 1 && get(at(get(m, "MotionDetectWindow"), 0), "Region")->child->valueint == 0 &&
              at(get(w1, "Region"), 3)->valueint == 0, "nothing");
    cJSON *w0 = at(get(m, "MotionDetectWindow"), 0);
    cJSON_ReplaceItemInArray(get(w0, "Region"), 5, cJSON_CreateNumber(1));      /* the last column */
    cJSON_ReplaceItemInArray(get(w1, "Region"), 3, cJSON_CreateNumber(1));
    s.grid[5] = 1u << 21;
    s.grid[3] = 1u << 21 | 1u;
    CHECK(det_dahua_apply(m, &s) == 1 && at(get(w1, "Region"), 3)->valueint == 1 && at(get(w0, "Region"), 3)->valueint == 1 << 21,
          "a cell on the left: the first area's, the second kept");
    memset(s.grid, 0, sizeof s.grid);
    CHECK(det_dahua_parse(m, &c, &s) == 0 && s.grid[3] == (1u << 21 | 1u) && s.grid[5] == 1u << 21 && s.grid[0] == 0, "read back as one");
    CHECK(det_dahua_parse(NULL, &c, &s) == -1, "no such table");
    cJSON_Delete(m);
}

static void test_maint(void)
{
    static const char *const A[7] = {
        "{\"type\":\"IPC-A\"}", "{\"version\":{\"Version\":\"3.120.0.0\",\"BuildDate\":\"2025-12-22\"}}", "{\"version\":\"1.00\"}",
        "{\"sn\":\"FAKE1\"}", "{\"netInterface\":[{\"Name\":\"eth0\",\"PhysicalAddress\":\"02:00:00:00:00:31\"}]}",
        "{\"info\":{\"Last\":7260,\"Total\":99999}}", "{\"time\":\"2026-12-27 14:00:00\"}",
    };
    cJSON *a[7];
    for (int i = 0; i < 7; ++i) a[i] = cJSON_Parse(A[i]);
    cm_info_t o;
    memset(&o, 0, sizeof o);
    o.run_min = -1;
    cm_dahua_info(a[0], a[1], a[2], a[3], a[4], a[5], a[6], &o);
    CHECK(!strcmp(o.model, "IPC-A") && !strcmp(o.firmware, "3.120.0.0") && !strcmp(o.built, "2025-12-22") && !strcmp(o.hardware, "1.00") &&
              !strcmp(o.serial, "FAKE1") && !strcmp(o.mac, "02:00:00:00:00:31") && o.run_min == 121 &&
              !strcmp(o.time, "2026-12-27 14:00:00"), "what it is");
    memset(&o, 0, sizeof o);
    o.run_min = -1;
    cm_dahua_info(NULL, NULL, NULL, NULL, NULL, NULL, NULL, &o);
    CHECK(o.run_min == -1 && !o.model[0], "nothing said");
    for (int i = 0; i < 7; ++i) cJSON_Delete(a[i]);
    cm_log_t l;
    cJSON *e = cJSON_Parse("{\"User\":\"admin\",\"Type\":\"Account.LogIn\",\"Time\":\"2026-12-27 20:11:39\","
                           "\"Detail\":{\"Type\":\"DVRIP\",\"Address\":\"192.0.2.7\",\"n\":3,\"ok\":true,\"x\":[1]}}");
    CHECK(cm_dahua_log_line(e, &l) == 0 && !strcmp(l.type, "Account.LogIn") && !strcmp(l.user, "admin") &&
              !strcmp(l.text, "Type DVRIP, Address 192.0.2.7, n 3, ok yes"), "a line: %s", l.text);
    cJSON_Delete(e);
    e = cJSON_Parse("{\"Type\":\"x\"}");
    CHECK(cm_dahua_log_line(e, &l) == -1, "one without a time");
    cJSON_Delete(e);
}

int main(int argc, char **argv)
{
    char path[512];
    snprintf(path, sizeof path, "%s/dahua_settings.json", argc > 1 ? argv[1] : "tests/data");
    FILE *f = fopen(path, "rb");
    char *t = f ? calloc(1, 1 << 20) : NULL;
    if (t && fread(t, 1, (1 << 20) - 1, f) > 0) g_doc = cJSON_Parse(t);
    if (f) fclose(f);
    free(t);
    CHECK(g_doc, "%s", path);
    if (g_doc) {
        test_read();
        test_write();
        test_osd();
        test_detect();
        test_maint();
    }
    cJSON_Delete(g_doc);
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
