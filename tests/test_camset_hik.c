/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_camset_hik.c — a Hikvision camera's settings, detection and
 * information (camset_hik.c, detect_hik.c, cam_maint_hik.c) and the
 * documents under them (hik_xml.c), over real cameras' published answers
 * (data/hik_*.json, which say whose): read, one thing changed and all the
 * rest as it was.
 *
 *     test_camset_hik DATA_DIR */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "cam_maint.h"
#include "camset.h"
#include "channel.h"
#include "detect.h"
#include "hal_capture.h"

static int g_fail, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* source.c lists the capture source; no HAL here. */
int hal_cap_start(int in, int ch, hal_cap_cb cb, void *user) { (void)in; (void)ch; (void)cb; (void)user; return -1; }
void hal_cap_stop(int in) { (void)in; }
int  hal_cap_sub_start(int in, hal_cap_cb cb, void *user) { (void)in; (void)cb; (void)user; return -1; }
void hal_cap_sub_stop(int in) { (void)in; }
int  hal_cap_force_idr(int in, int sub) { (void)in; (void)sub; return -1; }
void hal_cap_status(int in, hal_cap_status_t *st) { (void)in; *st = (hal_cap_status_t){ 0 }; }

static const char *g_dir;

static cJSON *camera(const char *name)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", g_dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "no %s\n", path);
        exit(1);
    }
    static char buf[128 << 10];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    cJSON *j = cJSON_Parse(buf), *d = cJSON_DetachItemFromObjectCaseSensitive(j, "documents");
    cJSON_Delete(j);
    return d;
}

static void doc(const cJSON *docs, const char *path, const char *more, hx_doc_t *d)
{
    char p[160];
    snprintf(p, sizeof p, "%s%s", path, more);
    const cJSON *x = cJSON_GetObjectItemCaseSensitive(docs, p);
    if (cJSON_IsString(x)) CHECK(hx_doc_set(d, x->valuestring, strlen(x->valuestring)) == 0, "%s is a document", p);
}

#define INPUT "/ISAPI/System/Video/inputs/channels/1"
static void load(const cJSON *docs, cs_hik_t *h)
{
    static const char *const AT[CS_HK_N] = {
        [CS_HK_IMAGE] = "/ISAPI/Image/channels/1", [CS_HK_LIGHT] = "/ISAPI/Image/channels/1/supplementLight",
        [CS_HK_MAIN] = "/ISAPI/Streaming/channels/101", [CS_HK_SUB] = "/ISAPI/Streaming/channels/102", [CS_HK_INPUT] = INPUT,
        [CS_HK_OVERLAY] = INPUT "/overlays", [CS_HK_MASK] = INPUT "/privacyMask", [CS_HK_ROI] = "/ISAPI/Smart/ROI/channels/101" };
    memset(h, 0, sizeof *h);
    for (int i = 0; i < CS_HK_N; ++i) {
        doc(docs, AT[i], "", &h->d[i]);
        doc(docs, AT[i], "/capabilities", &h->cap[i]);
    }
}

static void parse(const cs_hik_t *h, cs_caps_t *c, cs_set_t *s)
{
    cs_caps_none(c);
    cs_set_none(s);
    cs_hik_parse(h, c, s);
}

static char *text(const hx_doc_t *d, const char *path)
{
    static char t[8][256];
    static int i;
    i = (i + 1) & 7;
    if (hx_text(hx_root(d), path, t[i], sizeof t[i]) < 0) snprintf(t[i], sizeof t[i], "-");
    return t[i];
}
static int is(const hx_doc_t *d, const char *path, const char *want) { return !strcmp(text(d, path), want); }

/* ---- documents ---- */

