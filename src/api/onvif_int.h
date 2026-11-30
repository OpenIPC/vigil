/* SPDX-License-Identifier: GPL-3.0-or-later */
/* onvif_int.h — what the ONVIF server's files share (onvif.c, and the
 * recordings' services in onvif_rec.c): the answer being written, the
 * request being answered, and the operations of the recordings. Not for
 * other files. */
#ifndef ONVIF_INT_H
#define ONVIF_INT_H

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "civetweb.h"
#include "config.h"
#include "disc_proto.h"
#include "onvif_proto.h"
#include "users.h"

typedef struct {
    char  *p;
    size_t n, cap;
    int    oom;
} buf_t;

static inline void bput(buf_t *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static inline void bput(buf_t *b, const char *fmt, ...)
{
    if (b->oom) return;
    for (;;) {
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(b->p ? b->p + b->n : NULL, b->p ? b->cap - b->n : 0, fmt, ap);
        va_end(ap);
        if (n < 0) {
            b->oom = 1;
            return;
        }
        if (b->p && b->n + (size_t)n < b->cap) {
            b->n += (size_t)n;
            return;
        }
        size_t cap = (b->cap ? b->cap : 2048) * 2;
        while (cap < b->n + (size_t)n + 1) cap *= 2;
        char *p = realloc(b->p, cap);
        if (!p) {
            b->oom = 1;
            return;
        }
        b->p = p;
        b->cap = cap;
    }
}

/* `s` as XML text. */
static inline void besc(buf_t *b, const char *s)
{
    char e[512];
    if (onvif_xml_escape(s, e, sizeof e) == 0) bput(b, "%s", e);
    else bput(b, "?");
}

typedef struct {
    struct mg_connection *conn;
    const char           *xml;
    size_t                len;
    onvif_soap_t          soap;
    vigil_config_t       *cfg;
    char                  host[80];     /* as the client reached us: "10.0.0.5:8899" */
    char                  hostname[64]; /* the same without the port */
    char                  user[USERS_NAME_MAX];
    /* A fault instead of an answer: its HTTP status, codes and reason. */
    int                   f_status;
    const char           *f_code, *f_sub, *f_sub2, *f_text;
} req_t;

static inline int fault(req_t *q, int status, const char *code, const char *sub, const char *sub2, const char *text)
{
    q->f_status = status;
    q->f_code = code;
    q->f_sub = sub;
    q->f_sub2 = sub2;
    q->f_text = text;
    return -1;
}

static inline int bad_arg(req_t *q, const char *sub2, const char *text)
{
    return fault(q, 400, "s:Sender", "ter:InvalidArgVal", sub2, text);
}

/* The operation's argument `name` (its first element of that local name). */
static inline int arg(const req_t *q, const char *name, char *out, size_t cap)
{
    return disc_xml_text(q->xml + q->soap.arg0, q->soap.arg1 - q->soap.arg0, name, out, cap, NULL);
}


static inline void put_xaddr(buf_t *b, const req_t *q, const char *svc)
{
    bput(b, "http://");
    besc(b, q->host);
    bput(b, "/onvif/%s", svc);
}

/* Every element `name` of the arguments, as one string. */
static inline void args_all(const req_t *q, const char *name, char *out, size_t cap)
{
    const char *x = q->xml + q->soap.arg0;
    size_t len = q->soap.arg1 - q->soap.arg0, from = 0, o = 0;
    char v[64];
    out[0] = 0;
    while (disc_xml_text(x, len, name, v, sizeof v, &from) == 0 && o + strlen(v) + 2 < cap)
        o += (size_t)snprintf(out + o, cap - o, "%s ", v);
}

/* ---- the recordings: Profile G (onvif_rec.c) ------------------------------------------- */

/* GetServices' capabilities of each, GetCapabilities' extension. */
void onvif_rec_search_caps(buf_t *b);
void onvif_rec_recording_caps(buf_t *b);
void onvif_rec_replay_caps(buf_t *b);
void onvif_rec_capabilities(buf_t *b, const req_t *q);

int  srch_caps(req_t *q, buf_t *b);
int  srch_summary(req_t *q, buf_t *b);
int  srch_info(req_t *q, buf_t *b);
int  srch_media(req_t *q, buf_t *b);
int  srch_find_recordings(req_t *q, buf_t *b);
int  srch_recording_results(req_t *q, buf_t *b);
int  srch_find_events(req_t *q, buf_t *b);
int  srch_event_results(req_t *q, buf_t *b);
int  srch_state(req_t *q, buf_t *b);
int  srch_end(req_t *q, buf_t *b);
int  rec_caps(req_t *q, buf_t *b);
int  rec_recordings(req_t *q, buf_t *b);
int  rec_configuration(req_t *q, buf_t *b);
int  rec_track_configuration(req_t *q, buf_t *b);
int  rec_jobs(req_t *q, buf_t *b);
int  rpl_caps(req_t *q, buf_t *b);
int  rpl_uri(req_t *q, buf_t *b);
int  rpl_config(req_t *q, buf_t *b);
int  rpl_set_config(req_t *q, buf_t *b);

#endif /* ONVIF_INT_H */
