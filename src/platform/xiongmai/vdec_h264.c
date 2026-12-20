/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vdec_h264.c — one channel's H.264 decoding on the VC8000D: the stream
 * side parses (src/core/h264_hdr.c), this keeps the channel's decoded
 * picture buffer and table buffer in media memory and runs each picture
 * (vc8kd_h264.c, vc8kd.c), the post-processor writing it into the
 * channel's VO buffer. As vdec_h265.c: the post-processor runs inline, so
 * a picture reaches the screen in decoding order and a stream that
 * reorders is refused (vdec_xm.c's B-frame note). */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "h264_hdr.h"
#include "vc8kd.h"
#include "vc8kd_h264.h"
#include "vdec_h264.h"
#include "vo_out.h"

struct vdec_h264 {
    h264_ctx_t        ctx;
    vdec_mem_ops_t    mem;
    vdec_mem_t        dpb, tab;
    vc8kd_h264_slot_t slot[H264_MAX_DPB];
    unsigned          n_slots;
    unsigned          wmbs, hmbs;       /* the largest picture the slots hold */
    int               ch;
};

vdec_h264_t *vdec_h264_new(int ch, const vg_stream_info_t *si, const vdec_mem_ops_t *mem)
{
    vdec_h264_t *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->mem = *mem;
    d->ch = ch;
    d->wmbs = (si->width + 15) / 16;
    d->hmbs = (si->height + 15) / 16;
    /* the references, the picture being decoded, one more */
    d->n_slots = si->refs + 2;
    if (d->n_slots < 3) d->n_slots = 3;
    if (d->n_slots > H264_MAX_DPB) d->n_slots = H264_MAX_DPB;
    vc8kd_h264_slot_t off;
    uint32_t sz = vc8kd_h264_slot_size(d->wmbs, d->hmbs, &off);
    char name[32];
    snprintf(name, sizeof name, "vigil_vdec_dpb%d", ch);
    if (d->mem.get(&d->dpb, name, sz * d->n_slots)) {
        free(d);
        return NULL;
    }
    snprintf(name, sizeof name, "vigil_vdec_tab%d", ch);
    if (d->mem.get(&d->tab, name, VC8KD_H264_TAB_SIZE)) {
        d->mem.put(&d->dpb);
        free(d);
        return NULL;
    }
    /* the slots' sync words start cleared (the allocator zeroes) and the
     * core sees them so */
    d->mem.flush(&d->dpb, sz * d->n_slots);
    vc8kd_h264_tab_init(d->tab.map);
    for (unsigned i = 0; i < d->n_slots; ++i) {
        uint32_t at = d->dpb.phys + i * sz;
        d->slot[i] = (vc8kd_h264_slot_t){ at, at + off.c, at + off.mv, at + off.sync };
    }
    h264_init(&d->ctx, d->n_slots);
    return d;
}

void vdec_h264_free(vdec_h264_t *d)
{
    if (!d) return;
    d->mem.put(&d->tab);
    d->mem.put(&d->dpb);
    free(d);
}

void vdec_h264_reset(vdec_h264_t *d)
{
    if (d) h264_reset(&d->ctx);
}

static int next_nal(const uint8_t *buf, size_t len, size_t *at, const uint8_t **nal, size_t *n)
{
    size_t i = *at;
    while (i + 3 <= len && !(buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1)) ++i;
    if (i + 3 > len) return -1;
    i += 3;
    size_t j = i;
    while (j + 3 <= len && !(buf[j] == 0 && buf[j + 1] == 0 && (buf[j + 2] == 1 || (buf[j + 2] == 0 && j + 3 < len && buf[j + 3] == 1))))
        ++j;
    if (j + 3 > len) j = len;
    *nal = buf + i;
    *n = j - i;
    *at = j;
    return 0;
}

int vdec_h264_au(vdec_h264_t *d, int ch, const uint8_t *au, size_t len, const vdec_mem_t *strm, uint32_t pad)
{
    size_t at = 0, n, slice_at = len;
    const uint8_t *nal;
    int pic = 0;
    while (next_nal(au, len, &at, &nal, &n) == 0) {
        unsigned t = nal[0] & 0x1f;
        /* the core is given the stream from the picture's first slice: it
         * takes every NAL unit it is given for a slice */
        if ((t == 1 || t == 5) && slice_at == len) slice_at = (size_t)(nal - au) - 3;
        int rc = h264_nal(&d->ctx, nal, n);
        if (rc == H264_E_UNSUPPORTED) return -2;
        if (rc < 0) {
            h264_reset(&d->ctx);
            return -1;
        }
        if (rc == H264_PICTURE) pic = 1;
        if (rc == H264_SKIP) return 0;
    }
    if (!pic) return 0;
    h264_pic_t *p = &d->ctx.pic;
    if (p->sps->max_num_reorder > 0) {
        h264_done(&d->ctx, 0);
        return -2;
    }
    if (p->sps->width_mbs > d->wmbs || p->sps->height_mbs > d->hmbs) {
        /* larger than the slots: opened again for the new size */
        h264_done(&d->ctx, 0);
        return -1;
    }
    au += slice_at;
    len -= slice_at;
    memcpy(strm->map + pad, au, len);
    d->mem.flush(strm, pad + (uint32_t)len);
    uint32_t regs[VC8KD_REGS];
    vc8kd_h264_in_t in = {
        .pic = p, .dpb = &d->ctx.dpb, .slot = d->slot,
        .strm = strm->phys + pad, .strm_len = (uint32_t)len, .strm_buf = strm->size - pad,
        .pp384 = vc8kd_pp_at384(),
    };
    vo_chn_buf_t b;
    vo_video_lock();
    int have = vo_chn_buf_get(ch, &b) == 0;
    if (have) {
        in.out.y = b.y;
        in.out.c = b.c;
        in.out.stride = b.stride;
        in.out.w = b.w;
        in.out.h = b.h;
    }
    int rc = vc8kd_h264_regs(regs, &in, d->tab.map, d->tab.phys);
    if (rc == 0) {
        d->mem.flush(&d->tab, VC8KD_H264_TAB_SIZE);
        rc = vc8kd_run(regs);
        if (rc < 0)
            fprintf(stderr, "xiongmai: CAM%d H.264 decoder: frame_num %u POC %d (%s), %ux%u\n", ch + 1, p->frame_num,
                    (int)p->poc, p->idr ? "IDR" : p->slice_type == 2 ? "I" : "P", p->sps->width, p->sps->height);
    }
    if (have) vo_chn_buf_put(ch, &b);
    vo_video_unlock();
    h264_done(&d->ctx, rc == 0);
    while (h264_output(&d->ctx, 0) >= 0) {}     /* shown already, by the post-processor */
    return rc == -2 ? -2 : rc < 0 ? -1 : 0;
}
