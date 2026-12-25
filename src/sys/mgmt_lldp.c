/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mgmt_lldp.c — LLDP announcements and neighbours (mgmt_lldp.h). */
#define _GNU_SOURCE
#include "mgmt_lldp.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <net/if.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#include <linux/if_packet.h>

#include "config.h"
#include "secret.h"
#include "log.h"
#include "sys.h"
#include "sys_net.h"
#include "vg_thread.h"

#ifndef VIGIL_VERSION
#define VIGIL_VERSION "dev"
#endif

#define TICK_MS      500
#define LOOK_MS      10000          /* the interfaces looked at again */

typedef struct {
    char     ifname[32];
    int      fd;                    /* -1: closed */
    int      ifindex;
    uint8_t  mac[6];
    uint32_t ipv4;
    char     sysname[64];
    long long next_ms;              /* the next frame, monotonic */
    long long last_sent;            /* the wall clock */
    char     error[96];
    int      seen;                  /* still wanted at the last look */
} port_t;

typedef struct {
    int       used;
    char      ifname[32];
    lldp_neighbor_t n;
    long long expires_ms;           /* monotonic */
    long long first_seen;           /* wall clock */
} nb_t;

static pthread_mutex_t L = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_thr;
static int g_up, g_stop;

/* The thread's own. */
static port_t g_port[MGMT_LLDP_IFS];
static config_lldp_t g_cfg;

/* What mgmt_lldp_status reads, under L. */
static mgmt_lldp_status_t g_pub;
static nb_t g_nb[MGMT_LLDP_NEIGHBORS];

static long long mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ---- the interfaces ---------------------------------------------------------------------- */

static int listed(const char *list, const char *name)
{
    size_t n = strlen(name);
    for (const char *p = list; *p;) {
        p += strspn(p, ", ");
        size_t k = strcspn(p, ", ");
        if (k == n && !strncmp(p, name, n)) return 1;
        p += k;
    }
    return 0;
}

static int sysfs_has(const char *ifname, const char *leaf)
{
    char p[128];
    snprintf(p, sizeof p, "/sys/class/net/%.31s/%s", ifname, leaf);
    return sys_exists(p);
}

/* A wired Ethernet interface that is up: type 1 (ARPHRD_ETHER), neither
 * Wi-Fi, a bridge (its ports are announced on) nor a VLAN (its port is), carrier. */
static int wired_up(const char *ifname)
{
    char p[128], b[32];
    snprintf(p, sizeof p, "/sys/class/net/%.31s/type", ifname);
    if (sys_read_ll(p, -1) != 1 || !strcmp(ifname, "lo") || net_vlan_id(ifname, NULL, 0)) return 0;
    if (sysfs_has(ifname, "wireless") || sysfs_has(ifname, "phy80211") || sysfs_has(ifname, "bridge")) return 0;
    snprintf(p, sizeof p, "/sys/class/net/%.31s/operstate", ifname);
    if (!sys_read_line(p, b, sizeof b)) return 0;
    if (!strcmp(b, "up")) return 1;
    snprintf(p, sizeof p, "/sys/class/net/%.31s/carrier", ifname);
    return !strcmp(b, "unknown") && sys_read_ll(p, 0) == 1;
}

/* The interfaces wanted now, into names (at most MGMT_LLDP_IFS). */
static int wanted(char names[][32])
{
    char dir[256];
    DIR *d = opendir(sys_path(dir, sizeof dir, "/sys/class/net"));
    int n = 0;
    struct dirent *e;
    while (d && (e = readdir(d)) != NULL && n < MGMT_LLDP_IFS) {
        if (e->d_name[0] == '.' || strlen(e->d_name) >= 32) continue;
        if (g_cfg.interfaces[0] ? !listed(g_cfg.interfaces, e->d_name) : !wired_up(e->d_name)) continue;
        snprintf(names[n++], 32, "%.31s", e->d_name);
    }
    if (d) closedir(d);
    return n;
}

