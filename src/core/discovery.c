/* SPDX-License-Identifier: GPL-3.0-or-later */
/* discovery.c — the device table, the scanner and the jobs (see
 * discovery.h). */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>

#include "cJSON.h"
#include "config.h"
#include "discovery.h"
#include "hls.h"
#include "hik_proto.h"
#include "netip_ctl.h"
#include "vg_qos.h"
#include "log.h"
#include "schema.h"
#include "secret.h"
#include "source.h"
#include "vg_random.h"
#include "vg_thread.h"

#define IFACE_MAX   16
#define ROUNDS      3                /* searches per scan, a second apart */
#define REPROBE_S   10               /* look for a device at its new address this long */
#define NETIP_SET_S 3                /* wait for the broadcast set's answer */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static disc_device_t   g_dev[DISC_MAX];
static int             g_ndev;
static disc_job_t      g_job;
static pthread_t       g_thread;
static int             g_thread_up;
static volatile int    g_stop;
static int             g_max_ch = CHANNEL_MAX;
/* Hikvision's own (SADP: its RTSP by channel, ISAPI) before ONVIF, which
 * its devices answer too. */
static unsigned        g_prefer[DISC_NPROTO] = { DISC_NETIP, DISC_DHIP, DISC_ONVIF, DISC_SADP };
static disc_scan_opts_t g_last;      /* the last scan's interfaces, targets and ports */
static unsigned        g_gen;        /* the table's generation: moves with every change */
static unsigned        g_scan;       /* the id of the last scan job */

static time_t mono(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

static long long mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void wipe(void *p, size_t n)
{
    volatile unsigned char *w = p;
    while (n--) *w++ = 0;
}

/* This recorder's own servers answer our searches too, and those answers
 * are not a camera found: the ONVIF server by its WS-Discovery endpoint,
 * the NETIP server by the serial and TCP port its search answer gives.
 * Under g_lock. */
static char g_self_uuid[64];
static char g_self_sn[48];
static int  g_self_port;

void disc_set_self(const char *uuid)
{
    pthread_mutex_lock(&g_lock);
    snprintf(g_self_uuid, sizeof g_self_uuid, "%s", uuid ? uuid : "");
    pthread_mutex_unlock(&g_lock);
}

void disc_set_self_netip(const char *serial, int port)
{
    pthread_mutex_lock(&g_lock);
    snprintf(g_self_sn, sizeof g_self_sn, "%s", serial ? serial : "");
    g_self_port = port;
    pthread_mutex_unlock(&g_lock);
}

static int is_self(const disc_device_t *d)
{
    pthread_mutex_lock(&g_lock);
    int self = (g_self_uuid[0] && d->uuid[0] && !strcmp(g_self_uuid, d->uuid)) ||
               (g_self_sn[0] && (d->protos & DISC_NETIP) && !strcmp(d->serial, g_self_sn) &&
                d->netip_port == g_self_port);
    pthread_mutex_unlock(&g_lock);
    return self;
}

void disc_set_max_channels(int n)
{
    if (n > 0) g_max_ch = n < CHANNEL_MAX ? n : CHANNEL_MAX;
}

int disc_set_prefer(const char *list)
{
    unsigned order[DISC_NPROTO] = { 0 }, seen = 0;
    int k = 0;
    /* The order vigil had by default before SADP went last: read as the
     * default it is now (a file kept it written out). */
    if (!strcmp(list, "netip,sadp,onvif,dhip")) list = "netip,dhip,onvif,sadp";
    for (const char *p = list; *p && k < DISC_NPROTO; ) {
        while (*p == ',' || *p == ' ' || *p == '>') ++p;
        size_t n = strcspn(p, ", >");
        if (!n) break;
        char w[12];
        if (n >= sizeof w) return -1;
        memcpy(w, p, n);
        w[n] = 0;
        unsigned b = disc_proto_bits(w);
        if (!b || (b & (b - 1))) return -1;
        if (!(seen & b)) order[k++] = b;
        seen |= b;
        p += n;
    }
    /* What the list leaves out comes after, in the default order (SADP
     * last: what answers it but another protocol too is that one's). */
    static const unsigned dflt[DISC_NPROTO] = { DISC_NETIP, DISC_DHIP, DISC_ONVIF, DISC_SADP };
    for (int i = 0; i < DISC_NPROTO && k < DISC_NPROTO; ++i)
        if (!(seen & dflt[i])) order[k++] = dflt[i];
    pthread_mutex_lock(&g_lock);
    memcpy(g_prefer, order, sizeof g_prefer);
    disc_set_order(order);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

/* ---- the table ------------------------------------------------------------------- */

static void expire(void)
{
    time_t now = mono();
    int k = 0;
    for (int i = 0; i < g_ndev; ++i)
        if (now - g_dev[i].seen <= DISC_TTL) g_dev[k++] = g_dev[i];
    if (k != g_ndev) ++g_gen;
    g_ndev = k;
}

/* Each answer as it comes: the screen and the API see a device the
 * moment it is heard, not when the scan ends. */
static void table_add(const disc_device_t *in)
{
    pthread_mutex_lock(&g_lock);
    if (disc_table_add(g_dev, &g_ndev, DISC_MAX, in)) ++g_gen;
    pthread_mutex_unlock(&g_lock);
}

unsigned disc_generation(void)
{
    pthread_mutex_lock(&g_lock);
    expire();
    unsigned g = g_gen;
    pthread_mutex_unlock(&g_lock);
    return g;
}

unsigned disc_last_scan(void)
{
    pthread_mutex_lock(&g_lock);
    unsigned id = g_scan;
    pthread_mutex_unlock(&g_lock);
    return id;
}

static int cmp_ip(const void *a, const void *b)
{
    uint32_t x = 0, y = 0;
    disc_ip_parse(((const disc_device_t *)a)->ip, &x);
    disc_ip_parse(((const disc_device_t *)b)->ip, &y);
    return x < y ? -1 : x > y;
}

static void job_locked(disc_job_t *out)
{
    *out = g_job;
    out->found = 0;
    if (g_job.kind == DISC_JOB_SCAN)
        for (int i = 0; i < g_ndev; ++i) out->found += g_dev[i].scan == g_job.id;
}

int disc_devices_job(disc_device_t *out, int max, disc_job_t *job)
{
    pthread_mutex_lock(&g_lock);
    expire();
    int n = g_ndev < max ? g_ndev : max;
    memcpy(out, g_dev, (size_t)n * sizeof *out);
    if (job) job_locked(job);
    pthread_mutex_unlock(&g_lock);
    if (n > 1) qsort(out, (size_t)n, sizeof *out, cmp_ip);
    return n;
}

int disc_devices(disc_device_t *out, int max) { return disc_devices_job(out, max, NULL); }

void disc_clear(void)
{
    pthread_mutex_lock(&g_lock);
    g_ndev = 0;
    ++g_gen;
    pthread_mutex_unlock(&g_lock);
}

/* A device by MAC or address (copied out). */
int disc_xaddr_of(const char *ip, char *out, size_t cap)
{
    int found = 0;
    if (cap) out[0] = 0;
    if (!ip || !*ip) return -1;
    pthread_mutex_lock(&g_lock);
    expire();
    for (int i = 0; i < g_ndev && !found; ++i)
        if (!strcmp(g_dev[i].ip, ip) && g_dev[i].xaddr[0]) {
            snprintf(out, cap, "%s", g_dev[i].xaddr);
            found = 1;
        }
    pthread_mutex_unlock(&g_lock);
    return found ? 0 : -1;
}

static int table_find(const char *key, disc_device_t *out)
{
    char mac[18];
    int is_mac = disc_mac_norm(key, mac, sizeof mac) == 0;
    int found = 0;
    pthread_mutex_lock(&g_lock);
    expire();
    for (int i = 0; i < g_ndev && !found; ++i)
        if (is_mac ? !strcmp(g_dev[i].mac, mac) : !strcmp(g_dev[i].ip, key)) {
            *out = g_dev[i];
            found = 1;
        }
    pthread_mutex_unlock(&g_lock);
    return found;
}

static void device_key(const disc_device_t *d, char *out, size_t cap)
{
    snprintf(out, cap, "%s", d->mac[0] ? d->mac : d->ip);
}

/* The channel a camera at `ip` is on (on its device channel `dev_ch`;
 * -1: any of them), or 0 */
static int channel_of(const vigil_config_t *c, const char *ip, int dev_ch)
{
    for (int i = 0; i < c->n_cameras; ++i) {
        char host[128];
        snprintf(host, sizeof host, "%s", c->cameras[i].addr.host);
        if (host[0] && !strcmp(host, ip) && (dev_ch < 0 || c->cameras[i].addr.channel == dev_ch)) return i + 1;
    }
    return 0;
}

int disc_device_channel(const disc_device_t *d)
{
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return 0;
    config_get(c);
    int ch = d->ip[0] ? channel_of(c, d->ip, -1) : 0;
    free(c);
    return ch;
}

/* ---- jobs ------------------------------------------------------------------------- */

static void job_msg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void job_msg(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    pthread_mutex_lock(&g_lock);
    vsnprintf(g_job.msg, sizeof g_job.msg, fmt, ap);
    pthread_mutex_unlock(&g_lock);
    va_end(ap);
}

static void job_progress(int pct)
{
    pthread_mutex_lock(&g_lock);
    g_job.progress = pct < 0 ? 0 : pct > 100 ? 100 : pct;
    pthread_mutex_unlock(&g_lock);
}

static time_t g_auth_fail[DISC_AUTH_FAILS];   /* ring of refusal times */
static int    g_auth_i;

int disc_auth_wait(void)
{
    time_t now = mono();
    pthread_mutex_lock(&g_lock);
    time_t oldest = g_auth_fail[g_auth_i];
    pthread_mutex_unlock(&g_lock);
    return oldest && now - oldest < DISC_AUTH_WINDOW ? (int)(DISC_AUTH_WINDOW - (now - oldest)) : 0;
}

static void job_result(int i, const disc_result_t *r)
{
    pthread_mutex_lock(&g_lock);
    if (r->done && r->rc == DISC_EAUTH && (i >= g_job.n || g_job.r[i].rc != DISC_EAUTH || !g_job.r[i].done)) {
        time_t now = mono();
        g_auth_fail[g_auth_i] = now ? now : 1;
        g_auth_i = (g_auth_i + 1) % DISC_AUTH_FAILS;
    }
    if (i >= 0 && i < DISC_JOB_MAX) {
        g_job.r[i] = *r;
        if (g_job.n < i + 1) g_job.n = i + 1;
    }
    pthread_mutex_unlock(&g_lock);
}

static void job_result_get(int i, disc_result_t *r)
{
    pthread_mutex_lock(&g_lock);
    if (i >= 0 && i < DISC_JOB_MAX) *r = g_job.r[i];
    else memset(r, 0, sizeof *r);
    pthread_mutex_unlock(&g_lock);
}

void disc_job_get(disc_job_t *out)
{
    pthread_mutex_lock(&g_lock);
    job_locked(out);
    pthread_mutex_unlock(&g_lock);
}

typedef struct {
    disc_job_kind_t  kind;
    disc_scan_opts_t scan;
    disc_ip_item_t   items[DISC_JOB_MAX];
    int              n;
    char             start[16], mask[16], gw[16];
    char             user[CAM_USER_MAX], pass[CAM_PASS_MAX], name[32];
    char             key[24];
    int              channel, dry_run, replace;
    unsigned         proto;
    disc_manual_t    manual;        /* TEST, and ASSIGN with is_manual */
    char             newpw[CAM_PASS_MAX];   /* PASSWORD */
    int              is_manual;
    int              is_edit, keep; /* ASSIGN: channel's camera edited; keep: its URLs */
} job_args_t;

static void *job_main(void *arg);

static int job_start(job_args_t *a)
{
    pthread_mutex_lock(&g_lock);
    if (g_job.running) {
        pthread_mutex_unlock(&g_lock);
        wipe(a, sizeof *a);
        free(a);
        errno = EBUSY;
        return -1;
    }
    int up = g_thread_up;
    g_thread_up = 0;
    pthread_mutex_unlock(&g_lock);
    if (up) pthread_join(g_thread, NULL);       /* the last one, finished */

    pthread_mutex_lock(&g_lock);
    unsigned id = g_job.id + 1;
    memset(&g_job, 0, sizeof g_job);
    g_job.id = id;
    g_job.kind = a->kind;
    g_job.running = 1;
    g_job.dry_run = a->dry_run;
    g_stop = 0;
    if (a->kind == DISC_JOB_SCAN) {
        g_scan = id;
        ++g_gen;                     /* every device "not heard by it" until it answers */
    }
    if (pthread_create(&g_thread, NULL, job_main, a) != 0) {
        g_job.running = 0;
        snprintf(g_job.msg, sizeof g_job.msg, "cannot start a thread");
        pthread_mutex_unlock(&g_lock);
        wipe(a, sizeof *a);
        free(a);
        errno = EAGAIN;
        return -1;
    }
    g_thread_up = 1;
    pthread_mutex_unlock(&g_lock);
    return (int)id;
}

int disc_scan_stop(void)
{
    pthread_mutex_lock(&g_lock);
    int id = g_job.running && g_job.kind == DISC_JOB_SCAN ? (int)g_job.id : -1;
    if (id > 0) g_stop = 1;
    pthread_mutex_unlock(&g_lock);
    return id;
}

void disc_shutdown(void)
{
    g_stop = 1;
    pthread_mutex_lock(&g_lock);
    int up = g_thread_up;
    g_thread_up = 0;
    pthread_mutex_unlock(&g_lock);
    if (up) pthread_join(g_thread, NULL);
}

/* ---- interfaces and sockets ------------------------------------------------------- */

typedef struct {
    char     name[IF_NAMESIZE];
    unsigned index;
    uint32_t addr, mask, bcast;      /* host order */
} iface_t;

static int in_list(const char *list, const char *name)
{
    size_t nl = strlen(name);
    for (const char *p = list; *p; ) {
        while (*p == ',' || *p == ' ') ++p;
        size_t n = strcspn(p, ", ");
        if (n == nl && !strncmp(p, name, n)) return 1;
        p += n;
    }
    return 0;
}

static int ifaces(const char *want, iface_t *out, int max)
{
    struct ifaddrs *ifa, *i;
    if (getifaddrs(&ifa) < 0) return 0;
    int n = 0;
    for (i = ifa; i && n < max; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !(i->ifa_flags & IFF_UP) ||
            (i->ifa_flags & IFF_LOOPBACK) || !i->ifa_netmask)
            continue;
        if (want && *want && !in_list(want, i->ifa_name)) continue;
        iface_t *f = &out[n];
        snprintf(f->name, sizeof f->name, "%s", i->ifa_name);
        f->index = if_nametoindex(i->ifa_name);
        f->addr = ntohl(((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr);
        f->mask = ntohl(((struct sockaddr_in *)i->ifa_netmask)->sin_addr.s_addr);
        f->bcast = (i->ifa_flags & IFF_BROADCAST) ? (f->addr & f->mask) | ~f->mask : 0;
        ++n;
    }
    freeifaddrs(ifa);
    return n;
}

static int udp_socket(int port)
{
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
    setsockopt(fd, IPPROTO_IP, IP_PKTINFO, &one, sizeof one);
    qos_mark(fd, QOS_MANAGEMENT, 0);    /* the searches: short-lived, not tracked */
    if (port) setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        if (!port) {
            close(fd);
            return -1;
        }
        /* The port is taken (another tool, a second vigild): replies sent
         * to the broadcast address are missed; those sent back to the
         * asker still arrive. */
        a.sin_port = 0;
        if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0) {
            close(fd);
            return -1;
        }
    }
    return fd;
}

/* Join SADP's group on every interface picked: its answers go there. */
static void sadp_join(int fd, const iface_t *f, int nf)
{
    struct ip_mreq m;
    if (inet_pton(AF_INET, HIK_SADP_GROUP, &m.imr_multiaddr) != 1) return;
    for (int i = 0; i < nf; ++i) {
        m.imr_interface.s_addr = htonl(f[i].addr);
        setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof m);
    }
}

