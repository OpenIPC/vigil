/* SPDX-License-Identifier: GPL-3.0-or-later */
/* lost.c — when did a thing go (lost.h). */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lost.h"

#define IDX(x, y) ((y) * LOST_G + (x))

/* The numbers below were set on made-up pictures (tests/test_lost.c) and
 * on three days of two cameras' recordings: a car park's cars coming and
 * going, and a yard whose lamps turn the picture red and white at night,
 * with things taken out of it by hand (docs/recording.md, "Lost things"). */
#define T_HI 0.25f
#define T_LO 0.12f
/* The ring's share taken off the box's change: under one, so a thing
 * drawn tightly (part of it in the ring) still counts. */
#define RING_K 0.7f
/* The boxes' structure across a day/night switch: below this, a change. */
#define MODE_STRUCT 0.35f
/* Shapes are compared by their detail: a cell's luma less the mean of
 * those within DETAIL_R of it, over their spread. A lamp lit beside the
 * box, a shadow's edge or the evening's low contrast then change little;
 * DETAIL_C keeps the noise of a plain surface from being blown up to
 * detail. DETAIL_GAIN only spreads it over a byte. */
#define DETAIL_R 5
#define DETAIL_C 12
#define DETAIL_GAIN 40
/* The gradients' share in the shapes' likeness, the detail's the rest. */
#define GRAD_W 0.3
/* A box whose detail spreads less than this is flat: its correlation
 * means nothing. */
#define FLAT_SD 3.0f
/* Luma from here up is washed out (a limited-range picture's white):
 * the cell has no colour of its own left. */
#define WHITE_L 235
/* Colour. A thing's colours are how its cells differ from the ring's
 * median colour, so that a white balance that drifts takes nothing away.
 * They count in full from COL_FULL (rms) and not at all below COL_NONE,
 * and only where they stand out from the ring's own by COL_OUT: beside a
 * lamp everything has a colour, and another one an hour later. */
#define COL_NONE 8.0f
#define COL_FULL 14.0f
#define COL_OUT 1.2f
/* Likeness COL_OTHER and under: other colours, up to COL_K a unit added
 * to the change; COL_SAME and over: the same thing in other light, the
 * change cut to COL_SAME_K of it. COL_NOISE (a cell's squares) keeps two
 * greys from being told apart by their noise. */
#define COL_OTHER 0.6f
#define COL_K 0.9f
#define COL_SAME 0.85f
#define COL_SAME_K 0.3f
#define COL_NOISE 36.0

static int in_box(int x, int y)
{
    return x >= LOST_OFF && x < LOST_OFF + LOST_IN && y >= LOST_OFF && y < LOST_OFF + LOST_IN;
}

/* The mean of each cell and its neighbours: a sensor's noise at night is
 * as strong as a dark thing's shape, but not the same from cell to cell. */
static void smooth(const lost_sample_t *s, uint8_t out[LOST_G * LOST_G])
{
    for (int y = 0; y < LOST_G; ++y)
        for (int x = 0; x < LOST_G; ++x) {
            int sum = 0, n = 0;
            for (int j = y ? y - 1 : 0; j <= y + 1 && j < LOST_G; ++j)
                for (int i = x ? x - 1 : 0; i <= x + 1 && i < LOST_G; ++i)
                    if (s->in[IDX(i, j)] && (in_box(x, y) || !in_box(i, j))) {
                        sum += s->l[IDX(i, j)];
                        ++n;
                    }
            out[IDX(x, y)] = (uint8_t)(n ? (sum + n / 2) / n : 0);
        }
}

/* Sums over every rectangle from the corner: a rectangle's mean and
 * spread in the same few steps whatever its size. */
enum { SUM_N = LOST_G + 1 };
typedef struct {
    uint16_t n[SUM_N * SUM_N];
    uint32_t v[SUM_N * SUM_N], vv[SUM_N * SUM_N];
} sums_t;

