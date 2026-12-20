/* SPDX-License-Identifier: GPL-3.0-or-later */
/* face_emb.c — faces' embeddings, kept and searched (face_emb.h). */
#define _DEFAULT_SOURCE
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "activity.h"
#include "ai_img.h"
#include "face_emb.h"
#include "rec_fmt.h"

/* ArcFace's five points in a 112 x 112 face (insightface's, as OpenCV's
 * FaceRecognizerSF aligns): right eye, left eye, nose, mouth corners. */
static const float k_tmpl[10] = { 38.2946f, 51.6963f, 73.5318f, 51.5014f, 56.0252f,
                                  71.7366f, 41.5493f, 92.3655f, 70.7299f, 92.2041f };

int face_emb_quant(const float *f, int n, int8_t out[FACE_EMB_DIM])
{
    double ss = 0;
    for (int i = 0; i < n && i < FACE_EMB_DIM; ++i) ss += (double)f[i] * f[i];
    if (!(ss > 0) || !isfinite(ss)) return -1;
    double k = 127.0 / sqrt(ss);
    for (int i = 0; i < FACE_EMB_DIM; ++i) {
        long v = i < n ? lrint(f[i] * k) : 0;
        out[i] = (int8_t)(v > 127 ? 127 : v < -127 ? -127 : v);
    }
    return 0;
}

int face_emb_cos(const int8_t a[FACE_EMB_DIM], const int8_t b[FACE_EMB_DIM])
{
    /* int8 products summed in 32 bits: one vector instruction's worth a
     * few at a time where the compiler has them (NEON's SDOT, SSE's
     * PMADDWD); the norms too, the rounding left each a little off 127 */
    int32_t d = 0, na = 0, nb = 0;
    for (int i = 0; i < FACE_EMB_DIM; ++i) {
        d += a[i] * b[i];
        na += a[i] * a[i];
        nb += b[i] * b[i];
    }
    if (!na || !nb) return 0;
    return (int)lrint(1000.0 * d / sqrt((double)na * nb));
}

static void put64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; ++i) p[i] = (uint8_t)(v >> (8 * i));
}

static uint64_t get64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 7; i >= 0; --i) v = v << 8 | p[i];
    return v;
}

void face_emb_encode(const face_emb_t *e, uint8_t out[FACE_EMB_REC])
{
    memset(out, 0, FACE_EMB_REC);
    put64(out, (uint64_t)e->time_ms);
    out[8] = (uint8_t)e->cam;
    out[9] = 1;
    memcpy(out + 16, e->v, FACE_EMB_DIM);
    uint32_t c = rec_crc32c(0, out, FACE_EMB_REC - 4);
    for (int i = 0; i < 4; ++i) out[FACE_EMB_REC - 4 + i] = (uint8_t)(c >> (8 * i));
}

int face_emb_decode(face_emb_t *e, const uint8_t in[FACE_EMB_REC])
{
    uint32_t c = 0;
    for (int i = 3; i >= 0; --i) c = c << 8 | in[FACE_EMB_REC - 4 + i];
    if (in[9] != 1 || c != rec_crc32c(0, in, FACE_EMB_REC - 4)) return -1;
    e->time_ms = (int64_t)get64(in);
    e->cam = in[8];
    memcpy(e->v, in + 16, FACE_EMB_DIM);
    return 0;
}

int face_align_fit(const float kp[10], float m[6])
{
    float sx = 0, sy = 0, dx = 0, dy = 0;
    for (int i = 0; i < 5; ++i) {
        sx += kp[2 * i];
        sy += kp[2 * i + 1];
        dx += k_tmpl[2 * i];
        dy += k_tmpl[2 * i + 1];
    }
    sx /= 5, sy /= 5, dx /= 5, dy /= 5;
    double num_a = 0, num_b = 0, den = 0;
    for (int i = 0; i < 5; ++i) {
        double x = kp[2 * i] - sx, y = kp[2 * i + 1] - sy, u = k_tmpl[2 * i] - dx, v = k_tmpl[2 * i + 1] - dy;
        num_a += x * u + y * v;
        num_b += x * v - y * u;
        den += x * x + y * y;
    }
    if (!(den > 1e-9)) return -1;
    float a = (float)(num_a / den), b = (float)(num_b / den);
    m[0] = a;
    m[1] = -b;
    m[2] = dx - (a * sx - b * sy);
    m[3] = b;
    m[4] = a;
    m[5] = dy - (b * sx + a * sy);
    return 0;
}

/* ---- the files ------------------------------------------------------------------------------ */

static int day_of(int64_t ms)
{
    time_t t = (time_t)(ms / 1000);
    struct tm tm;
    localtime_r(&t, &tm);
    return (tm.tm_year + 1900) * 10000 + (tm.tm_mon + 1) * 100 + tm.tm_mday;
}

