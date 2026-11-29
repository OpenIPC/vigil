/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_ai_bridge.c — the AI page's part of the UI's model (ui_model.h, ui_ai_t):
 * the cameras' detection settings through detect.h's worker, their events
 * found again and counted (ai_events.h), and pictures for the page.
 *
 * Pictures are decoded off the UI thread by a worker of this file's own:
 * a camera's picture now (the JPEG the app's hook gives: snapshot.h's,
 * the camera's own or the decoder's) or a kept snapshot (an event's
 * thumbnail), made small (jpeg_dec.h) and kept until the page drops them.
 * At most PICS of them; a request past that has none. Everything else is
 * called on the UI thread and returns at once or after a bounded read of
 * the store and the logs. */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "ai_events.h"
#include "plate.h"
#include "detect.h"
#include "jpeg_dec.h"
#include "log.h"
#include "ui_ai_bridge.h"
#include "ui_play.h"
#include "ui_bridge.h"

#define PICS       24
#define FILE_MAX   (8u << 20)

/* ---- detection ----------------------------------------------------------------------------- */

static void to_ui(const det_info_t *i, ui_det_t *o)
{
    memset(o, 0, sizeof *o);
    o->state = i->state == DET_OFF ? UI_DET_OFF : i->state == DET_IDLE ? UI_DET_IDLE : i->state == DET_BUSY
             ? UI_DET_BUSY : i->state == DET_READY ? UI_DET_READY : i->state == DET_NONE ? UI_DET_NONE : UI_DET_ERROR;
    snprintf(o->backend, sizeof o->backend, "%s", det_backend_name(i->backend));
    snprintf(o->error, sizeof o->error, "%s", i->error);
    const det_caps_t *c = &i->caps;
    o->supported = c->supported;
    o->switchable = c->switchable;
    o->sensitive = c->sensitive;
    for (int k = 0; k < UI_DET_KINDS && k < DET_KINDS; ++k) {
        o->sens_step[k] = c->sens_step[k];
        o->sens[k] = i->set.sens[k];
    }
    o->cols = c->cols;
    o->rows = c->rows;
    o->max_lines = c->max_lines;
    o->max_fields = c->max_fields;
    o->line_dir = c->line_dir;
    o->field_pts = c->field_pts;
    o->max_shapes = c->max_shapes;
    o->enabled = i->set.enabled;
    memcpy(o->grid, i->set.grid, sizeof o->grid);
    o->n_lines = i->set.n_lines;
    for (int k = 0; k < UI_DET_LINES; ++k) {
        const det_line_t *l = &i->set.lines[k];
        o->lines[k] = (ui_det_line_t){ { l->a.x, l->a.y }, { l->b.x, l->b.y }, l->dir };
    }
    o->n_fields = i->set.n_fields;
    for (int k = 0; k < UI_DET_FIELDS; ++k) {
        o->fields[k].n = i->set.fields[k].n;
        for (int p = 0; p < UI_DET_PTS; ++p)
            o->fields[k].p[p] = (ui_pt_t){ i->set.fields[k].p[p].x, i->set.fields[k].p[p].y };
    }
    o->verified = i->verified;
    snprintf(o->mismatch, sizeof o->mismatch, "%s", i->mismatch);
    o->gen = i->gen;
}

_Static_assert(UI_DET_GRID == DET_GRID_MAX && UI_DET_LINES == DET_LINES_MAX && UI_DET_FIELDS == DET_FIELDS_MAX &&
               UI_DET_PTS == DET_PTS_MAX && UI_DET_COORD == DET_COORD && UI_DET_KINDS == DET_KINDS,
               "ui_det_t follows detect.h");

static int det_read_ui(int ch) { return det_request_read(ch); }

static int det_write_ui(int ch, const ui_det_t *w)
{
    det_set_t s;
    memset(&s, 0, sizeof s);
    s.enabled = w->enabled;
    for (int k = 0; k < DET_KINDS; ++k) s.sens[k] = w->sens[k];
    memcpy(s.grid, w->grid, sizeof s.grid);
    s.n_lines = w->n_lines < 0 ? 0 : w->n_lines > DET_LINES_MAX ? DET_LINES_MAX : w->n_lines;
    for (int k = 0; k < DET_LINES_MAX; ++k)
        s.lines[k] = (det_line_t){ { w->lines[k].a.x, w->lines[k].a.y }, { w->lines[k].b.x, w->lines[k].b.y },
                                   w->lines[k].dir };
    s.n_fields = w->n_fields < 0 ? 0 : w->n_fields > DET_FIELDS_MAX ? DET_FIELDS_MAX : w->n_fields;
    for (int k = 0; k < DET_FIELDS_MAX; ++k) {
        s.fields[k].n = w->fields[k].n;
        for (int p = 0; p < DET_PTS_MAX; ++p) s.fields[k].p[p] = (det_pt_t){ w->fields[k].p[p].x, w->fields[k].p[p].y };
    }
    vg_log("detection: CAM%d: settings to be written, asked on the screen", ch + 1);
    return det_request_write(ch, &s);
}

