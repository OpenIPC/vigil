/* SPDX-License-Identifier: GPL-3.0-or-later */
/* camset_onvif.c — a camera's own settings over ONVIF (camset.h), through
 * disc_ops.h's client (SOAP 1.2, WS-UsernameToken in the camera's clock,
 * HTTP Digest when asked for), with the user and password of the
 * camera's URL.
 *
 * Finding it: the device service as detect_onvif.c finds it
 * (cameras[].onvif_url, the address discovery heard, port 80, then
 * 8899); GetCapabilities (All): the Media and Imaging XAddrs; GetServices:
 * Media2 (ver20/media) and Imaging (ver20/imaging) when it lists them.
 * The streams: the first profile's video encoder configuration is the
 * main stream's, the next profile's with another one the sub-stream's
 * (as disc_onvif_stream_uris takes their URLs); the first profile's video
 * source configuration and its source are the picture's.
 *
 * Encoding: Media2 when the camera has it (it says H.265 and CBR/VBR),
 * else Media (H.264 only, no bitrate mode):
 *   Media2  GetProfiles, GetVideoEncoderConfigurations,
 *           GetVideoEncoderConfigurationOptions (an Options element per
 *           encoding: ResolutionsAvailable, BitrateRange, QualityRange,
 *           GovLengthRange, FrameRatesSupported, ProfilesSupported,
 *           ConstantBitRateSupported), SetVideoEncoderConfiguration
 *   Media   GetProfiles, GetVideoEncoderConfiguration,
 *           GetVideoEncoderConfigurationOptions (H264: ResolutionsAvailable,
 *           GovLengthRange, FrameRateRange, H264ProfilesSupported;
 *           Extension: BitrateRange), SetVideoEncoderConfiguration
 *           (ForcePersistence)
 * Image: Imaging GetImagingSettings, GetOptions, SetImagingSettings
 * (Brightness, ColorSaturation, Contrast, Sharpness, IrCutFilter ON = day,
 * OFF = night, AUTO; WideDynamicRange Mode and Level; only what changes
 * is sent); mirror and flip as Media's video source Rotate (ON: 180
 * degrees; GetVideoSourceConfigurationOptions says whether it can),
 * which turns the picture both ways at once.
 * OSD: GetOSDs, GetOSDOptions, SetOSD, CreateOSD, DeleteOSD (Media, else
 * Media2) on the video source configuration: the name is the first Plain
 * text OSD, the time the first Date, Time or DateAndTime one; hiding one
 * deletes it, showing it again creates it; positions UpperLeft,
 * UpperRight, LowerLeft, LowerRight (as GetOSDOptions lists them).
 *
 * Sources: ONVIF Media Service Specification (Media 1: 5.x
 * VideoEncoderConfiguration, 5.14 OSD), Media2 Service Specification
 * (5.2 profiles, 5.3 VideoEncoder2Configuration and its options), Imaging
 * Service Specification (ImagingSettings20, ImagingOptions20), ONVIF
 * schema (VideoSourceConfiguration Extension Rotate). Not measured on a
 * camera here: the fake in tests/ answers as the specifications say.
 */
#define _GNU_SOURCE        /* strcasestr */
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "camset.h"
#include "disc_ops.h"
#include "disc_proto.h"
#include "discovery.h"
#include "source.h"

#define CALL_MS   5000
#define NS_MEDIA  "http://www.onvif.org/ver10/media/wsdl"
#define NS_MEDIA2 "http://www.onvif.org/ver20/media/wsdl"
#define NS_IMG    "http://www.onvif.org/ver20/imaging/wsdl"
#define TR2       "xmlns:tr2=\"" NS_MEDIA2 "\""
#define TIMG      "xmlns:timg=\"" NS_IMG "\""
#define BODY_MAX  8192

/* ---- XML helpers --------------------------------------------------------------------------- */

/* The content of the first element `el` in x[0..n): 0 with [*s, *s + *len). */
static int inside(const char *x, size_t n, const char *el, const char **s, size_t *len)
{
    size_t c0, c1;
    if (!x || disc_xml_elem(x, n, el, 0, NULL, &c0, &c1, NULL) < 0) return -1;
    *s = x + c0;
    *len = c1 - c0;
    return 0;
}

static int text(const char *x, size_t n, const char *el, char *out, size_t cap)
{
    if (cap) out[0] = 0;
    return x ? disc_xml_text(x, n, el, out, cap, NULL) : -1;
}

static int number(const char *x, size_t n, const char *el, double *v)
{
    char t[32];
    if (text(x, n, el, t, sizeof t) < 0 || !t[0]) return -1;
    char *end;
    double d = strtod(t, &end);
    if (end == t) return -1;
    *v = d;
    return 0;
}

static int inum(const char *x, size_t n, const char *el, int *v)
{
    double d;
    if (number(x, n, el, &d) < 0) return -1;
    *v = (int)lround(d);
    return 0;
}

static int attr(const char *x, size_t n, const char *el, const char *a, char *out, size_t cap)
{
    if (cap) out[0] = 0;
    return x ? disc_xml_attr(x, n, el, a, out, cap, NULL) : -1;
}

/* An element's {Min, Max}. */
static int min_max(const char *x, size_t n, const char *el, cs_range_t *r)
{
    const char *s;
    size_t l;
    double lo, hi;
    if (inside(x, n, el, &s, &l) < 0 || number(s, l, "Min", &lo) < 0 || number(s, l, "Max", &hi) < 0) return -1;
    r->min = (int)ceil(lo - 1e-6);
    r->max = (int)floor(hi + 1e-6);
    return r->min <= r->max ? 0 : -1;
}

static void esc(const char *s, char *out, size_t cap)
{
    size_t o = 0;
    if (!cap) return;
    for (; *s && o + 7 < cap; ++s) {
        const char *e = *s == '<' ? "&lt;" : *s == '>' ? "&gt;" : *s == '&' ? "&amp;" : *s == '"' ? "&quot;" : NULL;
        if (e) {
            size_t k = strlen(e);
            memcpy(out + o, e, k);
            o += k;
        } else {
            out[o++] = *s;
        }
    }
    out[o] = 0;
}

typedef struct {
    char  *p;
    size_t cap, o;
} buf_t;

