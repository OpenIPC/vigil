/* SPDX-License-Identifier: GPL-3.0-or-later */
/* analog.c — the analog inputs' coax commands and picture, one worker
 * (analog.h). */
#define _POSIX_C_SOURCE 200809L
#include "analog.h"

#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "log.h"
#include "vg_thread.h"

#define CHANNELS 64
#define SIG_TRIES   5               /* a kind the chip's write failed for: tried again that often */
#define SIG_RETRY_S 2               /* ... this many seconds apart */

/* A coax command: a key press, each one sent. */
typedef struct {
    int      ch, in, cmd;
    unsigned seq;                   /* the analog_last_t.seq it was given */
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
    /* The picture and the coax protocol are state, not commands: what the
     * chip should have, and what it has not been given yet. A boot with
     * 16 inputs asks for 16 x 8 of them at once, which no queue of
     * commands held; the worker gives these first, before the next
     * command, so a command goes in the protocol last asked for. */
    int             pic[ANALOG_INPUTS][HAL_PICS];
    unsigned        pic_dirty[ANALOG_INPUTS];       /* bit `which` */
    char            proto[ANALOG_INPUTS][8];
    unsigned        proto_dirty;                    /* bit `in` */
    int             sig[ANALOG_INPUTS];             /* HAL_SIG_* */
    unsigned        sig_dirty;                      /* bit `in` */
    unsigned        sig_retry;                      /* bit `in`: its chip write failed, tried again */
    int             sig_tries[ANALOG_INPUTS];
} A = { .lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER, .idle = PTHREAD_COND_INITIALIZER };

static const char *const k_cmd[HAL_COAX_CMDS] = {
    "stop", "menu", "menu_close", "up", "down", "left", "right", "enter", "zoom_tele", "zoom_wide",
    "focus_near", "focus_far", "iris_open", "iris_close", "preset1", "preset2", "preset3",
};
static const char *const k_pic[HAL_PICS] = { "brightness", "contrast", "saturation", "hue", "sharpness",
                                             "u_gain", "v_gain" };
static const char *const k_proto[] = { "auto", "pelco", "acp16", "acp8", "tvi", "cvi" };
static const char *const k_sig[HAL_SIGS] = { "auto", "cvbs", "ahd", "tvi", "cvi" };

const char *analog_signal_name(int sig) { return sig >= 0 && sig < HAL_SIGS ? k_sig[sig] : "?"; }

int analog_signal_by_name(const char *name)
{
    for (int i = 0; name && i < HAL_SIGS; ++i)
        if (!strcmp(name, k_sig[i])) return i;
    return -1;
}

void analog_format_label(const char *format, char *out, size_t cap)
{
    static const char *const kinds[] = { "AHD", "TVI", "CVI", "CVBS" };
    if (!cap) return;
    out[0] = 0;
    if (!format || !format[0]) return;
    const char *p = format, *kind = NULL;
    size_t n = strcspn(p, " ");
    for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; ++i)
        if (n == strlen(kinds[i]) && !strncmp(p, kinds[i], n)) kind = kinds[i];
    if (!kind) {
        snprintf(out, cap, "%s", format);
        return;
    }
    p += n;
    while (*p == ' ') ++p;
    if (!strncmp(p, "PAL ", 4)) p += 4;
    else if (!strncmp(p, "NTSC ", 5)) p += 5;
    /* The class: the size without its rate ("1080P25": "1080P", "5M12.5":
     * "5M", then "5MP" as the Mode says it); a size with no digits first
     * ("D1") as it is. */
    char cls[12];
    size_t k = 0;
    if (isdigit((unsigned char)*p)) {
        while (isdigit((unsigned char)*p) && k + 1 < sizeof cls) cls[k++] = *p++;
        while (*p && *p != ' ' && !isdigit((unsigned char)*p) && k + 1 < sizeof cls) cls[k++] = *p++;
        if (k && cls[k - 1] == 'M' && k + 1 < sizeof cls) cls[k++] = 'P';
    } else {
        while (*p && *p != ' ' && k + 1 < sizeof cls) cls[k++] = *p++;
    }
    cls[k] = 0;
    if (k) snprintf(out, cap, "%s (%s)", cls, kind);
    else snprintf(out, cap, "%s", kind);
}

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

