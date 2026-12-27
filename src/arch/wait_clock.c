/* SPDX-License-Identifier: GPL-3.0-or-later */
/* wait_clock.c — vg_wait.h where the C library waits by a clock asked for
 * (glibc from 2.30 on). Its pthread_cond_timedwait gives the kernel the
 * wall clock's time to end at, which moves when that clock is set. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "vg_wait.h"

int vg_cond_wait_until(pthread_cond_t *c, pthread_mutex_t *m, unsigned long long until_ms)
{
    struct timespec t = { (time_t)(until_ms / 1000ull), (long)(until_ms % 1000ull) * 1000000L };
    return pthread_cond_clockwait(c, m, CLOCK_MONOTONIC, &t);
}
