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
#include <time.h>
#include <unistd.h>

#include "config_mode.h"
#include "nvr_budget.h"
#include "events.h"
#include "log.h"
#include "logs.h"
#include "mgmt.h"
#include "sys.h"
#include "vg_thread.h"

/* Bare names: under a test's root the runner takes that root's own
 * (sys_uboot_tool), never the host's. */
#define FW_PRINTENV "fw_printenv"
#define FW_SETENV   "fw_setenv"

static unsigned env_mb(const char *name)
{
    char out[64] = "";
    if (sys_run(out, sizeof out, 5, FW_PRINTENV, "-n", name, NULL) != 0) return 0;
    sys_trim(out);
    /* "256M", "64M"; Novatek's U-Boot keeps bytes in hex, "0x8200000" */
    char *e;
    unsigned long long v = strtoull(out, &e, 0);
    if (*e == 'G' || *e == 'g') v <<= 10;
    else if (*e == 'K' || *e == 'k') v >>= 10;
    else if (*e != 'M' && *e != 'm' && v >= 1u << 20) v >>= 20;        /* bytes */
    return (unsigned)v;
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
    vg_thread_name("mode-mem");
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

/* The trade as tell_mode (main.c) reads it: without a size there is none. */
static void trade(const char *res, const char *disp, int *play, nvr_res_t *rs, int *d)
{
    *rs = nvr_res_parse(res);
    *d = disp && *disp ? nvr_disp_parse(disp) : HAL_DISP_LIVE;
    if (*rs == NVR_RES_NONE || *d < 0) *d = HAL_DISP_LIVE;
    if (*rs == NVR_RES_NONE) *play = 0;
}

static int by_table(const hal_mode_budget_t *b, const hal_mem_budget_t *mb, const chmode_row_t *row)
{
    return b->split == HAL_SPLIT_NVR && mb && !row->analog;
}

int mgmt_mode_split(const hal_mode_budget_t *b, const hal_mem_budget_t *mb, const chmode_row_t *row, const char *res,
                    const char *disp, int play, unsigned total, const chmode_zero_t *z, unsigned cams_mb, unsigned *mmz,
                    unsigned *os, unsigned *want)
{
    if (!by_table(b, mb, row)) {
        int rc = chmode_split_zero(b, row, total, z, mmz, os);
        if (want) *want = *mmz;
        return rc;
    }
    nvr_res_t rs;
    int d;
    trade(res, disp, &play, &rs, &d);
    unsigned extra = cams_mb * 1024 + (z && d != HAL_DISP_NONE ? nvr_zero_kb(mb, z->w, z->h) : 0);
    return nvr_split(mb, total ? total : b->mem_mb, b->os_min_mb, chmode_row_channels(row), rs, d, play, extra, mmz, os,
                     want);
}

static int (*_Atomic g_cams)(nvr_cam_t *out, int max);

void mgmt_mode_cams_from(int (*fn)(nvr_cam_t *out, int max)) { atomic_store(&g_cams, fn); }

unsigned mgmt_mode_cams_mb(const hal_mode_budget_t *b, const hal_mem_budget_t *mb, const chmode_row_t *row,
                           const char *res, const char *disp, int play)
{
    int (*fn)(nvr_cam_t *, int) = atomic_load(&g_cams);
    if (!fn || !by_table(b, mb, row)) return 0;
    nvr_res_t rs;
    int d;
    trade(res, disp, &play, &rs, &d);
    nvr_cam_t cams[CHANNEL_MAX];
    int n = fn(cams, CHANNEL_MAX);
    return (nvr_cams_extra_kb(mb, cams, n, chmode_row_channels(row), rs, d, play) + 1023) / 1024;
}

int mgmt_mode_need(const hal_mode_budget_t *b, const hal_mem_budget_t *mb, const chmode_row_t *row,
                   const config_mode_t *m, const chmode_zero_t *z, unsigned cams_mb, mgmt_mode_need_t *out)
{
    memset(out, 0, sizeof *out);
    if (!by_table(b, mb, row) || !sys_managed()) return -1;
    unsigned total = 0;
    mgmt_mode_mem_known(&total, NULL);
    if (mgmt_mode_split(b, mb, row, m->max_res, m->display, m->play_n, total, z, cams_mb, &out->mmz_mb, &out->os_mb,
                        &out->need_mb) < 0)
        return -1;
    out->now_mb = mb->video_kb / 1024;
    unsigned step = b->mmz_step_mb ? b->mmz_step_mb : 1;
    out->is_short = out->need_mb >= out->now_mb + step;
    out->helps = out->is_short && out->mmz_mb >= out->now_mb + step;
    return 0;
}

const hal_mem_budget_t *mgmt_mode_mem_budget(const hal_mode_budget_t *b, const hal_mem_budget_t *mb,
                                             hal_mem_budget_t *tmp)
{
    if (!mb || b->split != HAL_SPLIT_NVR || !sys_managed()) return mb;
    unsigned total = 0;
    mgmt_mode_mem_known(&total, NULL);
    if (!total) total = b->mem_mb;
    if (total <= b->os_min_mb) return mb;
    *tmp = *mb;
    tmp->video_kb = (total - b->os_min_mb) * 1024;
    return tmp;
}

int mgmt_mode_preview(const hal_mode_budget_t *b, const chmode_row_t *row, chmode_plan_t *plan, unsigned *mmz_mb,
                      unsigned *os_mb, char *err, size_t cap)
{
    return mgmt_mode_preview_nvr(b, NULL, row, NULL, NULL, 0, plan, mmz_mb, os_mb, err, cap);
}

int mgmt_mode_preview_nvr(const hal_mode_budget_t *b, const hal_mem_budget_t *mb, const chmode_row_t *row,
                          const char *max_res, const char *display, int play, chmode_plan_t *plan, unsigned *mmz_mb,
                          unsigned *os_mb, char *err, size_t cap)
{
    unsigned total = 0;
    chmode_row_t cur;
    /* Checked against the board's RAM (totalmem), not the platform's guess
     * at it: a 256 MB Hi3520DV300 runs rows its 128 MB guess would not. */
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
    const char *res = max_res ? max_res : c->mode.max_res, *disp = display ? display : c->mode.display;
    if (play <= 0) play = c->mode.play_n;
    mgmt_mode_split(b, mb, row, res, disp, play, total, zero_stream_wanted(&z) ? &z : NULL,
                    mgmt_mode_cams_mb(b, mb, row, res, disp, play), &mmz, &os, NULL);
    if (mmz_mb) *mmz_mb = b->split ? mmz : 0;
    if (os_mb) *os_mb = b->split && sys_managed() ? os : 0;
    free(c);
    return rc;
}

static int set_env_mb(const char *name, unsigned mb, char *err, size_t cap)
{
    char v[24], out[256] = "";
    snprintf(v, sizeof v, "%uM", mb);
    if (sys_run(out, sizeof out, 10, FW_SETENV, name, v, NULL) != 0) {
        sys_trim(out);
        snprintf(err, cap, "fw_setenv %s %s failed: %.180s", name, v, out);
        return -1;
    }
    return 0;
}

static void env_str(const char *name, char *out, size_t cap);

/* osmem in the form the board's environment has it: Novatek's U-Boot
 * keeps it in bytes, in hex (osmem=0x8200000), and puts it on the
 * command line as it is; the others in megabytes (osmem=96M). */
static int set_osmem(unsigned mb, char *err, size_t cap)
{
    char cur[32];
    env_str("osmem", cur, sizeof cur);
    if (cur[0] != '0' || (cur[1] != 'x' && cur[1] != 'X')) return set_env_mb("osmem", mb, err, cap);
    char v[24], out[256] = "";
    snprintf(v, sizeof v, "0x%llx", (unsigned long long)mb << 20);
    if (sys_run(out, sizeof out, 10, FW_SETENV, "osmem", v, NULL) != 0) {
        sys_trim(out);
        snprintf(err, cap, "fw_setenv osmem %s failed: %.180s", v, out);
        return -1;
    }
    return 0;
}

/* `name` back as it was before this apply: `mb`, or gone (0: it was not
 * there). What fails is logged and added to `err`: the next boot may not
 * use the split the mode in force was worked out on. */
static void env_back(const char *name, unsigned mb, char *err, size_t cap)
{
    char out[256] = "", e[240] = "";
    int rc = !mb                     ? sys_run(out, sizeof out, 10, FW_SETENV, name, NULL)
             : !strcmp(name, "osmem") ? set_osmem(mb, e, sizeof e)
                                      : set_env_mb(name, mb, e, sizeof e);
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
    if (sys_run(out, cap, 5, FW_PRINTENV, "-n", name, NULL) != 0) out[0] = 0;
    sys_trim(out);
}

int mgmt_mode_apply(const hal_mode_budget_t *b, const chmode_row_t *row, const char *who, char *err, size_t cap)
{
    return mgmt_mode_apply_nvr(b, NULL, row, NULL, NULL, who, err, cap);
}

int mgmt_mode_check_nvr(const hal_mem_budget_t *mb, const chmode_row_t *row, const char *max_res, const char *display,
                        const char *cur_res, const char *cur_disp, char *err, size_t cap)
{
    return mgmt_mode_check_nvr_play(mb, row, max_res, display, 0, cur_res, cur_disp, 0, err, cap);
}

int mgmt_mode_check_nvr_play(const hal_mem_budget_t *mb, const chmode_row_t *row, const char *max_res,
                             const char *display, int play, const char *cur_res, const char *cur_disp, int cur_play,
                             char *err, size_t cap)
{
    int play_n = play > 0 ? play : cur_play > 0 ? cur_play : 0;
    if (play < 0 || play_n > CHANNEL_MAX) {
        snprintf(err, cap, "no playback of %d (1 to %d)", play < 0 ? play : play_n, CHANNEL_MAX);
        return -1;
    }
    /* a DVR row, or a board with nothing to trade, keeps no trade: one
     * saved before is dropped, not kept, and refuses none asked for here */
    if (row->analog || !mb) {
        if (!max_res) cur_res = "";
        if (!display) cur_disp = "live";
    }
    const char *res_key = max_res ? max_res : cur_res, *disp_key = display ? display : cur_disp;
    nvr_res_t res = nvr_res_parse(res_key);
    if (res_key && *res_key && res == NVR_RES_NONE) {
        snprintf(err, cap, "no picture size %.12s (2mp, 4mp, 5mp, 8mp, 12mp)", res_key);
        return -1;
    }
    int disp = disp_key && *disp_key ? nvr_disp_parse(disp_key) : HAL_DISP_LIVE;
    if (disp < 0) {
        snprintf(err, cap, "no local display %.12s (live, menus, none)", disp_key);
        return -1;
    }
    if ((res != NVR_RES_NONE || disp != HAL_DISP_LIVE) && row->analog) {
        snprintf(err, cap, "a DVR's analog inputs are not traded for analytics: picture size and local display "
                           "are an NVR's");
        return -1;
    }
    /* a board whose decoders and analytics share no memory the Mode lays
     * out has nothing to trade: a size or display saved would only cap its
     * pictures, or lose its screen */
    if (!mb && (res != NVR_RES_NONE || disp != HAL_DISP_LIVE)) {
        snprintf(err, cap, "this recorder does not trade its video memory: no picture size or local display to choose");
        return -1;
    }
    /* no size chosen: the platform's own layout, nothing traded */
    if (res == NVR_RES_NONE && disp != HAL_DISP_LIVE) {
        snprintf(err, cap, "the local display is chosen with a max resolution (2mp, 4mp, 5mp, 8mp, 12mp)");
        return -1;
    }
    if (!mb || res == NVR_RES_NONE) return 0;
    {
        nvr_res_t cls[NVR_RES_N];
        int n = nvr_classes(mb, cls, NVR_RES_N), ok = 0;
        for (int i = 0; i < n; ++i) ok |= cls[i] == res;
        if (!ok) {
            snprintf(err, cap, "the decoder does not take %s pictures (at most %ux%u)", nvr_res_name(res), mb->max_w,
                     mb->max_h);
            return -1;
        }
    }
    nvr_row_t r;
    /* never more than the row's channels: a smaller row plays all of them */
    if (play_n > chmode_row_channels(row)) play_n = chmode_row_channels(row);
    nvr_row_play(mb, NULL, chmode_row_channels(row), res, disp, play_n, &r);
    if (!r.fits) {
        snprintf(err, cap, "%s", r.why);
        return -1;
    }
    return 0;
}

int mgmt_mode_apply_nvr(const hal_mode_budget_t *b, const hal_mem_budget_t *mb, const chmode_row_t *row,
                        const char *max_res, const char *display, const char *who, char *err, size_t cap)
{
    return mgmt_mode_apply_nvr_play(b, mb, row, max_res, display, 0, who, err, cap);
}

int mgmt_mode_apply_nvr_play(const hal_mode_budget_t *b, const hal_mem_budget_t *mb, const chmode_row_t *row,
                             const char *max_res, const char *display, int play, const char *who, char *err,
                             size_t cap)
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
    if (chmode_check(b, row, total, CHANNEL_MAX, err, cap) < 0 ||
        mgmt_mode_check_nvr_play(mb, row, max_res, display, play, c->mode.max_res, c->mode.display, c->mode.play_n,
                                 err, cap) < 0 ||
        config_mode_plan(c, &cur, row, &plan) < 0 || config_mode_apply(c, row, &plan) < 0) {
        if (!err[0]) snprintf(err, cap, "the cameras cannot be placed");
        free(c);
        return MGMT_EINVAL;
    }
    /* the trade changes the video memory's layout, which only a boot makes */
    int traded = (max_res && strcmp(max_res, c->mode.max_res)) ||
                 (display && strcmp(display, c->mode.display[0] ? c->mode.display : "live"));
    if (max_res) snprintf(c->mode.max_res, sizeof c->mode.max_res, "%s", max_res);
    if (display) snprintf(c->mode.display, sizeof c->mode.display, "%s", display);
    if (play > 0) {
        if (play > chmode_row_channels(row)) play = chmode_row_channels(row);
        traded |= play != c->mode.play_n;
        c->mode.play_n = play;
    }
    if (row->analog || !mb) {
        c->mode.max_res[0] = 0;
        snprintf(c->mode.display, sizeof c->mode.display, "live");
    }
    /* what the cameras connected now ask beyond the row's: kept with the
     * mode, so that the check at start asks for this same split */
    c->mode.cams_mb = (int)mgmt_mode_cams_mb(b, mb, row, c->mode.max_res, c->mode.display, c->mode.play_n);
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
        /* c has the trade asked for already */
        if (mgmt_mode_split(b, mb, row, c->mode.max_res, c->mode.display, c->mode.play_n, total,
                            zero_stream_wanted(&z) ? &z : NULL, (unsigned)c->mode.cams_mb, &mmz, &os, NULL) < 0) {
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
            /* bootargs pin the kernel's mem= (a vendor U-Boot's, set by
             * hand): the split in force stays, and a mode that fits it
             * runs on it (a 256 MB AHB7004T-MH-V2 at mem=96M has 160 MB of
             * media memory for 8x1080N's 144). */
            char cmdline[2048] = "";
            if (sys_read("/proc/cmdline", cmdline, sizeof cmdline) < 0) cmdline[0] = 0;
            unsigned pin = (unsigned)(chmode_cmdline_mem_kb(cmdline) >> 10);
            unsigned tot = total ? total : b->mem_mb;
            if (pin && pin < tot && tot - pin >= mmz && pin >= b->os_min_mb) {
                set_os = 0;
                os = pin;
            } else {
                snprintf(err, cap, "%s: the new memory split (osmem %uM) would not take effect; nothing changed", bwhy,
                         os);
                free(c);
                return MGMT_EFAIL;
            }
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
    char c_res[sizeof c->mode.max_res], c_disp[sizeof c->mode.display];
    snprintf(c_res, sizeof c_res, "%s", c->mode.max_res);
    snprintf(c_disp, sizeof c_disp, "%s", c->mode.display[0] ? c->mode.display : "live");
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
    oplog_pushf(who, "system", "mode", "%s%s%s%s%s", id, c_res[0] ? ", max resolution " : "", c_res,
                strcmp(c_disp, "live") ? ", local display " : "", strcmp(c_disp, "live") ? c_disp : "");
    if (set_os || set_total) oplog_pushf(who, "system", "mode", "%s: memory split changed", id);
    if (!managed) {
        snprintf(err, cap, traded ? "saved; vigild does not reboot this system: reboot it for the new video memory "
                                    "layout (a vigild started again keeps the boot's)"
                                  : "saved; vigild does not reboot this system: restart vigild for the new channels");
        return MGMT_OK;
    }
    if (set_os) vg_log("osmem %uM (was %uM), media memory %u MB: rebooting", os, was_os, mmz);
    if (mgmt_power_request(MGMT_POWER_REBOOT) != MGMT_OK) {
        snprintf(err, cap, "saved, but the reboot was refused");
        return MGMT_EFAIL;
    }
    return MGMT_OK;
}

/* ---- the split set at start (mgmt.h: mgmt_mode_auto) ----------------------------------- */

#define AUTO_MARK "vigil_split"

static pthread_mutex_t g_auto_lock = PTHREAD_MUTEX_INITIALIZER;
static mgmt_auto_t     g_auto;
static struct timespec g_auto_at;           /* when it was written (REBOOTING) */
static int             g_auto_due_told, g_auto_notice_told;

const char *mgmt_auto_state_key(mgmt_auto_state_t s)
{
    static const char *const k[] = { NULL, "off", "checking", "fits", "set_at_start", "rebooting", "not_taken",
                                     "failed" };
    return (unsigned)s < sizeof k / sizeof k[0] ? k[s] : NULL;
}

static void auto_keep(const mgmt_auto_t *a)
{
    pthread_mutex_lock(&g_auto_lock);
    g_auto = *a;
    if (a->state == MGMT_AUTO_REBOOTING) {
        clock_gettime(CLOCK_MONOTONIC, &g_auto_at);
        g_auto_due_told = g_auto_notice_told = 0;
    }
    pthread_mutex_unlock(&g_auto_lock);
}

void mgmt_mode_auto_status(mgmt_auto_t *out)
{
    pthread_mutex_lock(&g_auto_lock);
    *out = g_auto;
    pthread_mutex_unlock(&g_auto_lock);
}

int mgmt_mode_auto_due(void)
{
    int due = 0;
    pthread_mutex_lock(&g_auto_lock);
    if (g_auto.state == MGMT_AUTO_REBOOTING && !g_auto_due_told) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        due = now.tv_sec - g_auto_at.tv_sec >= MGMT_AUTO_DELAY_S;
        g_auto_due_told = due;
    }
    pthread_mutex_unlock(&g_auto_lock);
    return due;
}

