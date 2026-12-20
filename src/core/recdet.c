/* SPDX-License-Identifier: GPL-3.0-or-later */
/* recdet.c — the recorder's own detection (recdet.h). */
#include "recdet.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cam_events.h"
#include "channel.h"
#include "det_box.h"
#include "loiter.h"
#include "detgate.h"
#include "hal_detect.h"
#include "log.h"
#include "plate.h"
#include "rec_fmt.h"
#include "stream_tap.h"
#include "vg_thread.h"

/* AUs queued per channel between the worker's rounds, at most: a decoder
 * fed late shows an old picture, so past this the queue is dropped and
 * feeding starts again at the next keyframe. */
#define Q_AUS        24
#define Q_BYTES      (2u << 20)
/* a camera read for plates that has no sub-stream, looked at on its main
 * stream: one 4K keyframe can pass 2 MiB, and the AU after it would drop
 * it with the queue. Only those cameras (a camera with a sub-stream is
 * looked at on it, its plates read from single keyframes), where any
 * camera without a sub-stream is looked at on its main one too */
#define Q_BYTES_PLATE (8u << 20)
/* a main-stream keyframe taken for plates, at most (the platform's own
 * limit is the same: a larger one is not a camera's picture) */
#define KEY_MAX_BYTES (8u << 20)
#define CREDIT_MAX   2.0            /* looks a camera may be owed: past it they are "behind" */
#define WINDOW_S     5              /* the rates and the load are over the last this */
#define LOOKS_KEPT   64
#define RETRY_S      30             /* a decoder that failed is tried again after */
#define TAPS_EVERY_MS 1000
/* what the engine can do asked again: a face model copied into the models
 * directory after the start is used without a restart (a few stat calls) */
#define CAPS_EVERY_MS 5000

typedef struct {
    uint8_t         *data;
    size_t           len;
    int              key;
    vg_codec_t       codec;
    vg_stream_info_t si;
    uint64_t         pts_us;
} qau_t;

typedef struct {
    /* settings (recdet_apply) */
    int              rate;
    unsigned         kinds;         /* HAL_DET_* to look for */
    unsigned         rep;           /* ... and reported as found (loitering alone looks, reports none) */
    unsigned         loiter;        /* LOITER_* its looks feed to loitering (loiter.h) */
    unsigned         ignore;        /* classes (yolo_classes' bits) not reported */
    int              min_score;
    int              face_min;      /* the score a face needs (its own scale) */
    int              camera;        /* a camera is set up and enabled on it */
    unsigned         cam_id;        /* which camera: its address's hash (a new one: replaced) */
    int              replaced;
    long long        idle_until;    /* no new picture at its last look: not before this (ms) */
    /* the stream, under g_lock */
    stream_tap_t    *tap;
    int              tap_sub;
    qau_t            q[Q_AUS];
    int              qn;
    size_t           qbytes;
    int              need_key;
    /* the worker's own */
    int              dec_open;
    vg_codec_t       dec_codec;
    vg_stream_info_t dec_si;
    time_t           dec_failed_at;
    double           credit;
    long long        looks_ms[LOOKS_KEPT];
    int              looks_n, looks_i;
    unsigned         found;
    unsigned         faces;
    long long        face_shot_ms;  /* its last face's pictures were kept then */
    long long        obj_seen_ms[2];    /* a person, a vehicle last reported then (0 never) */
    char             why[48];
    /* plates from its main stream's keyframes (read for plates, looked at
     * on its sub-stream): the tap, and the keyframe taken and not read yet
     * (key.held); under g_lock */
    stream_tap_t    *ktap;
    uint8_t         *kdata;
    size_t           klen;
    vg_codec_t       kcodec;
    vg_stream_info_t ksi;
    uint64_t         kpts;
    long long        kat_ms;
    recdet_key_t     key;           /* under g_lock: the worker's, and on_key's recdet_key_came */
    int              plate_wait;    /* read for plates on its sub-stream, its main stream's size not known yet */
    int              key_big;       /* a keyframe past KEY_MAX_BYTES was said (on_key) */
    /* the gate before its looks (detgate.h), under g_lock: made on the
     * camera's first picture and again for another camera on the channel */
    detgate_t        gate;
    int              gate_ready;
    unsigned         gate_lost;     /* cam_events_lost when it was last looked at */
    unsigned         alarm_bits;    /* the camera's own detections held now (its events' edges) */
    struct { unsigned long long pictures, skipped, looked[DETGATE_WHY_N], active; } gate_logged; /* at the last log line */
} rch_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cond = PTHREAD_COND_INITIALIZER;
static rch_t           g_ch[CHANNEL_MAX];
static hal_det_caps_t  g_caps;
static pthread_t       g_thread;
static int             g_running, g_stop;
static unsigned long long g_looks, g_behind;
/* the engine's busy time a second ago, ..., WINDOW_S seconds ago */
static unsigned long long g_busy_hist[WINDOW_S + 1];
static long long       g_busy_ms[WINDOW_S + 1];
static int             g_actual_pct;
static recdet_face_fn  g_face_fn;
static recdet_obj_fn   g_obj_fn;
static int             g_plate_open;    /* the platform's keyframe decoder is open (the worker's) */
static int             g_plate_cams;    /* cameras with a keyframes tap (the worker's) */

static long long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* What a camera can be looked for here: the detector's kinds, and faces
 * where the platform has the second stage. */
static unsigned look_kinds(void)
{
    return g_caps.kinds & (HAL_DET_PERSON | HAL_DET_VEHICLE | HAL_DET_ANIMAL | HAL_DET_FACE | HAL_DET_PLATE);
}

/* The worker's state of a channel that recdet_status reads. */
static void set_state(rch_t *c, int dec_open, const char *why)
{
    pthread_mutex_lock(&g_lock);
    c->dec_open = dec_open;
    snprintf(c->why, sizeof c->why, "%s", why ? why : "");
    pthread_mutex_unlock(&g_lock);
}

static void q_drop(rch_t *c)
{
    for (int i = 0; i < c->qn; ++i) free(c->q[i].data);
    c->qn = 0;
    c->qbytes = 0;
}

