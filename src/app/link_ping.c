/* SPDX-License-Identifier: GPL-3.0-or-later */
/* link_ping.c — Channels -> Diag: a camera's link probed (link_ping.h).
 *
 * A session per link: the worker owns it and frees it when it ends; stop
 * only tells it to and forgets it, so the UI never waits for a probe. What
 * the UI reads is under one lock: the session shown (g_cur) and its ring.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/ip_icmp.h>
#include <arpa/inet.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "link_ping.h"
#include "link_stats.h"
#include "log.h"
#include "vg_thread.h"

_Static_assert(UI_DIAG_HIST == LINK_HIST, "the window the page shows is the ring");

typedef struct {
    volatile int stop;
    char         host[64];
    int          port;
    /* under g_mu */
    link_ring_t  ring;
    char         method[40], note[96], error[96], target[64];
    unsigned     gen;
} sess_t;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static sess_t         *g_cur;
static int             g_allow_icmp = 1;

void link_ping_allow_icmp(int on) { g_allow_icmp = on; }

static long long mono_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
}

/* Waits on `fd` for `ev` until `deadline` (mono µs), in slices so a stop
 * is seen: 1 ready, 0 timed out or stopped, -1 error. */
static int wait_fd(int fd, short ev, long long deadline, const volatile int *stop)
{
    for (;;) {
        long long left = deadline - mono_us();
        if (left <= 0 || *stop) return 0;
        struct pollfd p = { fd, ev, 0 };
        int rc = poll(&p, 1, left > 100000 ? 100 : (int)((left + 999) / 1000));
        if (rc > 0) return 1;
        if (rc < 0 && errno != EINTR) return -1;
    }
}

/* ---- ICMP ------------------------------------------------------------------------------ */

typedef struct {
    int                fd;
    int                raw;             /* a raw socket: IP headers, everyone's replies */
    uint16_t           id, seq;
    struct sockaddr_in to;
} icmp_t;

static uint16_t csum(const void *p, size_t n)
{
    const uint8_t *b = p;
    uint32_t s = 0;
    for (size_t i = 0; i + 1 < n; i += 2) s += (uint32_t)(b[i] << 8 | b[i + 1]);
    if (n & 1) s += (uint32_t)b[n - 1] << 8;
    while (s >> 16) s = (s & 0xffff) + (s >> 16);
    return htons((uint16_t)~s);
}

/* An ICMP socket: unprivileged first, raw next. 0, or -1 with why. */
static int icmp_open(icmp_t *k, char *why, size_t cap)
{
    memset(k, 0, sizeof *k);
    k->fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, IPPROTO_ICMP);
    if (k->fd >= 0) return 0;
    int e1 = errno;
    k->fd = socket(AF_INET, SOCK_RAW | SOCK_CLOEXEC, IPPROTO_ICMP);
    if (k->fd >= 0) {
        k->raw = 1;
        k->id = (uint16_t)(getpid() ^ (uintptr_t)k);
        return 0;
    }
    int e2 = errno;
    snprintf(why, cap, "no ICMP socket here (%s; raw: %s)", strerror(e1), strerror(e2));
    return -1;
}

