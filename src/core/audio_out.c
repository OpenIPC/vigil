/* SPDX-License-Identifier: GPL-3.0-or-later */
/* audio_out.c — one camera's sound on the HDMI output (see audio_out.h). */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "audio_dec.h"
#include "audio_fmt.h"
#include "audio_out.h"
#include "hal_audio.h"
#include "log.h"
#include "resample.h"
#include "stream_tap.h"
#include "vg_thread.h"
#include "vg_wait.h"

#define Q_N          64             /* frames queued: 1.3 s of 20 ms G.711, 4 s of AAC at 16 kHz */
#define Q_BYTES      4096           /* the largest frame queued (an AAC AU is a few hundred bytes) */
#define GAP_MIN_US   60000          /* a gap filled with silence ... */
#define GAP_MAX_US   1000000        /* ... up to this; longer is a new start */
#define PREFILL_MS   60             /* silence ahead of the first frame: the network's jitter */
#define TAP_RETRY_S  1              /* a channel without a stream yet: asked again */
#define SINK_RETRY_S 10             /* an output that would not open */
#define CPU_SECS     60             /* the thread's CPU, measured over this */

typedef struct {
    uint8_t         data[Q_BYTES];
    size_t          len;
    vg_audio_info_t ai;
    uint64_t        pts;
    unsigned        samples;
} qframe_t;

static struct {
    pthread_mutex_t lock;
    pthread_cond_t  cond;
    pthread_t       th;
    int             up;
    int             stop;
    int             want;           /* the channel asked for, -1 none */
    int             want_fed;       /* ... its sound pushed (audio_out_feed: playback), not tapped */
    unsigned        brk;            /* +1 at each audio_out_feed_break */
    unsigned        feed_gain;      /* playback's own volume, percent (atomic) */
    unsigned        gen;            /* the tap's: frames of an older one are dropped */
    qframe_t       *q;
    int             qh, qn;
    unsigned        dropped;        /* frames the full queue lost */
    unsigned        queued;         /* frames taken from the tap */
    audio_out_status_t st;
    /* the WAV file, when that is the output (the thread's own) */
    char            wav_path[256];
    FILE           *wav;
    uint64_t        wav_frames;
    time_t          wav_hdr_at;
} A = { .lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER, .want = -1, .feed_gain = 100 };

/* ---- the output: the platform's, or a WAV file ------------------------------ */

static void put_le32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

static void wav_header(void)
{
    uint8_t h[44];
    uint32_t data = (uint32_t)(A.wav_frames * 4);
    memcpy(h, "RIFF", 4);
    put_le32(h + 4, 36 + data);
    memcpy(h + 8, "WAVEfmt ", 8);
    put_le32(h + 16, 16);
    h[20] = 1, h[21] = 0;                   /* PCM */
    h[22] = 2, h[23] = 0;                   /* stereo */
    put_le32(h + 24, AUDIO_OUT_RATE);
    put_le32(h + 28, AUDIO_OUT_RATE * 4);
    h[32] = 4, h[33] = 0;
    h[34] = 16, h[35] = 0;
    memcpy(h + 36, "data", 4);
    put_le32(h + 40, data);
    long at = ftell(A.wav);
    fseek(A.wav, 0, SEEK_SET);
    fwrite(h, 1, sizeof h, A.wav);
    fseek(A.wav, at < 44 ? 44 : at, SEEK_SET);
    fflush(A.wav);
}

/* The output's format for a camera's: the WAV file's 48 kHz stereo, or
 * the platform's choice. */
static void sink_pick(unsigned src_rate, unsigned src_ch, unsigned *rate, unsigned *ch)
{
    *rate = AUDIO_OUT_RATE;
    *ch = 2;
    if (A.wav_path[0]) return;
    hal_audio_pick(src_rate, src_ch, rate, ch);
    audio_out_pick_check(rate, ch);
}

