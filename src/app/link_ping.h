/* SPDX-License-Identifier: GPL-3.0-or-later */
/* link_ping.h — Channels -> Diag: a camera's link probed once a second by
 * a thread of this file's, the UI reading what came of it (ui_diag_t).
 *
 * ICMP echo where vigild may send it: an unprivileged ICMP socket
 * (SOCK_DGRAM, allowed by net.ipv4.ping_group_range), else a raw one (root
 * or CAP_NET_RAW: vigild on the board). Otherwise the time a TCP
 * connection to the camera's port takes to be answered: its SYN answered
 * with SYN-ACK, or refused with RST, which is as much a round trip; the
 * connection is reset at once, nothing is sent on it. A TCP round trip
 * includes the camera's network stack accepting it, so it reads a little
 * higher than ICMP's, and a camera that drops SYNs to a busy port shows
 * loss that ICMP would not.
 *
 * One link at a time; every call returns at once (a probe waits at most
 * LINK_PING_TIMEOUT_MS on the worker, which stop leaves to end on its own).
 */
#ifndef LINK_PING_H
#define LINK_PING_H

#include <stddef.h>

#include "ui_model.h"

#define LINK_PING_EVERY_MS   1000
#define LINK_PING_TIMEOUT_MS 1000

/* Probe `host` (an IPv4 address or a name), TCP to `port` when ICMP
 * cannot be sent. 0, or -1 with `err`. */
int  link_ping_start(const char *host, int port, char *err, size_t cap);
void link_ping_get(ui_diag_t *out);
void link_ping_stop(void);
/* The probe running's number (each start its own; 0: none), and a stop of
 * that one only: the API ends its own when no client asks any more, never
 * one the screen started since (cam_tools.c). */
unsigned link_ping_seq(void);
void link_ping_stop_seq(unsigned seq);

/* Tests: 0, TCP only (as a build without the right to ICMP); 1, ICMP when
 * it can (the default). */
void link_ping_allow_icmp(int on);

#endif /* LINK_PING_H */
