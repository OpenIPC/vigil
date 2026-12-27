/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sys_fake.c — a fake system for src/sys (see sys_fake.h). */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "sys.h"
#include "sys_fake.h"

int g_fail, g_checks;
char   fake_root[256];
char   fake_log[65536];
char   fake_hostname[256];
time_t fake_time;
char   fake_mounted[512];
char   fake_umounted[256];
int    fake_mount_errno, fake_umount_errno, fake_mount_errno_once, fake_mount_fail_n;
char   fake_klog[4096];
int    fake_unreachable;

static void logf_(const char *line);

static int f_reach(const char *host, int port, int timeout_ms)
{
    (void)timeout_ms;
    char l[160];
    snprintf(l, sizeof l, "reach %s:%d", host, port);
    logf_(l);
    return fake_unreachable ? -1 : 0;
}

static int f_klog(char *buf, size_t cap)
{
    snprintf(buf, cap, "%s", fake_klog);
    return (int)strlen(buf);
}
char   fake_stdin[8192];
char   fake_snap[4096];
static char g_snap_prog[64], g_snap_path[256];

#define ANSWERS 32
static struct { char prog[64]; int status; char out[1024]; } g_ans[ANSWERS];
static struct { char prog[64]; int there; } g_have[ANSWERS];
static struct { char ifname[16], addr[16], mask[16]; } g_if[8];
static struct { char prog[64]; fake_fn fn; } g_fn[8];
static void fake_net_reset(void);

void fake_handler(const char *prog, fake_fn fn)
{
    for (int i = 0; i < 8; ++i)
        if (!g_fn[i].prog[0] || !strcmp(g_fn[i].prog, prog)) {
            snprintf(g_fn[i].prog, sizeof g_fn[i].prog, "%s", fn ? prog : "");
            g_fn[i].fn = fn;
            return;
        }
}

/* Commands come from several threads at once (vigil's workers and
 * timers): appended under a lock, or two lines landed in one place and
 * one was lost ("ntpd restarted for the new servers" failed on CI). Full,
 * it says so rather than dropping lines unseen. */
static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;

static void logf_(const char *line)
{
    pthread_mutex_lock(&g_log_mu);
    size_t n = strlen(fake_log), want = strlen(line) + 2;
    if (n + want <= sizeof fake_log) {
        snprintf(fake_log + n, sizeof fake_log - n, "%s\n", line);
    } else {
        static int said;
        if (!said++) fprintf(stderr, "sys_fake: the command log is full (%zu bytes): later commands not kept\n", n);
    }
    pthread_mutex_unlock(&g_log_mu);
}

static char g_onrun_prog[128], g_onrun_dir[256];

void fake_on_run_mkdir(const char *prog, const char *path)
{
    snprintf(g_onrun_prog, sizeof g_onrun_prog, "%s", prog);
    snprintf(g_onrun_dir, sizeof g_onrun_dir, "%s", path);
}

static int f_run(const char *const *argv, const char *input, int timeout_s, char *out, size_t cap)
{
    (void)timeout_s;
    char line[1024] = "";
    for (int i = 0; argv[i]; ++i) {
        size_t n = strlen(line);
        snprintf(line + n, sizeof line - n, "%s%s", i ? " " : "", argv[i]);
    }
    logf_(line);
    snprintf(fake_stdin, sizeof fake_stdin, "%s", input ? input : "");
    if (g_onrun_prog[0] && !strcmp(argv[0], g_onrun_prog)) {
        fake_mkdir(g_onrun_dir);
        g_onrun_prog[0] = 0;
    }
    const char *base = strrchr(argv[0], '/');
    base = base ? base + 1 : argv[0];
    if (g_snap_prog[0] && !strcmp(base, g_snap_prog)) {
        char *t = fake_read(g_snap_path);
        snprintf(fake_snap, sizeof fake_snap, "%s", t ? t : "(none)");
        free(t);
        g_snap_prog[0] = 0;
    }
    if (cap) out[0] = 0;
    for (int i = 0; i < ANSWERS; ++i)
        if (g_have[i].prog[0] && (!strcmp(g_have[i].prog, base) || !strcmp(g_have[i].prog, argv[0])) &&
            !g_have[i].there) {
            snprintf(out, cap, "%s: not found", argv[0]);
            return 127;
        }
    for (int i = 0; i < 8; ++i)
        if (g_fn[i].fn && !strcmp(g_fn[i].prog, base)) return g_fn[i].fn(argv, out, cap);
    for (int i = 0; i < ANSWERS; ++i)
        if (g_ans[i].prog[0] && (!strcmp(g_ans[i].prog, base) || !strcmp(g_ans[i].prog, argv[0]))) {
            snprintf(out, cap, "%s", g_ans[i].out);
            return g_ans[i].status;
        }
    return 0;
}