static int sink_open(unsigned rate, unsigned ch, char *why, size_t cap)
{
    if (A.wav_path[0]) {
        if (!A.wav) {
            A.wav = fopen(A.wav_path, "wb");
            if (!A.wav) {
                snprintf(why, cap, "%.40s: %.30s", A.wav_path, strerror(errno));
                return -1;
            }
            A.wav_frames = 0;
            wav_header();
        }
        return 0;
    }
    if (hal_audio_open(rate, ch) < 0) {
        snprintf(why, cap, "no sound output on this board");
        return -1;
    }
    return 0;
}

static int sink_write(const int16_t *pcm, unsigned frames)
{
    if (!A.wav_path[0]) return hal_audio_write(pcm, frames);
    if (!A.wav || fwrite(pcm, 4, frames, A.wav) != frames) return -1;
    A.wav_frames += frames;
    time_t now = time(NULL);
    if (now != A.wav_hdr_at) {
        A.wav_hdr_at = now;
        wav_header();
    }
    return (int)frames;
}

static void sink_close(void)
{
    if (A.wav_path[0]) return;              /* one file for the whole run */
    hal_audio_close();
}

/* `frames` frames of silence; `ch` channels, at most 2 */
static int sink_silence(unsigned frames, unsigned ch)
{
    static const int16_t zero[2 * 480];
    const unsigned max = 2 * 480 / ch;
    while (frames) {
        unsigned n = frames < max ? frames : max;
        if (sink_write(zero, n) < 0) return -1;
        frames -= n;
    }
    return 0;
}

/* ---- the tap (the camera's session thread) ------------------------------------ */

static void on_frame(void *user, const vg_audio_t *a)
{
    unsigned gen = (unsigned)(uintptr_t)user;
    pthread_mutex_lock(&A.lock);
    if (gen == A.gen && A.q && a->len <= Q_BYTES) {
        if (A.qn == Q_N) {                  /* the oldest goes: never wait */
            A.qh = (A.qh + 1) % Q_N;
            --A.qn;
            ++A.dropped;
        }
        qframe_t *f = &A.q[(A.qh + A.qn) % Q_N];
        memcpy(f->data, a->data, a->len);
        f->len = a->len;
        f->ai = *a->info;
        f->pts = a->pts_us;
        f->samples = a->samples;
        ++A.qn;
        ++A.queued;
        pthread_cond_signal(&A.cond);
    }
    pthread_mutex_unlock(&A.lock);
}

/* ---- the thread ------------------------------------------------------------------ */

static void set_status(int ch, int playing, const vg_audio_info_t *ai, const char *why)
{
    pthread_mutex_lock(&A.lock);
    A.st.ch = ch;
    A.st.playing = playing;
    if (ai) A.st.ai = *ai;
    else memset(&A.st.ai, 0, sizeof A.st.ai);
    snprintf(A.st.why, sizeof A.st.why, "%.63s", why);
    pthread_mutex_unlock(&A.lock);
}

static uint64_t thread_cpu_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static uint64_t mono_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

typedef struct {
    int             ch;             /* what plays: the tap's channel */
    int             fed;            /* its frames pushed (playback), no tap */
    unsigned        brk;
    stream_tap_t   *tap;
    time_t          tap_retry;
    audio_dec_t    *dec;
    vg_audio_info_t dec_ai;         /* what dec is for (or failed for) */
    int             dec_failed;
    resampler_t    *rs;             /* NULL: the camera's PCM is the output's format */
    unsigned        rs_rate, rs_ch; /* the camera's PCM the conversion was set for */
    unsigned        out_rate, out_ch;   /* the output's format for it (sink_pick) */
    int             sink_up;
    unsigned        sink_rate, sink_ch; /* the format the output is open at */
    time_t          sink_retry;
    char            sink_why[80];
    int             have_next;
    uint64_t        next_pts;
    uint64_t        last_frame_at;
    int16_t        *pcm, *pcm2, *out;
    size_t          out_cap;
    /* CPU, over CPU_SECS */
    uint64_t        cpu_at, cpu_t0;
    int             told_playing;
    uint64_t        start_at, start_cpu;  /* the thread's start, for its total at the end */
    double          played_s;           /* seconds out */
    unsigned        frames, behind, bad;    /* camera frames: played, dropped (ahead), broken */
    unsigned        lost_told;          /* dropped, up to the last minute's line */
} player_t;

