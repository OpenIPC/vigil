/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_host.c — the board's analog decoder chips for a SoC's capture
 * pipeline (afe_host.h). */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "afe_plan.h"
#include "afe_host.h"
#include "vg_thread.h"

static struct {
    pthread_mutex_t lock;           /* the bus and everything below */
    const char     *soc;
    int             probed;
    afe_bus_t       bus;
    afe_dev_t       devs[AFE_MAX_CHIPS];
    int             n;
    /* Per input, kept by the signal thread (afe_host_status). */
    hal_cap_status_t st[AFE_HOST_IN_MAX];
    int             used;           /* inputs the plan set up */
    /* Per input: the coax protocol asked for (AFE_COAX_*), and the
     * commands it has at the format set up, kept for hal_coax_cmds, which
     * must not wait for the lock (a command holds it a quarter second). */
    uint8_t         coax_want[AFE_HOST_IN_MAX];
    volatile unsigned coax_cmds[AFE_HOST_IN_MAX];
    /* The plan's class, frame-rate family and X-format, for an input set
     * to another signal kind; per input the kind asked for (AFE_SIG_*,
     * NONE: what the chip detects), the kinds it can take in the plan
     * and the one it has (read without the lock: hal_signal_caps), and
     * the kind auto saw last and how many times in a row. */
    char            cls[8];             /* the input's class: "1080P" for a 1080N plan */
    int             rate30, half;
    uint8_t         sig_want[AFE_HOST_IN_MAX];
    /* Written under the lock, read without it (hal_signal_caps/now never
     * wait, and the lock is held across the chips' I2C): atomics. */
    unsigned        sig_caps[AFE_HOST_IN_MAX];
    int             sig_now[AFE_HOST_IN_MAX];
    uint8_t         sig_seen[AFE_HOST_IN_MAX], sig_seen_n[AFE_HOST_IN_MAX];    /* afe_fmt_t seen, times */
    /* The signal thread's second, and per input the one before which
     * auto follows no other kind: after a switch (or one that failed) it
     * waits, so a detector that disagrees with the setting, or a set-up
     * the chip refuses, costs one set-up (hundreds of register writes on
     * a bit-banged bus) a while, not one every two seconds. A camera
     * unplugged ends the wait. */
    unsigned        tick, sig_hold[AFE_HOST_IN_MAX];
    uint8_t         unknown_n[AFE_HOST_IN_MAX];     /* mixed: seconds of a signal of no format told */
    /* Per input the camera format last said not to be the Mode's size
     * (AFE_FMT_NONE: none), so that it is said once a change. */
    afe_fmt_t       size_said[AFE_HOST_IN_MAX];
    /* The capture's side told of each input's picture after a change of
     * its format (afe_host_on_input). */
    int           (*on_input)(int in, const afe_host_pic_t *pic);   /* 0, or -1: not taken */
    unsigned        max_w, max_h;   /* afe_host_max */
    /* afe_host_mixed asked; in force on a plan of slots (each input any
     * kind at its camera's own picture, afe_fit), with each input's
     * picture at most the plan's in pixels (`max_px`, 16-aligned: the
     * capture's buffers are sized by it) */
    int             mixed_want, mixed;
    unsigned        max_px;
    afe_fmt_t       plan_in;            /* the plan's input format */
    /* Per input the camera format whose other rate its camera was asked
     * for over the coax (afe_fit_rate; AFE_FMT_NONE: none), so that a
     * camera that does not listen is asked once while it is plugged in. */
    afe_fmt_t       rate_asked[AFE_HOST_IN_MAX];
    /* afe_host_audio_out: the chips' audio set up for the board's
     * sound, again after each bring-up (a chip's init may reset it). */
    int             audio;
} g_afe = { .lock = PTHREAD_MUTEX_INITIALIZER, .soc = "afe" };

/* hal_analog.h's numbers are afe.h's. */
_Static_assert((int)HAL_COAX_CMDS == (int)AFE_COAX_CMDS && (int)HAL_COAX_MENU_CLOSE == (int)AFE_COAX_MENU_CLOSE &&
               (int)HAL_COAX_PRESET3 == (int)AFE_COAX_PRESET3 && (int)HAL_PICS == (int)AFE_PICS &&
               (int)HAL_PIC_V_GAIN == (int)AFE_PIC_V_GAIN &&
               (int)HAL_PIC_DEFAULT == (int)AFE_PIC_DEFAULT && (int)HAL_SIG_AUTO == (int)AFE_SIG_NONE &&
               (int)HAL_SIG_CVBS == (int)AFE_SIG_CVBS && (int)HAL_SIG_AHD == (int)AFE_SIG_AHD &&
               (int)HAL_SIG_TVI == (int)AFE_SIG_TVI && (int)HAL_SIG_CVI == (int)AFE_SIG_CVI,
               "hal_analog.h and afe.h number alike");

