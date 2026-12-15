/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mem_budget.c — see mem_budget.h. */
#include "mem_budget.h"

#define MIB ((size_t)1 << 20)

/* The most of each: what vigil had before the budgets followed the RAM. */
#define GOP_MOST         (24 * MIB)
#define PRE_MOST         (16 * MIB)
/* How far the cameras' current GOPs may raise the pre-record's budget:
 * no further than a target's queue takes of flushed pre-record (also
 * 1/8, QUEUE_MOST). Several cameras' events at once flush it all to one
 * target oldest first; more than that queue takes would push out their
 * newest GOPs, the ones the events are in. */
#define QUEUE_MOST       (24 * MIB)
#define PRE_GOPS_MOST    QUEUE_MOST
#define QUEUE_START_MOST (64 * MIB)
#define RINGS_MOST       (6 * MIB)
#define AI_MOST          (24 * MIB)

static const mem_budget_t k_most = { GOP_MOST, PRE_MOST, PRE_GOPS_MOST, QUEUE_MOST, QUEUE_START_MOST, RINGS_MOST,
                                     AI_MOST };
static mem_budget_t g_b;
static int g_set;

static size_t share(unsigned long long mem, unsigned div, size_t lo, size_t hi)
{
    if (!mem) return hi;
    unsigned long long v = mem / div;
    return v < lo ? lo : v > hi ? hi : (size_t)v;
}

void mem_budget_for(unsigned long long mem, mem_budget_t *b)
{
    b->gop = share(mem, 16, 4 * MIB, GOP_MOST);
    b->pre = share(mem, 16, 4 * MIB, PRE_MOST);
    b->pre_gops = share(mem, 8, 4 * MIB, PRE_GOPS_MOST);
    b->queue = share(mem, 8, 4 * MIB, QUEUE_MOST);
    b->queue_start = share(mem, 8, 4 * MIB, QUEUE_START_MOST);
    b->netip_rings = share(mem, 32, 5 * MIB / 4, RINGS_MOST);    /* a main stream's and a sub-stream's */
    b->netip_ai = share(mem, 16, 4 * MIB, AI_MOST);
}

void mem_budget_set(unsigned long long mem)
{
    mem_budget_for(mem, &g_b);
    g_set = 1;
}

const mem_budget_t *mem_budget(void)
{
    return g_set ? &g_b : &k_most;
}