/* Its keyframe taken and not read, and the wish for one, dropped. Under g_lock. */
static void k_drop(rch_t *c)
{
    free(c->kdata);
    c->kdata = NULL;
    c->key.waiting = c->key.held = 0;
}

/* ---- the stream (a tap's callback: the channel's session thread) ---------------------- */

static void on_au(void *user, const vg_au_t *au, const vg_stream_info_t *si, vg_codec_t codec)
{
    int ch = (int)(intptr_t)user;
    if (ch < 0 || ch >= CHANNEL_MAX || !au || !au->len) return;
    pthread_mutex_lock(&g_lock);
    rch_t *c = &g_ch[ch];
    if (c->need_key && !au->key) {
        pthread_mutex_unlock(&g_lock);
        return;
    }
    size_t cap = !c->tap_sub && (c->kinds & g_caps.kinds & HAL_DET_PLATE) ? Q_BYTES_PLATE : Q_BYTES;
    if (c->qn == Q_AUS || c->qbytes + au->len > cap) {
        /* behind: what is queued is old, start again at a keyframe */
        q_drop(c);
        c->need_key = 1;
        if (!au->key) {
            pthread_mutex_unlock(&g_lock);
            return;
        }
    }
    uint8_t *d = malloc(au->len);
    if (d) {
        memcpy(d, au->data, au->len);
        qau_t *q = &c->q[c->qn++];
        q->data = d;
        q->len = au->len;
        q->key = au->key;
        q->codec = codec;
        q->si = si ? *si : (vg_stream_info_t){ 0 };
        q->pts_us = au->pts_us;
        c->qbytes += au->len;
        c->need_key = 0;
        pthread_cond_signal(&g_cond);
    }
    pthread_mutex_unlock(&g_lock);
}

/* A keyframe of a plate camera's main stream (a keyframes-only tap: the
 * session thread). Taken only when one is waited for, copied outside
 * g_lock. */
static void on_key(void *user, const vg_au_t *au, const vg_stream_info_t *si, vg_codec_t codec)
{
    int ch = (int)(intptr_t)user;
    if (ch < 0 || ch >= CHANNEL_MAX || !au || !au->key || !au->len || !si) return;
    if (au->len > KEY_MAX_BYTES) {
        /* not a camera's picture: its wait runs out as a miss, said once */
        pthread_mutex_lock(&g_lock);
        int say = g_ch[ch].key.waiting && !g_ch[ch].key_big;
        if (say) g_ch[ch].key_big = 1;
        pthread_mutex_unlock(&g_lock);
        if (say)
            vg_log("CAM%d: recorder detection: a %zu-byte main-stream keyframe, past %u: not read for plates", ch + 1,
                   au->len, KEY_MAX_BYTES);
        return;
    }
    pthread_mutex_lock(&g_lock);
    int want = g_ch[ch].key.waiting && !g_ch[ch].kdata;
    pthread_mutex_unlock(&g_lock);
    if (!want) return;
    uint8_t *d = malloc(au->len);
    if (!d) return;
    memcpy(d, au->data, au->len);
    pthread_mutex_lock(&g_lock);
    rch_t *c = &g_ch[ch];
    long long at = now_ms();
    if (!c->kdata && recdet_key_came(&c->key, at)) {
        c->kdata = d;
        c->klen = au->len;
        c->kcodec = codec;
        c->ksi = *si;
        c->kpts = au->pts_us;
        c->kat_ms = at;
        d = NULL;
        /* read at once if a vehicle is due already */
        if (c->key.due) pthread_cond_signal(&g_cond);
    }
    pthread_mutex_unlock(&g_lock);
    free(d);
}

/* The taps as the settings want them: open on the cameras looked at (their
 * sub-stream, else the main one), closed on the rest. Worker thread, not
 * under g_lock (a tap's close waits for its callback). */
static void taps_reconcile(void)
{
    int kcams = 0;
    for (int ch = 0; ch < CHANNEL_MAX; ++ch) {
        /* before g_lock: the stream's lock is taken around a tap's callback,
         * which takes g_lock */
        int sub = stream_tap_exists(ch, 1) ? 1 : 0;
        vg_stream_info_t msi;
        int main_known = stream_tap_info(ch, 0, &msi, NULL) == 0;
        pthread_mutex_lock(&g_lock);
        rch_t *c = &g_ch[ch];
        /* a kind whose model is not there (a face, a plate) is not looked
         * for: a camera switched on for it alone is not decoded for nothing */
        int want = c->camera && c->rate != RECDET_OFF && (c->kinds & look_kinds());
        /* plates want the main stream's detail (a plate is some 20 pixels
         * wide on a 640x360 sub-stream), but only now and then: looked at
         * on the sub-stream, read from a main-stream keyframe when a
         * vehicle is due (hal_det_plate) */
        int plates = want && (c->kinds & g_caps.kinds & HAL_DET_PLATE);
        int want_k = plates && sub && !c->replaced;
        /* its looks are of the sub-stream: no plate is read in them, even
         * before the main stream's size is known */
        c->plate_wait = plates && sub && !main_known;
        stream_tap_t *kold = NULL;
        if (c->ktap && (!want_k || c->replaced)) {
            kold = c->ktap;
            c->ktap = NULL;
        }
        int kopen = want_k && !c->ktap && !kold;
        stream_tap_t *old = NULL;
        /* another camera set on the channel: nothing of the last one's
         * (queued, decoded) may be looked at as the new one's */
        if (c->tap && (!want || c->tap_sub != sub || c->replaced)) {
            old = c->tap;
            c->tap = NULL;
        }
        if (c->replaced) c->gate_ready = 0;
        c->replaced = 0;
        int open_now = want && !c->tap && !old;
        if (!want) snprintf(c->why, sizeof c->why, "%s", !c->camera ? "no camera" : "off");
        pthread_mutex_unlock(&g_lock);
        /* its main stream's size: where its plates are read, and the pixels
         * its looks track the vehicles in */
        /* (only where they are its sub-stream's: a camera looked at on its
         * main stream reads plates in its looks, and needs no keyframes) */
        int by_key = plates && sub && main_known;
        hal_det_plate_frame(ch, by_key ? msi.width : 0, by_key ? msi.height : 0);
        if (kold) {
            stream_tap_close(kold);
            pthread_mutex_lock(&g_lock);
            k_drop(c);
            memset(&c->key, 0, sizeof c->key);
            pthread_mutex_unlock(&g_lock);
            if (want_k) kopen = 1;
        }
        if (kopen && stream_tap_exists(ch, 0)) {
            stream_tap_t *t = stream_tap_open_keys(ch, 0, on_key, (void *)(intptr_t)ch);
            pthread_mutex_lock(&g_lock);
            c->ktap = t;
            pthread_mutex_unlock(&g_lock);
        }
        kcams += c->ktap != NULL;       /* the worker's own to write */
        if (old) {
            stream_tap_close(old);
            pthread_mutex_lock(&g_lock);
            q_drop(c);
            pthread_mutex_unlock(&g_lock);
            if (c->dec_open) {
                hal_det_close(ch);
                set_state(c, 0, want ? "" : !c->camera ? "no camera" : "off");
            }
            if (want) open_now = 1;
        }
        if (open_now) {
            if (!stream_tap_exists(ch, 0) && !sub) {
                pthread_mutex_lock(&g_lock);
                snprintf(c->why, sizeof c->why, "no stream yet");
                pthread_mutex_unlock(&g_lock);
                continue;
            }
            pthread_mutex_lock(&g_lock);
            c->need_key = 1;
            c->tap_sub = sub;
            pthread_mutex_unlock(&g_lock);
            stream_tap_t *t = stream_tap_open(ch, sub, on_au, (void *)(intptr_t)ch);
            pthread_mutex_lock(&g_lock);
            c->tap = t;
            if (!t) snprintf(c->why, sizeof c->why, "no stream yet");
            pthread_mutex_unlock(&g_lock);
        }
    }
    g_plate_cams = kcams;
}

