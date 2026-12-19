/* SPDX-License-Identifier: GPL-3.0-or-later */
/* activity.c — the activity grids (activity.h). */
#define _DEFAULT_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "activity.h"
#include "config.h"
#include "log.h"
#include "rec_fmt.h"
#include "rec_ids.h"
#include "rec_place.h"
#include "rec_store.h"
#include "vg_thread.h"

/* ---- cells -------------------------------------------------------------------------------- */

static void set_bit(uint8_t *bits, int c) { bits[c >> 3] |= (uint8_t)(1u << (c & 7)); }

void act_box_bits(uint8_t bits[ACT_BYTES], const det_box_t *b)
{
    if (!(b->w > 0) || !(b->h > 0)) return;
    /* cells whose centre is inside the box */
    int x0 = (int)ceilf(b->x * ACT_W - 0.5f), x1 = (int)floorf((b->x + b->w) * ACT_W - 0.5f);
    int y0 = (int)ceilf(b->y * ACT_H - 0.5f), y1 = (int)floorf((b->y + b->h) * ACT_H - 0.5f);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > ACT_W - 1) x1 = ACT_W - 1;
    if (y1 > ACT_H - 1) y1 = ACT_H - 1;
    for (int y = y0; y <= y1; ++y)
        for (int x = x0; x <= x1; ++x) set_bit(bits, y * ACT_W + x);
    /* and the one holding its centre: a small box covers no centre */
    int cx = (int)((b->x + b->w / 2) * ACT_W), cy = (int)((b->y + b->h / 2) * ACT_H);
    if (cx > ACT_W - 1) cx = ACT_W - 1;
    if (cy > ACT_H - 1) cy = ACT_H - 1;
    if (cx < 0) cx = 0;
    if (cy < 0) cy = 0;
    set_bit(bits, cy * ACT_W + cx);
}

void act_map_bits(uint8_t bits[ACT_BYTES], const uint32_t *map, int rows, int cols)
{
    if (rows < 1 || cols < 1 || cols > 32) return;
    for (int y = 0; y < ACT_H; ++y) {
        int r = (int)((y + 0.5f) * rows / ACT_H);
        if (!map[r]) continue;
        for (int x = 0; x < ACT_W; ++x) {
            int c = (int)((x + 0.5f) * cols / ACT_W);
            if (map[r] >> c & 1) set_bit(bits, y * ACT_W + x);
        }
    }
}

void act_bits_add(uint16_t n[ACT_CELLS], const uint8_t bits[ACT_BYTES])
{
    for (int i = 0; i < ACT_BYTES; ++i) {
        if (!bits[i]) continue;
        for (int k = 0; k < 8; ++k)
            if (bits[i] >> k & 1 && n[i * 8 + k] < 0xFFFF) ++n[i * 8 + k];
    }
}

int act_track_count(act_track_t tr[ACT_TRACKS], const det_box_t *b, uint32_t t)
{
    int best = -1, slot = -1;
    float best_iou = ACT_SAME_IOU;
    for (int i = 0; i < ACT_TRACKS; ++i) {
        /* signed: boxes of a camera may come a second out of order */
        if (tr[i].seen && (int64_t)t - tr[i].seen > ACT_GONE_S) tr[i].seen = 0;
        if (!tr[i].seen) {
            if (slot < 0 || tr[slot].seen) slot = i;
            continue;
        }
        if (slot < 0 || (tr[slot].seen && tr[i].seen < tr[slot].seen)) slot = i;
        float o = det_box_iou(&tr[i].at, b);
        if (o >= best_iou) {
            best_iou = o;
            best = i;
        }
    }
    if (best < 0) {
        /* somewhere new: it came here now (a free slot, else the least recently seen) */
        tr[slot] = (act_track_t){ .at = *b, .since = t, .seen = t };
        return 1;
    }
    if (t > tr[best].seen) tr[best].seen = t;
    return (int64_t)t - tr[best].since < ACT_STILL_S;
}

/* ---- records ------------------------------------------------------------------------------ */

