/* SPDX-License-Identifier: GPL-3.0-or-later */
/* talk_local.c — the recorder's own audio input into a talk session
 * (talk_local.h). A thread reads 20 ms at a time from the board's input
 * (or the WAV standing for it, at its own pace) and writes it to the
 * session, keeping the level for the screen's meter; it ends when the
 * UI lets go, when the session ends (the camera hung up, the channel
 * changed) or when the input gives nothing for INPUT_DEAD_MS (in
 * emulation MI_AI opens and never fills a frame). */
#define _DEFAULT_SOURCE
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "hal.h"
#include "hal_audio.h"
#include "log.h"
#include "talk_local.h"
#include "vg_thread.h"

#define BLOCK_MS       20
#define INPUT_DEAD_MS  3000
#define WAV_MAX        (16u << 20)

static struct {
    pthread_mutex_t lock;
    pthread_t   th;
    int         th_up, running;
    volatile int stop;
    talk_sess_t *s;
    int         ch;
    unsigned    level;
    talk_status_t last;
    char        error[96];
    char        wav[256];
    /* The WAV, loaded at start. */
    int16_t    *pcm;
    size_t      n;
    unsigned    rate, chans;
    unsigned    in_rate;
} g = { .lock = PTHREAD_MUTEX_INITIALIZER, .ch = -1 };

static long long mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void talk_local_set_wav(const char *path) { snprintf(g.wav, sizeof g.wav, "%s", path ? path : ""); }

int talk_local_available(void) { return g.wav[0] || hal_caps()->audio_in; }

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

/* A 16-bit PCM WAV into g.pcm. 0, or -1 with `why`. */
static int wav_load(char *why, size_t cap)
{
    FILE *f = fopen(g.wav, "rb");
    if (!f) {
        snprintf(why, cap, "cannot open %s", g.wav);
        return -1;
    }
    uint8_t h[12], c[8];
    unsigned fmt = 0, bits = 0;
    int rc = -1;
    if (fread(h, 1, 12, f) == 12 && !memcmp(h, "RIFF", 4) && !memcmp(h + 8, "WAVE", 4)) {
        while (fread(c, 1, 8, f) == 8) {
            uint32_t len = le32(c + 4);
            if (!memcmp(c, "fmt ", 4) && len >= 16) {
                uint8_t b[16];
                if (fread(b, 1, 16, f) != 16) break;
                fmt = b[0] | b[1] << 8;
                g.chans = b[2] | b[3] << 8;
                g.rate = le32(b + 4);
                bits = b[14] | b[15] << 8;
                fseek(f, (long)(len - 16 + (len & 1)), SEEK_CUR);
            } else if (!memcmp(c, "data", 4)) {
                if (fmt != 1 || bits != 16 || !g.chans || g.chans > 2 || g.rate < 8000 || g.rate > 48000 ||
                    len > WAV_MAX)
                    break;
                g.pcm = malloc(len ? len : 2);
                g.n = g.pcm ? fread(g.pcm, 2, len / 2, f) / g.chans : 0;
                rc = g.n ? 0 : -1;
                break;
            } else {
                fseek(f, (long)(len + (len & 1)), SEEK_CUR);
            }
        }
    }
    fclose(f);
    if (rc < 0) {
        free(g.pcm);
        g.pcm = NULL;
        snprintf(why, cap, "%s is not a 16-bit PCM WAV at 8..48 kHz", g.wav);
    }
    return rc;
}

