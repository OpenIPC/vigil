/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_catch_up.c — pictures of the past kept off the screen
 * (hal_dec_catch_up): the count (catch_up.h), and the KMS platforms' mosaic
 * (mosaic.c, over a display made here): what it composes, and that every
 * picture given to it is released once. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "catch_up.h"
#include "hal.h"
#include "hal_display.h"
#include "kms.h"
#include "mosaic.h"

static int g_checks, g_failed;
#define CHECK(c, ...) do { ++g_checks; if (!(c)) { ++g_failed; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* ---- the count ---- */

/* `n` pictures sent at once, one decoded each `dec` ms from then on, live
 * ones coming each 40 ms, `lost` of the first never coming out: the time it
 * says done at; *behind the pictures still to come then. */
static long long run(unsigned n, long long dec, unsigned lost, int live, unsigned *behind)
{
    catch_up_t c;
    memset(&c, 0, sizeof c);
    catch_up_begin(&c, 1000);
    for (unsigned i = 0; i < n; ++i) catch_up_sent(&c);
    unsigned queued = n - lost;
    CHECK(!catch_up_done(&c, 1000), "done while the past is still being sent");
    catch_up_end(&c);
    long long next_dec = 1000 + dec, next_live = 1040;
    for (long long t = 1000; t < 5000; ++t) {
        if (live && t >= next_live) {
            catch_up_sent(&c);
            ++queued;
            next_live += 40;
        }
        if (t >= next_dec) {
            next_dec += dec;
            if (queued) {
                --queued;
                catch_up_got(&c, t);
            }
        }
        if (catch_up_done(&c, t)) {
            CHECK(!c.on && !catch_up_done(&c, t + 1), "done said twice");
            *behind = queued;
            return t - 1000;
        }
    }
    *behind = queued;
    return -1;
}

static void test_count(void)
{
    unsigned left;
    long long ms = run(50, 5, 0, 1, &left);
    CHECK(ms > 200 && ms < 350 && left <= CATCH_UP_BEHIND, "50 at 5 ms: %lld ms, %u left", ms, left);
    ms = run(4, 5, 0, 1, &left);
    CHECK(ms >= 0 && ms < 30, "4 at 5 ms: %lld ms", ms);
    /* the decoder made nothing of five: the count never closes, live
     * pictures keep it from being idle */
    ms = run(41, 5, 5, 1, &left);
    CHECK(ms > 150 && ms < 600 && left <= CATCH_UP_BEHIND, "5 of 41 lost: %lld ms, %u left", ms, left);
    /* the same, and the camera stopped */
    ms = run(41, 5, 5, 0, &left);
    CHECK(ms > 150 && ms < 300 && !left, "5 of 41 lost, no live ones: %lld ms, %u left", ms, left);
    /* a decoder too slow to catch up: not black for ever */
    ms = run(100, 36, 0, 1, &left);
    CHECK(ms > 0 && ms <= CATCH_UP_MAX_MS, "a slow decoder: %lld ms", ms);
    ms = run(20, 100000, 0, 1, &left);
    CHECK(ms == CATCH_UP_MAX_MS, "a decoder that gives nothing: %lld ms", ms);
    catch_up_t c;
    memset(&c, 0, sizeof c);
    catch_up_end(&c);
    catch_up_sent(&c);
    catch_up_got(&c, 5);
    CHECK(!c.on && !c.sent && !c.got && !catch_up_done(&c, 5), "counts while not catching up");
}

/* ---- the mosaic, on a display of memory ---- */

typedef struct { int id; } pic_t;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_shown[256], g_nshown, g_made, g_freed;
static kms_buf_t g_buf[2];