static void player_reset(player_t *p)
{
    audio_dec_close(p->dec);
    p->dec = NULL;
    memset(&p->dec_ai, 0, sizeof p->dec_ai);
    p->dec_failed = 0;
    resample_free(p->rs);
    p->rs = NULL;
    p->rs_rate = p->rs_ch = 0;
    p->out_rate = p->out_ch = 0;
    p->have_next = 0;
    p->told_playing = 0;
}

/* Switch to channel `ch` (-1: none): the old tap closed (its frames are
 * not taken after that), the queue emptied, a new tap. */
static void player_switch(player_t *p, int ch, int fed)
{
    if (p->tap) stream_tap_close(p->tap);
    p->tap = NULL;
    pthread_mutex_lock(&A.lock);
    ++A.gen;
    unsigned gen = A.gen;
    A.qh = A.qn = 0;
    pthread_mutex_unlock(&A.lock);
    player_reset(p);
    if (ch != p->ch || fed != p->fed) {
        if (ch >= 0)
            vg_log("audio: CH%d%s to the %s", ch + 1, fed ? " (a recording)" : "", A.wav_path[0] ? "WAV file" : "HDMI output");
        else vg_log("audio: off");
    }
    p->ch = ch;
    p->fed = fed;
    if (ch < 0) {
        if (p->sink_up) sink_close();
        p->sink_up = 0;
        set_status(-1, 0, NULL, "");
        return;
    }
    if (fed) {
        /* Playback pushes the recording's frames (audio_out_push). */
        p->last_frame_at = mono_us();
        set_status(ch, 0, NULL, "waiting for the recording's sound");
        return;
    }
    p->tap = stream_tap_open_av(ch, 0, NULL, on_frame, (void *)(uintptr_t)gen);
    p->tap_retry = vg_mono_s() + TAP_RETRY_S;
    p->last_frame_at = mono_us();
    set_status(ch, 0, NULL, p->tap ? "waiting for the camera's sound" : "the camera is not running");
}

