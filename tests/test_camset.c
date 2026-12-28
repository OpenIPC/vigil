/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_camset.c — the cameras' own settings (camset.h): XM's configuration
 * read and written back (only what changed, the rest as it was), ONVIF's
 * Imaging, Media and Media2 answers read and the requests built from
 * them, the checks and comparisons, the API's JSON, and the channels'
 * calls through fake backends: a part one protocol lacks read from the
 * other and written back through it, a refusal said, a camera that keeps
 * its own values found by reading back, an encoding change telling the
 * channel, the UI's worker. */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cam_url.h"
#include "cam_maint.h"
#include "camset.h"
#include "cJSON.h"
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

static void sleep_ms(int ms)
{
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

/* ---- NETIP ----------------------------------------------------------------------------------- */

/* As python-dvr's README shows a camera answering (one channel). */
static const char k_color[] =
    "[[{\"Enable\": true, \"TimeSection\": \"0 00:00:00-24:00:00\", \"VideoColorParam\": {\"Acutance\": 3848,"
    " \"Brightness\": 50, \"Contrast\": 50, \"Gain\": 0, \"Hue\": 50, \"Saturation\": 50, \"Whitebalance\": 128}},"
    " {\"Enable\": false, \"TimeSection\": \"0 00:00:00-24:00:00\", \"VideoColorParam\": {\"Acutance\": 3848,"
    " \"Brightness\": 50, \"Contrast\": 50, \"Gain\": 0, \"Hue\": 50, \"Saturation\": 50, \"Whitebalance\": 128}}]]";
static const char k_param[] =
    "[{\"AeSensitivity\": 5, \"ApertureMode\": \"0x00000000\", \"BLCMode\": \"0x00000000\", \"DayNightColor\":"
    " \"0x00000000\", \"Day_nfLevel\": 3, \"DncThr\": 30, \"ElecLevel\": 50, \"EsShutter\": \"0x00000002\","
    " \"IRCUTMode\": 0, \"IrcutSwap\": 0, \"PictureFlip\": \"0x00000000\", \"PictureMirror\": \"0x00000001\"}]";
static const char k_paramex[] =
    "[{\"AutomaticAdjustment\": 3, \"BroadTrends\": {\"AutoGain\": 0, \"Gain\": 50}, \"CorridorMode\": 0}]";
static const char k_encode[] =
    "[{\"ExtraFormat\": {\"AudioEnable\": false, \"Video\": {\"BitRate\": 552, \"BitRateControl\": \"VBR\","
    " \"Compression\": \"H.265\", \"FPS\": 20, \"GOP\": 2, \"Quality\": 3, \"Resolution\": \"D1\"}, \"VideoEnable\": true},"
    " \"MainFormat\": {\"AudioEnable\": false, \"Video\": {\"BitRate\": 2662, \"BitRateControl\": \"VBR\","
    " \"Compression\": \"H.265\", \"FPS\": 25, \"GOP\": 2, \"Quality\": 4, \"Resolution\": \"1080P\"}, \"VideoEnable\": true}}]";
static const char k_widget[] =
    "[{\"ChannelTitle\": {\"Name\": \"CAM1\", \"SerialNo\": \"H264DVR00001\"}, \"ChannelTitleAttribute\":"
    " {\"BackColor\": \"0x80000000\", \"EncodeBlend\": true, \"FrontColor\": \"0x00FFFFFF\", \"PreviewBlend\": true,"
    " \"RelativePos\": [6144, 7168, 0, 0]}, \"Covers\": [], \"CoversNum\": 0, \"TimeTitleAttribute\": {\"BackColor\":"
    " \"0x80000000\", \"EncodeBlend\": true, \"FrontColor\": \"0x00FFFFFF\", \"PreviewBlend\": true,"
    " \"RelativePos\": [128, 128, 0, 0]}}]";
/* Main: D1, 720P, 1080P (bits 0, 11, 14); sub D1 and CIF; H.264 and H.265. */
static const char k_enccap[] =
    "{\"EncodeInfo\": [{\"CompressionMask\": \"0x00000180\", \"Enable\": true, \"ResolutionMask\": \"0x00004801\","
    " \"StreamType\": \"MainStream\"}, {\"CompressionMask\": \"0x00000180\", \"Enable\": true, \"ResolutionMask\":"
    " \"0x00000009\", \"StreamType\": \"ExtraStream\"}], \"ImageSizePerChannel\": [\"0x00004801\"],"
    " \"ExImageSizePerChannel\": [\"0x00000009\"]}";

#define K2 (1u << CS_CODEC_H264 | 1u << CS_CODEC_H265)
#define K_ALL ((1u << CS_CODEC_N) - 1)

/* The encoding's rest: smart modes, the switches, the power, the sub's
 * sizes under the main's, VBR's bitrates; and OpenIPC's difference. */
static void test_enc(void)
{
    static const char cap_s[] =
        "{\"EncodeInfo\": [{\"CompressionMask\": \"0x00000180\", \"HaveAudio\": true, \"ResolutionMask\": \"0x00004801\"},"
        " {\"CompressionMask\": \"0x00000180\", \"HaveAudio\": true, \"ResolutionMask\": \"0x00000009\"}],"
        " \"ImageSizePerChannel\": [\"0x00004801\"], \"ExImageSizePerChannel\": [\"0x00000009\"],"
        " \"ExImageSizePerChannelEx\": [[\"0x00000008\",0,0,0,0,0,0,0,0,0,0,\"0x00000009\",0,0,\"0x00000009\"]],"
        " \"MaxEncodePowerPerChannel\": [\"0x03B53800\"]}";     /* 1080P x 25 + 720x576 x 25 */
    cJSON *enc = cJSON_Parse(k_encode), *cap = cJSON_Parse(cap_s), *e0 = cJSON_GetArrayItem(enc, 0),
          *smart = cJSON_Parse("{\"Smart264V2\": [{\"SmartH264\": true}, {\"SmartH264\": false}],"
                               " \"Smart264PlusV2\": [{\"SmartH264Plus\": 1}, {\"SmartH264Plus\": 0}]}"),
          *fn = cJSON_Parse("{\"EncodeFunction\": {\"SmartH264\": true}}"),
          *ab = cJSON_Parse("{\"uIntel264\": [\"0x1\", \"0x1\"], \"uIntel264Plus\": [\"0x1\", \"0x0\"]}"),
          *loc = cJSON_Parse("{\"VideoFormat\": \"PAL\"}"), *oipc = cJSON_Parse("{\"HardWare\": \"OpenIPC\"}");
    cs_caps_t c;
    cs_set_t s, w;
    char why[256];
    cs_netip_enc_t e = { smart, cap, fn, ab, NULL, loc };
    cs_netip_parse(NULL, NULL, NULL, e0, NULL, cap, 0, &c, &s);
    cs_netip_parse_enc(&e, 0, &c, &s);
    CHECK(c.stream[0].codecs == K_ALL && c.stream[1].codecs == (K_ALL & ~(1u << CS_CODEC_H265PP)) &&
              s.stream[0].codec == CS_CODEC_H265PP && s.stream[1].codec == CS_CODEC_H265,
          "main H.265++ of all five, the sub H.265, no ++ (%#x %#x)", c.stream[0].codecs, c.stream[1].codecs);
    CHECK(c.stream[0].enable == CS_EN_FIXED && c.stream[1].enable == CS_EN_SET && s.stream[0].on && s.stream[1].on &&
              c.stream[0].audio && !s.stream[0].audio, "the main stream stays on, the sub can go off; both have sound");
    CHECK(c.stream[0].fps.max == 25 && c.vbr_fps == 25 && c.power == 62208000, "PAL: 25 fps; the power (%lld)", c.power);
    CHECK(cs_fps_max(&c, &s, 0) == 25 && cs_fps_max(&c, &s, 1) == 25, "both at 25 fit");

    /* The bitrates cameras keep, by their quality. */
    static const struct { const char *res; int w, h, codec, fps, gop, q, kbps; } R[] = {
        { "5M", 2592, 1944, CS_CODEC_H265PP, 20, 2, 4, 3316 }, { "HD1", 800, 448, CS_CODEC_H265, 20, 2, 4, 552 },
        { "HD1", 800, 448, CS_CODEC_H265, 20, 2, 3, 414 },     { "HD1", 800, 448, CS_CODEC_H265, 20, 2, 5, 828 },
        { "1080P", 1920, 1080, CS_CODEC_H265, 25, 2, 4, 2662 },
    };
    for (size_t i = 0; i < sizeof R / sizeof R[0]; ++i) {
        cs_stream_t v = { 1, 0, R[i].codec, { R[i].w, R[i].h, "" }, R[i].fps, 0, CS_RC_VBR, R[i].gop, -1, R[i].q };
        snprintf(v.res.name, sizeof v.res.name, "%s", R[i].res);
        int b = cs_vbr_bitrate(&c, 0, &v);
        CHECK(b == R[i].kbps, "%s quality %d: %d kbit/s (%d)", R[i].res, R[i].q, R[i].kbps, b);
    }

    /* The quality sets the bitrate; what was not touched keeps its own. */
    w = s;
    w.stream[0].quality = 6;
    w.stream[0].bitrate = 9999;
    CHECK(cs_check(&c, &s, CS_PART_ENC, &w, why, sizeof why) > 0 && w.stream[0].bitrate == 5324 &&
              w.stream[1].bitrate == s.stream[1].bitrate, "quality 6: 5324 kbit/s, not the 9999 asked (%d %s)",
          w.stream[0].bitrate, why);
    w = s;
    w.stream[0].codec = CS_CODEC_H265;
    CHECK(cs_check(&c, &s, CS_PART_ENC, &w, why, sizeof why) == 0 && w.stream[0].bitrate == s.stream[0].bitrate,
          "the smart mode alone: the bitrate as it was");
    CHECK(cs_netip_apply_smart(smart, &c, &s, &w) && cs_netip_apply(NULL, NULL, NULL, e0, NULL, &c, &s, &w) == 0 &&
              cJSON_IsFalse(cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(smart, "Smart264V2"), 0), "SmartH264")) &&
              cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(smart, "Smart264PlusV2"), 0), "SmartH264Plus")->valueint == 0,
          "written to the smart modes' object alone");

    /* The sub's sizes under the main one: taken along, or refused if asked for. */
    w = s;
    w.stream[0].res = c.stream[0].res[0];       /* D1: the sub CIF alone */
    CHECK(cs_check(&c, &s, CS_PART_ENC, &w, why, sizeof why) > 0 && w.stream[1].res.w == 352 && strstr(why, "sub resolution"),
          "a D1 main stream takes the sub to CIF, said (%s)", why);
    w = s;
    s.stream[1].res = c.stream[1].res[1];
    w.stream[0].res = c.stream[0].res[0];
    CHECK(cs_check(&c, &s, CS_PART_ENC, &w, why, sizeof why) < 0, "D1 asked for under D1: refused (%s)", why);
    cs_netip_parse(NULL, NULL, NULL, e0, NULL, cap, 0, &c, &s);
    cs_netip_parse_enc(&e, 0, &c, &s);

    /* The power: the stream changed gives way, and off costs nothing. */
    c.power = 1920LL * 1080 * 25 + 720 * 576 * 20;
    w = s;
    w.stream[1].fps = 25;
    CHECK(cs_check(&c, &s, CS_PART_ENC, &w, why, sizeof why) > 0 && w.stream[1].fps == 20 && w.stream[0].fps == 25,
          "the sub at 25: 20, the main as it was (%s)", why);
    w = s;
    w.stream[1].on = 0;
    CHECK(cs_check(&c, &s, CS_PART_ENC, &w, why, sizeof why) == 0 && !w.stream[1].on &&
              cs_differ(&c, CS_PART_ENC, &s, &w) == CS_PART_ENC &&
              cs_netip_apply(NULL, NULL, NULL, e0, NULL, &c, &s, &w) == 1u << 3 &&
              cJSON_IsFalse(cJSON_GetObjectItem(cJSON_GetObjectItem(e0, "ExtraFormat"), "VideoEnable")),
          "the sub switched off (%s)", why);
    w = s;
    w.stream[0].on = 0;
    CHECK(cs_check(&c, &s, CS_PART_ENC, &w, why, sizeof why) == 0 && w.stream[0].on, "the main one of this camera stays on");
    s.stream[1].on = s.stream[1].fps = 0;
    w = s;
    w.stream[1].on = 1;
    cs_enc_fit(&c, &s, &w, 1);
    CHECK(w.stream[1].fps == 20, "switched on with no rate kept: what fits (%d)", w.stream[1].fps);
    w = s;
    w.stream[1].on = 1;
    CHECK(cs_check(&c, &s, CS_PART_ENC, &w, why, sizeof why) >= 0 && w.stream[1].on && w.stream[1].fps == 20,
          "... likewise with nothing but the switch asked for (%d %s)", w.stream[1].fps, why);

    /* What JSON tells the page. */
    cs_info_t i;
    memset(&i, 0, sizeof i);
    i.state = CS_READY;
    i.caps = c;
    i.set = s;
    i.verified = -1;
    cJSON *o = cs_info_json(1, &i);
    char *t = cJSON_PrintUnformatted(o);
    CHECK(t && strstr(t, "\"enabled\":{\"value\":true,\"fixed\":true}") && strstr(t, "\"with_main\":{\"704x576\":[\"352x288\"]") &&
              strstr(t, "\"names\":[\"D1\",\"720P\",\"1080P\"]") && strstr(t, "\"power\":60134400") &&
              strstr(t, "\"rates\":{\"704x576\":[512,768,1024,1536,2048,2560]"), "the rules in JSON: %s", t ? t : "(null)");
    free(t);
    cJSON_Delete(o);

    /* OpenIPC: the main one can go off, no power, the quality from the bitrate. */
    e = (cs_netip_enc_t){ NULL, cap, NULL, NULL, oipc, NULL };
    cs_netip_parse(NULL, NULL, NULL, e0, NULL, cap, 0, &c, &s);
    s.stream[0].quality = 6;
    s.stream[0].bitrate = 4000;
    cs_netip_parse_enc(&e, 0, &c, &s);
    CHECK(c.stream[0].enable == CS_EN_SET && c.power == 0 && s.stream[0].quality == 5 && c.stream[0].codecs == K2,
          "OpenIPC: 4000 kbit/s is quality 5, the main stream can go off (%d)", s.stream[0].quality);
    w = s;
    w.stream[0].on = 0;
    CHECK(cs_check(&c, &s, CS_PART_ENC, &w, why, sizeof why) == 0 && !w.stream[0].on, "... and does");
    /* Over its own limit as it stands: the limit is not one. */
    cJSON_SetValuestring(cJSON_GetArrayItem(cJSON_GetObjectItem(cap, "MaxEncodePowerPerChannel"), 0), "0x00000010");
    e = (cs_netip_enc_t){ NULL, cap, NULL, NULL, NULL, loc };
    cs_netip_parse(NULL, NULL, NULL, e0, NULL, cap, 0, &c, &s);
    cs_netip_parse_enc(&e, 0, &c, &s);
    CHECK(c.power == 0, "a camera over the power it states: none");
    cJSON_Delete(enc); cJSON_Delete(cap); cJSON_Delete(smart); cJSON_Delete(fn); cJSON_Delete(ab); cJSON_Delete(loc); cJSON_Delete(oipc);
}

