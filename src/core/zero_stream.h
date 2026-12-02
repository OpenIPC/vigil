/* SPDX-License-Identifier: GPL-3.0-or-later */
/* zero_stream.h — the zero channel's picture as a video stream: the
 * screen as the monitor shows it, encoded by the platform (hal_zero.h),
 * served like a camera's stream (stream_tap.h, slot STREAM_TAP_ZERO):
 * RTSP /ch0, the web interface's Console page as fMP4. It is not a
 * channel: nothing records it, nothing decodes it, it has no sound.
 *
 * The platform's encoder thread hands each access unit to zero_stream_au
 * (a hal_cap_cb); it is normalised (au_norm: parameter sets on every
 * keyframe), its GOP so far kept while a server stands by or a client
 * watches, and passed to the taps. The app starts and stops the
 * platform's encoder (main.c) and tells this module what runs. */
#ifndef ZERO_STREAM_H
#define ZERO_STREAM_H

#include <stddef.h>
#include <stdint.h>

#include "chmode.h"
#include "vg_types.h"

typedef enum {
    ZS_OFF = 0,                     /* zero_channel.stream off */
    ZS_UNSUPPORTED,                 /* on, but the platform cannot (why) */
    ZS_FAILED,                      /* on, the encoder would not start (why) */
    ZS_OVER_BUDGET,                 /* on, but the Mode leaves no room for it (why) */
    ZS_RUNNING,
} zs_state_t;

typedef struct {
    zs_state_t state;
    char       why[256];
    unsigned   w, h, fps, kbps;     /* as started */
    vg_codec_t codec;
    uint64_t   frames, bytes;       /* since started */
    double     fps_now, kbps_now;   /* over the last seconds */
    int        clients;             /* taps open on it */
    chmode_zero_t want;             /* what the configuration asks for (0 x 0: off) */
} zs_status_t;

const char *zs_state_name(zs_state_t s);

/* The encoder runs with these (the tap appears), or stopped (state and
 * why say why not). The main thread. */
void zero_stream_started(unsigned w, unsigned h, unsigned fps, unsigned kbps, vg_codec_t codec);
void zero_stream_stopped(zs_state_t state, const char *why);

/* One access unit from the platform's encoder (hal_cap_cb). */
void zero_stream_au(void *user, const vg_au_t *au);

void zero_stream_status(zs_status_t *st);

/* What the configuration asks for, at the size it would run at (0 x 0:
 * off), for the Mode's budget (chmode_check_zero): set by the app before
 * it starts the stream, read by the Mode's pages. */
void zero_stream_want(const chmode_zero_t *z);
/* 1 and *z when the stream is on in the configuration. */
int  zero_stream_wanted(chmode_zero_t *z);

/* The size "auto" gives for a screen of sw x sh within the encoder's
 * max_w x max_h: the screen's shape, as large as fits, never larger than
 * the screen, both rounded down to a multiple of `align` (0: 4 wide, 2
 * high). */
void zero_stream_auto_size(unsigned sw, unsigned sh, unsigned max_w, unsigned max_h, unsigned align, unsigned *w,
                           unsigned *h);

#endif /* ZERO_STREAM_H */
