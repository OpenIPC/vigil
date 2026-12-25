/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sys_stat.c — the system's figures for Operation -> Status (sys_stat.h). */
#include "sys_stat.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sys.h"

/* ---- ring --------------------------------------------------------------------------- */

void stat_hist_push(stat_hist_t *h, int32_t v)
{
    h->v[h->head] = v;
    h->head = (h->head + 1) % STAT_HIST_N;
    if (h->n < STAT_HIST_N) ++h->n;
}

int stat_hist_copy(const stat_hist_t *h, int32_t *out, int max)
{
    int n = h->n < max ? h->n : max;
    if (n <= 0) return 0;
    int i = (h->head - n + STAT_HIST_N) % STAT_HIST_N;
    for (int k = 0; k < n; ++k, i = (i + 1) % STAT_HIST_N) out[k] = h->v[i];
    return n;
}

int32_t stat_hist_last(const stat_hist_t *h)
{
    return h->n ? h->v[(h->head + STAT_HIST_N - 1) % STAT_HIST_N] : STAT_NONE;
}

/* ---- CPU ---------------------------------------------------------------------------- */

int sys_cpu_parse(const char *text, sys_cpu_t *out)
{
    /* "cpu  user nice system idle iowait irq softirq steal ...": the time
     * waiting for I/O is idle time, as top counts it. */
    const char *p = strstr(text, "cpu ");
    if (!p || (p != text && p[-1] != '\n')) return -1;
    p += 4;
    unsigned long long v[10] = { 0 };
    int n = 0;
    while (n < 10) {
        char *e;
        unsigned long long x = strtoull(p, &e, 10);
        if (e == p) break;
        v[n++] = x;
        p = e;
        if (*p == '\n') break;
    }
    if (n < 4) return -1;
    unsigned long long total = 0;
    /* guest and guest_nice (8, 9) are counted in user and nice already. */
    for (int i = 0; i < n && i < 8; ++i) total += v[i];
    out->total = total;
    out->busy = total - v[3] - (n > 4 ? v[4] : 0);
    memcpy(out->v, v, sizeof out->v);
    return 0;
}

int sys_cpu_read(sys_cpu_t *out)
{
    char buf[1024];
    if (sys_read("/proc/stat", buf, sizeof buf) < 0) return -1;
    return sys_cpu_parse(buf, out);
}

int sys_cpu_load(const sys_cpu_t *prev, const sys_cpu_t *cur)
{
    /* Field by field, in 32 bits: Hi3536DV100's 4.9 kernel adds a small
     * negative number to its softirq count as 2^32 less it, 22 times in
     * 5 s on a board, so the sum of them all said 100 % for ever; the low
     * half stays right. No field moves by 2^31 between two readings. */
    unsigned long long dt = 0, db = 0;
    for (int i = 0; i < 8; ++i) {
        int32_t d = (int32_t)(uint32_t)(cur->v[i] - prev->v[i]);
        if (d < 0) {
            if (i >= 3 && i <= 6) continue;         /* idle, iowait, irq, softirq may step back a little */
            return -1;
        }
        dt += (unsigned)d;
        if (i != 3 && i != 4) db += (unsigned)d;
    }
    if (!dt) return -1;
    return (int)((db * 1000 + dt / 2) / dt);
}

/* A thermal zone's "temp": millidegrees (a driver or two gives degrees). */
static int32_t zone_temp(int i)
{
    char p[96], line[32];
    snprintf(p, sizeof p, "/sys/class/thermal/thermal_zone%d/temp", i);
    if (!*sys_read_line(p, line, sizeof line)) return STAT_NONE;
    char *e;
    long v = strtol(line, &e, 10);
    if (e == line) return STAT_NONE;
    return (int32_t)(v > 1000 || v < -1000 ? (v + (v < 0 ? -500 : 500)) / 1000 : v);
}

int32_t sys_temp_read(char *src, size_t cap)
{
    /* Linux's thermal zones: the one named for the CPU or SoC, else the
     * first. */
    int first = -1;
    for (int i = 0; i < 8; ++i) {
        char p[96], type[32];
        snprintf(p, sizeof p, "/sys/class/thermal/thermal_zone%d/type", i);
        if (!*sys_read_line(p, type, sizeof type)) continue;
        if (first < 0) first = i;
        for (char *c = type; *c; ++c) *c = (char)tolower((unsigned char)*c);
        if (strstr(type, "cpu") || strstr(type, "soc")) {
            first = i;
            break;
        }
    }
    if (first >= 0) {
        int32_t t = zone_temp(first);
        if (t != STAT_NONE) {
            if (src) snprintf(src, cap, "/sys/class/thermal/thermal_zone%d/temp", first);
            return t;
        }
    }
    /* SigmaStar's infinity2m kernels (SSR621Q, SSD20x) have no thermal
     * zone: their cpufreq driver reads the on-die sensor through the PM
     * SAR ADC once a second and shows it as "Temp=47" (whole degrees,
     * uncalibrated: the eFuse trim is fixed at 400). msys's TEMP_R reads
     * the same sensor, but each read reprograms the SAR's registers. */
    static const char k_ss[] = "/sys/devices/system/cpu/cpufreq/temp_out";
    char line[32];
    if (*sys_read_line(k_ss, line, sizeof line)) {
        const char *v = strchr(line, '=');
        v = v ? v + 1 : line;
        char *e;
        long t = strtol(v, &e, 10);
        if (e != v) {
            if (src) snprintf(src, cap, "%s", k_ss);
            return (int32_t)t;
        }
    }
    if (src && cap) src[0] = 0;
    return STAT_NONE;
}

/* ---- memory ------------------------------------------------------------------------- */

