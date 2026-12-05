/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ftp.c — the FTP client of ftp.h. */
#define _GNU_SOURCE
#include "ftp.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define SLICE_MS   200              /* how often a wait looks at *stop */
#define REPLY_MAX  512

struct ftp {
    int    ctl, data;
    int    timeout_ms;
    const volatile int *stop;
    struct sockaddr_storage peer;   /* the control connection's server */
    socklen_t peer_len;
    char   buf[1024];               /* the control connection's bytes not read yet */
    size_t have;
    char   reply[REPLY_MAX];        /* the last reply's last line */
    char   err[200];
    char   last_dir[256];           /* ftp_mkdirs's last */
    int    no_epsv;
};

static int stopped(const ftp_t *f) { return f->stop && *f->stop; }

static long long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* Wait for `ev` on fd until `deadline`. 1 ready, 0 timed out or stopped. */
static int wait_fd(const ftp_t *f, int fd, short ev, long long deadline)
{
    for (;;) {
        if (stopped(f)) return 0;
        long long left = deadline - now_ms();
        if (left <= 0) return 0;
        struct pollfd p = { .fd = fd, .events = ev };
        int r = poll(&p, 1, (int)(left < SLICE_MS ? left : SLICE_MS));
        if (r > 0) return 1;
        if (r < 0 && errno != EINTR) return 0;
    }
}

