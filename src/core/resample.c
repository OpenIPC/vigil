/* SPDX-License-Identifier: GPL-3.0-or-later */
/* resample.c — polyphase resampling of 16-bit PCM (see resample.h).
 *
 * Output sample n is at position n*M in the input upsampled by L: input
 * sample k = n*M / L, phase p = n*M % L, and
 *   y = sum_j h[p + j*L] * x[k - j],  j = 0 .. T - 1,
 * h the prototype low-pass at the upsampled rate (L * T taps, gain L).
 * T is RESAMPLE_TAPS up; down by a factor M/L above 1 it is that many times
 * longer (at most RESAMPLE_TAPS_MAX): the cut-off is then the output's
 * Nyquist frequency at the input's rate, and 24 taps there leave the band
 * above it half through (48 kHz to an 8 kHz line out: 5 kHz came out
 * 13 dB down, folded to 3 kHz; 144 taps stop it). The last T-1 input
 * samples are kept between calls. The same rate in and out is a copy. */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "resample.h"

#define T_MAX    RESAMPLE_TAPS_MAX
#define L_MAX    1024
#define CUTOFF   0.90           /* of the lower rate's Nyquist frequency */
#define BETA     7.0            /* Kaiser: about 70 dB down in the stop band */
#define PI       3.14159265358979323846

struct resampler {
    unsigned L, M, in_ch, out_ch;
    unsigned T;                 /* taps a phase */
    float   *h;                 /* L phases of T taps, phase-major: h[p*T + j] */
    float    hist[2][T_MAX - 1];    /* the last input samples, oldest first */
    unsigned long long rel;     /* the next output's position, L units past the first new input */
    float   *w;                 /* hist + a block, per channel */
    size_t   w_cap;
};

static unsigned gcd(unsigned a, unsigned b)
{
    while (b) {
        unsigned t = a % b;
        a = b;
        b = t;
    }
    return a;
}

static double bessel_i0(double x)
{
    double sum = 1, term = 1;
    for (int k = 1; k < 30; ++k) {
        term *= (x / (2 * k)) * (x / (2 * k));
        sum += term;
    }
    return sum;
}

resampler_t *resample_new(unsigned in_rate, unsigned out_rate, unsigned in_ch, unsigned out_ch)
{
    if (!in_rate || !out_rate || in_ch < 1 || in_ch > 2 || out_ch < 1 || out_ch > 2) return NULL;
    unsigned g = gcd(in_rate, out_rate);
    resampler_t *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->L = out_rate / g;
    r->M = in_rate / g;
    r->in_ch = in_ch;
    r->out_ch = out_ch;
    if (r->L > L_MAX || r->M > 64 * L_MAX) {
        free(r);
        return NULL;
    }
    unsigned down = (r->M + r->L - 1) / r->L;
    r->T = RESAMPLE_TAPS * (down < 1 ? 1 : down);
    if (r->T > T_MAX) r->T = T_MAX;
    const unsigned T = r->T;
    size_t n = (size_t)r->L * T;
    r->h = malloc(n * sizeof *r->h);
    if (!r->h) {
        free(r);
        return NULL;
    }
    /* Cut-off in cycles per upsampled sample. */
    double fc = CUTOFF * 0.5 * (in_rate < out_rate ? in_rate : out_rate) / ((double)in_rate * r->L);
    double c = (double)(n - 1) / 2, i0b = bessel_i0(BETA);
    for (size_t k = 0; k < n; ++k) {
        double x = (double)k - c;
        double s = x == 0 ? 2 * fc : sin(2 * PI * fc * x) / (PI * x);
        double t = 2 * x / (double)(n - 1);
        double win = bessel_i0(BETA * sqrt(1 - t * t > 0 ? 1 - t * t : 0)) / i0b;
        unsigned p = (unsigned)(k % r->L), j = (unsigned)(k / r->L);
        r->h[(size_t)p * T + j] = (float)(s * win * r->L);
    }
    return r;
}

void resample_free(resampler_t *r)
{
    if (!r) return;
    free(r->h);
    free(r->w);
    free(r);
}

size_t resample_out_max(const resampler_t *r, size_t n)
{
    return (size_t)(((unsigned long long)n * r->L + r->M - 1) / r->M) + 1;
}

static int16_t clip(float v)
{
    return v > 32767.f ? 32767 : v < -32768.f ? -32768 : (int16_t)lrintf(v);
}

size_t resample_run(resampler_t *r, const int16_t *in, size_t n, int16_t *out, size_t cap)
{
    const unsigned T = r->T;
    if (r->L == 1 && r->M == 1) {
        /* The same rate (Opus at 48 kHz): only the channels change. */
        size_t got = n < cap ? n : cap;
        for (size_t i = 0; i < got; ++i) {
            int a = in[i * r->in_ch], b = r->in_ch == 2 ? in[i * 2 + 1] : a;
            if (r->out_ch == 1) {
                out[i] = (int16_t)((a + b) / 2);
            } else {
                out[2 * i] = (int16_t)a;
                out[2 * i + 1] = (int16_t)b;
            }
        }
        return got;
    }
    size_t need = (T - 1 + n) * r->in_ch;
    if (need > r->w_cap) {
        float *w = realloc(r->w, need * sizeof *w);
        if (!w) return 0;
        r->w = w;
        r->w_cap = need;
    }
    size_t stride = T - 1 + n;
    for (unsigned c = 0; c < r->in_ch; ++c) {
        float *w = r->w + c * stride;
        memcpy(w, r->hist[c], (T - 1) * sizeof *w);
        for (size_t i = 0; i < n; ++i) w[T - 1 + i] = in[i * r->in_ch + c];
    }
    size_t got = 0;
    unsigned long long end = (unsigned long long)n * r->L;
    while (r->rel < end && got < cap) {
        size_t k = (size_t)(r->rel / r->L) + T - 1;
        const float *h = r->h + (size_t)(r->rel % r->L) * T;
        float y[2] = { 0, 0 };
        for (unsigned c = 0; c < r->in_ch; ++c) {
            const float *x = r->w + c * stride + k;
            float acc = 0;
            for (unsigned j = 0; j < T; ++j) acc += h[j] * x[-(ptrdiff_t)j];
            y[c] = acc;
        }
        if (r->out_ch == 1) {
            out[got] = clip(r->in_ch == 2 ? (y[0] + y[1]) / 2 : y[0]);
        } else {
            out[2 * got] = clip(y[0]);
            out[2 * got + 1] = clip(r->in_ch == 2 ? y[1] : y[0]);
        }
        ++got;
        r->rel += r->M;
    }
    /* Positions past the buffer are lost (cap too small): skip them. */
    while (r->rel < end) r->rel += r->M;
    r->rel -= end;
    for (unsigned c = 0; c < r->in_ch; ++c) memcpy(r->hist[c], r->w + c * stride + n, (T - 1) * sizeof(float));
    return got;
}
