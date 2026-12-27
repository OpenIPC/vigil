/* SPDX-License-Identifier: GPL-3.0-or-later */
/* lost_job.c — a search for when a thing went (lost_job.h). */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "log.h"
#include "lost_job.h"
#include "vg_thread.h"

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_start_mu = PTHREAD_MUTEX_INITIALIZER;    /* one start at a time */
static lost_sampler_fn g_sampler;
static lost_status_t   g_st;                /* under g_mu */
static pthread_t       g_thread;
static int             g_thread_on;         /* a thread to join */
static volatile int    g_cancel;
static struct timespec g_t0;
static lost_trace_t    g_trace[LOST_TRACE_MAX];     /* under g_mu */
static int             g_n_trace;

static void trace(uint64_t t_us, int cls, float score, int mono)
{
    pthread_mutex_lock(&g_mu);
    if (g_n_trace < LOST_TRACE_MAX) {
        int sm = (int)(score * 1000 + 0.5f);
        g_trace[g_n_trace++] = (lost_trace_t){ (uint32_t)(t_us / 1000000ull), (uint16_t)(sm > 65535 ? 65535 : sm),
                                               (uint8_t)cls, (uint8_t)mono };
    }
    pthread_mutex_unlock(&g_mu);
}

int lost_job_trace(lost_trace_t *out, int max)
{
    pthread_mutex_lock(&g_mu);
    int n = g_n_trace < max ? g_n_trace : max;
    memcpy(out, g_trace, sizeof out[0] * (size_t)n);
    pthread_mutex_unlock(&g_mu);
    return n;
}

void lost_job_set_sampler(lost_sampler_fn fn)
{
    pthread_mutex_lock(&g_mu);
    g_sampler = fn;
    pthread_mutex_unlock(&g_mu);
}

const char *lost_state_name(lost_state_t s)
{
    switch (s) {
    case LOST_RUNNING: return "running";
    case LOST_DONE: return "done";
    case LOST_FAILED: return "failed";
    case LOST_CANCELLED: return "cancelled";
    default: return "idle";
    }
}

const char *lost_kind_name(int kind)
{
    return kind == LOST_GONE ? "gone" : kind == LOST_BACK ? "back" : kind == LOST_MODE ? "day_night" : "?";
}

static long long ms_since(const struct timespec *t0)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long)(now.tv_sec - t0->tv_sec) * 1000 + (now.tv_nsec - t0->tv_nsec) / 1000000;
}

typedef struct {
    lost_req_t      r;
    lost_sampler_fn fn;
    unsigned        shrink;             /* the reference picture's, and so every other's */
} job_t;

static void set_phase(const char *p)
{
    pthread_mutex_lock(&g_mu);
    g_st.phase = p;
    pthread_mutex_unlock(&g_mu);
}

static void count_decode(void)
{
    pthread_mutex_lock(&g_mu);
    ++g_st.decoded;
    pthread_mutex_unlock(&g_mu);
}

static void publish(lost_scan_t *sc)
{
    lost_cand_t c[LOST_CAND_MAX];
    int n = lost_scan_result(sc, c, LOST_CAND_MAX);
    int samples, gaps, switches;
    lost_scan_counts(sc, &samples, &gaps, &switches);
    pthread_mutex_lock(&g_mu);
    memcpy(g_st.cand, c, sizeof c[0] * (size_t)n);
    g_st.n_cand = n;
    g_st.samples = samples;
    g_st.gaps = gaps;
    g_st.switches = switches;
    pthread_mutex_unlock(&g_mu);
}

static void finish(lost_state_t st, const char *err)
{
    pthread_mutex_lock(&g_mu);
    g_st.state = st;
    g_st.phase = "";
    g_st.elapsed_ms = ms_since(&g_t0);
    if (err) snprintf(g_st.err, sizeof g_st.err, "%s", err);
    pthread_mutex_unlock(&g_mu);
}

/* One pass round change `c`, a keyframe every `step` (0: every one),
 * against the reference it was judged by, starting from what it was
 * before: 1 when it placed it closer. */