/* Send out of interface `ifindex` (0: by the routing table). */
static void send_to(int fd, const void *buf, size_t len, uint32_t ip, int port, const iface_t *f)
{
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port),
                              .sin_addr.s_addr = htonl(ip) };
    if ((ip >> 28) == 14 && f) {             /* multicast: out of this interface */
        struct in_addr ia = { .s_addr = htonl(f->addr) };
        setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &ia, sizeof ia);
        unsigned char ttl = 1;
        setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
    }
    char cbuf[CMSG_SPACE(sizeof(struct in_pktinfo))];
    struct iovec iov = { .iov_base = (void *)buf, .iov_len = len };
    struct msghdr m = { .msg_name = &to, .msg_namelen = sizeof to, .msg_iov = &iov, .msg_iovlen = 1 };
    if (f && ip == 0xffffffffu) {
        /* 255.255.255.255 leaves by the default route unless told which
         * interface: IP_PKTINFO does that without privileges. */
        memset(cbuf, 0, sizeof cbuf);
        m.msg_control = cbuf;
        m.msg_controllen = sizeof cbuf;
        struct cmsghdr *c = CMSG_FIRSTHDR(&m);
        c->cmsg_level = IPPROTO_IP;
        c->cmsg_type = IP_PKTINFO;
        c->cmsg_len = CMSG_LEN(sizeof(struct in_pktinfo));
        struct in_pktinfo pi = { .ipi_ifindex = (int)f->index, .ipi_spec_dst.s_addr = htonl(f->addr) };
        memcpy(CMSG_DATA(c), &pi, sizeof pi);
    }
    sendmsg(fd, &m, MSG_NOSIGNAL);
}

/* One datagram; its sender and the interface it came in on. */
static ssize_t recv_from(int fd, void *buf, size_t cap, uint32_t *from, char *ifname, size_t ifcap)
{
    struct sockaddr_in a;
    char cbuf[CMSG_SPACE(sizeof(struct in_pktinfo))];
    struct iovec iov = { .iov_base = buf, .iov_len = cap };
    struct msghdr m = { .msg_name = &a, .msg_namelen = sizeof a, .msg_iov = &iov, .msg_iovlen = 1,
                        .msg_control = cbuf, .msg_controllen = sizeof cbuf };
    ssize_t n = recvmsg(fd, &m, MSG_DONTWAIT);
    if (n < 0) return -1;
    *from = ntohl(a.sin_addr.s_addr);
    if (ifcap) ifname[0] = 0;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
        if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO) {
            struct in_pktinfo pi;
            memcpy(&pi, CMSG_DATA(c), sizeof pi);
            char nm[IF_NAMESIZE];
            if (if_indextoname((unsigned)pi.ipi_ifindex, nm)) snprintf(ifname, ifcap, "%s", nm);
        }
    return n;
}

/* ---- scanning --------------------------------------------------------------------- */

typedef struct {
    int fd[DISC_NPROTO];             /* netip, onvif, dhip, sadp: the DISC_* bits' order */
    unsigned protos;
    iface_t f[IFACE_MAX];
    int nf;
    uint32_t targets[32];
    int nt;
    int broadcast;
    int port[DISC_NPROTO];
    char msgid[64];
    char uuid[40];                   /* SADP's inquiry id */
    unsigned scan;                   /* the scan job's id; 0: another job listens */
} scanner_t;

static void scanner_close(scanner_t *s)
{
    for (int i = 0; i < DISC_NPROTO; ++i)
        if (s->fd[i] >= 0) close(s->fd[i]);
}

static int scanner_open(scanner_t *s, const disc_scan_opts_t *o)
{
    memset(s, 0, sizeof *s);
    s->protos = o->protos ? o->protos : DISC_ALL;
    s->broadcast = !o->no_broadcast;
    s->nf = ifaces(o->ifaces, s->f, IFACE_MAX);
    static const int std[DISC_NPROTO] = { DISC_NETIP_UDP, DISC_ONVIF_UDP, DISC_DHIP_UDP, HIK_SADP_UDP };
    for (int i = 0; i < DISC_NPROTO; ++i) s->port[i] = o->port[i] > 0 && o->port[i] < 65536 ? o->port[i] : std[i];
    for (const char *p = o->targets; *p && s->nt < 32; ) {
        while (*p == ',' || *p == ' ') ++p;
        size_t n = strcspn(p, ", ");
        char h[16];
        uint32_t v;
        if (n && n < sizeof h) {
            memcpy(h, p, n);
            h[n] = 0;
            if (disc_ip_parse(h, &v) == 0) s->targets[s->nt++] = v;
        }
        p += n;
    }
    /* NETIP devices answer to the broadcast address on 34569, so that is
     * where the NETIP socket listens; asking only unicast targets, the
     * answers come back to the asker, and a port of its own keeps them
     * from another program listening on 34569. */
    s->fd[0] = s->protos & DISC_NETIP ? udp_socket(s->broadcast ? DISC_NETIP_UDP : 0) : -1;
    s->fd[1] = s->protos & DISC_ONVIF ? udp_socket(0) : -1;
    s->fd[2] = s->protos & DISC_DHIP ? udp_socket(0) : -1;
    /* SADP devices answer to the group on 37020, not to the asker, even
     * when asked by unicast: the socket listens there, in the group, for
     * a search of targets only too. */
    s->fd[3] = s->protos & DISC_SADP ? udp_socket(HIK_SADP_UDP) : -1;
    if (s->fd[3] >= 0) sadp_join(s->fd[3], s->f, s->nf);
    unsigned char rb[8];
    vg_random(rb, sizeof rb, VG_RAND_WEAK);     /* a search's message id: only has to differ */
    snprintf(s->msgid, sizeof s->msgid, "uuid:%02x%02x%02x%02x-%02x%02x-4%01x%02x-8000-%012llx",
             rb[0], rb[1], rb[2], rb[3], rb[4], rb[5], rb[6] & 15, rb[7], (unsigned long long)mono_ms() & 0xffffffffffffULL);
    snprintf(s->uuid, sizeof s->uuid, "%02X%02X%02X%02X-%02X%02X-4%01X%02X-8%03X-%012llX", rb[0], rb[1], rb[2], rb[3],
             rb[4], rb[5], rb[6] & 15, rb[7], (unsigned)(mono_ms() & 0xfff),
             (unsigned long long)mono_ms() & 0xffffffffffffULL);
    return (s->fd[0] >= 0 || s->fd[1] >= 0 || s->fd[2] >= 0 || s->fd[3] >= 0) ? 0 : -1;
}

/* One round of searches, to everything (or, `only` != 0, to that address). */
static void scanner_send(scanner_t *s, uint32_t only)
{
    uint8_t xm[32], dh[128];
    char ov[1024], hk[256];
    size_t xl = disc_netip_search(xm, sizeof xm), dl = disc_dhip_search(dh, sizeof dh);
    size_t ol = disc_onvif_probe(ov, sizeof ov, s->msgid), hl = hik_sadp_probe(hk, sizeof hk, s->uuid);
    const void *pkt[DISC_NPROTO] = { xm, ov, dh, hk };
    size_t len[DISC_NPROTO] = { xl, ol, dl, hl };
    uint32_t group[DISC_NPROTO] = { 0, 0, 0, 0 };
    struct in_addr g;
    if (inet_pton(AF_INET, DISC_ONVIF_GROUP, &g) == 1) group[1] = ntohl(g.s_addr);
    if (inet_pton(AF_INET, DISC_DHIP_GROUP, &g) == 1) group[2] = ntohl(g.s_addr);
    if (inet_pton(AF_INET, HIK_SADP_GROUP, &g) == 1) group[3] = ntohl(g.s_addr);
    for (int p = 0; p < DISC_NPROTO; ++p) {
        if (s->fd[p] < 0 || !len[p]) continue;
        if (only) {
            send_to(s->fd[p], pkt[p], len[p], only, s->port[p], NULL);
            continue;
        }
        for (int t = 0; t < s->nt; ++t) send_to(s->fd[p], pkt[p], len[p], s->targets[t], s->port[p], NULL);
        if (!s->broadcast) continue;
        for (int i = 0; i < s->nf; ++i) {
            const iface_t *f = &s->f[i];
            if (group[p]) send_to(s->fd[p], pkt[p], len[p], group[p], s->port[p], f);
            /* ONVIF is multicast only; NETIP, DHIP and SADP also by broadcast. */
            if (p == 1) continue;
            if (f->bcast) send_to(s->fd[p], pkt[p], len[p], f->bcast, s->port[p], f);
            send_to(s->fd[p], pkt[p], len[p], 0xffffffffu, s->port[p], f);
        }
    }
}

/* Read what has arrived for up to `ms`; each device heard goes into the
 * table (and to `heard`, if given: called with each parsed device). */
static void scanner_listen(scanner_t *s, int ms, void (*heard)(const disc_device_t *, void *), void *u)
{
    long long end = mono_ms() + ms;
    static uint8_t buf[16384];                /* the job thread's only; replies are < 8 KiB */
    for (;;) {
        long long left = end - mono_ms();
        if (left <= 0 || g_stop) return;
        struct pollfd pf[DISC_NPROTO];
        int map[DISC_NPROTO], n = 0;
        for (int i = 0; i < DISC_NPROTO; ++i)
            if (s->fd[i] >= 0) {
                pf[n] = (struct pollfd){ .fd = s->fd[i], .events = POLLIN };
                map[n++] = i;
            }
        if (poll(pf, (nfds_t)n, (int)(left > 200 ? 200 : left)) <= 0) continue;
        for (int k = 0; k < n; ++k) {
            if (!(pf[k].revents & POLLIN)) continue;
            for (int burst = 0; burst < 32; ++burst) {
                uint32_t from;
                char ifn[IF_NAMESIZE];
                ssize_t r = recv_from(s->fd[map[k]], buf, sizeof buf - 1, &from, ifn, sizeof ifn);
                if (r <= 0) break;
                buf[r] = 0;
                disc_device_t d;
                int ok = map[k] == 0 ? disc_netip_parse(buf, (size_t)r, &d)
                       : map[k] == 1 ? disc_onvif_parse((const char *)buf, (size_t)r, &d)
                       : map[k] == 2 ? disc_dhip_parse(buf, (size_t)r, &d)
                                     : hik_sadp_parse((const char *)buf, (size_t)r, &d);
                if (ok < 0 || is_self(&d)) continue;
                /* A reply from a unicast target (or through NAT) gives the
                 * address that answered; devices on another subnet still
                 * report their own. */
                d.seen = mono();
                d.scan = s->scan;
                snprintf(d.iface, sizeof d.iface, "%s", ifn);
                (void)from;
                table_add(&d);
                if (heard) heard(&d, u);
            }
        }
    }
}

static void run_scan(const job_args_t *a)
{
    scanner_t s;
    int secs = a->scan.seconds > 0 ? a->scan.seconds : 3;
    if (secs > DISC_SECS_MAX) secs = DISC_SECS_MAX;
    pthread_mutex_lock(&g_lock);
    g_last = a->scan;
    pthread_mutex_unlock(&g_lock);
    if (scanner_open(&s, &a->scan) < 0) {
        job_msg("cannot open a UDP socket");
        return;
    }
    if (!s.nf && !s.nt) {
        scanner_close(&s);
        job_msg("no interface to search on");
        return;
    }
    pthread_mutex_lock(&g_lock);
    s.scan = g_job.id;
    pthread_mutex_unlock(&g_lock);
    job_msg("searching");
    long long t0 = mono_ms(), total = secs * 1000LL;
    for (int round = 0; round < ROUNDS && round < secs && !g_stop; ++round) {
        scanner_send(&s, 0);
        /* In quarters: the progress moves while the results come in. */
        for (int q = 0; q < 4 && !g_stop; ++q) {
            scanner_listen(&s, 250, NULL, NULL);
            job_progress((int)((mono_ms() - t0) * 100 / total));
        }
    }
    while (!g_stop && mono_ms() - t0 < total) {
        scanner_listen(&s, 250, NULL, NULL);
        job_progress((int)((mono_ms() - t0) * 100 / total));
    }
    scanner_close(&s);
    int stopped = g_stop;
    disc_device_t *list = malloc(DISC_MAX * sizeof *list);
    int n = list ? disc_devices(list, DISC_MAX) : 0;
    free(list);
    job_msg("%d device%s%s", n, n == 1 ? "" : "s", stopped ? ", stopped" : "");
}

