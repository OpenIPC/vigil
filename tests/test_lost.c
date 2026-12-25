/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_lost.c — lost things (lost.h, src/app/lost_pic.c) on made-up
 * scenes: light that changes, a thing taken and put back, someone in
 * front of it, the camera shaken, day and night, gaps in the recording. */
#define _DEFAULT_SOURCE
#include <math.h>
#include <pthread.h>
#include <time.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lost.h"
#include "lost_job.h"
#include "lost_pic.h"

static int g_fail, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

#define W 320
#define H 180

typedef struct {
    uint8_t y[W * H], u[(W / 2) * (H / 2)], v[(W / 2) * (H / 2)];
} pic_t;

/* the thing: a box at (150, 80) 40 x 30, the drawn box a little larger */
static const lost_box_t g_box = { 146.0f / W, 76.0f / H, 48.0f / W, 38.0f / H };

static uint32_t hash(uint32_t x)
{
    x ^= x >> 16;
    x *= 0x7feb352dU;
    x ^= x >> 15;
    x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}

typedef struct {
    int    thing;               /* the thing on the table */
    float  gain, offset;        /* the light */
    float  shade;               /* a shadow from the left, 0..1 at the left edge */
    int    night;               /* infrared: no colour, other contrast */
    int    dx, dy;              /* the camera shaken */
    int    person;              /* someone in front of the thing */
    int    thing_dx;            /* the thing moved this far right */
    unsigned noise;             /* the sensor's noise, its seed (0: none) */
    int    cu, cv;              /* the thing's colour (0, 0: the scene's) */
    int    wu, wv;              /* the white balance drifted by */
    int    red;                 /* the whole picture red: infrared let in without going to mono */
    float  lamp;                /* a lamp lit at the right of the thing, how bright */
    int    plain;               /* on a plain surface */
    int    white;               /* and that washed out */
} scene_t;

static uint8_t clamp8(float f) { return f < 0 ? 0 : f > 255 ? 255 : (uint8_t)lrintf(f); }

static float base_luma(int x, int y, const scene_t *s)
{
    /* a wall with blocks of texture, a table's edge, the thing */
    float v = 90 + 40.0f * y / H + (float)(hash((uint32_t)(x / 10) * 7919u + (uint32_t)(y / 10)) % 50);
    if (y > 100) v = 150 + (float)(hash((uint32_t)(x / 6) * 31u + (uint32_t)(y / 6) * 17u) % 30);
    if (s->plain) v = 130;
    if (s->white) v = 250;
    int tx = x - s->thing_dx;
    if (s->thing && tx >= 150 && tx < 190 && y >= 80 && y < 110) v = ((tx / 5 + y / 5) & 1) ? 40 : 210;
    if (s->person && x >= 140 && x < 200 && y >= 40 && y < 180) v = 70 + (float)((x * 3 + y) % 23);
    return v;
}

static void render(const scene_t *s, pic_t *p)
{
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            float v = base_luma(x - s->dx, y - s->dy, s);
            if (s->night) v = 0.45f * v + 60;               /* IR: flatter, lit by the camera */
            float shade = 1 - s->shade * (1 - (float)x / W);
            v = v * s->gain * shade + s->offset;
            if (s->lamp > 0) v += s->lamp * expf(-((float)((x - 205) * (x - 205) + (y - 85) * (y - 85))) / 900.0f);
            if (s->noise) v += (float)(hash((uint32_t)(y * W + x) ^ s->noise) % 9) - 4;
            p->y[y * W + x] = clamp8(v);
        }
    for (int i = 0; i < (W / 2) * (H / 2); ++i) {
        int x = i % (W / 2) * 2 - s->dx - s->thing_dx, y = i / (W / 2) * 2 - s->dy;
        int thing = s->thing && x >= 150 && x < 190 && y >= 80 && y < 110;
        int u = 122 + i % 7 + s->wu + (thing ? s->cu : 0) + (s->red ? -25 : 0);
        int v = 130 + i % 5 + s->wv + (thing ? s->cv : 0) + (s->red ? 70 : 0);
        p->u[i] = s->night ? 128 : clamp8((float)u);
        p->v[i] = s->night ? 128 : clamp8((float)v);
    }
}

