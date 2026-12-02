/* SPDX-License-Identifier: GPL-3.0-or-later */
/* wdog.h — the board's hardware watchdog, fed while vigild is healthy.
 *
 * With watchdog.enabled vigild opens /dev/watchdog (under the sys root),
 * sets watchdog.timeout and feeds it from a thread of its own, once a
 * second, but only while no thread of health.h has stalled: the screen's
 * loop, the camera sessions (which also feed the decoders), the
 * recording writers. A thread that stops turning, a deadlock, or a
 * kernel that no longer schedules vigild all end the same way: the
 * watchdog is no longer fed and resets the board `timeout` seconds later.
 *
 * Disarming (the "magic close": 'V', then close) when the driver allows
 * it:
 *   - a stop vigild did not ask for (SIGTERM: S95vigil stop, sysupgrade,
 *     the shell), as soon as its loops end: what follows (a flash) must
 *     not be reset under it, and S95vigil kills a stop that takes long;
 *   - a shutdown or factory reset asked for (a board that halts instead
 *     of powering off would be reset; firstboot flashes);
 *   - watchdog.enabled turned off.
 * A reboot vigild asks for (the UI, the API, the schedule) keeps it fed
 * through the stop for up to WDOG_STOP_GRACE s, then leaves it counting:
 * if the reboot hangs, the watchdog finishes it. A crash (SIGSEGV, SIGKILL) leaves it armed where
 * the driver has the magic close (the HiSilicon ones; SigmaStar's stops on
 * any close), and WDOG_MARK left behind tells S95vigil to feed it while it
 * waits to start vigild again, and to disarm it when it gives up or is
 * stopped.
 *
 * Only on a system vigild manages (sys_managed()). Thread-safe.
 */
#ifndef WDOG_H
#define WDOG_H

#include <stddef.h>
#include <time.h>

#define WDOG_DEVICE       "/dev/watchdog"
#define WDOG_MARK         "/var/run/vigild.watchdog"   /* while armed: its timeout (S95vigil reads it) */
#define WDOG_STOP_GRACE   60        /* s a clean stop is fed for */

typedef struct {
    int    enabled;                 /* watchdog.enabled */
    int    armed;                   /* the device is open and counting */
    int    fed;                     /* the last turn fed it */
    int    timeout;                 /* s, as the driver took it (0: not known) */
    int    magic_close;             /* the driver can be disarmed */
    int    stopping;                /* vigild is stopping: fed without the health check */
    char   identity[32];            /* the driver's (WDIOC_GETSUPPORT), "" */
    char   state[192];              /* in words: "fed every second", "not fed: ...", "no /dev/watchdog" */
    time_t since;                   /* when `state` began (wall clock) */
    unsigned long long feeds;       /* since it was opened */
} wdog_status_t;

/* The settings in force: open (and arm) or disarm, and the timeout.
 * The first call starts the feeding thread. */
void wdog_apply(int enabled, int timeout_s);
/* vigild's loops have ended: feed for WDOG_STOP_GRACE s more without
 * looking at the threads. */
void wdog_stopping(void);
/* Disarm now (magic close) and do not arm again in this run: `why` is
 * logged. */
void wdog_disarm(const char *why);
/* The end of vigild: the thread stopped; `disarm` 0 leaves the device
 * counting (a reboot under way), 1 disarms it. */
void wdog_stop(int disarm);
void wdog_status(wdog_status_t *out);

#endif /* WDOG_H */
