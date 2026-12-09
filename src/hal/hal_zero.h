/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_zero.h — the zero channel in the platform's own hardware: the
 * screen as the monitor shows it encoded by the SoC's video encoder (a
 * stream like a camera's, zero_stream.h), and its JPEG encoder for the
 * pictures the zero channel puts together itself (src/app/kvm.c).
 *
 * The stream is the output read back after the video and UI layers are
 * mixed (HiSilicon: VO's writeback, WBC, of the device), so it costs the
 * CPU nothing but handing the encoder's access units over. A platform
 * that cannot read its output back but has an encoder takes the screen as
 * the zero channel puts it together in software (kvm.c), a picture at a
 * time through hal_zero_push (push 1: SigmaStar's i2m). One with neither
 * says so (stream 0, and why). */
#ifndef HAL_ZERO_H
#define HAL_ZERO_H

#include <stddef.h>
#include <stdint.h>

#include "hal_capture.h"
#include "hal_display.h"
#include "vg_types.h"

typedef struct {
    int         stream;             /* hal_zero_start can run */
    unsigned    max_w, max_h;       /* the largest picture it encodes */
    unsigned    align;              /* its width and height a multiple of this (0: 2) */
    uint32_t    codecs;             /* 1u << VG_CODEC_H264, H265 */
    int         push;               /* the stream encodes what hal_zero_push gives it (no writeback) */
    int         jpeg;               /* hal_zero_jpeg can run */
    const char *why;                /* without a stream: why ("" with one) */
} hal_zero_caps_t;

void hal_zero_caps(hal_zero_caps_t *c);

typedef struct {
    unsigned   w, h;                /* within max_w x max_h, multiples of align */
    unsigned   fps, kbps;
    vg_codec_t codec;               /* one of caps.codecs */
} hal_zero_cfg_t;

/* Encode the screen as `cfg` says until hal_zero_stop: each access unit
 * (Annex-B, a keyframe with its parameter sets, about a keyframe every
 * two seconds) through `cb` from a platform thread, as hal_cap_start's.
 * 0, or -1 with `why` (nothing running). One at a time; the main thread. */
int  hal_zero_start(const hal_zero_cfg_t *cfg, hal_cap_cb cb, void *user, char *why, size_t cap);
void hal_zero_stop(void);

/* With caps.push, while the stream runs: one picture of the screen at the
 * stream's w x h, 4:2:0 planes in full-range (JFIF) YCbCr as the zero
 * channel composes it, for the encoder (copied: `pic` is the caller's
 * again on return). 0, or -1 (not running, the encoder's queue full: this
 * one is dropped). Any one thread at a time. */
int  hal_zero_push(const hal_pic_t *pic);

/* One JPEG of the w x h picture in y, u, v (4:2:0 planes, full-range
 * JFIF YCbCr as given: nothing is converted), at `quality` (1..100, IJG's
 * scale, as near as the encoder has it). 0 with *out (malloc'd) and
 * *len; -1: the caller encodes it itself (and may stop asking); -2: not
 * this size (another may be taken), the caller encodes this one itself. The first call may set the
 * encoder up for that size (a later one of another size sets it up
 * again), hal_zero_jpeg_release gives that back. Any one thread at a time. */
int  hal_zero_jpeg(const unsigned char *y, const unsigned char *u, const unsigned char *v, unsigned w, unsigned h,
                   unsigned ys, unsigned cs, int quality, unsigned char **out, size_t *len);
void hal_zero_jpeg_release(void);

#endif /* HAL_ZERO_H */
