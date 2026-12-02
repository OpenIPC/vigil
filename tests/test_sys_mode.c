/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_sys_mode.c — applying the recorder's Mode (mgmt_mode.c) on a fake
 * system: the U-Boot environment's totalmem and osmem read, osmem set to
 * the mode's split, the configuration rewritten (the cameras moved), a
 * reboot asked for; osmem left alone when it is already right; a failed
 * fw_setenv changes nothing; bootargs with a mem= of their own refuse a
 * new split (it would not take effect); a missing totalmem is written. */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "chmode.h"
#include "config.h"
#include "logs.h"
#include "mgmt.h"
#include "sys.h"
#include "sys_fake.h"

void test_sys_mode(void);

static char g_osmem[16] = "64M";
static char g_total[16] = "256M";
static char g_bootargs[256] = "mem=${osmem} console=ttyAMA0,115200 panic=20 root=/dev/mtdblock3 rootfstype=squashfs";
static int  g_setenv_fails;
static char g_setenv_fails_on[16];      /* only this variable's write fails */

static int f_printenv(const char *const *argv, char *out, size_t cap)
{
    const char *name = argv[1] && !strcmp(argv[1], "-n") ? argv[2] : argv[1];
    if (name && !strcmp(name, "totalmem") && g_total[0]) return snprintf(out, cap, "%s\n", g_total), 0;
    if (name && !strcmp(name, "osmem") && g_osmem[0]) return snprintf(out, cap, "%s\n", g_osmem), 0;
    if (name && !strcmp(name, "bootargs") && g_bootargs[0]) return snprintf(out, cap, "%s\n", g_bootargs), 0;
    return snprintf(out, cap, "## Error: \"%s\" not defined\n", name ? name : ""), 1;
}

static int f_setenv(const char *const *argv, char *out, size_t cap)
{
    if (g_setenv_fails || (argv[1] && g_setenv_fails_on[0] && !strcmp(argv[1], g_setenv_fails_on)))
        return snprintf(out, cap, "Cannot access MTD device\n"), 1;
    /* fw_setenv NAME alone unsets it. */
    if (argv[1] && !strcmp(argv[1], "osmem")) snprintf(g_osmem, sizeof g_osmem, "%s", argv[2] ? argv[2] : "");
    if (argv[1] && !strcmp(argv[1], "totalmem")) snprintf(g_total, sizeof g_total, "%s", argv[2] ? argv[2] : "");
    return 0;
}

static int count_op(const char *action)
{
    logrec_t r[64];
    logfilter_t f = { .ch = -1, .type = action };
    return logbook_query(logs_ops(), &f, 0, 64, r, NULL);
}

/* A hybrid 4-input DVR on 256 MB, its media memory hi3520dv200's as
 * measured (hi_dvr_mode_mmz_kb: the modules', vigild's, the margin). */
static uint64_t dvr_mmz_kb(const hal_run_mode_t *m)
{
    if (m->analog == 4 && m->ip == 2 && m->afmt == HAL_FMT_720P) return 137016;
    if (m->analog == 4 && m->ip == 2 && m->afmt == HAL_FMT_960H) return 115564;
    if (m->analog == 4 && !m->ip && m->afmt == HAL_FMT_960H) return 14096 + 47812 + 2048;
    return 14096 + 69264 + 2048;                    /* 4x720P's */
}

static const hal_mode_budget_t k_dvr = {
    .analog_inputs = 4,
    .analog_fmts = HAL_FMT_BIT(HAL_FMT_960H) | HAL_FMT_BIT(HAL_FMT_720P) | HAL_FMT_BIT(HAL_FMT_1080N),
    .analog_fmt = HAL_FMT_720P, .ip_fmts = HAL_FMT_BIT(HAL_FMT_1080P), .mixed = 1, .ip_max = 8, .channels_max = 8,
    .enc_px_s = 4ull * 960 * 1080 * 25 * 5 / 4,
    .mem_mb = 256, .mmz_kb = dvr_mmz_kb, .os_min_mb = 40, .split = 1,
};

