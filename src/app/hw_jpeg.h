/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hw_jpeg.h — the platform's JPEG encoder (hal_zero.h: hal_zero_jpeg),
 * shared by the zero channel's pictures (kvm.c) and the snapshots
 * (snapshot.c): one encoder, set up for one size at a time, so they take
 * turns under one lock, and it is given back when neither holds it. */
#ifndef HW_JPEG_H
#define HW_JPEG_H

#include <stddef.h>

#include "jpeg_enc.h"

/* 1 when the platform has a JPEG encoder (and VIGIL_KVM_SOFT_JPEG is not
 * set, for measuring one against the other). */
int  hw_jpeg_available(void);

/* A user of the encoder (the Console's viewers): while any holds it, it
 * keeps its set-up; the last drop gives it back (hal_zero_jpeg_release).
 * The snapshots do not hold it: what they set up stays for the next one,
 * given back after 30 s unused while no viewer holds it. */
void hw_jpeg_hold(void);
void hw_jpeg_drop(void);

/* One JPEG of `p` at `quality` (1..100). 0 with *out (malloc'd) and *len;
 * -2: not this size, encode this one in software; -1: in software from
 * now on (refused, logged once; a hold after the last drop tries again). */
int  hw_jpeg(const jpeg_planes_t *p, int quality, unsigned char **out, size_t *len);
/* As hw_jpeg, but -2 at once while another picture is being encoded: a
 * snapshot does not keep the Console's pictures (and the zero channel's
 * composing, which they hold up) waiting; it encodes in software then. */
int  hw_jpeg_try(const jpeg_planes_t *p, int quality, unsigned char **out, size_t *len);

/* Before hal_shutdown, after everything that encodes has stopped: the
 * idle thread joined, the encoder given back; later calls encode in
 * software (-2). */
void hw_jpeg_stop(void);

#endif /* HW_JPEG_H */