static long long meminfo_kib(const char *text, const char *key)
{
    size_t kl = strlen(key);
    for (const char *p = text; p && *p; p = strchr(p, '\n'), p = p ? p + 1 : NULL)
        if (!strncmp(p, key, kl) && p[kl] == ':') return strtoll(p + kl + 1, NULL, 10);
    return -1;
}

int sys_mem_parse(const char *text, sys_mem_t *out)
{
    long long total = meminfo_kib(text, "MemTotal"), avail = meminfo_kib(text, "MemAvailable");
    if (total <= 0) return -1;
    if (avail < 0) {                    /* before Linux 3.14 */
        long long f = meminfo_kib(text, "MemFree"), b = meminfo_kib(text, "Buffers"),
                  c = meminfo_kib(text, "Cached");
        avail = (f > 0 ? f : 0) + (b > 0 ? b : 0) + (c > 0 ? c : 0);
    }
    if (avail > total) avail = total;
    out->total = (unsigned long long)total << 10;
    out->avail = (unsigned long long)avail << 10;
    return 0;
}

int sys_mem_read(sys_mem_t *out)
{
    char buf[4096];
    if (sys_read("/proc/meminfo", buf, sizeof buf) < 0) return -1;
    return sys_mem_parse(buf, out);
}

long long sys_uptime(void)
{
    char line[64];
    if (!*sys_read_line("/proc/uptime", line, sizeof line)) return -1;
    return strtoll(line, NULL, 10);
}

/* ---- counters ----------------------------------------------------------------------- */

int sys_netdev_parse(const char *text, sys_counter_t *out, int max)
{
    /* "  eth0: rx_bytes rx_packets errs drop fifo frame compressed multicast
     *  tx_bytes ...", after two lines of headings. */
    int n = 0;
    for (const char *p = text; p && *p && n < max; p = strchr(p, '\n'), p = p ? p + 1 : NULL) {
        const char *c = strchr(p, ':'), *nl = strchr(p, '\n');
        if (!c || (nl && c > nl)) continue;
        while (*p == ' ') ++p;
        size_t len = (size_t)(c - p);
        if (!len || len >= sizeof out[n].name || (len == 2 && !strncmp(p, "lo", 2))) continue;
        unsigned long long v[9];
        const char *q = c + 1;
        int k = 0;
        for (; k < 9; ++k) {
            char *e;
            v[k] = strtoull(q, &e, 10);
            if (e == q) break;
            q = e;
        }
        if (k < 9) continue;
        memcpy(out[n].name, p, len);
        out[n].name[len] = 0;
        out[n].in = v[0];
        out[n].out = v[8];
        ++n;
    }
    return n;
}

int sys_netdev_read(sys_counter_t *out, int max)
{
    char buf[4096];
    if (sys_read("/proc/net/dev", buf, sizeof buf) < 0) return 0;
    return sys_netdev_parse(buf, out, max);
}

/* A whole disk's name, not a partition's, a RAM disk's or a loop's. */
static int whole_disk_name(const char *n)
{
    size_t l = strlen(n);
    if ((!strncmp(n, "sd", 2) || !strncmp(n, "hd", 2) || !strncmp(n, "vd", 2)) && l > 2) {
        for (size_t i = 2; i < l; ++i)
            if (!islower((unsigned char)n[i])) return 0;
        return 1;
    }
    if (!strncmp(n, "mmcblk", 6) || !strncmp(n, "nvme", 4)) return !strchr(n + 4, 'p') && !strstr(n, "boot") &&
                                                                   !strstr(n, "rpmb");
    return 0;
}

int sys_diskstats_parse(const char *text, sys_counter_t *out, int max)
{
    /* "   8       0 sda reads merged sectors ms writes merged sectors ...":
     * sectors of 512 bytes, whatever the disk's. */
    int n = 0;
    for (const char *p = text; p && *p && n < max; p = strchr(p, '\n'), p = p ? p + 1 : NULL) {
        unsigned maj, min;
        char name[32];
        unsigned long long rd, rm, rs, rt, wr, wm, ws;
        if (sscanf(p, " %u %u %31s %llu %llu %llu %llu %llu %llu %llu", &maj, &min, name, &rd, &rm, &rs, &rt, &wr,
                   &wm, &ws) != 10)
            continue;
        if (!whole_disk_name(name)) continue;
        memcpy(out[n].name, name, sizeof out[n].name);
        out[n].in = ws * 512;               /* in: what goes onto the disk */
        out[n].out = rs * 512;
        ++n;
    }
    return n;
}

int sys_diskstats_read(sys_counter_t *out, int max)
{
    char buf[8192];
    if (sys_read("/proc/diskstats", buf, sizeof buf) < 0) return 0;
    return sys_diskstats_parse(buf, out, max);
}

static const sys_counter_t *find(const sys_counter_t *c, int n, const char *name)
{
    for (int i = 0; i < n; ++i)
        if (!strcmp(c[i].name, name)) return &c[i];
    return NULL;
}

static unsigned long long rate(unsigned long long a, unsigned long long b, unsigned ms)
{
    return b >= a ? (b - a) * 1000 / ms : 0;
}

int sys_counter_rate(const sys_counter_t *prev, int np, const sys_counter_t *cur, int nc, const char *name,
                     unsigned ms, unsigned long long *in_bps, unsigned long long *out_bps)
{
    const sys_counter_t *a = find(prev, np, name), *b = find(cur, nc, name);
    *in_bps = *out_bps = 0;
    if (!a || !b || !ms) return -1;
    *in_bps = rate(a->in, b->in, ms);
    *out_bps = rate(a->out, b->out, ms);
    return 0;
}
