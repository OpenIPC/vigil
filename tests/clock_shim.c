/* SPDX-License-Identifier: GPL-3.0-or-later */
/* clock_shim.c — preloaded into vigild by tests/clock_test.py: the wall
 * clock moved by the seconds in the file $CLOCK_SHIM (an int64, mapped, so
 * the test changes it while vigild runs), the steady one as it is. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static const volatile int64_t *g_off;

__attribute__((constructor)) static void map(void)
{
    const char *f = getenv("CLOCK_SHIM");
    int fd = f ? open(f, O_RDONLY | O_CLOEXEC) : -1;
    if (fd < 0) return;
    void *p = mmap(NULL, sizeof *g_off, PROT_READ, MAP_SHARED, fd, 0);
    if (p != MAP_FAILED) g_off = p;
    close(fd);
}

int clock_gettime(clockid_t id, struct timespec *t)
{
    int rc = (int)syscall(SYS_clock_gettime, id, t);
    if (rc == 0 && g_off && (id == CLOCK_REALTIME || id == CLOCK_REALTIME_COARSE)) t->tv_sec += (time_t)*g_off;
    return rc;
}

time_t time(time_t *out)
{
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    if (out) *out = t.tv_sec;
    return t.tv_sec;
}

int gettimeofday(struct timeval *restrict tv, void *restrict tz)
{
    (void)tz;
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    tv->tv_sec = t.tv_sec;
    tv->tv_usec = t.tv_nsec / 1000;
    return 0;
}
