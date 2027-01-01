/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mgmt.c — jobs, timers and the glue of the management pages (mgmt.h). */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <strings.h>
#include <arpa/inet.h>
#include <sys/wait.h>

#include "alarm.h"
#include "cJSON.h"
#include "channel.h"
#include "config.h"
#include "events.h"
#include "log.h"
#include "logs.h"
#include "mgmt.h"
#include "mgmt_backup.h"
#include "mgmt_lldp.h"
#include "mgmt_p2p.h"
#include "mgmt_plugin.h"
#include "sys.h"
#include "sys_curl.h"
#include "mgmt_models.h"
#include "hook_tmpl.h"
#include "sys_disk.h"
#include "nas_up.h"
#include "sys_nas.h"
#include "sys_raid.h"
#include "rec_store.h"
#include "vg_mem.h"
#include "vg_random.h"
#include "vg_thread.h"
#include "vg_wait.h"

#define JOBS          16
#define NAS_RETRY     60            /* seconds between attempts to mount a share */
#define NAS_PROBE_EVERY 30          /* s between asking a mounted share's server whether it answers */
#define NAS_PROBE_MS  3000          /* ... and how long it has to */
#define NAS_MISSES    2             /* probes unanswered in a row before the share is lost */
#define NAS_STATES    (2 * CONFIG_NAS_MAX)
#define MAIL_GAP      600           /* at most one trouble mail this often */
#define MAIL_LINES    40

typedef enum {
    J_NET, J_WIFI, J_NTP_SYNC, J_NTP_CHECK, J_NTP_DAEMON, J_DDNS, J_SMTP_TEST, J_MAIL, J_ALARM,
    J_FORMAT, J_MOUNT, J_UNMOUNT, J_NAS_TEST, J_NAS_MOUNT, J_SMART, J_IPCHECK, J_NAS_UMOUNT, J_ALIAS,
    J_RAID_CREATE, J_RAID_REPLACE, J_RAID_REMOVE, J_RAID_DELETE, J_RAID_ASSEMBLE, J_NAS_PROBE, J_SCAN,
    J_TG_TEST, J_HOOK_TEST, J_NET_UP, J_VLAN_RM,
} jkind_t;

/* The jobs that change disks: one at a time for a disk, none during a
 * firmware upgrade. */
static int disk_kind(jkind_t k)
{
    return k == J_FORMAT || k == J_MOUNT || k == J_UNMOUNT || (k >= J_RAID_CREATE && k <= J_RAID_ASSEMBLE);
}

/* Two queues, so a format that takes minutes does not hold up an NTP
 * check or an alarm. */
enum { Q_SLOW, Q_IO, Q_N };

typedef struct {
    mgmt_job_t pub;
    jkind_t    kind;
    int        queue;
    int        internal;            /* timers' own: not announced */
    net_cfg_t  net;
    int        confirm, flag;
    char       a[64], b[96], c[48];
    uint64_t   stamp[SYS_RAID_MEMBERS]; /* the disks it erases as they were when it was asked (sys_disk_stamp) */
    char       to[256];             /* an alarm mail's addresses ("": smtp.to) */
    char       att[MGMT_MAIL_FILES][320];  /* an alarm mail's pictures */
    int        n_att;
    char      *payload;             /* mail text, alarm JSON (malloc'd) */
    config_nas_t nas;               /* the share a test mounts (its password wiped after) */
    struct timespec queued_at;      /* VIGIL_DEBUG: how long it waited for its worker */
    unsigned   done_seq;             /* the order they finished in */
} slot_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_wake = PTHREAD_COND_INITIALIZER;
static slot_t          g_jobs[JOBS];
static int             g_next_id = 1;
static unsigned        g_done_seq;
static int             g_stop, g_up;
static pthread_t       g_workers[Q_N], g_timer;

/* The network change waiting for its confirmation. */
static struct {
    int    active;
    char   ifname[16];
    char  *old_text;                /* the stanza before the first unconfirmed change */
    int    had_old;
    time_t deadline;
} g_pend;
static char g_net_token[33];        /* the last change's, "" none waits */

static int               g_confirm_secs = MGMT_CONFIRM_SECS;
static mgmt_ntp_status_t g_ntp;
static mgmt_services_t   g_svc;

/* Each share's last mount, by name (g_lock). A removed share's goes with
 * its unmount; a slot whose share is gone is taken when all are used. */
static struct {
    char              name[CONFIG_NAS_NAME_MAX + 1];
    char              proto[16];
    mgmt_svc_status_t st;
    int               fails;        /* mounts failed in a row */
    int               was_up;       /* seen mounted since vigild started */
    int               misses;       /* mounted, its server unanswered this many probes in a row */
} g_nas[NAS_STATES];
static int g_nas_retry = NAS_RETRY;

