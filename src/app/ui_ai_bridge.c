/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_ai_bridge.c — the AI page's part of the UI's model (ui_model.h, ui_ai_t):
 * the cameras' detection settings through detect.h's worker, their events
 * found again and counted (ai_events.h), and pictures for the page.
 *
 * Pictures are decoded off the UI thread by a worker of this file's own:
 * a camera's picture now (the JPEG the app's hook gives: snapshot.h's,
 * the camera's own or the decoder's), a kept snapshot (an event's
 * thumbnail) or a picture the camera sent with a detection (ai_img.h:
 * "img:<id>:f" the frame, "img:<id>:t" the target), made small
 * (jpeg_dec.h) and kept until the page drops them. Two owners each keep
 * at most PICS of them (a request past that has none): the AI page, and
 * PLAYBACK, which opens on top of it and must not drop the AI page's.
 * The questions that read the store and the logs (searches, counts, the
 * heatmap, a day's summary, faces) run on a second worker, the jobs'
 * (job_start): on a busy recorder with a slow disk one took seconds, and
 * the screen stood still meanwhile. One at a time, in order; a count says
 * how far it is and stops at its next day when no longer wanted. */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "schema.h"
#include "activity.h"
#include "day_sum.h"
#include "face_emb.h"
#include "hal_detect.h"
#include "recdet.h"
#include "ai_events.h"
#include "ai_img.h"
#include "ev_ram.h"
#include "plate.h"
#include "detect.h"
#include "snap_where.h"
#include "jpeg_dec.h"
#include "log.h"
#include "lost_job.h"
#include "rec_read.h"
#include "rec_store.h"
#include "ui_ai_bridge.h"
#include "ui_i18n.h"
#include "ui_play.h"
#include "ui_bridge.h"
#include "vg_thread.h"

#define PICS       64              /* the most any owner keeps: the reorder window's, a channel each */
#define OWNERS     4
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
    o->can_siren = c->siren;
    o->can_repeat = c->repeat;
    o->can_light = c->light;
    o->can_traces = c->traces;
    o->n_sounds = c->n_sounds;
    for (int k = 0; k < UI_DET_SOUNDS; ++k) {
        o->sounds[k].id = c->sounds[k].id;
        snprintf(o->sounds[k].name, sizeof o->sounds[k].name, "%s", c->sounds[k].name);
    }
    const det_alarm_t *al = &i->set.alarm;
    o->siren = al->siren;
    o->sound = al->sound;
    o->repeat = al->repeat;
    o->light = al->light;
    o->traces = al->traces;
    o->verified = i->verified;
    snprintf(o->mismatch, sizeof o->mismatch, "%s", i->mismatch);
    o->gen = i->gen;
}

_Static_assert(UI_DET_GRID == DET_GRID_MAX && UI_DET_LINES == DET_LINES_MAX && UI_DET_FIELDS == DET_FIELDS_MAX &&
               UI_DET_PTS == DET_PTS_MAX && UI_DET_SOUNDS == DET_SOUNDS && UI_DET_REPEAT_MAX == DET_REPEAT_MAX && UI_DET_COORD == DET_COORD && UI_DET_KINDS == DET_KINDS,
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
    s.alarm = (det_alarm_t){ w->siren, w->sound, w->repeat, w->light, w->traces };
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
    char      key[96];
    int       max_w, max_h;
    int       state;                    /* 0 queued, 2 being made, 1 ready, -1 none */
    uint32_t *px;
    int       w, h;
    /* A recording's picture there was no decoder for: queued again until
     * LATER_MAX times, not before `due` (ms, monotonic). */
    int       tries;
    long long due;
} pic_t;

#define LATER_MAX 5
#define LATER_MS  2000

static long long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000ll + t.tv_nsec / 1000000;
}

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cv = PTHREAD_COND_INITIALIZER;
static pic_t           g_pics[OWNERS][PICS];
static int             g_ns[OWNERS], g_workers, g_quit;
/* Each owner's drops: a decode that finishes after its owner's drop is thrown away. */
static unsigned        g_drops_of[OWNERS];
/* Several at once: a camera's own JPEG is a network round trip (seconds
 * for a slow one), and a window of every channel's (Channels' Reorder)
 * would wait for them one by one. */
#define WORKERS 4
static pthread_t       g_threads[WORKERS];
static snap_dirs_t     g_snap_dirs;     /* written by the UI's thread under g_mu */
static ui_ai_jpeg_fn   g_jpeg;

void ui_ai_set_jpeg(ui_ai_jpeg_fn fn) { g_jpeg = fn; }

/* A page's picture of its camera (live:) one at a time: one of 4K is some
 * 15 MiB while it is made and 2 to 4 as a JPEG, and a click on camera
 * after camera (Heatmap) had as many as there are workers. */
static pthread_mutex_t g_live_mu = PTHREAD_MUTEX_INITIALIZER;

/* The page that asked has gone, or gone to another camera. */
static int dropped(int owner, unsigned drops)
{
    pthread_mutex_lock(&g_mu);
    int d = g_quit || drops != g_drops_of[owner];
    pthread_mutex_unlock(&g_mu);
    return d;
}

static ui_ai_thumb_fn g_thumb;
void ui_ai_set_thumb(ui_ai_thumb_fn fn) { g_thumb = fn; }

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

