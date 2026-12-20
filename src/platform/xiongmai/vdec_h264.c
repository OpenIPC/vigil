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
#include "vdec_out.h"
#include "vo_out.h"

struct vdec_h264 {
    h264_ctx_t        ctx;
    vdec_mem_ops_t    mem;
    vdec_mem_t        dpb, tab;
    vc8kd_h264_slot_t slot[H264_MAX_DPB];
    unsigned          n_slots;
    unsigned          wmbs, hmbs;       /* the largest picture the slots hold */
    int               ch;
    vdec_out_t        out;              /* display order for a stream that reorders */
    struct { uint32_t y, c, stride, w, h; } still;  /* hal_dec_still's output, y 0: none */
};

/* The DPB's block for n slots, their sync words cleared: 0 or -1. */
static int dpb_make(vdec_h264_t *d, unsigned n)
{
    vc8kd_h264_slot_t off;
    uint32_t sz = vc8kd_h264_slot_size(d->wmbs, d->hmbs, &off);
    char name[32];
    snprintf(name, sizeof name, "vigil_vdec_dpb%d", d->ch);
    if (d->mem.get(&d->dpb, name, sz * n)) return -1;
    /* the allocator zeroes; the core sees it so */
    d->mem.flush(&d->dpb, sz * n);
    d->n_slots = n;
    for (unsigned i = 0; i < n; ++i) {
        uint32_t at = d->dpb.phys + i * sz;
        d->slot[i] = (vc8kd_h264_slot_t){ at, at + off.c, at + off.mv, at + off.sync };
    }
    return 0;
}

vdec_h264_t *vdec_h264_new(int ch, const vg_stream_info_t *si, const vdec_mem_ops_t *mem)
{
    vdec_h264_t *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->mem = *mem;
    d->ch = ch;
    d->wmbs = (si->width + 15) / 16;
    d->hmbs = (si->height + 15) / 16;
    /* the references, the picture being decoded, one more (more when the
     * stream reorders: vdec_h264_au) */
    unsigned n = si->refs + 2;
    if (n < 3) n = 3;
    if (n > H264_MAX_DPB) n = H264_MAX_DPB;
    if (dpb_make(d, n)) {
        free(d);
        return NULL;
    }
    char name[32];
    snprintf(name, sizeof name, "vigil_vdec_tab%d", ch);
    if (d->mem.get(&d->tab, name, VC8KD_H264_TAB_SIZE)) {
        d->mem.put(&d->dpb);
        free(d);
        return NULL;
    }
    vc8kd_h264_tab_init(d->tab.map);
    h264_init(&d->ctx, d->n_slots);
    return d;
}

void vdec_h264_still(vdec_h264_t *d, uint32_t y, uint32_t c, unsigned stride, unsigned w, unsigned h)
{
    d->still.y = y;
    d->still.c = c;
    d->still.stride = stride;
    d->still.w = w;
    d->still.h = h;
}

void vdec_h264_free(vdec_h264_t *d)
{
    if (!d) return;
    vdec_out_free(&d->out, &d->mem);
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
    unsigned reorder = d->still.y ? 0 : p->sps->max_num_reorder;
    if (reorder) {
        /* the pictures waiting for their turn need slots of their own: the
         * DPB is made again, and decoding starts again at the next IDR */
        unsigned need = p->sps->max_num_ref_frames + reorder + 2;
        if (need > H264_MAX_DPB) need = H264_MAX_DPB;
        if (d->n_slots < need) {
            h264_done(&d->ctx, 0);
            d->mem.put(&d->dpb);
            if (dpb_make(d, need)) return -2;
            d->ctx.dpb.n_slots = d->n_slots;
            return -1;
        }
        if (vdec_out_ensure(&d->out, &d->mem, ch, d->n_slots)) {
            h264_done(&d->ctx, 0);
            return -1;
        }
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
    int have = 0;
    unsigned cur = (unsigned)d->ctx.dpb.cur;
    if (d->still.y) {
        /* a still for hal_dec_still: into its buffer, no tile */
        in.out.y = d->still.y;
        in.out.c = d->still.c;
        in.out.stride = d->still.stride;
        in.out.w = d->still.w;
        in.out.h = d->still.h;
    } else if (reorder) {
        /* into the slot's own buffer, shown when its turn comes */
        unsigned st, w, h;
        vdec_out_target(&d->out, cur, &in.out.y, &in.out.c, &st, &w, &h);
        in.out.stride = st;
        in.out.w = w;
        in.out.h = h;
    } else {
        vo_video_lock();
        have = vo_chn_buf_get(ch, &b) == 0;
        if (have) {
            in.out.y = b.y;
            in.out.c = b.c;
            in.out.stride = b.stride;
            in.out.w = b.w;
            in.out.h = b.h;
        }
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
    if (!reorder && !d->still.y) vo_video_unlock();
    else if (rc == 0) d->out.have[cur] = 1;
    h264_done(&d->ctx, rc == 0);
    int s;
    while ((s = h264_output(&d->ctx, 0)) >= 0)
        if (reorder) vdec_out_show(&d->out, ch, (unsigned)s);   /* else shown already, by the post-processor */
    return rc == -2 ? -2 : rc < 0 ? -1 : 0;
}