static time_t mono(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

const char *mgmt_job_state_name(mgmt_job_state_t s)
{
    switch (s) {
    case JOB_QUEUED:  return "queued";
    case JOB_RUNNING: return "running";
    case JOB_DONE:    return "done";
    default:          return "failed";
    }
}

/* ---- the queues ------------------------------------------------------------------- */

static const char *kind_name(jkind_t k)
{
    static const char *const n[] = { "network", "wifi", "ntp-sync", "ntp-check", "ntp-daemon", "ddns",
                                     "smtp-test", "mail", "alarm", "format", "mount", "unmount",
                                     "nas-test", "nas-mount", "smart", "ip-check", "nas-unmount", "aliases",
                                     "raid-create", "raid-replace", "raid-remove", "raid-delete",
                                     "raid-assemble", "nas-probe", "scan", "telegram-test", "hook-test", "network-up",
                                     "vlan-remove" };
    return n[k];
}

/* A slot for a new job (caller holds g_lock): a free one, else the
 * oldest finished, by their order: many finish within one second, and the
 * clock is set. NULL when all are queued or running. */
static slot_t *new_slot(void)
{
    slot_t *best = NULL;
    for (int i = 0; i < JOBS; ++i) {
        slot_t *s = &g_jobs[i];
        if (!s->pub.id) return s;
        if (s->pub.state >= JOB_DONE && (!best || s->done_seq < best->done_seq)) best = s;
    }
    return best;
}

/* Queue `proto`; returns the id, or -1 when the queue is full. Takes
 * proto->payload. */
static int submit(slot_t *proto)
{
    pthread_mutex_lock(&g_lock);
    slot_t *s = g_up ? new_slot() : NULL;
    if (!s) {
        pthread_mutex_unlock(&g_lock);
        free(proto->payload);
        return -1;
    }
    free(s->payload);
    *s = *proto;
    s->pub.id = g_next_id++;
    snprintf(s->pub.kind, sizeof s->pub.kind, "%s", kind_name(s->kind));
    s->pub.state = JOB_QUEUED;
    clock_gettime(CLOCK_MONOTONIC, &s->queued_at);
    s->pub.msg[0] = 0;
    s->pub.started = s->pub.finished = 0;
    s->queue = s->kind == J_NTP_SYNC || s->kind == J_NTP_CHECK || s->kind == J_DDNS || s->kind == J_SMTP_TEST ||
               s->kind == J_MAIL || s->kind == J_ALARM || s->kind == J_SMART || s->kind == J_IPCHECK ||
               s->kind == J_ALIAS || s->kind == J_TG_TEST || s->kind == J_HOOK_TEST ? Q_IO : Q_SLOW;
    int id = s->pub.id;
    pthread_cond_broadcast(&g_wake);
    pthread_mutex_unlock(&g_lock);
    return id;
}

int mgmt_job(int id, mgmt_job_t *out)
{
    int rc = -1;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < JOBS; ++i)
        if (g_jobs[i].pub.id == id && id > 0) {
            *out = g_jobs[i].pub;
            rc = 0;
        }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

static void cfg_get(vigil_config_t **c)
{
    *c = malloc(sizeof **c);
    if (*c) config_get(*c);
}

static int  smart_job(const char *name, char *msg, size_t cap);
static int  raid_job(const slot_t *s, char *msg, size_t cap);
static void raid_fresh_add(const char *md);
static int  ip_check(const char *ifname, char *msg, size_t cap);
static int  scan_prep_job(slot_t *s, char *msg, size_t cap);
static void scan_susp_check(void);
static const char *disk_of(const char *name);
static int  stamp_of(const char *name, uint64_t *stamp, char *err, size_t cap);
static int  same_disk(const char *name, uint64_t stamp, char *msg, size_t cap);

/* ---- running a job ------------------------------------------------------------------ */

/* Recording is held off the mount that holds record.path or a recording
 * target, if it is one of `name`'s. Returns 1 when a hold was taken
 * (release it after). */
static int hold_for(const char *name)
{
    char mnts[8][128];
    int n = sys_disk_mounts(name, mnts, 8), held = 0;
    vigil_config_t *c;
    cfg_get(&c);
    for (int i = 0; c && i < n && !held; ++i) {
        size_t l = strlen(mnts[i]);
        if ((c->record.path[0] && !strncmp(c->record.path, mnts[i], l) &&
             (c->record.path[l] == '/' || !c->record.path[l])) || rec_store_under(mnts[i])) {
            int open = channels_rec_hold(mnts[i], 5000);
            logs_hold(mnts[i]);             /* the logs' files are there too */
            vg_log("mgmt: recording held off %s for %s%s", mnts[i], name, open ? " (segments still open)" : "");
            held = 1;
        }
    }
    free(c);
    return held;
}

static void ntp_servers(char servers[][64], int *n)
{
    sys_clock_t c;
    clock_read(&c);
    *n = c.n_servers;
    memcpy(servers, c.servers, sizeof c.servers);
}

static void svc_set(mgmt_svc_status_t *st, int ok, const char *msg)
{
    pthread_mutex_lock(&g_lock);
    st->last = time(NULL);
    st->ok = ok;
    snprintf(st->result, sizeof st->result, "%s", msg);
    pthread_mutex_unlock(&g_lock);
}

/* ---- network storage ----------------------------------------------------------------- */

void mgmt_nas_mount_path(const char *name, char *out, size_t cap)
{
    if (name && *name) snprintf(out, cap, "%s/%s", MGMT_NAS_MOUNT, name);
    else snprintf(out, cap, "%s", MGMT_NAS_MOUNT);
}

/* g_nas's slot of `name` (g_lock held): its own, else a free one, else
 * one whose share is gone. */
static int nas_slot(const char *name, const vigil_config_t *c)
{
    int free_at = -1, gone = -1;
    for (int i = 0; i < NAS_STATES; ++i) {
        if (!strcmp(g_nas[i].name, name)) return i;
        if (!g_nas[i].name[0] && free_at < 0) free_at = i;
        if (g_nas[i].name[0] && gone < 0 && c && !config_nas_find(c, g_nas[i].name)) gone = i;
    }
    int i = free_at >= 0 ? free_at : gone >= 0 ? gone : 0;
    memset(&g_nas[i], 0, sizeof g_nas[i]);
    snprintf(g_nas[i].name, sizeof g_nas[i].name, "%s", name);
    return i;
}

static void nas_set(const char *name, const vigil_config_t *c, int ok, const char *msg, const char *proto)
{
    pthread_mutex_lock(&g_lock);
    int i = nas_slot(name, c);
    g_nas[i].st.last = time(NULL);
    g_nas[i].st.ok = ok;
    g_nas[i].fails = ok ? 0 : g_nas[i].fails + 1;
    g_nas[i].was_up |= ok;
    if (ok) g_nas[i].misses = 0;
    snprintf(g_nas[i].st.result, sizeof g_nas[i].st.result, "%.159s", msg);
    snprintf(g_nas[i].proto, sizeof g_nas[i].proto, "%s", ok ? proto : "");
    pthread_mutex_unlock(&g_lock);
}

/* Off `mnt`: recording and the logs held off it first, as for a disk. */
static int nas_off(const char *mnt, char *err, size_t cap)
{
    int open = channels_rec_hold(mnt, 5000);
    logs_hold(mnt);
    if (open) vg_log("mgmt: recording held off %s (segments still open)", mnt);
    int rc = sys_nas_umount(mnt, err, cap);
    channels_rec_release();
    logs_release();
    return rc;
}

/* Mount share `name` as the settings in force have it; `again`: its
 * settings changed, off its old mount first. */
static int nas_mount_job(const char *name, int again, char *msg, size_t cap)
{
    vigil_config_t *c;
    cfg_get(&c);
    if (!c) return -1;
    char mnt[64], err[256] = "", proto[16] = "";
    mgmt_nas_mount_path(name, mnt, sizeof mnt);
    const config_nas_t *n = config_nas_find(c, name);
    int rc;
    if (again && sys_nas_mounted(mnt) && nas_off(mnt, err, sizeof err) < 0) {
        rc = -1;
    } else if (!n) {
        snprintf(err, sizeof err, "%s is no longer set up", name);
        free(c);
        snprintf(msg, cap, "%s", err);
        return 0;
    } else {
        pthread_mutex_lock(&g_lock);
        int i = nas_slot(name, c), was_ok = g_nas[i].st.ok, tried = g_nas[i].st.last != 0;
        pthread_mutex_unlock(&g_lock);
        rc = sys_nas_mount(n, mnt, err, sizeof err, proto, sizeof proto);
        if (rc == 0) {
            events_push(0, "NAS %.24s mounted", name);
            vg_log("mgmt: network storage %s: %s", name, err);
        } else if (was_ok || !tried) {
            vg_log("mgmt: network storage %s: %s", name, err);
        }
    }
    nas_set(name, c, rc == 0, err, proto);
    free(c);
    snprintf(msg, cap, "%s", err);
    return rc;
}

/* Share `name` was removed: unmounted, its mount point and state gone.
 * "": an older vigild's one share, mounted at MGMT_NAS_MOUNT itself. */
static int nas_umount_job(const char *name, char *msg, size_t cap)
{
    char mnt[64], err[256] = "", p[512];
    mgmt_nas_mount_path(name, mnt, sizeof mnt);
    int rc = sys_nas_mounted(mnt) ? nas_off(mnt, err, sizeof err) : 0;
    if (rc == 0) {
        if (!err[0]) snprintf(err, sizeof err, "%s not mounted", mnt);
        if (*name) rmdir(sys_path(p, sizeof p, mnt));
        pthread_mutex_lock(&g_lock);
        for (int i = 0; i < NAS_STATES; ++i)
            if (*name && !strcmp(g_nas[i].name, name)) memset(&g_nas[i], 0, sizeof g_nas[i]);
        pthread_mutex_unlock(&g_lock);
    }
    vg_log("mgmt: network storage %s removed: %s", *name ? name : "(old)", err);
    snprintf(msg, cap, "%s", err);
    return rc;
}

int mgmt_nas_status(mgmt_nas_status_t *out, int max)
{
    vigil_config_t *c;
    cfg_get(&c);
    if (!c) return 0;
    int n = 0;
    for (int i = 0; i < c->n_nas && n < max; ++i) {
        mgmt_nas_status_t *o = &out[n++];
        memset(o, 0, sizeof *o);
        snprintf(o->name, sizeof o->name, "%s", c->nas[i].name);
        if (!strcmp(c->nas[i].type, "ftp")) {
            /* Not mounted: the uploads' state. */
            o->ftp = 1;
            snprintf(o->proto, sizeof o->proto, "FTP");
            if (nas_up_status(o->name, &o->up) == 0) {
                o->st.last = o->up.last_try;
                o->st.ok = o->up.connected || !o->up.fails;
                snprintf(o->st.result, sizeof o->st.result, "%s", o->up.error);
            }
            continue;
        }
        mgmt_nas_mount_path(o->name, o->mount, sizeof o->mount);
        o->mounted = sys_nas_mounted(o->mount);
        pthread_mutex_lock(&g_lock);
        for (int k = 0; k < NAS_STATES; ++k)
            if (!strcmp(g_nas[k].name, o->name)) {
                o->st = g_nas[k].st;
                snprintf(o->proto, sizeof o->proto, "%s", g_nas[k].proto);
            }
        pthread_mutex_unlock(&g_lock);
    }
    free(c);
    return n;
}

static int nas_same(const config_nas_t *a, const config_nas_t *b)
{
    return !strcmp(a->name, b->name) && !strcmp(a->type, b->type) && !strcmp(a->server, b->server) &&
           !strcmp(a->share, b->share) && a->nfs_version == b->nfs_version && !strcmp(a->user, b->user) &&
           !strcmp(a->password, b->password) && a->guest == b->guest && !strcmp(a->options, b->options);
}

/* The timer's view of the shares: what it last saw of each, and when it
 * next tries one that is not mounted. */
typedef struct {
    config_nas_t cfg;
    time_t       at;
} nas_seen_t;

/* Mount what is set up and not mounted (every NAS_RETRY s), mount again
 * what changed, unmount what was removed; the rest is left alone. */
static void nas_tick(const vigil_config_t *c, nas_seen_t *seen, int *n_seen, int *known, time_t now)
{
    nas_seen_t next[CONFIG_NAS_MAX];
    int n = 0;
    if (!*known && sys_nas_mounted(MGMT_NAS_MOUNT)) {
        /* An older vigild's share, mounted at MGMT_NAS_MOUNT itself: the
         * shares go under it now. */
        slot_t j = { .kind = J_NAS_UMOUNT, .internal = 1 };
        submit(&j);
    }
    for (int i = 0; i < c->n_nas && n < CONFIG_NAS_MAX; ++i) {
        const config_nas_t *e = &c->nas[i];
        if (config_nas_find(c, e->name) != e) continue;     /* a name listed twice: the first */
        /* FTP is not mounted (nas_up.h); one that was SMB or NFS is
         * unmounted below, as a removed share. */
        if (!strcmp(e->type, "ftp")) continue;
        const nas_seen_t *was = NULL;
        for (int k = 0; k < *n_seen && !was; ++k)
            if (!strcmp(seen[k].cfg.name, e->name)) was = &seen[k];
        int changed = was && !nas_same(&was->cfg, e);
        time_t at = was ? was->at : *known ? now : now + 2;
        char mnt[64];
        mgmt_nas_mount_path(e->name, mnt, sizeof mnt);
        if (changed || (now >= at && !sys_nas_mounted(mnt))) {
            slot_t j = { .kind = J_NAS_MOUNT, .internal = 1, .flag = changed };
            snprintf(j.a, sizeof j.a, "%s", e->name);
            snprintf(j.pub.target, sizeof j.pub.target, "%s", e->name);
            submit(&j);
            at = now + g_nas_retry;
        }
        next[n].cfg = *e;
        next[n++].at = at;
    }
    for (int k = 0; k < *n_seen; ++k) {
        int kept = 0;
        for (int i = 0; i < n && !kept; ++i) kept = !strcmp(next[i].cfg.name, seen[k].cfg.name);
        if (!kept) {
            slot_t j = { .kind = J_NAS_UMOUNT, .internal = 1 };
            snprintf(j.a, sizeof j.a, "%s", seen[k].cfg.name);
            snprintf(j.pub.target, sizeof j.pub.target, "%s", seen[k].cfg.name);
            submit(&j);
        }
    }
    memset(seen, 0, sizeof(nas_seen_t) * CONFIG_NAS_MAX);
    memcpy(seen, next, sizeof next[0] * (size_t)n);
    memset(next, 0, sizeof next);
    *n_seen = n;
    *known = 1;
}

/* `path` is `mnt` or under it (an empty `mnt` holds nothing). */
static int path_under(const char *path, const char *mnt)
{
    size_t l = strlen(mnt);
    return l && path[0] && !strncmp(path, mnt, l) && (path[l] == '/' || !path[l]);
}

/* Does the configuration keep recordings or pictures on share `name`
 * (record.path, a target recorded onto, snapshot.path under its mount)?
 * Only such a share is watched for the nas_lost alarm: a share used for
 * backups is wanted only while a backup runs, which says itself when the
 * share is away, and a PC's share that sleeps at night would otherwise
 * raise an alarm every night. */
static int nas_records(const vigil_config_t *c, const char *name)
{
    char mnt[64];
    mgmt_nas_mount_path(name, mnt, sizeof mnt);
    if (path_under(c->record.path, mnt) || path_under(c->snapshot.path, mnt)) return 1;
    for (int i = 0; i < c->n_rec_targets && i < CONFIG_REC_TARGETS; ++i)
        if (!c->rec_target[i].disk[0] && strcmp(c->rec_target[i].role, "read-only") &&
            path_under(c->rec_target[i].path, mnt))
            return 1;
    return 0;
}

/* The port a share's server answers on: the options' port=, else SMB's
 * 445 or NFS's 2049. */
static int nas_port(const config_nas_t *n)
{
    const char *p = strstr(n->options, "port=");
    int port = p && (p == n->options || p[-1] == ',') ? atoi(p + 5) : 0;
    return port > 0 && port < 65536 ? port : !strcmp(n->type, "nfs") ? 2049 : 445;
}

static int g_probing;               /* a probe job is queued or running (g_lock) */

/* Each mounted share recorded onto: does its server still answer? Not
 * the mount itself: a read on a hard NFS mount whose server went away
 * waits for it for ever. */
static int nas_probe_job(char *msg, size_t cap)
{
    vigil_config_t *c;
    cfg_get(&c);
    msg[0] = 0;
    for (int i = 0; c && i < c->n_nas; ++i) {
        const config_nas_t *n = &c->nas[i];
        char mnt[64];
        mgmt_nas_mount_path(n->name, mnt, sizeof mnt);
        if (config_nas_find(c, n->name) != n || !nas_records(c, n->name) || !sys_nas_mounted(mnt)) continue;
        int ok = sys_ops()->reach(n->server, nas_port(n), NAS_PROBE_MS) == 0;
        pthread_mutex_lock(&g_lock);
        int k = nas_slot(n->name, c);
        g_nas[k].misses = ok ? 0 : g_nas[k].misses + 1;
        pthread_mutex_unlock(&g_lock);
        size_t l = strlen(msg);
        snprintf(msg + l, cap - l, "%s%s %s", l ? ", " : "", n->name, ok ? "answers" : "does not answer");
    }
    free(c);
    pthread_mutex_lock(&g_lock);
    g_probing = 0;
    pthread_mutex_unlock(&g_lock);
    if (!msg[0]) snprintf(msg, cap, "no share to ask");
    return 0;
}

static int run_job(slot_t *s, char *msg, size_t cap)
{
    char err[256] = "";
    int rc = -1;
    switch (s->kind) {
    case J_NET: {
        /* The answer to the request that asked for this goes out first. */
        if (g_confirm_secs >= 10) sleep(1);
        char *old = NULL;
        rc = net_apply(&s->net, &old, err, sizeof err);
        /* ifdown took the interface's aliases along, and its VLANs' routes. */
        if (!net_vlan_id(s->net.ifname, NULL, 0)) net_vlans_up(s->net.ifname, 1);
        mgmt_alias_kick();
        if (rc < 0 && old) {
            /* ifup failed: put the old file back at once. */
            char e2[256];
            net_restore(s->net.ifname, old, e2, sizeof e2);
            if (!net_vlan_id(s->net.ifname, NULL, 0)) net_vlans_up(s->net.ifname, 1);
            snprintf(msg, cap, "%.200s; the previous settings are back", err);
            free(old);
            events_push(0, "network: change failed");
            return -1;
        }
        if (rc < 0) {
            /* a VLAN that never came up leaves no file behind */
            char e2[256];
            if (net_vlan_id(s->net.ifname, NULL, 0)) net_vlan_remove(s->net.ifname, e2, sizeof e2);
            snprintf(msg, cap, "%s", err);
            free(old);
            return -1;
        }
        pthread_mutex_lock(&g_lock);
        if (s->confirm) {
            /* A second change before the first was confirmed keeps the
             * first's old file: rolling back goes to what was confirmed. */
            if (!g_pend.active || strcmp(g_pend.ifname, s->net.ifname)) {
                free(g_pend.old_text);
                g_pend.old_text = old;
                g_pend.had_old = old != NULL;
                old = NULL;
            }
            g_pend.active = 1;
            snprintf(g_pend.ifname, sizeof g_pend.ifname, "%s", s->net.ifname);
            g_pend.deadline = mono() + g_confirm_secs;
        }
        pthread_mutex_unlock(&g_lock);
        free(old);
        snprintf(msg, cap, s->confirm ? "applied; undone in %d s unless reached at the new address" : "applied",
                 g_confirm_secs);
        events_push(0, s->confirm ? "network: undone in %d s" : "network changed", g_confirm_secs);
        return 0;
    }
    case J_NET_UP: {
        /* What the firmware's boot leaves to vigild: the speed, the VLANs. */
        char port[NET_PORTS_MAX][16];
        int np = net_ports(port, NET_PORTS_MAX);
        for (int i = 0; i < np; ++i) {
            net_port_up(port[i]);
            net_vlans_up(port[i], 0);
        }
        mgmt_alias_kick();
        return 0;
    }
    case J_VLAN_RM:
        rc = net_vlan_remove(s->net.ifname, err, sizeof err);
        mgmt_alias_kick();
        snprintf(msg, cap, "%s", rc < 0 ? err : "removed");
        if (rc == 0) events_push(0, "network changed");
        return rc;
    case J_WIFI:
        rc = wifi_set(s->a, s->b, s->payload ? s->payload : "", s->c, err, sizeof err);
        if (s->payload) memset(s->payload, 0, strlen(s->payload));
        snprintf(msg, cap, "%s", rc ? err : "joining the network");
        return rc < 0 ? -1 : 0;
    case J_NTP_SYNC:
    case J_NTP_CHECK: {
        char servers[4][64];
        int n;
        ntp_servers(servers, &n);
        rc = ntp_sync(servers, n, err, sizeof err);
        pthread_mutex_lock(&g_lock);
        g_ntp.last_try = time(NULL);
        if (rc == 0) g_ntp.last_ok = g_ntp.last_try;
        snprintf(g_ntp.result, sizeof g_ntp.result, "%.159s", err);
        pthread_mutex_unlock(&g_lock);
        snprintf(msg, cap, "%s", err);
        if (rc < 0 && s->kind == J_NTP_CHECK) vg_log("mgmt: NTP: %s", err);
        return rc;
    }
    case J_NTP_DAEMON:
        rc = ntp_daemon(s->flag, err, sizeof err);
        snprintf(msg, cap, "%s", rc ? err : s->flag ? "ntpd restarted" : "ntpd stopped");
        return rc;
    case J_DDNS: {
        vigil_config_t *c;
        cfg_get(&c);
        rc = c ? ddns_update(&c->ddns, err, sizeof err) : -1;
        free(c);
        svc_set(&g_svc.ddns, rc == 0, err);
        snprintf(msg, cap, "%s", err);
        if (rc < 0 && !s->internal) vg_log("mgmt: DDNS: %s", err);
        return rc;
    }
    case J_SMTP_TEST:
    case J_MAIL: {
        vigil_config_t *c;
        cfg_get(&c);
        char host[64], subj[128];
        host_get(host, sizeof host);
        if (s->kind == J_SMTP_TEST) snprintf(subj, sizeof subj, "vigil on %s: test mail", host);
        else snprintf(subj, sizeof subj, "vigil on %.63s: %.50s", host, s->b);
        const char *body = s->payload ? s->payload : "This is a test mail from vigil. Mail settings work.\n";
        if (c && s->to[0]) snprintf(c->smtp.to, sizeof c->smtp.to, "%s", s->to);
        const char *files[MGMT_MAIL_FILES];
        for (int i = 0; i < s->n_att; ++i) files[i] = s->att[i];
        rc = !c ? -1 : s->n_att ? mail_send_files(&c->smtp, subj, body, files, s->n_att, err, sizeof err)
                                : mail_send(&c->smtp, subj, body, err, sizeof err);
        free(c);
        svc_set(&g_svc.smtp, rc == 0, err);
        snprintf(msg, cap, "%s", err);
        if (rc < 0) vg_log("mgmt: mail: %s", err);
        return rc;
    }
    case J_TG_TEST: {
        vigil_config_t *c;
        cfg_get(&c);
        char host[64], text[160];
        host_get(host, sizeof host);
        snprintf(text, sizeof text, "vigil on %s: a test message. Telegram settings work.", host);
        rc = c ? tg_send(&c->telegram, text, NULL, NULL, NULL, err, sizeof err) : -1;
        free(c);
        svc_set(&g_svc.telegram, rc == 0, err);
        snprintf(msg, cap, "%s", err);
        if (rc < 0) vg_log("mgmt: telegram: %s", err);
        return rc;
    }
    case J_HOOK_TEST: {
        vigil_config_t *c;
        cfg_get(&c);
        const config_hook_t *h = NULL;
        for (int i = 0; c && i < c->n_hooks && !h; ++i)
            if (!strcmp(c->hooks[i].name, s->a)) h = &c->hooks[i];
        char host[64];
        host_get(host, sizeof host);
        hook_vars_t v = { .id = 0, .camera = 0, .name = "", .event = "test", .label = "Test", .state = "test",
                          .time = time(NULL), .detail = "a test request from vigil", .device = host };
        int code = 0;
        if (!h) snprintf(err, sizeof err, "no webhook named %s", s->a);
        rc = h ? hook_fire(h, &v, NULL, &code, err, sizeof err) : -1;
        free(c);
        mgmt_hook_result(s->a, rc == 0, err);
        snprintf(msg, cap, "%s", err);
        if (rc < 0) vg_log("mgmt: webhook %s: %s", s->a, err);
        return rc;
    }
    case J_ALARM:
        rc = http_post_json(s->a, s->payload ? s->payload : "{}", err, sizeof err);
        svc_set(&g_svc.alarm, rc == 0, err);
        snprintf(msg, cap, "%s", err);
        return rc;
    case J_FORMAT: {
        if (same_disk(s->a, s->stamp[0], msg, cap) < 0) return -1;
        int held = hold_for(s->a);
        rc = sys_disk_format(s->a, s->b, err, sizeof err);
        if (held) {
            channels_rec_release();
            logs_release();
        }
        snprintf(msg, cap, "%s", err);
        vg_log("mgmt: format %s as %s: %s", s->a, s->b, err);
        events_push(0, rc ? "disk %s: format failed" : "disk %s formatted", s->a);
        return rc;
    }
    case J_MOUNT:
        rc = sys_disk_mount(s->a, err, sizeof err);
        snprintf(msg, cap, "%s", err);
        vg_log("mgmt: mount %s: %s", s->a, err);
        return rc;
    case J_UNMOUNT: {
        int held = hold_for(s->a);
        rc = sys_disk_unmount(s->a, err, sizeof err);
        /* Unmounted, the hold has nothing left to protect: recording
         * waits for the disk by itself (rec_place). Still busy: it goes
         * on recording there. */
        if (held) {
            channels_rec_release();
            logs_release();
        }
        snprintf(msg, cap, "%s", err);
        vg_log("mgmt: unmount %s: %s", s->a, err);
        return rc;
    }
    case J_SMART:
        rc = smart_job(s->a, msg, cap);
        return rc;
    case J_SCAN:
        return scan_prep_job(s, msg, cap);
    case J_IPCHECK:
        return ip_check(s->a, msg, cap);
    case J_ALIAS:
        return mgmt_alias_job(msg, cap);
    case J_RAID_CREATE:
    case J_RAID_REPLACE:
    case J_RAID_REMOVE:
    case J_RAID_DELETE:
    case J_RAID_ASSEMBLE:
        return raid_job(s, msg, cap);
    case J_NAS_TEST:
        rc = !strcmp(s->nas.type, "ftp") ? nas_up_test(&s->nas, err, sizeof err)
                                          : sys_nas_test(&s->nas, err, sizeof err);
        memset(s->nas.password, 0, sizeof s->nas.password);
        snprintf(msg, cap, "%s", err);
        return rc;
    case J_NAS_MOUNT:
        return nas_mount_job(s->a, s->flag, msg, cap);
    case J_NAS_UMOUNT:
        return nas_umount_job(s->a, msg, cap);
    case J_NAS_PROBE:
        return nas_probe_job(msg, cap);
    }
    snprintf(msg, cap, "unknown job");
    return -1;
}

static void *worker(void *arg)
{
    int q = (int)(intptr_t)arg;
    vg_thread_name("mgmt-q%d", q);
    pthread_mutex_lock(&g_lock);
    while (!g_stop) {
        slot_t *s = NULL;
        for (int i = 0; i < JOBS; ++i) {
            slot_t *j = &g_jobs[i];
            if (j->pub.id && j->queue == q && j->pub.state == JOB_QUEUED && (!s || j->pub.id < s->pub.id)) s = j;
        }
        if (!s) {
            pthread_cond_wait(&g_wake, &g_lock);
            continue;
        }
        s->pub.state = JOB_RUNNING;
        s->pub.started = time(NULL);
        slot_t copy = *s;
        int id = s->pub.id;
        pthread_mutex_unlock(&g_lock);
        char msg[256] = "";
        struct timespec ta, tb;
        clock_gettime(CLOCK_MONOTONIC, &ta);
        int rc = run_job(&copy, msg, sizeof msg);
        clock_gettime(CLOCK_MONOTONIC, &tb);
        if (vg_debug())
            vg_log("mgmt: debug: job %d (%s, %s queue) %s in %ld ms, queued since %ld ms before: %.120s", id,
                   copy.pub.kind, q == Q_SLOW ? "slow" : "io", rc == 0 ? "done" : "failed",
                   (long)((tb.tv_sec - ta.tv_sec) * 1000 + (tb.tv_nsec - ta.tv_nsec) / 1000000),
                   (long)((ta.tv_sec - copy.queued_at.tv_sec) * 1000 + (ta.tv_nsec - copy.queued_at.tv_nsec) / 1000000),
                   msg);
        pthread_mutex_lock(&g_lock);
        /* The slot is still this job's: only finished slots are reused. */
        if (s->pub.id == id) {
            s->pub.state = rc == 0 ? JOB_DONE : JOB_FAILED;
            s->pub.finished = time(NULL);
            s->done_seq = ++g_done_seq;
            snprintf(s->pub.msg, sizeof s->pub.msg, "%s", msg);
            if (s->payload) {
                memset(s->payload, 0, strlen(s->payload));
                free(s->payload);
                s->payload = NULL;
            }
        }
    }
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

/* ---- the timers ----------------------------------------------------------------------- */

/* Events worth a mail: trouble a person must act on. */
static int mail_worthy(const char *text)
{
    static const char *const pre[] = { "REC failed", "REC disk full", "REC waiting for disk", "REC not a disk",
                                       "REC read-only", "REC error", "offline", "down", "no decoder", "RAID",
                                       NULL };
    for (int i = 0; pre[i]; ++i)
        if (!strncmp(text, pre[i], strlen(pre[i]))) return 1;
    /* A share or a disk going bad, not one coming back. */
    size_t l = strlen(text);
    return (!strncmp(text, "NAS ", 4) && l > 9 && !strcmp(text + l - 5, " lost")) ||
           (!strncmp(text, "SMART ", 6) && l > 14 && !strcmp(text + l - 8, " warning"));
}

static void alarm_post(const vigil_config_t *c, cJSON *doc)
{
    char host[64];
    host_get(host, sizeof host);
    cJSON_AddStringToObject(doc, "device", host);
    slot_t j = { .kind = J_ALARM, .internal = 1 };
    snprintf(j.a, sizeof j.a, "http://%.30s:%d", c->alarm.host, c->alarm.port);
    size_t l = strlen(j.a);
    snprintf(j.a + l, sizeof j.a - l, "%s", c->alarm.path);
    j.payload = cJSON_PrintUnformatted(doc);
    cJSON_Delete(doc);
    if (j.payload) submit(&j);
}

/* ---- the system's alarms (alarm.h) ------------------------------------------------------ */

#define WATCH_IF      "eth0"
#define IPCHECK_EVERY 60            /* s between address conflict checks */
#define SMART_EVERY   (6 * 3600)    /* s between SMART reads of each disk */
#define SMART_FIRST   300           /* the first, this long after vigild starts */

#define WATCH_DISKS   16

/* One alarm per share or disk (alarm_report_subject): those told, with
 * their detail. */
typedef struct {
    char name[32];
    char detail[48];                /* the alarm's: "<name>: <why>", cut */
    char why[100];                  /* the log's */
} told_t;

static struct {
    int    net_down, conflict, smart_fail;
    time_t net_at, ip_at, smart_at, smart_read_at, nas_at, probe_at;
    told_t nas_lost[CONFIG_NAS_MAX], disk_warn[WATCH_DISKS];
    int    n_nas_lost, n_disk_warn;
} g_watch;

/* "<name>: <why>", cut to the alarm's detail (the log keeps it whole). */
static void told_set(told_t *t, const char *name, const char *why)
{
    snprintf(t->name, sizeof t->name, "%.16s", name);
    snprintf(t->why, sizeof t->why, "%s", why);
    int room = (int)sizeof t->detail - 3 - (int)strlen(t->name);
    snprintf(t->detail, sizeof t->detail, "%s: %.*s", t->name, room > 0 ? room : 0, why);
}

/* Told set `t` (*n of them) becomes `now` (nn): a stop for each that is
 * no longer in it, a start for each new one; `on_change` says it too
 * (the log, the events). */
static void told_update(int src, told_t *t, int *n, const told_t *now, int nn,
                        void (*on_change)(const told_t *x, int on))
{
    for (int i = 0; i < *n;) {
        int still = 0;
        for (int k = 0; k < nn && !still; ++k) still = !strcmp(now[k].name, t[i].name);
        if (still) {
            ++i;
            continue;
        }
        alarm_report_subject(src, t[i].name, ALARM_ORIG_SYSTEM, ALARM_STOP, NULL);
        on_change(&t[i], 0);
        t[i] = t[--*n];
    }
    for (int k = 0; k < nn; ++k) {
        int known = 0;
        for (int i = 0; i < *n && !known; ++i) known = !strcmp(now[k].name, t[i].name);
        if (known) continue;
        alarm_report_subject(src, now[k].name, ALARM_ORIG_SYSTEM, ALARM_START, now[k].detail);
        on_change(&now[k], 1);
        t[(*n)++] = now[k];
    }
}

static void nas_lost_said(const told_t *x, int on)
{
    if (on) {
        alarmlog_pushf(0, ALARM_NAS_LOST, 1, "%s: %s", x->name, x->why);
        events_push(0, "NAS %.24s lost", x->name);     /* an event's text is short: the why is in the log */
        vg_log("mgmt: network storage %s lost: %s", x->name, x->why);
    } else {
        alarmlog_pushf(0, ALARM_NAS_LOST, 0, "%s: back", x->name);
        events_push(0, "NAS %.24s back", x->name);
        vg_log("mgmt: network storage %s back (or no longer recorded onto)", x->name);
    }
}

/* Why share `n` counts as lost now, into `why` ("" when it does not): not
 * mounted after a mount failed twice in a row (the first try and the
 * retry NAS_RETRY s later, so that a server still booting with the
 * recorder is no alarm), or once after it had been mounted (it dropped);
 * mounted, but its server left NAS_MISSES probes in a row unanswered. */
static void nas_lost_why(const config_nas_t *n, char *why, size_t cap)
{
    char mnt[64];
    why[0] = 0;
    mgmt_nas_mount_path(n->name, mnt, sizeof mnt);
    int mounted = sys_nas_mounted(mnt);
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < NAS_STATES; ++i) {
        if (strcmp(g_nas[i].name, n->name)) continue;
        /* Seen mounted (by this vigild or not): it was up, and the
         * failures before are history; after a drop only new ones count. */
        if (mounted) {
            g_nas[i].fails = 0;
            g_nas[i].was_up = 1;
        }
        if (mounted && g_nas[i].misses >= NAS_MISSES) {
            snprintf(why, cap, "the server does not answer");
        } else if (!mounted && (g_nas[i].fails >= 2 || (g_nas[i].fails && g_nas[i].was_up))) {
            /* "cannot mount //10.0.0.5/rec: the server did not answer": the why. */
            const char *r = g_nas[i].st.result, *c = strstr(r, ": ");
            snprintf(why, cap, "%s", !strncmp(r, "cannot mount ", 13) && c ? c + 2 : r[0] ? r : "not mounted");
        }
    }
    pthread_mutex_unlock(&g_lock);
}

/* Every few seconds, on the timer: the shares recorded onto, each lost
 * one an alarm of its own (nas_lost); their servers asked now and then. */
static void nas_watch(const vigil_config_t *c, time_t now)
{
    if (now - g_watch.nas_at < 2) return;
    g_watch.nas_at = now;
    told_t lost[CONFIG_NAS_MAX];
    int nl = 0, probe = 0;
    for (int i = 0; i < c->n_nas && nl < CONFIG_NAS_MAX; ++i) {
        const config_nas_t *n = &c->nas[i];
        if (config_nas_find(c, n->name) != n) continue;
        if (!strcmp(n->type, "ftp")) {
            /* Uploads that could not connect or log in twice in a row
             * (the retry after the first): lost until a session gets in. */
            nas_up_state_t up;
            if ((config_channels_bits(n->video_cams) || config_channels_bits(n->snap_cams)) && nas_up_status(n->name, &up) == 0 && up.fails >= 2)
                told_set(&lost[nl++], n->name, up.error[0] ? up.error : "the server does not answer");
            continue;
        }
        if (!nas_records(c, n->name)) continue;
        char mnt[64], why[160];
        mgmt_nas_mount_path(n->name, mnt, sizeof mnt);
        probe |= sys_nas_mounted(mnt);
        nas_lost_why(n, why, sizeof why);
        if (!why[0]) continue;
        told_set(&lost[nl++], n->name, why);
    }
    told_update(ALARM_SRC_NAS_LOST, g_watch.nas_lost, &g_watch.n_nas_lost, lost, nl, nas_lost_said);
    if (probe && now - g_watch.probe_at >= NAS_PROBE_EVERY) {
        pthread_mutex_lock(&g_lock);
        int busy = g_probing;
        g_probing = 1;
        pthread_mutex_unlock(&g_lock);
        if (!busy) {
            g_watch.probe_at = now;
            slot_t j = { .kind = J_NAS_PROBE, .internal = 1 };
            if (submit(&j) < 0) {
                pthread_mutex_lock(&g_lock);
                g_probing = 0;
                pthread_mutex_unlock(&g_lock);
            }
        }
    }
}

static int whole_disk(const char *name, sys_disk_t *out, char *err, size_t cap);

static void disk_warn_said(const told_t *x, int on)
{
    /* A change of the verdict is in the alarm log already (smart_alarm);
     * a disk that went is not. */
    char err[96] = "";
    if (on) events_push(0, "SMART %.16s warning", x->name);
    else if (whole_disk(x->name, NULL, err, sizeof err) < 0) alarmlog_pushf(0, ALARM_DISK_SMART, 0, "%s: gone", x->name);
}

static void raid_watch(time_t now);

/* Another device answers for this recorder's address (ARP duplicate
 * address detection, busybox arping -D: 1 when something replied). */
static int ip_check(const char *ifname, char *msg, size_t cap)
{
    char addr[16] = "", mask[16] = "";
    if (sys_ops()->ifaddr(ifname, addr, mask, sizeof addr) < 0 || !addr[0]) {
        snprintf(msg, cap, "%s has no address", ifname);
        return 0;
    }
    char out[256];
    int rc = sys_run(out, sizeof out, 6, "arping", "-D", "-q", "-c", "2", "-w", "3", "-I", ifname, addr, NULL);
    if (rc != 0 && rc != 1) {
        snprintf(msg, cap, "arping: exit %d", rc);
        return -1;
    }
    int conflict = rc == 1;
    if (conflict != g_watch.conflict) {
        g_watch.conflict = conflict;
        char d[48];
        snprintf(d, sizeof d, "%.15s %.15s", ifname, addr);
        alarm_report(ALARM_SRC_IP_CONFLICT, -1, ALARM_ORIG_SYSTEM, conflict ? ALARM_START : ALARM_STOP, d);
        alarmlog_push(0, ALARM_IP_CONFLICT, conflict, d);
        vg_log("mgmt: %s: %s", d, conflict ? "another device answers for this address" : "the address is ours again");
    }
    snprintf(msg, cap, "%s: %s", addr, conflict ? "in use by another device" : "not in use elsewhere");
    return 0;
}

/* Once a second, on the timer thread: the cable, an address conflict
 * (a job), a disk SMART calls failing (read now and then, as a job). */
static void alarm_watch(time_t now, time_t started)
{
    if (!sys_managed()) return;
    if (now - g_watch.net_at >= 2) {
        g_watch.net_at = now;
        char p[96], fl[32];
        snprintf(p, sizeof p, "/sys/class/net/%s/flags", WATCH_IF);
        int present = sys_exists(p);
        int up = present && (strtol(sys_read_line(p, fl, sizeof fl), NULL, 0) & 1) != 0;
        snprintf(p, sizeof p, "/sys/class/net/%s/carrier", WATCH_IF);
        int down = up && sys_read_ll(p, 1) != 1;
        if (down != g_watch.net_down) {
            g_watch.net_down = down;
            alarm_report(ALARM_SRC_NET_DOWN, -1, ALARM_ORIG_SYSTEM, down ? ALARM_START : ALARM_STOP, WATCH_IF);
            alarmlog_push(0, ALARM_NET_DOWN, down, WATCH_IF);
            vg_log("mgmt: %s: %s", WATCH_IF, down ? "no carrier: the cable is out" : "carrier back");
        }
    }
    if (now - g_watch.ip_at >= IPCHECK_EVERY && !g_watch.net_down && sys_have("arping")) {
        g_watch.ip_at = now;
        slot_t j = { .kind = J_IPCHECK, .internal = 1 };
        snprintf(j.a, sizeof j.a, "%s", WATCH_IF);
        submit(&j);
    }
    raid_watch(now);
    if (now - started >= SMART_FIRST && (!g_watch.smart_read_at || now - g_watch.smart_read_at >= SMART_EVERY)) {
        g_watch.smart_read_at = now;
        sys_disk_t d[16];
        int n = sys_disk_list(d, 16, NULL);
        for (int i = 0; i < n; ++i)
            if (!d[i].is_part && !d[i].removable && !d[i].raid && strncmp(d[i].name, "mmcblk", 6) &&
                strncmp(d[i].name, "mtd", 3)) {
                slot_t j = { .kind = J_SMART, .internal = 1 };
                snprintf(j.a, sizeof j.a, "%.31s", d[i].name);
                submit(&j);
            }
    }
    if (now - g_watch.smart_at >= 60) {
        g_watch.smart_at = now;
        sys_disk_t d[16];
        int n = sys_disk_list(d, 16, NULL);
        char bad[64] = "";
        /* A disk whose verdict is Warning: an alarm of its own, until the
         * verdict changes (to failing: disk_error's then) or the disk goes. */
        told_t warn[WATCH_DISKS];
        int nw = 0;
        for (int i = 0; i < n; ++i) {
            smart_info_t *si = d[i].is_part ? NULL : malloc(sizeof *si);
            time_t when;
            if (si && mgmt_smart_cached(d[i].name, si, &when) == 0 && si->available && si->verdict == SMART_FAIL) {
                size_t l = strlen(bad);
                snprintf(bad + l, sizeof bad - l, "%s%.16s SMART failing", l ? ", " : "", d[i].name);
            } else if (si && si->available && si->verdict == SMART_WARN && nw < WATCH_DISKS) {
                told_set(&warn[nw++], d[i].name, si->reason);
            }
            free(si);
        }
        told_update(ALARM_SRC_DISK_WARN, g_watch.disk_warn, &g_watch.n_disk_warn, warn, nw, disk_warn_said);
        int fail = bad[0] != 0;
        if (fail != g_watch.smart_fail) {
            g_watch.smart_fail = fail;
            alarm_report(ALARM_SRC_DISK_ERROR, -1, ALARM_ORIG_SYSTEM, fail ? ALARM_START : ALARM_STOP, bad);
        }
    }
}

void mgmt_alarm_watch_now(void)
{
    pthread_mutex_lock(&g_lock);
    g_watch.net_at = g_watch.ip_at = g_watch.smart_at = g_watch.nas_at = g_watch.probe_at = 0;
    pthread_mutex_unlock(&g_lock);
}

int mgmt_alarm_mail(const char *to, const char *subject, const char *body, const char *const *files, int n)
{
    slot_t j = { .kind = J_MAIL, .internal = 1 };
    snprintf(j.b, sizeof j.b, "%s", subject);
    snprintf(j.to, sizeof j.to, "%s", to ? to : "");
    for (int i = 0; i < n && j.n_att < MGMT_MAIL_FILES; ++i)
        if (files[i] && files[i][0]) snprintf(j.att[j.n_att++], sizeof j.att[0], "%s", files[i]);
    j.payload = strdup(body);
    return j.payload ? submit(&j) : -1;
}

static void alarm_post(const vigil_config_t *c, cJSON *doc);

int mgmt_alarm_post(const char *json)
{
    vigil_config_t *c;
    cfg_get(&c);
    if (!c || !c->alarm.host[0]) {
        free(c);
        return -1;
    }
    cJSON *doc = cJSON_Parse(json);
    if (!doc) {
        free(c);
        return -1;
    }
    alarm_post(c, doc);
    free(c);
    return 0;
}

/* How often freed memory goes back to the system (vg_mem.h): a peak's is
 * there again before the next one. */
#define MEM_BACK_S 20

static void *timer(void *arg)
{
    vg_thread_name("mgmt-timer");
    (void)arg;
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return NULL;
    nas_seen_t *nas_seen = calloc(CONFIG_NAS_MAX, sizeof *nas_seen);
    if (!nas_seen) {
        free(c);
        return NULL;
    }
    int ntp_applied = -1, nas_known = 0, n_nas_seen = 0;
    time_t now0 = mono(), ntp_at = now0 + 30, ddns_at = now0 + 20, beat_at = now0;
    time_t mail_at = 0, started = now0, mem_at = now0 + MEM_BACK_S;
    uint64_t cursor = events_head();
    char mail[MAIL_LINES * 64] = "";
    int mail_n = 0;

    pthread_mutex_lock(&g_lock);
    while (!g_stop) {
        vg_cond_wait_ms(&g_wake, &g_lock, 1000);
        if (g_stop) break;
        time_t now = mono();
        /* A network change nobody confirmed: undone here, not queued
         * behind a format. */
        int revert = g_pend.active && now >= g_pend.deadline;
        char ifname[16];
        char *old = NULL;
        int had_old = 0;
        if (revert) {
            snprintf(ifname, sizeof ifname, "%s", g_pend.ifname);
            old = g_pend.old_text;
            had_old = g_pend.had_old;
            g_pend.old_text = NULL;
            g_pend.active = 0;
        }
        pthread_mutex_unlock(&g_lock);

        /* Recording onto a disk suspended for a scan that is not there
         * (any more): never left so by accident. */
        scan_susp_check();
        if (revert) {
            char err[256];
            int rc = net_restore(ifname, had_old ? old : NULL, err, sizeof err);
            net_vlans_up(ifname, 1);
            mgmt_alias_kick();
            vg_log("mgmt: %s: not reached at its new address in time; previous settings restored%s%s", ifname,
                   rc ? ": " : "", rc ? err : "");
            events_push(0, "network: rolled back");
            oplog_push("", "system", "network_rolled_back", ifname);
            free(old);
        }

        unsigned gen = config_get(c);
        if (sys_managed()) {
            if (mgmt_alias_due(now, gen)) {
                slot_t j = { .kind = J_ALIAS, .internal = 1 };
                if (submit(&j) < 0) mgmt_alias_done();
            }
            if (c->time.ntp != ntp_applied) {
                /* At start only stop a daemon the settings turn off; the
                 * firmware starts it, and restarting it for nothing would
                 * drop its synchronisation. */
                /* A full queue refuses the job: kept unapplied, so the
                 * next tick asks again rather than leaving ntpd as it was. */
                int queued = 1;
                if (ntp_applied >= 0 || !c->time.ntp) {
                    slot_t j = { .kind = J_NTP_DAEMON, .internal = 1, .flag = c->time.ntp };
                    queued = submit(&j) >= 0;
                }
                if (queued) ntp_applied = c->time.ntp;
            }
            if (c->time.ntp && now >= ntp_at) {
                slot_t j = { .kind = J_NTP_CHECK, .internal = 1 };
                submit(&j);
                ntp_at = now + (time_t)c->time.ntp_interval * 60;
            }
            if (c->ddns.enabled && now >= ddns_at) {
                slot_t j = { .kind = J_DDNS, .internal = 1 };
                submit(&j);
                ddns_at = now + (time_t)c->ddns.interval * 60;
            }
            nas_tick(c, nas_seen, &n_nas_seen, &nas_known, now);
            nas_watch(c, now);
            mgmt_reboot_tick(c);
        }

        alarm_watch(now, started);

        if (now >= mem_at) {
            vg_mem_give_back();
            mem_at = now + MEM_BACK_S;
        }

        /* Events: to the alarm center as they come, and the troubling
         * ones by mail, gathered. */
        event_t ev;
        while (events_next(&cursor, &ev)) {
            if (c->alarm.enabled && c->alarm.host[0]) {
                cJSON *d = cJSON_CreateObject();
                cJSON_AddStringToObject(d, "type", "event");
                cJSON_AddNumberToObject(d, "time", (double)ev.time);
                cJSON_AddNumberToObject(d, "camera", ev.ch);
                cJSON_AddStringToObject(d, "text", ev.text);
                alarm_post(c, d);
                beat_at = now + c->alarm.interval;
            }
            if (c->smtp.enabled && mail_worthy(ev.text) && mail_n < MAIL_LINES) {
                char line[96], when[32];
                struct tm tm;
                localtime_r(&ev.time, &tm);
                strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", &tm);
                if (ev.ch) snprintf(line, sizeof line, "%s  CAM%d %s\n", when, ev.ch, ev.text);
                else snprintf(line, sizeof line, "%s  %s\n", when, ev.text);
                size_t l = strlen(mail);
                snprintf(mail + l, sizeof mail - l, "%s", line);
                ++mail_n;
            }
        }
        if (c->alarm.enabled && c->alarm.host[0] && c->alarm.interval && now >= beat_at) {
            cJSON *d = cJSON_CreateObject();
            cJSON_AddStringToObject(d, "type", "heartbeat");
            cJSON_AddNumberToObject(d, "time", (double)time(NULL));
            alarm_post(c, d);
            beat_at = now + c->alarm.interval;
        }
        if (mail_n && c->smtp.enabled && (!mail_at || now - mail_at >= MAIL_GAP)) {
            slot_t j = { .kind = J_MAIL, .internal = 1 };
            snprintf(j.b, sizeof j.b, "%d event%s", mail_n, mail_n > 1 ? "s" : "");
            size_t need = strlen(mail) + 128;
            j.payload = malloc(need);
            if (j.payload) snprintf(j.payload, need, "Events that need attention:\n\n%s", mail);
            submit(&j);
            mail[0] = 0;
            mail_n = 0;
            mail_at = now;
        }
        pthread_mutex_lock(&g_lock);
    }
    pthread_mutex_unlock(&g_lock);
    free(c);
    return NULL;
}

/* ---- life ------------------------------------------------------------------------------- */

int mgmt_start(void)
{
    pthread_mutex_lock(&g_lock);
    if (g_up) {
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    g_stop = 0;
    g_up = 1;
    pthread_mutex_unlock(&g_lock);
    for (int q = 0; q < Q_N; ++q)
        if (pthread_create(&g_workers[q], NULL, worker, (void *)(intptr_t)q) != 0) return -1;
    mgmt_alias_init();
    if (pthread_create(&g_timer, NULL, timer, NULL) != 0) return -1;
    if (mgmt_backup_init() < 0) vg_log("mgmt: cannot start the backup worker");
    mgmt_fw_init();
    if (mgmt_p2p_init() < 0) vg_log("mgmt: cannot start the P2P clients' thread");
    if (mgmt_plugin_init() < 0) vg_log("mgmt: cannot start the plugins' thread");
    if (mgmt_lldp_init() < 0) vg_log("mgmt: cannot start the LLDP thread");
    if (sys_managed() && !sys_fake_files_only()) {
        slot_t j = { .kind = J_NET_UP, .internal = 1 };
        submit(&j);
    }
    vg_log("mgmt: %s", sys_managed() ? "managing this system (OpenIPC)"
                                     : "not an OpenIPC system: network, time and disks are left alone");
    return 0;
}

void mgmt_stop(void)
{
    pthread_mutex_lock(&g_lock);
    if (!g_up) {
        pthread_mutex_unlock(&g_lock);
        return;
    }
    g_stop = 1;
    pthread_cond_broadcast(&g_wake);
    pthread_mutex_unlock(&g_lock);
    /* A backup is cancelled (its file under way removed): it starts
     * again from the page. */
    mgmt_backup_stop();
    /* A surface scan is stopped, not waited for: it can take a day. */
    scan_shutdown();
    /* An upgrade handed over to sysupgrade is left to it. */
    mgmt_fw_shutdown();
    /* A model download stops; its .part continues next time. */
    mgmt_models_shutdown();
    /* The camex clients go with vigild: the next one starts them. */
    mgmt_p2p_shutdown();
    mgmt_plugin_shutdown();
    /* LLDP's shutdown frames: the switches forget this one at once. */
    mgmt_lldp_shutdown();
    /* A job under way (a format) is waited for: stopping halfway through
     * would leave the disk without a filesystem. */
    for (int q = 0; q < Q_N; ++q) pthread_join(g_workers[q], NULL);
    pthread_join(g_timer, NULL);
    mgmt_alias_shutdown();
    pthread_mutex_lock(&g_lock);
    g_up = 0;
    for (int i = 0; i < JOBS; ++i) {
        free(g_jobs[i].payload);
        g_jobs[i].payload = NULL;
    }
    free(g_pend.old_text);
    memset(&g_pend, 0, sizeof g_pend);
    pthread_mutex_unlock(&g_lock);
}

/* ---- network ----------------------------------------------------------------------- */

static uint32_t ip_of(const char *s)
{
    struct in_addr a;
    return inet_pton(AF_INET, s, &a) == 1 ? ntohl(a.s_addr) : 0;
}

/* Two interfaces of one subnet: what goes out where is a toss-up. */
static int net_overlap(const char *a, const char *am, const char *b, const char *bm)
{
    uint32_t m = ip_of(am) & ip_of(bm);
    return a[0] && b[0] && m && (ip_of(a) & m) == (ip_of(b) & m);
}

/* `c` against the wired ports and their VLANs: too many of them, a kernel
 * without, a speed the port has not, a subnet another has. */
static int net_clash(const net_cfg_t *c, char *field, size_t fcap, char *err, size_t cap)
{
    net_cfg_t v[NET_IFACES_MAX];
    char parent[16] = "", port[NET_PORTS_MAX][16];
    int id = net_vlan_id(c->ifname, parent, sizeof parent), n = net_ifaces(v, NET_IFACES_MAX);
    int np = net_ports(port, NET_PORTS_MAX), known = 0, nv = 0, on = 0;
    for (int i = 0; i < n; ++i) {
        known |= !strcmp(v[i].ifname, c->ifname);
        nv += net_vlan_id(v[i].ifname, NULL, 0) != 0;
    }
    for (int i = 0; i < np; ++i) on |= !strcmp(port[i], id ? parent : c->ifname);
    if (!on) {
        snprintf(field, fcap, "interface");
        return snprintf(err, cap, "no such wired port"), -1;
    }
    if (id && !known) {
        snprintf(field, fcap, "vlan");
        if (!net_vlan_supported()) return snprintf(err, cap, "this firmware's kernel has no VLANs"), -1;
        if (nv >= NET_VLANS_MAX) return snprintf(err, cap, "%d VLANs at most", NET_VLANS_MAX), -1;
        field[0] = 0;
    }
    if (c->speed) {
        unsigned can = 0;
        sys_ops()->link_speed(c->ifname, -1, &can);
        if (!(can & (c->speed == 10 ? SYS_LINK_10 : c->speed == 100 ? SYS_LINK_100 : SYS_LINK_1000))) {
            snprintf(field, fcap, "speed");
            snprintf(err, cap, "this port cannot do %d Mb/s", c->speed);
            return -1;
        }
    }
    if (c->dhcp) return 0;
    for (int i = 0; i < n; ++i) {
        if (!strcmp(v[i].ifname, c->ifname)) continue;
        if (v[i].dhcp) {
            v[i].address[0] = v[i].netmask[0] = 0;
            sys_ops()->ifaddr(v[i].ifname, v[i].address, v[i].netmask, sizeof v[i].address);
        }
        if (net_overlap(c->address, c->netmask, v[i].address, v[i].netmask)) {
            snprintf(field, fcap, "address");
            snprintf(err, cap, "in the subnet of %s (%s)", v[i].ifname, v[i].address);
            return -1;
        }
    }
    return 0;
}

int mgmt_net_remove(const char *ifname, char *err, size_t cap)
{
    err[0] = 0;
    if (!sys_managed()) return MGMT_EUNMANAGED;
    net_cfg_t v[NET_IFACES_MAX];
    int n = net_ifaces(v, NET_IFACES_MAX);
    for (int i = 0; i < n; ++i) {
        if (strcmp(v[i].ifname, ifname) || !net_vlan_id(ifname, NULL, 0)) continue;
        /* Its aliases go with it. */
        mgmt_alias_t a[IP_ALIASES_MAX];
        int vnic = 0, na = mgmt_aliases(&vnic, a, IP_ALIASES_MAX), keep = 0;
        for (int k = 0; k < na; ++k)
            if (strcmp(a[k].ifname, ifname)) a[keep++] = a[k];
        char field[32];
        if (keep < na && mgmt_aliases_set(vnic, a, keep, field, sizeof field, err, cap) != MGMT_OK) return MGMT_EFAIL;
        slot_t j = { .kind = J_VLAN_RM, .net = v[i] };
        snprintf(j.pub.target, sizeof j.pub.target, "%s", ifname);
        int job = submit(&j);
        if (job < 0) {
            snprintf(err, cap, "too many changes under way");
            return MGMT_EBUSY;
        }
        oplog_pushf(NULL, NULL, "network_changed", "%s removed", ifname);
        return job;
    }
    snprintf(err, cap, "no such VLAN");
    return MGMT_EINVAL;
}

int mgmt_net_apply(const net_cfg_t *cfg, int confirm, char *field, size_t fcap, char *err, size_t cap)
{
    field[0] = err[0] = 0;
    if (!sys_managed()) return MGMT_EUNMANAGED;
    if (net_validate(cfg, field, fcap, err, cap) < 0) return MGMT_EINVAL;
    if (net_clash(cfg, field, fcap, err, cap) < 0) return MGMT_EINVAL;
    if (net_vlan_id(cfg->ifname, NULL, 0)) confirm = 0;
    slot_t j = { .kind = J_NET, .net = *cfg, .confirm = confirm };
    if (confirm) {
        unsigned char r[16];
        char hex[33] = "";
        if (vg_random(r, sizeof r, VG_RAND_STRONG) == 0)
            for (int i = 0; i < 16; ++i) snprintf(hex + 2 * i, 3, "%02x", r[i]);
        pthread_mutex_lock(&g_lock);
        memcpy(g_net_token, hex, sizeof hex);
        pthread_mutex_unlock(&g_lock);
    }
    snprintf(j.pub.target, sizeof j.pub.target, "%s", cfg->ifname);
    int id = submit(&j);
    if (id < 0) {
        snprintf(err, cap, "too many changes under way");
        return MGMT_EBUSY;
    }
    oplog_pushf(NULL, NULL, "network_changed", "%s%s", cfg->ifname, confirm ? ", undone unless reached" : "");
    return id;
}

void mgmt_set_confirm_secs(int secs) { g_confirm_secs = secs; }
void mgmt_set_nas_retry(int secs) { g_nas_retry = secs > 0 ? secs : NAS_RETRY; }

int mgmt_net_pending(char *ifname, size_t cap, int *secs_left)
{
    pthread_mutex_lock(&g_lock);
    int a = g_pend.active;
    if (a) {
        if (ifname) snprintf(ifname, cap, "%s", g_pend.ifname);
        if (secs_left) {
            long left = (long)(g_pend.deadline - mono());
            *secs_left = left < 0 ? 0 : (int)left;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return a;
}

int mgmt_net_confirm(void)
{
    pthread_mutex_lock(&g_lock);
    int a = g_pend.active;
    if (a) {
        free(g_pend.old_text);
        memset(&g_pend, 0, sizeof g_pend);
    }
    pthread_mutex_unlock(&g_lock);
    if (a) {
        vg_log("mgmt: network settings confirmed");
        events_push(0, "network: confirmed");
        oplog_push(NULL, NULL, "network_confirmed", NULL);
    }
    return a ? 0 : -1;
}

void mgmt_net_token(char *out, size_t cap)
{
    pthread_mutex_lock(&g_lock);
    snprintf(out, cap, "%s", g_net_token);
    pthread_mutex_unlock(&g_lock);
}

int mgmt_net_reached(const char *local, const char *token)
{
    char ifname[16], addr[16] = "", mask[16];
    pthread_mutex_lock(&g_lock);
    int ok = g_pend.active && (!token || (g_net_token[0] && !strcmp(token, g_net_token)));
    snprintf(ifname, sizeof ifname, "%s", g_pend.ifname);
    pthread_mutex_unlock(&g_lock);
    if (!ok || !local) return 0;
    if (!strncasecmp(local, "::ffff:", 7)) local += 7;
    if (sys_ops()->ifaddr(ifname, addr, mask, sizeof addr) < 0 || strcmp(addr, local)) return 0;
    if (mgmt_net_confirm() < 0) return 0;
    vg_log("mgmt: %s: reached at %s", ifname, addr);
    return 1;
}

int mgmt_net_revert(void)
{
    /* The timer does it at once. */
    pthread_mutex_lock(&g_lock);
    int a = g_pend.active;
    if (a) g_pend.deadline = 0;
    pthread_cond_broadcast(&g_wake);
    pthread_mutex_unlock(&g_lock);
    return a ? 0 : -1;
}

int mgmt_wifi_set(const char *ifname, const char *ssid, const char *password, const char *profile, char *err,
                  size_t cap)
{
    if (!sys_managed()) return MGMT_EUNMANAGED;
    slot_t j = { .kind = J_WIFI };
    oplog_pushf(NULL, NULL, "wifi_changed", "%s: network %s", ifname, ssid);
    snprintf(j.a, sizeof j.a, "%s", ifname);
    snprintf(j.c, sizeof j.c, "%s", profile ? profile : "");
    snprintf(j.b, sizeof j.b, "%s", ssid);
    snprintf(j.pub.target, sizeof j.pub.target, "%s", ifname);
    j.payload = strdup(password);
    int id = submit(&j);
    if (id < 0) snprintf(err, cap, "too many changes under way");
    return id < 0 ? MGMT_EBUSY : id;
}

int mgmt_lte_profile(const char *profile, char *err, size_t cap)
{
    if (!sys_managed()) return MGMT_EUNMANAGED;
    return lte_set_profile(profile, err, cap) < 0 ? MGMT_EINVAL : MGMT_OK;
}

/* ---- time and name ----------------------------------------------------------------- */

void mgmt_ntp_status(mgmt_ntp_status_t *st)
{
    pthread_mutex_lock(&g_lock);
    *st = g_ntp;
    pthread_mutex_unlock(&g_lock);
}

int mgmt_time_set(const char *zone, const char *tz, int set_clock, time_t t, char *err, size_t cap)
{
    err[0] = 0;
    if (!sys_managed()) return MGMT_EUNMANAGED;
    if ((zone && *zone) || (tz && *tz)) {
        if (clock_set_zone(zone, tz, err, cap) < 0) return MGMT_EINVAL;
        vg_log("mgmt: time zone %s", zone && *zone ? zone : tz);
        oplog_push(NULL, NULL, "time_zone_set", zone && *zone ? zone : tz);
    }
    if (set_clock) {
        if (clock_set(t, err, cap) < 0) return MGMT_EINVAL;
        vg_log("mgmt: clock set");
        events_push(0, "clock set");
        oplog_pushf(NULL, NULL, "clock_set", "%lld", (long long)t);
    }
    return MGMT_OK;
}

int mgmt_ntp_set(int enabled, char servers[][64], int n, int interval_min, char *err, size_t cap)
{
    err[0] = 0;
    if (!sys_managed()) return MGMT_EUNMANAGED;
    sys_clock_t now;
    clock_read(&now);
    int changed = n != now.n_servers;
    for (int i = 0; i < n && !changed; ++i) changed = strcmp(servers[i], now.servers[i]) != 0;
    if (n && changed && ntp_set_servers(servers, n, err, cap) < 0) return MGMT_EINVAL;
    if (changed) oplog_pushf(NULL, NULL, "ntp_servers_set", "%d server(s)%s%s", n, n ? ": " : "", n ? servers[0] : "");
    cJSON *d = cJSON_CreateObject();
    cJSON_AddBoolToObject(d, "ntp", enabled);
    cJSON_AddNumberToObject(d, "ntp_interval", interval_min);
    char *body = cJSON_PrintUnformatted(d);
    cJSON_Delete(d);
    schema_errors_t e = { 0 };
    config_rc_t rc = body ? config_put_json("time", body, strlen(body), &e) : CONFIG_EIO;
    free(body);
    if (rc != CONFIG_OK && rc != CONFIG_EUNSYNCED) {
        snprintf(err, cap, "%s%s%s", e.n ? e.e[0].path : "", e.n && e.e[0].path[0] ? ": " : "",
                 e.n ? e.e[0].msg : "cannot save");
        return rc == CONFIG_EINVAL ? MGMT_EINVAL : MGMT_EFAIL;
    }
    /* New servers reach a running ntpd only through a restart; on/off
     * is the timer's (it follows time.ntp). */
    if (changed && enabled) {
        slot_t j = { .kind = J_NTP_DAEMON, .flag = 1 };
        submit(&j);
    }
    return MGMT_OK;
}

int mgmt_ntp_sync(void)
{
    if (!sys_managed()) return MGMT_EUNMANAGED;
    slot_t j = { .kind = J_NTP_SYNC };
    return submit(&j);
}

/* ---- reboot and shutdown --------------------------------------------------------------- */

static int g_power;                     /* mgmt_power_t; set once, read by the main loop */

int mgmt_power_request(mgmt_power_t what)
{
    if (what != MGMT_POWER_REBOOT && what != MGMT_POWER_OFF && what != MGMT_POWER_FACTORY) return MGMT_EINVAL;
    if (!sys_managed()) return MGMT_EUNMANAGED;
    /* A reboot never takes the place of a shutdown or a factory reset
     * already asked for: one asked for by a timer (the scheduled reboot,
     * the split set at start) would otherwise undo the user's. The
     * requests come from the API, the UI and the timers' threads: one at
     * a time, the action stored last as before (logged first). */
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    int was = __atomic_load_n(&g_power, __ATOMIC_SEQ_CST);
    if (what == MGMT_POWER_REBOOT && (was == MGMT_POWER_OFF || was == MGMT_POWER_FACTORY)) {
        pthread_mutex_unlock(&lock);
        return MGMT_EBUSY;
    }
    static const char *const asked[] = { "", "reboot", "shutdown", "factory reset" };
    static const char *const doing[] = { "", "rebooting", "shutting down", "factory reset: rebooting" };
    vg_log("%s asked for", asked[what]);
    static const char *const action[] = { "", "reboot", "shutdown", "factory_reset" };
    oplog_push(NULL, NULL, action[what], NULL);
    events_push(0, "%s", doing[what]);
    __atomic_store_n(&g_power, (int)what, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&lock);
    return MGMT_OK;
}

/* sysupgrade, run by firstboot, asks vigild to stop: it has nothing left
 * to close. */
static void factory_term(int sig)
{
    (void)sig;
    _exit(0);
}

mgmt_power_t mgmt_power_pending(void) { return (mgmt_power_t)__atomic_load_n(&g_power, __ATOMIC_SEQ_CST); }

void mgmt_power_clear(void) { __atomic_store_n(&g_power, (int)MGMT_POWER_NONE, __ATOMIC_SEQ_CST); }

int mgmt_power_run(mgmt_power_t what)
{
    if (what == MGMT_POWER_NONE) return -1;
    /* The recordings were closed by the stop; the disks get them now. */
    sync();
    /* A fake system (the tests' VIGIL_SYS_ROOT) with the real runner: the
     * reboot would be the host's. */
    if (sys_fake_files_only()) {
        vg_log("%s: not on a fake system (%s)", what == MGMT_POWER_OFF ? "shutdown" : "reboot", sys_root());
        return -1;
    }
    char out[256];
    if (what == MGMT_POWER_FACTORY) {
        /* OpenIPC's own reset: firstboot is sysupgrade -n, which erases
         * the overlay (rootfs_data) and reboots. It stops vigild on its
         * way (S95vigil stop), so it runs in a session of its own with its
         * output in a file, and vigild then simply goes. A firstboot that
         * ends instead refused before erasing anything: the board reboots
         * as it was. The disks are not touched. */
        static const char *const argv[] = { "firstboot", NULL };
        pid_t pid = sys_ops()->spawn ? sys_ops()->spawn(argv, MGMT_FACTORY_LOG) : -1;
        if (pid < 0) {
            vg_log("firstboot: cannot start it: %s; rebooting with the settings as they were", strerror(errno));
        } else {
            signal(SIGTERM, factory_term);
            int st = 0;
            pid_t r = 0;
            for (int i = 0; i < 600 && r == 0; ++i) {
                r = waitpid(pid, &st, WNOHANG);
                if (r == 0) usleep(100 * 1000);
            }
            if (r == 0) return 0;           /* still at it after a minute: it has the board */
            char log[512] = "";
            sys_read(MGMT_FACTORY_LOG, log, sizeof log);
            sys_trim(log);
            const char *last = strrchr(log, '\n');
            vg_log("firstboot ended (%s %d) without a reset: %s; rebooting with the settings as they were",
                   r > 0 && WIFEXITED(st) ? "exit status" : "signal",
                   r > 0 && WIFEXITED(st) ? WEXITSTATUS(st) : r > 0 ? WTERMSIG(st) : -1, last ? last + 1 : log);
        }
        what = MGMT_POWER_REBOOT;
    }
    const char *prog = what == MGMT_POWER_REBOOT ? "reboot" : "poweroff";
    int rc = sys_run(out, sizeof out, 30, prog, NULL);
    if (rc != 0) vg_log("%s: exit status %d: %s", prog, rc, out);
    return rc == 0 ? 0 : -1;
}

int mgmt_hostname_set(const char *name, char *err, size_t cap)
{
    if (!sys_managed()) return MGMT_EUNMANAGED;
    if (host_set(name, err, cap) < 0) return MGMT_EINVAL;
    vg_log("mgmt: host name %s", name);
    oplog_push(NULL, NULL, "hostname_set", name);
    return MGMT_OK;
}

/* ---- services ---------------------------------------------------------------------- */

void mgmt_services(mgmt_services_t *s)
{
    pthread_mutex_lock(&g_lock);
    *s = g_svc;
    pthread_mutex_unlock(&g_lock);
}

int mgmt_ddns_update(void)
{
    slot_t j = { .kind = J_DDNS };
    return submit(&j);
}

int mgmt_smtp_test(void)
{
    slot_t j = { .kind = J_SMTP_TEST };
    return submit(&j);
}

int mgmt_telegram_test(void)
{
    slot_t j = { .kind = J_TG_TEST };
    return submit(&j);
}

void mgmt_telegram_result(int ok, const char *msg) { svc_set(&g_svc.telegram, ok, msg); }

int mgmt_hook_test(const char *name)
{
    if (!name || !*name || strlen(name) >= 24) return -1;
    slot_t j = { .kind = J_HOOK_TEST };
    snprintf(j.a, sizeof j.a, "%s", name);
    return submit(&j);
}

void mgmt_hook_result(const char *name, int ok, const char *msg)
{
    pthread_mutex_lock(&g_lock);
    int k = 0;
    while (k < g_svc.n_hooks && strcmp(g_svc.hook_name[k], name)) ++k;
    if (k == g_svc.n_hooks) {
        if (k == CONFIG_HOOKS) {
            /* More names than hooks: one renamed or removed since; its row goes. */
            memmove(&g_svc.hook[0], &g_svc.hook[1], sizeof g_svc.hook[0] * (CONFIG_HOOKS - 1));
            memmove(&g_svc.hook_name[0], &g_svc.hook_name[1], sizeof g_svc.hook_name[0] * (CONFIG_HOOKS - 1));
            k = CONFIG_HOOKS - 1;
        } else {
            ++g_svc.n_hooks;
        }
        snprintf(g_svc.hook_name[k], sizeof g_svc.hook_name[k], "%s", name);
    }
    g_svc.hook[k].last = time(NULL);
    g_svc.hook[k].ok = ok;
    snprintf(g_svc.hook[k].result, sizeof g_svc.hook[k].result, "%s", msg);
    pthread_mutex_unlock(&g_lock);
}

/* ---- disks ------------------------------------------------------------------------- */

int mgmt_disks(sys_disk_t *out, int max)
{
    vigil_config_t *c;
    cfg_get(&c);
    int n = sys_disk_list(out, max, c && c->record.path[0] ? c->record.path : NULL);
    free(c);
    /* A recording target's disk records too (record_targets). */
    for (int i = 0; i < n; ++i) {
        if (!out[i].mnt[0] || strcmp(out[i].state, "mounted") || !rec_store_under(out[i].mnt)) continue;
        snprintf(out[i].state, sizeof out[i].state, "recording");
        for (int k = i; k-- > 0;)
            if (!out[k].is_part) {
                if (out[i].is_part && !strcmp(out[k].name, out[i].parent)) snprintf(out[k].state, sizeof out[k].state, "recording");
                break;
            }
    }
    return n;
}

static int disk_job(jkind_t kind, const char *name, const char *fs, char *err, size_t cap)
{
    slot_t j = { .kind = kind };
    snprintf(j.a, sizeof j.a, "%s", name);
    snprintf(j.b, sizeof j.b, "%s", fs ? fs : "");
    if (kind == J_FORMAT && stamp_of(name, &j.stamp[0], err, cap) < 0) return MGMT_EINVAL;
    snprintf(j.pub.target, sizeof j.pub.target, "%s", name);
    /* One disk job at a time for a disk. */
    pthread_mutex_lock(&g_lock);
    int busy = 0;
    for (int i = 0; i < JOBS; ++i)
        busy |= g_jobs[i].pub.id && g_jobs[i].pub.state < JOB_DONE && !strcmp(g_jobs[i].pub.target, name) &&
                disk_kind(g_jobs[i].kind);
    pthread_mutex_unlock(&g_lock);
    if (busy) {
        snprintf(err, cap, "%s is busy with another change", name);
        return MGMT_EBUSY;
    }
    /* A backup writing to it: the files would be cut short. */
    if (kind == J_FORMAT || kind == J_UNMOUNT) {
        char mnts[8][128];
        int nm = sys_disk_mounts(name, mnts, 8);
        for (int i = 0; i < nm; ++i) {
            char p[256];
            if (bak_busy(sys_path(p, sizeof p, mnts[i]))) {
                snprintf(err, cap, "a backup is writing to %.100s: wait for it or cancel it", mnts[i]);
                return MGMT_EBUSY;
            }
        }
    }
    /* A scan reads the disk under the format; a written one has no
     * filesystem left to mount. */
    int scan = scan_active(disk_of(name));
    if (scan >= 0 && (kind == J_FORMAT || scan == SCAN_WRITE)) {
        snprintf(err, cap, "a surface scan (%s) of %s is under way: stop it first", scan_mode_name(scan),
                 disk_of(name));
        return MGMT_EBUSY;
    }
    int id = submit(&j);
    if (id < 0) {
        snprintf(err, cap, "too many changes under way");
        return MGMT_EBUSY;
    }
    if (kind == J_FORMAT) oplog_pushf(NULL, NULL, "disk_format", "%s as %s", name, fs);
    else oplog_push(NULL, NULL, kind == J_MOUNT ? "disk_mount" : "disk_unmount", name);
    return id;
}

int mgmt_disk_busy(char *what, size_t cap)
{
    int busy = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < JOBS && !busy; ++i)
        if (g_jobs[i].pub.id && g_jobs[i].pub.state < JOB_DONE && disk_kind(g_jobs[i].kind)) {
            busy = 1;
            if (what) snprintf(what, cap, "%s of %s", g_jobs[i].pub.kind, g_jobs[i].pub.target);
        }
    pthread_mutex_unlock(&g_lock);
    return busy;
}

int mgmt_disk_format(const char *name, const char *fs, const char *confirm, char *err, size_t cap)
{
    err[0] = 0;
    if (!sys_managed()) return MGMT_EUNMANAGED;
    if (!confirm || strcmp(confirm, name) != 0) {
        snprintf(err, cap, "confirm must be the disk's name (%.31s)", name);
        return MGMT_EINVAL;
    }
    char fss[4][8];
    int n = sys_disk_formats(fss, 4), ok = 0;
    for (int i = 0; i < n; ++i) ok |= !strcmp(fss[i], fs);
    if (!ok) {
        snprintf(err, cap, "this firmware cannot make %.16s", fs);
        return MGMT_EINVAL;
    }
    if (sys_disk_can_format(name, err, cap) < 0) return MGMT_EINVAL;
    return disk_job(J_FORMAT, name, fs, err, cap);
}

int mgmt_disk_mount(const char *name, char *err, size_t cap)
{
    err[0] = 0;
    if (!sys_managed()) return MGMT_EUNMANAGED;
    return disk_job(J_MOUNT, name, NULL, err, cap);
}

int mgmt_disk_unmount(const char *name, char *err, size_t cap)
{
    err[0] = 0;
    if (!sys_managed()) return MGMT_EUNMANAGED;
    sys_disk_t *d = calloc(SYS_DISK_MAX, sizeof *d);
    int n = d ? sys_disk_list(d, SYS_DISK_MAX, NULL) : 0, sys = 0, found = 0;
    for (int i = 0; i < n; ++i)
        if (!strcmp(d[i].name, name)) found = 1, sys = d[i].system;
    free(d);
    if (!found || sys) {
        snprintf(err, cap, found ? "%.31s holds the system" : "no disk %.31s", name);
        return MGMT_EINVAL;
    }
    return disk_job(J_UNMOUNT, name, NULL, err, cap);
}

/* ---- RAID (sys_raid.h) ------------------------------------------------------------------
 * An array is made, repaired and deleted by jobs on the slow queue, like a
 * format; the timer watches the arrays (raid_watch): their state changes
 * as events, a degraded or failed one as the raid_degraded alarm, and the
 * arrays whose members are there but which are not running assembled and
 * mounted. */

#define RAID_EVERY      5           /* s between looks at the arrays */
#define RAID_LOOSE      30          /* s between looks for members to assemble */
#define RAID_RETRY      300         /* s before the same members are tried again */

/* Recording and the logs off `name`'s mounts, and those unmounted. 0, or
 * -1 with err. */
static int disk_off(const char *name, char *err, size_t cap)
{
    char mnts[8][128];
    if (!sys_disk_mounts(name, mnts, 8)) return 0;
    int held = hold_for(name);
    int rc = sys_disk_unmount(name, err, cap);
    if (held) {
        channels_rec_release();
        logs_release();
    }
    return rc;
}

/* The disk a job erases taken as it is now (sys_disk_stamp), when the
 * job is asked for: 0, or -1 with err. */
static int stamp_of(const char *name, uint64_t *stamp, char *err, size_t cap)
{
    if (sys_disk_stamp(name, stamp) == 0) return 0;
    snprintf(err, cap, "there is no disk %.31s", name);
    return -1;
}

/* Still that disk, just before it is erased: the job waited in the
 * queue (behind a format, a share's mount), and a disk unplugged in the
 * meantime leaves its name to the next one plugged in. 0, or -1 with
 * msg: nothing is done to a disk nobody chose. */
static int same_disk(const char *name, uint64_t stamp, char *msg, size_t cap)
{
    uint64_t now;
    if (sys_disk_stamp(name, &now) == 0 && now == stamp) return 0;
    snprintf(msg, cap, "%.31s is not the disk it was when this was asked (unplugged, or another disk has its name "
                       "now): nothing was done to it", name);
    vg_log("mgmt: %s", msg);
    return -1;
}

static int raid_job(const slot_t *s, char *msg, size_t cap)
{
    char err[256] = "";
    int rc = -1;
    switch (s->kind) {
    case J_RAID_CREATE: {
        /* b: the disks, "sdb,sdc"; a: the level; c: the filesystem. */
        char list[sizeof s->b], md[16] = "";
        const char *disks[SYS_RAID_MEMBERS];
        int n = 0;
        snprintf(list, sizeof list, "%s", s->b);
        for (char *save = NULL, *t = strtok_r(list, ",", &save); t && n < SYS_RAID_MEMBERS; t = strtok_r(NULL, ",", &save))
            disks[n++] = t;
        for (int i = 0; i < n; ++i)
            if (same_disk(disks[i], s->stamp[i], msg, cap) < 0) return -1;
        for (int i = 0; i < n; ++i)
            if (disk_off(disks[i], err, sizeof err) < 0) {
                snprintf(msg, cap, "%s", err);
                return -1;
            }
        for (int i = 0; i < n; ++i)
            if (same_disk(disks[i], s->stamp[i], msg, cap) < 0) return -1;
        rc = sys_raid_create(s->a, disks, n, md, sizeof md, err, sizeof err);
        vg_log("mgmt: RAID: %s", err);
        if (rc < 0) {
            snprintf(msg, cap, "%s", err);
            events_push(0, "RAID: %s of %s not made", s->a, s->b);
            return -1;
        }
        events_push(0, "RAID %s: made (%s of %s)", md, s->a, s->b);
        raid_fresh_add(md);
        char fmsg[256];
        rc = sys_disk_format(md, s->c, fmsg, sizeof fmsg);
        vg_log("mgmt: format %s as %s: %s", md, s->c, fmsg);
        snprintf(msg, cap, "%.120s; %.120s", err, fmsg);
        return rc;
    }
    case J_RAID_REPLACE: {
        /* a: the array; b: the disk to add; c: the member it replaces ("": a missing or failed one). */
        if (same_disk(s->b, s->stamp[0], msg, cap) < 0) return -1;
        if (disk_off(s->b, err, sizeof err) < 0) {
            snprintf(msg, cap, "%s", err);
            return -1;
        }
        if (same_disk(s->b, s->stamp[0], msg, cap) < 0) return -1;
        if (s->c[0]) {
            sys_raid_t a;
            int gone = 1;
            if (sys_raid_get(s->a, &a) == 0)
                for (int i = 0; i < a.n_members; ++i)
                    if (!strcmp(a.m[i].name, s->c)) gone = 0;
            if (!gone && sys_raid_remove(s->a, s->c, err, sizeof err) < 0) {
                snprintf(msg, cap, "%s", err);
                return -1;
            }
        }
        rc = sys_raid_add(s->a, s->b, err, sizeof err);
        snprintf(msg, cap, "%s", err);
        vg_log("mgmt: RAID: %s", err);
        if (rc == 0) events_push(0, "RAID %s: %s added", s->a, s->b);
        return rc;
    }
    case J_RAID_REMOVE:
        rc = sys_raid_remove(s->a, s->b, err, sizeof err);
        snprintf(msg, cap, "%s", err);
        vg_log("mgmt: RAID: %s", err);
        if (rc == 0) events_push(0, "RAID %s: %s taken out", s->a, s->b[0] ? s->b : "failed members");
        return rc;
    case J_RAID_DELETE:
        if (disk_off(s->a, err, sizeof err) < 0) {
            snprintf(msg, cap, "%s", err);
            return -1;
        }
        rc = sys_raid_delete(s->a, err, sizeof err);
        snprintf(msg, cap, "%s", err);
        vg_log("mgmt: RAID: %s", err);
        if (rc == 0) events_push(0, "RAID %s: deleted", s->a);
        return rc;
    case J_RAID_ASSEMBLE:
        rc = sys_raid_assemble(err, sizeof err);
        snprintf(msg, cap, "%s", err);
        vg_log("mgmt: RAID: assembly: %s", err);
        return rc;
    default:
        break;
    }
    snprintf(msg, cap, "unknown job");
    return -1;
}

/* A RAID job, unless one already runs (one at a time: each reads the
 * disks and arrays as they are when it starts). */
static int raid_submit(slot_t *j, const char *what, const char *detail, char *err, size_t cap)
{
    pthread_mutex_lock(&g_lock);
    int busy = 0;
    for (int i = 0; i < JOBS; ++i)
        busy |= g_jobs[i].pub.id && g_jobs[i].pub.state < JOB_DONE && g_jobs[i].kind >= J_RAID_CREATE &&
                g_jobs[i].kind <= J_RAID_ASSEMBLE && !g_jobs[i].internal;
    pthread_mutex_unlock(&g_lock);
    if (busy) {
        snprintf(err, cap, "another RAID change is under way");
        return MGMT_EBUSY;
    }
    int id = submit(j);
    if (id < 0) {
        snprintf(err, cap, "too many changes under way");
        return MGMT_EBUSY;
    }
    oplog_push(NULL, NULL, what, detail);
    return id;
}

/* A disk the scan holds, or a backup writes to: not one to take. */
static int disk_free_of_work(const char *name, char *err, size_t cap)
{
    if (scan_active(disk_of(name)) >= 0) {
        snprintf(err, cap, "a surface scan of %s is under way: stop it first", disk_of(name));
        return -1;
    }
    char mnts[8][128];
    int nm = sys_disk_mounts(name, mnts, 8);
    for (int i = 0; i < nm; ++i) {
        char p[256];
        if (bak_busy(sys_path(p, sizeof p, mnts[i]))) {
            snprintf(err, cap, "a backup is writing to %.100s: wait for it or cancel it", mnts[i]);
            return -1;
        }
    }
    return 0;
}

int mgmt_raid_list(sys_raid_t *out, int max) { return sys_raid_list(out, max); }

int mgmt_raid_create(const char *level, const char *const *disks, int n, const char *fs, const char *confirm,
                     char *err, size_t cap)
{
    err[0] = 0;
    if (!sys_managed()) return MGMT_EUNMANAGED;
    if (sys_raid_supported(err, cap) < 0) return MGMT_EINVAL;
    int min = sys_raid_min_disks(level);
    char lv[8][8];
    int nl = sys_raid_levels(lv, 8), known = 0;
    for (int i = 0; i < nl; ++i) known |= !strcmp(lv[i], level ? level : "");
    if (!min || !known) {
        snprintf(err, cap, "%.16s: not a level this system makes", level ? level : "");
        return MGMT_EINVAL;
    }
    if (n < min || n > SYS_RAID_MEMBERS) {
        snprintf(err, cap, "%s takes %d to %d disks", level, min, SYS_RAID_MEMBERS);
        return MGMT_EINVAL;
    }
    if (!strcmp(level, "raid10") && n % 2) {
        snprintf(err, cap, "raid10 takes an even number of disks (mirrored pairs)");
        return MGMT_EINVAL;
    }
    char fss[4][8];
    int nf = sys_disk_formats(fss, 4), fs_ok = 0;
    if (!fs || !*fs) fs = nf ? fss[0] : "";
    for (int i = 0; i < nf; ++i) fs_ok |= !strcmp(fss[i], fs);
    if (!fs_ok) {
        snprintf(err, cap, "this firmware cannot make %.16s", fs);
        return MGMT_EINVAL;
    }
    slot_t j = { .kind = J_RAID_CREATE };
    size_t l = 0;
    for (int i = 0; i < n; ++i) {
        for (int k = 0; k < i; ++k)
            if (!strcmp(disks[i], disks[k])) {
                snprintf(err, cap, "%.31s is named twice", disks[i]);
                return MGMT_EINVAL;
            }
        if (sys_raid_can_use(disks[i], err, cap) < 0 || disk_free_of_work(disks[i], err, cap) < 0 ||
            stamp_of(disks[i], &j.stamp[i], err, cap) < 0)
            return MGMT_EINVAL;
        l += (size_t)snprintf(j.b + l, sizeof j.b - l, "%s%.31s", i ? "," : "", disks[i]);
        if (l >= sizeof j.b) {
            snprintf(err, cap, "too many disks");
            return MGMT_EINVAL;
        }
    }
    /* What will be erased, named again by whoever asked. */
    if (!confirm || strcmp(confirm, j.b)) {
        snprintf(err, cap, "confirm with the disks' names (%.60s): everything on them is erased", j.b);
        return MGMT_EINVAL;
    }
    snprintf(j.a, sizeof j.a, "%s", level);
    snprintf(j.c, sizeof j.c, "%s", fs);
    snprintf(j.pub.target, sizeof j.pub.target, "%.31s", j.b);
    char d[160];
    snprintf(d, sizeof d, "%s of %s, %s", level, j.b, fs);
    return raid_submit(&j, "raid_create", d, err, cap);
}

int mgmt_raid_replace(const char *md, const char *member, const char *disk, char *err, size_t cap)
{
    err[0] = 0;
    if (!sys_managed()) return MGMT_EUNMANAGED;
    sys_raid_t a;
    if (sys_raid_get(md, &a) < 0) {
        snprintf(err, cap, "there is no array %.15s", md ? md : "");
        return MGMT_EINVAL;
    }
    if (!strcmp(a.level, "raid0") || !strcmp(a.level, "linear")) {
        snprintf(err, cap, "%s (%s) keeps no copy: nothing can be rebuilt onto a disk", md, a.level);
        return MGMT_EINVAL;
    }
    if (a.state == RAID_FAILED || a.state == RAID_INACTIVE) {
        snprintf(err, cap, "%s is %s: nothing to rebuild from", md, sys_raid_state_name(a.state));
        return MGMT_EINVAL;
    }
    if (member && *member) {
        const sys_raid_member_t *m = NULL;
        for (int i = 0; i < a.n_members; ++i)
            if (!strcmp(a.m[i].name, member)) m = &a.m[i];
        if (!m) {
            snprintf(err, cap, "%.31s is not in %s", member, md);
            return MGMT_EINVAL;
        }
        if (m->state == RAID_M_OK && !sys_raid_survives_without(&a, member)) {
            snprintf(err, cap, "%s cannot do without %.31s while it is rebuilt: replace a failed one first", md,
                     member);
            return MGMT_EINVAL;
        }
    }
    slot_t j = { .kind = J_RAID_REPLACE };
    if (sys_raid_can_use(disk, err, cap) < 0 || disk_free_of_work(disk, err, cap) < 0 ||
        stamp_of(disk, &j.stamp[0], err, cap) < 0)
        return MGMT_EINVAL;
    snprintf(j.a, sizeof j.a, "%s", md);
    snprintf(j.b, sizeof j.b, "%s", disk);
    snprintf(j.c, sizeof j.c, "%s", member ? member : "");
    snprintf(j.pub.target, sizeof j.pub.target, "%s", md);
    char d[96];
    snprintf(d, sizeof d, "%s: %.31s%s%.31s", md, disk, j.c[0] ? " for " : "", j.c);
    return raid_submit(&j, "raid_replace", d, err, cap);
}

int mgmt_raid_remove(const char *md, const char *member, char *err, size_t cap)
{
    err[0] = 0;
    if (!sys_managed()) return MGMT_EUNMANAGED;
    sys_raid_t a;
    if (sys_raid_get(md, &a) < 0) {
        snprintf(err, cap, "there is no array %.15s", md ? md : "");
        return MGMT_EINVAL;
    }
    const sys_raid_member_t *m = NULL;
    for (int i = 0; member && *member && i < a.n_members; ++i)
        if (!strcmp(a.m[i].name, member)) m = &a.m[i];
    if (member && *member && !m) {
        snprintf(err, cap, "%.31s is not in %s", member, md);
        return MGMT_EINVAL;
    }
    if (m && m->state != RAID_M_FAILED && m->state != RAID_M_SPARE && !sys_raid_survives_without(&a, member)) {
        snprintf(err, cap, "%s cannot do without %.31s: its data would be lost", md, member);
        return MGMT_EINVAL;
    }
    slot_t j = { .kind = J_RAID_REMOVE };
    snprintf(j.a, sizeof j.a, "%s", md);
    snprintf(j.b, sizeof j.b, "%s", member ? member : "");
    snprintf(j.pub.target, sizeof j.pub.target, "%s", md);
    char d[64];
    snprintf(d, sizeof d, "%s: %.31s", md, member && *member ? member : "failed members");
    return raid_submit(&j, "raid_remove", d, err, cap);
}

int mgmt_raid_delete(const char *md, const char *confirm, char *err, size_t cap)
{
    err[0] = 0;
    if (!sys_managed()) return MGMT_EUNMANAGED;
    sys_raid_t a;
    if (sys_raid_get(md, &a) < 0) {
        snprintf(err, cap, "there is no array %.15s", md ? md : "");
        return MGMT_EINVAL;
    }
    if (!confirm || strcmp(confirm, md)) {
        snprintf(err, cap, "confirm must be the array's name (%s): everything on it is lost", md);
        return MGMT_EINVAL;
    }
    if (disk_free_of_work(md, err, cap) < 0) return MGMT_EINVAL;
    slot_t j = { .kind = J_RAID_DELETE };
    snprintf(j.a, sizeof j.a, "%s", md);
    snprintf(j.pub.target, sizeof j.pub.target, "%s", md);
    return raid_submit(&j, "raid_delete", md, err, cap);
}

int mgmt_raid_assemble(char *err, size_t cap)
{
    err[0] = 0;
    if (!sys_managed()) return MGMT_EUNMANAGED;
    if (sys_raid_supported(err, cap) < 0) return MGMT_EINVAL;
    slot_t j = { .kind = J_RAID_ASSEMBLE };
    return raid_submit(&j, "raid_assemble", "", err, cap);
}

/* What the timer knew of each array at its last look. */
static struct {
    int  known;                     /* looked once: arrays seen then are not "new" */
    int  n;
    struct {
        char name[16];
        raid_state_t state;
        int  bad;                   /* its alarm on */
        char failed[96];            /* its failed and missing members, as said */
    } a[SYS_RAID_MAX];
    int    alarm;
    time_t at, loose_at, tried_at;
    char   tried[256];              /* the loose members the last assembly was for */
} g_raid;

/* Is the array in trouble: data at risk (degraded, rebuilding, a member
 * failed) or lost (failed), or not running? */
/* The arrays made here whose first sync has not ended (g_lock): md makes
 * a RAID 5 degraded and rebuilds its last disk, a mirror resyncs; neither
 * is a disk lost, so neither is an alarm. */
static char g_raid_fresh[SYS_RAID_MAX][16];

static void raid_fresh_add(const char *md)
{
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < SYS_RAID_MAX; ++i)
        if (!g_raid_fresh[i][0] || !strcmp(g_raid_fresh[i], md)) {
            snprintf(g_raid_fresh[i], sizeof g_raid_fresh[i], "%s", md);
            break;
        }
    pthread_mutex_unlock(&g_lock);
}

/* Is `md` in its first sync (keep: 0 forgets it, it has ended)? */
static int raid_fresh(const char *md, int keep)
{
    int fresh = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < SYS_RAID_MAX; ++i)
        if (g_raid_fresh[i][0] && !strcmp(g_raid_fresh[i], md)) {
            fresh = 1;
            if (!keep) g_raid_fresh[i][0] = 0;
        }
    pthread_mutex_unlock(&g_lock);
    return fresh;
}

int mgmt_raid_initial(const char *md) { return raid_fresh(md, 1); }

static int raid_bad(const sys_raid_t *a)
{
    /* Its first sync: whatever md does to get there (only a member failing
     * meanwhile makes it degraded or failed). */
    if (raid_fresh(a->name, a->state == RAID_REBUILDING || a->state == RAID_RESYNCING))
        if (a->state == RAID_REBUILDING || a->state == RAID_RESYNCING) return 0;
    return a->state == RAID_FAILED || a->state == RAID_INACTIVE || a->state == RAID_DEGRADED ||
           a->state == RAID_REBUILDING || (a->degraded > 0 && strcmp(a->level, "raid0"));
}

static void raid_failed_text(const sys_raid_t *a, char *out, size_t cap)
{
    /* The failed members by name; slots empty beyond those (a disk
     * unplugged and taken out) by number. */
    int failed = 0, missing = 0;
    out[0] = 0;
    for (int i = 0; i < a->n_members; ++i) {
        const sys_raid_member_t *m = &a->m[i];
        if (m->state == RAID_M_MISSING) ++missing;
        if (m->state != RAID_M_FAILED) continue;
        size_t l = strlen(out);
        snprintf(out + l, cap - l, "%s%s failed", l ? ", " : "", m->name);
        ++failed;
    }
    if (missing > failed) {
        size_t l = strlen(out);
        snprintf(out + l, cap - l, "%s%d missing", l ? ", " : "", missing - failed);
    }
}

static void raid_watch(time_t now)
{
    if (!sys_managed() || now - g_raid.at < RAID_EVERY) return;
    g_raid.at = now;
    sys_raid_t *a = calloc(SYS_RAID_MAX, sizeof *a);
    if (!a) return;
    int n = sys_raid_list(a, SYS_RAID_MAX), any_bad = 0;
    char detail[160] = "";
    for (int i = 0; i < n; ++i) {
        int k = -1;
        for (int j = 0; j < g_raid.n && k < 0; ++j)
            if (!strcmp(g_raid.a[j].name, a[i].name)) k = j;
        int bad = raid_bad(&a[i]);
        char failed[96];
        raid_failed_text(&a[i], failed, sizeof failed);
        const char *st = sys_raid_state_name(a[i].state);
        if (bad) {
            any_bad = 1;
            size_t l = strlen(detail);
            snprintf(detail + l, sizeof detail - l, "%s%s %s", l ? ", " : "", a[i].name, st);
        }
        if (k < 0) {
            /* New: at vigild's start, assembled, or made here. One that
             * runs and holds a filesystem is mounted as automount.sh
             * mounts a disk plugged in (it has no rule for md devices). */
            if (g_raid.known)
                events_push(0, "RAID %s: %s (%s)", a[i].name,
                            a[i].state == RAID_INACTIVE ? "found, not running" : "running", st);
            if (a[i].state != RAID_INACTIVE && a[i].state != RAID_FAILED) {
                sys_disk_t *all = calloc(SYS_DISK_MAX, sizeof *all);
                int nd = all ? sys_disk_list(all, SYS_DISK_MAX, NULL) : 0;
                for (int x = 0; x < nd; ++x)
                    if (!strcmp(all[x].name, a[i].name) && all[x].fs[0] && !all[x].mnt[0] &&
                        strcmp(all[x].fs, "mdraid")) {
                        slot_t j = { .kind = J_MOUNT, .internal = 1 };
                        snprintf(j.a, sizeof j.a, "%s", a[i].name);
                        snprintf(j.pub.target, sizeof j.pub.target, "%s", a[i].name);
                        submit(&j);
                    }
                free(all);
            }
            if (g_raid.n < SYS_RAID_MAX) {
                k = g_raid.n++;
                snprintf(g_raid.a[k].name, sizeof g_raid.a[k].name, "%s", a[i].name);
                g_raid.a[k].state = a[i].state;
                g_raid.a[k].bad = 0;
                g_raid.a[k].failed[0] = 0;
            }
        }
        if (k < 0) continue;
        if (g_raid.known && g_raid.a[k].state != a[i].state) {
            if (a[i].state == RAID_REBUILDING && !bad) events_push(0, "RAID %s: first sync", a[i].name);
            else if (a[i].state == RAID_REBUILDING) events_push(0, "RAID %s: rebuilding", a[i].name);
            else events_push(0, "RAID %s: %s%s%s%s", a[i].name, st, failed[0] ? " (" : "", failed, failed[0] ? ")" : "");
            if (a[i].state == RAID_FAILED) vg_log("mgmt: RAID %s failed: %s", a[i].name, failed);
        }
        /* A member failing (or vanishing) is an alarm log entry of its own. */
        if (strcmp(failed, g_raid.a[k].failed) && failed[0])
            alarmlog_pushf(0, a[i].state == RAID_FAILED ? ALARM_RAID_FAILED : ALARM_RAID_DEGRADED, 1, "%s: %s",
                           a[i].name, failed);
        if (bad != g_raid.a[k].bad && !bad)
            alarmlog_pushf(0, ALARM_RAID_DEGRADED, 0, "%s: %s", a[i].name, st);
        g_raid.a[k].bad = bad;
        g_raid.a[k].state = a[i].state;
        snprintf(g_raid.a[k].failed, sizeof g_raid.a[k].failed, "%s", failed);
    }
    /* Arrays gone (deleted, stopped) are forgotten. */
    for (int j = 0; j < g_raid.n;) {
        int there = 0;
        for (int i = 0; i < n; ++i) there |= !strcmp(a[i].name, g_raid.a[j].name);
        if (there) {
            ++j;
            continue;
        }
        if (g_raid.a[j].bad) alarmlog_pushf(0, ALARM_RAID_DEGRADED, 0, "%s: gone", g_raid.a[j].name);
        g_raid.a[j] = g_raid.a[--g_raid.n];
    }
    g_raid.known = 1;
    if (any_bad != g_raid.alarm) {
        g_raid.alarm = any_bad;
        alarm_report(ALARM_SRC_RAID, -1, ALARM_ORIG_SYSTEM, any_bad ? ALARM_START : ALARM_STOP, detail);
    }
    free(a);

    /* Members of an array that is not running: assembled (the arrays come
     * up here, at vigild's start and when their disks are plugged in, not
     * in an init script that would run before the SATA module is loaded). */
    if (now - g_raid.loose_at >= RAID_LOOSE) {
        g_raid.loose_at = now;
        char loose[8][32], list[256] = "";
        int nl = sys_raid_loose(loose, 8);
        for (int i = 0; i < nl; ++i) {
            size_t l = strlen(list);
            snprintf(list + l, sizeof list - l, "%s%s", i ? "," : "", loose[i]);
        }
        char why[160];
        if (nl && (strcmp(list, g_raid.tried) || now - g_raid.tried_at >= RAID_RETRY) &&
            sys_raid_supported(why, sizeof why) == 0) {
            snprintf(g_raid.tried, sizeof g_raid.tried, "%s", list);
            g_raid.tried_at = now;
            slot_t j = { .kind = J_RAID_ASSEMBLE, .internal = 1 };
            snprintf(j.pub.target, sizeof j.pub.target, "%.31s", list);
            submit(&j);
        }
    }
}

/* For the tests: the next tick looks at the arrays again now. */
void mgmt_raid_watch_now(void)
{
    pthread_mutex_lock(&g_lock);
    g_raid.at = g_raid.loose_at = 0;
    pthread_mutex_unlock(&g_lock);
}

int mgmt_nas_test(const config_nas_t *n, const char *stored)
{
    if (!sys_managed()) return MGMT_EUNMANAGED;
    slot_t j = { .kind = J_NAS_TEST, .nas = *n };
    if (!strcmp(n->password, SCHEMA_REDACTED)) {
        vigil_config_t *c;
        cfg_get(&c);
        const config_nas_t *o = c ? config_nas_find(c, stored && *stored ? stored : n->name) : NULL;
        snprintf(j.nas.password, sizeof j.nas.password, "%s", o ? o->password : "");
        if (c) memset(c, 0, sizeof *c);
        free(c);
    }
    snprintf(j.pub.target, sizeof j.pub.target, "%s", n->name);
    int id = submit(&j);
    memset(&j.nas, 0, sizeof j.nas);
    return id;
}

/* ---- disk maintenance ---------------------------------------------------------------- */

#define SMART_CACHE 4

/* The last SMART read of the last few disks, for the screen (a job
 * reads, the page shows what it read) and the scan's confirmation. */
static struct {
    char         name[32];
    time_t       when;
    smart_info_t info;
} g_smart[SMART_CACHE];

/* The disk a device is on: sda1 -> sda (per the disk list; a name that
 * is not a partition is its own). Returns a static buffer. */
static const char *disk_of(const char *name)
{
    static __thread char out[32];
    snprintf(out, sizeof out, "%s", name ? name : "");
    sys_disk_t *d = calloc(SYS_DISK_MAX, sizeof *d);
    int n = d ? sys_disk_list(d, SYS_DISK_MAX, NULL) : 0;
    for (int i = 0; i < n; ++i)
        if (d[i].is_part && !strcmp(d[i].name, out)) snprintf(out, sizeof out, "%s", d[i].parent);
    free(d);
    return out;
}

/* `name` is a whole disk with a medium: 0, else -1 with err. */
static int whole_disk(const char *name, sys_disk_t *out, char *err, size_t cap)
{
    if (!name || !*name || strchr(name, '/')) {
        snprintf(err, cap, "no such disk");
        return -1;
    }
    sys_disk_t *d = calloc(SYS_DISK_MAX, sizeof *d);
    int n = d ? mgmt_disks(d, SYS_DISK_MAX) : 0, rc = -1;
    for (int i = 0; i < n; ++i) {
        if (strcmp(d[i].name, name)) continue;
        if (d[i].is_part) snprintf(err, cap, "%.31s is a partition: choose its disk, %.31s", name, d[i].parent);
        else if (!d[i].size) snprintf(err, cap, "%.31s has no medium", name);
        else {
            if (out) *out = d[i];
            rc = 0;
        }
        break;
    }
    if (rc && !err[0]) snprintf(err, cap, "there is no disk %.31s", name);
    free(d);
    return rc;
}

/* SMART turning bad (warning, failing) starts an alarm; good again ends it. */
static void smart_alarm(const char *name, int was, int now, const char *reason)
{
    int bad_was = was == SMART_WARN || was == SMART_FAIL, bad_now = now == SMART_WARN || now == SMART_FAIL;
    if (bad_now && was != now)
        alarmlog_pushf(0, ALARM_DISK_SMART, 1, "%s: %s%s%s", name, smart_verdict_name(now), reason[0] ? ": " : "",
                       reason);
    else if (bad_was && now == SMART_GOOD)
        alarmlog_pushf(0, ALARM_DISK_SMART, 0, "%s: good", name);
}

static void smart_keep(const char *name, const smart_info_t *info)
{
    int was = -1;
    pthread_mutex_lock(&g_lock);
    int k = 0;
    for (int i = 0; i < SMART_CACHE; ++i) {
        if (!strcmp(g_smart[i].name, name)) {
            k = i;
            break;
        }
        if (g_smart[i].when < g_smart[k].when) k = i;
    }
    if (g_smart[k].when && !strcmp(g_smart[k].name, name) && g_smart[k].info.available) was = g_smart[k].info.verdict;
    snprintf(g_smart[k].name, sizeof g_smart[k].name, "%s", name);
    g_smart[k].info = *info;
    g_smart[k].when = time(NULL);
    pthread_mutex_unlock(&g_lock);
    if (info->available) smart_alarm(name, was, info->verdict, info->reason);
}

int mgmt_smart_cached(const char *name, smart_info_t *out, time_t *when)
{
    int rc = -1;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < SMART_CACHE && name; ++i)
        if (g_smart[i].when && !strcmp(g_smart[i].name, name)) {
            if (out) *out = g_smart[i].info;
            if (when) *when = g_smart[i].when;
            rc = 0;
        }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

int mgmt_smart(const char *name, smart_info_t *out, char *err, size_t cap)
{
    err[0] = 0;
    if (!sys_managed()) return MGMT_EUNMANAGED;
    if (whole_disk(name, NULL, err, cap) < 0) return MGMT_EINVAL;
    smart_read(name, out);
    smart_keep(name, out);
    return MGMT_OK;
}

static int smart_job(const char *name, char *msg, size_t cap)
{
    smart_info_t *s = malloc(sizeof *s);
    if (!s) {
        snprintf(msg, cap, "out of memory");
        return -1;
    }
    smart_read(name, s);
    smart_keep(name, s);
    snprintf(msg, cap, "SMART of %s read: %s", name, s->available ? smart_verdict_name(s->verdict) : "not available");
    free(s);
    return 0;
}

int mgmt_smart_job(const char *name, char *err, size_t cap)
{
    err[0] = 0;
    if (!sys_managed()) return MGMT_EUNMANAGED;
    if (whole_disk(name, NULL, err, cap) < 0) return MGMT_EINVAL;
    slot_t j = { .kind = J_SMART };
    snprintf(j.a, sizeof j.a, "%s", name);
    snprintf(j.pub.target, sizeof j.pub.target, "%s", name);
    int id = submit(&j);
    if (id < 0) {
        snprintf(err, cap, "too many changes under way");
        return MGMT_EBUSY;
    }
    return id;
}

int mgmt_selftest(const char *name, int type, char *err, size_t cap)
{
    err[0] = 0;
    if (!sys_managed()) return MGMT_EUNMANAGED;
    if (whole_disk(name, NULL, err, cap) < 0) return MGMT_EINVAL;
    if (smart_selftest(name, type, err, cap) < 0) return MGMT_EFAIL;
    oplog_pushf(NULL, NULL, "smart_selftest", "%s: %s", name, type == 0 ? "abort" : type == 1 ? "short" : "extended");
    vg_log("mgmt: %s self-test of %s", type == 0 ? "aborted the" : type == 1 ? "short" : "extended", name);
    if (type) events_push(0, "disk %s: %s self-test started", name, type == 1 ? "short" : "extended");
    return MGMT_OK;
}

/* ---- the surface scan ----------------------------------------------------------------
 * Read and Verify of a disk recorded onto may suspend recording onto it
 * for the scan (MGMT_SCAN_PAUSE_REC: the times are then the surface's
 * alone); Write always does, and unmounts the disk first. Either way the
 * store's suspension (rec_store_suspend) is undone when the scan ends,
 * however it ends, when it cannot start, and by the timer should neither
 * have happened; it lives in memory only, so a restart undoes it too. */

static pthread_mutex_t g_susp_lock = PTHREAD_MUTEX_INITIALIZER;
static int             g_susp;          /* this layer suspended recording for a scan (g_susp_lock) */
static scan_req_t      g_scan_req;      /* the scan a J_SCAN job starts (g_lock) */

static void scan_resume(const char *why)
{
    pthread_mutex_lock(&g_susp_lock);
    int was = g_susp;
    g_susp = 0;
    pthread_mutex_unlock(&g_susp_lock);
    if (!was) return;
    rec_store_resume();
    vg_log("mgmt: recording resumed (%s)", why);
}

static void scan_done(const scan_status_t *st)
{
    scan_resume("the surface scan ended");
    vg_log("mgmt: %s", st->msg);
    unsigned long long ranges = (unsigned long long)st->n_bad + st->bad_more;
    events_push(0, "disk %s: surface scan (%s) %s, %llu bad range%s", st->disk, scan_mode_name(st->mode),
                st->state == SCAN_DONE ? "done" : st->state == SCAN_STOPPED ? "stopped" : "failed", ranges,
                ranges == 1 ? "" : "s");
    if (ranges)
        alarmlog_pushf(0, ALARM_DISK_BAD, -1, "%s: %llu bad range%s (surface scan, %s)", st->disk, ranges,
                       ranges == 1 ? "" : "s", scan_mode_name(st->mode));
}

static void scan_susp_check(void)
{
    pthread_mutex_lock(&g_susp_lock);
    int on = g_susp;
    pthread_mutex_unlock(&g_susp_lock);
    if (!on || scan_active(NULL) >= 0) return;
    int prep = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < JOBS; ++i)
        prep |= g_jobs[i].pub.id && g_jobs[i].kind == J_SCAN && g_jobs[i].pub.state < JOB_DONE;
    pthread_mutex_unlock(&g_lock);
    if (!prep) scan_resume("no surface scan runs");
}

