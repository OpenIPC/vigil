/* SPDX-License-Identifier: GPL-3.0-or-later */
/* <sys/statvfs.h> on Windows: the volume's sizes (GetDiskFreeSpaceEx), in
 * blocks of one byte; the fields vigil reads. */
#ifndef VG_W32_SYS_STATVFS_H
#define VG_W32_SYS_STATVFS_H
#include "vg_w32.h"

typedef unsigned long long fsblkcnt_t;
typedef unsigned long long fsfilcnt_t;

struct statvfs {
    unsigned long f_bsize, f_frsize;
    fsblkcnt_t    f_blocks, f_bfree, f_bavail;
    fsfilcnt_t    f_files, f_ffree, f_favail;
    unsigned long f_fsid, f_flag, f_namemax;
};
#define ST_RDONLY 1

int vg_w32_statvfs(const char *path, struct statvfs *st);
#define statvfs(p, s) vg_w32_statvfs(p, s)
#endif
