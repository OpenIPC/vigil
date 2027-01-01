/* SPDX-License-Identifier: GPL-3.0-or-later */
/* bak_jobs.c — the backup jobs (bak_jobs.h): one worker thread, a short queue,
 * files written through a paced sink. */
#define _DEFAULT_SOURCE
#include "bak_jobs.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "log.h"
#include "vg_thread.h"
#include "vg_wait.h"

#define SYNC_EVERY   (8u << 20)         /* fdatasync and drop from the page cache this often */
#define PIECE        (256u << 10)       /* the sink writes at most this at once: cancel and pace in between */
#define SLICE_MS     100

/* rec_fmt.c's names, in its order. */
const char *const bak_event_names[BAK_EV_TYPES] = { "",           "motion",     "human",  "face",
                                                    "vehicle",    "line_crossing", "intrusion", "video_loss",
                                                    "tamper",     "alarm_input", "other",  "disk",
                                                    "plate",      "animal",     "loitering" };

unsigned bak_event_bit(const char *name)
{
    for (int i = 1; name && i < BAK_EV_TYPES; ++i)
        if (!strcmp(name, bak_event_names[i])) return 1u << i;
    return 0;
}

const char *bak_state_name(int s)
{
    static const char *const n[] = { "queued", "running", "done", "failed", "cancelled" };
    return s >= 0 && s <= BAK_CANCELLED ? n[s] : "?";
}

const char *bak_layout_name(int l) { return l == BAK_LAYOUT_FASTSTART ? "faststart" : "frag"; }
const char *bak_gaps_name(int g) { return g == BAK_GAPS_REMOVE ? "remove" : g == BAK_GAPS_SPLIT ? "split" : "keep"; }

int bak_layout_parse(const char *s)
{
    if (!s || !*s || !strcmp(s, "frag") || !strcmp(s, "fmp4")) return BAK_LAYOUT_FRAG;
    return !strcmp(s, "faststart") || !strcmp(s, "mp4") ? BAK_LAYOUT_FASTSTART : -1;
}

int bak_gaps_parse(const char *s)
{
    if (!s || !*s || !strcmp(s, "keep")) return BAK_GAPS_KEEP;
    return !strcmp(s, "remove") ? BAK_GAPS_REMOVE : !strcmp(s, "split") ? BAK_GAPS_SPLIT : -1;
}

/* ---- names ---------------------------------------------------------------------------------- */

/* A camera's name as a file name's part: letters, digits, '-' and '_';
 * anything else (spaces, '/', ':', which vfat refuses) a '-', no runs. */
static void name_part(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)(in ? in : ""); *p && o + 1 < cap && o < 24; ++p) {
        int ok = (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_' ||
                 *p == '-';
        if (ok) out[o++] = (char)*p;
        else if (o && out[o - 1] != '-') out[o++] = '-';
    }
    while (o && out[o - 1] == '-') --o;
    out[o] = 0;
}

void bak_file_name(int cam, const char *cam_name, int stream, uint64_t from_us, uint64_t to_us, char *out,
                   size_t cap)
{
    char nm[32], a[24], b[24];
    name_part(cam_name, nm, sizeof nm);
    time_t f = (time_t)(from_us / 1000000), t = (time_t)(to_us / 1000000);
    struct tm tf, tt;
    localtime_r(&f, &tf);
    localtime_r(&t, &tt);
    strftime(a, sizeof a, "%Y%m%d-%H%M%S", &tf);
    if (tf.tm_year == tt.tm_year && tf.tm_yday == tt.tm_yday) strftime(b, sizeof b, "%H%M%S", &tt);
    else strftime(b, sizeof b, "%Y%m%d-%H%M%S", &tt);
    snprintf(out, cap, "CAM%d%s%s_%s-%s%s.mp4", cam, nm[0] ? "_" : "", nm, a, b, stream ? "_sub" : "");
}

/* ---- state ------------------------------------------------------------------------------------ */

typedef struct {
    bak_job_t   pub;
    bak_req_t  *req;
    bak_file_t *files;
    int         nf, capf;
    int         cancel;
} slot_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_wake = PTHREAD_COND_INITIALIZER;
static pthread_cond_t  g_gone = PTHREAD_COND_INITIALIZER;
static bak_cfg_t       g_cfg;
static bak_src_t       g_src;           /* under g_lock */
static slot_t          g_jobs[BAK_JOBS];
static unsigned        g_next_id = 1;
static int             g_up, g_quit, g_exited;
static pthread_t       g_th;

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void sleep_ms(unsigned ms)
{
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000 };
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}

static bak_src_t src_get(void)
{
    pthread_mutex_lock(&g_lock);
    bak_src_t s = g_src;
    pthread_mutex_unlock(&g_lock);
    return s;
}

void bak_set_source(const bak_src_t *src)
{
    pthread_mutex_lock(&g_lock);
    if (src) g_src = *src;
    else memset(&g_src, 0, sizeof g_src);
    pthread_mutex_unlock(&g_lock);
}

int bak_have_source(void)
{
    bak_src_t s = src_get();
    return s.spans && s.export_mp4;
}

int bak_lapse(const bak_export_t *x, double length_s, bak_lapse_t *out, char *err, size_t cap)
{
    memset(out, 0, sizeof *out);
    pthread_mutex_lock(&g_lock);
    bak_src_t src = g_src;
    pthread_mutex_unlock(&g_lock);
    if (src.lapse) return src.lapse(src.user, x, length_s, out, err, cap);
    snprintf(err, cap, "no recordings here");
    return -1;
}

