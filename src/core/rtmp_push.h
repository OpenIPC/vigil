/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rtmp_push.h — the cameras' streams pushed to RTMP servers: YouTube,
 * Twitch, Facebook, a media server (vigil.yaml's rtmp_push list,
 * docs/rtmp.md).
 *
 * A thread per enabled entry: it takes the channel's stream as the
 * camera sends it (stream_tap.h; no re-encoding, no second connection to
 * the camera), connects, publishes, and sends each access unit as it
 * comes; a lost connection is made again, 5 s after the first failure
 * and up to a minute after more. H.264 as FLV's AVC; H.265 as Enhanced
 * RTMP's 'hvc1' (YouTube takes it; a server that does not refuses the
 * stream, and the entry's status says so: push the sub-stream, often
 * H.264, there).
 *
 * The sound (`audio`), always AAC, as the services take only that:
 *   camera   the camera's: AAC as it comes; G.711 or Opus decoded and
 *            encoded to AAC (48 kHz, 64 kbit/s a channel; aac_enc.h),
 *            silence until its first frame and through its gaps; a
 *            build without the encoder sends silence in its place
 *   silent   silence (AAC, 48 kHz mono): for services that refuse a
 *            stream without sound (YouTube warns, some drop it)
 *   off      no sound track
 *
 * Memory: a pushed AU is held by reference (au_blk.h), not copied. A
 * network slower than the stream: once more than PUSH_BEHIND_MS is
 * waiting, what waits is dropped back to the next keyframe (counted,
 * logged once a minute), so a push never takes more than a few seconds
 * of the stream however slow its network.
 */
#ifndef RTMP_PUSH_H
#define RTMP_PUSH_H

#include <stddef.h>
#include <stdint.h>

#include "config.h"

typedef enum {
    RTMP_PUSH_OFF = 0,                  /* disabled */
    RTMP_PUSH_WAITING,                  /* for the camera's stream */
    RTMP_PUSH_CONNECTING,
    RTMP_PUSH_LIVE,
    RTMP_PUSH_ERROR,                    /* retry_in s to the next try */
} rtmp_push_state_t;

typedef struct {
    char     name[CONFIG_RTMP_NAME_MAX + 1];
    rtmp_push_state_t state;
    char     message[192];              /* the last error, or what it waits for */
    int      retry_in;                  /* s */
    char     server[160];               /* scheme://host[:port]/app, never the key */
    char     video[24];                 /* "H.265 2560x1440" */
    char     audio[64];                 /* "AAC from G.711A 8000 Hz", "silence", "none" */
    unsigned kbps;                      /* sent over the last few seconds */
    uint64_t bytes;                     /* sent since it went live */
    int64_t  live_s;                    /* s live (this connection) */
    unsigned dropped;                   /* frames dropped for a slow network (this connection) */
    unsigned reconnects;                /* since vigild started */
} rtmp_push_status_t;

/* The entries in force (main thread, after a configuration is applied):
 * a thread started for each new or changed enabled entry, stopped for
 * each gone, changed or disabled one; the others untouched. */
void rtmp_push_apply(const vigil_config_t *c);
/* Every push stopped (vigild ending). */
void rtmp_push_stop(void);
/* The entries' states, in the configuration's order: how many (<= max).
 * Any thread. */
int  rtmp_push_status(rtmp_push_status_t *st, int max);

#endif /* RTMP_PUSH_H */