static void sums_of(const lost_sample_t *s, const uint8_t m[LOST_G * LOST_G], int box, sums_t *t)
{
    memset(t, 0, sizeof *t);
    for (int y = 0; y < LOST_G; ++y)
        for (int x = 0; x < LOST_G; ++x) {
            int k = (y + 1) * SUM_N + x + 1, i = IDX(x, y);
            uint32_t on = s->in[i] && (box || !in_box(x, y)), v = on ? m[i] : 0;
            t->n[k] = (uint16_t)(on + t->n[k - 1] + t->n[k - SUM_N] - t->n[k - SUM_N - 1]);
            t->v[k] = v + t->v[k - 1] + t->v[k - SUM_N] - t->v[k - SUM_N - 1];
            t->vv[k] = v * v + t->vv[k - 1] + t->vv[k - SUM_N] - t->vv[k - SUM_N - 1];
        }
}

static uint32_t root(uint32_t v)                /* the square root, rounded down */
{
    uint32_t r = 0;
    for (uint32_t b = 1u << 30; b; b >>= 2) {
        if (v >= r + b) {
            v -= r + b;
            r = (r >> 1) + b;
        } else {
            r >>= 1;
        }
    }
    return r;
}

/* The cells' luma made their detail (DETAIL_*). The ring's is taken among
 * the ring's own cells: a thing's edge would else be detail there too,
 * and gone with it, as if the light had changed. */
