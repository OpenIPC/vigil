/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_sys_raid.c — RAID arrays (sys_raid.h) on a fake system: md's sysfs
 * read into states (clean, resyncing, degraded, rebuilding, failed, a
 * RAID 10 losing one disk of each pair or both of one), what the Disk
 * Manager makes of members and arrays, refusals, and the mdadm command
 * lines of create, replace, remove, delete and assembly. */
#define _DEFAULT_SOURCE
#include <fcntl.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "config.h"
#include "mgmt.h"
#include "sys.h"
#include "sys_disk.h"
#include "sys_fake.h"
#include "sys_raid.h"

void test_sys_raid(void);

#define MIB (1024ll * 1024)
#define GIB (1024ll * MIB)

static void dev_file(const char *name, long long bytes)
{
    char rel[64], p[512];
    snprintf(rel, sizeof rel, "/dev/%s", name);
    fake_file(rel, "");
    snprintf(p, sizeof p, "%s%s", fake_root, rel);
    if (truncate(p, bytes) < 0) perror(p);
}

/* A whole SATA disk of `gib` GiB. */
static void disk(const char *name, int gib)
{
    char rel[96], v[32];
    snprintf(rel, sizeof rel, "/sys/block/%s/size", name);
    snprintf(v, sizeof v, "%lld\n", gib * GIB / 512);
    fake_file(rel, v);
    snprintf(rel, sizeof rel, "/sys/block/%s/device/model", name);
    fake_file(rel, "WDC WD10PURZ\n");
    dev_file(name, 8 * MIB);
}

/* md's view of member `dev` of `md`. */
static void member(const char *md, const char *dev, const char *state, const char *slot)
{
    char rel[128];
    snprintf(rel, sizeof rel, "/sys/block/%s/md/dev-%s/state", md, dev);
    fake_file(rel, state);
    snprintf(rel, sizeof rel, "/sys/block/%s/md/dev-%s/slot", md, dev);
    fake_file(rel, slot);
    snprintf(rel, sizeof rel, "/sys/block/%s/holders/%s", dev, md);
    fake_mkdir(rel);
}

static void array(const char *md, const char *level, int disks, const char *action, const char *completed)
{
    char rel[128], v[32];
    snprintf(rel, sizeof rel, "/sys/block/%s/size", md);
    fake_file(rel, "2093056\n");
    snprintf(rel, sizeof rel, "/sys/block/%s/md/level", md);
    snprintf(v, sizeof v, "%s\n", level);
    fake_file(rel, v);
    snprintf(rel, sizeof rel, "/sys/block/%s/md/raid_disks", md);
    snprintf(v, sizeof v, "%d\n", disks);
    fake_file(rel, v);
    snprintf(rel, sizeof rel, "/sys/block/%s/md/array_state", md);
    fake_file(rel, "clean\n");
    snprintf(rel, sizeof rel, "/sys/block/%s/md/sync_action", md);
    snprintf(v, sizeof v, "%s\n", action);
    fake_file(rel, v);
    snprintf(rel, sizeof rel, "/sys/block/%s/md/sync_completed", md);
    fake_file(rel, completed);
    snprintf(rel, sizeof rel, "/sys/block/%s/md/sync_speed", md);
    fake_file(rel, "51200\n");
    dev_file(md, 8 * MIB);
}

static void setup(void)
{
    fake_init();
    sys_disk_set_settle(0);
    fake_file("/proc/mounts", "/dev/root / squashfs ro 0 0\n");
    fake_file("/proc/cmdline", "console=ttyS0 root=/dev/mtdblock3\n");
    fake_file("/proc/sys/kernel/osrelease", "4.9.84\n");
    fake_mkdir("/etc");
    fake_file("/lib/modules/4.9.84/modules.dep",
              "kernel/drivers/md/md-mod.ko:\nkernel/drivers/md/raid1.ko: kernel/drivers/md/md-mod.ko\n"
              "kernel/drivers/md/raid0.ko: kernel/drivers/md/md-mod.ko\n"
              "kernel/drivers/md/raid10.ko: kernel/drivers/md/md-mod.ko\n"
              "kernel/drivers/md/raid456.ko: kernel/drivers/md/md-mod.ko kernel/crypto/async_tx/async_pq.ko\n");
    fake_file("/sbin/mdadm", "#!/bin/sh\n");
    char p[512];
    snprintf(p, sizeof p, "%s/sbin/mdadm", fake_root);
    chmod(p, 0755);
}