static void test_netip(void)
{
    cJSON *color = cJSON_Parse(k_color), *param = cJSON_Parse(k_param), *pex = cJSON_Parse(k_paramex),
          *enc = cJSON_Parse(k_encode), *wid = cJSON_Parse(k_widget), *cap = cJSON_Parse(k_enccap);
    CHECK(color && param && pex && enc && wid && cap, "the XM samples parse");
    cJSON *c0 = cJSON_GetArrayItem(color, 0), *p0 = cJSON_GetArrayItem(param, 0), *x0 = cJSON_GetArrayItem(pex, 0),
          *e0 = cJSON_GetArrayItem(enc, 0), *w0 = cJSON_GetArrayItem(wid, 0);
    cs_caps_t c;
    cs_set_t s;
    cs_netip_parse(c0, p0, x0, e0, w0, cap, 0, &c, &s);
    CHECK(cs_parts_offered(&c) == (CS_PART_IMAGE | CS_PART_ENC | CS_PART_OSD), "image, encoding and OSD offered (%u)",
          cs_parts_offered(&c));
    CHECK(s.image.brightness == 50 && c.image.brightness.min == 0 && c.image.brightness.max == 100, "brightness 50 of 0..100");
    CHECK(s.image.sharpness == 12 && c.image.sharpness.max == 15, "Acutance 0x0F08: sharpness (15 + 8) / 2 = %d", s.image.sharpness);
    CHECK(s.image.daynight == CS_DN_AUTO && c.image.daynight == 7, "day/night auto of three");
    CHECK(c.image.mirror && c.image.flip && !c.image.rotate_only && s.image.mirror == 1 && s.image.flip == 0,
          "mirror on, flip off, each its own");
    CHECK(c.image.wdr && s.image.wdr == 0 && s.image.wdr_level == 50, "WDR off, level 50");
    const cs_stream_caps_t *m = &c.stream[0];
    CHECK(m->present && s.stream[0].codec == CS_CODEC_H265 && m->codecs == K2, "main: H.265 of H.264 and H.265");
    CHECK(m->n_res == 3 && !strcmp(m->res[0].name, "D1") && !strcmp(m->res[1].name, "720P") &&
              !strcmp(m->res[2].name, "1080P"), "main: D1, 720P, 1080P (%d)", m->n_res);
    CHECK(s.stream[0].res.w == 1920 && s.stream[0].res.h == 1080 && !strcmp(s.stream[0].res.name, "1080P"), "1080P is 1920x1080");
    CHECK(s.stream[0].fps == 25 && s.stream[0].bitrate == 2662 && s.stream[0].rc == CS_RC_VBR && s.stream[0].gop == 2 &&
              m->gop_secs && s.stream[0].quality == 4 && m->rcs == 3 && s.stream[0].profile == -1 &&
              !m->profiles[0] && !m->profiles[1],
          "main: 25 fps, 2662 kbit/s VBR, GOP 2 s, quality 4, no profile");
    CHECK(c.stream[1].present && c.stream[1].n_res == 2 && s.stream[1].res.w == 704, "sub: D1 of D1 and CIF");
    CHECK(c.osd.name_len > 0 && !strcmp(s.osd.name, "CAM1") && c.osd.name_switch && c.osd.time_switch &&
              c.osd.positions == 15,
          "OSD: name CAM1, both switchable, four corners");
    CHECK(s.osd.title.on && s.osd.title.pos == CS_POS_LR && s.osd.time.pos == CS_POS_UL,
          "the name bottom right, the time top left (%d %d)", s.osd.title.pos, s.osd.time.pos);

    /* Written back: only what changed, in the type it had. */
    cs_set_t w = s;
    w.image.brightness = 60;
    w.image.sharpness = 5;
    w.image.daynight = CS_DN_NIGHT;
    w.image.flip = 1;
    w.image.wdr = 1;
    w.stream[0].codec = CS_CODEC_H264;
    w.stream[0].res = c.stream[0].res[1];
    w.stream[0].bitrate = 4096;
    w.stream[0].rc = CS_RC_CBR;
    snprintf(w.osd.name, sizeof w.osd.name, "Gate");
    w.osd.time.on = 0;
    w.osd.title.pos = CS_POS_UL;
    char why[160];
    CHECK(cs_check(&c, &s, CS_PARTS, &w, why, sizeof why) == 0, "the changes check (%s)", why);
    cJSON *enc_before = cJSON_Duplicate(e0, 1);
    unsigned ch = cs_netip_apply(c0, p0, x0, e0, w0, &c, &s, &w);
    CHECK(ch == 0x1F, "every object changed (%#x)", ch);
    const cJSON *cp = cJSON_GetObjectItem(cJSON_GetArrayItem(c0, 0), "VideoColorParam");
    CHECK(cJSON_GetObjectItem(cp, "Brightness")->valueint == 60 && cJSON_GetObjectItem(cp, "Acutance")->valueint == 0x0505 &&
              cJSON_GetObjectItem(cp, "Whitebalance")->valueint == 128,
          "the first section: brightness 60, Acutance 0x0505, the rest as it was");
    CHECK(!strcmp(cJSON_GetObjectItem(p0, "DayNightColor")->valuestring, "0x00000002") &&
              !strcmp(cJSON_GetObjectItem(p0, "PictureFlip")->valuestring, "0x00000001") &&
              !strcmp(cJSON_GetObjectItem(p0, "PictureMirror")->valuestring, "0x00000001") &&
              cJSON_GetObjectItem(p0, "DncThr")->valueint == 30,
          "Camera.Param: night, flipped, still mirrored, hex strings kept");
    CHECK(cJSON_GetObjectItem(cJSON_GetObjectItem(x0, "BroadTrends"), "AutoGain")->valueint == 1, "WDR on");
    const cJSON *mv = cJSON_GetObjectItem(cJSON_GetObjectItem(e0, "MainFormat"), "Video");
    CHECK(!strcmp(cJSON_GetObjectItem(mv, "Compression")->valuestring, "H.264") &&
              !strcmp(cJSON_GetObjectItem(mv, "Resolution")->valuestring, "720P") &&
              cJSON_GetObjectItem(mv, "BitRate")->valueint == 4096 &&
              !strcmp(cJSON_GetObjectItem(mv, "BitRateControl")->valuestring, "CBR") &&
              cJSON_GetObjectItem(mv, "FPS")->valueint == 25,
          "main: H.264 720P 4096 CBR, its FPS untouched");
    CHECK(cJSON_Compare(cJSON_GetObjectItem(enc_before, "ExtraFormat"), cJSON_GetObjectItem(e0, "ExtraFormat"), 1),
          "the sub-stream untouched");
    const cJSON *ta = cJSON_GetObjectItem(w0, "TimeTitleAttribute"), *ca = cJSON_GetObjectItem(w0, "ChannelTitleAttribute");
    CHECK(!strcmp(cJSON_GetObjectItem(cJSON_GetObjectItem(w0, "ChannelTitle"), "Name")->valuestring, "Gate") &&
              cJSON_IsFalse(cJSON_GetObjectItem(ta, "EncodeBlend")) && cJSON_IsFalse(cJSON_GetObjectItem(ta, "PreviewBlend")) &&
              cJSON_GetArrayItem(cJSON_GetObjectItem(ca, "RelativePos"), 0)->valueint == 128,
          "VideoWidget: Gate, the time hidden, the name top left");
    /* Read again: as written. */
    cs_caps_t c2;
    cs_set_t s2;
    cs_netip_parse(c0, p0, x0, e0, w0, cap, 0, &c2, &s2);
    char d[256];
    CHECK(cs_diff(&c2, CS_PARTS, NULL, &w, &s2, d, sizeof d) == 0, "reads back as written (%s)", d);
    /* Nothing changed: nothing to send. */
    CHECK(cs_netip_apply(c0, p0, x0, e0, w0, &c2, &s2, &s2) == 0, "the same again: no object changed");
    cJSON_Delete(enc_before);

    /* A camera with only some of them (majestic): the rest not offered. */
    cs_netip_parse(NULL, NULL, NULL, e0, NULL, NULL, 0, &c, &s);
    CHECK(cs_parts_offered(&c) == CS_PART_ENC && c.stream[0].codecs == K2 && c.stream[0].n_res == 1,
          "Simplify.Encode alone: encoding only, H.264/H.265, its resolution");
    int wd, ht;
    CHECK(cs_xm_res_size("1080P", &wd, &ht) && wd == 1920 && !cs_xm_res_size("7M", &wd, &ht) &&
              cs_xm_res_size("HD1", &wd, &ht) && wd == 800 && ht == 448 && cs_xm_res_size("VGA", &wd, &ht) && wd == 640 && ht == 480 &&
              !strcmp(cs_xm_res_bit(10), "650TVL") && !strcmp(cs_xm_res_bit(12), "1_3M") &&
              !strcmp(cs_xm_res_bit(14), "1080P") && !strcmp(cs_xm_res_bit(0), "D1") && !cs_xm_res_bit(99)[0],
          "XM's resolution names");
    cJSON_Delete(color);
    cJSON_Delete(param);
    cJSON_Delete(pex);
    cJSON_Delete(enc);
    cJSON_Delete(wid);
    cJSON_Delete(cap);
}

/* Light and parameters, as two real cameras answer them: one with both
 * lights (3, smart), one with a white light only, and OpenIPC's answers. */
