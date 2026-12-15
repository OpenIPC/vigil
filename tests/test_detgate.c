/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_detgate.c — the gate before the recorder's look (src/core/detgate.h):
 * a camera's alarms decide once it has sent one, with a tail after each;
 * a lost or long-quiet origin falls back to the platform's measure; no
 * measure means no gate; a forced cycle never leaves more than force_ms
 * without a look, and ends; activity (something new or moved) keeps the
 * looks going, a parked car does not. */
#include <stdio.h>
#include <string.h>

#include "channel.h"
#include "detgate.h"

static int g_fail, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* The platform as the gate sees it: `moving` its measure's answer (-1: it
 * has none), `found` the box a look finds (NULL: nothing). */
typedef struct {
    int          moving;
    const float *found;
    int          looks, skips, measures;
} plat_t;

/* One picture at `now`, as recdet's worker runs it. 1 looked at, 0 skipped. */
static int picture(detgate_t *g, plat_t *pl, int64_t now)
{
    int measure = 0;
    int want = detgate_want(g, now, &measure);
    if (want == DETGATE_SKIP) {
        detgate_skipped(g);
        ++pl->skips;
        return 0;
    }
    if (want == DETGATE_IF_MOVING || measure) {
        ++pl->measures;
        detgate_measured(g, pl->moving, now);
        if (want == DETGATE_IF_MOVING && pl->moving == 0) {
            detgate_skipped(g);
            ++pl->skips;
            return 0;
        }
    }
    float box[1][4];
    if (pl->found) memcpy(box[0], pl->found, sizeof box[0]);
    detgate_looked(g, (const float (*)[4])box, pl->found ? 1 : 0, now);
    ++pl->looks;
    return 1;
}

/* `n` pictures at 4 a second from *t: how many were looked at. */
static int run(detgate_t *g, plat_t *pl, int n, int64_t *t)
{
    int looked = 0;
    for (int i = 0; i < n; ++i, *t += 250) looked += picture(g, pl, *t);
    return looked;
}

/* No alarms, no measure: every picture looked at. */
static void test_ungated(void)
{
    detgate_t g;
    detgate_init(&g, NULL);
    plat_t pl = { .moving = -1 };
    int64_t t = 1000;
    CHECK(run(&g, &pl, 40, &t) == 40, "no measure, no alarms: every picture looked at (%d)", pl.looks);
    CHECK(detgate_by(&g, t) == DETGATE_BY_NONE, "decided by nothing");
    CHECK(pl.measures == 1, "the measure asked for once, then not (%d)", pl.measures);
    /* a minute on, asked again: a module loaded since */
    t += 61000;
    pl.moving = 0;
    run(&g, &pl, 20, &t);
    CHECK(detgate_by(&g, t) == DETGATE_BY_MOTION, "the measure found later is used");
}

/* The platform's measure: still pictures skipped, a forced cycle of 2
 * every 3 s, never longer without a look; moving pictures looked at. */
static void test_measure_and_forced(void)
{
    detgate_t g;
    detgate_init(&g, NULL);
    plat_t pl = { .moving = 0 };
    int64_t t = 1000;
    run(&g, &pl, 20, &t);
    int looked = run(&g, &pl, 120, &t);
    /* at 4 a second: 2 looks in 13 pictures (the cycle's, then 3 s) */
    CHECK(looked >= 16 && looked <= 22, "a still scene: forced cycles look at %d of 120", looked);
    CHECK(pl.measures == 140, "every picture measured, forced ones too (%d)", pl.measures);
    int64_t last = g.last_look_ms;
    for (int i = 0; i < 40; ++i, t += 250)
        if (picture(&g, &pl, t)) {
            CHECK(t - last <= g.p.force_ms + 250, "a look at most force_ms after the last (%lld ms)", (long long)(t - last));
            last = t;
        }
    pl.moving = 1;
    CHECK(run(&g, &pl, 20, &t) == 20, "moving pictures: all looked at");
    CHECK(g.looked[DETGATE_WHY_MOVING] > 0 && g.looked[DETGATE_WHY_FORCED] > 0, "counted by why");
}

