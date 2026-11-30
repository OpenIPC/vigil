/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sys_raid.c — RAID arrays through Linux md and mdadm (see sys_raid.h). */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "sys.h"
#include "sys_disk.h"
#include "sys_raid.h"

#define MIB         (1024ull * 1024ull)
#define MIN_MEMBER  (1024ull * MIB)         /* smaller is a stick, not a recording disk */
#define MDADM_SECS  120                     /* --create and --stop wait for the kernel */
#define MD_MAX      32
#define CONF        "/etc/mdadm.conf"

/* The levels vigild makes, mirror first, with their kernel modules. RAID
 * 6 is not among them: two disks' worth of parity on boards with one SATA
 * port (docs/management.md, "RAID"). */
static const struct { const char *level, *module; int min; } LEVELS[] = {
    { "raid1", "raid1", 2 }, { "raid0", "raid0", 2 }, { "raid10", "raid10", 4 }, { "raid5", "raid456", 3 },
};
#define N_LEVELS (sizeof LEVELS / sizeof LEVELS[0])

const char *sys_raid_state_name(raid_state_t s)
{
    static const char *const n[] = { "failed", "inactive", "degraded", "rebuilding", "resyncing", "checking",
                                     "clean" };
    return (unsigned)s < sizeof n / sizeof n[0] ? n[s] : "?";
}

const char *sys_raid_member_state_name(raid_member_state_t s)
{
    static const char *const n[] = { "ok", "rebuilding", "spare", "failed", "missing" };
    return (unsigned)s < sizeof n / sizeof n[0] ? n[s] : "?";
}

/* ---- mdadm and the kernel ---------------------------------------------------------- */

/* mdadm under the system's root: the device's /sbin/mdadm, or a test
 * root's own (tests/fake_mdadm.py), never the host's. "mdadm" when there
 * is none, for the runner to say so. */
static void mdadm_path(char *out, size_t cap)
{
    static const char *const dirs[] = { "/sbin", "/usr/sbin", "/bin", "/usr/bin" };
    for (size_t i = 0; i < sizeof dirs / sizeof dirs[0]; ++i) {
        char rel[64], p[512];
        snprintf(rel, sizeof rel, "%s/mdadm", dirs[i]);
        if (access(sys_path(p, sizeof p, rel), X_OK) == 0) {
            snprintf(out, cap, "%s", p);
            return;
        }
    }
    snprintf(out, cap, "mdadm");
}

static int have_mdadm(void)
{
    char p[512];
    mdadm_path(p, sizeof p);
    return strcmp(p, "mdadm") ? 1 : sys_have("mdadm");
}

/* /dev/<name> under the root, for mdadm's arguments. */
static char *dev_path(char *out, size_t cap, const char *name)
{
    char rel[64];
    snprintf(rel, sizeof rel, "/dev/%s", name);
    return sys_path(out, cap, rel);
}

/* The last line of a command's output, for a message. */
static const char *last_line(char *out)
{
    sys_trim(out);
    const char *l = strrchr(out, '\n');
    return l ? l + 1 : out;
}

static void kernel_release(char *out, size_t cap) { sys_read_line("/proc/sys/kernel/osrelease", out, cap); }

/* Is md's module `mod` there: built in, loaded, or a .ko in the module
 * tree (modules.dep names it)? */
static int have_module(const char *mod)
{
    char rel[160], rls[64], pat[40], *buf = malloc(65536);
    if (!buf) return 0;
    int found = 0;
    kernel_release(rls, sizeof rls);
    snprintf(pat, sizeof pat, "/%s.ko", mod);
    for (int k = 0; k < 2 && !found && rls[0]; ++k) {
        snprintf(rel, sizeof rel, "/lib/modules/%s/%s", rls, k ? "modules.builtin" : "modules.dep");
        if (sys_read(rel, buf, 65536) > 0) {
            for (char *p = buf; (p = strstr(p, pat)) != NULL; ++p) {
                char next = p[strlen(pat)];
                if (next == ':' || next == '\n' || next == 0 || next == '.') {
                    found = 1;
                    break;
                }
            }
        }
    }
    free(buf);
    return found;
}

