/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mgmt_mode.c — applying the recorder's Mode (mgmt.h): the configuration
 * rewritten, the memory split set in the U-Boot environment, a reboot.
 *
 * OpenIPC's U-Boot boots Linux with mem=${osmem} (its bootargs), and
 * load_hisilicon gives the rest of totalmem to the MMZ, the kernel's mem=
 * first, osmem when the command line has none; the vendors' DVR firmware
 * changes the same split with its channel mode and reboots, since neither
 * the kernel's memory nor the MMZ can be resized while they run. So the
 * split takes effect only where the saved bootargs pass ${osmem} on (a
 * vendor's U-Boot environment with a fixed mem= would boot with the old
 * one), and load_hisilicon takes 256 MB for a totalmem it does not find:
 * applying a mode checks the one and writes the other. */
#define _DEFAULT_SOURCE
#include "zero_stream.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config_mode.h"
#include "log.h"
#include "logs.h"
#include "mgmt.h"
#include "sys.h"

static unsigned env_mb(const char *name)
{
    char out[64] = "";
    if (sys_run(out, sizeof out, 5, "fw_printenv", "-n", name, NULL) != 0) return 0;
    sys_trim(out);
    return (unsigned)strtoul(out, NULL, 10);    /* "256M", "64M" */
}

/* What mgmt_mode_mem read last, for mgmt_mode_mem_known. */
static _Atomic unsigned g_total, g_os;
static atomic_flag      g_sampled = ATOMIC_FLAG_INIT;

void mgmt_mode_mem(unsigned *total_mb, unsigned *os_mb)
{
    int managed = sys_managed();
    unsigned t = managed ? env_mb("totalmem") : 0, o = managed ? env_mb("osmem") : 0;
    atomic_store(&g_total, t);
    atomic_store(&g_os, o);
    atomic_flag_test_and_set(&g_sampled);
    if (total_mb) *total_mb = t;
    if (os_mb) *os_mb = o;
}

void mgmt_mode_mem_known(unsigned *total_mb, unsigned *os_mb)
{
    if (total_mb) *total_mb = atomic_load(&g_total);
    if (os_mb) *os_mb = atomic_load(&g_os);
}

static void *sample_main(void *arg)
{
    (void)arg;
    mgmt_mode_mem(NULL, NULL);
    return NULL;
}

void mgmt_mode_mem_sample(void)
{
    if (atomic_flag_test_and_set(&g_sampled)) return;
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &at, sample_main, NULL) != 0) atomic_flag_clear(&g_sampled);
    pthread_attr_destroy(&at);
}

/* The settings in force, the mode in force under `b` and the RAM: read
 * now (fresh), or as known. */
static vigil_config_t *current(const hal_mode_budget_t *b, chmode_row_t *cur, unsigned *total, int fresh)
{
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return NULL;
    config_get(c);
    if (fresh) mgmt_mode_mem(total, NULL);
    else mgmt_mode_mem_known(total, NULL);
    config_mode_row(c, b, *total, cur, NULL, 0);
    return c;
}

int mgmt_mode_preview(const hal_mode_budget_t *b, const chmode_row_t *row, chmode_plan_t *plan, unsigned *mmz_mb,
                      unsigned *os_mb, char *err, size_t cap)
{
    unsigned total = 0;
    chmode_row_t cur;
    if (chmode_check(b, row, 0, CHANNEL_MAX, err, cap) < 0) return MGMT_EINVAL;
    vigil_config_t *c = current(b, &cur, &total, 0);
    if (!c) {
        snprintf(err, cap, "out of memory");
        return MGMT_EFAIL;
    }
    int rc = chmode_check(b, row, total, CHANNEL_MAX, err, cap) < 0 ? MGMT_EINVAL : MGMT_OK;
    if (rc == MGMT_OK && config_mode_plan(c, &cur, row, plan) < 0) {
        snprintf(err, cap, "the cameras cannot be placed");
        rc = MGMT_EINVAL;
    }
    unsigned mmz = 0, os = 0;
    chmode_zero_t z;
    chmode_split_zero(b, row, total, zero_stream_wanted(&z) ? &z : NULL, &mmz, &os);
    if (mmz_mb) *mmz_mb = b->split ? mmz : 0;
    if (os_mb) *os_mb = b->split && sys_managed() ? os : 0;
    free(c);
    return rc;
}