static int refine_pass(const job_t *j, int stream, const lost_sample_t *ref, lost_cand_t *c, lost_sample_t *smp,
                       uint64_t step)
{
    lost_opts_t o = { .start = c->kind == LOST_GONE ? LOST_START_LIKE : LOST_START_UNLIKE };
    lost_scan_t *sc = lost_scan_new(ref, &o);
    if (!sc) return 0;
    /* past the change as far as one must last to count, and a step more */
    uint64_t end = c->after_us + LOST_PERSIST_US + (step ? 2 * step : c->after_us - c->before_us);
    uint64_t t = c->before_us, last_key = 0;
    int have_last = 0, fed = 0, stop = 0;
    char err[160] = "";
    for (int k = 0; k < LOST_REFINE_KEYS && t <= end && !g_cancel; ++k) {
        uint64_t key = 0;
        unsigned w = 0, h = 0, by = j->shrink;
        int rc = j->fn(j->r.cam1, stream, t, step ? step : end - t + 1, &j->r.box, smp, &key, &w, &h, &by, err,
                       sizeof err);
        if (rc != 0) {                          /* the answer so far stands */
            stop = rc;
            break;
        }
        count_decode();
        if (!have_last || key > last_key) {
            lost_scan_feed(sc, key, smp, NULL);
            ++fed;
            last_key = key;
            have_last = 1;
        } else if (!step) {
            break;                              /* no keyframe after this one */
        }
        t = step ? t + step : key + 1;
    }
    lost_cand_t f[LOST_CAND_MAX];
    int n = lost_scan_result(sc, f, LOST_CAND_MAX), best = -1;
    lost_scan_free(sc);
    /* the first change of the same kind, in time */
    for (int i = 0; i < n; ++i)
        if (f[i].kind == c->kind && (best < 0 || f[i].after_us < f[best].after_us)) best = i;
    uint64_t b0 = c->before_us, a0 = c->after_us;
    int placed = best >= 0 && f[best].after_us >= b0 && f[best].after_us <= a0 + LOST_PERSIST_US;
    if (placed) {
        if (f[best].before_us >= b0) c->before_us = f[best].before_us;
        c->after_us = f[best].after_us;
    }
    vg_log("lost: %s at %llu..%llu: %d keyframes looked at%s%s; placed at %llu..%llu", lost_kind_name(c->kind),
           (unsigned long long)(b0 / 1000000ull), (unsigned long long)(a0 / 1000000ull), fed,
           stop < 0 ? ", stopped: " : stop > 0 ? ", stopped: nothing recorded" : "", stop < 0 ? err : "",
           (unsigned long long)(c->before_us / 1000000ull), (unsigned long long)(c->after_us / 1000000ull));
    return placed && c->after_us - c->before_us < a0 - b0;
}

/* Where change `c` really happened: closer steps while it is wide (a
 * search of weeks steps by half an hour), then every keyframe. One across
 * a gap of the recording stays as it is: it happened in there. */
static void refine(const job_t *j, int stream, const lost_sample_t *ref, lost_cand_t *c, lost_sample_t *smp)
{
    if (c->gap) return;
    while (c->after_us - c->before_us > LOST_CLOSE_US && !g_cancel) {
        uint64_t step = (c->after_us - c->before_us) / 30;
        if (step < LOST_STEP_MIN_US) step = LOST_STEP_MIN_US;
        if (!refine_pass(j, stream, ref, c, smp, step)) return;
    }
    if (!g_cancel) refine_pass(j, stream, ref, c, smp, 0);
}

