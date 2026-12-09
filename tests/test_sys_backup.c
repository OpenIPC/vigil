/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_sys_backup.c — backup destinations on a fake system
 * (mgmt_backup.h): the disks mounted, the share, never a disk or share
 * that recording uses, vfat split, names from the configuration, a disk
 * not unmounted under a backup, the unmount when one ends. */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "bak_fake.h"
#include "config.h"
#include "mgmt.h"
#include "mgmt_backup.h"
#include "sys.h"
#include "sys_fake.h"

void test_sys_backup(void);

#define T0    1795874400ull                     /* 2026-11-28 14:00:00 UTC */
#define AT(m) ((T0 + (uint64_t)(m) * 60) * 1000000ull)

static bak_fake_t g_f;

/* The logs' and snapshots' room on sdb1: all of it. */
static unsigned long long kept_all_on_sdb1(const char *dir)
{
    return strstr(dir, "/mnt/sdb1") ? 1ull << 62 : 0;
}

/* The recording store: a target on the share. */
static int share_records(const char *dir) { return strstr(dir, "/mnt/nas/office") != NULL; }

static int wait_bak(unsigned id, int secs, bak_job_t *j)
{
    for (int i = 0; i < secs * 50; ++i) {
        if (bak_job(id, j, NULL, 0, 0, NULL) < 0) return -1;
        if (j->state >= BAK_DONE) return j->state;
        usleep(20 * 1000);
    }
    return j->state;
}

static const bak_dest_t *dest(const bak_dest_t *d, int n, const char *id)
{
    for (int i = 0; i < n; ++i)
        if (!strcmp(d[i].id, id)) return &d[i];
    return NULL;
}