static void test_xml(void)
{
    static const char x[] = "<?xml version=\"1.0\"?>\n<!-- <a>no</a> --><ns:Top a='1' opt=\"x,&lt;y\">\n <enabled>true</enabled>"
                            "<Sub b=\">\"><enabled> false </enabled><n>12</n></Sub><Sub><n>13</n><e/></Sub>"
                            "<t>a &amp; b</t><ns:p>q</ns:p></ns:Top>\n";
    hx_doc_t d = { NULL, 0 };
    char t[64];
    CHECK(hx_doc_set(&d, x, sizeof x - 1) == 0 && hx_is(hx_root(&d), "Top"), "its root, whatever the prefix");
    hx_el_t r = hx_root(&d);
    CHECK(hx_bool(r, "enabled") == 1 && hx_bool(r, "Sub/enabled") == 0 && hx_num(r, "Sub[1]/n", -1) == 13 &&
              hx_num(r, "Sub/n", -1) == 12 && hx_num(r, "n", -1) == -1 && hx_count(r, "Sub") == 2 && !hx_at(r, "Sub[2]").p,
          "direct children only, by number");
    CHECK(hx_text(r, "t", t, sizeof t) == 0 && !strcmp(t, "a & b") && hx_text(r, "p", t, sizeof t) == 0 && !strcmp(t, "q"),
          "entities, a prefix");
    CHECK(hx_attr(r, "", "opt", t, sizeof t) == 0 && !strcmp(t, "x,<y") && hx_attr(r, "", "a", t, sizeof t) == 0 && !strcmp(t, "1") &&
              hx_attr(r, "Sub", "b", t, sizeof t) == 0 && !strcmp(t, ">") && hx_attr(r, "Sub", "c", t, sizeof t) < 0, "attributes");
    CHECK(hx_text(r, "Sub", t, sizeof t) < 0, "an element with others in it has no text");
    CHECK(hx_set(&d, "enabled", "true") == 0 && d.n == sizeof x - 1, "the same: nothing changed");
    CHECK(hx_set(&d, "Sub[1]/e", "<5>") == 1 && hx_set_num(&d, "Sub/n", 7) == 1 && hx_set_bool(&d, "Sub/enabled", 1) == 1 &&
              hx_after(&d, "Sub/enabled", "<z>1</z>") == 1 && hx_append(&d, "", "<last/>") == 1 && hx_remove(&d, "t") == 1 &&
              hx_set(&d, "none", "x") < 0, "changed");
    CHECK(d.s && strstr(d.s, "<Sub b=\">\"><enabled>true</enabled><z>1</z><n>7</n></Sub><Sub><n>13</n><e>&lt;5&gt;</e></Sub>"
                             "<ns:p>q</ns:p><last/></ns:Top>\n") && strstr(d.s, "<!-- <a>no</a> -->"), "in place: %s", d.s);
    hx_doc_free(&d);
    /* Cut anywhere, or wrong: no document, and nothing read past it. */
    for (size_t n = 0; n < sizeof x - 1; ++n) {
        char *c = malloc(n ? n : 1);
        memcpy(c, x, n);
        CHECK((hx_doc_set(&d, c, n) == 0) == (n >= sizeof x - 2), "cut at %zu", n);
        free(c);
    }
    hx_doc_free(&d);
    CHECK(hx_doc_set(&d, "<a><b></a></b>", 14) < 0 && hx_doc_set(&d, "plain", 5) < 0 && hx_doc_set(&d, "</a>", 4) < 0 && !d.s,
          "not well formed");
    /* Too long, or a list without end. */
    char *big = malloc(HX_DOC_MAX + 16);
    size_t n = (size_t)sprintf(big, "<a>");
    while (n < 2000) n += (size_t)sprintf(big + n, "<b/>");
    n += (size_t)sprintf(big + n, "</a>");
    CHECK(hx_doc_set(&d, big, n) == 0 && hx_count(hx_root(&d), "b") == HX_MANY, "a long list");
    hx_doc_free(&d);
    memset(big, ' ', HX_DOC_MAX + 16);
    memcpy(big, "<a/>", 4);
    CHECK(hx_doc_set(&d, big, HX_DOC_MAX + 1) < 0 && hx_doc_set(&d, big, HX_DOC_MAX) == 0, "a long document");
    hx_doc_free(&d);
    free(big);
    char deep[1024] = "";
    for (int i = 0; i < 100; ++i) strcat(deep, "<a>");
    for (int i = 0; i < 100; ++i) strcat(deep, "</a>");
    CHECK(hx_doc_set(&d, deep, strlen(deep)) < 0, "too deep");
}

/* ---- settings ---- */

static cs_hik_t  g_h;
static cs_caps_t g_c, g_c2;
static cs_set_t  g_s, g_w, g_r;
static unsigned  g_sec, g_first;