size_t act_rec_encode(int cam, int kind, uint32_t hour, const uint16_t n[ACT_CELLS], uint8_t *o)
{
    unsigned mx = 0, nz = 0;
    for (int i = 0; i < ACT_CELLS; ++i) {
        if (n[i] > mx) mx = n[i];
        nz += n[i] != 0;
    }
    if (!nz) return 0;
    int shift = 0;
    /* the least that fits the largest rounded up as every cell is (511 >> 1 rounds to 256) */
    while (((mx + (1u << shift) - 1) >> shift) > 255) ++shift;
    int sparse = ACT_BYTES + nz < ACT_CELLS;
    uint8_t *p = o + 12;
    if (sparse) {
        memset(p, 0, ACT_BYTES);
        uint8_t *v = p + ACT_BYTES;
        for (int i = 0; i < ACT_CELLS; ++i)
            if (n[i]) {
                p[i >> 3] |= (uint8_t)(1u << (i & 7));
                *v++ = (uint8_t)((n[i] + (1u << shift) - 1) >> shift);
            }
        p = v;
    } else {
        for (int i = 0; i < ACT_CELLS; ++i) *p++ = (uint8_t)((n[i] + (1u << shift) - 1) >> shift);
    }
    size_t len = (size_t)(p - o) + 4;
    rec_put16(o, (uint16_t)len);
    o[2] = (uint8_t)cam;
    o[3] = (uint8_t)kind;
    rec_put32(o + 4, hour);
    o[8] = (uint8_t)shift;
    o[9] = (uint8_t)sparse;
    rec_put16(o + 10, (uint16_t)nz);
    rec_put32(o + len - 4, rec_crc32c(0, o, len - 4));
    return len;
}

long act_rec_decode(const uint8_t *in, size_t len, act_rec_t *r, uint32_t add[ACT_CELLS])
{
    if (len < 2) return 0;
    size_t l = rec_get16(in);
    if (l < 16 || l > ACT_REC_MAX) return -1;
    if (len < l) return 0;
    if (rec_get32(in + l - 4) != rec_crc32c(0, in, l - 4)) return -1;
    int shift = in[8], enc = in[9];
    unsigned nz = rec_get16(in + 10);
    if (shift > 16 || enc > 1 || in[3] >= ACT_KINDS || nz > ACT_CELLS) return -1;
    size_t need = 12 + (enc ? ACT_BYTES + nz : ACT_CELLS) + 4;
    if (need != l) return -1;
    r->cam = in[2];
    r->kind = in[3];
    r->hour = rec_get32(in + 4);
    if (!add) return (long)l;
    const uint8_t *p = in + 12;
    if (enc) {
        const uint8_t *v = p + ACT_BYTES;
        unsigned seen = 0;
        for (int i = 0; i < ACT_CELLS && seen < nz; ++i)
            if (p[i >> 3] >> (i & 7) & 1) {
                add[i] += (uint32_t)v[seen++] << shift;
            }
    } else {
        for (int i = 0; i < ACT_CELLS; ++i) add[i] += (uint32_t)p[i] << shift;
    }
    return (long)l;
}

void act_hdr_encode(uint8_t o[ACT_HDR])
{
    memset(o, 0, ACT_HDR);
    memcpy(o, "VGAC", 4);
    rec_put16(o + 4, 1);
    o[6] = ACT_W;
    o[7] = ACT_H;
}

int act_hdr_ok(const uint8_t in[ACT_HDR])
{
    return !memcmp(in, "VGAC", 4) && rec_get16(in + 4) == 1 && in[6] == ACT_W && in[7] == ACT_H;
}

void act_day_path(const char *root, uint32_t hour, char *out, size_t cap)
{
    time_t t = (time_t)hour;
    struct tm tm;
    localtime_r(&t, &tm);
    snprintf(out, cap, "%s/%04d%02d%02d.act", root, tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
}

/* A file's bytes (malloc'd): its length, or -1. */
static long slurp(const char *path, uint8_t **out)
{
    *out = NULL;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) < 0 || st.st_size > (off_t)(64u << 20)) {
        close(fd);
        return -1;
    }
    size_t n = (size_t)st.st_size, got = 0;
    uint8_t *b = malloc(n ? n : 1);
    while (b && got < n) {
        ssize_t r = read(fd, b + got, n - got);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    if (!b) return -1;
    *out = b;
    return (long)got;
}

/* The length of a file's good part (the header and whole records), or -1
 * (not a grid file). */
