/* SPDX-License-Identifier: GPL-3.0-or-later */
/* netip_play.c — a recording played to a NETIP client (see netip_play.h,
 * where XM's messages and frames come from). */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "audio_fmt.h"
#include "netip_play.h"
#include "netip_proto.h"
#include "rec_replay.h"
#include "rec_store.h"

#define STILL_RECORDING_MS 500          /* asked again this soon while the range is not over yet */
#define PAUSED_MS          200

struct nplay {
    rr_t     *rr;
    uint64_t  to_us;
    int       paced, speed, paused;
    /* the unit read and not yet handed out (its data good until rr_next) */
    int       have;
    rr_unit_t u;
    /* pacing: the recording's time base_rec is due at the clock's base_mono */
    int       based;
    uint64_t  base_rec, base_mono, last_rec;
    uint8_t  *buf;
    size_t    cap;
    int       audio_ok;                 /* the sound fits XM's frames (checked once) */
    /* smart playback: the events' intervals, the quiet parts' speed, the
     * speed asked for (the events'), the one in force now */
    uint64_t *smart_iv;
    int       smart_on, smart_n, smart_at, smart_fast, user_speed;
};

static uint64_t mono_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static uint64_t wall_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

nplay_t *nplay_open(int ch, int stream, uint64_t from_us, uint64_t to_us, int paced)
{
    if (ch < 0 || to_us <= from_us) return NULL;
    nplay_t *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->rr = rr_open(rec_store_pool, ch + 1, stream ? 1 : 0, RR_FWD, from_us, 0, 1);
    if (!p->rr) {
        free(p);
        return NULL;
    }
    p->to_us = to_us;
    p->paced = paced;
    p->speed = p->user_speed = 1;
    p->audio_ok = -1;
    return p;
}

void nplay_close(nplay_t *p)
{
    if (!p) return;
    rr_close(p->rr);
    free(p->buf);
    free(p->smart_iv);
    free(p);
}

static void rebase(nplay_t *p)
{
    p->based = 0;
}

void nplay_speed(nplay_t *p, int speed)
{
    if (!p || !speed || speed > 16 || speed < -16) return;
    p->speed = p->user_speed = speed;
    rebase(p);
}

void nplay_smart(nplay_t *p, int on, const uint64_t *iv, int n, int fast)
{
    if (!p) return;
    free(p->smart_iv);
    p->smart_iv = NULL;
    p->smart_n = p->smart_at = 0;
    p->smart_on = on;
    if (on && n > 0 && iv && (p->smart_iv = malloc(sizeof *iv * 2 * (size_t)n)) != NULL) {
        memcpy(p->smart_iv, iv, sizeof *iv * 2 * (size_t)n);
        p->smart_n = n;
    }
    p->smart_fast = fast <= 0 || fast > 16 ? 16 : fast < 2 ? 2 : fast;
    if (!on) p->speed = p->user_speed;
    rebase(p);
}

/* Smart playback: the speed for the recording at `t`, the events' or the
 * quiet parts'. The intervals are walked forward as playback goes. */
static int smart_speed(nplay_t *p, uint64_t t)
{
    while (p->smart_at < p->smart_n && p->smart_iv[2 * p->smart_at + 1] <= t) ++p->smart_at;
    while (p->smart_at > 0 && p->smart_iv[2 * (p->smart_at - 1) + 1] > t) --p->smart_at;
    int inside = p->smart_at < p->smart_n && p->smart_iv[2 * p->smart_at] <= t;
    return inside ? p->user_speed : p->smart_fast;
}

void nplay_pause(nplay_t *p, int on)
{
    if (!p) return;
    p->paused = on;
    if (!on) rebase(p);
}

/* The clock's microseconds for `rec_us` of recording at the speed. */
static uint64_t scaled(const nplay_t *p, uint64_t rec_us)
{
    return p->speed > 0 ? rec_us / (uint64_t)p->speed : rec_us * (uint64_t)(-p->speed);
}

