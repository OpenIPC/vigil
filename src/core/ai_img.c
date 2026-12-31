/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ai_img.c — the pictures of the cameras' AI detections, kept (ai_img.h). */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

#include "ai_img.h"
#include "det_box.h"
#include "ev_ram.h"
#include "cam_events.h"
#include "channel.h"
#include "config.h"
#include "log.h"
#include "plate.h"
#include "rec_fmt.h"
#include "rec_place.h"
#include "rec_pool.h"
#include "rec_store.h"
#include "vg_thread.h"
#include "vg_wait.h"

#define LINE_MAX_   512
#define HEADROOM    (16ull << 20)       /* left free on the disk beside the reserve */
#define SAVE_MS     60000
#define LOOK_S      5
/* A day's pictures go into packs of a sixteenth of the room, so that the
 * oldest can go a pack at a time. */
#define PACK_MIN    (1ull << 20)
#define PACK_MAX    (64ull << 20)
#define PACK_SHIFT  40                  /* ai_img_rec_t.pack_off: the pack's number above the offset */
#define SEEN        32
#define SEEN_BARE_S 5                   /* a detection with no id or plate: the same within */

static int64_t wall_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int ai_img_rec_type(ai_kind_t k)
{
    switch (k) {
    case AI_KIND_PLATE: return REC_EV_PLATE;
    case AI_KIND_HUMAN: return REC_EV_HUMAN;
    case AI_KIND_FACE: return REC_EV_FACE;
    case AI_KIND_VEHICLE: return REC_EV_VEHICLE;
    default: return 0;
    }
}

int ai_img_day_of(int64_t time_ms)
{
    time_t t = (time_t)(time_ms / 1000);
    struct tm tm;
    if (!localtime_r(&t, &tm)) return 0;
    return (tm.tm_year + 1900) * 10000 + (tm.tm_mon + 1) * 100 + tm.tm_mday;
}

int ai_img_id_day(uint64_t id) { return (int)(id / 1000000u); }
int ai_img_id_seq(uint64_t id) { return (int)(id % 1000000u); }

static void day_dir(const char *root, int ymd, char *out, size_t cap)
{
    snprintf(out, cap, "%s/%04d/%02d/%02d", root, ymd / 10000, ymd / 100 % 100, ymd % 100);
}

/* Pack `k` of day dir `d`: "pics", then "pics.1", ... */
static void pack_path(const char *d, int k, char *out, size_t cap)
{
    if (k > 0) snprintf(out, cap, "%s/pics.%d", d, k);
    else snprintf(out, cap, "%s/pics", d);
}

static int pack_of(int64_t pack_off) { return pack_off < 0 ? -1 : (int)(pack_off >> PACK_SHIFT); }

int ai_img_dir(const char *rec_path, int allow_rootfs, char *out, size_t cap)
{
    return rec_place_beside(rec_path, allow_rootfs, AI_IMG_DIR, out, cap);
}

/* ---- index lines ---------------------------------------------------------------------------- */

static void clean_field(const char *in, char *out, size_t cap)
{
    size_t k = 0;
    for (; in && *in && k + 1 < cap; ++in) out[k++] = *in == '\t' || *in == '\n' || *in == '\r' ? ' ' : *in;
    out[k] = 0;
}

static int line_put(char *out, size_t cap, int seq, const ai_img_rec_t *r)
{
    char obj[AI_TEXT], pl[AI_TEXT], det[AI_DETECT];
    clean_field(r->object, obj, sizeof obj);
    clean_field(r->plate, pl, sizeof pl);
    clean_field(r->detect, det, sizeof det);
    /* A 21st field, the unconfirmed mark: a reader from before it stops at
     * the 20th, and a line from before it has none (confirmed). */
    /* A 22nd, the pack's offset: a reader from before it stops at the 21st
     * (and finds no file for the picture). */
    /* 23rd to 25th, the plate's own picture. */
    int n = snprintf(out, cap, "%d\t%lld\t%d\t%s\t%d\t%u\t%u\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%s\t%s\t%s\t%d\t%lld\t%u\t%d\t%d\n",
                     seq, (long long)r->time_ms, r->cam, ai_kind_name(r->kind), r->pics, r->full_len, r->target_len,
                     r->full_w, r->full_h, r->target_w, r->target_h, r->box.x, r->box.y, r->box.w, r->box.h, r->conf,
                     r->color, obj, pl, det, r->unconfirmed ? 1 : 0, (long long)r->pack_off, r->plate_len,
                     r->plate_w, r->plate_h);
    return n > 0 && (size_t)n < cap ? n : -1;
}

/* One line (without its newline) of day `ymd`. 0, or -1. */
static int line_get(char *line, int ymd, ai_img_rec_t *r)
{
    char *f[25];
    int n = 0;
    for (char *p = line; n < 25;) {
        f[n++] = p;
        char *t = strchr(p, '\t');
        if (!t) break;
        *t = 0;
        p = t + 1;
    }
    if (n < 20) return -1;
    memset(r, 0, sizeof *r);
    char *end;
    long seq = strtol(f[0], &end, 10);
    if (*end || seq < 0 || seq >= 1000000) return -1;
    r->id = (uint64_t)ymd * 1000000u + (uint64_t)seq;
    r->time_ms = strtoll(f[1], NULL, 10);
    r->cam = atoi(f[2]);
    r->kind = ai_kind_of(f[3]);
    r->pics = atoi(f[4]) & AI_PIC_ALL;
    r->full_len = (uint32_t)strtoul(f[5], NULL, 10);
    r->target_len = (uint32_t)strtoul(f[6], NULL, 10);
    r->full_w = atoi(f[7]);
    r->full_h = atoi(f[8]);
    r->target_w = atoi(f[9]);
    r->target_h = atoi(f[10]);
    r->box = (ai_box_t){ atoi(f[11]), atoi(f[12]), atoi(f[13]), atoi(f[14]) };
    r->conf = atoi(f[15]);
    r->color = atoi(f[16]);
    snprintf(r->object, sizeof r->object, "%s", f[17]);
    snprintf(r->plate, sizeof r->plate, "%s", f[18]);
    snprintf(r->detect, sizeof r->detect, "%s", f[19]);
    r->unconfirmed = n > 20 && atoi(f[20]) == 1;
    r->pack_off = n > 21 ? strtoll(f[21], NULL, 10) : -1;
    if (n > 24) {
        r->plate_len = (uint32_t)strtoul(f[22], NULL, 10);
        r->plate_w = atoi(f[23]);
        r->plate_h = atoi(f[24]);
    }
    if (!r->plate_len) r->pics &= ~AI_PIC_PLATE;
    return r->cam > 0 && r->kind != AI_KIND_NONE ? 0 : -1;
}

