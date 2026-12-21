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
#include "config_mode.h"
#include "logs.h"
#include "mgmt.h"
#include "nvr_fixtures.h"
#include "sys.h"
#include "sys_fake.h"

void test_sys_mode(void);

static char g_osmem[16] = "64M";
static char g_total[16] = "256M";
static char g_bootargs[256] = "mem=${osmem} console=ttyAMA0,115200 panic=20 root=/dev/mtdblock3 rootfstype=squashfs";
static char g_mark[32];                /* vigil_split */
static int  g_setenv_fails;
static char g_setenv_fails_on[16];      /* only this variable's write fails */

static int f_printenv(const char *const *argv, char *out, size_t cap)
{
    const char *name = argv[1] && !strcmp(argv[1], "-n") ? argv[2] : argv[1];
    if (name && !strcmp(name, "totalmem") && g_total[0]) return snprintf(out, cap, "%s\n", g_total), 0;
    if (name && !strcmp(name, "osmem") && g_osmem[0]) return snprintf(out, cap, "%s\n", g_osmem), 0;
    if (name && !strcmp(name, "bootargs") && g_bootargs[0]) return snprintf(out, cap, "%s\n", g_bootargs), 0;
    if (name && !strcmp(name, "vigil_split") && g_mark[0]) return snprintf(out, cap, "%s\n", g_mark), 0;
    return snprintf(out, cap, "## Error: \"%s\" not defined\n", name ? name : ""), 1;
}