static lost_sample_t g_s;
static pic_t g_p;

static const lost_sample_t *sample(const scene_t *s)
{
    render(s, &g_p);
    if (lost_pic_sample(g_p.y, W, g_p.u, g_p.v, W / 2, W, H, &g_box, &g_s) < 0) return NULL;
    return &g_s;
}

static scene_t day(void) { return (scene_t){ .thing = 1, .gain = 1, .offset = 0, .noise = 1 }; }

static float score_of(const lost_sample_t *ref, const scene_t *s)
{
    lost_cmp_t c;
    lost_compare(ref, sample(s), &c);
    return c.score;
}

static void test_compare(void)
{
    scene_t s = day();
    lost_sample_t ref = *sample(&s);
    CHECK(ref.valid && !ref.mono, "the reference: a day picture");
    s.noise = 7;
    CHECK(score_of(&ref, &s) < 0.05f, "the same scene, other noise: %.3f", score_of(&ref, &s));
    s.gain = 0.55f;
    s.offset = 25;
    CHECK(score_of(&ref, &s) < 0.1f, "dimmer, lower contrast: %.3f", score_of(&ref, &s));
    s = day();
    s.gain = 1.3f;
    s.offset = -20;
    CHECK(score_of(&ref, &s) < 0.1f, "brighter: %.3f", score_of(&ref, &s));
    s = day();
    s.shade = 0.6f;
    CHECK(score_of(&ref, &s) < 0.1f, "a shadow across the scene: %.3f", score_of(&ref, &s));
    s = day();
    s.dx = 2;
    s.dy = -1;
    CHECK(score_of(&ref, &s) < 0.1f, "the camera shaken 2 px: %.3f", score_of(&ref, &s));
    s = day();
    s.thing = 0;
    CHECK(score_of(&ref, &s) > 0.3f, "the thing taken: %.3f", score_of(&ref, &s));
    s.gain = 0.6f;
    s.offset = 30;
    CHECK(score_of(&ref, &s) > 0.3f, "taken, and the light changed too: %.3f", score_of(&ref, &s));
    /* someone in front of it changes the ring as well: less sure than a
     * thing taken, but still a change (the scan's persistence rules it out) */
    s = day();
    s.person = 1;
    lost_cmp_t c;
    lost_compare(&ref, sample(&s), &c);
    CHECK(c.ring > 0.1f, "someone in front: the ring changes too (%.3f)", c.ring);
    /* night against day: the structure is still the thing's */
    s = day();
    s.night = 1;
    const lost_sample_t *n = sample(&s);
    CHECK(n->mono, "an infrared picture is mono");
    CHECK(lost_structure(&ref, n) > 0.6f, "the thing's shape at night: %.3f", lost_structure(&ref, n));
}

