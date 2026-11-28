/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_sys_fwup.c — the firmware backend (sys_fwup.h) on a fake root with
 * real release archives: gzip, tar and md5sum are the host's, `mount` of
 * the rootfs is faked (it would need root). */
#define _DEFAULT_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include "sys.h"
#include "sys_fake.h"
#include "sys_fwup.h"

void test_sys_fwup(void);

static sys_ops_t g_real;
static char      g_peek_release[512];       /* what the mounted rootfs's os-release says */
static int       g_mounts;

/* The host's tools, but mount and umount of the peek and U-Boot's env. */
static int t_run(const char *const *argv, const char *input, int timeout_s, char *out, size_t cap)
{
    if (!strcmp(argv[0], "mount")) {
        int n = 0;
        while (argv[n]) ++n;
        char p[600];
        snprintf(p, sizeof p, "%s/etc", argv[n - 1]);
        mkdir(p, 0755);
        snprintf(p, sizeof p, "%s/etc/os-release", argv[n - 1]);
        FILE *f = fopen(p, "w");
        if (f) {
            fputs(g_peek_release, f);
            fclose(f);
        }
        ++g_mounts;
        if (cap) out[0] = 0;
        return g_peek_release[0] ? 0 : 32;
    }
    if (!strcmp(argv[0], "umount")) {
        char p[600];
        snprintf(p, sizeof p, "%s/etc/os-release", argv[1]);
        unlink(p);
        snprintf(p, sizeof p, "%s/etc", argv[1]);
        rmdir(p);
        if (cap) out[0] = 0;
        return 0;
    }
    if (!strcmp(argv[0], "fw_printenv")) {
        snprintf(out, cap, "ssr621q\n");
        return 0;
    }
    return g_real.run(argv, input, timeout_s, out, cap);
}