/* Input `in` (counted over the chips in address order) as a chip and its
 * own input; NULL when there is none. Under the lock, or after the probe
 * (the chips never change). */
static afe_dev_t *afe_input(int in, int *local)
{
    for (int c = 0, base = 0; c < g_afe.n && in >= 0; base += g_afe.devs[c].caps->inputs, ++c)
        if (in < base + g_afe.devs[c].caps->inputs) {
            const afe_dev_t *d = &g_afe.devs[c];
            int k = in - base;
            *local = k < d->ninmap ? d->inmap[k] : k;      /* the board's input k: the chip's channel */
            return &g_afe.devs[c];
        }
    return NULL;
}

/* The board's input of chip `d`'s channel `ch` (afe_input's inverse), its
 * inputs counted from `base`. */
static int board_input(const afe_dev_t *d, int base, int ch)
{
    for (int k = 0; k < d->ninmap; ++k)
        if (d->inmap[k] == ch) return base + k;
    return base + ch;
}

/* Under the lock: every input's coax commands as set up now. */
static void coax_cache(void)
{
    for (int in = 0; in < AFE_HOST_IN_MAX; ++in) {
        int i;
        afe_dev_t *d = afe_input(in, &i);
        g_afe.coax_cmds[in] = d ? afe_coax_cmds(d, i, g_afe.coax_want[in]) : 0;
    }
}

/* ---- the signal kind of each input ----------------------------------------- */

static const char *sig_name(int s)
{
    static const char *const k[] = { "auto", "CVBS", "AHD", "TVI", "CVI" };
    return s >= 0 && s < (int)(sizeof k / sizeof k[0]) ? k[s] : "?";
}

/* Under the lock: the input format of kind `sig` in the plan's input
 * class on chip `d`, AFE_FMT_NONE when there is none: CVBS is no 1080P,
 * AHD no 960H. The class is the input's, full width: a 1080N plan's
 * half width is its ports' (H_half, whatever the input decodes), and
 * TVI and CVI 1080P run at AHD 1080P's port clock, so an input of any of
 * them goes in the same slot. */
static afe_fmt_t sig_fmt(const afe_dev_t *d, int sig)
{
    if (g_afe.mixed) return AFE_FMT_NONE;
    afe_fmt_t f = afe_fmt_for(d->caps, g_afe.cls, g_afe.rate30, sig, NULL);
    if (f == AFE_FMT_NONE || afe_fmt_info(f)->signal != sig) return AFE_FMT_NONE;
    return g_afe.half && !d->caps->half_width ? AFE_FMT_NONE : f;
}

/* Input i of chip d's picture as set up now: 0, or -1. */
static int input_pic(const afe_dev_t *d, int i, afe_host_pic_t *pic)
{
    memset(pic, 0, sizeof *pic);
    /* a channel in the no-video mode sends that mode's picture */
    afe_dev_t t;
    int idle = d->fmt[i] == AFE_FMT_NONE && d->caps->novideo_fmt != AFE_FMT_NONE;
    if (idle) {
        t = *d;
        t.fmt[i] = (afe_fmt_t)d->caps->novideo_fmt;
        d = &t;
    }
    if (afe_input_size(d, i, &pic->w, &pic->h) || afe_input_line(d, i, &pic->samples, &pic->dup)) return -1;
    const afe_fmt_info_t *fi = afe_fmt_info(d->fmt[i]);
    pic->fps_num = fi->fps_num;
    pic->fps_den = fi->fps_den ? fi->fps_den : 1;
    pic->interlaced = fi->interlaced;
    snprintf(pic->label, sizeof pic->label, "%s", idle ? "no camera" : fi->label);
    return 0;
}

/* Under the lock: the format the input's chip sends of a camera that
 * sends `f`: f itself, or its oversampled form (afe_fit). */
static int same_camera(afe_fmt_t f, afe_fmt_t have)
{
    return f == have || (f != AFE_FMT_NONE && afe_fmt_wide(f) == have);
}

/* Under the lock: input `in` (in the plan) set to format `f`, the
 * capture told its picture. 0, or -1 (`quiet`: not said; the chip
 * refuses one its slot cannot carry, nothing written). */
