/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rec_pre.h — pre-record: the last seconds of the streams that wait for
 * an event, kept so that a recording can start before the event
 * (record.pre_s, docs/recording.md "Pre and post").
 *
 * A stage in front of the recording store's queue (rec_store.c): a
 * stream that is not being recorded now but would be at an event (a
 * motion slot waiting for one) hands its AUs here instead of to the
 * queue (rec_pre_keep); the stream is recorded again with rec_pre_flush,
 * which hands the writer what was kept, then the stream goes on live.
 *
 * What is kept is already the writer's copy (rec_au_from: length-prefixed
 * NAL units, the parameter sets beside them), each AU an item ready for
 * the queue, with the wall-clock time it arrived at: a flush splices the
 * list into the queue without a copy, and the writer stamps every AU
 * with the time it came, not the time it was flushed, so a recording's
 * span begins pre_s before its event and its timeline stays the camera's.
 *
 * - The camera's sound (rec_item_audio) goes in beside the pictures, in
 *   the order it came, and out with them.
 * - Whole GOPs: a pre-buffer starts at a keyframe and keeps the newest
 *   keyframe at least pre_s old and everything after it: it covers pre_s
 *   to pre_s plus one GOP.
 * - Nothing twice: a stream recorded live keeps nothing; when it stops
 *   (rec_pre_keep after live AUs), the GOP being recorded goes on to its
 *   end, then the writer is told to close its fragment (REC_ITEM_PAUSE:
 *   no gap, the clock kept) and the pre-buffer starts at that keyframe.
 *   Flushed while it still holds every AU since (nothing trimmed), the
 *   recording carries on as one span: two events closer than pre_s plus
 *   the post are one recording. Once anything was let go (trimmed, not
 *   kept), a flush begins with a break (REC_ITEM_BREAK: a gap, a new span).
 * - Memory: every stream's pre-buffer together within `budget`: the
 *   share it was given (`base`), raised to what the waiting streams need
 *   to keep their current GOP each (a GOP measured, the bytes between two
 *   keyframes, an eighth more for the next one being larger, plus a
 *   keyframe: the most a stream holds the moment its
 *   next GOP begins), but never past `most`. Eight 4 Mbit/s cameras of
 *   2 s GOPs need some 9 MiB, more than a 128 MB board's share. Over it,
 *   the stream holding the most gives up its oldest GOP (then the next
 *   biggest...), so the cameras with the highest bitrate get less than
 *   pre_s first; said once in the log, and again only after the buffers
 *   have fitted with room to spare for a minute. A stream left with its current GOP only, when even those do
 *   not fit, gives up its whole buffer until its next keyframe.
 *
 * Not thread safe: rec_store calls it under its queue's lock.
 */
#ifndef REC_PRE_H
#define REC_PRE_H

#include <stddef.h>
#include <stdint.h>

#include "rec_pool.h"
#include "vg_types.h"

#define REC_PRE_MAX_S  30
/* The most keyframes a pre-buffer holds (30 s of 0.5 s GOPs and then some);
 * beyond it the oldest GOP goes, whatever pre_s says. */
#define REC_PRE_KEYS   72

/* A queue item (rec_store.c's): an AU for the writer, an audio frame
 * (`af`, its own allocation; `au` has only its camera, stream and
 * wall_us), or a mark: a break, a hand-over's clock (its rec_wclock_t
 * after the item), a pause. rec_au_from puts the AU's data right after
 * `au`: au stays last. */
enum { REC_ITEM_AU = 0, REC_ITEM_BREAK = 1, REC_ITEM_CLOCK = 2, REC_ITEM_PAUSE = 3 };
typedef struct rec_item {
    struct rec_item *next;
    int              brk;               /* REC_ITEM_* */
    int              pre;               /* flushed from a pre-record buffer: not in the live queue's bytes */
    rec_aframe_t    *af;                /* an audio frame (its data after it), not an AU */
    rec_au_t         au;
} rec_item_t;

typedef struct {
    rec_item_t *head, *tail;
    size_t      bytes;                  /* of the AU items (rec_item_size) */
} rec_list_t;

