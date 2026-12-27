/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mgmt.h — the management pages' actions, for the API and the UI alike.
 *
 * Between the backends (sys_*.h: one change to the system each) and the
 * two front ends (src/api, src/app/ui_bridge.c) sits this layer, which
 * owns what spans time or the rest of vigild:
 *
 *   jobs      slow actions (restarting an interface, formatting a disk,
 *             a test mail, "sync now") run one at a time on a worker
 *             thread; each gets an id whose state the caller polls
 *             (queued, running, done, failed, with a message). A front
 *             end never blocks on one.
 *   timers    a thread for what happens by the clock: rolling back a
 *             network change nobody confirmed, NTP checks, DDNS updates,
 *             mounting the network shares, the alarm center's events
 *             and heartbeat, mails about trouble.
 *   vigild    recording is held off a disk before it is unmounted or
 *             formatted (channels_rec_hold); settings that live in
 *             vigil.yaml go through the configuration store as the API's
 *             PUT does; what happened goes to the event strip.
 *
 * Every function is thread-safe. Nothing changes the system unless
 * sys_managed() (OpenIPC firmware, or a test root); otherwise the
 * setters answer MGMT_EUNMANAGED.
 */
#ifndef MGMT_H
#define MGMT_H

#include <stddef.h>
#include <time.h>

#include "chmode.h"
#include "nas_up.h"
#include "config.h"
#include "nvr_budget.h"
#include "sys_alias.h"
#include "sys_disk.h"
#include "sys_fwup.h"
#include "sys_net.h"
#include "sys_raid.h"
#include "sys_scan.h"
#include "sys_smart.h"
#include "sys_time.h"

enum {
    MGMT_OK = 0,
    MGMT_EINVAL = -1,               /* bad input: `field` and `err` say which and why */
    MGMT_EUNMANAGED = -2,           /* not a system vigild manages */
    MGMT_EBUSY = -3,                /* another change of the same kind is under way */
    MGMT_EFAIL = -4,                /* `err` */
};

/* ---- jobs ------------------------------------------------------------------------- */

typedef enum { JOB_QUEUED, JOB_RUNNING, JOB_DONE, JOB_FAILED } mgmt_job_state_t;

typedef struct {
    int              id;
    char             kind[24];      /* "network", "format", "mount", "ntp-sync", ... */
    char             target[32];    /* the interface, the disk, ... */
    mgmt_job_state_t state;
    char             msg[256];
    time_t           started, finished;
} mgmt_job_t;

/* 0 and the job, -1 when it is no longer remembered (the last 16 are). */
int  mgmt_job(int id, mgmt_job_t *out);
const char *mgmt_job_state_name(mgmt_job_state_t s);

/* ---- life ------------------------------------------------------------------------- */

int  mgmt_start(void);
void mgmt_stop(void);

/* ---- network ----------------------------------------------------------------------- */

/* A network change that waits to be reached is undone after this long:
 * time enough to find the new address, open it and log in. */
#define MGMT_CONFIRM_SECS 120

/* Apply `cfg` (validated now: MGMT_EINVAL with field and err) as a job,
 * after a second, so that the answer to the request that asked for it
 * still goes out over the old address. With `confirm` the change is
 * undone unless vigild is reached at the interface's new address
 * (mgmt_net_reached), or mgmt_net_confirm comes, within
 * MGMT_CONFIRM_SECS; without it the change just stays. A VLAN's (eth0.10)
 * is never waited for: its port keeps its address. Returns the job id (> 0)
 * or an error. */
int mgmt_net_apply(const net_cfg_t *cfg, int confirm, char *field, size_t fcap, char *err, size_t cap);

/* The change waiting for a confirmation: 1 with its interface and the
 * seconds left, 0 when none. */
int mgmt_net_pending(char *ifname, size_t cap, int *secs_left);
int mgmt_net_confirm(void);         /* 0, or -1 when nothing waits */
/* A request came in on the recorder's own address `local`: from someone
 * logged in (`token` NULL), or with the token of the change that waits
 * (the link the page gives to the new address). Keeps that change when
 * `local` is what its interface has now. Returns 1 when it did. */
int mgmt_net_reached(const char *local, const char *token);
/* The token of the change just asked for with `confirm` (32 hex). */
void mgmt_net_token(char *out, size_t cap);

/* Remove the VLAN `ifname` (eth0.10) and its aliases: the job id, or an
 * error. A port cannot be removed. */
int mgmt_net_remove(const char *ifname, char *err, size_t cap);
/* For the tests: a shorter wait (and no pause before applying). */
void mgmt_set_confirm_secs(int secs);
/* For the tests: a share that is not mounted is tried again this often
 * (s; 0: the 60 s of NAS_RETRY). */
void mgmt_set_nas_retry(int secs);
int mgmt_net_revert(void);          /* undo now: the job id, or -1 */

/* Wi-Fi: store the network (and `profile` as wlandev when given) and
 * bring the interface up, loading the adapter's driver first when there
 * is no interface yet; a job. */