static long good_len(const uint8_t *b, long n)
{
    if (n < ACT_HDR || !act_hdr_ok(b)) return -1;
    long at = ACT_HDR;
    act_rec_t r;
    for (;;) {
        long l = act_rec_decode(b + at, (size_t)(n - at), &r, NULL);
        if (l <= 0) return at;
        at += l;
    }
}

int act_read(const char *root, int cam1, time_t from, time_t to, uint32_t out[ACT_KINDS][ACT_CELLS])
{
    struct stat st;
    if (!root || stat(root, &st) < 0 || !S_ISDIR(st.st_mode)) return -1;
    if (to <= from) return 0;
    int recs = 0;
    char last[300] = "", path[300];
    /* the days of the hours that may overlap the range */
    for (time_t h = from - from % 3600; h < to; h += 3600) {
        act_day_path(root, (uint32_t)h, path, sizeof path);
        if (!strcmp(path, last)) continue;
        snprintf(last, sizeof last, "%s", path);
        uint8_t *b;
        long n = slurp(path, &b);
        if (n < ACT_HDR || !act_hdr_ok(b)) {
            free(b);
            continue;
        }
        long at = ACT_HDR;
        for (;;) {
            act_rec_t r;
            long l = act_rec_decode(b + at, (size_t)(n - at), &r, NULL);
            if (l <= 0) break;
            if (r.cam == cam1 && (time_t)r.hour + 3600 > from && (time_t)r.hour < to) {
                act_rec_decode(b + at, (size_t)(n - at), &r, out[r.kind]);
                ++recs;
            }
            at += l;
        }
        free(b);
    }
    return recs;
}

/* ---- the running vigild ------------------------------------------------------------------ */

typedef struct {
    uint32_t hour;                      /* the counts' hour; 0 none */
    uint32_t sec;                       /* the gathered cells' second */
    unsigned pend, used;                /* kinds with cells gathered, with counts */
    uint8_t  bits[ACT_KINDS][ACT_BYTES];
    uint16_t n[ACT_KINDS][ACT_CELLS];
    act_track_t still[ACT_KINDS - 1][ACT_TRACKS];   /* people, vehicles standing (not motion) */
} cam_t;

static struct {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    cam_t          *c[ACT_CAMS];
    uint8_t        *out;                /* records to write */
    size_t          out_len, out_cap;
    int             forced, up, stop;
    int             disk;               /* a recording disk to keep the grids on: else none gathered */
    unsigned        flush_req, flush_done;
    char            force_root[256];
    char            root[256];          /* the writer's, "" none */
    pthread_t       th;
} G = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

/* Under mu. */
static void commit(cam_t *c, uint32_t t)
{
    if (!c->pend || c->sec == t) return;
    for (int k = 0; k < ACT_KINDS; ++k)
        if (c->pend >> k & 1) {
            act_bits_add(c->n[k], c->bits[k]);
            memset(c->bits[k], 0, ACT_BYTES);
            c->used |= 1u << k;
        }
    c->pend = 0;
}

/* The counts into the write queue. Under mu. */
static void emit(int ch, cam_t *c)
{
    if (!c->used) return;
    int st = rec_ids_store(ch);
    for (int k = 0; k < ACT_KINDS && st >= 0; ++k) {
        if (!(c->used >> k & 1)) continue;
        if (G.out_len + ACT_REC_MAX > G.out_cap) {
            size_t cap = G.out_cap ? G.out_cap * 2 : 4 * ACT_REC_MAX;
            uint8_t *n = realloc(G.out, cap);
            if (!n) break;
            G.out = n;
            G.out_cap = cap;
        }
        G.out_len += act_rec_encode(st + 1, k, c->hour, c->n[k], G.out + G.out_len);
    }
    memset(c->n, 0, sizeof c->n);
    c->used = 0;
}

static cam_t *cam_at(int ch, uint32_t t)
{
    if (ch < 0 || ch >= ACT_CAMS) return NULL;
    cam_t *c = G.c[ch];
    if (!c && !(c = G.c[ch] = calloc(1, sizeof *c))) return NULL;
    commit(c, t);
    uint32_t hour = t - t % 3600;
    if (c->hour != hour) {
        emit(ch, c);
        c->hour = hour;
    }
    return c;
}

