/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vc8kd_h264.h — an H.264 picture's register image for the VC8000D
 * (mode 15), and its table buffer (vc8kd_h264.c). */
#ifndef VC8KD_H264_H
#define VC8KD_H264_H

#include <stdint.h>

#include "h264_hdr.h"
#include "vc8kd.h"

/* A DPB slot's buffers (physical): luma, chroma, the direct-mode motion
 * vectors, and the 32 bytes the core keeps its progress in. */
typedef struct {
    uint32_t y, c, mv, sync;
} vc8kd_h264_slot_t;

typedef struct {
    const h264_pic_t *pic;
    const h264_dpb_t *dpb;
    const vc8kd_h264_slot_t *slot;      /* h264_dpb_t's numbering */
    uint32_t strm, strm_len, strm_buf;  /* as vc8kd_h265_in_t's */
    struct {
        uint32_t y, c, stride, w, h;    /* the post-processor's NV12 output; y 0: none */
    } out;
    int pp384;                          /* the XM8536E core's post-processor */
} vc8kd_h264_in_t;

/* The table buffer: the CABAC initialisation values, the DPB's picture
 * order counts after them, then the scaling lists. */
#define VC8KD_H264_CABAC_SIZE 3680
#define VC8KD_H264_POC_AT     VC8KD_H264_CABAC_SIZE
#define VC8KD_H264_SCALE_AT   (VC8KD_H264_CABAC_SIZE + 144)
#define VC8KD_H264_TAB_SIZE   4096

/* The constant part of the table buffer (the CABAC values), once. */
void vc8kd_h264_tab_init(uint8_t *tab);

/* The register image of one picture into r[VC8KD_REGS], its POCs and
 * scaling lists into `tab`, which the caller flushes. 0, or -2: a stream
 * the core is not given. */
int vc8kd_h264_regs(uint32_t *r, const vc8kd_h264_in_t *in, uint8_t *tab, uint32_t tab_phys);

/* A slot's size for a picture of w x h macroblocks, and where its parts
 * are in it. */
uint32_t vc8kd_h264_slot_size(unsigned wmbs, unsigned hmbs, vc8kd_h264_slot_t *off);

/* The luma rows' stride the core writes the DPB with (4x4 tiles). */
uint32_t vc8kd_h264_stride(unsigned wmbs);

#endif /* VC8KD_H264_H */