static const sys_raid_member_t *mem(const sys_raid_t *a, const char *name)
{
    for (int i = 0; i < a->n_members; ++i)
        if (!strcmp(a->m[i].name, name)) return &a->m[i];
    return NULL;
}

static void test_support(void)
{
    setup();
    char why[200] = "", lv[8][8];
    CHECK(sys_raid_supported(why, sizeof why) == 0, "md modules and mdadm: supported (%s)", why);
    int n = sys_raid_levels(lv, 8);
    CHECK(n == 4 && !strcmp(lv[0], "raid1") && !strcmp(lv[1], "raid0") && !strcmp(lv[2], "raid10") &&
          !strcmp(lv[3], "raid5"), "the levels, mirror first: %d %s", n, n ? lv[0] : "");
    fake_file("/lib/modules/4.9.84/modules.dep", "kernel/drivers/md/md-mod.ko:\nkernel/drivers/md/raid1.ko:\n");
    n = sys_raid_levels(lv, 8);
    CHECK(n == 1 && !strcmp(lv[0], "raid1"), "only the modules there: %d", n);
    /* Built in: /proc/mdstat's personalities. */
    fake_file("/lib/modules/4.9.84/modules.dep", "");
    fake_file("/proc/mdstat", "Personalities : [raid1] [raid0] [raid10]\nunused devices: <none>\n");
    n = sys_raid_levels(lv, 8);
    CHECK(n == 3 && sys_raid_supported(why, sizeof why) == 0, "built in: %d levels", n);
    char p[512];
    snprintf(p, sizeof p, "%s/sbin/mdadm", fake_root);
    unlink(p);
    fake_have("mdadm", 0);
    CHECK(sys_raid_supported(why, sizeof why) < 0 && strstr(why, "mdadm"), "no mdadm: %s", why);
    fake_have("mdadm", 1);
    snprintf(p, sizeof p, "%s/proc/mdstat", fake_root);
    unlink(p);
    CHECK(sys_raid_supported(why, sizeof why) < 0 && strstr(why, "CONFIG_BLK_DEV_MD"), "no md: %s", why);

    CHECK(sys_raid_min_disks("raid1") == 2 && sys_raid_min_disks("raid5") == 3 && sys_raid_min_disks("raid10") == 4 &&
          sys_raid_min_disks("raid6") == 0, "the fewest disks");
    CHECK(sys_raid_capacity("raid1", 2, 1000) == 1000 && sys_raid_capacity("raid0", 2, 1000) == 2000 &&
          sys_raid_capacity("raid5", 4, 1000) == 3000 && sys_raid_capacity("raid10", 4, 1000) == 2000,
          "the room each level gives");
    CHECK(sys_raid_redundancy("raid1", 3) == 2 && sys_raid_redundancy("raid0", 2) == 0 &&
          sys_raid_redundancy("raid5", 3) == 1, "the disks each can lose");
    fake_done();
}

