/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rec_thumb.c — a recording's picture around a detection (rec_thumb.h). */
#define _DEFAULT_SOURCE
#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "activity.h"
#include "day_sum.h"
#include "hal.h"
#include "jpeg_enc.h"
#include "log.h"
#include "rec_read.h"
#include "rec_store.h"
#include "rec_thumb.h"
#include "snapshot.h"

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static char            g_dir[300];          /* the directory sized below */
static long long       g_bytes = -1;        /* what it holds (-1: not counted yet) */

/* The cache's directory: beside the activity grids, on the recording disk. */
static int thumbs_dir(char *out, size_t cap)
{
    char act[256];
    if (activity_root(act, sizeof act) < 0) return -1;
    char *slash = strrchr(act, '/');
    if (!slash) return -1;
    *slash = 0;
    snprintf(out, cap, "%s/" REC_THUMB_DIR, act);
    if (mkdir(out, 0755) < 0) {
        struct stat st;
        if (stat(out, &st) < 0 || !S_ISDIR(st.st_mode)) return -1;
    }
    return 0;
}

typedef struct {
    char   name[64];
    time_t mtime;
    off_t  size;
} ent_t;

static int by_mtime(const void *a, const void *b)
{
    const ent_t *x = a, *y = b;
    return x->mtime < y->mtime ? -1 : x->mtime > y->mtime;
}

/* Count what the directory holds; past the limit, the oldest quarter goes. */
static void trim(const char *dir, size_t added)
{
    pthread_mutex_lock(&g_mu);
    if (strcmp(dir, g_dir)) {
        snprintf(g_dir, sizeof g_dir, "%s", dir);
        g_bytes = -1;
    }
    if (g_bytes >= 0) g_bytes += (long long)added;
    int scan = g_bytes < 0 || g_bytes > (long long)REC_THUMB_KEEP_BYTES;
    pthread_mutex_unlock(&g_mu);
    if (!scan) return;
    DIR *d = opendir(dir);
    if (!d) return;
    ent_t *e = NULL;
    size_t n = 0, cap = 0;
    long long total = 0;
    struct dirent *de;
    char path[400];
    while ((de = readdir(d))) {
        if (de->d_name[0] == '.' || strlen(de->d_name) >= sizeof e[0].name) continue;
        struct stat st;
        snprintf(path, sizeof path, "%s/%s", dir, de->d_name);
        if (stat(path, &st) < 0 || !S_ISREG(st.st_mode)) continue;
        if (n == cap) {
            size_t nc = cap ? cap * 2 : 256;
            ent_t *p = realloc(e, nc * sizeof *p);
            if (!p) break;
            e = p;
            cap = nc;
        }
        snprintf(e[n].name, sizeof e[n].name, "%s", de->d_name);
        e[n].mtime = st.st_mtime;
        e[n].size = st.st_size;
        total += st.st_size;
        ++n;
    }
    closedir(d);
    if (total > (long long)REC_THUMB_KEEP_BYTES && n) {
        qsort(e, n, sizeof *e, by_mtime);
        long long goal = (long long)REC_THUMB_KEEP_BYTES * 3 / 4;
        for (size_t i = 0; i < n && total > goal; ++i) {
            snprintf(path, sizeof path, "%s/%s", dir, e[i].name);
            if (unlink(path) == 0) total -= e[i].size;
        }
    }
    free(e);
    pthread_mutex_lock(&g_mu);
    if (!strcmp(dir, g_dir)) g_bytes = total;
    pthread_mutex_unlock(&g_mu);
}

static int read_all(const char *path, unsigned char **out, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    struct stat st;
    int rc = -1;
    if (fstat(fileno(f), &st) == 0 && st.st_size > 0 && st.st_size < (1 << 20) && (*out = malloc((size_t)st.st_size))) {
        if (fread(*out, 1, (size_t)st.st_size, f) == (size_t)st.st_size) {
            *len = (size_t)st.st_size;
            rc = 0;
        } else {
            free(*out);
            *out = NULL;
        }
    }
    fclose(f);
    return rc;
}

/* Made at most two at a time: each holds a decoded picture (the
 * sub-stream's, 0.3 to 3 MB) while it waits for the one decoder. */
static pthread_mutex_t g_make_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_make_cv = PTHREAD_COND_INITIALIZER;
static int             g_making;
#define MAKING_MAX 2

static void making_begin(void)
{
    pthread_mutex_lock(&g_make_mu);
    while (g_making >= MAKING_MAX) pthread_cond_wait(&g_make_cv, &g_make_mu);
    ++g_making;
    pthread_mutex_unlock(&g_make_mu);
}

static void making_end(void)
{
    pthread_mutex_lock(&g_make_mu);
    --g_making;
    pthread_cond_signal(&g_make_cv);
    pthread_mutex_unlock(&g_make_mu);
}

