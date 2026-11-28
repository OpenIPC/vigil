/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mp4.c — fragmented MP4 boxes for the live view (mp4.h).
 * ISO/IEC 14496-12 (boxes), 14496-15 (avcC 5.3.3.1, hvcC 8.3.3.1). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mp4.h"

void mp4_buf_free(mp4_buf_t *b)
{
    free(b->p);
    memset(b, 0, sizeof *b);
}

void mp4_put(mp4_buf_t *b, const void *data, size_t len)
{
    if (b->err) return;
    if (b->len + len > b->cap) {
        size_t cap = b->cap ? b->cap : 512;
        while (cap < b->len + len) cap *= 2;
        uint8_t *p = realloc(b->p, cap);
        if (!p) {
            b->err = 1;
            return;
        }
        b->p = p;
        b->cap = cap;
    }
    if (len) memcpy(b->p + b->len, data, len);
    b->len += len;
}

void mp4_u8(mp4_buf_t *b, uint8_t v) { mp4_put(b, &v, 1); }
void mp4_u16(mp4_buf_t *b, uint16_t v)
{
    uint8_t x[2] = { (uint8_t)(v >> 8), (uint8_t)v };
    mp4_put(b, x, 2);
}
void mp4_u32(mp4_buf_t *b, uint32_t v)
{
    uint8_t x[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
    mp4_put(b, x, 4);
}
void mp4_u64(mp4_buf_t *b, uint64_t v)
{
    mp4_u32(b, (uint32_t)(v >> 32));
    mp4_u32(b, (uint32_t)v);
}

size_t mp4_box_open(mp4_buf_t *b, const char type[4])
{
    size_t at = b->len;
    mp4_u32(b, 0);
    mp4_put(b, type, 4);
    return at;
}

size_t mp4_full_box_open(mp4_buf_t *b, const char type[4], uint8_t version, uint32_t flags)
{
    size_t at = mp4_box_open(b, type);
    mp4_u32(b, (uint32_t)version << 24 | (flags & 0xFFFFFF));
    return at;
}

void mp4_box_close(mp4_buf_t *b, size_t at)
{
    if (b->err) return;
    uint32_t size = (uint32_t)(b->len - at);
    b->p[at] = (uint8_t)(size >> 24);
    b->p[at + 1] = (uint8_t)(size >> 16);
    b->p[at + 2] = (uint8_t)(size >> 8);
    b->p[at + 3] = (uint8_t)size;
}

static void zeros(mp4_buf_t *b, size_t n)
{
    static const uint8_t z[32];
    while (n) {
        size_t k = n < sizeof z ? n : sizeof z;
        mp4_put(b, z, k);
        n -= k;
    }
}

static void matrix(mp4_buf_t *b)
{
    static const uint32_t m[9] = { 0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x40000000 };
    for (int i = 0; i < 9; ++i) mp4_u32(b, m[i]);
}

/* ---- what the parameter sets say ------------------------------------------------- */

/* An RBSP bit reader over a NAL unit, emulation prevention bytes skipped. */
typedef struct {
    const uint8_t *p;
    size_t         len, byte;
    int            bit, zeros, err;
} bits_t;

static unsigned bit1(bits_t *r)
{
    if (r->byte >= r->len) {
        r->err = 1;
        return 0;
    }
    if (r->bit == 0 && r->zeros >= 2 && r->p[r->byte] == 3) {
        ++r->byte;          /* 00 00 03: the 03 is not data */
        r->zeros = 0;
        if (r->byte >= r->len) {
            r->err = 1;
            return 0;
        }
    }
    uint8_t c = r->p[r->byte];
    unsigned v = c >> (7 - r->bit) & 1;
    if (++r->bit == 8) {
        r->bit = 0;
        r->zeros = c == 0 ? r->zeros + 1 : 0;
        ++r->byte;
    }
    return v;
}

static uint32_t bits(bits_t *r, int n)
{
    uint32_t v = 0;
    while (n--) v = v << 1 | bit1(r);
    return v;
}

static uint32_t ue(bits_t *r)
{
    int lz = 0;
    while (!bit1(r) && !r->err && lz < 32) ++lz;
    return lz >= 32 ? (r->err = 1, 0) : (uint32_t)((1ull << lz) - 1 + bits(r, lz));
}

typedef struct {
    uint8_t  ptl[12];               /* general profile_tier_level, as in the SPS */
    unsigned chroma, depth_luma, depth_chroma, sub_layers, nesting;
} hevc_sps_t;

static int hevc_sps(const uint8_t *nal, size_t len, hevc_sps_t *o)
{
    memset(o, 0, sizeof *o);
    bits_t r = { .p = nal, .len = len };
    bits(&r, 16);                   /* NAL unit header */
    bits(&r, 4);                    /* sps_video_parameter_set_id */
    unsigned msl = bits(&r, 3);
    o->sub_layers = msl + 1;
    o->nesting = bit1(&r);
    for (int i = 0; i < 12; ++i) o->ptl[i] = (uint8_t)bits(&r, 8);
    unsigned prof[8] = { 0 }, lev[8] = { 0 };
    for (unsigned i = 0; i < msl; ++i) {
        prof[i] = bit1(&r);
        lev[i] = bit1(&r);
    }
    if (msl > 0)
        for (unsigned i = msl; i < 8; ++i) bits(&r, 2);
    for (unsigned i = 0; i < msl; ++i) {
        if (prof[i]) {
            bits(&r, 32);
            bits(&r, 32);
            bits(&r, 24);
        }
        if (lev[i]) bits(&r, 8);
    }
    ue(&r);                         /* sps_seq_parameter_set_id */
    o->chroma = ue(&r);
    if (o->chroma == 3) bit1(&r);
    ue(&r);
    ue(&r);                         /* picture size */
    if (bit1(&r)) {
        ue(&r);
        ue(&r);
        ue(&r);
        ue(&r);
    }
    o->depth_luma = ue(&r);
    o->depth_chroma = ue(&r);
    return r.err || o->chroma > 3 || o->depth_luma > 8 || o->depth_chroma > 8 ? -1 : 0;
}

/* The parameter set of NAL type `type` (H.265 types; H.264: 7 SPS, 8 PPS). */
static int find_ps(const mp4_track_t *t, unsigned type)
{
    for (int i = 0; i < t->n_ps && i < 3; ++i) {
        if (!t->ps[i] || !t->ps_len[i]) continue;
        unsigned nt = t->codec == VG_CODEC_H265 ? (t->ps[i][0] >> 1) & 0x3f : t->ps[i][0] & 0x1f;
        if (nt == type) return i;
    }
    return -1;
}

int mp4_codec_string(const mp4_track_t *t, char *out, size_t cap)
{
    if (t->codec == VG_CODEC_H264) {
        int s = find_ps(t, 7);
        if (s < 0 || t->ps_len[s] < 4) return -1;
        snprintf(out, cap, "avc1.%02X%02X%02X", t->ps[s][1], t->ps[s][2], t->ps[s][3]);
        return 0;
    }
    if (t->codec != VG_CODEC_H265) return -1;
    int s = find_ps(t, 33);
    hevc_sps_t h;
    if (s < 0 || hevc_sps(t->ps[s], t->ps_len[s], &h) < 0) return -1;
    /* RFC 6381 / ISO 14496-15 E.3: space letter and profile, the
     * compatibility flags bit-reversed in hex, tier and level, the
     * constraint bytes with trailing zero bytes left out. */
    const uint8_t *p = h.ptl;
    unsigned space = p[0] >> 6, tier = p[0] >> 5 & 1, idc = p[0] & 0x1f;
    uint32_t compat = (uint32_t)p[1] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 8 | p[4], rev = 0;
    for (int i = 0; i < 32; ++i) rev |= (compat >> i & 1) << (31 - i);
    int n = snprintf(out, cap, "hvc1.%s%u.%X.%c%u", space ? (const char *[]){ "", "A", "B", "C" }[space] : "", idc,
                     rev, tier ? 'H' : 'L', p[11]);
    int last = 5;
    while (last >= 0 && p[5 + last] == 0) --last;
    for (int i = 0; i <= last && n > 0 && (size_t)n < cap; ++i)
        n += snprintf(out + n, cap - (size_t)n, ".%X", p[5 + i]);
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

static int avcc(mp4_buf_t *b, const mp4_track_t *t)
{
    int s = find_ps(t, 7), p = find_ps(t, 8);
    if (s < 0 || p < 0 || t->ps_len[s] < 4) return -1;
    size_t at = mp4_box_open(b, "avcC");
    mp4_u8(b, 1);
    mp4_put(b, t->ps[s] + 1, 3);       /* profile, compatibility, level */
    mp4_u8(b, 0xFF);                    /* 4-byte NAL lengths */
    mp4_u8(b, 0xE1);
    mp4_u16(b, (uint16_t)t->ps_len[s]);
    mp4_put(b, t->ps[s], t->ps_len[s]);
    mp4_u8(b, 1);
    mp4_u16(b, (uint16_t)t->ps_len[p]);
    mp4_put(b, t->ps[p], t->ps_len[p]);
    mp4_box_close(b, at);
    return 0;
}

static int hvcc(mp4_buf_t *b, const mp4_track_t *t)
{
    int v = find_ps(t, 32), s = find_ps(t, 33), p = find_ps(t, 34);
    hevc_sps_t h;
    if (v < 0 || s < 0 || p < 0 || hevc_sps(t->ps[s], t->ps_len[s], &h) < 0) return -1;
    size_t at = mp4_box_open(b, "hvcC");
    mp4_u8(b, 1);
    mp4_put(b, h.ptl, 12);
    mp4_u16(b, 0xF000);                 /* min_spatial_segmentation 0 */
    mp4_u8(b, 0xFC);                    /* parallelismType 0 */
    mp4_u8(b, (uint8_t)(0xFC | h.chroma));
    mp4_u8(b, (uint8_t)(0xF8 | h.depth_luma));
    mp4_u8(b, (uint8_t)(0xF8 | h.depth_chroma));
    mp4_u16(b, 0);                      /* avgFrameRate: not said */
    /* constantFrameRate 0, numTemporalLayers, temporalIdNested, 4-byte lengths */
    mp4_u8(b, (uint8_t)((h.sub_layers & 7) << 3 | (h.nesting & 1) << 2 | 3));
    mp4_u8(b, 3);
    const int order[3] = { v, s, p };
    for (int i = 0; i < 3; ++i) {
        const uint8_t *nal = t->ps[order[i]];
        mp4_u8(b, (uint8_t)(0x80 | ((nal[0] >> 1) & 0x3f)));     /* array_completeness */
        mp4_u16(b, 1);
        mp4_u16(b, (uint16_t)t->ps_len[order[i]]);
        mp4_put(b, nal, t->ps_len[order[i]]);
    }
    mp4_box_close(b, at);
    return 0;
}

int mp4_init(mp4_buf_t *b, const mp4_track_t *t, int64_t elst_media, uint64_t dur_ms)
{
    (void)elst_media;
    (void)dur_ms;
    if (t->codec != VG_CODEC_H264 && t->codec != VG_CODEC_H265) return -1;
    size_t start = b->len;
    size_t ftyp = mp4_box_open(b, "ftyp");
    mp4_put(b, "isom", 4);
    mp4_u32(b, 0x200);
    mp4_put(b, "isomiso6mp41", 12);
    mp4_put(b, t->codec == VG_CODEC_H264 ? "avc1" : "hvc1", 4);
    mp4_box_close(b, ftyp);

    size_t moov = mp4_box_open(b, "moov");
    size_t mvhd = mp4_full_box_open(b, "mvhd", 0, 0);
    mp4_u32(b, 0);
    mp4_u32(b, 0);                      /* created, modified */
    mp4_u32(b, 1000);
    mp4_u32(b, 0);                      /* timescale, duration: fragments say */
    mp4_u32(b, 0x10000);
    mp4_u16(b, 0x100);
    zeros(b, 10);
    matrix(b);
    zeros(b, 24);
    mp4_u32(b, 2);                      /* next track */
    mp4_box_close(b, mvhd);

    size_t trak = mp4_box_open(b, "trak");
    size_t tkhd = mp4_full_box_open(b, "tkhd", 0, 3);  /* enabled, in the movie */
    mp4_u32(b, 0);
    mp4_u32(b, 0);
    mp4_u32(b, 1);                      /* track 1 */
    mp4_u32(b, 0);
    mp4_u32(b, 0);                      /* duration */
    zeros(b, 8);
    mp4_u16(b, 0);
    mp4_u16(b, 0);                      /* layer, group */
    mp4_u16(b, 0);
    mp4_u16(b, 0);                      /* volume */
    matrix(b);
    mp4_u32(b, t->width << 16);
    mp4_u32(b, t->height << 16);
    mp4_box_close(b, tkhd);

    size_t mdia = mp4_box_open(b, "mdia");
    size_t mdhd = mp4_full_box_open(b, "mdhd", 0, 0);
    mp4_u32(b, 0);
    mp4_u32(b, 0);
    mp4_u32(b, MP4_TIMESCALE);
    mp4_u32(b, 0);
    mp4_u16(b, 0x55C4);                 /* "und" */
    mp4_u16(b, 0);
    mp4_box_close(b, mdhd);
    size_t hdlr = mp4_full_box_open(b, "hdlr", 0, 0);
    mp4_u32(b, 0);
    mp4_put(b, "vide", 4);
    zeros(b, 12);
    mp4_put(b, "vigil", 6);
    mp4_box_close(b, hdlr);

    size_t minf = mp4_box_open(b, "minf");
    size_t vmhd = mp4_full_box_open(b, "vmhd", 0, 1);
    zeros(b, 8);
    mp4_box_close(b, vmhd);
    size_t dinf = mp4_box_open(b, "dinf");
    size_t dref = mp4_full_box_open(b, "dref", 0, 0);
    mp4_u32(b, 1);
    size_t url = mp4_full_box_open(b, "url ", 0, 1);  /* in this file */
    mp4_box_close(b, url);
    mp4_box_close(b, dref);
    mp4_box_close(b, dinf);

    size_t stbl = mp4_box_open(b, "stbl");
    size_t stsd = mp4_full_box_open(b, "stsd", 0, 0);
    mp4_u32(b, 1);
    size_t entry = mp4_box_open(b, t->codec == VG_CODEC_H264 ? "avc1" : "hvc1");
    zeros(b, 6);
    mp4_u16(b, 1);                      /* data reference */
    zeros(b, 16);
    mp4_u16(b, (uint16_t)t->width);
    mp4_u16(b, (uint16_t)t->height);
    mp4_u32(b, 0x00480000);
    mp4_u32(b, 0x00480000);             /* 72 dpi */
    mp4_u32(b, 0);
    mp4_u16(b, 1);                      /* frames per sample */
    zeros(b, 32);                       /* compressor name */
    mp4_u16(b, 0x18);
    mp4_u16(b, 0xFFFF);
    if ((t->codec == VG_CODEC_H264 ? avcc(b, t) : hvcc(b, t)) < 0) {
        b->len = start;
        return -1;
    }
    mp4_box_close(b, entry);
    mp4_box_close(b, stsd);
    static const char *const empty[] = { "stts", "stsc", "stco" };
    for (int i = 0; i < 3; ++i) {
        size_t e = mp4_full_box_open(b, empty[i], 0, 0);
        mp4_u32(b, 0);
        mp4_box_close(b, e);
    }
    size_t stsz = mp4_full_box_open(b, "stsz", 0, 0);
    mp4_u32(b, 0);
    mp4_u32(b, 0);
    mp4_box_close(b, stsz);
    mp4_box_close(b, stbl);
    mp4_box_close(b, minf);
    mp4_box_close(b, mdia);
    mp4_box_close(b, trak);

    size_t mvex = mp4_box_open(b, "mvex");
    size_t trex = mp4_full_box_open(b, "trex", 0, 0);
    mp4_u32(b, 1);
    mp4_u32(b, 1);
    mp4_u32(b, 0);
    mp4_u32(b, 0);
    mp4_u32(b, 0);
    mp4_box_close(b, trex);
    mp4_box_close(b, mvex);
    mp4_box_close(b, moov);
    return b->err ? -1 : 0;
}

/* ---- fragments ---------------------------------------------------------------------- */

#define MOOF_FIXED (8 + 16 + 8 + 16 + 20 + 20)    /* moof, mfhd, traf, tfhd, tfdt, trun up to its samples */

size_t mp4_moof_size(uint32_t n, int with_cts) { return MOOF_FIXED + (size_t)n * (with_cts ? 16 : 12); }

static uint8_t *w32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
    return p + 4;
}

static uint8_t *box(uint8_t *p, uint32_t size, const char *type)
{
    p = w32(p, size);
    memcpy(p, type, 4);
    return p + 4;
}

void mp4_moof_build(uint8_t *out, uint32_t seq, uint64_t tfdt, const mp4_sample_t *s, uint32_t n, int with_cts)
{
    size_t size = mp4_moof_size(n, with_cts);
    uint32_t trun = (uint32_t)(20 + (size_t)n * (with_cts ? 16 : 12));
    uint8_t *p = box(out, (uint32_t)size, "moof");
    p = box(p, 16, "mfhd");
    p = w32(p, 0);
    p = w32(p, seq);
    p = box(p, (uint32_t)(size - 8 - 16), "traf");
    p = box(p, 16, "tfhd");
    p = w32(p, 0x020000);               /* default-base-is-moof */
    p = w32(p, 1);
    p = box(p, 20, "tfdt");
    p = w32(p, 1u << 24);
    p = w32(p, (uint32_t)(tfdt >> 32));
    p = w32(p, (uint32_t)tfdt);
    p = box(p, trun, "trun");
    /* data offset, then each sample's duration, size, flags (and offset) */
    p = w32(p, (with_cts ? 1u << 24 | 0x800 : 0) | 0x001 | 0x100 | 0x200 | 0x400);
    p = w32(p, n);
    p = w32(p, (uint32_t)(size + 8));
    for (uint32_t i = 0; i < n; ++i) {
        p = w32(p, s[i].dur);
        p = w32(p, s[i].size);
        p = w32(p, s[i].flags);
        if (with_cts) p = w32(p, (uint32_t)s[i].cts);
    }
}
