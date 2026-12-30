/* SPDX-License-Identifier: GPL-3.0-or-later */
/* view_mem.c — see view_mem.h. */
#include <pthread.h>

#include "mem_budget.h"
#include "view_mem.h"

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static size_t          g_used;          /* under g_mu, as every block's `views` */
static int             g_queues;

void view_mem_open(void)
{
    pthread_mutex_lock(&g_mu);
    ++g_queues;
    pthread_mutex_unlock(&g_mu);
}

void view_mem_close(void)
{
    pthread_mutex_lock(&g_mu);
    if (g_queues > 0) --g_queues;
    pthread_mutex_unlock(&g_mu);
}

static size_t share(void) { return mem_budget()->views / (size_t)(g_queues > 0 ? g_queues : 1); }

/* Under g_mu. */
static void hold(const au_blk_t *cb)
{
    au_blk_t *b = (au_blk_t *)au_blk_ref(cb);
    if (!b->views++) g_used += b->size;
}

int view_mem_take(const au_blk_t *b, size_t held, size_t cap)
{
    if (held + b->size > cap) return -1;
    size_t budget = mem_budget()->views;
    pthread_mutex_lock(&g_mu);
    size_t more = b->views ? 0 : b->size;       /* another viewer's already: no new memory */
    int ok = g_used + more <= budget || !more;
    if (ok && held && g_used + more > budget / 2) ok = held + b->size <= share();
    if (ok) hold(b);
    pthread_mutex_unlock(&g_mu);
    return ok ? 0 : -1;
}

void view_mem_hold(const au_blk_t *b)
{
    pthread_mutex_lock(&g_mu);
    hold(b);
    pthread_mutex_unlock(&g_mu);
}

void view_mem_give(const au_blk_t *b)
{
    if (!b) return;
    pthread_mutex_lock(&g_mu);
    if (!--((au_blk_t *)b)->views) g_used -= b->size;
    pthread_mutex_unlock(&g_mu);
    au_blk_unref(b);
}

int view_mem_short(void)
{
    pthread_mutex_lock(&g_mu);
    int s = g_used > mem_budget()->views / 2;
    pthread_mutex_unlock(&g_mu);
    return s;
}

size_t view_mem_share(void)
{
    pthread_mutex_lock(&g_mu);
    size_t s = share();
    pthread_mutex_unlock(&g_mu);
    return s;
}

size_t view_mem_used(void)
{
    pthread_mutex_lock(&g_mu);
    size_t u = g_used;
    pthread_mutex_unlock(&g_mu);
    return u;
}