/* A detection's picture (img:<id>:f|t|p) or a kept snapshot's JPEG. */
static int load_jpeg(const char *key, const snap_dirs_t *dirs, uint8_t **data, size_t *len)
{
    unsigned long long id;
    char which;
    char path[400];
    if (sscanf(key, "img:%llu:%c", &id, &which) == 2) {
        char root[256];
        if (ai_img_root(root, sizeof root) < 0) return -1;
        return ai_img_read_id(root, id, which == 'f' ? AI_PIC_FULL : which == 'p' ? AI_PIC_PLATE : AI_PIC_TARGET, data, len);
    }
    if (strchr(key, '/') || strchr(key, ':')) return -1;
    if (ev_ram_read(key, data, len) == 0) return 0;     /* no disk: kept in memory */
    return snap_find(dirs, key, path, sizeof path) == 0 ? read_file(path, data, len) : -1;
}

/* The part `c` (fractions) of an XRGB picture made `ow` x `oh` at most,
 * its shape kept, averaging what each pixel covers. */
static uint32_t *xrgb_part(const uint32_t *px, int w, int h, const det_box_t *c, int ow, int oh, int *rw, int *rh)
{
    int x0 = (int)(c->x * w), y0 = (int)(c->y * h), pw = (int)(c->w * w + 0.5f), ph = (int)(c->h * h + 0.5f);
    if (pw < 1) pw = 1;
    if (ph < 1) ph = 1;
    if (x0 + pw > w) x0 = w - pw;
    if (y0 + ph > h) y0 = h - ph;
    if (x0 < 0 || y0 < 0) return NULL;
    /* the room's shape: never larger than the part (no scaling up) */
    int dw = ow, dh = (int)((long long)ow * ph / pw);
    if (dh > oh) {
        dh = oh;
        dw = (int)((long long)oh * pw / ph);
    }
    if (dw > pw) dw = pw, dh = ph;
    if (dw < 1 || dh < 1) return NULL;
    uint32_t *o = malloc((size_t)dw * dh * 4);
    if (!o) return NULL;
    for (int y = 0; y < dh; ++y) {
        int sy0 = y0 + y * ph / dh, sy1 = y0 + (y + 1) * ph / dh;
        if (sy1 <= sy0) sy1 = sy0 + 1;
        for (int x = 0; x < dw; ++x) {
            int sx0 = x0 + x * pw / dw, sx1 = x0 + (x + 1) * pw / dw;
            if (sx1 <= sx0) sx1 = sx0 + 1;
            unsigned r = 0, g = 0, b = 0, n = 0;
            for (int yy = sy0; yy < sy1; ++yy)
                for (int xx = sx0; xx < sx1; ++xx, ++n) {
                    uint32_t v = px[(size_t)yy * w + xx];
                    r += v >> 16 & 255;
                    g += v >> 8 & 255;
                    b += v & 255;
                }
            o[(size_t)y * dw + x] = 0xFF000000u | (r / n) << 16 | (g / n) << 8 | (b / n);
        }
    }
    *rw = dw;
    *rh = dh;
    return o;
}

/* "crop:<box>:<key>": key's picture around the box, at most max_w x max_h. */
#define CROP_DEC_W 640                 /* decoded at most this large first: a 4K JPEG never in RAM whole */
#define CROP_DEC_H 360
static int crop_pic(const char *box_hex, const char *key, const snap_dirs_t *dirs, int max_w, int max_h,
                    uint32_t **px, int *w, int *h)
{
    unsigned v[4];
    if (sscanf(box_hex, "%2x%2x%2x%2x", &v[0], &v[1], &v[2], &v[3]) != 4) return -1;
    uint8_t box[4] = { (uint8_t)v[0], (uint8_t)v[1], (uint8_t)v[2], (uint8_t)v[3] };
    uint8_t *data = NULL;
    size_t len = 0;
    uint32_t *full = NULL;
    int fw = 0, fh = 0;
    if (load_jpeg(key, dirs, &data, &len) < 0) return -1;
    int rc = jpeg_dec_xrgb(data, len, CROP_DEC_W, CROP_DEC_H, &full, &fw, &fh);
    free(data);
    if (rc < 0) return -1;
    det_box_t c;
    day_sum_crop(box, (float)max_w / max_h * fh / fw, 0.2f, &c);
    *px = xrgb_part(full, fw, fh, &c, max_w, max_h, w, h);
    free(full);
    return *px ? 0 : -1;
}

