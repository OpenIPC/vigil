/* SPDX-License-Identifier: GPL-3.0-or-later */
/* api_int.h — what the API's request files share (api.c, api_disc.c, api_mgmt.c,
 * api_users.c). */
#ifndef API_INT_H
#define API_INT_H

#include <stddef.h>
#include <time.h>

#include "mgmt.h"
#include "vg_qos.h"
#include "schema.h"

struct mg_connection;
struct mg_context;
typedef struct cJSON cJSON;

/* Answers; each returns the status sent. send_json takes `doc`. */
int send_text(struct mg_connection *conn, int status, const char *text, const char *extra_hdr,
              const char *extra_val);
int send_json(struct mg_connection *conn, int status, cJSON *doc);
int send_error(struct mg_connection *conn, int status, const char *msg, const schema_errors_t *errs);
int method_not_allowed(struct mg_connection *conn, const char *allow);
/* Before a server stops to move (api.listen, web.listen): the requests
 * still being answered by the API's handlers, on either server, get up to
 * two seconds to finish. The request that moved it is one of them: mg_stop
 * cut its answer short (the client saw the connection close). */
void api_settle(void);

/* The request body, NUL-terminated (free it); NULL with *status set. */
char *read_body(struct mg_connection *conn, size_t *len, int *status);
/* The same, up to `max` bytes (an uploaded configuration export). */
char *read_body_max(struct mg_connection *conn, size_t max, size_t *len, int *status);

/* /api/v1/network/..., /api/v1/system/..., /api/v1/disks..., /api/v1/storage/...,
 * /api/v1/jobs/... (api_mgmt.c); 0 when `uri` is not one of them. */
int api_mgmt_request(struct mg_connection *conn, const char *uri, const char *method);

/* /api/v1/plugins[/<id>[/button]] (api_plugins.c); 0 when `uri` is not
 * one of these. */
int api_plugins_request(struct mg_connection *conn, const char *uri, const char *method);

/* /api/v1/network/p2p[/<name>]: the Camex networks joined (api_p2p.c); 0
 * when `uri` is not one of them. */
int api_p2p_request(struct mg_connection *conn, const char *uri, const char *method);
int api_rtmp_request(struct mg_connection *conn, const char *uri, const char *method);

/* /api/v1/system/config/..., /api/v1/system/reset (api_backup.c); 0 when
 * `uri` is not one of them. */
int api_backup_request(struct mg_connection *conn, const char *uri, const char *method);

/* /api/v1/backup/...: video backups to the recorder's disks and shares
 * (api_vbackup.c); 0 when `uri` is not one of them. */
int api_vbackup_request(struct mg_connection *conn, const char *uri, const char *method);

/* The permissions (users.h PERM_*) a request needs, all of them; 0: any
 * logged-in user. One table for every endpoint (api_perm.c). */
unsigned api_perm_needed(const char *method, const char *uri);

/* A login from client address `addr`, checked as the API checks its
 * Basic credentials (vigil's users, the system account; a good one is
 * remembered a few minutes): 1 with *perms; 0 refused, answered a second
 * late; -2 while the address is locked out after failures in a row,
 * *retry_after seconds more. The failures counted are the API's and the
 * zero channel's together. api_auth_init first. */
int  api_login(const char *addr, const char *user, const char *pass, unsigned *perms, long *retry_after);
void api_auth_init(void);
/* The same for a login whose password is proved, not sent (ONVIF's
 * digests): users_login_with's `check`, counted and locked out with the
 * others. */
int  api_login_with(const char *addr, const char *user, int (*check)(const char *pass, void *ctx), void *ctx,
                    unsigned *perms, long *retry_after);

/* Who sent the request being handled on this thread, as the
 * authorization hook found: the user ("" when api.auth is off) and the
 * permissions. */
