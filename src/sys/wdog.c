/* SPDX-License-Identifier: GPL-3.0-or-later */
/* wdog.c — the hardware watchdog (wdog.h). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <linux/watchdog.h>
#include <sys/ioctl.h>

#include "events.h"
#include "health.h"
#include "log.h"
#include "logs.h"
#include "sys.h"
#include "wdog.h"
#include "vg_thread.h"

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_wake = PTHREAD_COND_INITIALIZER;
static pthread_t       g_thread;
static int             g_up, g_quit;
static int             g_fd = -1;
static int             g_want_on, g_want_timeout;
static int             g_asked;                     /* the timeout last asked of the driver */
static int             g_disarmed;                  /* wdog_disarm: not again in this run */
static int             g_stop_until;                /* stopping: fed until this monotonic second, 0 not */
static wdog_status_t   g_st;
static int             g_open_errno;                /* the last failed open's, not to log it every turn */

static long mono_s(void) { return (long)(health_now_ms() / 1000ull); }

static void state(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void state(const char *fmt, ...)
{
    char s[sizeof g_st.state];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s, sizeof s, fmt, ap);
    va_end(ap);
    if (strcmp(s, g_st.state)) {
        snprintf(g_st.state, sizeof g_st.state, "%s", s);
        g_st.since = time(NULL);
    }
}

/* WDOG_MARK says vigild armed the watchdog: S95vigil, finding it after a
 * crash or a kill, feeds the dog while it waits to start vigild again,
 * and disarms it when it gives up or stops (wdog.h). */
static void mark(int armed)
{
    char path[256], line[16], err[128];
    if (!armed) {
        unlink(sys_path(path, sizeof path, WDOG_MARK));
        return;
    }
    snprintf(line, sizeof line, "%d\n", g_st.timeout);
    if (sys_write(WDOG_MARK, line, strlen(line), 0644, err, sizeof err) < 0) vg_log("watchdog: %s", err);
}

/* g_lock held. */
static void dev_close(int disarm)
{
    if (g_fd < 0) return;
    if (disarm) {
        /* The magic close: 'V' tells the driver the close is meant. One
         * built with nowayout keeps counting anyway. */
        if (write(g_fd, "V", 1) != 1) vg_log("watchdog: the magic close failed: %s", strerror(errno));
    }
    close(g_fd);
    g_fd = -1;
    if (disarm) mark(0);
    g_st.armed = disarm ? 0 : g_st.armed;
    g_st.fed = 0;
}

/* g_lock held. 0 armed, -1 not. */
static int dev_open(void)
{
    char path[256];
    sys_path(path, sizeof path, WDOG_DEVICE);
    /* Not inherited by what vigild runs (sysupgrade, curl): their copy
     * would keep the device open after vigild's own close. Not blocking:
     * the tests' device is a FIFO. */
    int fd = open(path, O_WRONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        int e = errno;
        if (e != g_open_errno)
            vg_log("watchdog: cannot open %s: %s", path, strerror(e));
        g_open_errno = e;
        state(e == ENOENT ? "no %s on this system (its driver is not loaded)" : "cannot open %s: %s", WDOG_DEVICE,
              strerror(e));
        return -1;
    }
    g_open_errno = 0;
    g_fd = fd;
    g_st.armed = 1;
    g_st.feeds = 0;
    struct watchdog_info info;
    memset(&info, 0, sizeof info);
    if (ioctl(fd, WDIOC_GETSUPPORT, &info) == 0) {
        snprintf(g_st.identity, sizeof g_st.identity, "%.*s", (int)sizeof info.identity, (const char *)info.identity);
        g_st.magic_close = !!(info.options & WDIOF_MAGICCLOSE);
    } else {
        /* Not a watchdog driver's (the tests' FIFO): taken as one that can be disarmed. */
        g_st.identity[0] = 0;
        g_st.magic_close = 1;
    }
    int t = g_asked = g_want_timeout;
    if (ioctl(fd, WDIOC_SETTIMEOUT, &t) == 0 || ioctl(fd, WDIOC_GETTIMEOUT, &t) == 0) g_st.timeout = t;
    else g_st.timeout = errno == ENOTTY ? g_want_timeout : 0;
    if (g_st.timeout && g_st.timeout != g_want_timeout)
        vg_log("watchdog: asked for %d s, the driver took %d s", g_want_timeout, g_st.timeout);
    mark(1);
    vg_log("watchdog: %s armed (%s), %d s, %s", WDOG_DEVICE, g_st.identity[0] ? g_st.identity : "?", g_st.timeout,
           g_st.magic_close ? "can be disarmed" : "cannot be disarmed (nowayout)");
    return 0;
}

static void feed(void)
{
    if (g_fd < 0) return;
    if (write(g_fd, ".", 1) == 1 || errno == EAGAIN) {
        g_st.fed = 1;
        ++g_st.feeds;
    } else {
        g_st.fed = 0;
    }
}

