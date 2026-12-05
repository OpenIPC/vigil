/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi_afe.c — the board's analog decoder chips for a HiSilicon capture
 * pipeline (hi_afe.h). */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "afe_plan.h"
#include "hi_afe.h"

static struct {
    pthread_mutex_t lock;           /* the bus and everything below */
    const char     *soc;
    int             probed;
    afe_bus_t       bus;
    afe_dev_t       devs[AFE_MAX_CHIPS];
    int             n;
    /* Per input, kept by the signal thread (hi_afe_status). */
    hal_cap_status_t st[HI_AFE_IN_MAX];
    int             used;           /* inputs the plan set up */
    /* Per input: the coax protocol asked for (AFE_COAX_*), and the
     * commands it has at the format set up, kept for hal_coax_cmds, which
     * must not wait for the lock (a command holds it a quarter second). */
    uint8_t         coax_want[HI_AFE_IN_MAX];
    volatile unsigned coax_cmds[HI_AFE_IN_MAX];
} g_afe = { .lock = PTHREAD_MUTEX_INITIALIZER, .soc = "hisilicon" };

/* hal_analog.h's numbers are afe.h's. */
_Static_assert((int)HAL_COAX_CMDS == (int)AFE_COAX_CMDS && (int)HAL_COAX_MENU_CLOSE == (int)AFE_COAX_MENU_CLOSE &&
               (int)HAL_COAX_PRESET3 == (int)AFE_COAX_PRESET3 && (int)HAL_PICS == (int)AFE_PICS &&
               (int)HAL_PIC_V_GAIN == (int)AFE_PIC_V_GAIN &&
               (int)HAL_PIC_DEFAULT == (int)AFE_PIC_DEFAULT, "hal_analog.h and afe.h number alike");

/* Input `in` (counted over the chips in address order) as a chip and its
 * own input; NULL when there is none. Under the lock, or after the probe
 * (the chips never change). */
static afe_dev_t *afe_input(int in, int *local)
{
    for (int c = 0, base = 0; c < g_afe.n && in >= 0; base += g_afe.devs[c].caps->inputs, ++c)
        if (in < base + g_afe.devs[c].caps->inputs) {
            *local = in - base;
            return &g_afe.devs[c];
        }
    return NULL;
}

/* Under the lock: every input's coax commands as set up now. */
static void coax_cache(void)
{
    for (int in = 0; in < HI_AFE_IN_MAX; ++in) {
        int i;
        afe_dev_t *d = afe_input(in, &i);
        g_afe.coax_cmds[in] = d ? afe_coax_cmds(d, i, g_afe.coax_want[in]) : 0;
    }
}

int hi_afe_probe(const char *soc, const char *bus, const char *fallback, int hisi,
                 void (*wire)(afe_dev_t *devs, int n))
{
    pthread_mutex_lock(&g_afe.lock);
    if (!g_afe.probed) {
        g_afe.probed = 1;
        if (soc) g_afe.soc = soc;
        int rc = !bus ? afe_i2c_open_gpioi2c(&g_afe.bus, NULL)
                 : hisi ? afe_i2c_open_hisi(&g_afe.bus, bus) : afe_i2c_open_dev(&g_afe.bus, bus);
        if (rc) fprintf(stderr, "%s: %s: cannot open the decoders' bus\n", g_afe.soc, bus ? bus : "/dev/gpioi2c");
        if (rc == 0) g_afe.n = afe_probe(&g_afe.bus, g_afe.devs, AFE_MAX_CHIPS);
        if (!bus && fallback && !g_afe.n) {
            if (rc == 0) {
                fprintf(stderr, "%s: /dev/gpioi2c: no decoder answers there; trying %s\n", g_afe.soc, fallback);
                afe_i2c_close(&g_afe.bus);
            }
            rc = hisi ? afe_i2c_open_hisi(&g_afe.bus, fallback) : afe_i2c_open_dev(&g_afe.bus, fallback);
            if (rc) fprintf(stderr, "%s: %s: cannot open the decoders' bus\n", g_afe.soc, fallback);
            else g_afe.n = afe_probe(&g_afe.bus, g_afe.devs, AFE_MAX_CHIPS);
        }
        if (wire && g_afe.n) wire(g_afe.devs, g_afe.n);
        if (rc == 0) {
            afe_unknown_t u[AFE_MAX_CHIPS * 2];
            int nu = afe_probe_unknown(u, (int)(sizeof u / sizeof u[0]));
            for (int i = 0; i < nu; ++i)
                fprintf(stderr, "%s: analog decoder %s at 0x%02x: found, not driven by vigil\n", g_afe.soc,
                        u[i].name, u[i].addr << 1);
        }
        for (int c = 0; c < g_afe.n; ++c) {
            const afe_dev_t *d = &g_afe.devs[c];
            char w[24] = "";
            for (int k = 0, o = 0; k < d->nwired && o < (int)sizeof w - 4; ++k)
                o += snprintf(w + o, sizeof w - (size_t)o, "%s%d", k ? "," : ", to VI: ", d->wired[k] + 1);
            fprintf(stderr, "%s: analog decoder %s at 0x%02x (rev %u): %d inputs, %d ports%s\n", g_afe.soc,
                    afe_name(d), d->addr << 1, d->rev_id, d->caps->inputs, d->caps->ports, w);
        }
    }
    int n = g_afe.n;
    pthread_mutex_unlock(&g_afe.lock);
    return n;
}

