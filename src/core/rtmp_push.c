/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rtmp_push.c — the cameras' streams pushed to RTMP servers (rtmp_push.h). */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "aac_enc.h"
#include "au_blk.h"
#include "audio_dec.h"
#include "audio_fmt.h"
#include "log.h"
#include "resample.h"
#include "rtmp_client.h"
#include "rtmp_push.h"
#include "stream_tap.h"
#include "vg_thread.h"

#define PUSH_BEHIND_MS   3000           /* waiting more than this: dropped back to a keyframe */
#define PUSH_QUEUE_MAX   (24u << 20)    /* and never more bytes than this waiting */
#define FIRST_KEY_MS     12000          /* the first keyframe of the stream, at most */
#define OPEN_MS          10000
#define WRITE_MS         10000          /* a write that cannot go out for this long: the connection is lost */
#define RETRY_FIRST_S    5
#define RETRY_MAX_S      60
#define WAIT_STREAM_S    3
#define AAC_RATE         48000
#define AAC_BITRATE      64000
#define AUDIO_LATE_US    500000         /* a camera frame this far behind the sound sent: dropped */
#define AUDIO_JUMP_US    2000000        /* this far ahead: the sound's time jumps to it */
#define SILENCE_AFTER_US 1000000        /* no camera sound for this long: silence fills */
#define AUDIO_INFO_MS    3000           /* the camera's sound waited for before the sound is chosen */

typedef struct item {
    struct item *next;
    int          audio;
    int64_t      enq_ms;
    uint64_t     pts_us;
    /* video */
    const au_blk_t *blk;
    uint8_t     *copy;
    const uint8_t *data;
    size_t       len;
    int          key;
    vg_codec_t   codec;
    vg_stream_info_t si;
    /* audio */
    vg_audio_info_t ai;
    unsigned     samples;
} item_t;

typedef struct {
    config_rtmp_push_t cfg;
    pthread_t    th;
    int          th_up;
    volatile int quit;
    pthread_mutex_t mu;                 /* the queue and the status */
    pthread_cond_t  cv;
    item_t      *head, *tail;
    size_t       q_bytes;
    int          need_key;              /* dropping up to the next keyframe */
    int          started;               /* a keyframe queued since the tap opened */
    unsigned     dropped;
    rtmp_push_status_t st;
} push_t;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static push_t *g_push[CONFIG_RTMP_MAX];
static int g_n;

static int64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ---- the queue (the camera's session threads put, the push's thread takes) ---- */

static void item_free(item_t *it)
{
    if (!it) return;
    au_blk_unref(it->blk);
    free(it->copy);
    free(it);
}

static void q_clear(push_t *p)
{
    for (item_t *it = p->head, *n; it; it = n) {
        n = it->next;
        item_free(it);
    }
    p->head = p->tail = NULL;
    p->q_bytes = 0;
}

static void q_put(push_t *p, item_t *it)
{
    it->enq_ms = mono_ms();
    if (p->tail) p->tail->next = it;
    else p->head = it;
    p->tail = it;
    p->q_bytes += it->len;
    pthread_cond_signal(&p->cv);
}

/* Behind: what waits goes, and the push starts again at a keyframe. Checked
 * for sound as for video, since a camera's sound can go on while its video
 * has stopped. */
static void q_shed(push_t *p, size_t len)
{
    if (!p->head || (mono_ms() - p->head->enq_ms <= PUSH_BEHIND_MS && p->q_bytes + len <= PUSH_QUEUE_MAX)) return;
    unsigned n = 0;
    for (item_t *it = p->head; it; it = it->next) n += !it->audio;
    q_clear(p);
    p->dropped += n;
    p->need_key = 1;
}

static void on_video(void *user, const vg_au_t *au, const vg_stream_info_t *si, vg_codec_t codec)
{
    push_t *p = user;
    pthread_mutex_lock(&p->mu);
    q_shed(p, au->len);
    if ((p->need_key || !p->started) && !au->key) {
        if (p->started) p->dropped++;
        pthread_mutex_unlock(&p->mu);
        return;
    }
    item_t *it = calloc(1, sizeof *it);
    if (!it) {
        p->need_key = 1;
        pthread_mutex_unlock(&p->mu);
        return;
    }
    if (au->blk) {
        it->blk = au_blk_ref(au->blk);
        it->data = au->blk->data;
    } else if ((it->copy = malloc(au->len ? au->len : 1))) {
        memcpy(it->copy, au->data, au->len);
        it->data = it->copy;
    } else {
        free(it);
        p->need_key = 1;
        pthread_mutex_unlock(&p->mu);
        return;
    }
    it->len = au->len;
    it->pts_us = au->pts_us;
    it->key = au->key;
    it->codec = codec;
    it->si = *si;
    p->need_key = 0;
    p->started = 1;
    q_put(p, it);
    pthread_mutex_unlock(&p->mu);
}