static void detail(lost_sample_t *s)
{
    uint8_t m[LOST_G * LOST_G];
    sums_t t;                                   /* 24 KB: one at a time, musl's threads have 128 */
    smooth(s, m);
    for (int box = 0; box < 2; ++box) {
        sums_of(s, m, box, &t);
        for (int y = 0; y < LOST_G; ++y)
            for (int x = 0; x < LOST_G; ++x) {
                int i = IDX(x, y);
                if (!s->in[i] || in_box(x, y) != box) continue;
                int x0 = x < DETAIL_R ? 0 : x - DETAIL_R, y0 = y < DETAIL_R ? 0 : y - DETAIL_R;
                int x1 = x + DETAIL_R >= LOST_G ? LOST_G : x + DETAIL_R + 1;
                int y1 = y + DETAIL_R >= LOST_G ? LOST_G : y + DETAIL_R + 1;
                int a = y0 * SUM_N + x0, b = y0 * SUM_N + x1, c = y1 * SUM_N + x0, d = y1 * SUM_N + x1;
                /* gain * (cell - mean) / (spread + DETAIL_C), both sides
                 * times n (the cell itself at least, 121 at most: in 32
                 * bits). In integers: some boards have no floating point. */
                uint32_t n = (uint32_t)(t.n[d] - t.n[b] - t.n[c] + t.n[a]);
                uint32_t sum = t.v[d] - t.v[b] - t.v[c] + t.v[a], sq = t.vv[d] - t.vv[b] - t.vv[c] + t.vv[a];
                int v = 128 + DETAIL_GAIN * ((int)(m[i] * n) - (int)sum) / (int)(root(n * sq - sum * sum) + DETAIL_C * n);
                s->l[i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
            }
    }
}

void lost_sample_finish(lost_sample_t *s)
{
    for (int i = 0; i < LOST_G * LOST_G; ++i)
        if (s->in[i] && s->l[i] >= WHITE_L) s->in[i] = LOST_CELL_WHITE;
    detail(s);
    for (int y = 0; y < LOST_G; ++y)
        for (int x = 0; x < LOST_G; ++x) {
            int i = IDX(x, y);
            int ok = s->in[i] && x > 0 && y > 0 && x < LOST_G - 1 && y < LOST_G - 1 && s->in[i - 1] &&
                     s->in[i + 1] && s->in[i - LOST_G] && s->in[i + LOST_G];
            s->gx[i] = ok ? (int16_t)(s->l[i + 1] - s->l[i - 1]) : 0;
            s->gy[i] = ok ? (int16_t)(s->l[i + LOST_G] - s->l[i - LOST_G]) : 0;
        }
    s->valid = 1;
}

/* Likeness of a's cells [x0, x1) x [y0, y1) and b's shifted by (dx, dy),
 * as a dissimilarity 0..1, or -1 with too few cells inside the picture to
 * tell: the detail's ZNCC and the gradients' correlation, each -1..1,
 * weighted. */
static float dissim(const lost_sample_t *a, const lost_sample_t *b, int dx, int dy, int x0, int y0, int x1, int y1)
{
    /* a box is 1024 cells of a byte, its gradients' squares 2 x 255^2 at
     * most: 32 bits hold every sum */
    int32_t sa = 0, sb = 0, saa = 0, sbb = 0, sab = 0, g_ab = 0, g_aa = 0, g_bb = 0, n = 0;
    if (x0 + dx < 0) x0 = -dx;
    if (y0 + dy < 0) y0 = -dy;
    if (x1 + dx > LOST_G) x1 = LOST_G - dx;
    if (y1 + dy > LOST_G) y1 = LOST_G - dy;
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) {
            int i = IDX(x, y), j = IDX(x + dx, y + dy);
            int32_t on = -(int32_t)((a->in[i] != 0) & (b->in[j] != 0));     /* no branch: the compiler's SIMD */
            int32_t va = a->l[i] & on, vb = b->l[j] & on;
            int32_t ax = a->gx[i] & on, ay = a->gy[i] & on, bx = b->gx[j] & on, by = b->gy[j] & on;
            sa += va;
            sb += vb;
            saa += va * va;
            sbb += vb * vb;
            sab += va * vb;
            g_ab += ax * bx + ay * by;
            g_aa += ax * ax + ay * ay;
            g_bb += bx * bx + by * by;
            n -= on;
        }
    if (n < 16) return -1;                      /* nothing to compare */
    double ma = (double)sa / n, mb = (double)sb / n;
    double va = (double)saa / n - ma * ma, vb = (double)sbb / n - mb * mb;
    if (va < 0) va = 0;
    if (vb < 0) vb = 0;
    double flat = FLAT_SD * FLAT_SD;
    double zncc;
    if (va < flat && vb < flat) zncc = 1;       /* two plain surfaces: the same, whatever the light */
    else if (va < flat || vb < flat) zncc = 0;  /* a thing on it, or gone from it */
    else zncc = ((double)sab / n - ma * mb) / sqrt(va * vb);
    /* the gradients: tiny ones on both sides are a plain surface too */
    double gfloor = (double)n * 4.0;
    double gc;
    if (g_aa < gfloor && g_bb < gfloor) gc = 1;
    else if (g_aa < gfloor || g_bb < gfloor) gc = 0;
    else gc = g_ab / sqrt((double)g_aa * g_bb);
    double sim = (1 - GRAD_W) * zncc + GRAD_W * gc;
    float d = (float)((1 - sim) / 2);
    return d < 0 ? 0 : d > 1 ? 1 : d;
}

/* The ring's change: the median of its eight sectors' (corners and
 * sides). Light that changes changes them all; a car passing through one
 * side of the ring, or a thing on its way out of the box, only some, and
 * must not count as light (it would hide the box's change). */
static float ring_change(const lost_sample_t *ref, const lost_sample_t *s)
{
    static const int E[4] = { 0, LOST_OFF, LOST_OFF + LOST_IN, LOST_G };
    float d[8];
    int n = 0;
    for (int j = 0; j < 3; ++j)
        for (int i = 0; i < 3; ++i) {
            if (i == 1 && j == 1) continue;     /* the box */
            float v = dissim(ref, s, 0, 0, E[i], E[j], E[i + 1], E[j + 1]);
            if (v >= 0) d[n++] = v;
        }
    if (n < 3) return 0;                        /* the box at the picture's corner: no ring to go by */
    for (int i = 1; i < n; ++i)
        for (int k = i; k > 0 && d[k] < d[k - 1]; --k) {
            float t = d[k];
            d[k] = d[k - 1];
            d[k - 1] = t;
        }
    return d[(n - 1) / 2];                      /* the lower median */
}