int bak_faststart(void) { return src_get().faststart; }

/* ---- searching --------------------------------------------------------------------------------- */

typedef struct {
    bak_row_t *r;
    int        n, cap;
} rows_t;

static int rows_add(rows_t *v, const bak_row_t *r)
{
    if (v->n == v->cap) {
        int cap = v->cap ? v->cap * 2 : 32;
        bak_row_t *n = realloc(v->r, (size_t)cap * sizeof *n);
        if (!n) return -1;
        v->r = n;
        v->cap = cap;
    }
    v->r[v->n++] = *r;
    return 0;
}

static uint64_t part_bytes(const bak_span_t *s, uint64_t a, uint64_t b)
{
    if (b <= a || s->to_us <= s->from_us) return 0;
    return (uint64_t)((double)s->bytes * (double)(b - a) / (double)(s->to_us - s->from_us));
}

/* One camera's rows into `v`. */
static int search_cam(const bak_src_t *src, const bak_query_t *q, int cam, rows_t *v)
{
    bak_span_t *sp = NULL;
    int n = src->spans(src->user, cam, q->stream, q->from_us, q->to_us, &sp);
    if (n < 0) return -1;
    int rc = 0;
    if (!q->events) {
        for (int i = 0; i < n && !rc; ++i) {
            bak_row_t r = { cam, q->stream, sp[i].from_us, sp[i].to_us, sp[i].bytes, sp[i].events, sp[i].seg_us,
                            sp[i].event };
            if (r.from_us < q->from_us) r.from_us = q->from_us;
            if (r.to_us > q->to_us) r.to_us = q->to_us;
            r.bytes = part_bytes(&sp[i], r.from_us, r.to_us);
            if (r.to_us > r.from_us) rc = rows_add(v, &r);
        }
        free(sp);
        return rc;
    }
    /* Events: the windows around them, merged, then cut to the recordings. */
    bak_event_t *ev = NULL;
    uint64_t pre = (uint64_t)q->pre_s * 1000000, post = (uint64_t)q->post_s * 1000000;
    int ne = src->events ? src->events(src->user, cam, q->events, q->from_us > pre ? q->from_us - pre : 0,
                                       q->to_us, &ev)
                         : 0;
    if (ne < 0) ne = 0;
    for (int e = 0; e < ne && !rc;) {
        int e0 = e;
        uint64_t a = ev[e].at_us > pre ? ev[e].at_us - pre : 0;
        uint64_t b = ev[e].at_us + (uint64_t)ev[e].dur_ms * 1000 + post;
        unsigned types = ev[e].type > 0 && ev[e].type < 32 ? 1u << ev[e].type : 0;
        for (++e; e < ne; ++e) {
            uint64_t a2 = ev[e].at_us > pre ? ev[e].at_us - pre : 0;
            if (a2 > b) break;
            uint64_t b2 = ev[e].at_us + (uint64_t)ev[e].dur_ms * 1000 + post;
            if (b2 > b) b = b2;
            if (ev[e].type > 0 && ev[e].type < 32) types |= 1u << ev[e].type;
        }
        if (a < q->from_us) a = q->from_us;
        if (b > q->to_us) b = q->to_us;
        for (int i = 0; i < n && !rc; ++i) {
            uint64_t x = sp[i].from_us > a ? sp[i].from_us : a, y = sp[i].to_us < b ? sp[i].to_us : b;
            if (y <= x) continue;
            /* The window's events in this recording: the others are in the
             * one beside it. None (a row of only the time around one): the window's. */
            unsigned in = 0;
            for (int k = e0; k < e; ++k)
                if (ev[k].at_us < y && ev[k].at_us + (uint64_t)ev[k].dur_ms * 1000 >= x && ev[k].type > 0 &&
                    ev[k].type < 32)
                    in |= 1u << ev[k].type;
            bak_row_t r = { cam, q->stream, x, y, part_bytes(&sp[i], x, y), in ? in : types, sp[i].seg_us, sp[i].event };
            rc = rows_add(v, &r);
        }
    }
    free(ev);
    free(sp);
    return rc;
}

static int search_with(const bak_src_t *src, const bak_query_t *q, bak_row_t **out)
{
    *out = NULL;
    if (!src->spans) return -1;
    rows_t v = { 0 };
    for (int cam = 1; cam <= BAK_CAMS; ++cam)
        if (q->cams & (1ull << (cam - 1)) && search_cam(src, q, cam, &v) < 0) {
            free(v.r);
            return -1;
        }
    *out = v.r;
    return v.n;
}

int bak_search(const bak_query_t *q, bak_row_t **out)
{
    bak_src_t src = src_get();
    return search_with(&src, q, out);
}

int bak_days(uint64_t cams, int stream, int year, int month, uint32_t *mask)
{
    bak_src_t src = src_get();
    *mask = 0;
    if (!src.days) return -1;
    for (int cam = 1; cam <= BAK_CAMS; ++cam) {
        uint32_t m = 0;
        if (cams & (1ull << (cam - 1)) && src.days(src.user, cam, stream, year, month, &m) == 0) *mask |= m;
    }
    return 0;
}

/* ---- jobs: the queue ------------------------------------------------------------------------------ */