static void on_audio(void *user, const vg_audio_t *a)
{
    push_t *p = user;
    if (!a || !a->len) return;
    pthread_mutex_lock(&p->mu);
    q_shed(p, a->len);
    if (!p->started || p->need_key) {
        pthread_mutex_unlock(&p->mu);
        return;
    }
    item_t *it = calloc(1, sizeof *it);
    if (it && (it->copy = malloc(a->len))) {
        memcpy(it->copy, a->data, a->len);
        it->data = it->copy;
        it->len = a->len;
        it->audio = 1;
        it->pts_us = a->pts_us;
        it->ai = *a->info;
        it->samples = a->samples;
        q_put(p, it);
    } else {
        free(it);
    }
    pthread_mutex_unlock(&p->mu);
}

/* The next item, waiting up to `ms`; NULL none. */
static item_t *q_take(push_t *p, int ms)
{
    pthread_mutex_lock(&p->mu);
    if (!p->head && !p->quit) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += ms / 1000;
        ts.tv_nsec += (long)(ms % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&p->cv, &p->mu, &ts);
    }
    item_t *it = p->head;
    if (it) {
        p->head = it->next;
        if (!p->head) p->tail = NULL;
        p->q_bytes -= it->len;
        it->next = NULL;
    }
    pthread_mutex_unlock(&p->mu);
    return it;
}

/* ---- status ---------------------------------------------------------------------- */

static void set_state(push_t *p, rtmp_push_state_t s, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void set_state(push_t *p, rtmp_push_state_t s, const char *fmt, ...)
{
    char msg[sizeof p->st.message] = "";
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(msg, sizeof msg, fmt, ap);
        va_end(ap);
    }
    pthread_mutex_lock(&p->mu);
    int news = p->st.state != s || strcmp(p->st.message, msg);
    p->st.state = s;
    snprintf(p->st.message, sizeof p->st.message, "%s", msg);
    if (s != RTMP_PUSH_ERROR) p->st.retry_in = 0;
    pthread_mutex_unlock(&p->mu);
    if (!news) return;
    static const char *const names[] = { "off", "waiting", "connecting", "live", "failed" };
    if (s == RTMP_PUSH_CONNECTING) return;
    vg_log("rtmp push %s: %s%s%s", p->cfg.name, names[s], msg[0] ? ": " : "", msg);
}

/* ---- one connection ------------------------------------------------------------------ */

enum { AUD_NONE, AUD_PASS, AUD_ENC };

typedef struct {
    push_t      *p;
    rtmp_conn_t  c;
    uint64_t     base_us;               /* the first keyframe's time: RTMP's 0 */
    rtmp_ps_t    sent_ps;               /* the parameter sets of the sequence header sent */
    uint8_t     *ps_copy;
    vg_codec_t   codec;
    uint8_t     *buf;                   /* an AU's NAL units, length-prefixed */
    size_t       buf_cap;
    /* sound */
    int          amode;
    vg_audio_info_t pass_ai;            /* AUD_PASS: the camera's AAC */
    uint64_t     a_samples;             /* AUD_ENC: 48 kHz samples sent since base */
    uint64_t     cam_last_us;           /* the camera's last frame's time (AUD_ENC); 0 none */
    vg_audio_info_t dec_ai;
    audio_dec_t *dec;
    resampler_t *rs;
    aac_enc_t   *enc;
    int          enc_live;              /* the encoder carries the sound (silence as zeros) */
    uint64_t     enc_origin;            /* a_samples when the encoder started */
    int16_t     *pcm, *pcm48;
    size_t       pcm48_cap;
    int          failed;
    int          again;                 /* ended to connect again at once */
    /* counters */
    uint64_t     bytes;
    uint64_t     win_bytes;
    int64_t      win_ms, live_ms;
} sess_t;

