/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mgmt_backup.h — where backups go, for the API and the UI alike
 * (docs/management.md, "Video backup"); the jobs themselves are bak_jobs.h's.
 *
 * A destination is a mounted disk or partition (a USB stick, a second
 * disk: sys_disk.h lists them) or a network share mounted at
 * MGMT_NAS_MOUNT/<name> ("nas:<name>"); the files go into
 * <mount>/vigil-backup. Never the
 * system's devices, never a read-only mount, never flash or RAM
 * (rec_place.h's rules), and the recording target itself only when asked
 * for twice (`force`): a backup there takes the room the oldest video
 * would have. vfat gets files under 4 GiB.
 *
 * The API may also name a directory by its absolute path, judged by the
 * same rules (with record.allow_rootfs): a disk mounted elsewhere on a
 * plain Linux recorder, the end-to-end tests' "USB stick".
 *
 * The worker runs at the lowest best-effort I/O priority, held back
 * while the recording writer is busy (mgmt_backup_set_pace). When a job
 * that asked for it ends, its disk is unmounted: safe to remove.
 */
#ifndef MGMT_BACKUP_H
#define MGMT_BACKUP_H

#include <stddef.h>

#include "bak_jobs.h"

#define MGMT_DESTS_MAX 16

typedef struct {
    char id[32];                    /* "sdb1", "nas:<share>", or "dir" (a directory named by its path) */
    char label[64];                 /* "SanDisk Ultra (USB)", "<share> (server:share)" */
    char mnt[128];
    char dir[160];                  /* where the files go: <mnt>/vigil-backup */
    char fs[16];
    unsigned long long total, avail;
    int  removable;                 /* a disk that can be unmounted and pulled */
    int  recording;                 /* the recording directory is on it */
    int  usable;                    /* may be written (with force when recording) */
    char why[96];                   /* not usable, or recording: why */
} bak_dest_t;

/* Start and stop the worker (mgmt_start / mgmt_stop do). */
int  mgmt_backup_init(void);
void mgmt_backup_stop(void);

/* What holds the backup back (the recording writer's queue): ms to wait,
 * 0 none. NULL: nothing does. */
void mgmt_backup_set_pace(unsigned (*fn)(void));

/* What must stay free on the filesystem of a directory (the recording
 * pool's reserve and its neighbours' room, there): taken off a
 * destination's free room and off what a job may fill. NULL: nothing. */
void mgmt_backup_set_kept(unsigned long long (*fn)(const char *dir));

/* The destinations now, usable first. How many. */
int mgmt_backup_dests(bak_dest_t *out, int max);
/* One by id (or an absolute path): 0, or -1 with `err`. */
int mgmt_backup_dest(const char *id, bak_dest_t *out, char *err, size_t cap);

/* Queue `r` (items, events, layout, gaps, eject, user, and split_bytes:
 * 0 or a size asked for) for destination `dest`: the directory, the
 * label, the cameras' names are filled in here, and the split is made
 * no larger than vfat allows. The job's id, or MGMT_EINVAL / MGMT_EBUSY
 * with `err`. */
int mgmt_backup_start(bak_req_t *r, const char *dest, int force, char *err, size_t cap);

/* Unmount the disk of destination `dest` (when no backup writes to it):
 * a management job's id, or an error with `err`. */
int mgmt_backup_eject(const char *dest, char *err, size_t cap);

#endif /* MGMT_BACKUP_H */
