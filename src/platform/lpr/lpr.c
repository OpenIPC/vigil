/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Licence plate reading between the networks: see lpr.h. */

#include "lpr.h"
#include "lpr_model.h"

#include "lpr_compat.h"

#include <errno.h>
#include <pthread.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>

#define TOP_K_PER_SCALE 50
#define CTRL_CLAMP      0.3f

/* --- The spotter ------------------------------------------------------------- */

static inline float sigmoidf(float x) {
    if (x < -50.0f)
        x = -50.0f;
    else if (x > 50.0f)
        x = 50.0f;
    return 1.0f / (1.0f + expf(-x));
}

static void obb_to_quad(
    float cx, float cy, float w, float h, float theta, float q[8]) {
    const float c = cosf(theta), s = sinf(theta);
    const float hw = w * 0.5f, hh = h * 0.5f;
    const float lx[4] = {-hw, hw, hw, -hw};
    const float ly[4] = {-hh, -hh, hh, hh};
    for (int i = 0; i < 4; i++) {
        q[i * 2] = c * lx[i] - s * ly[i] + cx;
        q[i * 2 + 1] = s * lx[i] + c * ly[i] + cy;
    }
}

typedef struct {
    int cell;
    float score;
} Peak;

static int by_score(const void *a, const void *b) {
    const float d = ((const Peak *)b)->score - ((const Peak *)a)->score;
    return (d > 0) - (d < 0);
}

static int decode_scale(const LprMap *m, int stride, float score,
    LprPlate *out, int have, int max) {
    if (!m->data || m->c < 7 || m->scale <= 0)
        return have;
    /* Objectness as a raw number: the logit of `score` over the scale. */
    const float logit = logf(score / (1.0f - score));
    const int plane = m->w * m->h;
    Peak top[TOP_K_PER_SCALE];
    int n = 0;
    for (int i = 0; i < plane; i++) {
        const float v = m->data[(size_t)i * m->pitch] * m->scale;
        if (v < logit)
            continue;
        const Peak p = {i, sigmoidf(v)};
        if (n < TOP_K_PER_SCALE) {
            top[n++] = p;
            continue;
        }
        /* Full: replace the weakest if this one beats it. */
        int weakest = 0;
        for (int k = 1; k < n; k++)
            if (top[k].score < top[weakest].score)
                weakest = k;
        if (p.score > top[weakest].score)
            top[weakest] = p;
    }
    qsort(top, (size_t)n, sizeof *top, by_score);
    for (int k = 0; k < n && have < max; k++) {
        const int cell = top[k].cell;
        const int gy = cell / m->w, gx = cell - gy * m->w;
        const int16_t *e = m->data + (size_t)cell * m->pitch;
        LprPlate *d = &out[have++];
        d->cx = (gx + 0.5f + e[1] * m->scale) * stride;
        d->cy = (gy + 0.5f + e[2] * m->scale) * stride;
        d->w = expf(e[3] * m->scale) * stride;
        d->h = expf(e[4] * m->scale) * stride;
        d->theta = atan2f(e[5] * m->scale, e[6] * m->scale) * 0.5f;
        d->score = top[k].score;
        obb_to_quad(d->cx, d->cy, d->w, d->h, d->theta, d->quad);
    }
    return have;
}

/* Rotated IoU: Sutherland-Hodgman clipping of one quad by the other. */
typedef struct {
    double x, y;
} Pt;

static double area(const Pt *p, int n) {
    double a = 0;
    for (int i = 0; i < n; i++) {
        const Pt *q = &p[(i + 1) % n];
        a += p[i].x * q->y - q->x * p[i].y;
    }
    return fabs(a) * 0.5;
}

static void make_ccw(Pt *p, int n) {
    double s = 0;
    for (int i = 0; i < n; i++) {
        const Pt *q = &p[(i + 1) % n];
        s += p[i].x * q->y - q->x * p[i].y;
    }
    if (s > 0)
        return;
    for (int i = 0; i < n / 2; i++) {
        const Pt t = p[i];
        p[i] = p[n - 1 - i];
        p[n - 1 - i] = t;
    }
}

static Pt cross_at(Pt p1, Pt p2, Pt p3, Pt p4) {
    const double den =
        (p1.x - p2.x) * (p3.y - p4.y) - (p1.y - p2.y) * (p3.x - p4.x);
    if (fabs(den) < 1e-12)
        return p1;
    const double t =
        ((p1.x - p3.x) * (p3.y - p4.y) - (p1.y - p3.y) * (p3.x - p4.x)) / den;
    return (Pt){p1.x + t * (p2.x - p1.x), p1.y + t * (p2.y - p1.y)};
}

static int clip(const Pt *subject, const Pt *by, Pt *out) {
    Pt a[16], b[16], *in = a, *res = b;
    int n = 4;
    memcpy(a, subject, 4 * sizeof *a);
    for (int i = 0; i < 4 && n; i++) {
        const Pt e0 = by[i], e1 = by[(i + 1) % 4];
        const double ex = e1.x - e0.x, ey = e1.y - e0.y;
        int m = 0;
        for (int j = 0; j < n; j++) {
            const Pt cur = in[j], prv = in[(j - 1 + n) % n];
            const bool ic = ex * (cur.y - e0.y) - ey * (cur.x - e0.x) >= 0;
            const bool ip = ex * (prv.y - e0.y) - ey * (prv.x - e0.x) >= 0;
            if (ic) {
                if (!ip && m < 16)
                    res[m++] = cross_at(prv, cur, e0, e1);
                if (m < 16)
                    res[m++] = cur;
            } else if (ip && m < 16) {
                res[m++] = cross_at(prv, cur, e0, e1);
            }
        }
        n = m;
        Pt *t = in;
        in = res;
        res = t;
    }
    memcpy(out, in, (size_t)n * sizeof *out);
    return n;
}

static float quad_iou(const float qa[8], const float qb[8]) {
    Pt a[4], b[4], inter[16];
    for (int i = 0; i < 4; i++) {
        a[i] = (Pt){qa[i * 2], qa[i * 2 + 1]};
        b[i] = (Pt){qb[i * 2], qb[i * 2 + 1]};
    }
    make_ccw(a, 4);
    make_ccw(b, 4);
    const int n = clip(a, b, inter);
    if (n < 3)
        return 0;
    const double i = area(inter, n), u = area(a, 4) + area(b, 4) - i;
    return u > 0 ? (float)(i / u) : 0;
}

static int plate_by_score(const void *a, const void *b) {
    const float d = ((const LprPlate *)b)->score - ((const LprPlate *)a)->score;
    return (d > 0) - (d < 0);
}

int lpr_spot_decode(const LprMap *s8, const LprMap *s16, float score,
    float nms_iou, LprPlate *out, int max) {
    LprPlate all[2 * TOP_K_PER_SCALE];
    int n = decode_scale(s8, 8, score, all, 0, 2 * TOP_K_PER_SCALE);
    n = decode_scale(s16, 16, score, all, n, 2 * TOP_K_PER_SCALE);
    qsort(all, (size_t)n, sizeof *all, plate_by_score);
    int keep = 0;
    for (int i = 0; i < n && keep < max; i++) {
        bool drop = false;
        for (int k = 0; k < keep && !drop; k++)
            drop = quad_iou(all[i].quad, out[k].quad) >= nms_iou;
        if (!drop)
            out[keep++] = all[i];
    }
    return keep;
}

/* --- Pictures ---------------------------------------------------------------- */

void lpr_map_from_nchw(LprMap *m, int16_t *buf, const void *src, bool s16, int c, int h,
    int w, float scale, int zp) {
    const int cells = w * h;
    const uint8_t *u8 = src;
    const int16_t *i16 = src;
    for (int k = 0; k < c; k++)
        for (int i = 0; i < cells; i++)
            buf[(size_t)i * c + k] =
                s16 ? i16[(size_t)k * cells + i] : (int16_t)(u8[(size_t)k * cells + i] - zp);
    *m = (LprMap){.data = buf, .w = w, .h = h, .c = c, .pitch = c, .scale = scale};
}

void lpr_nv12_half(const uint8_t *y, int y_stride, const uint8_t *uv,
    int uv_stride, int w, int h, uint8_t *dst) {
    const int hw = w / 2, hh = h / 2;
    for (int j = 0; j < hh; j++) {
        const uint8_t *a = y + (size_t)(2 * j) * y_stride;
        const uint8_t *b = a + y_stride;
        uint8_t *d = dst + (size_t)j * hw;
        for (int i = 0; i < hw; i++)
            d[i] = (uint8_t)(
                (a[2 * i] + a[2 * i + 1] + b[2 * i] + b[2 * i + 1] + 2) >> 2);
    }
    uint8_t *duv = dst + (size_t)hw * hh;
    for (int j = 0; j < hh / 2; j++) {
        const uint8_t *a = uv + (size_t)(2 * j) * uv_stride;
        const uint8_t *b = a + uv_stride;
        uint8_t *d = duv + (size_t)j * hw;
        for (int i = 0; i < hw / 2; i++)
            for (int c = 0; c < 2; c++)
                d[2 * i + c] = (uint8_t)((a[4 * i + c] + a[4 * i + 2 + c] +
                                             b[4 * i + c] + b[4 * i + 2 + c] +
                                             2) >>
                                         2);
    }
}

/* Where output pixel `o` of `n` samples a span [a, a + n * s) of a plane `w`
 * wide: half-pixel centres, clamped to the plane. */
typedef struct {
    int i0, i1;
    float f;
} Tap;

static void taps(float a, float s, int n, int w, Tap *t) {
    for (int o = 0; o < n; o++) {
        float x = a + (o + 0.5f) * s - 0.5f;
        if (x < 0)
            x = 0;
        if (x > w - 1)
            x = (float)(w - 1);
        const int i = (int)floorf(x);
        t[o] = (Tap){i, i + 1 < w ? i + 1 : w - 1, x - i};
    }
}

static inline float tap2(const uint8_t *p, int stride, int step, int off,
    const Tap *tx, const Tap *ty) {
    const uint8_t *r0 = p + (size_t)ty->i0 * stride;
    const uint8_t *r1 = p + (size_t)ty->i1 * stride;
    const float t = r0[tx->i0 * step + off] * (1 - tx->f) +
                    r0[tx->i1 * step + off] * tx->f;
    const float b = r1[tx->i0 * step + off] * (1 - tx->f) +
                    r1[tx->i1 * step + off] * tx->f;
    return t * (1 - ty->f) + b * ty->f;
}