/* ---- address changes ---------------------------------------------------------------- */

/* Does `ip` look taken: our own address, a device or camera we know, or
 * something that answers ARP (on-link) or ping? */
typedef struct {
    iface_t f[IFACE_MAX];
    int nf;
    vigil_config_t *cfg;
    disc_device_t *dev;
    int ndev;
} used_ctx_t;

static int arp_complete(const char *ip)
{
    FILE *f = fopen("/proc/net/arp", "r");
    if (!f) return 0;
    char line[256];
    int hit = 0;
    if (!fgets(line, sizeof line, f)) {
        fclose(f);
        return 0;
    }
    while (!hit && fgets(line, sizeof line, f)) {
        char a[32];
        unsigned type, flags;
        if (sscanf(line, "%31s 0x%x 0x%x", a, &type, &flags) == 3 && !strcmp(a, ip) && (flags & 2)) hit = 1;
    }
    fclose(f);
    return hit;
}

/* Ping (an ICMP datagram socket, where the kernel allows it) and an ARP
 * look, together within ~400 ms. */
static int probe_alive(const char *ip)
{
    struct sockaddr_in a = { .sin_family = AF_INET };
    if (inet_pton(AF_INET, ip, &a.sin_addr) != 1) return 0;
    if (arp_complete(ip)) return 1;
    /* A datagram to the discard port makes the kernel resolve the address
     * if it is on-link; the ARP table then says whether anyone answered. */
    int u = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (u >= 0) {
        a.sin_port = htons(9);
        sendto(u, "", 0, MSG_DONTWAIT, (struct sockaddr *)&a, sizeof a);
    }
    int alive = 0;
    int ic = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, IPPROTO_ICMP);
    if (ic >= 0) {
        unsigned char echo[16] = { 8, 0, 0, 0, 0, 0, 0, 1, 'v', 'i', 'g', 'i', 'l' };
        a.sin_port = 0;
        if (sendto(ic, echo, sizeof echo, MSG_DONTWAIT, (struct sockaddr *)&a, sizeof a) > 0) {
            struct pollfd pf = { .fd = ic, .events = POLLIN };
            if (poll(&pf, 1, 400) == 1) {
                unsigned char r[64];
                ssize_t n = recv(ic, r, sizeof r, MSG_DONTWAIT);
                alive = n >= 8 && r[0] == 0;
            }
        }
        close(ic);
    } else {
        usleep(400 * 1000);
    }
    if (u >= 0) close(u);
    return alive || arp_complete(ip);
}

static int ip_used(const char *ip, void *u)
{
    used_ctx_t *c = u;
    uint32_t v;
    if (disc_ip_parse(ip, &v) < 0) return 1;
    for (int i = 0; i < c->nf; ++i)
        if (c->f[i].addr == v) return 1;
    for (int i = 0; i < c->ndev; ++i)
        if (!strcmp(c->dev[i].ip, ip)) return 1;
    if (c->cfg && channel_of(c->cfg, ip, -1)) return 1;
    /* The loopback network always answers; no camera lives there but a
     * test's. */
    if (v >> 24 == 127) return 0;
    return probe_alive(ip);
}

int disc_plan(const char *start, const char *mask, int n, int (*used)(const char *ip, void *u), void *u,
              char out[][16])
{
    uint32_t s, m;
    if (disc_ip_parse(start, &s) < 0 || disc_mask_prefix(mask) < 1 || disc_ip_parse(mask, &m) < 0) return 0;
    uint32_t net = s & m, bcast = net | ~m;
    int k = 0;
    for (uint32_t ip = s; k < n && ip > net && ip < bcast && !g_stop; ++ip) {
        char t[16];
        disc_ip_str(ip, t, sizeof t);
        if (used && used(t, u)) continue;
        snprintf(out[k++], 16, "%s", t);
    }
    return k;
}

/* NETIP's broadcast set: no TCP, works across subnets. */
static disc_rc_t netip_udp_set(const disc_device_t *d, const char *ip, const char *mask, const char *gw,
                               const char *user, const char *pass, char *err, size_t errcap)
{
    uint8_t pkt[2048];
    size_t len = disc_netip_set(pkt, sizeof pkt, d, ip, mask, gw, user, pass);
    if (!len) {
        snprintf(err, errcap, d->mac[0] ? "bad address" : "no MAC to address the device by");
        return d->mac[0] ? DISC_EINVAL : DISC_EUNSUPPORTED;
    }
    scanner_t s;
    disc_scan_opts_t o;
    pthread_mutex_lock(&g_lock);
    o = g_last;
    pthread_mutex_unlock(&g_lock);
    o.protos = DISC_NETIP;
    if (scanner_open(&s, &o) < 0 || s.fd[0] < 0) {
        wipe(pkt, sizeof pkt);
        scanner_close(&s);
        snprintf(err, errcap, "cannot open a UDP socket");
        return DISC_EUNREACHABLE;
    }
    /* Once to each place the device can hear it from: a second copy would
     * apply the change twice (XM devices restart their network for each).
     * 255.255.255.255 reaches it whatever its subnet; a device asked by
     * unicast in the scan (a routed subnet, a test) is told by unicast. */
    uint32_t dev;
    int unicast = !s.broadcast;
    for (int t = 0; t < s.nt; ++t) unicast |= disc_ip_parse(d->ip, &dev) == 0 && s.targets[t] == dev;
    if (unicast && disc_ip_parse(d->ip, &dev) == 0) send_to(s.fd[0], pkt, len, dev, s.port[0], NULL);
    for (int i = 0; i < s.nf && s.broadcast && !unicast; ++i)
        if (!d->iface[0] || !strcmp(d->iface, s.f[i].name)) send_to(s.fd[0], pkt, len, 0xffffffffu, s.port[0], &s.f[i]);
    wipe(pkt, sizeof pkt);
    long long end = mono_ms() + NETIP_SET_S * 1000;
    int ret = -1;
    uint8_t buf[2048];
    while (ret < 0 && mono_ms() < end && !g_stop) {
        struct pollfd pf = { .fd = s.fd[0], .events = POLLIN };
        if (poll(&pf, 1, 200) != 1) continue;
        uint32_t from;
        char ifn[IF_NAMESIZE];
        ssize_t r;
        while (ret < 0 && (r = recv_from(s.fd[0], buf, sizeof buf, &from, ifn, sizeof ifn)) > 0)
            ret = disc_netip_set_reply(buf, (size_t)r);
    }
    scanner_close(&s);
    if (ret < 0) {
        snprintf(err, errcap, "no answer to the broadcast set");
        return DISC_ETIMEOUT;
    }
    if (ret == 100) {
        err[0] = 0;
        return DISC_OK;
    }
    snprintf(err, errcap, "refused (Ret %d)", ret);
    return ret == 203 || ret == 205 || ret == 206 ? DISC_EAUTH : DISC_EPROTO;
}

static disc_rc_t set_ip_proto(const disc_device_t *d, unsigned proto, const char *ip, const char *mask,
                              const char *gw, const char *user, const char *pass, char *err, size_t errcap)
{
    if (proto == DISC_NETIP) {
        disc_rc_t rc = netip_udp_set(d, ip, mask, gw, user, pass, err, errcap);
        if (rc != DISC_ETIMEOUT && rc != DISC_EUNSUPPORTED) return rc;
        /* Not every firmware answers the broadcast set: log in instead. */
        return disc_netip_tcp_set_ip(d, ip, mask, gw, user, pass, err, errcap);
    }
    if (proto == DISC_DHIP) return disc_dahua_set_ip(d, ip, mask, gw, user, pass, err, errcap);
    if (proto == DISC_ONVIF) return disc_onvif_set_ip(d, ip, mask, gw, user, pass, err, errcap);
    snprintf(err, errcap, "unsupported");
    return DISC_EUNSUPPORTED;
}

typedef struct {
    const char *mac, *ip;
    int strict;                     /* another device answers there: only its MAC says it is this one */
    int found;
} reprobe_t;

static void reprobe_heard(const disc_device_t *d, void *u)
{
    reprobe_t *r = u;
    int known = r->mac[0] && d->mac[0];
    if (!strcmp(d->ip, r->ip) && (known ? !strcmp(d->mac, r->mac) : !r->strict)) r->found = 1;
}

/* Look for the device at its new address: unicast searches there and
 * broadcast ones (NETIP answers by broadcast), for up to REPROBE_S. */
static int reprobe(const disc_device_t *d, const char *new_ip, int strict)
{
    scanner_t s;
    disc_scan_opts_t o;
    pthread_mutex_lock(&g_lock);
    o = g_last;
    pthread_mutex_unlock(&g_lock);
    o.protos = d->protos ? d->protos : DISC_ALL;
    uint32_t nip;
    if (disc_ip_parse(new_ip, &nip) < 0 || scanner_open(&s, &o) < 0) return 0;
    reprobe_t r = { .mac = d->mac, .ip = new_ip, .strict = strict };
    for (int t = 0; t < REPROBE_S && !r.found && !g_stop; ++t) {
        scanner_send(&s, nip);
        if (t % 3 == 0) scanner_send(&s, 0);
        scanner_listen(&s, 1000, reprobe_heard, &r);
    }
    scanner_close(&s);
    return r.found;
}

/* The protocols to try for `d`, in preference order. */
static int proto_order(const disc_device_t *d, unsigned only, unsigned out[DISC_NPROTO])
{
    unsigned pref[DISC_NPROTO];
    pthread_mutex_lock(&g_lock);
    memcpy(pref, g_prefer, sizeof pref);
    pthread_mutex_unlock(&g_lock);
    int n = 0;
    for (int i = 0; i < DISC_NPROTO; ++i)
        if ((d->protos & pref[i]) && (!only || only == pref[i])) out[n++] = pref[i];
    return n;
}

static void run_ip(job_args_t *a)
{
    int n = a->n;
    used_ctx_t *uc = calloc(1, sizeof *uc);
    disc_device_t *devs = calloc((size_t)n, sizeof *devs);
    if (!uc || !devs) {
        job_msg("out of memory");
        goto out;
    }
    uc->nf = ifaces("", uc->f, IFACE_MAX);
    uc->cfg = malloc(sizeof *uc->cfg);
    uc->dev = malloc(DISC_MAX * sizeof *uc->dev);
    if (uc->cfg) config_get(uc->cfg);
    if (uc->dev) uc->ndev = disc_devices(uc->dev, DISC_MAX);

    /* Every item: its device, its address (given, or planned). */
    job_msg(a->dry_run ? "planning" : "checking addresses");
    int need = 0;
    for (int i = 0; i < n; ++i) {
        disc_result_t r = { 0 };
        snprintf(r.key, sizeof r.key, "%s", a->items[i].key);
        if (!table_find(a->items[i].key, &devs[i])) {
            r.rc = DISC_EINVAL;
            r.done = 1;
            snprintf(r.msg, sizeof r.msg, "not found (scan again)");
            devs[i].ip[0] = 0;
        } else {
            snprintf(r.ip, sizeof r.ip, "%s", devs[i].ip);
            if (a->items[i].ip[0]) snprintf(r.new_ip, sizeof r.new_ip, "%s", a->items[i].ip);
            else ++need;
        }
        job_result(i, &r);
    }
    if (need && !a->start[0]) {
        job_msg("no start address");
        goto out;
    }
    if (need) {
        /* One plan for all: each next address after the previous one. */
        char (*got)[16] = calloc((size_t)need, 16);
        int k = got ? disc_plan(a->start, a->mask, need, ip_used, uc, got) : 0;
        int j = 0;
        for (int i = 0; i < n; ++i) {
            if (!devs[i].ip[0] || a->items[i].ip[0]) continue;
            pthread_mutex_lock(&g_lock);
            disc_result_t r = g_job.r[i];
            pthread_mutex_unlock(&g_lock);
            if (j < k) snprintf(r.new_ip, sizeof r.new_ip, "%s", got[j++]);
            else {
                r.rc = DISC_EINVAL;
                r.done = 1;
                snprintf(r.msg, sizeof r.msg, "no free address left in the subnet");
            }
            job_result(i, &r);
        }
        free(got);
    } else {
        /* Given addresses: any of them, also one a channel or another
         * device has (a camera put in another's place takes its address). */
        for (int i = 0; i < n; ++i) {
            if (!devs[i].ip[0]) continue;
            pthread_mutex_lock(&g_lock);
            disc_result_t r = g_job.r[i];
            pthread_mutex_unlock(&g_lock);
            uint32_t v;
            if (disc_ip_parse(r.new_ip, &v) < 0) {
                r.rc = DISC_EINVAL;
                r.done = 1;
                snprintf(r.msg, sizeof r.msg, "not an IPv4 address");
            }
            job_result(i, &r);
        }
    }
    if (a->dry_run) {
        for (int i = 0; i < n; ++i) {
            unsigned order[DISC_NPROTO];
            int np = proto_order(&devs[i], 0, order);
            pthread_mutex_lock(&g_lock);
            disc_result_t r = g_job.r[i];
            pthread_mutex_unlock(&g_lock);
            if (r.done) continue;
            r.done = 1;
            r.proto = np ? order[0] : 0;
            snprintf(r.msg, sizeof r.msg, "%s -> %s", r.ip, r.new_ip);
            job_result(i, &r);
        }
        job_msg("addresses planned: %d", n);
        goto out;
    }

    int ok = 0, failed = 0;
    for (int i = 0; i < n && !g_stop; ++i) {
        pthread_mutex_lock(&g_lock);
        disc_result_t r = g_job.r[i];
        pthread_mutex_unlock(&g_lock);
        if (r.done) {
            ++failed;
            continue;
        }
        job_msg("%s -> %s", r.ip, r.new_ip);
        job_progress(i * 100 / n);
        unsigned order[DISC_NPROTO];
        int np = proto_order(&devs[i], 0, order);
        /* Something answers at the new address already: changed all the
         * same, and said. (The loopback network always answers.) */
        uint32_t v = 0;
        int taken = strcmp(r.new_ip, r.ip) && disc_ip_parse(r.new_ip, &v) == 0 && v >> 24 != 127 &&
                    probe_alive(r.new_ip);
        r.rc = DISC_EUNSUPPORTED;
        snprintf(r.msg, sizeof r.msg, "no protocol to change it with");
        for (int p = 0; p < np; ++p) {
            r.proto = order[p];
            r.rc = set_ip_proto(&devs[i], order[p], r.new_ip, a->mask, a->gw, a->user, a->pass, r.msg, sizeof r.msg);
            /* Wrong credentials: do not try them on the next protocol
             * (devices lock an account after a few). */
            if (r.rc == DISC_OK || r.rc == DISC_EAUTH || r.rc == DISC_EINVAL) break;
        }
        if (r.rc == DISC_ETIMEOUT || r.rc == DISC_EUNREACHABLE) {
            /* No answer, or gone from the old address: the change may have
             * been made all the same (a device that moves before it
             * answers; an answer lost). Where it answers says. */
            job_msg("looking for %s", r.new_ip);
            if ((r.reprobed = reprobe(&devs[i], r.new_ip, taken)) != 0) {
                r.rc = DISC_OK;
                snprintf(r.msg, sizeof r.msg, "changed (the request was not answered)");
            }
        } else if (r.rc == DISC_OK) {
            job_msg("looking for %s", r.new_ip);
            r.reprobed = reprobe(&devs[i], r.new_ip, taken);
            if (r.msg[0]) ;             /* the device's own words */
            else if (taken) snprintf(r.msg, sizeof r.msg, "changed; another device answers there too");
            else if (r.reprobed) snprintf(r.msg, sizeof r.msg, "changed");
            else snprintf(r.msg, sizeof r.msg, "changed; not seen at the new address yet");
            ++ok;
        } else {
            ++failed;
        }
        r.done = 1;
        job_result(i, &r);
    }
    job_msg("%d changed, %d failed", ok, failed);
out:
    if (uc) {
        free(uc->cfg);
        free(uc->dev);
    }
    free(uc);
    free(devs);
}

