/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mgmt_backup.c — backup destinations and the worker's hooks
 * (mgmt_backup.h). */
#define _GNU_SOURCE
#include "mgmt_backup.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "config.h"
#include "events.h"
#include "log.h"
#include "mgmt.h"
#include "rec_place.h"
#include "sys.h"
#include "sys_disk.h"
#include "sys_nas.h"

#define IOPRIO_CLASS_BE    2
#define IOPRIO_WHO_PROCESS 1
#define EJECT_WAIT_S       20

static unsigned (*volatile g_pace)(void);

void mgmt_backup_set_pace(unsigned (*fn)(void)) { g_pace = fn; }

static unsigned long long (*volatile g_kept)(const char *dir);

void mgmt_backup_set_kept(unsigned long long (*fn)(const char *dir)) { g_kept = fn; }

static int (*volatile g_recorded)(const char *dir);

void mgmt_backup_set_recorded(int (*fn)(const char *dir)) { g_recorded = fn; }

/* `avail` less what must stay free on the filesystem of `dir`. */
static unsigned long long usable_room(const char *dir, unsigned long long avail)
{
    unsigned long long (*fn)(const char *) = g_kept;
    unsigned long long k = fn ? fn(dir) : 0;
    return avail > k ? avail - k : 0;
}

/* The job's own check of the room, the same way (bak_cfg_t.avail). */
static long long avail_hook(const char *dir, void *user)
{
    (void)user;
    struct statvfs v;
    if (statvfs(dir, &v) < 0) return -1;
    return (long long)usable_room(dir, (unsigned long long)v.f_bavail * v.f_frsize);
}

static unsigned pace_hook(void *user)
{
    (void)user;
    unsigned (*fn)(void) = g_pace;
    return fn ? fn() : 0;
}

/* The worker: the lowest best-effort I/O priority and a lower CPU one,
 * so the recording writer and the decoders' feeders come first. Linux
 * takes both per thread. */
static void thread_init(void *user)
{
    (void)user;
    syscall(SYS_ioprio_set, IOPRIO_WHO_PROCESS, 0, IOPRIO_CLASS_BE << 13 | 7);
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 10);
}

static int is_fat(const char *fs) { return !strcmp(fs, "vfat") || !strcmp(fs, "msdos") || !strcmp(fs, "fat"); }

static vigil_config_t *cfg_new(void)
{
    vigil_config_t *c = malloc(sizeof *c);
    if (c) config_get(c);
    return c;
}

/* Is `path` inside `dir` (or the same)? */
static int under(const char *path, const char *dir)
{
    size_t l = strlen(dir);
    while (l > 1 && dir[l - 1] == '/') --l;
    return l && !strncmp(path, dir, l) && (path[l] == '/' || !path[l]);
}

static void dest_dir(bak_dest_t *d)
{
    char p[256];
    snprintf(d->dir, sizeof d->dir, "%.140s/" BAK_DIR, sys_path(p, sizeof p, d->mnt));
}

/* Does recording use `dir` (`rec`: record.path)? */
static int recorded(const char *dir, const char *rec)
{
    int (*fn)(const char *) = g_recorded;
    return (rec[0] && (under(rec, dir) || under(dir, rec))) || (fn && fn(dir));
}

static int order(const void *a, const void *b)
{
    const bak_dest_t *x = a, *y = b;
    return x->usable != y->usable ? y->usable - x->usable : strcmp(x->id, y->id);
}

/* The destinations; `taken` (may be NULL): the id of the first disk or
 * share left out because recording uses it, when it is `want`. */