static void *worker(void *arg)
{
    vg_thread_name("ui-ai");
    (void)arg;
    pthread_mutex_lock(&g_mu);
    for (;;) {
        /* Stopping: the pictures still queued would never be shown (a
         * camera's JPEG is a network round trip each), not taken. */
        if (g_quit) break;
        int k = -1, ow = 0, later = 0;
        long long now = now_ms();
        for (int o = 0; o < OWNERS && k < 0; ++o)
            for (int i = 0; i < g_ns[o] && k < 0; ++i)
                if (g_pics[o][i].state == 0 && g_pics[o][i].due > now) later = 1;
                else if (g_pics[o][i].state == 0) {
                    k = i;
                    ow = o;
                    g_pics[o][i].state = 2;     /* this worker's */
                }
        if (k < 0) {
            if (later) {
                struct timespec until;
                clock_gettime(CLOCK_MONOTONIC, &until);
                until.tv_nsec += 500 * 1000000l;
                if (until.tv_nsec >= 1000000000l) ++until.tv_sec, until.tv_nsec -= 1000000000l;
                pthread_cond_timedwait(&g_cv, &g_mu, &until);
            } else
                pthread_cond_wait(&g_cv, &g_mu);
            continue;
        }
        pic_t job = g_pics[ow][k];
        unsigned drops = g_drops_of[ow];
        static __thread snap_dirs_t dirs;   /* each worker's own copy */
        dirs = g_snap_dirs;
        ui_ai_jpeg_fn jpeg = g_jpeg;
        pthread_mutex_unlock(&g_mu);

        uint8_t *data = NULL;
        size_t len = 0;
        int ok = -1, ch;
        uint32_t *px = NULL;
        int w = 0, h = 0;
        unsigned long long id;
        char which;
        char hx[12], rest[96];
        long long t;
        ui_ai_thumb_fn thumb = g_thumb;
        if (sscanf(job.key, "img:%llu:%c", &id, &which) == 2) {
            /* A detection's picture: the images share's file. */
            ok = load_jpeg(job.key, &dirs, &data, &len);
            if (ok == 0) ok = jpeg_dec_xrgb(data, len, job.max_w, job.max_h, &px, &w, &h);
            free(data);
        } else if (sscanf(job.key, "crop:%8[0-9a-f]:%95s", hx, rest) == 2) {
            ok = crop_pic(hx, rest, &dirs, job.max_w, job.max_h, &px, &w, &h);
        } else if (sscanf(job.key, "rec:%d:%lld:%11s", &ch, &t, hx) == 3) {
            /* A recording's picture: made (and kept) by the app. */
            unsigned v[4];
            uint8_t box[4];
            int has = sscanf(hx, "%2x%2x%2x%2x", &v[0], &v[1], &v[2], &v[3]) == 4;
            for (int i = 0; i < 4; ++i) box[i] = has ? (uint8_t)v[i] : 0;
            unsigned char *j = NULL;
            char err[160];
            if (thumb) ok = thumb(ch, (time_t)t, has ? box : NULL, &j, &len, err, sizeof err);
            if (ok == 0)
                ok = jpeg_dec_xrgb(j, len, job.max_w, job.max_h, &px, &w, &h);
            free(j);
        } else if (sscanf(job.key, "live:%d", &ch) == 1 || sscanf(job.key, "now:%d", &ch) == 1) {
            /* live: the camera's own JPEG (full size), else (none, or one
             * TJpgDec cannot take) the decoder's picture. now: the
             * decoder's first (local, at once for a channel on the screen),
             * else the camera's. */
            int now = job.key[0] == 'n';
            if (!now) pthread_mutex_lock(&g_live_mu);
            for (int t = 0; t < 2 && ok < 0 && jpeg && !dropped(ow, drops); ++t) {
                unsigned char *j = NULL;
                if (jpeg(ch, now ? !t : t, &j, &len) == 0) ok = jpeg_dec_xrgb(j, len, job.max_w, job.max_h, &px, &w, &h);
                free(j);
            }
            if (!now) pthread_mutex_unlock(&g_live_mu);
        } else if (!strchr(job.key, '/')) {
            ok = load_jpeg(job.key, &dirs, &data, &len);
            if (ok == 0) ok = jpeg_dec_xrgb(data, len, job.max_w, job.max_h, &px, &w, &h);
            free(data);
        }

        pthread_mutex_lock(&g_mu);
        /* Still wanted (no drop meanwhile, the same slot)? */
        pic_t *slot = &g_pics[ow][k];
        if (drops == g_drops_of[ow] && !strcmp(slot->key, job.key) && slot->state == 2) {
            slot->state = ok == 0 ? 1 : -1;
            if (ok == -2 && slot->tries++ < LATER_MAX) {
                slot->state = 0;
                slot->due = now_ms() + LATER_MS;
            }
            slot->px = px;
            slot->w = w;
            slot->h = h;
            px = NULL;
        }
        free(px);
    }
    pthread_mutex_unlock(&g_mu);
    return NULL;
}