/* The histogram's median, a bin's index less 128. */
static int hist_median(const int h[256], int n)
{
    int k = 0;
    for (int a = h[0]; a * 2 < n && k < 255; a += h[k]) ++k;
    return k - 128;
}

/* The ring's median colour, what the light and the white balance give
 * everything; returns how far its cells are from it (rms). A white cell
 * shows none. */
static float ring_colour(const lost_sample_t *s, int *mu, int *mv)
{
    int hu[256] = { 0 }, hv[256] = { 0 }, n = 0;
    for (int y = 0; y < LOST_G; ++y)
        for (int x = 0; x < LOST_G; ++x) {
            int i = IDX(x, y);
            if (s->in[i] != LOST_CELL_IN || in_box(x, y)) continue;
            ++hu[s->u[i] + 128];
            ++hv[s->v[i] + 128];
            ++n;
        }
    *mu = *mv = 0;
    if (n < 64) return 0;                       /* no ring to go by: the colours as they are */
    *mu = hist_median(hu, n);
    *mv = hist_median(hv, n);
    int32_t e = 0;                              /* 1280 cells, 2 x 255^2 each at most */
    for (int k = 0; k < 256; ++k) {
        int du = k - 128 - *mu, dv = k - 128 - *mv;
        e += hu[k] * du * du + hv[k] * dv * dv;
    }
    return (float)sqrt((double)e / n);
}

/* The boxes' colours' likeness, s's shifted by (dx, dy), and how much the
 * reference's count (*weight, 0..1); LOST_NO_COLOUR: not to be judged by. */
static float colour_like(const lost_sample_t *ref, const lost_sample_t *s, int dx, int dy, float *weight)
{
    *weight = 0;
    if (!ref->colour || !s->colour || ref->mono || s->mono || ref->tint || s->tint) return LOST_NO_COLOUR;
    int au, av, bu, bv, n = 0;
    float around = ring_colour(ref, &au, &av);
    ring_colour(s, &bu, &bv);
    int32_t saa = 0, sbb = 0, sab = 0;
    for (int y = LOST_OFF; y < LOST_OFF + LOST_IN; ++y)
        for (int x = LOST_OFF; x < LOST_OFF + LOST_IN; ++x) {
            int i = IDX(x, y), j = IDX(x + dx, y + dy);
            if (ref->in[i] != LOST_CELL_IN || s->in[j] != LOST_CELL_IN) continue;
            int ua = ref->u[i] - au, va = ref->v[i] - av, ub = s->u[j] - bu, vb = s->v[j] - bv;
            saa += ua * ua + va * va;
            sbb += ub * ub + vb * vb;
            sab += ua * ub + va * vb;
            ++n;
        }
    if (n < LOST_IN * LOST_IN / 2) return LOST_NO_COLOUR;
    double aa = (double)saa / n, bb = (double)sbb / n, ab = (double)sab / n;
    float strong = (float)sqrt(aa);
    if (strong <= COL_NONE || strong < COL_OUT * around) return LOST_NO_COLOUR;
    *weight = strong >= COL_FULL ? 1 : (strong - COL_NONE) / (COL_FULL - COL_NONE);
    return (float)((ab + COL_NOISE) / sqrt((aa + COL_NOISE) * (bb + COL_NOISE)));
}

