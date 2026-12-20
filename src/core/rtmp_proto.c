/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rtmp_proto.c — RTMP's wire formats (rtmp_proto.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "au_norm.h"
#include "mp4.h"
#include "rtmp_proto.h"

/* ---- addresses ------------------------------------------------------------ */

int rtmp_url_parse(const char *url, const char *key, rtmp_url_t *out, char *err, size_t cap)
{
    memset(out, 0, sizeof *out);
    const char *p;
    if (!strncasecmp(url, "rtmp://", 7)) {
        p = url + 7;
    } else if (!strncasecmp(url, "rtmps://", 8)) {
        p = url + 8;
        out->tls = 1;
    } else {
        snprintf(err, cap, "not an rtmp:// or rtmps:// address");
        return -1;
    }
    size_t hl = strcspn(p, ":/?#");
    if (!hl || hl >= sizeof out->host) {
        snprintf(err, cap, "no server in the address");
        return -1;
    }
    memcpy(out->host, p, hl);
    p += hl;
    out->port = out->tls ? RTMPS_PORT : RTMP_PORT;
    int port_given = 0;
    if (*p == ':') {
        char *end;
        long v = strtol(p + 1, &end, 10);
        if (end == p + 1 || v < 1 || v > 65535 || (*end && *end != '/')) {
            snprintf(err, cap, "the port is not a number 1..65535");
            return -1;
        }
        out->port = (int)v;
        port_given = 1;
        p = end;
    }
    while (*p == '/') ++p;
    char path[768];
    if (strlen(p) >= sizeof path) {
        snprintf(err, cap, "the address is too long");
        return -1;
    }
    snprintf(path, sizeof path, "%s", p);
    size_t pl = strlen(path);
    while (pl && path[pl - 1] == '/') path[--pl] = 0;
    if (key && *key) {
        if (strlen(path) >= sizeof out->app || strlen(key) >= sizeof out->stream) {
            snprintf(err, cap, "the address or the key is too long");
            return -1;
        }
        snprintf(out->app, sizeof out->app, "%s", path);
        snprintf(out->stream, sizeof out->stream, "%s", key);
    } else {
        /* The stream is the last element; a query before it (none) stays
         * with it. */
        size_t q = strcspn(path, "?");
        char *slash = NULL;
        for (char *s = path; s < path + q; ++s)
            if (*s == '/') slash = s;
        if (!slash) {
            snprintf(err, cap, "no stream: the address needs an application and a stream (rtmp://host/live/name)");
            return -1;
        }
        *slash = 0;
        if (strlen(path) >= sizeof out->app || strlen(slash + 1) >= sizeof out->stream) {
            snprintf(err, cap, "the address is too long");
            return -1;
        }
        snprintf(out->app, sizeof out->app, "%s", path);
        snprintf(out->stream, sizeof out->stream, "%s", slash + 1);
    }
    if (!out->app[0] || !out->stream[0]) {
        snprintf(err, cap, !out->app[0] ? "no application in the address (rtmp://host/live)" : "no stream name");
        return -1;
    }
    char hp[160];
    if (port_given) snprintf(hp, sizeof hp, "%s:%d", out->host, out->port);
    else snprintf(hp, sizeof hp, "%s", out->host);
    if ((size_t)snprintf(out->tc_url, sizeof out->tc_url, "%s://%s/%s", out->tls ? "rtmps" : "rtmp", hp, out->app) >=
        sizeof out->tc_url) {
        snprintf(err, cap, "the address is too long");
        return -1;
    }
    return 0;
}

/* ---- the handshake ------------------------------------------------------------ */

void rtmp_hs_c0c1(uint8_t out[1 + RTMP_HS_SIZE], const uint8_t rnd[RTMP_HS_SIZE - 8])
{
    out[0] = 3;
    memset(out + 1, 0, 8);                  /* time 0, then zero (the simple handshake) */
    memcpy(out + 9, rnd, RTMP_HS_SIZE - 8);
}

int rtmp_hs_s0_ok(uint8_t s0) { return s0 == 3; }

/* ---- AMF0 ------------------------------------------------------------------ */