/* Written aside, under a name of its own, and renamed: a reader never sees
 * half of one, nor two makers each other's. */
static void keep(const char *dir, const char *path, const unsigned char *jpeg, size_t len)
{
    static unsigned seq;
    char tmp[440];
    snprintf(tmp, sizeof tmp, "%s.%ld.%u.tmp", path, (long)getpid(), __atomic_add_fetch(&seq, 1, __ATOMIC_RELAXED));
    FILE *f = fopen(tmp, "wb");
    int ok = f && fwrite(jpeg, 1, len, f) == len;
    if (f && fclose(f) != 0) ok = 0;
    if (ok && rename(tmp, path) == 0) trim(dir, len);
    else unlink(tmp);
}

/* ---- a kept picture made small -------------------------------------------------------------- */

static int (*g_dec)(const uint8_t *, size_t, int, int, uint32_t **, int *, int *);

void rec_thumb_set_dec(int (*fn)(const uint8_t *jpg, size_t len, int max_w, int max_h, uint32_t **px, int *w, int *h))
{
    g_dec = fn;
}

/* XRGB as a JPEG (JFIF's full range, 4:2:0). */
static int encode(const uint32_t *px, int iw, int ih, uint8_t **out, size_t *out_len)
{
    unsigned w = (unsigned)iw & ~1u, h = (unsigned)ih & ~1u;
    if (!w || !h) return -1;
    unsigned char *y = malloc((size_t)w * h * 3 / 2);
    if (!y) return -1;
    unsigned char *u = y + (size_t)w * h, *v = u + (size_t)w * h / 4;
    for (unsigned r = 0; r < h; r += 2)
        for (unsigned c = 0; c < w; c += 2) {
            int R = 0, G = 0, B = 0;
            for (unsigned k = 0; k < 4; ++k) {
                uint32_t p = px[(size_t)(r + (k >> 1)) * (unsigned)iw + c + (k & 1)];
                int a = p >> 16 & 255, g = p >> 8 & 255, b = p & 255;
                y[(size_t)(r + (k >> 1)) * w + c + (k & 1)] = (unsigned char)((77 * a + 150 * g + 29 * b + 128) >> 8);
                R += a, G += g, B += b;
            }
            /* the four's sum: 2 bits more */
            int cb = (-43 * R - 85 * G + 128 * B) / 1024 + 128, cr = (128 * R - 107 * G - 21 * B) / 1024 + 128;
            u[(size_t)(r / 2) * (w / 2) + c / 2] = (unsigned char)(cb < 0 ? 0 : cb > 255 ? 255 : cb);
            v[(size_t)(r / 2) * (w / 2) + c / 2] = (unsigned char)(cr < 0 ? 0 : cr > 255 ? 255 : cr);
        }
    jpeg_planes_t p = { y, u, v, w, h, w, w / 2 };
    jpeg_buf_t b = { 0 };
    long n = jpeg_encode(&p, 0, 0, w, h, REC_THUMB_Q, &b);
    free(y);
    if (n <= 0) {
        free(b.p);
        return -1;
    }
    *out = b.p;
    *out_len = b.len;
    return 0;
}

int rec_thumb_small(const char *name, const uint8_t *jpg, size_t len, uint8_t **out, size_t *out_len)
{
    *out = NULL;
    *out_len = 0;
    char dir[300], path[400];
    int cached = thumbs_dir(dir, sizeof dir) == 0 && strlen(name) < 60;
    if (cached) {
        snprintf(path, sizeof path, "%s/%s.jpg", dir, name);
        if (read_all(path, out, out_len) == 0) return 0;
    }
    if (!jpg || len <= REC_SMALL_BYTES || !g_dec) return -1;
    making_begin();
    int rc = cached && read_all(path, out, out_len) == 0 ? 0 : -1;     /* made while this one waited */
    if (rc < 0) {
        uint32_t *px = NULL;
        int w, h;
        if (g_dec(jpg, len, REC_SMALL_W, REC_SMALL_H, &px, &w, &h) == 0) rc = encode(px, w, h, out, out_len);
        free(px);
        if (rc == 0 && *out_len >= len) {       /* a small picture kept at a high quality is one already */
            free(*out);
            *out = NULL;
            rc = -1;
        }
        if (rc == 0 && cached) keep(dir, path, *out, *out_len);
    }
    making_end();
    return rc;
}