/* ---- feeding the detection decoders (worker) ------------------------------------------ */

static void feed(int ch)
{
    rch_t *c = &g_ch[ch];
    qau_t q[Q_AUS];
    pthread_mutex_lock(&g_lock);
    int n = c->qn;
    memcpy(q, c->q, sizeof q[0] * (size_t)n);
    c->qn = 0;
    c->qbytes = 0;
    pthread_mutex_unlock(&g_lock);
    for (int i = 0; i < n; ++i) {
        qau_t *a = &q[i];
        if (a->key && a->si.width &&
            (!c->dec_open || a->codec != c->dec_codec || memcmp(&a->si, &c->dec_si, sizeof a->si))) {
            if (c->dec_failed_at && time(NULL) - c->dec_failed_at < RETRY_S) {
                free(a->data);
                continue;
            }
            if (hal_det_open(ch, a->codec, &a->si) < 0) {
                if (c->dec_open) hal_det_close(ch);
                set_state(c, 0, "no decoder for it");
                c->dec_failed_at = time(NULL);
                vg_log("CAM%d: recorder detection: no decoder for %s %ux%u; tried again in %d s", ch + 1,
                       vg_codec_name(a->codec), a->si.width, a->si.height, RETRY_S);
                free(a->data);
                continue;
            }
            set_state(c, 1, NULL);
            c->dec_codec = a->codec;
            c->dec_si = a->si;
            c->dec_failed_at = 0;
        }
        if (c->dec_open) {
            vg_au_t au = { a->codec, a->data, a->len, a->pts_us, a->key, 0 };
            if (hal_det_send(ch, &au) == -2) {
                hal_det_close(ch);
                set_state(c, 0, "the decoder cannot take it");
                c->dec_failed_at = time(NULL);
            }
        }
        free(a->data);
    }
}

/* ---- the looks (worker) ------------------------------------------------------------- */

static double rate_now(int ch, time_t now, int *min_score, unsigned *kinds)
{
    rch_t *c = &g_ch[ch];
    pthread_mutex_lock(&g_lock);
    int rate = c->camera ? c->rate : RECDET_OFF, open = c->dec_open;
    *min_score = c->min_score;
    *kinds = c->kinds & look_kinds();
    if (c->plate_wait) *kinds &= ~(unsigned)HAL_DET_PLATE;
    pthread_mutex_unlock(&g_lock);
    (void)now;
    if (!open) return 0;
    return recdet_rate_looks(rate);
}

/* The plates of a look or a keyframe, as the cameras' own plates are: the
 * hub keeps one event per plate and gives them to the recording, the
 * snapshots and the rules. */
static void report_plates(int ch, const hal_det_result_t *r)
{
    for (int i = 0; i < r->n; ++i) {
        const hal_det_obj_t *o = &r->obj[i];
        if (o->kind != HAL_DET_PLATE || !o->plate[0]) continue;
        plate_t p = { .ch = ch, .conf = o->score, .src = PLATE_SRC_RECORDER, .unconfirmed = o->unconfirmed };
        snprintf(p.text, sizeof p.text, "%s", o->plate);
        /* the country's ISO 3166 letters, as the cameras say it: "nl" -> "NL" */
        for (int k = 0; k < 2 && o->label[k] >= 'a' && o->label[k] <= 'z'; ++k) p.country[k] = (char)(o->label[k] - 32);
        snprintf(p.object, sizeof p.object, "vehicle");
        plate_report(&p);
        det_box_t b;
        if (det_box_corners(&b, o->x, o->y, o->x + o->w, o->y + o->h, 1, 1) == 0) det_box_report(ch, REC_EV_PLATE, &b, DET_BOX_OWN);
    }
}

