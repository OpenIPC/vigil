/* SPDX-License-Identifier: GPL-3.0-or-later */
/* playback.h — recordings played into decoders on one clock (docs/recording.md,
 * "On the screen"): the screen's playback, and anything else that wants
 * pictures of the store paced in time.
 *
 * Up to PLAY_TRACKS streams (a camera's main or sub-stream each: every
 * channel, CHANNEL_MAX) play together, their queues sharing a few MB. Two threads per player:
 *
 *   reader   reads each track's fragments from the pool (rec_read.h: the
 *            fragment table, then one fragment at a time), a few seconds
 *            ahead of the clock, turns their samples into Annex-B access
 *            units (the init segment's parameter sets before each
 *            keyframe) and queues them. The track furthest behind is read
 *            first. Disk reads happen here only.
 *   feeder   moves the clock (wall time times the speed) and gives each
 *            track's access units to its decoder when the clock reaches
 *            their decode time. A track whose reader has not caught up
 *            with the clock holds the clock (the slowest gates the
 *            others), so the pictures stay in step; a track with nothing
 *            recorded at the clock holds nothing. When no track has
 *            anything within PLAY_GAP_US, the clock jumps to the next
 *            recorded video of any of them.
 *
 * Speeds are in quarters (PLAY_Q = 1x): 1/4x to 4x are paced decoding of
 * every picture. 8x to PLAY_FULL_MAX (64x) try every picture too, as fast
 * as the clock wants them (a timelapse rather than jumps), unless the
 * keyframes alone come at PLAY_KEYS_SMOOTH a second or more on every
 * track (the GOPs as read: 32x with 2 s between keyframes), which looks
 * as smooth for a fraction of the decoding and the reading; the feeder
 * measures how far the pictures trail the clock (in real time: the
 * decoders' sends block while they lag, and a reader that cannot keep up
 * holds the clock), and past PLAY_BEHIND_US, or after a few pictures the
 * decoder refused, that speed and the faster ones fall back to keyframes
 * (play_status_t.fell_back) until the tracks change. Faster than
 * PLAY_FULL_MAX, and every reverse speed, only the keyframe each fragment
 * starts with is read and decoded, at most PLAY_KEYS_PER_S a second per
 * track (the keyframes in between are skipped), the clock running at the
 * speed. Paused, a step forward decodes the next picture;
 * a step back decodes from the keyframe before the previous picture up
 * to it (the decoders show those pictures as they come, fast: the
 * platforms decode nothing without putting it on the screen).
 *
 * The caller's thread only gives commands and reads the status (any
 * thread; the screen's is the UI thread).
 *
 * Sound: a chunk recorded with the camera's sound has it as track 2 of
 * each fragment. The reader takes those frames with the pictures, and at
 * 1x, playing forward, the feeder hands each track's to ops->audio when the
 * clock reaches it; the app hears one of them (audio_out_feed: the same
 * one camera at a time as live). At other speeds and paused nothing is
 * heard, and a seek, a pause or another speed tells ops->audio the sound
 * broke off (a NULL frame).
 */
#ifndef PLAYBACK_H
#define PLAYBACK_H

#include <stddef.h>
#include <stdint.h>

#include "rec_pool.h"
#include "rec_read.h"
#include "vg_types.h"

#define PLAY_TRACKS      36             /* CHANNEL_MAX */
#define PLAY_Q           4              /* 1x */
#define PLAY_KEYS_PER_S  16             /* keyframes a second per track at most, at the fast speeds */
#define PLAY_KEYS_SMOOTH 16             /* keyframes a second that look like a timelapse: from here keyframes only */
#define PLAY_GAP_US      2000000        /* nothing for this long on any track: jump over it */
#define PLAY_FULL_MAX    (64 * PLAY_Q)  /* the fastest tried with every picture */
#define PLAY_BEHIND_US   1000000        /* every picture this far behind the clock (real time): keyframes */
#define PLAY_REFUSED_MAX 3              /* ... or this many refused by a decoder at a fast speed */

/* Where the pictures go: a decoder per track (`slot` 0..PLAY_TRACKS-1),
 * opened again when a track's format changes (the app's: the HAL's
 * decoders, hal_decoder.h, on the channels the live view lends it). Called
 * on the feeder thread. */
typedef struct {
    int  (*open)(void *user, int slot, vg_codec_t codec, const vg_stream_info_t *si, int sub);
    int  (*send)(void *user, int slot, const vg_au_t *au);
    void (*close)(void *user, int slot);
    /* Monotonic microseconds (the tests' own clock); NULL: CLOCK_MONOTONIC. */
    uint64_t (*now_us)(void *user);
    /* On the reader thread as it starts: the app lowers its I/O priority
     * there (the core is POSIX: it has no I/O priorities). */
    void (*reader_start)(void *user);
    /* A track's recorded sound, on the clock at 1x; NULL `a`: it broke off
     * (a seek, a pause, another speed). NULL member: the sound not read. */
    void (*audio)(void *user, int slot, const vg_audio_t *a);
    void *user;
} play_ops_t;