static int f_setenv(const char *const *argv, char *out, size_t cap)
{
    if (g_setenv_fails || (argv[1] && g_setenv_fails_on[0] && !strcmp(argv[1], g_setenv_fails_on)))
        return snprintf(out, cap, "Cannot access MTD device\n"), 1;
    /* fw_setenv NAME alone unsets it. */
    if (argv[1] && !strcmp(argv[1], "osmem")) snprintf(g_osmem, sizeof g_osmem, "%s", argv[2] ? argv[2] : "");
    if (argv[1] && !strcmp(argv[1], "totalmem")) snprintf(g_total, sizeof g_total, "%s", argv[2] ? argv[2] : "");
    if (argv[1] && !strcmp(argv[1], "vigil_split")) snprintf(g_mark, sizeof g_mark, "%s", argv[2] ? argv[2] : "");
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
    if (m->analog == 4 && m->ip == 2 && m->afmt == HAL_FMT_720P) return 116664;
    if (m->analog == 4 && m->ip == 2 && m->afmt == HAL_FMT_960H) return 95212;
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

/* The split set at start (mgmt_mode_auto), on the mode the tests above
 * left in force: set and marked, then left alone once in force or within
 * the rounding; marked and not in force, never set again; never written
 * without fw_setenv, nor rebooted for after a write that failed. */
static void test_auto(const hal_mode_budget_t *b)
{
    mgmt_auto_t a;
    unsigned want_mmz = 0, want_os = 0;
    vigil_config_t *c = malloc(sizeof *c);
    config_get(c);
    chmode_row_t r;
    config_mode_row(c, b, 256, &r, NULL, 0);
    free(c);
    char name[48];
    chmode_row_name(&r, name, sizeof name);
    chmode_split(b, &r, 256, &want_mmz, &want_os);
    char want_env[16], want_mark[32], cmd[128];
    snprintf(want_env, sizeof want_env, "%uM", want_os);
    snprintf(want_mark, sizeof want_mark, "%uM/256M", want_os);
    snprintf(g_total, sizeof g_total, "256M");
    snprintf(g_osmem, sizeof g_osmem, "32M");
    g_mark[0] = 0;
    fake_file("/proc/cmdline", "mem=32M console=ttyAMA0,115200 panic=20\n");

    /* Not here: no split and no least share said, or switched off. */
    hal_mode_budget_t nosplit = *b;
    nosplit.split = 0;
    nosplit.os_min_mb = 0;
    CHECK(mgmt_mode_auto(&nosplit, 1, &a) == MGMT_AUTO_NONE && !mgmt_auto_state_key(a.state), "no split: nothing");
    CHECK(mgmt_mode_auto(b, 0, &a) == MGMT_AUTO_OFF && !strcmp(mgmt_auto_state_key(a.state), "off"), "off");

    /* Needs a change: osmem and the marker written, a reboot asked of the caller. */
    fake_clear_log();
    CHECK(mgmt_mode_auto(b, 1, &a) == MGMT_AUTO_REBOOTING && a.linux_mb == want_os && a.media_mb == want_mmz &&
              a.now_linux_mb == 32 && !strcmp(a.mode, name),
          "osmem=32M: set (%d, %u/%u, %s: %s)", a.state, a.linux_mb, a.media_mb, a.mode, a.msg);
    CHECK(!strcmp(g_osmem, want_env) && !strcmp(g_mark, want_mark), "osmem %s, marker %s", g_osmem, g_mark);
    char mode[48] = "";
    CHECK(mgmt_mode_auto_notice(mode, sizeof mode) == 1 && !strcmp(mode, name) &&
              mgmt_mode_auto_notice(mode, sizeof mode) == 0, "the notice, once");
    CHECK(mgmt_mode_auto_due() == 0, "the reboot waits for the notice");

    /* After the reboot: in force, marked. */
    snprintf(cmd, sizeof cmd, "console=ttyAMA0 mem=%uM\n", want_os);
    fake_file("/proc/cmdline", cmd);
    fake_clear_log();
    CHECK(mgmt_mode_auto(b, 1, &a) == MGMT_AUTO_DONE && !strcmp(mgmt_auto_state_key(a.state), "set_at_start") &&
              strstr(a.msg, "set at first start"), "in force, set at start: %s", a.msg);
    CHECK(!fake_ran("fw_setenv"), "nothing written: %s", fake_log);

    /* Within rounding (1 MB, no step): left alone; the marker gone, it just fits. */
    snprintf(cmd, sizeof cmd, "mem=%uK\n", want_os * 1024 + 700);
    fake_file("/proc/cmdline", cmd);
    g_mark[0] = 0;
    CHECK(mgmt_mode_auto(b, 1, &a) == MGMT_AUTO_FITS && !fake_ran("fw_setenv"), "within 1 MB: fits");

    /* Marked for this target, and U-Boot did not take it: no second reboot. */
    snprintf(g_mark, sizeof g_mark, "%s", want_mark);
    fake_file("/proc/cmdline", "mem=32M\n");
    fake_clear_log();
    CHECK(mgmt_mode_auto(b, 1, &a) == MGMT_AUTO_STUCK && strstr(a.msg, "not rebooting again"), "stuck: %s", a.msg);
    CHECK(!fake_ran("fw_setenv"), "nothing written");

    /* Marked for another split (a mode applied since): set again. */
    snprintf(g_mark, sizeof g_mark, "100M/256M");
    CHECK(mgmt_mode_auto(b, 1, &a) == MGMT_AUTO_REBOOTING && !strcmp(g_mark, want_mark), "another target: set");

    /* fw_setenv fails, or is not there: no reboot. */
    g_mark[0] = 0;
    snprintf(g_osmem, sizeof g_osmem, "32M");
    g_setenv_fails = 1;
    CHECK(mgmt_mode_auto(b, 1, &a) == MGMT_AUTO_FAILED && strstr(a.msg, "not rebooting"), "fw_setenv fails: %s", a.msg);
    CHECK(mgmt_mode_auto_notice(mode, sizeof mode) == 0 && mgmt_mode_auto_due() == 0, "no notice, no reboot");
    g_setenv_fails = 0;
    /* The marker's write fails: no reboot (the next start checks again). */
    snprintf(g_setenv_fails_on, sizeof g_setenv_fails_on, "vigil_split");
    CHECK(mgmt_mode_auto(b, 1, &a) == MGMT_AUTO_FAILED && !g_mark[0], "the marker not written: %s", a.msg);
    g_setenv_fails_on[0] = 0;
    fake_have("fw_setenv", 0);
    fake_clear_log();
    CHECK(mgmt_mode_auto(b, 1, &a) == MGMT_AUTO_FAILED && strstr(a.msg, "no fw_setenv") && !fake_ran("fw_setenv"),
          "no fw_setenv: %s", a.msg);
    fake_have("fw_setenv", 1);

    /* A fixed mem= in bootargs: it would not take effect, nothing written. */
    snprintf(g_osmem, sizeof g_osmem, "32M");
    snprintf(g_bootargs, sizeof g_bootargs, "mem=32M console=ttyAMA0,115200");
    fake_clear_log();
    CHECK(mgmt_mode_auto(b, 1, &a) == MGMT_AUTO_FAILED && strstr(a.msg, "would not take effect") &&
              !fake_ran("fw_setenv"), "bootargs mem=32M: %s", a.msg);
    snprintf(g_bootargs, sizeof g_bootargs, "mem=${osmem} console=ttyAMA0,115200");
}

/* A platform that does not split per mode (Novatek, Xiongmai, the
 * HiSilicon NVRs) but boots Linux with mem=${osmem}: only a share below
 * the least vigild runs in is set, to the platform's (or the least),
 * marked as the split per mode is; never twice for the same target.
 * Novatek's osmem in hex bytes stays hex. */
static void test_auto_fixed(void)
{
    static const hal_mode_budget_t fixed = { .ip_max = 16, .channels_max = 16, .mem_mb = 256, .os_min_mb = 64,
                                             .os_mb = 145 };
    mgmt_auto_t a;
    snprintf(g_total, sizeof g_total, "256M");
    snprintf(g_osmem, sizeof g_osmem, "32M");
    snprintf(g_bootargs, sizeof g_bootargs, "mem=${osmem} console=ttyAMA0,115200");
    g_mark[0] = 0;
    fake_file("/proc/cmdline", "mem=32M console=ttyAMA0,115200 panic=20\n");
    CHECK(mgmt_mode_auto(&fixed, 1, &a) == MGMT_AUTO_REBOOTING && a.linux_mb == 145 && a.media_mb == 111 &&
              a.now_linux_mb == 32 && !strcmp(g_osmem, "145M") && !strcmp(g_mark, "145M/256M"),
          "fixed, mem=32M: set to the platform's 145M (%d %u %s %s: %s)", a.state, a.linux_mb, g_osmem, g_mark, a.msg);
    fake_file("/proc/cmdline", "mem=145M console=ttyAMA0\n");
    fake_clear_log();
    CHECK(mgmt_mode_auto(&fixed, 1, &a) == MGMT_AUTO_DONE && !strcmp(mgmt_auto_state_key(a.state), "set_at_start") &&
              a.linux_mb == 145 && a.media_mb == 111 && !fake_ran("fw_setenv"),
          "after the reboot: set at start, its sizes (%u/%u: %s)", a.linux_mb, a.media_mb, a.msg);
    /* A share set by hand, above the least though not the platform's: left. */
    fake_file("/proc/cmdline", "mem=100M\n");
    CHECK(mgmt_mode_auto(&fixed, 1, &a) == MGMT_AUTO_FITS && !fake_ran("fw_setenv"), "100M by hand: left alone");
    /* U-Boot ignored it: no second reboot. */
    fake_file("/proc/cmdline", "mem=32M\n");
    CHECK(mgmt_mode_auto(&fixed, 1, &a) == MGMT_AUTO_STUCK && !fake_ran("fw_setenv"), "stuck: %s", a.msg);
    /* Just under the least, within the step, and marked for it: U-Boot
     * did not take it; no reboot again. */
    hal_mode_budget_t stepped = fixed;
    stepped.os_mb = 0;
    stepped.mmz_step_mb = 8;
    snprintf(g_mark, sizeof g_mark, "64M/256M");
    fake_file("/proc/cmdline", "mem=60M\n");
    fake_clear_log();
    CHECK(mgmt_mode_auto(&stepped, 1, &a) == MGMT_AUTO_STUCK && !fake_ran("fw_setenv"),
          "under the least within the step, marked: stuck (%s)", a.msg);
    g_mark[0] = 0;
    CHECK(mgmt_mode_auto(&stepped, 1, &a) == MGMT_AUTO_REBOOTING && !strcmp(g_mark, "64M/256M"),
          "under the least within the step, unmarked: set (%s)", a.msg);
    fake_file("/proc/cmdline", "mem=32M\n");
    /* No least share given: os_min_mb alone, nothing; the least as the target. */
    hal_mode_budget_t least = fixed;
    least.os_mb = 0;
    g_mark[0] = 0;
    CHECK(mgmt_mode_auto(&least, 1, &a) == MGMT_AUTO_REBOOTING && !strcmp(g_osmem, "64M"), "the least: 64M (%s)",
          g_osmem);
    /* Novatek: osmem in hex bytes, mem= as it is. */
    g_mark[0] = 0;
    snprintf(g_total, sizeof g_total, "512M");
    snprintf(g_osmem, sizeof g_osmem, "0x2000000");
    g_bootargs[0] = 0;                          /* not defined: U-Boot's own */
    fake_file("/proc/cmdline", "mem=0x2000000 console=ttyS0\n");
    unsigned t = 0, o = 0;
    mgmt_mode_mem(&t, &o);
    CHECK(t == 512 && o == 32, "osmem 0x2000000 read as 32 MB (%u of %u)", o, t);
    hal_mode_budget_t nvt = fixed;
    nvt.os_min_mb = 130;
    nvt.os_mb = 0;
    CHECK(mgmt_mode_auto(&nvt, 1, &a) == MGMT_AUTO_REBOOTING && !strcmp(g_osmem, "0x8200000") &&
              !strcmp(g_mark, "130M/512M"), "hex: osmem 0x8200000 (%s, %s: %s)", g_osmem, g_mark, a.msg);
    fake_file("/proc/cmdline", "mem=0x8200000 console=ttyS0\n");
    CHECK(mgmt_mode_auto(&nvt, 1, &a) == MGMT_AUTO_DONE && a.linux_mb == 130 && a.media_mb == 382,
          "hex after the reboot: set at start (%u/%u: %s)", a.linux_mb, a.media_mb, a.msg);
    snprintf(g_bootargs, sizeof g_bootargs, "mem=${osmem} console=ttyAMA0,115200");
    snprintf(g_osmem, sizeof g_osmem, "64M");
    snprintf(g_total, sizeof g_total, "256M");
    g_mark[0] = 0;
}

/* The trade's checks (mgmt_mode_check_nvr): what Apply and a dry run refuse. */
static void test_check_nvr(void)
{
    static const hal_mem_budget_t mb = { .video_kb = 300 * 1024, .base_kb = 46296, .plane_kb = 40960, .gui_kb = 8160,
                                         .zero_kb = 12800, .dec = NVR_FX_NT_DEC, .main_decoders = 2,
                                         .max_w = 4096, .max_h = 4096 };
    chmode_row_t nvr = { 0, HAL_FMT_NONE, 16, HAL_FMT_NONE }, dvr = { 4, HAL_FMT_720P, 0, HAL_FMT_NONE };
    char err[200];
    CHECK(mgmt_mode_check_nvr(&mb, &nvr, "8mp", "menus", "", "live", err, sizeof err) == 0, "16 at 8MP, menus: %s", err);
    CHECK(mgmt_mode_check_nvr(NULL, &nvr, "8mp", NULL, "", "live", err, sizeof err) < 0 && strstr(err, "does not trade"),
          "no budget: a size refused (%s)", err);
    CHECK(mgmt_mode_check_nvr(NULL, &nvr, NULL, NULL, "", "live", err, sizeof err) == 0, "no budget, no trade: fine");
    CHECK(mgmt_mode_check_nvr(&mb, &nvr, "", "none", "", "live", err, sizeof err) < 0 && strstr(err, "max resolution"),
          "a display without a size: refused (%s)", err);
    CHECK(mgmt_mode_check_nvr(&mb, &dvr, NULL, NULL, "8mp", "menus", err, sizeof err) == 0,
          "a DVR row with a trade saved before: the trade dropped, not refused (%s)", err);
    CHECK(mgmt_mode_check_nvr(&mb, &dvr, "8mp", NULL, "", "live", err, sizeof err) < 0 && strstr(err, "DVR"),
          "a DVR row asked a size: refused (%s)", err);
    nvr.ip = 36;
    CHECK(mgmt_mode_check_nvr(&mb, &nvr, "8mp", "live", "", "live", err, sizeof err) < 0 && strstr(err, "MB of video memory, it has"),
          "36 x 8MP live in 300 MB: refused (%s)", err);
}

void test_sys_mode(void)
{
    test_check_nvr();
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
    /* 116664 KiB in whole MB: 114 MB, the rest of 256 Linux's. */
    CHECK(mmz == 114 && os == 142, "the split: %u MB media memory, osmem %u", mmz, os);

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
    CHECK(fake_ran("fw_setenv osmem 142M") && !strcmp(g_osmem, "142M"), "osmem set: %s", fake_log);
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

    /* A split the environment has already (960H at 4 + 2 IP: 93 MB,
     * osmem 163): osmem is not written, the mode is. */
    snprintf(g_osmem, sizeof g_osmem, "163M");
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

    /* A vendor's environment with a fixed mem= whose split leaves the mode
     * too little media memory: a new split is refused, nothing written,
     * nothing saved. */
    snprintf(g_bootargs, sizeof g_bootargs, "mem=230M console=ttyAMA0,115200");
    fake_file("/proc/cmdline", "mem=230M console=ttyAMA0,115200\n");
    snprintf(g_osmem, sizeof g_osmem, "230M");
    fake_clear_log();
    reboots = count_op("reboot");
    row = (chmode_row_t){ 0, HAL_FMT_NONE, 4, HAL_FMT_1080P };
    CHECK(mgmt_mode_apply(&k_dvr, &row, "admin", err, sizeof err) == MGMT_EFAIL && strstr(err, "mem=230M") &&
              strstr(err, "would not take effect"), "a split that would not take effect refused: %s", err);
    config_get(c);
    CHECK(!fake_ran("fw_setenv") && !strcmp(g_osmem, "230M") && !strcmp(c->mode.analog_format, "960h") &&
              count_op("reboot") == reboots, "nothing changed: %s", fake_log);

    /* The same fixed mem= at 64M: the split in force has room for the
     * mode, which runs on it, osmem untouched. */
    snprintf(g_bootargs, sizeof g_bootargs, "mem=64M console=ttyAMA0,115200");
    fake_file("/proc/cmdline", "mem=64M console=ttyAMA0,115200\n");
    snprintf(g_osmem, sizeof g_osmem, "64M");
    fake_clear_log();
    CHECK(mgmt_mode_apply(&k_dvr, &row, "admin", err, sizeof err) == MGMT_OK, "the pinned split fits: applied (%s)", err);
    config_get(c);
    CHECK(!fake_ran("fw_setenv osmem") && !strcmp(g_osmem, "64M") && c->mode.ip == 4 && !c->mode.analog,
          "on the split in force, osmem untouched: %s", fake_log);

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

    test_auto(&k_dvr);
    test_auto_fixed();
    fake_handler("fw_printenv", NULL);
    fake_handler("fw_setenv", NULL);
    fake_done();
}
