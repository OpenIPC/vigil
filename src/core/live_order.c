/* SPDX-License-Identifier: GPL-3.0-or-later */
/* live_order.c — decode and display times of a stream with B-frames (live_order.h). */
#include <string.h>

#include "live_order.h"

#define JUMP_US 1000000

static int64_t ticks(int64_t us) { return us * 9 / 100; }
static int64_t micros(uint64_t ticks) { return (int64_t)((ticks * 100 + 8) / 9); }  /* up: ticks() gives it again */

void live_order_start(live_order_t *o, unsigned depth, uint64_t at, int64_t gap)
{
    memset(o, 0, sizeof *o);
    o->depth = depth > LIVE_ORDER_MAX ? LIVE_ORDER_MAX : (int)depth;
    o->gap = gap > 0 ? gap : 40000;
    o->origin = micros(at);
}

void live_order_resume(live_order_t *o, uint64_t t_us, uint64_t dts, uint64_t pts, int64_t gap)
{
    live_order_start(o, 0, dts, gap);
    o->last = o->origin;
    o->max = micros(pts);
    o->off = o->max - (int64_t)t_us;
    o->started = 1;
}

void live_order_next(live_order_t *o, uint64_t t_us, live_time_t *out)
{
    int64_t t = (int64_t)t_us + o->off;
    if (!o->started) {
        /* Shown `depth` pictures after its decoding. */
        o->off = o->origin + o->depth * o->gap - (int64_t)t_us;
        t = o->max = o->origin + o->depth * o->gap;
        o->last = o->origin - o->gap;
        o->started = 1;
    } else if (t - o->max > JUMP_US || o->max - t > JUMP_US) {
        /* Pictures dropped, or the camera's clock set: on from the newest. */
        o->off += o->max + o->gap - t;
        t = o->max + o->gap;
    }
    if (t > o->max) o->max = t;
    /* Shown before a picture already decoded as if it were due: the stream
     * reorders deeper than it said. The window grows by this picture. */
    if (t < o->last && o->depth < LIVE_ORDER_MAX) ++o->depth;

    int i = o->n++;
    for (; i > 0 && o->win[i - 1] > t; --i) o->win[i] = o->win[i - 1];
    o->win[i] = t;

    int64_t d;
    if (o->n > o->depth) {
        d = o->win[0];
        memmove(o->win, o->win + 1, (size_t)--o->n * sizeof o->win[0]);
    } else {
        d = o->last + o->gap;           /* the window is filling: at the usual pace, */
        if (d > o->win[0]) d = o->win[0];       /* never past what is still to be shown */
    }
    /* After lost pictures the times catch up in steps: a browser takes a
     * decode time over two durations on for a break in the stream, and
     * drops all up to the next keyframe. Early is right for a decode time. */
    if (d > o->last + o->gap * 3 / 2) d = o->last + o->gap * 3 / 2;
    if (d < o->last + 12) d = o->last + 12;     /* a tick or more */
    int64_t step = d - o->last;
    if (step >= 1000 && step <= JUMP_US) o->gap = step;
    o->last = d;
    out->dts = (uint64_t)ticks(d);
    out->cts = (int32_t)(ticks(t) - ticks(d));
    out->dur = (uint32_t)ticks(o->gap);
}
