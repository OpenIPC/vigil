/* SPDX-License-Identifier: GPL-3.0-or-later */
/* blkq.h — byte queues that share one budget of memory.
 *
 * A queue for each of many clients, sized for the largest picture, is
 * nearly always empty: a client that keeps up has a few KiB waiting. These
 * take blocks of BLKQ_BLOCK bytes as data comes and give each back once it
 * is read, so what the queues hold together is bounded, not how many there
 * are. While memory is short (over half the budget taken) a queue that
 * already holds data may grow to its share of it only: one client that has
 * stalled does not take the others' room.
 *
 * What is put is taken whole or not at all. The pool has a lock of its
 * own; a queue is its owner's to lock.
 */
#ifndef BLKQ_H
#define BLKQ_H

#include <pthread.h>
#include <stddef.h>

#define BLKQ_BLOCK (16u << 10)

typedef struct blkq_blk blkq_blk_t;

typedef struct {
    pthread_mutex_t mu;
    size_t          used;               /* bytes of blocks out, under mu */
    int             queues;             /* open, under mu */
} blkq_pool_t;
#define BLKQ_POOL_INIT { PTHREAD_MUTEX_INITIALIZER, 0, 0 }

typedef struct {
    blkq_pool_t *pool;                  /* NULL: closed */
    size_t       budget, cap;
    blkq_blk_t  *head, *tail;
    size_t       rd, wr;                /* the next byte read in head, written in tail */
    size_t       bytes;                 /* waiting */
    size_t       blocks;
} blkq_t;

typedef struct {
    const void *data;
    size_t      len;
} blkq_part_t;

/* `budget`: what all the pool's queues may take together; `cap`: this
 * one's bytes at most. */
void blkq_open(blkq_t *q, blkq_pool_t *pool, size_t budget, size_t cap);
void blkq_close(blkq_t *q);
/* The parts, one after the other: 0, or -1 (closed, no room) with nothing put. */
int  blkq_put(blkq_t *q, const blkq_part_t *part, int n);
/* The oldest `len` bytes, off the queue; there must be as many (q->bytes). */
void blkq_get(blkq_t *q, void *out, size_t len);
size_t blkq_used(blkq_pool_t *pool);

#endif /* BLKQ_H */