/* A TCP connection to `sa`, non-blocking from here on. fd or -1. */
static int connect_to(const ftp_t *f, const struct sockaddr *sa, socklen_t len)
{
    int fd = socket(sa->sa_family, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    fcntl(fd, F_SETFL, O_NONBLOCK);
    int rc = connect(fd, sa, len);
    if (rc < 0 && errno == EINPROGRESS) {
        int e = 0;
        socklen_t el = sizeof e;
        if (wait_fd(f, fd, POLLOUT, now_ms() + f->timeout_ms) &&
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &el) == 0 && e == 0)
            rc = 0;
        else
            errno = e ? e : stopped(f) ? EINTR : ETIMEDOUT;
    }
    if (rc < 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}

/* A send that crawls: the timeout from the last progress, but never
 * past the timeout plus the time `len` takes at MIN_BPS, so a server
 * taking a byte at a time cannot hold the one upload worker for long. */
#define MIN_BPS (16 * 1024)

static int send_all(ftp_t *f, int fd, const void *p, size_t len)
{
    const char *c = p;
    long long start = now_ms(), deadline = start + f->timeout_ms;
    long long end = start + f->timeout_ms + (long long)(len / MIN_BPS) * 1000;
    while (len) {
        if (now_ms() >= end) return -1;
        ssize_t n = send(fd, c, len, MSG_NOSIGNAL);
        if (n > 0) {
            c += n;
            len -= (size_t)n;
            deadline = now_ms() + f->timeout_ms;
            if (deadline > end) deadline = end;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && wait_fd(f, fd, POLLOUT, deadline)) continue;
        return -1;
    }
    return 0;
}

int ftp_reply_code(const char *line, int *more)
{
    if (more) *more = 0;
    for (int i = 0; i < 3; ++i)
        if (line[i] < '0' || line[i] > '9') return -1;
    if (line[3] != ' ' && line[3] != '-' && line[3] != 0) return -1;
    if (more) *more = line[3] == '-';
    return (line[0] - '0') * 100 + (line[1] - '0') * 10 + (line[2] - '0');
}

/* One line of the control connection (CR LF taken off) into `out`, by
 * `deadline`. 0, -1. */
static int read_line(ftp_t *f, char *out, size_t cap, long long deadline)
{
    for (;;) {
        char *nl = memchr(f->buf, '\n', f->have);
        if (nl) {
            size_t n = (size_t)(nl - f->buf);
            size_t k = n && f->buf[n - 1] == '\r' ? n - 1 : n;
            if (k >= cap) k = cap - 1;
            memcpy(out, f->buf, k);
            out[k] = 0;
            f->have -= n + 1;
            memmove(f->buf, nl + 1, f->have);
            return 0;
        }
        if (f->have == sizeof f->buf) f->have = 0;     /* a line this long: not FTP; dropped */
        if (!wait_fd(f, f->ctl, POLLIN, deadline)) return -1;
        ssize_t r = recv(f->ctl, f->buf + f->have, sizeof f->buf - f->have, 0);
        if (r == 0) return -1;
        if (r < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return -1;
        }
        f->have += (size_t)r;
    }
}

/* The next reply's code (its last line in f->reply), -1 when the
 * connection broke or timed out. A whole reply, however many lines, within
 * the timeout and REPLY_LINES lines: a server that keeps talking does not
 * hold the upload worker. */
#define REPLY_LINES 200

static int reply(ftp_t *f)
{
    char line[REPLY_MAX];
    int more = 0, code = -1, lines = 1;
    long long deadline = now_ms() + f->timeout_ms;
    if (read_line(f, line, sizeof line, deadline) < 0 || (code = ftp_reply_code(line, &more)) < 0) return -1;
    snprintf(f->reply, sizeof f->reply, "%s", line);
    while (more) {
        /* RFC 959: the lines of a multi-line reply end with "<code> ". */
        if (++lines > REPLY_LINES || read_line(f, line, sizeof line, deadline) < 0) return -1;
        int m2, c2 = ftp_reply_code(line, &m2);
        if (c2 == code && !m2) {
            more = 0;
            snprintf(f->reply, sizeof f->reply, "%s", line);
        }
    }
    return code;
}

static int has_break(const char *s) { return s && strpbrk(s, "\r\n") != NULL; }

/* Send "cmd arg" and read the reply: its code, or -1 (f->err set). The
 * password's command is never in f->err. */
static int cmd(ftp_t *f, const char *verb, const char *arg)
{
    char line[600];
    int n = snprintf(line, sizeof line, "%s%s%s\r\n", verb, arg ? " " : "", arg ? arg : "");
    if (n < 0 || (size_t)n >= sizeof line) {
        snprintf(f->err, sizeof f->err, "%s: too long", verb);
        return -1;
    }
    int rc = send_all(f, f->ctl, line, (size_t)n) < 0 ? -1 : reply(f);
    memset(line, 0, sizeof line);
    if (rc < 0)
        snprintf(f->err, sizeof f->err, "%s: %s", verb,
                 stopped(f) ? "stopped" : "the server did not answer (connection lost or timed out)");
    return rc;
}

/* "<verb> <arg>: <the server's reply>" as the error. */
static void refused(ftp_t *f, const char *verb, const char *arg)
{
    snprintf(f->err, sizeof f->err, "%s%s%.60s: %.120s", verb, arg ? " " : "", arg ? arg : "", f->reply);
}

const char *ftp_error(const ftp_t *f) { return f ? f->err : ""; }

ftp_t *ftp_open(const ftp_opts_t *o, int *rc, char *err, size_t cap)
{
    *rc = FTP_ECONN;
    const char *user = o->user && *o->user ? o->user : "anonymous";
    const char *pass = o->user && *o->user ? (o->password ? o->password : "") : "vigil@";
    if (!o->host || !*o->host || has_break(o->host) || has_break(user) || has_break(pass)) {
        *rc = FTP_ELOGIN;
        snprintf(err, cap, "no server, or a line break in the server, user or password");
        return NULL;
    }
    ftp_t *f = calloc(1, sizeof *f);
    if (!f) {
        snprintf(err, cap, "out of memory");
        return NULL;
    }
    f->ctl = f->data = -1;
    f->timeout_ms = o->timeout_ms > 0 ? o->timeout_ms : 10000;
    f->stop = o->stop;
    int port = o->port > 0 ? o->port : FTP_PORT;
    char ps[8];
    snprintf(ps, sizeof ps, "%d", port);
    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM }, *ai = NULL;
    if (getaddrinfo(o->host, ps, &hints, &ai) != 0 || !ai) {
        snprintf(err, cap, "cannot resolve %s", o->host);
        free(f);
        return NULL;
    }
    int e = 0;
    for (struct addrinfo *a = ai; a && f->ctl < 0; a = a->ai_next) {
        f->ctl = connect_to(f, a->ai_addr, a->ai_addrlen);
        if (f->ctl >= 0) {
            memcpy(&f->peer, a->ai_addr, a->ai_addrlen);
            f->peer_len = a->ai_addrlen;
        } else {
            e = errno;
        }
    }
    freeaddrinfo(ai);
    if (f->ctl < 0) {
        snprintf(err, cap, "cannot connect to %s:%d: %s", o->host, port,
                 e == EINTR ? "stopped" : e == ETIMEDOUT ? "no answer" : strerror(e));
        free(f);
        return NULL;
    }
    int c = reply(f);
    if (c != 220) {
        if (c < 0) snprintf(err, cap, "%s:%d: no greeting from an FTP server", o->host, port);
        else snprintf(err, cap, "%s:%d: %.150s", o->host, port, f->reply);
        ftp_close(f);
        return NULL;
    }
    c = cmd(f, "USER", user);
    if (c == 331 || c == 332) c = cmd(f, "PASS", pass);
    if (c != 230 && c != 202) {
        *rc = c < 0 ? FTP_ECONN : FTP_ELOGIN;
        if (c < 0) snprintf(err, cap, "%s", f->err);
        else snprintf(err, cap, "login as %.40s refused: %.140s", user, f->reply);
        ftp_close(f);
        return NULL;
    }
    c = cmd(f, "TYPE", "I");
    if (c != 200) {
        *rc = c < 0 ? FTP_ECONN : FTP_ELOGIN;
        if (c < 0) snprintf(err, cap, "%s", f->err);
        else snprintf(err, cap, "binary transfers refused: %.150s", f->reply);
        ftp_close(f);
        return NULL;
    }
    *rc = FTP_OK;
    return f;
}

