/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mem_budget.h — how much RAM vigild's buffers may take, from the RAM the
 * board's Linux has.
 *
 * The buffers that grow with the cameras (the GOP caches, the pre-record,
 * the recording queues, what waits for the network's viewers) each have a
 * budget. It
 * is a share of the board's RAM (MemTotal), with the values vigil had
 * before as the most and a floor that still lets one large stream through:
 *
 *   GOP caches, all together        1/16   at least 4 MiB, at most 24 MiB
 *   pre-record buffers, together    1/16   4 .. 16 MiB
 *     raised for a GOP a camera     1/8    4 .. 24 MiB
 *   a recording target's queue      1/8    4 .. 24 MiB
 *     before its rate is known      1/8    4 .. 64 MiB
 *   network viewers, all together   1/16   4 .. 24 MiB
 *   NETIP server: AI pictures       1/16   4 .. 24 MiB
 *
 * So a 128 MB board (about 121 MiB for Linux) gets 7.5, 7.5, 15, 15, 7.5
 * and 7.5 MiB, about 45 MiB at the most where it had 94 to 134 (the
 * pre-record up to 15 MiB while its waiting cameras' GOPs need it); a board
 * with 512 MiB or more for Linux gets the old values (with 384, all but
 * the queue before its rate is known: 48 of 64 MiB). The platform says
 * nothing here: main reads MemTotal (src/sys) and sets it once at start,
 * before any of these buffers is used. Unset (the tests), the old values.
 */
#ifndef MEM_BUDGET_H
#define MEM_BUDGET_H

#include <stddef.h>

typedef struct {
    size_t gop;                         /* gop_cache.h: all caches together */
    size_t pre;                         /* rec_pre.h: all pre-buffers together */
    size_t pre_gops;                    /* ... raised to the cameras' current GOPs, at most */
    size_t queue;                       /* rec_store.h: a target's queue, at most */
    size_t queue_start;                 /* ... before its rate is known */
    size_t views;                       /* view_mem.h: what every viewer's queue holds, counted once */
    size_t netip_ai;                    /* netip_srv.c: AI records waiting, all connections */
} mem_budget_t;

/* The budgets for `mem` bytes of RAM (MemTotal); 0: not known, the most. */
void mem_budget_for(unsigned long long mem, mem_budget_t *b);

/* Set at start, before the cameras and servers start; read anywhere. */
void               mem_budget_set(unsigned long long mem);
const mem_budget_t *mem_budget(void);

#endif /* MEM_BUDGET_H */