/* ---- adding to channels ------------------------------------------------------------------ */

/* `v` as `o`[k], replacing what is there. 0, or -1 (and `v` freed). */
static int jset(cJSON *o, const char *k, cJSON *v)
{
    if (!v) return -1;
    int ok = cJSON_HasObjectItem(o, k) ? cJSON_ReplaceItemInObjectCaseSensitive(o, k, v) : cJSON_AddItemToObject(o, k, v);
    if (!ok) cJSON_Delete(v);
    return ok ? 0 : -1;
}

/* `a`'s connection fields into camera object `cam` (cameras[] keys); its
 * ONVIF device service's too when `onvif`. 0, or -1. */
static int put_addr(cJSON *cam, const cam_addr_t *a, int onvif)
{
    int rc = 0;
    rc |= jset(cam, "protocol", cJSON_CreateString(a->protocol));
    rc |= jset(cam, "host", cJSON_CreateString(a->host));
    rc |= jset(cam, "port", cJSON_CreateNumber(a->port));
    rc |= jset(cam, "user", cJSON_CreateString(a->user));
    rc |= jset(cam, "password", cJSON_CreateString(a->password));
    rc |= jset(cam, "channel", cJSON_CreateNumber(a->channel));
    rc |= jset(cam, "stream", cJSON_CreateString(cam_stream_sub(a) ? "sub" : "main"));
    rc |= jset(cam, "transport", cJSON_CreateString(a->transport[0] ? a->transport : "auto"));
    rc |= jset(cam, "path", cJSON_CreateString(a->path));
    rc |= jset(cam, "sub_path", cJSON_CreateString(a->sub_path));
    if (onvif) {
        rc |= jset(cam, "onvif_port", cJSON_CreateNumber(a->onvif_port));
        rc |= jset(cam, "onvif_path", cJSON_CreateString(a->onvif_path));
    }
    return rc ? -1 : 0;
}

char *disc_cameras_with(const char *cameras, int ch, const cam_addr_t *a, const char *name, int time_sync,
                        const disc_extra_t *x)
{
    if (ch < 1 || ch > CHANNEL_MAX) return NULL;
    cJSON *arr = cameras && *cameras ? cJSON_Parse(cameras) : cJSON_CreateArray();
    if (!cJSON_IsArray(arr)) {
        cJSON_Delete(arr);
        return NULL;
    }
    while (cJSON_GetArraySize(arr) < ch) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "protocol", "");
        cJSON_AddItemToArray(arr, e);
    }
    cJSON *cam = cJSON_CreateObject();
    if (!cam || put_addr(cam, a, 1) < 0) {
        cJSON_Delete(cam);
        cJSON_Delete(arr);
        return NULL;
    }
    cJSON_AddStringToObject(cam, "name", name ? name : "");
    cJSON_AddBoolToObject(cam, "enabled", 1);
    /* A camera added has its clock set to the recorder's, unless told not
     * to; a stream a server plays has none, and RTSP alone cannot set it. */
    int rtsp_only = cam_is(a, "rtsp") && !a->onvif_path[0] && !a->onvif_port;
    if (time_sync && !rtsp_only && !cam_is(a, "rtmp") && !cam_is(a, "rtmps") && !cam_is(a, "hls") && !cam_is(a, "hlss"))
        cJSON_AddStringToObject(cam, "time_sync", "on");
    /* XM's cameras give their sub-stream's size as their own snapshot
     * (seen on XM NVR-paired cameras in the field, and others may do the
     * same): the recorder's own picture (the main stream's) first, the
     * camera's still taken when the recorder has none. */
    if (x && x->snapshot[0]) cJSON_AddStringToObject(cam, "snapshot_source", x->snapshot);
    else if (cam_is(a, "netip")) cJSON_AddStringToObject(cam, "snapshot_source", "nvr");
    if (x && x->events[0]) cJSON_AddStringToObject(cam, "events", x->events);
    if (x && x->http_port > 0) cJSON_AddNumberToObject(cam, "snapshot_port", x->http_port);
    /* What the channel was set to before its camera (its Record Mode,
     * kept in its empty slot) goes with the camera. */
    cJSON *was = cJSON_GetArrayItem(arr, ch - 1), *wp = cJSON_GetObjectItemCaseSensitive(was, "protocol");
    static const char *const keep[] = { "record_main", "record_sub", "snapshots" };
    for (size_t k = 0; cJSON_IsString(wp) && !wp->valuestring[0] && k < sizeof keep / sizeof keep[0]; ++k) {
        cJSON *v = cJSON_GetObjectItemCaseSensitive(was, keep[k]);
        if (cJSON_IsString(v)) cJSON_AddStringToObject(cam, keep[k], v->valuestring);
    }
    cJSON_ReplaceItemInArray(arr, ch - 1, cam);
    char *text = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    return text;
}

char *disc_cameras_edit(const char *cameras, int ch, const cam_addr_t *a, const char *name, int onvif)
{
    if (ch < 1 || ch > CHANNEL_MAX || !cameras) return NULL;
    cJSON *arr = cJSON_Parse(cameras);
    cJSON *cam = cJSON_IsArray(arr) ? cJSON_GetArrayItem(arr, ch - 1) : NULL;
    cJSON *was = cam ? cJSON_GetObjectItemCaseSensitive(cam, "protocol") : NULL;
    if (!cJSON_IsObject(cam) || !cJSON_IsString(was) || !was->valuestring[0] ||
        (a && put_addr(cam, a, onvif) < 0) || (name && jset(cam, "name", cJSON_CreateString(name)) < 0)) {
        cJSON_Delete(arr);
        return NULL;
    }
    char *text = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    return text;
}

/* A device's ONVIF device service (`xaddr`, http://host[:port]/path) as
 * camera `a`'s onvif_port and onvif_path, when it is on the camera's host
 * (any of its protocols may have added it); else left to be found from
 * the host. */
static void onvif_from(cam_addr_t *a, const char *xaddr)
{
    char u[CAM_USER_MAX], pw[CAM_PASS_MAX], h[128], path[sizeof a->onvif_path];
    int port = 0;
    if (xaddr && !strncmp(xaddr, "http://", 7) &&
        cam_http_split(xaddr, u, sizeof u, pw, sizeof pw, h, sizeof h, &port, path, sizeof path) == 0 && !u[0] &&
        !strcasecmp(h, a->host)) {
        a->onvif_port = port;
        snprintf(a->onvif_path, sizeof a->onvif_path, "%s", path);
    }
    wipe(pw, sizeof pw);
}

static const char *onvif_xaddr(const disc_device_t *d) { return d->protos & DISC_ONVIF ? d->xaddr : ""; }

/* `a`, a device's channel 0 as disc_addr makes it, as its channel `dev_ch` */
static void on_device_channel(cam_addr_t *a, int dev_ch)
{
    if (!dev_ch) return;
    if (cam_is(a, "netip") || cam_is(a, "dahua") || cam_is(a, "hikvision")) {
        a->channel = dev_ch;
    } else if (cam_is(a, "rtsp") && strstr(a->path, "/cam/realmonitor?channel=1&")) {
        snprintf(a->path, sizeof a->path, "/cam/realmonitor?channel=%d&subtype=0", dev_ch + 1);
        snprintf(a->sub_path, sizeof a->sub_path, "/cam/realmonitor?channel=%d&subtype=1", dev_ch + 1);
        a->channel = dev_ch;
    }
}

/* How many channels `d` has over `proto`: the most its search answers said
 * (an NVR's inputs, a multi-sensor camera's pictures) or, over ONVIF, what
 * its media profiles name (`onvif_n`, disc_onvif_channel_profiles); one
 * at least. */
#define DEVICE_CHANNELS_MAX 64
static int device_channels(const disc_device_t *d, unsigned proto, int onvif_n)
{
    int n = d->channels > 1 ? d->channels : 1;
    if (proto == DISC_ONVIF && onvif_n > n) n = onvif_n;
    return n < DEVICE_CHANNELS_MAX ? n : DEVICE_CHANNELS_MAX;
}

/* A failure that is the device's, not one channel's: asking its other
 * channels would only fail the same way */
static int device_failure(disc_rc_t rc)
{
    return rc == DISC_EAUTH || rc == DISC_ETIMEOUT || rc == DISC_EUNREACHABLE || rc == DISC_EINVAL;
}

/* The protocol a camera already added went over, for its device's other
 * channels (0: by preference) */
static unsigned camera_proto(const cam_addr_t *a)
{
    if (cam_is(a, "netip")) return DISC_NETIP;
    if (cam_is(a, "dahua")) return DISC_DHIP;
    if (cam_is(a, "hikvision")) return DISC_SADP;
    if (cam_is(a, "rtsp") && strstr(a->path, "/cam/realmonitor?")) return DISC_DHIP;
    if (cam_is(a, "rtsp") && (a->onvif_path[0] || a->onvif_port)) return DISC_ONVIF;
    return 0;
}

/* The camera for `d`'s channel `dev_ch` over `proto` (0: by preference);
 * the protocol used. Over ONVIF, *onvif_n (may be NULL) is how many
 * channels its profiles name. */
static unsigned device_addr(const disc_device_t *d, unsigned proto, int dev_ch, const char *user, const char *pass,
                            cam_addr_t *a, disc_rc_t *rc, char *err, size_t errcap, unsigned *tried, int *onvif_n)
{
    unsigned order[DISC_NPROTO];
    *tried = 0;
    int np = proto_order(d, proto, order);
    *rc = DISC_EUNSUPPORTED;
    snprintf(err, errcap, proto ? "the device did not answer %s" : "no protocol to add it with",
             disc_proto_name(proto));
    for (int p = 0; p < np && !g_stop; ++p) {
        *tried = order[p];
        if (order[p] == DISC_SADP && d->inactive) {
            /* Nothing logs in to it before it has a password: activating
             * it sets one, and vigil never does that on its own. */
            *rc = DISC_EAUTH;
            snprintf(err, errcap, "not activated: set its password first (Hikvision SADP Tool or its web page)");
            break;
        }
        if (order[p] == DISC_ONVIF) {
            *rc = disc_onvif_stream_uris_ex(d, user, pass, dev_ch, &g_stop, onvif_n, a, err, errcap);
        } else if (disc_addr(d, order[p], user, pass, a) == 0) {
            on_device_channel(a, dev_ch);
            *rc = DISC_OK;
        } else {
            *rc = DISC_EINVAL;
            snprintf(err, errcap, "the user or the password is too long");
        }
        if (*rc == DISC_OK) {
            err[0] = 0;
            onvif_from(a, onvif_xaddr(d));
            return order[p];
        }
        if (*rc == DISC_EAUTH || *rc == DISC_EINVAL || *rc == DISC_ENOCHANNEL) break;
    }
    return 0;
}

/* Write the cameras section (`text`, a JSON array) as the configuration,
 * from generation `gen`. */
static disc_rc_t save_cameras(const char *text, unsigned gen, char *err, size_t errcap)
{
    schema_errors_t errs = { 0 };
    config_rc_t rc = config_put_json_at("cameras", text, strlen(text), gen, &errs);
    if (rc == CONFIG_OK) return DISC_OK;
    if (rc == CONFIG_ESTALE) snprintf(err, errcap, "the configuration changed meanwhile; try again");
    else snprintf(err, errcap, "not saved: %.30s%s%.50s", errs.n ? errs.e[0].path : "", errs.n ? ": " : "",
                  errs.n ? errs.e[0].msg : "error");
    return DISC_EPROTO;
}

/* The camera's name: given, or the device's, cleaned as a camera's title
 * is (source_clean_name): UTF-8 kept and cut on a character, bytes that
 * are not UTF-8 '?', so the YAML file can hold it. */
static void device_name(const disc_device_t *d, const char *given, char *out, size_t cap)
{
    const char *n = given && *given ? given : d->name[0] ? d->name : d->model[0] ? d->model : d->ip;
    source_clean_name(n, out, cap);
}

