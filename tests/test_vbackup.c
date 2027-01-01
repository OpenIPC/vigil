/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_vbackup.c — the video backup jobs (src/core/bak_jobs.h) against a made-up
 * store (bak_fake.h), writing into a temporary directory: planning,
 * gaps, events, the vfat split, a format change, names, cancel, the
 * rate, holding back for recording, a full destination, the queue. */
#define _DEFAULT_SOURCE
#include <dirent.h>
#include <limits.h>
#include <math.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "bak_jobs.h"
#include "bak_fake.h"

static int g_fail, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

#define S(x)  ((uint64_t)(x) * 1000000ull)
#define T0    1795874400ull                     /* 2026-11-28 14:00:00 UTC */
#define AT(m) S(T0 + (uint64_t)(m) * 60)        /* T0 + m minutes */

static char       g_dir[256];
static bak_fake_t g_f;

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void nap(unsigned ms)
{
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000 };
    nanosleep(&ts, NULL);
}

/* Wait for job `id` to end (or `ms`); its state. */
static int wait_job(unsigned id, unsigned ms, bak_job_t *j)
{
    uint64_t until = mono_ms() + ms;
    do {
        if (bak_job(id, j, NULL, 0, 0, NULL) < 0) return -1;
        if (j->state >= BAK_DONE) return j->state;
        nap(10);
    } while (mono_ms() < until);
    return j->state;
}

static void clean(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    char p[600];
    while ((e = readdir(d)))
        if (e->d_name[0] != '.') {
            snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
            unlink(p);
        }
    closedir(d);
}

static int count_files(const char *dir, const char *suffix)
{
    DIR *d = opendir(dir);
    if (!d) return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        size_t l = strlen(e->d_name), sl = strlen(suffix);
        if (e->d_name[0] != '.' && l >= sl && !strcmp(e->d_name + l - sl, suffix)) ++n;
    }
    closedir(d);
    return n;
}

static long long fsize(const char *dir, const char *name)
{
    char p[600];
    struct stat st;
    snprintf(p, sizeof p, "%s/%s", dir, name);
    return stat(p, &st) == 0 ? (long long)st.st_size : -1;
}

static void req_init(bak_req_t *r)
{
    memset(r, 0, sizeof *r);
    snprintf(r->dir, sizeof r->dir, "%.200s/out", g_dir);
    snprintf(r->dest, sizeof r->dest, "sdb1");
    snprintf(r->label, sizeof r->label, "test stick");
    r->rate = 1u << 30;
    snprintf(r->names[0], sizeof r->names[0], "Gate 1");
    snprintf(r->names[1], sizeof r->names[1], "Yard/East");
}

static void add(bak_req_t *r, int cam, int stream, uint64_t from, uint64_t to)
{
    r->items[r->n++] = (bak_item_t){ cam, stream, from, to };
}

/* Run `r` to its end; the job and its files. */
static int run_req(const bak_req_t *r, bak_job_t *j, bak_file_t *files, int max, int *nf)
{
    char err[200] = "";
    int id = bak_submit(r, err, sizeof err);
    CHECK(id > 0, "submit: %s", err);
    if (id <= 0) return -1;
    int st = wait_job((unsigned)id, 20000, j);
    bak_job((unsigned)id, j, files, 0, max, nf);
    return st;
}

static void fake_reset(void)
{
    memset(&g_f, 0, sizeof g_f);
    /* CAM1 main: 14:00-14:10, a gap, 14:20-14:30 at 100 kB/s.
     * CAM2 main: 14:00-14:30 at 50 kB/s; sub at 10 kB/s. */
    g_f.cam[1][0].n = 2;
    g_f.cam[1][0].s[0] = (bak_span_t){ AT(0), AT(10), 0 };
    g_f.cam[1][0].s[1] = (bak_span_t){ AT(20), AT(30), 0 };
    g_f.cam[1][0].rate = 100000;
    g_f.cam[2][0].n = 1;
    g_f.cam[2][0].s[0] = (bak_span_t){ AT(0), AT(30), 0 };
    g_f.cam[2][0].rate = 50000;
    g_f.cam[2][1] = g_f.cam[2][0];
    g_f.cam[2][1].rate = 10000;
    bak_src_t src = bak_fake_src(&g_f);
    bak_set_source(&src);
    char out[300];
    snprintf(out, sizeof out, "%s/out", g_dir);
    clean(out);
}

