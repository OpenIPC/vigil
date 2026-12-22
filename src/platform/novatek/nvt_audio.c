/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nvt_audio.c — the sound of a camera (hal_audio.h) on Novatek's
 * playback devices: every one the board has, the same PCM on each.
 *
 * Each device takes 16-bit mono at its own rate. The core hands mono at
 * the rate hal_audio_pick chose (a device's: the camera's own where a
 * device plays at it, so a stock camera's 8 kHz G.711 is not converted
 * at all on NA51068), the volume is applied here (a gain, nvt_ao_gain;
 * the drivers' own volume stays at "unchanged"), and the core's
 * resampler converts it for any device at another rate, once a rate.
 *
 * NA51068 (open_nvt_audio / open_kflow_audio, /dev/nvt_audev): the
 * engine is set up with the board's own slots (AU_DEV_GET_DRV_CONFIG,
 * the device tree's audio rows, then AU_DEV_INIT_DSP, which a running
 * engine answers with 0), and PCM goes in by write() after
 * AU_DEV_SET_PLAYBACK_CH. Every playback device takes the record rate
 * (8 kHz on the boards); the HDMI one (SSP6) is multiplied up by the
 * engine (x6, linear). A write takes what fits in the device's ring of
 * 16 periods (40 ms each) and never waits, so the HDMI device (its SSP
 * the clock master: it always plays) paces the writer, held to
 * AHEAD_MS in front of the wall clock: the ring would otherwise hold
 * half a second of sound behind the picture (the ring: 640 ms). The other device is the
 * TDM port of the analog decoders (SSP1, a slave of their clock), whose
 * DAC is the board's line out: its chips' audio is set up for it
 * (nvt_cap_audio_out: the vendor driver's sequence), and what does not
 * fit there is dropped, never waited for.
 *
 * NA51103 (open_kflow_audio, HDAL's audioout): the TX devices
 * kflow_audioio lists (/proc/videograph/kflow_audioio/vg_info): DAI5,
 * the HDMI port, at 48 kHz, and DAI0, an I2S port at 8 kHz that on the
 * Xiongmai NVRs feeds the ES8310 codec behind the line out jack (its
 * start-up sequence run once through open_XmEs8310's /dev/xm_es8310,
 * as the stock application does). PCM goes in as jobs of FRAME_MS
 * (hd_audioout_push_in_buf, NBUF blocks of HDAL's user pool each);
 * the library holds four in flight a device and its push waits for
 * room, which paces the writer on the HDMI device.
 *
 * An output that fails or takes nothing is left out alone, the others
 * playing on (nvt_audio_pcm.h, "each output's health"); the core hears of
 * it (a write's -1: it closes and opens all again later) only when none
 * is left.
 *
 * HDMI: the television hears it only with an nvt_hdmi20 that sends audio
 * packets (OpenIPC/opennovatek#41: to an HDMI sink whose EDID takes 48 kHz
 * stereo, the mono played on both channels); before that the HDMI devices
 * play into the transmitter and nothing reaches the sink. The line outs do
 * not depend on it. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>

#include "hdal.h"

#include "hal_audio.h"
#include "nvt_audio_pcm.h"
#include "nvt_cap.h"
#include "nvt_hal.h"
#include "resample.h"

#define NVT_NA51068 (HD_VIDEOOUT_MAX_IN == 32)

#define CONV_MAX  (CHUNK * 6 + 16)   /* a block at a device's rate: up to x6 (8 kHz in, 48 kHz HDMI) */
#define DEVS_MAX  4
#define CHUNK     480               /* the core's frames converted at a time: 10 ms at 48 kHz, 60 at 8 */
#define AHEAD_MS  120               /* NA51068: written ahead of the clock at most */
#define FRAME_MS  40                /* NA51103: a job's PCM */
#define NBUF      8                 /* NA51103: jobs' buffers a device (the library keeps 4 in flight) */
#define PUSH_MS   500               /* NA51103: a push waits for room at most */

typedef struct {
    nvt_ao_dev_t d;
    nvt_ao_health_t h;
    resampler_t *rs;                /* 48 kHz mono to d.rate; NULL at 48 kHz */
    unsigned long long frames;      /* written, at d.rate */
    unsigned long long dropped;
    /* NA51103 */
    HD_PATH_ID path;
    int        hd_dev;              /* HDAL's audioout device: its place in kflow's list */
    HD_COMMON_MEM_VB_BLK blk[NBUF]; /* a job's buffer each: ms reserves a block, not a part of one */
    UINTPTR    pa[NBUF];
    uint8_t   *va[NBUF];
    unsigned   bytes;               /* a block's */
    unsigned   frame_n;             /* samples a job */
    unsigned   fill;                /* samples in the job being filled */
    unsigned   cur;                 /* its buffer */
} out_t;

static struct {
    pthread_mutex_t lock;           /* volume, mute; the open state for set_volume */
    unsigned volume;
    int      mute;
    unsigned gain;                  /* nvt_ao_gain of the two */
    int      up;
    out_t    o[DEVS_MAX];
    int      n;
    int      pace;                  /* the output whose room paces the writer; -1 every one down */
    int16_t  mono[CHUNK];
    /* per output, its block at its rate; outputs of one rate share the
     * first one's (its resampler alone runs: NA51068's two devices both
     * take 8 kHz, converted once) */
    int16_t  conv[DEVS_MAX][CONV_MAX];
    unsigned in_rate, in_ch;        /* what the core writes (hal_audio_open) */
    unsigned chunk;                 /* its frames a block: CHUNK, less where a device's rate is over 6 x it */
    int      same[DEVS_MAX];        /* the output whose block this one plays */
    int      told;
    int      quiet;                 /* an output tried again: what fails was said when it went down */
    /* NA51068 */
    int      fd;                    /* /dev/nvt_audev */
    int      cur_dev;               /* the engine's current playback device, -1 unknown */
    struct timespec t0;             /* the pacing device's frames counted from */
    unsigned long long t0_frames;
    /* NA51103 */
    int      hd_up;                 /* hd_audioout_init done */
    int      codec_done;            /* the ES8310 set up this run: 1, -1 not there or refused, 0 not tried */
} g_ao = { .lock = PTHREAD_MUTEX_INITIALIZER, .volume = 80, .fd = -1, .cur_dev = -1 };

/* The device nodes this family plays through: hal_caps' audio_out. */
int nvt_audio_available(void)
{
    return access(NVT_NA51068 ? "/dev/nvt_audev" : "/dev/kflow_audioio", R_OK | W_OK) == 0;
}

int hal_audio_set_volume(unsigned volume, int mute)
{
    if (!nvt_audio_available()) return -1;
    pthread_mutex_lock(&g_ao.lock);
    g_ao.volume = volume > 100 ? 100 : volume;
    g_ao.mute = mute;
    g_ao.gain = nvt_ao_gain(g_ao.volume, mute);
    pthread_mutex_unlock(&g_ao.lock);
    fprintf(stderr, "novatek: sound volume %u%s\n", volume > 100 ? 100 : volume, mute || !volume ? ", muted" : "");
    return 0;
}

static unsigned gain_now(void)
{
    pthread_mutex_lock(&g_ao.lock);
    unsigned g = g_ao.gain;
    pthread_mutex_unlock(&g_ao.lock);
    return g;
}

static long long ms_since(const struct timespec *t)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - t->tv_sec) * 1000LL + (now.tv_nsec - t->tv_nsec) / 1000000;
}

static long long clock_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * 1000LL + now.tv_nsec / 1000000 + 1;     /* never 0 */
}

static void sleep_ms(unsigned ms) { nanosleep(&(struct timespec){ ms / 1000, (long)(ms % 1000) * 1000000L }, NULL); }

/* The Xiongmai boards' ES8310 codec (open_XmEs8310 on NA51103, open_es8310
 * on the NA51068 NBD board): XM_ES8310_INIT, _IO('H', 2), the only call
 * the stock application makes. No node: no such codec. */
static int es8310_init(void)
{
    static const char *const nodes[] = { "/dev/xm_es8310", "/dev/ES8310dev" };
    if (g_ao.codec_done) return g_ao.codec_done > 0;
    g_ao.codec_done = -1;
    for (size_t i = 0; i < sizeof nodes / sizeof nodes[0]; ++i) {
        int fd = open(nodes[i], O_RDWR);
        if (fd < 0) continue;
        int r = ioctl(fd, _IO('H', 2));
        fprintf(stderr, "novatek: ES8310 codec (line out) set up through %s%s%s\n", nodes[i], r ? ": " : "",
                r ? strerror(errno) : "");
        close(fd);
        g_ao.codec_done = !r;       /* refused: tried again as the line out opens again */
        return !r;
    }
    return 0;
}

/* ---- NA51068: /dev/nvt_audev -------------------------------------------------------- */

/* AU_DEV_* of open_kflow_audio (magic 'f'), restated: the SDK's
 * dsp_init_parm_t is 13 arrays of the four slots and a length, 212 bytes */
typedef struct {
    int ssp[4], rec_en[4], pb_en[4], chan[4], size[4], rate[4], sspclk[4], bclk[4], master[4];
    int ratio[4], lv_ch[4], chmap[4], stereo[4];
    int param_len;
} au68_init_t;
#define AU68_INIT_DSP        _IOWR('f', 13, au68_init_t)
#define AU68_GET_DRV_CONFIG  _IOWR('f', 16, au68_init_t)
#define AU68_SET_PLAYBACK_CH _IOWR('f', 10, int)

static int a68_open(void)
{
    au68_init_t c;
    g_ao.fd = open("/dev/nvt_audev", O_RDWR | O_CLOEXEC);
    if (g_ao.fd < 0) {
        if (!g_ao.told) fprintf(stderr, "novatek: /dev/nvt_audev: %s\n", strerror(errno));
        return -1;
    }
    memset(&c, 0, sizeof c);
    if (ioctl(g_ao.fd, AU68_GET_DRV_CONFIG, &c) < 0 || ioctl(g_ao.fd, AU68_INIT_DSP, &c) < 0) {
        if (!g_ao.told) fprintf(stderr, "novatek: the audio engine will not start: %s\n", strerror(errno));
        goto fail;
    }
    nvt_ao_dev_t d[DEVS_MAX];
    int n = nvt_ao_slots(c.ssp, c.pb_en, c.rate, d, DEVS_MAX);
    for (int i = 0; i < n; ++i) {
        out_t *o = &g_ao.o[g_ao.n];
        memset(o, 0, sizeof *o);
        o->d = d[i];
        if (d[i].rate != g_ao.in_rate && !(o->rs = resample_new(g_ao.in_rate, d[i].rate, 1, 1))) continue;
        /* the line out: the analog decoders' DAC (the DVRs), or an ES8310
         * (the NBD NVR) */
        if (!d[i].hdmi && nvt_cap_audio_out() <= 0 && !es8310_init())
            fprintf(stderr, "novatek: playback device %d: no decoder or codec audio set up, the line out may "
                            "stay silent\n", d[i].dev);
        ++g_ao.n;
    }
    if (!g_ao.n) {
        if (!g_ao.told) fprintf(stderr, "novatek: the audio engine has no playback device\n");
        goto fail;
    }
    g_ao.cur_dev = -1;
    clock_gettime(CLOCK_MONOTONIC, &g_ao.t0);
    g_ao.t0_frames = 0;
    return 0;
fail:
    close(g_ao.fd);
    g_ao.fd = -1;
    return -1;
}

/* Bytes the device took, or -1. */
static int a68_put(out_t *o, const int16_t *pcm, unsigned n)
{
    if (g_ao.cur_dev != o->d.dev) {
        int dev = o->d.dev;
        if (ioctl(g_ao.fd, AU68_SET_PLAYBACK_CH, &dev) < 0) return -1;
        g_ao.cur_dev = dev;
    }
    ssize_t w = write(g_ao.fd, pcm, (size_t)n * 2);
    return w < 0 ? -1 : (int)w;
}

/* One block of mono PCM at the device's rate. The pacing device waits
 * for room (and for the clock: AHEAD_MS); the others take what fits. -1:
 * a write failed; else *taken and *refused, its samples, and *waited, ms
 * waited for room in vain. */
static int a68_write(out_t *o, int pace, const int16_t *pcm, unsigned n, unsigned *taken, unsigned *refused,
                     unsigned *waited)
{
    if (pace) {
        /* fallen behind (an underrun, a pause of the stream): count from now */
        long long el = ms_since(&g_ao.t0);
        long long ahead = (long long)((g_ao.t0_frames * 1000) / o->d.rate) - el;
        if (ahead < 0) {
            clock_gettime(CLOCK_MONOTONIC, &g_ao.t0);
            g_ao.t0_frames = 0;
        } else if (ahead > AHEAD_MS) {
            sleep_ms((unsigned)(ahead - AHEAD_MS));
        }
    }
    unsigned done = 0;
    for (int idle = 0; done < n;) {
        int w = a68_put(o, pcm + done, n - done);
        if (w < 0) return -1;
        done += (unsigned)w / 2;
        if (w > 0) {
            idle = 0;
            continue;
        }
        if (!pace || idle >= 100) break;    /* a second without room: the device is stuck */
        ++idle;
        sleep_ms(10);
        *waited = (unsigned)idle * 10;
    }
    o->frames += done;
    o->dropped += n - done;
    if (pace) g_ao.t0_frames += done;
    *taken = done;
    *refused = n - done;
    return 0;
}

/* ---- NA51103: HDAL audioout ----------------------------------------------------------- */

static void a03_close_out(out_t *o)
{
    if (o->path) {
        hd_audioout_stop(o->path);
        hd_audioout_close(o->path);
        o->path = 0;
    }
    for (int b = 0; b < NBUF; ++b) {
        if (o->va[b]) hd_common_mem_munmap(o->va[b], o->bytes);
        if (o->blk[b] != HD_COMMON_MEM_VB_INVALID_BLK) hd_common_mem_release_block(o->blk[b]);
        o->va[b] = NULL;
        o->blk[b] = HD_COMMON_MEM_VB_INVALID_BLK;
    }
}

static int a03_open_out(out_t *o)
{
    unsigned dev = (unsigned)o->hd_dev;
    for (int b = 0; b < NBUF; ++b) o->blk[b] = HD_COMMON_MEM_VB_INVALID_BLK;
    HD_RESULT r = hd_audioout_open(HD_AUDIOOUT_IN(dev, 0), HD_AUDIOOUT_OUT(dev, 0), &o->path);
    if (r != HD_OK) {
        o->path = 0;
        if (!g_ao.quiet) fprintf(stderr, "novatek: audioout %u: open: %d\n", dev, r);
        return -1;
    }
    /* the input's rate first: the output's alone would be converted from
     * the library's default input rate (8 kHz) */
    HD_AUDIOOUT_IN in = { .sample_rate = o->d.rate };
    HD_AUDIOOUT_OUT out = { .sample_rate = o->d.rate, .sample_bit = HD_AUDIO_BIT_WIDTH_16,
                            .mode = HD_AUDIO_SOUND_MODE_MONO };
    HD_AUDIOOUT_VOLUME vol = { 50 };   /* the kernel's "unchanged": the gain is ours */
    if ((r = hd_audioout_set(o->path, HD_AUDIOOUT_PARAM_IN, &in)) != HD_OK ||
        (r = hd_audioout_set(o->path, HD_AUDIOOUT_PARAM_OUT, &out)) != HD_OK ||
        (r = hd_audioout_set(o->path, HD_AUDIOOUT_PARAM_VOLUME, &vol)) != HD_OK ||
        (r = hd_audioout_start(o->path)) != HD_OK) {
        if (!g_ao.quiet) fprintf(stderr, "novatek: audioout %u: set-up: %d\n", dev, r);
        a03_close_out(o);
        return -1;
    }
    o->frame_n = o->d.rate * FRAME_MS / 1000;
    /* blocks of HDAL's user pool: the jobs' input goes through ms, which
     * refuses a buffer of hd_common_mem_alloc's ("Reserve pa ... fail") */
    o->bytes = (o->frame_n * 2 + 4095) & ~4095u;
    for (int b = 0; b < NBUF; ++b) {
        o->blk[b] = hd_common_mem_get_block(HD_COMMON_MEM_USER_BLK, o->bytes, DDR_ID0);
        o->pa[b] = o->blk[b] != HD_COMMON_MEM_VB_INVALID_BLK ? hd_common_mem_blk2pa(o->blk[b]) : 0;
        o->va[b] = o->pa[b] ? hd_common_mem_mmap(HD_COMMON_MEM_MEM_TYPE_NONCACHE, o->pa[b], o->bytes) : NULL;
        if (!o->va[b]) {
            if (!g_ao.quiet)
                fprintf(stderr, "novatek: audioout %u: no %u-byte block of HDAL's user pool\n", dev, o->bytes);
            a03_close_out(o);
            return -1;
        }
    }
    o->fill = o->cur = 0;
    return 0;
}

static int a03_open(void)
{
    char text[2048];
    FILE *f = fopen("/proc/videograph/kflow_audioio/vg_info", "r");
    size_t len = f ? fread(text, 1, sizeof text - 1, f) : 0;
    if (f) fclose(f);
    text[len] = 0;
    nvt_ao_dev_t d[DEVS_MAX];
    int n = nvt_ao_vg_info(text, d, DEVS_MAX);
    if (!n) {
        if (!g_ao.told) fprintf(stderr, "novatek: kflow_audioio lists no playback device\n");
        return -1;
    }
    if (!g_ao.hd_up) {
        HD_RESULT r = hd_audioout_init();
        if (r != HD_OK) {
            if (!g_ao.told) fprintf(stderr, "novatek: hd_audioout_init: %d\n", r);
            return -1;
        }
        g_ao.hd_up = 1;
    }
    int opened = 0;
    for (int i = 0; i < n; ++i) {
        out_t *o = &g_ao.o[g_ao.n];
        memset(o, 0, sizeof *o);
        o->d = d[i];
        o->hd_dev = i;              /* the platform information lists them in vg_info's order */
        if (d[i].rate != g_ao.in_rate && !(o->rs = resample_new(g_ao.in_rate, d[i].rate, 1, 1))) continue;
        if (!d[i].hdmi) es8310_init();
        /* one that does not open is kept, down: tried again while the others play */
        if (a03_open_out(o) < 0) nvt_ao_fail(&o->h, clock_ms());
        else ++opened;
        ++g_ao.n;
    }
    return opened ? 0 : -1;
}

/* One block of mono PCM into jobs; a full job pushed. The pacing device
 * waits for room, the others drop a job there is none for. Answers as
 * a68_write's (nothing taken nor refused while a job fills). */
static int a03_write(out_t *o, int pace, const int16_t *pcm, unsigned n, unsigned *taken, unsigned *refused,
                     unsigned *waited)
{
    while (n) {
        unsigned k = o->frame_n - o->fill;
        if (k > n) k = n;
        memcpy(o->va[o->cur] + (size_t)o->fill * 2, pcm, (size_t)k * 2);
        o->fill += k, pcm += k, n -= k;
        if (o->fill < o->frame_n) break;
        HD_AUDIO_FRAME f;
        memset(&f, 0, sizeof f);
        f.sign = MAKEFOURCC('A', 'F', 'R', 'M');
        f.ddr_id = DDR_ID0;
        f.size = o->frame_n * 2;
        f.phy_addr[0] = o->pa[o->cur];
        f.blk = o->blk[o->cur];
        f.bit_width = HD_AUDIO_BIT_WIDTH_16;
        f.sound_mode = HD_AUDIO_SOUND_MODE_MONO;
        f.sample_rate = o->d.rate;
        HD_RESULT r = hd_audioout_push_in_buf(o->path, &f, pace ? PUSH_MS : 0);
        o->fill = 0;
        if (r == HD_OK) {
            o->cur = (o->cur + 1) % NBUF;
            o->frames += o->frame_n;
            *taken += o->frame_n;
            *waited = 0;
        } else if (r == HD_ERR_TIMEDOUT) {
            o->dropped += o->frame_n;       /* the buffer is free: reused */
            *refused += o->frame_n;
            if (pace) *waited += PUSH_MS;
        } else {
            if (o->h.state == NVT_AO_UP) fprintf(stderr, "novatek: audioout %d: push: %d\n", o->d.dev, r);
            return -1;
        }
    }
    return 0;
}

/* ---- hal_audio.h ----------------------------------------------------------------------- */

/* The board's playback devices, for hal_audio_pick before an output is
 * open: read once (the device tree's slots, kflow_audioio's list). */
static nvt_ao_dev_t g_devs[DEVS_MAX];
static int          g_ndev = -1;

static void devs_probe(void)
{
    if (g_ndev >= 0) return;
    g_ndev = 0;
    if (NVT_NA51068) {
        au68_init_t c;
        int fd = open("/dev/nvt_audev", O_RDWR | O_CLOEXEC);
        memset(&c, 0, sizeof c);
        if (fd >= 0 && ioctl(fd, AU68_GET_DRV_CONFIG, &c) == 0) g_ndev = nvt_ao_slots(c.ssp, c.pb_en, c.rate, g_devs, DEVS_MAX);
        if (fd >= 0) close(fd);
        return;
    }
    char text[2048];
    FILE *f = fopen("/proc/videograph/kflow_audioio/vg_info", "r");
    size_t len = f ? fread(text, 1, sizeof text - 1, f) : 0;
    if (f) fclose(f);
    text[len] = 0;
    g_ndev = nvt_ao_vg_info(text, g_devs, DEVS_MAX);
}

/* NA51068: every device takes the record rate, 8 kHz mono, which is a
 * stock camera's G.711 as it comes (the engine multiplies it x6 for
 * HDMI). NA51103: an 8 kHz camera as it comes for the 8 kHz line out
 * and x6 here for HDMI's 48 kHz; a 48 kHz camera as it comes for HDMI,
 * decimated here for the line out; another rate converted once by the
 * core to HDMI's 48 kHz (nvt_ao_pick). */
void hal_audio_pick(unsigned src_rate, unsigned src_channels, unsigned *rate, unsigned *channels)
{
    (void)src_channels;
    devs_probe();
    nvt_ao_pick(g_devs, g_ndev, src_rate, rate, channels);
}

static const char *out_name(const out_t *o) { return o->d.hdmi ? "HDMI" : "line out"; }

/* The output that paces the writer, chosen again as they fail and come
 * back; NA51068's clock counted from now for a new one. */
static void pace_pick(void)
{
    const nvt_ao_dev_t *d[DEVS_MAX];
    const nvt_ao_health_t *h[DEVS_MAX];
    for (int i = 0; i < g_ao.n; ++i) {
        d[i] = &g_ao.o[i].d;
        h[i] = &g_ao.o[i].h;
    }
    int p = nvt_ao_pacer(d, h, g_ao.n);
    if (p == g_ao.pace) return;
    g_ao.pace = p;
    clock_gettime(CLOCK_MONOTONIC, &g_ao.t0);
    g_ao.t0_frames = 0;
}

static void out_down(out_t *o, const char *why)
{
    fprintf(stderr, "novatek: %s (playback device %d) %s; left out, tried again every %d s\n", out_name(o), o->d.dev, why,
            NVT_AO_RETRY_MS / 1000);
}

/* The outputs that are down and due, opened again (NA51068's devices
 * share one descriptor: only written to again). */
static void outs_retry(void)
{
    long long now = clock_ms();
    for (int i = 0; i < g_ao.n; ++i) {
        out_t *o = &g_ao.o[i];
        if (!nvt_ao_due(&o->h, now)) continue;
        if (NVT_NA51068) {
            g_ao.cur_dev = -1;
        } else {
            a03_close_out(o);
            if (!o->d.hdmi) es8310_init();
            g_ao.quiet = 1;
            int rc = a03_open_out(o);
            g_ao.quiet = 0;
            if (rc < 0) {
                nvt_ao_fail(&o->h, now);
                continue;
            }
        }
        nvt_ao_trial(&o->h, now);
    }
}

/* One block to output `o`; one that fails is left out from here on. */
static void out_write(out_t *o, int pace, const int16_t *pcm, unsigned n)
{
    unsigned taken = 0, refused = 0, waited = 0;
    int rc = NVT_NA51068 ? a68_write(o, pace, pcm, n, &taken, &refused, &waited)
                         : a03_write(o, pace, pcm, n, &taken, &refused, &waited);
    if (rc < 0) {
        if (nvt_ao_fail(&o->h, clock_ms())) out_down(o, "failed");
        return;
    }
    switch (nvt_ao_wrote(&o->h, clock_ms(), waited, taken, refused, o->d.rate)) {
    case NVT_AO_FAILED: out_down(o, "takes no sound"); break;
    case NVT_AO_BACK: fprintf(stderr, "novatek: %s (playback device %d) plays again\n", out_name(o), o->d.dev); break;
    }
}

int hal_audio_open(unsigned rate, unsigned channels)
{
    if (rate < 8000 || rate > 192000 || channels < 1 || channels > 2) return -1;
    if (g_ao.up && rate == g_ao.in_rate && channels == g_ao.in_ch) return 0;
    if (g_ao.up) hal_audio_close();
    g_ao.in_rate = rate;
    g_ao.in_ch = channels;
    g_ao.n = 0;
    g_ao.pace = -1;
    pthread_mutex_lock(&g_ao.lock);
    g_ao.gain = nvt_ao_gain(g_ao.volume, g_ao.mute);
    pthread_mutex_unlock(&g_ao.lock);
    int rc = NVT_NA51068 ? a68_open() : a03_open();
    if (rc < 0) {
        for (int i = 0; i < g_ao.n; ++i) resample_free(g_ao.o[i].rs);
        g_ao.n = 0;
        if (!g_ao.told) fprintf(stderr, "novatek: no sound output\n");
        g_ao.told = 1;
        return -1;
    }
    for (int i = 0; i < g_ao.n; ++i) {
        g_ao.same[i] = i;
        for (int j = 0; j < i; ++j)
            if (g_ao.o[j].d.rate == g_ao.o[i].d.rate) {
                g_ao.same[i] = j;
                break;
            }
    }
    g_ao.chunk = CHUNK;
    for (int i = 0; i < g_ao.n; ++i) {
        unsigned c = (unsigned)(((unsigned long long)(CONV_MAX - 16) * rate) / g_ao.o[i].d.rate);
        if (c < g_ao.chunk) g_ao.chunk = c ? c : 1;
    }
    g_ao.told = 0;
    g_ao.up = 1;
    pace_pick();
    for (int i = 0; i < g_ao.n; ++i)
        if (g_ao.o[i].h.state == NVT_AO_DOWN) out_down(&g_ao.o[i], "did not open");
        else fprintf(stderr, "novatek: sound on playback device %d (%s), %u Hz mono%s%s\n", g_ao.o[i].d.dev,
                out_name(&g_ao.o[i]),
                g_ao.o[i].d.rate, g_ao.o[i].rs ? ", converted here" : ", as it comes",
                i == g_ao.pace ? ", paces the writer" : "");
    return 0;
}

int hal_audio_write(const int16_t *pcm, unsigned frames)
{
    if (!g_ao.up) return -1;
    outs_retry();
    pace_pick();
    unsigned gain = gain_now(), done = 0;
    while (done < frames) {
        if (g_ao.pace < 0) return done ? (int)done : -1;    /* every output down */
        unsigned n = frames - done < g_ao.chunk ? frames - done : g_ao.chunk;
        if (g_ao.in_ch == 2) nvt_ao_mono(pcm + 2 * done, n, gain, g_ao.mono);
        else nvt_ao_gain_mono(pcm + done, n, gain, g_ao.mono);
        unsigned len[DEVS_MAX];
        for (int i = 0; i < g_ao.n; ++i)
            if (g_ao.same[i] == i && g_ao.o[i].rs)
                len[i] = (unsigned)resample_run(g_ao.o[i].rs, g_ao.mono, n, g_ao.conv[i], CONV_MAX);
        /* the pacing device last: the others are filled before it waits */
        int pace = g_ao.pace;
        for (int k = 0; k < g_ao.n; ++k) {
            int i = (pace + 1 + k) % g_ao.n, s = g_ao.same[i];
            out_t *o = &g_ao.o[i];
            if (o->h.state == NVT_AO_DOWN) continue;
            const int16_t *src = o->rs ? g_ao.conv[s] : g_ao.mono;
            unsigned m = o->rs ? len[s] : n;
            if (m) out_write(o, i == pace, src, m);
        }
        pace_pick();
        done += n;
    }
    return (int)done;
}

void hal_audio_close(void)
{
    if (!g_ao.up) return;
    for (int i = 0; i < g_ao.n; ++i) {
        out_t *o = &g_ao.o[i];
        fprintf(stderr, "novatek: sound off on playback device %d: %llu frames played, %llu dropped\n", o->d.dev,
                o->frames, o->dropped);
        if (!NVT_NA51068) a03_close_out(o);
        resample_free(o->rs);
        o->rs = NULL;
    }
    if (g_ao.fd >= 0) {
        /* the engine stays set up (another INIT_DSP finds it running);
         * what was written plays out, then the engine plays silence */
        close(g_ao.fd);
        g_ao.fd = -1;
    }
    g_ao.n = 0;
    g_ao.up = 0;
}

/* No audio input vigil uses on these boards (hal_caps' audio_in 0). */
int  hal_audio_in_open(unsigned rate) { (void)rate; return -1; }
int  hal_audio_in_read(int16_t *pcm, unsigned frames, int timeout_ms) { (void)pcm, (void)frames, (void)timeout_ms; return -1; }
void hal_audio_in_close(void) {}
