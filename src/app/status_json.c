/* SPDX-License-Identifier: GPL-3.0-or-later */
/* status_json.c — Operation -> Status's samples (ui_status_bridge.c) as
 * the API's GET /api/v1/system/stats (docs/api.md), for the web page that
 * mirrors the screen's: the same figures, the same history. */
#include <stdlib.h>

#include "cJSON.h"
#include "status_json.h"
#include "ui_bridge.h"

static void num_or_null(cJSON *o, const char *k, int ok, double v)
{
    if (ok) cJSON_AddNumberToObject(o, k, v);
    else cJSON_AddNullToObject(o, k);
}

/* A history, oldest first; a gap (UI_STAT_NONE) as null. */
static void hist(cJSON *o, const char *k, const ui_hist_t *h)
{
    cJSON *a = cJSON_AddArrayToObject(o, k);
    for (int i = 0; a && i < h->n && i < UI_STAT_N; ++i)
        cJSON_AddItemToArray(a, h->v[i] == UI_STAT_NONE ? cJSON_CreateNull() : cJSON_CreateNumber(h->v[i]));
}

static const char *health(int v)
{
    return v == UI_SMART_GOOD ? "good" : v == UI_SMART_WARN ? "warning" : v == UI_SMART_FAIL ? "failing" :
           v == UI_SMART_UNKNOWN ? "unknown" : NULL;
}