static void w_put(amf_w_t *w, const void *d, size_t n)
{
    if (w->err || w->len + n > w->cap) {
        w->err = 1;
        return;
    }
    memcpy(w->p + w->len, d, n);
    w->len += n;
}

static void w_u8(amf_w_t *w, uint8_t v) { w_put(w, &v, 1); }

static void w_u16(amf_w_t *w, uint16_t v)
{
    uint8_t b[2] = { (uint8_t)(v >> 8), (uint8_t)v };
    w_put(w, b, 2);
}

static void w_u32(amf_w_t *w, uint32_t v)
{
    uint8_t b[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
    w_put(w, b, 4);
}

void amf_num(amf_w_t *w, double v)
{
    uint64_t u;
    memcpy(&u, &v, 8);
    uint8_t b[9] = { 0x00 };
    for (int i = 0; i < 8; ++i) b[1 + i] = (uint8_t)(u >> (56 - 8 * i));
    w_put(w, b, 9);
}

void amf_bool(amf_w_t *w, int v)
{
    w_u8(w, 0x01);
    w_u8(w, v ? 1 : 0);
}

void amf_str(amf_w_t *w, const char *s)
{
    size_t n = strlen(s);
    if (n > 0xFFFF) {
        w_u8(w, 0x0C);                      /* long string */
        w_u32(w, (uint32_t)n);
    } else {
        w_u8(w, 0x02);
        w_u16(w, (uint16_t)n);
    }
    w_put(w, s, n);
}

void amf_null(amf_w_t *w) { w_u8(w, 0x05); }
void amf_obj_begin(amf_w_t *w) { w_u8(w, 0x03); }

void amf_key(amf_w_t *w, const char *k)
{
    size_t n = strlen(k);
    w_u16(w, (uint16_t)(n > 0xFFFF ? 0xFFFF : n));
    w_put(w, k, n > 0xFFFF ? 0xFFFF : n);
}

void amf_obj_end(amf_w_t *w)
{
    static const uint8_t e[3] = { 0, 0, 9 };
    w_put(w, e, 3);
}

void amf_array_begin(amf_w_t *w, uint32_t n)
{
    w_u8(w, 0x0A);
    w_u32(w, n);
}

void amf_ecma_begin(amf_w_t *w, uint32_t n)
{
    w_u8(w, 0x08);
    w_u32(w, n);
}

typedef struct {
    const uint8_t *p;
    size_t len, at;
} amf_r_t;

static int r_need(amf_r_t *r, size_t n) { return r->len - r->at >= n ? 0 : -1; }

static uint32_t rd_be(const uint8_t *p, int n)
{
    uint32_t v = 0;
    for (int i = 0; i < n; ++i) v = v << 8 | p[i];
    return v;
}

static double rd_num(const uint8_t *p)
{
    uint64_t u = 0;
    for (int i = 0; i < 8; ++i) u = u << 8 | p[i];
    double d;
    memcpy(&d, &u, 8);
    return d;
}

/* A string's bytes (after its marker); `lon`: a long string's 32-bit length. */
static int r_str(amf_r_t *r, int lon, const uint8_t **s, size_t *n)
{
    int lb = lon ? 4 : 2;
    if (r_need(r, (size_t)lb) < 0) return -1;
    *n = rd_be(r->p + r->at, lb);
    r->at += (size_t)lb;
    if (r_need(r, *n) < 0) return -1;
    *s = r->p + r->at;
    r->at += *n;
    return 0;
}

static void keep(char *dst, size_t cap, const uint8_t *s, size_t n)
{
    if (n >= cap) n = cap - 1;
    memcpy(dst, s, n);
    dst[n] = 0;
}

/* One value; in an object at depth 1 under key `key`, the code and the
 * description kept. `top`: a value of the command itself (a number
 * there is kept as num). */
static int r_value(amf_r_t *r, amf_cmd_t *c, int depth, const uint8_t *key, size_t klen, int top)
{
    if (depth > 8 || r_need(r, 1) < 0) return -1;
    uint8_t m = r->p[r->at++];
    const uint8_t *s;
    size_t n;
    switch (m) {
    case 0x00:                              /* number */
        if (r_need(r, 8) < 0) return -1;
        if (top && !c->has_num) {
            c->num = rd_num(r->p + r->at);
            c->has_num = 1;
        }
        r->at += 8;
        return 0;
    case 0x01:                              /* boolean */
        if (r_need(r, 1) < 0) return -1;
        r->at += 1;
        return 0;
    case 0x02:
    case 0x0C:                              /* string, long string */
        if (r_str(r, m == 0x0C, &s, &n) < 0) return -1;
        if (depth == 1 && key && klen == 4 && !memcmp(key, "code", 4)) keep(c->code, sizeof c->code, s, n);
        if (depth == 1 && key && klen == 11 && !memcmp(key, "description", 11)) keep(c->desc, sizeof c->desc, s, n);
        return 0;
    case 0x05:
    case 0x06:                              /* null, undefined */
        return 0;
    case 0x03:                              /* object */
    case 0x08:                              /* ECMA array */
        if (m == 0x08) {
            if (r_need(r, 4) < 0) return -1;
            r->at += 4;
        }
        for (;;) {
            if (r_need(r, 2) < 0) return -1;
            const uint8_t *k;
            size_t kl;
            if (r_str(r, 0, &k, &kl) < 0) return -1;
            if (r_need(r, 1) < 0) return -1;
            if (!kl && r->p[r->at] == 0x09) {
                r->at++;
                return 0;
            }
            if (r_value(r, c, depth + 1, k, kl, 0) < 0) return -1;
        }
    case 0x0A: {                            /* strict array */
        if (r_need(r, 4) < 0) return -1;
        uint32_t k = rd_be(r->p + r->at, 4);
        r->at += 4;
        for (uint32_t i = 0; i < k; ++i)
            if (r_value(r, c, depth + 1, NULL, 0, 0) < 0) return -1;
        return 0;
    }
    case 0x0B:                              /* date */
        if (r_need(r, 10) < 0) return -1;
        r->at += 10;
        return 0;
    default:
        return -1;
    }
}

int amf_cmd_parse(const uint8_t *p, size_t len, amf_cmd_t *out)
{
    memset(out, 0, sizeof *out);
    amf_r_t r = { p, len, 0 };
    const uint8_t *s;
    size_t n;
    if (r_need(&r, 1) < 0 || (p[0] != 0x02 && p[0] != 0x0C)) return -1;
    r.at = 1;
    if (r_str(&r, p[0] == 0x0C, &s, &n) < 0) return -1;
    keep(out->name, sizeof out->name, s, n);
    if (r.at == len) return 0;
    if (r_need(&r, 9) < 0 || p[r.at] != 0x00) return -1;
    out->txn = rd_num(p + r.at + 1);
    r.at += 9;
    while (r.at < len)
        if (r_value(&r, out, 0, NULL, 0, 1) < 0) return -1;
    return 0;
}

/* ---- chunks ------------------------------------------------------------------- */

size_t rtmp_chunk_room(size_t len, size_t chunk)
{
    size_t n = len ? (len + chunk - 1) / chunk : 1;
    return 12 + 4 + len + (n - 1) * (1 + 4);
}

size_t rtmp_chunk_pack(uint8_t *out, size_t cap, unsigned csid, uint32_t ts, uint8_t type, uint32_t msid,
                       const uint8_t *payload, size_t len, size_t chunk)
{
    if (csid < 2 || csid > 63 || !chunk || len > 0xFFFFFF || cap < rtmp_chunk_room(len, chunk)) return 0;
    int ext = ts >= 0xFFFFFF;
    uint32_t t3 = ext ? 0xFFFFFF : ts;
    size_t o = 0;
    out[o++] = (uint8_t)csid;               /* fmt 0 */
    out[o++] = (uint8_t)(t3 >> 16);
    out[o++] = (uint8_t)(t3 >> 8);
    out[o++] = (uint8_t)t3;
    out[o++] = (uint8_t)(len >> 16);
    out[o++] = (uint8_t)(len >> 8);
    out[o++] = (uint8_t)len;
    out[o++] = type;
    out[o++] = (uint8_t)msid;               /* little-endian, as the specification has it */
    out[o++] = (uint8_t)(msid >> 8);
    out[o++] = (uint8_t)(msid >> 16);
    out[o++] = (uint8_t)(msid >> 24);
    if (ext) {
        out[o++] = (uint8_t)(ts >> 24);
        out[o++] = (uint8_t)(ts >> 16);
        out[o++] = (uint8_t)(ts >> 8);
        out[o++] = (uint8_t)ts;
    }
    size_t at = 0;
    for (;;) {
        size_t k = len - at < chunk ? len - at : chunk;
        if (k) memcpy(out + o, payload + at, k);
        o += k;
        at += k;
        if (at >= len) break;
        out[o++] = (uint8_t)(0xC0 | csid);  /* fmt 3 */
        if (ext) {
            out[o++] = (uint8_t)(ts >> 24);
            out[o++] = (uint8_t)(ts >> 16);
            out[o++] = (uint8_t)(ts >> 8);
            out[o++] = (uint8_t)ts;
        }
    }
    return o;
}

void rtmp_rx_init(rtmp_rx_t *r)
{
    memset(r, 0, sizeof *r);
    r->chunk = 128;
}

void rtmp_rx_free(rtmp_rx_t *r)
{
    for (int i = 0; i < RTMP_RX_CSIDS; ++i) free(r->cs[i].buf);
    memset(r, 0, sizeof *r);
}

static rtmp_cs_t *cs_of(rtmp_rx_t *r, uint32_t csid, int fmt)
{
    rtmp_cs_t *free_one = NULL;
    for (int i = 0; i < RTMP_RX_CSIDS; ++i) {
        if (r->cs[i].used && r->cs[i].csid == csid) return &r->cs[i];
        if (!r->cs[i].used && !free_one) free_one = &r->cs[i];
    }
    /* A chunk stream's first chunk should have a full header; one that
     * does not starts from zeros, as librtmp takes it. */
    (void)fmt;
    if (!free_one) return NULL;
    free_one->used = 1;
    free_one->csid = csid;
    return free_one;
}

long rtmp_rx_feed(rtmp_rx_t *r, const uint8_t *p, size_t len, rtmp_msg_t *m, int *done)
{
    *done = 0;
    if (!len) return 0;
    size_t o = 1;
    int fmt = p[0] >> 6;
    uint32_t csid = p[0] & 0x3F;
    if (csid == 0) {
        if (len < 2) return 0;
        csid = 64u + p[1];
        o = 2;
    } else if (csid == 1) {
        if (len < 3) return 0;
        csid = 64u + p[1] + 256u * p[2];
        o = 3;
    }
    static const size_t mh[4] = { 11, 7, 3, 0 };
    if (len < o + mh[fmt]) return 0;
    rtmp_cs_t *c = cs_of(r, csid, fmt);
    if (!c) {
        snprintf(r->err, sizeof r->err, "chunk stream %u: more streams than followed", (unsigned)csid);
        return -1;
    }
    const uint8_t *h = p + o;
    uint32_t t3 = 0, mlen = c->len, mtype = c->type, msid = c->msid;
    if (fmt <= 2) t3 = rd_be(h, 3);
    if (fmt <= 1) {
        mlen = rd_be(h + 3, 3);
        mtype = h[6];
    }
    if (fmt == 0) msid = (uint32_t)h[7] | (uint32_t)h[8] << 8 | (uint32_t)h[9] << 16 | (uint32_t)h[10] << 24;
    o += mh[fmt];
    int ext = fmt <= 2 ? t3 == 0xFFFFFF : c->ext;
    uint32_t tsv = t3;
    if (ext) {
        if (len < o + 4) return 0;
        tsv = rd_be(p + o, 4);
        o += 4;
    }
    if (mlen > RTMP_MSG_MAX) {
        snprintf(r->err, sizeof r->err, "a message of %u bytes", (unsigned)mlen);
        return -1;
    }
    size_t have = fmt == 3 ? c->have : 0;   /* a new header starts a new message */
    size_t k = mlen - have < r->chunk ? mlen - have : r->chunk;
    if (len < o + k) return 0;

    /* The whole chunk is here: take it. */
    if (fmt <= 2 || c->have == 0) {
        if (fmt == 0) {
            c->ts = tsv;
            c->delta = 0;
        } else if (fmt <= 2) {
            c->delta = tsv;
            c->ts += tsv;
        } else {
            c->ts += c->delta;              /* a new message with the last one's delta */
        }
        c->ext = (uint8_t)ext;
        c->len = mlen;
        c->type = (uint8_t)mtype;
        c->msid = msid;
        c->have = 0;
        if (c->cap < mlen || !c->buf) {
            size_t nc = mlen < 4096 ? 4096 : mlen;
            uint8_t *nb = realloc(c->buf, nc);
            if (!nb) {
                snprintf(r->err, sizeof r->err, "out of memory");
                return -1;
            }
            c->buf = nb;
            c->cap = nc;
        }
    }
    memcpy(c->buf + c->have, p + o, k);
    c->have += k;
    o += k;
    if (c->have < c->len) return (long)o;
    c->have = 0;
    m->type = c->type;
    m->msid = c->msid;
    m->ts = c->ts;
    m->data = c->buf;
    m->len = c->len;
    *done = 1;
    if (c->type == RTMP_MSG_CHUNK_SIZE && c->len >= 4) {
        uint32_t v = rd_be(c->buf, 4) & 0x7FFFFFFF;
        if (v < 1 || v > (1u << 24)) {
            snprintf(r->err, sizeof r->err, "a chunk size of %u", (unsigned)v);
            return -1;
        }
        r->chunk = v;
    } else if (c->type == RTMP_MSG_ABORT && c->len >= 4) {
        uint32_t a = rd_be(c->buf, 4);
        for (int i = 0; i < RTMP_RX_CSIDS; ++i)
            if (r->cs[i].used && r->cs[i].csid == a) r->cs[i].have = 0;
    }
    return (long)o;
}

/* ---- FLV ---------------------------------------------------------------------- */

int rtmp_ps_from_au(vg_codec_t codec, const uint8_t *au, size_t len, rtmp_ps_t *ps)
{
    memset(ps, 0, sizeof *ps);
    ps->codec = codec;
    au_nals_t w;
    au_nals_init(&w, au, len);
    const uint8_t *nal;
    size_t n;
    int want = codec == VG_CODEC_H265 ? 3 : 2;
    while ((nal = au_nals_next(&w, &n))) {
        if (!n) continue;
        int slot = -1;
        if (codec == VG_CODEC_H265) {
            int t = (nal[0] >> 1) & 0x3F;
            if (t >= 32 && t <= 34) slot = t - 32;
        } else if (codec == VG_CODEC_H264) {
            int t = nal[0] & 0x1F;
            slot = t == 7 ? 0 : t == 8 ? 1 : -1;
        }
        if (slot >= 0 && !ps->len[slot]) {
            ps->ps[slot] = nal;
            ps->len[slot] = n;
        }
    }
    for (int i = 0; i < want; ++i)
        if (!ps->len[i]) return -1;
    ps->n = want;
    return 0;
}

int rtmp_ps_same(const rtmp_ps_t *a, const rtmp_ps_t *b)
{
    if (a->codec != b->codec || a->n != b->n) return 0;
    for (int i = 0; i < a->n; ++i)
        if (a->len[i] != b->len[i] || memcmp(a->ps[i], b->ps[i], a->len[i])) return 0;
    return 1;
}

long flv_video_seq(uint8_t *out, size_t cap, const rtmp_ps_t *ps)
{
    mp4_track_t t = { .codec = ps->codec, .n_ps = ps->n };
    for (int i = 0; i < ps->n && i < 3; ++i) {
        t.ps[i] = ps->ps[i];
        t.ps_len[i] = ps->len[i];
    }
    mp4_buf_t b = { 0 };
    if (mp4_config_box(&b, &t) < 0 || b.len < 8) {
        mp4_buf_free(&b);
        return -1;
    }
    size_t rec = b.len - 8, head = 5;
    if (head + rec > cap) {
        mp4_buf_free(&b);
        return -1;
    }
    if (ps->codec == VG_CODEC_H265) {
        out[0] = 0x80 | 1 << 4 | 0;         /* extended, keyframe, SequenceStart */
        memcpy(out + 1, "hvc1", 4);
    } else {
        static const uint8_t h[5] = { 0x17, 0x00, 0, 0, 0 };
        memcpy(out, h, 5);
    }
    memcpy(out + head, b.p + 8, rec);
    mp4_buf_free(&b);
    return (long)(head + rec);
}

size_t flv_video_head(uint8_t out[8], vg_codec_t codec, int key)
{
    if (codec == VG_CODEC_H265) {
        out[0] = (uint8_t)(0x80 | (key ? 1 : 2) << 4 | 3);     /* CodedFramesX: no composition time */
        memcpy(out + 1, "hvc1", 4);
        return 5;
    }
    out[0] = key ? 0x17 : 0x27;
    out[1] = 0x01;
    out[2] = out[3] = out[4] = 0;
    return 5;
}

/* Whether a NAL unit goes into an FLV access unit. */
static int nal_sent(vg_codec_t codec, const uint8_t *nal, size_t n)
{
    if (!n) return 0;
    if (codec == VG_CODEC_H265) {
        int t = (nal[0] >> 1) & 0x3F;
        return t < 32 || (t > 35 && t != 38);   /* not VPS, SPS, PPS, AUD, filler */
    }
    int t = nal[0] & 0x1F;
    return t != 7 && t != 8 && t != 9 && t != 12;
}

long flv_video_nals(uint8_t *out, size_t cap, vg_codec_t codec, const uint8_t *annexb, size_t len)
{
    au_nals_t w;
    au_nals_init(&w, annexb, len);
    const uint8_t *nal;
    size_t n, o = 0;
    while ((nal = au_nals_next(&w, &n))) {
        if (!nal_sent(codec, nal, n)) continue;
        if (o + 4 + n > cap) return -1;
        out[o++] = (uint8_t)(n >> 24);
        out[o++] = (uint8_t)(n >> 16);
        out[o++] = (uint8_t)(n >> 8);
        out[o++] = (uint8_t)n;
        memcpy(out + o, nal, n);
        o += n;
    }
    return (long)o;
}

void flv_aac_head(uint8_t out[2], int seq)
{
    out[0] = 0xAF;                          /* AAC, "44 kHz", 16-bit, stereo: as FLV wants for any AAC */
    out[1] = seq ? 0 : 1;
}

int flv_video_parse(const uint8_t *p, size_t len, flv_video_t *out)
{
    memset(out, 0, sizeof *out);
    if (len < 1) return -1;
    uint8_t b0 = p[0];
    if (b0 & 0x80) {                        /* Enhanced RTMP */
        if (len < 5) return -1;
        int ft = (b0 >> 4) & 7, pt = b0 & 0x0F;
        if (!memcmp(p + 1, "hvc1", 4)) out->codec = VG_CODEC_H265;
        else if (!memcmp(p + 1, "avc1", 4)) out->codec = VG_CODEC_H264;
        else return 0;                      /* av01, vp09: not taken */
        out->key = ft == 1;
        size_t o = 5;
        switch (pt) {
        case 0:
            out->seq = 1;
            break;
        case 1:
            if (len < o + 3) return -1;
            out->cts = (int32_t)(rd_be(p + o, 3) << 8) >> 8;
            o += 3;
            break;
        case 3:
            break;
        case 2:
            out->eos = 1;
            break;
        default:                            /* metadata, an MPEG-2 TS sequence start, multitrack */
            out->codec = VG_CODEC_NONE;
            return 0;
        }
        out->data = p + o;
        out->len = len - o;
        return 0;
    }
    int ft = b0 >> 4, id = b0 & 0x0F;
    if (id != 7 && id != 12) return 0;
    if (ft == 5) return 0;                  /* a video info / command frame */
    if (len < 5) return -1;
    out->codec = id == 7 ? VG_CODEC_H264 : VG_CODEC_H265;
    out->key = ft == 1;
    out->seq = p[1] == 0;
    out->eos = p[1] == 2;
    out->cts = (int32_t)(rd_be(p + 2, 3) << 8) >> 8;
    out->data = p + 5;
    out->len = len - 5;
    return 0;
}

int flv_record_ps(vg_codec_t codec, const uint8_t *rec, size_t len, rtmp_ps_t *ps, int *nal_len)
{
    memset(ps, 0, sizeof *ps);
    ps->codec = codec;
    if (codec == VG_CODEC_H264) {
        if (len < 7 || rec[0] != 1) return -1;
        *nal_len = (rec[4] & 3) + 1;
        size_t o = 5;
        for (int pass = 0; pass < 2; ++pass) {
            if (o >= len) return -1;
            unsigned k = pass ? rec[o] : rec[o] & 0x1F;
            ++o;
            for (unsigned i = 0; i < k; ++i) {
                if (o + 2 > len) return -1;
                size_t n = rd_be(rec + o, 2);
                o += 2;
                if (o + n > len) return -1;
                if (i == 0 && n) {
                    ps->ps[ps->n] = rec + o;
                    ps->len[ps->n] = n;
                }
                o += n;
            }
            if (!k) return -1;
            ps->n++;
        }
        return 0;
    }
    if (codec != VG_CODEC_H265 || len < 23 || rec[0] != 1) return -1;
    *nal_len = (rec[21] & 3) + 1;
    unsigned arrays = rec[22];
    size_t o = 23;
    const uint8_t *got[3] = { 0 };
    size_t gl[3] = { 0 };
    for (unsigned a = 0; a < arrays; ++a) {
        if (o + 3 > len) return -1;
        int t = rec[o] & 0x3F;
        unsigned k = rd_be(rec + o + 1, 2);
        o += 3;
        for (unsigned i = 0; i < k; ++i) {
            if (o + 2 > len) return -1;
            size_t n = rd_be(rec + o, 2);
            o += 2;
            if (o + n > len) return -1;
            if (t >= 32 && t <= 34 && !got[t - 32] && n) {
                got[t - 32] = rec + o;
                gl[t - 32] = n;
            }
            o += n;
        }
    }
    for (int i = 0; i < 3; ++i) {
        if (!got[i]) return -1;
        ps->ps[i] = got[i];
        ps->len[i] = gl[i];
    }
    ps->n = 3;
    return 0;
}

int flv_audio_parse(const uint8_t *p, size_t len, flv_audio_t *out)
{
    memset(out, 0, sizeof *out);
    if (len < 1) return -1;
    int fmt = p[0] >> 4;
    if (fmt == 10) {
        if (len < 2) return -1;
        out->codec = VG_AUDIO_AAC;
        out->seq = p[1] == 0;
        out->data = p + 2;
        out->len = len - 2;
        return 0;
    }
    if (fmt == 7 || fmt == 8) {
        out->codec = fmt == 7 ? VG_AUDIO_PCMA : VG_AUDIO_PCMU;
        out->rate = 8000;
        out->channels = (p[0] & 1) + 1;
        out->data = p + 1;
        out->len = len - 1;
    }
    return 0;
}

long flv_nals_annexb(uint8_t *out, size_t cap, const uint8_t *p, size_t len, int nal_len, const rtmp_ps_t *ps)
{
    static const uint8_t sc[4] = { 0, 0, 0, 1 };
    size_t o = 0;
    if (nal_len < 1 || nal_len > 4) return -1;
    for (int i = 0; ps && i < ps->n; ++i) {
        if (o + 4 + ps->len[i] > cap) return -1;
        memcpy(out + o, sc, 4);
        memcpy(out + o + 4, ps->ps[i], ps->len[i]);
        o += 4 + ps->len[i];
    }
    size_t at = 0;
    while (at < len) {
        if (at + (size_t)nal_len > len) return -1;
        size_t n = rd_be(p + at, nal_len);
        at += (size_t)nal_len;
        if (n > len - at) return -1;
        if (n) {
            if (o + 4 + n > cap) return -1;
            memcpy(out + o, sc, 4);
            memcpy(out + o + 4, p + at, n);
            o += 4 + n;
        }
        at += n;
    }
    return (long)o;
}