void activity_box(int ch, int kind, const det_box_t *b, time_t t)
{
    if (kind < 0 || kind >= ACT_KINDS || !b || t <= 0) return;
    pthread_mutex_lock(&G.mu);
    cam_t *c = G.disk ? cam_at(ch, (uint32_t)t) : NULL;
    if (c && (kind == DET_GRID_MOTION || act_track_count(c->still[kind - 1], b, (uint32_t)t))) {
        act_box_bits(c->bits[kind], b);
        c->sec = (uint32_t)t;
        c->pend |= 1u << kind;
    }
    pthread_mutex_unlock(&G.mu);
}

void activity_map(int ch, const uint32_t *map, int rows, int cols, time_t t)
{
    if (!map || t <= 0) return;
    pthread_mutex_lock(&G.mu);
    cam_t *c = G.disk ? cam_at(ch, (uint32_t)t) : NULL;
    if (c) {
        uint8_t bits[ACT_BYTES] = { 0 };
        act_map_bits(bits, map, rows, cols);
        int any = 0;
        for (int i = 0; i < ACT_BYTES; ++i) {
            c->bits[DET_GRID_MOTION][i] |= bits[i];
            any |= bits[i];
        }
        if (any) {
            c->sec = (uint32_t)t;
            c->pend |= 1u << DET_GRID_MOTION;
        }
    }
    pthread_mutex_unlock(&G.mu);
}

/* Every count held, forgotten. Under mu. */
static void drop_all(void)
{
    for (int i = 0; i < ACT_CAMS; ++i) {
        free(G.c[i]);
        G.c[i] = NULL;
    }
    free(G.out);
    G.out = NULL;
    G.out_len = G.out_cap = 0;
}

/* Where to write now (unlocked): 0 with `out`, or -1. */
static int find_root(char *out, size_t cap)
{
    pthread_mutex_lock(&G.mu);
    int forced = G.forced;
    if (forced) snprintf(out, cap, "%s", G.force_root);
    pthread_mutex_unlock(&G.mu);
    if (forced) return out[0] ? 0 : -1;
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return -1;
    config_get(c);
    char main_dir[192];
    const char *rp = c->record.path[0] || rec_store_main_dir(main_dir, sizeof main_dir) < 0 ? c->record.path : main_dir;
    int rc = rec_place_beside(rp, c->record.allow_rootfs, ACT_DIR, out, cap);
    free(c);
    if (rc == 0 && rec_store_held(out)) rc = -1;
    return rc;
}

/* The oldest days removed beyond the limits (today's kept). */
typedef struct {
    int   ymd;
    off_t size;
} day_t;

static int by_ymd(const void *a, const void *b) { return ((const day_t *)a)->ymd - ((const day_t *)b)->ymd; }

static void prune(const char *root)
{
    DIR *d = opendir(root);
    if (!d) return;
    day_t *days = NULL;
    int n = 0, cap = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        int ymd;
        char tail[8];
        if (strlen(e->d_name) != 12 || sscanf(e->d_name, "%8d%7s", &ymd, tail) != 2 || strcmp(tail, ".act")) continue;
        char p[300];
        struct stat st;
        snprintf(p, sizeof p, "%s/%s", root, e->d_name);
        if (stat(p, &st) < 0) continue;
        if (n == cap) {
            int nc = cap ? cap * 2 : 64;
            day_t *x = realloc(days, (size_t)nc * sizeof *x);
            if (!x) break;
            days = x;
            cap = nc;
        }
        days[n].ymd = ymd;
        days[n++].size = st.st_size;
    }
    closedir(d);
    if (n > 1) qsort(days, (size_t)n, sizeof *days, by_ymd);
    unsigned long long total = 0;
    for (int i = 0; i < n; ++i) total += (unsigned long long)days[i].size;
    for (int i = 0; i + 1 < n && (n - i > ACT_KEEP_DAYS || total > ACT_KEEP_BYTES); ++i) {
        char p[300];
        snprintf(p, sizeof p, "%s/%08d.act", root, days[i].ymd);
        if (unlink(p) == 0) total -= (unsigned long long)days[i].size;
    }
    free(days);
}