static slot_t *find(unsigned id)
{
    for (int i = 0; i < BAK_JOBS; ++i)
        if (id && g_jobs[i].pub.id == id) return &g_jobs[i];
    return NULL;
}

static int active(const slot_t *s) { return s->pub.id && s->pub.state <= BAK_RUNNING; }

static void slot_free(slot_t *s)
{
    free(s->req);
    free(s->files);
    memset(s, 0, sizeof *s);
}

int bak_submit(const bak_req_t *r, char *err, size_t cap)
{
#define FAIL(...) do { snprintf(err, cap, __VA_ARGS__); return -1; } while (0)
    if (r->n < 1 || r->n > BAK_ITEMS_MAX) FAIL("nothing to back up");
    for (int i = 0; i < r->n; ++i) {
        const bak_item_t *it = &r->items[i];
        if (it->cam < 1 || it->cam > BAK_CAMS) FAIL("camera %d: 1..%d", it->cam, BAK_CAMS);
        if (it->stream != 0 && it->stream != 1) FAIL("stream: main or sub");
        if (it->to_us <= it->from_us) FAIL("the range ends before it starts");
    }
    if (r->layout != BAK_LAYOUT_FRAG && r->layout != BAK_LAYOUT_FASTSTART) FAIL("layout: frag or faststart");
    if (r->gaps < BAK_GAPS_KEEP || r->gaps > BAK_GAPS_SPLIT) FAIL("gaps: keep, remove or split");
    if (r->dir[0] != '/') FAIL("no destination");
    if (r->lapse != 0 || r->lapse_s != 0) {
        if (!(r->lapse >= 1) && !(r->lapse_s >= 1)) FAIL("time-lapse: a speed or a length, 1 and more");
        if (!g_src.lapse) FAIL("no time-lapse here");
    }
    bak_req_t *copy = malloc(sizeof *copy);
    if (!copy) FAIL("out of memory");
    *copy = *r;
    pthread_mutex_lock(&g_lock);
    /* A free slot, else the one that finished first. */
    int queued = 0;
    slot_t *s = NULL;
    for (int i = 0; i < BAK_JOBS; ++i) {
        slot_t *j = &g_jobs[i];
        if (active(j)) ++queued;
        else if (!s || (s->pub.id && (!j->pub.id || j->pub.finished < s->pub.finished))) s = j;
    }
    const char *why = !g_up ? "backup is not running" : !g_src.spans || !g_src.export_mp4 ? "no recordings here"
                      : queued >= BAK_QUEUE_MAX || !s ? "too many backups queued; wait for one to end" : NULL;
    if (why) {
        pthread_mutex_unlock(&g_lock);
        free(copy);
        FAIL("%s", why);
    }
    slot_free(s);
    s->req = copy;
    bak_job_t *j = &s->pub;
    j->id = g_next_id++;
    j->state = BAK_QUEUED;
    j->cur = -1;
    j->eta = -1;
    j->created = time(NULL);
    j->layout = r->layout;
    j->gaps = r->gaps;
    j->eject = r->eject;
    j->events = r->events;
    snprintf(j->dest, sizeof j->dest, "%s", r->dest);
    snprintf(j->label, sizeof j->label, "%s", r->label);
    snprintf(j->dir, sizeof j->dir, "%s", r->dir);
    snprintf(j->user, sizeof j->user, "%s", r->user);
    j->from_us = UINT64_MAX;
    for (int i = 0; i < r->n; ++i) {
        if (r->items[i].from_us < j->from_us) j->from_us = r->items[i].from_us;
        if (r->items[i].to_us > j->to_us) j->to_us = r->items[i].to_us;
        j->cams |= 1ull << (r->items[i].cam - 1);
    }
    snprintf(j->msg, sizeof j->msg, "queued");
    unsigned id = j->id;
    pthread_cond_broadcast(&g_wake);
    pthread_mutex_unlock(&g_lock);
    return (int)id;
#undef FAIL
}

int bak_cancel(unsigned id)
{
    pthread_mutex_lock(&g_lock);
    slot_t *s = find(id);
    int rc = -1;
    if (s && active(s)) {
        s->cancel = 1;
        if (s->pub.state == BAK_QUEUED) {
            s->pub.state = BAK_CANCELLED;
            s->pub.finished = time(NULL);
            snprintf(s->pub.msg, sizeof s->pub.msg, "cancelled before it started");
        }
        rc = 0;
        pthread_cond_broadcast(&g_wake);
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

int bak_forget(unsigned id)
{
    pthread_mutex_lock(&g_lock);
    slot_t *s = find(id);
    int rc = s && !active(s) ? 0 : -1;
    if (!rc) slot_free(s);
    pthread_mutex_unlock(&g_lock);
    return rc;
}

static int newer_first(const void *a, const void *b)
{
    const bak_job_t *x = a, *y = b;
    return x->id < y->id ? 1 : x->id > y->id ? -1 : 0;
}

int bak_jobs(bak_job_t *out, int max)
{
    bak_job_t all[BAK_JOBS];
    int n = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < BAK_JOBS; ++i)
        if (g_jobs[i].pub.id) all[n++] = g_jobs[i].pub;
    pthread_mutex_unlock(&g_lock);
    if (n > 1) qsort(all, (size_t)n, sizeof all[0], newer_first);
    if (n > max) n = max;
    if (n > 0) memcpy(out, all, (size_t)n * sizeof all[0]);
    return n;
}

int bak_job(unsigned id, bak_job_t *out, bak_file_t *files, int first, int max, int *n_files)
{
    pthread_mutex_lock(&g_lock);
    slot_t *s = find(id);
    int got = 0;
    if (s) {
        *out = s->pub;
        for (int i = first; files && i >= 0 && i < s->nf && got < max; ++i) files[got++] = s->files[i];
    }
    pthread_mutex_unlock(&g_lock);
    if (n_files) *n_files = got;
    return s ? 0 : -1;
}

int bak_busy(const char *dir)
{
    size_t l = strlen(dir);
    while (l > 1 && dir[l - 1] == '/') --l;
    int busy = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < BAK_JOBS && !busy; ++i) {
        const slot_t *s = &g_jobs[i];
        if (active(s) && s->req && !strncmp(s->req->dir, dir, l) && (s->req->dir[l] == '/' || !s->req->dir[l]))
            busy = 1;
    }
    pthread_mutex_unlock(&g_lock);
    return busy;
}

