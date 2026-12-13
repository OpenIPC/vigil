/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mgate.c — the motion gate before a detection look (mgate.h). */
#include "mgate.h"

#include <stddef.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void mgate_defaults(mgate_params_t *p)
{
    memset(p, 0, sizeof *p);
    p->w = 80;
    p->h = 48;
    p->bg_alpha = 0.05f;
    p->mean_alpha = 0.1f;
    p->motion_k = 1.0f;
    p->motion_floor = 0.5f;
    p->force_ms = 1500;
    p->force_frames = 5;
    p->act_k = 0.5f;
    p->decay = 0.05f;
    p->base_motion = 1.0f;
    p->base_dscore = 0.5f;
}

int mgate_params_parse(mgate_params_t *p, const char *s)
{
    static const struct { const char *k; size_t off; int is_int; } keys[] = {
        { "w", offsetof(mgate_params_t, w), 1 }, { "h", offsetof(mgate_params_t, h), 1 },
        { "bg_alpha", offsetof(mgate_params_t, bg_alpha), 0 }, { "mean_alpha", offsetof(mgate_params_t, mean_alpha), 0 },
        { "motion_k", offsetof(mgate_params_t, motion_k), 0 },
        { "motion_floor", offsetof(mgate_params_t, motion_floor), 0 },
        { "force_ms", offsetof(mgate_params_t, force_ms), 1 },
        { "force_frames", offsetof(mgate_params_t, force_frames), 1 },
        { "act_k", offsetof(mgate_params_t, act_k), 0 }, { "decay", offsetof(mgate_params_t, decay), 0 },
        { "base_motion", offsetof(mgate_params_t, base_motion), 0 },
        { "base_dscore", offsetof(mgate_params_t, base_dscore), 0 },
    };
    int took = 0;
    while (s && *s) {
        char k[24], v[24];
        int used = 0;
        if (sscanf(s, " %23[^=,] = %23[^,]%n", k, v, &used) == 2 && used > 0) {
            char *end;
            double d = strtod(v, &end);
            for (size_t i = 0; i < sizeof keys / sizeof keys[0] && end != v && *end == 0; ++i) {
                if (strcmp(keys[i].k, k)) continue;
                if (keys[i].is_int) {
                    if (d < 0 || d > 1e6 || d != (int)d) break;
                    *(int *)((char *)p + keys[i].off) = (int)d;
                } else {
                    if (!(d >= 0 && d <= 1e6)) break;
                    *(float *)((char *)p + keys[i].off) = (float)d;
                }
                ++took;
                break;
            }
            s += used;
        } else {
            const char *c = strchr(s, ',');
            if (!c) break;
            s = c;
        }
        if (*s == ',') ++s;
    }
    return took;
}

void mgate_init(mgate_t *g, const mgate_params_t *p)
{
    memset(g, 0, sizeof *g);
    if (p) g->p = *p;
    else mgate_defaults(&g->p);
    if (g->p.w < 8) g->p.w = 8;
    if (g->p.h < 8) g->p.h = 8;
    while (g->p.w * g->p.h > MGATE_MAX_PX) {
        g->p.w /= 2;
        g->p.h /= 2;
    }
    g->mean_motion = g->p.base_motion;
    g->mean_dscore = g->p.base_dscore;
}

/* The luma averaged down to the motion shape: each cell the mean of the
 * pixels it covers, every step-th of them each way. */
static void shrink(const uint8_t *luma, int w, int h, int stride, int step, uint8_t *out, int ow, int oh)
{
    if (step < 1) step = 1;
    for (int y = 0; y < oh; ++y) {
        int y0 = y * h / oh, y1 = (y + 1) * h / oh;
        if (y1 <= y0) y1 = y0 + 1;
        for (int x = 0; x < ow; ++x) {
            int x0 = x * w / ow, x1 = (x + 1) * w / ow;
            if (x1 <= x0) x1 = x0 + 1;
            unsigned sum = 0, n = 0;
            for (int yy = y0; yy < y1; yy += step)
                for (int xx = x0; xx < x1; xx += step) {
                    sum += luma[(size_t)yy * stride + xx];
                    ++n;
                }
            out[y * ow + x] = (uint8_t)(n ? (sum + n / 2) / n : 0);
        }
    }
}

/* A 9x9 Gaussian of sigma 1.7, separable, the edges replicated; in place
 * through `tmp` (w * h). */
static void blur9(uint8_t *img, int w, int h, float *tmp)
{
    static float k[9];
    static int ready;
    if (!ready) {
        float s = 0;
        for (int i = 0; i < 9; ++i) s += k[i] = expf(-(float)((i - 4) * (i - 4)) / (2.0f * 1.7f * 1.7f));
        for (int i = 0; i < 9; ++i) k[i] /= s;
        ready = 1;
    }
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            float a = 0;
            for (int i = -4; i <= 4; ++i) {
                int xx = x + i < 0 ? 0 : x + i >= w ? w - 1 : x + i;
                a += k[i + 4] * img[y * w + xx];
            }
            tmp[y * w + x] = a;
        }
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            float a = 0;
            for (int i = -4; i <= 4; ++i) {
                int yy = y + i < 0 ? 0 : y + i >= h ? h - 1 : y + i;
                a += k[i + 4] * tmp[yy * w + x];
            }
            img[y * w + x] = (uint8_t)(a + 0.5f);
        }
}

int mgate_picture(mgate_t *g, const uint8_t *luma, int w, int h, int stride, int step, int64_t now_ms)
{
    const int ow = g->p.w, oh = g->p.h, n = ow * oh;
    static float tmp[MGATE_MAX_PX];     /* one caller at a time: the platform's look */
    g->pictures++;
    shrink(luma, w, h, stride, step, g->cur, ow, oh);
    blur9(g->cur, ow, oh, tmp);
    if (!g->primed) {
        for (int i = 0; i < n; ++i) g->bg[i] = g->cur[i];
        g->primed = 1;
        g->motion = 0;
        g->looked++;
        return 1;                       /* nothing learned yet: look */
    }
    double diff = 0;
    const float a = g->p.bg_alpha;
    for (int i = 0; i < n; ++i) {
        float d = g->cur[i] - g->bg[i];
        diff += d < 0 ? -d : d;
        g->bg[i] += a * d;
    }
    g->motion = (float)(diff / n);
    /* a forced cycle when the last look is stale */
    if (!g->force_left && (!g->last_look_ms || now_ms - g->last_look_ms >= g->p.force_ms))
        g->force_left = g->p.force_frames;
    const int moving = g->motion > g->mean_motion * g->p.motion_k + g->p.motion_floor;
    /* the scene's usual motion, learned from what was not a change */
    if (!moving) g->mean_motion += g->p.mean_alpha * (g->motion - g->mean_motion);
    if (moving || g->force_left > 0) {
        if (!moving) {
            g->force_left--;
            g->forced++;
        }
        g->looked++;
        return 1;
    }
    return 0;
}

void mgate_looked(mgate_t *g, float dscore, int64_t now_ms)
{
    g->last_look_ms = now_ms;
    if (dscore > 0 && dscore > g->mean_dscore * g->p.act_k) {
        /* activity: keep looking while it lasts */
        g->mean_dscore += g->p.mean_alpha * (dscore - g->mean_dscore);
        if (g->force_left < g->p.force_frames) g->force_left = g->p.force_frames;
        return;
    }
    /* idle: the means back toward their baselines */
    g->mean_motion += g->p.decay * (g->p.base_motion - g->mean_motion);
    g->mean_dscore += g->p.decay * (g->p.base_dscore - g->mean_dscore);
}
