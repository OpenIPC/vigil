/* SPDX-License-Identifier: GPL-3.0-or-later */
/* day_sum.h — a camera's day at a glance (the AI menu's Day summary;
 * docs/ui.md, AI; GET /api/v1/ai/summary): a tile for each person,
 * vehicle, face, plate, animal or loitering the camera or the recorder
 * found, in time order, with a picture of it.
 *
 * The tiles are its events (ai_events.h) thinned: an event joins the tile
 * before it when it is of the same kind, began within `gap_s` of that
 * tile's last event's end, and was in the same spot (their boxes overlap
 * by DAY_SUM_IOU, or their centres are within DAY_SUM_NEAR of the
 * picture; an event without a box goes with any of its kind, there
 * being nothing to tell them apart by), and for plates is the same
 * plate. So someone standing at a door for ten minutes, reported again
 * and again, is one tile; the store keeps no tracker's ids, so this is
 * the tracking, by place and time. A tile's picture is the first that
 * one of its events has: the camera's own (its target, else its frame,
 * ai_img.h), else the snapshot taken when it began, else, where it was
 * recorded, the recording's picture around the box (the app's, made
 * lazily and cached on the recording disk).
 *
 * Pure: no disk, no clock.
 */
#ifndef DAY_SUM_H
#define DAY_SUM_H

#include <stdint.h>
#include <time.h>

#include "ai_events.h"

#define DAY_SUM_GAP_S   60              /* the default gap */
#define DAY_SUM_IOU     0.2f
#define DAY_SUM_NEAR    0.12f
#define DAY_SUM_EV_MAX  6000            /* a day's events read for it, at most (ai_event_t is ~190 bytes) */
#define DAY_SUM_TILES   1000            /* tiles kept, at most */
#define DAY_SUM_OPEN    48              /* tiles an event may join: the last this many */

typedef struct {
    time_t   time, last;                /* its first event's start, its last one's end */
    int      cam;                       /* 1-based */
    int      type;                      /* REC_EV_* */
    int      events;                    /* events folded into it */
    int      recorded;                  /* any of them inside a recording */
    int      has_box;
    uint8_t  box[4];                    /* where it was first (0..255: x, y, w, h) */
    uint8_t  last_box[4];               /* where it was last: the next event's spot is matched with this */
    /* its picture, an event's: the camera's (img, img_pics), the
     * snapshot taken, or the recording at pic_time around box */
    uint64_t img;
    int      img_pics;
    char     snapshot[SNAP_NAME_MAX];
    time_t   pic_time;
    char     plate[25];
} day_tile_t;

/* Is REC_EV_* `type` one the summary shows? */
int day_sum_kind(int type);

/* The tiles of `ev` (n events, oldest first; those of kinds day_sum_kind
 * does not show are passed over) into `out` (at most `max`), oldest first.
 * How many. */
int day_sum_tiles(const ai_event_t *ev, int n, int gap_s, day_tile_t *out, int max);

/* The part of the picture a tile's crop shows: its box made `aspect`
 * (w / h, of the picture's fractions: a 16:9 tile of a 16:9 picture is 1)
 * with room around it, at least `min` of the picture each way, inside the
 * picture. */
void day_sum_crop(const uint8_t box[4], float aspect, float min, det_box_t *out);

#endif /* DAY_SUM_H */