static void put(buf_t *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void put(buf_t *b, const char *fmt, ...)
{
    if (b->o >= b->cap) return;
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(b->p + b->o, b->cap - b->o, fmt, ap);
    va_end(ap);
    b->o = m < 0 ? b->cap : b->o + (size_t)m;
}

static int done(buf_t *b) { return b->o < b->cap ? 0 : -1; }

/* ---- image ------------------------------------------------------------------------------------ */

static int ircut(const char *s)
{
    if (!strcasecmp(s, "ON")) return CS_DN_DAY;
    if (!strcasecmp(s, "OFF")) return CS_DN_NIGHT;
    if (!strcasecmp(s, "AUTO")) return CS_DN_AUTO;
    return -1;
}
static const char *ircut_word(int dn) { return dn == CS_DN_DAY ? "ON" : dn == CS_DN_NIGHT ? "OFF" : "AUTO"; }

void cs_onvif_imaging(const char *settings, size_t slen, const char *options, size_t olen, cs_image_caps_t *c,
                      cs_image_t *v)
{
    static const struct { const char *el; size_t c, v; } NUM[] = {
        { "Brightness", offsetof(cs_image_caps_t, brightness), offsetof(cs_image_t, brightness) },
        { "ColorSaturation", offsetof(cs_image_caps_t, saturation), offsetof(cs_image_t, saturation) },
        { "Contrast", offsetof(cs_image_caps_t, contrast), offsetof(cs_image_t, contrast) },
        { "Sharpness", offsetof(cs_image_caps_t, sharpness), offsetof(cs_image_t, sharpness) },
    };
    for (size_t i = 0; i < sizeof NUM / sizeof NUM[0]; ++i) {
        cs_range_t r;
        int val;
        /* A setting with its range: both, or it is not set here. */
        if (min_max(options, olen, NUM[i].el, &r) == 0 && inum(settings, slen, NUM[i].el, &val) == 0) {
            *(cs_range_t *)((char *)c + NUM[i].c) = r;
            *(int *)((char *)v + NUM[i].v) = val;
        }
    }
    char t[16];
    if (text(settings, slen, "IrCutFilter", t, sizeof t) == 0 && ircut(t) >= 0) {
        size_t from = 0;
        char m[16];
        while (options && disc_xml_text(options, olen, "IrCutFilterModes", m, sizeof m, &from) == 0)
            if (ircut(m) >= 0) c->daynight |= 1u << ircut(m);
        if (c->daynight) v->daynight = ircut(t);
    }
    const char *ws, *wo;
    size_t wsl, wol;
    if (inside(settings, slen, "WideDynamicRange", &ws, &wsl) == 0 &&
        inside(options, olen, "WideDynamicRange", &wo, &wol) == 0 && text(ws, wsl, "Mode", t, sizeof t) == 0) {
        int has_on = 0, has_off = 0;
        size_t from = 0;
        char m[16];
        while (disc_xml_text(wo, wol, "Mode", m, sizeof m, &from) == 0) {
            has_on |= !strcasecmp(m, "ON");
            has_off |= !strcasecmp(m, "OFF");
        }
        if (has_on && has_off) {
            c->wdr = 1;
            v->wdr = !strcasecmp(t, "ON");
        }
        cs_range_t r;
        int lv;
        if (min_max(wo, wol, "Level", &r) == 0 && inum(ws, wsl, "Level", &lv) == 0) {
            c->wdr_level = r;
            v->wdr_level = lv;
        }
    }
}

int cs_onvif_imaging_body(const cs_image_caps_t *c, const cs_image_t *a, const cs_image_t *b, char *out, size_t cap)
{
    buf_t o = { out, cap, 0 };
    if (cap) out[0] = 0;
    /* ImagingSettings20's order. */
    if (CS_OFFERED(c->brightness) && a->brightness != b->brightness)
        put(&o, "<tt:Brightness>%d</tt:Brightness>", b->brightness);
    if (CS_OFFERED(c->saturation) && a->saturation != b->saturation)
        put(&o, "<tt:ColorSaturation>%d</tt:ColorSaturation>", b->saturation);
    if (CS_OFFERED(c->contrast) && a->contrast != b->contrast) put(&o, "<tt:Contrast>%d</tt:Contrast>", b->contrast);
    if (c->daynight && a->daynight != b->daynight) put(&o, "<tt:IrCutFilter>%s</tt:IrCutFilter>", ircut_word(b->daynight));
    if (CS_OFFERED(c->sharpness) && a->sharpness != b->sharpness)
        put(&o, "<tt:Sharpness>%d</tt:Sharpness>", b->sharpness);
    int wdr = c->wdr && a->wdr != b->wdr, lvl = CS_OFFERED(c->wdr_level) && a->wdr_level != b->wdr_level;
    if (wdr || lvl) {
        put(&o, "<tt:WideDynamicRange><tt:Mode>%s</tt:Mode>", (c->wdr ? b->wdr : a->wdr) ? "ON" : "OFF");
        if (CS_OFFERED(c->wdr_level)) put(&o, "<tt:Level>%d</tt:Level>", b->wdr_level);
        put(&o, "</tt:WideDynamicRange>");
    }
    if (done(&o) < 0) return -1;
    return 0;
}

/* ---- encoding ---------------------------------------------------------------------------------- */

static int codec_of(const char *s)
{
    if (!strcasecmp(s, "H264")) return CS_CODEC_H264;
    if (!strcasecmp(s, "H265") || !strcasecmp(s, "HEVC")) return CS_CODEC_H265;
    return -1;
}

static int prof_of(const char *s)
{
    if (!strcasecmp(s, "Baseline")) return CS_PROF_BASELINE;
    if (!strcasecmp(s, "Main")) return CS_PROF_MAIN;
    if (!strcasecmp(s, "High")) return CS_PROF_HIGH;
    return -1;
}
static const char *prof_word(int p) { return p == CS_PROF_BASELINE ? "Baseline" : p == CS_PROF_HIGH ? "High" : "Main"; }

static void add_res(cs_stream_caps_t *c, int w, int h)
{
    if (w <= 0 || h <= 0 || c->n_res >= CS_RES_MAX) return;
    for (int i = 0; i < c->n_res; ++i)
        if (c->res[i].w == w && c->res[i].h == h) return;
    c->res[c->n_res].w = w;
    c->res[c->n_res].h = h;
    c->res[c->n_res].name[0] = 0;
    ++c->n_res;
}

/* Every ResolutionsAvailable in x[0..n). */
static void resolutions(const char *x, size_t n, cs_stream_caps_t *c)
{
    size_t c0, c1, after, from = 0;
    while (disc_xml_elem(x, n, "ResolutionsAvailable", from, NULL, &c0, &c1, &after) == 0) {
        int w, h;
        if (inum(x + c0, c1 - c0, "Width", &w) == 0 && inum(x + c0, c1 - c0, "Height", &h) == 0) add_res(c, w, h);
        from = after;
    }
}

static void widen(cs_range_t *r, cs_range_t add)
{
    if (!CS_OFFERED(add)) return;
    if (!CS_OFFERED(*r)) {
        *r = add;
        return;
    }
    if (add.min < r->min) r->min = add.min;
    if (add.max > r->max) r->max = add.max;
}

/* The values both Media versions share. */
static void venc_values(const char *cfg, size_t clen, cs_stream_t *v)
{
    char t[16];
    text(cfg, clen, "Encoding", t, sizeof t);
    v->codec = codec_of(t);
    const char *r;
    size_t rl;
    memset(&v->res, 0, sizeof v->res);
    if (inside(cfg, clen, "Resolution", &r, &rl) == 0) {
        inum(r, rl, "Width", &v->res.w);
        inum(r, rl, "Height", &v->res.h);
    }
    inum(cfg, clen, "Quality", &v->quality);
    if (inside(cfg, clen, "RateControl", &r, &rl) == 0) {
        inum(r, rl, "FrameRateLimit", &v->fps);
        inum(r, rl, "BitrateLimit", &v->bitrate);
    }
}

void cs_onvif_venc(const char *cfg, size_t clen, const char *opts, size_t olen, cs_stream_caps_t *c, cs_stream_t *v)
{
    if (!cfg || !clen) return;
    c->present = 1;
    v->on = 1;
    venc_values(cfg, clen, v);
    const char *h;
    size_t hl;
    char t[16];
    if (inside(cfg, clen, "H264", &h, &hl) == 0) {
        inum(h, hl, "GovLength", &v->gop);
        if (text(h, hl, "H264Profile", t, sizeof t) == 0) v->profile = prof_of(t);
    }
    min_max(opts, olen, "QualityRange", &c->quality);
    if (inside(opts, olen, "H264", &h, &hl) == 0) {
        c->codecs |= 1u << CS_CODEC_H264;
        resolutions(h, hl, c);
        min_max(h, hl, "GovLengthRange", &c->gop);
        min_max(h, hl, "FrameRateRange", &c->fps);
        size_t from = 0;
        while (disc_xml_text(h, hl, "H264ProfilesSupported", t, sizeof t, &from) == 0)
            if (prof_of(t) >= 0) c->profiles[CS_CODEC_H264] |= 1u << prof_of(t);
    }
    const char *e;
    size_t el;
    if (inside(opts, olen, "Extension", &e, &el) == 0 && inside(e, el, "H264", &h, &hl) == 0)
        min_max(h, hl, "BitrateRange", &c->bitrate);
    if (v->codec >= 0) c->codecs |= 1u << v->codec;
    if (v->res.w > 0) add_res(c, v->res.w, v->res.h);
}

/* A Media2 IntList or FloatList attribute ("1 300", "25 20 15"): its range. */
static int list_range(const char *s, cs_range_t *r)
{
    int lo = 0, hi = 0, n = 0;
    for (char *p = (char *)s, *end; *p; p = end) {
        double d = strtod(p, &end);
        if (end == p) break;
        int k = (int)lround(d);
        if (!n++ || k < lo) lo = k;
        if (n == 1 || k > hi) hi = k;
    }
    if (!n) return -1;
    r->min = lo;
    r->max = hi;
    return 0;
}

void cs_onvif_venc2(const char *cfg, size_t clen, const char *opts, size_t olen, cs_stream_caps_t *c, cs_stream_t *v)
{
    if (!cfg || !clen) return;
    c->present = 1;
    v->on = 1;
    venc_values(cfg, clen, v);
    char t[64];
    /* The configuration's own attributes: on its first element. */
    if (attr(cfg, clen, "Configurations", "GovLength", t, sizeof t) == 0 ||
        attr(cfg, clen, "Configuration", "GovLength", t, sizeof t) == 0)
        v->gop = atoi(t);
    if (attr(cfg, clen, "Configurations", "Profile", t, sizeof t) == 0 ||
        attr(cfg, clen, "Configuration", "Profile", t, sizeof t) == 0)
        v->profile = prof_of(t);
    if (attr(cfg, clen, "RateControl", "ConstantBitRate", t, sizeof t) == 0)
        v->rc = !strcasecmp(t, "true") || !strcmp(t, "1") ? CS_RC_CBR : CS_RC_VBR;
    size_t tag, c0, c1, after, from = 0;
    while (opts && disc_xml_elem(opts, olen, "Options", from, &tag, &c0, &c1, &after) == 0) {
        const char *o = opts + c0;
        size_t ol = c1 - c0;
        from = after;
        char enc[16];
        int k = text(o, ol, "Encoding", enc, sizeof enc) == 0 ? codec_of(enc) : -1;
        if (k < 0) continue;
        c->codecs |= 1u << k;
        resolutions(o, ol, c);
        cs_range_t r;
        if (min_max(o, ol, "QualityRange", &r) == 0) widen(&c->quality, r);
        if (min_max(o, ol, "BitrateRange", &r) == 0) widen(&c->bitrate, r);
        size_t at = tag;
        char a[256];
        if (disc_xml_attr(opts, olen, "Options", "GovLengthRange", a, sizeof a, &at) == 0 && list_range(a, &r) == 0)
            widen(&c->gop, r);
        at = tag;
        if (disc_xml_attr(opts, olen, "Options", "FrameRatesSupported", a, sizeof a, &at) == 0 && list_range(a, &r) == 0)
            widen(&c->fps, r);
        at = tag;
        if (disc_xml_attr(opts, olen, "Options", "ProfilesSupported", a, sizeof a, &at) == 0) {
            char *save = NULL;
            for (char *w = strtok_r(a, " ", &save); w; w = strtok_r(NULL, " ", &save))
                if (prof_of(w) >= 0) c->profiles[k] |= 1u << prof_of(w);
        }
        at = tag;
        if (disc_xml_attr(opts, olen, "Options", "ConstantBitRateSupported", a, sizeof a, &at) == 0 &&
            (!strcasecmp(a, "true") || !strcmp(a, "1")))
            c->rcs = 1u << CS_RC_CBR | 1u << CS_RC_VBR;
    }
    if (!c->rcs) v->rc = -1;
    if (v->codec >= 0) c->codecs |= 1u << v->codec;
    if (v->res.w > 0) add_res(c, v->res.w, v->res.h);
}

/* What a configuration has that vigil does not set but must send back. */
typedef struct {
    char token[64], name[64], use[8], timeout[24], interval[8];
    char mc_type[8], mc_addr[64], mc_port[8], mc_ttl[8], mc_auto[8];
    int  has_mc;
} venc_raw_t;

static void venc_raw(const char *cfg, size_t clen, const char *el, venc_raw_t *r)
{
    memset(r, 0, sizeof *r);
    char t[96];
    attr(cfg, clen, el, "token", t, sizeof t);
    esc(t, r->token, sizeof r->token);
    text(cfg, clen, "Name", t, sizeof t);
    esc(t, r->name, sizeof r->name);
    text(cfg, clen, "UseCount", r->use, sizeof r->use);
    text(cfg, clen, "SessionTimeout", r->timeout, sizeof r->timeout);
    text(cfg, clen, "EncodingInterval", r->interval, sizeof r->interval);
    const char *m;
    size_t ml;
    if (inside(cfg, clen, "Multicast", &m, &ml) == 0) {
        r->has_mc = 1;
        text(m, ml, "Type", r->mc_type, sizeof r->mc_type);
        if (text(m, ml, "IPv4Address", r->mc_addr, sizeof r->mc_addr) < 0)
            text(m, ml, "IPv6Address", r->mc_addr, sizeof r->mc_addr);
        text(m, ml, "Port", r->mc_port, sizeof r->mc_port);
        text(m, ml, "TTL", r->mc_ttl, sizeof r->mc_ttl);
        text(m, ml, "AutoStart", r->mc_auto, sizeof r->mc_auto);
    }
}

static void multicast(buf_t *o, const venc_raw_t *r)
{
    if (!r->has_mc) return;
    int v6 = !strcasecmp(r->mc_type, "IPv6");
    put(o, "<tt:Multicast><tt:Address><tt:Type>%s</tt:Type><tt:%s>%s</tt:%s></tt:Address><tt:Port>%s</tt:Port>"
           "<tt:TTL>%s</tt:TTL><tt:AutoStart>%s</tt:AutoStart></tt:Multicast>",
        v6 ? "IPv6" : "IPv4", v6 ? "IPv6Address" : "IPv4Address", r->mc_addr, v6 ? "IPv6Address" : "IPv4Address",
        r->mc_port[0] ? r->mc_port : "0", r->mc_ttl[0] ? r->mc_ttl : "1", r->mc_auto[0] ? r->mc_auto : "false");
}

/* SetVideoEncoderConfiguration, Media (1). */
static int venc_body(const venc_raw_t *r, const cs_stream_t *w, char *out, size_t cap)
{
    buf_t o = { out, cap, 0 };
    put(&o, "<trt:SetVideoEncoderConfiguration><trt:Configuration token=\"%s\"><tt:Name>%s</tt:Name>"
            "<tt:UseCount>%s</tt:UseCount><tt:Encoding>%s</tt:Encoding><tt:Resolution><tt:Width>%d</tt:Width>"
            "<tt:Height>%d</tt:Height></tt:Resolution><tt:Quality>%d</tt:Quality><tt:RateControl>"
            "<tt:FrameRateLimit>%d</tt:FrameRateLimit><tt:EncodingInterval>%s</tt:EncodingInterval>"
            "<tt:BitrateLimit>%d</tt:BitrateLimit></tt:RateControl>",
        r->token, r->name, r->use[0] ? r->use : "1", w->codec == CS_CODEC_H265 ? "H265" : "H264", w->res.w, w->res.h,
        w->quality, w->fps, r->interval[0] ? r->interval : "1", w->bitrate);
    if (w->codec == CS_CODEC_H264)
        put(&o, "<tt:H264><tt:GovLength>%d</tt:GovLength><tt:H264Profile>%s</tt:H264Profile></tt:H264>", w->gop,
            prof_word(w->profile));
    multicast(&o, r);
    put(&o, "<tt:SessionTimeout>%s</tt:SessionTimeout></trt:Configuration><trt:ForcePersistence>true"
            "</trt:ForcePersistence></trt:SetVideoEncoderConfiguration>", r->timeout[0] ? r->timeout : "PT60S");
    return done(&o);
}

/* SetVideoEncoderConfiguration, Media2. */
static int venc2_body(const venc_raw_t *r, const cs_stream_caps_t *c, const cs_stream_t *w, char *out, size_t cap)
{
    buf_t o = { out, cap, 0 };
    char prof[40] = "";
    if (w->profile >= 0 && w->codec >= 0 && c->profiles[w->codec]) snprintf(prof, sizeof prof, " Profile=\"%s\"", prof_word(w->profile));
    char cbr[40] = "";
    if (c->rcs && w->rc >= 0) snprintf(cbr, sizeof cbr, " ConstantBitRate=\"%s\"", w->rc == CS_RC_CBR ? "true" : "false");
    put(&o, "<tr2:SetVideoEncoderConfiguration " TR2 "><tr2:Configuration token=\"%s\" GovLength=\"%d\"%s>"
            "<tt:Name>%s</tt:Name><tt:UseCount>%s</tt:UseCount><tt:Encoding>%s</tt:Encoding><tt:Resolution>"
            "<tt:Width>%d</tt:Width><tt:Height>%d</tt:Height></tt:Resolution><tt:RateControl%s>"
            "<tt:FrameRateLimit>%d</tt:FrameRateLimit><tt:BitrateLimit>%d</tt:BitrateLimit></tt:RateControl>",
        r->token, w->gop, prof, r->name, r->use[0] ? r->use : "1", w->codec == CS_CODEC_H265 ? "H265" : "H264",
        w->res.w, w->res.h, cbr, w->fps, w->bitrate);
    multicast(&o, r);
    put(&o, "<tt:Quality>%d</tt:Quality></tr2:Configuration></tr2:SetVideoEncoderConfiguration>", w->quality);
    return done(&o);
}

/* ---- OSD --------------------------------------------------------------------------------------- */

static int pos_of(const char *s)
{
    if (!strcmp(s, "UpperLeft")) return CS_POS_UL;
    if (!strcmp(s, "UpperRight")) return CS_POS_UR;
    if (!strcmp(s, "LowerLeft")) return CS_POS_LL;
    if (!strcmp(s, "LowerRight")) return CS_POS_LR;
    if (!strcmp(s, "Custom")) return CS_POS_CUSTOM;
    return -1;
}
static const char *pos_word(int p)
{
    static const char *const W[] = { "UpperLeft", "UpperRight", "LowerLeft", "LowerRight", "Custom" };
    return p >= 0 && p < CS_POS_N ? W[p] : "UpperLeft";
}

/* One OSD of a GetOSDs answer. */
typedef struct {
    char token[64];
    int  kind;                          /* 0 none, 1 the name (Plain), 2 the time */
    int  pos, x, y;
    char text[CS_NAME_MAX];
} osd_t;

#define CORNERS   (1u << CS_POS_UL | 1u << CS_POS_UR | 1u << CS_POS_LL | 1u << CS_POS_LR)
#define TIME_LIKE "2026-12-26 12:00:00"

static void osd_one(const char *x, size_t n, const char *tagp, size_t tagn, osd_t *o)
{
    memset(o, 0, sizeof *o);
    char t[64];
    attr(tagp, tagn, "OSDs", "token", t, sizeof t);
    if (!t[0]) attr(tagp, tagn, "OSD", "token", t, sizeof t);
    snprintf(o->token, sizeof o->token, "%s", t);
    const char *ts, *ps;
    size_t tl, pl;
    if (inside(x, n, "TextString", &ts, &tl) < 0) return;
    text(ts, tl, "Type", t, sizeof t);
    if (!strcmp(t, "Plain")) {
        o->kind = 1;
        text(ts, tl, "PlainText", o->text, sizeof o->text);
    } else if (!strcmp(t, "Date") || !strcmp(t, "Time") || !strcmp(t, "DateAndTime")) {
        o->kind = 2;
    }
    o->pos = CS_POS_UL;
    if (inside(x, n, "Position", &ps, &pl) == 0) {
        text(ps, pl, "Type", t, sizeof t);
        o->pos = pos_of(t) >= 0 ? pos_of(t) : CS_POS_CUSTOM;
        char v[24];
        if (attr(ps, pl, "Pos", "x", v, sizeof v) == 0) o->x = (int)lround((strtod(v, NULL) + 1) / 2 * CS_COORD);
        if (attr(ps, pl, "Pos", "y", v, sizeof v) == 0) o->y = (int)lround((1 - strtod(v, NULL)) / 2 * CS_COORD);
    }
}

/* The corners it names in its options; none: it takes coordinates alone
 * ("Custom", or no option listed at all). */
static unsigned corners(const char *opts, size_t olen)
{
    unsigned m = 0;
    char t[32];
    size_t from = 0;
    while (disc_xml_text(opts, olen, "PositionOption", t, sizeof t, &from) == 0) {
        int p = pos_of(t);
        if (p >= 0 && p != CS_POS_CUSTOM) m |= 1u << p;
    }
    return m;
}

/* A corner by coordinates, 0..CS_COORD: the text's own top left, with the
 * margins and the width of a character that the cameras met have their
 * name and time at (x -0.964 and 0.299 for 19 characters, y 0.914 and
 * -0.834 of ONVIF's -1..1). */
#define XY_LEFT  180
#define XY_RIGHT 9820
#define XY_TOP   430
#define XY_LOW   9170
#define XY_CHAR  175
#define XY_NEAR  750
/* Dahua's texts are in a box 0.32 of the picture wide, against its right
 * edge whatever their length: one x for all, the time's. Further right the
 * camera cuts the box at the picture's edge and keeps it that narrow. */
#define XY_BOXED 6495
static void corner_xy(int pos, const char *s, int boxed, int *x, int *y)
{
    int n = 0;
    for (; *s; ++s) n += (*s & 0xC0) != 0x80;
    int right = boxed ? XY_BOXED : XY_RIGHT - n * XY_CHAR;
    *x = (pos == CS_POS_UR || pos == CS_POS_LR) && right > XY_LEFT ? right : XY_LEFT;
    *y = pos == CS_POS_LL || pos == CS_POS_LR ? XY_LOW : XY_TOP;
}

/* The corner an OSD at coordinates is in, as corner_xy puts it there. */
static void corner_name(osd_t *o)
{
    if (!o->kind || o->pos != CS_POS_CUSTOM) return;
    for (int k = 0; k < 2 * CS_POS_CUSTOM; ++k) {
        int x, y, p = k % CS_POS_CUSTOM;
        corner_xy(p, o->kind == 2 ? TIME_LIKE : o->text, k >= CS_POS_CUSTOM && o->kind != 2, &x, &y);
        if (abs(o->x - x) <= XY_NEAR && abs(o->y - y) <= XY_NEAR) {
            o->pos = p;
            return;
        }
    }
}

/* The name's and the time's OSDs (the first of each), and the plain
 * texts past the name into `more`: how many. */
static int osd_find(const char *osds, size_t len, const char *opts, size_t olen, osd_t *name, osd_t *time,
                    osd_t more[CS_TEXTS_MAX])
{
    int by_xy = !corners(opts, olen);
    int n = 0;
    memset(name, 0, sizeof *name);
    memset(time, 0, sizeof *time);
    const char *el = "OSDs";
    size_t tag, c0, c1, after, from = 0;
    if (osds && disc_xml_elem(osds, len, el, 0, NULL, NULL, NULL, NULL) < 0) el = "OSD";
    while (osds && disc_xml_elem(osds, len, el, from, &tag, &c0, &c1, &after) == 0) {
        osd_t o;
        osd_one(osds + c0, c1 - c0, osds + tag, after - tag, &o);
        if (by_xy) corner_name(&o);
        if (o.kind == 1 && !name->kind) *name = o;
        else if (o.kind == 1 && more && n < CS_TEXTS_MAX) more[n++] = o;
        if (o.kind == 2 && !time->kind) *time = o;
        from = after;
    }
    return n;
}

void cs_onvif_texts(const char *osds, size_t len, const char *opts, size_t olen, cs_texts_caps_t *c, cs_texts_t *v)
{
    osd_t name, time, more[CS_TEXTS_MAX];
    char t[32];
    int n = osd_find(osds, len, opts, olen, &name, &time, more);
    /* The name is the first text: without it a new one would be read as it. */
    if (!opts || !olen || !name.kind) return;
    int most = attr(opts, olen, "MaximumNumberOfOSDs", "PlainText", t, sizeof t) == 0 ? atoi(t) - 1
             : attr(opts, olen, "MaximumNumberOfOSDs", "Total", t, sizeof t) == 0     ? atoi(t) - 2
                                                                                      : 0;
    if (most < n) most = n;
    if (most <= 0) return;
    c->max = most < CS_TEXTS_MAX ? most : CS_TEXTS_MAX;
    c->len = CS_NAME_MAX - 1;
    c->positions = corners(opts, olen);
    if (!c->positions) c->positions = CORNERS;
    for (int i = 0; i < n; ++i) {
        snprintf(v->t[i].s, sizeof v->t[i].s, "%s", more[i].text);
        v->t[i].pos = more[i].pos;
    }
}

void cs_onvif_osd(const char *osds, size_t len, const char *opts, size_t olen, cs_osd_caps_t *c, cs_osd_t *v)
{
    if (!opts || !olen) return;
    osd_t name, time, more[CS_TEXTS_MAX];
    int n = osd_find(osds, len, opts, olen, &name, &time, more), others = 0;
    for (int i = 0; i < n; ++i) others |= more[i].text[0] != 0;
    char t[32];
    size_t from = 0;
    unsigned texts = 0;
    const char *to;
    size_t tol;
    if (inside(opts, olen, "TextOption", &to, &tol) == 0)
        while (disc_xml_text(to, tol, "Type", t, sizeof t, &from) == 0) {
            if (!strcmp(t, "Plain")) texts |= 1;
            if (!strcmp(t, "Date") || !strcmp(t, "Time") || !strcmp(t, "DateAndTime")) texts |= 2;
        }
    if (texts) {
        c->positions = corners(opts, olen);
        if (!c->positions) c->positions = CORNERS;
    }
    if (texts & 1) {
        c->name_len = CS_NAME_MAX - 1;
        /* the name is the first text: hidden, the next would be read as it */
        c->name_switch = !(name.kind && others);
    }
    if (texts & 2) c->time_switch = 1;
    v->title.on = name.kind != 0;
    v->title.pos = name.kind ? name.pos : CS_POS_UL;
    v->title.x = name.x;
    v->title.y = name.y;
    snprintf(v->name, sizeof v->name, "%s", name.text);
    v->time.on = time.kind != 0;
    v->time.pos = time.kind ? time.pos : CS_POS_UR;
    v->time.x = time.x;
    v->time.y = time.y;
}

/* ---- the calls ------------------------------------------------------------------------------------ */

typedef struct {
    char host[128], user[CAM_USER_MAX], pass[CAM_PASS_MAX], onvif_url[160];
    const volatile int *quit;
    disc_onvif_t dev, media, media2, imaging;
    int by_xy;                          /* its OSDs are placed by coordinates alone */
    int boxed;                          /* ... and its texts in boxes (Dahua) */
    int has_media, has_media2, has_imaging;
    /* What GetProfiles said. */
    char prof[CS_STREAMS][64], venc[CS_STREAMS][64], vsc[64], source[64];
    int  channel;                   /* the device's channel, its profiles' */
} conn_t;

static void wipe(void *p, size_t n)
{
    volatile unsigned char *q = p;
    while (n--) *q++ = 0;
}

/* One call: 0 with r->body (free it) or `r` NULL, 1 the camera does not
 * do it, -1 failed (`err`). */
static int call(disc_onvif_t *svc, const char *body, const char *what, disc_http_t *r, char *err, size_t cap)
{
    disc_http_t tmp;
    disc_http_t *rr = r ? r : &tmp;
    disc_rc_t rc = disc_onvif_call(svc, NULL, NULL, body, CALL_MS, rr, what, err, cap);
    if (rc != DISC_OK) return rc == DISC_EUNSUPPORTED ? 1 : -1;
    if (!r) free(tmp.body);
    return 0;
}

static int service_addr(const char *xml, size_t len, const char *cap_el, const char *ns, char *out, size_t cap)
{
    size_t c0, c1, after, from = 0;
    out[0] = 0;
    if (cap_el && disc_xml_elem(xml, len, cap_el, 0, NULL, &c0, &c1, NULL) == 0 &&
        disc_xml_text(xml + c0, c1 - c0, "XAddr", out, cap, NULL) == 0 && !strncasecmp(out, "http://", 7))
        return 0;
    while (disc_xml_elem(xml, len, "Service", from, NULL, &c0, &c1, &after) == 0) {
        char n[96];
        if (disc_xml_text(xml + c0, c1 - c0, "Namespace", n, sizeof n, NULL) == 0 && !strcmp(n, ns) &&
            disc_xml_text(xml + c0, c1 - c0, "XAddr", out, cap, NULL) == 0 && !strncasecmp(out, "http://", 7))
            return 0;
        from = after;
    }
    out[0] = 0;
    return -1;
}

static int sub(conn_t *c, disc_onvif_t *svc, const char *xaddr)
{
    if (disc_onvif_init(svc, xaddr, c->onvif_url[0] ? NULL : c->host, c->user, c->pass) < 0) return -1;
    svc->clock_offset = c->dev.clock_offset;
    svc->stop = c->quit;
    return 0;
}

/* The device service, then the Media, Media2 and Imaging ones. 0, 1 none, -1. */
static int find(conn_t *c, char *err, size_t cap)
{
    char cand[3][192];
    int n = 0;
    if (c->onvif_url[0]) {
        snprintf(cand[n++], sizeof cand[0], "%s", c->onvif_url);
    } else {
        char x[160];
        if (disc_xaddr_of(c->host, x, sizeof x) == 0 && !strncasecmp(x, "http://", 7))
            snprintf(cand[n++], sizeof cand[0], "%s", x);
        snprintf(cand[n++], sizeof cand[0], "http://%s/onvif/device_service", c->host);
        snprintf(cand[n++], sizeof cand[0], "http://%s:8899/onvif/device_service", c->host);
    }
    snprintf(err, cap, "no ONVIF device service");
    for (int i = 0; i < n && !(c->quit && *c->quit); ++i) {
        if (disc_onvif_init(&c->dev, cand[i], c->onvif_url[0] ? NULL : c->host, c->user, c->pass) < 0) continue;
        c->dev.stop = c->quit;
        disc_onvif_clock(&c->dev);
        disc_http_t r;
        char e[128];
        char media[192] = "", media2[192] = "", img[192] = "";
        int rc = call(&c->dev, "<tds:GetCapabilities><tds:Category>All</tds:Category></tds:GetCapabilities>",
                      "GetCapabilities", &r, e, sizeof e);
        if (rc == 0) {
            service_addr(r.body, r.len, "Media", NS_MEDIA, media, sizeof media);
            service_addr(r.body, r.len, "Imaging", NS_IMG, img, sizeof img);
            free(r.body);
        }
        if (rc != -1 && call(&c->dev, "<tds:GetServices><tds:IncludeCapability>false</tds:IncludeCapability>"
                                      "</tds:GetServices>", "GetServices", &r, e, sizeof e) == 0) {
            if (!media[0]) service_addr(r.body, r.len, NULL, NS_MEDIA, media, sizeof media);
            service_addr(r.body, r.len, NULL, NS_MEDIA2, media2, sizeof media2);
            if (!img[0]) service_addr(r.body, r.len, NULL, NS_IMG, img, sizeof img);
            free(r.body);
            rc = 0;
        }
        if (rc != 0) {
            snprintf(err, cap, "%.70s: %s", cand[i], e);
            if (strstr(e, "not authorized")) return -1;
            continue;
        }
        c->has_media = media[0] && sub(c, &c->media, media) == 0;
        c->has_media2 = media2[0] && sub(c, &c->media2, media2) == 0;
        c->has_imaging = img[0] && sub(c, &c->imaging, img) == 0;
        if (!c->has_media && !c->has_media2) {
            snprintf(err, cap, "the camera has no ONVIF media service");
            return 1;
        }
        return 0;
    }
    return -1;
}

static int conn_init(conn_t *c, const cs_camera_t *cam, const volatile int *quit, char *err, size_t cap)
{
    memset(c, 0, sizeof *c);
    if (cam_addr_login(&cam->addr, "admin", c->host, sizeof c->host, c->user, sizeof c->user, c->pass,
                       sizeof c->pass) < 0) {
        snprintf(err, cap, "no camera address ONVIF can use");
        return -1;
    }
    cam_addr_onvif_url(&cam->addr, c->onvif_url, sizeof c->onvif_url);
    c->channel = cam->addr.channel;
    c->quit = quit;
    return 0;
}

/* GetProfiles (Media2's when there is one, else Media's): the streams'
 * encoder configurations and the picture's source. */
static int profiles(conn_t *c, char *err, size_t cap)
{
    disc_http_t r;
    int m2 = c->has_media2;
    int rc = m2 ? call(&c->media2, "<tr2:GetProfiles " TR2 "><tr2:Type>All</tr2:Type></tr2:GetProfiles>",
                       "GetProfiles", &r, err, cap)
                : call(&c->media, "<trt:GetProfiles/>", "GetProfiles", &r, err, cap);
    if (rc != 0) return rc;
    const char *venc_el = m2 ? "VideoEncoder" : "VideoEncoderConfiguration";
    const char *vsc_el = m2 ? "VideoSource" : "VideoSourceConfiguration";
    size_t tag, c0, c1, after, from = 0;
    int n = 0;
    /* Device channel c->channel's streams (every profile's where the answer
     * names no source). Its number counts the sources of Media's answer,
     * which is how its stream was found: Media2's may list them in another
     * order, so there it is its source token that picks them. */
    char mine[2][64], src[64] = "";
    int only = disc_onvif_channel_profiles(r.body, r.len, c->channel, mine, NULL) > 0;
    if (m2 && c->has_media) {
        disc_http_t r1;
        char e1[96];
        if (call(&c->media, "<trt:GetProfiles/>", "GetProfiles", &r1, e1, sizeof e1) == 0) {
            if (disc_onvif_channel_source(r1.body, r1.len, c->channel, src, sizeof src) < 0) src[0] = 0;
            free(r1.body);
        }
        if (src[0]) only = 0;
    }
    if (!only && !src[0] && c->channel > 0) {
        free(r.body);
        snprintf(err, cap, "the camera has no channel %d now", c->channel + 1);
        return 1;
    }
    while (n < CS_STREAMS && disc_xml_elem(r.body, r.len, "Profiles", from, &tag, &c0, &c1, &after) == 0) {
        const char *p = r.body + c0;
        size_t pl = c1 - c0;
        char ptok[64], vtok[64];
        size_t at = tag;
        disc_xml_attr(r.body, r.len, "Profiles", "token", ptok, sizeof ptok, &at);
        from = after;
        if (only && strcmp(ptok, mine[0]) && strcmp(ptok, mine[1])) continue;
        if (src[0]) {
            char s1[64] = "";
            const char *v;
            size_t vl;
            if (inside(p, pl, vsc_el, &v, &vl) == 0) text(v, vl, "SourceToken", s1, sizeof s1);
            if (strcmp(s1, src)) continue;
        }
        if (attr(p, pl, venc_el, "token", vtok, sizeof vtok) < 0 || !vtok[0]) continue;
        if (n == 1 && !strcmp(vtok, c->venc[0])) continue;
        if (!c->vsc[0]) {
            attr(p, pl, vsc_el, "token", c->vsc, sizeof c->vsc);
            const char *v;
            size_t vl;
            if (inside(p, pl, vsc_el, &v, &vl) == 0) text(v, vl, "SourceToken", c->source, sizeof c->source);
        }
        snprintf(c->prof[n], sizeof c->prof[n], "%s", ptok);
        snprintf(c->venc[n], sizeof c->venc[n], "%s", vtok);
        ++n;
    }
    free(r.body);
    if (!n) {
        snprintf(err, cap, "no video encoder in the camera's media profiles");
        return 1;
    }
    return 0;
}

/* One stream's configuration and options: 0, or -1/1 with `err`; the
 * bodies' (free them). */
static int venc_get(conn_t *c, int s, disc_http_t *cfg, disc_http_t *opt, char *err, size_t cap)
{
    char body[512], t1[96], t2[96];
    esc(c->venc[s], t1, sizeof t1);
    esc(c->prof[s], t2, sizeof t2);
    int rc;
    opt->body = NULL;
    if (c->has_media2) {
        snprintf(body, sizeof body, "<tr2:GetVideoEncoderConfigurations " TR2 "><tr2:ConfigurationToken>%s"
                                    "</tr2:ConfigurationToken></tr2:GetVideoEncoderConfigurations>", t1);
        if ((rc = call(&c->media2, body, "GetVideoEncoderConfigurations", cfg, err, cap)) != 0) return rc;
        snprintf(body, sizeof body, "<tr2:GetVideoEncoderConfigurationOptions " TR2 "><tr2:ConfigurationToken>%s"
                                    "</tr2:ConfigurationToken><tr2:ProfileToken>%s</tr2:ProfileToken>"
                                    "</tr2:GetVideoEncoderConfigurationOptions>", t1, t2);
        if (call(&c->media2, body, "GetVideoEncoderConfigurationOptions", opt, err, cap) != 0) opt->body = NULL;
        return 0;
    }
    snprintf(body, sizeof body, "<trt:GetVideoEncoderConfiguration><trt:ConfigurationToken>%s"
                                "</trt:ConfigurationToken></trt:GetVideoEncoderConfiguration>", t1);
    if ((rc = call(&c->media, body, "GetVideoEncoderConfiguration", cfg, err, cap)) != 0) return rc;
    snprintf(body, sizeof body, "<trt:GetVideoEncoderConfigurationOptions><trt:ConfigurationToken>%s"
                                "</trt:ConfigurationToken><trt:ProfileToken>%s</trt:ProfileToken>"
                                "</trt:GetVideoEncoderConfigurationOptions>", t1, t2);
    if (call(&c->media, body, "GetVideoEncoderConfigurationOptions", opt, err, cap) != 0) opt->body = NULL;
    return 0;
}

static void venc_parse(const conn_t *c, const disc_http_t *cfg, const disc_http_t *opt, cs_stream_caps_t *sc,
                       cs_stream_t *v)
{
    if (c->has_media2) cs_onvif_venc2(cfg->body, cfg->len, opt->body, opt->body ? opt->len : 0, sc, v);
    else cs_onvif_venc(cfg->body, cfg->len, opt->body, opt->body ? opt->len : 0, sc, v);
}

/* The video source configuration and whether it can turn: 0 with its
 * body (free it), else -1. */
static int vsc_get(conn_t *c, disc_http_t *cfg, int *can_rotate, char *err, size_t cap)
{
    *can_rotate = 0;
    if (!c->has_media || !c->vsc[0]) return -1;
    char body[512], t[96];
    esc(c->vsc, t, sizeof t);
    disc_http_t o;
    snprintf(body, sizeof body, "<trt:GetVideoSourceConfigurationOptions><trt:ConfigurationToken>%s"
                                "</trt:ConfigurationToken></trt:GetVideoSourceConfigurationOptions>", t);
    if (call(&c->media, body, "GetVideoSourceConfigurationOptions", &o, err, cap) != 0) return -1;
    const char *ro;
    size_t rl;
    char m[16];
    size_t from = 0;
    if (inside(o.body, o.len, "Rotate", &ro, &rl) == 0)
        while (disc_xml_text(ro, rl, "Mode", m, sizeof m, &from) == 0) *can_rotate |= !strcasecmp(m, "ON");
    free(o.body);
    if (!*can_rotate) return -1;
    snprintf(body, sizeof body, "<trt:GetVideoSourceConfiguration><trt:ConfigurationToken>%s"
                                "</trt:ConfigurationToken></trt:GetVideoSourceConfiguration>", t);
    return call(&c->media, body, "GetVideoSourceConfiguration", cfg, err, cap) == 0 ? 0 : -1;
}

static int rotated(const disc_http_t *cfg)
{
    const char *ro;
    size_t rl;
    char m[16];
    int deg = 180;
    if (inside(cfg->body, cfg->len, "Rotate", &ro, &rl) < 0 || text(ro, rl, "Mode", m, sizeof m) < 0) return 0;
    inum(ro, rl, "Degree", &deg);
    return !strcasecmp(m, "ON") && deg == 180;
}

/* The OSD service (Media's, else Media2's) and its prefix. */
static disc_onvif_t *osd_svc(conn_t *c, const char **pre, const char **ns)
{
    if (c->has_media) {
        *pre = "trt";
        *ns = "";
        return &c->media;
    }
    *pre = "tr2";
    *ns = " " TR2;
    return &c->media2;
}

static int osd_get(conn_t *c, disc_http_t *osds, disc_http_t *opts, char *err, size_t cap)
{
    if (!c->vsc[0]) return -1;
    const char *pre, *ns;
    disc_onvif_t *svc = osd_svc(c, &pre, &ns);
    char body[512], t[96];
    esc(c->vsc, t, sizeof t);
    snprintf(body, sizeof body, "<%s:GetOSDOptions%s><%s:ConfigurationToken>%s</%s:ConfigurationToken></%s:GetOSDOptions>",
             pre, ns, pre, t, pre, pre);
    if (call(svc, body, "GetOSDOptions", opts, err, cap) != 0) return -1;
    snprintf(body, sizeof body, "<%s:GetOSDs%s><%s:ConfigurationToken>%s</%s:ConfigurationToken></%s:GetOSDs>", pre, ns,
             pre, t, pre, pre);
    if (call(svc, body, "GetOSDs", osds, err, cap) != 0) {
        free(opts->body);
        return -1;
    }
    return 0;
}

static int imaging_get(conn_t *c, disc_http_t *set, disc_http_t *opt, char *err, size_t cap)
{
    if (!c->has_imaging || !c->source[0]) return -1;
    char body[512], t[96];
    esc(c->source, t, sizeof t);
    snprintf(body, sizeof body, "<timg:GetImagingSettings " TIMG "><timg:VideoSourceToken>%s</timg:VideoSourceToken>"
                                "</timg:GetImagingSettings>", t);
    if (call(&c->imaging, body, "GetImagingSettings", set, err, cap) != 0) return -1;
    snprintf(body, sizeof body, "<timg:GetOptions " TIMG "><timg:VideoSourceToken>%s</timg:VideoSourceToken>"
                                "</timg:GetOptions>", t);
    if (call(&c->imaging, body, "GetOptions", opt, err, cap) != 0) {
        free(set->body);
        return -1;
    }
    return 0;
}

/* `parts` read: 0, 1 none, -1. */
static int read_parts(conn_t *c, unsigned parts, cs_caps_t *caps, cs_set_t *s, char *err, size_t cap)
{
    int rc = find(c, err, cap);
    if (rc) return rc;
    if ((rc = profiles(c, err, cap)) != 0) return rc;
    char e[160];
    for (int i = 0; i < CS_STREAMS; ++i) {
        disc_http_t cfg, opt;
        if (!(parts & CS_PART_ENC) || !c->venc[i][0] || venc_get(c, i, &cfg, &opt, e, sizeof e) != 0) continue;
        venc_parse(c, &cfg, &opt, &caps->stream[i], &s->stream[i]);
        free(cfg.body);
        free(opt.body);
    }
    if (!caps->stream[0].present) caps->stream[1].present = 0;
    disc_http_t a, b;
    if ((parts & CS_PART_IMAGE) && imaging_get(c, &a, &b, e, sizeof e) == 0) {
        cs_onvif_imaging(a.body, a.len, b.body, b.len, &caps->image, &s->image);
        free(a.body);
        free(b.body);
    }
    int can = 0;
    if ((parts & CS_PART_IMAGE) && vsc_get(c, &a, &can, e, sizeof e) == 0) {
        caps->image.mirror = caps->image.flip = caps->image.rotate_only = 1;
        s->image.mirror = s->image.flip = rotated(&a);
        free(a.body);
    }
    if ((parts & (CS_PART_OSD | CS_PART_TEXTS)) && osd_get(c, &a, &b, e, sizeof e) == 0) {
        if (parts & CS_PART_OSD) cs_onvif_osd(a.body, a.len, b.body, b.len, &caps->osd, &s->osd);
        cs_onvif_texts(a.body, a.len, b.body, b.len, &caps->texts, &s->texts);
        free(a.body);
        free(b.body);
    }
    if (!cs_parts_offered(caps)) {
        snprintf(err, cap, "the camera's ONVIF offers none of its image, encoding or OSD settings");
        return 1;
    }
    err[0] = 0;
    return 0;
}

static int ofits(const cs_camera_t *cam)
{
    if (cam_is(&cam->addr, "capture")) return 0;
    return cam_is(&cam->addr, "netip") ? 1 : 2;
}

static int oread(const cs_camera_t *cam, const volatile int *quit, unsigned parts, cs_caps_t *caps, cs_set_t *set, char *err,
                 size_t cap)
{
    conn_t *c = calloc(1, sizeof *c);
    if (!c) {
        snprintf(err, cap, "out of memory");
        return -1;
    }
    int rc = conn_init(c, cam, quit, err, cap) < 0 ? -1 : read_parts(c, parts, caps, set, err, cap);
    wipe(c, sizeof *c);
    free(c);
    return rc;
}

/* One Set call; a refusal said. 0, or -1. */
static int set_call(disc_onvif_t *svc, const char *body, const char *what, char refused[][160], int max, int *n)
{
    char e[160];
    if (call(svc, body, what, NULL, e, sizeof e) == 0) return 0;
    cs_refuse(refused, max, n, "%s", e);
    return -1;
}

static int write_image(conn_t *c, const cs_set_t *want, char *body, char refused[][160], int max, int *n, int *sent)
{
    char e[160];
    int bad = 0;
    disc_http_t a, b;
    if (imaging_get(c, &a, &b, e, sizeof e) == 0) {
        cs_image_caps_t ic;
        cs_image_t now;
        cs_caps_t tmp;
        cs_set_t tv;
        cs_caps_none(&tmp);
        cs_set_none(&tv);
        ic = tmp.image;
        now = tv.image;
        cs_onvif_imaging(a.body, a.len, b.body, b.len, &ic, &now);
        free(a.body);
        free(b.body);
        char inner[2048], t[96];
        if (cs_onvif_imaging_body(&ic, &now, &want->image, inner, sizeof inner) == 0 && inner[0]) {
            esc(c->source, t, sizeof t);
            snprintf(body, BODY_MAX, "<timg:SetImagingSettings " TIMG "><timg:VideoSourceToken>%s</timg:VideoSourceToken>"
                                     "<timg:ImagingSettings>%s</timg:ImagingSettings><timg:ForcePersistence>true"
                                     "</timg:ForcePersistence></timg:SetImagingSettings>", t, inner);
            ++*sent;
            bad += set_call(&c->imaging, body, "SetImagingSettings", refused, max, n) < 0;
        }
    }
    int can = 0;
    if (vsc_get(c, &a, &can, e, sizeof e) == 0) {
        int now = rotated(&a), w = want->image.mirror && want->image.flip;
        if (w != now) {
            venc_raw_t r;
            venc_raw(a.body, a.len, "Configuration", &r);
            char src[96];
            int x = 0, y = 0, wd = 0, ht = 0;
            char v[24];
            text(a.body, a.len, "SourceToken", v, sizeof v);
            esc(v, src, sizeof src);
            if (attr(a.body, a.len, "Bounds", "x", v, sizeof v) == 0) x = atoi(v);
            if (attr(a.body, a.len, "Bounds", "y", v, sizeof v) == 0) y = atoi(v);
            if (attr(a.body, a.len, "Bounds", "width", v, sizeof v) == 0) wd = atoi(v);
            if (attr(a.body, a.len, "Bounds", "height", v, sizeof v) == 0) ht = atoi(v);
            snprintf(body, BODY_MAX,
                     "<trt:SetVideoSourceConfiguration><trt:Configuration token=\"%s\"><tt:Name>%s</tt:Name>"
                     "<tt:UseCount>%s</tt:UseCount><tt:SourceToken>%s</tt:SourceToken><tt:Bounds x=\"%d\" y=\"%d\" "
                     "width=\"%d\" height=\"%d\"/><tt:Extension><tt:Rotate><tt:Mode>%s</tt:Mode>%s</tt:Rotate>"
                     "</tt:Extension></trt:Configuration><trt:ForcePersistence>true</trt:ForcePersistence>"
                     "</trt:SetVideoSourceConfiguration>",
                     r.token, r.name, r.use[0] ? r.use : "1", src, x, y, wd, ht, w ? "ON" : "OFF",
                     w ? "<tt:Degree>180</tt:Degree>" : "");
            ++*sent;
            bad += set_call(&c->media, body, "SetVideoSourceConfiguration", refused, max, n) < 0;
        }
        free(a.body);
    }
    return bad;
}

static int write_enc(conn_t *c, const cs_set_t *want, char *body, char refused[][160], int max, int *n, int *sent)
{
    int bad = 0;
    for (int i = 0; i < CS_STREAMS; ++i) {
        disc_http_t cfg, opt;
        char e[160];
        if (!c->venc[i][0] || venc_get(c, i, &cfg, &opt, e, sizeof e) != 0) continue;
        cs_caps_t caps;
        cs_set_t now;
        cs_caps_none(&caps);
        cs_set_none(&now);
        venc_parse(c, &cfg, &opt, &caps.stream[i], &now.stream[i]);
        venc_raw_t r;
        venc_raw(cfg.body, cfg.len, c->has_media2 ? "Configurations" : "Configuration", &r);
        free(cfg.body);
        free(opt.body);
        cs_caps_t one = caps;
        if (i == 0) one.stream[1].present = 0;
        else one.stream[0].present = 0;
        if (!cs_differ(&one, CS_PART_ENC, &now, want)) continue;
        cs_stream_t w = want->stream[i];
        if (w.res.w <= 0) w.res = now.stream[i].res;
        int rc = c->has_media2 ? venc2_body(&r, &caps.stream[i], &w, body, BODY_MAX) : venc_body(&r, &w, body, BODY_MAX);
        ++*sent;
        if (rc < 0) {
            cs_refuse(refused, max, n, "SetVideoEncoderConfiguration: too long a request");
            ++bad;
            continue;
        }
        bad += set_call(c->has_media2 ? &c->media2 : &c->media, body, "SetVideoEncoderConfiguration", refused, max,
                        n) < 0;
    }
    return bad;
}

static int is_dahua(conn_t *c)
{
    disc_http_t r;
    char e[128], m[64] = "";
    if (call(&c->dev, "<tds:GetDeviceInformation/>", "GetDeviceInformation", &r, e, sizeof e) != 0) return 0;
    disc_xml_text(r.body, r.len, "Manufacturer", m, sizeof m, NULL);
    free(r.body);
    return !strncasecmp(m, "dahua", 5);
}

/* An OSD element for SetOSD / CreateOSD: `token` "" for a new one. */
static void osd_xml(buf_t *o, const char *pre, const char *token, const char *vsc, int time, int pos, const int xy[2],
                    const char *text_)
{
    char tok[96], v[96], txt[CS_NAME_MAX * 6];
    esc(token, tok, sizeof tok);
    esc(vsc, v, sizeof v);
    esc(text_, txt, sizeof txt);
    put(o, "<%s:OSD token=\"%s\"><tt:VideoSourceConfigurationToken>%s</tt:VideoSourceConfigurationToken>"
           "<tt:Type>Text</tt:Type><tt:Position><tt:Type>%s</tt:Type>", pre, tok, v, pos_word(xy ? CS_POS_CUSTOM : pos));
    if (xy) put(o, "<tt:Pos x=\"%.4f\" y=\"%.4f\"/>", xy[0] * 2.0 / CS_COORD - 1, 1 - xy[1] * 2.0 / CS_COORD);
    put(o, "</tt:Position><tt:TextString>");
    if (time) put(o, "<tt:Type>DateAndTime</tt:Type><tt:DateFormat>yyyy-MM-dd</tt:DateFormat>"
                     "<tt:TimeFormat>HH:mm:ss</tt:TimeFormat>");
    else put(o, "<tt:Type>Plain</tt:Type><tt:PlainText>%s</tt:PlainText>", txt);
    put(o, "</tt:TextString></%s:OSD>", pre);
}

static int write_osd_item(conn_t *c, const osd_t *have, int time, const cs_osd_item_t *w, const char *name,
                          int name_changed, char *body, char refused[][160], int max, int *n, int *sent)
{
    const char *pre, *ns;
    disc_onvif_t *svc = osd_svc(c, &pre, &ns);
    buf_t o = { body, BODY_MAX, 0 };
    const char *what;
    /* Where: a corner by its name; by coordinates on a camera that has no
     * names for them, and for one kept where the camera has it. */
    int pos = w->pos == CS_POS_CUSTOM && !have->kind ? CS_POS_UL : w->pos, at[2] = { have->x, have->y };
    const int *xy = pos == CS_POS_CUSTOM || c->by_xy ? at : NULL;
    if (xy && pos != CS_POS_CUSTOM) corner_xy(pos, time ? TIME_LIKE : name, !time && c->boxed, &at[0], &at[1]);
    if (!w->on && have->kind) {
        char t[96];
        esc(have->token, t, sizeof t);
        put(&o, "<%s:DeleteOSD%s><%s:OSDToken>%s</%s:OSDToken></%s:DeleteOSD>", pre, ns, pre, t, pre, pre);
        what = "DeleteOSD";
    } else if (w->on && !have->kind) {
        put(&o, "<%s:CreateOSD%s>", pre, ns);
        osd_xml(&o, pre, "", c->vsc, time, pos, xy, name);
        put(&o, "</%s:CreateOSD>", pre);
        what = "CreateOSD";
    } else if (w->on && (w->pos != have->pos || name_changed)) {
        put(&o, "<%s:SetOSD%s>", pre, ns);
        osd_xml(&o, pre, have->token, c->vsc, time, pos, xy, name);
        put(&o, "</%s:SetOSD>", pre);
        what = "SetOSD";
    } else {
        return 0;
    }
    ++*sent;
    if (done(&o) < 0) {
        cs_refuse(refused, max, n, "%s: too long a request", what);
        return 1;
    }
    return set_call(svc, body, what, refused, max, n) < 0;
}

/* The texts past the name. */
static int write_texts(conn_t *c, const osd_t *have, int n_have, const cs_texts_t *w, char *body, char refused[][160],
                       int max, int *n, int *sent)
{
    static const osd_t none;
    int bad = 0, of[CS_TEXTS_MAX];
    unsigned used = 0;
    /* Which of the camera's each line is: the one with its text, else the
     * one at its place. A line taken out moves the others up: by their
     * number the next one would be written over it, where it stood. */
    for (int i = 0; i < CS_TEXTS_MAX; ++i) of[i] = -1;
    for (int pass = 0; pass < 2; ++pass)
        for (int i = 0; i < CS_TEXTS_MAX; ++i) {
            if (!w->t[i].s[0] || of[i] >= 0) continue;
            int best = 0;
            for (int k = 0; k < n_have; ++k) {
                int same = !strcmp(have[k].text, w->t[i].s), at = have[k].pos == w->t[i].pos,
                    score = 4 * same + 2 * at + (k == i) + 1;
                if ((used & 1u << k) || (!pass && !same) || score <= best) continue;
                best = score;
                of[i] = k;
            }
            if (of[i] >= 0) used |= 1u << of[i];
        }
    /* those gone first: a camera takes only so many */
    for (int k = 0; k < n_have; ++k) {
        cs_osd_item_t off = { 0, have[k].pos, 0, 0 };
        if (!(used & 1u << k)) bad += write_osd_item(c, &have[k], 0, &off, "", 0, body, refused, max, n, sent);
    }
    for (int i = 0; i < CS_TEXTS_MAX; ++i) {
        const osd_t *h = of[i] >= 0 ? &have[of[i]] : &none;
        cs_osd_item_t it = { 1, w->t[i].pos, 0, 0 };
        if (it.pos == CS_POS_CUSTOM && h->kind) it.pos = h->pos;        /* where the camera has it */
        if (w->t[i].s[0])
            bad += write_osd_item(c, h, 0, &it, w->t[i].s, strcmp(h->text, w->t[i].s) != 0, body, refused, max, n, sent);
    }
    return bad;
}

static int write_osd(conn_t *c, unsigned parts, const cs_set_t *want, char *body, char refused[][160], int max, int *n, int *sent)
{
    disc_http_t a, b;
    char e[160];
    if (osd_get(c, &a, &b, e, sizeof e) != 0) {
        cs_refuse(refused, max, n, "%s", e);
        ++*sent;
        return 1;
    }
    osd_t name, time, more[CS_TEXTS_MAX];
    int n_more = osd_find(a.body, a.len, b.body, b.len, &name, &time, more), bad = 0;
    c->by_xy = !corners(b.body, b.len);
    c->boxed = c->by_xy && is_dahua(c);
    free(a.body);
    free(b.body);
    if (parts & CS_PART_OSD) {
        cs_osd_item_t title = want->osd.title;
        for (int i = 0; i < CS_TEXTS_MAX && !title.on && name.kind; ++i)
            if ((parts & CS_PART_TEXTS) ? want->texts.t[i].s[0] : i < n_more && more[i].text[0]) {
                title.on = 1;
                cs_refuse(refused, max, n, "the name stays while there are other texts");
                ++bad;
                ++*sent;
            }
        bad += write_osd_item(c, &name, 0, &title, want->osd.name, strcmp(name.text, want->osd.name) != 0,
                              body, refused, max, n, sent);
        bad += write_osd_item(c, &time, 1, &want->osd.time, "", 0, body, refused, max, n, sent);
    }
    if (parts & CS_PART_TEXTS) bad += write_texts(c, more, n_more, &want->texts, body, refused, max, n, sent);
    return bad;
}

static int owrite(const cs_camera_t *cam, const volatile int *quit, unsigned parts, const cs_set_t *cur,
                  const cs_set_t *want, char refused[][160], int max, int *n_refused)
{
    (void)cur;
    conn_t *c = calloc(1, sizeof *c);
    char *body = malloc(BODY_MAX), err[160];
    if (!c || !body) {
        free(c);
        free(body);
        cs_refuse(refused, max, n_refused, "onvif: out of memory");
        return -1;
    }
    int rc = conn_init(c, cam, quit, err, sizeof err) < 0 ? -1 : find(c, err, sizeof err);
    if (rc == 0) rc = profiles(c, err, sizeof err);
    int bad = 0, sent = 0;
    if (rc != 0) {
        cs_refuse(refused, max, n_refused, "onvif: %s", err);
    } else {
        if (parts & CS_PART_IMAGE) bad += write_image(c, want, body, refused, max, n_refused, &sent);
        if (parts & CS_PART_ENC) bad += write_enc(c, want, body, refused, max, n_refused, &sent);
        if (parts & (CS_PART_OSD | CS_PART_TEXTS)) bad += write_osd(c, parts, want, body, refused, max, n_refused, &sent);
    }
    wipe(c, sizeof *c);
    free(c);
    free(body);
    if (rc != 0) return -1;
    return sent && bad >= sent ? -1 : bad;
}

const cs_ops_t cs_onvif_ops = { "onvif", ofits, oread, owrite, CS_PART_IMAGE | CS_PART_ENC | CS_PART_OSD | CS_PART_TEXTS };
