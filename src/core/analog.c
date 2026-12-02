/* SPDX-License-Identifier: GPL-3.0-or-later */
/* analog.c — the analog inputs' coax commands and picture, one worker
 * (analog.h). */
#define _POSIX_C_SOURCE 200809L
#include "analog.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "log.h"

#define CHANNELS 64

enum { Q_COAX, Q_PROTO, Q_PIC };
typedef struct {
    int  kind, ch, in, arg, value;
    char proto[8];
} item_t;

static struct {
    pthread_mutex_t lock;
    pthread_cond_t  cond, idle;
    pthread_t       thr;
    int             running, stop, busy;
    analog_ops_t    ops;
    item_t          q[ANALOG_QUEUE];
    int             head, n;
    analog_last_t   last[CHANNELS];
    unsigned        seq;
} A = { .lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER, .idle = PTHREAD_COND_INITIALIZER };

static const char *const k_cmd[HAL_COAX_CMDS] = {
    "stop", "menu", "menu_close", "up", "down", "left", "right", "enter", "zoom_tele", "zoom_wide",
    "focus_near", "focus_far", "iris_open", "iris_close", "preset1", "preset2", "preset3",
};
static const char *const k_pic[HAL_PICS] = { "brightness", "contrast", "saturation", "hue", "sharpness",
                                             "u_gain", "v_gain" };
static const char *const k_proto[] = { "auto", "pelco", "acp16", "acp8", "tvi", "cvi" };

const char *analog_cmd_name(int c) { return c >= 0 && c < HAL_COAX_CMDS ? k_cmd[c] : "?"; }
const char *analog_pic_name(int w) { return w >= 0 && w < HAL_PICS ? k_pic[w] : "?"; }

int analog_cmd_by_name(const char *name)
{
    for (int i = 0; name && i < HAL_COAX_CMDS; ++i)
        if (!strcmp(name, k_cmd[i])) return i;
    return -1;
}

int analog_pic_by_name(const char *name)
{
    for (int i = 0; name && i < HAL_PICS; ++i)
        if (!strcmp(name, k_pic[i])) return i;
    return -1;
}

int analog_proto_known(const char *name)
{
    for (unsigned i = 0; name && i < sizeof k_proto / sizeof k_proto[0]; ++i)
        if (!strcmp(name, k_proto[i])) return 1;
    return 0;
}

const char *analog_rc_text(int rc)
{
    switch (rc) {
    case ANALOG_OK: return "ok";
    case ANALOG_EUNSUP: return "the camera's input does not take that now";
    case ANALOG_EOFF: return "no analog inputs here";
    case ANALOG_EBUSY: return "busy, try again";
    default: return "bad value";
    }
}

const char *analog_last_state(int s)
{
    static const char *const k[] = { "none", "queued", "sent", "refused", "failed" };
    return s >= 0 && s <= ANALOG_LAST_FAILED ? k[s] : "?";
}

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

unsigned analog_caps(int in)
{
    return A.running && A.ops.caps && in >= 0 && in < ANALOG_INPUTS ? A.ops.caps(in) : 0;
}

unsigned analog_cmds(int in)
{
    return A.running && A.ops.cmds && in >= 0 && in < ANALOG_INPUTS ? A.ops.cmds(in) : 0;
}

/* Under A.lock: `it` at the queue's end; a picture change replaces one
 * still queued for the same adjustment. */
static int push(const item_t *it)
{
    if (!A.running) return ANALOG_EOFF;
    if (it->kind == Q_PIC)
        for (int k = 0; k < A.n; ++k) {
            item_t *o = &A.q[(A.head + k) % ANALOG_QUEUE];
            if (o->kind == Q_PIC && o->in == it->in && o->arg == it->arg) {
                o->value = it->value;
                return ANALOG_OK;
            }
        }
    if (A.n == ANALOG_QUEUE) return ANALOG_EBUSY;
    A.q[(A.head + A.n++) % ANALOG_QUEUE] = *it;
    pthread_cond_signal(&A.cond);
    return ANALOG_OK;
}

int analog_coax_send(int ch, int in, int cmd)
{
    if (ch < 0 || ch >= CHANNELS || in < 0 || in >= ANALOG_INPUTS || cmd < 0 || cmd >= HAL_COAX_CMDS)
        return ANALOG_EINVAL;
    if (!A.running) return ANALOG_EOFF;
    if (!(analog_cmds(in) & (1u << cmd))) return ANALOG_EUNSUP;
    item_t it = { .kind = Q_COAX, .ch = ch, .in = in, .arg = cmd };
    pthread_mutex_lock(&A.lock);
    int rc = push(&it);
    if (rc == ANALOG_OK) {
        analog_last_t *l = &A.last[ch];
        l->seq = ++A.seq;
        l->cmd = cmd;
        l->state = ANALOG_LAST_QUEUED;
    }
    pthread_mutex_unlock(&A.lock);
    return rc;
}

