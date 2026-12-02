/* SPDX-License-Identifier: GPL-3.0-or-later */
/* health.c — the threads' heartbeats (health.h). */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "health.h"

typedef struct {
    int                used;        /* g_lock */
    char               name[HEALTH_NAME];
    unsigned           limit_ms;
    _Atomic unsigned long long last;
} slot_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static slot_t          g_slot[HEALTH_SLOTS];

unsigned long long health_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000ull + (unsigned long long)ts.tv_nsec / 1000000ull;
}

static unsigned cap_ms(unsigned limit_ms)
{
    static long cap = -2;
    if (cap == -2) {
        const char *e = getenv("VIGIL_HEALTH_LIMIT_S");
        cap = e && atol(e) > 0 ? atol(e) * 1000 : -1;
    }
    return cap > 0 && (unsigned long)cap < limit_ms ? (unsigned)cap : limit_ms;
}

int health_add(const char *name, unsigned limit_ms)
{
    int id = -1;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < HEALTH_SLOTS && id < 0; ++i)
        if (!g_slot[i].used) {
            slot_t *s = &g_slot[i];
            snprintf(s->name, sizeof s->name, "%s", name);
            s->limit_ms = cap_ms(limit_ms);
            atomic_store(&s->last, health_now_ms());
            s->used = 1;
            id = i;
        }
    pthread_mutex_unlock(&g_lock);
    return id;
}

void health_beat(int id)
{
    if (id >= 0 && id < HEALTH_SLOTS) atomic_store_explicit(&g_slot[id].last, health_now_ms(), memory_order_relaxed);
}

void health_del(int id)
{
    if (id < 0 || id >= HEALTH_SLOTS) return;
    pthread_mutex_lock(&g_lock);
    g_slot[id].used = 0;
    pthread_mutex_unlock(&g_lock);
}

int health_check(char *who, size_t cap, unsigned long *silent_ms)
{
    int n = 0;
    unsigned long long now = health_now_ms();
    if (who && cap) who[0] = 0;
    if (silent_ms) *silent_ms = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < HEALTH_SLOTS; ++i) {
        const slot_t *s = &g_slot[i];
        if (!s->used) continue;
        unsigned long long last = atomic_load_explicit(&s->last, memory_order_relaxed);
        unsigned long long age = now > last ? now - last : 0;
        if (age <= s->limit_ms) continue;
        if (!n++) {
            if (who && cap) snprintf(who, cap, "%s", s->name);
            if (silent_ms) *silent_ms = (unsigned long)age;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return n;
}

int health_count(void)
{
    int n = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < HEALTH_SLOTS; ++i) n += g_slot[i].used;
    pthread_mutex_unlock(&g_lock);
    return n;
}
