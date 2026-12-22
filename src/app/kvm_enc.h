/* SPDX-License-Identifier: GPL-3.0-or-later */
/* kvm_enc.h — the zero channel's pictures on the wire: only the parts of
 * the screen that changed since the last picture sent, each a JPEG.
 *
 * One binary WebSocket message per picture, little-endian:
 *
 *   0  u8   'F'
 *   1  u8   flags: 1 = the whole picture (the first, or most of it changed)
 *   2  u16  width, 4 u16 height (the picture's; the screen's or half)
 *   6  u16  n, the parts that follow
 *   8  u32  sequence number (the browser acks it, web.c)
 *   12 n x { u16 x, y, w, h; u32 len; len bytes of JPEG }
 *
 * Changes are found per 16x16 block (a JPEG MCU) against the picture
 * last sent, of which only a 128-bit sum per block is kept (0.1 MiB at
 * 1280x720, the picture would be 1.3, for each viewer); changed blocks are gathered into a few rectangles per band
 * of 64 rows, so a pointer moving or a menu opening sends only that
 * corner, and moving video sends the whole picture as one JPEG. */
#ifndef KVM_ENC_H
#define KVM_ENC_H

#include <stddef.h>
#include <stdint.h>

#include "jpeg_enc.h"

#define KVM_MSG_HEADER  12
#define KVM_PART_HEADER 12

/* A hardware JPEG encoder for a whole picture (hal_zero_jpeg): 0 with
 * *out (malloc'd) and *len, or -1 and the software encoder does it. */
typedef int (*kvm_jpeg_hw_fn)(const jpeg_planes_t *pic, int quality, unsigned char **out, size_t *len);

typedef struct {
    uint64_t a, b;
} kvm_sum_t;

#define KVM_SUM_KEYS 100            /* a block's 96 words, and 4 for the second sum */

typedef struct {
    unsigned       w, h;
    kvm_sum_t     *sent;            /* per block: of the picture last sent */
    kvm_sum_t     *now;             /* ... of the one looked at */
    unsigned char *dirty;           /* per block */
    uint32_t       key[KVM_SUM_KEYS];
    int            have;            /* sent holds one */
    unsigned       seq;
    /* Set after kvm_enc_init where the platform has one: the whole
     * pictures (moving video, most of the screen changed) go to it; the
     * small parts stay in software, where a size of their own costs
     * nothing to set up. */
    kvm_jpeg_hw_fn hw;
    unsigned       n_hw, n_sw;      /* JPEGs made by each, for the stats and the tests */
} kvm_enc_t;

int  kvm_enc_init(kvm_enc_t *e, unsigned w, unsigned h);
void kvm_enc_free(kvm_enc_t *e);

/* What of `pic` (e->w x e->h) differs from the picture last sent, as one
 * message (malloc'd, *msg; *len bytes). 1, 0 when nothing changed, -1
 * out of memory. */
int kvm_enc_frame(kvm_enc_t *e, const jpeg_planes_t *pic, int quality, unsigned char **msg, size_t *len);

#endif /* KVM_ENC_H */