static int name_day(const char *n)
{
    int d;
    char end[8];
    return strlen(n) == 12 && sscanf(n, "%8d.%3s", &d, end) == 2 && !strcmp(end, "emb") ? d : 0;
}

typedef struct {
    int      day;
    off_t    size;
} fday_t;

static int by_day_desc(const void *a, const void *b)
{
    const fday_t *x = a, *y = b;
    return y->day - x->day;
}

/* The day files under root, newest first: how many (*out malloc'd), or -1. */
static int days(const char *root, fday_t **out)
{
    *out = NULL;
    DIR *d = opendir(root);
    if (!d) return -1;
    int n = 0, cap = 0;
    struct dirent *de;
    char path[512];
    while ((de = readdir(d))) {
        int day = name_day(de->d_name);
        if (!day) continue;
        struct stat st;
        snprintf(path, sizeof path, "%s/%s", root, de->d_name);
        if (stat(path, &st) < 0) continue;
        if (n == cap) {
            int nc = cap ? cap * 2 : 64;
            fday_t *p = realloc(*out, (size_t)nc * sizeof *p);
            if (!p) break;
            *out = p;
            cap = nc;
        }
        (*out)[n++] = (fday_t){ day, st.st_size };
    }
    closedir(d);
    if (n) qsort(*out, (size_t)n, sizeof **out, by_day_desc);
    return n;
}

typedef int (*rec_fn)(void *user, const face_emb_t *e);

/* Day `day`'s faces, each to fn (1 from it: stop). */
static void read_day(const char *root, int day, rec_fn fn, void *user)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%08d.emb", root, day);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    enum { BATCH = 256 };
    uint8_t *buf = malloc((size_t)BATCH * FACE_EMB_REC);
    size_t got;
    int stop = 0;
    while (buf && !stop && (got = fread(buf, FACE_EMB_REC, BATCH, f)) > 0) {
        for (size_t i = 0; i < got && !stop; ++i) {
            face_emb_t e;
            if (face_emb_decode(&e, buf + i * FACE_EMB_REC) == 0) stop = fn(user, &e);
        }
    }
    free(buf);
    fclose(f);
}

typedef struct {
    const int8_t *q;
    int           min_cos;
    int64_t       from, to;
    uint64_t      cams;
    face_hit_t   *hits;
    int           n, cap;
    int           full;                 /* FACE_EMB_HITS found: the day being read finishes, no older one */
} srch_t;

static int on_search(void *user, const face_emb_t *e)
{
    srch_t *s = user;
    if (e->time_ms < s->from || e->time_ms >= s->to || e->cam < 1 || e->cam > 64) return 0;
    if (s->cams && !(s->cams >> (e->cam - 1) & 1)) return 0;
    int c = face_emb_cos(s->q, e->v);
    if (c < s->min_cos) return 0;
    face_hit_t hit = { e->time_ms, e->cam, c };
    if (s->n == FACE_EMB_HITS) {
        /* full: a day's file is oldest first, so a newer one of this day
         * takes the oldest's place (the newest are what is shown) */
        s->full = 1;
        int o = 0;
        for (int i = 1; i < s->n; ++i)
            if (s->hits[i].time_ms < s->hits[o].time_ms) o = i;
        if (hit.time_ms > s->hits[o].time_ms) s->hits[o] = hit;
        return 0;
    }
    if (s->n == s->cap) {
        int nc = s->cap ? s->cap * 2 : 128;
        if (nc > FACE_EMB_HITS) nc = FACE_EMB_HITS;
        face_hit_t *p = realloc(s->hits, (size_t)nc * sizeof *p);
        if (!p) return 1;
        s->hits = p;
        s->cap = nc;
    }
    s->hits[s->n++] = hit;
    return 0;
}

static int by_time_desc(const void *a, const void *b)
{
    const face_hit_t *x = a, *y = b;
    return x->time_ms < y->time_ms ? 1 : x->time_ms > y->time_ms ? -1 : 0;
}

int face_emb_search(const char *root, const int8_t q[FACE_EMB_DIM], int min_cos, int64_t from_ms, int64_t to_ms,
                    uint64_t cams, face_hit_t *out, int max)
{
    fday_t *d;
    int nd = days(root, &d);
    if (nd < 0) return -1;
    srch_t s = { q, min_cos, from_ms, to_ms, cams, NULL, 0, 0, 0 };
    /* a day a time zone away either side: the files are by local day */
    int lo = day_of(from_ms - 86400000), hi = day_of(to_ms + 86400000);
    for (int i = 0; i < nd && !s.full; ++i)
        if (d[i].day >= lo && d[i].day <= hi) read_day(root, d[i].day, on_search, &s);
    free(d);
    if (s.n) qsort(s.hits, (size_t)s.n, sizeof *s.hits, by_time_desc);
    for (int i = 0; out && i < s.n && i < max; ++i) out[i] = s.hits[i];
    free(s.hits);
    return s.n;
}