/* Colour, where there is some; and light that falls on one side only. */
static void test_colour(void)
{
    scene_t s = day();
    s.cu = -20;
    s.cv = 45;                                  /* a red thing */
    lost_sample_t ref = *sample(&s);
    CHECK(!ref.mono && !ref.tint && ref.colour, "a red thing in a picture of ordinary colours");
    s.noise = 9;
    CHECK(score_of(&ref, &s) < 0.05f, "the same red thing: %.3f", score_of(&ref, &s));
    s.wu = 9;
    s.wv = -7;
    s.gain = 0.6f;
    CHECK(score_of(&ref, &s) < 0.08f, "the white balance drifted, dimmer: %.3f", score_of(&ref, &s));
    scene_t o = day();
    CHECK(score_of(&ref, &o) > 0.25f, "a grey one of the same shape in its place: %.3f", score_of(&ref, &o));
    o.cu = 45;
    o.cv = -20;
    CHECK(score_of(&ref, &o) > 0.4f, "a blue one: %.3f", score_of(&ref, &o));
    /* a grey thing: its colour says nothing either way */
    s = day();
    ref = *sample(&s);
    s.wu = 12;
    s.wv = 10;
    CHECK(score_of(&ref, &s) < 0.08f, "a grey thing, the white balance drifted: %.3f", score_of(&ref, &s));
    lost_cmp_t c;
    lost_compare(&ref, sample(&s), &c);
    CHECK(c.colour == LOST_NO_COLOUR, "not judged by its colour (%.2f)", c.colour);
    s.thing = 0;
    CHECK(score_of(&ref, &s) > 0.3f, "a grey thing taken: %.3f", score_of(&ref, &s));
    /* a red picture is a mode of its own */
    s = day();
    s.red = 1;
    CHECK(sample(&s)->tint && !sample(&s)->mono, "a picture red all over");

    /* the evening: a fifth of the contrast left, noise over it */
    s = day();
    ref = *sample(&s);
    s.gain = 0.2f;
    s.offset = 8;
    s.noise = 11;
    CHECK(score_of(&ref, &s) < 0.12f, "nearly dark: still there: %.3f", score_of(&ref, &s));
    s.thing = 0;
    CHECK(score_of(&ref, &s) > 0.23f, "nearly dark, taken: %.3f", score_of(&ref, &s));
    /* a lamp lit beside it */
    s = day();
    s.lamp = 160;
    CHECK(score_of(&ref, &s) < 0.12f, "a lamp lit beside it: %.3f", score_of(&ref, &s));
    /* on a plain desk: nothing in the ring but noise */
    s = day();
    s.plain = 1;
    ref = *sample(&s);
    s.noise = 13;
    CHECK(score_of(&ref, &s) < 0.05f, "on a plain desk: %.3f", score_of(&ref, &s));
    s.thing = 0;
    CHECK(score_of(&ref, &s) > 0.25f, "taken from a plain desk: %.3f", score_of(&ref, &s));
    s.white = 1;
    CHECK(score_of(&ref, &s) > 0.25f, "taken, the desk washed out to white: %.3f", score_of(&ref, &s));
}

/* A day of samples a minute apart: `ev(minute, scene)` changes the scene. */
typedef void (*ev_fn)(int minute, scene_t *s);

static int run_day_ref(const scene_t *at0, ev_fn ev, int minutes, int gap_from, int gap_to, lost_cand_t *out, int max, int *switches)
{
    scene_t s = *at0;
    lost_sample_t ref = *sample(&s);
    lost_scan_t *sc = lost_scan_new(&ref, NULL);
    for (int m = 0; m < minutes; ++m) {
        s = day();
        s.noise = (unsigned)m + 3;
        /* the sun: the light through the day, a shadow moving */
        float t = (float)m / minutes;
        s.gain = 0.6f + 0.6f * sinf(3.14159f * t);
        s.offset = 10 * cosf(6.28318f * t);
        s.shade = 0.5f * t;
        if (ev) ev(m, &s);
        uint64_t at = (uint64_t)m * 60 * 1000000ull;
        lost_scan_feed(sc, at, m >= gap_from && m < gap_to ? NULL : sample(&s), NULL);
    }
    int n = lost_scan_result(sc, out, max);
    if (switches) lost_scan_counts(sc, NULL, NULL, switches);
    lost_scan_free(sc);
    return n;
}

static int run_day(ev_fn ev, int minutes, int gap_from, int gap_to, lost_cand_t *out, int max, int *switches)
{
    scene_t s = day();
    return run_day_ref(&s, ev, minutes, gap_from, gap_to, out, max, switches);
}

static void ev_none(int m, scene_t *s) { (void)m; (void)s; }
static void ev_taken(int m, scene_t *s) { if (m >= 600) s->thing = 0; }
static void ev_people(int m, scene_t *s) { if (m % 97 == 5 || m % 211 == 30) s->person = 1; }
static void ev_taken_back(int m, scene_t *s) { if (m >= 300 && m < 700) s->thing = 0; }
static void ev_night(int m, scene_t *s) { if (m < 360 || m >= 1200) s->night = 1; }
static void ev_night_taken(int m, scene_t *s)
{
    ev_night(m, s);
    if (m >= 1300) s->thing = 0;
}
static void ev_taken_at_switch(int m, scene_t *s)
{
    ev_night(m, s);
    if (m >= 1200) s->thing = 0;
}
/* dragged out of the box a pixel a minute: no two samples far apart */
static void ev_slide(int m, scene_t *s) { if (m >= 600) s->thing_dx = m - 600 < 80 ? m - 600 : 80; }
/* every evening red for hours, the lamps on, as a camera with its
 * infrared filter open; taken in the red */
