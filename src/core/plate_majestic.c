/* SPDX-License-Identifier: GPL-3.0-or-later */
/* plate_majestic.c — licence plates from majestic's analytics feed
 * (plate_majestic.h). */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>

#include "cJSON.h"
#include "log.h"
#include "onvif_proto.h"
#include "plate_majestic.h"
#include "snap_cam.h"
#include "source.h"

/* ---- the record's fields ----------------------------------------------------------
 *
 * As OpenIPC's wiki gives them (en/analytics-metadata.md, ru/majestic-lpr.md):
 * /api/v1/analytics is {"sources":[...]}, the latest event of each
 * detector; a plate's is "src":"plate" with the plate in "text", each
 * character's confidence in "chars" (%), the read's number in "read", the
 * time in "t" (µs), "active", true while the plate is current (2 s), the
 * vehicle's box in "r" ([x,y,w,h,class,score,track]: the score is the whole
 * plate's confidence), and "unconfirmed": true for a plate the camera
 * reports without a confirmed read.
 *
 * /api/v1/plates is {"reads":[...],"newest":N}: the camera's last reads,
 * newest first, each numbered ("seq"), with "text", "t" (ms), "conf" (the
 * whole plate's, %), "chars" and "unconfirmed"; "newest" the newest read's
 * number, whatever ?after= left out. */
enum { F_SRC, F_TEXT, F_TIME, F_OBJECT, F_CONF, F_COUNTRY, F_N };
static const char *const k_fields[F_N][5] = {
    [F_SRC]     = { "src", NULL },                                      /* confirmed: "plate" */
    [F_TEXT]    = { "text", NULL },
    [F_TIME]    = { "t", NULL },                                        /* µs */
    [F_OBJECT]  = { "read", "seq", NULL },                              /* the read's number */
    [F_CONF]    = { "conf", NULL },                                     /* /api/v1/plates: %; events: "r" */
    [F_COUNTRY] = { "country", NULL },                                  /* none yet (Russian plates) */
};
#define SRC_PLATE "plate"

static const cJSON *field(const cJSON *rec, int f)
{
    for (int k = 0; k_fields[f][k]; ++k) {
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(rec, k_fields[f][k]);
        if (v && !cJSON_IsNull(v)) return v;
    }
    return NULL;
}

static void text_into(const cJSON *v, char *out, size_t cap)
{
    out[0] = 0;
    if (cJSON_IsString(v) && v->valuestring) plate_clean(v->valuestring, strlen(v->valuestring), out, cap);
    else if (cJSON_IsNumber(v)) snprintf(out, cap, "%.0f", v->valuedouble);
}

static uint64_t time_of(const cJSON *v)
{
    if (cJSON_IsNumber(v) && v->valuedouble > 0) {
        double d = v->valuedouble;
        if (d > 1e14) return (uint64_t)d;                       /* µs */
        if (d > 1e11) return (uint64_t)(d * 1000);              /* ms */
        if (d > 1e8) return (uint64_t)(d * 1000000);            /* s */
        return 0;                                               /* an uptime, not a date */
    }
    time_t t;
    if (cJSON_IsString(v) && v->valuestring && onvif_time_parse(v->valuestring, &t) == 0 && t > 0)
        return (uint64_t)t * 1000000;
    return 0;
}