static inline uint8_t clamp_u8(float v) {
    const long r = lrintf(v);
    return (uint8_t)(r < 0 ? 0 : r > 255 ? 255 : r);
}

void lpr_crop(const uint8_t *y, int y_stride, const uint8_t *uv,
    int uv_stride, int w, int h, const float quad[8], float pad, bool bt601,
    uint8_t out[LPR_CROP_H * LPR_CROP_W * 3]) {
    float x0 = quad[0], y0 = quad[1], x1 = quad[0], y1 = quad[1];
    for (int i = 1; i < 4; i++) {
        x0 = fminf(x0, quad[i * 2]);
        x1 = fmaxf(x1, quad[i * 2]);
        y0 = fminf(y0, quad[i * 2 + 1]);
        y1 = fmaxf(y1, quad[i * 2 + 1]);
    }
    const float mx = (x1 - x0) * pad, my = (y1 - y0) * pad;
    x0 = fmaxf(0, x0 - mx);
    y0 = fmaxf(0, y0 - my);
    x1 = fminf((float)w, x1 + mx);
    y1 = fminf((float)h, y1 + my);
    const float sx = (x1 - x0) / LPR_CROP_W, sy = (y1 - y0) / LPR_CROP_H;

    Tap lx[LPR_CROP_W], ly[LPR_CROP_H], cx[LPR_CROP_W], cy[LPR_CROP_H];
    taps(x0, sx, LPR_CROP_W, w, lx);
    taps(y0, sy, LPR_CROP_H, h, ly);
    taps(x0 / 2, sx / 2, LPR_CROP_W, w / 2, cx);
    taps(y0 / 2, sy / 2, LPR_CROP_H, h / 2, cy);
    /* BT.709 to BT.601, both full range, on centred chroma. */
    static const float m709[3][3] = {
        {1.0f, 0.101560719f, 0.196077717f},
        {0.0f, 0.989820198f, -0.111133211f},
        {0.0f, -0.071909725f, 0.983518291f},
    };
    static const float m601[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    const float(*m)[3] = bt601 ? m601 : m709;
    for (int j = 0; j < LPR_CROP_H; j++)
        for (int i = 0; i < LPR_CROP_W; i++) {
            const float Y = tap2(y, y_stride, 1, 0, &lx[i], &ly[j]);
            const float U = tap2(uv, uv_stride, 2, 0, &cx[i], &cy[j]) - 128;
            const float V = tap2(uv, uv_stride, 2, 1, &cx[i], &cy[j]) - 128;
            uint8_t *o = out + ((size_t)j * LPR_CROP_W + i) * 3;
            o[0] = clamp_u8(m[0][0] * Y + m[0][1] * U + m[0][2] * V);
            o[1] = clamp_u8(m[1][1] * U + m[1][2] * V + 128);
            o[2] = clamp_u8(m[2][1] * U + m[2][2] * V + 128);
        }
}

/* --- The thin-plate spline --------------------------------------------------- */

static void canonical(double c[LPR_K][2]) {
    const int half = LPR_K / 2;
    for (int i = 0; i < half; i++) {
        const double x = -1.0 + 2.0 * i / (half - 1);
        c[i][0] = c[half + i][0] = x;
        c[i][1] = -1.0;
        c[half + i][1] = 1.0;
    }
}

static double rbf(double dx, double dy) {
    const double d2 = dx * dx + dy * dy;
    return d2 * log(d2 + 1e-12);
}

/* In place, Gauss-Jordan with partial pivoting. */
static bool invert(double *a, int n) {
    double *inv = calloc((size_t)n * n, sizeof *inv);
    if (!inv)
        return false;
    for (int i = 0; i < n; i++)
        inv[i * n + i] = 1;
    for (int c = 0; c < n; c++) {
        int p = c;
        for (int r = c + 1; r < n; r++)
            if (fabs(a[r * n + c]) > fabs(a[p * n + c]))
                p = r;
        if (fabs(a[p * n + c]) < 1e-12) {
            free(inv);
            return false;
        }
        for (int k = 0; k < n; k++) {
            double t = a[c * n + k];
            a[c * n + k] = a[p * n + k];
            a[p * n + k] = t;
            t = inv[c * n + k];
            inv[c * n + k] = inv[p * n + k];
            inv[p * n + k] = t;
        }
        const double d = a[c * n + c];
        for (int k = 0; k < n; k++) {
            a[c * n + k] /= d;
            inv[c * n + k] /= d;
        }
        for (int r = 0; r < n; r++) {
            if (r == c)
                continue;
            const double f = a[r * n + c];
            if (f == 0)
                continue;
            for (int k = 0; k < n; k++) {
                a[r * n + k] -= f * a[c * n + k];
                inv[r * n + k] -= f * inv[c * n + k];
            }
        }
    }
    memcpy(a, inv, (size_t)n * n * sizeof *a);
    free(inv);
    return true;
}

void lpr_tps_init(LprTps *t) {
    enum { N = LPR_K + 3 };
    double c[LPR_K][2], L[N * N] = {0};
    canonical(c);
    for (int i = 0; i < LPR_K; i++) {
        for (int j = 0; j < LPR_K; j++)
            L[i * N + j] = rbf(c[i][0] - c[j][0], c[i][1] - c[j][1]);
        const double tr[3] = {1, c[i][0], c[i][1]};
        for (int k = 0; k < 3; k++)
            L[i * N + LPR_K + k] = L[(LPR_K + k) * N + i] = tr[k];
    }
    invert(L, N); /* canonical points are distinct: never singular */
    for (int oy = 0; oy < LPR_RECT_H; oy++)
        for (int ox = 0; ox < LPR_RECT_W; ox++) {
            const double gx = -1.0 + 2.0 * ox / (LPR_RECT_W - 1);
            const double gy = -1.0 + 2.0 * oy / (LPR_RECT_H - 1);
            double ut[N];
            for (int j = 0; j < LPR_K; j++)
                ut[j] = rbf(gx - c[j][0], gy - c[j][1]);
            ut[LPR_K] = 1;
            ut[LPR_K + 1] = gx;
            ut[LPR_K + 2] = gy;
            float *g = t->g[oy * LPR_RECT_W + ox];
            for (int k = 0; k < LPR_K; k++) {
                double s = 0;
                for (int j = 0; j < N; j++)
                    s += ut[j] * L[j * N + k];
                g[k] = (float)s;
            }
        }
}

void lpr_tps_grid(const LprTps *t, const float raw[2 * LPR_K],
    float grid[LPR_RECT_H * LPR_RECT_W * 2]) {
    double c0[LPR_K][2];
    float c[LPR_K][2];
    canonical(c0);
    for (int k = 0; k < LPR_K; k++)
        for (int d = 0; d < 2; d++) {
            /* a head's sum that overflowed (inf - inf): the canonical point */
            const float t = tanhf(raw[k * 2 + d]);
            c[k][d] = (float)c0[k][d] + (t == t ? t : 0) * CTRL_CLAMP;
        }
    for (int p = 0; p < LPR_RECT_H * LPR_RECT_W; p++) {
        float x = 0, y = 0;
        for (int k = 0; k < LPR_K; k++) {
            x += t->g[p][k] * c[k][0];
            y += t->g[p][k] * c[k][1];
        }
        grid[p * 2] = x;
        grid[p * 2 + 1] = y;
    }
}

void lpr_grid_sample(const uint8_t crop[LPR_CROP_H * LPR_CROP_W * 3],
    const float grid[LPR_RECT_H * LPR_RECT_W * 2],
    uint8_t out[LPR_RECT_H * LPR_RECT_W * 3]) {
    const int W = LPR_CROP_W, H = LPR_CROP_H;
    for (int p = 0; p < LPR_RECT_H * LPR_RECT_W; p++) {
        const float ix = ((grid[p * 2] + 1) * W - 1) * 0.5f;
        const float iy = ((grid[p * 2 + 1] + 1) * H - 1) * 0.5f;
        const int x0 = (int)floorf(ix), y0 = (int)floorf(iy);
        const float wx1 = ix - x0, wy1 = iy - y0;
        const float ws[4] = {(1 - wx1) * (1 - wy1), wx1 * (1 - wy1),
            (1 - wx1) * wy1, wx1 * wy1};
        float acc[3] = {0, 0, 0};
        for (int k = 0; k < 4; k++) {
            const int xx = x0 + (k & 1), yy = y0 + (k >> 1);
            if (ws[k] == 0 || xx < 0 || xx >= W || yy < 0 || yy >= H)
                continue; /* outside is the normalised zero */
            const uint8_t *s = crop + ((size_t)yy * W + xx) * 3;
            for (int ch = 0; ch < 3; ch++)
                acc[ch] += ws[k] * ((s[ch] - 128.0f) * 0.0078125f);
        }
        for (int ch = 0; ch < 3; ch++) {
            float v = acc[ch] * 128.0f + 128.0f;
            v = v < 0 ? 0 : v > 255 ? 255 : v;
            out[p * 3 + ch] = (uint8_t)v; /* truncated, as the reference */
        }
    }
}

/* --- The decoder ------------------------------------------------------------- */

/* lpr_dec.bin: "LPRD", u32 version 1, vocab, hidden, feat, steps, then float32
 * embed [V,H], attn_h [H,H], attn_v [H], w_ih [4H,H+F], w_hh [4H,H],
 * b [4H] (both LSTM biases summed), out_w [V,H+F], out_b [V]; little endian.
 * LSTM gates are PyTorch's order: input, forget, cell, output. The vocabulary
 * is the model's alphabet and three (lpr_model.h); the time steps are not the
 * decoder's to know, but the recognizer's output's. */
#define DEC_HEADER 24
#define DEC_FLOATS(V)                                                          \
    ((V) * LPR_HIDDEN + LPR_HIDDEN * LPR_HIDDEN + LPR_HIDDEN +                   \
        4 * LPR_HIDDEN * (LPR_HIDDEN + LPR_FEAT) + 4 * LPR_HIDDEN * LPR_HIDDEN + \
        4 * LPR_HIDDEN + (V) * (LPR_HIDDEN + LPR_FEAT) + (V))
#define DEC_SIZE_MAX (DEC_HEADER + (size_t)DEC_FLOATS(LPR_VOCAB_MAX) * 4)

static uint32_t le32(const uint8_t *p) {
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

void lpr_decoder_free(LprDecoder *d) {
    free(d->blob);
    memset(d, 0, sizeof *d);
}

bool lpr_decoder_from_memory(LprDecoder *d, const void *data, size_t size) {
    const uint8_t *p = data;
    memset(d, 0, sizeof *d);
    const int V = size >= DEC_HEADER ? (int)le32(p + 8) : 0;
    if (size < DEC_HEADER || memcmp(p, "LPRD", 4) || le32(p + 4) != 1 || V < 4 ||
            V > LPR_VOCAB_MAX || size != DEC_HEADER + (size_t)DEC_FLOATS(V) * 4 ||
            le32(p + 12) != LPR_HIDDEN || le32(p + 16) != LPR_FEAT ||
            le32(p + 20) != LPR_STEPS) {
        log_e("LPR: the decoder file is not an attention decoder of %d hidden and at most "
              "%d tokens (%zu bytes)",
            LPR_HIDDEN, LPR_VOCAB_MAX, size);
        return false;
    }
    const size_t floats = (size_t)DEC_FLOATS(V);
    if (!(d->blob = malloc(floats * sizeof(float))))
        return false;
    /* Every target is little endian; copied for alignment. */
    memcpy(d->blob, p + DEC_HEADER, floats * sizeof(float));
    if (!lpr_floats_finite(d->blob, floats)) {
        log_e("LPR: the decoder file has a weight that is not a number");
        free(d->blob);
        d->blob = NULL;
        return false;
    }
    d->vocab = V;
    const float *f = d->blob;
    d->embed = f, f += V * LPR_HIDDEN;
    d->attn_h = f, f += LPR_HIDDEN * LPR_HIDDEN;
    d->attn_v = f, f += LPR_HIDDEN;
    d->w_ih = f, f += 4 * LPR_HIDDEN * (LPR_HIDDEN + LPR_FEAT);
    d->w_hh = f, f += 4 * LPR_HIDDEN * LPR_HIDDEN;
    d->b = f, f += 4 * LPR_HIDDEN;
    d->out_w = f, f += V * (LPR_HIDDEN + LPR_FEAT);
    d->out_b = f;
    return true;
}

bool lpr_decoder_load(LprDecoder *d, const char *path) {
    memset(d, 0, sizeof *d);
    FILE *f = fopen(path, "rb");
    if (!f) {
        log_e("LPR: cannot open %s: %s", path, strerror(errno));
        return false;
    }
    const size_t want = DEC_SIZE_MAX;
    uint8_t *buf = malloc(want + 1);
    const size_t got = buf ? fread(buf, 1, want + 1, f) : 0;
    fclose(f);
    const bool ok = buf && lpr_decoder_from_memory(d, buf, got);
    free(buf);
    return ok;
}

/* The model's alphabet (lpr_model.h): glyph k is token k + 3. */
#define MODEL  lpr_model_current()
#define GLYPHS (MODEL->glyphs)
#define glyph  (MODEL->glyph)

bool lpr_steps_ok(int t) { return t > 0 && t % LPR_STREAM == 0 && t <= LPR_T_MAX; }
#define TOKEN_EOS  1
#define TOKEN_SOS  2
#define TOKEN_BASE 3

static inline float sigm(float x) { return 1.0f / (1.0f + expf(-x)); }

static void matvec(const float *m, int rows, int cols, const float *x,
    float *y, bool add) {
    for (int r = 0; r < rows; r++) {
        const float *row = m + (size_t)r * cols;
        float s = 0;
        for (int c = 0; c < cols; c++)
            s += row[c] * x[c];
        y[r] = add ? y[r] + s : s;
    }
}

float lpr_decode(const LprDecoder *d, const LprMap *feat, const LprMap *proj,
    char text[LPR_TEXT_MAX], float glyph_conf[LPR_STEPS], int *glyphs) {
    return lpr_decode_probs(d, feat, proj, text, glyph_conf, glyphs, NULL);
}

float lpr_decode_probs(const LprDecoder *d, const LprMap *feat, const LprMap *proj,
    char text[LPR_TEXT_MAX], float glyph_conf[LPR_STEPS], int *glyphs,
    float probs[LPR_STEPS][LPR_GLYPHS_MAX]) {
    enum { H = LPR_HIDDEN, F = LPR_FEAT };
    static float fe[LPR_T_MAX][F], pr[LPR_T_MAX][H]; /* one decoder thread at a time */
    text[0] = 0;
    int ng = 0;
    if (glyphs)
        *glyphs = 0;
    const int T = feat->w * feat->h, V = d->vocab;
    if (!d->blob || !lpr_steps_ok(T) || feat->c != F || proj->w * proj->h != T ||
            proj->c != H)
        return 0;
    for (int t = 0; t < T; t++) {
        const float fs = lpr_map_scale(feat, t), ps = lpr_map_scale(proj, t);
        for (int c = 0; c < F; c++)
            fe[t][c] = feat->data[(size_t)t * feat->pitch + c] * fs;
        for (int c = 0; c < H; c++)
            pr[t][c] = proj->data[(size_t)t * proj->pitch + c] * ps;
    }
    float h[H] = {0}, c[H] = {0}, ah[H], x[H + F], g[4 * H], hc[H + F];
    float score[LPR_T_MAX], logits[LPR_VOCAB_MAX];
    int tok = TOKEN_SOS, len = 0;
    float conf = 1;
    for (int step = 0; step < LPR_STEPS; step++) {
        matvec(d->attn_h, H, H, h, ah, false);
        float best = -INFINITY;
        for (int t = 0; t < T; t++) {
            float s = 0;
            for (int k = 0; k < H; k++)
                s += d->attn_v[k] * tanhf(pr[t][k] + ah[k]);
            score[t] = s;
            best = fmaxf(best, s);
        }
        float sum = 0;
        for (int t = 0; t < T; t++)
            sum += score[t] = expf(score[t] - best);
        float *ctx = x + H;
        memset(ctx, 0, F * sizeof *ctx);
        for (int t = 0; t < T; t++) {
            const float a = score[t] / sum;
            for (int k = 0; k < F; k++)
                ctx[k] += a * fe[t][k];
        }
        memcpy(x, d->embed + (size_t)tok * H, H * sizeof *x);
        memcpy(g, d->b, sizeof g);
        matvec(d->w_ih, 4 * H, H + F, x, g, true);
        matvec(d->w_hh, 4 * H, H, h, g, true);
        for (int k = 0; k < H; k++) {
            c[k] = sigm(g[H + k]) * c[k] + sigm(g[k]) * tanhf(g[2 * H + k]);
            h[k] = sigm(g[3 * H + k]) * tanhf(c[k]);
        }
        memcpy(hc, h, H * sizeof *hc);
        memcpy(hc + H, ctx, F * sizeof *hc);
        matvec(d->out_w, V, H + F, hc, logits, false);
        int k = 0;
        for (int v = 0; v < V; v++) {
            logits[v] += d->out_b[v];
            if (logits[v] > logits[k])
                k = v;
        }
        float z = 0;
        for (int v = 0; v < V; v++)
            z += expf(logits[v] - logits[k]);
        conf *= 1.0f / z;
        if (k == TOKEN_EOS)
            break;
        tok = k;
        const int gi = k - TOKEN_BASE;
        if (gi < 0 || gi >= GLYPHS)
            continue;
        const size_t gl = strlen(glyph[gi]);
        if (len + gl + 1 > LPR_TEXT_MAX)
            break;
        memcpy(text + len, glyph[gi], gl);
        len += (int)gl;
        text[len] = 0;
        if (glyph_conf && ng < LPR_STEPS)
            glyph_conf[ng] = 1.0f / z;
        if (probs && ng < LPR_STEPS)
            for (int q = 0; q < GLYPHS && TOKEN_BASE + q < V; q++)
                probs[ng][q] = expf(logits[TOKEN_BASE + q] - logits[k]) / z;
        ng++;
    }
    if (glyphs)
        *glyphs = len ? ng : 0;
    return len ? conf : 0;
}

/* --- Formats ----------------------------------------------------------------- */

/* The glyphs of `text` as indices into glyph[]; -1 for one it cannot have. */
static int glyphs_of(const char *text, int *out, int max) {
    int n = 0;
    while (*text && n < max) {
        int len = 0;
        const int g = lpr_model_glyph(MODEL, text, &len);
        if (g < 0)
            return -1;
        text += len;
        out[n++] = g;
    }
    return *text ? -1 : n;
}

static int glyph_index(const char *g) { return lpr_model_glyph(MODEL, g, NULL); }

/* Whether glyphs `g` (n of them) have the shape of a format the model knows,
 * a 0 or an O aside, and each position's kind into `shape` (lpr_model_match()):
 * only such a read has its 0s and Os put where they go. */
static bool shaped(const int *g, int n, char shape[LPR_STEPS]) {
    return n > 0 && n <= LPR_STEPS && lpr_model_match(MODEL, g, n, MODEL->known, true, shape) >= 0;
}

static LprEvidence *evidence_of(LprVote *v, LprVoteSlot *s, bool make, uint64_t now_ms);

/* A zero where a letter goes is the letter O, and an O where a digit goes
 * is a zero: the two are drawn alike, and a read of A123BC77's shape is
 * not thrown out of its format for one of them. Into `out`. */
static void normalise(const char *text, char out[LPR_TEXT_MAX]) {
    int g[LPR_STEPS];
    char t[LPR_STEPS];
    const int n = glyphs_of(text, g, LPR_STEPS);
    if (!shaped(g, n, t)) {
        snprintf(out, LPR_TEXT_MAX, "%s", text);
        return;
    }
    const int o = glyph_index("O"), zero = glyph_index("0");
    size_t len = 0;
    out[0] = 0;
    for (int i = 0; i < n; i++) {
        int k = g[i];
        if (t[i] == 'L' && k == zero)
            k = o;
        else if (t[i] == 'D' && k == o)
            k = zero;
        len += (size_t)snprintf(out + len, LPR_TEXT_MAX - len, "%s", glyph[k]);
    }
}

const char *lpr_how_name(int how) {
    return how == LPR_HOW_CONSENSUS ? "consensus" : how == LPR_HOW_KNOWN ? "known" : "votes";
}

int lpr_format(const char *text) {
    int g[LPR_STEPS];
    const int n = glyphs_of(text, g, LPR_STEPS);
    return n > 0 ? lpr_model_match(MODEL, g, n, MODEL->known, false, NULL) : -1;
}

/* --- Votes ------------------------------------------------------------------- */

void lpr_vote_init(
    LprVote *v, int confirm_reads, float confirm_conf, int max_reads) {
    /* Its evidence's memory is kept for the vehicles to come. */
    float *pool = v->pool;
    const int pool_glyphs = v->pool_glyphs;
    memset(v, 0, sizeof *v);
    v->pool = pool;
    v->pool_glyphs = pool_glyphs;
    v->confirm_reads = confirm_reads > 0 ? confirm_reads : 1;
    v->confirm_conf = confirm_conf;
    v->max_reads = max_reads > 0 ? (max_reads < 80 ? max_reads : 80) : 1;
    v->vote_min = LPR_VOTE_MIN;
    v->glyph_min = LPR_GLYPH_MIN;
    v->confirm_mean = LPR_CONFIRM_MEAN;
}

void lpr_vote_free(LprVote *v) {
    free(v->pool);
    v->pool = NULL;
    v->pool_glyphs = 0;
    for (int i = 0; i < LPR_EV_POOL; i++)
        v->ev[i] = (LprEvidence){0};
}

/* Position i's log-probabilities over the evidence of length index li. */
#define EV_LP(e, li, i) ((e)->lp + ((size_t)(li) * LPR_EV_MAX_LEN + (size_t)(i)) * (size_t)(e)->g)
#define EV_FLOATS(g)    ((size_t)LPR_EV_LENS * LPR_EV_MAX_LEN * (size_t)(g))

/* How long ago `then` was. The scheduler's "now" is when it aims, a read's
 * is its frame's, a little later: a "then" after "now" is no time ago, not
 * an unsigned wrap to centuries -- which would have every vehicle just read
 * taken for gone, expired and re-checked at once. */
static uint64_t ago(uint64_t now_ms, uint64_t then_ms) {
    return now_ms > then_ms ? now_ms - then_ms : 0;
}

static LprVoteSlot *find(const LprVote *v, uint32_t key) {
    for (int i = 0; i < LPR_VOTE_SLOTS; i++)
        if (v->slot[i].key == key)
            return (LprVoteSlot *)&v->slot[i];
    return NULL;
}

/* Vehicle `key`'s slot, a new one if it has none: a free slot, or the one
 * read or seen longest ago -- with vehicles in view kept fresh by
 * lpr_vote_seen(), one that has left. */
static LprVoteSlot *slot_of(LprVote *v, uint32_t key, uint64_t now_ms) {
    LprVoteSlot *s = find(v, key);
    if (s)
        return s;
    s = &v->slot[0];
    for (int i = 0; i < LPR_VOTE_SLOTS; i++) {
        if (!v->slot[i].key) {
            s = &v->slot[i];
            break;
        }
        if (v->slot[i].last_ms < s->last_ms)
            s = &v->slot[i];
    }
    memset(s, 0, sizeof *s);
    s->key = key;
    s->limit = (uint8_t)v->max_reads;
    s->last_ms = now_ms;
    return s;
}

const LprCandidate *lpr_vote_confirmed(const LprVote *v, uint32_t key) {
    const LprVoteSlot *s = key ? find(v, key) : NULL;
    if (!s || !s->confirmed)
        return NULL;
    for (int i = 0; i < LPR_VOTE_TEXTS; i++)
        if (s->cand[i].reads && !strcmp(s->cand[i].text, s->done_text))
            return &s->cand[i];
    return NULL;
}

bool lpr_vote_wants(const LprVote *v, uint32_t key) {
    const LprVoteSlot *s = find(v, key);
    return !s || (!s->confirmed && s->reads < s->limit);
}

static uint64_t area_of(LprRect r) {
    return r.w > 0 && r.h > 0 ? (uint64_t)r.w * (uint64_t)r.h : 0;
}

/* Larger than `was` by a tenth: coming closer. */
static bool grew(LprRect was, LprRect now) {
    return area_of(was) && area_of(now) * 10 > area_of(was) * 11;
}

/* Its centre moved by a tenth of its size, or it grew: not standing. */
static bool moved(LprRect was, LprRect now) {
    if (!area_of(was))
        return true;
    const int dx = (now.x * 2 + now.w) - (was.x * 2 + was.w);
    const int dy = (now.y * 2 + now.h) - (was.y * 2 + was.h);
    return grew(was, now) || abs(dx) * 10 > was.w * 2 || abs(dy) * 10 > was.h * 2;
}

void lpr_vote_aimed(LprVote *v, uint32_t key, LprRect box, uint64_t now_ms) {
    if (!key)
        return;
    LprVoteSlot *s = slot_of(v, key, now_ms);
    s->grew = grew(s->look_box, box);
    if (s->grew && !s->confirmed) {
        const int cap = 3 * v->max_reads < 240 ? 3 * v->max_reads : 240;
        const int more = s->limit + 2 < cap ? s->limit + 2 : cap;
        if (more > s->limit)
            s->limit = (uint8_t)more;
    }
    s->look_box = box;
    s->look_ms = now_ms;
}

bool lpr_vote_pending(const LprVote *v, uint32_t key) {
    const LprVoteSlot *s = key ? find(v, key) : NULL;
    return s && s->reads && !s->confirmed && !s->reported;
}

bool lpr_vote_due(const LprVote *v, uint32_t key, LprRect box, uint64_t now_ms) {
    const LprVoteSlot *s = find(v, key);
    if (!s)
        return true;
    if (s->confirmed || s->reads >= s->limit)
        return false;
    if (s->reads < v->confirm_reads || moved(s->look_box, box))
        return true;
    return ago(now_ms, s->look_ms) >= LPR_IDLE_LOOK_MS;
}

void lpr_vote_recheck(LprVote *v, uint32_t key, LprRect box, uint64_t now_ms) {
    LprVoteSlot *s = key ? find(v, key) : NULL;
    if (!s || !s->done)
        return;
    /* Standing where it was looked at last, and never moved since: the same
     * car, parked. A box that moved even for a frame -- one car leaving at a
     * gate and the next taking its place under the same id -- is read again
     * after LPR_RECHECK_MS, wherever it stands then. */
    if (area_of(box) && area_of(s->look_box) && moved(s->look_box, box))
        s->stirred = true;
    const bool still = area_of(box) && area_of(s->look_box) && !s->stirred;
    const uint32_t wait = still && s->recheck_ms ? s->recheck_ms : LPR_RECHECK_MS;
    if (ago(now_ms, s->done_ms) < wait)
        return;
    s->recheck_ms = still ? (wait * 2 < LPR_RECHECK_MAX_MS ? wait * 2 : LPR_RECHECK_MAX_MS) : LPR_RECHECK_MS;
    s->stirred = false;
    /* a parked car tried before: its reads wait for the camera's own
     * keyframes instead of asking for one each (lpr_vote_quiet) */
    s->quiet = still;
    s->quiet_box = box;
    /* Read again from scratch, as a car that took another's track id is a
     * new vehicle: its looks, its best read, whether it was reported. The
     * texts told of and counted stay, so a parked car is not told of nor
     * counted again under the same plate. */
    s->reads = 0;
    s->limit = (uint8_t)v->max_reads;
    s->confirmed = false;
    s->done = false;
    s->reported = false;
    memset(&s->look_box, 0, sizeof s->look_box);
    s->grew = false;
    memset(s->cand, 0, sizeof s->cand);
    s->found_none = s->blown = s->shapes = s->weak = 0;
    s->plate_h = 0;
    s->best_text[0] = 0;
    s->best_conf = s->best_low = 0;
    s->best_glyphs = 0;
    memset(&s->best_plate, 0, sizeof s->best_plate);
    s->best_ms = s->best_pts_us = 0;
    LprEvidence *e = evidence_of(v, s, false, now_ms);
    if (e)
        memset(e, 0, sizeof *e);
    s->ev = 0;
    s->how = LPR_HOW_VOTES;
    s->how_glyphs = 0;
    memset(s->region_sum, 0, sizeof s->region_sum);
    s->region_n = 0;
}

bool lpr_vote_quiet(LprVote *v, uint32_t key, LprRect box) {
    LprVoteSlot *s = key ? find(v, key) : NULL;
    if (!s || !s->quiet)
        return false;
    if (!area_of(box) || moved(s->quiet_box, box))
        s->quiet = false;
    return s->quiet;
}

void lpr_vote_seen(LprVote *v, uint32_t key, uint64_t now_ms) {
    LprVoteSlot *s = find(v, key);
    if (s && key)
        s->last_ms = now_ms;
}

void lpr_vote_expire(LprVote *v, uint64_t now_ms, uint64_t idle_ms) {
    for (int i = 0; i < LPR_VOTE_SLOTS; i++)
        if (v->slot[i].key && ago(now_ms, v->slot[i].last_ms) >= idle_ms)
            memset(&v->slot[i], 0, sizeof v->slot[i]);
}

static uint8_t pct(float f) {
    const float p = f * 100 + 0.5f;
    return (uint8_t)(p < 0 ? 0 : p > 100 ? 100 : p);
}

/* The vehicle's evidence; with `make`, one from the pool when it has none
 * (the least recently used given to it). NULL without. */
static LprEvidence *evidence_of(LprVote *v, LprVoteSlot *s, bool make, uint64_t now_ms) {
    if (s->ev && v->ev[s->ev - 1].key == s->key) {
        v->ev[s->ev - 1].used_ms = now_ms;
        return &v->ev[s->ev - 1];
    }
    s->ev = 0;
    if (!make)
        return NULL;
    /* The pool, for the model's glyphs: made at the first evidence, and
     * again (every vehicle's dropped) for a model with another alphabet. */
    if (v->pool_glyphs != GLYPHS) {
        float *pool = malloc(LPR_EV_POOL * EV_FLOATS(GLYPHS) * sizeof *pool);
        if (!pool)
            return NULL;
        lpr_vote_free(v);
        v->pool = pool;
        v->pool_glyphs = GLYPHS;
    }
    int at = 0;
    for (int i = 0; i < LPR_EV_POOL; i++) {
        if (!v->ev[i].key) {
            at = i;
            break;
        }
        if (v->ev[i].used_ms < v->ev[at].used_ms)
            at = i;
    }
    LprEvidence *e = &v->ev[at];
    *e = (LprEvidence){.g = v->pool_glyphs};
    e->lp = v->pool + (size_t)at * EV_FLOATS(e->g);
    memset(e->lp, 0, EV_FLOATS(e->g) * sizeof *e->lp);
    v->ev[at].key = s->key;
    v->ev[at].used_ms = now_ms;
    s->ev = (uint8_t)(at + 1);
    return &v->ev[at];
}

static const LprEvidence *evidence_find(const LprVote *v, const LprVoteSlot *s) {
    return s->ev && v->ev[s->ev - 1].key == s->key ? &v->ev[s->ev - 1] : NULL;
}

/* A read's glyph probabilities into the vehicle's evidence, 0 and O merged
 * by the position as normalise() does, for a read of a format's shape. */
static void evidence_add(LprVote *v, LprVoteSlot *s, const char *text,
    const float (*probs)[LPR_GLYPHS_MAX], int n, uint64_t now_ms) {
    int g[LPR_STEPS];
    char t[LPR_STEPS];
    if (!probs || n < LPR_EV_MIN_LEN || n > LPR_EV_MAX_LEN || glyphs_of(text, g, LPR_STEPS) != n)
        return;
    LprEvidence *e = evidence_of(v, s, true, now_ms);
    const int li = n - LPR_EV_MIN_LEN, o = glyph_index("O"), zero = glyph_index("0");
    if (!e || e->n[li] == UINT8_MAX)
        return;
    /* A model without an O or a 0 has nothing to merge. */
    const bool merge = o >= 0 && zero >= 0 && shaped(g, n, t);
    for (int i = 0; i < n; i++) {
        float p[LPR_GLYPHS_MAX];
        memcpy(p, probs[i], sizeof p);
        if (merge && t[i] == 'L') {
            p[o] += p[zero];
            p[zero] = 0;
        } else if (merge && t[i] == 'D') {
            p[zero] += p[o];
            p[o] = 0;
        }
        float *lp = EV_LP(e, li, i);
        for (int q = 0; q < e->g; q++)
            lp[q] += logf(p[q] > 1e-4f ? p[q] : 1e-4f);
    }
    e->n[li]++;
}

/* The length most of the vehicle's reads have; -1 none. */
static int evidence_len(const LprEvidence *e) {
    int best = -1;
    for (int li = 0; e && li < LPR_EV_LENS; li++)
        if (e->n[li] && (best < 0 || e->n[li] > e->n[best]))
            best = li;
    return best;
}

/* Position i's probability of glyph k, over the evidence of length li. */
static float evidence_post(const LprEvidence *e, int li, int i, int k) {
    const float *lp = EV_LP(e, li, i);
    float top = lp[0];
    for (int q = 1; q < e->g; q++)
        top = lp[q] > top ? lp[q] : top;
    float z = 0;
    for (int q = 0; q < e->g; q++)
        z += expf(lp[q] - top);
    return expf(lp[k] - top) / z;
}

/* Each position's most likely glyph (into g) and its probability (post),
 * over the evidence of length index li. */
static void evidence_best(const LprEvidence *e, int li, int g[LPR_EV_MAX_LEN], float post[LPR_EV_MAX_LEN]) {
    const int n = li + LPR_EV_MIN_LEN;
    for (int i = 0; i < n; i++) {
        const float *lp = EV_LP(e, li, i);
        int k = 0;
        for (int q = 1; q < e->g; q++)
            if (lp[q] > lp[k])
                k = q;
        g[i] = k;
        post[i] = evidence_post(e, li, i, k);
    }
}

static void text_of(const int *g, int n, char out[LPR_TEXT_MAX]) {
    size_t len = 0;
    out[0] = 0;
    for (int i = 0; i < n && len < LPR_TEXT_MAX; i++)
        len += (size_t)snprintf(out + len, LPR_TEXT_MAX - len, "%s", glyph[g[i]]);
}

/* How sure the evidence is of `text`: its glyphs' probabilities (into gc)
 * and their product. False when the evidence has no reads of its length. */
static bool evidence_conf(const LprEvidence *e, const char *text, float *conf, float gc[LPR_STEPS],
    int *glyphs) {
    int g[LPR_STEPS];
    const int n = glyphs_of(text, g, LPR_STEPS);
    if (!e || n < LPR_EV_MIN_LEN || n > LPR_EV_MAX_LEN || !e->n[n - LPR_EV_MIN_LEN])
        return false;
    float c = 1;
    for (int i = 0; i < n; i++) {
        const float p = evidence_post(e, n - LPR_EV_MIN_LEN, i, g[i]);
        if (gc)
            gc[i] = p;
        c *= p;
    }
    if (conf)
        *conf = c;
    if (glyphs)
        *glyphs = n;
    return true;
}

int lpr_vote_slot_how(const LprVote *v, uint32_t key) {
    const LprVoteSlot *s = key ? find(v, key) : NULL;
    return s ? s->how : LPR_HOW_VOTES;
}

bool lpr_vote_how_conf(const LprVote *v, uint32_t key, float *conf, float glyph_conf[LPR_STEPS],
    int *glyphs) {
    const LprVoteSlot *s = key ? find(v, key) : NULL;
    if (!s || s->how == LPR_HOW_VOTES || !s->how_glyphs)
        return false;
    if (conf)
        *conf = s->how_conf;
    if (glyph_conf)
        memcpy(glyph_conf, s->how_glyph_conf, sizeof s->how_glyph_conf);
    if (glyphs)
        *glyphs = s->how_glyphs;
    return true;
}

bool lpr_vote_consensus(const LprVote *v, uint32_t key, char text[LPR_TEXT_MAX], float *conf,
    int *reads) {
    const LprVoteSlot *s = key ? find(v, key) : NULL;
    const LprEvidence *e = s ? evidence_find(v, s) : NULL;
    const int li = evidence_len(e);
    if (li < 0)
        return false;
    int g[LPR_EV_MAX_LEN];
    float post[LPR_EV_MAX_LEN], c = 1;
    evidence_best(e, li, g, post);
    for (int i = 0; i < li + LPR_EV_MIN_LEN; i++)
        c *= post[i];
    text_of(g, li + LPR_EV_MIN_LEN, text);
    if (conf)
        *conf = c;
    if (reads)
        *reads = e->n[li];
    return true;
}

/* --- The plates this camera confirmed -------------------------------------------- */

typedef struct {
    char text[LPR_KNOWN_MAX][LPR_TEXT_MAX];
    uint16_t seen[LPR_KNOWN_MAX];
    int64_t first[LPR_KNOWN_MAX], last[LPR_KNOWN_MAX];
    int n;
    bool dirty;
} LprKnown;
static LprKnown K;

/* A plate confirmed (`count`), or only seen again (a known plate's match). */
static void known_note(const char *text, int64_t wall_s, bool count) {
    if (!text || !text[0])
        return;
    int at = -1, oldest = 0;
    for (int i = 0; i < K.n; i++) {
        if (!strcmp(K.text[i], text)) {
            at = i;
            break;
        }
        if (K.last[i] < K.last[oldest])
            oldest = i;
    }
    if (at < 0) {
        if (!count)
            return;
        at = K.n < LPR_KNOWN_MAX ? K.n++ : oldest;
        snprintf(K.text[at], LPR_TEXT_MAX, "%s", text);
        K.seen[at] = 0;
        K.first[at] = wall_s;
    }
    if (count && K.seen[at] < UINT16_MAX)
        K.seen[at]++;
    K.last[at] = wall_s;
    K.dirty = true;
}

void lpr_known_add(const char *text, int64_t wall_s) {
    known_note(text, wall_s, true);
}

int lpr_known_seen(const char *text) {
    for (int i = 0; i < K.n; i++)
        if (!strcmp(K.text[i], text))
            return K.seen[i];
    return 0;
}

void lpr_known_clear(void) {
    memset(&K, 0, sizeof K);
}

bool lpr_known_dirty(void) {
    return K.dirty;
}

bool lpr_known_save(const char *path) {
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f)
        return false;
    bool ok = true;
    for (int i = 0; i < K.n && ok; i++)
        ok = fprintf(f, "%s %u %lld %lld\n", K.text[i], K.seen[i], (long long)K.first[i],
                 (long long)K.last[i]) > 0;
    ok = fclose(f) == 0 && ok;
    if (!ok || rename(tmp, path) != 0) {
        unlink(tmp);
        return false;
    }
    K.dirty = false;
    return true;
}

bool lpr_known_load(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f)
        return false;
    static LprKnown in; /* the reader's thread only */
    memset(&in, 0, sizeof in);
    char line[160];
    bool ok = true;
    while (ok && fgets(line, sizeof line, f)) {
        char t[64];
        unsigned seen;
        long long first, last;
        /* Whatever the model in use reads: a plate another model confirmed
         * is history kept, matched only when its glyphs are this one's
         * (known_match()). */
        ok = strchr(line, '\n') && sscanf(line, "%63s %u %lld %lld", t, &seen, &first, &last) == 4 &&
             strlen(t) < LPR_TEXT_MAX && in.n < LPR_KNOWN_MAX;
        if (!ok)
            break;
        memcpy(in.text[in.n], t, strlen(t) + 1);
        in.seen[in.n] = (uint16_t)(seen < UINT16_MAX ? seen : UINT16_MAX);
        in.first[in.n] = first;
        in.last[in.n] = last;
        in.n++;
    }
    ok = ok && !ferror(f);
    fclose(f);
    if (!ok)
        return false;
    K = in;
    K.dirty = false;
    return true;
}

