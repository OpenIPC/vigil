/* SPDX-License-Identifier: GPL-3.0-or-later */
/* log.c — vg_log's lines (log.h). */
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "log.h"

static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static int g_time, g_debug;
static struct timespec g_t0;

static void init(void)
{
    clock_gettime(CLOCK_MONOTONIC, &g_t0);
    g_time = getenv("VIGIL_LOG_TIME") != NULL;
    g_debug = getenv("VIGIL_DEBUG") != NULL;
}

int vg_debug(void)
{
    pthread_once(&g_once, init);
    return g_debug;
}

void vg_log_line(const char *fmt, ...)
{
    pthread_once(&g_once, init);
    char line[1024];
    int n = 0;
    if (g_time) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        double s = (double)(now.tv_sec - g_t0.tv_sec) + (double)(now.tv_nsec - g_t0.tv_nsec) / 1e9;
        n = snprintf(line, sizeof line, "vigil: %.3f ", s);
    } else {
        n = snprintf(line, sizeof line, "vigil: ");
    }
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(line + n, sizeof line - (size_t)n, fmt, ap);
    va_end(ap);
    if (m >= 0 && (size_t)(n + m) < sizeof line) {
        fprintf(stderr, "%s\n", line);
        return;
    }
    /* longer than the buffer: the whole of it, still in one write */
    char *big = m > 0 ? malloc((size_t)n + (size_t)m + 1) : NULL;
    if (!big) {
        fprintf(stderr, "%s\n", line);
        return;
    }
    snprintf(big, (size_t)n + 1, "%s", line);
    va_start(ap, fmt);
    vsnprintf(big + n, (size_t)m + 1, fmt, ap);
    va_end(ap);
    fprintf(stderr, "%s\n", big);
    free(big);
}