int mgmt_wifi_set(const char *ifname, const char *ssid, const char *password, const char *profile, char *err,
                  size_t cap);
/* LTE: wlandev = a modem profile; the firmware loads it at the next boot.
 * `err` gets the message either way. */
int mgmt_lte_profile(const char *profile, char *err, size_t cap);

/* ---- aliases and VNIC (mgmt_alias.c) ------------------------------------------------
 *
 * ip_aliases and network.vnic in vigil.yaml, applied by a job of the
 * timer's: when the settings change (a camera added anywhere, an alias
 * on a page), after a network change, and every few seconds, which puts
 * back what an interface lost (ifdown, a DHCP deconfig). VNIC's aliases
 * are written to ip_aliases (auto: true) by that job. */

typedef struct {
    char ifname[16];
    char address[20];               /* "a.b.c.d/p" */
    int  is_auto;                   /* VNIC's */
    int  applied;                   /* the interface has it (as of the last look) */
} mgmt_alias_t;

/* The aliases set (ip_aliases) and network.vnic: their number. */
int mgmt_aliases(int *vnic, mgmt_alias_t *out, int max);
/* An alias the user is adding, before it is saved: the address form, not
 * one of `list` (n), not an address an interface has. MGMT_OK, or
 * MGMT_EINVAL with a short reason. */
int mgmt_alias_check(const char *ifname, const char *cidr, const mgmt_alias_t *list, int n, char *err, size_t cap);
/* Save network.vnic and the user's aliases (`list`'s entries with
 * is_auto are skipped: VNIC's are kept as they are, all dropped when
 * `vnic` is 0), then apply them. MGMT_OK, or an error with `field`
 * ("aliases[1]") and `err`. */
int mgmt_aliases_set(int vnic, const mgmt_alias_t *list, int n, char *field, size_t fcap, char *err, size_t cap);
/* The addresses of `ifname` (NULL: every interface) as ip listed them at
 * the last look, VNIC's marked (is_auto): their number, -1 when not
 * looked yet (a system vigild does not manage). */
int mgmt_net_addrs(const char *ifname, net_addr_t *out, int max);
/* For the tests: how often the interfaces are looked at, and how long
 * after the start VNIC waits before adding one (the DHCP lease). */
void mgmt_alias_timing(int every_s, int settle_s);

/* mgmt.c's: the job, whether it is due (and taken), its end, and a look
 * now (after a network change); init and shutdown with mgmt_start/stop. */
int  mgmt_alias_job(char *msg, size_t cap);
int  mgmt_alias_due(time_t now, unsigned gen);
void mgmt_alias_done(void);
void mgmt_alias_kick(void);
void mgmt_alias_init(void);
void mgmt_alias_shutdown(void);

/* ---- time and name ----------------------------------------------------------------- */

typedef struct {
    time_t last_try, last_ok;       /* 0: never */
    char   result[160];             /* of the last try */
} mgmt_ntp_status_t;

void mgmt_ntp_status(mgmt_ntp_status_t *st);

/* The zone (one of tz_zones by `zone`, or "" and a POSIX `tz`), and the
 * clock when `set_clock`. */
int mgmt_time_set(const char *zone, const char *tz, int set_clock, time_t t, char *err, size_t cap);

/* NTP: the servers in /etc/ntp.conf, the firmware's ntpd started or
 * stopped, and time.ntp / time.ntp_interval saved in vigil.yaml. */
int mgmt_ntp_set(int enabled, char servers[][64], int n, int interval_min, char *err, size_t cap);

/* One-shot sync now, as a job. */
int mgmt_ntp_sync(void);

int mgmt_hostname_set(const char *name, char *err, size_t cap);

/* ---- reboot and shutdown ----------------------------------------------------------- */

/* MGMT_POWER_FACTORY: OpenIPC's factory reset (firstboot: the overlay
 * erased, every setting of the system gone) and a reboot; recordings on
 * the disks are not touched. */
typedef enum { MGMT_POWER_NONE = 0, MGMT_POWER_REBOOT, MGMT_POWER_OFF, MGMT_POWER_FACTORY } mgmt_power_t;
/* firstboot's output, for a reset that did not happen. */
#define MGMT_FACTORY_LOG "/tmp/vigil-firstboot.log"

/* Ask for a reboot or a shutdown (the UI's Exit, the API's
 * /system/reboot and /system/shutdown): vigild's main loop sees it
 * (mgmt_power_pending), stops like on SIGTERM (the channels close their
 * segments) and then calls mgmt_power_run. MGMT_OK, MGMT_EUNMANAGED
 * when this is not a system vigild manages (a desktop is not rebooted),
 * or MGMT_EBUSY for a reboot while a shutdown or factory reset is
 * pending (that one goes on). */
int          mgmt_power_request(mgmt_power_t what);
mgmt_power_t mgmt_power_pending(void);
/* For the tests: nothing asked for again. */
void         mgmt_power_clear(void);
/* sync(), then busybox's reboot or poweroff: 0 when it ran (busybox's
 * only tells init, and returns), -1 when it failed (logged) or this is a
 * fake system. */
