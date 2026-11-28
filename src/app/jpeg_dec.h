/* SPDX-License-Identifier: GPL-3.0-or-later */
/* jpeg_dec.h — a JPEG made small for the screen: a camera's snapshot as
 * the AI page shows it (the picture to draw the detection on, an event's
 * thumbnail). Baseline JPEG (what cameras and jpeg_enc.c write), decoded
 * by LVGL's TJpgDec one MCU at a time and sampled down into the result
 * as it comes, so a 4K picture needs no 4K buffer. */
#ifndef JPEG_DEC_H
#define JPEG_DEC_H

#include <stddef.h>
#include <stdint.h>

/* The JPEG at most max_w x max_h, its aspect kept: *px (malloc'd,
 * XRGB8888, *w x *h). 0, or -1 (not a JPEG it can decode, no memory). */
int jpeg_dec_xrgb(const uint8_t *jpg, size_t len, int max_w, int max_h, uint32_t **px, int *w, int *h);

#endif /* JPEG_DEC_H */
