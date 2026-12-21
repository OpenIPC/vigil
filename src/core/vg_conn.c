/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vg_conn.c — a TCP connection, plain or in TLS (vg_conn.h). */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>

#include "net.h"
#include "vg_conn.h"
#include "vg_random.h"

#ifdef VIGIL_HAVE_TLS
#include <mbedtls/error.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#if defined(MBEDTLS_PSA_CRYPTO_C)
#include <psa/crypto.h>
#endif
#endif

#define CA_BUNDLE "/etc/ssl/certs/ca-certificates.crt"

struct vg_conn {
    int fd;
    int tls;
    int sys_err;                        /* the socket's last errno, for TLS's errors */
#ifdef VIGIL_HAVE_TLS
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config  conf;
#endif
};

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

#ifdef VIGIL_HAVE_TLS

/* The CA bundle, shared by the connections open (vg_conn.h). */
static pthread_mutex_t   g_ca_mu = PTHREAD_MUTEX_INITIALIZER;
static mbedtls_x509_crt  g_ca;
static int               g_ca_users, g_ca_loaded, g_psa;

static int ca_take(char *err, size_t cap)
{
    pthread_mutex_lock(&g_ca_mu);
    /* TLS 1.3 (and mbedTLS built for PSA) wants PSA's crypto started; a
     * build without it (OpenIPC's mbedtls-openipc) has none to start. */
    if (!g_psa) {
#if defined(MBEDTLS_PSA_CRYPTO_C)
        if (psa_crypto_init() != PSA_SUCCESS) {
            pthread_mutex_unlock(&g_ca_mu);
            snprintf(err, cap, "TLS: the crypto library will not start");
            return -1;
        }
#endif
        g_psa = 1;
    }
    if (!g_ca_loaded) {
        const char *path = getenv("VIGIL_TLS_CA");
        if (!path || !*path) path = CA_BUNDLE;
        mbedtls_x509_crt_init(&g_ca);
        int rc = mbedtls_x509_crt_parse_file(&g_ca, path);
        /* rc > 0: that many certificates in it did not parse (an odd one
         * in a system bundle), the rest are used. */
        if (rc < 0 || !g_ca.version) {
            mbedtls_x509_crt_free(&g_ca);
            pthread_mutex_unlock(&g_ca_mu);
            snprintf(err, cap, "TLS: no CA certificates in %s to check the server with", path);
            return -1;
        }
        g_ca_loaded = 1;
    }
    ++g_ca_users;
    pthread_mutex_unlock(&g_ca_mu);
    return 0;
}

static void ca_give(void)
{
    pthread_mutex_lock(&g_ca_mu);
    if (g_ca_users > 0 && --g_ca_users == 0 && g_ca_loaded) {
        mbedtls_x509_crt_free(&g_ca);
        g_ca_loaded = 0;
    }
    pthread_mutex_unlock(&g_ca_mu);
}

static int rng(void *u, unsigned char *out, size_t n)
{
    (void)u;
    return vg_random(out, n, VG_RAND_STRONG) == 0 ? 0 : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}

/* Sends never block: the socket's 5 s SO_SNDTIMEO would hold a stop (a
 * settings change joining the pushes) that long, on every send and on the
 * close-notify. The callers' poll and deadline loops do the waiting. */