int mgmt_scan_impact(const char *name, mgmt_scan_impact_t *im, char *err, size_t cap)
{
    memset(im, 0, sizeof *im);
    err[0] = 0;
    sys_disk_t disk;
    if (whole_disk(name, &disk, err, cap) < 0) return MGMT_EINVAL;
    im->system = disk.system;
    snprintf(im->array, sizeof im->array, "%s", disk.array);
    /* holders/ names running arrays only: a member whose array did not
     * assemble (a disk missing at start, a USB one late) is known by its
     * superblock, and writing over it ends any chance of assembling it. */
    im->md_member = disk.array[0] || !strcmp(disk.fs, "mdraid");
    sys_disk_t *d = calloc(SYS_DISK_MAX, sizeof *d);
    int nd = d ? sys_disk_list(d, SYS_DISK_MAX, NULL) : 0;
    for (int i = 0; i < nd; ++i)
        if (!strcmp(d[i].parent, name)) {
            im->system |= d[i].system;
            im->md_member |= d[i].array[0] || !strcmp(d[i].fs, "mdraid");
            if (!im->array[0] && d[i].array[0]) snprintf(im->array, sizeof im->array, "%s", d[i].array);
        }
    free(d);
    char mnts[8][128];
    im->mounted = sys_disk_mounts(name, mnts, 8);

    /* The targets on the disk, their groups, and whether each group has
     * another target that records: its cameras move there, else stop. */
    vigil_config_t *c;
    cfg_get(&c);
    rec_target_status_t *ts = calloc(REC_TARGETS, sizeof *ts);
    rec_store_cfg_t *rc = calloc(1, sizeof *rc);
    if (!c || !ts || !rc) {
        free(c);
        free(ts);
        free(rc);
        return MGMT_OK;
    }
    config_to_store(c, rc);
    uint64_t cams = 0, assigned = 0;
    for (int i = 0; i < c->n_cameras && i < REC_CAMS; ++i)
        if (c->cameras[i].addr.protocol[0]) cams |= 1ull << i;
    for (int g = 0; g < rc->n_groups; ++g) assigned |= rc->groups[g].cams;
    int nt = rec_store_targets(ts, REC_TARGETS);
    uint32_t on_groups = 0, other_groups = 0;
    for (int i = 0; i < nt; ++i) {
        int on = 0;
        for (int k = 0; k < im->mounted; ++k) on |= path_under(ts[i].path, mnts[k]);
        /* Not mounted now: the disk by its identity. */
        int g = 0;
        for (int k = 0; k < rc->n_groups; ++k)
            if (!strcmp(rc->groups[k].name, ts[i].group[0] ? ts[i].group : "main")) g = k;
        if (on) {
            ++im->recorded;
            if (ts[i].role != REC_ROLE_READONLY) on_groups |= 1u << g;
        } else if (ts[i].role != REC_ROLE_READONLY && ts[i].state == RP_READY) {
            other_groups |= 1u << g;
        }
    }
    if (!nt && c->record.path[0])
        for (int k = 0; k < im->mounted; ++k)
            if (path_under(c->record.path, mnts[k])) {
                ++im->recorded;
                on_groups |= 1;
            }
    for (int g = 0; g < REC_GROUPS; ++g) {
        if (!(on_groups >> g & 1)) continue;
        /* A channel whose sub-stream alone records in the group stops or moves too. */
        uint64_t gc = (rc->n_groups ? rc->groups[g].cams | rc->groups[g].sub : 0) | (g == 0 ? ~assigned : 0);
        if (!nt) gc = ~0ull;
        if (other_groups >> g & 1) im->move_cams |= gc & cams;
        else im->stop_cams |= gc & cams;
    }
    im->move_cams &= ~im->stop_cams;
    free(c);
    free(ts);
    free(rc);
    return MGMT_OK;
}

