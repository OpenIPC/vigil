/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ev_ram.c — detections' pictures in memory (see ev_ram.h). */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ev_ram.h"
#include "rec_fmt.h"

typedef struct {
    int            cam, type;           /* cam 0: free */
    time_t         t;
    char           plate[25];
    int            unconfirmed, own;
    char           name[SNAP_NAME_MAX];
    unsigned char *jpeg;
    size_t         len;
} ent_t;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static ent_t           g_e[EV_RAM_MAX];
static unsigned        g_n;             /* ever noted: the newest is g_e[(g_n - 1) % EV_RAM_MAX] */
static unsigned        g_names;         /* names given */
static size_t          g_bytes;

/* The `i`th newest (0 the newest), or NULL. Locked, as all the static ones. */
static ent_t *newest(unsigned i) { return i < g_n && i < EV_RAM_MAX ? &g_e[(g_n - 1 - i) % EV_RAM_MAX] : NULL; }

static void drop_pic(ent_t *e)
{
    g_bytes -= e->len;
    free(e->jpeg);
    e->jpeg = NULL;
    e->len = 0;
}

/* A new name for its picture; the milliseconds tell two of a second apart. */
static void name_it(ent_t *e)
{
    if (snap_name(e->name, sizeof e->name, e->cam, e->t, (int)(g_names++ % 1000), rec_event_name(e->type)) < 0) e->name[0] = 0;
}

unsigned ev_ram_note(int cam, int type, time_t t, const char *plate, int unconfirmed)
{
    if (cam < 1 || type < 1) return 0;
    pthread_mutex_lock(&g_mu);
    ent_t *e = &g_e[g_n % EV_RAM_MAX];
    drop_pic(e);
    memset(e, 0, sizeof *e);
    e->cam = cam;
    e->type = type;
    e->t = t;
    e->unconfirmed = unconfirmed;
    snprintf(e->plate, sizeof e->plate, "%s", plate ? plate : "");
    name_it(e);
    unsigned id = ++g_n;
    pthread_mutex_unlock(&g_mu);
    return id;
}

static ent_t *of(int cam, int type, time_t t, const char *plate)
{
    ent_t *e;
    for (unsigned i = 0; (e = newest(i)) != NULL; ++i)
        if (e->cam == cam && e->type == type && e->t <= t + 2 && t - e->t <= EV_RAM_WAIT_S &&
            (!plate || !plate[0] || !strcmp(e->plate, plate)))
            return e;
    return NULL;
}

/* The detection noted as `id`, while it is among the last ones. */
static ent_t *by_id(unsigned id) { return id && id <= g_n ? newest(g_n - id) : NULL; }

/* A copy of the JPEG to detection `id`, or with 0 to the newest that fits. */
static int put(unsigned id, int cam, int type, time_t t, const char *plate, int own, const void *jpeg, size_t len)
{
    if (!jpeg || !len || len > EV_RAM_ONE) return -1;
    unsigned char *c = malloc(len);
    if (!c) return -1;
    memcpy(c, jpeg, len);
    pthread_mutex_lock(&g_mu);
    ent_t *e = id ? by_id(id) : of(cam, type, t, plate);
    int ok = e && e->name[0] && (!e->jpeg || (own && !e->own));
    if (ok) {
        if (e->jpeg) name_it(e);
        drop_pic(e);
        e->jpeg = c;
        e->len = len;
        e->own = own;
        g_bytes += len;
        for (unsigned i = EV_RAM_MAX; i-- > 0 && g_bytes > EV_RAM_BYTES;) {
            ent_t *o = newest(i);
            if (o && o != e) drop_pic(o);
        }
    }
    pthread_mutex_unlock(&g_mu);
    if (!ok) free(c);
    return ok ? 0 : -1;
}

int ev_ram_put(int cam, int type, time_t t, const char *plate, int own, const void *jpeg, size_t len)
{
    return put(0, cam, type, t, plate, own, jpeg, len);
}

int ev_ram_fill(unsigned id, const void *jpeg, size_t len) { return id ? put(id, 0, 0, 0, NULL, 0, jpeg, len) : -1; }

int ev_ram_wants(unsigned id)
{
    pthread_mutex_lock(&g_mu);
    ent_t *e = by_id(id);
    int rc = e && !e->jpeg;
    pthread_mutex_unlock(&g_mu);
    return rc;
}

int ev_ram_find(int cam, int type, time_t t, const char *plate, char name[SNAP_NAME_MAX])
{
    ent_t *e, *best = NULL;
    time_t off = 3;
    pthread_mutex_lock(&g_mu);
    for (unsigned i = 0; (e = newest(i)) != NULL; ++i) {
        time_t d = e->t < t ? t - e->t : e->t - t;
        if (e->cam != cam || e->type != type || d >= off) continue;
        if (plate && plate[0] && strcmp(e->plate, plate)) continue;
        best = e;
        off = d;
    }
    int rc = best && best->jpeg ? 0 : -1;       /* a nearer one without: not its neighbour's */
    if (rc == 0) memcpy(name, best->name, SNAP_NAME_MAX);
    pthread_mutex_unlock(&g_mu);
    return rc;
}

int ev_ram_read(const char *name, unsigned char **jpeg, size_t *len)
{
    int rc = -1;
    ent_t *e;
    *jpeg = NULL;
    *len = 0;
    pthread_mutex_lock(&g_mu);
    for (unsigned i = 0; rc < 0 && (e = newest(i)) != NULL; ++i) {
        if (!e->jpeg || strcmp(e->name, name)) continue;
        if ((*jpeg = malloc(e->len)) == NULL) break;
        memcpy(*jpeg, e->jpeg, e->len);
        *len = e->len;
        rc = 0;
    }
    pthread_mutex_unlock(&g_mu);
    return rc;
}

int ev_ram_plates(time_t from, time_t to, ev_ram_plate_t *out, int max)
{
    int n = 0;
    ent_t *e;
    pthread_mutex_lock(&g_mu);
    for (unsigned i = EV_RAM_MAX; i-- > 0 && n < max;) {
        if ((e = newest(i)) == NULL || e->type != REC_EV_PLATE || e->t < from || e->t >= to) continue;
        out[n].time = e->t;
        out[n].cam = e->cam;
        out[n].unconfirmed = e->unconfirmed;
        memcpy(out[n].text, e->plate, sizeof out[n].text);
        ++n;
    }
    pthread_mutex_unlock(&g_mu);
    return n;
}

void ev_ram_clear(void)
{
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < EV_RAM_MAX; ++i) drop_pic(&g_e[i]);
    memset(g_e, 0, sizeof g_e);
    g_n = 0;
    g_names = 0;
    g_bytes = 0;
    pthread_mutex_unlock(&g_mu);
}
