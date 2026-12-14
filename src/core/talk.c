/* SPDX-License-Identifier: GPL-3.0-or-later */
/* talk.c — the channels' talk: who has each channel, the probes, and a
 * worker per session that connects, paces the sound out and stops the
 * camera (talk.h).
 *
 * The channels are fixed slots under one lock; a camera that changes
 * (talk_apply) moves its slot's generation on, so a probe or a session
 * of the old camera finds out and leaves the slot alone. A session is
 * shared by its owner and its worker (two references); whichever lets
 * go last frees it, so the owner's talk_close never waits for a camera.
 *
 * The voice comes in bursts (a browser's WebSocket messages, a sound
 * card's periods) and is resampled to 8 kHz into the session's queue on
 * the writer's thread; the worker takes a frame from it every frame's
 * time (20 or 40 ms), so the camera gets an even stream whatever the
 * network did to the voice on its way here. A queue that runs dry is
 * picked up again from the next sound; one that grows past
 * TALK_QUEUE_MS (a voice whose clock runs faster than ours) loses its
 * oldest sound. */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "audio_enc.h"
#include "audio_fmt.h"
#include "log.h"
#include "resample.h"
#include "talk.h"
#include "vg_thread.h"

#define QCAP          (TALK_RATE * 2)       /* the ring: 2 s at 8 kHz */
#define QMAX          (TALK_RATE * TALK_QUEUE_MS / 1000)
#define FRAME_MAX     1024                  /* samples a frame, at most */
#define RETRY_MS      10000                 /* a failed probe is tried again after */
#define RETRY_NONE_MS 300000                /* ... one that found no talk */
#define POLL_MS       100

static const char *const k_state[] = { "off", "unknown", "probing", "ready", "none", "error" };

const char *talk_state_name(talk_state_t s) { return (unsigned)s < 6 ? k_state[s] : "off"; }
const char *talk_backend_name(talk_backend_t b)
{
    return b == TALK_BACKEND_NETIP ? "netip" : b == TALK_BACKEND_ONVIF ? "onvif" : "";
}
const char *talk_sstate_name(talk_sstate_t s)
{
    return s == TALK_S_TALKING ? "talking" : s == TALK_S_ENDED ? "ended" : "connecting";
}

const char *talk_rc_text(int rc)
{
    switch (rc) {
    case TALK_OK:      return "ok";
    case TALK_EINVAL:  return "no such channel";
    case TALK_ENOTALK: return "this camera has no talk";
    case TALK_EBUSY:   return "someone else is talking to this camera";
    case TALK_EDOWN:   return "vigild is stopping";
    }
    return "failed";
}

static long long mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ---- the backend for a camera --------------------------------------------------------- */

static const talk_drv_t *g_drv_netip = &talk_drv_netip, *g_drv_onvif = &talk_drv_onvif;

void talk_set_drivers(const talk_drv_t *netip, const talk_drv_t *onvif)
{
    g_drv_netip = netip ? netip : &talk_drv_netip;
    g_drv_onvif = onvif ? onvif : &talk_drv_onvif;
}

talk_backend_t talk_backend_for(const talk_camera_t *cam)
{
    if (!cam_addr_set(&cam->addr) || !cam->enabled || !strcmp(cam->mode, "off")) return TALK_BACKEND_NONE;
    int netip = cam_is(&cam->addr, "netip"), rtsp = cam_is(&cam->addr, "rtsp");
    if (!netip && !rtsp) return TALK_BACKEND_NONE;
    if (!strcmp(cam->mode, "netip")) return TALK_BACKEND_NETIP;
    /* The back channel is RTSP's: a netip camera has no RTSP path to ask. */
    if (!strcmp(cam->mode, "onvif")) return rtsp ? TALK_BACKEND_ONVIF : TALK_BACKEND_NONE;
    return netip ? TALK_BACKEND_NETIP : TALK_BACKEND_ONVIF;
}

