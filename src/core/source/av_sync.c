/* SPDX-License-Identifier: GPL-3.0-or-later */
/* av_sync.c — a camera's audio timestamps on its video's clock (see av_sync.h). */
#include <string.h>

#include "av_sync.h"

void av_sync_init(av_sync_t *s, unsigned audio_rate)
{
    memset(s, 0, sizeof *s);
    s->a_rate = audio_rate ? audio_rate : 8000;
}

void av_sync_video(av_sync_t *s, uint32_t rtp, uint64_t pts, uint64_t now)
{
    s->have_v = 1;
    s->v_rtp = rtp;
    s->v_pts = pts;
    s->v_at = now;
}

void av_sync_sr(av_sync_t *s, int audio, uint64_t ntp, uint32_t rtp)
{
    if (audio) {
        s->a_sr = 1;
        s->a_sr_ntp = ntp;
        s->a_sr_rtp = rtp;
    } else {
        s->v_sr = 1;
        s->v_sr_ntp = ntp;
        s->v_sr_rtp = rtp;
    }
}

static uint64_t clamp_pts(int64_t v) { return v > 0 ? (uint64_t)v : 0; }

/* From the sender reports: the video pts at the instant of audio RTP time
 * `rtp`. 0, or -1 when they are missing or too far apart to trust. */
static int by_reports(const av_sync_t *s, uint32_t rtp, uint64_t *pts)
{
    if (!s->v_sr || !s->a_sr || !s->have_v) return -1;
    /* Wall-clock offset from the video report to this audio frame, in us:
     * the reports' distance, then the frame's from its report. */
    int64_t ntp_d = (int64_t)(s->a_sr_ntp - s->v_sr_ntp);
    if (ntp_d > (int64_t)1000 << 32 || ntp_d < -((int64_t)1000 << 32)) return -1;
    int64_t us = (ntp_d * 1000000) >> 32;
    us += (int64_t)(int32_t)(rtp - s->a_sr_rtp) * 1000000 / (int64_t)s->a_rate;
    /* ... as video RTP time, then from the newest video frame. */
    int64_t v_rtp_d = (int64_t)(int32_t)(s->v_sr_rtp - s->v_rtp) + us * 9 / 100;
    *pts = clamp_pts((int64_t)s->v_pts + v_rtp_d * 100 / 9);
    return 0;
}

int av_sync_audio(av_sync_t *s, uint32_t rtp, uint64_t now, uint64_t *pts)
{
    if (!s->have_v) return -1;
    /* Where it lands by its arrival: as late after the newest video frame's
     * pts as it came after that frame. */
    uint64_t arrival = s->v_pts + (now > s->v_at ? now - s->v_at : 0);
    uint64_t p;
    int sr = by_reports(s, rtp, &p) == 0;
    if (!sr) {
        int64_t d = (int64_t)(int32_t)(rtp - s->a_rtp) * 1000000 / (int64_t)s->a_rate;
        if (s->a_anchor && !s->by_sr) p = clamp_pts((int64_t)s->a_pts + d);
        else p = arrival;
    }
    int64_t slip = (int64_t)(p - arrival);
    if (slip > AV_SYNC_SLIP_US || slip < -AV_SYNC_SLIP_US) {
        /* The reports or the count disagree with what arrives: a camera
         * with a wrong report, a gap, a clock running away. */
        p = arrival;
        sr = 0;
    }
    s->a_anchor = 1;
    s->a_rtp = rtp;
    s->a_pts = p;
    s->by_sr = sr;
    *pts = p;
    return 0;
}

uint64_t av_clock_stamp(av_clock_t *c, unsigned samples, unsigned rate, uint64_t now)
{
    uint64_t p = c->have ? c->next : now;
    int64_t slip = (int64_t)(p - now);
    if (slip > AV_SYNC_SLIP_US || slip < -AV_SYNC_SLIP_US) p = now;
    c->have = 1;
    c->next = p + (rate ? (uint64_t)samples * 1000000u / rate : 0);
    return p;
}

int rtcp_sender_report(const uint8_t *p, size_t len, uint64_t *ntp, uint32_t *rtp)
{
    while (len >= 4) {
        size_t n = ((size_t)(p[2] << 8 | p[3]) + 1) * 4;
        if ((p[0] >> 6) != 2 || n > len) return 0;
        if (p[1] == 200 && n >= 28) {
            *ntp = (uint64_t)p[8] << 56 | (uint64_t)p[9] << 48 | (uint64_t)p[10] << 40 | (uint64_t)p[11] << 32 |
                   (uint64_t)p[12] << 24 | (uint64_t)p[13] << 16 | (uint64_t)p[14] << 8 | p[15];
            *rtp = (uint32_t)p[16] << 24 | (uint32_t)p[17] << 16 | (uint32_t)p[18] << 8 | p[19];
            return 1;
        }
        p += n;
        len -= n;
    }
    return 0;
}
