/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hik_isapi.h — a Hikvision device's ISAPI over HTTP (hik_proto.h has the
 * formats): one request at a time with its own time limit, HTTP Digest
 * (MD5, qop auth) or Basic as the device asks, and the alert stream, a
 * GET that stays open while the device sends its events.
 *
 * Blocking; for a worker (the PTZ worker, a source's event thread, a
 * snapshot). The password is used for the request only and never logged.
 * Plain HTTP only, as every other camera call in vigil: the device's HTTP
 * port (80 unless the camera says otherwise).
 */
#ifndef HIK_ISAPI_H
#define HIK_ISAPI_H

#include <stddef.h>

#include "cam_addr.h"
#include "hik_xml.h"
#include "snap_cam.h"

typedef struct {
    char host[128];
    int  port;                      /* the HTTP port */
    char user[CAM_USER_MAX];
    char pass[CAM_PASS_MAX];
    const volatile int *stop;       /* may be NULL */
    char www[384];                  /* the last Digest challenge: sent at once next time */
    unsigned nc;                    /* its nonce count */
} hik_conn_t;

typedef enum {
    HIK_OK = 0,
    HIK_EAUTH,                      /* the user or the password refused */
    HIK_ELOCKED,                    /* the account is locked (too many wrong passwords) */
    HIK_EINACTIVE,                  /* the device is not activated: it has no password yet */
    HIK_ENOTSUP,                    /* 404, 501, or ResponseStatus "notSupport" */
    HIK_EFAIL,                      /* unreachable, no answer, another refusal */
} hik_rc_t;

/* Camera `a`'s ISAPI: its host, its HTTP port (a->snapshot_port, else
 * 80), its login. 0, or -1 (no host, a field too long). */
int  hik_conn_init(hik_conn_t *c, const cam_addr_t *a, const volatile int *stop);
void hik_conn_wipe(hik_conn_t *c);

/* One request: `method` `path` with `body` (may be NULL; XML), within
 * `timeout_ms`. HIK_OK for a 2xx with the answer in `out` (free it with
 * snap_jpeg_free; NUL-terminated past its length), else the failure with
 * `err` (*status the HTTP status, 0 none). */
hik_rc_t hik_request(hik_conn_t *c, const char *method, const char *path, const char *body, int timeout_ms,
                     snap_jpeg_t *out, int *status, char *err, size_t cap);

/* A document of the device into `d` (emptied first). As hik_request; an
 * answer that is no XML is HIK_EFAIL. */
hik_rc_t hik_get_xml(hik_conn_t *c, const char *path, int timeout_ms, hx_doc_t *d, int *status, char *err, size_t cap);
/* `xml` (may be NULL) put there. HIK_OK it was taken; *restart (may be
 * NULL) 1: in force only once the device restarts. */
hik_rc_t hik_put_xml(hik_conn_t *c, const char *path, const char *xml, int timeout_ms, int *restart, char *err, size_t cap);
/* It says it is a recorder: what is its own is all its cameras'. */
int hik_is_recorder(hik_conn_t *c);

/* The alert stream (GET /ISAPI/Event/notification/alertStream): calls
 * `on_alert` with each EventNotificationAlert as it comes, until *stop,
 * the device closes it, `idle_ms` pass with nothing at all from it, or
 * on_alert returns non-zero. HIK_OK when it ended so (closed or stopped),
 * else the failure. */
hik_rc_t hik_alert_stream(hik_conn_t *c, int idle_ms,
                          int (*on_alert)(void *user, const char *xml, size_t len), void *user, char *err,
                          size_t cap);

#endif /* HIK_ISAPI_H */