static void ev_red(int m, scene_t *s) { s->red = m < 360 || m >= 1000; }
static void ev_red_taken(int m, scene_t *s)
{
    ev_red(m, s);
    if (m >= 1200) s->thing = 0;
}
static void ev_swapped(int m, scene_t *s)       /* a red thing, from 10:00 a grey one like it */
{
    if (m < 600) {
        s->cu = -20;
        s->cv = 45;
    }
}
static void ev_shaky(int m, scene_t *s)
{
    s->dx = (int)(hash((uint32_t)m) % 5) - 2;
    s->dy = (int)(hash((uint32_t)m * 3u) % 3) - 1;
}

static void test_scan(void)
{
    lost_cand_t c[LOST_CAND_MAX];
    int sw = 0;
    int n = run_day(ev_none, 1440, -1, -1, c, LOST_CAND_MAX, NULL);
    CHECK(n == 0, "a day of light, nothing taken: no change (%d, first %d at %llu)", n, n ? c[0].kind : 0,
          n ? (unsigned long long)c[0].after_us / 60000000ull : 0ull);
    n = run_day(ev_shaky, 1440, -1, -1, c, LOST_CAND_MAX, NULL);
    CHECK(n == 0, "a shaky camera: no change (%d)", n);
    n = run_day(ev_people, 1440, -1, -1, c, LOST_CAND_MAX, NULL);
    CHECK(n == 0, "people passing in front: no change (%d)", n);
    n = run_day(ev_taken, 1440, -1, -1, c, LOST_CAND_MAX, NULL);
    CHECK(n == 1 && c[0].kind == LOST_GONE && c[0].before_us == 599 * 60000000ull && c[0].after_us == 600 * 60000000ull &&
              !c[0].gap, "taken at 10:00: gone between 9:59 and 10:00 (%d: %d %llu..%llu)", n, n ? c[0].kind : 0,
          n ? (unsigned long long)c[0].before_us / 60000000ull : 0ull,
          n ? (unsigned long long)c[0].after_us / 60000000ull : 0ull);
    n = run_day(ev_slide, 1440, -1, -1, c, LOST_CAND_MAX, NULL);
    CHECK(n == 1 && c[0].kind == LOST_GONE && c[0].after_us >= 600 * 60000000ull && c[0].after_us <= 660 * 60000000ull,
          "dragged out slowly: gone within the hour it went (%d: %llu)", n,
          n ? (unsigned long long)c[0].after_us / 60000000ull : 0ull);
    n = run_day(ev_taken_back, 1440, -1, -1, c, LOST_CAND_MAX, NULL);
    int gone = -1, back = -1;
    for (int i = 0; i < n; ++i) {
        if (c[i].kind == LOST_GONE) gone = i;
        if (c[i].kind == LOST_BACK) back = i;
    }
    CHECK(n == 2 && gone >= 0 && back >= 0 && c[gone].after_us == 300 * 60000000ull &&
              c[back].after_us == 700 * 60000000ull, "taken at 5:00, back at 11:40 (%d)", n);
    CHECK(gone == 0, "the thing gone first in the list");
    /* taken in a gap of the recording */
    n = run_day(ev_taken, 1440, 590, 620, c, LOST_CAND_MAX, NULL);
    CHECK(n == 1 && c[0].kind == LOST_GONE && c[0].gap && c[0].before_us == 589 * 60000000ull &&
              c[0].after_us == 620 * 60000000ull, "taken during a gap: said, around it (%d)", n);
    /* night and day: the thing there throughout */
    n = run_day(ev_night, 1440, -1, -1, c, LOST_CAND_MAX, &sw);
    CHECK(n == 0 && sw == 2, "night, day, night with the thing there: no change (%d, %d switches)", n, sw);
    /* taken at night, the night's reference taken at the evening's switch */
    n = run_day(ev_night_taken, 1440, -1, -1, c, LOST_CAND_MAX, NULL);
    CHECK(n == 1 && c[0].kind == LOST_GONE && c[0].mono && c[0].after_us == 1300 * 60000000ull,
          "taken at night: gone at 21:40 (%d)", n);
    /* taken just as the night came: the two modes are not compared, but
     * the box's shape changed across it */
    n = run_day(ev_taken_at_switch, 1440, -1, -1, c, LOST_CAND_MAX, NULL);
    CHECK(n >= 1 && c[0].kind == LOST_MODE && c[0].after_us == 1200 * 60000000ull,
          "taken at the switch: a change across it (%d, %d)", n, n ? c[0].kind : 0);
    /* red at night: a mode of its own, with its own reference */
    n = run_day(ev_red, 1440, -1, -1, c, LOST_CAND_MAX, &sw);
    CHECK(n == 0 && sw == 2, "red at night, the thing there: no change (%d, %d switches)", n, sw);
    n = run_day(ev_red_taken, 1440, -1, -1, c, LOST_CAND_MAX, NULL);
    CHECK(n == 1 && c[0].kind == LOST_GONE && !c[0].mono && c[0].after_us == 1200 * 60000000ull,
          "taken in the red: gone at 20:00 (%d)", n);
    /* another one of another colour in its place */
    scene_t red = day();
    red.cu = -20;
    red.cv = 45;
    n = run_day_ref(&red, ev_swapped, 1440, -1, -1, c, LOST_CAND_MAX, NULL);
    CHECK(n == 1 && c[0].kind == LOST_GONE && c[0].after_us == 600 * 60000000ull,
          "a grey one put in its place at 10:00: gone (%d)", n);
}