static void report(int ch, const hal_det_result_t *r)
{
    static const unsigned ev_of[HAL_DET_KINDS] = { CH_EV_HUMAN, CH_EV_VEHICLE, CH_EV_ANIMAL, 0, CH_EV_FACE };
    unsigned found = 0;
    const char *label[HAL_DET_KINDS] = { 0 };
    int best[HAL_DET_KINDS] = { 0 }, best_face = -1, best_i[HAL_DET_KINDS];
    for (int k = 0; k < HAL_DET_KINDS; ++k) best_i[k] = -1;
    pthread_mutex_lock(&g_lock);
    rch_t *c = &g_ch[ch];
    unsigned ignore = c->ignore, kinds = c->rep, loiter = c->loiter;
    int face_min = c->face_min;
    pthread_mutex_unlock(&g_lock);
    loiter_obj_t lo[HAL_DET_OBJS];
    int nlo = 0;
    for (int i = 0; i < r->n; ++i) {
        int k = __builtin_ctz(r->obj[i].kind | 0x80000000u);
        if (k >= HAL_DET_KINDS || !ev_of[k]) continue;
        unsigned lc = r->obj[i].kind == HAL_DET_PERSON ? LOITER_PERSON : r->obj[i].kind == HAL_DET_VEHICLE ? LOITER_VEHICLE : 0;
        if ((lc & loiter) && recdet_class_reported(ignore, r->obj[i].label) &&
            det_box_corners(&lo[nlo].b, r->obj[i].x, r->obj[i].y, r->obj[i].x + r->obj[i].w, r->obj[i].y + r->obj[i].h,
                            1, 1) == 0)
            lo[nlo++].cls = lc;
        /* a kind not switched on: people looked for only for their faces */
        if (!(kinds & r->obj[i].kind)) continue;
        /* a class its kind leaves out on this camera (Recorder events) */
        if (!recdet_class_reported(ignore, r->obj[i].label)) continue;
        /* a face's score is the face network's, its own threshold */
        if (r->obj[i].kind == HAL_DET_FACE && r->obj[i].score < face_min) continue;
        found |= ev_of[k];
        const hal_det_obj_t *o = &r->obj[i];
        det_box_t b;
        if (det_box_corners(&b, o->x, o->y, o->x + o->w, o->y + o->h, 1, 1) == 0)
            det_box_report(ch, rec_event_of_bit(__builtin_ctz(ev_of[k])), &b, DET_BOX_OWN);
        if (r->obj[i].score > best[k]) {
            best[k] = r->obj[i].score;
            label[k] = r->obj[i].label;
            best_i[k] = i;
            if (r->obj[i].kind == HAL_DET_FACE) best_face = i;
        }
    }
    long long now = now_ms();
    int shot = 0;
    pthread_mutex_lock(&g_lock);
    c->found = found;
    if (best_face >= 0) {
        ++c->faces;
        /* one face's pictures an event's hold: a person standing there is
         * one face kept, not four a second */
        if (g_face_fn && (!c->face_shot_ms || now - c->face_shot_ms >= CHANNEL_EVENT_HOLD * 1000LL)) {
            c->face_shot_ms = now;
            shot = 1;
        }
    }
    recdet_face_fn fn = g_face_fn;
    /* a person's and a vehicle's picture as their event starts: seen after
     * an event hold of none (a car parked all day is one picture, not one
     * every few seconds: 169 in 7 minutes on a 5-camera recorder) */
    recdet_obj_fn ofn = g_obj_fn;
    int obj_shot[2] = { -1, -1 };
    for (int s = 0; s < 2; ++s) {
        int i = best_i[s];                      /* HAL_DET_PERSON, HAL_DET_VEHICLE: bits 0 and 1 */
        if (i < 0) continue;
        if (ofn && (!c->obj_seen_ms[s] || now - c->obj_seen_ms[s] >= CHANNEL_EVENT_HOLD * 1000LL)) obj_shot[s] = i;
        c->obj_seen_ms[s] = now;
    }
    pthread_mutex_unlock(&g_lock);
    for (int s = 0; s < 2; ++s)
        if (obj_shot[s] >= 0) ofn(ch, &r->obj[obj_shot[s]]);
    report_plates(ch, r);
    if (loiter) loiter_look(ch, lo, nlo, now);
    for (int k = 0; k < HAL_DET_KINDS; ++k)
        if (found & ev_of[k]) {
            char detail[CAM_EV_DETAIL];
            snprintf(detail, sizeof detail, "%s %d%%", label[k] && label[k][0] ? label[k] : "object", best[k]);
            cam_event_report(ch, ev_of[k], CAM_EV_PULSE, CAM_EV_SRC_RECORDER, detail);
        }
    if (shot && fn) fn(ch, r, best_face);
}

/* After a look at a camera read for plates on its sub-stream: a vehicle due
 * a read (r->want_key HAL_DET_KEY_DUE) or only just seen (..._SOON) wants
 * the main stream's next keyframe, the camera asked for one at once; one
 * in hand is read as soon as a vehicle is due (plates_keys). */
static void plate_after_look(int ch, const hal_det_result_t *r)
{
    rch_t *c = &g_ch[ch];
    pthread_mutex_lock(&g_lock);
    int want = !c->ktap                          ? RECDET_WANT_NONE
               : r->want_key == HAL_DET_KEY_DUE  ? RECDET_WANT_DUE
               : r->want_key == HAL_DET_KEY_DUE_QUIET ? RECDET_WANT_DUE_QUIET
               : r->want_key == HAL_DET_KEY_SOON ? RECDET_WANT_SOON
                                                 : RECDET_WANT_NONE;
    int ask = recdet_key_look(&c->key, want, now_ms()) == RECDET_KEY_ASK;
    pthread_mutex_unlock(&g_lock);
    if (!ask) return;
    channels_want_keyframe(ch, 1u);
    /* a vehicle only just seen is due from the look that sees it again:
     * that look at its next picture, not a look's interval on (250 ms at
     * normal), so it is due by the time its keyframe comes. As often as
     * the asks ahead, one look more each. */
    if (want == RECDET_WANT_SOON && c->credit < 1) c->credit = 1;
}

/* The plate cameras' keyframes: one in hand read when a vehicle is due, a
 * wait that went on too long given up, one asked for ahead and never
 * needed dropped, and the platform's keyframe decoder given back when
 * none has been read for a while. Worker. */