/* The whole file, NUL-terminated. NULL when it is not there or too big. */
static char *slurp(const char *path, size_t max, size_t *len)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat st;
    char *b = NULL;
    if (fstat(fd, &st) == 0 && (uint64_t)st.st_size <= max && (b = malloc((size_t)st.st_size + 1))) {
        size_t got = 0;
        while (got < (size_t)st.st_size) {
            ssize_t r = read(fd, b + got, (size_t)st.st_size - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        b[got] = 0;
        *len = got;
    }
    close(fd);
    return b;
}

/* The day's lines as they are, whether their pictures are still there. */
static int day_lines(const char *root, int ymd, ai_img_rec_t **out)
{
    *out = NULL;
    char path[320];
    day_dir(root, ymd, path, sizeof path);
    strncat(path, "/index", sizeof path - strlen(path) - 1);
    size_t len = 0;
    char *b = slurp(path, 64u << 20, &len);
    if (!b) return errno == ENOENT ? 0 : -1;
    int n = 0, cap = 0;
    ai_img_rec_t *r = NULL;
    for (char *p = b; *p;) {
        char *nl = strchr(p, '\n');
        if (!nl) break;                         /* torn */
        *nl = 0;
        if (*p != '#') {
            if (n == cap) {
                int nc = cap ? cap * 2 : 64;
                ai_img_rec_t *x = realloc(r, (size_t)nc * sizeof *x);
                if (!x) break;
                r = x;
                cap = nc;
            }
            if (line_get(p, ymd, &r[n]) == 0) ++n;
        }
        p = nl + 1;
    }
    free(b);
    *out = r;
    return n;
}

int ai_img_day_read(const char *root, int ymd, ai_img_rec_t **out)
{
    int n = day_lines(root, ymd, out), k = -1, there = 0;
    char d[300], path[340];
    day_dir(root, ymd, d, sizeof d);
    for (int i = 0; i < n; ++i) {
        ai_img_rec_t *r = &(*out)[i];
        if (r->pack_off < 0) continue;
        if (pack_of(r->pack_off) != k) {
            k = pack_of(r->pack_off);
            pack_path(d, k, path, sizeof path);
            there = access(path, F_OK) == 0;
        }
        if (there) continue;
        r->pics = 0;                            /* gone for room; the line stays */
        r->full_len = r->target_len = r->plate_len = 0;
        r->pack_off = -1;
    }
    return n;
}

int ai_img_get(const char *root, uint64_t id, ai_img_rec_t *r)
{
    ai_img_rec_t *all;
    int n = ai_img_day_read(root, ai_img_id_day(id), &all);
    for (int i = 0; i < n; ++i)
        if (all[i].id == id) {
            *r = all[i];
            free(all);
            return 0;
        }
    free(all);
    errno = ENOENT;
    return -1;
}

int ai_img_path(const char *root, uint64_t id, int pic, char *out, size_t cap)
{
    if (pic != AI_PIC_FULL && pic != AI_PIC_TARGET) return -1;
    char d[300];
    day_dir(root, ai_img_id_day(id), d, sizeof d);
    int n = snprintf(out, cap, "%s/%06d-%c.jpg", d, ai_img_id_seq(id), pic == AI_PIC_FULL ? 'f' : 't');
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

int ai_img_read(const char *root, const ai_img_rec_t *r, int pic, uint8_t **out, size_t *len)
{
    *out = NULL;
    *len = 0;
    if ((pic != AI_PIC_FULL && pic != AI_PIC_TARGET && pic != AI_PIC_PLATE) || !(r->pics & pic)) return -1;
    uint32_t want = pic == AI_PIC_FULL ? r->full_len : pic == AI_PIC_TARGET ? r->target_len : r->plate_len;
    if (!want || want > AI_PUSH_IMG_MAX) return -1;
    char path[340];
    off_t at = 0;
    if (r->pack_off >= 0) {
        char d[300];
        day_dir(root, ai_img_id_day(r->id), d, sizeof d);
        pack_path(d, pack_of(r->pack_off), path, sizeof path);
        at = (off_t)(r->pack_off & ((1ll << PACK_SHIFT) - 1));
        if (pic != AI_PIC_FULL && (r->pics & AI_PIC_FULL)) at += (off_t)r->full_len;
        if (pic == AI_PIC_PLATE && (r->pics & AI_PIC_TARGET)) at += (off_t)r->target_len;
    } else if (ai_img_path(root, r->id, pic, path, sizeof path) < 0) {
        return -1;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    uint8_t *b = malloc(want);
    size_t got = 0;
    while (b && got < want) {
        ssize_t k = pread(fd, b + got, want - got, at + (off_t)got);
        if (k <= 0) break;
        got += (size_t)k;
    }
    close(fd);
    if (!b || got != want) {
        free(b);
        return -1;
    }
    *out = b;
    *len = want;
    return 0;
}

int ai_img_read_id(const char *root, uint64_t id, int pic, uint8_t **out, size_t *len)
{
    ai_img_rec_t r;
    *out = NULL;
    *len = 0;
    return ai_img_get(root, id, &r) < 0 ? -1 : ai_img_read(root, &r, pic, out, len);
}

int ai_img_match(const ai_img_rec_t *r, int n, int cam, ai_kind_t k, int64_t t_ms, int64_t window_ms,
                 const char *plate)
{
    int best = -1;
    int64_t bd = 0;
    for (int i = 0; i < n; ++i) {
        if (r[i].cam != cam || r[i].kind != k || !r[i].pics) continue;
        int64_t d = r[i].time_ms - t_ms;
        if (d < -2000 || d > window_ms) continue;
        if (plate && plate[0]) {
            char nm[AI_TEXT * 2];
            plate_norm(r[i].plate, nm, sizeof nm);
            if (strcmp(nm, plate)) continue;
        }
        int64_t ad = d < 0 ? -d : d;
        if (best < 0 || ad < bd) {
            best = i;
            bd = ad;
        }
    }
    return best;
}

/* ---- the store -------------------------------------------------------------------------------- */

static int day_index(const ai_img_store_t *s, int ymd)
{
    for (int i = 0; i < s->n_days; ++i)
        if (s->days[i].ymd == ymd) return i;
    return -1;
}

static ai_img_day_t *day_add(ai_img_store_t *s, int ymd)
{
    int i = day_index(s, ymd);
    if (i >= 0) return &s->days[i];
    if (s->n_days >= AI_IMG_DAYS_MAX) return NULL;
    if (s->n_days == s->cap_days) {
        int nc = s->cap_days ? s->cap_days * 2 : 64;
        ai_img_day_t *d = realloc(s->days, (size_t)nc * sizeof *d);
        if (!d) return NULL;
        s->days = d;
        s->cap_days = nc;
    }
    int at = s->n_days;
    while (at > 0 && s->days[at - 1].ymd > ymd) --at;
    memmove(&s->days[at + 1], &s->days[at], (size_t)(s->n_days - at) * sizeof *s->days);
    s->days[at] = (ai_img_day_t){ ymd, 0, 0 };
    ++s->n_days;
    s->dirty = 1;
    return &s->days[at];
}

/* The first and the last pack of day `ymd`: 0, or -1 none (then *last is
 * the last there was, by its lines; -1 there was none). A pack's number
 * is not used again: the lines of one gone still have it. */
static int pack_scan(const char *root, int ymd, int *first, int *last)
{
    char d[300];
    day_dir(root, ymd, d, sizeof d);
    *first = *last = -1;
    DIR *dir = opendir(d);
    struct dirent *e;
    while (dir && (e = readdir(dir))) {
        if (strncmp(e->d_name, "pics", 4)) continue;
        int k = 0;
        if (e->d_name[4]) {
            const char *num = e->d_name + 5;
            size_t l = strlen(num);
            if (e->d_name[4] != '.' || !l || l > 6 || strspn(num, "0123456789") != l || (k = atoi(num)) < 1) continue;
        }
        if (*first < 0 || k < *first) *first = k;
        if (k > *last) *last = k;
    }
    if (dir) closedir(dir);
    if (*first >= 0) return 0;
    ai_img_rec_t *r;
    int n = day_lines(root, ymd, &r);
    for (int i = 0; i < n; ++i)
        if (pack_of(r[i].pack_off) > *last) *last = pack_of(r[i].pack_off);
    free(r);
    return -1;
}

/* A day counted from its index: the pictures' bytes, the lines'. */
static void day_count(const char *root, ai_img_day_t *d)
{
    char path[320];
    day_dir(root, d->ymd, path, sizeof path);
    strncat(path, "/index", sizeof path - strlen(path) - 1);
    struct stat st;
    ai_img_rec_t *r;
    int n = ai_img_day_read(root, d->ymd, &r);
    d->bytes = stat(path, &st) == 0 ? (uint64_t)st.st_size : 0;
    d->n = 0;
    for (int i = 0; i < n; ++i) {
        d->bytes += (uint64_t)r[i].full_len + r[i].target_len + r[i].plate_len;
        int seq = ai_img_id_seq(r[i].id);
        if ((uint32_t)seq + 1 > d->n) d->n = (uint32_t)seq + 1;
    }
    free(r);
}

static int is_num(const char *s, size_t len)
{
    if (strlen(s) != len) return 0;
    for (size_t i = 0; i < len; ++i)
        if (s[i] < '0' || s[i] > '9') return 0;
    return 1;
}

/* No days file: the days from the directories. */
static void rebuild(ai_img_store_t *s)
{
    DIR *dy = opendir(s->root);
    struct dirent *e;
    while (dy && (e = readdir(dy))) {
        if (!is_num(e->d_name, 4)) continue;
        char p1[280];
        snprintf(p1, sizeof p1, "%.250s/%.20s", s->root, e->d_name);
        DIR *dm = opendir(p1);
        struct dirent *m;
        while (dm && (m = readdir(dm))) {
            if (!is_num(m->d_name, 2)) continue;
            char p2[320];
            snprintf(p2, sizeof p2, "%.280s/%.20s", p1, m->d_name);
            DIR *dd = opendir(p2);
            struct dirent *d;
            while (dd && (d = readdir(dd))) {
                if (!is_num(d->d_name, 2)) continue;
                int ymd = atoi(e->d_name) * 10000 + atoi(m->d_name) * 100 + atoi(d->d_name);
                ai_img_day_t *day = day_add(s, ymd);
                if (day) day_count(s->root, day);
            }
            if (dd) closedir(dd);
        }
        if (dm) closedir(dm);
    }
    if (dy) closedir(dy);
}

static int mkdirs(const char *path)
{
    char p[320];
    snprintf(p, sizeof p, "%s", path);
    for (char *q = p + 1; *q; ++q) {
        if (*q != '/') continue;
        *q = 0;
        if (mkdir(p, 0755) < 0 && errno != EEXIST) return -1;
        *q = '/';
    }
    return mkdir(p, 0755) < 0 && errno != EEXIST ? -1 : 0;
}

int ai_img_open(ai_img_store_t *s, const char *root, char *err, size_t cap)
{
    memset(s, 0, sizeof *s);
    snprintf(s->root, sizeof s->root, "%s", root);
    /* Only the share's own directory is made: its parent is the disk's
     * (ai_img_dir checked it). */
    if (mkdir(root, 0755) < 0 && errno != EEXIST) {
        snprintf(err, cap, "cannot create %s: %s", root, strerror(errno));
        return -1;
    }
    char path[300];
    snprintf(path, sizeof path, "%s/days", root);
    size_t len = 0;
    char *b = slurp(path, 1u << 20, &len);
    if (b && !strncmp(b, "#vigil-images 1\n", 16)) {
        for (char *p = b; *p;) {
            char *nl = strchr(p, '\n');
            if (!nl) break;
            *nl = 0;
            int ymd;
            unsigned long long bytes;
            unsigned n;
            if (*p != '#' && sscanf(p, "%d %llu %u", &ymd, &bytes, &n) == 3 && ymd > 19700000 && ymd < 99991232) {
                char d[300];
                struct stat st;
                day_dir(root, ymd, d, sizeof d);
                ai_img_day_t *day = stat(d, &st) == 0 ? day_add(s, ymd) : NULL;
                if (day) *day = (ai_img_day_t){ ymd, bytes, n };
            }
            p = nl + 1;
        }
        s->dirty = 0;
        /* The newest day may have grown after the file was written. */
        if (s->n_days) day_count(root, &s->days[s->n_days - 1]);
    } else {
        rebuild(s);
        s->dirty = 1;
    }
    free(b);
    for (int i = 0; i < s->n_days; ++i) s->used += s->days[i].bytes;
    return 0;
}

void ai_img_save(ai_img_store_t *s, int force, int64_t now_ms)
{
    /* A change of days at once; the newest day's growth at most once a
     * minute (it is counted again at a start anyway). */
    if (!s->root[0] || (!force && !s->dirty && now_ms - s->saved_ms < SAVE_MS)) return;
    char path[300], tmp[310];
    snprintf(path, sizeof path, "%s/days", s->root);
    snprintf(tmp, sizeof tmp, "%s.new", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fputs("#vigil-images 1\n", f);
    for (int i = 0; i < s->n_days; ++i)
        fprintf(f, "%d %llu %u\n", s->days[i].ymd, (unsigned long long)s->days[i].bytes, s->days[i].n);
    int ok = fflush(f) == 0 && fsync(fileno(f)) == 0;
    ok = fclose(f) == 0 && ok;
    if (ok && rename(tmp, path) == 0) {
        s->dirty = 0;
        s->saved_ms = now_ms;
    } else {
        unlink(tmp);
    }
}

void ai_img_close(ai_img_store_t *s)
{
    ai_img_save(s, 1, wall_ms());
    free(s->days);
    memset(s, 0, sizeof *s);
}

/* Day `i` and its files gone. */
static void day_remove(ai_img_store_t *s, int i)
{
    int ymd = s->days[i].ymd;
    char d[300];
    day_dir(s->root, ymd, d, sizeof d);
    DIR *dir = opendir(d);
    struct dirent *e;
    while (dir && (e = readdir(dir))) {
        if (e->d_name[0] == '.') continue;
        char p[600];
        snprintf(p, sizeof p, "%s/%s", d, e->d_name);
        unlink(p);
    }
    if (dir) closedir(dir);
    rmdir(d);
    char *slash = strrchr(d, '/');
    if (slash) {
        *slash = 0;
        rmdir(d);                               /* the month, when it was its last day */
        slash = strrchr(d, '/');
        if (slash) {
            *slash = 0;
            rmdir(d);
        }
    }
    s->used -= s->days[i].bytes < s->used ? s->days[i].bytes : s->used;
    if (s->pack_ymd == ymd) s->pack_ymd = 0;
    memmove(&s->days[i], &s->days[i + 1], (size_t)(s->n_days - i - 1) * sizeof *s->days);
    --s->n_days;
    s->dirty = 1;
    ++s->days_gone;
}

/* The oldest day's oldest pack gone, or that day whole when it has no
 * other (`ymd`, the day being written, stays: its lines and numbers).
 * 0, or -1: nothing more to remove. */
static int oldest_remove(ai_img_store_t *s, int ymd)
{
    if (!s->n_days) return -1;
    ai_img_day_t *day = &s->days[0];
    int first, last;
    int have = pack_scan(s->root, day->ymd, &first, &last) == 0;
    if (day->ymd != ymd && (!have || first == last)) {
        day_remove(s, 0);
        return 0;
    }
    if (!have) return -1;
    char d[300], path[340];
    day_dir(s->root, day->ymd, d, sizeof d);
    pack_path(d, first, path, sizeof path);
    struct stat st;
    if (stat(path, &st) < 0 || unlink(path) < 0) return -1;
    uint64_t b = (uint64_t)st.st_size < day->bytes ? (uint64_t)st.st_size : day->bytes;
    day->bytes -= b;
    s->used -= b < s->used ? b : s->used;
    s->dirty = 1;
    ++s->packs_gone;
    if (s->pack_ymd == day->ymd && first == last) {     /* the one written into: the next number */
        s->pack = last + 1;
        s->pack_len = 0;
    }
    return 0;
}

static int write_all(int fd, const void *p, size_t len)
{
    for (size_t done = 0; done < len;) {
        ssize_t w = write(fd, (const char *)p + done, len - done);
        if (w <= 0) return -1;
        done += (size_t)w;
    }
    return 0;
}

/* The pack day `ymd`'s next pictures (`need` bytes) go into: its last, or
 * a new one when that would pass `max`. */
static void pack_choose(ai_img_store_t *s, int ymd, uint64_t need, uint64_t max)
{
    if (s->pack_ymd != ymd) {
        int first, last;
        char d[300], path[340];
        struct stat st;
        s->pack_len = 0;
        if (pack_scan(s->root, ymd, &first, &last) == 0) {
            s->pack = last;
            day_dir(s->root, ymd, d, sizeof d);
            pack_path(d, last, path, sizeof path);
            if (stat(path, &st) == 0) s->pack_len = (uint64_t)st.st_size;
        } else {
            s->pack = last + 1;
        }
        s->pack_ymd = ymd;
    }
    if (s->pack_len && s->pack_len + need > max) {
        ++s->pack;
        s->pack_len = 0;
    }
}

/* Append `a` then `b` to day dir `d`'s pack `k`: 0 with *off where `a`
 * starts, or -1 with the pack as it was (a part written cut off). */
static int pack_append(const char *d, int k, const void *a, size_t al, const void *b, size_t bl, const void *c, size_t cl,
                       int64_t *off)
{
    char path[340];
    pack_path(d, k, path, sizeof path);
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    off_t end = lseek(fd, 0, SEEK_END);
    int rc = end < 0 || (al && write_all(fd, a, al) < 0) || (bl && write_all(fd, b, bl) < 0) ||
             (cl && write_all(fd, c, cl) < 0) ? -1 : 0;
    if (rc < 0 && end >= 0) {
        int e = errno;
        if (ftruncate(fd, end) < 0) { /* the line is not written: the bytes are unreachable */ }
        errno = e;
    }
    if (close(fd) < 0) rc = -1;
    *off = (int64_t)end;
    return rc;
}

/* Append `line` to day dir `d`'s index, after a newline when a torn line
 * ends it now. */
static int index_append(const char *d, const char *line, size_t len)
{
    char path[320];
    snprintf(path, sizeof path, "%s/index", d);
    int fd = open(path, O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    off_t end = lseek(fd, 0, SEEK_END);
    char last = '\n';
    if (end > 0 && pread(fd, &last, 1, end - 1) != 1) last = '\n';
    int rc = 0;
    if (last != '\n' && write(fd, "\n", 1) != 1) rc = -1;
    if (rc == 0 && write(fd, line, len) != (ssize_t)len) rc = -1;
    if (close(fd) < 0) rc = -1;
    return rc;
}

int ai_img_files_short(uint64_t total, uint64_t avail, unsigned need)
{
    if (!total) return 0;
    uint64_t keep = total / 100 * AI_IMG_FILES_PCT;
    if (keep < AI_IMG_FILES_MIN) keep = AI_IMG_FILES_MIN;
    return avail < keep + need;
}

static int files_statvfs(const char *root, uint64_t *total, uint64_t *avail)
{
    struct statvfs fs;
    if (statvfs(root, &fs) < 0) return -1;
    *total = fs.f_files;
    *avail = fs.f_favail;
    return 0;
}

/* Whether `s`'s disk is short of files for one more detection. */
static int files_short(const ai_img_store_t *s, unsigned need)
{
    uint64_t total, avail;
    return (s->files ? s->files : files_statvfs)(s->root, &total, &avail) == 0 && ai_img_files_short(total, avail, need);
}

int ai_img_put(ai_img_store_t *s, ai_img_rec_t *r, const void *full, size_t full_len, const void *target,
               size_t target_len, const void *plate, size_t plate_len, uint64_t limit, int64_t now_ms, char *err, size_t cap)
{
    if (!full) full_len = 0;
    if (!target) target_len = 0;
    if (!plate) plate_len = 0;
    uint64_t all = (uint64_t)full_len + target_len + plate_len;
    int ymd = ai_img_day_of(r->time_ms);
    char line[LINE_MAX_];
    uint64_t need = all + LINE_MAX_;
    /* The oldest pictures go while it would not fit, today's too: the
     * newest are the ones looked for. Not for one that never would. */
    while (need <= limit && s->used + need > limit && oldest_remove(s, ymd) == 0) { }
    if (s->used + need > limit) {
        errno = ENOSPC;
        snprintf(err, cap, "no room: %llu of %llu bytes taken, %llu more needed", (unsigned long long)s->used,
                 (unsigned long long)limit, (unsigned long long)need);
        return -1;
    }
    /* the same for the disk's files: a picture each, the day's directory */
    unsigned nf = 4;                            /* a new day: its directories, index and pack */
    while (s->n_days && s->days[0].ymd != ymd && files_short(s, nf)) day_remove(s, 0);
    if (files_short(s, nf)) {
        errno = ENOSPC;
        snprintf(err, cap, "the disk is short of files (inodes), all today's pictures kept");
        return -1;
    }
    ai_img_day_t *day = day_add(s, ymd);
    if (!day) {
        errno = ENOMEM;
        snprintf(err, cap, "too many days");
        return -1;
    }
    if (day->n >= 999999) {
        errno = ENOSPC;
        snprintf(err, cap, "a million detections that day");
        return -1;
    }
    char d[300];
    day_dir(s->root, ymd, d, sizeof d);
    if (mkdirs(d) < 0) {
        snprintf(err, cap, "cannot create %s: %s", d, strerror(errno));
        return -1;
    }
    int seq = (int)day->n;
    r->id = (uint64_t)ymd * 1000000u + (uint64_t)seq;
    r->pics = 0;
    r->full_len = r->target_len = r->plate_len = 0;
    r->pack_off = -1;
    if (all) {
        int64_t off;
        uint64_t max = s->pack_max ? s->pack_max : limit / 16 < PACK_MIN ? PACK_MIN : limit / 16 > PACK_MAX ? PACK_MAX : limit / 16;
        pack_choose(s, ymd, all, max);
        if (pack_append(d, s->pack, full, full_len, target, target_len, plate, plate_len, &off) < 0) {
            snprintf(err, cap, "cannot write into %s: %s", d, strerror(errno));
            s->pack_ymd = 0;                    /* looked at again */
            return -1;
        }
        s->pack_len = (uint64_t)off + all;
        r->pack_off = (int64_t)s->pack << PACK_SHIFT | off;
        r->pics = (full_len ? AI_PIC_FULL : 0) | (target_len ? AI_PIC_TARGET : 0) | (plate_len ? AI_PIC_PLATE : 0);
        r->full_len = (uint32_t)full_len;
        r->target_len = (uint32_t)target_len;
        r->plate_len = (uint32_t)plate_len;
    }
    int ll = line_put(line, sizeof line, seq, r);
    if (ll < 0 || index_append(d, line, (size_t)ll) < 0) {
        snprintf(err, cap, "cannot write %s/index: %s", d, strerror(errno));
        return -1;
    }
    uint64_t bytes = (uint64_t)r->full_len + r->target_len + r->plate_len + (uint64_t)ll;
    day->bytes += bytes;
    day->n = (uint32_t)seq + 1;
    /* Only the newest day is counted again at a start: another one (the
     * clock set back) is saved now. */
    if (day != &s->days[s->n_days - 1]) s->dirty = 1;
    s->used += bytes;
    ai_img_save(s, 0, now_ms);
    return 0;
}

int ai_img_retell(uint64_t told_limit, uint64_t told_share, uint64_t limit, uint64_t share)
{
    if (!told_limit || share != told_share) return 1;
    uint64_t d = limit > told_limit ? limit - told_limit : told_limit - limit;
    return d >= told_limit / 10;
}

uint64_t ai_img_room(uint64_t total, uint64_t bfree, uint64_t avail)
{
    uint64_t keep = rec_pool_reserve(total);
    if (bfree > avail && bfree - avail >= keep) keep /= 2;
    keep += HEADROOM;
    return avail > keep ? avail - keep : 0;
}

uint64_t ai_img_limit(const char *root, int pct, uint64_t used, uint64_t *share)
{
    if (share) *share = 0;
    struct statvfs fs;
    if (pct <= 0 || statvfs(root, &fs) < 0) return 0;
    uint64_t total = (uint64_t)fs.f_blocks * fs.f_frsize;
    uint64_t sh = total / 100 * (uint64_t)pct;
    const char *cap = getenv("VIGIL_IMAGES_MB_MAX");
    if (cap && atoi(cap) > 0 && sh > ((uint64_t)atoi(cap) << 20)) sh = (uint64_t)atoi(cap) << 20;
    if (share) *share = sh;
    uint64_t room = used + ai_img_room(total, (uint64_t)fs.f_bfree * fs.f_frsize, (uint64_t)fs.f_bavail * fs.f_frsize);
    return sh < room ? sh : room;
}

/* ---- the running vigild ------------------------------------------------------------------- */

typedef struct {
    ai_img_rec_t rec;
    uint8_t     *full, *target, *plate;
    size_t       full_len, target_len, plate_len;
} item_t;

static size_t item_bytes(const item_t *it) { return it->full_len + it->target_len + it->plate_len; }
static size_t shot_bytes(const ai_shot_t *s) { return s->full_len + s->target_len + s->plate_len; }

static struct {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    pthread_t       th;
    int             up, stop;
    item_t          q[AI_IMG_QUEUE];
    int             qn;
    size_t          qbytes;
    /* the writer's, read under mu for the status */
    ai_img_store_t  st;
    int             open, pct;
    char            root[256], why[160];
    uint64_t        share, limit;
    unsigned        kept, dropped;
    int             forced;
    char            force_root[256];
    uint64_t        force_limit;
    time_t          looked;
    char            told[160];
    uint64_t        told_limit;     /* the room told of with it, 0 none */
    uint64_t        told_share;     /* and the share */
    /* the store's figures as the writer last left them (the status) */
    uint64_t        pub_used;
    unsigned        pub_days, pub_records;
    int             pub_oldest, pub_newest;
    struct {
        int       ch;
        ai_kind_t kind;
        char      key[AI_TEXT * 2];
        int64_t   at_ms;
    } seen[SEEN];
    int             seen_at;
} G = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

/* The store's figures for the status (the writer, unlocked). */
static void publish(void)
{
    unsigned records = 0;
    for (int i = 0; G.open && i < G.st.n_days; ++i) records += G.st.days[i].n;
    pthread_mutex_lock(&G.mu);
    G.pub_used = G.open ? G.st.used : 0;
    G.pub_days = G.open ? (unsigned)G.st.n_days : 0;
    G.pub_records = records;
    G.pub_oldest = G.open && G.st.n_days ? G.st.days[0].ymd : 0;
    G.pub_newest = G.open && G.st.n_days ? G.st.days[G.st.n_days - 1].ymd : 0;
    pthread_mutex_unlock(&G.mu);
}

/* Said once while it stays so. */
/* Said once, and again when it changes; the room left beside the pool
 * (`limit` of `share`, 0 for another message) as ai_img_retell says:
 * the free space moves by a MiB with every look, every 5 s. */
static void tell(const char *msg, uint64_t limit, uint64_t share)
{
    if (!strcmp(G.told, msg)) return;
    if (limit && G.told_limit && !ai_img_retell(G.told_limit, G.told_share, limit, share)) return;
    snprintf(G.told, sizeof G.told, "%s", msg);
    G.told_limit = limit;
    G.told_share = limit ? share : 0;
    if (msg[0]) vg_log("event images: %s", msg);
}

/* Where they go now (the writer, unlocked): opens or closes the store. */
static void look(void)
{
    char root[256] = "", why[160] = "";
    int pct = 0;
    pthread_mutex_lock(&G.mu);
    int forced = G.forced;
    if (forced) snprintf(root, sizeof root, "%s", G.force_root);
    pthread_mutex_unlock(&G.mu);
    if (!forced) {
        vigil_config_t *c = malloc(sizeof *c);
        if (!c) return;
        config_get(c);
        pct = c->record.images_pct;
        char main_dir[192];
        const char *rp = c->record.path[0] || rec_store_main_dir(main_dir, sizeof main_dir) < 0 ? c->record.path
                                                                                                 : main_dir;
        if (pct <= 0) snprintf(why, sizeof why, "off (record.images_pct 0)");
        else if (ai_img_dir(rp, c->record.allow_rootfs, root, sizeof root) < 0)
            snprintf(why, sizeof why, "no recording disk");
        else if (rec_store_held(root)) {
            snprintf(why, sizeof why, "the disk is being worked on");
            root[0] = 0;
        }
        if (why[0]) root[0] = 0;
        free(c);
    } else {
        pct = 1;
    }
    if (strcmp(root, G.st.root) || !G.open) {
        if (G.open) {
            ai_img_close(&G.st);
            vg_log("event images: %s closed", G.root);
        }
        int open = 0;
        if (root[0]) {
            char err[200];
            if (ai_img_open(&G.st, root, err, sizeof err) == 0) {
                open = 1;
                vg_log("event images: in %s, %d day%s, %llu KB", root, G.st.n_days, G.st.n_days == 1 ? "" : "s",
                       (unsigned long long)(G.st.used >> 10));
            } else {
                snprintf(why, sizeof why, "%.150s", err);
                memset(&G.st, 0, sizeof G.st);
            }
        }
        pthread_mutex_lock(&G.mu);
        G.open = open;
        snprintf(G.root, sizeof G.root, "%s", open ? root : "");
        pthread_mutex_unlock(&G.mu);
    }
    uint64_t share = 0, limit = 0, short_of = 0;
    if (G.open) {
        pthread_mutex_lock(&G.mu);
        uint64_t fl = G.force_limit;
        pthread_mutex_unlock(&G.mu);
        limit = fl ? fl : ai_img_limit(G.st.root, pct, G.st.used, &share);
        if (fl) share = fl;
        if (!fl && limit < share) {
            short_of = limit ? limit : 1;
            snprintf(why, sizeof why, "only %llu of the share's %llu MB free beside the recording pool (an older "
                     "pool is not made smaller)", (unsigned long long)(limit >> 20), (unsigned long long)(share >> 20));
        }
    }
    tell(why, short_of, share);
    publish();
    pthread_mutex_lock(&G.mu);
    G.pct = pct;
    G.share = share;
    G.limit = limit;
    snprintf(G.why, sizeof G.why, "%s", why);
    pthread_mutex_unlock(&G.mu);
}

static void store(item_t *it)
{
    char err[200];
    int64_t now = wall_ms();
    int ok = 0;
    if (G.open && !rec_store_held(G.st.root)) {
        pthread_mutex_lock(&G.mu);
        uint64_t fl = G.force_limit;
        int pct = G.pct;
        pthread_mutex_unlock(&G.mu);
        uint64_t share, limit = fl ? fl : ai_img_limit(G.st.root, pct, G.st.used, &share);
        unsigned gone = G.st.days_gone;
        ok = ai_img_put(&G.st, &it->rec, it->full, it->full_len, it->target, it->target_len, it->plate, it->plate_len, limit,
                        now, err, sizeof err) == 0;
        if (G.st.days_gone != gone)
            vg_log("event images: %u oldest day%s removed for room", G.st.days_gone - gone,
                   G.st.days_gone - gone == 1 ? "" : "s");
        if (!ok) vg_log("event images: CAM%d %s not kept: %s", it->rec.cam, ai_kind_name(it->rec.kind), err);
        pthread_mutex_lock(&G.mu);
        G.limit = limit;
        pthread_mutex_unlock(&G.mu);
    }
    pthread_mutex_lock(&G.mu);
    if (ok) ++G.kept;
    else ++G.dropped;
    pthread_mutex_unlock(&G.mu);
    publish();
}

static void *writer(void *arg)
{
    vg_thread_name("ai-img");
    (void)arg;
    pthread_mutex_lock(&G.mu);
    while (!G.stop || G.qn) {
        time_t now = time(NULL);
        if (now - G.looked >= LOOK_S || now < G.looked) {
            G.looked = now;
            pthread_mutex_unlock(&G.mu);
            look();
            pthread_mutex_lock(&G.mu);
            continue;
        }
        if (!G.qn) {
            if (G.stop) break;
            vg_cond_wait_ms(&G.cv, &G.mu, 1000);
            continue;
        }
        item_t it = G.q[0];
        memmove(&G.q[0], &G.q[1], (size_t)(G.qn - 1) * sizeof G.q[0]);
        --G.qn;
        G.qbytes -= item_bytes(&it);
        pthread_mutex_unlock(&G.mu);
        store(&it);
        if (G.open) ai_img_save(&G.st, 0, wall_ms());
        free(it.full);
        free(it.target);
        free(it.plate);
        pthread_mutex_lock(&G.mu);
    }
    pthread_mutex_unlock(&G.mu);
    if (G.open) ai_img_close(&G.st);
    pthread_mutex_lock(&G.mu);
    G.open = 0;
    G.root[0] = 0;
    pthread_mutex_unlock(&G.mu);
    publish();
    return NULL;
}

int ai_img_start(void)
{
    pthread_mutex_lock(&G.mu);
    if (G.up) {
        pthread_mutex_unlock(&G.mu);
        return 0;
    }
    G.stop = 0;
    G.looked = 0;
    G.told[0] = 0;
    G.told_limit = 0;
    G.told_share = 0;
    G.up = pthread_create(&G.th, NULL, writer, NULL) == 0;
    int up = G.up;
    pthread_mutex_unlock(&G.mu);
    return up ? 0 : -1;
}

void ai_img_stop(void)
{
    pthread_mutex_lock(&G.mu);
    int up = G.up;
    G.stop = 1;
    pthread_cond_signal(&G.cv);
    pthread_mutex_unlock(&G.mu);
    if (up) pthread_join(G.th, NULL);
    pthread_mutex_lock(&G.mu);
    G.up = 0;
    pthread_mutex_unlock(&G.mu);
}

void ai_img_force(const char *root, uint64_t limit)
{
    pthread_mutex_lock(&G.mu);
    G.forced = root != NULL;
    snprintf(G.force_root, sizeof G.force_root, "%s", root ? root : "");
    G.force_limit = limit;
    G.looked = 0;
    pthread_cond_signal(&G.cv);
    pthread_mutex_unlock(&G.mu);
}

int ai_img_root(char *out, size_t cap)
{
    pthread_mutex_lock(&G.mu);
    int rc = G.open && G.root[0] ? 0 : -1;
    snprintf(out, cap, "%s", rc == 0 ? G.root : "");
    pthread_mutex_unlock(&G.mu);
    return rc;
}

void ai_img_status(ai_img_status_t *st)
{
    memset(st, 0, sizeof *st);
    pthread_mutex_lock(&G.mu);
    st->pct = G.pct;
    st->ready = G.open;
    snprintf(st->root, sizeof st->root, "%s", G.root);
    snprintf(st->why, sizeof st->why, "%s", G.up ? G.why : "not running");
    st->share = G.share;
    st->limit = G.limit;
    st->kept = G.kept;
    st->dropped = G.dropped;
    st->used = G.pub_used;
    st->days = G.pub_days;
    st->records = G.pub_records;
    st->oldest_day = G.pub_oldest;
    st->newest_day = G.pub_newest;
    pthread_mutex_unlock(&G.mu);
}

/* Seen moments ago (the same camera, kind and object or plate): the
 * camera pushes a detection for every frame it tracks it in. The time
 * moves on with each sighting. Locked. */
static int seen_again(int ch, ai_kind_t k, const char *key, int64_t now)
{
    int64_t win = (key[0] ? PLATE_SAME_S : SEEN_BARE_S) * 1000;
    for (int i = 0; i < SEEN; ++i)
        if (G.seen[i].at_ms && G.seen[i].ch == ch && G.seen[i].kind == k && !strcmp(G.seen[i].key, key) &&
            now - G.seen[i].at_ms <= win && now >= G.seen[i].at_ms) {
            G.seen[i].at_ms = now;
            return 1;
        }
    G.seen[G.seen_at].ch = ch;
    G.seen[G.seen_at].kind = k;
    snprintf(G.seen[G.seen_at].key, sizeof G.seen[0].key, "%s", key);
    G.seen[G.seen_at].at_ms = now;
    G.seen_at = (G.seen_at + 1) % SEEN;
    return 0;
}

static uint8_t *dup_bytes(const uint8_t *p, size_t n)
{
    uint8_t *c = p && n ? malloc(n) : NULL;
    if (c) memcpy(c, p, n);
    return c;
}

static pthread_mutex_t g_subs_mu = PTHREAD_MUTEX_INITIALIZER;
static struct { ai_shot_sub_fn fn; void *user; } g_subs[AI_SHOT_SUBS];

int ai_shot_subscribe(ai_shot_sub_fn fn, void *user)
{
    pthread_mutex_lock(&g_subs_mu);
    int id = -1;
    for (int i = 0; i < AI_SHOT_SUBS && id < 0; ++i)
        if (!g_subs[i].fn) {
            g_subs[i].fn = fn;
            g_subs[i].user = user;
            id = i;
        }
    pthread_mutex_unlock(&g_subs_mu);
    return id;
}

/* Under g_subs_mu as the calls are: once it returns, none runs. */
void ai_shot_unsubscribe(int id)
{
    if (id < 0 || id >= AI_SHOT_SUBS) return;
    pthread_mutex_lock(&g_subs_mu);
    g_subs[id].fn = NULL;
    pthread_mutex_unlock(&g_subs_mu);
}

/* A detection's record and pictures queued for the writer. */
/* Whether the queue has room for `bytes` more. Under G.mu. */
static int fits(size_t bytes)
{
    return G.up && !G.stop && G.qn < AI_IMG_QUEUE && G.qbytes + bytes <= ((size_t)AI_IMG_QUEUE_MB << 20);
}

/* fits, counted as dropped if not. Under G.mu. */
static int room_for(size_t bytes)
{
    if (fits(bytes)) return 1;
    ++G.dropped;
    return 0;
}

/* No disk for them: the detection's in memory (ev_ram.h), the target
 * itself where there is one, else the frame when it is small. */
static void to_ram(int ch, const ai_shot_t *shot, const char *plate, int64_t now, int own)
{
    int target = shot->target && shot->target_len;
    ev_ram_put(ch + 1, ai_img_rec_type(shot->meta.kind), (time_t)(now / 1000), plate, own,
               target ? shot->target : shot->full, target ? shot->target_len : shot->full_len);
}

static void enqueue(int ch, const ai_shot_t *shot, ai_img_rec_t *r, int64_t now)
{
    const ai_push_t *m = &shot->meta;
    r->time_ms = now;
    r->cam = ch + 1;
    r->kind = m->kind;
    r->full_w = shot->full ? shot->full_w : 0;
    r->full_h = shot->full ? shot->full_h : 0;
    r->target_w = shot->target ? shot->target_w : 0;
    r->target_h = shot->target ? shot->target_h : 0;
    r->plate_w = shot->plate ? shot->plate_w : 0;
    r->plate_h = shot->plate ? shot->plate_h : 0;
    r->box = m->box;
    r->conf = m->conf;
    r->color = m->color;
    snprintf(r->object, sizeof r->object, "%s", m->object);
    snprintf(r->detect, sizeof r->detect, "%s", m->detect);
    item_t it = { *r, dup_bytes(shot->full, shot->full_len), dup_bytes(shot->target, shot->target_len),
                  dup_bytes(shot->plate, shot->plate_len), shot->full ? shot->full_len : 0,
                  shot->target ? shot->target_len : 0, shot->plate ? shot->plate_len : 0 };
    if (!it.full) it.full_len = 0;
    if (!it.target) it.target_len = 0;
    if (!it.plate) it.plate_len = 0;
    pthread_mutex_lock(&G.mu);
    /* the room asked again, with the bytes counted under the same lock:
     * two producers (a camera's report, a recorder's face) both passed
     * room_for before either queued */
    if (fits(item_bytes(&it))) {
        G.q[G.qn++] = it;
        G.qbytes += item_bytes(&it);
        pthread_cond_signal(&G.cv);
        it.full = it.target = it.plate = NULL;
    } else {
        ++G.dropped;
    }
    pthread_mutex_unlock(&G.mu);
    free(it.full);
    free(it.target);
    free(it.plate);
}


/* The target's box (det_box.h): in the frame's pixels, so the frame's
 * size says what it is a part of; a push without the frame has no size
 * to go by (the camera's coordinate space not confirmed), and no box. */
static void shot_box(int ch, const ai_shot_t *shot)
{
    const ai_push_t *m = &shot->meta;
    int type = ai_img_rec_type(m->kind);
    det_box_t b;
    if (type > 0 && m->box.w > 0 && m->box.h > 0 && shot->full_w > 0 && shot->full_h > 0 &&
        det_box_px(&b, m->box.x, m->box.y, m->box.w, m->box.h, shot->full_w, shot->full_h) == 0)
        det_box_report(ch, type, &b, 0);
}

void ai_img_report(int ch, const ai_shot_t *shot)
{
    if (ch < 0 || ch >= CHANNEL_MAX) return;
    shot_box(ch, shot);
    pthread_mutex_lock(&g_subs_mu);
    for (int i = 0; i < AI_SHOT_SUBS; ++i)
        if (g_subs[i].fn) g_subs[i].fn(g_subs[i].user, ch, shot);
    pthread_mutex_unlock(&g_subs_mu);
    const ai_push_t *m = &shot->meta;
    int64_t now = wall_ms();
    char key[AI_TEXT * 2] = "";
    ai_img_rec_t r;
    memset(&r, 0, sizeof r);
    if (m->kind == AI_KIND_PLATE) {
        plate_t p;
        memset(&p, 0, sizeof p);
        p.ch = ch;
        p.time_us = (uint64_t)now * 1000;
        plate_clean(m->plate, strlen(m->plate), p.text, sizeof p.text);
        p.conf = m->conf;
        p.unconfirmed = m->unconfirmed;
        snprintf(p.object, sizeof p.object, "%s", m->object);
        p.src = PLATE_SRC_NETIP;
        if (plate_report(&p) < 0) return;
        plate_norm(p.text, key, sizeof key);
        snprintf(r.plate, sizeof r.plate, "%s", p.text);
        r.unconfirmed = p.unconfirmed;
    } else if (m->kind == AI_KIND_HUMAN || m->kind == AI_KIND_FACE || m->kind == AI_KIND_VEHICLE) {
        unsigned bit = m->kind == AI_KIND_HUMAN ? CH_EV_HUMAN : m->kind == AI_KIND_FACE ? CH_EV_FACE : CH_EV_VEHICLE;
        cam_event_report(ch, bit, CAM_EV_PULSE, CAM_EV_SRC_NETIP, m->detect[0] ? m->detect : ai_kind_name(m->kind));
        snprintf(key, sizeof key, "%s", m->object);
    } else {
        return;
    }
    pthread_mutex_lock(&G.mu);
    int kept = G.open;
    pthread_mutex_unlock(&G.mu);
    if (!kept && (shot->full || shot->target)) to_ram(ch, shot, r.plate, now, 1);
    pthread_mutex_lock(&G.mu);
    if (seen_again(ch, m->kind, key, now) || (!shot->full && !shot->target && !shot->plate) ||
        !room_for(shot_bytes(shot))) {
        pthread_mutex_unlock(&G.mu);
        return;
    }
    pthread_mutex_unlock(&G.mu);
    enqueue(ch, shot, &r, now);
}

void ai_img_keep(int ch, const ai_shot_t *shot)
{
    if (ch < 0 || ch >= CHANNEL_MAX || !shot || (!shot->full && !shot->target)) return;
    pthread_mutex_lock(&G.mu);
    int kept = G.open, ok = room_for(shot_bytes(shot));
    pthread_mutex_unlock(&G.mu);
    if (!kept) to_ram(ch, shot, shot->meta.plate, wall_ms(), shot->target != NULL);
    if (!ok) return;
    ai_img_rec_t r;
    memset(&r, 0, sizeof r);
    snprintf(r.plate, sizeof r.plate, "%s", shot->meta.plate);     /* a plate read elsewhere: its text */
    r.unconfirmed = shot->meta.unconfirmed;
    enqueue(ch, shot, &r, wall_ms());
}