/* Append one record to its day's file; the file checked (a torn tail
 * cut) the first time this run writes to it. 0, or -1. */
static int append(const char *root, const uint8_t *rec, size_t len, char *checked, size_t ccap)
{
    act_rec_t r;
    if (act_rec_decode(rec, len, &r, NULL) <= 0) return -1;
    char path[300];
    act_day_path(root, r.hour, path, sizeof path);
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    off_t end = lseek(fd, 0, SEEK_END);
    int fresh = end == 0;
    if (fresh) {
        uint8_t h[ACT_HDR];
        act_hdr_encode(h);
        if (pwrite(fd, h, sizeof h, 0) != (ssize_t)sizeof h) {
            close(fd);
            return -1;
        }
        end = ACT_HDR;
    } else if (strcmp(checked, path)) {
        uint8_t *b;
        long n = slurp(path, &b);
        long good = n > 0 ? good_len(b, n) : -1;
        free(b);
        if (good < 0) {
            /* not a grid file of this shape: started again */
            uint8_t h[ACT_HDR];
            act_hdr_encode(h);
            if (ftruncate(fd, 0) < 0 || pwrite(fd, h, sizeof h, 0) != (ssize_t)sizeof h) {
                close(fd);
                return -1;
            }
            good = ACT_HDR;
        } else if (good < (long)end && ftruncate(fd, good) < 0) {
            close(fd);
            return -1;
        }
        end = good;
    }
    int rc = pwrite(fd, rec, len, end) == (ssize_t)len ? 0 : -1;
    /* a write that failed may have left a torn record: checked again
     * (and cut) before the next one, or the day's later records would sit
     * after it, unread */
    if (rc == 0) snprintf(checked, ccap, "%s", path);
    else if (ccap) checked[0] = 0;
    close(fd);
    if (fresh) prune(root);
    return rc;
}

/* Everything due into the queue (`all`: every count; else only hours
 * that ended), then written. The writer's. */
static void write_out(int all, char *checked, size_t ccap, int *told)
{
    time_t now = time(NULL);
    pthread_mutex_lock(&G.mu);
    for (int ch = 0; ch < ACT_CAMS; ++ch) {
        cam_t *c = G.c[ch];
        if (!c) continue;
        commit(c, (uint32_t)now);
        if (all || c->hour != (uint32_t)(now - now % 3600)) emit(ch, c);
    }
    uint8_t *out = G.out;
    size_t len = G.out_len;
    G.out = NULL;
    G.out_len = G.out_cap = 0;
    pthread_mutex_unlock(&G.mu);
    if (!len) {
        free(out);
        return;
    }
    char root[256];
    int ok = find_root(root, sizeof root) == 0 && (mkdir(root, 0755) == 0 || errno == EEXIST);
    if (!ok) {
        if (!*told) vg_log("activity: no recording disk; the heatmap's counts are not kept");
        *told = 1;
        root[0] = 0;
    } else {
        if (*told) vg_log("activity: counts kept in %s", root);
        *told = 0;
        size_t at = 0;
        while (at < len) {
            size_t l = rec_get16(out + at);
            if (l < 16 || at + l > len) break;
            append(root, out + at, l, checked, ccap);
            at += l;
        }
    }
    pthread_mutex_lock(&G.mu);
    snprintf(G.root, sizeof G.root, "%s", root);
    pthread_mutex_unlock(&G.mu);
    free(out);
}

static void *writer(void *arg)
{
    (void)arg;
    vg_thread_name("activity");
    char checked[300] = "";
    int told = 0;
    time_t looked = 0;
    pthread_mutex_lock(&G.mu);
    while (!G.stop) {
        /* the grids are kept with the recordings: without a recording disk
         * nothing is gathered, and what was is dropped */
        time_t now = time(NULL);
        if (now - looked >= ACT_LOOK_S || now < looked) {
            looked = now;
            pthread_mutex_unlock(&G.mu);
            char root[256];
            int disk = find_root(root, sizeof root) == 0;
            pthread_mutex_lock(&G.mu);
            if (G.disk && !disk) drop_all();
            G.disk = disk;
        }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 1;
        if (G.flush_req == G.flush_done) pthread_cond_timedwait(&G.cv, &G.mu, &ts);
        unsigned req = G.flush_req, done = G.flush_done;
        int stop = G.stop;
        pthread_mutex_unlock(&G.mu);
        write_out(stop || req != done, checked, sizeof checked, &told);
        pthread_mutex_lock(&G.mu);
        if (G.flush_done != req) {
            G.flush_done = req;
            pthread_cond_broadcast(&G.cv);
        }
    }
    pthread_mutex_unlock(&G.mu);
    write_out(1, checked, sizeof checked, &told);
    return NULL;
}

