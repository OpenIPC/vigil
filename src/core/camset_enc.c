/* SPDX-License-Identifier: GPL-3.0-or-later */
/* camset_enc.c — what an encoding setting allows of the others (camset.h),
 * pure: the codecs and their smart modes, the camera's encoding power
 * shared by its streams, the sub-stream's resolutions under a main one,
 * and the bitrate a quality means.
 *
 * A Xiongmai camera says how many pixels a second it encodes
 * (EncodeCapability's MaxEncodePowerPerChannel: 1920x1080 x 45, 1280x960 x
 * 30 + 720x576 x 25, ...) and does not check a setting against it: its own
 * clients do, over the streams switched on. Its variable bitrate is set by
 * the quality too: a table per resolution, 65 % of it for H.265, scaled by
 * the pictures of a GOP with the I-frame counted as ten. The rule was found
 * from what cameras keep, and gives each of their numbers. */
#include <string.h>

#include "camset.h"

static const struct { int base, smart; } CODEC[CS_CODEC_N] = {
    [CS_CODEC_H264] = { CS_CODEC_H264, 0 },   [CS_CODEC_H264P] = { CS_CODEC_H264, 1 },
    [CS_CODEC_H265] = { CS_CODEC_H265, 0 },   [CS_CODEC_H265P] = { CS_CODEC_H265, 1 },
    [CS_CODEC_H265PP] = { CS_CODEC_H265, 2 },
};

int cs_codec_base(int v) { return v >= 0 && v < CS_CODEC_N ? CODEC[v].base : v; }
int cs_codec_smart(int v) { return v >= 0 && v < CS_CODEC_N ? CODEC[v].smart : 0; }

int cs_codec_with(int base, int smart)
{
    int best = base;
    for (int i = 0; i < CS_CODEC_N; ++i)
        if (CODEC[i].base == base && CODEC[i].smart <= smart && CODEC[i].smart >= cs_codec_smart(best)) best = i;
    return best;
}

/* Pixels of a picture as the power is counted; 0 not known. */
static long long pixels(const cs_res_t *r)
{
    if (!strcmp(r->name, "D1")) return 720 * 576;       /* 704 wide on the wire */
    return (long long)r->w * r->h;
}

static long long cost(const cs_stream_caps_t *c, const cs_stream_t *v)
{
    return c->present && v->on && v->fps > 0 ? pixels(&v->res) * v->fps : 0;
}

int cs_fps_max(const cs_caps_t *caps, const cs_set_t *s, int st)
{
    const cs_stream_caps_t *c = &caps->stream[st];
    long long px = pixels(&s->stream[st].res);
    int max = c->fps.max;
    if (caps->power <= 0 || px <= 0) return max;
    long long n = (caps->power - cost(&caps->stream[!st], &s->stream[!st])) / px;
    if (n < max) max = n < c->fps.min ? c->fps.min : (int)n;
    return max;
}

unsigned cs_res_ok(const cs_caps_t *caps, const cs_set_t *s, int st)
{
    const cs_stream_caps_t *c = &caps->stream[st];
    unsigned all = c->n_res >= 32 ? ~0u : (1u << c->n_res) - 1;
    if (st != 1 || !caps->stream[0].present) return all;
    int m = cs_res_find(&caps->stream[0], &s->stream[0].res);
    return m >= 0 && c->with_main[m] ? c->with_main[m] & all : all;
}

/* kbit/s of the qualities 1..6 at up to that many pixels, H.264, a camera's
 * own table; HD1's (800x448) from what others keep, its ends and what is
 * over 5 Mpixel by its proportions). Cameras are not asked for theirs
 * (AVEnc.DefinitionCfgTable): the question crashes some, which then restart. */
static const struct { long long px; int kbps[6]; } RATE[] = {
    { 176 * 144, { 64, 128, 192, 384, 448, 512 } },
    { 352 * 288, { 64, 192, 384, 512, 768, 1024 } },
    { 800 * 448, { 384, 512, 768, 1024, 1536, 2048 } },
    { 720 * 576, { 512, 768, 1024, 1536, 2048, 2560 } },
    { 960 * 576, { 896, 1024, 1536, 2048, 3072, 4096 } },
    { 960 * 1080, { 1024, 1536, 2048, 2560, 3072, 4096 } },
    { 1280 * 960, { 1024, 1536, 2048, 3072, 4096, 5120 } },
    { 1920 * 1200, { 1024, 2048, 3072, 4096, 6144, 8192 } },
    { 2592 * 1944, { 1536, 3072, 4096, 6144, 8192, 10240 } },
    { 1LL << 40, { 3072, 6144, 8192, 10240, 12288, 16384 } },
};

