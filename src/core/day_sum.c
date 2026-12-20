/* SPDX-License-Identifier: GPL-3.0-or-later */
/* day_sum.c — a camera's day as tiles (day_sum.h). */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "day_sum.h"

int day_sum_kind(int t)
{
    return t == REC_EV_HUMAN || t == REC_EV_FACE || t == REC_EV_VEHICLE || t == REC_EV_PLATE || t == REC_EV_ANIMAL ||
           t == REC_EV_LOITER;
}

static int same_spot(const uint8_t a[4], const uint8_t b[4])
{
    det_box_t x, y;
    det_box_dq(a, &x);
    det_box_dq(b, &y);
    if (det_box_iou(&x, &y) >= DAY_SUM_IOU) return 1;
    float dx = (x.x + x.w / 2) - (y.x + y.w / 2), dy = (x.y + x.h / 2) - (y.y + y.h / 2);
    return sqrtf(dx * dx + dy * dy) <= DAY_SUM_NEAR;
}

static time_t end_of(const ai_event_t *e) { return e->time + (time_t)((e->dur_ms + 999) / 1000); }

/* The tile's picture from event `e`, when it has none yet. */
static void take_pic(day_tile_t *t, const ai_event_t *e)
{
    if (t->img || t->snapshot[0]) return;
    if (e->img && e->img_pics) {
        t->img = e->img;
        t->img_pics = e->img_pics;
    } else if (e->snapshot[0]) {
        snprintf(t->snapshot, sizeof t->snapshot, "%s", e->snapshot);
    } else {
        return;
    }
    t->pic_time = e->time;
    if (e->n_boxes) {
        memcpy(t->box, e->box[0], 4);
        t->has_box = 1;
    }
}

int day_sum_tiles(const ai_event_t *ev, int n, int gap_s, day_tile_t *out, int max)
{
    int nt = 0;
    if (gap_s < 0) gap_s = 0;
    for (int i = 0; i < n; ++i) {
        const ai_event_t *e = &ev[i];
        if (!day_sum_kind(e->type)) continue;
        /* the tiles still open to it: the last few dozen (tiles are by
         * their start, a long one can still be open behind shorter ones;
         * more than DAY_SUM_OPEN things at once on one camera is a crowd) */
        int join = -1;
        for (int k = nt - 1; k >= 0 && k >= nt - DAY_SUM_OPEN; --k) {
            day_tile_t *t = &out[k];
            if (e->time - t->last > gap_s || t->cam != e->cam || t->type != e->type) continue;
            if (e->type == REC_EV_PLATE && strcmp(t->plate, e->plate)) continue;
            if (t->has_box && e->n_boxes && !same_spot(t->last_box, e->box[0])) continue;
            join = k;
            break;
        }
        if (join >= 0) {
            day_tile_t *t = &out[join];
            ++t->events;
            if (end_of(e) > t->last) t->last = end_of(e);
            t->recorded |= e->recorded;
            if (e->n_boxes) {
                memcpy(t->last_box, e->box[e->n_boxes < AI_EV_BOXES ? e->n_boxes - 1 : AI_EV_BOXES - 1], 4);
                if (!t->has_box) {
                    memcpy(t->box, e->box[0], 4);
                    t->has_box = 1;
                    /* the recording's picture of where it was: the moment
                     * of this box (a picture of its own keeps its time) */
                    if (!t->img && !t->snapshot[0]) t->pic_time = e->time;
                }
            }
            take_pic(t, e);
            continue;
        }
        if (nt >= max) continue;     /* no room for a new tile; a later event may still join one */
        day_tile_t *t = &out[nt++];
        memset(t, 0, sizeof *t);
        t->time = e->time;
        t->last = end_of(e);
        t->cam = e->cam;
        t->type = e->type;
        t->events = 1;
        t->recorded = e->recorded;
        t->pic_time = e->time;
        snprintf(t->plate, sizeof t->plate, "%s", e->plate);
        if (e->n_boxes) {
            memcpy(t->box, e->box[0], 4);
            memcpy(t->last_box, e->box[e->n_boxes < AI_EV_BOXES ? e->n_boxes - 1 : AI_EV_BOXES - 1], 4);
            t->has_box = 1;
        }
        take_pic(t, e);
    }
    return nt;
}

void day_sum_crop(const uint8_t box[4], float aspect, float min, det_box_t *out)
{
    det_box_t b;
    det_box_dq(box, &b);
    /* room around it: half its size again, so a person is seen with
     * where they stand */
    float cx = b.x + b.w / 2, cy = b.y + b.h / 2;
    float w = b.w * 1.5f, h = b.h * 1.5f;
    if (!(aspect > 0)) aspect = 1;
    if (w < h * aspect) w = h * aspect;
    else h = w / aspect;
    if (w < min) {
        h *= min / w;
        w = min;
    }
    if (h < min) {
        w *= min / h;
        h = min;
    }
    if (w > 1) {
        h /= w;
        w = 1;
    }
    if (h > 1) {
        w /= h;
        h = 1;
    }
    float x = cx - w / 2, y = cy - h / 2;
    x = x < 0 ? 0 : x + w > 1 ? 1 - w : x;
    y = y < 0 ? 0 : y + h > 1 ? 1 - h : y;
    *out = (det_box_t){ x, y, w, h };
}