typedef struct {
    int        cam;
    int64_t    t;
    face_emb_t best;
    int64_t    dt;
} find_t;

static int on_find(void *user, const face_emb_t *e)
{
    find_t *f = user;
    int64_t dt = e->time_ms > f->t ? e->time_ms - f->t : f->t - e->time_ms;
    if (e->cam == f->cam && dt <= 3000 && dt < f->dt) {
        f->best = *e;
        f->dt = dt;
    }
    return 0;
}

int face_emb_find(const char *root, int cam, int64_t time_ms, face_emb_t *e)
{
    find_t f = { cam, time_ms, { 0 }, INT64_MAX };
    /* the window can reach over midnight into the next or the last day's file */
    int d0 = day_of(time_ms - 3000), d1 = day_of(time_ms + 3000);
    read_day(root, d0, on_find, &f);
    if (d1 != d0) read_day(root, d1, on_find, &f);
    if (f.dt == INT64_MAX) return -1;
    *e = f.best;
    return 0;
}

void face_emb_images(const char *img_root, const face_hit_t *h, int n, uint64_t *img, int *pics)
{
    int day = 0, nr = 0;
    ai_img_rec_t *recs = NULL;
    for (int i = 0; i < n; ++i) {
        img[i] = 0;
        pics[i] = 0;
        if (!img_root) continue;
        int dd = ai_img_day_of(h[i].time_ms);
        if (dd != day) {
            free(recs);
            recs = NULL;
            nr = ai_img_day_read(img_root, dd, &recs);
            day = dd;
        }
        int k = nr > 0 ? ai_img_match(recs, nr, h[i].cam, AI_KIND_FACE, h[i].time_ms, 3000, NULL) : -1;
        if (k >= 0) {
            img[i] = recs[k].id;
            pics[i] = recs[k].pics;
        }
    }
    free(recs);
}

static void keep_limits(const char *root)
{
    fday_t *d;
    int n = days(root, &d);
    if (n <= 0) {
        free(d);
        return;
    }
    long long total = 0;
    char path[512];
    for (int i = 0; i < n; ++i) {
        total += d[i].size;
        /* newest first: past the limits, everything older goes */
        if (i >= FACE_EMB_KEEP_DAYS || total > (long long)FACE_EMB_KEEP_BYTES) {
            if (i == 0) continue;           /* today's is never removed */
            snprintf(path, sizeof path, "%s/%08d.emb", root, d[i].day);
            unlink(path);
        }
    }
    free(d);
}

int face_emb_append(const char *root, const face_emb_t *e)
{
    if (mkdir(root, 0755) < 0 && errno != EEXIST) return -1;
    char path[512];
    snprintf(path, sizeof path, "%s/%08d.emb", root, day_of(e->time_ms));
    FILE *f = fopen(path, "ab");
    if (!f) return -1;
    /* a torn record before this one (a power cut) is cut off first, so
     * the file stays whole records */
    fseek(f, 0, SEEK_END);
    long end = ftell(f);
    if (end > 0 && end % FACE_EMB_REC && ftruncate(fileno(f), end - end % FACE_EMB_REC) < 0) {
        fclose(f);
        return -1;
    }
    uint8_t rec[FACE_EMB_REC];
    face_emb_encode(e, rec);
    int ok = fwrite(rec, 1, sizeof rec, f) == sizeof rec;
    if (fclose(f) != 0) ok = 0;
    static unsigned appends;
    if (ok && __atomic_fetch_add(&appends, 1, __ATOMIC_RELAXED) % 64 == 0) keep_limits(root);
    return ok ? 0 : -1;
}

/* ---- the running vigild ------------------------------------------------------------------ */

int face_emb_root(char *out, size_t cap)
{
    char act[256];
    if (activity_root(act, sizeof act) < 0) return -1;
    char *slash = strrchr(act, '/');
    if (!slash) return -1;
    *slash = 0;
    snprintf(out, cap, "%s/" FACE_EMB_DIR, act);
    return 0;
}

void face_emb_add(int cam, int64_t time_ms, const int8_t v[FACE_EMB_DIM])
{
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    char root[300];
    if (face_emb_root(root, sizeof root) < 0) return;
    face_emb_t e = { time_ms, cam, { 0 } };
    memcpy(e.v, v, FACE_EMB_DIM);
    pthread_mutex_lock(&mu);
    face_emb_append(root, &e);
    pthread_mutex_unlock(&mu);
}
