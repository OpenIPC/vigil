/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gop_cache.h — the current GOP of a stream, for a decoder that opens
 * mid-GOP.
 *
 * A decoder can only start at a keyframe; a camera sends one every 1-4 s.
 * A session that keeps the access units since its last keyframe (as
 * au_norm hands them out: the keyframe carries its parameter sets) can
 * open a decoder at once and feed it the GOP so far, then go on live, so
 * switching between a camera's streams, or bringing a channel back on
 * screen, does not wait for the camera's next keyframe.
 *
 * Each cache has a cap, and all caches together a budget (gop_cache_budget:
 * mem_budget.h's share of the board's RAM, unless gop_cache_set_budget):
 * a GOP that outgrows either is dropped and nothing is kept until the next
 * keyframe; a switch meanwhile waits for that keyframe as it would
 * without a cache. The cache keeps each AU's block (au_blk.h): the one
 * the recorder and the servers keep too, not a copy of its own, and only
 * the memory the GOP's AUs take (it once held a buffer grown by
 * doubling: a 2.1 MB GOP in 4 MB).
 *
 * One thread per cache; the budget is shared (atomic).
 */
#ifndef GOP_CACHE_H
#define GOP_CACHE_H

#include <stddef.h>
#include <stdint.h>

#include "vg_types.h"

/* The most AUs a GOP may have (20 s at 25 fps and then some). */
#define GOP_CACHE_AUS    1024

struct au_blk;

typedef struct {
    size_t      limit;              /* this cache's cap, blocks and index */
    const struct au_blk **au;       /* the GOP's AUs, a reference each */
    unsigned    n, au_cap;
    size_t      len;                /* their bytes */
    size_t      held;               /* what it holds of the budget: the blocks and the index */
    vg_codec_t  codec;
    unsigned    gen;                /* au_norm info_gen at the keyframe */
    int         valid;              /* holds a keyframe and every AU since */
} gop_cache_t;

/* Anything held (memory), a GOP or only its index. */
static inline int gop_cache_holds(const gop_cache_t *g) { return g->held != 0; }

/* What gop_cache_add did. */
enum { GOP_KEPT = 0, GOP_IDLE = 1, GOP_OVER_CAP = -1, GOP_OVER_BUDGET = -2 };

void gop_cache_init(gop_cache_t *g, size_t limit);
/* Give back the memory; nothing is kept until the next keyframe. */
void gop_cache_free(gop_cache_t *g);

/* One normalized AU of the stream (`gen`: its au_norm info_gen). A
 * keyframe starts the GOP over. GOP_IDLE: not kept, there is no keyframe
 * yet; GOP_OVER_*: the GOP did not fit and is dropped (its memory given
 * back) until the next keyframe. */
int  gop_cache_add(gop_cache_t *g, const vg_au_t *au, unsigned gen);

/* A whole GOP so far: its keyframe and every AU after it. */
static inline int gop_cache_ready(const gop_cache_t *g) { return g->valid && g->n > 0; }

/* AU i of the GOP (0: the keyframe), its block's (au.blk set: a
 * consumer may keep a reference). */
void gop_cache_get(const gop_cache_t *g, unsigned i, vg_au_t *au);

/* Bytes all caches hold now, and their budget. Set the budget before
 * caching starts (tests); 0: mem_budget.h's again. */
size_t gop_cache_used(void);
size_t gop_cache_budget(void);
void   gop_cache_set_budget(size_t bytes);

#endif /* GOP_CACHE_H */