static void *reader(void *arg)
{
    vg_thread_name("talk-local");
    (void)arg;
    unsigned rate = g.in_rate, n = rate * BLOCK_MS / 1000;
    int16_t *buf = malloc(n * sizeof *buf);
    size_t pos = 0;
    long long t0 = mono_ms(), heard = mono_ms(), blocks = 0;
    char err[96] = "";
    while (!g.stop && buf) {
        unsigned got = 0;
        if (g.pcm) {
            for (; got < n; ++got, pos = (pos + 1) % g.n) {
                long v = g.pcm[pos * g.chans];
                if (g.chans == 2) v = (v + g.pcm[pos * 2 + 1]) / 2;
                buf[got] = (int16_t)v;
            }
            ++blocks;
            long long due = t0 + blocks * BLOCK_MS - mono_ms();
            if (due > 0) usleep((useconds_t)due * 1000);
        } else {
            while (got < n && !g.stop) {
                int r = hal_audio_in_read(buf + got, n - got, 100);
                if (r < 0) {
                    snprintf(err, sizeof err, "the audio input failed");
                    break;
                }
                if (r == 0) break;
                got += (unsigned)r;
            }
            if (err[0]) break;
            if (!got) {
                if (mono_ms() - heard >= INPUT_DEAD_MS) {
                    snprintf(err, sizeof err, "the audio input gives no sound");
                    break;
                }
                continue;
            }
            heard = mono_ms();
        }
        double sum = 0;
        for (unsigned i = 0; i < got; ++i) sum += (double)buf[i] * buf[i];
        unsigned lvl = got ? (unsigned)(sqrt(sum / got) * 100 / 32768 * 3) : 0;   /* speech peaks near a third */
        pthread_mutex_lock(&g.lock);
        g.level = lvl > 100 ? 100 : lvl;
        pthread_mutex_unlock(&g.lock);
        if (talk_write(g.s, buf, got, rate) < 0) break;     /* the session ended: talk_status says why */
    }
    free(buf);
    if (!g.pcm) hal_audio_in_close();
    pthread_mutex_lock(&g.lock);
    talk_status(g.s, &g.last);
    snprintf(g.error, sizeof g.error, "%s", err[0] ? err : g.last.state == TALK_S_ENDED ? g.last.error : "");
    talk_close(g.s);
    g.s = NULL;
    g.ch = -1;
    g.level = 0;
    g.running = 0;
    pthread_mutex_unlock(&g.lock);
    if (err[0]) vg_log("talk: from the recorder: %s", err);
    free(g.pcm);
    g.pcm = NULL;
    return NULL;
}

/* The last thread gone (it may have ended by itself). */
static void reap(void)
{
    if (g.th_up) {
        g.stop = 1;
        pthread_join(g.th, NULL);
        g.th_up = 0;
    }
}

/* What talk_local_start opened for the voice, given back when the talk
 * does not start after all: the WAV's samples, or the board's input. */
static void source_close(void)
{
    if (g.pcm) {
        free(g.pcm);
        g.pcm = NULL;
    } else {
        hal_audio_in_close();
    }
}

int talk_local_start(int ch, const char *owner, char *why, size_t cap)
{
    reap();
    why[0] = 0;
    if (g.wav[0]) {
        if (wav_load(why, cap) < 0) return TALK_EINVAL;
        g.in_rate = g.rate;
    } else {
        g.in_rate = hal_audio_in_open(16000) == 0 ? 16000 : hal_audio_in_open(8000) == 0 ? 8000 : 0;
        if (!g.in_rate) {
            snprintf(why, cap, "the recorder's audio input would not start");
            return TALK_EINVAL;
        }
    }
    talk_sess_t *s = NULL;
    int rc = talk_open(ch, owner, &s, why, cap);
    if (rc != TALK_OK) {
        source_close();
        return rc;
    }
    pthread_mutex_lock(&g.lock);
    g.s = s;
    g.ch = ch;
    g.level = 0;
    g.error[0] = 0;
    memset(&g.last, 0, sizeof g.last);
    g.stop = 0;
    g.running = 1;
    pthread_mutex_unlock(&g.lock);
    if (pthread_create(&g.th, NULL, reader, NULL) != 0) {
        pthread_mutex_lock(&g.lock);
        talk_close(s);
        g.s = NULL;
        g.ch = -1;
        g.running = 0;
        pthread_mutex_unlock(&g.lock);
        source_close();
        snprintf(why, cap, "cannot start a thread");
        return TALK_EINVAL;
    }
    g.th_up = 1;
    vg_log("talk: %s talks from the recorder's %s to CAM%d", owner, g.wav[0] ? "WAV" : "audio input", ch + 1);
    return TALK_OK;
}

void talk_local_stop(void) { reap(); }

void talk_local_state(talk_local_t *out)
{
    memset(out, 0, sizeof *out);
    pthread_mutex_lock(&g.lock);
    out->ch = g.running ? g.ch : -1;
    if (g.running && g.s) talk_status(g.s, &out->st);
    else out->st = g.last;
    out->level = g.level;
    snprintf(out->error, sizeof out->error, "%s", g.error);
    pthread_mutex_unlock(&g.lock);
}

void talk_local_shutdown(void) { reap(); }
