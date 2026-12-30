/* SPDX-License-Identifier: GPL-3.0-or-later */
/* live_order.h — decode and display times for a live stream with B-frames.
 * Its pictures come in decoding order, each with its display time only. A
 * player needs both: the decode times never going back, the display times
 * as offsets from them. Sorting the display times gives the decode times,
 * and a window as deep as the stream reorders is enough for that, so no
 * picture waits here for a later one. */
#ifndef LIVE_ORDER_H
#define LIVE_ORDER_H

#include <stdint.h>

#define LIVE_ORDER_MAX 16               /* the deepest reordering H.264 and H.265 have */

typedef struct {
    int      depth;                     /* pictures that may come before one shown earlier; 0: none so far */
    int      n;                         /* display times waiting in win */
    int      started;
    int64_t  win[LIVE_ORDER_MAX + 1];   /* us, sorted */
    int64_t  off, max;                  /* added to the camera's clock; the newest display time given out */
    int64_t  origin;                    /* the first picture's decode time */
    int64_t  last;                      /* the last decode time, us */
    int64_t  gap;                       /* a picture's usual time, us */
} live_order_t;

typedef struct {
    uint64_t dts;                       /* 90 kHz, from 0, always more than the one before */
    int32_t  cts;                       /* display time less dts, 90 kHz */
    uint32_t dur;                       /* 90 kHz */
} live_time_t;

/* Starts at the next picture; `depth` from the SPS (vg_stream_info_t's
 * reorder). `at` (90 kHz): the first decode time. `gap` in us, 0: unknown. */
void live_order_start(live_order_t *o, unsigned depth, uint64_t at, int64_t gap);
/* Goes on from pictures sent without it, for a stream that turns out to
 * reorder: the last one, shown at t_us of the camera's clock, was sent with
 * the decode time dts, and its right display time is pts (both 90 kHz). */
void live_order_resume(live_order_t *o, uint64_t t_us, uint64_t dts, uint64_t pts, int64_t gap);
/* The times of the next picture in decoding order, shown at t_us of the
 * camera's clock. A jump of over a second either way is closed up. */
void live_order_next(live_order_t *o, uint64_t t_us, live_time_t *out);

#endif /* LIVE_ORDER_H */