/* One frame, decoded, resampled, out. */
static void player_frame(player_t *p, const qframe_t *f)
{
    char why[80];
    if (!audio_info_same(&f->ai, &p->dec_ai)) {
        player_reset(p);
        p->dec_ai = f->ai;
        p->dec = audio_dec_open(&f->ai, why, sizeof why);
        char t[48];
        audio_info_text(&f->ai, t, sizeof t);
        if (!p->dec) {
            p->dec_failed = 1;
            vg_log("audio: CH%d: %s: %s; not played", p->ch + 1, t, why);
            set_status(p->ch, 0, &f->ai, why);
            return;
        }
    }
    if (p->dec_failed || !p->dec) return;
    unsigned rate = 0, ch = 0;
    int n = audio_dec_frame(p->dec, f->data, f->len, p->pcm, AUDIO_DEC_MAX_SAMPLES, &rate, &ch);
    if (n < 0) ++p->bad;
    if (n <= 0 || !rate || !ch) return;
    ++p->frames;
    /* More than two channels: the first two. */
    const int16_t *in = p->pcm;
    unsigned in_ch = ch;
    if (ch > 2) {
        for (int i = 0; i < n; ++i) {
            p->pcm2[2 * i] = p->pcm[(size_t)i * ch];
            p->pcm2[2 * i + 1] = p->pcm[(size_t)i * ch + 1];
        }
        in = p->pcm2;
        in_ch = 2;
    }
    if (!p->out_rate || rate != p->rs_rate || in_ch != p->rs_ch) {
        resample_free(p->rs);
        p->rs = NULL;
        p->rs_rate = rate;
        p->rs_ch = in_ch;
        sink_pick(rate, in_ch, &p->out_rate, &p->out_ch);
        /* the camera's format is the output's: played as it comes */
        if ((rate != p->out_rate || in_ch != p->out_ch) &&
            !(p->rs = resample_new(rate, p->out_rate, in_ch, p->out_ch))) {
            vg_log("audio: CH%d: cannot resample %u Hz to %u Hz", p->ch + 1, rate, p->out_rate);
            p->out_rate = 0;
            p->dec_failed = 1;
            return;
        }
    }
    const unsigned oc = p->out_ch;
    size_t got = (size_t)n;
    int16_t *out = (int16_t *)in;
    if (p->rs) {
        size_t need = resample_out_max(p->rs, (size_t)n);
        if (need > p->out_cap) {
            int16_t *o = realloc(p->out, need * 2 * sizeof *o);
            if (!o) return;
            p->out = o;
            p->out_cap = need;
        }
        got = resample_run(p->rs, in, (size_t)n, p->out, p->out_cap);
        out = p->out;
    }
    /* A recording at playback's own volume, under the output's. */
    unsigned gain = p->fed ? __atomic_load_n(&A.feed_gain, __ATOMIC_RELAXED) : 100;
    if (gain < 100)
        for (size_t i = 0; i < got * oc; ++i) out[i] = (int16_t)(out[i] * (int)gain / 100);

    time_t now = vg_mono_s();
    /* another format than the output is open at (another camera, or its
     * rate changed): opened again at this one */
    if (p->sink_up && (p->sink_rate != p->out_rate || p->sink_ch != oc)) {
        sink_close();
        p->sink_up = 0;
        p->sink_retry = 0;
    }
    if (!p->sink_up) {
        if (now < p->sink_retry) return;
        if (sink_open(p->out_rate, oc, p->sink_why, sizeof p->sink_why) < 0) {
            vg_log("audio: CH%d: %s; trying again in %d s", p->ch + 1, p->sink_why, SINK_RETRY_S);
            set_status(p->ch, 0, &f->ai, p->sink_why);
            p->sink_retry = now + SINK_RETRY_S;
            return;
        }
        p->sink_up = 1;
        p->sink_rate = p->out_rate;
        p->sink_ch = oc;
        p->have_next = 0;
        if (!A.wav_path[0]) sink_silence(p->out_rate * PREFILL_MS / 1000, oc);
    }
    /* A gap in the camera's sound: silence, so what follows keeps its time. */
    if (p->have_next && f->pts > p->next_pts + GAP_MIN_US && f->pts < p->next_pts + GAP_MAX_US)
        sink_silence((unsigned)((f->pts - p->next_pts) * p->out_rate / 1000000u), oc);
    p->have_next = 1;
    p->next_pts = f->pts + (uint64_t)n * 1000000u / rate;
    p->played_s += (double)got / p->out_rate;
    if (sink_write(out, (unsigned)got) < 0) {
        vg_log("audio: CH%d: the output failed; opening it again in %d s", p->ch + 1, SINK_RETRY_S);
        sink_close();
        p->sink_up = 0;
        p->sink_retry = now + SINK_RETRY_S;
        set_status(p->ch, 0, &f->ai, "the output failed");
        return;
    }
    if (!p->told_playing) {
        char t[48];
        audio_info_text(&f->ai, t, sizeof t);
        if (p->rs)
            vg_log("audio: CH%d: %s, resampled to %u Hz %s, playing", p->ch + 1, t, p->out_rate,
                   oc == 1 ? "mono" : "stereo");
        else vg_log("audio: CH%d: %s, played as it comes, playing", p->ch + 1, t);
        p->told_playing = 1;
    }
    set_status(p->ch, 1, &f->ai, "");
}