typedef struct {
    rec_item_t *head, *tail;            /* oldest first, starting at a keyframe */
    size_t      bytes;
    rec_item_t *key[REC_PRE_KEYS];      /* its keyframes, oldest first */
    unsigned    nkey;
    int         live;                   /* the last AU was recorded: its GOP goes on to its end */
    int         hole;                   /* an AU since the last recorded one was let go */
    /* its GOPs measured: the bytes kept since the last keyframe, the last
     * whole GOP's, the last keyframe's */
    size_t      run, gop, keyb;
    int         seen;                   /* run began at a keyframe */
} rec_pre_stream_t;

typedef struct {
    rec_pre_stream_t s[REC_CAMS][REC_STREAMS];
    size_t   used, budget, peak;        /* budget: base raised to the GOPs' need, at most `most` */
    size_t   base, most;
    unsigned pre_ms;
    int      over_told;
    uint64_t under_since;               /* within 3/4 of the budget since (AU time) */
    uint64_t trimmed;                   /* GOPs given up for the budget */
} rec_pre_t;

/* `budget`: the buffers' share; `most`: how far the waiting streams'
 * current GOPs may raise it (below `budget`: not at all). */
void rec_pre_init(rec_pre_t *p, unsigned pre_s, size_t budget, size_t most);
/* Forget every stream's pre-buffer. */
void rec_pre_free(rec_pre_t *p);
/* A new pre_s (0: off; at most REC_PRE_MAX_S): applies at each stream's
 * next keyframe. */
void rec_pre_set(rec_pre_t *p, unsigned pre_s);

/* The writer's copy of an AU as a queue item; NULL when it holds nothing
 * to record. And a mark (REC_ITEM_BREAK, REC_ITEM_PAUSE). free() either. */
rec_item_t *rec_item_au(int cam, int stream, const vg_au_t *au, uint64_t wall_us);
rec_item_t *rec_item_mark(int cam, int stream, int kind);
/* An audio frame as a queue item; NULL when it cannot be had. */
rec_item_t *rec_item_audio(int cam, int stream, const vg_audio_t *a, uint64_t wall_us);
void        rec_item_free(rec_item_t *it);
/* What an AU item holds of the memory. */
size_t      rec_item_size(const rec_item_t *it);
void        rec_list_add(rec_list_t *l, rec_item_t *it);

/* Whether rec_pre_keep would keep an AU (key: whether it is a keyframe)
 * rather than let it go: pre_s set, and a keyframe or a buffer to add
 * it to. When it would not, the stream counts it as let go. */
int  rec_pre_wants(rec_pre_t *p, int cam, int stream, int key);
/* Whether the stream is recording a GOP to its end: its next AU, unless
 * a keyframe, still goes to the writer (rec_pre_keep says so too). */
int  rec_pre_tail(const rec_pre_t *p, int cam, int stream);

/* The stream waits for an event: `it` (an AU or an audio frame of the
 * stream) is kept, or freed: a frame of sound only behind a keyframe. What still goes to the writer first (the pause that
 * ends a recorded GOP) is added to *out. A non-keyframe while `tail`
 * is the caller's to record (rec_pre_tail). */
void rec_pre_keep(rec_pre_t *p, rec_item_t *it, rec_list_t *out);

/* The stream is recorded from now on: adds to *out what goes to the
 * writer before its next AU: a break when something was let go since
 * the last recorded AU, then the pre-buffer, unless it holds more than
 * `max_bytes` (then it is let go, and only the break). */
void rec_pre_flush(rec_pre_t *p, int cam, int stream, size_t max_bytes, rec_list_t *out);

/* Forget the stream's pre-buffer: it stopped (a reconnect, the schedule
 * off), and the caller tells the writer so (a break). */
void rec_pre_drop(rec_pre_t *p, int cam, int stream);

/* The time the stream's pre-buffer covers, oldest AU to newest (us), and
 * its bytes. */
uint64_t rec_pre_span_us(const rec_pre_t *p, int cam, int stream);
size_t   rec_pre_bytes(const rec_pre_t *p, int cam, int stream);

#endif /* REC_PRE_H */