static void test_states(void)
{
    setup();
    disk("sdb", 1);
    disk("sdc", 1);
    array("md0", "raid1", 2, "idle", "none\n");
    member("md0", "sdb", "in_sync\n", "0\n");
    member("md0", "sdc", "in_sync\n", "1\n");
    sys_raid_t a[4];
    int n = sys_raid_list(a, 4);
    CHECK(n == 1 && !strcmp(a[0].name, "md0") && !strcmp(a[0].level, "raid1") && a[0].raid_disks == 2 &&
          a[0].state == RAID_CLEAN && a[0].degraded == 0 && a[0].progress == -1 && a[0].size == 2093056ull * 512,
          "a clean mirror: %s", n ? sys_raid_state_name(a[0].state) : "none");
    CHECK(n == 1 && a[0].n_members == 2 && !strcmp(a[0].m[0].name, "sdb") && a[0].m[0].slot == 0 &&
          a[0].m[1].state == RAID_M_OK, "its members, by slot");

    /* Just made: the initial resync, its progress. */
    array("md0", "raid1", 2, "resync", "524288 / 2093056\n");
    sys_raid_get("md0", &a[0]);
    CHECK(a[0].state == RAID_RESYNCING && a[0].progress == 250 && a[0].speed_kb == 51200,
          "resyncing at 25.0 %%: %d", a[0].progress);

    /* sdc fails: md marks it faulty and takes it out of its slot. */
    array("md0", "raid1", 2, "idle", "none\n");
    member("md0", "sdc", "faulty\n", "none\n");
    sys_raid_get("md0", &a[0]);
    CHECK(a[0].state == RAID_DEGRADED && a[0].degraded == 1 && a[0].n_members == 3 &&
          a[0].m[1].state == RAID_M_MISSING && a[0].m[1].slot == 1 && mem(&a[0], "sdc") &&
          mem(&a[0], "sdc")->state == RAID_M_FAILED,
          "degraded: slot 1 missing, sdc failed (%s, %d members)", sys_raid_state_name(a[0].state), a[0].n_members);
    CHECK(!sys_raid_survives_without(&a[0], "sdb") && sys_raid_survives_without(&a[0], "sdc"),
          "the mirror cannot do without sdb now");

    /* sdd put in its place: rebuilding. */
    disk("sdd", 1);
    member("md0", "sdd", "\n", "1\n");
    array("md0", "raid1", 2, "recover", "1046528 / 2093056\n");
    sys_raid_get("md0", &a[0]);
    CHECK(a[0].state == RAID_REBUILDING && a[0].progress == 500 && mem(&a[0], "sdd") &&
          mem(&a[0], "sdd")->state == RAID_M_REBUILDING && a[0].degraded == 1,
          "rebuilding onto sdd: %s %d", sys_raid_state_name(a[0].state), a[0].progress);

    /* Both gone: failed. */
    member("md0", "sdb", "faulty\n", "none\n");
    member("md0", "sdd", "faulty\n", "none\n");
    array("md0", "raid1", 2, "idle", "none\n");
    sys_raid_get("md0", &a[0]);
    CHECK(a[0].state == RAID_FAILED, "no member left: %s", sys_raid_state_name(a[0].state));

    /* RAID 10: one of each pair may go, not both of one. */
    array("md1", "raid10", 4, "idle", "none\n");
    disk("sde", 1);
    disk("sdf", 1);
    disk("sdg", 1);
    disk("sdh", 1);
    member("md1", "sde", "in_sync\n", "0\n");
    member("md1", "sdf", "faulty\n", "none\n");
    member("md1", "sdg", "in_sync\n", "2\n");
    member("md1", "sdh", "faulty\n", "none\n");
    sys_raid_get("md1", &a[1]);
    CHECK(a[1].state == RAID_DEGRADED && a[1].degraded == 2, "raid10 without slots 1 and 3: %s",
          sys_raid_state_name(a[1].state));
    member("md1", "sdg", "faulty\n", "none\n");
    member("md1", "sdh", "in_sync\n", "3\n");
    sys_raid_get("md1", &a[1]);
    CHECK(a[1].state == RAID_DEGRADED, "raid10 without slots 1 and 2, one of each pair: %s",
          sys_raid_state_name(a[1].state));
    member("md1", "sde", "faulty\n", "none\n");
    member("md1", "sdg", "in_sync\n", "2\n");
    sys_raid_get("md1", &a[1]);
    CHECK(a[1].state == RAID_FAILED, "raid10 without slots 0 and 1, both of a pair: %s",
          sys_raid_state_name(a[1].state));
    CHECK(!sys_raid_survives_without(&a[1], "sde") || a[1].state == RAID_FAILED, "nothing to spare");

    /* RAID 0 without a member is lost; a stopped array is inactive. */
    array("md2", "raid0", 2, "idle", "none\n");
    member("md2", "sdi", "in_sync\n", "0\n");
    sys_raid_get("md2", &a[2]);
    CHECK(a[2].state == RAID_FAILED, "raid0 with a slot empty: failed");
    fake_file("/sys/block/md2/md/array_state", "inactive\n");
    sys_raid_get("md2", &a[2]);
    CHECK(a[2].state == RAID_INACTIVE, "inactive: %s", sys_raid_state_name(a[2].state));
    n = sys_raid_list(a, 4);
    CHECK(n == 3 && !strcmp(a[0].name, "md0") && !strcmp(a[2].name, "md2"), "three arrays in order: %d", n);
    /* A node mdadm opened and never set up is not listed. */
    fake_file("/sys/block/md5/md/array_state", "clear\n");
    fake_file("/sys/block/md5/size", "0\n");
    CHECK(sys_raid_list(a, 4) == 3, "md5, never set up, is not an array");
    fake_done();
}

