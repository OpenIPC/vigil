/* SPDX-License-Identifier: GPL-3.0-or-later */
/* net.h — TCP helpers shared by the network sources. */
#ifndef NET_H
#define NET_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* Connect to host:port within timeout_ms, giving up early once *stop is
 * set (stop may be NULL). The socket then blocks with a 1 s receive
 * timeout (so readers can poll a stop flag) and a 5 s send timeout.
 * Returns the fd, or -1 with `err` set. */
int net_connect(const char *host, int port, int timeout_ms, const volatile int *stop,
                char *err, size_t errcap);

/* Whether a TCP server could listen on `listen` ("port", "a.b.c.d:port")
 * now: bound for a moment (SO_REUSEADDR, as CivetWeb does) and closed.
 * 0, or -1 with `err` ("port 80 is in use", ...). */
int net_listen_check(const char *listen, char *err, size_t errcap);

/* A stream socket's bytes read in large pieces, for protocols of
 * length-prefixed messages (NETIP, Dahua): one recv takes everything the
 * kernel holds (up to the buffer) and the messages are parsed out of it in
 * place, where reading a header and then its body cost two recv calls a
 * message, more when the body came in pieces. Zeroed is empty. */
typedef struct {
    uint8_t *buf;
    size_t   off, end, cap;
    /* Set: a blocking read lets a burst arrive (net_rx_fill). The length
     * of the message that starts at p (header and body), from its first
     * `have` bytes; 0 while that is not known yet. */
    size_t (*msg_len)(const uint8_t *p, size_t have);
    int      full;                  /* the last read filled the buffer: grow it */
} net_rx_t;

static inline const uint8_t *net_rx_data(const net_rx_t *rx) { return rx->buf + rx->off; }
static inline size_t net_rx_have(const net_rx_t *rx) { return rx->end - rx->off; }

/* One read into the buffer, with room made for `need` bytes from
 * net_rx_data() (the whole of the message being read). With `msg_len`
 * set, a blocking read (no MSG_DONTWAIT) that the first segments of a
 * burst wake, short of a whole message, lets the rest come for
 * net_rx_settle()'s tick and takes it in a second read: a camera's
 * picture in 20 TCP segments wakes the thread twice, not 20 times. Returns the bytes read,
 * 0 when nothing came (the socket's timeout, EAGAIN, EINTR), -1 when the
 * peer closed, -2 on an error (errno), -3 when `need` could not be
 * allocated. */
ssize_t net_rx_fill(net_rx_t *rx, int fd, size_t need, int flags);
/* The tick a reader gives a burst to arrive (a few ms: the latency it
 * adds to a picture, at most). */
void net_rx_settle(void);
/* `n` bytes from net_rx_data() are done with. */
void net_rx_take(net_rx_t *rx, size_t n);
/* Forget what is buffered (a new connection); the memory is kept. */
void net_rx_reset(net_rx_t *rx);
void net_rx_free(net_rx_t *rx);

#endif /* NET_H */