static const talk_drv_t *drv_of(talk_backend_t b)
{
    return b == TALK_BACKEND_NETIP ? g_drv_netip : b == TALK_BACKEND_ONVIF ? g_drv_onvif : NULL;
}

/* ---- slots and sessions ----------------------------------------------------------------- */

struct talk_sess {
    int            ch;
    unsigned       gen;                 /* the slot's when opened */
    talk_backend_t backend;
    cam_addr_t     cam;
    char           owner[TALK_OWNER_LEN];
    long long      opened_ms;
    int            refs;                /* owner + worker */
    volatile int   quit;                /* end now (camera changed, shutdown, idle) */
    int            closing;             /* the owner let go: send what is queued, then stop */
    int            counted;             /* ... and the slot counts it in `finishing` */
    talk_status_t  st;
    long long      last_write_ms;
    /* The queue, at TALK_RATE. */
    int16_t        q[QCAP];
    size_t         q_head, q_n;
    resampler_t   *rs;
    unsigned       rs_rate;
    int16_t       *rs_buf;
    size_t         rs_cap;
    pthread_cond_t wake;
};

typedef struct {
    talk_camera_t  cam;
    talk_backend_t backend;
    unsigned       gen;
    talk_state_t   state;
    vg_acodec_t    codec;
    char           error[96];
    long long      failed_ms;
    talk_sess_t   *sess;                /* the one talking, NULL none */
    int            finishing;           /* sessions let go and still stopping their camera */
} slot_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_idle = PTHREAD_COND_INITIALIZER;     /* a thread ended */
static slot_t          g_slot[TALK_CH_MAX];
static int             g_n;
static int             g_threads;       /* probes and workers running */
static int             g_down;

static void wipe(void *p, size_t n)
{
    volatile unsigned char *q = p;
    while (n--) *q++ = 0;
}

/* Locked. */
static void sess_unref(talk_sess_t *s)
{
    if (--s->refs > 0) return;
    resample_free(s->rs);
    free(s->rs_buf);
    pthread_cond_destroy(&s->wake);
    cam_addr_wipe(&s->cam);
    free(s);
}

/* The channel's slot, if `s` still holds it. Locked. */
static slot_t *slot_of(const talk_sess_t *s)
{
    slot_t *sl = s->ch < g_n ? &g_slot[s->ch] : NULL;
    return sl && sl->gen == s->gen && sl->sess == s ? sl : NULL;
}

/* Locked. */
static void end(talk_sess_t *s, const char *why)
{
    if (s->st.state == TALK_S_ENDED) return;
    s->st.state = TALK_S_ENDED;
    snprintf(s->st.error, sizeof s->st.error, "%s", why ? why : "");
    slot_t *sl = slot_of(s);
    if (sl) sl->sess = NULL;
}

/* ---- the probe ------------------------------------------------------------------------------ */

typedef struct {
    int      ch;
    unsigned gen;
    talk_backend_t backend;
    cam_addr_t cam;
} probe_t;

static volatile int g_probe_quit;

static void *probe_thread(void *arg)
{
    vg_thread_name("talk-probe");
    probe_t *p = arg;
    const talk_drv_t *d = drv_of(p->backend);
    char err[96] = "";
    vg_acodec_t codec = VG_AUDIO_NONE;
    int rc = -1;
    void *l = d ? d->create(&p->cam, &g_probe_quit, err, sizeof err) : NULL;
    if (l) {
        rc = d->probe(l, &codec, err, sizeof err);
        d->destroy(l);
    }
    pthread_mutex_lock(&g_lock);
    slot_t *sl = p->ch < g_n ? &g_slot[p->ch] : NULL;
    if (sl && sl->gen == p->gen && sl->state == TALK_PROBING) {
        sl->state = rc == 0 ? TALK_READY : rc == 1 ? TALK_NONE : TALK_ERROR;
        if (rc == 0) sl->codec = codec;
        snprintf(sl->error, sizeof sl->error, "%s", rc == 0 ? "" : err[0] ? err : "the camera did not answer");
        if (rc != 0) sl->failed_ms = mono_ms();
        vg_log("talk: CAM%d (%s): %s%s%s", p->ch + 1, talk_backend_name(p->backend),
               rc == 0 ? "takes talk in " : rc == 1 ? "no talk: " : "cannot ask: ",
               rc == 0 ? audio_codec_name(codec) : "", rc == 0 ? "" : sl->error);
    }
    --g_threads;
    pthread_cond_broadcast(&g_idle);
    pthread_mutex_unlock(&g_lock);
    cam_addr_wipe(&p->cam);
    free(p);
    return NULL;
}

