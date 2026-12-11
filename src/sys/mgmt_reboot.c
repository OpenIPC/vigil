/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mgmt_reboot.c — the scheduled reboot (reboot in vigil.yaml; mgmt.h,
 * autoreboot.h for the clock). The management timer asks every second;
 * a reboot that is due goes through mgmt_power_request, the same way as
 * the UI's Exit: vigild's main loop stops (the recordings closed), the
 * disks are synced, then busybox's reboot. */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "autoreboot.h"
#include "bak_jobs.h"
#include "events.h"
#include "log.h"
#include "logs.h"
#include "mgmt.h"
#include "sys.h"
#include "sys_fwup.h"
#include "sys_scan.h"

/* The last instant acted on, kept in /tmp (RAM): a vigild started again
 * without a reboot (a crash, a failed reboot) does not act on it twice;
 * the next boot starts afresh, and the boot time says the rest. */
#define DONE_FILE "/tmp/vigil-reboot.done"

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static ar_state_t      g_st;
static int             g_loaded;
static ar_plan_t       g_plan;
static char            g_why[128];          /* what holds the instant g_st.held */
static char            g_last[160];         /* the last thing done: "skipped: ..." */
static time_t          g_last_at;
static time_t        (*g_now)(void);
static time_t        (*g_booted)(void);

static time_t real_now(void) { return time(NULL); }

static time_t real_booted(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_BOOTTIME, &ts) != 0) clock_gettime(CLOCK_MONOTONIC, &ts);
    return time(NULL) - ts.tv_sec;
}

void mgmt_reboot_clock(time_t (*now)(void), time_t (*booted)(void))
{
    pthread_mutex_lock(&g_lock);
    g_now = now;
    g_booted = booted;
    memset(&g_st, 0, sizeof g_st);
    g_loaded = 0;
    g_why[0] = g_last[0] = 0;
    g_last_at = 0;
    pthread_mutex_unlock(&g_lock);
}

int mgmt_reboot_busy(char *why, size_t cap)
{
    char what[96];
    if (fw_lock_pid()) {
        snprintf(why, cap, "a firmware upgrade (sysupgrade) is under way");
        return 1;
    }
    mgmt_fw_status_t *fw = malloc(sizeof *fw);
    if (fw) {
        mgmt_fw_status(fw);
        int up = fw->state >= FWU_RECEIVING && fw->state <= FWU_FLASHING;
        free(fw);
        if (up) {
            snprintf(why, cap, "a firmware upgrade is under way");
            return 1;
        }
    }
    if (mgmt_disk_busy(what, sizeof what)) {
        snprintf(why, cap, "a disk change (%s) is under way", what);
        return 1;
    }
    if (scan_active(NULL) >= 0) {
        snprintf(why, cap, "a surface scan is under way");
        return 1;
    }
    if (mgmt_net_pending(NULL, 0, NULL)) {
        snprintf(why, cap, "a network change waits for its confirmation");
        return 1;
    }
    bak_job_t *j = malloc(BAK_QUEUE_MAX * 2 * sizeof *j);
    if (j) {
        int n = bak_jobs(j, BAK_QUEUE_MAX * 2), on = 0;
        for (int i = 0; i < n; ++i) on |= j[i].state == BAK_QUEUED || j[i].state == BAK_RUNNING;
        free(j);
        if (on) {
            snprintf(why, cap, "a video backup is under way");
            return 1;
        }
    }
    return 0;
}

static void plan_words(const ar_plan_t *p, char *out, size_t cap)
{
    static const char *const days[7] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday",
                                         "Saturday" };
    if (p->mode == AR_DAILY) snprintf(out, cap, "daily at %02d:%02d", p->hour, p->min);
    else if (p->mode == AR_WEEKLY) snprintf(out, cap, "%s at %02d:%02d", days[p->wday], p->hour, p->min);
    else snprintf(out, cap, "off");
}

static void when_words(time_t t, char *out, size_t cap)
{
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(out, cap, "%Y-%m-%d %H:%M", &tm);
}