void test_sys_backup(void)
{
    fake_init();
    fake_mkdir("/tmp");
    fake_mkdir("/mnt/sda1/rec");
    fake_mkdir("/mnt/sdb1");
    fake_mkdir("/mnt/nas/office");
    fake_file("/sys/block/sda/size", "262144\n");
    fake_file("/sys/block/sda/device/model", "WDC WD10PURZ\n");
    fake_file("/sys/block/sda/sda1/partition", "1\n");
    fake_file("/sys/block/sda/sda1/size", "262000\n");
    fake_file("/sys/block/sdb/size", "131072\n");
    fake_file("/sys/block/sdb/removable", "1\n");
    fake_file("/sys/block/sdb/device/vendor", "SanDisk\n");
    fake_file("/sys/block/sdb/device/model", "Ultra\n");
    fake_file("/sys/block/sdb/sdb1/partition", "1\n");
    fake_file("/sys/block/sdb/sdb1/size", "131000\n");
    fake_file("/sys/block/sdc/size", "131072\n");
    fake_file("/sys/block/sdc/ro", "1\n");
    fake_mkdir("/mnt/sdc");
    fake_file("/proc/mounts", "/dev/root / squashfs ro,relatime 0 0\n"
                              "/dev/sda1 /mnt/sda1 ext4 rw,relatime 0 0\n"
                              "/dev/sdb1 /mnt/sdb1 vfat rw,relatime 0 0\n"
                              "/dev/sdc /mnt/sdc ext4 ro,relatime 0 0\n"
                              "//10.0.0.5/bak /mnt/nas/office cifs rw,relatime 0 0\n");
    fake_file("/proc/cmdline", "console=ttyS0,115200 root=/dev/mtdblock3\n");
    char cfgpath[300], yaml[600], abs[300];
    snprintf(cfgpath, sizeof cfgpath, "%s/etc/vigil.yaml", fake_root);
    snprintf(yaml, sizeof yaml,
             "record:\n  path: /mnt/sda1/rec\n  allow_rootfs: true\n"
             "nas:\n  - name: office\n    type: smb\n    server: 10.0.0.5\n    share: bak\n    guest: true\n"
             "  - name: away\n    type: nfs\n    server: 10.0.0.6\n    share: /export\n"
             "cameras:\n  - url: rtsp://10.0.0.11/main\n    name: Gate\n  - url: rtsp://10.0.0.12/main\n");
    fake_file("/etc/vigil.yaml", yaml);
    CHECK(config_init(cfgpath) == 0, "config loaded");

    /* A source before the worker starts: kept. */
    memset(&g_f, 0, sizeof g_f);
    g_f.cam[1][0].n = 1;
    g_f.cam[1][0].s[0] = (bak_span_t){ AT(0), AT(10), 0 };
    g_f.cam[1][0].rate = 20000;
    g_f.cam[2][0] = g_f.cam[1][0];
    bak_src_t src = bak_fake_src(&g_f);
    bak_set_source(&src);
    CHECK(mgmt_start() == 0, "start");
    CHECK(bak_have_source(), "the source set before is kept");

    bak_dest_t d[MGMT_DESTS_MAX];
    int n = mgmt_backup_dests(d, MGMT_DESTS_MAX);
    const bak_dest_t *usb = dest(d, n, "sdb1"), *rec = dest(d, n, "sda1"), *nas = dest(d, n, "nas:office"),
                     *ro = dest(d, n, "sdc");
    CHECK(n == 3, "three destinations: %d", n);
    CHECK(usb && usb->usable && !strcmp(usb->fs, "vfat") && strstr(usb->label, "Ultra") &&
          strstr(usb->dir, "/mnt/sdb1/vigil-backup"), "the stick: %s %s", usb ? usb->label : "", usb ? usb->dir : "");
    CHECK(!rec, "not the disk record.path is on");
    CHECK(nas && nas->usable && !strcmp(nas->fs, "smb") && strstr(nas->label, "office") &&
              strstr(nas->label, "10.0.0.5") && strstr(nas->dir, "/mnt/nas/office/vigil-backup"),
          "the mounted share, by its name: %s", nas ? nas->label : "");
    CHECK(!dest(d, n, "nas:away"), "not the share that is not mounted");
    CHECK(ro && !ro->usable && strstr(ro->why, "read-only"), "read-only: %s", ro ? ro->why : "");
    CHECK(n == 3 && d[0].usable && d[1].usable && !d[2].usable, "usable first, the unusable last");

    char err[256];
    bak_req_t *r = calloc(1, sizeof *r);
    r->n = 2;
    r->items[0] = (bak_item_t){ 1, 0, AT(0), AT(10) };
    r->items[1] = (bak_item_t){ 2, 0, AT(0), AT(10) };
    r->rate = 1u << 30;
    CHECK(mgmt_backup_start(r, "sda1", err, sizeof err) == MGMT_EINVAL && strstr(err, "holds recordings"),
          "not onto the recording disk, even named: %s", err);
    CHECK(mgmt_backup_start(r, "sdc", err, sizeof err) == MGMT_EINVAL && strstr(err, "read-only"), "ro: %s", err);
    CHECK(mgmt_backup_start(r, "sdx1", err, sizeof err) == MGMT_EINVAL && strstr(err, "not mounted"), "none: %s",
          err);
    int id = mgmt_backup_start(r, "sdb1", err, sizeof err);
    CHECK(id > 0 && r->split_bytes == BAK_FAT_SPLIT && !strcmp(r->names[0], "Gate") && !r->names[1][0],
          "to the stick, split for vfat, names: %s", err);
    bak_job_t j;
    CHECK(wait_bak((unsigned)id, 10, &j) == BAK_DONE && j.files_done == 2, "written: %s", j.msg);
    char path[600], name[96];
    bak_file_name(1, "Gate", 0, AT(0), AT(10), name, sizeof name);
    snprintf(path, sizeof path, "%s/mnt/sdb1/vigil-backup/%s", fake_root, name);
    struct stat st;
    CHECK(stat(path, &st) == 0 && st.st_size == 600 * 20000, "the file under the mount: %s", path);
    CHECK(!j.ejected, "not unmounted unasked");

    /* What the logs and snapshots keep free there is not a backup's. */
    r->split_bytes = 0;
    mgmt_backup_set_kept(kept_all_on_sdb1);
    n = mgmt_backup_dests(d, MGMT_DESTS_MAX);
    usb = dest(d, n, "sdb1");
    nas = dest(d, n, "nas:office");
    CHECK(usb && usb->avail == 0 && nas && nas->avail > 0, "the kept room is off the stick's");
    id = mgmt_backup_start(r, "sdb1", err, sizeof err);
    CHECK(id > 0 && wait_bak((unsigned)id, 10, &j) == BAK_FAILED && strstr(j.msg, "needs"),
          "a job there fails before writing: %s", j.msg);
    mgmt_backup_set_kept(NULL);
    /* A recording target on the share (the store says so): not offered,
     * refused when named. */
    mgmt_backup_set_recorded(share_records);
    n = mgmt_backup_dests(d, MGMT_DESTS_MAX);
    CHECK(n == 2 && !dest(d, n, "nas:office"), "the share recording uses: not offered");
    CHECK(mgmt_backup_start(r, "nas:office", err, sizeof err) == MGMT_EINVAL && strstr(err, "holds recordings"),
          "and refused: %s", err);
    mgmt_backup_set_recorded(NULL);
    r->eject = 1;
    id = mgmt_backup_start(r, "nas:office", err, sizeof err);
    CHECK(id > 0 && !r->eject && wait_bak((unsigned)id, 10, &j) == BAK_DONE, "the share, no unmount: %s", err);
    snprintf(abs, sizeof abs, "%s/mnt/sdb1", fake_root);
    /* The fake root is where mkdtemp put it: on a disk the path is taken
     * (allow_rootfs), on tmpfs refused as not a disk. */
    id = mgmt_backup_start(r, abs, err, sizeof err);
    CHECK(id > 0 ? wait_bak((unsigned)id, 10, &j) == BAK_DONE : strstr(err, "not a disk") != NULL,
          "a path, judged as a recording directory would be: %s", err);
    CHECK(mgmt_backup_start(r, "/no/such/dir", err, sizeof err) == MGMT_EINVAL && strstr(err, "no such"),
          "no such path: %s", err);

    /* Busy: the stick is not unmounted under a backup. */
    g_f.piece_ms = 20;
    r->eject = 1;
    id = mgmt_backup_start(r, "sdb1", err, sizeof err);
    CHECK(id > 0 && r->eject, "with unmount: %s", err);
    usleep(100 * 1000);
    CHECK(mgmt_disk_unmount("sdb", err, sizeof err) == MGMT_EBUSY && strstr(err, "backup"), "busy: %s", err);
    CHECK(mgmt_backup_eject("sdb1", err, sizeof err) == MGMT_EBUSY, "eject refused too: %s", err);
    g_f.piece_ms = 0;
    CHECK(wait_bak((unsigned)id, 20, &j) == BAK_DONE, "done: %s", j.msg);
    for (int i = 0; i < 100 && !j.ejected; ++i) {
        usleep(50 * 1000);
        bak_job((unsigned)id, &j, NULL, 0, 0, NULL);
    }
    CHECK(j.ejected && strstr(j.msg, "safe to remove") && strstr(fake_umounted, "/mnt/sdb1"),
          "unmounted when done: %s (%s)", j.msg, fake_umounted);
    CHECK(mgmt_backup_eject("nas:office", err, sizeof err) == MGMT_EINVAL, "a share is not ejected: %s", err);

    /* Queued behind another, its share taken by recording meanwhile: it
     * fails as it starts, writing nothing there. */
    g_f.piece_ms = 20;
    r->eject = 0;
    int first = mgmt_backup_start(r, "sdb1", err, sizeof err);
    id = mgmt_backup_start(r, "nas:office", err, sizeof err);
    CHECK(first > 0 && id > 0, "two queued: %s", err);
    mgmt_backup_set_recorded(share_records);
    g_f.piece_ms = 0;
    CHECK(wait_bak((unsigned)id, 20, &j) == BAK_FAILED && strstr(j.msg, "recording uses"),
          "the share taken by recording since: failed at its start (%s)", j.msg);
    mgmt_backup_set_recorded(NULL);
    wait_bak((unsigned)first, 20, &j);

    mgmt_stop();
    free(r);
    bak_set_source(NULL);
    fake_done();
}