static void test_names(void)
{
    char n[128];
    bak_file_name(3, "Gate 1", 0, AT(0), AT(15), n, sizeof n);
    CHECK(!strcmp(n, "CAM3_Gate-1_20261128-140000-141500.mp4"), "name: %s", n);
    bak_file_name(12, "", 1, AT(0), AT(15), n, sizeof n);
    CHECK(!strcmp(n, "CAM12_20261128-140000-141500_sub.mp4"), "no name, sub: %s", n);
    bak_file_name(1, "  Yard / East: \"door\"  ", 0, AT(0), AT(15), n, sizeof n);
    CHECK(!strcmp(n, "CAM1_Yard-East-door_20261128-140000-141500.mp4"), "vfat-safe: %s", n);
    bak_file_name(1, "x", 0, AT(9 * 60 + 50), AT(10 * 60 + 20), n, sizeof n);
    CHECK(!strcmp(n, "CAM1_x_20261128-235000-20261129-002000.mp4"), "past midnight: %s", n);
    CHECK(bak_gaps_parse("split") == BAK_GAPS_SPLIT && bak_gaps_parse("") == BAK_GAPS_KEEP &&
          bak_gaps_parse("x") < 0 && bak_layout_parse("faststart") == BAK_LAYOUT_FASTSTART &&
          bak_layout_parse("frag") == BAK_LAYOUT_FRAG, "parse");
    CHECK(bak_event_bit("motion") == 2 && bak_event_bit("disk") == 1u << 11 && bak_event_bit("other") == 1u << 10 &&
          !bak_event_bit("x"), "event bits: the store's types");
}

static void test_search(void)
{
    fake_reset();
    bak_query_t q = { 3, 0, AT(5), AT(25), 0, 5, 10 };
    bak_row_t *r;
    int n = bak_search(&q, &r);
    CHECK(n == 3, "rows: %d", n);
    if (n == 3) {
        CHECK(r[0].cam == 1 && r[0].from_us == AT(5) && r[0].to_us == AT(10) && r[0].bytes == 300 * 100000ull,
              "cam1 first span clamped: %llu", (unsigned long long)r[0].bytes);
        CHECK(r[1].cam == 1 && r[1].from_us == AT(20) && r[1].to_us == AT(25), "cam1 second span");
        CHECK(r[2].cam == 2 && r[2].from_us == AT(5) && r[2].to_us == AT(25) && r[2].bytes == 1200 * 50000ull,
              "cam2");
    }
    free(r);
    /* Events: two close together merge, one in the gap has no video, one far. */
    g_f.n_ev = 4;
    g_f.ev[0].cam = 2, g_f.ev[0].e = (bak_event_t){ AT(10), 2000, 1 };
    g_f.ev[1].cam = 2, g_f.ev[1].e = (bak_event_t){ AT(10) + S(8), 1000, 2 };
    g_f.ev[2].cam = 1, g_f.ev[2].e = (bak_event_t){ AT(15), 1000, 1 };
    g_f.ev[3].cam = 2, g_f.ev[3].e = (bak_event_t){ AT(20), 1000, 4 };
    q = (bak_query_t){ 3, 0, AT(0), AT(30), (1u << 1) | (1u << 2), 5, 10 };
    n = bak_search(&q, &r);
    CHECK(n == 1, "motion and human: %d", n);
    if (n == 1)
        CHECK(r[0].cam == 2 && r[0].from_us == AT(10) - S(5) && r[0].to_us == AT(10) + S(8 + 1 + 10) &&
              r[0].events == ((1u << 1) | (1u << 2)), "merged window %llu..%llu",
              (unsigned long long)(r[0].from_us / 1000000), (unsigned long long)(r[0].to_us / 1000000));
    free(r);
    q.events = 0xfffe;
    n = bak_search(&q, &r);
    CHECK(n == 2, "any type: %d (the one in the gap has no video)", n);
    free(r);
    /* One window over two recordings: each has its own events only. */
    g_f.n_ev = 3;
    g_f.ev[0].cam = 1, g_f.ev[0].e = (bak_event_t){ AT(10) - S(10), 1000, 1 };
    g_f.ev[1].cam = 1, g_f.ev[1].e = (bak_event_t){ AT(10) - S(2), 602000, 7 };
    g_f.ev[2].cam = 1, g_f.ev[2].e = (bak_event_t){ AT(20) + S(5), 1000, 2 };
    n = bak_search(&q, &r);
    CHECK(n == 2 && r[0].events == ((1u << 1) | (1u << 7)) && r[1].events == ((1u << 2) | (1u << 7)),
          "a row's events are those in it (%d: %x, %x)", n, n > 0 ? r[0].events : 0, n > 1 ? r[1].events : 0);
    free(r);
    uint32_t days;
    CHECK(bak_days(3, 0, 2026, 11, &days) == 0 && days == 1u << 27, "days: %x", days);
}

