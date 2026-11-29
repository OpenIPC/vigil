/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mgmt_p2p.h — P2P: the Camex networks of vigil.yaml's p2p list joined, a
 * camex client each (docs/p2p.md).
 *
 * A thread of its own runs one camex client per enabled entry and starts
 * it again when it ends, after a pause that doubles (2 s up to a minute;
 * back to 2 s once a client stayed up a minute). A changed entry is
 * stopped and started again; an entry renamed only, or another entry
 * changed, is left running. The client's output goes to a file under
 * /tmp, which is read for its state: connecting, connected (the tunnel's
 * interface and address), an error (its line), and the mesh peers it
 * reports.
 *
 * The network's name is the network's key. camex takes it only on its
 * command line, and overwrites it there with "x" at once (the moment
 * before, `ps` could read it; on the recorder every process is root's).
 * vigild logs neither it nor the command line.
 *
 * camex is looked up in PATH and in /usr/bin, /usr/sbin, /bin and /sbin.
 * Nothing is started where it is not there, nor where vigild does not
 * manage the system (sys_managed): a client makes a TUN interface and
 * routes. A client left by a vigild that ended without stopping it (its
 * pid in /tmp/vigil-p2p-N.pid) is stopped when the next one starts. */
#ifndef MGMT_P2P_H
#define MGMT_P2P_H

#include <stddef.h>

#include "config.h"

typedef enum {
    P2P_OFF = 0,                    /* not enabled */
    P2P_UNAVAILABLE,                /* no camex on the image, or not a system vigild manages */
    P2P_CONNECTING,                 /* started, no tunnel yet (or it was lost) */
    P2P_CONNECTED,
    P2P_ERROR,                      /* camex said why, or ended; `message` */
} p2p_state_t;

const char *mgmt_p2p_state_name(p2p_state_t s);    /* "off", "unavailable", ... */

#define MGMT_P2P_PEERS 16

typedef struct {
    char id[32];                    /* the peer's client ID */
    int  direct;                    /* 1 direct, 0 through the server */
    char addr[48];                  /* direct: where ("203.0.113.7:41508") */
} mgmt_p2p_peer_t;

typedef struct {
    char        name[24];
    int         enabled;
    p2p_state_t state;
    long long   since;              /* the state's start, the wall clock */
    char        iface[16];          /* connected: "tun0" */
    char        address[24];        /* connected: "10.151.232.12/16" */
    char        client_id[32];      /* as camex says it ("" before it said) */
    char        message[160];       /* an error's line; a warning while connecting */
    int         pid;                /* the client's, 0 when none runs */
    int         restarts;           /* times it ended by itself and was started again */
    int         retry_in;           /* error with no client running: seconds to the next start */
    int         n_peers;            /* mesh peers it reported */
    mgmt_p2p_peer_t peer[MGMT_P2P_PEERS];
} mgmt_p2p_status_t;

/* Is camex there? 1 with its path, 0. */
int mgmt_p2p_available(char *path, size_t cap);

/* Each entry of the settings in force, in their order (at most `max`):
 * its state. The count. */
int mgmt_p2p_status(mgmt_p2p_status_t *out, int max);

/* mgmt_start and mgmt_stop's: the thread; at the stop every client is
 * stopped (SIGTERM, SIGKILL after 5 s). */
int  mgmt_p2p_init(void);
void mgmt_p2p_shutdown(void);

/* For the tests: the pauses before a start again (the first, the
 * longest, and how long a client must have run for the pause to start
 * over), in milliseconds; 0 keeps one. */
void mgmt_p2p_set_backoff(int first_ms, int max_ms, int reset_ms);

#endif /* MGMT_P2P_H */
