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

void mgmt_mode_mem(unsigned *total_mb, unsigned *os_mb)
{
    int managed = sys_managed();
    if (total_mb) *total_mb = managed ? env_mb("totalmem") : 0;
    if (os_mb) *os_mb = managed ? env_mb("osmem") : 0;
}

/* The settings in force, the mode in force under `b` and the RAM. */
static vigil_config_t *current(const hal_mode_budget_t *b, chmode_row_t *cur, unsigned *total)
{
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return NULL;
    config_get(c);
    mgmt_mode_mem(total, NULL);
    config_mode_row(c, b, *total, cur, NULL, 0);
    return c;
}

int mgmt_mode_preview(const hal_mode_budget_t *b, const chmode_row_t *row, chmode_plan_t *plan, unsigned *mmz_mb,
                      unsigned *os_mb, char *err, size_t cap)
{
    unsigned total = 0;
    chmode_row_t cur;
    if (chmode_check(b, row, 0, CHANNEL_MAX, err, cap) < 0) return MGMT_EINVAL;
    vigil_config_t *c = current(b, &cur, &total);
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
    chmode_split(b, row, total, &mmz, &os);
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

int mgmt_mode_bootargs_ok(const char *bootargs, char *why, size_t cap)
{
    if (why && cap) why[0] = 0;
    for (const char *p = bootargs; p && (p = strstr(p, "mem=")) != NULL; p += 4) {
        if (p != bootargs && p[-1] != ' ' && p[-1] != '\t') continue;     /* osmem=, mmz=...mem= */
        const char *v = p + 4;
        if (!strncmp(v, "${osmem", 7) || !strncmp(v, "$(osmem)", 8) || !strncmp(v, "\\${osmem", 9)) continue;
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
    vigil_config_t *c = current(b, &cur, &total);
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
     * short of it after the reboot. */
    unsigned mmz = 0, os = 0;
    int split = managed && b->split;
    if (split) {
        mgmt_mode_mem(NULL, &was_os);
        if (chmode_split(b, row, total, &mmz, &os) < 0) {
            snprintf(err, cap, "%u MB of RAM leaves Linux too little for it", total ? total : b->mem_mb);
            free(c);
            return MGMT_EINVAL;
        }
        if (os == was_os) split = 0;
    }
    if (split) {
        char boot[512], bwhy[160];
        env_str("bootargs", boot, sizeof boot);
        if (!mgmt_mode_bootargs_ok(boot, bwhy, sizeof bwhy)) {
            snprintf(err, cap, "%s: the new memory split (osmem %uM) would not take effect; nothing changed", bwhy, os);
            free(c);
            return MGMT_EFAIL;
        }
        /* The RAM the split was worked out on, where the environment does
         * not say: load_hisilicon would take 256 MB, beyond a 128 MB
         * board's. */
        if (!total && set_env_mb("totalmem", b->mem_mb, err, cap) < 0) {
            free(c);
            return MGMT_EFAIL;
        }
        if (!total) vg_log("totalmem %uM written: the environment had none", b->mem_mb);
        if (set_osmem(os, err, cap) < 0) {
            free(c);
            return MGMT_EFAIL;
        }
    }
    schema_errors_t e = { 0 };
    config_rc_t rc = config_replace(c, &e);
    free(c);
    if (rc != CONFIG_OK && rc != CONFIG_EUNSYNCED) {
        snprintf(err, cap, "not saved: %s%s%s", e.n ? e.e[0].path : "", e.n && e.e[0].path[0] ? ": " : "",
                 e.n ? e.e[0].msg : "");
        char ignore[160];
        if (split && was_os) set_osmem(was_os, ignore, sizeof ignore);
        return MGMT_EFAIL;
    }
    vg_log("mode %s: %d camera(s) moved, %d off the list", id, plan.moved, plan.n_dropped);
    oplog_pushf(who, "system", "mode", "%s%s", id, split ? ", memory split changed" : "");
    if (!managed) {
        snprintf(err, cap, "saved; vigild does not reboot this system: restart vigild for the new channels");
        return MGMT_OK;
    }
    if (split) vg_log("osmem %uM (was %uM), media memory %u MB: rebooting", os, was_os, mmz);
    if (mgmt_power_request(MGMT_POWER_REBOOT) != MGMT_OK) {
        snprintf(err, cap, "saved, but the reboot was refused");
        return MGMT_EFAIL;
    }
    return MGMT_OK;
}