void test_sys_mode(void)
{
    fake_init();
    fake_mkdir("/tmp");
    fake_handler("fw_printenv", f_printenv);
    fake_handler("fw_setenv", f_setenv);
    char cfgpath[300];
    snprintf(cfgpath, sizeof cfgpath, "%s/etc/vigil.yaml", fake_root);
    fake_file("/etc/vigil.yaml", "mode:\n  ip: 4\n"
                                 "cameras:\n"
                                 "  - {protocol: rtsp, host: 10.0.0.1, name: A}\n"
                                 "  - {protocol: rtsp, host: 10.0.0.2, name: B}\n"
                                 "  - {protocol: rtsp, host: 10.0.0.3, name: C}\n");
    CHECK(config_init(cfgpath) == 0, "config loaded");
    unsigned total = 0, os = 0, mmz = 0;
    mgmt_mode_mem(&total, &os);
    CHECK(total == 256 && os == 64, "the environment: %u of %u", os, total);

    /* The warning first: two of three IP cameras fit, after the inputs. */
    chmode_row_t row = { 4, HAL_FMT_720P, 2, HAL_FMT_1080P };
    chmode_plan_t plan;
    char err[200] = "";
    CHECK(mgmt_mode_preview(&k_dvr, &row, &plan, &mmz, &os, err, sizeof err) == MGMT_OK, "preview: %s", err);
    CHECK(plan.n_dropped == 1 && plan.dropped[0] == 2 && plan.new_of_old[0] == 4 && plan.new_of_old[1] == 5,
          "C is off the list, A and B to CAM5 and CAM6");
    /* 137016 KiB in whole MB: 134 MB, the rest of 256 Linux's. */
    CHECK(mmz == 134 && os == 122, "the split: %u MB media memory, osmem %u", mmz, os);

    /* A failed fw_setenv: nothing saved, no reboot. */
    int reboots = count_op("reboot");
    g_setenv_fails = 1;
    CHECK(mgmt_mode_apply(&k_dvr, &row, "admin", err, sizeof err) == MGMT_EFAIL && strstr(err, "fw_setenv"),
          "refused: %s", err);
    vigil_config_t *c = malloc(sizeof *c);
    config_get(c);
    CHECK(c->mode.ip == 4 && c->mode.analog == 0 && !strcmp(g_osmem, "64M"), "unchanged");
    CHECK(count_op("reboot") == reboots, "no reboot");

    g_setenv_fails = 0;
    fake_clear_log();
    CHECK(mgmt_mode_apply(&k_dvr, &row, "admin", err, sizeof err) == MGMT_OK, "applied: %s", err);
    CHECK(fake_ran("fw_setenv osmem 122M") && !strcmp(g_osmem, "122M"), "osmem set: %s", fake_log);
    config_get(c);
    CHECK(c->mode.analog == 4 && !strcmp(c->mode.analog_format, "720p") && c->mode.ip == 2 && c->n_cameras == 6 &&
              !strcmp(c->cameras[4].name, "A") && !strcmp(c->cameras[5].name, "B") &&
              !strcmp(c->cameras[0].addr.protocol, "capture"),
          "saved: CAM1-4 inputs, A and B after them");
    CHECK(c->cameras[4].rec_id == 1 && c->cameras[5].rec_id == 2, "their recordings kept (%d %d)", c->cameras[4].rec_id,
          c->cameras[5].rec_id);
    char *file = fake_read("/etc/vigil.yaml");
    CHECK(file && strstr(file, "analog_format: \"720p\""), "in the file: %s", file && strstr(file, "analog_format") ? strstr(file, "analog_format") : "-");
    free(file);
    CHECK(count_op("reboot") == reboots + 1 && mgmt_power_pending() == MGMT_POWER_REBOOT, "a reboot asked for");
    CHECK(count_op("mode") >= 1, "in the operation log");

    /* A split the environment has already (960H at 4 + 2 IP: 113 MB,
     * osmem 143): osmem is not written, the mode is. */
    snprintf(g_osmem, sizeof g_osmem, "143M");
    fake_clear_log();
    row.afmt = HAL_FMT_960H;
    CHECK(mgmt_mode_apply(&k_dvr, &row, "admin", err, sizeof err) == MGMT_OK, "applied: %s", err);
    CHECK(!fake_ran("fw_setenv"), "osmem as it was: %s", fake_log);
    config_get(c);
    CHECK(!strcmp(c->mode.analog_format, "960h") && c->n_cameras == 6 && !strcmp(c->cameras[4].name, "A"),
          "960H, the cameras where they were");

    /* What the platform cannot run is refused before anything changes. */
    row = (chmode_row_t){ 4, HAL_FMT_1080P, 0, HAL_FMT_NONE };
    CHECK(mgmt_mode_apply(&k_dvr, &row, "admin", err, sizeof err) == MGMT_EINVAL, "1080P refused: %s", err);

    /* Which bootargs pass osmem on to the kernel. */
    char why[160];
    CHECK(mgmt_mode_bootargs_ok("mem=${osmem} console=ttyAMA0", why, sizeof why) &&
              mgmt_mode_bootargs_ok("mem=${osmem:-32M} console=ttyAMA0 mmz=anonymous,0,0x84000000,64M", why, sizeof why) &&
              mgmt_mode_bootargs_ok("console=ttyAMA0 panic=20", why, sizeof why) && mgmt_mode_bootargs_ok("", why, sizeof why),
          "bootargs with ${osmem}, or no mem= at all, pass it on");
    CHECK(mgmt_mode_bootargs_ok("mem=$(osmem) console=ttyAMA0", why, sizeof why) &&
              mgmt_mode_bootargs_ok("mem=\\${osmem}", why, sizeof why),
          "$(osmem) and an escaped ${osmem} too");
    CHECK(!mgmt_mode_bootargs_ok("mem=${osmemory} console=ttyAMA0", why, sizeof why) &&
              !mgmt_mode_bootargs_ok("mem=${osmem}x console=ttyAMA0", why, sizeof why) &&
              !mgmt_mode_bootargs_ok("mem=${osmem", why, sizeof why) &&
              !mgmt_mode_bootargs_ok("mem=$(osmem_old)", why, sizeof why),
          "another variable, or more after it, does not");
    CHECK(!mgmt_mode_bootargs_ok("console=ttyAMA0 mem=64M root=/dev/mtdblock3", why, sizeof why) &&
              strstr(why, "mem=64M"), "a fixed mem= does not: %s", why);

    /* A vendor's environment with a fixed mem=: a new split is refused,
     * nothing written, nothing saved. */
    snprintf(g_bootargs, sizeof g_bootargs, "mem=64M console=ttyAMA0,115200");
    snprintf(g_osmem, sizeof g_osmem, "64M");
    fake_clear_log();
    reboots = count_op("reboot");
    row = (chmode_row_t){ 0, HAL_FMT_NONE, 4, HAL_FMT_1080P };
    CHECK(mgmt_mode_apply(&k_dvr, &row, "admin", err, sizeof err) == MGMT_EFAIL && strstr(err, "mem=64M") &&
              strstr(err, "would not take effect"), "a split that would not take effect refused: %s", err);
    config_get(c);
    CHECK(!fake_ran("fw_setenv") && !strcmp(g_osmem, "64M") && !strcmp(c->mode.analog_format, "960h") &&
              count_op("reboot") == reboots, "nothing changed: %s", fake_log);

    /* No totalmem in the environment: the RAM the split was worked out on
     * (the budget's 256 MB) is written with it. */
    snprintf(g_bootargs, sizeof g_bootargs, "mem=${osmem} console=ttyAMA0,115200");
    g_total[0] = 0;
    snprintf(g_osmem, sizeof g_osmem, "176M");
    fake_clear_log();
    row = (chmode_row_t){ 4, HAL_FMT_720P, 0, HAL_FMT_NONE };
    CHECK(mgmt_mode_apply(&k_dvr, &row, "admin", err, sizeof err) == MGMT_OK, "applied: %s", err);
    CHECK(fake_ran("fw_setenv totalmem 256M") && fake_ran("fw_setenv osmem 172M") && !strcmp(g_total, "256M") &&
              !strcmp(g_osmem, "172M"), "totalmem 256M and osmem 172M (84 MB of MMZ) written: %s", fake_log);

    /* No totalmem, osmem already the mode's: totalmem is still written
     * (load_hisilicon would take 256 MB otherwise). */
    g_total[0] = 0;
    fake_clear_log();
    row = (chmode_row_t){ 4, HAL_FMT_720P, 0, HAL_FMT_NONE };
    CHECK(mgmt_mode_apply(&k_dvr, &row, "admin", err, sizeof err) == MGMT_OK, "applied: %s", err);
    CHECK(fake_ran("fw_setenv totalmem 256M") && !fake_ran("fw_setenv osmem") && !strcmp(g_total, "256M") &&
              !strcmp(g_osmem, "172M"), "totalmem written, osmem as it was: %s", fake_log);

    /* No totalmem and osmem's write fails: totalmem is unset again. */
    g_total[0] = 0;
    snprintf(g_setenv_fails_on, sizeof g_setenv_fails_on, "osmem");
    row = (chmode_row_t){ 4, HAL_FMT_960H, 0, HAL_FMT_NONE };
    CHECK(mgmt_mode_apply(&k_dvr, &row, "admin", err, sizeof err) == MGMT_EFAIL && strstr(err, "osmem"),
          "osmem refused: %s", err);
    CHECK(!g_total[0] && !strcmp(g_osmem, "172M"), "totalmem gone again (%s), osmem %s", g_total, g_osmem);
    config_get(c);
    CHECK(c->mode.analog == 4 && !strcmp(c->mode.analog_format, "720p") && !c->mode.ip, "the mode as it was");
    g_setenv_fails_on[0] = 0;

    /* Neither variable there and the save fails: both gone again. */
    g_total[0] = 0;
    g_osmem[0] = 0;
    char etc[300];
    snprintf(etc, sizeof etc, "%s/etc", fake_root);
    chmod(etc, 0555);
    int writable = access(etc, W_OK) == 0;      /* root writes anyway */
    if (!writable) {
        CHECK(mgmt_mode_apply(&k_dvr, &row, "admin", err, sizeof err) == MGMT_EFAIL && strstr(err, "not saved"),
              "not saved: %s", err);
        CHECK(!g_total[0] && !g_osmem[0], "totalmem and osmem unset again (%s, %s)", g_total, g_osmem);
    }
    chmod(etc, 0755);
    free(c);
    fake_handler("fw_printenv", NULL);
    fake_handler("fw_setenv", NULL);
    fake_done();
}
