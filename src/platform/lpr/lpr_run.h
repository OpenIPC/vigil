/* SPDX-License-Identifier: GPL-3.0-or-later */
/* lpr_run.h — licence plates beside the recorder's detection, whatever
 * engine runs the networks (docs/detection.md, "Licence plates").
 *
 * A platform's backend runs the three networks (the plate spotter, the
 * recognizer's spatial transformer and its backbone); everything between
 * and after them is here and in lpr.c, on the host as on a board:
 *
 *   - one reader (LprReader) holds the models, shared by every camera;
 *   - each camera read (LprChan) tracks the vehicles its detector found,
 *     aims the next look at one still to be read (lpr_chan_aim), reads
 *     the platform's picture of it (lpr_chan_read: LPR_ROI_W x LPR_ROI_H
 *     NV12 of aim->roi), votes the reads of each vehicle, and hands out
 *     what it decided (lpr_chan_take): a confirmed plate, or the best
 *     guess at one whose vehicle left unconfirmed.
 *
 * One thread at a time: the platform's look. */
#ifndef LPR_RUN_H
#define LPR_RUN_H

#include <stdbool.h>
#include <stdint.h>

#include "lpr.h"
#include "lpr_compat.h"

/* The networks, as a backend runs them. Each adds the engine time it took
 * to `us`. The maps it hands back are int16 NHWC with a scale (LprMap)
 * and stay valid until its next call. */
typedef struct {
    void *be;
    /* The models' file extension (".nvtm"). */
    const char *ext;
    /* The STN is split, its head a file beside it (lpr_head.h). */
    bool stn_head;
    /* The pictures are BT.601 already, so a crop is not converted. */
    bool bt601;
    /* Where the spotter's input goes: LPR_SPOT_W x LPR_SPOT_H NV12, packed. */
    uint8_t *(*spot_in)(void *be);
    bool (*spot)(void *be, LprMap *s8, LprMap *s16, uint64_t *us);
    /* `crop`: LPR_CROP_W x LPR_CROP_H x 3, packed. `raw`: 2 * LPR_K. */
    bool (*stn)(void *be, const uint8_t *crop, float *raw, uint64_t *us);
    /* `rect`: LPR_RECT_W x LPR_RECT_H x 3, packed. */
    bool (*rec)(void *be, const uint8_t *rect, LprMap *feat, LprMap *proj, uint64_t *us);
    /* Gives `be` back when the reader closes; NULL when nothing is owned. */
    void (*free)(void *be);
} LprBackend;

/* A model set's files: spotter, STN, recognizer (networks ending in the
 * backend's extension) and the CPU's decoder. */
enum { LPR_MODEL_FILES = 4 };
#define LPR_PATH 256

typedef struct {
    char manifest[LPR_PATH];        /* "" for the first models, which have none */
    char path[LPR_MODEL_FILES][LPR_PATH];
} LprFiles;

/* The files of the set whose manifest is `manifest` (a plain file name in
 * `dir`; NULL or "" for the first models' fixed names there): true when all
 * are there (networks ending in `ext`, with `stn_head` the STN's head
 * beside it), saying what is missing when `log`. */
bool lpr_set_files(const char *dir, const char *manifest, const char *ext, bool stn_head, bool log, LprFiles *out);

typedef struct LprReader LprReader;

/* The backend with the model `f` names: its manifest (alphabet, formats,
 * country head), decoder and spline. NULL, saying why; the backend is the
 * reader's from here, given back through its `free` either way. */
LprReader *lpr_reader_open(const LprBackend *be, const char *dir, const LprFiles *f);
void lpr_reader_close(LprReader *r);
/* Engine time spent and looks read since the last call, then zero. */
void lpr_reader_stats(LprReader *r, uint64_t *engine_us, uint64_t *looks);

/* What a camera's reads decided. */
typedef struct {
    char     text[LPR_TEXT_MAX];
    int      conf;                  /* 0..100 */
    char     region[LPR_REGION_CODE]; /* "nl", "ru"; "" without a country head */
    int      region_conf;
    bool     unconfirmed;           /* the best guess of a vehicle that left unconfirmed */
    LprRect  plate;                 /* the picture's pixels */
    LprRect  vehicle;               /* the vehicle (the plate, unconfirmed) */
    uint32_t vehicle_id;            /* the tracker's, 0 none */
    uint64_t pts_us;                /* the picture's, 0 unknown */
} LprOut;

typedef struct LprChan LprChan;