/* The known plate the vehicle's evidence of length li points to, into
 * `out`; false with none. Only one: two that would do is no answer. */
static bool known_match(const LprEvidence *e, int li, char out[LPR_TEXT_MAX]) {
    const int n = li + LPR_EV_MIN_LEN;
    int best_g[LPR_EV_MAX_LEN];
    float post[LPR_EV_MAX_LEN];
    evidence_best(e, li, best_g, post);
    float best_score = 0;
    for (int i = 0; i < n; i++)
        best_score += EV_LP(e, li, i)[best_g[i]];
    int found = -1;
    float found_score = -INFINITY, second = -INFINITY;
    for (int k = 0; k < K.n; k++) {
        if (K.seen[k] < LPR_KNOWN_SEEN)
            continue;
        int g[LPR_STEPS];
        if (glyphs_of(K.text[k], g, LPR_STEPS) != n)
            continue;
        int diff = 0;
        bool sure_differs = false;
        float score = 0;
        for (int i = 0; i < n; i++) {
            score += EV_LP(e, li, i)[g[i]];
            if (g[i] != best_g[i]) {
                diff++;
                sure_differs |= post[i] >= LPR_KNOWN_SURE;
            }
        }
        if (diff > LPR_KNOWN_DIFF || sure_differs || score < best_score + logf(LPR_KNOWN_RATIO))
            continue;
        if (score > found_score) {
            second = found_score;
            found = k;
            found_score = score;
        } else if (score > second) {
            second = score;
        }
    }
    if (found < 0 || found_score - second < logf(4.0f))
        return false;
    snprintf(out, LPR_TEXT_MAX, "%s", K.text[found]);
    return true;
}

