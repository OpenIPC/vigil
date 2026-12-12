/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_sys_reboot.c — the scheduled reboot through the management timer
 * (mgmt_reboot.c), on a fake clock: due, held under a firmware upgrade and
 * gone when it ends; and the hardware watchdog (wdog.c) on a FIFO in place
 * of /dev/watchdog: fed while every thread turns, not while one stalls,
 * fed again when it recovers, fed through a reboot's stop and left
 * counting, disarmed with the magic close. */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#include "autoreboot.h"
#include "config.h"
#include "health.h"
#include "logs.h"
#include "mgmt.h"
#include "sys.h"
#include "sys_fake.h"
#include "wdog.h"

void test_sys_reboot(void);
void test_sys_wdog(void);

static volatile time_t g_now, g_boot;
static time_t fake_now(void) { return g_now; }
static time_t fake_booted(void) { return g_boot; }

/* The newest operation-log entry of `type` whose detail has `want`,
 * within `secs`: 1 and its detail. */
static int wait_op(const char *type, const char *want, int secs, char *detail, size_t cap)
{
    for (int i = 0; i < secs * 20; ++i) {
        logrec_t r[16];
        logfilter_t f = { .ch = -1, .type = type };
        int n = logbook_query(logs_ops(), &f, 0, 16, r, NULL);
        for (int k = 0; k < n; ++k)
            if (strstr(r[k].detail, want)) {
                if (detail) snprintf(detail, cap, "%s", r[k].detail);
                return 1;
            }
        usleep(50 * 1000);
    }
    return 0;
}

static int count_op(const char *type)
{
    logrec_t r[64];
    logfilter_t f = { .ch = -1, .type = type };
    return logbook_query(logs_ops(), &f, 0, 64, r, NULL);
}