int          mgmt_power_run(mgmt_power_t what);

/* ---- the recorder's Mode (Operation > Mode, /api/v1/system/mode; mgmt_mode.c) -------------------
 *
 * A mode (chmode.h) sets how the media memory is split from Linux's: on
 * OpenIPC, the U-Boot environment's osmem (the kernel's mem=, the rest
 * MMZ: load_hisilicon), so applying one saves it, sets osmem and
 * reboots, as the vendors' firmware does. */

/* The board's RAM and Linux's share now, MiB, from the U-Boot environment
 * (totalmem, osmem); 0 when it does not say. */
void mgmt_mode_mem(unsigned *total_mb, unsigned *os_mb);
/* The same as last read (fw_printenv takes up to seconds; the split in
 * force is the boot's and changes only by a reboot), without reading:
 * 0 until mgmt_mode_mem has read it (vigild does at start; see
 * mgmt_mode_mem_sample). For the UI thread and previews. */
void mgmt_mode_mem_known(unsigned *total_mb, unsigned *os_mb);
/* Read it once in a thread of its own, if nothing has yet. */
void mgmt_mode_mem_sample(void);
/* Whether U-Boot's `bootargs` pass the environment's osmem on to the
 * kernel (mem=${osmem}, or no mem= at all): 1, or 0 with why not. */
int mgmt_mode_bootargs_ok(const char *bootargs, char *why, size_t cap);

/* What applying `row` would do, for the warning before it (the RAM as
 * mgmt_mode_mem_known has it: nothing is read): 0 with the
 * plan (the cameras moved and those off the list), the media memory and
 * Linux's share it sets (os_mb 0: not set here); MGMT_EINVAL with `err`
 * when the platform cannot run it. */
int mgmt_mode_preview(const hal_mode_budget_t *b, const chmode_row_t *row, chmode_plan_t *plan, unsigned *mmz_mb,
                      unsigned *os_mb, char *err, size_t cap);
/* The same for an NVR's row with its trade (`mb`, `max_res`, `display`,
 * `play` as mgmt_mode_apply_nvr_play's): the split is its table's where
 * the platform says so (HAL_SPLIT_NVR). */
int mgmt_mode_preview_nvr(const hal_mode_budget_t *b, const hal_mem_budget_t *mb, const chmode_row_t *row,
                          const char *max_res, const char *display, int play, chmode_plan_t *plan, unsigned *mmz_mb,
                          unsigned *os_mb, char *err, size_t cap);
/* The split `row` needs of `total` MB (0: the budget's guess), as
 * chmode_split_zero: an NVR's from its table at the trade's keys
 * (HAL_SPLIT_NVR) with the zero channel's stream `z` and `cams_mb` beside
 * it as far as Linux can spare them (nvr_split; *want, may be NULL, with
 * all of them), any other from the Mode's budget. */
int mgmt_mode_split(const hal_mode_budget_t *b, const hal_mem_budget_t *mb, const chmode_row_t *row, const char *res,
                    const char *disp, int play, unsigned total, const chmode_zero_t *z, unsigned cams_mb, unsigned *mmz,
                    unsigned *os, unsigned *want);
/* What the connected cameras send (nvr_cam_t, a channel each; their
 * number), asked of `fn`: set by the app, before the Mode's calls. */
void mgmt_mode_cams_from(int (*fn)(nvr_cam_t *out, int max));
/* The video memory the connected cameras' decoders take beyond the row's,
 * MB (nvr_cams_extra_kb); 0 where the split is not the NVR's table's. */
unsigned mgmt_mode_cams_mb(const hal_mode_budget_t *b, const hal_mem_budget_t *mb, const chmode_row_t *row,
                           const char *res, const char *disp, int play);
/* The video memory the mode in force needs against what the split in
 * force gives (HAL_SPLIT_NVR on a managed system; `mb` hal_mem_budget's
 * own): with the zero channel's stream when it is on and what the
 * connected cameras send. */
typedef struct {
    unsigned need_mb, now_mb;           /* needed; the media memory there is */
    unsigned mmz_mb, os_mb;             /* what applying the mode again would set */
    int      is_short;                  /* needed is past now by the budget's step or more */
    int      helps;                     /* ... and applying again gives a step or more of it */
} mgmt_mode_need_t;
/* 0, or -1 where there is nothing to say (another kind of split). */
int mgmt_mode_need(const hal_mode_budget_t *b, const hal_mem_budget_t *mb, const chmode_row_t *row,
                   const config_mode_t *m, const chmode_zero_t *z, unsigned cams_mb, mgmt_mode_need_t *out);
/* What the Mode's table judges its rows by: `mb`, and where applying one
 * splits the RAM for it (HAL_SPLIT_NVR on a managed system) a copy in
 * `tmp` whose video memory is the most a row may take, the RAM (as
 * mgmt_mode_mem_known has it) less what Linux needs, not what the split
 * in force happens to leave. What the split in force holds (the playback's
 * limits) is asked of hal_mem_budget itself. NULL for NULL. */
