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
 *                        auto, 1 colour: day, 2 black and white: night),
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
 * vertical in the low; vigil sets both alike), DayNightColor's values,
 * and the positions vigil gives the corners. A camera that refuses what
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

#include "camset.h"
#include "cJSON.h"
#include "netip_ctl.h"
#include "netip_proto.h"

#define XM_COORD    8192
#define XM_NAME_MAX 31
#define N_OBJ       5

enum { O_COLOR, O_PARAM, O_PARAMEX, O_ENCODE, O_WIDGET };
static const char *const CFG[N_OBJ] = { "AVEnc.VideoColor", "Camera.Param", "Camera.ParamEx", "Simplify.Encode",
                                        "AVEnc.VideoWidget" };

/* ---- XM's resolutions ---------------------------------------------------------------------- */

/* The capture sizes in the order of the masks' bits (Xiongmai's SDK). */
static const char *const XM_BITS[] = {
    "D1", "HD1", "BCIF", "CIF", "QCIF", "VGA", "QVGA", "SVCD", "QQVGA", "ND1", "960H", "720P", "960P", "UXGA",
    "1080P", "WUXGA", "2_5M", "3M", "5M", "1080N", "4M", "6M", "8M", "12M", "4K", "720N", "WSVGA", "NHD", "3M_N",
    "4M_N", "5M_N", "4K_N",
};