/* The personalities /proc/mdstat lists: "[raid1] [raid0] ...". */
static int personality(const char *level)
{
    char buf[512], want[24];
    if (sys_read("/proc/mdstat", buf, sizeof buf) <= 0) return 0;
    char *nl = strchr(buf, '\n');
    if (nl) *nl = 0;
    snprintf(want, sizeof want, "[%s]", level);
    return strstr(buf, want) != NULL;
}

static int level_there(size_t i)
{
    return personality(LEVELS[i].level) || have_module(LEVELS[i].module);
}

static void load(const char *module)
{
    char out[256];
    sys_run(out, sizeof out, 30, "modprobe", module, NULL);
}

/* md itself and the personalities: built in, these fail and nothing is lost. */
static void load_md(const char *level)
{
    if (!sys_exists("/proc/mdstat")) load("md_mod");
    for (size_t i = 0; i < N_LEVELS; ++i)
        if ((!level || !strcmp(level, LEVELS[i].level)) && !personality(LEVELS[i].level) &&
            have_module(LEVELS[i].module))
            load(LEVELS[i].module);
}

int sys_raid_supported(char *why, size_t cap)
{
    if (!have_mdadm()) {
        snprintf(why, cap, "this firmware has no mdadm (the vigil package's RAID option)");
        return -1;
    }
    if (!sys_exists("/proc/mdstat") && !have_module("md-mod") && !have_module("md_mod")) {
        snprintf(why, cap, "this kernel has no md (CONFIG_BLK_DEV_MD)");
        return -1;
    }
    char lv[N_LEVELS][8];
    if (!sys_raid_levels(lv, (int)N_LEVELS)) {
        snprintf(why, cap, "this kernel has md but no RAID level (CONFIG_MD_RAID1, ...)");
        return -1;
    }
    return 0;
}

int sys_raid_levels(char out[][8], int max)
{
    int n = 0;
    for (size_t i = 0; i < N_LEVELS && n < max; ++i)
        if (level_there(i)) snprintf(out[n++], 8, "%s", LEVELS[i].level);
    return n;
}

int sys_raid_min_disks(const char *level)
{
    for (size_t i = 0; level && i < N_LEVELS; ++i)
        if (!strcmp(level, LEVELS[i].level)) return LEVELS[i].min;
    return 0;
}

int sys_raid_redundancy(const char *level, int n)
{
    if (!strcmp(level, "raid1")) return n > 1 ? n - 1 : 0;
    if (!strcmp(level, "raid5") || !strcmp(level, "raid4")) return 1;
    if (!strcmp(level, "raid6")) return 2;
    if (!strcmp(level, "raid10")) return 1;     /* one of each mirrored pair: one for certain */
    return 0;
}

unsigned long long sys_raid_capacity(const char *level, int n, unsigned long long size)
{
    if (n < 1) return 0;
    if (!strcmp(level, "raid1")) return size;
    if (!strcmp(level, "raid5") || !strcmp(level, "raid4")) return size * (unsigned long long)(n - 1);
    if (!strcmp(level, "raid6")) return n > 2 ? size * (unsigned long long)(n - 2) : 0;
    if (!strcmp(level, "raid10")) return size * (unsigned long long)n / 2;
    return size * (unsigned long long)n;
}

/* ---- reading an array --------------------------------------------------------------- */

static void md_line(const char *md, const char *attr, char *out, size_t cap)
{
    char rel[160];
    snprintf(rel, sizeof rel, "/sys/block/%s/md/%s", md, attr);
    sys_read_line(rel, out, cap);
}

static long md_num(const char *md, const char *attr, long dflt)
{
    char v[32];
    md_line(md, attr, v, sizeof v);
    char *end;
    long n = strtol(v, &end, 10);
    return v[0] && end != v ? n : dflt;
}