static void *job_main(void *arg)
{
    vg_thread_name("lost");
    job_t *j = arg;
    lost_sample_t *ref = malloc(sizeof *ref), *smp = malloc(sizeof *smp);
    lost_scan_t *sc = NULL;
    char err[160] = "";
    if (!ref || !smp) {
        finish(LOST_FAILED, "out of memory");
        goto out;
    }
    /* the reference, on the stream the search takes */
    set_phase("reference");
    int stream = j->r.stream;
    uint64_t key = 0, within = 10ull * 1000000ull;
    unsigned w = 0, h = 0;
    int rc = 1;
    if (stream != 0) {
        rc = j->fn(j->r.cam1, 1, j->r.at_us, within, &j->r.box, ref, &key, &w, &h, &j->shrink, err, sizeof err);
        if (rc == 0) count_decode();
        if (rc == 0 && stream < 0 && (j->r.box.w * w < LOST_SUB_MIN_W || j->r.box.h * h < LOST_SUB_MIN_H)) rc = 1;
        if (rc == 0) stream = 1;
    }
    if (rc != 0 && j->r.stream != 1) {
        j->shrink = 0;
        rc = j->fn(j->r.cam1, 0, j->r.at_us, within, &j->r.box, ref, &key, &w, &h, &j->shrink, err, sizeof err);
        if (rc == 0) count_decode();
        stream = 0;
    }
    if (rc != 0) {
        finish(LOST_FAILED, rc > 0 ? "nothing recorded at the picture drawn on" : err);
        goto out;
    }
    pthread_mutex_lock(&g_mu);
    g_st.stream = stream;
    g_st.pic_w = w;
    g_st.pic_h = h;
    pthread_mutex_unlock(&g_mu);
    vg_log("lost: camera %d, %s stream %ux%u, %llu s from %llu, a keyframe every %llu s", j->r.cam1,
           stream ? "sub" : "main", w, h, (unsigned long long)((j->r.to_us - j->r.from_us) / 1000000ull),
           (unsigned long long)(j->r.from_us / 1000000ull), (unsigned long long)(j->r.step_us / 1000000ull));
    sc = lost_scan_new(ref, NULL);
    if (!sc) {
        finish(LOST_FAILED, "out of memory");
        goto out;
    }

    /* the stretch, a keyframe a step */
    set_phase("scan");
    uint64_t last_key = 0;
    int have_last = 0, i = 0, failed = 0, tried = 0;
    for (uint64_t t = j->r.from_us; t < j->r.to_us && !g_cancel; t += j->r.step_us, ++i) {
        rc = j->fn(j->r.cam1, stream, t, j->r.step_us, &j->r.box, smp, &key, &w, &h, &j->shrink, err, sizeof err);
        ++tried;
        if (rc < 0) {
            /* a keyframe that will not decode is a gap; a decoder that
             * will not decode any is no search */
            if (++failed == 1) vg_log("lost: %s at %llu; taken as nothing recorded", err, (unsigned long long)(t / 1000000ull));
            if (tried >= 16 && failed * 2 > tried) {
                publish(sc);
                finish(LOST_FAILED, err);
                goto out;
            }
            rc = 1;
        }
        if (rc == 0) count_decode();
        float score = 0;
        if (rc > 0) trace(t, lost_scan_feed(sc, t, NULL, NULL), 0, 0);
        else if (!have_last || key > last_key) {
            trace(key, lost_scan_feed(sc, key, smp, &score), score, smp->mono);
            last_key = key;
            have_last = 1;
        }
        pthread_mutex_lock(&g_mu);
        g_st.done = i + 1;
        pthread_mutex_unlock(&g_mu);
        if (i % 16 == 15) publish(sc);
    }
    publish(sc);

    {
        /* no picture in it is no answer, least of all "nothing changed" */
        int samples = 0;
        lost_scan_counts(sc, &samples, NULL, NULL);
        if (!samples && !g_cancel) {
            finish(LOST_FAILED, failed ? err : "nothing recorded in that time");
            goto out;
        }
    }

    /* each change placed to its keyframe */
    if (!g_cancel) {
        set_phase("refine");
        lost_cand_t c[LOST_CAND_MAX];
        int n = lost_scan_result(sc, c, LOST_CAND_MAX);
        for (int k = 0, done = 0; k < n && done < LOST_REFINE_MAX && !g_cancel; ++k) {
            if (c[k].kind != LOST_GONE && c[k].kind != LOST_BACK) continue;
            refine(j, stream, lost_scan_ref_of(sc, k), &c[k], smp);
            ++done;
            pthread_mutex_lock(&g_mu);
            g_st.cand[k] = c[k];
            pthread_mutex_unlock(&g_mu);
        }
    }
    finish(g_cancel ? LOST_CANCELLED : LOST_DONE, NULL);
    {
        lost_status_t *st = malloc(sizeof *st);
        if (st) {
            lost_job_status(st);
            vg_log("lost: camera %d %s: %d changes, %d keyframes decoded, %d gaps, %d day/night switches, %lld ms",
                   j->r.cam1, lost_state_name(st->state), st->n_cand, st->decoded, st->gaps, st->switches,
                   st->elapsed_ms);
            free(st);
        }
    }
out:
    lost_scan_free(sc);
    free(ref);
    free(smp);
    free(j);
    return NULL;
}