static int fmt_apply(int in, afe_fmt_t f, const char *why, int quiet)
{
    int i;
    afe_dev_t *d = afe_input(in, &i);
    if (!d || f == AFE_FMT_NONE) return -1;
    if (d->fmt[i] != f) {
        afe_fmt_t was = d->fmt[i];
        int e = afe_set_input(d, i, f);
        if (e) {
            if (!quiet)
                fprintf(stderr, "%s: input %d: %s: %s\n", g_afe.soc, in + 1, afe_fmt_info(f)->label, afe_strerror(e));
            return -1;
        }
        afe_host_pic_t pic;
        unsigned w = 0, h = 0;
        if (input_pic(d, i, &pic) == 0) w = pic.w, h = pic.h;
        /* The capture could not take the new picture: the chip back to
         * what it captured (the caller falls back to the Mode's, which the
         * capture was set up for), so a later change tries again. */
        if (g_afe.on_input && w && h && g_afe.on_input(in, &pic) < 0) {
            if (was != AFE_FMT_NONE) afe_set_input(d, i, was);
            fprintf(stderr, "%s: input %d: %s, %ux%u not taken by the capture\n", g_afe.soc, in + 1,
                    afe_fmt_info(f)->label, w, h);
            return -1;
        }
        fprintf(stderr, "%s: input %d: %s, %ux%u (%s)\n", g_afe.soc, in + 1, afe_fmt_info(f)->label, w, h, why);
        coax_cache();
    }
    __atomic_store_n(&g_afe.sig_now[in], afe_fmt_info(f)->signal, __ATOMIC_RELAXED);
    return 0;
}

/* Under the lock: input `in`'s camera sends `f`, which its slot cannot
 * carry (a 1080P camera in a 720P Mode): said once a camera, for the
 * Mode to be changed. */
static void size_said(int in, afe_fmt_t f)
{
    if (g_afe.size_said[in] == f) return;
    g_afe.size_said[in] = f;
    const afe_fmt_info_t *fi = afe_fmt_info(f);
    fprintf(stderr, "%s: input %d: its camera sends %s, more than the Mode's %s: a Mode of %s shows it\n",
            g_afe.soc, in + 1, fi->label, g_afe.cls, fi->signal == AFE_SIG_CVBS ? "D1 or 960H" : fi->name);
}

/* Under the lock: input `in` set as asked, its camera sending `seen`
 * (AFE_FMT_NONE: not known). The camera's own format where it is of the
 * kind asked for (any, on auto) and the slot carries it: a smaller
 * camera than the Mode's is shown whole (a 720P one in a 1080N Mode), as
 * the stock firmware does; else the Mode's format in that kind. A kind
 * the Mode has not (CVBS in an HD Mode) leaves the input as it is. */