static void f_size(void *f, unsigned *w, unsigned *h) { (void)f; *w = 64; *h = 32; }
static void f_compose(void *f, const vg_rect_t *s, const vg_rect_t *d, int buf)
{
    (void)s; (void)d; (void)buf;
    pthread_mutex_lock(&g_mu);
    int id = ((pic_t *)f)->id;
    if (g_nshown < 256 && (!g_nshown || g_shown[g_nshown - 1] != id)) g_shown[g_nshown++] = id;
    pthread_mutex_unlock(&g_mu);
}
static void f_clear(int buf, const vg_rect_t *r) { (void)buf; (void)r; }
static void f_release(void *f)
{
    pthread_mutex_lock(&g_mu);
    ++g_freed;
    pthread_mutex_unlock(&g_mu);
    free(f);
}
static const mosaic_ops_t k_ops = { .frame_size = f_size, .compose = f_compose, .clear = f_clear, .release = f_release };

int kms_back(void) { return 0; }
int kms_flip(void) { return 0; }
void kms_request_shot(const char *path) { (void)path; }
int kms_can_shot(void) { return 0; }
int kms_connected(void) { return 1; }
kms_buf_t *kms_mosaic_buf(int i) { return &g_buf[i & 1]; }
static const hal_caps_t k_caps = { .name = "test" };
const hal_caps_t *hal_caps(void) { return &k_caps; }

static void put(int id)
{
    pic_t *p = malloc(sizeof *p);
    if (!p) abort();
    p->id = id;
    ++g_made;
    mosaic_put(0, p);
}

static int shown(int id)
{
    int r = 0;
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_nshown; ++i) r |= g_shown[i] == id;
    pthread_mutex_unlock(&g_mu);
    return r;
}

static int wait_shown(int id)
{
    for (int i = 0; i < 400 && !shown(id); ++i) usleep(5000);
    return shown(id);
}

static void test_mosaic(void)
{
    CHECK(mosaic_start(&k_ops, 4, 64, 32, 200) == 0, "mosaic_start");
    vg_rect_t r = { 0, 0, 64, 32 };
    hal_display_set_tile(0, &r);
    put(1);
    CHECK(wait_shown(1), "a live picture did not show");
    CHECK(!hal_display_settling(0), "settling with nothing to catch up");

    /* twenty of the past, the platform a few behind: none but the newest */
    mosaic_catch_up(0, 1);
    for (int i = 0; i < 20; ++i) mosaic_sent(0);
    for (int i = 0; i < 12; ++i) { put(100 + i); usleep(2000); }
    mosaic_catch_up(0, 0);
    CHECK(hal_display_settling(0), "not settling with 8 of 20 to come");
    usleep(30000);
    for (int i = 12; i < 16; ++i) put(100 + i);
    int early = 0;
    for (int i = 0; i < 16; ++i) early |= shown(100 + i);
    CHECK(!early, "a picture of the past was composed");
    put(116);                                       /* the 17th of 20: near enough */
    CHECK(wait_shown(116), "the last of the past did not show");
    CHECK(!hal_display_settling(0), "still settling once caught up");
    put(2);
    CHECK(wait_shown(2), "a live picture after them did not show");

    /* the camera stops in the middle: the UI's look ends it */
    mosaic_catch_up(0, 1);
    for (int i = 0; i < 20; ++i) mosaic_sent(0);
    put(200);
    put(201);
    mosaic_catch_up(0, 0);
    usleep((CATCH_UP_IDLE_MS + 20) * 1000);
    CHECK(!hal_display_settling(0) && wait_shown(201) && !shown(200), "the newest one did not show when no more came");

    /* closed while it catches up: the one aside goes too */
    mosaic_catch_up(0, 1);
    mosaic_sent(0);
    put(300);
    mosaic_drop(0);
    CHECK(!hal_display_settling(0), "settling after the decoder closed");
    put(3);
    CHECK(wait_shown(3) && !shown(300), "the next stream's first picture did not show");

    mosaic_stop();
    CHECK(g_made == g_freed, "%d pictures given, %d released", g_made, g_freed);
}

int main(void)
{
    test_count();
    test_mosaic();
    printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed != 0;
}