static void begin(const cJSON *docs)
{
    cs_hik_free(&g_h);
    load(docs, &g_h);
    parse(&g_h, &g_c, &g_s);
    g_w = g_s;
}
/* g_w into the documents, which then say the same: the bits changed. */
static unsigned apply(void)
{
    char why[200];
    unsigned did = cs_hik_apply(&g_h, &g_c, &g_s, &g_w, &g_sec, &g_first);
    parse(&g_h, &g_c2, &g_r);
    CHECK(cs_diff(&g_c2, CS_PARTS, &g_s, &g_w, &g_r, why, sizeof why) == 0, "reads back as written (%s)", why);
    return did;
}
static unsigned sections(const char *names)
{
    unsigned m = 0;
    const char *at, *el;
    for (int i = 0; (el = cs_hik_section(i, &at)) != NULL; ++i)
        for (const char *p = names; (p = strstr(p, el)) != NULL; ++p)
            if ((p == names || p[-1] == ' ') && (!p[strlen(el)] || p[strlen(el)] == ' ')) m |= 1u << i;
    return m;
}
#define DOC(i) (1u << CS_HK_##i)

static void test_two_light(void)
{
    cJSON *docs = camera("hik_two_light.json");
    begin(docs);
    const int *v = g_s.x.v;
    CHECK(cs_parts_offered(&g_c) == CS_PARTS, "every part (%x)", cs_parts_offered(&g_c));
    CHECK(g_s.image.brightness == 50 && g_c.image.brightness.max == 100 && !CS_OFFERED(g_c.image.hue) && g_c.image.mirror &&
              !g_c.image.rotate_only && !g_s.image.mirror && !g_s.image.flip, "the picture");
    CHECK(!g_c.image.daynight && g_c.x.opts[CS_X_DN_SWITCH] == 15 && v[CS_X_DN_SWITCH] == 0 && v[CS_X_DAY_FROM] == 6 * 60 &&
              v[CS_X_DAY_TO] == 18 * 60 && v[CS_X_DN_LEVEL] == 4 && g_c.x.r[CS_X_DN_LEVEL].max == 7, "day and night");
    CHECK(g_c.x.opts[CS_X_BACKLIGHT] == 31 && v[CS_X_BACKLIGHT] == 4 && v[CS_X_WDR_LEVEL] == 20 && v[CS_X_HIGHLIGHT] == 50 &&
              v[CS_X_OVEREXPOSURE] == 0, "backlight: WDR (%d)", v[CS_X_BACKLIGHT]);
    CHECK(g_c.x.opts[CS_X_LIGHTS] == 15 && v[CS_X_LIGHTS] == 2 && v[CS_X_WHITE_SECS] == 60 && !CS_OFFERED(g_c.x.r[CS_X_WHITE_LEVEL]),
          "smart light, its brightness the camera's own");
    CHECK(g_c.x.n_shutters == 25 && g_c.x.n_fixed == 25 && v[CS_X_EXPOSURE] == 0 && v[CS_X_EXP_MAX] == 20000 && v[CS_X_EXP_MIN] == 10 &&
              v[CS_X_GAIN] == 100 && v[CS_X_MAINS] == 1 && v[CS_X_WB] == 0 && g_c.x.opts[CS_X_WB] == 11 && v[CS_X_NR] == 50 &&
              v[CS_X_DEFOG] == 0 && v[CS_X_DEFOG_LEVEL] == 50 && v[CS_X_DIS] == 0 && v[CS_X_LDC] == 0 && v[CS_X_CORRIDOR] == 0,
          "exposure and the rest (%d shutters)", g_c.x.n_shutters);
    const cs_stream_caps_t *m = &g_c.stream[0], *sub = &g_c.stream[1];
    CHECK(m->n_res == 3 && g_s.stream[0].res.w == 2688 && g_s.stream[0].res.h == 1520 && g_s.stream[0].fps == 15 && m->fps.max == 25 &&
              m->fps.min == 1 && g_s.stream[0].rc == CS_RC_VBR && g_s.stream[0].bitrate == 6144 && m->bitrate.min == 32 &&
              g_s.stream[0].quality == 5 && m->quality.max == 6 && g_s.stream[0].gop == 15 && g_s.stream[0].codec == CS_CODEC_H264 &&
              g_s.stream[0].profile == CS_PROF_MAIN && m->enable == CS_EN_FIXED && g_s.stream[0].audio == 1, "the main stream");
    CHECK(m->codecs == (1u << CS_CODEC_H264 | 1u << CS_CODEC_H264P | 1u << CS_CODEC_H265 | 1u << CS_CODEC_H265P) &&
              sub->codecs == (1u << CS_CODEC_H264 | 1u << CS_CODEC_H265) && sub->n_res == 3 && sub->res[1].h == 480 &&
              g_s.stream[1].fps == 6, "smart codecs on the main one alone");
    CHECK(!strcmp(g_s.osd.name, "Camera 01") && g_s.osd.title.on && g_s.osd.title.pos == CS_POS_LR && g_s.osd.time.pos == CS_POS_UL &&
              g_c.texts.max == 4 && !strcmp(g_s.texts.t[0].s, "Gate & yard") && g_s.texts.t[0].pos == CS_POS_LL && !g_s.texts.t[1].s[0],
          "name, time and text (%d %d %d)", g_s.osd.title.pos, g_s.osd.time.pos, g_s.texts.t[0].pos);
    CHECK(g_c.masks.max == 4 && g_s.masks.n == 0 && g_c.roi.max == 4 && g_s.roi.n == 0 && g_c.roi.level.max == 6,
          "a mask left on under a switch that is off is none");

    CHECK(apply() == 0 && !g_sec, "nothing wanted: nothing changed");
    /* the picture */
    g_w.image.brightness = 61;
    CHECK(apply() == DOC(IMAGE) && g_sec == sections("Color") && is(&g_h.d[CS_HK_IMAGE], "Color/brightnessLevel", "61"), "brightness alone");
    begin(docs);
    g_w.image.flip = 1;
    CHECK(apply() == DOC(IMAGE) && g_sec == sections("ImageFlip") &&
              strstr(g_h.d[CS_HK_IMAGE].s, "<enabled>true</enabled><ImageFlipStyle>UPDOWN</ImageFlipStyle>"), "flipped: its way put in");
    g_s = g_w;
    g_w.image.mirror = 1;
    CHECK(apply() == DOC(IMAGE) && is(&g_h.d[CS_HK_IMAGE], "ImageFlip/ImageFlipStyle", "CENTER"), "and mirrored: turned");
    begin(docs);
    g_w.x.v[CS_X_BACKLIGHT] = 3;
    CHECK(apply() == DOC(IMAGE) && g_sec == sections("WDR HLC") && g_first == sections("WDR"), "highlights: WDR goes off first");
    begin(docs);
    g_w.x.v[CS_X_BACKLIGHT] = 1;
    CHECK(apply() == DOC(IMAGE) && g_sec == sections("WDR BLC") && is(&g_h.d[CS_HK_IMAGE], "BLC/BLCMode", "AUTO"), "backlight: anywhere");
    begin(docs);
    g_w.x.v[CS_X_DN_SWITCH] = 3;
    g_w.x.v[CS_X_DAY_FROM] = 7 * 60 + 30;
    CHECK(apply() == DOC(IMAGE) && g_sec == sections("IrcutFilter") && is(&g_h.d[CS_HK_IMAGE], "IrcutFilter/IrcutFilterType", "schedule") &&
              is(&g_h.d[CS_HK_IMAGE], "IrcutFilter/Schedule/TimeRange/beginTime", "07:30:00") &&
              is(&g_h.d[CS_HK_IMAGE], "IrcutFilter/Schedule/TimeRange/endTime", "18:00:00"), "by the clock");
    begin(docs);
    g_w.x.v[CS_X_EXPOSURE] = 5000;
    g_w.x.v[CS_X_EXP_MAX] = 40000;
    CHECK(apply() == DOC(IMAGE) && g_sec == sections("Exposure Shutter") && is(&g_h.d[CS_HK_IMAGE], "Exposure/ExposureType", "manual") &&
              is(&g_h.d[CS_HK_IMAGE], "Shutter/ShutterLevel", "1/200") && is(&g_h.d[CS_HK_IMAGE], "Shutter/maxShutterLevelLimit", "1/25"),
          "a fixed exposure, in the camera's words");
    begin(docs);
    g_w.x.v[CS_X_LIGHTS] = 1;
    CHECK(apply() == DOC(LIGHT) && is(&g_h.d[CS_HK_LIGHT], "supplementLightMode", "colorVuWhiteLight") &&
              is(&g_h.d[CS_HK_LIGHT], "EventIntelligenceModeCfg/whiteLightTime", "60"), "the white light: the other document alone");
    /* Several at once: each change moves the document the next one reads. */
    begin(docs);
    g_w.image.brightness = 7;
    g_w.image.contrast = 100;
    g_w.image.sharpness = 9;
    g_w.x.v[CS_X_GAIN] = 5;
    g_w.x.v[CS_X_NR] = 100;
    g_w.x.v[CS_X_MAINS] = g_s.x.v[CS_X_MAINS] == 1 ? 2 : 1;
    CHECK(apply() == DOC(IMAGE) && g_sec == sections("Color Sharpness Gain NoiseReduce powerLineFrequency") && !g_first, "many at once (%x)", g_sec);
    /* encoding */
    begin(docs);
    g_w.stream[0].codec = CS_CODEC_H265P;
    g_w.stream[0].res = (cs_res_t){ 1920, 1080, "" };
    g_w.stream[0].fps = 21;
    g_w.stream[0].gop = 40;
    g_w.stream[0].quality = 6;
    cs_hik_apply(&g_h, &g_c, &g_s, &g_w, &g_sec, &g_first);
    hx_doc_t *e = &g_h.d[CS_HK_MAIN];
    CHECK(is(e, "Video/videoCodecType", "H.265") && is(e, "Video/SmartCodec/enabled", "true") && is(e, "Video/videoResolutionWidth", "1920") &&
              is(e, "Video/videoResolutionHeight", "1080") && is(e, "Video/maxFrameRate", "2200") && is(e, "Video/GovLength", "40") &&
              is(e, "Video/GovLength[1]", "40") && is(e, "Video/keyFrameInterval", "1818") && is(e, "Video/fixedQuality", "100"),
          "encoding: a rate it has, both its key frame distances and that in time (%s %s)", text(e, "Video/maxFrameRate"),
          text(e, "Video/keyFrameInterval"));
    begin(docs);
    g_w.stream[1].rc = CS_RC_CBR;
    g_w.stream[1].bitrate = 768;
    CHECK(apply() == DOC(SUB) && is(&g_h.d[CS_HK_SUB], "Video/constantBitRate", "768") && is(&g_h.d[CS_HK_SUB], "Video/vbrUpperCap", "1024"),
          "a constant bitrate");
    /* the texts */
    begin(docs);
    snprintf(g_w.osd.name, sizeof g_w.osd.name, "Yard <1>");
    CHECK(apply() == DOC(INPUT) && strstr(g_h.d[CS_HK_INPUT].s, "<name>Yard &lt;1&gt;</name>"), "the name");
    begin(docs);
    g_w.osd.time.pos = CS_POS_LL;
    snprintf(g_w.texts.t[1].s, sizeof g_w.texts.t[1].s, "East");
    g_w.texts.t[1].pos = CS_POS_UR;
    CHECK(apply() == DOC(OVERLAY) && is(&g_h.d[CS_HK_OVERLAY], "DateTimeOverlay/positionY", "96") &&
              is(&g_h.d[CS_HK_OVERLAY], "TextOverlayList/TextOverlay[1]/displayText", "East") &&
              is(&g_h.d[CS_HK_OVERLAY], "TextOverlayList/TextOverlay[1]/positionY", "544"), "the time over the text in its corner (%s)",
          text(&g_h.d[CS_HK_OVERLAY], "DateTimeOverlay/positionY"));
    begin(docs);
    snprintf(g_w.texts.t[2].s, sizeof g_w.texts.t[2].s, "Third");
    g_w.texts.t[2].pos = CS_POS_UR;
    g_w.texts.t[0].s[0] = 0;
    unsigned did = cs_hik_apply(&g_h, &g_c, &g_s, &g_w, &g_sec, &g_first);
    CHECK(did == DOC(OVERLAY) && is(&g_h.d[CS_HK_OVERLAY], "TextOverlayList/TextOverlay[0]/enabled", "false") &&
              is(&g_h.d[CS_HK_OVERLAY], "TextOverlayList/TextOverlay[2]/id", "3") &&
              is(&g_h.d[CS_HK_OVERLAY], "TextOverlayList/TextOverlay[2]/displayText", "Third"), "one more line; one away");
    /* areas: heights from the bottom */
    begin(docs);
    g_w.masks.n = 1;
    g_w.masks.a[0] = (cs_area_t){ 0, 0, 2500, 2500, 0 };
    CHECK(apply() == DOC(MASK) && is(&g_h.d[CS_HK_MASK], "enabled", "true") &&
              hx_count(hx_at(hx_root(&g_h.d[CS_HK_MASK]), "PrivacyMaskRegionList"), "PrivacyMaskRegion") == 1 &&
              is(&g_h.d[CS_HK_MASK], "PrivacyMaskRegionList/PrivacyMaskRegion/RegionCoordinatesList/RegionCoordinates[0]/positionY", "432") &&
              is(&g_h.d[CS_HK_MASK], "PrivacyMaskRegionList/PrivacyMaskRegion/RegionCoordinatesList/RegionCoordinates[2]/positionY", "576") &&
              is(&g_h.d[CS_HK_MASK], "PrivacyMaskRegionList/PrivacyMaskRegion/RegionCoordinatesList/RegionCoordinates[2]/positionX", "176"),
          "a mask in the top left: the leftover one does not come back");
    g_s = g_w;
    g_w.masks.n = 0;
    CHECK(apply() == DOC(MASK) && is(&g_h.d[CS_HK_MASK], "enabled", "false"), "and away");
    begin(docs);
    g_w.roi.n = 2;
    g_w.roi.a[0] = (cs_area_t){ 1000, 2000, 3000, 4000, 5 };
    g_w.roi.a[1] = (cs_area_t){ 5000, 5000, 2500, 2500, 2 };
    CHECK(apply() == DOC(ROI) && is(&g_h.d[CS_HK_ROI], "enabled", "true") && is(&g_h.d[CS_HK_ROI], "FaceTrace/enabled", "false") &&
              is(&g_h.d[CS_HK_ROI], "ROIRegionList/ROIRegion[1]/id", "2") &&
              is(&g_h.d[CS_HK_ROI], "ROIRegionList/ROIRegion[0]/qualityLevelOfROI", "5"), "two regions");
    cJSON_Delete(docs);
}

