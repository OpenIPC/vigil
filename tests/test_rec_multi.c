/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_rec_multi.c — the recording store over several targets
 * (rec_store.h, docs/recording.md "Several targets"): two targets in one
 * group (balance, one ring), two groups, a redundant copy, a target taken
 * away mid-recording and coming back, the queries and an export across
 * targets, disks that follow their UUID when the devices are named anew,
 * record.path as the one target, and record_targets/record_groups as the
 * store takes them, a read-only target. The store's own threads run; the AUs carry a clock
 * of their own that runs faster than the wall's.
 *
 *   test_rec_multi DATA_DIR WORK_DIR
 */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "au_norm.h"
#include "config.h"
#include "hal_capture.h"
#include "models.h"
#include "rec_read.h"
#include "rec_store.h"
#include "schema.h"
#include "snap_where.h"
#include "test_fs.h"

/* The configuration's URL check links the capture source; it never runs. */
int  hal_cap_start(int in, int ch, hal_cap_cb cb, void *user) { (void)in; (void)ch; (void)cb; (void)user; return -1; }
void hal_cap_stop(int in) { (void)in; }
int  hal_cap_sub_start(int in, hal_cap_cb cb, void *user) { (void)in; (void)cb; (void)user; return -1; }
void hal_cap_sub_stop(int in) { (void)in; }
int  hal_cap_force_idr(int in, int sub) { (void)in; (void)sub; return -1; }
void hal_cap_status(int in, hal_cap_status_t *st) { (void)in; *st = (hal_cap_status_t){ 0 }; }

static int g_fail, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static const char *g_data;
static char g_work[400];

/* ---- the clip, its AUs padded to ~4 KiB ---------------------------------------- */

#define FRAME 40000ull
#define PAD   4000

typedef struct {
    int     n;
    uint8_t *au[512];
    size_t  len[512];
    int     key[512];
} clip_t;

static clip_t g_clip;

static void clip_load(const char *name)
{
    char path[600];
    snprintf(path, sizeof path, "%s/%s", g_data, name);
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "cannot open %s\n", path);
        exit(1);
    }
    fseek(f, 0, SEEK_END);
    size_t len = (size_t)ftell(f);
    rewind(f);
    uint8_t *buf = malloc(len);
    if (fread(buf, 1, len, f) != len) exit(1);
    fclose(f);
    size_t pos = 0, nl, start = 0;
    const uint8_t *nal;
    int vcl_seen = 0, key = 0;
    size_t prev_end = 0;
    for (;;) {
        nal = au_next_nal(buf, len, &pos, &nl);
        size_t sc = nal ? (size_t)(nal - buf) : len;
        if (nal) {
            while (sc > 0 && buf[sc - 1] == 0) --sc;
            if (sc > 0 && buf[sc - 1] == 1) --sc;
            while (sc > 0 && buf[sc - 1] == 0) --sc;
        }
        int type = nal ? nal[0] & 0x1F : 0, vcl = nal && type >= 1 && type <= 5;
        int first = vcl && (nal[1] & 0x80);
        if ((!nal || first || (!vcl && vcl_seen)) && vcl_seen) {
            size_t n = (nal ? sc : prev_end) - start;
            uint8_t *a = malloc(n + PAD + 8);
            memcpy(a, buf + start, n);
            /* filler (type 12), so chunks fill in seconds of video */
            a[n] = 0; a[n + 1] = 0; a[n + 2] = 1; a[n + 3] = 12;
            memset(a + n + 4, 0xFF, PAD);
            a[n + 4 + PAD] = 0x80;
            g_clip.au[g_clip.n] = a;
            g_clip.len[g_clip.n] = n + PAD + 5;
            g_clip.key[g_clip.n] = key;
            if (++g_clip.n == 512) break;
            start = nal ? sc : len;
            vcl_seen = key = 0;
        }
        if (!nal) break;
        if (vcl) {
            vcl_seen = 1;
            key |= type == 5;
        }
        prev_end = (size_t)(nal - buf) + nl;
    }
    free(buf);
}

/* ---- the clock and the feed ----------------------------------------------------- */

static uint64_t g_t;                    /* the AUs' clock, us */
static int g_frame;

static uint64_t wall_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000;
}

/* `secs` of video of each camera in `cams` (bit c: camera c, 0-based),
 * 25 fps, the writers caught up with every 2 s of it. */
static int g_sub;                       /* feed the sub-streams too */

static void feed(uint64_t cams, int secs)
{
    for (int i = 0; i < secs * 25; ++i, ++g_frame, g_t += FRAME) {
        int k = g_frame % g_clip.n;
        vg_au_t au = { .codec = VG_CODEC_H264, .data = g_clip.au[k], .len = g_clip.len[k], .pts_us = g_t,
                       .key = g_clip.key[k] };
        for (int c = 0; c < REC_CAMS; ++c)
            if (cams >> c & 1) {
                rec_store_put_at(c, 0, &au, g_t);
                if (g_sub) rec_store_put_at(c, 1, &au, g_t);
            }
        if (i % 50 == 49) {
            rec_store_sync();
            rec_store_sync();           /* what was handed to another target meanwhile */
        }
    }
    rec_store_sync();
    rec_store_sync();
}

/* ---- the store ------------------------------------------------------------------ */

static void rm_rf(const char *dir)
{
    fs_rm_rf(dir);
}

static void dir_of(const char *name, char *out, size_t cap) { snprintf(out, cap, "%s/%s", g_work, name); }

static rec_store_cfg_t base_cfg(void)
{
    rec_store_cfg_t c;
    memset(&c, 0, sizeof c);
    c.allow_rootfs = 1;
    c.pool.chunk_mb = 4;
    c.pool.pool_mb = 16;                /* 4 chunks a target */
    c.pool.fragment_s = 2;
    c.pool.flush_s = 1;
    c.pool.index_save_s = 300;
    snprintf(c.pool.owner, sizeof c.pool.owner, "test");
    snprintf(c.pool.host, sizeof c.pool.host, "testhost");
    c.check_s = 1;
    c.retry_s = 1;
    return c;
}

static void add_target(rec_store_cfg_t *c, const char *id, const char *path, const char *disk, int role, int group)
{
    rec_target_cfg_t *t = &c->targets[c->n_targets++];
    memset(t, 0, sizeof *t);
    snprintf(t->id, sizeof t->id, "%s", id);
    if (path) snprintf(t->path, sizeof t->path, "%s", path);
    if (disk) snprintf(t->disk, sizeof t->disk, "%s", disk);
    t->role = role;
    t->group = group;
}

static void add_group(rec_store_cfg_t *c, const char *name, uint32_t cams)
{
    rec_group_cfg_t *g = &c->groups[c->n_groups++];
    snprintf(g->name, sizeof g->name, "%s", name);
    g->cams = cams;
}

static int target(const char *id, rec_target_status_t *o)
{
    rec_target_status_t ts[REC_TARGETS];
    int n = rec_store_targets(ts, REC_TARGETS);
    for (int i = 0; i < n; ++i)
        if (!strcmp(ts[i].id, id)) {
            *o = ts[i];
            return 0;
        }
    memset(o, 0, sizeof *o);
    return -1;
}

