/* SPDX-License-Identifier: GPL-3.0-or-later */
/* lapse.h — a time-lapse of a camera's recording (docs/recording.md,
 * "Time-lapse"): keyframes taken at even steps of the recorded time and
 * written one after another as an ordinary MP4. Nothing is decoded or
 * encoded, so it costs the reading alone and works on every platform; the
 * slowest it can be is what the camera's keyframes allow (one every 2 s
 * at LAPSE_FPS_MIN a second: 10x).
 *
 * The file is a plain MP4, not a fragmented one: every player seeks in
 * it. Each picture is in an mdat of its own and the index (moov) comes
 * last, so it is written as it goes: only a few bytes a picture are held.
 *
 * Gaps in the recording and the hours left out take no time in it; no
 * sound. Where the video changes format the file ends (the rest is
 * another). Where only the parameter sets change, they go before every
 * picture and the file still says avc1/hvc1: players that take sets only
 * from the index refuse avc3/hev1 altogether. Any thread. Times are UTC microseconds.
 */
#ifndef LAPSE_H
#define LAPSE_H

#include "rec_read.h"

#define LAPSE_FPS        25
#define LAPSE_FPS_MIN    5
#define LAPSE_S_MAX      1440           /* 24 min of video */
#define LAPSE_FRAMES_MAX (LAPSE_S_MAX * LAPSE_FPS + 100)    /* in a file; the 100 for what rounding adds */
#define LAPSE_PARTS      32             /* files told of */
#define LAPSE_SPEED_MAX  1000000

typedef struct {
    int      cam, stream;               /* 1-based; 0 main, 1 sub */
    uint64_t from_us, to_us;
    int      day_a, day_b;              /* only these hours of each day, minutes of the local day,
                                           [a, b), over midnight when a > b; the same: all of it */
    double   speed;                     /* times faster than it was; 0: by length_s */
    double   length_s;                  /* the video's length wanted */
    unsigned fps;                       /* with a speed, for one file of several: what lapse_resolve said
                                           of them all; the keyframes may come otherwise here. 0: as they come */
} lapse_req_t;

typedef struct {
    uint64_t recorded_us;               /* what there is to show */
    double   key_s;                     /* the camera's keyframes are this far apart */
    double   speed;                     /* as made: the one asked for, or the slowest there is */
    unsigned fps;
    uint64_t step_us;                   /* of recorded time between two pictures */
} lapse_info_t;

/* How `r` is made: 0, or -1 with `err` (nothing recorded, too long, a bad
 * value). */
int lapse_resolve(rec_pool_t *p, const lapse_req_t *r, lapse_info_t *in, char *err, size_t cap);

/* The pictures from `from_us` on (of r's range), up to a change of format
 * (pl->format_change, the rest from pl->next_us). 0, or -1. */
int lapse_plan(rec_pool_t *p, const lapse_req_t *r, const lapse_info_t *in, uint64_t from_us, rec_plan_t *pl);

/* The file's size, from a few of its pictures. */
uint64_t lapse_bytes(rec_pool_t *p, const rec_plan_t *pl);

/* What it would be: its files (another where the video changes format),
 * how many of them, more than `max` being an error; *in as lapse_resolve's. 0 (never) or
 * less: none, with `err`. */
typedef struct {
    uint64_t from_us, to_us, bytes;
    int      frames;
    unsigned width, height;
} lapse_part_t;
int lapse_look(rec_pool_t *p, const lapse_req_t *r, lapse_info_t *in, lapse_part_t *out, int max, char *err, size_t cap);

/* The whole file into `fn`. At most `max_bytes` of it (0: no limit):
 * *next_us is then where the rest starts, else 0. A picture whose
 * recording was overwritten meanwhile is left out. 0; -1: the sink
 * stopped, no memory, or no picture could be read. */
int lapse_send(rec_pool_t *p, const rec_plan_t *pl, unsigned fps, uint64_t max_bytes, uint64_t *next_us, rec_sink_fn fn,
               void *user);

/* "08:00-18:00" (24:00 allowed as the end; "" all day). 0, or -1. */
int lapse_hours_parse(const char *s, int *a, int *b);
/* Whether the local time of `us` is in the hours [a, b). */
int lapse_in_hours(uint64_t us, int a, int b);

#endif /* LAPSE_H */
