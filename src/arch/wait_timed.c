/* SPDX-License-Identifier: GPL-3.0-or-later */
/* wait_timed.c — vg_wait.h where there is only pthread_cond_timedwait
 * (musl, MinGW's winpthreads). musl works out how long is left as the wait
 * begins and sleeps for that, so a clock set meanwhile does not change it. */
#include <errno.h>

#include "vg_wait.h"

int vg_cond_wait_until(pthread_cond_t *c, pthread_mutex_t *m, unsigned long long until_ms)
{
    unsigned long long now = vg_mono_ms();
    if (now >= until_ms) return ETIMEDOUT;
    unsigned long long left = until_ms - now;
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    t.tv_sec += (time_t)(left / 1000ull);
    t.tv_nsec += (long)(left % 1000ull) * 1000000L;
    if (t.tv_nsec >= 1000000000L) {
        ++t.tv_sec;
        t.tv_nsec -= 1000000000L;
    }
    return pthread_cond_timedwait(c, m, &t);
}