static int confirm(LprVote *v, LprVoteSlot *s, LprCandidate *c, uint64_t now_ms,
    char confirmed[LPR_TEXT_MAX], int ret, int how);

/* When the reads did not agree: their consensus, or a plate this camera
 * knows that they point to. */
static int confirm_more(LprVote *v, LprVoteSlot *s, uint64_t now_ms, char confirmed[LPR_TEXT_MAX], int ret) {
    const LprEvidence *e = evidence_find(v, s);
    const int li = evidence_len(e);
    if (li < 0)
        return ret;
    char text[LPR_TEXT_MAX];
    float conf = 0;
    int reads = 0, how = -1;
    lpr_vote_consensus(v, s->key, text, &conf, &reads);
    if (reads >= LPR_CONSENSUS_READS && reads >= v->confirm_reads && conf >= v->confirm_conf &&
            lpr_format(text) >= 0)
        how = LPR_HOW_CONSENSUS;
    else if (known_match(e, li, text))
        how = LPR_HOW_KNOWN;
    if (how < 0)
        return ret;
    /* Its confidence and its glyphs', as the combined reads have them. */
    int glyphs = 0;
    evidence_conf(e, text, &conf, s->how_glyph_conf, &glyphs);
    s->how_conf = conf;
    s->how_glyphs = (uint8_t)glyphs;
    /* The text's candidate: no read agreed on it whole, so it lists the
     * read that decided, as one. */
    LprCandidate *c = NULL, *weakest = &s->cand[0];
    for (int i = 0; i < LPR_VOTE_TEXTS; i++) {
        if (s->cand[i].reads && !strcmp(s->cand[i].text, text)) {
            c = &s->cand[i];
            break;
        }
        if (s->cand[i].weight < weakest->weight)
            weakest = &s->cand[i];
    }
    if (!c) {
        c = weakest;
        memset(c, 0, sizeof *c);
        snprintf(c->text, sizeof c->text, "%s", text);
        c->reads = 1;
        c->at_ms[0] = now_ms;
        c->conf[0] = pct(conf);
    }
    return confirm(v, s, c, now_ms, confirmed, ret, how);
}

