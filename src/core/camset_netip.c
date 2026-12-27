/* SPDX-License-Identifier: GPL-3.0-or-later */
/* camset_netip.c — a camera's own settings over Xiongmai NETIP (camset.h):
 * its configuration, read with ConfigGet (1042) and written back whole
 * with ConfigSet (1040), on a connection of its own (netip_ctl.h); the
 * channel is the URL's ?ch=N, an index into each per-channel array.
 *
 *   AVEnc.VideoColor     [channel][time section] {"Enable", "TimeSection",
 *                        "VideoColorParam": {"Brightness", "Contrast",
 *                        "Saturation", "Hue": 0..100, "Acutance"}}: the
 *                        first enabled section (else the first) is the one
 *                        set
 *   Camera.Param         [channel] {"DayNightColor": "0x00000000" (0
 *                        auto, 1 colour: day, 2 black and white: night;
 *                        with both lights 3 smart, 4 white, 5 infrared),
 *                        "PictureMirror", "PictureFlip": "0x00000000" /
 *                        "0x00000001", ...}
 *   Camera.ParamEx       [channel] {"BroadTrends": {"AutoGain": WDR 0/1,
 *                        "Gain": its level 0..100}, ...}
 *   Simplify.Encode      [channel] {"MainFormat", "ExtraFormat": {"Video":
 *                        {"Compression": "H.264" | "H.265", "Resolution":
 *                        "1080P", "FPS", "BitRate" (kbit/s),
 *                        "BitRateControl": "CBR" | "VBR", "GOP" (seconds
 *                        between I-frames), "Quality": 1..6}, ...}}
 *   AVEnc.VideoWidget    [channel] {"ChannelTitle": {"Name"},
 *                        "ChannelTitleAttribute", "TimeTitleAttribute":
 *                        {"EncodeBlend", "PreviewBlend", "RelativePos":
 *                        [x, y, ...] in 0..8191}, ...}
 *                        and its privacy masks: "Covers": [{"EncodeBlend":
 *                        it is drawn, "RelativePos": [left, top, right,
 *                        bottom] in 0..8191}, ...], as many of them as
 *                        BlindCapability (Ability 1360) {"BlindCoverNum"}
 *                        says, though more are listed
 *   AVEnc.ROI            [channel] {"ROINum", "ROIList": [{"Enable",
 *                        "Level": 0..5, "X", "Y", "Width", "Height"}]}, of
 *                        a camera whose SystemFunction says SupportROI;
 *                        how many: ROIRuleLimitAbility {"RegionNum"}
 *   Camera.WhiteLight    {"WorkMode": "Auto" | "KeepOpen" | "Timing" |
 *                        "Close" | "Intelligent" | "Atmosphere" |
 *                        "Glint", "Brightness": 0..100,
 *                        "MoveTrigLight": {"Duration" s, "Level": 1..5},
 *                        "WorkPeriod": {"SHour", "SMinute", "EHour",
 *                        "EMinute", "Enable"}}: the camera's one, not per
 *                        channel
 *   Camera.ClearFog      [channel] {"enable", "level": 0..100}
 *   Camera.SpecialNight  {"enable"}
 *   fVideo.Volume        [channel] {"AudioMode", "LeftVolume",
 *                        "RightVolume": 0..100}: its loudspeaker
 *   CameraDayLightModes  (Ability 1360) [{"value": DayNightColor's}]
 *   Camera               (Ability 1360) {"Speeds": the shutter times in
 *                        us, hex; "SupportIntellDoubleLight", ...}
 *   SystemFunction       (Ability 1360) "OtherFunction": what else it has
 *   EncodeCapability     (Ability 1360) {"EncodeInfo": [{"StreamType",
 *                        "CompressionMask", "ResolutionMask"}],
 *                        "ImageSizePerChannel", "ExImageSizePerChannel":
 *                        a resolution mask per channel}
 *
 * Sources: Xiongmai's "configuration exchange format" V2.0 (1.2
 * VideoWidget, 1.5 VideoColor, 7.1 Simplify.Encode, 8.2
 * EncodeCapability: GOP 2..12 s, Quality 1..6, the masks' bits), OpenIPC
 * python-dvr (README: Camera.Param's and ParamEx's fields as cameras
 * answer them, WDR as BroadTrends.AutoGain, set_info of Simplify.Encode).
 * Not in them, and not measured on a camera here: the order of the
 * resolution mask's bits past QQVGA and the sizes of XM's resolution
 * names (Xiongmai's SDK capture-size list), H.265 as CompressionMask bit
 * 8, Acutance as two 0..15 sharpnesses (horizontal in the high byte,
 * vertical in the low; vigil sets both alike), and the positions vigil
 * gives the corners. DayNightColor's values, WhiteLight and the light's
 * and parameters' fields (LIGHT and PARAMS below) are as four Xiongmai
 * cameras of 2016..2026 answered them, their ranges the vendor SDK's.
 * Which modes a camera has, and what of the light, the day/night switch,
 * the corridor mode and the loudspeaker goes with which ability, and the
 * masks and AVEnc.ROI, is as Xiongmai's own web client reads it (the
 * masks' fields and count as a camera answered them; no camera with
 * AVEnc.ROI was met: that its units are the masks' is a guess). A camera that refuses what
 * this sends says so (its Ret), and a write is read back.
 *
 * Every object is written back as it was read, with only vigil's fields
 * changed: a sparse write is merged by some firmwares and taken as the
 * whole by others. An object the camera does not answer (Ret 607:
 * majestic has few of them) leaves its settings out.
 */
#define _DEFAULT_SOURCE
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>

#include "camset.h"
#include "clock_sync.h"
#include "cJSON.h"
#include "netip_ctl.h"
#include "netip_proto.h"

#define XM_COORD    8192
#define XM_NAME_MAX 31
#define N_BASE      5                   /* cs_netip_apply's: the bits of its result */
#define N_OBJ       11

enum { O_COLOR, O_PARAM, O_PARAMEX, O_ENCODE, O_WIDGET, O_WHITE, O_FOG, O_SMART, O_NIGHT, O_VOLUME, O_ROI };
static const char *const CFG[N_OBJ] = { "AVEnc.VideoColor", "Camera.Param", "Camera.ParamEx", "Simplify.Encode",
                                        "AVEnc.VideoWidget", "Camera.WhiteLight", "Camera.ClearFog", "AVEnc.SmartH264V2",
                                        "Camera.SpecialNight", "fVideo.Volume", "AVEnc.ROI" };

/* ---- XM's resolutions ---------------------------------------------------------------------- */

/* The capture sizes in the order of the masks' bits (Xiongmai's SDK). */
static const char *const XM_BITS[] = {
    "D1", "HD1", "BCIF", "CIF", "QCIF", "VGA", "QVGA", "SVCD", "QQVGA", "ND1", "650TVL", "720P", "1_3M", "UXGA",
    "1080P", "WUXGA", "2_5M", "3M", "5M", "1080N", "4M", "6M", "8M", "12M", "4K", "720N", "WSVGA", "NHD", "3M_N",
    "4M_N", "5M_N", "4K_N",
};

static const struct { const char *n; int w, h; } XM_SIZES[] = {
    { "D1", 704, 576 },     { "HD1", 800, 448 },     { "BCIF", 720, 288 },   { "CIF", 352, 288 },
    { "QCIF", 176, 144 },   { "VGA", 640, 480 },     { "QVGA", 320, 240 },   { "SVCD", 480, 480 },
    { "QQVGA", 160, 128 },  { "ND1", 240, 192 },     { "650TVL", 960, 576 }, { "960H", 960, 576 },
    { "720P", 1280, 720 },  { "1_3M", 1280, 960 },   { "960P", 1280, 960 },
    { "UXGA", 1600, 1200 }, { "1080P", 1920, 1080 }, { "WUXGA", 1920, 1200 }, { "2_5M", 1872, 1408 },
    { "3M", 2048, 1536 },
    { "5M", 2592, 1944 },   { "1080N", 960, 1080 },  { "4M", 2560, 1440 },   { "6M", 3072, 2048 },
    { "8M", 3264, 2448 },   { "12M", 4000, 3000 },
    { "4K", 3840, 2160 },   { "720N", 640, 720 },    { "WSVGA", 1024, 576 }, { "NHD", 640, 360 },
};

const char *cs_xm_res_bit(int bit)
{
    return bit >= 0 && bit < (int)(sizeof XM_BITS / sizeof XM_BITS[0]) ? XM_BITS[bit] : "";
}

int cs_xm_res_size(const char *name, int *w, int *h)
{
    *w = *h = 0;
    for (size_t i = 0; name && i < sizeof XM_SIZES / sizeof XM_SIZES[0]; ++i)
        if (!strcasecmp(name, XM_SIZES[i].n)) {
            *w = XM_SIZES[i].w;
            *h = XM_SIZES[i].h;
            return 1;
        }
    return 0;
}

static void res_named(cs_res_t *r, const char *name)
{
    memset(r, 0, sizeof *r);
    snprintf(r->name, sizeof r->name, "%s", name);
    cs_xm_res_size(name, &r->w, &r->h);
}

/* ---- the wire ------------------------------------------------------------------------------ */

static const cJSON *item(const cJSON *o, const char *k) { return o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL; }

