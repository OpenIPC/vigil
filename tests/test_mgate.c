/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_mgate.c — the motion gate before a detection look
 * (src/platform/motion/mgate.h) on made-up pictures: a still scene is
 * skipped once learned, something moving is looked at, a forced cycle
 * looks at a still scene every force_ms, a find with activity keeps the
 * looks going and an idle one lets the means decay; and what a picture costs the CPU here, read whole and sparsely. */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "mgate.h"

static int g_fail, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

#define W 640
#define H 384

static uint8_t pic[W * H];
static uint32_t rnd = 1;

/* A textured scene with a little sensor noise, and a dark square at (sx, sy)
 * when sx >= 0. */
static void scene(int sx, int sy, int noise)
{
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            int v = 100 + (x * 3 + y * 5) % 60;
            if (noise) {
                rnd = rnd * 1103515245u + 12345u;
                v += (int)((rnd >> 16) % (2 * noise + 1)) - noise;
            }
            pic[y * W + x] = (uint8_t)v;
        }
    if (sx >= 0)
        for (int y = sy; y < sy + 60 && y < H; ++y)
            for (int x = sx; x < sx + 60 && x < W; ++x) pic[y * W + x] = 20;
}

/* `n` pictures of the scene at 4 a second from *t, a look for each the
 * gate lets through (finding `dscore`); how many it let through. */
static int run(mgate_t *g, int n, int64_t *t, int sx, int dx, float dscore)
{
    int looked = 0;
    for (int i = 0; i < n; ++i, *t += 250) {
        scene(sx >= 0 ? sx + i * dx : -1, 150, 3);
        if (mgate_picture(g, pic, W, H, W, 1, *t)) {
            ++looked;
            mgate_looked(g, dscore, *t);
        }
    }
    return looked;
}

static void test_still_and_moving(void)
{
    static mgate_t g;
    mgate_params_t p;
    mgate_defaults(&p);
    p.force_ms = 1000000;               /* no forced cycles here */
    mgate_init(&g, &p);
    int64_t t = 1000;
    /* the first picture is looked at: nothing learned */
    CHECK(run(&g, 1, &t, -1, 0, 0) == 1, "first picture: looked at");
    int quiet = run(&g, 40, &t, -1, 0, 0);
    CHECK(quiet <= 2, "a still, noisy scene: skipped once learned (%d of 40 looked at)", quiet);
    /* a square walking across: looked at while it moves */
    int moving = run(&g, 20, &t, 20, 25, 0.8f);
    CHECK(moving >= 16, "something moving: looked at (%d of 20)", moving);
    /* it stops and stays: learned into the background, skipped again */
    int stopped = run(&g, 60, &t, 520, 0, 0) ;
    int tail = run(&g, 20, &t, 520, 0, 0);
    CHECK(tail <= 2, "what stopped is learned: skipped again (%d of the last 20; %d before)", tail, stopped);
}

static void test_forced_cycle(void)
{
    static mgate_t g;
    mgate_init(&g, NULL);
    int64_t t = 1000;
    run(&g, 20, &t, -1, 0, 0);          /* learned, and quiet */
    /* a still scene for 30 s at 4 pictures a second: a cycle of 5 looks
     * every time the last look is 1.5 s old */
    unsigned long long forced0 = g.forced;
    int looked = run(&g, 120, &t, -1, 0, 0);
    CHECK(looked >= 30 && looked <= 75, "a still scene: forced cycles look at %d of 120", looked);
    CHECK(g.forced - forced0 == (unsigned long long)looked, "...every one of them forced (%llu)", g.forced - forced0);
    /* never longer than force_ms + a picture without a look */
    int64_t last = g.last_look_ms;
    for (int i = 0; i < 40; ++i, t += 250) {
        scene(-1, 0, 3);
        if (mgate_picture(&g, pic, W, H, W, 1, t)) {
            CHECK(t - last <= 1500 + 250, "a look at most force_ms after the last (%lld ms)", (long long)(t - last));
            last = t;
            mgate_looked(&g, 0, t);
        }
    }
}

/* A cycle is its force_frames pictures, moving ones among them included:
 * moving pictures with nothing found do not leave forced looks for later. */
static void test_cycle_ends(void)
{
    static mgate_t g;
    mgate_init(&g, NULL);
    int64_t t = 1000;
    run(&g, 20, &t, -1, 0, 0);
    g.force_left = 0;                   /* whatever cycle those left half-run */
    t += 2000;                          /* stale: the next picture starts a cycle */
    run(&g, 3, &t, 20, 40, 0);          /* three moving pictures, nothing found */
    CHECK(g.force_left == g.p.force_frames - 3, "moving pictures count toward the cycle (%d left)", g.force_left);
    int still = run(&g, 2, &t, -1, 0, 0);
    CHECK(still == 2 && g.force_left == 0, "the cycle's last two, then done (%d looked, %d left)", still, g.force_left);
}

static void test_activity_and_decay(void)
{
    static mgate_t g;
    mgate_init(&g, NULL);
    int64_t t = 1000;
    run(&g, 20, &t, -1, 0, 0);
    /* a forced look that finds something with activity: the cycle goes on,
     * every picture looked at while finds keep coming */
    int looked = run(&g, 20, &t, -1, 0, 0.9f);
    CHECK(looked >= 18, "finds with activity keep the looks going (%d of 20)", looked);
    CHECK(g.mean_dscore > 0.6f, "the usual find's score learned (%.2f)", (double)g.mean_dscore);
    /* nothing found from then on: the means decay toward the baselines */
    float was = g.mean_dscore;
    run(&g, 200, &t, -1, 0, 0);
    CHECK(g.mean_dscore < was && g.mean_dscore < 0.6f, "idle looks decay the finds' mean (%.2f -> %.2f)", (double)was,
          (double)g.mean_dscore);
    /* a weak find, under half the usual score, is not activity */
    mgate_init(&g, NULL);
    g.mean_dscore = 0.8f;
    g.force_left = 0;
    mgate_looked(&g, 0.3f, 5000);
    CHECK(g.force_left == 0, "a find under act_k of the usual is not activity");
    mgate_looked(&g, 0.5f, 5250);
    CHECK(g.force_left == g.p.force_frames, "one above it is");
}

static void test_params(void)
{
    mgate_params_t p;
    mgate_defaults(&p);
    CHECK(p.w == 80 && p.h == 48 && p.force_ms == 1500 && p.force_frames == 5 && p.act_k == 0.5f, "defaults");
    static mgate_t g;
    p.w = 1000;
    p.h = 1000;
    mgate_init(&g, &p);
    CHECK(g.p.w * g.p.h <= MGATE_MAX_PX, "a shape past the most is halved (%dx%d)", g.p.w, g.p.h);
}

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static void test_cost(void)
{
    static mgate_t g;
    mgate_init(&g, NULL);
    scene(100, 100, 3);
    const int n = 200;
    for (int step = 1; step <= 4; step *= 4) {
        double t0 = now_ms();
        for (int i = 0; i < n; ++i) mgate_picture(&g, pic, W, H, W, step, i * 250);
        double per = (now_ms() - t0) / n;
        printf("mgate: a 640x384 picture costs %.3f ms of this CPU (step %d)\n", per, step);
        CHECK(per < 20, "a picture well under a look's engine time (%.3f ms, step %d)", per, step);
    }
}

int main(void)
{
    test_still_and_moving();
    test_forced_cycle();
    test_cycle_ends();
    test_activity_and_decay();
    test_params();
    test_cost();
    printf("mgate: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
