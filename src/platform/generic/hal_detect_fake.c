/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_detect_fake.c — hal_detect.h on the generic platform: no engine, but
 * with VIGIL_FAKE_DETECT set in the environment it behaves as one, so the
 * recorder's detection (scheduler, events, Recorder events) runs in tests
 * and on a PC:
 *
 *   VIGIL_FAKE_DETECT=1          a person in the middle of every channel's
 *                                picture for 3 s of every 6 (from its 1st
 *                                access unit), a look costing 15.3 ms of
 *                                "engine" (YOLOv8n's on NT98332) and
 *                                taking that long
 *   VIGIL_FAKE_DETECT=<kinds>    the same with those kinds in turn: a
 *                                comma list of person, vehicle, animal
 *
 * Without it, as hal_detect_none.c. */
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hal_detect.h"

#define CH_MAX   64
#define LOOK_US  15300u

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    int                open;
    unsigned long long aus, aus_looked;
    long long          first_ms;
} g_ch[CH_MAX];
static unsigned long long g_busy_us, g_looks;

static long long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* The kinds it pretends to find, in turn; 0 when it is off. */
static unsigned fake_kinds(void)
{
    const char *e = getenv("VIGIL_FAKE_DETECT");
    if (!e || !*e || !strcmp(e, "0")) return 0;
    unsigned k = 0;
    if (strstr(e, "person")) k |= HAL_DET_PERSON;
    if (strstr(e, "vehicle")) k |= HAL_DET_VEHICLE;
    if (strstr(e, "animal")) k |= HAL_DET_ANIMAL;
    return k ? k : HAL_DET_PERSON;
}

void hal_det_caps(hal_det_caps_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!fake_kinds()) return;
    out->kinds = HAL_DET_PERSON | HAL_DET_VEHICLE | HAL_DET_ANIMAL;
    for (int i = 0; i < 3; ++i) out->look_us[i] = LOOK_US;
    out->budget_us = 1000000;
    out->max_channels = CH_MAX;
    out->in_w = 640;
    out->in_h = 384;
}

int hal_det_open(int ch, vg_codec_t codec, const vg_stream_info_t *si)
{
    (void)codec, (void)si;
    if (ch < 0 || ch >= CH_MAX || !fake_kinds()) return -1;
    pthread_mutex_lock(&g_lock);
    memset(&g_ch[ch], 0, sizeof g_ch[ch]);
    g_ch[ch].open = 1;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

int hal_det_send(int ch, const vg_au_t *au)
{
    if (ch < 0 || ch >= CH_MAX || !au) return -1;
    pthread_mutex_lock(&g_lock);
    int rc = -1;
    if (g_ch[ch].open) {
        if (!g_ch[ch].aus) g_ch[ch].first_ms = now_ms();
        ++g_ch[ch].aus;
        rc = 0;
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

void hal_det_reset(int ch)
{
    if (ch < 0 || ch >= CH_MAX) return;
    pthread_mutex_lock(&g_lock);
    g_ch[ch].aus_looked = g_ch[ch].aus;
    pthread_mutex_unlock(&g_lock);
}

void hal_det_close(int ch)
{
    if (ch < 0 || ch >= CH_MAX) return;
    pthread_mutex_lock(&g_lock);
    memset(&g_ch[ch], 0, sizeof g_ch[ch]);
    pthread_mutex_unlock(&g_lock);
}

int hal_det_look(int ch, unsigned kinds, int min_score, hal_det_result_t *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof *out);
    unsigned fk = fake_kinds();
    if (ch < 0 || ch >= CH_MAX || !fk) return -1;
    pthread_mutex_lock(&g_lock);
    if (!g_ch[ch].open) {
        pthread_mutex_unlock(&g_lock);
        return -1;
    }
    if (g_ch[ch].aus == g_ch[ch].aus_looked) {
        pthread_mutex_unlock(&g_lock);
        return 1;
    }
    g_ch[ch].aus_looked = g_ch[ch].aus;
    long long since = now_ms() - g_ch[ch].first_ms;
    pthread_mutex_unlock(&g_lock);
    struct timespec d = { 0, (long)LOOK_US * 1000 };
    nanosleep(&d, NULL);
    pthread_mutex_lock(&g_lock);
    g_busy_us += LOOK_US;
    ++g_looks;
    pthread_mutex_unlock(&g_lock);
    out->engine_us = LOOK_US;
    /* on for 3 s of every 6; the kinds asked for and pretended, in turn */
    long long period = since / 6000;
    if (since % 6000 >= 3000 || min_score > 80) return 0;
    unsigned want = kinds & fk;
    if (!want) return 0;
    unsigned k = 0;
    for (int i = 0, n = 0; i < HAL_DET_KINDS; ++i)
        if (want & (1u << i) && n++ == (int)(period % __builtin_popcount(want))) k = 1u << i;
    static const char *const label[] = { "person", "car", "dog" };
    hal_det_obj_t *o = &out->obj[out->n++];
    o->kind = k;
    o->score = 80;
    o->x = 0.4f, o->y = 0.3f, o->w = 0.2f, o->h = 0.5f;
    strncpy(o->label, label[__builtin_ctz(k)], sizeof o->label - 1);
    return 0;
}

void hal_det_stats(hal_det_stats_t *out)
{
    if (!out) return;
    pthread_mutex_lock(&g_lock);
    out->busy_us = g_busy_us;
    out->looks = g_looks;
    pthread_mutex_unlock(&g_lock);
}
