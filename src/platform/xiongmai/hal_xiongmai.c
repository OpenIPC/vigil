/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_xiongmai.c — Xiongmai NVRs (XM8536D) on OpenIPC with openxiongmai's
 * open modules: the screen on HDMI and VGA (open_vo: vo_out.c) and one
 * camera's sound on HDMI and the line out (open_i2s, open_acodec).
 *
 * No decoder yet, so no picture in the tiles: the cameras are recorded,
 * listened to and set up on the screen (docs/platforms/xiongmai.md). The
 * mosaic (src/platform/drm/mosaic.c) keeps the tiles and paints them black.
 *
 * Snapshot of the video layer: SIGUSR1 saves the next flipped mosaic as
 * raw NV12 into $VIGIL_SNAPSHOT (mosaic.c's default name otherwise).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "hal.h"
#include "hal_analog.h"
#include "hal_audio.h"
#include "hal_capture.h"
#include "hal_decoder.h"
#include "hal_display.h"
#include "hal_zero.h"
#include "kms.h"
#include "mosaic.h"
#include "vo_out.h"

#define MAX_CH     9                    /* up to 3x3 */
#define COMPOSE_HZ 30

static const hal_caps_t g_caps = {
    .name = "xiongmai", .display = 1,
    .max_channels = MAX_CH,
    .audio_out = 1,
};

static int g_up;

const hal_caps_t *hal_caps(void) { return &g_caps; }

/* ---- the mosaic's engine: the CPU ---------------------------------------------------- */

static void cpu_clear(int buf, const vg_rect_t *r)
{
    kms_buf_t *b = kms_mosaic_buf(buf);
    for (int y = 0; y < r->h; ++y)
        memset(b->map + (size_t)(r->y + y) * b->pitch + r->x, 16, (size_t)r->w);
    uint8_t *uv = b->map + (size_t)b->pitch * b->height;
    for (int y = 0; y < r->h / 2; ++y)
        memset(uv + (size_t)(r->y / 2 + y) * b->pitch + (r->x & ~1), 128, (size_t)r->w);
}

/* Nothing puts a picture in (mosaic_put): only the clearing runs. */
static const mosaic_ops_t k_cpu = { .clear = cpu_clear };

/* ---- platform ---------------------------------------------------------------------- */

int hal_init(unsigned w, unsigned h, const vg_mode_t *out)
{
    if (vo_out_open(w, h, out) < 0) return -1;
    if (mosaic_start(&k_cpu, MAX_CH, w, h, COMPOSE_HZ) < 0) {
        vo_out_close();
        return -1;
    }
    g_up = 1;
    return 0;
}

static int g_keep_screen;

void hal_keep_screen(void) { g_keep_screen = 1; }

void hal_shutdown(void)
{
    if (g_up) mosaic_stop();
    g_up = 0;
    if (!g_keep_screen) vo_out_close();
}

/* ---- decoder: none yet --------------------------------------------------------------- */

int  hal_dec_open(int ch, vg_codec_t codec, const vg_stream_info_t *si) { (void)ch; (void)codec; (void)si; return -1; }
int  hal_dec_send(int ch, const vg_au_t *au) { (void)ch; (void)au; return -1; }
void hal_dec_reset(int ch) { (void)ch; }
void hal_dec_close(int ch) { (void)ch; }
void hal_dec_stats(hal_dec_stats_t *out) { *out = (hal_dec_stats_t){ 0, 0, -1, -1 }; }
int hal_dec_still(vg_codec_t codec, const vg_stream_info_t *si, const vg_au_t *key, int timeout_ms, hal_pic_t *pic,
                  char *why, size_t cap)
{
    (void)codec, (void)si, (void)key, (void)timeout_ms, (void)pic;
    snprintf(why, cap, "this platform decodes nothing");
    return -1;
}

/* ---- capture: none (an NVR) ---------------------------------------------------------- */

int  hal_cap_start(int in, int ch, hal_cap_cb cb, void *user) { (void)in; (void)ch; (void)cb; (void)user; return -1; }
void hal_cap_stop(int in) { (void)in; }
int  hal_cap_signal(int in) { (void)in; return 0; }
int  hal_cap_sub_start(int in, hal_cap_cb cb, void *user) { (void)in; (void)cb; (void)user; return -1; }
void hal_cap_sub_stop(int in) { (void)in; }
void hal_cap_status(int in, hal_cap_status_t *st) { (void)in; *st = (hal_cap_status_t){ 0 }; }
int  hal_cap_jpeg(int in, unsigned char **jpeg, size_t *len, int timeout_ms) { (void)in; (void)jpeg; (void)len; (void)timeout_ms; return -1; }
unsigned hal_analog_caps(int in) { (void)in; return 0; }
unsigned hal_coax_cmds(int in) { (void)in; return 0; }
int  hal_coax_protocol(int in, const char *proto, char *now, unsigned cap)
{
    (void)in; (void)proto;
    if (now && cap) now[0] = 0;
    return -1;
}
int  hal_coax_send(int in, int cmd) { (void)in; (void)cmd; return -1; }
unsigned hal_signal_caps(int in) { (void)in; return 0; }
int  hal_signal_now(int in) { (void)in; return HAL_SIG_AUTO; }
int  hal_signal_set(int in, int sig) { (void)in; (void)sig; return -1; }
int  hal_pic_set(int in, int which, int value) { (void)in; (void)which; (void)value; return -1; }
void hal_mode_set(const hal_run_mode_t *m) { (void)m; }

/* ---- display ------------------------------------------------------------------------- */

void hal_display_grab_keep(int on) { (void)on; }
int  hal_display_grab(const hal_pic_t *pic) { (void)pic; return -1; }
int  hal_display_still(int ch, hal_pic_t *pic, int timeout_ms) { (void)ch; (void)pic; (void)timeout_ms; return -1; }
/* The output's mode: the VO's own timings, the screen (the video layer
 * and the UI) scaled to whichever runs. */
int  hal_display_modes(vg_mode_t *out, int max) { return g_up ? vo_out_modes(out, max) : 0; }
void hal_display_mode(vg_mode_t *cur) { vo_out_mode(cur); }
int  hal_display_set_mode(const vg_mode_t *m) { return g_up ? vo_out_set_mode(m) : -1; }
int  hal_display_preferred(vg_mode_t *m) { (void)m; return -1; }   /* the EDID is not read */

int hal_display_set_margins(const vg_margins_t *m) { (void)m; return -1; }
int hal_display_set_picture(const vg_picture_t *p) { (void)p; return -1; }

/* ---- sound: open_i2s ------------------------------------------------------------------- */

/* /dev/hdmi takes 32 kHz stereo and /dev/ao, the codec's line out, 8 kHz
 * mono, both 16-bit and at no other rate; the core's 48 kHz comes down to
 * them here. /dev/ao sets the pace (200 ms of FIFO); /dev/hdmi, whose FIFO
 * holds 25 ms, is fed beside it and loses what it has no room for. The
 * volume is applied to the samples: the driver's ioctls only mute. */
#define AO_RATE   8000
#define HDMI_RATE 32000

static int      g_ao = -1, g_hdmi = -1;
static unsigned g_gain = 256;           /* of 256 (atomic) */
static unsigned g_ao_n, g_hdmi_at;      /* frames of 48 kHz left over */
static int      g_ao_sum;
static int16_t  g_hdmi_prev[2];

int hal_audio_set_volume(unsigned volume, int mute)
{
    if (volume > 100) volume = 100;
    /* squared: half way is a quarter as strong, about half as loud */
    __atomic_store_n(&g_gain, mute ? 0 : volume * volume * 256 / 10000, __ATOMIC_RELAXED);
    return 0;
}

int hal_audio_open(unsigned rate, unsigned channels)
{
    if (rate != 48000 || channels != 2) return -1;
    hal_audio_close();
    g_ao = open("/dev/ao", O_WRONLY | O_CLOEXEC);
    if (g_ao < 0) {
        perror("xiongmai: /dev/ao");
        return -1;
    }
    g_hdmi = open("/dev/hdmi", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    g_ao_n = g_hdmi_at = 0;
    g_ao_sum = 0;
    g_hdmi_prev[0] = g_hdmi_prev[1] = 0;
    return 0;
}

int hal_audio_write(const int16_t *pcm, unsigned frames)
{
    if (g_ao < 0) return -1;
    int gain = (int)__atomic_load_n(&g_gain, __ATOMIC_RELAXED);
    for (unsigned done = 0; done < frames; ) {
        int16_t ao[80], hd[2 * 320];
        unsigned n = frames - done < 480 ? frames - done : 480, na = 0, nh = 0;
        for (unsigned i = 0; i < n; ++i) {
            int l = pcm[2 * (done + i)] * gain >> 8, r = pcm[2 * (done + i) + 1] * gain >> 8;
            /* six frames averaged to one */
            g_ao_sum += l + r;
            if (++g_ao_n == 6) {
                ao[na++] = (int16_t)(g_ao_sum / 12);
                g_ao_n = 0;
                g_ao_sum = 0;
            }
            /* two out of three: the first as it is, the second half way
             * between the other two */
            if (g_hdmi_at == 0) {
                hd[nh++] = (int16_t)l;
                hd[nh++] = (int16_t)r;
            } else if (g_hdmi_at == 2) {
                hd[nh++] = (int16_t)((g_hdmi_prev[0] + l) / 2);
                hd[nh++] = (int16_t)((g_hdmi_prev[1] + r) / 2);
            }
            g_hdmi_prev[0] = (int16_t)l;
            g_hdmi_prev[1] = (int16_t)r;
            if (++g_hdmi_at == 3) g_hdmi_at = 0;
        }
        if (g_hdmi >= 0) {
            ssize_t lost = write(g_hdmi, hd, nh * sizeof hd[0]);
            (void)lost;
        }
        /* at most its FIFO (3200 bytes) a call: the driver takes all or waits */
        if (na && write(g_ao, ao, na * sizeof ao[0]) < 0 && errno != EINTR) {
            perror("xiongmai: /dev/ao");
            return -1;
        }
        done += n;
    }
    return (int)frames;
}

void hal_audio_close(void)
{
    if (g_ao >= 0) close(g_ao);
    if (g_hdmi >= 0) close(g_hdmi);
    g_ao = g_hdmi = -1;
}

/* No microphone yet. */
int  hal_audio_in_open(unsigned rate) { (void)rate; return -1; }
int  hal_audio_in_read(int16_t *pcm, unsigned frames, int timeout_ms) { (void)pcm; (void)frames; (void)timeout_ms; return -1; }
void hal_audio_in_close(void) {}

int hal_buzzer(int on) { (void)on; return -1; }

/* ---- the zero channel in hardware: none (no encoder on an NVR) ------------------------- */

void hal_zero_caps(hal_zero_caps_t *c)
{
    memset(c, 0, sizeof *c);
    c->why = "the XM8536D has no video encoder";
}

int hal_zero_start(const hal_zero_cfg_t *cfg, hal_cap_cb cb, void *user, char *why, size_t cap)
{
    (void)cfg, (void)cb, (void)user;
    snprintf(why, cap, "the XM8536D has no video encoder");
    return -1;
}

void hal_zero_stop(void) {}

int hal_zero_push(const hal_pic_t *pic) { (void)pic; return -1; }

int hal_zero_jpeg(const unsigned char *y, const unsigned char *u, const unsigned char *v, unsigned w, unsigned h,
                  unsigned ys, unsigned cs, int quality, unsigned char **out, size_t *len)
{
    (void)y, (void)u, (void)v, (void)w, (void)h, (void)ys, (void)cs, (void)quality;
    *out = NULL;
    *len = 0;
    return -1;
}

void hal_zero_jpeg_release(void) {}