const char *api_request_user(void);
unsigned    api_request_perms(void);
/* The web server's session token the request came in on; "" on the API's port. */
const char *api_request_session(void);
/* Whether the web session `sess` still holds (always, with no web server). */
int api_session_alive(const char *sess);
/* The request came from this host's own page, or names no Origin. */
int api_origin_ok(const struct mg_connection *conn);

/* /api/v1/ai/models...: the models directory and the plate model sets
 * (api_models.c); 0 when `uri` is not one of them. api_models_json: GET's
 * document (NULL: out of memory). */
int    api_models_request(struct mg_connection *conn, const char *uri, const char *method);
cJSON *api_models_json(void);

/* /api/v1/system/firmware... (api_fw.c); 0 when `uri` is not one of
 * them. The upgrade's state as JSON (GET .../upgrade, the WebSocket's
 * "upgrade" messages: the current one, or a status as one of its changes
 * left it), and what changes when it moves. */
int   api_fw_request(struct mg_connection *conn, const char *uri, const char *method);
cJSON *api_fw_status_json(void);
cJSON *api_fw_json(const mgmt_fw_status_t *st);
void  api_fw_signature(const mgmt_fw_status_t *st, char *out, size_t cap);

/* The WebSocket's "upgrade" messages, a pusher's turn at a time: every
 * change of state `next` gives (mgmt_fw_change_next; the tests' fake),
 * in order, then the progress within the state the status (`now`:
 * mgmt_fw_status, read after the queue) is in, once the queue has given
 * that state. A message after changes the queue no
 * longer held (a reader more than FW_CHANGES behind) says how many in
 * "missed", so a page knows to read the status again. `send` NULL: no
 * one listens, the feed only keeps up. */
typedef struct {
    unsigned long long cursor;
    int                state;           /* the last state the queue gave */
    char               last[320];       /* api_fw_signature of the last message */
} api_fw_feed_t;
void api_fw_feed_init(api_fw_feed_t *f, unsigned long long cursor, const mgmt_fw_status_t *now);
void api_fw_feed(api_fw_feed_t *f, int (*next)(unsigned long long *, mgmt_fw_status_t *, unsigned *),
                 void (*now)(mgmt_fw_status_t *), void (*send)(cJSON *doc, void *ctx), void *ctx);

/* The API on another of vigild's servers (web.c, port 80), whose own
 * authorization hook logged the user in: api_mount registers the API's
 * request and WebSocket handlers on `ctx` (api_unmount after its
 * mg_stop); for each request the hook calls api_request_as with who it
 * is, the permissions and its session token (kept with a WebSocket, which
 * closes once api_session_check's function says the session is over). */
void api_mount(struct mg_context *ctx);
void api_unmount(void);
void api_request_as(const char *user, unsigned perms, const char *session);
void api_session_check(int (*alive)(const char *sess));

/* /api/v1/record/... (api_rec.c); 0 when `uri` is not one of them. */
int api_rec_request(struct mg_connection *conn, const char *uri, const char *method);

/* /api/v1/me, /api/v1/users..., /api/v1/groups... (api_users.c). */
int api_users_request(struct mg_connection *conn, const char *uri, const char *method);

/* /api/v1/channels/N/snapshot(.jpg), /api/v1/snapshots... (api_snap.c); 0
 * when `uri` is not one of them. */
int api_snap_request(struct mg_connection *conn, const char *uri, const char *method);
/* GET /image.jpg?ch=N[&width=W&height=H&qfactor=Q], majestic's still (the
 * web port's, docs/web.md); the caller has checked the login and `live`. */
int api_image_jpg(struct mg_connection *conn);
/* A request's own login, HTTP Basic or Digest (realm vigil) against
 * vigil's users, as the API port takes it: 1 with *user and *perms; 0
 * when the answer has been sent (401 with both challenges, 429 locked
 * out). Ignores api.auth: the caller decides whether a login is needed. */
int api_http_login(struct mg_connection *conn, char *user, size_t ucap, unsigned *perms);