static void test_netip_x(void)
{
    static const char P[] =
        "{\"AeSensitivity\": 5, \"ApertureMode\": \"0x00000000\", \"BLCMode\": \"0x00000000\", \"DayNightColor\":"
        " \"0x00000003\", \"Day_nfLevel\": 3, \"DncThr\": 50, \"ElecLevel\": 50, \"EsShutter\": \"0x00000004\","
        " \"ExposureParam\": {\"LeastTime\": \"0x0000000A\", \"Level\": 2, \"MostTime\": \"0x00010000\"},"
        " \"GainParam\": {\"AutoGain\": 1, \"Gain\": 50}, \"IRCUTMode\": 1, \"IrcutSwap\": 0, \"Night_nfLevel\": 5,"
        " \"RejectFlicker\": \"0x00000000\", \"WhiteBalance\": \"0x00000002\"}";
    static const char X[] =
        "{\"AeMeansure\": 0, \"BroadTrends\": {\"AutoGain\": 0, \"Gain\": 10}, \"CorridorMode\": 0, \"Dis\": 0,"
        " \"Ldc\": 0, \"LightRestrainLevel\": 300, \"LowLuxMode\": 1, \"PreventOverExpo\": 0, \"Style\": \"typedefault\"}";
    static const char W[] =
        "{\"Brightness\": 50, \"MoveTrigLight\": {\"Duration\": 60, \"Level\": 3}, \"WorkMode\": \"Intelligent\","
        " \"WorkPeriod\": {\"EHour\": 6, \"EMinute\": 5, \"Enable\": 1, \"SHour\": 18, \"SMinute\": 30}}";
    static const char CAP[] =
        "{\"Speeds\": [\"0x00004E20\", \"0x0000208D\", \"0x00000064\"], \"SupportIntellDoubleLight\": 1,"
        " \"SupportPreventOverExpo\": 1}";
    static const char FN[] =
        "{\"OtherFunction\": {\"SupportCameraWhiteLight\": true, \"SupportCamareStyle\": true}}";
    cs_netip_x_t o = { cJSON_Parse(P), cJSON_Parse(X), cJSON_Parse(W), cJSON_Parse("{\"enable\": false, \"level\": 50}"),
                       cJSON_Parse(CAP), cJSON_Parse(FN) };
    CHECK(o.param && o.paramex && o.white && o.fog && o.cam_cap && o.sysfn, "the light's samples parse");
    cs_caps_t c;
    cs_set_t s;
#define PARSE()                                                              \
    do {                                                                     \
        cs_netip_parse(NULL, o.param, o.paramex, NULL, NULL, NULL, 0, &c, &s); \
        cs_netip_parse_x(&o, &c, &s);                                        \
    } while (0)
    PARSE();
    const int *v = s.x.v;
    CHECK(cs_parts_offered(&c) == (CS_PART_IMAGE | CS_PART_LIGHT | CS_PART_PARAM), "light and params offered (%u)",
          cs_parts_offered(&c));
    CHECK(s.image.daynight == CS_DN_SMART && c.image.daynight == 63, "both lights: smart, of six modes (%d %#x)",
          s.image.daynight, c.image.daynight);
    CHECK(!CS_OFFERED(c.x.r[CS_X_WHITE]) && v[CS_X_WHITE_LEVEL] == 50 && v[CS_X_WHITE_SECS] == 60 &&
              v[CS_X_WHITE_SENS] == 3, "the light's own mode left to day/night; its brightness, 60 s, 3");
    CHECK(v[CS_X_EXPOSURE] == 8333 && v[CS_X_EXP_MIN] == 10 && v[CS_X_EXP_MAX] == 65536 && c.x.n_fixed == 3 &&
              c.x.n_shutters == 5, "exposure: Level 2 is the second of Speeds; the limits as they are");
    CHECK(cs_x_shutter_ok(&c.x, CS_X_EXPOSURE, 0) && !cs_x_shutter_ok(&c.x, CS_X_EXPOSURE, 65536) &&
              cs_x_shutter_ok(&c.x, CS_X_EXP_MAX, 65536) && !cs_x_shutter_ok(&c.x, CS_X_EXP_MAX, 0),
          "automatic for the exposure, 65536 us for its limit only");
    CHECK(v[CS_X_SLOW] == 2 && v[CS_X_WB] == 2 && v[CS_X_IRCUT] == 1 && v[CS_X_STYLE] == 0 && v[CS_X_AGC] == 1,
          "slow shutter 4: medium; white balance outdoor; IR cut auto; the default style");
    CHECK(v[CS_X_HIGHLIGHT] == 300 && c.x.r[CS_X_HIGHLIGHT].max == 300, "a value past the range kept");
    CHECK(!CS_OFFERED(c.x.r[CS_X_CORRIDOR]) && !CS_OFFERED(c.x.r[CS_X_LOW_LIGHT]) && CS_OFFERED(c.x.r[CS_X_OVEREXPOSURE]),
          "what the camera does not say it has: left out");

    cs_set_t w = s;
    unsigned parts = CS_PART_IMAGE | CS_PART_LIGHT | CS_PART_PARAM;
    w.image.daynight = CS_DN_IR;
    w.x.v[CS_X_BACKLIGHT] = 2;
    w.x.v[CS_X_WHITE_SENS] = 9;                 /* past 5 */
    w.x.v[CS_X_EXPOSURE] = 100;
    w.x.v[CS_X_EXP_MAX] = 20000;
    w.x.v[CS_X_SLOW] = 3;
    w.x.v[CS_X_STYLE] = 2;
    w.x.v[CS_X_DEFOG] = 1;
    char why[160];
    CHECK(cs_check(&c, &s, parts, &w, why, sizeof why) == 1 && w.x.v[CS_X_WHITE_SENS] == 5, "the sensitivity cut to 5 (%s)", why);
    CHECK(cs_netip_apply_x(&o, &c, &s, &w) == (1u << 1 | 1u << 2 | 1u << 5 | 1u << 6), "every object changed");
    cs_netip_apply(NULL, o.param, o.paramex, NULL, NULL, &c, &s, &w);
    CHECK(!strcmp(cJSON_GetObjectItem(o.white, "WorkMode")->valuestring, "Close") &&
              !strcmp(cJSON_GetObjectItem(o.param, "DayNightColor")->valuestring, "0x00000005"),
          "infrared only: DayNightColor 5 and the white light closed");
    CHECK(cJSON_GetObjectItem(cJSON_GetObjectItem(o.param, "ExposureParam"), "Level")->valueint == 3 &&
              !strcmp(cJSON_GetObjectItem(o.param, "EsShutter")->valuestring, "0x00000006") &&
              !strcmp(cJSON_GetObjectItem(o.param, "BLCMode")->valuestring, "0x00000002") &&
              !strcmp(cJSON_GetObjectItem(o.paramex, "Style")->valuestring, "type2") &&
              cJSON_IsTrue(cJSON_GetObjectItem(o.fog, "enable")),
          "Level 3, slow shutter 6, backlight 2, type2, defog on, each in the type it had");
    PARSE();
    char d[256];
    CHECK(cs_diff(&c, parts, NULL, &w, &s, d, sizeof d) == 0, "reads back as written (%s)", d);
    CHECK(cs_netip_apply_x(&o, &c, &s, &s) == 0, "the same again: nothing to send");
    w = s;
    w.x.v[CS_X_EXPOSURE] = 12345;
    CHECK(cs_check(&c, &s, parts, &w, why, sizeof why) == -1 && strstr(why, "exposure"), "a time it has not: refused (%s)", why);

    /* As the API has them. */
    cJSON *j = cJSON_Parse("{\"light\": {\"backlight\": \"on\", \"white_light_seconds\": 30}, \"params\": {\"exposure\": 0,"
                           " \"stabilise\": true}}");
    w = s;
    unsigned got;
    CHECK(cs_set_from_json(j, &c, &w, &got, why, sizeof why) == 0 && got == (CS_PART_LIGHT | CS_PART_PARAM) &&
              w.x.v[CS_X_BACKLIGHT] == 1 && w.x.v[CS_X_WHITE_SECS] == 30 && w.x.v[CS_X_EXPOSURE] == 0 && w.x.v[CS_X_DIS] == 1,
          "a PUT's light and params (%s)", why);
    cJSON_Delete(j);
    j = cJSON_Parse("{\"light\": {\"gain\": 5}}");
    CHECK(cs_set_from_json(j, &c, &w, &got, why, sizeof why) == -1, "gain is not the light's (%s)", why);
    cJSON_Delete(j);
    cs_x_caps_t *x = &c.x;
    x->opts[CS_X_WB] = 3;
    w = s;
    w.x.v[CS_X_WB] = 2;
    CHECK(cs_check(&c, &s, parts, &w, why, sizeof why) == 1 || w.x.v[CS_X_WB] == 2, "unchanged stays, offered or not");

    /* What only some have, as the abilities say: the box with both lights
     * wants the plain modes hidden, switches by its own sensitivity or the clock,
     * and has a loudspeaker. */
    {
        cs_netip_x_t b = { cJSON_Parse(P), cJSON_Parse(X), cJSON_Parse(W), NULL,
            cJSON_Parse("{\"SupportIntellDoubleLight\": 1, \"SupManualSwitchDayNight\": 1}"),
            cJSON_Parse("{\"OtherFunction\": {\"SupportDoubleLightBoxCamera\": true, \"SupportHideNormalDLMode\": true,"
                        " \"SupportSoftPhotosensitive\": true, \"SupportSetVolume\": true, \"SpecialNight\": true,"
                        " \"SupportCorridorMode\": true}}"),
            cJSON_Parse("{\"enable\": true}"), cJSON_Parse("{\"LeftVolume\": 70, \"RightVolume\": 40}"), NULL };
        cJSON_AddNumberToObject(b.paramex, "AutomaticAdjustment", 4);
        cJSON *dn = cJSON_AddObjectToObject(b.paramex, "DayNightSwitch");
        cJSON_AddNumberToObject(dn, "SwitchMode", 3);
        cJSON_AddStringToObject(dn, "KeepDayPeriod", "0 07:00:00-18:30:00");
        cs_caps_t bc;
        cs_set_t bs, bw;
#define BPARSE() (cs_netip_parse(NULL, b.param, b.paramex, NULL, NULL, NULL, 0, &bc, &bs), cs_netip_parse_x(&b, &bc, &bs))
        BPARSE();
        const int *y = bs.x.v;
        CHECK(bc.image.daynight == (7u | 1u << CS_DN_SMART | 1u << CS_DN_WHITE | 1u << CS_DN_IR), "the plain modes, hidden or not, and the lights' (%#x)",
              bc.image.daynight);
        CHECK(y[CS_X_DN_SWITCH] == 3 && y[CS_X_DAY_FROM] == 420 && y[CS_X_DAY_TO] == 1110 && y[CS_X_DN_SENS] == 4 &&
                  !CS_OFFERED(bc.x.r[CS_X_DN_LEVEL]) && y[CS_X_SPECIAL_NIGHT] == 1 && y[CS_X_VOLUME] == 70 &&
                  y[CS_X_CORRIDOR] == 0 && bc.x.opts[CS_X_CORRIDOR] == 15 && bc.x.r[CS_X_WHITE_SECS].max == 120,
              "by the clock 7:00..18:30, sensitivity 4 and no threshold, 120 s, volume 70");
        CHECK(!CS_OFFERED(c.x.r[CS_X_DN_SWITCH]) && !CS_OFFERED(c.x.r[CS_X_VOLUME]) && !CS_OFFERED(c.x.r[CS_X_SPECIAL_NIGHT]) &&
                  !CS_OFFERED(c.x.r[CS_X_DAY_FROM]), "a camera that says nothing of them: none");
        bw = bs;
        bw.x.v[CS_X_DAY_TO] = 0;
        bw.x.v[CS_X_VOLUME] = 10;
        bw.x.v[CS_X_CORRIDOR] = 2;
        CHECK(cs_netip_apply_x(&b, &bc, &bs, &bw) == (1u << 2 | 1u << 9), "ParamEx and the volume");
        CHECK(!strcmp(cJSON_GetObjectItem(dn, "KeepDayPeriod")->valuestring, "0 07:00:00-24:00:00") &&
                  cJSON_GetObjectItem(b.volume, "RightVolume")->valueint == 10 &&
                  cJSON_GetObjectItem(b.paramex, "CorridorMode")->valueint == 2, "until midnight: 24:00; both sides alike");
        BPARSE();
        CHECK(cs_diff(&bc, CS_PART_LIGHT | CS_PART_PARAM, NULL, &bw, &bs, d, sizeof d) == 0, "reads back as written (%s)", d);
        /* the plain modes, plates, or the camera's own list */
        cJSON *fn = cJSON_GetObjectItem((cJSON *)b.sysfn, "OtherFunction");
        cJSON_ReplaceItemInObject(fn, "SupportHideNormalDLMode", cJSON_CreateBool(0));
        cJSON_ReplaceItemInObject(fn, "SupportSoftPhotosensitive", cJSON_CreateBool(0));
        cJSON_AddBoolToObject(fn, "SupportPlateDetect", 1);
        BPARSE();
        CHECK(bc.image.daynight == (7u | 1u << CS_DN_SMART | 1u << CS_DN_PLATE), "plain, smart and plates (%#x)", bc.image.daynight);
        b.dn_modes = cJSON_Parse("[{\"value\": 1}, {\"value\": 4}, {\"value\": 77}]");
        BPARSE();
        CHECK(bc.image.daynight == (7u | 1u << CS_DN_WHITE | 1u << CS_DN_SMART), "its own list, the plain ones and the one it is in (%#x)",
              bc.image.daynight);
        cJSON_ReplaceItemInObject(dn, "KeepDayPeriod", cJSON_CreateString("whenever"));
        BPARSE();
        CHECK(!CS_OFFERED(bc.x.r[CS_X_DAY_FROM]) && CS_OFFERED(bc.x.r[CS_X_DN_SWITCH]), "hours it does not say: not offered");
#undef BPARSE
        cJSON_Delete(b.param);
        cJSON_Delete(b.paramex);
        cJSON_Delete(b.white);
        cJSON_Delete((cJSON *)b.cam_cap);
        cJSON_Delete((cJSON *)b.sysfn);
        cJSON_Delete(b.night);
        cJSON_Delete(b.volume);
        cJSON_Delete((cJSON *)b.dn_modes);
    }

    /* A white light alone: its own mode, and a timer. */
    cJSON_Delete((cJSON *)o.cam_cap);
    o.cam_cap = cJSON_Parse("{\"Speeds\": [\"0x00004E20\"]}");
    cJSON_ReplaceItemInObject(o.param, "DayNightColor", cJSON_CreateString("0x00000000"));
    PARSE();
    CHECK(c.image.daynight == 7 && v[CS_X_WHITE] == 3 && v[CS_X_WHITE_FROM] == 18 * 60 + 30 && v[CS_X_WHITE_TO] == 365,
          "one light: day/night of three; the light off, 18:30..06:05");
    w = s;
    w.x.v[CS_X_WHITE] = 2;
    w.x.v[CS_X_WHITE_TO] = 7 * 60;
    CHECK(cs_netip_apply_x(&o, &c, &s, &w) == 1u << 5 &&
              !strcmp(cJSON_GetObjectItem(o.white, "WorkMode")->valuestring, "Timing") &&
              cJSON_GetObjectItem(cJSON_GetObjectItem(o.white, "WorkPeriod"), "EHour")->valueint == 7 &&
              cJSON_GetObjectItem(cJSON_GetObjectItem(o.white, "WorkPeriod"), "EMinute")->valueint == 0,
          "the timer, to 07:00");
    /* No Brightness (OpenIPC): no light to set. */
    cJSON_DeleteItemFromObject(o.white, "Brightness");
    PARSE();
    CHECK(!CS_OFFERED(c.x.r[CS_X_WHITE]) && !CS_OFFERED(c.x.r[CS_X_WHITE_SECS]), "a light with no brightness: none");
#undef PARSE
    cJSON_Delete(o.param);
    cJSON_Delete(o.paramex);
    cJSON_Delete(o.white);
    cJSON_Delete(o.fog);
    cJSON_Delete((cJSON *)o.cam_cap);
    cJSON_Delete((cJSON *)o.sysfn);
}