static int send_av(sess_t *s, uint8_t type, uint64_t pts_us, const uint8_t *head, size_t hl, const uint8_t *body,
                   size_t bl)
{
    uint32_t ts = pts_us > s->base_us ? (uint32_t)((pts_us - s->base_us) / 1000) : 0;
    if (rtmp_send_av(&s->c, type, ts, head, hl, body, bl, WRITE_MS) < 0) {
        s->failed = 1;
        return -1;
    }
    s->bytes += hl + bl;
    s->win_bytes += hl + bl;
    return 0;
}

/* At `pts_us`: the session's start, or the keyframe a new one comes with,
 * so the server's timestamps never go back. */
static int send_video_seq(sess_t *s, const rtmp_ps_t *ps, uint64_t pts_us)
{
    uint8_t body[4096];
    long n = flv_video_seq(body, sizeof body, ps);
    if (n < 0) {
        snprintf(s->c.err, sizeof s->c.err, "the stream's parameter sets do not parse");
        return -1;
    }
    if (send_av(s, RTMP_MSG_VIDEO, pts_us, NULL, 0, body, (size_t)n) < 0) return -1;
    /* Kept: the next keyframe's are compared with them. */
    size_t tot = 0;
    for (int i = 0; i < ps->n; ++i) tot += ps->len[i];
    uint8_t *cp = malloc(tot ? tot : 1);
    if (!cp) return -1;
    free(s->ps_copy);
    s->ps_copy = cp;
    s->sent_ps = *ps;
    for (int i = 0, at = 0; i < ps->n; ++i) {
        memcpy(cp + at, ps->ps[i], ps->len[i]);
        s->sent_ps.ps[i] = cp + at;
        at += (int)ps->len[i];
    }
    return 0;
}

static int send_aac(sess_t *s, uint64_t pts_us, const uint8_t *au, size_t len)
{
    uint8_t h[2];
    flv_aac_head(h, 0);
    return send_av(s, RTMP_MSG_AUDIO, pts_us, h, 2, au, len);
}

static uint64_t a_time(const sess_t *s, uint64_t samples) { return s->base_us + samples * 1000000u / AAC_RATE; }

static void on_aac(void *user, const uint8_t *au, size_t len, uint64_t first)
{
    sess_t *s = user;
    if (s->failed) return;
    if (send_aac(s, a_time(s, s->enc_origin + first), au, len) < 0) return;
}

/* Zeros through the encoder up to `upto` (its time), or silent access
 * units before it carries the sound: the track goes on through gaps. */
static int fill_silence(sess_t *s, uint64_t upto_us)
{
    static const int16_t zeros[AAC_FRAME];
    /* The video's time jumped (the camera's clock, NTP): the sound's jumps
     * with it, on a frame's boundary, rather than an hour of silence in a
     * burst. The encoder starts again there, as for the camera's own jump. */
    uint64_t now = a_time(s, s->a_samples);
    if (upto_us > now + AUDIO_JUMP_US) {
        s->a_samples += (upto_us - now) * AAC_RATE / 1000000u / AAC_FRAME * AAC_FRAME;
        if (s->enc_live) {
            s->enc_origin = s->a_samples;
            aac_enc_close(s->enc);
            char err[96];
            s->enc = aac_enc_open(AAC_RATE, 1, AAC_BITRATE, err, sizeof err);
            if (!s->enc) return -1;
        }
    }
    while (!s->failed && a_time(s, s->a_samples + AAC_FRAME) <= upto_us) {
        if (s->enc_live) {
            if (aac_enc_push(s->enc, zeros, AAC_FRAME, on_aac, s) < 0) return -1;
        } else {
            const uint8_t *sil;
            size_t n = aac_silent(1, &sil);
            if (send_aac(s, a_time(s, s->a_samples), sil, n) < 0) return -1;
        }
        s->a_samples += AAC_FRAME;
    }
    return s->failed ? -1 : 0;
}

/* The camera's G.711 or Opus frame: decoded, mixed to mono, made 48 kHz,
 * encoded. */
