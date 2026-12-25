/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_sys_stat.c — Operation -> Status's figures (sys_stat.h): the ring
 * of samples, CPU load, memory, the temperature's sources, interface and
 * disk rates, on a fake /proc and /sys. */
#include <stdio.h>
#include <string.h>

#include "sys.h"
#include "sys_fake.h"
#include "sys_stat.h"

void test_sys_stat(void);

static void test_hist(void)
{
    static stat_hist_t h;
    int32_t out[STAT_HIST_N];
    memset(&h, 0, sizeof h);
    CHECK(stat_hist_copy(&h, out, STAT_HIST_N) == 0 && stat_hist_last(&h) == STAT_NONE, "empty");
    for (int i = 1; i <= 3; ++i) stat_hist_push(&h, i);
    CHECK(stat_hist_copy(&h, out, STAT_HIST_N) == 3 && out[0] == 1 && out[2] == 3 && stat_hist_last(&h) == 3,
          "three, oldest first");
    CHECK(stat_hist_copy(&h, out, 2) == 2 && out[0] == 2 && out[1] == 3, "the newest two");
    for (int i = 4; i <= STAT_HIST_N + 10; ++i) stat_hist_push(&h, i);
    int n = stat_hist_copy(&h, out, STAT_HIST_N);
    CHECK(n == STAT_HIST_N && out[0] == 11 && out[STAT_HIST_N - 1] == STAT_HIST_N + 10,
          "full: the oldest dropped (%d: %d .. %d)", n, out[0], out[n - 1]);
    CHECK(stat_hist_last(&h) == STAT_HIST_N + 10, "last after wrapping");
}

static void test_cpu(void)
{
    sys_cpu_t a, b;
    CHECK(sys_cpu_parse("cpu  100 0 100 700 100 0 0 0 0 0\ncpu0 50 0 50 350 50 0 0 0 0 0\n", &a) == 0 &&
              a.total == 1000 && a.busy == 200,
          "busy leaves out idle and iowait: %llu of %llu", a.busy, a.total);
    CHECK(sys_cpu_parse("cpu  300 0 200 1300 200 0 0 0 0 0\n", &b) == 0, "second");
    CHECK(sys_cpu_load(&a, &b) == 300, "300 busy of 1000: 30.0 %%: %d", sys_cpu_load(&a, &b));
    CHECK(sys_cpu_load(&b, &b) == -1, "no time between: unknown");
    CHECK(sys_cpu_load(&b, &a) == -1, "counters back: unknown");
    /* A Hi3536DV100 whose kernel broke its softirq count, 5 s apart: the
     * tile said 100 % all day. */
    CHECK(sys_cpu_parse("cpu  262688 1139 552712 1866432 151193 144538 192925636193851 0 0 0\n", &a) == 0 &&
              sys_cpu_parse("cpu  262737 1139 552811 1866635 151236 144571 193020125474401 0 0 0\n", &b) == 0 &&
              sys_cpu_load(&a, &b) == 471,
          "a softirq count with 2^32 added over and over: 47.1 %% (%d)", sys_cpu_load(&a, &b));
    CHECK(sys_cpu_parse("cpu  1 2 3\n", &a) == -1 && sys_cpu_parse("intr 1 2 3 4 5\n", &a) == -1, "malformed");
    CHECK(sys_cpu_parse("cpu  10 0 10 80\n", &a) == 0 && a.total == 100 && a.busy == 20, "an old kernel's four");
    /* guest time is in user already. */
    CHECK(sys_cpu_parse("cpu  100 0 0 100 0 0 0 0 50 0\n", &a) == 0 && a.total == 200 && a.busy == 100, "guest");

    fake_init();
    fake_file("/proc/stat", "cpu  1 1 1 7 0 0 0 0 0 0\n");
    CHECK(sys_cpu_read(&a) == 0 && a.total == 10 && a.busy == 3, "read through the root");
    fake_done();
}

static void test_mem(void)
{
    sys_mem_t m;
    CHECK(sys_mem_parse("MemTotal:          86016 kB\nMemFree:      20000 kB\nMemAvailable:   43008 kB\n", &m) == 0 &&
              m.total == 86016ull << 10 && m.avail == 43008ull << 10,
          "MemTotal, MemAvailable");
    CHECK(sys_mem_parse("MemTotal: 1000 kB\nMemFree: 100 kB\nBuffers: 50 kB\nCached: 250 kB\n", &m) == 0 &&
              m.avail == 400ull << 10,
          "no MemAvailable: free + buffers + cached");
    CHECK(sys_mem_parse("MemFree: 100 kB\n", &m) == -1, "no total");
    fake_init();
    fake_file("/proc/uptime", "93784.52 150000.00\n");
    CHECK(sys_uptime() == 93784, "uptime");
    fake_done();
}

