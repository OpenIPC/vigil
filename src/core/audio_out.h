/* SPDX-License-Identifier: GPL-3.0-or-later */
/* audio_out.h — one camera's sound on the HDMI output.
 *
 * Never mixed: the channel chosen (audio_out_select, from the UI: the
 * camera full screen, or the tile the user picked) is the one heard. Its
 * frames come from an audio tap (stream_tap.h) into a short queue; a
 * thread of its own decodes them (audio_dec.h), resamples to 48 kHz
 * stereo (resample.h) and writes them to the platform (hal_audio.h), or,
 * for tests and boards without sound, to a WAV file. Nothing here waits
 * on a camera, and a camera never waits on it: a full queue drops the
 * oldest frame, an output that fails is closed and opened again later.
 * Gaps in a camera's sound (lost frames) are filled with silence so it
 * keeps its time; a queue more than AUDIO_OUT_MAX_MS ahead of the output
 * (the camera's clock faster than the output's) loses frames to catch up.
 */
#ifndef AUDIO_OUT_H
#define AUDIO_OUT_H

#include "vg_types.h"

#define AUDIO_OUT_RATE    48000
#define AUDIO_OUT_MAX_MS  400

/* Start its thread: to the platform's output, or, `wav` given, into that
 * WAV file (48 kHz, 16-bit stereo; its header kept up to date every
 * second, so a file cut short still plays). 0, or -1. */
int  audio_out_start(const char *wav);
void audio_out_stop(void);

/* Play channel `ch` (0-based) from now on; -1: nothing. Any thread. */
void audio_out_select(int ch);
int  audio_out_selected(void);

typedef struct {
    int             ch;             /* selected, -1 none */
    int             playing;        /* its sound reaches the output now */
    vg_audio_info_t ai;             /* what it is */
    char            why[64];        /* not playing: why ("no sound from the camera", ...) */
    unsigned        cpu_permille;   /* the thread's CPU over the last minute, of one core */
} audio_out_status_t;
void audio_out_status(audio_out_status_t *st);

#endif /* AUDIO_OUT_H */