const hal_mem_budget_t *mgmt_mode_mem_budget(const hal_mode_budget_t *b, const hal_mem_budget_t *mb,
                                             hal_mem_budget_t *tmp);

/* Apply `row`: the configuration rewritten for it (config_mode_apply:
 * the cameras moved, analog inputs CAM1..), osmem set where the platform
 * splits its memory that way (b->split) and the system is managed, the
 * configuration saved (totalmem and osmem put back as they were if that
 * fails), then a reboot
 * asked for (mgmt_power_request). MGMT_OK (rebooting; on a system vigild
 * does not manage, saved and in force without one: `err` says so),
 * MGMT_EBUSY (an upgrade, a format, a backup is under way: `err`),
 * MGMT_EINVAL or MGMT_EFAIL with `err`. `who`: for the operation log. */
int mgmt_mode_apply(const hal_mode_budget_t *b, const chmode_row_t *row, const char *who, char *err, size_t cap);

/* An NVR's mode with its trade (nvr_budget.h): `row` at the largest
 * picture `max_res` and the local display `display` (their keys; NULL:
 * kept as they are), checked against board `mb` (NULL: not traded here,
 * only the row's checks): the row must fit its decoders, the class be
 * one the decoder takes. Then as mgmt_mode_apply: saved and rebooted,
 * since the video memory is laid out once a boot. */
/* The trade's own checks for `row` (what mgmt_mode_apply_nvr refuses),
 * `cur_res`/`cur_disp` the saved ones kept where max_res/display are
 * NULL: 0, or -1 with `err`. For a dry run. */
int mgmt_mode_check_nvr(const hal_mem_budget_t *mb, const chmode_row_t *row, const char *max_res, const char *display,
                        const char *cur_res, const char *cur_disp, char *err, size_t cap);
int mgmt_mode_apply_nvr(const hal_mode_budget_t *b, const hal_mem_budget_t *mb, const chmode_row_t *row,
                        const char *max_res, const char *display, const char *who, char *err, size_t cap);
/* The same with the playback laid out for: `play` cameras at once from
 * their main streams (0: the saved one kept, cur_play). */
int mgmt_mode_check_nvr_play(const hal_mem_budget_t *mb, const chmode_row_t *row, const char *max_res,
                             const char *display, int play, const char *cur_res, const char *cur_disp, int cur_play,
                             char *err, size_t cap);
int mgmt_mode_apply_nvr_play(const hal_mode_budget_t *b, const hal_mem_budget_t *mb, const chmode_row_t *row,
                             const char *max_res, const char *display, int play, const char *who, char *err,
                             size_t cap);

/* ---- the split set at start (vigil.yaml: mode.auto_split; mgmt_mode.c) --------------------
 *
 * A fresh board boots with the firmware's split (osmem=32M on the lite
 * images), far short of what vigild needs for Linux. At start vigild
 * compares the split in force (the kernel's mem=, /proc/cmdline; the rest
 * of totalmem is the MMZ, as load_hisilicon gives it) with the mode in
 * force's (chmode_split_zero: the zero channel's stream counted when on;
 * an NVR's by its table, nvr_split)
 * and, where it differs by a step of the budget's rounding or more, writes
 * osmem (and totalmem where the environment has none) and a marker,
 * vigil_split=<linux>M/<total>M, then reboots once. The marker sits in the
 * U-Boot environment beside osmem rather than in a file: a reset of the
 * environment (its defaults, osmem=32M again) takes it with it, so the
 * split is set again; a reset of the overlay leaves both, and the split in
 * force fits. A split marked and still not in force after that reboot
 * (U-Boot ignored osmem) is logged and left: never a second reboot for the
 * same target. Only where the platform splits its memory so (b->split)
 * and vigild manages the system; never without fw_setenv, never after a
 * write that failed. */
typedef enum {
    MGMT_AUTO_NONE = 0,                 /* not here (no split, an unmanaged system) */
    MGMT_AUTO_OFF,                      /* mode.auto_split: false */
    MGMT_AUTO_CHECKING,
    MGMT_AUTO_FITS,                     /* the split in force is the mode's */
    MGMT_AUTO_DONE,                     /* ... set by vigild at a start (the marker) */
    MGMT_AUTO_REBOOTING,                /* set now: rebooting for it */
    MGMT_AUTO_STUCK,                    /* set at a start before, and still not in force */
    MGMT_AUTO_FAILED,                   /* cannot be set here (msg says why) */
} mgmt_auto_state_t;

typedef struct {
    mgmt_auto_state_t state;
    unsigned linux_mb, media_mb;        /* the mode's split (0: not worked out) */
    unsigned now_linux_mb;              /* in force: the kernel's mem= (0: none) */
    char     mode[48];                  /* the mode's name, "4x720P", "8 channels" */
    char     msg[240];
} mgmt_auto_t;

/* "off", "checking", "fits", "set_at_start", "rebooting", "not_taken",
 * "failed"; NULL for MGMT_AUTO_NONE. */
