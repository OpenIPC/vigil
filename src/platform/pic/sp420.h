/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sp420.h — semi-planar 4:2:0 pictures (a plane of Y, one of interleaved
 * chroma) as the decoders and scalers of every platform hand them out,
 * into hal_pic_t's planar 4:2:0: at their own size (a still, a snapshot)
 * or scaled into a rectangle of the screen (the zero channel). Plain C,
 * no SDK header: test_core checks it. The source is often media memory
 * mapped uncached (HiSilicon's HI_MPI_SYS_Mmap, Novatek's user blocks,
 * DRM dumb buffers), where each byte read is a bus transfer: every source
 * row is copied whole, once, before it is split or scaled. */
#ifndef SP420_H
#define SP420_H

#include "hal_display.h"
#include "vg_types.h"

typedef struct {
    const unsigned char *y, *c;
    unsigned w, h;              /* even */
    unsigned ys, cs;            /* bytes per row */
    int      vu;                /* 1: V before U (NV21: HiSilicon's MPP); 0: U first (NV12) */
} sp420_t;

/* `src` scaled into rectangle `r` of `dst` (nearest pixel; r even and
 * inside dst). `row`: at least ys and cs bytes. */
void sp420_draw(const hal_pic_t *dst, const vg_rect_t *r, const sp420_t *src, unsigned char *row);

/* The part `r` of `src` (even, inside it; NULL: all of it) at its own size
 * into a new planar picture: y, u and v in one malloc'd block at out->y
 * (hal_display_still's). 0, or -1 (no memory, an empty part). */
int sp420_copy(const sp420_t *src, const vg_rect_t *r, hal_pic_t *out);

/* All of `src`, `by` times smaller each way (1: sp420_copy; 2, 4), each
 * pixel the mean of the by x by it covers, into a new planar picture as
 * sp420_copy's: only the small picture and a few rows are ever in memory.
 * 0, or -1 (no memory, another `by`, nothing left of it). */
int sp420_shrink(const sp420_t *src, unsigned by, hal_pic_t *out);

#endif /* SP420_H */