/* Locked. */
static void probe_start(int ch)
{
    slot_t *sl = &g_slot[ch];
    probe_t *p = calloc(1, sizeof *p);
    if (!p) return;
    p->ch = ch;
    p->gen = sl->gen;
    p->backend = sl->backend;
    p->cam = sl->cam.addr;
    pthread_t t;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &a, probe_thread, p) == 0) {
        sl->state = TALK_PROBING;
        ++g_threads;
    } else {
        free(p);
    }
    pthread_attr_destroy(&a);
}

/* ---- the session's worker --------------------------------------------------------------- */

/* `n` samples off the queue into `out`. Locked. */
static void q_pop(talk_sess_t *s, int16_t *out, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        out[i] = s->q[s->q_head];
        s->q_head = (s->q_head + 1) % QCAP;
    }
    s->q_n -= n;
}

static void wait_ms(talk_sess_t *s, long long ms)
{
    if (ms <= 0) return;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (ms % 1000) * 1000000;
    if (ts.tv_nsec >= 1000000000) {
        ++ts.tv_sec;
        ts.tv_nsec -= 1000000000;
    }
    pthread_cond_timedwait(&s->wake, &g_lock, &ts);
}

static void *worker(void *arg)
{
    vg_thread_name("talk");
    talk_sess_t *s = arg;
    const talk_drv_t *d = drv_of(s->backend);
    char err[96] = "";
    vg_acodec_t codec = VG_AUDIO_NONE;
    unsigned frame = 0;
    int rc = -1;
    /* The last talker's session may still be sending its tail and telling
     * the camera to stop; a camera takes one talker (XM: Ret 503 "talk is
     * already open"), so this one connects after. */
    pthread_mutex_lock(&g_lock);
    /* (Not counting itself: released before it got here.) */
    while (g_slot[s->ch].finishing - s->counted > 0 && !s->quit) pthread_cond_wait(&g_idle, &g_lock);
    pthread_mutex_unlock(&g_lock);
    void *l = d && !s->quit ? d->create(&s->cam, &s->quit, err, sizeof err) : NULL;
    if (l) rc = d->open(l, &codec, &frame, err, sizeof err);
    if (rc == 0 && (frame == 0 || frame > FRAME_MAX || (codec != VG_AUDIO_PCMA && codec != VG_AUDIO_PCMU))) {
        snprintf(err, sizeof err, "the camera's talk is not G.711");
        d->close(l);
        rc = 1;
    }

    pthread_mutex_lock(&g_lock);
    if (rc == 0 && (s->quit || s->st.state == TALK_S_ENDED)) {     /* ended while it connected */
        pthread_mutex_unlock(&g_lock);
        d->close(l);
        pthread_mutex_lock(&g_lock);
        rc = -2;
    }
    slot_t *sl = slot_of(s);
    if (rc == -2) {
        end(s, "stopped");
    } else if (rc != 0) {
        if (sl) {
            sl->state = rc == 1 ? TALK_NONE : TALK_ERROR;
            snprintf(sl->error, sizeof sl->error, "%s", err[0] ? err : "the camera did not answer");
            sl->failed_ms = mono_ms();
        }
        vg_log("talk: CAM%d (%s) for %s: %s", s->ch + 1, talk_backend_name(s->backend), s->owner,
               err[0] ? err : "the camera did not answer");
        end(s, s->quit && !err[0] ? "stopped" : err[0] ? err : "the camera did not answer");
    } else {
        if (sl) {
            sl->state = TALK_READY;
            sl->codec = codec;
            sl->error[0] = 0;
        }
        s->st.state = TALK_S_TALKING;
        s->st.codec = codec;
        vg_log("talk: %s talks to CAM%d (%s, %s)", s->owner, s->ch + 1, talk_backend_name(s->backend),
               audio_codec_name(codec));
        int16_t pcm[FRAME_MAX];
        uint8_t g711[FRAME_MAX];
        long long due = 0, polled = 0;
        long long frame_ms = (long long)frame * 1000 / TALK_RATE;
        while (!s->quit && !g_down && s->st.state == TALK_S_TALKING) {
            long long now = mono_ms();
            if (!s->closing && now - s->last_write_ms > TALK_IDLE_MS) {
                snprintf(err, sizeof err, "no sound from the talker for %d s", TALK_IDLE_MS / 1000);
                break;
            }
            if (s->q_n >= frame || (s->closing && s->q_n > 0)) {
                if (!due || now - due > frame_ms) due = now;    /* the first frame, or after the queue ran dry */
                if (now < due) {
                    wait_ms(s, due - now);
                    continue;
                }
                size_t n = s->q_n < frame ? s->q_n : frame;
                q_pop(s, pcm, n);
                if (n < frame) memset(pcm + n, 0, (frame - n) * sizeof pcm[0]);   /* the last words' tail */
                pthread_mutex_unlock(&g_lock);
                g711_encode(codec, pcm, frame, g711);
                int ok = d->send(l, g711, frame, err, sizeof err) == 0;
                pthread_mutex_lock(&g_lock);
                if (!ok) break;
                s->st.sent += frame;
                due += frame_ms;
            } else if (s->closing) {
                break;                                  /* all sent */
            }
            now = mono_ms();
            if (now - polled >= POLL_MS) {
                polled = now;
                pthread_mutex_unlock(&g_lock);
                int ok = d->poll(l, err, sizeof err) == 0;
                pthread_mutex_lock(&g_lock);
                if (!ok) break;
                continue;
            }
            if (s->q_n < frame && !s->closing) wait_ms(s, POLL_MS - (now - polled));
        }
        int quit = s->quit;
        pthread_mutex_unlock(&g_lock);
        d->close(l);
        pthread_mutex_lock(&g_lock);
        if (err[0]) vg_log("talk: CAM%d (%s) for %s: %s", s->ch + 1, talk_backend_name(s->backend), s->owner, err);
        else vg_log("talk: %s stopped talking to CAM%d", s->owner, s->ch + 1);
        if ((sl = slot_of(s)) != NULL && err[0] && !quit) {
            sl->state = TALK_ERROR;
            snprintf(sl->error, sizeof sl->error, "%s", err);
            sl->failed_ms = mono_ms();
        }
        end(s, err[0] ? err : quit && !s->closing ? "stopped" : "");
    }
    pthread_mutex_unlock(&g_lock);
    if (l) d->destroy(l);
    pthread_mutex_lock(&g_lock);
    if (s->counted) --g_slot[s->ch].finishing;
    sess_unref(s);
    --g_threads;
    pthread_cond_broadcast(&g_idle);
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

/* ---- the public calls -------------------------------------------------------------------- */

static int cam_same(const talk_camera_t *a, const talk_camera_t *b)
{
    return cam_addr_same(&a->addr, &b->addr) && !strcmp(a->mode, b->mode) && a->enabled == b->enabled;
}

void talk_apply(const talk_camera_t *cams, int n)
{
    if (n > TALK_CH_MAX) n = TALK_CH_MAX;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < TALK_CH_MAX; ++i) {
        slot_t *sl = &g_slot[i];
        talk_camera_t none;
        memset(&none, 0, sizeof none);
        const talk_camera_t *c = i < n ? &cams[i] : &none;
        if (i < g_n && cam_same(&sl->cam, c)) continue;
        talk_sess_t *s = sl->sess;
        if (s) {
            s->quit = 1;
            end(s, "the camera was changed");
            pthread_cond_signal(&s->wake);
            pthread_cond_broadcast(&g_idle);
        }
        wipe(&sl->cam, sizeof sl->cam);
        sl->cam = *c;
        sl->backend = talk_backend_for(c);
        ++sl->gen;
        sl->state = sl->backend ? TALK_UNKNOWN : TALK_OFF;
        sl->codec = VG_AUDIO_NONE;
        sl->error[0] = 0;
        sl->failed_ms = 0;
        sl->sess = NULL;
    }
    g_n = n;
    pthread_mutex_unlock(&g_lock);
}

