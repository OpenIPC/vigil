/* SPDX-License-Identifier: GPL-3.0-or-later */
/* kvm_enc.c — changed parts of the screen as JPEGs, one message (kvm_enc.h). */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

#include "kvm_enc.h"

#define MCU      16
#define BAND     4                  /* block rows per band */
#define GAP      2                  /* clean blocks a part bridges rather than split */
#define FULL_PCT 50                 /* past this many changed, the whole picture */
/* ... with the platform's JPEG encoder: a camera's tile of a quad view
 * moving is a quarter of the screen, which in software goes as bands of
 * parts; the hardware takes the whole picture for less CPU than those
 * bands cost, at more bytes on the wire. */
#define FULL_PCT_HW 20
#define PARTS_MAX 256

int kvm_enc_init(kvm_enc_t *e, unsigned w, unsigned h)
{
    memset(e, 0, sizeof *e);
    if (!w || !h || (w | h) & 1) return -1;
    e->w = w;
    e->h = h;
    size_t blocks = (size_t)((w + MCU - 1) / MCU) * ((h + MCU - 1) / MCU);
    e->sent = malloc(blocks * sizeof *e->sent);
    e->now = malloc(blocks * sizeof *e->now);
    e->dirty = malloc(blocks);
    if (!e->sent || !e->now || !e->dirty) {
        kvm_enc_free(e);
        return -1;
    }
    uint64_t s = 0x76696769;        /* splitmix64: any fixed keys do */
    for (int i = 0; i < KVM_SUM_KEYS; ++i) {
        uint64_t z = s += 0x9e3779b97f4a7c15ull;
        z = (z ^ z >> 30) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ z >> 27) * 0x94d049bb133111ebull;
        e->key[i] = (uint32_t)(z >> 32);
    }
    return 0;
}

void kvm_enc_free(kvm_enc_t *e)
{
    free(e->sent);
    free(e->now);
    free(e->dirty);
    memset(e, 0, sizeof *e);
}

typedef struct {
    unsigned x, y, w, h;
} part_t;

static unsigned umin(unsigned a, unsigned b) { return a < b ? a : b; }

/* Rows of a block into its sums: two words from p, two from q (a row of
 * luma, or one of each chroma), keyed and multiplied across. The same
 * sums with NEON as without. */
#ifdef __ARM_NEON
typedef uint64x2_t sums_t;
static inline sums_t sums_zero(void) { return vdupq_n_u64(0); }
static inline void sum_row(sums_t *a, sums_t *b, const unsigned char *p, const unsigned char *q, const uint32_t *k)
{
    uint32x2_t m = vreinterpret_u32_u8(vld1_u8(p)), n = vreinterpret_u32_u8(vld1_u8(q));
    *a = vmlal_u32(*a, vadd_u32(m, vld1_u32(k)), vadd_u32(n, vld1_u32(k + 2)));
    *b = vmlal_u32(*b, vadd_u32(m, vld1_u32(k + 4)), vadd_u32(n, vld1_u32(k + 6)));
}
static inline uint64_t sums_end(sums_t s) { return vgetq_lane_u64(s, 0) + vgetq_lane_u64(s, 1); }
#else
typedef uint64_t sums_t;
static inline sums_t sums_zero(void) { return 0; }
static inline void sum_row(sums_t *a, sums_t *b, const unsigned char *p, const unsigned char *q, const uint32_t *k)
{
    uint32_t m[2], n[2];
    memcpy(m, p, 8);
    memcpy(n, q, 8);
    for (int i = 0; i < 2; ++i) {
        *a += (uint64_t)(m[i] + k[i]) * (n[i] + k[i + 2]);
        *b += (uint64_t)(m[i] + k[i + 4]) * (n[i] + k[i + 6]);
    }
}
static inline uint64_t sums_end(sums_t s) { return s; }
#endif

/* A block's sums: NH (UMAC's hash: keyed words multiplied in pairs), two
 * of them, so two blocks that differ have the same ones about once in
 * 2^64; a multiply for each 4 bytes, and half the memory read that
 * comparing with a kept picture takes. A block the picture's edge cuts
 * is summed as if zeros went on. */
static kvm_sum_t block_sum(const kvm_enc_t *e, const jpeg_planes_t *p, unsigned bx, unsigned by)
{
    unsigned x0 = bx * MCU, y0 = by * MCU, w = umin(MCU, e->w - x0), h = umin(MCU, e->h - y0);
    const unsigned char *y = p->y + (size_t)y0 * p->ys + x0;
    const unsigned char *u = p->u + (size_t)(y0 / 2) * p->cs + x0 / 2, *v = p->v + (size_t)(y0 / 2) * p->cs + x0 / 2;
    unsigned ys = p->ys, cs = p->cs;
    unsigned char cut[MCU * MCU * 3 / 2];
    if (w < MCU || h < MCU) {
        unsigned char *cu = cut + MCU * MCU, *cv = cu + MCU * MCU / 4;
        memset(cut, 0, sizeof cut);
        for (unsigned r = 0; r < h; ++r) memcpy(cut + r * MCU, y + (size_t)r * ys, w);
        for (unsigned r = 0; r < h / 2; ++r) {
            memcpy(cu + r * MCU / 2, u + (size_t)r * cs, w / 2);
            memcpy(cv + r * MCU / 2, v + (size_t)r * cs, w / 2);
        }
        y = cut, u = cu, v = cv;
        ys = MCU, cs = MCU / 2;
    }
    sums_t a = sums_zero(), b = a;
    const uint32_t *k = e->key;
    for (unsigned r = 0; r < MCU; ++r, k += 4) sum_row(&a, &b, y + (size_t)r * ys, y + (size_t)r * ys + 8, k);
    for (unsigned r = 0; r < MCU / 2; ++r, k += 4) sum_row(&a, &b, u + (size_t)r * cs, v + (size_t)r * cs, k);
    return (kvm_sum_t){ sums_end(a), sums_end(b) };
}