static int read_mac(const char *ifname, uint8_t mac[6])
{
    char p[128], b[32];
    unsigned m[6];
    snprintf(p, sizeof p, "/sys/class/net/%.31s/address", ifname);
    if (!sys_read_line(p, b, sizeof b) ||
        sscanf(b, "%x:%x:%x:%x:%x:%x", &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != 6)
        return -1;
    for (int i = 0; i < 6; ++i) mac[i] = (uint8_t)m[i];
    return 0;
}

static uint32_t read_ipv4(const char *ifname)
{
    char a[64] = "", m[64] = "";
    struct in_addr in;
    if (!sys_ops()->ifaddr || sys_ops()->ifaddr(ifname, a, m, sizeof a) < 0 || !a[0]) return 0;
    return inet_pton(AF_INET, a, &in) == 1 ? in.s_addr : 0;
}

static void port_open(port_t *p)
{
    p->error[0] = 0;
    p->ifindex = (int)if_nametoindex(p->ifname);
    if (!p->ifindex) {
        snprintf(p->error, sizeof p->error, "no such interface");
        return;
    }
    if (read_mac(p->ifname, p->mac) < 0) {
        snprintf(p->error, sizeof p->error, "its MAC address cannot be read");
        return;
    }
    int fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, htons(LLDP_ETHERTYPE));
    if (fd < 0) {
        snprintf(p->error, sizeof p->error, "%s", errno == EPERM || errno == EACCES
                 ? "raw sockets need root" : strerror(errno));
        return;
    }
    struct sockaddr_ll sll;
    memset(&sll, 0, sizeof sll);
    sll.sll_family = AF_PACKET;
    sll.sll_protocol = htons(LLDP_ETHERTYPE);
    sll.sll_ifindex = p->ifindex;
    struct packet_mreq mr;
    memset(&mr, 0, sizeof mr);
    mr.mr_ifindex = p->ifindex;
    mr.mr_type = PACKET_MR_MULTICAST;
    mr.mr_alen = 6;
    memcpy(mr.mr_address, lldp_mcast, 6);
    /* The three groups lldp_parse takes (nearest bridge -0E, non-TPMR
     * bridge -03, customer bridge -00): a NIC that filters multicast
     * passes only the ones joined. */
    int joined = bind(fd, (struct sockaddr *)&sll, sizeof sll) == 0 &&
                 setsockopt(fd, SOL_PACKET, PACKET_ADD_MEMBERSHIP, &mr, sizeof mr) == 0;
    for (int g = 0; joined && g < 2; ++g) {
        mr.mr_address[5] = g ? 0x00 : 0x03;
        setsockopt(fd, SOL_PACKET, PACKET_ADD_MEMBERSHIP, &mr, sizeof mr);  /* best effort */
    }
    if (!joined) {
        snprintf(p->error, sizeof p->error, "%s", strerror(errno));
        close(fd);
        return;
    }
    p->fd = fd;
    p->next_ms = 0;
}

static void port_send(port_t *p, unsigned ttl)
{
    lldp_local_t l;
    memset(&l, 0, sizeof l);
    memcpy(l.mac, p->mac, 6);
    snprintf(l.ifname, sizeof l.ifname, "%s", p->ifname);
    snprintf(l.sysname, sizeof l.sysname, "%s", p->sysname);
    struct utsname u;
    if (uname(&u) == 0) snprintf(l.sysdesc, sizeof l.sysdesc, "vigil %.24s NVR, Linux %.40s %.16s", VIGIL_VERSION,
                                 u.release, u.machine);
    else snprintf(l.sysdesc, sizeof l.sysdesc, "vigil %s NVR", VIGIL_VERSION);
    l.ipv4 = p->ipv4;
    l.ifindex = (uint32_t)p->ifindex;
    l.ttl = ttl;
    uint8_t f[LLDP_FRAME_MAX];
    size_t n = lldp_build(&l, f, sizeof f);
    struct sockaddr_ll to;
    memset(&to, 0, sizeof to);
    to.sll_family = AF_PACKET;
    to.sll_protocol = htons(LLDP_ETHERTYPE);
    to.sll_ifindex = p->ifindex;
    to.sll_halen = 6;
    memcpy(to.sll_addr, lldp_mcast, 6);
    if (n && sendto(p->fd, f, n, 0, (struct sockaddr *)&to, sizeof to) == (ssize_t)n) {
        p->error[0] = 0;
        p->last_sent = time(NULL);
    } else {
        snprintf(p->error, sizeof p->error, "send: %s", n ? strerror(errno) : "the frame does not fit");
    }
}

static void forget_neighbors(const char *ifname)
{
    pthread_mutex_lock(&L);
    for (int i = 0; i < MGMT_LLDP_NEIGHBORS; ++i)
        if (g_nb[i].used && !strcmp(g_nb[i].ifname, ifname)) g_nb[i].used = 0;
    pthread_mutex_unlock(&L);
}

/* Its socket closed and its neighbours forgotten, the port kept for
 * look() to open again: an interface gone down (its socket's error) or
 * made anew under the same name (another index). */
static void port_drop(port_t *p, const char *why)
{
    if (p->fd >= 0) close(p->fd);
    p->fd = -1;
    forget_neighbors(p->ifname);
    snprintf(p->error, sizeof p->error, "%s", why);
}

/* Closed, after the shutdown frame when it was sending. */
static void port_close(port_t *p, int bye)
{
    if (p->fd >= 0) {
        if (bye) port_send(p, 0);
        close(p->fd);
    }
    forget_neighbors(p->ifname);
    memset(p, 0, sizeof *p);
    p->fd = -1;
}

