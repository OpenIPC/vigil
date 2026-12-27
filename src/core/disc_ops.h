/* SPDX-License-Identifier: GPL-3.0-or-later */
/* disc_ops.h — what discovery does to one device over TCP, with the
 * credentials the user typed: ask an ONVIF camera for its stream URLs,
 * and change a device's address (ONVIF, Dahua RPC2, NETIP ConfigSet).
 * Blocking calls with their own time limits; run them off the UI and API
 * threads (discovery.c runs them in its job thread). Credentials are used
 * for the call and never logged or kept.
 *
 * ONVIF: SOAP 1.2 over HTTP with a WS-Security UsernameToken
 * (PasswordDigest = base64(sha1(nonce + created + password)), "created"
 * in the device's own clock, read with GetSystemDateAndTime first so a
 * board without NTP is not refused), and HTTP Digest when the device asks
 * for it with a 401. Device service: GetCapabilities (the Media service
 * address), GetNetworkInterfaces, SetNetworkDefaultGateway,
 * SetNetworkInterfaces, SystemReboot when it says RebootNeeded. Media:
 * GetProfiles, GetStreamUri (RTP-Unicast over RTSP). Source: ONVIF Core
 * and Media Service Specifications, WS-Security UsernameToken Profile 1.0.
 *
 * Dahua RPC2 over HTTP: POST /RPC2_Login global.login twice (the first,
 * without a password, returns realm and random; the second sends
 * MD5U(user:random:MD5U(user:realm:password)), "Default" encryption
 * only), then POST /RPC2 configManager.getConfig / setConfig "Network"
 * with the session. Source: OpenIPC python-dhip (dahua/transport.py,
 * login), the same JSON over HTTP as the web UI sends.
 *
 * NETIP over TCP (34567): login (msgid 1000), ConfigGet (1042) and
 * ConfigSet (1040) of "NetWork.NetCommon". Source: OpenIPC python-dvr
 * (dvrip.py: QCODES ConfigGet/ConfigSet). The broadcast set (msgid 1532)
 * needs no TCP and is tried first, by discovery.c.
 */
#ifndef DISC_OPS_H
#define DISC_OPS_H

#include <time.h>
#include <stddef.h>

#include "disc_proto.h"

/* Outcome of an operation on a device. */
typedef enum {
    DISC_OK = 0,
    DISC_EAUTH,                     /* the device refused the credentials */
    DISC_EUNSUPPORTED,              /* the device or protocol cannot do it */
    DISC_ETIMEOUT,                  /* no answer */
    DISC_EUNREACHABLE,              /* no connection */
    DISC_EPROTO,                    /* an answer we could not use */
    DISC_EINVAL,                    /* bad arguments */
    DISC_ECODEC,                    /* video, but neither H.264 nor H.265 */
    DISC_ENOCHANNEL,                /* the device has no such channel */
} disc_rc_t;

const char *disc_rc_name(disc_rc_t rc);   /* "ok", "auth", "unsupported", ... */

typedef struct {
    int  status;                    /* HTTP status; 0 none */
    char www_auth[384];             /* the Digest challenge of a 401 */
    char *body;                     /* malloc'd, NUL-terminated */
    size_t len;
} disc_http_t;

/* POST `body` to http://host:port/path. 0 with `r` filled (free r->body),
 * or -1 with `err`. At most 256 KiB of answer is kept. */
int disc_http_post(const char *host, int port, const char *path, const char *ctype, const char *auth,
                   const char *body, int timeout_ms, disc_http_t *r, char *err, size_t errcap);

/* A SOAP call's failed answer `r` (any status, its body when there is
 * one): DISC_EAUTH, DISC_EUNSUPPORTED (no SOAP at all; ActionNotSupported,
 * NoSuchService, or a method not implemented: ter:NotImplemented, "not
 * implemented"), else DISC_EPROTO; `err` says it, after `what`. */
disc_rc_t disc_soap_fail(const disc_http_t *r, const char *what, char *err, size_t errcap);

/* ---- an ONVIF client (also for onvif_events.c) ----------------------------- */

typedef struct {
    char host[64];
    int  port;
    char path[128];                 /* the service's path */
    const char *user, *pass;        /* not copied: they must outlive the calls */
    long clock_offset;              /* device UTC - ours, s (disc_onvif_clock) */
    const volatile int *stop;       /* set: connects and waits give up; may be NULL */
} disc_onvif_t;

/* For the service at `xaddr` (http://host[:port]/path), reached at `ip`
 * when that is given and the address names another host. 0, or -1. */
int disc_onvif_init(disc_onvif_t *o, const char *xaddr, const char *ip, const char *user, const char *pass);
/* For another service of the device `dev` is the device service of, at the
 * address the device gave for it: with dev's login, clock offset and stop,
 * reached at `ip` as disc_onvif_init has it. An https:// address is
 * reached over plain HTTP where `dev` was: some cameras (Dahua's, set to
 * HTTPS) give only such ones and answer on both. 0, or -1. */
