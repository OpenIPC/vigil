/* SPDX-License-Identifier: GPL-3.0-or-later */
/* au_blk.c — see au_blk.h. */
#include <stdlib.h>
#include <string.h>

#include "au_blk.h"
#include "au_norm.h"

au_blk_t *au_blk_new(const vg_au_t *au)
{
    if (au->blk) return (au_blk_t *)au_blk_ref(au->blk);
    if (au->len > UINT32_MAX) return NULL;
    /* the units counted, then kept (au_nals keeps where they are: one scan) */
    au_nals_t w;
    size_t n = 0, nl;
    const uint8_t *nal;
    int annexb = au->codec == VG_CODEC_H264 || au->codec == VG_CODEC_H265;
    if (annexb) {
        au_nals_init(&w, au->data, au->len);
        while ((nal = au_nals_next(&w, &nl)))
            if (nl) ++n;
    }
    size_t size = sizeof(au_blk_t) + n * sizeof(au_blk_nal_t) + au->len;
    au_blk_t *b = malloc(size);
    if (!b) return NULL;
    au_blk_nal_t *t = (au_blk_nal_t *)(b + 1);
    uint8_t *d = (uint8_t *)(t + n);
    memcpy(d, au->data, au->len);
    atomic_init(&b->ref, 1);
    b->views = 0;
    b->codec = au->codec;
    b->key = (uint8_t)!!au->key;
    b->discont = (uint8_t)!!au->discont;
    b->n_nal = (uint32_t)n;
    b->len = (uint32_t)au->len;
    b->size = size;
    b->pts_us = au->pts_us;
    b->nal = t;
    b->data = d;
    if (annexb) {
        size_t k = 0;
        au_nals_rewind(&w);
        while ((nal = au_nals_next(&w, &nl)) && k < n)
            if (nl) t[k++] = (au_blk_nal_t){ (uint32_t)(nal - au->data), (uint32_t)nl };
    }
    return b;
}

void au_blk_unref(const au_blk_t *b)
{
    if (b && atomic_fetch_sub_explicit(&((au_blk_t *)b)->ref, 1, memory_order_acq_rel) == 1) free((void *)b);
}

void au_blk_au(const au_blk_t *b, vg_au_t *au)
{
    memset(au, 0, sizeof *au);
    au->codec = b->codec;
    au->data = b->data;
    au->len = b->len;
    au->pts_us = b->pts_us;
    au->key = b->key;
    au->discont = b->discont;
    au->blk = b;
}

const vg_au_t *au_blk_share(au_blk_share_t *s)
{
    if (!s->tried) {
        s->tried = 1;
        s->blk = au_blk_new(s->au);
        if (s->blk) {
            s->shared = *s->au;
            s->shared.blk = s->blk;
        }
    }
    return au_blk_shared(s);
}