static void det_get_ui(int ch, ui_det_t *out)
{
    det_info_t i;
    det_poll(ch, &i);
    to_ui(&i, out);
}

/* ---- pictures ------------------------------------------------------------------------------- */

typedef struct {
    char      key[72];
    int       max_w, max_h;
    int       state;                    /* 0 queued or decoding, 1 ready, -1 none */
    uint32_t *px;
    int       w, h;
} pic_t;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cv = PTHREAD_COND_INITIALIZER;
static pic_t           g_pic[PICS];
static int             g_n, g_worker, g_quit;
static unsigned        g_drops;             /* moves with every drop: a decode that finishes after it is thrown away */
static pthread_t       g_thread;
static char            g_snap_dir[256];
static ui_ai_jpeg_fn   g_jpeg;

void ui_ai_set_jpeg(ui_ai_jpeg_fn fn) { g_jpeg = fn; }

static int read_file(const char *path, uint8_t **out, size_t *len)
{
    FILE *f = fopen(path, "rb");
    struct stat st;
    if (!f) return -1;
    if (fstat(fileno(f), &st) < 0 || st.st_size <= 0 || (uint64_t)st.st_size > FILE_MAX) {
        fclose(f);
        return -1;
    }
    *out = malloc((size_t)st.st_size);
    *len = *out ? fread(*out, 1, (size_t)st.st_size, f) : 0;
    fclose(f);
    if (!*out || *len != (size_t)st.st_size) {
        free(*out);
        return -1;
    }
    return 0;
}

static void *worker(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&g_mu);
    for (;;) {
        int k = -1;
        for (int i = 0; i < g_n && k < 0; ++i)
            if (g_pic[i].state == 0) k = i;
        if (k < 0) {
            if (g_quit) break;
            pthread_cond_wait(&g_cv, &g_mu);
            continue;
        }
        pic_t job = g_pic[k];
        unsigned drops = g_drops;
        char dir[256];
        snprintf(dir, sizeof dir, "%s", g_snap_dir);
        ui_ai_jpeg_fn jpeg = g_jpeg;
        pthread_mutex_unlock(&g_mu);

        uint8_t *data = NULL;
        size_t len = 0;
        int ok = -1, ch;
        uint32_t *px = NULL;
        int w = 0, h = 0;
        if (sscanf(job.key, "live:%d", &ch) == 1) {
            /* The camera's own JPEG, else (none, or one TJpgDec cannot
             * take) the decoder's picture. */
            for (int nvr = 0; nvr < 2 && ok < 0 && jpeg; ++nvr) {
                unsigned char *j = NULL;
                if (jpeg(ch, nvr, &j, &len) == 0) ok = jpeg_dec_xrgb(j, len, job.max_w, job.max_h, &px, &w, &h);
                free(j);
            }
        } else if (dir[0] && !strchr(job.key, '/')) {
            char path[400];
            snprintf(path, sizeof path, "%s/%s", dir, job.key);
            ok = read_file(path, &data, &len);
            if (ok == 0) ok = jpeg_dec_xrgb(data, len, job.max_w, job.max_h, &px, &w, &h);
            free(data);
        }

        pthread_mutex_lock(&g_mu);
        /* Still wanted (no drop meanwhile, the same slot)? */
        if (drops == g_drops && !strcmp(g_pic[k].key, job.key) && g_pic[k].state == 0) {
            g_pic[k].state = ok == 0 ? 1 : -1;
            g_pic[k].px = px;
            g_pic[k].w = w;
            g_pic[k].h = h;
            px = NULL;
        }
        free(px);
    }
    pthread_mutex_unlock(&g_mu);
    return NULL;
}

static int picture(const char *key, int max_w, int max_h, ui_pic_t *out)
{
    pthread_mutex_lock(&g_mu);
    int rc = -1;
    for (int i = 0; i < g_n; ++i)
        if (!strcmp(g_pic[i].key, key) && g_pic[i].max_w == max_w && g_pic[i].max_h == max_h) {
            rc = g_pic[i].state;
            if (rc == 1) *out = (ui_pic_t){ g_pic[i].w, g_pic[i].h, g_pic[i].px };
            pthread_mutex_unlock(&g_mu);
            return rc;
        }
    if (g_n < PICS && strlen(key) < sizeof g_pic[0].key) {
        if (!g_worker && pthread_create(&g_thread, NULL, worker, NULL) == 0) g_worker = 1;
        if (g_worker) {
            pic_t *p = &g_pic[g_n++];
            memset(p, 0, sizeof *p);
            snprintf(p->key, sizeof p->key, "%s", key);
            p->max_w = max_w;
            p->max_h = max_h;
            pthread_cond_signal(&g_cv);
            rc = 0;
        }
    }
    pthread_mutex_unlock(&g_mu);
    return rc;
}