int status_json(cJSON *d)
{
    ui_status_t *s = malloc(sizeof *s);         /* ~30 KiB of histories: not on a server thread's stack */
    if (!s) return -1;
    if (ui_status_get(s) < 0) {
        free(s);
        return -1;
    }
    cJSON_AddNumberToObject(d, "time", (double)s->now);
    cJSON_AddNumberToObject(d, "interval_ms", UI_STAT_MS);
    cJSON_AddNumberToObject(d, "uptime", (double)s->uptime);
    cJSON_AddNumberToObject(d, "running", (double)s->running);

    cJSON *c = cJSON_AddObjectToObject(d, "cpu");
    num_or_null(c, "load", s->load >= 0, s->load / 10.0);                 /* % */
    num_or_null(c, "temperature", s->temp != UI_STAT_NONE, s->temp);
    hist(c, "load_hist", &s->load_h);                                    /* permille */
    hist(c, "temperature_hist", &s->temp_h);

    cJSON *m = cJSON_AddObjectToObject(d, "memory");
    cJSON_AddNumberToObject(m, "total", (double)s->mem_total);
    cJSON_AddNumberToObject(m, "used", (double)s->mem_used);
    num_or_null(m, "heap_total", s->heap_total >= 0, (double)s->heap_total);
    num_or_null(m, "heap_free", s->heap_free >= 0, (double)s->heap_free);
    hist(m, "used_hist", &s->mem_h);                                     /* permille */
    hist(m, "heap_hist", &s->heap_h);

    cJSON *dc = cJSON_AddObjectToObject(d, "decoders");
    cJSON_AddNumberToObject(dc, "open", s->dec_open);
    num_or_null(dc, "max", s->dec_max > 0, s->dec_max);
    hist(dc, "open_hist", &s->dec_h);
    /* the recorder's detection engine's use, %, where the board has one (Events > Recorder events) */
    if (s->npu) cJSON_AddNumberToObject(dc, "detection_pct", s->npu_pct);

    cJSON *n = cJSON_AddObjectToObject(d, "network");
    cJSON *ifs = cJSON_AddArrayToObject(n, "interfaces");
    for (int i = 0; ifs && i < s->n_ifs && i < UI_STAT_IFS; ++i) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", s->ifs[i].name);
        cJSON_AddNumberToObject(o, "rx", (double)s->ifs[i].rx);         /* bytes/s */
        cJSON_AddNumberToObject(o, "tx", (double)s->ifs[i].tx);
        hist(o, "rx_hist", &s->ifs[i].rx_h);                             /* kbit/s */
        hist(o, "tx_hist", &s->ifs[i].tx_h);
        cJSON_AddItemToArray(ifs, o);
    }
    hist(n, "cameras_in_hist", &s->in_h);                                /* kbit/s */

    cJSON *dk = cJSON_AddArrayToObject(d, "disks");
    for (int i = 0; dk && i < s->n_disks && i < UI_STAT_DISKS; ++i) {
        const ui_stat_disk_t *x = &s->disk[i];
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", x->name);
        cJSON_AddStringToObject(o, "model", x->what);
        cJSON_AddBoolToObject(o, "usb", x->usb);
        cJSON_AddBoolToObject(o, "pool", x->pool);              /* holds a recording pool: full by design */
        cJSON_AddNumberToObject(o, "size", (double)x->size);
        cJSON_AddNumberToObject(o, "used", (double)x->used);
        const char *hv = health(x->health);
        if (hv) cJSON_AddStringToObject(o, "health", hv);
        else cJSON_AddNullToObject(o, "health");
        num_or_null(o, "temperature", x->temp >= 0, x->temp);
        cJSON_AddStringToObject(o, "state", x->state);
        cJSON_AddBoolToObject(o, "fault", x->fault);
        hist(o, "write_hist", &x->wr);                                   /* KiB/s */
        hist(o, "read_hist", &x->rd);
        cJSON_AddItemToArray(dk, o);
    }

    cJSON *r = cJSON_AddObjectToObject(d, "recording");
    cJSON_AddNumberToObject(r, "rate", (double)s->rec_rate);             /* bytes/s */
    hist(r, "rate_hist", &s->rec_h);                                     /* kbit/s */
    cJSON *ts = cJSON_AddArrayToObject(r, "targets");
    for (int i = 0; ts && i < s->n_targets && i < UI_STAT_TARGETS; ++i) {
        const ui_stat_target_t *x = &s->target[i];
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "id", x->id);
        cJSON_AddStringToObject(o, "state", x->state);
        cJSON_AddBoolToObject(o, "fault", x->fault);
        num_or_null(o, "oldest", x->oldest > 0, (double)x->oldest);
        cJSON_AddNumberToObject(o, "rate", (double)x->rate);
        cJSON_AddNumberToObject(o, "chunks", x->chunks);
        cJSON_AddNumberToObject(o, "used", x->used);
        cJSON_AddItemToArray(ts, o);
    }
    cJSON *im = cJSON_AddObjectToObject(r, "images");
    cJSON_AddBoolToObject(im, "ready", s->img_ready);
    cJSON_AddNumberToObject(im, "used", (double)s->img_used);
    cJSON_AddNumberToObject(im, "limit", (double)s->img_limit);
    cJSON_AddNumberToObject(im, "count", s->img_count);

    cJSON *al = cJSON_AddObjectToObject(d, "alarms");
    cJSON_AddNumberToObject(al, "active", s->alarms);
    hist(al, "active_hist", &s->alarm_h);

    cJSON *sh = cJSON_AddArrayToObject(d, "shares");
    for (int i = 0; sh && i < s->n_shares && i < UI_STAT_SHARES; ++i) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", s->share[i].name);
        cJSON_AddBoolToObject(o, "mounted", s->share[i].mounted);
        cJSON_AddBoolToObject(o, "pool", s->share[i].pool);
        cJSON_AddNumberToObject(o, "size", (double)s->share[i].size);
        cJSON_AddNumberToObject(o, "used", (double)s->share[i].used);
        cJSON_AddItemToArray(sh, o);
    }
    cJSON *p = cJSON_AddObjectToObject(d, "p2p");
    cJSON_AddNumberToObject(p, "enabled", s->p2p_set);
    cJSON_AddNumberToObject(p, "connected", s->p2p_up);
    free(s);
    return 0;
}