void talk_shutdown(void)
{
    pthread_mutex_lock(&g_lock);
    g_down = 1;
    g_probe_quit = 1;
    for (int i = 0; i < TALK_CH_MAX; ++i) {
        talk_sess_t *s = g_slot[i].sess;
        if (!s) continue;
        s->quit = 1;
        pthread_cond_signal(&s->wake);
    }
    pthread_cond_broadcast(&g_idle);
    while (g_threads > 0) pthread_cond_wait(&g_idle, &g_lock);
    pthread_mutex_unlock(&g_lock);
}

int talk_info(int ch, talk_info_t *out, int probe)
{
    memset(out, 0, sizeof *out);
    pthread_mutex_lock(&g_lock);
    if (ch < 0 || ch >= g_n) {
        pthread_mutex_unlock(&g_lock);
        return -1;
    }
    slot_t *sl = &g_slot[ch];
    long long now = mono_ms();
    if (probe && !g_down && !sl->sess &&
        (sl->state == TALK_UNKNOWN || (sl->state == TALK_ERROR && now - sl->failed_ms >= RETRY_MS) ||
         (sl->state == TALK_NONE && now - sl->failed_ms >= RETRY_NONE_MS)))
        probe_start(ch);
    out->state = sl->state;
    out->backend = sl->backend;
    out->codec = sl->codec;
    snprintf(out->error, sizeof out->error, "%s", sl->error);
    if (sl->sess) {
        out->busy = 1;
        snprintf(out->owner, sizeof out->owner, "%s", sl->sess->owner);
        out->since_ms = now - sl->sess->opened_ms;
        out->talking = sl->sess->st.state == TALK_S_TALKING;
    }
    pthread_mutex_unlock(&g_lock);
    return 0;
}