static const struct { const char *n; int w, h; } XM_SIZES[] = {
    { "D1", 704, 576 },     { "HD1", 704, 288 },     { "BCIF", 352, 576 },   { "CIF", 352, 288 },
    { "QCIF", 176, 144 },   { "VGA", 640, 480 },     { "QVGA", 320, 240 },   { "SVCD", 480, 480 },
    { "QQVGA", 160, 128 },  { "960H", 960, 576 },    { "720P", 1280, 720 },  { "960P", 1280, 960 },
    { "UXGA", 1600, 1200 }, { "1080P", 1920, 1080 }, { "WUXGA", 1920, 1200 }, { "3M", 2048, 1536 },
    { "5M", 2592, 1944 },   { "1080N", 960, 1080 },  { "4M", 2560, 1440 },   { "8M", 3840, 2160 },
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
    for (int i = 0; i < c->n_res; ++i)
        if (!strcmp(c->res[i].name, name)) return;
    res_named(&c->res[c->n_res++], name);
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

static void stream_parse(const cJSON *fmt, const cJSON *cap, int ch, int sub, cs_stream_caps_t *c, cs_stream_t *v)
{
    const cJSON *vid = item(fmt, "Video");
    if (!cJSON_IsObject(vid)) return;
    c->present = 1;
    const cJSON *comp = item(vid, "Compression");
    v->codec = codec_of(cJSON_IsString(comp) ? comp->valuestring : NULL);
    const cJSON *info = enc_info(cap, sub);
    if (info && item(info, "CompressionMask")) {
        unsigned m = mask_of(item(info, "CompressionMask"));
        if (m & 1u << 7) c->codecs |= 1u << CS_CODEC_H264;
        if (m & 1u << 8) c->codecs |= 1u << CS_CODEC_H265;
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
        v->fps = num(item(vid, "FPS"), 25);
    }
    if (item(vid, "BitRate")) {
        c->bitrate = range(32, 16384);
        v->bitrate = num(item(vid, "BitRate"), 0);
    }
    const cJSON *rc = item(vid, "BitRateControl");
    if (cJSON_IsString(rc)) {
        c->rcs = 1u << CS_RC_CBR | 1u << CS_RC_VBR;
        v->rc = !strcmp(rc->valuestring, "CBR") ? CS_RC_CBR : !strcmp(rc->valuestring, "VBR") ? CS_RC_VBR : -1;
    }
    if (item(vid, "GOP")) {
        c->gop = range(1, 12);
        c->gop_secs = 1;
        v->gop = num(item(vid, "GOP"), 2);
    }
    if (item(vid, "Quality")) {
        c->quality = range(1, 6);
        v->quality = num(item(vid, "Quality"), 4);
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
        iv->daynight = d == 1 ? CS_DN_DAY : d == 2 ? CS_DN_NIGHT : CS_DN_AUTO;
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
    if (c->codecs && w->codec != cur->codec && w->codec >= 0)
        put_str(vid, "Compression", w->codec == CS_CODEC_H265 ? "H.265" : "H.264");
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
    cJSON *before[N_OBJ] = { NULL }, *o[N_OBJ] = { color, param, paramex, encode, widget };
    for (int i = 0; i < N_OBJ; ++i) before[i] = o[i] ? cJSON_Duplicate(o[i], 1) : NULL;
    const cs_image_caps_t *ic = &caps->image;
    const cs_image_t *a = &cur->image, *b = &want->image;
    cJSON *cp = color ? cJSON_GetObjectItemCaseSensitive(color_section(color), "VideoColorParam") : NULL;
    if (CS_OFFERED(ic->brightness) && a->brightness != b->brightness) put_like(cp, "Brightness", b->brightness);
    if (CS_OFFERED(ic->contrast) && a->contrast != b->contrast) put_like(cp, "Contrast", b->contrast);
    if (CS_OFFERED(ic->saturation) && a->saturation != b->saturation) put_like(cp, "Saturation", b->saturation);
    if (CS_OFFERED(ic->hue) && a->hue != b->hue) put_like(cp, "Hue", b->hue);
    if (CS_OFFERED(ic->sharpness) && a->sharpness != b->sharpness) put_like(cp, "Acutance", b->sharpness << 8 | b->sharpness);
    if (ic->daynight && a->daynight != b->daynight)
        put_like(param, "DayNightColor", b->daynight == CS_DN_DAY ? 1 : b->daynight == CS_DN_NIGHT ? 2 : 0);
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
    for (int i = 0; i < N_OBJ; ++i) {
        if (o[i] && !cJSON_Compare(before[i], o[i], 1)) changed |= 1u << i;
        cJSON_Delete(before[i]);
    }
    return changed;
}

/* ---- the backend ------------------------------------------------------------------------------ */

typedef struct {
    netip_ctl_t c;
    cJSON      *cfg[N_OBJ];             /* as read: the whole values, every channel */
    cJSON      *enc_cap;
} raw_t;

static void raw_free(raw_t *r)
{
    for (int i = 0; i < N_OBJ; ++i) cJSON_Delete(r->cfg[i]);
    cJSON_Delete(r->enc_cap);
    netip_ctl_close(&r->c);
}

/* This channel's part of a configuration (an array, a channel each, or the
 * object itself). */
static cJSON *of_channel(cJSON *v, int ch)
{
    if (cJSON_IsArray(v)) return cJSON_GetArrayItem(v, ch);
    return cJSON_IsObject(v) ? v : NULL;
}

/* The objects of the parts `parts` (all for a read). 0, 1 none at all, -1. */
static int raw_read(raw_t *r, const cs_camera_t *cam, const volatile int *quit, unsigned parts, char *err, size_t cap)
{
    memset(r, 0, sizeof *r);
    if (netip_ctl_init(&r->c, cam->url, quit, err, cap) < 0) return -1;
    if (netip_ctl_login(&r->c, err, cap) < 0) return -1;
    static const unsigned PART_OF[N_OBJ] = { CS_PART_IMAGE, CS_PART_IMAGE, CS_PART_IMAGE, CS_PART_ENC, CS_PART_OSD };
    int ret, any = 0;
    char e[160];
    for (int i = 0; i < N_OBJ; ++i) {
        if (!(parts & PART_OF[i])) continue;
        r->cfg[i] = netip_ctl_get(&r->c, NETIP_CONFIG_GET, CFG[i], &ret, e, sizeof e);
        if (ret < 0 && r->c.fd < 0) {
            snprintf(err, cap, "%s", e);
            return -1;
        }
        any |= of_channel(r->cfg[i], r->c.channel) != NULL;
    }
    if (parts & CS_PART_ENC) {
        r->enc_cap = netip_ctl_get(&r->c, NETIP_ABILITY_GET, "EncodeCapability", &ret, e, sizeof e);
        if (ret < 0 && r->c.fd < 0) {
            snprintf(err, cap, "%s", e);
            return -1;
        }
    }
    if (!any) {
        snprintf(err, cap, "the camera answers none of its image, encoding or OSD settings over NETIP");
        return 1;
    }
    return 0;
}

static void parse_raw(raw_t *r, cs_caps_t *caps, cs_set_t *set)
{
    int c = r->c.channel;
    cs_netip_parse(of_channel(r->cfg[O_COLOR], c), of_channel(r->cfg[O_PARAM], c), of_channel(r->cfg[O_PARAMEX], c),
                   of_channel(r->cfg[O_ENCODE], c), of_channel(r->cfg[O_WIDGET], c), r->enc_cap, c, caps, set);
}

static int nfits(const cs_camera_t *cam) { return !strncmp(cam->url, "netip://", 8) ? 2 : 1; }

static int nread(const cs_camera_t *cam, const volatile int *quit, cs_caps_t *caps, cs_set_t *set, char *err,
                 size_t cap)
{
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

static int nwrite(const cs_camera_t *cam, const volatile int *quit, unsigned parts, const cs_set_t *cur,
                  const cs_set_t *want, char refused[][160], int max, int *n_refused)
{
    (void)cur;
    raw_t r;
    char err[160];
    int rc = raw_read(&r, cam, quit, parts, err, sizeof err);
    if (rc != 0) {
        cs_refuse(refused, max, n_refused, "netip: %s", err);
        raw_free(&r);
        return -1;
    }
    /* What changes is against what the camera has now. */
    cs_caps_t *caps = malloc(sizeof *caps);
    cs_set_t *now = malloc(sizeof *now);
    if (!caps || !now) {
        free(caps);
        free(now);
        raw_free(&r);
        cs_refuse(refused, max, n_refused, "netip: out of memory");
        return -1;
    }
    parse_raw(&r, caps, now);
    int c = r.c.channel, bad = 0, sent = 0;
    unsigned changed = cs_netip_apply(of_channel(r.cfg[O_COLOR], c), of_channel(r.cfg[O_PARAM], c),
                                      of_channel(r.cfg[O_PARAMEX], c), of_channel(r.cfg[O_ENCODE], c),
                                      of_channel(r.cfg[O_WIDGET], c), caps, now, want);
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
    free(caps);
    free(now);
    raw_free(&r);
    return sent && bad == sent ? (bad ? -1 : 0) : bad;
}

const cs_ops_t cs_netip_ops = { "netip", nfits, nread, nwrite };