/* On the job thread: recording off the disk, the disk unmounted (Write),
 * then the scan. Anything failing undoes the suspension. */
static int scan_prep_job(slot_t *s, char *msg, size_t cap)
{
    pthread_mutex_lock(&g_lock);
    scan_req_t r = g_scan_req;
    pthread_mutex_unlock(&g_lock);
    if (r.mode == SCAN_WRITE && same_disk(s->a, s->stamp[0], msg, cap) < 0) {
        scan_resume("the surface scan did not start");
        return -1;
    }
    char mnts[8][128], err[256] = "";
    int nm = sys_disk_mounts(s->a, mnts, 8);
    if (r.rec_paused) {
        const char *dirs[8];
        for (int i = 0; i < nm; ++i) dirs[i] = mnts[i];
        pthread_mutex_lock(&g_susp_lock);
        g_susp = 1;
        pthread_mutex_unlock(&g_susp_lock);
        int open = rec_store_suspend(dirs, nm, 5000);
        vg_log("mgmt: recording onto %s suspended for its surface scan%s", s->a,
               open ? " (a pool still closing)" : "");
    }
    int rc = 0;
    if (r.mode == SCAN_WRITE && nm) {
        int held = hold_for(s->a);
        rc = sys_disk_unmount(s->a, err, sizeof err);
        if (held) {
            channels_rec_release();
            logs_release();
        }
        vg_log("mgmt: unmount %s for a write test: %s", s->a, err);
        if (rc < 0) snprintf(msg, cap, "not started: %s could not be unmounted: %.180s", s->a, err);
    }
    if (rc == 0 && r.mode == SCAN_WRITE && same_disk(s->a, s->stamp[0], msg, cap) < 0) rc = -1;
    if (rc == 0 && scan_start(&r, err, sizeof err) < 0) {
        snprintf(msg, cap, "not started: %.200s", err);
        rc = -1;
    }
    if (rc < 0) {
        scan_resume("the surface scan did not start");
        return -1;
    }
    snprintf(msg, cap, "%s scan of %s started%s", scan_mode_name(r.mode), s->a,
             r.rec_paused ? "; recording onto it paused for the scan" : "");
    events_push(0, "disk %s: surface scan (%s) started", s->a, scan_mode_name(r.mode));
    return 0;
}