static void plates_keys(void)
{
    if (!g_plate_cams && !g_plate_open) return;
    int busy = 0;
    for (int ch = 0; ch < CHANNEL_MAX; ++ch) {
        rch_t *c = &g_ch[ch];
        /* each camera's own: a read before it took its time */
        long long now = now_ms();
        pthread_mutex_lock(&g_lock);
        uint8_t *d = NULL;
        if (recdet_key_tick(&c->key, now) == RECDET_KEY_DROP || (c->kdata && !c->key.held)) {
            d = c->kdata;           /* freed below, unread */
            c->kdata = NULL;
        }
        int took = c->kdata && recdet_key_take(&c->key, now);
        if (took) {
            d = c->kdata;
            c->kdata = NULL;
        }
        size_t len = c->klen;
        vg_codec_t codec = c->kcodec;
        vg_stream_info_t si = c->ksi;
        uint64_t pts = c->kpts;
        long long at = c->kat_ms;
        busy |= recdet_key_busy(&c->key, now);
        pthread_mutex_unlock(&g_lock);
        if (took) {
            hal_det_result_t r;
            vg_au_t au = { codec, d, len, pts, 1, 0 };
            /* (open, for hal_det_plate_close, whatever came of it: a read
             * the platform refused may have opened its decoder) */
            g_plate_open = 1;
            if (hal_det_plate(ch, codec, &si, &au, at, &r) == 0) {
                report_plates(ch, &r);
            } else {
                pthread_mutex_lock(&g_lock);
                recdet_key_failed(&c->key, now_ms());
                pthread_mutex_unlock(&g_lock);
                vg_log("CAM%d: recorder detection: plates not read from its main stream's %s %ux%u keyframe; tried "
                       "again in %d s", ch + 1, vg_codec_name(codec), si.width, si.height, RECDET_KEY_RETRY_MS / 1000);
            }
        }
        free(d);
    }
    if (g_plate_open && !busy) {
        hal_det_plate_close();
        g_plate_open = 0;
    }
}

static void load_sample(long long now)
{
    if (g_busy_ms[0] && now - g_busy_ms[0] < 1000) return;
    hal_det_stats_t st;
    hal_det_stats(&st);
    memmove(&g_busy_hist[1], &g_busy_hist[0], sizeof g_busy_hist[0] * WINDOW_S);
    memmove(&g_busy_ms[1], &g_busy_ms[0], sizeof g_busy_ms[0] * WINDOW_S);
    g_busy_hist[0] = st.busy_us;
    g_busy_ms[0] = now;
    int o = WINDOW_S;
    while (o > 0 && !g_busy_ms[o]) --o;
    int pct = 0;
    pthread_mutex_lock(&g_lock);
    unsigned budget = g_caps.budget_us;     /* caps_main writes it */
    pthread_mutex_unlock(&g_lock);
    if (o > 0 && budget && g_busy_ms[0] > g_busy_ms[o]) {
        double busy = (double)(g_busy_hist[0] - g_busy_hist[o]);
        double span = (double)(g_busy_ms[0] - g_busy_ms[o]) * 1000.0;
        pct = (int)(busy / (span * budget / 1e6) * 100.0 + 0.5);
    }
    pthread_mutex_lock(&g_lock);
    g_actual_pct = pct;
    pthread_mutex_unlock(&g_lock);
}

/* hal_det_caps looks in the models directories (a face model not loaded
 * yet), one of which may be an NFS share that stopped answering: asked on
 * a thread of its own, so the looks go on meanwhile and recdet_stop does
 * not wait for it. */
static int g_caps_busy;

static void *caps_main(void *arg)
{
    vg_thread_name("recdet-caps");
    (void)arg;
    hal_det_caps_t k;
    hal_det_caps(&k);
    pthread_mutex_lock(&g_lock);
    g_caps = k;
    g_caps_busy = 0;
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

static void caps_refresh(void)
{
    pthread_mutex_lock(&g_lock);
    int busy = g_caps_busy;
    g_caps_busy = 1;
    pthread_mutex_unlock(&g_lock);
    if (busy) return;
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &at, caps_main, NULL) != 0) {
        pthread_mutex_lock(&g_lock);
        g_caps_busy = 0;
        pthread_mutex_unlock(&g_lock);
    }
    pthread_attr_destroy(&at);
}

/* ---- the gate before a look (detgate.h) ---- */

static int g_ev_sub = -1;

/* The cameras' own detections (motion, a person, ...), as their held
 * state's edges: what the gate trusts to say nothing happens. Not the
 * recorder's own (its finds), nor the API's (a third party's). */
static void on_cam_event(void *user, const cam_event_t *ev)
{
    (void)user;
    if (ev->channel < 0 || ev->channel >= CHANNEL_MAX || !(ev->type & CH_EV_DETECTIONS)) return;
    if (ev->source == CAM_EV_SRC_RECORDER || ev->source == CAM_EV_SRC_API) return;
    long long now = now_ms();
    pthread_mutex_lock(&g_lock);
    rch_t *c = &g_ch[ev->channel];
    if (ev->active) c->alarm_bits |= ev->type;
    else c->alarm_bits &= ~ev->type;
    if (c->gate_ready) detgate_alarm(&c->gate, c->alarm_bits, now);
    pthread_mutex_unlock(&g_lock);
}

/* Camera ch's gate, made if need be and told of a lost event origin
 * (`lost`: cam_events_lost); under g_lock. */
static detgate_t *gate_of(int ch, unsigned lost)
{
    rch_t *c = &g_ch[ch];
    if (!c->gate_ready) {
        detgate_init(&c->gate, NULL);
        memset(&c->gate_logged, 0, sizeof c->gate_logged);
        c->gate_ready = 1;
        c->gate_lost = lost;
        /* what it holds now proves nothing of when it ends: the next start does */
        c->alarm_bits = 0;
    } else if (lost != c->gate_lost) {
        c->gate_lost = lost;
        c->alarm_bits = 0;
        detgate_alarm_lost(&c->gate);
    }
    return &c->gate;
}

#define GATE_LOG_MS       60000
#define GATE_LOG_QUIET_MS 600000

/* What the gates decided since the last time: the whole, and with
 * VIGIL_DEBUG a line a camera (what decides, looks by why, skips), once
 * a minute. Without it the whole every 10 minutes: six lines a minute
 * filled a 64 KiB syslog ring with little else, and the figures are in
 * GET /api/v1/ai/recorder anyway. */