static int camera_frame(sess_t *s, const item_t *it)
{
    if (!s->enc) return 0;                  /* no encoder: silence goes on */
    if (!s->dec || !audio_info_same(&s->dec_ai, &it->ai)) {
        char err[96];
        audio_dec_close(s->dec);
        resample_free(s->rs);
        s->rs = NULL;
        s->dec = audio_dec_open(&it->ai, err, sizeof err);
        s->dec_ai = it->ai;
        if (!s->dec) return 0;
    }
    if (!s->pcm && !(s->pcm = malloc(AUDIO_DEC_MAX_SAMPLES * sizeof *s->pcm))) return -1;
    unsigned rate = 0, ch = 0;
    int n = audio_dec_frame(s->dec, it->data, it->len, s->pcm, AUDIO_DEC_MAX_SAMPLES, &rate, &ch);
    if (n <= 0 || !rate || !ch) return 0;
    if (ch > 1) {                           /* to mono: the channels' mean */
        for (int i = 0; i < n; ++i) {
            int sum = 0;
            for (unsigned k = 0; k < ch; ++k) sum += s->pcm[i * (int)ch + (int)k];
            s->pcm[i] = (int16_t)(sum / (int)ch);
        }
    }
    if (!s->rs) s->rs = resample_new(rate, AAC_RATE, 1, 1);
    if (!s->rs) return 0;
    size_t cap = resample_out_max(s->rs, (size_t)n);
    if (cap > s->pcm48_cap) {
        int16_t *nb = realloc(s->pcm48, cap * sizeof *nb);
        if (!nb) return -1;
        s->pcm48 = nb;
        s->pcm48_cap = cap;
    }
    size_t m = resample_run(s->rs, s->pcm, (size_t)n, s->pcm48, cap);

    /* Where the frame goes on the sound's time: a gap filled, a frame
     * far behind dropped, one far ahead (the camera's clock jumped) a jump. */
    uint64_t now = a_time(s, s->a_samples);
    if (it->pts_us + AUDIO_LATE_US < now) return 0;
    if (!s->enc_live || it->pts_us > now + AUDIO_JUMP_US) {
        /* The encoder starts here (or again): its own count from now on,
         * on a frame's boundary of the time sent. */
        if (it->pts_us > now) s->a_samples += (it->pts_us - now) * AAC_RATE / 1000000u / AAC_FRAME * AAC_FRAME;
        s->enc_live = 1;
        s->enc_origin = s->a_samples;
        aac_enc_close(s->enc);
        char err[96];
        s->enc = aac_enc_open(AAC_RATE, 1, AAC_BITRATE, err, sizeof err);
        if (!s->enc) return -1;
    } else if (it->pts_us > now + AAC_FRAME * 1000000u / AAC_RATE) {
        if (fill_silence(s, it->pts_us) < 0) return -1;
    }
    if (aac_enc_push(s->enc, s->pcm48, m, on_aac, s) < 0) return -1;
    s->a_samples += m;
    /* Whole frames only are counted as sent: the encoder's partial one
     * is counted when it is (its own count is exact). */
    s->cam_last_us = it->pts_us;
    return s->failed ? -1 : 0;
}

static void sess_free(sess_t *s)
{
    audio_dec_close(s->dec);
    resample_free(s->rs);
    aac_enc_close(s->enc);
    free(s->pcm);
    free(s->pcm48);
    free(s->buf);
    free(s->ps_copy);
    rtmp_close(&s->c);
}

static void status_live(push_t *p, sess_t *s, int final)
{
    int64_t now = mono_ms();
    pthread_mutex_lock(&p->mu);
    if (now - s->win_ms >= 2000 || final) {
        if (now > s->win_ms) p->st.kbps = (unsigned)(s->win_bytes * 8 / (uint64_t)(now - s->win_ms));
        s->win_bytes = 0;
        s->win_ms = now;
    }
    p->st.bytes = s->bytes;
    p->st.live_s = (now - s->live_ms) / 1000;
    p->st.dropped = p->dropped;
    pthread_mutex_unlock(&p->mu);
}

static const char *server_of(const rtmp_url_t *u, char *out, size_t cap)
{
    snprintf(out, cap, "%s", u->tc_url);
    out[strcspn(out, "?")] = 0;             /* a token in the app's query is not shown */
    return out;
}

/* One connection, from the tap's opening to its loss: 1 when the camera's
 * stream is not there (waited for), 2 to connect again at once, 0 when it
 * ran and ended (quit), -1 failed (p->st.message). */
