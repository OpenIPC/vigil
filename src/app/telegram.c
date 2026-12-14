/* SPDX-License-Identifier: GPL-3.0-or-later */
/* telegram.c — the alarms' Telegram messages (telegram.h). */
#include "telegram.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "bak_jobs.h"
#include "bak_rec.h"
#include "config.h"
#include "secret.h"
#include "log.h"
#include "mgmt.h"
#include "snapshot.h"
#include "sys.h"
#include "sys_curl.h"
#include "vg_thread.h"

#define QUEUE       16
#define PHOTO_WAIT  10              /* s a picture is waited for */
#define CLIP_SLACK  8               /* s after a clip's end before it is cut: the writer's flush */
#define CLIP_MAX    (16u << 20)     /* cut into /tmp, which is RAM: well under the 50 MB Telegram takes from a bot */

typedef struct {
    int    used;
    int    ch;
    time_t t;                       /* the alarm's start */
    char   text[200];
    int    snap;                    /* the picture's request, 0 none */
    time_t snap_until;              /* waited for until */
    int    sent;                    /* the message went (or was given up) */
    time_t clip_at;                 /* 0: no clip; else when to cut it */
    int    clip_s, pre_s;
} item_t;

static pthread_mutex_t L = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_wake = PTHREAD_COND_INITIALIZER;
static pthread_t       g_thr;
static int             g_up, g_stop;
/* Its own directory (0700) for the clip it cuts: no other user's file is
 * opened in its place. "" when none could be made: no clip. */
static char            g_dir[40];
static item_t          g_q[QUEUE];

void telegram_alarm(int ch, time_t t, const char *text)
{
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return;
    config_get(c);
    const config_telegram_t *tg = &c->telegram;
    int on = tg->enabled && tg->token[0] && tg->chats[0], photo = tg->photo && ch >= 0;
    int clip = ch >= 0 ? tg->clip : 0, pre = c->record.pre_s;
    secret_wipe(c, sizeof *c);                  /* it held the token */
    free(c);
    if (!on) {
        vg_log("telegram: %s: not sent (Telegram is off, or has no bot token or chat)", text);
        return;
    }
    /* Asked for now, not when the worker gets to it: the picture of the
     * moment the alarm started. */
    int snap = photo ? snapshot_request_as(ch, "telegram") : 0;
    pthread_mutex_lock(&L);
    item_t *it = NULL;
    for (int i = 0; i < QUEUE && !it; ++i)
        if (!g_q[i].used) it = &g_q[i];
    if (it) {
        memset(it, 0, sizeof *it);
        it->used = 1;
        it->ch = ch;
        it->t = t;
        snprintf(it->text, sizeof it->text, "%s", text);
        it->snap = snap > 0 ? snap : 0;
        it->snap_until = time(NULL) + PHOTO_WAIT;
        if (clip > 0) {
            it->clip_s = clip;
            it->pre_s = pre;
            it->clip_at = t + clip + CLIP_SLACK;
        }
        pthread_cond_broadcast(&g_wake);
    }
    pthread_mutex_unlock(&L);
    if (!it) vg_log("telegram: %s: not sent, the queue is full", text);
}

/* ---- the clip ------------------------------------------------------------------------------- */

typedef struct {
    int    fd;
    size_t len;
} file_sink_t;

static int to_file(void *user, const void *data, size_t len)
{
    file_sink_t *f = user;
    if (f->len + len > CLIP_MAX) return -1;
    const char *p = data;
    for (size_t off = 0; off < len;) {
        ssize_t w = write(f->fd, p + off, len - off);
        if (w <= 0) return -1;
        off += (size_t)w;
    }
    f->len += len;
    return 0;
}

/* [t - pre, t + clip) of the camera into `path`: its sub-stream when that
 * is recorded (small, fine on a phone), else the main stream. 0 with
 * the file; -1 with `why`. */
static int cut(const item_t *it, const char *path, char *why, size_t cap)
{
    const bak_src_t *src = bak_rec_source();
    /* Each stream from the fragment holding the clip's start, else (the
     * recording began after it: an alarm that started it) from the first
     * one after. */
    for (int k = 0; k < 4; ++k) {
        int stream = k < 2 ? 1 : 0, cont = k & 1;
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0) {
            snprintf(why, cap, "cannot write %s", path);
            unlink(path);
            return -1;
        }
        file_sink_t f = { fd, 0 };
        /* The store's cameras are 1-based (rec_ids_store1). */
        bak_export_t x = { .cam = it->ch + 1, .stream = stream,
                           .from_us = (uint64_t)(it->t - it->pre_s) * 1000000ull,
                           .to_us = (uint64_t)(it->t + it->clip_s) * 1000000ull,
                           .layout = BAK_LAYOUT_FRAG, .gaps = BAK_GAPS_REMOVE, .cont = cont };
        uint64_t end = 0;
        char err[160] = "";
        int rc = src->export_mp4(src->user, &x, to_file, &f, &end, err, sizeof err);
        close(fd);
        if (rc == 0 && f.len) return 0;
        if (rc == BAK_ESTOP) {
            snprintf(why, cap, "the clip is over 16 MB: a shorter telegram.clip, or record the sub-stream");
            unlink(path);
            return -1;
        }
        if (err[0] || !why[0]) snprintf(why, cap, "%s", err[0] ? err : "nothing recorded then");
    }
    unlink(path);
    return -1;
}