static int record(const cJSON *rec, plate_t *p)
{
    if (!cJSON_IsObject(rec)) return -1;
    const cJSON *src = field(rec, F_SRC);
    /* A plate event, or one of /api/v1/plates' reads (no "src", a "seq"). */
    const cJSON *seq = cJSON_GetObjectItemCaseSensitive(rec, "seq");
    int ring = !src && cJSON_IsNumber(seq);
    if (!ring && (!cJSON_IsString(src) || !src->valuestring || strcmp(src->valuestring, SRC_PLATE))) return -1;
    /* "active": false: the plate withdrawn, nothing new */
    const cJSON *act = cJSON_GetObjectItemCaseSensitive(rec, "active");
    if (cJSON_IsFalse(act)) return -1;
    memset(p, 0, sizeof *p);
    p->src = PLATE_SRC_MAJESTIC;
    p->conf = -1;
    const cJSON *t = field(rec, F_TEXT);
    /* "plate": {...}: the plate's own fields inside. */
    const cJSON *in = cJSON_IsObject(t) ? t : rec;
    if (cJSON_IsObject(t)) t = field(t, F_TEXT);
    text_into(t, p->text, sizeof p->text);
    if (!p->text[0]) return -1;
    const cJSON *v = field(in, F_TIME);
    if (!v && in != rec) v = field(rec, F_TIME);
    p->time_us = time_of(v);
    v = field(in, F_OBJECT);
    if (!v && in != rec) v = field(rec, F_OBJECT);
    text_into(v, p->object, sizeof p->object);
    p->unconfirmed = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(rec, "unconfirmed"));
    v = field(in, F_CONF);
    if (cJSON_IsNumber(v) && v->valuedouble >= 0) {
        /* the ring's is a percentage, 1 meaning 1 %; others may say a share */
        double d = !ring && v->valuedouble <= 1.0 ? v->valuedouble * 100 : v->valuedouble;
        p->conf = d > 100 ? 100 : (int)(d + 0.5);
    }
    /* An event's whole-plate figure is its box's score, as ONVIF's
     * Likelihood and NETIP's CarPlateAccuracy are. */
    const cJSON *r = cJSON_GetObjectItemCaseSensitive(rec, "r");
    const cJSON *r0 = cJSON_IsArray(r) ? cJSON_GetArrayItem(r, 0) : NULL;
    const cJSON *score = cJSON_IsArray(r0) ? cJSON_GetArrayItem(r0, 5) : NULL;
    if (p->conf < 0 && cJSON_IsNumber(score) && score->valuedouble >= 0)
        p->conf = score->valuedouble > 100 ? 100 : (int)(score->valuedouble + 0.5);
    /* No overall figure at all: the least sure character's. */
    const cJSON *chars = cJSON_GetObjectItemCaseSensitive(rec, "chars"), *c;
    if (p->conf < 0 && cJSON_IsArray(chars) && cJSON_GetArraySize(chars) > 0) {
        int lo = 100;
        cJSON_ArrayForEach(c, chars) if (cJSON_IsNumber(c) && c->valuedouble < lo) lo = (int)(c->valuedouble + 0.5);
        p->conf = lo < 0 ? 0 : lo;
    }
    text_into(field(in, F_COUNTRY), p->country, sizeof p->country);
    return 0;
}

static int records(const cJSON *a, plate_t *out, int n, int max)
{
    const cJSON *r;
    cJSON_ArrayForEach(r, a)
    {
        if (n >= max) break;
        if (record(r, &out[n]) == 0) ++n;
    }
    return n;
}

int plate_majestic_parse(const char *json, size_t len, plate_t *out, int max)
{
    cJSON *d = cJSON_ParseWithLength(json, len);
    if (!d) return -1;
    int n = 0;
    if (cJSON_IsArray(d)) {
        n = records(d, out, 0, max);
    } else if (cJSON_IsObject(d)) {
        if (max > 0 && record(d, &out[0]) == 0) {
            n = 1;
        } else {
            const cJSON *m;
            cJSON_ArrayForEach(m, d)
                if (cJSON_IsArray(m)) n = records(m, out, n, max);
        }
    }
    cJSON_Delete(d);
    return n;
}

long long plate_majestic_newest(const char *json, size_t len)
{
    cJSON *d = cJSON_ParseWithLength(json, len);
    if (!d) return -1;
    long long n = -1;
    const cJSON *v = cJSON_IsObject(d) ? cJSON_GetObjectItemCaseSensitive(d, "newest") : NULL;
    if (cJSON_IsNumber(v) && v->valuedouble >= 0) n = (long long)v->valuedouble;
    cJSON_Delete(d);
    return n;
}

/* ---- the watcher -------------------------------------------------------------------- */

#define KEYS_MAX  64
/* An answer's reads at most: majestic keeps 32; a list longer than this is
 * said, its oldest beyond it lost. */
#define PLATES_MAX 256

struct plate_mj {
    int          ch;
    char         base[160];         /* http://host:port, without credentials */
    char         url[200];          /* what was asked last */
    char         user[64], pass[64];
    volatile int stop;
    pthread_t    thread;
    int          basic;             /* the camera took Basic: sent up front */
    int          legacy;            /* no /api/v1/plates: /api/v1/analytics */
    time_t       legacy_at;         /* since when: the ring is tried again after PLATE_MJ_RETRY s */
    unsigned long last_seq;         /* the ring: the newest read told of */
    int          ring_primed;       /* the ring answered once: last_seq is where it is */
    char         keys[KEYS_MAX][PLATE_TEXT + PLATE_OBJECT + 24];   /* the feed: the last answer's records */
    int          n_keys, primed;
    char         last_err[160];
};