static void gate_log(long long now)
{
    static long long last;
    const int every = vg_debug() ? GATE_LOG_MS : GATE_LOG_QUIET_MS;
    if (!last) last = now;
    if (now - last < every) return;
    last = now;
    static const char *const by[] = { "none", "alarms", "motion" };
    char line[CHANNEL_MAX][160];
    int n = 0;
    unsigned long long pics = 0, skips = 0;
    pthread_mutex_lock(&g_lock);
    for (int ch = 0; ch < CHANNEL_MAX; ++ch) {
        rch_t *c = &g_ch[ch];
        if (!c->gate_ready) continue;
        detgate_t *g = &c->gate;
        __typeof__(c->gate_logged) *l = &c->gate_logged;
        unsigned long long p = g->pictures - l->pictures, k = g->skipped - l->skipped;
        if (!p) continue;
        pics += p;
        skips += k;
        snprintf(line[n++], sizeof line[0],
                 "CAM%d by %s: %llu looked (alarm %llu, moving %llu, forced %llu, ungated %llu; active %llu), "
                 "%llu skipped", ch + 1, by[detgate_by(g, now)], p - k,
                 g->looked[DETGATE_WHY_ALARM] - l->looked[DETGATE_WHY_ALARM],
                 g->looked[DETGATE_WHY_MOVING] - l->looked[DETGATE_WHY_MOVING],
                 g->looked[DETGATE_WHY_FORCED] - l->looked[DETGATE_WHY_FORCED],
                 g->looked[DETGATE_WHY_UNGATED] - l->looked[DETGATE_WHY_UNGATED], g->active - l->active, k);
        l->pictures = g->pictures;
        l->skipped = g->skipped;
        memcpy(l->looked, g->looked, sizeof l->looked);
        l->active = g->active;
    }
    pthread_mutex_unlock(&g_lock);
    if (!pics) return;
    vg_log("recorder detection: gate: %llu pictures in %d s, %llu skipped (%.0f %%)", pics, every / 1000,
           skips, 100.0 * (double)skips / (double)pics);
    for (int i = 0; i < n && vg_debug(); ++i) vg_log("recorder detection: gate: %s", line[i]);
}

static void *worker(void *arg)
{
    vg_thread_name("recdet");
    (void)arg;
    long long last = now_ms(), taps_at = 0, caps_at = last;
    for (;;) {
        pthread_mutex_lock(&g_lock);
        int stop = g_stop;
        pthread_mutex_unlock(&g_lock);
        if (stop) break;
        long long now = now_ms();
        if (now - taps_at >= TAPS_EVERY_MS) {
            taps_reconcile();
            taps_at = now;
        }
        if (now - caps_at >= CAPS_EVERY_MS) {
            caps_refresh();
            caps_at = now;
        }
        load_sample(now);
        gate_log(now);
        for (int ch = 0; ch < CHANNEL_MAX; ++ch) feed(ch);
        /* before the looks: a keyframe's picture is read while its vehicle is still where the looks saw it */
        plates_keys();
        /* credits: each camera earns its looks a second */
        double dt = (double)(now - last) / 1000.0;
        last = now;
        time_t wall = time(NULL);
        int pick = -1, pick_score = 0;
        unsigned pick_kinds = 0;
        double best = 0;
        for (int ch = 0; ch < CHANNEL_MAX; ++ch) {
            rch_t *c = &g_ch[ch];
            int score;
            unsigned kinds;
            double r = rate_now(ch, wall, &score, &kinds);
            if (r <= 0 || !kinds) {
                c->credit = 0;
                continue;
            }
            c->credit += r * dt;
            if (c->credit > CREDIT_MAX) {
                pthread_mutex_lock(&g_lock);
                g_behind += (unsigned long long)(c->credit - CREDIT_MAX + 0.5);
                pthread_mutex_unlock(&g_lock);
                c->credit = CREDIT_MAX;
            }
            if (c->credit >= 1 && c->credit > best && now >= c->idle_until) {
                best = c->credit;
                pick = ch;
                pick_score = score;
                pick_kinds = kinds;
            }
        }
        if (pick < 0) {
            /* nothing owed: wait for AUs or the next credit (a tenth of a second at most) */
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 100 * 1000 * 1000;
            if (ts.tv_nsec >= 1000000000) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000;
            }
            pthread_mutex_lock(&g_lock);
            if (!g_stop) pthread_cond_timedwait(&g_cond, &g_lock, &ts);
            pthread_mutex_unlock(&g_lock);
            continue;
        }
        rch_t *c = &g_ch[pick];
        /* the gate: skipped pictures spend the credit (the next one is
         * judged at the camera's rate) but are not looks, and what was
         * found last still stands */
        int measure = 0;
        unsigned lost = cam_events_lost(pick);
        pthread_mutex_lock(&g_lock);
        detgate_t *g = gate_of(pick, lost);
        int want = detgate_want(g, now, &measure);
        if (want == DETGATE_SKIP) detgate_skipped(g);
        int map = g_caps.motion_map;   /* caps_main replaces g_caps under g_lock */
        pthread_mutex_unlock(&g_lock);
        if (want == DETGATE_SKIP) {
            c->credit -= 1;
            continue;
        }
        int motion = want == DETGATE_IF_MOVING ? HAL_DET_MOTION_GATE
                     : measure                 ? HAL_DET_MOTION_MEASURE
                                               : HAL_DET_MOTION_OFF;
        /* the measure the gate did not ask for, where it is an engine's and
         * gives a map: the heatmap's motion of a camera looked at for its
         * alarms; the gate is not told of it */
        int asked = motion != HAL_DET_MOTION_OFF;
        if (!asked && map) motion = HAL_DET_MOTION_MEASURE;
        hal_det_result_t r;
        int rc = hal_det_look(pick, pick_kinds, pick_score, motion, &r);
        if (rc == 1) {
            /* no new picture yet: owed still, the others go first for a
             * while (a camera whose pictures stopped holds up nobody) */
            c->idle_until = now_ms() + 50;
            continue;
        }
        c->credit -= 1;
        long long t = now_ms();
        pthread_mutex_lock(&g_lock);
        if (asked && rc == 0) detgate_measured(g, r.motion, t);
        if (rc == 0 && r.skipped) detgate_skipped(g);
        else if (rc == 0) {
            float box[DETGATE_BOXES][4];
            int nb = 0;
            for (int i = 0; i < r.n && nb < DETGATE_BOXES; ++i)
                if (r.obj[i].kind & (HAL_DET_PERSON | HAL_DET_VEHICLE | HAL_DET_ANIMAL | HAL_DET_FACE)) {
                    box[nb][0] = r.obj[i].x, box[nb][1] = r.obj[i].y;
                    box[nb][2] = r.obj[i].w, box[nb][3] = r.obj[i].h;
                    ++nb;
                }
            detgate_looked(g, (const float (*)[4])box, nb, t);
        }
        pthread_mutex_unlock(&g_lock);
        if (motion != HAL_DET_MOTION_OFF && rc == 0 && r.map_rows > 0)
            det_motion_map(pick, r.motion_map, r.map_rows, r.map_cols, time(NULL));
        if (rc < 0 || r.skipped) continue;
        pthread_mutex_lock(&g_lock);
        c->looks_ms[c->looks_i] = t;
        c->looks_i = (c->looks_i + 1) % LOOKS_KEPT;
        if (c->looks_n < LOOKS_KEPT) ++c->looks_n;
        ++g_looks;
        pthread_mutex_unlock(&g_lock);
        report(pick, &r);
        if (r.plate_new) {
            /* its next pictures looked at, moving or not: a car that pulls
             * up and stops is still and would wait for the gate's next
             * forced cycle (3 s); a camera looked at for plates alone gives
             * the gate no vehicle to see as activity */
            pthread_mutex_lock(&g_lock);
            detgate_keep(g);
            pthread_mutex_unlock(&g_lock);
        }
        if (pick_kinds & HAL_DET_PLATE) plate_after_look(pick, &r);
    }
    for (int ch = 0; ch < CHANNEL_MAX; ++ch) {
        pthread_mutex_lock(&g_lock);
        stream_tap_t *t = g_ch[ch].tap, *kt = g_ch[ch].ktap;
        g_ch[ch].tap = g_ch[ch].ktap = NULL;
        pthread_mutex_unlock(&g_lock);
        if (t) stream_tap_close(t);
        if (kt) stream_tap_close(kt);
        pthread_mutex_lock(&g_lock);
        q_drop(&g_ch[ch]);
        k_drop(&g_ch[ch]);
        memset(&g_ch[ch].key, 0, sizeof g_ch[ch].key);
        pthread_mutex_unlock(&g_lock);
        if (g_ch[ch].dec_open) hal_det_close(ch);
        set_state(&g_ch[ch], 0, "stopped");
    }
    if (g_plate_open) hal_det_plate_close();
    g_plate_open = 0;
    return NULL;
}