static const sys_disk_t *get(const sys_disk_t *d, int n, const char *name)
{
    for (int i = 0; i < n; ++i)
        if (!strcmp(d[i].name, name)) return &d[i];
    return NULL;
}

static void test_disks(void)
{
    setup();
    disk("sdb", 1);
    disk("sdc", 1);
    disk("sdd", 1);
    array("md0", "raid1", 2, "idle", "none\n");
    member("md0", "sdb", "in_sync\n", "0\n");
    member("md0", "sdc", "in_sync\n", "1\n");
    /* An ext4 on the array, mounted where vigild mounts it. */
    char p[512];
    snprintf(p, sizeof p, "%s/dev/md0", fake_root);
    int fd = open(p, O_WRONLY);
    unsigned char sb[2] = { 0x53, 0xEF }, uuid[16] = { 0x12, 0x34, 0x56, 0x78, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 };
    CHECK(pwrite(fd, sb, 2, 0x438) == 2 && pwrite(fd, uuid, 16, 0x468) == 16, "the array's superblock");
    close(fd);
    /* A member's md superblock (1.2: 4 KiB in) on sdd, of no running array. */
    snprintf(p, sizeof p, "%s/dev/sdd", fake_root);
    fd = open(p, O_WRONLY);
    unsigned char md[64] = { 0xfc, 0x4e, 0x2b, 0xa9, 1, 0, 0, 0 };
    memcpy(md + 16, uuid, 16);
    memcpy(md + 32, "nvr:0", 5);
    CHECK(pwrite(fd, md, sizeof md, 4096) == sizeof md, "a member's superblock");
    close(fd);
    fake_file("/proc/mounts", "/dev/root / squashfs ro 0 0\n/dev/md0 /mnt/md0 ext4 rw 0 0\n");
    fake_mkdir("/mnt/md0");
    sys_disk_t d[SYS_DISK_MAX];
    int n = sys_disk_list(d, SYS_DISK_MAX, "/mnt/md0/rec");
    const sys_disk_t *m0 = get(d, n, "md0"), *b = get(d, n, "sdb"), *dd = get(d, n, "sdd");
    CHECK(m0 && m0->raid && !strcmp(m0->model, "RAID 1, 2 disks") && !strcmp(m0->fs, "ext4") &&
          !strcmp(m0->state, "recording") && !strncmp(m0->uuid, "12345678-0102", 13),
          "md0: %s, %s, %s", m0 ? m0->model : "", m0 ? m0->state : "", m0 ? m0->uuid : "");
    CHECK(b && !strcmp(b->array, "md0") && !strcmp(b->state, "raid member") && !b->raid,
          "sdb is in md0: %s", b ? b->state : "");
    CHECK(dd && !strcmp(dd->fs, "mdraid") && !dd->array[0] && !strcmp(dd->state, "raid member") &&
          !strcmp(dd->label, "nvr:0"), "sdd carries a member's superblock: %s %s", dd ? dd->fs : "",
          dd ? dd->label : "");
    char why[200], names[4][32];
    CHECK(sys_raid_loose(names, 4) == 1 && !strcmp(names[0], "sdd"), "sdd could be assembled");
    CHECK(sys_disk_can_format("sdb", why, sizeof why) < 0 && strstr(why, "md0"), "a member is not formatted: %s",
          why);
    CHECK(sys_disk_can_format("sdd", why, sizeof why) == 0, "an old member's disk may be: %s", why);
    char msg[200];
    CHECK(sys_disk_mount("sdd", msg, sizeof msg) < 0 && strstr(msg, "RAID member"), "nor mounted: %s", msg);
    CHECK(sys_raid_can_use("sdb", why, sizeof why) < 0 && strstr(why, "md0"), "sdb is taken: %s", why);
    CHECK(sys_raid_can_use("md0", why, sizeof why) < 0 && strstr(why, "array"), "an array is no member: %s", why);
    CHECK(sys_raid_can_use("sdd", why, sizeof why) == 0, "sdd may be used: %s", why);
    fake_file("/sys/block/sde/size", "1024\n");
    dev_file("sde", MIB);
    CHECK(sys_raid_can_use("sde", why, sizeof why) < 0 && strstr(why, "small"), "a stick is too small: %s", why);

    /* Formatting an array: the filesystem on it whole, no partition table. */
    fake_file("/proc/mounts", "/dev/root / squashfs ro 0 0\n");
    fake_clear_log();
    CHECK(sys_disk_format("md0", "ext4", msg, sizeof msg) == 0 && fake_ran("mkfs.ext4 -F -T largefile4 -L vigil") &&
          strstr(fake_log, "/dev/md0\n") && !strstr(fake_log, "reread") && strstr(msg, "/mnt/md0"),
          "md0 formatted whole: %s\n%s", msg, fake_log);
    unsigned char mbr[2];
    snprintf(p, sizeof p, "%s/dev/md0", fake_root);
    fd = open(p, O_RDONLY);
    CHECK(pread(fd, mbr, 2, 510) == 2 && !(mbr[0] == 0x55 && mbr[1] == 0xAA), "no MBR on the array");
    close(fd);
    fake_done();
}