/* ---- jobs: planning --------------------------------------------------------------------------------- */

static int row_cmp(const void *a, const void *b)
{
    const bak_row_t *x = a, *y = b;
    if (x->cam != y->cam) return x->cam - y->cam;
    if (x->stream != y->stream) return x->stream - y->stream;
    return x->from_us < y->from_us ? -1 : x->from_us > y->from_us;
}

/* Is there recorded video of the stream in [a, b)? */
static int video_between(const bak_src_t *src, int cam, int stream, uint64_t a, uint64_t b)
{
    if (b <= a) return 0;
    bak_span_t *sp = NULL;
    int n = src->spans(src->user, cam, stream, a, b, &sp);
    free(sp);
    return n != 0;
}

/* Insert a file at `at` (caller holds g_lock). */
static int file_insert(slot_t *s, int at, const bak_file_t *f)
{
    if (s->nf >= BAK_FILES_MAX) return -1;
    if (s->nf == s->capf) {
        int cap = s->capf ? s->capf * 2 : 16;
        bak_file_t *n = realloc(s->files, (size_t)cap * sizeof *n);
        if (!n) return -1;
        s->files = n;
        s->capf = cap;
    }
    memmove(&s->files[at + 1], &s->files[at], (size_t)(s->nf - at) * sizeof *f);
    s->files[at] = *f;
    s->nf++;
    s->pub.n_files = s->nf;
    return 0;
}

static void file_named(const bak_req_t *r, bak_file_t *f)
{
    bak_file_name(f->cam, r->names[f->cam - 1], f->stream, f->from_us, f->to_us, f->name, sizeof f->name);
    char *ext = strrchr(f->name, '.');
    if (f->lapse > 0 && ext) snprintf(ext, sizeof f->name - (size_t)(ext - f->name), "_timelapse.mp4");
}

static int cancelled(slot_t *s);

/* A time-lapse's files: one a range, more where the format changes or the
 * destination takes no larger one (write_file). */
static int plan_lapse(slot_t *s, const bak_src_t *src)
{
    const bak_req_t *r = s->req;
    char err[160] = "";
    uint64_t total = 0;
    int rc = 0;
    for (int i = 0; i < r->n && !rc; ++i) {
        const bak_item_t *it = &r->items[i];
        bak_export_t x = { .cam = it->cam, .stream = it->stream, .from_us = it->from_us, .to_us = it->to_us,
                           .lapse = r->lapse, .day_a = r->day_a, .day_b = r->day_b };
        bak_file_t f = { .cam = it->cam, .stream = it->stream, .from_us = it->from_us, .to_us = it->to_us,
                         .state = BAK_F_WAITING };
        bak_lapse_t l;
        if (cancelled(s)) {
            rc = -1;
            break;
        }
        if (src->lapse(src->user, &x, r->lapse_s, &l, err, sizeof err) < 0) {
            if (strstr(err, "nothing recorded")) continue;
            /* not a backup that says done with a range missing */
            pthread_mutex_lock(&g_lock);
            snprintf(s->pub.msg, sizeof s->pub.msg, "CAM%d: %s", it->cam, err);
            pthread_mutex_unlock(&g_lock);
            return -1;
        }
        f.lapse = l.speed;
        f.fps = l.fps;
        f.est = l.bytes;
        file_named(r, &f);
        pthread_mutex_lock(&g_lock);
        rc = file_insert(s, s->nf, &f);
        pthread_mutex_unlock(&g_lock);
        total += f.est;
    }
    pthread_mutex_lock(&g_lock);
    s->pub.planned = 1;
    s->pub.total_bytes = total;
    if (!s->nf) snprintf(s->pub.msg, sizeof s->pub.msg, "%s", err[0] ? err : "no recordings in that range");
    pthread_mutex_unlock(&g_lock);
    return rc || !s->nf ? -1 : 0;
}