/* Auto (rec_q_auto): the sub-stream where it has video at the clock,
 * else the main stream; the track goes from one to the other as the
 * clock crosses where it changes, forward and back (its decoder opened
 * again for the other's format). */
#define PLAY_AUTO REC_AUTO

/* The Mode's largest picture decoded (an NVR's, nvr_budget.h): a track of
 * a main stream with more pixels than w x h reads its sub-stream instead,
 * where it was recorded (status: capped); 0 x 0 none. Before play_start. */
void play_set_cap(unsigned w, unsigned h);
/* The decoder engine's measured time a picture (pic_us + mpx_us a
 * megapixel) and the share of its second it keeps up at (hal_mem_budget_t:
 * 0 not known): where every picture of the tracks would take more (16
 * main streams at 1080p on an NT98332), only their keyframes are played,
 * and the status says so (rate_keys), rather than every picture falling
 * behind. Any thread. */
void play_set_rate(unsigned pic_us, unsigned mpx_us, unsigned busy_pct);

typedef struct {
    int cam;                            /* 1-based, as the pool's */
    int stream;                         /* 0 main, 1 sub, PLAY_AUTO */
} play_track_t;

typedef enum {
    PLAY_T_OFF = 0,
    PLAY_T_READING,                     /* waiting for its first pictures */
    PLAY_T_SHOWING,                     /* pictures going to its decoder */
    PLAY_T_NONE,                        /* nothing recorded at the clock */
    PLAY_T_NODEC,                       /* no decoder to be had (asked for again) */
    PLAY_T_OFFLINE,                     /* recorded on a target that is offline now (rec_plan_t.offline) */
} play_tstate_t;

typedef struct {
    int      running, paused;
    int      speed;                     /* quarters; < 0 reverse */
    int      keyframes;                 /* only keyframes now */
    int      fell_back;                 /* ... because every picture could not keep up at this speed */
    unsigned behind_ms;                 /* every picture at a fast speed: how far behind the clock, real time */
    unsigned rate_pct;                  /* every picture of the tracks: the engine's share (%), 0 not known */
    int      rate_keys;                 /* keyframes only: every picture would take more than it keeps up at */
    uint64_t pos_us;                    /* the clock, UTC microseconds */
    int      held;                      /* the clock waits for a track's reader */
    int      at_end;                    /* nothing more that way (for now: recording goes on) */
    unsigned gap_seq;                   /* +1 at each jump over a gap */
    uint64_t gap_from_us, gap_to_us;    /* the last one */
    int      n;
    struct {
        play_track_t  tr;
        int           sub;              /* its pictures are the sub-stream's (Auto: the last one sent) */
        int           capped;           /* its main stream is over the Mode's largest picture (play_set_cap) */
        play_tstate_t state;
        vg_codec_t    codec;
        unsigned      width, height;
        uint64_t      frames;           /* sent to its decoder */
        uint64_t      shown_us;         /* the last one's time (0: none since the seek) */
        uint64_t      bytes;            /* read from the disk */
        vg_acodec_t   acodec;           /* its recorded sound (VG_AUDIO_NONE: none) */
    } t[PLAY_TRACKS];
} play_status_t;

typedef struct play play_t;

/* A player on the pool `pool()` returns (rec_store_pool for the app; a
 * NULL or unmounted pool has nothing recorded), into `ops` (open, send
 * and close required). NULL: out of memory, or no decoders. */
play_t *play_new(rec_pool_t *(*pool)(void), const play_ops_t *ops);
/* Stopped first. */
void    play_free(play_t *p);

/* Play `tr` (n of them; track i into slot i) from `at_us` at `speed`,
 * paused or not. Stops what played before (its decoders closed). 0, or -1
 * (bad arguments, no threads). */
int  play_start(play_t *p, const play_track_t *tr, int n, uint64_t at_us, int speed, int paused);
/* The threads end, the decoders close. */
void play_stop(play_t *p);

void play_seek(play_t *p, uint64_t at_us);
void play_set_speed(play_t *p, int speed);
void play_pause(play_t *p, int on);
/* Paused: one picture forward (dir > 0) or back (dir < 0). */
void play_step(play_t *p, int dir);
/* The picture at the clock decoded again (a still of a paused picture:
 * hal_display_still waits for the decoder's next one). */
void play_redecode(play_t *p);
void play_status(play_t *p, play_status_t *st);

/* The speeds offered, slowest reverse to fastest forward. */
extern const int play_speeds[];
extern const int play_n_speeds;
/* The speed after `speed` (dir > 0) or before it in play_speeds. */
int  play_speed_step(int speed, int dir);
/* Only keyframes at this speed, always (reverse, faster than PLAY_FULL_MAX). */
int  play_speed_keys(int speed);
/* "1x", "1/4x", "-8x". */
void play_speed_text(int speed, char *out, size_t cap);

#endif /* PLAYBACK_H */
