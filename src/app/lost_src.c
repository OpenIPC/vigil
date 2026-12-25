/* SPDX-License-Identifier: GPL-3.0-or-later */
/* lost_src.c — the lost-things search's sampler (lost_job.h): a
 * recording's keyframe at a time (rec_q_keyframe), decoded on the side
 * (snapshot_key_pic: the one side decoder the snapshots and the Day
 * summary's tiles share) and read at the box (lost_pic.c). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lost_job.h"
#include "lost_pic.h"
#include "lost_src.h"
#include "rec_read.h"
#include "rec_store.h"
#include "snapshot.h"

int lost_src_sample(int cam1, int stream, uint64_t at_us, uint64_t within_us, const lost_box_t *box,
                    lost_sample_t *out, uint64_t *key_us, unsigned *pic_w, unsigned *pic_h, unsigned *shrink,
                    char *err, size_t cap)
{
    rec_store_status_t *st = malloc(sizeof *st);
    int ready = 0;
    if (st) {
        rec_store_status(st);
        ready = st->state == RP_READY || st->state == RP_READONLY;
        free(st);
    }
    rec_pool_t *pool = ready ? rec_store_pool() : NULL;
    if (!pool) {
        snprintf(err, cap, "no recording disk");
        return -1;
    }
    uint8_t *au = NULL;
    size_t alen = 0;
    vg_codec_t codec = VG_CODEC_H264;
    vg_stream_info_t si;
    memset(&si, 0, sizeof si);
    if (rec_q_keyframe(pool, cam1, stream, at_us, within_us, &au, &alen, &codec, &si, key_us) < 0) return 1;
    vg_au_t k = { codec, au, alen, *key_us, 1, 0 };
    hal_pic_t pic;
    int rc = snapshot_key_pic(codec, &si, &k, shrink, &pic, err, cap);
    free(au);
    if (rc < 0) return -1;
    rc = lost_pic_sample(pic.y, pic.ys, pic.u, pic.v, pic.cs, pic.w, pic.h, box, out);
    *pic_w = pic.w;
    *pic_h = pic.h;
    snapshot_key_pic_done(&pic);
    if (rc < 0) {
        snprintf(err, cap, "the box is outside a %ux%u picture", *pic_w, *pic_h);
        return -1;
    }
    return 0;
}