void mgmt_reboot_tick(const vigil_config_t *c)
{
    ar_plan_t p;
    if (ar_plan_parse(c->reboot.schedule, c->reboot.day, c->reboot.time, &p) < 0) memset(&p, 0, sizeof p);
    pthread_mutex_lock(&g_lock);
    time_t now = g_now ? g_now() : real_now();
    time_t booted = g_booted ? g_booted() : real_booted();
    if (!g_loaded) {
        char buf[32] = "";
        if (sys_read(DONE_FILE, buf, sizeof buf) > 0) g_st.done = (time_t)atoll(buf);
        g_loaded = 1;
    }
    g_plan = p;
    char busy[128] = "";
    /* Asked only when it matters (an instant is due or held): it reads
     * the jobs and the upgrade's state. A hold that runs out now is asked
     * too: the verdict after it is "go" when the work is done, "give up"
     * when it is not. */
    time_t due = 0;
    ar_state_t peek = g_st;
    ar_verdict_t v = ar_check(&p, &peek, now, booted, "?", &due);
    if (v == AR_HOLD || v == AR_GIVE_UP || (v == AR_WAIT && peek.held)) {
        pthread_mutex_unlock(&g_lock);
        mgmt_reboot_busy(busy, sizeof busy);
        pthread_mutex_lock(&g_lock);
    }
    v = ar_check(&p, &g_st, now, booted, busy[0] ? busy : NULL, &due);
    char plan[48], when[24], line[160];
    plan_words(&p, plan, sizeof plan);
    when_words(due, when, sizeof when);
    int go = 0;
    switch (v) {
    case AR_WAIT:
        if (g_st.held && busy[0]) snprintf(g_why, sizeof g_why, "%s", busy);
        break;
    case AR_HOLD:
        snprintf(g_why, sizeof g_why, "%s", busy);
        vg_log("scheduled reboot (%s, %s) held: %s", plan, when, busy);
        events_push(0, "scheduled reboot held");
        oplog_pushf("", "system", "scheduled_reboot", "held: %s", busy);
        snprintf(g_last, sizeof g_last, "%s: held, %.100s", when, busy);
        g_last_at = now;
        break;
    case AR_GIVE_UP:
        vg_log("scheduled reboot (%s, %s) skipped: still busy after %d minutes (%s)", plan, when, AR_HOLD_MAX / 60,
               busy);
        events_push(0, "scheduled reboot skipped");
        oplog_pushf("", "system", "scheduled_reboot", "skipped: %s for %d minutes", busy, AR_HOLD_MAX / 60);
        snprintf(g_last, sizeof g_last, "%s: skipped, %.100s for %d minutes", when, busy, AR_HOLD_MAX / 60);
        g_last_at = now;
        g_why[0] = 0;
        break;
    case AR_MISSED:
        vg_log("scheduled reboot (%s, %s) missed: vigild was not running then", plan, when);
        g_why[0] = 0;
        break;
    case AR_GO:
        go = 1;
        g_why[0] = 0;
        snprintf(g_last, sizeof g_last, "%s: rebooted", when);
        g_last_at = now;
        break;
    }
    if (v != AR_WAIT) {
        snprintf(line, sizeof line, "%lld\n", (long long)g_st.done);
        char err[128];
        if (sys_write(DONE_FILE, line, strlen(line), 0644, err, sizeof err) < 0)
            vg_log("scheduled reboot: %s", err);
    }
    pthread_mutex_unlock(&g_lock);
    if (go) {
        long late = (long)(now - due);
        vg_log("scheduled reboot (%s, %s)%s", plan, when, late > 1 ? " after it was held" : "");
        /* asked for before it is logged: whoever reads the log finds it pending */
        int rc = mgmt_power_request(MGMT_POWER_REBOOT);
        oplog_pushf("", "system", "scheduled_reboot", "%s%s", plan, late > 60 ? ", after it was held" : "");
        if (rc != MGMT_OK) vg_log("scheduled reboot: refused");
    }
}

void mgmt_reboot_status(mgmt_reboot_status_t *st)
{
    memset(st, 0, sizeof *st);
    pthread_mutex_lock(&g_lock);
    time_t now = g_now ? g_now() : real_now();
    st->on = g_plan.mode != AR_OFF;
    st->next = ar_next(&g_plan, now);
    st->held = g_st.held;
    if (st->held) snprintf(st->why, sizeof st->why, "%s", g_why);
    st->last_at = g_last_at;
    snprintf(st->last, sizeof st->last, "%s", g_last);
    pthread_mutex_unlock(&g_lock);
}
