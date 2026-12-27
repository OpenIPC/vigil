/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sys_stat.h — how the system is doing, as figures sampled over time
 * (Operation -> Status): the CPU's load and temperature, memory, each
 * network interface's and disk's traffic, from /proc and /sys under the
 * root (sys.h), and a ring of the last samples for the graphs.
 *
 * The readers only read; the rates are what two readings apart say, so
 * the caller keeps the previous one. Counters that go back (an interface
 * made again, a counter wrapped) give a rate of 0 for that step, never a
 * huge one. */
#ifndef SYS_STAT_H
#define SYS_STAT_H

#include <stddef.h>
#include <stdint.h>

/* ---- a ring of the last samples ----------------------------------------------------- */

#define STAT_HIST_N   300               /* 10 minutes, one sample each 2 s */
#define STAT_NONE     INT32_MIN         /* a sample not known */

typedef struct {
    int32_t v[STAT_HIST_N];
    int     head;                       /* where the next one goes */
    int     n;                          /* how many are kept */
} stat_hist_t;

void stat_hist_push(stat_hist_t *h, int32_t v);
/* The kept samples, oldest first, into `out` (the newest `max` of them
 * when there are more): how many. */
int  stat_hist_copy(const stat_hist_t *h, int32_t *out, int max);
/* The newest sample, STAT_NONE when none. */
int32_t stat_hist_last(const stat_hist_t *h);

/* ---- CPU ---------------------------------------------------------------------------- */

typedef struct {
    unsigned long long busy, total;     /* jiffies since boot, every CPU together */
    unsigned long long v[10];           /* the line's fields: user, nice, system, idle, iowait, irq, ... */
} sys_cpu_t;

/* /proc/stat's "cpu" line. 0, or -1. */
int sys_cpu_parse(const char *text, sys_cpu_t *out);
int sys_cpu_read(sys_cpu_t *out);
/* The load between two readings, in tenths of a percent (0..1000); -1
 * when nothing passed between them. */
int sys_cpu_load(const sys_cpu_t *prev, const sys_cpu_t *cur);

/* The SoC's temperature, whole degrees C, or STAT_NONE when the kernel
 * has no sensor for it. `src` (may be NULL) gets the file read. */
int32_t sys_temp_read(char *src, size_t cap);

/* ---- memory ------------------------------------------------------------------------- */

typedef struct {
    unsigned long long total, avail;    /* bytes: MemTotal, MemAvailable (or free + caches) */
} sys_mem_t;

int sys_mem_parse(const char *text, sys_mem_t *out);
int sys_mem_read(sys_mem_t *out);

/* Seconds since the system started (/proc/uptime), -1. */
long long sys_uptime(void);

/* ---- interfaces and disks: byte counters --------------------------------------------- */

#define SYS_COUNTERS_MAX 16

typedef struct {
    char name[32];
    unsigned long long in, out;         /* bytes: received and sent, read and written */
} sys_counter_t;

/* /proc/net/dev: every interface but lo. How many. */
int sys_netdev_parse(const char *text, sys_counter_t *out, int max);
int sys_netdev_read(sys_counter_t *out, int max);
/* /proc/diskstats: whole disks only (sd*, hd*, mmcblk*, nvme*n*, vd*). */
int sys_diskstats_parse(const char *text, sys_counter_t *out, int max);
int sys_diskstats_read(sys_counter_t *out, int max);

/* `name`'s rates between two readings `ms` apart, bytes a second; 0 for a
 * counter that went back, and -1 when `name` is not in both. */
int sys_counter_rate(const sys_counter_t *prev, int np, const sys_counter_t *cur, int nc, const char *name,
                     unsigned ms, unsigned long long *in_bps, unsigned long long *out_bps);

#endif /* SYS_STAT_H */