/* PLATE_MJ_RETRY, or VIGIL_MAJESTIC_RETRY seconds (tests). */
static int retry_s(void)
{
    const char *e = getenv("VIGIL_MAJESTIC_RETRY");
    int s = e ? atoi(e) : 0;
    return s > 0 ? s : PLATE_MJ_RETRY;
}

static void sleep_stop(plate_mj_t *w, int ms)
{
    for (int i = 0; i < ms / 100 && !w->stop; ++i) usleep(100 * 1000);
}

static void say(plate_mj_t *w, const char *msg)
{
    if (!strcmp(w->last_err, msg)) return;
    snprintf(w->last_err, sizeof w->last_err, "%s", msg);
    vg_log("CAM%d: majestic plates: %s", w->ch + 1, msg);
}

static void key_of(const plate_t *p, char *out, size_t cap)
{
    /* one read: the same however often it is repeated while current */
    snprintf(out, cap, "%s|%s", p->text, p->object);
}

/* The records of one answer: those not in the last one are news. */
static void take(plate_mj_t *w, const plate_t *pl, int n)
{
    char keys[KEYS_MAX][sizeof w->keys[0]];
    int nk = 0;
    for (int i = 0; i < n && nk < KEYS_MAX; ++i) {
        key_of(&pl[i], keys[nk], sizeof keys[0]);
        int old = 0;
        for (int k = 0; k < w->n_keys && !old; ++k) old = !strcmp(w->keys[k], keys[nk]);
        ++nk;
        if (old || !w->primed) continue;
        plate_t p = pl[i];
        p.ch = w->ch;
        p.time_us = 0;              /* the recorder's clock: the camera's may be off */
        plate_report(&p);
    }
    memcpy(w->keys, keys, sizeof keys[0] * (size_t)nk);
    w->n_keys = nk;
    w->primed = 1;
}

/* The ring's reads above the last told of, oldest first. The first answer
 * is where it starts from: what the camera read before vigild looked is
 * not news. A "newest" below what was told of is a camera that started
 * again and numbers from 1: asked again from the start. 1 to ask again at
 * once. */
static int take_ring(plate_mj_t *w, const char *json, size_t len, const plate_t *pl, int n)
{
    long long newest = plate_majestic_newest(json, len);
    unsigned long top = 0;
    for (int i = 0; i < n; ++i) {
        unsigned long q = strtoul(pl[i].object, NULL, 10);
        if (q > top) top = q;
    }
    /* A camera that does not filter (?after= unknown) or say "newest": its
     * newest read is the highest number it sent. */
    if (newest < 0 && n) newest = (long long)top;
    /* Where it starts: only the first answer, not one after a failed ask --
     * the reads made while the camera did not answer are news. */
    if (!w->ring_primed) {
        w->last_seq = newest > 0 ? (unsigned long)newest : 0;
        w->ring_primed = 1;
        return 0;
    }
    if (n >= PLATES_MAX)
        vg_log("CAM%d: majestic plates: more than %d reads at once; the oldest of them are lost", w->ch + 1,
               PLATES_MAX);
    if (newest >= 0 && (unsigned long)newest < w->last_seq) {
        vg_log("CAM%d: majestic started again; its plates from the first", w->ch + 1);
        w->last_seq = 0;
        return 1;
    }
    for (int i = n - 1; i >= 0; --i) {
        unsigned long q = strtoul(pl[i].object, NULL, 10);
        if (!q || q <= w->last_seq) continue;
        plate_t p = pl[i];
        p.ch = w->ch;
        p.time_us = 0;              /* the recorder's clock: the camera's may be off */
        plate_report(&p);
        w->last_seq = q;
    }
    return 0;
}