/* A cycle is its force_frames looks, whatever let each through. */
static void test_cycle_ends(void)
{
    detgate_t g;
    detgate_init(&g, NULL);
    plat_t pl = { .moving = 0 };
    int64_t t = 1000;
    run(&g, &pl, 20, &t);
    g.force_left = 0;
    t += g.p.force_ms + 500;            /* stale: the next picture starts a cycle */
    pl.moving = 1;
    run(&g, &pl, 1, &t);
    CHECK(g.force_left == g.p.force_frames - 1, "a moving look counts toward the cycle (%d left)", g.force_left);
    pl.moving = 0;
    int still = run(&g, &pl, 4, &t);
    CHECK(still == g.p.force_frames - 1 && g.force_left == 0, "the cycle's rest, then done (%d looked, %d left)", still,
          g.force_left);
}

/* Something new or moved keeps the looks going; the same box (a parked
 * car) does not. */
static void test_activity(void)
{
    detgate_t g;
    detgate_init(&g, NULL);
    plat_t pl = { .moving = 0 };
    int64_t t = 1000;
    run(&g, &pl, 20, &t);
    float car[4] = { 0.1f, 0.5f, 0.2f, 0.15f };
    pl.found = car;
    run(&g, &pl, 40, &t);               /* its first sighting is new: activity once */
    int parked = run(&g, &pl, 40, &t);
    CHECK(parked <= 20, "a parked car found in place: the cycles only (%d of 40)", parked);
    /* a person walking: a new box each look */
    detgate_init(&g, NULL);
    pl = (plat_t){ .moving = 0 };
    t = 1000;
    run(&g, &pl, 20, &t);
    int walking = 0;
    float person[4] = { 0.0f, 0.3f, 0.06f, 0.2f };
    pl.found = person;
    for (int i = 0; i < 20; ++i, t += 250) {
        walking += picture(&g, &pl, t);
        person[0] += 0.05f;             /* its own width a step or so */
    }
    CHECK(walking >= 14, "someone walking keeps the looks going (%d of 20)", walking);
    CHECK(g.active > 0, "counted as activity (%llu)", g.active);
}

/* Alarms: once proven, they decide; a tail after each; the platform's
 * measure is not asked. */
static void test_alarms(void)
{
    detgate_t g;
    detgate_init(&g, NULL);
    plat_t pl = { .moving = 1 };        /* the measure would say "moving" every time */
    int64_t t = 1000;
    run(&g, &pl, 8, &t);
    CHECK(detgate_by(&g, t) == DETGATE_BY_MOTION, "before any alarm: the measure");
    /* an end alone (a lost origin's) proves nothing */
    detgate_alarm(&g, 0, t);
    CHECK(detgate_by(&g, t) == DETGATE_BY_MOTION, "an end alone: still the measure");
    detgate_alarm(&g, CH_EV_MOTION, t);
    CHECK(detgate_by(&g, t) == DETGATE_BY_ALARMS, "a start: the alarms decide");
    int m0 = pl.measures;
    CHECK(run(&g, &pl, 12, &t) == 12, "while the alarm is on: every picture");
    detgate_alarm(&g, 0, t);
    int tail = run(&g, &pl, 12, &t);    /* 3 s after the end */
    CHECK(tail == 12, "the tail: 3 s after the end looked at (%d of 12)", tail);
    int quiet = run(&g, &pl, 120, &t);
    CHECK(quiet >= 16 && quiet <= 22, "quiet: the forced cycles only (%d of 120)", quiet);
    CHECK(pl.measures == m0, "the measure not asked while alarms decide (%d)", pl.measures - m0);
    /* a smart event counts as much as motion */
    detgate_alarm(&g, CH_EV_HUMAN, t);
    CHECK(run(&g, &pl, 4, &t) == 4, "a person the camera saw: looked at");
    detgate_alarm(&g, 0, t);
}

/* A camera that sends only what it recognised (a person, a plate) is not
 * trusted to say nothing moves: the measure decides, and its alarms are
 * looked at while held and for the tail. */
