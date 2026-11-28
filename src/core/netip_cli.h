/* SPDX-License-Identifier: GPL-3.0-or-later */
/* netip_cli.h — a control connection to a NETIP (XM DVRIP) camera, for
 * what is not the picture: PTZ (ptz_netip.c) and talk (talk_netip.c).
 * Logged in with the camera URL's user and password ("sofia" hash),
 * requests answered msgid + 1, kept alive with KeepAlive (1006) at the
 * interval the login says. Every wait has a time limit and gives up once
 * *quit is set. The stream's own session is source_netip.c's.
 */
#ifndef NETIP_CLI_H
#define NETIP_CLI_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "cJSON.h"

#define NETIP_CLI_PORT 34567

typedef struct {
    char     user[64], pass[64], host[128];
    int      port;
    int      channel;               /* the URL's ?ch= (netip://), else 0 */
    const volatile int *quit;
    int      fd;
    uint32_t session, seq;
    int      alive;                 /* keepalive interval, s */
    time_t   last_sent;
} netip_cli_t;

/* From a netip:// URL, or an rtsp:// one (its host, NETIP's port). 0, or
 * -1 with `err`. No connection yet. */
int  netip_cli_init(netip_cli_t *c, const char *url, const volatile int *quit, char *err, size_t cap);
/* Close the connection (if open). */
void netip_cli_hangup(netip_cli_t *c);
/* Close and forget the password. */
void netip_cli_free(netip_cli_t *c);

/* Connect and log in, unless connected. 0, or -1 with `err`. */
int  netip_cli_login(netip_cli_t *c, char *err, size_t cap);
/* One message: `len` bytes of body (a JSON request gets "\n\0" after it
 * when `json`). 0, or -1 (the connection is closed then). */
int  netip_cli_send(netip_cli_t *c, int msgid, const void *body, size_t len, int json);
/* A JSON request and its answer (msgid + 1) within `secs`, whatever comes
 * before it. The answer parsed, or NULL with `err` (and the connection
 * closed unless the answer only was not JSON). */
cJSON *netip_cli_call(netip_cli_t *c, int msgid, const char *json, int secs, char *err, size_t cap);
/* The answer's Ret, -1 when none. */
int  netip_cli_ret(const cJSON *doc);
/* A KeepAlive when one is due (sent, its answer left to netip_cli_drain
 * or the next call). */
void netip_cli_keepalive(netip_cli_t *c);
/* Read and drop whatever the camera has sent, without waiting. 0, or -1
 * with `err` when it closed the connection. */
int  netip_cli_drain(netip_cli_t *c, char *err, size_t cap);

#endif /* NETIP_CLI_H */