static int start(const lost_req_t *r, char *err, size_t cap);

int lost_job_start(const lost_req_t *r, char *err, size_t cap)
{
    pthread_mutex_lock(&g_start_mu);
    int rc = start(r, err, cap);
    pthread_mutex_unlock(&g_start_mu);
    return rc;
}

static int start(const lost_req_t *r, char *err, size_t cap)
{
    lost_req_t q = *r;
    if (!q.step_us) q.step_us = 60ull * 1000000ull;
    if (q.cam1 < 1 || q.box.w <= 0 || q.box.h <= 0 || q.box.x < 0 || q.box.y < 0 || q.box.x + q.box.w > 1.001f ||
        q.box.y + q.box.h > 1.001f) {
        snprintf(err, cap, "camera and a box inside the picture needed");
        return -1;
    }
    if (q.to_us <= q.from_us || q.to_us - q.from_us > LOST_RANGE_MAX_US) {
        snprintf(err, cap, "from before to, at most 31 days");
        return -1;
    }
    if (q.step_us < LOST_STEP_MIN_US) {
        snprintf(err, cap, "step: at least 2 s");
        return -1;
    }
    if (q.stream < -1 || q.stream > 1) {
        snprintf(err, cap, "stream: main, sub or auto");
        return -1;
    }
    pthread_mutex_lock(&g_mu);
    if (!g_sampler) {
        pthread_mutex_unlock(&g_mu);
        snprintf(err, cap, "this build cannot decode recordings");
        return -1;
    }
    if (g_st.state == LOST_RUNNING) {
        pthread_mutex_unlock(&g_mu);
        snprintf(err, cap, "a search runs already");
        return -1;
    }
    job_t *j = malloc(sizeof *j);
    if (!j) {
        pthread_mutex_unlock(&g_mu);
        snprintf(err, cap, "out of memory");
        return -1;
    }
    j->r = q;
    j->fn = g_sampler;
    j->shrink = 0;
    /* the one before ended: its thread is gone or going */
    if (g_thread_on) {
        pthread_t t = g_thread;
        g_thread_on = 0;
        pthread_mutex_unlock(&g_mu);
        pthread_join(t, NULL);
        pthread_mutex_lock(&g_mu);
    }
    memset(&g_st, 0, sizeof g_st);
    g_n_trace = 0;
    g_st.state = LOST_RUNNING;
    g_st.phase = "reference";
    g_st.req = q;
    g_st.stream = -1;
    g_st.total = (int)((q.to_us - q.from_us + q.step_us - 1) / q.step_us);
    g_cancel = 0;
    clock_gettime(CLOCK_MONOTONIC, &g_t0);
    if (pthread_create(&g_thread, NULL, job_main, j) != 0) {
        g_st.state = LOST_FAILED;
        snprintf(g_st.err, sizeof g_st.err, "cannot start its thread");
        pthread_mutex_unlock(&g_mu);
        free(j);
        snprintf(err, cap, "cannot start its thread");
        return -1;
    }
    g_thread_on = 1;
    pthread_mutex_unlock(&g_mu);
    return 0;
}

void lost_job_cancel(void) { g_cancel = 1; }

void lost_job_stop(void)
{
    g_cancel = 1;
    pthread_mutex_lock(&g_mu);
    int on = g_thread_on;
    pthread_t t = g_thread;
    g_thread_on = 0;
    pthread_mutex_unlock(&g_mu);
    if (on) pthread_join(t, NULL);
}

void lost_job_status(lost_status_t *st)
{
    pthread_mutex_lock(&g_mu);
    *st = g_st;
    if (st->state == LOST_RUNNING) st->elapsed_ms = ms_since(&g_t0);
    if (!st->phase) st->phase = "";
    pthread_mutex_unlock(&g_mu);
}