const afe_dev_t *hi_afe_chips(int *n)
{
    pthread_mutex_lock(&g_afe.lock);
    *n = g_afe.n;
    pthread_mutex_unlock(&g_afe.lock);
    return g_afe.devs;
}

int hi_afe_plan(const char *cls, int inputs, unsigned max_khz, unsigned max_khz_dual, int max_ports, afe_plan_t *p)
{
    int n;
    const afe_dev_t *devs = hi_afe_chips(&n);
    if (!n || !cls || inputs < 1) return -1;
    return afe_plan_ex(devs, n, cls, inputs, 0, AFE_SIG_NONE, max_khz, max_khz_dual, max_ports, p) ? -1 : 0;
}

int hi_afe_bringup(const char *cls, int inputs, unsigned max_khz, unsigned max_khz_dual, int max_ports,
                   afe_plan_t *p)
{
    afe_fmt_t seen[AFE_MAX_CHIPS * AFE_MAX_INPUTS];
    pthread_mutex_lock(&g_afe.lock);
    int rc = -1;
    if (!g_afe.n) {
        fprintf(stderr, "%s: no analog decoder chip answers\n", g_afe.soc);
        goto out;
    }
    for (int c = 0; c < g_afe.n; ++c) {
        int e = afe_init(&g_afe.devs[c]);
        if (e) {
            fprintf(stderr, "%s: %s init: %s\n", g_afe.soc, afe_name(&g_afe.devs[c]), afe_strerror(e));
            goto out;
        }
    }
    int ns = afe_plan_seen(g_afe.devs, g_afe.n, inputs, seen);
    int rate30 = 0, signal = AFE_SIG_NONE;
    int votes = afe_plan_vote(seen, ns, cls, &rate30, &signal);
    if (afe_plan_ex(g_afe.devs, g_afe.n, cls, inputs, rate30, signal, max_khz, max_khz_dual, max_ports, p)) {
        fprintf(stderr, "%s: %d inputs at %s: no plan the chips and VI take\n", g_afe.soc, inputs, cls);
        goto out;
    }
    int failed = -1, e = afe_plan_apply(g_afe.devs, g_afe.n, p, &failed);
    if (e) {
        fprintf(stderr, "%s: %s set-up: %s\n", g_afe.soc, failed >= 0 ? afe_name(&g_afe.devs[failed]) : "chip",
                afe_strerror(e));
        goto out;
    }
    fprintf(stderr, "%s: inputs 1-%d %s (%d camera%s seen of it), %d-mux on %d port%s at %u kHz%s\n", g_afe.soc,
            p->inputs, afe_fmt_info(p->pic)->label, votes, votes == 1 ? "" : "s", p->mux, p->nport,
            p->nport == 1 ? "" : "s", p->rate_khz, p->dual_edge ? " on both clock edges" : "");
    g_afe.used = p->inputs;
    coax_cache();
    rc = 0;
out:
    pthread_mutex_unlock(&g_afe.lock);
    return rc;
}

/* ---- the cameras' controls and the picture (hal_analog.h) -------------------- */

unsigned hi_afe_analog_caps(int in)
{
    int i;
    afe_dev_t *d = afe_input(in, &i);
    if (!d) return 0;
    return (afe_coax_has(d) ? HAL_ANALOG_COAX : 0) | (afe_pic_caps(d) ? HAL_ANALOG_PICTURE : 0);
}

unsigned hi_afe_coax_cmds(int in) { return in >= 0 && in < HI_AFE_IN_MAX ? g_afe.coax_cmds[in] : 0; }

