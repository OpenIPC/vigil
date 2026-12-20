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
 *                                comma list of person, vehicle, animal;
 *                                with plate, a camera read for plates
 *                                also reads A123BC77 (RU) while it is on:
 *                                in its looks where they are of its main
 *                                stream, else (looks of the sub-stream)
 *                                they want a keyframe of the main stream,
 *                                and each one handed to hal_det_plate
 *                                reads it
 *
 *   ...,noface                   as a board without the face model
 *   ...,noroom                   as a board whose memory set aside for
 *                                detection holds no plates (an NT98321's
 *                                beside its analog inputs): plates not
 *                                offered, and why
 *
 * Faces are pretended as a board with the face model finds them: asked
 * for, a person's look also finds a face on the top of the person's box
 * (its "engine" time 1.8 ms more), and its pictures (hal_det_still) are a
 * grey frame and crop with the face lighter.
 *
 * Without it, as hal_detect_none.c. */
#include <pthread.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "hal_detect.h"
#include "models.h"

#define CH_MAX   64
#define LOOK_US  15300u
#define FACE_US  1800u         /* a face stage of one person: NUE2 and yunet-160x160 (NT98332) */
#define FW       640
#define FH       384
#define PLATE_US 16700u        /* a plate stage: spotter, STN, recognizer (NT98566) */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    int                open;
    unsigned long long aus, aus_looked;
    long long          first_ms;
    int                face;        /* its last look found a face (out->obj[face_obj]) */
    int                face_obj;
    unsigned           w, h;        /* the stream looked at */
    unsigned           pf_w, pf_h;  /* its main stream's (hal_det_plate_frame) */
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
    if (!k) k = HAL_DET_PERSON;
    if (strstr(e, "plate")) k |= HAL_DET_PLATE;
    return k;
}

void hal_det_caps(hal_det_caps_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!fake_kinds()) return;
    const char *e = getenv("VIGIL_FAKE_DETECT");
    out->kinds = HAL_DET_PERSON | HAL_DET_VEHICLE | HAL_DET_ANIMAL | (strstr(e, "noface") ? 0 : HAL_DET_FACE) |
                 (fake_kinds() & HAL_DET_PLATE);
    if (strstr(e, "noroom")) {
        out->kinds &= ~(unsigned)HAL_DET_PLATE;
        models_plate_why("", 1, 0, 52u << 10, 64u << 10, 0, out->why_plate, sizeof out->why_plate);
        /* the 52 MiB set aside, the detector's network and two channels in it */
        out->mem_kb = 52u << 10;
        out->mem_used_kb[HAL_DET_MEM_DETECT] = 14u << 10;
    }
    for (int i = 0; i < 3; ++i) out->look_us[i] = LOOK_US;
    out->look_us[4] = FACE_US;
    if (out->kinds & HAL_DET_PLATE) out->look_us[3] = PLATE_US;
    /* faces' likeness, made up (hal_det_face_embed): VIGIL_FAKE_DETECT=..embed.. */
    out->face_embed = (out->kinds & HAL_DET_FACE) && strstr(e, "embed");
    if (!out->face_embed) snprintf(out->why_embed, sizeof out->why_embed, "No face embedding model on this recorder");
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
    unsigned pw = g_ch[ch].pf_w, ph = g_ch[ch].pf_h;
    memset(&g_ch[ch], 0, sizeof g_ch[ch]);
    g_ch[ch].open = 1;
    g_ch[ch].w = si ? si->width : 0;
    g_ch[ch].h = si ? si->height : 0;
    g_ch[ch].pf_w = pw;
    g_ch[ch].pf_h = ph;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

void hal_det_plate_frame(int ch, unsigned w, unsigned h)
{
    if (ch < 0 || ch >= CH_MAX) return;
    pthread_mutex_lock(&g_lock);
    g_ch[ch].pf_w = w;
    g_ch[ch].pf_h = h;
    pthread_mutex_unlock(&g_lock);
}

/* The plate it reads. */
static void fake_plate(hal_det_result_t *out)
{
    hal_det_obj_t *p = &out->obj[out->n++];
    p->kind = HAL_DET_PLATE;
    p->score = 93;
    p->x = 0.45f, p->y = 0.7f, p->w = 0.08f, p->h = 0.03f;
    strncpy(p->label, "ru", sizeof p->label - 1);
    strncpy(p->plate, "A123BC77", sizeof p->plate - 1);
}