static void test_jobs(void)
{
    bak_req_t *r = malloc(sizeof *r);
    bak_file_t f[64];
    bak_job_t j;
    int nf;
    char out[300];
    snprintf(out, sizeof out, "%s/out", g_dir);

    /* Gaps kept: one file per camera, the gap inside. */
    fake_reset();
    req_init(r);
    add(r, 1, 0, AT(0), AT(30));
    add(r, 2, 0, AT(0), AT(30));
    int st = run_req(r, &j, f, 64, &nf);
    CHECK(st == BAK_DONE && j.n_files == 2 && j.files_done == 2, "keep: %s %d files: %s", bak_state_name(st),
          j.n_files, j.msg);
    CHECK(nf == 2 && !strcmp(f[0].name, "CAM1_Gate-1_20261128-140000-143000.mp4") &&
          !strcmp(f[1].name, "CAM2_Yard-East_20261128-140000-143000.mp4"), "names: %s %s", f[0].name, f[1].name);
    CHECK(fsize(out, f[0].name) == 1200 * 100000ll && fsize(out, f[1].name) == 1800 * 50000ll, "sizes");
    CHECK(j.done_bytes == j.total_bytes && j.total_bytes == 1200 * 100000ull + 1800 * 50000ull, "totals %llu/%llu",
          (unsigned long long)j.done_bytes, (unsigned long long)j.total_bytes);
    CHECK(count_files(out, ".part") == 0, "no .part left");

    /* Again: the names are taken, so _2. */
    st = run_req(r, &j, f, 64, &nf);
    CHECK(st == BAK_DONE && nf == 2 && !strcmp(f[0].name, "CAM1_Gate-1_20261128-140000-143000_2.mp4"),
          "taken: %s", nf ? f[0].name : "");

    /* One file per span. */
    fake_reset();
    req_init(r);
    r->gaps = BAK_GAPS_SPLIT;
    add(r, 1, 0, AT(0), AT(30));
    st = run_req(r, &j, f, 64, &nf);
    CHECK(st == BAK_DONE && nf == 2 && !strcmp(f[0].name, "CAM1_Gate-1_20261128-140000-141000.mp4") &&
          !strcmp(f[1].name, "CAM1_Gate-1_20261128-142000-143000.mp4"), "split: %d %s", nf, nf ? f[0].name : "");

    /* The UI's choice: two spans selected of three, continuous recording
     * between the windows: not one file. */
    fake_reset();
    req_init(r);
    add(r, 2, 0, AT(0), AT(5));
    add(r, 2, 0, AT(25), AT(30));
    add(r, 1, 0, AT(0), AT(10));
    add(r, 1, 0, AT(20), AT(30));
    st = run_req(r, &j, f, 64, &nf);
    CHECK(st == BAK_DONE && nf == 3, "selected spans: %d files", nf);
    if (nf == 3)
        CHECK(f[0].cam == 1 && f[0].from_us == AT(0) && f[0].to_us == AT(30) && f[1].cam == 2 &&
              f[1].to_us == AT(5) && f[2].from_us == AT(25), "cam1's two spans one file (nothing between), cam2's two");

    /* Events only. */
    fake_reset();
    g_f.n_ev = 2;
    g_f.ev[0].cam = 2, g_f.ev[0].e = (bak_event_t){ AT(10), 2000, 1 };
    g_f.ev[1].cam = 2, g_f.ev[1].e = (bak_event_t){ AT(20), 2000, 1 };
    req_init(r);
    r->events = 1u << 1;
    r->pre_s = 5;
    r->post_s = 10;
    add(r, 2, 0, AT(0), AT(30));
    st = run_req(r, &j, f, 64, &nf);
    CHECK(st == BAK_DONE && nf == 2 && fsize(out, f[0].name) == 17 * 50000ll, "events: %d files, %lld", nf,
          nf ? fsize(out, f[0].name) : 0);

    /* vfat: under split_bytes, cut at fragments, times continuous. */
    fake_reset();
    req_init(r);
    r->split_bytes = 25000000;          /* CAM1: 120 MB in 20 min */
    add(r, 1, 0, AT(0), AT(30));
    add(r, 2, 1, AT(0), AT(30));        /* the sub-stream: 18 MB, one file */
    st = run_req(r, &j, f, 64, &nf);
    CHECK(st == BAK_DONE && nf == 6, "vfat split: %s, %d files: %s", bak_state_name(st), nf, j.msg);
    int ok = 1;
    uint64_t sum = 0;
    for (int i = 0; i < nf; ++i) {
        long long sz = fsize(out, f[i].name);
        ok &= sz > 0 && (uint64_t)sz <= r->split_bytes && f[i].state == BAK_F_DONE;
        if (f[i].cam == 1) sum += (uint64_t)sz;
        if (i && f[i].cam == 1 && f[i - 1].cam == 1) ok &= f[i].from_us == f[i - 1].to_us;
    }
    CHECK(ok && sum == 1200 * 100000ull, "parts under the limit, continuous, all of it (%llu)",
          (unsigned long long)sum);
    CHECK(nf == 6 && !strcmp(f[5].name, "CAM2_Yard-East_20261128-140000-143000_sub.mp4"), "sub: %s",
          nf == 6 ? f[5].name : "");

    /* A format change: the export stops, the rest another file. */
    fake_reset();
    g_f.cam[2][0].format_at = AT(12);
    req_init(r);
    add(r, 2, 0, AT(0), AT(30));
    st = run_req(r, &j, f, 64, &nf);
    CHECK(st == BAK_DONE && nf == 2 && f[0].to_us == AT(12) && f[1].from_us == AT(12) &&
          !strcmp(f[0].name, "CAM2_Yard-East_20261128-140000-141200.mp4"), "format change: %d", nf);

    /* A camera whose export fails: the others are written. */
    fake_reset();
    g_f.fail_cam = 1;
    req_init(r);
    add(r, 1, 0, AT(0), AT(30));
    add(r, 2, 0, AT(0), AT(30));
    st = run_req(r, &j, f, 64, &nf);
    CHECK(st == BAK_DONE && j.files_done == 1 && j.files_failed == 1 && strstr(j.msg, "could not be read"),
          "one failed: %s %s", bak_state_name(st), j.msg);

    /* Faststart the store cannot make yet. */
    fake_reset();
    g_f.no_faststart = 1;
    req_init(r);
    r->layout = BAK_LAYOUT_FASTSTART;
    add(r, 2, 0, AT(0), AT(30));
    st = run_req(r, &j, f, 64, &nf);
    CHECK(st == BAK_FAILED && strstr(j.msg, "faststart") && count_files(out, ".part") == 0, "faststart: %s",
          j.msg);

    /* Nothing there. */
    fake_reset();
    req_init(r);
    add(r, 1, 0, AT(11), AT(19));
    st = run_req(r, &j, f, 64, &nf);
    CHECK(st == BAK_FAILED && strstr(j.msg, "no recordings"), "empty range: %s", j.msg);
    free(r);
}

