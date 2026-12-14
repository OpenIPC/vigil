/* SPDX-License-Identifier: GPL-3.0-or-later */
/* lpr_compat.h — what the plate reader takes from around it: its log
 * lines on vigil's, and the boxes it is handed in the form it was written for (a frame's tracked
 * objects, the motion that gates it, a detector's box before tracking).
 * Plain C, no platform: the reader builds and is tested on the host. */
#ifndef LPR_COMPAT_H
#define LPR_COMPAT_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "log.h"

#define log_e(...) vg_log("lpr: " __VA_ARGS__)
#define log_w(...) vg_log("lpr: " __VA_ARGS__)
#define log_i(...) vg_log("lpr: " __VA_ARGS__)
#define log_d(...) do { if (vg_debug()) vg_log("lpr: " __VA_ARGS__); } while (0)

/* Every one of n floats finite: a model file's weights, read from a user's
 * directory or a share, are refused with a NaN or an infinity in them,
 * which would reach a float-to-int conversion (undefined) in a read. */
static inline bool lpr_floats_finite(const float *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (!isfinite(p[i]))
            return false;
    return true;
}

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

/* What a box is believed to be (ONVIF's tt:ClassType). */
enum { ACLASS_UNKNOWN = 0, ACLASS_HUMAN, ACLASS_VEHICLE, ACLASS_FACE, ACLASS_ANIMAL, ACLASS_OTHER };
/* Which detector a frame's boxes are from. */
enum { ASRC_MOTION = 0, ASRC_OBJECT = 4, ASRC_PLATE = 8 };

/* A box in the picture's pixels, with the tracker's id (0 untracked). */
typedef struct {
    u16 x, y, w, h;
    u8  cls;
    u8  score;
    u16 id;
} AnalyticsRect;

#define ANALYTICS_MAX_RECTS 32

/* One frame's boxes from one detector: what lpr_schedule() aims by. */
typedef struct {
    u8   source;
    bool active;
    u64  pts_us;
    u32  frame_w, frame_h;
    u8   count, total;
    AnalyticsRect rect[ANALYTICS_MAX_RECTS];
} AnalyticsEvent;

/* Appends a box, x and y clamped to 0 and up and capped at
 * ANALYTICS_MAX_RECTS; `total` counts every box offered. */
static inline bool analytics_event_add(AnalyticsEvent *e, int x, int y, int w, int h, u8 cls, u8 score)
{
    if (!e) return false;
    if (e->total < 255) e->total++;
    if (e->count >= ANALYTICS_MAX_RECTS || w <= 0 || h <= 0) return false;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    AnalyticsRect *r = &e->rect[e->count++];
    r->x = (u16)(x > UINT16_MAX ? UINT16_MAX : x);
    r->y = (u16)(y > UINT16_MAX ? UINT16_MAX : y);
    r->w = (u16)(w > UINT16_MAX ? UINT16_MAX : w);
    r->h = (u16)(h > UINT16_MAX ? UINT16_MAX : h);
    r->cls = cls;
    r->score = score > 100 ? 100 : score;
    r->id = 0;
    return true;
}

/* A box a detector found, in the picture's pixels, before tracking:
 * `cls` an ACLASS_*, `score` its confidence 0..1 (track.h). */
typedef struct {
    int     x, y, w, h;
    uint8_t cls;
    float   score;
} DetectBox;

#endif /* LPR_COMPAT_H */
