/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_generic.c — the platform without media hardware: any Linux host or
 * cloud instance. Channels ingest and record; nothing is decoded or shown,
 * and status goes to the log (frontend_headless.c). */
#include "hal.h"
#include "hal_capture.h"
#include "hal_decoder.h"
#include "hal_display.h"
#include "hal_audio.h"

#include <pthread.h>
#include <stdlib.h>

/* The Mode's budgets: an NVR of vigild's channels. VIGIL_GENERIC_ANALOG=N
 * makes it a made-up hybrid DVR of N analog inputs instead, for trying
 * the Mode page and /api/v1/system/mode on a host: the figures are invented
 * (N inputs at 1080N, eight IP 1080P cameras decoded), the inputs never
 * start (hal_cap_start below), and the memory split is not set (no
 * osmem). */
static const hal_mode_budget_t g_nvr = { .ip_max = 64 };
static hal_mode_budget_t g_dvr = {
    .analog_fmts = HAL_FMT_BIT(HAL_FMT_960H) | HAL_FMT_BIT(HAL_FMT_720P) | HAL_FMT_BIT(HAL_FMT_1080N) |
                   HAL_FMT_BIT(HAL_FMT_1080P),
    .analog_fmt = HAL_FMT_720P,
    .ip_fmts = HAL_FMT_BIT(HAL_FMT_1080P) | HAL_FMT_BIT(HAL_FMT_4M) | HAL_FMT_BIT(HAL_FMT_5M),
    .mixed = 1, .ip_max = 16,
    .dec_px_s = 8ull * 1920 * 1080 * 25,
};
static hal_caps_t g_caps = { .name = "generic", .mode = &g_nvr };
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static void caps_init(void)
{
    const char *e = getenv("VIGIL_GENERIC_ANALOG");
    int n = e ? atoi(e) : 0;
    if (n <= 0 || n > 16) return;
    g_dvr.analog_inputs = n;
    g_dvr.enc_px_s = (uint64_t)n * 960 * 1080 * 25 * 5 / 4;
    g_caps.capture = n;
    g_caps.mode = &g_dvr;
}

int hal_init(unsigned w, unsigned h, const vg_mode_t *out) { (void)w; (void)h; (void)out; return 0; }
const hal_caps_t *hal_caps(void)
{
    pthread_once(&g_once, caps_init);
    return &g_caps;
}
void hal_shutdown(void) {}
void hal_keep_screen(void) {}

int  hal_display_set_tile(int ch, const vg_rect_t *r) { (void)ch; (void)r; return -1; }
void hal_display_clear_tile(int ch) { (void)ch; }
void hal_display_set_aspect(int ch, unsigned w, unsigned h, vg_aspect_t how) { (void)ch; (void)w; (void)h; (void)how; }
void hal_display_set_zoom(int ch, const vg_rect_t *z) { (void)ch; (void)z; }
int  hal_display_settling(int ch) { (void)ch; return 0; }
/* No output. */
int  hal_display_modes(vg_mode_t *out, int max) { (void)out; (void)max; return 0; }
void hal_display_mode(vg_mode_t *cur) { *cur = (vg_mode_t){ 0, 0, 0 }; }
int  hal_display_set_mode(const vg_mode_t *m) { (void)m; return -1; }
int  hal_display_preferred(vg_mode_t *m) { (void)m; return -1; }

int  hal_dec_open(int ch, vg_codec_t codec, const vg_stream_info_t *si) { (void)ch; (void)codec; (void)si; return -1; }
int  hal_dec_send(int ch, const vg_au_t *au) { (void)ch; (void)au; return -1; }
void hal_dec_reset(int ch) { (void)ch; }
void hal_dec_close(int ch) { (void)ch; }
void hal_dec_stats(hal_dec_stats_t *out) { *out = (hal_dec_stats_t){ 0, 0, -1, -1 }; }

int  hal_cap_start(int in, int ch, hal_cap_cb cb, void *user) { (void)in; (void)ch; (void)cb; (void)user; return -1; }
void hal_cap_stop(int in) { (void)in; }
int  hal_cap_signal(int in) { (void)in; return 0; }

/* No picture to read back: the zero channel shows the UI over black. */
void hal_display_grab_keep(int on) { (void)on; }
int  hal_display_grab(const hal_pic_t *pic) { (void)pic; return -1; }
int  hal_display_still(int ch, hal_pic_t *pic, int timeout_ms) { (void)ch; (void)pic; (void)timeout_ms; return -1; }

/* No margins, picture controls or HDMI sound here yet (hal_caps: 0). */
int hal_display_set_margins(const vg_margins_t *m) { (void)m; return -1; }
int hal_display_set_picture(const vg_picture_t *p) { (void)p; return -1; }
int hal_audio_set_volume(unsigned volume, int mute) { (void)volume; (void)mute; return -1; }
/* No sound output here (yet): the cameras' sound is received, recorded
 * and served, not played. */
int  hal_audio_open(unsigned rate, unsigned channels) { (void)rate; (void)channels; return -1; }
int  hal_audio_write(const int16_t *pcm, unsigned frames) { (void)pcm; (void)frames; return -1; }
void hal_audio_close(void) {}
int  hal_audio_in_open(unsigned rate) { (void)rate; return -1; }
int  hal_audio_in_read(int16_t *pcm, unsigned frames, int timeout_ms) { (void)pcm; (void)frames; (void)timeout_ms; return -1; }
void hal_audio_in_close(void) {}
/* No buzzer known on these boards (alarm_actions.buzzer_gpio names one). */
int hal_buzzer(int on) { (void)on; return -1; }