static int f_have(const char *prog)
{
    const char *base = strrchr(prog, '/');
    base = base ? base + 1 : prog;
    for (int i = 0; i < ANSWERS; ++i)
        if (g_have[i].prog[0] && (!strcmp(g_have[i].prog, base) || !strcmp(g_have[i].prog, prog)))
            return g_have[i].there;
    return 1;
}

static int f_sethostname(const char *name, size_t len)
{
    snprintf(fake_hostname, sizeof fake_hostname, "%.*s", (int)len, name);
    char l[300];
    snprintf(l, sizeof l, "sethostname %s", fake_hostname);
    logf_(l);
    return 0;
}

static int f_settime(time_t t)
{
    fake_time = t;
    char l[64];
    snprintf(l, sizeof l, "settime %lld", (long long)t);
    logf_(l);
    return 0;
}

static int f_mount(const char *src, const char *target, const char *fstype, unsigned long flags,
                   const void *data)
{
    snprintf(fake_mounted, sizeof fake_mounted, "%s %s %s %lu %s", src, target, fstype ? fstype : "-",
             flags, data ? (const char *)data : "");
    char l[600];
    snprintf(l, sizeof l, "mount %s", fake_mounted);
    logf_(l);
    if (fake_mount_errno_once) {
        errno = fake_mount_errno_once;
        if (fake_mount_fail_n > 0) --fake_mount_fail_n;
        if (!fake_mount_fail_n) fake_mount_errno_once = 0;
        return -1;
    }
    if (fake_mount_errno) {
        errno = fake_mount_errno;
        return -1;
    }
    return 0;
}

static int f_umount(const char *target, int flags)
{
    snprintf(fake_umounted, sizeof fake_umounted, "%s", target);
    char l[300];
    snprintf(l, sizeof l, "umount %s %d", target, flags);
    logf_(l);
    if (fake_umount_errno) {
        errno = fake_umount_errno;
        return -1;
    }
    return 0;
}

static int f_reread(const char *dev)
{
    char l[300];
    snprintf(l, sizeof l, "reread %s", dev);
    logf_(l);
    return 0;
}

static int f_ifaddr(const char *ifname, char *addr, char *mask, size_t cap)
{
    addr[0] = mask[0] = 0;
    for (int i = 0; i < 8; ++i)
        if (!strcmp(g_if[i].ifname, ifname)) {
            snprintf(addr, cap, "%s", g_if[i].addr);
            snprintf(mask, cap, "%s", g_if[i].mask);
            return 0;
        }
    return -1;
}

unsigned fake_link_can;
int      fake_link_offer;

static int f_link_speed(const char *ifname, int want, unsigned *can)
{
    if (can) *can = fake_link_can;
    if (want < 0) return fake_link_offer;
    unsigned bit = want == 10 ? SYS_LINK_10 : want == 100 ? SYS_LINK_100 : want ? SYS_LINK_1000 : 0;
    if ((fake_link_can & bit) != bit) return -1;
    if (want != fake_link_offer) {
        char l[64];
        snprintf(l, sizeof l, "link %s %d", ifname, want);
        logf_(l);
    }
    return fake_link_offer = want;
}

void fake_ifaddr(const char *ifname, const char *addr, const char *mask)
{
    for (int i = 0; i < 8; ++i)
        if (!g_if[i].ifname[0] || !strcmp(g_if[i].ifname, ifname)) {
            snprintf(g_if[i].ifname, sizeof g_if[i].ifname, "%s", ifname);
            snprintf(g_if[i].addr, sizeof g_if[i].addr, "%s", addr);
            snprintf(g_if[i].mask, sizeof g_if[i].mask, "%s", mask);
            return;
        }
}