static void *audio_thread(void *arg)
{
    vg_thread_name("audio-out");
    (void)arg;
    player_t p = { .ch = -1 };
    p.pcm = malloc(AUDIO_DEC_MAX_SAMPLES * sizeof *p.pcm);
    p.pcm2 = malloc(AUDIO_DEC_MAX_SAMPLES * sizeof *p.pcm2);
    p.cpu_at = p.start_at = mono_us();
    p.cpu_t0 = p.start_cpu = thread_cpu_us();
    qframe_t *f = malloc(sizeof *f);
    if (!p.pcm || !p.pcm2 || !f) {
        vg_log("audio: out of memory; no sound");
        free(p.pcm);
        free(p.pcm2);
        free(f);
        return NULL;
    }
    pthread_mutex_lock(&A.lock);
    while (!A.stop) {
        int want = A.want, fed = A.want_fed;
        if (want != p.ch || fed != p.fed || (p.ch >= 0 && !p.fed && !p.tap && vg_mono_s() >= p.tap_retry)) {
            pthread_mutex_unlock(&A.lock);
            player_switch(&p, want, fed);
            pthread_mutex_lock(&A.lock);
            continue;
        }
        if (A.brk != p.brk) {
            /* The recording jumped (a seek, a pause): what follows starts anew. */
            p.brk = A.brk;
            p.have_next = 0;
        }
        if (!A.qn) {
            vg_cond_wait_ms(&A.cond, &A.lock, 200);
            if (!A.qn && p.ch >= 0 && A.st.playing && mono_us() - p.last_frame_at > 1000000u) {
                A.st.playing = 0;
                snprintf(A.st.why, sizeof A.st.why, "%s", p.fed ? "no sound recorded here" : "no sound from the camera");
            }
        }
        /* The CPU it takes and what was dropped, said once a minute. */
        uint64_t now = mono_us();
        if (now - p.cpu_at >= (uint64_t)CPU_SECS * 1000000u) {
            uint64_t cpu = thread_cpu_us();
            A.st.cpu_permille = (unsigned)((cpu - p.cpu_t0) * 1000u / (now - p.cpu_at));
            int playing = A.st.playing;
            char t[48];
            audio_info_text(&A.st.ai, t, sizeof t);
            unsigned pm = A.st.cpu_permille, lost = A.dropped + p.behind - p.lost_told;
            p.lost_told += lost;
            pthread_mutex_unlock(&A.lock);
            if (playing)
                vg_log("audio: CH%d %s to %u Hz: %u.%u%% of a core", p.ch + 1, t, p.out_rate, pm / 10, pm % 10);
            if (lost) vg_log("audio: %u frames of sound dropped in %d s: the output takes it too slowly", lost, CPU_SECS);
            pthread_mutex_lock(&A.lock);
            p.cpu_at = now;
            p.cpu_t0 = cpu;
        }
        if (!A.qn) continue;
        *f = A.q[A.qh];
        A.qh = (A.qh + 1) % Q_N;
        --A.qn;
        /* Ahead of the output by more than AUDIO_OUT_MAX_MS: this frame goes. */
        uint64_t ahead_us = 0;
        for (int i = 0; i < A.qn; ++i) {
            const qframe_t *q = &A.q[(A.qh + i) % Q_N];
            if (q->ai.rate) ahead_us += (uint64_t)q->samples * 1000000u / q->ai.rate;
        }
        pthread_mutex_unlock(&A.lock);
        p.last_frame_at = mono_us();
        if (ahead_us <= (uint64_t)AUDIO_OUT_MAX_MS * 1000u) player_frame(&p, f);
        else {
            /* What is left out here is what the output is to catch up: as a
             * gap (player_frame) it would be played as silence as long, and
             * the queue would be as far ahead again, for good. */
            ++p.behind;
            p.have_next = 0;
        }
        pthread_mutex_lock(&A.lock);
    }
    pthread_mutex_unlock(&A.lock);
    if (A.queued) {
        uint64_t wall = mono_us() - p.start_at, cpu = thread_cpu_us() - p.start_cpu;
        unsigned pm = wall ? (unsigned)(cpu * 1000u / wall) : 0;
        vg_log("audio: %.1f s played in %.1f s, decoding and resampling took %.1f%% of a core; camera frames: "
               "%u taken, %u played, %u dropped behind the output, %u lost to a full queue, %u broken",
               p.played_s, (double)wall / 1e6, pm / 10.0, A.queued, p.frames, p.behind,
               A.dropped, p.bad);
    }
    if (p.tap) stream_tap_close(p.tap);
    player_reset(&p);
    if (p.sink_up) sink_close();
    free(p.pcm);
    free(p.pcm2);
    free(p.out);
    free(f);
    return NULL;
}

