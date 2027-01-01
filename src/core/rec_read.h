/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rec_read.h — questions to a recording pool and the video it gives back
 * (docs/recording.md, "Reading"): from the chunk table in RAM, the event
 * log and, for one chunk at a time, its fragment table. Any thread.
 *
 * The pool may be a view over several (rec_store_pool: every recording
 * target, rec_pool_t.members): the answers are then merged, in time
 * order, as if from one pool. A stretch held twice (a redundant copy, a
 * stream handed from one target to another) is given once; the events
 * logged on several targets are given once. A target that went offline
 * keeps its chunks in the days and spans, but its video is not read
 * (rec_plan_t.offline).
 *
 * Times are UTC microseconds; cameras are 1-based, streams 0 main, 1 sub.
 */
#ifndef REC_READ_H
#define REC_READ_H

#include <stddef.h>
#include <stdint.h>

#include "mp4.h"
#include "rec_pool.h"

/* The pools a query reads: a view's members, else the pool itself.
 * Returns how many (at most `max`). */
int rec_pool_members(rec_pool_t *p, rec_pool_t **out, int max);
/* Days of `year`-`month` (local time) with video: bit d-1 for day d. */
int rec_q_days(rec_pool_t *p, int cam, int stream, int year, int month, uint32_t *mask);

typedef struct {
    uint64_t from_us, to_us;
} rec_span_t;

/* The recorded spans inside [from, to), in time order (*out malloc'ed);
 * returns how many, or -1. Stream REC_AUTO: those of either stream,
 * joined (what Auto plays). */
int rec_q_spans(rec_pool_t *p, int cam, int stream, uint64_t from_us, uint64_t to_us, rec_span_t **out);
/* The same of one stream, only what can be read now (no target offline). */
int rec_q_spans_online(rec_pool_t *p, int cam, int stream, uint64_t from_us, uint64_t to_us, rec_span_t **out);

/* Auto: what a player of several cameras at once plays of a camera
 * (docs/recording.md "Auto"), the sub-stream where it has video at the
 * time, else the main stream; between recordings, whichever comes first
 * that way. REC_AUTO in place of a stream: the spans of either
 * (rec_q_spans). */
#define REC_AUTO REC_STREAMS
/* The stream Auto plays at `at` going forward (dir > 0: what is recorded
 * from `at`) or back (dir < 0: what is recorded before it): 0 main, 1
 * sub, or -1 neither (nothing that way). *bound: where the answer may
 * change next, after `at` forward and before it back (UINT64_MAX / 0:
 * nothing known). From the chunk table and, within an hour of `at`, the
 * fragment tables. */
int rec_q_auto(rec_pool_t *p, int cam, uint64_t at_us, int dir, uint64_t *bound_us);

/* The segments of a stream (record.block, docs/recording.md "Segments"):
 * what a recording is listed and backed up as, vendors' files. A
 * segment starts at a fragment marked REC_FRAG_SEG, or after a gap; it
 * ends where the next starts or at a gap. Those overlapping [from, to),
 * in time order, whole (one that began more than 6 h before `from` from
 * there), each with its bytes (from the fragment table, the chunk table
 * where it was not read), its kind and the event types in it
 * (*out malloc'ed); how many, or -1. */
typedef struct {
    uint64_t from_us, to_us;
    uint64_t bytes;
    int      event;                     /* recorded for an event; 0 all the time */
    unsigned events;                    /* bit t: an event of type t (REC_EV_*) during it */
} rec_seg_t;
int rec_q_segments(rec_pool_t *p, int cam, int stream, uint64_t from_us, uint64_t to_us, rec_seg_t **out);

/* Events (camera 0 / type 0: any) starting in [from, to), oldest first or
 * newest first, at most `limit` (*out malloc'ed). */
int rec_q_events(rec_pool_t *p, int cam, int type, uint64_t from_us, uint64_t to_us, int newest_first, int limit,
                 rec_event_t **out);

/* Licence plates (camera 0: any) read in [from, to) whose text holds
 * `match` (plate_match: look-alikes, case, spaces; NULL or "": any),
 * oldest first or newest first, at most `limit` (*out malloc'ed), each
 * with the chunk its event fell in (REC_NONE: not recorded). */
