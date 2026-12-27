/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dahua_ctl.h — a connection to a Dahua device's private protocol (TCP
 * 37777) as a client: the login, JSON-RPC calls (f6), text commands (f4)
 * and the heartbeat, with what the device sends of its own (its events,
 * client.notifyEventStream) handed to a callback as it comes. The formats
 * and their sources are in dahua_proto.h.
 *
 * Users: the live source (source/source_dahua.c: the stream's control
 * connection, its events, the channel's title, the clock), PTZ
 * (ptz_dahua.c). The camera settings' module can take any configuration
 * through dahua_ctl_get_config / dahua_ctl_set_config (configManager
 * getConfig / setConfig of a name: "Encode", "VideoInOptions",
 * "MotionDetect", ...; the table is per channel), as the HTTP API's
 * configManager.cgi names them.
 *
 * Calls block up to their `secs`, a second at a time, and give up early
 * once *quit is set. */
#ifndef DAHUA_CTL_H
#define DAHUA_CTL_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "cam_addr.h"
#include "dahua_proto.h"
#include "net.h"

struct cJSON;

/* A call the device made (its JSON text): on the caller's thread, during
 * any call or dahua_ctl_pump. */
typedef void (*dahua_notify_fn)(void *user, const char *json, size_t len);

/* Which framing carries the login and the JSON-RPC (dahua_proto.h):
 * auto tries DHIP (its own port, then the DVRIP port) and falls back to
 * DVRIP; the others take only theirs. */
enum { DH_TR_AUTO = 0, DH_TR_DVRIP, DH_TR_DHIP };

typedef struct dahua_ctl {
    char     user[CAM_USER_MAX], pass[CAM_PASS_MAX], host[128];
    int      port;                      /* DVRIP's (37777) */
    int      dhip_port;                 /* DHIP's own (5000) */
    int      transport;                 /* DH_TR_* asked for */
    int      dhip;                      /* 1: logged in over DHIP (its framing on this connection) */
    int      keepalive_s;               /* DHIP: global.keepAlive's interval the device gave */
    int      channel;                   /* 0-based */
    int      stream;                    /* 0 main, 1 sub */
    const volatile int *quit;
    int      fd;
    uint32_t session, id, tid;
    int      channels, version;         /* from the login */
    time_t   last_sent;
    dahua_notify_fn notify;
    void    *notify_user;
    /* the packet read last: its header, and its body inside rx (valid
     * until the next read) */
    net_rx_t rx;
    uint8_t  hdr[DH_HDR_LEN];
    const uint8_t *body;
    size_t   body_len;
    size_t   pending;                   /* that packet's bytes, left in rx until the next read */
    /* an RPC message that comes in parts */
    uint8_t *frag;
    size_t   frag_len, frag_want;
    uint32_t frag_id;
    /* what a call waits for, and what came */
    uint32_t want_id, want_tid;
    struct cJSON *got_rpc;
    /* a call that does not wait (dahua_ctl_post), and its answer */
    uint32_t post_id;
    struct cJSON *got_post;
    char    *got_text;
} dahua_ctl_t;

#define DAHUA_HEARTBEAT_S 20

/* For camera `a` (protocol dahua: its port, channel and stream; another
 * protocol: its host on port 37777, channel 0), logging in with its user
 * (empty: admin) and password. No connection yet. 0, or -1 with `err`. */
int  dahua_ctl_init(dahua_ctl_t *c, const cam_addr_t *a, const volatile int *quit, char *err, size_t cap);
/* Connect and log in (nothing when connected). 0, or -1 with `err`;
 * *auth (may be NULL) 1 when the device refused the user or password,
 * *unreach 1 when it could not be reached. DH_TR_AUTO: DHIP's two-step
 * global.login first (its first step sends no password, so a device
 * without DHIP costs no failed attempt), on DH_DHIP_PORT then on the
 * DVRIP port; a device that does not answer in DHIP gets DVRIP's
 * realm/random login. The login a device took last is tried first (its
 * first step sends no password either). A refusal of the user or password stops there: the
 * next login would count against the account's lockout too. */
int  dahua_ctl_login(dahua_ctl_t *c, int *auth, int *unreach, char *err, size_t cap);
/* Close the connection (logged in again on the next call). */
void dahua_ctl_hangup(dahua_ctl_t *c);
/* ... and forget the password and the buffers. */
void dahua_ctl_close(dahua_ctl_t *c);

/* Connect only, no login: the second connection of a login (live view).
 * 0, or -1 with `err`. */
int  dahua_ctl_connect(dahua_ctl_t *c, char *err, size_t cap);
/* One step of reading the next packet: 1 when a whole one is in c->hdr
 * and c->body (c->body_len bytes), 0 when nothing more is there yet (with
 * `dontwait` 0: after the socket's 1 s timeout), -1 with `err` when the
 * connection is gone. Not with dahua_ctl_rpc / _text / _pump on the
 * same connection. */
int  dahua_ctl_recv(dahua_ctl_t *c, int dontwait, char *err, size_t cap);

/* Before waiting for the stream's connection with poll: 1 when a whole
 * packet is read already (do not wait), else 0. */
int  dahua_ctl_ready(dahua_ctl_t *c);

/* Wait up to `wait_ms` for any of `n` connections (NULL or unconnected
 * ones skipped; at most DAHUA_WAIT_MAX): due[i] 1 for each with a packet
 * already read whole (then no wait at all) or bytes on its socket, to be
 * read (dahua_ctl_pump / _recv). Returns how many are due. */
#define DAHUA_WAIT_MAX 4
int  dahua_ctl_wait(dahua_ctl_t *const *cs, int n, int wait_ms, int *due);

/* A raw packet. 0, or -1 (the connection is closed then). */
int  dahua_ctl_send(dahua_ctl_t *c, const uint8_t h[DH_HDR_LEN], const void *body, size_t len);
/* The heartbeat, when one is due. */
void dahua_ctl_heartbeat(dahua_ctl_t *c);

/* A JSON-RPC call: `params` is JSON text (NULL: null), `object` the
 * instance it is for (0: none). The answer when its result is true (or
 * an instance number), the caller's to free; NULL with `err` and *code
 * (may be NULL) the device's error code, 0 when it did not answer. */
struct cJSON *dahua_ctl_rpc(dahua_ctl_t *c, const char *method, const char *params, long object, int secs,
                            int *code, char *err, size_t cap);
/* A JSON-RPC call whose answer is not waited for: it is read with the
 * rest (dahua_ctl_pump, or another call's wait) and kept for
 * dahua_ctl_posted. One at a time: a new one forgets the last. 0, or -1
 * with `err` (the connection is closed when the send failed). */
int  dahua_ctl_post(dahua_ctl_t *c, const char *method, const char *params, long object, char *err, size_t cap);
/* The posted call's answer when it has come (the caller's to free), else
 * NULL. */
struct cJSON *dahua_ctl_posted(dahua_ctl_t *c);
/* Forget the posted call (no answer came in time). */
void dahua_ctl_post_drop(dahua_ctl_t *c);
/* A text command (its "Key:Value\r\n" lines; the TransactionID is
 * added): 0 when the answer says FaultCode:OK, its text into `reply`;
 * -1 with `err`. */
int  dahua_ctl_text(dahua_ctl_t *c, const char *body, char *reply, size_t rcap, int secs, char *err, size_t cap);
/* Read what the device has sent without waiting (up to `wait_ms` for the
 * first byte), the calls of its own to the callback. 0, or -1 with `err`
 * when the connection is gone. */
int  dahua_ctl_pump(dahua_ctl_t *c, int wait_ms, char *err, size_t cap);

/* configManager.getConfig of `name`: its params.table (detached, the
 * caller's), NULL with `err`. */
struct cJSON *dahua_ctl_get_config(dahua_ctl_t *c, const char *name, char *err, size_t cap);
/* configManager.setConfig of `name` to `table` (JSON text). 0, or -1. */
int  dahua_ctl_set_config(dahua_ctl_t *c, const char *name, const char *table, char *err, size_t cap);

/* global.setCurrentTime to `t` as local time ("YYYY-MM-DD HH:MM:SS",
 * as the device keeps its clock). 0, or -1 with `err`. */
int  dahua_ctl_set_time(dahua_ctl_t *c, time_t t, char *err, size_t cap);

/* The channel's name from a ChannelTitle table (an array of {"Name"}, one
 * per channel, or one object). 0 with `out` set, or -1. */
int  dahua_title_parse(const struct cJSON *table, int ch, char *out, size_t cap);

#endif /* DAHUA_CTL_H */