/* A number, or a hex/decimal string ("0x00000001"). */
static int num(const cJSON *v, int def)
{
    if (cJSON_IsNumber(v)) return v->valueint;
    if (cJSON_IsString(v)) return (int)strtol(v->valuestring, NULL, 0);
    if (cJSON_IsBool(v)) return cJSON_IsTrue(v);
    return def;
}

static int on(const cJSON *v) { return num(v, 0) != 0; }

static unsigned mask_of(const cJSON *v) { return cJSON_IsString(v) ? (unsigned)strtoul(v->valuestring, NULL, 0) : (unsigned)num(v, 0); }

static cs_range_t range(int lo, int hi) { return (cs_range_t){ lo, hi }; }

static int to_coord(int v) { return v <= 0 ? 0 : v >= XM_COORD ? CS_COORD : (int)((long)v * CS_COORD / XM_COORD); }

/* An area's edges, to the nearest: read back as they were written. */
static int edge_to(int v) { return v <= 0 ? 0 : v >= XM_COORD - 1 ? CS_COORD : (int)(((long)v * CS_COORD + XM_COORD / 2) / XM_COORD); }
static int edge_xm(int v) { return v <= 0 ? 0 : v >= CS_COORD ? XM_COORD - 1 : (int)(((long)v * XM_COORD + CS_COORD / 2) / CS_COORD); }

/* The corner a position is in. */
static int corner(int x, int y)
{
    int right = x >= CS_COORD / 2, bottom = y >= CS_COORD / 2;
    return bottom ? (right ? CS_POS_LR : CS_POS_LL) : (right ? CS_POS_UR : CS_POS_UL);
}

/* Where vigil puts a corner's text: its top left, XM's 0..8191. */
static void corner_xy(int pos, int *x, int *y)
{
    *x = pos == CS_POS_UR || pos == CS_POS_LR ? 5632 : 128;
    *y = pos == CS_POS_LL || pos == CS_POS_LR ? 7680 : 128;
}

/* The time section of a channel's VideoColor that is set: the first enabled one. */
static cJSON *color_section(const cJSON *color)
{
    if (!cJSON_IsArray(color)) return cJSON_IsObject(color) ? (cJSON *)color : NULL;
    cJSON *it;
    cJSON_ArrayForEach(it, color)
        if (on(item(it, "Enable"))) return it;
    return cJSON_GetArrayItem(color, 0);
}

static int acutance(int v) { return (((v >> 8) & 0xFF) + (v & 0xFF) + 1) / 2; }

static int codec_of(const char *s)
{
    if (!s) return -1;
    if (!strcmp(s, "H.264")) return CS_CODEC_H264;
    if (!strcmp(s, "H.265")) return CS_CODEC_H265;
    return -1;
}

static void add_res(cs_stream_caps_t *c, const char *name)
{
    if (!name || !name[0] || c->n_res >= CS_RES_MAX) return;
    cs_res_t r;
    res_named(&r, name);
    int i = 0;
    /* One size under two names ("960P", "1_3M"): the last one, the camera's own word for it now. */
    while (i < c->n_res && strcmp(c->res[i].name, name) && !(r.w > 0 && c->res[i].w == r.w && c->res[i].h == r.h)) ++i;
    c->res[i] = r;
    if (i == c->n_res) ++c->n_res;
}

/* EncodeCapability's EncodeInfo for a stream type ("MainStream", "Extra..."). */
static const cJSON *enc_info(const cJSON *cap, int sub)
{
    const cJSON *a = item(cap, "EncodeInfo"), *it;
    cJSON_ArrayForEach(it, a) {
        const cJSON *t = item(it, "StreamType");
        if (!cJSON_IsString(t)) continue;
        int is_sub = !strncasecmp(t->valuestring, "Extra", 5);
        if (is_sub == sub && (sub || !strncasecmp(t->valuestring, "Main", 4))) return it;
    }
    return NULL;
}

/* A camera's number that is worked with: never past what the sums take. */
static int within(int v, int most) { return v < 0 ? 0 : v > most ? most : v; }

static void stream_parse(const cJSON *fmt, const cJSON *cap, int ch, int sub, cs_stream_caps_t *c, cs_stream_t *v)
{
    const cJSON *vid = item(fmt, "Video");
    if (!cJSON_IsObject(vid)) return;
    c->present = 1;
    v->on = !item(fmt, "VideoEnable") || on(item(fmt, "VideoEnable"));
    /* Its main stream stays on (cs_netip_parse_enc: not every camera's). */
    if (item(fmt, "VideoEnable")) c->enable = sub ? CS_EN_SET : CS_EN_FIXED;
    const cJSON *comp = item(vid, "Compression");
    v->codec = codec_of(cJSON_IsString(comp) ? comp->valuestring : NULL);
    const cJSON *info = enc_info(cap, sub);
    if (info && item(info, "CompressionMask")) {
        unsigned m = mask_of(item(info, "CompressionMask"));
        if (m & 1u << 7) c->codecs |= 1u << CS_CODEC_H264;
        if (m & 1u << 8) c->codecs |= 1u << CS_CODEC_H265;
    }
    if (item(fmt, "AudioEnable") && (!item(info, "HaveAudio") || on(item(info, "HaveAudio")))) {
        c->audio = 1;
        v->audio = on(item(fmt, "AudioEnable"));
    }
    if (comp && !c->codecs) c->codecs = 1u << CS_CODEC_H264 | 1u << CS_CODEC_H265;
    if (v->codec >= 0) c->codecs |= 1u << v->codec;
    const cJSON *res = item(vid, "Resolution");
    if (cJSON_IsString(res)) {
        const cJSON *per = item(cap, sub ? "ExImageSizePerChannel" : "ImageSizePerChannel");
        unsigned m = cJSON_IsArray(per) && cJSON_GetArraySize(per) > ch ? mask_of(cJSON_GetArrayItem(per, ch))
                     : info ? mask_of(item(info, "ResolutionMask")) : 0;
        for (int b = 0; b < 32; ++b)
            if (m & 1u << b) add_res(c, cs_xm_res_bit(b));
        add_res(c, res->valuestring);
        res_named(&v->res, res->valuestring);
    }
    if (item(vid, "FPS")) {
        c->fps = range(1, 30);
        v->fps = within(num(item(vid, "FPS"), 25), 240);
    }
    if (item(vid, "BitRate")) {
        c->bitrate = range(32, 16384);
        v->bitrate = within(num(item(vid, "BitRate"), 0), 1000000);
    }
    const cJSON *rc = item(vid, "BitRateControl");
    if (cJSON_IsString(rc)) {
        c->rcs = 1u << CS_RC_CBR | 1u << CS_RC_VBR;
        v->rc = !strcmp(rc->valuestring, "CBR") ? CS_RC_CBR : !strcmp(rc->valuestring, "VBR") ? CS_RC_VBR : -1;
    }
    if (item(vid, "GOP")) {
        c->gop = range(1, 12);
        c->gop_secs = 1;
        v->gop = within(num(item(vid, "GOP"), 2), 1000);
    }
    if (item(vid, "Quality")) {
        c->quality = range(1, 6);
        v->quality = within(num(item(vid, "Quality"), 4), 100);
    }
}

static void title_parse(const cJSON *attr, cs_osd_item_t *v, int *sw, unsigned *pos)
{
    if (!cJSON_IsObject(attr)) return;
    if (item(attr, "EncodeBlend")) {
        *sw = 1;
        v->on = on(item(attr, "EncodeBlend"));
    }
    const cJSON *rp = item(attr, "RelativePos");
    if (cJSON_IsArray(rp) && cJSON_GetArraySize(rp) >= 2) {
        *pos = 1u << CS_POS_UL | 1u << CS_POS_UR | 1u << CS_POS_LL | 1u << CS_POS_LR;
        v->x = to_coord(num(cJSON_GetArrayItem(rp, 0), 0));
        v->y = to_coord(num(cJSON_GetArrayItem(rp, 1), 0));
        v->pos = corner(v->x, v->y);
    }
}

