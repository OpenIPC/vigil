/* SPDX-License-Identifier: GPL-3.0-or-later */
/* health.h — the threads vigild cannot do without, each saying it is alive.
 *
 * A thread whose loop must keep turning (the screen's, each camera
 * session's, each recording target's writer) takes a slot with a limit
 * and beats at every turn. health_check finds the slots that have not
 * beaten within their limit: the hardware watchdog (src/sys/wdog.c) is
 * fed only while there are none, so a thread stuck in the kernel (a
 * decoder that never returns, a disk that never answers) or in a
 * deadlock resets the board, as a hung kernel does.
 *
 * A limit is far above the longest legitimate pause of its loop: a
 * session's connection attempt, a writer's fsync on a slow disk.
 * VIGIL_HEALTH_LIMIT_S in the environment caps every limit (the tests).
 *
 * Lock-free beats (an atomic store of a monotonic time); taking and
 * leaving a slot lock. Any thread.
 */
#ifndef HEALTH_H
#define HEALTH_H

#include <stddef.h>

#define HEALTH_SLOTS 96
#define HEALTH_NAME  24

/* The limits, each far above its loop's longest legitimate pause. */
#define HEALTH_MAIN_MS    60000     /* the screen's loop: a page may run a slow command */
#define HEALTH_SESSION_MS 120000    /* a camera session: a connection attempt, a decoder call */
#define HEALTH_WRITER_MS  180000    /* a recording writer: a mount, an fsync on a slow disk */
#define HEALTH_START_MS   180000    /* start-up until the main loop turns: the platform's init */

/* A slot for `name` ("ui", "CAM3 main", "rec main"), stalled when it has
 * not beaten for `limit_ms`; beaten now. Its id, or -1 (all taken). */
int  health_add(const char *name, unsigned limit_ms);
void health_beat(int id);           /* id < 0: nothing */
void health_del(int id);            /* id < 0: nothing */

/* The slots that have stalled: their number, and the first one's name and
 * how long it has been silent (ms). */
int  health_check(char *who, size_t cap, unsigned long *silent_ms);

/* The slots taken (the tests). */
int  health_count(void);

/* Milliseconds of CLOCK_MONOTONIC. */
unsigned long long health_now_ms(void);

#endif /* HEALTH_H */