void ftp_close(ftp_t *f)
{
    if (!f) return;
    if (f->data >= 0) close(f->data);
    if (f->ctl >= 0) {
        /* A goodbye, but no waiting long for its answer. */
        f->timeout_ms = 1000;
        cmd(f, "QUIT", NULL);
        close(f->ctl);
    }
    memset(f, 0, sizeof *f);
    free(f);
}

int ftp_mkdirs(ftp_t *f, const char *dir)
{
    if (!dir || !*dir || !strcmp(dir, f->last_dir)) return 0;
    if (has_break(dir)) {
        snprintf(f->err, sizeof f->err, "a line break in %.60s", dir);
        return FTP_EFILE;
    }
    char part[256];
    size_t len = strlen(dir);
    if (len >= sizeof part) {
        snprintf(f->err, sizeof f->err, "path too long");
        return FTP_EFILE;
    }
    for (size_t i = 1; i <= len; ++i) {
        if (i < len && dir[i] != '/') continue;
        memcpy(part, dir, i);
        part[i] = 0;
        if (!strcmp(part, "/") || (i > 0 && part[i - 1] == '/')) continue;
        /* 257 made; 550 (or 521) there already, or not allowed: STOR tells. */
        if (cmd(f, "MKD", part) < 0) return FTP_ECONN;
    }
    snprintf(f->last_dir, sizeof f->last_dir, "%s", dir);
    return 0;
}

/* The data connection: EPSV, else PASV; to the control connection's
 * server. 0 or FTP_ECONN / FTP_EFILE. */