void fake_init(void)
{
    if (fake_root[0]) fake_done();
    snprintf(fake_root, sizeof fake_root, "/tmp/vigil-sys-XXXXXX");
    if (!mkdtemp(fake_root)) {
        perror("mkdtemp");
        exit(1);
    }
    sys_set_root(fake_root);
    static const sys_ops_t ops = { .run = f_run, .have = f_have, .sethostname = f_sethostname,
                                   .settime = f_settime, .mount = f_mount, .umount = f_umount,
                                   .reread_parts = f_reread, .ifaddr = f_ifaddr, .klog = f_klog,
                                   .reach = f_reach, .link_speed = f_link_speed };
    fake_link_can = SYS_LINK_10 | SYS_LINK_100;
    fake_link_offer = 0;
    sys_set_ops(&ops);
    memset(g_ans, 0, sizeof g_ans);
    memset(g_have, 0, sizeof g_have);
    memset(g_if, 0, sizeof g_if);
    memset(g_fn, 0, sizeof g_fn);
    fake_net_reset();
    fake_log[0] = fake_hostname[0] = fake_mounted[0] = fake_umounted[0] = fake_stdin[0] = 0;
    fake_time = 0;
    fake_mount_errno = fake_umount_errno = fake_mount_errno_once = fake_mount_fail_n = 0;
    fake_klog[0] = 0;
    fake_unreachable = 0;
}

void fake_done(void)
{
    char cmd[300];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", fake_root);
    if (fake_root[0] && system(cmd)) {}
    fake_root[0] = 0;
}

void fake_mkdir(const char *path)
{
    char p[512];
    snprintf(p, sizeof p, "%s%s", fake_root, path);
    for (char *s = p + strlen(fake_root) + 1; *s; ++s)
        if (*s == '/') {
            *s = 0;
            mkdir(p, 0755);
            *s = '/';
        }
    mkdir(p, 0755);
}

void fake_file(const char *path, const char *text)
{
    char dir[512];
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash && slash != dir) {
        *slash = 0;
        fake_mkdir(dir);
    }
    char p[512];
    snprintf(p, sizeof p, "%s%s", fake_root, path);
    FILE *f = fopen(p, "wb");
    if (!f) {
        perror(p);
        return;
    }
    fputs(text, f);
    fclose(f);
}

char *fake_read(const char *path)
{
    char p[512];
    snprintf(p, sizeof p, "%s%s", fake_root, path);
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    char *b = calloc(1, 1 << 16);
    size_t n = b ? fread(b, 1, (1 << 16) - 1, f) : 0;
    (void)n;
    fclose(f);
    return b;
}

int fake_exists(const char *path)
{
    char p[512];
    struct stat st;
    snprintf(p, sizeof p, "%s%s", fake_root, path);
    return lstat(p, &st) == 0;
}

void fake_answer(const char *prog, int status, const char *output)
{
    for (int i = 0; i < ANSWERS; ++i)
        if (!g_ans[i].prog[0] || !strcmp(g_ans[i].prog, prog)) {
            snprintf(g_ans[i].prog, sizeof g_ans[i].prog, "%s", prog);
            g_ans[i].status = status;
            snprintf(g_ans[i].out, sizeof g_ans[i].out, "%s", output ? output : "");
            return;
        }
}

void fake_have(const char *prog, int there)
{
    for (int i = 0; i < ANSWERS; ++i)
        if (!g_have[i].prog[0] || !strcmp(g_have[i].prog, prog)) {
            snprintf(g_have[i].prog, sizeof g_have[i].prog, "%s", prog);
            g_have[i].there = there;
            return;
        }
}

void fake_snapshot(const char *prog, const char *path)
{
    snprintf(g_snap_prog, sizeof g_snap_prog, "%s", prog);
    snprintf(g_snap_path, sizeof g_snap_path, "%s", path);
    fake_snap[0] = 0;
}

int fake_ran(const char *substr)
{
    pthread_mutex_lock(&g_log_mu);
    int r = strstr(fake_log, substr) != NULL;
    pthread_mutex_unlock(&g_log_mu);
    return r;
}

void fake_clear_log(void)
{
    pthread_mutex_lock(&g_log_mu);
    fake_log[0] = 0;
    pthread_mutex_unlock(&g_log_mu);
}

/* ---- a fake ip and arping ---------------------------------------------------------- */

#include <pthread.h>