/* ---- the camera's information, log and updates (cam_maint.h) ---- */

static int g_want_lines;

static int fm_info(const cs_camera_t *cam, const volatile int *quit, cm_info_t *out, char *err, size_t cap)
{
    (void)cam, (void)quit, (void)out;
    snprintf(err, cap, "no session");
    return -1;
}

static int fm_log(const cs_camera_t *cam, const volatile int *quit, const char *from, const char *to,
                  int (*line)(void *u, const cm_log_t *l), void *u, char *err, size_t cap)
{
    (void)cam, (void)quit, (void)from, (void)to, (void)err, (void)cap;
    for (int i = 0; i < g_want_lines; ++i) {
        cm_log_t l;
        memset(&l, 0, sizeof l);
        snprintf(l.text, sizeof l.text, "%d", i);
        line(u, &l);
    }
    return 0;
}

static int g_defaults;
static int fm_defaults(const cs_camera_t *cam, const volatile int *quit, char *err, size_t cap)
{
    (void)cam, (void)quit;
    snprintf(err, cap, "%s", g_defaults++ ? "" : "the camera cannot restore its defaults");
    return g_defaults > 1 ? 0 : -1;
}

static const cm_ops_t k_fm = { "netip", fm_info, fm_log, NULL, NULL, fm_defaults };

static void test_maint(void)
{
    cJSON *si = cJSON_Parse("{\"HardWare\": \"HW\", \"DeviceModel\": \"HW\", \"SoftWareVersion\": \"V1\", \"BuildTime\":"
                            " \"2026-05-25 14:45:45\", \"SerialNo\": \"ab\\u0001c\", \"DeviceRunTime\": \"0x00000010\"}");
    cm_info_t i;
    memset(&i, 0, sizeof i);
    cm_netip_sysinfo(si, &i);
    CHECK(!i.model[0] && !strcmp(i.hardware, "HW") && !strcmp(i.serial, "abc") && i.run_min == 16,
          "SystemInfo: the model said twice once, control characters gone, 16 minutes");
    cJSON_Delete(si);
    cJSON *e = cJSON_Parse("{\"Data\": \": started\", \"Position\": 7, \"Time\": \"2026-12-26 15:49:48\", \"Type\":"
                           " \"Message\", \"User\": \"System\"}");
    cm_log_t l;
    int pos = 0;
    CHECK(cm_netip_log_line(e, &l, &pos) == 0 && pos == 7 && !strcmp(l.text, "started") && !strcmp(l.type, "Message"),
          "a log line");
    cJSON_Delete(e);
    static const struct { const char *j; int rc, newer; } VER[] = {
        { "{\"Ret\": 109}", 0, 0 }, { "{\"Ret\": 607}", -1, 0 }, { "{\"Ret\": 100}", 0, 0 },
        { "{\"Ret\": 100, \"OPVersionRep\": {\"FileVer\": \"V2\", \"FileSize\": -5, \"ChangeLog\": \"a\\nb\"}}", 0, 1 },
    };
    for (size_t k = 0; k < sizeof VER / sizeof VER[0]; ++k) {
        cJSON *d = cJSON_Parse(VER[k].j);
        cm_update_t u;
        char err[160] = "";
        CHECK(cm_netip_version(d, &u, err, sizeof err) == VER[k].rc && u.newer == VER[k].newer && u.size == 0 &&
                  (!u.newer || !strcmp(u.notes, "a b")), "%s: %d (%s)", VER[k].j, VER[k].newer, err);
        cJSON_Delete(d);
    }

    cs_camera_t cam[2];
    memset(cam, 0, sizeof cam);
    snprintf(cam[0].addr.protocol, sizeof cam[0].addr.protocol, "rtsp");
    snprintf(cam[0].addr.host, sizeof cam[0].addr.host, "192.0.2.1");
    cam[0].enabled = 1;
    cs_apply(cam, 2);
    cm_set_ops_for_tests(&k_fm);
    char err[160];
    CHECK(cm_info(0, &i, err, sizeof err) == -1 && strstr(err, "this camera's protocol"), "added over RTSP: not asked in another protocol (%s)", err);
    snprintf(cam[0].addr.protocol, sizeof cam[0].addr.protocol, "netip");
    cs_apply(cam, 2);
    CHECK(cm_info(0, &i, err, sizeof err) == -1 && !strcmp(err, "no session"), "one that does not answer (%s)", err);
    CHECK(cm_info(1, &i, err, sizeof err) == -1 && strstr(err, "no camera"), "an empty channel (%s)", err);
    static const int N[] = { 0, 1, 4, 5, 6, 9, 10, 13 };
    for (size_t k = 0; k < sizeof N / sizeof N[0]; ++k) {
        cm_log_t out[5];
        int n = -1, ok = 1;
        g_want_lines = N[k];
        int rc = cm_log(0, 1, out, 5, &n, err, sizeof err);
        int want = N[k] < 5 ? N[k] : 5;
        for (int m = 0; m < n && m < 5; ++m) ok &= atoi(out[m].text) == N[k] - 1 - m;
        CHECK(rc == 0 && n == want && ok, "%d lines, 5 kept: the newest first (%d)", N[k], n);
    }
    cs_info_t *in = calloc(1, sizeof *in);
    cs_poll(0, in);
    unsigned gen = in->gen;
    CHECK(cm_defaults(0, err, sizeof err) == -1 && strstr(err, "cannot restore") && (cs_poll(0, in), in->gen == gen),
          "its defaults refused: what was read still counts (%s)", err);
    CHECK(cm_defaults(0, err, sizeof err) == 0 && (cs_poll(0, in), in->gen != gen) && in->state == CS_IDLE,
          "its defaults again: what was read counts no more");
    free(in);
    /* The screen's worker. */
    g_want_lines = 3;
    cm_result_t *r = calloc(1, sizeof *r);
    unsigned id = cm_request(0, CM_LOG, 1);
    for (int k = 0; k < 200 && (cm_poll(r), r->state == CM_BUSY); ++k) sleep_ms(10);
    cm_log_t two[2];
    CHECK(id && r->id == id && r->state == CM_DONE && r->n_log == 3 && cm_poll_log(1, two, 2) == 2 &&
              !strcmp(two[1].text, "0"), "asked for by the screen: three lines");
    cm_forget();
    cm_poll(r);
    CHECK(r->state == CM_IDLE && cm_poll_log(0, two, 2) == 0, "forgotten");
    free(r);
    cm_shutdown();
    cm_set_ops_for_tests(NULL);
    cs_apply(NULL, 0);
}

/* The parts every camera has: what these have and no more. */
#define P3 (CS_PART_IMAGE | CS_PART_ENC | CS_PART_OSD)

/* ---- ONVIF --------------------------------------------------------------------------------------- */

static const char k_img[] =
    "<timg:GetImagingSettingsResponse><timg:ImagingSettings><tt:BacklightCompensation><tt:Mode>OFF</tt:Mode>"
    "</tt:BacklightCompensation><tt:Brightness>50</tt:Brightness><tt:ColorSaturation>60.000000</tt:ColorSaturation>"
    "<tt:Contrast>45</tt:Contrast><tt:Exposure><tt:Mode>AUTO</tt:Mode><tt:MinGain>0</tt:MinGain></tt:Exposure>"
    "<tt:IrCutFilter>AUTO</tt:IrCutFilter><tt:Sharpness>3</tt:Sharpness><tt:WideDynamicRange><tt:Mode>ON</tt:Mode>"
    "<tt:Level>70</tt:Level></tt:WideDynamicRange></timg:ImagingSettings></timg:GetImagingSettingsResponse>";
static const char k_imgopt[] =
    "<timg:GetOptionsResponse><timg:ImagingOptions><tt:BacklightCompensation><tt:Mode>OFF</tt:Mode>"
    "<tt:Level><tt:Min>0</tt:Min><tt:Max>15</tt:Max></tt:Level></tt:BacklightCompensation>"
    "<tt:Brightness><tt:Min>0</tt:Min><tt:Max>100</tt:Max></tt:Brightness><tt:ColorSaturation><tt:Min>0</tt:Min>"
    "<tt:Max>100</tt:Max></tt:ColorSaturation><tt:Contrast><tt:Min>0</tt:Min><tt:Max>100</tt:Max></tt:Contrast>"
    "<tt:IrCutFilterModes>ON</tt:IrCutFilterModes><tt:IrCutFilterModes>OFF</tt:IrCutFilterModes>"
    "<tt:IrCutFilterModes>AUTO</tt:IrCutFilterModes><tt:Sharpness><tt:Min>0</tt:Min><tt:Max>10</tt:Max></tt:Sharpness>"
    "<tt:WideDynamicRange><tt:Mode>OFF</tt:Mode><tt:Mode>ON</tt:Mode><tt:Level><tt:Min>0</tt:Min><tt:Max>100</tt:Max>"
    "</tt:Level></tt:WideDynamicRange></timg:ImagingOptions></timg:GetOptionsResponse>";
static const char k_venc[] =
    "<trt:GetVideoEncoderConfigurationResponse><trt:Configuration token=\"VEC_1\"><tt:Name>main</tt:Name>"
    "<tt:UseCount>1</tt:UseCount><tt:Encoding>H264</tt:Encoding><tt:Resolution><tt:Width>1920</tt:Width>"
    "<tt:Height>1080</tt:Height></tt:Resolution><tt:Quality>4</tt:Quality><tt:RateControl><tt:FrameRateLimit>25"
    "</tt:FrameRateLimit><tt:EncodingInterval>1</tt:EncodingInterval><tt:BitrateLimit>4096</tt:BitrateLimit>"
    "</tt:RateControl><tt:H264><tt:GovLength>50</tt:GovLength><tt:H264Profile>Main</tt:H264Profile></tt:H264>"
    "<tt:Multicast><tt:Address><tt:Type>IPv4</tt:Type><tt:IPv4Address>0.0.0.0</tt:IPv4Address></tt:Address>"
    "<tt:Port>0</tt:Port><tt:TTL>1</tt:TTL><tt:AutoStart>false</tt:AutoStart></tt:Multicast>"
    "<tt:SessionTimeout>PT60S</tt:SessionTimeout></trt:Configuration></trt:GetVideoEncoderConfigurationResponse>";
static const char k_vencopt[] =
    "<trt:GetVideoEncoderConfigurationOptionsResponse><trt:Options><tt:QualityRange><tt:Min>1</tt:Min><tt:Max>6</tt:Max>"
    "</tt:QualityRange><tt:JPEG><tt:ResolutionsAvailable><tt:Width>352</tt:Width><tt:Height>288</tt:Height>"
    "</tt:ResolutionsAvailable></tt:JPEG><tt:H264><tt:ResolutionsAvailable><tt:Width>1920</tt:Width><tt:Height>1080"
    "</tt:Height></tt:ResolutionsAvailable><tt:ResolutionsAvailable><tt:Width>1280</tt:Width><tt:Height>720</tt:Height>"
    "</tt:ResolutionsAvailable><tt:GovLengthRange><tt:Min>1</tt:Min><tt:Max>150</tt:Max></tt:GovLengthRange>"
    "<tt:FrameRateRange><tt:Min>1</tt:Min><tt:Max>25</tt:Max></tt:FrameRateRange><tt:EncodingIntervalRange><tt:Min>1"
    "</tt:Min><tt:Max>1</tt:Max></tt:EncodingIntervalRange><tt:H264ProfilesSupported>Baseline</tt:H264ProfilesSupported>"
    "<tt:H264ProfilesSupported>Main</tt:H264ProfilesSupported><tt:H264ProfilesSupported>High</tt:H264ProfilesSupported>"
    "</tt:H264><tt:Extension><tt:H264><tt:BitrateRange><tt:Min>64</tt:Min><tt:Max>8192</tt:Max></tt:BitrateRange>"
    "</tt:H264></tt:Extension></trt:Options></trt:GetVideoEncoderConfigurationOptionsResponse>";