static int open_data(ftp_t *f)
{
    int c = -1, port = -1;
    if (!f->no_epsv) {
        c = cmd(f, "EPSV", NULL);
        if (c < 0) return FTP_ECONN;
        if (c == 229) port = ftp_pasv_port(f->reply, 1);
        else f->no_epsv = 1;
    }
    if (port < 0) {
        c = cmd(f, "PASV", NULL);
        if (c < 0) return FTP_ECONN;
        if (c == 227) port = ftp_pasv_port(f->reply, 0);
    }
    if (port <= 0) {
        refused(f, "passive mode", NULL);
        return FTP_ECONN;
    }
    struct sockaddr_storage sa = f->peer;
    if (sa.ss_family == AF_INET) ((struct sockaddr_in *)&sa)->sin_port = htons((uint16_t)port);
    else if (sa.ss_family == AF_INET6) ((struct sockaddr_in6 *)&sa)->sin6_port = htons((uint16_t)port);
    f->data = connect_to(f, (struct sockaddr *)&sa, f->peer_len);
    if (f->data < 0) {
        snprintf(f->err, sizeof f->err, "data connection to port %d: %s", port, strerror(errno));
        return FTP_ECONN;
    }
    return 0;
}

int ftp_put_begin(ftp_t *f, const char *path)
{
    if (!path || !*path || has_break(path)) {
        snprintf(f->err, sizeof f->err, "no path, or a line break in it");
        return FTP_EFILE;
    }
    int rc = open_data(f);
    if (rc) return rc;
    int c = cmd(f, "STOR", path);
    if (c == 125 || c == 150) return 0;
    close(f->data);
    f->data = -1;
    if (c < 0) return FTP_ECONN;
    refused(f, "STOR", path);
    /* 4xx: for now (a full disk, busy); 5xx: this file; either way the file's. */
    return FTP_EFILE;
}

int ftp_put_write(ftp_t *f, const void *p, size_t len)
{
    if (f->data < 0) return FTP_EFILE;
    if (send_all(f, f->data, p, len) < 0) {
        snprintf(f->err, sizeof f->err, "sending: %s", stopped(f) ? "stopped" : "the data connection broke");
        close(f->data);
        f->data = -1;
        return FTP_ECONN;
    }
    return 0;
}

int ftp_put_end(ftp_t *f)
{
    int had = f->data >= 0;
    if (had) {
        close(f->data);
        f->data = -1;
    }
    int c = reply(f);
    if (c < 0) {
        snprintf(f->err, sizeof f->err, "the end of the transfer: the server did not answer");
        return FTP_ECONN;
    }
    if (!had) return FTP_EFILE;     /* the write's error stays */
    if (c == 226 || c == 250) return 0;
    refused(f, "transfer", NULL);
    return FTP_EFILE;
}

int ftp_delete(ftp_t *f, const char *path)
{
    if (has_break(path)) return FTP_EFILE;
    int c = cmd(f, "DELE", path);
    if (c < 0) return FTP_ECONN;
    if (c == 250 || c == 200) return 0;
    refused(f, "DELE", path);
    return FTP_EFILE;
}

int ftp_pasv_port(const char *r, int epsv)
{
    if (epsv) {
        /* "(|||port|)": any delimiter, the same four times. */
        const char *p = strchr(r, '(');
        if (!p || !p[1]) return -1;
        char d = p[1];
        if (p[2] != d || p[3] != d) return -1;
        char *end;
        long v = strtol(p + 4, &end, 10);
        return end != p + 4 && *end == d && v > 0 && v < 65536 ? (int)v : -1;
    }
    /* h1,h2,h3,h4,p1,p2 after the code, in brackets or not. */
    const char *p = r + 3;
    while (*p && (*p < '0' || *p > '9')) ++p;
    int v[6], n = 0;
    while (*p && n < 6) {
        char *end;
        long x = strtol(p, &end, 10);
        if (end == p || x < 0 || x > 255) return -1;
        v[n++] = (int)x;
        p = end;
        if (n < 6) {
            if (*p != ',') return -1;
            ++p;
        }
    }
    if (n != 6) return -1;
    int port = v[4] * 256 + v[5];
    return port > 0 ? port : -1;
}