static int dests(bak_dest_t *out, int max, const char *want, int *taken)
{
    vigil_config_t *c = cfg_new();
    const char *rec = c ? c->record.path : "";
    sys_disk_t *d = calloc(SYS_DISK_MAX, sizeof *d);
    int nd = d ? mgmt_disks(d, SYS_DISK_MAX) : 0, n = 0;
    for (int i = 0; i < nd && n < max; ++i) {
        if (!d[i].mnt[0] || d[i].system) continue;
        if (recorded(d[i].mnt, rec)) {
            if (taken && want && !strcmp(want, d[i].name)) *taken = 1;
            continue;
        }
        bak_dest_t *x = &out[n++];
        memset(x, 0, sizeof *x);
        snprintf(x->id, sizeof x->id, "%s", d[i].name);
        const char *model = d[i].model;
        for (int k = 0; k < nd && d[i].is_part; ++k)
            if (!strcmp(d[k].name, d[i].parent)) model = d[k].model;
        snprintf(x->label, sizeof x->label, "%.40s%s%.20s", model, model[0] ? " " : "", d[i].name);
        snprintf(x->mnt, sizeof x->mnt, "%s", d[i].mnt);
        snprintf(x->fs, sizeof x->fs, "%s", d[i].fs);
        x->total = d[i].total;
        x->avail = d[i].avail;
        x->removable = 1;
        x->usable = !d[i].ro;
        dest_dir(x);
        if (d[i].ro) snprintf(x->why, sizeof x->why, "mounted read-only");
    }
    free(d);
    for (int i = 0; c && i < c->n_nas && n < max; ++i) {
        const config_nas_t *s = &c->nas[i];
        char mnt[64];
        mgmt_nas_mount_path(s->name, mnt, sizeof mnt);
        if (!sys_nas_mounted(mnt)) continue;
        if (recorded(mnt, rec)) {
            char id[40];
            snprintf(id, sizeof id, "nas:%s", s->name);
            if (taken && want && !strcmp(want, id)) *taken = 1;
            continue;
        }
        bak_dest_t *x = &out[n++];
        memset(x, 0, sizeof *x);
        snprintf(x->id, sizeof x->id, "nas:%s", s->name);
        snprintf(x->label, sizeof x->label, "%s (%.20s:%.24s)", s->name, s->server, s->share);
        snprintf(x->mnt, sizeof x->mnt, "%s", mnt);
        snprintf(x->fs, sizeof x->fs, "%s", s->type);
        dest_dir(x);
        char p[256];
        struct statvfs v;
        if (statvfs(sys_path(p, sizeof p, mnt), &v) == 0) {
            x->total = (unsigned long long)v.f_blocks * v.f_frsize;
            x->avail = (unsigned long long)v.f_bavail * v.f_frsize;
        }
        x->usable = 1;
    }
    free(c);
    /* Where the logs and snapshots live, their room is not a backup's. */
    for (int i = 0; i < n; ++i) {
        char p[256];
        out[i].avail = usable_room(sys_path(p, sizeof p, out[i].mnt), out[i].avail);
    }
    if (n > 1) qsort(out, (size_t)n, sizeof *out, order);
    return n;
}

int mgmt_backup_dests(bak_dest_t *out, int max) { return dests(out, max, NULL, NULL); }

/* A directory named by its path (the API). */
static int path_dest(const char *path, bak_dest_t *x, char *err, size_t cap)
{
    char real[PATH_MAX];
    struct stat st;
    if (strlen(path) > 120 || !realpath(path, real) || stat(real, &st) < 0 || !S_ISDIR(st.st_mode)) {
        snprintf(err, cap, "no such directory: %.120s", path);
        return -1;
    }
    vigil_config_t *c = cfg_new();
    char why[160] = "";
    rec_place_t pl = rec_place_check(real, c ? c->record.allow_rootfs : 0, NULL, why, sizeof why);
    memset(x, 0, sizeof *x);
    /* The path is the job's dir; the label its end, which says which. */
    snprintf(x->id, sizeof x->id, "dir");
    size_t rl = strlen(real);
    snprintf(x->label, sizeof x->label, "%s%.60s", rl > 60 ? "..." : "", rl > 60 ? real + rl - 60 : real);
    snprintf(x->mnt, sizeof x->mnt, "%.127s", real);
    snprintf(x->dir, sizeof x->dir, "%.140s/" BAK_DIR, real);
    struct statvfs v;
    if (statvfs(real, &v) == 0) {
        x->total = (unsigned long long)v.f_blocks * v.f_frsize;
        x->avail = (unsigned long long)v.f_bavail * v.f_frsize;
    }
    x->avail = usable_room(real, x->avail);
    int rec = recorded(real, c ? c->record.path : "");
    free(c);
    if (rec) {
        snprintf(err, cap, "%.120s holds recordings: backups never go where recording does", path);
        return -1;
    }
    x->usable = pl == REC_PLACE_OK;
    if (!x->usable) {
        snprintf(err, cap, "%.120s: %s (%.80s)", path, rec_place_name(pl), why);
        snprintf(x->why, sizeof x->why, "%.95s", rec_place_name(pl));
        return -1;
    }
    return 0;
}

int mgmt_backup_dest(const char *id, bak_dest_t *out, char *err, size_t cap)
{
    if (!id || !*id) {
        snprintf(err, cap, "no destination");
        return -1;
    }
    if (id[0] == '/') return path_dest(id, out, err, cap);
    bak_dest_t *d = calloc(MGMT_DESTS_MAX, sizeof *d);
    int taken = 0, n = d ? dests(d, MGMT_DESTS_MAX, id, &taken) : 0, rc = -1;
    for (int i = 0; i < n && rc; ++i)
        if (!strcmp(d[i].id, id)) {
            *out = d[i];
            rc = 0;
        }
    free(d);
    if (rc && taken) snprintf(err, cap, "%.31s holds recordings: backups never go where recording does", id);
    else if (rc) snprintf(err, cap, "%.31s is not mounted (destinations: a mounted disk, \"nas:<share>\")", id);
    return rc;
}

