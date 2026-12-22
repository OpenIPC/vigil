/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vc8kd_h265.h — an H.265 picture's register image for the VC8000D
 * (vc8kd_h265.c). */
#ifndef VC8KD_H265_H
#define VC8KD_H265_H

#include <stdint.h>

#include "h265_hdr.h"
#include "vc8kd.h"

/* A DPB slot's buffers (physical): luma, chroma, motion vectors, and the
 * reference compression tables of luma and chroma. */
typedef struct {
    uint32_t y, c, mv, ty, tc;
} vc8kd_slot_t;

typedef struct {
    const h265_pic_t *pic;
    const vc8kd_slot_t *slot;           /* the DPB's slots, h265_dpb_t's numbering */
    const int32_t *slot_poc;            /* each slot's picture's POC */
    unsigned cur;                       /* the slot decoded into */
    uint32_t strm, strm_len;            /* the access unit (physical, bytes) */
    uint32_t strm_buf;                  /* the stream buffer's length from strm */
    struct {
        uint32_t y, c, stride, w, h;    /* the post-processor's NV12 output; y 0: none */
    } out;
    int pp384;                          /* the XM8536E core's post-processor (vc8kd_pp384) */
} vc8kd_h265_in_t;

/* The table buffer: tile sizes from 0, the scaling lists from here. */
#define VC8KD_SCALING_AT 256
#define VC8KD_TAB_SIZE   2048

/* The register image of one picture into r[VC8KD_REGS], its tables into
 * `tab` (VC8KD_TAB_SIZE bytes, mapped; physical `tab_phys`), which the
 * caller flushes. 0, or -2: a stream the core is not given (not 8-bit
 * 4:2:0, or tile columns). */
int vc8kd_h265_regs(uint32_t *r, const vc8kd_h265_in_t *in, uint8_t *tab, uint32_t tab_phys);

/* A slot's size for a w x h picture with 2^log2_ctb CTBs, and where its
 * chroma and motion vectors start in it. */
/* The post-processor's fields into r: the visible (cropped) picture
 * vw x vh at cx, cy scaled down to ow x oh (no further than the picture). */
void vc8kd_pp(uint32_t *r, unsigned vw, unsigned vh, unsigned cx, unsigned cy, unsigned ow, unsigned oh);

/* The same on the XM8536E's core, whose post-processor is at swreg384,
 * and its output's addresses and strides. */
void vc8kd_pp384(uint32_t *r, unsigned vw, unsigned vh, unsigned cx, unsigned cy, unsigned ow, unsigned oh,
                 uint32_t y, uint32_t c, uint32_t stride);

uint32_t vc8kd_h265_slot_size(unsigned w, unsigned h, unsigned log2_ctb, vc8kd_slot_t *off);

#endif /* VC8KD_H265_H */