int audio_out_start(const char *wav)
{
    if (A.up) return 0;
    A.q = calloc(Q_N, sizeof *A.q);
    if (!A.q) return -1;
    snprintf(A.wav_path, sizeof A.wav_path, "%s", wav ? wav : "");
    A.stop = 0;
    A.st.ch = -1;
    if (pthread_create(&A.th, NULL, audio_thread, NULL) != 0) {
        free(A.q);
        A.q = NULL;
        return -1;
    }
    A.up = 1;
    char dec[160];
    audio_dec_describe(dec, sizeof dec);
    vg_log("audio: one camera at a time to the %s; decoders: %s", wav ? "WAV file" : "HDMI output", dec);
    return 0;
}

void audio_out_stop(void)
{
    if (!A.up) return;
    pthread_mutex_lock(&A.lock);
    A.stop = 1;
    pthread_cond_signal(&A.cond);
    pthread_mutex_unlock(&A.lock);
    pthread_join(A.th, NULL);
    A.up = 0;
    if (A.wav) {
        wav_header();
        fclose(A.wav);
        A.wav = NULL;
    }
    pthread_mutex_lock(&A.lock);
    free(A.q);
    A.q = NULL;
    A.qn = 0;
    pthread_mutex_unlock(&A.lock);
}

void audio_out_select(int ch)
{
    pthread_mutex_lock(&A.lock);
    A.want = ch;
    A.want_fed = 0;
    pthread_cond_signal(&A.cond);
    pthread_mutex_unlock(&A.lock);
}

void audio_out_feed(int ch)
{
    pthread_mutex_lock(&A.lock);
    A.want = ch;
    A.want_fed = ch >= 0;
    pthread_cond_signal(&A.cond);
    pthread_mutex_unlock(&A.lock);
}

void audio_out_push(const vg_audio_t *a)
{
    pthread_mutex_lock(&A.lock);
    int fed = A.want_fed;
    unsigned gen = A.gen;
    pthread_mutex_unlock(&A.lock);
    if (fed) on_frame((void *)(uintptr_t)gen, a);
}

void audio_out_feed_gain(unsigned pct)
{
    __atomic_store_n(&A.feed_gain, pct > 100 ? 100u : pct, __ATOMIC_RELAXED);
}

void audio_out_feed_break(void)
{
    pthread_mutex_lock(&A.lock);
    A.qh = A.qn = 0;
    ++A.brk;
    pthread_cond_signal(&A.cond);
    pthread_mutex_unlock(&A.lock);
}

int audio_out_selected(void)
{
    pthread_mutex_lock(&A.lock);
    int ch = A.want;
    pthread_mutex_unlock(&A.lock);
    return ch;
}

void audio_out_status(audio_out_status_t *st)
{
    pthread_mutex_lock(&A.lock);
    *st = A.st;
    if (!A.up) st->ch = -1;
    pthread_mutex_unlock(&A.lock);
}