/* ---- the API -------------------------------------------------------------------------- */

void recdet_on_face(recdet_face_fn fn)
{
    pthread_mutex_lock(&g_lock);
    g_face_fn = fn;
    pthread_mutex_unlock(&g_lock);
}

void recdet_on_object(recdet_obj_fn fn)
{
    pthread_mutex_lock(&g_lock);
    g_obj_fn = fn;
    pthread_mutex_unlock(&g_lock);
}

void recdet_apply(const vigil_config_t *c)
{
    pthread_mutex_lock(&g_lock);
    for (int ch = 0; ch < CHANNEL_MAX; ++ch) {
        const config_camera_t *k = ch < c->n_cameras ? &c->cameras[ch] : NULL;
        rch_t *r = &g_ch[ch];
        r->camera = k && k->addr.protocol[0] && k->enabled;
        unsigned id = 2166136261u;          /* FNV-1a of where it is */
        for (const char *t = k ? k->addr.protocol : ""; *t; ++t) id = (id ^ (unsigned char)*t) * 16777619u;
        for (const char *t = k ? k->addr.host : ""; *t; ++t) id = (id ^ (unsigned char)*t) * 16777619u;
        id = (id ^ (unsigned)(k ? k->addr.port : 0)) * 16777619u;
        for (const char *t = k ? k->addr.path : ""; *t; ++t) id = (id ^ (unsigned char)*t) * 16777619u;
        if (r->cam_id && id != r->cam_id) r->replaced = 1;
        r->cam_id = id;
        r->rate = k ? recdet_rate_of(k->rec_detect) : RECDET_OFF;
        /* what its switches ask for; a camera that looks with none on
         * (no room left for its rules: recdet_sync) for all three, as
         * before they were switches */
        unsigned ev = k ? recdet_kinds(c, ch) : 0;
        if (!ev && r->rate != RECDET_OFF) ev = CH_EV_HUMAN | CH_EV_VEHICLE | CH_EV_ANIMAL;
        r->kinds = (ev & CH_EV_HUMAN ? HAL_DET_PERSON : 0) | (ev & CH_EV_VEHICLE ? HAL_DET_VEHICLE : 0) |
                   (ev & CH_EV_ANIMAL ? HAL_DET_ANIMAL : 0) | (ev & CH_EV_FACE ? HAL_DET_FACE : 0) |
                   (ev & RECDET_KIND_PLATE ? HAL_DET_PLATE : 0);
        r->rep = r->kinds;
        /* loitering: its people, vehicles tracked, whether or not their
         * own switches report them */
        r->loiter = ev & CH_EV_LOITER && k ? loiter_kinds_of(k->loiter_kinds) : 0;
        r->kinds |= (r->loiter & LOITER_PERSON ? HAL_DET_PERSON : 0) | (r->loiter & LOITER_VEHICLE ? HAL_DET_VEHICLE : 0);
        r->min_score = recdet_min_score(k ? k->rec_sensitivity : NULL);
        r->face_min = recdet_face_min_score(k ? k->rec_sensitivity : NULL);
        r->ignore = k ? recdet_ignore_mask(k->rec_ignore) : 0;
    }
    pthread_cond_signal(&g_cond);
    pthread_mutex_unlock(&g_lock);
}

