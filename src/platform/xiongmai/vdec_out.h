/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vdec_out.h — pictures put out in display order for streams that
 * reorder (B pictures), vdec_out.c. The post-processor writes each picture
 * as it is decoded; a stream with B pictures is decoded out of display
 * order, so its pictures go to a buffer of their DPB slot's first, at the
 * tile's size, and on to the tile's VO buffer when their turn comes, by
 * the SoC's DMA engine (no CPU copy). */
#ifndef VDEC_OUT_H
#define VDEC_OUT_H

#include <stdint.h>

#include "vdec_h265.h"                  /* vdec_mem_t, vdec_mem_ops_t */

typedef struct {
    vdec_mem_t mem;
    unsigned   n, w, h, stride;         /* slots, the geometry the buffers were made for */
    uint32_t   size;                    /* one slot's NV12 */
    uint8_t    have[16];                /* the slot holds its picture */
} vdec_out_t;

/* The slots' buffers for channel ch's tile as it is now: 0, -1 (no tile
 * now: the next keyframe tries again) or -2 (no media memory for them, or
 * no /dev/dma to show them: the stream is refused, and the core takes the
 * camera's other one). Made again when the tile's size changed (what
 * waited is dropped). */
int  vdec_out_ensure(vdec_out_t *o, const vdec_mem_ops_t *mem, int ch, unsigned n_slots);
/* Where the post-processor puts slot s's picture. */
void vdec_out_target(const vdec_out_t *o, unsigned s, uint32_t *y, uint32_t *c, unsigned *stride, unsigned *w,
                     unsigned *h);
/* Slot s's picture to the tile (when it fits the tile as it is now). */
void vdec_out_show(vdec_out_t *o, int ch, unsigned s);
void vdec_out_free(vdec_out_t *o, const vdec_mem_ops_t *mem);

#endif /* VDEC_OUT_H */