static void test_recognitions_only(void)
{
    detgate_t g;
    detgate_init(&g, NULL);
    plat_t pl = { .moving = 0 };
    int64_t t = 1000;
    run(&g, &pl, 8, &t);
    detgate_alarm(&g, CH_EV_HUMAN, t);
    CHECK(detgate_by(&g, t) == DETGATE_BY_MOTION, "a person alone: still the measure");
    int m0 = pl.measures;
    CHECK(run(&g, &pl, 8, &t) == 8, "while the camera's person is held: looked at");
    CHECK(pl.measures - m0 == 8, "and measured, its reference kept fresh (%d)", pl.measures - m0);
    detgate_alarm(&g, 0, t);
    CHECK(detgate_by(&g, t) == DETGATE_BY_MOTION, "its end proves nothing either");
    CHECK(run(&g, &pl, 12, &t) == 12, "the tail looked at");
    int quiet = run(&g, &pl, 120, &t);
    CHECK(quiet >= 16 && quiet <= 22, "then the measure: the forced cycles only (%d of 120)", quiet);
    pl.moving = 1;
    CHECK(run(&g, &pl, 8, &t) == 8, "a car it does not report, moving: looked at");
    /* a motion alarm then proves it */
    detgate_alarm(&g, CH_EV_MOTION | CH_EV_HUMAN, t);
    CHECK(detgate_by(&g, t) == DETGATE_BY_ALARMS, "motion: the alarms decide");
    detgate_alarm(&g, CH_EV_HUMAN, t + 100);
    CHECK(detgate_by(&g, t + 100) == DETGATE_BY_ALARMS, "motion ended, a person held: still the alarms");
}

/* A vehicle only just seen for its plate: the next pictures looked at,
 * still or not, then the measure again. */
static void test_keep(void)
{
    detgate_t g;
    detgate_init(&g, NULL);
    plat_t pl = { .moving = 0 };
    int64_t t = 1000;
    run(&g, &pl, 8, &t);
    CHECK(run(&g, &pl, 4, &t) == 0, "still: skipped");
    detgate_keep(&g);
    CHECK(run(&g, &pl, 2, &t) == 2, "kept: the next two looked at");
    CHECK(run(&g, &pl, 4, &t) == 0, "then skipped again");
}

/* The origin lost: the measure again, until the next alarm. Quiet for
 * alarm_trust_ms: the measure again too. */
static void test_alarm_loss(void)
{
    detgate_t g;
    detgate_init(&g, NULL);
    plat_t pl = { .moving = 0 };
    int64_t t = 1000;
    detgate_alarm(&g, CH_EV_MOTION, t);
    run(&g, &pl, 4, &t);
    detgate_alarm_lost(&g);
    CHECK(detgate_by(&g, t) == DETGATE_BY_MOTION, "lost: back to the measure");
    pl.moving = 1;
    int m0 = pl.measures;
    CHECK(run(&g, &pl, 8, &t) == 8 && pl.measures - m0 == 8, "the measure's motion looked at");
    detgate_alarm(&g, CH_EV_MOTION, t);
    detgate_alarm(&g, 0, t + 500);
    CHECK(detgate_by(&g, t) == DETGATE_BY_ALARMS, "an alarm again: the alarms decide");
    /* quiet for longer than alarm_trust_ms */
    t += g.p.alarm_trust_ms + 1000;
    CHECK(detgate_by(&g, t) == DETGATE_BY_MOTION, "quiet too long: the measure checks again");
    /* an alarm held for longer than that is still trusted */
    detgate_alarm(&g, CH_EV_MOTION, t);
    t += g.p.alarm_trust_ms + 1000;
    CHECK(detgate_by(&g, t) == DETGATE_BY_ALARMS, "an alarm held long: still the alarms");
}

int main(void)
{
    test_ungated();
    test_measure_and_forced();
    test_cycle_ends();
    test_activity();
    test_alarms();
    test_alarm_loss();
    test_recognitions_only();
    test_keep();
    printf("detgate: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