int hal_det_plate(int ch, vg_codec_t codec, const vg_stream_info_t *si, const vg_au_t *key, long long at_ms,
                  hal_det_result_t *out)
{
    (void)codec, (void)si, (void)at_ms;
    if (!out) return -1;
    memset(out, 0, sizeof *out);
    if (ch < 0 || ch >= CH_MAX || !key || !key->key || !(fake_kinds() & HAL_DET_PLATE)) return -1;
    struct timespec d = { 0, (long)PLATE_US * 1000 };
    nanosleep(&d, NULL);
    fake_plate(out);
    pthread_mutex_lock(&g_lock);
    g_busy_us += PLATE_US;
    pthread_mutex_unlock(&g_lock);
    out->engine_us = PLATE_US;
    return 0;
}

void hal_det_plate_close(void) {}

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
    unsigned pw = g_ch[ch].pf_w, ph = g_ch[ch].pf_h;
    memset(&g_ch[ch], 0, sizeof g_ch[ch]);
    g_ch[ch].pf_w = pw;
    g_ch[ch].pf_h = ph;
    pthread_mutex_unlock(&g_lock);
}

int hal_det_look(int ch, unsigned kinds, int min_score, int motion, hal_det_result_t *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof *out);
    /* no motion measure here: every picture is looked at */
    (void)motion;
    out->motion = -1;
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
    g_ch[ch].face = 0;
    /* its looks are of another stream than its main one: plates from keyframes */
    int by_key = g_ch[ch].pf_w && (g_ch[ch].w != g_ch[ch].pf_w || g_ch[ch].h != g_ch[ch].pf_h);
    pthread_mutex_unlock(&g_lock);
    struct timespec d = { 0, (long)LOOK_US * 1000 };
    nanosleep(&d, NULL);
    unsigned us = LOOK_US;
    /* on for 3 s of every 6; the kinds asked for and pretended, in turn
     * (faces: a person's look) */
    long long period = since / 6000;
    unsigned want = kinds & fk & 7u;
    if (kinds & HAL_DET_FACE) want |= HAL_DET_PERSON;
    unsigned k = 0;
    if (since % 6000 < 3000 && min_score <= 80 && want)
        for (int i = 0, n = 0; i < 3; ++i)
            if (want & (1u << i) && n++ == (int)(period % __builtin_popcount(want))) k = 1u << i;
    static const char *const label[] = { "person", "car", "dog" };
    if (since % 6000 < 3000 && min_score <= 80 && (kinds & fk & HAL_DET_PLATE)) {
        /* a camera read for plates: one read while it is on */
        /* from keyframes: the car only just seen in its first half second
         * (its keyframe asked for ahead), due a read after */
        out->plate_new = since % 6000 < 500;
        if (by_key) out->want_key = out->plate_new ? HAL_DET_KEY_SOON : HAL_DET_KEY_DUE;
        else fake_plate(out);
    }
    if (k && (k != HAL_DET_PERSON || (kinds & HAL_DET_PERSON))) {
        hal_det_obj_t *o = &out->obj[out->n++];
        o->kind = k;
        o->score = 80;
        o->x = 0.4f, o->y = 0.3f, o->w = 0.2f, o->h = 0.5f;
        strncpy(o->label, label[__builtin_ctz(k)], sizeof o->label - 1);
    }
    if (k == HAL_DET_PERSON && (kinds & HAL_DET_FACE)) {
        /* the face on the person's top: what yunet-160x160 gives of it */
        hal_det_obj_t *o = &out->obj[out->n];
        o->kind = HAL_DET_FACE;
        o->score = 88;
        o->x = 0.47f, o->y = 0.31f, o->w = 0.06f, o->h = 0.1f;
        static const float kp[10] = { 0.485f, 0.35f, 0.515f, 0.35f, 0.5f, 0.37f, 0.488f, 0.39f, 0.512f, 0.39f };
        memcpy(o->kp, kp, sizeof kp);
        strncpy(o->label, "face", sizeof o->label - 1);
        pthread_mutex_lock(&g_lock);
        g_ch[ch].face = 1;
        g_ch[ch].face_obj = out->n;
        pthread_mutex_unlock(&g_lock);
        ++out->n;
        d.tv_nsec = (long)FACE_US * 1000;
        nanosleep(&d, NULL);
        us += FACE_US;
    }
    pthread_mutex_lock(&g_lock);
    g_busy_us += us;
    ++g_looks;
    pthread_mutex_unlock(&g_lock);
    out->engine_us = us;
    return 0;
}

