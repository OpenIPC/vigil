/* SPDX-License-Identifier: GPL-3.0-or-later */
/* netip_ctl.h — a NETIP (Xiongmai DVRIP) control connection as a client:
 * the login and JSON requests answered by msgid + 1, for the calls that
 * are not the stream (the stream's session is the channel thread's).
 *
 *   login      1000 {"EncryptType": "MD5", "LoginType": "DVRIP-Web",
 *              "PassWord": <sofia hash>, "UserName": ...} -> Ret 100 (515:
 *              logged in already), SessionID, AliveInterval
 *   ConfigGet  1042 {"Name": N, "SessionID": S} -> {"Name": N, "Ret": 100,
 *              N: <the value>}
 *   ConfigSet  1040 {"Name": N, "SessionID": S, N: <the value>} -> Ret 100
 *              (603: done, the device restarts the service)
 *   Ability    1360 {"Name": "SystemFunction", ...} -> SystemFunction
 *
 * Sources: Xiongmai's "DVR interface protocol" V1.0.0 and "configuration
 * exchange format" V2.0 (OpenIPC python-dvr, doc/), python-dvr's
 * get_info / set_info. Answers up to 256 KiB, in one message or split by
 * the header's total/current packet bytes; each call waits CALL_SECS.
 * Its users: the detection settings (detect_netip.c), PTZ (ptz_netip.c)
 * and talk (talk_netip.c), which also sends media (1432) on it, keeps it
 * alive (KeepAlive 1006 at the login's AliveInterval) and drops what the
 * camera sends meanwhile. */
#ifndef NETIP_CTL_H
#define NETIP_CTL_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "netip_proto.h"

#define NETIP_CTL_PORT 34567

#include "cam_addr.h"

struct cJSON;

typedef struct {
    char     user[CAM_USER_MAX], pass[CAM_PASS_MAX], host[128];
    int      port, channel;             /* ?ch=N of a netip:// URL */
    const volatile int *quit;
    int      fd;
    uint32_t session, seq;
    int      alive;                     /* keepalive interval, s (the login's AliveInterval) */
    int      channels;                  /* the login's ChannelNum; 0: it did not say */
    int      wait;                      /* seconds a call waits for its answer; 0: the usual 4 */
    time_t   last_sent;
    /* A message netip_ctl_drain has begun to drop: the header's bytes so
     * far, or (once whole) the body's bytes still to come. The next drain
     * or call goes on from there, so the stream stays in step at message
     * boundaries however TCP cut it. */
    uint8_t  part[NETIP_HDR_LEN];
    size_t   part_n;
    uint32_t skip;
    /* a question this camera has answered (netip_ctl_ask) */
    int         known_id;
    const char *known;
} netip_ctl_t;

/* For camera `a` (protocol netip: its port and channel; another protocol:
 * its host on NETIP's port, channel 0), logging in with its user (empty:
 * admin) and password. No connection yet. 0, or -1 with `err`. */
int  netip_ctl_init(netip_ctl_t *c, const cam_addr_t *a, const volatile int *quit, char *err, size_t cap);
/* Connect and log in (nothing when connected). 0, or -1 with `err`. */
int  netip_ctl_login(netip_ctl_t *c, char *err, size_t cap);
/* Close the connection and forget the password. */
void netip_ctl_close(netip_ctl_t *c);
/* Close the connection only (logged in again on the next call). */
void netip_ctl_hangup(netip_ctl_t *c);

/* One message without waiting for an answer: `len` bytes of body, and
 * "\n\0" after them for a JSON request (`json`). 0, or -1 (the
 * connection is closed then). */
int  netip_ctl_send(netip_ctl_t *c, int msgid, const void *body, size_t len, int json);
/* A KeepAlive when one is due (its answer left to netip_ctl_drain or the
 * next call). */
void netip_ctl_keepalive(netip_ctl_t *c);
/* Read and drop whatever the camera has sent, without waiting, message
 * by message (a message only partly there is finished by the next drain
 * or call). 0, or -1 with `err` when it closed the connection or sent
 * what is not NETIP. */
int  netip_ctl_drain(netip_ctl_t *c, char *err, size_t cap);

/* Send `json` as `msgid`, the answer (msgid + 1) parsed; NULL with `err`. */
struct cJSON *netip_ctl_call(netip_ctl_t *c, int msgid, const char *json, char *err, size_t cap);
/* The answer's Ret, -1 when it has none. */
int netip_ctl_ret(const struct cJSON *doc);

/* ConfigGet of `name` (msgid `msgid`: 1042, or 1360 for SystemFunction):
 * its value (detached, the caller's), or NULL with *ret the camera's Ret
 * (-1 no answer, `err`). */
struct cJSON *netip_ctl_get(netip_ctl_t *c, int msgid, const char *name, int *ret, char *err, size_t cap);
/* Several such questions at once: a camera takes some 0.2 s to an answer,
 * and as long to a dozen asked together. */
enum { NETIP_ASK_NOT, NETIP_ASK_GOT, NETIP_ASK_SILENT };
#define NETIP_ASK_MAX 16
typedef struct {
    int           id;                   /* 1042, 1360, 1020 */
    const char   *name;                 /* a constant: the connection keeps it */
    struct cJSON *v;                    /* its value, the caller's; NULL: `ret` says why */
    int           ret;
    int           got;                  /* NETIP_ASK_*: answered; one this camera never answers, though it
                                         * does others asked with it; or not known, the camera did not take
                                         * them together: to be asked by itself */
} netip_ask_t;
/* Log in and ask the `n` (up to NETIP_ASK_MAX). -1 with `err`: no login. */
int netip_ctl_ask(netip_ctl_t *c, netip_ask_t *q, int n, char *err, size_t cap);
/* ConfigSet of `name` to `value`. The camera's Ret, -1 no answer (`err`). */
int netip_ctl_set(netip_ctl_t *c, const char *name, const struct cJSON *value, char *err, size_t cap);

#endif /* NETIP_CTL_H */
