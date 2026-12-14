/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

/* A multi-object tracker over detection boxes: which box in this frame is
 * which object of the last, as a stable id per object.
 *
 * ByteTrack's scheme, for the few dozen boxes a camera frame holds. Each track
 * predicts where its box is now -- a constant-velocity Kalman filter per box
 * coordinate, advanced by the real time since its last frame, since a
 * motion-gated detector's frames do not come at a fixed rate -- and the boxes
 * are assigned to tracks by overlap, optimally, in three rounds:
 *   1. confident boxes to established tracks (seen this run, or recently lost);
 *   2. the weaker boxes left to the established tracks left, so a person
 *      half-hidden behind a shelf keeps their id instead of losing it;
 *   3. the confident boxes left to tracks that have not yet been confirmed.
 * A box only ever joins a track of its own class. A confident box nothing
 * claims starts a track, which is confirmed -- given an id the outside sees --
 * when it is seen again; a track missed for longer than the lost time is
 * dropped. Weak boxes never start a track.
 *
 * Pure and single-threaded: the caller owns one tracker per stream of frames. */

#include "lpr_compat.h"

#include <stdbool.h>
#include <stdint.h>

#define DETECT_TRACK_MAX 64
/* How far a track's foot point has to go from where it last stood, as a
 * share of its box's smaller side, to have moved: a box's own jitter, on a
 * parked car or on clothes on a car seat the detector half takes for a
 * person, stays well inside it. Counting's COUNT_MOVED is the same rule. */
#define DETECT_TRACK_MOVED 0.5f

typedef struct {
    float high;    /* score from which a box is confident; at most this */
    float low;     /* score below which a box is ignored */
    int confirm;   /* hits a new track needs before it has an id */
    int lost_ms;   /* how long a missed track is kept */
} DetectTrackerParams;

typedef struct {
    uint16_t id;             /* never 0 */
    uint8_t cls;             /* enum AnalyticsClass */
    float x, y, w, h;        /* the filtered box, main-stream pixels */
    float vx, vy;            /* its centre's velocity, pixels a second */
    float score;             /* of the last box it took */
    int64_t first_ms, last_ms;  /* first and last frame that saw it */
    int hits;                /* frames that saw it */
    bool seen;               /* this frame saw it */
    /* Whether it has ever gone DETECT_TRACK_MOVED from where it stood, and
     * the frame it last did: where it stands is then where it got to. */
    bool moved;
    int64_t moved_ms;
} DetectTrack;

typedef struct DetectTracker DetectTracker;

/* NULL params: high 0.5, low 0.1, confirm 2, lost_ms 2000. */
DetectTracker *detect_tracker_new(const DetectTrackerParams *p);
void detect_tracker_free(DetectTracker *t);
/* Forget every track (a new view, a restart); ids carry on from where they
 * were, so one is never reused for another object soon after. */
void detect_tracker_reset(DetectTracker *t);

/* One frame at `now_ms` (CLOCK_MONOTONIC): `boxes` with their own scores and
 * classes. Writes each box's track id to ids[i], 0 for a box that belongs to
 * no confirmed track (a weak box, or a track not yet confirmed). Returns how
 * many confirmed tracks are alive, seen this frame or not. */
int detect_tracker_update(DetectTracker *t, const DetectBox *boxes, int n, int64_t now_ms,
    uint16_t *ids);

/* The confirmed tracks alive, up to `max`; returns how many. */
int detect_tracker_tracks(const DetectTracker *t, DetectTrack *out, int max);