/* The request's files. 0, or -1 with the message set. */
static int plan(slot_t *s, const bak_src_t *src)
{
    const bak_req_t *r = s->req;
    if (r->lapse > 0 || r->lapse_s > 0) return plan_lapse(s, src);
    rows_t v = { 0 };
    for (int i = 0; i < r->n; ++i) {
        const bak_item_t *it = &r->items[i];
        bak_query_t q = { 1ull << (it->cam - 1), it->stream, it->from_us, it->to_us, r->events, r->pre_s, r->post_s };
        bak_row_t *rows;
        int n = search_with(src, &q, &rows);
        for (int k = 0; k < n; ++k) rows_add(&v, &rows[k]);
        free(rows);
    }
    if (v.n > 1) qsort(v.r, (size_t)v.n, sizeof *v.r, row_cmp);   /* none: v.r is NULL */
    bak_file_t cur = { 0 };
    uint64_t cur_seg = 0;                   /* the segment of cur's last row: another is another file */
    int have = 0, rc = 0;
    uint64_t total = 0;
    for (int i = 0; i <= v.n && !rc; ++i) {
        const bak_row_t *x = i < v.n ? &v.r[i] : NULL;
        if (have && x && x->cam == cur.cam && x->stream == cur.stream && x->from_us <= cur.to_us &&
            (x->from_us < cur.to_us || x->seg_us == cur_seg)) {
            /* overlapping ranges asked twice (the next segment starts where one ends: not that) */
            if (x->to_us > cur.to_us) {
                cur.est += part_bytes(&(bak_span_t){ x->from_us, x->to_us, x->bytes }, cur.to_us, x->to_us);
                cur.to_us = x->to_us;
            }
            continue;
        }
        if (have && x && r->gaps != BAK_GAPS_SPLIT && x->cam == cur.cam && x->stream == cur.stream &&
            x->seg_us == cur_seg && !video_between(src, cur.cam, cur.stream, cur.to_us, x->from_us)) {
            cur.to_us = x->to_us;
            cur.est += x->bytes;
            continue;
        }
        if (have) {
            file_named(r, &cur);
            pthread_mutex_lock(&g_lock);
            rc = file_insert(s, s->nf, &cur);
            pthread_mutex_unlock(&g_lock);
            total += cur.est;
            have = 0;
        }
        if (x) {
            cur = (bak_file_t){ .cam = x->cam, .stream = x->stream, .from_us = x->from_us, .to_us = x->to_us,
                                .est = x->bytes, .state = BAK_F_WAITING };
            cur_seg = x->seg_us;
            have = 1;
        }
    }
    free(v.r);
    pthread_mutex_lock(&g_lock);
    s->pub.planned = 1;
    s->pub.total_bytes = total;
    if (rc) snprintf(s->pub.msg, sizeof s->pub.msg, "too many files (%d at most)", BAK_FILES_MAX);
    else if (!s->nf) snprintf(s->pub.msg, sizeof s->pub.msg, "no recordings in that range");
    pthread_mutex_unlock(&g_lock);
    return rc || !s->nf ? -1 : 0;
}

/* ---- jobs: writing ----------------------------------------------------------------------------------- */

typedef struct {
    slot_t  *s;
    int      fd;
    int      werr;                      /* errno of a failed write */
    uint64_t bytes, unsynced;
    uint64_t rate_t0, rate_bytes;       /* pacing to the rate since t0 */
    uint64_t sp_t0, sp_bytes;           /* the speed's window */
    unsigned rate;
} sink_t;

static int cancelled(slot_t *s)
{
    pthread_mutex_lock(&g_lock);
    int c = s->cancel || g_quit;
    pthread_mutex_unlock(&g_lock);
    return c;
}

/* Wait `ms` unless cancelled; 0, or -1 when cancelled. */
static int wait_ms(slot_t *s, unsigned ms)
{
    while (ms) {
        if (cancelled(s)) return -1;
        unsigned d = ms < SLICE_MS ? ms : SLICE_MS;
        sleep_ms(d);
        ms -= d;
    }
    return cancelled(s) ? -1 : 0;
}

static void held(slot_t *s, int on)
{
    pthread_mutex_lock(&g_lock);
    s->pub.held = on;
    pthread_mutex_unlock(&g_lock);
}

static long do_write(int fd, const void *p, size_t len)
{
    if (g_cfg.write) return g_cfg.write(fd, p, len, g_cfg.user);
    ssize_t n = write(fd, p, len);
    return n;
}

static int sink_piece(sink_t *k, const uint8_t *p, size_t len)
{
    /* Recording first: hold back while its writer says so. */
    if (g_cfg.pace) {
        unsigned ms;
        int was = 0;
        while ((ms = g_cfg.pace(g_cfg.user)) > 0) {
            if (!was) held(k->s, was = 1);
            if (wait_ms(k->s, ms) < 0) return -1;
        }
        if (was) {
            held(k->s, 0);
            k->rate_t0 = mono_ms();
            k->rate_bytes = 0;
        }
    }
    if (cancelled(k->s)) return -1;
    while (len) {
        long n = do_write(k->fd, p, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            k->werr = n < 0 ? errno : ENOSPC;
            return -1;
        }
        p += n;
        len -= (size_t)n;
        k->bytes += (uint64_t)n;
        k->unsynced += (uint64_t)n;
        k->rate_bytes += (uint64_t)n;
        k->sp_bytes += (uint64_t)n;
        pthread_mutex_lock(&g_lock);
        k->s->pub.done_bytes += (uint64_t)n;
        k->s->pub.cur_bytes = k->bytes;
        pthread_mutex_unlock(&g_lock);
    }
    if (k->unsynced >= SYNC_EVERY) {
        /* What is on the disk leaves the page cache: a 4 GiB file must
         * not push the recorder's own buffers out. */
        if (fdatasync(k->fd) < 0 && errno != EINVAL) {
            k->werr = errno;
            return -1;
        }
        posix_fadvise(k->fd, 0, 0, POSIX_FADV_DONTNEED);
        k->unsynced = 0;
    }
    uint64_t now = mono_ms();
    if (now - k->sp_t0 >= 1000) {
        unsigned bps = (unsigned)(k->sp_bytes * 1000 / (now - k->sp_t0));
        pthread_mutex_lock(&g_lock);
        bak_job_t *j = &k->s->pub;
        j->bps = j->bps ? (j->bps + bps) / 2 : bps;
        j->eta = j->bps && j->total_bytes > j->done_bytes ? (long)((j->total_bytes - j->done_bytes) / j->bps)
                 : j->bps ? 0 : -1;
        pthread_mutex_unlock(&g_lock);
        k->sp_t0 = now;
        k->sp_bytes = 0;
    }
    /* The rate: ahead of it, wait. */
    uint64_t due = k->rate_bytes * 1000 / k->rate, el = now - k->rate_t0;
    if (due > el && wait_ms(k->s, (unsigned)(due - el)) < 0) return -1;
    return 0;
}