static int session(push_t *p)
{
    rtmp_url_t u;
    char err[192];
    if (rtmp_url_parse(p->cfg.url, p->cfg.key, &u, err, sizeof err) < 0) {
        set_state(p, RTMP_PUSH_ERROR, "%s", err);
        return -1;
    }
    char srv[160];
    pthread_mutex_lock(&p->mu);
    server_of(&u, p->st.server, sizeof p->st.server);
    pthread_mutex_unlock(&p->mu);
    snprintf(srv, sizeof srv, "%s", p->st.server);
    int ch = p->cfg.channel - 1, sub = !strcmp(p->cfg.stream, "sub");
    if (!stream_tap_exists(ch, sub)) {
        set_state(p, RTMP_PUSH_WAITING, "channel %d's %s stream is not running", ch + 1, sub ? "sub" : "main");
        return 1;
    }
    set_state(p, RTMP_PUSH_CONNECTING, NULL);

    pthread_mutex_lock(&p->mu);
    q_clear(p);
    p->started = 0;
    p->need_key = 0;
    p->dropped = 0;
    pthread_mutex_unlock(&p->mu);
    int want_cam = !strcmp(p->cfg.audio, "camera");
    stream_tap_t *tap = stream_tap_open_av(ch, sub, on_video, want_cam ? on_audio : NULL, p);
    if (!tap) {
        set_state(p, RTMP_PUSH_WAITING, "channel %d's %s stream is not running", ch + 1, sub ? "sub" : "main");
        return 1;
    }
    stream_tap_keyframe(ch, sub);

    /* The first keyframe (the GOP so far comes first, when kept). */
    item_t *first = NULL;
    for (int64_t until = mono_ms() + FIRST_KEY_MS; !p->quit && mono_ms() < until;) {
        item_t *it = q_take(p, 500);
        if (!it) continue;
        if (!it->audio && it->key) {
            first = it;
            break;
        }
        item_free(it);
    }
    if (!first) {
        stream_tap_close(tap);
        if (p->quit) return 0;
        set_state(p, RTMP_PUSH_ERROR, "no keyframe from channel %d's %s stream in %d s", ch + 1,
                  sub ? "sub" : "main", FIRST_KEY_MS / 1000);
        return -1;
    }

    sess_t s;
    memset(&s, 0, sizeof s);
    s.p = p;
    s.codec = first->codec;
    s.base_us = first->pts_us;
    rtmp_ps_t ps;
    if (rtmp_ps_from_au(first->codec, first->data, first->len, &ps) < 0) {
        item_free(first);
        stream_tap_close(tap);
        set_state(p, RTMP_PUSH_ERROR, "the stream's keyframes carry no parameter sets");
        return -1;
    }

    /* The sound, decided for this connection: the camera's, when it has
     * some, is known within moments of its first frame. */
    vg_audio_info_t cam;
    int have_cam = want_cam && stream_tap_audio_info(ch, &cam) == 0;
    for (int64_t until = mono_ms() + AUDIO_INFO_MS; want_cam && !have_cam && !p->quit && mono_ms() < until;) {
        struct timespec ts = { 0, 100 * 1000000L };
        nanosleep(&ts, NULL);
        have_cam = stream_tap_audio_info(ch, &cam) == 0;
    }
    char adesc[64] = "none";
    s.amode = AUD_NONE;
    if (want_cam && have_cam && cam.codec == VG_AUDIO_AAC && cam.config_len) {
        s.amode = AUD_PASS;
        s.pass_ai = cam;
        char t[48];
        audio_info_text(&cam, t, sizeof t);
        snprintf(adesc, sizeof adesc, "the camera's %s", t);
    } else if (want_cam || !strcmp(p->cfg.audio, "silent")) {
        s.amode = AUD_ENC;
        char e[96] = "";
        if (want_cam && aac_enc_available()) s.enc = aac_enc_open(AAC_RATE, 1, AAC_BITRATE, e, sizeof e);
        if (!want_cam) {
            snprintf(adesc, sizeof adesc, "silence (AAC 48 kHz)");
        } else if (!aac_enc_available()) {
            snprintf(adesc, sizeof adesc, "silence: this build has no AAC encoder");
        } else if (!s.enc) {
            snprintf(adesc, sizeof adesc, "silence: %.50s", e);
        } else if (have_cam) {
            char t[48];
            audio_info_text(&cam, t, sizeof t);
            snprintf(adesc, sizeof adesc, "AAC 48 kHz from %s", t);
        } else {
            snprintf(adesc, sizeof adesc, "silence until the camera's sound comes");
        }
    }
    vg_codec_t vc = first->codec;
    unsigned w = first->si.width, h = first->si.height;

    if (rtmp_open(&s.c, &u, 1, OPEN_MS, &p->quit) < 0) {
        snprintf(err, sizeof err, "%s", s.c.err);
        item_free(first);
        stream_tap_close(tap);
        sess_free(&s);
        if (p->quit) return 0;
        set_state(p, RTMP_PUSH_ERROR, "%s", err);
        return -1;
    }
    int ok = rtmp_send_meta(&s.c, vc, w, h, s.amode != AUD_NONE,
                            s.amode == AUD_PASS ? s.pass_ai.rate : AAC_RATE,
                            s.amode == AUD_PASS ? s.pass_ai.channels : 1) == 0 &&
             send_video_seq(&s, &ps, s.base_us) == 0;
    if (ok && s.amode != AUD_NONE) {
        uint8_t hd[2], asc[2];
        flv_aac_head(hd, 1);
        if (s.amode == AUD_PASS) ok = send_av(&s, RTMP_MSG_AUDIO, s.base_us, hd, 2, s.pass_ai.config,
                                              s.pass_ai.config_len) == 0;
        else ok = aac_asc_make(2, AAC_RATE, 1, asc) == 2 && send_av(&s, RTMP_MSG_AUDIO, s.base_us, hd, 2, asc, 2) == 0;
    }
    pthread_mutex_lock(&p->mu);
    snprintf(p->st.video, sizeof p->st.video, "%s %ux%u", vg_codec_name(vc), w, h);
    snprintf(p->st.audio, sizeof p->st.audio, "%s", adesc);
    pthread_mutex_unlock(&p->mu);
    s.live_ms = s.win_ms = mono_ms();
    if (ok) {
        set_state(p, RTMP_PUSH_LIVE, "%s", srv);
        vg_log("rtmp push %s: %s %ux%u, sound: %s", p->cfg.name, vg_codec_name(vc), w, h, adesc);
    }

    item_t *it = first;
    int64_t told = 0;
    unsigned told_dropped = 0;
    while (ok && !p->quit) {
        if (!it) it = q_take(p, 500);
        /* The server's messages: its acknowledgements, pings, an end. */
        rtmp_msg_t m;
        while (ok && vg_conn_readable(s.c.c, 0)) {
            int rc = rtmp_poll(&s.c, &m, 0);
            if (rc < 0) ok = 0;
            if (rc <= 0) break;
        }
        if (!ok || !it) {
            status_live(p, &s, 0);
            continue;
        }
        if (!it->audio) {
            if (it->codec != s.codec) {
                snprintf(s.c.err, sizeof s.c.err, "the camera's stream changed to %s", vg_codec_name(it->codec));
                ok = 0;
                break;
            }
            if (it->key) {
                rtmp_ps_t kp;
                if (rtmp_ps_from_au(it->codec, it->data, it->len, &kp) == 0 && !rtmp_ps_same(&kp, &s.sent_ps) &&
                    send_video_seq(&s, &kp, it->pts_us) < 0) {
                    ok = 0;
                    break;
                }
            }
            /* Each unit's 4-byte length in place of its start code (3 or
             * 4 bytes): a byte more for each 3-byte one. */
            long n = -1;
            for (int pass = 0; pass < 2 && n < 0; ++pass) {
                size_t want = it->len + (pass ? it->len / 2 : 0) + 256;
                if (want > s.buf_cap) {
                    uint8_t *nb = realloc(s.buf, want);
                    if (!nb) break;
                    s.buf = nb;
                    s.buf_cap = want;
                }
                n = flv_video_nals(s.buf, s.buf_cap, it->codec, it->data, it->len);
            }
            if (n < 0) {
                snprintf(s.c.err, sizeof s.c.err, "out of memory");
                ok = 0;
                break;
            }
            if (n > 0) {
                uint8_t hd[8];
                size_t hl = flv_video_head(hd, it->codec, it->key);
                if (send_av(&s, RTMP_MSG_VIDEO, it->pts_us, hd, hl, s.buf, (size_t)n) < 0) ok = 0;
            }
            /* The sound's track goes on through the camera's silences. */
            if (ok && s.amode == AUD_ENC && it->pts_us > s.base_us &&
                (!s.cam_last_us || it->pts_us > s.cam_last_us + SILENCE_AFTER_US) &&
                fill_silence(&s, it->pts_us) < 0)
                ok = 0;
        } else if (it->pts_us >= s.base_us) {
            if (s.amode == AUD_PASS) {
                if (!audio_info_same(&it->ai, &s.pass_ai)) {
                    snprintf(s.c.err, sizeof s.c.err, "the camera's sound changed: connecting again");
                    ok = 0;
                } else if (send_aac(&s, it->pts_us, it->data, it->len) < 0) {
                    ok = 0;
                }
            } else if (s.amode == AUD_ENC && it->ai.codec == VG_AUDIO_AAC && it->ai.config_len) {
                /* The camera's AAC came after the sound was chosen: sent
                 * as it is, on a connection of its own. */
                snprintf(s.c.err, sizeof s.c.err, "the camera's sound came, AAC: connecting again to send it");
                s.again = 1;
                ok = 0;
            } else if (s.amode == AUD_ENC && camera_frame(&s, it) < 0) {
                if (!s.failed) snprintf(s.c.err, sizeof s.c.err, "the camera's sound will not encode");
                ok = 0;
            }
        }
        item_free(it);
        it = NULL;
        status_live(p, &s, 0);
        int64_t now = mono_ms();
        if (p->dropped != told_dropped && now - told >= 60000) {
            vg_log("rtmp push %s: %u frames dropped: the network takes the stream more slowly than the camera "
                   "sends it", p->cfg.name, p->dropped - told_dropped);
            told_dropped = p->dropped;
            told = now;
        }
    }
    item_free(it);
    stream_tap_close(tap);
    pthread_mutex_lock(&p->mu);
    q_clear(p);
    pthread_mutex_unlock(&p->mu);
    status_live(p, &s, 1);
    snprintf(err, sizeof err, "%s", s.c.err);
    int again = s.again;
    sess_free(&s);
    if (p->quit) return 0;
    if (again) {
        set_state(p, RTMP_PUSH_CONNECTING, NULL);
        vg_log("rtmp push %s: %s", p->cfg.name, err);
        return 2;
    }
    set_state(p, RTMP_PUSH_ERROR, "%s", err[0] ? err : "the connection ended");
    return -1;
}