static void test_older(void)
{
    cJSON *docs = camera("hik_older.json");
    begin(docs);
    const int *v = g_s.x.v;
    CHECK(v[CS_X_BACKLIGHT] == 3 && v[CS_X_DN_SWITCH] == 2 && !CS_OFFERED(g_c.x.r[CS_X_EXPOSURE]) && v[CS_X_EXP_MAX] == 1000 &&
              g_c.x.n_shutters == 16 && !CS_OFFERED(g_c.x.r[CS_X_EXP_MIN]) && v[CS_X_GAIN] == 45 && v[CS_X_MAINS] == 2 &&
              !CS_OFFERED(g_c.x.r[CS_X_LIGHTS]) && !CS_OFFERED(g_c.x.r[CS_X_DEFOG]), "one exposure time: the longest");
    CHECK(g_s.stream[0].fps == 30 && !(g_c.stream[0].codecs & 1u << CS_CODEC_H265P) && g_c.stream[1].n_res == 2 && !g_c.masks.max &&
              !g_c.roi.max && !g_c.texts.max, "no smart codecs, masks, regions or texts");
    CHECK(!strcmp(g_s.osd.name, "Door Station") && g_s.osd.time.pos == CS_POS_UL && g_s.osd.title.pos == CS_POS_UR,
          "a grid of 480 lines; the name in the overlays");
    g_w.x.v[CS_X_BACKLIGHT] = 0;
    CHECK(apply() == DOC(IMAGE) && g_sec == sections("BLC HLC") && g_first == g_sec, "both that were on go off");
    begin(docs);
    g_w.x.v[CS_X_EXP_MAX] = 8333;
    CHECK(apply() == DOC(IMAGE) && is(&g_h.d[CS_HK_IMAGE], "Shutter/ShutterLevel", "1/120"), "1/120");
    /* Before /capabilities: the picture's usual ranges, no guesses else. */
    begin(docs);
    for (int i = 0; i < CS_HK_N; ++i) hx_doc_free(&g_h.cap[i]);
    parse(&g_h, &g_c, &g_s);
    CHECK(g_c.image.brightness.max == 100 && g_s.image.brightness == 80 && !CS_OFFERED(g_c.x.r[CS_X_BACKLIGHT]) && !g_c.stream[0].present,
          "nothing said of what it can be: not offered");
    cs_hik_free(&g_h);
    cJSON_Delete(docs);
}