int ui_ai_picture(int owner, const char *key, int max_w, int max_h, ui_pic_t *out)
{
    if (owner < 0 || owner >= OWNERS) return -1;
    pthread_mutex_lock(&g_mu);
    pic_t *pic = g_pics[owner];
    int rc = -1;
    for (int i = 0; i < g_ns[owner]; ++i)
        if (!strcmp(pic[i].key, key) && pic[i].max_w == max_w && pic[i].max_h == max_h) {
            rc = pic[i].state == 2 ? 0 : pic[i].state;
            if (rc == 1) *out = (ui_pic_t){ pic[i].w, pic[i].h, pic[i].px };
            pthread_mutex_unlock(&g_mu);
            return rc;
        }
    /* The AI page and PLAYBACK keep 32 (a page of results, the Day
     * summary's tiles: 1.5 MB of them at 152 x 86); the reorder window
     * one a channel. */
    int most = owner == UI_AI_PICS_CHANS ? PICS : 32;
    /* a slot let go of (ui_ai_pictures_keep) before a new one */
    int at = 0;
    while (at < g_ns[owner] && pic[at].key[0]) ++at;
    if (at < most && strlen(key) < sizeof pic[0].key) {
        static int timed;
        if (!timed && !g_workers) {     /* nobody waits on it yet: waits by a clock nobody sets */
            pthread_condattr_t ca;
            pthread_condattr_init(&ca);
            pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
            pthread_cond_destroy(&g_cv);
            pthread_cond_init(&g_cv, &ca);
            pthread_condattr_destroy(&ca);
            timed = 1;
        }
        while (g_workers < WORKERS && pthread_create(&g_threads[g_workers], NULL, worker, NULL) == 0) ++g_workers;
        if (g_workers) {
            pic_t *p = &pic[at];
            if (at == g_ns[owner]) ++g_ns[owner];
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

void ui_ai_pictures_drop(int owner)
{
    if (owner < 0 || owner >= OWNERS) return;
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_ns[owner]; ++i) free(g_pics[owner][i].px);
    memset(g_pics[owner], 0, sizeof g_pics[owner]);
    g_ns[owner] = 0;
    ++g_drops_of[owner];
    pthread_mutex_unlock(&g_mu);
}

/* A slot let go of stays where it is (the workers hold slots by number),
 * empty; what is being made for it finds another key there, or none, and is
 * thrown away. */
void ui_ai_pictures_keep(int owner, const char *const *keys, int n)
{
    if (owner < 0 || owner >= OWNERS) return;
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_ns[owner]; ++i) {
        pic_t *p = &g_pics[owner][i];
        int k = 0;
        while (k < n && strcmp(keys[k], p->key)) ++k;
        if (k < n) continue;
        free(p->px);
        memset(p, 0, sizeof *p);
        p->state = -1;
    }
    pthread_mutex_unlock(&g_mu);
}

static int feed_picture(const char *key, int max_w, int max_h, ui_pic_t *out)
{
    return ui_ai_picture(UI_AI_PICS_FEED, key, max_w, max_h, out);
}

static void feed_keep(const char *const *keys, int n) { ui_ai_pictures_keep(UI_AI_PICS_FEED, keys, n); }

static unsigned g_detections;           /* the UI's thread only */
void ui_ai_detection(void) { ++g_detections; }
static unsigned detections(void) { return g_detections; }

static int picture(const char *key, int max_w, int max_h, ui_pic_t *out)
{
    return ui_ai_picture(UI_AI_PICS_PAGE, key, max_w, max_h, out);
}

static void pictures_drop(void) { ui_ai_pictures_drop(UI_AI_PICS_PAGE); }

/* ---- the jobs: long questions off the UI thread -------------------------------------------- */

#define JOBS 8

typedef struct {
    int   id;                       /* 0 a free slot */
    int (*run)(void *arg);
    void (*drop)(void *arg);
    void *arg;
    int   state;                    /* 0 waiting, 1 running, 2 done */
    int   rc, pct, cancel, abandoned;
} job_t;

static struct {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    job_t           j[JOBS];
    int             next_id, up, quit;
    pthread_t       th;
} J = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

static _Thread_local job_t *t_job;  /* the job this thread runs (its progress), NULL none */

/* A count's progress, from the job's thread: its percentage; whether to stop. */
static int job_prog(void *user, int done, int total)
{
    (void)user;
    job_t *j = t_job;
    if (!j) return 0;
    pthread_mutex_lock(&J.mu);
    j->pct = total > 0 ? done * 100 / total : -1;
    int stop = j->cancel;
    pthread_mutex_unlock(&J.mu);
    return stop;
}

static void *job_worker(void *arg)
{
    (void)arg;
    vg_thread_name("ui-ai-job");
    pthread_mutex_lock(&J.mu);
    for (;;) {
        job_t *j = NULL;
        /* the oldest waiting: ids grow */
        for (int i = 0; i < JOBS; ++i)
            if (J.j[i].id && J.j[i].state == 0 && (!j || J.j[i].id < j->id)) j = &J.j[i];
        if (!j) {
            if (J.quit) break;
            pthread_cond_wait(&J.cv, &J.mu);
            continue;
        }
        j->state = 1;
        int skip = j->cancel;
        pthread_mutex_unlock(&J.mu);
        t_job = j;
        int rc = skip ? -2 : j->run(j->arg);
        t_job = NULL;
        pthread_mutex_lock(&J.mu);
        j->rc = rc;
        j->state = 2;
        if (j->abandoned) {
            void (*drop)(void *) = j->drop;
            void *a = j->arg;
            memset(j, 0, sizeof *j);
            pthread_mutex_unlock(&J.mu);
            if (drop) drop(a);
            pthread_mutex_lock(&J.mu);
        }
    }
    pthread_mutex_unlock(&J.mu);
    return NULL;
}

static int job_start(int (*run)(void *arg), void *arg, void (*drop)(void *arg))
{
    if (!run) return -1;
    pthread_mutex_lock(&J.mu);
    if (!J.up && !J.quit) {
        if (pthread_create(&J.th, NULL, job_worker, NULL) == 0) J.up = 1;
    }
    job_t *j = NULL;
    for (int i = 0; i < JOBS && !j; ++i)
        if (!J.j[i].id) j = &J.j[i];
    if (!J.up || !j) {
        pthread_mutex_unlock(&J.mu);
        return -1;
    }
    if (++J.next_id <= 0) J.next_id = 1;
    *j = (job_t){ .id = J.next_id, .run = run, .drop = drop, .arg = arg, .pct = -1 };
    int id = j->id;
    pthread_cond_signal(&J.cv);
    pthread_mutex_unlock(&J.mu);
    return id;
}

static job_t *job_of(int id)
{
    for (int i = 0; i < JOBS && id > 0; ++i)
        if (J.j[i].id == id) return &J.j[i];
    return NULL;
}

static int job_poll(int id, int *rc, int *pct)
{
    pthread_mutex_lock(&J.mu);
    job_t *j = job_of(id);
    int st = !j || j->abandoned ? -1 : j->state == 2 ? 1 : 0;
    if (j && st >= 0) {
        if (pct) *pct = j->pct;
        if (rc) *rc = j->rc;
    }
    if (st == 1) memset(j, 0, sizeof *j);       /* the caller has its arg back */
    pthread_mutex_unlock(&J.mu);
    return st;
}

static void job_cancel(int id)
{
    pthread_mutex_lock(&J.mu);
    job_t *j = job_of(id);
    void (*drop)(void *) = NULL;
    void *a = NULL;
    if (j && j->state != 1) {
        /* done already, or not begun (its slot free at once, so asking
         * again and again cannot fill them): its arg dropped here */
        drop = j->drop;
        a = j->arg;
        memset(j, 0, sizeof *j);
    } else if (j) {
        j->cancel = j->abandoned = 1;           /* the worker drops it when it ends */
    }
    pthread_mutex_unlock(&J.mu);
    if (drop) drop(a);
}

static void jobs_stop(void)
{
    pthread_mutex_lock(&J.mu);
    for (int i = 0; i < JOBS; ++i)
        if (J.j[i].id) J.j[i].cancel = J.j[i].abandoned = 1;
    J.quit = 1;
    int up = J.up;
    pthread_cond_broadcast(&J.cv);
    pthread_mutex_unlock(&J.mu);
    if (up) pthread_join(J.th, NULL);
    pthread_mutex_lock(&J.mu);
    /* the jobs it did not get to */
    for (int i = 0; i < JOBS; ++i)
        if (J.j[i].id) {
            void (*drop)(void *) = J.j[i].drop;
            void *a = J.j[i].arg;
            memset(&J.j[i], 0, sizeof J.j[i]);
            pthread_mutex_unlock(&J.mu);
            if (drop) drop(a);
            pthread_mutex_lock(&J.mu);
        }
    J.up = J.quit = 0;
    pthread_mutex_unlock(&J.mu);
}

void ui_ai_stop(void)
{
    jobs_stop();
    pthread_mutex_lock(&g_mu);
    g_quit = 1;
    int had = g_workers;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
    for (int i = 0; i < had; ++i) pthread_join(g_threads[i], NULL);
    for (int o = 0; o < OWNERS; ++o) ui_ai_pictures_drop(o);
    pthread_mutex_lock(&g_mu);
    g_workers = g_quit = 0;
    pthread_mutex_unlock(&g_mu);
}

/* ---- search and statistics ----------------------------------------------------------------- */

static char g_img_root[256];

static void sources(ai_sources_t *src)
{
    static snap_dirs_t dirs;
    ai_sources_now(src, &dirs);
    ai_sources_img(src, g_img_root, sizeof g_img_root);
    pthread_mutex_lock(&g_mu);
    g_snap_dirs = dirs;
    if (!src->snap_dirs) g_snap_dirs.n = 0;
    pthread_mutex_unlock(&g_mu);
    src->snap_dirs = src->snap_dirs ? &g_snap_dirs : NULL;
}

static int search_area(uint64_t cams, unsigned types, long long from, long long to, const ui_ai_area_t *area,
                       ui_ai_event_t *out, int max)
{
    ai_sources_t src;
    sources(&src);
    ai_query_t q = { (time_t)from, (time_t)to, cams, types, 0, 0, { 0 } };
    if (area) {
        q.has_area = 1;
        q.area = (det_box_t){ area->x, area->y, area->w, area->h };
    }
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
        schema_clean_text(ev[i].plate, o->plate, sizeof o->plate);
        o->img = ev[i].img;
        o->img_pics = ev[i].img_pics;
        o->n_boxes = ev[i].n_boxes;
        memcpy(o->box, ev[i].box, sizeof o->box);
    }
    free(ev);
    return n;
}

