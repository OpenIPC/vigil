/* SPDX-License-Identifier: GPL-3.0-or-later */
/* <sys/resource.h> on Windows: the descriptor limit, the C runtime's. */
#ifndef VG_W32_SYS_RESOURCE_H
#define VG_W32_SYS_RESOURCE_H
#include "vg_w32.h"

typedef unsigned long long rlim_t;
struct rlimit { rlim_t rlim_cur, rlim_max; };
#define RLIM_INFINITY  (~0ull)
#define RLIMIT_NOFILE  7

int vg_w32_getrlimit(int res, struct rlimit *rl);
#define getrlimit(r, l) vg_w32_getrlimit(r, l)
#endif