int mgmt_scan_start(const char *name, int mode, unsigned long long start, unsigned long long end,
                    unsigned block, const char *confirm, unsigned flags, char *err, size_t cap)
{
    err[0] = 0;
    if (!sys_managed()) return MGMT_EUNMANAGED;
    if (mode < SCAN_READ || mode > SCAN_WRITE) {
        snprintf(err, cap, "the mode is read, verify or write");
        return MGMT_EINVAL;
    }
    sys_disk_t disk;
    if (whole_disk(name, &disk, err, cap) < 0) return MGMT_EINVAL;
    mgmt_scan_impact_t im;
    if (mgmt_scan_impact(name, &im, err, cap) != MGMT_OK) return MGMT_EINVAL;
    if (mode == SCAN_WRITE) {
        if (!confirm || strcmp(confirm, name)) {
            snprintf(err, cap, "confirm must be the disk's name (%.31s): everything on it is erased", name);
            return MGMT_EINVAL;
        }
        if (im.system) {
            snprintf(err, cap, "%.31s holds the system: it is never written", name);
            return MGMT_EINVAL;
        }
        if (im.array[0]) {
            snprintf(err, cap, "%.31s is in the RAID array %.15s: take it out of the array (RAID) before writing over "
                               "it", name, im.array);
            return MGMT_EINVAL;
        }
        if (im.md_member) {
            snprintf(err, cap, "%.31s is a member of a RAID array that is not running: format it first if that array "
                               "is no longer wanted", name);
            return MGMT_EINVAL;
        }
        if (disk.ro) {
            snprintf(err, cap, "%.31s is read-only", name);
            return MGMT_EINVAL;
        }
    }
    /* Not under a format or another change of the same disk. */
    char targets[JOBS][32];
    int nt = 0, busy = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < JOBS; ++i)
        if (g_jobs[i].pub.id && g_jobs[i].pub.state < JOB_DONE &&
            (g_jobs[i].kind == J_FORMAT || g_jobs[i].kind == J_MOUNT || g_jobs[i].kind == J_UNMOUNT ||
             g_jobs[i].kind == J_SCAN))
            snprintf(targets[nt++], 32, "%s", g_jobs[i].kind == J_SCAN ? "" : g_jobs[i].pub.target);
    pthread_mutex_unlock(&g_lock);
    for (int i = 0; i < nt; ++i) busy |= !targets[i][0] || !strcmp(disk_of(targets[i]), name);
    if (busy) {
        snprintf(err, cap, "%.31s is busy with another change", name);
        return MGMT_EBUSY;
    }
    if (scan_active(NULL) >= 0) {
        scan_status_t *st = malloc(sizeof *st);
        if (st) scan_status(st);
        snprintf(err, cap, "a surface scan of %.31s is under way", st ? st->disk : "a disk");
        free(st);
        return MGMT_EBUSY;
    }
    /* A Write stops recording onto the disk, whatever was asked; Read and
     * Verify only when asked, and only where there is recording to stop. */
    int pause = mode == SCAN_WRITE ? im.recorded > 0 : (flags & MGMT_SCAN_PAUSE_REC) && im.recorded > 0;
    scan_req_t r = { .mode = mode, .start = start, .end = end, .block = block, .done = scan_done,
                     .idle = im.mounted > 0 && mode != SCAN_WRITE && !pause,
                     .compare = mode == SCAN_WRITE && (flags & MGMT_SCAN_COMPARE), .rec_paused = pause };
    snprintf(r.disk, sizeof r.disk, "%s", name);
    snprintf(r.model, sizeof r.model, "%s", disk.model);
    smart_info_t *si = malloc(sizeof *si);
    if (si && mgmt_smart_cached(name, si, NULL) == 0 && si->available) {
        snprintf(r.model, sizeof r.model, "%s", si->model);
        snprintf(r.serial, sizeof r.serial, "%s", si->serial);
    }
    free(si);
    oplog_pushf(NULL, NULL, "scan_start", "%s: %s%s", name, scan_mode_name(mode), pause ? ", recording paused" : "");
    if (pause || (mode == SCAN_WRITE && im.mounted)) {
        /* Seconds of closing pools and unmounting: a job. */
        slot_t j = { .kind = J_SCAN };
        snprintf(j.a, sizeof j.a, "%s", name);
        if (mode == SCAN_WRITE && stamp_of(name, &j.stamp[0], err, cap) < 0) return MGMT_EINVAL;
        snprintf(j.pub.target, sizeof j.pub.target, "%s", name);
        pthread_mutex_lock(&g_lock);
        g_scan_req = r;
        pthread_mutex_unlock(&g_lock);
        int id = submit(&j);
        if (id < 0) {
            snprintf(err, cap, "too many changes under way");
            return MGMT_EBUSY;
        }
        vg_log("mgmt: surface scan (%s) of %s: %s first", scan_mode_name(mode), name,
               mode == SCAN_WRITE && im.mounted ? "recording off it and unmounted" : "recording off it");
        return id;
    }
    if (scan_start(&r, err, cap) < 0) return strstr(err, "under way") ? MGMT_EBUSY : MGMT_EINVAL;
    scan_status_t *st = malloc(sizeof *st);
    if (st) {
        scan_status(st);
        vg_log("mgmt: surface scan (%s) of %s started, LBA %llu..%llu, %u sectors a block%s", scan_mode_name(mode),
               name, (unsigned long long)st->start, (unsigned long long)st->end, st->block,
               r.idle ? ", at idle I/O priority" : "");
        free(st);
    }
    events_push(0, "disk %s: surface scan (%s) started", name, scan_mode_name(mode));
    return MGMT_OK;
}

void mgmt_scan_status(scan_status_t *st) { scan_status(st); }

int mgmt_scan_pause(int on)
{
    if (scan_pause(on) < 0) return MGMT_EINVAL;
    oplog_push(NULL, NULL, on ? "scan_pause" : "scan_resume", NULL);
    return MGMT_OK;
}

int mgmt_scan_stop(void)
{
    if (scan_stop() < 0) return MGMT_EINVAL;
    oplog_push(NULL, NULL, "scan_stop", NULL);
    return MGMT_OK;
}
