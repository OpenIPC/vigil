/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rec_replay.h — one recorded stream read back as access units in the
 * order a sender sends them (docs/rtsp.md, "Recordings"): the RTSP
 * server's playback, which paces and packetizes them itself. No threads:
 * the caller pulls one unit at a time and the reads happen in that call
 * (rec_read.h: a window of the fragment table, then a fragment at a time).
 *
 * Four ways of reading, as RTSP playback and ONVIF's replay (Streaming
 * Specification, 6.5 and 6.6) need them:
 *
 *   RR_FWD       every picture and, when asked for, the recorded sound,
 *                merged in time order;
 *   RR_FWD_KEYS  the keyframe each fragment starts with, at least
 *                `key_step` of recording apart (fast forward, "Frames:
 *                intra");
 *   RR_REV_KEYS  the same going back;
 *   RR_REV_GOPS  going back a GOP at a time, each GOP's pictures in their
 *                own order (reverse replay without losing pictures).
 *
 * A start inside recorded video starts at the keyframe at or before it,
 * forward and back; inside a gap, at the first keyframe after it forward,
 * at the last before it back (Streaming Specification, 6.5.4). The end of
 * what is recorded is "nothing more now": a stream still being recorded
 * has more a moment later, and rr_next is asked again.
 *
 * Times are UTC microseconds; cameras 1-based, streams 0 main, 1 sub.
 */
#ifndef REC_REPLAY_H
#define REC_REPLAY_H

#include <stddef.h>
#include <stdint.h>

#include "rec_pool.h"
#include "vg_types.h"

#define RR_GAP_US 2000000               /* recorded video this far apart: a gap between */

typedef enum { RR_FWD = 0, RR_FWD_KEYS, RR_REV_KEYS, RR_REV_GOPS } rr_mode_t;

/* A stream's format, from its chunk's init segment. */
typedef struct {
    vg_codec_t       codec;
    vg_stream_info_t si;
    int              n_ps;              /* H.264 SPS, PPS; H.265 VPS, SPS, PPS; no start codes */
    uint8_t          ps[3][REC_PS_BYTES];
    uint16_t         ps_len[3];
    vg_audio_info_t  ai;                /* the recorded sound; codec NONE: none */
} rr_format_t;

typedef struct {
    int       audio;                    /* a frame of the sound, as recorded */
    int       key;                      /* video: a keyframe */
    int       disc;                     /* the first sent after the start, and each reverse GOP's first:
                                           it does not follow the one sent before it in time */
    int       gap_before;               /* recorded right after a gap (in recording order; in reverse, at
                                           the start of its GOP) */
    unsigned  fmt;                      /* the format it is in: +1 at each change (rr_format) */
    uint64_t  t_us;                     /* decode time */
    uint64_t  pts_us;                   /* presentation time (B-frames: after t_us) */
    uint32_t  dur_us;
    unsigned  samples;                  /* audio: per channel */
    size_t    len;
    uint8_t  *data;                     /* video: Annex-B, a keyframe with its parameter sets first */
} rr_unit_t;

typedef struct rr rr_t;

/* A reader of camera `cam`'s `stream` on the pool `pool()` returns, from
 * `at_us`. `audio`: the sound too (RR_FWD only). NULL: out of memory. */
rr_t *rr_open(rec_pool_t *(*pool)(void), int cam, int stream, rr_mode_t mode, uint64_t at_us, uint64_t key_step_us,
              int audio);
void  rr_close(rr_t *r);

/* The next unit: 1 with *u (its data good until the next call), 0 when
 * nothing more is recorded that way for now. */
int   rr_next(rr_t *r, rr_unit_t *u);
/* The format of the units with `fmt` (the last unit's). NULL before any. */
const rr_format_t *rr_format(const rr_t *r);
/* Bytes read from the disk so far. */
uint64_t rr_bytes(const rr_t *r);

/* What a client is told before it plays (an RTSP DESCRIBE): the format
 * of the video at `at_us`, or of the first after it (dir >= 0) / the last
 * before it (dir < 0), and where that video starts (the keyframe). 0, or
 * -1 when nothing is recorded that way. */
int   rr_probe(rec_pool_t *p, int cam, int stream, uint64_t at_us, int dir, rr_format_t *f, uint64_t *start_us);

/* An init segment's format: 0, or -1 when it does not parse. */
int   rr_format_of(const uint8_t *init, size_t len, rr_format_t *f);

#endif /* REC_REPLAY_H */