void cs_netip_parse(const cJSON *color, const cJSON *param, const cJSON *paramex, const cJSON *encode,
                    const cJSON *widget, const cJSON *enc_cap, int ch, cs_caps_t *caps, cs_set_t *s)
{
    cs_caps_none(caps);
    cs_set_none(s);
    cs_image_caps_t *ic = &caps->image;
    cs_image_t *iv = &s->image;
    const cJSON *cp = item(color_section(color), "VideoColorParam");
    static const struct { const char *k; size_t c, v; } COLOR[] = {
        { "Brightness", offsetof(cs_image_caps_t, brightness), offsetof(cs_image_t, brightness) },
        { "Contrast", offsetof(cs_image_caps_t, contrast), offsetof(cs_image_t, contrast) },
        { "Saturation", offsetof(cs_image_caps_t, saturation), offsetof(cs_image_t, saturation) },
        { "Hue", offsetof(cs_image_caps_t, hue), offsetof(cs_image_t, hue) },
    };
    for (size_t i = 0; i < sizeof COLOR / sizeof COLOR[0]; ++i)
        if (item(cp, COLOR[i].k)) {
            *(cs_range_t *)((char *)ic + COLOR[i].c) = range(0, 100);
            *(int *)((char *)iv + COLOR[i].v) = num(item(cp, COLOR[i].k), 50);
        }
    if (item(cp, "Acutance")) {
        ic->sharpness = range(0, 15);
        iv->sharpness = acutance(num(item(cp, "Acutance"), 0));
    }
    if (item(param, "DayNightColor")) {
        ic->daynight = 1u << CS_DN_AUTO | 1u << CS_DN_DAY | 1u << CS_DN_NIGHT;
        int d = num(item(param, "DayNightColor"), 0);
        iv->daynight = d >= 0 && d < CS_DN_N ? d : CS_DN_AUTO;      /* the same order */
        ic->daynight |= 1u << iv->daynight;
    }
    if (item(param, "PictureMirror")) {
        ic->mirror = 1;
        iv->mirror = on(item(param, "PictureMirror"));
    }
    if (item(param, "PictureFlip")) {
        ic->flip = 1;
        iv->flip = on(item(param, "PictureFlip"));
    }
    const cJSON *bt = item(paramex, "BroadTrends");
    if (item(bt, "AutoGain")) {
        ic->wdr = 1;
        iv->wdr = on(item(bt, "AutoGain"));
    }
    if (item(bt, "Gain")) {
        ic->wdr_level = range(0, 100);
        iv->wdr_level = num(item(bt, "Gain"), 50);
    }
    stream_parse(item(encode, "MainFormat"), enc_cap, ch, 0, &caps->stream[0], &s->stream[0]);
    stream_parse(item(encode, "ExtraFormat"), enc_cap, ch, 1, &caps->stream[1], &s->stream[1]);
    /* A sub-stream alone is not a stream vigil can set. */
    if (!caps->stream[0].present) caps->stream[1].present = 0;
    const cJSON *nm = item(item(widget, "ChannelTitle"), "Name");
    if (cJSON_IsString(nm)) {
        caps->osd.name_len = XM_NAME_MAX;
        snprintf(s->osd.name, sizeof s->osd.name, "%s", nm->valuestring);
    }
    unsigned p1 = 0, p2 = 0;
    title_parse(item(widget, "ChannelTitleAttribute"), &s->osd.title, &caps->osd.name_switch, &p1);
    title_parse(item(widget, "TimeTitleAttribute"), &s->osd.time, &caps->osd.time_switch, &p2);
    caps->osd.positions = p1 & p2;
}

/* OpenIPC's majestic, by SystemInfo. */
static int is_openipc(const cJSON *sysinfo)
{
    const cJSON *si = item(sysinfo, "SystemInfo") ? item(sysinfo, "SystemInfo") : sysinfo, *hw = item(si, "HardWare");
    return cJSON_IsString(hw) && !strncasecmp(hw->valuestring, "OpenIPC", 7);
}

/* The encoding's smart modes, the sub's resolutions under each main one,
 * the power, and what the camera's make changes. */
void cs_netip_parse_enc(const cs_netip_enc_t *o, int ch, cs_caps_t *caps, cs_set_t *s)
{
    if (!caps->stream[0].present) return;
    int openipc = is_openipc(o->sysinfo);
    const cJSON *vf = item(o->location, "VideoFormat");
    int pal = !cJSON_IsString(vf) || strcasecmp(vf->valuestring, "NTSC") != 0;
    /* XM's firmware cuts what is over the TV standard's rate without a word. */
    if (!openipc && cJSON_IsString(vf) && pal)
        for (int i = 0; i < CS_STREAMS; ++i)
            if (caps->stream[i].fps.max > 25) caps->stream[i].fps.max = s->stream[i].fps > 25 ? s->stream[i].fps : 25;
    if (openipc && caps->stream[0].enable) caps->stream[0].enable = CS_EN_SET;

    /* The smart modes: "+" where it says it has it, "++" by its ability alone. */
    const cJSON *fn = item(o->sysfn, "EncodeFunction");
    for (int i = 0; i < CS_STREAMS; ++i) {
        cs_stream_caps_t *c = &caps->stream[i];
        cs_stream_t *v = &s->stream[i];
        const cJSON *plus = cJSON_GetArrayItem(item(o->smart, "Smart264V2"), i);
        const cJSON *pp = cJSON_GetArrayItem(item(o->smart, "Smart264PlusV2"), i);
        if (!c->present || !c->codecs || !item(plus, "SmartH264")) continue;
        const cJSON *a = cJSON_GetArrayItem(item(o->h264, "uIntel264"), i);
        const cJSON *b = cJSON_GetArrayItem(item(o->h264, "uIntel264Plus"), i);
        int has1 = a ? (mask_of(a) >> (ch & 31) & 1u) != 0 : on(item(fn, "SmartH264"));
        int has2 = has1 && b && (mask_of(b) >> (ch & 31) & 1u) && item(pp, "SmartH264Plus");
        int now = has2 && on(item(pp, "SmartH264Plus")) ? 2 : on(item(plus, "SmartH264"));
        for (int k = 0; k < CS_CODEC_N; ++k)
            if ((c->codecs & 1u << cs_codec_base(k)) && (cs_codec_smart(k) == 1 ? has1 : cs_codec_smart(k) == 2 && has2))
                c->codecs |= 1u << k;
        if (v->codec >= 0) v->codec = cs_codec_with(cs_codec_base(v->codec), now);
        if (v->codec >= 0) c->codecs |= 1u << v->codec;
    }

    /* ExImageSizePerChannelEx[channel][main's mask bit]: the sub's mask. */
    const cJSON *ex = cJSON_GetArrayItem(item(o->enc_cap, "ExImageSizePerChannelEx"), ch);
    cs_stream_caps_t *mc = &caps->stream[0], *sc = &caps->stream[1];
    for (int b = 0; sc->present && b < 32 && b < cJSON_GetArraySize(ex); ++b) {
        unsigned m = mask_of(cJSON_GetArrayItem(ex, b)), ok = 0;
        int k = -1;
        for (int i = 0; i < mc->n_res; ++i)
            if (!strcmp(mc->res[i].name, cs_xm_res_bit(b))) k = i;
        if (k < 0 || !m) continue;
        for (int j = 0; j < 32; ++j)
            for (int i = 0; (m & 1u << j) && i < sc->n_res; ++i)
                if (!strcmp(sc->res[i].name, cs_xm_res_bit(j))) ok |= 1u << i;
        /* What it is set to now goes with what it is set to. */
        if (!strcmp(mc->res[k].name, s->stream[0].res.name)) {
            int i = cs_res_find(sc, &s->stream[1].res);
            if (i >= 0) ok |= 1u << i;
        }
        sc->with_main[k] = ok;
    }

    /* The power. OpenIPC answers a constant that is not its limit; nor is
     * one that the camera is over as it stands. */
    const cJSON *per = cJSON_GetArrayItem(item(o->enc_cap, "MaxEncodePowerPerChannel"), ch);
    long long p = mask_of(per);
    if (!p) p = num(item(o->enc_cap, "MaxEncodePower"), 0);
    caps->power = openipc ? 0 : p;
    for (int i = 0; i < CS_STREAMS && caps->power > 0; ++i)
        if (caps->stream[i].present && s->stream[i].on && s->stream[i].fps > cs_fps_max(caps, s, i)) caps->power = 0;

    /* VBR's bitrates: OpenIPC keeps the bitrate and answers quality 6 to
     * all of them, so its quality is the nearest to it. */
    if (CS_OFFERED(caps->stream[0].quality) && caps->stream[0].gop_secs) {
        caps->vbr_fps = pal ? 25 : 30;
        for (int i = 0; openipc && i < CS_STREAMS; ++i) {
            cs_stream_t v = s->stream[i];
            if (!caps->stream[i].present) continue;
            if (v.fps <= 0) v.fps = CS_FPS_USUAL;
            int q = cs_vbr_quality(caps, i, &v);
            if (q) s->stream[i].quality = q;
        }
    }
}

/* ---- writing --------------------------------------------------------------------------------- */

/* A field in the type it had: a hex string stays one, a boolean one. */
static void put_like(cJSON *o, const char *k, int v)
{
    const cJSON *old = item(o, k);
    if (!old) return;
    if (cJSON_IsString(old)) {
        char t[16];
        snprintf(t, sizeof t, "0x%08X", (unsigned)v);
        cJSON_ReplaceItemInObjectCaseSensitive(o, k, cJSON_CreateString(t));
    } else if (cJSON_IsBool(old)) {
        cJSON_ReplaceItemInObjectCaseSensitive(o, k, cJSON_CreateBool(v));
    } else {
        cJSON_ReplaceItemInObjectCaseSensitive(o, k, cJSON_CreateNumber(v));
    }
}

static void put_str(cJSON *o, const char *k, const char *v)
{
    if (o) cJSON_ReplaceItemInObjectCaseSensitive(o, k, cJSON_CreateString(v));
}