int lpr_vote_read(LprVote *v, uint32_t key, const LprLookInfo *look,
    uint64_t now_ms, char confirmed[LPR_TEXT_MAX]) {
    if (!key || !look)
        return 0;
    LprVoteSlot *s = slot_of(v, key, now_ms);
    s->last_ms = now_ms;
    if (s->confirmed)
        return 0;
    /* Every look counts towards giving up: a vehicle seen side on would
     * otherwise be looked at for ever. */
    if (s->reads < UINT8_MAX)
        s->reads++;
    if (s->reads >= s->limit && !s->done) {
        s->done = true;
        s->done_ms = now_ms;
    }
    if (look->plate.h > s->plate_h)
        s->plate_h = (uint16_t)(look->plate.h < UINT16_MAX ? look->plate.h : UINT16_MAX);
    switch (look->look) {
    case LPR_LOOK_NOPLATE:
        s->found_none += s->found_none < UINT8_MAX;
        return 0;
    case LPR_LOOK_BLOWN:
        s->blown += s->blown < UINT8_MAX;
        return 0;
    case LPR_LOOK_SHAPE:
        s->shapes += s->shapes < UINT8_MAX;
        return 0;
    case LPR_LOOK_READ:
        break;
    }
    char norm[LPR_TEXT_MAX];
    normalise(look->text ? look->text : "", norm);
    const char *text = norm;
    /* A plate too small to trust gives no evidence either: nothing it says
     * may confirm a plate. */
    const bool small = look->plate.h > 0 && look->plate.h < LPR_SMALL_PLATE;
    if (text[0] && !small)
        evidence_add(v, s, text, look->probs, look->glyphs, now_ms);
    /* The country is the plate's look, not its text: every read of one big
     * enough to trust says what it is, voted or not. */
    if (text[0] && !small && look->region && s->region_n < UINT8_MAX) {
        for (int k = 0; k < MODEL->regions; k++)
            s->region_sum[k] += look->region[k];
        s->region_n++;
    }
    if (!text[0]) {
        s->found_none += s->found_none < UINT8_MAX;
        return 0;
    }
    const float conf = look->conf;
    int ret = 0;
    /* The best read so far: what is said of the vehicle if it never
     * confirms. */
    if (conf > s->best_conf || !s->best_text[0]) {
        snprintf(s->best_text, sizeof s->best_text, "%s", text);
        s->best_conf = conf;
        s->best_low = look->low;
        s->best_glyphs = (uint8_t)(look->glyphs < LPR_STEPS ? look->glyphs : LPR_STEPS);
        for (int g = 0; g < s->best_glyphs; g++)
            s->best_glyph_conf[g] = look->glyph_conf ? pct(look->glyph_conf[g]) : pct(conf);
        s->best_plate = look->plate;
        s->best_ms = now_ms;
        s->best_pts_us = look->pts_us;
        ret |= LPR_VOTE_BEST;
    }
    /* Too unsure to count, or of a plate too small to trust: a look, not a
     * vote. */
    if (conf < v->vote_min || look->low < v->glyph_min ||
            (look->plate.h > 0 && look->plate.h < LPR_SMALL_PLATE)) {
        s->weak += s->weak < UINT8_MAX;
        return small ? ret : confirm_more(v, s, now_ms, confirmed, ret);
    }
    const bool known = lpr_format(text) >= 0;
    const float w = known ? conf : conf * 0.5f;
    LprCandidate *c = NULL, *weakest = &s->cand[0];
    for (int i = 0; i < LPR_VOTE_TEXTS; i++) {
        if (s->cand[i].reads && !strcmp(s->cand[i].text, text)) {
            c = &s->cand[i];
            break;
        }
        if (s->cand[i].weight < weakest->weight)
            weakest = &s->cand[i];
    }
    if (!c) {
        c = weakest;
        memset(c, 0, sizeof *c);
        snprintf(c->text, sizeof c->text, "%s", text);
    }
    c->weight += w;
    {
        /* Past the slots, the newest takes the last one: it may be the read
         * that decides. */
        const int slot = c->reads < LPR_AGREE_MAX ? c->reads : LPR_AGREE_MAX - 1;
        c->at_ms[slot] = now_ms;
        c->conf[slot] = pct(conf);
    }
    if (c->reads < UINT8_MAX)
        c->reads++;
    /* A text of no known format takes twice the votes, at half weight, and
     * is never taken on one confident read; agreeing votes must also be
     * sure enough on average -- the same weight either way. */
    const int need = known ? v->confirm_reads : 2 * v->confirm_reads;
    const float weight = v->confirm_reads * v->confirm_mean;
    const bool one = known && conf >= v->confirm_conf;
    if (!one && (c->reads < need || c->weight < weight))
        return confirm_more(v, s, now_ms, confirmed, ret);
    /* The leader must also lead: a second text as heavy means no answer. */
    for (int i = 0; i < LPR_VOTE_TEXTS; i++)
        if (&s->cand[i] != c && s->cand[i].weight >= c->weight)
            return confirm_more(v, s, now_ms, confirmed, ret);
    return confirm(v, s, c, now_ms, confirmed, ret, LPR_HOW_VOTES);
}

