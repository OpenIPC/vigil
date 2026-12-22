/* SPDX-License-Identifier: GPL-3.0-or-later */
/* alsa_out.c — see alsa_out.h. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <alsa/asoundlib.h>

#include "alsa_out.h"
#include "alsa_pick.h"

#define MAX_CANDS   32
#define PERIOD_US   20000           /* a G.711 or Opus frame's time */
/* What the card holds. The level stays at what the core put ahead of the
 * first frame (60 ms of silence) plus the network's jitter: a larger
 * buffer adds no delay, it takes a burst after a stall instead of holding
 * the audio thread. 160 ms of 48 kHz stereo is 30 KiB. */
#define BUFFER_US   160000
#define START_PERIODS 2             /* playing once 40 ms is in */
/* A card that takes nothing for this long is stuck (an HDMI link gone
 * under it, a driver that stopped): the write fails, the core closes and
 * opens again later, and vigild's stop is never held longer. */
#define STUCK_MS    500

static struct {
    const char       *tag;
    char              conn[32];
    int               env_only;
    snd_pcm_t        *pcm;
    unsigned          ch;
    snd_pcm_uframes_t period;
    unsigned          gain;          /* alsa_gain_q8, atomic */
    unsigned          xruns;         /* underruns while open */
    char              dev[128];      /* the device open, for the log */
} S = { .tag = "alsa", .gain = 256 };

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* ALSA's own messages while the cards are looked through and a device
 * opened: each failure is said once, by us. */
static void quiet(const char *file, int line, const char *fn, int err, const char *fmt, ...)
{
    (void)file, (void)line, (void)fn, (void)err, (void)fmt;
}

/* A monitor's ELD on device `dev` of the card: filled (its version byte
 * set) when a monitor that takes sound is connected. */
static int eld_filled(snd_ctl_t *ctl, int dev)
{
    snd_ctl_elem_id_t *id;
    snd_ctl_elem_info_t *info;
    snd_ctl_elem_value_t *val;
    snd_ctl_elem_id_alloca(&id);
    snd_ctl_elem_info_alloca(&info);
    snd_ctl_elem_value_alloca(&val);
    snd_ctl_elem_id_set_interface(id, SND_CTL_ELEM_IFACE_PCM);
    snd_ctl_elem_id_set_name(id, "ELD");
    snd_ctl_elem_id_set_device(id, (unsigned)dev);
    snd_ctl_elem_info_set_id(info, id);
    if (snd_ctl_elem_info(ctl, info) < 0 || snd_ctl_elem_info_get_type(info) != SND_CTL_ELEM_TYPE_BYTES ||
        snd_ctl_elem_info_get_count(info) < 4)
        return 0;
    snd_ctl_elem_value_set_id(val, id);
    if (snd_ctl_elem_read(ctl, val) < 0) return 0;
    return snd_ctl_elem_value_get_byte(val, 0) != 0;
}

/* The playback devices of every card. */
static int list_cands(alsa_cand_t *c, int max)
{
    int n = 0, card = -1;
    while (n < max && snd_card_next(&card) == 0 && card >= 0) {
        char hw[16];
        snd_ctl_t *ctl;
        snprintf(hw, sizeof hw, "hw:%d", card);
        if (snd_ctl_open(&ctl, hw, 0) < 0) continue;
        snd_ctl_card_info_t *ci;
        snd_ctl_card_info_alloca(&ci);
        if (snd_ctl_card_info(ctl, ci) < 0) {
            snd_ctl_close(ctl);
            continue;
        }
        int dev = -1;
        while (n < max && snd_ctl_pcm_next_device(ctl, &dev) == 0 && dev >= 0) {
            snd_pcm_info_t *pi;
            snd_pcm_info_alloca(&pi);
            snd_pcm_info_set_device(pi, (unsigned)dev);
            snd_pcm_info_set_subdevice(pi, 0);
            snd_pcm_info_set_stream(pi, SND_PCM_STREAM_PLAYBACK);
            if (snd_ctl_pcm_info(ctl, pi) < 0) continue;       /* a capture device */
            alsa_cand_t *x = &c[n++];
            memset(x, 0, sizeof *x);
            x->card = card;
            x->dev = dev;
            snprintf(x->card_id, sizeof x->card_id, "%s", snd_ctl_card_info_get_id(ci));
            snprintf(x->card_name, sizeof x->card_name, "%s", snd_ctl_card_info_get_name(ci));
            snprintf(x->pcm_name, sizeof x->pcm_name, "%s", snd_pcm_info_get_name(pi));
            x->eld = eld_filled(ctl, dev);
        }
        snd_ctl_close(ctl);
    }
    return n;
}

