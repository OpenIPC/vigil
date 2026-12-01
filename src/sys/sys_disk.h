/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sys_disk.h — the disks of the recorder: list, format, mount, unmount.
 *
 * What the Disk Manager page shows and does, the way OpenIPC firmware
 * handles removable media (its /lib/mdev/automount.sh): a disk or a card
 * is mounted at /mnt/<device> (sda1, mmcblk0p1, or sda for one without a
 * partition table), as one of a named list of filesystems, never `auto`.
 *
 *   list     /sys/block (disks, and partitions: the directories with a
 *            `partition` file), /proc/mounts, /proc/cmdline; the type of
 *            a filesystem not mounted is read from its superblock.
 *   format   a whole disk gets an MBR with one partition from sector 2048
 *            (a disk over 2 TiB, which an MBR cannot describe, none: the
 *            filesystem goes on the whole disk, which automount.sh mounts
 *            as it is); then mkfs and a mount at /mnt/<device>.
 *   mount / unmount   at /mnt/<device>; the mount point is removed after
 *            an unmount, as automount.sh does, so nothing written there
 *            later lands on the flash unseen.
 *
 * A device that holds the system -- mounted at /, /rom or /overlay, named
 * by root= on the kernel's command line, or mounted anywhere outside /mnt
 * -- is never formatted or unmounted, and neither is a disk with such a
 * partition. Flash (mtdblock), loop, RAM and network block devices are
 * not listed at all.
 *
 * Every function blocks (mkfs on a large disk takes minutes): call them
 * from a worker thread, with recording onto the device's mount points
 * held first (sys_disk_mounts, channels_rec_hold), since a mount with a
 * segment open on it cannot be unmounted. Paths go through sys.h (the
 * root, the runner), so the tests run all of it on a fake system.
 */
#ifndef SYS_DISK_H
#define SYS_DISK_H

#include <stddef.h>
#include <stdint.h>

#define SYS_DISK_MAX 32

typedef struct {
    char name[32];                  /* "sda", "sda1", "mmcblk0p1" */
    char parent[32];                /* the disk of a partition; "" for a disk */
    int  is_part;
    unsigned long long size;        /* bytes */
    char model[64];                 /* vendor and model (disks) */
    int  removable, ro;
    char fs[16];                    /* mounted as, else read from the superblock:
                                       vfat, exfat, ext4, ntfs, xfs, f2fs; "mdraid": a RAID
                                       member's superblock (sys_raid.h); "" unknown */
    char mnt[128];                  /* mount point, "" when not mounted */
    unsigned long long total, avail;    /* of the mounted filesystem */
    int  system;                    /* holds the system: never formatted or unmounted */
    char state[24];                 /* "recording" (the recording directory is on it),
                                       "mounted", "read-only", "not mounted",
                                       "unformatted", "no medium", "system", "error",
                                       "raid member" (in an array, or carrying a member's
                                       superblock: never formatted or mounted as it is) */
    char uuid[40];                  /* the filesystem's UUID, as blkid shows it ("" none) */
    char label[32];                 /* its label */
    int  usb;                       /* on a USB bus (the disk's /sys/block/<disk> path) */
    int  raid;                      /* an md array itself (md0): formatted whole, no partition table */
    char array[16];                 /* the running array it (or, for a disk, a partition of it) is in */
} sys_disk_t;

/* Every disk, each followed by its partitions; `rec_path` (may be NULL or
 * "") marks the one recorded onto. Returns how many were filled. */
int sys_disk_list(sys_disk_t *out, int max, const char *rec_path);

/* Where the disk named `ident` is mounted: "uuid:<UUID>" (its
 * filesystem's, any case), "label:<label>", "dev:<device>". 0 with
 * `mnt`, or -1 with `why` ("not connected", "sdb1 is not mounted").
 * `name` (may be NULL) gets the device found. What lets a recording
 * target follow its disk when the devices are named anew (a USB stick
 * found before the SATA disk). */
int sys_disk_find(const char *ident, char *mnt, size_t cap, char *name, size_t ncap, char *why, size_t wcap);

/* A partition's identity for record_targets[].disk: "uuid:..." when its
 * filesystem has one, else "label:...", else "dev:<name>". */
void sys_disk_ident(const sys_disk_t *d, char *out, size_t cap);

/* What tells the disk `name` (or the disk of partition `name`) from
 * another that takes its name later -- it unplugged, another plugged in,
 * the kernel naming them anew: where it sits (sysfs's path to it), its
 * size and model, and what is on it (each partition's size, filesystem,
 * UUID and label; an md member's array). A job that erases a disk takes
 * it when it is asked for and compares it before it erases: a disk with
 * data has its own UUIDs; two blank ones of one model in one place are
 * the same to it, and nothing is lost on either. 0, or -1 when there is
 * no such disk. */
int sys_disk_stamp(const char *name, uint64_t *stamp);

/* The filesystems this system can make, best (the default) first: ext4
 * (mkfs.ext4), exfat (mkfs.exfat), vfat (mkfs.vfat); only those whose
 * tool is there.
 * Returns how many. */
int sys_disk_formats(char out[][8], int max);

/* May `name` be formatted? 0, or -1 with `why` (a system device, not a
 * disk, no medium, no such device). */
int sys_disk_can_format(const char *name, char *why, size_t cap);

/* The mount points of `name` and, for a disk, of its partitions (as
 * /proc/mounts names them). Returns how many. */
int sys_disk_mounts(const char *name, char mnts[][128], int max);

/* Format `name` (a disk: a new partition table, one partition; a
 * partition: just the filesystem) as `fs` (sys_disk_formats) and mount it
 * at /mnt/<device>. Everything on it is lost. 0 with `msg` saying what was
 * done, or -1 with why not. */
int sys_disk_format(const char *name, const char *fs, char *msg, size_t cap);

/* Mount `name` (a disk: each of its partitions that has a filesystem) at
 * /mnt/<device>. 0 or -1, with `msg`. */
int sys_disk_mount(const char *name, char *msg, size_t cap);

/* Unmount `name` (a disk: all its partitions) and remove the mount
 * points. 0 or -1, with `msg` (a mount still in use is named). */
int sys_disk_unmount(const char *name, char *msg, size_t cap);

/* Zeros over the first `bytes` of /dev/<name>, synced. 0, or -1 with `msg`. */
int sys_disk_wipe(const char *name, unsigned long long bytes, char *msg, size_t cap);

/* How long a format waits after a new partition table for the system's
 * own reaction to it (mdev, automount.sh); 0 for the tests. */
void sys_disk_set_settle(int ms);

#endif /* SYS_DISK_H */