void lost_compare(const lost_sample_t *ref, const lost_sample_t *s, lost_cmp_t *out)
{
    float best = 2;
    int bdx = 0, bdy = 0;
    for (int dy = -LOST_SHIFT; dy <= LOST_SHIFT; ++dy)
        for (int dx = -LOST_SHIFT; dx <= LOST_SHIFT; ++dx) {
            float d = dissim(ref, s, dx, dy, LOST_OFF, LOST_OFF, LOST_OFF + LOST_IN, LOST_OFF + LOST_IN);
            if (d < 0) d = 0;                   /* no box to compare: no change seen */
            /* the unshifted match wins a tie: no shake assumed */
            if (d < best - 1e-6f || (d <= best + 1e-6f && dx == 0 && dy == 0)) {
                best = d;
                bdx = dx;
                bdy = dy;
            }
        }
    out->box = best;
    out->ring = ring_change(ref, s);
    float sc = out->box - RING_K * out->ring, w;
    if (sc < 0) sc = 0;
    out->colour = colour_like(ref, s, bdx, bdy, &w);
    if (w > 0 && out->colour < COL_OTHER) sc += w * COL_K * (COL_OTHER - out->colour);
    else if (w >= 1 && out->colour >= COL_SAME) sc *= COL_SAME_K;
    out->score = sc > 1 ? 1 : sc;
    out->dx = bdx;
    out->dy = bdy;
}

float lost_structure(const lost_sample_t *a, const lost_sample_t *b)
{
    double ab = 0, aa = 0, bb = 0;
    for (int y = LOST_OFF; y < LOST_OFF + LOST_IN; ++y)
        for (int x = LOST_OFF; x < LOST_OFF + LOST_IN; ++x) {
            int i = IDX(x, y);
            if (!a->in[i] || !b->in[i]) continue;
            ab += a->gx[i] * b->gx[i] + a->gy[i] * b->gy[i];
            aa += a->gx[i] * a->gx[i] + a->gy[i] * a->gy[i];
            bb += b->gx[i] * b->gx[i] + b->gy[i] * b->gy[i];
        }
    if (aa < 1 && bb < 1) return 1;
    if (aa < 1 || bb < 1) return 0;
    return (float)(ab / sqrt(aa * bb));
}

/* ---- the scan --------------------------------------------------------------------------------- */

enum { C_LIKE, C_UNLIKE, C_UNSURE };
enum { S_UNKNOWN = -1 };
/* The colour modes, each with a reference of its own: their pictures are
 * lit differently, and are not compared. */
enum { M_COLOUR, M_MONO, M_TINT, N_MODES };

typedef struct {
    lost_cand_t   c;
    lost_sample_t ref;                  /* what it was judged against */
} cand_t;

struct lost_scan {
    lost_opts_t   o;
    lost_sample_t ref[N_MODES];         /* per colour mode */
    int           have_ref[N_MODES];
    lost_sample_t last_like[N_MODES];         /* the newest sample like the reference */
    int           have_last[N_MODES];
    int           state;                /* S_UNKNOWN, C_LIKE, C_UNLIKE: the change that lasted */
    uint64_t      stable_t;             /* the newest sample of that state */
    int           run_cls;              /* the run against it: C_LIKE / C_UNLIKE, or S_UNKNOWN */
    uint64_t      run_t0;               /* its first sample */
    uint64_t      run_before;           /* the newest sample of the state before it */
    int           run_n, run_gap;
    double        run_sum;
    int           gap;                  /* nothing recorded since the last sample */
    int           mode;                 /* the mode in force; -1: no sample yet */
    int           other_seen;           /* samples in a row of the other mode */
    uint64_t      other_t0;             /* the first of them */
    uint64_t      last_t;
    int           samples, gaps, switches;
    cand_t        cand[LOST_CAND_MAX];
    int           n_cand;
};

static int mode_of(const lost_sample_t *s) { return s->mono ? M_MONO : s->tint ? M_TINT : M_COLOUR; }

lost_scan_t *lost_scan_new(const lost_sample_t *ref, const lost_opts_t *o)
{
    if (!ref || !ref->valid) return NULL;
    lost_scan_t *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->o.t_hi = o && o->t_hi > 0 ? o->t_hi : T_HI;
    s->o.t_lo = o && o->t_lo > 0 ? o->t_lo : T_LO;
    if (s->o.t_lo > s->o.t_hi) s->o.t_lo = s->o.t_hi;
    s->o.persist_us = o && o->persist_us ? o->persist_us : LOST_PERSIST_US;
    int m = mode_of(ref);
    s->ref[m] = *ref;
    s->have_ref[m] = 1;
    int st = o ? o->start : LOST_START_UNKNOWN;
    s->state = st == LOST_START_LIKE ? C_LIKE : st == LOST_START_UNLIKE ? C_UNLIKE : S_UNKNOWN;
    s->run_cls = S_UNKNOWN;
    s->mode = -1;
    return s;
}

