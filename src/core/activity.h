/* SPDX-License-Identifier: GPL-3.0-or-later */
/* activity.h — where in each camera's picture things happen, by the hour:
 * the heatmap's counts (docs/recording.md, "Activity grids"; the AI
 * menu's Heatmap).
 *
 * The picture is ACT_W x ACT_H cells. For each camera and kind (motion,
 * people, vehicles: det_box.h's DET_GRID_*), a cell counts the seconds in
 * which a detection of that kind covered it (its centre inside a box, or
 * the cell holding a box's centre), or, for motion, a block of the motion
 * map (det_motion_map: Novatek's DEI) moved over it. A second is counted
 * once however many boxes or pictures fell in it, so a camera that sends
 * a box a frame and one that is polled once a second count alike.
 *
 * People and vehicles that stay put count only their first ACT_STILL_S
 * seconds there (act_track_count): a box at much the same place
 * (ACT_SAME_IOU of overlap) as one seen in the last ACT_GONE_S seconds is the
 * same thing standing still. A parked car would otherwise count every
 * second of the day and be the heatmap's hottest spot; what moves is
 * counted for all its time, since each move puts it somewhere new.
 *
 * Kept in RAM per camera with activity (the hour's counts, a second's
 * cells being gathered), written as the hour turns and when vigild stops
 * (a crash loses the hour going on: one record an hour, not a pile of
 * partial ones, and no rounding up of them), as records appended to a
 * file a day:
 *
 *   vigil-activity/            beside the recordings, as vigil-images
 *     YYYYMMDD.act             (local day of each record's hour)
 *
 * The file: a 16-byte header "VGAC", u16 version 1, u8 ACT_W, u8 ACT_H,
 * zeros; then records, each
 *   u16 length (the whole record's), u8 camera (the store's number,
 *   1-based: rec_ids.h), u8 kind, u32 hour (Unix s, a multiple of 3600),
 *   u8 shift, u8 encoding, u16 cells not 0, then the cells' values:
 *   encoding 0, ACT_CELLS bytes; 1, a bitmap of the cells not 0
 *   (ACT_CELLS / 8 bytes, bit c of byte c / 8) and a byte for each in
 *   order; the smaller is written. A cell is its value << shift (shift
 *   the least that fits the largest into a byte, rounded up so nothing
 *   seen becomes 0). Then a CRC32C (from 0) of all before it.
 * Records add up: an hour may have several (vigild restarted in it). A torn last
 * record (a power cut) fails its CRC: the file is read to there, and the
 * writer cuts it there before appending. Days are removed oldest first
 * beyond ACT_KEEP_DAYS or ACT_KEEP_BYTES.
 *
 * They are kept with the recordings: without a recording disk (none
 * found by the writer, which looks every ACT_LOOK_S) nothing is gathered,
 * in RAM either, and what was held is dropped.
 *
 * Hours are UTC's: a time zone a half hour off puts its records' hours
 * half an hour from the local ones.
 */
#ifndef ACTIVITY_H
#define ACTIVITY_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "det_box.h"

#define ACT_W        32
#define ACT_H        18
#define ACT_CELLS    (ACT_W * ACT_H)
#define ACT_BYTES    (ACT_CELLS / 8)
#define ACT_KINDS    DET_GRID_KINDS
#define ACT_CAMS     64
#define ACT_DIR      "vigil-activity"
#define ACT_LOOK_S   10                 /* how often the writer looks for the recording disk */
#define ACT_KEEP_DAYS 400
#define ACT_KEEP_BYTES (64u << 20)
#define ACT_HDR      16
#define ACT_REC_MAX  (12 + ACT_CELLS + 4)

/* ---- pure: cells, records ------------------------------------------------------------- */

/* The cells box `b` covers, set in `bits` (OR'ed). */
void act_box_bits(uint8_t bits[ACT_BYTES], const det_box_t *b);
/* The cells under the moved blocks of a rows x cols map, set in `bits`. */
void act_map_bits(uint8_t bits[ACT_BYTES], const uint32_t *map, int rows, int cols);
/* bits into counts (saturating). */
void act_bits_add(uint16_t n[ACT_CELLS], const uint8_t bits[ACT_BYTES]);

/* Things standing still, per camera and kind: where each came to rest
 * and since when. */
#define ACT_TRACKS   16                 /* per camera and kind; the least recently seen goes */
#define ACT_STILL_S  10                 /* a thing at rest counted for its first seconds there */
#define ACT_GONE_S   10                 /* unseen this long: gone, a box there again is new (the
                                         * recorder looks at least every 3 s: detgate.h) */
#define ACT_SAME_IOU 0.5f               /* this much overlap with where it rests: not moved */
typedef struct {
    det_box_t at;                       /* where it came to rest */
    uint32_t  since, seen;              /* came to rest, last seen; seen 0: a free slot */
} act_track_t;
/* Box `b` at `t` against the tracks: 1 count it (new, moved, or not yet
 * ACT_STILL_S at rest), 0 not (standing still longer). */
int act_track_count(act_track_t tr[ACT_TRACKS], const det_box_t *b, uint32_t t);

/* A record of `n` into `out` (ACT_REC_MAX bytes): its length, 0 when all
 * of n is 0 (nothing to write). */
size_t act_rec_encode(int cam, int kind, uint32_t hour, const uint16_t n[ACT_CELLS], uint8_t *out);

typedef struct {
    int      cam, kind;
    uint32_t hour;
} act_rec_t;
/* The record at in[0, len): its length with `r`, its cells added into
 * `add` (may be NULL); 0 when there is not a whole one, -1 a bad one. */
long act_rec_decode(const uint8_t *in, size_t len, act_rec_t *r, uint32_t add[ACT_CELLS]);

/* The file header. */
void act_hdr_encode(uint8_t out[ACT_HDR]);
int  act_hdr_ok(const uint8_t in[ACT_HDR]);

/* Sums under `root`: the records of store camera `cam1` (1-based) whose
 * hour overlaps [from, to), each kind's into out[kind] (added). How many
 * records, or -1 (no such directory). */
int act_read(const char *root, int cam1, time_t from, time_t to, uint32_t out[ACT_KINDS][ACT_CELLS]);

/* The grid's day file of `hour` under `root` ("<root>/YYYYMMDD.act"). */
void act_day_path(const char *root, uint32_t hour, char *out, size_t cap);

/* ---- the running vigild ------------------------------------------------------------------ */

/* A box of kind `kind` (DET_GRID_*) of channel `ch` (0-based) at `t`;
 * a motion map. Any thread (det_box.h calls them). */
void activity_box(int ch, int kind, const det_box_t *b, time_t t);
void activity_map(int ch, const uint32_t *map, int rows, int cols, time_t t);

/* The writer thread. 0, or -1. activity_stop writes what is held. */
int  activity_start(void);
void activity_stop(void);
/* Write what is held now, the hour going on too (tests; the thread writes
 * the hours that ended, and all of it as it stops). */
void activity_flush(void);

/* Channel `ch1`'s (1-based) counts over [from, to): the files' and what
 * is held in RAM, out[kind][cell] (zeroed first). 0, or -1 (none kept:
 * no recording disk; out all 0). */
int  activity_sum(int ch1, time_t from, time_t to, uint32_t out[ACT_KINDS][ACT_CELLS]);

/* Where the grids are now: 0 with `out`, or -1. */
int  activity_root(char *out, size_t cap);
/* Tests: keep them in `root` (NULL: back to the recording disk). */
void activity_force(const char *root);
/* Forget what is held, unwritten (tests). */
void activity_reset(void);

#endif /* ACTIVITY_H */