static int fmt_settle(int in, afe_fmt_t seen, const char *why)
{
    int i;
    afe_dev_t *d = afe_input(in, &i);
    if (!d) return 0;
    int want = g_afe.sig_want[in], kind = want ? want : seen != AFE_FMT_NONE ? afe_fmt_info(seen)->signal
                                                                              : afe_fmt_info(d->fmt[i])->signal;
    if (g_afe.mixed) {
        /* Any kind on any input, at the largest picture its slot carries
         * (afe_fit): the camera's own where it fits, as the stock
         * firmware takes any camera. One larger than that gets the
         * Mode's class in its kind, and is said. */
        afe_fmt_t f = afe_fit(d, i, seen, want, g_afe.cls, g_afe.rate30, g_afe.max_px);
        int nrt = 0;
        afe_fmt_t tw = seen != AFE_FMT_NONE && afe_fmt_info(seen)->signal == kind
                           ? afe_fit_rate(d, i, seen, f, g_afe.max_px, &nrt) : AFE_FMT_NONE;
        if (seen != AFE_FMT_NONE && afe_fmt_info(seen)->signal == kind && !same_camera(seen, f) &&
            (tw == AFE_FMT_NONE || g_afe.rate_asked[in] == seen))
            size_said(in, seen);
        else g_afe.size_said[in] = AFE_FMT_NONE;
        if (f == AFE_FMT_NONE) return 0;
        if (fmt_apply(in, f, seen != AFE_FMT_NONE && same_camera(seen, f) ? "its camera's" : want ? "chosen"
                                                                                               : "the Mode's",
                      0) < 0)
            return -2;
        /* The camera at its other rate fills its slot better (a 1080P25
         * one, halved in a 74.25 MHz slot, is whole at 12.5 fps): asked
         * over the coax, as Xiongmai's DVR firmware does ("2M RT to NRT"), once
         * while it is plugged in; its new format is told as any change. */
        if (tw != AFE_FMT_NONE && g_afe.rate_asked[in] != seen) {
            g_afe.rate_asked[in] = seen;
            /* The command rides in the camera's own lines: the channel at
             * the camera's format for it where the chip takes that (not
             * where the slot cannot carry it: then at the Mode's), and
             * back. */
            int back = d->fmt[i] != seen && afe_set_input(d, i, seen) == 0;
            int e = afe_coax_rate(d, i, nrt);
            if (back) afe_set_input(d, i, f);
            fprintf(stderr, "%s: input %d: its camera asked for %s over the coax%s%s\n", g_afe.soc, in + 1,
                    afe_fmt_info(tw)->label, e ? ": " : "", e ? afe_strerror(e) : "");
        }
        return 0;
    }
    if (!(g_afe.sig_caps[in] & (1u << kind))) {
        if (seen != AFE_FMT_NONE && !want) size_said(in, seen);
        return 0;
    }
    /* The camera's own format only where the capture follows its size
     * (afe_host_on_input set: the Hi3521A's pipeline); a capture fixed at
     * the Mode's (the Hi3521DV100's) keeps the Mode's format. */
    if (seen != AFE_FMT_NONE && afe_fmt_info(seen)->signal == kind && g_afe.on_input) {
        afe_fmt_t was = d->fmt[i];
        if (fmt_apply(in, seen, why, 1) == 0) {
            unsigned w = 0, h = 0;
            afe_input_size(d, i, &w, &h);
            if (!g_afe.max_w || (w <= g_afe.max_w && h <= g_afe.max_h)) {
                g_afe.size_said[in] = AFE_FMT_NONE;
                return 0;
            }
            fmt_apply(in, was, "the capture's size", 1);    /* larger than the capture takes */
        }
        size_said(in, seen);
    }
    /* The chip refused the write (I2C): -2, for the caller to try again. */
    return fmt_apply(in, sig_fmt(d, kind), want ? "chosen" : "the Mode's", 0) < 0 ? -2 : 0;
}

/* Under the lock, mixed: input `in` with no camera, or one its chip
 * cannot tell, back in the chip's no-video mode, so that the next camera
 * is told whatever its kind (afe_input_detect); a kind asked for keeps its
 * format. */
static int detect_mode(int in)
{
    int i;
    afe_dev_t *d = afe_input(in, &i);
    if (!d || g_afe.sig_want[in]) return -1;
    g_afe.rate_asked[in] = AFE_FMT_NONE;        /* the next camera is asked again */
    if (d->fmt[i] == AFE_FMT_NONE) return 0;
    if (afe_input_detect(d, i)) return -1;      /* the chip has no such mode */
    __atomic_store_n(&g_afe.sig_now[in], AFE_SIG_NONE, __ATOMIC_RELAXED);
    coax_cache();
    /* the capture takes the mode's own picture meanwhile */
    afe_host_pic_t pic;
    if (g_afe.on_input && input_pic(d, i, &pic) == 0) g_afe.on_input(in, &pic);
    return 0;
}

/* Under the lock: after the plan's set-up, each input's kinds and the
 * one it has, then as asked, its camera's format read now (mixed: `pre`,
 * read before the plan's format was set). */
