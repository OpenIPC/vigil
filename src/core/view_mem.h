/* SPDX-License-Identifier: GPL-3.0-or-later */
/* view_mem.h — the memory the network's viewers hold, counted once.
 *
 * What waits for a viewer (a NETIP client, a browser, an RTSP client) is
 * references to the camera's own access units (au_blk.h), not copies, so
 * two viewers of the same cameras hold the same memory. This keeps the
 * count: a block is counted while any viewer holds it, once however many
 * do, against one budget for all of them (mem_budget.h, `views`). There
 * is no limit on viewers or streams because of it: each may hold what the
 * budget allows, and one that falls behind loses pictures up to the next
 * keyframe.
 *
 * While over half the budget is taken, a queue that already holds
 * something may grow to its part of it only (the budget by the queues
 * open), so that one stalled viewer does not take the others' room. An
 * empty queue takes a picture while there is any room.
 *
 * Any thread.
 */
#ifndef VIEW_MEM_H
#define VIEW_MEM_H

#include <stddef.h>

#include "au_blk.h"

/* A viewer's queue opened or closed (they share the budget by number). */
void view_mem_open(void);
void view_mem_close(void);

/* A reference to `b` for a queue that holds `held` bytes of blocks and may
 * hold `cap`: 0 taken (view_mem_give lets it go), -1 no room. */
int  view_mem_take(const au_blk_t *b, size_t held, size_t cap);
/* The same without asking: RTSP's streams, which give back their oldest
 * instead (view_mem_short). */
void view_mem_hold(const au_blk_t *b);
void view_mem_give(const au_blk_t *b);

/* Over half the budget is taken: what is kept only for viewers to come
 * is to be let go. */
int    view_mem_short(void);
/* One queue's part of the budget now. */
size_t view_mem_share(void);
size_t view_mem_used(void);

#endif /* VIEW_MEM_H */