static void test_edges(void)
{
    /* a box at the picture's corner: the ring partly outside */
    lost_box_t corner = { 0, 0, 0.2f, 0.2f };
    scene_t s = day();
    render(&s, &g_p);
    lost_sample_t a;
    CHECK(lost_pic_sample(g_p.y, W, g_p.u, g_p.v, W / 2, W, H, &corner, &a) == 0, "a box in the corner");
    int outside = 0;
    for (int i = 0; i < LOST_G * LOST_G; ++i) outside += !a.in[i];
    CHECK(outside > 0 && a.in[LOST_OFF * LOST_G + LOST_OFF], "its ring partly outside, the box inside (%d)", outside);
    lost_cmp_t c;
    lost_compare(&a, &a, &c);
    CHECK(c.score == 0 && c.dx == 0 && c.dy == 0, "a sample against itself: 0");
    lost_box_t none = { 0.5f, 0.5f, 0, 0.1f };
    CHECK(lost_pic_sample(g_p.y, W, g_p.u, g_p.v, W / 2, W, H, &none, &a) < 0, "a box of no size: refused");
    /* a tiny box (a key on a desk): a cell under a pixel */
    lost_box_t tiny = { 0.5f, 0.5f, 6.0f / W, 5.0f / H };
    CHECK(lost_pic_sample(g_p.y, W, g_p.u, g_p.v, W / 2, W, H, &tiny, &a) == 0 && a.valid, "a tiny box");
    /* no colour planes: taken as colour */
    CHECK(lost_pic_sample(g_p.y, W, NULL, NULL, 0, W, H, &g_box, &a) == 0 && !a.mono, "no chroma: colour");
    CHECK(lost_scan_new(NULL, NULL) == NULL, "no reference: no scan");

    lost_box_t b;
    uint8_t by[4];
    CHECK(lost_box_parse("1020304a", &b) == 0, "a box's hex");
    lost_box_bytes(&b, by);
    CHECK(by[0] == 0x10 && by[1] == 0x20 && by[2] == 0x30 && by[3] == 0x4a, "and back");
    CHECK(lost_box_parse("10203000", &b) < 0 && lost_box_parse("f0200030", &b) < 0 && lost_box_parse("1020304", &b) < 0 &&
              lost_box_parse("1020304g", &b) < 0, "no size, past the edge, short, not hex: refused");
}

/* ---- the job, against a made-up recording ------------------------------------------------- */