static void look(void)
{
    char names[MGMT_LLDP_IFS][32];
    int n = g_cfg.enabled ? wanted(names) : 0;
    for (int i = 0; i < MGMT_LLDP_IFS; ++i) g_port[i].seen = 0;
    for (int k = 0; k < n; ++k) {
        port_t *p = NULL, *free_p = NULL;
        for (int i = 0; i < MGMT_LLDP_IFS; ++i) {
            if (g_port[i].ifname[0] && !strcmp(g_port[i].ifname, names[k])) p = &g_port[i];
            else if (!g_port[i].ifname[0] && !free_p) free_p = &g_port[i];
        }
        if (!p && free_p) {
            p = free_p;
            snprintf(p->ifname, sizeof p->ifname, "%s", names[k]);
            p->fd = -1;
            vg_log("lldp: announcing on %s", p->ifname);
        }
        if (!p) continue;
        p->seen = 1;
        if (p->fd >= 0 && (int)if_nametoindex(p->ifname) != p->ifindex) {
            vg_log("lldp: %s is another interface now; opened again", p->ifname);
            port_drop(p, "made anew");
        }
        if (p->fd < 0) port_open(p);
        /* A new address or host name goes out at once, not at the next
         * interval: the switch shows where the recorder is now. */
        char host[64] = "";
        gethostname(host, sizeof host - 1);
        uint32_t ip = read_ipv4(p->ifname);
        if (ip != p->ipv4 || strcmp(host, p->sysname)) {
            p->ipv4 = ip;
            snprintf(p->sysname, sizeof p->sysname, "%s", host);
            p->next_ms = 0;
        }
    }
    for (int i = 0; i < MGMT_LLDP_IFS; ++i)
        if (g_port[i].ifname[0] && !g_port[i].seen) {
            vg_log("lldp: no longer on %s", g_port[i].ifname);
            port_close(&g_port[i], 1);
        }
}

/* ---- the neighbours ----------------------------------------------------------------------- */

static void heard(const port_t *p, const uint8_t *f, size_t len, long long now)
{
    lldp_neighbor_t n;
    if (lldp_parse(f, len, &n) < 0 || !memcmp(n.src, p->mac, 6)) return;
    pthread_mutex_lock(&L);
    nb_t *slot = NULL, *free_s = NULL, *oldest = NULL;
    for (int i = 0; i < MGMT_LLDP_NEIGHBORS; ++i) {
        nb_t *b = &g_nb[i];
        if (!b->used) {
            if (!free_s) free_s = b;
            continue;
        }
        if (!strcmp(b->ifname, p->ifname) && !strcmp(b->n.chassis, n.chassis) && !strcmp(b->n.port, n.port)) slot = b;
        if (!oldest || b->expires_ms < oldest->expires_ms) oldest = b;
    }
    if (!n.ttl) {
        if (slot) slot->used = 0;                       /* its shutdown frame */
    } else {
        int fresh = !slot;
        if (!slot) slot = free_s ? free_s : oldest;
        if (fresh) {
            memset(slot, 0, sizeof *slot);
            slot->first_seen = time(NULL);
            vg_log("lldp: %s: neighbour %s, port %s", p->ifname, n.sysname[0] ? n.sysname : n.chassis, n.port);
        }
        slot->used = 1;
        snprintf(slot->ifname, sizeof slot->ifname, "%s", p->ifname);
        slot->n = n;
        slot->expires_ms = now + (long long)n.ttl * 1000;
    }
    pthread_mutex_unlock(&L);
}

static void publish(long long now)
{
    pthread_mutex_lock(&L);
    memset(&g_pub, 0, sizeof g_pub);
    g_pub.enabled = g_cfg.enabled;
    for (int i = 0; i < MGMT_LLDP_IFS; ++i) {
        const port_t *p = &g_port[i];
        if (!p->ifname[0]) continue;
        mgmt_lldp_if_t *o = &g_pub.ifs[g_pub.n_ifs++];
        snprintf(o->ifname, sizeof o->ifname, "%.31s", p->ifname);
        o->sending = p->fd >= 0 && !p->error[0];
        o->last_sent = p->last_sent;
        snprintf(o->error, sizeof o->error, "%s", p->error);
    }
    for (int i = 0; i < MGMT_LLDP_NEIGHBORS; ++i) {
        nb_t *b = &g_nb[i];
        if (b->used && b->expires_ms <= now) b->used = 0;
        if (!b->used) continue;
        mgmt_lldp_neighbor_t *o = &g_pub.neighbor[g_pub.n_neighbors++];
        snprintf(o->ifname, sizeof o->ifname, "%s", b->ifname);
        o->n = b->n;
        o->expires_in = (int)((b->expires_ms - now + 999) / 1000);
        o->first_seen = b->first_seen;
    }
    pthread_mutex_unlock(&L);
}