/* A part sent: its blocks' sums are now the browser's. */
static void part_sent(kvm_enc_t *e, unsigned bw, const part_t *r)
{
    for (unsigned y = r->y / MCU; y * MCU < r->y + r->h; ++y)
        for (unsigned x = r->x / MCU; x * MCU < r->x + r->w; ++x) e->sent[y * bw + x] = e->now[y * bw + x];
}

static void put16(unsigned char *p, unsigned v)
{
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
}

static void put32(unsigned char *p, uint32_t v)
{
    put16(p, v & 0xffff);
    put16(p + 2, v >> 16);
}

/* The changed blocks as parts: per band, runs of columns with a change
 * (bridging short gaps), each as tall as its changed rows. */
static int gather(const kvm_enc_t *e, unsigned bw, unsigned bh, part_t *parts)
{
    int n = 0;
    for (unsigned b0 = 0; b0 < bh; b0 += BAND) {
        unsigned rows = umin(BAND, bh - b0);
        int s = -1, last = -1;
        for (unsigned bx = 0; bx <= bw; ++bx) {
            int col = 0;
            for (unsigned r = 0; bx < bw && r < rows; ++r) col |= e->dirty[(b0 + r) * bw + bx];
            if (col && s >= 0 && (int)bx - last - 1 <= GAP) {
                last = (int)bx;
                continue;
            }
            if (s >= 0 && (col || bx == bw || (int)bx - last - 1 > GAP)) {
                /* close the run s..last */
                unsigned rmin = rows, rmax = 0;
                for (unsigned r = 0; r < rows; ++r)
                    for (int x = s; x <= last; ++x)
                        if (e->dirty[(b0 + r) * bw + (unsigned)x]) {
                            if (r < rmin) rmin = r;
                            if (r > rmax) rmax = r;
                        }
                unsigned px = (unsigned)s * MCU, py = (b0 + rmin) * MCU;
                if (n < PARTS_MAX)
                    parts[n++] = (part_t){ px, py, umin((unsigned)(last + 1) * MCU, e->w) - px,
                                           umin((b0 + rmax + 1) * MCU, e->h) - py };
                s = -1;
            }
            if (col) {
                s = last = (int)bx;
            }
        }
    }
    return n;
}

int kvm_enc_frame(kvm_enc_t *e, const jpeg_planes_t *pic, int quality, unsigned char **msg, size_t *len)
{
    *msg = NULL;
    *len = 0;
    unsigned bw = (e->w + MCU - 1) / MCU, bh = (e->h + MCU - 1) / MCU, changed = 0;
    for (unsigned by = 0; by < bh; ++by)
        for (unsigned bx = 0; bx < bw; ++bx) {
            size_t i = (size_t)by * bw + bx;
            kvm_sum_t n = e->now[i] = block_sum(e, pic, bx, by), o = e->have ? e->sent[i] : n;
            unsigned char d = !e->have || n.a != o.a || n.b != o.b;
            e->dirty[i] = d;
            changed += d;
        }
    if (!changed) return 0;

    static __thread part_t parts[PARTS_MAX];
    int n, full = !e->have || changed * 100 > bw * bh * (e->hw ? FULL_PCT_HW : FULL_PCT);
    if (full) {
        parts[0] = (part_t){ 0, 0, e->w, e->h };
        n = 1;
    } else {
        n = gather(e, bw, bh, parts);
    }

    jpeg_buf_t b = { 0 };
    if (jpeg_buf_reserve(&b, KVM_MSG_HEADER + (size_t)n * KVM_PART_HEADER) < 0) return -1;
    b.len = KVM_MSG_HEADER;
    for (int i = 0; i < n; ++i) {
        size_t at = b.len;
        if (jpeg_buf_reserve(&b, KVM_PART_HEADER) < 0) goto oom;
        b.len += KVM_PART_HEADER;
        long jl = -1;
        unsigned char *hj = NULL;
        size_t hl = 0;
        if (full && e->hw && e->hw(pic, quality, &hj, &hl) == 0) {
            if (jpeg_buf_reserve(&b, hl) < 0) {
                free(hj);
                goto oom;
            }
            memcpy(b.p + b.len, hj, hl);
            b.len += hl;
            free(hj);
            jl = (long)hl;
            ++e->n_hw;
        } else {
            jl = jpeg_encode(pic, parts[i].x, parts[i].y, parts[i].w, parts[i].h, quality, &b);
            if (jl < 0) goto oom;
            ++e->n_sw;
        }
        put16(b.p + at, parts[i].x);
        put16(b.p + at + 2, parts[i].y);
        put16(b.p + at + 4, parts[i].w);
        put16(b.p + at + 6, parts[i].h);
        put32(b.p + at + 8, (uint32_t)jl);
    }
    for (int i = 0; i < n; ++i) part_sent(e, bw, &parts[i]);
    e->have = 1;
    b.p[0] = 'F';
    b.p[1] = (unsigned char)full;
    put16(b.p + 2, e->w);
    put16(b.p + 4, e->h);
    put16(b.p + 6, (unsigned)n);
    put32(b.p + 8, ++e->seq);
    *msg = b.p;
    *len = b.len;
    return 1;
oom:
    free(b.p);
    return -1;
}