static const char k_venc2[] =
    "<tr2:GetVideoEncoderConfigurationsResponse><tr2:Configurations token=\"VEC_1\" GovLength=\"50\" Profile=\"Main\">"
    "<tt:Name>main</tt:Name><tt:UseCount>1</tt:UseCount><tt:Encoding>H265</tt:Encoding><tt:Resolution><tt:Width>2560"
    "</tt:Width><tt:Height>1440</tt:Height></tt:Resolution><tt:RateControl ConstantBitRate=\"true\"><tt:FrameRateLimit>"
    "20</tt:FrameRateLimit><tt:BitrateLimit>3072</tt:BitrateLimit></tt:RateControl><tt:Quality>5</tt:Quality>"
    "</tr2:Configurations></tr2:GetVideoEncoderConfigurationsResponse>";
static const char k_venc2opt[] =
    "<tr2:GetVideoEncoderConfigurationOptionsResponse>"
    "<tr2:Options GovLengthRange=\"1 100\" FrameRatesSupported=\"25 20 15 10 5\" ProfilesSupported=\"Baseline Main High\""
    " ConstantBitRateSupported=\"true\"><tt:Encoding>H264</tt:Encoding><tt:QualityRange><tt:Min>0</tt:Min><tt:Max>10"
    "</tt:Max></tt:QualityRange><tt:ResolutionsAvailable><tt:Width>1920</tt:Width><tt:Height>1080</tt:Height>"
    "</tt:ResolutionsAvailable><tt:BitrateRange><tt:Min>128</tt:Min><tt:Max>8192</tt:Max></tt:BitrateRange></tr2:Options>"
    "<tr2:Options GovLengthRange=\"1 200\" FrameRatesSupported=\"25 20 15 10 5\" ProfilesSupported=\"Main\""
    " ConstantBitRateSupported=\"true\"><tt:Encoding>H265</tt:Encoding><tt:QualityRange><tt:Min>0</tt:Min><tt:Max>10"
    "</tt:Max></tt:QualityRange><tt:ResolutionsAvailable><tt:Width>2560</tt:Width><tt:Height>1440</tt:Height>"
    "</tt:ResolutionsAvailable><tt:ResolutionsAvailable><tt:Width>1920</tt:Width><tt:Height>1080</tt:Height>"
    "</tt:ResolutionsAvailable><tt:BitrateRange><tt:Min>128</tt:Min><tt:Max>16384</tt:Max></tt:BitrateRange></tr2:Options>"
    "</tr2:GetVideoEncoderConfigurationOptionsResponse>";
static const char k_osds[] =
    "<trt:GetOSDsResponse><trt:OSDs token=\"OSD_T\"><tt:VideoSourceConfigurationToken>VSC_1"
    "</tt:VideoSourceConfigurationToken><tt:Type>Text</tt:Type><tt:Position><tt:Type>UpperRight</tt:Type></tt:Position>"
    "<tt:TextString><tt:Type>DateAndTime</tt:Type><tt:DateFormat>yyyy-MM-dd</tt:DateFormat></tt:TextString></trt:OSDs>"
    "<trt:OSDs token=\"OSD_N\"><tt:VideoSourceConfigurationToken>VSC_1</tt:VideoSourceConfigurationToken>"
    "<tt:Type>Text</tt:Type><tt:Position><tt:Type>Custom</tt:Type><tt:Pos x=\"-0.5\" y=\"0.5\"/></tt:Position>"
    "<tt:TextString><tt:Type>Plain</tt:Type><tt:PlainText>Yard &amp; gate</tt:PlainText></tt:TextString></trt:OSDs>"
    "</trt:GetOSDsResponse>";
static const char k_osdopt[] =
    "<trt:GetOSDOptionsResponse><trt:OSDOptions><tt:MaximumNumberOfOSDs Total=\"4\" PlainText=\"2\" DateAndTime=\"1\"/>"
    "<tt:Type>Text</tt:Type><tt:PositionOption>UpperLeft</tt:PositionOption><tt:PositionOption>UpperRight"
    "</tt:PositionOption><tt:PositionOption>LowerLeft</tt:PositionOption><tt:PositionOption>LowerRight"
    "</tt:PositionOption><tt:PositionOption>Custom</tt:PositionOption><tt:TextOption><tt:Type>Plain</tt:Type>"
    "<tt:Type>DateAndTime</tt:Type></tt:TextOption></trt:OSDOptions></trt:GetOSDOptionsResponse>";

static void test_onvif_texts(void)
{
    cs_texts_caps_t c = { 0 };
    cs_texts_t v;
    memset(&v, 0, sizeof v);
    cs_onvif_texts(k_osds, strlen(k_osds), k_osdopt, strlen(k_osdopt), &c, &v);
    CHECK(c.max == 1 && c.len == CS_NAME_MAX - 1 && c.positions == 15 && !v.t[0].s[0],
          "two plain texts, the first of them the name: one line, none yet (%d)", c.max);
    static const char two[] =
        "<r><trt:OSDs token=\"A\"><tt:TextString><tt:Type>Plain</tt:Type><tt:PlainText>Name</tt:PlainText></tt:TextString>"
        "</trt:OSDs><trt:OSDs token=\"B\"><tt:Position><tt:Type>LowerLeft</tt:Type></tt:Position><tt:TextString>"
        "<tt:Type>Plain</tt:Type><tt:PlainText>Dock &lt;3&gt;</tt:PlainText></tt:TextString></trt:OSDs></r>";
    memset(&c, 0, sizeof c);
    cs_onvif_texts(two, strlen(two), k_osdopt, strlen(k_osdopt), &c, &v);
    CHECK(c.max == 1 && !strcmp(v.t[0].s, "Dock <3>") && v.t[0].pos == CS_POS_LL, "the text after the name (%s)", v.t[0].s);
    memset(&c, 0, sizeof c);
    cs_onvif_texts("<r></r>", 7, k_osdopt, strlen(k_osdopt), &c, &v);
    CHECK(!c.max, "no name: a new text would be read as it, none offered");
    memset(&c, 0, sizeof c);
    static const char none[] = "<o><tt:TextOption><tt:Type>Plain</tt:Type></tt:TextOption></o>";
    cs_onvif_texts(k_osds, strlen(k_osds), none, strlen(none), &c, &v);
    CHECK(!c.max, "it does not say how many: none");

    /* By coordinates alone, as three cameras answered: the corners all the same. */
    static const char xyopt[] =
        "<o><tt:MaximumNumberOfOSDs Total=\"3\" Image=\"0\" PlainText=\"2\" DateAndTime=\"1\"/><tt:PositionOption>Custom"
        "</tt:PositionOption><tt:TextOption><tt:Type>Plain</tt:Type><tt:Type>DateAndTime</tt:Type></tt:TextOption></o>";
    static const char xy[] =
        "<r><trt:OSDs token=\"OSDTIME\"><tt:Position><tt:Type>Custom</tt:Type><tt:Pos x=\"0.298584\" y=\"0.914062\"></tt:Pos>"
        "</tt:Position><tt:TextString><tt:Type>DateAndTime</tt:Type></tt:TextString></trt:OSDs><trt:OSDs token=\"OSDCHN\">"
        "<tt:Position><tt:Type>Custom</tt:Type><tt:Pos x=\"-0.963867\" y=\"-0.833740\"></tt:Pos></tt:Position><tt:TextString>"
        "<tt:Type>Plain</tt:Type><tt:PlainText>IPC</tt:PlainText></tt:TextString></trt:OSDs><trt:OSDs token=\"X\"><tt:Position>"
        "<tt:Type>Custom</tt:Type><tt:Pos x=\"0\" y=\"0\"></tt:Pos></tt:Position><tt:TextString><tt:Type>Plain</tt:Type>"
        "<tt:PlainText>Mid</tt:PlainText></tt:TextString></trt:OSDs></r>";
    cs_osd_caps_t oc = { 0 };
    cs_osd_t o;
    memset(&o, 0, sizeof o);
    memset(&c, 0, sizeof c);
    cs_onvif_osd(xy, strlen(xy), xyopt, strlen(xyopt), &oc, &o);
    cs_onvif_texts(xy, strlen(xy), xyopt, strlen(xyopt), &c, &v);
    CHECK(oc.positions == 15 && o.time.pos == CS_POS_UR && o.title.pos == CS_POS_LL && c.positions == 15 &&
              v.t[0].pos == CS_POS_CUSTOM, "coordinates: the time top right, the name bottom left, one in the middle as it is");
}