void test_sys_reboot(void)
{
    fake_init();
    fake_mkdir("/tmp");
    fake_file("/proc/meminfo", "MemTotal: 84000 kB\nMemAvailable: 51200 kB\n");
    fake_file("/usr/sbin/sysupgrade", "#!/bin/sh\nexit 1\n");      /* there (an upload needs it), never run */
    char *saved = getenv("TZ") ? strdup(getenv("TZ")) : NULL;
    /* Central Europe, weekly on Sunday at 03:00 local. */
    setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
    tzset();
    char cfgpath[300];
    snprintf(cfgpath, sizeof cfgpath, "%s/etc/vigil.yaml", fake_root);
    fake_file("/etc/vigil.yaml", "reboot:\n  schedule: weekly\n  day: sun\n  time: \"03:00\"\n");
    CHECK(config_init(cfgpath) == 0, "config loaded");
    /* Sunday 2026-12-06 03:00 CET is 02:00 UTC. */
    struct tm u = { .tm_year = 126, .tm_mon = 11, .tm_mday = 6, .tm_hour = 2 };
    time_t T = timegm(&u);
    g_boot = T - 7 * 86400;
    g_now = T - 30;
    mgmt_reboot_clock(fake_now, fake_booted);
    int ops0 = count_op("scheduled_reboot");
    CHECK(mgmt_start() == 0, "start");
    usleep(1500 * 1000);
    mgmt_reboot_status_t st;
    mgmt_reboot_status(&st);
    CHECK(st.on && st.next == T && !st.held, "next: Sunday 03:00 local (%lld, want %lld)", (long long)st.next,
          (long long)T);
    CHECK(count_op("scheduled_reboot") == ops0, "not before its time");

    /* Due: asked for once, logged. */
    g_now = T + 1;
    char d[200] = "";
    CHECK(wait_op("scheduled_reboot", "Sunday at 03:00", 4, d, sizeof d), "rebooted on the schedule: %s", d);
    /* logged before it is asked for (scheduled_reboot, then reboot, as the
     * docs give the order): a loaded runner may see the log a moment early */
    for (int i = 0; i < 200 && mgmt_power_pending() != MGMT_POWER_REBOOT; ++i) usleep(10 * 1000);
    CHECK(mgmt_power_pending() == MGMT_POWER_REBOOT, "a reboot asked for");
    char *done = fake_read("/tmp/vigil-reboot.done");
    CHECK(done && atoll(done) == (long long)T, "the instant kept in /tmp: %s", done ? done : "-");
    free(done);
    int ops1 = count_op("scheduled_reboot");
    g_now = T + 20;
    usleep(1500 * 1000);
    CHECK(count_op("scheduled_reboot") == ops1, "not twice in the minute");
    /* vigild started again without a reboot (the reboot failed): the
     * file in /tmp keeps it from going again. */
    mgmt_reboot_clock(fake_now, fake_booted);
    usleep(1500 * 1000);
    CHECK(count_op("scheduled_reboot") == ops1, "not again after a restart within the minute");

    /* A week later, during a firmware upgrade (an upload under way): held,
     * then gone as soon as the upload ends. */
    char up[300], err[256];
    CHECK(mgmt_fw_upload_begin(1000, "fw.tgz", 0, 0, up, sizeof up, err, sizeof err) == MGMT_OK, "upload: %s", err);
    char why[128] = "";
    CHECK(mgmt_reboot_busy(why, sizeof why) && strstr(why, "firmware upgrade"), "busy: %s", why);
    T += 7 * 86400;
    g_now = T + 1;
    CHECK(wait_op("scheduled_reboot", "held: a firmware upgrade", 4, d, sizeof d), "held: %s", d);
    mgmt_reboot_status(&st);
    CHECK(st.held == T && strstr(st.why, "firmware upgrade"), "held now: %lld %s", (long long)st.held, st.why);
    int ops2 = count_op("scheduled_reboot");
    g_now = T + 1800;
    usleep(1500 * 1000);
    CHECK(count_op("scheduled_reboot") == ops2, "still held half an hour later");
    mgmt_fw_upload_end(0, "the client went away");
    CHECK(wait_op("scheduled_reboot", "after it was held", 4, d, sizeof d), "gone after the upgrade: %s", d);
    mgmt_reboot_status(&st);
    CHECK(!st.held && strstr(st.last, "rebooted"), "status: %s", st.last);
    mgmt_fw_dismiss();

    /* Another week, the upgrade still under way when the hold runs out:
     * skipped, not rebooted in the middle of it. */
    CHECK(mgmt_fw_upload_begin(1000, "fw.tgz", 0, 0, up, sizeof up, err, sizeof err) == MGMT_OK, "upload: %s", err);
    T += 7 * 86400;
    int ops3 = count_op("scheduled_reboot");
    g_now = T + 1;
    usleep(1500 * 1000);
    CHECK(count_op("scheduled_reboot") == ops3 + 1, "held again");
    g_now = T + AR_HOLD_MAX + 1;
    CHECK(wait_op("scheduled_reboot", "skipped: a firmware upgrade", 4, d, sizeof d), "skipped at the hold's end: %s",
          d);
    usleep(1500 * 1000);
    CHECK(count_op("scheduled_reboot") == ops3 + 2, "and not rebooted (%d entries, want %d)",
          count_op("scheduled_reboot"), ops3 + 2);
    mgmt_reboot_status(&st);
    CHECK(!st.held && strstr(st.last, "skipped"), "status: %s", st.last);
    mgmt_fw_upload_end(0, "the client went away");
    mgmt_fw_dismiss();

    /* Off: nothing next. */
    const char *off = "{\"schedule\":\"off\",\"day\":\"sun\",\"time\":\"03:00\"}";
    schema_errors_t e = { 0 };
    CHECK(config_put_json("reboot", off, strlen(off), &e) == CONFIG_OK, "off: %s", e.n ? e.e[0].msg : "");
    usleep(1500 * 1000);
    mgmt_reboot_status(&st);
    CHECK(!st.on && !st.next, "off: no next one");
    const char *bad = "{\"schedule\":\"daily\",\"day\":\"sun\",\"time\":\"25:00\"}";
    CHECK(config_put_json("reboot", bad, strlen(bad), &e) != CONFIG_OK && e.n && !strcmp(e.e[0].path, "reboot.time"),
          "a bad time refused: %s", e.n ? e.e[0].path : "");

    mgmt_stop();
    mgmt_reboot_clock(NULL, NULL);
    if (saved) {
        setenv("TZ", saved, 1);
        free(saved);
    } else {
        unsetenv("TZ");
    }
    tzset();
    fake_done();
}

/* ---- the watchdog --------------------------------------------------------------------------- */

static int g_fifo = -1;

/* What the FIFO got within `ms`: the bytes into `buf` (NUL-ended), their
 * number; *eof when the writer closed it. */
static int drain(int ms, char *buf, size_t cap, int *eof)
{
    size_t n = 0;
    if (eof) *eof = 0;
    for (int t = 0; t < ms; t += 50) {
        char b[64];
        ssize_t r = read(g_fifo, b, sizeof b);
        if (r > 0) {
            for (ssize_t i = 0; i < r && n + 1 < cap; ++i) buf[n++] = b[i];
            continue;
        }
        if (r == 0 && eof) *eof = 1;
        usleep(50 * 1000);
    }
    buf[n] = 0;
    return (int)n;
}

static volatile int g_beating;
static void *beater(void *arg)
{
    int id = (int)(long)arg;
    while (g_beating) {
        health_beat(id);
        usleep(100 * 1000);
    }
    return NULL;
}

