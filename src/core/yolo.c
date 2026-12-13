/* SPDX-License-Identifier: GPL-3.0-or-later */
/* yolo.c — YOLOv8's DFL decode and per-class NMS (yolo.h). */
#include "yolo.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "hal_detect.h"

#define BINS 16
/* Candidates kept before NMS: more than a picture holds of real objects,
 * so a threshold set too low costs time, never a crash. */
#define CAND_MAX 1024

const yolo_class_t yolo_classes[YOLO_CLASSES] = {
    { "person", HAL_DET_PERSON }, { "bicycle", HAL_DET_VEHICLE }, { "car", HAL_DET_VEHICLE },
    { "motorcycle", HAL_DET_VEHICLE }, { "bus", HAL_DET_VEHICLE }, { "truck", HAL_DET_VEHICLE },
    { "cat", HAL_DET_ANIMAL }, { "dog", HAL_DET_ANIMAL },
};

int yolo_class_of(const char *name)
{
    for (int i = 0; name && i < YOLO_CLASSES; ++i)
        if (!strcmp(name, yolo_classes[i].name)) return i;
    return -1;
}

float yolo_iou(const yolo_det_t *a, const yolo_det_t *b)
{
    float w = fminf(a->x2, b->x2) - fmaxf(a->x1, b->x1);
    float h = fminf(a->y2, b->y2) - fmaxf(a->y1, b->y1);
    if (w <= 0 || h <= 0) return 0;
    float i = w * h;
    float u = (a->x2 - a->x1) * (a->y2 - a->y1) + (b->x2 - b->x1) * (b->y2 - b->y1) - i;
    return u > 0 ? i / u : 0;
}

/* One side's expected bin: the softmax of its 16 logits weighted by the
 * bins' numbers. */
static float dfl_side(const int16_t *p, int stride, float scale)
{
    float v[BINS], mx = -INFINITY, sum = 0, e = 0;
    for (int j = 0; j < BINS; ++j) {
        v[j] = p[j * stride] * scale;
        if (v[j] > mx) mx = v[j];
    }
    for (int j = 0; j < BINS; ++j) {
        float x = expf(v[j] - mx);
        sum += x;
        e += x * (float)j;
    }
    return e / sum;
}

static int by_score(const void *a, const void *b)
{
    float sa = ((const yolo_det_t *)a)->score, sb = ((const yolo_det_t *)b)->score;
    return (sa < sb) - (sa > sb);
}

int yolo_decode(const yolo_level_t *lv, int nlv, int ncls, int in_w, int in_h, float conf, float iou,
                yolo_det_t *out, int max)
{
    if (!lv || nlv <= 0 || ncls <= 0 || !out || max <= 0 || conf <= 0 || conf >= 1) return 0;
    yolo_det_t *cand = malloc(sizeof *cand * CAND_MAX);
    if (!cand) return 0;
    int n = 0;
    /* sigmoid(x) >= conf  <=>  x >= log(conf / (1 - conf)) */
    float logit = logf(conf / (1 - conf));
    for (int l = 0; l < nlv; ++l) {
        const yolo_level_t *L = &lv[l];
        if (!L->box || !L->cls || L->gw <= 0 || L->gh <= 0 || L->cls_scale <= 0) continue;
        int cells = L->gw * L->gh;
        /* compared as raw elements: one integer compare for most cells */
        float t = logit / L->cls_scale;
        int16_t raw_t = t > 32767.f ? 32767 : t < -32768.f ? -32768 : (int16_t)ceilf(t);
        float stride_x = (float)in_w / (float)L->gw, stride_y = (float)in_h / (float)L->gh;
        for (int i = 0; i < cells; ++i) {
            int best = -1;
            int16_t bv = raw_t;
            for (int c = 0; c < ncls; ++c) {
                int16_t v = L->cls[c * cells + i];
                if (v >= bv) {
                    bv = v;
                    best = c;
                }
            }
            if (best < 0) continue;
            float score = 1.f / (1.f + expf(-(float)bv * L->cls_scale));
            if (score < conf) continue;
            int slot = n;
            if (n == CAND_MAX) {
                /* full: this one replaces the weakest, if it is better */
                slot = 0;
                for (int k = 1; k < n; ++k)
                    if (cand[k].score < cand[slot].score) slot = k;
                if (cand[slot].score >= score) continue;
            }
            float cx = ((float)(i % L->gw) + 0.5f) * stride_x, cy = ((float)(i / L->gw) + 0.5f) * stride_y;
            float d[4];
            for (int s = 0; s < 4; ++s) d[s] = dfl_side(L->box + (size_t)s * BINS * cells + i, cells, L->box_scale);
            yolo_det_t *o = &cand[slot];
            o->x1 = cx - d[0] * stride_x;
            o->y1 = cy - d[1] * stride_y;
            o->x2 = cx + d[2] * stride_x;
            o->y2 = cy + d[3] * stride_y;
            o->score = score;
            o->cls = best;
            if (slot == n) ++n;
        }
    }
    qsort(cand, (size_t)n, sizeof *cand, by_score);
    int kept = 0;
    for (int i = 0; i < n && kept < max; ++i) {
        int ok = 1;
        for (int k = 0; k < kept && ok; ++k) ok = out[k].cls != cand[i].cls || yolo_iou(&out[k], &cand[i]) <= iou;
        if (ok) out[kept++] = cand[i];
    }
    /* clipped to the picture only now: NMS compares the boxes as the
     * network gave them (a clipped box overlaps its own duplicate less) */
    for (int k = 0; k < kept; ++k) {
        yolo_det_t *o = &out[k];
        if (o->x1 < 0) o->x1 = 0;
        if (o->y1 < 0) o->y1 = 0;
        if (o->x2 > (float)in_w) o->x2 = (float)in_w;
        if (o->y2 > (float)in_h) o->y2 = (float)in_h;
    }
    free(cand);
    return kept;
}