/* Under A.lock: `it` at the queue's end. */
static int push(const item_t *it)
{
    if (!A.running) return ANALOG_EOFF;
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
    pthread_mutex_lock(&A.lock);
    item_t it = { .ch = ch, .in = in, .cmd = cmd, .seq = A.seq + 1 };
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
    pthread_mutex_lock(&A.lock);
    int rc = A.running ? ANALOG_OK : ANALOG_EOFF;
    if (rc == ANALOG_OK) {
        snprintf(A.proto[in], sizeof A.proto[in], "%s", proto);
        A.proto_dirty |= 1u << in;
        pthread_cond_signal(&A.cond);
    }
    pthread_mutex_unlock(&A.lock);
    return rc;
}

unsigned analog_signal_caps(int in)
{
    return A.running && A.ops.sig_caps && in >= 0 && in < ANALOG_INPUTS ? A.ops.sig_caps(in) : 0;
}

int analog_signal_now(int in)
{
    return A.running && A.ops.sig_now && in >= 0 && in < ANALOG_INPUTS ? A.ops.sig_now(in) : HAL_SIG_AUTO;
}

int analog_signal_set(int in, int sig)
{
    if (in < 0 || in >= ANALOG_INPUTS || sig < 0 || sig >= HAL_SIGS) return ANALOG_EINVAL;
    pthread_mutex_lock(&A.lock);
    int rc = A.running ? ANALOG_OK : ANALOG_EOFF;
    if (rc == ANALOG_OK) {
        A.sig[in] = sig;
        A.sig_dirty |= 1u << in;
        A.sig_retry &= ~(1u << in);
        A.sig_tries[in] = 0;
        pthread_cond_signal(&A.cond);
    }
    pthread_mutex_unlock(&A.lock);
    return rc;
}

int analog_pic_set(int in, int which, int value)
{
    if (in < 0 || in >= ANALOG_INPUTS || which < 0 || which >= HAL_PICS || value < 0 || value > 100)
        return ANALOG_EINVAL;
    pthread_mutex_lock(&A.lock);
    int rc = A.running ? ANALOG_OK : ANALOG_EOFF;
    if (rc == ANALOG_OK) {
        A.pic[in][which] = value;
        A.pic_dirty[in] |= 1u << which;
        pthread_cond_signal(&A.cond);
    }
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
    int rc = A.ops.send ? A.ops.send(it->in, it->cmd) : -1;
    char proto[8] = "";
    if (A.ops.protocol) A.ops.protocol(it->in, NULL, proto, sizeof proto);
    pthread_mutex_lock(&A.lock);
    analog_last_t *l = &A.last[it->ch];
    /* Not overtaken by a newer one already: the same command pressed
     * twice is two, and the first's end is not the second's. */
    if (l->seq == it->seq) {
        l->state = rc == 0 ? ANALOG_LAST_SENT : rc == -1 ? ANALOG_LAST_REFUSED : ANALOG_LAST_FAILED;
        l->when_ms = now_ms();
        snprintf(l->protocol, sizeof l->protocol, "%s", proto);
    }
    pthread_mutex_unlock(&A.lock);
    if (rc) vg_log("analog: input %d: coax %s %s", it->in + 1, analog_cmd_name(it->cmd), rc == -1 ? "refused" : "failed");
}

static int any_state(void)
{
    if (A.proto_dirty || A.sig_dirty) return 1;
    for (int in = 0; in < ANALOG_INPUTS; ++in)
        if (A.pic_dirty[in]) return 1;
    return 0;
}

