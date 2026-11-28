/* SPDX-License-Identifier: GPL-3.0-or-later */
/* talk_local.h — talking to a camera from the recorder itself: its own
 * audio input (hal_audio_in_*, a microphone or line input on the board),
 * or a WAV file standing for it (vigild -A WAV: tests, boards without
 * one), into a talk session (talk.h). One at a time, from the UI's
 * thread; the reading is a thread of its own. */
#ifndef TALK_LOCAL_H
#define TALK_LOCAL_H

#include <stddef.h>

#include "talk.h"

/* The input is a WAV file (16-bit, mono or stereo, 8 to 48 kHz), played
 * in a loop at its own pace. Before talk_local_available. */
void talk_local_set_wav(const char *path);
/* Whether there is an input to talk through (the board's, or the WAV). */
int  talk_local_available(void);

/* Talk to channel `ch` as `owner`: talk_open's TALK_* (`why` says what,
 * busy: who), or TALK_EINVAL with `why` when the input will not start. */
int  talk_local_start(int ch, const char *owner, char *why, size_t cap);
/* Let go (what was said still goes out). */
void talk_local_stop(void);

typedef struct {
    int           ch;               /* -1: not talking */
    talk_status_t st;               /* the session's, while ch >= 0 or just ended */
    unsigned      level;            /* the input's level now, 0..100 */
    char          error[96];        /* the last session ended with (input or camera) */
} talk_local_t;
void talk_local_state(talk_local_t *out);
/* End it, waiting for the thread (vigild stopping). */
void talk_local_shutdown(void);

#endif /* TALK_LOCAL_H */