const char *mgmt_auto_state_key(mgmt_auto_state_t s);
/* The check, here and now (fw_printenv and fw_setenv: seconds), and the
 * writes it calls for; the outcome also kept for mgmt_mode_auto_status.
 * MGMT_AUTO_REBOOTING: the environment is written, the caller reboots
 * (mgmt_mode_auto_due). `mb`: the NVR's table where the split is its
 * (HAL_SPLIT_NVR); NULL there: only the least share, as where the split is
 * not the mode's. */
mgmt_auto_state_t mgmt_mode_auto(const hal_mode_budget_t *b, const hal_mem_budget_t *mb, int enabled,
                                 mgmt_auto_t *out);
/* mgmt_mode_auto in a thread of its own (`b` copied, `mb` the platform's own). */
void mgmt_mode_auto_start(const hal_mode_budget_t *b, const hal_mem_budget_t *mb, int enabled);
void mgmt_mode_auto_status(mgmt_auto_t *out);
/* For the main loop: 1, once, MGMT_AUTO_DELAY_S after the split was
 * written, so that the notice is on the screen first; then it asks for
 * the reboot (mgmt_power_request). */
#define MGMT_AUTO_DELAY_S 3
int mgmt_mode_auto_due(void);
/* For the UI: 1, once, when the split was written, with the mode's name. */
int mgmt_mode_auto_notice(char *mode, size_t cap);

/* ---- the scheduled reboot (vigil.yaml: reboot; mgmt_reboot.c) ---------------------------
 *
 * The timer looks every second (autoreboot.h: when it is due, held,
 * given up). A reboot that is due is asked for with mgmt_power_request,
 * logged as scheduled_reboot in the operation log. Held while
 * mgmt_reboot_busy says so: a firmware upgrade (or sysupgrade from
 * elsewhere), a format, mount or unmount, a surface scan, a network
 * change waiting for its confirmation, a video backup. */

typedef struct {
    int    on;                      /* a schedule in force */
    time_t next;                    /* its next instant, 0 none */
    time_t held;                    /* the instant held off now, 0 none */
    char   why[128];                /* what holds it */
    char   last[160];               /* the last thing it did: "2026-12-06 03:00: held, ..." */
    time_t last_at;
} mgmt_reboot_status_t;

void mgmt_reboot_status(mgmt_reboot_status_t *st);
/* What keeps the recorder from a scheduled reboot now: 1 and why, else 0. */
int  mgmt_reboot_busy(char *why, size_t cap);
/* The timer's turn (mgmt.c). */
void mgmt_reboot_tick(const vigil_config_t *c);
/* For the tests: the clock and the boot time (NULL: the real ones); the
 * state forgotten. */
void mgmt_reboot_clock(time_t (*now)(void), time_t (*booted)(void));

/* ---- services (vigil.yaml: ddns, smtp, alarm, telegram) ----------------------------- */

typedef struct {
    time_t last;                    /* last attempt, 0: never */
    int    ok;
    char   result[160];
} mgmt_svc_status_t;

typedef struct {
    mgmt_svc_status_t ddns, smtp, alarm, telegram;
    /* The webhooks' last requests, by name (hooks[]): those sent to since vigild started. */
    int               n_hooks;
    char              hook_name[CONFIG_HOOKS][24];
    mgmt_svc_status_t hook[CONFIG_HOOKS];
} mgmt_services_t;

void mgmt_services(mgmt_services_t *s);

int mgmt_ddns_update(void);         /* job id */

/* The alarm rules' actions (alarm.h): a mail to `to` ("" for smtp.to)
 * through the settings in force, with up to MGMT_MAIL_FILES pictures
 * attached (`files`, `n`; the snapshots taken for it), and an alarm's JSON to the alarm center
 * (alarm.host, port, path, with "device" added): a job id, or -1 (no
 * alarm center set, the queue full). The timer also watches what only
 * the system knows for the rules: the Ethernet cable (carrier), another
 * device on this recorder's address (arping -D), a disk whose SMART says
 * failing (read every few hours: disk_error) or warns (disk_warning, one
 * per disk), a share recorded onto lost (nas_lost, below). */
#define MGMT_MAIL_FILES 4
int mgmt_alarm_mail(const char *to, const char *subject, const char *body, const char *const *files, int n);
int mgmt_alarm_post(const char *json);
/* For the tests: the next timer tick looks at everything again now. */
void mgmt_alarm_watch_now(void);
int mgmt_smtp_test(void);           /* job id: a test mail with the settings in force */
int mgmt_telegram_test(void);       /* job id: a test message through the bot in force */
/* The last Telegram message's outcome (src/app/telegram.c's), for the page. */
void mgmt_telegram_result(int ok, const char *msg);
/* job id: a test request to webhook `name` (state "test"), -1 none by that name */
int mgmt_hook_test(const char *name);
/* A webhook's last request's outcome (src/app/hooks.c's), for the page. */
void mgmt_hook_result(const char *name, int ok, const char *msg);