static void test_areas(void)
{
    cJSON *w = cJSON_Parse("{\"Covers\": [{\"BackColor\": \"0x80000000\", \"EncodeBlend\": true, \"PreviewBlend\": true, "
                           "\"RelativePos\": [0, 0, 4096, 8191]}, {\"EncodeBlend\": false, \"RelativePos\": [1024, 1024, 2048,"
                           " 2048]}, {\"EncodeBlend\": false, \"RelativePos\": [1024, 1024, 2048, 2048]}], \"CoversNum\": 0}");
    cJSON *b2 = cJSON_Parse("{\"BlindCoverNum\": 2}"), *b1 = cJSON_Parse("{\"BlindCoverNum\": 1}");
    cJSON *ipc = cJSON_Parse("{\"HardWare\": \"OpenIPC\"}");
    cJSON *roi = cJSON_Parse("{\"ROINum\": 0, \"ROIList\": [{\"Enable\": false}]}"), *rc = cJSON_Parse("{\"RegionNum\": 3}");
    cs_caps_t c;
    cs_set_t s, back;
    cs_netip_areas_t o = { w, roi, b2, rc, NULL };
    cs_caps_none(&c);
    cs_set_none(&s);
    cs_netip_parse_areas(&o, &c, &s);
    CHECK(c.masks.max == 2 && s.masks.n == 1 && s.masks.a[0].w == 5000 && s.masks.a[0].h == CS_COORD,
          "masks: as many as it draws, not as it lists; the one on (%d, %d)", c.masks.max, s.masks.a[0].w);
    CHECK(c.roi.max == 3 && c.roi.level.max == 5 && s.roi.n == 0, "three regions, levels 0..5, none on");
    CHECK((cs_parts_offered(&c) & (CS_PART_MASKS | CS_PART_ROI)) == (CS_PART_MASKS | CS_PART_ROI), "both offered");
    char why[160] = "";
    cs_set_t t = s;
    t.masks.n = 2;
    t.masks.a[0] = (cs_area_t){ 1234, 2345, 3333, 777, 9 };
    t.masks.a[1] = (cs_area_t){ 9990, 9990, 5, 5, 0 };
    t.roi.n = 2;
    t.roi.a[0] = (cs_area_t){ 0, 0, 5000, 5000, 9 };
    t.roi.a[1] = (cs_area_t){ 5000, 5000, 5000, 5000, 2 };
    CHECK(cs_check(&c, &s, CS_PART_MASKS | CS_PART_ROI, &t, why, sizeof why) == 1 && t.masks.a[1].x == CS_COORD - CS_AREA_MIN &&
              t.masks.a[1].w == CS_AREA_MIN && t.masks.a[0].level == 0 && t.roi.a[0].level == 5,
          "a speck made the least there is, inside the picture; a level in range (%s)", why);
    CHECK(cs_netip_apply_areas(&o, &c, &s, &t) == (1u << 4 | 1u << 10), "both objects");
    const cJSON *cv = cJSON_GetObjectItem(w, "Covers"), *it = cJSON_GetArrayItem(cv, 1);
    CHECK(cJSON_IsTrue(cJSON_GetObjectItem(it, "EncodeBlend")) && cJSON_IsFalse(cJSON_GetObjectItem(cJSON_GetArrayItem(cv, 2), "EncodeBlend")) &&
              cJSON_GetArraySize(cv) == 3 && !strcmp(cJSON_GetObjectItem(cJSON_GetArrayItem(cv, 0), "BackColor")->valuestring, "0x80000000") &&
              cJSON_GetObjectItem(w, "CoversNum")->valueint == 0, "the rest of it as it was");
    CHECK(cJSON_GetArraySize(cJSON_GetObjectItem(roi, "ROIList")) == 2 && cJSON_GetObjectItem(roi, "ROINum")->valueint == 3, "a region added");
    cs_set_none(&back);
    cs_netip_parse_areas(&o, &c, &back);
    char d[256];
    CHECK(cs_diff(&c, CS_PART_MASKS | CS_PART_ROI, &s, &t, &back, d, sizeof d) == 0 && back.masks.n == 2 && back.roi.a[1].level == 2 &&
              abs(back.masks.a[0].x - 1234) <= 1 && abs(back.masks.a[1].w - CS_AREA_MIN) <= 1,
          "reads back as written, to its own step (%s)", d);
    ++t.masks.a[0].x;
    CHECK(cs_differ(&c, CS_PART_MASKS | CS_PART_ROI, &t, &back) & CS_PART_MASKS, "a change of one unit is a change");
    --t.masks.a[0].x;
    t.masks.n = 0;
    CHECK(cs_check(&c, &back, CS_PART_MASKS, &t, why, sizeof why) >= 0 && cs_netip_apply_areas(&o, &c, &back, &t) == 1u << 4 &&
              cJSON_IsFalse(cJSON_GetObjectItem(cJSON_GetArrayItem(cv, 0), "EncodeBlend")), "none: every one off");
    t.masks.n = 3;
    CHECK(cs_check(&c, &back, CS_PART_MASKS, &t, why, sizeof why) == -1 && strstr(why, "at most 2"), "three of two: refused (%s)", why);
    /* OpenIPC lists masks it does not draw. */
    o.blind = b1;
    o.sysinfo = ipc;
    o.roi_cap = NULL;
    cs_caps_none(&c);
    cs_set_none(&s);
    cs_netip_parse_areas(&o, &c, &s);
    CHECK(!c.masks.max && !s.masks.n && !c.roi.max, "OpenIPC's one mask: not offered; no region ability: none");
    o.blind = NULL;
    cs_netip_parse_areas(&o, &c, &s);
    CHECK(!c.masks.max, "it does not say how many: none");

    /* The API's. */
    static const struct { const char *j; int ok; } J[] = {
        { "{\"masks\": {\"areas\": [{\"x\": 0.1, \"y\": 0.2, \"width\": 0.3, \"height\": 0.4}]}}", 1 },
        { "{\"masks\": {\"areas\": []}}", 1 },
        { "{\"masks\": {}}", 0 },
        { "{\"masks\": {\"areas\": [{\"x\": 1.1, \"y\": 0, \"width\": 1, \"height\": 1}]}}", 0 },
        { "{\"masks\": {\"areas\": [7]}}", 0 },
        { "{\"roi\": {\"areas\": [{\"x\": 0, \"y\": 0, \"width\": 1, \"height\": 1, \"level\": \"high\"}]}}", 0 },
        { "{\"masks\": {\"areas\": [{},{},{},{},{},{},{},{},{}]}}", 0 },
        { "{\"masks\": {\"max\": 3}}", 0 },
        { "{\"texts\": {\"lines\": [{\"text\": \"Dock\", \"position\": \"top_right\"}, {\"text\": \"\"}]}}", 1 },
        { "{\"texts\": {\"lines\": [{\"position\": \"top_right\"}]}}", 0 },
        { "{\"texts\": {\"lines\": [{\"text\": \"x\", \"position\": \"middle\"}]}}", 0 },
    };
    for (size_t i = 0; i < sizeof J / sizeof J[0]; ++i) {
        cJSON *p = cJSON_Parse(J[i].j);
        unsigned parts = 0;
        cs_set_none(&s);
        why[0] = 0;
        int r = cs_set_from_json(p, &c, &s, &parts, why, sizeof why);
        CHECK((r == 0) == J[i].ok && (r == 0) == !why[0] && (r || parts), "%s: %s", J[i].j, r ? why : "taken");
        if (!i) CHECK(s.masks.n == 1 && s.masks.a[0].x == 1000 && s.masks.a[0].h == 4000, "0..1 as 0..10000");
        cJSON_Delete(p);
    }
    /* Texts: the empty ones out, the others together. */
    cs_caps_none(&c);
    cs_set_none(&s);
    c.texts = (cs_texts_caps_t){ 2, 20, 1u << CS_POS_UR | 1u << CS_POS_LL };
    t = s;
    snprintf(t.texts.t[1].s, sizeof t.texts.t[1].s, "Dock");
    t.texts.t[1].pos = -1;
    CHECK(cs_check(&c, &s, CS_PART_TEXTS, &t, why, sizeof why) == 0 && !strcmp(t.texts.t[0].s, "Dock") && !t.texts.t[1].s[0] &&
              t.texts.t[0].pos == CS_POS_UR, "an empty line before it: gone (%s)", why);
    snprintf(t.texts.t[0].s, sizeof t.texts.t[0].s, "%030d", 1);
    CHECK(cs_check(&c, &s, CS_PART_TEXTS, &t, why, sizeof why) == -1, "too long: refused (%s)", why);
    t = s;
    snprintf(t.texts.t[0].s, sizeof t.texts.t[0].s, "A");
    t.texts.t[0].pos = CS_POS_LR;
    CHECK(cs_check(&c, &s, CS_PART_TEXTS, &t, why, sizeof why) == -1, "a corner it does not offer: refused (%s)", why);
    cJSON_Delete(w);
    cJSON_Delete(b1);
    cJSON_Delete(b2);
    cJSON_Delete(ipc);
    cJSON_Delete(roi);
    cJSON_Delete(rc);
}

static void test_onvif(void)
{
    cs_caps_t c;
    cs_set_t s;
    cs_caps_none(&c);
    cs_set_none(&s);
    cs_onvif_imaging(k_img, strlen(k_img), k_imgopt, strlen(k_imgopt), &c.image, &s.image);
    CHECK(s.image.brightness == 50 && s.image.saturation == 60 && s.image.contrast == 45 && s.image.sharpness == 3 &&
              c.image.sharpness.max == 10 && !CS_OFFERED(c.image.hue),
          "Imaging: brightness, saturation, contrast, sharpness 0..10; no hue");
    CHECK(c.image.daynight == 7 && s.image.daynight == CS_DN_AUTO, "IrCutFilter AUTO of ON, OFF, AUTO");
    CHECK(c.image.wdr && s.image.wdr == 1 && s.image.wdr_level == 70 && c.image.wdr_level.max == 100, "WDR on, level 70");
    cs_image_t w = s.image;
    w.brightness = 70;
    w.daynight = CS_DN_NIGHT;
    w.wdr = 0;
    char b[2048];
    CHECK(cs_onvif_imaging_body(&c.image, &s.image, &w, b, sizeof b) == 0 &&
              !strcmp(b, "<tt:Brightness>70</tt:Brightness><tt:IrCutFilter>OFF</tt:IrCutFilter><tt:WideDynamicRange>"
                         "<tt:Mode>OFF</tt:Mode><tt:Level>70</tt:Level></tt:WideDynamicRange>"),
          "SetImagingSettings: only what changed (%s)", b);
    CHECK(cs_onvif_imaging_body(&c.image, &s.image, &s.image, b, sizeof b) == 0 && !b[0], "nothing changed: empty");

    cs_onvif_venc(k_venc, strlen(k_venc), k_vencopt, strlen(k_vencopt), &c.stream[0], &s.stream[0]);
    const cs_stream_caps_t *m = &c.stream[0];
    CHECK(m->present && m->codecs == 1 && s.stream[0].codec == CS_CODEC_H264, "Media: H.264 only");
    CHECK(m->n_res == 2 && m->res[0].w == 1920 && m->res[1].h == 720, "Media: H.264's resolutions, not JPEG's (%d)", m->n_res);
    CHECK(s.stream[0].fps == 25 && s.stream[0].bitrate == 4096 && s.stream[0].gop == 50 && !m->gop_secs &&
              s.stream[0].quality == 4 && s.stream[0].profile == CS_PROF_MAIN && m->profiles[0] == 7 && !m->rcs,
          "Media: 25 fps, 4096, GOP 50 frames, Main of three, no bitrate mode");
    CHECK(m->bitrate.min == 64 && m->bitrate.max == 8192 && m->gop.max == 150 && m->fps.max == 25 && m->quality.max == 6,
          "Media: the ranges");

    cs_onvif_venc2(k_venc2, strlen(k_venc2), k_venc2opt, strlen(k_venc2opt), &c.stream[1], &s.stream[1]);
    m = &c.stream[1];
    CHECK(m->codecs == K2 && s.stream[1].codec == CS_CODEC_H265 && s.stream[1].rc == CS_RC_CBR && m->rcs == 3,
          "Media2: H.265 CBR, both codecs and modes");
    CHECK(m->n_res == 2 && s.stream[1].res.w == 2560 && m->profiles[CS_CODEC_H264] == 7 &&
              m->profiles[CS_CODEC_H265] == 1u << CS_PROF_MAIN && s.stream[1].profile == CS_PROF_MAIN,
          "Media2: resolutions of both, profiles per codec");
    CHECK(m->gop.min == 1 && m->gop.max == 200 && m->fps.min == 5 && m->fps.max == 25 && m->bitrate.max == 16384 &&
              s.stream[1].gop == 50 && s.stream[1].fps == 20,
          "Media2: GOP 1..200, 5..25 fps, bitrate to 16384");
    /* H.265 -> H.264 keeps its profile Main: H.264 has it. A profile H.265 lacks is refused. */
    cs_set_t cur = s, nw = s;
    nw.stream[1].codec = CS_CODEC_H264;
    nw.stream[1].res = (cs_res_t){ 1920, 1080, "" };
    char why[160];
    CHECK(cs_check(&c, &cur, CS_PART_ENC, &nw, why, sizeof why) == 0 && nw.stream[1].profile == CS_PROF_MAIN, "to H.264");
    nw = s;
    nw.stream[1].profile = CS_PROF_HIGH;
    CHECK(cs_check(&c, &cur, CS_PART_ENC, &nw, why, sizeof why) < 0 && strstr(why, "H.265"), "High for H.265: %s", why);

    cs_onvif_osd(k_osds, strlen(k_osds), k_osdopt, strlen(k_osdopt), &c.osd, &s.osd);
    CHECK(c.osd.name_len > 0 && c.osd.name_switch && c.osd.time_switch && c.osd.positions == 15,
          "OSD: name and time, four corners (custom not chosen)");
    CHECK(!strcmp(s.osd.name, "Yard & gate") && s.osd.title.on && s.osd.title.pos == CS_POS_CUSTOM &&
              s.osd.title.x == 2500 && s.osd.title.y == 2500 && s.osd.time.on && s.osd.time.pos == CS_POS_UR,
          "the name custom at (0.25, 0.25), the time top right (%d,%d)", s.osd.title.x, s.osd.title.y);
    cs_onvif_osd("<trt:GetOSDsResponse/>", 22, k_osdopt, strlen(k_osdopt), &c.osd, &s.osd);
    CHECK(!s.osd.title.on && !s.osd.time.on && !s.osd.name[0], "no OSD: neither shown");
}

/* ---- checks and JSON ------------------------------------------------------------------------------ */

static void fake_caps(cs_caps_t *c, cs_set_t *s)
{
    cs_caps_none(c);
    cs_set_none(s);
    c->image.brightness = (cs_range_t){ 0, 100 };
    c->image.contrast = (cs_range_t){ 0, 100 };
    c->image.daynight = 7;
    c->image.mirror = c->image.flip = 1;
    s->image.brightness = 50;
    s->image.contrast = 50;
    s->image.daynight = CS_DN_AUTO;
    for (int i = 0; i < 2; ++i) {
        cs_stream_caps_t *m = &c->stream[i];
        m->present = 1;
        m->codecs = K2;
        m->n_res = 2;
        m->res[0] = (cs_res_t){ i ? 704 : 1920, i ? 576 : 1080, "" };
        m->res[1] = (cs_res_t){ i ? 352 : 1280, i ? 288 : 720, "" };
        m->fps = (cs_range_t){ 1, 25 };
        m->bitrate = (cs_range_t){ 64, 8192 };
        m->gop = (cs_range_t){ 1, 100 };
        m->rcs = 3;
        m->profiles[CS_CODEC_H264] = 7;
        m->profiles[CS_CODEC_H265] = 2;
        s->stream[i] = (cs_stream_t){ 1, 0, CS_CODEC_H264, m->res[0], 25, i ? 512 : 4096, CS_RC_VBR, 50, CS_PROF_HIGH, 0 };
    }
    c->osd.name_len = 31;
    c->osd.name_switch = c->osd.time_switch = 1;
    c->osd.positions = 15;
    snprintf(s->osd.name, sizeof s->osd.name, "Gate");
    s->osd.title = (cs_osd_item_t){ 1, CS_POS_UL, 0, 0 };
    s->osd.time = (cs_osd_item_t){ 1, CS_POS_UR, 0, 0 };
}