static long long g_avail = -1;
static long long fake_avail(const char *dir, void *u) { (void)dir; (void)u; return g_avail; }
static long g_full_after = -1;          /* write(2) fails with ENOSPC after this many bytes */
static long fake_write(int fd, const void *b, size_t n, void *u)
{
    (void)u;
    if (g_full_after >= 0) {
        if (g_full_after == 0) {
            errno = ENOSPC;
            return -1;
        }
        if ((long)n > g_full_after) n = (size_t)g_full_after;
        g_full_after -= (long)n;
    }
    return (long)write(fd, b, n);
}
static int g_pace_n;                    /* hold back this many times */
static int g_paced;
static unsigned fake_pace(void *u)
{
    (void)u;
    if (g_pace_n > 0) {
        --g_pace_n;
        ++g_paced;
        return 50;
    }
    return 0;
}

/* A time-lapse: a file a range, its own name, the export asked for one. */
static void test_lapse(void)
{
    memset(&g_f, 0, sizeof g_f);
    g_f.cam[1][0].n = 1;
    g_f.cam[1][0].rate = 1000;
    g_f.cam[1][0].s[0] = (bak_span_t){ .from_us = AT(0), .to_us = AT(60) };
    bak_req_t r = { .n = 1, .lapse_s = 60, .day_a = 480, .day_b = 1080, .split_bytes = 1u << 30 };
    r.items[0] = (bak_item_t){ 1, 0, AT(0), AT(60) };
    snprintf(r.dir, sizeof r.dir, "%s", g_dir);
    snprintf(r.names[0], sizeof r.names[0], "Gate");
    char err[160] = "";
    bak_job_t j;
    int id = bak_submit(&r, err, sizeof err);
    CHECK(id > 0 && wait_job((unsigned)id, 5000, &j) == BAK_DONE, "a time-lapse job: %s", err);
    bak_file_t f[4];
    int n = 0;
    CHECK(bak_job((unsigned)id, &j, f, 0, 4, &n) == 0 && n == 1 && strstr(f[0].name, "CAM1_Gate_") &&
          strstr(f[0].name, "_timelapse.mp4"), "its one file (%d, %s)", n, n ? f[0].name : "");
    CHECK(fabs(g_f.last.lapse - 60) < 0.01 && g_f.last.day_a == 480 && g_f.last.day_b == 1080 && g_f.last.max_bytes == 1u << 30,
          "the export was for a time-lapse, 60 times faster (%.2f)", g_f.last.lapse);
    /* Nothing recorded then: the job fails and says so. */
    r.items[0].from_us = AT(100);
    r.items[0].to_us = AT(160);
    id = bak_submit(&r, err, sizeof err);
    CHECK(id > 0 && wait_job((unsigned)id, 5000, &j) == BAK_FAILED && strstr(j.msg, "nothing recorded"), "nothing then: %s", j.msg);
    /* One of two ranges cannot be made: no backup that says done without it. */
    r.n = 2;
    r.items[0] = (bak_item_t){ 1, 0, AT(0), AT(60) };
    r.items[1] = (bak_item_t){ 2, 0, AT(0), AT(60) };
    g_f.cam[2][0] = g_f.cam[1][0];
    g_f.lapse_bad = 2;
    id = bak_submit(&r, err, sizeof err);
    CHECK(id > 0 && wait_job((unsigned)id, 5000, &j) == BAK_FAILED && strstr(j.msg, "CAM2: too long"), "one cannot be made: %s", j.msg);
    g_f.lapse_bad = 0;
    r.lapse_s = -1;
    CHECK(bak_submit(&r, err, sizeof err) < 0, "a length of -1 is no copy: %s", err);
    bak_lapse_t l;
    bak_export_t x = { .cam = 1, .from_us = AT(0), .to_us = AT(60), .lapse = 100 };
    CHECK(bak_lapse(&x, 0, &l, err, sizeof err) == 0 && fabs(l.length_s - 36) < 0.1, "what it would be: %.1f s", l.length_s);
}