static void test_temp(void)
{
    char src[96];
    fake_init();
    CHECK(sys_temp_read(src, sizeof src) == STAT_NONE && !src[0], "no sensor");
    /* SigmaStar infinity2m: no thermal zone, the cpufreq driver's line. */
    fake_file("/sys/devices/system/cpu/cpufreq/temp_out", "Temp=47\n");
    CHECK(sys_temp_read(src, sizeof src) == 47 && strstr(src, "temp_out"), "infinity2m: %s", src);
    /* A thermal zone wins; the CPU's over another. */
    fake_file("/sys/class/thermal/thermal_zone0/type", "gpu-thermal\n");
    fake_file("/sys/class/thermal/thermal_zone0/temp", "39000\n");
    CHECK(sys_temp_read(src, sizeof src) == 39 && strstr(src, "zone0"), "the only zone: %s", src);
    fake_file("/sys/class/thermal/thermal_zone1/type", "soc-thermal\n");
    fake_file("/sys/class/thermal/thermal_zone1/temp", "51500\n");
    CHECK(sys_temp_read(src, sizeof src) == 52 && strstr(src, "zone1"), "the SoC's, rounded: %s", src);
    fake_done();
}

static void test_counters(void)
{
    static const char dev1[] =
        "Inter-|   Receive                                                |  Transmit\n"
        " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed\n"
        "    lo:    1000      10    0    0    0     0          0         0     1000      10    0    0    0     0       0          0\n"
        "  eth0: 1000000    1000    0    0    0     0          0         0   200000     500    0    0    0     0       0          0\n"
        " wlan0:       0       0    0    0    0     0          0         0        0       0    0    0    0     0       0          0\n";
    static const char dev2[] =
        "Inter-|   Receive\n face |bytes\n"
        "  eth0: 3500000    3000    0    0    0     0          0         0   450000     900    0    0    0     0       0          0\n"
        " wlan0:       0       0    0    0    0     0          0         0        0       0    0    0    0     0       0          0\n";
    sys_counter_t a[SYS_COUNTERS_MAX], b[SYS_COUNTERS_MAX];
    int na = sys_netdev_parse(dev1, a, SYS_COUNTERS_MAX), nb = sys_netdev_parse(dev2, b, SYS_COUNTERS_MAX);
    CHECK(na == 2 && !strcmp(a[0].name, "eth0") && a[0].in == 1000000 && a[0].out == 200000 &&
              !strcmp(a[1].name, "wlan0"),
          "lo left out, eth0's bytes: %d", na);
    unsigned long long rx, tx;
    CHECK(sys_counter_rate(a, na, b, nb, "eth0", 2000, &rx, &tx) == 0 && rx == 1250000 && tx == 125000,
          "2.5 MB in 2 s: %llu B/s in, %llu out", rx, tx);
    CHECK(sys_counter_rate(b, nb, a, na, "eth0", 2000, &rx, &tx) == 0 && rx == 0 && tx == 0,
          "counters back (the interface made again): 0, not a huge rate");
    CHECK(sys_counter_rate(a, na, b, nb, "eth1", 2000, &rx, &tx) == -1, "not there");
    CHECK(sys_counter_rate(a, na, b, nb, "eth0", 0, &rx, &tx) == -1, "no time");

    static const char ds[] =
        "   1       0 ram0 0 0 0 0 0 0 0 0 0 0 0\n"
        "   7       0 loop0 0 0 0 0 0 0 0 0 0 0 0\n"
        "   8       0 sda 100 0 2048 10 50 0 4096 20 0 30 30\n"
        "   8       1 sda1 100 0 2048 10 50 0 4096 20 0 30 30\n"
        " 179       0 mmcblk0 1 0 8 0 0 0 0 0 0 0 0\n"
        " 179       1 mmcblk0p1 1 0 8 0 0 0 0 0 0 0 0\n"
        " 259       0 nvme0n1 1 0 8 0 1 0 8 0 0 0 0\n";
    int nd = sys_diskstats_parse(ds, a, SYS_COUNTERS_MAX);
    CHECK(nd == 3 && !strcmp(a[0].name, "sda") && a[0].in == 4096ull * 512 && a[0].out == 2048ull * 512 &&
              !strcmp(a[1].name, "mmcblk0") && !strcmp(a[2].name, "nvme0n1"),
          "whole disks only, sectors of 512: %d", nd);

    fake_init();
    fake_file("/proc/net/dev", dev1);
    fake_file("/proc/diskstats", ds);
    CHECK(sys_netdev_read(a, SYS_COUNTERS_MAX) == 2 && sys_diskstats_read(b, SYS_COUNTERS_MAX) == 3,
          "read through the root");
    fake_done();
}

void test_sys_stat(void)
{
    test_hist();
    test_cpu();
    test_mem();
    test_temp();
    test_counters();
}