/* `arg`: its copy of the configuration, allocated before it starts. */
static void *thread_main(void *arg)
{
    vg_thread_name("lldp");
    vigil_config_t *c = arg;
    for (int i = 0; i < MGMT_LLDP_IFS; ++i) g_port[i].fd = -1;
    unsigned gen = 0;
    int have_gen = 0;
    long long looked = 0;
    while (1) {
        pthread_mutex_lock(&L);
        int stop = g_stop;
        pthread_mutex_unlock(&L);
        if (stop) break;
        long long now = mono_ms();
        unsigned g = config_generation();
        if (!have_gen || g != gen) {
            gen = config_get(c);
            have_gen = 1;
            int was = g_cfg.enabled;
            int iv = g_cfg.interval;
            g_cfg = c->lldp;
            if (was != g_cfg.enabled) vg_log("lldp: %s", g_cfg.enabled ? "on" : "off");
            if (iv != g_cfg.interval)
                for (int i = 0; i < MGMT_LLDP_IFS; ++i) g_port[i].next_ms = 0;
            looked = 0;
        }
        if (!looked || now - looked >= LOOK_MS) {
            look();
            looked = now;
        }
        int iv = g_cfg.interval >= 5 ? g_cfg.interval : 30;
        struct pollfd pf[MGMT_LLDP_IFS];
        port_t *of[MGMT_LLDP_IFS];
        int np = 0;
        for (int i = 0; i < MGMT_LLDP_IFS; ++i) {
            port_t *p = &g_port[i];
            if (p->fd < 0) continue;
            if (now >= p->next_ms) {
                port_send(p, (unsigned)(iv * 4 > 65535 ? 65535 : iv * 4));
                p->next_ms = now + (long long)iv * 1000;
            }
            pf[np].fd = p->fd;
            pf[np].events = POLLIN;
            of[np++] = p;
        }
        publish(now);
        if (!np) {
            usleep(TICK_MS * 1000);
            continue;
        }
        if (poll(pf, (nfds_t)np, TICK_MS) <= 0) continue;
        for (int k = 0; k < np; ++k) {
            /* The interface down or gone: its socket errors for good (and
             * poll returns at once each time). Closed; look() opens it
             * again when the interface is there. */
            if (pf[k].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                port_drop(of[k], "the interface went down");
                continue;
            }
            if (!(pf[k].revents & POLLIN)) continue;
            uint8_t f[LLDP_FRAME_MAX + 32];
            struct sockaddr_ll from;
            socklen_t fl;
            for (int burst = 0; burst < 16; ++burst) {
                fl = sizeof from;
                ssize_t r = recvfrom(pf[k].fd, f, sizeof f, 0, (struct sockaddr *)&from, &fl);
                if (r <= 0) break;
                if (from.sll_pkttype == PACKET_OUTGOING) continue;
                heard(of[k], f, (size_t)r, mono_ms());
            }
        }
    }
    for (int i = 0; i < MGMT_LLDP_IFS; ++i)
        if (g_port[i].ifname[0]) port_close(&g_port[i], 1);
    secret_wipe(c, sizeof *c);           /* its copy held every password and token */
    free(c);
    return NULL;
}

void mgmt_lldp_status(mgmt_lldp_status_t *out)
{
    pthread_mutex_lock(&L);
    *out = g_pub;
    pthread_mutex_unlock(&L);
}

int mgmt_lldp_init(void)
{
    pthread_mutex_lock(&L);
    if (g_up) {
        pthread_mutex_unlock(&L);
        return 0;
    }
    g_stop = 0;
    memset(&g_pub, 0, sizeof g_pub);
    memset(g_nb, 0, sizeof g_nb);
    memset(&g_cfg, 0, sizeof g_cfg);
    pthread_mutex_unlock(&L);
    /* What it needs before it runs: a failure is said here, not lost in it. */
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return -1;
    if (pthread_create(&g_thr, NULL, thread_main, c) != 0) {
        free(c);
        return -1;
    }
    pthread_mutex_lock(&L);
    g_up = 1;
    pthread_mutex_unlock(&L);
    return 0;
}

void mgmt_lldp_shutdown(void)
{
    pthread_mutex_lock(&L);
    if (!g_up) {
        pthread_mutex_unlock(&L);
        return;
    }
    g_stop = 1;
    pthread_mutex_unlock(&L);
    pthread_join(g_thr, NULL);
    pthread_mutex_lock(&L);
    g_up = 0;
    memset(&g_pub, 0, sizeof g_pub);
    memset(g_nb, 0, sizeof g_nb);
    pthread_mutex_unlock(&L);
}
