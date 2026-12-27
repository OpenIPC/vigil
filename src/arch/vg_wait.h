/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vg_wait.h — how long something takes, and waits for so long: by the
 * steady clock, never the wall one. The wall clock is set while vigild
 * runs (NTP's first answer, a clock chip's driver, by hand): what is
 * measured with it then lasts too long or is over at once. Cameras were
 * dropped as "no video" that way, and with glibc a wait runs until the
 * wall clock reads its end: set back by a minute, for a minute more, the
 * watchdog's feeding with it.
 *
 * Dates (schedules, recordings, logs) are the wall clock's, time(). */
#ifndef VG_WAIT_H
#define VG_WAIT_H

#include <pthread.h>
#include <time.h>

static inline unsigned long long vg_mono_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (unsigned long long)t.tv_sec * 1000ull + (unsigned long long)t.tv_nsec / 1000000ull;
}

/* Whole seconds, for timers kept as a time_t: only differences mean
 * anything. From a day on: those use 0 for "never yet", which has to be
 * long ago also in a board's first seconds. */
static inline time_t vg_mono_s(void) { return (time_t)(vg_mono_ms() / 1000ull) + 86400; }

/* pthread_cond_timedwait() until vg_mono_ms() reads `until_ms`: 0 woken,
 * ETIMEDOUT. For conditions made with no attributes
 * (PTHREAD_COND_INITIALIZER), not ones set to the monotonic clock. One
 * implementation per C library (src/arch/wait_*.c), CMake's choice. */
int vg_cond_wait_until(pthread_cond_t *c, pthread_mutex_t *m, unsigned long long until_ms);

/* The same for at most `ms`. */
static inline int vg_cond_wait_ms(pthread_cond_t *c, pthread_mutex_t *m, unsigned ms)
{
    return vg_cond_wait_until(c, m, vg_mono_ms() + ms);
}

#endif /* VG_WAIT_H */
