/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vdec_out.c — display order for streams that reorder (vdec_out.h). The
 * VO shows a channel's buffers in the order they are given back and has no
 * way to hold one for later, so a picture decoded ahead of its turn waits
 * in a buffer of its own and is copied into a VO buffer when it is due:
 * one 1D copy (luma and chroma are contiguous with the VO's own layout) by
 * open_dma (/dev/dma, the PL330), the CPU touching no pixel. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "vdec_out.h"
#include "vo_out.h"

#define DMA_COPY 0x400c4401u            /* {src, dst, len}: len a multiple of 8 */

static int g_dma = -2;                  /* -2 not opened yet, -1 none */

/* /dev/dma, opened once: 0, or -1 where the firmware has no open_dma (the
 * XM8536D's loads none). */
static int dma_open(void)
{
    if (g_dma == -2) {
        g_dma = open("/dev/dma", O_RDWR | O_CLOEXEC);
        if (g_dma < 0) perror("xiongmai: /dev/dma, streams that reorder are refused");
    }
    return g_dma < 0 ? -1 : 0;
}

static int dma_copy(uint32_t src, uint32_t dst, uint32_t len)
{
    if (dma_open()) return -1;
    uint32_t a[3] = { src, dst, (len + 7) & ~7u };
    return ioctl(g_dma, DMA_COPY, a);
}

int vdec_out_ensure(vdec_out_t *o, const vdec_mem_ops_t *mem, int ch, unsigned n_slots)
{
    unsigned w, h, stride;
    if (dma_open()) return -2;
    if (vo_chn_geometry(ch, &w, &h, &stride)) return -1;
    if (o->mem.map && o->w == w && o->h == h && o->stride == stride && o->n >= n_slots) return 0;
    vdec_out_free(o, mem);
    char name[32];
    snprintf(name, sizeof name, "vigil_vdec_out%d", ch);
    uint32_t size = (stride * h * 3 / 2 + 4095) & ~4095u;
    if (mem->get(&o->mem, name, size * n_slots)) return -2;
    o->n = n_slots;
    o->w = w;
    o->h = h;
    o->stride = stride;
    o->size = size;
    memset(o->have, 0, sizeof o->have);
    return 0;
}

void vdec_out_target(const vdec_out_t *o, unsigned s, uint32_t *y, uint32_t *c, unsigned *stride, unsigned *w,
                     unsigned *h)
{
    *y = o->mem.phys + s * o->size;
    *c = *y + o->stride * o->h;
    *stride = o->stride;
    *w = o->w;
    *h = o->h;
}

void vdec_out_show(vdec_out_t *o, int ch, unsigned s)
{
    if (s >= o->n || !o->have[s]) return;
    o->have[s] = 0;
    vo_chn_buf_t b;
    vo_video_lock();
    if (vo_chn_buf_get(ch, &b) == 0) {
        /* the tile as it was when the picture was made, else it is dropped
         * (the buffer goes back all the same, open_vo shows it) */
        int whole = 0;
        if (b.w == o->w && b.h == o->h && b.stride == o->stride && b.c == b.y + o->stride * o->h)
            whole = dma_copy(o->mem.phys + s * o->size, b.y, o->stride * o->h * 3 / 2) == 0;
        vo_chn_buf_put(ch, &b, whole);
    }
    vo_video_unlock();
}

void vdec_out_free(vdec_out_t *o, const vdec_mem_ops_t *mem)
{
    if (o->mem.map || o->mem.phys) mem->put(&o->mem);
    memset(o, 0, sizeof *o);
}