static void test_limits(void)
{
    bak_req_t *r = malloc(sizeof *r);
    bak_file_t f[16];
    bak_job_t j;
    int nf;
    char out[300], err[200];
    snprintf(out, sizeof out, "%s/out", g_dir);

    /* Too little room: refused before writing. */
    fake_reset();
    req_init(r);
    add(r, 1, 0, AT(0), AT(30));
    g_avail = 1000000;
    int st = run_req(r, &j, f, 16, &nf);
    CHECK(st == BAK_FAILED && strstr(j.msg, "needs 120.0 MB, test stick has 1.0 MB free") &&
          count_files(out, ".mp4") == 0, "no room: %s", j.msg);
    g_avail = -1;

    /* Full while writing: the file goes, the job fails. */
    g_full_after = 5000000;
    st = run_req(r, &j, f, 16, &nf);
    CHECK(st == BAK_FAILED && strstr(j.msg, "the destination is full") && count_files(out, ".part") == 0 &&
          count_files(out, ".mp4") == 0, "full: %s", j.msg);
    g_full_after = -1;

    /* The rate: 3 MB at 2 MB/s takes over a second. */
    fake_reset();
    g_f.cam[3][0].n = 1;
    g_f.cam[3][0].s[0] = (bak_span_t){ AT(0), AT(1), 0 };
    g_f.cam[3][0].rate = 50000;         /* 3 MB in the minute */
    req_init(r);
    r->rate = 2000000;
    add(r, 3, 0, AT(0), AT(1));
    uint64_t t0 = mono_ms();
    st = run_req(r, &j, f, 16, &nf);
    uint64_t took = mono_ms() - t0;
    CHECK(st == BAK_DONE && took >= 1300 && took < 4000, "paced to the rate: %llu ms", (unsigned long long)took);

    /* Recording busy: held back, then on. */
    g_pace_n = 6;
    g_paced = 0;
    r->rate = 0;
    char id_err[200];
    int id = bak_submit(r, id_err, sizeof id_err);
    int seen_held = 0;
    for (int i = 0; i < 300; ++i) {
        bak_job((unsigned)id, &j, NULL, 0, 0, NULL);
        seen_held |= j.held;
        if (j.state >= BAK_DONE) break;
        nap(5);
    }
    CHECK(j.state == BAK_DONE && g_paced == 6 && seen_held, "held for recording: %d, seen %d", g_paced, seen_held);

    /* Cancel while writing: the finished file stays, the part goes. */
    fake_reset();
    g_f.piece_ms = 2;
    req_init(r);
    add(r, 1, 0, AT(0), AT(1));         /* 6 MB, quick */
    add(r, 2, 0, AT(0), AT(30));        /* 90 MB, ~3 s */
    id = bak_submit(r, err, sizeof err);
    for (int i = 0; i < 500; ++i) {
        bak_job((unsigned)id, &j, NULL, 0, 0, NULL);
        if (j.files_done == 1 && j.cur_bytes > 40000000) break;
        nap(5);
    }
    CHECK(j.state == BAK_RUNNING && j.cur == 1 && j.bps > 0, "running the second file at %u B/s", j.bps);
    CHECK(bak_busy(out) && bak_busy(g_dir) && !bak_busy("/elsewhere"), "busy under its directory");
    CHECK(bak_cancel((unsigned)id) == 0, "cancel");
    st = wait_job((unsigned)id, 3000, &j);
    CHECK(st == BAK_CANCELLED && j.files_done == 1 && count_files(out, ".mp4") == 1 &&
          count_files(out, ".part") == 0, "cancelled: %s, %d .mp4", j.msg, count_files(out, ".mp4"));
    CHECK(!bak_busy(out) && bak_cancel((unsigned)id) < 0, "not busy, not cancellable again");

    /* The queue: one at a time, in order; a queued one cancelled never runs. */
    fake_reset();
    g_f.piece_ms = 1;
    req_init(r);
    add(r, 2, 0, AT(0), AT(10));
    /* Counted before a is queued: its worker may export before the
     * next line runs (a loaded machine: "1"). */
    int ex = g_f.exports;
    int a = bak_submit(r, err, sizeof err), b = bak_submit(r, err, sizeof err), c = bak_submit(r, err, sizeof err);
    CHECK(a > 0 && b == a + 1 && c == b + 1, "ids %d %d %d", a, b, c);
    bak_job((unsigned)b, &j, NULL, 0, 0, NULL);
    CHECK(j.state == BAK_QUEUED, "b waits: %s", bak_state_name(j.state));
    CHECK(bak_cancel((unsigned)b) == 0, "cancel b");
    CHECK(wait_job((unsigned)a, 10000, &j) == BAK_DONE && wait_job((unsigned)c, 10000, &j) == BAK_DONE, "a, c done");
    CHECK(g_f.exports == ex + 2, "two exports, not three: %d", g_f.exports - ex);
    bak_job((unsigned)b, &j, NULL, 0, 0, NULL);
    CHECK(j.state == BAK_CANCELLED && !j.started, "b never ran");
    bak_job_t list[BAK_JOBS];
    int n = bak_jobs(list, BAK_JOBS);
    CHECK(n >= 3 && list[0].id == (unsigned)c && list[1].id == (unsigned)b, "newest first");
    CHECK(bak_forget((unsigned)b) == 0 && bak_job((unsigned)b, &j, NULL, 0, 0, NULL) < 0, "forgotten");

    /* Bad requests. */
    req_init(r);
    CHECK(bak_submit(r, err, sizeof err) < 0 && strstr(err, "nothing"), "empty: %s", err);
    add(r, BAK_CAMS + 1, 0, AT(0), AT(1));
    CHECK(bak_submit(r, err, sizeof err) < 0 && strstr(err, "camera"), "camera: %s", err);
    r->items[0] = (bak_item_t){ 1, 0, AT(2), AT(1) };
    CHECK(bak_submit(r, err, sizeof err) < 0 && strstr(err, "ends before"), "range: %s", err);
    r->items[0] = (bak_item_t){ 1, 0, AT(0), AT(1) };
    r->dir[0] = 0;
    CHECK(bak_submit(r, err, sizeof err) < 0 && strstr(err, "destination"), "dir: %s", err);
    req_init(r);
    add(r, 1, 0, AT(0), AT(1));
    bak_set_source(NULL);
    CHECK(bak_submit(r, err, sizeof err) < 0 && strstr(err, "no recordings"), "no source: %s", err);
    fake_reset();
    g_f.piece_ms = 50;
    int ids[BAK_QUEUE_MAX + 1], k = 0;
    for (; k <= BAK_QUEUE_MAX; ++k)
        if ((ids[k] = bak_submit(r, err, sizeof err)) < 0) break;
    CHECK(k == BAK_QUEUE_MAX && strstr(err, "too many"), "queue full after %d: %s", k, err);
    for (int i = 0; i < k; ++i) bak_cancel((unsigned)ids[i]);
    free(r);
}