#define GOP_US   (2ull * 1000000ull)
#define DAY_US   (86400ull * 1000000ull)
static uint64_t g_taken_us;             /* the thing taken then (0: never) */
static uint64_t g_gap_from, g_gap_to;   /* nothing recorded */
static int      g_decodes, g_fail_all;
static unsigned g_room = 1;             /* how many times smaller the memory asks for */
static int      g_chosen, g_other_size; /* pictures whose size was left open; not of the reference's */
static pthread_mutex_t g_fake_mu = PTHREAD_MUTEX_INITIALIZER;

static int fake_sampler(int cam1, int stream, uint64_t at, uint64_t within, const lost_box_t *box, lost_sample_t *out,
                        uint64_t *key_us, unsigned *w, unsigned *h, unsigned *shrink, char *err, size_t cap)
{
    (void)cam1;
    if (g_fail_all) {
        snprintf(err, cap, "no decoder free");
        return -1;
    }
    if (at >= DAY_US) return 1;
    uint64_t k = (at + GOP_US - 1) / GOP_US * GOP_US;           /* the first keyframe from `at` */
    if (k >= at + within || k >= DAY_US) k = at / GOP_US * GOP_US;   /* else the one holding it */
    if (k >= g_gap_from && k < g_gap_to) return 1;
    pthread_mutex_lock(&g_fake_mu);
    ++g_decodes;
    if (!*shrink) *shrink = g_room, ++g_chosen;
    else g_other_size += *shrink != g_room;
    scene_t s = day();
    s.noise = (unsigned)(k / GOP_US) + 5;
    double t = (double)k / DAY_US;
    s.gain = (float)(0.6 + 0.6 * sin(3.14159 * t));
    s.shade = (float)(0.5 * t);
    if (g_taken_us && k >= g_taken_us) s.thing = 0;
    render(&s, &g_p);
    int rc = lost_pic_sample(g_p.y, W, g_p.u, g_p.v, W / 2, W, H, box, out);
    pthread_mutex_unlock(&g_fake_mu);
    *key_us = k;
    *w = stream ? 320 : 1280;
    *h = stream ? 180 : 720;
    return rc < 0 ? -1 : 0;
}

static void wait_job(lost_status_t *st)
{
    for (int i = 0; i < 6000; ++i) {
        lost_job_status(st);
        if (st->state != LOST_RUNNING) return;
        struct timespec ts = { 0, 10 * 1000000L };
        nanosleep(&ts, NULL);
    }
}

