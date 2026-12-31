/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_sys_fwup.c — the firmware backend (sys_fwup.h) and the upgrade job
 * (mgmt_fw.c) on a fake root with real release archives: gzip, tar,
 * md5sum, xzcat and mksquashfs are the host's (without mksquashfs the
 * rootfs is not read), sysupgrade is tests/fake_sysupgrade.sh. */
#define _DEFAULT_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include "config.h"
#include "mgmt.h"
#include "sys.h"
#include "sys_fake.h"
#include "sys_fwup.h"

void test_sys_fwup(void);

static sys_ops_t g_real;
static char      g_peek_release[512];       /* what the mounted rootfs's os-release says */

/* The host's tools, but U-Boot's env. */
static int t_run(const char *const *argv, const char *input, int timeout_s, char *out, size_t cap)
{
    if (!strcmp(argv[0], "fw_printenv")) {
        snprintf(out, cap, "ssr621q\n");
        return 0;
    }
    return g_real.run(argv, input, timeout_s, out, cap);
}

/* The host's programs (the real `have` looks under the fake root). */
static int t_have(const char *name)
{
    static const char *const dirs[] = { "/usr/sbin", "/usr/bin", "/sbin", "/bin" };
    char p[300];
    for (int i = 0; i < 4; ++i) {
        snprintf(p, sizeof p, "%s/%s", dirs[i], name);
        if (access(p, X_OK) == 0) return 1;
    }
    return 0;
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

static int g_have_mksquashfs;

/* A squashfs (xz) at `img` holding /etc/os-release as buildroot lays it
 * out (a link to /usr/lib/os-release) with `release` in it, and more files
 * beside, so the lookups walk real directories. 0, or -1 without
 * mksquashfs. */
static int make_squashfs(const char *img, const char *release)
{
    if (!g_have_mksquashfs) return -1;
    char d[512];
    snprintf(d, sizeof d, "%s/build-sq", fake_root);
    sh("rm -rf '%s' && mkdir -p '%s/etc/init.d' '%s/usr/lib' '%s/usr/bin'", d, d, d, d);
    for (int i = 0; i < 40; ++i) sh("echo file %d > '%s/etc/f%02d.conf'", i, d, i);
    sh("head -c 300000 /dev/urandom > '%s/usr/bin/big'", d);
    FILE *f;
    char p[600];
    snprintf(p, sizeof p, "%s/usr/lib/os-release", d);
    if ((f = fopen(p, "w"))) {
        fputs(release, f);
        fclose(f);
    }
    sh("ln -s ../usr/lib/os-release '%s/etc/os-release'", d);
    sh("rm -f '%s' && mksquashfs '%s' '%s' -comp xz -all-root -noappend -b 128K -quiet >/dev/null", img, d, img);
    return 0;
}

/* A release archive at `rel` (under the root): firmware.bin.<soc> (a
 * uImage named for `ksoc`, then a squashfs at the next 64 KiB: a real
 * one with g_peek_release in it where mksquashfs is there, else only its
 * magic), its .md5sum (`bad_md5`: of something else; `no_md5`: none). */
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
    char sq[600];
    snprintf(sq, sizeof sq, "%s/sq.img", d);
    if (g_peek_release[0] && make_squashfs(sq, g_peek_release) == 0) {
        FILE *q = fopen(sq, "rb");
        int c;
        while (q && (c = fgetc(q)) != EOF) fputc(c, f);
        if (q) fclose(q);
    } else {
        fwrite("hsqs", 1, 4, f);
        for (int i = 0; i < 50000; ++i) fputc(i & 0xff, f);
    }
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

static mgmt_fw_state_t wait_fw(mgmt_fw_state_t want, int secs, mgmt_fw_status_t *st)
{
    for (int i = 0; i < secs * 20; ++i) {
        mgmt_fw_status(st);
        if (st->state == want || (st->state >= FWU_FAILED && want < FWU_FAILED)) return st->state;
        usleep(50 * 1000);
    }
    mgmt_fw_status(st);
    return st->state;
}

/* The states the change queue gives from `*cursor` on, as names joined by
 * spaces, the last change's message in `msg`. */
static const char *fw_changes(unsigned long long *cursor, char *msg, size_t cap)
{
    static char out[512];
    mgmt_fw_status_t c;
    size_t o = 0;
    out[0] = 0;
    if (msg) msg[0] = 0;
    while (mgmt_fw_change_next(cursor, &c, NULL)) {
        o += (size_t)snprintf(out + o, sizeof out - o, "%s%s", o ? " " : "", mgmt_fw_state_name(c.state));
        if (o >= sizeof out) o = sizeof out - 1;
        if (msg) snprintf(msg, cap, "%s", c.msg);
    }
    return out;
}

/* The upgrade job (mgmt_fw.c) with the fake sysupgrade: from a disk,
 * online, uploaded; refused, cancelled, failed in sysupgrade, and what
 * the next vigild finds. */
static void test_job(const char *ap)
{
    char p[600], args[600], err[256];
    sys_path(p, sizeof p, "/usr/sbin");
    sh("mkdir -p '%s' && cp '%s' '%s/sysupgrade'", p, FAKE_SYSUPGRADE, p);
    sys_path(args, sizeof args, "/tmp/su-args");
    setenv("FAKE_SU_ROOT", fake_root, 1);
    setenv("FAKE_SU_ARGS", args, 1);
    setenv("FAKE_SU_DELAY", "0.05", 1);
    unsetenv("FAKE_SU_FAIL");
    fake_file("/etc/os-release", "OPENIPC_VERSION=2.6\nBUILD_ID=local-20261127-build\n"
                                 "GITHUB_VERSION=\"local+build, 2026-11-27\"\nBUILD_PLATFORM=ssr621q_lite\n");
    fake_file("/proc/meminfo", "MemTotal: 84000 kB\nMemAvailable: 51200 kB\n");
    snprintf(g_peek_release, sizeof g_peek_release, "%s", "BUILD_ID=nightly-20261128-aaaaaaa\n"
                                                         "GITHUB_VERSION=\"master+aaaaaaa, 2026-11-28\"\n");
    CHECK(mgmt_start() == 0, "mgmt start");
    mgmt_fw_status_t st;

    /* From a disk, asked first: it stops at ready with from -> to. */
    CHECK(mgmt_fw_start(FWU_SRC_FILE, "/mnt/sda1/../etc/x.tgz", 0, 0, err, sizeof err) == MGMT_EINVAL,
          "a path outside /mnt: refused");
    CHECK(mgmt_fw_start(FWU_SRC_FILE, "/mnt/sda1/nothing.tgz", 0, 0, err, sizeof err) == MGMT_EINVAL,
          "no such file: refused (%s)", err);
    unsigned long long cur = mgmt_fw_changes();
    CHECK(mgmt_fw_start(FWU_SRC_FILE, ap, 0, 0, err, sizeof err) == MGMT_OK, "start: %s", err);
    CHECK(wait_fw(FWU_READY, 20, &st) == FWU_READY, "ready: %s %s", mgmt_fw_state_name(st.state), st.msg);
    CHECK(!strcmp(st.from.id, "local-20261127-build") && !strcmp(st.to_id, "nightly-20261128-aaaaaaa") &&
          strstr(st.to, "master+aaaaaaa") && !strcmp(st.kernel, "Linux-4.9.84-ssr621q") && st.percent == 50,
          "from -> to: %s -> %s (%s), %d%%", st.from.id, st.to, st.kernel, st.percent);
    CHECK(mgmt_fw_start(FWU_SRC_FILE, ap, 0, 0, err, sizeof err) == MGMT_EBUSY, "a second one: busy (%s)", err);
    char pid[32];
    snprintf(pid, sizeof pid, "%d\n", (int)getpid());
    fake_file(FW_LOCK, pid);
    CHECK(mgmt_fw_confirm(err, sizeof err) == MGMT_EBUSY && strstr(err, "sysupgrade is already running"),
          "another sysupgrade holds the lock: not confirmed (%s)", err);
    unlink(sys_path(p, sizeof p, FW_LOCK));
    CHECK(mgmt_fw_confirm(err, sizeof err) == MGMT_OK, "confirmed: %s", err);
    CHECK(wait_fw(FWU_FLASHING, 10, &st) == FWU_FLASHING && mgmt_fw_quiet() && mgmt_fw_keep_screen(),
          "flashing, the servers quiet, the screen to be kept");
    for (int i = 0; i < 100 && !strstr(st.msg, "finished"); ++i) {
        usleep(50 * 1000);
        mgmt_fw_status(&st);
    }
    const char *seq = fw_changes(&cur, NULL, 0);
    CHECK(!strcmp(seq, "verifying ready stopping flashing"), "every state, in order: %s", seq);
    char *a = fake_read("/tmp/su-args");
    char want[600];
    snprintf(want, sizeof want, "--archive=%s%s\n", fake_root, ap);
    CHECK(a && !strcmp(a, want), "sysupgrade --archive=<the file on the disk>: %s", a ? a : "");
    free(a);
    CHECK(st.state == FWU_FLASHING && st.su_stage == FW_SU_REBOOT && st.percent == 100 && st.written &&
          strstr(st.msg, "finished"), "sysupgrade went through: %d %d%% %s", st.su_stage, st.percent, st.msg);
    char *m = fake_read("/etc/vigil.upgrade");
    CHECK(m && strstr(m, "to_id=nightly-20261128-aaaaaaa") && strstr(m, "from=local-20261127-build") &&
          fake_exists(FW_DIR "/state"), "the marker on the overlay, the state in RAM");
    free(m);
    char log[4096];
    mgmt_fw_log(log, sizeof log);
    CHECK(strstr(log, "Unconditional reboot") && !strchr(log, '\033'), "the log, plain");

    /* The reboot: /tmp is gone, the new build runs. */
    mgmt_stop();
    sh("rm -rf '%s%s'", fake_root, FW_DIR);
    fake_mkdir(FW_DIR);
    fake_file("/etc/os-release", "OPENIPC_VERSION=2.6\nBUILD_ID=nightly-20261128-aaaaaaa\nBUILD_PLATFORM=ssr621q_lite\n");
    CHECK(mgmt_start() == 0, "mgmt start");
    mgmt_fw_status(&st);
    CHECK(st.state == FWU_DONE && strstr(st.msg, "upgraded from local-20261127-build to nightly-20261128-aaaaaaa") &&
          !fake_exists("/etc/vigil.upgrade") && !mgmt_fw_keep_screen(), "after the reboot: done (%s)", st.msg);
    mgmt_fw_dismiss();
    mgmt_fw_status(&st);
    CHECK(st.state == FWU_IDLE, "dismissed");

    /* sysupgrade refuses (a bad checksum after the unpack): failed, in
     * its words; recording and the servers back. */
    fake_file("/etc/os-release", "OPENIPC_VERSION=2.6\nBUILD_ID=local-20261127-build\nBUILD_PLATFORM=ssr621q_lite\n");
    mgmt_stop();
    setenv("FAKE_SU_FAIL", "md5", 1);           /* before its threads run programs with the environment */
    CHECK(mgmt_start() == 0, "mgmt start");
    CHECK(mgmt_fw_start(FWU_SRC_FILE, ap, 1, 1, err, sizeof err) == MGMT_OK, "start, confirmed, -n: %s", err);
    CHECK(wait_fw(FWU_FAILED, 20, &st) == FWU_FAILED && strstr(st.msg, "Wrong checksum!") &&
          strstr(st.msg, "Nothing was written") && !mgmt_fw_quiet() && !mgmt_fw_keep_screen() &&
          !fake_exists("/etc/vigil.upgrade") && !fake_exists(FW_DIR "/state"), "refused: %s", st.msg);
    a = fake_read("/tmp/su-args");
    CHECK(a && strstr(a, " -n"), "-n passed: %s", a ? a : "");
    free(a);

    /* ... and what a vigild started after the refusal finds (the state
     * and the log in /tmp, no lock): the same answer. */
    mgmt_stop();
    fake_file(FW_DIR "/state", "source=3\nwhat=/mnt/sda1/x.tgz\nwipe=0\nfrom=local-20261127-build\n"
                               "to=nightly-20261128-aaaaaaa\nto_id=nightly-20261128-aaaaaaa\nstarted=1\n");
    fake_file(FW_DIR "/sysupgrade.log", "\033[1;37m\nStop services, sync files, free up memory\033[0m\n"
                                        "\033[1;31mCannot unmount /mnt/mmcblk0p1: it is in use (by vigild[311]). "
                                        "Aborting.\033[0m\n");
    fake_file("/etc/vigil.upgrade", "from=local-20261127-build\nto_id=nightly-20261128-aaaaaaa\n");
    CHECK(mgmt_start() == 0, "mgmt start");
    mgmt_fw_status(&st);
    CHECK(st.state == FWU_FAILED && strstr(st.msg, "Cannot unmount /mnt/mmcblk0p1") && !strcmp(st.what, "/mnt/sda1/x.tgz") &&
          !fake_exists(FW_DIR "/state") && !fake_exists("/etc/vigil.upgrade"), "found after a restart: %s", st.msg);
    mgmt_fw_dismiss();

    /* A refusal while vigild still runs (another sysupgrade), cancel at
     * ready, a scan or a format under way. */
    setenv("FAKE_SU_FAIL", "lock", 1);
    cur = mgmt_fw_changes();
    CHECK(mgmt_fw_start(FWU_SRC_FILE, ap, 0, 1, err, sizeof err) == MGMT_OK, "start: %s", err);
    CHECK(wait_fw(FWU_FAILED, 20, &st) == FWU_FAILED && strstr(st.msg, "Another sysupgrade"), "its lock: %s",
          st.msg);
    /* A failure dismissed at once is still in the queue, with its message,
     * before the idle that followed it. */
    mgmt_fw_dismiss();
    char last[256];
    seq = fw_changes(&cur, NULL, 0);
    CHECK(strstr(seq, "failed idle") && !strcmp(seq + strlen(seq) - strlen("failed idle"), "failed idle"),
          "failed, then idle, both queued: %s", seq);
    /* A reader that fell behind gets the last FW_CHANGES and how many it lost. */
    unsigned long long head = mgmt_fw_changes(), old = 0;
    unsigned missed = 0;
    mgmt_fw_status_t c;
    int n = 0;
    while (mgmt_fw_change_next(&old, &c, n ? NULL : &missed)) ++n;
    CHECK(old == head && n == (head < FW_CHANGES ? (int)head : FW_CHANGES) &&
          missed == (head > FW_CHANGES ? head - FW_CHANGES : 0), "behind: %d kept, %u lost of %llu", n, missed, head);
    CHECK(!mgmt_fw_change_next(&old, &c, NULL) && !fw_changes(&cur, last, sizeof last)[0], "nothing new");
    unsetenv("FAKE_SU_FAIL");
    CHECK(mgmt_fw_start(FWU_SRC_FILE, ap, 0, 0, err, sizeof err) == MGMT_OK, "start: %s", err);
    CHECK(wait_fw(FWU_READY, 20, &st) == FWU_READY, "ready");
    /* A question asked about one upgrade acts on that one only (its started). */
    long long other = (long long)st.started + 1;
    CHECK(mgmt_fw_confirm_at(other, err, sizeof err) == MGMT_EINVAL && strstr(err, "not the one"),
          "confirming another upgrade's start: refused (%s)", err);
    CHECK(mgmt_fw_cancel_at(other) == MGMT_EINVAL, "cancelling another's: refused");
    mgmt_fw_status(&st);
    CHECK(st.state == FWU_READY, "... and this one still waits (%d)", st.state);
    CHECK(mgmt_fw_cancel_at((long long)st.started) == MGMT_OK && wait_fw(FWU_CANCELLED, 5, &st) == FWU_CANCELLED,
          "cancelled at ready, by its own start");
    CHECK(mgmt_fw_cancel() == MGMT_EINVAL, "nothing to cancel");

    /* A sysupgrade that knows --vigil gets it. */
    char real_su[600];
    sys_path(real_su, sizeof real_su, "/usr/sbin/sysupgrade");
    sh("mv '%s' '%s.fake'", real_su, real_su);
    fake_file("/usr/sbin/sysupgrade", "#!/bin/sh\n# --vigil) keep it until the flash\n"
                                      "echo \"$*\" > \"$FAKE_SU_ARGS\"\n"
                                      "echo 'Another sysupgrade process is already running!'\nexit 1\n");
    sh("chmod +x '%s'", real_su);
    CHECK(mgmt_fw_start(FWU_SRC_FILE, ap, 0, 1, err, sizeof err) == MGMT_OK, "start: %s", err);
    CHECK(wait_fw(FWU_FAILED, 20, &st) == FWU_FAILED, "ended: %s", st.msg);
    a = fake_read("/tmp/su-args");
    CHECK(a && strstr(a, " --vigil"), "--vigil passed to a sysupgrade that takes it: %s", a ? a : "");
    free(a);
    sh("mv '%s.fake' '%s'", real_su, real_su);
    mgmt_fw_dismiss();

    /* An upload: room checked first, the file then verified. */
    unsigned long long big = FW_MAX_BYTES + 1;
    char up[512];
    CHECK(mgmt_fw_upload_begin(big, "x.tgz", 0, 0, up, sizeof up, err, sizeof err) == MGMT_EINVAL, "too large: %s",
          err);
    fake_file("/proc/meminfo", "MemTotal: 84000 kB\nMemAvailable: 12000 kB\n");
    CHECK(mgmt_fw_upload_begin(7578371, "x.tgz", 0, 0, up, sizeof up, err, sizeof err) == MGMT_EFAIL &&
          strstr(err, "not enough memory"), "short of RAM: %s", err);
    fake_file("/proc/meminfo", "MemTotal: 84000 kB\nMemAvailable: 51200 kB\n");
    char src[512];
    sys_path(src, sizeof src, ap);
    struct stat sst;
    stat(src, &sst);
    CHECK(mgmt_fw_upload_begin((unsigned long long)sst.st_size, "fw.tgz", 0, 0, up, sizeof up, err, sizeof err) ==
          MGMT_OK && strstr(up, FW_DIR "/upload.tgz"), "upload: %s", err);
    mgmt_fw_status(&st);
    CHECK(st.state == FWU_RECEIVING && st.source == FWU_SRC_UPLOAD && !strcmp(st.what, "fw.tgz"), "receiving");
    sh("cp '%s' '%s'", src, up);
    CHECK(mgmt_fw_upload_progress((unsigned long long)sst.st_size) == 0, "progress");
    mgmt_fw_upload_end(1, NULL);
    CHECK(wait_fw(FWU_READY, 20, &st) == FWU_READY && !strcmp(st.to_id, "nightly-20261128-aaaaaaa"),
          "the upload verified: %s %s", mgmt_fw_state_name(st.state), st.msg);
    mgmt_fw_cancel();
    CHECK(wait_fw(FWU_CANCELLED, 5, &st) == FWU_CANCELLED && !fake_exists(FW_DIR "/upload.tgz"),
          "cancelled: the upload gone from RAM");
    CHECK(mgmt_fw_upload_begin(100, "fw.tgz", 0, 1, up, sizeof up, err, sizeof err) == MGMT_OK, "upload: %s", err);
    mgmt_fw_upload_end(0, "the client went away");
    mgmt_fw_status(&st);
    CHECK(st.state == FWU_FAILED && strstr(st.msg, "the client went away"), "a cut upload: %s", st.msg);

    /* Online: the manifest and the archive behind file:// URLs. */
    if (sys_have("curl")) {
        char srv[512], man[2048];
        sys_path(srv, sizeof srv, ap);
        /* and two the download refuses: a server sending more than the
         * manifest says, an address without TLS */
        snprintf(man, sizeof man, "nightly-20261128-aaaaaaa ssr621q_lite nor_split %lld file://%s\n"
                                  "nightly-20261127-11d097c ssr621q_lite nor_split 99 file:///nowhere/x.tgz\n"
                                  "nightly-20261126-2c494ee ssr621q_lite nor_split %lld file://%s\n"
                                  "nightly-20261125-3d3d3d3 ssr621q_lite nor_split %lld http://127.0.0.1:9/x.tgz\n"
                                  "@channel nightly nightly-20261128-aaaaaaa\n@channel latest nightly-20261127-11d097c\n",
                 (long long)sst.st_size, srv, (long long)sst.st_size / 2, srv, (long long)sst.st_size);
        fake_file("/srv/manifest.flat", man);
        char murl[600];
        snprintf(murl, sizeof murl, "file://%s/srv/manifest.flat", fake_root);
        setenv("MANIFEST_URL", murl, 1);
        CHECK(mgmt_fw_check(err, sizeof err) == MGMT_OK, "check: %s", err);
        mgmt_fw_online_t on;
        for (int i = 0; i < 200; ++i) {
            mgmt_fw_online(&on);
            if (!on.running) break;
            usleep(50 * 1000);
        }
        CHECK(on.ok && on.checked && on.index.n == 4 && !strcmp(on.index.nightly, "nightly-20261128-aaaaaaa") &&
              !on.index.listed, "online: %d builds, nightly %s (%s)", on.index.n, on.index.nightly, on.error);
        CHECK(mgmt_fw_start(FWU_SRC_ONLINE, "nightly", 0, 0, err, sizeof err) == MGMT_OK, "online: %s", err);
        CHECK(wait_fw(FWU_READY, 20, &st) == FWU_READY && st.bytes == (unsigned long long)sst.st_size &&
              !strcmp(st.to_id, "nightly-20261128-aaaaaaa"), "downloaded and verified: %s %llu %s",
              mgmt_fw_state_name(st.state), st.bytes, st.msg);
        mgmt_fw_cancel();
        CHECK(wait_fw(FWU_CANCELLED, 5, &st) == FWU_CANCELLED && !fake_exists(FW_DIR "/download.tgz"),
              "cancelled: the download gone");
        CHECK(mgmt_fw_start(FWU_SRC_ONLINE, "latest", 0, 0, err, sizeof err) == MGMT_OK, "online: %s", err);
        CHECK(wait_fw(FWU_FAILED, 20, &st) == FWU_FAILED && strstr(st.msg, "download"), "a dead URL: %s", st.msg);
        CHECK(mgmt_fw_start(FWU_SRC_ONLINE, "nightly-20261126-2c494ee", 0, 0, err, sizeof err) == MGMT_OK, "online");
        CHECK(wait_fw(FWU_FAILED, 20, &st) == FWU_FAILED && strstr(st.msg, "sends more than") &&
              st.bytes <= (unsigned long long)sst.st_size / 2 && !fake_exists(FW_DIR "/download.tgz"),
              "more than the manifest says: stopped at it (%llu bytes): %s", st.bytes, st.msg);
        CHECK(mgmt_fw_start(FWU_SRC_ONLINE, "nightly-20261125-3d3d3d3", 0, 0, err, sizeof err) == MGMT_OK, "online");
        CHECK(wait_fw(FWU_FAILED, 20, &st) == FWU_FAILED && strstr(st.msg, "https:// only") && st.bytes == 0,
              "an http:// archive: refused: %s", st.msg);
        CHECK(mgmt_fw_start(FWU_SRC_ONLINE, "nightly-20250101-x", 0, 0, err, sizeof err) == MGMT_OK, "online");
        CHECK(wait_fw(FWU_FAILED, 20, &st) == FWU_FAILED && strstr(st.msg, "not one of ssr621q_lite's builds"),
              "not listed: %s", st.msg);
        CHECK(mgmt_fw_start(FWU_SRC_ONLINE, "x;rm -rf /", 0, 0, err, sizeof err) == MGMT_EINVAL, "not a build id");
        fake_file("/srv/manifest.flat", "nightly-20261128-aaaaaaa ssc335_lite nor_split 1 file:///x\n");
        mgmt_fw_check(err, sizeof err);
        for (int i = 0; i < 200; ++i) {
            mgmt_fw_online(&on);
            if (!on.running) break;
            usleep(50 * 1000);
        }
        CHECK(on.ok && on.index.n == 0 && !strcmp(on.index.key, "ssr621q_lite"), "this board not listed: none");
        snprintf(murl, sizeof murl, "file://%s/srv/none.flat", fake_root);
        setenv("MANIFEST_URL", murl, 1);
        mgmt_fw_check(err, sizeof err);
        usleep(100 * 1000);
        for (int i = 0; i < 200; ++i) {
            mgmt_fw_online(&on);
            if (!on.running) break;
            usleep(50 * 1000);
        }
        CHECK(!on.ok && on.error[0], "no manifest: %s", on.error);
        unsetenv("MANIFEST_URL");
    }
    mgmt_stop();
    unsetenv("FAKE_SU_ROOT");
    unsetenv("FAKE_SU_ARGS");
    unsetenv("FAKE_SU_DELAY");
}

void test_sys_fwup(void)
{
    sys_set_ops(NULL);
    g_real = *sys_ops();
    fake_init();
    static const sys_ops_t ops = { .run = t_run, .have = t_have };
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
    CHECK(fw_url_ok("https://github.com/OpenIPC/firmware/releases/download/x/a.tgz", 0) &&
          !fw_url_ok("http://github.com/x.tgz", 0) && !fw_url_ok("HTTP://x", 1) && !fw_url_ok("ftp://x", 1) &&
          !fw_url_ok("file:///x.tgz", 0) && fw_url_ok("file:///x.tgz", 1) && !fw_url_ok("", 1),
          "https:// only; file:// from a local index");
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
    CHECK(fw_manifest_read(FW_DIR "/manifest", &none, &x, err, sizeof err) == 0 && x.n == 0 && !x.to_ultimate,
          "not listed: none");
    /* A lite build of a SoC built ultimate only now: its ultimate builds,
     * as sysupgrade moves it; not for one build that has no lite. */
    static const char k_retired[] =
        "nightly-20261220-bd87cd7 hi3536dv100_ultimate nor_split 10214130 https://x/n20/openipc.hi3536dv100-nor-ultimate-split.tgz\n"
        "nightly-20261219-aec6e60 hi3536dv100_ultimate nor_split 10087122 https://x/n19/openipc.hi3536dv100-nor-ultimate-split.tgz\n"
        "nightly-20261219-aec6e60 ssr621q_lite nor_split 5804947 https://x/n19/openipc.ssr621q-nor-lite-split.tgz\n"
        "nightly-20261220-bd87cd7 ssr621q_ultimate nor_split 10211831 https://x/n20/openipc.ssr621q-nor-ultimate-split.tgz\n"
        "@channel nightly nightly-20261220-bd87cd7\n@channel latest nightly-20261219-aec6e60\n";
    fake_file(FW_DIR "/manifest", k_retired);
    CHECK(fw_manifest_read(FW_DIR "/manifest", &none, &x, err, sizeof err) == 0 && x.to_ultimate &&
              !strcmp(x.key, "hi3536dv100_ultimate") && x.n == 2 && strstr(x.b[0].url, "ultimate"),
          "hi3536dv100_lite, retired: its ultimate (%s, %d)", x.key, x.n);
    CHECK(fw_manifest_read(FW_DIR "/manifest", &b, &x, err, sizeof err) == 0 && !x.to_ultimate &&
              !strcmp(x.key, "ssr621q_lite") && x.n == 1, "one build without its lite: a failed one, lite (%s)", x.key);
    /* Old lite builds still listed under newer ones without: retired. */
    static const char k_kept[] =
        "nightly-20261215-ccccccc ssr621q_ultimate nor 10 https://x/n15/openipc.ssr621q-nor-ultimate.tgz\n"
        "nightly-20261215-ccccccc ssr621q_ultimate nor_split 10 https://x/n15/openipc.ssr621q-nor-ultimate-split.tgz\n"
        "nightly-20261214-bbbbbbb ssr621q_ultimate nor_split 10 https://x/n14/openipc.ssr621q-nor-ultimate-split.tgz\n"
        "%s"
        "nightly-20261212-db697d4 ssr621q_ultimate nor_split 10 https://x/n12/openipc.ssr621q-nor-ultimate-split.tgz\n"
        "nightly-20261212-db697d4 ssr621q_lite nor_split 9 https://x/n12/openipc.ssr621q-nor-lite-split.tgz\n"
        "nightly-20261211-0c0b7d1 ssr621q_lite nor_split 9 https://x/n11/openipc.ssr621q-nor-lite-split.tgz\n"
        "@channel nightly nightly-20261215-ccccccc\n@channel latest nightly-20261215-ccccccc\n";
    char kept[2048];
    snprintf(kept, sizeof kept, k_kept,
             "nightly-20261213-a124104 ssr621q_ultimate nor_split 10 https://x/n13/openipc.ssr621q-nor-ultimate-split.tgz\n");
    fake_file(FW_DIR "/manifest", kept);
    CHECK(fw_manifest_read(FW_DIR "/manifest", &b, &x, err, sizeof err) == 0 && x.to_ultimate &&
              !strcmp(x.key, "ssr621q_ultimate") && x.n == 4 && !strcmp(x.b[0].id, "nightly-20261215-ccccccc") &&
              fw_index_pick(&x, "nightly"), "three newer builds without a lite: the ultimate (%s, %d)", x.key, x.n);
    snprintf(kept, sizeof kept, k_kept, "");
    fake_file(FW_DIR "/manifest", kept);
    CHECK(fw_manifest_read(FW_DIR "/manifest", &b, &x, err, sizeof err) == 0 && !x.to_ultimate &&
              !strcmp(x.key, "ssr621q_lite") && x.n == 2,
          "two (the nor and split packages one build, a lite beside its ultimate none): lite (%s, %d)", x.key, x.n);
    fake_file(FW_DIR "/manifest", "<html>rate limited</html>\n");
    CHECK(fw_manifest_read(FW_DIR "/manifest", &b, &x, err, sizeof err) < 0 && strstr(err, "no builds"),
          "not a manifest: %s", err);

    /* ---- archives ---- */
    g_have_mksquashfs = system("command -v mksquashfs >/dev/null 2>&1 && command -v xzcat >/dev/null 2>&1") == 0;
    if (!g_have_mksquashfs) printf("no mksquashfs or xzcat here: the rootfs is not read in these tests\n");
    char why[128], txt[512];
    if (g_have_mksquashfs) {
        /* os-release out of a real squashfs: the link followed, a fragment. */
        char img[512];
        sys_path(img, sizeof img, FW_DIR "/t.squashfs");
        make_squashfs(img, k_release);
        CHECK(fw_squashfs_read(FW_DIR "/t.squashfs", "/etc/os-release", txt, sizeof txt, why, sizeof why) ==
                  (long)strlen(k_release) && !strcmp(txt, k_release), "os-release out of a squashfs: %s", why);
        CHECK(fw_squashfs_read(FW_DIR "/t.squashfs", "/etc/f07.conf", txt, sizeof txt, why, sizeof why) > 0 &&
              !strcmp(txt, "file 7\n"), "another file: %s", txt);
        CHECK(fw_squashfs_read(FW_DIR "/t.squashfs", "/usr/bin/big", txt, 100, why, sizeof why) == 99,
              "a file of whole blocks: its start");
        CHECK(fw_squashfs_read(FW_DIR "/t.squashfs", "/etc/none", txt, sizeof txt, why, sizeof why) < 0 &&
              strstr(why, "no /etc/none"), "a missing file: %s", why);
        sh("mksquashfs '%s/build-sq' '%s' -comp gzip -all-root -noappend -quiet >/dev/null", fake_root, img);
        CHECK(fw_squashfs_read(FW_DIR "/t.squashfs", "/etc/os-release", txt, sizeof txt, why, sizeof why) < 0 &&
              strstr(why, "not xz"), "gzip: not read (%s)", why);
        unlink(img);
    }
    fake_file(FW_DIR "/t.squashfs", "not a squashfs at all");
    CHECK(fw_squashfs_read(FW_DIR "/t.squashfs", "/etc/os-release", txt, sizeof txt, why, sizeof why) < 0 &&
          strstr(why, "not a squashfs"), "garbage: %s", why);

    fw_archive_t a;
    const char *ap = "/mnt/sda1/openipc.ssr621q-nor-lite-split.tgz";
    snprintf(g_peek_release, sizeof g_peek_release, "%s", "BUILD_ID=nightly-20261128-aaaaaaa\n"
                                                         "GITHUB_VERSION=\"master+aaaaaaa, 2026-11-28\"\n"
                                                         "BUILD_PLATFORM=ssr621q_lite\n");
    make_archive(ap, "ssr621q", "ssr621q", 0, 0);
    CHECK(fw_archive_list(ap, "ssr621q", &a, err, sizeof err) == 0, "list: %s", err);
    CHECK(a.combined && a.n == 1 && !strcmp(a.img[0].name, "firmware.bin.ssr621q") && strlen(a.img[0].md5) == 32 &&
          a.img[0].size > 65536 * 2 && !strcmp(a.soc, "ssr621q") && a.mtime > 0 && a.bytes > 0,
          "a split NOR archive: %s %llu %s", a.img[0].name, a.img[0].size, a.img[0].md5);
    fake_file("/proc/meminfo", "MemTotal: 84000 kB\nMemAvailable: 51200 kB\n");
    CHECK(fw_archive_check(ap, &a, err, sizeof err) == 0, "check: %s", err);
    CHECK(!strcmp(a.kernel, "Linux-4.9.84-ssr621q") && a.kernel_time == 0x69290f00 &&
          (!g_have_mksquashfs || (!strcmp(a.to.id, "nightly-20261128-aaaaaaa") && !a.to_note[0])) &&
          !fake_exists(FW_DIR "/peek.squashfs"),
          "kernel, build in the rootfs, the copy gone: %s %s %s", a.kernel, a.to.id, a.to_note);
    /* Short of memory: no look inside, still fine. */
    fake_file("/proc/meminfo", "MemTotal: 84000 kB\nMemAvailable: 9000 kB\n");
    CHECK(fw_archive_check(ap, &a, err, sizeof err) == 0 && strstr(a.to_note, "memory") && !a.to.id[0],
          "short of memory: not looked at (%s)", a.to_note);
    fake_file("/proc/meminfo", "MemTotal: 84000 kB\nMemAvailable: 51200 kB\n");
    g_peek_release[0] = 0;
    make_archive("/tmp/nosq.tgz", "ssr621q", "ssr621q", 0, 0);
    CHECK(fw_archive_list("/tmp/nosq.tgz", "ssr621q", &a, err, sizeof err) == 0 &&
          fw_archive_check("/tmp/nosq.tgz", &a, err, sizeof err) == 0 && a.to_note[0] && !a.to.id[0],
          "a rootfs that cannot be read: said, not refused (%s)", a.to_note);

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
    fw_su_t w;
    memset(&w, 0, sizeof w);
    fw_su_line(&w, "Writing /tmp/firmware.bin.ssr621q at 0x50000");
    fw_su_line(&w, "Written: 50% (3.6 of 7.3 MB)");
    CHECK(w.stage == FW_SU_FIRMWARE && w.write_pct == 50 && w.percent == 76, "the split image's write: %d%%",
          w.percent);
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
    /* Where a download goes and whether RAM suffices: an SSR621Q (80 MB,
     * vigild 46 MB resident, 15 MB available) and a 10 MB archive */
    {
        const long long MB = 1 << 20;
        char e[256];
        int od = -1;
        CHECK(!fw_dl_place(10 * MB, -1, 37 * MB, 15 * MB, 46 * MB, 0, &od, e, sizeof e) && !od && strstr(e, "28 MB"),
              "no disk, an old sysupgrade: the archive and its image in RAM, 28 MB short (%s)", e);
        CHECK(fw_dl_place(10 * MB, -1, 37 * MB, 15 * MB, 46 * MB, 1, &od, e, sizeof e) && !od,
              "sysupgrade --vigil stops vigild when short: its 46 MB count");
        CHECK(fw_dl_place(10 * MB, 400000 * MB, 37 * MB, 15 * MB, 46 * MB, 0, &od, e, sizeof e) == 0 && od &&
                  strstr(e, "18 MB"), "on the disk: only the image in RAM, 18 MB (%s)", e);
        CHECK(fw_dl_place(10 * MB, 400000 * MB, 37 * MB, 20 * MB, -1, 0, &od, e, sizeof e) && od,
              "on the disk with 20 MB free: enough");
        CHECK(fw_dl_place(14 * MB, 20 * MB, 167 * MB, 270 * MB, 60 * MB, 1, &od, e, sizeof e) && !od,
              "a disk without room for it and its spare: /tmp");
        CHECK(!fw_dl_place(14 * MB, -1, 10 * MB, 270 * MB, 60 * MB, 1, &od, e, sizeof e) && strstr(e, "/tmp has room"),
              "/tmp too small: said (%s)", e);
        CHECK(fw_dl_place(14 * MB, -1, -1, -1, -1, 1, &od, e, sizeof e) && !od, "nothing known: not refused");
    }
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
    unlink(sys_path(full, sizeof full, FW_LOCK));
    test_job(ap);
    fake_done();
    sys_set_ops(NULL);
}