void lost_scan_free(lost_scan_t *s) { free(s); }

static void add_cand(lost_scan_t *s, int kind, uint64_t before, uint64_t after, float score, int gap, int mono,
                     const lost_sample_t *ref)
{
    cand_t *c;
    if (s->n_cand < LOST_CAND_MAX) {
        c = &s->cand[s->n_cand++];
    } else {
        /* full: the least sure one makes room, if this is surer */
        int w = 0;
        for (int i = 1; i < s->n_cand; ++i)
            if (s->cand[i].c.score < s->cand[w].c.score) w = i;
        if (s->cand[w].c.score >= score) return;
        c = &s->cand[w];
    }
    c->c = (lost_cand_t){ kind, before, after, score, gap, mono };
    c->ref = *ref;
}

int lost_scan_feed(lost_scan_t *s, uint64_t t_us, const lost_sample_t *smp, float *score_out)
{
    if (score_out) *score_out = 0;
    if (!smp || !smp->valid) {
        if (!s->gap) ++s->gaps;
        s->gap = 1;
        return LOST_CLS_GAP;
    }
    ++s->samples;
    int m = mode_of(smp);
    int gap = s->gap;
    s->gap = 0;
    /* a switch is two pictures of the other mode in a row: one odd
     * picture (a car's lights, a flash) is skipped, not a switch */
    uint64_t switch_t = t_us;
    if (s->mode >= 0 && s->mode != m) {
        if (++s->other_seen == 1) s->other_t0 = t_us;
        if (s->other_seen < 2) return LOST_CLS_SKIP;
        switch_t = s->other_t0;
    }
    s->other_seen = 0;
    if (s->mode >= 0 && s->mode != m) {
        ++s->switches;
        int was = s->mode;
        /* A mode with no reference yet takes its first picture while the
         * thing is there; the two modes' pictures are not compared, but
         * when the box's shape is not the other's either, that is said. */
        if (!s->have_ref[m] && s->state == C_LIKE && s->have_ref[was]) {
            s->ref[m] = *smp;
            s->have_ref[m] = 1;
            float st = lost_structure(s->have_last[was] ? &s->last_like[was] : &s->ref[was], smp);
            if (st < MODE_STRUCT)
                add_cand(s, LOST_MODE, s->last_t, switch_t, (MODE_STRUCT - st) / (MODE_STRUCT + 1) * 0.5f, gap,
                         m == M_MONO, &s->ref[was]);
        }
        /* a run across a switch is not one change */
        s->run_cls = S_UNKNOWN;
    }
    s->mode = m;
    s->last_t = t_us;
    if (!s->have_ref[m]) return LOST_CLS_SKIP;  /* gone in the other mode: wait for it again */

    lost_cmp_t a, b;
    lost_compare(&s->ref[m], smp, &a);
    float score = a.score;
    if (s->have_last[m]) {
        lost_compare(&s->last_like[m], smp, &b);
        if (b.score < score) score = b.score;
    }
    if (score_out) *score_out = score;
    int cls = score > s->o.t_hi ? C_UNLIKE : score < s->o.t_lo ? C_LIKE : C_UNSURE;
    int ret = cls == C_LIKE ? LOST_CLS_LIKE : cls == C_UNLIKE ? LOST_CLS_UNLIKE : LOST_CLS_UNSURE;
    /* The newest picture like the reference follows the light through the
     * day, but only while it is still like the reference itself: else,
     * looked at often enough (every keyframe, round a change), it follows
     * a car driving slowly out of the box, a step at a time, and the car
     * never goes. The box's own likeness, the ring not taken off: a thing
     * leaving through the ring changes the ring too, which hides it from
     * the score while it goes. */
    if (cls == C_LIKE && a.box < s->o.t_lo) {
        s->last_like[m] = *smp;
        s->have_last[m] = 1;
    }
    if (cls == C_UNSURE) return ret;
    if (cls == s->state) {
        s->stable_t = t_us;
        s->run_cls = S_UNKNOWN;                 /* someone stood in front: no change */
        return ret;
    }
    if (s->run_cls != cls) {
        s->run_cls = cls;
        s->run_t0 = t_us;
        s->run_before = s->state == S_UNKNOWN ? 0 : s->stable_t;
        s->run_n = 0;
        s->run_sum = 0;
        s->run_gap = gap;
    }
    ++s->run_n;
    s->run_sum += score;
    if (s->run_n >= 2 && t_us - s->run_t0 >= s->o.persist_us) {
        if (s->state != S_UNKNOWN) {
            float mean = (float)(s->run_sum / s->run_n);
            /* a thing back: as sure as the gone one was unlike */
            float sure = cls == C_UNLIKE ? mean : s->o.t_hi - mean + s->o.t_lo;
            if (sure > 1) sure = 1;
            add_cand(s, cls == C_UNLIKE ? LOST_GONE : LOST_BACK, s->run_before, s->run_t0, sure, s->run_gap,
                     m == M_MONO, &s->ref[m]);
        }
        s->state = cls;
        s->stable_t = t_us;
        s->run_cls = S_UNKNOWN;
    }
    return ret;
}