/* A grey w x h picture (video range) with the rectangle x, y, rw, rh lighter. */
static int grey_pic(unsigned w, unsigned h, int x, int y, int rw, int rh, hal_pic_t *pic)
{
    unsigned char *b = malloc((size_t)w * h * 3 / 2);
    if (!b) return -1;
    memset(b, 90, (size_t)w * h);
    memset(b + (size_t)w * h, 128, (size_t)w * h / 2);
    for (int r = y; r < y + rh && r < (int)h; ++r)
        for (int c = x; c < x + rw && c < (int)w; ++c)
            if (r >= 0 && c >= 0) b[(size_t)r * w + (size_t)c] = 180;
    *pic = (hal_pic_t){ b, b + (size_t)w * h, b + (size_t)w * h + (size_t)(w / 2) * (h / 2), w, h, w, w / 2 };
    return 0;
}

int hal_det_still(int ch, int obj, int which, hal_pic_t *pic, int box[4])
{
    if (ch < 0 || ch >= CH_MAX || !pic) return -1;
    pthread_mutex_lock(&g_lock);
    int ok = g_ch[ch].open && g_ch[ch].face && g_ch[ch].face_obj == obj;
    pthread_mutex_unlock(&g_lock);
    if (!ok) return -1;
    /* the face (0.47, 0.31, 0.06, 0.1) in the frame, and in the crop: the
     * square on the person's top (0.4, 0.3, 0.2 of 640 = 128 px wide) */
    int b[4];
    if (which == HAL_DET_STILL_FRAME) {
        b[0] = (int)(0.47f * FW), b[1] = (int)(0.31f * FH), b[2] = (int)(0.06f * FW), b[3] = (int)(0.1f * FH);
        if (grey_pic(FW, FH, b[0], b[1], b[2], b[3], pic) < 0) return -1;
    } else {
        b[0] = 60, b[1] = 6, b[2] = 48, b[3] = 48;
        if (grey_pic(160, 160, b[0], b[1], b[2], b[3], pic) < 0) return -1;
    }
    if (box) memcpy(box, b, sizeof b);
    return 0;
}

void hal_det_stats(hal_det_stats_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    pthread_mutex_lock(&g_lock);
    out->busy_us = g_busy_us;
    out->looks = g_looks;
    pthread_mutex_unlock(&g_lock);
}

/* A made-up likeness for the tests: every face of channel ch the same
 * person (a direction of its own per channel), a picture given channel
 * 0's; with "embed" in VIGIL_FAKE_DETECT only. */
static int fake_embed(int ch, float out[HAL_FACE_EMB], char *why, size_t cap)
{
    const char *e = getenv("VIGIL_FAKE_DETECT");
    if (!e || !strstr(e, "embed")) {
        snprintf(why, cap, "no face embedding model");
        return -1;
    }
    for (int i = 0; i < HAL_FACE_EMB; ++i) out[i] = (i % 16 == ch % 16) ? 1.0f : 0.05f * (float)((i * 7 + ch) % 5);
    return 0;
}

int hal_det_face_embed(int ch, int obj, float out[HAL_FACE_EMB], char *why, size_t cap)
{
    if (ch < 0 || ch >= CH_MAX) return -1;
    pthread_mutex_lock(&g_lock);
    int ok = g_ch[ch].open && g_ch[ch].face && g_ch[ch].face_obj == obj;
    pthread_mutex_unlock(&g_lock);
    if (!ok) {
        snprintf(why, cap, "no such face");
        return -1;
    }
    return fake_embed(ch, out, why, cap);
}

int hal_det_face_embed_jpeg(const uint8_t *jpeg, size_t len, float out[HAL_FACE_EMB], char *why, size_t cap)
{
    if (!jpeg || len < 4 || jpeg[0] != 0xFF || jpeg[1] != 0xD8) {
        snprintf(why, cap, "not a JPEG");
        return -1;
    }
    return fake_embed(0, out, why, cap);
}