/* A camera's reads, of a picture `w` x `h`; NULL without memory. */
LprChan *lpr_chan_new(int w, int h);
void lpr_chan_free(LprChan *c);
/* Whether `c` reads pictures of `w` x `h` (another size: a new LprChan). */
int lpr_chan_size_is(const LprChan *c, int w, int h);

/* After a look: `boxes` (the picture's pixels, ACLASS_*, scores 0..1)
 * are what the detector found in that picture at `now_ms`
 * (CLOCK_MONOTONIC). The vehicles among them are tracked; true with one
 * to read now, its picture to take of aim->roi. */
bool lpr_chan_aim(LprChan *c, const DetectBox *boxes, int n, uint64_t now_ms, LprAim *aim);

/* Reading from keyframes asked of the camera: its looks are of another
 * picture (the sub-stream), and the picture to read comes later (its main
 * stream's next keyframe). After each look, lpr_chan_track: the vehicles
 * tracked as lpr_chan_aim does (boxes in the reading picture's pixels,
 * lpr_box_scale); LPR_TRACK_DUE when one is due a read, so the keyframe
 * is to be read; LPR_TRACK_SOON when none is but a vehicle only just seen
 * (a sure box at least min_w wide, its track not confirmed: due from the
 * next look) will be, so a keyframe is worth asking for now. With the
 * keyframe, lpr_chan_aim_at for each vehicle to read in it (up to
 * LPR_KEY_READS a keyframe), then lpr_chan_read as usual. */
#define LPR_KEY_READS    2
#define LPR_AHEAD_MAX_MS 1000       /* a track's box moved on by its speed this far in time, at most */
#define LPR_TRACK_SURE   0.5f       /* a box this sure starts a track (track.h's default high) */
/* A track missed this long is dropped (track.h's default is 2000): longer
 * than the recorder's looks at a still picture are apart, its gate's
 * forced cycle every 3 s (src/core/detgate.h) at a camera's slowest rate,
 * so a parked car keeps its id, its plate and its re-check back-off from
 * one cycle to the next instead of being a new car, due a read, each time */
#define LPR_TRACK_LOST_MS 5000
/* LPR_TRACK_DUE_QUIET: due, but only parked cars' re-checks (lpr_vote_quiet):
 * the camera's own next keyframe will do, none is asked for. */
enum { LPR_TRACK_NONE = 0, LPR_TRACK_SOON = 1, LPR_TRACK_DUE = 2, LPR_TRACK_DUE_QUIET = 3 };
int lpr_chan_track(LprChan *c, const DetectBox *boxes, int n, uint64_t now_ms);
/* How many vehicles the last look (lpr_chan_track or lpr_chan_aim) saw
 * for the first time: sure, wide enough to read, due from the look that
 * sees them again. */
int lpr_chan_fresh(const LprChan *c);
/* The next vehicle to read in the keyframe that came at `at_ms` (the same
 * clock as the looks'): the last look's boxes moved on (or back) to that
 * time at their tracks' speed (lpr_box_at), the vehicles already aimed at
 * in it, and those first seen after it, left out. True with one, its aim filled. */
bool lpr_chan_aim_at(LprChan *c, uint64_t at_ms, LprAim *aim);
/* `box` moved by (vx, vy) pixels a second over `dt_ms` (at most
 * LPR_AHEAD_MAX_MS either way), kept whole in a w x h picture. */
LprRect lpr_box_at(LprRect box, float vx, float vy, int64_t dt_ms, int w, int h);
/* A box x0, y0 - x1, y1 in a from_w x from_h picture (a detector's input,
 * the sub-stream's picture scaled to it) in a w x h one's pixels (the main
 * stream's: the same view at another size), cut to it; a vehicle's. */
DetectBox lpr_box_scale(float x0, float y0, float x1, float y1, int from_w, int from_h, int w, int h, float score);

/* The aim's picture could not be taken: a look that found nothing. */
void lpr_chan_refused(LprChan *c, const LprAim *aim, uint64_t now_ms);

/* Reads the plate in `nv12`, LPR_ROI_W x LPR_ROI_H, the picture of
 * aim->roi. False when a network did not run (the look counts as empty). */
bool lpr_chan_read(LprReader *r, LprChan *c, const LprAim *aim, const uint8_t *nv12, uint64_t pts_us,
                   uint64_t now_ms);

/* The next thing decided, into *out: true while there is one. */
bool lpr_chan_take(LprChan *c, LprOut *out);

#endif /* LPR_RUN_H */