/* What a job cannot finish whole: every name taken, more parts than a
 * job may have. It fails saying so; nothing earlier is replaced and no
 * file stands for more than it holds. */
/* A source that knows segments (record.block): touching ones are rows
 * and files of their own, with their kinds; two event windows inside one
 * stay that segment's. */
static void test_segments(void)
{
    bak_req_t *r = malloc(sizeof *r);
    bak_file_t f[8];
    bak_job_t j;
    int nf;
    fake_reset();
    g_f.cam[3][0].n = 3;
    g_f.cam[3][0].s[0] = (bak_span_t){ AT(0), AT(10), 0, AT(0), 0, 0 };
    g_f.cam[3][0].s[1] = (bak_span_t){ AT(10), AT(20), 0, AT(10), 1, 1u << 1 };
    g_f.cam[3][0].s[2] = (bak_span_t){ AT(20), AT(30), 0, AT(20), 0, 0 };
    g_f.cam[3][0].rate = 1000;
    bak_query_t q = { 1u << 2, 0, AT(5), AT(25), 0, 5, 10 };
    bak_row_t *rows;
    int n = bak_search(&q, &rows);
    CHECK(n == 3 && rows[0].from_us == AT(5) && rows[0].to_us == AT(10) && !rows[0].event && rows[1].event &&
              rows[1].events == 1u << 1 && rows[1].seg_us == AT(10) && rows[2].to_us == AT(25),
          "three segments, cut to the range, with their kinds: %d", n);
    free(rows);
    req_init(r);
    add(r, 3, 0, AT(0), AT(30));
    int st = run_req(r, &j, f, 8, &nf);
    CHECK(st == BAK_DONE && nf == 3 && !strcmp(f[0].name, "CAM3_20261128-140000-141000.mp4") &&
              !strcmp(f[1].name, "CAM3_20261128-141000-142000.mp4") && f[2].from_us == AT(20),
          "a file per segment: %d (%s)", nf, nf ? f[0].name : "");
    /* Events: two windows in the event segment with video between are two
     * files; none spans two segments. */
    g_f.n_ev = 2;
    g_f.ev[0].cam = 3, g_f.ev[0].e = (bak_event_t){ AT(12), 1000, 1 };
    g_f.ev[1].cam = 3, g_f.ev[1].e = (bak_event_t){ AT(19) + S(55), 1000, 1 };
    req_init(r);
    r->events = 1u << 1;
    r->pre_s = 5;
    r->post_s = 10;
    add(r, 3, 0, AT(0), AT(30));
    st = run_req(r, &j, f, 8, &nf);
    CHECK(st == BAK_DONE && nf == 3 && f[1].to_us == AT(20) && f[2].from_us == AT(20),
          "a window across two segments: a file in each (%d)", nf);
    free(r);
}