int activity_start(void)
{
    pthread_mutex_lock(&G.mu);
    if (G.up) {
        pthread_mutex_unlock(&G.mu);
        return 0;
    }
    G.stop = 0;
    int rc = pthread_create(&G.th, NULL, writer, NULL);
    G.up = rc == 0;
    pthread_mutex_unlock(&G.mu);
    return rc == 0 ? 0 : -1;
}

void activity_stop(void)
{
    pthread_mutex_lock(&G.mu);
    int up = G.up;
    G.stop = 1;
    pthread_cond_broadcast(&G.cv);
    pthread_mutex_unlock(&G.mu);
    if (up) pthread_join(G.th, NULL);
    pthread_mutex_lock(&G.mu);
    G.up = 0;
    pthread_mutex_unlock(&G.mu);
}

void activity_flush(void)
{
    pthread_mutex_lock(&G.mu);
    int up = G.up;
    pthread_mutex_unlock(&G.mu);
    if (!up) {
        /* no writer (tests): written here */
        char checked[300] = "";
        int told = 1;
        write_out(1, checked, sizeof checked, &told);
        return;
    }
    pthread_mutex_lock(&G.mu);
    unsigned req = ++G.flush_req;
    pthread_cond_broadcast(&G.cv);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 5;
    while (G.up && (int)(G.flush_done - req) < 0)
        if (pthread_cond_timedwait(&G.cv, &G.mu, &ts) == ETIMEDOUT) break;
    pthread_mutex_unlock(&G.mu);
}

int activity_root(char *out, size_t cap)
{
    if (find_root(out, cap) == 0) return 0;
    out[0] = 0;
    return -1;
}

int activity_sum(int ch1, time_t from, time_t to, uint32_t out[ACT_KINDS][ACT_CELLS])
{
    memset(out, 0, sizeof(uint32_t) * ACT_KINDS * ACT_CELLS);
    if (ch1 < 1 || ch1 > ACT_CAMS) return -1;
    int st1 = rec_ids_store1(ch1);
    char root[256];
    if (activity_root(root, sizeof root) < 0) return -1;     /* kept with the recordings: none without them */
    if (st1 > 0) act_read(root, st1, from, to, out);
    /* what is held, not written yet */
    pthread_mutex_lock(&G.mu);
    cam_t *c = G.c[ch1 - 1];
    if (c && c->hour && (time_t)c->hour + 3600 > from && (time_t)c->hour < to) {
        for (int k = 0; k < ACT_KINDS; ++k) {
            for (int i = 0; i < ACT_CELLS; ++i) out[k][i] += c->n[k][i];
            if (c->pend >> k & 1)
                for (int i = 0; i < ACT_CELLS; ++i) out[k][i] += c->bits[k][i >> 3] >> (i & 7) & 1;
        }
    }
    for (size_t at = 0; st1 > 0 && at + 16 <= G.out_len;) {
        act_rec_t r;
        long l = act_rec_decode(G.out + at, G.out_len - at, &r, NULL);
        if (l <= 0) break;
        if (r.cam == st1 && (time_t)r.hour + 3600 > from && (time_t)r.hour < to)
            act_rec_decode(G.out + at, G.out_len - at, &r, out[r.kind]);
        at += (size_t)l;
    }
    pthread_mutex_unlock(&G.mu);
    return 0;
}

void activity_force(const char *root)
{
    pthread_mutex_lock(&G.mu);
    G.forced = root != NULL;
    snprintf(G.force_root, sizeof G.force_root, "%s", root ? root : "");
    G.disk = root != NULL;
    pthread_mutex_unlock(&G.mu);
}

void activity_reset(void)
{
    pthread_mutex_lock(&G.mu);
    drop_all();
    pthread_mutex_unlock(&G.mu);
}