static void stream_apply(cJSON *fmt, const cs_stream_caps_t *c, const cs_stream_t *cur, const cs_stream_t *w)
{
    cJSON *vid = fmt ? cJSON_GetObjectItemCaseSensitive(fmt, "Video") : NULL;
    if (!c->present || !cJSON_IsObject(vid)) return;
    if (c->enable == CS_EN_SET && w->on != cur->on) put_like(fmt, "VideoEnable", w->on);
    if (c->audio && w->audio != cur->audio) put_like(fmt, "AudioEnable", w->audio);
    if (c->codecs && w->codec != cur->codec && w->codec >= 0)
        put_str(vid, "Compression", cs_codec_base(w->codec) == CS_CODEC_H265 ? "H.265" : "H.264");
    if (c->n_res && strcmp(w->res.name, cur->res.name) && w->res.name[0]) put_str(vid, "Resolution", w->res.name);
    if (CS_OFFERED(c->fps) && w->fps != cur->fps) put_like(vid, "FPS", w->fps);
    if (CS_OFFERED(c->bitrate) && w->bitrate != cur->bitrate) put_like(vid, "BitRate", w->bitrate);
    if (c->rcs && w->rc != cur->rc && w->rc >= 0) put_str(vid, "BitRateControl", w->rc == CS_RC_CBR ? "CBR" : "VBR");
    if (CS_OFFERED(c->gop) && w->gop != cur->gop) put_like(vid, "GOP", w->gop);
    if (CS_OFFERED(c->quality) && w->quality != cur->quality) put_like(vid, "Quality", w->quality);
}

static void title_apply(cJSON *attr, int sw, unsigned pos, const cs_osd_item_t *cur, const cs_osd_item_t *w)
{
    if (!cJSON_IsObject(attr)) return;
    if (sw && w->on != cur->on) {
        put_like(attr, "EncodeBlend", w->on);
        put_like(attr, "PreviewBlend", w->on);
    }
    cJSON *rp = cJSON_GetObjectItemCaseSensitive(attr, "RelativePos");
    if (pos && w->pos != cur->pos && w->pos >= 0 && w->pos != CS_POS_CUSTOM && cJSON_IsArray(rp) &&
        cJSON_GetArraySize(rp) >= 2) {
        int x, y;
        corner_xy(w->pos, &x, &y);
        cJSON_ReplaceItemInArray(rp, 0, cJSON_CreateNumber(x));
        cJSON_ReplaceItemInArray(rp, 1, cJSON_CreateNumber(y));
    }
}

unsigned cs_netip_apply(cJSON *color, cJSON *param, cJSON *paramex, cJSON *encode, cJSON *widget,
                        const cs_caps_t *caps, const cs_set_t *cur, const cs_set_t *want)
{
    cJSON *before[N_BASE] = { NULL }, *o[N_BASE] = { color, param, paramex, encode, widget };
    for (int i = 0; i < N_BASE; ++i) before[i] = o[i] ? cJSON_Duplicate(o[i], 1) : NULL;
    const cs_image_caps_t *ic = &caps->image;
    const cs_image_t *a = &cur->image, *b = &want->image;
    cJSON *cp = color ? cJSON_GetObjectItemCaseSensitive(color_section(color), "VideoColorParam") : NULL;
    if (CS_OFFERED(ic->brightness) && a->brightness != b->brightness) put_like(cp, "Brightness", b->brightness);
    if (CS_OFFERED(ic->contrast) && a->contrast != b->contrast) put_like(cp, "Contrast", b->contrast);
    if (CS_OFFERED(ic->saturation) && a->saturation != b->saturation) put_like(cp, "Saturation", b->saturation);
    if (CS_OFFERED(ic->hue) && a->hue != b->hue) put_like(cp, "Hue", b->hue);
    if (CS_OFFERED(ic->sharpness) && a->sharpness != b->sharpness) put_like(cp, "Acutance", b->sharpness << 8 | b->sharpness);
    if (ic->daynight && a->daynight != b->daynight)
        put_like(param, "DayNightColor", b->daynight);
    if (ic->mirror && a->mirror != b->mirror) put_like(param, "PictureMirror", b->mirror);
    if (ic->flip && a->flip != b->flip) put_like(param, "PictureFlip", b->flip);
    cJSON *bt = paramex ? cJSON_GetObjectItemCaseSensitive(paramex, "BroadTrends") : NULL;
    if (ic->wdr && a->wdr != b->wdr) put_like(bt, "AutoGain", b->wdr);
    if (CS_OFFERED(ic->wdr_level) && a->wdr_level != b->wdr_level) put_like(bt, "Gain", b->wdr_level);
    if (encode) {
        stream_apply(cJSON_GetObjectItemCaseSensitive(encode, "MainFormat"), &caps->stream[0], &cur->stream[0],
                     &want->stream[0]);
        stream_apply(cJSON_GetObjectItemCaseSensitive(encode, "ExtraFormat"), &caps->stream[1], &cur->stream[1],
                     &want->stream[1]);
    }
    if (widget) {
        cJSON *ct = cJSON_GetObjectItemCaseSensitive(widget, "ChannelTitle");
        if (caps->osd.name_len && strcmp(cur->osd.name, want->osd.name)) put_str(ct, "Name", want->osd.name);
        title_apply(cJSON_GetObjectItemCaseSensitive(widget, "ChannelTitleAttribute"), caps->osd.name_switch,
                    caps->osd.positions, &cur->osd.title, &want->osd.title);
        title_apply(cJSON_GetObjectItemCaseSensitive(widget, "TimeTitleAttribute"), caps->osd.time_switch,
                    caps->osd.positions, &cur->osd.time, &want->osd.time);
    }
    unsigned changed = 0;
    for (int i = 0; i < N_BASE; ++i) {
        if (o[i] && !cJSON_Compare(before[i], o[i], 1)) changed |= 1u << i;
        cJSON_Delete(before[i]);
    }
    return changed;
}

int cs_netip_apply_smart(cJSON *smart, const cs_caps_t *caps, const cs_set_t *cur, const cs_set_t *want)
{
    int changed = 0;
    for (int i = 0; i < CS_STREAMS; ++i) {
        int a = cs_codec_smart(cur->stream[i].codec), b = cs_codec_smart(want->stream[i].codec);
        if (!caps->stream[i].present || !want->stream[i].on || a == b) continue;
        /* "++" is on top of "+": both on */
        put_like(cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(smart, "Smart264V2"), i), "SmartH264", b > 0);
        put_like(cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(smart, "Smart264PlusV2"), i), "SmartH264Plus", b > 1);
        changed = 1;
    }
    return changed;
}

/* ---- the masks and the regions of interest ------------------------------------------------------ */

static int area_of(int l, int t, int r, int b, cs_area_t *a)
{
    *a = (cs_area_t){ edge_to(l), edge_to(t), 0, 0, 0 };
    a->w = edge_to(r) - a->x;
    a->h = edge_to(b) - a->y;
    return a->w > 0 && a->h > 0;
}

void cs_netip_parse_areas(const cs_netip_areas_t *o, cs_caps_t *caps, cs_set_t *s)
{
    const cJSON *covers = item(o->widget, "Covers"), *it;
    int most = num(item(o->blind, "BlindCoverNum"), 0);
    /* OpenIPC lists masks it does not draw, and says it has one: a mask
     * that hides nothing is worse than none. */
    if (most == 1 && is_openipc(o->sysinfo)) most = 0;
    if (cJSON_IsArray(covers) && most > 0) {
        if (most > cJSON_GetArraySize(covers)) most = cJSON_GetArraySize(covers);
        caps->masks.max = most < CS_AREAS ? most : CS_AREAS;
        cJSON_ArrayForEach(it, covers) {
            const cJSON *p = item(it, "RelativePos");
            if (s->masks.n >= caps->masks.max || !on(item(it, "EncodeBlend")) || cJSON_GetArraySize(p) < 4) continue;
            int v[4];
            for (int i = 0; i < 4; ++i) v[i] = num(cJSON_GetArrayItem(p, i), 0);
            if (area_of(v[0], v[1], v[2], v[3], &s->masks.a[s->masks.n])) ++s->masks.n;
        }
    }
    most = num(item(o->roi_cap, "RegionNum"), 0);
    const cJSON *list = item(o->roi, "ROIList");
    if (!cJSON_IsArray(list) || most <= 0) return;
    caps->roi.max = most < CS_AREAS ? most : CS_AREAS;
    caps->roi.level = range(0, 5);
    cJSON_ArrayForEach(it, list) {
        cs_area_t *a = &s->roi.a[s->roi.n];
        int x = num(item(it, "X"), 0), y = num(item(it, "Y"), 0);
        if (s->roi.n >= caps->roi.max) break;
        if (!on(item(it, "Enable")) || !area_of(x, y, x + num(item(it, "Width"), 0), y + num(item(it, "Height"), 0), a)) continue;
        a->level = num(item(it, "Level"), 0);
        ++s->roi.n;
    }
}

