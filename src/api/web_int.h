/* SPDX-License-Identifier: GPL-3.0-or-later */
/* web_int.h — what the web server's files share (web.c: pages, logins,
 * sessions, the API on port 80, the zero channel; web_live.c: the live
 * view's video). */
#ifndef WEB_INT_H
#define WEB_INT_H

#include <stddef.h>

#include "config.h"

struct mg_connection;
struct mg_context;

/* The pages and scripts, built in (cmake/embed.cmake): each as stored
 * (gzip-compressed when `gzip`), its media type and its ETag. */
typedef struct {
    const char          *name;          /* "app.js": served at /app.js */
    const char          *type;
    const unsigned char *data;
    size_t               len, raw_len;
    int                  gzip;
    const char          *etag;          /* with its quotes */
} web_asset_t;
extern const web_asset_t web_assets[];
extern const size_t      web_assets_n;

/* The configuration's web section (and api, when `api` is not NULL). */
config_web_t web_config(config_api_t *api);

/* The request's session (its cookie): 1 with the user, the permissions
 * and the token; 0 when there is none or it ended. */
int web_session(const struct mg_connection *conn, char *user, size_t ucap, unsigned *perms, char tok[65]);
/* Whether the session of token `tok` still holds (not logged out, not
 * expired, the password and the group unchanged). */
int web_session_alive(const char *tok);

/* The request came from this host's own page, or names no Origin. */
int web_origin_ok(const struct mg_connection *conn);

/* A refused WebSocket upgrade, written as it goes on the wire. */
void web_refuse(const struct mg_connection *conn, int status, const char *why);

/* A text message on a WebSocket, printf-style (at most 1 KiB). */
int web_ws_text(struct mg_connection *conn, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* The live view's WebSocket (/live, web_live.c), on the web server's
 * context; web_live_stop after its mg_stop. */
void web_live_mount(struct mg_context *ctx);
void web_live_stop(void);
/* Browsers and streams being sent now, for the log and the tests. */
void web_live_counts(int *viewers, int *streams);

#endif /* WEB_INT_H */