int cs_vbr_rate(const cs_res_t *r, int quality)
{
    long long px = pixels(r);
    if (px <= 0 || quality < 1 || quality > 6) return 0;
    int i = 0;
    while (px > RATE[i].px) ++i;
    return RATE[i].kbps[quality - 1];
}

int cs_vbr_bitrate(const cs_caps_t *caps, int st, const cs_stream_t *v)
{
    int b = caps->vbr_fps > 0 ? cs_vbr_rate(&v->res, v->quality) : 0;
    if (!b || v->fps <= 0 || v->gop <= 0) return 0;
    if (cs_codec_base(v->codec) == CS_CODEC_H265) b = b * CS_VBR_H265 / 100;
    b = (int)((long long)b * (v->gop * v->fps + CS_VBR_I) / (v->gop * caps->vbr_fps + CS_VBR_I));
    const cs_range_t *r = &caps->stream[st].bitrate;
    return b < r->min ? r->min : b > r->max ? r->max : b;
}

int cs_vbr_fixed(const cs_caps_t *caps, int st, const cs_stream_t *v)
{
    return v->rc == CS_RC_VBR && CS_OFFERED(caps->stream[st].bitrate) && cs_vbr_bitrate(caps, st, v) > 0;
}

int cs_vbr_quality(const cs_caps_t *caps, int st, const cs_stream_t *v)
{
    int best = 0, by = 0;
    cs_stream_t t = *v;
    for (t.quality = 1; t.quality <= 6; ++t.quality) {
        int b = cs_vbr_bitrate(caps, st, &t), d = b > v->bitrate ? b - v->bitrate : v->bitrate - b;
        if (b && (!best || d < by)) {
            best = t.quality;
            by = d;
        }
    }
    return best;
}

static int same_rate(const cs_stream_t *a, const cs_stream_t *b)
{
    return cs_codec_base(a->codec) == cs_codec_base(b->codec) && a->res.w == b->res.w && a->res.h == b->res.h &&
           !strcmp(a->res.name, b->res.name) && a->fps == b->fps && a->gop == b->gop && a->quality == b->quality &&
           a->rc == b->rc;
}

unsigned cs_enc_fit(const cs_caps_t *caps, const cs_set_t *cur, cs_set_t *s, int st)
{
    unsigned did = 0;
    cs_stream_t *sub = &s->stream[1];
    const cs_stream_caps_t *sc = &caps->stream[1];
    int k = sc->present && sc->n_res ? cs_res_find(sc, &sub->res) : -1;
    unsigned ok = k >= 0 ? cs_res_ok(caps, s, 1) : 0;
    if (ok && !(ok & 1u << k)) {
        /* the nearest in size the main one leaves */
        long long px = pixels(&sub->res), by = -1;
        for (int i = 0; i < sc->n_res; ++i) {
            long long d = pixels(&sc->res[i]) - px;
            if (d < 0) d = -d;
            if ((ok & 1u << i) && (by < 0 || d < by)) {
                by = d;
                k = i;
            }
        }
        sub->res = sc->res[k];
        did |= CS_FIT_RES;
    }
    for (int i = 0; i < CS_STREAMS; ++i) {
        int n = i ? !st : st;           /* the one just changed first: the other keeps its rate */
        const cs_stream_caps_t *c = &caps->stream[n];
        cs_stream_t *v = &s->stream[n];
        if (!c->present || !v->on || !CS_OFFERED(c->fps)) continue;
        int max = cs_fps_max(caps, s, n);
        /* a stream that was off may have none */
        if (v->fps <= 0) v->fps = max < CS_FPS_USUAL ? max : CS_FPS_USUAL;
        if (v->fps > max) {
            v->fps = max;
            did |= n ? CS_FIT_FPS_SUB : CS_FIT_FPS_MAIN;
        }
    }
    for (int n = 0; n < CS_STREAMS; ++n) {
        cs_stream_t *v = &s->stream[n];
        if (!caps->stream[n].present || !cs_vbr_fixed(caps, n, v)) continue;
        /* untouched: what the camera has, whoever worked it out */
        v->bitrate = same_rate(v, &cur->stream[n]) ? cur->stream[n].bitrate : cs_vbr_bitrate(caps, n, v);
    }
    return did;
}
