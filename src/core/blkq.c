/* SPDX-License-Identifier: GPL-3.0-or-later */
/* blkq.c — byte queues that share one budget of memory (blkq.h). */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "blkq.h"

struct blkq_blk {
    blkq_blk_t *next;
    uint8_t     b[BLKQ_BLOCK - sizeof(blkq_blk_t *)];
};
#define ROOM sizeof(((blkq_blk_t *)0)->b)

void blkq_open(blkq_t *q, blkq_pool_t *pool, size_t budget, size_t cap)
{
    memset(q, 0, sizeof *q);
    q->pool = pool;
    q->budget = budget;
    q->cap = cap;
    pthread_mutex_lock(&pool->mu);
    ++pool->queues;
    pthread_mutex_unlock(&pool->mu);
}

static void give_back(blkq_t *q, size_t blocks)
{
    pthread_mutex_lock(&q->pool->mu);
    q->pool->used -= blocks * BLKQ_BLOCK;
    pthread_mutex_unlock(&q->pool->mu);
}

void blkq_close(blkq_t *q)
{
    if (!q->pool) return;
    give_back(q, q->blocks);
    pthread_mutex_lock(&q->pool->mu);
    --q->pool->queues;
    pthread_mutex_unlock(&q->pool->mu);
    for (blkq_blk_t *b = q->head, *n; b; b = n) {
        n = b->next;
        free(b);
    }
    memset(q, 0, sizeof *q);
}

/* `blocks` more out of the budget: 0, or -1. */
static int take(blkq_t *q, size_t blocks)
{
    size_t more = blocks * BLKQ_BLOCK, held = q->blocks * BLKQ_BLOCK;
    pthread_mutex_lock(&q->pool->mu);
    int ok = q->pool->used + more <= q->budget;
    if (ok && held && q->pool->used + more > q->budget / 2)
        ok = held + more <= q->budget / (size_t)(q->pool->queues > 0 ? q->pool->queues : 1);
    if (ok) q->pool->used += more;
    pthread_mutex_unlock(&q->pool->mu);
    return ok ? 0 : -1;
}

int blkq_put(blkq_t *q, const blkq_part_t *part, int n)
{
    if (!q->pool) return -1;
    size_t len = 0;
    for (int i = 0; i < n; ++i) len += part[i].len;
    if (!len) return 0;
    if (len > q->cap || q->bytes > q->cap - len) return -1;
    size_t left = q->tail ? ROOM - q->wr : 0;
    size_t more = len > left ? (len - left + ROOM - 1) / ROOM : 0;
    if (more && take(q, more) < 0) return -1;
    /* the blocks first: without one, nothing is put */
    blkq_blk_t *first = NULL, **at = &first;
    for (size_t i = 0; i < more; ++i) {
        blkq_blk_t *b = malloc(sizeof *b);
        if (!b) {
            for (blkq_blk_t *x = first, *nx; x; x = nx) {
                nx = x->next;
                free(x);
            }
            give_back(q, more);
            return -1;
        }
        b->next = NULL;
        *at = b;
        at = &b->next;
    }
    if (first) {
        if (q->tail) q->tail->next = first;
        else {
            q->head = q->tail = first;
            q->rd = q->wr = 0;
        }
    }
    for (int i = 0; i < n; ++i) {
        const uint8_t *p = part[i].data;
        for (size_t l = part[i].len; l;) {
            if (q->wr == ROOM) {
                q->tail = q->tail->next;
                q->wr = 0;
            }
            size_t c = ROOM - q->wr < l ? ROOM - q->wr : l;
            memcpy(q->tail->b + q->wr, p, c);
            q->wr += c;
            p += c;
            l -= c;
        }
    }
    q->blocks += more;
    q->bytes += len;
    return 0;
}

void blkq_get(blkq_t *q, void *out, size_t len)
{
    uint8_t *o = out;
    size_t freed = 0;
    if (len > q->bytes) len = q->bytes;
    q->bytes -= len;
    while (len) {
        size_t c = ROOM - q->rd < len ? ROOM - q->rd : len;
        memcpy(o, q->head->b + q->rd, c);
        o += c;
        len -= c;
        q->rd += c;
        if (q->rd == ROOM || (!q->bytes && !len)) {     /* read to its end, or to the queue's */
            blkq_blk_t *b = q->head;
            q->head = b->next;
            q->rd = 0;
            free(b);
            ++freed;
        }
    }
    if (!q->head) {
        q->tail = NULL;
        q->wr = 0;
    }
    if (freed) {
        q->blocks -= freed;
        give_back(q, freed);
    }
}

size_t blkq_used(blkq_pool_t *pool)
{
    pthread_mutex_lock(&pool->mu);
    size_t n = pool->used;
    pthread_mutex_unlock(&pool->mu);
    return n;
}