int rec_thumb_get(int cam1, time_t t, const uint8_t *box, unsigned char **jpeg, size_t *len, char *err, size_t cap)
{
    *jpeg = NULL;
    *len = 0;
    char dir[300], path[400], tag[12];
    if (box) snprintf(tag, sizeof tag, "%02x%02x%02x%02x", box[0], box[1], box[2], box[3]);
    else snprintf(tag, sizeof tag, "all");
    int cached = thumbs_dir(dir, sizeof dir) == 0;
    if (cached) {
        snprintf(path, sizeof path, "%s/%d-%lld-%s.jpg", dir, cam1, (long long)t, tag);
        if (read_all(path, jpeg, len) == 0) return 0;
    }
    rec_store_status_t *st = malloc(sizeof *st);
    int ready = 0;
    if (st) {
        rec_store_status(st);
        ready = st->state == RP_READY || st->state == RP_READONLY;
        free(st);
    }
    rec_pool_t *pool = ready ? rec_store_pool() : NULL;
    if (!pool) {
        snprintf(err, cap, "no recording disk");
        return -1;
    }
    making_begin();
    /* the same tile asked twice (the screen and the web, a retry): made
     * by the first while this one waited */
    if (cached && read_all(path, jpeg, len) == 0) {
        making_end();
        return 0;
    }
    uint8_t *au = NULL;
    size_t alen = 0;
    vg_codec_t codec = VG_CODEC_H264;
    vg_stream_info_t si;
    memset(&si, 0, sizeof si);
    uint64_t at = (uint64_t)t * 1000000ull, key_us = 0;
    int rc = -1, shrunk = 0;
    /* the sub-stream first: cheaper to decode, and big enough for a tile */
    for (int s = 1; s >= 0 && rc < 0; --s)
        rc = rec_q_keyframe(pool, cam1, s, at, REC_THUMB_WITHIN_S * 1000000ull, &au, &alen, &codec, &si, &key_us);
    if (rc < 0) {
        snprintf(err, cap, "nothing recorded then");
    } else {
        det_box_t c = { 0, 0, 1, 1 };
        float aspect = si.width && si.height ? (float)REC_THUMB_W / REC_THUMB_H * si.height / si.width : 1;
        if (box) day_sum_crop(box, aspect, 0.2f, &c);
        vg_au_t k = { codec, au, alen, key_us, 1, 0 };
        unsigned w = REC_THUMB_W, h = REC_THUMB_H;
        rc = snapshot_key_crop(codec, &si, &k, c.x, c.y, c.w, c.h, &w, &h, REC_THUMB_Q, jpeg, len, &shrunk, err,
                               cap);
        /* no use asking again where nothing is ever decoded on the side */
        if (rc < 0 && hal_caps()->dec_still) rc = REC_THUMB_LATER;
    }
    free(au);
    making_end();
    /* one made small for want of memory is not kept: better the next time */
    if (rc == 0 && cached && !shrunk) keep(dir, path, *jpeg, *len);
    return rc;
}

int rec_thumb_frame(int cam1, time_t t, int within_s, unsigned max_w, unsigned max_h, unsigned char **jpeg,
                    size_t *len, unsigned *w, unsigned *h, char *err, size_t cap)
{
    *jpeg = NULL;
    *len = 0;
    *w = *h = 0;
    rec_store_status_t *st = malloc(sizeof *st);
    int ready = 0;
    if (st) {
        rec_store_status(st);
        ready = st->state == RP_READY || st->state == RP_READONLY;
        free(st);
    }
    rec_pool_t *pool = ready ? rec_store_pool() : NULL;
    if (!pool) {
        snprintf(err, cap, "no recording disk");
        return -1;
    }
    uint8_t *au = NULL;
    size_t alen = 0;
    vg_codec_t codec = VG_CODEC_H264;
    vg_stream_info_t si;
    memset(&si, 0, sizeof si);
    uint64_t key_us = 0;
    int rc = -1;
    for (int s = 1; s >= 0 && rc < 0; --s)
        rc = rec_q_keyframe(pool, cam1, s, (uint64_t)t * 1000000ull, (uint64_t)within_s * 1000000ull, &au, &alen, &codec,
                            &si, &key_us);
    if (rc < 0) {
        snprintf(err, cap, "nothing recorded then");
        return -1;
    }
    /* the picture's shape kept, never scaled up */
    float sc = 1;
    if (si.width && si.height) {
        if ((float)max_w / si.width < sc) sc = (float)max_w / si.width;
        if ((float)max_h / si.height < sc) sc = (float)max_h / si.height;
    }
    unsigned ow = si.width ? (unsigned)(si.width * sc) & ~1u : max_w, oh = si.height ? (unsigned)(si.height * sc) & ~1u : max_h;
    making_begin();
    vg_au_t k = { codec, au, alen, key_us, 1, 0 };
    rc = snapshot_key_crop(codec, &si, &k, 0, 0, 1, 1, &ow, &oh, REC_THUMB_Q, jpeg, len, NULL, err, cap);
    making_end();
    free(au);
    if (rc == 0) {
        *w = ow;
        *h = oh;
    }
    return rc;
}
