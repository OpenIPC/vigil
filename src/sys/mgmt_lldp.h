/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mgmt_lldp.h — LLDP (vigil.yaml's lldp, docs/management.md): this
 * recorder announced on its wired interfaces, and the neighbours that
 * announce themselves to it.
 *
 * A thread of its own: a raw packet socket per interface (AF_PACKET,
 * EtherType 0x88cc, the nearest-bridge group joined), a frame every
 * lldp.interval seconds (TTL 4 times that, at most 65535) and at once
 * when the interface's address or the host name changes; neighbours kept
 * for their TTL. Interfaces are looked at again every 10 s (one plugged
 * in, one gone). An interface dropped, or LLDP turned off, sends the
 * shutdown frame (TTL 0) first, so that the switch forgets this one at
 * once rather than after the TTL.
 *
 * Raw sockets need root (CAP_NET_RAW); without it each interface says
 * so in its error and nothing is sent. */
#ifndef MGMT_LLDP_H
#define MGMT_LLDP_H

#include "lldp.h"

#define MGMT_LLDP_IFS        8
#define MGMT_LLDP_NEIGHBORS  32

typedef struct {
    char ifname[32];
    int  sending;                   /* 1 while frames go out */
    long long last_sent;            /* the wall clock; 0 never */
    char error[96];                 /* why not, when not */
} mgmt_lldp_if_t;

typedef struct {
    char            ifname[32];     /* where it was heard */
    lldp_neighbor_t n;
    int             expires_in;     /* seconds */
    long long       first_seen;     /* the wall clock */
} mgmt_lldp_neighbor_t;

typedef struct {
    int                  enabled;
    int                  n_ifs, n_neighbors;
    mgmt_lldp_if_t       ifs[MGMT_LLDP_IFS];
    mgmt_lldp_neighbor_t neighbor[MGMT_LLDP_NEIGHBORS];
} mgmt_lldp_status_t;

void mgmt_lldp_status(mgmt_lldp_status_t *out);

/* mgmt_start and mgmt_stop's. */
int  mgmt_lldp_init(void);
void mgmt_lldp_shutdown(void);

#endif