#define NET_FAKE_MAX 32
static pthread_mutex_t g_net_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { char ifname[16], cidr[24], label[16]; } g_net[NET_FAKE_MAX];
static char g_taken[16][16];

static void fake_net_reset(void)
{
    pthread_mutex_lock(&g_net_lock);
    memset(g_net, 0, sizeof g_net);
    memset(g_taken, 0, sizeof g_taken);
    pthread_mutex_unlock(&g_net_lock);
}

static void net_put(const char *ifname, const char *cidr, const char *label)
{
    for (int i = 0; i < NET_FAKE_MAX; ++i)
        if (!g_net[i].ifname[0]) {
            snprintf(g_net[i].ifname, sizeof g_net[i].ifname, "%s", ifname);
            snprintf(g_net[i].cidr, sizeof g_net[i].cidr, "%s", cidr);
            snprintf(g_net[i].label, sizeof g_net[i].label, "%s", label && *label ? label : ifname);
            return;
        }
}

/* ip -4 addr show [dev X], ip addr add CIDR brd + dev X [label L], ip addr del CIDR dev X */
static int f_ip(const char *const *argv, char *out, size_t cap)
{
    int n = 0;
    while (argv[n]) ++n;
    const char *dev = NULL, *label = NULL;
    for (int i = 1; i + 1 < n; ++i) {
        if (!strcmp(argv[i], "dev")) dev = argv[i + 1];
        if (!strcmp(argv[i], "label")) label = argv[i + 1];
    }
    pthread_mutex_lock(&g_net_lock);
    int rc = 0;
    size_t len = 0;
    if (n >= 3 && !strcmp(argv[1], "-4") && !strcmp(argv[2], "addr")) {
        const char *ifs[8];
        int ni = 0;
        for (int i = 0; i < NET_FAKE_MAX; ++i) {
            if (!g_net[i].ifname[0] || (dev && strcmp(dev, g_net[i].ifname))) continue;
            int seen = 0;
            for (int k = 0; k < ni; ++k) seen |= !strcmp(ifs[k], g_net[i].ifname);
            if (!seen && ni < 8) ifs[ni++] = g_net[i].ifname;
        }
        if (dev && !ni) {
            char p[64];
            snprintf(p, sizeof p, "/sys/class/net/%s", dev);
            if (!fake_exists(p)) {
                snprintf(out, cap, "Device \"%s\" does not exist.", dev);
                pthread_mutex_unlock(&g_net_lock);
                return 1;
            }
        }
        for (int k = 0; k < ni; ++k) {
            len += (size_t)snprintf(out + len, len < cap ? cap - len : 0,
                                    "%d: %s: <BROADCAST,MULTICAST,UP,LOWER_UP> mtu 1500 qdisc pfifo_fast qlen 1000\n",
                                    k + 2, ifs[k]);
            char first_net[24] = "";
            for (int i = 0; i < NET_FAKE_MAX; ++i) {
                if (strcmp(g_net[i].ifname, ifs[k])) continue;
                char net[24];
                snprintf(net, sizeof net, "%s", g_net[i].cidr);
                *strrchr(net, '.') = 0;         /* close enough for a /24 */
                int sec = first_net[0] && !strcmp(first_net, net);
                if (!first_net[0]) snprintf(first_net, sizeof first_net, "%s", net);
                len += (size_t)snprintf(out + len, len < cap ? cap - len : 0,
                                        "    inet %s brd %s.255 scope global %s%s\n", g_net[i].cidr, net,
                                        sec ? "secondary " : "", g_net[i].label);
            }
        }
    } else if (n >= 4 && !strcmp(argv[1], "addr") && (!strcmp(argv[2], "add") || !strcmp(argv[2], "del")) && dev) {
        int found = -1;
        for (int i = 0; i < NET_FAKE_MAX; ++i)
            if (!strcmp(g_net[i].ifname, dev) && !strcmp(g_net[i].cidr, argv[3])) found = i;
        if (!strcmp(argv[2], "add")) {
            if (found >= 0) {
                snprintf(out, cap, "RTNETLINK answers: File exists");
                rc = 2;
            } else {
                net_put(dev, argv[3], label);
            }
        } else if (found < 0) {
            snprintf(out, cap, "RTNETLINK answers: Cannot assign requested address");
            rc = 2;
        } else {
            memset(&g_net[found], 0, sizeof g_net[found]);
        }
    }
    pthread_mutex_unlock(&g_net_lock);
    return rc;
}