static void sh(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void sh(const char *fmt, ...)
{
    char cmd[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(cmd, sizeof cmd, fmt, ap);
    va_end(ap);
    if (system(cmd) != 0) CHECK(0, "setup: %s", cmd);
}

/* A release archive at `rel` (under the root): firmware.bin.<soc> (a
 * uImage named for `ksoc`, then a squashfs at the next 64 KiB), its
 * .md5sum (`bad_md5`: of something else; `no_md5`: none). */
static void make_archive(const char *rel, const char *soc, const char *ksoc, int bad_md5, int no_md5)
{
    char d[512];
    snprintf(d, sizeof d, "%s/build-archive", fake_root);
    sh("rm -rf '%s' && mkdir -p '%s'", d, d);
    /* The uImage: magic, a timestamp, the payload's size, the name. */
    char hdr[64];
    memset(hdr, 0, sizeof hdr);
    const unsigned char magic[4] = { 0x27, 0x05, 0x19, 0x56 }, stamp[4] = { 0x69, 0x29, 0x0f, 0x00 };
    const unsigned size = 100000;
    memcpy(hdr, magic, 4);
    memcpy(hdr + 8, stamp, 4);
    hdr[12] = (char)(size >> 24);
    hdr[13] = (char)(size >> 16);
    hdr[14] = (char)(size >> 8);
    hdr[15] = (char)size;
    snprintf(hdr + 32, 32, "Linux-4.9.84-%s", ksoc);
    char p[600];
    snprintf(p, sizeof p, "%s/firmware.bin.%s", d, soc);
    FILE *f = fopen(p, "wb");
    if (!f) return;
    fwrite(hdr, 1, 64, f);
    for (unsigned i = 0; i < size; ++i) fputc((int)(i * 7 & 0xff), f);
    long pad = 65536 * 2 - (64 + size);
    for (long i = 0; i < pad; ++i) fputc(0xff, f);
    fwrite("hsqs", 1, 4, f);
    for (int i = 0; i < 50000; ++i) fputc(i & 0xff, f);
    fclose(f);
    if (!no_md5) {
        if (bad_md5) sh("cd '%s' && echo 0123456789abcdef0123456789abcdef'  'firmware.bin.%s > firmware.bin.%s.md5sum", d,
                        soc, soc);
        else sh("cd '%s' && md5sum firmware.bin.%s > firmware.bin.%s.md5sum", d, soc, soc);
    }
    char out[512];
    sys_path(out, sizeof out, rel);
    sh("mkdir -p \"$(dirname '%s')\" && tar -C '%s' -czf '%s' .", out, d, out);
}

static const char k_release[] = "NAME=Buildroot\nOPENIPC_VERSION=2.6.11.27\n"
                                "GITHUB_VERSION=\"master+11d097c, 2026-11-27\"\nBUILD_OPTION=lite\n"
                                "BUILD_ID=nightly-20261127-11d097c\nBUILD_PLATFORM=ssr621q_lite\nTIME_STAMP=1795805739\n";

static const char k_manifest[] =
    "# OpenIPC firmware build index\n# columns: build_id platform flash size url\n"
    "nightly-20261128-aaaaaaa ssr621q_lite nor_split 5804947 https://x/n28/openipc.ssr621q-nor-lite-split.tgz\n"
    "nightly-20261128-aaaaaaa ssc335_lite nor_split 7221071 https://x/n28/openipc.ssc335-nor-lite-split.tgz\n"
    "nightly-20261127-11d097c ssr621q_lite nor 5000000 https://x/n27/openipc.ssr621q-nor-lite.tgz\n"
    "nightly-20261127-11d097c ssr621q_lite nor_split 5805090 https://x/n27/openipc.ssr621q-nor-lite-split.tgz\n"
    "nightly-20261126-2c494ee ssr621q_lite nor_split 5804868 https://x/n26/openipc.ssr621q-nor-lite-split.tgz\n"
    "nightly-20261126-2c494ee ssr621q_lite nand 9999999 https://x/n26/openipc.ssr621q-nand-lite.tgz\n"
    "nightly-20261128-aaaaaaa gk7205v200_lite nor 4816084 https://x/n28/openipc.gk7205v200-nor-lite.tgz\n"
    "@channel nightly nightly-20261128-aaaaaaa\n@channel latest nightly-20261126-2c494ee\n"
    "@alias gk7205v210 gk7205v200\n";

static const char k_log[] =
    "\033[1;33mOpenIPC System Updater v1.0.87\033[0m\n"
    "\033[1;36m\nVendor\tSigmaStar\nSoC\tssr621q\nModel\tssr621q\033[0m\n"
    "\033[1;37m\nStop services, sync files, free up memory\033[0m\n"
    "Stopping vigild: OK\n  PID USER       VSZ STAT COMMAND\n    1 root      1652 S    init\n"
    "\033[1;33m\nFirmware\033[0m\n"
    "./firmware.bin.ssr621q\n\033[1;32mLocal archive unpacked\033[0m\n"
    "\033[1;36m==================================================================\033[0m\n"
    "\033[1;36m UPDATING: local-20261127-build (local+build, 2026-11-27)\033[0m\n"
    "\033[1;36m       TO: nightly-20261127-11d097c (master+11d097c, 2026-11-27)\033[0m\n"
    "\033[1;37m\nProtected: flashing continues even if this terminal disconnects.\033[0m\n"
    "\033[1;37m\nMoving the flash phase into RAM\033[0m\n"
    "RAM left to flash from: 51234 KB\n"
    "\033[1;37m\nHanding PID 1 over to the RAM root.\033[0m\n";

static const char k_log_flash[] =
    "\033[1;34mFlashing from RAM (pid 1)\033[0m\n"
    "\033[1;33m\nFirmware (split NOR image)\033[0m\n"
    "Update firmware from /tmp/firmware.bin.ssr621q\n"
    "Split NOR layout: firmware.bin at 0x50000, the kernel divides it at boot\n"
    "Writing /tmp/firmware.bin.ssr621q at 0x50000\n"
    "Settings staged at 0x7b0000 for the first boot\n"
    "\033[1;32mFirmware updated\033[0m\n"
    "\033[1;37m\nUnconditional reboot\033[0m\n";

void test_sys_fwup(void)
{
    sys_set_ops(NULL);
    g_real = *sys_ops();
    fake_init();
    static const sys_ops_t ops = { .run = t_run };
    sys_set_ops(&ops);
    fake_mkdir(FW_DIR);

    /* ---- builds ---- */
    fw_build_t b;
    CHECK(fw_release_parse(k_release, &b) == 0 && !strcmp(b.id, "nightly-20261127-11d097c") &&
          !strcmp(b.version, "master+11d097c, 2026-11-27") && !strcmp(b.platform, "ssr621q_lite") &&
          !strcmp(b.soc, "ssr621q") && !strcmp(b.option, "lite") && b.stamp == 1795805739, "os-release: %s %s %s",
          b.id, b.version, b.soc);
    CHECK(fw_release_parse("NAME=x\n", &b) < 0, "no build: -1");
    fake_file("/etc/os-release", "OPENIPC_VERSION=2.3\nBUILD_ID=local-20261127-build\n");
    fw_current(&b);
    CHECK(!strcmp(b.soc, "ssr621q") && !strcmp(b.id, "local-20261127-build"), "no platform: U-Boot's soc (%s)", b.soc);
    CHECK(fw_id_date("nightly-20261127-11d097c") == 1795737600 && fw_id_date("local-20261127-build") == 1795737600 &&
          fw_id_date("abc") == 0 && fw_id_date("x-2026") == 0, "dates in build ids");

    /* ---- the manifest ---- */
    char url[256];
    fw_release_parse(k_release, &b);
    unsetenv("MANIFEST_URL");
    fw_manifest_url(&b, url, sizeof url);
    CHECK(!strcmp(url, "https://openipc.github.io/firmware/manifest.flat"), "stock build: firmware's (%s)", url);
    fw_build_t dev = b;
    snprintf(dev.platform, sizeof dev.platform, "gk7205v210_lite_cam1");
    fw_manifest_url(&dev, url, sizeof url);
    CHECK(!strcmp(url, "https://openipc.github.io/builder/manifest.flat"), "a device profile: builder's");
    setenv("MANIFEST_URL", "file:///x/m.flat", 1);
    fw_manifest_url(&b, url, sizeof url);
    CHECK(!strcmp(url, "file:///x/m.flat"), "MANIFEST_URL wins");
    unsetenv("MANIFEST_URL");

    fake_file(FW_DIR "/manifest", k_manifest);
    fw_index_t x;
    char err[256];
    CHECK(fw_manifest_read(FW_DIR "/manifest", &b, &x, err, sizeof err) == 0, "manifest: %s", err);
    CHECK(!strcmp(x.key, "ssr621q_lite") && x.n == 3 && !strcmp(x.b[0].id, "nightly-20261128-aaaaaaa") &&
          !strcmp(x.b[1].id, "nightly-20261127-11d097c") && !strcmp(x.b[1].flash, "nor_split") &&
          x.b[1].size == 5805090 && strstr(x.b[1].url, "-split.tgz") && x.listed && !x.more,
          "this board's builds, the split package of each, no NAND one: %d %s %s", x.n, x.b[1].flash, x.b[1].url);
    const fw_offer_t *o = fw_index_pick(&x, "nightly");
    CHECK(o && !strcmp(o->id, "nightly-20261128-aaaaaaa"), "nightly");
    o = fw_index_pick(&x, "latest");
    CHECK(o && !strcmp(o->id, "nightly-20261126-2c494ee"), "latest");
    CHECK(fw_index_pick(&x, "nightly-20261127-11d097c") && !fw_index_pick(&x, "nightly-2025") &&
          !fw_index_pick(&x, ""), "a build by id");
    fw_build_t al = b;
    snprintf(al.platform, sizeof al.platform, "gk7205v210_lite");
    snprintf(al.soc, sizeof al.soc, "gk7205v210");
    CHECK(fw_manifest_read(FW_DIR "/manifest", &al, &x, err, sizeof err) == 0 && !strcmp(x.key, "gk7205v200_lite") &&
          x.n == 1 && !x.listed, "an aliased SoC: its model's builds (%s, %d)", x.key, x.n);
    fw_build_t none = b;
    snprintf(none.platform, sizeof none.platform, "hi3536dv100_lite");
    snprintf(none.soc, sizeof none.soc, "hi3536dv100");
    CHECK(fw_manifest_read(FW_DIR "/manifest", &none, &x, err, sizeof err) == 0 && x.n == 0, "not listed: none");
    fake_file(FW_DIR "/manifest", "<html>rate limited</html>\n");
    CHECK(fw_manifest_read(FW_DIR "/manifest", &b, &x, err, sizeof err) < 0 && strstr(err, "no builds"),
          "not a manifest: %s", err);

    /* ---- archives ---- */
    fw_archive_t a;
    const char *ap = "/mnt/sda1/openipc.ssr621q-nor-lite-split.tgz";
    make_archive(ap, "ssr621q", "ssr621q", 0, 0);
    CHECK(fw_archive_list(ap, "ssr621q", &a, err, sizeof err) == 0, "list: %s", err);
    CHECK(a.combined && a.n == 1 && !strcmp(a.img[0].name, "firmware.bin.ssr621q") && strlen(a.img[0].md5) == 32 &&
          a.img[0].size == 65536 * 2 + 50004 && !strcmp(a.soc, "ssr621q") && a.mtime > 0 && a.bytes > 0,
          "a split NOR archive: %s %llu %s", a.img[0].name, a.img[0].size, a.img[0].md5);
    snprintf(g_peek_release, sizeof g_peek_release, "%s", "BUILD_ID=nightly-20261128-aaaaaaa\n"
                                                         "GITHUB_VERSION=\"master+aaaaaaa, 2026-11-28\"\n"
                                                         "BUILD_PLATFORM=ssr621q_lite\n");
    g_mounts = 0;
    fake_file("/proc/meminfo", "MemTotal: 84000 kB\nMemAvailable: 51200 kB\n");
    CHECK(fw_archive_check(ap, &a, err, sizeof err) == 0, "check: %s", err);
    CHECK(!strcmp(a.kernel, "Linux-4.9.84-ssr621q") && a.kernel_time == 0x69290f00 &&
          !strcmp(a.to.id, "nightly-20261128-aaaaaaa") && !a.to_note[0] && g_mounts == 1 &&
          !fake_exists(FW_DIR "/peek.squashfs") && !fake_exists(FW_DIR "/peek"),
          "kernel, build in the rootfs, peek cleaned up: %s %s %s", a.kernel, a.to.id, a.to_note);
    /* Short of memory: no look inside, still fine. */
    fake_file("/proc/meminfo", "MemTotal: 84000 kB\nMemAvailable: 9000 kB\n");
    CHECK(fw_archive_check(ap, &a, err, sizeof err) == 0 && strstr(a.to_note, "memory") && !a.to.id[0],
          "short of memory: not looked at (%s)", a.to_note);
    fake_file("/proc/meminfo", "MemTotal: 84000 kB\nMemAvailable: 51200 kB\n");
    g_peek_release[0] = 0;
    CHECK(fw_archive_check(ap, &a, err, sizeof err) == 0 && strstr(a.to_note, "cannot mount"),
          "a rootfs that does not mount: said, not refused (%s)", a.to_note);

    make_archive("/tmp/bad.tgz", "ssr621q", "ssr621q", 1, 0);
    CHECK(fw_archive_list("/tmp/bad.tgz", "ssr621q", &a, err, sizeof err) == 0 &&
          fw_archive_check("/tmp/bad.tgz", &a, err, sizeof err) < 0 && strstr(err, "does not match its checksum"),
          "a bad checksum: %s", err);
    make_archive("/tmp/nomd5.tgz", "ssr621q", "ssr621q", 0, 1);
    CHECK(fw_archive_list("/tmp/nomd5.tgz", "ssr621q", &a, err, sizeof err) < 0 && strstr(err, "no .md5sum"),
          "no checksum: %s", err);
    make_archive("/tmp/other.tgz", "ssc335", "ssc335", 0, 0);
    CHECK(fw_archive_list("/tmp/other.tgz", "ssr621q", &a, err, sizeof err) < 0 &&
          strstr(err, "for ssc335: this recorder is an ssr621q"), "another SoC: %s", err);
    make_archive("/tmp/kernel.tgz", "ssr621q", "ssc335", 0, 0);
    CHECK(fw_archive_list("/tmp/kernel.tgz", "ssr621q", &a, err, sizeof err) == 0 &&
          fw_archive_check("/tmp/kernel.tgz", &a, err, sizeof err) < 0 && strstr(err, "kernel is built for ssc335"),
          "a kernel for another SoC: %s", err);
    char full[512], cut[512];
    sys_path(full, sizeof full, ap);
    sys_path(cut, sizeof cut, "/tmp/cut.tgz");
    sh("head -c $(( $(stat -c %%s '%s') / 2 )) '%s' > '%s'", full, full, cut);
    CHECK(fw_archive_list("/tmp/cut.tgz", "ssr621q", &a, err, sizeof err) < 0 && strstr(err, "gzip"),
          "cut short: %s", err);
    fake_file("/tmp/plain.tgz", "this is not an archive\n");
    CHECK(fw_archive_list("/tmp/plain.tgz", "ssr621q", &a, err, sizeof err) < 0, "not gzip: %s", err);
    CHECK(fw_archive_list("/tmp/none.tgz", "ssr621q", &a, err, sizeof err) < 0, "missing: %s", err);

    /* ---- archives on disks ---- */
    make_archive("/mnt/sda1/fw/openipc.ssc335-nor-lite-split.tgz", "ssc335", "ssc335", 0, 0);
    fake_file("/mnt/sdb1/backup.tgz", "x");
    fake_file("/mnt/sdb1/deep/er/openipc.ssr621q-nor-lite.tgz", "x");
    fw_file_t files[FW_FILES];
    int others = 0;
    int n = fw_find_archives("ssr621q", files, FW_FILES, &others);
    CHECK(n == 2 && files[0].ours && !strcmp(files[0].path, ap) && !files[1].ours &&
          !strcmp(files[1].soc, "ssc335") && others == 1, "archives on disks: %d, %s, %d other", n,
          n ? files[0].path : "", others);

    /* ---- sysupgrade's output ---- */
    fw_su_t p;
    memset(&p, 0, sizeof p);
    p.write_pct = -1;
    for (const char *l = k_log; *l;) {
        const char *nl = strchr(l, '\n');
        char line[512];
        size_t len = nl ? (size_t)(nl - l) + 1 : strlen(l);
        size_t k = len < sizeof line ? len : sizeof line - 1;
        memcpy(line, l, k);
        line[k] = 0;
        fw_su_line(&p, line);
        l += len;
    }
    CHECK(p.stage == FW_SU_PIVOT && p.percent == 52 && !p.failed && !p.wrote &&
          !strcmp(p.to, "nightly-20261127-11d097c (master+11d097c, 2026-11-27)"),
          "up to the hand-off: stage %d, %d%%, to %s, text %s", p.stage, p.percent, p.to, p.text);
    fake_file(FW_DIR "/flash.log", k_log_flash);
    fw_su_log(FW_DIR "/flash.log", &p);
    CHECK(p.stage == FW_SU_REBOOT && p.percent == 100 && p.wrote && !p.failed, "the flash phase: %d %d%%", p.stage,
          p.percent);
    fw_su_t q;
    memset(&q, 0, sizeof q);
    fw_su_line(&q, "\033[1;33m\nKernel\033[0m\n");
    fw_su_line(&q, "\rErasing blocks: 1/30 (3%)\rErasing blocks: 30/30 (100%)\rWriting data: 512k/1920k (26%)");
    CHECK(q.stage == FW_SU_KERNEL && q.write_pct == 26 && q.percent == 58 + (100 + 26) / 3 * 17 / 100 && q.wrote,
          "flashcp's \\r lines: %d%% (%d)", q.write_pct, q.percent);
    fw_su_line(&q, "\033[1;31mWriting firmware.bin failed: the flash does not read back as the image. Aborting.\033[0m");
    CHECK(q.failed && !strcmp(q.error, "Writing firmware.bin failed: the flash does not read back as the image."),
          "a refusal: %s", q.error);
    memset(&q, 0, sizeof q);
    fw_su_line(&q, "\033[1;31m\nAnother sysupgrade process is already running!\033[0m");
    CHECK(q.failed && strstr(q.error, "Another sysupgrade"), "already running");
    CHECK(!strcmp(fw_su_stage_name(FW_SU_FIRMWARE), "writing the firmware"), "stage names");

    /* ---- the rest ---- */
    CHECK(fw_mem_available() == 51200LL * 1024, "MemAvailable");
    CHECK(fw_fs_free(FW_DIR) > 0, "room in a directory");
    char pid[32];
    snprintf(pid, sizeof pid, "%d\n", (int)getpid());
    fake_file(FW_LOCK, pid);
    CHECK(fw_lock_pid() == (int)getpid(), "a live lock");
    fake_file(FW_LOCK, "999999999\n");
    CHECK(fw_lock_pid() == 0, "a stale lock");
    fake_file(FW_HISTORY, "2026-11-20T10:00:00Z nightly-20261119-a nightly-20261120-b cli\n"
                          "2026-11-27T21:50:00Z nightly-20261120-b local-20261127-build web\n");
    fw_hist_t h[FW_HIST];
    n = fw_history(h, FW_HIST);
    CHECK(n == 2 && !strcmp(h[0].to, "local-20261127-build") && !strcmp(h[0].door, "web") &&
          !strcmp(h[1].from, "nightly-20261119-a"), "history, newest first");
    fake_done();
    sys_set_ops(NULL);
}