static int search(uint64_t cams, unsigned types, long long from, long long to, ui_ai_event_t *out, int max)
{
    return search_area(cams, types, from, to, NULL, out, max);
}

_Static_assert(UI_AI_EV_BOXES == AI_EV_BOXES && UI_AI_HEAT_W == ACT_W && UI_AI_HEAT_H == ACT_H &&
                   UI_AI_HEAT_MOTION == DET_GRID_MOTION && UI_AI_HEAT_PEOPLE == DET_GRID_PEOPLE &&
                   UI_AI_HEAT_VEHICLES == DET_GRID_VEHICLES && UI_AI_HEAT_ALL == ACT_KINDS,
               "the screen's boxes and grid are the core's");

static int heatmap(int ch, long long from, long long to, int kind, unsigned *cells)
{
    uint32_t (*g)[ACT_CELLS] = malloc(sizeof(uint32_t) * ACT_KINDS * ACT_CELLS);
    if (!g || kind < 0 || kind > UI_AI_HEAT_ALL) {
        free(g);
        return -1;
    }
    if (to - from > 400LL * 86400) from = to - 400LL * 86400;     /* as the API: the days are read here */
    int kept = activity_sum(ch + 1, (time_t)from, (time_t)to, g) == 0;
    for (int i = 0; i < ACT_CELLS; ++i) {
        unsigned v = 0;
        for (int k = 0; k < ACT_KINDS; ++k)
            if (kind == UI_AI_HEAT_ALL || kind == k) v += g[k][i];
        cells[i] = v;
    }
    free(g);
    return kept;
}

static int plates(uint64_t cams, const char *match, long long from, long long to, ui_ai_plate_t *out, int max)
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
        schema_clean_text(pl[i].text, o->plate, sizeof o->plate);
        snprintf(o->country, sizeof o->country, "%s", pl[i].country);
        snprintf(o->kind, sizeof o->kind, "%s", pl[i].kind);
        o->conf = pl[i].conf;
        o->recorded = pl[i].recorded;
        snprintf(o->snapshot, sizeof o->snapshot, "%s", pl[i].snapshot);
        o->img = pl[i].img;
        o->img_pics = pl[i].img_pics;
    }
    free(pl);
    return n;
}

