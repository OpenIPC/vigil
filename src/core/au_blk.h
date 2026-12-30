/* SPDX-License-Identifier: GPL-3.0-or-later */
/* au_blk.h — one access unit kept once, shared by whoever keeps it.
 *
 * An AU used to be copied by each part of vigild that kept it past the
 * call that handed it over: the GOP cache (Annex-B, back to back), the
 * recording queue and the pre-record buffer (each the writer's form,
 * length-prefixed), a redundant group's lane (a copy of that). On a
 * recorded stream on screen that is the same GOP held two or three times.
 *
 * A block is the AU's bytes as au_norm hands them out (Annex-B), with
 * where its NAL units are, made once by the session (channel.c) and
 * passed along in vg_au_t.blk; a part that keeps the AU takes a
 * reference (au_blk_ref) instead of a copy and lets go of it when done
 * (au_blk_unref). The writer makes its length-prefixed form as it writes
 * (rec_pool.c: each unit after its length, from the block). Any thread;
 * a block never changes once made. What the network's viewers hold of them
 * is counted in view_mem.h. */
#ifndef AU_BLK_H
#define AU_BLK_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#include "vg_types.h"

typedef struct { uint32_t off, len; } au_blk_nal_t;  /* a NAL unit's bytes, after its start code */

typedef struct au_blk {
    atomic_uint          ref;
    unsigned             views;          /* viewers' queues holding it: view_mem.c's own, under its lock */
    vg_codec_t           codec;
    uint8_t              key, discont;
    uint32_t             n_nal;          /* its NAL units, in order (0: MJPEG, a whole picture) */
    uint32_t             len;            /* the AU's bytes */
    size_t               size;           /* what the block takes of the memory */
    uint64_t             pts_us;
    const au_blk_nal_t  *nal;
    const uint8_t       *data;
} au_blk_t;

/* Whether the recorder writes this unit of a `codec` AU into the sample:
 * not the parameter sets (kept beside it) nor an access unit delimiter. */
static inline int au_blk_unit_sample(vg_codec_t codec, const uint8_t *nal)
{
    if (codec == VG_CODEC_H265) {
        int t = (nal[0] >> 1) & 0x3F;
        return t != 35 && (t < 32 || t > 34);
    }
    int t = nal[0] & 0x1F;
    return t != 9 && t != 7 && t != 8;
}

/* A block of `au` (its bytes copied, its units found), its one reference
 * the caller's; NULL out of memory or past 4 GiB. */
au_blk_t *au_blk_new(const vg_au_t *au);

static inline const au_blk_t *au_blk_ref(const au_blk_t *b)
{
    if (b) atomic_fetch_add_explicit(&((au_blk_t *)b)->ref, 1, memory_order_relaxed);
    return b;
}

/* Lets go of a reference: the last one frees it. NULL: nothing. */
void au_blk_unref(const au_blk_t *b);

/* The block as an AU (blk set: a consumer may keep a reference). */
void au_blk_au(const au_blk_t *b, vg_au_t *au);

/* An AU as a block, made at most once and only when a part keeps it
 * (au_blk_share): the session's, for one AU's fan-out. */
typedef struct {
    const vg_au_t *au;
    vg_au_t        shared;
    au_blk_t      *blk;
    int            tried;
} au_blk_share_t;

static inline void au_blk_share_init(au_blk_share_t *s, const vg_au_t *au)
{
    s->au = au;
    s->blk = NULL;
    s->tried = 0;
}

/* The AU with its block (made now if it has none yet); the AU as it was
 * when out of memory. */
const vg_au_t *au_blk_share(au_blk_share_t *s);

/* The AU with its block if one was made, else as it was. */
static inline const vg_au_t *au_blk_shared(const au_blk_share_t *s) { return s->blk ? &s->shared : s->au; }

/* The share's own reference given back (the parts keep theirs). */
static inline void au_blk_share_done(au_blk_share_t *s)
{
    au_blk_unref(s->blk);
    s->blk = NULL;
}

#endif /* AU_BLK_H */