int talk_open(int ch, const char *owner, talk_sess_t **out, char *who, size_t cap)
{
    *out = NULL;
    if (who && cap) who[0] = 0;
    pthread_mutex_lock(&g_lock);
    if (g_down) {
        pthread_mutex_unlock(&g_lock);
        return TALK_EDOWN;
    }
    if (ch < 0 || ch >= g_n) {
        pthread_mutex_unlock(&g_lock);
        return TALK_EINVAL;
    }
    slot_t *sl = &g_slot[ch];
    if (!sl->backend || sl->state == TALK_NONE) {
        if (who && cap) snprintf(who, cap, "%s", sl->state == TALK_NONE && sl->error[0] ? sl->error
                                                 : !cam_addr_set(&sl->cam.addr) ? "no camera on this channel"
                                                 : !sl->cam.enabled ? "the camera is disabled"
                                                 : !strcmp(sl->cam.mode, "off") ? "talk is off for this camera"
                                                 : "this camera's protocol has no talk");
        pthread_mutex_unlock(&g_lock);
        return TALK_ENOTALK;
    }
    if (sl->sess) {
        if (who && cap) snprintf(who, cap, "%s", sl->sess->owner);
        pthread_mutex_unlock(&g_lock);
        return TALK_EBUSY;
    }
    talk_sess_t *s = calloc(1, sizeof *s);
    if (!s) {
        pthread_mutex_unlock(&g_lock);
        return TALK_EDOWN;
    }
    s->ch = ch;
    s->gen = sl->gen;
    s->backend = sl->backend;
    s->cam = sl->cam.addr;
    snprintf(s->owner, sizeof s->owner, "%s", owner && owner[0] ? owner : "someone");
    s->opened_ms = s->last_write_ms = mono_ms();
    s->refs = 2;
    s->st.state = TALK_S_CONNECTING;
    s->st.backend = sl->backend;
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&s->wake, &ca);
    pthread_condattr_destroy(&ca);
    pthread_t t;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    int started = pthread_create(&t, &a, worker, s) == 0;
    pthread_attr_destroy(&a);
    if (!started) {
        pthread_cond_destroy(&s->wake);
        free(s);
        pthread_mutex_unlock(&g_lock);
        return TALK_EDOWN;
    }
    ++g_threads;
    sl->sess = s;
    pthread_mutex_unlock(&g_lock);
    *out = s;
    return TALK_OK;
}

