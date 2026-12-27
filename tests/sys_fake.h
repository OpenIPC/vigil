/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sys_fake.h — src/sys on a fake system, for the host tests: a temporary
 * root with whatever /etc, /sys, /proc and /dev files a test writes, and
 * a recorder in place of every command and system call (sys_ops_t).
 *
 *   fake_init()               a fresh root (sys_set_root), the recorder on
 *   fake_file(path, text)     a file under the root (directories made)
 *   fake_answer(prog, status, output)
 *                             what the next runs of `prog` answer (until
 *                             changed; default 0 and "")
 *   fake_ran(fmt...)          was a command line run (argv joined by
 *                             spaces, matched as a substring)?
 *   fake_log                  every command and call, one per line
 */
#ifndef SYS_FAKE_H
#define SYS_FAKE_H

#include <stddef.h>
#include <time.h>

extern int g_fail, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

extern char fake_root[256];
extern char fake_log[65536];

/* The last sethostname / settime / mount (data included) / umount. */
extern char   fake_hostname[256];
extern time_t fake_time;
extern char   fake_mounted[512];
extern char   fake_umounted[256];
extern int    fake_mount_errno;     /* nonzero: mount() fails with it */
extern int    fake_umount_errno;
extern int    fake_mount_errno_once; /* the next mount() only fails with it ... */
extern int    fake_mount_fail_n;     /* ... or the next n, when set */
extern char   fake_klog[4096];        /* what the kernel log holds (ops->klog) */
extern unsigned fake_link_can;       /* the speeds eth0 has (SYS_LINK_*, ops->link_speed); 10 and 100 at first */
extern int    fake_link_offer;      /* ... and the one it offers (0 all) */
extern int    fake_unreachable;     /* nonzero: no server takes a connection (ops->reach) */
/* What the last run of each program got on stdin (one buffer, the last). */
extern char   fake_stdin[8192];

void  fake_init(void);
void  fake_done(void);                  /* removes the root */
void  fake_file(const char *path, const char *text);
char *fake_read(const char *path);      /* malloc'd, NULL when missing */
int   fake_exists(const char *path);
void  fake_mkdir(const char *path);
void  fake_answer(const char *prog, int status, const char *output);
/* When `prog` next runs, directory `path` appears under the root (a
 * driver's interface coming up). */
void  fake_on_run_mkdir(const char *prog, const char *path);
/* `prog` is (not) installed (sys_have); every program is by default. */
void  fake_have(const char *prog, int there);
int   fake_ran(const char *substr);
void  fake_clear_log(void);
/* When `prog` next runs, copy the file at `path` (under the root) into
 * fake_snap: what the program found there. */
void  fake_snapshot(const char *prog, const char *path);
extern char fake_snap[4096];
/* `prog` answered by `fn` (its argv, an output buffer): the status it
 * returns, until replaced or cleared with NULL. Before fake_answer's. */
typedef int (*fake_fn)(const char *const *argv, char *out, size_t cap);
void  fake_handler(const char *prog, fake_fn fn);
/* A fake ip and arping (fake_handler): the interfaces' addresses, which
 * ip -4 addr show lists and ip addr add / del change, and the addresses
 * arping -D finds in use. fake_net_on installs it (fake_init clears it). */
void  fake_net_on(void);
void  fake_net_addr(const char *ifname, const char *cidr, const char *label);    /* NULL: the interface's */
void  fake_net_flush(const char *ifname);       /* every address gone (ifdown, a DHCP deconfig) */
int   fake_net_has(const char *ifname, const char *cidr);   /* 1, with that label: 2 */
void  fake_net_taken(const char *addr);         /* another device answers ARP for it */
int   fake_net_count(const char *ifname);
/* An IPv4 address for fake interface `ifname` (ops->ifaddr). */
void  fake_ifaddr(const char *ifname, const char *addr, const char *mask);

#endif