/* Under A.lock, which it lets go of while the chip is written: one
 * protocol or picture value not given yet. 0 when there was none. */
static int run_state(void)
{
    /* The kind first: its set-up rewrites the picture and the protocol. */
    for (int in = 0; in < ANALOG_INPUTS; ++in) {
        if (A.sig_dirty & (1u << in)) {
            int sig = A.sig[in];
            A.sig_dirty &= ~(1u << in);
            pthread_mutex_unlock(&A.lock);
            int rc = A.ops.sig_set ? A.ops.sig_set(in, sig) : -1;
            pthread_mutex_lock(&A.lock);
            /* The chip's write failed (I2C): tried again a few times, a
             * while apart, unless another kind was asked meanwhile. */
            if (rc == -2 && A.sig[in] == sig && !(A.sig_dirty & (1u << in)) && ++A.sig_tries[in] <= SIG_TRIES) {
                A.sig_retry |= 1u << in;
                vg_log("analog: input %d: signal %s not set (the chip's write failed), tried again", in + 1,
                       analog_signal_name(sig));
            } else {
                if (rc < 0) vg_log("analog: input %d: signal %s refused", in + 1, analog_signal_name(sig));
                A.sig_tries[in] = 0;
            }
            return 1;
        }
    }
    for (int in = 0; in < ANALOG_INPUTS; ++in) {
        if (A.proto_dirty & (1u << in)) {
            char p[8];
            snprintf(p, sizeof p, "%s", A.proto[in]);
            A.proto_dirty &= ~(1u << in);
            pthread_mutex_unlock(&A.lock);
            if (!A.ops.protocol || A.ops.protocol(in, p, NULL, 0) < 0)
                vg_log("analog: input %d: coax protocol %s refused", in + 1, p);
            pthread_mutex_lock(&A.lock);
            return 1;
        }
    }
    for (int in = 0; in < ANALOG_INPUTS; ++in) {
        for (int w = 0; w < HAL_PICS; ++w) {
            if (!(A.pic_dirty[in] & (1u << w))) continue;
            int v = A.pic[in][w];
            A.pic_dirty[in] &= ~(1u << w);
            pthread_mutex_unlock(&A.lock);
            if (A.ops.pic_set && A.ops.pic_set(in, w, v) < 0)
                vg_log("analog: input %d: %s %d refused", in + 1, analog_pic_name(w), v);
            pthread_mutex_lock(&A.lock);
            return 1;
        }
    }
    return 0;
}

static void *worker(void *arg)
{
    vg_thread_name("analog");
    (void)arg;
    pthread_mutex_lock(&A.lock);
    for (;;) {
        while (!A.stop && !A.n && !any_state()) {
            A.busy = 0;
            pthread_cond_broadcast(&A.idle);
            if (!A.sig_retry) {
                pthread_cond_wait(&A.cond, &A.lock);
                continue;
            }
            struct timespec dl;
            clock_gettime(CLOCK_REALTIME, &dl);
            dl.tv_sec += SIG_RETRY_S;
            if (pthread_cond_timedwait(&A.cond, &A.lock, &dl) == ETIMEDOUT) {
                A.sig_dirty |= A.sig_retry;
                A.sig_retry = 0;
            }
        }
        if (A.stop) break;
        A.busy = 1;
        if (run_state()) continue;
        item_t it = A.q[A.head];
        A.head = (A.head + 1) % ANALOG_QUEUE;
        --A.n;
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
    memset(A.pic_dirty, 0, sizeof A.pic_dirty);
    A.proto_dirty = A.sig_dirty = A.sig_retry = 0;
    memset(A.sig_tries, 0, sizeof A.sig_tries);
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
    while (A.running && (A.n || A.busy || any_state()) && rc == 0) rc = pthread_cond_timedwait(&A.idle, &A.lock, &dl);
    int left = A.n || A.busy || any_state();
    pthread_mutex_unlock(&A.lock);
    return left ? -1 : 0;
}