/* Is any data out of reach with the slots in `ok` (1: an in-sync member)? */
static int lost(const char *level, int raid_disks, const int *ok)
{
    int missing = 0;
    for (int s = 0; s < raid_disks; ++s) missing += !ok[s];
    if (!strcmp(level, "raid1")) return missing >= raid_disks;
    if (!strcmp(level, "raid4") || !strcmp(level, "raid5")) return missing > 1;
    if (!strcmp(level, "raid6")) return missing > 2;
    if (!strcmp(level, "raid10")) {
        /* The default layout (near, 2 copies): chunk c on slots 2c and
         * 2c + 1 (mod n); both of one pair gone loses data. */
        for (int c = 0; c < raid_disks; ++c)
            if (!ok[(2 * c) % raid_disks] && !ok[(2 * c + 1) % raid_disks]) return 1;
        return 0;
    }
    return missing > 0;                             /* raid0, linear */
}

/* The array's state from its members (`a` filled but for the state). */
static void judge(sys_raid_t *a)
{
    int ok[SYS_RAID_MEMBERS * 4] = { 0 };
    int nd = a->raid_disks < (int)(sizeof ok / sizeof ok[0]) ? a->raid_disks : (int)(sizeof ok / sizeof ok[0]);
    int missing = nd;
    for (int i = 0; i < a->n_members; ++i)
        if (a->m[i].state == RAID_M_OK && a->m[i].slot >= 0 && a->m[i].slot < nd && !ok[a->m[i].slot]) {
            ok[a->m[i].slot] = 1;
            --missing;
        }
    a->degraded = missing;
    int running = strcmp(a->array_state, "inactive") && strcmp(a->array_state, "clear") && a->array_state[0];
    if (!running) a->state = RAID_INACTIVE;
    else if (lost(a->level, nd, ok)) a->state = RAID_FAILED;
    else if (!strcmp(a->sync_action, "recover")) a->state = RAID_REBUILDING;
    else if (!strcmp(a->sync_action, "resync") || !strcmp(a->sync_action, "reshape")) a->state = RAID_RESYNCING;
    else if (!strcmp(a->sync_action, "check") || !strcmp(a->sync_action, "repair")) a->state = RAID_CHECKING;
    else if (missing > 0) a->state = RAID_DEGRADED;
    else a->state = RAID_CLEAN;
}

static int by_slot(const void *x, const void *y)
{
    const sys_raid_member_t *a = x, *b = y;
    int sa = a->slot < 0 ? 1000 : a->slot, sb = b->slot < 0 ? 1000 : b->slot;
    return sa != sb ? sa - sb : strcmp(a->name, b->name);
}