/* The name a new camera's channel gets when none is given. A NETIP or
 * Dahua camera names its channels itself (ChannelTitle, the name it draws
 * on the picture): that, rather than the device's host name from the
 * search, which is the same on every camera of a make ("XM"). One that
 * does not answer gets "": the channel shows the camera's title once it
 * connects. Other protocols: the device's name (device_name). */
static void channel_name(const disc_device_t *d, const char *given, const cam_addr_t *a, char *out, size_t cap)
{
    if ((given && *given) || (!cam_is(a, "netip") && !cam_is(a, "dahua"))) {
        if (d) device_name(d, given, out, cap);
        else snprintf(out, cap, "%s", given ? given : "");
        return;
    }
    job_msg("asking for the channel's name");
    if (source_title(a, out, cap, &g_stop) < 0) out[0] = 0;
}

static int first_empty(const vigil_config_t *c, int after)
{
    for (int ch = after + 1; ch <= g_max_ch; ++ch)
        if (ch > c->n_cameras || !c->cameras[ch - 1].addr.protocol[0]) return ch;
    return 0;
}

static void appendf(char *buf, size_t cap, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void appendf(char *buf, size_t cap, const char *fmt, ...)
{
    size_t l = strlen(buf);
    if (l + 1 >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf + l, cap - l, fmt, ap);
    va_end(ap);
}

/* Device `d`'s channels from `dc0` on that are not on a channel yet -- an
 * NVR's inputs, a multi-sensor camera's pictures -- each onto the first
 * empty channel, into `*cams` (the cameras section, JSON text) and `c`.
 * `proto` is the protocol its first went over, `onvif_n` what that said.
 * The channels taken go into `where` (", 3, 4"), what was not into `notes`
 * ("; its channel 3: ..."); *bad is the first failure. Returns how many
 * were added. */
static int add_more(vigil_config_t *c, const disc_device_t *d, unsigned proto, int onvif_n, const char *user,
                    const char *pass, int dc0, char **cams, char *where, size_t wcap, char *notes, size_t ncap,
                    disc_rc_t *bad)
{
    int added = 0;
    for (int dc = dc0; dc < device_channels(d, proto, onvif_n) && !g_stop; ++dc) {
        if (channel_of(c, d->ip, dc)) continue;
        int at = first_empty(c, 0);
        if (!at) {
            appendf(notes, ncap, "; no empty channel for its channel %d", dc + 1);
            if (*bad == DISC_OK) *bad = DISC_EINVAL;
            break;
        }
        cam_addr_t a = { 0 };
        disc_rc_t rc;
        char e[96];
        unsigned used;
        job_msg("%s: its channel %d", d->ip, dc + 1);
        device_addr(d, proto, dc, user, pass, &a, &rc, e, sizeof e, &used, NULL);
        if (rc != DISC_OK) {
            wipe(&a, sizeof a);
            if (rc == DISC_ENOCHANNEL) break;           /* the device's last channel was the one before */
            appendf(notes, ncap, "; its channel %d: %s", dc + 1, e);
            if (*bad == DISC_OK) *bad = rc;
            if (device_failure(rc)) break;
            continue;
        }
        char name[32];
        channel_name(d, NULL, &a, name, sizeof name);
        char *t = disc_cameras_with(*cams, at, &a, name, 1, NULL);
        if (!t) {
            wipe(&a, sizeof a);
            appendf(notes, ncap, "; out of memory");
            if (*bad == DISC_OK) *bad = DISC_EPROTO;
            break;
        }
        wipe(*cams, strlen(*cams));
        free(*cams);
        *cams = t;
        /* the channel is taken now, for first_empty */
        if (at > c->n_cameras) c->n_cameras = at;
        c->cameras[at - 1].addr = a;
        wipe(&a, sizeof a);
        appendf(where, wcap, ", %d", at);
        ++added;
    }
    return added;
}

static void run_assign(job_args_t *a)
{
    disc_result_t r = { 0 };
    snprintf(r.key, sizeof r.key, "%s", a->key);
    disc_device_t d;
    vigil_config_t *c = malloc(sizeof *c);
    char *cams = NULL, *text = NULL;
    cam_addr_t addr = { 0 };
    r.done = 1;
    if (!c) {
        r.rc = DISC_EPROTO;
        snprintf(r.msg, sizeof r.msg, "out of memory");
        goto out;
    }
    if (!table_find(a->key, &d)) {
        r.rc = DISC_EINVAL;
        snprintf(r.msg, sizeof r.msg, "not found (scan again)");
        goto out;
    }
    snprintf(r.ip, sizeof r.ip, "%s", d.ip);
    unsigned gen = config_get(c);
    int on = channel_of(c, d.ip, 0);
    int ch = a->channel ? a->channel : first_empty(c, 0);
    if (on && on != ch) {
        r.rc = DISC_EINVAL;
        snprintf(r.msg, sizeof r.msg, "already on channel %d", on);
        goto out;
    }
    if (ch < 1 || ch > g_max_ch) {
        r.rc = DISC_EINVAL;
        snprintf(r.msg, sizeof r.msg, a->channel ? "no channel %d" : "no empty channel", a->channel);
        goto out;
    }
    if (ch <= c->n_cameras && c->cameras[ch - 1].addr.protocol[0] && !a->replace && on != ch) {
        r.rc = DISC_EINVAL;
        snprintf(r.msg, sizeof r.msg, "channel %d has a camera", ch);
        goto out;
    }
    r.channel = ch;
    job_msg("adding %s to channel %d", d.ip, ch);
    int onvif_n = 0;
    device_addr(&d, a->proto, 0, a->user, a->pass, &addr, &r.rc, r.msg, sizeof r.msg, &r.proto, &onvif_n);
    if (r.rc != DISC_OK) goto out;
    char name[32];
    channel_name(&d, a->name, &addr, name, sizeof name);
    cams = config_get_json("cameras", 0);
    /* Where its events are (onvif_port, onvif_path), while discovery knows. */
    text = cams ? disc_cameras_with(cams, ch, &addr, name, 1, NULL) : NULL;
    if (!text) {
        r.rc = DISC_EPROTO;
        snprintf(r.msg, sizeof r.msg, "out of memory");
        goto out;
    }
    /* And its other channels -- an NVR's inputs, a multi-sensor camera's
     * pictures -- onto the empty channels, every one recorded. One result
     * says where all of them went, and which did not. */
    if (ch > c->n_cameras) c->n_cameras = ch;
    c->cameras[ch - 1].addr = addr;
    char where[96] = "", notes[160] = "";
    disc_rc_t bad = DISC_OK;
    add_more(c, &d, r.proto, onvif_n, a->user, a->pass, 1, &text, where, sizeof where, notes, sizeof notes, &bad);
    r.rc = save_cameras(text, gen, r.msg, sizeof r.msg);
    cam_addr_str(&addr, r.url, sizeof r.url);
    if (r.rc == DISC_OK)
        snprintf(r.msg, sizeof r.msg, "added to channel %d%s%s%s", ch, where[0] ? "; its other channels to " : "",
                 where[0] ? where + 2 : "", notes);
out:
    job_result(0, &r);
    job_msg("%s", r.msg);
    if (cams) wipe(cams, strlen(cams));
    if (text) wipe(text, strlen(text));
    free(cams);
    free(text);
    wipe(&addr, sizeof addr);
    if (c) wipe(c, sizeof *c);
    free(c);
}

static void run_autoadd(job_args_t *a)
{
    vigil_config_t *c = malloc(sizeof *c);
    disc_device_t *list = malloc(DISC_MAX * sizeof *list);
    char *cams = NULL;
    if (!c || !list) {
        job_msg("out of memory");
        goto out;
    }
    unsigned gen = config_get(c);
    int n = disc_devices(list, DISC_MAX), k = 0, added = 0;
    cams = config_get_json("cameras", 0);
    for (int i = 0; i < n && !g_stop && cams; ++i) {
        disc_device_t *d = &list[i];
        disc_result_t r = { .done = 1 };
        device_key(d, r.key, sizeof r.key);
        snprintf(r.ip, sizeof r.ip, "%s", d->ip);
        job_msg("%s", d->ip);
        job_progress(i * 100 / n);
        /* Every channel of it -- an NVR's inputs, a multi-sensor camera's
         * pictures -- each onto a channel of its own; one result for the
         * device, saying where they went */
        unsigned proto = 0;
        int onvif_n = 0, on = channel_of(c, d->ip, 0), first = 0;
        char where[96] = "", notes[160] = "";
        disc_rc_t bad = DISC_OK;
        if (!first_empty(c, 0)) {
            if (on) continue;                             /* on a channel, and nowhere for more */
            r.rc = DISC_EINVAL;
            snprintf(r.msg, sizeof r.msg, "no empty channel left");
            if (k < DISC_JOB_MAX) job_result(k++, &r);
            continue;
        }
        if (on) {
            /* Its first channel is on one already: its others by the same
             * protocol, which over ONVIF has to be asked how many it has */
            proto = camera_proto(&c->cameras[on - 1].addr);
            if (proto == DISC_ONVIF && d->channels <= 1) {
                cam_addr_t probe = { 0 };
                char e[96];
                unsigned used;
                device_addr(d, proto, 0, a->user, a->pass, &probe, &r.rc, e, sizeof e, &used, &onvif_n);
                wipe(&probe, sizeof probe);
            }
        } else {
            cam_addr_t addr = { 0 };
            char name[32];
            device_addr(d, 0, 0, a->user, a->pass, &addr, &r.rc, r.msg, sizeof r.msg, &r.proto, &onvif_n);
            if (r.rc != DISC_OK) {
                wipe(&addr, sizeof addr);
                if (k < DISC_JOB_MAX) job_result(k++, &r);
                continue;
            }
            proto = r.proto;
            first = first_empty(c, 0);
            channel_name(d, NULL, &addr, name, sizeof name);
            char *t = disc_cameras_with(cams, first, &addr, name, 1, NULL);
            if (!t) {
                wipe(&addr, sizeof addr);
                r.rc = DISC_EPROTO;
                snprintf(r.msg, sizeof r.msg, "out of memory");
                if (k < DISC_JOB_MAX) job_result(k++, &r);
                continue;
            }
            wipe(cams, strlen(cams));
            free(cams);
            cams = t;
            if (first > c->n_cameras) c->n_cameras = first;
            c->cameras[first - 1].addr = addr;
            cam_addr_str(&addr, r.url, sizeof r.url);
            wipe(&addr, sizeof addr);
            ++added;
        }
        int more = add_more(c, d, proto, onvif_n, a->user, a->pass, 1, &cams, where, sizeof where, notes,
                            sizeof notes, &bad);
        added += more;
        if (on && !more && !notes[0]) continue;           /* nothing new on this device */
        r.rc = first || more ? DISC_OK : bad;
        r.channel = first ? first : more ? atoi(where + 2) : 0;
        if (first)
            snprintf(r.msg, sizeof r.msg, "channel %d%s%s%s", first, where[0] ? ", its other channels " : "",
                     where[0] ? where + 2 : "", notes);
        else
            snprintf(r.msg, sizeof r.msg, "its other channels %s%s", where[0] ? where + 2 : "none", notes);
        if (k < DISC_JOB_MAX) job_result(k++, &r);
    }
    if (added) {
        char err[96];
        if (save_cameras(cams, gen, err, sizeof err) != DISC_OK) {
            job_msg("%s", err);
            pthread_mutex_lock(&g_lock);
            for (int i = 0; i < g_job.n; ++i)
                if (g_job.r[i].rc == DISC_OK) {
                    g_job.r[i].rc = DISC_EPROTO;
                    snprintf(g_job.r[i].msg, sizeof g_job.r[i].msg, "not saved");
                    g_job.r[i].channel = 0;
                }
            pthread_mutex_unlock(&g_lock);
            goto out;
        }
    }
    job_msg("cameras added: %d", added);
out:
    if (cams) wipe(cams, strlen(cams));
    free(cams);
    if (c) wipe(c, sizeof *c);
    free(c);
    free(list);
}

/* The configuration's discovery settings under the request's: its
 * interfaces when the request names none, its targets as well, its
 * protocol order, whether a Dahua device is added over its own protocol. */
static void with_config(job_args_t *a)
{
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return;
    config_get(c);
    if (c->discovery.prefer[0]) disc_set_prefer(c->discovery.prefer);
    disc_set_dahua_native(c->discovery.dahua_native);
    disc_scan_opts_t *o = &a->scan;
    if (!o->ifaces[0]) snprintf(o->ifaces, sizeof o->ifaces, "%s", c->discovery.interfaces);
    if (c->discovery.targets[0]) {
        size_t n = strlen(o->targets);
        size_t m = strlen(c->discovery.targets);
        if (n + 1 + m < sizeof o->targets) {
            if (n) o->targets[n++] = ',';
            memcpy(o->targets + n, c->discovery.targets, m + 1);
        }
    }
    free(c);
}

/* ---- a device entered by hand ----------------------------------------------------------- */

static const char *const k_manual_names[] = { "netip", "onvif", "dahua", "rtsp", "dahua_tcp", "hikvision",
                                               "rtmp", "rtmps", "hls" };
#define MANUAL_KINDS (int)(sizeof k_manual_names / sizeof k_manual_names[0])

int disc_manual_port(disc_manual_kind_t kind)
{
    return kind == DISC_MANUAL_NETIP ? 34567 : kind == DISC_MANUAL_ONVIF ? 80
         : kind == DISC_MANUAL_DAHUA_TCP ? 37777 : kind == DISC_MANUAL_RTMP ? 1935
         : kind == DISC_MANUAL_RTMPS || kind == DISC_MANUAL_HLS ? 443 : 554;
}

int disc_manual_kind(const char *name)
{
    for (int i = 0; i < MANUAL_KINDS; ++i)
        if (name && !strcasecmp(name, k_manual_names[i])) return i;
    if (name && !strcasecmp(name, "dhip")) return DISC_MANUAL_DAHUA;
    if (name && (!strcasecmp(name, "hik") || !strcasecmp(name, "sadp"))) return DISC_MANUAL_HIK;
    return -1;
}

const char *disc_manual_name(disc_manual_kind_t kind)
{
    return (unsigned)kind < (unsigned)MANUAL_KINDS ? k_manual_names[kind] : "";
}

/* A host name or an IPv4 address, nothing a URL would read as more. */
static int host_ok(const char *h)
{
    if (!*h || strlen(h) > 127 || *h == '-' || *h == '.') return 0;
    for (const char *p = h; *p; ++p)
        if (!(isalnum((unsigned char)*p) || *p == '-' || *p == '.' || *p == '_')) return 0;
    return 1;
}

/* An RTSP (RTMP) request path from what was typed: a path ("/stream1",
 * "stream1"), or a whole rtsp:// (rtmp://, rtmps://) URL on the camera's
 * own host and port, whose path is taken. The user and the password are
 * never part of it: a URL with credentials in it is refused (they have
 * fields of their own). */
static int rtsp_path(const disc_manual_t *m, int port, const char *in, char *out, size_t cap, const char **why)
{
    while (*in == ' ') ++in;
    const char *scheme = m->kind == DISC_MANUAL_RTMP ? "rtmp://" : m->kind == DISC_MANUAL_RTMPS ? "rtmps://" : "rtsp://";
    if (!strncasecmp(in, scheme, strlen(scheme))) {
        cam_addr_t u = { 0 };
        char w[64];
        int bad = cam_addr_from_url(in, &u, w, sizeof w) < 0;
        if (!bad && (u.user[0] || u.password[0])) *why = "the user and the password go in their own fields";
        else if (!bad && (strcasecmp(u.host, m->host) || cam_port(&u) != port))
            *why = "that URL is for another address: give its host and port in their fields";
        else if (bad) *why = m->kind == DISC_MANUAL_RTMP ? "not an rtmp:// URL"
                             : m->kind == DISC_MANUAL_RTMPS ? "not an rtmps:// URL" : "not an rtsp:// URL";
        if (bad || *why) {
            cam_addr_wipe(&u);
            return -1;
        }
        int n = snprintf(out, cap, "%s", u.path);
        return n > 0 && (size_t)n < cap ? 0 : (*why = "the path is too long", -1);
    }
    for (const unsigned char *q = (const unsigned char *)in; *q; ++q)
        if (*q <= 0x20 || *q == 0x7f) {
            *why = "no spaces or control characters in a path (a space is %20)";
            return -1;
        }
    int n = snprintf(out, cap, "%s%s", *in == '/' ? "" : "/", in);
    return n > 0 && (size_t)n < cap ? 0 : (*why = "the path is too long", -1);
}

/* The camera of an HLS stream's address, as it was pasted. */
static const char *hls_addr(const char *in, cam_addr_t *a)
{
    char url[300];
    hls_url_t u;
    in += strspn(in, " ");
    int n = snprintf(url, sizeof url, "%s", in);
    while (n > 0 && n < (int)sizeof url && url[n - 1] == ' ') url[--n] = 0;
    if (!n) return "the stream's address is missing (https://.../playlist.m3u8)";
    if (n >= (int)sizeof url) return "the address is too long";
    if (hls_url_parse(url, &u) < 0) return "not an http:// or https:// address";
    size_t hl = strlen(u.host);
    if ((hl >= 11 && !strcasecmp(u.host + hl - 11, "youtube.com")) || !strcasecmp(u.host, "youtu.be"))
        return "YouTube's pages do not play here: only a stream's own address (.m3u8)";
    url[strcspn(url, "#")] = 0;
    if (strlen(u.path) + 1 >= sizeof a->path) return "the address is too long";
    snprintf(a->protocol, sizeof a->protocol, "%s", u.tls ? "hlss" : "hls");
    snprintf(a->host, sizeof a->host, "%s", u.host);
    a->port = u.port;
    snprintf(a->path, sizeof a->path, "%s%s", u.path[0] == '/' ? "" : "/", u.path);
    snprintf(a->stream, sizeof a->stream, "main");
    snprintf(a->transport, sizeof a->transport, "auto");
    return NULL;
}

/* disc_manual_addr, saying in *channels (may be NULL; ONVIF only) how many
 * channels the device's answer names */
static disc_rc_t manual_addr(const disc_manual_t *m, cam_addr_t *a, int *channels, char *err, size_t errcap)
{
    if (channels) *channels = 0;
    memset(a, 0, sizeof *a);
    err[0] = 0;
    int rtmp = m->kind == DISC_MANUAL_RTMP || m->kind == DISC_MANUAL_RTMPS;
    /* An RTMP server takes no login: a token goes in the path's query. */
    const char *user = m->user[0] || m->kind == DISC_MANUAL_RTSP || rtmp ? (rtmp ? "" : m->user) : "admin";
    int port = m->port > 0 && m->port < 65536 ? m->port : disc_manual_port(m->kind);
    int ch = m->dev_channel > 0 ? m->dev_channel : 1;
    if (m->kind == DISC_MANUAL_HLS) {
        const char *no = hls_addr(m->main_path, a);
        if (!no && !host_ok(a->host)) no = "not an address or host name";
        if (!no) return DISC_OK;
        memset(a, 0, sizeof *a);
        snprintf(err, errcap, "%s", no);
        return DISC_EINVAL;
    }
    if (!host_ok(m->host)) {
        snprintf(err, errcap, "not an address or host name");
        return DISC_EINVAL;
    }
    if (m->port < 0 || m->port > 65535 || ch > 256) {
        snprintf(err, errcap, m->port < 0 || m->port > 65535 ? "port out of range" : "channel out of range");
        return DISC_EINVAL;
    }
    if (!disc_cred_ok(user, 1) || !disc_cred_ok(m->pass, 0)) {
        snprintf(err, errcap, "the user or the password is too long");
        return DISC_EINVAL;
    }
    if (m->kind == DISC_MANUAL_ONVIF) {
        disc_device_t d;
        memset(&d, 0, sizeof d);
        d.dhcp = -1;
        d.http_port = port;
        size_t hl = strlen(m->host);
        if (hl < sizeof d.ip) memcpy(d.ip, m->host, hl + 1);
        snprintf(d.xaddr, sizeof d.xaddr, "http://%s:%d/onvif/device_service", m->host, port);
        d.protos = DISC_ONVIF;
        return disc_onvif_stream_uris_ex(&d, user, m->pass, ch - 1, &g_stop, channels, a, err, errcap);
    }
    snprintf(a->host, sizeof a->host, "%s", m->host);
    a->port = port;
    snprintf(a->user, sizeof a->user, "%s", user);
    snprintf(a->password, sizeof a->password, "%s", rtmp ? "" : m->pass);
    snprintf(a->stream, sizeof a->stream, "main");
    snprintf(a->transport, sizeof a->transport, "auto");
    const char *why = NULL;
    switch (m->kind) {
    case DISC_MANUAL_NETIP:
        snprintf(a->protocol, sizeof a->protocol, "netip");
        a->channel = ch - 1;
        break;
    case DISC_MANUAL_DAHUA_TCP:
        snprintf(a->protocol, sizeof a->protocol, "dahua");
        snprintf(a->transport, sizeof a->transport, "auto");
        a->channel = ch - 1;
        if (m->transport[0] && strcmp(m->transport, "auto") && strcmp(m->transport, "dvrip") &&
            strcmp(m->transport, "dhip"))
            why = "the transport is auto, dvrip or dhip";
        else if (m->transport[0] && strcmp(m->transport, "auto"))
            snprintf(a->transport, sizeof a->transport, "%s", m->transport);
        break;
    case DISC_MANUAL_HIK:
        snprintf(a->protocol, sizeof a->protocol, "hikvision");
        a->channel = ch - 1;
        break;
    case DISC_MANUAL_DAHUA:
        snprintf(a->protocol, sizeof a->protocol, "rtsp");
        snprintf(a->path, sizeof a->path, "/cam/realmonitor?channel=%d&subtype=0", ch);
        snprintf(a->sub_path, sizeof a->sub_path, "/cam/realmonitor?channel=%d&subtype=1", ch);
        break;
    case DISC_MANUAL_RTMP:
    case DISC_MANUAL_RTMPS:
    case DISC_MANUAL_RTSP:
        snprintf(a->protocol, sizeof a->protocol, "%s", disc_manual_name(m->kind));
        if (!m->main_path[0]) why = "the main stream's path is missing";
        else if (rtsp_path(m, port, m->main_path, a->path, sizeof a->path, &why) == 0 && m->sub_path[0])
            rtsp_path(m, port, m->sub_path, a->sub_path, sizeof a->sub_path, &why);
        break;
    default:
        why = "unknown protocol";
        break;
    }
    /* What the configuration would refuse is refused here. */
    source_t *t = why ? NULL : source_create(a, 0);
    if (!t) {
        snprintf(err, errcap, "%s", why ? why : "not a usable camera address");
        cam_addr_wipe(a);
        memset(a, 0, sizeof *a);
        return DISC_EINVAL;
    }
    source_destroy(t);
    return DISC_OK;
}

disc_rc_t disc_manual_addr(const disc_manual_t *m, cam_addr_t *a, char *err, size_t errcap)
{
    return manual_addr(m, a, NULL, err, errcap);
}

/* The first keyframe, through the channel's own normalizer: it knows a
 * keyframe whatever the protocol marks, and keeps the SPS (in-band or
 * from the SDP) for the picture size. */
typedef struct {
    au_norm_t  norm;
    int        norm_up, got;
    source_t  *src;
} probe_t;

static void probe_key(void *user, const vg_au_t *au)
{
    probe_t *p = user;
    if (au->key) p->got = 1;
}

static void probe_au(void *user, const vg_au_t *au)
{
    probe_t *p = user;
    if (p->got || (au->codec != VG_CODEC_H264 && au->codec != VG_CODEC_H265)) return;
    if (!p->norm_up || p->norm.codec != au->codec) {
        if (p->norm_up) au_norm_free(&p->norm);
        if (au_norm_init(&p->norm, au->codec) < 0) {
            p->norm_up = 0;
            return;
        }
        p->norm_up = 1;
        for (int i = 0; i < p->src->ps_n; ++i)
            if (p->src->ps_len[i]) au_norm_add_param_set(&p->norm, p->src->ps[i], p->src->ps_len[i]);
    }
    au_norm_push(&p->norm, au, probe_key, p);
    /* Joined mid-GOP: the camera is asked for its keyframe (key_req.h)
     * rather than waited for. */
    if (!p->got && p->norm.need_key) key_req_want(&p->src->key);
}

static disc_rc_t fail_rc(src_fail_t f)
{
    return f == SRC_FAIL_AUTH ? DISC_EAUTH : f == SRC_FAIL_UNREACHABLE ? DISC_EUNREACHABLE
         : f == SRC_FAIL_CODEC ? DISC_ECODEC : DISC_EPROTO;
}

disc_rc_t disc_test_addr(const cam_addr_t *a, int secs, char codec[8], int *width, int *height, char *err,
                         size_t errcap)
{
    codec[0] = 0;
    *width = *height = 0;
    source_t *s = source_create(a, 0);
    if (!s) {
        snprintf(err, errcap, "not a usable camera address");
        return DISC_EINVAL;
    }
    if (s->ops->self_displayed) {
        source_destroy(s);
        snprintf(err, errcap, "not a network camera");
        return DISC_EINVAL;
    }
    s->stop = &g_stop;              /* disc_shutdown ends a test at once */
    disc_rc_t rc;
    if (s->ops->open(s) < 0) {
        rc = fail_rc(s->fail);
        snprintf(err, errcap, "%s", s->err[0] ? s->err : "cannot connect");
        source_destroy(s);
        return rc;
    }
    probe_t p = { .src = s };
    long long end = mono_ms() + secs * 1000LL;
    rc = DISC_ETIMEOUT;
    snprintf(err, errcap, "connected, but no video within %d s", secs);
    while (!p.got && !g_stop && mono_ms() < end) {
        if (s->ops->poll(s, probe_au, &p) < 0) {
            rc = fail_rc(s->fail);
            snprintf(err, errcap, "%s", s->err[0] ? s->err : "connection lost");
            break;
        }
        source_keyframe_tick(s, mono_ms());
    }
    if (p.got) {
        rc = DISC_OK;
        snprintf(codec, 8, "%s", vg_codec_name(p.norm.codec));
        if (p.norm.info_gen) {
            *width = (int)p.norm.info.width;
            *height = (int)p.norm.info.height;
        }
        err[0] = 0;
    }
    if (p.norm_up) au_norm_free(&p.norm); else if (rc == DISC_ETIMEOUT && s->codec != VG_CODEC_NONE && s->codec != VG_CODEC_H264 &&
               s->codec != VG_CODEC_H265) {
        rc = DISC_ECODEC;
        snprintf(err, errcap, "video, but neither H.264 nor H.265");
    }
    s->ops->close(s);
    source_destroy(s);
    return rc;
}

/* A camera being edited (`stored`): its stored password where the
 * screen showed "***", for a test, at whatever address the edit is
 * tested at: an Edit window's Test of a new IP uses the stored password
 * as its Save does (disc_edit_camera), so a simple edit never asks for it
 * again. Only a user with `cameras`, who can set that camera's address
 * and login anyway, can send it. */
static disc_rc_t manual_stored(disc_manual_t *m, char *err, size_t errcap)
{
    if (m->stored <= 0) return DISC_OK;
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) {
        snprintf(err, errcap, "out of memory");
        return DISC_EPROTO;
    }
    config_get(c);
    int rc = 0;
    if (m->stored > 0 && m->stored <= c->n_cameras && m->stored <= CHANNEL_MAX) {
        const config_camera_t *cam = &c->cameras[m->stored - 1];
        rc = disc_manual_unredact(m, &cam->addr, err, errcap);
    }
    wipe(c, sizeof *c);
    free(c);
    return rc < 0 ? DISC_EINVAL : DISC_OK;
}