static void test_check_json(void)
{
    cs_caps_t c;
    cs_set_t s, w;
    fake_caps(&c, &s);
    char why[160];
    w = s;
    w.image.brightness = 150;
    CHECK(cs_check(&c, &s, CS_PART_IMAGE, &w, why, sizeof why) == 1 && w.image.brightness == 100 &&
              strstr(why, "brightness"), "brightness 150 -> 100 (%s)", why);
    w = s;
    w.image.saturation = 77;            /* not offered: kept */
    w.stream[0].bitrate = 1;            /* not in the parts asked: kept */
    CHECK(cs_check(&c, &s, CS_PART_IMAGE, &w, why, sizeof why) == 0 && w.image.saturation == s.image.saturation &&
              w.stream[0].bitrate == 4096, "what is not offered or not asked keeps its value");
    w = s;
    w.stream[0].res = (cs_res_t){ 640, 480, "" };
    CHECK(cs_check(&c, &s, CS_PART_ENC, &w, why, sizeof why) < 0 && strstr(why, "640x480"), "640x480 refused: %s", why);
    w = s;
    w.stream[0].codec = CS_CODEC_H265;  /* High is H.264's: H.265's Main instead */
    CHECK(cs_check(&c, &s, CS_PART_ENC, &w, why, sizeof why) == 1 && w.stream[0].profile == CS_PROF_MAIN,
          "H.265: its Main profile (%s)", why);
    w = s;
    snprintf(w.osd.name, sizeof w.osd.name, "a name much longer than thirty-one bytes");
    CHECK(cs_check(&c, &s, CS_PART_OSD, &w, why, sizeof why) < 0, "a name too long: %s", why);
    w = s;
    w.osd.time.pos = CS_POS_CUSTOM;
    CHECK(cs_check(&c, &s, CS_PART_OSD, &w, why, sizeof why) < 0, "custom cannot be chosen: %s", why);
    c.image.rotate_only = 1;
    w = s;
    w.image.mirror = 1;
    CHECK(cs_check(&c, &s, CS_PART_IMAGE, &w, why, sizeof why) < 0, "mirror alone on a camera that turns 180: %s", why);
    c.image.rotate_only = 0;

    /* What differs, and what was asked and not taken. */
    w = s;
    w.image.brightness = 60;
    w.stream[1].bitrate = 1024;
    CHECK(cs_differ(&c, P3, &s, &w) == (CS_PART_IMAGE | CS_PART_ENC), "image and encoding differ");
    cs_set_t got = w;
    got.stream[1].bitrate = 768;
    got.stream[0].bitrate = 2048;       /* moved on its own: not asked */
    char d[256];
    CHECK(cs_diff(&c, P3, &s, &w, &got, d, sizeof d) == 1 && !strcmp(d, "sub bitrate 1024 -> 768"),
          "the mismatch: the sub bitrate only (%s)", d);

    /* JSON: what is offered, with its options; a PUT over it. */
    cs_info_t i;
    memset(&i, 0, sizeof i);
    i.state = CS_READY;
    i.caps = c;
    i.set = s;
    i.verified = -1;
    snprintf(i.backend[0], 8, "onvif");
    snprintf(i.backend[1], 8, "netip");
    snprintf(i.backend[2], 8, "netip");
    cJSON *o = cs_info_json(3, &i);
    char *t = cJSON_PrintUnformatted(o);
    CHECK(t && strstr(t, "\"backend\":{\"image\":\"onvif\",\"encoding\":\"netip\",\"osd\":\"netip\"}") &&
              strstr(t, "\"brightness\":{\"value\":50,\"min\":0,\"max\":100}") && !strstr(t, "saturation") &&
              strstr(t, "\"day_night\":{\"value\":\"auto\",\"options\":[\"auto\",\"day\",\"night\"]}") &&
              strstr(t, "\"resolution\":{\"value\":\"1920x1080\",\"options\":[\"1920x1080\",\"1280x720\"],\"names\":") &&
              strstr(t, "\"gop\":{\"value\":50,\"min\":1,\"max\":100,\"unit\":\"frames\"}") &&
              strstr(t, "\"profile\":{\"value\":\"high\",\"options\":[\"baseline\",\"main\",\"high\"]}") &&
              strstr(t, "\"name\":{\"value\":\"Gate\",\"max_length\":31}") && !strstr(t, "verified"),
          "GET's JSON: %s", t ? t : "(null)");
    free(t);
    cJSON_Delete(o);
    cJSON *put = cJSON_Parse("{\"image\": {\"brightness\": 61, \"day_night\": \"night\", \"mirror\": true},"
                             " \"encoding\": {\"sub\": {\"resolution\": \"352x288\", \"bitrate_mode\": \"cbr\"}},"
                             " \"osd\": {\"time_shown\": false, \"name_position\": \"bottom_left\"}}");
    cs_set_t p = s;
    unsigned parts;
    CHECK(cs_set_from_json(put, &c, &p, &parts, why, sizeof why) == 0 && parts == P3 && p.image.brightness == 61 &&
              p.image.daynight == CS_DN_NIGHT && p.image.mirror == 1 && p.stream[1].res.w == 352 &&
              p.stream[1].rc == CS_RC_CBR && p.stream[0].bitrate == 4096 && !p.osd.time.on &&
              p.osd.title.pos == CS_POS_LL,
          "a PUT over the settings (%s)", why);
    cJSON_Delete(put);
    static const char *const bad[] = { "{\"image\": {\"brightnes\": 1}}", "{\"encoding\": {\"third\": {}}}",
                                       "{\"image\": {\"day_night\": \"dusk\"}}", "{\"audio\": {}}", "{}",
                                       "{\"encoding\": {\"main\": {\"resolution\": 5}}}" };
    for (size_t k = 0; k < sizeof bad / sizeof bad[0]; ++k) {
        put = cJSON_Parse(bad[k]);
        p = s;
        CHECK(cs_set_from_json(put, &c, &p, &parts, why, sizeof why) < 0, "%s refused: %s", bad[k], why);
        cJSON_Delete(put);
    }
    p = s;
    put = cJSON_Parse("{\"encoding\": {\"main\": {\"resolution\": \"1080P\"}}}");
    CHECK(cs_set_from_json(put, &c, &p, &parts, why, sizeof why) == 0 && !strcmp(p.stream[0].res.name, "1080P") &&
              p.stream[0].res.w == 0, "a resolution by its name");
    cJSON_Delete(put);
}

/* ---- the channels with fake backends ------------------------------------------------------------- */

/* "netip": encoding and OSD, no image; "onvif": image (and encoding,
 * which netip's wins). */
static cs_caps_t g_nc, g_oc;
static cs_set_t  g_ns, g_os;
static int       g_o_down, g_o_silent;  /* no answer; none once it was written */
static int       g_n_reads, g_o_reads, g_n_writes, g_o_writes, g_refuse_osd, g_stubborn, g_down;
static unsigned  g_n_parts, g_o_parts, g_o_asked;
static int       g_reconnect_ch = -1;
static unsigned  g_reconnect_streams;

static int fits_n(const cs_camera_t *cam) { return cam_is(&cam->addr, "netip") ? 2 : 1; }
static int fits_o(const cs_camera_t *cam) { return cam_is(&cam->addr, "netip") ? 1 : 2; }

static int read_n(const cs_camera_t *cam, const volatile int *quit, unsigned parts, cs_caps_t *caps, cs_set_t *set, char *err,
                  size_t cap)
{
    (void)cam, (void)quit, (void)parts;
    ++g_n_reads;
    if (g_down) {
        snprintf(err, cap, "connect: Connection refused");
        return -1;
    }
    *caps = g_nc;
    *set = g_ns;
    return 0;
}

static int read_o(const cs_camera_t *cam, const volatile int *quit, unsigned parts, cs_caps_t *caps, cs_set_t *set, char *err,
                  size_t cap)
{
    (void)cam, (void)quit;
    g_o_asked = parts;
    ++g_o_reads;
    if (g_down || g_o_down) {
        snprintf(err, cap, "connect: Connection refused");
        return -1;
    }
    *caps = g_oc;
    *set = g_os;
    return 0;
}

static int write_n(const cs_camera_t *cam, const volatile int *quit, unsigned parts, const cs_set_t *cur,
                   const cs_set_t *want, char refused[][160], int max, int *n)
{
    (void)cam, (void)quit, (void)cur;
    ++g_n_writes;
    g_n_parts = parts;
    int bad = 0;
    if (parts & CS_PART_ENC) {
        if (!g_stubborn) memcpy(g_ns.stream, want->stream, sizeof g_ns.stream);
    }
    if (parts & CS_PART_OSD) {
        if (g_refuse_osd) {
            cs_refuse(refused, max, n, "AVEnc.VideoWidget: Ret 607 (configuration does not exist)");
            ++bad;
        } else {
            g_ns.osd = want->osd;
        }
    }
    return bad;
}

static int write_o(const cs_camera_t *cam, const volatile int *quit, unsigned parts, const cs_set_t *cur,
                   const cs_set_t *want, char refused[][160], int max, int *n)
{
    (void)cam, (void)quit, (void)cur, (void)refused, (void)max, (void)n;
    ++g_o_writes;
    g_o_parts = parts;
    if (parts & CS_PART_IMAGE) g_os.image = want->image;
    if (g_o_silent) g_o_down = 1;
    return 0;
}

static const cs_ops_t k_n = { "netip", fits_n, read_n, write_n };
static const cs_ops_t k_o = { "onvif", fits_o, read_o, write_o };

static void reconnect(int ch, unsigned streams)
{
    g_reconnect_ch = ch;
    g_reconnect_streams = streams;
}

/* Every channel asked at once: several side by side, each one's calls in
 * the order they were asked. */
static pthread_mutex_t g_side_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_side_now, g_side_most, g_side_reads, g_side_in[CS_CH_MAX], g_side_twice, g_side_bright[CS_CH_MAX];

static int side_ch(const cs_camera_t *cam) { return atoi(strrchr(cam->addr.host, '.') + 1) - 1; }
static int side_fits(const cs_camera_t *cam) { return (void)cam, 2; }

static int side_read(const cs_camera_t *cam, const volatile int *quit, unsigned rd, cs_caps_t *c, cs_set_t *s, char *err,
                     size_t cap)
{
    (void)quit, (void)rd, (void)err, (void)cap;
    int ch = side_ch(cam);
    pthread_mutex_lock(&g_side_mu);
    if (++g_side_now > g_side_most) g_side_most = g_side_now;
    g_side_twice |= g_side_in[ch]++;
    ++g_side_reads;
    pthread_mutex_unlock(&g_side_mu);
    sleep_ms(20);
    fake_caps(c, s);
    pthread_mutex_lock(&g_side_mu);
    s->image.brightness = g_side_bright[ch];
    --g_side_in[ch];
    --g_side_now;
    pthread_mutex_unlock(&g_side_mu);
    return 0;
}

static int side_write(const cs_camera_t *cam, const volatile int *quit, unsigned parts, const cs_set_t *cur,
                      const cs_set_t *want, char refused[][160], int max, int *n)
{
    (void)quit, (void)parts, (void)cur, (void)refused, (void)max, (void)n;
    pthread_mutex_lock(&g_side_mu);
    g_side_bright[side_ch(cam)] = want->image.brightness;
    pthread_mutex_unlock(&g_side_mu);
    return 0;
}

static void test_side_by_side(void)
{
    static const cs_ops_t side = { "side", side_fits, side_read, side_write, 0 };
    static const cs_ops_t *const ops[] = { &side };
    static cs_camera_t cams[CS_CH_MAX];
    static cs_info_t p;
    cs_set_ops_for_tests(ops, 1);
    for (int i = 0; i < CS_CH_MAX; ++i) {
        char u[64];
        snprintf(u, sizeof u, "rtsp://admin:x@10.0.1.%d/a", i + 1);
        cams[i].addr = cam_url(u);
        cams[i].enabled = 1;
    }
    cs_apply(cams, CS_CH_MAX);
    int queued = 0, ready = 0, right = 0;
    for (int i = 0; i < CS_CH_MAX; ++i) queued += cs_request_read(i) == 0;
    CHECK(queued == CS_CH_MAX, "every channel's read queued at once (%d)", queued);
    for (int k = 0; k < 500 && ready < CS_CH_MAX; ++k) {
        sleep_ms(10);
        ready = 0;
        for (int i = 0; i < CS_CH_MAX; ++i) {
            cs_poll(i, &p);
            ready += p.state == CS_READY;
        }
    }
    CHECK(ready == CS_CH_MAX && g_side_reads == CS_CH_MAX && g_side_most > 1 && g_side_most <= 4 && !g_side_twice,
          "read side by side, %d at most (%d of %d)", g_side_most, ready, CS_CH_MAX);
    /* two writes of a channel: the later one stays */
    static cs_set_t was;
    fake_caps(&p.caps, &p.set);
    was = p.set;
    for (int i = 0; i < 8; ++i)
        for (int v = 1; v <= 2; ++v) {
            p.set.image.brightness = 10 * v + i;
            queued -= cs_request_write(i, CS_PART_IMAGE, &was, &p.set) == 0;
        }
    CHECK(queued == CS_CH_MAX - 16, "their writes queued, two each");
    for (int k = 0; k < 500 && right < 8; ++k) {
        sleep_ms(10);
        right = 0;
        for (int i = 0; i < 8; ++i) {
            cs_poll(i, &p);
            right += p.state == CS_READY && p.set.image.brightness == 20 + i;
        }
    }
    CHECK(right == 8 && !g_side_twice, "in the order they were asked (%d of 8)", right);
    /* stopped with calls waiting: neither they nor the threads are left */
    for (int i = 0; i < CS_CH_MAX; ++i) cs_request_read(i);
    cs_shutdown();
    int busy = 0;
    for (int i = 0; i < CS_CH_MAX; ++i) {
        cs_poll(i, &p);
        busy += p.state == CS_BUSY;
    }
    CHECK(!busy && !g_side_now, "stopped: none left waiting (%d)", busy);
}