static int confirm(LprVote *v, LprVoteSlot *s, LprCandidate *c, uint64_t now_ms,
    char confirmed[LPR_TEXT_MAX], int ret, int how) {
    (void)v;
    s->how = (uint8_t)how;
    if (how == LPR_HOW_VOTES)
        s->how_glyphs = 0;
    s->confirmed = true;
    s->done = true;
    s->done_ms = now_ms;
    if (strcmp(s->counted_text, c->text)) {
        snprintf(s->counted_text, sizeof s->counted_text, "%s", c->text);
        lpr_outcome_add(LPR_OUT_READ, now_ms);
    }
    s->reported = true;
    /* A re-check that found the plate it had: the same car. A plate that
     * was reported unconfirmed is not that: its confirmation is news. */
    if (s->done_text[0] && !strcmp(s->done_text, c->text))
        return ret & ~LPR_VOTE_BEST;
    /* A plate newly reported counts towards being known; a known plate
     * matched again is only seen again -- else a car would make itself
     * known. */
    known_note(c->text, (int64_t)time(NULL), how != LPR_HOW_KNOWN);
    snprintf(s->done_text, sizeof s->done_text, "%s", c->text);
    snprintf(confirmed, LPR_TEXT_MAX, "%s", c->text);
    return LPR_VOTE_CONFIRMED;
}

bool lpr_vote_add(LprVote *v, uint32_t key, const char *text, float conf,
    uint64_t now_ms, char confirmed[LPR_TEXT_MAX]) {
    const LprLookInfo look = {
        .look = text && text[0] ? LPR_LOOK_READ : LPR_LOOK_NOPLATE,
        .text = text,
        .conf = conf,
        .low = conf, /* no glyphs given: each as sure as the whole */
    };
    return lpr_vote_read(v, key, &look, now_ms, confirmed) & LPR_VOTE_CONFIRMED;
}

bool lpr_vote_region(const LprVote *v, uint32_t key, const char *text, char code[LPR_REGION_CODE],
    uint8_t *conf) {
    code[0] = 0;
    *conf = 0;
    for (int i = 0; i < LPR_VOTE_SLOTS; i++)
        if (key && v->slot[i].key == key)
            return lpr_region_pick(MODEL, v->slot[i].region_sum, v->slot[i].region_n, text, code,
                conf);
    return false;
}