/* ---- detection ---- */

static det_hik_t  g_d;
static det_caps_t g_dc;
static det_set_t  g_ds, g_dw, g_dr;
static void dload(const cJSON *docs)
{
    det_hik_free(&g_d);
    memset(&g_d, 0, sizeof g_d);
    doc(docs, INPUT "/motionDetection", "", &g_d.d[DET_HK_MOTION]);
    doc(docs, INPUT "/motionDetection", "/capabilities", &g_d.motion_caps);
    doc(docs, "/ISAPI/Smart/LineDetection/1", "", &g_d.d[DET_HK_LINE]);
    doc(docs, "/ISAPI/Smart/FieldDetection/1", "", &g_d.d[DET_HK_FIELD]);
    det_hik_parse(&g_d, &g_dc, &g_ds);
    g_dw = g_ds;
}
static unsigned dapply(void)
{
    char why[200];
    det_caps_t c;
    unsigned did = det_hik_apply(&g_d, &g_dw);
    det_hik_parse(&g_d, &c, &g_dr);
    CHECK(det_diff(&c, &g_dw, &g_dr, why, sizeof why) == 0, "detection reads back as written (%s)", why);
    return did;
}
static int inside(const int (*p)[2], int n, double x, double y)
{
    int in = 0;
    for (int i = 0, j = n - 1; i < n; j = i++)
        if ((p[i][1] > y) != (p[j][1] > y) && x < (double)(p[j][0] - p[i][0]) * (y - p[i][1]) / (p[j][1] - p[i][1]) + p[i][0]) in = !in;
    return in;
}