int mgmt_mode_auto_notice(char *mode, size_t cap)
{
    int n = 0;
    pthread_mutex_lock(&g_auto_lock);
    if (g_auto.state == MGMT_AUTO_REBOOTING && !g_auto_notice_told) {
        g_auto_notice_told = n = 1;
        snprintf(mode, cap, "%s", g_auto.mode);
    }
    pthread_mutex_unlock(&g_auto_lock);
    return n;
}

static mgmt_auto_state_t auto_end(mgmt_auto_t *a, mgmt_auto_state_t st, mgmt_auto_t *out)
{
    a->state = st;
    auto_keep(a);
    if (out) *out = *a;
    return st;
}

mgmt_auto_state_t mgmt_mode_auto(const hal_mode_budget_t *b, const hal_mem_budget_t *mb, int enabled,
                                 mgmt_auto_t *out)
{
    mgmt_auto_t a = { .state = MGMT_AUTO_NONE };
    /* A platform that does not split its memory per mode (b->split 0)
     * still boots Linux with mem=${osmem} where it has a least share
     * (os_min_mb): only a share below that is set, to b->os_mb (else the
     * least), so that vigild can run at all. */
    int fixed = !b->split || (b->split == HAL_SPLIT_NVR && !mb);
    if (!sys_managed() || (fixed && !b->os_min_mb)) return auto_end(&a, MGMT_AUTO_NONE, out);
    if (!enabled) return auto_end(&a, MGMT_AUTO_OFF, out);
    a.state = MGMT_AUTO_CHECKING;
    auto_keep(&a);

    unsigned total = 0, env_os = 0;
    mgmt_mode_mem(&total, &env_os);
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) {
        snprintf(a.msg, sizeof a.msg, "out of memory");
        return auto_end(&a, MGMT_AUTO_FAILED, out);
    }
    config_get(c);
    chmode_row_t cur;
    config_mode_row(c, b, total, &cur, NULL, 0);
    const config_mode_t now = c->mode;
    free(c);
    chmode_row_name(&cur, a.mode, sizeof a.mode);
    unsigned mmz = 0, os = 0, ram = total ? total : b->mem_mb;

    /* The split in force is the boot's: the kernel's mem= (osmem may have
     * been changed since, by hand or by a mode applied without its
     * reboot). */
    char cmdline[2048] = "";
    if (sys_read("/proc/cmdline", cmdline, sizeof cmdline) < 0) cmdline[0] = 0;
    unsigned long long now_kb = chmode_cmdline_mem_kb(cmdline);
    a.now_linux_mb = (unsigned)((now_kb + 512) / 1024);

    char mark[64];
    env_str(AUTO_MARK, mark, sizeof mark);
    unsigned m_os = 0, m_total = 0;
    if (mark[0] && chmode_auto_marker_parse(mark, &m_os, &m_total) < 0) m_os = m_total = 0;

    if (fixed) {
        os = b->os_mb ? b->os_mb : b->os_min_mb;
        if (!now_kb || now_kb >= (unsigned long long)b->os_min_mb << 10) {
            /* the split in force, and whether it is the one set at a start */
            int ours = m_os == os && m_total == ram &&
                       chmode_auto_split(os, ram, now_kb, 0, 0, b->mmz_step_mb) == CHMODE_AUTO_FITS;
            if (now_kb) {
                a.linux_mb = a.now_linux_mb;
                a.media_mb = ram > a.now_linux_mb ? ram - a.now_linux_mb : 0;
            }
            snprintf(a.msg, sizeof a.msg, now_kb ? "Linux %u MB, at least the %u MB vigild runs in%s"
                                                 : "no mem= on the kernel's command line (Linux %u MB set elsewhere; "
                                                   "vigild needs %u MB)%s",
                     a.now_linux_mb, b->os_min_mb, ours ? "; set at first start" : "");
            vg_log("memory split: %s", a.msg);
            return auto_end(&a, ours ? MGMT_AUTO_DONE : MGMT_AUTO_FITS, out);
        }
        if (!ram || os + 16 > ram) {
            snprintf(a.msg, sizeof a.msg, "Linux %u MB is less than the %u MB vigild runs in, and %u MB of RAM "
                     "leaves no room to set more", a.now_linux_mb, b->os_min_mb, ram);
            vg_log("memory split: %s", a.msg);
            return auto_end(&a, MGMT_AUTO_FAILED, out);
        }
        mmz = ram - os;
    } else {
        chmode_zero_t z;
        if (mgmt_mode_split(b, mb, &cur, now.max_res, now.display, now.play_n, total,
                            zero_stream_wanted(&z) ? &z : NULL, (unsigned)now.cams_mb, &mmz, &os, NULL) < 0) {
            snprintf(a.msg, sizeof a.msg, "%u MB of RAM leaves Linux too little for mode %s", ram, a.mode);
            vg_log("memory split: %s", a.msg);
            return auto_end(&a, MGMT_AUTO_FAILED, out);
        }
    }
    a.linux_mb = os;
    a.media_mb = mmz;

    chmode_auto_t d = chmode_auto_split(os, ram, now_kb, m_os, m_total, b->mmz_step_mb);
    /* below the least: never "fits"; set once, then stuck if U-Boot does
     * not pass it on */
    if (fixed && d == CHMODE_AUTO_FITS)
        d = m_os == os && m_total == ram ? CHMODE_AUTO_STUCK : CHMODE_AUTO_SET;
    if (d == CHMODE_AUTO_FITS) {
        int ours = m_os == os && m_total == ram;
        snprintf(a.msg, sizeof a.msg, "Linux %u MB, video %u MB, as mode %s needs%s", a.now_linux_mb,
                 ram > a.now_linux_mb ? ram - a.now_linux_mb : 0, a.mode, ours ? "; set at first start" : "");
        vg_log("memory split: %s", a.msg);
        return auto_end(&a, ours ? MGMT_AUTO_DONE : MGMT_AUTO_FITS, out);
    }
    if (d == CHMODE_AUTO_STUCK) {
        snprintf(a.msg, sizeof a.msg,
                 "osmem %uM was set for mode %s at a start before, and the kernel still boots with %s%uM: U-Boot "
                 "does not pass osmem on; running with the split in force, not rebooting again",
                 os, a.mode, now_kb ? "mem=" : "no mem=, ", a.now_linux_mb);
        vg_log("memory split: %s", a.msg);
        return auto_end(&a, MGMT_AUTO_STUCK, out);
    }

    /* Set it: only where it can be written and would take effect. */
    if (!sys_have("fw_setenv") || !sys_have("fw_printenv")) {
        snprintf(a.msg, sizeof a.msg, "mode %s needs osmem %uM (in force: %uM), but there is no fw_setenv", a.mode,
                 os, a.now_linux_mb);
        vg_log("memory split: %s", a.msg);
        return auto_end(&a, MGMT_AUTO_FAILED, out);
    }
    char boot[512], why[160];
    env_str("bootargs", boot, sizeof boot);
    if (!mgmt_mode_bootargs_ok(boot, why, sizeof why)) {
        snprintf(a.msg, sizeof a.msg, "%.140s: osmem %uM for mode %.40s would not take effect; not set", why, os, a.mode);
        vg_log("memory split: %s", a.msg);
        return auto_end(&a, MGMT_AUTO_FAILED, out);
    }
    char err[240] = "";
    if (!total && set_env_mb("totalmem", b->mem_mb, err, sizeof err) < 0) goto failed;
    if (env_os != os && set_osmem(os, err, sizeof err) < 0) goto failed;
    /* The marker last: without it the next start checks again rather than
     * taking a split that was never written for one that was. */
    char v[32], o[256] = "";
    snprintf(v, sizeof v, "%uM/%uM", os, ram);
    if (sys_run(o, sizeof o, 10, FW_SETENV, AUTO_MARK, v, NULL) != 0) {
        sys_trim(o);
        snprintf(err, sizeof err, "fw_setenv %s %s failed: %.160s", AUTO_MARK, v, o);
        goto failed;
    }
    snprintf(a.msg, sizeof a.msg, "Setting up memory for mode %s: restarting (Linux %u MB, was %u MB; video %u MB)",
             a.mode, os, a.now_linux_mb, mmz);
    vg_log("memory split: %s", a.msg);
    oplog_pushf(NULL, "system", "mode", "%s: memory split set at start, osmem %uM", a.mode, os);
    events_push(0, "Setting up memory for mode %s: restarting", a.mode);
    return auto_end(&a, MGMT_AUTO_REBOOTING, out);
failed:
    snprintf(a.msg, sizeof a.msg, "mode %.40s needs osmem %uM: %.150s; not rebooting", a.mode, os, err);
    vg_log("memory split: %s", a.msg);
    return auto_end(&a, MGMT_AUTO_FAILED, out);
}

typedef struct {
    hal_mode_budget_t b;
    const hal_mem_budget_t *mb;
    int enabled;
} auto_arg_t;

static void *auto_main(void *arg)
{
    vg_thread_name("mode-auto");
    auto_arg_t *x = arg;
    mgmt_mode_auto(&x->b, x->mb, x->enabled, NULL);
    free(x);
    return NULL;
}

void mgmt_mode_auto_start(const hal_mode_budget_t *b, const hal_mem_budget_t *mb, int enabled)
{
    auto_arg_t *x = malloc(sizeof *x);
    if (!x) return;
    x->b = *b;
    x->mb = mb;
    x->enabled = enabled;
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &at, auto_main, x) != 0) {
        vg_log("memory split: cannot start its check");
        free(x);
    }
    pthread_attr_destroy(&at);
}
