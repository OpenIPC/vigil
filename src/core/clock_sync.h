/* SPDX-License-Identifier: GPL-3.0-or-later */
/* clock_sync.h — when a camera's clock is due to be set to the recorder's
 * (cameras[].time_sync), the same for every protocol: at a connection
 * (clock_sync_connected), then twice a day, and as soon as the recorder's
 * own clock was set (NTP's first answer after a start, by hand). Not while
 * the recorder does not know the time itself. */
#ifndef CLOCK_SYNC_H
#define CLOCK_SYNC_H

#include <time.h>

#define CLOCK_SYNC_EVERY_S  (12 * 3600)
#define CLOCK_SYNC_AGAIN_S  60          /* a camera that keeps reconnecting: at most this often */
#define CLOCK_SYNC_VALID    1704067200  /* 2024-01-01: before it the clock was never set */

typedef struct {
    int       set;                      /* tried since the last connection that asks again */
    long long mono;                     /* when, by the clock nobody sets */
    long long off;                      /* the recorder's clock - that one, then */
} clock_sync_t;

static inline long long clock_sync_mono(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec;
}

/* Is it time? `on` the switch (cameras[].time_sync): off forgets, so
 * switched on again it is set at once. */
static inline int clock_sync_due(clock_sync_t *c, int on)
{
    if (!on) {
        c->set = 0;
        return 0;
    }
    long long now = (long long)time(NULL), mono = clock_sync_mono();
    if (now < CLOCK_SYNC_VALID) return 0;
    long long moved = now - mono - c->off;
    return !c->set || mono - c->mono >= CLOCK_SYNC_EVERY_S || moved > 2 || moved < -2;
}

/* Tried just now, whatever came of it. */
static inline void clock_sync_tried(clock_sync_t *c)
{
    c->set = 1;
    c->mono = clock_sync_mono();
    c->off = (long long)time(NULL) - c->mono;
}

/* A new connection: the camera may have restarted, without its clock. */
static inline void clock_sync_connected(clock_sync_t *c)
{
    if (c->set && clock_sync_mono() - c->mono >= CLOCK_SYNC_AGAIN_S) c->set = 0;
}

#endif