int analog_coax_protocol(int in, const char *proto)
{
    if (in < 0 || in >= ANALOG_INPUTS || !analog_proto_known(proto)) return ANALOG_EINVAL;
    item_t it = { .kind = Q_PROTO, .in = in };
    snprintf(it.proto, sizeof it.proto, "%s", proto);
    pthread_mutex_lock(&A.lock);
    int rc = push(&it);
    pthread_mutex_unlock(&A.lock);
    return rc;
}

int analog_pic_set(int in, int which, int value)
{
    if (in < 0 || in >= ANALOG_INPUTS || which < 0 || which >= HAL_PICS || value < 0 || value > 100)
        return ANALOG_EINVAL;
    item_t it = { .kind = Q_PIC, .in = in, .arg = which, .value = value };
    pthread_mutex_lock(&A.lock);
    int rc = push(&it);
    pthread_mutex_unlock(&A.lock);
    return rc;
}

void analog_last(int ch, analog_last_t *out)
{
    memset(out, 0, sizeof *out);
    out->cmd = -1;
    if (ch < 0 || ch >= CHANNELS) return;
    pthread_mutex_lock(&A.lock);
    if (A.last[ch].seq) *out = A.last[ch];
    pthread_mutex_unlock(&A.lock);
}

static void run(const item_t *it)
{
    if (it->kind == Q_PIC) {
        if (A.ops.pic_set && A.ops.pic_set(it->in, it->arg, it->value) < 0)
            vg_log("analog: input %d: %s %d refused", it->in + 1, analog_pic_name(it->arg), it->value);
        return;
    }
    if (it->kind == Q_PROTO) {
        if (!A.ops.protocol || A.ops.protocol(it->in, it->proto, NULL, 0) < 0)
            vg_log("analog: input %d: coax protocol %s refused", it->in + 1, it->proto);
        return;
    }
    int rc = A.ops.send ? A.ops.send(it->in, it->arg) : -1;
    char proto[8] = "";
    if (A.ops.protocol) A.ops.protocol(it->in, NULL, proto, sizeof proto);
    pthread_mutex_lock(&A.lock);
    analog_last_t *l = &A.last[it->ch];
    if (l->cmd == it->arg) {            /* not overtaken by a newer one already */
        l->state = rc == 0 ? ANALOG_LAST_SENT : rc == -1 ? ANALOG_LAST_REFUSED : ANALOG_LAST_FAILED;
        l->when_ms = now_ms();
        snprintf(l->protocol, sizeof l->protocol, "%s", proto);
    }
    pthread_mutex_unlock(&A.lock);
    if (rc) vg_log("analog: input %d: coax %s %s", it->in + 1, analog_cmd_name(it->arg), rc == -1 ? "refused" : "failed");
}

static void *worker(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&A.lock);
    for (;;) {
        while (!A.stop && !A.n) {
            A.busy = 0;
            pthread_cond_broadcast(&A.idle);
            pthread_cond_wait(&A.cond, &A.lock);
        }
        if (A.stop) break;
        item_t it = A.q[A.head];
        A.head = (A.head + 1) % ANALOG_QUEUE;
        --A.n;
        A.busy = 1;
        pthread_mutex_unlock(&A.lock);
        run(&it);
        pthread_mutex_lock(&A.lock);
    }
    A.busy = 0;
    pthread_cond_broadcast(&A.idle);
    pthread_mutex_unlock(&A.lock);
    return NULL;
}

int analog_start(const analog_ops_t *ops)
{
    if (A.running || !ops) return -1;
    pthread_mutex_lock(&A.lock);
    A.ops = *ops;
    A.stop = A.n = A.head = A.busy = 0;
    memset(A.last, 0, sizeof A.last);
    pthread_mutex_unlock(&A.lock);
    if (pthread_create(&A.thr, NULL, worker, NULL)) return -1;
    A.running = 1;
    return 0;
}

void analog_stop(void)
{
    if (!A.running) return;
    pthread_mutex_lock(&A.lock);
    A.stop = 1;
    pthread_cond_signal(&A.cond);
    pthread_mutex_unlock(&A.lock);
    pthread_join(A.thr, NULL);
    A.running = 0;
}

int analog_wait_idle(int timeout_ms)
{
    struct timespec dl;
    clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_sec += timeout_ms / 1000;
    dl.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (dl.tv_nsec >= 1000000000L) {
        ++dl.tv_sec;
        dl.tv_nsec -= 1000000000L;
    }
    int rc = 0;
    pthread_mutex_lock(&A.lock);
    while (A.running && (A.n || A.busy) && rc == 0) rc = pthread_cond_timedwait(&A.idle, &A.lock, &dl);
    int left = A.n || A.busy;
    pthread_mutex_unlock(&A.lock);
    return left ? -1 : 0;
}
