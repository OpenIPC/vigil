/* SPDX-License-Identifier: GPL-3.0-or-later */
/* log.h — one-line diagnostics to stderr, prefixed "vigil: ". */
#ifndef LOG_H
#define LOG_H

#include <stdio.h>             /* the files that log have long had it from here */

/* A line to stderr, written with one call: lines from different threads
 * never run into each other. With VIGIL_LOG_TIME set (the tests on CI),
 * each says when, in seconds since vigild started: "vigil: 12.345 ...". */
void vg_log_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define vg_log(...) vg_log_line(__VA_ARGS__)

/* VIGIL_DEBUG set: the diagnostics that say how things go, not only what
 * went wrong (the recording store's steps, a replay's probe). */
int vg_debug(void);

#endif /* LOG_H */