/* The device to open into `out`, and why into `why`: -1 for none; 1 for
 * one that is this machine's own, there whether or not it opens now (a
 * card's HDMI port without a monitor), or named by the user; 0 for ALSA's
 * default, which may be nothing at all. */
static int choose(char *out, size_t cap, char *why, size_t wcap)
{
    const char *e = getenv("VIGIL_ALSA_DEVICE");
    if (e && *e) {
        if (!strcmp(e, "none") || !strcmp(e, "off")) return -1;
        snprintf(out, cap, "%s", e);
        snprintf(why, wcap, "VIGIL_ALSA_DEVICE");
        return 1;
    }
    if (S.env_only) return -1;
    alsa_cand_t c[MAX_CANDS];
    snd_lib_error_set_handler(quiet);
    int n = list_cands(c, MAX_CANDS);
    snd_lib_error_set_handler(NULL);
    int i = alsa_pick(c, n, S.conn);
    if (i < 0) {
        snprintf(out, cap, "default");
        snprintf(why, wcap, "no HDMI or DisplayPort sound device");
        return 0;
    }
    /* plughw: the card's own format when it is ours (no conversion then),
     * converted where a card wants another. */
    snprintf(out, cap, "plughw:CARD=%s,DEV=%d", c[i].card_id, c[i].dev);
    snprintf(why, wcap, "%s, %s%s", c[i].card_name, c[i].pcm_name, c[i].eld ? ", a monitor with sound on it" : "");
    return 1;
}

static int set_params(snd_pcm_t *pcm, unsigned rate, unsigned channels, snd_pcm_uframes_t *period)
{
    snd_pcm_hw_params_t *hw;
    snd_pcm_sw_params_t *sw;
    snd_pcm_hw_params_alloca(&hw);
    snd_pcm_sw_params_alloca(&sw);
    unsigned per = PERIOD_US, buf = BUFFER_US;
    snd_pcm_uframes_t bsize;
    int rc;
    if ((rc = snd_pcm_hw_params_any(pcm, hw)) < 0 ||
        (rc = snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0 ||
        (rc = snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S16)) < 0 ||
        (rc = snd_pcm_hw_params_set_channels(pcm, hw, channels)) < 0 ||
        (rc = snd_pcm_hw_params_set_rate_resample(pcm, hw, 1)) < 0 ||
        (rc = snd_pcm_hw_params_set_rate(pcm, hw, rate, 0)) < 0 ||
        (rc = snd_pcm_hw_params_set_period_time_near(pcm, hw, &per, NULL)) < 0 ||
        (rc = snd_pcm_hw_params_set_buffer_time_near(pcm, hw, &buf, NULL)) < 0 ||
        (rc = snd_pcm_hw_params(pcm, hw)) < 0)
        return rc;
    snd_pcm_hw_params_get_period_size(hw, period, NULL);
    snd_pcm_hw_params_get_buffer_size(hw, &bsize);
    snd_pcm_uframes_t start = *period * START_PERIODS;
    if (start > bsize) start = bsize;
    if ((rc = snd_pcm_sw_params_current(pcm, sw)) < 0 ||
        (rc = snd_pcm_sw_params_set_start_threshold(pcm, sw, start)) < 0 ||
        (rc = snd_pcm_sw_params_set_avail_min(pcm, sw, *period)) < 0 ||
        (rc = snd_pcm_sw_params(pcm, sw)) < 0)
        return rc;
    return 0;
}

/* Open and set up `dev`: 0, or ALSA's error (logged). */
static int open_dev(const char *dev, unsigned rate, unsigned channels)
{
    snd_pcm_t *pcm;
    snd_lib_error_set_handler(quiet);       /* "cannot find card '0'" and its five follow-ups: ours says it once */
    int rc = snd_pcm_open(&pcm, dev, SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK);
    snd_lib_error_set_handler(NULL);
    if (rc < 0) {
        fprintf(stderr, "%s: sound: %s: %s\n", S.tag, dev, snd_strerror(rc));
        return rc;
    }
    snd_pcm_uframes_t period = 0;
    if ((rc = set_params(pcm, rate, channels, &period)) < 0) {
        fprintf(stderr, "%s: sound: %s: %u Hz %u channels 16-bit: %s\n", S.tag, dev, rate, channels, snd_strerror(rc));
        snd_pcm_close(pcm);
        return rc;
    }
    S.pcm = pcm;
    S.ch = channels;
    S.period = period;
    S.xruns = 0;
    snprintf(S.dev, sizeof S.dev, "%s", dev);
    return 0;
}