/* One echo: the round trip in µs, or -1 (lost: `err` says why when known). */
static int32_t icmp_probe(icmp_t *k, const volatile int *stop, char *err, size_t cap)
{
    uint8_t pkt[sizeof(struct icmphdr) + 32];
    memset(pkt, 0, sizeof pkt);
    struct icmphdr *h = (struct icmphdr *)pkt;
    h->type = ICMP_ECHO;
    h->un.echo.id = htons(k->id);
    h->un.echo.sequence = htons(++k->seq);
    memcpy(pkt + sizeof *h, "vigil link check", 16);
    h->checksum = csum(pkt, sizeof pkt);    /* a ping socket fills its own */
    long long t0 = mono_us(), deadline = t0 + LINK_PING_TIMEOUT_MS * 1000LL;
    if (sendto(k->fd, pkt, sizeof pkt, 0, (const struct sockaddr *)&k->to, sizeof k->to) < 0) {
        snprintf(err, cap, "send: %s", strerror(errno));
        return -1;
    }
    for (;;) {
        int w = wait_fd(k->fd, POLLIN, deadline, stop);
        if (w <= 0) {
            if (w == 0 && !*stop) snprintf(err, cap, "no answer in %d ms", LINK_PING_TIMEOUT_MS);
            return -1;
        }
        uint8_t buf[1500];
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        ssize_t n = recvfrom(k->fd, buf, sizeof buf, MSG_DONTWAIT, (struct sockaddr *)&from, &fl);
        long long t1 = mono_us();
        if (n < 0) {
            if (errno == EAGAIN || errno == EINTR) continue;
            snprintf(err, cap, "%s", strerror(errno));      /* a ping socket's "host unreachable" */
            return -1;
        }
        size_t off = 0;
        if (k->raw) {
            if (n < 20 || from.sin_addr.s_addr != k->to.sin_addr.s_addr) continue;
            off = (size_t)(buf[0] & 0x0f) * 4;
        }
        if ((size_t)n < off + sizeof(struct icmphdr)) continue;
        const struct icmphdr *r = (const struct icmphdr *)(buf + off);
        if (r->type == ICMP_ECHOREPLY && ntohs(r->un.echo.sequence) == k->seq &&
            (!k->raw || ntohs(r->un.echo.id) == k->id))
            return (int32_t)(t1 - t0);
        if (k->raw && r->type == ICMP_DEST_UNREACH) {
            snprintf(err, cap, "destination unreachable (code %d)", r->code);
            return -1;
        }
    }
}

/* ---- TCP ------------------------------------------------------------------------------- */

/* The time a connection to `to` takes to be answered (accepted or
 * refused), or -1. */
static int32_t tcp_probe(const struct sockaddr_in *to, const volatile int *stop, char *err, size_t cap)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        snprintf(err, cap, "socket: %s", strerror(errno));
        return -1;
    }
    long long t0 = mono_us();
    int rc = connect(fd, (const struct sockaddr *)to, sizeof *to), e = rc == 0 ? 0 : errno;
    if (e == EINPROGRESS) {
        int w = wait_fd(fd, POLLOUT, t0 + LINK_PING_TIMEOUT_MS * 1000LL, stop);
        socklen_t l = sizeof e;
        if (w <= 0) e = ETIMEDOUT;
        else if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &l) < 0) e = errno;
    }
    long long t1 = mono_us();
    /* Reset, not closed politely: no TIME_WAIT on either side. */
    struct linger lg = { 1, 0 };
    setsockopt(fd, SOL_SOCKET, SO_LINGER, &lg, sizeof lg);
    close(fd);
    if (e == 0 || e == ECONNREFUSED) return (int32_t)(t1 - t0);
    if (e == ETIMEDOUT) snprintf(err, cap, "no answer in %d ms", LINK_PING_TIMEOUT_MS);
    else snprintf(err, cap, "%s", strerror(e));
    return -1;
}

/* ---- the worker ------------------------------------------------------------------------- */

static void set_text(sess_t *s, char *field, size_t cap, const char *text)
{
    pthread_mutex_lock(&g_mu);
    snprintf(field, cap, "%s", text);
    ++s->gen;
    pthread_mutex_unlock(&g_mu);
}

static void *worker(void *arg)
{
    vg_thread_name("ping");
    sess_t *s = arg;
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons((uint16_t)s->port) };
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *ai = NULL;
    char why[96] = "";
    icmp_t k = { .fd = -1 };
    int icmp = 0;
    if (inet_pton(AF_INET, s->host, &to.sin_addr) != 1) {
        int rc = getaddrinfo(s->host, NULL, &hints, &ai);
        if (rc != 0 || !ai) {
            snprintf(why, sizeof why, "%s: %s", s->host, gai_strerror(rc));
            set_text(s, s->error, sizeof s->error, why);
            goto out;
        }
        to.sin_addr = ((const struct sockaddr_in *)ai->ai_addr)->sin_addr;
        freeaddrinfo(ai);
    }
    char addr[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &to.sin_addr, addr, sizeof addr);
    if (!g_allow_icmp) snprintf(why, sizeof why, "ICMP not allowed in this build");
    else if (icmp_open(&k, why, sizeof why) == 0) icmp = 1;
    pthread_mutex_lock(&g_mu);
    snprintf(s->target, sizeof s->target, "%s", addr);
    if (icmp) snprintf(s->method, sizeof s->method, "ICMP echo");
    else snprintf(s->method, sizeof s->method, "TCP connect to port %d", s->port);
    snprintf(s->note, sizeof s->note, "%s", icmp ? "" : why);
    ++s->gen;
    pthread_mutex_unlock(&g_mu);
    if (icmp) k.to = to;
    vg_log("diag: %s by %s%s%s", addr, icmp ? "ICMP" : "TCP", icmp ? "" : ": ", icmp ? "" : why);

    long long next = mono_us();
    while (!s->stop) {
        char err[96] = "";
        int32_t rtt = icmp ? icmp_probe(&k, &s->stop, err, sizeof err) : tcp_probe(&to, &s->stop, err, sizeof err);
        if (s->stop) break;
        pthread_mutex_lock(&g_mu);
        link_ring_add(&s->ring, rtt);
        snprintf(s->error, sizeof s->error, "%s", rtt < 0 ? err : "");
        ++s->gen;
        pthread_mutex_unlock(&g_mu);
        next += LINK_PING_EVERY_MS * 1000LL;
        long long now = mono_us();
        if (next < now) next = now;         /* a probe that took its whole time: the next at once */
        while (!s->stop && mono_us() < next) usleep(50000);
    }