/* How a vehicle that never confirmed ended, from what its looks found. */
/* Whether its best read is worth reporting, unconfirmed. */
static bool worth_telling(const LprVoteSlot *s) {
    return s->best_text[0] && s->best_conf >= LPR_UNCONFIRMED_MIN;
}

static enum LprOutcome ended(const LprVoteSlot *s) {
    if (worth_telling(s))
        return s->plate_h && s->plate_h < LPR_SMALL_PLATE ? LPR_OUT_SMALL : LPR_OUT_UNCONFIRMED;
    if (s->blown && s->blown >= s->weak)
        return LPR_OUT_BLOWN;
    if (s->plate_h && s->plate_h < LPR_SMALL_PLATE)
        return LPR_OUT_SMALL;
    if (s->weak)
        return LPR_OUT_UNREADABLE;
    return LPR_OUT_NOPLATE;
}

bool lpr_vote_take_unconfirmed(LprVote *v, uint64_t now_ms, LprUnconfirmed *out) {
    for (int i = 0; i < LPR_VOTE_SLOTS; i++) {
        LprVoteSlot *s = &v->slot[i];
        if (!s->key || s->reported || s->confirmed || !s->reads)
            continue;
        if (!s->done && ago(now_ms, s->last_ms) < LPR_LEAVE_MS)
            continue;
        s->reported = true;
        const enum LprOutcome o = ended(s);
        if (!worth_telling(s)) {
            /* nothing to say but how it ended: once, however often a
             * parked vehicle is re-checked */
            if (!s->counted) {
                s->counted = true;
                lpr_outcome_add(o, now_ms);
            }
            continue;
        }
        /* What it says: its reads combined, when two or more were, else its
         * best -- chosen first, so the checks below are of what is said. */
        {
            char ctext[LPR_TEXT_MAX];
            float cconf = 0, gc[LPR_STEPS];
            int creads = 0, glyphs = 0;
            const LprEvidence *e = evidence_find(v, s);
            if (lpr_vote_consensus(v, s->key, ctext, &cconf, &creads) && creads >= 2 &&
                    strcmp(ctext, s->best_text) && evidence_conf(e, ctext, &cconf, gc, &glyphs)) {
                snprintf(s->best_text, sizeof s->best_text, "%s", ctext);
                s->best_conf = cconf;
                s->best_glyphs = (uint8_t)glyphs;
                s->best_low = 1;
                for (int g = 0; g < glyphs; g++) {
                    s->best_glyph_conf[g] = pct(gc[g]);
                    s->best_low = gc[g] < s->best_low ? gc[g] : s->best_low;
                }
            }
        }
        /* Told of already, under this text: a re-check of the same car. */
        if (!strcmp(s->unconf_text, s->best_text) || !strcmp(s->done_text, s->best_text))
            continue;
        snprintf(s->unconf_text, sizeof s->unconf_text, "%s", s->best_text);
        if (strcmp(s->counted_text, s->best_text)) {
            snprintf(s->counted_text, sizeof s->counted_text, "%s", s->best_text);
            lpr_outcome_add(o, now_ms);
        }
        memset(out, 0, sizeof *out);
        out->key = s->key;
        out->outcome = o;
        out->pts_us = s->best_pts_us;
        memcpy(out->region_sum, s->region_sum, sizeof out->region_sum);
        out->region_n = s->region_n;
        snprintf(out->text, sizeof out->text, "%s", s->best_text);
        out->conf = s->best_conf;
        out->low = s->best_low;
        out->glyphs = s->best_glyphs;
        memcpy(out->glyph_conf, s->best_glyph_conf, sizeof out->glyph_conf);
        out->plate = s->best_plate;
        out->at_ms = s->best_ms;
        out->looks = s->reads;
        out->plate_h = s->plate_h;
        for (int k = 0; k < LPR_VOTE_TEXTS; k++)
            if (s->cand[k].reads && !strcmp(s->cand[k].text, s->best_text))
                out->cand = s->cand[k];
        if (!out->cand.reads) {
            /* Too unsure for a vote: the best read alone. */
            snprintf(out->cand.text, sizeof out->cand.text, "%s", s->best_text);
            out->cand.reads = 1;
            out->cand.at_ms[0] = s->best_ms;
            out->cand.conf[0] = pct(s->best_conf);
        }
        return true;
    }
    return false;
}

bool lpr_plate_shape_ok(const LprPlate *p) {
    const float lo = p->w < p->h ? p->w : p->h, hi = p->w < p->h ? p->h : p->w;
    if (lo < 3 || hi < 8)
        return false;
    const float r = hi / lo;
    return r >= 1.3f && r <= 7.0f;
}

bool lpr_try_counts(const LprTry *t, float vote_min, float glyph_min) {
    return t->text && t->conf >= vote_min && t->low >= glyph_min && t->h >= LPR_SMALL_PLATE;
}

int lpr_try_reads(int n, bool (*read)(void *ctx, int k, LprTry *t), void *ctx,
    float vote_min, float glyph_min, LprTry tries[LPR_READ_TRIES], int *done) {
    int best = -1;
    *done = 0;
    for (int k = 0; k < n && k < LPR_READ_TRIES; k++) {
        if (!read(ctx, k, &tries[k]))
            return -1;
        *done = k + 1;
        if (lpr_try_counts(&tries[k], vote_min, glyph_min))
            return k;
        /* Not blown beats blown; then the surer. */
        if (best < 0 || tries[best].blown > tries[k].blown ||
                (tries[best].blown == tries[k].blown && tries[k].conf > tries[best].conf))
            best = k;
    }
    return best;
}

bool lpr_crop_blown(const uint8_t crop[LPR_CROP_H * LPR_CROP_W * 3], float *saturated) {
    int bright = 0, dark = 0;
    for (int i = 0; i < LPR_CROP_H * LPR_CROP_W; i++) {
        bright += crop[i * 3] >= 250;
        dark += crop[i * 3] < 100;
    }
    const float px = LPR_CROP_H * LPR_CROP_W;
    if (saturated)
        *saturated = bright / px;
    return bright / px > LPR_BLOWN && dark / px < LPR_BLOWN_DARK;
}

/* --- How vehicles ended --------------------------------------------------------- */

/* A minute a bucket for the last hour: counts by outcome. `minute` is the
 * clock's minute plus one, so 0 is a bucket never used. */
#define OUT_MINUTES 60
static pthread_mutex_t out_mu = PTHREAD_MUTEX_INITIALIZER;
static struct {
    uint64_t minute;
    uint16_t n[LPR_OUTCOMES];
} out_bucket[OUT_MINUTES];

void lpr_outcome_add(enum LprOutcome o, uint64_t now_ms) {
    if ((int)o < 0 || o >= LPR_OUTCOMES)
        return;
    const uint64_t m = now_ms / 60000 + 1;
    pthread_mutex_lock(&out_mu);
    if (out_bucket[m % OUT_MINUTES].minute != m) {
        memset(&out_bucket[m % OUT_MINUTES], 0, sizeof out_bucket[0]);
        out_bucket[m % OUT_MINUTES].minute = m;
    }
    if (out_bucket[m % OUT_MINUTES].n[o] < UINT16_MAX)
        out_bucket[m % OUT_MINUTES].n[o]++;
    pthread_mutex_unlock(&out_mu);
}

void lpr_outcomes_clear(void) {
    pthread_mutex_lock(&out_mu);
    memset(out_bucket, 0, sizeof out_bucket);
    pthread_mutex_unlock(&out_mu);
}

size_t lpr_outcomes_json(char *out, size_t cap, uint64_t now_ms) {
    static const char *const name[LPR_OUTCOMES] = {
        "read", "unconfirmed", "blownOut", "tooSmall", "noPlate", "unreadable"};
    unsigned sum[LPR_OUTCOMES] = {0};
    const uint64_t m = now_ms / 60000 + 1;
    pthread_mutex_lock(&out_mu);
    for (int i = 0; i < OUT_MINUTES; i++)
        if (out_bucket[i].minute && out_bucket[i].minute + OUT_MINUTES > m &&
                out_bucket[i].minute <= m)
            for (int o = 0; o < LPR_OUTCOMES; o++)
                sum[o] += out_bucket[i].n[o];
    pthread_mutex_unlock(&out_mu);
    size_t len = 0;
    int n = snprintf(out, cap, "{\"minutes\":%d", OUT_MINUTES);
    if (n < 0 || (size_t)n >= cap)
        return 0;
    len = (size_t)n;
    for (int o = 0; o < LPR_OUTCOMES; o++) {
        n = snprintf(out + len, cap - len, ",\"%s\":%u", name[o], sum[o]);
        if (n < 0 || (size_t)n >= cap - len)
            return 0;
        len += (size_t)n;
    }
    n = snprintf(out + len, cap - len, "}");
    if (n < 0 || (size_t)n >= cap - len)
        return 0;
    return len + (size_t)n;
}

/* --- Where to look next ------------------------------------------------------ */

#define AIM_AHEAD_MS     300 /* the port shows an aimed frame ~280 ms on */
#define VEHICLE_PAD      0.25f
#define FALLBACK_PAD     0.10f
#define FALLBACK_GAP_MS  400 /* at most 2.5 fallback looks a second */
#define FALLBACK_QUIET   10  /* object frames without motion: a new scene */
#define VOTE_IDLE_MS     10000

void lpr_sched_init(LprSched *s, int min_w, bool fallback, int confirm_reads,
    float confirm_conf, int max_reads) {
    float *pool = s->vote.pool;
    const int pool_glyphs = s->vote.pool_glyphs;
    memset(s, 0, sizeof *s);
    s->vote.pool = pool;
    s->vote.pool_glyphs = pool_glyphs;
    if (confirm_reads < 1)
        confirm_reads = 1;
    /* A text of no known format takes twice the reads (lpr_vote_add), and
     * some looks find nothing. */
    if (max_reads <= 0 || max_reads < 2 * confirm_reads + 2)
        max_reads = 2 * confirm_reads + 4;
    lpr_vote_init(&s->vote, confirm_reads, confirm_conf, max_reads);
    s->min_w = min_w;
    s->fallback = fallback;
    s->fallback_key = LPR_FALLBACK_KEY;
}

bool lpr_sched_fresh(LprSched *s, const char *text, uint64_t now_ms) {
    return lpr_sched_fresh_as(s, text, now_ms, false);
}

