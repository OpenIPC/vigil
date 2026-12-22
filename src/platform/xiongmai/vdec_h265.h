/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vdec_h265.h — one channel's H.265 decoding on the VC8000D (vdec_h265.c),
 * driven by vdec_xm.c's worker thread. */
#ifndef VDEC_H265_H
#define VDEC_H265_H

#include <stddef.h>
#include <stdint.h>

#include "vg_types.h"

typedef struct vdec_h265 vdec_h265_t;

/* Media memory for the decoder: a cached block named `name` of `size`
 * bytes, physical and mapped (vdec_xm.c's allocator). */
typedef struct {
    uint32_t phys, size;
    uint8_t *map;
    size_t   len;
} vdec_mem_t;
typedef struct {
    int  (*get)(vdec_mem_t *m, const char *name, uint32_t size);
    void (*put)(vdec_mem_t *m);
    void (*flush)(const vdec_mem_t *m, uint32_t len);
} vdec_mem_ops_t;

/* Channel ch's decoder for a stream of si's size and references, its
 * buffers named after ch: NULL when the media memory does not have them. */
vdec_h265_t *vdec_h265_new(int ch, const vg_stream_info_t *si, const vdec_mem_ops_t *mem);
void         vdec_h265_free(vdec_h265_t *d);

/* One access unit (Annex-B), its picture into channel ch's VO buffer
 * (vo_out.c) when one is free. `strm` is the stream buffer the access unit
 * is copied to (STREAM_PAD bytes in). 0: decoded or nothing to decode;
 * -1: undecodable here, the next IRAP picture starts again; -2: a stream
 * this decoder never takes (not Main, reordered pictures, tile columns). */
int vdec_h265_au(vdec_h265_t *d, int ch, const uint8_t *au, size_t len, const vdec_mem_t *strm, uint32_t pad);

/* Back to waiting for an IRAP picture (a reconnect). */
void vdec_h265_reset(vdec_h265_t *d);

/* Every picture into this NV12 buffer (physical; luma, chroma, the rows'
 * stride, the size the post-processor writes) rather than a tile: a
 * decoder of hal_dec_still's own. */
void vdec_h265_hide(vdec_h265_t *d, int on);
void vdec_h265_still(vdec_h265_t *d, uint32_t y, uint32_t c, unsigned stride, unsigned w, unsigned h);

#endif /* VDEC_H265_H */
