/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gop_cache.c — the current GOP of a stream (see gop_cache.h). */
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "au_blk.h"
#include "gop_cache.h"
#include "mem_budget.h"

#define GOP_FIRST_AUS 64

static atomic_size_t g_used;
static size_t        g_budget;         /* 0: mem_budget()'s */

size_t gop_cache_used(void) { return atomic_load(&g_used); }
size_t gop_cache_budget(void) { return g_budget ? g_budget : mem_budget()->gop; }
void   gop_cache_set_budget(size_t bytes) { g_budget = bytes; }

/* Take `more` bytes of the budget; 0, or -1 when that would exceed it. */
static int take(size_t more)
{
    size_t u = atomic_load(&g_used);
    do {
        if (u + more > gop_cache_budget()) return -1;
    } while (!atomic_compare_exchange_weak(&g_used, &u, u + more));
    return 0;
}

static void give(size_t less) { atomic_fetch_sub(&g_used, less); }

void gop_cache_init(gop_cache_t *g, size_t limit)
{
    memset(g, 0, sizeof *g);
    g->limit = limit;
}

/* The GOP's AUs let go of (the index kept). */
static void drop_aus(gop_cache_t *g)
{
    for (unsigned i = 0; i < g->n; ++i) {
        give(g->au[i]->size);
        g->held -= g->au[i]->size;
        au_blk_unref(g->au[i]);
    }
    g->n = 0;
    g->len = 0;
}

void gop_cache_free(gop_cache_t *g)
{
    drop_aus(g);
    give(g->held);                      /* the index */
    free(g->au);
    gop_cache_init(g, g->limit);
}

/* Room for one more AU of `size` bytes, within the cap and the budget;
 * its bytes are taken from the budget. */
static int grow(gop_cache_t *g, size_t size)
{
    if (g->n >= GOP_CACHE_AUS) return GOP_OVER_CAP;
    unsigned au_cap = g->au_cap;
    if (g->n >= au_cap) au_cap = au_cap ? au_cap * 2 : GOP_FIRST_AUS;
    size_t index = (size_t)au_cap * sizeof *g->au, more = size + (index - (size_t)g->au_cap * sizeof *g->au);
    if (g->held + more > g->limit) return GOP_OVER_CAP;
    if (take(more) < 0) return GOP_OVER_BUDGET;
    if (au_cap != g->au_cap) {
        const struct au_blk **a = realloc(g->au, index);
        if (!a) {
            give(more);
            return GOP_OVER_BUDGET;     /* out of memory counts as out of budget */
        }
        g->au = a;
        g->held += index - (size_t)g->au_cap * sizeof *g->au;
        g->au_cap = au_cap;
    }
    g->held += size;
    return GOP_KEPT;
}

int gop_cache_add(gop_cache_t *g, const vg_au_t *au, unsigned gen)
{
    if (au->key) {
        drop_aus(g);
        g->valid = 1;
        g->codec = au->codec;
        g->gen = gen;
    } else if (!g->valid) {
        return GOP_IDLE;
    }
    /* A new stream without a keyframe: nothing a decoder could start from. */
    if (au->codec != g->codec || gen != g->gen || au->len > UINT32_MAX) {
        gop_cache_free(g);
        return GOP_OVER_CAP;
    }
    /* the AU's block: the session's (shared), else one of its own */
    au_blk_t *b = au_blk_new(au);
    int rc = b ? grow(g, b->size) : GOP_OVER_BUDGET;
    if (rc != GOP_KEPT) {
        au_blk_unref(b);
        gop_cache_free(g);
        return rc;
    }
    g->au[g->n++] = b;
    g->len += b->len;
    return GOP_KEPT;
}

void gop_cache_get(const gop_cache_t *g, unsigned i, vg_au_t *au)
{
    if (i >= g->n) {
        memset(au, 0, sizeof *au);
        return;
    }
    au_blk_au(g->au[i], au);
    au->key = i == 0;
    au->discont = 0;
}