static int set_env_mb(const char *name, unsigned mb, char *err, size_t cap)
{
    char v[24], out[256] = "";
    snprintf(v, sizeof v, "%uM", mb);
    if (sys_run(out, sizeof out, 10, "fw_setenv", name, v, NULL) != 0) {
        sys_trim(out);
        snprintf(err, cap, "fw_setenv %s %s failed: %.180s", name, v, out);
        return -1;
    }
    return 0;
}

static int set_osmem(unsigned mb, char *err, size_t cap) { return set_env_mb("osmem", mb, err, cap); }

/* `name` back as it was before this apply: `mb`, or gone (0: it was not
 * there). What fails is logged and added to `err`: the next boot may not
 * use the split the mode in force was worked out on. */
static void env_back(const char *name, unsigned mb, char *err, size_t cap)
{
    char out[256] = "", e[240] = "";
    int rc = mb ? set_env_mb(name, mb, e, sizeof e) : sys_run(out, sizeof out, 10, "fw_setenv", name, NULL);
    if (rc == 0) return;
    if (!mb) {
        sys_trim(out);
        snprintf(e, sizeof e, "fw_setenv %s (unset) failed: %.150s", name, out);
    }
    vg_log("mode: %s: the U-Boot environment may not match the mode in force", e);
    size_t n = strlen(err);
    if (n + 1 < cap) snprintf(err + n, cap - n, "; and %s was not put back: %s", name, e);
}

/* Is `v` (what follows mem=) osmem's value and nothing else up to the
 * next blank: ${osmem}, ${osmem:-default}, \\${osmem} (as saved from a
 * shell), $(osmem)? ${osmemory} or ${osmem}x is another value. */
static int osmem_ref(const char *v)
{
    const char *e;
    if (!strncmp(v, "$(osmem)", 8)) e = v + 8;
    else {
        if (*v == '\\') ++v;
        if (strncmp(v, "${osmem", 7)) return 0;
        v += 7;
        if (*v == ':') v += strcspn(v, "} \t");
        if (*v != '}') return 0;
        e = v + 1;
    }
    return !*e || *e == ' ' || *e == '\t';
}

int mgmt_mode_bootargs_ok(const char *bootargs, char *why, size_t cap)
{
    if (why && cap) why[0] = 0;
    for (const char *p = bootargs; p && (p = strstr(p, "mem=")) != NULL; p += 4) {
        if (p != bootargs && p[-1] != ' ' && p[-1] != '\t') continue;     /* osmem=, mmz=...mem= */
        const char *v = p + 4;
        if (osmem_ref(v)) continue;
        if (why) snprintf(why, cap, "U-Boot's bootargs give the kernel mem=%.*s, not ${osmem}", (int)strcspn(v, " \t"), v);
        return 0;
    }
    return 1;
}

/* What the saved environment's bootargs say (empty: not saved, U-Boot's
 * own, which pass ${osmem} on). */
static void env_str(const char *name, char *out, size_t cap)
{
    out[0] = 0;
    if (sys_run(out, cap, 5, "fw_printenv", "-n", name, NULL) != 0) out[0] = 0;
    sys_trim(out);
}