int alsa_out_init(const char *tag, const char *conn, int env_only)
{
    if (tag) S.tag = tag;
    snprintf(S.conn, sizeof S.conn, "%s", conn ? conn : "");
    S.env_only = env_only;
    char dev[128], why[192];
    int own = choose(dev, sizeof dev, why, sizeof why);
    if (own < 0) return 0;
    if (open_dev(dev, 48000, 2) < 0) {
        /* A monitor plugged in later brings its port's sound: the device
         * is chosen and opened again whenever a camera is to be heard. */
        if (own) fprintf(stderr, "%s: sound: %s does not open now; tried again when a camera is heard\n", S.tag, dev);
        return own;
    }
    fprintf(stderr, "%s: sound on %s (%s%s%s), %lu-frame periods\n", S.tag, dev, why, S.conn[0] ? "; screen on " : "",
            S.conn, (unsigned long)S.period);
    alsa_out_close();
    return 1;
}

int alsa_out_set_volume(unsigned volume, int mute)
{
    __atomic_store_n(&S.gain, alsa_gain_q8(volume, mute), __ATOMIC_RELAXED);
    return 0;
}

int alsa_out_open(unsigned rate, unsigned channels)
{
    alsa_out_close();
    char dev[128], why[192];
    if (channels < 1 || channels > 8 || choose(dev, sizeof dev, why, sizeof why) < 0) return -1;
    return open_dev(dev, rate, channels) < 0 ? -1 : 0;
}

/* All `n` frames of `p` into the card, waiting for room. */
static int put(const int16_t *p, snd_pcm_uframes_t n)
{
    uint64_t moved_at = now_ms();
    while (n) {
        snd_pcm_sframes_t w = snd_pcm_writei(S.pcm, p, n);
        if (w > 0) {
            p += (size_t)w * S.ch;
            n -= (snd_pcm_uframes_t)w;
            moved_at = now_ms();
            continue;
        }
        if (w == -EAGAIN || w == 0) {
            if (now_ms() - moved_at >= STUCK_MS) {
                fprintf(stderr, "%s: sound: %s took nothing for %d ms\n", S.tag, S.dev, STUCK_MS);
                return -1;
            }
            snd_pcm_wait(S.pcm, PERIOD_US / 1000);
            continue;
        }
        /* An underrun (the camera's sound late), a suspend, a signal:
         * prepared again, the frames go on. */
        if (w == -EPIPE) ++S.xruns;
        if (snd_pcm_recover(S.pcm, (int)w, 1) < 0) {
            fprintf(stderr, "%s: sound: %s: %s\n", S.tag, S.dev, snd_strerror((int)w));
            return -1;
        }
    }
    return 0;
}

int alsa_out_write(const int16_t *pcm, unsigned frames)
{
    if (!S.pcm) return -1;
    unsigned gain = __atomic_load_n(&S.gain, __ATOMIC_RELAXED);
    if (gain >= 256) return put(pcm, frames) < 0 ? -1 : (int)frames;  /* full volume: the core's buffer itself */
    int16_t tmp[2048];                                                  /* 21 ms of 48 kHz stereo */
    unsigned chunk = (unsigned)(sizeof tmp / sizeof tmp[0]) / S.ch;
    for (unsigned done = 0; done < frames; ) {
        unsigned n = frames - done < chunk ? frames - done : chunk;
        alsa_scale(tmp, pcm + (size_t)done * S.ch, (size_t)n * S.ch, gain);
        if (put(tmp, n) < 0) return -1;
        done += n;
    }
    return (int)frames;
}

void alsa_out_close(void)
{
    if (!S.pcm) return;
    /* dropped, not drained: what is left is a fraction of a second of a
     * camera no longer wanted, and a drain would hold the stop. */
    snd_pcm_drop(S.pcm);
    snd_pcm_close(S.pcm);
    S.pcm = NULL;
    if (S.xruns) fprintf(stderr, "%s: sound: %s ran dry %u times\n", S.tag, S.dev, S.xruns);
}