out:
    if (k.fd >= 0) close(k.fd);
    pthread_mutex_lock(&g_mu);
    if (g_cur == s) g_cur = NULL;
    pthread_mutex_unlock(&g_mu);
    free(s);
    return NULL;
}

static unsigned g_seq;                  /* +1 a start, under g_mu */

unsigned link_ping_seq(void)
{
    pthread_mutex_lock(&g_mu);
    unsigned v = g_cur ? g_seq : 0;
    pthread_mutex_unlock(&g_mu);
    return v;
}

void link_ping_stop_seq(unsigned seq)
{
    pthread_mutex_lock(&g_mu);
    if (g_cur && g_seq == seq) {
        g_cur->stop = 1;
        g_cur = NULL;
    }
    pthread_mutex_unlock(&g_mu);
}

void link_ping_stop(void)
{
    pthread_mutex_lock(&g_mu);
    if (g_cur) g_cur->stop = 1;         /* the worker frees it */
    g_cur = NULL;
    pthread_mutex_unlock(&g_mu);
}

int link_ping_start(const char *host, int port, char *err, size_t cap)
{
    link_ping_stop();
    if (!host || !*host || strlen(host) >= sizeof ((sess_t *)0)->host || port <= 0 || port > 65535) {
        snprintf(err, cap, "no address to probe");
        return -1;
    }
    sess_t *s = calloc(1, sizeof *s);
    if (!s) {
        snprintf(err, cap, "out of memory");
        return -1;
    }
    snprintf(s->host, sizeof s->host, "%s", host);
    s->port = port;
    link_ring_init(&s->ring);
    snprintf(s->target, sizeof s->target, "%s", host);
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&at, 64 * 1024);
    pthread_t t;
    pthread_mutex_lock(&g_mu);
    g_cur = s;
    ++g_seq;
    int rc = pthread_create(&t, &at, worker, s);
    if (rc != 0) g_cur = NULL;
    pthread_mutex_unlock(&g_mu);
    pthread_attr_destroy(&at);
    if (rc != 0) {
        free(s);
        snprintf(err, cap, "no thread: %s", strerror(rc));
        return -1;
    }
    return 0;
}

void link_ping_get(ui_diag_t *out)
{
    memset(out, 0, sizeof *out);
    out->min_us = out->avg_us = out->max_us = out->jitter_us = -1;
    pthread_mutex_lock(&g_mu);
    sess_t *s = g_cur;
    if (s) {
        out->running = 1;
        snprintf(out->method, sizeof out->method, "%s", s->method);
        snprintf(out->note, sizeof out->note, "%s", s->note);
        snprintf(out->target, sizeof out->target, "%s", s->target);
        snprintf(out->error, sizeof out->error, "%s", s->error);
        link_sum_t sum;
        link_ring_sum(&s->ring, &sum);
        out->sent = sum.sent;
        out->lost = sum.lost;
        out->min_us = sum.min_us;
        out->avg_us = sum.avg_us;
        out->max_us = sum.max_us;
        out->jitter_us = sum.jitter_us;
        out->loss_permille = sum.loss_permille;
        out->n = link_ring_get(&s->ring, out->rtt_us, UI_DIAG_HIST);
        out->gen = s->gen;
    }
    pthread_mutex_unlock(&g_mu);
}