int talk_write(talk_sess_t *s, const int16_t *pcm, size_t n, unsigned rate)
{
    if (rate < 8000 || rate > 48000) return -1;
    pthread_mutex_lock(&g_lock);
    if (s->st.state == TALK_S_ENDED || s->closing) {
        pthread_mutex_unlock(&g_lock);
        return -1;
    }
    s->last_write_ms = mono_ms();
    if (rate != TALK_RATE && rate != s->rs_rate) {
        resample_free(s->rs);
        s->rs = resample_new(rate, TALK_RATE, 1, 1);
        s->rs_rate = s->rs ? rate : 0;
        if (!s->rs) {
            pthread_mutex_unlock(&g_lock);
            return -1;
        }
    }
    const int16_t *in = pcm;
    if (rate != TALK_RATE) {
        size_t need = resample_out_max(s->rs, n);
        if (need > s->rs_cap) {
            int16_t *b = realloc(s->rs_buf, need * sizeof *b);
            if (!b) {
                pthread_mutex_unlock(&g_lock);
                return -1;
            }
            s->rs_buf = b;
            s->rs_cap = need;
        }
        n = resample_run(s->rs, pcm, n, s->rs_buf, s->rs_cap);
        in = s->rs_buf;
    }
    for (size_t i = 0; i < n; ++i) {
        if (s->q_n == QCAP || s->q_n >= QMAX) {         /* the oldest goes */
            s->q_head = (s->q_head + 1) % QCAP;
            --s->q_n;
            ++s->st.dropped;
        }
        s->q[(s->q_head + s->q_n++) % QCAP] = in[i];
    }
    pthread_cond_signal(&s->wake);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

void talk_status(talk_sess_t *s, talk_status_t *out)
{
    pthread_mutex_lock(&g_lock);
    *out = s->st;
    pthread_mutex_unlock(&g_lock);
}

void talk_close(talk_sess_t *s)
{
    if (!s) return;
    pthread_mutex_lock(&g_lock);
    s->closing = 1;
    /* Still connecting with nothing said: nothing to finish. */
    if (s->st.state == TALK_S_CONNECTING && !s->q_n) s->quit = 1;
    pthread_cond_signal(&s->wake);
    pthread_cond_broadcast(&g_idle);
    /* The channel is free from now; the next talker's worker waits for
     * this one to have stopped the camera (`finishing`). */
    slot_t *sl = slot_of(s);
    if (sl) {
        sl->sess = NULL;
        if (s->st.state != TALK_S_ENDED) {
            ++sl->finishing;
            s->counted = 1;
        }
    }
    sess_unref(s);
    pthread_mutex_unlock(&g_lock);
}
