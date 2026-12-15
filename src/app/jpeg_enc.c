/* SPDX-License-Identifier: GPL-3.0-or-later */
/* jpeg_enc.c — baseline JPEG (ITU T.81), 4:2:0, the standard tables of its
 * annex K, an integer forward DCT (Loeffler, Ligtenberg and Moschytz's,
 * with 13-bit constants, as IJG's jfdctint.c "islow" computes it): one MCU
 * of 16x16 pixels at a time straight from the planes, so nothing is
 * converted or copied first. See jpeg_enc.h.
 *
 * This software is based in part on the work of the Independent JPEG
 * Group: the transform follows its jfdctint.c (Copyright (C) 1991-1996,
 * Thomas G. Lane), the FIX_* constants, DESCALE and the odd part
 * included, adapted here (one loop for the rows and the columns).
 *
 * Integer, not floating point: hi3520dv200 and the Xiongmai boards build
 * soft-float, where the float DCT was some 700 libgcc calls a block (a
 * 1280x720 picture took seconds); elsewhere the integer one is faster as
 * well. Its coefficients are the float one's to within one quantizer step
 * on a few of them (tests/test_kvm.c checks the pictures' PSNR). */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "jpeg_enc.h"
#include "jpeg_std.h"

static const unsigned char k_zigzag[64] = {
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
    41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
    30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

/* Annex K.1, natural order. */
static const unsigned char k_qluma[64] = {
    16, 11, 10, 16, 24,  40,  51,  61,  12, 12, 14, 19, 26,  58,  60,  55,
    14, 13, 16, 24, 40,  57,  69,  56,  14, 17, 22, 29, 51,  87,  80,  62,
    18, 22, 37, 56, 68,  109, 103, 77,  24, 35, 55, 64, 81,  104, 113, 92,
    49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99,
};
static const unsigned char k_qchroma[64] = {
    17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99,
    99, 99, 47, 66, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
};

typedef struct {
    uint16_t code[256];
    uint8_t  len[256];
} huff_t;

/* Annex C: the codes of a table given by its lengths. */
static void huff_build(huff_t *h, const unsigned char bits[16], const unsigned char *vals)
{
    memset(h, 0, sizeof *h);
    unsigned code = 0, k = 0;
    for (int l = 1; l <= 16; ++l) {
        for (int i = 0; i < bits[l - 1]; ++i, ++k) {
            h->code[vals[k]] = (uint16_t)code++;
            h->len[vals[k]] = (uint8_t)l;
        }
        code <<= 1;
    }
}

typedef struct {
    huff_t   dc[2], ac[2];
    uint32_t half[2][64];           /* the DCT's divisor (quantizer x 8) / 2, natural order */
    uint32_t recip[2][64];          /* ceil(2^32 / that divisor): exact for these ranges */
    unsigned char q[2][64];         /* zigzag order, as DQT has them */
} tables_t;

static void tables_make(tables_t *t, int quality)
{
    if (quality < 1) quality = 1;
    if (quality > 100) quality = 100;
    int scale = quality < 50 ? 5000 / quality : 200 - quality * 2;
    for (int c = 0; c < 2; ++c) {
        const unsigned char *base = c ? k_qchroma : k_qluma;
        for (int i = 0; i < 64; ++i) {
            int v = (base[i] * scale + 50) / 100;
            v = v < 1 ? 1 : v > 255 ? 255 : v;
            uint32_t div = (uint32_t)v * 8;
            t->half[c][i] = div / 2;
            t->recip[c][i] = (uint32_t)(((1ull << 32) + div - 1) / div);
        }
        for (int k = 0; k < 64; ++k) {
            int v = (base[k_zigzag[k]] * scale + 50) / 100;
            t->q[c][k] = (unsigned char)(v < 1 ? 1 : v > 255 ? 255 : v);
        }
    }
    huff_build(&t->dc[0], k_dc_luma_bits, k_dc_vals);
    huff_build(&t->dc[1], k_dc_chroma_bits, k_dc_vals);
    huff_build(&t->ac[0], k_ac_luma_bits, k_ac_luma_vals);
    huff_build(&t->ac[1], k_ac_chroma_bits, k_ac_chroma_vals);
}

int jpeg_buf_reserve(jpeg_buf_t *b, size_t n)
{
    if (b->cap - b->len >= n) return 0;
    size_t cap = b->cap ? b->cap : 16384;
    while (cap - b->len < n) cap *= 2;
    unsigned char *p = realloc(b->p, cap);
    if (!p) return -1;
    b->p = p;
    b->cap = cap;
    return 0;
}

/* ---- bits ---------------------------------------------------------------------------- */

typedef struct {
    jpeg_buf_t *b;
    uint32_t    acc;                /* bits waiting, at the top */
    int         n;
    int         oom;
} bits_t;

static void put_bits(bits_t *w, uint32_t code, int len)
{
    w->acc |= code << (32 - w->n - len);
    w->n += len;
    while (w->n >= 8) {
        unsigned char c = (unsigned char)(w->acc >> 24);
        /* reserved per MCU: never short here */
        w->b->p[w->b->len++] = c;
        if (c == 0xff) w->b->p[w->b->len++] = 0;        /* byte stuffing */
        w->acc <<= 8;
        w->n -= 8;
    }
}

static void put_coef(bits_t *w, const huff_t *h, int sym_run, int v)
{
    int a = v < 0 ? -v : v, nb = 0;
    while (a) {
        ++nb;
        a >>= 1;
    }
    int sym = (sym_run << 4) | nb;
    put_bits(w, h->code[sym], h->len[sym]);
    if (nb) put_bits(w, (uint32_t)(v < 0 ? v - 1 : v) & ((1u << nb) - 1), nb);
}

/* ---- one block ----------------------------------------------------------------------- */

#define CB 13                       /* the constants' fraction bits */
#define P1 2                        /* bits kept after the rows */
#define FIX_0_298631336 2446
#define FIX_0_390180644 3196
#define FIX_0_541196100 4433
#define FIX_0_765366865 6270
#define FIX_0_899976223 7373
#define FIX_1_175875602 9633
#define FIX_1_501321110 12299
#define FIX_1_847759065 15137
#define FIX_1_961570560 16069
#define FIX_2_053119869 16819
#define FIX_2_562915447 20995
#define FIX_3_072711026 25172
#define DESCALE(x, n) (((x) + (1 << ((n) - 1))) >> (n))

/* The 8x8 DCT of the level-shifted samples in d, in place, 8 times the
 * true coefficients: rows keep P1 more bits, the columns remove them. */
static void fdct(int32_t *d)
{
    for (int pass = 0; pass < 2; ++pass) {
        int s = pass ? 8 : 1, sh = pass ? CB + P1 : CB - P1;
        for (int i = 0; i < 8; ++i) {
            int32_t *p = pass ? d + i : d + i * 8;
            int32_t t0 = p[0] + p[7 * s], t7 = p[0] - p[7 * s];
            int32_t t1 = p[s] + p[6 * s], t6 = p[s] - p[6 * s];
            int32_t t2 = p[2 * s] + p[5 * s], t5 = p[2 * s] - p[5 * s];
            int32_t t3 = p[3 * s] + p[4 * s], t4 = p[3 * s] - p[4 * s];
            int32_t t10 = t0 + t3, t13 = t0 - t3, t11 = t1 + t2, t12 = t1 - t2;
            if (pass) {
                p[0] = DESCALE(t10 + t11, P1);
                p[4 * s] = DESCALE(t10 - t11, P1);
            } else {
                p[0] = (t10 + t11) * (1 << P1);
                p[4 * s] = (t10 - t11) * (1 << P1);
            }
            int32_t z1 = (t12 + t13) * FIX_0_541196100;
            p[2 * s] = DESCALE(z1 + t13 * FIX_0_765366865, sh);
            p[6 * s] = DESCALE(z1 - t12 * FIX_1_847759065, sh);
            /* the odd part: Figure 8 of the paper, as jfdctint.c */
            int32_t z2, z3, z4, z5;
            z1 = t4 + t7;
            z2 = t5 + t6;
            z3 = t4 + t6;
            z4 = t5 + t7;
            z5 = (z3 + z4) * FIX_1_175875602;
            t4 *= FIX_0_298631336;
            t5 *= FIX_2_053119869;
            t6 *= FIX_3_072711026;
            t7 *= FIX_1_501321110;
            z1 *= -FIX_0_899976223;
            z2 *= -FIX_2_562915447;
            z3 = z3 * -FIX_1_961570560 + z5;
            z4 = z4 * -FIX_0_390180644 + z5;
            p[7 * s] = DESCALE(t4 + z1 + z3, sh);
            p[5 * s] = DESCALE(t5 + z2 + z4, sh);
            p[3 * s] = DESCALE(t6 + z2 + z3, sh);
            p[s] = DESCALE(t7 + z1 + z4, sh);
        }
    }
}

/* Quantized, rounded half away from zero, in zigzag order: a multiply by
 * the divisor's reciprocal (Cortex-A9 has no integer divide). */
static void fdct_quant(int32_t *d, const uint32_t *half, const uint32_t *recip, int *out)
{
    /* A block of one colour (most of a UI's): only its DC, 64 times the
     * level, exactly what the DCT would give. */
    int32_t diff = 0;
    for (int i = 1; i < 64; ++i) diff |= d[i] ^ d[0];
    if (!diff) {
        memset(d + 1, 0, 63 * sizeof *d);
        d[0] *= 64;
    } else {
        fdct(d);
    }
    for (int k = 0; k < 64; ++k) {
        int n = k_zigzag[k];
        int32_t v = d[n];
        uint32_t a = (uint32_t)(v < 0 ? -v : v) + half[n];
        int q = (int)(((uint64_t)a * recip[n]) >> 32);
        out[k] = v < 0 ? -q : q;
    }
}

static void block(bits_t *w, const tables_t *t, int c, int32_t *d, int *dc_prev)
{
    int q[64];
    fdct_quant(d, t->half[c], t->recip[c], q);
    int diff = q[0] - *dc_prev;
    *dc_prev = q[0];
    put_coef(w, &t->dc[c], 0, diff);
    int run = 0;
    for (int k = 1; k < 64; ++k) {
        if (!q[k]) {
            ++run;
            continue;
        }
        while (run > 15) {
            put_bits(w, t->ac[c].code[0xf0], t->ac[c].len[0xf0]);     /* ZRL */
            run -= 16;
        }
        put_coef(w, &t->ac[c], run, q[k]);
        run = 0;
    }
    if (run) put_bits(w, t->ac[c].code[0], t->ac[c].len[0]);           /* EOB */
}

/* An 8x8 block of a plane at (x, y), clamped to [x0, x1) x [y0, y1):
 * the edge pixels repeat past the region. */
static void fetch(const unsigned char *pl, unsigned stride, unsigned x, unsigned y, unsigned x0, unsigned x1,
                  unsigned y0, unsigned y1, int32_t *d)
{
    unsigned cx[8];
    for (int i = 0; i < 8; ++i) cx[i] = x + i < x1 ? x + i : x1 - 1;
    (void)x0;
    (void)y0;
    for (int r = 0; r < 8; ++r) {
        const unsigned char *row = pl + (size_t)(y + r < y1 ? y + r : y1 - 1) * stride;
        if (x + 8 <= x1) {
            for (int i = 0; i < 8; ++i) d[r * 8 + i] = (int32_t)row[x + i] - 128;
        } else {
            for (int i = 0; i < 8; ++i) d[r * 8 + i] = (int32_t)row[cx[i]] - 128;
        }
    }
}

void jpeg_block_coefs(const unsigned char *px, unsigned stride, int quality, int chroma, int out[64])
{
    tables_t t;
    tables_make(&t, quality);
    int32_t d[64];
    for (int r = 0; r < 8; ++r)
        for (int i = 0; i < 8; ++i) d[r * 8 + i] = (int32_t)px[(size_t)r * stride + (unsigned)i] - 128;
    int c = chroma ? 1 : 0;
    fdct_quant(d, t.half[c], t.recip[c], out);
}

/* ---- the file ------------------------------------------------------------------------ */

static void put_bytes(jpeg_buf_t *b, const void *p, size_t n)
{
    memcpy(b->p + b->len, p, n);
    b->len += n;
}

static void put16(jpeg_buf_t *b, unsigned v)
{
    b->p[b->len++] = (unsigned char)(v >> 8);
    b->p[b->len++] = (unsigned char)v;
}

static void put_dht(jpeg_buf_t *b, int cls_id, const unsigned char bits[16], const unsigned char *vals)
{
    int n = 0;
    for (int i = 0; i < 16; ++i) n += bits[i];
    put16(b, 0xffc4);
    put16(b, (unsigned)(2 + 1 + 16 + n));
    b->p[b->len++] = (unsigned char)cls_id;
    put_bytes(b, bits, 16);
    put_bytes(b, vals, (size_t)n);
}

long jpeg_encode(const jpeg_planes_t *pic, unsigned rx, unsigned ry, unsigned rw, unsigned rh, int quality,
                 jpeg_buf_t *out)
{
    if (!rw || !rh || rx + rw > pic->w || ry + rh > pic->h) return -1;
    tables_t t;
    tables_make(&t, quality);
    size_t start = out->len;
    if (jpeg_buf_reserve(out, 1024) < 0) return -1;
    jpeg_buf_t *b = out;
    static const unsigned char soi_app0[] = { 0xff, 0xd8, 0xff, 0xe0, 0, 16, 'J', 'F', 'I', 'F', 0, 1, 1, 0,
                                              0, 1, 0, 1, 0, 0 };
    put_bytes(b, soi_app0, sizeof soi_app0);
    for (int c = 0; c < 2; ++c) {
        put16(b, 0xffdb);
        put16(b, 67);
        b->p[b->len++] = (unsigned char)c;
        put_bytes(b, t.q[c], 64);
    }
    static const unsigned char comps[] = { 1, 0x22, 0, 2, 0x11, 1, 3, 0x11, 1 };
    put16(b, 0xffc0);
    put16(b, 17);
    b->p[b->len++] = 8;
    put16(b, rh);
    put16(b, rw);
    b->p[b->len++] = 3;
    put_bytes(b, comps, sizeof comps);
    put_dht(b, 0x00, k_dc_luma_bits, k_dc_vals);
    put_dht(b, 0x10, k_ac_luma_bits, k_ac_luma_vals);
    put_dht(b, 0x01, k_dc_chroma_bits, k_dc_vals);
    put_dht(b, 0x11, k_ac_chroma_bits, k_ac_chroma_vals);
    static const unsigned char sos[] = { 0xff, 0xda, 0, 12, 3, 1, 0x00, 2, 0x11, 3, 0x11, 0, 63, 0 };
    put_bytes(b, sos, sizeof sos);

    bits_t w = { .b = b };
    int dc[3] = { 0, 0, 0 };
    int32_t d[64];
    unsigned x1 = rx + rw, y1 = ry + rh, cx0 = rx / 2, cy0 = ry / 2, cx1 = (rx + rw + 1) / 2, cy1 = (ry + rh + 1) / 2;
    for (unsigned my = 0; my < rh; my += 16) {
        for (unsigned mx = 0; mx < rw; mx += 16) {
            /* six blocks of at most 64 coefficients of 16 + 11 bits, stuffed */
            if (jpeg_buf_reserve(b, 6 * 64 * 4 * 2 + 16) < 0) {
                out->len = start;
                return -1;
            }
            for (int k = 0; k < 4; ++k) {
                /* past the region's edge, fetch repeats its last pixels */
                unsigned bx = rx + mx + (k & 1) * 8, by = ry + my + (k >> 1) * 8;
                fetch(pic->y, pic->ys, bx, by, rx, x1, ry, y1, d);
                block(&w, &t, 0, d, &dc[0]);
            }
            fetch(pic->u, pic->cs, (rx + mx) / 2, (ry + my) / 2, cx0, cx1, cy0, cy1, d);
            block(&w, &t, 1, d, &dc[1]);
            fetch(pic->v, pic->cs, (rx + mx) / 2, (ry + my) / 2, cx0, cx1, cy0, cy1, d);
            block(&w, &t, 1, d, &dc[2]);
        }
    }
    if (jpeg_buf_reserve(b, 8) < 0) {
        out->len = start;
        return -1;
    }
    if (w.n) put_bits(&w, (1u << (8 - w.n)) - 1, 8 - w.n);     /* fill the last byte with ones */
    put16(b, 0xffd9);
    return (long)(b->len - start);
}