static void *wdog_main(void *arg)
{
    vg_thread_name("wdog");
    (void)arg;
    int stalled = 0;
    pthread_mutex_lock(&g_lock);
    while (!g_quit) {
        int on = g_want_on && !g_disarmed;
        if (on && g_fd < 0) dev_open();
        else if (!on && g_fd >= 0) {
            dev_close(1);
            vg_log("watchdog: disarmed (watchdog.enabled off)");
            oplog_push("", "system", "watchdog", "disarmed");
        }
        if (!on) state(g_disarmed ? "disarmed" : "off");
        else if (g_fd >= 0 && g_want_timeout != g_asked) {
            /* Asked once per change: a driver may round it. */
            int t = g_asked = g_want_timeout;
            if (ioctl(g_fd, WDIOC_SETTIMEOUT, &t) == 0) {
                vg_log("watchdog: timeout %d s (asked for %d)", t, g_asked);
                g_st.timeout = t;
                mark(1);
            } else if (errno == ENOTTY) {
                g_st.timeout = g_asked;
                mark(1);
            } else {
                vg_log("watchdog: the driver refuses a timeout of %d s: %s", g_asked, strerror(errno));
            }
        }
        if (g_fd >= 0) {
            if (g_stop_until) {
                if (mono_s() < g_stop_until) {
                    feed();
                    state("vigild is stopping: fed for up to %d s", WDOG_STOP_GRACE);
                } else {
                    g_st.fed = 0;
                    state("vigild's stop takes too long: not fed");
                }
            } else {
                char who[HEALTH_NAME];
                unsigned long ms;
                int n = health_check(who, sizeof who, &ms);
                if (!n) {
                    feed();
                    if (stalled) {
                        vg_log("watchdog: every thread turns again; fed again");
                        events_push(0, "watchdog: fed again");
                    }
                    state("fed every second");
                } else {
                    g_st.fed = 0;
                    if (!stalled) {
                        /* Said now: in `timeout` seconds the board resets. */
                        vg_log("watchdog: %s has not turned for %lu s%s: no longer fed, the board resets in %d s "
                               "unless it recovers",
                               who, ms / 1000, n > 1 ? " (and others)" : "", g_st.timeout);
                        events_push(0, "watchdog: %s stalled", who);
                        oplog_pushf("", "system", "watchdog", "%s stalled: not fed", who);
                    }
                    state("not fed: %s has not turned for %lu s", who, ms / 1000);
                }
                stalled = n > 0;
            }
        }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 1;
        pthread_cond_timedwait(&g_wake, &g_lock, &ts);
    }
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

/* An earlier vigild that crashed with the watchdog armed left the mark
 * (S95vigil fed it meanwhile): with watchdog.enabled now off, nobody
 * would feed it, so it is disarmed here. g_lock held. */
static void disarm_left(void)
{
    char path[256];
    if (!sys_exists(WDOG_MARK)) return;
    int fd = open(sys_path(path, sizeof path, WDOG_DEVICE), O_WRONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd >= 0) {
        if (write(fd, "V", 1) != 1) vg_log("watchdog: the magic close failed: %s", strerror(errno));
        close(fd);
        vg_log("watchdog: disarmed what the last vigild left armed (watchdog.enabled is off)");
    }
    mark(0);
}

void wdog_apply(int enabled, int timeout_s)
{
    static int first = 1;
    pthread_mutex_lock(&g_lock);
    if (first && !(enabled && sys_managed()) && sys_managed()) disarm_left();
    first = 0;
    g_want_on = enabled && sys_managed();
    g_want_timeout = timeout_s > 0 ? timeout_s : 60;
    g_st.enabled = enabled;
    if (!g_up && g_want_on) {
        g_quit = 0;
        if (pthread_create(&g_thread, NULL, wdog_main, NULL) == 0) g_up = 1;
        else vg_log("watchdog: cannot start its thread: not armed");
    }
    pthread_cond_broadcast(&g_wake);
    pthread_mutex_unlock(&g_lock);
}

void wdog_stopping(void)
{
    pthread_mutex_lock(&g_lock);
    if (!g_stop_until) g_stop_until = (int)(mono_s() + WDOG_STOP_GRACE);
    pthread_mutex_unlock(&g_lock);
}

void wdog_disarm(const char *why)
{
    pthread_mutex_lock(&g_lock);
    g_disarmed = 1;
    if (g_fd >= 0) {
        int nowayout = !g_st.magic_close;
        dev_close(1);
        vg_log("watchdog: disarmed: %s%s", why, nowayout ? " (the driver cannot be disarmed: it keeps counting)" : "");
        state("disarmed: %s", why);
    }
    pthread_mutex_unlock(&g_lock);
}

void wdog_stop(int disarm)
{
    pthread_mutex_lock(&g_lock);
    int up = g_up;
    g_quit = 1;
    pthread_cond_broadcast(&g_wake);
    pthread_mutex_unlock(&g_lock);
    if (up) pthread_join(g_thread, NULL);
    pthread_mutex_lock(&g_lock);
    g_up = 0;
    g_stop_until = 0;
    if (g_fd >= 0) {
        if (disarm) vg_log("watchdog: disarmed: vigild stopped");
        else vg_log("watchdog: left counting (%d s) for the reboot", g_st.timeout);
        if (!disarm) feed();                /* the whole timeout for the reboot */
        dev_close(disarm);
    }
    pthread_mutex_unlock(&g_lock);
}

void wdog_status(wdog_status_t *out)
{
    pthread_mutex_lock(&g_lock);
    *out = g_st;
    out->stopping = g_stop_until != 0;
    if (!g_up && !g_st.state[0]) snprintf(out->state, sizeof out->state, "%s", g_st.enabled ? "not started" : "off");
    pthread_mutex_unlock(&g_lock);
}