typedef struct {
    rec_plate_t pl;
    uint32_t    chunk;
} rec_plate_q_t;
int rec_q_plates(rec_pool_t *p, int cam, uint64_t from_us, uint64_t to_us, const char *match, int newest_first,
                 int limit, rec_plate_q_t **out);
/* The plate of a REC_EV_PLATE event. 0 with `out`, or -1 (its text is not
 * in the plates' log). */
int rec_q_plate_of(rec_pool_t *p, const rec_event_t *e, rec_plate_t *out);

/* Detections' boxes (camera 0: any) seen in [from, to) (wall-clock
 * seconds, the boxes' resolution), in time order, at most `limit` (*out
 * malloc'ed); how many, or -1. A box logged on several targets is given
 * once. */
int rec_q_boxes(rec_pool_t *p, int cam, uint64_t from_us, uint64_t to_us, int limit, rec_box_t **out);

/* A fragment to send. */
typedef struct {
    uint32_t chunk, use, off, size;     /* size: moof + mdat */
    uint64_t chunk_start_us;
    uint32_t t_ms, dur_ms;
    uint8_t  key, gap;
    uint8_t  src;                       /* the member pool of a view (rec_piece_pool) */
    uint8_t  ps;                        /* rec_q_plan_step: which of the plan's parameter sets; 0 its init's */
} rec_piece_t;

/* The pool a piece of a plan is read from. */
rec_pool_t *rec_piece_pool(rec_pool_t *p, const rec_piece_t *x);

typedef struct {
    rec_piece_t *p;
    int          n;
    uint8_t     *init;                  /* the first chunk's init segment */
    uint32_t     init_len;
    char         codecs[64];            /* video, and the sound's when MSE takes it */
    unsigned     arate;                 /* the sound's rate (track 2's timescale); 0: none */
    int          amse;                  /* ... and MSE takes it (AAC, Opus; not G.711) */
    uint16_t     width, height;
    int          format_change;         /* stopped at a chunk of another format: at next_us */
    uint64_t     next_us;               /* where the fragments after these start (0: none known) */
    int64_t      first_tick;            /* the first fragment's decode time, absolute 90 kHz */
    uint64_t     bytes;                 /* the fragments' bytes */
    int          offline;               /* chunks in the range on a target that is offline were left out:
                                           REC_PLAN_OFFLINE, and REC_PLAN_OFFLINE_FIRST when one of them
                                           comes before the first piece (`from` falls into it) */
    struct {                            /* rec_q_plan_step: the init segments of the same codec and size */
        uint8_t *init;                  /* but other parameter sets than `init`'s: piece.ps - 1 */
        uint32_t len;
    }           *alt;
    int          n_alt;
} rec_plan_t;

enum { REC_PLAN_OFFLINE = 1, REC_PLAN_OFFLINE_FIRST = 2 };

/* The fragments of a stream for [from, to): from the one holding `from`
 * (back to its keyframe), or with `cont` from the first starting at or
 * after `from` (a player asking for what follows); at most `max` (0: no
 * limit). Stops at a change of format. 0 (pl->n may be 0), or -1. */
int  rec_q_plan(rec_pool_t *p, int cam, int stream, uint64_t from_us, uint64_t to_us, int max, int cont,
                rec_plan_t *pl);
void rec_plan_free(rec_plan_t *pl);
/* Several ranges of a stream, in time order, as one plan: what is between
 * them left out (sent with REC_GAPS_REMOVE: one continuous file). Stops as
 * rec_q_plan does, at a change of format between them too; `cont`, the
 * first range starting where that was: only what starts from there. */
int  rec_q_plan_ranges(rec_pool_t *p, int cam, int stream, const rec_span_t *r, int n, int max, int cont,
                       rec_plan_t *pl);

/* One keyframe's fragment every `step_us` of recorded time in [from, to),
 * at most `max`: a gap in the recording takes no steps. `pick` (NULL:
 * any): only those starting where it says so (a, b its own). Reads a
 * chunk's table only where a picture is due in it. Stops where the codec
 * or the picture's size changes; the same picture with other parameter
 * sets (a camera changes them with its bitrate) goes on, the piece saying
 * whose (piece.ps, pl->alt), and its sound does not matter. 0, or -1. */