static int read_array(const char *md, sys_raid_t *a)
{
    char rel[128], p[512];
    memset(a, 0, sizeof *a);
    snprintf(rel, sizeof rel, "/sys/block/%s/md", md);
    DIR *d = opendir(sys_path(p, sizeof p, rel));
    if (!d) return -1;
    snprintf(a->name, sizeof a->name, "%s", md);
    md_line(md, "level", a->level, sizeof a->level);
    md_line(md, "array_state", a->array_state, sizeof a->array_state);
    md_line(md, "sync_action", a->sync_action, sizeof a->sync_action);
    if (!a->sync_action[0]) snprintf(a->sync_action, sizeof a->sync_action, "idle");
    a->raid_disks = (int)md_num(md, "raid_disks", 0);
    snprintf(rel, sizeof rel, "/sys/block/%s/size", md);
    a->size = (unsigned long long)sys_read_ll(rel, 0) * 512ull;
    a->progress = -1;
    if (strcmp(a->sync_action, "idle") && strcmp(a->sync_action, "frozen")) {
        char sc[64];
        md_line(md, "sync_completed", sc, sizeof sc);
        unsigned long long done, total;
        if (sscanf(sc, "%llu / %llu", &done, &total) == 2 && total) {
            a->done = done;
            a->total = total;
            a->progress = (int)(done * 1000ull / total);
        } else {
            a->progress = 0;
        }
        a->speed_kb = md_num(md, "sync_speed", 0);
    }
    /* The members: dev-<name>/state and slot. */
    sys_raid_member_t m[SYS_RAID_MEMBERS * 2];
    int nm = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && nm < (int)(sizeof m / sizeof m[0])) {
        if (strncmp(e->d_name, "dev-", 4) || strlen(e->d_name) > 35) continue;
        sys_raid_member_t *x = &m[nm++];
        memset(x, 0, sizeof *x);
        snprintf(x->name, sizeof x->name, "%s", e->d_name + 4);
        char st[96], sl[16], r2[128];
        snprintf(r2, sizeof r2, "%.40s/state", e->d_name);
        md_line(md, r2, st, sizeof st);
        snprintf(r2, sizeof r2, "%.40s/slot", e->d_name);
        md_line(md, r2, sl, sizeof sl);
        char *end;
        long s = strtol(sl, &end, 10);
        x->slot = sl[0] && end != sl ? (int)s : -1;
        if (strstr(st, "faulty")) x->state = RAID_M_FAILED;
        else if (strstr(st, "in_sync")) x->state = RAID_M_OK;
        else if (x->slot >= 0) x->state = RAID_M_REBUILDING;
        else x->state = RAID_M_SPARE;
    }
    closedir(d);
    qsort(m, (size_t)nm, sizeof m[0], by_slot);
    /* Each slot in order, a missing one too; then the rest (spares, the
     * failed ones md took out of their slot). */
    for (int s = 0; s < a->raid_disks && a->n_members < SYS_RAID_MEMBERS; ++s) {
        int k = -1;
        for (int i = 0; i < nm && k < 0; ++i)
            if (m[i].slot == s) k = i;
        if (k >= 0) {
            a->m[a->n_members++] = m[k];
            m[k].slot = -2;                         /* taken */
        } else {
            a->m[a->n_members++] = (sys_raid_member_t){ .slot = s, .state = RAID_M_MISSING };
        }
    }
    for (int i = 0; i < nm && a->n_members < SYS_RAID_MEMBERS; ++i)
        if (m[i].slot != -2) {
            if (m[i].slot >= a->raid_disks) m[i].slot = -1;
            a->m[a->n_members++] = m[i];
        }
    judge(a);
    return 0;
}

static int md_name(const char *n)
{
    if (strncmp(n, "md", 2) || !n[2]) return 0;
    for (const char *p = n + 2; *p; ++p)
        if (*p < '0' || *p > '9') return 0;
    return 1;
}

static int by_md(const void *x, const void *y)
{
    return atoi(((const sys_raid_t *)x)->name + 2) - atoi(((const sys_raid_t *)y)->name + 2);
}

int sys_raid_list(sys_raid_t *out, int max)
{
    char p[512];
    DIR *d = opendir(sys_path(p, sizeof p, "/sys/block"));
    if (!d) return 0;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && n < max) {
        if (!md_name(e->d_name) || strlen(e->d_name) >= sizeof out->name) continue;
        sys_raid_t *a = &out[n];
        if (read_array(e->d_name, a) < 0) continue;
        /* A node opened and never set up (md's "clear"), with no member:
         * nothing to show. */
        if (!a->n_members && (!a->array_state[0] || !strcmp(a->array_state, "clear"))) continue;
        ++n;
    }
    closedir(d);
    qsort(out, (size_t)n, sizeof out[0], by_md);
    return n;
}

int sys_raid_get(const char *name, sys_raid_t *out)
{
    if (!name || !md_name(name) || strlen(name) >= sizeof out->name) return -1;
    return read_array(name, out);
}

int sys_raid_survives_without(const sys_raid_t *a, const char *name)
{
    sys_raid_t b = *a;
    for (int i = 0; i < b.n_members; ++i)
        if (b.m[i].name[0] && !strcmp(b.m[i].name, name)) b.m[i].state = RAID_M_FAILED;
    snprintf(b.sync_action, sizeof b.sync_action, "idle");
    judge(&b);
    return b.state != RAID_FAILED;
}

/* ---- the disks ---------------------------------------------------------------------- */

static const sys_disk_t *find_disk(const sys_disk_t *d, int n, const char *name)
{
    for (int i = 0; i < n; ++i)
        if (!strcmp(d[i].name, name)) return &d[i];
    return NULL;
}