static int bio_send(void *u, const unsigned char *buf, size_t n)
{
    vg_conn_t *c = u;
    ssize_t k = send(c->fd, buf, n, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (k >= 0) return (int)k;
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return MBEDTLS_ERR_SSL_WANT_WRITE;
    c->sys_err = errno;
    return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}

static int bio_recv(void *u, unsigned char *buf, size_t n)
{
    vg_conn_t *c = u;
    ssize_t k = recv(c->fd, buf, n, 0);
    if (k >= 0) return (int)k;
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return MBEDTLS_ERR_SSL_WANT_READ;
    c->sys_err = errno;
    return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}

static void tls_err(const vg_conn_t *c, int rc, const char *what, char *err, size_t cap)
{
    if (rc == MBEDTLS_ERR_SSL_INTERNAL_ERROR && c->sys_err) {
        snprintf(err, cap, "%s: %s", what, strerror(c->sys_err));
        return;
    }
    char t[96];
    mbedtls_strerror(rc, t, sizeof t);
    snprintf(err, cap, "TLS %s: %s", what, t);
}

static int tls_start(vg_conn_t *c, const char *host, int64_t deadline, const volatile int *stop, char *err,
                     size_t cap)
{
    if (ca_take(err, cap) < 0) return -1;
    c->tls = 1;
    mbedtls_ssl_init(&c->ssl);
    mbedtls_ssl_config_init(&c->conf);
    int rc = mbedtls_ssl_config_defaults(&c->conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                         MBEDTLS_SSL_PRESET_DEFAULT);
    if (rc) {
        tls_err(c, rc, "set-up", err, cap);
        return -1;
    }
    mbedtls_ssl_conf_authmode(&c->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&c->conf, &g_ca, NULL);
    mbedtls_ssl_conf_rng(&c->conf, rng, NULL);
    if ((rc = mbedtls_ssl_setup(&c->ssl, &c->conf)) || (rc = mbedtls_ssl_set_hostname(&c->ssl, host))) {
        tls_err(c, rc, "set-up", err, cap);
        return -1;
    }
    mbedtls_ssl_set_bio(&c->ssl, c, bio_send, bio_recv, NULL);
    while ((rc = mbedtls_ssl_handshake(&c->ssl)) != 0) {
        if (rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE) {
            uint32_t v = mbedtls_ssl_get_verify_result(&c->ssl);
            if (rc == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED && v) {
                char t[160];
                mbedtls_x509_crt_verify_info(t, sizeof t, "", v);
                t[strcspn(t, "\n")] = 0;
                snprintf(err, cap, "TLS: the server's certificate is not trusted (%s)", t);
            } else {
                tls_err(c, rc, "handshake", err, cap);
            }
            return -1;
        }
        if ((stop && *stop) || now_ms() > deadline) {
            snprintf(err, cap, (stop && *stop) ? "TLS handshake: stopped" : "TLS handshake: timed out");
            return -1;
        }
        if (rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
            struct pollfd pf = { .fd = c->fd, .events = POLLOUT };
            poll(&pf, 1, 200);
        }
    }
    return 0;
}

static void tls_end(vg_conn_t *c)
{
    if (!c->tls) return;
    mbedtls_ssl_free(&c->ssl);
    mbedtls_ssl_config_free(&c->conf);
    ca_give();
    c->tls = 0;
}

int vg_conn_tls_available(void) { return 1; }

#else

int vg_conn_tls_available(void) { return 0; }

#endif

vg_conn_t *vg_conn_open(const char *host, int port, int tls, qos_class_t qos, int timeout_ms,
                        const volatile int *stop, char *err, size_t cap)
{
    if (tls && !vg_conn_tls_available()) {
        snprintf(err, cap, "this build has no TLS (rtmps://)");
        return NULL;
    }
    int64_t deadline = now_ms() + timeout_ms;
    vg_conn_t *c = calloc(1, sizeof *c);
    if (!c) {
        snprintf(err, cap, "out of memory");
        return NULL;
    }
    c->fd = net_connect(host, port, timeout_ms, stop, err, cap);
    if (c->fd < 0) {
        free(c);
        return NULL;
    }
    qos_mark(c->fd, qos, 1);
#ifdef VIGIL_HAVE_TLS
    if (tls && tls_start(c, host, deadline, stop, err, cap) < 0) {
        vg_conn_close(c);
        return NULL;
    }
#else
    (void)deadline;
#endif
    return c;
}

void vg_conn_close(vg_conn_t *c)
{
    if (!c) return;
#ifdef VIGIL_HAVE_TLS
    if (c->tls) mbedtls_ssl_close_notify(&c->ssl);
    tls_end(c);
#endif
    if (c->fd >= 0) {
        qos_forget(c->fd);
        close(c->fd);
    }
    free(c);
}

ssize_t vg_conn_read(vg_conn_t *c, void *buf, size_t n, char *err, size_t cap)
{
#ifdef VIGIL_HAVE_TLS
    if (c->tls) {
        int rc = mbedtls_ssl_read(&c->ssl, buf, n);
        if (rc > 0) return rc;
        if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE
#ifdef MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET
            || rc == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET
#endif
        )
            return 0;
        if (rc == 0 || rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) snprintf(err, cap, "the server closed the connection");
        else tls_err(c, rc, "read", err, cap);
        return -1;
    }
#endif
    ssize_t k = recv(c->fd, buf, n, 0);
    if (k > 0) return k;
    if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
    if (k == 0) snprintf(err, cap, "the server closed the connection");
    else snprintf(err, cap, "read: %s", strerror(errno));
    return -1;
}

int vg_conn_readable(vg_conn_t *c, int timeout_ms)
{
#ifdef VIGIL_HAVE_TLS
    if (c->tls && mbedtls_ssl_get_bytes_avail(&c->ssl)) return 1;
#endif
    struct pollfd pf = { .fd = c->fd, .events = POLLIN };
    return poll(&pf, 1, timeout_ms) == 1;
}

int vg_conn_write(vg_conn_t *c, const void *buf, size_t n, int timeout_ms, const volatile int *stop, char *err,
                  size_t cap)
{
    const uint8_t *p = buf;
    int64_t deadline = now_ms() + timeout_ms;
    while (n) {
        ssize_t k;
#ifdef VIGIL_HAVE_TLS
        if (c->tls) {
            int rc = mbedtls_ssl_write(&c->ssl, p, n);
            if (rc < 0 && rc != MBEDTLS_ERR_SSL_WANT_WRITE && rc != MBEDTLS_ERR_SSL_WANT_READ) {
                tls_err(c, rc, "write", err, cap);
                return -1;
            }
            k = rc < 0 ? 0 : rc;
        } else
#endif
        {
            k = send(c->fd, p, n, MSG_NOSIGNAL | MSG_DONTWAIT);
            if (k < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                snprintf(err, cap, "write: %s", strerror(errno));
                return -1;
            }
            if (k < 0) k = 0;
        }
        p += k;
        n -= (size_t)k;
        if (!n) break;
        if (stop && *stop) {
            snprintf(err, cap, "stopped");
            return -1;
        }
        if (now_ms() > deadline) {
            snprintf(err, cap, "the network takes the stream too slowly (nothing went out for %d s)",
                     timeout_ms / 1000);
            return -1;
        }
        if (!k) {
            struct pollfd pf = { .fd = c->fd, .events = POLLOUT };
            poll(&pf, 1, 200);
        }
    }
    return 0;
}