/* ---- disks and network storage --------------------------------------------------------- */

/* Where the network shares are mounted: each at MGMT_NAS_MOUNT/<name>
 * (a recording path under it records there). */
#define MGMT_NAS_MOUNT "/mnt/nas"

/* sys_disk_list with the recording path in force. */
int mgmt_disks(sys_disk_t *out, int max);

/* Format `name` (a disk or a partition) as `fs`; `confirm` must be the
 * name again, as typed by the user. Recording onto it is held first.
 * Validated now (MGMT_EINVAL with err), done as a job (its id). */
int mgmt_disk_format(const char *name, const char *fs, const char *confirm, char *err, size_t cap);
int mgmt_disk_mount(const char *name, char *err, size_t cap);
/* A format, mount or unmount under way: 1 and what ("format of sda1"). */
int mgmt_disk_busy(char *what, size_t cap);
int mgmt_disk_unmount(const char *name, char *err, size_t cap);

/* ---- RAID (sys_raid.h; docs/management.md, "RAID") -----------------------------------
 * Each change is a job on the slow queue, one RAID change at a time;
 * validated now (MGMT_EINVAL with err), the job's id returned. The timer
 * looks at the arrays every few seconds: a state change is an event
 * ("RAID md0: degraded (sdb failed)"), a degraded, rebuilding, failed or
 * stopped array the raid_degraded alarm (alarm.h) while it lasts, a
 * member failing an alarm log entry; members of an array that is not
 * running are assembled (mdadm --assemble --scan --run), and an array
 * that comes up with a filesystem is mounted at /mnt/<md>. */

int mgmt_raid_list(sys_raid_t *out, int max);
/* A new array of `level` from whole disks `disks` (their mounts held off
 * and unmounted first), formatted as `fs` ("" the first of
 * sys_disk_formats) and mounted at /mnt/<md>. `confirm` must be the
 * disks' names joined by commas, as given: all they hold is erased. */
int mgmt_raid_create(const char *level, const char *const *disks, int n, const char *fs, const char *confirm,
                     char *err, size_t cap);
/* `disk` into array `md`, rebuilt onto: in place of `member` (taken out
 * first: refused when the array could not do without it), or of the
 * failed and missing ones ("" or NULL), or as a spare. */
int mgmt_raid_replace(const char *md, const char *member, const char *disk, char *err, size_t cap);
/* `member` out of `md` (failed first); "" the failed and missing ones. */
int mgmt_raid_remove(const char *md, const char *member, char *err, size_t cap);
/* Stop `md` (unmounted first) and free its disks; `confirm` its name. */
int mgmt_raid_delete(const char *md, const char *confirm, char *err, size_t cap);
/* Was `md` made here and is it in its first sync (a new RAID 5 rebuilds
 * its last disk, a new mirror resyncs: no alarm for those)? */
int mgmt_raid_initial(const char *md);
/* Assemble what can be, now. */
int mgmt_raid_assemble(char *err, size_t cap);
/* For the tests: the timer looks at the arrays at its next tick. */
void mgmt_raid_watch_now(void);

/* ---- network storage (vigil.yaml: nas) -------------------------------------------------
 * The timer mounts each share of the settings in force at
 * MGMT_NAS_MOUNT/<name>, and again every 60 s while it is not mounted; a
 * share whose settings change is unmounted (recording and the logs held
 * off it, as off a disk) and mounted again; a removed one is unmounted;
 * the others are left alone. A share that recordings or pictures go to
 * (record.path, a recording target, snapshot.path) is watched: its server
 * is asked every 30 s whether it still answers (a TCP connection to its
 * port), and the share is the nas_lost alarm (alarm.h, one per share)
 * while it is not mounted after the retry, or after it had been, or
 * while its server leaves two questions in a row unanswered. An FTP
 * share is not mounted (nas_up.h): it is the nas_lost alarm while its
 * uploads could not connect or log in twice in a row. */

/* MGMT_NAS_MOUNT/<name>; "" MGMT_NAS_MOUNT. */
void mgmt_nas_mount_path(const char *name, char *out, size_t cap);

typedef struct {
    char name[CONFIG_NAS_NAME_MAX + 1];
    char mount[64];                 /* MGMT_NAS_MOUNT/<name> */
    int  mounted;                   /* now (/proc/mounts) */
    char proto[16];                 /* what the last mount mounted: "SMB 2.1", "NFS 4.1"; "" */
    mgmt_svc_status_t st;           /* the last attempt: ok, or why not (FTP: the last session) */
    int  ftp;                       /* an FTP share: never mounted, `up` says how its uploads go */
    nas_up_state_t up;
} mgmt_nas_status_t;

/* Each share of the settings in force, in their order. How many. */
int mgmt_nas_status(mgmt_nas_status_t *out, int max);

/* Mount `n` (not necessarily saved) at a test directory, write and read a
 * file, unmount: a job. A password "***" is that of the saved share named
 * `stored` (NULL: n->name). */