unsigned cs_netip_apply_areas(const cs_netip_areas_t *o, const cs_caps_t *caps, const cs_set_t *cur, const cs_set_t *want)
{
    unsigned changed = 0;
    if (caps->masks.max > 0 && memcmp(&cur->masks, &want->masks, sizeof cur->masks)) {
        cJSON *it;
        int i = 0;
        cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(o->widget, "Covers")) {
            int use = i < want->masks.n;
            put_like(it, "EncodeBlend", use);
            if (use) {
                const cs_area_t *a = &want->masks.a[i];
                const int v[4] = { edge_xm(a->x), edge_xm(a->y), edge_xm(a->x + a->w), edge_xm(a->y + a->h) };
                cJSON_ReplaceItemInObjectCaseSensitive(it, "RelativePos", cJSON_CreateIntArray(v, 4));
            }
            ++i;
        }
        changed |= 1u << O_WIDGET;
    }
    if (caps->roi.max > 0 && memcmp(&cur->roi, &want->roi, sizeof cur->roi)) {
        cJSON *list = cJSON_GetObjectItemCaseSensitive(o->roi, "ROIList");
        while (cJSON_GetArraySize(list) < want->roi.n) cJSON_AddItemToArray(list, cJSON_CreateObject());
        for (int i = 0; i < cJSON_GetArraySize(list); ++i) {
            cJSON *it = cJSON_GetArrayItem(list, i);
            const cs_area_t *a = &want->roi.a[i];
            int use = i < want->roi.n, x = use ? edge_xm(a->x) : 0, y = use ? edge_xm(a->y) : 0;
            const struct { const char *k; int v; } F[] = {
                { "Level", use ? a->level : 0 }, { "X", x }, { "Y", y },
                { "Width", use ? edge_xm(a->x + a->w) - x : 0 }, { "Height", use ? edge_xm(a->y + a->h) - y : 0 },
            };
            if (!item(it, "Enable")) cJSON_AddBoolToObject(it, "Enable", use);
            else put_like(it, "Enable", use);
            for (size_t k = 0; use && k < sizeof F / sizeof F[0]; ++k) {
                if (!item(it, F[k].k)) cJSON_AddNumberToObject(it, F[k].k, F[k].v);
                else put_like(it, F[k].k, F[k].v);
            }
        }
        put_like(o->roi, "ROINum", caps->roi.max);
        changed |= 1u << O_ROI;
    }
    return changed;
}

/* ---- light and parameters -------------------------------------------------------------------- */

/* The ones that are one field of one object: its name (in `sub` when it
 * is deeper), its range, or for a choice the camera's value of each name. */
typedef struct {
    int         id, obj;
    const char *sub, *key;
    int         lo, hi;
    int         wire[4];                /* CHOICE */
} xm_field_t;

static const xm_field_t XF[] = {
    { CS_X_WHITE_LEVEL, O_WHITE, NULL, "Brightness", 0, 100, { 0 } },
    { CS_X_WHITE_SECS, O_WHITE, "MoveTrigLight", "Duration", 1, 60, { 0 } },
    { CS_X_WHITE_SENS, O_WHITE, "MoveTrigLight", "Level", 1, 5, { 0 } },
    { CS_X_WHITE_HOURS, O_WHITE, "WorkPeriod", "Enable", 0, 1, { 0 } },
    { CS_X_BACKLIGHT, O_PARAM, NULL, "BLCMode", 0, 2, { 0, 1, 2 } },
    { CS_X_OVEREXPOSURE, O_PARAMEX, NULL, "PreventOverExpo", 0, 1, { 0 } },
    { CS_X_HIGHLIGHT, O_PARAMEX, NULL, "LightRestrainLevel", 0, 255, { 0 } },
    { CS_X_IRCUT, O_PARAM, NULL, "IRCUTMode", 0, 1, { 0, 1 } },
    { CS_X_IRCUT_SWAP, O_PARAM, NULL, "IrcutSwap", 0, 1, { 0 } },
    { CS_X_DN_SWITCH, O_PARAMEX, "DayNightSwitch", "SwitchMode", 0, 3, { 0, 1, 2, 3 } },
    { CS_X_DN_SENS, O_PARAMEX, NULL, "AutomaticAdjustment", 1, 5, { 0 } },
    { CS_X_SPECIAL_NIGHT, O_NIGHT, NULL, "enable", 0, 1, { 0 } },
    { CS_X_DN_LEVEL, O_PARAM, NULL, "DncThr", 10, 50, { 0 } },
    { CS_X_EXP_MIN, O_PARAM, "ExposureParam", "LeastTime", 0, 1, { 0 } },
    { CS_X_EXP_MAX, O_PARAM, "ExposureParam", "MostTime", 0, 1, { 0 } },
    { CS_X_EXP_LEVEL, O_PARAM, NULL, "ElecLevel", 0, 100, { 0 } },
    { CS_X_AE_SPEED, O_PARAM, NULL, "AeSensitivity", 1, 10, { 0 } },
    { CS_X_METERING, O_PARAMEX, NULL, "AeMeansure", 0, 1, { 0, 1 } },
    { CS_X_AGC, O_PARAM, "GainParam", "AutoGain", 0, 1, { 0 } },
    { CS_X_GAIN, O_PARAM, "GainParam", "Gain", 0, 100, { 0 } },
    { CS_X_SLOW, O_PARAM, NULL, "EsShutter", 0, 3, { 0, 2, 4, 6 } },
    { CS_X_IRIS, O_PARAM, NULL, "ApertureMode", 0, 1, { 0 } },
    { CS_X_WB, O_PARAM, NULL, "WhiteBalance", 0, 2, { 0, 1, 2 } },
    { CS_X_FLICKER, O_PARAM, NULL, "RejectFlicker", 0, 1, { 0 } },
    { CS_X_NR_DAY, O_PARAM, NULL, "Day_nfLevel", 0, 5, { 0 } },
    { CS_X_NR_NIGHT, O_PARAM, NULL, "Night_nfLevel", 0, 5, { 0 } },
    { CS_X_DEFOG, O_FOG, NULL, "enable", 0, 1, { 0 } },
    { CS_X_DEFOG_LEVEL, O_FOG, NULL, "level", 0, 100, { 0 } },
    { CS_X_DIS, O_PARAMEX, NULL, "Dis", 0, 1, { 0 } },
    { CS_X_LDC, O_PARAMEX, NULL, "Ldc", 0, 1, { 0 } },
    { CS_X_LOW_LIGHT, O_PARAMEX, NULL, "LowLuxMode", 0, 1, { 0 } },
    { CS_X_CORRIDOR, O_PARAMEX, NULL, "CorridorMode", 0, 3, { 0, 1, 2, 3 } },
    { CS_X_VOLUME, O_VOLUME, NULL, "LeftVolume", 0, 100, { 0 } },
};
#define N_XF ((int)(sizeof XF / sizeof XF[0]))

/* WhiteLight.WorkMode and ParamEx.Style, by cs_x_def's names. */
static const char *const WORKMODE[] = { "Auto", "KeepOpen", "Timing", "Close", "Intelligent", "Atmosphere", "Glint" };
#define WM_N ((int)(sizeof WORKMODE / sizeof WORKMODE[0]))
static const char *const STYLES[] = { "typedefault", "type1", "type2" };
#define WM_AUTO  0
#define WM_CLOSE 3
#define WM_SMART 4
#define WM_MOOD  5
#define WM_MUSIC 6

static int word_of(const char *const *t, int n, const cJSON *v)
{
    for (int i = 0; cJSON_IsString(v) && i < n; ++i)
        if (!strcasecmp(v->valuestring, t[i])) return i;
    return -1;
}

static cJSON *x_obj(const cs_netip_x_t *o, int obj)
{
    switch (obj) {
    case O_PARAM: return o->param;
    case O_PARAMEX: return o->paramex;
    case O_WHITE: return o->white;
    case O_FOG: return o->fog;
    case O_NIGHT: return o->night;
    default: return o->volume;
    }
}

/* What the camera says it has beside the field being there: some answer
 * a field they do nothing with. `dn`: the day/night modes offered. */
static int x_has(const cs_netip_x_t *o, unsigned dn, int id)
{
    const cJSON *fn = item(o->sysfn, "OtherFunction");
    /* A light vigil can set has a brightness: OpenIPC's majestic answers
     * the object without one, and has no light. */
    int light = item(o->white, "Brightness") &&
                (on(item(fn, "SupportCameraWhiteLight")) || on(item(fn, "SupportDoubleLightBulb")) ||
                 on(item(fn, "SupportMusicLightBulb")) || on(item(o->cam_cap, "SupportIntellDoubleLight")));
    int box = on(item(fn, "SupportDoubleLightBoxCamera"));
    switch (id) {
    case CS_X_WHITE_LEVEL:
    case CS_X_WHITE_SECS:
    case CS_X_WHITE_SENS: return light;
    /* With both lights the day/night mode says which is lit. */
    case CS_X_WHITE: return light && !on(item(o->cam_cap, "SupportIntellDoubleLight"));
    case CS_X_WHITE_HOURS: return light && on(item(fn, "SupportFullColorLightWorkPeriod"));
    case CS_X_DN_SWITCH: return on(item(o->cam_cap, "SupManualSwitchDayNight"));
    case CS_X_DN_SENS: return box || dn >> CS_DN_SMART;
    case CS_X_DN_LEVEL: return !box || !item(o->paramex, "AutomaticAdjustment");
    case CS_X_SPECIAL_NIGHT: return on(item(fn, "SpecialNight"));
    case CS_X_VOLUME: return on(item(fn, "SupportSetVolume"));
    case CS_X_OVEREXPOSURE: return on(item(o->cam_cap, "SupportPreventOverExpo"));
    case CS_X_LOW_LIGHT: return on(item(fn, "SupportLowLuxMode"));
    case CS_X_CORRIDOR: return on(item(fn, "SupportCorridorMode"));
    case CS_X_STYLE: return on(item(fn, "SupportCamareStyle"));
    default: return 1;
    }
}

/* The day/night modes a camera has. Automatic, colour and black and white
 * always: newer firmware asks its clients to hide them where there are two
 * lights (SupportHideNormalDLMode, or a CameraDayLightModes without them),
 * and there are places that need the one or the other all day. */