static void test_job(void)
{
    lost_req_t r = { .cam1 = 1, .stream = -1, .at_us = 3600ull * 1000000ull, .box = g_box, .from_us = 0,
                     .to_us = DAY_US, .step_us = 60ull * 1000000ull };
    char err[160];
    CHECK(lost_job_start(&r, err, sizeof err) < 0 && strstr(err, "cannot decode"), "no sampler: refused (%s)", err);
    lost_job_set_sampler(fake_sampler);
    lost_req_t bad = r;
    bad.to_us = 0;
    CHECK(lost_job_start(&bad, err, sizeof err) < 0, "to before from: refused");
    bad = r;
    bad.step_us = 1000000ull;
    CHECK(lost_job_start(&bad, err, sizeof err) < 0, "a step of 1 s: refused");
    bad = r;
    bad.box.x = 0.9f;
    CHECK(lost_job_start(&bad, err, sizeof err) < 0, "a box past the edge: refused");

    /* taken at 10:00:37: found between the keyframes round it */
    g_taken_us = (600ull * 60 + 37) * 1000000ull;
    g_decodes = 0;
    lost_status_t st;
    CHECK(lost_job_start(&r, err, sizeof err) == 0, "started (%s)", err);
    CHECK(lost_job_start(&r, err, sizeof err) < 0 && strstr(err, "already"), "a second one: refused");
    wait_job(&st);
    CHECK(st.state == LOST_DONE && st.done == 1440 && st.total == 1440, "done, every step (%s %d/%d: %s)",
          lost_state_name(st.state), st.done, st.total, st.err);
    CHECK(st.stream == 1 && st.pic_w == 320, "the box big enough on the sub-stream: searched there (%d)", st.stream);
    CHECK(st.n_cand == 1 && st.cand[0].kind == LOST_GONE, "one change: gone (%d)", st.n_cand);
    if (st.n_cand >= 1)
        CHECK(st.cand[0].before_us == 600ull * 60 * 1000000ull + 36 * 1000000ull &&
                  st.cand[0].after_us == 600ull * 60 * 1000000ull + 38 * 1000000ull,
              "placed to the keyframes round 10:00:37 (%.0f..%.0f s)", st.cand[0].before_us / 1e6,
              st.cand[0].after_us / 1e6);
    CHECK(st.decoded < 1440 + 2 + LOST_REFINE_KEYS, "keyframes decoded: %d", st.decoded);

    /* steps of half an hour, as in a search of a month: still placed to
     * the keyframe */
    lost_req_t wide = r;
    wide.step_us = 1800ull * 1000000ull;
    g_room = 2;                         /* and short of memory for whole pictures at its start */
    g_chosen = g_other_size = 0;
    CHECK(lost_job_start(&wide, err, sizeof err) == 0, "steps of half an hour");
    wait_job(&st);
    CHECK(g_chosen == 1 && g_other_size == 0, "every picture as small as the first: %d chosen, %d of another size",
          g_chosen, g_other_size);
    g_room = 1;
    CHECK(st.state == LOST_DONE && st.n_cand == 1 && st.cand[0].after_us - st.cand[0].before_us <= 2 * GOP_US &&
              st.cand[0].after_us == (600ull * 60 + 38) * 1000000ull,
          "placed to the keyframe all the same (%d: %.0f..%.0f s)", st.n_cand, st.cand[0].before_us / 1e6,
          st.cand[0].after_us / 1e6);
    /* nothing recorded in the stretch: no answer, not "no change" */
    lost_req_t none = r;
    none.from_us = DAY_US;
    none.to_us = DAY_US + 7200ull * 1000000ull;
    CHECK(lost_job_start(&none, err, sizeof err) == 0, "a stretch without a recording");
    wait_job(&st);
    CHECK(st.state == LOST_FAILED && strstr(st.err, "nothing recorded"), "failed: %s", st.err);

    /* a small box: the main stream */
    lost_req_t small = r;
    small.box = (lost_box_t){ 0.5f, 0.5f, 0.02f, 0.02f };
    small.to_us = 3600ull * 1000000ull;
    CHECK(lost_job_start(&small, err, sizeof err) == 0, "a small box");
    wait_job(&st);
    CHECK(st.state == LOST_DONE && st.stream == 0, "searched on the main stream (%d)", st.stream);

    /* taken in a gap */
    g_gap_from = 590ull * 60 * 1000000ull;
    g_gap_to = 610ull * 60 * 1000000ull;
    CHECK(lost_job_start(&r, err, sizeof err) == 0, "again, with a gap");
    wait_job(&st);
    CHECK(st.state == LOST_DONE && st.n_cand == 1 && st.cand[0].gap && st.gaps == 1,
          "gone during the gap: said (%d, gap %d, gaps %d)", st.n_cand, st.n_cand ? st.cand[0].gap : -1, st.gaps);
    g_gap_from = g_gap_to = 0;

    /* cancelled */
    g_taken_us = 0;
    lost_req_t month = r;
    month.to_us = 30 * DAY_US;
    month.step_us = 2 * 1000000ull;
    CHECK(lost_job_start(&month, err, sizeof err) == 0, "a long one");
    lost_job_cancel();
    wait_job(&st);
    CHECK(st.state == LOST_CANCELLED, "cancelled (%s)", lost_state_name(st.state));

    /* a decoder that decodes nothing */
    g_fail_all = 1;
    CHECK(lost_job_start(&r, err, sizeof err) == 0, "no decoder");
    wait_job(&st);
    CHECK(st.state == LOST_FAILED && strstr(st.err, "no decoder"), "failed, said why (%s: %s)",
          lost_state_name(st.state), st.err);
    g_fail_all = 0;
    lost_job_stop();
}

int main(void)
{
    test_compare();
    test_colour();
    test_scan();
    test_edges();
    test_job();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