_Static_assert(UI_BAK_EV_TYPES == REC_EV_TYPES && UI_AI_BUCKETS == AI_BUCKETS_MAX && UI_AI_CAMS == AI_CAMS && UI_REC_CAMS == REC_CAMS,
               "ui_ai_stats_t follows ai_events.h");

static int stats(uint64_t cams, long long from, long long to, int bucket_s, ui_ai_stats_t *out)
{
    ai_stats_t *st = malloc(sizeof *st);
    if (!st) return -1;
    if (ai_stats_init(st, (time_t)from, (time_t)to, bucket_s) < 0) {
        free(st);
        return -1;
    }
    ai_sources_t src;
    ai_sources_now(&src, NULL);
    ai_query_t q = { (time_t)from, (time_t)to, cams, 0, 1 };
    /* a day at a time: how far it is, and stopped when no longer wanted */
    ai_prog_t pr = { job_prog, NULL };
    int rc = ai_stats_collect_p(&src, &q, st, &pr);
    memset(out, 0, sizeof *out);
    out->n_buckets = st->n_buckets;
    out->bucket_s = st->bucket_s;
    for (int i = 0; i <= st->n_buckets; ++i) out->start[i] = st->start[i];
    memcpy(out->by_bucket, st->by_bucket, sizeof out->by_bucket);
    memcpy(out->by_cam, st->by_cam, sizeof out->by_cam);
    memcpy(out->by_hod, st->by_hod, sizeof out->by_hod);
    memcpy(out->total, st->total, sizeof out->total);
    out->events = st->events;
    free(st);
    return rc;
}

_Static_assert((int)UI_AI_PIC_FULL == (int)AI_PIC_FULL && (int)UI_AI_PIC_TARGET == (int)AI_PIC_TARGET &&
                   (int)UI_AI_PIC_PLATE == (int)AI_PIC_PLATE, "the pictures' bits");

/* What the camera said of detection `id` (ai_img.h), as the viewer shows it. */
static int image(unsigned long long id, ui_ai_image_t *out)
{
    char root[256];
    ai_img_rec_t r;
    memset(out, 0, sizeof *out);
    if (ai_img_root(root, sizeof root) < 0 || ai_img_get(root, id, &r) < 0) return -1;
    out->id = r.id;
    out->time_ms = r.time_ms;
    out->cam = r.cam;
    out->type = ai_img_rec_type(r.kind);
    out->pics = r.pics;
    out->full_w = r.full_w;
    out->full_h = r.full_h;
    out->target_w = r.target_w;
    out->target_h = r.target_h;
    out->box_x = r.box.x;
    out->box_y = r.box.y;
    out->box_w = r.box.w;
    out->box_h = r.box.h;
    out->conf = r.conf;
    snprintf(out->color, sizeof out->color, "%s", ai_plate_color(r.color));
    schema_clean_text(r.plate, out->plate, sizeof out->plate);
    snprintf(out->object, sizeof out->object, "%s", r.object);
    snprintf(out->detect, sizeof out->detect, "%s", r.detect);
    return 0;
}

_Static_assert(UI_AI_TILES == DAY_SUM_TILES, "the screen's tiles are the core's");

static int summary(int ch, long long from, long long to, int gap_s, ui_ai_tile_t *out, int max, int *events)
{
    ai_sources_t src;
    sources(&src);
    ai_query_t q = { (time_t)from, (time_t)to, 1ull << ch, 0, 1, 0, { 0 } };
    for (int t = 1; t < REC_EV_TYPES; ++t)
        if (day_sum_kind(t)) q.types |= 1u << t;
    ai_event_t *ev = malloc(DAY_SUM_EV_MAX * sizeof *ev);
    day_tile_t *tl = max > 0 ? malloc((size_t)max * sizeof *tl) : NULL;
    if (!ev || !tl) {
        free(ev);
        free(tl);
        return -1;
    }
    int n = ai_events_search(&src, &q, ev, DAY_SUM_EV_MAX);
    if (events) *events = n < 0 ? 0 : n;
    int nt = n > 0 ? day_sum_tiles(ev, n < DAY_SUM_EV_MAX ? n : DAY_SUM_EV_MAX, gap_s, tl, max) : n < 0 ? -1 : 0;
    free(ev);
    for (int i = 0; i < nt; ++i) {
        ui_ai_tile_t *o = &out[i];
        memset(o, 0, sizeof *o);
        o->time = tl[i].time;
        o->last = tl[i].last;
        o->cam = tl[i].cam;
        o->type = tl[i].type;
        o->events = tl[i].events;
        o->recorded = tl[i].recorded;
        o->has_box = tl[i].has_box;
        memcpy(o->box, tl[i].box, 4);
        o->img = tl[i].img;
        o->img_pics = tl[i].img_pics;
        snprintf(o->snapshot, sizeof o->snapshot, "%s", tl[i].snapshot);
        o->pic_time = tl[i].pic_time;
        schema_clean_text(tl[i].plate, o->plate, sizeof o->plate);
    }
    free(tl);
    return nt;
}

static int face_ready(char *why, size_t cap)
{
    recdet_status_t *st = malloc(sizeof *st);
    if (!st) return 0;
    recdet_status(st);
    int ok = st->face_embed;
    snprintf(why, cap, "%s", ok ? "" : st->kinds ? st->why_embed : _("This recorder has no neural-network engine"));
    free(st);
    return ok;
}