void test_sys_wdog(void)
{
    fake_init();
    fake_mkdir("/dev");
    fake_mkdir("/var/run");
    char path[512];
    sys_path(path, sizeof path, WDOG_DEVICE);
    CHECK(mkfifo(path, 0600) == 0, "the fake /dev/watchdog: %s", strerror(errno));
    g_fifo = open(path, O_RDONLY | O_NONBLOCK);
    CHECK(g_fifo >= 0, "its reader");
    char buf[256];
    int eof;

    /* Armed and fed, once a second. */
    int ui = health_add("ui", 1500);
    g_beating = 1;
    pthread_t th;
    pthread_create(&th, NULL, beater, (void *)(long)ui);
    wdog_apply(1, 30);
    int n = drain(2600, buf, sizeof buf, &eof);
    CHECK(n >= 2 && !strchr(buf, 'V'), "fed: \"%s\"", buf);
    char *m = fake_read(WDOG_MARK);
    CHECK(m && atoi(m) == 30, "the mark for S95vigil: %s", m ? m : "-");
    free(m);
    wdog_status_t ws;
    wdog_status(&ws);
    CHECK(ws.armed && ws.fed && ws.timeout == 30 && ws.magic_close && strstr(ws.state, "fed"), "status: %s",
          ws.state);

    /* The UI thread stops turning: no longer fed. */
    g_beating = 0;
    pthread_join(th, NULL);
    usleep(2000 * 1000);                /* past its limit */
    drain(1100, buf, sizeof buf, NULL); /* what was written meanwhile */
    n = drain(2200, buf, sizeof buf, &eof);
    wdog_status(&ws);
    CHECK(n == 0 && !eof, "a stalled thread: not fed (%d bytes)", n);
    CHECK(ws.armed && !ws.fed && strstr(ws.state, "ui"), "status names it: %s", ws.state);
    CHECK(wait_op("watchdog", "ui stalled", 2, NULL, 0), "in the operation log");

    /* It turns again: fed again. */
    g_beating = 1;
    pthread_create(&th, NULL, beater, (void *)(long)ui);
    n = drain(2200, buf, sizeof buf, &eof);
    CHECK(n >= 1 && !eof, "recovered: fed again (%d bytes)", n);

    /* A reboot vigild asked for: fed through the stop whatever the
     * threads do, then left counting (no 'V'), the mark left too. */
    g_beating = 0;
    pthread_join(th, NULL);
    wdog_stopping();
    usleep(2000 * 1000);
    n = drain(1500, buf, sizeof buf, &eof);
    CHECK(n >= 1, "stopping: fed even with a stalled thread (%d)", n);
    wdog_stop(0);
    n = drain(600, buf, sizeof buf, &eof);
    CHECK(eof && !strchr(buf, 'V'), "for the reboot: closed without the magic close (\"%s\", eof %d)", buf, eof);
    CHECK(fake_exists(WDOG_MARK), "the mark stays");

    /* Started again; turned off in the settings: disarmed with 'V'. */
    health_beat(ui);
    g_beating = 1;
    pthread_create(&th, NULL, beater, (void *)(long)ui);
    wdog_apply(1, 20);
    n = drain(1600, buf, sizeof buf, &eof);
    CHECK(n >= 1, "armed again (%d)", n);
    m = fake_read(WDOG_MARK);
    CHECK(m && atoi(m) == 20, "the new timeout: %s", m ? m : "-");
    free(m);
    wdog_apply(1, 45);
    usleep(1500 * 1000);
    m = fake_read(WDOG_MARK);
    wdog_status(&ws);
    CHECK(m && atoi(m) == 45 && ws.timeout == 45, "changed while armed: %s, %d", m ? m : "-", ws.timeout);
    free(m);
    wdog_apply(0, 20);
    n = drain(1600, buf, sizeof buf, &eof);
    CHECK(eof && n >= 1 && buf[n - 1] == 'V', "off: the magic close (\"%s\")", buf);
    CHECK(!fake_exists(WDOG_MARK), "the mark gone");
    wdog_status(&ws);
    CHECK(!ws.armed && !strcmp(ws.state, "off"), "status: %s", ws.state);

    /* On again, then a clean stop: 'V', and not armed again in this run. */
    wdog_apply(1, 20);
    n = drain(1600, buf, sizeof buf, &eof);
    CHECK(n >= 1, "on again (%d)", n);
    wdog_disarm("vigild stopping");
    n = drain(600, buf, sizeof buf, &eof);
    CHECK(eof && n >= 1 && buf[n - 1] == 'V', "a clean stop: the magic close (\"%s\")", buf);
    wdog_apply(1, 20);
    n = drain(1600, buf, sizeof buf, &eof);
    CHECK(n == 0, "not armed again after that (%d)", n);
    wdog_stop(1);
    g_beating = 0;
    pthread_join(th, NULL);
    health_del(ui);

    /* The fake device gone. */
    unlink(path);
    close(g_fifo);
    g_fifo = -1;
    fake_done();
}
