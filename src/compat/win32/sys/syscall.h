/* SPDX-License-Identifier: GPL-3.0-or-later */
/* <sys/syscall.h> on Windows: Linux's getrandom alone, from the system's
 * generator (BCryptGenRandom); ready from the start. */
#ifndef VG_W32_SYS_SYSCALL_H
#define VG_W32_SYS_SYSCALL_H
#include "vg_w32.h"

#define SYS_getrandom 318               /* x86-64 Linux's number; any other: ENOSYS */
long vg_w32_syscall(long nr, ...);
#define syscall vg_w32_syscall
#endif
