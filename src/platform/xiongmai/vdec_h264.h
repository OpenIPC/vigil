/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vdec_h264.h — one channel's H.264 decoding on the VC8000D
 * (vdec_h264.c), driven by vdec_xm.c's worker thread; as vdec_h265.h. */
#ifndef VDEC_H264_H
#define VDEC_H264_H

#include <stddef.h>
#include <stdint.h>

#include "vdec_h265.h"                  /* vdec_mem_t, vdec_mem_ops_t */
#include "vg_types.h"

typedef struct vdec_h264 vdec_h264_t;

vdec_h264_t *vdec_h264_new(int ch, const vg_stream_info_t *si, const vdec_mem_ops_t *mem);
void         vdec_h264_free(vdec_h264_t *d);

/* One access unit (Annex-B), its picture into channel ch's VO buffer when
 * one is free. 0: decoded or nothing to decode; -1: undecodable here, the
 * next IDR starts again; -2: a stream this decoder never takes. */
int vdec_h264_au(vdec_h264_t *d, int ch, const uint8_t *au, size_t len, const vdec_mem_t *strm, uint32_t pad);

void vdec_h264_reset(vdec_h264_t *d);

/* Every picture into this NV12 buffer (physical; luma, chroma, the rows'
 * stride, the size the post-processor writes) rather than a tile: a
 * decoder of hal_dec_still's own. */
void vdec_h264_hide(vdec_h264_t *d, int on);
void vdec_h264_still(vdec_h264_t *d, uint32_t y, uint32_t c, unsigned stride, unsigned w, unsigned h);

#endif /* VDEC_H264_H */
