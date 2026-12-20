/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vg_conn.h — a TCP connection, plain or in TLS, for the clients vigild
 * keeps open to servers (RTMP's push and pull; rtmp_client.h).
 *
 * TLS is mbedTLS's (Apache-2.0), when vigild is built with libmbedtls
 * and libmbedx509 (VIGIL_HAVE_TLS); TLS 1.2 or 1.3, the server's
 * certificate checked against the system's CA bundle
 * (/etc/ssl/certs/ca-certificates.crt; VIGIL_TLS_CA names another, for
 * tests) and its name. A server whose certificate does not check out is
 * not connected to: a stream key sent there would be given away. The
 * bundle is read once, when the first connection needs it, kept while
 * any is open, and shared (about 300 KB parsed).
 *
 * Reads wait a second at most (a reader polls its stop flag between
 * them); writes go out whole, or the connection is broken.
 */
#ifndef VG_CONN_H
#define VG_CONN_H

#include <stddef.h>
#include <sys/types.h>

#include "vg_qos.h"

typedef struct vg_conn vg_conn_t;

/* Whether this build speaks TLS. */
int vg_conn_tls_available(void);

/* Connect to host:port within `timeout_ms` (the TLS handshake in it), its
 * packets marked as `qos`; abandoned when *stop is set (may be NULL).
 * NULL with `err` set. */
vg_conn_t *vg_conn_open(const char *host, int port, int tls, qos_class_t qos, int timeout_ms,
                        const volatile int *stop, char *err, size_t cap);
void       vg_conn_close(vg_conn_t *c);

/* Up to `n` bytes: how many (> 0), 0 none within about a second, -1 the
 * connection ended or broke (`err`). */
ssize_t vg_conn_read(vg_conn_t *c, void *buf, size_t n, char *err, size_t cap);
/* Whether a read would return at once (bytes buffered or arriving):
 * waits up to `timeout_ms` (0: a look). */
int     vg_conn_readable(vg_conn_t *c, int timeout_ms);
/* All `n` bytes, or -1 (`err`): the peer gone, or a write that cannot
 * get out for `timeout_ms`, or *stop set. */
int     vg_conn_write(vg_conn_t *c, const void *buf, size_t n, int timeout_ms, const volatile int *stop, char *err,
                      size_t cap);

#endif /* VG_CONN_H */