static int sink(void *user, const void *data, size_t len)
{
    sink_t *k = user;
    const uint8_t *p = data;
    while (len) {
        size_t n = len < PIECE ? len : PIECE;
        if (sink_piece(k, p, n) < 0) return -1;
        p += n;
        len -= n;
    }
    return 0;
}

static long long avail_of(const char *dir)
{
    if (g_cfg.avail) return g_cfg.avail(dir, g_cfg.user);
    struct statvfs v;
    if (statvfs(dir, &v) < 0) return -1;
    return (long long)v.f_bavail * (long long)v.f_frsize;
}

static void size_text(uint64_t b, char *out, size_t cap)
{
    if (b >= 1000000000ull) snprintf(out, cap, "%.1f GB", (double)b / 1e9);
    else snprintf(out, cap, "%.1f MB", (double)b / 1e6);
}

/* The final name of file `f` in `dir`: its own, or with _2, _3, ... when
 * taken. 0, or -1 when all of them are: rename() would replace the last
 * one, an earlier backup. */
static int final_path(const char *dir, bak_file_t *f, char *out, size_t cap)
{
    char base[96];
    snprintf(base, sizeof base, "%s", f->name);
    char *ext = strrchr(base, '.');
    if (ext) *ext = 0;
    for (int k = 1; k < 1000; ++k) {
        if (k == 1) snprintf(f->name, sizeof f->name, "%.90s.mp4", base);
        else snprintf(f->name, sizeof f->name, "%.85s_%d.mp4", base, k);
        snprintf(out, cap, "%s/%s", dir, f->name);
        if (access(out, F_OK) < 0) return 0;
    }
    snprintf(f->name, sizeof f->name, "%.90s.mp4", base);
    return -1;
}

static void file_state(slot_t *s, int i, int st, uint64_t bytes)
{
    pthread_mutex_lock(&g_lock);
    s->files[i].state = st;
    s->files[i].bytes = bytes;
    pthread_mutex_unlock(&g_lock);
}

/* One file; 0 written (or empty), 1 failed (go on), -1 the job ends
 * (cancelled, the destination fails, the layout is not there). */