/* arping -D ... ADDR: 1 when it is taken */
static int f_arping(const char *const *argv, char *out, size_t cap)
{
    (void)cap;
    out[0] = 0;
    int n = 0;
    while (argv[n]) ++n;
    pthread_mutex_lock(&g_net_lock);
    int taken = 0;
    for (int i = 0; i < 16 && n; ++i) taken |= !strcmp(g_taken[i], argv[n - 1]);
    pthread_mutex_unlock(&g_net_lock);
    return taken;
}

void fake_net_on(void)
{
    fake_handler("ip", f_ip);
    fake_handler("arping", f_arping);
}

void fake_net_addr(const char *ifname, const char *cidr, const char *label)
{
    pthread_mutex_lock(&g_net_lock);
    net_put(ifname, cidr, label);
    pthread_mutex_unlock(&g_net_lock);
}

void fake_net_flush(const char *ifname)
{
    pthread_mutex_lock(&g_net_lock);
    for (int i = 0; i < NET_FAKE_MAX; ++i)
        if (!strcmp(g_net[i].ifname, ifname)) memset(&g_net[i], 0, sizeof g_net[i]);
    pthread_mutex_unlock(&g_net_lock);
}

int fake_net_has(const char *ifname, const char *cidr)
{
    int r = 0;
    pthread_mutex_lock(&g_net_lock);
    for (int i = 0; i < NET_FAKE_MAX; ++i)
        if (!strcmp(g_net[i].ifname, ifname) && !strcmp(g_net[i].cidr, cidr))
            r = strcmp(g_net[i].label, ifname) ? 2 : 1;
    pthread_mutex_unlock(&g_net_lock);
    return r;
}

int fake_net_count(const char *ifname)
{
    int r = 0;
    pthread_mutex_lock(&g_net_lock);
    for (int i = 0; i < NET_FAKE_MAX; ++i) r += !strcmp(g_net[i].ifname, ifname);
    pthread_mutex_unlock(&g_net_lock);
    return r;
}

void fake_net_taken(const char *addr)
{
    pthread_mutex_lock(&g_net_lock);
    for (int i = 0; i < 16; ++i)
        if (!g_taken[i][0]) {
            snprintf(g_taken[i], sizeof g_taken[i], "%s", addr);
            break;
        }
    pthread_mutex_unlock(&g_net_lock);
}

/* ---- no platform: the core's channels are never started here ----------------------- */

#include "hal.h"
#include "hal_capture.h"
#include "hal_decoder.h"
#include "hal_display.h"

static const hal_caps_t g_caps = { .name = "test" };
const hal_caps_t *hal_caps(void) { return &g_caps; }
const hal_mem_budget_t *hal_mem_budget(void) { return NULL; }
int  hal_dec_open(int ch, vg_codec_t c, const vg_stream_info_t *si) { (void)ch; (void)c; (void)si; return -1; }
int  hal_dec_send(int ch, const vg_au_t *au) { (void)ch; (void)au; return -1; }
void hal_dec_catch_up(int ch, int on) { (void)ch; (void)on; }
void hal_dec_reset(int ch) { (void)ch; }
void hal_dec_close(int ch) { (void)ch; }
int  hal_display_set_tile(int ch, const vg_rect_t *r) { (void)ch; (void)r; return 0; }
int  hal_display_settling(int ch) { (void)ch; return 0; }
void hal_display_clear_tile(int ch) { (void)ch; }
void hal_display_set_aspect(int ch, unsigned w, unsigned h, vg_aspect_t how) { (void)ch; (void)w; (void)h; (void)how; }
int  hal_cap_start(int in, int ch, hal_cap_cb cb, void *user) { (void)in; (void)ch; (void)cb; (void)user; return -1; }
int  hal_cap_signal(int in) { (void)in; return 0; }
void hal_cap_stop(int in) { (void)in; }
int  hal_cap_sub_start(int in, hal_cap_cb cb, void *user) { (void)in; (void)cb; (void)user; return -1; }
void hal_cap_sub_stop(int in) { (void)in; }
int  hal_cap_force_idr(int in, int sub) { (void)in; (void)sub; return -1; }
void hal_cap_status(int in, hal_cap_status_t *st) { (void)in; *st = (hal_cap_status_t){ 0 }; }