int hi_afe_coax_protocol(int in, const char *proto, char *now, unsigned cap)
{
    int i, rc = 0;
    pthread_mutex_lock(&g_afe.lock);
    afe_dev_t *d = afe_input(in, &i);
    if (!d || in >= HI_AFE_IN_MAX) rc = -1;
    else if (proto) {
        int p = afe_coax_proto_by_name(proto);
        /* A protocol the input's format has not (with a format set), or an
         * unknown name: refused. Before a format: kept for it. */
        if (p < 0 || (d->fmt[i] != AFE_FMT_NONE && !afe_coax_cmds(d, i, p))) rc = -1;
        else if (p != g_afe.coax_want[in]) {
            g_afe.coax_want[in] = (uint8_t)p;
            d->coax[i] = 0;                 /* set up again on the next command */
            coax_cache();
        }
    }
    if (now && cap) {
        int p = d ? afe_coax_proto(d, i) : 0;
        snprintf(now, cap, "%s", p ? afe_coax_proto_name(p) : "");
    }
    pthread_mutex_unlock(&g_afe.lock);
    return rc;
}

int hi_afe_coax_send(int in, int cmd)
{
    int i, rc;
    pthread_mutex_lock(&g_afe.lock);
    afe_dev_t *d = afe_input(in, &i);
    if (!d || in >= HI_AFE_IN_MAX || cmd < 0 || cmd >= AFE_COAX_CMDS ||
        !(afe_coax_cmds(d, i, g_afe.coax_want[in]) & (1u << cmd))) {
        pthread_mutex_unlock(&g_afe.lock);
        return -1;
    }
    rc = afe_coax_proto(d, i) ? 0 : afe_coax_init(d, i, g_afe.coax_want[in]);
    if (!rc) rc = afe_coax_send(d, i, cmd);
    coax_cache();
    pthread_mutex_unlock(&g_afe.lock);
    if (rc) fprintf(stderr, "%s: input %d: coax %s: %s\n", g_afe.soc, in + 1, afe_coax_cmd_name(cmd), afe_strerror(rc));
    return rc == AFE_EUNSUP ? -1 : rc ? -2 : 0;
}

int hi_afe_pic_set(int in, int which, int value)
{
    int i;
    pthread_mutex_lock(&g_afe.lock);
    afe_dev_t *d = afe_input(in, &i);
    int rc = d ? afe_pic_set(d, i, which, value) : AFE_EINVAL;
    pthread_mutex_unlock(&g_afe.lock);
    return rc ? -1 : 0;
}

/* ---- signal ---------------------------------------------------------------- */

static struct {
    pthread_t    thr;
    int          running;
    volatile int stop;
} g_sig;

/* Once a second: video loss of every chip (one register each); the format
 * of an input with a signal every few seconds, and at once when one comes. */
static void *sig_main(void *arg)
{
    (void)arg;
    unsigned tick = 0;
    while (!g_sig.stop) {
        pthread_mutex_lock(&g_afe.lock);
        int base = 0;
        for (int c = 0; c < g_afe.n; ++c) {
            afe_dev_t *d = &g_afe.devs[c];
            uint32_t loss = 0;
            int ok = afe_video_loss(d, &loss) == 0;
            for (int i = 0; i < d->caps->inputs && base + i < HI_AFE_IN_MAX; ++i) {
                hal_cap_status_t *s = &g_afe.st[base + i];
                if (!ok) {
                    s->known = 0;
                    continue;
                }
                int sig = !(loss & (1u << i)), was = s->known && s->signal;
                s->known = 1;
                s->signal = sig;
                if (!sig) {
                    s->format[0] = 0;
                    s->w = s->h = 0;
                } else if (!was || tick % 5 == 0) {
                    afe_status_t st;
                    if (afe_detect(d, i, &st) == 0 && st.fmt != AFE_FMT_NONE) {
                        const afe_fmt_info_t *fi = afe_fmt_info(st.fmt);
                        snprintf(s->format, sizeof s->format, "%s", fi->label);
                        s->w = fi->w;
                        s->h = fi->h;
                    }
                }
            }
            base += d->caps->inputs;
        }
        pthread_mutex_unlock(&g_afe.lock);
        ++tick;
        for (int k = 0; k < 10 && !g_sig.stop; ++k) nanosleep(&(struct timespec){ 0, 100 * 1000000L }, NULL);
    }
    return NULL;
}

void hi_afe_signal_start(void)
{
    if (g_sig.running) return;
    g_sig.stop = 0;
    g_sig.running = pthread_create(&g_sig.thr, NULL, sig_main, NULL) == 0;
}

void hi_afe_signal_stop(void)
{
    if (g_sig.running) {
        g_sig.stop = 1;
        pthread_join(g_sig.thr, NULL);
        g_sig.running = 0;
    }
    pthread_mutex_lock(&g_afe.lock);
    g_afe.used = 0;
    pthread_mutex_unlock(&g_afe.lock);
}

void hi_afe_status(int in, hal_cap_status_t *st)
{
    memset(st, 0, sizeof *st);
    if (in < 0 || in >= HI_AFE_IN_MAX) return;
    pthread_mutex_lock(&g_afe.lock);
    if (in < g_afe.used) *st = g_afe.st[in];
    pthread_mutex_unlock(&g_afe.lock);
}