static void sleep_ms(int ms)
{
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

/* Until every target named is ready with all its chunks made. */
static int wait_ready(const char *const *ids, int n, int secs)
{
    for (int k = 0; k < secs * 20; ++k) {
        int ok = 1;
        for (int i = 0; i < n; ++i) {
            rec_target_status_t t;
            ok &= target(ids[i], &t) == 0 && t.state == RP_READY && t.chunks && t.chunks == t.want;
        }
        if (ok) return 0;
        sleep_ms(50);
    }
    return -1;
}

static int wait_state(const char *id, rec_pstate_t want, int secs)
{
    for (int k = 0; k < secs * 20; ++k) {
        rec_target_status_t t;
        if (target(id, &t) == 0 && t.state == want) return 0;
        sleep_ms(50);
    }
    return -1;
}

/* The member pool of the view that is in `dir`. */
static rec_pool_t *pool_in(const char *dir)
{
    rec_pool_t *ms[16];
    int n = rec_pool_members(rec_store_pool(), ms, 16);
    for (int i = 0; i < n; ++i)
        if (!strcmp(ms[i]->dir, dir)) return ms[i];
    return NULL;
}

/* Chunks with video of camera `cam` (1-based; 0 any) in `p`, and their earliest start. */
static int chunks_of(rec_pool_t *p, int cam, uint64_t *oldest)
{
    int n = 0;
    if (oldest) *oldest = 0;
    if (!p) return 0;
    pthread_mutex_lock(&p->mu);
    for (uint32_t i = 0; i < p->n; ++i) {
        const rec_chunk_t *c = &p->tab[i];
        if ((c->state != RC_OPEN && c->state != RC_CLOSED) || !c->nfrag || (cam && c->cam != cam)) continue;
        ++n;
        if (oldest && (!*oldest || c->start_us < *oldest)) *oldest = c->start_us;
    }
    pthread_mutex_unlock(&p->mu);
    return n;
}

static int count_sink(void *user, const void *data, size_t len)
{
    (void)data;
    *(uint64_t *)user += len;
    return 0;
}

/* The fragments of camera `cam` over everything: in time order, without
 * a gap or an overlap from one to the next. `srcs` gets a bit per member
 * pool they come from. Returns how many, -1 on a fault. */
static int plan_check(int cam, uint64_t from, uint64_t to, unsigned *srcs, uint64_t *dur_ms, int *offline)
{
    rec_plan_t pl;
    *srcs = 0;
    *dur_ms = 0;
    if (rec_q_plan(rec_store_pool(), cam, 0, from, to, 0, 0, &pl) < 0) return -1;
    if (offline) *offline = pl.offline;
    int bad = 0;
    for (int i = 0; i < pl.n; ++i) {
        const rec_piece_t *x = &pl.p[i];
        *srcs |= 1u << x->src;
        *dur_ms += x->dur_ms;
        if (i) {
            const rec_piece_t *y = &pl.p[i - 1];
            int64_t end = (int64_t)(y->chunk_start_us / 1000 + y->t_ms + y->dur_ms),
                    st = (int64_t)(x->chunk_start_us / 1000 + x->t_ms);
            if (st < end - 50 || st > end + 500) {
                if (!bad) fprintf(stderr, "  piece %d: starts %lld ms after the one before ends\n", i, (long long)(st - end));
                bad = 1;
            }
        }
    }
    uint64_t bytes = 0;
    int rc = pl.n ? rec_q_send(rec_store_pool(), &pl, pl.first_tick, REC_GAPS_KEEP, 1, count_sink, &bytes) : 0;
    int n = bad || rc < 0 || (pl.n && bytes < pl.bytes) ? -1 : pl.n;
    rec_plan_free(&pl);
    return n;
}

static int span_count(int cam, uint64_t from, uint64_t to, rec_span_t *first)
{
    rec_span_t *sp = NULL;
    int n = rec_q_spans(rec_store_pool(), cam, 0, from, to, &sp);
    if (first && n > 0) *first = sp[0];
    free(sp);
    return n;
}

/* ---- the tests -------------------------------------------------------------------- */

/* Two targets, one group: new chunks go where most are free; when both
 * are full, the group's oldest chunk goes first, whichever holds it; a
 * camera's recording runs on across both. */
static void test_one_group(void)
{
    char a[450], b[450];
    dir_of("g1a", a, sizeof a);
    dir_of("g1b", b, sizeof b);
    rm_rf(a);
    rm_rf(b);
    rec_store_cfg_t c = base_cfg();
    add_target(&c, "a", a, NULL, REC_ROLE_RECORD, 0);
    add_target(&c, "b", b, NULL, REC_ROLE_RECORD, 0);
    rec_store_configure(&c);
    const char *ids[] = { "a", "b" };
    CHECK(wait_ready(ids, 2, 20) == 0, "one group: both targets ready");
    uint64_t t0 = g_t;
    feed(0x1, 100);                     /* one camera, ~4 chunks of ~27 s */
    rec_pool_t *pa = pool_in(a), *pb = pool_in(b);
    int na = chunks_of(pa, 0, NULL), nb = chunks_of(pb, 0, NULL);
    printf("one group: CAM1 alone for 100 s: %d chunks on a, %d on b\n", na, nb);
    CHECK(pa && pb && na >= 2 && nb >= 2 && abs(na - nb) <= 1, "balance: %d on a, %d on b", na, nb);
    feed(0x3, 140);                     /* two cameras, round the ring a few times */
    uint64_t oa, ob;
    na = chunks_of(pa, 0, &oa);
    nb = chunks_of(pb, 0, &ob);
    rec_target_status_t ta, tb;
    target("a", &ta);
    target("b", &tb);
    printf("one group: then both for 140 s, %u/%u used on a (oldest %+.1f s), %u/%u on b (%+.1f s)\n", na, ta.chunks,
           (double)(int64_t)(oa - t0) / 1e6, nb, tb.chunks, (double)(int64_t)(ob - t0) / 1e6);
    CHECK(na == (int)ta.chunks && nb == (int)tb.chunks, "ring: every chunk in use (%d, %d)", na, nb);
    /* One ring: neither target keeps video much older than the other's. */
    uint64_t chunk_us = 4ull << 20;     /* ~4 MiB at ~100 KiB/s: ~40 s; a chunk's span */
    chunk_us = chunk_us / (PAD + 2100) / 25 * 1000000;
    CHECK(oa > t0 && ob > t0 && (oa > ob ? oa - ob : ob - oa) <= 2 * chunk_us,
          "ring across both: oldest a %+.1f s, b %+.1f s", (double)(int64_t)(oa - t0) / 1e6,
          (double)(int64_t)(ob - t0) / 1e6);
    for (int cam = 1; cam <= 2; ++cam) {
        rec_span_t sp;
        int ns = span_count(cam, 0, UINT64_MAX, &sp);
        unsigned srcs;
        uint64_t dur;
        int np = plan_check(cam, 0, UINT64_MAX, &srcs, &dur, NULL);
        printf("one group: CAM%d %d span(s), %d fragments, %.1f s, from targets %#x\n", cam, ns, np, dur / 1e3, srcs);
        CHECK(ns == 1 && sp.to_us >= g_t - 2000000, "CAM%d: one span to the end (%d)", cam, ns);
        CHECK(np > 0 && (cam == 2 || __builtin_popcount(srcs) == 2), "CAM%d: one export across both targets (%d, %#x)",
              cam, np, srcs);
    }
    rec_store_shutdown();
}

/* A mounted target's own size changed live: lowered, its pool cut to it;
 * raised, grown; cleared, back to the common size. */
static int wait_chunks(const char *id, unsigned n, int secs)
{
    for (int k = 0; k < secs * 20; ++k) {
        rec_target_status_t t;
        if (target(id, &t) == 0 && t.state == RP_READY && t.chunks == n && t.want == n) return 0;
        sleep_ms(50);
    }
    return -1;
}

static void test_size(void)
{
    char a[450];
    dir_of("sz", a, sizeof a);
    rm_rf(a);
    rec_store_cfg_t c = base_cfg();
    add_group(&c, "one", 0x1);
    add_target(&c, "a", a, NULL, REC_ROLE_RECORD, 0);
    rec_store_configure(&c);
    const char *ids[] = { "a" };
    CHECK(wait_ready(ids, 1, 20) == 0, "size: a ready");
    feed(0x1, 30);
    rec_target_status_t t;
    target("a", &t);
    CHECK(t.chunks == 4 && t.limit_bytes == 0, "size: four chunks, no limit of its own (%u)", t.chunks);
    static const unsigned mb[] = { 8, 12, 0 }, want[] = { 2, 3, 4 };
    for (int k = 0; k < 3; ++k) {
        c.targets[0].size_mb = mb[k];
        rec_store_configure(&c);
        int ok = wait_chunks("a", want[k], 10) == 0;
        target("a", &t);
        CHECK(ok && t.limit_bytes == (uint64_t)mb[k] << 20, "size %u MiB while mounted: %u chunks (%u, want %u)", mb[k],
              want[k], t.chunks, t.want);
        feed(0x1, 10);
    }
    rec_store_shutdown();
    rm_rf(a);
}

/* Recording suspended onto two targets for a surface scan: the group
 * with another target carries on there, the one without does not record;
 * a hold for other disk work meanwhile leaves the suspension alone; resumed,
 * both record again. */
static void test_suspend(void)
{
    char a[450], b[450], c3[450];
    dir_of("spa", a, sizeof a);
    dir_of("spb", b, sizeof b);
    dir_of("spc", c3, sizeof c3);
    rm_rf(a);
    rm_rf(b);
    rm_rf(c3);
    rec_store_cfg_t c = base_cfg();
    add_group(&c, "one", 0x1);
    add_group(&c, "two", 0x2);
    add_target(&c, "a", a, NULL, REC_ROLE_RECORD, 0);
    add_target(&c, "b", b, NULL, REC_ROLE_RECORD, 0);
    add_target(&c, "c", c3, NULL, REC_ROLE_RECORD, 1);
    rec_store_configure(&c);
    const char *ids[] = { "a", "b", "c" };
    CHECK(wait_ready(ids, 3, 20) == 0, "suspend: three targets ready");
    feed(0x3, 10);
    rec_pool_t *pb = pool_in(b);
    int b1 = chunks_of(pb, 1, NULL);
    rec_target_status_t tc0;
    target("c", &tc0);
    const char *dirs[] = { a, c3 };
    CHECK(rec_store_suspend(dirs, 2, 5000) == 0, "suspended: a's and c's pools closed");
    CHECK(rec_store_suspended(a) && rec_store_suspended(c3) && !rec_store_suspended(b), "a and c suspended, b not");
    rec_target_status_t ta, tc;
    CHECK(wait_state("a", RP_WAITING, 5) == 0 && wait_state("c", RP_WAITING, 5) == 0 && target("a", &ta) == 0 &&
              !strcmp(ta.place, "paused for a scan") && !ta.fault,
          "shown paused for a scan, not a fault (%s)", ta.place);
    target("c", &tc);
    uint64_t dropped0 = 0;
    {
        rec_store_status_t *st = calloc(1, sizeof *st);
        rec_store_status(st);
        dropped0 = st->cam[1].dropped;
        free(st);
    }
    feed(0x3, 60);
    int b1n = chunks_of(pb, 1, NULL);
    CHECK(b1n > b1, "CAM1 carries on onto b (%d -> %d chunks)", b1, b1n);
    target("a", &ta);
    target("c", &tc);
    CHECK(!ta.writing && !tc.writing && tc.newest_us <= tc0.newest_us,
          "nothing written to a or c meanwhile: CAM2, whose group has no other target, not recorded");
    /* A format's hold of another disk, and its release, meanwhile. */
    rec_store_hold("/nonexistent-disk", 1000);
    rec_store_release();
    sleep_ms(1500);
    CHECK(rec_store_suspended(a) && wait_state("a", RP_WAITING, 2) == 0, "a hold's release leaves the suspension");
    rec_store_resume();
    CHECK(!rec_store_suspended(a) && !rec_store_suspended(c3), "resumed");
    CHECK(wait_ready(ids, 3, 20) == 0, "a and c ready again");
    feed(0x3, 30);
    CHECK(chunks_of(pool_in(c3), 2, NULL) >= 1, "CAM2 records onto c again");
    (void)dropped0;
    (void)tc;
    rec_store_shutdown();
}

/* A disk that does not keep up: its writes slow, the queue fills, the
 * streams drop to keyframes; the target says when and how many, and is
 * slow (the rec_slow alarm, alarm.c) until REC_SLOW_HOLD s pass without
 * a drop. */
static ssize_t slow_pwrite(int fd, const void *b, size_t n, off_t off)
{
    sleep_ms(20);
    return pwrite(fd, b, n, off);
}

static void test_slow(void)
{
    char a[600];
    snprintf(a, sizeof a, "%s/slow", g_work);
    rm_rf(a);
    rec_store_cfg_t c = base_cfg();
    add_group(&c, "one", 0x7);
    add_target(&c, "slowdisk", a, NULL, REC_ROLE_RECORD, 0);
    rec_store_configure(&c);
    const char *ids[] = { "slowdisk" };
    CHECK(wait_ready(ids, 1, 20) == 0, "slow: target ready");
    feed(0x7, 4);
    rec_target_status_t t0;
    target("slowdisk", &t0);
    CHECK(!t0.drop_last && !rec_target_slow(&t0, time(NULL)), "slow: nothing dropped yet, not slow");
    rec_pool_t *p = pool_in(a);
    CHECK(p != NULL, "slow: its pool");
    if (!p) return;
    p->io.pwrite = slow_pwrite;
    /* 3 cameras' 40 s handed over at once: far more than the queue holds */
    for (int i = 0; i < 40 * 25; ++i, ++g_frame, g_t += FRAME) {
        int k = g_frame % g_clip.n;
        vg_au_t au = { .codec = VG_CODEC_H264, .data = g_clip.au[k], .len = g_clip.len[k], .pts_us = g_t,
                       .key = g_clip.key[k] };
        for (int cam = 0; cam < 3; ++cam) rec_store_put_at(cam, 0, &au, g_t);
    }
    rec_target_status_t t1;
    target("slowdisk", &t1);
    time_t now = time(NULL);
    CHECK(t1.drop_last && t1.drop_last <= now && t1.drop_since <= t1.drop_last && t1.drop_run > 0 &&
              t1.dropped >= t1.drop_run,
          "slow: the target dropped %llu AUs since %+ld s", (unsigned long long)t1.drop_run,
          (long)(t1.drop_since - now));
    CHECK(rec_target_slow(&t1, now), "slow: not keeping up (the rec_slow alarm)");
    p->io.pwrite = NULL;
    rec_store_sync();
    CHECK(rec_target_slow(&t1, t1.drop_last + REC_SLOW_HOLD - 1) && !rec_target_slow(&t1, t1.drop_last + REC_SLOW_HOLD) &&
              !rec_target_slow(&t1, t1.drop_last - 60),
          "slow: on for %d s after the last drop, off after, off with the clock set back", REC_SLOW_HOLD);
    rec_store_shutdown();
    rm_rf(a);
}

/* Two groups, a camera each: each records only into its own. */
static void test_two_groups(void)
{
    char a[450], b[450];
    dir_of("g2a", a, sizeof a);
    dir_of("g2b", b, sizeof b);
    rm_rf(a);
    rm_rf(b);
    rec_store_cfg_t c = base_cfg();
    add_group(&c, "one", 0x1);
    add_group(&c, "two", 0x2);
    add_target(&c, "a", a, NULL, REC_ROLE_RECORD, 0);
    add_target(&c, "b", b, NULL, REC_ROLE_RECORD, 1);
    rec_store_configure(&c);
    const char *ids[] = { "a", "b" };
    CHECK(wait_ready(ids, 2, 20) == 0, "two groups: both targets ready");
    feed(0x3, 30);
    rec_pool_t *pa = pool_in(a), *pb = pool_in(b);
    int a1 = chunks_of(pa, 1, NULL), a2 = chunks_of(pa, 2, NULL), b1 = chunks_of(pb, 1, NULL),
        b2 = chunks_of(pb, 2, NULL);
    /* A camera in no group records in the first: group one has all but CAM2. */
    printf("two groups: a holds CAM1 %d, CAM2 %d; b holds CAM1 %d, CAM2 %d\n", a1, a2, b1, b2);
    CHECK(a1 >= 2 && !a2 && !b1 && b2 >= 2, "each camera in its own group");
    rec_group_status_t gs[REC_GROUPS];
    int ng = rec_store_groups(gs, REC_GROUPS);
    CHECK(ng == 2 && gs[0].cams == (((1ull << REC_CAMS) - 1) & ~2ull) && gs[1].cams == 0x2 && gs[0].targets == 0x1 && gs[1].targets == 0x2 &&
          gs[0].ready == 1, "groups' status: %d groups, cams %#llx %#llx, targets %#x %#x, ready %d", ng,
          (unsigned long long)gs[0].cams, (unsigned long long)gs[1].cams, gs[0].targets, gs[1].targets, gs[0].ready);
    rec_store_shutdown();
}

/* Chunks with video of camera `cam`'s `stream` in `p`. */
static int chunks_kind(rec_pool_t *p, int cam, int stream)
{
    int n = 0;
    if (!p) return 0;
    pthread_mutex_lock(&p->mu);
    for (uint32_t i = 0; i < p->n; ++i) {
        const rec_chunk_t *c = &p->tab[i];
        n += (c->state == RC_OPEN || c->state == RC_CLOSED) && c->nfrag && c->cam == cam && c->stream == stream;
    }
    pthread_mutex_unlock(&p->mu);
    return n;
}

/* A group per stream: CAM1's sub-stream in a group of its own, its main
 * stream and CAM2's both streams in the first; the snapshots of a
 * channel set to the second group beside its target, the others' where
 * they went before. */
static void test_stream_groups(void)
{
    char a[450], b[450], a_top[450], b_top[450];
    dir_of("sga", a_top, sizeof a_top);
    dir_of("sgb", b_top, sizeof b_top);
    rm_rf(a_top);
    rm_rf(b_top);
    mkdir(a_top, 0755);
    mkdir(b_top, 0755);
    snprintf(a, sizeof a, "%s/rec", a_top);
    snprintf(b, sizeof b, "%s/rec", b_top);
    rec_store_cfg_t c = base_cfg();
    add_group(&c, "one", 0x3);
    add_group(&c, "two", 0);
    c.groups[1].sub = 0x1;
    add_target(&c, "a", a, NULL, REC_ROLE_RECORD, 0);
    add_target(&c, "b", b, NULL, REC_ROLE_RECORD, 1);
    rec_store_configure(&c);
    const char *ids[] = { "a", "b" };
    CHECK(wait_ready(ids, 2, 20) == 0, "stream groups: both targets ready");
    g_sub = 1;
    feed(0x3, 30);
    g_sub = 0;
    rec_pool_t *pa = pool_in(a), *pb = pool_in(b);
    int a10 = chunks_kind(pa, 1, 0), a11 = chunks_kind(pa, 1, 1), a20 = chunks_kind(pa, 2, 0),
        a21 = chunks_kind(pa, 2, 1), b10 = chunks_kind(pb, 1, 0), b11 = chunks_kind(pb, 1, 1),
        b2 = chunks_of(pb, 2, NULL);
    printf("stream groups: a holds CAM1 %d+%d, CAM2 %d+%d; b holds CAM1 %d+%d, CAM2 %d\n", a10, a11, a20, a21, b10,
           b11, b2);
    CHECK(a10 && !a11 && a20 && a21 && !b10 && b11 && !b2,
          "CAM1's sub-stream alone in its own group, CAM2's sub-stream beside its main stream");
    rec_group_status_t gs[REC_GROUPS];
    int ng = rec_store_groups(gs, REC_GROUPS);
    uint64_t every = (1ull << REC_CAMS) - 1;
    CHECK(ng == 2 && gs[0].cams == every && gs[0].sub == (every & ~1ull) && !gs[1].cams && gs[1].sub == 0x1,
          "groups' status per stream: main %#llx %#llx, sub %#llx %#llx", (unsigned long long)gs[0].cams,
          (unsigned long long)gs[1].cams, (unsigned long long)gs[0].sub, (unsigned long long)gs[1].sub);
    rec_stream_status_t ss;
    rec_store_stream(0, 1, &ss);
    CHECK(!strcmp(ss.target, "b"), "CAM1's sub-stream goes to b (%s)", ss.target);

    /* The snapshots: CAM2's beside two's target, CAM1's where they went before (the first target's). */
    char dir[256], why[200], want[600];
    CHECK(rec_store_group_dir("two", dir, sizeof dir) == 0 && !strcmp(dir, b) &&
              rec_store_group_dir("none", dir, sizeof dir) < 0,
          "a group's directory: its record target writing");
    static vigil_config_t vc;
    schema_defaults(&config_schema, &vc);
    vc.record.allow_rootfs = 1;
    vc.n_rec_groups = 2;
    snprintf(vc.rec_group[0].name, 24, "one");
    snprintf(vc.rec_group[0].cameras, 96, "1,2");
    snprintf(vc.rec_group[1].name, 24, "two");
    snprintf(vc.rec_group[1].snap, 96, "2");
    snprintf(want, sizeof want, "%s/snapshots", b_top);
    CHECK(snap_where(&vc, 1, dir, sizeof dir, why, sizeof why) == 0 && !strcmp(dir, want), "CAM2's snapshots: %s",
          dir);
    snprintf(want, sizeof want, "%s/snapshots", a_top);
    CHECK(snap_where(&vc, 0, dir, sizeof dir, why, sizeof why) == 0 && !strcmp(dir, want),
          "CAM1's snapshots, in no group's snap: as before, %s", dir);
    snap_dirs_t sd;
    CHECK(snap_where_all(&vc, &sd) == 2 && !strcmp(sd.d[0], want), "two snapshot directories, the one before first");
    snprintf(vc.rec_group[1].snap, 96, "%s", "");
    snprintf(vc.rec_group[0].snap, 96, "%s", "2");
    snprintf(vc.rec_group[1].name, 24, "gone");
    CHECK(snap_where_all(&vc, &sd) == 1, "one directory when every group's is the same");
    rec_store_shutdown();
}

/* A redundant group: the cameras it lists are recorded there too; the
 * queries give their video once. */
static void test_redundant(void)
{
    char a[450], r[450];
    dir_of("rda", a, sizeof a);
    dir_of("rdr", r, sizeof r);
    rm_rf(a);
    rm_rf(r);
    rec_store_cfg_t c = base_cfg();
    c.pool.pool_mb = 64;
    add_group(&c, "main", 0x3);
    add_group(&c, "copy", 0x1);
    add_target(&c, "a", a, NULL, REC_ROLE_RECORD, 0);
    add_target(&c, "r", r, NULL, REC_ROLE_REDUNDANT, 1);
    rec_store_configure(&c);
    const char *ids[] = { "a", "r" };
    CHECK(wait_ready(ids, 2, 20) == 0, "redundant: both targets ready");
    uint64_t t0 = g_t;
    feed(0x3, 30);
    rec_pool_t *pa = pool_in(a), *pr = pool_in(r);
    int a1 = chunks_of(pa, 1, NULL), a2 = chunks_of(pa, 2, NULL), r1 = chunks_of(pr, 1, NULL),
        r2 = chunks_of(pr, 2, NULL);
    printf("redundant: a holds CAM1 %d, CAM2 %d; the copy CAM1 %d, CAM2 %d\n", a1, a2, r1, r2);
    CHECK(a1 && a2 && r1 && !r2, "CAM1 twice, CAM2 once");
    unsigned srcs;
    uint64_t dur;
    int np = plan_check(1, 0, UINT64_MAX, &srcs, &dur, NULL);
    double want = (double)(g_t - t0) / 1e6;
    printf("redundant: CAM1 %d fragments, %.1f s of %.1f s fed\n", np, dur / 1e3, want);
    CHECK(np > 0 && dur / 1e3 > want - 3 && dur / 1e3 < want + 1, "CAM1 given once: %.1f s of %.1f", dur / 1e3,
          want);
    rec_store_shutdown();
}

/* Main and sub-streams over two targets with record.sub_share: both
 * kinds recorded across the group, the totals per kind summed, a
 * sub-stream read back across targets. */
static void test_sub(void)
{
    char a[450], b[450];
    dir_of("suba", a, sizeof a);
    dir_of("subb", b, sizeof b);
    rm_rf(a);
    rm_rf(b);
    rec_store_cfg_t c = base_cfg();
    c.pool.sub_share = 40;
    c.pool.quota[0] = (rec_quota_t){ .cams = 1u << 0, .bytes = { 0, 8ull << 20 } };   /* CAM1's sub-stream: two chunks in all */
    add_target(&c, "a", a, NULL, REC_ROLE_RECORD, 0);
    add_target(&c, "b", b, NULL, REC_ROLE_RECORD, 0);
    rec_store_configure(&c);
    const char *ids[] = { "a", "b" };
    CHECK(wait_ready(ids, 2, 20) == 0, "sub: both targets ready");
    g_sub = 1;
    feed(0x3, 200);                     /* the pools go round */
    g_sub = 0;
    rec_store_status_t *st = calloc(1, sizeof *st);
    rec_store_status(st);
    rec_target_status_t ta, tb;
    target("a", &ta);
    target("b", &tb);
    printf("sub: main %u chunks, sub %u (a %u+%u, b %u+%u); CAM1 sub %u chunks\n", st->kind[0].chunks,
           st->kind[1].chunks, ta.kind[0].chunks, ta.kind[1].chunks, tb.kind[0].chunks, tb.kind[1].chunks,
           st->sub[0].chunks);
    CHECK(st->kind[1].chunks && st->kind[0].chunks && st->kind[1].chunks == ta.kind[1].chunks + tb.kind[1].chunks &&
          st->sub_share == 40 && ta.sub_share == 40, "sub: both kinds, summed over the targets");
    /* The quota is split between the two targets by size: one chunk each. */
    CHECK(st->sub[0].chunks >= 1 && st->sub[0].chunks <= 3, "sub: CAM1's sub-stream within its quota (%u chunks)",
          st->sub[0].chunks);
    rec_plan_t pl;
    int ok = rec_q_plan(rec_store_pool(), 2, 1, 0, UINT64_MAX, 0, 0, &pl) == 0 && pl.n > 0;
    rec_plan_free(&pl);
    CHECK(ok, "sub: CAM2's sub-stream read back");
    free(st);
    rec_store_shutdown();
}

/* Disks named by their UUID: where each is now. */
static struct {
    char uuid[4][16], mnt[4][450];
    int  there[4];
} g_disks;

static int fake_resolve(const char *disk, char *mnt, size_t cap, char *why, size_t wcap)
{
    for (int i = 0; i < 4; ++i)
        if (g_disks.uuid[i][0] && !strcmp(disk + 5, g_disks.uuid[i])) {
            if (!g_disks.there[i]) break;
            snprintf(mnt, cap, "%s", g_disks.mnt[i]);
            return 0;
        }
    snprintf(why, wcap, "not connected");
    return -1;
}

/* A target pulled out mid-recording: its cameras go on in the other
 * target of their group, another group's camera never stops; its video
 * stays in the spans and says "offline"; it comes back recovered. */
static void test_unplug(void)
{
    char a[450], b[450], cdir[450];
    dir_of("upa", a, sizeof a);
    dir_of("upb", b, sizeof b);
    dir_of("upc", cdir, sizeof cdir);
    rm_rf(a);
    rm_rf(b);
    rm_rf(cdir);
    mkdir(a, 0755);
    memset(&g_disks, 0, sizeof g_disks);
    snprintf(g_disks.uuid[0], sizeof g_disks.uuid[0], "AAAA-0001");
    snprintf(g_disks.mnt[0], sizeof g_disks.mnt[0], "%s", a);
    g_disks.there[0] = 1;
    rec_store_set_resolver(fake_resolve);
    rec_store_cfg_t c = base_cfg();
    c.pool.pool_mb = 64;
    add_group(&c, "main", 0x3);
    add_group(&c, "other", 0x4);
    add_target(&c, "usb", NULL, "uuid:AAAA-0001", REC_ROLE_RECORD, 0);
    add_target(&c, "sata", b, NULL, REC_ROLE_RECORD, 0);
    add_target(&c, "c", cdir, NULL, REC_ROLE_RECORD, 1);
    rec_store_configure(&c);
    const char *ids[] = { "usb", "sata", "c" };
    CHECK(wait_ready(ids, 3, 20) == 0, "unplug: three targets ready");
    char apath[460];
    snprintf(apath, sizeof apath, "%s/rec", a);
    uint64_t t0 = g_t;
    feed(0x7, 60);
    rec_pool_t *pu = pool_in(apath), *ps = pool_in(b);
    int u_before = chunks_of(pu, 0, NULL), s_before = chunks_of(ps, 0, NULL);
    uint64_t t_cut = g_t;
    CHECK(u_before > 0 && s_before > 0, "unplug: both of the group's targets in use (%d, %d)", u_before, s_before);

    g_disks.there[0] = 0;               /* pulled out */
    /* A second of video every 100 ms until the store has looked (check_s
     * 1): the pool must not go round meanwhile. */
    uint64_t w0 = wall_us();
    while (wall_us() - w0 < 2500000) {
        feed(0x7, 1);
        sleep_ms(100);
    }
    rec_target_status_t tu;
    target("usb", &tu);
    printf("unplug: usb %s (%s), alarm %d\n", tu.state == RP_OFFLINE ? "offline" : "not offline", tu.place, tu.fault);
    CHECK(tu.state == RP_OFFLINE && tu.fault == 1, "unplug: usb offline, the no-disk alarm's");
    uint64_t t_off = g_t;
    feed(0x7, 20);
    rec_stream_status_t rs;
    rec_store_stream(0, 0, &rs);
    CHECK(rs.on && !strcmp(rs.target, "sata"), "unplug: CAM1 writes to sata now (%s)", rs.target);
    for (int cam = 1; cam <= 3; ++cam) {
        rec_span_t *sp = NULL;
        int n = rec_q_spans(rec_store_pool(), cam, 0, t_off, UINT64_MAX, &sp);
        CHECK(n >= 1 && sp[n - 1].to_us >= g_t - 3000000, "unplug: CAM%d goes on (%d spans)", cam, n);
        free(sp);
    }
    /* The offline target's video: in the spans, not read. */
    {
        rec_span_t *on, *all;
        int no = rec_q_spans_online(rec_store_pool(), 1, 0, 0, UINT64_MAX, &on), na = rec_q_spans(rec_store_pool(), 1, 0, 0, UINT64_MAX, &all);
        uint64_t so = 0, sa = 0;
        for (int i = 0; i < no; ++i) so += on[i].to_us - on[i].from_us;
        for (int i = 0; i < na; ++i) sa += all[i].to_us - all[i].from_us;
        CHECK(so > 0 && so < sa, "unplug: less of it can be read now (%.1f of %.1f s)", so / 1e6, sa / 1e6);
        free(on);
        free(all);
    }
    rec_span_t first = { 0, 0 };
    int nsp = span_count(1, t0, t_cut, &first);
    CHECK(nsp >= 1 && first.from_us <= t0 + 3000000, "unplug: its video still listed (%d, %+.1f s, usb %u chunks, %d of CAM1)",
          nsp, (double)(int64_t)(first.from_us - t0) / 1e6, pu ? pu->n : 0, chunks_of(pu, 1, NULL));
    unsigned srcs;
    uint64_t dur;
    int off = 0;
    plan_check(1, t0, t_cut, &srcs, &dur, &off);
    CHECK(off & REC_PLAN_OFFLINE_FIRST, "unplug: a plan over it says offline, from its start (%d)", off);

    g_disks.there[0] = 1;               /* back */
    CHECK(wait_state("usb", RP_READY, 10) == 0, "unplug: usb back, recovered");
    /* the pool says ready a moment before the store ends the alarm */
    for (int k = 0; k < 40 && target("usb", &tu) == 0 && tu.fault; ++k) sleep_ms(50);
    CHECK(tu.fault == 0, "unplug: its alarm ends");
    int np = plan_check(1, t0, t_cut, &srcs, &dur, &off);
    printf("unplug: back: CAM1 before the cut %d fragments from %#x, offline %d\n", np, srcs, off);
    CHECK(np > 0 && !off, "unplug: its chunks read again");
    feed(0x7, 10);
    rec_store_set_resolver(NULL);
    rec_store_shutdown();
}

/* Two disks by UUID whose mount points swap (the devices named anew at
 * a boot): each target follows its own pool. */
static void test_swap(void)
{
    char x[450], y[450], tmp[460];
    dir_of("swx", x, sizeof x);
    dir_of("swy", y, sizeof y);
    snprintf(tmp, sizeof tmp, "%s.tmp", x);
    rm_rf(x);
    rm_rf(y);
    mkdir(x, 0755);
    mkdir(y, 0755);
    memset(&g_disks, 0, sizeof g_disks);
    snprintf(g_disks.uuid[0], 16, "1111");
    snprintf(g_disks.uuid[1], 16, "2222");
    snprintf(g_disks.mnt[0], sizeof g_disks.mnt[0], "%s", x);
    snprintf(g_disks.mnt[1], sizeof g_disks.mnt[1], "%s", y);
    g_disks.there[0] = g_disks.there[1] = 1;
    rec_store_set_resolver(fake_resolve);
    rec_store_cfg_t c = base_cfg();
    add_target(&c, "sata", NULL, "uuid:1111", REC_ROLE_RECORD, 0);
    add_target(&c, "usb", NULL, "uuid:2222", REC_ROLE_RECORD, 0);
    rec_store_configure(&c);
    const char *ids[] = { "sata", "usb" };
    CHECK(wait_ready(ids, 2, 20) == 0, "swap: both ready");
    feed(0x1, 40);
    rec_target_status_t s0, u0;
    target("sata", &s0);
    target("usb", &u0);
    /* The disks come back named the other way round. */
    g_disks.there[0] = g_disks.there[1] = 0;
    CHECK(wait_state("sata", RP_OFFLINE, 10) == 0 && wait_state("usb", RP_OFFLINE, 10) == 0, "swap: both gone");
    CHECK(rename(x, tmp) == 0 && rename(y, x) == 0 && rename(tmp, y) == 0, "swap: renamed");
    snprintf(g_disks.mnt[0], sizeof g_disks.mnt[0], "%s", y);
    snprintf(g_disks.mnt[1], sizeof g_disks.mnt[1], "%s", x);
    g_disks.there[0] = g_disks.there[1] = 1;
    CHECK(wait_state("sata", RP_READY, 10) == 0 && wait_state("usb", RP_READY, 10) == 0, "swap: both back");
    rec_target_status_t s1, u1;
    target("sata", &s1);
    target("usb", &u1);
    printf("swap: sata %016llx at %s, then %016llx at %s\n", (unsigned long long)s0.pool_id, s0.path,
           (unsigned long long)s1.pool_id, s1.path);
    CHECK(s0.pool_id && s0.pool_id == s1.pool_id && u0.pool_id == u1.pool_id && strcmp(s0.path, s1.path),
          "swap: each target has its own pool, at its disk's new place");
    /* What was not flushed before the disks went is lost (a power cut's worth). */
    CHECK(s1.used_bytes > 0 && s1.used_bytes >= s0.used_bytes / 10 * 8, "swap: the recordings are still there (%llu of %llu bytes)",
          (unsigned long long)s1.used_bytes, (unsigned long long)s0.used_bytes);
    rec_store_set_resolver(NULL);
    rec_store_shutdown();
}

/* A disk whose pool another recorder made: mounted for playback only,
 * said so in its status (whose), looked in for the models but not
 * downloaded to, and recorded into once taken over. */
static void test_foreign(void)
{
    char disk[300], pool[320], mdir[340], file[400];
    dir_of("foreign", disk, sizeof disk);
    rm_rf(disk);
    mkdir(disk, 0755);
    snprintf(pool, sizeof pool, "%s/rec", disk);
    /* the other recorder makes its pool there */
    rec_store_cfg_t c = base_cfg();
    snprintf(c.pool.owner, sizeof c.pool.owner, "02:30:72:2e:fd:3e");
    snprintf(c.pool.host, sizeof c.pool.host, "openipc-hi3536dv100");
    add_target(&c, "sda1", pool, NULL, REC_ROLE_RECORD, 0);
    rec_store_configure(&c);
    const char *ids[] = { "sda1" };
    CHECK(wait_ready(ids, 1, 20) == 0, "foreign: the other recorder's pool made");
    rec_store_shutdown();
    /* the disk moved to this recorder */
    c = base_cfg();
    add_target(&c, "sda1", pool, NULL, REC_ROLE_RECORD, 0);
    rec_store_configure(&c);
    CHECK(wait_state("sda1", RP_READONLY, 20) == 0, "foreign: mounted read-only");
    rec_target_status_t t;
    target("sda1", &t);
    CHECK(t.foreign && !strcmp(t.owner, "02:30:72:2e:fd:3e") && !strcmp(t.owner_host, "openipc-hi3536dv100") &&
              strstr(t.why, "owned by openipc-hi3536dv100"),
          "foreign: whose it is (%d %s %s: %s)", t.foreign, t.owner, t.owner_host, t.why);
    rec_store_dir_t sd[REC_TARGETS];
    int nd = rec_store_dirs(sd, REC_TARGETS);
    CHECK(nd == 1 && !strcmp(sd[0].path, pool) && !sd[0].writable && sd[0].foreign &&
              !strcmp(sd[0].host, "openipc-hi3536dv100"),
          "foreign: the store's directory, not writable (%d)", nd);

    /* the models: record.path empty, the store's targets are the disks */
    vigil_config_t *cfg = calloc(1, sizeof *cfg);
    config_defaults(cfg);
    cfg->record.path[0] = 0;
    cfg->models.path[0] = 0;
    cfg->record.allow_rootfs = 1;
    models_apply(cfg);
    snprintf(mdir, sizeof mdir, "%s/vigil-models", disk);
    mkdir(mdir, 0755);
    snprintf(file, sizeof file, "%s/lpr-test.nvtm", mdir);
    FILE *f = fopen(file, "w");
    if (f) {
        fputs("x", f);
        fclose(f);
    }
    models_dir_t md[MODELS_DIRS];
    int nm = models_dirs(md), disk_at = -1;
    for (int i = 0; i < nm; ++i)
        if (md[i].kind == MODELS_DIR_DISK) disk_at = i;
    CHECK(disk_at >= 0 && !strcmp(md[disk_at].path, mdir) && !md[disk_at].writable,
          "foreign: its vigil-models looked in (%s)", disk_at >= 0 ? md[disk_at].path : "none");
    char p[512], why[200] = "";
    CHECK(models_path("lpr-test.nvtm", p, sizeof p) == 0 && !strcmp(p, file), "foreign: a model on it found (%s)", p);
    models_dir_kind_t kind;
    CHECK(models_install_dir(p, sizeof p, &kind, why, sizeof why) < 0 &&
              strstr(why, "another recorder's, openipc-hi3536dv100 (read-only): take it over, or set a models "
                          "directory of your own"),
          "foreign: nowhere to download, and why (%s)", why);

    /* taken over: recorded into, downloads go there */
    CHECK(rec_store_takeover_target("sda1") >= 0, "foreign: taken over");
    CHECK(wait_state("sda1", RP_READY, 20) == 0, "foreign: ready, ours");
    target("sda1", &t);
    CHECK(!t.foreign && !t.owner_host[0], "foreign: no longer another recorder's");
    CHECK(models_install_dir(p, sizeof p, &kind, why, sizeof why) == 0 && kind == MODELS_DIR_DISK && !strcmp(p, mdir),
          "foreign: downloads go to its vigil-models now (%s)", p);
    CHECK(rec_store_takeover_target("sda1") < 0, "foreign: ours: nothing to take over");
    rec_store_shutdown();
    free(cfg);
    rm_rf(disk);
}

/* record.path alone: one target, "main"; the same directory named as a
 * target later is the same pool. */
static void test_migrate(void)
{
    char m[190];
    snprintf(m, sizeof m, "%.150s/mig", g_work);
    rm_rf(m);
    rec_store_cfg_t c = base_cfg();
    snprintf(c.pool.path, sizeof c.pool.path, "%s", m);
    rec_store_configure(&c);
    const char *ids[] = { "main" };
    CHECK(wait_ready(ids, 1, 20) == 0, "record.path: the target main");
    rec_group_status_t gs[REC_GROUPS];
    CHECK(rec_store_groups(gs, REC_GROUPS) == 1 && !strcmp(gs[0].name, "main") &&
          gs[0].cams == (1ull << REC_CAMS) - 1, "record.path: one group, every camera");
    feed(0x1, 10);
    rec_target_status_t t0;
    target("main", &t0);
    rec_store_shutdown();
    rec_store_cfg_t d = base_cfg();
    snprintf(d.pool.path, sizeof d.pool.path, "%s", m);
    add_target(&d, "main", m, NULL, REC_ROLE_RECORD, 0);
    rec_store_configure(&d);
    CHECK(wait_ready(ids, 1, 20) == 0, "targets: main ready");
    rec_target_status_t t1;
    target("main", &t1);
    CHECK(t0.pool_id && t1.pool_id == t0.pool_id && t1.used_bytes >= t0.used_bytes, "the same pool");
    rec_store_shutdown();

    /* The old pool read only beside a new one: played, never written. */
    char n[450];
    dir_of("ro-new", n, sizeof n);
    rm_rf(n);
    rec_store_cfg_t e = base_cfg();
    add_target(&e, "new", n, NULL, REC_ROLE_RECORD, 0);
    add_target(&e, "old", m, NULL, REC_ROLE_READONLY, 0);
    rec_store_configure(&e);
    const char *ids2[] = { "new" };
    CHECK(wait_ready(ids2, 1, 20) == 0 && wait_state("old", RP_READONLY, 10) == 0, "read-only: old mounted for playback");
    uint64_t tn = g_t;
    feed(0x1, 10);
    rec_target_status_t to, tw;
    target("old", &to);
    target("new", &tw);
    unsigned srcs;
    uint64_t dur;
    int np = plan_check(1, 0, UINT64_MAX, &srcs, &dur, NULL);
    CHECK(to.used_bytes == t1.used_bytes && !to.writing && tw.used_bytes > 0 && np > 0 && __builtin_popcount(srcs) == 2,
          "read-only: its video played with the new, nothing written to it (%llu, %llu; %#x)",
          (unsigned long long)to.used_bytes, (unsigned long long)t1.used_bytes, srcs);
    rec_span_t first;
    CHECK(span_count(1, 0, UINT64_MAX, &first) >= 1 && first.from_us < tn, "read-only: the old video in the spans");
    rec_store_shutdown();

    /* record_targets and record_groups, as the store takes them. */
    static vigil_config_t vc;
    schema_defaults(&config_schema, &vc);
    snprintf(vc.record.path, sizeof vc.record.path, "/mnt/sda1/rec");
    rec_store_cfg_t rc;
    config_to_store(&vc, &rc);
    CHECK(!rc.n_targets && !rc.n_groups && !strcmp(rc.pool.path, "/mnt/sda1/rec"), "config: record.path alone");
    vc.n_rec_targets = 3;
    snprintf(vc.rec_target[0].id, 24, "copy1");
    snprintf(vc.rec_target[0].disk, 64, "uuid:1");
    snprintf(vc.rec_target[0].role, 12, "redundant");
    snprintf(vc.rec_target[0].group, 24, "copy");
    snprintf(vc.rec_target[1].id, 24, "sata");
    snprintf(vc.rec_target[1].disk, 64, "uuid:2");
    snprintf(vc.rec_target[1].dir, 64, "nvr");
    snprintf(vc.rec_target[1].role, 12, "record");
    snprintf(vc.rec_target[2].id, 24, "nas");
    snprintf(vc.rec_target[2].path, 192, "/mnt/nas/rec");
    snprintf(vc.rec_target[2].role, 12, "record");
    snprintf(vc.rec_target[2].group, 24, "yard");
    vc.n_rec_groups = 2;
    snprintf(vc.rec_group[0].name, 24, "yard");
    snprintf(vc.rec_group[0].cameras, 96, "2,3");
    snprintf(vc.rec_group[1].name, 24, "copy");
    snprintf(vc.rec_group[1].cameras, 96, "all");
    config_to_store(&vc, &rc);
    CHECK(rc.n_targets == 3 && rc.n_groups == 3 && !strcmp(rc.groups[0].name, "main") &&
          !strcmp(rc.groups[1].name, "yard") && !strcmp(rc.groups[2].name, "copy") && rc.groups[1].cams == 0x6 &&
          rc.groups[2].cams == (1ull << REC_CAMS) - 1 && rc.targets[0].group == 2 && rc.targets[0].role == REC_ROLE_REDUNDANT &&
          rc.targets[1].group == 0 && !rc.targets[1].path[0] && !strcmp(rc.targets[1].dir, "nvr") &&
          rc.targets[2].group == 1 && !strcmp(rc.targets[2].path, "/mnt/nas/rec"),
          "config: targets and groups (%d targets, %d groups)", rc.n_targets, rc.n_groups);
    CHECK(!rc.groups[0].sub && !rc.groups[1].sub && !rc.groups[2].sub,
          "config: a file of before sub-streams had groups: none named, each beside its main stream");
    snprintf(vc.rec_group[0].sub, 96, "1,3");
    config_to_store(&vc, &rc);
    CHECK(rc.groups[1].sub == 0x5 && rc.groups[1].cams == 0x6, "config: yard's sub-streams %#x", rc.groups[1].sub);
    vc.rec_group[0].sub[0] = 0;
    /* Targets without record.path: the cameras still record (into the store). */
    vc.record.path[0] = 0;
    channels_config_t cc;
    config_to_channels(&vc, &cc);
    CHECK(cc.rec_dir && !cc.rec_dir[0], "config: targets alone, the channels record");
    vc.n_rec_targets = 0;
    config_to_channels(&vc, &cc);
    CHECK(!cc.rec_dir, "config: neither, no recording");
    vc.n_rec_targets = 3;
    schema_errors_t errs = { 0 };
    snprintf(vc.rec_target[2].id, 24, "sata");
    CHECK(config_check_targets(&vc, &errs) < 0 && errs.n && strstr(errs.e[0].msg, "sata"), "config: ids unique");
}

/* The top of the filesystem `dir` is on: up while the device stays the
 * same. 0, or -1. */
static int mount_of(const char *dir, char *out, size_t cap)
{
    struct stat st, up;
    char p[sizeof g_work];
    snprintf(p, sizeof p, "%s", dir);
    if (stat(p, &st) < 0) return -1;
    for (;;) {
        char *slash = strrchr(p, '/');
        if (!slash || slash == p) {
            if (stat("/", &up) == 0 && up.st_dev == st.st_dev) snprintf(p, sizeof p, "/");
            break;
        }
        *slash = 0;
        if (stat(p, &up) < 0 || up.st_dev != st.st_dev) {
            *slash = '/';
            break;
        }
    }
    snprintf(out, cap, "%s", p);
    return 0;
}

int main(int argc, char **argv)
{
    g_data = argc > 1 ? argv[1] : "tests/data";
    snprintf(g_work, sizeof g_work, "%s", argc > 2 ? argv[2] : "/tmp/vigil-test-rec-multi");
    mkdir(g_work, 0755);
    /* A pool's path is at most 191 characters (rec_store.h): a build tree
     * deep down works at the top of its own filesystem instead (a disk, as
     * the build tree is), and removes it after. */
    char short_dir[sizeof g_work] = "";
    if (strlen(g_work) > 120) {
        char mnt[sizeof g_work];
        if (mount_of(g_work, mnt, sizeof mnt) == 0 && strlen(mnt) < 60 && access(mnt, W_OK) == 0) {
            snprintf(short_dir, sizeof short_dir, "%s/vigil-rec-multi-%d", strcmp(mnt, "/") ? mnt : "", (int)getpid());
            mkdir(short_dir, 0755);
            snprintf(g_work, sizeof g_work, "%s", short_dir);
        }
    }
    clip_load("testsrc_640x360.h264");
    CHECK(g_clip.n >= 50 && g_clip.key[0], "clip: %d AUs", g_clip.n);
    g_t = (wall_us() / 1000000 + 60) * 1000000;
    const char *only = getenv("REC_MULTI_ONLY");
    if (!only || strstr(only, "group")) test_one_group();
    if (!only || strstr(only, "two")) test_two_groups();
    if (!only || strstr(only, "slow")) test_slow();
    if (!only || strstr(only, "streams")) test_stream_groups();
    if (!only || strstr(only, "suspend")) test_suspend();
    if (!only || strstr(only, "size")) test_size();
    if (!only || strstr(only, "redundant")) test_redundant();
    if (!only || strstr(only, "sub")) test_sub();
    if (!only || strstr(only, "unplug")) test_unplug();
    if (!only || strstr(only, "swap")) test_swap();
    if (!only || strstr(only, "migrate")) test_migrate();
    if (!only || strstr(only, "foreign")) test_foreign();
    if (short_dir[0] && !g_fail) rm_rf(short_dir);
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