static void test_detect(void)
{
    cJSON *docs = camera("hik_two_light.json");
    dload(docs);
    CHECK(g_dc.supported == (CH_EV_MOTION | CH_EV_LINE | CH_EV_INTRUSION) && g_ds.enabled == CH_EV_MOTION && g_dc.cols == 22 &&
              g_dc.rows == 18 && g_ds.sens[0] == 60 && g_dc.sens_step[0] == 20, "motion on");
    /* The camera gives the same area as cells and as a polygon: which way
     * up and round the cells are. */
    int xy[8][2], n = hx_points(hx_at(hx_root(&g_d.d[DET_HK_MOTION]), "MotionDetectionLayout/layout/RegionList/Region/RegionCoordinatesList"),
                                "RegionCoordinates", 1000, 1000, xy, 8), wrong = 0;
    for (int r = 0; r < 18; ++r)
        for (int c = 0; c < 22; ++c)
            wrong += inside((const int (*)[2])xy, n, (c + .5) * DET_COORD / 22, (r + .5) * DET_COORD / 18) != (int)(g_ds.grid[r] >> c & 1);
    CHECK(n == 5 && wrong <= 12, "the cells lie over the polygon (%d of 396 do not)", wrong);
    CHECK(g_dc.max_lines == 4 && g_ds.n_lines == 1 && g_ds.lines[0].a.x == 4850 && g_ds.lines[0].a.y == 6060 && g_ds.lines[0].dir == DET_DIR_BOTH &&
              g_dc.max_fields == 4 && g_ds.n_fields == 1 && g_ds.fields[0].n == 4 && g_ds.fields[0].p[0].y == 2500, "a line and a field, drawn and off");
    CHECK(dapply() == 0, "nothing wanted: nothing changed");
    g_dw.grid[0] = 1;
    g_dw.sens[0] = 80;
    CHECK(dapply() == 1u << DET_HK_MOTION && !strncmp(text(&g_d.d[DET_HK_MOTION], "MotionDetectionLayout/layout/gridMap"), "800000fff000", 12) &&
              is(&g_d.d[DET_HK_MOTION], "MotionDetectionLayout/sensitivityLevel", "80") && !strstr(g_d.d[DET_HK_MOTION].s, "RegionList") &&
              is(&g_d.d[DET_HK_MOTION], "MotionDetectionLayout/targetType", "human,vehicle"), "the top left cell; the polygon gone");
    dload(docs);
    g_dw.enabled |= CH_EV_LINE;
    g_dw.n_lines = 2;
    g_dw.lines[1] = (det_line_t){ { 0, 0 }, { 10000, 10000 }, DET_DIR_AB };
    CHECK(dapply() == 1u << DET_HK_LINE && is(&g_d.d[DET_HK_LINE], "enabled", "true") && is(&g_d.d[DET_HK_LINE], "LineItemList/LineItem/enabled", "true") &&
              is(&g_d.d[DET_HK_LINE], "LineItemList/LineItem[1]/directionSensitivity", "left-right") &&
              is(&g_d.d[DET_HK_LINE], "LineItemList/LineItem[1]/CoordinatesList/Coordinates/positionY", "1000") &&
              is(&g_d.d[DET_HK_LINE], "LineItemList/LineItem[1]/detectionTarget", "human,vehicle"), "a second line, both on");
    g_dw.n_lines = 1;
    CHECK(dapply() == 1u << DET_HK_LINE && is(&g_d.d[DET_HK_LINE], "LineItemList/LineItem[1]/CoordinatesList/Coordinates/positionY", "0"),
          "away: as one never drawn");
    dload(docs);
    g_dw.enabled |= CH_EV_INTRUSION;
    g_dw.n_fields = 2;
    g_dw.fields[1] = (det_field_t){ 3, { { 0, 0 }, { 5000, 0 }, { 0, 5000 } } };
    CHECK(dapply() == 1u << DET_HK_FIELD &&
              strstr(g_d.d[DET_HK_FIELD].s, "<timeThreshold>0</timeThreshold><RegionCoordinatesList><RegionCoordinates><positionX>0</positionX>"
                                            "<positionY>1000</positionY>"), "a field drawn where there was none");
    g_dw.n_fields = 0;
    CHECK(dapply() == 1u << DET_HK_FIELD && !strstr(g_d.d[DET_HK_FIELD].s, "positionX"), "none");
    cJSON_Delete(docs);

    docs = camera("hik_older.json");
    dload(docs);
    CHECK(g_dc.rows == 15 && g_dc.cols == 22 && g_dc.sens_step[0] == 20 && g_ds.sens[0] % 20 == 0, "levels 1 to 6 (%d)", g_ds.sens[0]);
    CHECK(g_dc.max_lines == 1 && g_ds.enabled & CH_EV_LINE && g_ds.n_lines == 0, "on, and its only line off: none");
    CHECK(g_ds.n_fields == 1 && g_ds.fields[0].n == 6, "a field of six points");
    g_dw.sens[0] = 100;
    CHECK(dapply() == 1u << DET_HK_MOTION && is(&g_d.d[DET_HK_MOTION], "MotionDetectionLayout/sensitivityLevel", "6"), "the highest is 6");
    hx_doc_free(&g_d.motion_caps);
    det_hik_parse(&g_d, &g_dc, &g_ds);
    CHECK(!(g_dc.sensitive & CH_EV_MOTION) && (g_dc.switchable & CH_EV_MOTION), "6 of which scale: not guessed");
    det_hik_free(&g_d);
    cJSON_Delete(docs);
}