int sys_raid_usable(const sys_disk_t *all, int n, const char *disk, char *why, size_t cap)
{
    const sys_disk_t *d = disk && *disk && !strchr(disk, '/') ? find_disk(all, n, disk) : NULL;
    if (!d) {
        snprintf(why, cap, "there is no disk %s", disk ? disk : "");
        return -1;
    }
    if (d->is_part) {
        snprintf(why, cap, "%s is a partition: an array is made of whole disks (%s)", disk, d->parent);
        return -1;
    }
    if (d->raid) {
        snprintf(why, cap, "%s is an array itself", disk);
        return -1;
    }
    if (d->system) {
        snprintf(why, cap, "%s holds the system", disk);
        return -1;
    }
    if (!d->size) {
        snprintf(why, cap, "%s has no medium", disk);
        return -1;
    }
    if (d->ro) {
        snprintf(why, cap, "%s is read-only", disk);
        return -1;
    }
    if (d->array[0]) {
        snprintf(why, cap, "%s is in array %s already", disk, d->array);
        return -1;
    }
    if (d->size < MIN_MEMBER) {
        snprintf(why, cap, "%s is too small for an array", disk);
        return -1;
    }
    return 0;
}

static sys_disk_t *disks_now(int *n)
{
    sys_disk_t *d = calloc(SYS_DISK_MAX, sizeof *d);
    *n = d ? sys_disk_list(d, SYS_DISK_MAX, NULL) : 0;
    return d;
}

int sys_raid_can_use(const char *disk, char *why, size_t cap)
{
    int n;
    sys_disk_t *d = disks_now(&n);
    if (!d) {
        snprintf(why, cap, "out of memory");
        return -1;
    }
    int rc = sys_raid_usable(d, n, disk, why, cap);
    free(d);
    return rc;
}

int sys_raid_loose(char names[][32], int max)
{
    int n, k = 0;
    sys_disk_t *d = disks_now(&n);
    for (int i = 0; d && i < n && k < max; ++i)
        if (!strcmp(d[i].fs, "mdraid") && !d[i].array[0]) snprintf(names[k++], 32, "%s", d[i].name);
    free(d);
    return k;
}

/* A member-to-be: no old superblock, partition table or filesystem start
 * left (mdadm --create would ask about them; automount.sh would mount an
 * old partition the kernel still lists), and its partitions dropped. */
static int clean_member(const char *mdadm, const char *disk, char *msg, size_t cap)
{
    char dp[512], out[512];
    dev_path(dp, sizeof dp, disk);
    sys_run(out, sizeof out, 30, mdadm, "--zero-superblock", dp, NULL);
    if (sys_disk_wipe(disk, 2 * MIB, msg, cap) < 0) return -1;
    sys_ops()->reread_parts(dp);
    return 0;
}

/* mdadm.conf from what runs: the arrays by UUID, so that the next
 * assembly names them as now (md0, not md127), whatever the host is
 * called by then. */
static void write_conf(const char *mdadm)
{
    char out[4096], text[4608], err[160];
    if (sys_run(out, sizeof out, 30, mdadm, "--detail", "--scan", NULL) != 0) return;
    int len = snprintf(text, sizeof text, "# Written by vigild (Storage > RAID): the arrays it made, by UUID.\n"
                                          "DEVICE partitions\nHOMEHOST <ignore>\n");
    char *save = NULL;
    for (char *l = strtok_r(out, "\n", &save); l && len > 0 && (size_t)len < sizeof text; l = strtok_r(NULL, "\n", &save))
        if (!strncmp(l, "ARRAY ", 6)) len += snprintf(text + len, sizeof text - (size_t)len, "%s\n", l);
    if (len > 0 && (size_t)len < sizeof text) sys_write(CONF, text, (size_t)len, 0644, err, sizeof err);
}

