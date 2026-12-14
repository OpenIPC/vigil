/* SPDX-License-Identifier: GPL-3.0-or-later */
/* yunet.c — YuNet's decode and NMS, the head crop (yunet.h).
 *
 * The decode (sigmoids, the priors' grid, the box and landmark offsets),
 * the score as sqrt(cls * obj) and the NMS follow OpenCV's FaceDetectorYN
 * (modules/objdetect/src/face_detect.cpp, YuNet, MIT) and OpenIPC/
 * nvtnpu-models' reference decode (scripts/yunet_eval.py), written anew
 * here for the models' int16 maps. */
#include "yunet.h"

#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

static float sigmoid(float x) { return 1.f / (1.f + expf(-x)); }

/* The smallest raw value whose logit (raw x scale) may reach `lg`, one
 * step low; INT_MIN (no early-out) for a scale that is not positive. */
static int raw_min(float lg, float scale)
{
    if (!(scale > 0)) return INT_MIN;
    float r = floorf(lg / scale) - 1;
    return r < -32768.f ? INT_MIN : r > 32767.f ? 32767 : (int)r;
}

static float iou(const yunet_face_t *a, const yunet_face_t *b)
{
    float w = fminf(a->x2, b->x2) - fmaxf(a->x1, b->x1);
    float h = fminf(a->y2, b->y2) - fmaxf(a->y1, b->y1);
    if (w <= 0 || h <= 0) return 0;
    float i = w * h;
    float u = (a->x2 - a->x1) * (a->y2 - a->y1) + (b->x2 - b->x1) * (b->y2 - b->y1) - i;
    return u > 0 ? i / u : 0;
}

/* Best first; equal scores keep the order they were found in, as the
 * reference's stable sort does (stride, then row, then column). */
typedef struct {
    yunet_face_t f;
    int          order;
} cand_t;

static int by_score(const void *a, const void *b)
{
    const cand_t *x = a, *y = b;
    if (x->f.score != y->f.score) return x->f.score < y->f.score ? 1 : -1;
    return (x->order > y->order) - (x->order < y->order);
}

int yunet_decode(const yunet_level_t *lv, int nlv, float conf, float nms, yunet_face_t *out, int max)
{
    if (!lv || nlv <= 0 || !out || max <= 0 || conf <= 0 || conf >= 1) return 0;
    size_t cells = 0;
    for (int l = 0; l < nlv; ++l)
        if (lv[l].gw > 0 && lv[l].gh > 0) cells += (size_t)lv[l].gw * (size_t)lv[l].gh;
    cand_t *cand = cells ? malloc(sizeof *cand * cells) : NULL;
    if (!cand) return 0;
    int n = 0;
    float c2 = conf * conf;
    for (int l = 0; l < nlv; ++l) {
        const yunet_level_t *L = &lv[l];
        if (!L->cls || !L->obj || !L->bbox || !L->kps || L->gw <= 0 || L->gh <= 0 || L->stride <= 0) continue;
        int area = L->gw * L->gh;
        float s = (float)L->stride;
        /* pc * po >= conf^2 needs both >= conf^2: a logit below
         * logit(conf^2) is out before any float maths, compared as the raw
         * int16 (a step of margin for expf's rounding). Most cells go here. */
        float lg = logf(c2 / (1 - c2));
        int cmin = raw_min(lg, L->cls_scale), omin = raw_min(lg, L->obj_scale);
        for (int i = 0; i < area; ++i) {
            if (L->cls[i] < cmin || L->obj[i] < omin) continue;
            float pc = sigmoid((float)L->cls[i] * L->cls_scale), po = sigmoid((float)L->obj[i] * L->obj_scale);
            float p = pc * po;
            if (p < c2) continue;
            float score = sqrtf(p);
            if (score < conf) continue;
            float c = (float)(i % L->gw), r = (float)(i / L->gw);
            float cx = (c + (float)L->bbox[i] * L->bbox_scale) * s;
            float cy = (r + (float)L->bbox[area + i] * L->bbox_scale) * s;
            float w = expf((float)L->bbox[2 * area + i] * L->bbox_scale) * s;
            float h = expf((float)L->bbox[3 * area + i] * L->bbox_scale) * s;
            cand_t *o = &cand[n];
            o->f.x1 = cx - w / 2;
            o->f.y1 = cy - h / 2;
            o->f.x2 = cx + w / 2;
            o->f.y2 = cy + h / 2;
            o->f.score = score;
            for (int k = 0; k < 2 * YUNET_KPS; ++k)
                o->f.kp[k] = ((k & 1 ? r : c) + (float)L->kps[(size_t)k * area + i] * L->kps_scale) * s;
            o->order = n++;
        }
    }
    qsort(cand, (size_t)n, sizeof *cand, by_score);
    int kept = 0;
    for (int i = 0; i < n && kept < max; ++i) {
        int ok = 1;
        for (int k = 0; k < kept && ok; ++k) ok = iou(&out[k], &cand[i].f) <= nms;
        if (ok) out[kept++] = cand[i].f;
    }
    free(cand);
    return kept;
}

void yunet_head_crop(float x1, float y1, float x2, float y2, int iw, int ih, int *x, int *y, int *side)
{
    float w = x2 - x1, h = y2 - y1;
    float sd = fmaxf(w, h / 3);
    sd = fminf(fminf(sd, h), fminf((float)iw, (float)ih));
    float cx = (x1 + x2) / 2 - sd / 2;
    float cy = y1 - sd / 20;
    cx = fminf(fmaxf(cx, 0), (float)iw - sd);
    cy = fminf(fmaxf(cy, 0), (float)ih - sd);
    /* Python's round(): half to even, the default rounding mode */
    *x = (int)nearbyintf(cx);
    *y = (int)nearbyintf(cy);
    *side = (int)nearbyintf(sd);
}