#define TEST_SECS 6

static void run_test(job_args_t *a)
{
    disc_result_t r = { .done = 1 };
    snprintf(r.key, sizeof r.key, "%.23s", a->manual.host);
    snprintf(r.ip, sizeof r.ip, "%.15s", a->manual.host);
    r.proto = a->manual.kind == DISC_MANUAL_NETIP ? DISC_NETIP : a->manual.kind == DISC_MANUAL_ONVIF ? DISC_ONVIF
            : a->manual.kind == DISC_MANUAL_DAHUA || a->manual.kind == DISC_MANUAL_DAHUA_TCP ? DISC_DHIP
            : a->manual.kind == DISC_MANUAL_HIK ? DISC_SADP : 0;
    cam_addr_t addr = { 0 }, sub;
    job_msg("%s", a->manual.kind == DISC_MANUAL_ONVIF ? "asking for the streams" : "connecting");
    r.rc = manual_stored(&a->manual, r.msg, sizeof r.msg);
    if (r.rc == DISC_OK) r.rc = disc_manual_addr(&a->manual, &addr, r.msg, sizeof r.msg);
    if (r.rc == DISC_OK) {
        cam_addr_str(&addr, r.url, sizeof r.url);
        if (cam_is(&addr, "rtsp") && cam_addr_sub(&addr, &sub) == 0) {
            cam_addr_str(&sub, r.sub_url, sizeof r.sub_url);
            wipe(&sub, sizeof sub);
        }
        job_msg("connecting");
        r.rc = disc_test_addr(&addr, TEST_SECS, r.codec, &r.width, &r.height, r.msg, sizeof r.msg);
        if (r.rc == DISC_OK) {
            if (r.width) snprintf(r.msg, sizeof r.msg, "%s %dx%d", r.codec, r.width, r.height);
            else snprintf(r.msg, sizeof r.msg, "%s", r.codec);
        }
    }
    job_result(0, &r);
    job_msg("%s", r.rc == DISC_OK ? "OK" : r.msg);
    wipe(&addr, sizeof addr);
}