static int g_scan_out;

static int mdadm_scan(const char *const *argv, char *out, size_t cap)
{
    for (int i = 0; argv[i]; ++i)
        if (!strcmp(argv[i], "--detail")) {
            ++g_scan_out;
            snprintf(out, cap, "ARRAY /dev/md0 metadata=1.2 name=nvr:0 UUID=12345678:01020304:05060708:090a0b0c\n");
            return 0;
        }
    return 0;
}

static void test_actions(void)
{
    setup();
    disk("sdb", 2);
    disk("sdc", 2);
    disk("sdd", 2);
    /* An old partition table and filesystem on sdc, a partition mounted on sdd. */
    fake_file("/sys/block/sdc/sdc1/partition", "1\n");
    fake_file("/sys/block/sdc/sdc1/size", "1000000\n");
    dev_file("sdc1", MIB);
    fake_file("/sys/block/sdd/sdd1/partition", "1\n");
    fake_file("/sys/block/sdd/sdd1/size", "1000000\n");
    dev_file("sdd1", MIB);
    fake_file("/proc/mounts", "/dev/root / squashfs ro 0 0\n/dev/sdd1 /mnt/sdd1 vfat rw 0 0\n");
    char p[512];
    snprintf(p, sizeof p, "%s/dev/sdc", fake_root);
    int fd = open(p, O_WRONLY);
    CHECK(pwrite(fd, "\x55\xAA", 2, 510) == 2, "an old MBR");
    close(fd);
    fake_handler("mdadm", mdadm_scan);

    char msg[256], name[16];
    const char *two[] = { "sdb", "sdc" }, *mounted[] = { "sdb", "sdd" }, *twice[] = { "sdb", "sdb" };
    CHECK(sys_raid_create("raid6", two, 2, name, sizeof name, msg, sizeof msg) < 0 && strstr(msg, "not a level"),
          "raid6 is not made: %s", msg);
    CHECK(sys_raid_create("raid5", two, 2, name, sizeof name, msg, sizeof msg) < 0 && strstr(msg, "3 to"),
          "raid5 needs three: %s", msg);
    CHECK(sys_raid_create("raid1", twice, 2, name, sizeof name, msg, sizeof msg) < 0 && strstr(msg, "twice"),
          "one disk twice: %s", msg);
    CHECK(sys_raid_create("raid1", mounted, 2, name, sizeof name, msg, sizeof msg) < 0 && strstr(msg, "mounted"),
          "a mounted disk: %s", msg);
    fake_clear_log();
    CHECK(sys_raid_create("raid1", two, 2, name, sizeof name, msg, sizeof msg) == 0 && !strcmp(name, "md0"),
          "a mirror made: %s", msg);
    CHECK(fake_ran("modprobe raid1") && fake_ran("--zero-superblock") && fake_ran("reread") &&
          fake_ran("--create") && fake_ran("/dev/md0 --run --metadata=1.2 --level=raid1 --raid-devices=2 "
                                           "--bitmap=internal") && fake_ran("/dev/sdb") && fake_ran("/dev/sdc"),
          "mdadm --create as meant:\n%s", fake_log);
    unsigned char b[2];
    fd = open(p, O_RDONLY);
    CHECK(pread(fd, b, 2, 510) == 2 && b[0] == 0 && b[1] == 0, "sdc's old partition table wiped");
    close(fd);
    char *conf = fake_read("/etc/mdadm.conf");
    CHECK(conf && strstr(conf, "HOMEHOST <ignore>") && strstr(conf, "ARRAY /dev/md0 metadata=1.2") && g_scan_out,
          "mdadm.conf written: %s", conf ? conf : "(none)");
    free(conf);
    /* No --bitmap for a stripe. */
    fake_clear_log();
    array("md0", "raid1", 2, "idle", "none\n");
    member("md0", "sdb", "in_sync\n", "0\n");
    member("md0", "sdc", "in_sync\n", "1\n");
    const char *one[] = { "sdd", "sde" };
    disk("sde", 2);
    fake_file("/proc/mounts", "/dev/root / squashfs ro 0 0\n");
    CHECK(sys_raid_create("raid0", one, 2, name, sizeof name, msg, sizeof msg) == 0 && !strcmp(name, "md1") &&
          fake_ran("--level=raid0 --raid-devices=2 ") && !fake_ran("--bitmap"), "a stripe, md1: %s\n%s", msg,
          fake_log);
    fake_answer("mdadm", 1, "mdadm: cannot open /dev/sdd: Device or resource busy");
    fake_handler("mdadm", NULL);
    CHECK(sys_raid_create("raid0", one, 2, name, sizeof name, msg, sizeof msg) < 0 &&
          strstr(msg, "Device or resource busy"), "mdadm's refusal said: %s", msg);
    fake_answer("mdadm", 0, "");

    /* sdc fails; sde goes in its place. */
    member("md0", "sdc", "faulty\n", "none\n");
    fake_clear_log();
    CHECK(sys_raid_add("md0", "sde", msg, sizeof msg) == 0 && strstr(msg, "rebuilding"), "sde added: %s", msg);
    CHECK(fake_ran("md0 --remove failed") && fake_ran("md0 --remove detached") && fake_ran("md0 --add ") &&
          fake_ran("/dev/sde"), "failed taken out, sde added:\n%s", fake_log);
    CHECK(sys_raid_add("md0", "sdb", msg, sizeof msg) < 0 && strstr(msg, "md0"), "a member is not added again: %s",
          msg);
    CHECK(sys_raid_remove("md0", "sdb", msg, sizeof msg) < 0 && strstr(msg, "cannot do without"),
          "the last good member stays: %s", msg);
    fake_clear_log();
    CHECK(sys_raid_remove("md0", "sdc", msg, sizeof msg) == 0 && fake_ran("md0 --remove ") &&
          fake_ran("/dev/sdc") && !fake_ran("--fail"), "a failed one taken out: %s\n%s", msg, fake_log);
    member("md0", "sdc", "in_sync\n", "1\n");
    fake_clear_log();
    CHECK(sys_raid_remove("md0", "sdc", msg, sizeof msg) == 0 && fake_ran("md0 --fail ") &&
          fake_ran("md0 --remove "), "a good one failed first: %s\n%s", msg, fake_log);
    array("md2", "raid0", 2, "idle", "none\n");
    CHECK(sys_raid_add("md2", "sdd", msg, sizeof msg) < 0 && strstr(msg, "no copy"), "nothing added to a stripe: %s",
          msg);

    /* Deleted: stopped, the members' superblocks erased. */
    fake_file("/proc/mounts", "/dev/root / squashfs ro 0 0\n/dev/md0 /mnt/md0 ext4 rw 0 0\n");
    CHECK(sys_raid_delete("md0", msg, sizeof msg) < 0 && strstr(msg, "mounted"), "not while mounted: %s", msg);
    fake_file("/proc/mounts", "/dev/root / squashfs ro 0 0\n");
    fake_clear_log();
    CHECK(sys_raid_delete("md0", msg, sizeof msg) == 0 && fake_ran("--stop ") && fake_ran("/dev/md0") &&
          fake_ran("--zero-superblock ") && strstr(msg, "2 disks free"), "md0 deleted: %s\n%s", msg, fake_log);

    fake_clear_log();
    fake_file("/proc/mdstat", "Personalities : [raid1]\n");
    CHECK(sys_raid_assemble(msg, sizeof msg) == 0 && fake_ran("--assemble --scan --run") &&
          fake_ran("modprobe raid0") && !fake_ran("modprobe raid1\n") && !fake_ran("modprobe md_mod"),
          "assembly, no member's level known: the missing personalities loaded:\n%s", fake_log);
    /* A RAID 10 member waiting: only raid10 is loaded. */
    snprintf(p, sizeof p, "%s/dev/sde", fake_root);
    fd = open(p, O_WRONLY);
    unsigned char sb[76] = { 0xfc, 0x4e, 0x2b, 0xa9, 1, 0, 0, 0 };
    sb[72] = 10;
    CHECK(pwrite(fd, sb, sizeof sb, 4096) == sizeof sb, "a RAID 10 member's superblock");
    close(fd);
    fake_clear_log();
    CHECK(sys_raid_assemble(msg, sizeof msg) == 0 && fake_ran("modprobe raid10") && !fake_ran("modprobe raid0") &&
          !fake_ran("modprobe raid456"), "assembly of a RAID 10: raid10 alone loaded:\n%s", fake_log);
    fake_done();
}