/* The first md number nothing uses. */
static int free_md(char *out, size_t cap)
{
    for (int i = 0; i < MD_MAX; ++i) {
        char name[16];
        snprintf(name, sizeof name, "md%u", (unsigned)i & 0xffu);
        sys_raid_t a;
        if (read_array(name, &a) < 0 || (!a.n_members && strcmp(a.array_state, "inactive") &&
                                         (!a.array_state[0] || !strcmp(a.array_state, "clear")))) {
            snprintf(out, cap, "%s", name);
            return 0;
        }
    }
    return -1;
}

/* ---- doing ------------------------------------------------------------------------------ */

int sys_raid_create(const char *level, const char *const *disks, int n, char *name, size_t ncap, char *msg,
                    size_t cap)
{
    msg[0] = 0;
    if (name && ncap) name[0] = 0;
    int min = sys_raid_min_disks(level);
    if (!min) {
        snprintf(msg, cap, "%s is not a level vigild makes (raid1, raid0, raid10, raid5)", level ? level : "?");
        return -1;
    }
    if (n < min || n > SYS_RAID_MEMBERS) {
        snprintf(msg, cap, "%s takes %d to %d disks, not %d", level, min, SYS_RAID_MEMBERS, n);
        return -1;
    }
    if (!strcmp(level, "raid10") && n % 2) {
        snprintf(msg, cap, "raid10 takes an even number of disks (mirrored pairs)");
        return -1;
    }
    if (sys_raid_supported(msg, cap) < 0) return -1;
    char lv[N_LEVELS][8];
    int nl = sys_raid_levels(lv, (int)N_LEVELS), ok = 0;
    for (int i = 0; i < nl; ++i) ok |= !strcmp(lv[i], level);
    if (!ok) {
        snprintf(msg, cap, "this kernel has no %s", level);
        return -1;
    }
    int nd;
    sys_disk_t *all = disks_now(&nd);
    if (!all) {
        snprintf(msg, cap, "out of memory");
        return -1;
    }
    for (int i = 0; i < n; ++i) {
        for (int k = 0; k < i; ++k)
            if (!strcmp(disks[i], disks[k])) {
                snprintf(msg, cap, "%s is named twice", disks[i]);
                free(all);
                return -1;
            }
        if (sys_raid_usable(all, nd, disks[i], msg, cap) < 0) {
            free(all);
            return -1;
        }
        char mnts[4][128];
        if (sys_disk_mounts(disks[i], mnts, 4) > 0) {
            snprintf(msg, cap, "%s is mounted (%s): unmount it first", disks[i], mnts[0]);
            free(all);
            return -1;
        }
    }
    free(all);
    char md[16];
    if (free_md(md, sizeof md) < 0) {
        snprintf(msg, cap, "no free md device");
        return -1;
    }
    load_md(level);
    char mdadm[512];
    mdadm_path(mdadm, sizeof mdadm);
    for (int i = 0; i < n; ++i)
        if (clean_member(mdadm, disks[i], msg, cap) < 0) return -1;

    char mdp[512], lvl[24], cnt[32], devs[SYS_RAID_MEMBERS][512];
    const char *argv[16 + SYS_RAID_MEMBERS];
    int a = 0;
    dev_path(mdp, sizeof mdp, md);
    snprintf(lvl, sizeof lvl, "--level=%s", level);
    snprintf(cnt, sizeof cnt, "--raid-devices=%d", n);
    argv[a++] = mdadm;
    argv[a++] = "--create";
    argv[a++] = mdp;
    /* --run: no question about what the members held (wiped above). */
    argv[a++] = "--run";
    argv[a++] = "--metadata=1.2";
    argv[a++] = lvl;
    argv[a++] = cnt;
    /* A power cut is common on a recorder: with the bitmap the resync
     * after it covers what was being written, not the whole disks. */
    if (strcmp(level, "raid0")) argv[a++] = "--bitmap=internal";
    for (int i = 0; i < n; ++i) argv[a++] = dev_path(devs[i], sizeof devs[i], disks[i]);
    argv[a] = NULL;
    char out[1024];
    int rc = sys_ops()->run(argv, NULL, MDADM_SECS, out, sizeof out);
    if (rc != 0) {
        snprintf(msg, cap, "mdadm could not make the array%s%.200s", out[0] ? ": " : "", last_line(out));
        return -1;
    }
    write_conf(mdadm);
    if (name && ncap) snprintf(name, ncap, "%s", md);
    snprintf(msg, cap, "%s made: %s of %d disks", md, level, n);
    return 0;
}