int mgmt_nas_test(const config_nas_t *n, const char *stored);

/* ---- disk maintenance: SMART and the surface scan ------------------------------------ */

/* SMART of a whole disk (not a partition), read now: it blocks for as
 * long as the drive takes (a sleeping disk spins up first). The result
 * is also kept for mgmt_smart_cached. MGMT_OK (the drive may still have
 * answered "not available": out->verdict), or an error with `err`. */
int mgmt_smart(const char *name, smart_info_t *out, char *err, size_t cap);
/* The same as a job, for the screen: its id. */
int mgmt_smart_job(const char *name, char *err, size_t cap);
/* The last SMART read of `name`: 0 and when it was read, -1 when none. */
int mgmt_smart_cached(const char *name, smart_info_t *out, time_t *when);
/* A self-test: 1 short, 2 extended, 0 abort. MGMT_OK or an error. */
int mgmt_selftest(const char *name, int type, char *err, size_t cap);

/* What a surface scan of whole disk `name` would touch: its partitions
 * mounted, the recording targets on it (record.path's included), the
 * cameras that would stop recording (their group has no other disk that
 * records) and those that would carry on onto their group's other disks;
 * whether it holds the system or is a RAID member (never written): in a
 * running array (`array`), or carrying a member's superblock (`md_member`,
 * also when its array did not assemble). MGMT_OK, or MGMT_EINVAL with
 * `err`. */
typedef struct {
    int      mounted, recorded, system, md_member;
    char     array[16];
    uint64_t stop_cams, move_cams;  /* bit c: channel c + 1 */
} mgmt_scan_impact_t;
int  mgmt_scan_impact(const char *name, mgmt_scan_impact_t *im, char *err, size_t cap);

/* A surface scan of whole disk `name` (sys_scan.h). Write erases the
 * disk: it needs `confirm` to be the disk's name again (the interfaces
 * fill it after their red button), and never touches the system's disk
 * or an array's member; on a disk recorded onto or mounted it first
 * suspends recording onto it (its groups' other disks carry on) and
 * unmounts it, as a job. Read and Verify of a disk recorded onto either
 * suspend recording onto it for the scan (MGMT_SCAN_PAUSE_REC, a job) or
 * run at the idle I/O priority. The suspension ends with the scan,
 * however it ends. MGMT_SCAN_COMPARE: Write reads back and compares.
 * end 0: the end of the disk; block 0: 256 sectors. MGMT_OK (started), a
 * job id (> 0) that starts it, or MGMT_EINVAL / MGMT_EBUSY (another
 * scan, a format) with `err`. */
#define MGMT_SCAN_PAUSE_REC 1u
#define MGMT_SCAN_COMPARE   2u
int  mgmt_scan_start(const char *name, int mode, unsigned long long start, unsigned long long end,
                     unsigned block, const char *confirm, unsigned flags, char *err, size_t cap);
void mgmt_scan_status(scan_status_t *st);
int  mgmt_scan_pause(int on);       /* MGMT_OK, MGMT_EINVAL when no scan runs */
int  mgmt_scan_stop(void);

/* ---- firmware upgrade (mgmt_fw.c) ---------------------------------------------------
 *
 * One upgrade at a time, in steps the screen and the API both follow:
 *
 *   get       an upload into FW_DIR (the API streams it there), a
 *             download of a build the manifest offers, or an archive on
 *             a mounted disk (read where it is); refused up front when
 *             RAM (/tmp is RAM) cannot hold it and sysupgrade's unpack;
 *   verify    the archive's images and checksums, for this SoC, the
 *             kernel's header and the build in the rootfs (sys_fwup.h);
 *   ready     the from -> to is known: an upgrade started with confirm 0
 *             waits for mgmt_fw_confirm (the screen asks first);
 *   stopping  the servers are stopped (mgmt_fw_quiet), recording into
 *             record.path is held (its segments closed) and the disks
 *             synced;
 *   flashing  sysupgrade --archive=... [-n] runs in a session of its
 *             own, its output in FW_DIR/sysupgrade.log, which is read for
 *             the stages. sysupgrade stops vigild (S95vigil stop) as it
 *             frees its resources, before it unpacks: from there the
 *             screen keeps the last picture vigild drew
 *             (mgmt_fw_keep_screen), and the board reboots when the flash
 *             is written.
 *
 * Nothing destructive happens before flashing. A refusal before
 * sysupgrade's first write leaves the board as it was: sysupgrade starts
 * vigild again, which finds FW_DIR's state and log and reports the
 * failure in sysupgrade's own words (mgmt_fw_status). After the reboot
 * the marker on the overlay (/etc/vigil.upgrade) says what was expected,
 * and the status is "done" (or "failed", on the old build).
 *
 * Refused (MGMT_EBUSY) while another upgrade, a sysupgrade from
 * elsewhere, a format, mount or unmount, a surface scan, or a network
 * change waiting for its confirmation is under way. */