static int face_search(int cam, long long time_ms, long long from, long long to, int min, ui_ai_face_t *out, int max)
{
    char root[300], img[256];
    face_emb_t q;
    if (face_emb_root(root, sizeof root) < 0) return -1;
    if (face_emb_find(root, cam, time_ms, &q) < 0) return -2;
    face_hit_t *h = max > 0 ? malloc((size_t)max * sizeof *h) : NULL;
    uint64_t *ids = max > 0 ? malloc((size_t)max * sizeof *ids) : NULL;
    int *pics = max > 0 ? malloc((size_t)max * sizeof *pics) : NULL;
    int n = h && ids && pics ? face_emb_search(root, q.v, min, from * 1000, to * 1000, 0, h, max) : -1;
    int shown = n < 0 ? 0 : n < max ? n : max;
    if (shown) face_emb_images(ai_img_root(img, sizeof img) == 0 ? img : NULL, h, shown, ids, pics);
    for (int i = 0; i < shown; ++i)
        out[i] = (ui_ai_face_t){ h[i].time_ms, h[i].cam, h[i].cos, ids[i], pics[i] };
    free(h);
    free(ids);
    free(pics);
    return n;
}

/* An event's Play: PLAYBACK on its camera from `t` (the page gives the
 * event's start less record.pre_s), with the playback permission. */
static void play(int ch, long long t) { ui_play_open(ch, t * 1000); }

/* ---- Lost things: a recording's picture to find the moment in, the search ------------------ */

/* One picture at a time on a thread of its own (a step through the day
 * asks for the next before the last has come: only the newest is made),
 * the one given kept until the next is given. */
static ui_ai_frame_fn  g_frame;
void ui_ai_set_frame(ui_ai_frame_fn fn) { g_frame = fn; }
static pthread_mutex_t g_fr_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_fr_cv = PTHREAD_COND_INITIALIZER;
static struct {
    int       thread;                   /* its worker started */
    int       want_id, want_cam, want_w, want_h;
    long long want_t;
    int       done_id, done_rc;         /* the newest made: 1 / -1 */
    uint32_t *done_px;
    int       done_w, done_h;
    char      done_why[96];
    uint32_t *given;                    /* the one the page shows */
} F;

static void *frame_main(void *arg)
{
    (void)arg;
    vg_thread_name("ui-frame");
    pthread_mutex_lock(&g_fr_mu);
    for (;;) {
        while (F.want_id == F.done_id) pthread_cond_wait(&g_fr_cv, &g_fr_mu);
        int id = F.want_id, cam = F.want_cam, w = F.want_w, h = F.want_h;
        long long t = F.want_t;
        ui_ai_frame_fn fn = g_frame;
        pthread_mutex_unlock(&g_fr_mu);
        unsigned char *j = NULL;
        size_t len = 0;
        unsigned jw = 0, jh = 0;
        char why[96] = "";
        uint32_t *px = NULL;
        int pw = 0, ph = 0, rc = -1;
        if (!fn) snprintf(why, sizeof why, _("this build makes no pictures of recordings"));
        else if (fn(cam, (time_t)t, 10, (unsigned)w, (unsigned)h, &j, &len, &jw, &jh, why, sizeof why) == 0)
            rc = jpeg_dec_xrgb(j, len, w, h, &px, &pw, &ph) == 0 ? 1 : (snprintf(why, sizeof why, _("not decoded")), -1);
        free(j);
        pthread_mutex_lock(&g_fr_mu);
        free(F.done_px);                    /* made and never given: a newer one was asked */
        F.done_id = id;
        F.done_rc = rc;
        F.done_px = px;
        F.done_w = pw;
        F.done_h = ph;
        snprintf(F.done_why, sizeof F.done_why, "%s", why);
    }
    return NULL;
}

static int frame_ask(int cam, long long t, int max_w, int max_h)
{
    pthread_mutex_lock(&g_fr_mu);
    if (!F.thread) {
        pthread_t th;
        if (pthread_create(&th, NULL, frame_main, NULL) == 0) {
            pthread_detach(th);
            F.thread = 1;
        }
    }
    int id = ++F.want_id;
    if (!F.thread) {                        /* none to make it: said, not waited for */
        F.done_id = id;
        F.done_rc = -1;
        snprintf(F.done_why, sizeof F.done_why, _("out of memory"));
    }
    F.want_cam = cam;
    F.want_t = t;
    F.want_w = max_w;
    F.want_h = max_h;
    pthread_cond_signal(&g_fr_cv);
    pthread_mutex_unlock(&g_fr_mu);
    return id;
}

static int frame_get(int id, ui_pic_t *out, char *why, size_t cap)
{
    pthread_mutex_lock(&g_fr_mu);
    int rc = 0;
    if (F.done_id == id && F.done_rc) {
        rc = F.done_rc;
        if (rc > 0) {
            free(F.given);                  /* the one shown until now: replaced */
            F.given = F.done_px;
            F.done_px = NULL;
            *out = (ui_pic_t){ F.done_w, F.done_h, F.given };
        } else if (cap) {
            snprintf(why, cap, "%s", F.done_why);
        }
        F.done_rc = 0;
    } else if (F.done_id != id && F.want_id != id) {
        rc = -1;                            /* asked again since */
        if (cap) snprintf(why, cap, _("asked again"));
    }
    pthread_mutex_unlock(&g_fr_mu);
    return rc;
}

