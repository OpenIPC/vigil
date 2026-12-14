/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_capture.h — local video inputs (DVR): the platform captures input
 * `in`, shows it in tile `ch` itself, and encodes it; encoded access units
 * come back through the callback (from a platform thread) for recording. */
#ifndef HAL_CAPTURE_H
#define HAL_CAPTURE_H

#include <stddef.h>

#include "vg_types.h"

typedef void (*hal_cap_cb)(void *user, const vg_au_t *au);

/* Returns 0, or -1 if the input does not exist / cannot start. */
int  hal_cap_start(int in, int ch, hal_cap_cb cb, void *user);
void hal_cap_stop(int in);
/* 1 while the input has a signal. */
int  hal_cap_signal(int in);

/* The input's sub-stream: a second encoder at a quarter of the picture
 * (half the width and half the height), for recording beside the main
 * one (cameras[].record_sub). Its access units come through `cb` as the
 * main stream's do. Returns 0, or -1 when the platform has none. */
int  hal_cap_sub_start(int in, hal_cap_cb cb, void *user);
void hal_cap_sub_stop(int in);

/* The input's next picture (its sub-stream's with `sub`) encoded as a
 * keyframe, an IDR, at once rather than at the end of the GOP: someone
 * waits for one (key_req.h). From a session thread. 0, or -1 when the
 * platform's encoder cannot be asked (vigil then waits for the GOP's
 * next one). */
int  hal_cap_force_idr(int in, int sub);

/* What the platform knows of the input's signal (the analog decoder chip's
 * video loss and format detection on a DVR board), read about once a
 * second. */
typedef struct {
    int      known;                 /* 0: the platform cannot tell (the rest is 0) */
    int      signal;                /* a camera's signal is on the input */
    char     format[24];            /* what it detected there: "AHD 720P25"; "" not known */
    unsigned w, h;                  /* that format's picture; 0 not known */
} hal_cap_status_t;
void hal_cap_status(int in, hal_cap_status_t *st);

/* A JPEG of the input's picture now, at its captured size (the
 * platform's own encoder): 0 with *jpeg (malloc'ed, the caller frees it)
 * and *len, or -1 (no picture within timeout_ms, or none at all). */
int  hal_cap_jpeg(int in, unsigned char **jpeg, size_t *len, int timeout_ms);

#endif /* HAL_CAPTURE_H */