static int by_score(const void *x, const void *y)
{
    const cand_t *a = x, *b = y;
    if (a->c.score != b->c.score) return a->c.score > b->c.score ? -1 : 1;
    return a->c.after_us < b->c.after_us ? -1 : a->c.after_us > b->c.after_us;
}

int lost_scan_result(lost_scan_t *s, lost_cand_t *out, int max)
{
    /* sorted in place, each with its reference: the scan may go on */
    qsort(s->cand, (size_t)s->n_cand, sizeof s->cand[0], by_score);
    int n = s->n_cand < max ? s->n_cand : max;
    for (int i = 0; i < n; ++i) out[i] = s->cand[i].c;
    return n;
}

const lost_sample_t *lost_scan_ref_of(const lost_scan_t *s, int i)
{
    return i >= 0 && i < s->n_cand ? &s->cand[i].ref : NULL;
}

void lost_scan_counts(const lost_scan_t *s, int *samples, int *gaps, int *switches)
{
    if (samples) *samples = s->samples;
    if (gaps) *gaps = s->gaps;
    if (switches) *switches = s->switches;
}

/* ---- the box as bytes ------------------------------------------------------------------------ */

static unsigned byte_of(float f)
{
    int v = (int)lroundf(f * 255.0f);
    return (unsigned)(v < 0 ? 0 : v > 255 ? 255 : v);
}

void lost_box_bytes(const lost_box_t *b, uint8_t out[4])
{
    out[0] = (uint8_t)byte_of(b->x);
    out[1] = (uint8_t)byte_of(b->y);
    out[2] = (uint8_t)byte_of(b->w);
    out[3] = (uint8_t)byte_of(b->h);
}

int lost_box_parse(const char *hex8, lost_box_t *b)
{
    if (!hex8 || strlen(hex8) != 8) return -1;
    unsigned v[4];
    for (int i = 0; i < 4; ++i) {
        char t[3] = { hex8[2 * i], hex8[2 * i + 1], 0 };
        char *e;
        unsigned long x = strtoul(t, &e, 16);
        if (*e || e != t + 2) return -1;
        v[i] = (unsigned)x;
    }
    if (!v[2] || !v[3] || v[0] + v[2] > 255 || v[1] + v[3] > 255) return -1;
    b->x = v[0] / 255.0f;
    b->y = v[1] / 255.0f;
    b->w = v[2] / 255.0f;
    b->h = v[3] / 255.0f;
    return 0;
}