static void *watch(void *arg)
{
    plate_mj_t *w = arg;
    int backoff = 2000, told_up = 0;
    plate_t *pl = malloc(PLATES_MAX * sizeof *pl);
    while (pl && !w->stop) {
        /* A camera followed on the feed is asked for the ring again now and
         * then: it may have been starting, or been upgraded since. */
        if (w->legacy && time(NULL) - w->legacy_at >= retry_s()) {
            w->legacy = 0;
            w->primed = 0;
        }
        if (w->legacy)
            snprintf(w->url, sizeof w->url, "%s%s", w->base, PLATE_MJ_PATH);
        else
            snprintf(w->url, sizeof w->url, "%s%s?after=%lu", w->base, PLATE_MJ_RING, w->ring_primed ? w->last_seq : 0);
        snap_jpeg_t body;
        char err[160];
        snap_rc_t rc = snap_http_fetch_basic(w->url, w->user, w->pass, 3000, &w->stop, &w->basic, &body, err, sizeof err);
        if (w->stop) {
            if (rc == SNAP_OK) snap_jpeg_free(&body);
            break;
        }
        /* A camera without the ring (an older majestic: 404), or a login
         * that may not read it (only the camera's owner may: 403), still
         * has the feed of each detector's latest event. */
        if (!w->legacy && (rc == SNAP_EUNSUPPORTED || (rc == SNAP_EAUTH && strstr(err, "HTTP 403")))) {
            if (!w->legacy_at)
                vg_log("CAM%d: majestic plates: no %s (%s); following %s", w->ch + 1, PLATE_MJ_RING, err, PLATE_MJ_PATH);
            w->legacy = 1;
            w->legacy_at = time(NULL);
            w->primed = 0;
            continue;
        }
        if (rc != SNAP_OK) {
            char msg[sizeof err + 64];
            snprintf(msg, sizeof msg, "%.60s: %s", w->base, err);
            say(w, msg);
            told_up = 0;
            w->primed = 0;
            if (rc == SNAP_EUNSUPPORTED) {
                sleep_stop(w, PLATE_MJ_RETRY * 1000);
            } else {
                sleep_stop(w, backoff);
                if (backoff < 60000) backoff *= 2;
            }
            continue;
        }
        backoff = 2000;
        int n = plate_majestic_parse((const char *)body.p, body.len, pl, PLATES_MAX);
        int again = 0;
        if (n < 0) {
            say(w, "the feed's answer is not JSON");
        } else {
            if (!told_up)
                vg_log("CAM%d: majestic plates from %s%s", w->ch + 1, w->base, w->legacy ? PLATE_MJ_PATH : PLATE_MJ_RING);
            told_up = 1;
            w->last_err[0] = 0;
            if (w->legacy) {
                take(w, pl, n);
            } else {
                if (w->legacy_at) {
                    vg_log("CAM%d: majestic plates: %s answers again", w->ch + 1, PLATE_MJ_RING);
                    w->legacy_at = 0;
                }
                again = take_ring(w, (const char *)body.p, body.len, pl, n);
            }
        }
        snap_jpeg_free(&body);
        if (!again) sleep_stop(w, PLATE_MJ_POLL_MS);
    }
    free(pl);
    return NULL;
}

plate_mj_t *plate_mj_start(int ch, const char *cam_url)
{
    const char *sep = cam_url ? strstr(cam_url, "://") : NULL;
    char scheme[16];
    if (!sep || (size_t)(sep - cam_url) >= sizeof scheme) return NULL;
    memcpy(scheme, cam_url, (size_t)(sep - cam_url));
    scheme[sep - cam_url] = 0;
    plate_mj_t *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    char host[128];
    const char *path;
    int port = 0;
    if (url_split(cam_url, scheme, w->user, sizeof w->user, w->pass, sizeof w->pass, host, sizeof host, &port,
                  &path) < 0 ||
        !host[0]) {
        free(w);
        return NULL;
    }
    /* majestic's web server, port 80; tests move it. */
    const char *tp = getenv("VIGIL_MAJESTIC_PORT");
    int web = tp && atoi(tp) > 0 && atoi(tp) < 65536 ? atoi(tp) : 80;
    snprintf(w->base, sizeof w->base, "http://%s:%d", host, web);
    w->ch = ch;
    if (pthread_create(&w->thread, NULL, watch, w) != 0) {
        memset(w, 0, sizeof *w);
        free(w);
        return NULL;
    }
    return w;
}

void plate_mj_stop(plate_mj_t *w)
{
    if (!w) return;
    w->stop = 1;
    pthread_join(w->thread, NULL);
    volatile char *p = (volatile char *)w->pass;
    for (size_t i = 0; i < sizeof w->pass; ++i) p[i] = 0;
    free(w);
}
