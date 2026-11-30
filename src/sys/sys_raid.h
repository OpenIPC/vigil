/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sys_raid.h — RAID arrays of the recorder's disks: Linux md, made and
 * repaired with mdadm (docs/management.md, "RAID").
 *
 * vigild does not do RAID itself: the kernel's md driver mirrors, stripes
 * and rebuilds, mdadm writes the superblocks, and an array is one more
 * block device (/dev/md0) that the Disk Manager formats, mounts and
 * records onto like any disk. What is here:
 *
 *   state    read from sysfs (/sys/block/mdN/md: level, raid_disks,
 *            degraded, array_state, sync_action, sync_completed, and each
 *            member's dev-<name>/state and slot), never from mdadm's text;
 *   actions  mdadm --create, --add, --fail/--remove, --stop and
 *            --zero-superblock, --assemble; the md modules loaded first
 *            (modprobe md_mod, raid0, raid1, raid10, raid456);
 *   config   /etc/mdadm.conf rewritten after each change (mdadm --detail
 *            --scan), so the arrays come back as the same /dev/mdN.
 *
 * Arrays are made of whole disks (a member's first 2 MiB wiped first, so
 * no old partition table or filesystem survives on it), with metadata 1.2:
 * its superblock at 4 KiB and the data after it, so a mirror's member is
 * never mounted on its own by the firmware's automount.
 *
 * Every function that changes something blocks (mdadm waits for the
 * kernel): call them from a worker thread, recording held off the disks'
 * mounts first. Paths and commands go through sys.h, so the tests run all
 * of it on a fake system.
 */
#ifndef SYS_RAID_H
#define SYS_RAID_H

#include <stddef.h>

#include "sys_disk.h"

#define SYS_RAID_MAX     8
#define SYS_RAID_MEMBERS 8

/* An array's state, worst first. */
typedef enum {
    RAID_FAILED,                    /* too few members to read it all: its data is lost or unreachable */
    RAID_INACTIVE,                  /* assembled, not running (members missing at assembly) */
    RAID_DEGRADED,                  /* running without one (or more) of its members, no rebuild */
    RAID_REBUILDING,                /* a member being rebuilt (sync_action recover) */
    RAID_RESYNCING,                 /* the members made the same (after creation, after a power cut) */
    RAID_CHECKING,                  /* a check or repair the user asked for */
    RAID_CLEAN,
} raid_state_t;

typedef enum {
    RAID_M_OK,                      /* in_sync */
    RAID_M_REBUILDING,              /* in a slot, being written */
    RAID_M_SPARE,                   /* no slot: taken when one fails */
    RAID_M_FAILED,                  /* faulty */
    RAID_M_MISSING,                 /* a slot with no device (gone, or removed) */
} raid_member_state_t;

typedef struct {
    char name[32];                  /* "sdb"; "" for a missing slot */
    int  slot;                      /* -1: none (a spare) */
    raid_member_state_t state;
} sys_raid_member_t;

typedef struct {
    char name[16];                  /* "md0" */
    char level[12];                 /* "raid1", "raid0", "raid5", "raid10", ... */
    int  raid_disks;                /* the members it is made of */
    int  degraded;                  /* how many of them are missing or failed */
    raid_state_t state;
    char array_state[20];           /* md's: clean, active, inactive, read-auto, ... */
    char sync_action[12];           /* md's: idle, resync, recover, check, repair */
    int  progress;                  /* of a resync or rebuild, per mille; -1 none */
    long speed_kb;                  /* of it, KiB/s; 0 none */
    unsigned long long size;        /* bytes; 0 while not running */
    unsigned long long done, total; /* sectors of the resync or rebuild */
    int  n_members;                 /* the slots first (by slot, missing ones too), then spares */
    sys_raid_member_t m[SYS_RAID_MEMBERS];
} sys_raid_t;

const char *sys_raid_state_name(raid_state_t s);    /* "clean", "degraded", ... */
const char *sys_raid_member_state_name(raid_member_state_t s);  /* "ok", "rebuilding", ... */

/* Every md array in /sys/block, by name. Returns how many. */
int sys_raid_list(sys_raid_t *out, int max);
/* One array by name: 0, or -1. */
int sys_raid_get(const char *name, sys_raid_t *out);

/* Can this system make arrays? mdadm, and md in the kernel (built in,
 * loaded, or a module to load). 0, or -1 with `why`. */
int sys_raid_supported(char *why, size_t cap);

/* The levels this system can make ("raid1", "raid0", "raid10", "raid5",
 * in that order: the mirror first), those whose personality is in the
 * kernel or a module. Returns how many. */
int sys_raid_levels(char out[][8], int max);

/* The fewest members of a level (raid1 2, raid0 2, raid5 3, raid10 4); 0
 * for one vigild does not make. */
int sys_raid_min_disks(const char *level);

/* How many members can fail before the array is lost (raid1 n-1, raid5 1,
 * raid10 1 for certain, raid0 0), and the room it gives out of `n` disks
 * of `size` bytes (the smallest). */
int sys_raid_redundancy(const char *level, int n);
unsigned long long sys_raid_capacity(const char *level, int n, unsigned long long size);

/* Would the array still be readable if member `name` failed? 1 yes. */
int sys_raid_survives_without(const sys_raid_t *a, const char *name);

/* May `disk` become a member (of a new array, or added to one)? A whole
 * disk with a medium, not read-only, not the system's, not in an array,
 * at least 1 GiB. 0, or -1 with `why`. Its partitions may be mounted: the
 * caller unmounts them (sys_disk_mounts). */
int sys_raid_can_use(const char *disk, char *why, size_t cap);
/* The same against a list sys_disk_list made. */
int sys_raid_usable(const sys_disk_t *all, int n, const char *disk, char *why, size_t cap);

/* A new array of level `level` from the `n` disks: the members wiped and
 * their partitions dropped, mdadm --create (an internal bitmap for the
 * redundant levels, so that a power cut costs a short resync, not a whole
 * one), mdadm.conf written. `name` gets the array's ("md0"). 0, or -1;
 * `msg` says what was done or why not. */
int sys_raid_create(const char *level, const char *const *disks, int n, char *name, size_t ncap, char *msg,
                    size_t cap);

/* `disk` into array `md`: in place of a failed or missing member (the
 * failed ones are taken out first), the kernel then rebuilds onto it; as
 * a spare when none is missing. */
int sys_raid_add(const char *md, const char *disk, char *msg, size_t cap);

/* Member `member` out of `md` (marked failed first, as the kernel would);
 * refused when the array could not do without it. A member already gone
 * ("" or not a device any more) takes the failed and detached ones out. */
int sys_raid_remove(const char *md, const char *member, char *msg, size_t cap);

/* Stop array `md` (nothing of it mounted) and erase its members'
 * superblocks: the disks are free again, everything on the array lost. */
int sys_raid_delete(const char *md, char *msg, size_t cap);

/* Assemble the arrays whose members are there and not running yet
 * (mdadm --assemble --scan --run: a degraded one too, so that recording
 * goes on after a disk died). 0 when something was assembled. */
int sys_raid_assemble(char *msg, size_t cap);

/* The disks and partitions that carry an md superblock but are in no
 * running array (mdadm could assemble them). Returns how many. */
int sys_raid_loose(char names[][32], int max);

#endif /* SYS_RAID_H */
