/* SPDX-License-Identifier: GPL-3.0-or-later */
/* loiter.h — loitering: a person or a vehicle staying in an area of a
 * camera's picture longer than a set time (Events > Recorder events,
 * Loitering; docs/detection.md, "Loitering").
 *
 * What it watches, per camera:
 *   - the recorder's own looks (recdet.h): every look's people and
 *     vehicles, a whole picture at a time (loiter_look), so an object a
 *     look did not find is known to be missing from it;
 *   - else (a board without the recorder's detection, the rule written to
 *     the file or over the API: the screen offers the row only with a
 *     person or vehicle model) the boxes the camera itself sends
 *     (det_box.h: XM's AI push, majestic's feed, ONVIF metadata, Dahua's
 *     IVS), one at a time
 *     (loiter_cam_box): nothing is known of what they leave out, so a
 *     track is lost by time only. A camera the recorder looks at is not
 *     fed its own boxes as well: two views of one object would be two.
 *
 * The tracker (pure, loiter_update): each object is followed from one
 * picture to the next by where its box is (the most overlap, else the
 * nearest of its size), one class never another's. A track counts once
 * seen twice; its "foot" (a person's feet, the bottom middle of the box; a
 * vehicle's centre) inside the area starts its clock, out of the area
 * for longer than LOITER_OUT_MS stops it. A track whose clock reaches the
 * set time is loitering: reported on every update while it stays (the
 * camera's event is held, so one stay is one event), the first time
 * with `first`. Tracks are dropped when a whole look has missed them
 * LOITER_MISSES times and LOITER_LOST_MS has passed, or when nothing has
 * seen them for LOITER_GAP_MS (the recorder's motion gate looks at a
 * still picture every 3 s at least: a person standing still is seen).
 *
 * The motion gate makes looks irregular: time is the caller's monotonic
 * clock in ms, never the number of looks.
 */
#ifndef LOITER_H
#define LOITER_H

#include <stddef.h>
#include <stdint.h>

#include "config.h"
#include "det_box.h"

#define LOITER_TRACKS   16              /* a camera's tracks at most */
#define LOITER_MISSES   2               /* whole looks that missed a track ... */
#define LOITER_LOST_MS  4000            /* ... and this long unseen: gone */
#define LOITER_GAP_MS   15000           /* unseen this long, whatever looked: gone */
#define LOITER_OUT_MS   3000            /* out of the area this long: its clock starts again */
#define LOITER_MIN_IOU  0.15f           /* a box overlapping a track's this much is that object */
#define LOITER_NEAR     0.75f           /* ... or its centre this near (of the track's larger side) */
#define LOITER_SECS_MIN 5
#define LOITER_SECS_DEF 30              /* cameras[].loiter_s 0 (a camera from before it) */
#define LOITER_SECS_MAX 3600

enum { LOITER_PERSON = 1u, LOITER_VEHICLE = 2u };

typedef struct {
    det_box_t b;                        /* fractions of the picture */
    unsigned  cls;                      /* LOITER_PERSON or LOITER_VEHICLE */
} loiter_obj_t;

typedef struct {
    int       secs;                     /* staying this long is loitering */
    unsigned  kinds;                    /* LOITER_* watched */
    int       has_area;                 /* 0: the whole picture */
    det_box_t area;
} loiter_cfg_t;

typedef struct {
    uint16_t  id;                       /* never 0 */
    uint8_t   cls;
    uint8_t   fired;                    /* reported as loitering since its clock started */
    det_box_t b;                        /* its last box */
    int64_t   seen_ms;                  /* last seen */
    int64_t   in_ms;                    /* its clock: inside the area since (0: not inside) */
    int64_t   out_ms;                   /* outside the area since, while its clock runs (0: inside) */
    int       hits, misses;
} loiter_track_t;

typedef struct {
    loiter_track_t t[LOITER_TRACKS];
    int            n;
    uint16_t       next_id;
} loiter_trk_t;

typedef struct {
    uint16_t  id;
    unsigned  cls;
    det_box_t b;
    int       secs;                     /* it has stayed so far */
    int       first;                    /* the update it became loitering */
} loiter_hit_t;

/* One update at `now_ms` with the `n` objects seen (classes not in
 * c->kinds are left out). `whole`: they are everything a look saw (the
 * recorder's), else only what was reported (a camera's box). The tracks
 * loitering now into `hits` (at most `max`): how many. */
int loiter_update(loiter_trk_t *t, const loiter_cfg_t *c, const loiter_obj_t *o, int n, int whole, int64_t now_ms,
                  loiter_hit_t *hits, int max);

/* The point of `b` that is in the area or not: a person's feet, a vehicle's centre. */
void loiter_foot(const det_box_t *b, unsigned cls, float *x, float *y);

/* cameras[].loiter_area: "" (the whole picture) or "x,y,w,h" fractions.
 * 0 with *has and *a, or -1. And its check (schema_check_fn). */
int loiter_area_parse(const char *s, int *has, det_box_t *a);
int loiter_area_check(const char *value, char *msg, size_t cap);
/* cameras[].loiter_kinds: "people", "vehicles", "both" -> LOITER_* */
unsigned loiter_kinds_of(const char *s);
/* Its check (schema_check_fn): "", "both", "people", "vehicles"; a camera
 * made in code before the setting (-c on the command line) has "". */
int loiter_kinds_check(const char *value, char *msg, size_t cap);

/* ---- the running vigild ------------------------------------------------------------------ */

/* The settings in force (the main thread): a camera is watched while its
 * Recorder events Loitering rule (rec_loiter) is switched on. */
void loiter_apply(const vigil_config_t *c);
/* Is channel `ch` (0-based) watched, and for what (LOITER_*; 0 not)? */
unsigned loiter_watching(int ch);
/* A look of the recorder at channel `ch`: everything it found. Its
 * detection thread. */
void loiter_look(int ch, const loiter_obj_t *o, int n, int64_t now_ms);
/* A box the camera sent (det_box.h's, REC_EV_* type). Any thread. */
void loiter_cam_box(int ch, int type, const det_box_t *b);
/* Forget every track (tests). */
void loiter_reset(void);

#endif /* LOITER_H */
