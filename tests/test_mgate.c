/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_mgate.c — a picture's motion measured on the CPU
 * (src/platform/motion/mgate.h) on made-up pictures: a still, noisy scene
 * is still once learned, something moving moves, what stops is learned
 * into the background, a scene that got noisier for good stops being
 * "moving"; and what a picture costs the CPU here, read whole and
 * sparsely. A hardware motion map's habitual blocks (mblock.h): a clock
 * in the picture stops counting, something walking past still moves.
 * The gate's cycles and alarms: test_detgate.c. */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "mblock.h"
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

/* `n` pictures of the scene, the square moving `dx` a picture from `sx`
 * (-1: none), with `noise`: how many moved. */
static int run(mgate_t *g, int n, int sx, int dx, int noise)
{
    int moved = 0;
    for (int i = 0; i < n; ++i) {
        scene(sx >= 0 ? sx + i * dx : -1, 150, noise);
        moved += mgate_picture(g, pic, W, H, W, 1);
    }
    return moved;
}

static void test_still_and_moving(void)
{
    static mgate_t g;
    mgate_init(&g, NULL);
    /* the first picture moved: nothing learned */
    CHECK(run(&g, 1, -1, 0, 3) == 1, "first picture: moved");
    int quiet = run(&g, 40, -1, 0, 3);
    CHECK(quiet <= 2, "a still, noisy scene: still once learned (%d of 40 moved)", quiet);
    /* a square walking across */
    int moving = run(&g, 20, 20, 25, 3);
    CHECK(moving >= 16, "something moving: moved (%d of 20)", moving);
    /* it stops and stays: learned into the background, still again */
    int stopped = run(&g, 60, 520, 0, 3);
    int tail = run(&g, 20, 520, 0, 3);
    CHECK(tail <= 2, "what stopped is learned: still again (%d of the last 20; %d before)", tail, stopped);
}

/* The scene starts to flicker for good (a light, leaves in the wind, the
 * night's gain): moving for a while, then its new normal. */
static int flicker(mgate_t *g, int n)
{
    int moved = 0;
    for (int i = 0; i < n; ++i) {
        scene(-1, 0, 3);
        rnd = rnd * 1103515245u + 12345u;
        int f = (int)((rnd >> 16) % 13) - 6;
        for (int k = 0; k < W * H; ++k) pic[k] = (uint8_t)(pic[k] + f);
        moved += mgate_picture(g, pic, W, H, W, 1);
    }
    return moved;
}

static void test_noise_drift(void)
{
    static mgate_t g;
    mgate_init(&g, NULL);
    run(&g, 30, -1, 0, 2);
    int first = flicker(&g, 40);
    int later = 0;
    for (int i = 0; i < 40; ++i) later = flicker(&g, 20);
    CHECK(first > 0, "noise up: moving at first (%d of 40)", first);
    CHECK(later <= 3, "the new noise learned: still again (%d of the last 20)", later);
}

static void test_params(void)
{
    mgate_params_t p;
    mgate_defaults(&p);
    CHECK(p.w == 80 && p.h == 48, "defaults");
    static mgate_t g;
    p.w = 1000;
    p.h = 1000;
    mgate_init(&g, &p);
    CHECK(g.p.w * g.p.h <= MGATE_MAX_PX && g.p.h >= 1, "a shape past the most is cut (%dx%d)", g.p.w, g.p.h);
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
        for (int i = 0; i < n; ++i) mgate_picture(&g, pic, W, H, W, step);
        double per = (now_ms() - t0) / n;
        printf("mgate: a 640x384 picture costs %.3f ms of this CPU (step %d)\n", per, step);
        CHECK(per < 5, "a picture well under a look's engine time (%.3f ms, step %d)", per, step);
    }
}

/* A 640x384 map of the DEI's (12 rows of 3 blocks): a camera's clock in
 * block (2, 0) changes once a second, every 4th picture, as an NT98321's
 * did; something walks down the middle column now and then. */