int sys_raid_add(const char *md, const char *disk, char *msg, size_t cap)
{
    msg[0] = 0;
    sys_raid_t a;
    if (sys_raid_get(md, &a) < 0) {
        snprintf(msg, cap, "there is no array %s", md ? md : "");
        return -1;
    }
    if (!strcmp(a.level, "raid0") || !strcmp(a.level, "linear")) {
        snprintf(msg, cap, "%s (%s) keeps no copy: a disk cannot be added to it", md, a.level);
        return -1;
    }
    if (a.state == RAID_INACTIVE || a.state == RAID_FAILED) {
        snprintf(msg, cap, "%s is %s: nothing to rebuild from", md, sys_raid_state_name(a.state));
        return -1;
    }
    if (sys_raid_can_use(disk, msg, cap) < 0) return -1;
    char mnts[4][128];
    if (sys_disk_mounts(disk, mnts, 4) > 0) {
        snprintf(msg, cap, "%s is mounted (%s): unmount it first", disk, mnts[0]);
        return -1;
    }
    char mdadm[512], mdp[512], dp[512], out[1024];
    mdadm_path(mdadm, sizeof mdadm);
    dev_path(mdp, sizeof mdp, md);
    if (clean_member(mdadm, disk, msg, cap) < 0) return -1;
    /* A failed member keeps its place in the list until it is taken out;
     * one that was unplugged is "detached". */
    sys_run(out, sizeof out, 30, mdadm, mdp, "--remove", "failed", NULL);
    sys_run(out, sizeof out, 30, mdadm, mdp, "--remove", "detached", NULL);
    int rc = sys_run(out, sizeof out, MDADM_SECS, mdadm, mdp, "--add", dev_path(dp, sizeof dp, disk), NULL);
    if (rc != 0) {
        snprintf(msg, cap, "mdadm could not add %s to %s%s%.200s", disk, md, out[0] ? ": " : "", last_line(out));
        return -1;
    }
    snprintf(msg, cap, a.degraded ? "%s added to %s: rebuilding onto it" : "%s added to %s as a spare", disk, md);
    return 0;
}

int sys_raid_remove(const char *md, const char *member, char *msg, size_t cap)
{
    msg[0] = 0;
    sys_raid_t a;
    if (sys_raid_get(md, &a) < 0) {
        snprintf(msg, cap, "there is no array %s", md ? md : "");
        return -1;
    }
    char mdadm[512], mdp[512], dp[512], out[1024];
    mdadm_path(mdadm, sizeof mdadm);
    dev_path(mdp, sizeof mdp, md);
    const sys_raid_member_t *m = NULL;
    for (int i = 0; member && *member && i < a.n_members; ++i)
        if (!strcmp(a.m[i].name, member)) m = &a.m[i];
    char rel[64];
    snprintf(rel, sizeof rel, "/dev/%s", m ? m->name : "");
    dev_path(dp, sizeof dp, m ? m->name : "");
    /* Gone from /dev (unplugged): mdadm knows it only as failed or detached. */
    if (!m || !m->name[0] || !sys_exists(rel)) {
        if (member && *member && !m) {
            snprintf(msg, cap, "%s is not in %s", member, md);
            return -1;
        }
        sys_run(out, sizeof out, 30, mdadm, mdp, "--remove", "failed", NULL);
        sys_run(out, sizeof out, 30, mdadm, mdp, "--remove", "detached", NULL);
        snprintf(msg, cap, "the failed and missing members of %s taken out", md);
        return 0;
    }
    if (m->state != RAID_M_FAILED && m->state != RAID_M_SPARE && !sys_raid_survives_without(&a, member)) {
        snprintf(msg, cap, "%s cannot do without %s: its data would be lost", md, member);
        return -1;
    }
    if (m->state != RAID_M_FAILED) sys_run(out, sizeof out, 30, mdadm, mdp, "--fail", dp, NULL);
    int rc = sys_run(out, sizeof out, 30, mdadm, mdp, "--remove", dp, NULL);
    if (rc != 0) {
        snprintf(msg, cap, "mdadm could not take %s out of %s%s%.200s", member, md, out[0] ? ": " : "",
                 last_line(out));
        return -1;
    }
    snprintf(msg, cap, "%s taken out of %s", member, md);
    return 0;
}