static void sig_bringup(const afe_plan_t *p, const afe_fmt_t *pre)
{
    g_afe.half = p->half;
    /* NTSC's family: 30 (29.97) fps, or AHD 1080P's half of it, 15 (4M15
     * is both families' one reduced rate) */
    g_afe.rate30 = afe_fmt_info(p->in)->fps_num > 25 * afe_fmt_info(p->in)->fps_den + 1 ||
                   p->in == AFE_FMT_AHD_1080P15;
    g_afe.mixed = g_afe.mixed_want && p->slot_khz;
    g_afe.plan_in = p->in;
    const afe_fmt_info_t *pi = afe_fmt_info(p->pic);
    g_afe.max_px = ((pi->w + 15u) & ~15u) * ((pi->h + 15u) & ~15u);
    for (int in = 0; in < AFE_HOST_IN_MAX; ++in) {
        int i;
        afe_dev_t *d = in < p->inputs ? afe_input(in, &i) : NULL;
        unsigned caps = 0;
        for (int s = AFE_SIG_CVBS; d && s <= AFE_SIG_CVI; ++s)
            if (g_afe.mixed ? afe_fit(d, i, AFE_FMT_NONE, s, g_afe.cls, g_afe.rate30, g_afe.max_px) != AFE_FMT_NONE
                            : sig_fmt(d, s) != AFE_FMT_NONE)
                caps |= 1u << s;
        __atomic_store_n(&g_afe.sig_caps[in], caps, __ATOMIC_RELAXED);
        __atomic_store_n(&g_afe.sig_now[in], d ? afe_fmt_info(d->fmt[i])->signal : AFE_SIG_NONE, __ATOMIC_RELAXED);
        g_afe.sig_seen_n[in] = 0;
        g_afe.size_said[in] = AFE_FMT_NONE;
        g_afe.rate_asked[in] = AFE_FMT_NONE;
        if (!d) continue;
        afe_status_t st;
        /* mixed: what the inputs sent before the plan's format was set
         * (the chip's classifier reads a camera of another kind on a
         * channel set to one as nothing) */
        afe_fmt_t seen = g_afe.mixed && pre ? pre[in]
                         : afe_detect(d, i, &st) == 0 && !st.novideo ? st.fmt : AFE_FMT_NONE;
        fmt_settle(in, seen, "its camera's");
    }
}

unsigned afe_host_signal_caps(int in)
{
    return in >= 0 && in < AFE_HOST_IN_MAX ? __atomic_load_n(&g_afe.sig_caps[in], __ATOMIC_RELAXED) : 0;
}

int afe_host_signal_now(int in)
{
    return in >= 0 && in < AFE_HOST_IN_MAX ? __atomic_load_n(&g_afe.sig_now[in], __ATOMIC_RELAXED) : AFE_SIG_NONE;
}

int afe_host_signal_set(int in, int sig)
{
    if (in < 0 || in >= AFE_HOST_IN_MAX || sig < AFE_SIG_NONE || sig > AFE_SIG_CVI) return -1;
    int rc = 0;
    pthread_mutex_lock(&g_afe.lock);
    int i;
    afe_dev_t *d = afe_input(in, &i);
    if (!d) {
        rc = -1;
    } else {
        g_afe.sig_want[in] = (uint8_t)sig;
        g_afe.sig_seen_n[in] = 0;
        g_afe.sig_hold[in] = 0;
        if (in < g_afe.used && sig && !(g_afe.sig_caps[in] & (1u << sig)))
            fprintf(stderr, "%s: input %d: %s kept for a Mode that carries it\n", g_afe.soc, in + 1, sig_name(sig));
        else if (in < g_afe.used) {
            afe_status_t st;
            afe_fmt_t seen = afe_detect(d, i, &st) == 0 && !st.novideo ? st.fmt : AFE_FMT_NONE;
            rc = fmt_settle(in, seen, sig ? "chosen" : "its camera's");
        }
    }
    pthread_mutex_unlock(&g_afe.lock);
    return rc;
}

void afe_host_max(unsigned w, unsigned h)
{
    pthread_mutex_lock(&g_afe.lock);
    g_afe.max_w = w;
    g_afe.max_h = h;
    pthread_mutex_unlock(&g_afe.lock);
}

void afe_host_mixed(int on)
{
    pthread_mutex_lock(&g_afe.lock);
    g_afe.mixed_want = !!on;
    pthread_mutex_unlock(&g_afe.lock);
}

int afe_host_input_pic(int in, afe_host_pic_t *pic)
{
    int i, rc = -1;
    pthread_mutex_lock(&g_afe.lock);
    afe_dev_t *d = in >= 0 && in < g_afe.used ? afe_input(in, &i) : NULL;
    if (d) rc = input_pic(d, i, pic);
    pthread_mutex_unlock(&g_afe.lock);
    return rc;
}

void afe_host_on_input(int (*cb)(int in, const afe_host_pic_t *pic))
{
    pthread_mutex_lock(&g_afe.lock);
    g_afe.on_input = cb;
    pthread_mutex_unlock(&g_afe.lock);
}

int afe_host_input_size(int in, unsigned *w, unsigned *h)
{
    int i, rc = -1;
    pthread_mutex_lock(&g_afe.lock);
    afe_dev_t *d = in < g_afe.used ? afe_input(in, &i) : NULL;
    if (d) rc = afe_input_size(d, i, w, h);
    pthread_mutex_unlock(&g_afe.lock);
    return rc;
}