static void test_ends(void)
{
    bak_req_t *r = malloc(sizeof *r);
    bak_file_t f[8];
    bak_job_t j;
    int nf;
    char out[300], p[600];
    snprintf(out, sizeof out, "%s/out", g_dir);

    /* Its name and _2 ... _999 there already: the last is an earlier
     * backup, not a name to rename over. */
    fake_reset();
    mkdir(out, 0755);
    for (int k = 1; k < 1000; ++k) {
        if (k == 1) snprintf(p, sizeof p, "%s/CAM2_Yard-East_20261128-140000-143000.mp4", out);
        else snprintf(p, sizeof p, "%s/CAM2_Yard-East_20261128-140000-143000_%d.mp4", out, k);
        FILE *o = fopen(p, "w");
        if (o) {
            fputs("an earlier backup", o);
            fclose(o);
        }
    }
    req_init(r);
    add(r, 2, 0, AT(0), AT(30));
    int st = run_req(r, &j, f, 8, &nf);
    CHECK(st == BAK_FAILED && strstr(j.msg, "every name") && fsize(out, "CAM2_Yard-East_20261128-140000-143000_999.mp4") ==
          (long long)strlen("an earlier backup") && count_files(out, ".part") == 0,
          "every name taken: %s, %s", bak_state_name(st), j.msg);

    /* 4 s fragments of 400 bytes and a 400-byte limit: a file per
     * fragment. 4096 files, then the cut's remainder has no place: the
     * job fails, it does not end done without the rest. */
    fake_reset();
    g_f.cam[3][0].n = 1;
    g_f.cam[3][0].s[0] = (bak_span_t){ AT(0), AT(0) + S(4 * BAK_FILES_MAX + 8), 0 };
    g_f.cam[3][0].rate = 100;
    req_init(r);
    r->split_bytes = 400;
    add(r, 3, 0, AT(0), AT(0) + S(4 * BAK_FILES_MAX + 8));
    char err[200];
    int id = bak_submit(r, err, sizeof err);
    st = wait_job((unsigned)id, 120000, &j);
    CHECK(st == BAK_FAILED && strstr(j.msg, "more parts") && j.files_done == BAK_FILES_MAX - 1 &&
          count_files(out, ".mp4") == BAK_FILES_MAX - 1, "parts past the limit: %s, %d done: %s", bak_state_name(st),
          j.files_done, j.msg);

    /* The same, the last file whole but with a format change in it: what
     * was written is kept, the job fails naming what is missing. */
    fake_reset();
    g_f.cam[3][0].n = 1;
    g_f.cam[3][0].s[0] = (bak_span_t){ AT(0), AT(0) + S(4 * BAK_FILES_MAX), 0 };
    g_f.cam[3][0].rate = 100;
    g_f.cam[3][0].format_at = AT(0) + S(4 * BAK_FILES_MAX - 2);
    id = bak_submit(r, err, sizeof err);
    st = wait_job((unsigned)id, 120000, &j);
    CHECK(st == BAK_FAILED && strstr(j.msg, "format change") && j.files_done == BAK_FILES_MAX &&
          count_files(out, ".mp4") == BAK_FILES_MAX, "a format change past the limit: %s, %d done: %s",
          bak_state_name(st), j.files_done, j.msg);
    free(r);
}

int main(void)
{
    setenv("TZ", "UTC", 1);
    tzset();
    snprintf(g_dir, sizeof g_dir, "bak-test-XXXXXX");
    if (!mkdtemp(g_dir)) {
        perror("mkdtemp");
        return 1;
    }
    char abs[PATH_MAX];
    if (!realpath(g_dir, abs) || strlen(abs) >= sizeof g_dir - 8) return 1;
    snprintf(g_dir, sizeof g_dir, "%s", abs);
    bak_cfg_t cfg = { .src = bak_fake_src(&g_f), .pace = fake_pace, .avail = fake_avail, .write = fake_write };
    if (bak_start(&cfg) < 0) return 1;

    test_names();
    test_search();
    test_jobs();
    test_segments();
    test_lapse();
    test_limits();
    test_ends();

    bak_stop();
    char out[300];
    snprintf(out, sizeof out, "%s/out", g_dir);
    clean(out);
    rmdir(out);
    rmdir(g_dir);
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
