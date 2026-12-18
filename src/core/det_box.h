/* SPDX-License-Identifier: GPL-3.0-or-later */
/* det_box.h — where in the picture the cameras' detections are: the
 * boxes every source gives (docs/recording.md, "Detection boxes"), in one
 * form, to the two places that keep them.
 *
 * Sources, each turned into fractions of the picture here:
 *   XM's AI push (ai_push.h)      the target's box, in the frame's pixels
 *   OpenIPC majestic's feed        "r": [x, y, w, h, class, score(, track)]
 *     (plate_majestic.h)           in main-stream pixels, the event's w, h
 *   ONVIF analytics metadata       tt:Object's tt:BoundingBox, in ONVIF's
 *     (det_onvif.h)                frame (-1..1, y up) or pixels behind a
 *                                  tt:Transformation
 *   Dahua's IVS events             Object.BoundingBox [x0, y0, x1, y1] in
 *     (dahua_proto.h)              Dahua's 8192 x 8192 frame
 *   Hikvision's smart events       the rule's region (RegionCoordinates,
 *     (hik_proto.h)                0..1000, y up): where the event was
 *                                  set to be found, not the object
 *   the recorder's own (recdet.h)  the network's boxes, fractions already
 *
 * Where they go:
 *   the store's boxes' log         with the events, for Event search's
 *     (rec_store_box_at)           area filter: a box a second at most per
 *                                  camera and type, fewer while it stays
 *                                  (det_box_thin)
 *   the activity grid (activity.h) every box, a camera's cells counted
 *                                  once a second per kind, for the heatmap
 * A plain motion alarm has no box and gives none. A rule's region
 * (DET_BOX_REGION) goes to the log only: it says where the event was, not
 * where something moved.
 */
#ifndef DET_BOX_H
#define DET_BOX_H

#include <stdint.h>
#include <time.h>

/* A box, fractions of the picture's width and height from its top left. */
typedef struct {
    float x, y, w, h;
} det_box_t;

/* The box of pixels (x, y, w, h) of a picture pic_w x pic_h, cut to the
 * picture. 0, or -1 (no picture size, or nothing of it in the picture). */
int det_box_px(det_box_t *o, double x, double y, double w, double h, double pic_w, double pic_h);
/* The box of corners (x0, y0) .. (x1, y1) in a frame span_x x span_y (in
 * either order), cut to the picture. 0, or -1. */
int det_box_corners(det_box_t *o, double x0, double y0, double x1, double y1, double span_x, double span_y);

/* 0..255 each (rec_box_t's), and back. A box is at least 1 x 1. */
void det_box_q(const det_box_t *b, uint8_t q[4]);
void det_box_dq(const uint8_t q[4], det_box_t *b);

/* Do they overlap (by any area)? */
int det_box_overlap(const det_box_t *a, const det_box_t *b);
/* Their intersection over their union, 0..1. */
float det_box_iou(const det_box_t *a, const det_box_t *b);

/* The kinds of the activity grid: a type's (REC_EV_*), or -1 (none: an
 * animal, a line crossed with no class said, a tamper). */
enum { DET_GRID_MOTION = 0, DET_GRID_PEOPLE, DET_GRID_VEHICLES, DET_GRID_KINDS };
int det_grid_kind(int rec_type);

/* The boxes' log's thinning, per camera and type: a box is kept when
 * there was none, DET_THIN_S since the last kept, or a second since and
 * it moved (less than half of it on the last). 1 keep (and `last`
 * updated), 0 not. */
#define DET_THIN_S 10
typedef struct {
    time_t    t;                        /* 0 none */
    det_box_t b;
} det_box_last_t;
int det_box_thin(det_box_last_t *last, const det_box_t *b, time_t t);

/* Flags. */
#define DET_BOX_REGION  1u              /* a rule's region: the log only */
#define DET_BOX_PEOPLE  2u              /* the object is a person (a line crossed by one): the */
#define DET_BOX_VEHICLE 4u              /* grid's people, vehicles, whatever its event's type */
#define DET_BOX_OWN     8u              /* the recorder's own (recdet.h, loiter.h): not fed to loitering again */

/* A detection of channel `ch` (0-based) of type `type` (REC_EV_*) at box
 * `b`, now or at `t`. Any thread; quick (no disk). */
void det_box_report(int ch, int type, const det_box_t *b, unsigned flags);
void det_box_report_at(int ch, int type, const det_box_t *b, unsigned flags, time_t t);

/* The pictures' motion map of channel `ch` (rows x cols blocks, bit c of
 * map[r] block (r, c) moved, the scene's habitual blocks left out): the
 * activity grid's motion, and the moved blocks' bounds a motion box for
 * the log (thinned as any). Any thread. */
void det_motion_map(int ch, const uint32_t *map, int rows, int cols, time_t t);

/* Where the log's boxes go (the store's; NULL: nowhere), called on the
 * reporting thread with a box det_box_thin kept. */
typedef void (*det_box_sink_fn)(int ch, int type, const det_box_t *b, time_t t);
void det_box_set_sink(det_box_sink_fn fn);

/* Forget the thinning's last boxes (tests). */
void det_box_reset(void);

#endif /* DET_BOX_H */