int afe_host_probe(const char *soc, const char *bus, const char *fallback, int hisi,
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

const afe_dev_t *afe_host_chips(int *n)
{
    pthread_mutex_lock(&g_afe.lock);
    *n = g_afe.n;
    pthread_mutex_unlock(&g_afe.lock);
    return g_afe.devs;
}

static int g_reduced;

void afe_host_reduced(int on) { g_reduced = !!on; }

/* afe_plan_ex, or afe_plan_reduced where the platform asked for it. */
static int plan(const afe_dev_t *devs, int n, const char *cls, int inputs, int rate30, int signal, unsigned max_khz,
                unsigned max_khz_dual, int max_ports, afe_plan_t *p)
{
    return (g_reduced ? afe_plan_reduced : afe_plan_ex)(devs, n, cls, inputs, rate30, signal, max_khz, max_khz_dual,
                                                          max_ports, p);
}

int afe_host_plan(const char *cls, int inputs, unsigned max_khz, unsigned max_khz_dual, int max_ports, afe_plan_t *p)
{
    int n;
    const afe_dev_t *devs = afe_host_chips(&n);
    if (!n || !cls || inputs < 1) return -1;
    return plan(devs, n, cls, inputs, 0, AFE_SIG_NONE, max_khz, max_khz_dual, max_ports, p) ? -1 : 0;
}

static int g_port_delay = -1;

void afe_host_port_delay(int step) { g_port_delay = step >= 0 && step <= 15 ? step : -1; }

static int g_split_edges;

void afe_host_split_edges(int on) { g_split_edges = !!on; }

#define PRE_MS 1500

/* Under the lock: every chip's audio (afe_audio_out); the chips set. */
static int audio_locked(void)
{
    int set = 0;
    for (int c = 0; c < g_afe.n; ++c) {
        int e = afe_audio_out(&g_afe.devs[c], c, g_afe.n);
        if (!e) ++set;
        else if (e != AFE_EUNSUP)
            fprintf(stderr, "%s: %s audio: %s\n", g_afe.soc, afe_name(&g_afe.devs[c]), afe_strerror(e));
    }
    return set;
}

int afe_host_audio_out(void)
{
    pthread_mutex_lock(&g_afe.lock);
    int set = audio_locked();
    g_afe.audio = set > 0;
    pthread_mutex_unlock(&g_afe.lock);
    if (set) fprintf(stderr, "%s: the decoder%s audio set up for the line out (8 kHz, record master)\n", g_afe.soc,
                     set == 1 ? "'s" : "s'");
    return set;
}

int afe_host_bringup(const char *cls, int inputs, unsigned max_khz, unsigned max_khz_dual, int max_ports,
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
    if (g_afe.audio) audio_locked();
    /* Each input at its own camera's format (afe_host_mixed): what every
     * camera sends, read in the no-video mode afe_init leaves the chips
     * in, where any kind is told; a classifier takes a moment after the
     * set-up, so up to PRE_MS for every input with video to be told. */
    afe_fmt_t pre[AFE_HOST_IN_MAX];
    for (int in = 0; in < AFE_HOST_IN_MAX; ++in) pre[in] = AFE_FMT_NONE;
    for (int ms = 0; g_afe.mixed_want && ms <= PRE_MS; ms += 100) {
        int unknown = 0;
        for (int in = 0; in < inputs && in < AFE_HOST_IN_MAX; ++in) {
            int i;
            afe_dev_t *d = afe_input(in, &i);
            afe_status_t st;
            if (!d || pre[in] != AFE_FMT_NONE || afe_detect(d, i, &st) || st.novideo) continue;
            if (st.fmt == AFE_FMT_NONE) ++unknown;
            else pre[in] = st.fmt;
        }
        if (!unknown && ms >= 300) break;
        nanosleep(&(struct timespec){ 0, 100 * 1000000L }, NULL);
    }
    int ns = afe_plan_seen(g_afe.devs, g_afe.n, inputs, seen);
    int rate30 = 0, signal = AFE_SIG_NONE;
    int votes = afe_plan_vote(seen, ns, cls, &rate30, &signal);
    if (plan(g_afe.devs, g_afe.n, cls, inputs, rate30, signal, max_khz, max_khz_dual, max_ports, p)) {
        fprintf(stderr, "%s: %d inputs at %s: no plan the chips and VI take\n", g_afe.soc, inputs, cls);
        goto out;
    }
    /* VIGIL_AFE_DELAY=0..15: the ports' clock delay step, for finding the
     * one a board's wiring needs (VI's code errors, /proc/umap/vi ccErrN,
     * on a channel with a camera: none at the right one). */
    const char *dl = getenv("VIGIL_AFE_DELAY");
    if ((!dl || !*dl) && g_port_delay >= 0) {
        p->delay_set = 1;
        p->delay = g_port_delay;
        fprintf(stderr, "%s: the ports' clock delay step %d (the board's)\n", g_afe.soc, g_port_delay);
    }
    if (dl && *dl) {
        char *end;
        long v = strtol(dl, &end, 10);
        if (!*end && v >= 0 && v <= 15) {
            p->delay_set = 1;
            p->delay = (int)v;
            fprintf(stderr, "%s: the ports' clock delay step %ld (VIGIL_AFE_DELAY)\n", g_afe.soc, v);
        }
    }
    p->split_edges = g_split_edges;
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
    snprintf(g_afe.cls, sizeof g_afe.cls, "%s", afe_fmt_info(p->in)->name);
    sig_bringup(p, pre);
    coax_cache();
    rc = 0;
out:
    pthread_mutex_unlock(&g_afe.lock);
    return rc;
}

/* ---- the cameras' controls and the picture (hal_analog.h) -------------------- */

unsigned afe_host_analog_caps(int in)
{
    int i;
    afe_dev_t *d = afe_input(in, &i);
    if (!d) return 0;
    return (afe_coax_has(d) ? HAL_ANALOG_COAX : 0) | (afe_pic_caps(d) ? HAL_ANALOG_PICTURE : 0);
}

unsigned afe_host_coax_cmds(int in) { return in >= 0 && in < AFE_HOST_IN_MAX ? g_afe.coax_cmds[in] : 0; }

int afe_host_coax_protocol(int in, const char *proto, char *now, unsigned cap)
{
    int i, rc = 0;
    pthread_mutex_lock(&g_afe.lock);
    afe_dev_t *d = afe_input(in, &i);
    if (!d || in >= AFE_HOST_IN_MAX) rc = -1;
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

int afe_host_coax_send(int in, int cmd)
{
    int i, rc;
    pthread_mutex_lock(&g_afe.lock);
    afe_dev_t *d = afe_input(in, &i);
    if (!d || in >= AFE_HOST_IN_MAX || cmd < 0 || cmd >= AFE_COAX_CMDS ||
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

int afe_host_pic_set(int in, int which, int value)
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

/* Under the lock: input `in`'s camera seen sending `f`: the input set
 * up for it again (fmt_settle) when that would change what it has, seen
 * twice in a row (a camera being plugged in reads as anything for a
 * moment), then not again for a while (a detector that disagrees with
 * the setting, or a format the slot refuses, costs one set-up, hundreds of
 * register writes on a bit-banged bus, not one every two seconds). */
#define SIG_HOLD_S 30
/* mixed: seconds of a signal of no format the chip tells before its
 * channel goes back to the no-video mode */
#define SIG_UNKNOWN_S 3

static void sig_follow(int in, afe_fmt_t f)
{
    int i;
    afe_dev_t *d = in < g_afe.used ? afe_input(in, &i) : NULL;
    int want = g_afe.sig_want[in];
    if (!d || same_camera(f, d->fmt[i]) || f == g_afe.size_said[in] || (want && afe_fmt_info(f)->signal != want)) {
        g_afe.sig_seen_n[in] = 0;
        return;
    }
    if (g_afe.sig_seen[in] != (uint8_t)f) {
        g_afe.sig_seen[in] = (uint8_t)f;
        g_afe.sig_seen_n[in] = 1;
        return;
    }
    if (++g_afe.sig_seen_n[in] < 2) return;
    g_afe.sig_seen_n[in] = 0;
    if (g_afe.tick < g_afe.sig_hold[in]) return;
    g_afe.sig_hold[in] = g_afe.tick + SIG_HOLD_S;
    fmt_settle(in, f, "its camera's");
}

/* Once a second: video loss of every chip (one register each); the format
 * of an input with a signal every few seconds, and at once when one comes. */
static void *sig_main(void *arg)
{
    vg_thread_name("afe-signal");
    (void)arg;
    unsigned tick = 0;
    /* A new count of seconds: the last thread's hold-offs mean nothing on
     * it (a deadline at its old uptime would hold an input back that long). */
    pthread_mutex_lock(&g_afe.lock);
    g_afe.tick = 0;
    memset(g_afe.sig_hold, 0, sizeof g_afe.sig_hold);
    pthread_mutex_unlock(&g_afe.lock);
    while (!g_sig.stop) {
        pthread_mutex_lock(&g_afe.lock);
        int base = 0;
        for (int c = 0; c < g_afe.n; ++c) {
            afe_dev_t *d = &g_afe.devs[c];
            uint32_t loss = 0;
            int ok = afe_video_loss(d, &loss) == 0;
            for (int i = 0; i < d->caps->inputs && base + i < AFE_HOST_IN_MAX; ++i) {
                int bi = board_input(d, base, i);           /* chip channel i is the board's input bi */
                if (bi >= AFE_HOST_IN_MAX) continue;
                hal_cap_status_t *s = &g_afe.st[bi];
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
                    g_afe.sig_hold[bi] = 0;
                    g_afe.size_said[bi] = AFE_FMT_NONE;
                    g_afe.unknown_n[bi] = 0;
                    /* mixed: a channel left in the no-video mode by a
                     * camera it could not tell back at the Mode's
                     * format, whose frames the capture takes */
                    if (g_afe.mixed && bi < g_afe.used && d->fmt[i] == AFE_FMT_NONE && !g_afe.sig_want[bi])
                        fmt_apply(bi, afe_fit(d, i, AFE_FMT_NONE, afe_fmt_info(g_afe.plan_in)->signal, g_afe.cls,
                                              g_afe.rate30, g_afe.max_px),
                                  "no camera", 1);
                } else if (!was || tick % 5 == 0 || g_afe.sig_seen_n[bi] || d->fmt[i] == AFE_FMT_NONE ||
                           g_afe.unknown_n[bi]) {
                    afe_status_t st = { 0 };
                    if (afe_detect(d, i, &st) == 0 && st.fmt != AFE_FMT_NONE) {
                        const afe_fmt_info_t *fi = afe_fmt_info(st.fmt);
                        snprintf(s->format, sizeof s->format, "%s", fi->label);
                        s->w = fi->w;
                        s->h = fi->h;
                        g_afe.unknown_n[bi] = 0;
                        sig_follow(bi, st.fmt);
                    } else if (getenv("VIGIL_AFE_DEBUG") && st.has_code) {
                        fprintf(stderr, "%s: input %d: classifier 0x%02x (set up %s)\n", g_afe.soc, bi + 1, st.code,
                                afe_fmt_info(d->fmt[i])->label);
                    }
                    if (st.fmt == AFE_FMT_NONE && g_afe.mixed && bi < g_afe.used && d->fmt[i] != AFE_FMT_NONE &&
                        !g_afe.sig_want[bi] && ++g_afe.unknown_n[bi] >= SIG_UNKNOWN_S) {
                        /* a signal its format's set-up does not tell (a
                         * CVBS camera on a channel set to AHD): the
                         * no-video mode, where it is told */
                        g_afe.unknown_n[bi] = 0;
                        if (st.has_code)
                            fprintf(stderr, "%s: input %d: a signal %s does not tell (classifier 0x%02x): "
                                    "its no-video mode\n", g_afe.soc, bi + 1, afe_fmt_info(d->fmt[i])->label, st.code);
                        detect_mode(bi);
                    }
                }
            }
            base += d->caps->inputs;
        }
        g_afe.tick = ++tick;
        pthread_mutex_unlock(&g_afe.lock);
        for (int k = 0; k < 10 && !g_sig.stop; ++k) nanosleep(&(struct timespec){ 0, 100 * 1000000L }, NULL);
    }
    return NULL;
}

void afe_host_signal_start(void)
{
    if (g_sig.running) return;
    g_sig.stop = 0;
    g_sig.running = pthread_create(&g_sig.thr, NULL, sig_main, NULL) == 0;
}

void afe_host_signal_stop(void)
{
    if (g_sig.running) {
        g_sig.stop = 1;
        pthread_join(g_sig.thr, NULL);
        g_sig.running = 0;
    }
    pthread_mutex_lock(&g_afe.lock);
    g_afe.used = 0;
    for (int in = 0; in < AFE_HOST_IN_MAX; ++in) {
        __atomic_store_n(&g_afe.sig_caps[in], 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&g_afe.sig_now[in], AFE_SIG_NONE, __ATOMIC_RELAXED);
    }
    pthread_mutex_unlock(&g_afe.lock);
}

void afe_host_status(int in, hal_cap_status_t *st)
{
    memset(st, 0, sizeof *st);
    if (in < 0 || in >= AFE_HOST_IN_MAX) return;
    pthread_mutex_lock(&g_afe.lock);
    if (in < g_afe.used) *st = g_afe.st[in];
    pthread_mutex_unlock(&g_afe.lock);
}