static void frame_drop(void)
{
    pthread_mutex_lock(&g_fr_mu);
    free(F.given);
    F.given = NULL;
    pthread_mutex_unlock(&g_fr_mu);
}

static int spans(int cam, long long from, long long to, long long *out, int max)
{
    rec_store_status_t *st = malloc(sizeof *st);
    int ready = 0;
    if (st) {
        rec_store_status(st);
        ready = st->state == RP_READY || st->state == RP_READONLY || st->state == RP_OFFLINE;
        free(st);
    }
    rec_pool_t *p = ready ? rec_store_pool() : NULL;
    if (!p || from < 0 || to <= from) return -1;
    rec_span_t *sp = NULL;
    int n = rec_q_spans(p, cam, REC_AUTO, (uint64_t)from * 1000000ull, (uint64_t)to * 1000000ull, &sp);
    if (n < 0) return -1;
    int k = 0;
    for (int i = 0; i < n && k < max; ++i, ++k) {
        out[2 * k] = (long long)(sp[i].from_us / 1000000ull);
        out[2 * k + 1] = (long long)((sp[i].to_us + 999999ull) / 1000000ull);
    }
    free(sp);
    return k;
}

static int lost_start(int cam, const ui_ai_area_t *box, long long at, long long from, long long to, char *err, size_t cap)
{
    lost_req_t r;
    memset(&r, 0, sizeof r);
    /* rounded to what the API and the pictures ("rec:" keys) say, so the
     * box searched is the box shown */
    lost_box_t b = { box->x, box->y, box->w, box->h };
    uint8_t by[4];
    char hx[12];
    lost_box_bytes(&b, by);
    if (!by[2]) by[2] = 1;
    if (!by[3]) by[3] = 1;
    if (by[0] + by[2] > 255) by[2] = (uint8_t)(255 - by[0]);
    if (by[1] + by[3] > 255) by[3] = (uint8_t)(255 - by[1]);
    snprintf(hx, sizeof hx, "%02x%02x%02x%02x", by[0], by[1], by[2], by[3]);
    if (lost_box_parse(hx, &r.box) < 0) {
        snprintf(err, cap, _("draw a box round the thing"));
        return -1;
    }
    r.cam1 = cam;
    r.stream = -1;
    r.at_us = (uint64_t)at * 1000000ull;
    r.from_us = from > 0 ? (uint64_t)from * 1000000ull : 0;
    r.to_us = to > 0 ? (uint64_t)to * 1000000ull : 0;
    /* a minute a step for a day; longer stretches, fewer: a day's worth */
    uint64_t span_s = r.to_us > r.from_us ? (r.to_us - r.from_us) / 1000000ull : 0;
    r.step_us = (span_s > 86400 ? (span_s + 1439) / 1440 : 60) * 1000000ull;
    if (lost_job_start(&r, err, cap) < 0) return -1;
    vg_log("lost: from AI > Lost things: CAM%d box %s", cam, hx);
    return 0;
}

static void lost_status(ui_lost_t *out)
{
    lost_status_t *st = malloc(sizeof *st);
    memset(out, 0, sizeof *out);
    if (!st) return;
    lost_job_status(st);
    out->state = st->state == LOST_RUNNING ? UI_LOST_RUNNING : st->state == LOST_DONE ? UI_LOST_DONE
                 : st->state == LOST_FAILED ? UI_LOST_FAILED : st->state == LOST_CANCELLED ? UI_LOST_CANCELLED
                                                             : UI_LOST_IDLE;
    out->ch = st->req.cam1 - 1;
    uint8_t by[4];
    lost_box_bytes(&st->req.box, by);
    snprintf(out->box, sizeof out->box, "%02x%02x%02x%02x", by[0], by[1], by[2], by[3]);
    snprintf(out->phase, sizeof out->phase, "%s", st->phase ? st->phase : "");
    out->done = st->done;
    out->total = st->total;
    out->from_ms = (long long)(st->req.from_us / 1000);
    out->to_ms = (long long)(st->req.to_us / 1000);
    snprintf(out->err, sizeof out->err, "%s", st->err);
    for (int i = 0; i < st->n_cand && out->n < UI_LOST_MAX; ++i) {
        const lost_cand_t *c = &st->cand[i];
        int k = out->n++;
        out->c[k].kind = c->kind == LOST_GONE ? UI_LOST_GONE : c->kind == LOST_BACK ? UI_LOST_BACK : UI_LOST_DAYNIGHT;
        out->c[k].before_ms = (long long)(c->before_us / 1000);
        out->c[k].after_ms = (long long)(c->after_us / 1000);
        out->c[k].gap = c->gap;
        out->c[k].night = c->mono;
    }
    free(st);
}

static const ui_ai_t k_ai = {
    .det_read = det_read_ui, .det_write = det_write_ui, .det_get = det_get_ui,
    .picture = picture, .pictures_drop = pictures_drop,
    .feed_picture = feed_picture, .feed_keep = feed_keep, .detections = detections,
    .search = search, .search_area = search_area, .heatmap = heatmap, .stats = stats, .plates = plates, .summary = summary, .face_ready = face_ready, .face_search = face_search, .image = image,
    .play = play,
    .job_start = job_start, .job_poll = job_poll, .job_cancel = job_cancel,
    .frame_ask = frame_ask, .frame_get = frame_get, .frame_drop = frame_drop, .spans = spans,
    .lost_start = lost_start, .lost_status = lost_status, .lost_cancel = lost_job_cancel,
};

const ui_ai_t *ui_ai_model(void) { return &k_ai; }