/* The format that holds the jobs' queue: a second and a half. */
static int slow_mkfs(const char *const *argv, char *out, size_t cap)
{
    (void)argv;
    snprintf(out, cap, "slow");
    usleep(1500 * 1000);
    return 1;
}

static mgmt_job_state_t wait_job(int id, int secs, mgmt_job_t *j)
{
    for (int i = 0; i < secs * 100; ++i) {
        if (mgmt_job(id, j) == 0 && j->state >= JOB_DONE) return j->state;
        usleep(10 * 1000);
    }
    return mgmt_job(id, j) == 0 ? j->state : JOB_FAILED;
}

/* Another disk with data on it, of the same model, under `name`: an
 * ext4 superblock with its own UUID. */
static void other_disk(const char *name)
{
    char p[512];
    snprintf(p, sizeof p, "%s/dev/%s", fake_root, name);
    int fd = open(p, O_WRONLY);
    unsigned char sb[0x80] = { 0 };
    sb[0x38] = 0x53;
    sb[0x39] = 0xEF;
    for (int i = 0; i < 16; ++i) sb[0x68 + i] = (unsigned char)(0xA0 + i);
    CHECK(fd >= 0 && pwrite(fd, sb, sizeof sb, 0x400) == (ssize_t)sizeof sb, "another disk under %s", name);
    if (fd >= 0) close(fd);
}

