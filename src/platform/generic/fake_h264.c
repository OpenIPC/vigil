/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fake_h264.c — the smallest H.264 encoder there is, for the generic
 * platform's made-up zero-channel stream (hal_generic.c): every picture an
 * IDR of uncompressed macroblocks (I_PCM, baseline profile), which any
 * decoder takes. Large (a byte and a half a pixel), so only for tests. */
#include <stdlib.h>
#include <string.h>

#include "fake_h264.h"

typedef struct {
    uint8_t *p;
    size_t   len, cap;
    uint32_t acc;                   /* bits not yet written, MSB first */
    int      nacc;
    int      failed;                /* a byte could not be written: the picture is not whole */
} bits_t;

static int put_byte(bits_t *b, uint8_t v)
{
    if (b->len + 1 > b->cap) {
        size_t c = b->cap ? b->cap * 2 : 4096;
        uint8_t *n = realloc(b->p, c);
        if (!n) {
            b->failed = 1;
            return -1;
        }
        b->p = n;
        b->cap = c;
    }
    b->p[b->len++] = v;
    return 0;
}

static void put_bits(bits_t *b, uint32_t v, int n)
{
    while (n-- > 0) {
        b->acc = b->acc << 1 | ((v >> n) & 1);
        if (++b->nacc == 8) {
            put_byte(b, (uint8_t)b->acc);
            b->acc = 0;
            b->nacc = 0;
        }
    }
}

static void put_ue(bits_t *b, uint32_t v)
{
    uint32_t x = v + 1;
    int n = 0;
    while ((x >> n) > 1) ++n;
    put_bits(b, 0, n);
    put_bits(b, x, n + 1);
}

static void put_se(bits_t *b, int v) { put_ue(b, v <= 0 ? (uint32_t)(-2 * v) : (uint32_t)(2 * v - 1)); }

static void align_zero(bits_t *b)
{
    if (b->nacc) put_bits(b, 0, 8 - b->nacc);
}

static void trailing(bits_t *b)
{
    put_bits(b, 1, 1);
    align_zero(b);
}

/* rbsp as a NAL unit with a start code, emulation prevention added. */
static int nal_out(bits_t *out, int ref_idc, int type, const bits_t *rbsp)
{
    static const uint8_t sc[4] = { 0, 0, 0, 1 };
    for (int i = 0; i < 4; ++i) put_byte(out, sc[i]);
    put_byte(out, (uint8_t)(ref_idc << 5 | type));
    int zeros = 0;
    for (size_t i = 0; i < rbsp->len; ++i) {
        uint8_t c = rbsp->p[i];
        if (zeros >= 2 && c <= 3) {
            put_byte(out, 3);
            zeros = 0;
        }
        if (put_byte(out, c) < 0) return -1;
        zeros = c ? 0 : zeros + 1;
    }
    return 0;
}

static uint8_t pcm(uint8_t v) { return v ? v : 1; }

int fake_h264_frame(const fake_pic_t *pic, unsigned idr_id, uint8_t **out, size_t *len)
{
    unsigned mbw = (pic->w + 15) / 16, mbh = (pic->h + 15) / 16;
    bits_t o = { 0 }, r = { 0 };

    /* SPS: baseline, level 4, POC type 2, no references. */
    put_bits(&r, 66, 8);
    put_bits(&r, 0xc0, 8);          /* constraint_set0/1 */
    put_bits(&r, 40, 8);
    put_ue(&r, 0);                  /* sps id */
    put_ue(&r, 0);                  /* log2_max_frame_num - 4 */
    put_ue(&r, 2);                  /* pic_order_cnt_type */
    put_ue(&r, 0);                  /* max_num_ref_frames */
    put_bits(&r, 0, 1);
    put_ue(&r, mbw - 1);
    put_ue(&r, mbh - 1);
    put_bits(&r, 1, 1);             /* frame_mbs_only */
    put_bits(&r, 1, 1);             /* direct_8x8_inference */
    unsigned cr = (mbw * 16 - pic->w) / 2, cb = (mbh * 16 - pic->h) / 2;
    put_bits(&r, cr || cb, 1);
    if (cr || cb) {
        put_ue(&r, 0);
        put_ue(&r, cr);
        put_ue(&r, 0);
        put_ue(&r, cb);
    }
    put_bits(&r, 0, 1);             /* no VUI */
    trailing(&r);
    nal_out(&o, 3, 7, &r);

    r.len = 0;
    put_ue(&r, 0);                  /* pps id */
    put_ue(&r, 0);                  /* sps id */
    put_bits(&r, 0, 1);             /* CAVLC */
    put_bits(&r, 0, 1);
    put_ue(&r, 0);                  /* slice groups - 1 */
    put_ue(&r, 0);
    put_ue(&r, 0);
    put_bits(&r, 0, 1);
    put_bits(&r, 0, 2);
    put_se(&r, 0);
    put_se(&r, 0);
    put_se(&r, 0);
    put_bits(&r, 1, 1);             /* deblocking_filter_control_present */
    put_bits(&r, 0, 1);
    put_bits(&r, 0, 1);
    trailing(&r);
    nal_out(&o, 3, 8, &r);

    r.len = 0;
    put_ue(&r, 0);                  /* first_mb_in_slice */
    put_ue(&r, 7);                  /* I, every slice */
    put_ue(&r, 0);
    put_bits(&r, 0, 4);             /* frame_num */
    put_ue(&r, idr_id & 0xffff);
    put_bits(&r, 0, 1);             /* no_output_of_prior_pics */
    put_bits(&r, 0, 1);             /* long_term_reference */
    put_se(&r, 0);                  /* slice_qp_delta */
    put_ue(&r, 1);                  /* deblocking off */
    for (unsigned my = 0; my < mbh; ++my)
        for (unsigned mx = 0; mx < mbw; ++mx) {
            put_ue(&r, 25);         /* I_PCM */
            align_zero(&r);
            for (unsigned y = 0; y < 16; ++y)
                for (unsigned x = 0; x < 16; ++x) {
                    unsigned py = my * 16 + y, px = mx * 16 + x;
                    if (py >= pic->h) py = pic->h - 1;
                    if (px >= pic->w) px = pic->w - 1;
                    put_byte(&r, pcm(pic->y[(size_t)py * pic->ys + px]));
                }
            for (int c = 0; c < 2; ++c) {
                const uint8_t *pl = c ? pic->v : pic->u;
                for (unsigned y = 0; y < 8; ++y)
                    for (unsigned x = 0; x < 8; ++x) {
                        unsigned py = my * 8 + y, px = mx * 8 + x;
                        if (py >= pic->h / 2) py = pic->h / 2 - 1;
                        if (px >= pic->w / 2) px = pic->w / 2 - 1;
                        put_byte(&r, pcm(pl[(size_t)py * pic->cs + px]));
                    }
            }
        }
    trailing(&r);
    nal_out(&o, 3, 5, &r);
    int failed = r.failed || o.failed;
    free(r.p);
    if (failed || !o.p) {
        free(o.p);
        return -1;
    }
    *out = o.p;
    *len = o.len;
    return 0;
}