bool lpr_sched_fresh_as(LprSched *s, const char *text, uint64_t now_ms, bool unconfirmed) {
    int oldest = 0;
    for (int i = 0; i < LPR_RECENT; i++) {
        if (s->recent[i].text[0] && !strcmp(s->recent[i].text, text) &&
                ago(now_ms, s->recent[i].ms) < LPR_REPEAT_MS) {
            /* the confirmation of a plate reported as a guess is news */
            if (s->recent[i].unconfirmed && !unconfirmed) {
                s->recent[i].unconfirmed = false;
                s->recent[i].ms = now_ms;
                return true;
            }
            return false;
        }
        if (s->recent[i].ms < s->recent[oldest].ms)
            oldest = i;
    }
    snprintf(s->recent[oldest].text, sizeof s->recent[oldest].text, "%s", text);
    s->recent[oldest].ms = now_ms;
    s->recent[oldest].unconfirmed = unconfirmed;
    return true;
}

LprRect lpr_frame_rect(
    LprRect r, float pad, int aw, int ah, int main_w, int main_h) {
    float w = r.w * (1 + 2 * pad), h = r.h * (1 + 2 * pad);
    const float cx = r.x + r.w * 0.5f, cy = r.y + r.h * 0.5f;
    if (w * ah > h * aw)
        h = w * ah / aw;
    else
        w = h * aw / ah;
    if (w > main_w) {
        w = (float)main_w;
        h = fminf(h, w * ah / aw);
    }
    if (h > main_h) {
        h = (float)main_h;
        w = fminf(w, h * aw / ah);
    }
    float x = cx - w / 2, y = cy - h / 2;
    x = fminf(fmaxf(x, 0), main_w - w);
    y = fminf(fmaxf(y, 0), main_h - h);
    return (LprRect){(int)lrintf(x), (int)lrintf(y), (int)lrintf(w),
        (int)lrintf(h)};
}

static bool touches(const AnalyticsRect *a, const AnalyticsRect *b) {
    return a->x < b->x + b->w && b->x < a->x + a->w && a->y < b->y + b->h &&
           b->y < a->y + a->h;
}

static bool in_motion(const AnalyticsRect *r, const AnalyticsEvent *motion) {
    if (!motion)
        return true; /* no motion source: every unread vehicle is a candidate */
    if (!motion->active)
        return false;
    for (int i = 0; i < motion->count; i++)
        if (touches(r, &motion->rect[i]))
            return true;
    return false;
}

static int reads_of(const LprVote *v, uint32_t key) {
    for (int i = 0; i < LPR_VOTE_SLOTS; i++)
        if (v->slot[i].key == key)
            return v->slot[i].reads;
    return 0;
}

/* Where a vehicle will be by the time the port shows it, from where the same
 * track was last time; and remembers where it is now. */
static LprRect ahead(LprSched *s, const AnalyticsRect *r, uint64_t now_ms) {
    LprRect at = {r->x, r->y, r->w, r->h};
    int slot = -1, oldest = 0;
    for (int i = 0; i < LPR_VOTE_SLOTS; i++) {
        if (s->seen[i].id == r->id) {
            slot = i;
            break;
        }
        if (s->seen[i].ms < s->seen[oldest].ms)
            oldest = i;
    }
    LprRect moved = at;
    if (slot >= 0 && now_ms > s->seen[slot].ms &&
            now_ms - s->seen[slot].ms < 1000) {
        const float k = (float)AIM_AHEAD_MS / (float)(now_ms - s->seen[slot].ms);
        moved.x += (int)lrintf((at.x - s->seen[slot].r.x) * k);
        moved.y += (int)lrintf((at.y - s->seen[slot].r.y) * k);
    }
    if (slot < 0)
        slot = oldest;
    s->seen[slot].id = r->id;
    s->seen[slot].r = at;
    s->seen[slot].ms = now_ms;
    /* Both where it is and where it is going: the port shows it a frame or
     * two later, at a time this cannot know exactly. */
    const int x0 = at.x < moved.x ? at.x : moved.x;
    const int y0 = at.y < moved.y ? at.y : moved.y;
    const int x1 = at.x > moved.x ? at.x + at.w : moved.x + moved.w;
    const int y1 = at.y > moved.y ? at.y + at.h : moved.y + moved.h;
    return (LprRect){x0, y0, x1 - x0, y1 - y0};
}

/* lpr_schedule(), and with `aim` NULL lpr_schedule_due(): the same
 * bookkeeping, nothing aimed at. */
static bool schedule(LprSched *s, const AnalyticsEvent *objects,
    const AnalyticsEvent *motion, int main_w, int main_h, uint64_t now_ms,
    LprAim *aim) {
    lpr_vote_expire(&s->vote, now_ms, VOTE_IDLE_MS);
    const AnalyticsRect *best = NULL;
    int best_reads = 0;
    bool vehicle_here = false, all_quiet = true;
    LprRect best_ahead = {0};
    for (int i = 0; objects && objects->active && i < objects->count; i++) {
        const AnalyticsRect *r = &objects->rect[i];
        if (r->cls != ACLASS_VEHICLE || !r->id)
            continue;
        const LprRect a = ahead(s, r, now_ms);
        lpr_vote_seen(&s->vote, r->id, now_ms);
        lpr_vote_recheck(&s->vote, r->id, (LprRect){r->x, r->y, r->w, r->h}, now_ms);
        vehicle_here |= in_motion(r, motion);
        if (r->w < s->min_w ||
                !lpr_vote_due(&s->vote, r->id, (LprRect){r->x, r->y, r->w, r->h}, now_ms) ||
                !in_motion(r, motion))
            continue;
        all_quiet &= lpr_vote_quiet(&s->vote, r->id, (LprRect){r->x, r->y, r->w, r->h});
        /* The least read first, so two cars share the port; of those, the
         * larger, whose plate reads best. */
        const int reads = reads_of(&s->vote, r->id);
        if (!best || reads < best_reads ||
                (reads == best_reads && r->w * r->h > best->w * best->h)) {
            best = r;
            best_reads = reads;
            best_ahead = a;
        }
    }
    s->due_quiet = best && all_quiet;
    if (best && !aim)
        return true;
    if (best) {
        lpr_vote_aimed(&s->vote, best->id, (LprRect){best->x, best->y, best->w, best->h}, now_ms);
        aim->vehicle = (LprRect){best->x, best->y, best->w, best->h};
        aim->roi = lpr_frame_rect(
            best_ahead, VEHICLE_PAD, LPR_ROI_W, LPR_ROI_H, main_w, main_h);
        aim->key = best->id;
        aim->fallback = false;
        return true;
    }

    /* Motion no vehicle accounts for: a gate camera sees a bumper, which
     * object detection may never call a car. */
    const bool moving = motion && motion->active && motion->count > 0;
    s->moving_frames = moving && !vehicle_here ? s->moving_frames + 1 : 0;
    s->quiet_frames = moving ? 0 : s->quiet_frames + 1;
    if (s->quiet_frames == FALLBACK_QUIET) {
        /* The scene emptied: whatever stands there next is a new plate. */
        s->fallback_key =
            LPR_FALLBACK_KEY + ((s->fallback_key + 1 - LPR_FALLBACK_KEY) & 0xffff);
    }
    lpr_vote_recheck(&s->vote, s->fallback_key, (LprRect){0}, now_ms);
    if (!aim)
        return s->fallback && s->moving_frames >= 2 &&
               now_ms - s->last_fallback_ms >= FALLBACK_GAP_MS &&
               lpr_vote_wants(&s->vote, s->fallback_key);
    if (!s->fallback || s->moving_frames < 2 ||
            now_ms - s->last_fallback_ms < FALLBACK_GAP_MS ||
            !lpr_vote_wants(&s->vote, s->fallback_key))
        return false;
    int x0 = main_w, y0 = main_h, x1 = 0, y1 = 0;
    for (int i = 0; i < motion->count; i++) {
        const AnalyticsRect *r = &motion->rect[i];
        x0 = r->x < x0 ? r->x : x0;
        y0 = r->y < y0 ? r->y : y0;
        x1 = r->x + r->w > x1 ? r->x + r->w : x1;
        y1 = r->y + r->h > y1 ? r->y + r->h : y1;
    }
    if (x1 <= x0 || y1 <= y0)
        return false;
    aim->vehicle = (LprRect){x0, y0, x1 - x0, y1 - y0};
    aim->roi = lpr_frame_rect(
        aim->vehicle, FALLBACK_PAD, LPR_ROI_W, LPR_ROI_H, main_w, main_h);
    aim->key = s->fallback_key;
    aim->fallback = true;
    s->last_fallback_ms = now_ms;
    return true;
}

bool lpr_schedule(LprSched *s, const AnalyticsEvent *objects,
    const AnalyticsEvent *motion, int main_w, int main_h, uint64_t now_ms,
    LprAim *aim) {
    return aim && schedule(s, objects, motion, main_w, main_h, now_ms, aim);
}

bool lpr_schedule_due(LprSched *s, const AnalyticsEvent *objects,
    const AnalyticsEvent *motion, int main_w, int main_h, uint64_t now_ms) {
    return schedule(s, objects, motion, main_w, main_h, now_ms, NULL);
}

/* --- Evidence pictures ------------------------------------------------------- */

static void dot(uint8_t *y, int stride, int w, int h, int x0, int y0,
    uint8_t v, int thick) {
    for (int dy = 0; dy < thick; dy++)
        for (int dx = 0; dx < thick; dx++) {
            const int x = x0 + dx - thick / 2, yy = y0 + dy - thick / 2;
            if (x >= 0 && x < w && yy >= 0 && yy < h)
                y[(size_t)yy * stride + x] = v;
        }
}

void lpr_draw_quad(uint8_t *y, int stride, int w, int h, const float quad[8],
    uint8_t value, int thick) {
    for (int i = 0; i < 4; i++) {
        const float ax = quad[i * 2], ay = quad[i * 2 + 1];
        const float bx = quad[(i + 1) % 4 * 2], by = quad[(i + 1) % 4 * 2 + 1];
        const int n = (int)fmaxf(fabsf(bx - ax), fabsf(by - ay)) + 1;
        if (n > 8192)
            continue; /* nothing a picture of this size can show */
        for (int k = 0; k <= n; k++) {
            const float t = (float)k / (float)n;
            dot(y, stride, w, h, (int)lrintf(ax + (bx - ax) * t),
                (int)lrintf(ay + (by - ay) * t), value, thick);
        }
    }
}