/* ---- maintenance ---- */

static void test_maint(void)
{
    cJSON *docs = camera("hik_two_light.json");
    hx_doc_t dev = { NULL, 0 }, st = { NULL, 0 }, now = { NULL, 0 };
    cm_info_t o;
    memset(&o, 0, sizeof o);
    o.run_min = -1;
    doc(docs, "/ISAPI/System/deviceInfo", "", &dev);
    doc(docs, "/ISAPI/System/status", "", &st);
    doc(docs, "/ISAPI/System/time", "", &now);
    cm_hik_info(&dev, &st, &now, &o);
    CHECK(!strcmp(o.model, "DS-0000CAM-G3A") && !strcmp(o.firmware, "V1.0.0") && !strcmp(o.built, "260101") && o.run_min == 13854 &&
              !strcmp(o.time, "2026-01-01 12:00:00") && !strcmp(o.mac, "00:00:5e:00:53:12"), "what it is (%s, %s)", o.built, o.time);
    hx_doc_free(&now);
    cm_hik_info(&dev, &st, &now, &o);
    CHECK(!strcmp(o.time, "2026-12-16 23:38:42"), "its time from its status");
    static const char line[] = "<searchMatchItem><logDescriptor><metaId>log.std-cgi.com/Operation/localLogin</metaId>"
        "<StartDateTime>2026-08-01T10:11:12Z</StartDateTime><paraType>none</paraType><userName>admin</userName><ipAddress>192.0.2.7</ipAddress>"
        "</logDescriptor></searchMatchItem>";
    hx_doc_t d = { NULL, 0 };
    cm_log_t l;
    CHECK(hx_doc_set(&d, line, sizeof line - 1) == 0 && cm_hik_log_line(hx_root(&d), &l) == 0 && !strcmp(l.time, "2026-08-01 10:11:12") &&
              !strcmp(l.type, "Operation") && !strcmp(l.user, "admin") && !strcmp(l.text, "localLogin, 192.0.2.7"), "a line of its log (%s)", l.text);
    CHECK(cm_hik_log_line(hx_root(&st), &l) < 0, "not one");
    hx_doc_free(&d);
    hx_doc_free(&dev);
    hx_doc_free(&st);
    cJSON_Delete(docs);
}

int main(int argc, char **argv)
{
    g_dir = argc > 1 ? argv[1] : "data";
    test_xml();
    test_two_light();
    test_older();
    test_detect();
    test_maint();
    printf("test_camset_hik: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