static unsigned dn_modes(const cs_netip_x_t *o)
{
    const cJSON *fn = item(o->sysfn, "OtherFunction"), *soft = item(fn, "SupportSoftPhotosensitive"), *it;
    const unsigned plain = 1u << CS_DN_AUTO | 1u << CS_DN_DAY | 1u << CS_DN_NIGHT;
    unsigned m = 0;
    cJSON_ArrayForEach(it, o->dn_modes) {
        int v = num(item(it, "value"), -1);
        if (v >= 0 && v < CS_DN_N) m |= 1u << v;        /* the same order */
    }
    if (m) return m | plain;
    int both = on(item(o->cam_cap, "SupportIntellDoubleLight")) || on(item(fn, "SupportDoubleLightBoxCamera"));
    m = plain;
    if (both) m |= 1u << CS_DN_SMART;
    if (soft ? on(soft) : both) m |= 1u << CS_DN_WHITE | 1u << CS_DN_IR;
    if (on(item(fn, "SupportPlateDetect"))) m |= 1u << CS_DN_PLATE;
    return m;
}

/* The hours of the day, "0 07:00:00-18:00:00", in minutes; 24:00 as 0. */
static int day_hours(const cJSON *paramex, int *from, int *to)
{
    const cJSON *t = item(item(paramex, "DayNightSwitch"), "KeepDayPeriod");
    int h0, m0, h1, m1;
    if (!cJSON_IsString(t) || sscanf(t->valuestring, "%*d %2d:%2d:%*2d-%2d:%2d", &h0, &m0, &h1, &m1) != 4) return 0;
    if (h0 < 0 || h0 > 24 || m0 < 0 || m0 > 59 || h1 < 0 || h1 > 24 || m1 < 0 || m1 > 59) return 0;
    *from = (h0 * 60 + m0) % (24 * 60);
    *to = (h1 * 60 + m1) % (24 * 60);
    return 1;
}

static int add_shutter(cs_x_caps_t *c, int us)
{
    if (us <= 0 || c->n_shutters >= CS_SHUTTERS) return 0;
    for (int i = 0; i < c->n_shutters; ++i)
        if (c->shutter[i] == us) return 0;
    c->shutter[c->n_shutters++] = us;
    return 1;
}

void cs_netip_parse_x(const cs_netip_x_t *o, cs_caps_t *caps, cs_set_t *s)
{
    cs_x_caps_t *c = &caps->x;
    int *v = s->x.v;
    if (caps->image.daynight) caps->image.daynight = dn_modes(o) | (s->image.daynight >= 0 ? 1u << s->image.daynight : 0);
    unsigned dn = caps->image.daynight;
    /* ExposureParam.Level: 0 automatic, else 1 + the index into Speeds. */
    const cJSON *ep = item(o->param, "ExposureParam"), *sp;
    cJSON_ArrayForEach(sp, item(o->cam_cap, "Speeds"))
        if (!add_shutter(c, num(sp, 0))) break;         /* an index is lost past it */
    c->n_fixed = c->n_shutters;
    if (item(ep, "Level") && c->n_fixed) {
        int l = num(item(ep, "Level"), 0);
        c->r[CS_X_EXPOSURE] = range(0, c->shutter[0]);
        v[CS_X_EXPOSURE] = l <= 0 ? 0 : l <= c->n_fixed ? c->shutter[l - 1] : -1;
    }
    for (int i = 0; i < N_XF; ++i) {
        const xm_field_t *f = &XF[i];
        const cJSON *ob = x_obj(o, f->obj), *it = item(f->sub ? item(ob, f->sub) : ob, f->key);
        const cs_x_def_t *d = cs_x_def(f->id);
        if (!it || !x_has(o, dn, f->id)) continue;
        int w = num(it, 0);
        if (d->kind == CS_K_SHUTTER) {
            if (!c->n_fixed) continue;
            add_shutter(c, w);                          /* what it has now may be none of Speeds */
            c->r[f->id] = range(0, c->shutter[0]);
            v[f->id] = w;
        } else if (d->kind == CS_K_CHOICE) {
            v[f->id] = -1;
            for (int k = 0; k <= f->hi && k < 4; ++k) {
                c->opts[f->id] |= 1u << k;
                if (f->wire[k] == w) v[f->id] = k;
            }
            c->r[f->id] = range(f->lo, f->hi);
        } else {
            /* A value past the range is the camera's all the same. */
            int hi = f->id == CS_X_WHITE_SECS && on(item(item(o->sysfn, "OtherFunction"), "SupportDoubleLightBoxCamera"))
                         ? 120 : f->hi;
            c->r[f->id] = d->kind == CS_K_BOOL ? range(0, 1) : range(w < f->lo ? w : f->lo, w > hi ? w : hi);
            v[f->id] = d->kind == CS_K_BOOL ? w != 0 : w;
        }
    }
    if (item(o->white, "WorkMode") && x_has(o, dn, CS_X_WHITE)) {
        const cJSON *fn = item(o->sysfn, "OtherFunction");
        int now = word_of(WORKMODE, WM_N, item(o->white, "WorkMode"));
        c->r[CS_X_WHITE] = range(0, WM_N - 1);
        v[CS_X_WHITE] = now;
        c->opts[CS_X_WHITE] = (1u << WM_SMART) - 1;
        if (on(item(fn, "SupportDoubleLightBulb"))) c->opts[CS_X_WHITE] |= 1u << WM_SMART;
        if (on(item(fn, "SupportMusicLightBulb"))) c->opts[CS_X_WHITE] |= 1u << WM_MOOD | 1u << WM_MUSIC;
        if (now >= 0) c->opts[CS_X_WHITE] |= 1u << now;
    }
    if (CS_OFFERED(c->r[CS_X_WHITE]) || CS_OFFERED(c->r[CS_X_WHITE_HOURS])) {
        const cJSON *wp = item(o->white, "WorkPeriod");
        if (item(wp, "SHour") && item(wp, "SMinute") && item(wp, "EHour") && item(wp, "EMinute")) {
            c->r[CS_X_WHITE_FROM] = c->r[CS_X_WHITE_TO] = range(0, 24 * 60 - 1);
            v[CS_X_WHITE_FROM] = num(item(wp, "SHour"), 0) * 60 + num(item(wp, "SMinute"), 0);
            v[CS_X_WHITE_TO] = num(item(wp, "EHour"), 0) * 60 + num(item(wp, "EMinute"), 0);
        }
    }
    int from, to;
    if (CS_OFFERED(c->r[CS_X_DN_SWITCH]) && day_hours(o->paramex, &from, &to)) {
        c->r[CS_X_DAY_FROM] = c->r[CS_X_DAY_TO] = range(0, 24 * 60 - 1);
        v[CS_X_DAY_FROM] = from;
        v[CS_X_DAY_TO] = to;
    }
    if (cJSON_IsString(item(o->paramex, "Style")) && x_has(o, dn, CS_X_STYLE)) {
        c->r[CS_X_STYLE] = range(0, 2);
        c->opts[CS_X_STYLE] = 7;
        v[CS_X_STYLE] = word_of(STYLES, 3, item(o->paramex, "Style"));
    }
}

unsigned cs_netip_apply_x(const cs_netip_x_t *o, const cs_caps_t *caps, const cs_set_t *cur, const cs_set_t *want)
{
    static const int OBJ[] = { O_PARAM, O_PARAMEX, O_WHITE, O_FOG, O_NIGHT, O_VOLUME };
    enum { N = sizeof OBJ / sizeof OBJ[0] };
    cJSON *before[N_OBJ] = { NULL };
    for (int i = 0; i < N; ++i)
        if (x_obj(o, OBJ[i])) before[OBJ[i]] = cJSON_Duplicate(x_obj(o, OBJ[i]), 1);
    const cs_x_caps_t *c = &caps->x;
    const int *a = cur->x.v, *b = want->x.v;
#define CHANGED(id) (CS_OFFERED(c->r[id]) && a[id] != b[id] && b[id] >= 0)
    for (int i = 0; i < N_XF; ++i) {
        const xm_field_t *f = &XF[i];
        if (!CHANGED(f->id)) continue;
        cJSON *ob = x_obj(o, f->obj);
        if (f->sub && ob) ob = cJSON_GetObjectItemCaseSensitive(ob, f->sub);
        put_like(ob, f->key, cs_x_def(f->id)->kind == CS_K_CHOICE ? f->wire[b[f->id] & 3] : b[f->id]);
    }
    if (CHANGED(CS_X_EXPOSURE))
        for (int k = 0; k <= c->n_fixed; ++k)
            if (b[CS_X_EXPOSURE] == (k ? c->shutter[k - 1] : 0)) {
                put_like(cJSON_GetObjectItemCaseSensitive(o->param, "ExposureParam"), "Level", k);
                break;
            }
    if (CHANGED(CS_X_WHITE)) put_str(o->white, "WorkMode", WORKMODE[b[CS_X_WHITE]]);
    cJSON *wp = o->white ? cJSON_GetObjectItemCaseSensitive(o->white, "WorkPeriod") : NULL;
    if (CHANGED(CS_X_WHITE_FROM)) {
        put_like(wp, "SHour", b[CS_X_WHITE_FROM] / 60);
        put_like(wp, "SMinute", b[CS_X_WHITE_FROM] % 60);
    }
    if (CHANGED(CS_X_WHITE_TO)) {
        put_like(wp, "EHour", b[CS_X_WHITE_TO] / 60);
        put_like(wp, "EMinute", b[CS_X_WHITE_TO] % 60);
    }
    if (CHANGED(CS_X_DAY_FROM) || CHANGED(CS_X_DAY_TO)) {
        /* to midnight: 24:00, not an end before the start */
        int from = b[CS_X_DAY_FROM], to = b[CS_X_DAY_TO] ? b[CS_X_DAY_TO] : 24 * 60;
        char t[40];
        snprintf(t, sizeof t, "0 %02d:%02d:00-%02d:%02d:00", from / 60 % 24, from % 60, to / 60 % 25, to % 60);
        put_str(cJSON_GetObjectItemCaseSensitive(o->paramex, "DayNightSwitch"), "KeepDayPeriod", t);
    }
    if (CHANGED(CS_X_VOLUME)) put_like(o->volume, "RightVolume", b[CS_X_VOLUME]);
    if (CHANGED(CS_X_STYLE)) put_str(o->paramex, "Style", STYLES[b[CS_X_STYLE]]);
#undef CHANGED
    /* The two-light modes are in both places, and the camera keeps them alike. */
    int dn = want->image.daynight;
    if (caps->image.daynight && dn != cur->image.daynight && dn >= CS_DN_SMART && dn <= CS_DN_IR && item(o->white, "WorkMode"))
        put_str(o->white, "WorkMode", WORKMODE[dn == CS_DN_SMART ? WM_SMART : dn == CS_DN_WHITE ? WM_AUTO : WM_CLOSE]);
    unsigned changed = 0;
    for (int i = 0; i < N; ++i) {
        if (before[OBJ[i]] && !cJSON_Compare(before[OBJ[i]], x_obj(o, OBJ[i]), 1)) changed |= 1u << OBJ[i];
        cJSON_Delete(before[OBJ[i]]);
    }
    return changed;
}

