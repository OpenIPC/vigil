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
 * the header's total/current packet bytes; each call waits CALL_SECS. */
#ifndef NETIP_CTL_H
#define NETIP_CTL_H

#include <stddef.h>
#include <stdint.h>

#define NETIP_CTL_PORT 34567

struct cJSON;

typedef struct {
    char     user[64], pass[64], host[128];
    int      port, channel;             /* ?ch=N of a netip:// URL */
    const volatile int *quit;
    int      fd;
    uint32_t session, seq;
} netip_ctl_t;

/* For the camera at `url` (netip://user:pass@host[:port]/?ch=N; another
 * scheme: its host on NETIP's port, channel 0). No connection yet. 0, or
 * -1 with `err`. */
int  netip_ctl_init(netip_ctl_t *c, const char *url, const volatile int *quit, char *err, size_t cap);
/* Connect and log in (nothing when connected). 0, or -1 with `err`. */
int  netip_ctl_login(netip_ctl_t *c, char *err, size_t cap);
/* Close the connection and forget the password. */
void netip_ctl_close(netip_ctl_t *c);

/* Send `json` as `msgid`, the answer (msgid + 1) parsed; NULL with `err`. */
struct cJSON *netip_ctl_call(netip_ctl_t *c, int msgid, const char *json, char *err, size_t cap);
/* The answer's Ret, -1 when it has none. */
int netip_ctl_ret(const struct cJSON *doc);

/* ConfigGet of `name` (msgid `msgid`: 1042, or 1360 for SystemFunction):
 * its value (detached, the caller's), or NULL with *ret the camera's Ret
 * (-1 no answer, `err`). */
struct cJSON *netip_ctl_get(netip_ctl_t *c, int msgid, const char *name, int *ret, char *err, size_t cap);
/* ConfigSet of `name` to `value`. The camera's Ret, -1 no answer (`err`). */
int netip_ctl_set(netip_ctl_t *c, const char *name, const struct cJSON *value, char *err, size_t cap);

#endif /* NETIP_CTL_H */