static uint8_t *room(nplay_t *p, size_t n)
{
    if (n > p->cap) {
        uint8_t *b = realloc(p->buf, n);
        if (!b) return NULL;
        p->buf = b;
        p->cap = n;
    }
    return p->buf;
}

/* The pending unit as an XM frame into p->buf: its length, 0 to skip it. */
static size_t frame_of(nplay_t *p)
{
    const rr_format_t *f = rr_format(p->rr);
    const rr_unit_t *u = &p->u;
    if (!u->audio) {
        uint8_t head[NETIP_FRAME_HEAD];
        time_t t = (time_t)(u->pts_us / 1000000u);
        struct tm tm;
        localtime_r(&t, &tm);
        unsigned fps = u->dur_us ? (unsigned)((1000000u + u->dur_us / 2) / u->dur_us) : 25;
        if (fps < 1 || fps > 120) fps = 25;
        size_t hl = netip_frame_head(head, u->key, f->codec, f->si.width, f->si.height, fps, &tm, (uint32_t)u->len);
        uint8_t *b = hl ? room(p, hl + u->len) : NULL;
        if (!b) return 0;
        memcpy(b, head, hl);
        memcpy(b + hl, u->data, u->len);
        return hl + u->len;
    }
    /* The sound, as live view sends it (netip_srv.c on_audio). */
    const vg_audio_info_t *ai = &f->ai;
    uint8_t code = netip_audio_code(ai->codec);
    uint8_t rate = ai->codec == VG_AUDIO_OPUS ? netip_audio_rate_code(48000) : netip_audio_rate_code(ai->rate);
    size_t hl = 8, pl = u->len;
    uint8_t head[8 + 7];
    if (ai->codec == VG_AUDIO_AAC) {
        if (adts_make(ai, u->len, head + 8) < 0) code = 0;
        hl += 7;
        pl += 7;
    }
    if (!code || !rate || pl > 0xFFFF) return 0;
    head[0] = head[1] = 0;
    head[2] = 1;
    head[3] = 0xFA;
    head[4] = code;
    head[5] = rate;
    head[6] = (uint8_t)pl;
    head[7] = (uint8_t)(pl >> 8);
    uint8_t *b = room(p, hl + u->len);
    if (!b) return 0;
    memcpy(b, head, hl);
    memcpy(b + hl, u->data, u->len);
    return hl + u->len;
}

int nplay_next(nplay_t *p, const uint8_t **frame, size_t *len, int *wait_ms)
{
    *wait_ms = 0;
    for (;;) {
        if (p->paused) {
            *wait_ms = PAUSED_MS;
            return 0;
        }
        if (!p->have) {
            int r = rr_next(p->rr, &p->u);
            if (r != 1) {
                /* Nothing more now: a range still being recorded waits for
                 * it, a range in the past is over. */
                if (wall_us() < p->to_us) {
                    *wait_ms = STILL_RECORDING_MS;
                    return 0;
                }
                return -1;
            }
            if (p->u.t_us >= p->to_us) return -1;
            p->have = 1;
        }
        if (p->paced) {
            uint64_t now = mono_us();
            if (p->smart_on) {
                int want = smart_speed(p, p->u.t_us);
                if (want != p->speed) {             /* into an event or out of one: on from here */
                    p->speed = want;
                    p->based = 0;
                }
            }
            if (!p->based) {
                p->based = 1;
                p->base_rec = p->u.t_us;
                p->base_mono = now;
            }
            uint64_t due = p->base_mono + (p->u.t_us > p->base_rec ? scaled(p, p->u.t_us - p->base_rec) : 0);
            /* A gap in the recording is not waited through. */
            if (p->u.gap_before && p->u.t_us > p->last_rec + RR_GAP_US) {
                p->base_rec = p->u.t_us;
                p->base_mono = now;
                due = now;
            }
            if (due > now) {
                uint64_t w = (due - now + 999) / 1000;
                *wait_ms = w > 1000 ? 1000 : (int)w;
                return 0;
            }
        }
        p->have = 0;
        p->last_rec = p->u.t_us;
        size_t n = frame_of(p);
        if (!n) continue;
        *frame = p->buf;
        *len = n;
        return 1;
    }
}