/* ---- the backend ------------------------------------------------------------------------------ */

typedef struct {
    netip_ctl_t c;
    cJSON      *cfg[N_OBJ];             /* as read: the whole values, every channel */
    cJSON      *enc_cap, *cam_cap, *sysfn, *h264, *dn_modes;  /* abilities */
    cJSON      *sysinfo, *location;     /* the make; the TV standard */
    cJSON      *blind, *roi_cap;        /* how many masks, regions */
} raw_t;

/* What a camera can do does not change from one save to the next, and
 * asking takes most of a save's time: the abilities of the camera last
 * read whole, as text (the parsed ones take ten times the room). */
#define KEPT_N    9
#define KEPT_SECS 600
static struct {
    char   who[256];
    time_t t;
    char  *text[KEPT_N];
} g_kept;
static pthread_mutex_t g_kept_mu = PTHREAD_MUTEX_INITIALIZER;

static void kept_of(raw_t *r, cJSON **out[KEPT_N])
{
    cJSON **a[KEPT_N] = { &r->enc_cap, &r->cam_cap, &r->sysfn, &r->h264, &r->dn_modes, &r->sysinfo, &r->location,
                           &r->blind, &r->roi_cap };
    memcpy(out, a, sizeof a);
}

static void who_of(const netip_ctl_t *c, char *out, size_t cap)
{
    snprintf(out, cap, "%s:%d/%d %s", c->host, c->port, c->channel, c->user);
}

static void kept_put(raw_t *r)
{
    cJSON **a[KEPT_N];
    char *text[KEPT_N];
    kept_of(r, a);
    for (int i = 0; i < KEPT_N; ++i) text[i] = *a[i] ? cJSON_PrintUnformatted(*a[i]) : NULL;
    pthread_mutex_lock(&g_kept_mu);
    for (int i = 0; i < KEPT_N; ++i) {
        free(g_kept.text[i]);
        g_kept.text[i] = text[i];
    }
    who_of(&r->c, g_kept.who, sizeof g_kept.who);
    g_kept.t = clock_sync_mono();
    pthread_mutex_unlock(&g_kept_mu);
}

static int kept_get(raw_t *r)
{
    char who[256];
    cJSON **a[KEPT_N];
    kept_of(r, a);
    who_of(&r->c, who, sizeof who);
    pthread_mutex_lock(&g_kept_mu);
    int ok = !strcmp(who, g_kept.who) && clock_sync_mono() - g_kept.t < KEPT_SECS;
    for (int i = 0; ok && i < KEPT_N; ++i)
        if (g_kept.text[i]) *a[i] = cJSON_Parse(g_kept.text[i]);
    pthread_mutex_unlock(&g_kept_mu);
    return ok;
}

static void raw_free(raw_t *r)
{
    for (int i = 0; i < N_OBJ; ++i) cJSON_Delete(r->cfg[i]);
    cJSON_Delete(r->enc_cap);
    cJSON_Delete(r->cam_cap);
    cJSON_Delete(r->sysfn);
    cJSON_Delete(r->h264);
    cJSON_Delete(r->dn_modes);
    cJSON_Delete(r->sysinfo);
    cJSON_Delete(r->location);
    cJSON_Delete(r->blind);
    cJSON_Delete(r->roi_cap);
    netip_ctl_close(&r->c);
}

/* This channel's part of a configuration (an array, a channel each, or the
 * object itself). */
static cJSON *of_channel(cJSON *v, int ch)
{
    if (cJSON_IsArray(v)) return cJSON_GetArrayItem(v, ch);
    return cJSON_IsObject(v) ? v : NULL;
}

/* Questions to be asked together, and where each answer goes. */
typedef struct {
    netip_ask_t q[NETIP_ASK_MAX];
    cJSON     **to[NETIP_ASK_MAX];
    int         must[NETIP_ASK_MAX];    /* no answer to it: the camera cannot be read */
    int         n, silent;
} ask_t;

static void ask_add(ask_t *a, int id, const char *name, cJSON **to, int must)
{
    if (a->n >= NETIP_ASK_MAX) return;
    a->q[a->n] = (netip_ask_t){ .id = id, .name = name };
    a->to[a->n] = to;
    a->must[a->n++] = must;
}

/* 0, or -1 with `err`. A camera that does not take them together is asked
 * one by one; an old one may not answer a name it does not know at all: it
 * has not got it, and is not asked for the others few cameras have. */
static int ask_all(raw_t *r, ask_t *a, char *err, size_t cap)
{
    char e[160];
    if (!a->n) return 0;
    if (netip_ctl_ask(&r->c, a->q, a->n, err, cap) < 0) return -1;
    int rc = 0;
    for (int i = 0; i < a->n; ++i) {
        netip_ask_t *q = &a->q[i];
        if (q->got == NETIP_ASK_NOT && rc == 0 && (a->must[i] || !a->silent)) {
            q->v = netip_ctl_get(&r->c, q->id, q->name, &q->ret, e, sizeof e);
            if (q->ret < 0 && r->c.fd < 0) {
                a->silent = 1;
                if (a->must[i]) {
                    snprintf(err, cap, "%s", e);
                    rc = -1;
                }
            }
        }
        *a->to[i] = q->v;
    }
    return rc;
}