int disc_onvif_sub(disc_onvif_t *o, const disc_onvif_t *dev, const char *xaddr, const char *ip);
/* GetSystemDateAndTime: the offset WS-Security's Created needs. */
void disc_onvif_clock(disc_onvif_t *o);
/* The same with what the device says of its zone: `local_off` its local
 * time - UTC in s (0x7fffffff when it does not say), `tz` its TZ string
 * ("" none). The offset itself is o->clock_offset. */
disc_rc_t disc_onvif_time(disc_onvif_t *o, long *local_off, char *tz, size_t tzcap, char *err, size_t errcap);
/* SetSystemDateAndTime, by hand (not NTP): `when`, the zone `tz` (a POSIX
 * TZ string; "" leaves the device's) and whether summer time is on. */
disc_rc_t disc_onvif_set_time(disc_onvif_t *o, time_t when, const char *tz, int dst, char *err, size_t errcap);
/* One SOAP 1.2 call with WS-Security (and HTTP Digest when asked for):
 * `hdr_xml` (may be NULL) goes into the Header before the Security
 * element, `body_xml` into the Body; the envelope declares the prefixes
 * s, tds, trt, tev, wsnt, wsa (2005/08) and tt. `path` NULL: o->path.
 * DISC_OK with r->body (free it), else the failure with `err`. */
disc_rc_t disc_onvif_call(disc_onvif_t *o, const char *path, const char *hdr_xml, const char *body_xml,
                          int timeout_ms, disc_http_t *r, const char *what, char *err, size_t errcap);

/* ONVIF: video channel `channel`'s (0-based: media profiles 2 * channel
 * and the one after) RTSP stream as a camera (`a`: protocol rtsp, the main
 * stream's host, port and path, the sub-stream's path when it is on the
 * same host and port, else none; user and password the login). */
disc_rc_t disc_onvif_stream_uris(const disc_device_t *d, const char *user, const char *pass, int channel,
                                 cam_addr_t *a, char *err, size_t errcap);
/* The same, giving up at *stop (may be NULL), and saying in *channels (may
 * be NULL) how many channels the device's answer names
 * (disc_onvif_channel_profiles; 0 when it did not get that far). A channel
 * the device does not have is DISC_ENOCHANNEL. */
disc_rc_t disc_onvif_stream_uris_ex(const disc_device_t *d, const char *user, const char *pass, int channel,
                                    const volatile int *stop, int *channels, cam_addr_t *a, char *err,
                                    size_t errcap);

/* ONVIF: the device's address to ip/mask (static) and the default gateway. */
disc_rc_t disc_onvif_set_ip(const disc_device_t *d, const char *ip, const char *mask, const char *gw,
                            const char *user, const char *pass, char *err, size_t errcap);

/* Dahua RPC2 (HTTP): the default interface's address. */
disc_rc_t disc_dahua_set_ip(const disc_device_t *d, const char *ip, const char *mask, const char *gw,
                            const char *user, const char *pass, char *err, size_t errcap);

/* NETIP TCP: NetWork.NetCommon's HostIP, Submask, GateWay. */
disc_rc_t disc_netip_tcp_set_ip(const disc_device_t *d, const char *ip, const char *mask, const char *gw,
                                const char *user, const char *pass, char *err, size_t errcap);

/* A camera's password, for the user logged in as (`user`, `pass`: the
 * one it has now) to `newpw`: NETIP ModifyPassword, Dahua RPC2
 * userManager.modifyPassword, ONVIF SetUser. DISC_OK, DISC_EAUTH (the
 * password now is wrong, or the user may not), or another failure, with
 * `err`. */
disc_rc_t disc_netip_set_password(const disc_device_t *d, const char *user, const char *pass, const char *newpw,
                                  char *err, size_t errcap);
disc_rc_t disc_dahua_set_password(const disc_device_t *d, const char *user, const char *pass, const char *newpw,
                                  char *err, size_t errcap);
disc_rc_t disc_onvif_set_password(const disc_device_t *d, const char *user, const char *pass, const char *newpw,
                                  char *err, size_t errcap);

/* Whether `user` logs in with `pass` over `proto` (DISC_NETIP, DISC_DHIP,
 * DISC_ONVIF): DISC_OK, DISC_EAUTH, or why it could not tell. After a
 * password change whose answer was lost: whether the new one is in force. */
disc_rc_t disc_login_check(const disc_device_t *d, unsigned proto, const char *user, const char *pass, char *err,
                           size_t errcap);

/* Exposed for tests: the WS-Security header for user/pass at `created`
 * ("2026-11-26T12:00:00Z") with the raw 16-byte `nonce`. */
int disc_wsse_header(const char *user, const char *pass, const char *created, const unsigned char nonce[16],
                     char *out, size_t cap);


/* Exposed for tests: the Dahua RPC2 login hash. out: 33 bytes. */
void disc_dahua_hash(const char *user, const char *pass, const char *realm, const char *random, char out[33]);

#endif /* DISC_OPS_H */