int  rec_q_plan_step(rec_pool_t *p, int cam, int stream, uint64_t from_us, uint64_t to_us, uint64_t step_us, int max,
                     int (*pick)(uint64_t us, int a, int b), int a, int b, rec_plan_t *pl);
/* The size of the picture fragment `x` starts with. 0, or -1. */
int  rec_q_key_size(rec_pool_t *p, const rec_piece_t *x, uint32_t *size);

/* Where a plan's fragments go: 0 to go on, -1 to stop. */
typedef int (*rec_sink_fn)(void *user, const void *data, size_t len);

enum { REC_GAPS_KEEP = 0, REC_GAPS_REMOVE = 1 };
/* With either: leave the sound out (its traf turned into a 'free' box),
 * for a player given the init without it (mp4_init_drop_audio). */
#define REC_SEND_NO_AUDIO 0x10
/* Keyframes only, for playing fast: each fragment that starts with one
 * as a fragment of that picture alone, lasting its whole GOP (the
 * fragments after it that do not start with a keyframe too; its sound
 * left out); the others left out. */
#define REC_SEND_KEYS     0x20
/* Nothing read but the moofs: `fn` gets NULL and each length, for the
 * size of what REC_SEND_KEYS sends (a Content-Length). */
#define REC_SEND_SIZE     0x40

/* The plan's fragments, their decode times re-based: KEEP, absolute time
 * less `base_tick` (gaps stay on the clock); REMOVE, one after the other;
 * the sound's kept where it was against the pictures.
 * Sequence numbers from `seq0`. 0, or -1 (a read failed, a chunk was
 * reused meanwhile, or the sink stopped). */
int rec_q_send(rec_pool_t *p, const rec_plan_t *pl, int64_t base_tick, int gaps, uint32_t seq0, rec_sink_fn fn,
               void *user);

/* A fragment read back for a player of its own (the screen's playback,
 * playback.h): its moof parsed and its samples, NAL units with 4-byte
 * lengths as stored. */
typedef struct {
    uint8_t   *buf;                     /* the moof, then the samples read (malloc'ed) */
    size_t     len;
    mp4_moof_t m;
    uint32_t   data_at;                 /* the first sample, in buf */
    uint32_t   n;                       /* samples in buf: m.n, or 1 */
    int64_t    tick;                    /* the first sample's decode time, absolute 90 kHz */
} rec_frag_data_t;

/* Fragment `x` of a plan: every sample, or with `first_only` the moof and
 * its first sample only (the keyframe a fragment starts with: how fast
 * forward and reverse read a fraction of the video). 0, or -1 (a read
 * failed, the chunk was reused meanwhile). */
int  rec_q_read(rec_pool_t *p, const rec_piece_t *x, int first_only, rec_frag_data_t *out);
void rec_frag_data_free(rec_frag_data_t *d);

/* A still of a recording: the first keyframe of camera `cam`'s stream
 * `stream` starting in [at, at + within) (the one holding `at` when none
 * does), as one Annex-B access unit with its parameter sets in front
 * (*au malloc'ed, *len), what hal_dec_still takes, with its codec, its
 * SPS's size and where it is (*key_us). 0, or -1 (nothing recorded there,
 * a read failed). */
int rec_q_keyframe(rec_pool_t *p, int cam, int stream, uint64_t at_us, uint64_t within_us, uint8_t **au, size_t *len,
                   vg_codec_t *codec, vg_stream_info_t *si, uint64_t *key_us);

/* An export's init segment: the plan's, with an edit list that starts
 * the picture at `from` and ends it at `to` (on the plan's clock after
 * REMOVE when `gaps` says so). */
int rec_q_export_init(const rec_plan_t *pl, uint64_t from_us, uint64_t to_us, int gaps, mp4_buf_t *out);

/* An export's segment index ('sidx'), placed right after its init
 * segment: each fragment's size and how long it lasts on the export's
 * clock (to the next one when the gaps are kept), so a player knows the
 * whole file's duration and where to seek without reading it all. */
int rec_q_export_sidx(const rec_plan_t *pl, int gaps, mp4_buf_t *out);

#endif /* REC_READ_H */