/* The objects of the parts `parts` (all for a read). 0, 1 none at all, -1. */
static int raw_read(raw_t *r, const cs_camera_t *cam, const volatile int *quit, unsigned parts, char *err, size_t cap)
{
    memset(r, 0, sizeof *r);
    if (netip_ctl_init(&r->c, &cam->addr, quit, err, cap) < 0) return -1;
    int kept = parts != CS_PARTS && kept_get(r);
    if (netip_ctl_login(&r->c, err, cap) < 0) return -1;
#define XPARTS (CS_PART_LIGHT | CS_PART_PARAM)
    static const unsigned PART_OF[N_OBJ] = { CS_PART_IMAGE, CS_PART_IMAGE | XPARTS, CS_PART_IMAGE | XPARTS, CS_PART_ENC,
                                             CS_PART_OSD | CS_PART_MASKS, CS_PART_IMAGE | CS_PART_LIGHT, CS_PART_PARAM,
                                             0, 0, 0, 0 };
    const struct { int id; const char *name; unsigned parts; cJSON **to; } ABILITY[] = {
        { NETIP_ABILITY_GET, "EncodeCapability", CS_PART_ENC, &r->enc_cap },
        { NETIP_ABILITY_GET, "Camera", CS_PART_IMAGE | XPARTS, &r->cam_cap },
        { NETIP_ABILITY_GET, "SystemFunction", CS_PART_IMAGE | XPARTS | CS_PART_ENC | CS_PART_ROI, &r->sysfn },
        { NETIP_CONFIG_GET, "General.Location", CS_PART_ENC, &r->location },
        { NETIP_SYSINFO, "SystemInfo", CS_PART_ENC | CS_PART_MASKS, &r->sysinfo },
    };
    /* All together: a camera takes as long to one answer as to all. */
    ask_t a = { 0 };
    for (int i = 0; i < N_OBJ; ++i)
        if (parts & PART_OF[i]) ask_add(&a, NETIP_CONFIG_GET, CFG[i], &r->cfg[i], i < O_WHITE);
    for (size_t i = 0; i < sizeof ABILITY / sizeof ABILITY[0]; ++i)
        if (!kept && (parts & ABILITY[i].parts)) ask_add(&a, ABILITY[i].id, ABILITY[i].name, ABILITY[i].to, i == 0);
    if (ask_all(r, &a, err, cap) < 0) return -1;
    int any = 0;
    for (int i = 0; i < N_OBJ; ++i) any |= of_channel(r->cfg[i], r->c.channel) != NULL;
    /* The rest: of a camera that says it has them, the encoding's of one
     * that has an encoding. */
    const cJSON *fn = item(r->sysfn, "OtherFunction");
    int enc = (parts & CS_PART_ENC) && of_channel(r->cfg[O_ENCODE], r->c.channel);
    int smart = enc && on(item(item(r->sysfn, "EncodeFunction"), "SmartH264"));
    int masks = (parts & CS_PART_MASKS) && cJSON_GetArraySize(item(of_channel(r->cfg[O_WIDGET], r->c.channel), "Covers")) > 0;
    int roi = (parts & CS_PART_ROI) && on(item(item(r->sysfn, "EncodeFunction"), "SupportROI"));
    const struct { int id; const char *name; int ask; cJSON **to; } MORE[] = {
        { NETIP_ABILITY_GET, "BlindCapability", masks, &r->blind },
        { NETIP_ABILITY_GET, "ROIRuleLimitAbility", roi, &r->roi_cap },
        { NETIP_CONFIG_GET, CFG[O_ROI], roi, &r->cfg[O_ROI] },
        { NETIP_CONFIG_GET, CFG[O_SMART], smart, &r->cfg[O_SMART] },
        { NETIP_ABILITY_GET, "Encode264ability", smart, &r->h264 },
        { NETIP_ABILITY_GET, "CameraDayLightModes",
          (parts & (CS_PART_IMAGE | XPARTS)) && on(item(fn, "SupportListCameraDayLightModes")), &r->dn_modes },
        { NETIP_CONFIG_GET, CFG[O_NIGHT], (parts & CS_PART_LIGHT) && on(item(fn, "SpecialNight")), &r->cfg[O_NIGHT] },
        { NETIP_CONFIG_GET, CFG[O_VOLUME], (parts & CS_PART_PARAM) && on(item(fn, "SupportSetVolume")), &r->cfg[O_VOLUME] },
    };
    a.n = 0;
    for (size_t i = 0; any && i < sizeof MORE / sizeof MORE[0]; ++i)
        if (MORE[i].ask && (!kept || MORE[i].id == NETIP_CONFIG_GET)) ask_add(&a, MORE[i].id, MORE[i].name, MORE[i].to, 0);
    if (ask_all(r, &a, err, cap) < 0) return -1;
    if (!any) {
        snprintf(err, cap, "the camera answers none of its image, encoding or OSD settings over NETIP");
        return 1;
    }
    if (parts == CS_PARTS && !a.silent) kept_put(r);
    return 0;
}

static cs_netip_x_t x_of(raw_t *r)
{
    int c = r->c.channel;
    return (cs_netip_x_t){ of_channel(r->cfg[O_PARAM], c), of_channel(r->cfg[O_PARAMEX], c),
                           of_channel(r->cfg[O_WHITE], c), of_channel(r->cfg[O_FOG], c), r->cam_cap, r->sysfn,
                           of_channel(r->cfg[O_NIGHT], c), of_channel(r->cfg[O_VOLUME], c), r->dn_modes };
}

static cs_netip_areas_t areas_of(raw_t *r)
{
    return (cs_netip_areas_t){ of_channel(r->cfg[O_WIDGET], r->c.channel), of_channel(r->cfg[O_ROI], r->c.channel),
                               r->blind, r->roi_cap, r->sysinfo };
}

static void parse_raw(raw_t *r, cs_caps_t *caps, cs_set_t *set)
{
    int c = r->c.channel;
    cs_netip_parse(of_channel(r->cfg[O_COLOR], c), of_channel(r->cfg[O_PARAM], c), of_channel(r->cfg[O_PARAMEX], c),
                   of_channel(r->cfg[O_ENCODE], c), of_channel(r->cfg[O_WIDGET], c), r->enc_cap, c, caps, set);
    cs_netip_enc_t e = { of_channel(r->cfg[O_SMART], c), r->enc_cap, r->sysfn, r->h264, r->sysinfo, r->location };
    cs_netip_parse_enc(&e, c, caps, set);
    cs_netip_x_t x = x_of(r);
    cs_netip_parse_x(&x, caps, set);
    cs_netip_areas_t a = areas_of(r);
    cs_netip_parse_areas(&a, caps, set);
}

static int nfits(const cs_camera_t *cam) { return cam_is(&cam->addr, "netip") ? 2 : cam_is(&cam->addr, "dahua") ? 0 : 1; }

static int nread(const cs_camera_t *cam, const volatile int *quit, unsigned parts, cs_caps_t *caps, cs_set_t *set,
                 char *err, size_t cap)
{
    (void)parts;                        /* whole: its abilities are kept from a whole read */
    raw_t r;
    int rc = raw_read(&r, cam, quit, CS_PARTS, err, cap);
    if (rc == 0) parse_raw(&r, caps, set);
    raw_free(&r);
    return rc;
}

/* XM's answers in words (python-dvr's table). */
static const char *ret_words(int ret)
{
    switch (ret) {
    case 103: return "illegal request";
    case 107: return "no permission";
    case 117: return "message format error";
    case 502: return "command is invalid";
    case 604: return "file write error";
    case 605: return "feature not supported";
    case 606: return "verification failed";
    case 607: return "configuration does not exist";
    case 608: return "configuration parse error";
    default: return "refused";
    }
}

/* The objects `which` again, on the connection there is. 0, or -1. */
static int reread(raw_t *r, unsigned which)
{
    char e[160];
    int ret;
    for (int i = 0; i < N_OBJ; ++i) {
        if (!(which & 1u << i)) continue;
        cJSON *v = r->c.fd >= 0 ? netip_ctl_get(&r->c, NETIP_CONFIG_GET, CFG[i], &ret, e, sizeof e) : NULL;
        if (!v) return -1;
        cJSON_Delete(r->cfg[i]);
        r->cfg[i] = v;
    }
    return 0;
}

static int nsave(const cs_camera_t *cam, const volatile int *quit, unsigned parts, const cs_set_t *base,
                 const cs_set_t *want, cs_caps_t *caps_out, cs_set_t *got, unsigned *back, char refused[][160], int max,
                 int *n_refused)
{
    raw_t r;
    char err[160];
    *back = 0;
    /* The day/night mode moves the white light's too. */
    if (parts & CS_PART_IMAGE) parts |= CS_PART_LIGHT;
    int rc = raw_read(&r, cam, quit, parts, err, sizeof err);
    if (rc != 0) {
        cs_refuse(refused, max, n_refused, "netip: %s", err);
        raw_free(&r);
        return -1;
    }
    cs_caps_t *caps = malloc(sizeof *caps);
    cs_set_t *now = malloc(sizeof *now), *w = malloc(sizeof *w);
    if (!caps || !now || !w) {
        free(caps);
        free(now);
        free(w);
        raw_free(&r);
        cs_refuse(refused, max, n_refused, "netip: out of memory");
        return -1;
    }
    parse_raw(&r, caps, now);
    *w = *now;
    cs_merge(base, want, w);
    int c = r.c.channel, bad = 0, sent = 0;
    unsigned changed = cs_netip_apply(of_channel(r.cfg[O_COLOR], c), of_channel(r.cfg[O_PARAM], c),
                                      of_channel(r.cfg[O_PARAMEX], c), of_channel(r.cfg[O_ENCODE], c),
                                      of_channel(r.cfg[O_WIDGET], c), caps, now, w);
    if (cs_netip_apply_smart(of_channel(r.cfg[O_SMART], c), caps, now, w)) changed |= 1u << O_SMART;
    cs_netip_x_t x = x_of(&r);
    changed |= cs_netip_apply_x(&x, caps, now, w);
    cs_netip_areas_t a = areas_of(&r);
    changed |= cs_netip_apply_areas(&a, caps, now, w);
    for (int i = 0; i < N_OBJ; ++i) {
        if (!(changed & 1u << i)) continue;
        int ret = netip_ctl_set(&r.c, CFG[i], r.cfg[i], err, sizeof err);
        ++sent;
        /* 602, 603: taken, the camera restarts a service or itself. */
        if (ret == 100 || ret == 602 || ret == 603) continue;
        ++bad;
        if (ret < 0) cs_refuse(refused, max, n_refused, "%s: %s", CFG[i], err);
        else cs_refuse(refused, max, n_refused, "%s: Ret %d (%s)", CFG[i], ret, ret_words(ret));
        if (ret < 0) break;
    }
    /* Read back at once; one that says otherwise may still be putting it
     * in, and is asked once more. */
    for (int k = 0; k < 2 && reread(&r, changed) == 0; ++k) {
        cs_caps_none(caps_out);
        cs_set_none(got);
        parse_raw(&r, caps_out, got);
        *back = parts & cs_parts_offered(caps_out);
        if (bad || !cs_diff(caps_out, parts, base, want, got, NULL, 0)) break;
        for (int i = 0; !k && i < 5 && !*quit; ++i) usleep(100 * 1000);
    }
    free(caps);
    free(now);
    free(w);
    raw_free(&r);
    return sent && bad == sent ? (bad ? -1 : 0) : bad;
}

const cs_ops_t cs_netip_ops = { "netip", nfits, nread, NULL, CS_PARTS & ~(unsigned)CS_PART_TEXTS, nsave };