static int write_file(slot_t *s, const bak_src_t *src, int i, sink_t *k, char *msg, size_t cap)
{
    const bak_req_t *r = s->req;
    pthread_mutex_lock(&g_lock);
    bak_file_t f = s->files[i];
    s->files[i].state = BAK_F_WRITING;
    s->pub.cur = i;
    s->pub.cur_bytes = 0;
    s->pub.cur_est = f.est;
    pthread_mutex_unlock(&g_lock);

    /* Too large for the destination: cut it at a fragment, the rest next. */
    uint64_t cut = f.to_us;
    if (r->split_bytes && src->cut && !(f.lapse > 0) &&
        src->cut(src->user, f.cam, f.stream, f.from_us, f.to_us, r->split_bytes, &cut) == 0 && cut > f.from_us &&
        cut < f.to_us) {
        bak_file_t rest = f;
        rest.from_us = cut;
        rest.est = f.est - part_bytes(&(bak_span_t){ f.from_us, f.to_us, f.est }, f.from_us, cut);
        rest.state = BAK_F_WAITING;
        rest.cont = 1;
        file_named(r, &rest);
        f.est -= rest.est;
        f.to_us = cut;
        pthread_mutex_lock(&g_lock);
        int added = file_insert(s, i + 1, &rest) == 0;
        if (added) {
            s->files[i].to_us = cut;
            s->files[i].est = f.est;
            s->pub.cur_est = f.est;
        }
        pthread_mutex_unlock(&g_lock);
        if (!added) {
            /* Not written whole (too large for the destination) nor in
             * parts: the job ends saying so, not with the part alone. */
            snprintf(msg, cap, "%.90s: more parts than one backup may have (%d files)", f.name, BAK_FILES_MAX);
            file_state(s, i, BAK_F_FAILED, 0);
            return -1;
        }
    }

    char part[400];
    snprintf(part, sizeof part, "%s/%s.part", r->dir, f.name);
    int fd = open(part, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        snprintf(msg, cap, "cannot write %.120s: %s", r->dir, strerror(errno));
        file_state(s, i, BAK_F_FAILED, 0);
        return -1;
    }
    k->fd = fd;
    k->werr = 0;
    k->bytes = k->unsynced = 0;
    bak_export_t x = { f.cam, f.stream, f.from_us, f.to_us, r->layout,
                       r->gaps == BAK_GAPS_REMOVE ? BAK_GAPS_REMOVE : BAK_GAPS_KEEP, f.cont,
                       f.lapse, r->day_a, r->day_b, r->split_bytes, f.fps };
    uint64_t end = f.to_us;
    char err[160] = "";
    int rc = src->export_mp4(src->user, &x, sink, k, &end, err, sizeof err);
    if (rc == 0 && fsync(fd) < 0 && errno != EINVAL) {
        k->werr = errno;
        rc = BAK_EFAIL;
    }
    posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
    close(fd);
    if (rc == 0 && !k->bytes) {
        /* nothing there any more (the ring took it meanwhile) */
        unlink(part);
        file_state(s, i, BAK_F_EMPTY, 0);
        return 0;
    }
    if (rc != 0) {
        unlink(part);
        pthread_mutex_lock(&g_lock);
        s->pub.done_bytes -= k->bytes < s->pub.done_bytes ? k->bytes : s->pub.done_bytes;
        pthread_mutex_unlock(&g_lock);
        file_state(s, i, BAK_F_FAILED, 0);
        if (cancelled(s)) {
            snprintf(msg, cap, "cancelled");
            return -1;
        }
        if (k->werr) {
            snprintf(msg, cap, "%s: %s", f.name, k->werr == ENOSPC ? "the destination is full" : strerror(k->werr));
            return -1;
        }
        if (rc == BAK_ENOTSUP) {
            snprintf(msg, cap, "%s", err[0] ? err : "that layout cannot be made yet");
            return -1;
        }
        snprintf(msg, cap, "%.90s: %.100s", f.name, err[0] ? err : "cannot read the recording");
        return 1;
    }
    /* The stream changed format at `end`: the rest is another file. When
     * it cannot be (the job's files at their limit), what was written is
     * kept and the job ends saying what is missing. */
    char lost[200] = "";
    if (end > f.from_us && end < f.to_us) {
        bak_file_t rest = f;
        rest.from_us = end;
        rest.est = f.est > k->bytes ? f.est - k->bytes : 0;
        rest.state = BAK_F_WAITING;
        rest.cont = 1;
        file_named(r, &rest);
        pthread_mutex_lock(&g_lock);
        int added = file_insert(s, i + 1, &rest) == 0;
        if (added) s->files[i].to_us = end;
        pthread_mutex_unlock(&g_lock);
        if (!added)
            snprintf(lost, sizeof lost, "%.90s: the rest after its format change is not in the backup (%d files at most)",
                     rest.name, BAK_FILES_MAX);
        f.to_us = end;
    }
    file_named(r, &f);
    char path[400];
    if (final_path(r->dir, &f, path, sizeof path) < 0) {
        snprintf(msg, cap, "%.80s: every name up to _999 is taken in %.60s", f.name, r->dir);
        unlink(part);
        file_state(s, i, BAK_F_FAILED, 0);
        return -1;
    }
    if (rename(part, path) < 0) {
        snprintf(msg, cap, "cannot name %s: %s", f.name, strerror(errno));
        unlink(part);
        file_state(s, i, BAK_F_FAILED, 0);
        return -1;
    }
    pthread_mutex_lock(&g_lock);
    s->files[i] = f;
    s->files[i].state = BAK_F_DONE;
    s->files[i].bytes = k->bytes;
    /* The total follows what the files really were. */
    s->pub.total_bytes = s->pub.total_bytes - (f.est < s->pub.total_bytes ? f.est : s->pub.total_bytes) + k->bytes;
    s->pub.files_done++;
    pthread_mutex_unlock(&g_lock);
    if (lost[0]) {
        snprintf(msg, cap, "%s", lost);
        return -1;
    }
    return 0;
}

static void sync_dir(const char *dir)
{
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) {
        fsync(fd);
        close(fd);
    }
}