static void test_channels(void)
{
    cs_caps_t c;
    cs_set_t s;
    fake_caps(&c, &s);
    g_nc = c;
    g_ns = s;
    cs_caps_none(&g_nc);
    g_nc.stream[0] = c.stream[0];
    g_nc.stream[1] = c.stream[1];
    g_nc.osd = c.osd;
    g_oc = c;
    g_os = s;
    g_os.stream[0].bitrate = 1111;      /* onvif's encoding: never taken, netip's comes first */
    const cs_ops_t *ops[] = { &k_o, &k_n };
    cs_set_ops_for_tests(ops, 2);
    cs_set_reconnect(reconnect);
    cs_camera_t cams[3];
    memset(cams, 0, sizeof cams);
    cams[0].addr = cam_url("netip://admin:x@10.0.0.2:34567/?ch=0");
    cams[0].enabled = 1;
    cams[1].addr = cam_url("rtsp://admin:x@10.0.0.3/a");
    cams[1].enabled = 0;
    cs_apply(cams, 3);

    cs_info_t i;
    CHECK(cs_read(2, &i) == 0 && i.state == CS_OFF, "an empty channel: off");
    CHECK(cs_read(1, &i) == 0 && i.state == CS_OFF, "a disabled camera: off");
    CHECK(cs_read(99, &i) < 0, "no such channel");
    CHECK(cs_read(0, &i) == 0 && i.state == CS_READY, "CAM1 read");
    CHECK(!strcmp(i.backend[CS_IMAGE], "onvif") && !strcmp(i.backend[CS_ENC], "netip") &&
              !strcmp(i.backend[CS_OSD], "netip") && g_n_reads == 1 && g_o_reads == 1,
          "netip first (its URL's), the image from onvif (%s %s %s)", i.backend[0], i.backend[1], i.backend[2]);
    CHECK(i.set.stream[0].bitrate == 4096, "the encoding is netip's (%d)", i.set.stream[0].bitrate);

    /* A write: the image through onvif, the encoding through netip, the
     * channel told; the OSD refused. */
    cs_set_t w = i.set;
    w.image.brightness = 70;
    w.stream[0].res = c.stream[0].res[1];
    snprintf(w.osd.name, sizeof w.osd.name, "Door");
    g_refuse_osd = 1;
    cs_info_t o;
    int rc = cs_write(0, P3, NULL, &w, &o);
    CHECK(rc == 0 && o.state == CS_READY && g_o_writes == 1 && g_o_parts == CS_PART_IMAGE && g_n_writes == 1 &&
              g_n_parts == (CS_PART_ENC | CS_PART_OSD),
          "each backend once with its parts (onvif %u, netip %u)", g_o_parts, g_n_parts);
    CHECK(o.n_refused == 1 && strstr(o.refused[0], "VideoWidget") && o.written == P3,
          "the OSD's refusal said (%d: %s)", o.n_refused, o.refused[0]);
    CHECK(o.verified == 0 && strstr(o.mismatch, "name \"Door\" -> \"Gate\"") && !strstr(o.mismatch, "brightness"),
          "and reads back otherwise there only (%s)", o.mismatch);
    CHECK(o.set.image.brightness == 70 && o.set.stream[0].res.w == 1280, "the rest read back as written");
    CHECK(g_reconnect_ch == 0 && g_reconnect_streams == 1, "the channel's main stream told to connect again (%d %u)",
          g_reconnect_ch, g_reconnect_streams);
    cJSON *j = cs_info_json(1, &o);
    char *t = cJSON_PrintUnformatted(j);
    CHECK(t && strstr(t, "\"written\":[\"image\",\"encoding\",\"osd\"]") && strstr(t, "\"verified\":false") &&
              strstr(t, "\"refused\":[\"AVEnc.VideoWidget: Ret 607"), "the answer says so: %s", t ? t : "");
    free(t);
    cJSON_Delete(j);

    /* Nothing changed: nothing written. */
    g_refuse_osd = 0;
    int nw = g_n_writes, ow = g_o_writes;
    g_reconnect_ch = -1;
    CHECK(cs_write(0, CS_PART_IMAGE | CS_PART_ENC, NULL, &o.set, &i) == 0 && i.verified == 1 && !i.written &&
              g_n_writes == nw && g_o_writes == ow && g_reconnect_ch < 0,
          "the same again: nothing sent, no reconnect");
    /* Set elsewhere meanwhile, beside what is changed here: it stays. */
    cs_set_t base = o.set;
    w = base;
    w.image.brightness = 61;
    g_os.image.contrast = base.image.contrast + 7;
    CHECK(cs_write(0, CS_PART_IMAGE, &base, &w, &i) == 0 && i.verified == 1 && g_os.image.brightness == 61 &&
              g_os.image.contrast == base.image.contrast + 7,
          "what somebody else set meanwhile stays (%d, %d)", g_os.image.brightness, g_os.image.contrast);
    /* The part's protocol silent when it is read back: not "verified". */
    base = i.set;
    w = base;
    w.image.brightness = 62;
    g_o_silent = 1;
    CHECK(cs_write(0, CS_PART_IMAGE, &base, &w, &i) == 0 && i.verified == 0 && strstr(i.mismatch, "could not read it back") &&
              i.set.image.brightness == 62 && (cs_parts_offered(&i.caps) & CS_PART_IMAGE),
          "no answer to the reading back: said, the part still there (%d: %s)", i.verified, i.mismatch);
    g_o_down = g_o_silent = 0;
    /* One failed call of it is not "it has nothing" for ten minutes. */
    CHECK(cs_read(0, &i) == 0 && (cs_parts_offered(&i.caps) & CS_PART_IMAGE), "asked again at the next reading");
    o = i;
    nw = g_n_writes;
    /* A check that fails: nothing sent. */
    w = o.set;
    w.stream[1].res = (cs_res_t){ 999, 999, "" };
    CHECK(cs_write(0, CS_PART_ENC, NULL, &w, &i) == -1 && strstr(i.error, "999x999") && g_n_writes == nw,
          "a resolution it lacks: refused before anything is sent (%s)", i.error);
    /* A part the camera has none of. */
    g_oc.image.brightness = g_oc.image.contrast = (cs_range_t){ 1, 0 };
    g_oc.image.daynight = 0;
    g_oc.image.mirror = g_oc.image.flip = 0;
    cs_caps_none(&g_oc);
    CHECK(cs_write(0, CS_PART_IMAGE, NULL, &o.set, &i) == -1 && strstr(i.error, "no image"), "no image settings: %s", i.error);
    /* A camera that answers OK and keeps its own. */
    g_stubborn = 1;
    w = o.set;
    w.stream[1].bitrate = 1024;
    CHECK(cs_write(0, CS_PART_ENC, NULL, &w, &i) == 0 && i.verified == 0 && strstr(i.mismatch, "sub bitrate 1024 -> 512") &&
              g_reconnect_streams == 2,
          "stubborn: reads back otherwise (%s), the sub-stream told", i.mismatch);
    g_stubborn = 0;
    /* Unreachable. */
    g_down = 1;
    CHECK(cs_read(0, &i) == 0 && i.state == CS_ERROR && strstr(i.error, "refused"), "down: an error (%s)", i.error);
    g_down = 0;

    /* The UI's worker. */
    cs_info_t p;
    cs_poll(0, &p);
    unsigned gen = p.gen;
    CHECK(cs_request_read(0) == 0, "a read queued");
    for (int k = 0; k < 200; ++k) {
        cs_poll(0, &p);
        if (p.state != CS_BUSY && p.gen != gen) break;
        sleep_ms(10);
    }
    CHECK(p.state == CS_READY && p.gen != gen, "the worker read it (%s)", cs_state_name(p.state));
    w = p.set;
    w.osd.time.on = 0;
    CHECK(cs_request_write(0, CS_PART_OSD, &p.set, &w) == 0, "a write queued");
    gen = p.gen;
    for (int k = 0; k < 200; ++k) {
        cs_poll(0, &p);
        if (p.state != CS_BUSY && p.gen != gen) break;
        sleep_ms(10);
    }
    CHECK(p.state == CS_READY && p.verified == 1 && !p.set.osd.time.on, "the worker wrote it");
    test_side_by_side();
    cs_set_ops_for_tests(ops, 2);
    /* Another camera on the channel: forgotten. */
    cams[0].addr = cam_url("rtsp://admin:x@10.0.0.9/a");
    cs_apply(cams, 3);
    cs_poll(0, &p);
    CHECK(p.state == CS_IDLE, "a new camera: not read yet");
    cs_shutdown();
    cs_set_ops_for_tests(NULL, 0);
}

/* Until camera `ch` is known to draw a name, or not to. */
static int draws_wait(int ch, int want)
{
    for (int k = 0; k < 200 && cs_draws_name(ch) != want; ++k) sleep_ms(10);
    return cs_draws_name(ch) == want;
}

/* When the cameras are asked for it. */
static void test_titles_poll(void)
{
    const cs_ops_t *ops[] = { &k_o, &k_n };
    cs_set_ops_for_tests(ops, 2);
    cs_camera_t cams[3];
    memset(cams, 0, sizeof cams);
    cams[0].addr = cam_url("netip://admin:x@10.0.0.2:34567/?ch=0");
    cams[1].addr = cam_url("netip://admin:x@10.0.0.3:34567/?ch=0");
    cams[0].enabled = cams[1].enabled = 1;
    cs_apply(NULL, 0);
    cs_apply(cams, 3);
    cs_caps_none(&g_nc);
    cs_set_none(&g_ns);
    g_nc.osd = (cs_osd_caps_t){ .name_len = 31, .name_switch = 1, .time_switch = 1 };
    snprintf(g_ns.osd.name, sizeof g_ns.osd.name, "CAM01");
    g_ns.osd.title.on = 1;
    unsigned char live[3] = { 1, 0, 1 };
    cs_info_t i;
    int onvif = g_o_reads;
    CHECK(cs_titles_poll(0, live, 3, 1000) == -1 && !cs_draws_name(0), "nobody wants them: none asked");
    CHECK(cs_titles_poll(1, live, 3, 1000) == 0, "the live one is asked");
    cs_poll(0, &i);
    CHECK(i.state == CS_IDLE, "its settings page is not kept waiting (%s)", cs_state_name(i.state));
    CHECK(draws_wait(0, 1) && g_o_reads == onvif, "it draws one (any will do), asked in its own protocol");
    CHECK(cs_titles_poll(1, live, 3, 1001) == -1, "not again, nor one not live, nor a channel without a camera");
    live[0] = 0;
    CHECK(cs_titles_poll(1, live, 3, 1010) == -1, "away");
    live[0] = 1;
    CHECK(cs_titles_poll(1, live, 3, 1020) == -1 && cs_titles_poll(1, live, 3, 1061) == 0, "back: asked, not at every drop");
    sleep_ms(100);
    CHECK(cs_titles_poll(1, live, 3, 1500) == -1 && cs_titles_poll(1, live, 3, 4700) == 0, "and now and then");
    sleep_ms(100);
    live[1] = 1;
    g_down = 1;
    CHECK(cs_titles_poll(1, live, 3, 4701) == 1, "the second one, down");
    sleep_ms(100);
    CHECK(!cs_draws_name(1) && cs_titles_poll(1, live, 3, 4900) == -1, "not known, left alone a while");
    g_down = 0;
    CHECK(cs_titles_poll(1, live, 3, 5002) == 1 && draws_wait(1, 1), "then asked again");
    /* What the settings page reads counts too; another camera is another. */
    g_ns.osd.title.on = 0;
    CHECK(cs_read(1, &i) == 0 && !cs_draws_name(1), "switched off: known at once");
    g_ns.osd.title.on = 1;
    g_ns.osd.name[0] = 0;
    CHECK(cs_read(1, &i) == 0 && !cs_draws_name(1), "on, but empty: none");
    snprintf(g_ns.osd.name, sizeof g_ns.osd.name, "Yard");
    CHECK(cs_read(1, &i) == 0 && cs_draws_name(1), "a name: drawn");
    cams[1].addr = cam_url("netip://admin:x@10.0.0.4:34567/?ch=0");
    cs_apply(cams, 3);
    CHECK(!cs_draws_name(1) && cs_titles_poll(1, live, 3, 5003) == 1, "another camera: asked anew");
    CHECK(draws_wait(1, 1) && cs_titles_poll(0, live, 3, 5004) == -1 && !cs_draws_name(0) && !cs_draws_name(1), "off: forgotten");
    cs_shutdown();
    cs_apply(NULL, 0);
    cs_set_ops_for_tests(NULL, 0);
}

int main(void)
{
    test_netip();
    test_enc();
    test_netip_x();
    test_maint();
    test_onvif_texts();
    test_areas();
    test_onvif();
    test_check_json();
    test_channels();
    test_titles_poll();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