static void test_blocks(void)
{
    static mblock_t b;
    mblock_init(&b, NULL);
    uint32_t map[MBLOCK_ROWS];
    int clock_moved = 0, early = 0, late = 0;
    for (int i = 0; i < 240 * 3; ++i) {
        memset(map, 0, sizeof map);
        if (i % 4 == 0) map[2] |= 1u;
        int n = mblock_picture(&b, map, 12, 3);
        if (i % 4 == 0) {
            clock_moved += mblock_moved(&b, n);
            if (i < 120) early += mblock_moved(&b, n);
            if (i >= 480) late += mblock_moved(&b, n);
        }
        CHECK(i % 4 == 0 || !mblock_moved(&b, n), "a still picture: still (%d)", i);
    }
    CHECK(early >= 25, "the clock counts at first: nothing learned (%d of 30)", early);
    CHECK(late == 0, "the clock learned as habitual: it no longer counts (%d of the last 60)", late);
    CHECK(b.habitual == 1, "one block habitual (%d)", b.habitual);
    (void)clock_moved;
    /* someone walks down the middle column: each picture moves */
    int walk = 0;
    for (int i = 0; i < 24; ++i) {
        memset(map, 0, sizeof map);
        if (i % 4 == 0) map[2] |= 1u;
        map[i / 2] |= 2u;
        walk += mblock_moved(&b, mblock_picture(&b, map, 12, 3));
    }
    CHECK(walk == 24, "something walking past moves every picture (%d of 24)", walk);
    /* through the clock's block alone, beside it: still seen in the next */
    memset(map, 0, sizeof map);
    map[2] = 1u;
    map[3] = 1u;
    CHECK(mblock_moved(&b, mblock_picture(&b, map, 12, 3)), "the clock's block and the one below: moved");
    /* the clock stops (the camera's OSD switched off): the block counts again */
    memset(map, 0, sizeof map);
    for (int i = 0; i < 600; ++i) mblock_picture(&b, map, 12, 3);
    map[2] = 1u;
    CHECK(mblock_moved(&b, mblock_picture(&b, map, 12, 3)), "a block quiet for long counts again");
    /* another shape: nothing learned */
    map[0] = 1u;
    CHECK(mblock_picture(&b, map, 23, 6) == 2 && b.habitual == 0, "another shape starts afresh");
}

/* The CPU's map (mgate_map): a still scene moves no block; a square that
 * appears moves the blocks it covers and none far from it. */
static void test_map(void)
{
    mgate_t g;
    mgate_init(&g, NULL);
    uint32_t map[34];
    int rows, cols;
    CHECK(mgate_map(&g, 4, 4, MGATE_MAP_DELTA, map, 34, &rows, &cols) < 0, "map: nothing learned, none");
    run(&g, 30, -1, 0, 2);
    CHECK(mgate_map(&g, 4, 4, MGATE_MAP_DELTA, map, 34, &rows, &cols) == 0 && rows == 12 && cols == 20,
          "map: 80x48 by 4x4 is 12 x 20 (%d x %d)", rows, cols);
    int still = 0;
    for (int r = 0; r < rows; ++r) still += __builtin_popcount(map[r]);
    CHECK(still == 0, "map: a still noisy scene moves no block (%d)", still);
    /* the square at (300, 150), 60 px: cells x 37..45, y 18..27 of 80x48 */
    scene(300, 150, 2);
    mgate_picture(&g, pic, W, H, W, 1);
    mgate_map(&g, 4, 4, MGATE_MAP_DELTA, map, 34, &rows, &cols);
    int in = (map[5] >> 10) & 1, far = (map[0] & 1) | (map[11] >> 19 & 1);
    CHECK(in && !far, "map: the square's block moved (%d), the corners did not (%d)", in, far);
}

int main(void)
{
    test_map();
    test_blocks();
    test_still_and_moving();
    test_noise_drift();
    test_params();
    test_cost();
    printf("mgate: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