static void pictures_drop(void)
{
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_n; ++i) free(g_pic[i].px);
    memset(g_pic, 0, sizeof g_pic);
    g_n = 0;
    ++g_drops;
    pthread_mutex_unlock(&g_mu);
}

void ui_ai_stop(void)
{
    pthread_mutex_lock(&g_mu);
    g_quit = 1;
    int had = g_worker;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
    if (had) pthread_join(g_thread, NULL);
    pictures_drop();
    pthread_mutex_lock(&g_mu);
    g_worker = g_quit = 0;
    pthread_mutex_unlock(&g_mu);
}

/* ---- search and statistics ----------------------------------------------------------------- */

static void sources(ai_sources_t *src)
{
    char dir[256];
    ai_sources_now(src, dir, sizeof dir);
    pthread_mutex_lock(&g_mu);
    snprintf(g_snap_dir, sizeof g_snap_dir, "%s", src->snap_dir ? dir : "");
    pthread_mutex_unlock(&g_mu);
    src->snap_dir = src->snap_dir ? g_snap_dir : NULL;
}

static int search(unsigned cams, unsigned types, long long from, long long to, ui_ai_event_t *out, int max)
{
    ai_sources_t src;
    sources(&src);
    ai_query_t q = { (time_t)from, (time_t)to, cams, types, 0 };
    ai_event_t *ev = max > 0 ? malloc((size_t)max * sizeof *ev) : NULL;
    int n = ai_events_search(&src, &q, ev, ev ? max : 0);
    for (int i = 0; ev && i < n && i < max; ++i) {
        ui_ai_event_t *o = &out[i];
        memset(o, 0, sizeof *o);
        o->time = ev[i].time;
        o->dur_ms = ev[i].dur_ms;
        o->cam = ev[i].cam;
        o->type = ev[i].type;
        o->recorded = ev[i].recorded;
        o->from_log = ev[i].from_log;
        snprintf(o->snapshot, sizeof o->snapshot, "%s", ev[i].snapshot);
        plate_latin(ev[i].plate, o->plate, sizeof o->plate);
    }
    free(ev);
    return n;
}

static int plates(unsigned cams, const char *match, long long from, long long to, ui_ai_plate_t *out, int max)
{
    ai_sources_t src;
    sources(&src);
    ai_query_t q = { (time_t)from, (time_t)to, cams, 0, 0 };
    ai_plate_t *pl = max > 0 ? malloc((size_t)max * sizeof *pl) : NULL;
    int n = ai_plates_search(&src, &q, match, pl, pl ? max : 0);
    for (int i = 0; pl && i < n && i < max; ++i) {
        ui_ai_plate_t *o = &out[i];
        memset(o, 0, sizeof *o);
        o->time = pl[i].time;
        o->cam = pl[i].cam;
        plate_latin(pl[i].text, o->plate, sizeof o->plate);
        snprintf(o->country, sizeof o->country, "%s", pl[i].country);
        snprintf(o->kind, sizeof o->kind, "%s", pl[i].kind);
        o->conf = pl[i].conf;
        o->recorded = pl[i].recorded;
        snprintf(o->snapshot, sizeof o->snapshot, "%s", pl[i].snapshot);
    }
    free(pl);
    return n;
}

_Static_assert(UI_BAK_EV_TYPES == REC_EV_TYPES && UI_AI_BUCKETS == AI_BUCKETS_MAX, "ui_ai_stats_t follows ai_events.h");

static int stats(unsigned cams, long long from, long long to, int bucket_s, ui_ai_stats_t *out)
{
    ai_stats_t *st = malloc(sizeof *st);
    if (!st) return -1;
    if (ai_stats_init(st, (time_t)from, (time_t)to, bucket_s) < 0) {
        free(st);
        return -1;
    }
    ai_sources_t src;
    ai_sources_now(&src, NULL, 0);
    ai_query_t q = { (time_t)from, (time_t)to, cams, 0, 1 };
    int rc = ai_stats_collect(&src, &q, st);
    memset(out, 0, sizeof *out);
    out->n_buckets = st->n_buckets;
    out->bucket_s = st->bucket_s;
    for (int i = 0; i <= st->n_buckets; ++i) out->start[i] = st->start[i];
    memcpy(out->by_bucket, st->by_bucket, sizeof out->by_bucket);
    memcpy(out->by_cam, st->by_cam, sizeof out->by_cam);
    memcpy(out->total, st->total, sizeof out->total);
    out->events = st->events;
    free(st);
    return rc;
}

/* An event's Play: PLAYBACK on its camera from `t` (the page gives the
 * event's start less record.pre_s), with the playback permission. */
static void play(int ch, long long t) { ui_play_open(ch, t * 1000); }

static const ui_ai_t k_ai = {
    .det_read = det_read_ui, .det_write = det_write_ui, .det_get = det_get_ui,
    .picture = picture, .pictures_drop = pictures_drop,
    .search = search, .stats = stats, .plates = plates,
    .play = play,
};

const ui_ai_t *ui_ai_model(void) { return &k_ai; }