/* An ONVIF camera added by hand: its device service where it was asked
 * (the address typed, its port), when the stream is on that host. */
static void manual_onvif(const disc_manual_t *m, cam_addr_t *a)
{
    if (m->kind != DISC_MANUAL_ONVIF || strcasecmp(a->host, m->host)) return;
    a->onvif_port = m->port > 0 ? m->port : disc_manual_port(DISC_MANUAL_ONVIF);
    snprintf(a->onvif_path, sizeof a->onvif_path, "/onvif/device_service");
}

/* How many channels the device `m` describes has, `first` its first
 * channel's address: what ONVIF's answer named (`onvif_n`), or NETIP's
 * login's ChannelNum; 1 when it does not say. */
static int manual_channels(const disc_manual_t *m, const cam_addr_t *first, int onvif_n, char *notes,
                           size_t ncap)
{
    int n = 1;
    if (m->kind == DISC_MANUAL_ONVIF) {
        n = onvif_n > 1 ? onvif_n : 1;
    } else if (m->kind == DISC_MANUAL_NETIP) {
        netip_ctl_t c;
        char e[96] = "";
        int ok = 0;
        if (netip_ctl_init(&c, first, &g_stop, e, sizeof e) == 0) {
            ok = netip_ctl_login(&c, e, sizeof e) == 0;
            if (ok && c.channels > 1) n = c.channels;
            netip_ctl_close(&c);
        }
        /* the first is added either way; say why the others are not */
        if (!ok) appendf(notes, ncap, "; its other channels not asked: %s", e[0] ? e : "no answer");
    }
    return n < DEVICE_CHANNELS_MAX ? n : DEVICE_CHANNELS_MAX;
}

/* The channel camera `a` -- this protocol, host, port and device channel,
 * and for RTSP its path -- is on already, or 0 */
static int channel_of_addr(const vigil_config_t *c, const cam_addr_t *a)
{
    for (int i = 0; i < c->n_cameras; ++i) {
        const cam_addr_t *b = &c->cameras[i].addr;
        if (b->protocol[0] && !strcmp(b->protocol, a->protocol) && !strcasecmp(b->host, a->host) &&
            cam_port(b) == cam_port(a) && b->channel == a->channel &&
            (!cam_is(a, "rtsp") || !strcmp(b->path, a->path)))
            return i + 1;
    }
    return 0;
}

/* The other `n` - 1 channels of the device `m` describes (`first` its
 * first's address), each onto the first empty channel, as add_more does
 * for a device found: into `*cams` and `c`, where they went into `where`,
 * what was not into `notes`. Returns how many were added. */
static int manual_more(vigil_config_t *c, const disc_manual_t *m, const cam_addr_t *first, int n, char **cams,
                       char *where, size_t wcap, char *notes, size_t ncap)
{
    int added = 0;
    for (int dc = 1; dc < n && !g_stop; ++dc) {
        int at = first_empty(c, 0);
        if (!at) {
            appendf(notes, ncap, "; no empty channel for its channel %d", dc + 1);
            break;
        }
        disc_manual_t mm = *m;
        cam_addr_t a = { 0 };
        char e[96];
        mm.dev_channel = dc + 1;
        job_msg("%s: its channel %d", m->host, dc + 1);
        disc_rc_t rc = manual_addr(&mm, &a, NULL, e, sizeof e);
        wipe(&mm, sizeof mm);
        if (rc != DISC_OK) {
            wipe(&a, sizeof a);
            if (rc == DISC_ENOCHANNEL) break;           /* the device's last channel was the one before */
            appendf(notes, ncap, "; its channel %d: %s", dc + 1, e);
            if (device_failure(rc)) break;
            continue;
        }
        /* The login goes only where the first channel's went: an ONVIF
         * answer naming another host for this one does not get it */
        if (strcasecmp(a.host, first->host) || cam_port(&a) != cam_port(first)) {
            wipe(&a, sizeof a);
            appendf(notes, ncap, "; its channel %d: its stream is on another host", dc + 1);
            continue;
        }
        if (channel_of_addr(c, &a)) {               /* on a channel already */
            wipe(&a, sizeof a);
            continue;
        }
        manual_onvif(m, &a);
        /* No name asked for: a NETIP channel shows the title it gives when
         * it connects, and asking each would hold the job a login apiece */
        char *t = disc_cameras_with(*cams, at, &a, "", m->time_sync, &m->extra);
        if (!t) {
            wipe(&a, sizeof a);
            appendf(notes, ncap, "; out of memory");
            break;
        }
        wipe(*cams, strlen(*cams));
        free(*cams);
        *cams = t;
        if (at > c->n_cameras) c->n_cameras = at;
        c->cameras[at - 1].addr = a;
        wipe(&a, sizeof a);
        appendf(where, wcap, ", %d", at);
        ++added;
    }
    return added;
}

static void run_assign_manual(job_args_t *a)
{
    disc_result_t r = { .done = 1 };
    snprintf(r.key, sizeof r.key, "%.23s", a->manual.host);
    snprintf(r.ip, sizeof r.ip, "%.15s", a->manual.host);
    vigil_config_t *c = malloc(sizeof *c);
    char *cams = NULL, *text = NULL;
    cam_addr_t addr = { 0 }, sub;
    int ch = a->channel;
    if (!c) {
        r.rc = DISC_EPROTO;
        snprintf(r.msg, sizeof r.msg, "out of memory");
        goto out;
    }
    unsigned gen = config_get(c);
    if (!ch) ch = first_empty(c, 0);
    if (ch < 1 || ch > g_max_ch) {
        r.rc = DISC_EINVAL;
        snprintf(r.msg, sizeof r.msg, a->channel ? "no channel %d" : "no empty channel", a->channel);
        goto out;
    }
    if (ch <= c->n_cameras && c->cameras[ch - 1].addr.protocol[0] && !a->replace) {
        r.rc = DISC_EINVAL;
        snprintf(r.msg, sizeof r.msg, "channel %d has a camera", ch);
        goto out;
    }
    r.channel = ch;
    job_msg("adding %s to channel %d", a->manual.host, ch);
    int onvif_n = 0;
    r.rc = manual_addr(&a->manual, &addr, &onvif_n, r.msg, sizeof r.msg);
    if (r.rc != DISC_OK) goto out;
    manual_onvif(&a->manual, &addr);
    char name[32];
    channel_name(NULL, a->name, &addr, name, sizeof name);
    cams = config_get_json("cameras", 0);
    text = cams ? disc_cameras_with(cams, ch, &addr, name, a->manual.time_sync, &a->manual.extra) : NULL;
    if (!text) {
        r.rc = DISC_EPROTO;
        snprintf(r.msg, sizeof r.msg, "out of memory");
        goto out;
    }
    /* No channel asked for: all of them, as a device found brings -- a
     * multi-sensor camera's pictures, an NVR's inputs -- each other onto
     * the next empty channel. A channel asked for is that one alone. */
    char where[96] = "", notes[160] = "";
    if (!a->manual.dev_channel && !a->manual.stored) {
        int n = manual_channels(&a->manual, &addr, onvif_n, notes, sizeof notes);
        if (n > 1) {
            if (ch > c->n_cameras) c->n_cameras = ch;
            c->cameras[ch - 1].addr = addr;
            manual_more(c, &a->manual, &addr, n, &text, where, sizeof where, notes, sizeof notes);
        }
    }
    if (g_stop) {                                   /* vigild is stopping: half a device is not saved */
        r.rc = DISC_EPROTO;
        snprintf(r.msg, sizeof r.msg, "stopped");
        goto out;
    }
    r.rc = save_cameras(text, gen, r.msg, sizeof r.msg);
    cam_addr_str(&addr, r.url, sizeof r.url);
    if (cam_is(&addr, "rtsp") && cam_addr_sub(&addr, &sub) == 0) {
        cam_addr_str(&sub, r.sub_url, sizeof r.sub_url);
        wipe(&sub, sizeof sub);
    }
    /* What was not added first: the message is short, and a long list of
     * channels must not push it out */
    if (r.rc == DISC_OK)
        snprintf(r.msg, sizeof r.msg, "added to channel %d%s%s%s", ch, notes, where[0] ? "; its other channels to " : "",
                 where[0] ? where + 2 : "");
out:
    job_result(0, &r);
    job_msg("%s", r.msg);
    if (cams) wipe(cams, strlen(cams));
    if (text) wipe(text, strlen(text));
    free(cams);
    free(text);
    wipe(&addr, sizeof addr);
    if (c) wipe(c, sizeof *c);
    free(c);
}

/* ---- editing a camera --------------------------------------------------------------------- */

int disc_manual_unredact(disc_manual_t *m, const cam_addr_t *stored, char *err, size_t errcap)
{
    if (strcmp(m->pass, SCHEMA_REDACTED) != 0) return 0;
    /* The channel's camera, whatever of it the edit changed: a new address
     * (port, protocol, user) keeps the password, as config_put_json keeps
     * it for the same channel (docs/api.md, Camera passwords). The user
     * editing it may change the camera anyway (permission `cameras`). */
    if (strlen(stored->password) >= sizeof m->pass) {
        snprintf(err, errcap, "the stored password is too long for this form");
        return -1;
    }
    snprintf(m->pass, sizeof m->pass, "%s", stored->password);
    return 0;
}

disc_rc_t disc_edit_camera(const disc_manual_t *m, int channel, const char *name, char *err, size_t errcap)
{
    vigil_config_t *c = malloc(sizeof *c);
    disc_manual_t *mm = m ? malloc(sizeof *mm) : NULL;
    char *cams = NULL, *text = NULL;
    cam_addr_t addr = { 0 };
    disc_rc_t rc = DISC_EPROTO;
    err[0] = 0;
    if (!c || (m && !mm)) {
        snprintf(err, errcap, "out of memory");
        goto out;
    }
    unsigned gen = config_get(c);
    if (channel < 1 || channel > g_max_ch || channel > c->n_cameras || !c->cameras[channel - 1].addr.protocol[0]) {
        rc = DISC_EINVAL;
        snprintf(err, errcap, "channel %d has no camera", channel);
        goto out;
    }
    if (name && strlen(name) >= sizeof c->cameras[0].name) {
        rc = DISC_EINVAL;
        snprintf(err, errcap, "the name is too long");
        goto out;
    }
    const config_camera_t *cam = &c->cameras[channel - 1];
    if (mm) {
        *mm = *m;
        if (disc_manual_unredact(mm, &cam->addr, err, errcap) < 0) {
            rc = DISC_EINVAL;
            goto out;
        }
        rc = disc_manual_addr(mm, &addr, err, errcap);
        if (rc != DISC_OK) goto out;
        /* ONVIF sets its device service as adding does; the others keep
         * theirs (on the camera's host, wherever that is now). */
        manual_onvif(mm, &addr);
        /* Its sub-stream taken as its main one is not the window's to
         * show: kept while the protocol is the same. */
        if (cam_stream_sub(&cam->addr) && cam_is(&cam->addr, addr.protocol))
            snprintf(addr.stream, sizeof addr.stream, "sub");
    }
    cams = config_get_json("cameras", 0);
    text = cams ? disc_cameras_edit(cams, channel, mm ? &addr : NULL, name ? name : cam->name,
                                    mm && mm->kind == DISC_MANUAL_ONVIF)
                : NULL;
    if (!text) {
        rc = DISC_EPROTO;
        snprintf(err, errcap, "out of memory");
        goto out;
    }
    rc = save_cameras(text, gen, err, errcap);
out:
    if (cams) wipe(cams, strlen(cams));
    if (text) wipe(text, strlen(text));
    free(cams);
    free(text);
    wipe(&addr, sizeof addr);
    if (mm) wipe(mm, sizeof *mm);
    free(mm);
    if (c) wipe(c, sizeof *c);
    free(c);
    return rc;
}

static void run_edit(job_args_t *a)
{
    disc_result_t r = { .done = 1, .channel = a->channel };
    snprintf(r.key, sizeof r.key, "%.23s", a->manual.host);
    snprintf(r.ip, sizeof r.ip, "%.15s", a->manual.host);
    job_msg("saving channel %d", a->channel);
    r.rc = disc_edit_camera(a->keep ? NULL : &a->manual, a->channel, a->name, r.msg, sizeof r.msg);
    if (r.rc == DISC_OK) snprintf(r.msg, sizeof r.msg, "channel %d saved", a->channel);
    job_result(0, &r);
    job_msg("%s", r.msg);
}

/* Is the configured host `host` the device at `ip`: the same address, or
 * a name that resolves to it. */