static void *run(void *arg)
{
    push_t *p = arg;
    vg_thread_name("rtmp %s", p->cfg.name);
    int backoff = 0;
    while (!p->quit) {
        int rc = session(p);
        if (p->quit) break;
        int wait;
        if (rc == 2) {
            continue;
        } else if (rc > 0) {
            wait = WAIT_STREAM_S;
        } else {
            backoff = backoff ? (backoff * 2 > RETRY_MAX_S ? RETRY_MAX_S : backoff * 2) : RETRY_FIRST_S;
            /* A connection that ran a while starts the back-off again. */
            pthread_mutex_lock(&p->mu);
            if (p->st.live_s >= 60) backoff = RETRY_FIRST_S;
            p->st.reconnects++;
            pthread_mutex_unlock(&p->mu);
            wait = backoff;
        }
        for (int left = wait; left > 0 && !p->quit; --left) {
            pthread_mutex_lock(&p->mu);
            if (p->st.state == RTMP_PUSH_ERROR) p->st.retry_in = left;
            if (!p->quit) {
                struct timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                ts.tv_sec += 1;
                pthread_cond_timedwait(&p->cv, &p->mu, &ts);
            }
            pthread_mutex_unlock(&p->mu);
        }
    }
    return NULL;
}

/* ---- the entries ------------------------------------------------------------------- */