typedef enum {
    FWU_IDLE, FWU_RECEIVING, FWU_DOWNLOADING, FWU_VERIFYING, FWU_READY, FWU_STOPPING, FWU_FLASHING,
    FWU_FAILED, FWU_CANCELLED, FWU_DONE,
} mgmt_fw_state_t;

enum { FWU_SRC_NONE, FWU_SRC_UPLOAD, FWU_SRC_ONLINE, FWU_SRC_FILE };

typedef struct {
    mgmt_fw_state_t state;
    int        source;              /* FWU_SRC_* */
    char       what[192];           /* the file, the build or channel asked for, the upload's name */
    int        wipe;                /* -n: the settings back to the firmware's */
    int        percent;             /* of the whole upgrade */
    char       stage[96];           /* in words */
    char       msg[256];            /* the outcome, or why not */
    unsigned long long bytes, total;    /* receiving, downloading */
    fw_build_t from;                /* the build running */
    char       to[96];              /* the one being written: "id (version)", "" not known */
    char       to_id[64];
    char       note[96];            /* why `to` is not known */
    char       kernel[33];
    long long  kernel_time;
    unsigned long long size;        /* of the image written */
    int        su_stage;            /* FW_SU_* sysupgrade reached */
    int        written;             /* sysupgrade has touched the flash */
    time_t     started, finished;
} mgmt_fw_status_t;

const char *mgmt_fw_state_name(mgmt_fw_state_t s);  /* "idle", "receiving", ... */
void mgmt_fw_status(mgmt_fw_status_t *st);
/* Every change of the status's state, in order, for a reader that must
 * not miss one (the WebSocket's "upgrade" messages): from a cursor
 * mgmt_fw_changes() started, mgmt_fw_change_next gives the status in
 * each state, as it last was in it (its message), 0 when there is none
 * yet. The last FW_CHANGES
 * are kept; `missed` (may be NULL) says how many older ones a slow reader
 * lost. */
#define FW_CHANGES 16
unsigned long long mgmt_fw_changes(void);
int mgmt_fw_change_next(unsigned long long *cursor, mgmt_fw_status_t *st, unsigned *missed);
/* The last lines of sysupgrade's log (colour codes out), "" when none. */
void mgmt_fw_log(char *out, size_t cap);

/* FWU_SRC_ONLINE: `what` is "nightly", "latest" or a build id;
 * FWU_SRC_FILE: an archive's path under /mnt. With `confirm` 0 the
 * upgrade stops at ready. MGMT_OK, or an error with `err`. */
int  mgmt_fw_start(int source, const char *what, int wipe, int confirm, char *err, size_t cap);
/* An upload of `size` bytes (0: not known): MGMT_OK and the file to
 * write it into (`path`, absolute, the root included), or an error (too
 * large, not enough RAM, busy). Then its progress, and its end: ok, or
 * why not (the client went away). */
int  mgmt_fw_upload_begin(unsigned long long size, const char *name, int wipe, int confirm, char *path,
                          size_t pcap, char *err, size_t cap);
int  mgmt_fw_upload_progress(unsigned long long bytes);    /* 0, or -1: stop (cancelled) */
void mgmt_fw_upload_end(int ok, const char *why);
int  mgmt_fw_confirm(char *err, size_t cap);        /* at ready: go on */
int  mgmt_fw_cancel(void);          /* before stopping: MGMT_OK; MGMT_EINVAL past it, or nothing to cancel */
/* The same for the upgrade that started at `started` (its status's) only,
 * 0 any: a question asked about one does not act on another. */
int  mgmt_fw_confirm_at(long long started, char *err, size_t cap);
int  mgmt_fw_cancel_at(long long started);
void mgmt_fw_dismiss(void);         /* a failure, a cancel or a done one forgotten: idle */

/* The online check: the manifest fetched and read for this board, in the
 * background. MGMT_OK (one already running is joined), or an error. */
typedef struct {
    int        running;
    time_t     checked;             /* 0: never */
    int        ok;
    char       error[200];
    char       url[160];
    fw_index_t index;
} mgmt_fw_online_t;

int  mgmt_fw_check(char *err, size_t cap);
void mgmt_fw_online(mgmt_fw_online_t *o);

/* vigild's part (main.c): while mgmt_fw_quiet() the RTSP, ONVIF and NETIP
 * servers are to be stopped (and started again when it goes back to 0),
 * on the main thread, which says so with mgmt_fw_quiet_ack once done;
 * mgmt_fw_quiet_hook(1) says such a main loop runs (without one the
 * upgrade does not wait for it). mgmt_fw_keep_screen: vigild is ending
 * for an upgrade under way, so its screen stays as it is
 * (hal_keep_screen). */
int  mgmt_fw_quiet(void);
void mgmt_fw_quiet_ack(int quiet);
void mgmt_fw_quiet_hook(int on);
int  mgmt_fw_keep_screen(void);

/* mgmt_start and mgmt_stop's: the state an earlier vigild left; and a
 * stop that leaves sysupgrade alone. */
void mgmt_fw_init(void);
void mgmt_fw_shutdown(void);

#endif /* MGMT_H */