int mgmt_backup_start(bak_req_t *r, const char *dest, char *err, size_t cap)
{
    err[0] = 0;
    bak_dest_t d;
    if (mgmt_backup_dest(dest, &d, err, cap) < 0) return MGMT_EINVAL;
    if (!d.usable) {
        snprintf(err, cap, "%.31s: %s", d.id, d.why);
        return MGMT_EINVAL;
    }
    snprintf(r->dir, sizeof r->dir, "%s", d.dir);
    snprintf(r->dest, sizeof r->dest, "%s", d.id);
    snprintf(r->label, sizeof r->label, "%s", d.label);
    if (is_fat(d.fs) && (!r->split_bytes || r->split_bytes > BAK_FAT_SPLIT)) r->split_bytes = BAK_FAT_SPLIT;
    if (!strcmp(d.id, "dir") || !strncmp(d.id, "nas:", 4)) r->eject = 0;
    if (r->events && !r->pre_s && !r->post_s) {
        r->pre_s = 5;
        r->post_s = 10;
    }
    vigil_config_t *c = cfg_new();
    for (int i = 0; c && i < c->n_cameras && i < BAK_CAMS; ++i)
        snprintf(r->names[i], sizeof r->names[i], "%s", c->cameras[i].name);
    free(c);
    int id = bak_submit(r, err, cap);
    if (id < 0) return strstr(err, "too many") ? MGMT_EBUSY : MGMT_EINVAL;
    vg_log("backup %d queued: %d range(s) to %s (%s)%s", id, r->n, d.dir, d.label, r->user[0] ? "" : "");
    return id;
}

/* The disk to unmount for destination `id`: the whole one. */
static int eject_disk(const char *id, char *disk, size_t cap, char *err, size_t ecap)
{
    sys_disk_t *d = calloc(SYS_DISK_MAX, sizeof *d);
    int n = d ? mgmt_disks(d, SYS_DISK_MAX) : 0, rc = -1;
    for (int i = 0; i < n && rc; ++i)
        if (!strcmp(d[i].name, id)) {
            if (d[i].system) {
                snprintf(err, ecap, "%.31s holds the system", id);
                break;
            }
            snprintf(disk, cap, "%s", d[i].is_part ? d[i].parent : d[i].name);
            rc = 0;
        }
    free(d);
    if (rc && !err[0]) snprintf(err, ecap, "%.31s is not a disk that can be unmounted", id);
    return rc;
}

int mgmt_backup_eject(const char *dest, char *err, size_t cap)
{
    err[0] = 0;
    char disk[32];
    if (!dest || dest[0] == '/' || !strcmp(dest, "dir") || eject_disk(dest, disk, sizeof disk, err, cap) < 0) {
        if (!err[0]) snprintf(err, cap, "only a disk can be unmounted");
        return MGMT_EINVAL;
    }
    return mgmt_disk_unmount(disk, err, cap);
}

/* A job starting: its place checked again, recording may have taken it
 * since the job was queued. */
static int check_hook(const char *dir, char *why, size_t cap, void *user)
{
    (void)user;
    int (*fn)(const char *) = g_recorded;
    if (!fn || !fn(dir)) return 0;
    snprintf(why, cap, "recording uses %.150s now: backups never go where recording does", dir);
    return -1;
}

/* A job ended: say so, and unmount its disk when asked (and no other
 * backup goes there, and recording has not taken it meanwhile). */
static void done_hook(bak_job_t *j, void *user)
{
    (void)user;
    events_push(0, "backup to %.12s: %s", j->dest, bak_state_name(j->state));
    if (!j->eject || j->state != BAK_DONE || bak_busy(j->dir)) return;
    int (*fn)(const char *) = g_recorded;
    if (fn && fn(j->dir)) {
        size_t l = strlen(j->msg);
        snprintf(j->msg + l, sizeof j->msg - l, "; not unmounted: recording uses it now");
        return;
    }
    char err[200] = "", disk[32];
    int id = eject_disk(j->dest, disk, sizeof disk, err, sizeof err) < 0 ? -1 : mgmt_disk_unmount(disk, err,
                                                                                                    sizeof err);
    mgmt_job_t mj = { 0 };
    for (int i = 0; id > 0 && i < EJECT_WAIT_S * 10; ++i) {
        if (mgmt_job(id, &mj) < 0 || mj.state >= JOB_DONE) break;
        struct timespec ts = { 0, 100000000 };
        nanosleep(&ts, NULL);
    }
    size_t l = strlen(j->msg);
    if (id > 0 && mj.state == JOB_DONE) {
        j->ejected = 1;
        snprintf(j->msg + l, sizeof j->msg - l, "; %.31s unmounted: safe to remove", disk);
        events_push(0, "%.31s safe to remove", disk);
    } else {
        snprintf(j->msg + l, sizeof j->msg - l, "; not unmounted: %.120s", id > 0 ? mj.msg : err);
    }
}

int mgmt_backup_init(void)
{
    bak_cfg_t cfg = { .thread_init = thread_init, .pace = pace_hook, .done = done_hook, .check = check_hook,
                      .avail = avail_hook };
    /* No source here: the recording store sets it (bak_set_source). */
    return bak_start(&cfg);
}

void mgmt_backup_stop(void) { bak_stop(); }
