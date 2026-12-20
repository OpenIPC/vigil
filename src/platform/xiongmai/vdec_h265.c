/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vdec_h265.c — one channel's H.265 decoding on the VC8000D: the stream
 * side parses (src/core/h265_hdr.c), this keeps the channel's decoded
 * picture buffer in media memory and runs each picture (vc8kd_h265.c,
 * vc8kd.c), the post-processor writing it into the channel's VO buffer.
 *
 * The post-processor runs inline, so a picture reaches the screen in
 * decoding order: a stream that reorders (B-frames with max_num_reorder >
 * 0) is refused, and the core then takes the camera's other stream. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "h265_hdr.h"
#include "vc8kd.h"
#include "vc8kd_h265.h"
#include "vdec_h265.h"
#include "vdec_out.h"
#include "vo_out.h"

struct vdec_h265 {
    h265_ctx_t   ctx;
    vdec_mem_ops_t mem;
    vdec_mem_t   dpb, tab;
    vc8kd_slot_t slot[H265_MAX_DPB];
    int32_t      slot_poc[H265_MAX_DPB];
    unsigned     n_slots;
    unsigned     w, h;                  /* the largest picture the slots hold */
    int          ch;
    vdec_out_t   out;                   /* display order for a stream that reorders */
    struct { uint32_t y, c, stride, w, h; } still;  /* hal_dec_still's output, y 0: none */
};

/* The smallest CTB (16) gives the most motion-vector space for a size. */
#define WORST_LOG2_CTB 4

/* The DPB's block for n slots: 0 or -1. */
static int dpb_make(vdec_h265_t *d, unsigned n)
{
    vc8kd_slot_t off;
    uint32_t sz = vc8kd_h265_slot_size(d->w, d->h, WORST_LOG2_CTB, &off);
    char name[32];
    snprintf(name, sizeof name, "vigil_vdec_dpb%d", d->ch);
    if (d->mem.get(&d->dpb, name, sz * n)) return -1;
    d->n_slots = n;
    for (unsigned i = 0; i < n; ++i) {
        uint32_t at = d->dpb.phys + i * sz;
        d->slot[i] = (vc8kd_slot_t){ at, at + off.c, at + off.mv, at + off.ty, at + off.tc };
    }
    return 0;
}

vdec_h265_t *vdec_h265_new(int ch, const vg_stream_info_t *si, const vdec_mem_ops_t *mem)
{
    vdec_h265_t *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->mem = *mem;
    d->ch = ch;
    d->w = si->width;
    d->h = si->height;
    /* the references, the picture being decoded, one more for a picture
     * still on its way out (more when the stream reorders: vdec_h265_au) */
    unsigned n = si->refs + 2;
    if (n < 3) n = 3;
    if (n > H265_MAX_DPB) n = H265_MAX_DPB;
    char name[32];
    snprintf(name, sizeof name, "vigil_vdec_tab%d", ch);
    if (dpb_make(d, n)) {
        free(d);
        return NULL;
    }
    if (d->mem.get(&d->tab, name, VC8KD_TAB_SIZE)) {
        d->mem.put(&d->dpb);
        free(d);
        return NULL;
    }
    h265_init(&d->ctx, d->n_slots);
    return d;
}

void vdec_h265_still(vdec_h265_t *d, uint32_t y, uint32_t c, unsigned stride, unsigned w, unsigned h)
{
    d->still.y = y;
    d->still.c = c;
    d->still.stride = stride;
    d->still.w = w;
    d->still.h = h;
}

void vdec_h265_free(vdec_h265_t *d)
{
    if (!d) return;
    vdec_out_free(&d->out, &d->mem);
    d->mem.put(&d->tab);
    d->mem.put(&d->dpb);
    free(d);
}

void vdec_h265_reset(vdec_h265_t *d)
{
    if (d) h265_reset(&d->ctx);
}

/* The first few runs that fail, kept for a look at what the core was
 * given: /tmp/vigil-vdec-fail-N.regs (the register image pushed, then the
 * one read back, 437 little-endian words each) and .au (the access unit),
 * and a line in the log. While the decoder is being brought up on boards. */
