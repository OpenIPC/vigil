/* SPDX-License-Identifier: GPL-3.0-or-later */
/* det_box.c — the detections' boxes, in one form (det_box.h). */
#include <math.h>
#include <pthread.h>
#include <string.h>

#include "activity.h"
#include "det_box.h"
#include "loiter.h"
#include "rec_fmt.h"

static float clip01(double v) { return v < 0 ? 0.0f : v > 1 ? 1.0f : (float)v; }

int det_box_corners(det_box_t *o, double x0, double y0, double x1, double y1, double span_x, double span_y)
{
    if (!(span_x > 0) || !(span_y > 0) || !isfinite(x0) || !isfinite(y0) || !isfinite(x1) || !isfinite(y1))
        return -1;
    if (x1 < x0) { double t = x0; x0 = x1; x1 = t; }
    if (y1 < y0) { double t = y0; y0 = y1; y1 = t; }
    float a = clip01(x0 / span_x), b = clip01(y0 / span_y), c = clip01(x1 / span_x), d = clip01(y1 / span_y);
    if (c <= a || d <= b) return -1;
    o->x = a;
    o->y = b;
    o->w = c - a;
    o->h = d - b;
    return 0;
}

int det_box_px(det_box_t *o, double x, double y, double w, double h, double pic_w, double pic_h)
{
    if (!(w > 0) || !(h > 0)) return -1;
    return det_box_corners(o, x, y, x + w, y + h, pic_w, pic_h);
}

static uint8_t q8(float v) { return (uint8_t)lrintf(clip01(v) * 255.0f); }

void det_box_q(const det_box_t *b, uint8_t q[4])
{
    q[0] = q8(b->x);
    q[1] = q8(b->y);
    q[2] = q8(b->w);
    q[3] = q8(b->h);
    if (!q[2]) q[2] = 1;
    if (!q[3]) q[3] = 1;
    if (q[0] + q[2] > 255) q[0] = (uint8_t)(255 - q[2]);
    if (q[1] + q[3] > 255) q[1] = (uint8_t)(255 - q[3]);
}

void det_box_dq(const uint8_t q[4], det_box_t *b)
{
    b->x = q[0] / 255.0f;
    b->y = q[1] / 255.0f;
    b->w = q[2] / 255.0f;
    b->h = q[3] / 255.0f;
}

int det_box_overlap(const det_box_t *a, const det_box_t *b)
{
    return a->x < b->x + b->w && b->x < a->x + a->w && a->y < b->y + b->h && b->y < a->y + a->h;
}

float det_box_iou(const det_box_t *a, const det_box_t *b)
{
    float x0 = fmaxf(a->x, b->x), y0 = fmaxf(a->y, b->y);
    float x1 = fminf(a->x + a->w, b->x + b->w), y1 = fminf(a->y + a->h, b->y + b->h);
    if (x1 <= x0 || y1 <= y0) return 0;
    float in = (x1 - x0) * (y1 - y0), un = a->w * a->h + b->w * b->h - in;
    return un > 0 ? in / un : 0;
}

int det_grid_kind(int t)
{
    switch (t) {
    case REC_EV_MOTION: return DET_GRID_MOTION;
    case REC_EV_HUMAN:
    case REC_EV_FACE: return DET_GRID_PEOPLE;
    case REC_EV_VEHICLE:
    case REC_EV_PLATE: return DET_GRID_VEHICLES;
    default: return -1;
    }
}

int det_box_thin(det_box_last_t *last, const det_box_t *b, time_t t)
{
    long dt = (long)(t - last->t);
    int keep = !last->t || dt >= DET_THIN_S || dt < 0 || (dt >= 1 && det_box_iou(&last->b, b) < 0.5f);
    if (keep) {
        last->t = t;
        last->b = *b;
    }
    return keep;
}

/* ---- the hub ---------------------------------------------------------------------------- */

#define HUB_CAMS 64

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static det_box_last_t g_last[HUB_CAMS][REC_EV_TYPES];
static det_box_sink_fn g_sink;

void det_box_set_sink(det_box_sink_fn fn)
{
    pthread_mutex_lock(&g_mu);
    g_sink = fn;
    pthread_mutex_unlock(&g_mu);
}

void det_box_reset(void)
{
    pthread_mutex_lock(&g_mu);
    memset(g_last, 0, sizeof g_last);
    pthread_mutex_unlock(&g_mu);
}

void det_box_report_at(int ch, int type, const det_box_t *b, unsigned flags, time_t t)
{
    if (ch < 0 || ch >= HUB_CAMS || type < 1 || type >= REC_EV_TYPES || !b || !(b->w > 0) || !(b->h > 0)) return;
    if (!(flags & DET_BOX_REGION)) {
        int k = flags & DET_BOX_PEOPLE    ? DET_GRID_PEOPLE
                : flags & DET_BOX_VEHICLE ? DET_GRID_VEHICLES
                                          : det_grid_kind(type);
        if (k >= 0) activity_box(ch, k, b, t);
        /* a camera's own people and vehicles: loitering where the
         * recorder does not look at it itself */
        if (!(flags & DET_BOX_OWN)) loiter_cam_box(ch, type, b);
    }
    pthread_mutex_lock(&g_mu);
    det_box_sink_fn sink = det_box_thin(&g_last[ch][type], b, t) ? g_sink : NULL;
    pthread_mutex_unlock(&g_mu);
    if (sink) sink(ch, type, b, t);
}

void det_box_report(int ch, int type, const det_box_t *b, unsigned flags)
{
    det_box_report_at(ch, type, b, flags, time(NULL));
}

void det_motion_map(int ch, const uint32_t *map, int rows, int cols, time_t t)
{
    if (ch < 0 || ch >= HUB_CAMS || !map || rows < 1 || cols < 1 || cols > 32) return;
    activity_map(ch, map, rows, cols, t);
    /* the moved blocks' bounds, a motion box for the log: the heatmap's
     * motion found again by Event search's area (with the camera's motion
     * events of that time) */
    int r0 = rows, r1 = -1, c0 = cols, c1 = -1;
    for (int r = 0; r < rows; ++r) {
        if (!map[r]) continue;
        if (r < r0) r0 = r;
        r1 = r;
        for (int c = 0; c < cols; ++c)
            if (map[r] >> c & 1) {
                if (c < c0) c0 = c;
                if (c > c1) c1 = c;
            }
    }
    det_box_t b;
    if (r1 < 0 || det_box_corners(&b, c0, r0, c1 + 1, r1 + 1, cols, rows) < 0) return;
    pthread_mutex_lock(&g_mu);
    det_box_sink_fn sink = det_box_thin(&g_last[ch][REC_EV_MOTION], &b, t) ? g_sink : NULL;
    pthread_mutex_unlock(&g_mu);
    if (sink) sink(ch, REC_EV_MOTION, &b, t);
}