static push_t *push_new(const config_rtmp_push_t *cfg)
{
    push_t *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->cfg = *cfg;
    pthread_mutex_init(&p->mu, NULL);
    pthread_cond_init(&p->cv, NULL);
    snprintf(p->st.name, sizeof p->st.name, "%s", cfg->name);
    p->st.state = RTMP_PUSH_OFF;
    if (!cfg->enabled) return p;
    p->st.state = RTMP_PUSH_CONNECTING;
    if (pthread_create(&p->th, NULL, run, p) == 0) {
        p->th_up = 1;
    } else {
        /* nothing would ever leave "connecting" */
        p->st.state = RTMP_PUSH_ERROR;
        snprintf(p->st.message, sizeof p->st.message, "cannot start its thread");
        vg_log("rtmp push %s: cannot start its thread", cfg->name);
    }
    return p;
}

/* Told first, all of them, then joined: their waits overlap. */
static void push_quit(push_t *p)
{
    if (!p || !p->th_up) return;
    pthread_mutex_lock(&p->mu);
    p->quit = 1;
    pthread_cond_broadcast(&p->cv);
    pthread_mutex_unlock(&p->mu);
}

static void push_end(push_t *p)
{
    if (!p) return;
    push_quit(p);
    if (p->th_up) pthread_join(p->th, NULL);
    q_clear(p);
    pthread_mutex_destroy(&p->mu);
    pthread_cond_destroy(&p->cv);
    memset(p->cfg.key, 0, sizeof p->cfg.key);
    free(p);
}