/* ---- the worker ------------------------------------------------------------------------------ */

static void outcome(const char *what, int rc, const char *msg)
{
    mgmt_telegram_result(rc == 0, msg);
    if (rc < 0) vg_log("telegram: %s: %s", what, msg);
}

static void step(item_t *it, const config_telegram_t *tg, time_t now)
{
    char msg[256];
    if (!it->sent) {
        char path[320] = "";
        int got = it->snap ? snapshot_result_path(it->snap, path, sizeof path) : -1;
        if (got == 0 && now < it->snap_until) return;   /* the picture is still being taken */
        int rc = tg_send(tg, it->text, got == 1 && path[0] ? path : NULL, NULL, NULL, msg, sizeof msg);
        outcome(it->text, rc, msg);
        it->sent = 1;
    }
    if (it->clip_at && now >= it->clip_at) {
        char path[96], why[160] = "", caption[220];
        snprintf(path, sizeof path, "%s/clip.mp4", g_dir);
        if (!g_dir[0]) {
            vg_log("telegram: %s: no clip: no directory of its own for it", it->text);
        } else if (cut(it, path, why, sizeof why) == 0) {
            snprintf(caption, sizeof caption, "%s (%d s clip)", it->text, it->clip_s + it->pre_s);
            int rc = tg_send(tg, caption, NULL, path, NULL, msg, sizeof msg);
            outcome(caption, rc, msg);
            unlink(path);
        } else {
            vg_log("telegram: %s: no clip: %s", it->text, why);
        }
        it->clip_at = 0;
    }
    if (it->sent && !it->clip_at) it->used = 0;
}

/* `arg`: its copy of the configuration, allocated before it starts. */
static void *worker(void *arg)
{
    vg_thread_name("telegram");
    vigil_config_t *c = arg;
    /* A stop kills a send under way (a peer that never answers), and
     * none starts after it: the stop does not wait out curl's limits. */
    sys_run_cancel_on(&g_stop);
    pthread_mutex_lock(&L);
    while (!g_stop) {
        unsigned char passed[QUEUE] = { 0 };
        for (int i = 0; i < QUEUE && !g_stop; ++i) {
            if (!g_q[i].used) continue;
            passed[i] = 1;
            item_t it = g_q[i];
            pthread_mutex_unlock(&L);
            config_get(c);
            /* Turned off meanwhile: what is queued is dropped. */
            if (!c->telegram.enabled) it.used = 0;
            else step(&it, &c->telegram, time(NULL));
            memset(&c->telegram, 0, sizeof c->telegram);
            pthread_mutex_lock(&L);
            g_q[i] = it;
        }
        if (g_stop) break;
        /* An alarm queued into a slot passed while the lock was let go
         * (its wake-up came before this wait): taken at once. One this
         * pass looked at and kept (its picture or its clip not ready)
         * waits the second below, which is its next look. */
        int fresh = 0;
        for (int i = 0; i < QUEUE && !fresh; ++i) fresh = g_q[i].used && !passed[i];
        if (fresh) continue;
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        /* At most a second: the stop flag looked at as often, whatever
         * was missed. */
        ts.tv_sec += 1;
        pthread_cond_timedwait(&g_wake, &L, &ts);
    }
    pthread_mutex_unlock(&L);
    secret_wipe(c, sizeof *c);           /* its copy held every password and token */
    free(c);
    return NULL;
}

int telegram_start(void)
{
    pthread_mutex_lock(&L);
    if (g_up) {
        pthread_mutex_unlock(&L);
        return 0;
    }
    g_stop = 0;
    memset(g_q, 0, sizeof g_q);
    pthread_mutex_unlock(&L);
    /* What it needs before it runs: a failure is said here, not lost in it. */
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return -1;
    snprintf(g_dir, sizeof g_dir, "/tmp/vigil-telegram-XXXXXX");
    if (!mkdtemp(g_dir)) {
        vg_log("telegram: no directory for clips: %s", strerror(errno));
        g_dir[0] = 0;
    }
    if (pthread_create(&g_thr, NULL, worker, c) != 0) {
        free(c);
        if (g_dir[0]) rmdir(g_dir);
        g_dir[0] = 0;
        return -1;
    }
    pthread_mutex_lock(&L);
    g_up = 1;
    pthread_mutex_unlock(&L);
    return 0;
}

void telegram_stop(void)
{
    pthread_mutex_lock(&L);
    if (!g_up) {
        pthread_mutex_unlock(&L);
        return;
    }
    __atomic_store_n(&g_stop, 1, __ATOMIC_RELAXED);
    pthread_cond_broadcast(&g_wake);
    pthread_mutex_unlock(&L);
    pthread_join(g_thr, NULL);
    pthread_mutex_lock(&L);
    g_up = 0;
    memset(g_q, 0, sizeof g_q);
    pthread_mutex_unlock(&L);
    if (g_dir[0]) {
        char path[96];
        snprintf(path, sizeof path, "%s/clip.mp4", g_dir);
        unlink(path);
        rmdir(g_dir);
        g_dir[0] = 0;
    }
}
