/* SPDX-License-Identifier: GPL-3.0-or-later */
/* av_sync.h — a camera's audio timestamps on its video's clock.
 *
 * RTSP: each track has its own RTP clock with its own random start; the
 * video's pts is its RTP time in microseconds (rtp_depay). An audio
 * frame's pts is the video pts of the same instant: from the tracks'
 * RTCP sender reports (each says which RTP time is which wall-clock time)
 * once both have sent one; before that, or when they disagree with what
 * arrives by more than AV_SYNC_SLIP_US, from when the audio arrives
 * (anchored to the newest video frame's arrival) and counted on by its
 * own RTP clock.
 *
 * NETIP gives no times: video is stamped as it arrives, and audio frames
 * are counted on by their samples from the first one's arrival, anchored
 * again when that drifts AV_SYNC_SLIP_US from arrival (a camera's clock
 * against ours, a gap).
 */
#ifndef AV_SYNC_H
#define AV_SYNC_H

#include <stddef.h>
#include <stdint.h>

#define AV_SYNC_SLIP_US 500000

typedef struct {
    unsigned a_rate;
    /* the newest video frame: its RTP time, pts and arrival (us) */
    int      have_v;
    uint32_t v_rtp;
    uint64_t v_pts, v_at;
    /* each track's last sender report: NTP (32.32) and RTP time */
    int      v_sr, a_sr;
    uint64_t v_sr_ntp, a_sr_ntp;
    uint32_t v_sr_rtp, a_sr_rtp;
    /* audio counted on from the last frame */
    int      a_anchor;
    uint32_t a_rtp;
    uint64_t a_pts;
    int      by_sr;                 /* the last frame was placed by the reports */
} av_sync_t;

void av_sync_init(av_sync_t *s, unsigned audio_rate);
/* A video frame of RTP time `rtp` got `pts`, arriving at `now` (us). */
void av_sync_video(av_sync_t *s, uint32_t rtp, uint64_t pts, uint64_t now);
/* A sender report of the video (audio 0) or audio (1) track. */
void av_sync_sr(av_sync_t *s, int audio, uint64_t ntp, uint32_t rtp);
/* The pts of an audio frame of RTP time `rtp` arriving at `now`: 0 with
 * *pts set, -1 while there is no video to align it with. */
int  av_sync_audio(av_sync_t *s, uint32_t rtp, uint64_t now, uint64_t *pts);

/* NETIP: audio counted by samples from its arrival. */
typedef struct {
    int      have;
    uint64_t next;                  /* the next frame's pts */
} av_clock_t;

/* The pts of a frame of `samples` at `rate` arriving at `now`. */
uint64_t av_clock_stamp(av_clock_t *c, unsigned samples, unsigned rate, uint64_t now);

/* An RTCP compound packet: the sender report's NTP and RTP times, if it
 * has one. 1 found, 0 none. */
int rtcp_sender_report(const uint8_t *p, size_t len, uint64_t *ntp, uint32_t *rtp);

#endif /* AV_SYNC_H */