int mgmt_mode_apply(const hal_mode_budget_t *b, const chmode_row_t *row, const char *who, char *err, size_t cap)
{
    err[0] = 0;
    char why[160];
    int managed = sys_managed();
    if (managed && mgmt_reboot_busy(why, sizeof why)) {
        snprintf(err, cap, "not now: %s", why);
        return MGMT_EBUSY;
    }
    unsigned total = 0, was_os = 0;
    chmode_row_t cur;
    vigil_config_t *c = current(b, &cur, &total, 1);
    if (!c) {
        snprintf(err, cap, "out of memory");
        return MGMT_EFAIL;
    }
    chmode_plan_t plan;
    if (chmode_check(b, row, total, CHANNEL_MAX, err, cap) < 0 || config_mode_plan(c, &cur, row, &plan) < 0 ||
        config_mode_apply(c, row, &plan) < 0) {
        if (!err[0]) snprintf(err, cap, "the cameras cannot be placed");
        free(c);
        return MGMT_EINVAL;
    }
    char id[CHMODE_ID_MAX];
    chmode_row_id(row, id, sizeof id);

    /* The split first: a mode saved without its memory would come up
     * short of it after the reboot. osmem is written when it changes,
     * totalmem when the environment has none (whatever osmem does); each
     * goes back as it was (gone, where it was not there) when a later step
     * fails, so a mode not applied leaves the next boot's split alone. */
    unsigned mmz = 0, os = 0;
    int split = managed && b->split, set_os = 0, set_total = 0;
    if (split) {
        mgmt_mode_mem(NULL, &was_os);
        chmode_zero_t z;
        if (chmode_split_zero(b, row, total, zero_stream_wanted(&z) ? &z : NULL, &mmz, &os) < 0) {
            snprintf(err, cap, "%u MB of RAM leaves Linux too little for it", total ? total : b->mem_mb);
            free(c);
            return MGMT_EINVAL;
        }
        set_os = os != was_os;
        set_total = !total;
    }
    if (set_os) {
        char boot[512], bwhy[160];
        env_str("bootargs", boot, sizeof boot);
        if (!mgmt_mode_bootargs_ok(boot, bwhy, sizeof bwhy)) {
            snprintf(err, cap, "%s: the new memory split (osmem %uM) would not take effect; nothing changed", bwhy, os);
            free(c);
            return MGMT_EFAIL;
        }
    }
    /* The RAM the split was worked out on, where the environment does not
     * say: load_hisilicon would take 256 MB, beyond a 128 MB board's. */
    if (set_total && set_env_mb("totalmem", b->mem_mb, err, cap) < 0) {
        free(c);
        return MGMT_EFAIL;
    }
    if (set_total) vg_log("totalmem %uM written: the environment had none", b->mem_mb);
    if (set_os && set_osmem(os, err, cap) < 0) {
        if (set_total) env_back("totalmem", 0, err, cap);
        free(c);
        return MGMT_EFAIL;
    }
    schema_errors_t e = { 0 };
    config_rc_t rc = config_replace(c, &e);
    free(c);
    if (rc != CONFIG_OK && rc != CONFIG_EUNSYNCED) {
        snprintf(err, cap, "not saved: %s%s%s", e.n ? e.e[0].path : "", e.n && e.e[0].path[0] ? ": " : "",
                 e.n ? e.e[0].msg : "");
        if (set_os) env_back("osmem", was_os, err, cap);
        if (set_total) env_back("totalmem", 0, err, cap);
        return MGMT_EFAIL;
    }
    vg_log("mode %s: %d camera(s) moved, %d off the list", id, plan.moved, plan.n_dropped);
    oplog_pushf(who, "system", "mode", "%s%s", id, set_os || set_total ? ", memory split changed" : "");
    if (!managed) {
        snprintf(err, cap, "saved; vigild does not reboot this system: restart vigild for the new channels");
        return MGMT_OK;
    }
    if (set_os) vg_log("osmem %uM (was %uM), media memory %u MB: rebooting", os, was_os, mmz);
    if (mgmt_power_request(MGMT_POWER_REBOOT) != MGMT_OK) {
        snprintf(err, cap, "saved, but the reboot was refused");
        return MGMT_EFAIL;
    }
    return MGMT_OK;
}