/* /api/v1/logs... (api_logs.c). */
int api_logs_request(struct mg_connection *conn, const char *uri, const char *method);

/* /api/v1/channels/N/ptz (api_ptz.c); 0 when `uri` is not that. */
int api_ptz_request(struct mg_connection *conn, const char *uri, const char *method);
/* api_analog.c: /api/v1/channels/N/coax and /picture; 0 when not one of them. */
int api_analog_request(struct mg_connection *conn, const char *uri, const char *method);
/* Talk (api_talk.c): GET /api/v1/channels/N/talk, and its WebSocket mounted
 * on each server's context. */
int  api_talk_request(struct mg_connection *conn, const char *uri, const char *method);
void api_talk_mount(struct mg_context *ctx);
void api_listen_mount(struct mg_context *ctx);

/* /api/v1/channels/N/camera (api_camset.c); 0 when `uri` is not that. */
int api_camset_request(struct mg_connection *conn, const char *uri, const char *method);

/* /api/v1/channels/N/detection, /api/v1/ai/... (api_ai.c); 0 when not one of them. */
int api_ai_request(struct mg_connection *conn, const char *uri, const char *method);
/* ?small=1 asked for, and the picture `name` made small (api_set_small): 0
 * with *out (malloc'd), or -1. `jpg` NULL: only one made before. */
int api_small(struct mg_connection *conn, const char *name, const uint8_t *jpg, size_t len, uint8_t **out, size_t *out_len);
/* A picture that never changes under its address: a browser may keep it. */
int api_send_kept_jpeg(struct mg_connection *conn, const uint8_t *b, size_t len, const char *filename);

/* Camera `cam1`'s recorded picture at `t`, whole (api_set_thumb's maker:
 * rec_thumb.h, REC_THUMB_W x REC_THUMB_H): 0 with *jpeg (malloc'd), -1
 * none (no maker, nothing recorded then). Blocks while it is made. */
int api_rec_picture(int cam1, time_t t, unsigned char **jpeg, size_t *len);

/* /api/v1/alarms, /api/v1/alarms/ack (api_alarm.c); 0 when `uri` is not
 * one of them. api_alarm_rec_json: a history record as the API and the
 * WebSocket's "alarm" message give it. */
struct alarm_rec;
int    api_alarm_request(struct mg_connection *conn, const char *uri, const char *method);
cJSON *api_alarm_rec_json(const struct alarm_rec *r);

/* /api/v1/discovery..., /api/v1/channels/N/assign (api_disc.c). */
int api_disc_request(struct mg_connection *conn, const char *uri, const char *method);

/* QoS (vg_qos.h): mark a server's listeners, whose new connections inherit
 * the class; mark one connection (a WebSocket after its upgrade).
 * CivetWeb does not hand out its sockets: they are found by address. */
void api_qos_listeners(const struct mg_context *ctx, qos_class_t c);
void api_qos_conn(const struct mg_connection *conn, qos_class_t c);

/* The servers' state for api_listening, web_listening, onvif_listening
 * and netip_server_listening (`srv` 0: the API, 1: the web server, 2:
 * ONVIF, 3: NETIP): what one listens on
 * ("": nothing) and why not; after a restart (api_restart, web_restart)
 * to `listen`, whether it failed, and whether the move was asked for (it
 * clears an old failure) or is a way back (it keeps it); `err` gets the
 * failure's reason. */
void api_server_state(int srv, const char *listen, const char *why);
void api_server_moved(int srv, const char *listen, int failed, int requested, char *err, size_t cap);

/* Before a server moves (api_restart, web_restart): wait, at most
 * `max_ms`, for the API requests being answered to finish, so that the
 * one that moved it gets its reply. Bounded: a long download does not
 * hold the main thread, it is cut as before. */

/* What a time-lapse would be, answered (api_rec.c): under /record for who
 * may play back, under /backup for who may back up. */
int api_rec_lapse(struct mg_connection *conn);

#endif /* API_INT_H */