static int cfg_same(const config_rtmp_push_t *a, const config_rtmp_push_t *b)
{
    return !strcmp(a->name, b->name) && a->enabled == b->enabled && a->channel == b->channel &&
           !strcmp(a->stream, b->stream) && !strcmp(a->url, b->url) && !strcmp(a->key, b->key) &&
           !strcmp(a->audio, b->audio);
}

void rtmp_push_apply(const vigil_config_t *c)
{
    push_t *gone[CONFIG_RTMP_MAX * 2];
    int n_gone = 0;
    pthread_mutex_lock(&g_mu);
    push_t *next[CONFIG_RTMP_MAX] = { 0 };
    int n = c->n_rtmp_push < CONFIG_RTMP_MAX ? c->n_rtmp_push : CONFIG_RTMP_MAX;
    for (int i = 0; i < n; ++i) {
        const config_rtmp_push_t *e = &c->rtmp_push[i];
        for (int k = 0; k < g_n; ++k) {
            if (g_push[k] && cfg_same(&g_push[k]->cfg, e)) {
                next[i] = g_push[k];
                g_push[k] = NULL;
                break;
            }
        }
    }
    for (int k = 0; k < g_n; ++k)
        if (g_push[k]) gone[n_gone++] = g_push[k];
    g_n = 0;
    pthread_mutex_unlock(&g_mu);
    /* The old ones stop first: a renamed entry's server takes the new
     * one's publish only once the old has gone. */
    for (int k = 0; k < n_gone; ++k) push_quit(gone[k]);
    for (int k = 0; k < n_gone; ++k) push_end(gone[k]);
    for (int i = 0; i < n; ++i)
        if (!next[i]) {
            next[i] = push_new(&c->rtmp_push[i]);
            if (next[i] && c->rtmp_push[i].enabled)
                vg_log("rtmp push %s: channel %d's %s stream to %s", c->rtmp_push[i].name, c->rtmp_push[i].channel,
                       c->rtmp_push[i].stream, next[i]->st.server[0] ? next[i]->st.server : "its server");
        }
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < n; ++i) g_push[i] = next[i];
    g_n = n;
    pthread_mutex_unlock(&g_mu);
}

void rtmp_push_stop(void)
{
    push_t *all[CONFIG_RTMP_MAX];
    pthread_mutex_lock(&g_mu);
    int n = g_n;
    memcpy(all, g_push, sizeof all);
    memset(g_push, 0, sizeof g_push);
    g_n = 0;
    pthread_mutex_unlock(&g_mu);
    for (int k = 0; k < n; ++k) push_quit(all[k]);
    for (int k = 0; k < n; ++k) push_end(all[k]);
}

int rtmp_push_status(rtmp_push_status_t *st, int max)
{
    pthread_mutex_lock(&g_mu);
    int n = 0;
    for (int k = 0; k < g_n && n < max; ++k) {
        push_t *p = g_push[k];
        if (!p) continue;
        pthread_mutex_lock(&p->mu);
        st[n++] = p->st;
        pthread_mutex_unlock(&p->mu);
    }
    pthread_mutex_unlock(&g_mu);
    return n;
}
