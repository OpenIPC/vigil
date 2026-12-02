/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fake_h264.h — I_PCM H.264 pictures for the generic platform's tests. */
#ifndef FAKE_H264_H
#define FAKE_H264_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    const uint8_t *y, *u, *v;
    unsigned       w, h, ys, cs;    /* w, h even */
} fake_pic_t;

/* One IDR access unit (SPS, PPS, slice; Annex-B) of `pic`: 0 with *out
 * (malloc'd) and *len, or -1. */
int fake_h264_frame(const fake_pic_t *pic, unsigned idr_id, uint8_t **out, size_t *len);

#endif /* FAKE_H264_H */