static void run(slot_t *s)
{
    bak_src_t src = src_get();
    const bak_req_t *r = s->req;
    char msg[200] = "";
    int state = BAK_DONE;
    pthread_mutex_lock(&g_lock);
    snprintf(s->pub.msg, sizeof s->pub.msg, "looking up the recordings");
    pthread_mutex_unlock(&g_lock);

    if (!src.spans || !src.export_mp4) {
        snprintf(msg, sizeof msg, "no recordings here");
        state = BAK_FAILED;
    } else if (g_cfg.check && g_cfg.check(r->dir, msg, sizeof msg, g_cfg.user) < 0) {
        state = BAK_FAILED;
    } else if (plan(s, &src) < 0) {
        pthread_mutex_lock(&g_lock);
        snprintf(msg, sizeof msg, "%s", s->cancel ? "cancelled" : s->pub.msg);
        pthread_mutex_unlock(&g_lock);
        state = cancelled(s) ? BAK_CANCELLED : BAK_FAILED;
    } else if (mkdir(r->dir, 0755) < 0 && errno != EEXIST) {
        snprintf(msg, sizeof msg, "cannot make %.150s: %s", r->dir, strerror(errno));
        state = BAK_FAILED;
    } else {
        long long av = avail_of(r->dir);
        uint64_t need = s->pub.total_bytes;
        if (av >= 0 && need > (uint64_t)av) {
            char a[24], b[24];
            size_text(need, a, sizeof a);
            size_text((uint64_t)av, b, sizeof b);
            snprintf(msg, sizeof msg, "needs %s, %s has %s free", a, r->label[0] ? r->label : r->dest, b);
            state = BAK_FAILED;
        }
    }
    if (state == BAK_DONE) {
        sink_t k = { .s = s, .rate = r->rate ? r->rate : BAK_RATE_DEFAULT };
        k.rate_t0 = k.sp_t0 = mono_ms();
        int failed = 0;
        for (int i = 0;; ++i) {
            pthread_mutex_lock(&g_lock);
            int more = i < s->nf;
            if (more) snprintf(s->pub.msg, sizeof s->pub.msg, "file %d of %d", i + 1, s->nf);
            pthread_mutex_unlock(&g_lock);
            if (!more) break;
            char m[200] = "";
            int rc = write_file(s, &src, i, &k, m, sizeof m);
            if (rc < 0) {
                state = cancelled(s) ? BAK_CANCELLED : BAK_FAILED;
                snprintf(msg, sizeof msg, "%s", m);
                break;
            }
            if (rc > 0) {
                ++failed;
                vg_log("backup: %s", m);
                snprintf(msg, sizeof msg, "%s", m);
            }
        }
        sync_dir(r->dir);
        pthread_mutex_lock(&g_lock);
        s->pub.files_failed = failed;
        if (state == BAK_DONE) {
            char t[24];
            size_text(s->pub.done_bytes, t, sizeof t);
            if (failed && failed == s->nf) state = BAK_FAILED;
            else if (failed) snprintf(msg, sizeof msg, "%d of %d files, %s; %d could not be read", s->pub.files_done,
                                      s->nf, t, failed);
            else snprintf(msg, sizeof msg, "%d file%s, %s", s->pub.files_done, s->pub.files_done == 1 ? "" : "s", t);
        }
        pthread_mutex_unlock(&g_lock);
    }
    pthread_mutex_lock(&g_lock);
    s->pub.state = state;
    s->pub.cur = -1;
    s->pub.bps = 0;
    s->pub.eta = state == BAK_DONE ? 0 : -1;
    s->pub.held = 0;
    s->pub.finished = time(NULL);
    snprintf(s->pub.msg, sizeof s->pub.msg, "%s", msg);
    bak_job_t pub = s->pub;
    pthread_mutex_unlock(&g_lock);
    vg_log("backup %u to %s: %s, %s", pub.id, pub.dir, bak_state_name(state), msg);
    if (g_cfg.done) {
        g_cfg.done(&pub, g_cfg.user);
        pthread_mutex_lock(&g_lock);
        /* the hook may have ejected the destination */
        s->pub.ejected = pub.ejected;
        if (pub.msg[0]) snprintf(s->pub.msg, sizeof s->pub.msg, "%s", pub.msg);
        pthread_mutex_unlock(&g_lock);
    }
}

static void *worker(void *arg)
{
    vg_thread_name("backup");
    (void)arg;
    if (g_cfg.thread_init) g_cfg.thread_init(g_cfg.user);
    pthread_mutex_lock(&g_lock);
    while (!g_quit) {
        slot_t *next = NULL;
        for (int i = 0; i < BAK_JOBS; ++i)
            if (g_jobs[i].pub.id && g_jobs[i].pub.state == BAK_QUEUED && (!next || g_jobs[i].pub.id < next->pub.id))
                next = &g_jobs[i];
        if (!next) {
            pthread_cond_wait(&g_wake, &g_lock);
            continue;
        }
        next->pub.state = BAK_RUNNING;
        next->pub.started = time(NULL);
        pthread_mutex_unlock(&g_lock);
        run(next);
        pthread_mutex_lock(&g_lock);
    }
    g_exited = 1;
    pthread_cond_broadcast(&g_gone);
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

int bak_start(const bak_cfg_t *cfg)
{
    pthread_mutex_lock(&g_lock);
    if (g_up) {
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    g_cfg = *cfg;
    if (cfg->src.spans) g_src = cfg->src;     /* else the one set before, if any */
    g_quit = g_exited = 0;
    int rc = pthread_create(&g_th, NULL, worker, NULL);
    g_up = rc == 0;
    pthread_mutex_unlock(&g_lock);
    return rc ? -1 : 0;
}

void bak_stop(void)
{
    pthread_mutex_lock(&g_lock);
    if (!g_up) {
        pthread_mutex_unlock(&g_lock);
        return;
    }
    g_quit = 1;
    for (int i = 0; i < BAK_JOBS; ++i) g_jobs[i].cancel = 1;
    pthread_cond_broadcast(&g_wake);
    /* A write to a USB stick that went away can block for long: wait 2 s,
     * then leave the thread to end with the process. */
    unsigned long long until = vg_mono_ms() + 2000;
    while (!g_exited)
        if (vg_cond_wait_until(&g_gone, &g_lock, until) == ETIMEDOUT) break;
    int exited = g_exited;
    g_up = 0;
    if (exited)
        for (int i = 0; i < BAK_JOBS; ++i) slot_free(&g_jobs[i]);
    pthread_mutex_unlock(&g_lock);
    if (exited) pthread_join(g_th, NULL);
    else {
        pthread_detach(g_th);
        vg_log("backup: a write is still under way; left to end with vigild");
    }
}