int sys_raid_delete(const char *md, char *msg, size_t cap)
{
    msg[0] = 0;
    sys_raid_t a;
    if (sys_raid_get(md, &a) < 0) {
        snprintf(msg, cap, "there is no array %s", md ? md : "");
        return -1;
    }
    char mnts[4][128];
    if (sys_disk_mounts(md, mnts, 4) > 0) {
        snprintf(msg, cap, "%s is mounted (%s): unmount it first", md, mnts[0]);
        return -1;
    }
    char mdadm[512], mdp[512], dp[512], out[1024];
    mdadm_path(mdadm, sizeof mdadm);
    dev_path(mdp, sizeof mdp, md);
    int rc = sys_run(out, sizeof out, MDADM_SECS, mdadm, "--stop", mdp, NULL);
    if (rc != 0) {
        snprintf(msg, cap, "mdadm could not stop %s%s%.200s", md, out[0] ? ": " : "", last_line(out));
        return -1;
    }
    int freed = 0;
    for (int i = 0; i < a.n_members; ++i) {
        if (!a.m[i].name[0]) continue;
        sys_run(out, sizeof out, 30, mdadm, "--zero-superblock", dev_path(dp, sizeof dp, a.m[i].name), NULL);
        ++freed;
    }
    write_conf(mdadm);
    snprintf(msg, cap, "%s deleted; %d disk%s free", md, freed, freed == 1 ? "" : "s");
    return 0;
}

/* The level an md 1.x superblock on /dev/<name> names (4 KiB in, at 72),
 * as sys_raid's levels; NULL for another one. */
static const char *sb_level(const char *name)
{
    char rel[64], p[512];
    unsigned char b[4];
    snprintf(rel, sizeof rel, "/dev/%s", name);
    int fd = open(sys_path(p, sizeof p, rel), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    ssize_t n = pread(fd, b, sizeof b, 4096 + 72);
    close(fd);
    if (n != (ssize_t)sizeof b) return NULL;
    int level = (int)(b[0] | b[1] << 8 | b[2] << 16 | (unsigned)b[3] << 24);
    return level == 1 ? "raid1" : level == 0 ? "raid0" : level == 10 ? "raid10" : level == 5 ? "raid5" : NULL;
}

int sys_raid_assemble(char *msg, size_t cap)
{
    msg[0] = 0;
    if (!have_mdadm()) {
        snprintf(msg, cap, "no mdadm");
        return -1;
    }
    /* Only the personalities the members' superblocks name: raid456
     * alone is 200 KiB of RAM and times its parity code when loaded. */
    char loose[SYS_RAID_MEMBERS * 2][32];
    int nl = sys_raid_loose(loose, SYS_RAID_MEMBERS * 2), known = 0;
    if (!sys_exists("/proc/mdstat")) load("md_mod");
    for (int i = 0; i < nl; ++i) {
        const char *lv = sb_level(loose[i]);
        if (lv) {
            load_md(lv);
            known = 1;
        }
    }
    if (!known) load_md(NULL);
    char mdadm[512], out[1024];
    mdadm_path(mdadm, sizeof mdadm);
    /* --run: an array missing a member starts degraded, so that a disk
     * that died while the recorder was off does not stop recording. */
    int rc = sys_run(out, sizeof out, MDADM_SECS, mdadm, "--assemble", "--scan", "--run", NULL);
    snprintf(msg, cap, "%.200s", out[0] ? last_line(out) : rc ? "nothing assembled" : "assembled");
    return rc == 0 ? 0 : -1;
}