/* A job that erases a disk waits in the queue (here behind a slow
 * format); a disk unplugged meanwhile leaves its name to the next one.
 * What runs is checked against what was asked: another disk under the
 * name is left alone. */
static void test_jobs(void)
{
    setup();
    fake_file("/etc/os-release", "OPENIPC_VERSION=2.6\n");
    fake_file("/proc/mdstat", "Personalities : [raid1]\n");
    disk("sdb", 2);
    disk("sdc", 2);
    disk("sdd", 2);
    fake_file("/sys/block/sdd/sdd1/partition", "1\n");
    fake_file("/sys/block/sdd/sdd1/size", "1000000\n");
    dev_file("sdd1", MIB);
    char cfgpath[300];
    fake_file("/etc/vigil.yaml", "record:\n  path: /mnt/none/rec\n");
    snprintf(cfgpath, sizeof cfgpath, "%s/etc/vigil.yaml", fake_root);
    CHECK(config_init(cfgpath) == 0, "config loaded");
    fake_handler("mdadm", mdadm_scan);
    fake_handler("mkfs.vfat", slow_mkfs);
    CHECK(mgmt_start() == 0, "the jobs' threads");

    char err[256];
    mgmt_job_t j;
    const char *two[] = { "sdb", "sdc" };
    fake_clear_log();
    int slow = mgmt_disk_format("sdd1", "vfat", "sdd1", err, sizeof err);
    int id = mgmt_raid_create("raid1", two, 2, "ext4", "sdb,sdc", err, sizeof err);
    CHECK(slow > 0 && id > 0, "a format, then a mirror of sdb and sdc queued: %s", err);
    other_disk("sdc");
    CHECK(wait_job(id, 10, &j) == JOB_FAILED && strstr(j.msg, "sdc is not the disk it was"),
          "another disk under sdc: the mirror not made (%s)", j.msg);
    CHECK(!fake_ran("--create") && !fake_ran("--zero-superblock") && !fake_ran("reread"),
          "nothing written to sdb or sdc:\n%s", fake_log);
    wait_job(slow, 10, &j);

    /* Chosen as it is now: made. */
    fake_handler("mkfs.vfat", NULL);
    fake_clear_log();
    id = mgmt_raid_create("raid1", two, 2, "ext4", "sdb,sdc", err, sizeof err);
    CHECK(id > 0 && wait_job(id, 10, &j) >= JOB_DONE && fake_ran("--create") && fake_ran("/dev/sdc"),
          "sdc as it is now: the mirror made (%s)", j.msg);

    /* A format the same way. */
    fake_handler("mkfs.vfat", slow_mkfs);
    fake_clear_log();
    slow = mgmt_disk_format("sdd1", "vfat", "sdd1", err, sizeof err);
    id = mgmt_disk_format("sdb", "ext4", "sdb", err, sizeof err);
    CHECK(slow > 0 && id > 0, "a format, then sdb's queued: %s", err);
    other_disk("sdb");
    CHECK(wait_job(id, 10, &j) == JOB_FAILED && strstr(j.msg, "sdb is not the disk it was") &&
              !fake_ran("mkfs.ext4"), "another disk under sdb: not formatted (%s)", j.msg);
    wait_job(slow, 10, &j);
    fake_handler("mkfs.vfat", NULL);
    mgmt_stop();
    fake_done();
}

void test_sys_raid(void)
{
    test_support();
    test_states();
    test_disks();
    test_actions();
    test_jobs();
}