int recdet_start(void)
{
    hal_det_caps(&g_caps);
    if (!look_kinds()) {
        vg_log("recorder detection: none on this platform");
        return 0;
    }
    if (g_caps.kinds & HAL_DET_PLATE)
        vg_log("recorder detection: plates too, a look's plate stage about %u us", g_caps.look_us[3]);
    pthread_mutex_lock(&g_lock);
    g_stop = 0;
    pthread_mutex_unlock(&g_lock);
    if (g_ev_sub < 0) g_ev_sub = cam_events_subscribe(on_cam_event, NULL);
    if (pthread_create(&g_thread, NULL, worker, NULL) != 0) {
        if (g_ev_sub >= 0) cam_events_unsubscribe(g_ev_sub);
        g_ev_sub = -1;
        return -1;
    }
    g_running = 1;
    vg_log("recorder detection: a look takes %u us of the engine's %u a second", g_caps.look_us[0],
           g_caps.budget_us);
    if (g_caps.kinds & HAL_DET_FACE)
        vg_log("recorder detection: faces too, a look's face stage about %u us", g_caps.look_us[4]);
    return 0;
}

void recdet_stop(void)
{
    if (!g_running) return;
    pthread_mutex_lock(&g_lock);
    g_stop = 1;
    pthread_cond_signal(&g_cond);
    pthread_mutex_unlock(&g_lock);
    pthread_join(g_thread, NULL);
    g_running = 0;
    if (g_ev_sub >= 0) cam_events_unsubscribe(g_ev_sub);
    g_ev_sub = -1;
}

void recdet_status(recdet_status_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    hal_det_caps_t caps;
    hal_det_caps(&caps);
    out->kinds = caps.kinds;
    out->look_us = caps.look_us[0];
    out->face_us = caps.kinds & HAL_DET_FACE ? caps.look_us[4] : 0;
    out->plate_us = caps.kinds & HAL_DET_PLATE ? caps.look_us[3] : 0;
    out->budget_us = caps.budget_us;
    out->mem_kb = caps.mem_kb;
    memcpy(out->mem_used_kb, caps.mem_used_kb, sizeof out->mem_used_kb);
    if (caps.kinds) {
        snprintf(out->why_face, sizeof out->why_face, "%s", caps.kinds & HAL_DET_FACE ? "" : caps.why_face);
        snprintf(out->why_plate, sizeof out->why_plate, "%s", caps.kinds & HAL_DET_PLATE ? "" : caps.why_plate);
        out->face_embed = caps.face_embed && (caps.kinds & HAL_DET_FACE);
        snprintf(out->why_embed, sizeof out->why_embed, "%s",
                 out->face_embed ? "" : caps.why_embed[0] ? caps.why_embed : "No face embedding model on this recorder");
    }
    long long now = now_ms();
    double planned = 0, planned_min = 0;
    /* before g_lock: the platform's lock is held through a look */
    hal_det_stats_t hs;
    hal_det_stats(&hs);
    pthread_mutex_lock(&g_lock);
    for (int ch = 0; ch < CHANNEL_MAX; ++ch) {
        const rch_t *c = &g_ch[ch];
        recdet_ch_t *o = &out->ch[ch];
        o->rate = c->camera ? c->rate : RECDET_OFF;
        o->kinds = c->camera && c->rate != RECDET_OFF ? c->kinds & caps.kinds : 0;
        o->looking = c->dec_open;
        o->plates = c->camera && c->rate != RECDET_OFF && (c->kinds & caps.kinds & HAL_DET_PLATE);
        /* as the worker decides: a camera switched on only for kinds
         * whose model is not here is not looked at */
        int on = c->camera && c->rate != RECDET_OFF && (c->kinds & caps.kinds);
        double most = on ? recdet_rate_looks(c->rate) : 0;
        /* a camera looked at for faces or plates costs its looks' face and
         * plate stages too, in looks of the detector's cost: as if each look
         * had people and a vehicle to read in it */
        double cost = 1.0, plates_ps = 0;
        if (caps.look_us[0]) {
            if (o->kinds & HAL_DET_FACE) cost += (double)caps.look_us[4] / caps.look_us[0];
            /* plates read in each look (no sub-stream), or from a keyframe
             * a second at most while a vehicle is due */
            if (o->plates && !c->ktap) cost += (double)caps.look_us[3] / caps.look_us[0];
            else if (o->plates && most) plates_ps = 1000.0 / RECDET_KEY_GAP_MS * caps.look_us[3] / caps.look_us[0];
        }
        planned += most * cost + plates_ps;
        planned_min += most * cost + plates_ps;
        o->keys_read = c->key.read;
        o->keys_missed = c->key.missed;
        o->keys_unused = c->key.unused;
        o->key_wait_ms = c->key.came ? (unsigned)(c->key.wait_ms / c->key.came) : 0;
        o->want_ps = (float)most;
        int n = 0;
        for (int i = 0; i < c->looks_n; ++i)
            if (now - c->looks_ms[i] <= WINDOW_S * 1000) ++n;
        o->got_ps = (float)n / WINDOW_S;
        o->found = c->found;
        o->faces = c->faces;
        snprintf(o->why, sizeof o->why, "%s", on && c->dec_open ? "" : c->why);
        if (c->gate_ready) {
            const detgate_t *g = &c->gate;
            o->gate_by = detgate_by(g, now);
            o->alarm = g->alarm_bits != 0;
            o->gate_pictures = g->pictures;
            o->gate_skipped = g->skipped;
            for (int i = 0; i < 4 && i < DETGATE_WHY_N; ++i) o->gate_looked[i] = g->looked[i];
            o->gate_active = g->active;
            out->gate_pictures += g->pictures;
            out->gate_skipped += g->skipped;
        }
    }
    out->actual_pct = g_actual_pct;
    out->measured = hs.measured;
    out->measure_us = hs.measured ? (unsigned)(hs.measure_us / hs.measured) : 0;
    snprintf(out->measure, sizeof out->measure, "%s", hs.measure ? hs.measure : "");
    out->looks = g_looks;
    out->behind = g_behind;
    pthread_mutex_unlock(&g_lock);
    if (caps.budget_us && caps.look_us[0]) {
        double per = (double)caps.look_us[0] / caps.budget_us * 100.0;
        out->planned_pct = (int)(planned * per + 0.5);
        out->planned_min_pct = (int)(planned_min * per + 0.5);
        double left = caps.budget_us - planned * caps.look_us[0];
        out->room_normal = left > 0 ? (int)(left / (recdet_rate_looks(RECDET_NORMAL) * (double)caps.look_us[0])) : 0;
    }
}