static int host_is(const char *host, const char *ip)
{
    if (!strcmp(host, ip)) return 1;
    struct in_addr a;
    if (!*host || inet_pton(AF_INET, host, &a) == 1) return 0;     /* another address */
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *res = NULL;
    if (getaddrinfo(host, NULL, &hints, &res) != 0) return 0;
    int same = 0;
    for (const struct addrinfo *r = res; r && !same; r = r->ai_next) {
        char t[INET_ADDRSTRLEN];
        same = inet_ntop(AF_INET, &((const struct sockaddr_in *)r->ai_addr)->sin_addr, t, sizeof t) && !strcmp(t, ip);
    }
    freeaddrinfo(res);
    return same;
}

/* The cameras whose device is `d`, logging in as `user` with the password
 * just changed (`oldpw`: a channel with another password there logs in
 * with another account, as Hikvision's ONVIF user beside its admin), take
 * `newpw`, saved over the configuration they were read from (read again
 * if another save came between). The channels changed (1-based) into
 * `chs`; their count, or -1 (not saved). */
static int follow_password(const disc_device_t *d, const char *user, const char *oldpw, const char *newpw, int *chs,
                           int max)
{
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return -1;
    int rc = -1;
    for (int tries = 0; tries < 3; ++tries) {
        unsigned gen = config_get(c);
        int n = 0;
        for (int i = 0; i < c->n_cameras && i < CHANNEL_MAX; ++i) {
            cam_addr_t *a = &c->cameras[i].addr;
            const char *u = a->user[0] ? a->user : "admin";
            if (!a->protocol[0] || strcmp(u, user) || strcmp(a->password, oldpw) || !host_is(a->host, d->ip)) continue;
            snprintf(a->password, sizeof a->password, "%s", newpw);
            if (n < max) chs[n] = i + 1;
            ++n;
        }
        rc = n;
        if (!n) break;
        schema_errors_t e = { 0 };
        config_rc_t r = config_replace_at(c, gen, &e);
        if (r == CONFIG_ESTALE) {
            rc = -1;
            continue;
        }
        if (r != CONFIG_OK && r != CONFIG_EUNSYNCED) rc = -1;
        break;
    }
    secret_wipe(c, sizeof *c);
    free(c);
    return rc;
}

/* `secret` (at least 3 bytes) in a device's own words made "***": a
 * reply may say back what it was sent. */
static void redact(char *msg, const char *secret)
{
    size_t n = secret ? strlen(secret) : 0;
    if (n < 3) return;
    for (char *p = strstr(msg, secret); p; p = strstr(p + 3, secret)) {
        memmove(p + 3, p + n, strlen(p + n) + 1);
        memcpy(p, "***", 3);
    }
}

static void run_password(job_args_t *a)
{
    static const unsigned can = DISC_NETIP | DISC_DHIP | DISC_ONVIF;
    const char *user = a->user[0] ? a->user : "admin";
    char done_ip[DISC_JOB_MAX][16];
    int done_i[DISC_JOB_MAX], n_done = 0;
    for (int i = 0; i < a->n && !g_stop; ++i) {
        disc_result_t r = { 0 };
        disc_device_t d;
        snprintf(r.key, sizeof r.key, "%s", a->items[i].key);
        job_msg("%d of %d", i + 1, a->n);
        if (disc_auth_wait() > 0) {
            /* As a job started now would be: not one more try (and not
             * one more refusal counted: EAUTH would be). */
            r.rc = DISC_EINVAL;
            snprintf(r.msg, sizeof r.msg, "not tried: too many wrong passwords, try again later");
        } else if (!table_find(a->items[i].key, &d)) {
            r.rc = DISC_EINVAL;
            snprintf(r.msg, sizeof r.msg, "not found (search again)");
        } else {
            snprintf(r.ip, sizeof r.ip, "%s", d.ip);
            int dup = -1;
            for (int k = 0; k < n_done && dup < 0; ++k)
                if (!strcmp(done_ip[k], d.ip)) dup = done_i[k];
            if (dup >= 0) {
                /* Named twice (by address and by MAC): once is enough. */
                disc_result_t was;
                job_result_get(dup, &was);
                r.rc = was.rc == DISC_EAUTH ? DISC_EINVAL : was.rc;    /* one refusal, counted once */
                r.proto = was.proto;
                snprintf(r.msg, sizeof r.msg, "the same device as above");
                r.done = 1;
                job_result(i, &r);
                continue;
            }
            snprintf(done_ip[n_done], sizeof done_ip[n_done], "%s", d.ip);
            done_i[n_done++] = i;
            unsigned order[DISC_NPROTO];
            int no = proto_order(&d, a->proto, order);
            r.rc = DISC_EUNSUPPORTED;
            snprintf(r.msg, sizeof r.msg, "%s", a->proto ? "it did not answer that protocol" : "no protocol it answered can set it");
            for (int p = 0; p < no; ++p) {
                if (!(order[p] & can)) continue;
                char err[96] = "";
                r.proto = order[p];
                r.rc = order[p] == DISC_NETIP  ? disc_netip_set_password(&d, user, a->pass, a->newpw, err, sizeof err)
                     : order[p] == DISC_DHIP   ? disc_dahua_set_password(&d, user, a->pass, a->newpw, err, sizeof err)
                                               : disc_onvif_set_password(&d, user, a->pass, a->newpw, err, sizeof err);
                snprintf(r.msg, sizeof r.msg, "%s", err);
                /* A wrong password is wrong over the others too (and
                 * counts toward a lock-out): no other is tried. */
                if (r.rc == DISC_OK || r.rc == DISC_EAUTH || r.rc == DISC_EINVAL) break;
                if (r.rc == DISC_EUNSUPPORTED) continue;
                /* Failed on the way: the camera may have taken the new
                 * password before its answer was lost. Whether it is in
                 * force decides; the old one tried elsewhere only when it
                 * is not. */
                char e2[96] = "";
                disc_rc_t chk = disc_login_check(&d, order[p], user, a->newpw, e2, sizeof e2);
                if (chk == DISC_OK) {
                    r.rc = DISC_OK;
                    break;
                }
                if (chk != DISC_EAUTH) {
                    snprintf(r.msg, sizeof r.msg, "no answer after the change (%.40s): whether it took is not known, log in to see",
                             err);
                    break;
                }
            }
            if (r.rc == DISC_OK) {
                int chs[4], k = follow_password(&d, user, a->pass, a->newpw, chs, 4);
                if (k > 0) {
                    size_t l = (size_t)snprintf(r.msg, sizeof r.msg, "set; channel");
                    for (int j = 0; j < k && j < 4 && l < sizeof r.msg; ++j)
                        l += (size_t)snprintf(r.msg + l, sizeof r.msg - l, "%s %d", j ? "," : "", chs[j]);
                    if (l < sizeof r.msg) snprintf(r.msg + l, sizeof r.msg - l, " uses it now");
                    r.channel = chs[0];
                } else if (k < 0) {
                    /* Set on the camera, not here: its channel cannot log in
                     * any more until it is changed there too. */
                    r.rc = DISC_EPROTO;
                    snprintf(r.msg, sizeof r.msg, "set on the camera; its channel's password not saved here: change it there");
                } else {
                    snprintf(r.msg, sizeof r.msg, "set");
                }
            }
            redact(r.msg, a->newpw);
            redact(r.msg, a->pass);
        }
        r.done = 1;
        job_result(i, &r);
    }
    wipe(a->newpw, sizeof a->newpw);
    job_msg("done");
}

static void *job_main(void *arg)
{
    vg_thread_name("discovery");
    job_args_t *a = arg;
    with_config(a);
    switch (a->kind) {
    case DISC_JOB_SCAN:    run_scan(a); break;
    case DISC_JOB_IP:      run_ip(a); break;
    case DISC_JOB_TEST:    run_test(a); break;
    case DISC_JOB_ASSIGN:
        if (a->is_edit) run_edit(a);
        else if (a->is_manual) run_assign_manual(a);
        else run_assign(a);
        break;
    case DISC_JOB_AUTOADD: run_autoadd(a); break;
    case DISC_JOB_PASSWORD: run_password(a); break;
    default: break;
    }
    wipe(a, sizeof *a);
    free(a);
    pthread_mutex_lock(&g_lock);
    g_job.running = 0;
    g_job.progress = 100;
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

/* ---- starting jobs ------------------------------------------------------------------------- */

static job_args_t *args_new(disc_job_kind_t kind, const char *user, const char *pass)
{
    if (kind != DISC_JOB_SCAN && disc_auth_wait() > 0) {
        errno = EAGAIN;
        return NULL;
    }
    job_args_t *a = calloc(1, sizeof *a);
    if (!a) {
        errno = ENOMEM;
        return NULL;
    }
    a->kind = kind;
    if ((user && strlen(user) >= sizeof a->user) || (pass && strlen(pass) >= sizeof a->pass)) {
        free(a);
        errno = EINVAL;
        return NULL;
    }
    snprintf(a->user, sizeof a->user, "%s", user && *user ? user : "admin");
    snprintf(a->pass, sizeof a->pass, "%s", pass ? pass : "");
    return a;
}

int disc_scan(const disc_scan_opts_t *o)
{
    job_args_t *a = args_new(DISC_JOB_SCAN, NULL, NULL);
    if (!a) return -1;
    a->scan = *o;
    return job_start(a);
}

int disc_ip_job(const disc_ip_item_t *items, int n, const char *start, const char *mask, const char *gw,
                const char *user, const char *pass, int dry_run)
{
    uint32_t v;
    if (n < 1 || n > DISC_JOB_MAX || disc_mask_prefix(mask ? mask : "") < 1 ||
        (start && *start && disc_ip_parse(start, &v) < 0) || (gw && *gw && disc_ip_parse(gw, &v) < 0)) {
        errno = EINVAL;
        return -1;
    }
    job_args_t *a = args_new(DISC_JOB_IP, user, pass);
    if (!a) return -1;
    memcpy(a->items, items, (size_t)n * sizeof *items);
    a->n = n;
    a->dry_run = dry_run;
    snprintf(a->start, sizeof a->start, "%s", start ? start : "");
    snprintf(a->mask, sizeof a->mask, "%s", mask);
    snprintf(a->gw, sizeof a->gw, "%s", gw ? gw : "");
    return job_start(a);
}

int disc_password_job(const char *const *keys, int n, unsigned proto, const char *user, const char *pass,
                      const char *newpw)
{
    if (n < 1 || n > DISC_JOB_MAX || !keys || !newpw || !*newpw || strlen(newpw) >= CAM_PASS_MAX ||
        (proto & (proto - 1)) || (proto && !(proto & (DISC_NETIP | DISC_DHIP | DISC_ONVIF)))) {
        errno = EINVAL;
        return -1;
    }
    for (int i = 0; i < n; ++i)
        if (!keys[i] || !*keys[i] || strlen(keys[i]) >= sizeof ((disc_ip_item_t *)0)->key) {
            errno = EINVAL;
            return -1;
        }
    job_args_t *a = args_new(DISC_JOB_PASSWORD, user, pass);
    if (!a) return -1;
    for (int i = 0; i < n; ++i) snprintf(a->items[i].key, sizeof a->items[i].key, "%s", keys[i]);
    a->n = n;
    a->proto = proto;
    snprintf(a->newpw, sizeof a->newpw, "%s", newpw);
    return job_start(a);
}

int disc_assign_job(const char *key, int channel, unsigned proto, const char *user, const char *pass,
                    const char *name, int replace)
{
    if (!key || !*key || strlen(key) >= 24 || channel < 0 || channel > CHANNEL_MAX ||
        (proto & (proto - 1)) || (name && strlen(name) >= 32)) {
        errno = EINVAL;
        return -1;
    }
    job_args_t *a = args_new(DISC_JOB_ASSIGN, user, pass);
    if (!a) return -1;
    snprintf(a->key, sizeof a->key, "%s", key);
    snprintf(a->name, sizeof a->name, "%s", name ? name : "");
    a->channel = channel;
    a->proto = proto;
    a->replace = replace;
    return job_start(a);
}

static int manual_ok(const disc_manual_t *m)
{
    return (unsigned)m->kind < (unsigned)MANUAL_KINDS && (m->host[0] || (m->kind == DISC_MANUAL_HLS && m->main_path[0])) &&
           memchr(m->host, 0, sizeof m->host) &&
           memchr(m->user, 0, sizeof m->user) && memchr(m->pass, 0, sizeof m->pass) &&
           memchr(m->main_path, 0, sizeof m->main_path) && memchr(m->sub_path, 0, sizeof m->sub_path);
}

int disc_test_job(const disc_manual_t *m)
{
    if (!manual_ok(m)) {
        errno = EINVAL;
        return -1;
    }
    job_args_t *a = args_new(DISC_JOB_TEST, NULL, NULL);
    if (!a) return -1;
    a->manual = *m;
    return job_start(a);
}

int disc_assign_manual_job(const disc_manual_t *m, int channel, const char *name, int replace)
{
    if (!manual_ok(m) || channel < 0 || channel > CHANNEL_MAX || (name && strlen(name) >= 32)) {
        errno = EINVAL;
        return -1;
    }
    job_args_t *a = args_new(DISC_JOB_ASSIGN, NULL, NULL);
    if (!a) return -1;
    a->manual = *m;
    a->is_manual = 1;
    a->channel = channel;
    a->replace = replace;
    snprintf(a->name, sizeof a->name, "%s", name ? name : "");
    return job_start(a);
}

int disc_edit_manual_job(const disc_manual_t *m, int channel, const char *name)
{
    if ((m && !manual_ok(m)) || channel < 1 || channel > CHANNEL_MAX || (name && strlen(name) >= 32)) {
        errno = EINVAL;
        return -1;
    }
    job_args_t *a = args_new(DISC_JOB_ASSIGN, NULL, NULL);
    if (!a) return -1;
    if (m) a->manual = *m;
    a->is_edit = 1;
    a->keep = !m;
    a->channel = channel;
    snprintf(a->name, sizeof a->name, "%s", name ? name : "");
    return job_start(a);
}

int disc_autoadd_job(const char *user, const char *pass)
{
    job_args_t *a = args_new(DISC_JOB_AUTOADD, user, pass);
    if (!a) return -1;
    return job_start(a);
}