static void dump_failure(const vdec_h265_t *d, const h265_pic_t *p, const vc8kd_h265_in_t *in,
                         const uint32_t *pushed, const uint32_t *pulled, const uint8_t *au, size_t len)
{
    static int n;
    fprintf(stderr, "xiongmai: CAM%d decoder: POC %d (NAL %u, %u ref), %ux%u into %ux%u, %zu bytes\n", d->ch + 1,
            (int)p->poc, p->nal_type, p->n_st_before + p->n_st_after + p->n_lt_curr, p->sps->width, p->sps->height,
            in->out.w, in->out.h, len);
    if (n >= 4) return;
    char path[64];
    snprintf(path, sizeof path, "/tmp/vigil-vdec-fail-%d.regs", n);
    FILE *f = fopen(path, "wb");
    if (f) {
        fwrite(pushed, 4, VC8KD_REGS, f);
        fwrite(pulled, 4, VC8KD_REGS, f);
        fclose(f);
    }
    snprintf(path, sizeof path, "/tmp/vigil-vdec-fail-%d.au", n);
    f = fopen(path, "wb");
    if (f) {
        fwrite(au, 1, len, f);
        fclose(f);
    }
    ++n;
}

/* The next NAL unit at or after *at in buf (Annex-B): its start and length
 * (without its start code), *at moved past it. 0 or -1 at the end. */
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

int vdec_h265_au(vdec_h265_t *d, int ch, const uint8_t *au, size_t len, const vdec_mem_t *strm, uint32_t pad)
{
    size_t at = 0, n;
    const uint8_t *nal;
    int pic = 0;
    while (next_nal(au, len, &at, &nal, &n) == 0) {
        int rc = h265_nal(&d->ctx, nal, n);
        if (rc == H265_E_UNSUPPORTED) return -2;
        if (rc < 0) {
            h265_reset(&d->ctx);
            return -1;
        }
        if (rc == H265_PICTURE) pic = 1;
        if (rc == H265_SKIP) return 0;          /* nothing of this picture to decode */
    }
    if (!pic) return 0;
    h265_pic_t *p = &d->ctx.pic;
    unsigned reorder = d->still.y ? 0 : p->sps->max_num_reorder;
    if (reorder) {
        /* the pictures waiting for their turn need slots of their own: the
         * DPB is made again for the SPS's size, and decoding starts again
         * at the next IRAP picture */
        unsigned need = p->sps->max_dec_pic_buffering + 2;
        if (need > H265_MAX_DPB) need = H265_MAX_DPB;
        if (d->n_slots < need) {
            h265_done(&d->ctx, 0);
            h265_reset(&d->ctx);
            d->mem.put(&d->dpb);
            if (dpb_make(d, need)) return -2;
            d->ctx.dpb.n_slots = d->n_slots;
            return -1;
        }
        if (vdec_out_ensure(&d->out, &d->mem, ch, d->n_slots)) {
            h265_done(&d->ctx, 0);
            return -1;
        }
    }
    if (p->sps->width > d->w || p->sps->height > d->h) {
        /* larger than the slots: the core opens the decoder again for
         * the new size (its stream info changes with the SPS) */
        h265_done(&d->ctx, 0);
        return -1;
    }
    for (unsigned i = 0; i < d->n_slots; ++i) d->slot_poc[i] = d->ctx.dpb.slot[i].poc;

    memcpy(strm->map + pad, au, len);
    d->mem.flush(strm, pad + (uint32_t)len);
    uint32_t regs[VC8KD_REGS];
    vc8kd_h265_in_t in = {
        .pic = p, .slot = d->slot, .slot_poc = d->slot_poc, .cur = (unsigned)d->ctx.dpb.cur,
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
    int rc = vc8kd_h265_regs(regs, &in, d->tab.map, d->tab.phys);
    uint32_t pushed[VC8KD_REGS];
    if (rc == 0) {
        d->mem.flush(&d->tab, VC8KD_TAB_SIZE);
        memcpy(pushed, regs, sizeof pushed);
        /* the QEMU model tells instances apart by the tile table's address,
         * which is already the channel's own (swreg167) */
        rc = vc8kd_run(regs);
        if (rc < 0) dump_failure(d, p, &in, pushed, regs, au, len);
    }
    if (have) vo_chn_buf_put(ch, &b);           /* open_vo shows what it gives out */
    if (!reorder && !d->still.y) vo_video_unlock();
    else if (rc == 0) d->out.have[cur] = 1;
    h265_done(&d->ctx, rc == 0);
    int s;
    while ((s = h265_output(&d->ctx, 0)) >= 0)
        if (reorder) vdec_out_show(&d->out, ch, (unsigned)s);   /* else shown already, by the post-processor */
    return rc == -2 ? -2 : rc < 0 ? -1 : 0;
}
