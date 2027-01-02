/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_ui.c — the on-screen UI without a board: LVGL renders into memory,
 * a pipe stands in for the mouse (through the real evdev reader), the
 * settings go through the real configuration store (a temporary file),
 * and the channels are fakes. Each step checks widget states and writes
 * a screenshot (PPM) that tests/ui_compare.py compares with the reference
 * images in tests/ui/.
 *
 *   test_ui OUTDIR
 *   test_ui --shots OUTDIR [--scale PCT] [--lint]
 *                       every screen (display.ui_scale PCT; --lint: what
 *                       each shows clipped or overlapping, on stderr)
 *
 * Every screenshot of either fails when its controls overlap or touch, or
 * a text comes within VG_SPACE_XS of a control or of a table's ruled
 * line (gaps(), GAP lines on stderr).
 */
#define _DEFAULT_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <math.h>
#include <stdarg.h>
#include <ctype.h>
#include <stdatomic.h>
#include <stdio.h>
#include <mbedtls/sha256.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <linux/input.h>

#include "jpeg_enc.h"
#include "rec_thumb.h"
#include "qr.h"
#include "schema.h"
#include "lvgl.h"
#include "src/misc/lv_event_private.h"     /* lv_event_dsc_t's filter, for the gap check */

#include "ai_img.h"
#include "cam_url.h"
#include "alarm.h"
#include "cJSON.h"
#include "buzzer.h"
#include "channel.h"
#include "config.h"
#include "config_mode.h"
#include "nvr_budget.h"
#include "nvr_fixtures.h"
#include "cam_maint.h"
#include "camset.h"
#include "detect.h"
#include "cam_io.h"
#include "plate.h"
#include "discovery.h"
#include "hal.h"
#include "hal_capture.h"
#include "hal_decoder.h"
#include "hal_display.h"
#include "hal_zero.h"
#include "audio_out.h"
#include "hal_audio.h"
#include "hal_ui.h"
#include "zero_stream.h"
#include "input_evdev.h"
#include "logs.h"
#include "sys.h"
#include "sys_log.h"
#include "ui_app.h"
#include "ui_feed.h"
#include "ui_calendar.h"
#include "jpeg_dec.h"
#include "link_ping.h"
#include "link_stats.h"
#include "ui_ai_bridge.h"
#include "ui_cam_bridge.h"
#include "ui_bridge.h"
#include "ui_cursor.h"
#include "ui_layout.h"
#include "ui_logs.h"
#include "ui_osk.h"
#include "ui_play.h"
#include "ui_play_bridge.h"
#include "lost.h"
#include "lost_job.h"
#include "rec_fill.h"
#include "ui_theme.h"
#include "theme_tokens.h"
#include "icons.h"
#include "ui_settings.h"
#include "ui_i18n.h"
#include "ui_scale.h"
#include "fonts/vg_fonts.h"
#include "ui_zoom.h"

/* No JPEG encoder of the platform's: snapshots in software (hw_jpeg.c). */
void hal_zero_caps(hal_zero_caps_t *c) { memset(c, 0, sizeof *c); }
int hal_zero_jpeg(const unsigned char *y, const unsigned char *u, const unsigned char *v, unsigned w, unsigned h,
                  unsigned ys, unsigned cs, int quality, unsigned char **out, size_t *len)
{
    (void)y, (void)u, (void)v, (void)w, (void)h, (void)ys, (void)cs, (void)quality, (void)out, (void)len;
    return -1;
}
void hal_zero_jpeg_release(void) {}
int hal_dec_still(vg_codec_t codec, const vg_stream_info_t *si, const vg_au_t *key, unsigned shrink, int timeout_ms,
                  hal_pic_t *pic, char *why, size_t cap)
{
    (void)codec, (void)si, (void)key, (void)shrink, (void)timeout_ms, (void)pic;
    snprintf(why, cap, "no decoder on the side here");
    return -1;
}

#define W 1280
#define H 720


/* What the user can reach: the screen, or the window over it
 * (ui_page_push_win), which covers the page under it. */
static lv_obj_t *front(void)
{
    ui_page_t *p = ui_page_top();
    return p && lv_obj_get_parent(p->scr) ? p->scr : lv_screen_active();
}

static const char *onvif_s(const cam_addr_t *a)
{
    static char buf[2][200];
    static int n;
    char *o = buf[n++ & 1];
    cam_addr_onvif_url(a, o, 200);
    return o;
}

static int g_fail, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* ---- a platform: four decoders, a UI layer with black (video) holes -------------------- */

static const hal_caps_t g_caps = { .name = "test", .display = 1, .decoder = 1, .dec_max_w = 1920,
                                   .dec_max_h = 1080, .max_channels = 4, .max_in_kbps = 64000,
                                   .margins = 1, .picture = 1, .audio_out = 1, .zoom = 1,
                                   .tv_out = 1, .ui_depth = 32 };
const hal_caps_t *hal_caps(void) { return &g_caps; }
const hal_mem_budget_t *hal_mem_budget(void) { return NULL; }
/* The board's buzzer: what the alarms (and the Alarm page's test) last asked. */
static int g_buzzer = -1, g_buzzer_calls;
int hal_buzzer(int on)
{
    g_buzzer = on;
    ++g_buzzer_calls;
    return 0;
}
/* Two alarm outputs, as an NVR board with relays would have. */
static int g_alarm_out[2];
int hal_alarm_outs(void) { return 2; }
int hal_alarm_out(int n, int on)
{
    if (n < 0 || n >= 2) return -1;
    g_alarm_out[n] = on;
    return 0;
}
/* Decoders: only playback opens them here (the channels are fakes); what
 * each was given. */
static struct { int open, opens, closes; unsigned long sent; uint64_t last_pts; } g_fdec[16];
/* A slow decoder: at most this many pictures a second of playback's test
 * clock (0: any), its send waiting as a full bitstream buffer makes a
 * real one wait (at most 200 ms of real time). */
static int      g_fdec_rate;
static uint64_t g_fdec_next[16];
static uint64_t pclock(void *u);
int  hal_dec_open(int ch, vg_codec_t c, const vg_stream_info_t *si)
{
    (void)c;
    (void)si;
    if (ch < 0 || ch >= 16) return -1;
    __atomic_store_n(&g_fdec[ch].open, 1, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&g_fdec[ch].opens, 1, __ATOMIC_SEQ_CST);
    return 0;
}
int  hal_dec_send(int ch, const vg_au_t *au)
{
    if (ch < 0 || ch >= 16 || !__atomic_load_n(&g_fdec[ch].open, __ATOMIC_SEQ_CST)) return -1;
    int rate = __atomic_load_n(&g_fdec_rate, __ATOMIC_SEQ_CST);
    if (rate) {
        uint64_t now = pclock(NULL);
        for (int i = 0; i < 200 && now < g_fdec_next[ch]; ++i, now = pclock(NULL)) usleep(1000);
        /* The clock moves in steps: what a step brings is taken at once. */
        g_fdec_next[ch] = (now > g_fdec_next[ch] + 40000 ? now : g_fdec_next[ch]) + 1000000u / (unsigned)rate;
    }
    __atomic_add_fetch(&g_fdec[ch].sent, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_fdec[ch].last_pts, au->pts_us, __ATOMIC_SEQ_CST);
    return 0;
}
void hal_dec_catch_up(int ch, int on) { (void)ch; (void)on; }
void hal_dec_reset(int ch) { (void)ch; }
void hal_dec_close(int ch)
{
    if (ch < 0 || ch >= 16) return;
    __atomic_store_n(&g_fdec[ch].open, 0, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&g_fdec[ch].closes, 1, __ATOMIC_SEQ_CST);
}
int hal_soc_temp(void) { return HAL_TEMP_NONE; }
void hal_dec_stats(hal_dec_stats_t *out)
{
    *out = (hal_dec_stats_t){ 0, 16, 96ll << 20, 160ll << 20 };
    for (int i = 0; i < 16; ++i) out->open += __atomic_load_n(&g_fdec[i].open, __ATOMIC_SEQ_CST);
}
/* Where the platform was told to put each decoder's picture (playback's
 * tiles, for the screenshots' made-up video). */
static vg_rect_t g_htile[16];
int  hal_display_set_tile(int ch, const vg_rect_t *r)
{
    if (ch >= 0 && ch < 16) g_htile[ch] = *r;
    return 0;
}
int  hal_display_settling(int ch) { (void)ch; return 0; }
void hal_display_clear_tile(int ch)
{
    if (ch >= 0 && ch < 16) g_htile[ch] = (vg_rect_t){ 0, 0, 0, 0 };
}
void hal_display_set_aspect(int ch, unsigned w, unsigned h, vg_aspect_t how) { (void)ch; (void)w; (void)h; (void)how; }
/* Each decoder's digital zoom as the platform was given it last (w 0:
 * none), and how many times it was given one. */
static vg_rect_t g_hzoom[16];
static int       g_hzoom_calls;
void hal_display_set_zoom(int ch, const vg_rect_t *z)
{
    ++g_hzoom_calls;
    if (ch >= 0 && ch < 16) g_hzoom[ch] = z ? *z : (vg_rect_t){ 0, 0, 0, 0 };
}
int  hal_display_still(int ch, hal_pic_t *pic, int timeout_ms) { (void)ch; (void)pic; (void)timeout_ms; return -1; }
int  hal_cap_jpeg(int in, unsigned char **jpeg, size_t *len, int timeout_ms) { (void)in; (void)jpeg; (void)len; (void)timeout_ms; return -1; }
int  hal_cap_start(int in, int ch, hal_cap_cb cb, void *user) { (void)in; (void)ch; (void)cb; (void)user; return -1; }
void hal_cap_stop(int in) { (void)in; }
int  hal_cap_sub_start(int in, hal_cap_cb cb, void *user) { (void)in; (void)cb; (void)user; return -1; }
void hal_cap_sub_stop(int in) { (void)in; }
int  hal_cap_force_idr(int in, int sub) { (void)in; (void)sub; return -1; }
void hal_cap_status(int in, hal_cap_status_t *st) { (void)in; *st = (hal_cap_status_t){ 0 }; }
int  hal_cap_signal(int in) { (void)in; return 0; }
/* An output with four modes; switching only notes the new one, but the
 * last is taken only at the next start (Novatek's of another size). */
static const vg_mode_t k_modes[] = { { 1280, 720, 60 }, { 1920, 1080, 60 }, { 1024, 768, 60 }, { 1280, 1024, 60 } };
static vg_mode_t g_mode = { 1280, 720, 60 };
static int       g_mode_sets;
int hal_display_modes(vg_mode_t *out, int max)
{
    int n = 0;
    for (; n < 4 && n < max; ++n) out[n] = k_modes[n];
    return n;
}
void hal_display_mode(vg_mode_t *cur) { *cur = g_mode; }
int  hal_display_set_mode(const vg_mode_t *m)
{
    ++g_mode_sets;
    if (m->w == 1280 && m->h == 1024) return 1;
    g_mode = *m;
    return 0;
}
static vg_mode_t g_pref;                /* the monitor's own (w 0: not known) */
int hal_display_preferred(vg_mode_t *m)
{
    if (!g_pref.w) return -1;
    *m = g_pref;
    return 0;
}
/* The output's adjustments: what the Display page put in force last. */
static vg_margins_t g_margins;
static vg_picture_t g_picture = { 50, 50, 50, 50, 50 };
static unsigned     g_volume = 80;
static int          g_mute, g_margin_sets;
int hal_display_set_margins(const vg_margins_t *m)
{
    ++g_margin_sets;
    g_margins = *m;
    return 0;
}
int hal_display_set_picture(const vg_picture_t *p)
{
    g_picture = *p;
    return 0;
}
/* The TV output: what the Display page last previewed. */
static int g_tv_std = -1;
static unsigned g_tv_margin;
int hal_display_set_tv(int standard, unsigned margin_pct)
{
    g_tv_std = standard;
    g_tv_margin = margin_pct;
    return 0;
}
int hal_audio_set_volume(unsigned volume, int mute)
{
    g_volume = volume;
    g_mute = mute;
    return 0;
}
void hal_audio_pick(unsigned r, unsigned c, unsigned *rate, unsigned *channels) { (void)r; (void)c; *rate = 48000; *channels = 2; }
int  hal_audio_open(unsigned rate, unsigned channels) { (void)rate; (void)channels; return -1; }
int  hal_audio_write(const int16_t *pcm, unsigned frames) { (void)pcm; (void)frames; return -1; }
void hal_audio_close(void) {}
int  hal_audio_in_open(unsigned rate) { (void)rate; return -1; }
int  hal_audio_in_read(int16_t *pcm, unsigned frames, int timeout_ms) { (void)pcm; (void)frames; (void)timeout_ms; return -1; }
void hal_audio_in_close(void) {}

/* Black holes for the tests' references; for the screenshots, the boards'
 * magenta key, replaced by a picture when the screen is written (shot),
 * as the video layer would: what is drawn over the video can be judged,
 * and a pixel blended with the key would show as a fringe. */
static int g_shots;                     /* --shots: every screen, not the tests */
static int g_live;                      /* --live-search: the real discovery, not the fakes */
static int g_video_all;                 /* a picture behind every tile, whatever its state */
#define KEY 0xFF00FFu
static int g_hole_alpha;                /* holes by alpha, as on the boards without a colour key */

void hal_ui_hole(lv_color_t *c, lv_opa_t *o)
{
    *c = lv_color_hex(g_shots ? KEY : 0x000000);
    *o = g_hole_alpha ? LV_OPA_TRANSP : LV_OPA_COVER;
}

/* A cursor plane, when a test asks for one (g_plane): where the pointer was
 * put and whether it is shown. Moves come from the reader thread too. */
static int g_plane, g_plane_made, g_plane_arrow;
static int g_plane_x = -1, g_plane_y = -1, g_plane_shown = -1;

int hal_ui_cursor_create(const uint32_t *argb, int w, int h)
{
    if (!g_plane) return -1;
    /* The hot spot is the top-left pixel, opaque; the top-right one is not. */
    g_plane_arrow = w == UI_CURSOR_WIDTH && h == UI_CURSOR_HEIGHT && argb[0] >> 24 == 0xFF && !(argb[w - 1] >> 24);
    g_plane_made = 1;
    return 0;
}

void hal_ui_cursor_move(int x, int y)
{
    __atomic_store_n(&g_plane_x, x, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_plane_y, y, __ATOMIC_SEQ_CST);
}

void hal_ui_cursor_show(int on) { __atomic_store_n(&g_plane_shown, on, __ATOMIC_SEQ_CST); }

void hal_ui_cursor_delete(void)
{
    g_plane_made = 0;
    g_plane_shown = 0;
}

/* ---- the model: the real bridge, fake channels -------------------------------------- */

static ui_model_t g_model;
static void fake_ai(ui_model_t *m);
static void fake_camset(ui_model_t *m);
/* The zero channel's stream, as on a recorder whose display reads nothing back. */
static int fake_zero_status(char *text, size_t cap)
{
    snprintf(text, cap, "Not available on this recorder: the display reads nothing back");
    return -1;
}
static int wait_text(const char *text, int ms);
static lv_obj_t *first_of(lv_obj_t *o, const lv_obj_class_t *cls);
static cs_set_t  g_fcs_os, g_fcs_ns, g_fcs_last;
static atomic_int g_fcs_writes;         /* All channels writes its cameras side by side */
static int       g_fcs_refuse_osd, g_fcs_slow_ms, g_fcs_read_ms;
static unsigned  g_fcs_parts;
static void shots_camset(void);
static int  wait_text(const char *text, int ms);
static int        g_channels = 4;       /* the platform's, as the model says */
static void shots_status(int idx, ui_chan_t *st);
static void quiet(void);
static void key(int code);
static int  toolbar_on_icons_line(lv_obj_t *t, int left, const char *name);
static void shots_logs(void);
static void shots_playback(void);
static void shots_quick(void);
static lv_obj_t *focused(void);
static int g_kbd[2];
static lv_obj_t *nth_of(const lv_obj_class_t *cls, int nth);
static lv_obj_t *nth_of_in(lv_obj_t *o, const lv_obj_class_t *cls, int nth, int *seen);
static void dd_pick(lv_obj_t *dd, int sel);
/* An image source is icon `icon` (icons.h) as drawn at the UI's size. */
static int is_icon(const void *src, const void *icon)
{
    return src == icon || src == ui_icon_at(icon, ui_scale_pct);
}
static ui_rect_t  g_tiles[UI_MAX_CHANNELS];
static int        g_tile_calls;

/* Channel 4 as an XM camera whose main stream is refused while a small
 * tile shows its sub-stream (Channel info only). */
static int g_xm_chan4;

/* The first tile's events, when set (test_camera_event_icons): as a
 * camera's alarms would make them, start to stop. */
static int      g_ev0_set;
static unsigned g_ev0;

/* CAM1's main stream's rate, when set (the bandwidth's average). */
static unsigned g_kbps0;

/* CAM1 and CAM2 send sound (test_audio_selection). */
static int g_fake_audio;

/* CAM2's status and signal, when set (test_analog_tile: an analog input). */
static int            g_an_set;
static ui_ch_status_t g_an_status;
static int            g_an_signal;
static char           g_an_label[24];
static unsigned       g_an_seq;

static void fake_status_base(int idx, ui_chan_t *st);
static int            g_own_name;        /* CAM1 draws a name itself */
static void fake_status(int idx, ui_chan_t *st)
{
    fake_status_base(idx, st);
    if (idx == 0) st->own_name = g_own_name;
    if (g_fake_audio && idx == 0) snprintf(st->audio, sizeof st->audio, "G.711A 8 kHz");
    if (g_fake_audio && idx == 1) snprintf(st->audio, sizeof st->audio, "AAC 16 kHz");
    if (g_an_set && idx == 1) {
        st->status = st->main_status = g_an_status;
        snprintf(st->state, sizeof st->state, "%s", g_an_status == UI_CH_NO_VIDEO ? "no signal" : "waiting for video");
        st->live = g_an_status == UI_CH_LIVE;
        st->signal = g_an_signal;
        snprintf(st->sig_label, sizeof st->sig_label, "%s", g_an_label);
        st->sig_seq = g_an_seq;
    }
}

static void fake_status_base(int idx, ui_chan_t *st)
{
    switch (idx) {
    case 0:
        *st = (ui_chan_t){ .configured = 1, .status = UI_CH_LIVE, .live = 1, .recording = 1,
                           .events = UI_EV_MOTION | UI_EV_HUMAN, .rec_bytes = 734u << 20, .name = "Gate",
                           .codec = "H.265", .width = 1920, .height = 1080, .fps = 25, .view = "main",
                           .rec_state = "recording", .main_status = UI_CH_LIVE, .main_kbps = 4096,
                           .sub_kbps = 512, .main_w = 1920, .main_h = 1080, .sub_w = 704, .sub_h = 576,
                           .main_fps = 25, .main_codec = "H.265", .sub_fps = 15, .sub_codec = "H.264" };
        break;
    case 1:
        *st = (ui_chan_t){ .configured = 1, .status = UI_CH_CONNECTING, .name = "Yard", .state = "CONNECTING",
                           .main_status = UI_CH_CONNECTING, .main_state = "CONNECTING" };
        break;
    case 2:
        *st = (ui_chan_t){ .configured = 1, .status = UI_CH_ERROR, .state = "DESCRIBE: 404",
                           .main_status = UI_CH_ERROR, .main_state = "DESCRIBE: 404" };
        break;
    case 3:
        if (g_xm_chan4 && g_channels <= 4) {
            *st = (ui_chan_t){ .configured = 1, .status = UI_CH_LIVE, .live = 1, .name = "Front door",
                               .title = "Front door", .codec = "H.264", .width = 640, .height = 360, .fps = 15,
                               .view = "sub", .rec_state = "ready", .main_status = UI_CH_ERROR,
                               .main_state = "monitor refused (Ret 103)", .sub_status = UI_CH_LIVE };
            break;
        }
        /* fall through */
    default:
        /* Past the first four (the runs with more channels): live, some
         * recording. */
        if (idx >= 3 && g_channels > 4)
            *st = (ui_chan_t){ .configured = 1, .status = UI_CH_LIVE, .live = 1, .recording = idx % 3 == 0,
                               .codec = "H.264", .width = 640, .height = 360, .fps = 15, .view = "sub" };
        break;
    }
    if (idx == 0 && g_ev0_set) st->events = g_ev0;
    if (idx == 0 && g_kbps0) st->main_kbps = g_kbps0;
}

static const ui_event_t k_events[] = {
    { 1, 0, "online" }, { 3, 0, "offline" }, { 0, 0, "config applied" },
};
static int g_ev;

static time_t g_now = 1795703525;                       /* 2026-11-26 14:32:05 UTC */
static time_t fake_now(void) { return g_now; }

/* Snapshots: each request answers on its second look, the third
 * channel's (an error on the tile) with a failure. */
static int g_snap_ch[8], g_snap_n, g_snap_looks[8];
static int fake_snapshot(int ch)
{
    if (g_snap_n >= 8) return -1;
    g_snap_ch[g_snap_n] = ch;
    g_snap_looks[g_snap_n] = 0;
    return ++g_snap_n;
}
static int fake_snapshot_result(int id, char *msg, size_t cap)
{
    if (id < 1 || id > g_snap_n) return -1;
    if (++g_snap_looks[id - 1] < 2) return 0;
    if (g_snap_ch[id - 1] == 2) {
        snprintf(msg, cap, "the camera: no answer in time; no picture");
        return -1;
    }
    snprintf(msg, cap, "ch%02d_20261126-143205-000_manual.jpg", g_snap_ch[id - 1] + 1);
    return 1;
}

static ui_event_t g_more[16];            /* pushed by the steps */
static int        g_n_more, g_more_read;

static int fake_event(ui_event_t *ev)
{
    if (g_ev < (int)(sizeof k_events / sizeof k_events[0])) {
        *ev = k_events[g_ev++];
        ev->time = fake_now() - 60 + 20 * g_ev;
        return 1;
    }
    if (g_more_read == g_n_more) return 0;
    *ev = g_more[g_more_read++];
    ev->time = fake_now();
    return 1;
}

static void push_event(int ch, const char *text)
{
    if (g_n_more == (int)(sizeof g_more / sizeof g_more[0])) abort();
    g_more[g_n_more] = (ui_event_t){ .ch = ch };
    snprintf(g_more[g_n_more++].text, sizeof g_more[0].text, "%s", text);
}

/* A licence plate read, as the bridge hands it: as the camera wrote it. */
static void push_plate(int ch, const char *plate)
{
    if (g_n_more == (int)(sizeof g_more / sizeof g_more[0])) abort();
    g_more[g_n_more] = (ui_event_t){ .ch = ch };
    snprintf(g_more[g_n_more].text, sizeof g_more[0].text, "plate %s", plate);
    schema_clean_text(plate, g_more[g_n_more++].plate, sizeof g_more[0].plate);
}

/* ---- PTZ: what the panel asks the camera, recorded --------------------------------------- */

static ui_ptz_t g_fptz;
static char     g_pl[256][64];
static int      g_pn;

static void fplog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void fplog(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    if (g_pn < 256) vsnprintf(g_pl[g_pn++], sizeof g_pl[0], fmt, ap);
    va_end(ap);
}

static int fpcount(const char *prefix)
{
    int n = 0;
    for (int i = 0; i < g_pn; ++i) n += !strncmp(g_pl[i], prefix, strlen(prefix));
    return n;
}

static const char *fplast(void) { return g_pn ? g_pl[g_pn - 1] : ""; }

static void fptz_reset(void)
{
    memset(&g_fptz, 0, sizeof g_fptz);
    g_fptz.state = UI_PTZ_READY;
    snprintf(g_fptz.backend, sizeof g_fptz.backend, "netip");
    g_fptz.caps = UI_PTZ_CAP_PAN_TILT | UI_PTZ_CAP_ZOOM | UI_PTZ_CAP_FOCUS | UI_PTZ_CAP_IRIS | UI_PTZ_CAP_PRESETS |
                  UI_PTZ_CAP_TOURS | UI_PTZ_CAP_HOME;
    static const char *const names[] = { "Gate", "Driveway", "" };
    for (int i = 0; i < 3; ++i) {
        snprintf(g_fptz.presets[i].token, sizeof g_fptz.presets[i].token, "%d", i + 1);
        snprintf(g_fptz.presets[i].name, sizeof g_fptz.presets[i].name, "%s", names[i]);
    }
    g_fptz.n_presets = 3;
    g_fptz.tours = 4;
    g_fptz.gen = 1;
    g_pn = 0;
}

static int fp_info(int ch, ui_ptz_t *o)
{
    (void)ch;
    *o = g_fptz;
    return 0;
}
static int fp_move(int ch, double p, double t, double z, int hold)
{
    (void)hold;
    fplog("move %d %.2f %.2f %.2f", ch, p, t, z);
    return 0;
}
static int fp_lens(int ch, int what, double d, int hold)
{
    (void)hold;
    fplog("%s %d %.2f", what == UI_PTZ_IRIS ? "iris" : "focus", ch, d);
    return 0;
}
static int fp_stop(int ch)
{
    fplog("stop %d", ch);
    return 0;
}
static int fp_preset(int ch, int op, const char *tok, const char *name)
{
    fplog("preset %d %d %s %s", ch, op, tok && *tok ? tok : "-", name ? name : "-");
    if (op == UI_PTZ_PRESET_SET && !(tok && *tok) && g_fptz.n_presets < UI_PTZ_PRESETS) {
        ui_ptz_preset_t *p = &g_fptz.presets[g_fptz.n_presets++];
        snprintf(p->token, sizeof p->token, "%d", g_fptz.n_presets);
        snprintf(p->name, sizeof p->name, "%s", name ? name : "");
        ++g_fptz.gen;
    }
    return 0;
}
static int fp_home(int ch)
{
    fplog("home %d", ch);
    return 0;
}
static int fp_af(int ch)
{
    fplog("af %d", ch);
    return 0;
}
static int fp_tour(int ch, int n, int start)
{
    fplog("tour %d %d %d", ch, n, start);
    return 0;
}

static void fake_ptz(ui_model_t *m)
{
    fptz_reset();
    m->ptz_info = fp_info;
    m->ptz_move = fp_move;
    m->ptz_lens = fp_lens;
    m->ptz_stop = fp_stop;
    m->ptz_preset = fp_preset;
    m->ptz_home = fp_home;
    m->ptz_focus_auto = fp_af;
    m->ptz_tour = fp_tour;
}

static void fake_tiles(const ui_rect_t *t, int n)
{
    memset(g_tiles, 0, sizeof g_tiles);
    memcpy(g_tiles, t, sizeof *t * (size_t)n);
    ++g_tile_calls;
}

static int fake_info(ui_info_t *info, int max)
{
    static const ui_info_t k[] = {
        { "Version", "vigild 26.12.27" }, { "Platform", "test" },
        { "Decoder", "H.264 / H.265, up to 1920x1080" }, { "Channels", "4" },
        { "Uptime", "0 d 01:02:03" }, { "Memory", "71 MB available of 113 MB; vigild uses 9 MB" },
        { "Cameras", "3 configured, 1 live" }, { "Recording", "off" },
    };
    int n = (int)(sizeof k / sizeof k[0]);
    if (n > max) n = max;
    memcpy(info, k, sizeof *info * (size_t)n);
    return n;
}

/* Operation -> Status: a recorder days into its work, its graphs full;
 * g_fstat_nosensor: a kernel with no temperature sensor. */
static int g_fstat_nosensor;
static int g_fstat_ifs = 1;             /* network interfaces, up to UI_STAT_IFS */

static void fake_wave(ui_hist_t *h, int n, int base, int amp, int period, int phase)
{
    /* A triangle wave with a step: cheap, and the same on every run. */
    h->n = n;
    for (int i = 0; i < n; ++i) {
        int k = (i + phase) % period, tri = k < period / 2 ? k : period - k;
        h->v[i] = base + amp * tri * 2 / period + ((i / 37) % 3) * amp / 8;
    }
}

static int fake_stat(ui_status_t *st)
{
    memset(st, 0, sizeof *st);
    st->now = 1795851600;
    st->temp = g_fstat_nosensor ? UI_STAT_NONE : 58;
    st->load = 234;
    fake_wave(&st->temp_h, UI_STAT_N, 52, 8, 90, 0);
    fake_wave(&st->load_h, UI_STAT_N, 120, 260, 40, 5);
    st->mem_total = 84ull << 20;
    st->mem_used = 61ull << 20;
    st->heap_total = 160ll << 20;
    st->heap_free = 42ll << 20;
    fake_wave(&st->mem_h, UI_STAT_N, 690, 50, 120, 0);
    fake_wave(&st->heap_h, UI_STAT_N, 680, 60, 150, 30);
    st->n_disks = 2;
    st->disk[0] = (ui_stat_disk_t){ .name = "sda", .what = "WDC WD10PURZ", .pool = 1, .size = 996000000000ull,
                                    .used = 911000000000ull, .health = UI_SMART_GOOD, .temp = 38 };
    st->disk[1] = (ui_stat_disk_t){ .name = "sdb", .what = "SanDisk Ultra", .usb = 1, .size = 15400000000ull,
                                    .used = 14200000000ull, .health = -1, .temp = -1 };
    fake_wave(&st->disk[0].wr, UI_STAT_N, 240, 80, 30, 0);
    fake_wave(&st->disk[0].rd, UI_STAT_N, 0, 40, 100, 0);
    fake_wave(&st->disk[1].wr, 120, 0, 900, 60, 0);
    fake_wave(&st->disk[1].rd, 120, 0, 100, 60, 10);
    st->n_ifs = g_fstat_ifs;
    for (int i = 1; i < st->n_ifs; ++i) {
        static const char *const names[] = { "eth0", "tun0", "wlan0", "eth1", "tap0", "tun1", "ppp0", "wg0" };
        snprintf(st->ifs[i].name, sizeof st->ifs[i].name, "%s", names[i]);
        st->ifs[i].rx = 40000u * (unsigned)i;
        st->ifs[i].tx = 1250000u / (unsigned)i;
        fake_wave(&st->ifs[i].rx_h, UI_STAT_N, 300 * i, 200, 60, 0);
        fake_wave(&st->ifs[i].tx_h, UI_STAT_N, 9000 / i, 1000, 70, 10);
    }
    st->ifs[0] = (ui_stat_if_t){ .name = "eth0", .rx = 2300000, .tx = 150000 };
    fake_wave(&st->ifs[0].rx_h, UI_STAT_N, 15000, 6000, 50, 0);
    fake_wave(&st->ifs[0].tx_h, UI_STAT_N, 600, 1600, 80, 20);
    fake_wave(&st->in_h, UI_STAT_N, 4200, 900, 60, 0);
    st->n_targets = 2;
    st->target[0] = (ui_stat_target_t){ .id = "sata", .state = "recording", .oldest = st->now - (12 * 86400 + 4 * 3600),
                                         .rate = 262000, .chunks = 1900, .used = 1834 };
    st->target[1] = (ui_stat_target_t){ .id = "usb", .state = "waiting for disk" };
    fake_wave(&st->target[0].rate_h, UI_STAT_N, 1900, 500, 60, 0);
    st->rec_rate = 262000;
    st->img_ready = 1;
    st->img_used = 734ull << 20;
    st->img_limit = 18ull << 30;
    st->img_count = 4210;
    fake_wave(&st->rec_h, UI_STAT_N, 1900, 500, 60, 0);
    st->dec_open = 3;
    st->dec_max = 4;
    st->npu = 1;                        /* a board with a detection engine: its line under Decoders */
    st->npu_pct = 37;
    fake_wave(&st->dec_h, UI_STAT_N, 2, 2, 150, 0);
    st->alarms = 0;
    st->alarm_h.n = UI_STAT_N;
    for (int i = 200; i < 230; ++i) st->alarm_h.v[i] = 1;
    st->uptime = 3 * 86400 + 4 * 3600 + 5 * 60;
    st->running = 86400 + 2 * 3600;
    st->n_shares = 2;
    st->share[0] = (ui_stat_share_t){ .name = "backup", .mounted = 1, .size = 500000000000ull, .used = 380000000000ull };
    st->share[1] = (ui_stat_share_t){ .name = "archive" };
    st->share_h.n = UI_STAT_N;
    for (int i = 0; i < UI_STAT_N; ++i) st->share_h.v[i] = i < 250 ? 2 : 1;
    st->p2p_set = 2;
    st->p2p_up = 1;
    return 0;
}

/* The real sampler (ui_status_bridge.c) on this host's /proc: a sample
 * within a moment, the rings as long as there are samples, and a clean
 * stop. Its figures are the host's; only their shape is checked here. */
static void test_status_sampler(void)
{
    ui_status_t *st = malloc(sizeof *st);
    if (!st) return;
    CHECK(ui_status_get(st) == -1, "no sample before the sampler runs");
    ui_status_start();
    int ok = -1;
    for (int i = 0; i < 50 && ok; ++i) {
        usleep(100 * 1000);
        ok = ui_status_get(st);
    }
    CHECK(ok == 0 && st->mem_total > st->mem_used && st->mem_used > 0 && st->load_h.n >= 1 &&
              st->load_h.n <= UI_STAT_N && st->mem_h.n == st->load_h.n && st->dec_max == 16 &&
              st->heap_total == 160ll << 20 && st->running >= 0,
          "a sample: RAM %llu of %llu, %d samples, decoders of %d", st->mem_used, st->mem_total, st->load_h.n,
          st->dec_max);
    ui_status_stop();
    free(st);
}

/* ---- display, clock and mouse ------------------------------------------------------------ */

/* ---- camera discovery: fake devices and jobs ----------------------------------------- */

static ui_disc_job_t g_dj;
static int           g_dj_devices;      /* how many the "network" has once a scan ends */
static int           g_dj_hold;         /* the next job stays running until fake_job_end */
static char          g_dj_last_user[64], g_dj_last_pass[64];

static const ui_disc_dev_t k_ddev[] = {
    { "00:12:31:4f:2a:10", "192.168.1.10", "00:12:31:4f:2a:10", "255.255.255.0", "192.168.1.1", "Xiongmai", "IPC",
      "LocalHost", UI_DISC_NETIP | UI_DISC_DHIP | UI_DISC_ONVIF | UI_DISC_SADP, 34567, 1 },
    { "3c:ef:8c:12:34:56", "192.168.1.108", "3c:ef:8c:12:34:56", "255.255.255.0", "192.168.1.1", "Dahua",
      "IPC-HFW1230S", "Gate", UI_DISC_DHIP, 80, 0 },
    { "b4:c9:b9:8d:0a:1f", "192.168.1.175", "b4:c9:b9:8d:0a:1f", "255.255.255.0", "192.168.1.1", "OpenIPC",
      "SigmaStar", "ssc325de", UI_DISC_ONVIF | UI_DISC_NETIP, 34567, 0 },
    { "00:12:31:00:00:22", "192.168.1.22", "00:12:31:00:00:22", "255.255.255.0", "192.168.1.1", "Xiongmai", "",
      "warehouse-nvr-8-backup-east-wing-rack-2", UI_DISC_NETIP, 34567, 0 },
    { "e0:50:8b:00:00:01", "192.168.1.64", "e0:50:8b:00:00:01", "255.255.255.0", "192.168.1.1", "Acme",
      "DS-2CD", "Lobby", UI_DISC_ONVIF, 80, 0 },
};

static int g_dj_many;                   /* > 0: that many made-up devices instead */

static int fake_disc_devices(ui_disc_dev_t *out, int max)
{
    if (g_dj_many) {
        static const char *const vendors[][2] = { { "Xiongmai", "IPC" }, { "Dahua", "IPC-HFW1230S" },
                                                  { "OpenIPC", "SigmaStar" }, { "Acme", "DS-2CD" } };
        int n = g_dj_many < max ? g_dj_many : max;
        for (int i = 0; i < n; ++i) {
            ui_disc_dev_t *d = &out[i];
            memset(d, 0, sizeof *d);
            snprintf(d->mac, sizeof d->mac, "02:00:00:00:01:%02x", (unsigned)i & 0xffu);
            snprintf(d->key, sizeof d->key, "%s", d->mac);
            snprintf(d->ip, sizeof d->ip, "10.0.0.%u", 10u + ((unsigned)i & 0x3fu));
            snprintf(d->mask, sizeof d->mask, "255.255.0.0");
            snprintf(d->vendor, sizeof d->vendor, "%s", vendors[i % 4][0]);
            snprintf(d->model, sizeof d->model, "%s", vendors[i % 4][1]);
            d->protos = i % 3 == 0 ? UI_DISC_NETIP | UI_DISC_ONVIF : i % 3 == 1 ? UI_DISC_ONVIF : UI_DISC_DHIP;
            d->port = d->protos & UI_DISC_NETIP ? 34567 : 80;
        }
        return n;
    }
    int n = g_dj_devices < max ? g_dj_devices : max;
    memcpy(out, k_ddev, (size_t)n * sizeof *out);
    return n;
}

static void fake_disc_job(ui_disc_job_t *j) { *j = g_dj; }

static int fake_job_new(ui_job_kind_t kind, int dry)
{
    unsigned id = g_dj.id + 1;
    memset(&g_dj, 0, sizeof g_dj);
    g_dj.id = id;
    g_dj.kind = kind;
    g_dj.dry_run = dry;
    g_dj.running = g_dj_hold;
    g_dj.progress = g_dj_hold ? 40 : 100;
    return (int)id;
}

static void fake_job_end(void)
{
    g_dj.running = 0;
    g_dj.progress = 100;
    if (g_dj.kind == UI_JOB_SCAN) {
        g_dj_devices = (int)(sizeof k_ddev / sizeof k_ddev[0]);
        snprintf(g_dj.msg, sizeof g_dj.msg, "%d devices", g_dj_devices);
    }
}

/* Stop: the search ends with what it has. */
static int fake_disc_stop(void)
{
    if (!g_dj.running || g_dj.kind != UI_JOB_SCAN) return -1;
    g_dj.running = 0;
    g_dj.progress = 100;
    snprintf(g_dj.msg, sizeof g_dj.msg, "%d devices, stopped", g_dj_devices);
    return (int)g_dj.id;
}

static unsigned g_scan_protos;          /* what the last search asked */

/* Set password: what it was asked, each device "set" (the first one's
 * channel following). */
static struct {
    int      n, calls;
    unsigned proto;
    char     keys[UI_DISC_MAX][24], user[32], pass[64], newpw[64];
} g_pw;

static int fake_disc_password(const char *const *keys, int n, unsigned proto, const char *user, const char *pass,
                              const char *newpw, char *err, size_t cap)
{
    (void)err;
    (void)cap;
    ++g_pw.calls;
    g_pw.n = n;
    g_pw.proto = proto;
    for (int i = 0; i < n && i < UI_DISC_MAX; ++i) snprintf(g_pw.keys[i], sizeof g_pw.keys[0], "%s", keys[i]);
    snprintf(g_pw.user, sizeof g_pw.user, "%s", user);
    snprintf(g_pw.pass, sizeof g_pw.pass, "%s", pass);
    snprintf(g_pw.newpw, sizeof g_pw.newpw, "%s", newpw);
    int id = fake_job_new(UI_JOB_PASSWORD, 0);
    g_dj.n = n;
    for (int i = 0; i < n; ++i) {
        ui_disc_res_t *r = &g_dj.r[i];
        snprintf(r->key, sizeof r->key, "%s", keys[i]);
        snprintf(r->ip, sizeof r->ip, "192.168.1.%d", 10 + i);
        r->proto = UI_DISC_NETIP;
        r->done = r->ok = 1;
        snprintf(r->msg, sizeof r->msg, "%s", i ? "set" : "set; channel 1 uses it now");
    }
    g_dj.running = 0;
    g_dj.progress = 100;
    snprintf(g_dj.msg, sizeof g_dj.msg, "done");
    return id;
}

static int fake_disc_scan(unsigned protos, char *err, size_t cap)
{
    g_scan_protos = protos;
    (void)err;
    (void)cap;
    int id = fake_job_new(UI_JOB_SCAN, 0);
    snprintf(g_dj.msg, sizeof g_dj.msg, "searching");
    if (!g_dj_hold) fake_job_end();
    return id;
}

static int fake_disc_ip(const ui_disc_ip_t *items, int n, const char *start, const char *mask, const char *gw,
                        const char *user, const char *pass, int dry_run, char *err, size_t cap)
{
    (void)mask;
    (void)gw;
    (void)err;
    (void)cap;
    snprintf(g_dj_last_user, sizeof g_dj_last_user, "%s", user);
    snprintf(g_dj_last_pass, sizeof g_dj_last_pass, "%s", pass);
    int id = fake_job_new(UI_JOB_IP, dry_run);
    unsigned next = start && *start ? (unsigned)atoi(strrchr(start, '.') + 1) : 0;
    for (int i = 0; i < n && i < UI_DISC_MAX; ++i) {
        ui_disc_res_t *r = &g_dj.r[i];
        const ui_disc_dev_t *d = NULL;
        for (size_t k = 0; k < sizeof k_ddev / sizeof k_ddev[0]; ++k)
            if (!strcmp(k_ddev[k].key, items[i].key)) d = &k_ddev[k];
        snprintf(r->key, sizeof r->key, "%s", items[i].key);
        snprintf(r->ip, sizeof r->ip, "%s", d ? d->ip : "?");
        if (items[i].ip[0]) snprintf(r->new_ip, sizeof r->new_ip, "%s", items[i].ip);
        else snprintf(r->new_ip, sizeof r->new_ip, "192.168.0.%u", next == 20 ? (next += 2, 21) : next++);
        r->proto = d && (d->protos & UI_DISC_NETIP) ? UI_DISC_NETIP : d && (d->protos & UI_DISC_DHIP) ? UI_DISC_DHIP
                 : UI_DISC_ONVIF;
        r->done = 1;
        r->ok = dry_run || r->proto != UI_DISC_ONVIF;
        r->reprobed = r->ok && !dry_run;
        char from[16], to[16];
        memcpy(from, r->ip, sizeof from);
        memcpy(to, r->new_ip, sizeof to);
        if (dry_run) snprintf(r->msg, sizeof r->msg, "%s -> %s", from, to);
        else snprintf(r->msg, sizeof r->msg, "%s", r->ok ? "changed" : "GetNetworkInterfaces: not authorized");
    }
    g_dj.n = n;
    snprintf(g_dj.msg, sizeof g_dj.msg, dry_run ? "addresses planned: %d" : "%d changed, 1 failed", dry_run ? n : n - 1);
    return id;
}

static int fake_disc_assign(const char *key, int channel, const char *user, const char *pass, int replace,
                            char *err, size_t cap)
{
    (void)replace;
    (void)err;
    (void)cap;
    snprintf(g_dj_last_user, sizeof g_dj_last_user, "%s", user);
    snprintf(g_dj_last_pass, sizeof g_dj_last_pass, "%s", pass);
    int id = fake_job_new(UI_JOB_ASSIGN, 0);
    ui_disc_res_t *r = &g_dj.r[0];
    snprintf(r->key, sizeof r->key, "%s", key);
    snprintf(r->ip, sizeof r->ip, "192.168.1.108");
    r->channel = channel ? channel : 4;
    r->proto = UI_DISC_DHIP;
    r->done = r->ok = 1;
    snprintf(r->msg, sizeof r->msg, "added to channel %d", r->channel);
    g_dj.n = 1;
    return id;
}

static int fake_disc_autoadd(const char *user, const char *pass, char *err, size_t cap)
{
    (void)err;
    (void)cap;
    snprintf(g_dj_last_user, sizeof g_dj_last_user, "%s", user);
    snprintf(g_dj_last_pass, sizeof g_dj_last_pass, "%s", pass);
    int id = fake_job_new(UI_JOB_AUTOADD, 0);
    static const struct { int dev, ch, ok; unsigned proto; const char *msg; } R[] = {
        { 3, 3, 1, UI_DISC_NETIP, "channel 3" }, { 1, 4, 1, UI_DISC_DHIP, "channel 4" },
        { 2, 0, 0, UI_DISC_NETIP, "no empty channel left" },
        { 4, 0, 0, UI_DISC_ONVIF, "GetCapabilities: not authorized" },
    };
    for (size_t i = 0; i < sizeof R / sizeof R[0]; ++i) {
        ui_disc_res_t *r = &g_dj.r[i];
        snprintf(r->key, sizeof r->key, "%s", k_ddev[R[i].dev].key);
        snprintf(r->ip, sizeof r->ip, "%s", k_ddev[R[i].dev].ip);
        r->channel = R[i].ch;
        r->proto = R[i].proto;
        r->done = 1;
        r->ok = R[i].ok;
        snprintf(r->msg, sizeof r->msg, "%s", R[i].msg);
    }
    g_dj.n = (int)(sizeof R / sizeof R[0]);
    snprintf(g_dj.msg, sizeof g_dj.msg, "cameras added: 2");
    return id;
}

static ui_manual_t g_dj_manual;           /* the last device tested or saved by hand */
static int         g_dj_manual_ch, g_dj_manual_replace;

static int fake_disc_test(const ui_manual_t *mm, char *err, size_t cap)
{
    (void)err;
    (void)cap;
    g_dj_manual = *mm;
    int id = fake_job_new(UI_JOB_TEST, 0);
    ui_disc_res_t *r = &g_dj.r[0];
    snprintf(r->key, sizeof r->key, "%.23s", mm->host);
    snprintf(r->ip, sizeof r->ip, "%.15s", mm->host);
    r->done = 1;
    if (!strcmp(mm->pass, "wrong")) {
        snprintf(r->error, sizeof r->error, "%s", mm->kind == UI_MANUAL_ONVIF ? "auth" : "auth");
        snprintf(r->msg, sizeof r->msg, "%s", mm->kind == UI_MANUAL_NETIP ? "login refused (Ret 203): user/password"
                                              : "GetCapabilities: not authorized");
    } else if (!strcmp(mm->host, "10.9.9.9")) {
        snprintf(r->error, sizeof r->error, "unreachable");
        snprintf(r->msg, sizeof r->msg, "connect: No route to host");
    } else {
        r->ok = 1;
        snprintf(r->codec, sizeof r->codec, "%s", mm->kind == UI_MANUAL_NETIP ? "H.265" : "H.264");
        r->width = 1920;
        r->height = 1080;
        snprintf(r->msg, sizeof r->msg, "%s 1920x1080", r->codec);
    }
    g_dj.n = 1;
    snprintf(g_dj.msg, sizeof g_dj.msg, "%s", r->ok ? "OK" : r->msg);
    return id;
}

static int fake_disc_assign_manual(const ui_manual_t *mm, int channel, const char *name, int replace, char *err,
                                   size_t cap)
{
    (void)name;
    (void)err;
    (void)cap;
    g_dj_manual = *mm;
    g_dj_manual_ch = channel;
    g_dj_manual_replace = replace;
    int id = fake_job_new(UI_JOB_ASSIGN, 0);
    ui_disc_res_t *r = &g_dj.r[0];
    r->done = r->ok = 1;
    r->channel = channel;
    snprintf(r->msg, sizeof r->msg, "added to channel %d", channel);
    g_dj.n = 1;
    return id;
}

/* Editing a camera in the add window: the core's own edit, at once (as
 * the job would, on its thread), the last call kept. */
static ui_manual_t g_de_manual;
static int         g_de_ch, g_de_keep, g_de_n;
static char        g_de_name[32];

static int fake_disc_edit_manual(const ui_manual_t *mm, int channel, const char *name, char *err, size_t cap)
{
    (void)err;
    (void)cap;
    disc_manual_t d;
    memset(&d, 0, sizeof d);
    memset(&g_de_manual, 0, sizeof g_de_manual);
    if (mm) {
        g_de_manual = *mm;
        d.kind = (disc_manual_kind_t)mm->kind;
        snprintf(d.host, sizeof d.host, "%s", mm->host);
        d.port = mm->port;
        snprintf(d.user, sizeof d.user, "%s", mm->user);
        snprintf(d.pass, sizeof d.pass, "%s", mm->pass);
        d.dev_channel = mm->dev_channel;
        snprintf(d.main_path, sizeof d.main_path, "%s", mm->main_path);
        snprintf(d.sub_path, sizeof d.sub_path, "%s", mm->sub_path);
        d.stored = mm->stored;
    }
    g_de_ch = channel;
    g_de_keep = !mm;
    ++g_de_n;
    snprintf(g_de_name, sizeof g_de_name, "%s", name);
    char msg[96];
    disc_rc_t rc = disc_edit_camera(mm ? &d : NULL, channel, name, msg, sizeof msg);
    int id = fake_job_new(UI_JOB_ASSIGN, 0);
    ui_disc_res_t *r = &g_dj.r[0];
    r->done = 1;
    r->ok = rc == DISC_OK;
    r->channel = channel;
    if (!r->ok) snprintf(r->error, sizeof r->error, "invalid");
    snprintf(r->msg, sizeof r->msg, "%s", r->ok ? "saved" : msg);
    g_dj.n = 1;
    return id;
}

/* Order: the core's own swap, on the store. */
static int fake_chan_swap(int from, int to, unsigned gen, char *err, size_t cap)
{
    (void)gen;
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return -1;
    config_get(c);
    int rc = config_swap_channels(c, from, to) == 0 && config_replace(c, NULL) == CONFIG_OK ? 0 : -1;
    if (rc < 0) snprintf(err, cap, "refused");
    free(c);
    return rc;
}

/* The reorder window's: what Apply gave, and each channel's made-up picture. */
static int      g_ro_order[UI_MAX_CHANNELS], g_ro_n, g_ro_calls;
static uint32_t *g_ro_px[UI_MAX_CHANNELS];

static uint32_t scene(double u, double v, int seed);

static int fake_chan_reorder(const int *order, int n, unsigned gen, char *err, size_t cap)
{
    (void)gen;
    ++g_ro_calls;
    g_ro_n = n;
    memcpy(g_ro_order, order, sizeof *order * (size_t)n);
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return -1;
    config_get(c);
    schema_errors_t e = { 0 };
    int r1 = config_reorder_channels(c, order, n, 0);
    int rc = r1 == 0 && config_replace(c, &e) == CONFIG_OK ? 0 : -1;
    if (rc < 0) snprintf(err, cap, "refused (%d: %s %s)", r1, e.n ? e.e[0].path : "", e.n ? e.e[0].msg : "");
    if (rc < 0) fprintf(stderr, "RO reorder: %s\n", err);
    free(c);
    return rc;
}

static int fake_chan_picture(int ch, int max_w, int max_h, ui_pic_t *out)
{
    if (ch < 0 || ch >= UI_MAX_CHANNELS) return -1;
    if (!g_ro_px[ch]) {
        g_ro_px[ch] = malloc(sizeof(uint32_t) * (size_t)max_w * (size_t)max_h);
        if (!g_ro_px[ch]) return -1;
        for (int y = 0; y < max_h; ++y)
            for (int x = 0; x < max_w; ++x)
                g_ro_px[ch][y * max_w + x] = scene((double)x / max_w, (double)y / max_h, ch + 1);
    }
    *out = (ui_pic_t){ max_w, max_h, g_ro_px[ch] };
    return 1;
}

static void fake_chan_pictures_drop(void)
{
    for (int i = 0; i < UI_MAX_CHANNELS; ++i) {
        free(g_ro_px[i]);
        g_ro_px[i] = NULL;
    }
}

/* The first switch under `o`, NULL if none. */
static lv_obj_t *find_switch(lv_obj_t *o)
{
    if (lv_obj_check_type(o, &lv_switch_class) && !lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return o;
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *f = find_switch(lv_obj_get_child(o, (int32_t)i));
        if (f) return f;
    }
    return NULL;
}

/* ---- Channels' Diag and Preview: the model's workers, faked ------------------------------ */

static uint32_t g_ms;
static uint32_t scene(double u, double v, int seed);

/* Diag: a probe a fake second from the start, the round trips made up
 * (every 23rd lost); `g_fd_tcp`: as a build without ICMP. */
static int      g_fd_on = -1, g_fd_stops, g_fd_tcp;
static uint32_t g_fd_t0;

static int32_t fd_rtt(int i) { return i % 23 == 11 ? -1 : 1200 + (i * 37 % 9) * 150 + (i % 17 == 5 ? 6000 : 0); }

static int fake_diag_start(int ch, char *err, size_t cap)
{
    (void)err;
    (void)cap;
    g_fd_on = ch;
    g_fd_t0 = g_ms;
    return 0;
}

static void fake_diag_get(ui_diag_t *o)
{
    memset(o, 0, sizeof *o);
    o->min_us = o->avg_us = o->max_us = o->jitter_us = -1;
    if (g_fd_on < 0) return;
    o->running = 1;
    snprintf(o->target, sizeof o->target, "192.168.1.%d", 10 + g_fd_on);
    if (g_fd_tcp) {
        snprintf(o->method, sizeof o->method, "TCP connect to port 554");
        snprintf(o->note, sizeof o->note, "no ICMP socket here (Operation not permitted; raw: Operation not permitted)");
    } else {
        snprintf(o->method, sizeof o->method, "ICMP echo");
    }
    int n = (int)((g_ms - g_fd_t0) / 1000);
    link_ring_t r;
    link_ring_init(&r);
    for (int i = 0; i < n; ++i) link_ring_add(&r, fd_rtt(i));
    link_sum_t sum;
    link_ring_sum(&r, &sum);
    o->sent = sum.sent;
    o->lost = sum.lost;
    o->min_us = sum.min_us;
    o->avg_us = sum.avg_us;
    o->max_us = sum.max_us;
    o->jitter_us = sum.jitter_us;
    o->loss_permille = sum.loss_permille;
    o->n = link_ring_get(&r, o->rtt_us, UI_DIAG_HIST);
    if (n && fd_rtt(n - 1) < 0) snprintf(o->error, sizeof o->error, "no answer in 1000 ms");
    o->gen = (unsigned)n + 1;
}

static void fake_diag_stop(void)
{
    if (g_fd_on >= 0) ++g_fd_stops;
    g_fd_on = -1;
}

/* Preview: the first picture 300 ms after the start, a new one every
 * 500 ms (the scene, moving); 192.168.1.22 refuses the password. */
static int      g_fp_on, g_fp_stops, g_fp_w, g_fp_h;
static char     g_fp_key[24], g_fp_user[64], g_fp_pass[64];
static uint32_t g_fp_t0;

static int fake_preview_start(const char *key, const char *user, const char *pass, int max_w, int max_h, char *err,
                              size_t cap)
{
    (void)err;
    (void)cap;
    g_fp_on = 1;
    g_fp_t0 = g_ms;
    g_fp_w = max_w;
    g_fp_h = max_h;
    snprintf(g_fp_key, sizeof g_fp_key, "%s", key);
    snprintf(g_fp_user, sizeof g_fp_user, "%s", user);
    snprintf(g_fp_pass, sizeof g_fp_pass, "%s", pass);
    return 0;
}

static int fake_preview_get(ui_preview_t *st, unsigned have, uint32_t *px, size_t cap)
{
    memset(st, 0, sizeof *st);
    if (!g_fp_on) return 0;
    uint32_t t = g_ms - g_fp_t0;
    int refused = !strcmp(g_fp_key, "00:12:31:00:00:22");
    if (t < 300) {
        st->state = UI_PREVIEW_WAIT;
        snprintf(st->msg, sizeof st->msg, "asking for its %s snapshot", refused ? "NETIP" : "ONVIF");
        return 0;
    }
    if (refused) {
        st->state = UI_PREVIEW_FAILED;
        snprintf(st->how, sizeof st->how, "NETIP snapshot");
        snprintf(st->msg, sizeof st->msg, "the user or password was refused");
        return 0;
    }
    st->state = UI_PREVIEW_LIVE;
    snprintf(st->how, sizeof st->how, "ONVIF snapshot");
    st->frames = 1 + (t - 300) / 500;
    st->gen = st->frames;
    /* 16:9 in the box */
    st->w = g_fp_w;
    st->h = g_fp_w * 9 / 16;
    if (st->h > g_fp_h) st->h = g_fp_h, st->w = g_fp_h * 16 / 9;
    if (st->gen == have || (size_t)st->w * (size_t)st->h > cap) return 0;
    for (int y = 0; y < st->h; ++y)
        for (int x = 0; x < st->w; ++x)
            px[y * st->w + x] = scene((x + st->frames * 4.0) / st->w, (double)y / st->h, 3);
    return 1;
}

static void fake_preview_stop(void)
{
    if (g_fp_on) ++g_fp_stops;
    g_fp_on = 0;
}

static void fake_discovery(ui_model_t *m)
{
    m->diag_start = fake_diag_start;
    m->diag_get = fake_diag_get;
    m->diag_stop = fake_diag_stop;
    m->preview_start = fake_preview_start;
    m->preview_get = fake_preview_get;
    m->preview_stop = fake_preview_stop;
    m->disc_test = fake_disc_test;
    m->disc_assign_manual = fake_disc_assign_manual;
    m->disc_edit_manual = fake_disc_edit_manual;
    m->chan_swap = fake_chan_swap;
    m->chan_reorder = fake_chan_reorder;
    m->chan_picture = fake_chan_picture;
    m->chan_pictures_drop = fake_chan_pictures_drop;
    m->disc_scan = fake_disc_scan;
    m->disc_password = fake_disc_password;
    m->disc_stop = fake_disc_stop;
    m->disc_gen = NULL;                 /* the fakes change under it: read on every poll of a search */
    m->disc_devices = fake_disc_devices;
    m->disc_job = fake_disc_job;
    m->disc_ip = fake_disc_ip;
    m->disc_assign = fake_disc_assign;
    m->disc_autoadd = fake_disc_autoadd;
}

static uint32_t g_fb[W * H];
static int      g_mouse[2];             /* pipe: test -> evdev reader */
static int      g_px = W / 2, g_py = H / 2;
static const char *g_out;

static uint32_t fake_ms(void) { return g_ms; }

static void flush_cb(lv_display_t *d, const lv_area_t *a, uint8_t *px)
{
    (void)a;
    (void)px;
    lv_display_flush_ready(d);
}

static void run(int ms)
{
    for (int t = 0; t < ms; t += 5) {
        g_ms += 5;
        lv_timer_handler();
    }
}

/* The same with real time for a worker thread to get its turn in. */
static void run_slept(int ms)
{
    struct timespec ts = { 0, 50 * 1000000L };
    nanosleep(&ts, NULL);
    run(ms);
}

static void ev(int type, int code, int value)
{
    vg_input_event_t e = { .type = (unsigned short)type, .code = (unsigned short)code, .value = value };
    if (write(g_mouse[1], &e, sizeof e) != (ssize_t)sizeof e) abort();
}

static void move_to(int x, int y)
{
    ev(EV_REL, REL_X, x - g_px);
    ev(EV_REL, REL_Y, y - g_py);
    ev(EV_SYN, SYN_REPORT, 0);
    g_px = x < 0 ? 0 : x > W - 1 ? W - 1 : x;
    g_py = y < 0 ? 0 : y > H - 1 ? H - 1 : y;
    run(60);
}

static void button(int code)
{
    ev(EV_KEY, code, 1);
    ev(EV_SYN, SYN_REPORT, 0);
    run(40);
    ev(EV_KEY, code, 0);
    ev(EV_SYN, SYN_REPORT, 0);
    run(60);
}

static void click_at(int x, int y)
{
    move_to(x, y);
    button(BTN_LEFT);
}

/* A camera's picture, made up: sky, a sun, a hill, a road, houses with
 * lit windows, and some grain; `seed` varies it from tile to tile. u, v
 * in 0..1. 0xRRGGBB. */
static uint32_t scene(double u, double v, int seed)
{
    unsigned n = (unsigned)(u * 997 + v * 7919 + seed * 131) * 2654435761u;
    int grain = (int)(n >> 28) - 8;
    double r, g, b;
    double hill = 0.55 + 0.08 * __builtin_sin(u * 6.0 + seed) + 0.03 * __builtin_sin(u * 17.0);
    if (v < hill) {                                 /* sky, lighter to the horizon */
        r = 70 + 120 * v; g = 120 + 100 * v; b = 200 + 40 * v;
        double du = u - (0.2 + 0.1 * (seed % 5)), dv = v - 0.18;
        if (du * du + dv * dv < 0.004) r = 255, g = 245, b = 210;          /* the sun */
        if (v > hill - 0.18 && ((int)(u * 9 + seed) % 3) == 0) {         /* a house */
            r = 150; g = 120; b = 100;
            if (((int)(u * 60) % 4 == 1) && ((int)(v * 60) % 4 == 1)) r = 255, g = 230, b = 120;
        }
    } else if (__builtin_fabs(u - 0.5 - 0.3 * (v - hill)) < 0.06 + 0.25 * (v - hill)) {
        r = g = b = 80 + 40 * v;                    /* the road */
        if (__builtin_fabs(u - 0.5 - 0.3 * (v - hill)) < 0.006 && (int)(v * 40) % 2) r = g = b = 240;
    } else {
        r = 60 + 40 * v; g = 110 + 30 * v; b = 50;  /* grass */
    }
    r += grain; g += grain; b += grain;
    r = r < 0 ? 0 : r > 255 ? 255 : r; g = g < 0 ? 0 : g > 255 ? 255 : g; b = b < 0 ? 0 : b > 255 ? 255 : b;
    return (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
}

/* Where tile t's point x, y shows, as u, v of its picture, under the
 * platform's zoom for decoder `ch` (what the tile shows at 1x, a part of
 * it enlarged over the tile, as hal_display_set_zoom does it). */
static void zoomed_uv(int ch, int x, int y, int tx, int ty, int tw, int th, double *u, double *v)
{
    *u = (double)(x - tx) / tw;
    *v = (double)(y - ty) / th;
    const vg_rect_t *z = ch >= 0 && ch < 16 ? &g_hzoom[ch] : NULL;
    if (!z || z->w <= 0) return;
    *u = (z->x + *u * z->w) / 65536.0;
    *v = (z->y + *v * z->h) / 65536.0;
}

/* The picture behind a hole pixel: the tile it is in (the rectangles
 * handed to show_tiles), else the whole screen's. */
static uint32_t video_at(int x, int y)
{
    double u, v;
    /* Playback: its decoders' tiles, a picture where one is fed. */
    for (int i = 0; ui_play_is_open() && i < 4; ++i) {
        const vg_rect_t *t = &g_htile[i];
        if (t->w && x >= t->x && x < t->x + t->w && y >= t->y && y < t->y + t->h) {
            zoomed_uv(i, x, y, t->x, t->y, t->w, t->h, &u, &v);
            return __atomic_load_n(&g_fdec[i].open, __ATOMIC_SEQ_CST) ? scene(u, v, i + 3) : 0x000000;
        }
    }
    for (int i = 0; i < UI_MAX_CHANNELS; ++i) {
        const ui_rect_t *t = &g_tiles[i];
        if (t->w && x >= t->x && x < t->x + t->w && y >= t->y && y < t->y + t->h) {
            ui_chan_t st;
            shots_status(i, &st);
            /* A picture only where the camera's video is decoded (or
             * everywhere, to judge the text over a picture). */
            if (!g_video_all && (st.status != UI_CH_LIVE || st.no_decoder)) return 0x000000;
            zoomed_uv(i, x, y, t->x, t->y, t->w, t->h, &u, &v);
            return scene(u, v, i);
        }
    }
    return scene((double)x / W, (double)y / H, 0);
}

/* --lang CODE: the screenshots in another language; --lang pseudo: every
 * marked text as "<<text....>>" (the real brackets are Latin-1's), twice
 * its bytes, which shows the texts nobody marked for translation and the
 * buffers too small for a longer language (docs/i18n.md). The tests' own
 * English texts then find the translated ones. */
static const char *g_lang_opt, *g_fmt_opt;
static int g_miss;
static int         g_pseudo;

#define PS_OPEN  "\xc2\xab"
#define PS_CLOSE "\xc2\xbb"
#define PS_PAD   "\xc2\xb7"

static const char *pseudo(const char *en)
{
    static struct ps { struct ps *next; char *en, *out; } *tab[4096];
    unsigned h = 5381;
    for (const char *c = en; *c; ++c) h = h * 33 + (unsigned char)*c;
    struct ps **b = &tab[h % 4096];
    for (struct ps *e = *b; e; e = e->next)
        if (!strcmp(e->en, en)) return e->out;
    size_t n = strlen(en), pad = strstr(en, "\n") || n < 3 ? 0 : n / 2;
    struct ps *e = calloc(1, sizeof *e);
    e->en = strdup(en);
    e->out = malloc(n + pad * 2 + 5);
    char *o = e->out;
    /* the symbol a text starts with stays first */
    const char *t = en;
    while ((unsigned char)*t >= 0xee || *t == ' ' || ((unsigned char)*t & 0xc0) == 0x80) *o++ = *t++;
    o += sprintf(o, "%s", PS_OPEN);
    o = stpcpy(o, t);
    char tail = o[-1] == ' ' ? ' ' : 0;
    for (size_t i = 0; i < pad; ++i) o = stpcpy(o, PS_PAD);
    o = stpcpy(o, PS_CLOSE);
    if (tail) *o++ = ' ';
    *o = 0;
    e->next = *b;
    return (*b = e)->out;
}

/* A label's text without the pseudo-language's marks. */
static const char *plain(const char *s)
{
    static char b[4096];
    char *o = b;
    for (; *s && o < b + sizeof b - 1; ++s) {
        if (!strncmp(s, PS_OPEN, 2) || !strncmp(s, PS_CLOSE, 2) || !strncmp(s, PS_PAD, 2)) ++s;
        else *o++ = *s;
    }
    *o = 0;
    return b;
}

/* `text` in the language, its numbers ("4 windows") put back in place. */
static const char *tnum(const char *text)
{
    static char out[256];
    const char *t = ui_t(text);
    char key[256];
    int v[3] = { 0 }, n = 0;
    size_t k = 0;
    if (t != text || strlen(text) > 120) return t;
    for (const char *c = text; *c;) {
        if (isdigit((unsigned char)*c) && n < 3) {
            v[n++] = (int)strtol(c, (char **)&c, 10);
            k += (size_t)sprintf(key + k, "%%d");
        } else key[k++] = *c++;
    }
    key[k] = 0;
    t = n ? ui_t(key) : key;
    if (t == key) {                             /* "8 windows" of "8 windows  (1+7)"; a card's title in capitals */
        snprintf(key + k, sizeof key - k, "  (%%s)");
        t = ui_t(key);
        if (t != key) {
            snprintf(key, sizeof key, "%.*s", (int)(strstr(t, "  (") - t), t);
            snprintf(out, sizeof out, key, v[0]);
            return out;
        }
        size_t w = strlen(text);
        if (n || w < 2 || w > 60) return text;
        key[0] = text[0];
        for (size_t i = 1; i <= w; ++i) key[i] = (char)tolower((unsigned char)text[i]);
        t = ui_t(key);
        if (t == key) return text;
        ui_upper(out, sizeof out, t);
        return out;
    }
    snprintf(out, sizeof out, t, v[0], v[1], v[2]);
    return out;
}

/* The English text whose translation the whole label is (one that begins
 * with a symbol, a card's title in capitals), or NULL; `at` goes on from
 * the last one, for two texts translated alike. */
extern const unsigned char ui_i18n_strings[];
extern const size_t        ui_i18n_strings_len;

static const char *t_back(const char *label, int *at)
{
    static struct back { const char *tr, *en; int next; } *rows;
    static int head[8192], n;
    if (!rows) {
        const char *s = (const char *)ui_i18n_strings, *end = s + ui_i18n_strings_len;
        int lang = 0;
        while (strcmp(ui_i18n_code(lang), g_lang_opt) != 0) ++lang;
        rows = calloc(16384, sizeof *rows);
        for (n = 1; s < end && *s == 2 && n < 16384; ++n) {
            const char *f = s + 1;
            rows[n].en = f;
            for (int i = 0; i < 5 && f < end; ++i, f += strlen(f) + 1)
                if (i == lang) rows[n].tr = f;
            unsigned h = 5381;
            for (const char *c = rows[n].tr; *c; ++c) h = h * 33 + (unsigned char)*c;
            rows[n].next = head[h % 8192];
            head[h % 8192] = n;
            s = f;
        }
    }
    unsigned h = 5381;
    for (const char *c = label; *c; ++c) h = h * 33 + (unsigned char)*c;
    for (int i = *at ? rows[*at].next : head[h % 8192]; i; i = rows[i].next)
        if (!strcmp(rows[i].tr, label)) return *at = i, rows[i].en;
    return NULL;
}

/* --miss: texts looked up and not in the catalogue, or not translated.
 * Names and what a test makes up are among them: to look through. */
static const char *miss(const char *en)
{
    ui_i18n_hook(NULL);
    const char *r = ui_t(en);
    ui_i18n_hook(miss);
    if (r == en) printf("MISS %s\n", en);
    return r;
}

static int tcmp(const char *label, const char *text)
{
    /* a button's symbol and its text (ui_btn) */
    if (g_lang_opt && (unsigned char)*text == 0xef && !strncmp(label, text, 5) && text[3] == ' ' && text[5])
        label += 5, text += 5;
    int r = strcmp(label, text);
    if (r && g_pseudo) r = strcmp(plain(label), text);
    if (r && g_lang_opt && !g_pseudo) {
        const char *en;
        r = strcmp(label, tnum(text));
        for (int at = 0; r && (en = t_back(label, &at));) r = strcmp(en, text);
    }
    return r;
}

static const char *tstr(const char *label, const char *text)
{
    const char *r = strstr(label, text);
    if (!r && g_pseudo && strstr(plain(label), text)) r = label;
    if (!r && g_lang_opt && !g_pseudo) {
        const char *en;
        r = strstr(label, tnum(text));
        for (int at = 0; !r && (en = t_back(label, &at));) r = strstr(en, text) ? label : NULL;
    }
    return r;
}

/* Texts on the screen that are not marked, or lost their end. */
static void pseudo_text(const char *shot_name, const char *t)
{
    static char *seen[8192];
    int depth = 0, opens = 0, closes = 0, letters = 0, best = 0;
    for (const char *c = t; *c; ++c) {
        if (!strncmp(c, PS_OPEN, 2)) ++depth, ++opens, ++c, letters = 0;
        else if (!strncmp(c, PS_CLOSE, 2)) --depth, ++closes, ++c, letters = 0;
        else if (depth <= 0 && isalpha((unsigned char)*c)) best = ++letters > best ? letters : best;
        else letters = 0;
    }
    if (best < 3 && opens == closes) return;
    size_t i = 0;
    for (; i < 8192 && seen[i]; ++i)
        if (!strcmp(seen[i], t)) return;
    if (i < 8192) seen[i] = strdup(t);
    fprintf(stderr, "%s %s: ", opens != closes ? "CUTOFF" : "UNMARKED", shot_name);
    for (const char *c = t; *c; ++c) fputs(*c == '\n' ? "\\n" : (char[]){ *c, 0 }, stderr);
    fputc('\n', stderr);
}

static void pseudo_check(const char *shot_name, lv_obj_t *o)
{
    if (!lv_obj_is_visible(o) && lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return;
    if (lv_obj_check_type(o, &lv_label_class) && lv_label_get_text(o)) pseudo_text(shot_name, lv_label_get_text(o));
    if (lv_obj_check_type(o, &lv_dropdown_class)) pseudo_text(shot_name, lv_dropdown_get_options(o));
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) pseudo_check(shot_name, lv_obj_get_child(o, (int32_t)i));
}

/* --lint (with --shots): what each screenshot shows clipped or on top of
 * other text, on stderr: a label whose text does not fit it, a widget
 * cut off by a container that does not scroll that way, or two texts
 * over each other. For looking at the UI's sizes (display.ui_scale), not
 * a test: some are meant (a long name cut with dots). */
static int g_lint;

static int lint_kind(lv_obj_t *o)
{
    static const lv_obj_class_t *const k[] = { &lv_label_class, &lv_image_class, &lv_button_class,
                                               &lv_textarea_class, &lv_dropdown_class, &lv_switch_class,
                                               &lv_slider_class };
    for (size_t i = 0; i < sizeof k / sizeof k[0]; ++i)
        if (lv_obj_check_type(o, k[i])) return 1;
    return 0;
}

static void lint_name(lv_obj_t *o, char *buf, size_t cap)
{
    lv_obj_t *l = lv_obj_check_type(o, &lv_label_class) ? o : NULL;
    for (uint32_t i = 0; !l && i < lv_obj_get_child_count(o); ++i)
        if (lv_obj_check_type(lv_obj_get_child(o, (int32_t)i), &lv_label_class)) l = lv_obj_get_child(o, (int32_t)i);
    const char *t = l ? lv_label_get_text(l) : "";
    snprintf(buf, cap, "%s '%.40s'", lv_obj_check_type(o, &lv_label_class) ? "label" : lv_obj_check_type(o, &lv_image_class) ? "image" : "widget", t ? t : "");
    for (char *c = buf; *c; ++c)
        if (*c == '\n') *c = ' ';
}

/* The text's own area in label `l` (left, centred or right in it). */
static int lint_text_area(lv_obj_t *l, lv_area_t *a, int32_t *tw, int32_t *th)
{
    const char *t = lv_label_get_text(l);
    if (!t || !*t) return 0;
    const lv_font_t *f = lv_obj_get_style_text_font(l, LV_PART_MAIN);
    lv_point_t sz;
    int wrap = lv_label_get_long_mode(l) == LV_LABEL_LONG_WRAP;
    lv_area_t c;
    lv_obj_get_content_coords(l, &c);
    lv_text_get_size(&sz, t, f, lv_obj_get_style_text_letter_space(l, 0), lv_obj_get_style_text_line_space(l, 0),
                     wrap ? lv_area_get_width(&c) : LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    *tw = sz.x;
    *th = sz.y;
    *a = c;
    int32_t w = LV_MIN(sz.x, lv_area_get_width(&c));
    lv_text_align_t al = lv_obj_get_style_text_align(l, 0);
    if (al == LV_TEXT_ALIGN_CENTER) a->x1 += (lv_area_get_width(&c) - w) / 2;
    else if (al == LV_TEXT_ALIGN_RIGHT) a->x1 = c.x2 + 1 - w;
    a->x2 = a->x1 + w - 1;
    a->y2 = a->y1 + LV_MIN(sz.y, lv_area_get_height(&c)) - 1;
    return 1;
}

#define LINT_LABELS 1024
static lv_obj_t *g_lint_l[LINT_LABELS];
static lv_area_t g_lint_a[LINT_LABELS];
static int       g_lint_n;

/* With --formats DD.MM.YYYY,12h: a text that still says a date as ISO's
 * or a time in 24 hours. */
static int stray_format(const char *t)
{
    for (const char *p = t; *p; ++p) {
        int y, m, d, n = 0;
        if (p > t && (isalnum((unsigned char)p[-1]) || p[-1] == ':')) continue;
        if (sscanf(p, "%4d-%2d-%2d%n", &y, &m, &d, &n) == 3 && n == 10) return 1;
        n = 0;
        if (sscanf(p, "%2d:%2d%n", &y, &m, &n) == 2 && n >= 4 && p[n - 3] == ':') {
            const char *e = p + n;
            if (*e == ':' && isdigit((unsigned char)e[1])) e += 3;
            if (*e == ':') continue;            /* a MAC address */
            e += strspn(e, " ");
            if (strncmp(e, _("AM"), strlen(_("AM"))) && strncmp(e, _("PM"), strlen(_("PM")))) return 1;
        }
    }
    return 0;
}

static void lint_obj(const char *shot_name, lv_obj_t *o)
{
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) lint_obj(shot_name, lv_obj_get_child(o, (int32_t)i));
    if (!lint_kind(o) || !lv_obj_is_visible(o) || lv_obj_get_width(o) <= 0) return;
    char nm[96];
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    if (g_fmt_opt && !strcmp(g_fmt_opt, "DD.MM.YYYY,12h")) {
        const char *t = lv_obj_check_type(o, &lv_label_class) ? lv_label_get_text(o)
                        : lv_obj_check_type(o, &lv_textarea_class) ? lv_textarea_get_text(o) : "";
        if (stray_format(t)) fprintf(stderr, "FORMAT %s: %.90s\n", shot_name, t);
    }
    if (lv_obj_check_type(o, &lv_label_class)) {
        lv_area_t ta;
        int32_t tw, th;
        if (lint_text_area(o, &ta, &tw, &th)) {
            int32_t cw = lv_obj_get_content_width(o), ch = lv_obj_get_content_height(o);
            lv_label_long_mode_t m = lv_label_get_long_mode(o);
            lint_name(o, nm, sizeof nm);
            if (m != LV_LABEL_LONG_WRAP && tw > cw + 1)
                fprintf(stderr, "LINT %s: %s cut: text %d px wide in %d\n", shot_name, nm, (int)tw, (int)cw);
            else if (m == LV_LABEL_LONG_WRAP && th > ch + 1)
                fprintf(stderr, "LINT %s: %s cut: text %d px high in %d\n", shot_name, nm, (int)th, (int)ch);
            if (g_lint_n < LINT_LABELS) {
                g_lint_l[g_lint_n] = o;
                g_lint_a[g_lint_n++] = ta;
            }
        }
    }
    /* Cut off by an ancestor that does not scroll that way. */
    for (lv_obj_t *p = lv_obj_get_parent(o); p && lv_obj_get_parent(p); p = lv_obj_get_parent(p)) {
        if (lv_obj_has_flag(p, LV_OBJ_FLAG_OVERFLOW_VISIBLE)) continue;
        lv_area_t pa;
        lv_obj_get_coords(p, &pa);
        int scroll = lv_obj_has_flag(p, LV_OBJ_FLAG_SCROLLABLE);
        lv_dir_t dir = lv_obj_get_scroll_dir(p);
        int hor = (a.x1 < pa.x1 - 1 || a.x2 > pa.x2 + 1) && !(scroll && (dir & LV_DIR_HOR));
        int ver = (a.y1 < pa.y1 - 1 || a.y2 > pa.y2 + 1) && !(scroll && (dir & LV_DIR_VER));
        if (hor || ver) {
            lint_name(o, nm, sizeof nm);
            fprintf(stderr, "LINT %s: %s at %d,%d %dx%d cut by its container (%d,%d %dx%d)%s%s\n", shot_name, nm,
                    (int)a.x1, (int)a.y1, (int)lv_area_get_width(&a), (int)lv_area_get_height(&a), (int)pa.x1,
                    (int)pa.y1, (int)lv_area_get_width(&pa), (int)lv_area_get_height(&pa), hor ? " sideways" : "",
                    ver ? " vertically" : "");
            break;
        }
    }
    if (a.x1 < 0 || a.y1 < 0 || a.x2 >= W || a.y2 >= H) {
        lint_name(o, nm, sizeof nm);
        fprintf(stderr, "LINT %s: %s off the screen at %d,%d %dx%d\n", shot_name, nm, (int)a.x1, (int)a.y1,
                (int)lv_area_get_width(&a), (int)lv_area_get_height(&a));
    }
}

static int lint_related(lv_obj_t *a, lv_obj_t *b)
{
    for (lv_obj_t *p = a; p; p = lv_obj_get_parent(p))
        if (p == b) return 1;
    for (lv_obj_t *p = b; p; p = lv_obj_get_parent(p))
        if (p == a) return 1;
    return 0;
}

static void lint(const char *shot_name)
{
    g_lint_n = 0;
    lint_obj(shot_name, front());
    lint_obj(shot_name, lv_layer_top());
    for (int i = 0; i < g_lint_n; ++i)
        for (int j = i + 1; j < g_lint_n; ++j) {
            const lv_area_t *p = &g_lint_a[i], *q = &g_lint_a[j];
            int32_t w = LV_MIN(p->x2, q->x2) - LV_MAX(p->x1, q->x1) + 1;
            int32_t h = LV_MIN(p->y2, q->y2) - LV_MAX(p->y1, q->y1) + 1;
            if (w < 3 || h < 3 || lint_related(g_lint_l[i], g_lint_l[j])) continue;
            char a[96], b[96];
            lint_name(g_lint_l[i], a, sizeof a);
            lint_name(g_lint_l[j], b, sizeof b);
            fprintf(stderr, "LINT %s: %s over %s\n", shot_name, a, b);
        }
}

/* Every screenshot, in the tests and with --shots (at any --scale): no
 * two things to click on over each other or closer than VG_SPACE_XS, and
 * no text over a control or another text it is not part of. A control is
 * LVGL's buttons, fields, drop-downs, switches, sliders, check boxes and
 * button matrices, or anything clickable with a click handler or in a
 * focus group; each is taken as much of it as shows (cut by what clips
 * it, a list scrolled under its header). Meant, so not reported: one
 * inside the other (a button and its label, a list and its rows); the
 * top layer (popups, toasts) against the screen under it; a backdrop or
 * click catcher over the whole screen; controls in two absolutely placed
 * containers stacked on purpose (the navbar over the tiles, the PTZ panel
 * over the video); pictures edge to edge (a split's tiles) and a list's
 * rows against each other; text on a picture (the tiles' OSD). Returns
 * how many it found, each on stderr as a GAP line. */
#define GAP_OBJS 1024
static struct gap_obj {
    lv_obj_t *o;
    lv_area_t a;
    int       text;                     /* a label (its text's own area), not a control */
    int       cut;                      /* partly hidden by what clips it (scrolled under a bar) */
} g_gap[GAP_OBJS];
static int g_gap_n;

static int gap_control(lv_obj_t *o)
{
    static const lv_obj_class_t *const k[] = { &lv_button_class, &lv_textarea_class, &lv_dropdown_class,
                                               &lv_switch_class, &lv_slider_class,   &lv_checkbox_class,
                                               &lv_buttonmatrix_class };
    for (size_t i = 0; i < sizeof k / sizeof k[0]; ++i)
        if (lv_obj_check_type(o, k[i])) return 1;
    if (!lv_obj_has_flag(o, LV_OBJ_FLAG_CLICKABLE)) return 0;
    if (lv_obj_get_group(o)) return 1;
    for (uint32_t i = 0; i < lv_obj_get_event_count(o); ++i) {
        lv_event_dsc_t *d = lv_obj_get_event_dsc(o, i);
        uint32_t f = d ? d->filter & ~LV_EVENT_PREPROCESS : 0;
        if (f == LV_EVENT_CLICKED || f == LV_EVENT_SHORT_CLICKED || f == LV_EVENT_PRESSED ||
            f == LV_EVENT_RELEASED || f == LV_EVENT_LONG_PRESSED)
            return 1;
    }
    return 0;
}

/* What of `a` shows: cut by every ancestor that clips its children (a
 * list scrolled under its header shows only its rows' visible part). */
static int gap_clip(lv_obj_t *o, lv_area_t *a)
{
    for (lv_obj_t *p = lv_obj_get_parent(o); p; p = lv_obj_get_parent(p)) {
        if (lv_obj_has_flag(p, LV_OBJ_FLAG_OVERFLOW_VISIBLE) && lv_obj_get_parent(p)) continue;
        lv_area_t c;
        lv_obj_get_coords(p, &c);
        a->x1 = LV_MAX(a->x1, c.x1);
        a->y1 = LV_MAX(a->y1, c.y1);
        a->x2 = LV_MIN(a->x2, c.x2);
        a->y2 = LV_MIN(a->y2, c.y2);
    }
    a->x1 = LV_MAX(a->x1, 0);
    a->y1 = LV_MAX(a->y1, 0);
    a->x2 = LV_MIN(a->x2, W - 1);
    a->y2 = LV_MIN(a->y2, H - 1);
    return a->x2 >= a->x1 && a->y2 >= a->y1;
}

static void gap_collect(lv_obj_t *o)
{
    if (lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return;
    int ctl = gap_control(o);
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) gap_collect(lv_obj_get_child(o, (int32_t)i));
    if (!lv_obj_is_visible(o) || lv_obj_get_width(o) <= 0 || lv_obj_get_height(o) <= 0) return;
    if (lv_obj_get_style_opa_recursive(o, LV_PART_MAIN) < LV_OPA_10 || g_gap_n >= GAP_OBJS) return;
    struct gap_obj *g = &g_gap[g_gap_n];
    if (ctl) {
        lv_obj_get_coords(o, &g->a);
        g->text = 0;
    } else if (lv_obj_check_type(o, &lv_label_class)) {
        int32_t tw, th;
        if (!lint_text_area(o, &g->a, &tw, &th)) return;
        g->text = 1;
    } else {
        return;
    }
    lv_area_t whole = g->a;
    if (!gap_clip(o, &g->a)) return;
    g->cut = memcmp(&whole, &g->a, sizeof whole) != 0;
    /* a field's text shows whole a little longer than the field does */
    for (lv_obj_t *p = lv_obj_get_parent(o); p && g->text && !g->cut; p = lv_obj_get_parent(p)) {
        if (!gap_control(p)) continue;
        lv_area_t f;
        lv_obj_get_coords(p, &f);
        whole = f;
        g->cut = !gap_clip(p, &f) || memcmp(&whole, &f, sizeof whole) != 0;
    }
    /* The whole screen: a backdrop or a click catcher, under everything on purpose. */
    if (!g->text && g->a.x1 == 0 && g->a.y1 == 0 && g->a.x2 == W - 1 && g->a.y2 == H - 1) return;
    g->o = o;
    ++g_gap_n;
}

static lv_obj_t *gap_root(lv_obj_t *o)
{
    while (lv_obj_get_parent(o)) o = lv_obj_get_parent(o);
    return o;
}

/* `o`'s ancestor (or itself) that is the child of `top`. */
static lv_obj_t *gap_branch(lv_obj_t *o, lv_obj_t *top)
{
    while (o && lv_obj_get_parent(o) != top) o = lv_obj_get_parent(o);
    return o;
}

static lv_obj_t *gap_common(lv_obj_t *a, lv_obj_t *b)
{
    for (lv_obj_t *p = a; p; p = lv_obj_get_parent(p))
        for (lv_obj_t *q = b; q; q = lv_obj_get_parent(q))
            if (p == q) return p;
    return NULL;
}

static int gap_stacked(lv_obj_t *a, lv_obj_t *b)
{
    lv_obj_t *top = gap_common(a, b);
    lv_obj_t *ba = gap_branch(a, top), *bb = gap_branch(b, top);
    if (!ba || !bb) return 0;
    lv_area_t ra, rb;
    lv_obj_get_coords(ba, &ra);
    lv_obj_get_coords(bb, &rb);
    if (LV_MAX(ra.x1, rb.x1) > LV_MIN(ra.x2, rb.x2) || LV_MAX(ra.y1, rb.y1) > LV_MIN(ra.y2, rb.y2)) return 0;
    /* In a flex or grid layout two children are never meant to overlap. */
    int free_a = lv_obj_has_flag_any(ba, LV_OBJ_FLAG_FLOATING | LV_OBJ_FLAG_IGNORE_LAYOUT);
    int free_b = lv_obj_has_flag_any(bb, LV_OBJ_FLAG_FLOATING | LV_OBJ_FLAG_IGNORE_LAYOUT);
    if (lv_obj_get_style_layout(top, LV_PART_MAIN) != LV_LAYOUT_NONE && !free_a && !free_b) return 0;
    /* Stacked: one container over the other, not two controls side by side. */
    return ba != a || bb != b;
}

static int gap_is_button(lv_obj_t *o)
{
    return lv_obj_check_type(o, &lv_button_class) || lv_obj_check_type(o, &lv_dropdown_class) ||
           lv_obj_check_type(o, &lv_textarea_class);
}

/* A picture (a video tile, the playback video): text on it is its OSD. */
static int gap_osd(lv_obj_t *o)
{
    int big = UI_PX(64);
    for (; o; o = lv_obj_get_parent(o))
        if (!lv_obj_check_type(o, &lv_label_class) && !gap_is_button(o) && gap_control(o) &&
            lv_obj_get_width(o) >= big && lv_obj_get_height(o) >= big)
            return 1;
    return 0;
}

/* Meant to touch: the video tiles of a split (pictures, edge to edge),
 * and a list's rows (a row against the next one, or against what is in
 * it). Two buttons are never meant to. */
static int gap_meant(lv_obj_t *a, lv_obj_t *b)
{
    int big = UI_PX(64);
    if (!gap_is_button(a) && !gap_is_button(b) && lv_obj_get_width(a) >= big && lv_obj_get_height(a) >= big &&
        lv_obj_get_width(b) >= big && lv_obj_get_height(b) >= big)
        return 1;
    lv_obj_t *top = gap_common(a, b);
    lv_obj_t *ra = gap_branch(a, top), *rb = gap_branch(b, top);
    if (!ra || !rb || (ra != a && rb != b)) return 0;
    lv_area_t x, y;
    lv_obj_get_coords(ra, &x);
    lv_obj_get_coords(rb, &y);
    int32_t w = lv_area_get_width(&x);
    return x.x1 == y.x1 && x.x2 == y.x2 && w >= 4 * lv_area_get_height(&x) && w >= 4 * lv_area_get_height(&y) &&
           (x.y2 < y.y1 || y.y2 < x.y1);
}

/* A table's ruled lines: a row's border on one side only (a header's
 * line under it, a row's under each). */
#define GAP_RULES 256
static struct {
    lv_obj_t *o;
    lv_area_t a;
} g_rule[GAP_RULES];
static int g_rule_n;

static int gap_ruled(lv_obj_t *o)
{
    if (lv_obj_get_style_border_width(o, LV_PART_MAIN) <= 0) return 0;
    lv_border_side_t side = lv_obj_get_style_border_side(o, LV_PART_MAIN);
    return side == LV_BORDER_SIDE_BOTTOM || side == LV_BORDER_SIDE_TOP;
}

/* `o` in a ruled row: one of a list's rows, which touch on purpose. */
static int gap_in_row(lv_obj_t *o)
{
    for (lv_obj_t *p = lv_obj_get_parent(o); p; p = lv_obj_get_parent(p))
        if (gap_ruled(p)) return 1;
    return 0;
}

/* `o` in an open drop-down's list: over the page on purpose. */
static int gap_in_list(lv_obj_t *o)
{
    for (; o; o = lv_obj_get_parent(o))
        if (lv_obj_check_type(o, &lv_dropdownlist_class)) return 1;
    return 0;
}

static void gap_rules(lv_obj_t *o)
{
    if (lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return;
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) gap_rules(lv_obj_get_child(o, (int32_t)i));
    int32_t bw = lv_obj_get_style_border_width(o, LV_PART_MAIN);
    lv_border_side_t side = lv_obj_get_style_border_side(o, LV_PART_MAIN);
    if (bw <= 0 || (side != LV_BORDER_SIDE_BOTTOM && side != LV_BORDER_SIDE_TOP) || g_rule_n >= GAP_RULES) return;
    if (lv_obj_get_style_border_opa(o, LV_PART_MAIN) < LV_OPA_10 || !lv_obj_is_visible(o)) return;
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    if (side == LV_BORDER_SIDE_BOTTOM) a.y1 = a.y2 - bw + 1;
    else a.y2 = a.y1 + bw - 1;
    if (!gap_clip(o, &a)) return;
    g_rule[g_rule_n].o = o;
    g_rule[g_rule_n++].a = a;
}

static int gaps(const char *shot_name)
{
    g_gap_n = 0;
    gap_collect(front());
    gap_collect(lv_layer_top());
    int found = 0, min = VG_SPACE_XS;
    /* A text against a ruled line: a note squeezed under a table's header
     * (a list's rows against each other are meant to touch). */
    g_rule_n = 0;
    gap_rules(front());
    gap_rules(lv_layer_top());
    for (int r = 0; r < g_rule_n; ++r)
        for (int i = 0; i < g_gap_n; ++i) {
            struct gap_obj *p = &g_gap[i];
            if (!p->text || p->cut || lint_related(p->o, g_rule[r].o) || gap_root(p->o) != gap_root(g_rule[r].o) ||
                gap_in_row(p->o) || gap_in_list(p->o))
                continue;
            const lv_area_t *l = &g_rule[r].a;
            int32_t dx = LV_MAX(p->a.x1, l->x1) - LV_MIN(p->a.x2, l->x2) - 1;
            int32_t dy = LV_MAX(p->a.y1, l->y1) - LV_MIN(p->a.y2, l->y2) - 1;
            if (dx >= 0 || dy >= min) continue;
            char a[96], b[96];
            lint_name(p->o, a, sizeof a);
            lint_name(g_rule[r].o, b, sizeof b);
            fprintf(stderr, "GAP %s: %s at %d,%d %dx%d %s the line of %s at %d,%d %dx%d\n", shot_name, a,
                    (int)p->a.x1, (int)p->a.y1, (int)lv_area_get_width(&p->a), (int)lv_area_get_height(&p->a),
                    dy < 0 ? "over" : "too close to", b, (int)l->x1, (int)l->y1, (int)lv_area_get_width(l),
                    (int)lv_area_get_height(l));
            ++found;
        }
    for (int i = 0; i < g_gap_n; ++i)
        for (int j = i + 1; j < g_gap_n; ++j) {
            struct gap_obj *p = &g_gap[i], *q = &g_gap[j];
            /* Gaps between the boxes on each axis; negative: they overlap that way. */
            int32_t dx = LV_MAX(p->a.x1, q->a.x1) - LV_MIN(p->a.x2, q->a.x2) - 1;
            int32_t dy = LV_MAX(p->a.y1, q->a.y1) - LV_MIN(p->a.y2, q->a.y2) - 1;
            int over = dx < 0 && dy < 0;
            /* Two controls closer than VG_SPACE_XS, or a text that close
             * to a control (a line of text just over a row of buttons): a
             * near-collision, even where nothing intersects. */
            int near = (dx < 0 && dy >= 0 && dy < min) || (dy < 0 && dx >= 0 && dx < min);
            int close = near && (!p->text || !q->text);
            if (!over && !close) continue;
            /* A text over a control by a pixel or two is its edge, not hidden text. */
            if (over && (p->text || q->text) && (dx > -3 || dy > -3)) continue;
            if (lint_related(p->o, q->o) || gap_root(p->o) != gap_root(q->o) || gap_stacked(p->o, q->o)) continue;
            if (!over && gap_meant(p->o, q->o)) continue;
            if (over && (p->text || q->text) && gap_osd(p->text ? q->o : p->o)) continue;
            char a[96], b[96];
            lint_name(p->o, a, sizeof a);
            lint_name(q->o, b, sizeof b);
            fprintf(stderr, "GAP %s: %s at %d,%d %dx%d %s %s at %d,%d %dx%d\n", shot_name, a, (int)p->a.x1,
                    (int)p->a.y1, (int)lv_area_get_width(&p->a), (int)lv_area_get_height(&p->a),
                    over ? "over" : dx >= 0 ? "too close beside" : "too close above/below", b, (int)q->a.x1,
                    (int)q->a.y1, (int)lv_area_get_width(&q->a), (int)lv_area_get_height(&q->a));
            ++found;
        }
    return found;
}

/* The check itself: two buttons in a column without a gap are found, a
 * VG_SPACE_XS between them is enough, and one over the other is found
 * however their container is laid out. On a screen of its own. */
static void test_gap_check(void)
{
    lv_obj_t *old = lv_screen_active(), *scr = lv_obj_create(NULL);
    lv_screen_load(scr);
    lv_obj_t *col = lv_obj_create(scr);
    ui_plain(col);
    lv_obj_set_size(col, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_layout(col, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_t *a = ui_btn(col, NULL, "One"), *b = ui_btn(col, NULL, "Two");
    (void)a;
    lv_refr_now(NULL);
    CHECK(gaps("gap-check-touching") == 1, "the gap check: two buttons that touch, found");
    lv_obj_set_style_pad_row(col, VG_SPACE_XS, 0);
    lv_refr_now(NULL);
    CHECK(gaps("gap-check-apart") == 0, "the gap check: VG_SPACE_XS apart, fine");
    lv_obj_set_layout(col, LV_LAYOUT_NONE);
    lv_obj_set_pos(b, UI_PX(10), UI_PX(10));
    lv_refr_now(NULL);
    CHECK(gaps("gap-check-over") == 1, "the gap check: one over the other, found");
    /* A line of text just over a button: a near-collision too. */
    lv_obj_set_layout(col, LV_LAYOUT_FLEX);
    lv_obj_delete(a);
    lv_obj_t *l = ui_label(col, "Status", VG_FONT_SM_LV, UI_C(TEXT));
    lv_obj_move_to_index(l, 0);
    lv_obj_set_style_pad_row(col, 0, 0);
    lv_refr_now(NULL);
    CHECK(gaps("gap-check-text-close") == 1, "the gap check: a text touching a button, found");
    lv_obj_set_style_pad_row(col, VG_SPACE_SM, 0);
    lv_refr_now(NULL);
    CHECK(gaps("gap-check-text-apart") == 0, "the gap check: a text VG_SPACE_SM above a button, fine");
    /* A note right under a table's header line (RAID's "No array yet"). */
    lv_obj_t *tab = lv_obj_create(scr);
    ui_plain(tab);
    lv_obj_set_pos(tab, 0, UI_PX(200));
    lv_obj_set_size(tab, UI_PX(400), LV_SIZE_CONTENT);
    lv_obj_set_layout(tab, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(tab, LV_FLEX_FLOW_COLUMN);
    lv_obj_t *head = lv_obj_create(tab);
    ui_plain(head);
    lv_obj_set_size(head, LV_PCT(100), UI_PX(30));
    lv_obj_set_style_border_side(head, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(head, 1, 0);
    lv_obj_set_style_border_color(head, UI_C(LINE), 0);
    ui_label(head, "Array", VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_t *note = ui_set_note(tab, "No array yet", UI_C(TEXT2));
    lv_refr_now(NULL);
    CHECK(gaps("gap-check-under-line") == 1, "the gap check: a note against a header's line, found");
    lv_obj_delete(note);
    ui_set_empty(tab, "No array yet");
    lv_refr_now(NULL);
    CHECK(gaps("gap-check-empty") == 0, "the gap check: ui_set_empty off the line, fine");
    lv_screen_load(old);
    lv_obj_delete(scr);
    lv_refr_now(NULL);
}

static void shot(const char *name)
{
    run(400);                           /* animations end, timers settle */
    lv_refr_now(NULL);
    if (g_lint) lint(name);
    if (g_pseudo) pseudo_check(name, lv_screen_active()), pseudo_check(name, lv_layer_top());
    int ng = gaps(name);
    CHECK(!ng, "%s: %d control(s) over or against another (GAP lines above)", name, ng);
    char path[512];
    snprintf(path, sizeof path, "%s/%s.ppm", g_out, name);
    FILE *f = fopen(path, "wb");
    if (!f) {
        CHECK(0, "cannot write %s", path);
        return;
    }
    fprintf(f, "P6\n%d %d\n255\n", W, H);
    static uint8_t row[W * 3];
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            uint32_t p = g_fb[y * W + x];
            if (g_shots && (p & 0xFFFFFF) == KEY) p = video_at(x, y);
            row[x * 3] = (uint8_t)(p >> 16);
            row[x * 3 + 1] = (uint8_t)(p >> 8);
            row[x * 3 + 2] = (uint8_t)p;
        }
        fwrite(row, 1, sizeof row, f);
    }
    fclose(f);
}

/* ---- the management pages: the system faked, the rest real ------------------------------ */

/* What the pages show and do, without a system to change: an interface,
 * disks, a clock. Time zone parsing is the real one. */
static ui_mgmt_t    g_mg;
static int          g_mg_wifi, g_mg_jobs, g_mg_formatted;
static ui_net_cfg_t g_mg_eth = { .dhcp = 0, .address = "192.168.1.20", .netmask = "255.255.255.0",
                                 .gateway = "192.168.1.1", .dns1 = "192.168.1.1", .dns2 = "8.8.8.8" };
static char         g_mg_host[64] = "nvr-hall";
static char         g_mg_zone[64] = "Europe/Berlin", g_mg_tz[96] = "CET-1CEST,M3.5.0,M10.5.0/3";
static long long    g_mg_clock;         /* the last clock set */
static int          g_mg_clock_n;

static int  fm_managed(void) { return 1; }
static void fm_status(ui_net_status_t *st, int wifi)
{
    memset(st, 0, sizeof *st);
    st->present = st->up = st->link = 1;
    st->speed = wifi ? 0 : 100;
    snprintf(st->duplex, sizeof st->duplex, "%s", wifi ? "" : "full");
    snprintf(st->mac, sizeof st->mac, "%s", wifi ? "e8:4e:06:1a:22:31" : "00:12:31:a5:7c:02");
    snprintf(st->address, sizeof st->address, "%s", wifi ? "192.168.1.57" : "192.168.1.20");
    snprintf(st->netmask, sizeof st->netmask, "255.255.255.0");
    snprintf(st->gateway, sizeof st->gateway, "192.168.1.1");
    snprintf(st->dns1, sizeof st->dns1, "192.168.1.1");
    st->mtu = 1500;
}
/* IP aliases: one of the user's and one of VNIC's (a camera at
 * 192.168.0.10), both in force. */
static ui_alias_t g_mg_al[16] = { { "eth0", "10.10.0.250/24", 0, 1 }, { "eth0", "192.168.0.250/24", 1, 1 } };
static int        g_mg_al_n = 2, g_mg_vnic = 1, g_mg_al_saves;
static int  fm_aliases_get(int *vnic, ui_alias_t *out, int max)
{
    if (vnic) *vnic = g_mg_vnic;
    int n = g_mg_al_n < max ? g_mg_al_n : max;
    memcpy(out, g_mg_al, (size_t)n * sizeof *out);
    return n;
}
static int  fm_alias_check(const char *ifname, const char *cidr, const ui_alias_t *list, int n, char *err, size_t cap)
{
    (void)ifname;
    if (!strchr(cidr, '/') || cidr[0] == '/') {
        snprintf(err, cap, "an address and its prefix: 192.168.1.250/24");
        return UI_MGMT_EINVAL;
    }
    size_t l = strcspn(cidr, "/");
    for (int i = 0; i < n; ++i)
        if (!strncmp(list[i].address, cidr, l) && list[i].address[l] == '/') {
            snprintf(err, cap, "listed already%s", list[i].is_auto ? " (VNIC's)" : "");
            return UI_MGMT_EINVAL;
        }
    if (!strncmp(cidr, "192.168.1.20/", 13)) {
        snprintf(err, cap, "192.168.1.20 is eth0's own address");
        return UI_MGMT_EINVAL;
    }
    return 0;
}
static int  fm_aliases_set(int vnic, const ui_alias_t *list, int n, char *err, size_t cap)
{
    (void)err;
    (void)cap;
    ui_alias_t keep[16];
    int k = 0;
    for (int i = 0; vnic && i < g_mg_al_n; ++i)
        if (g_mg_al[i].is_auto) keep[k++] = g_mg_al[i];
    for (int i = 0; i < n && k < 16; ++i)
        if (!list[i].is_auto) {
            keep[k] = list[i];
            keep[k++].applied = 0;          /* applied at the next look */
        }
    memcpy(g_mg_al, keep, sizeof keep);
    g_mg_al_n = k;
    g_mg_vnic = vnic;
    ++g_mg_al_saves;
    return 0;
}
static void fm_addrs(ui_net_status_t *st, const char *ifname)
{
    st->n_addrs = 0;
    snprintf(st->addrs[st->n_addrs++].address, sizeof st->addrs[0].address, "%s/24", st->address);
    for (int i = 0; i < g_mg_al_n && st->n_addrs < 8; ++i)
        if (g_mg_al[i].applied && !strcmp(g_mg_al[i].ifname, ifname)) {
            ui_addr_t *a = &st->addrs[st->n_addrs++];
            snprintf(a->address, sizeof a->address, "%s", g_mg_al[i].address);
            a->alias = 1;
            a->is_auto = g_mg_al[i].is_auto;
        }
}
static int  g_mg_vlan_n = 1, g_mg_vlan_ok = 1, g_mg_eth1, g_mg_radio;
static struct { int id; ui_net_cfg_t cfg; } g_mg_vlan[UI_VLANS_MAX] = {
    { 10, { .address = "10.0.10.2", .netmask = "255.255.255.0" } } };
/* eth0 with its VLANs, a second port without a cable (g_mg_eth1), wlan0 (g_mg_radio). */
static int  fm_ifaces_get(ui_iface_t *out, int max, int *vlans)
{
    int n = 0;
    if (vlans) *vlans = g_mg_vlan_ok;
    memset(out, 0, (size_t)max * sizeof *out);
    ui_iface_t *f = &out[n++];
    snprintf(f->name, sizeof f->name, "eth0");
    f->cfg = g_mg_eth;
    fm_status(&f->st, 0);
    fm_addrs(&f->st, "eth0");
    f->speeds[0] = 10;
    f->speeds[1] = 100;
    f->n_speeds = 2;
    f->vnic = 1;
    for (int i = 0; i < g_mg_vlan_n && n < max; ++i) {
        f = &out[n++];
        f->kind = UI_IF_VLAN;
        f->vlan = g_mg_vlan[i].id;
        snprintf(f->on, sizeof f->on, "eth0");
        snprintf(f->name, sizeof f->name, "eth0.%d", f->vlan);
        f->cfg = g_mg_vlan[i].cfg;
        fm_status(&f->st, 0);
        snprintf(f->st.address, sizeof f->st.address, "%s", f->cfg.address);
        snprintf(f->st.netmask, sizeof f->st.netmask, "%s", f->cfg.netmask);
        f->st.gateway[0] = 0;
    }
    if (g_mg_eth1 && n < max) {
        f = &out[n++];
        snprintf(f->name, sizeof f->name, "eth1");
        f->cfg.dhcp = 1;
        f->st.present = f->st.up = 1;
        f->speeds[0] = 1000;
        f->n_speeds = 1;
    }
    if (g_mg_radio && n < max) {
        f = &out[n++];
        f->kind = UI_IF_WIFI;
        snprintf(f->name, sizeof f->name, "wlan0");
        f->cfg.dhcp = 1;
        fm_status(&f->st, 1);
    }
    return n;
}
static int  fm_iface_apply(const char *name, const ui_net_cfg_t *c, char *field, size_t fcap, char *err, size_t cap)
{
    if (!c->dhcp && !c->address[0]) {
        snprintf(field, fcap, "address");
        snprintf(err, cap, "not an IPv4 address");
        return UI_MGMT_EINVAL;
    }
    if (!c->dhcp && strcmp(c->netmask, "255.255.255.0") && strcmp(c->netmask, "255.255.0.0")) {
        snprintf(field, fcap, "netmask");
        snprintf(err, cap, "not a netmask (255.255.255.0, ...)");
        return UI_MGMT_EINVAL;
    }
    if (strchr(name, '.')) {
        int i = 0, id = atoi(strchr(name, '.') + 1);
        while (i < g_mg_vlan_n && g_mg_vlan[i].id != id) ++i;
        if (i == g_mg_vlan_n) ++g_mg_vlan_n;
        g_mg_vlan[i].id = id;
        g_mg_vlan[i].cfg = *c;
        return ++g_mg_jobs;
    }
    g_mg_eth = *c;
    return ++g_mg_jobs;
}
static int  fm_iface_remove(const char *name, char *err, size_t cap)
{
    (void)err; (void)cap;
    if (g_mg_vlan_n && g_mg_vlan[g_mg_vlan_n - 1].id == atoi(strchr(name, '.') + 1)) --g_mg_vlan_n;
    return ++g_mg_jobs;
}
/* g_mg_wifi: 0 none, 1 wlan0 up (wlandev set), 2 a USB adapter plugged in
 * whose driver is not loaded yet (no wlandev). */
static char g_mg_wifi_profile[48];
static int  g_mg_wifi_scan, g_mg_wifi_polls;    /* 0 no iw; > 0 a scan answering after that many polls */
static void fm_wifi_get(ui_wifi_t *w, ui_net_status_t *st)
{
    memset(w, 0, sizeof *w);
    fm_status(st, 1);
    fm_addrs(st, "wlan0");
    if (!g_mg_wifi) return;
    w->n_adapters = 1;
    ui_radio_t *a = &w->adapters[0];
    snprintf(a->id, sizeof a->id, "148f:7601");
    snprintf(a->name, sizeof a->name, "MediaTek 802.11 n WLAN");
    snprintf(a->driver, sizeof a->driver, "mt7601u");
    snprintf(a->profile, sizeof a->profile, "mt7601u-generic");
    if (g_mg_wifi == 2) return;
    a->bound = 1;
    snprintf(w->profile, sizeof w->profile, "mt7601u-generic");
    snprintf(w->ifname, sizeof w->ifname, "wlan0");
    snprintf(w->ssid, sizeof w->ssid, "HomeNet");
    w->password_set = 1;
    w->can_scan = g_mg_wifi_scan > 0;
}
static int  fm_wifi_scan_start(char *err, size_t cap)
{
    if (!g_mg_wifi_scan) {
        snprintf(err, cap, "this firmware has no iw to scan with");
        return UI_MGMT_EFAIL;
    }
    g_mg_wifi_polls = g_mg_wifi_scan;
    return 0;
}
static int  fm_wifi_scan(ui_wifi_net_t *o, int max, char *err, size_t cap)
{
    (void)err; (void)cap;
    if (g_mg_wifi_polls-- > 0) return UI_MGMT_EBUSY;
    if (max < 2) return 0;
    memset(o, 0, 2 * sizeof *o);
    snprintf(o[0].ssid, sizeof o[0].ssid, "HomeNet");
    o[0].signal = -48;
    o[0].secured = 1;
    snprintf(o[1].ssid, sizeof o[1].ssid, "Cafe");
    o[1].signal = -71;
    return 2;
}
static int  fm_wifi_set(const char *ssid, const char *p, const char *profile, char *err, size_t cap)
{
    (void)ssid; (void)p; (void)err; (void)cap;
    snprintf(g_mg_wifi_profile, sizeof g_mg_wifi_profile, "%s", profile ? profile : "");
    return ++g_mg_jobs;
}
static int  g_mg_modem;             /* a USB modem plugged in */
static char g_mg_lte_profile[48];
static void fm_lte_get(ui_lte_t *l, ui_net_status_t *st)
{
    memset(l, 0, sizeof *l);
    memset(st, 0, sizeof *st);
    snprintf(l->profile, sizeof l->profile, "%s", g_mg_lte_profile);
    if (!g_mg_modem) return;
    l->n_modems = 2;
    l->modems[0] = (ui_radio_t){ .id = "12d1:1f01", .name = "HUAWEI_MOBILE", .driver = "usb_storage",
                                 .profile = "rndis-e3372h", .bound = 1 };
    l->modems[1] = (ui_radio_t){ .id = "2c7c:0125", .name = "Quectel EC25", .driver = "qmi_wwan" };
}
static int  fm_lte_profile(const char *profile, char *msg, size_t cap)
{
    snprintf(g_mg_lte_profile, sizeof g_mg_lte_profile, "%s", profile);
    snprintf(msg, cap, "wlandev is %s: the modem starts at the next boot", profile);
    return 0;
}
static void fm_services(ui_svc_t *d, ui_svc_t *m, ui_svc_t *a)
{
    *d = (ui_svc_t){ .last = 1795702800, .ok = 1, .result = "updated: good 203.0.113.7" };
    *m = (ui_svc_t){ 0 };
    *a = (ui_svc_t){ .last = 1795703400, .ok = 1, .result = "sent" };
}
static int  fm_job_start(void) { return ++g_mg_jobs; }
static void fm_tg_state(ui_svc_t *t)
{
    *t = (ui_svc_t){ .last = 1795703100, .ok = 0, .result = "111: sendMessage: Bad Request: chat not found" };
}
/* Webhooks: ha's last request a 200, the others none; the last tested. */
static char g_mg_hook_tested[24];
static void fm_hook_state(const char *name, ui_svc_t *t)
{
    memset(t, 0, sizeof *t);
    if (!strcmp(name, "ha")) *t = (ui_svc_t){ .last = 1795703100, .ok = 1, .result = "HTTP 200" };
    if (!strcmp(name, "nodered")) *t = (ui_svc_t){ .last = 1795703000, .ok = 0, .result = "HTTP 401" };
}
static int fm_hook_test(const char *name)
{
    snprintf(g_mg_hook_tested, sizeof g_mg_hook_tested, "%s", name);
    return ++g_mg_jobs;
}
/* The last share tested, and the saved name it was opened from. */
static ui_nas_t g_mg_nas_tested;
static char     g_mg_nas_stored[24];
static int  fm_nas_test(const ui_nas_t *n, const char *stored)
{
    g_mg_nas_tested = *n;
    snprintf(g_mg_nas_stored, sizeof g_mg_nas_stored, "%s", stored ? stored : "");
    return ++g_mg_jobs;
}
/* A kernel with SMB and NFS 4, without NFS 3. */
static int  fm_nas_support(const char *type, int v, char *why, size_t cap)
{
    if (!strcmp(type, "nfs") && v == 3) {
        snprintf(why, cap, "No NFSv3 in this kernel (CONFIG_NFS_V3)");
        return 0;
    }
    return 1;
}
/* P2P: camex on the image unless g_mg_p2p_none; "office..." connected
 * with two mesh peers, "lab" refused by its server, the others connecting. */
static int g_mg_p2p_none;
static int fm_p2p_available(char *path, size_t cap)
{
    snprintf(path, cap, "%s", g_mg_p2p_none ? "" : "/usr/bin/camex");
    return !g_mg_p2p_none;
}
/* LLDP: announced on eth0; a switch and a phone heard. g_lldp_quiet:
 * none heard; g_lldp_off: off. */
static int g_lldp_quiet, g_lldp_off;
static void fm_lldp(ui_lldp_t *o)
{
    memset(o, 0, sizeof *o);
    o->enabled = !g_lldp_off;
    o->n_ifs = 1;
    snprintf(o->ifs[0].name, sizeof o->ifs[0].name, "eth0");
    o->ifs[0].sending = 1;
    if (g_lldp_quiet) return;
    o->n_nb = 2;
    snprintf(o->nb[0].iface, sizeof o->nb[0].iface, "eth0");
    snprintf(o->nb[0].name, sizeof o->nb[0].name, "core-sw");
    snprintf(o->nb[0].port, sizeof o->nb[0].port, "Gi1/0/3 (uplink to NVR)");
    snprintf(o->nb[0].addr, sizeof o->nb[0].addr, "10.0.0.1");
    snprintf(o->nb[0].caps, sizeof o->nb[0].caps, "bridge");
    o->nb[0].vlan = 20;
    snprintf(o->nb[1].iface, sizeof o->nb[1].iface, "eth0");
    snprintf(o->nb[1].name, sizeof o->nb[1].name, "SEP001122334455");
    snprintf(o->nb[1].port, sizeof o->nb[1].port, "Port 1");
    snprintf(o->nb[1].caps, sizeof o->nb[1].caps, "bridge, telephone");
}

static int fm_p2p_states(ui_p2p_state_t *o, int max)
{
    static vigil_config_t c;
    config_get(&c);
    int n = 0;
    for (int i = 0; i < c.n_p2ps && n < max; ++i, ++n) {
        ui_p2p_state_t *x = &o[n];
        memset(x, 0, sizeof *x);
        snprintf(x->name, sizeof x->name, "%s", c.p2p[i].name);
        if (!c.p2p[i].enabled) {
            x->state = UI_P2P_OFF;
        } else if (g_mg_p2p_none) {
            x->state = UI_P2P_UNAVAILABLE;
            snprintf(x->message, sizeof x->message, "camex is not on this image");
        } else if (strstr(c.p2p[i].name, "office")) {
            x->state = UI_P2P_CONNECTED;
            snprintf(x->iface, sizeof x->iface, "tun0");
            snprintf(x->address, sizeof x->address, "10.151.232.12/16");
            snprintf(x->client_id, sizeof x->client_id, "%s", c.p2p[i].client_id[0] ? c.p2p[i].client_id
                                                                                       : "9C6B004CE02D");
            x->n_peers = 2;
            x->n_direct = 1;
            snprintf(x->peers[0], sizeof x->peers[0], "CAM-b");
            x->direct[0] = 1;
            snprintf(x->peers[1], sizeof x->peers[1], "CAM-c");
        } else if (!strcmp(c.p2p[i].name, "lab")) {
            x->state = UI_P2P_ERROR;
            x->retry_in = 8;
            x->restarts = 3;
            snprintf(x->message, sizeof x->message, "Server %s:%d does not know this network (or is not the real "
                     "server)", c.p2p[i].server, c.p2p[i].port);
        } else {
            x->state = UI_P2P_CONNECTING;
        }
    }
    return n;
}
/* Plugins: none unless g_mg_plugins; then a gateway that runs, saved here,
 * and one that is broken. */
static int         g_mg_plugins, g_pl_saves, g_pl_press, g_pl_qr;     /* g_pl_qr: its page begins with a QR code */
static ui_plugin_t g_plug[2];
static void pl_field(ui_plugin_t *p, int type, const char *key, const char *label, const char *value)
{
    ui_plugin_field_t *f = &p->field[p->n_fields++];
    f->type = type;
    snprintf(f->key, sizeof f->key, "%s", key);
    snprintf(f->label, sizeof f->label, "%s", label);
    snprintf(f->value, sizeof f->value, "%s", value);
    f->max = type == UI_PLUGIN_NUMBER ? 65535 : 64;
}
static void fm_plugins_init(void)
{
    ui_plugin_t *p = &g_plug[0];
    memset(g_plug, 0, sizeof g_plug);
    snprintf(p->id, sizeof p->id, "gate");
    snprintf(p->name, sizeof p->name, "Gateway");
    snprintf(p->version, sizeof p->version, "1.0");
    snprintf(p->about, sizeof p->about, "Watching from outside, through a server.");
    snprintf(p->message, sizeof p->message, "%s", g_pl_qr ? "" : "server.example.org");
    p->enabled = p->clients = 1;
    p->state = UI_PLUGIN_ONLINE;
    if (g_pl_qr) {
        pl_field(p, UI_PLUGIN_QR, "me", "ID", "0123456789abcdef");
        pl_field(p, UI_PLUGIN_BLOCK, "b1", "Direct", "");
        pl_field(p, UI_PLUGIN_BOOL, "direct", "Enabled", "1");
        pl_field(p, UI_PLUGIN_STATE, "direct_now", "State", "online, 203.0.113.9");
        pl_field(p, UI_PLUGIN_BLOCK, "b2", "Relay", "");
        pl_field(p, UI_PLUGIN_BOOL, "relay", "Enabled", "1");
        pl_field(p, UI_PLUGIN_STATE, "relay_now", "State", "online, 203.0.113.17");
        pl_field(p, UI_PLUGIN_TEXT, "server", "Server", "");
        pl_field(p, UI_PLUGIN_NUMBER, "at", "Port", "");
        for (int i = p->n_fields - 2; i < p->n_fields; ++i) snprintf(p->field[i].empty, sizeof p->field[i].empty, "(default)");
        p->field[p->n_fields - 1].min = -100000;
        return;
    }
    pl_field(p, UI_PLUGIN_BOOL, "relay", "Relay", "1");
    pl_field(p, UI_PLUGIN_NUMBER, "port", "Port", "6000");
    snprintf(p->field[1].show_if, sizeof p->field[1].show_if, "relay");
    pl_field(p, UI_PLUGIN_LIST, "way", "Way", "b");
    p->field[2].n_opt = 2;
    snprintf(p->field[2].opt[0].value, 32, "a");
    snprintf(p->field[2].opt[0].label, 48, "Direct");
    snprintf(p->field[2].opt[1].value, 32, "b");
    snprintf(p->field[2].opt[1].label, 48, "Server");
    pl_field(p, UI_PLUGIN_PASSWORD, "key", "Password", "***");
    pl_field(p, UI_PLUGIN_STATE, "address", "Address", "203.0.113.9");
    pl_field(p, UI_PLUGIN_BUTTON, "test", "Send a test", "");
    p = &g_plug[1];
    snprintf(p->id, sizeof p->id, "other");
    snprintf(p->name, sizeof p->name, "Other");
    snprintf(p->message, sizeof p->message, "others than root may write to its files");
    p->state = UI_PLUGIN_ERROR;
}
static int fm_plugin_count(void) { return g_mg_plugins; }
static int fm_plugins(ui_plugin_t *o, int max, const char *lang)
{
    (void)lang;
    int n = g_mg_plugins < max ? g_mg_plugins : max;
    memcpy(o, g_plug, (size_t)n * sizeof *o);
    return n;
}
static int fm_plugin_clients(ui_plugin_client_t *o, int max)
{
    (void)max;
    snprintf(o->user, sizeof o->user, "viewer");
    snprintf(o->from, sizeof o->from, "198.51.100.7 (Gateway relay)");
    o->streams = 4;
    return 1;
}
static int fm_plugin_press(const char *id, const char *key)
{
    g_pl_press += !strcmp(id, "gate") && !strcmp(key, "test");
    return 0;
}
static int fm_plugin_save(const char *id, int enabled, int n, const char *const *key, const char *const *value,
                          char *field, size_t fcap, char *err, size_t cap)
{
    if (strcmp(id, "gate")) return -1;
    for (int i = 0; i < n; ++i)
        if (!strcmp(key[i], "port") && !strcmp(value[i], "6666")) {
            snprintf(field, fcap, "port");
            snprintf(err, cap, "no such setting");
            return -1;
        }
    if (enabled >= 0) {
        g_plug[0].enabled = enabled;
        g_plug[0].state = enabled ? UI_PLUGIN_ONLINE : UI_PLUGIN_OFF;
    }
    for (int i = 0; i < n; ++i)
        for (int k = 0; k < g_plug[0].n_fields; ++k)
            if (!strcmp(g_plug[0].field[k].key, key[i]))
                snprintf(g_plug[0].field[k].value, sizeof g_plug[0].field[k].value, "%s", value[i]);
    ++g_pl_saves;
    return 0;
}
/* The rights they bring: who comes in, a switch; those of admin, user, a
 * third group and the system account. */
#define RT_SYS 3
static int g_rt[2][RT_SYS + 1];
static int fm_rights(ui_right_t *o, int max, const char *lang)
{
    (void)lang;
    if (!g_mg_plugins || max < 2) return 0;
    o[0] = (ui_right_t){ "gate.in", "Gateway", "Access from outside", 1, 0 };
    o[1] = (ui_right_t){ "gate.push", "Gateway", "Test sending", 0, 0 };
    return 2;
}
static int rt_group(const char *g) { return !g ? RT_SYS : !strcmp(g, "admin") ? 0 : !strcmp(g, "user") ? 1 : 2; }
static int fm_right_of(const char *g, const char *r, int def) { (void)def; return g_rt[!strcmp(r, "gate.push")][rt_group(g)]; }
static int fm_rights_set(const ui_right_set_t *s, int n, char *err, size_t cap)
{
    (void)err;
    (void)cap;
    for (int i = 0; i < n; ++i) g_rt[!strcmp(s[i].right, "gate.push")][rt_group(s[i].group)] = s[i].level;
    return 0;
}
/* RTMP: "youtube..." live, "lab" refused by its server, the others
 * connecting; this build has rtmps:// and the AAC encoder. */
static int fm_rtmp_states(ui_rtmp_state_t *o, int max)
{
    static vigil_config_t c;
    config_get(&c);
    int n = 0;
    for (int i = 0; i < c.n_rtmp_push && n < max; ++i, ++n) {
        ui_rtmp_state_t *x = &o[n];
        memset(x, 0, sizeof *x);
        snprintf(x->name, sizeof x->name, "%s", c.rtmp_push[i].name);
        snprintf(x->server, sizeof x->server, "%s", c.rtmp_push[i].url);
        if (!c.rtmp_push[i].enabled) {
            x->state = UI_RTMP_OFF;
        } else if (strstr(c.rtmp_push[i].name, "youtube")) {
            x->state = UI_RTMP_LIVE;
            x->kbps = 4520;
            x->bytes = 1250000000LL;
            x->live_s = 37 * 60;
            x->dropped = 12;
            snprintf(x->video, sizeof x->video, "H.265 2560x1440");
            snprintf(x->audio, sizeof x->audio, "AAC 48 kHz from G.711A 8000 Hz mono");
        } else if (!strcmp(c.rtmp_push[i].name, "lab")) {
            x->state = UI_RTMP_ERROR;
            x->retry_in = 20;
            x->reconnects = 3;
            snprintf(x->message, sizeof x->message, "publish: NetStream.Publish.BadName: Stream key is in use");
        } else {
            x->state = UI_RTMP_CONNECTING;
        }
    }
    return n;
}
static void fm_rtmp_caps(int *tls, int *aac)
{
    *tls = 1;
    *aac = 1;
}
/* The office shares mounted; an NFS one's server does not answer; the
 * others not tried yet. */
static int  fm_nas_states(ui_nas_state_t *o, int max)
{
    static vigil_config_t c;
    config_get(&c);
    int n = 0;
    for (int i = 0; i < c.n_nas && n < max; ++i, ++n) {
        memset(&o[n], 0, sizeof o[n]);
        snprintf(o[n].name, sizeof o[n].name, "%s", c.nas[i].name);
        snprintf(o[n].mount, sizeof o[n].mount, "/mnt/nas/%s", c.nas[i].name);
        if (!strncmp(c.nas[i].name, "office", 6)) {
            o[n].mounted = o[n].ok = 1;
            o[n].last = 1795702800;
            snprintf(o[n].proto, sizeof o[n].proto, "SMB 2.1");
        } else if (!strcmp(c.nas[i].type, "ftp")) {
            o[n].ftp = o[n].ok = o[n].connected = 1;
            o[n].last = o[n].last_ok = 1795702800;
            o[n].done = 3;
            snprintf(o[n].proto, sizeof o[n].proto, "FTP");
        } else if (!strcmp(c.nas[i].type, "nfs")) {
            o[n].last = 1795702800;
            snprintf(o[n].result, sizeof o[n].result, "cannot mount %s:%s: the server did not answer",
                     c.nas[i].server, c.nas[i].share);
        }
    }
    return n;
}
static int  fm_curl(void) { return 1; }
static int  g_mg_move_failed;           /* the API's last move failed */
static void fm_listening(int server, ui_listen_t *out)
{
    memset(out, 0, sizeof *out);
    out->on = 1;
    snprintf(out->listen, sizeof out->listen, "%s",
             server == UI_SERVER_WEB     ? "0.0.0.0:80"
             : server == UI_SERVER_ONVIF ? "0.0.0.0:8899"
             : server == UI_SERVER_RTSP  ? "0.0.0.0:554"
             : server == UI_SERVER_NETIP ? "0.0.0.0:34567"
                                         : "0.0.0.0:8080");
    if (server == UI_SERVER_API && g_mg_move_failed)
        snprintf(out->why, sizeof out->why, "could not move to '0.0.0.0:81': port 81 is in use (another program, "
                                            "or another of vigild's servers)");
}
static int  fm_job(int id, ui_mjob_t *j)
{
    memset(j, 0, sizeof *j);
    j->id = id;
    j->state = UI_JOBST_DONE;
    snprintf(j->msg, sizeof j->msg, "done");
    return 0;
}
/* Storage > RAID: a recorder with four SATA bays, md0 a mirror of sda
 * and sdb, sdc and sdd free; the mirror clean, degraded (sdb failed) or
 * rebuilding onto sdc (g_raid). What the page asked is kept. */
enum { RAID_FX_OFF, RAID_FX_CLEAN, RAID_FX_DEGRADED, RAID_FX_REBUILD };
static int  g_raid = RAID_FX_OFF;
static char g_raid_asked[128];
static int  fm_raid_disks(ui_disk_t *o, int max)
{
    static const ui_disk_t d[] = {
        { .name = "sda", .size = 2000398934016ull, .model = "WDC WD20PURZ", .state = "raid member", .array = "md0" },
        { .name = "sdb", .size = 2000398934016ull, .model = "WDC WD20PURZ", .state = "raid member", .array = "md0" },
        { .name = "sdc", .size = 2000398934016ull, .model = "ST2000VX015", .state = "unformatted" },
        { .name = "sdd", .size = 4000787030016ull, .model = "WDC WD40PURZ", .state = "unformatted" },
        { .name = "md0", .size = 2000263577600ull, .model = "RAID 1, 2 disks", .raid = 1, .fs = "ext4",
          .mnt = "/mnt/md0", .total = 1967000000000ull, .avail = 1211000000000ull, .state = "recording",
          .uuid = "6f1c2a0e-8d4b-4c55-9a8e-1b2c3d4e5f60" },
    };
    int n = (int)(sizeof d / sizeof d[0]);
    if (n > max) n = max;
    memcpy(o, d, (size_t)n * sizeof *o);
    if (g_raid == RAID_FX_REBUILD) {
        snprintf(o[1].state, sizeof o[1].state, "unformatted");
        o[1].array[0] = 0;
        snprintf(o[2].state, sizeof o[2].state, "raid member");
        snprintf(o[2].array, sizeof o[2].array, "md0");
    }
    return n;
}
static int  fm_raid_supported(char *why, size_t cap) { (void)why; (void)cap; return 0; }
static int  fm_raid_levels(char out[][8], int max)
{
    static const char *const l[] = { "raid1", "raid0", "raid10", "raid5" };
    int n = max < 4 ? max : 4;
    for (int i = 0; i < n; ++i) snprintf(out[i], 8, "%s", l[i]);
    return n;
}
static int  fm_raids(ui_raid_t *o, int max)
{
    if (g_raid == RAID_FX_OFF || max < 1) return 0;
    memset(o, 0, sizeof *o);
    snprintf(o->name, sizeof o->name, "md0");
    snprintf(o->level, sizeof o->level, "raid1");
    snprintf(o->fs, sizeof o->fs, "ext4");
    snprintf(o->mnt, sizeof o->mnt, "/mnt/md0");
    o->raid_disks = 2;
    o->size = 2000263577600ull;
    o->progress = -1;
    o->eta = -1;
    o->n = 2;
    o->m[0] = (ui_raid_member_t){ .disk = "sda", .slot = 0, .state = UI_RAID_M_OK };
    o->m[1] = (ui_raid_member_t){ .disk = "sdb", .slot = 1, .state = UI_RAID_M_OK };
    o->state = UI_RAID_CLEAN;
    if (g_raid == RAID_FX_DEGRADED) {
        o->state = UI_RAID_DEGRADED;
        o->degraded = 1;
        o->n = 3;
        o->m[1] = (ui_raid_member_t){ .slot = 1, .state = UI_RAID_M_MISSING };
        o->m[2] = (ui_raid_member_t){ .disk = "sdb", .slot = -1, .state = UI_RAID_M_FAILED };
    } else if (g_raid == RAID_FX_REBUILD) {
        o->state = UI_RAID_REBUILDING;
        o->degraded = 1;
        o->progress = 425;
        o->eta = 5460;
        o->m[1] = (ui_raid_member_t){ .disk = "sdc", .slot = 1, .state = UI_RAID_M_REBUILDING };
    }
    return 1;
}
static int  fm_raid_create(const char *level, const char *const *disks, int n, char *err, size_t cap)
{
    (void)err;
    (void)cap;
    snprintf(g_raid_asked, sizeof g_raid_asked, "create %s:", level);
    for (int i = 0; i < n; ++i) {
        size_t l = strlen(g_raid_asked);
        snprintf(g_raid_asked + l, sizeof g_raid_asked - l, "%s%s", i ? "," : "", disks[i]);
    }
    return ++g_mg_jobs;
}
static int  fm_raid_replace(const char *md, const char *member, const char *disk, char *err, size_t cap)
{
    (void)err;
    (void)cap;
    snprintf(g_raid_asked, sizeof g_raid_asked, "replace %s:%s:%s", md, member, disk);
    return ++g_mg_jobs;
}
static int  fm_raid_delete(const char *md, char *err, size_t cap)
{
    (void)err;
    (void)cap;
    snprintf(g_raid_asked, sizeof g_raid_asked, "delete %s", md);
    return ++g_mg_jobs;
}

/* The stick (sdb) pulled out. */
static int g_fm_stick_gone;
/* Everything the Disk Manager lists at once: a disk with its one
 * partition, an array and its members, a disk of two partitions; with a
 * share (the config's nas) beside them. */
static int g_fm_mixed;
/* sda's model as long as a drive's can be: cut short in its column. */
static int g_fm_long_model;
static int  fm_mixed_disks(ui_disk_t *o, int max)
{
    static const ui_disk_t d[] = {
        { .name = "sda", .size = 4000787030016ull, .model = "WDC WD40PURZ" },
        { .name = "sda1", .parent = "sda", .is_part = 1, .size = 4000785960960ull, .fs = "ext4",
          .mnt = "/mnt/sda1", .total = 3936000000000ull, .avail = 120000000000ull, .state = "recording",
          .uuid = "0b7e5d2a-61c4-4f0e-9d1a-2c3b4d5e6f70" },
        { .name = "sdb", .size = 2000398934016ull, .model = "WDC WD20PURZ", .state = "raid member", .array = "md0" },
        { .name = "sdc", .size = 2000398934016ull, .model = "ST2000VX015", .state = "raid member", .array = "md0" },
        { .name = "md0", .size = 2000263577600ull, .model = "RAID 1, 2 disks", .raid = 1, .fs = "ext4",
          .mnt = "/mnt/md0", .total = 1967000000000ull, .avail = 61000000000ull, .state = "recording",
          .uuid = "6f1c2a0e-8d4b-4c55-9a8e-1b2c3d4e5f60" },
        { .name = "sdd", .size = 2000398934016ull, .model = "Seagate Expansion", .removable = 1, .usb = 1 },
        { .name = "sdd1", .parent = "sdd", .is_part = 1, .size = 1000204886016ull, .fs = "exfat",
          .mnt = "/mnt/sdd1", .total = 1000170000000ull, .avail = 912400000000ull, .state = "mounted",
          .uuid = "5E21-9C04", .usb = 1 },
        { .name = "sdd2", .parent = "sdd", .is_part = 1, .size = 1000193000000ull, .fs = "ext4",
          .state = "not mounted", .uuid = "c0ffee00-1111-4222-8333-944455556666", .usb = 1 },
    };
    int n = (int)(sizeof d / sizeof d[0]);
    if (n > max) n = max;
    memcpy(o, d, (size_t)n * sizeof *o);
    if (g_fm_long_model && n) snprintf(o[0].model, sizeof o[0].model, "WDC WD40EFZX-68AWUN0 Red Plus NAS");
    return n;
}

static int  fm_disks(ui_disk_t *o, int max)
{
    if (g_fm_mixed) return fm_mixed_disks(o, max);
    if (g_raid != RAID_FX_OFF) return fm_raid_disks(o, max);
    static const ui_disk_t d[] = {
        { .name = "sda", .size = 1000204886016ull, .model = "WDC WD10PURZ" },
        { .name = "sda1", .parent = "sda", .is_part = 1, .size = 1000203837440ull, .fs = "exfat",
          .mnt = "/mnt/sda1", .total = 1000170000000ull, .avail = 612400000000ull, .state = "recording",
          .uuid = "4C2A-11F0" },
        { .name = "sdb", .size = 31914983424ull, .model = "SanDisk Ultra", .removable = 1 },
        { .name = "sdb1", .parent = "sdb", .is_part = 1, .size = 31913934848ull, .fs = "vfat",
          .state = "not mounted", .uuid = "7E1D-0A3B", .usb = 1 },
    };
    int n = (int)(sizeof d / sizeof d[0]);
    if (n > max) n = max;
    memcpy(o, d, (size_t)n * sizeof *o);
    if (g_mg_formatted && n > 3) {
        snprintf(o[3].fs, sizeof o[3].fs, "ext4");
        snprintf(o[3].mnt, sizeof o[3].mnt, "/mnt/sdb1");
        snprintf(o[3].state, sizeof o[3].state, "mounted");
        o[3].total = 31900000000ull;
        o[3].avail = 31850000000ull;
    }
    return g_fm_stick_gone && n > 2 ? 2 : n;
}
static int  fm_formats(char out[][8], int max)
{
    (void)max;                          /* the firmware's: e2fsprogs, exfatprogs, busybox */
    snprintf(out[0], 8, "ext4");
    snprintf(out[1], 8, "exfat");
    snprintf(out[2], 8, "vfat");
    return 3;
}
static int  fm_disk_format(const char *name, const char *fs, const char *confirm, char *err, size_t cap)
{
    (void)fs;
    if (strcmp(name, confirm)) {
        snprintf(err, cap, "confirm must be the disk's name (%s)", name);
        return UI_MGMT_EINVAL;
    }
    g_mg_formatted = 1;
    return ++g_mg_jobs;
}
static int  fm_disk_act(const char *name, char *err, size_t cap) { (void)name; (void)err; (void)cap; return ++g_mg_jobs; }

/* Disk Maintenance: sda a WD Purple with a few remapped and pending
 * sectors and a loose cable (what sys_smart makes of such a drive), sdb
 * a USB stick without SMART; a scan as the fixture says. */
static int       g_mg_selftest = -1;
static ui_scan_t g_mg_scan;
static int  fm_smart_read(const char *disk, char *err, size_t cap)
{
    (void)disk, (void)err, (void)cap;
    return ++g_mg_jobs;
}
static int  fm_smart_get(const char *disk, ui_smart_t *o)
{
    memset(o, 0, sizeof *o);
    o->read_at = 1795000000;
    o->temp = -1;
    o->hours = -1;
    o->health = -1;
    if (strcmp(disk, "sda")) {
        o->verdict = UI_SMART_UNKNOWN;
        snprintf(o->reason, sizeof o->reason, "SMART not available: %s does not pass ATA commands (a USB stick, "
                 "a memory card, or a USB enclosure without SAT)", disk);
        return 0;
    }
    static const ui_smart_attr_t A[] = {
        { 1, 200, 200, 51, 0, 0, "Raw read error rate", "0", "" },
        { 3, 172, 169, 21, 0, 0, "Spin-up time", "2383 ms", "" },
        { 4, 100, 100, 0, 0, 0, "Start/stop count", "312", "" },
        { 5, 199, 199, 140, 1, 1, "Reallocated sectors", "24", "Sectors moved to spares: the surface is wearing" },
        { 7, 200, 200, 0, 0, 0, "Seek error rate", "0", "" },
        { 9, 78, 78, 0, 0, 0, "Power-on hours", "16234 h", "" },
        { 10, 100, 100, 0, 0, 1, "Spin retry count", "0", "" },
        { 12, 100, 100, 0, 0, 0, "Power cycles", "310", "" },
        { 192, 200, 200, 0, 0, 0, "Power-off retracts", "41", "" },
        { 193, 200, 200, 0, 0, 0, "Load/unload cycles", "1043", "" },
        { 194, 113, 102, 0, 0, 0, "Temperature", "38 C (min 20, max 45)", "" },
        { 196, 199, 199, 0, 1, 1, "Reallocation events", "6", "Times the drive moved sectors to spares" },
        { 197, 200, 200, 0, 1, 1, "Current pending sectors", "8",
          "Unreadable sectors waiting to be remapped: data on them may be lost" },
        { 198, 100, 253, 0, 0, 1, "Offline uncorrectable", "0", "" },
        { 199, 200, 200, 0, 1, 1, "Interface CRC errors", "3", "Usually the cable or the connection, not the disk" },
        { 200, 100, 253, 0, 0, 0, "Multi-zone error rate", "0", "" },
    };
    o->available = 1;
    snprintf(o->transport, sizeof o->transport, "SATA");
    snprintf(o->model, sizeof o->model, "WDC WD10PURZ-85U8XY0");
    snprintf(o->serial, sizeof o->serial, "WD-WCC4J5HZ3V7K");
    snprintf(o->firmware, sizeof o->firmware, "01.01A01");
    o->bytes = 1000204886016ull;
    o->rpm = 5400;
    o->sata_cur = 3;
    o->smart_enabled = 1;
    o->health = 1;
    o->temp = 38;
    o->hours = 16234;
    o->verdict = UI_SMART_WARN;
    snprintf(o->reason, sizeof o->reason, "24 reallocated sectors, 6 reallocation events, 8 pending sectors, ...");
    o->test_supported = 1;
    o->short_min = 2;
    o->ext_min = 124;
    snprintf(o->test_status, sizeof o->test_status, "Completed without error");
    o->n_attrs = (int)(sizeof A / sizeof A[0]);
    memcpy(o->attrs, A, sizeof A);
    o->n_tests = 2;
    o->tests[0] = (ui_smart_test_t){ "Short", "Completed without error", 16230, 0, 0 };
    o->tests[1] = (ui_smart_test_t){ "Extended", "Aborted by host", 16101, 0, 0 };
    return 0;
}
static int  fm_selftest(const char *disk, int type, char *err, size_t cap)
{
    (void)disk, (void)err, (void)cap;
    g_mg_selftest = type;
    return 0;
}
/* A read of sda a third of the way: mostly fast, a few slow blocks and
 * two bad patches, as a tired disk shows. */
static void fm_scan_fixture(int mode, const char *disk, int state, int done_cells)
{
    ui_scan_t *s = &g_mg_scan;
    memset(s, 0, sizeof *s);
    s->state = state;
    s->mode = mode;
    snprintf(s->disk, sizeof s->disk, "%s", disk);
    snprintf(s->model, sizeof s->model, "%s", strcmp(disk, "sda") ? "SanDisk Ultra" : "WDC WD10PURZ-85U8XY0");
    s->end = strcmp(disk, "sda") ? 62333952ull : 1953525168ull;
    s->block = 256;
    s->sector = 512;
    s->pass = s->passes = 1;
    s->cells = UI_SCAN_MAP;
    s->blocks_total = (s->end + 255) / 256;
    s->blocks_done = s->blocks_total * (unsigned long long)done_cells / UI_SCAN_MAP;
    s->lba = s->blocks_done * 256;
    unsigned long long per = s->blocks_total / UI_SCAN_MAP;
    unsigned r = 12345;
    for (int i = 0; i < done_cells; ++i) {
        r = r * 1103515245u + 12345u;
        unsigned v = (r >> 16) % 1000;
        int c = v < 860 ? 0 : v < 950 ? 1 : v < 985 ? 2 : v < 995 ? 3 : 4;
        if (i >= 412 && i < 418) c = 5;
        if (i == 415 || i == 416 || i == 571) c = 6;
        s->map[i] = (unsigned char)(c + 1);
    }
    for (int c = 0; c < UI_SCAN_CLASSES; ++c) s->counts[c] = 0;
    s->counts[0] = s->blocks_done * 86 / 100;
    s->counts[1] = s->blocks_done * 9 / 100;
    s->counts[2] = s->blocks_done * 35 / 1000;
    s->counts[3] = s->blocks_done / 100;
    s->counts[4] = 214;
    s->counts[5] = 31;
    s->counts[6] = 3;
    s->counts[0] = s->blocks_done - s->counts[1] - s->counts[2] - s->counts[3] - 214 - 31 - 3;
    s->mbps = 112.4;
    s->elapsed = 1520;
    s->eta = 3100;
    snprintf(s->msg, sizeof s->msg, "%s", mode == UI_SCAN_READ ? "sda1 is mounted: reading at the idle I/O priority"
                                                               : "Pass 1 of 2: writing the pattern");
    s->n_bad = 2;
    s->bad_lba[0] = 415 * per * 256;
    s->bad_count[0] = 512;
    s->bad_lba[1] = 571 * per * 256 + 1024;
    s->bad_count[1] = 256;
}
/* sda recorded onto (CAM1 and CAM4 in its group, no other disk there),
 * sdb mounted once formatted. */
static unsigned g_mg_scan_flags;
static int  fm_scan_impact(const char *disk, ui_scan_impact_t *o)
{
    memset(o, 0, sizeof *o);
    if (!strcmp(disk, "sda")) {
        o->mounted = o->recorded = 1;
        o->stop_cams = 0x9;
    } else {
        o->mounted = g_mg_formatted;
    }
    return 0;
}
static int  fm_scan_start(const char *disk, int mode, unsigned long long start, unsigned long long end,
                          unsigned block, const char *confirm, unsigned flags, char *err, size_t cap)
{
    (void)start, (void)end, (void)block;
    if (mode == UI_SCAN_WRITE && (!confirm || strcmp(confirm, disk))) {
        snprintf(err, cap, "confirm must be the disk's name (%s)", disk);
        return UI_MGMT_EINVAL;
    }
    g_mg_scan_flags = flags;
    ui_scan_impact_t im;
    fm_scan_impact(disk, &im);
    int pause = mode == UI_SCAN_WRITE ? im.recorded : (flags & UI_SCAN_PAUSE_REC) && im.recorded;
    fm_scan_fixture(mode, disk, UI_SCAN_RUNNING, mode == UI_SCAN_WRITE ? 600 : 740);
    g_mg_scan.rec_paused = pause;
    if (pause && mode != UI_SCAN_WRITE) g_mg_scan.msg[0] = 0;      /* not at the idle priority: alone */
    if (mode == UI_SCAN_WRITE) {
        g_mg_scan.compare = (flags & UI_SCAN_COMPARE) != 0;
        g_mg_scan.passes = g_mg_scan.compare ? 2 : 1;
        snprintf(g_mg_scan.msg, sizeof g_mg_scan.msg, "%s", g_mg_scan.compare ? "Pass 1 of 2: writing the pattern"
                                                                              : "Writing the pattern");
    }
    /* Recording off it (and unmounted) first: a job, done at once here. */
    return pause || (mode == UI_SCAN_WRITE && im.mounted) ? ++g_mg_jobs : 0;
}
static void fm_scan_get(ui_scan_t *o) { *o = g_mg_scan; }
static int  fm_scan_pause(int on)
{
    if (g_mg_scan.state != UI_SCAN_RUNNING && g_mg_scan.state != UI_SCAN_PAUSED) return UI_MGMT_EINVAL;
    g_mg_scan.state = on ? UI_SCAN_PAUSED : UI_SCAN_RUNNING;
    return 0;
}
static int  fm_scan_stop(void)
{
    if (g_mg_scan.state != UI_SCAN_RUNNING && g_mg_scan.state != UI_SCAN_PAUSED) return UI_MGMT_EINVAL;
    g_mg_scan.state = UI_SCAN_STOPPED;
    snprintf(g_mg_scan.msg, sizeof g_mg_scan.msg, "read of sda stopped: 3 errors in 2 bad ranges, 245 slow (>= 150 ms)");
    return 0;
}
static void fm_time_get(ui_time_t *t)
{
    memset(t, 0, sizeof *t);
    snprintf(t->zone, sizeof t->zone, "%s", g_mg_zone);
    snprintf(t->tz, sizeof t->tz, "%s", g_mg_tz);
    t->rtc = 1;
    snprintf(t->servers[0], 64, "0.pool.ntp.org");
    snprintf(t->servers[1], 64, "1.pool.ntp.org");
    t->n_servers = 2;
    t->ntp = 1;
    t->ntp_interval = 60;
    t->ntp_last_try = t->ntp_last_ok = 1795703100;
    snprintf(t->ntp_result, sizeof t->ntp_result, "the clock was set from 0.pool.ntp.org");
}
static int  fm_time_set(const char *zone, const char *tz, int set_clock, long long t, char *err, size_t cap)
{
    (void)err; (void)cap;
    if (set_clock) {
        g_mg_clock = t;
        ++g_mg_clock_n;
    }
    if (zone && *zone) snprintf(g_mg_zone, sizeof g_mg_zone, "%s", zone);
    if (tz && *tz) {
        snprintf(g_mg_tz, sizeof g_mg_tz, "%s", tz);
        snprintf(g_mg_zone, sizeof g_mg_zone, "custom");
    }
    return 0;
}
static int  fm_ntp_set(int en, const char *srv, int iv, char *err, size_t cap)
{
    (void)en; (void)srv; (void)iv; (void)err; (void)cap;
    return 0;
}
static void fm_host_get(char *b, size_t cap) { snprintf(b, cap, "%s", g_mg_host); }
static int  fm_host_set(const char *n, char *err, size_t cap)
{
    if (!*n || strchr(n, ' ')) {
        snprintf(err, cap, "1 to 63 letters, digits and '-'");
        return UI_MGMT_EINVAL;
    }
    snprintf(g_mg_host, sizeof g_mg_host, "%s", n);
    return 0;
}

/* Accounts, in memory: the rules users.c enforces that the pages show. */
static ui_user_t  g_fu[8];
static int        g_nfu;
static ui_group_t g_fg[8] = { { "admin", 0x7ff, 1, 0, 0 }, { "user", 0x3, 1, 1, 0 } };
static int        g_nfg = 2;
static unsigned   g_fgen = 1;
static const char *const k_fperms[] = { "live", "playback", "ptz", "cameras", "storage", "network", "system",
                                        "users", "remote", "backup", "talk" };

static unsigned fa_gen(void) { return g_fgen; }
static int fa_users(ui_user_t *o, int max)
{
    int n = g_nfu < max ? g_nfu : max;
    memcpy(o, g_fu, (size_t)n * sizeof *o);
    return n;
}
static int fa_groups(ui_group_t *o, int max)
{
    for (int i = 0; i < g_nfg; ++i) {
        g_fg[i].members = 0;
        for (int k = 0; k < g_nfu; ++k) g_fg[i].members += !strcmp(g_fu[k].group, g_fg[i].name);
    }
    int n = g_nfg < max ? g_nfg : max;
    memcpy(o, g_fg, (size_t)n * sizeof *o);
    return n;
}
static int fa_find_user(const char *n)
{
    for (int i = 0; i < g_nfu; ++i)
        if (!strcmp(g_fu[i].name, n)) return i;
    return -1;
}
static int fa_find_group(const char *n)
{
    for (int i = 0; i < g_nfg; ++i)
        if (!strcmp(g_fg[i].name, n)) return i;
    return -1;
}
#define FA_ERR(f, ...) do { snprintf(field, fcap, "%s", f); snprintf(err, cap, __VA_ARGS__); return UI_MGMT_EINVAL; } while (0)
static int fa_user_add(const char *name, const char *group, const char *pass, int en, char *field, size_t fcap,
                       char *err, size_t cap)
{
    if (!*name || !strcmp(name, "root")) FA_ERR("name", "not a user name");
    if (fa_find_user(name) >= 0) FA_ERR("name", "the name is taken");
    if (fa_find_group(group) < 0) FA_ERR("group", "no such group");
    if (strlen(pass) < 4) FA_ERR("password", "at least 4 characters");
    if (g_nfu == 8) FA_ERR("", "too many users");
    ui_user_t *u = &g_fu[g_nfu++];
    memset(u, 0, sizeof *u);
    snprintf(u->name, sizeof u->name, "%s", name);
    snprintf(u->group, sizeof u->group, "%s", group);
    u->enabled = en;
    u->password_set = 1;
    ++g_fgen;
    return 0;
}
static int fa_user_update(const char *name, const char *group, int en, const char *pass, char *field, size_t fcap,
                          char *err, size_t cap)
{
    int i = fa_find_user(name);
    if (i < 0) FA_ERR("name", "no such user");
    if (group && fa_find_group(group) < 0) FA_ERR("group", "no such group");
    if (pass && strlen(pass) < 4) FA_ERR("password", "at least 4 characters");
    if (group) snprintf(g_fu[i].group, sizeof g_fu[i].group, "%s", group);
    if (en >= 0) g_fu[i].enabled = en;
    ++g_fgen;
    return 0;
}
static int fa_user_delete(const char *name, char *err, size_t cap)
{
    int i = fa_find_user(name);
    if (i < 0) {
        snprintf(err, cap, "no such user");
        return UI_MGMT_EINVAL;
    }
    memmove(&g_fu[i], &g_fu[i + 1], (size_t)(g_nfu - i - 1) * sizeof g_fu[0]);
    --g_nfu;
    ++g_fgen;
    return 0;
}
static int fa_group_set(const char *name, unsigned perms, int create, char *field, size_t fcap, char *err, size_t cap)
{
    int i = fa_find_group(name);
    if (create) {
        if (!*name || strchr(name, ' ')) FA_ERR("name", "not a group name");
        if (i >= 0) FA_ERR("name", "the name is taken");
        if (g_nfg == 8) FA_ERR("", "too many groups");
        i = g_nfg++;
        memset(&g_fg[i], 0, sizeof g_fg[i]);
        snprintf(g_fg[i].name, sizeof g_fg[i].name, "%s", name);
        g_fg[i].editable = 1;
    }
    if (i < 0) FA_ERR("name", "no such group");
    if (!g_fg[i].editable) FA_ERR("permissions", "a built-in group cannot be changed so");
    g_fg[i].perms = perms;
    ++g_fgen;
    return 0;
}
static int fa_group_delete(const char *name, char *err, size_t cap)
{
    int i = fa_find_group(name);
    if (i < 0 || g_fg[i].builtin) {
        snprintf(err, cap, i < 0 ? "no such group" : "a built-in group");
        return UI_MGMT_EINVAL;
    }
    memmove(&g_fg[i], &g_fg[i + 1], (size_t)(g_nfg - i - 1) * sizeof g_fg[0]);
    --g_nfg;
    ++g_fgen;
    return 0;
}

/* The system account's password: "rootpw" now; the new one is kept. */
static char g_root_new[64];
static int fa_system_password(const char *cur, const char *pass, char *field, size_t fcap, char *err, size_t cap)
{
    if (strcmp(cur, "rootpw")) {
        snprintf(field, fcap, "current");
        snprintf(err, cap, "not the current password");
        return UI_MGMT_EINVAL;
    }
    if (strlen(pass) < 4) {
        snprintf(field, fcap, "password");
        snprintf(err, cap, "at least 4 characters");
        return UI_MGMT_EINVAL;
    }
    snprintf(g_root_new, sizeof g_root_new, "%s", pass);
    return 0;
}

/* Logins: root with "rootpw" (every permission), a user of the list with
 * its name and "pw" (its group's). */
static int fa_login(const char *name, const char *pass, unsigned *perms, char *why, size_t cap)
{
    (void)why;
    (void)cap;
    char want[48];
    snprintf(want, sizeof want, "%spw", name);
    if (!strcmp(name, "root")) {
        *perms = 0x7ff;
        return !strcmp(pass, "rootpw");
    }
    for (int i = 0; i < g_nfu; ++i)
        if (!strcmp(g_fu[i].name, name) && g_fu[i].enabled && !strcmp(pass, want)) {
            *perms = 0;
            for (int k = 0; k < g_nfg; ++k)
                if (!strcmp(g_fg[k].name, g_fu[i].group)) *perms = g_fg[k].perms;
            return 1;
        }
    return 0;
}
static void fa_system_user(char *buf, size_t cap) { snprintf(buf, cap, "root"); }
static int g_power = -1;                /* what Exit asked for: 1 reboot, 0 off */
/* Operation > Maintenance's state (the test sets it). */
static ui_maint_t g_fmaint;
static void fm_maint(ui_maint_t *m) { *m = g_fmaint; }

static int fa_power(int reboot)
{
    g_power = reboot;
    return 0;
}

/* ---- Backup: recordings, destinations and jobs made up ------------------------------------ */

#define FB_DAY  1795651200ull           /* 2026-11-26 00:00 UTC, the fake clock's day */
#define FB_US(s) ((unsigned long long)(s) * 1000000ull)

static int           g_fb_avail = 1;
static ui_bak_job_t  g_fb_jobs[UI_BAK_JOBS];
static int           g_fb_n;
static unsigned      g_fb_next = 1;
static ui_bak_file_t g_fb_files[8];
static int           g_fb_nfiles;
static ui_bak_req_t  g_fb_last;
static ui_bak_row_t  g_fb_rows[64];
static int           g_fb_ejects, g_fb_cancels;

static int fb_available(void) { return g_fb_avail; }

static int fb_days(uint64_t cams, int stream, int y, int m, uint32_t *mask)
{
    (void)stream;
    *mask = y == 2026 && m == 11 && (cams & 3) ? 0x3F80000u : 0;    /* the 20th to the 26th */
    return 0;
}

static int fb_add(ui_bak_row_t *out, int n, int max, int cam, unsigned long long a, unsigned long long b,
                  unsigned long long from, unsigned long long to, double bps, unsigned ev)
{
    if (a < from) a = from;
    if (b > to) b = to;
    if (b <= a || n >= max) return n;
    out[n] = (ui_bak_row_t){ cam, 0, a, b, (unsigned long long)((double)(b - a) / 1e6 * bps), ev };
    return n + 1;
}

static int fb_search(uint64_t cams, int stream, unsigned long long from, unsigned long long to, unsigned events,
                     ui_bak_row_t *out, int max)
{
    (void)stream;
    int n = 0;
    if (events) {
        if (cams & 1) n = fb_add(out, n, max, 1, FB_US(FB_DAY + 14 * 3600 + 3 * 60 + 5), FB_US(FB_DAY + 14 * 3600 + 3 * 60 + 27),
                                 from, to, 320000, 1u << 1);
        if (cams & 2) n = fb_add(out, n, max, 2, FB_US(FB_DAY + 11 * 3600 + 47 * 60), FB_US(FB_DAY + 11 * 3600 + 47 * 60 + 41),
                                 from, to, 250000, (1u << 2) | (1u << 4));
        return n;
    }
    if (cams & 1) {
        n = fb_add(out, n, max, 1, FB_US(FB_DAY + 14 * 3600 + 5), FB_US(FB_DAY + 14 * 3600 + 12 * 60 + 44), from, to,
                   320000, 0);
        n = fb_add(out, n, max, 1, FB_US(FB_DAY + 14 * 3600 + 20 * 60), FB_US(FB_DAY + 14 * 3600 + 32 * 60), from, to,
                   320000, 0);
    }
    if (cams & 2) {
        for (int d = 6; d >= 1; --d)
            n = fb_add(out, n, max, 2, FB_US(FB_DAY - d * 86400ull), FB_US(FB_DAY - (d - 1) * 86400ull), from, to,
                       250000, 0);
        n = fb_add(out, n, max, 2, FB_US(FB_DAY + 9 * 3600), FB_US(FB_DAY + 14 * 3600 + 32 * 60 + 5), from, to,
                   250000, 0);
    }
    return n;
}

static int fb_dests(ui_bak_dest_t *o, int max)
{
    static const ui_bak_dest_t d[] = {
        { "sdb1", "SanDisk Ultra sdb1", "vfat", 31900000000ull, 14200000000ull, 1, 1, "" },
        { "nas:office", "office (10.0.0.5:bak)", "smb", 2000000000000ull, 1100000000000ull, 0, 1, "" },
    };
    int n = (int)(sizeof d / sizeof d[0]);
    if (n > max) n = max;
    memcpy(o, d, (size_t)n * sizeof *o);
    return n;
}

static int fb_start(const ui_bak_req_t *r, char *err, size_t cap)
{
    if (r->n < 1) {
        snprintf(err, cap, "nothing chosen");
        return -1;
    }
    g_fb_last = *r;
    int n = r->n < 64 ? r->n : 64;
    memcpy(g_fb_rows, r->rows, (size_t)n * sizeof *g_fb_rows);
    g_fb_last.rows = g_fb_rows;
    if (g_fb_n == UI_BAK_JOBS) --g_fb_n;
    memmove(&g_fb_jobs[1], &g_fb_jobs[0], (size_t)g_fb_n * sizeof g_fb_jobs[0]);
    g_fb_n++;
    ui_bak_job_t *j = &g_fb_jobs[0];
    memset(j, 0, sizeof *j);
    j->id = g_fb_next++;
    j->state = UI_BAK_RUNNING;
    j->planned = 1;
    snprintf(j->dest, sizeof j->dest, "%s", r->dest);
    snprintf(j->label, sizeof j->label, "%s", !strcmp(r->dest, "sdb1") ? "SanDisk Ultra sdb1" : r->dest);
    j->eject = r->eject;
    g_fb_nfiles = n < 8 ? n : 8;
    j->n_files = g_fb_nfiles;
    for (int i = 0; i < g_fb_nfiles; ++i) {
        ui_bak_file_t *f = &g_fb_files[i];
        time_t a = (time_t)(r->rows[i].from_us / 1000000), b = (time_t)(r->rows[i].to_us / 1000000);
        struct tm ta, tb;
        gmtime_r(&a, &ta);
        gmtime_r(&b, &tb);
        snprintf(f->name, sizeof f->name, "CAM%d%s_%04d%02d%02d-%02d%02d%02d-%02d%02d%02d.mp4", r->rows[i].cam,
                 r->rows[i].cam == 1 ? "_Gate" : r->rows[i].cam == 2 ? "_Yard" : "", ta.tm_year + 1900,
                 ta.tm_mon + 1, ta.tm_mday, ta.tm_hour, ta.tm_min, ta.tm_sec, tb.tm_hour, tb.tm_min, tb.tm_sec);
        f->est = r->rows[i].bytes;
        f->state = i == 0 ? UI_BAK_F_DONE : i == 1 ? UI_BAK_F_WRITING : UI_BAK_F_WAITING;
        f->bytes = i == 0 ? f->est : 0;
        j->total += f->est;
    }
    j->files_done = 1;
    j->cur = g_fb_nfiles > 1 ? 1 : -1;
    j->cur_est = g_fb_nfiles > 1 ? g_fb_files[1].est : 0;
    j->cur_bytes = j->cur_est * 2 / 5;
    j->done = g_fb_files[0].est + j->cur_bytes;
    j->bps = 8500000;
    j->eta = (long)((j->total - j->done) / j->bps);
    j->created = j->started = g_now;
    return (int)j->id;
}

/* The newest job ends well: its files done. */
static void fb_finish(void)
{
    ui_bak_job_t *j = &g_fb_jobs[0];
    j->state = UI_BAK_DONE;
    j->cur = -1;
    j->files_done = j->n_files;
    j->done = j->total;
    j->bps = 0;
    j->eta = 0;
    j->finished = g_now + 140;
    for (int i = 0; i < g_fb_nfiles; ++i) {
        g_fb_files[i].state = UI_BAK_F_DONE;
        g_fb_files[i].bytes = g_fb_files[i].est;
    }
    snprintf(j->msg, sizeof j->msg, "%d files, %.1f GB", j->n_files, (double)j->total / 1e9);
}

static int fb_jobs(ui_bak_job_t *o, int max)
{
    int n = g_fb_n < max ? g_fb_n : max;
    memcpy(o, g_fb_jobs, (size_t)n * sizeof *o);
    return n;
}

static int fb_job(unsigned id, ui_bak_job_t *o, ui_bak_file_t *f, int first, int max, int *n)
{
    for (int i = 0; i < g_fb_n; ++i)
        if (g_fb_jobs[i].id == id) {
            *o = g_fb_jobs[i];
            int k = 0;
            for (int x = first; x < g_fb_nfiles && k < max; ++x) f[k++] = g_fb_files[x];
            if (n) *n = k;
            return 0;
        }
    return -1;
}

static int fb_cancel(unsigned id)
{
    for (int i = 0; i < g_fb_n; ++i)
        if (g_fb_jobs[i].id == id && g_fb_jobs[i].state <= UI_BAK_RUNNING) {
            g_fb_jobs[i].state = UI_BAK_CANCELLED;
            snprintf(g_fb_jobs[i].msg, sizeof g_fb_jobs[i].msg, "cancelled");
            ++g_fb_cancels;
            return 0;
        }
    return -1;
}

static int fb_forget(unsigned id)
{
    for (int i = 0; i < g_fb_n; ++i)
        if (g_fb_jobs[i].id == id) {
            memmove(&g_fb_jobs[i], &g_fb_jobs[i + 1], (size_t)(g_fb_n - i - 1) * sizeof g_fb_jobs[0]);
            --g_fb_n;
            return 0;
        }
    return -1;
}

static int fb_eject(const char *dest, char *err, size_t cap)
{
    (void)err;
    (void)cap;
    for (int i = 0; i < g_fb_n; ++i)
        if (!strcmp(g_fb_jobs[i].dest, dest)) g_fb_jobs[i].ejected = 1;
    ++g_fb_ejects;
    return ++g_mg_jobs;
}

/* A time-lapse of whatever is asked: 8 h recorded, 20x the slowest, 25
 * pictures a second of 400 KB; nothing after the fake's now. */
static ui_lapse_t g_fl;
static int g_fl_asked, g_fl_started;

static void fl_ask(const ui_lapse_t *l)
{
    g_fl = *l;
    ++g_fl_asked;
}

static void fl_get(ui_lapse_info_t *o)
{
    memset(o, 0, sizeof *o);
    if (g_fl.from_us / 1000000 > (unsigned long long)ui_model()->now()) {
        o->state = -1;
        snprintf(o->why, sizeof o->why, "nothing recorded then");
        return;
    }
    o->state = 2;
    o->recorded_s = 8 * 3600;
    o->slowest = 20;
    o->speed = g_fl.speed > 0 ? g_fl.speed : o->recorded_s / g_fl.length_s;
    if (o->speed < 20) o->speed = 20;
    o->length_s = o->recorded_s / o->speed;
    o->bytes = (unsigned long long)(o->length_s * 25) * 400000;
    o->files = 1;
}

static int fl_start(const ui_lapse_t *l, const char *dest, const char *user, char *err, size_t cap)
{
    (void)user;
    (void)err;
    (void)cap;
    g_fl = *l;
    ++g_fl_started;
    snprintf(g_fb_last.dest, sizeof g_fb_last.dest, "%s", dest);
    return 7;
}

static const ui_vbackup_t g_fbk = {
    .lapse_ask = fl_ask, .lapse_get = fl_get, .lapse_start = fl_start,
    .available = fb_available, .days = fb_days, .search = fb_search, .dests = fb_dests, .start = fb_start,
    .jobs = fb_jobs, .job = fb_job, .cancel = fb_cancel, .forget = fb_forget, .eject = fb_eject,
};

/* The estimated depth (rec_depth.h) of a fixed day: CAM1 main and sub,
 * CAM2 main, CAM4 asked for but not coming; one group of 980 GB. */
static void fm_rec_depth(ui_rec_depth_t *d)
{
    memset(d, 0, sizeof *d);
    d->n = 3;
    d->ch[0] = (ui_depth_ch_t){ .ch = 1, .name = "Gate", .rec_main = 1, .rec_sub = 1, .main_kbps = 4096,
                                .sub_kbps = 512 };
    d->ch[1] = (ui_depth_ch_t){ .ch = 2, .name = "Yard", .rec_main = 1, .main_kbps = 2048 };
    d->ch[2] = (ui_depth_ch_t){ .ch = 4, .rec_main = 1 };
    for (int i = 0; i < d->n; ++i)
        d->ch[i].bytes_day = ((d->ch[i].rec_main ? d->ch[i].main_kbps : 0) + (d->ch[i].rec_sub ? d->ch[i].sub_kbps : 0)) *
                             125ull * 86400;
    d->bytes_day = d->ch[0].bytes_day + d->ch[1].bytes_day;
    d->ng = 1;
    d->g[0] = (ui_depth_grp_t){ .name = "main", .cams = 0xB, .size = 980000000000ull, .bytes_day = d->bytes_day };
    d->g[0].days = (double)d->g[0].size / (double)d->g[0].bytes_day;
}

/* The recording targets, as the store would show the configuration's:
 * record.path's "main" without record_targets; the stick (sdb1) away
 * while g_fm_stick_gone. */
/* record.path's disk another recorder's (its pool made by another box):
 * played back, not recorded onto; fm_rec_takeover's last target. */
static int  g_fm_foreign;
static char g_fm_took[24];

static int fm_rec_takeover(const char *id, const char *user, char *err, size_t cap)
{
    (void)user;
    if (!g_fm_foreign || strcmp(id, "main")) {
        snprintf(err, cap, "%s holds no pool of another recorder", id);
        return -1;
    }
    snprintf(g_fm_took, sizeof g_fm_took, "%s", id);
    g_fm_foreign = 0;
    return 0;
}

static int fm_rec_targets(ui_rec_target_t *o, int max)
{
    static vigil_config_t c;
    config_get(&c);
    int n = 0;
    if (!c.n_rec_targets && c.record.path[0] && max > 0) {
        o[0] = (ui_rec_target_t){ .id = "main", .role = "record", .group = "main", .state = "recording",
                                  .health = UI_SMART_WARN, .size = 980000000000ull, .used = 612000000000ull,
                                  .oldest = 1795290000, .newest = 1795703100, .writing = 0x3 };
        snprintf(o[0].path, sizeof o[0].path, "%s", c.record.path);
        snprintf(o[0].dev, sizeof o[0].dev, "sda1");
        if (g_fm_foreign) {
            snprintf(o[0].state, sizeof o[0].state, "read-only");
            snprintf(o[0].why, sizeof o[0].why, "owned by openipc-hi3536dv100 (02:30:72:2e:fd:3e)");
            snprintf(o[0].owner, sizeof o[0].owner, "02:30:72:2e:fd:3e");
            snprintf(o[0].owner_host, sizeof o[0].owner_host, "openipc-hi3536dv100");
            o[0].foreign = 1;
            o[0].writing = 0;
        }
        return 1;
    }
    for (int i = 0; i < c.n_rec_targets && n < max; ++i) {
        const config_rec_target_t *t = &c.rec_target[i];
        ui_rec_target_t *u = &o[n++];
        memset(u, 0, sizeof *u);
        snprintf(u->id, sizeof u->id, "%s", t->id);
        snprintf(u->disk, sizeof u->disk, "%s", t->disk);
        snprintf(u->role, sizeof u->role, "%s", t->role);
        snprintf(u->group, sizeof u->group, "%s", t->group[0] ? t->group : "main");
        int stick = !strcmp(t->disk, "uuid:7E1D-0A3B"), sata = !strcmp(t->disk, "uuid:4C2A-11F0");
        snprintf(u->path, sizeof u->path, "%s", sata ? "/mnt/sda1/rec" : stick ? "/mnt/sdb1/rec" : t->path);
        snprintf(u->dev, sizeof u->dev, "%s", sata ? "sda1" : stick && !g_fm_stick_gone ? "sdb1" : "");
        u->health = sata ? UI_SMART_WARN : -1;
        if (!strcmp(t->role, "read-only")) snprintf(u->state, sizeof u->state, "read-only");
        else if (stick && g_fm_stick_gone) {
            snprintf(u->state, sizeof u->state, "offline");
            snprintf(u->why, sizeof u->why, "waiting for disk: not connected");
            u->fault = 1;
        } else snprintf(u->state, sizeof u->state, "recording");
        u->size = sata ? 980000000000ull : 30000000000ull;
        u->used = sata ? 612000000000ull : 4200000000ull;
        u->limit = (unsigned long long)t->size_gb * 1000000000ull;
        u->oldest = sata ? 1795290000 : 1795600000;
        u->newest = 1795703100;
        u->writing = sata ? 0x1 : 0x2;
        if (sata || stick) continue;
        /* Another disk of the fixture, by its UUID; else a share. */
        ui_disk_t dl[24];
        int nd = fm_disks(dl, 24);
        u->dev[0] = 0;
        for (int k = 0; k < nd; ++k)
            if (t->disk[0] && !strcasecmp(t->disk + 5, dl[k].uuid)) {
                snprintf(u->dev, sizeof u->dev, "%s", dl[k].name);
                snprintf(u->path, sizeof u->path, "%s/rec", dl[k].mnt);
                u->size = dl[k].total / 100 * 98;
                u->health = UI_SMART_GOOD;
            }
        if (!t->disk[0]) u->size = 4000000000000ull;
        u->used = u->size / 100 * 97;
        u->oldest = t->disk[0] ? 1794400000 : 1792000000;
        u->newest = t->disk[0] ? 1795703100 : 1794950000;
    }
    return n;
}

/* Operation -> Configuration: one stick, two exports on it; the
 * protected one opens with "export-pw". */
static char g_fc_dir[128], g_fc_pw[64], g_fc_path[256];
static int  g_fc_applied, g_fc_reset = -1, g_fc_reset_net, g_fc_pending;
static ui_cfg_result_t g_fc_r;
static int fc_places(ui_cfg_place_t *out, int max)
{
    if (max < 1) return 0;
    snprintf(out[0].path, sizeof out[0].path, "/mnt/sda1");
    snprintf(out[0].label, sizeof out[0].label, "sda1  exfat  14.2 GB free  SanDisk Ultra");
    return 1;
}
static int fc_files(ui_cfg_file_t *out, int max)
{
    static const char *const n[] = { "vigil-config-nvr-hall-20261126-1432.tar", "vigil-config-nvr-yard-20261101-0910.tar" };
    int k = max < 2 ? max : 2;
    for (int i = 0; i < k; ++i) {
        snprintf(out[i].name, sizeof out[i].name, "%s", n[i]);
        snprintf(out[i].path, sizeof out[i].path, "/mnt/sda1/%s", n[i]);
        out[i].size = 26624;
    }
    return k;
}
static void fc_line(int kind, const char *t)
{
    if (g_fc_r.n_lines >= UI_CFG_LINES) return;
    g_fc_r.kind[g_fc_r.n_lines] = kind;
    snprintf(g_fc_r.line[g_fc_r.n_lines++], sizeof g_fc_r.line[0], "%s", t);
}
static int fc_export(const char *dir, const char *pw, char *err, size_t cap)
{
    (void)err, (void)cap;
    snprintf(g_fc_dir, sizeof g_fc_dir, "%s", dir);
    snprintf(g_fc_pw, sizeof g_fc_pw, "%s", pw ? pw : "");
    memset(&g_fc_r, 0, sizeof g_fc_r);
    snprintf(g_fc_r.path, sizeof g_fc_r.path, "%s/vigil-config-nvr-hall-20261126-1432.tar", dir);
    snprintf(g_fc_r.msg, sizeof g_fc_r.msg, "Saved as %s", g_fc_r.path);
    g_fc_pending = 1;
    return 0;
}
static int fc_import(const char *path, const char *pw, int hostname, int apply, char *err, size_t cap)
{
    (void)err, (void)cap, (void)hostname;
    memset(&g_fc_r, 0, sizeof g_fc_r);
    snprintf(g_fc_path, sizeof g_fc_path, "%s", path);
    g_fc_pending = 1;
    if (strcmp(pw, "export-pw")) {
        g_fc_r.rc = UI_CFG_EPASSWORD;
        snprintf(g_fc_r.msg, sizeof g_fc_r.msg, "%s", pw[0] ? "wrong password for this export"
                                                           : "this export is protected by a password: type it");
        return 0;
    }
    g_fc_r.secrets = 1;
    fc_line(0, "From nvr-hall aa:bb:cc:00:00:01, made 2026-11-26T14:32:05Z by vigil 26.12.27 on ssr621q_lite");
    fc_line(0, "From another recorder (MAC aa:bb:cc:00:00:01; this one is aa:bb:cc:00:00:02).");
    fc_line(0, "Cameras: 4 (now 3)");
    fc_line(0, "Users: 2 (now 1): anna, bob; groups: 3");
    fc_line(1, "root's password (the console's, SSH's and the system account's) is set from the export.");
    fc_line(0, "Host name: nvr-hall (now nvr-gate)");
    fc_line(0, "Ethernet: static 192.168.1.50/255.255.255.0 via 192.168.1.1 (now DHCP), from the next boot");
    fc_line(1, "After the reboot the recorder is at 192.168.1.50, not 192.168.1.10: it can only be reached there.");
    fc_line(1, "The network settings apply after a reboot.");
    g_fc_r.applied = apply;
    g_fc_r.reboot = g_fc_r.net_cuts = 1;
    g_fc_applied += apply;
    snprintf(g_fc_r.msg, sizeof g_fc_r.msg, "%s", apply ? "Imported" : "Checked");
    return 0;
}
static int fc_reset(int level, int network, char *err, size_t cap)
{
    (void)err, (void)cap;
    g_fc_reset = level;
    g_fc_reset_net = network;
    memset(&g_fc_r, 0, sizeof g_fc_r);
    snprintf(g_fc_r.msg, sizeof g_fc_r.msg, "%s", level ? "Factory reset: vigild stops, the firmware resets and reboots"
                                                        : "vigil's settings are the image's again");
    g_fc_pending = 1;
    return 0;
}
static int fc_poll(ui_cfg_result_t *r)
{
    if (!g_fc_pending) return UI_MGMT_EINVAL;
    g_fc_pending = 0;
    *r = g_fc_r;
    return 0;
}

/* ---- the firmware upgrade, faked: what runs, an archive on a disk, an
 * online check, and the steps as the page and the overlay see them ---- */
static ui_fw_t        g_fw;
static ui_fw_online_t g_fw_on;
static int            g_fw_src, g_fw_wipe, g_fw_confirmed;
static char           g_fw_what[192];

static void fw_reset(void)
{
    memset(&g_fw, 0, sizeof g_fw);
    memset(&g_fw_on, 0, sizeof g_fw_on);
    snprintf(g_fw.from.build, sizeof g_fw.from.build, "nightly-20261127-11d097c");
    snprintf(g_fw.from.version, sizeof g_fw.from.version, "master+11d097c, 2026-11-27");
    snprintf(g_fw.from.platform, sizeof g_fw.from.platform, "ssr621q_lite");
    snprintf(g_fw.from.soc, sizeof g_fw.from.soc, "ssr621q");
    g_fw.from.date = 1795737600;
    snprintf(g_fw.vigil, sizeof g_fw.vigil, "26.12.27");
    snprintf(g_fw.vigil_hash, sizeof g_fw.vigil_hash, "a7c83da");
    g_fw_src = g_fw_wipe = g_fw_confirmed = 0;
    g_fw_what[0] = 0;
}

static void ffw_status(ui_fw_t *o) { *o = g_fw; }
static void ffw_online(ui_fw_online_t *o) { *o = g_fw_on; }

static int ffw_files(ui_fw_file_t *out, int max, int *others)
{
    static const ui_fw_file_t F[2] = {
        { "/mnt/sda1/openipc.ssr621q-nor-lite-split.tgz", 7578371, 1795800000, "ssr621q", 1 },
        { "/mnt/sda1/old/openipc.ssc335-nor-lite-split.tgz", 7221071, 1795000000, "ssc335", 0 },
    };
    int n = max < 2 ? max : 2;
    memcpy(out, F, (size_t)n * sizeof F[0]);
    *others = 0;
    return n;
}

static int ffw_check(char *err, size_t cap)
{
    (void)err;
    (void)cap;
    memset(&g_fw_on, 0, sizeof g_fw_on);
    g_fw_on.checked = (long long)fake_now();
    g_fw_on.ok = 1;
    g_fw_on.listed = 1;
    snprintf(g_fw_on.platform, sizeof g_fw_on.platform, "ssr621q_lite");
    snprintf(g_fw_on.nightly, sizeof g_fw_on.nightly, "nightly-20261128-aaaaaaa");
    snprintf(g_fw_on.latest, sizeof g_fw_on.latest, "nightly-20261126-2c494ee");
    static const ui_fw_offer_t B[3] = { { "nightly-20261128-aaaaaaa", 1795824000, 5804947, 0 },
                                        { "nightly-20261127-11d097c", 1795737600, 5805090, 1 },
                                        { "nightly-20261126-2c494ee", 1795651200, 5804868, 0 } };
    memcpy(g_fw_on.b, B, sizeof B);
    g_fw_on.n = 3;
    return 0;
}

static int ffw_start(int src, const char *what, int wipe, int confirm, char *err, size_t cap)
{
    (void)confirm;
    (void)err;
    (void)cap;
    g_fw_src = src;
    g_fw_wipe = wipe;
    snprintf(g_fw_what, sizeof g_fw_what, "%s", what);
    g_fw.state = UI_FW_READY;
    g_fw.source = src;
    g_fw.wipe = wipe;
    g_fw.percent = 50;
    snprintf(g_fw.what, sizeof g_fw.what, "%s", what);
    snprintf(g_fw.stage, sizeof g_fw.stage, "ready");
    snprintf(g_fw.to, sizeof g_fw.to, "nightly-20261128-aaaaaaa (master+aaaaaaa, 2026-11-28)");
    snprintf(g_fw.to_id, sizeof g_fw.to_id, "nightly-20261128-aaaaaaa");
    snprintf(g_fw.kernel, sizeof g_fw.kernel, "Linux-4.9.84-ssr621q");
    g_fw.size = 7667712;
    return 0;
}

static int ffw_confirm(char *err, size_t cap)
{
    (void)err;
    (void)cap;
    g_fw_confirmed = 1;
    g_fw.state = UI_FW_FLASHING;
    g_fw.percent = 58;
    snprintf(g_fw.stage, sizeof g_fw.stage, "stopping services");
    return 0;
}

static int ffw_cancel(void)
{
    if (g_fw.state < UI_FW_RECEIVING || g_fw.state > UI_FW_READY) return -1;
    g_fw.state = UI_FW_CANCELLED;
    return 0;
}

static void ffw_dismiss(void)
{
    if (g_fw.state < UI_FW_FAILED) return;
    ui_fw_build_t from = g_fw.from;
    memset(&g_fw, 0, sizeof g_fw);
    g_fw.from = from;
}

static void fake_mgmt(ui_model_t *m)
{
    g_mg = *m->mgmt;                    /* real: time zone parsing */
    g_mg.managed = fm_managed;
    g_mg.ifaces_get = fm_ifaces_get;
    g_mg.iface_apply = fm_iface_apply;
    g_mg.iface_remove = fm_iface_remove;
    g_mg.wifi_get = fm_wifi_get;
    g_mg.wifi_scan_start = fm_wifi_scan_start;
    g_mg.wifi_scan = fm_wifi_scan;
    g_mg.wifi_set = fm_wifi_set;
    g_mg.lte_get = fm_lte_get;
    g_mg.lte_profile = fm_lte_profile;
    g_mg.aliases_get = fm_aliases_get;
    g_mg.alias_check = fm_alias_check;
    g_mg.aliases_set = fm_aliases_set;
    g_mg.services = fm_services;
    g_mg.ddns_update = fm_job_start;
    g_mg.smtp_test = fm_job_start;
    g_mg.nas_test = fm_nas_test;
    g_mg.nas_support = fm_nas_support;
    g_mg.nas_states = fm_nas_states;
    g_mg.p2p_available = fm_p2p_available;
    g_mg.p2p_states = fm_p2p_states;
    g_mg.plugin_count = fm_plugin_count;
    g_mg.plugins = fm_plugins;
    g_mg.plugin_clients = fm_plugin_clients;
    g_mg.plugin_press = fm_plugin_press;
    g_mg.plugin_save = fm_plugin_save;
    g_mg.rights = fm_rights;
    g_mg.qr = qr_encode;
    g_mg.right_of = fm_right_of;
    g_mg.rights_set = fm_rights_set;
    g_mg.rtmp_states = fm_rtmp_states;
    g_mg.rtmp_caps = fm_rtmp_caps;
    g_mg.lldp = fm_lldp;
    g_mg.telegram_state = fm_tg_state;
    g_mg.telegram_test = fm_job_start;
    g_mg.hook_state = fm_hook_state;
    g_mg.hook_test = fm_hook_test;
    g_mg.curl = fm_curl;
    g_mg.listening = fm_listening;
    g_mg.job = fm_job;
    g_mg.disks = fm_disks;
    g_mg.raid_supported = fm_raid_supported;
    g_mg.raid_levels = fm_raid_levels;
    g_mg.raids = fm_raids;
    g_mg.raid_create = fm_raid_create;
    g_mg.raid_replace = fm_raid_replace;
    g_mg.raid_delete = fm_raid_delete;
    g_mg.rec_targets = fm_rec_targets;
    g_mg.rec_takeover = fm_rec_takeover;
    g_mg.rec_depth = fm_rec_depth;
    g_mg.disk_formats = fm_formats;
    g_mg.disk_format = fm_disk_format;
    g_mg.disk_mount = fm_disk_act;
    g_mg.disk_unmount = fm_disk_act;
    g_mg.smart_read = fm_smart_read;
    g_mg.smart_get = fm_smart_get;
    g_mg.selftest = fm_selftest;
    g_mg.scan_start = fm_scan_start;
    g_mg.scan_impact = fm_scan_impact;
    g_mg.scan_get = fm_scan_get;
    g_mg.scan_pause = fm_scan_pause;
    g_mg.scan_stop = fm_scan_stop;
    g_mg.time_get = fm_time_get;
    g_mg.time_set = fm_time_set;
    g_mg.ntp_set = fm_ntp_set;
    g_mg.ntp_sync = fm_job_start;
    g_mg.hostname_get = fm_host_get;
    g_mg.hostname_set = fm_host_set;
    /* Accounts: the real ones would read api.users (/etc). */
    g_mg.users_gen = fa_gen;
    g_mg.users = fa_users;
    g_mg.groups = fa_groups;
    g_mg.perm_names = k_fperms;
    g_mg.n_perms = 11;
    g_mg.user_add = fa_user_add;
    g_mg.user_update = fa_user_update;
    g_mg.user_delete = fa_user_delete;
    g_mg.group_set = fa_group_set;
    g_mg.group_delete = fa_group_delete;
    g_mg.login = fa_login;
    g_mg.system_password = fa_system_password;
    g_mg.system_user = fa_system_user;
    g_mg.power = fa_power;
    g_mg.cfg_places = fc_places;
    g_mg.cfg_files = fc_files;
    g_mg.cfg_export = fc_export;
    g_mg.cfg_import = fc_import;
    g_mg.cfg_reset = fc_reset;
    g_mg.cfg_poll = fc_poll;
    g_mg.fw_status = ffw_status;
    g_mg.fw_online = ffw_online;
    g_mg.fw_files = ffw_files;
    g_mg.fw_check = ffw_check;
    g_mg.fw_start = ffw_start;
    g_mg.fw_confirm = ffw_confirm;
    g_mg.fw_cancel = ffw_cancel;
    g_mg.fw_dismiss = ffw_dismiss;
    g_mg.maint = fm_maint;
    fw_reset();
    m->mgmt = &g_mg;
    m->vbackup = &g_fbk;
}

/* ---- finding widgets ------------------------------------------------------------------------- */

static int visible(lv_obj_t *o)
{
    for (; o; o = lv_obj_get_parent(o))
        if (lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return 0;
    return 1;
}

static lv_obj_t *find_in(lv_obj_t *o, const char *text, int contains)
{
    if (lv_obj_check_type(o, &lv_label_class) && visible(o)) {
        const char *t = lv_label_get_text(o);
        if (contains ? tstr(t, text) != NULL : !tcmp(t, text)) return o;
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *r = find_in(lv_obj_get_child(o, (int32_t)i), text, contains);
        if (r) return r;
    }
    return NULL;
}

/* A visible label: on the top layer (popups, toasts) or the screen. */
static lv_obj_t *find(const char *text, int contains)
{
    lv_obj_t *o = find_in(lv_layer_top(), text, contains);
    return o ? o : find_in(front(), text, contains);
}

/* A row of the window open over the page, not the page's own words. */
static int in_window(const char *text) { return find_in(lv_layer_top(), text, 0) != NULL; }

/* The nth (0-based) visible label with exactly this text, in tree order. */
static lv_obj_t *nth_in(lv_obj_t *o, const char *text, int *n)
{
    if (lv_obj_check_type(o, &lv_label_class) && visible(o) && !tcmp(lv_label_get_text(o), text) &&
        (*n)-- == 0)
        return o;
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *r = nth_in(lv_obj_get_child(o, (int32_t)i), text, n);
        if (r) return r;
    }
    return NULL;
}

static lv_obj_t *find_nth(lv_obj_t *root, const char *text, int n) { return nth_in(root, text, &n); }

static void center_of(lv_obj_t *o, int *x, int *y)
{
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    *x = (a.x1 + a.x2) / 2;
    *y = (a.y1 + a.y2) / 2;
}

/* A visible clickable widget showing icon `img` (a tile's toolbar
 * button, quick playback's bar). */
static lv_obj_t *icon_btn_in(lv_obj_t *o, const void *img)
{
    if (lv_obj_has_flag(o, LV_OBJ_FLAG_CLICKABLE) && lv_obj_get_child_count(o) == 1 && visible(o)) {
        lv_obj_t *i = lv_obj_get_child(o, 0);
        if (lv_obj_check_type(i, &lv_image_class) && is_icon(lv_image_get_src(i), img)) return o;
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *r = icon_btn_in(lv_obj_get_child(o, (int32_t)i), img);
        if (r) return r;
    }
    return NULL;
}

static lv_obj_t *icon_btn(const void *img) { return icon_btn_in(front(), img); }

/* Click the widget showing `text` (a button's label clicks the button). */
static int click_text(const char *text)
{
    lv_obj_t *l = find(text, 0);
    if (!l) l = find(text, 1);
    CHECK(l, "no '%s' on screen", text);
    if (!l && g_shots) {                        /* what there is instead */
        char n[48];
        snprintf(n, sizeof n, "lost-%d", g_fail);
        shot(n);
    }
    if (!l) return -1;
    int x, y;
    center_of(l, &x, &y);
    click_at(x, y);
    return 0;
}

/* The same for one further down a page: scrolled to first. */
static int click_far(const char *text)
{
    lv_obj_t *l = find(text, 0);
    if (!l) l = find(text, 1);
    if (l) lv_obj_scroll_to_view_recursive(l, LV_ANIM_OFF);
    run(50);
    return click_text(text);
}

static lv_obj_t *find_textarea(lv_obj_t *o, int nth, int *seen)
{
    if (lv_obj_check_type(o, &lv_textarea_class) && (*seen)++ == nth) return o;
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *r = find_textarea(lv_obj_get_child(o, (int32_t)i), nth, seen);
        if (r) return r;
    }
    return NULL;
}

/* The nth text field: of the window over the page when it has any, else
 * the page's. */
static lv_obj_t *textarea(int nth)
{
    int seen = 0;
    if (ui_popup_is_open()) {
        lv_obj_t *o = find_textarea(lv_layer_top(), nth, &seen);
        if (seen) return o;
    }
    seen = 0;
    return find_textarea(front(), nth, &seen);
}

static lv_obj_t *dd_near(const char *label);
static lv_obj_t *pick_near(const char *label);
static int       pick_count(lv_obj_t *pick);
static void      pick(lv_obj_t *pick, int sel);

/* The Channels page's channel table (the rows under the "Channel name"
 * header), channel `ch`'s row, and a click on its number (checks it). */
static lv_obj_t *chan_rows(void)
{
    lv_obj_t *h = find("Channel name", 0);
    if (!h) return NULL;
    lv_obj_t *hdr = lv_obj_get_parent(h);
    return lv_obj_get_child(lv_obj_get_parent(hdr), (int32_t)lv_obj_get_index(hdr) + 1);
}

static lv_obj_t *chan_row(int ch)
{
    lv_obj_t *t = chan_rows();
    return t && ch < (int)lv_obj_get_child_count(t) ? lv_obj_get_child(t, ch) : NULL;
}

static void click_chan(int ch, int cell)
{
    lv_obj_t *r = chan_row(ch);
    CHECK(r, "channel %d's row", ch + 1);
    if (!r) return;
    lv_obj_scroll_to_view(r, LV_ANIM_OFF);
    run(50);
    int x, y;
    center_of(lv_obj_get_child(r, cell), &x, &y);
    click_at(x, y);
    run(50);
}
#define DEV_MODEL 6                     /* a device row's Model column; Hostname after it */
#define DEV_HOST 7
#define DEV_PREVIEW 10                  /* a device row's Preview column */
#define CH_NUM 0                        /* the number: a click checks the row */
#define CH_TICK 1
#define CH_OP 3                         /* edit; delete, or + on an empty channel */
#define CH_DIAG 7
#define CH_CAMSET 8                     /* the camera's own settings */
#define CH_ORDER 9                      /* up, down */
#define CH_ENABLE 10                    /* the switch */

static void click_obj(lv_obj_t *o);

/* A click on channel `ch`'s icon button `k` in column `cell` (Op: 0
 * edit, 1 delete or +; Diag: 0). */
static void click_chan_icon(int ch, int cell, int k)
{
    lv_obj_t *r = chan_row(ch);
    lv_obj_t *col = r ? lv_obj_get_child(r, cell) : NULL;
    lv_obj_t *b = col ? lv_obj_get_child(col, k) : NULL;
    CHECK(b && lv_obj_check_type(b, &lv_button_class), "channel %d's icon %d.%d", ch + 1, cell, k);
    if (!b) return;
    lv_obj_scroll_to_view(r, LV_ANIM_OFF);
    run(50);
    int x, y;
    center_of(b, &x, &y);
    click_at(x, y);
    run(50);
}
#define OP_EDIT 0
#define OP_DEL 1                        /* or + */

/* A device's Preview button, its row scrolled into view; NULL if none. */
static lv_obj_t *preview_btn(const char *ip)
{
    lv_obj_t *l = find(ip, 0);
    if (!l) return NULL;
    lv_obj_t *row = lv_obj_get_parent(l);
    lv_obj_scroll_to_view(row, LV_ANIM_OFF);
    run(50);
    return lv_obj_get_child(lv_obj_get_child(row, DEV_PREVIEW), 0);
}

/* The channel table's header check box (every channel). */
static lv_obj_t *chan_all(void)
{
    lv_obj_t *h = find("Channel name", 0);
    return h ? lv_obj_get_child(lv_obj_get_parent(h), CH_TICK) : NULL;
}

static int disabled(const char *text)
{
    lv_obj_t *l = find(text, 0);
    return l && lv_obj_has_state(lv_obj_get_parent(l), LV_STATE_DISABLED);
}

/* A visible A8 icon `img` among `o`'s descendants. */
static int icon_shown(lv_obj_t *o, const lv_image_dsc_t *img)
{
    if (!o) return 0;
    if (lv_obj_check_type(o, &lv_image_class) && visible(o) &&
        (is_icon(lv_image_get_src(o), img) || lv_obj_get_user_data(o) == img))     /* a hard-edged copy (ui_osd_icon) */
        return 1;
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i)
        if (icon_shown(lv_obj_get_child(o, (int32_t)i), img)) return 1;
    return 0;
}

/* The shown icon `img` under o, or NULL. */
static lv_obj_t *icon_obj(lv_obj_t *o, const lv_image_dsc_t *img)
{
    if (!o) return NULL;
    if (lv_obj_check_type(o, &lv_image_class) && visible(o) &&
        (is_icon(lv_image_get_src(o), img) || lv_obj_get_user_data(o) == img))
        return o;
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *f = icon_obj(lv_obj_get_child(o, (int32_t)i), img);
        if (f) return f;
    }
    return NULL;
}

/* Notification i (0 the newest) is from `who`, says `text`, with `sev`. */
static int note_is(int i, ui_note_sev_t sev, const char *who, const char *text)
{
    const ui_note_t *n = ui_note_at(i);
    return n && n->sev == sev && !strcmp(n->who, who) && !strcmp(n->text, text);
}

/* A visible bell (ui_bell) under `o` whose middle is between y0 and y1. */
static lv_obj_t *bell_find(lv_obj_t *o, int y0, int y1)
{
    if (lv_obj_has_flag(o, LV_OBJ_FLAG_CLICKABLE) && visible(o))
        for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
            lv_obj_t *c = lv_obj_get_child(o, (int32_t)i);
            if (!lv_obj_check_type(c, &lv_image_class) || !is_icon(lv_image_get_src(c), &ui_icon_bell)) continue;
            lv_area_t a;
            lv_obj_get_coords(o, &a);
            if ((a.y1 + a.y2) / 2 >= y0 && (a.y1 + a.y2) / 2 < y1) return o;
        }
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *r = bell_find(lv_obj_get_child(o, (int32_t)i), y0, y1);
        if (r) return r;
    }
    return NULL;
}

/* The number on a bell's red circle, "" when it has none. */
static const char *bell_badge(lv_obj_t *bell)
{
    if (!bell) return "(no bell)";
    lv_obj_t *badge = lv_obj_get_child(bell, -1);
    if (!badge || !visible(badge)) return "";
    lv_obj_t *l = lv_obj_get_child(badge, -1);
    return l && lv_obj_check_type(l, &lv_label_class) ? lv_label_get_text(l) : "(no label)";
}

/* The live view's page arrow (0 previous, 1 next): a round button on the
 * screen holding a LV_SYMBOL_LEFT / RIGHT label. */
static lv_obj_t *page_arrow(int next)
{
    lv_obj_t *scr = lv_screen_active();
    for (uint32_t i = 0; i < lv_obj_get_child_count(scr); ++i) {
        lv_obj_t *b = lv_obj_get_child(scr, (int32_t)i);
        if (!lv_obj_check_type(b, &lv_button_class)) continue;
        for (uint32_t k = 0; k < lv_obj_get_child_count(b); ++k) {
            lv_obj_t *l = lv_obj_get_child(b, (int32_t)k);
            if (lv_obj_check_type(l, &lv_label_class) &&
                !tcmp(lv_label_get_text(l), next ? LV_SYMBOL_RIGHT : LV_SYMBOL_LEFT))
                return b;
        }
    }
    return NULL;
}

static int arrow_up(int next)
{
    lv_obj_t *b = page_arrow(next);
    return b && visible(b);
}

/* The tile showing `title` (its name's parent: the outlined name sits on
 * the tile). */
static lv_obj_t *tile(const char *title)
{
    lv_obj_t *l = find(title, 0);
    return l ? lv_obj_get_parent(l) : NULL;
}

/* ---- the steps ---------------------------------------------------------------------------- */

#define SAVE LV_SYMBOL_SAVE "  Save"

/* A section's schema form, as the menu used to open it (the management
 * screens show their own pages now). */
static void open_form(const char *key)
{
    for (int i = 0; i < g_model.n_sections; ++i)
        if (!strcmp(g_model.sections[i].key, key)) ui_form_open(i, -1);
    run(100);
}

/* A camera's settings as the model shows them (the password "***"),
 * written the short way: an older file's URLs. */
static int from_url(const char *url, const char *sub_url, const char *onvif_url, ui_manual_t *m)
{
    cam_addr_t a = cam_url(url), s = cam_url(sub_url ? sub_url : "");
    ui_cam_fields_t f;
    memset(&f, 0, sizeof f);
    snprintf(f.protocol, sizeof f.protocol, "%s", a.protocol);
    snprintf(f.host, sizeof f.host, "%s", a.host);
    snprintf(f.user, sizeof f.user, "%s", a.user);
    snprintf(f.pass, sizeof f.pass, "%s", a.password);
    snprintf(f.stream, sizeof f.stream, "%s", a.stream);
    snprintf(f.path, sizeof f.path, "%s", a.path);
    if (cam_is(&s, "rtsp")) snprintf(f.sub_path, sizeof f.sub_path, "%s", s.path);
    f.port = a.port;
    f.channel = a.channel;
    if (onvif_url) {
        char u[64], pw[128], h[128];
        if (cam_http_split(onvif_url, u, sizeof u, pw, sizeof pw, h, sizeof h, &f.onvif_port, f.onvif_path,
                           sizeof f.onvif_path) < 0 || strcmp(h, a.host))
            f.onvif_port = 0, f.onvif_path[0] = 0;
    }
    return ui_manual_from_fields(&f, m);
}

/* A camera's settings (as the model shows them) back into the add
 * window's fields: every form the window makes, and what it cannot hold. */
static void test_cam_url(void)
{
    ui_manual_t m;
    CHECK(from_url("netip://admin:***@192.168.1.30:34567/?ch=1&stream=main", "", NULL, &m) == 0 &&
              m.kind == UI_MANUAL_NETIP && !strcmp(m.host, "192.168.1.30") && m.port == 34567 &&
              !strcmp(m.user, "admin") && !strcmp(m.pass, "***") && m.dev_channel == 2,
          "netip: %s:%d %s ch %d", m.host, m.port, m.user, m.dev_channel);
    CHECK(from_url("netip://cam.local/", "", NULL, &m) == 0 && m.kind == UI_MANUAL_NETIP && m.port == 34567 &&
              !m.user[0] && !m.pass[0] && m.dev_channel == 1,
          "netip, nothing but the host");
    CHECK(from_url("netip://h/?ch=0&stream=extra", "", NULL, &m) == 0 && m.kind == UI_MANUAL_NETIP, "netip: extra as main");
    CHECK(from_url("dahua://op:***@192.168.1.60:37777/?ch=2&stream=main", "", NULL, &m) == 0 &&
              m.kind == UI_MANUAL_DAHUA_TCP && !strcmp(m.host, "192.168.1.60") && m.port == 37777 &&
              !strcmp(m.user, "op") && m.dev_channel == 3,
          "dahua: %s:%d ch %d", m.host, m.port, m.dev_channel);
    CHECK(from_url("dahua://h/?ch=0&stream=sub", "", NULL, &m) == 0 && m.kind == UI_MANUAL_DAHUA_TCP, "dahua: sub as main");
    CHECK(from_url("rtsp://op:***@nvr:554/cam/realmonitor?channel=3&subtype=0",
                   "rtsp://op:***@nvr/cam/realmonitor?channel=3&subtype=1", NULL, &m) == 0 &&
              m.kind == UI_MANUAL_RTSP && !strcmp(m.sub_path, "/cam/realmonitor?channel=3&subtype=1") && m.port == 554 &&
              !strcmp(m.user, "op"), "dahua's paths: %s", m.main_path);
    int tch = 0;
    CHECK(ui_rtsp_tpl_find("/Streaming/Channels/1201", "/Streaming/Channels/1202", &tch) == 3 && tch == 12 &&
              ui_rtsp_tpl_find("/Preview_02_main", "/Preview_02_sub", &tch) == 6 && tch == 2 &&
              ui_rtsp_tpl_find("/Streaming/Channels/101", "/Streaming/Channels/202", &tch) < 0 &&
              ui_rtsp_tpl_find("/", "", &tch) < 0, "whose paths these are");
    CHECK(from_url("rtsp://op:***@nvr/cam/realmonitor?channel=3&subtype=0", "", NULL, &m) == 0 &&
              m.kind == UI_MANUAL_RTSP && !strcmp(m.main_path, "/cam/realmonitor?channel=3&subtype=0"),
          "dahua's path without its sub-stream: plain RTSP, as it is");
    CHECK(from_url("rtsp://admin:***@10.0.0.5:554/Streaming/Channels/101",
                   "rtsp://admin:***@10.0.0.5/Streaming/Channels/102", "http://10.0.0.5:8080/onvif/device_service",
                   &m) == 0 &&
              m.kind == UI_MANUAL_ONVIF && m.port == 8080 && !strcmp(m.main_path, "/Streaming/Channels/101") &&
              !strcmp(m.sub_path, "/Streaming/Channels/102"),
          "onvif: its device service's port, the paths kept for RTSP");
    CHECK(from_url("rtsp://10.0.0.5/x", "", "http://10.0.0.9/onvif/device_service", &m) == 0 &&
              m.kind == UI_MANUAL_RTSP, "an ONVIF address on another host: RTSP");
    CHECK(from_url("rtsp://10.0.0.6:8554", "", NULL, &m) == 0 && m.kind == UI_MANUAL_RTSP && m.port == 8554 &&
              !m.user[0] && !strcmp(m.main_path, "/"), "rtsp, no path: /");
    /* Any characters in the login: shown as they are, never escaped. */
    ui_cam_fields_t f;
    memset(&f, 0, sizeof f);
    snprintf(f.protocol, sizeof f.protocol, "netip");
    snprintf(f.host, sizeof f.host, "10.0.0.7");
    snprintf(f.user, sizeof f.user, "a@b:c");
    snprintf(f.pass, sizeof f.pass, "p@ss:w/o?r#d \"x\" \\y %%41 z");
    CHECK(ui_manual_from_fields(&f, &m) == 0 && !strcmp(m.user, "a@b:c") &&
              !strcmp(m.pass, "p@ss:w/o?r#d \"x\" \\y %41 z"), "the login as it is: %s", m.pass);
    CHECK(from_url("capture:0", "", NULL, &m) < 0 && from_url("", "", NULL, &m) < 0, "capture, empty");
}

/* Dates and times in the chosen formats, written and read (ui_fmt.h). */
static void test_formats(void)
{
    struct tm tm = { .tm_year = 126, .tm_mon = 10, .tm_mday = 6, .tm_hour = 14, .tm_min = 5, .tm_sec = 9 };
    static const struct { const char *date, *time, *dt, *day, *mid, *noon, *h0, *h14; } F[] = {
        { "YYYY-MM-DD", "24h", "2026-11-06  14:05:09", "11-06", "00:00", "12:00", "00", "14" },
        { "DD.MM.YYYY", "24h", "06.11.2026  14:05:09", "06.11", "00:00", "12:00", "00", "14" },
        { "MM/DD/YYYY", "12h", "11/06/2026  2:05:09 PM", "11/06", "12:00 AM", "12:00 PM", "12 AM", "2 PM" },
    };
    char b[64];
    int y, m, d;
    for (int i = 0; i < 3; ++i) {
        ui_fmt_set(F[i].date, F[i].time);
        ui_format_datetime(&tm, 1, b, sizeof b);
        CHECK(!strcmp(b, F[i].dt), "%s, %s: %s", F[i].date, F[i].time, b);
        const char *e = ui_read_date(b, &y, &m, &d);
        CHECK(e && y == 2026 && m == 11 && d == 6 && ui_read_clock(e) == 14 * 3600 + 5 * 60 + 9, "read back: %s", b);
        ui_format_day(&tm, b, sizeof b);
        CHECK(!strcmp(b, F[i].day), "the day alone: %s", b);
        ui_format_min(0, b, sizeof b);
        CHECK(!strcmp(b, F[i].mid) && ui_read_clock(b) == 0, "midnight: %s", b);
        ui_format_min(720, b, sizeof b);
        CHECK(!strcmp(b, F[i].noon) && ui_read_clock(b) == 43200, "noon: %s", b);
        ui_format_hour(0, b, sizeof b);
        CHECK(!strcmp(b, F[i].h0), "an axis' first hour: %s", b);
        ui_format_hour(14, b, sizeof b);
        CHECK(!strcmp(b, F[i].h14), "an axis' hour: %s", b);
        /* ISO whatever is chosen, and 24 hours without AM or PM */
        CHECK(ui_read_date("2026-11-06", &y, &m, &d) && m == 11 && d == 6, "ISO taken");
        CHECK(ui_read_clock("22:30") == 81000 && ui_read_clock("2230") == 81000 && ui_read_clock("10:30 pm") == 81000, "22:30");
        CHECK(!ui_read_date("31.02.2026", &y, &m, &d) && !ui_read_date("2026-13-01", &y, &m, &d) && !ui_read_date("6.11.26", &y, &m, &d),
              "not dates");
        CHECK(ui_read_clock("24:00") < 0 && ui_read_clock("13:00 PM") < 0 && ui_read_clock("12:60") < 0 && ui_read_clock("") < 0 &&
                  ui_read_clock("10:00 xx") < 0, "not times");
    }
    ui_fmt_set("DD.MM.YYYY", "24h");
    CHECK(ui_read_date("06.11.2026", &y, &m, &d) && m == 11 && d == 6, "the day first");
    ui_fmt_set("MM/DD/YYYY", "24h");
    CHECK(ui_read_date("06/11/2026", &y, &m, &d) && m == 6 && d == 11, "the month first");
    ui_fmt_set("YYYY-MM-DD", "24h");
}

static void test_layout_math(void)
{
    ui_cell_t c[UI_LAYOUT_MAX];
    CHECK(ui_layout_cells(W, H, 4, 0, 4, c) == 4, "4 cells");
    CHECK(c[3].x == 640 && c[3].y == 360 && c[3].w == 640 && c[3].h == 360, "cell 4 %d,%d %dx%d",
          c[3].x, c[3].y, c[3].w, c[3].h);
    CHECK(ui_layout_pages(1, 4) == 4 && ui_layout_pages(4, 4) == 1 && ui_layout_pages(9, 10) == 2, "pages");
    ui_layout_cells(W, H, 1, 2, 4, c);
    CHECK(c[0].ch == 2 && c[0].x == 0 && c[0].y == 0 && c[0].w == W && c[0].h == H, "page 3 of 1x1 shows CAM3");
    ui_layout_cells(W, H, 9, 0, 4, c);
    int area = 0;
    for (int i = 0; i < 9; ++i) area += c[i].w * c[i].h;
    CHECK(area == W * H && c[4].ch == -1, "3x3 covers the screen, no channel past 4");
    CHECK(c[1].x == 416 && c[2].x == 848 && c[2].w == W - 848, "3x3 columns on 16-pixel edges (%d, %d)",
          c[1].x, c[2].x);
    CHECK(!ui_layout_valid(2) && ui_layout_cells(W, H, 2, 0, 4, c) == 0, "2 is not a layout");
    static const int layouts[] = { 1, 4, 8, 9, 10, 16, 25, 32, 36, 64 };
    for (size_t k = 0; k < sizeof layouts / sizeof layouts[0]; ++k) {
        int n = ui_layout_cells(W, H, layouts[k], 0, 64, c);
        long a = 0;
        int inside = 1;
        for (int i = 0; i < n; ++i) {
            a += (long)c[i].w * c[i].h;
            inside &= c[i].x >= 0 && c[i].y >= 0 && c[i].x + c[i].w <= W && c[i].y + c[i].h <= H &&
                      c[i].x % 16 == 0 && c[i].y % 2 == 0;
        }
        int want = layouts[k] == 32 ? 36 : layouts[k];
        CHECK(n == want && a == (long)W * H && inside, "%d windows cover the screen, aligned", layouts[k]);
    }
    /* 10 (2+8): two 2 x 2 windows across the top of a 4 x 4 grid, two rows
     * of four under them, CAM1 and CAM2 the large ones */
    int n10 = ui_layout_cells(W, H, 10, 0, 16, c);
    CHECK(n10 == 10 && c[0].x == 0 && c[0].w == W / 2 && c[0].h == H / 2 && c[1].x == W / 2 && c[1].y == 0 &&
              c[2].y == H / 2 && c[2].w == W / 4 && c[5].x == 3 * W / 4 && c[6].y == 3 * H / 4 && c[9].ch == 9 &&
              !strcmp(ui_layout_name(10), "2+8") && ui_layout_pages(10, 16) == 2,
          "2+8: two large on top, two rows of four (%d cells, %dx%d)", n10, c[0].w, c[0].h);
    ui_layout_cells(W, H, 10, 1, 16, c);
    CHECK(c[0].ch == 10 && c[5].ch == 15 && c[6].ch == -1, "2+8: page 2 from CAM11 (%d)", c[0].ch);
    /* 32: a 6x6 grid, 32 channels a page, the last 4 cells spare */
    int n32 = ui_layout_cells(W, H, 32, 0, 64, c);
    CHECK(n32 == 36 && c[31].ch == 31 && c[32].ch == -1 && c[35].ch == -1 && c[6].y == c[0].h &&
              c[0].w == c[1].w && c[35].x + c[35].w == W && c[35].y + c[35].h == H,
          "32: 6x6, CAM1-CAM32, 4 spare cells (%d cells, %d %d)", n32, c[31].ch, c[32].ch);
    ui_layout_cells(W, H, 32, 1, 64, c);
    CHECK(c[0].ch == 32 && c[31].ch == 63 && c[32].ch == -1, "32: page 2 starts at CAM33 (%d)", c[0].ch);

    /* A view of the user's own: CAM3 across the top on every page, two
     * cameras a page under it, a corridor window and a gap. */
    ui_view_t v = { "v", 3, { { 0, 0, 24, 12, 3 }, { 0, 12, 12, 12, 0 }, { 12, 12, 4, 12, 0 } } };
    int lay = UI_LAYOUT_VIEW;
    ui_layout_views(&v, 1);
    CHECK(ui_layout_valid(lay) && !ui_layout_valid(lay + 1) && !strcmp(ui_layout_name(lay), "v"), "one view");
    CHECK(ui_layout_pages(lay, 6) == 3 && ui_layout_pages(lay, 3) == 1 && ui_layout_pages(lay, 1) == 1 &&
              ui_layout_pages(lay, 2) == 1, "its pages (%d)", ui_layout_pages(lay, 6));
    int nv = ui_layout_cells(W, H, lay, 0, 6, c);
    CHECK(nv == 3 && c[0].ch == 2 && c[0].w == W && c[0].h == H / 2 && c[1].ch == 0 && c[2].ch == 1 &&
              c[2].x == 640 && c[2].w == 208 && c[2].h == H / 2, "page 1: CAM3, CAM1, CAM2 (%d %d %d)", c[0].ch, c[1].ch,
          c[2].ch);
    ui_layout_cells(W, H, lay, 1, 6, c);
    CHECK(c[0].ch == 2 && c[1].ch == 3 && c[2].ch == 4, "page 2: CAM3, CAM4, CAM5 (%d %d)", c[1].ch, c[2].ch);
    ui_layout_cells(W, H, lay, 9, 6, c);
    CHECK(c[0].ch == 2 && c[1].ch == 5 && c[2].ch == -1, "the last page: CAM6");
    CHECK(ui_layout_page_of(lay, 0) == 0 && ui_layout_page_of(lay, 1) == 0 && ui_layout_page_of(lay, 2) == 0 &&
              ui_layout_page_of(lay, 3) == 1 && ui_layout_page_of(lay, 5) == 2, "each camera's page");
    int x = 1, y = 1;
    CHECK(!ui_view_free(&v, -1, 0, 0, 6, 6) && ui_view_free(&v, -1, 16, 12, 8, 12) && !ui_view_free(&v, -1, 17, 12, 8, 12),
          "what is free");
    CHECK(!ui_view_fit(&v, -1, &x, &y, 8, 8, UI_VIEW_GRID) && x == 16 && y == 12 &&
              ui_view_fit(&v, -1, &x, &y, 9, 6, UI_VIEW_GRID) < 0, "the nearest free place (%d,%d)", x, y);
    x = 14, y = 11;
    ui_view_snap(&v, -1, &x, &y, 8, 8);
    CHECK(x == 16 && y == 12, "to the edges near it (%d,%d)", x, y);
    x = 5, y = 4;
    ui_view_snap(&v, 0, &x, &y, 8, 8);
    CHECK(x == 4 && y == 4, "its right edge to a window's (%d,%d)", x, y);
    static const int from[] = { 1, 4, 8, 9, 10, 16, 36 };
    for (size_t k = 0; k < sizeof from / sizeof from[0]; ++k) {
        int area2 = 0, clear = 1;
        ui_view_t f = { "", 0, { { 0 } } };
        CHECK(!ui_view_from(&f, from[k]) && f.n == from[k], "a view from %d windows", from[k]);
        for (int i = 0; i < f.n; ++i) {
            area2 += f.t[i].w * f.t[i].h;
            clear &= ui_view_free(&f, i, f.t[i].x, f.t[i].y, f.t[i].w, f.t[i].h);
        }
        CHECK(area2 == UI_VIEW_GRID * UI_VIEW_GRID && clear, "%d windows cover it once", from[k]);
    }
    ui_view_t none = { "", 0, { { 0 } } };
    CHECK(ui_view_from(&none, 25) < 0 && ui_view_from(&none, 64) < 0, "not from 25 or 64");
    ui_layout_views(NULL, 0);
    CHECK(!ui_layout_valid(lay), "none again");
}

static void test_live(void)
{
    CHECK(find("Gate", 0) && find("Yard", 0) && find("CAM 3", 0) && find("CAM 4", 0), "tile titles");
    CHECK(!find("1920x1080", 1), "no stream line on the tiles");
    CHECK(find("Connecting...", 0) && find("No video", 0) && find("DESCRIBE: 404", 0), "tile states");
    CHECK(icon_shown(tile("CAM 4"), &ui_icon_add) && !find("No camera", 0), "an empty slot: a \"+\"");
    lv_obj_t *gate = find("Gate", 0);
    if (gate) {
        int gx, gy;
        center_of(gate, &gx, &gy);
        CHECK(gx < 120 && gy > 300 && gy < 360, "the name at the bottom left (%d, %d)", gx, gy);
    }
    CHECK(find("LIVE 1/3", 1), "totals in the navigation bar");
    lv_obj_t *clk = find("2026-11-26  14:32:05", 0);
    int x, y;
    CHECK(clk, "clock");
    if (clk) {
        center_of(clk, &x, &y);
        CHECK(x > W - 200 && y < 40, "clock in the top right corner (%d, %d)", x, y);
    }
    CHECK(icon_shown(tile("Gate"), &ui_icon_rec) && icon_shown(tile("Gate"), &ui_icon_ev_motion) &&
          icon_shown(tile("Gate"), &ui_icon_ev_human) && !icon_shown(tile("Gate"), &ui_icon_ev_face) &&
          !icon_shown(tile("Yard"), &ui_icon_rec), "REC, motion and human icons on the recording tile only");
    CHECK(!find("offline", 1), "no toast for a camera whose tile shows it");
    CHECK(!find("Main menu", 0), "navigation bar hidden at first");
    /* Drawn under the live view's alpha holes (Rockchip): opaque, it hid the video. */
    CHECK(lv_obj_get_style_bg_opa(lv_layer_bottom(), 0) == LV_OPA_TRANSP, "the bottom layer is transparent");
    shot("live");
}

static void test_navbar(void)
{
    move_to(W / 2, H + 50);                     /* clamped to the bottom edge */
    lv_obj_t *menu = find("Main menu", 1);
    int x, y;
    CHECK(menu, "navigation bar on the bottom edge");
    if (menu) {
        center_of(menu, &x, &y);
        CHECK(y > H - VG_SIZE_NAVBAR, "bar at the bottom (y %d)", y);
    }
    shot("navbar");
    move_to(W / 2, H / 2);
    run(VG_DURATION_NAVBAR_HIDE + 300);
    menu = find("Main menu", 1);
    if (menu) center_of(menu, &x, &y);
    CHECK(!menu || y >= H, "bar hidden %d ms after the pointer left", VG_DURATION_NAVBAR_HIDE);
}

static void test_context_and_full_screen(void)
{
    move_to(300, 200);                          /* over CAM1 */
    button(BTN_RIGHT);
    run(50);
    CHECK(ui_popup_is_open() && !find("Full screen", 1) && !find("Pin navigation bar", 1) &&
          !find("Next page", 1) && !find("Snapshot", 1) && !find("Back up", 1) && !find("Audio", 1),
          "the context menu has nothing but its seven items");
    {
        static const char *const order[] = { "Main menu", "Channels", "Playback", "Record", "PTZ", "Display",
                                             "Split" };
        int prev = -1, ok = 1;
        for (size_t i = 0; i < sizeof order / sizeof order[0]; ++i) {
            lv_obj_t *l = find(order[i], 1);
            int x, y;
            if (l) center_of(l, &x, &y);
            ok &= l && y > prev;
            prev = l ? y : prev;
        }
        CHECK(ok, "context menu: Main menu, Channels, Playback, Record, PTZ, Display, Split");
    }
    shot("context");
    button(BTN_RIGHT);                          /* right again: closed */
    run(50);
    CHECK(!ui_popup_is_open(), "right button closes the context menu");

    int calls = g_tile_calls;
    click_at(900, 200);                         /* CAM2 */
    run(100);
    click_at(900, 200);
    run(50);
    CHECK(g_tile_calls == calls + 1 && g_tiles[1].w == W && g_tiles[0].w == 0,
          "double click: CAM2 full screen (%dx%d)", g_tiles[1].w, g_tiles[1].h);
    CHECK(g_tiles[1].h == H && g_tiles[1].y == 0, "full screen is the whole screen");
    CHECK(find("Yard", 0) && !find("Gate", 0), "one tile");
    shot("fullscreen");
    click_at(640, 300);
    run(100);
    click_at(640, 300);
    run(50);
    CHECK(g_tiles[0].w == 640 && g_tiles[1].x == 640 && g_tiles[1].w == 640, "double click again: 2x2");

    /* Two clicks too far apart are not a double click. */
    calls = g_tile_calls;
    click_at(300, 200);
    run(VG_DURATION_DOUBLE_CLICK + 100);
    click_at(300, 200);
    run(50);
    CHECK(g_tile_calls == calls, "slow clicks keep the layout");

    /* Paging in single view through the context menu. */
    move_to(300, 200);
    button(BTN_RIGHT);
    click_text("Split");
    CHECK(ui_popup_sub_is_open() && find("1 window", 1) && find("4 windows", 1) && !find("8 windows", 1),
          "Split: only the layouts a 4-channel platform can show");
    click_text("1 window");
    CHECK(g_tiles[0].w == W && g_tiles[1].w == 0, "single view shows CAM1");
    /* What happens unasked goes to the bell's list, not over the screen. */
    push_event(4, "offline");                   /* CAM4 is not on the screen */
    ui_app_refresh();
    CHECK(!find("offline", 1) && note_is(0, UI_NOTE_WARN, "CAM4", "offline") && ui_notes_count() == 1,
          "a camera off the screen offline: listed, no toast");
    run(VG_DURATION_TOAST + 50);
    push_event(2, "REC waiting for disk");
    push_event(3, "REC waiting for disk");
    push_event(1, "REC on");
    ui_app_refresh();
    CHECK(!find("REC waiting", 1) && note_is(0, UI_NOTE_WARN, "2 cameras", "REC waiting for disk") &&
          ui_notes_count() == 2, "one line for the same trouble on two cameras; REC on left to the tile");
    run(VG_DURATION_TOAST + 50);

    /* Different trouble at once: a line each, none lost. The same camera
     * twice is still one camera. A camera off the screen failing to
     * connect ("down") is said too. */
    push_event(1, "REC failed");
    push_event(1, "REC failed");
    push_event(2, "no decoder");
    push_event(3, "down");
    ui_app_refresh();
    CHECK(note_is(2, UI_NOTE_WARN, "CAM1", "REC failed") && note_is(1, UI_NOTE_BAD, "CAM2", "no decoder") &&
          note_is(0, UI_NOTE_WARN, "CAM3", "down") && ui_notes_count() == 5 && !find("no decoder", 1),
          "three troubles: three lines, newest first, no toast");
    /* A plate read: a line of its own (information: not counted). */
    push_plate(2, "\xd0\x90" "123" "\xd0\x92\xd0\xa1" " 77");        /* А123ВС 77, Cyrillic */
    ui_app_refresh();
    CHECK(note_is(0, UI_NOTE_INFO, "CAM2", "\xd0\x90" "123" "\xd0\x92\xd0\xa1" " 77"), "a plate read: CAM2, as written (Cyrillic)");
    push_plate(2, "B456EK 99");
    push_plate(3, "O001OO 178");
    ui_app_refresh();
    CHECK(note_is(1, UI_NOTE_INFO, "CAM2", "B456EK 99") && note_is(0, UI_NOTE_INFO, "CAM3", "O001OO 178") &&
          ui_notes_count() == 8, "each plate a line");
    CHECK(ui_notes_unread() == 5 && lv_subject_get_int(&ui_subj_bell) == 5, "the bell: 5 (plates not counted)");
    /* The page arrows: near the right edge, half way down. */
    CHECK(!arrow_up(1), "no arrow while the pointer is elsewhere");
    move_to(W - 20, H / 2);
    run(150);                                   /* the next poll */
    CHECK(arrow_up(1) && !arrow_up(0), "the next-page arrow at the right edge");
    shot("page_arrow");
    int ax, ay;
    center_of(page_arrow(1), &ax, &ay);
    click_at(ax, ay);
    CHECK(g_tiles[1].w == W && g_tiles[0].w == 0, "clicked: the next page shows CAM2");
    move_to(20, H / 2);
    run(150);
    center_of(page_arrow(0), &ax, &ay);
    CHECK(arrow_up(0), "the previous-page arrow at the left edge");
    click_at(ax, ay);
    CHECK(g_tiles[0].w == W, "clicked: back to CAM1");
    run(2200);
    CHECK(!arrow_up(0), "gone after 2 s without moving");
    move_to(20, 50);
    run(150);
    CHECK(!arrow_up(0), "not near the corners");
    click_at(ax, ay);
    button(BTN_RIGHT);
    click_text("Split");
    click_text("4 windows");
    CHECK(g_tiles[0].w == 640 && g_tiles[3].w == 640, "back to 2x2");

    /* The other items. */
    button(BTN_RIGHT);
    click_text("Playback");
    CHECK(find("Playback: nothing is recorded", 1), "Playback: no recordings, said why");
    CHECK(!ui_popup_is_open() && !ui_page_top(), "the menu closed, still on the live view");
    run(VG_DURATION_TOAST + 600);                  /* the toast goes */
    button(BTN_RIGHT);
    click_text("Channels");
    CHECK(ui_page_top() && find("Add", 1), "Channels: the camera list");
    button(BTN_RIGHT);
    button(BTN_RIGHT);
    click_text("Record");
    CHECK(ui_page_top() && find("Storage", 1) && find("Disk Manager", 0), "Record: the storage screen");
    button(BTN_RIGHT);
    button(BTN_RIGHT);
    click_text("Display");
    CHECK(ui_page_top() && find("Resolution", 0) && find("1280 x 720, 60 Hz", 0), "Display: the output");
    shot("display");
    button(BTN_RIGHT);
    CHECK(!ui_page_top(), "back on the live view");
}

static int put_display(const char *json);

/* The bell: test_context_and_full_screen left five troubles and three
 * plates in its list. Where it is, what it counts, what a click opens. */
static void test_bell(void)
{
    lv_obj_t *corner = bell_find(lv_screen_active(), 0, H);
    int x, y;
    CHECK(corner && !strcmp(bell_badge(corner), "5"), "the live view's corner: a bell, 5 (%s)", bell_badge(corner));
    if (corner) {
        center_of(corner, &x, &y);
        CHECK(x < 60 && y < 60, "at the top left: the clock is at the top right (%d, %d)", x, y);
    }
    shot("live_bell");
    /* The clock at the top left: the bell goes to the top right. */
    CHECK(put_display("{\"clock_position\":\"top-left\"}") == CONFIG_OK, "clock top left");
    if ((corner = bell_find(lv_screen_active(), 0, H))) center_of(corner, &x, &y);
    CHECK(corner && x > W - 60 && y < 60, "the bell at the top right (%d, %d)", x, y);
    CHECK(put_display("{\"clock_position\":\"top-right\"}") == CONFIG_OK, "clock top right again");

    /* The navigation bar's, before the totals and the clock. */
    move_to(W / 2, H - 1);
    run(300);
    lv_obj_t *nb = bell_find(lv_screen_active(), H - VG_SIZE_NAVBAR, H);
    lv_obj_t *tot = find("LIVE 1/3", 1);
    CHECK(nb && !strcmp(bell_badge(nb), "5"), "the bar's bell: 5");
    if (nb && tot) {
        int tx, ty;
        center_of(nb, &x, &y);
        center_of(tot, &tx, &ty);
        CHECK(x < tx && x > W / 2, "at the right, before the totals (%d < %d)", x, tx);
    }
    shot("navbar_bell");

    /* The main menu's: between LIVE and the account. */
    click_text("Main menu");
    lv_obj_t *mb = bell_find(lv_screen_active(), 0, VG_SIZE_PAGE_HEADER);
    lv_obj_t *live = find(LV_SYMBOL_VIDEO "  LIVE", 0);
    CHECK(mb && !strcmp(bell_badge(mb), "5"), "the main menu's bell: 5 (%s)", bell_badge(mb));
    if (mb && live) {
        int lx, ly;
        center_of(mb, &x, &y);
        center_of(live, &lx, &ly);
        CHECK(x > lx && x < W - 120 && abs(y - ly) < 4, "right of LIVE, left of the account (%d > %d)", x, lx);
    }
    shot("menu_bell");

    /* A click: Events -> Live alarms, the notifications newest first;
     * opened, they are read and the bell has the alarms left (none). */
    click_obj(mb);
    run(100);
    CHECK(ui_page_top() && find("Live alarms", 1) && find("Notifications", 0) && find("Mark all read", 1) &&
              find("O001OO 178", 0) && find("2 cameras", 0) && find("REC waiting for disk", 0) &&
              find("8, 8 new", 0), "the bell opens the alarm list with the notifications");
    lv_obj_t *n0 = find("O001OO 178", 0), *n7 = find("offline", 0);
    if (n0 && n7) {
        lv_area_t a, b;
        lv_obj_get_coords(n0, &a);
        lv_obj_get_coords(n7, &b);
        CHECK(a.y1 < b.y1 && lv_color_eq(lv_obj_get_style_text_color(n7, 0), UI_C(WARN)) &&
                  lv_color_eq(lv_obj_get_style_text_color(find("no decoder", 0), 0), UI_C(BAD)),
              "newest first, coloured by severity");
    }
    CHECK(ui_notes_unread() == 0 && lv_subject_get_int(&ui_subj_bell) == 0, "opened: read, the bell at 0");
    shot("alarm_notifications");
    /* One coming while the list is open: listed, counted till Mark all read. */
    push_event(4, "no decoder");
    ui_app_refresh();
    run(1100);
    CHECK(find("9, 1 new", 0) && lv_subject_get_int(&ui_subj_bell) == 1, "a new one while open: listed, counted");
    click_text("Mark all read");
    CHECK(find("9, 0 new", 0) && lv_subject_get_int(&ui_subj_bell) == 0, "Mark all read");
    button(BTN_RIGHT);
    mb = bell_find(lv_screen_active(), 0, VG_SIZE_PAGE_HEADER);
    CHECK(mb && !bell_badge(mb)[0], "back in the menu: the bell without a number");

    /* Past 99: "99+". */
    for (int i = 0; i < 250; ++i) ui_note(UI_NOTE_BAD, "CAM1", NULL, "REC failed");
    CHECK(!strcmp(bell_badge(mb), "99+") && ui_notes_count() == UI_NOTES_MAX, "99+; the newest %d kept",
          UI_NOTES_MAX);
    shot("menu_bell_99");
    click_obj(mb);
    run(100);
    click_text("Clear");
    CHECK(ui_notes_count() == 0 && find("Nothing new", 1), "Clear: none left");
    while (ui_page_top()) button(BTN_RIGHT);

    /* On the live view with nothing to see: no corner bell. One more
     * trouble: there, and a click on it opens the list. */
    run(300);
    CHECK(!bell_find(lv_screen_active(), 0, H - VG_SIZE_NAVBAR), "nothing new: no bell in the corner");
    push_event(3, "REC failed");
    ui_app_refresh();
    corner = bell_find(lv_screen_active(), 0, H - VG_SIZE_NAVBAR);
    CHECK(corner && !strcmp(bell_badge(corner), "1"), "one: the corner's bell again, 1");
    click_obj(corner);
    run(100);
    CHECK(ui_page_top() && find("Live alarms", 1) && find("REC failed", 0), "the corner's bell opens the list");
    while (ui_page_top()) button(BTN_RIGHT);
    run(300);
    CHECK(!bell_find(lv_screen_active(), 0, H - VG_SIZE_NAVBAR) && lv_subject_get_int(&ui_subj_bell) == 0,
          "read: the corner's bell gone");

    /* The answer to the user's own action is still a toast: small, at the
     * bottom right. */
    ui_toast(UI_TOAST_OK, "Saved");
    run(50);
    lv_obj_t *t = find("Saved", 1);
    if (t) center_of(t, &x, &y);
    CHECK(t && x > W / 2 && y > H / 2 && y < H - VG_SIZE_NAVBAR, "a user's toast: at the bottom right (%d, %d)", x,
          y);
    run(VG_DURATION_TOAST + 50);
    ui_notes_clear();
}

static int g_glide_sub;                 /* a submenu was open during a glide */

/* The pointer to (x, y) in steps of at most `step` pixels, 16 ms apart: a
 * hand moving a mouse, not one jump. */
static void glide(int x, int y, int step)
{
    int x0 = g_px, y0 = g_py, dx = x - x0, dy = y - y0;
    int d = abs(dx) > abs(dy) ? abs(dx) : abs(dy), n = (d + step - 1) / step;
    for (int i = 1; i <= n; ++i) {
        int nx = x0 + dx * i / n, ny = y0 + dy * i / n;
        ev(EV_REL, REL_X, nx - g_px);
        ev(EV_REL, REL_Y, ny - g_py);
        ev(EV_SYN, SYN_REPORT, 0);
        g_px = nx;
        g_py = ny;
        run(16);
        g_glide_sub |= ui_popup_sub_is_open();
    }
}

static lv_obj_t *item_of(const char *text)
{
    lv_obj_t *l = find(text, 1);
    return l ? lv_obj_get_parent(l) : NULL;
}

static void coords_of(const char *text, lv_area_t *a)
{
    lv_obj_t *o = item_of(text);
    if (o) lv_obj_get_coords(o, a);
    else *a = (lv_area_t){ 0, 0, 0, 0 };
}

/* Split opens under a pointer resting on it, as a desktop menu's
 * submenu does; another item closes it, a diagonal way into it does not. */
static void test_submenu_hover(void)
{
    lv_area_t sp, di, ex, sub, menu;
    move_to(300, 200);
    button(BTN_RIGHT);
    run(50);
    coords_of("Split", &sp);
    coords_of("Display", &di);
    coords_of("Exit", &ex);
    lv_obj_get_coords(lv_obj_get_parent(item_of("Split")), &menu);
    int sx = (sp.x1 + sp.x2) / 2, sy = (sp.y1 + sp.y2) / 2;
    int dx = (di.x1 + di.x2) / 2, dy = (di.y1 + di.y2) / 2;

    /* A sweep down the menu opens nothing on the way. */
    glide(dx, dy, 8);
    g_glide_sub = 0;
    glide((ex.x1 + ex.x2) / 2, (ex.y1 + ex.y2) / 2, 8);
    run(VG_DURATION_SUBMENU_OPEN + 100);
    CHECK(ui_popup_is_open() && !g_glide_sub && !ui_popup_sub_is_open(), "hover: a sweep across Split opens nothing");

    /* Resting on Split: open after the delay, not before. */
    glide(sx, sy, 8);
    run(VG_DURATION_SUBMENU_OPEN - 60);
    CHECK(!ui_popup_sub_is_open(), "hover: Split not open %d ms after the pointer came",
          VG_DURATION_SUBMENU_OPEN - 60);
    run(80);
    CHECK(ui_popup_sub_is_open() && find("1 window", 1) && find("4 windows", 1),
          "hover: Split open %d ms after", VG_DURATION_SUBMENU_OPEN + 20);
    lv_obj_get_coords(lv_obj_get_parent(item_of("4 windows")), &sub);
    CHECK(sub.x1 > menu.x2 && sub.y1 <= sp.y1, "hover: the submenu to the right of the menu, level with Split");
    shot("split_hover");

    /* Another item: closed after the longer delay. */
    glide(dx, dy, 8);
    CHECK(ui_popup_sub_is_open(), "hover: Display does not close it at once");
    run(VG_DURATION_SUBMENU_CLOSE + 20);
    CHECK(ui_popup_is_open() && !ui_popup_sub_is_open(), "hover: Display closes it after %d ms",
          VG_DURATION_SUBMENU_CLOSE);

    /* Diagonally from Split into the submenu, across Exit: kept. */
    glide(sx, sy, 8);
    run(VG_DURATION_SUBMENU_OPEN + 20);
    CHECK(ui_popup_sub_is_open(), "hover: open again");
    lv_obj_get_coords(lv_obj_get_parent(item_of("4 windows")), &sub);
    lv_area_t four;
    coords_of("4 windows", &four);
    glide(ex.x2 - 6, (ex.y1 + ex.y2) / 2, 8);           /* over Exit, near the submenu */
    lv_point_t p = { (int32_t)g_px, (int32_t)g_py };
    lv_obj_t *under = lv_indev_search_obj(lv_layer_top(), &p);
    CHECK(under == item_of("Exit"), "hover: the way to the submenu crosses Exit");
    run(60);
    glide((four.x1 + four.x2) / 2, (four.y1 + four.y2) / 2, 8);
    run(VG_DURATION_SUBMENU_CLOSE + 100);
    CHECK(ui_popup_sub_is_open() && find("4 windows", 1), "hover: the diagonal way keeps the submenu");

    /* Out of both menus (below them: the way there crosses no item):
     * everything stays. */
    glide((four.x1 + four.x2) / 2, H - 4, 16);
    glide(150, H - 4, 16);
    run(VG_DURATION_SUBMENU_CLOSE + 200);
    CHECK(ui_popup_is_open() && ui_popup_sub_is_open(), "hover: leaving both menus closes nothing");

    /* Clicking Split opens it at once, and a second click keeps it. */
    button(BTN_RIGHT);                                  /* closes the submenu */
    CHECK(ui_popup_is_open() && !ui_popup_sub_is_open(), "the right button closes the submenu first");
    move_to(dx, dy);
    run(VG_DURATION_SUBMENU_CLOSE + 50);
    move_to(sx, sy);
    button(BTN_LEFT);
    CHECK(ui_popup_sub_is_open(), "a click on Split opens it before the hover delay");
    button(BTN_LEFT);
    run(VG_DURATION_SUBMENU_OPEN + 50);
    CHECK(ui_popup_sub_is_open(), "a second click keeps it open");
    click_text("1 window");
    CHECK(!ui_popup_is_open() && g_tiles[0].w == W && g_tiles[1].w == 0, "hover-opened Split: 1 window");

    /* Near the right edge the submenu opens to the left of the menu. */
    move_to(W - 40, 200);
    button(BTN_RIGHT);
    run(50);
    coords_of("Split", &sp);
    lv_obj_get_coords(lv_obj_get_parent(item_of("Split")), &menu);
    glide((sp.x1 + sp.x2) / 2, (sp.y1 + sp.y2) / 2, 8);
    run(VG_DURATION_SUBMENU_OPEN + 20);
    CHECK(ui_popup_sub_is_open(), "hover: Split open near the edge");
    lv_obj_get_coords(lv_obj_get_parent(item_of("4 windows")), &sub);
    CHECK(sub.x2 < menu.x1 && sub.x1 >= 0, "near the right edge: the submenu on the menu's left");
    click_text("4 windows");
    CHECK(!ui_popup_is_open() && g_tiles[0].w == 640 && g_tiles[3].w == 640, "back to 2x2");
}

static void test_menu_and_settings(void)
{
    move_to(W / 2, H - 1);
    run(300);
    click_text("Main menu");
    CHECK(ui_page_top() && find("STORAGE", 0) && find("CAMERA", 0) && find("SYSTEM", 0) && find("PLAYBACK", 0) &&
          find("DISPLAY", 0) && find("MANAGEMENT", 0), "main menu: cards and the management row");
    shot("menu");

    lv_obj_t *rec = lv_obj_get_parent(find("STORAGE", 0));
    int rx, ry;
    center_of(rec, &rx, &ry);
    move_to(rx, ry);
    CHECK(lv_obj_has_state(rec, LV_STATE_HOVERED), "the tile under the pointer is hovered");
    click_text("STORAGE");
    CHECK(find("Disk Manager", 0) && find("Network Storage", 0), "STORAGE: the storage screen");
    button(BTN_RIGHT);
    open_form("record");
    CHECK(find("Recording directory", 0) && find("Segment length (s)", 0), "recording form from the schema");
    CHECK(find("Recording: 1 camera.", 1), "the recording's state");
    lv_obj_t *path = textarea(0), *seg = textarea(1);
    CHECK(path && seg && !strcmp(lv_textarea_get_text(seg), "60"), "values from the store");

    /* Save an invalid value: nothing changes, the store's error shows
     * under its field. */
    unsigned gen = config_generation();
    lv_textarea_set_text(path, "rec");
    click_text(SAVE);
    run(50);
    CHECK(config_generation() == gen, "invalid: not saved");
    CHECK(find("must be an absolute path", 1), "error under the field");
    CHECK(find("Not saved: 1 problem", 1), "toast");
    shot("error");

    /* A valid change: saved through the store, the generation moves. */
    lv_textarea_set_text(path, "/tmp");
    click_text(LV_SYMBOL_PLUS);
    click_text(LV_SYMBOL_PLUS);
    click_text(SAVE);
    run(50);
    vigil_config_t c;
    config_get(&c);
    CHECK(config_generation() == gen + 1 && c.record.segment == 62 && !strcmp(c.record.path, "/tmp"),
          "saved: segment %d, path %s", c.record.segment, c.record.path);
    CHECK(!find("must be an absolute path", 1) && find("Saved", 1), "errors gone, toast");
    shot("saved");
    button(BTN_RIGHT);                          /* back to the menu */
    CHECK(find("Main menu", 0), "back from the form");

    click_text("NETWORK");
    CHECK(find("Ethernet", 0) && find("Ports", 0) && find("Alarm center", 0) && find("QoS", 0) && find("LLDP", 0) && find("P2P", 0),
          "NETWORK: the network screen");
    button(BTN_RIGHT);
    open_form("api");
    CHECK(!find("applies after restart", 1), "api.listen applies at once: no restart mark");
    click_text("Listen on");                    /* the label: no keyboard */
    lv_obj_t *listen = textarea(0);
    int x, y;
    center_of(listen, &x, &y);
    click_at(x, y);
    CHECK(find("Listen on", 0) && lv_obj_check_type(lv_obj_get_child(lv_screen_active(), -1),
                                                    &lv_keyboard_class) &&
          visible(lv_obj_get_child(lv_screen_active(), -1)), "keyboard on a text field");
    run(VG_DURATION_TOAST);                     /* the "Saved" toast is gone */
    shot("keyboard");
    button(BTN_RIGHT);                          /* closes the keyboard */
    button(BTN_RIGHT);                          /* leaves the page (unchanged) */
    CHECK(find("SYSTEM", 0) && !ui_popup_is_open(), "back in the menu");

    /* PLAYBACK with no recordings (no pool here): says why, stays. */
    click_text("PLAYBACK");
    CHECK(!ui_play_is_open() && find("Playback: nothing is recorded", 1), "PLAYBACK: no recordings, said why");
    run(VG_DURATION_TOAST + 600);
    click_text("DISPLAY");
    CHECK(find("Resolution", 0), "DISPLAY: the display page");
    button(BTN_RIGHT);
}

static void test_cameras(void)
{
    click_text("CAMERA");
    run(300);
    CHECK(find("192.168.1.10", 0) && !find("rtsp://", 1) && !find("secret", 1),
          "the camera's address only: no URL, no password");
    CHECK(find("Search settings", 1) && find("No devices yet", 1) && find("Empty", 0),
          "CAMERA: the Channels page, its two panes, channel 4 empty");
    CHECK(find("4.6 / 64 Mbit/s", 0), "the bandwidth: every stream, against the chip's");
    CHECK(!find(LV_SYMBOL_EDIT "  Edit", 0) && disabled(LV_SYMBOL_CLOSE "  Delete") &&
          !disabled(LV_SYMBOL_KEYBOARD "  Title") && !disabled(LV_SYMBOL_TRASH "  Clear"),
          "nothing checked: Clear and Title (every channel); no Edit button (each row's Op has one)");
    shot("cameras");
    /* The header's check box: every channel, then none. */
    lv_obj_t *all = chan_all();
    CHECK(all && !lv_obj_get_child(all, 0), "the header's check box, not checked");
    click_obj(all);
    CHECK(find("4 checked", 0) && all && lv_obj_get_child(all, 0) && !disabled(LV_SYMBOL_CLOSE "  Delete") &&
          !disabled(LV_SYMBOL_KEYBOARD "  Title"), "the header's check box: every channel checked");
    shot("channels_check_all");
    click_obj(all);
    CHECK(!find("4 checked", 0) && all && !lv_obj_get_child(all, 0) && disabled(LV_SYMBOL_CLOSE "  Delete"),
          "... and none again");
    click_chan(0, CH_NUM);
    click_chan(1, CH_NUM);
    click_chan(2, CH_NUM);
    click_chan(3, CH_NUM);
    CHECK(find("4 checked", 0) && all && lv_obj_get_child(all, 0), "every row checked by hand: the header's too");
    click_obj(all);
    CHECK(!find("4 checked", 0) && all && !lv_obj_get_child(all, 0), "unchecked from the header");
    click_chan(0, CH_NUM);
    CHECK(find("1 checked", 0) && !disabled(LV_SYMBOL_CLOSE "  Delete") && !disabled(LV_SYMBOL_KEYBOARD "  Title"),
          "channel 1 checked: Delete, Title");
    /* Its row's edit icon: the add window, filled in ("Edit CAM1"). */
    click_chan_icon(0, CH_OP, OP_EDIT);
    int x, y;
    char sel[32] = "";
    if (dd_near("Protocol")) lv_dropdown_get_selected_str(dd_near("Protocol"), sel, sizeof sel);
    CHECK(find("Edit CAM1", 0) && !strcmp(sel, "RTSP") && !find("Source URL", 1) &&
          !strcmp(lv_textarea_get_text(textarea(0)), "192.168.1.10") &&
          !strcmp(lv_textarea_get_text(textarea(1)), "554") && !strcmp(lv_textarea_get_text(textarea(2)), "admin") &&
          !strcmp(lv_textarea_get_text(textarea(3)), "***") && !strcmp(lv_textarea_get_text(textarea(6)), "/stream1") &&
          ui_popup_is_open(), "edit: the window, filled from the URL, the password as ***");
    char evs[16] = "", sn[16] = "";
    if (dd_near("Events from")) lv_dropdown_get_selected_str(dd_near("Events from"), evs, sizeof evs);
    if (dd_near("Snapshot source")) lv_dropdown_get_selected_str(dd_near("Snapshot source"), sn, sizeof sn);
    CHECK(!strcmp(evs, "Auto") && !strcmp(sn, "Auto") && find("Time sync", 0) && !find("HTTP port", 0) &&
          !find("More settings...", 1), "its clock's switch, where its events (%s) and snapshots (%s) come from", evs, sn);
    int seen = 0;
    lv_obj_t *clk = nth_of_in(lv_layer_top(), &lv_switch_class, 0, &seen);
    CHECK(clk && !lv_obj_has_state(clk, LV_STATE_CHECKED) && lv_obj_has_state(clk, LV_STATE_DISABLED),
          "Time sync: off and grey, RTSP cannot set a clock");
    if (clk) click_obj(clk);
    shot("channel_edit_rtsp");
    lv_obj_t *name = textarea(8);
    lv_textarea_set_text(name, "Front gate");
    g_de_n = 0;
    click_text(SAVE);
    run(400);
    vigil_config_t c;
    config_get(&c);
    CHECK(!strcmp(c.cameras[0].time_sync, "off") && !strcmp(c.cameras[0].events, "auto"),
          "its clock left alone (%s)", c.cameras[0].time_sync);
    CHECK(g_de_n == 1 && g_de_ch == 1 && g_de_keep && !strcmp(c.cameras[0].name, "Front gate") &&
          !strcmp(cam_s(&c.cameras[0].addr), "rtsp://admin:secret@192.168.1.10/stream1") && find("Search settings", 1),
          "name saved, the URL and password kept (%s); the window closes", cam_s(&c.cameras[0].addr));

    /* A change, then back: nothing saved. */
    click_chan_icon(0, CH_OP, OP_EDIT);
    lv_textarea_set_text(textarea(8), "Changed");
    button(BTN_RIGHT);
    run(100);
    config_get(&c);
    CHECK(find("Search settings", 1) && find("Front gate", 0) && !strcmp(c.cameras[0].name, "Front gate"),
          "back on the Channels page, nothing saved");

    /* Title: every channel in one window; a live camera's field opens once
     * the camera has been read, the others greyed; Save writes vigil's name
     * and the camera's own title. */
    click_text(LV_SYMBOL_KEYBOARD "  Title");
    CHECK(ui_popup_is_open() && find("Channel titles", 0) && find("CH01", 0) && find("CH02", 0),
          "Title: every channel in one window");
    lv_obj_t *ta = NULL;
    for (int t = 0; t < 60 && !(ta && !lv_obj_has_state(ta, LV_STATE_DISABLED)); ++t) {
        run_slept(100);
        int seen = 0;
        ta = find_textarea(lv_layer_top(), 0, &seen);
    }
    CHECK(ta && !lv_obj_has_state(ta, LV_STATE_DISABLED) && !strcmp(lv_textarea_get_text(ta), "Front gate"),
          "... channel 1's camera read: editable, vigil's name in it (%s)", ta ? lv_textarea_get_text(ta) : "-");
    {
        int greyed = 0;
        for (int k = 1; k < 8; ++k) {
            int seen = 0;
            lv_obj_t *o = find_textarea(lv_layer_top(), k, &seen);
            const ui_chan_t *st = ui_channel(k);
            if (o && st && st->status != UI_CH_LIVE) greyed += lv_obj_has_state(o, LV_STATE_DISABLED) ? 1 : -100;
        }
        CHECK(greyed > 0, "... offline, off and empty channels greyed (%d)", greyed);
    }
    if (ta) lv_textarea_set_text(ta, "Gate 1");
    shot("channels_title");
    int w0 = g_fcs_writes;
    click_text(LV_SYMBOL_OK "  Save");
    run(100);
    config_get(&c);
    CHECK(!ui_popup_is_open() && !strcmp(c.cameras[0].name, "Gate 1") &&
          !strcmp(cam_s(&c.cameras[0].addr), "rtsp://admin:secret@192.168.1.10/stream1"), "renamed, password kept: %s",
          c.cameras[0].name);
    for (int t = 0; t < 50 && g_fcs_writes == w0; ++t) run_slept(100);
    CHECK(g_fcs_writes == w0 + 1 && (g_fcs_parts & CS_PART_OSD) && !strcmp(g_fcs_last.osd.name, "Gate 1"),
          "... and the camera's own title written (%s)", g_fcs_last.osd.name);
    CHECK(wait_text("Titles written to 1 camera", 5000), "... and said so");
    run(VG_DURATION_TOAST + 600);

    /* Order: channel 1's camera down to 2 and back, its name with it. */
    char b0[64];
    snprintf(b0, sizeof b0, "%s", c.cameras[1].addr.host);
    click_chan_icon(0, CH_ORDER, 1);
    config_get(&c);
    CHECK(!strcmp(c.cameras[1].name, "Gate 1") && !strcmp(c.cameras[0].addr.host, b0) && find("2 checked", 0) == NULL,
          "down: channel 2 has it now (%s, %s)", c.cameras[1].name, c.cameras[0].addr.host);
    shot("channels_order");
    click_chan_icon(1, CH_ORDER, 0);
    config_get(&c);
    CHECK(!strcmp(c.cameras[0].name, "Gate 1") && !strcmp(c.cameras[1].addr.host, b0), "up: back on 1");
    {
        lv_obj_t *r0 = chan_row(0), *col = r0 ? lv_obj_get_child(r0, CH_ORDER) : NULL;
        CHECK(col && lv_obj_has_state(lv_obj_get_child(col, 0), LV_STATE_DISABLED), "channel 1: no up");
    }
    run(VG_DURATION_TOAST);

    /* Reorder: every channel a tile, with its picture or Empty; channel
     * 1 dragged onto the empty 4, then 2 and 3 traded by two clicks;
     * Reset; again, and Apply: the cameras in their new channels, the
     * recordings with them. */
    click_text(LV_SYMBOL_SHUFFLE "  Reorder");
    run(400);
    CHECK(ui_popup_is_open() && find("Reorder channels", 0), "Reorder: the window");
    lv_obj_t *rt[4] = { NULL };
    for (int pos = 0; pos < 4; ++pos) {
        char pre[8];
        snprintf(pre, sizeof pre, "%d  ", pos + 1);
        for (int i = 0; !rt[pos]; ++i) {
            int seen = 0;
            lv_obj_t *l = nth_of_in(lv_layer_top(), &lv_label_class, i, &seen);
            if (!l) break;
            if (!strncmp(lv_label_get_text(l), pre, strlen(pre))) rt[pos] = lv_obj_get_parent(l);
        }
    }
    CHECK(rt[0] && rt[1] && rt[2] && rt[3], "a tile for each of the 4 channels");
    CHECK(find("1  Gate 1", 0) && find("3  CAM 3", 0) && find("4  Empty", 0), "named (the camera's title without a name, as the list), or Empty");
    shot("channels_reorder");
    if (rt[0] && rt[3]) {
        int x0, y0, x2, y2;
        center_of(rt[0], &x0, &y0);
        center_of(rt[3], &x2, &y2);
        move_to(x0, y0);
        ev(EV_KEY, BTN_LEFT, 1);
        ev(EV_SYN, SYN_REPORT, 0);
        run(60);
        move_to((x0 + x2) / 2, (y0 + y2) / 2);
        move_to(x2, y2);
        run(60);
        shot("channels_reorder_drag");
        ev(EV_KEY, BTN_LEFT, 0);
        ev(EV_SYN, SYN_REPORT, 0);
        run(100);
    }
    CHECK(find("4  Gate 1", 0) && find("1  Empty", 0) && find("was 1", 0), "dragged: Gate 1 on 4, the empty one on 1");
    if (rt[1] && rt[2]) {
        click_obj(rt[1]);
        click_obj(rt[2]);
        run(100);
    }
    CHECK(find("2  CAM 3", 0) && find("3  Yard", 0) && find("Apply saves the order", 1),
          "two clicks traded 2 and 3: said to Apply");
    shot("channels_reorder_moved");
    click_text(LV_SYMBOL_REFRESH "  Reset");
    CHECK(find("1  Gate 1", 0) && !find("was 1", 0), "Reset: as it was");
    char cam2[64];
    snprintf(cam2, sizeof cam2, "%s", c.cameras[1].name);
    int ids0[CHANNEL_MAX];
    config_rec_ids(&c, ids0);
    if (rt[0] && rt[3]) {
        click_obj(rt[0]);
        click_obj(rt[3]);
    }
    if (rt[1] && rt[2]) {
        click_obj(rt[1]);
        click_obj(rt[2]);
    }
    click_text(LV_SYMBOL_OK "  Apply");
    run(200);
    config_get(&c);
    int ids1[CHANNEL_MAX];
    config_rec_ids(&c, ids1);
    CHECK(g_ro_calls == 1 && g_ro_n == 4 && g_ro_order[0] == 3 && g_ro_order[3] == 0 && g_ro_order[1] == 2 &&
              g_ro_order[2] == 1,
          "Apply: the whole order at once (%d %d %d %d)", g_ro_order[0], g_ro_order[1], g_ro_order[2], g_ro_order[3]);
    CHECK(!ui_popup_is_open() && !strcmp(c.cameras[3].name, "Gate 1") && !strcmp(c.cameras[2].name, cam2) &&
              !c.cameras[0].addr.protocol[0] && ids1[3] == ids0[0] && ids1[2] == ids0[1],
          "Gate 1 on channel 4, channel 2's camera on 3, 1 empty, their recordings with them (%d: [%s] [%s] [%s] [%s] %s; ids %d %d / %d %d)",
          c.n_cameras, c.cameras[0].name, c.cameras[1].name, c.cameras[2].name, c.cameras[3].name, cam2, ids1[3],
          ids1[2], ids0[0], ids0[1]);
    run(VG_DURATION_TOAST);
    /* And back the same way: the same trades again put them home, the
     * check mark (channel 1's) with Gate 1. */
    click_text(LV_SYMBOL_SHUFFLE "  Reorder");
    run(400);
    lv_obj_t *bt[4] = { NULL };
    for (int pos = 0; pos < 4; ++pos) {
        char pre[8];
        snprintf(pre, sizeof pre, "%d  ", pos + 1);
        for (int i = 0; !bt[pos]; ++i) {
            int seen = 0;
            lv_obj_t *l = nth_of_in(lv_layer_top(), &lv_label_class, i, &seen);
            if (!l) break;
            if (!strncmp(lv_label_get_text(l), pre, strlen(pre))) bt[pos] = lv_obj_get_parent(l);
        }
    }
    if (bt[0] && bt[1] && bt[2] && bt[3]) {
        click_obj(bt[0]);
        click_obj(bt[3]);
        click_obj(bt[1]);
        click_obj(bt[2]);
    }
    click_text(LV_SYMBOL_OK "  Apply");
    run(200);
    config_get(&c);
    g_ro_calls = 0;
    CHECK(!ui_popup_is_open() && !strcmp(c.cameras[0].name, "Gate 1") && !strcmp(c.cameras[1].name, cam2) &&
              find("1 checked", 0),
          "back home, channel 1 still checked");
    run(VG_DURATION_TOAST);

    /* Enable: channel 2 off from its row, on again. */
    {
        lv_obj_t *r1 = chan_row(1), *col = r1 ? lv_obj_get_child(r1, CH_ENABLE) : NULL;
        lv_obj_t *sw = col ? lv_obj_get_child(col, 0) : NULL;
        CHECK(sw && lv_obj_check_type(sw, &lv_switch_class) && lv_obj_has_state(sw, LV_STATE_CHECKED),
              "channel 2's switch, on");
        if (sw) click_obj(sw);
        run(100);
        config_get(&c);
        CHECK(!c.cameras[1].enabled && c.cameras[1].addr.host[0], "off: the camera kept, disabled");
        shot("channels_disabled");
        r1 = chan_row(1);
        col = r1 ? lv_obj_get_child(r1, CH_ENABLE) : NULL;
        sw = col ? lv_obj_get_child(col, 0) : NULL;
        if (sw) click_obj(sw);
        run(100);
        config_get(&c);
        CHECK(c.cameras[1].enabled, "on again");
    }
    run(VG_DURATION_TOAST);

    /* ... and in the edit window. */
    click_chan_icon(0, CH_OP, OP_EDIT);
    {
        int seen = 0;                           /* after Time sync's */
        lv_obj_t *sw = nth_of_in(lv_layer_top(), &lv_switch_class, 1, &seen);
        CHECK(sw && lv_obj_has_state(sw, LV_STATE_CHECKED) && find("Enable", 0), "edit: Enable, on");
        if (sw) click_obj(sw);
        shot("channel_edit_enable");
        click_text(SAVE);
        run(400);
        config_get(&c);
        CHECK(!c.cameras[0].enabled && !strcmp(c.cameras[0].name, "Gate 1") && find("Search settings", 1),
              "saved off, the rest kept");
        click_chan_icon(0, CH_OP, OP_EDIT);
        seen = 0;
        sw = nth_of_in(lv_layer_top(), &lv_switch_class, 1, &seen);
        CHECK(sw && !lv_obj_has_state(sw, LV_STATE_CHECKED), "the window shows it off");
        if (sw) click_obj(sw);
        click_text(SAVE);
        run(400);
        config_get(&c);
        CHECK(c.cameras[0].enabled, "on again from the window");
    }
    run(VG_DURATION_TOAST);

    /* Delete: the cameras of the channels checked, asked first. */
    click_chan(1, CH_NUM);
    CHECK(find("2 checked", 0) && !disabled(LV_SYMBOL_KEYBOARD "  Title"), "two checked: Title still there");
    click_text(LV_SYMBOL_CLOSE "  Delete");
    CHECK(ui_popup_is_open() && find("Delete the cameras of channels 1, 2?", 1), "Delete asks");
    shot("channels_delete");
    click_text("Cancel");
    /* Clear: every camera, asked first. */
    click_text(LV_SYMBOL_TRASH "  Clear");
    CHECK(ui_popup_is_open() && find("Clear every channel? The 3 cameras are removed at once.", 0), "Clear asks");
    shot("channels_clear");
    click_text("Cancel");
    config_get(&c);
    CHECK(c.n_cameras == 3, "nothing deleted (%d)", c.n_cameras);
    click_chan(0, CH_NUM);
    click_chan(1, CH_NUM);

    /* The third channel's delete icon, confirmed. */
    click_chan_icon(2, CH_OP, OP_DEL);
    CHECK(ui_popup_is_open() && find("Delete the camera of channel 3?", 1), "the row's delete asks");
    lv_obj_t *yes = find_in(lv_layer_top(), "Delete", 0);
    CHECK(yes, "Delete button in the question");
    if (yes) {
        center_of(yes, &x, &y);
        click_at(x, y);
    }
    config_get(&c);
    CHECK(c.n_cameras == 2, "camera removed (%d left)", c.n_cameras);
    button(BTN_RIGHT);
}

/* "N.N / 64 Mbps" as kbit/s (the bandwidth label), or -1. */
static int bw_kbps(void)
{
    for (int k = 10; k < 200; ++k) {
        char t[32];
        snprintf(t, sizeof t, "%d.%d / 64 Mbit/s", k / 10, k % 10);
        if (find(t, 0)) return k * 100;
    }
    return -1;
}

/* The bandwidth: averaged (BW_TAU_MS 10 s) and shown every 5 s, not at
 * every refresh: CAM1's main stream goes from 4096 to 8192 kbit/s, the
 * figure stays until 5 s have passed since it was shown, then reads an
 * average between the two, rising towards the new rate 5 s later. */
static void test_channels_bandwidth(void)
{
    quiet();
    click_text("CAMERA");
    uint32_t t0 = g_ms;
    CHECK(bw_kbps() == 4600, "the bandwidth at once (%d)", bw_kbps());
    g_kbps0 = 8192;                             /* 4.6 -> 8.7 Mbps */
    while (g_ms - t0 < 4700) run(100);
    CHECK(bw_kbps() == 4600, "not changed before 5 s (%d at %u ms)", bw_kbps(), g_ms - t0);
    int k1 = -1;
    while (g_ms - t0 < 5600 && (k1 = bw_kbps()) == 4600) run(50);
    uint32_t t1 = g_ms - t0;
    CHECK(t1 >= 4950 && t1 <= 5500 && k1 >= 5800 && k1 <= 6600, "after 5 s: an average, %d at %u ms", k1, t1);
    shot("channels_bandwidth");
    while (g_ms - t0 < t1 + 4700) run(100);
    CHECK(bw_kbps() == k1, "steady for the next 5 s (%d)", bw_kbps());
    int k2 = -1;
    while (g_ms - t0 < t1 + 5600 && (k2 = bw_kbps()) == k1) run(50);
    CHECK(k2 > k1 && k2 >= 6800 && k2 <= 7600, "5 s later, nearer the new rate: %d", k2);
    g_kbps0 = 0;
    button(BTN_RIGHT);
    run(100);
}

/* Microseconds as the Diag window writes them. */
static void ms_text_of(char *out, size_t cap, int us)
{
    if (us < 10000) snprintf(out, cap, "%d.%02d ms", us / 1000, us % 1000 / 10);
    else if (us < 100000) snprintf(out, cap, "%d.%d ms", us / 1000, us % 1000 / 100);
    else snprintf(out, cap, "%d ms", (us + 500) / 1000);
}

/* A channel's Diag: the link to its camera, probed by the model (faked:
 * a probe a second, some lost), its round trips and graph, its bitrate
 * and streams; Close and back both stop the probing. */
static void test_channels_diag(void)
{
    quiet();
    click_text("CAMERA");
    run(5200);                                  /* the bandwidth shown once more */
    click_chan_icon(0, CH_DIAG, 0);
    CHECK(ui_popup_is_open() && g_fd_on == 0 && find_in(lv_layer_top(), "CAM1: link diagnostics", 0),
          "Diag: CAM1's window, probing channel 1");
    run(30000);                                 /* 30 probes, one lost (the 12th) */
    link_ring_t r;
    link_ring_init(&r);
    for (int i = 0; i < 30; ++i) link_ring_add(&r, fd_rtt(i));
    link_sum_t sum;
    link_ring_sum(&r, &sum);
    char t[64];
    ms_text_of(t, sizeof t, sum.avg_us);
    CHECK(sum.lost == 1 && find_in(lv_layer_top(), "192.168.1.10  by ICMP echo", 0) &&
          find_in(lv_layer_top(), t, 0) && find_in(lv_layer_top(), "3.3 %  (1 of 30)", 0),
          "the method, the average (%s) and the loss", t);
    ms_text_of(t, sizeof t, sum.max_us);
    CHECK(find_in(lv_layer_top(), t, 0), "the max (%s)", t);
    CHECK(find_in(lv_layer_top(), "4.6 Mbit/s  (main 4.1, sub 0.5)", 0) &&
          find_in(lv_layer_top(), "Live, H.265 1920x1080 25 fps", 0) && find_in(lv_layer_top(), "not running", 0),
          "its bitrate (the page's average) and its streams");
    shot("channels_diag");
    click_obj(find_in(lv_layer_top(), LV_SYMBOL_CLOSE "  Close", 0));
    run(100);
    CHECK(!ui_popup_is_open() && g_fd_on < 0 && g_fd_stops == 1, "Close: the probing stopped");
    /* Without ICMP: TCP, and why. Back closes it, and stops it too. */
    g_fd_tcp = 1;
    click_chan_icon(1, CH_DIAG, 0);
    run(3000);
    CHECK(ui_popup_is_open() && g_fd_on == 1 && find_in(lv_layer_top(), "192.168.1.11  by TCP connect to port 554", 0) &&
          find_in(lv_layer_top(), "no ICMP socket here", 1), "CAM2 by TCP, and why not ICMP");
    shot("channels_diag_tcp");
    button(BTN_RIGHT);
    run(100);
    CHECK(!ui_popup_is_open() && g_fd_on < 0 && g_fd_stops == 2 && find("Search settings", 1),
          "back: the window closed, the probing stopped, the page stays");
    g_fd_tcp = 0;
    /* An empty channel has no Diag. */
    lv_obj_t *r4 = chan_row(3);
    CHECK(r4 && !lv_obj_get_child(lv_obj_get_child(r4, CH_DIAG), 0), "no Diag on an empty channel");
    button(BTN_RIGHT);
    run(100);
}

/* The model's prober itself, on this machine: TCP to a port of
 * 127.0.0.1 that listens, and to one that refuses (as much an answer). */
static void test_link_ping_local(void)
{
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t al = sizeof a;
    CHECK(ls >= 0 && bind(ls, (struct sockaddr *)&a, sizeof a) == 0 && listen(ls, 8) == 0 &&
          getsockname(ls, (struct sockaddr *)&a, &al) == 0, "a listening port on 127.0.0.1");
    link_ping_allow_icmp(0);
    char err[96] = "";
    CHECK(link_ping_start("127.0.0.1", ntohs(a.sin_port), err, sizeof err) == 0, "start: %s", err);
    ui_diag_t d;
    for (int i = 0; i < 60; ++i) {
        usleep(50000);
        link_ping_get(&d);
        if (d.sent >= 2) break;
    }
    char m[48];
    snprintf(m, sizeof m, "TCP connect to port %d", ntohs(a.sin_port));
    CHECK(d.running && d.sent >= 2 && d.lost == 0 && d.min_us >= 0 && d.n == d.sent && !strcmp(d.method, m) &&
          !strcmp(d.target, "127.0.0.1"), "two probes answered by TCP (%d sent, %d lost, %s)", d.sent, d.lost,
          d.method);
    link_ping_stop();
    link_ping_get(&d);
    CHECK(!d.running, "stopped: nothing more");
    close(ls);                                  /* the port refuses now */
    CHECK(link_ping_start("127.0.0.1", ntohs(a.sin_port), err, sizeof err) == 0, "start again");
    for (int i = 0; i < 40; ++i) {
        usleep(50000);
        link_ping_get(&d);
        if (d.sent >= 1) break;
    }
    CHECK(d.sent >= 1 && d.lost == 0, "a refusal is an answer (%d sent, %d lost)", d.sent, d.lost);
    link_ping_stop();
    CHECK(link_ping_start("", 554, err, sizeof err) < 0 && err[0], "no address: refused (%s)", err);
    link_ping_allow_icmp(1);
}

/* The Channels page's search pane with fake devices and jobs: a search
 * that runs and ends, checking devices, Change IP, a mass change's preview
 * and its apply, auto add, adding one device to a channel. */
static void test_channels_discovery(void)
{
    quiet();
    click_text("CAMERA");
    g_dj_hold = 1;
    /* The protocols asked, a list of check marks: All protocols and the
     * four, all checked; one cleared clears All, All checks them all
     * again, and again clears them; none: no Search. The list stays open
     * while they are picked. */
    lv_obj_t *pd = NULL;
    for (int i = 0; !pd; ++i) {
        lv_obj_t *d = nth_of(&lv_dropdown_class, i);
        if (!d) break;
        if (strstr(lv_dropdown_get_options(d), "All protocols")) pd = d;
    }
    CHECK(pd && !strcmp(lv_dropdown_get_text(pd), "All protocols") &&
              !strcmp(lv_dropdown_get_options(pd), LV_SYMBOL_OK " All protocols\n" LV_SYMBOL_OK " NETIP\n" LV_SYMBOL_OK
                                                   " DHIP (Dahua)\n" LV_SYMBOL_OK " ONVIF\n" LV_SYMBOL_OK
                                                   " SADP (Hikvision)"),
          "protocols: all checked (%s)", pd ? lv_dropdown_get_options(pd) : "-");
    if (pd) {
        dd_pick(pd, 1);
        CHECK(!strcmp(lv_dropdown_get_text(pd), "DHIP, ONVIF, SADP") && lv_dropdown_is_open(pd) &&
                  !strncmp(lv_dropdown_get_options(pd), " ", 1),
              "NETIP cleared: All cleared, the list open (%s)", lv_dropdown_get_text(pd));
        shot("channels_protocols");
        dd_pick(pd, 0);
        CHECK(!strcmp(lv_dropdown_get_text(pd), "All protocols"), "All: all again");
        dd_pick(pd, 0);
        CHECK(!strcmp(lv_dropdown_get_text(pd), "No protocol") && disabled(LV_SYMBOL_REFRESH "  Search"),
              "All again: none, no Search");
        dd_pick(pd, 2);
        dd_pick(pd, 3);
        lv_dropdown_close(pd);
        run(100);
        CHECK(!strcmp(lv_dropdown_get_text(pd), "DHIP, ONVIF") && !disabled(LV_SYMBOL_REFRESH "  Search"),
              "DHIP and ONVIF: Search (%s)", lv_dropdown_get_text(pd));
        click_text(LV_SYMBOL_REFRESH "  Search");
        CHECK(g_scan_protos == (UI_DISC_DHIP | UI_DISC_ONVIF), "searched DHIP and ONVIF (%#x)", g_scan_protos);
        click_text(LV_SYMBOL_STOP "  Stop");
        run(300);
        dd_pick(pd, 0);
        lv_dropdown_close(pd);
        run(100);
        CHECK(!strcmp(lv_dropdown_get_text(pd), "All protocols"), "All again");
    }
    click_text(LV_SYMBOL_REFRESH "  Search");
    CHECK(g_scan_protos == (UI_DISC_NETIP | UI_DISC_DHIP | UI_DISC_ONVIF | UI_DISC_SADP), "searched all (%#x)",
          g_scan_protos);
    run(300);
    CHECK(find("Searching (40%)... 0 found", 1) && find(LV_SYMBOL_STOP "  Stop", 0), "Search: progress, and Stop");
    /* The devices show as they answer, while the search runs. */
    g_dj_devices = 2;
    g_dj.found = 2;
    g_dj.progress = 60;
    run(300);
    CHECK(find("Searching (60%)... 2 found", 1) && find("192.168.1.10", 0) && find("192.168.1.108", 0) &&
          !find("192.168.1.175", 0), "the first two, while it runs");
    shot("channels_searching");
    /* A cell cut with "...": its whole text in a tip while the pointer
     * rests on it, gone when it leaves. */
    lv_obj_t *cut = find("NETIP, DHIP", 1);
    CHECK(cut && tcmp(lv_label_get_text(cut), "NETIP, DHIP, ONVIF, SADP") != 0, "the Protocols cell is cut (%s)",
          cut ? lv_label_get_text(cut) : "-");
    if (cut) {
        int x, y;
        center_of(cut, &x, &y);
        move_to(x, y);
        run(600);
        lv_obj_t *tip = find_in(lv_layer_top(), "NETIP, DHIP, ONVIF, SADP", 0);
        CHECK(tip != NULL, "hovered: the whole text in a tip");
        shot("channels_cut_tip");
        move_to(x, y + UI_PX(200));
        run(600);
        CHECK(!find_in(lv_layer_top(), "NETIP, DHIP, ONVIF, SADP", 0), "left: no tip");
    }
    g_dj_devices = 4;
    g_dj.found = 4;
    run(300);
    {
        /* Two more, in address order (the default): .10, .22, .108, .175. */
        lv_obj_t *r10 = find("192.168.1.10", 0), *r22 = find("192.168.1.22", 0), *r108 = find("192.168.1.108", 0);
        lv_area_t a10, a22, a108;
        if (r10 && r22 && r108) {
            lv_obj_get_coords(r10, &a10);
            lv_obj_get_coords(r22, &a22);
            lv_obj_get_coords(r108, &a108);
        }
        CHECK(r10 && r22 && r108 && a10.y1 < a22.y1 && a22.y1 < a108.y1, "two more, in address order");
    }
    fake_job_end();
    g_dj_hold = 0;
    run(300);
    {
        /* A header clicked sorts by it (the address next), again the other
         * way; the address again: as at first. Port: .108 and .64 have 80. */
        lv_obj_t *ph = find("Port", 0);
        lv_area_t x, y;
        if (ph) click_obj(ph);
        run(100);
        lv_obj_t *a = find("192.168.1.64", 0), *b = find("192.168.1.10", 0);
        if (a && b) lv_obj_get_coords(a, &x), lv_obj_get_coords(b, &y);
        CHECK(find("Port  " LV_SYMBOL_UP, 0) && a && b && x.y1 < y.y1, "by port: 80 first");
        if ((ph = find("Port  " LV_SYMBOL_UP, 0))) click_obj(ph);
        run(100);
        a = find("192.168.1.64", 0);
        b = find("192.168.1.10", 0);
        if (a && b) lv_obj_get_coords(a, &x), lv_obj_get_coords(b, &y);
        CHECK(find("Port  " LV_SYMBOL_DOWN, 0) && a && b && x.y1 > y.y1, "again: the other way");
        if ((ph = find("IP address", 0))) click_obj(ph);
        run(100);
        CHECK(find("IP address  " LV_SYMBOL_UP, 0), "the address again");
    }
    CHECK(find("5 found", 0) && find("192.168.1.108", 0) && find("CH01", 0) && find("New", 0) &&
          find("NETIP, ONVIF", 0), "the devices found, with their protocols and status");
    {
        /* Vendor, model and host name each in its own column; a device
         * without a model (XM's NETIP answer often names none) shows "-". */
        lv_obj_t *dv = find("Dahua", 0), *dm = find("IPC-HFW1230S", 0), *dn = find("Gate", 0);
        lv_area_t av, am, an;
        if (dv && dm && dn) lv_obj_get_coords(dv, &av), lv_obj_get_coords(dm, &am), lv_obj_get_coords(dn, &an);
        CHECK(find("Vendor", 0) && find("Model", 0) && find("Hostname", 0) && dv && dm && dn && av.x2 < am.x1 &&
                  am.x2 < an.x1 && av.y1 == am.y1 && am.y1 == an.y1,
              "vendor, model and host name: three cells of one row");
        /* LVGL cuts a long label's own text with "...": the host name's
         * start is what is left of it. */
        lv_obj_t *nv = find("192.168.1.22", 0), *nr = nv ? lv_obj_get_parent(nv) : NULL;
        const char *nm = nr ? lv_label_get_text(lv_obj_get_child(nr, DEV_MODEL)) : "";
        const char *nh = nr ? lv_label_get_text(lv_obj_get_child(nr, DEV_HOST)) : "";
        CHECK(!strcmp(nm, "-") && !strncmp(nh, "warehouse-nvr", 13), "no model: '%s'; a long host name: '%s'", nm, nh);
        /* The headings whole (LVGL would have cut the label's text), with
         * the sort mark too. */
        lv_obj_t *hh = find("Hostname", 0);
        if (hh) click_obj(hh);
        run(100);
        CHECK(hh && find("Hostname  " LV_SYMBOL_UP, 0) && find("Model", 0), "Hostname sorts, its heading whole");
        if ((hh = find("IP address", 0))) click_obj(hh);
        run(100);
        CHECK(find("IP address  " LV_SYMBOL_UP, 0), "by address again");
    }
    lv_obj_t *dh = find("192.168.1.108", 0);
    int x, y;
    if (!dh) return;
    center_of(dh, &x, &y);
    click_at(x, y);
    run(100);
    CHECK(find("1 checked", 0), "one device checked");
    shot("channels_results");

    /* Show: the devices on a channel, or not, and all again. */
    lv_obj_t *show = dd_near("Show");
    CHECK(show, "Show: a drop-down");
    if (show) {
        lv_dropdown_set_selected(show, 2);
        lv_obj_send_event(show, LV_EVENT_VALUE_CHANGED, NULL);
        run(100);
        CHECK(find("5 found, 1 shown", 0) && find("CH01", 0) && !find("192.168.1.108", 0),
              "Show Added: the device on channel 1 only; the hidden one unchecked");
        shot("channels_show_added");
        lv_dropdown_set_selected(show, 1);
        lv_obj_send_event(show, LV_EVENT_VALUE_CHANGED, NULL);
        run(100);
        CHECK(find("5 found, 4 shown", 0) && !find("CH01", 0) && find("192.168.1.108", 0),
              "Show Not added: the other four");
        click_text("Select all");
        run(100);
        CHECK(find("4 checked", 0), "Select all: the rows shown");
        shot("channels_show_not_added");
        CHECK(find("Select none", 1), "all shown checked: Select none");
        click_text("Select none");
        run(100);
        lv_dropdown_set_selected(show, 0);
        lv_obj_send_event(show, LV_EVENT_VALUE_CHANGED, NULL);
        run(100);
        CHECK(find("5 found", 0) && find("CH01", 0), "Show All");
    }

    /* Preview: a device's picture in a popup, fetched by the model with
     * the credentials Add would use; closing it stops that. */
    lv_textarea_set_text(textarea(1), "pw9");
    lv_obj_t *pv = preview_btn("192.168.1.108");
    CHECK(pv && lv_obj_check_type(pv, &lv_button_class) && find("Play", 0), "a Play column, a button per device");
    click_obj(pv);
    CHECK(ui_popup_is_open() && g_fp_on && !strcmp(g_fp_key, "3c:ef:8c:12:34:56") && !strcmp(g_fp_user, "admin") &&
          !strcmp(g_fp_pass, "pw9") && find_in(lv_layer_top(), "asking for its ONVIF snapshot...", 1),
          "Preview: the device, with the page's credentials (%s %s)", g_fp_key, g_fp_user);
    run(1200);
    char ps[48];
    snprintf(ps, sizeof ps, "ONVIF snapshot, %dx%d shown", g_fp_w, g_fp_w * 9 / 16);
    CHECK(find_in(lv_layer_top(), ps, 1) && g_fp_w == UI_PX(640) && find_in(lv_layer_top(), "As user admin", 1),
          "its pictures, %s", ps);
    {
        /* The picture shown: the popup's image of that size (its icon is the other). */
        int shown = 0;
        lv_obj_t *stack[64];
        int sp = 0;
        stack[sp++] = lv_layer_top();
        while (sp) {
            lv_obj_t *o = stack[--sp];
            if (lv_obj_check_type(o, &lv_image_class) && !lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) {
                const lv_image_dsc_t *d = lv_image_get_src(o);
                if (d && (int)d->header.w == g_fp_w && d->header.cf == LV_COLOR_FORMAT_XRGB8888) shown = 1;
            }
            for (uint32_t i = 0; i < lv_obj_get_child_count(o) && sp < 64; ++i) stack[sp++] = lv_obj_get_child(o, (int32_t)i);
        }
        CHECK(shown, "the picture in the popup");
    }
    shot("channels_preview");
    click_obj(find_in(lv_layer_top(), LV_SYMBOL_CLOSE "  Close", 0));
    run(100);
    CHECK(!ui_popup_is_open() && !g_fp_on && g_fp_stops == 1, "Close: the preview stopped");
    /* A password refused: said, nothing more asked. A click outside closes it. */
    pv = preview_btn("192.168.1.22");
    click_obj(pv);
    run(500);
    CHECK(ui_popup_is_open() && find_in(lv_layer_top(), "No picture: the user or password was refused", 1),
          "a password refused: said");
    shot("channels_preview_refused");
    click_at(W - 4, H - 4);
    run(100);
    CHECK(!ui_popup_is_open() && !g_fp_on && g_fp_stops == 2, "a click outside: closed, stopped");
    lv_textarea_set_text(textarea(1), "");
    dh = find("192.168.1.108", 0);
    if (!dh) return;
    center_of(dh, &x, &y);
    click_at(x, y);
    run(100);

    click_text("Change IP...");
    CHECK(find("Change IP: 192.168.1.108", 0) && textarea(0) &&
          !strcmp(lv_textarea_get_text(textarea(0)), "192.168.1.108"), "Change IP: its form");
    lv_textarea_set_text(textarea(0), "192.168.0.31");
    lv_textarea_set_text(textarea(4), "pw1");
    shot("channels_change_ip");
    click_text(LV_SYMBOL_OK "  Change");
    run(400);
    CHECK(ui_popup_is_open() && find("changed", 0) && !strcmp(g_dj_last_pass, "pw1"), "Change IP: done");
    button(BTN_RIGHT);
    run(100);

    click_text("Select all");
    run(100);
    CHECK(find("5 checked", 0), "Select all");
    click_text("Mass change...");
    lv_textarea_set_text(textarea(0), "192.168.0.20");
    click_text(LV_SYMBOL_EYE_OPEN "  Preview");
    run(400);
    CHECK(find("addresses planned: 5", 0) && find("192.168.0.21", 0) && find("192.168.0.24", 0), "the preview");
    shot("channels_mass_preview");
    click_text(LV_SYMBOL_OK "  Apply");
    run(400);
    CHECK(find("4 changed, 1 failed", 0) && find("not authorized", 1), "applied: one refused");
    button(BTN_RIGHT);
    run(100);

    /* Set password on the 5 checked, in a popup: a confirmation that
     * differs refused; the eye shows it (the confirmation greyed, not
     * needed); over ONVIF as chosen; the results, a channel following. */
    CHECK(!disabled("Set password"), "Set password: on with devices checked");
    click_text("Set password");
    lv_obj_t *pt[4] = { NULL };
    for (int i = 0; i < 4; ++i) {
        int seen = 0;
        pt[i] = find_textarea(lv_layer_top(), i, &seen);
    }
    CHECK(ui_popup_is_open() && find_in(lv_layer_top(), "Set password: 5 devices", 0) && pt[3] &&
              find_in(lv_layer_top(), "Password now", 0),
          "Set password: its popup");
    if (pt[3]) {
        lv_textarea_set_text(pt[0], "N3w-pass");
        lv_textarea_set_text(pt[1], "N3w-pasX");
        click_obj(lv_obj_get_parent(find_in(lv_layer_top(), LV_SYMBOL_OK "  Set password", 0)));
        run(100);
        CHECK(g_pw.calls == 0 && find("differ", 1), "a confirmation that differs: not sent");
        lv_obj_t *eye = find_in(lv_layer_top(), LV_SYMBOL_EYE_OPEN, 0);
        if (eye) click_obj(eye);
        run(50);
        shot("channels_setpw_shown");
        CHECK(!lv_textarea_get_password_mode(pt[0]) && lv_obj_has_state(pt[1], LV_STATE_DISABLED),
              "the eye: the new password shown, the confirmation greyed");
        lv_textarea_set_text(pt[3], "pw-now");
        int seen = 0;
        dd_pick(nth_of_in(lv_layer_top(), &lv_dropdown_class, 0, &seen), 3);
        click_obj(lv_obj_get_parent(find_in(lv_layer_top(), LV_SYMBOL_OK "  Set password", 0)));
        run(400);
        CHECK(g_pw.calls == 1 && g_pw.n == 5 && g_pw.proto == UI_DISC_ONVIF && !strcmp(g_pw.newpw, "N3w-pass") &&
                  !strcmp(g_pw.pass, "pw-now") && !strcmp(g_pw.user, "admin"),
              "sent: 5 devices over ONVIF, the new password, the user and its password now (%d %d %u)", g_pw.calls,
              g_pw.n, g_pw.proto);
        CHECK(find_in(lv_layer_top(), "channel 1 uses it now", 1) && find_in(lv_layer_top(), "5 of 5 set", 0),
              "the results: a channel follows");
        shot("channels_setpw_done");
        click_obj(lv_obj_get_parent(find_in(lv_layer_top(), "Close", 0)));
        run(100);
    }

    click_text("Auto add all");
    CHECK(find("new devices, 2 empty channels", 1), "Auto add: what it will do");
    click_text(LV_SYMBOL_OK "  Add all");
    run(400);
    CHECK(find("cameras added: 2", 0) && find("no empty channel left", 0), "Auto add: the results");
    shot("channels_autoadd");
    button(BTN_RIGHT);
    run(100);

    /* One device to a channel, from its row's menu. */
    click_text("Select none");                  /* none checked again */
    run(100);
    CHECK(disabled("Set password"), "Set password: off with none checked");
    lv_obj_t *add_to = find_nth(lv_screen_active(), LV_SYMBOL_PLUS "  Add to...", 1);
    if (add_to) {
        center_of(add_to, &x, &y);
        click_at(x, y);
    }
    CHECK(ui_popup_is_open() && find_in(lv_layer_top(), "Add to channel 3", 1), "Add to...: the empty channels");
    lv_obj_t *to3 = find_in(lv_layer_top(), "Add to channel 3", 1);
    if (to3) {
        center_of(to3, &x, &y);
        click_at(x, y);
    }
    run(400);
    CHECK(find("added to channel 3", 1), "added: a toast");
    button(BTN_RIGHT);
    g_dj_devices = 0;
}

/* A search that finds more devices than the table shows: Stop keeps what
 * was found; the list scrolls with the wheel and with the keyboard's
 * focus; the channel table too. */
static void test_channels_scroll(void)
{
    quiet();
    click_text("CAMERA");
    g_dj_hold = 1;
    click_text(LV_SYMBOL_REFRESH "  Search");
    g_dj_many = 34;
    g_dj.found = 34;
    run(300);
    click_text(LV_SYMBOL_STOP "  Stop");
    run(300);
    CHECK(!g_dj.running && find(LV_SYMBOL_REFRESH "  Search", 0) && find("34 found", 0), "Stop: 34 kept");
    g_dj_hold = 0;
    lv_obj_t *top = find("10.0.0.10", 0), *last = find("10.0.0.43", 0);
    lv_obj_t *table = top ? lv_obj_get_parent(lv_obj_get_parent(top)) : NULL;
    CHECK(table && lv_obj_get_scroll_bottom(table) > 0, "34 rows: the table scrolls");
    if (!table || !last) return;
    lv_area_t ta, la;
    int x, y;
    center_of(top, &x, &y);
    move_to(x, y);
    shot("channels_scroll_top");
    for (int i = 0; i < 5; ++i) ev(EV_REL, REL_WHEEL, -1);
    ev(EV_SYN, SYN_REPORT, 0);
    run(100);
    CHECK(lv_obj_get_scroll_y(table) > 0, "the wheel scrolls the list under the pointer (%d)",
          (int)lv_obj_get_scroll_y(table));
    shot("channels_scroll_middle");
    for (int i = 0; i < 20; ++i) ev(EV_REL, REL_WHEEL, -1);
    ev(EV_SYN, SYN_REPORT, 0);
    run(100);
    lv_obj_get_coords(table, &ta);
    lv_obj_get_coords(last, &la);
    CHECK(lv_obj_get_scroll_bottom(table) <= 0 && la.y2 <= ta.y2, "... to its end");
    shot("channels_scroll_bottom");
    for (int i = 0; i < 30; ++i) ev(EV_REL, REL_WHEEL, 1);
    ev(EV_SYN, SYN_REPORT, 0);
    run(100);
    CHECK(lv_obj_get_scroll_y(table) == 0, "and back up");

    /* Keys as the keypad gives them to the focused table (gridnav): Down
     * through the rows, the focused one in view. */
    lv_group_focus_obj(table);
    uint32_t k = LV_KEY_DOWN;
    for (int i = 0; i < 20; ++i) lv_obj_send_event(table, LV_EVENT_KEY, &k);
    run(400);
    lv_obj_t *row = NULL;
    for (uint32_t i = 0; i < lv_obj_get_child_count(table); ++i)
        if (lv_obj_has_state(lv_obj_get_child(table, (int32_t)i), LV_STATE_FOCUSED)) row = lv_obj_get_child(table, (int32_t)i);
    lv_area_t ra;
    if (row) lv_obj_get_coords(row, &ra);
    lv_obj_get_coords(table, &ta);
    CHECK(row && lv_obj_get_index(row) == 20 && ra.y1 >= ta.y1 && ra.y2 <= ta.y2 + 1, "row 21 focused, in view (%d: %d..%d in %d..%d)",
          row ? (int)lv_obj_get_index(row) : -1, (int)ra.y1, (int)ra.y2, (int)ta.y1, (int)ta.y2);
    /* Space checks it: the table is updated in place, the focus stays. */
    k = ' ';
    lv_obj_send_event(table, LV_EVENT_KEY, &k);
    run(200);
    CHECK(row && lv_obj_has_state(row, LV_STATE_FOCUSED) && find("1 checked", 0), "checked; still focused");
    shot("channels_scroll_keyboard");
    lv_obj_send_event(table, LV_EVENT_KEY, &k);
    run(200);
    lv_group_focus_obj(NULL);
    g_dj_many = 0;
    button(BTN_RIGHT);
    run(100);
}

/* Manual add: the page per protocol, Test (OK, an authentication
 * error), Save into the first empty channel, and asking before replacing. */
/* The drop-down in the row labelled `label`. */
/* The first dropdown in `o` or under it. */
static lv_obj_t *dd_first(lv_obj_t *o)
{
    if (lv_obj_check_type(o, &lv_dropdown_class)) return o;
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *r = dd_first(lv_obj_get_child(o, (int32_t)i));
        if (r) return r;
    }
    return NULL;
}

/* The dropdown nearest the label `label` in a form: the first in the
 * smallest box holding both (its row). */
static lv_obj_t *dd_row(const char *label)
{
    lv_obj_t *dd = NULL;
    for (lv_obj_t *l = find(label, 0); l && !dd; l = lv_obj_get_parent(l)) dd = dd_first(l);
    return dd;
}

/* The text field nearest the label `label`: the first in the smallest
 * box holding both (a form's row). */
static lv_obj_t *ta_near(const char *label)
{
    lv_obj_t *ta = NULL;
    for (lv_obj_t *l = find(label, 0); l && !ta; l = lv_obj_get_parent(l)) {
        int seen = 0;
        ta = find_textarea(l, 0, &seen);
    }
    return ta;
}

/* The control of class `cls` in the row called `label`, under `root`. */
static lv_obj_t *row_ctl_in(lv_obj_t *root, const char *label, const lv_obj_class_t *cls)
{
    lv_obj_t *o = find_in(root, label, 0), *c = NULL;
    while (o && !(c = first_of(o, cls)) && o != root) o = lv_obj_get_parent(o);
    return c;
}

static lv_obj_t *row_ctl(const char *label, const lv_obj_class_t *cls) { return row_ctl_in(front(), label, cls); }

static lv_obj_t *dd_near(const char *label)
{
    lv_obj_t *dd = NULL;
    for (lv_obj_t *l = find(label, 0); l && !dd; l = lv_obj_get_parent(l))
        for (uint32_t i = 0; i < lv_obj_get_child_count(l) && !dd; ++i)
            if (lv_obj_check_type(lv_obj_get_child(l, (int32_t)i), &lv_dropdown_class)) dd = lv_obj_get_child(l, (int32_t)i);
    return dd;
}

/* A channel picker (ui_chan_pick) by its label: the row of squares, the
 * nearest after the label (the last square says a number). */
static int is_pick(lv_obj_t *o)
{
    uint32_t n = lv_obj_get_child_count(o);
    if (!lv_obj_has_flag(o, UI_FLAG_ARROWS) || !n) return 0;
    lv_obj_t *b = lv_obj_get_child(o, (int32_t)n - 1);
    lv_obj_t *l = lv_obj_check_type(b, &lv_button_class) ? lv_obj_get_child(b, 0) : NULL;
    const char *t = l && lv_obj_check_type(l, &lv_label_class) ? lv_label_get_text(l) : "";
    return *t && strspn(t, "0123456789") == strlen(t);
}

static lv_obj_t *pick_in(lv_obj_t *o)
{
    if (is_pick(o)) return o;
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *r = pick_in(lv_obj_get_child(o, (int32_t)i));
        if (r) return r;
    }
    return NULL;
}

static lv_obj_t *pick_near(const char *label)
{
    lv_obj_t *pk = NULL;
    for (lv_obj_t *l = find(label, 0); l && !pk; l = lv_obj_get_parent(l)) pk = pick_in(l);
    return pk;
}

static int pick_count(lv_obj_t *pk) { return pk ? (int)lv_obj_get_child_count(pk) : 0; }

/* A click on its `sel`th choice (the words first, as a drop-down's). */
static void pick(lv_obj_t *pk, int sel)
{
    if (!pk || sel >= pick_count(pk)) return;
    lv_obj_t *b = lv_obj_get_child(pk, sel);
    lv_obj_scroll_to_view_recursive(b, LV_ANIM_OFF);
    run(50);
    click_obj(b);
    run(100);
}

static void man_proto(int kind)
{
    /* The list's order: XM, Dahua, Hikvision, ONVIF, RTSP, RTMP, RTMPS, HLS. */
    static const int index[] = { [UI_MANUAL_NETIP] = 0, [UI_MANUAL_DAHUA_TCP] = 1, [UI_MANUAL_HIK] = 2,
                                 [UI_MANUAL_ONVIF] = 3, [UI_MANUAL_RTSP] = 4, [UI_MANUAL_HLS] = 7 };
    lv_obj_t *dd = dd_near("Protocol");
    if (!dd) return;
    lv_dropdown_set_selected(dd, (uint32_t)index[kind]);
    lv_obj_send_event(dd, LV_EVENT_VALUE_CHANGED, NULL);
    run(50);
}

static void test_channels_manual(void)
{
    quiet();                                    /* the toasts of the steps before */
    click_text("CAMERA");
    click_chan_icon(2, CH_OP, 1);               /* the + of the empty channel 3 */
    CHECK(find("Add channel 3", 0) && find("Device channel", 0) && !find("Main stream", 0) &&
          textarea(1) && !strcmp(lv_textarea_get_text(textarea(1)), "34567") && !find("More settings...", 1),
          "Manual add: \"Add channel 3\", NETIP, port 34567");
    char sel[32] = "";
    if (dd_near("Channel")) lv_dropdown_get_selected_str(dd_near("Channel"), sel, sizeof sel);
    CHECK(!strcmp(sel, "D03  empty"), "the first empty channel chosen: %s", sel);
    if (dd_near("Snapshot source")) lv_dropdown_get_selected_str(dd_near("Snapshot source"), sel, sizeof sel);
    CHECK(!strcmp(sel, "Recorder") && find("Events from", 0) && !find("HTTP port", 0),
          "NETIP: the recorder's own snapshots (%s)", sel);
    lv_textarea_set_text(textarea(0), "192.168.1.30");
    shot("manual_netip");
    click_text("Test");
    run(400);
    CHECK(find("OK: H.265 1920x1080", 1) && !strcmp(g_dj_manual.host, "192.168.1.30") && g_dj_manual.port == 34567,
          "Test: OK with codec and size");
    shot("manual_test_ok");
    lv_textarea_set_text(textarea(3), "wrong");
    click_text("Test");
    run(400);
    CHECK(find("Authentication error", 1) && find("login refused", 1), "Test: authentication error");
    shot("manual_test_auth");
    lv_textarea_set_text(textarea(3), "pw");    /* an edit: the result no longer applies */
    CHECK(!find("Authentication error", 1), "an edited password: the old result goes");
    click_text("Test");
    run(400);
    CHECK(find("OK: H.265", 1), "tested again");
    lv_textarea_set_text(textarea(3), "wrong");
    man_proto(UI_MANUAL_ONVIF);
    CHECK(!strcmp(lv_textarea_get_text(textarea(1)), "80"), "ONVIF: port 80");
    CHECK(!find("Authentication error", 1) && !find("login refused", 1), "another protocol: the old result goes");
    shot("manual_onvif");
    man_proto(UI_MANUAL_DAHUA_TCP);
    CHECK(!strcmp(lv_textarea_get_text(textarea(1)), "37777") && find("Device channel", 0) && !find("Main stream", 0) &&
          find("Transport", 0),
          "Dahua's own protocol: port 37777, a device channel, its transport");
    shot("manual_dahua_tcp");
    man_proto(UI_MANUAL_RTSP);
    lv_obj_t *tpl = dd_near("Template");
    CHECK(!strcmp(lv_textarea_get_text(textarea(1)), "554") && tpl && !lv_dropdown_get_selected(tpl) &&
          !in_window("Device channel"), "RTSP: port 554, no maker's paths yet");
    for (int i = 0; tpl && ui_rtsp_tpl(i); ++i) {       /* each fills the paths it is known by */
        int ch = 0;
        lv_dropdown_set_selected(tpl, (uint32_t)i + 1);
        lv_obj_send_event(tpl, LV_EVENT_VALUE_CHANGED, NULL);
        CHECK(ui_rtsp_tpl_find(lv_textarea_get_text(textarea(6)), lv_textarea_get_text(textarea(7)), &ch) == i && ch == 1 &&
              lv_dropdown_get_selected(tpl) == (uint32_t)i + 1 && in_window("Device channel") == ui_rtsp_tpl_channels(i),
              "%s: %s, %s", ui_rtsp_tpl(i)->name, lv_textarea_get_text(textarea(6)), lv_textarea_get_text(textarea(7)));
    }
    if (tpl) lv_dropdown_set_selected(tpl, 2);
    if (tpl) lv_obj_send_event(tpl, LV_EVENT_VALUE_CHANGED, NULL);
    lv_textarea_set_text(textarea(5), "3");
    CHECK(!strcmp(lv_textarea_get_text(textarea(6)), "/cam/realmonitor?channel=3&subtype=0") &&
          !strcmp(lv_textarea_get_text(textarea(7)), "/cam/realmonitor?channel=3&subtype=1"), "Dahua, its channel 3: %s",
          lv_textarea_get_text(textarea(6)));
    shot("manual_dahua");
    lv_textarea_set_text(textarea(7), "/other");
    CHECK(tpl && !lv_dropdown_get_selected(tpl) && !in_window("Device channel") &&
          !strcmp(lv_textarea_get_text(textarea(6)), "/cam/realmonitor?channel=3&subtype=0"), "a path typed: Custom");
    lv_textarea_set_text(textarea(5), "");
    man_proto(UI_MANUAL_HIK);
    CHECK(!strcmp(lv_textarea_get_text(textarea(1)), "554") && find("Device channel", 0) && !find("Main stream", 0) &&
          !find("Transport", 0) && find("HTTP port", 0), "Hikvision: RTSP port 554, a device channel, its HTTP port");
    if (dd_near("Snapshot source")) lv_dropdown_get_selected_str(dd_near("Snapshot source"), sel, sizeof sel);
    CHECK(!strcmp(sel, "Auto"), "... the camera's own snapshots first (%s)", sel);
    lv_textarea_set_text(ta_near("HTTP port"), "8000");
    shot("manual_hikvision");
    man_proto(UI_MANUAL_HLS);
    CHECK(!in_window("Events from") && !in_window("Snapshot source") && !in_window("Time sync") && !in_window("HTTP port"),
          "an HLS stream: no camera to ask");
    man_proto(UI_MANUAL_RTSP);
    lv_dropdown_set_selected(dd_near("Events from"), 2);
    CHECK(find("Main stream", 0) && !find("Device channel", 0), "RTSP: the paths, no channel");
    int seen = 0;
    lv_obj_t *clk = nth_of_in(lv_layer_top(), &lv_switch_class, 0, &seen);
    CHECK(clk && lv_obj_has_state(clk, LV_STATE_DISABLED) && !lv_obj_has_state(clk, LV_STATE_CHECKED), "RTSP: no clock to set");
    man_proto(UI_MANUAL_ONVIF);
    CHECK(clk && !lv_obj_has_state(clk, LV_STATE_DISABLED) && lv_obj_has_state(clk, LV_STATE_CHECKED), "ONVIF: on again");
    man_proto(UI_MANUAL_RTSP);
    lv_textarea_set_text(textarea(3), "pw");
    lv_textarea_set_text(textarea(6), "/live/main");
    lv_textarea_set_text(textarea(7), "/live/sub");
    shot("manual_rtsp");
    click_text(LV_SYMBOL_SAVE "  Save");
    run(400);
    CHECK(g_dj_manual_ch == 3 && !g_dj_manual_replace && g_dj_manual.kind == UI_MANUAL_RTSP &&
          !strcmp(g_dj_manual.main_path, "/live/main") && !strcmp(g_dj_manual.sub_path, "/live/sub") &&
          !strcmp(g_dj_manual.events, "onvif") && !strcmp(g_dj_manual.snapshot, "auto") && !g_dj_manual.http_port &&
          !g_dj_manual.time_sync && !ui_popup_is_open() && find("Search settings", 1), "Save: channel 3, the paths, its clock left alone; the window closes");
    click_chan_icon(3, CH_OP, 1);
    lv_obj_t *dd = dd_near("Channel");
    if (dd) {
        lv_dropdown_set_selected(dd, 0);
        lv_obj_send_event(dd, LV_EVENT_VALUE_CHANGED, NULL);
    }
    CHECK(find("Add channel 1", 0), "the title follows the channel chosen");
    lv_textarea_set_text(textarea(0), "192.168.1.31");
    click_text(LV_SYMBOL_SAVE "  Save");
    CHECK(ui_popup_is_open() && find("Channel 1 has a camera. Replace it?", 1), "an occupied channel: asked");
    shot("manual_replace");
    lv_obj_t *yes = find_in(lv_layer_top(), LV_SYMBOL_SAVE "  Replace", 0);
    int x, y;
    if (yes) {
        center_of(yes, &x, &y);
        click_at(x, y);
    }
    run(400);
    CHECK(g_dj_manual_ch == 1 && g_dj_manual_replace && g_dj_manual.time_sync && !ui_popup_is_open(),
          "replaced after asking");
    button(BTN_RIGHT);
}

static void test_system(void)
{
    run(VG_DURATION_TOAST);
    click_text("OPERATION");
    run(100);
    /* Status first: every tile's figures from the model's samples. */
    CHECK(find("58 C", 0) && find("Load 23 %", 0) && find("73 %", 0) && find("61 / 84 MB", 0) &&
              find("Heap free 42 / 160 MB", 0) && find("3 / 4", 0) && find("1 / 2", 0),
          "Status: CPU, memory, decoders, shares");
    CHECK(find("eth0", 0) && find(LV_SYMBOL_DOWN " 18.4 Mbit/s", 0) && find(LV_SYMBOL_UP " 1.2 Mbit/s", 0),
          "Status: eth0 in and out");
    lv_obj_t *pool = find("Pool 911.0 GB of 996.0 GB", 0), *usb = find("14.2 GB of 15.4 GB used", 0);
    CHECK(pool && usb && find("SMART good, 38 C", 0), "Status: the pool's own figures, the stick's room, SMART");
    CHECK(pool && lv_color_eq(lv_obj_get_style_text_color(pool, 0), UI_C(TEXT)),
          "a pool is full by design: never amber");
    CHECK(usb && lv_color_eq(lv_obj_get_style_text_color(usb, 0), UI_C(WARN)), "a stick 92 %% full: amber");
    CHECK(find("12 d 04 h back", 0) && find("recording, 2.0 Mbit/s", 0) && find("waiting for disk, 0 kbit/s", 0) &&
              find("Writing 2.0 Mbit/s   Images 734 MB of 18 GB", 0),
          "Status: record depth and state per target, the event images' share");
    CHECK(find("Not mounted: archive", 0) && find("backup: 76 % full", 0) &&
              find("3 d 04:05", 0) && find("vigild running 1 d 02:00", 0),
          "Status: the shares, uptime");
    CHECK(find("P2P: 1 / 2 connected", 0), "Status: the P2P networks connected of those set");
    CHECK(find("Detection engine: 37 % used", 0), "Status: the recorder's detection engine, under Decoders");
    shot("operation_status");
    /* Refreshed every 2 s; a kernel without a sensor says so. */
    g_fstat_nosensor = 1;
    run(UI_STAT_MS + 200);
    CHECK(find("No sensor", 0) && !find("58 C", 0) && find("Load 23 %", 0), "no temperature sensor");
    g_fstat_nosensor = 0;
    /* A tile per interface: three in a row of their own, eight in two. */
    g_fstat_ifs = 3;
    run(UI_STAT_MS + 200);
    lv_obj_t *e0 = find("eth0", 0), *e1 = find("tun0", 0), *e2 = find("wlan0", 0);
    lv_area_t a0, a1, a2, sys;
    CHECK(e0 && e1 && e2, "Status: a tile for each of three interfaces");
    if (e0 && e1 && e2) {
        lv_obj_get_coords(e0, &a0);
        lv_obj_get_coords(e1, &a1);
        lv_obj_get_coords(e2, &a2);
        CHECK(a0.y1 == a1.y1 && a1.y1 == a2.y1 && a0.x2 < a1.x1 && a1.x2 < a2.x1, "... side by side");
    }
    shot("operation_status_ifs");
    g_fstat_ifs = 8;
    run(UI_STAT_MS + 200);
    CHECK(find("wg0", 0) && find("eth0", 0), "Status: eight interfaces");
    lv_obj_t *up = find("vigild running 1 d 02:00", 0);
    if (up) lv_obj_get_coords(up, &sys);
    CHECK(up && sys.y2 < lv_display_get_vertical_resolution(NULL), "... and all the tiles on the screen");
    shot("operation_status_8");
    g_fstat_ifs = 1;
    run(UI_STAT_MS + 200);
    CHECK(find("eth0", 0) && !find("tun0", 0), "Status: one again, its tile beside the disks");
    CHECK(!find("Information", 0), "Operation has no Information entry");
    button(BTN_RIGHT);
    button(BTN_RIGHT);
    CHECK(!ui_page_top(), "back on the live view");
}

static void click_obj(lv_obj_t *o);

/* The button whose label is `text` (after its symbol). */
static lv_obj_t *btn_in(lv_obj_t *o, const char *text)
{
    if (lv_obj_check_type(o, &lv_button_class) && visible(o) && lv_obj_get_child_count(o)) {
        lv_obj_t *l = lv_obj_get_child(o, 0);
        if (lv_obj_check_type(l, &lv_label_class)) {
            const char *t = lv_label_get_text(l);
            size_t a = strlen(t), b = strlen(text);
            if (a >= b && !strcmp(t + a - b, text) && (a == b || t[a - b - 1] == ' ')) return o;
            const char *w = g_lang_opt && (unsigned char)*t == 0xef ? t + 3 + strspn(t + 3, " ") : t;
            if (g_lang_opt && !tcmp(w, text)) return o;
        }
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *r = btn_in(lv_obj_get_child(o, (int32_t)i), text);
        if (r) return r;
    }
    return NULL;
}

static lv_obj_t *btn(const char *text)
{
    lv_obj_t *b = btn_in(lv_layer_top(), text);
    return b ? b : btn_in(front(), text);
}

/* btn's, where a local hides it. */
static lv_obj_t *find_btn_text(const char *text) { return btn(text); }

static void click_btn(const char *text)
{
    lv_obj_t *b = btn(text);
    CHECK(b, "no button '%s'", text);
    if (b) click_obj(b);
}

/* Operation's Export, Import and Factory reset: export onto the stick
 * with a password, an import checked (a wrong password first) and applied,
 * the resets each behind its typed word. */
static void test_backup_pages(void)
{
    run(VG_DURATION_TOAST);
    move_to(W / 2, H - 1);
    run(300);
    click_text("Main menu");
    click_text("OPERATION");
    click_text("Export");
    lv_obj_t *dd = nth_of(&lv_dropdown_class, 0);
    CHECK(find("Export the configuration", 0) && dd &&
              !strcmp(lv_dropdown_get_options(dd), "/mnt/sda1  (sda1  exfat  14.2 GB free  SanDisk Ultra)"),
          "Configuration: Export, the stick offered");
    shot("config_export");
    lv_textarea_set_text(textarea(0), "export-pw");
    lv_textarea_set_text(textarea(1), "export-pX");
    click_btn("Export now");
    run(100);
    CHECK(!g_fc_dir[0] && find("The two passwords differ", 1), "two passwords that differ: refused");
    run(VG_DURATION_TOAST);
    lv_textarea_set_text(textarea(1), "export-pw");
    click_btn("Export now");
    run(600);
    CHECK(!strcmp(g_fc_dir, "/mnt/sda1") && !strcmp(g_fc_pw, "export-pw") &&
              find("Saved as /mnt/sda1/vigil-config-nvr-hall-20261126-1432.tar", 1),
          "exported with its password");
    CHECK(!strcmp(lv_textarea_get_text(textarea(0)), ""), "the password fields emptied");
    run(VG_DURATION_TOAST);

    click_text("Import");
    dd = nth_of(&lv_dropdown_class, 0);
    CHECK(find("Import a configuration", 0) && dd &&
              !strncmp(lv_dropdown_get_options(dd), "/mnt/sda1/vigil-config-nvr-hall-20261126-1432.tar\n", 50),
          "Import: the newest export offered");
    lv_textarea_set_text(textarea(0), "wrong");
    click_btn("Check");
    run(600);
    CHECK(find("wrong password for this export", 1) && btn("Import now") &&
              lv_obj_has_state(btn("Import now"), LV_STATE_DISABLED),
          "a wrong password: said, Import stays off");
    lv_textarea_set_text(textarea(0), "export-pw");
    click_btn("Check");
    run(600);
    CHECK(find("What changes", 0) && find("Cameras: 4 (now 3)", 1) && find("it can only be reached there", 1),
          "checked: the summary, the address warning");
    run(VG_DURATION_TOAST);
    shot("config_import");
    click_btn("Import now");
    CHECK(find("Replace this recorder's settings", 1), "asked first");
    click_text("Import");                       /* the question's button, on the top layer */
    run(600);
    CHECK(g_fc_applied == 1 && find("Reboot now?", 1), "imported; a reboot offered for the network");
    click_text("Cancel");
    run(VG_DURATION_TOAST);

    click_text("Factory reset");
    CHECK(find("never touched", 1) && find("vigil's settings", 0) && find("The whole firmware", 0),
          "Factory reset: two levels, the recordings stay");
    lv_obj_t *go_v = btn("Reset vigil's settings");
    CHECK(go_v && !lv_obj_has_state(go_v, LV_STATE_DISABLED) && !textarea(0), "a red button, no word to type");
    lv_obj_t *net = nth_of(&lv_switch_class, 0);
    lv_obj_add_state(net, LV_STATE_CHECKED);
    lv_obj_send_event(net, LV_EVENT_VALUE_CHANGED, NULL);
    run(50);
    CHECK(find("may no longer be where it is now", 1), "the network's warning shown");
    click_btn("Reset vigil's settings");
    run(100);
    CHECK(find("Reset vigil's settings and the network?", 1) && g_fc_reset < 0,
          "asked first, saying what is lost; nothing reset yet");
    shot("config_reset");
    lv_obj_t *no = btn_in(lv_layer_top(), "Cancel");
    CHECK(no && lv_obj_has_state(no, LV_STATE_FOCUSED), "Cancel has the focus: Enter right away resets nothing");
    if (no) click_obj(no);
    run(300);
    CHECK(g_fc_reset < 0 && !ui_popup_is_open(), "Cancel: nothing reset");
    click_btn("Reset vigil's settings");
    run(100);
    click_btn("Reset");
    run(600);
    CHECK(g_fc_reset == 0 && g_fc_reset_net == 1 && find("the image's again", 1), "vigil's settings reset");
    run(VG_DURATION_TOAST);
    click_btn("Reset the firmware");
    run(100);
    CHECK(find("Reset the whole firmware?", 1), "the firmware's reset asked first");
    click_btn("Reset the firmware");            /* the question's red button, on the top layer */
    run(600);
    CHECK(g_fc_reset == 1, "the firmware's reset asked for");
    run(VG_DURATION_TOAST);
    button(BTN_RIGHT);
    button(BTN_RIGHT);
    run(300);
    CHECK(!ui_page_top(), "back on the live view");

    /* Listed on another screen (Operation, with the firmware upgrade), a
     * sub-page checks the permissions itself. */
    schema_errors_t se = { 0 };
    static const char on[] = "{\"login\":true}", off[] = "{\"login\":false}";
    CHECK(config_put_json("ui", on, strlen(on), &se) == CONFIG_OK, "login on");
    ui_app_refresh();
    run(300);
    static const ui_set_item_t rows[] = {
        { "Import", &ui_icon_nav_disks, ui_cfg_import_open, NULL, NULL, NULL, ui_cfg_import_close },
    };
    ui_settings_open("Operation", rows, 1, 0);
    run(100);
    CHECK(find("Needs the system and users permissions", 0) && !find("Import a configuration", 0),
          "nobody logged in: the sub-page says what it needs");
    click_btn("Log in");
    CHECK(ui_popup_is_open() && find("Wrong user or password", 1) == NULL, "and offers the login");
    button(BTN_RIGHT);
    button(BTN_RIGHT);
    run(300);
    CHECK(config_put_json("ui", off, strlen(off), &se) == CONFIG_OK, "login off");
    ui_app_refresh();
    run(300);
    CHECK(!ui_page_top(), "back on the live view");
}

static lv_obj_t *dd_in(lv_obj_t *o, const char *option)
{
    if (lv_obj_check_type(o, &lv_dropdown_class) && tstr(lv_dropdown_get_options(o), option)) return o;
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *r = dd_in(lv_obj_get_child(o, (int32_t)i), option);
        if (r) return r;
    }
    return NULL;
}

static void click_obj(lv_obj_t *o);

static void click_found(lv_obj_t *o, const char *what)
{
    CHECK(o, "no %s on screen", what);
    if (o) click_obj(o);
}

/* Operation > Upgrade through its states; `pre` names the shots
 * ("upgrade" for the tests, "operation-upgrade" for people). */
static void upgrade_walk(const char *pre)
{
    char name[64];
#define SHOT(s) (snprintf(name, sizeof name, "%s%s", pre, s), shot(name))
    fw_reset();
    click_text("Upgrade");
    run(300);
    CHECK(find("nightly-20261127-11d097c, lite", 0) && find("26.12.27", 0) && find("(a7c83da)", 0) && find("openipc.ssr621q-nor-lite-split.tgz", 0) &&
          find("for ssc335", 0) && find("Check online", 1), "Upgrade: what runs, the archives, the check");
    SHOT("");
    click_text("Check online");
    run(1300);
    CHECK(find("a newer build is out", 1) && dd_in(lv_screen_active(), "Nightly: nightly-20261128-aaaaaaa"),
          "online: the builds on offer");
    SHOT("-online");
    /* From the disk: asked, naming both builds. */
    click_found(find_nth(lv_screen_active(), LV_SYMBOL_DOWNLOAD "  Upgrade...", 1), "the archive's Upgrade");
    run(300);
    CHECK(g_fw_src == UI_FW_SRC_FILE && !strcmp(g_fw_what, "/mnt/sda1/openipc.ssr621q-nor-lite-split.tgz") &&
          !g_fw_wipe, "started from the disk, settings kept (%d %s)", g_fw_src, g_fw_what);
    CHECK(ui_popup_is_open() && find("Upgrade the firmware?", 0) &&
          find("nightly-20261127-11d097c (master+11d097c, 2026-11-27)", 0) &&
          find("nightly-20261128-aaaaaaa (master+aaaaaaa, 2026-11-28)", 0), "the question names from and to");
    SHOT("-confirm");
    click_found(find_in(lv_layer_top(), "Cancel", 0), "the question's Cancel");
    run(1300);
    CHECK(!ui_popup_is_open() && g_fw.state == UI_FW_IDLE && !g_fw_confirmed, "Cancel: nothing done");
    /* Online, the settings reset: asked in red, then the upgrade's screen. */
    lv_obj_t *dd = dd_in(lv_screen_active(), "Reset to the factory defaults");
    if (dd) {
        lv_dropdown_set_selected(dd, 1);
        lv_obj_send_event(dd, LV_EVENT_VALUE_CHANGED, NULL);
    }
    run(300);
    CHECK(find("Every camera, user, password and setting is erased", 1), "the reset is spelt out");
    click_found(find_nth(lv_screen_active(), LV_SYMBOL_DOWNLOAD "  Upgrade...", 0), "the online Upgrade");
    run(300);
    CHECK(g_fw_src == UI_FW_SRC_ONLINE && !strcmp(g_fw_what, "nightly") && g_fw_wipe && find("RESET", 1),
          "online, nightly, reset (%d %s %d)", g_fw_src, g_fw_what, g_fw_wipe);
    SHOT("-confirm-reset");
    click_found(find_in(lv_layer_top(), LV_SYMBOL_DOWNLOAD "  Reset and upgrade", 0), "Reset and upgrade");
    run(600);
    CHECK(g_fw_confirmed && ui_fwup_blocking() && find("Do not power off", 1) && find("Write it to the flash", 1),
          "confirmed: the upgrade's screen over everything");
    SHOT("-flashing");
    button(BTN_RIGHT);
    ui_app_key(LV_KEY_ESC, 0);
    run(300);
    CHECK(ui_fwup_blocking() && ui_page_top(), "no way out of it");
    /* sysupgrade refused: back on the page, saying why. */
    g_fw.state = UI_FW_FAILED;
    snprintf(g_fw.msg, sizeof g_fw.msg, "Wrong checksum! Nothing was written.");
    run(1300);
    CHECK(!ui_fwup_blocking() && find("The upgrade did not happen", 1) && find("Wrong checksum!", 1),
          "a refusal, in sysupgrade's words");
    SHOT("-failed");
    click_text(LV_SYMBOL_OK "  OK");
    run(300);
    /* A download under way, cancelled. */
    g_fw.state = UI_FW_DOWNLOADING;
    g_fw.source = UI_FW_SRC_ONLINE;
    snprintf(g_fw.what, sizeof g_fw.what, "nightly");
    snprintf(g_fw.stage, sizeof g_fw.stage, "downloading nightly-20261128-aaaaaaa");
    g_fw.bytes = 2202009;
    g_fw.total = 5804947;
    g_fw.percent = 15;
    run(1300);
    CHECK(find("downloading nightly-20261128-aaaaaaa:", 1) && !ui_fwup_blocking(), "a download: on the page");
    SHOT("-download");
    click_text(LV_SYMBOL_CLOSE "  Cancel");
    run(1300);
    CHECK(g_fw.state == UI_FW_IDLE, "cancelled and forgotten");
    /* After the reboot. */
    g_fw.state = UI_FW_DONE;
    snprintf(g_fw.msg, sizeof g_fw.msg, "upgraded from nightly-20261126-2c494ee to nightly-20261127-11d097c");
    run(1300);
    CHECK(find("Upgraded", 1) && find("upgraded from nightly-20261126-2c494ee", 1), "done");
    SHOT("-done");
    click_text(LV_SYMBOL_OK "  OK");
    /* A board the index does not list. */
    memset(&g_fw_on, 0, sizeof g_fw_on);
    g_fw_on.checked = (long long)fake_now() + 60;
    g_fw_on.ok = 1;
    snprintf(g_fw_on.platform, sizeof g_fw_on.platform, "ssr621q_lite");
    run(1300);
    CHECK(find("no builds for ssr621q_lite yet", 1), "not in the index: said so");
    SHOT("-not-listed");
    fw_reset();
#undef SHOT
}

static void test_upgrade(void)
{
    run(VG_DURATION_TOAST);
    move_to(W / 2, H - 1);
    run(300);
    click_text("Main menu");
    click_text("OPERATION");
    upgrade_walk("upgrade");
    button(BTN_RIGHT);
    button(BTN_RIGHT);
    CHECK(!ui_page_top(), "back on the live view");
    /* Started from the API, refused while the user watches the live view:
     * the upgrade's screen, then a word about how it ended. */
    g_fw.state = UI_FW_FLASHING;
    g_fw.percent = 58;
    run(600);
    CHECK(ui_fwup_blocking(), "the upgrade's screen over the live view");
    g_fw.state = UI_FW_FAILED;
    snprintf(g_fw.msg, sizeof g_fw.msg, "/tmp/firmware.bin.ssr621q runs past the end of its squashfs (0x7b0000): not "
             "a firmware.bin as the build packs it. Nothing was written.");
    run(600);
    CHECK(!ui_fwup_blocking() && ui_popup_is_open() && find("The firmware upgrade did not happen", 1) &&
          find("runs past the end of its squashfs", 1), "how it ended, said on the live view");
    shot("upgrade-announce");
    click_found(find_in(lv_layer_top(), "Details", 0), "Details");
    run(600);
    CHECK(ui_page_top() && find("From a USB stick or disk", 0), "Details: Operation, Upgrade");
    button(BTN_RIGHT);
    fw_reset();
    run(300);
    CHECK(!ui_page_top() && !ui_popup_is_open(), "back on the live view");
}

/* Two cameras whose URLs differ only in the password redact the same way;
 * saving one must not give it (or the other) the other's password. */
static void test_same_redacted_urls(void)
{
    static const char cams[] = "[{\"url\":\"rtsp://admin:one@192.168.1.20/s\",\"name\":\"A\"},"
                               "{\"url\":\"rtsp://admin:two@192.168.1.20/s\",\"name\":\"B\"}]";
    schema_errors_t se = { 0 };
    CHECK(config_put_json("cameras", cams, strlen(cams), &se) == CONFIG_OK, "two cameras");
    run(300);
    move_to(W / 2, H - 1);
    run(300);
    click_text("Main menu");
    click_text("CAMERA");
    click_chan_icon(1, CH_OP, OP_EDIT);
    lv_textarea_set_text(textarea(8), "B2");
    click_text(SAVE);
    run(400);
    vigil_config_t c;
    config_get(&c);
    CHECK(!strcmp(cam_s(&c.cameras[0].addr), "rtsp://admin:one@192.168.1.20/s") &&
          !strcmp(cam_s(&c.cameras[1].addr), "rtsp://admin:two@192.168.1.20/s") && !strcmp(c.cameras[1].name, "B2"),
          "each camera keeps its own password: %s, %s", cam_s(&c.cameras[0].addr), cam_s(&c.cameras[1].addr));
    /* A field the URL comes from changed, the password left "***": its
     * own stored password in the new URL, not the other camera's. */
    click_chan_icon(1, CH_OP, OP_EDIT);
    lv_textarea_set_text(textarea(6), "/s2");
    click_text(SAVE);
    run(400);
    config_get(&c);
    CHECK(!g_de_keep && g_de_manual.stored == 2 && !strcmp(g_de_manual.pass, "***") &&
          !strcmp(cam_s(&c.cameras[1].addr), "rtsp://admin:two@192.168.1.20:554/s2") &&
          !strcmp(cam_s(&c.cameras[0].addr), "rtsp://admin:one@192.168.1.20/s"), "a new path, its own password: %s",
          cam_s(&c.cameras[1].addr));

    /* Changed through the API while the window is open: refused, nothing
     * of the API's change lost, back to the (current) list. */
    run(VG_DURATION_TOAST + 500);               /* the last toast gone */
    click_chan_icon(1, CH_OP, OP_EDIT);
    lv_textarea_set_text(textarea(8), "B3");
    static const char cams2[] = "[{\"url\":\"rtsp://admin:two@192.168.1.20/s\",\"name\":\"B\"}]";
    CHECK(config_put_json("cameras", cams2, strlen(cams2), &se) == CONFIG_OK, "API change");
    click_text(SAVE);
    wait_text("changed elsewhere", 3000);
    config_get(&c);
    CHECK(c.n_cameras == 1 && !strcmp(c.cameras[0].name, "B"), "stale edit not saved");
    CHECK(find("changed elsewhere", 1) && find("Search settings", 1), "toast, back on Channels");
    button(BTN_RIGHT);                          /* to the menu */
}

/* Editing a camera in the add window: a NETIP camera filled in, Test with
 * the password untouched, a new name saved with the address and every
 * other setting kept, a new address refused until the password is typed
 * again (then its ONVIF device service follows, being on its host); a
 * Dahua one; one whose older sub_url was elsewhere (dropped when it was
 * read); its sub-stream as the main one; a local input.
 * The cameras are put as older URLs (the API's deprecated keys). */
static void cam_get(int ch, const char *key, char *buf, size_t cap)
{
    int sec = -1;
    const ui_model_t *m = ui_model();
    for (int s = 0; s < m->n_sections; ++s)
        if (!strcmp(m->sections[s].key, "cameras")) sec = s;
    buf[0] = 0;
    for (int f = 0; sec >= 0 && f < m->sections[sec].n_fields; ++f)
        if (!strcmp(m->sections[sec].fields[f].key, key)) m->get_value(sec, ch, f, buf, cap);
}

static void test_channel_edit(void)
{
    static const char cams[] =
        "[{\"url\":\"netip://admin:nsecret@192.168.1.30:34567/?ch=1&stream=main\",\"name\":\"Gate\","
        "\"enabled\":false,\"events\":\"onvif\",\"onvif_url\":\"http://192.168.1.30:8899/onvif/device_service\","
        "\"audio\":\"off\",\"ptz\":\"off\",\"talk\":\"off\",\"metadata\":\"on\",\"record_sub\":\"on\"},"
        "{\"url\":\"rtsp://op:dsecret@192.168.1.31:554/cam/realmonitor?channel=2&subtype=0\","
        "\"sub_url\":\"rtsp://op:dsecret@192.168.1.31:554/cam/realmonitor?channel=2&subtype=1\",\"name\":\"Yard\"},"
        "{\"url\":\"rtsp://admin:m1@192.168.1.40/main\",\"sub_url\":\"rtsp://admin:s1@192.168.1.41/sub\","
        "\"name\":\"Odd\"},"
        "{\"url\":\"netip://admin:x@192.168.1.50/?ch=0&stream=extra\",\"name\":\"Low\"}]";
    quiet();                                    /* the toasts of the steps before */
    schema_errors_t se = { 0 };
    CHECK(config_put_json("cameras", cams, strlen(cams), &se) == CONFIG_OK, "four cameras: %s",
          se.n ? se.e[0].msg : "");
    run(300);
    click_text("CAMERA");
    run(100);

    /* NETIP */
    click_chan_icon(0, CH_OP, OP_EDIT);
    char sel[48] = "";
    if (dd_near("Protocol")) lv_dropdown_get_selected_str(dd_near("Protocol"), sel, sizeof sel);
    CHECK(find("Edit CAM1", 0) && !strcmp(sel, "XM (NETIP)") &&
          !strcmp(lv_textarea_get_text(textarea(0)), "192.168.1.30") &&
          !strcmp(lv_textarea_get_text(textarea(1)), "34567") && !strcmp(lv_textarea_get_text(textarea(2)), "admin") &&
          !strcmp(lv_textarea_get_text(textarea(3)), "***") && !strcmp(lv_textarea_get_text(textarea(5)), "2") &&
          !strcmp(lv_textarea_get_text(textarea(8)), "Gate") && !find("Main stream", 0),
          "NETIP: protocol, address, port, user, *** password, device channel 2, name");
    shot("channel_edit_netip");
    click_text("Test");
    run(400);
    CHECK(find("OK: H.265", 1) && g_dj_manual.stored == 1 && !strcmp(g_dj_manual.pass, "***") &&
          !strcmp(g_dj_manual.host, "192.168.1.30"), "Test, the password untouched: the stored one (channel %d)",
          g_dj_manual.stored);
    lv_textarea_set_text(textarea(8), "Gate 2");
    click_text(SAVE);
    run(400);
    vigil_config_t c;
    config_get(&c);
    const config_camera_t *k = &c.cameras[0];
    CHECK(g_de_keep && !strcmp(cam_s(&k->addr), "netip://admin:nsecret@192.168.1.30:34567/?ch=1&stream=main") &&
          !strcmp(k->name, "Gate 2") && !k->enabled && !strcmp(k->events, "onvif") &&
          !strcmp(onvif_s(&k->addr), "http://192.168.1.30:8899/onvif/device_service") && !strcmp(k->audio, "off") &&
          !strcmp(k->ptz, "off") && !strcmp(k->talk, "off") && !strcmp(k->metadata, "on") &&
          !strcmp(k->record_sub, "auto") && find("Search settings", 1),
          "renamed; the URL, password and every other setting kept (%s)", cam_s(&k->addr));
    run(VG_DURATION_TOAST);

    /* Another address, the password left "***": the channel's camera
     * edited keeps its stored password there (Test and Save), ONVIF
     * following; a password typed replaces it. */
    click_chan_icon(0, CH_OP, OP_EDIT);
    lv_textarea_set_text(textarea(0), "192.168.1.32");
    shot("channel_edit_moved");
    click_text("Test");
    run(400);
    CHECK(find("OK: H.265", 1) && g_dj_manual.stored == 1 && !strcmp(g_dj_manual.pass, "***") &&
          !strcmp(g_dj_manual.host, "192.168.1.32"), "Test at the new address, the stored password");
    click_text(SAVE);
    run(400);
    config_get(&c);
    CHECK(!g_de_keep && g_de_manual.stored == 1 && !strcmp(g_de_manual.pass, "***") &&
              !strcmp(cam_s(&k->addr), "netip://admin:nsecret@192.168.1.32:34567/?ch=1&stream=main") &&
              !strcmp(onvif_s(&k->addr), "http://192.168.1.32:8899/onvif/device_service") &&
              !strcmp(k->name, "Gate 2") && !strcmp(k->events, "onvif") && !strcmp(k->record_sub, "auto") && !k->enabled,
          "a new address with ***: saved with the stored password; ONVIF moved along, the rest kept (%s, %s)",
          cam_s(&k->addr), onvif_s(&k->addr));
    run(VG_DURATION_TOAST);
    click_chan_icon(0, CH_OP, OP_EDIT);
    lv_textarea_set_text(textarea(3), "npw");
    click_text(SAVE);
    run(400);
    config_get(&c);
    CHECK(!strcmp(cam_s(&k->addr), "netip://admin:npw@192.168.1.32:34567/?ch=1&stream=main") && !k->addr.sub_path[0],
          "a password typed replaces it (%s)", cam_s(&k->addr));
    run(VG_DURATION_TOAST);

    /* Dahua */
    click_chan_icon(1, CH_OP, OP_EDIT);
    sel[0] = 0;
    if (dd_near("Protocol")) lv_dropdown_get_selected_str(dd_near("Protocol"), sel, sizeof sel);
    CHECK(find("Edit CAM2", 0) && !strcmp(sel, "RTSP") && dd_near("Template") && lv_dropdown_get_selected(dd_near("Template")) == 2 &&
          !strcmp(lv_textarea_get_text(textarea(0)), "192.168.1.31") &&
          !strcmp(lv_textarea_get_text(textarea(1)), "554") && !strcmp(lv_textarea_get_text(textarea(2)), "op") &&
          !strcmp(lv_textarea_get_text(textarea(5)), "2"), "Dahua: channel 2 of 192.168.1.31");
    shot("channel_edit_dahua");
    /* Where its events and snapshots come from, saved together; the rest kept. */
    lv_dropdown_set_selected(dd_near("Events from"), 2);
    lv_dropdown_set_selected(dd_near("Snapshot source"), 2);
    click_text(SAVE);
    run(400);
    config_get(&c);
    CHECK(g_de_keep && !strcmp(c.cameras[1].events, "onvif") && !strcmp(c.cameras[1].snapshot_source, "nvr") &&
          !strcmp(c.cameras[1].name, "Yard") && c.cameras[1].enabled && !strcmp(c.cameras[0].events, "onvif") &&
          !strcmp(c.cameras[1].addr.password, "dsecret") && find("Search settings", 1),
          "events from ONVIF, snapshots the recorder's (%s, %s)", c.cameras[1].events, c.cameras[1].snapshot_source);
    run(VG_DURATION_TOAST);

    /* An older sub_url on another device: dropped when it was read, the
     * camera's own stream everywhere. */
    click_chan_icon(2, CH_OP, OP_EDIT);
    sel[0] = 0;
    if (dd_near("Protocol")) lv_dropdown_get_selected_str(dd_near("Protocol"), sel, sizeof sel);
    CHECK(find("Edit CAM3", 0) && !strcmp(sel, "RTSP") && dd_near("Template") && !lv_dropdown_get_selected(dd_near("Template")) && !strcmp(lv_textarea_get_text(textarea(6)), "/main") &&
          !lv_textarea_get_text(textarea(7))[0], "a sub-stream elsewhere: none any more");
    lv_textarea_set_text(textarea(6), "/main2");
    click_text(SAVE);
    run(400);
    config_get(&c);
    CHECK(!strcmp(cam_s(&c.cameras[2].addr), "rtsp://admin:m1@192.168.1.40:554/main2") &&
          !c.cameras[2].addr.sub_path[0] && !strcmp(c.cameras[2].name, "Odd"),
          "a new path, its stored password (%s)", cam_s(&c.cameras[2].addr));
    run(VG_DURATION_TOAST);

    /* NETIP's extra stream as the main one: in the window as any, kept so
     * at a new address. */
    CHECK(!strcmp(c.cameras[3].addr.stream, "sub"), "the sub-stream as the main one (%s)", c.cameras[3].addr.stream);
    click_chan_icon(3, CH_OP, OP_EDIT);
    CHECK(find("Edit CAM4", 0) && !strcmp(lv_textarea_get_text(textarea(0)), "192.168.1.50"), "it is in the window");
    lv_textarea_set_text(textarea(0), "192.168.1.51");
    click_text(SAVE);
    run(400);
    config_get(&c);
    CHECK(!strcmp(c.cameras[3].addr.host, "192.168.1.51") && !strcmp(c.cameras[3].addr.stream, "sub") &&
          !strcmp(c.cameras[3].addr.password, "x"), "moved, still its sub-stream (%s)", c.cameras[3].addr.stream);
    run(VG_DURATION_TOAST);

    /* Added over ONVIF, then RTSP chosen: RTSP from then on, its ONVIF and its clock with it. */
    static const char ov[] = "[{\"protocol\":\"rtsp\",\"host\":\"192.168.1.60\",\"port\":8554,\"path\":\"/live\",\"onvif_port\":8080,"
                             "\"onvif_path\":\"/onvif/device_service\",\"time_sync\":\"on\",\"name\":\"Ov\"}]";
    CHECK(config_put_json("cameras", ov, strlen(ov), &se) == CONFIG_OK, "an ONVIF camera: %s", se.n ? se.e[0].msg : "");
    run(300);
    click_chan_icon(0, CH_OP, OP_EDIT);
    int nth = 0;
    lv_obj_t *cs = nth_of_in(lv_layer_top(), &lv_switch_class, 0, &nth);
    CHECK(cs && lv_obj_has_state(cs, LV_STATE_CHECKED) && !lv_obj_has_state(cs, LV_STATE_DISABLED), "ONVIF: its clock set");
    man_proto(UI_MANUAL_RTSP);
    CHECK(cs && !lv_obj_has_state(cs, LV_STATE_CHECKED) && lv_obj_has_state(cs, LV_STATE_DISABLED) &&
          !strcmp(lv_textarea_get_text(textarea(6)), "/live") && !strcmp(lv_textarea_get_text(textarea(1)), "8554"),
          "RTSP: no clock, its path and RTSP port (%s)", lv_textarea_get_text(textarea(1)));
    click_text(SAVE);
    run(400);
    config_get(&c);
    CHECK(!c.cameras[0].addr.onvif_port && c.cameras[0].addr.port == 8554 && !c.cameras[0].addr.onvif_path[0] && !strcmp(c.cameras[0].addr.path, "/live") &&
          !strcmp(c.cameras[0].name, "Ov"), "saved as RTSP (%d %s)", c.cameras[0].addr.onvif_port, c.cameras[0].addr.onvif_path);
    run(VG_DURATION_TOAST);

    /* A local input: its name and switch alone. */
    static const char local[] = "[{\"protocol\":\"capture\",\"channel\":0,\"name\":\"In\"}]";
    CHECK(config_put_json("cameras", local, strlen(local), &se) == CONFIG_OK, "a local input: %s", se.n ? se.e[0].msg : "");
    run(300);
    click_chan_icon(0, CH_OP, OP_EDIT);
    CHECK(ui_popup_is_open() && in_window("Name") && in_window("Enable") && !in_window("Protocol") && !in_window("Address") &&
          !in_window("Password") && !in_window("Time sync") && !in_window("Events from") && !in_window("Test"),
          "a local input: its name, on or off");
    shot("channel_edit_local");
    lv_textarea_set_text(textarea(8), "Input");
    click_text(SAVE);
    run(400);
    config_get(&c);
    CHECK(!strcmp(c.cameras[0].name, "Input") && !strcmp(c.cameras[0].addr.protocol, "capture"), "renamed (%s)",
          c.cameras[0].name);
    run(VG_DURATION_TOAST);

    static const char back[] = "[{\"url\":\"rtsp://admin:two@192.168.1.20/s\",\"name\":\"B\"}]";
    CHECK(config_put_json("cameras", back, strlen(back), &se) == CONFIG_OK, "the camera before");
    run(300);
    button(BTN_RIGHT);                          /* to the menu */
    run(100);
}

static void test_stale_and_cancel(void)
{
    open_form("record");
    lv_obj_t *seg = textarea(1);
    lv_textarea_set_text(seg, "300");
    schema_errors_t se = { 0 };
    CHECK(config_put_json("record", "{\"keep\":7}", 10, &se) == CONFIG_OK, "API change");
    click_text(SAVE);
    vigil_config_t c;
    config_get(&c);
    CHECK(c.record.keep == 7 && c.record.segment == 60, "stale form not saved (keep %d, segment %d)",
          c.record.keep, c.record.segment);
    CHECK(!strcmp(lv_textarea_get_text(textarea(2)), "7") && !strcmp(lv_textarea_get_text(seg), "60"),
          "the form shows the settings now");
    lv_textarea_set_text(seg, "120");
    click_text("Cancel");
    CHECK(ui_popup_is_open() && find("Discard the changes", 1), "Cancel with changes asks");
    click_text("Discard");
    CHECK(find("Main menu", 0) && !find("Recording directory", 0), "discarded");
    button(BTN_RIGHT);
    CHECK(!ui_page_top(), "back on the live view");
}

/* Two pointing devices: one's release must not end the other's press;
 * unplugging a device that is pressed releases. */
static void test_two_mice(lv_indev_t *ptr)
{
    int b[2];
    if (pipe(b) < 0) return;
    fcntl(b[0], F_SETFL, O_NONBLOCK);
    input_evdev_attach(b[0], "second mouse", 0, 0, 0, 0, 0);
    vg_input_event_t dn = { .type = EV_KEY, .code = BTN_LEFT, .value = 1 }, up = dn,
                       syn = { .type = EV_SYN, .code = SYN_REPORT };
    up.value = 0;
    ui_system_open();                           /* a page with room where nothing is to click */
    run(50);
    move_to(640, 650);
    ev(EV_KEY, BTN_LEFT, 1);
    ev(EV_SYN, SYN_REPORT, 0);
    run(40);
    if (write(b[1], &dn, sizeof dn) < 0 || write(b[1], &syn, sizeof syn) < 0) abort();
    run(40);
    ev(EV_KEY, BTN_LEFT, 0);
    ev(EV_SYN, SYN_REPORT, 0);
    run(40);
    CHECK(lv_indev_get_state(ptr) == LV_INDEV_STATE_PRESSED, "still pressed by the second mouse");
    if (write(b[1], &up, sizeof up) < 0 || write(b[1], &syn, sizeof syn) < 0) abort();
    run(40);
    CHECK(lv_indev_get_state(ptr) == LV_INDEV_STATE_RELEASED, "released by both");
    if (write(b[1], &dn, sizeof dn) < 0 || write(b[1], &syn, sizeof syn) < 0) abort();
    run(40);
    close(b[1]);                                /* unplugged while pressed */
    run(80);
    CHECK(lv_indev_get_state(ptr) == LV_INDEV_STATE_RELEASED, "unplugging releases");
    button(BTN_RIGHT);
    CHECK(!ui_page_top(), "back on the live view");
}

/* ---- the management screens -------------------------------------------------------------- */


/* The left pane's item `label`. */
static void nav_to(const char *label)
{
    click_text(label);
    run(200);
}

static void test_p2p_page(void);
static void test_plugins_page(void);
static void test_rtmp_page(void);
static void test_webhooks_page(void);

static lv_obj_t *button_near(const char *text, int nth)
{
    int seen = 0;
    for (int i = 0; i < 64; ++i) {
        lv_obj_t *b = nth_of(&lv_button_class, i);
        if (!b) break;
        lv_obj_t *l = lv_obj_get_child_count(b) ? lv_obj_get_child(b, -1) : NULL;
        if (l && lv_obj_check_type(l, &lv_label_class) && tstr(lv_label_get_text(l), text) && seen++ == nth)
            return b;
    }
    return NULL;
}

static void press_btn(lv_obj_t *b)
{
    if (!b) return;
    lv_obj_scroll_to_view_recursive(b, LV_ANIM_OFF);
    run(50);
    int x, y;
    center_of(b, &x, &y);
    click_at(x, y);
    run(100);
}

static int count_buttons(const char *text)
{
    int n = 0;
    while (button_near(text, n)) ++n;
    return n;
}


/* The tree's row that has `text`. */
static lv_obj_t *if_row_of(const char *text)
{
    lv_obj_t *l = find(text, 0);
    return l ? lv_obj_get_parent(l) : NULL;
}

/* How many labels say just `text`, on the screen and in it. */
static int count_in(lv_obj_t *o, const char *text)
{
    int n = lv_obj_check_type(o, &lv_label_class) && lv_obj_is_visible(o) && !strcmp(lv_label_get_text(o), text);
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) n += count_in(lv_obj_get_child(o, (int32_t)i), text);
    return n;
}

/* The form's VNIC switch: the tree says "VNIC" too, before it. */
static lv_obj_t *vnic_ctl(void)
{
    lv_obj_t *mac = find("MAC address", 0);
    while (mac && !first_of(mac, &lv_switch_class)) mac = lv_obj_get_parent(mac);
    lv_obj_t *l = mac ? find_in(mac, "VNIC", 0) : NULL;
    return l ? row_ctl_in(mac, "VNIC", &lv_switch_class) : NULL;
}

/* The form's own Add or Apply, by the Cancel beside it. */
static lv_obj_t *ip_now(void)
{
    lv_obj_t *b = button_near("Add", 2);        /* after Add VLAN, Add alias */
    if (!b) b = button_near("Apply", 0);
    return b && visible(b) ? b : NULL;
}

/* The form's address and netmask, then its Add (Apply). */
static void alias_type(const char *addr, const char *mask)
{
    lv_obj_t *a = row_ctl("IP address", &lv_textarea_class), *m = row_ctl("Netmask", &lv_textarea_class);
    if (a) lv_textarea_set_text(a, addr);
    if (m) lv_textarea_set_text(m, mask);
    press_btn(ip_now());
    run(100);
}

static int marked(const char *label)
{
    lv_obj_t *w = row_ctl(label, &lv_textarea_class);
    return w && lv_obj_has_state(w, LV_STATE_USER_1);
}

/* Network -> Ethernet's aliases, rows of the tree: one added, refused with
 * the reason (a duplicate, VNIC's, the interface's own), changed, removed;
 * VNIC's shown, not to be changed. */
static void test_network_aliases(void)
{
    run(VG_DURATION_TOAST);
    move_to(W / 2, H - 1);
    run(300);
    click_text("Main menu");
    click_text("NETWORK");
    run(200);
    CHECK(count_in(lv_screen_active(), "Alias") == 2 && find("192.168.0.250/24", 0) && find("10.10.0.250/24", 0), "the aliases in the tree, under eth0");
    lv_obj_t *vsw = vnic_ctl(), *rm = button_near("Remove", 0);
    CHECK(vsw && lv_obj_has_state(vsw, LV_STATE_CHECKED), "VNIC: on, as set");
    press_btn(if_row_of("192.168.0.250/24"));
    CHECK(find("eth0, Alias", 0) && find("VNIC's: it goes", 1) && rm && lv_obj_has_state(rm, LV_STATE_DISABLED) &&
              !ip_now() && lv_obj_has_state(row_ctl("IP address", &lv_textarea_class), LV_STATE_DISABLED), "VNIC's alias: shown, not to be changed");
    press_btn(if_row_of("10.10.0.250/24"));
    CHECK(!lv_obj_has_state(rm, LV_STATE_DISABLED) && !row_ctl("DHCP", &lv_switch_class) && !find("MTU", 0) && !find("Gateway", 0) &&
              !strcmp(lv_textarea_get_text(row_ctl("Netmask", &lv_textarea_class)), "255.255.255.0"),
          "the user's alias: its address and netmask, nothing else");
    CHECK(!lv_obj_has_state(if_row_of("192.168.0.250/24"), LV_STATE_HOVERED), "the row left is not lit, though Remove was disabled under the mouse");
    run(400);
    shot("network_alias");

    click_text("Add alias");
    run(100);
    CHECK(find("New alias on eth0", 0) && ip_now(), "Add alias: the form, empty, on the selected row's interface");
    alias_type("10.10.0.250", "255.255.0.0");
    CHECK(find("listed already", 1) && marked("IP address") && g_mg_al_n == 2, "a duplicate (another netmask): refused, marked");
    alias_type("192.168.0.250", "255.255.255.0");
    CHECK(find("listed already (VNIC's)", 1), "VNIC's address: refused");
    alias_type("172.16.0.250", "255.0.255.0");
    CHECK(find("not a netmask", 1) && marked("Netmask") && !marked("IP address"), "a bad netmask: refused, marked");
    alias_type("192.168.1.20", "255.255.255.0");
    CHECK(find("192.168.1.20 is eth0's own address", 1) && g_mg_al_saves == 0, "the interface's own address: refused");
    shot("network_alias_refused");
    press_btn(if_row_of("VLAN 10"));
    CHECK(ui_popup_is_open() && find("Discard the changes", 1), "another row with unsaved changes: asks first");
    click_text("Cancel");
    CHECK(find("New alias on eth0", 0), "Cancel: the changes are still there");
    alias_type("172.16.0.250", "255.255.255.0");
    run(300);
    CHECK(g_mg_al_saves == 1 && g_mg_al_n == 3 && !ui_popup_is_open() && find("Network settings changed", 1) && find("172.16.0.250/24", 0) &&
              find("eth0, Alias", 0), "a free one: added at once, selected in the tree");
    CHECK(find("not in force yet", 0), "not on the interface until vigild applies it");
    for (int i = 0; i < g_mg_al_n; ++i) g_mg_al[i].applied = 1;
    run(2200);
    CHECK(!find("not in force yet", 0) && !find("up", 0) && count_in(lv_screen_active(), "100 Mbit/s") == 1, "applied: nothing said; the speed is the port's alone");
    alias_type("172.16.0.251", "255.255.0.0");
    run(300);
    CHECK(g_mg_al_saves == 2 && g_mg_al_n == 3 && find("172.16.0.251/16", 0) && !find("172.16.0.250/24", 0), "changed: the old one gone");
    run(VG_DURATION_TOAST);
    click_text("Remove");
    CHECK(ui_popup_is_open() && find("Remove alias 172.16.0.251/16?", 0), "Remove asks");
    lv_obj_t *yes = find_in(lv_layer_top(), "Remove", 0);
    press_btn(yes ? lv_obj_get_parent(yes) : NULL);
    run(300);
    CHECK(g_mg_al_n == 2 && !find("172.16.0.251/16", 0) && find("Link speed", 0), "removed, its interface selected");

    /* VNIC off: VNIC's alias goes */
    lv_obj_t *sw = vnic_ctl();
    if (sw) {
        lv_obj_remove_state(sw, LV_STATE_CHECKED);
        lv_obj_send_event(sw, LV_EVENT_VALUE_CHANGED, NULL);
    }
    click_text(SAVE);
    run(300);
    CHECK(g_mg_al_saves == 4 && !g_mg_vnic && g_mg_al_n == 1 && count_in(lv_screen_active(), "Alias") == 1, "VNIC off: saved, its alias dropped");
    button(BTN_RIGHT);
    CHECK(find("Main menu", 0), "back in the menu");
    button(BTN_RIGHT);
    /* as it was, for the screenshots after */
    g_mg_al_n = 2;
    g_mg_vnic = 1;
    g_mg_al[0] = (ui_alias_t){ "eth0", "10.10.0.250/24", 0, 1 };
    g_mg_al[1] = (ui_alias_t){ "eth0", "192.168.0.250/24", 1, 1 };
}

static void test_network_pages(void)
{
    run(VG_DURATION_TOAST);
    move_to(W / 2, H - 1);
    run(300);
    click_text("Main menu");
    click_text("NETWORK");
    CHECK(find("Ethernet", 0) && find("192.168.1.20/24", 0) && find("100 Mbit/s", 0) && find("Static", 0) &&
              find("VLAN 10", 0) && find("10.0.10.2/24", 0), "Ethernet: the interfaces, eth0 and its VLAN");
    CHECK(find("00:12:31:a5:7c:02", 0) && find("Link speed", 0) && find("MTU", 0) && find("VNIC", 0) && !find("More", 1) &&
              !row_ctl("VLAN number", &lv_textarea_class), "everything of eth0 shown, no VLAN number");
    shot("network_ethernet");
    lv_obj_t *mask = row_ctl("Netmask", &lv_textarea_class);
    CHECK(mask && !strcmp(lv_textarea_get_text(mask), "255.255.255.0"), "Ethernet: the stored netmask");
    lv_textarea_set_text(mask, "255.0.255.0");
    click_text(SAVE);
    run(100);
    CHECK(find("not a netmask", 1) && lv_obj_has_state(mask, LV_STATE_USER_1),
          "a bad netmask: refused, marked");
    shot("network_error");
    lv_textarea_set_text(mask, "255.255.0.0");
    click_text(SAVE);
    run(800);
    CHECK(!ui_popup_is_open() && find("Network settings changed", 1), "applied: at once, nothing asked");
    CHECK(!strcmp(g_mg_eth.netmask, "255.255.0.0"), "the change went to the model");
    run(VG_DURATION_TOAST);
    lv_obj_t *spd = row_ctl("Link speed", &lv_dropdown_class);
    CHECK(spd && !strcmp(lv_dropdown_get_options(spd), "Auto\n10 Mbit/s\n100 Mbit/s"), "the speeds this port has, no gigabit");
    if (spd) lv_dropdown_set_selected(spd, 2);
    click_text(SAVE);
    run(800);
    CHECK(g_mg_eth.speed == 100 && !ui_popup_is_open() && find("Network settings changed", 1), "the speed: applied, nothing asked");
    run(VG_DURATION_TOAST);
    /* DHCP off: what the lease gave stays in the fields. */
    g_mg_eth = (ui_net_cfg_t){ .dhcp = 1 };
    nav_to("DDNS");
    nav_to("Ethernet");
    lv_obj_t *dhcp = row_ctl("DHCP", &lv_switch_class), *ip = row_ctl("IP address", &lv_textarea_class);
    lv_obj_t *gw = row_ctl("Gateway", &lv_textarea_class);
    mask = row_ctl("Netmask", &lv_textarea_class);
    CHECK(dhcp && ip && gw && mask && lv_obj_has_state(ip, LV_STATE_DISABLED) && lv_textarea_get_text(ip)[0], "DHCP: the lease, greyed");
    if (dhcp) {
        lv_obj_remove_state(dhcp, LV_STATE_CHECKED);
        lv_obj_send_event(dhcp, LV_EVENT_VALUE_CHANGED, NULL);
    }
    CHECK(ip && !lv_obj_has_state(ip, LV_STATE_DISABLED) && lv_textarea_get_text(ip)[0] &&
              !strcmp(lv_textarea_get_text(mask), "255.255.255.0") && lv_textarea_get_text(gw)[0],
          "DHCP off: address, netmask and gateway stay to be changed");
    if (dhcp) lv_obj_add_state(dhcp, LV_STATE_CHECKED);      /* nothing changed: no question on leaving */
    g_mg_eth = (ui_net_cfg_t){ .address = "192.168.1.20", .netmask = "255.255.255.0", .gateway = "192.168.1.1",
                                .dns1 = "192.168.1.1" };
    g_mg_eth1 = g_mg_radio = 1;         /* a second port, and Wi-Fi */
    nav_to("DDNS");
    nav_to("Ethernet");
    /* A VLAN's row: its settings in the form, only what it has. */
    CHECK(find("eth1", 0) && find("no cable", 0) && find("wlan0  Wi-Fi", 0), "the second port and Wi-Fi in the list");
    press_btn(find("VLAN 10", 0) ? lv_obj_get_parent(find("VLAN 10", 0)) : NULL);
    ip = row_ctl("IP address", &lv_textarea_class);
    CHECK(find("eth0, VLAN 10", 0) && ip && !strcmp(lv_textarea_get_text(ip), "10.0.10.2") && !find("DNS 1", 0) &&
              find("Usually no gateway here", 1), "VLAN 10's settings, without DNS");
    CHECK(!find("Link speed", 0) && !vnic_ctl() && find("MTU", 0), "a VLAN: no speed, no VNIC");
    click_text("Add VLAN");
    run(100);
    CHECK(find("New VLAN on eth0", 0), "Add VLAN: the form, empty, on the VLAN's port");
    lv_obj_t *vid = row_ctl("VLAN number", &lv_textarea_class);
    if (vid) lv_textarea_set_text(vid, "10");
    click_text(SAVE);
    run(100);
    CHECK(find("Listed already", 1) && vid && lv_obj_has_state(vid, LV_STATE_USER_1), "a second VLAN 10: refused");
    run(VG_DURATION_TOAST);
    if (vid) lv_textarea_set_text(vid, "20");
    click_text(SAVE);
    run(100);
    CHECK(find("not an IPv4 address", 1) && g_mg_vlan_n == 1, "no address: refused");
    ip = row_ctl("IP address", &lv_textarea_class);
    if (ip) lv_textarea_set_text(ip, "10.0.20.2");
    run(VG_DURATION_TOAST);
    shot("network_vlan");
    press_btn(ip_now());
    run(800);
    CHECK(g_mg_vlan_n == 2 && g_mg_vlan[1].id == 20 && !strcmp(g_mg_vlan[1].cfg.address, "10.0.20.2") &&
              !strcmp(g_mg_vlan[1].cfg.netmask, "255.255.255.0") && find("eth0, VLAN 20", 0) &&
              !row_ctl("VLAN number", &lv_textarea_class),
          "VLAN 20 added, its netmask filled in, selected in the list");
    run(VG_DURATION_TOAST);
    click_text("Remove");
    CHECK(ui_popup_is_open() && find("Remove VLAN 20?", 0), "Remove asks");
    lv_obj_t *yes = find_in(lv_layer_top(), "Remove", 0);
    press_btn(yes ? lv_obj_get_parent(yes) : NULL);
    run(800);
    CHECK(g_mg_vlan_n == 1 && !find("VLAN 20", 1) && find("eth0", 0), "VLAN 20 removed, its port selected");
    lv_obj_t *rb = button_near("Remove", 0);
    CHECK(rb && lv_obj_has_state(rb, LV_STATE_DISABLED), "a port cannot be removed");
    press_btn(if_row_of("wlan0  Wi-Fi"));
    CHECK(!row_ctl("DHCP", &lv_switch_class) && !lv_obj_has_state(button_near("Add alias", 0), LV_STATE_DISABLED) &&
              lv_obj_has_state(button_near("Add VLAN", 0), LV_STATE_DISABLED), "Wi-Fi: an alias can be added, no VLAN");
    press_btn(row_ctl("Settings", &lv_button_class));
    run(200);
    CHECK(find("No Wi-Fi adapter", 0), "Wi-Fi's settings open its page");
    g_mg_eth1 = g_mg_radio = 0;
    nav_to("DDNS");

    nav_to("Wi-Fi");
    CHECK(find("No Wi-Fi adapter", 0) && !find(SAVE, 0), "Wi-Fi: no adapter, nothing to save");
    g_mg_wifi = 2;
    nav_to("DDNS");
    nav_to("Wi-Fi");
    CHECK(find("MediaTek 802.11 n WLAN (USB 148f:7601)", 0) && find("mt7601u-generic", 0) &&
          find("No wireless interface yet", 1) && find(SAVE, 0), "Wi-Fi: a USB adapter without wlan0, its profile");
    lv_obj_t *ssid = textarea(0), *wpass = textarea(1);
    if (ssid) lv_textarea_set_text(ssid, "HomeNet");
    if (wpass) lv_textarea_set_text(wpass, "longenough");
    click_text(SAVE);
    run(800);
    CHECK(!strcmp(g_mg_wifi_profile, "mt7601u-generic"), "joining sets wlandev to the adapter's profile: '%s'",
          g_mg_wifi_profile);
    /* A scan runs in the background: the page goes on meanwhile. */
    g_mg_wifi = 1;
    g_mg_wifi_scan = 4;
    nav_to("DDNS");
    nav_to("Wi-Fi");
    click_text("Scan");
    run(30);
    CHECK(find("Scanning...", 1) && !find("Cafe", 0), "Scan: running, the page goes on");
    run(1500);
    CHECK(!find("Scanning...", 1) && find("Cafe", 0) && find("-71 dBm", 1), "Scan: the networks once it ends");
    g_mg_wifi_scan = 0;
    g_mg_wifi = 0;
    g_mg_modem = 1;
    nav_to("LTE");
    CHECK(find("rndis-e3372h", 0) && find("qmi_wwan, not loaded yet", 0) && find("Use this profile", 1),
          "LTE: modems by USB id, their profiles");
    click_text("Use this profile");
    run(100);
    CHECK(!strcmp(g_mg_lte_profile, "rndis-e3372h") && find("next boot", 1), "Use this profile: wlandev");
    g_mg_modem = 0;
    g_mg_lte_profile[0] = 0;
    nav_to("Ports");
    lv_obj_t *pw = textarea(0), *pa = textarea(1), *po = textarea(2), *pr = textarea(3), *pn = textarea(4);
    CHECK(pw && pa && po && pr && pn && !strcmp(lv_textarea_get_text(pw), "80") &&
          !strcmp(lv_textarea_get_text(pa), "8080") && !strcmp(lv_textarea_get_text(po), "8899") &&
          !strcmp(lv_textarea_get_text(pr), "554") && !strcmp(lv_textarea_get_text(pn), "34567") &&
          !find("istening", 1) && !find("Services not available yet", 0),
          "Ports: web 80, API 8080, ONVIF 8899, RTSP 554, NETIP 34567, nothing said of those that listen");
    if (po) lv_textarea_set_text(po, "80");
    click_text(SAVE);
    run(100);
    vigil_config_t pc;
    config_get(&pc);
    CHECK(find("cannot both be on port 80", 1) && po && lv_obj_has_state(po, LV_STATE_USER_1) &&
          pc.onvif_server.port == 8899, "two on port 80: refused, marked, nothing saved");
    if (po) lv_textarea_set_text(po, "8000");
    if (pw) lv_textarea_set_text(pw, "8081");
    if (pn) lv_textarea_set_text(pn, "34570");
    click_text(SAVE);
    run(100);
    config_get(&pc);
    CHECK(pc.onvif_server.port == 8000 && !strcmp(pc.web.listen, "0.0.0.0:8081") && pc.netip_server.port == 34570 &&
              find("Ports saved", 1),
          "Ports saved, the address kept: web %s, ONVIF %d, NETIP %d", pc.web.listen, pc.onvif_server.port,
          pc.netip_server.port);
    lv_obj_t *ne = nth_of(&lv_dropdown_class, 0);
    CHECK(ne && lv_dropdown_get_selected(ne) == 1, "Ports: NETIP's encryption, enabled");
    if (ne) lv_dropdown_set_selected(ne, 2);
    click_text(SAVE);
    run(100);
    config_get(&pc);
    CHECK(!strcmp(pc.netip_server.encryption, "force") && pc.netip_server.port == 34570, "forced: %s, the port kept",
          pc.netip_server.encryption);
    g_mg_move_failed = 1;
    run(1100);
    CHECK(find("could not move to '0.0.0.0:81'", 1), "a failed move: said on the page");
    g_mg_move_failed = 0;
    nav_to("DDNS");
    CHECK(find("Update now", 1) && find("good 203.0.113.7", 1), "DDNS: the form and the last update");
    lv_obj_t *host = textarea(0);
    if (host) lv_textarea_set_text(host, "nvr.example.org");
    nav_to("SMTP");
    CHECK(ui_popup_is_open() && find("Discard the changes", 1), "leaving with changes asks");
    click_text("Cancel");
    CHECK(!ui_popup_is_open() && find("Update now", 1), "Cancel: still on DDNS");
    click_text(SAVE);
    run(100);
    vigil_config_t c;
    config_get(&c);
    CHECK(!strcmp(c.ddns.host, "nvr.example.org"), "DDNS saved through the store: '%s'", c.ddns.host);
    nav_to("SMTP");
    CHECK(find("Send test mail", 1) && !ui_popup_is_open(), "SMTP: saved, so no question");
    click_text("Send test mail");
    run(800);
    CHECK(find("done", 1), "test mail: the job's result");
    nav_to("QoS");
    lv_obj_t *qdd = nth_of(&lv_dropdown_class, 0);
    lv_obj_t *video = textarea(0);
    CHECK(qdd && lv_dropdown_get_selected(qdd) == 0 && find("Nothing is marked", 1) && !find("Video", 1),
          "QoS: off, no classes shown");
    if (qdd) {
        lv_dropdown_set_selected(qdd, 1);
        lv_obj_send_event(qdd, LV_EVENT_VALUE_CHANGED, NULL);
    }
    run(50);
    video = textarea(0);
    CHECK(find("Video", 1) && video && !strcmp(lv_textarea_get_text(video), "34") &&
          lv_obj_has_state(video, LV_STATE_DISABLED) && find("AF41", 0), "QoS standard: the preset, greyed");
    if (qdd) {
        lv_dropdown_set_selected(qdd, 2);
        lv_obj_send_event(qdd, LV_EVENT_VALUE_CHANGED, NULL);
    }
    run(50);
    if (video) lv_textarea_set_text(video, "46");
    run(50);
    CHECK(video && !lv_obj_has_state(video, LV_STATE_DISABLED) && find("EF", 0), "QoS custom: editable, named");
    click_text(SAVE);
    run(100);
    config_get(&c);
    CHECK(!strcmp(c.qos.type, "custom") && c.qos.video == 46 && c.qos.management == 16,
          "QoS saved through the store: %s %d %d", c.qos.type, c.qos.video, c.qos.management);
    test_p2p_page();
    test_rtmp_page();
    test_webhooks_page();
    CHECK(!find("Plugins", 0), "no plugin: its page is not in the list");
    button(BTN_RIGHT);
    CHECK(find("Main menu", 0), "back in the menu");
    test_plugins_page();
    button(BTN_RIGHT);
}

/* Every sub-page of a management screen, as a screenshot each. */
static void shots_settings(const char *tile, const char *prefix, const char *const *items, int n)
{
    click_text(tile);
    for (int i = 0; i < n; ++i) {
        nav_to(items[i]);
        char name[64], slug[32];
        size_t k = 0;
        for (const char *p = items[i]; *p && k + 1 < sizeof slug; ++p)
            slug[k++] = (*p >= 'A' && *p <= 'Z') ? (char)(*p + 32) : (*p == ' ' ? '-' : *p);
        slug[k] = 0;
        snprintf(name, sizeof name, "%s-%s", prefix, slug);
        shot(name);
    }
    button(BTN_RIGHT);
}

static void shots_network(void)
{
    static const char *const items[] = { "Ethernet", "Wi-Fi", "LTE", "Ports", "DDNS", "UPnP", "SMTP", "Telegram",
                                         "Webhooks", "Alarm center", "QoS", "LLDP", "P2P" };
    shots_settings("NETWORK", "network", items, (int)(sizeof items / sizeof items[0]));
    g_mg_wifi = 1;
    g_mg_eth1 = g_mg_radio = 1;
    click_text("NETWORK");
    shot("network-ethernet-all");
    press_btn(find("VLAN 10", 0) ? lv_obj_get_parent(find("VLAN 10", 0)) : NULL);
    shot("network-ethernet-vlan-set");
    click_text("Add VLAN");
    shot("network-ethernet-vlan-new");
    g_mg_eth1 = g_mg_radio = 0;
    nav_to("Wi-Fi");
    nav_to("QoS");
    for (int t = 1; t <= 2; ++t) {
        lv_obj_t *qdd = nth_of(&lv_dropdown_class, 0);
        if (qdd) {
            lv_dropdown_set_selected(qdd, (uint32_t)t);
            lv_obj_send_event(qdd, LV_EVENT_VALUE_CHANGED, NULL);
        }
        if (t == 2 && textarea(0)) lv_textarea_set_text(textarea(0), "46");
        shot(t == 1 ? "network-qos-standard" : "network-qos-custom");
    }
    click_text("Cancel");
    run(50);
    /* LLDP with no neighbour: the empty table follows on and off. */
    g_lldp_quiet = 1;
    nav_to("LLDP");
    run(1100);
    CHECK(find("No neighbour heard yet.", 0), "LLDP on, none heard");
    g_lldp_off = 1;
    run(1100);
    CHECK(find("LLDP is off.", 0) && !find("No neighbour heard yet.", 0), "LLDP off: the empty table says so");
    g_lldp_quiet = g_lldp_off = 0;
    nav_to("Ports");
    if (textarea(2)) lv_textarea_set_text(textarea(2), "80");
    click_text(SAVE);
    shot("network-ports-clash");
    click_text("Cancel");
    g_mg_move_failed = 1;
    run(1100);
    shot("network-ports-failed");
    g_mg_move_failed = 0;
    nav_to("Wi-Fi");
    shot("network-wifi-adapter");
    click_text("Scan");
    shot("network-wifi-scan");
    nav_to("Ethernet");
    lv_obj_t *mask = row_ctl("Netmask", &lv_textarea_class);
    if (mask) lv_textarea_set_text(mask, "255.0.255.0");
    click_text(SAVE);
    shot("network-ethernet-error");
    if (mask) lv_textarea_set_text(mask, "255.255.255.0");
    click_text(SAVE);
    run(800);
    click_text("Add alias");
    run(100);
    shot("network-ethernet-alias");
    click_text("Cancel");
    quiet();
    g_mg_wifi = 2;
    nav_to("Wi-Fi");
    shot("network-wifi-usb-adapter");
    g_mg_modem = 1;
    nav_to("LTE");
    shot("network-lte-modems");
    g_mg_modem = 0;
    g_mg_wifi = 1;
    nav_to("Ethernet");
    lv_obj_t *dns = textarea(3);
    if (dns) lv_textarea_set_text(dns, "1.1.1.1");
    nav_to("LTE");
    shot("settings-discard");
    click_text("Discard");
    button(BTN_RIGHT);
    g_mg_wifi = 0;
}

/* The schedule's grid: the object before the legend in its panel. */
static lv_obj_t *sched_grid(void)
{
    lv_obj_t *l = find(TR(S_EV_CONTINUOUS), 0);
    return l ? lv_obj_get_child(lv_obj_get_parent(lv_obj_get_parent(l)), 0) : NULL;
}

/* The schedule's grid has a row per kind of event under each day
 * (ui_week_rows): drag over row `row` (0 continuous .. 4 POS) of `day`. */
static void drag_row(lv_obj_t *grid, int day, int row, int from, int to)
{
    lv_area_t a;
    lv_obj_get_coords(grid, &a);
    int cw = (lv_area_get_width(&a) - UI_PX(52) - UI_PX(14)) / 48, rh = UI_PX(12);
    int y = a.y1 + UI_PX(22) + day * (5 * rh + UI_PX(5)) + row * rh + rh / 2;
    move_to(a.x1 + UI_PX(52) + from * cw + cw / 2, y);
    ev(EV_KEY, BTN_LEFT, 1);
    ev(EV_SYN, SYN_REPORT, 0);
    run(40);
    for (int k = from + 1; k <= to; ++k) move_to(a.x1 + UI_PX(52) + k * cw + cw / 2, y);
    ev(EV_KEY, BTN_LEFT, 0);
    ev(EV_SYN, SYN_REPORT, 0);
    run(60);
}

/* The schedule's entry of channel `cam`, week `kind`, event `event`; NULL. */
/* A schedule entry's day as the file has it (letters; packed inside). A
 * few at once in one CHECK: rotating buffers. */
static const char *sday(const config_sched_t *s, int d)
{
    static char buf[8][CONFIG_DAY_SLOTS + 1];
    static int k;
    char *b = buf[k++ & 7];
    for (int i = 0; i < CONFIG_DAY_SLOTS; ++i) b[i] = config_sched_letter(s->day[d], i);
    b[CONFIG_DAY_SLOTS] = 0;
    return b;
}

static const config_sched_t *sched_entry(const vigil_config_t *c, int cam, const char *kind, const char *event)
{
    for (int i = 0; i < c->n_schedules; ++i)
        if (c->schedule[i].camera == cam && !strcmp(c->schedule[i].kind, kind) &&
            !strcmp(c->schedule[i].event, event))
            return &c->schedule[i];
    return NULL;
}

/* Record Mode's table (drawn) and a click on its column `col` (0 All),
 * row `i` of the eight to choose in (Auto, Manual, Stop of the main
 * stream, the same of the sub stream, Snapshot On, Off). */
static lv_obj_t *rm_table(void)
{
    lv_obj_t *l = find("Auto: recorded by", 1);
    if (!l) return NULL;
    lv_obj_t *panel = lv_obj_get_child(lv_obj_get_parent(l), (int32_t)lv_obj_get_index(l) - 1);
    return panel ? lv_obj_get_child(panel, 0) : NULL;
}

static void rm_click(lv_obj_t *t, int ncols, int col, int i)
{
    lv_area_t a;
    lv_obj_get_coords(t, &a);
    int cw = (lv_area_get_width(&a) - UI_PX(150)) / ncols, part = i < 3 ? 0 : i < 6 ? 1 : 2;
    click_at(a.x1 + UI_PX(150) + col * cw + cw / 2, a.y1 + UI_PX(30) * (2 + i + part) + UI_PX(15));
    run(50);
}

/* The centre of half hour `slot` of day `day` (0 = Monday) on the grid. */
static void slot_at(lv_obj_t *grid, int day, int slot, int *x, int *y)
{
    lv_area_t a;
    lv_obj_get_coords(grid, &a);
    /* ui_week.c's geometry at the UI's size: the days' column, the hours'
     * row, 48 half hours across what is left but a margin. */
    int cw = (lv_area_get_width(&a) - UI_PX(52) - UI_PX(14)) / 48, chh = UI_PX(26);
    *x = a.x1 + UI_PX(52) + slot * cw + cw / 2;
    *y = a.y1 + UI_PX(22) + day * chh + chh / 2;
}

/* Paint day `day` from slot `from` to `to` by dragging the mouse. */
static void drag_slots(lv_obj_t *grid, int day, int from, int to)
{
    int x, y;
    slot_at(grid, day, from, &x, &y);
    move_to(x, y);
    ev(EV_KEY, BTN_LEFT, 1);
    ev(EV_SYN, SYN_REPORT, 0);
    run(40);
    for (int k = from + 1; k <= to; ++k) {
        slot_at(grid, day, k, &x, &y);
        move_to(x, y);
    }
    ev(EV_KEY, BTN_LEFT, 0);
    ev(EV_SYN, SYN_REPORT, 0);
    run(60);
}

/* A section of the configuration as JSON, saved again with `edit` done to it. */
static void config_edit(const char *section, void (*edit)(vigil_config_t *c))
{
    static vigil_config_t c;
    config_get(&c);
    edit(&c);
    cJSON *j = schema_section_to_json(schema_section(&config_schema, section), &c, 0);
    char *t = cJSON_PrintUnformatted(j);
    schema_errors_t se = { 0 };
    CHECK(t && config_put_json(section, t, strlen(t), &se) == CONFIG_OK, "%s saved: %s", section,
          se.n ? se.e[0].msg : "");
    free(t);
    cJSON_Delete(j);
}

static char g_saved_rec_path[192];
static void edit_rec_path(vigil_config_t *c)
{
    snprintf(g_saved_rec_path, sizeof g_saved_rec_path, "%s", c->record.path);
    snprintf(c->record.path, sizeof c->record.path, "/mnt/sda1/rec");
}
static void edit_rec_path_back(vigil_config_t *c) { snprintf(c->record.path, sizeof c->record.path, "%s", g_saved_rec_path); }
static void edit_no_targets(vigil_config_t *c) { c->n_rec_targets = 0; }
static void edit_no_groups(vigil_config_t *c) { c->n_rec_groups = 0; }

/* A channel's square shown for a channel without a camera (ui_chan_btn_unset). */
static int dimmed(lv_obj_t *b)
{
    lv_style_value_t v;
    return b && lv_obj_get_local_style_prop(b, LV_STYLE_TEXT_COLOR, &v, 0) == LV_STYLE_RES_FOUND &&
           lv_color_eq(v.color, UI_C(TEXT2));
}

/* The `nth` channel square numbered `num` on the screen. */
static lv_obj_t *chan_sq(const char *num, int nth)
{
    for (int k = 0;; ++k) {
        lv_obj_t *l = find_nth(lv_screen_active(), num, k);
        if (!l) return NULL;
        lv_obj_t *b = lv_obj_get_parent(l);
        if (lv_obj_check_type(b, &lv_button_class) && nth-- == 0) return b;
    }
}

/* Disk Manager's row named `name` (its first line): the row. */
static lv_obj_t *disk_row(const char *name)
{
    for (int k = 0;; ++k) {
        lv_obj_t *l = find_nth(lv_screen_active(), name, k);
        if (!l) return NULL;
        lv_obj_t *box = lv_obj_get_parent(l);
        if (lv_obj_get_index(l) != 0 || !box || lv_obj_get_index(box) != 0) continue;
        /* the first line of a row of several (the table's own first is its
         * head): the whole row, its buttons may be on another */
        lv_obj_t *row = lv_obj_get_parent(box);
        return lv_obj_get_index(row) == 0 ? lv_obj_get_parent(row) : row;
    }
}

/* That row's Mode drop-down, NULL where it has none. */
static lv_obj_t *disk_mode(const char *name)
{
    lv_obj_t *row = disk_row(name);
    int seen = 0;
    return row ? nth_of_in(row, &lv_dropdown_class, 0, &seen) : NULL;
}

/* Its mode chosen: 0 Record, 1 Read only, 2 Not used. */
static void disk_mode_set(const char *name, int sel)
{
    lv_obj_t *dd = disk_mode(name);
    CHECK(dd != NULL, "%s has a Mode", name);
    if (!dd) return;
    lv_dropdown_set_selected(dd, (uint32_t)sel);
    lv_obj_send_event(dd, LV_EVENT_VALUE_CHANGED, NULL);
    run(300);
}

/* A label of the row: its text found in it. */
static int disk_row_has(const char *name, const char *text)
{
    lv_obj_t *row = disk_row(name);
    return row && find_in(row, text, 0) != NULL;
}

/* Disk Manager's one list and Disk Groups: record.path made the entry
 * main on its disk, the stick recorded onto, a group of its own for the
 * second camera; the stick pulled out shown as not connected. */
static void test_rec_targets(void)
{
    config_edit("record", edit_rec_path);
    nav_to("Disk Groups");
    CHECK(find("Every camera records onto the one disk recorded onto", 1), "Disk Groups: record.path only");
    nav_to("Disk Manager");
    run(2200);
    lv_obj_t *m = disk_mode("sda"), *st = disk_mode("sdb");
    CHECK(m && lv_dropdown_get_selected(m) == 0 && disk_row_has("sda", "main") && st &&
              lv_dropdown_get_selected(st) == 2 && !find("    sda1", 0),
          "one row a disk: sda recorded onto (main), sdb not used");
    disk_mode_set("sdb", 0);
    static vigil_config_t c;
    config_get(&c);
    CHECK(c.n_rec_targets == 2 && !strcmp(c.rec_target[0].id, "main") &&
          !strcmp(c.rec_target[0].disk, "uuid:4C2A-11F0") && !strcmp(c.rec_target[0].dir, "rec") &&
          !strcmp(c.rec_target[1].id, "sdb1") && !strcmp(c.rec_target[1].disk, "uuid:7E1D-0A3B") &&
          !strcmp(c.rec_target[1].role, "record"),
          "Record: record.path became main on its disk's UUID, the stick by its own (%d)", c.n_rec_targets);
    run(2200);
    st = disk_mode("sdb");
    CHECK(st && lv_dropdown_get_selected(st) == 0 && disk_row_has("sdb", "recording"), "sdb: Record, recording");
    CHECK(find("Video 2026-11-21  19:40 ... 2026-11-26  14:25", 0) &&
              find("Video 2026-11-25  09:46 ... 2026-11-26  14:25", 0) && find(TR(S_HEALTH), 0),
          "the video on each disk recorded onto, oldest and newest, on a line under its row");
    shot("storage_disks_targets");

    /* Its size limit: the capacity of a row recorded onto is a link to it. */
    lv_obj_t *lb = disk_row("sdb") ? find_in(disk_row("sdb"), "31.9 GB", 0) : NULL;
    CHECK(lb && lv_obj_has_flag(lb, LV_OBJ_FLAG_CLICKABLE), "sdb: its capacity a link");
    if (lb) click_obj(lb);
    run(200);
    lv_obj_t *gb = ta_near("Size limit (GB)");
    CHECK(find("Size limit: sdb1", 0) && gb && !strcmp(lv_textarea_get_text(gb), "0"),
          "the panel: sdb1's, 0 (none) so far");
    if (gb) lv_textarea_set_text(gb, "20");
    shot("storage_disks_limit");
    click_btn(TR(S_SAVE));
    run(2400);
    config_get(&c);
    CHECK(c.rec_target[1].size_gb == 20 && c.rec_target[0].size_gb == 0, "saved: sdb1's size_gb %d, main's %d",
          c.rec_target[1].size_gb, c.rec_target[0].size_gb);
    CHECK(disk_row_has("sdb", "limit 20.0 GB") && !find("Size limit: sdb1", 1),
          "the row: limit 20.0 GB under its capacity; the panel closed");

    nav_to("Disk Groups");
    CHECK(find("Add group", 1) && find("main", 0), "Disk Groups: the targets, the groups");
    int chs[16];
    int ncam = 0, nch = g_model.channels < 16 ? g_model.channels : 16;
    {
        static vigil_config_t cc;
        config_get(&cc);
        for (int i = 0; i < cc.n_cameras && ncam < 16; ++i)
            if (cc.cameras[i].addr.protocol[0]) {
                chs[ncam++] = i + 1;
                if (i + 1 > nch) nch = i + 1;
            }
    }
    click_text(LV_SYMBOL_PLUS "  Add group");
    run(200);
    /* sdb1 into group2: the second drop-down (the disks' come first) */
    lv_obj_t *dd = nth_of(&lv_dropdown_class, 1);
    CHECK(dd != NULL, "sdb1's group drop-down");
    dd_pick(dd, 1);
    run(200);
    /* The channels' table after the two disks: a row of Main, Sub, Snapshots
     * per channel (no copy group: no Copy column). The second camera's
     * main stream into group2, its sub-stream and snapshots along with it;
     * CAM1's sub-stream alone. */
    int second = ncam > 1 ? chs[1] : 1;
    CHECK(find("Main stream", 0) && find("Sub-stream", 0) && find("Snapshots", 0) && !find("Copy", 0),
          "Disk Groups: a column per stream and the snapshots");
    /* Snapshots in no group show Default (where they went before groups),
     * not a group: saving does not move them. The second camera's put in
     * main by hand (Default, main, group2), to go along with its stream. */
    lv_obj_t *snap2 = nth_of(&lv_dropdown_class, 2 + (second - 1) * 3 + 2);
    CHECK(snap2 && lv_dropdown_get_selected(snap2) == 0, "snapshots in no group: Default");
    dd_pick(snap2, 1);
    dd_pick(nth_of(&lv_dropdown_class, 2 + (second - 1) * 3), 1);
    dd_pick(nth_of(&lv_dropdown_class, 2 + 1), 1);
    run(200);
    lv_obj_t *sub2 = nth_of(&lv_dropdown_class, 2 + (second - 1) * 3 + 1);
    snap2 = nth_of(&lv_dropdown_class, 2 + (second - 1) * 3 + 2);
    CHECK(sub2 && snap2 && lv_dropdown_get_selected(sub2) == 1 && lv_dropdown_get_selected(snap2) == 2,
          "a channel's sub-stream and snapshots (set to its group) go along with its main stream");
    /* Every channel offered, those without a camera dimmed. */
    lv_obj_t *no_cam = NULL;
    for (int i = 1; i <= nch && !no_cam; ++i) {
        int has = 0;
        for (int k = 0; k < ncam; ++k) has |= chs[k] == i;
        char t[12];
        snprintf(t, sizeof t, "CAM%d", i);
        if (!has) no_cam = find_nth(lv_screen_active(), t, 0);
    }
    CHECK(nch > ncam && no_cam && lv_color_eq(lv_obj_get_style_text_color(no_cam, 0), UI_C(TEXT2)),
          "Disk Groups: every channel, one without a camera dimmed (%d of %d with one)", ncam, nch);
    shot("storage_groups");
    click_text(SAVE);
    run(300);
    config_get(&c);
    char rest[96] = "", rest_sub[96] = "", both[16];
    for (int i = 1; i <= nch; ++i) {
        if (i == second) continue;
        snprintf(rest + strlen(rest), sizeof rest - strlen(rest), "%s%d", rest[0] ? "," : "", i);
        if (i != 1) snprintf(rest_sub + strlen(rest_sub), sizeof rest_sub - strlen(rest_sub), "%s%d",
                             rest_sub[0] ? "," : "", i);
    }
    snprintf(both, sizeof both, "1,%d", second);
    char two[8];
    snprintf(two, sizeof two, "%d", second);
    CHECK(ncam >= 2 && c.n_rec_groups == 2 && !strcmp(c.rec_group[0].name, "main") &&
          !strcmp(c.rec_group[0].cameras, rest) && !strcmp(c.rec_group[0].sub, rest_sub) &&
          !strcmp(c.rec_group[0].snap, "") && !strcmp(c.rec_group[1].name, "group2") &&
          !strcmp(c.rec_group[1].cameras, two) && !strcmp(c.rec_group[1].sub, both) &&
          !strcmp(c.rec_group[1].snap, two) && !strcmp(c.rec_target[1].group, "group2"),
          "groups saved: %d, %s [%s|%s|%s], %s [%s|%s|%s], sdb1 in %s", c.n_rec_groups, c.rec_group[0].name,
          c.rec_group[0].cameras, c.rec_group[0].sub, c.rec_group[0].snap, c.rec_group[1].name,
          c.rec_group[1].cameras, c.rec_group[1].sub, c.rec_group[1].snap, c.rec_target[1].group);

    /* group2 renamed nas; a third group made and deleted, asked first
     * with a red button, no word typed. */
    lv_obj_t *nm = textarea(1);
    CHECK(nm && !strcmp(lv_textarea_get_text(nm), "group2"), "group2's name field");
    if (nm) {
        lv_textarea_set_text(nm, "nas");
    }
    run(100);
    click_text(LV_SYMBOL_PLUS "  Add group");
    run(200);
    CHECK(textarea(2) && !strcmp(lv_textarea_get_text(textarea(2)), "group3"),
          "a third group made");
    click_obj(find_nth(lv_screen_active(), LV_SYMBOL_TRASH "  Delete", 2));
    run(100);
    CHECK(ui_popup_is_open() && find("Delete the group group3?", 1), "Delete asks");
    shot("storage_groups_delete");
    lv_obj_t *yes = find_in(lv_layer_top(), "Delete", 0);
    CHECK(yes != NULL, "the question's red Delete");
    click_obj(yes);
    run(200);
    CHECK(!textarea(2), "group3 gone");
    click_text(SAVE);
    run(300);
    config_get(&c);
    CHECK(c.n_rec_groups == 2 && !strcmp(c.rec_group[1].name, "nas") && !strcmp(c.rec_target[1].group, "nas") &&
              !strcmp(c.rec_group[1].cameras, two),
          "renamed: %d groups, %s, sdb1 in %s", c.n_rec_groups, c.rec_group[1].name, c.rec_target[1].group);

    /* The stick pulled out: a row of its own, offline; Read only. */
    g_fm_stick_gone = 1;
    nav_to("Disk Manager");
    run(2200);
    CHECK(disk_row_has("sdb1", "offline") && disk_row_has("sdb1", "not connected") &&
              disk_row_has("sdb1", "nas") && !disk_row("sdb"),
          "the stick offline, not connected, in nas");
    shot("storage_disks_offline");
    disk_mode_set("sdb1", 1);
    config_get(&c);
    CHECK(c.n_rec_targets == 2 && !strcmp(c.rec_target[1].role, "read-only"), "Read only: %s", c.rec_target[1].role);
    g_fm_stick_gone = 0;
    run(2200);
    disk_mode_set("sdb", 2);
    config_get(&c);
    CHECK(c.n_rec_targets == 1 && !strcmp(c.rec_target[0].id, "main"), "Not used: %d left", c.n_rec_targets);
    config_edit("record_targets", edit_no_targets);
    config_edit("record_groups", edit_no_groups);
    config_edit("record", edit_rec_path_back);
    nav_to("Disk Manager");
    run(2200);

    /* A disk from another recorder: whose it is, played back, not recorded
     * onto, and Take over, asked first; Cancel leaves it, the red button
     * takes it over through the model. */
    config_edit("record", edit_rec_path);
    g_fm_foreign = 1;
    g_fm_took[0] = 0;
    nav_to("Disk Manager");
    run(2200);
    CHECK(disk_row_has("sda", "playback only") &&
              find("Another recorder's disk (openipc-hi3536dv100): its recordings are played back, nothing is "
                   "recorded onto it.", 1),
          "another recorder's disk: whose, played back, not recorded onto");
    shot("storage_disks_foreign");
    click_text(TR(S_TAKE_OVER));
    run(200);
    CHECK(ui_popup_is_open() && find("Take over sda from openipc-hi3536dv100?", 1) &&
              find("The recordings already on it stay and can still be played", 1) &&
              find("the other recorder's included, are overwritten", 1),
          "Take over asks first: the recordings stay, the oldest overwritten when full");
    shot("storage_disks_takeover");
    lv_obj_t *cn = find_in(lv_layer_top(), "Cancel", 0);
    CHECK(cn != NULL, "the question's Cancel");
    click_obj(cn);
    run(200);
    CHECK(!ui_popup_is_open() && !g_fm_took[0] && g_fm_foreign, "Cancel: nothing taken over");
    click_text(TR(S_TAKE_OVER));
    run(200);
    lv_obj_t *tk = find_in(lv_layer_top(), TR(S_TAKE_OVER), 0);
    CHECK(tk != NULL, "the question's red Take over");
    click_obj(tk);
    run(2400);
    CHECK(!strcmp(g_fm_took, "main") && !disk_row_has("sda", "playback only") &&
              !find("Another recorder's disk", 1) && disk_row_has("sda", "recording"),
          "taken over: target %s, recorded onto again", g_fm_took);
    g_fm_foreign = 0;
    config_edit("record", edit_rec_path_back);
    nav_to("Disk Manager");
    run(2200);
}

/* The window's widgets (on the top layer): its text fields in order
 * (name, server, share, user, password, mount options), its check boxes
 * (guest, NFSv3, NFSv4), its type. */
static lv_obj_t *win_ta(int nth)
{
    int seen = 0;
    return find_textarea(lv_layer_top(), nth, &seen);
}
static lv_obj_t *win_cb(int nth)
{
    int seen = 0;
    return nth_of_in(lv_layer_top(), &lv_checkbox_class, nth, &seen);
}
static lv_obj_t *win_type(void)
{
    int seen = 0;
    return nth_of_in(lv_layer_top(), &lv_dropdown_class, 0, &seen);
}
static void win_fill(int nth, const char *text)
{
    lv_obj_t *ta = win_ta(nth);
    CHECK(ta, "the window's field %d", nth);
    if (ta) lv_textarea_set_text(ta, text);
}
static int off(lv_obj_t *o) { return o && lv_obj_has_state(o, LV_STATE_DISABLED); }
static void nas_shot(const char *name)
{
    if (!g_shots) shot(name);
}

/* Storage > Network Storage: an SMB share as the guest and an NFS 4 one
 * added in the window (the type swaps the fields; Guest greys the user
 * and password; NFS 3 is refused where the kernel has none), the list
 * with their states, one edited (renamed, its password kept), one
 * removed after a question. */
static void test_nas_page(void)
{
    vigil_config_t c;
    nav_to("Network Storage");
    CHECK(find("No network storage yet", 1) && off(btn(TR(S_EDIT))) && off(btn(TR(S_REMOVE))),
          "none yet; Edit and Remove need a row");
    CHECK(!find("can be mounted", 1), "no more \"can be mounted\" lines");

    /* SMB, the guest. */
    click_btn(TR(S_ADD));
    CHECK(find("Add network storage", 0) && win_type() && lv_dropdown_get_selected(win_type()) == 0,
          "the window: SMB first");
    CHECK(find("User", 0) && find("Password", 0) && visible(win_cb(0)) && !visible(win_cb(2)) &&
              !find("Mount options", 0), "SMB: user, password, guest; no version, no options");
    win_fill(0, "office");
    win_fill(1, "10.0.0.5");
    win_fill(3, "video");
    win_fill(5, "nvr");
    click_obj(win_cb(0));
    CHECK(lv_obj_has_state(win_cb(0), LV_STATE_CHECKED) && off(win_ta(5)) && off(win_ta(6)),
          "Guest greys the user and the password");
    nas_shot("storage_nas_add_smb");
    int jobs = g_mg_jobs;
    click_btn(TR(S_TEST));
    run(800);
    CHECK(g_mg_jobs == jobs + 1 && g_mg_nas_tested.guest && !strcmp(g_mg_nas_tested.name, "office") &&
              !strcmp(g_mg_nas_tested.type, "smb") && !g_mg_nas_stored[0] && find("done", 1),
          "Test: the window's share, not saved, as a job (%s)", g_mg_nas_tested.name);
    click_btn("OK");
    run(100);
    config_get(&c);
    CHECK(!find("Add network storage", 0) && c.n_nas == 1 && !strcmp(c.nas[0].name, "office") &&
              !strcmp(c.nas[0].type, "smb") && c.nas[0].guest && !strcmp(c.nas[0].share, "video") &&
              !strcmp(c.nas[0].server, "10.0.0.5"), "saved: office, SMB guest (%d)", c.n_nas);

    /* NFS: the type swaps the fields; version 4 by default; 3 refused. */
    click_btn(TR(S_ADD));
    dd_pick(win_type(), 1);
    CHECK(visible(win_cb(2)) && visible(win_cb(3)) && find("Mount options", 0) && !find("User", 0) &&
              !visible(win_cb(0)), "NFS: the version and the options, no user, no guest");
    CHECK(win_cb(3) && lv_obj_has_state(win_cb(3), LV_STATE_CHECKED) && !lv_obj_has_state(win_cb(2), LV_STATE_CHECKED),
          "NFSv4 chosen");
    win_fill(0, "lab");
    win_fill(1, "10.0.0.6");
    win_fill(3, "/export/nvr");
    nas_shot("storage_nas_add_nfs");
    click_obj(win_cb(2));
    CHECK(lv_obj_has_state(win_cb(2), LV_STATE_CHECKED) && !lv_obj_has_state(win_cb(3), LV_STATE_CHECKED) &&
              find("CONFIG_NFS_V3", 1) && off(btn("OK")), "NFSv3: this kernel has none, said; OK refused");
    nas_shot("storage_nas_nfs3");
    click_obj(win_cb(3));
    CHECK(!find("CONFIG_NFS_V3", 1) && !off(btn("OK")), "NFSv4 again: OK");
    click_btn("OK");
    run(100);
    config_get(&c);
    CHECK(c.n_nas == 2 && !strcmp(c.nas[1].name, "lab") && !strcmp(c.nas[1].type, "nfs") && c.nas[1].nfs_version == 4,
          "saved: lab, NFS 4 (%d)", c.n_nas);

    /* FTP: no share, no guest; a port, a path, Anonymous, and what is
     * uploaded instead: Video and Snapshots, each the Schedule's channel
     * picker (every channel, All after them) and its kinds of event, a
     * box each with the Schedule's dot and name; Anonymous greys the user
     * and the password. */
    click_btn(TR(S_ADD));
    dd_pick(win_type(), 2);
    CHECK(visible(win_ta(2)) && !visible(win_ta(3)) && visible(win_ta(4)) && visible(win_ta(5)) &&
              !visible(win_cb(0)) && visible(win_cb(1)) && !visible(win_cb(2)) && visible(win_cb(4)) &&
              visible(win_cb(13)) && !find("Mount options", 0) && find("Upload video", 0) &&
              find("Upload snapshots", 0),
          "FTP: port, path, user, anonymous, uploads; no share, guest, version or options");
    lv_obj_t *all_v = find_nth(lv_layer_top(), TR(S_ALL), 0), *all_s = find_nth(lv_layer_top(), TR(S_ALL), 1);
    lv_obj_t *vrow = all_v ? lv_obj_get_parent(lv_obj_get_parent(all_v)) : NULL;
    CHECK(vrow && all_s && lv_obj_get_child_count(vrow) == (uint32_t)ui_model()->channels + 1 &&
              find_nth(lv_layer_top(), TR(S_EV_CONTINUOUS), 1) && find_nth(lv_layer_top(), TR(S_EV_POS), 1),
          "two pickers of every channel and All; the kinds of event twice");
    CHECK(!strcmp(lv_textarea_get_text(win_ta(2)), "21") && ui_chan_multi_get(vrow) &&
              lv_obj_has_state(lv_obj_get_parent(all_v), LV_STATE_CHECKED) &&
              !lv_obj_has_state(win_cb(4), LV_STATE_CHECKED) && lv_obj_has_state(win_cb(5), LV_STATE_CHECKED) &&
              lv_obj_has_state(win_cb(8), LV_STATE_CHECKED) && lv_obj_has_state(win_cb(9), LV_STATE_CHECKED) &&
              lv_obj_has_state(win_cb(13), LV_STATE_CHECKED) && !off(btn("OK")),
          "a new FTP share: port 21; every channel's event clips (not Continuous), every snapshot");
    win_fill(0, "cloud");
    win_fill(1, "10.0.0.7");
    win_fill(4, "/nvr/up");
    click_obj(win_cb(1));
    CHECK(off(win_ta(5)) && off(win_ta(6)), "Anonymous greys the user and the password");
    /* Video: All again ticks none; channels 1 and 3; Continuous on, Alarm
     * off by its name. Snapshots: Continuous off. */
    click_obj(lv_obj_get_parent(all_v));
    CHECK(!ui_chan_multi_get(vrow) && !lv_obj_has_state(lv_obj_get_parent(all_v), LV_STATE_CHECKED),
          "All when every channel is: none");
    click_obj(lv_obj_get_child(vrow, 0));
    click_obj(lv_obj_get_child(vrow, 2));
    CHECK(ui_chan_multi_get(vrow) == 5u && lv_obj_has_state(lv_obj_get_parent(all_s), LV_STATE_CHECKED),
          "video: channels 1 and 3 (%llx); the snapshots' still all", (unsigned long long)ui_chan_multi_get(vrow));
    click_obj(win_cb(4));
    click_obj(find_nth(lv_layer_top(), TR(S_EV_ALARM), 0));
    click_obj(win_cb(9));
    CHECK(lv_obj_has_state(win_cb(4), LV_STATE_CHECKED) && !lv_obj_has_state(win_cb(6), LV_STATE_CHECKED) &&
              !lv_obj_has_state(win_cb(9), LV_STATE_CHECKED),
          "video Continuous on, Alarm off by a click on its name; snapshots' Continuous off");
    nas_shot("storage_nas_add_ftp");
    jobs = g_mg_jobs;
    click_btn(TR(S_TEST));
    run(200);
    CHECK(g_mg_jobs == jobs + 1 && !strcmp(g_mg_nas_tested.type, "ftp") && g_mg_nas_tested.anonymous &&
              g_mg_nas_tested.port == 21 && !strcmp(g_mg_nas_tested.path, "/nvr/up"),
          "Test: the FTP share in the window (%s)", g_mg_nas_tested.type);
    click_btn("OK");
    run(100);
    config_get(&c);
    CHECK(c.n_nas == 3 && !strcmp(c.nas[2].type, "ftp") && c.nas[2].anonymous && c.nas[2].port == 21 &&
              !strcmp(c.nas[2].path, "/nvr/up") && !strcmp(c.nas[2].video_cams, "1,3") &&
              !strcmp(c.nas[2].video_events, "continuous,motion,ai,pos") && !strcmp(c.nas[2].snap_cams, "all") &&
              !strcmp(c.nas[2].snap_events, "motion,alarm,ai,pos"),
          "saved: cloud, FTP, anonymous; video %s: %s; snapshots %s: %s", c.nas[2].video_cams,
          c.nas[2].video_events, c.nas[2].snap_cams, c.nas[2].snap_events);

    /* Edit shows it so. */
    click_text("cloud");
    click_btn(TR(S_EDIT));
    all_v = find_nth(lv_layer_top(), TR(S_ALL), 0);
    vrow = all_v ? lv_obj_get_parent(lv_obj_get_parent(all_v)) : NULL;
    CHECK(vrow && ui_chan_multi_get(vrow) == 5u && lv_obj_has_state(win_cb(4), LV_STATE_CHECKED) &&
              !lv_obj_has_state(win_cb(6), LV_STATE_CHECKED) && !lv_obj_has_state(win_cb(9), LV_STATE_CHECKED) &&
              lv_obj_has_state(win_cb(10), LV_STATE_CHECKED),
          "Edit: the FTP share's channels and kinds as saved");
    nas_shot("storage_nas_edit_ftp");
    click_btn(TR(S_CANCEL));
    run(100);

    /* The list: each with its state. */
    run(2200);
    CHECK(find("office", 0) && find("lab", 0) && find("//10.0.0.5/video", 0) && find("10.0.0.6:/export/nvr", 0) &&
              find("NFSv4", 0) && find("mounted, SMB 2.1", 0) && find("the server did not answer", 1) &&
              find("ftp://10.0.0.7/nvr/up", 0) && find("3 uploaded", 0),
          "the list: name, type, server and share, state");
    nas_shot("storage_nas");

    /* Edit office: a user instead of the guest, then renamed with the
     * password as it was ("***"): kept. */
    click_text("office");
    click_btn(TR(S_EDIT));
    CHECK(find("Edit network storage", 0) && win_ta(0) && !strcmp(lv_textarea_get_text(win_ta(0)), "office") &&
              lv_obj_has_state(win_cb(0), LV_STATE_CHECKED), "Edit: the window with office's settings");
    click_obj(win_cb(0));
    CHECK(!off(win_ta(5)) && !off(win_ta(6)), "no guest: the user and password again");
    win_fill(5, "nvr");
    win_fill(6, "Secret1");
    nas_shot("storage_nas_edit");
    click_btn("OK");
    run(100);
    config_get(&c);
    CHECK(c.n_nas == 3 && !c.nas[0].guest && !strcmp(c.nas[0].user, "nvr") && !strcmp(c.nas[0].password, "Secret1"),
          "office: the user nvr");
    click_text("office");
    click_btn(TR(S_EDIT));
    CHECK(win_ta(6) && !strcmp(lv_textarea_get_text(win_ta(6)), "***"), "the password shown as set, not itself");
    win_fill(0, "office2");
    click_btn("OK");
    run(100);
    config_get(&c);
    CHECK(c.n_nas == 3 && !strcmp(c.nas[0].name, "office2") && !strcmp(c.nas[0].password, "Secret1"),
          "renamed, its password kept: %s", c.nas[0].name);
    click_text("office2");
    click_btn(TR(S_EDIT));
    jobs = g_mg_jobs;
    click_btn(TR(S_TEST));
    run(200);
    CHECK(g_mg_jobs == jobs + 1 && !strcmp(g_mg_nas_stored, "office2") && !strcmp(g_mg_nas_tested.password, "***"),
          "Test of a saved share: its password by its saved name");
    click_btn(TR(S_CANCEL));
    run(100);

    /* Remove lab, asked first; office2 moves up, its password with it. */
    click_text("lab");
    click_btn(TR(S_REMOVE));
    CHECK(find("Remove lab?", 1), "Remove asks first");
    nas_shot("storage_nas_remove");
    click_btn(TR(S_REMOVE));
    run(100);
    config_get(&c);
    CHECK(c.n_nas == 2 && !strcmp(c.nas[0].name, "office2") && !strcmp(c.nas[0].password, "Secret1") && !find("lab", 0),
          "lab removed (%d)", c.n_nas);

    /* A mounted share can be recorded onto: a Mode of its own in Disk Manager. */
    nav_to("Disk Manager");
    run(2200);
    CHECK(disk_mode("office2") != NULL && disk_row_has("office2", "network share, SMB 2.1"),
          "Disk Manager: the mounted share, to record onto");
    if (ui_popup_is_open()) click_text("Discard");
}

/* Network > P2P: a network added in the window, a second one with a
 * server key, a client ID and off, the list with their clients' states
 * and the selected one's peers, one edited (renamed: its network's name,
 * shown as dots, kept), one removed after a question; without camex on
 * the image the page says so. */
/* Network > Webhooks: a row a hook with its last request, Test as a job,
 * Edit and Add the section's form, Remove asked first. */
static void edit_two_hooks(vigil_config_t *c)
{
    c->n_hooks = 3;
    memset(c->hooks, 0, sizeof c->hooks);
    config_hook_t h = { .enabled = 1, .method = "post", .auth = "none", .timeout = 10, .verify_tls = 1 };
    c->hooks[0] = c->hooks[1] = c->hooks[2] = h;
    snprintf(c->hooks[0].name, sizeof c->hooks[0].name, "ha");
    snprintf(c->hooks[0].url, sizeof c->hooks[0].url, "https://homeassistant.local:8123/api/webhook/vigil-alarm");
    snprintf(c->hooks[0].auth, sizeof c->hooks[0].auth, "bearer");
    snprintf(c->hooks[0].token, sizeof c->hooks[0].token, "eyJhbGciOi");
    snprintf(c->hooks[1].name, sizeof c->hooks[1].name, "nodered");
    snprintf(c->hooks[1].url, sizeof c->hooks[1].url, "http://192.168.1.20:1880/vigil?e={event}&c={camera}");
    snprintf(c->hooks[1].method, sizeof c->hooks[1].method, "get");
    snprintf(c->hooks[2].name, sizeof c->hooks[2].name, "spare");
    snprintf(c->hooks[2].url, sizeof c->hooks[2].url, "http://10.0.0.9/hook");
    c->hooks[2].enabled = 0;
}

static void test_webhooks_page(void)
{
    static vigil_config_t c;
    nav_to("Webhooks");
    CHECK(find("No webhook yet: Add one, then pick it in an alarm rule (Events > Camera events).", 1) && btn("Add webhook"),
          "Webhooks: none yet, Add");
    config_edit("hooks", edit_two_hooks);
    run(1200);
    CHECK(find("ha", 0) && find("nodered", 0) && find("spare", 0), "a row each");
    CHECK(find("HTTP 200", 1) && find("HTTP 401", 1) && find("off", 0), "its last request, spare off");
    CHECK(find("https://homeassistant.local:8123/api/webhook/", 1), "its URL");
    shot("network_webhooks");
    lv_obj_t *row = lv_obj_get_parent(find("nodered", 0));
    lv_obj_t *tb = row ? btn_in(row, "Test") : NULL;
    CHECK(tb != NULL, "nodered: Test");
    if (tb) click_obj(tb);
    run(100);
    CHECK(!strcmp(g_mg_hook_tested, "nodered"),
          "Test: a request to nodered, as a job (%s)", g_mg_hook_tested);
    run(1200);
    /* Remove spare, asked first. */
    row = lv_obj_get_parent(find("spare", 0));
    lv_obj_t *rb = row ? btn_in(row, TR(S_REMOVE)) : NULL;
    if (rb) click_obj(rb);
    run(100);
    CHECK(find("Remove the webhook spare?", 1), "Remove asks first");
    click_btn(TR(S_REMOVE));
    run(1200);
    config_get(&c);
    CHECK(c.n_hooks == 2 && !strcmp(c.hooks[1].name, "nodered") && !strcmp(c.hooks[0].token, "eyJhbGciOi") &&
              !find("spare", 0),
          "spare removed; ha's token kept (%d, %s)", c.n_hooks, c.hooks[0].token);
    /* Edit opens the section's form; Add a new item's. */
    row = lv_obj_get_parent(find("ha", 0));
    lv_obj_t *eb = row ? btn_in(row, TR(S_EDIT)) : NULL;
    if (eb) click_obj(eb);
    run(200);
    lv_obj_t *url = ta_near("URL");
    CHECK(url && !strcmp(lv_textarea_get_text(url), "https://homeassistant.local:8123/api/webhook/vigil-alarm") &&
              find("Token or password", 0),
          "Edit: ha's form");
    shot("network_webhooks_edit");
    button(BTN_RIGHT);
    run(200);
    if (ui_popup_is_open()) click_text("Discard");
    run(200);
    CHECK(btn("Add webhook") && find("nodered", 0), "back on the list");
}

/* Network > Plugins: a gateway's page, as its description has it; saving,
 * a refusal at its field, a button, another one chosen. */
static void test_plugins_page(void)
{
    fm_plugins_init();
    g_mg_plugins = 2;
    click_text("NETWORK");
    nav_to("Plugins");
    CHECK(find("Gateway", 0) && find("(v1.0)", 0) && find("online: server.example.org", 0) && find("Other", 0) &&
              find("error: others than root may write to its files", 0) && !find(SAVE, 0), "the list: each and how it does");
    nas_shot("network_plugins");
    press_btn(nth_of(&lv_switch_class, 0));
    CHECK(g_pl_saves == 1 && !g_plug[0].enabled && find("off: server.example.org", 0), "off at once");
    press_btn(nth_of(&lv_switch_class, 1));
    CHECK(find("Not saved: ", 1) && !lv_obj_has_state(nth_of(&lv_switch_class, 1), LV_STATE_CHECKED), "refused: it stays off");
    press_btn(nth_of(&lv_switch_class, 0));
    CHECK(g_pl_saves == 2 && g_plug[0].enabled, "... and on");
    snprintf(g_plug[0].version, sizeof g_plug[0].version, "1.1");
    run(1200);
    CHECK(find("(v1.1)", 0) && !find("(v1.0)", 0), "replaced meanwhile: the new version");
    snprintf(g_plug[0].version, sizeof g_plug[0].version, "1.0");
    run(1200);
    g_pl_saves = 0;
    click_text("Gateway");
    run(100);
    CHECK(find("online: server.example.org", 0) && find("203.0.113.9", 0) && !find("Other", 0) &&
              find("viewer  198.51.100.7 (Gateway relay)  4 streams", 0), "its page: its state, who is connected");
    nas_shot("network_plugin");
    lv_obj_t *port = row_ctl("Port", &lv_textarea_class), *relay = row_ctl("Relay", &lv_switch_class);
    CHECK(port && relay && visible(port), "its settings");
    press_btn(relay);
    CHECK(!visible(port), "a row that goes with a switch goes with it");
    press_btn(relay);
    CHECK(visible(port), "... and comes back");
    lv_textarea_set_text(port, "6666");
    click_text(SAVE);
    run(100);
    CHECK(!g_pl_saves && find("Port: ", 1), "refused: said with its name");
    lv_textarea_set_text(row_ctl("Port", &lv_textarea_class), "7000");
    click_text(SAVE);
    run(100);
    CHECK(g_pl_saves == 1 && !strcmp(g_plug[0].field[1].value, "7000") &&
              !strcmp(g_plug[0].field[2].value, "b") && !strcmp(g_plug[0].field[3].value, "***"),
          "saved, its password as it was");
    press_btn(button_near("Send a test", 0));
    CHECK(g_pl_press == 1, "its button");
    lv_textarea_set_text(row_ctl("Port", &lv_textarea_class), "7001");
    press_btn(button_near(LV_SYMBOL_LEFT "  Plugins", 0));
    CHECK(ui_popup_is_open(), "back with a change: asked");
    click_text("Discard");
    run(100);
    CHECK(find("(v1.0)", 0) && find("Other", 0) && g_pl_saves == 1, "the list again");
    button(BTN_RIGHT);
    CHECK(find("Main menu", 0), "back in the menu");

    /* one whose page begins with a QR code: no State row while nothing is wrong */
    g_pl_qr = 1;
    fm_plugins_init();
    g_mg_plugins = 1;
    click_text("NETWORK");
    nav_to("Plugins");
    click_text("Gateway");
    run(100);
    lv_obj_t *id = find("0123456789abcdef", 0), *on = row_ctl("Enabled", &lv_switch_class);
    CHECK(id && on && !find("online", 0) && find("online, 203.0.113.9", 0) && find("online, 203.0.113.17", 0), "its ID, its blocks");
    lv_obj_t *empty = row_ctl_in(lv_obj_get_parent(lv_obj_get_parent(lv_obj_get_parent(find("Server", 0)))), "Port", &lv_textarea_class);
    CHECK(empty && !lv_textarea_get_text(empty)[0] && !strcmp(lv_textarea_get_placeholder_text(empty), "(default)"),
          "a number left empty says so");
    int was = g_pl_saves;
    if (empty) lv_textarea_set_text(empty, "7999");
    click_text(SAVE);
    run(100);
    CHECK(g_pl_saves == was + 1 && !strcmp(g_plug[0].field[8].value, "7999") && g_plug[0].enabled, "... or set");
    empty = row_ctl("Port", &lv_textarea_class);
    CHECK(empty && lv_textarea_get_max_length(empty) == 7, "room for the longest, its minus too");
    if (empty) lv_textarea_set_text(empty, "");
    click_text(SAVE);
    run(100);
    CHECK(g_pl_saves == was + 2 && !g_plug[0].field[8].value[0], "... and empty again");
    id = find("0123456789abcdef", 0);
    on = row_ctl("Enabled", &lv_switch_class);
    lv_area_t a, b;
    if (id && on) {
        lv_obj_get_coords(id, &a);
        lv_obj_get_coords(on, &b);
        CHECK(a.y2 < b.y1, "the first block under the ID");
        lv_obj_t *code = lv_obj_get_child(lv_obj_get_parent(id), 0);
        lv_obj_get_coords(code, &b);
        CHECK(abs(a.x1 + a.x2 - b.x1 - b.x2) <= 2 && a.y1 > b.y2 && !find("ID", 0), "the ID alone, under the code's middle");
        nas_shot("network_plugin_qr");
        int w = lv_area_get_width(&b);
        press_btn(code);
        run(100);
        lv_obj_t *big = lv_obj_get_child(lv_layer_top(), -1);
        big = big && ui_popup_is_open() ? lv_obj_get_child(big, 0) : NULL;
        CHECK(big && lv_obj_get_width(big) >= 3 * w - 40, "a click: large (%d, %d)", w, big ? (int)lv_obj_get_width(big) : 0);
        nas_shot("network_plugin_qr_large");
        if (big) press_btn(big);
        run(100);
        CHECK(!ui_popup_is_open() && find("0123456789abcdef", 0), "a click closes it");
    }
    g_plug[0].state = UI_PLUGIN_ERROR;
    snprintf(g_plug[0].message, sizeof g_plug[0].message, "exit status 3");
    run(1200);
    CHECK(find("error: exit status 3", 0) != NULL, "what is wrong is said");
    button(BTN_RIGHT);

    /* Account > Groups: who may, a switch; the system account too */
    memset(g_rt, 0, sizeof g_rt);
    click_text("ACCOUNT");
    click_text("Groups");
    run(200);
    lv_obj_t *who = find("Gateway: Access from outside", 0);
    CHECK(who && find("Gateway: Test sending", 0) && find("System account", 0), "the plugins' rights");
    lv_dropdown_set_selected(nth_of(&lv_dropdown_class, 1), 1);
    lv_dropdown_set_selected(nth_of(&lv_dropdown_class, 2), 2);
    press_btn(nth_of(&lv_switch_class, 0));
    if (who) lv_obj_scroll_to_view_recursive(who, LV_ANIM_OFF);
    nas_shot("account_plugin_rights");
    CHECK(!g_rt[0][1], "not before Save");
    click_text(SAVE);
    run(100);
    CHECK(!g_rt[0][0] && g_rt[0][1] == UI_RIGHT_VIEW && g_rt[0][RT_SYS] == UI_RIGHT_FULL && g_rt[1][0] == UI_RIGHT_FULL &&
              !g_rt[1][1], "given (%d %d %d, %d %d)", g_rt[0][0], g_rt[0][1], g_rt[0][RT_SYS], g_rt[1][0], g_rt[1][1]);
    button(BTN_RIGHT);
    CHECK(find("Main menu", 0), "back in the menu, nothing asked");
    g_mg_plugins = g_pl_qr = 0;
}

static void test_p2p_page(void)
{
    vigil_config_t c;
    nav_to("P2P");
    CHECK(find("No networks yet", 1) && off(btn(TR(S_EDIT))) && off(btn(TR(S_REMOVE))) &&
              !find("not available on this image", 1), "none yet; Edit and Remove need a row");
    nas_shot("network_p2p_empty");

    click_btn(TR(S_ADD));
    CHECK(find("Add network", 0) && win_ta(2) && !strcmp(lv_textarea_get_text(win_ta(2)), "5800") && win_cb(0) &&
              lv_obj_has_state(win_cb(0), LV_STATE_CHECKED), "the window: port 5800, enabled");
    CHECK(win_ta(3) && lv_textarea_get_password_mode(win_ta(3)), "the network's name in dots");
    win_fill(0, "office");
    win_fill(1, "vpn.example.org");
    win_fill(3, "north site cameras 42");
    nas_shot("network_p2p_add");
    click_btn("OK");
    run(100);
    config_get(&c);
    CHECK(!find("Add network", 0) && c.n_p2ps == 1 && !strcmp(c.p2p[0].name, "office") &&
              !strcmp(c.p2p[0].network, "north site cameras 42") && c.p2p[0].port == 5800 && c.p2p[0].enabled,
          "saved: office (%d)", c.n_p2ps);

    /* A field the store refuses: said in the window, which stays. */
    click_btn(TR(S_ADD));
    win_fill(0, "lab");
    win_fill(1, "lab.example.org");
    win_fill(3, "lab network");
    win_fill(4, "not a key");
    click_btn("OK");
    run(100);
    CHECK(find("Add network", 0) && find("Server key:", 1), "a bad server key: said, the window stays");
    win_fill(4, "08/L44r+k5Xqrv8CCooDPTJXsbrnC/qynZNfjAYM8ws=");
    win_fill(5, "nvr-lab");
    click_btn("OK");
    run(100);
    config_get(&c);
    CHECK(c.n_p2ps == 2 && !strcmp(c.p2p[1].client_id, "nvr-lab") && c.p2p[1].server_pubkey[0], "saved: lab");
    click_btn(TR(S_ADD));
    win_fill(0, "site 2");
    win_fill(1, "10.20.0.1");
    win_fill(2, "5801");
    win_fill(3, "second site");
    click_obj(win_cb(0));
    click_btn("OK");
    run(100);
    config_get(&c);
    CHECK(c.n_p2ps == 3 && !c.p2p[2].enabled && c.p2p[2].port == 5801, "saved: site 2, off");

    run(2200);
    click_text("office");
    run(100);
    CHECK(find("connected, tun0 10.151.232.12/16", 0) && find("again in 8 s: Server lab.example.org:5800", 1) &&
              find("10.20.0.1:5801", 0) && find("off", 0), "the list: each client's state");
    CHECK(find("CAM-b (direct)", 1) && find("CAM-c (via server)", 1) && find("9C6B004CE02D", 1),
          "the selected one: client ID and peers");
    nas_shot("network_p2p");
    click_text("lab");
    run(100);
    CHECK(find("Restarts: 3", 1) && find("nvr-lab", 1), "lab's details");

    /* Edit office: renamed, the network's name left as it is. */
    click_text("office");
    click_btn(TR(S_EDIT));
    CHECK(find("Edit network", 0) && win_ta(0) && !strcmp(lv_textarea_get_text(win_ta(0)), "office") &&
              !strcmp(lv_textarea_get_text(win_ta(3)), "***"), "Edit: office's settings, the network's name as set");
    win_fill(0, "head office");
    nas_shot("network_p2p_edit");
    click_btn("OK");
    run(100);
    config_get(&c);
    CHECK(!strcmp(c.p2p[0].name, "head office") && !strcmp(c.p2p[0].network, "north site cameras 42"),
          "renamed, the network's name kept: %s", c.p2p[0].name);

    /* Remove office, asked first: lab moves up, its own name with it. */
    click_text("head office");
    click_btn(TR(S_REMOVE));
    CHECK(find("Remove head office?", 1), "Remove asks first");
    nas_shot("network_p2p_remove");
    click_btn(TR(S_REMOVE));
    run(100);
    config_get(&c);
    CHECK(c.n_p2ps == 2 && !strcmp(c.p2p[0].name, "lab") && !strcmp(c.p2p[0].network, "lab network"),
          "removed; lab's network name its own (%d)", c.n_p2ps);

    /* No camex on the image. */
    g_mg_p2p_none = 1;
    nav_to("QoS");
    if (ui_popup_is_open()) click_text("Discard");
    nav_to("P2P");
    run(2200);
    CHECK(find("not available on this image", 1) && find("camex is not on this image", 0), "no camex: said so");
    nas_shot("network_p2p_unavailable");
    g_mg_p2p_none = 0;
    schema_errors_t e = { 0 };
    config_put_json("p2p", "[]", 2, &e);
    run(1200);
}

/* Network > RTMP: none yet; a push added in the window (a channel of the
 * list, the key in dots), an address the store refuses said in the
 * window, the list with each push's state and the selected one's
 * details, Edit keeping the key, Remove asked first. */
static lv_obj_t *win_dd(int nth)
{
    int seen = 0;
    return nth_of_in(lv_layer_top(), &lv_dropdown_class, nth, &seen);
}

static void test_rtmp_page(void)
{
    vigil_config_t c;
    nav_to("RTMP");
    CHECK(find("No pushes yet", 1) && off(btn(TR(S_EDIT))) && off(btn(TR(S_REMOVE))) &&
              !find("This build has no", 1), "none yet; Edit and Remove need a row");
    nas_shot("network_rtmp_empty");

    click_btn(TR(S_ADD));
    CHECK(find("Add push", 0) && win_ta(2) && lv_textarea_get_password_mode(win_ta(2)) && win_cb(0) &&
              lv_obj_has_state(win_cb(0), LV_STATE_CHECKED) && win_dd(0) && win_dd(2) &&
              lv_dropdown_get_option_count(win_dd(0)) == (uint32_t)ui_model()->channels &&
              lv_dropdown_get_selected(win_dd(2)) == 0, "the window: every channel, the key in dots, the camera's "
          "sound, enabled");
    win_fill(0, "youtube");
    lv_dropdown_set_selected(win_dd(0), 1);
    win_fill(1, "rtmp://a.rtmp.youtube.com/live2");
    win_fill(2, "abcd-efgh-ijkl-mnop");
    nas_shot("network_rtmp_add");
    click_btn("OK");
    run(100);
    config_get(&c);
    CHECK(!find("Add push", 0) && c.n_rtmp_push == 1 && !strcmp(c.rtmp_push[0].name, "youtube") &&
              c.rtmp_push[0].channel == 2 && !strcmp(c.rtmp_push[0].key, "abcd-efgh-ijkl-mnop") &&
              !strcmp(c.rtmp_push[0].audio, "camera") && !strcmp(c.rtmp_push[0].stream, "main"),
          "saved: youtube, channel 2 (%d)", c.n_rtmp_push);

    /* An address the store refuses: said in the window, which stays. */
    click_btn(TR(S_ADD));
    win_fill(0, "lab");
    win_fill(1, "http://lab.example.org/live");
    win_fill(2, "cam1");
    lv_dropdown_set_selected(win_dd(1), 1);
    lv_dropdown_set_selected(win_dd(2), 1);
    click_btn("OK");
    run(100);
    CHECK(find("Add push", 0) && find("Server:", 1), "a server that is no rtmp://: said, the window stays");
    win_fill(1, "rtmps://lab.example.org:8443/live");
    click_btn("OK");
    run(100);
    config_get(&c);
    CHECK(c.n_rtmp_push == 2 && !strcmp(c.rtmp_push[1].stream, "sub") && !strcmp(c.rtmp_push[1].audio, "silent"),
          "saved: lab, the sub-stream with silence");
    click_btn(TR(S_ADD));
    win_fill(0, "twitch");
    win_fill(1, "rtmp://live.twitch.tv/app");
    win_fill(2, "live_123");
    lv_dropdown_set_selected(win_dd(2), 2);
    click_obj(win_cb(0));
    click_btn("OK");
    run(100);
    config_get(&c);
    CHECK(c.n_rtmp_push == 3 && !c.rtmp_push[2].enabled && !strcmp(c.rtmp_push[2].audio, "off"),
          "saved: twitch, off, no sound");

    run(2200);
    click_text("youtube");
    run(100);
    CHECK(find("live, 4520 kbit/s", 0) && find("again in 20 s: publish: NetStream.Publish.BadName", 1) &&
              find("off", 0), "the list: each push's state");
    CHECK(find("H.265 2560x1440, sound: AAC 48 kHz from G.711A", 1) && find("Sent 1.2 GB in 37 min", 1) &&
              find("12 frames dropped", 1), "the selected one: what it sends, how much, the drops");
    nas_shot("network_rtmp");
    click_text("lab");
    run(100);
    CHECK(find("Connected again: 3", 1) && find("rtmps://lab.example.org:8443/live", 1), "lab's details");

    /* Edit youtube: renamed, the key left as it is. */
    click_text("youtube");
    click_btn(TR(S_EDIT));
    CHECK(find("Edit push", 0) && win_ta(0) && !strcmp(lv_textarea_get_text(win_ta(0)), "youtube") &&
              !strcmp(lv_textarea_get_text(win_ta(2)), "***") && lv_dropdown_get_selected(win_dd(0)) == 1,
          "Edit: youtube's settings, the key as set");
    win_fill(0, "youtube main");
    nas_shot("network_rtmp_edit");
    click_btn("OK");
    run(100);
    config_get(&c);
    CHECK(!strcmp(c.rtmp_push[0].name, "youtube main") && !strcmp(c.rtmp_push[0].key, "abcd-efgh-ijkl-mnop"),
          "renamed, the key kept: %s", c.rtmp_push[0].name);

    /* Remove it, asked first: lab moves up, its own key with it. */
    click_text("youtube main");
    click_btn(TR(S_REMOVE));
    CHECK(find("Remove youtube main?", 1), "Remove asks first");
    nas_shot("network_rtmp_remove");
    click_btn(TR(S_REMOVE));
    run(100);
    config_get(&c);
    CHECK(c.n_rtmp_push == 2 && !strcmp(c.rtmp_push[0].name, "lab") && !strcmp(c.rtmp_push[0].key, "cam1"),
          "removed; lab's key its own (%d)", c.n_rtmp_push);
    schema_errors_t e = { 0 };
    config_put_json("rtmp_push", "[]", 2, &e);
    run(1200);
}

/* A checkbox whose text starts with `prefix`. */
static lv_obj_t *checkbox_of(const char *prefix)
{
    for (int i = 0;; ++i) {
        lv_obj_t *o = nth_of(&lv_checkbox_class, i);
        if (!o) return NULL;
        if (!strncmp(lv_checkbox_get_text(o), prefix, strlen(prefix))) return o;
    }
}

/* Storage > RAID on a four-bay recorder: the mirror and its members, a
 * new array of the two free disks (what it gives, asked first), the
 * mirror degraded, a disk put in the failed one's place, the rebuild's
 * progress, Delete asked first; the Disk Manager's members and array. */
static void test_raid_page(void)
{
    run(VG_DURATION_TOAST);
    move_to(W / 2, H - 1);
    run(300);
    click_text("Main menu");
    click_text("STORAGE");
    nav_to("RAID");
    run(300);
    CHECK(find("No array yet: tick two disks or more below to make one.", 0), "RAID: none yet, said so");
    shot("storage_raid_empty");
    g_raid = RAID_FX_CLEAN;
    run(2200);
    lv_obj_t *create = btn("Create array");
    CHECK(find("md0", 0) && find("RAID 1", 0) && find("clean", 0) && find("sda ok, sdb ok", 0) &&
          find("2.0 TB", 0) && !find(SAVE, 0) && create && off(create),
          "RAID: md0 clean, Create waiting for disks");
    lv_obj_t *c3 = checkbox_of("sdc"), *c4 = checkbox_of("sdd");
    CHECK(c3 && c4 && !checkbox_of("sda") && !checkbox_of("md0"), "only the free disks offered");
    CHECK(find("RAID 1 (mirror) takes 2 disks or more: 0 ticked.", 0), "what is missing said");
    shot("storage_raid");
    if (c3) click_obj(c3);
    if (c4) click_obj(c4);
    run(100);
    CHECK(find("2 disks: 2.0 TB; recording goes on while 1 of them fails.", 0) && create && !off(create),
          "two ticked: the room (the smaller) and what it survives");
    click_btn("Create array");
    run(200);
    CHECK(find("Make a RAID 1 (mirror) of sdc and sdd?", 1), "Create asks first");
    shot("storage_raid_create");
    click_btn("Create");
    run(300);
    CHECK(!strcmp(g_raid_asked, "create raid1:sdc,sdd"), "asked: %s", g_raid_asked);

    g_raid = RAID_FX_DEGRADED;
    run(2200);
    CHECK(find("degraded", 0) && find("sda ok, sdb failed", 0), "md0 degraded, sdb failed");
    shot("storage_raid_degraded");
    click_btn("Replace disk");
    run(200);
    lv_obj_t *mem = NULL, *nd = NULL;
    for (int i = 0; !nd; ++i) {
        lv_obj_t *o = nth_of(&lv_dropdown_class, i);
        if (!o) break;
        if (strstr(lv_dropdown_get_options(o), "the failed and missing ones")) mem = o;
        else if (!strncmp(lv_dropdown_get_options(o), "sdc  2.0 TB", 11)) nd = o;
    }
    CHECK(find(LV_SYMBOL_REFRESH "  Replace a disk of md0", 0) && mem && nd &&
              !strcmp(lv_dropdown_get_options(mem), "the failed and missing ones\nsda (ok)"),
          "Replace: in place of the failed one (or sda), onto a free disk");
    shot("storage_raid_replace");
    click_btn("Replace and rebuild");
    run(300);
    CHECK(!strcmp(g_raid_asked, "replace md0::sdc"), "asked: %s", g_raid_asked);

    g_raid = RAID_FX_REBUILD;
    run(2200);
    CHECK(find("rebuilding 42.5 %, 1 h 31 min left", 0) && find("sda ok, sdc rebuilding", 0),
          "the rebuild's progress");
    shot("storage_raid_rebuild");
    click_btn("Delete");
    run(200);
    CHECK(find("Delete md0? Everything on it is lost, its recordings too; sda, sdc become free disks.", 0),
          "Delete asks first");
    click_btn(TR(S_CANCEL));
    run(200);
    CHECK(!strcmp(g_raid_asked, "replace md0::sdc"), "cancelled: nothing asked");

    nav_to("Disk Manager");
    run(300);
    CHECK(find("RAID 1, 2 disks, ext4", 0) && find("WDC WD20PURZ, in md0", 0) && find("raid member", 0),
          "Disk Manager: the array as a disk, its members");
    shot("storage_disks_raid");

    /* Everything in the one list: a disk with its one partition, the
     * array (its members under it as disks), a disk of two partitions,
     * and a share; the array and the share recorded onto. */
    char *tg = config_get_json("record_targets", 0), *nas = config_get_json("nas", 0);
    static const char targets[] =
        "[{\"id\":\"main\",\"disk\":\"uuid:0b7e5d2a-61c4-4f0e-9d1a-2c3b4d5e6f70\",\"dir\":\"rec\"},"
        "{\"id\":\"md0\",\"disk\":\"uuid:6f1c2a0e-8d4b-4c55-9a8e-1b2c3d4e5f60\",\"dir\":\"rec\",\"group\":\"yard\"},"
        "{\"id\":\"office\",\"path\":\"/mnt/nas/office/rec\",\"role\":\"read-only\"}]";
    static const char share[] = "[{\"name\":\"office\",\"type\":\"smb\",\"server\":\"192.168.1.5\","
                                "\"share\":\"nvr\",\"guest\":true}]";
    schema_errors_t se = { 0 };
    CHECK(config_put_json("record_targets", targets, strlen(targets), &se) == CONFIG_OK &&
              config_put_json("nas", share, strlen(share), &se) == CONFIG_OK,
          "three recorded onto, a share: %s", se.n ? se.e[0].msg : "");
    g_fm_mixed = 1;
    nav_to("Disk Manager");
    run(2200);
    lv_obj_t *mm = disk_mode("md0"), *om = disk_mode("office");
    CHECK(mm && lv_dropdown_get_selected(mm) == 0 && disk_row_has("md0", "yard") && om &&
              lv_dropdown_get_selected(om) == 1 && disk_row_has("office", "network share, SMB 2.1") &&
              disk_row("    sdd1") && disk_row("    sdd2") && disk_mode("    sdd1") && !disk_mode("    sdd2") &&
              !disk_mode("sdb") && disk_row_has("sdb", "WDC WD20PURZ, in md0"),
          "the array recorded onto (yard), the share read only, sdd's two partitions, a member without a mode");
    shot("storage_disks_mixed");
    /* A model as long as they come: cut short in its column, the rest of
     * the row where it was. */
    g_fm_long_model = 1;
    run(2200);
    lv_obj_t *ml = disk_row("sda") ? find_in(disk_row("sda"), "WDC WD40EFZX", 1) : NULL;
    lv_obj_t *cap = disk_row("sda") ? find_in(disk_row("sda"), "4.0 TB", 0) : NULL;
    lv_area_t ma, ca;
    if (ml) lv_obj_get_coords(ml, &ma);
    if (cap) lv_obj_get_coords(cap, &ca);
    CHECK(ml && cap && lv_label_get_long_mode(ml) == LV_LABEL_LONG_DOT && ma.x2 < ca.x1,
          "a long model: shortened with dots, inside its column");
    shot("storage_disks_video");
    g_fm_long_model = 0;
    g_fm_mixed = 0;
    se = (schema_errors_t){ 0 };
    CHECK(tg && nas && config_put_json("record_targets", tg, strlen(tg), &se) == CONFIG_OK &&
              config_put_json("nas", nas, strlen(nas), &se) == CONFIG_OK,
          "back as they were: %s", se.n ? se.e[0].msg : "");
    free(tg);
    free(nas);
    g_raid = RAID_FX_OFF;
    if (ui_popup_is_open()) click_text("Discard");
}

static void test_storage_pages(void)
{
    run(VG_DURATION_TOAST);
    move_to(W / 2, H - 1);
    run(300);
    click_text("Main menu");
    click_text("STORAGE");
    CHECK(find("When the disk is full", 0) && !find("Segment length (min)", 0) && !find("Recording directory", 0) &&
              !find("Record onto the root filesystem", 0) && !find("/mnt/sda1/rec", 1) && !find("Pool:", 1) &&
              !find("Recording:", 1),
          "STORAGE: Basic, settings only: no directory, no root filesystem, no status, no segment length (local "
          "inputs go into the pool too)");
    shot("storage_basic");
    vigil_config_t c;
    config_get(&c);
    int seg_was = c.record.segment;
    lv_obj_t *dd = NULL;
    for (lv_obj_t *o = lv_obj_get_parent(find("When the disk is full", 0)); o && !dd;) {
        for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
            lv_obj_t *c = lv_obj_get_child(o, (int32_t)i);
            lv_obj_t *box = lv_obj_get_child_count(c) ? lv_obj_get_child(c, 0) : NULL;
            if (box && lv_obj_get_child_count(box) && lv_obj_check_type(lv_obj_get_child(box, 0), &lv_dropdown_class))
                dd = lv_obj_get_child(box, 0);
        }
        break;
    }
    CHECK(dd != NULL, "the on_full drop-down");
    if (dd) lv_dropdown_set_selected(dd, 1);
    click_text(SAVE);
    run(100);
    config_get(&c);
    CHECK(c.record.segment == seg_was && !strcmp(c.record.on_full, "stop"),
          "saved: on_full %s, segment as it was (%d s)", c.record.on_full, c.record.segment);
    /* Block size: the segments' length (Time, minutes) or size (Size,
     * megabytes, record.block_mb); the number shown is the drop-down's;
     * the pool's chunk_mb is not on the page and stays. */
    lv_obj_t *bl = find("Block size", 0), *bbox = NULL, *bdd = NULL, *bmb = NULL, *bmin = NULL;
    if (bl) bbox = lv_obj_get_child(lv_obj_get_child(lv_obj_get_parent(bl), 1), 0);
    if (bbox) {
        int seen = 0;
        bdd = nth_of_in(bbox, &lv_dropdown_class, 0, &seen);
        seen = 0;
        bmb = nth_of_in(bbox, &lv_textarea_class, 0, &seen);
        seen = 0;
        bmin = nth_of_in(bbox, &lv_textarea_class, 1, &seen);
    }
    int chunk_was = c.record.chunk_mb;
    CHECK(bdd && bmb && bmin && lv_dropdown_get_selected(bdd) == 0 && !strcmp(lv_textarea_get_text(bmin), "60") &&
              lv_obj_is_visible(bmin) && !lv_obj_is_visible(bmb) && find("min", 0) && !find("Chunk size", 0),
          "Block size: Time, 60 min shown, the megabytes hidden, no chunk size");
    dd_pick(bdd, 1);
    CHECK(bmb && lv_obj_is_visible(bmb) && !lv_obj_is_visible(bmin) && !strcmp(lv_textarea_get_text(bmb), "1024"),
          "Size: 1024 MB shown, the minutes hidden");
    if (bmb) lv_textarea_set_text(bmb, "512");
    shot("storage_basic_block_size");
    click_text(SAVE);
    run(100);
    config_get(&c);
    CHECK(!strcmp(c.record.block, "size") && c.record.block_mb == 512 && c.record.block_min == 60 &&
              c.record.chunk_mb == chunk_was,
          "saved: block %s, %d MB, chunk_mb %d kept", c.record.block, c.record.block_mb, c.record.chunk_mb);
    if ((bl = find("Block size", 0))) bbox = lv_obj_get_child(lv_obj_get_child(lv_obj_get_parent(bl), 1), 0);
    if (bl && bbox) {
        int seen = 0;
        dd_pick(nth_of_in(bbox, &lv_dropdown_class, 0, &seen), 0);
        seen = 0;
        bmin = nth_of_in(bbox, &lv_textarea_class, 1, &seen);
        if (bmin) lv_textarea_set_text(bmin, "15");
    }
    click_text(SAVE);
    run(100);
    config_get(&c);
    CHECK(!strcmp(c.record.block, "time") && c.record.block_min == 15 && c.record.block_mb == 512,
          "Time again: %d min, the size kept for later (%d)", c.record.block_min, c.record.block_mb);
    if ((bl = find("Block size", 0))) bbox = lv_obj_get_child(lv_obj_get_child(lv_obj_get_parent(bl), 1), 0);
    if (bl && bbox) {
        int seen = 0;
        if ((bmb = nth_of_in(bbox, &lv_textarea_class, 0, &seen))) lv_textarea_set_text(bmb, "1024");
        seen = 0;
        if ((bmin = nth_of_in(bbox, &lv_textarea_class, 1, &seen))) lv_textarea_set_text(bmin, "60");
    }
    click_text(SAVE);
    run(100);
    config_get(&c);
    CHECK(c.record.block_mb == 1024 && c.record.block_min == 60, "back to 60 min, 1024 MB");

    nav_to("Schedule");
    lv_obj_t *grid = sched_grid();
    CHECK(grid && find(TR(S_RECORD), 0) && find(TR(S_SNAPSHOT), 0) && find(TR(S_EV_POS), 0) &&
              !find("Record sub-stream too", 1),
          "Schedule: the grid, Record and Snapshot tabs, the kinds' legend, no sub-stream switch");
    /* All after the channels. */
    lv_obj_t *all = find(TR(S_ALL), 0), *sq1 = chan_sq("1", 0);
    lv_obj_t *pick_row = sq1 ? lv_obj_get_parent(sq1) : NULL;
    CHECK(all && pick_row && lv_obj_get_parent(lv_obj_get_parent(all)) == pick_row && lv_obj_get_index(sq1) == 0 &&
              lv_obj_get_index(lv_obj_get_parent(all)) == (int32_t)lv_obj_get_child_count(pick_row) - 1,
          "All is the last of the channels");
    click_text(TR(S_ERASE));
    if (grid) drag_row(grid, 5, 0, 0, 47);
    click_text(TR(S_DRAW));
    if (grid) drag_row(grid, 5, 1, 0, 47);
    if (grid) drag_row(grid, 5, 3, 16, 31);
    shot("storage_schedule");
    click_text(SAVE);
    run(100);
    config_get(&c);
    const config_sched_t *ec = sched_entry(&c, 1, "record", "continuous"), *em = sched_entry(&c, 1, "record", "motion"),
                         *ei = sched_entry(&c, 1, "record", "ai");
    CHECK(c.n_schedules == 3 && ec && strspn(sday(ec, 5), "-") == 48 && strspn(sday(ec, 0), "C") == 48 && em &&
              strspn(sday(em, 5), "M") == 48 && strspn(sday(em, 0), "-") == 48 && ei && sday(ei, 5)[16] == 'I' &&
              sday(ei, 5)[15] == '-',
          "saved: CAM1's Saturday not continuous, motion all day, AI 08:00-16:00 (%d entries)", c.n_schedules);
    /* The day last painted (Saturday) to every day: Copy's day follows the
     * painting, the kinds' list sits after it. */
    lv_obj_t *copy_btn = find(TR(S_COPY_DAY), 1), *acts = copy_btn ? lv_obj_get_parent(lv_obj_get_parent(copy_btn)) : NULL;
    int seen_dd = 0;
    lv_obj_t *day_dd = acts ? nth_of_in(acts, &lv_dropdown_class, 0, &seen_dd) : NULL;
    seen_dd = 0;
    lv_obj_t *kind_dd = acts ? nth_of_in(acts, &lv_dropdown_class, 1, &seen_dd) : NULL;
    CHECK(day_dd && kind_dd && lv_dropdown_get_selected(day_dd) == 5 && lv_dropdown_get_selected(kind_dd) == 0,
          "Copy's day is the day last painted (Saturday), the kinds' list on Continuous");
    click_text(TR(S_COPY_DAY));
    click_text(SAVE);
    run(100);
    config_get(&c);
    em = sched_entry(&c, 1, "record", "motion");
    CHECK(c.n_schedules == 2 && !sched_entry(&c, 1, "record", "continuous") && em && strspn(sday(em, 0), "M") == 48 &&
              strspn(sday(em, 6), "M") == 48,
          "Copy the day: motion and AI every day, no continuous row (%d)", c.n_schedules);
    /* Always and Clear on one kind: Motion, the other rows as they are. */
    if (kind_dd) dd_pick(kind_dd, 1);
    click_text(TR(S_CLEAR));
    click_text(SAVE);
    run(100);
    config_get(&c);
    ei = sched_entry(&c, 1, "record", "ai");
    CHECK(!sched_entry(&c, 1, "record", "motion") && ei && sday(ei, 2)[16] == 'I',
          "Clear on Motion: the motion rows empty, AI kept");
    click_text(TR(S_ALWAYS));
    click_text(SAVE);
    run(100);
    config_get(&c);
    em = sched_entry(&c, 1, "record", "motion");
    CHECK(em && strspn(sday(em, 0), "M") == 48 && strspn(sday(em, 6), "M") == 48 && sched_entry(&c, 1, "record", "ai"),
          "Always on Motion: motion all week, AI kept");
    if (kind_dd) dd_pick(kind_dd, 5);
    click_text(TR(S_CLEAR));
    click_text(SAVE);
    run(100);
    config_get(&c);
    ec = sched_entry(&c, 1, "record", "continuous");
    CHECK(c.n_schedules == 1 && ec && strspn(sday(ec, 3), "-") == 48, "Clear on All events: an empty week, never recording");
    if (kind_dd) dd_pick(kind_dd, 0);
    click_text(TR(S_ALWAYS));
    click_text(SAVE);
    run(100);
    config_get(&c);
    CHECK(c.n_schedules == 0, "Always on an empty week: continuous, no entry needed (%d)", c.n_schedules);
    /* The event rows' seconds before and after an event. */
    lv_obj_t *pre = textarea(0), *post = textarea(1);
    CHECK(find("Before an event (s)", 0) && find("After it ends (s)", 0) && pre && post &&
              !strcmp(lv_textarea_get_text(pre), "5") && !strcmp(lv_textarea_get_text(post), "10"),
          "Schedule: pre_s 5 and post_s 10 shown");
    if (pre && post) {
        lv_textarea_set_text(pre, "8");
        lv_textarea_set_text(post, "30");
    }
    click_text(SAVE);
    run(100);
    config_get(&c);
    CHECK(c.record.pre_s == 8 && c.record.post_s == 30 && c.n_schedules == 0, "saved: pre_s %d, post_s %d",
          c.record.pre_s, c.record.post_s);
    /* Back to the defaults: the event search's Play and Back up use them. */
    if ((pre = textarea(0)) && (post = textarea(1))) {
        lv_textarea_set_text(pre, "5");
        lv_textarea_set_text(post, "10");
    }
    click_text(SAVE);
    run(100);
    config_get(&c);
    CHECK(c.record.pre_s == 5 && c.record.post_s == 10, "back to pre_s 5, post_s 10");
    /* The Snapshot tab: the same grid, empty by default, its own interval. */
    click_text(TR(S_SNAPSHOT));
    CHECK(!find("Before an event (s)", 0) && find(TR(S_SNAP_EVERY), 0), "Snapshot tab: the interval, no pre/post");
    if (grid) drag_row(grid, 0, 3, 0, 47);
    lv_obj_t *every = textarea(2);
    if (every) lv_textarea_set_text(every, "30");
    shot("storage_schedule_snapshot");
    click_text(SAVE);
    run(100);
    config_get(&c);
    ei = sched_entry(&c, 1, "snapshot", "ai");
    CHECK(c.n_schedules == 1 && ei && strspn(sday(ei, 0), "I") == 48 && strspn(sday(ei, 1), "-") == 48 &&
              c.snapshot.interval == 30,
          "saved: CAM1's Snapshot week, AI on Monday; a picture every %d s", c.snapshot.interval);
    /* All: what is drawn is every channel's, those without a camera too. */
    lv_obj_t *sq2 = chan_sq("2", 0);
    CHECK(sq2 && dimmed(sq2) && chan_sq("1", 0) && !dimmed(chan_sq("1", 0)) && !find("CAM1: B", 0) &&
              !find("no camera yet", 1),
          "Schedule: channel 2 (no camera) offered, dimmed; the squares alone, no name after them");
    if (all) click_obj(all);
    if (grid) drag_row(grid, 1, 1, 0, 47);
    click_text(SAVE);
    run(100);
    config_get(&c);
    int nch = ui_model()->channels, every_ch = 1;
    for (int ch = 1; ch <= nch; ++ch) {
        const config_sched_t *m = sched_entry(&c, ch, "snapshot", "motion"), *a = sched_entry(&c, ch, "snapshot", "ai");
        every_ch &= m && strspn(sday(m, 1), "M") == 48 && a && strspn(sday(a, 0), "I") == 48;
    }
    CHECK(nch >= 2 && every_ch && c.n_schedules == 2 * nch,
          "All: CAM1's week with Tuesday's motion, every channel's (%d entries, %d channels)", c.n_schedules, nch);
    if (kind_dd) dd_pick(kind_dd, 5);  /* every kind's rows */
    click_text(TR(S_CLEAR));
    if (kind_dd) dd_pick(kind_dd, 0);
    if (every) lv_textarea_set_text(every, "60");
    click_text(SAVE);
    run(100);
    config_get(&c);
    CHECK(c.n_schedules == 0 && c.snapshot.interval == 60, "All cleared: no Snapshot week anywhere (%d)",
          c.n_schedules);
    if (sq1) click_obj(sq1);
    click_text(TR(S_RECORD));

    /* Record Mode, after Schedule: a column per channel and All. */
    nav_to(TR(S_RECORD_MODE));
    lv_obj_t *rmt = rm_table();
    CHECK(rmt != NULL && find("Auto: recorded by", 1), "Record Mode: its table");
    int ncols = nch + 1;
    char url0[700];
    snprintf(url0, sizeof url0, "%s", cam_s(&c.cameras[0].addr));
    if (rmt) {
        rm_click(rmt, ncols, 2, 3);          /* channel 2's sub stream: Auto, before its camera */
        rm_click(rmt, ncols, 1, 7);          /* CAM1's snapshots: Off */
        rm_click(rmt, ncols, 0, 1);          /* every main stream: Manual */
    }
    shot("storage_record_mode");
    click_text(SAVE);
    run(100);
    config_get(&c);
    int manual = c.n_cameras >= 2;
    for (int i = 0; i < c.n_cameras; ++i) manual &= !strcmp(c.cameras[i].record_main, "manual");
    CHECK(manual && !c.cameras[1].addr.protocol[0] && !strcmp(c.cameras[1].record_sub, "auto") &&
              !strcmp(c.cameras[0].record_sub, "stop") && !strcmp(c.cameras[0].snapshots, "off") &&
              !strcmp(c.cameras[1].snapshots, "on") && !strcmp(cam_s(&c.cameras[0].addr), url0),
          "saved: every main stream manual, channel 2's sub stream auto in its empty slot, CAM1's snapshots off, "
          "its login kept (%d slots)", c.n_cameras);
    /* With the keyboard: the arrows over the table, Space chooses. */
    int kbd = pipe(g_kbd) == 0;                 /* a keyboard, for this */
    if (kbd) {
        fcntl(g_kbd[0], F_SETFL, O_NONBLOCK);
        input_evdev_attach_keyboard(g_kbd[0], "test keyboard");
        run(50);
    }
    if (rmt && kbd) {
        lv_group_focus_obj(rmt);
        key(KEY_DOWN);                      /* from the last click (All, Manual) down to Stop */
        key(KEY_SPACE);                     /* every main stream: Stop */
        key(KEY_UP);
        key(KEY_UP);
        key(KEY_RIGHT);
        key(KEY_SPACE);                     /* CAM1's main stream: Auto */
    }
    if (kbd) {
        close(g_kbd[1]);
        g_kbd[1] = -1;
        run(200);
    }
    click_text(SAVE);
    run(100);
    config_get(&c);
    CHECK(!strcmp(c.cameras[0].record_main, "auto") && c.n_cameras >= 2 && !strcmp(c.cameras[1].record_main, "stop"),
          "keyboard: CAM1 auto, the rest stop (%s, %s)", c.cameras[0].record_main,
          c.n_cameras >= 2 ? c.cameras[1].record_main : "");
    /* Back to the defaults, every channel, as the tests after this expect. */
    if (rmt) {
        rm_click(rmt, ncols, 0, 0);
        rm_click(rmt, ncols, 0, 5);
        rm_click(rmt, ncols, 0, 6);
    }
    click_text(SAVE);
    run(100);
    config_get(&c);
    int defaults = 1;
    for (int i = 0; i < c.n_cameras; ++i)
        defaults &= !strcmp(c.cameras[i].record_main, "auto") && !strcmp(c.cameras[i].record_sub, "stop") &&
                    !strcmp(c.cameras[i].snapshots, "on");
    CHECK(defaults && c.n_schedules == 0, "every channel back to Auto, Stop, On (%d schedule entries)",
          c.n_schedules);

    nav_to("Disk Manager");
    CHECK(disk_row("sda") && disk_row_has("sda", "WDC WD10PURZ, exfat") && disk_row_has("sda", "recording") &&
              disk_row("sdb") && disk_row_has("sdb", "SanDisk Ultra (USB), vfat") && !disk_row("    sda1") &&
              !find(SAVE, 0) && find("1.0 TB", 0),
          "Disk Manager: a row a disk (its one partition on it), their states, nothing to save");
    shot("storage_disks");
    /* Estimated depth, under the list: each channel recorded, the total,
     * the group's days. */
    lv_obj_t *dep = find("Estimated depth", 0);
    CHECK(dep && find("D01-Gate", 0) && find("main + sub", 0) && find("4.6", 0) && find("no video", 0) &&
              find("Total", 0) && find("14 days", 0) && find("980.0 GB", 0),
          "Disk Manager: Estimated depth, CAM1 4.6 Mbit/s, CAM4 no video, 14 days on main");
    if (dep) lv_obj_scroll_to_view_recursive(dep, LV_ANIM_OFF);
    run(100);
    shot("storage_disks_depth");
    /* sdb's Format: the whole disk, a warning naming it and a red button. */
    lv_obj_t *fmt = btn_in(disk_row("sdb") ? disk_row("sdb") : lv_screen_active(), TR(S_FORMAT));
    CHECK(fmt != NULL, "sdb has a Format button");
    int x, y;
    if (fmt) {
        center_of(fmt, &x, &y);
        click_at(x, y);
    }
    lv_obj_t *go = find(LV_SYMBOL_TRASH "  Format the disk", 0);
    lv_obj_t *cancel = btn("Cancel"), *q = find("Format sdb?", 1);
    int seen_ta = 0;
    CHECK(q && find("SanDisk Ultra, 31.9 GB. Everything on it is erased", 1) && go &&
              !lv_obj_has_state(lv_obj_get_parent(go), LV_STATE_DISABLED) &&
              !find_textarea(lv_obj_get_parent(q), 0, &seen_ta),
          "the question: the disk named, a red Format, no name to type");
    CHECK(cancel && lv_obj_has_state(cancel, LV_STATE_FOCUSED), "Cancel has the focus");
    shot("storage_format");
    if (go) {
        center_of(go, &x, &y);
        click_at(x, y);
    }
    run(1000);
    run(2200);
    CHECK(g_mg_formatted && disk_row_has("sdb", "mounted") && disk_row_has("sdb", "SanDisk Ultra (USB), ext4"),
          "formatted: mounted, ext4");
    test_rec_targets();
    g_mg_formatted = 0;

    /* Health leads to the disk's SMART: sdb's, by the keyboard. */
    lv_obj_t *hl = NULL;
    for (int k = 0; disk_row("sdb") && !hl; ++k) {
        lv_obj_t *l = find_nth(disk_row("sdb"), "-", k);
        if (!l) break;
        if (lv_obj_has_flag(l, LV_OBJ_FLAG_CLICKABLE)) hl = l;
    }
    CHECK(hl && lv_obj_has_flag(hl, LV_OBJ_FLAG_CLICKABLE) && lv_obj_get_group(hl),
          "Disk Manager: sdb's health a link, in the keyboard's order");
    if (pipe(g_kbd) == 0) {                     /* a keyboard, for this */
        fcntl(g_kbd[0], F_SETFL, O_NONBLOCK);
        input_evdev_attach_keyboard(g_kbd[0], "test keyboard");
    }
    run(50);
    if (hl) {
        lv_group_focus_obj(hl);
        key(KEY_ENTER);
    }
    run(1500);
    close(g_kbd[1]);
    g_kbd[1] = -1;
    run(200);
    lv_obj_t *mdd = nth_of(&lv_dropdown_class, 0);
    CHECK(find("SMART not available", 1) && mdd && lv_dropdown_get_selected(mdd) == 1,
          "Enter on it: Disk Maintenance, sdb chosen, its SMART");
    nav_to("Disk Manager");
    run(2200);
    hl = disk_row("sda") ? find_in(disk_row("sda"), "warning", 0) : NULL;
    if (hl) click_obj(hl);
    run(1500);
    mdd = nth_of(&lv_dropdown_class, 0);
    CHECK(hl && find(LV_SYMBOL_WARNING "  Warning", 0) && mdd && lv_dropdown_get_selected(mdd) == 0,
          "sda's warning clicked: its SMART");

    /* Disk Maintenance: SMART of sda, the verdict and the highlighted rows. */
    nav_to("Disk Maintenance");
    run(1500);
    CHECK(find(LV_SYMBOL_WARNING "  Warning", 0) && find("24 reallocated sectors", 1) &&
          find("WD-WCC4J5HZ3V7K", 0) && find("Current pending sectors", 0) && find("Usually the cable", 1) &&
          !find(SAVE, 0), "SMART: the verdict, the identity, the attributes");
    lv_obj_t *pend = find("Current pending sectors", 0);
    CHECK(pend && lv_obj_get_style_bg_opa(lv_obj_get_parent(pend), 0) > 0, "the pending row is highlighted");
    CHECK(find("Aborted by host", 0) && find("Last: Completed without error (Short)", 0), "the self-test log");
    shot("storage_maint");
    click_text("Short test (2 min)");
    CHECK(g_mg_selftest == 1, "a short self-test asked for");
    /* The surface scan of sda, recorded onto: Start asks whether
     * recording onto it pauses for the scan; Cancel focused. */
    click_text("Surface scan");
    CHECK(find("No scan yet", 0) && find(LV_SYMBOL_PLAY "  Start", 0) && find("Start asks whether recording", 1),
          "Surface scan: nothing yet; the question announced");
    click_text(LV_SYMBOL_PLAY "  Start");
    run(200);
    lv_obj_t *qc = btn_in(lv_layer_top(), "Cancel");
    CHECK(find("sda is recorded onto. Pause recording onto it during the read?", 1) &&
              find("NOT RECORDED meanwhile (no other disk in the group): CAM1, CAM4.", 1) && qc && lv_obj_has_state(qc, LV_STATE_FOCUSED) &&
              g_mg_scan.state != UI_SCAN_RUNNING,
          "the question: pause or keep recording, which cameras stop; Cancel focused, nothing started");
    shot("storage_maint_pause_question");
    click_btn("Pause recording");
    run(1200);
    CHECK(g_mg_scan.state == UI_SCAN_RUNNING && (g_mg_scan_flags & UI_SCAN_PAUSE_REC) && find("Read of sda", 1) &&
              find("37.0%", 1) && find(LV_SYMBOL_PAUSE "  Pause", 0) && find("Bad blocks (LBA ranges):", 1) &&
              find("Recording onto sda is paused for the scan", 1),
          "a read under way, recording onto sda paused for it: %s", g_mg_scan.msg);
    shot("storage_maint_scan");
    click_text(LV_SYMBOL_PAUSE "  Pause");
    run(1200);
    CHECK(g_mg_scan.state == UI_SCAN_PAUSED && find(LV_SYMBOL_PLAY "  Resume", 0), "paused");
    click_text(LV_SYMBOL_PLAY "  Resume");
    click_text(LV_SYMBOL_STOP "  Stop");
    run(1200);
    CHECK(g_mg_scan.state == UI_SCAN_STOPPED && find(LV_SYMBOL_PLAY "  Start", 0) && find("stopped", 1),
          "stopped: Start again");
    /* Leaving and coming back: a scan under way opens on its map; the
     * Disk Manager shows it too. */
    fm_scan_fixture(UI_SCAN_READ, "sda", UI_SCAN_RUNNING, 740);
    nav_to("Disk Manager");
    run(2200);
    CHECK(find("Surface scan (Read) of sda under way: 37.0%, 2 bad ranges", 1) && find("scanning", 0),
          "Disk Manager: the scan");
    nav_to("Disk Maintenance");
    run(1200);
    CHECK(find(LV_SYMBOL_STOP "  Stop", 0) && find("Read of sda", 1), "back on the scan under way");
    click_text(LV_SYMBOL_STOP "  Stop");
    run(1200);
    /* Write of sda, recorded onto: the warning says recording stops,
     * which cameras stop with it, that it is unmounted first. */
    lv_obj_t *wmode = NULL;
    for (int i = 0; !wmode; ++i) {
        lv_obj_t *o = nth_of(&lv_dropdown_class, i);
        if (!o) break;
        if (strstr(lv_dropdown_get_options(o), "Write")) wmode = o;
    }
    if (wmode) {
        lv_dropdown_set_selected(wmode, UI_SCAN_WRITE);
        lv_obj_send_event(wmode, LV_EVENT_VALUE_CHANGED, NULL);
    }
    lv_obj_t *cmp = nth_of(&lv_checkbox_class, 0);
    CHECK(cmp && lv_obj_has_state(cmp, LV_STATE_CHECKED) && find("Read back and compare", 1),
          "Write: read back and compare, ticked");
    click_text(LV_SYMBOL_PLAY "  Start");
    lv_obj_t *wcancel = btn("Cancel");
    CHECK(find("Recording onto it stops now. NOT RECORDED meanwhile (no other disk in the group): CAM1, CAM4.", 1) &&
              find("It is unmounted first.", 1) && find("no filesystem", 1) && wcancel &&
              lv_obj_has_state(wcancel, LV_STATE_FOCUSED), "the write of a disk recorded onto, said in full");
    shot("storage_maint_write_recorded");
    if (wcancel) click_obj(wcancel);
    run(100);
    /* Write: sdb, the question names it; read-back unticked. */
    lv_obj_t *ddisk = NULL;
    for (int i = 0; !ddisk; ++i) {
        lv_obj_t *o = nth_of(&lv_dropdown_class, i);
        if (!o) break;
        if (strstr(lv_dropdown_get_options(o), "sdb")) ddisk = o;
    }
    CHECK(ddisk != NULL, "the disk drop-down");
    if (ddisk) {
        lv_dropdown_set_selected(ddisk, 1);
        lv_obj_send_event(ddisk, LV_EVENT_VALUE_CHANGED, NULL);
    }
    run(1200);
    lv_obj_t *mode = NULL;
    for (int i = 0; !mode; ++i) {
        lv_obj_t *o = nth_of(&lv_dropdown_class, i);
        if (!o) break;
        if (strstr(lv_dropdown_get_options(o), "Write")) mode = o;
    }
    CHECK(mode != NULL, "the mode drop-down");
    if (mode) {
        lv_dropdown_set_selected(mode, UI_SCAN_WRITE);
        lv_obj_send_event(mode, LV_EVENT_VALUE_CHANGED, NULL);
    }
    cmp = nth_of(&lv_checkbox_class, 0);
    if (cmp) {
        lv_obj_remove_state(cmp, LV_STATE_CHECKED);
        lv_obj_send_event(cmp, LV_EVENT_VALUE_CHANGED, NULL);
    }
    click_text(LV_SYMBOL_PLAY "  Start");
    lv_obj_t *erase = find(LV_SYMBOL_TRASH "  Erase and test", 0);
    CHECK(find("Erase this disk and test it?", 1) && find("SanDisk Ultra, serial unknown", 1) && erase &&
          !lv_obj_has_state(lv_obj_get_parent(erase), LV_STATE_DISABLED), "the write question: a red button");
    shot("storage_maint_write");
    if (erase) {
        int ex, ey;
        center_of(erase, &ex, &ey);
        click_at(ex, ey);
    }
    run(1200);
    CHECK(g_mg_scan.state == UI_SCAN_RUNNING && g_mg_scan.mode == UI_SCAN_WRITE && find("Write of sdb", 1) &&
              !(g_mg_scan_flags & UI_SCAN_COMPARE) && g_mg_scan.passes == 1 && find("the map: write times", 1),
          "write under way, one pass: the map is the writes'");
    shot("storage_maint_write_map");
    fm_scan_stop();
    snprintf(g_mg_scan.msg, sizeof g_mg_scan.msg, "write of sdb stopped: 0 errors in 0 bad ranges, 2 slow (>= 150 "
             "ms). It has no filesystem now: format it to record onto it");
    run(1200);
    CHECK(find("Format it in Disk Manager", 1) && find("no filesystem now", 1), "the next step offered");
    click_text("SMART");
    run(1200);
    CHECK(find("SMART not available", 1) && find("A USB stick or a memory card", 1), "sdb: no SMART, said so");
    memset(&g_mg_scan, 0, sizeof g_mg_scan);

    nav_to("Disk Quota");
    CHECK(find(TR(S_NO_QUOTAS), 0) && btn(TR(S_ADD_QUOTA)) && !find("Recorded too", 0) &&
              !find("Sub-streams' share (%)", 0), "Disk Quota: no quotas yet, no sub-streams' section");
    /* A quota of CAM1 and channel 2 (no camera yet): 50 GB of main streams, 5 of sub-streams. */
    click_btn(TR(S_ADD_QUOTA));
    run(100);
    lv_obj_t *qn = textarea(0), *qgb = textarea(1), *qsgb = textarea(3);
    CHECK(qn && !strcmp(lv_textarea_get_text(qn), "quota1") && qgb && qsgb && find(TR(S_NEW_QUOTA), 0),
          "Add quota: the editor, named quota1");
    if (qn) lv_textarea_set_text(qn, "front");
    if (qgb) lv_textarea_set_text(qgb, "50");
    if (qsgb) lv_textarea_set_text(qsgb, "5");
    lv_obj_t *q1 = chan_sq("1", 0), *q2 = chan_sq("2", 0);
    if (q1) click_obj(q1);
    if (q2) click_obj(q2);
    CHECK(q2 && dimmed(q2) && lv_obj_has_state(q2, LV_STATE_CHECKED),
          "channel 2, without a camera, offered (dimmed) and chosen");
    shot("storage_quota_edit");
    click_btn(TR(S_DONE));
    run(100);
    CHECK(find("front", 0) && find("1, 2", 0) && find("50 GB", 0) && find("5 GB", 0), "Done: front in the list");
    click_text(SAVE);
    run(100);
    config_get(&c);
    CHECK(c.n_quotas == 1 && !strcmp(c.quota[0].name, "front") && !strcmp(c.quota[0].cameras, "1,2") &&
              c.quota[0].max_gb == 50 && !c.quota[0].max_days && c.quota[0].sub_max_gb == 5,
          "saved: front [%s] 50 GB, sub 5 GB (%d)", c.n_quotas ? c.quota[0].cameras : "", c.n_quotas);
    /* A second one takes channel 2 over: a channel is in one quota. */
    click_btn(TR(S_ADD_QUOTA));
    run(100);
    if ((qn = textarea(0))) lv_textarea_set_text(qn, "back");
    if (textarea(2)) lv_textarea_set_text(textarea(2), "30");
    if ((q2 = chan_sq("2", 0))) click_obj(q2);
    click_btn(TR(S_DONE));
    run(100);
    shot("storage_quota");
    click_text(SAVE);
    run(100);
    config_get(&c);
    CHECK(c.n_quotas == 2 && !strcmp(c.quota[0].cameras, "1") && !strcmp(c.quota[1].name, "back") &&
              !strcmp(c.quota[1].cameras, "2") && c.quota[1].max_days == 30,
          "saved: channel 2 moved to back (front [%s], back [%s])", c.n_quotas ? c.quota[0].cameras : "",
          c.n_quotas > 1 ? c.quota[1].cameras : "");
    /* Remove asks first. */
    lv_obj_t *rm = disk_row("back") ? btn_in(disk_row("back"), TR(S_REMOVE)) : NULL;
    for (int k = 0; !rm; ++k) {
        lv_obj_t *l = find_nth(lv_screen_active(), "back", k);
        if (!l) break;
        rm = btn_in(lv_obj_get_parent(l), TR(S_REMOVE));
    }
    CHECK(rm != NULL, "back has Remove");
    if (rm) click_obj(rm);
    run(100);
    CHECK(find("Remove the quota back?", 1), "Remove asks first");
    click_btn(TR(S_REMOVE));
    run(100);
    click_text(SAVE);
    run(100);
    config_get(&c);
    CHECK(c.n_quotas == 1 && !strcmp(c.quota[0].name, "front"), "back removed (%d)", c.n_quotas);

    test_nas_page();
    button(BTN_RIGHT);
    CHECK(find("Main menu", 0), "back in the menu");
    button(BTN_RIGHT);
}

/* Disk Maintenance: SMART scrolled to the attributes, a scan under way
 * (the map), the Disk Manager meanwhile, the write question, a stick
 * without SMART. */
static void shots_maint(void)
{
    nav_to("Disk Maintenance");
    run(1500);
    lv_obj_t *at = find("Attributes", 0);
    if (at) lv_obj_scroll_to_view_recursive(at, LV_ANIM_OFF);
    shot("storage-maint-smart-attributes");
    fm_scan_fixture(UI_SCAN_READ, "sda", UI_SCAN_RUNNING, 740);
    nav_to("Disk Manager");
    run(2200);
    shot("storage-disks-scanning");
    nav_to("Disk Maintenance");
    run(1500);
    shot("storage-maint-scan");
    lv_obj_t *bad = find("Bad blocks (LBA ranges):", 1);
    if (bad) lv_obj_scroll_to_view_recursive(bad, LV_ANIM_OFF);
    shot("storage-maint-scan-bottom");
    fm_scan_stop();
    run(1200);
    lv_obj_t *dd = nth_of(&lv_dropdown_class, 0);
    if (dd) {
        lv_dropdown_set_selected(dd, 1);
        lv_obj_send_event(dd, LV_EVENT_VALUE_CHANGED, NULL);
    }
    run(1500);
    click_text("SMART");
    run(300);
    shot("storage-maint-nosmart");
    click_text("Surface scan");
    run(300);
    for (int i = 0;; ++i) {
        lv_obj_t *o = nth_of(&lv_dropdown_class, i);
        if (!o) break;
        if (strstr(lv_dropdown_get_options(o), "Write")) {
            lv_dropdown_set_selected(o, UI_SCAN_WRITE);
            lv_obj_send_event(o, LV_EVENT_VALUE_CHANGED, NULL);
        }
    }
    click_text(LV_SYMBOL_PLAY "  Start");
    shot("storage-maint-write-confirm");
    memset(&g_mg_scan, 0, sizeof g_mg_scan);
}

static void shots_storage(void)
{
    static const char *const items[] = { "Basic", "Schedule", "Record Mode", "Disk Manager", "RAID", "Disk Groups",
                                         "Disk Maintenance", "Disk Quota", "Network Storage" };
    shots_settings("STORAGE", "storage", items, 9);
    click_text("STORAGE");
    nav_to("Schedule");
    lv_obj_t *grid = sched_grid();
    click_text(TR(S_ERASE));
    if (grid) {
        drag_row(grid, 5, 0, 0, 47);
        drag_row(grid, 6, 0, 0, 47);
        for (int d = 0; d < 5; ++d) drag_row(grid, d, 0, 18, 35);
    }
    click_text(TR(S_DRAW));
    if (grid) {
        for (int d = 0; d < 7; ++d) drag_row(grid, d, 1, 0, 47);
        for (int d = 0; d < 5; ++d) drag_row(grid, d, 3, 18, 35);
        drag_row(grid, 5, 2, 0, 47);
    }
    shot("storage-schedule-painted");
    /* Back to the default week: every kind's rows cleared, Continuous drawn. */
    lv_obj_t *cb = find(TR(S_COPY_DAY), 1), *ar = cb ? lv_obj_get_parent(lv_obj_get_parent(cb)) : NULL;
    int sk = 0;
    lv_obj_t *kdd = ar ? nth_of_in(ar, &lv_dropdown_class, 1, &sk) : NULL;
    if (kdd) dd_pick(kdd, 5);
    click_text(TR(S_CLEAR));
    if (kdd) dd_pick(kdd, 0);
    click_text(TR(S_ALWAYS));
    nav_to("Disk Manager");
    lv_obj_t *fmt = disk_row("sdb") ? btn_in(disk_row("sdb"), TR(S_FORMAT)) : NULL;
    if (fmt) click_obj(fmt);
    shot("storage-disks-format");
    click_text(LV_SYMBOL_CLOSE "  Cancel");
    shots_maint();
    quiet();
    button(BTN_RIGHT);
}

/* The `nth` object of `cls` on the screen (hidden ones counted). */
static lv_obj_t *nth_of_in(lv_obj_t *o, const lv_obj_class_t *cls, int nth, int *seen)
{
    if (lv_obj_check_type(o, cls) && (*seen)++ == nth) return o;
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *r = nth_of_in(lv_obj_get_child(o, (int32_t)i), cls, nth, seen);
        if (r) return r;
    }
    return NULL;
}

static lv_obj_t *nth_of(const lv_obj_class_t *cls, int nth)
{
    int seen = 0;
    return nth_of_in(front(), cls, nth, &seen);
}

static void dd_pick(lv_obj_t *dd, int sel)
{
    if (!dd) return;
    lv_dropdown_set_selected(dd, (uint32_t)sel);
    lv_obj_send_event(dd, LV_EVENT_VALUE_CHANGED, NULL);
    run(50);
}

static void click_obj(lv_obj_t *o)
{
    int x, y;
    lv_obj_scroll_to_view_recursive(o, LV_ANIM_OFF);
    run(50);
    center_of(o, &x, &y);
    click_at(x, y);
}

/* BACKUP: search, the results, the options, a job under way and done,
 * the page opening on a job under way. */
static void bshot(const char *name)
{
    if (g_shots) shot(name);
}

/* BACKUP > Timelapse, open: a length and a speed that follow each other,
 * the hours of the day, what it would be, the job. */
static void test_lapse_page(void)
{
    run(900);
    lv_obj_t *len = nth_of(&lv_textarea_class, 4), *spd = nth_of(&lv_textarea_class, 5);
    CHECK(find("Length, s", 0) && find("Speed, x", 0) && len && spd && ui_set_number_get(len) == 60 &&
          ui_set_number_get(spd) == 480, "Timelapse: 60 s of 8 h is 480x (%d)", spd ? ui_set_number_get(spd) : -1);
    CHECK(find("8:00:00 recorded: 1:00 of video", 1) && !visible(nth_of(&lv_textarea_class, 2)), "... said, all day");
    CHECK(g_fl.length_s == 60 && !(g_fl.speed > 0) && g_fl.stream == 0, "the main stream, asked by length");
    bshot("backup-timelapse");
    lv_textarea_set_text(spd, "240");
    run(900);
    CHECK(ui_set_number_get(len) == 120 && g_fl.speed == 240, "the speed typed: twice as long (%d)", ui_set_number_get(len));
    lv_textarea_set_text(spd, "5");
    run(900);
    CHECK(find("This is the slowest: 20x", 1), "too slow: the slowest said");
    lv_textarea_set_text(len, "60");
    run(900);
    click_obj(nth_of(&lv_switch_class, 0));
    run(900);
    CHECK(visible(nth_of(&lv_textarea_class, 2)) && g_fl.day_a == 480 && g_fl.day_b == 1080, "only 08:00-18:00 of each day (%d-%d)",
          g_fl.day_a, g_fl.day_b);
    bshot("backup-timelapse-hours");
    int asked = g_fl_asked;
    run(1200);
    CHECK(g_fl_asked == asked, "asked once, not again and again");
    click_text(LV_SYMBOL_DOWNLOAD "  Back up");
    run(300);
    CHECK(g_fl_started == 1 && g_fl.length_s == 60 && !strcmp(g_fb_last.dest, "sdb1"), "Back up: the job to the stick");

    /* Playback's clip of 20 s within a minute: to the second, until a field is another. */
    ui_vbackup_lapse(0, 1793000405, 1793000425);
    run(900);
    CHECK(g_fl.from_us == 1793000405000000ull && g_fl.to_us == 1793000425000000ull, "Playback's marks kept (%llu-%llu)", g_fl.from_us, g_fl.to_us);
    lv_textarea_set_text(nth_of(&lv_textarea_class, 1), "23:58");
    run(900);
    CHECK(g_fl.from_us == 1793000405000000ull && g_fl.to_us > 1793000425000000ull && g_fl.to_us % 60000000 == 0, "the end typed: that minute's");
    button(BTN_RIGHT);                  /* back to the page under it */
    run(300);
}

static void test_backup_page(void)
{
    /* From wherever the run is: the live view, then the menu. */
    for (int i = 0; i < 6 && (ui_page_top() || ui_popup_is_open()); ++i) {
        button(BTN_RIGHT);
        run(100);
    }
    quiet();
    move_to(W / 2, H - 1);
    run(300);
    click_text("Main menu");
    click_text("BACKUP");
    run(300);
    CHECK(find("Choose cameras and days, then Search.", 0) && find("November 2026", 0) &&
          find("No backups yet.", 0) == NULL, "BACKUP: Search first, the calendar");
    lv_obj_t *d20 = find("20", 0);
    CHECK(d20 && lv_color_eq(lv_obj_get_style_bg_color(lv_obj_get_parent(d20), 0), UI_C(ACCENT)) &&
              !lv_color_eq(lv_obj_get_style_bg_color(lv_obj_get_parent(find("19", 0)), 0), UI_C(ACCENT)),
          "the days with video filled with the accent");
    bshot("backup-search");

    /* A week of both cameras: too much for the stick. */
    click_text("20");
    click_text("26");
    click_text(LV_SYMBOL_REFRESH "  Search");
    run(200);
    CHECK(find("Results: 9 segments", 1) && find("9 of 9 chosen", 1) && find("D01", 1) && find("D02", 1),
          "the week: 9 segments, all chosen");
    CHECK(find("Does not fit", 1) && disabled(LV_SYMBOL_DOWNLOAD "  Back up"), "does not fit: Back up disabled");
    bshot("backup-results");

    /* Today only, one span left out. */
    click_text("26");
    click_text("26");
    click_text(LV_SYMBOL_REFRESH "  Search");
    run(200);
    CHECK(find("Results: 3 segments", 1) && find("14.2 GB free", 1) && !disabled(LV_SYMBOL_DOWNLOAD "  Back up"),
          "today: 3 segments, fits");
    click_text("09:00:00 - 14:32:05");
    run(100);
    CHECK(find("2 of 3 chosen", 1), "one left out");

    /* Options: a file per span, unmount when done; only the stick and the
     * share are offered (a disk recording uses never is). */
    dd_pick(nth_of(&lv_dropdown_class, 4), UI_BAK_GAPS_SPLIT);
    click_obj(nth_of(&lv_switch_class, 0));
    lv_obj_t *dest_dd = nth_of(&lv_dropdown_class, 2);
    CHECK(dest_dd && lv_dropdown_get_option_count(dest_dd) == 2 && !strstr(lv_dropdown_get_options(dest_dd), "recording"),
          "two destinations, no recording disk");
    bshot("backup-options");
    dd_pick(nth_of(&lv_dropdown_class, 2), 1);
    CHECK(lv_obj_has_state(nth_of(&lv_switch_class, 0), LV_STATE_DISABLED), "a share: nothing to unmount");
    dd_pick(nth_of(&lv_dropdown_class, 2), 0);
    click_obj(nth_of(&lv_switch_class, 0));
    CHECK(find("vfat: files over 4 GB are split", 1), "vfat said");
    click_text(LV_SYMBOL_DOWNLOAD "  Back up");
    run(400);
    CHECK(g_fb_last.n == 2 && g_fb_last.gaps == UI_BAK_GAPS_SPLIT && g_fb_last.eject &&
          !strcmp(g_fb_last.dest, "sdb1") && g_fb_last.rows[0].cam == 1, "the job asked for: %d spans to %s",
          g_fb_last.n, g_fb_last.dest);
    CHECK(find("Backup 1 to SanDisk Ultra sdb1: under way", 0) && find("file 2 of 2", 1) && find("8.5 MB/s", 1) &&
          find(LV_SYMBOL_STOP "  Cancel", 0), "Jobs: under way");
    quiet();
    bshot("backup-progress");
    fb_finish();
    run(700);
    CHECK(find("Backup 1 to SanDisk Ultra sdb1: done", 0) && find(LV_SYMBOL_EJECT "  Unmount sdb1", 0) &&
          find("2 files", 1), "done: Unmount");
    bshot("backup-done");
    size_t ml = strlen(g_fb_jobs[0].msg);
    snprintf(g_fb_jobs[0].msg + ml, sizeof g_fb_jobs[0].msg - ml, "; not unmounted: recording uses it now");
    run(700);
    CHECK(find("not unmounted: recording uses it now", 0), "done, but not unmounted: said why");
    click_text(LV_SYMBOL_EJECT "  Unmount sdb1");
    run(900);
    CHECK(g_fb_ejects == 1 && !find(LV_SYMBOL_EJECT "  Unmount sdb1", 0) &&
          find("sdb1 unmounted: safe to remove", 0), "unmounted: safe to remove");

    nav_to("Timelapse");
    test_lapse_page();

    /* Search again: as it was. Another backup, then away and back: Jobs. */
    nav_to("Search");
    CHECK(find("2 of 3 chosen", 1), "the search kept");
    click_text(LV_SYMBOL_DOWNLOAD "  Back up");
    run(300);
    button(BTN_RIGHT);
    run(200);
    click_text("BACKUP");
    run(300);
    CHECK(find("Backup 2 to SanDisk Ultra sdb1: under way", 0), "reopened on the backup under way");
    click_text(LV_SYMBOL_STOP "  Cancel");
    run(700);
    CHECK(g_fb_cancels == 1 && find("Backup 2 to SanDisk Ultra sdb1: cancelled", 0), "cancelled");
    click_text(LV_SYMBOL_TRASH "  Remove");
    run(700);
    CHECK(g_fb_n == 1, "removed from the list: %d left", g_fb_n);
    button(BTN_RIGHT);
    run(200);
    button(BTN_RIGHT);
    run(200);
    CHECK(!ui_page_top(), "back on the live view");

    /* Backing up is BACKUP's, not the live view's context menu. */
    quiet();
    int x = 300, y = 200;
    if (g_tiles[0].w) x = g_tiles[0].x + g_tiles[0].w / 2, y = g_tiles[0].y + g_tiles[0].h / 2;
    move_to(x, y);
    button(BTN_RIGHT);
    run(100);
    CHECK(ui_popup_is_open() && !find("Back up CAM", 1), "the context menu has no Back up");
    button(BTN_RIGHT);
    run(100);
    CHECK(!ui_popup_is_open() && !ui_page_top(), "the menu closed, still the live view");
}

static int zone_index(const char *name)
{
    for (int i = 0; i < g_mg.zones(); ++i)
        if (!strcmp(g_mg.zone_name(i), name)) return i;
    return -1;
}

static void test_system_pages(void)
{
    run(VG_DURATION_TOAST);
    move_to(W / 2, H - 1);
    run(300);
    click_text("Main menu");
    click_text("SYSTEM");
    CHECK(find("System", 1) && find("General", 0) && find("Device name", 0) && find("Time zone", 0), "System: General");
    CHECK(find("UTC+01:00; daylight saving time UTC+02:00 from the last Sunday of March 02:00 to the last Sunday "
               "of October 03:00", 1), "the zone described");
    lv_obj_t *host = textarea(0);
    CHECK(host && !strcmp(lv_textarea_get_text(host), "nvr-hall"), "the host name");
    lv_textarea_set_text(host, "nvr-gate");
    dd_pick(nth_of(&lv_dropdown_class, 1), 1);         /* DD.MM.YYYY */
    click_text(SAVE);
    run(300);
    vigil_config_t c;
    config_get(&c);
    CHECK(!strcmp(g_mg_host, "nvr-gate"), "host name saved: %s", g_mg_host);
    CHECK(!strcmp(c.ui.date_format, "DD.MM.YYYY"), "date format saved: %s", c.ui.date_format);
    CHECK(find("26.11.2026", 1), "the clock in the new format");
    shot("system_general");

    lv_textarea_set_text(host, "bad name");
    click_text(SAVE);
    run(100);
    CHECK(find("1 to 63 letters", 1) && lv_obj_has_state(host, LV_STATE_USER_1) && !strcmp(g_mg_host, "nvr-gate"),
          "a bad host name: refused under the field");
    lv_textarea_set_text(host, "nvr-gate");

    dd_pick(nth_of(&lv_dropdown_class, 3), zone_index("Asia/Tokyo"));
    CHECK(find("UTC+09:00, no daylight saving time", 1), "Tokyo described");
    click_text(SAVE);
    run(100);
    CHECK(!strcmp(g_mg_zone, "Asia/Tokyo"), "zone saved: %s", g_mg_zone);

    /* Custom: UTC+1 with DST, the last Sunday of March 02:00 to the last
     * Sunday of October 03:00. */
    dd_pick(nth_of(&lv_dropdown_class, 3), g_mg.zones());
    dd_pick(nth_of(&lv_dropdown_class, 4), 15);         /* UTC+01:00 */
    lv_obj_t *dst = nth_of(&lv_switch_class, 0);
    if (dst) {
        lv_obj_add_state(dst, LV_STATE_CHECKED);
        lv_obj_send_event(dst, LV_EVENT_VALUE_CHANGED, NULL);
    }
    dd_pick(nth_of(&lv_dropdown_class, 6), 4);          /* last */
    dd_pick(nth_of(&lv_dropdown_class, 7), 0);          /* Sunday */
    dd_pick(nth_of(&lv_dropdown_class, 8), 2);          /* March */
    dd_pick(nth_of(&lv_dropdown_class, 9), 4);
    dd_pick(nth_of(&lv_dropdown_class, 10), 0);
    dd_pick(nth_of(&lv_dropdown_class, 11), 9);         /* October */
    lv_textarea_set_text(textarea(3), "02:00");
    lv_textarea_set_text(textarea(4), "03:00");
    lv_obj_send_event(textarea(4), LV_EVENT_VALUE_CHANGED, NULL);
    run(50);
    CHECK(find("POSIX: <+01>-1<+02>,M3.5.0,M10.5.0/3", 1), "the custom zone's preview");
    shot("system_custom_tz");
    click_text(SAVE);
    run(100);
    CHECK(!strcmp(g_mg_tz, "<+01>-1<+02>,M3.5.0,M10.5.0/3") && !strcmp(g_mg_zone, "custom"), "custom saved: %s",
          g_mg_tz);

    /* Set the clock: a day the month lacks, or more than the fields,
     * is refused, not set as another day. */
    lv_obj_t *set = find(LV_SYMBOL_OK "  Set", 0);
    static const char *const bad[][2] = { { "2026-02-31", "12:00:00" }, { "2026-04-31", "12:00" },
                                          { "2026-2-28x", "12:00:00" }, { "2026-02-28", "13:00pm" },
                                          { "2026-02-28", "-1:00" }, { "2026-13-01", "12:00" } };
    for (size_t i = 0; set && i < sizeof bad / sizeof bad[0]; ++i) {
        int n = g_mg_clock_n;
        lv_textarea_set_text(textarea(1), bad[i][0]);
        lv_textarea_set_text(textarea(2), bad[i][1]);
        click_obj(set);
        run(50);
        CHECK(g_mg_clock_n == n, "the clock not set to %s %s", bad[i][0], bad[i][1]);
    }
    lv_textarea_set_text(textarea(1), "2024-02-29");
    lv_textarea_set_text(textarea(2), "23:59:58");
    if (set) click_obj(set);
    run(50);
    struct tm lt;
    time_t ct = (time_t)g_mg_clock;
    localtime_r(&ct, &lt);
    CHECK(set && g_mg_clock_n && lt.tm_year == 124 && lt.tm_mon == 1 && lt.tm_mday == 29 && lt.tm_hour == 23 &&
              lt.tm_min == 59 && lt.tm_sec == 58, "the clock set to 2024-02-29 23:59:58");

    int jobs = g_mg_jobs;
    lv_obj_t *sync = find(LV_SYMBOL_REFRESH "  Sync now", 0);
    if (sync) click_obj(sync);
    run(800);
    CHECK(g_mg_jobs > jobs && find("Clock synchronised", 1), "Sync now: a job");

    /* The zero channel: the web server's settings and the video stream's
     * on one page, without the port (Network -> Ports has it). */
    CHECK(!find("Zero channel stream", 0), "one zero channel page");
    click_text("Zero channel");
    run(100);
    lv_obj_t *lo = find("Listen on", 0);
    CHECK(find("Pictures a second, at most", 0) && find("Browsers with live video, at most", 0) &&
              find("Video stream", 0) && find("Bit rate, kbit/s", 0) && (!lo || !lv_obj_is_visible(lo)),
          "System -> Zero channel: the browser's and the stream's settings, no port");
    CHECK(find("Not available on this recorder: the display reads nothing back", 0),
          "... and why there is no stream, under its heading");
    shot("system_zero_stream");
    {
        /* a form field's label is in the row's left column */
        lv_obj_t *l1 = find("Pictures a second, at most", 0), *l2 = find("Bit rate, kbit/s", 0);
        lv_obj_t *fps = l1 ? first_of(lv_obj_get_parent(lv_obj_get_parent(l1)), &lv_textarea_class) : NULL,
                 *kb = l2 ? first_of(lv_obj_get_parent(lv_obj_get_parent(l2)), &lv_textarea_class) : NULL;
        if (fps) lv_textarea_set_text(fps, "12");
        if (kb) lv_textarea_set_text(kb, "2048");
        if (kb) lv_obj_send_event(kb, LV_EVENT_VALUE_CHANGED, NULL);
        run(50);
        click_btn(TR(S_SAVE));
        run(200);
        vigil_config_t zc;
        config_get(&zc);
        CHECK(fps && kb && zc.web.fps == 12 && zc.zero_channel.kbps == 2048,
              "Save: both parts saved (%d fps, %d kbit/s)", zc.web.fps, zc.zero_channel.kbps);
    }
    button(BTN_RIGHT);
    CHECK(find("Main menu", 0), "back in the menu");
}

/* The live screen's label with `text` (exactly), wherever the UI is. */
/* The live view's clock (a label on the screen itself; the navigation
 * bar has one of its own). */
static lv_obj_t *osd_clock(void)
{
    lv_obj_t *f = lv_group_get_focused(ui_live_group()), *scr = f ? lv_obj_get_screen(f) : NULL;
    for (uint32_t i = 0; scr && i < lv_obj_get_child_count(scr); ++i) {
        lv_obj_t *o = lv_obj_get_child(scr, (int32_t)i);
        if (lv_obj_check_type(o, &lv_label_class) && tstr(lv_label_get_text(o), ":32:05")) return o;
    }
    return NULL;
}

/* The live view's first tile (its grid is the screen's first child). */
static lv_obj_t *first_tile(void)
{
    lv_obj_t *grid = lv_obj_get_child(lv_screen_active(), 0);
    return grid ? lv_obj_get_child(grid, 0) : NULL;
}

/* The alarm frame on tile `t` (display.alert_frame): shown, in the
 * theme's alarm colour. */
static int alarm_frame_shown(lv_obj_t *t)
{
    for (uint32_t i = 0; t && i < lv_obj_get_child_count(t); ++i) {
        lv_obj_t *o = lv_obj_get_child(t, (int32_t)i);
        if (lv_obj_get_style_border_width(o, 0) == 3 &&
            lv_color_eq(lv_obj_get_style_border_color(o, 0), lv_color_hex(VG_COLOR_BAD)) && visible(o))
            return 1;
    }
    return 0;
}

/* The OSD page's pane: what scrolls it. */
static lv_obj_t *osd_pane(void)
{
    lv_obj_t *o = find("Clock", 0);
    while (o && !(lv_obj_get_scroll_dir(o) & LV_DIR_VER && lv_obj_get_scroll_bottom(o) > 0)) o = lv_obj_get_parent(o);
    return o;
}

static int below_screen(lv_obj_t *o)
{
    lv_area_t a;
    if (!o) return 0;
    lv_obj_get_coords(o, &a);
    return a.y1 >= H;
}

static int g_scale_opt;                  /* --scale N: display.ui_scale for the screenshots */

/* display.* as `json` has it, the rest default; display.ui_scale kept at
 * --scale's. */
static int put_display(const char *json)
{
    schema_errors_t e;
    memset(&e, 0, sizeof e);
    char buf[1024];
    if (g_scale_opt && !strstr(json, "ui_scale")) {
        const char *open = strchr(json, '{');
        snprintf(buf, sizeof buf, "{\"ui_scale\":%d%s%s", g_scale_opt, open && open[1] != '}' ? "," : "",
                 open ? open + 1 : "}");
        json = buf;
    }
    int rc = config_put_json("display", json, strlen(json), &e);
    run(300);                                   /* the generation is polled */
    return rc;
}

/* A platform with a cursor plane: the pointer is put there instead of
 * drawn by LVGL, shown while a mouse is plugged in, kept on the screen, and
 * clicks still land where it is. Returns the new pointer. */
static lv_indev_t *test_cursor_plane(lv_display_t *disp)
{
    static const input_hooks_t hooks = { ui_app_back, ui_app_key, ui_app_keyboards, ui_app_wheel, ui_app_key_up };
    uint32_t drawn = lv_obj_get_child_count(lv_layer_sys());
    input_evdev_delete();                       /* closes the test mouse's end */
    close(g_mouse[1]);
    CHECK(lv_obj_get_child_count(lv_layer_sys()) == drawn - 1, "LVGL's arrow gone with its reader");
    g_plane = 1;
    lv_indev_t *ptr = input_evdev_create(disp, &hooks, 0);
    ui_app_set_pointer(ptr);
    ui_app_set_keypad(input_evdev_keypad());
    CHECK(g_plane_made && g_plane_arrow, "the arrow handed to the cursor plane");
    CHECK(lv_obj_get_child_count(lv_layer_sys()) == drawn - 1, "and not drawn by LVGL");
    CHECK(__atomic_load_n(&g_plane_shown, __ATOMIC_SEQ_CST) == 0 &&
              __atomic_load_n(&g_plane_x, __ATOMIC_SEQ_CST) == W / 2 &&
              __atomic_load_n(&g_plane_y, __ATOMIC_SEQ_CST) == H / 2,
          "hidden at the centre with no mouse");
    if (pipe(g_mouse) < 0) return ptr;
    fcntl(g_mouse[0], F_SETFL, O_NONBLOCK);
    input_evdev_attach(g_mouse[0], "test mouse", 0, 0, 0, 0, 0);
    run(50);
    CHECK(__atomic_load_n(&g_plane_shown, __ATOMIC_SEQ_CST) == 1, "shown with a mouse");
    g_px = W / 2;
    g_py = H / 2;
    move_to(100, 200);
    CHECK(__atomic_load_n(&g_plane_x, __ATOMIC_SEQ_CST) == 100 &&
              __atomic_load_n(&g_plane_y, __ATOMIC_SEQ_CST) == 200,
          "the plane follows the mouse");
    move_to(W + 50, -20);
    CHECK(__atomic_load_n(&g_plane_x, __ATOMIC_SEQ_CST) == W - 1 &&
              __atomic_load_n(&g_plane_y, __ATOMIC_SEQ_CST) == 0,
          "kept on the screen");
    button(BTN_RIGHT);
    click_text("Display");
    CHECK(ui_page_top() && find("Resolution", 0), "a click lands where the plane shows the pointer");
    button(BTN_RIGHT);
    CHECK(!ui_page_top(), "back on the live view");
    close(g_mouse[1]);
    run(100);
    CHECK(__atomic_load_n(&g_plane_shown, __ATOMIC_SEQ_CST) == 0, "hidden when the mouse is gone");
    if (pipe(g_mouse) == 0) {
        fcntl(g_mouse[0], F_SETFL, O_NONBLOCK);
        input_evdev_attach(g_mouse[0], "test mouse", 0, 0, 0, 0, 0);
    }
    return ptr;
}

/* Every event type a camera reports has its icon on the tile, and the
 * alarm frame follows them: on while any is, off at the last one's stop. */
static void test_camera_event_icons(void)
{
    static const struct { unsigned bit; const lv_image_dsc_t *img; } k[] = {
        { UI_EV_MOTION, &ui_icon_ev_motion }, { UI_EV_HUMAN, &ui_icon_ev_human },
        { UI_EV_FACE, &ui_icon_ev_face }, { UI_EV_VEHICLE, &ui_icon_ev_vehicle },
        { UI_EV_LINE, &ui_icon_ev_line }, { UI_EV_INTRUSION, &ui_icon_ev_intrusion },
        { UI_EV_VIDEO_LOSS, &ui_icon_ev_video_loss }, { UI_EV_TAMPER, &ui_icon_ev_tamper },
        { UI_EV_ALARM_IN, &ui_icon_ev_alarm_in }, { UI_EV_OTHER, &ui_icon_ev_other },
        { UI_EV_ANIMAL, &ui_icon_ev_animal }, { UI_EV_LOITER, &ui_icon_ev_loiter },
    };
    CHECK(sizeof k / sizeof k[0] == UI_EV_N, "an icon for each of the %d types", UI_EV_N);
    CHECK(put_display("{\"alert_frame\":true}") == CONFIG_OK, "the alarm frame on");
    g_ev0_set = 1;
    for (size_t i = 0; i < sizeof k / sizeof k[0]; ++i) {
        g_ev0 = k[i].bit;
        run(300);
        int others = 0;
        for (size_t j = 0; j < sizeof k / sizeof k[0]; ++j)
            if (j != i) others |= icon_shown(first_tile(), k[j].img);
        CHECK(icon_shown(first_tile(), k[i].img) && !others, "type %zu alone: its icon, no other", i);
    }
    /* A camera tampered with, its alarm input on and a line crossed. */
    g_ev0 = UI_EV_TAMPER | UI_EV_ALARM_IN | UI_EV_LINE | UI_EV_INTRUSION;
    int seen = 0;
    for (int i = 0; i < 8; ++i) {
        run(250);
        seen |= alarm_frame_shown(first_tile()) ? 1 : 2;
    }
    CHECK(seen == 3 && icon_shown(first_tile(), &ui_icon_ev_tamper) && icon_shown(first_tile(), &ui_icon_ev_alarm_in),
          "several at once: their icons, the frame blinking (%d)", seen);
    /* The briefest left: the events before REC, which stays while the
     * channel records. */
    lv_obj_t *ev = icon_obj(first_tile(), &ui_icon_ev_tamper), *rec = icon_obj(first_tile(), &ui_icon_rec);
    lv_area_t ea, ra;
    if (ev && rec) {
        lv_obj_get_coords(ev, &ea);
        lv_obj_get_coords(rec, &ra);
    }
    CHECK(ev && rec && ea.x2 < ra.x1, "the event icons left of REC (%d < %d)", ev && rec ? (int)ea.x2 : -1,
          ev && rec ? (int)ra.x1 : -1);
    /* The frame blinks 3 of 4 ticks of 250 ms and shot() lets 400 ms
     * pass first: taken from the start of an "on" run (off, then on), it
     * is still on when drawn, whatever the phase the test got to here in. */
    while (alarm_frame_shown(first_tile())) run(5);
    while (!alarm_frame_shown(first_tile())) run(5);
    shot("live_events");
    /* The camera's stop: icons and frame gone. */
    g_ev0 = 0;
    run(600);
    seen = 0;
    for (int i = 0; i < 6; ++i) {
        run(250);
        seen |= alarm_frame_shown(first_tile());
        for (size_t j = 0; j < sizeof k / sizeof k[0]; ++j) seen |= icon_shown(first_tile(), k[j].img) << 1;
    }
    CHECK(!seen, "all stopped: no icon, no frame (%d)", seen);
    g_ev0_set = 0;
    CHECK(put_display("{}") == CONFIG_OK, "the defaults");
    run(300);
}

/* The drop-down whose options start with `first` (NULL: none). */
static lv_obj_t *dd_with(lv_obj_t *o, const char *first)
{
    if (lv_obj_check_type(o, &lv_dropdown_class) && !strncmp(lv_dropdown_get_options(o), first, strlen(first)))
        return o;
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *d = dd_with(lv_obj_get_child(o, (int32_t)i), first);
        if (d) return d;
    }
    return NULL;
}

/* The UI's size (display.ui_scale): 80 % by default; Display -> Output's
 * "UI size" makes the UI again at once, back on the same page with every
 * size smaller; a change through the API waits for the live view with
 * nothing over it. */
static void test_ui_scale(void)
{
    run(VG_DURATION_TOAST);
    CHECK(ui_scale_pct == UI_SCALE_DEFAULT && UI_SCALE_DEFAULT == 80, "80 %% by default: %d", ui_scale_pct);
    CHECK(VG_SIZE_PAGE_HEADER == 38 && VG_FONT_MD_LV == &vg_font_12 && VG_SIZE_FOCUS_RING == 3,
          "at 80 %%: a page's header 38 px (48 at 100), Montserrat 12, the focus ring as it is (%d)",
          (int)VG_SIZE_PAGE_HEADER);
    /* Names in other scripts draw: Latin with accents and Cyrillic in the
     * font itself, Chinese through its fallback (when built in). */
    {
        static const struct { uint32_t cp; const char *what; } k[] = {
            { 0x00E9, "é" }, { 0x0141, "Ł" }, { 0x0457, "ї" }, { 0x0416, "Ж" }, { 0x044F, "я" }, { 0xF00C, "LV_SYMBOL_OK" },
#if VG_FONT_CJK_TEST
            { 0x4E2D, "中" }, { 0x95E8, "门" }, { 0x3002, "。" },
#endif
        };
        for (size_t i = 0; i < sizeof k / sizeof k[0]; ++i)
            for (int px = 10; px <= 24; px += 2) {
                lv_font_glyph_dsc_t g;
                const lv_font_t *f = ui_montserrat(px);
                CHECK(lv_font_get_glyph_dsc(f, &g, k[i].cp, 0) && g.resolved_font && g.box_w > 0,
                      "the %d px font draws %s", px, k[i].what);
            }
    }
    ui_menu_open();
    run(100);
    click_text("DISPLAY");
    run(100);
    ui_page_t *p = ui_page_top();
    lv_obj_t *dd = dd_with(lv_screen_active(), "100 %");
    CHECK(p && find("UI size", 0) && dd && lv_dropdown_get_selected(dd) == 2, "Display -> Output: UI size, 80 %%");
    int32_t head80 = p ? lv_obj_get_height(p->header) : 0;
    lv_obj_t *back = p ? lv_obj_get_child(p->header, 0) : NULL;
    int32_t btn80 = back ? lv_obj_get_height(back) : 0;
    lv_obj_t *old_scr = lv_screen_active();

    dd_pick(dd, 3);                                    /* 70 % */
    run(300);
    vigil_config_t c;
    config_get(&c);
    p = ui_page_top();
    back = p ? lv_obj_get_child(p->header, 0) : NULL;
    dd = dd_with(lv_screen_active(), "100 %");
    CHECK(c.display.ui_scale == 70 && ui_scale_pct == 70, "70 %%: saved and in force (%d, %d)", c.display.ui_scale,
          ui_scale_pct);
    CHECK(p && lv_screen_active() != old_scr && find("Display", 1) && find("UI size", 0) && dd &&
              lv_dropdown_get_selected(dd) == 3,
          "the UI made again, back on Display -> Output, 70 %% chosen");
    CHECK(p && lv_obj_get_height(p->header) == 34 && lv_obj_get_height(p->header) < head80 && back &&
              lv_obj_get_height(back) < btn80,
          "smaller: the header %d px (%d at 80 %%), Back %d px (%d)", p ? (int)lv_obj_get_height(p->header) : 0,
          (int)head80, back ? (int)lv_obj_get_height(back) : 0, (int)btn80);
    CHECK(ui_icon_at(&ui_icon_nav_output, 70)->header.w == 15, "the icons drawn for 70 %%");
    ui_app_back();                                     /* the main menu was under it: it still is */
    run(100);
    CHECK(ui_page_top() && find("MANAGEMENT", 0), "Back: the main menu, made again too");
    ui_app_back();
    run(100);
    CHECK(!ui_page_top(), "Back: the live view");

    /* Through the API: at once on the live view, after the page when one
     * is open. */
    move_to(W / 2, H - 1);
    run(300);
    lv_obj_t *menu = find("Main menu", 1);
    lv_obj_t *nav = menu ? lv_obj_get_parent(menu) : NULL;
    while (nav && lv_obj_get_parent(nav) != lv_screen_active()) nav = lv_obj_get_parent(nav);
    int32_t nav70 = nav ? lv_obj_get_height(nav) : 0;
    move_to(W / 2, H / 2);
    ui_menu_open();
    run(100);
    CHECK(put_display("{\"ui_scale\":100}") == CONFIG_OK && ui_scale_pct == 70 && ui_page_top(),
          "100 %% through the API: not over the open menu");
    ui_app_back();
    run(300);
    CHECK(ui_scale_pct == 100 && !ui_page_top(), "the menu closed: 100 %% (%d)", ui_scale_pct);
    move_to(W / 2, H - 1);
    run(300);
    menu = find("Main menu", 1);
    nav = menu ? lv_obj_get_parent(menu) : NULL;
    while (nav && lv_obj_get_parent(nav) != lv_screen_active()) nav = lv_obj_get_parent(nav);
    CHECK(nav && lv_obj_get_height(nav) == 64 && nav70 == 45, "the navigation bar: 64 px at 100 %%, %d at 70 %%",
          (int)nav70);
    move_to(W / 2, H / 2);
    CHECK(put_display("{}") == CONFIG_OK && ui_scale_pct == 80, "the default again: 80 %% (%d)", ui_scale_pct);
    run(VG_DURATION_NAVBAR_HIDE + 300);
}

/* The menus in another language (docs/i18n.md): in force as it is saved,
 * on the page it was chosen on; from the API once nothing is open. */
static void test_ui_language(void)
{
    CHECK(!strcmp(ui_t("Save"), "Save") && ui_t("no such text")[0] == 'n', "English: the texts themselves");
    ui_i18n_set("ru");
    CHECK(!strcmp(ui_t("Save"), "Сохранить") && !strcmp(ui_t("no such text"), "no such text"),
          "Russian: Save is %s; a text not in the catalogue stays", ui_t("Save"));
    char m[96];
    snprintf(m, sizeof m, "%s", ui_tm("nvme9: No space left on device"));
    CHECK(!strncmp(m, "nvme9: ", 7), "a message's own part stays: %s", m);
    CHECK(!strcmp(ui_tm("a: b: c: d: Save"), "a: b: c: d: Сохранить") &&
              !strcmp(ui_tm("a: Save: c: d"), "a: Сохранить: c: d") && !strcmp(ui_tm("a: b: c"), "a: b: c"),
          "each part on its own, however many: %s", ui_tm("a: b: c: d: Save"));
    /* numbers in it: the row with {0}, {1} for them; "this; that" */
    snprintf(m, sizeof m, "%s", ui_tm("needs 13 MB of video memory, 8 MB left"));
    CHECK(!strcmp(m, "нужно 13 МБ видеопамяти, осталось 8 МБ"), "a message with numbers: %s", m);
    snprintf(m, sizeof m, "%s", ui_tm("a: no answer in 500 ms; port 80 refused"));
    CHECK(!strcmp(m, "a: нет ответа за 500 мс; порт 80 отклонён"), "two of them, each translated: %s", m);
    CHECK(!strcmp(ui_tm("x9; y: 1.2.3"), "x9; y: 1.2.3"), "an unknown one as it is");
    ui_i18n_set("xx");
    CHECK(!strcmp(ui_t("Save"), "Save"), "a language there is not: English");

    ui_sysset_open(0);
    run(200);
    lv_obj_t *dd = dd_with(lv_screen_active(), "English\nEspañol");
    CHECK(dd && lv_dropdown_get_selected(dd) == 0, "System -> General offers the languages, English chosen");
    if (!dd) return;
    dd_pick(dd, 1);
    run(100);
    click_text("Save");
    run(400);
    vigil_config_t c;
    config_get(&c);
    dd = dd_with(lv_screen_active(), "English\nEspañol");
    CHECK(!strcmp(c.ui.language, "es") && find("Idioma", 0) && !find("Language", 0) && dd &&
              lv_dropdown_get_selected(dd) == 1,
          "Spanish saved (%s): the same page again, in Spanish", c.ui.language);
    char up[64];
    ui_upper(up, sizeof up, "Cámara, señal; ёлка и щит, 摄像机");
    CHECK(!strcmp(up, "CÁMARA, SEÑAL; ЁЛКА И ЩИТ, 摄像机"), "capitals: %s", up);
    ui_upper(up, 4, "жжж");
    CHECK(!strcmp(up, "Ж"), "... no half a letter at the buffer's end (%s)", up);
    ui_menu_open();
    run(100);
    schema_errors_t e;
    memset(&e, 0, sizeof e);
    const char *en = "{\"language\":\"en\"}";
    CHECK(config_put_json("ui", en, strlen(en), &e) == CONFIG_OK, "English through the API");
    run(1500);
    CHECK(ui_i18n_other("en"), "... not over an open page");
    for (int k = 0; k < 4 && ui_page_top(); ++k) {
        ui_app_back();
        run(100);
    }
    run(1500);
    CHECK(!ui_i18n_other("en") && !ui_page_top(), "... but once it is closed");
    run(VG_DURATION_TOAST);
}

static void test_display_pages(void)
{
    run(VG_DURATION_TOAST);
    move_to(300, 200);
    button(BTN_RIGHT);
    click_text("Display");
    CHECK(find("Display", 1) && find("Output", 0) && find("OSD", 0) && !find("Clock", 0) && !find("Tiles", 0),
          "Display: its two parts, Output and OSD");

    /* Auto first, in force on a fresh configuration: no monitor mode
     * known, so the board's default, which is what runs. */
    lv_obj_t *res = nth_of(&lv_dropdown_class, 0);
    char opt[48] = "";
    lv_dropdown_get_selected_str(res, opt, sizeof opt);
    CHECK(lv_dropdown_get_selected(res) == 0 && !strcmp(opt, "Auto (1280 x 720, 60 Hz)"),
          "Auto first and selected: %s", opt);

    /* A new resolution, kept: switched, then saved. */
    int sets = g_mode_sets;
    dd_pick(nth_of(&lv_dropdown_class, 0), 2);
    click_text(SAVE);
    run(100);
    CHECK(g_mode.w == 1920 && g_mode.h == 1080 && g_mode_sets == sets + 1, "Save: 1920x1080 at once");
    CHECK(ui_popup_is_open() && find("Keep this resolution (1920 x 1080, 60 Hz)?", 0) &&
          find("Going back to the old resolution in 15 s.", 0), "asked to keep it, 15 s");
    vigil_config_t c;
    config_get(&c);
    CHECK(!strcmp(c.display.output, "auto"), "not saved before it is kept: %s", c.display.output);
    run(3000);
    CHECK(find("in 12 s", 1), "the countdown");
    click_text(LV_SYMBOL_OK "  Keep");
    run(100);
    config_get(&c);
    CHECK(!ui_popup_is_open() && !strcmp(c.display.output, "1920x1080@60") && g_mode.w == 1920,
          "Keep: saved, %s", c.display.output);
    CHECK(find("1920 x 1080, 60 Hz", 0), "in use: 1920 x 1080");

    /* No answer: the old one comes back by itself, nothing saved. */
    dd_pick(nth_of(&lv_dropdown_class, 0), 3);
    click_text(SAVE);
    run(100);
    CHECK(g_mode.w == 1024 && ui_popup_is_open(), "1024x768 tried");
    run(14000);
    CHECK(g_mode.w == 1024, "still there after 14 s");
    run(1500);
    config_get(&c);
    CHECK(g_mode.w == 1920 && g_mode.h == 1080 && !ui_popup_is_open() && !strcmp(c.display.output, "1920x1080@60"),
          "15 s without an answer: back to 1920x1080 (%ux%u), %s", g_mode.w, g_mode.h, c.display.output);
    CHECK(lv_dropdown_get_selected(nth_of(&lv_dropdown_class, 0)) == 2, "the list shows the one in use");

    /* The right button (Esc) on the question: back at once. Undo: the same. */
    dd_pick(nth_of(&lv_dropdown_class, 0), 1);
    click_text(SAVE);
    run(100);
    CHECK(g_mode.w == 1280, "1280x720 tried");
    button(BTN_RIGHT);
    run(100);
    CHECK(g_mode.w == 1920 && !ui_popup_is_open() && ui_page_top(), "the right button: back to 1920x1080");
    dd_pick(nth_of(&lv_dropdown_class, 0), 1);
    click_text(SAVE);
    run(100);
    click_text(LV_SYMBOL_REFRESH "  Undo");
    run(100);
    CHECK(g_mode.w == 1920 && !ui_popup_is_open(), "Undo: back to 1920x1080");

    /* Auto with a monitor that says 1920x1080 while 1280x720 runs: switched
     * and asked, as any other, then saved as "auto". */
    dd_pick(nth_of(&lv_dropdown_class, 0), 1);
    click_text(SAVE);
    run(100);
    click_text(LV_SYMBOL_OK "  Keep");
    run(100);
    config_get(&c);
    CHECK(g_mode.w == 1280 && !strcmp(c.display.output, "1280x720@60"), "back to 1280x720, kept");
    g_pref = (vg_mode_t){ 1920, 1080, 60 };
    click_text("OSD");                  /* the Output pane made again: Auto's mode asked again */
    run(100);
    click_text("Output");
    run(100);
    res = nth_of(&lv_dropdown_class, 0);
    lv_dropdown_set_selected(res, 0);
    lv_dropdown_get_selected_str(res, opt, sizeof opt);
    CHECK(!strcmp(opt, "Auto (1920 x 1080, 60 Hz)"), "Auto: the monitor's, %s", opt);
    dd_pick(res, 0);
    click_text(SAVE);
    run(100);
    CHECK(g_mode.w == 1920 && ui_popup_is_open(), "Auto: 1920x1080 tried");
    click_text(LV_SYMBOL_OK "  Keep");
    run(100);
    config_get(&c);
    CHECK(g_mode.w == 1920 && !strcmp(c.display.output, "auto") &&
              lv_dropdown_get_selected(nth_of(&lv_dropdown_class, 0)) == 0,
          "Auto kept: saved as auto (%s), the list on Auto", c.display.output);

    /* Auto that changes nothing on the output: saved at once, no question. */
    dd_pick(nth_of(&lv_dropdown_class, 0), 2);
    click_text(SAVE);
    run(100);
    click_text(LV_SYMBOL_OK "  Keep");
    run(100);
    sets = g_mode_sets;
    dd_pick(nth_of(&lv_dropdown_class, 0), 0);
    click_text(SAVE);
    run(100);
    config_get(&c);
    CHECK(!ui_popup_is_open() && g_mode_sets == sets && !strcmp(c.display.output, "auto"),
          "Auto, already in force: saved at once (%s)", c.display.output);

    /* A mode taken only at the next start: saved at once, no question,
     * the output as it was, the list on the saved one. */
    sets = g_mode_sets;
    dd_pick(nth_of(&lv_dropdown_class, 0), 4);
    click_text(SAVE);
    run(100);
    config_get(&c);
    CHECK(!ui_popup_is_open() && g_mode_sets == sets + 1 && g_mode.w == 1920 &&
              !strcmp(c.display.output, "1280x1024@60") && lv_dropdown_get_selected(nth_of(&lv_dropdown_class, 0)) == 4,
          "1280x1024 at the next start: saved at once (%s), 1920x1080 still in use", c.display.output);

    /* The mode in use picked instead of the one saved for the next start:
     * saved at once, nothing switched, no question. */
    sets = g_mode_sets;
    dd_pick(nth_of(&lv_dropdown_class, 0), 2);
    click_text(SAVE);
    run(100);
    config_get(&c);
    CHECK(!ui_popup_is_open() && g_mode_sets == sets && g_mode.w == 1920 && !strcmp(c.display.output, "1920x1080@60") &&
              lv_dropdown_get_selected(nth_of(&lv_dropdown_class, 0)) == 2,
          "1920x1080 again instead of 1280x1024 at the next start: saved at once (%s)", c.display.output);

    /* Auto that resolves to such a mode: saved as auto, not as the mode. */
    g_pref = (vg_mode_t){ 1280, 1024, 60 };
    click_text("OSD");
    run(100);
    click_text("Output");
    run(100);
    sets = g_mode_sets;
    dd_pick(nth_of(&lv_dropdown_class, 0), 0);
    click_text(SAVE);
    run(100);
    config_get(&c);
    CHECK(!ui_popup_is_open() && g_mode_sets == sets + 1 && g_mode.w == 1920 && !strcmp(c.display.output, "auto") &&
              lv_dropdown_get_selected(nth_of(&lv_dropdown_class, 0)) == 0,
          "Auto at 1280x1024, taken at the next start: saved as auto (%s), the list on Auto", c.display.output);

    /* Back as the rest of the tests expect it: 1280x720, no monitor mode. */
    g_pref = (vg_mode_t){ 0, 0, 0 };
    dd_pick(nth_of(&lv_dropdown_class, 0), 1);
    click_text(SAVE);
    run(100);
    click_text(LV_SYMBOL_OK "  Keep");
    run(100);
    config_get(&c);
    CHECK(g_mode.w == 1280 && !strcmp(c.display.output, "1280x720@60"), "back to 1280x720, kept");

    /* The UI's colours (display.ui_format, where the board has the
     * choice: this one's 32 bits in force): saved at once, in force after
     * a reboot, said under it while the saved one is not in use. */
    lv_obj_t *uf = nth_of(&lv_dropdown_class, 2);
    const char *ufn = "In force after a reboot.";
    CHECK(find("UI colours", 0) && uf && lv_dropdown_get_selected(uf) == 0 && !find(ufn, 0),
          "Output: UI colours, ARGB8888 in force, no note");
    if (uf) dd_pick(uf, 1);
    run(10);
    config_get(&c);
    CHECK(!strcmp(c.display.ui_format, "argb1555") && find(ufn, 0),
          "ARGB1555: saved at once (%s), in force after a reboot", c.display.ui_format);
    if (uf) dd_pick(uf, 0);
    run(10);
    config_get(&c);
    CHECK(!strcmp(c.display.ui_format, "argb8888") && !find(ufn, 0),
          "back to ARGB8888, the one in force: no note (%s)", c.display.ui_format);
    run(VG_DURATION_TOAST);                     /* its toast gone before the page's picture */

    /* The picture, the margins and the volume: in force and saved as
     * they change, without Save. */
    CHECK(find("Picture", 0) && find("Margins (overscan)", 0) && find("Volume", 0),
          "Output: picture, margins, volume");
    dd_pick(nth_of(&lv_dropdown_class, 3), 1);          /* Bright (after the resolution, UI size and colours) */
    config_get(&c);
    CHECK(!strcmp(c.display.picture, "bright") && g_picture.contrast == 60 && g_picture.luma == 50,
          "Bright: in force and saved (%s, contrast %u)", c.display.picture, g_picture.contrast);
    lv_obj_t *sl = nth_of(&lv_slider_class, 1);         /* top (0 is the Volume, in Output) */
    if (sl) {
        lv_obj_add_state(sl, LV_STATE_PRESSED);         /* dragged: in force, not saved */
        lv_slider_set_value(sl, 4, LV_ANIM_OFF);
        lv_obj_send_event(sl, LV_EVENT_VALUE_CHANGED, NULL);
        config_get(&c);
        CHECK(g_margins.top == 4 && c.display.margin_top == 0 && find("4 %", 0), "dragged: 4 %% shown, not saved");
        lv_obj_remove_state(sl, LV_STATE_PRESSED);
        lv_obj_send_event(sl, LV_EVENT_RELEASED, NULL);
        run(50);
        config_get(&c);
        CHECK(c.display.margin_top == 4, "let go: saved (%d)", c.display.margin_top);
    } else {
        CHECK(0, "the margins' sliders");
    }
    sl = nth_of(&lv_slider_class, 4);                   /* right, from the keyboard: saved at once */
    if (sl) {
        lv_slider_set_value(sl, 2, LV_ANIM_OFF);
        lv_obj_send_event(sl, LV_EVENT_VALUE_CHANGED, NULL);
        run(50);
        config_get(&c);
        CHECK(g_margins.right == 2 && g_margins.top == 4 && c.display.margin_right == 2,
              "a key: in force and saved (%u, %d)", g_margins.right, c.display.margin_right);
    }
    sl = nth_of(&lv_slider_class, 0);                   /* Volume, in Output: no Mute, no note */
    CHECK(sl && find("Volume", 0) && !find("Mute", 0) && !find("Sound (HDMI)", 0) && !nth_of(&lv_switch_class, 0),
          "Output: a Volume slider, nothing else for sound");
    if (sl) {
        lv_slider_set_value(sl, 55, LV_ANIM_OFF);
        lv_obj_send_event(sl, LV_EVENT_VALUE_CHANGED, NULL);
        run(50);
        config_get(&c);
        CHECK(g_volume == 55 && !g_mute && c.display.hdmi_volume == 55 && !c.display.hdmi_mute,
              "volume 55: in force and saved (%u %d, %d %d)", g_volume, g_mute, c.display.hdmi_volume, c.display.hdmi_mute);
        lv_obj_scroll_to_view_recursive(sl, LV_ANIM_OFF);
    }
    shot("display_output");
    lv_obj_t *none = find(LV_SYMBOL_REFRESH "  No margins", 0);
    CHECK(none, "No margins");
    if (none) click_obj(none);
    run(50);
    config_get(&c);
    CHECK(overscan_none(&g_margins) && !c.display.margin_top && !c.display.margin_right, "No margins: all 0");
    dd_pick(nth_of(&lv_dropdown_class, 3), 0);          /* back to Standard */
    config_get(&c);
    CHECK(!strcmp(c.display.picture, "standard") && g_picture.contrast == 50, "Standard again");

    /* OSD: the clock, the names, the icons, the video and the tiles, one
     * page with a section each, taller than the screen. */
    click_text("OSD");
    CHECK(find("Clock", 0) && find("Camera names", 0) && find("Status icons", 0) && find("Video", 0) &&
              find("Tiles", 0) && find("Date", 0) && find("Video aspect", 0) && find("Lines between tiles", 0),
          "OSD: its five sections");
    lv_obj_t *last = nth_of(&lv_switch_class, 3), *pane = osd_pane();
    CHECK(nth_of(&lv_dropdown_class, 10) && !nth_of(&lv_dropdown_class, 11) && last && !nth_of(&lv_switch_class, 4),
          "OSD: 11 drop-downs, 4 switches");
    CHECK(pane && lv_obj_get_scroll_y(pane) == 0 && lv_obj_get_scroll_bottom(pane) > 0 && below_screen(last),
          "OSD: taller than the screen, at its top");
    run(VG_DURATION_TOAST);                     /* the resolution's toast gone */
    shot("display_osd");

    /* Every section changed, one Save: the clock bottom centre, large, on
     * a box, 12-hour (ui.*); the names top right without an outline; the
     * icons top right on a box; the video stretched. */
    dd_pick(nth_of(&lv_dropdown_class, 0), 5);
    dd_pick(nth_of(&lv_dropdown_class, 1), 2);
    dd_pick(nth_of(&lv_dropdown_class, 2), 2);
    dd_pick(nth_of(&lv_dropdown_class, 4), 1);          /* 12-hour */
    dd_pick(nth_of(&lv_dropdown_class, 5), 3);          /* names: top right */
    dd_pick(nth_of(&lv_dropdown_class, 7), 1);          /* no outline */
    dd_pick(nth_of(&lv_dropdown_class, 8), 1);          /* icons: top right, next to the name */
    dd_pick(nth_of(&lv_dropdown_class, 9), 2);          /* box */
    dd_pick(nth_of(&lv_dropdown_class, 10), 1);         /* stretch */
    unsigned gen0 = config_generation();
    click_text(SAVE);
    run(300);
    config_get(&c);
    CHECK(!strcmp(c.display.clock_position, "bottom-center") && !strcmp(c.display.clock_size, "large") &&
          !strcmp(c.display.clock_background, "box") && !strcmp(c.ui.time_format, "12h"),
          "clock saved: %s %s %s %s", c.display.clock_position, c.display.clock_size, c.display.clock_background,
          c.ui.time_format);
    CHECK(!strcmp(c.display.name_position, "top-right") && !strcmp(c.display.name_background, "none") &&
          !strcmp(c.display.icons_position, "top-right") && !strcmp(c.display.icons_background, "box"),
          "names and icons saved");
    CHECK(!strcmp(c.display.video_aspect, "stretch"), "video aspect saved: %s", c.display.video_aspect);
    CHECK(config_generation() == gen0 + 2, "one write for display, one for ui (%u)", config_generation() - gen0);
    CHECK(find("Saved", 1), "Saved");
    lv_obj_t *clk = osd_clock();
    if (clk) {
        int x, y;
        center_of(clk, &x, &y);
        CHECK(x > W / 2 - 20 && x < W / 2 + 20 && y > H - 40, "the clock at the bottom centre (%d, %d)", x, y);
        CHECK(lv_obj_get_style_text_font(clk, 0) == ui_tnum_font(VG_FONT_LG_LV) &&
                  lv_obj_get_style_bg_opa(clk, 0) == LV_OPA_COVER,
              "large (equal digits), on an opaque box");
    } else {
        CHECK(0, "the clock in 12-hour time on the live view");
    }
    dd_pick(nth_of(&lv_dropdown_class, 10), 2);         /* fill */
    click_text(SAVE);
    run(300);
    config_get(&c);
    CHECK(!strcmp(c.display.video_aspect, "fill"), "video aspect fill saved: %s", c.display.video_aspect);
    dd_pick(nth_of(&lv_dropdown_class, 10), 0);
    click_text(SAVE);
    run(300);
    config_get(&c);
    CHECK(!strcmp(c.display.video_aspect, "fit"), "and back to fit: %s", c.display.video_aspect);

    /* The keyboard reaches every field, the page scrolling to it (one
     * plugged in for this, unplugged after). */
    if (pipe(g_kbd) == 0) {
        fcntl(g_kbd[0], F_SETFL, O_NONBLOCK);
        input_evdev_attach_keyboard(g_kbd[0], "test keyboard");
    }
    run(50);
    lv_obj_scroll_to_y(pane, 0, LV_ANIM_OFF);
    lv_obj_t *seen_w[24];
    int n_seen = 0;
    for (int i = 0; i < 40 && focused() != last; ++i) {
        key(KEY_TAB);
        lv_obj_t *f = focused();
        if (f && (lv_obj_check_type(f, &lv_dropdown_class) || lv_obj_check_type(f, &lv_switch_class))) {
            int dup = 0;
            for (int k = 0; k < n_seen; ++k) dup |= seen_w[k] == f;
            if (!dup && n_seen < 24) seen_w[n_seen++] = f;
        }
    }
    run(500);                                   /* the scroll's animation */
    lv_area_t la, pa;
    lv_obj_get_coords(last, &la);
    lv_obj_get_coords(pane, &pa);
    CHECK(focused() == last && n_seen == 15, "Tab: every field in turn, to the last (%d)", n_seen);
    CHECK(lv_obj_get_scroll_y(pane) > 0 && la.y1 >= pa.y1 && la.y2 <= pa.y2, "scrolled to it (%d, %d..%d in %d..%d)",
          (int)lv_obj_get_scroll_y(pane), la.y1, la.y2, pa.y1, pa.y2);
    lv_obj_scroll_to_y(pane, LV_COORD_MAX, LV_ANIM_OFF);   /* the end, help and all */
    run(50);
    shot("display_osd_end");
    close(g_kbd[1]);
    g_kbd[1] = -1;
    run(200);
    button(BTN_RIGHT);
    CHECK(!ui_page_top(), "back on the live view");
    lv_obj_t *gate = find("Gate", 0);
    if (gate) {
        int x, y;
        center_of(gate, &x, &y);
        CHECK(x > 500 && x < 640 && y < 40, "Gate's name at its tile's top right (%d, %d)", x, y);
    }
    lv_obj_t *t = tile("Gate"), *row = NULL;
    for (uint32_t i = 0; t && i < lv_obj_get_child_count(t); ++i)
        if (icon_shown(lv_obj_get_child(t, (int32_t)i), &ui_icon_rec)) row = lv_obj_get_child(t, (int32_t)i);
    if (row && gate) {
        lv_area_t a, b;
        lv_obj_get_coords(gate, &a);
        lv_obj_get_coords(row, &b);
        CHECK(b.y1 > a.y2 && b.x2 > 600 && lv_obj_get_style_bg_opa(row, 0) == LV_OPA_COVER,
              "the icons below the name, on a box (%d > %d)", b.y1, a.y2);
    } else {
        CHECK(0, "Gate's icons");
    }
    /* The toolbar goes where the icons are: on their line at the top,
     * beside them, below the name (the snapshot button S brings up on
     * the selected tile, CAM1's, the pointer left where it is). */
    ui_live_key('s', 0);
    run(100);
    CHECK(toolbar_on_icons_line(tile("Gate"), 0, "Gate"), "the toolbar on the icons' line at the top right");
    run(1000);

    /* The clock at the top left, the names there too: the first tile's
     * name moves below the clock, the others stay at the top. */
    CHECK(put_display("{\"clock_position\":\"top-left\",\"name_position\":\"top-left\"}") == CONFIG_OK,
          "clock and names top left");
    clk = osd_clock();
    lv_obj_t *yard = find("Yard", 0);
    gate = find("Gate", 0);
    if (clk && gate && yard) {
        lv_area_t a, g, y;
        lv_obj_get_coords(clk, &a);
        lv_obj_get_coords(gate, &g);
        lv_obj_get_coords(yard, &y);
        CHECK(g.y1 > a.y2 && y.y1 < a.y2 && lv_obj_get_style_bg_opa(clk, 0) == LV_OPA_TRANSP,
              "Gate below the outlined clock (%d > %d), Yard at the top (%d)", g.y1, a.y2, y.y1);
    } else {
        CHECK(0, "clock, Gate and Yard");
    }
    /* The clock at the top centre, a name at its tile's top right: moved. */
    CHECK(put_display("{\"clock_position\":\"top-center\",\"clock_size\":\"xlarge\","
                      "\"name_position\":\"top-right\"}") == CONFIG_OK, "clock top centre");
    clk = osd_clock();
    gate = find("Gate", 0);
    yard = find("Yard", 0);
    if (clk && gate && yard) {
        lv_area_t a, g, y;
        lv_obj_get_coords(clk, &a);
        lv_obj_get_coords(gate, &g);
        lv_obj_get_coords(yard, &y);
        CHECK(a.x1 < 640 && a.x2 > 640 && g.y1 > a.y2 && y.y1 < a.y2, "Gate below it (%d > %d), Yard not (%d)",
              g.y1, a.y2, y.y1);
    } else {
        CHECK(0, "clock, Gate and Yard");
    }
    /* Auto: the camera's own name on its picture is not said twice. */
    CHECK(put_display("{\"name_position\":\"auto\"}") == CONFIG_OK && find("Gate", 0) && find("Yard", 0), "auto: the names");
    g_own_name = 1;
    run(1500);
    CHECK(!find("Gate", 0) && find("Yard", 0), "auto: CAM1 draws its own: ours is gone, the others stay");
    ui_live_key('s', 0);                /* the toolbar up and down does not bring it back */
    run(1500);
    CHECK(!find("Gate", 0), "auto: ... with the toolbar too");
    g_own_name = 0;
    run(1500);
    CHECK(find("Gate", 0), "auto: it draws none any more: ours is back");
    g_own_name = 1;
    CHECK(put_display("{\"name_position\":\"bottom-left\"}") == CONFIG_OK && find("Gate", 0),
          "a corner chosen: the name whatever the camera draws");
    g_own_name = 0;
    CHECK(put_display("{\"clock_position\":\"off\",\"name_position\":\"off\"}") == CONFIG_OK, "no clock");
    CHECK(!osd_clock() && !find("Gate", 0) && icon_shown(first_tile(), &ui_icon_rec),
          "no clock, no names; the icons stay");

    /* The switches: REC off on Status icons; Tiles without lines, with
     * the alarm frame, which the first tile's events (motion) bring up. */
    lv_obj_t *t0 = first_tile();
    CHECK(t0 && lv_obj_get_style_border_width(t0, 0) == 1 && !alarm_frame_shown(t0),
          "by default: a line around the tile, no alarm frame");
    button(BTN_RIGHT);
    click_text("Display");
    click_text("OSD");
    lv_obj_t *rec_sw = nth_of(&lv_switch_class, 0), *ev_sw = nth_of(&lv_switch_class, 1);
    CHECK(find("REC", 0) && find("Alarms", 0) && rec_sw && ev_sw && lv_obj_has_state(rec_sw, LV_STATE_CHECKED) &&
              lv_obj_has_state(ev_sw, LV_STATE_CHECKED),
          "Status icons: REC and Alarms, both on");
    if (rec_sw) click_obj(rec_sw);
    lv_obj_t *div_sw = nth_of(&lv_switch_class, 2), *frame_sw = nth_of(&lv_switch_class, 3);
    CHECK(find("Lines between tiles", 0) && find("Alarm frame", 0) && div_sw && frame_sw &&
              lv_obj_has_state(div_sw, LV_STATE_CHECKED) && !lv_obj_has_state(frame_sw, LV_STATE_CHECKED),
          "Tiles: lines on, the alarm frame off");
    if (div_sw) click_obj(div_sw);
    if (frame_sw) click_obj(frame_sw);
    click_text(SAVE);
    run(300);
    config_get(&c);
    CHECK(!c.display.rec_icon && c.display.alarm_icons && !c.display.tile_dividers && c.display.alert_frame,
          "switches saved: %d %d %d %d", c.display.rec_icon, c.display.alarm_icons, c.display.tile_dividers,
          c.display.alert_frame);
    button(BTN_RIGHT);
    CHECK(!ui_page_top(), "back on the live view");
    t0 = first_tile();
    CHECK(t0 && !icon_shown(t0, &ui_icon_rec) && icon_shown(t0, &ui_icon_ev_motion), "no REC, the motion icon");
    CHECK(t0 && lv_obj_get_style_border_width(t0, 0) == 0, "no line around the tile");
    int seen = 0;
    for (int i = 0; i < 8; ++i) {
        run(250);
        seen |= alarm_frame_shown(first_tile()) ? 1 : 2;
    }
    CHECK(seen == 3, "the alarm frame on the first tile, blinking (%d)", seen);
    CHECK(put_display("{\"alarm_icons\":false}") == CONFIG_OK && !icon_shown(first_tile(), &ui_icon_ev_motion) &&
              !alarm_frame_shown(first_tile()),
          "alarm icons off; the frame back off with the defaults");
    CHECK(put_display("{}") == CONFIG_OK, "the defaults");
    clk = osd_clock();
    CHECK(clk && lv_obj_get_style_bg_opa(clk, 0) == LV_OPA_TRANSP, "an outlined clock by default");
    const char *fmt = "{\"language\":\"en\",\"date_format\":\"YYYY-MM-DD\",\"time_format\":\"24h\"}";
    schema_errors_t e;
    memset(&e, 0, sizeof e);
    config_put_json("ui", fmt, strlen(fmt), &e);
    run(300);
}

/* The live view's clock on the screen now (the clock subject's text). */
static lv_obj_t *clock_now(void)
{
    const char *t = lv_subject_get_string(&ui_subj_clock);
    lv_obj_t *scr = lv_screen_active();
    for (uint32_t i = 0; i < lv_obj_get_child_count(scr); ++i) {
        lv_obj_t *o = lv_obj_get_child(scr, (int32_t)i);
        if (lv_obj_check_type(o, &lv_label_class) && !tcmp(lv_label_get_text(o), t)) return o;
    }
    return NULL;
}

/* The clock does not move as its digits change (narrow 1s, wide 8s): in
 * every place, size and background, date and time alike. */
static void test_clock_digits(void)
{
    static const time_t k_t[2] = { 1321009871, 3744565138 };   /* 2011-11-11 11:11:11, 2088-08-28 20:58:58 */
    static const char *const k_pos[] = { "top-left", "top-center", "top-right", "bottom-left", "bottom-center",
                                         "bottom-right" };
    static const char *const k_bg[] = { "outline", "none", "box" };
    static const char *const k_size[] = { "small", "xlarge" };
    time_t now0 = g_now;
    int moved = 0, n = 0, blank = 0;
    for (size_t p = 0; p < sizeof k_pos / sizeof *k_pos; ++p)
        for (size_t b = 0; b < sizeof k_bg / sizeof *k_bg; ++b)
            for (size_t z = 0; z < sizeof k_size / sizeof *k_size; ++z) {
                char json[160];
                snprintf(json, sizeof json, "{\"clock_position\":\"%s\",\"clock_background\":\"%s\","
                         "\"clock_size\":\"%s\"}", k_pos[p], k_bg[b], k_size[z]);
                put_display(json);
                lv_area_t a[2];
                int ok = 1;
                for (int i = 0; i < 2; ++i) {
                    g_now = k_t[i];
                    ui_app_refresh();
                    run(50);
                    lv_obj_t *clk = clock_now();
                    ok &= clk != NULL;
                    if (clk) lv_obj_get_coords(clk, &a[i]);
                    /* every character a glyph of the clock's font (a failed lookup
                     * draws an empty box where the digit should be) */
                    const char *txt = clk ? lv_label_get_text(clk) : "";
                    for (const char *c = txt; clk && *c; ++c) {
                        lv_font_glyph_dsc_t g;
                        if (*c != ' ' && !lv_font_get_glyph_dsc(lv_obj_get_style_text_font(clk, LV_PART_MAIN), &g,
                                                               (uint32_t)(unsigned char)*c, 0)) {
                            ++blank;
                            fprintf(stderr, "%s %s %s: no glyph for '%c'\n", k_pos[p], k_bg[b], k_size[z], *c);
                            break;
                        }
                    }
                }
                ++n;
                if (!ok || memcmp(&a[0], &a[1], sizeof a[0])) {
                    ++moved;
                    fprintf(stderr, "%s %s %s: %d,%d-%d,%d then %d,%d-%d,%d\n", k_pos[p], k_bg[b], k_size[z],
                            a[0].x1, a[0].y1, a[0].x2, a[0].y2, a[1].x1, a[1].y1, a[1].x2, a[1].y2);
                }
            }
    CHECK(!moved, "the clock stays put as its digits change (%d of %d moved)", moved, n);
    CHECK(!blank, "the clock's characters have glyphs with every background (%d without)", blank);
    /* ... where Montserrat's own digits would not. */
    g_now = k_t[0];
    ui_app_refresh();
    char t0[48];
    snprintf(t0, sizeof t0, "%s", lv_subject_get_string(&ui_subj_clock));
    g_now = k_t[1];
    ui_app_refresh();
    const char *t1 = lv_subject_get_string(&ui_subj_clock);
    const lv_font_t *f = VG_FONT_XL_LV;
    CHECK(lv_text_get_width(t0, (uint32_t)strlen(t0), f, 0) != lv_text_get_width(t1, (uint32_t)strlen(t1), f, 0) &&
              lv_text_get_width(t0, (uint32_t)strlen(t0), ui_tnum_font(f), 0) ==
                  lv_text_get_width(t1, (uint32_t)strlen(t1), ui_tnum_font(f), 0),
          "\"%s\" and \"%s\": as wide only with equal digits", t0, t1);
    g_now = now0;
    ui_app_refresh();
    put_display("{}");
}

/* ---- Alarm: the rules on the page, the popup, the chip, F9 ------------------------------------ */

/* The first object of class `cls` under `o` (in tree order, visible). */
static lv_obj_t *first_of(lv_obj_t *o, const lv_obj_class_t *cls)
{
    if (!o) return NULL;
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *c = lv_obj_get_child(o, (int32_t)i);
        if (lv_obj_check_type(c, cls) && visible(c)) return c;
        lv_obj_t *r = first_of(c, cls);
        if (r) return r;
    }
    return NULL;
}

/* The settings row (or table row) whose label says `label`, and a widget in it. */
static void file_sha256(const char *path, char hex[65])
{
    unsigned char h[32] = { 0 }, buf[65536];
    mbedtls_sha256_context c;
    mbedtls_sha256_init(&c);
    mbedtls_sha256_starts(&c, 0);
    FILE *f = fopen(path, "rb");
    size_t n;
    while (f && (n = fread(buf, 1, sizeof buf, f)) > 0) mbedtls_sha256_update(&c, buf, n);
    if (f) fclose(f);
    mbedtls_sha256_finish(&c, h);
    mbedtls_sha256_free(&c);
    for (int i = 0; i < 32; ++i) snprintf(hex + 2 * i, 3, "%02x", h[i]);
}

/* The models page as the screenshot shows it: the test's directory as
 * /mnt/nfs/models, the disk's room and the check's time fixed, so the
 * picture does not change from run to run; the rest is the real model. */
#define NFS_SHOWN "/mnt/nfs/models"
static const ui_models_t *g_real_models;
static ui_models_t        g_shown_models;
static char               g_nfs_real[256];

static void nfs_sub(char *s, size_t cap, const char *from, const char *to)
{
    char *at = from[0] ? strstr(s, from) : NULL;
    if (!at) return;
    char tail[512];
    snprintf(tail, sizeof tail, "%s", at + strlen(from));
    snprintf(at, cap - (size_t)(at - s), "%s%s", to, tail);
}

static void shown_status(ui_models_st_t *o)
{
    g_real_models->status(o);
    nfs_sub(o->path, sizeof o->path, g_nfs_real, NFS_SHOWN);
    nfs_sub(o->install_dir, sizeof o->install_dir, g_nfs_real, NFS_SHOWN);
    nfs_sub(o->dl_msg, sizeof o->dl_msg, g_nfs_real, NFS_SHOWN);
    if (o->free_bytes) o->free_bytes = 120ull << 30;
    if (o->checked) o->checked = 1796032800;            /* 2026-11-30 */
}

static int shown_set(const char *path, const char *plates, char *err, size_t cap)
{
    char real[256];
    snprintf(real, sizeof real, "%s", path ? path : "");
    nfs_sub(real, sizeof real, NFS_SHOWN, g_nfs_real);
    return g_real_models->set(real, plates, err, cap);
}

/* A stand-in for GitHub's releases of OpenIPC/nvtnpu-models under `root`,
 * reached by file:// (VIGIL_MODELS_API): lpr-world-v2 (v3) and the fixed
 * names (v2) at their real sizes, as sparse files of nothing; and master's
 * tree with the face detector yunet-160x160, in no release, its sha256 in
 * master's SHA256SUMS (curl's file:// ignores the tree's ?recursive=1). */
static void models_fixture(const char *root)
{
    static const struct { const char *tag, *name; long size; } k_assets[] = {
        { "v3", "lpr-spotter-v13b.nvtm", 1348152 }, { "v3", "lpr-world-v2-stn.nvtm", 18796 },
        { "v3", "lpr-world-v2-stn_head.bin", 9524 }, { "v3", "lpr-world-v2-rec.nvtm", 8714140 },
        { "v3", "lpr-world-v2-dec.bin", 1307532 }, { "v3", "lpr-world-v2-region.bin", 199228 },
        { "v3", "lpr-world-v2.json", 0 }, { "v2", "lpr_spotter.nvtm", 1348152 }, { "v2", "lpr_stn.nvtm", 18796 },
        { "v2", "lpr_stn_head.bin", 9524 }, { "v2", "lpr_rec.nvtm", 4527244 }, { "v2", "lpr_dec.bin", 1202880 },
        { "v2", "lpr_recognizer.json", 0 },
    };
    static const char *const k_world =
        "{\"name\": \"lpr-world-v2\", \"files\": {\"spotter\": \"lpr-spotter-v13b\", \"stn\": \"lpr-world-v2-stn\", "
        "\"rec\": \"lpr-world-v2-rec\", \"decoder\": \"lpr-world-v2-dec.bin\", \"region\": \"lpr-world-v2-region.bin\"}, "
        "\"region_head\": {\"codes\": [\"ru\", \"cn\", \"nl\", \"de\", \"be\", \"fr\", \"pl\", \"es\", \"it\"]}}";
    static const char *const k_ru =
        "{\"model\": {\"name\": \"lpr_recognizer\", \"output\": \"text\", \"files\": {\"lpr_stn.nvtm\": \"\", "
        "\"lpr_stn_head.bin\": \"\", \"lpr_rec.nvtm\": \"\", \"lpr_dec.bin\": \"\"}}}";
    char p[700], cmd[800];
    snprintf(cmd, sizeof cmd, "mkdir -p '%s/repos/OpenIPC/nvtnpu-models' '%s/dl'", root, root);
    if (system(cmd)) return;
    char *rel = malloc(16384);
    if (!rel) return;
    size_t n = 0;
    for (int r = 0; r < 2; ++r) {
        const char *tag = r ? "v2" : "v3";
        n += (size_t)snprintf(rel + n, 16384 - n, "%s{\"tag_name\": \"%s\", \"published_at\": \"2026-12-%s\", \"assets\": [",
                              r ? ", " : "[", tag, r ? "05T14:48:32Z" : "10T16:50:54Z");
        int first = 1;
        for (size_t i = 0; i < sizeof k_assets / sizeof k_assets[0]; ++i) {
            if (strcmp(k_assets[i].tag, tag)) continue;
            snprintf(p, sizeof p, "%s/dl/%s", root, k_assets[i].name);
            long size = k_assets[i].size;
            FILE *f = fopen(p, "wb");
            if (!f) continue;
            if (!size) {
                const char *t = !strcmp(k_assets[i].name, "lpr-world-v2.json") ? k_world : k_ru;
                fputs(t, f);
                size = (long)strlen(t);
            } else if (ftruncate(fileno(f), size)) {
            }
            fclose(f);
            char hex[65];
            file_sha256(p, hex);
            n += (size_t)snprintf(rel + n, 16384 - n, "%s{\"name\": \"%s\", \"size\": %ld, \"digest\": \"sha256:%s\", "
                                  "\"browser_download_url\": \"file://%s\"}", first ? "" : ", ", k_assets[i].name, size, hex, p);
            first = 0;
        }
        n += (size_t)snprintf(rel + n, 16384 - n, "]}");
    }
    snprintf(rel + n, 16384 - n, "]");
    snprintf(p, sizeof p, "%s/repos/OpenIPC/nvtnpu-models/releases", root);
    FILE *f = fopen(p, "w");
    if (f) {
        fputs(rel, f);
        fclose(f);
    }
    free(rel);
    /* master */
    snprintf(cmd, sizeof cmd, "mkdir -p '%s/repos/OpenIPC/nvtnpu-models/git/trees' '%s/raw/OpenIPC/nvtnpu-models/master/out'",
             root, root);
    if (system(cmd)) return;
    char y[700], yj[700], hy[65], hj[65];
    snprintf(y, sizeof y, "%s/raw/OpenIPC/nvtnpu-models/master/out/yunet-160x160.nvtm", root);
    snprintf(yj, sizeof yj, "%s/raw/OpenIPC/nvtnpu-models/master/out/yunet-160x160.json", root);
    static const char *const k_yj = "{\"model\": {\"name\": \"yunet-160x160\", \"output\": \"faces\"}}";
    if ((f = fopen(y, "wb"))) {
        if (ftruncate(fileno(f), 727988)) {}
        fclose(f);
    }
    if ((f = fopen(yj, "wb"))) {
        fputs(k_yj, f);
        fclose(f);
    }
    file_sha256(y, hy);
    file_sha256(yj, hj);
    snprintf(p, sizeof p, "%s/raw/OpenIPC/nvtnpu-models/master/SHA256SUMS", root);
    if ((f = fopen(p, "w"))) {
        fprintf(f, "%s  out/yunet-160x160.nvtm\n%s  out/yunet-160x160.json\n", hy, hj);
        fclose(f);
    }
    snprintf(p, sizeof p, "%s/repos/OpenIPC/nvtnpu-models/git/trees/master", root);
    if ((f = fopen(p, "w"))) {
        fprintf(f, "{\"tree\": [{\"path\": \"SHA256SUMS\", \"type\": \"blob\", \"size\": 200}, "
                   "{\"path\": \"out/yunet-160x160.json\", \"type\": \"blob\", \"size\": %zu}, "
                   "{\"path\": \"out/yunet-160x160.nvtm\", \"type\": \"blob\", \"size\": 727988}]}",
                strlen(k_yj));
        fclose(f);
    }
}

/* Waits (real time: a download's curl runs) for `text` on the screen. */
static int wait_screen(const char *text, int secs)
{
    for (int i = 0; i < secs * 20; ++i) {
        if (find(text, 1)) return 1;
        usleep(50 * 1000);
        run(50);
    }
    return find(text, 1) != NULL;
}

static lv_obj_t *row_with(const char *label)
{
    lv_obj_t *l = find(label, 0);
    return l ? lv_obj_get_parent(l) : NULL;
}

static lv_obj_t *switch_in_row(const char *label) { return first_of(row_with(label), &lv_switch_class); }

static void set_switch(lv_obj_t *sw, int on)
{
    if (!sw || !!lv_obj_has_state(sw, LV_STATE_CHECKED) == !!on) return;
    click_obj(sw);
}

static int g_alarm_buzz = -1;
static void alarm_buzz(void *u, int on)
{
    (void)u;
    char err[96];
    g_alarm_buzz = on;
    app_buzzer(on, err, sizeof err);
}

/* The engine's turn at `t`, the screen's clock there too. */
static void alarm_turn(time_t t)
{
    g_now = t;
    alarm_process(t);
    ui_app_refresh();
    run(100);
}

/* Events' camera: its button (after "Camera") opens the list of channels. */
static void ev_cam_menu(void)
{
    lv_obj_t *top = row_with("Camera");
    lv_obj_t *b = top ? lv_obj_get_child(top, 1) : NULL;
    CHECK(b != NULL, "the camera's button");
    if (b) click_obj(b);
    run(100);
}

/* Channel `ch`'s line in that list (on the top layer). */
static lv_obj_t *ev_cam_item_in(lv_obj_t *o, const char *ref)
{
    if (lv_obj_check_type(o, &lv_button_class) && lv_obj_get_child_count(o)) {
        lv_obj_t *l = lv_obj_get_child(o, 0);
        const char *t = lv_obj_check_type(l, &lv_label_class) ? lv_label_get_text(l) : "";
        size_t n = strlen(ref);
        if (!strncmp(t, ref, n) && (!t[n] || t[n] == ' ' || t[n] == '-')) return o;
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *r = ev_cam_item_in(lv_obj_get_child(o, (int32_t)i), ref);
        if (r) return r;
    }
    return NULL;
}

static lv_obj_t *ev_cam_item(int ch)
{
    char ref[16];
    ui_chan_num(ch, ref, sizeof ref);
    return ev_cam_item_in(lv_layer_top(), ref);
}

static lv_obj_t *refused_chan(lv_obj_t *o, const char *num);

/* Copy to...'s check box whose text starts with `prefix` ("All", "D03"). */
static lv_obj_t *copy_box_in(lv_obj_t *o, const char *prefix)
{
    if (lv_obj_check_type(o, &lv_checkbox_class)) {
        const char *t = lv_checkbox_get_text(o);
        size_t n = strlen(prefix);
        if (!strncmp(t, prefix, n) && (!t[n] || t[n] == ' ' || t[n] == '-')) return o;
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *r = copy_box_in(lv_obj_get_child(o, (int32_t)i), prefix);
        if (r) return r;
    }
    return NULL;
}

static lv_obj_t *copy_box(const char *prefix) { return copy_box_in(lv_layer_top(), prefix); }
static int ticked(lv_obj_t *o) { return o && lv_obj_has_state(o, LV_STATE_CHECKED); }

static void test_alarm_pages(void)
{
    while (ui_page_top()) button(BTN_RIGHT);
    run(VG_DURATION_TOAST);
    config_edit("hooks", edit_two_hooks);       /* the rule editor's Webhook lists them */
    alarm_reset();
    static const alarm_ops_t ops = { .buzzer = alarm_buzz };
    alarm_set_ops(&ops);

    move_to(W / 2, H - 1);
    run(300);
    click_text("Main menu");
    click_text("EVENTS");
    CHECK(ui_page_top() && find("Live alarms", 0) && find("Nothing is going off.", 0) && !find(SAVE, 0),
          "EVENTS: Live alarms, nothing on, nothing to save");

    /* Gate's question of what it reports stays out (its address answers
     * nobody here): asked, and the answer never comes, whatever the time
     * this run takes; a real question would fail at a time of its own. */
    {
        cio_caps_t asking = { .state = CIO_BUSY, .inputs = -1, .outputs = -1 };
        cam_io_put(0, &asking);
    }
    /* Camera events: Yard's motion shown full screen, mailed, PTZ Gate to 3, not on Sundays. */
    nav_to("Camera events");
    CHECK(find("The switch arms the event's actions", 1) && find("Motion", 0) && find("Line crossing", 0) &&
              find("Alarm input", 0) && find("Listed plate", 0) && btn("Copy to..."),
          "Camera events: a row per event, Listed plate among them, Copy to...");
    CHECK(find("D01-Gate  " LV_SYMBOL_DOWN, 0), "the first camera picked: Gate");
    /* the camera's list: every channel, those without a camera dimmed */
    ev_cam_menu();
    {
        static vigil_config_t ac;
        config_get(&ac);
        int right = 1, n = 0;
        for (int i = 0; i < g_model.channels && right; ++i) {
            lv_obj_t *b = ev_cam_item(i);
            n += b != NULL;
            right = b && dimmed(b) == !(i < ac.n_cameras && ac.cameras[i].addr.protocol[0]);
        }
        CHECK(right && n == g_model.channels, "the camera's list: every channel, those without a camera dimmed (%d)", n);
    }
    shot("events_camera_pick");
    {
        /* Yard says over NETIP what it reports: no faces, no animals, motion and tamper */
        cio_caps_t cc = { .state = CIO_KNOWN, .said = CH_EV_MOTION | CH_EV_FACE | CH_EV_TAMPER | CH_EV_ANIMAL,
                          .events = CH_EV_MOTION | CH_EV_TAMPER, .inputs = 0, .outputs = 1, .when = 1795000000 };
        snprintf(cc.via, sizeof cc.via, "netip");
        cam_io_put(1, &cc);
    }
    click_obj(ev_cam_item(1));
    run(100);
    CHECK(find_in(row_with("Face"), "Not supported by this camera (it says so over NETIP)", 0) &&
              find_in(row_with("Animal"), "Not supported by this camera", 1) && !find_in(row_with("Human"), "Not supported", 1),
          "what Yard says it reports: Face and Animal greyed with the reason, Human (not said) as its protocol can");
    CHECK(find("Rows as the camera says over NETIP", 1) && find("It has 1 alarm output.", 1) && find("Ask again", 1),
          "... said above the rows, Ask again");
    CHECK(find("Plate", 0) && find("Listed plate", 0), "Plate (any read) and Listed plate rows");
    CHECK(find("D02-Yard  " LV_SYMBOL_DOWN, 0) && !find("Its events from", 0) && !find("Events from", 0) &&
              find("Off: shown and listed only", 0),
          "Yard picked: its events, all off; where they come from is the camera's own setting, not here");
    set_switch(switch_in_row("Motion"), 1);
    run(100);
    lv_obj_t *mrow = row_with("Motion");
    CHECK(btn_in(mrow, "Schedule") && btn_in(mrow, "Actions") && find_in(mrow, "Always", 0) &&
              find_in(mrow, "Message", 0),
          "Motion on: its Schedule (Always) and Actions (a message), each a field to open");
    click_obj(btn_in(mrow, "Actions"));
    run(100);
    CHECK(find("Motion \xc2\xb7 CAM2 \xe2\x80\x94 actions", 0) && find("Show full screen", 0) && find("PTZ camera", 0) &&
              !find("Copy the day to all days", 1) && !find("Enabled", 0),
          "the actions editor: today's without its schedule (and the switch is the row's)");
    CHECK(find("whatever its Record schedule says", 1), "Record: records whatever the Record schedule says");
    set_switch(switch_in_row("Show full screen"), 1);
    set_switch(switch_in_row("Mail"), 1);
    lv_obj_t *hdd = row_with("Webhook") ? first_of(row_with("Webhook"), &lv_dropdown_class) : NULL;
    {
        char o[200] = "";
        if (hdd) snprintf(o, sizeof o, "%s", lv_dropdown_get_options(hdd));
        CHECK(hdd && !strcmp(o, "None\nAll\nha\nnodered\nspare") && lv_dropdown_get_selected(hdd) == 0,
              "Webhook: None, All, then each hook (%s)", o);
        if (hdd) lv_dropdown_set_selected(hdd, 2);
    }
    lv_obj_t *ptz = pick_near("PTZ camera");
    pick(ptz, 1);
    CHECK(pick_count(ptz) == 4 && find_in(ptz, "None", 0) && ui_chan_pick_get(ptz) == 1,
          "PTZ camera: None, 1, 2, 3 (%d), 1 chosen", pick_count(ptz));
    lv_obj_t *pre = first_of(row_with("PTZ camera"), &lv_textarea_class);
    if (pre) lv_textarea_set_text(pre, "3");
    CHECK(find("Alarm output", 0) && find("(this one has 2)", 1) && find("Camera's alarm output", 0) &&
              find("This camera says it has 1.", 1) && find("FTP upload", 0) && find("No FTP share is chosen", 1) &&
              find("Tour cameras", 0),
          "the new actions: the recorder's outputs (2 here), the camera's (1, as it said), FTP, a tour");
    lv_obj_t *ta = first_of(row_with("Alarm output"), &lv_textarea_class);
    if (ta) lv_textarea_set_text(ta, "2");
    ta = first_of(row_with("Camera's alarm output"), &lv_textarea_class);
    if (ta) lv_textarea_set_text(ta, "1");
    set_switch(switch_in_row("FTP upload"), 1);
    lv_obj_scroll_to_view_recursive(row_with("Tour cameras"), LV_ANIM_OFF);
    run(100);
    shot("events_actions");
    click_btn("OK");
    run(100);
    mrow = row_with("Motion");
    /* the row's field shows what fits ("...") */
    CHECK(mrow && find_in(mrow, "Full screen, Message, Mail, Webhook ha, PTZ CAM1 " LV_SYMBOL_RIGHT " 3", 1),
          "Yard's motion: what it does, in its row");
    /* its schedule: not on Sundays */
    click_obj(btn_in(mrow, "Schedule"));
    run(100);
    CHECK(find("Motion \xc2\xb7 CAM2 \xe2\x80\x94 schedule", 0) && btn("Always") && btn("Night 22\xe2\x80\x93" "06") &&
              btn("Day 06\xe2\x80\x93" "22") && btn("Custom") && !find("Show full screen", 0),
          "the schedule editor: Always, Night, Day, Custom");
    CHECK(lv_obj_has_state(btn("Always"), LV_STATE_CHECKED) && !find("Copy the day to all days", 1),
          "Always lit; the brushes only for Custom");
    click_btn("Custom");
    run(100);
    click_btn("Off");
    lv_obj_t *grid = NULL, *copy = find(LV_SYMBOL_COPY "  Copy the day to all days", 0);
    if (copy) {
        lv_obj_t *hb = lv_obj_get_parent(lv_obj_get_parent(copy));
        grid = lv_obj_get_child(lv_obj_get_parent(hb), (int32_t)lv_obj_get_index(hb) + 1);
    }
    CHECK(grid != NULL, "the arming week");
    if (grid) {
        lv_obj_scroll_to_view_recursive(grid, LV_ANIM_OFF);
        run(100);
        drag_slots(grid, 6, 0, 47);
    }
    CHECK(lv_obj_has_state(btn("Custom"), LV_STATE_CHECKED), "drawn: Custom");
    shot("events_schedule");
    click_btn("OK");
    run(100);
    CHECK(find_in(row_with("Motion"), "Custom", 0), "Yard's motion: a schedule of its own (Custom)");
    /* tamper in the day, by its preset */
    set_switch(switch_in_row("Tamper"), 1);
    run(100);
    click_obj(btn_in(row_with("Tamper"), "Schedule"));
    run(100);
    click_btn("Day 06\xe2\x80\x93" "22");
    click_btn("OK");
    run(100);
    CHECK(find_in(row_with("Tamper"), "06:00\xe2\x80\x93" "22:00", 0), "Tamper in the day: 06:00-22:00");
    /* a schedule opened and left: no rule of its own made */
    click_obj(btn_in(row_with("Tamper"), "Schedule"));
    run(100);
    click_btn("Always");
    click_obj(button_near(TR(S_CANCEL), 1));       /* the editor's, after the page's */
    run(100);
    CHECK(find_in(row_with("Tamper"), "06:00\xe2\x80\x93" "22:00", 0), "Cancel: the schedule as it was");
    CHECK(!find("Pictures", 0), "a camera's pictures on events are the Snapshot week's, not here");
    run(VG_DURATION_TOAST);
    shot("events_camera");
    static vigil_config_t c, before;
    config_get(&before);
    click_text(SAVE);
    run(100);
    config_get(&c);
    int im = -1, it = -1;
    for (int i = 0; i < c.n_alarm_rules; ++i) {
        if (!strcmp(c.alarm_rule[i].source, "motion")) im = i;
        if (!strcmp(c.alarm_rule[i].source, "tamper")) it = i;
    }
    const config_alarm_rule_t *r = im >= 0 ? &c.alarm_rule[im] : NULL;
    CHECK(c.n_alarm_rules == 2 && r && r->camera == 2 && r->enabled && r->popup && r->mail && r->toast &&
              r->ptz_camera == 1 && !strcmp(r->ptz_preset, "3") && !strcmp(r->hook, "ha") && !r->day[6][0] &&
              r->alarm_out == 2 && r->camera_out == 1 && r->ftp && !r->tour &&
              !r->day[6][CONFIG_DAY_BYTES - 1] && r->day[0][0] == 0xff,
          "saved: Yard's motion rule (%d rules)", c.n_alarm_rules);
    CHECK(it >= 0 && c.alarm_rule[it].camera == 2 && c.alarm_rule[it].enabled &&
              !config_slot_on(c.alarm_rule[it].day[2], 44) && config_slot_on(c.alarm_rule[it].day[2], 30),
          "saved: Yard's tamper, in the day");
    int same = c.n_cameras == before.n_cameras;
    for (int i = 0; same && i < c.n_cameras; ++i)
        same = cam_addr_same(&c.cameras[i].addr, &before.cameras[i].addr) && !strcmp(c.cameras[i].name, before.cameras[i].name) &&
               !strcmp(c.cameras[i].events, before.cameras[i].events);
    CHECK(same, "the cameras as they were, passwords too: the rules alone saved");

    /* Copy to: Yard's tamper to CAM3 alone, then Yard's events to every camera. */
    run(VG_DURATION_TOAST);
    click_btn("Copy to...");
    run(100);
    CHECK(find("Copy CAM2's events to...", 0) && copy_box("All") && copy_box("D01") && copy_box("D03") &&
              !copy_box("D02") && btn("Copy"),
          "Copy to: All at the top, a box per channel (not Yard itself)");
    click_obj(copy_box("All"));
    CHECK(ticked(copy_box("D01")) && ticked(copy_box("D03")) && ticked(copy_box("D04")), "All ticks every channel");
    click_obj(copy_box("All"));
    CHECK(!ticked(copy_box("D01")) && !ticked(copy_box("D03")), "... and unticks them");
    click_obj(copy_box("D01"));
    click_obj(copy_box("D03"));
    click_obj(copy_box("D04"));
    CHECK(ticked(copy_box("All")) == (g_model.channels == 4), "every box ticked by hand: All ticked too");
    click_obj(copy_box("D01"));
    click_obj(copy_box("D04"));
    CHECK(!ticked(copy_box("All")) && ticked(copy_box("D03")), "CAM3 alone");
    run(100);
    shot("events_copy");
    click_btn("Copy");
    run(100);
    ev_cam_menu();
    click_obj(ev_cam_item(2));
    run(100);
    CHECK(find_in(row_with("Tamper"), "06:00\xe2\x80\x93" "22:00", 0) && find_in(row_with("Motion"), "Custom", 0),
          "CAM3 has Yard's tamper and motion now");
    ev_cam_menu();
    click_obj(ev_cam_item(1));
    run(100);
    click_btn("Copy to...");
    run(100);
    click_obj(copy_box("All"));
    click_btn("Copy");
    run(100);
    click_text(SAVE);
    run(100);
    config_get(&c);
    {
        int ok = c.n_alarm_rules == 2;
        for (int i = 0; i < c.n_alarm_rules; ++i) ok = ok && c.alarm_rule[i].camera == 0;
        CHECK(ok, "copied to every camera: every camera's rules, no camera's own left (%d)", c.n_alarm_rules);
    }
    ev_cam_menu();
    click_obj(ev_cam_item(0));
    run(100);
    CHECK(find_in(row_with("Motion"), "Custom", 0) && find_in(row_with("Tamper"), "06:00\xe2\x80\x93" "22:00", 0),
          "Gate follows every camera's now");

    /* Recorder events: none on a board without an engine; with one (the
     * generic platform's fake, VIGIL_FAKE_DETECT), Camera events' layout,
     * the recorder's own kinds, per camera how often it looks. */
    unsetenv("VIGIL_FAKE_DETECT");
    nav_to("Recorder events");
    CHECK(find("no neural-network engine", 1), "Recorder events: says when the board has no engine");
    nav_to("System alarms");
    setenv("VIGIL_FAKE_DETECT", "1", 1);
    nav_to("Recorder events");
    CHECK(find("Person", 0) && find("Vehicle", 0) && find("Animal", 0) && find("Face", 0) && !find("Motion", 0) &&
              find("Plate read", 0) && find("No plate model: see Plate models below", 0) && find("Engine:", 1) &&
              find("looked at again for a face", 1) && find("turns the recorder's own detection", 1),
          "Recorder events: the engine's bar, the recorder's kinds (Plate read greyed: no plates on this engine)");
    CHECK(find("D01-Gate  " LV_SYMBOL_DOWN, 0) && find("Off: no kind switched on", 0) && first_of(row_with("Sensitivity"), &lv_dropdown_class) &&
              lv_dropdown_get_selected(first_of(row_with("Sensitivity"), &lv_dropdown_class)) == 1,
          "Gate: looks for nothing (Off), its sensitivity Normal");
    /* Gate's Person on: it looks, at Normal; its sensitivity High */
    set_switch(switch_in_row("Person"), 1);
    run(100);
    lv_obj_t *rate = first_of(row_with("Looks"), &lv_dropdown_class);
    CHECK(rate && lv_dropdown_get_option_count(rate) == 3 && lv_dropdown_get_selected(rate) == 1 &&
              !find("Off: no kind switched on", 0),
          "Gate's Person on: it looks, Normal (4/s); no With motion");
    lv_obj_t *sens = first_of(row_with("Sensitivity"), &lv_dropdown_class);
    if (sens) {
        lv_dropdown_set_selected(sens, 2);
        lv_obj_send_event(sens, LV_EVENT_VALUE_CHANGED, NULL);
    }
    run(1100);
    shot("events_recorder");
    /* Yard's Animal on, at High */
    ev_cam_menu();
    click_obj(ev_cam_item(1));
    run(100);
    set_switch(switch_in_row("Animal"), 1);
    run(100);
    lv_obj_t *rate2 = first_of(row_with("Looks"), &lv_dropdown_class);
    CHECK(rate2 && lv_dropdown_get_selected(rate2) == 1, "Yard's Animal on: Looks Normal, to choose");
    if (rate2) {
        lv_dropdown_set_selected(rate2, 2);
        lv_obj_send_event(rate2, LV_EVENT_VALUE_CHANGED, NULL);
    }
    /* CAM3's Face on: it looks, at Normal */
    ev_cam_menu();
    click_obj(ev_cam_item(2));
    run(100);
    set_switch(switch_in_row("Face"), 1);
    run(100);
    CHECK(first_of(row_with("Looks"), &lv_dropdown_class) && lv_dropdown_get_selected(first_of(row_with("Looks"), &lv_dropdown_class)) == 1, "CAM3's Face on: it looks, Normal (4/s)");
    click_text(SAVE);
    run(100);
    config_get(&c);
    CHECK(!strcmp(c.cameras[0].rec_detect, "normal") && !strcmp(c.cameras[0].rec_sensitivity, "high") &&
              !strcmp(c.cameras[1].rec_detect, "high"),
          "saved: Gate looks 4 times a second, high sensitivity (%s, %s); Yard 8 times (%s)", c.cameras[0].rec_detect,
          c.cameras[0].rec_sensitivity, c.cameras[1].rec_detect);
    int rh = -1, ra = -1, rf = -1;
    for (int i = 0; i < c.n_alarm_rules; ++i) {
        if (!strcmp(c.alarm_rule[i].source, "rec_human")) rh = i;
        if (!strcmp(c.alarm_rule[i].source, "rec_animal")) ra = i;
        if (!strcmp(c.alarm_rule[i].source, "rec_face")) rf = i;
    }
    CHECK(ra >= 0 && c.alarm_rule[ra].camera == 2 && c.alarm_rule[ra].enabled, "Yard's animal rule, on");
    CHECK(rh >= 0 && c.alarm_rule[rh].camera == 1 && c.alarm_rule[rh].enabled, "Gate's person rule, on");
    CHECK(rf >= 0 && c.alarm_rule[rf].camera == 3 && c.alarm_rule[rf].enabled && !strcmp(c.cameras[2].rec_detect, "normal"),
          "CAM3's face rule, on; CAM3 looked at, normal (%s)", c.cameras[2].rec_detect);
    /* Gate's last kind off: it does not look any more */
    ev_cam_menu();
    click_obj(ev_cam_item(0));
    run(100);
    set_switch(switch_in_row("Person"), 0);
    run(100);
    CHECK(find("Off: no kind switched on", 0), "Gate's Person off: Looks Off");
    click_text(SAVE);
    run(100);
    config_get(&c);
    CHECK(!strcmp(c.cameras[0].rec_detect, "off") && !strcmp(c.cameras[1].rec_detect, "high"),
          "saved: Gate not looked at, Yard as it was (%s, %s)", c.cameras[0].rec_detect, c.cameras[1].rec_detect);
    /* Yard's last kind off and on again before Save: its rate is the one
     * it had (High), not Normal */
    run(VG_DURATION_TOAST);
    ev_cam_menu();
    click_obj(ev_cam_item(1));
    run(100);
    set_switch(switch_in_row("Animal"), 0);
    run(100);
    set_switch(switch_in_row("Animal"), 1);
    run(100);
    CHECK(first_of(row_with("Looks"), &lv_dropdown_class) && lv_dropdown_get_selected(first_of(row_with("Looks"), &lv_dropdown_class)) == 2, "Yard's Animal off and on: Looks High again");
    /* Yard's recorder events copied to CAM3: its Animal too */
    click_btn("Copy to...");
    run(100);
    CHECK(find("Copy CAM2's recorder events to...", 0), "Copy to: the recorder's events");
    click_obj(copy_box("D03"));
    click_btn("Copy");
    run(100);
    click_text(SAVE);
    run(100);
    config_get(&c);
    {
        int a3 = 0, f3 = 0;
        for (int i = 0; i < c.n_alarm_rules; ++i) {
            if (c.alarm_rule[i].camera == 3 && !strcmp(c.alarm_rule[i].source, "rec_animal")) a3 = c.alarm_rule[i].enabled;
            if (c.alarm_rule[i].camera == 3 && !strcmp(c.alarm_rule[i].source, "rec_face")) f3 = 1 + c.alarm_rule[i].enabled;
        }
        CHECK(!strcmp(c.cameras[1].rec_detect, "high") && a3 && !f3,
              "saved: Yard still high (%s); CAM3 has Yard's animal on, and no face rule, as Yard", c.cameras[1].rec_detect);
    }
    /* Loitering: Gate's on, staying 45 s, people only; its area drawn on
     * the camera's picture (the window), the whole picture kept */
    run(VG_DURATION_TOAST);
    ev_cam_menu();
    click_obj(ev_cam_item(0));
    run(100);
    CHECK(row_with("Loitering") != NULL, "Recorder events: a Loitering row");
    set_switch(switch_in_row("Loitering"), 1);
    run(100);
    CHECK(btn_in(row_with("Loitering"), "Stay") && find_in(row_with("Loitering"), "30 s, anyone", 0),
          "Loitering on: its Stay (30 s, anyone), Schedule and Actions");
    click_obj(btn_in(row_with("Loitering"), "Stay"));
    run(100);
    lv_obj_t *secs = first_of(row_with("Staying at least (s)"), &lv_textarea_class);
    lv_obj_t *who = first_of(row_with("Who"), &lv_dropdown_class);
    CHECK(secs && who && find("The whole picture", 0) && btn("Draw on the picture"),
          "the Loitering editor: how long, who, the area (the whole picture)");
    if (secs) lv_textarea_set_text(secs, "45");
    if (who) lv_dropdown_set_selected(who, 1);
    click_btn("Draw on the picture");
    run(300);
    CHECK(ui_ai_area_open(), "Draw on the picture: the area window on the camera's picture");
    if (ui_ai_area_open()) click_text(TR(S_CANCEL));
    run(100);
    shot("events_recorder_loiter");
    click_btn("OK");
    run(100);
    CHECK(find_in(row_with("Loitering"), "45 s, people", 0), "OK: the row says 45 s, people");
    click_text(SAVE);
    run(100);
    config_get(&c);
    {
        int lr = 0;
        for (int i = 0; i < c.n_alarm_rules; ++i)
            if (c.alarm_rule[i].camera == 1 && !strcmp(c.alarm_rule[i].source, "rec_loiter")) lr = c.alarm_rule[i].enabled;
        CHECK(lr && c.cameras[0].loiter_s == 45 && !strcmp(c.cameras[0].loiter_kinds, "people") &&
                  !c.cameras[0].loiter_area[0] && !strcmp(c.cameras[0].rec_detect, "normal"),
              "saved: Gate's loitering rule on, 45 s, people, the whole picture; Gate looked at (%d %s %s)",
              c.cameras[0].loiter_s, c.cameras[0].loiter_kinds, c.cameras[0].rec_detect);
    }
    set_switch(switch_in_row("Loitering"), 0);
    run(100);
    click_text(SAVE);
    run(100);
    /* Inside a kind, its classes (the network's): Gate's vehicles without
     * buses and trucks; not every one of them */
    run(VG_DURATION_TOAST);
    ev_cam_menu();
    click_obj(ev_cam_item(0));
    run(100);
    set_switch(switch_in_row("Vehicle"), 1);
    run(100);
    click_obj(btn_in(row_with("Vehicle"), "Actions"));
    run(100);
    lv_obj_t *bus = checkbox_of("bus"), *truck = checkbox_of("truck");
    CHECK(find("Classes", 0) && checkbox_of("car") && checkbox_of("bicycle") && bus && truck && !checkbox_of("dog") &&
              lv_obj_has_state(bus, LV_STATE_CHECKED),
          "the Vehicle editor: its classes, the network's");
    if (bus) click_obj(bus);
    if (truck) click_obj(truck);
    run(100);
    shot("events_recorder_classes");
    static const char *const rest[] = { "bicycle", "car", "motorcycle" };
    for (int i = 0; i < 3; ++i) {
        lv_obj_t *l = checkbox_of(rest[i]);
        if (l) click_obj(l);
        run(50);
    }
    lv_obj_t *moto = checkbox_of("motorcycle");
    CHECK(moto && lv_obj_has_state(moto, LV_STATE_CHECKED),
          "the last class of a kind stays ticked (switch the kind off instead)");
    for (int i = 0; i < 2; ++i) {           /* bicycle, car ticked again */
        lv_obj_t *l = checkbox_of(rest[i]);
        if (l) click_obj(l);
        run(50);
    }
    click_btn("OK");
    run(100);
    CHECK(find("Vehicle: bicycle, car, motorcycle", 0), "the list says Gate's vehicles");
    click_text(SAVE);
    run(100);
    config_get(&c);
    CHECK(!strcmp(c.cameras[0].rec_ignore, "bus,truck") && !c.cameras[1].rec_ignore[0],
          "saved: Gate leaves out buses and trucks (%s)", c.cameras[0].rec_ignore);

    /* Plate models: a directory of the user's, the catalogue from (a
     * stand-in for) GitHub, lpr-world-v2 downloaded into it and in use. */
    {
        char mroot[] = "/tmp/vigil-ui-models-XXXXXX";
        if (mkdtemp(mroot)) {
            char gh[256], nfs[256], api[300], cmd[600];
            snprintf(gh, sizeof gh, "%s/gh", mroot);
            snprintf(nfs, sizeof nfs, "%s/nfs", mroot);
            snprintf(cmd, sizeof cmd, "mkdir -p '%s'", nfs);
            if (system(cmd)) {}
            models_fixture(gh);
            snprintf(g_nfs_real, sizeof g_nfs_real, "%s", nfs);
            g_real_models = g_model.models;
            if (g_real_models) {
                g_shown_models = *g_real_models;
                g_shown_models.status = shown_status;
                g_shown_models.set = shown_set;
                g_model.models = &g_shown_models;
            }
            snprintf(api, sizeof api, "file://%s", gh);
            setenv("VIGIL_MODELS_API", api, 1);
            CHECK(find("Plate models", 0) && find("No plate model set installed", 1) &&
                      find("Nowhere to download to", 1),
                  "Plate models: none installed, nowhere to download without a disk or a directory");
            lv_obj_t *mta = ta_near("Models directory");
            CHECK(mta != NULL, "Plate models: the models directory's field");
            if (mta) lv_textarea_set_text(mta, NFS_SHOWN);
            click_btn("Apply");
            run(200);
            config_get(&c);
            CHECK(!strcmp(c.models.path, nfs), "models.path saved (%s)", c.models.path);
            CHECK(wait_screen("Downloads go to", 3), "Plate models: downloads go to the user's directory");
            click_btn("Check GitHub");
            CHECK(wait_screen("Checked", 10) && find("lpr-world-v2", 0) && find("RU CN NL DE BE FR PL ES IT", 0) &&
                      find("RU (fixed names)", 0),
                  "Plate models: GitHub's two plate sets, lpr-world-v2's nine countries");
            lv_obj_t *dl = btn_in(row_with("lpr-world-v2"), "Download");
            CHECK(dl != NULL, "Plate models: lpr-world-v2's Download");
            if (dl) click_obj(dl);
            CHECK(wait_screen("is the plate model set in use", 20), "Plate models: downloaded, and in use (none was)");
            config_get(&c);
            CHECK(!strcmp(c.models.plates, "lpr-world-v2"), "models.plates is lpr-world-v2 (%s)", c.models.plates);
            run(1100);
            /* the section's end in view: its tables and the outcome */
            lv_obj_t *end = find("v3/lpr-world-v2: lpr-world-v2", 1);
            if (end) lv_obj_scroll_to_view_recursive(end, LV_ANIM_OFF);
            shot("events_recorder_models");
            /* the set and the catalogue as the screen shows them once all is done */
            CHECK(btn_in(row_with("lpr-world-v2"), "Again") || btn("Again"), "Plate models: the offer installed is the same release");
            /* the face networks: YuNet only on master, SFace in neither */
            CHECK(find("master (unreleased)", 0) && find("not published yet", 0) && find("Face search", 0),
                  "Plate models: the face detector offered from master, the recognizer not published");
            lv_obj_t *fdl = btn_in(row_with("Face detection"), "Download");
            CHECK(fdl != NULL, "Plate models: yunet-160x160's Download");
            if (fdl) click_obj(fdl);
            CHECK(wait_screen("master/yunet-160x160: yunet-160x160", 20), "Plate models: the face detector downloaded");
            config_get(&c);
            CHECK(!strcmp(c.models.plates, "lpr-world-v2"), "models.plates kept (%s)", c.models.plates);
            run(1100);
            lv_obj_t *fend = find("master/yunet-160x160: yunet-160x160", 1);
            if (fend) lv_obj_scroll_to_view_recursive(fend, LV_ANIM_OFF);
            run(100);
            shot("events_recorder_models_faces");
            snprintf(cmd, sizeof cmd, "rm -rf '%s'", mroot);
            if (system(cmd)) {}
            unsetenv("VIGIL_MODELS_API");
            if (g_real_models) g_model.models = g_real_models;
        }
    }
    unsetenv("VIGIL_FAKE_DETECT");

    /* An engine that reads plates too: Plate read is a kind to switch on
     * (no longer greyed); on for Gate, the camera looks and its rec_plate
     * rule is on. */
    nav_to("System alarms");
    setenv("VIGIL_FAKE_DETECT", "1,plate", 1);
    nav_to("Recorder events");
    CHECK(find("Plate read", 0) && !find("No plate model: see Plate models below", 0),
          "Recorder events: Plate read to switch on where the engine reads plates");
    lv_obj_t *swp = switch_in_row("Plate read");
    CHECK(swp && !lv_obj_has_state(swp, LV_STATE_CHECKED) && !lv_obj_has_state(swp, LV_STATE_DISABLED),
          "Gate's Plate read switch, off");
    set_switch(swp, 1);
    run(100);
    click_text(SAVE);
    run(100);
    config_get(&c);
    int rpl = -1;
    for (int i = 0; i < c.n_alarm_rules; ++i)
        if (!strcmp(c.alarm_rule[i].source, "rec_plate") && c.alarm_rule[i].camera == 1) rpl = i;
    CHECK(rpl >= 0 && c.alarm_rule[rpl].enabled && strcmp(c.cameras[0].rec_detect, "off"),
          "saved: Gate's plates read, its rec_plate rule on and the camera looked at (%s)", c.cameras[0].rec_detect);
    unsetenv("VIGIL_FAKE_DETECT");

    /* A board whose memory set aside for detection holds no plates and
     * that has no face model (an NT98321 beside its analog inputs; no
     * release of nvtnpu-models has YuNet yet): with both plate sets
     * installed and "lpr" chosen, Recorder events and Plate models say
     * why, not that a model is to be downloaded. */
    {
        char mroot[] = "/tmp/vigil-ui-noroom-XXXXXX";
        if (mkdtemp(mroot)) {
            char gh[256], dl[300], js[400];
            snprintf(gh, sizeof gh, "%s/gh", mroot);
            models_fixture(gh);
            snprintf(dl, sizeof dl, "%s/dl", gh);
            /* shown as /mnt/nfs/models, its room fixed (shown_status) */
            snprintf(g_nfs_real, sizeof g_nfs_real, "%s", dl);
            g_real_models = g_model.models;
            if (g_real_models) {
                g_shown_models = *g_real_models;
                g_shown_models.status = shown_status;
                g_shown_models.set = shown_set;
                g_model.models = &g_shown_models;
            }
            snprintf(js, sizeof js, "{\"path\": \"%s\", \"plates\": \"lpr\"}", dl);
            schema_errors_t se = { 0 };
            CHECK(config_put_json("models", js, strlen(js), &se) == CONFIG_OK, "models: both sets there, lpr chosen");
            nav_to("System alarms");
            setenv("VIGIL_FAKE_DETECT", "1,plate,noface,noroom", 1);
            nav_to("Recorder events");
            CHECK(find("Too little video memory for plates: 52 of 64 MB", 0) &&
                      !find("No plate model: see Plate models below", 0),
                  "Recorder events: Plate read greyed for the memory, not for a model");
            CHECK(find("No face model: download it in Plate models (from master, unreleased)", 0),
                  "Recorder events: Face greyed, the face model offered from master (the check found it there)");
            run(1200);
            CHECK(find("Video memory for the analytics: 14 MB of 52 MB held now", 1),
                  "Recorder events: the analytics' video memory, what detection holds");
            run(4000);                  /* the last save's toast gone */
            shot("events_recorder_no_room");
            lv_obj_t *mt = find("The recorder does not read plates", 1);
            CHECK(mt && find("lpr is the plate model set in use.", 1), "Plate models: lpr there, in use, not read: why");
            lv_obj_t *tail = find("RU CN NL DE BE FR PL ES IT", 0);
            if (tail) lv_obj_scroll_to_view_recursive(tail, LV_ANIM_OFF);
            run(100);
            shot("events_recorder_models_no_room");
            /* a set chosen that is not there: the ones that are, to Use */
            snprintf(js, sizeof js, "{\"path\": \"%s\", \"plates\": \"lpr-ru-v1\"}", dl);
            CHECK(config_put_json("models", js, strlen(js), &se) == CONFIG_OK, "models: a set not there chosen");
            CHECK(wait_screen("Installed: lpr, lpr-world-v2 (Use, below).", 3) &&
                      !find("The recorder does not read plates", 1),
                  "Plate models: the chosen set is not installed, the installed ones named");
            char cmd[600];
            snprintf(cmd, sizeof cmd, "rm -rf '%s'", mroot);
            if (system(cmd)) {}
            CHECK(config_put_json("models", "{\"path\": \"\", \"plates\": \"\"}", 26, &se) == CONFIG_OK,
                  "models: back to none");
            if (g_real_models) g_model.models = g_real_models;
            unsetenv("VIGIL_FAKE_DETECT");
        }
    }

    /* System alarms: disk full with the buzzer, latched. */
    nav_to("System alarms");
    CHECK(find("Disk full", 0) && find("Logins locked out", 0) && find("Network cable unplugged", 0) &&
              find("Disk health warning", 0) && find("Network storage lost", 0) && !find("Motion", 0) &&
              !btn("Copy to..."),
          "System alarms: the recorder's own, the disks' and the shares' among them; no camera to pick");
    int n_before = c.n_alarm_rules;
    set_switch(switch_in_row("Disk full"), 1);
    run(100);
    click_obj(btn_in(row_with("Disk full"), "Actions"));
    run(100);
    CHECK(find("Disk full \xc2\xb7 the recorder \xe2\x80\x94 actions", 0) && !find("Show full screen", 0) &&
              find("Buzzer", 0),
          "no full screen for the recorder's own");
    set_switch(switch_in_row("Buzzer"), 1);
    set_switch(switch_in_row("Until acknowledged"), 1);
    click_btn("OK");
    run(VG_DURATION_TOAST);
    shot("events_system");
    click_text(SAVE);
    run(100);
    config_get(&c);
    CHECK(c.n_alarm_rules == n_before + 1 && !strcmp(c.alarm_rule[c.n_alarm_rules - 1].source, "disk_full") &&
              c.alarm_rule[c.n_alarm_rules - 1].buzzer && c.alarm_rule[c.n_alarm_rules - 1].latch &&
              c.alarm_rule[c.n_alarm_rules - 1].camera == 0,
          "disk full: buzzer, latched (%d rules)", c.n_alarm_rules);

    /* Actions: the buzzer test (the board's own: hal_buzzer). */
    nav_to("Actions");
    CHECK(find("Full screen for (s)", 0) && find("Buzzer GPIO", 0) && find("Mail alarms to", 0) &&
              find("Snapshots", 0) && find("Pictures per event", 0),
          "Actions: alarm_actions' form, and the snapshots'");
    g_buzzer = -1;
    click_btn("Test the buzzer");
    CHECK(g_buzzer == 1 && find("Sounding for a second", 0), "the buzzer on");
    run(1100);
    CHECK(g_buzzer == 0, "and off after a second");
    run(VG_DURATION_TOAST);
    shot("alarm_actions");
    while (ui_page_top()) button(BTN_RIGHT);
    run(VG_DURATION_TOAST);

    /* Yard's motion: Yard full screen for popup_secs, then the grid back. */
    alarm_apply(&c);
    time_t t = g_now;
    alarm_report_at(ALARM_SRC_MOTION, 1, ALARM_ORIG_CAMERA, ALARM_START, "VideoMotion", t);
    alarm_turn(t);
    CHECK(g_tiles[1].w == W && g_tiles[0].w == 0, "the popup: Yard full screen (%d)", g_tiles[1].w);
    CHECK(note_is(0, UI_NOTE_ALARM, "CAM2", "Motion: VideoMotion") && !find("VideoMotion", 1),
          "its message: in the bell's list, not over the screen");
    CHECK(!find("alarm on", 1) && !strcmp(bell_badge(bell_find(lv_screen_active(), 0, H - VG_SIZE_NAVBAR)), "1"),
          "no chip: the corner's bell counts the alarm (its message not again)");
    shot("alarm_popup");
    run(c.alarm_actions.popup_secs * 1000 + 200);
    CHECK(g_tiles[0].w == W / 2 && g_tiles[1].w == W / 2, "after %d s: the grid it came from", c.alarm_actions.popup_secs);
    alarm_report_at(ALARM_SRC_MOTION, 1, ALARM_ORIG_CAMERA, ALARM_STOP, NULL, t + 12);
    alarm_turn(t + 12);
    CHECK(lv_subject_get_int(&ui_subj_bell) == 0, "over: the bell at 0");

    /* A tour: CAM1 then CAM3 full screen, tour_secs each, then the grid back. */
    int cool = 30;
    for (int i = 0; i < c.n_alarm_rules; ++i)
        if (!strcmp(c.alarm_rule[i].source, "motion")) {
            cool = c.alarm_rule[i].cooldown;
            c.alarm_rule[i].cooldown = 0;       /* the popup's ran just now */
            c.alarm_rule[i].popup = 0;
            c.alarm_rule[i].tour = (1ull << 0) | (1ull << 2);
        }
    alarm_apply(&c);
    alarm_report_at(ALARM_SRC_MOTION, 1, ALARM_ORIG_CAMERA, ALARM_START, NULL, t + 20);
    alarm_turn(t + 20);
    CHECK(g_tiles[0].w == W && g_tiles[1].w == 0, "the tour: CAM1 full screen first (%d)", g_tiles[0].w);
    run(c.alarm_actions.tour_secs * 1000 + 200);
    CHECK(g_tiles[2].w == W && g_tiles[0].w == 0, "... then CAM3 (%d)", g_tiles[2].w);
    run(c.alarm_actions.tour_secs * 1000 + 200);
    CHECK(g_tiles[0].w == W / 2 && g_tiles[1].w == W / 2, "... then the grid it came from (%d %d %d)", g_tiles[0].w, g_tiles[1].w, g_tiles[2].w);
    alarm_report_at(ALARM_SRC_MOTION, 1, ALARM_ORIG_CAMERA, ALARM_STOP, NULL, t + 45);
    alarm_turn(t + 45);
    for (int i = 0; i < c.n_alarm_rules; ++i)
        if (!strcmp(c.alarm_rule[i].source, "motion")) {
            c.alarm_rule[i].popup = 1;
            c.alarm_rule[i].tour = 0;
            c.alarm_rule[i].cooldown = cool;
        }
    alarm_apply(&c);

    /* Not while a menu is open. */
    move_to(W / 2, H - 1);
    run(300);
    click_text("Main menu");
    alarm_report_at(ALARM_SRC_MOTION, 1, ALARM_ORIG_CAMERA, ALARM_START, NULL, t + 60);
    alarm_turn(t + 60);
    while (ui_page_top()) button(BTN_RIGHT);
    run(200);
    CHECK(g_tiles[0].w == W / 2, "a menu was open: no popup");
    alarm_report_at(ALARM_SRC_MOTION, 1, ALARM_ORIG_CAMERA, ALARM_STOP, NULL, t + 61);

    /* Disk full: the buzzer until acknowledged; F9. */
    alarm_report_at(ALARM_SRC_DISK_FULL, -1, ALARM_ORIG_STATE, ALARM_START, "CAM1", t + 62);
    alarm_turn(t + 62);
    CHECK(g_alarm_buzz == 1 && g_buzzer == 1, "disk full: the buzzer sounds");
    alarm_report_at(ALARM_SRC_DISK_FULL, -1, ALARM_ORIG_STATE, ALARM_STOP, NULL, t + 63);
    alarm_turn(t + 63);
    CHECK(g_buzzer == 1 && lv_subject_get_int(&ui_subj_bell) == 1, "over, latched: still sounding, still counted");
    move_to(W / 2, H / 2);
    run(3 * VG_DURATION_TOAST + VG_DURATION_NAVBAR_HIDE);
    shot("alarm_bell");
    g_now = t + 64;
    ui_app_key(UI_KEY_F(9), 0);
    run(100);
    alarm_turn(t + 64);
    CHECK(g_buzzer == 0 && lv_subject_get_int(&ui_subj_bell) == 0 && find("1 alarm acknowledged", 1),
          "F9: acknowledged, silent, the bell at 0");

    /* Live alarms: what is on now and the history. */
    alarm_report_at(ALARM_SRC_TAMPER, 0, ALARM_ORIG_CAMERA, ALARM_START, "VideoBlind", t + 70);
    alarm_report_at(ALARM_SRC_LOGIN_LOCKOUT, -1, ALARM_ORIG_AUTH, ALARM_PULSE, "192.168.1.66", t + 70);
    alarm_turn(t + 70);
    run(3 * VG_DURATION_TOAST);
    move_to(W / 2, H - 1);
    run(300);
    click_text("Main menu");
    click_text("EVENTS");
    CHECK(find("CAM1", 0) && find("Tamper: VideoBlind", 0) && find("Logins locked out: 192.1", 1) &&
              find("active, not armed", 0) && find("acknowledged by screen", 0),
          "Live alarms: tamper and the lockout on, the history");
    shot("alarm_live");
    click_obj(btn_in(row_with("Tamper: VideoBlind"), "OK"));
    run(100);
    CHECK(find("active, acknowledged", 0), "one acknowledged: still on");
    while (ui_page_top()) button(BTN_RIGHT);
    alarm_report_at(ALARM_SRC_TAMPER, 0, ALARM_ORIG_CAMERA, ALARM_STOP, NULL, t + 80);
    alarm_turn(t + 90);
    g_now = t;
    ui_app_refresh();
    alarm_set_ops(NULL);
    alarm_reset();
    schema_errors_t e;
    memset(&e, 0, sizeof e);
    CHECK(config_put_json("alarm_rules", "[]", 2, &e) == CONFIG_OK && config_put_json("hooks", "[]", 2, &e) == CONFIG_OK,
          "no rules again, no hooks");
    ui_app_refresh();
    run(VG_DURATION_TOAST);
    ui_notes_clear();                           /* the next screens without the bell's number */
}

static void test_account_pages(void)
{
    run(VG_DURATION_TOAST);
    click_text("ACCOUNT");
    CHECK(find("Account", 1) && find("No users yet", 1) && !find(SAVE, 0), "Users: none, no Save");
    click_text(LV_SYMBOL_PLUS "  Add user");
    lv_textarea_set_text(textarea(0), "anna");
    lv_textarea_set_text(textarea(1), "anna1");
    lv_textarea_set_text(textarea(2), "anna1");
    shot("account_user_editor");
    click_obj(find(LV_SYMBOL_OK "  Add user", 0));
    run(100);
    CHECK(g_nfu == 1 && !strcmp(g_fu[0].name, "anna") && !strcmp(g_fu[0].group, "user") && find("anna", 0),
          "anna added and listed");
    shot("account_users");
    click_text(LV_SYMBOL_PLUS "  Add user");
    lv_textarea_set_text(textarea(0), "anna");
    lv_textarea_set_text(textarea(1), "other1");
    lv_textarea_set_text(textarea(2), "other1");
    click_obj(find(LV_SYMBOL_OK "  Add user", 0));
    run(100);
    CHECK(g_nfu == 1 && find("the name is taken", 1), "a taken name: refused under the field");
    lv_textarea_set_text(textarea(1), "x1");
    click_obj(find(LV_SYMBOL_CLOSE "  Cancel", 0));
    run(100);
    click_obj(find(LV_SYMBOL_EDIT "  Edit", 0));
    lv_obj_t *en = nth_of(&lv_switch_class, 0);
    if (en) lv_obj_remove_state(en, LV_STATE_CHECKED);
    click_obj(find(LV_SYMBOL_OK "  Save user", 0));
    run(100);
    CHECK(g_nfu == 1 && !g_fu[0].enabled && find("no", 0), "anna disabled");
    click_obj(find(LV_SYMBOL_TRASH "  Remove", 0));
    CHECK(ui_popup_is_open() && find("Remove the user anna?", 1), "Remove asks");
    click_text("Remove");
    run(100);
    CHECK(g_nfu == 0 && find("No users yet", 1), "anna removed");

    /* The system account's password: the current one first. */
    click_obj(find(LV_SYMBOL_EDIT "  System account password", 0));
    run(VG_DURATION_TOAST);
    CHECK(find("The system account's password (root)", 1) && find("console and SSH", 1), "its editor");
    lv_textarea_set_text(textarea(0), "wrong");
    lv_textarea_set_text(textarea(1), "N3w-pw");
    lv_textarea_set_text(textarea(2), "N3w-pw");
    shot("account_system_password");
    click_obj(find(LV_SYMBOL_OK "  Change password", 0));
    run(100);
    CHECK(!g_root_new[0] && find("not the current password", 1), "a wrong current password: refused under it");
    lv_textarea_set_text(textarea(0), "rootpw");
    lv_textarea_set_text(textarea(2), "N3w-px");
    click_obj(find(LV_SYMBOL_OK "  Change password", 0));
    run(100);
    CHECK(!g_root_new[0] && find("the two passwords differ", 1), "the two must match");
    lv_textarea_set_text(textarea(2), "N3w-pw");
    click_obj(find(LV_SYMBOL_OK "  Change password", 0));
    run(100);
    CHECK(!strcmp(g_root_new, "N3w-pw") && !find("Change password", 0), "changed, the editor closed");

    click_text("Groups");
    run(200);
    lv_obj_t *admin = find("admin", 0);
    lv_obj_t *arow = admin ? lv_obj_get_parent(admin) : NULL;
    CHECK(arow && lv_obj_has_state(lv_obj_get_child(arow, 2), LV_STATE_DISABLED), "admin: read only");
    lv_textarea_set_text(textarea(0), "viewer");
    click_obj(find(LV_SYMBOL_PLUS "  Add", 0));
    run(100);
    lv_obj_t *v = find("viewer", 0);
    CHECK(v && g_nfg == 3, "viewer added");
    if (v) click_obj(lv_obj_get_child(lv_obj_get_parent(v), 2));     /* Live */
    shot("account_groups");
    click_text(SAVE);
    run(100);
    CHECK(g_nfg == 3 && g_fg[2].perms == 1, "viewer: live only (%x)", g_nfg == 3 ? g_fg[2].perms : 0);
    button(BTN_RIGHT);
    button(BTN_RIGHT);
    CHECK(!ui_page_top(), "back on the live view");
}

static void shots_system(void)
{
    static const char *const items[] = { "General", "HTTP API", "Zero channel" };
    shots_settings("SYSTEM", "system", items, 3);
    click_text("SYSTEM");
    dd_pick(nth_of(&lv_dropdown_class, 3), g_mg.zones());
    lv_obj_t *dst = nth_of(&lv_switch_class, 0);
    if (dst) {
        lv_obj_add_state(dst, LV_STATE_CHECKED);
        lv_obj_send_event(dst, LV_EVENT_VALUE_CHANGED, NULL);
    }
    run(50);
    lv_obj_t *pv = find("POSIX:", 1);
    if (pv) lv_obj_scroll_to_view_recursive(pv, LV_ANIM_OFF);
    shot("system-general-custom-tz");
    lv_obj_t *ls = find("Last synchronised", 1);
    if (ls) lv_obj_scroll_to_view_recursive(ls, LV_ANIM_OFF);
    shot("system-general-ntp");
    click_text("Cancel");
    button(BTN_RIGHT);
}

static void shots_account(void)
{
    g_nfu = 0;
    fa_user_add("anna", "user", "anna1", 1, (char[16]){ 0 }, 16, (char[64]){ 0 }, 64);
    fa_user_add("guard", "user", "guard1", 0, (char[16]){ 0 }, 16, (char[64]){ 0 }, 64);
    fa_group_set("viewer", 1, 1, (char[16]){ 0 }, 16, (char[64]){ 0 }, 64);
    static const char *const items[] = { "Users", "Groups" };
    shots_settings("ACCOUNT", "account", items, 2);
    click_text("ACCOUNT");
    click_text(LV_SYMBOL_PLUS "  Add user");
    shot("account-users-add");
    click_obj(find(LV_SYMBOL_EDIT "  Edit", 0));
    shot("account-users-edit");
    click_obj(find(LV_SYMBOL_EDIT "  System account password", 0));
    shot("account-users-system-password");
    button(BTN_RIGHT);
}

/* ---- the keyboard ------------------------------------------------------------------------------- */

/* The speaker on tile `t`: shown, and in the accent colour (heard) or not. */
static lv_obj_t *speaker(lv_obj_t *o)
{
    if (!o) return NULL;
    if (lv_obj_check_type(o, &lv_image_class) && visible(o) &&
        (is_icon(lv_image_get_src(o), &ui_icon_audio) || lv_obj_get_user_data(o) == &ui_icon_audio))
        return o;
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *r = speaker(lv_obj_get_child(o, (int32_t)i));
        if (r) return r;
    }
    return NULL;
}

static int heard_shown(lv_obj_t *t)
{
    lv_obj_t *s = speaker(t);
    return s && lv_color_eq(lv_obj_get_style_image_recolor(s, 0), lv_color_hex(VG_COLOR_ACCENT));
}

static lv_obj_t *nth_tile(int i)
{
    lv_obj_t *grid = lv_obj_get_child(lv_screen_active(), 0);
    return grid ? lv_obj_get_child(grid, i) : NULL;
}

/* The toolbar's speaker on the tile under the pointer (muted or heard). */
static lv_obj_t *tb_speaker(int x, int y)
{
    move_to(x, y);
    run(200);
    lv_obj_t *b = icon_btn(&ui_icon_tb_mute);
    return b ? b : icon_btn(&ui_icon_audio);
}

static void tb_speaker_click(int x, int y)
{
    lv_obj_t *b = tb_speaker(x, y);
    if (b) click_obj(b);
    run(VG_DURATION_DOUBLE_CLICK + 100);
}

/* One camera's sound at a time, none at first: a tile's toolbar speaker
 * turns its camera on, and the one heard before off; again, off. Full
 * screen and back keep it; A does the same for the selected tile. */
static void test_audio_selection(void)
{
    g_fake_audio = 1;
    run(300);
    CHECK(audio_out_selected() == -1 && !heard_shown(nth_tile(0)) && !heard_shown(nth_tile(1)), "nothing heard at first");
    move_to(300, 200);                          /* CAM1 */
    button(BTN_RIGHT);
    run(50);
    CHECK(!find("Audio from this camera", 1), "the context menu has no sound item");
    button(BTN_RIGHT);
    run(50);
    lv_obj_t *b = tb_speaker(300, 200);
    CHECK(b && is_icon(lv_image_get_src(lv_obj_get_child(b, 0)), &ui_icon_tb_mute), "CAM1's toolbar: muted");
    shot("audio_tile");
    tb_speaker_click(300, 200);
    CHECK(audio_out_selected() == 0 && heard_shown(nth_tile(0)) && g_tiles[0].w == 640,
          "its speaker clicked: CAM1 heard, the layout kept (%d)", audio_out_selected());
    move_to(900, 600);                          /* CAM4: no sound */
    run(200);
    CHECK(!icon_btn(&ui_icon_tb_mute) && !icon_btn(&ui_icon_audio), "no speaker on the toolbar of a camera without sound");
    tb_speaker_click(900, 200);                 /* CAM2 */
    CHECK(audio_out_selected() == 1 && heard_shown(nth_tile(1)) && !heard_shown(nth_tile(0)),
          "CAM2 instead, never both (%d)", audio_out_selected());
    shot("audio_menu");
    tb_speaker_click(900, 200);
    CHECK(audio_out_selected() == -1 && !heard_shown(nth_tile(1)), "CAM2's speaker again: nothing heard");

    /* Full screen: muted too, until its speaker; back to the grid: kept. */
    click_at(900, 200);
    run(100);
    click_at(900, 200);
    run(100);
    CHECK(g_tiles[1].w == W && audio_out_selected() == -1, "CAM2 full screen: still muted");
    tb_speaker_click(640, 300);
    CHECK(audio_out_selected() == 1 && heard_shown(nth_tile(0)), "CAM2 full screen, its speaker: heard");
    shot("audio_fullscreen");
    click_at(640, 300);
    run(100);
    click_at(640, 300);
    run(VG_DURATION_DOUBLE_CLICK + 100);
    CHECK(g_tiles[0].w == 640 && audio_out_selected() == 1 && heard_shown(nth_tile(1)), "back on the grid: CAM2 still heard");
    /* Full screen on another camera: CAM2 is not on the screen, so off. */
    click_at(300, 200);
    run(100);
    click_at(300, 200);
    run(100);
    CHECK(g_tiles[0].w == W && audio_out_selected() == -1, "CAM1 full screen: CAM2 off, CAM1 muted (%d)",
          audio_out_selected());
    click_at(640, 300);
    run(100);
    click_at(640, 300);
    run(VG_DURATION_DOUBLE_CLICK + 100);

    /* A on the selected tile, twice. */
    if (pipe(g_kbd) < 0) abort();
    fcntl(g_kbd[0], F_SETFL, O_NONBLOCK);
    input_evdev_attach_keyboard(g_kbd[0], "test keyboard");
    click_at(900, 200);                         /* CAM2 selected */
    run(VG_DURATION_DOUBLE_CLICK + 100);
    key(KEY_A);
    run(100);
    CHECK(audio_out_selected() == 1, "A: CAM2 heard (%d)", audio_out_selected());
    key(KEY_A);
    run(100);
    CHECK(audio_out_selected() == -1, "A again: off");
    close(g_kbd[1]);
    g_kbd[1] = -1;
    run(100);
    g_fake_audio = 0;
    run(300);
}

static void press(int down);

/* Talking from the recorder (model->talk_*), faked: CAM1 and CAM2 take
 * talk, CAM3 not; CAM2 is talked to by someone on the web; a start
 * connects at once and talks the next look after. */
static int  g_talk_ch = -1, g_talk_starts, g_talk_stops, g_talk_looks;
static char g_talk_user[32];

static int fake_talk_start(int ch, const char *user, char *why, size_t cap)
{
    ++g_talk_starts;
    if (ch == 1) {
        snprintf(why, cap, "admin (web 192.168.1.20) is talking to this camera");
        return -1;
    }
    g_talk_ch = ch;
    g_talk_looks = 0;
    snprintf(g_talk_user, sizeof g_talk_user, "%s", user);
    return 0;
}
static void fake_talk_stop(void)
{
    ++g_talk_stops;
    g_talk_ch = -1;
}
static void fake_talk_get(int ch, ui_talk_t *out)
{
    memset(out, 0, sizeof *out);
    out->supported = ch <= 1 ? 1 : 0;
    if (!out->supported) snprintf(out->error, sizeof out->error, "the camera has no audio back channel (551)");
    if (ch == 1) {
        out->busy = 1;
        snprintf(out->who, sizeof out->who, "admin (web 192.168.1.20)");
    }
    if (ch == g_talk_ch) {
        out->state = g_talk_looks++ ? UI_TALK_TALKING : UI_TALK_CONNECTING;
        snprintf(out->codec, sizeof out->codec, "G.711A");
        out->level = 60;
    }
}

static int talk_chip_shown(const char *text)
{
    lv_obj_t *o = find(text, 1);
    return o && !lv_obj_has_flag(lv_obj_get_parent(o), LV_OBJ_FLAG_HIDDEN);
}

/* Talking to the camera full screen through the recorder's input: the
 * chip, held, clicked, T, Esc, busy, a camera without talk, a grid. */
static void test_talk_chip(void)
{
    ui_model_t *m = (ui_model_t *)ui_model();
    m->talk_start = fake_talk_start;
    m->talk_stop = fake_talk_stop;
    m->talk_get = fake_talk_get;
    run(300);
    CHECK(!talk_chip_shown("Hold to talk"), "a grid: no talk chip");
    click_at(300, 200);                         /* CAM1 full screen */
    run(100);
    click_at(300, 200);
    run(400);
    CHECK(g_tiles[0].w == W && !talk_chip_shown("Hold to talk") && !talk_chip_shown("Talk"),
          "CAM1 full screen: no hint while nobody talks");
    shot("talk_chip");
    /* T, then T; T, then Esc. */
    if (pipe(g_kbd) < 0) abort();
    fcntl(g_kbd[0], F_SETFL, O_NONBLOCK);
    input_evdev_attach_keyboard(g_kbd[0], "test keyboard");
    key(KEY_T);
    run(300);
    CHECK(g_talk_ch == 0, "T: talking");
    key(KEY_T);
    run(300);
    CHECK(g_talk_ch == -1 && g_talk_stops == 1, "T again: stopped");
    key(KEY_T);
    run(300);
    key(KEY_ESC);
    run(300);
    CHECK(g_talk_ch == -1 && g_talk_stops == 2 && g_tiles[0].w == W, "Esc: stopped, still full screen");
    /* Talking, the chip is up; a click on it stops. */
    key(KEY_T);
    run(500);
    CHECK(g_talk_ch == 0 && talk_chip_shown("click or T to stop"), "T: talking, the chip up");
    shot("talk_talking");
    lv_obj_t *chip = find("click or T to stop", 1);
    int x = 0, y = 0;
    if (chip) center_of(chip, &x, &y);
    click_at(x, y);
    run(300);
    CHECK(g_talk_ch == -1 && g_talk_stops == 3 && !talk_chip_shown("Talking to"), "a click on the chip: stopped, gone");
    /* Talking, and back to the grid, where CAM1 still is: still talking;
     * its toolbar's Talk stops it, and starts it again. */
    key(KEY_T);
    run(300);
    click_at(640, 300);
    run(100);
    click_at(640, 300);
    run(400);
    CHECK(g_tiles[0].w == 640 && g_talk_ch == 0 && talk_chip_shown("Talking to "), "the grid again: still talking");
    move_to(300, 200);
    run(200);
    lv_obj_t *tb = icon_btn(&ui_icon_talk);
    CHECK(tb != NULL, "CAM1's toolbar: Talk");
    shot("talk_grid");
    if (tb) click_obj(tb);
    run(300);
    CHECK(g_talk_ch == -1 && g_talk_stops == 4 && !talk_chip_shown("Talking to"), "its Talk: stopped, no chip in a grid");
    if ((tb = icon_btn(&ui_icon_talk))) click_obj(tb);
    run(500);
    CHECK(g_talk_ch == 0 && talk_chip_shown("click or T to stop"), "its Talk again: talking to CAM1 from the grid");
    if ((tb = icon_btn(&ui_icon_talk))) click_obj(tb);
    run(300);
    CHECK(g_talk_ch == -1 && g_talk_stops == 5, "and stopped");
    run(VG_DURATION_DOUBLE_CLICK);
    /* CAM2: someone else talks; CAM3: no talk. */
    click_at(900, 200);
    run(100);
    click_at(900, 200);
    run(400);
    CHECK(talk_chip_shown("is talking to this camera"), "CAM2: who talks");
    shot("talk_busy");
    key(KEY_T);
    run(300);
    CHECK(g_talk_ch == -1 && find("admin (web 192.168.1.20) is talking", 1), "CAM2: T refused, said");
    click_at(640, 300);
    run(100);
    click_at(640, 300);
    run(400);
    click_at(300, 600);                         /* CAM3 */
    run(100);
    click_at(300, 600);
    run(400);
    CHECK(!talk_chip_shown("Hold to talk") && !talk_chip_shown("Talking to"), "CAM3: no talk, no chip");
    int starts = g_talk_starts;
    key(KEY_T);
    run(300);
    CHECK(g_talk_starts == starts && find("has no talk", 1), "CAM3: T says it has no talk");
    click_at(640, 300);
    run(100);
    click_at(640, 300);
    run(VG_DURATION_DOUBLE_CLICK + 400);
    close(g_kbd[1]);
    g_kbd[1] = -1;
    m->talk_start = NULL;
    m->talk_stop = NULL;
    m->talk_get = NULL;
    move_to(900, 200);                          /* where the tests before left the pointer */
    run(300);
}

static int g_kbd[2] = { -1, -1 };      /* pipe: test -> evdev reader, as a keyboard */

static void kev(int fd, int code, int value)
{
    vg_input_event_t e[2] = { { .type = EV_KEY, .code = (unsigned short)code, .value = value },
                                { .type = EV_SYN, .code = SYN_REPORT } };
    if (write(fd, e, sizeof e) != (ssize_t)sizeof e) abort();
}

/* A key pressed and released, with a modifier held around it (0: none). */
static void key_with(int mod, int code)
{
    if (mod) kev(g_kbd[1], mod, 1);
    kev(g_kbd[1], code, 1);
    kev(g_kbd[1], code, 0);
    if (mod) kev(g_kbd[1], mod, 0);
    run(100);
}

static void key(int code) { key_with(0, code); }

/* ---- digital zoom ------------------------------------------------------------------------- */

/* ui_zoom.c's rectangle: about a point, at the edges, an area, panning. */
static void test_zoom_math(void)
{
    const int ONE = UI_ZOOM_ONE;
    ui_rect_t z;
    ui_zoom_none(&z);
    CHECK(!ui_zoom_on(&z) && ui_zoom_factor(&z) == 1.0, "1x at first");
    /* Three notches double, about the point under the pointer: what was
     * under it (its place in the picture) still is. */
    ui_zoom_wheel(&z, 3, 300, 200, 1280, 720);
    double ax = 300.0 / 1280 * ONE, ay = 200.0 / 720 * ONE;
    CHECK(z.w == ONE / 2 && z.h == ONE / 2 && fabs(z.x + 300.0 / 1280 * z.w - ax) < 2 &&
              fabs(z.y + 200.0 / 720 * z.h - ay) < 2,
          "3 notches: 2x about the pointer (%d,%d %d)", z.x, z.y, z.w);
    ui_zoom_wheel(&z, 1, 900, 100, 1280, 720);
    double bx = z.x + 900.0 / 1280 * z.w, by = z.y + 100.0 / 720 * z.h;
    ui_zoom_wheel(&z, 2, 900, 100, 1280, 720);
    CHECK(fabs(z.x + 900.0 / 1280 * z.w - bx) < 2 && fabs(z.y + 100.0 / 720 * z.h - by) < 2,
          "two more about another point: it stays (%d,%d %d)", z.x, z.y, z.w);
    CHECK(fabs(ui_zoom_factor(&z) - 4.0) < 0.01, "6 notches: 4x (%.3f)", ui_zoom_factor(&z));
    /* At most 8x; back out to exactly 1x. */
    ui_zoom_wheel(&z, 30, 640, 360, 1280, 720);
    CHECK(z.w == ONE / 8 && z.h == ONE / 8, "at most 8x (%d)", z.w);
    ui_zoom_wheel(&z, -30, 640, 360, 1280, 720);
    CHECK(!ui_zoom_on(&z) && z.x == 0 && z.y == 0 && z.w == ONE, "back to 1x");
    /* At a corner the picture's edge stays at the tile's: the point moves. */
    ui_zoom_wheel(&z, 3, 2, 2, 1280, 720);
    CHECK(z.x >= 0 && z.y >= 0 && z.x < 200 && z.y < 200, "top left corner (%d,%d)", z.x, z.y);
    ui_zoom_none(&z);
    ui_zoom_wheel(&z, 9, 1279, 719, 1280, 720);
    CHECK(z.x + z.w <= ONE && z.y + z.h <= ONE && z.x + z.w > ONE - 64 && z.y + z.h > ONE - 128,
          "bottom right corner: inside (%d,%d %d)", z.x, z.y, z.w);
    /* Panning: the picture follows the pointer, no further than its edges. */
    ui_zoom_none(&z);
    ui_zoom_wheel(&z, 3, 640, 360, 1280, 720);
    ui_rect_t c = z;
    ui_zoom_pan(&z, 64, 36, 1280, 720);
    CHECK(z.x == c.x - 64 * c.w / 1280 && z.y == c.y - 36 * c.h / 720 && z.w == c.w, "pan by 64,36 (%d,%d)", z.x,
          z.y);
    ui_zoom_pan(&z, 100000, 100000, 1280, 720);
    CHECK(z.x == 0 && z.y == 0, "pan stops at the top left");
    ui_zoom_pan(&z, -100000, -100000, 1280, 720);
    CHECK(z.x == ONE - z.w && z.y == ONE - z.h, "... and at the bottom right");
    ui_zoom_none(&z);
    ui_zoom_pan(&z, 50, 50, 1280, 720);
    CHECK(!ui_zoom_on(&z), "no pan at 1x");
    /* An area: grown to the tile's shape about its middle. 200x100 of
     * 1280x720 is the wider one way: 200/1280 of the tile, 6.4x. */
    ui_zoom_area(&z, 400, 200, 200, 100, 1280, 720);
    CHECK(z.w == z.h && z.w == 10240 && abs(z.x + z.w / 2 - 500 * ONE / 1280) <= 1 &&
              abs(z.y + z.h / 2 - 250 * ONE / 720) <= 1,
          "a 200x100 area: 6.4x about its middle (%d,%d %d)", z.x, z.y, z.w);
    ui_zoom_none(&z);
    ui_zoom_area(&z, 100, 100, 40, 300, 1280, 720);
    CHECK(z.w == (int)lround(300.0 / 720 * ONE), "a tall area: its height (%d)", z.w);
    ui_zoom_none(&z);
    ui_zoom_area(&z, 10, 10, 20, 20, 1280, 720);
    CHECK(z.w == ONE / 8 && z.x == 0 && z.y == 0, "a small area at the corner: 8x, inside (%d,%d %d)", z.x, z.y, z.w);
    ui_zoom_area(&z, 0, 0, 1280, 720, 1280, 720);
    CHECK(z.w == ONE / 8, "the whole of the zoomed view: as it is (%d)", z.w);
    ui_zoom_none(&z);
    ui_zoom_area(&z, 0, 0, 1280, 720, 1280, 720);
    CHECK(!ui_zoom_on(&z), "the whole tile: 1x");
}

static void wheel(int n)
{
    ev(EV_REL, REL_WHEEL, n);
    ev(EV_SYN, SYN_REPORT, 0);
    run(60);
}

/* A left-button drag from x0, y0 to x1, y1 in a few moves. */
static void drag(int x0, int y0, int x1, int y1)
{
    move_to(x0, y0);
    ev(EV_KEY, BTN_LEFT, 1);
    ev(EV_SYN, SYN_REPORT, 0);
    run(40);
    for (int i = 1; i <= 4; ++i) move_to(x0 + (x1 - x0) * i / 4, y0 + (y1 - y0) * i / 4);
    ev(EV_KEY, BTN_LEFT, 0);
    ev(EV_SYN, SYN_REPORT, 0);
    run(60);
}

/* The selection's outline shown in tile `t`: an inert child with an
 * accent border. */
static int sel_box_shown(lv_obj_t *t)
{
    for (uint32_t i = 0; t && i < lv_obj_get_child_count(t); ++i) {
        lv_obj_t *o = lv_obj_get_child(t, (int32_t)i);
        if (!lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN) && !lv_obj_has_flag(o, LV_OBJ_FLAG_CLICKABLE) &&
            lv_obj_get_style_border_width(o, 0) > 0 &&
            lv_color_to_u32(lv_obj_get_style_border_color(o, 0)) == lv_color_to_u32(UI_C(ACCENT)) &&
            lv_obj_get_width(o) < lv_obj_get_width(t) - 10)
            return 1;
    }
    return 0;
}

static int zoom_is(int ch, int w) { return g_hzoom[ch].w == w && g_hzoom[ch].h == w; }

/* The live view's zoom: the wheel over a tile, the chip, panning, an area
 * in single view, Esc, + and -, and what puts it back to 1x. */
static void test_zoom_live(void)
{
    const int ONE = UI_ZOOM_ONE;
    if (pipe(g_kbd) < 0) abort();
    fcntl(g_kbd[0], F_SETFL, O_NONBLOCK);
    input_evdev_attach_keyboard(g_kbd[0], "test keyboard");
    run(300);
    key(KEY_4);
    move_to(W / 2, H / 2);
    run(VG_DURATION_NAVBAR_HIDE + 300);
    CHECK(g_tiles[0].w == 640 && zoom_is(0, 0), "2x2, no zoom");

    /* The wheel over CAM1 (live): 2x about the pointer. */
    int calls = g_tile_calls;
    move_to(300, 200);
    wheel(3);
    CHECK(zoom_is(0, ONE / 2) && fabs(g_hzoom[0].x + 300.0 / 640 * g_hzoom[0].w - 300.0 / 640 * ONE) < 2 &&
              fabs(g_hzoom[0].y + 200.0 / 360 * g_hzoom[0].h - 200.0 / 360 * ONE) < 2,
          "wheel over CAM1: 2x about the pointer (%d,%d %dx%d)", g_hzoom[0].x, g_hzoom[0].y, g_hzoom[0].w,
          g_hzoom[0].h);
    CHECK(find("2.0x", 0) && lv_obj_get_parent(lv_obj_get_parent(find("2.0x", 0))) == tile("Gate"),
          "the chip on CAM1: 2.0x");
    CHECK(g_tile_calls == calls, "the tiles stay where they are");
    shot("zoom_grid");
    /* CAM2 is connecting: nothing to zoom, the wheel passes. */
    move_to(900, 200);
    wheel(3);
    CHECK(zoom_is(1, 0) && zoom_is(0, ONE / 2), "no zoom on a tile without a picture");

    /* A drag pans the zoomed tile and is not a click. */
    vg_rect_t before = g_hzoom[0];
    drag(300, 200, 364, 236);
    CHECK(g_hzoom[0].w == before.w && g_hzoom[0].x == before.x - 64 * before.w / 640 &&
              g_hzoom[0].y == before.y - 36 * before.h / 360,
          "drag: panned with the pointer (%d,%d from %d,%d)", g_hzoom[0].x, g_hzoom[0].y, before.x, before.y);
    click_at(364, 236);                         /* a click after the drag: not a double click */
    run(50);
    CHECK(g_tile_calls == calls, "a drag and a click are no double click");
    run(VG_DURATION_DOUBLE_CLICK + 100);

    /* The chip: back to 1x. */
    lv_obj_t *chip = find("2.0x", 0);
    if (chip) click_obj(lv_obj_get_parent(chip));
    CHECK(zoom_is(0, 0) && !find("2.0x", 0), "the chip clicked: 1x, the chip gone");

    /* Zoomed, a double click still goes full screen, at 1x. */
    move_to(300, 200);
    wheel(2);
    CHECK(g_hzoom[0].w > 0 && find("1.6x", 0), "2 notches: 1.6x");
    click_at(300, 200);
    run(100);
    click_at(300, 200);
    run(100);
    CHECK(g_tiles[0].w == W && zoom_is(0, 0) && !find("1.6x", 0), "double click: full screen, back to 1x");

    /* Single view: an area drawn, then clicked. */
    int hz = g_hzoom_calls;
    drag(400, 200, 600, 300);
    CHECK(sel_box_shown(tile("Gate")) && zoom_is(0, 0) && g_hzoom_calls == hz && g_tiles[0].w == W,
          "a drag at 1x: a rectangle, no zoom yet");
    shot("zoom_select");
    click_at(500, 250);
    /* 201 x 101 pixels (both ends in): 201 / 1280 of the screen, 6.4x */
    CHECK(g_hzoom[0].w == g_hzoom[0].h && abs(g_hzoom[0].w - 10291) <= 2 &&
              abs(g_hzoom[0].x + g_hzoom[0].w / 2 - 500 * ONE / W) <= 64 &&
              abs(g_hzoom[0].y + g_hzoom[0].h / 2 - 250 * ONE / H) <= 64 && !sel_box_shown(tile("Gate")) && find("6.4x", 0),
          "clicked inside: zoomed to it at the screen's shape (%d,%d %d)", g_hzoom[0].x, g_hzoom[0].y, g_hzoom[0].w);
    CHECK(g_tiles[0].w == W, "and still single view");
    shot("zoom_area");
    run(VG_DURATION_DOUBLE_CLICK + 100);
    key(KEY_ESC);
    CHECK(zoom_is(0, 0) && !find("6.4x", 0), "Esc: 1x");

    /* A rectangle dropped by a click outside it, or by Esc. */
    drag(400, 200, 600, 300);
    click_at(900, 500);
    CHECK(!sel_box_shown(tile("Gate")) && zoom_is(0, 0) && g_tiles[0].w == W, "a click outside: dropped");
    drag(400, 200, 600, 300);
    key(KEY_ESC);
    CHECK(!sel_box_shown(tile("Gate")) && zoom_is(0, 0), "Esc: dropped");
    /* Too small to be one. */
    drag(400, 200, 405, 203);
    CHECK(!sel_box_shown(tile("Gate")), "a few pixels: no rectangle");
    run(VG_DURATION_DOUBLE_CLICK + 100);

    /* + and - on the selected tile, about its middle. */
    key_with(KEY_LEFTSHIFT, KEY_EQUAL);
    CHECK(g_hzoom[0].w > 0 && abs(g_hzoom[0].x + g_hzoom[0].w / 2 - ONE / 2) <= 1, "+: zoomed about the middle");
    key(KEY_EQUAL);
    key(KEY_EQUAL);
    CHECK(zoom_is(0, ONE / 2), "= twice more: 2x");
    key(KEY_MINUS);
    key(KEY_MINUS);
    key(KEY_MINUS);
    CHECK(zoom_is(0, 0), "- three times: 1x");

    /* Another layout or page: 1x. */
    move_to(640, 360);
    wheel(4);
    CHECK(g_hzoom[0].w > 0, "zoomed again");
    key(KEY_PAGEDOWN);
    CHECK(zoom_is(0, 0) && g_tiles[1].w == W, "the next page: CAM1 back to 1x");
    key(KEY_PAGEUP);
    wheel(3);
    key(KEY_4);
    CHECK(zoom_is(0, 0) && g_tiles[0].w == 640, "2x2 again: 1x");
    /* Anything over the live view: 1x. */
    move_to(300, 200);
    wheel(3);
    CHECK(g_hzoom[0].w > 0, "zoomed in the grid");
    move_to(W / 2, H - 1);
    run(300);
    click_text("Main menu");
    CHECK(zoom_is(0, 0), "the main menu over it: 1x");
    while (ui_page_top()) button(BTN_RIGHT);
    run(VG_DURATION_TOAST);

    close(g_kbd[1]);
    g_kbd[1] = -1;
    move_to(900, 200);
    run(VG_DURATION_NAVBAR_HIDE + 300);
}

/* Type ASCII text the way a US keyboard does. */
static void type(const char *text)
{
    static const char row1[] = "qwertyuiop", row2[] = "asdfghjkl", row3[] = "zxcvbnm";
    for (; *text; ++text) {
        char c = *text;
        int shift = c >= 'A' && c <= 'Z', code = 0;
        if (shift) c = (char)(c - 'A' + 'a');
        const char *p;
        if ((p = strchr(row1, c)) && c) code = KEY_Q + (int)(p - row1);
        else if ((p = strchr(row2, c)) && c) code = KEY_A + (int)(p - row2);
        else if ((p = strchr(row3, c)) && c) code = KEY_Z + (int)(p - row3);
        else if (c >= '1' && c <= '9') code = KEY_1 + c - '1';
        else if (c == '0') code = KEY_0;
        else if (c == '/') code = KEY_SLASH;
        else if (c == '.') code = KEY_DOT;
        else if (c == '-') code = KEY_MINUS;
        else if (c == ' ') code = KEY_SPACE;
        else abort();
        key_with(shift ? KEY_LEFTSHIFT : 0, code);
    }
}

static lv_obj_t *focused(void)
{
    lv_group_t *g = lv_indev_get_group(input_evdev_keypad());
    return g ? lv_group_get_focused(g) : NULL;
}

static int has_focus(lv_obj_t *o) { return o && lv_obj_has_state(o, LV_STATE_FOCUSED); }

/* The toolbar's row on tile `t` (the snapshot button's) is on the line
 * of its icons (the row with REC): centred on it, beside it on the
 * tile's inner side (`left`: the icons at the left), clear of it and of
 * the name. */
static int toolbar_on_icons_line(lv_obj_t *t, int left, const char *name)
{
    lv_obj_t *b = t ? icon_btn_in(t, &ui_icon_tb_snapshot) : NULL, *row = NULL;
    for (uint32_t i = 0; t && i < lv_obj_get_child_count(t); ++i)
        if (icon_shown(lv_obj_get_child(t, (int32_t)i), &ui_icon_rec)) row = lv_obj_get_child(t, (int32_t)i);
    if (!b || !row) {
        fprintf(stderr, "toolbar %p, icons %p\n", (void *)b, (void *)row);
        return 0;
    }
    lv_area_t ba, ra, na = { 0 };
    lv_obj_get_coords(lv_obj_get_parent(b), &ba);
    lv_obj_get_coords(row, &ra);
    lv_obj_t *nl = name ? find(name, 0) : NULL;
    if (nl) lv_obj_get_coords(nl, &na);
    int mid = (ba.y1 + ba.y2) - (ra.y1 + ra.y2);           /* twice the centres' distance */
    int beside = left ? ba.x1 >= ra.x2 + VG_SPACE_XS : ba.x2 <= ra.x1 - VG_SPACE_XS;
    int named = !nl || (left ? na.x1 > ba.x2 : na.x2 < ba.x1) || na.y1 > ba.y2 || na.y2 < ba.y1;
    if (mid < -2 || mid > 2 || !beside || !named)
        fprintf(stderr, "toolbar %d,%d..%d,%d icons %d,%d..%d,%d name %d,%d..%d,%d\n", ba.x1, ba.y1, ba.x2, ba.y2, ra.x1,
                ra.y1, ra.x2, ra.y2, na.x1, na.y1, na.x2, na.y2);
    return mid >= -2 && mid <= 2 && beside && named;
}

/* The snapshot button's look: 1 lit (kept), 2 red (none), 3 its icon
 * in the accent colour (being taken), 0 plain. */
static int snap_look(lv_obj_t *b)
{
    if (!b) return -1;
    if (lv_obj_has_state(b, LV_STATE_USER_1)) return 1;
    if (lv_obj_has_state(b, LV_STATE_USER_2)) return 2;
    lv_color_t c = lv_obj_get_style_image_recolor(lv_obj_get_child(b, 0), 0);
    return lv_color_to_u32(c) == lv_color_to_u32(lv_color_hex(VG_COLOR_ACCENT)) ? 3 : 0;
}

/* Snapshot from a tile's toolbar (its camera) and from S or F12 (the
 * selected tile): no message, the button says it, lit or red. */
static void test_snapshot_menu(void)
{
    quiet();
    int n0 = g_snap_n;
    move_to(300, 200);                          /* over CAM1 (Gate): recording, two events */
    run(200);
    CHECK(toolbar_on_icons_line(tile("Gate"), 0, "Gate"),
          "the pointer on CAM1: its toolbar on its icons' line, at their left, clear of the name");
    shot("tile_toolbar_icons");
    move_to(900, 200);                          /* over CAM2 (Yard) */
    run(200);
    lv_obj_t *b = icon_btn(&ui_icon_tb_snapshot);
    CHECK(b != NULL && snap_look(b) == 0, "the pointer on CAM2: its toolbar, with Snapshot");
    shot("tile_toolbar");
    if (b) click_obj(b);
    CHECK(g_snap_n == n0 + 1 && g_snap_ch[n0] == 1, "toolbar Snapshot: of that tile's camera (CAM2)");
    run(100);
    CHECK(snap_look(b) == 3, "being taken: its icon in the accent colour (%d)", snap_look(b));
    run(50);
    shot("snapshot_saved");                     /* kept at 400 ms, lit for 600 */
    CHECK(snap_look(b) == 1 && !find("snapshot saved", 1) && !find("ch02_", 1),
          "kept: the button lit, no message (%d)", snap_look(b));
    run(600);
    CHECK(snap_look(b) == 0 && visible(b), "then plain again, the toolbar still up (%d)", snap_look(b));
    move_to(300, 500);                          /* CAM3: its camera gives none */
    run(200);
    if ((b = icon_btn(&ui_icon_tb_snapshot))) click_obj(b);
    run(100);
    shot("snapshot_failed");                    /* none at 400 ms: red, plain, red, 200 ms each */
    CHECK(g_snap_ch[g_snap_n - 1] == 2 && snap_look(b) == 2 && !find("no snapshot", 1),
          "none: the button red, no message (%d)", snap_look(b));
    char seq[8] = "2";
    for (int i = 0, n = 1; i < 40; ++i) {
        run(20);
        int l = snap_look(b);
        if (l != seq[n - 1] - '0' && n < 7) seq[n++] = (char)('0' + l);
    }
    CHECK(!strcmp(seq, "2020"), "red, plain, red, then plain (%s)", seq);
    quiet();
}

/* S or F12 with the pointer elsewhere: the selected tile's snapshot
 * button alone, in the toolbar's place, for as long as it says. */
static void test_snapshot_keys(void)
{
    quiet();
    int n0 = g_snap_n;
    click_at(300, 200);                         /* CAM1 selected */
    run(VG_DURATION_DOUBLE_CLICK + 100);
    move_to(900, 200);                          /* the pointer on CAM2 */
    run(200);
    key(KEY_S);
    lv_obj_t *b = icon_btn_in(tile("Gate"), &ui_icon_tb_snapshot);
    CHECK(g_snap_n == n0 + 1 && g_snap_ch[n0] == 0 && b && snap_look(b) == 3 &&
              !icon_btn_in(tile("Gate"), &ui_icon_tb_quick),
          "S: a snapshot of CAM1; its snapshot button alone, being taken");
    CHECK(toolbar_on_icons_line(tile("Gate"), 0, "Gate"), "where its toolbar goes");
    run(250);
    shot("snapshot_key");
    CHECK(snap_look(b) == 1 && !find("snapshot saved", 1), "kept: lit, no message");
    run(700);
    CHECK(!icon_btn_in(tile("Gate"), &ui_icon_tb_snapshot), "then gone again");
    key(KEY_F12);
    run(500);
    CHECK(g_snap_n == n0 + 2 && g_snap_ch[n0 + 1] == 0 && icon_btn_in(tile("Gate"), &ui_icon_tb_snapshot),
          "F12: the same");
    run(700);
    /* An empty slot: nothing to take, said on its tile as a failure. */
    click_at(1200, 400);                        /* CAM4, an empty slot */
    run(VG_DURATION_DOUBLE_CLICK + 100);
    move_to(900, 200);
    run(200);
    key(KEY_S);
    b = icon_btn_in(tile("CAM 4"), &ui_icon_tb_snapshot);
    CHECK(g_snap_n == n0 + 2 && b && snap_look(b) == 2 && !find("No camera", 1),
          "S on an empty slot: its snapshot button red, no message");
    run(800);
    click_at(300, 200);                         /* CAM1 selected again, the pointer on it, for the steps after */
    run(VG_DURATION_DOUBLE_CLICK + 100);
    quiet();
}

static void test_keyboard_live(void)
{
    if (pipe(g_kbd) < 0) abort();
    fcntl(g_kbd[0], F_SETFL, O_NONBLOCK);
    input_evdev_attach_keyboard(g_kbd[0], "test keyboard");
    run(VG_DURATION_TOAST);                     /* the last toast is gone */
    click_at(300, 200);                         /* CAM1, by the mouse: selected */
    run(VG_DURATION_DOUBLE_CLICK + 100);
    CHECK(!ui_keyboard_in_use(), "no key yet");

    key(KEY_RIGHT);
    CHECK(ui_keyboard_in_use(), "a key: the keyboard is in use");
    CHECK(has_focus(tile("Yard")) && !has_focus(tile("Gate")), "Right: CAM2 selected");
    move_to(1000, 600);                         /* the mouse over CAM4 changes nothing */
    CHECK(has_focus(tile("Yard")), "hover does not take the selection");
    shot("focus");

    key(KEY_ENTER);
    CHECK(g_tiles[1].w == W && g_tiles[0].w == 0, "Enter: CAM2 full screen");
    CHECK(has_focus(tile("Yard")), "still selected full screen");
    key(KEY_ENTER);
    CHECK(g_tiles[0].w == 640 && g_tiles[1].w == 640, "Enter again: back to 2x2");
    key(KEY_DOWN);
    CHECK(has_focus(tile("CAM 4")), "Down: CAM4");
    key(KEY_1);
    CHECK(g_tiles[3].w == W && g_tiles[0].w == 0, "1: single view of the selected CAM4");
    key(KEY_PAGEDOWN);
    CHECK(g_tiles[0].w == W, "PageDown: next page (wraps to CAM1)");
    key(KEY_RIGHTBRACE);
    CHECK(g_tiles[1].w == W, "]: next page, CAM2");
    key(KEY_PAGEUP);
    key(KEY_LEFTBRACE);
    CHECK(g_tiles[3].w == W, "PageUp, [: back two pages, CAM4");
    key(KEY_4);
    CHECK(g_tiles[0].w == 640 && g_tiles[3].w == 640 && has_focus(tile("CAM 4")), "4: 2x2, CAM4 still selected");

    key(KEY_TAB);
    run(300);                                   /* it slides up */
    lv_obj_t *menu = find("Main menu", 1);
    int x, y;
    if (menu) center_of(menu, &x, &y);
    CHECK(menu && y < H && has_focus(lv_obj_get_parent(menu)), "Tab: the navigation bar comes up, focused");
    key(KEY_ESC);
    run(VG_DURATION_NAVBAR_HIDE + 300);
    menu = find("Main menu", 1);
    if (menu) center_of(menu, &x, &y);
    CHECK(has_focus(tile("CAM 4")) && (!menu || y >= H), "Esc: back to the tiles, the bar hides");

    key_with(KEY_LEFTSHIFT, KEY_F10);
    CHECK(ui_popup_is_open() && find("Split", 1), "Shift+F10: the context menu");
    key(KEY_ESC);

    /* Split: Right opens it, Esc or Left closes it, then the menu. */
    key(KEY_COMPOSE);
    for (int i = 0; i < 7; ++i) key(KEY_DOWN);  /* down to Split */
    key(KEY_RIGHT);
    CHECK(ui_popup_sub_is_open() && has_focus(lv_obj_get_parent(find("4 windows", 1))),
          "Menu key, Down x7, Right: Split open on the current layout");
    shot("split");
    key(KEY_ESC);
    CHECK(!ui_popup_sub_is_open() && ui_popup_is_open(), "Esc closes the submenu only");
    key(KEY_RIGHT);
    key(KEY_LEFT);
    CHECK(!ui_popup_sub_is_open() && ui_popup_is_open(), "Left closes it too");
    key(KEY_ENTER);
    key(KEY_UP);
    key(KEY_ENTER);
    CHECK(!ui_popup_is_open() && g_tiles[3].w == W && g_tiles[0].w == 0, "Enter, Up, Enter: 1 window, CAM4");
    key(KEY_8);
    key(KEY_0);
    CHECK(g_tiles[3].w == W, "8 and 0 do nothing on a 4-channel platform");
    key(KEY_4);

    key(KEY_F1);
    CHECK(ui_popup_is_open() && find("Keyboard shortcuts", 1), "F1: help");
    shot("help");
    key(KEY_ESC);
    CHECK(!ui_popup_is_open(), "Esc closes the help");
    key_with(KEY_LEFTSHIFT, KEY_SLASH);
    CHECK(ui_popup_is_open() && find("Keyboard shortcuts", 1), "?: help");
    key(KEY_F1);
    CHECK(!ui_popup_is_open(), "F1 again closes it");
    key(KEY_ESC);
    CHECK(!ui_popup_is_open() && !ui_page_top(), "Esc on the live view opens nothing");
}

static void test_keyboard_settings(void)
{
    key(KEY_M);
    CHECK(ui_page_top() && find("STORAGE", 0), "M: main menu");
    lv_obj_t *card1 = lv_obj_get_parent(lv_obj_get_parent(find("PLAYBACK", 0)));
    CHECK(has_focus(card1), "the first card focused");
    key(KEY_RIGHT);
    key(KEY_DOWN);
    lv_obj_t *backup = lv_obj_get_parent(lv_obj_get_parent(find("BACKUP", 0)));
    CHECK(has_focus(backup), "Right, Down: BACKUP");
    shot("menu_focus");
    key(KEY_ENTER);
    CHECK(find("November 2026", 0) && find("Choose all", 0), "Enter: BACKUP opens");
    key(KEY_ESC);
    CHECK(find("DISPLAY", 0) && !ui_popup_is_open(), "Esc: back in the menu");

    /* The mouse on another card: the ring moves there, one ring only. */
    click_text("DISPLAY");
    CHECK(find("Resolution", 0), "a click on DISPLAY opens it");
    key(KEY_ESC);
    lv_obj_t *display = lv_obj_get_parent(lv_obj_get_parent(find("DISPLAY", 0)));
    CHECK(has_focus(display) && !has_focus(backup) && !has_focus(card1), "the clicked card has the ring, alone");
    key(KEY_LEFT);
    CHECK(has_focus(backup), "and the arrows go on from it");
    key(KEY_TAB);
    CHECK(has_focus(lv_obj_get_parent(find("CAMERA", 0))), "Tab: the management row");
    key(KEY_RIGHT);
    key(KEY_RIGHT);
    CHECK(has_focus(lv_obj_get_parent(find("STORAGE", 0))), "Right, Right: STORAGE");
    key(KEY_ENTER);
    CHECK(find("Disk Manager", 0), "Enter: the storage screen");
    key(KEY_ESC);
    CHECK(find("Main menu", 0), "Esc: back");
    open_form("record");
    lv_obj_t *path = textarea(0), *seg = textarea(1);
    CHECK(find("Recording directory", 0) && focused() == path, "Enter: the form, its first field focused");
    lv_obj_t *kb = lv_obj_get_child(lv_screen_active(), -1);

    /* Backspace, held: the kernel's repeats delete too. */
    kev(g_kbd[1], KEY_BACKSPACE, 1);
    for (int i = 0; i < 9; ++i) kev(g_kbd[1], KEY_BACKSPACE, 2);
    kev(g_kbd[1], KEY_BACKSPACE, 0);
    run(400);
    CHECK(!strcmp(lv_textarea_get_text(path), ""), "Backspace and its repeats: '%s' left", lv_textarea_get_text(path));
    type("/tmp/Kbd");
    CHECK(!strcmp(lv_textarea_get_text(path), "/tmp/Kbd"), "typed: %s", lv_textarea_get_text(path));
    CHECK(lv_obj_has_flag(kb, LV_OBJ_FLAG_HIDDEN), "no on-screen keyboard with a keyboard in use");
    key(KEY_ENTER);
    CHECK(focused() == seg, "Enter in a text field: the next field");
    int before = atoi(lv_textarea_get_text(seg));
    key(KEY_UP);
    key(KEY_UP);
    key(KEY_DOWN);
    CHECK(atoi(lv_textarea_get_text(seg)) == before + 1, "Up, Up, Down: %d -> %s", before, lv_textarea_get_text(seg));
    CHECK(focused() == seg, "arrows on a number change it, not the focus");
    key(KEY_TAB);
    lv_obj_t *after = focused();
    key_with(KEY_LEFTSHIFT, KEY_TAB);
    CHECK(after != seg && focused() == seg, "Tab, Shift+Tab");
    shot("form_focus");

    unsigned gen = config_generation();
    key_with(KEY_LEFTCTRL, KEY_S);
    vigil_config_t c;
    config_get(&c);
    CHECK(config_generation() == gen + 1 && !strcmp(c.record.path, "/tmp/Kbd") && c.record.segment == before + 1,
          "Ctrl+S saved: %s, %d", c.record.path, c.record.segment);
    CHECK(find("Saved", 1), "toast");
    key(KEY_ESC);
    CHECK(find("Main menu", 0) && ui_page_top() && !find("Recording directory", 0), "Esc: back to the menu");

    /* Unsaved changes: Esc asks; Enter keeps the page (Cancel is focused);
     * Right, Enter discards. */
    open_form("record");
    CHECK(find("Recording directory", 0), "the form again");
    type("x");
    key(KEY_ESC);
    CHECK(ui_popup_is_open() && find("Discard the changes", 1), "Esc with changes asks");
    key(KEY_ENTER);
    CHECK(!ui_popup_is_open() && find("Recording directory", 0), "Enter: Cancel, still on the form");
    key(KEY_ESC);
    key(KEY_RIGHT);
    key(KEY_ENTER);
    CHECK(!ui_popup_is_open() && find("Main menu", 0) && !find("Recording directory", 0), "Right, Enter: discarded");
    config_get(&c);
    CHECK(!strcmp(c.record.path, "/tmp/Kbd"), "nothing saved");

    /* The Channels page: Tab to the channel table, Space and Enter check
     * a channel, E edits it, Delete asks to delete its camera. */
    key(KEY_LEFT);
    key(KEY_LEFT);
    key(KEY_ENTER);
    CHECK(find("Search settings", 1), "Left, Left: CAMERA, the Channels page");
    CHECK(c.n_cameras == 1, "one camera left by the steps before");
    lv_obj_t *chans = NULL, *rows = chan_rows();
    int saw_show = 0, saw_clear = 0;
    for (int i = 0; i < 40 && !chans; ++i) {
        key(KEY_TAB);
        lv_obj_t *f = focused();
        if (f && f == dd_near("Show")) saw_show = 1;
        if (f && f == lv_obj_get_parent(find(LV_SYMBOL_TRASH "  Clear", 0))) saw_clear = 1;
        if (f && f == rows) chans = f;
    }
    CHECK(chans && saw_show && saw_clear, "Tab: Show, the channel pane's Clear, the channel table");
    key(KEY_SPACE);
    CHECK(find("1 checked", 0), "Space checks the channel");
    key(KEY_ENTER);
    CHECK(!find("1 checked", 0), "Enter unchecks it");
    key(KEY_E);
    CHECK(find("Edit CAM1", 0) && focused() && focused() == dd_near("Protocol"),
          "E: the camera in the add window, the focus on its first field");
    key(KEY_TAB);
    CHECK(focused() == textarea(0), "Tab: Address");
    lv_obj_t *sw = NULL;
    for (int i = 0; i < 20 && !(sw && lv_obj_check_type(sw, &lv_switch_class)); ++i) {
        key(KEY_TAB);
        sw = focused();
    }
    CHECK(sw && lv_obj_check_type(sw, &lv_switch_class), "Tab on to the switch");
    int on = sw && lv_obj_has_state(sw, LV_STATE_CHECKED);
    key(KEY_SPACE);
    CHECK(sw && lv_obj_has_state(sw, LV_STATE_CHECKED) != on, "Space toggles it");
    key(KEY_ENTER);
    CHECK(sw && lv_obj_has_state(sw, LV_STATE_CHECKED) == on, "Enter toggles it back");
    key(KEY_UP);
    CHECK(focused() && focused() == dd_near("Snapshot source"), "Up: the field above");
    key(KEY_ESC);
    CHECK(find("Search settings", 1) && !ui_popup_is_open(), "Esc: unchanged, back on the Channels page");
    key(KEY_DELETE);
    CHECK(ui_popup_is_open() && find("Delete the camera of channel 1?", 1), "Delete on a row asks");
    key(KEY_ESC);
    CHECK(!ui_popup_is_open(), "Esc: not cleared");
    key(KEY_ESC);
    key(KEY_ESC);
    CHECK(!ui_page_top(), "Esc, Esc: back on the live view");
}

/* A drop-down (no setting has one yet): the arrows change it in place,
 * Enter opens the list. */
static void test_keyboard_dropdown(void)
{
    ui_page_t *p = ui_page_push("Test");
    lv_obj_t *dd = lv_dropdown_create(p->body);
    lv_dropdown_set_options(dd, "one\ntwo\nthree");
    lv_group_add_obj(p->group, dd);
    ui_page_ready(p);
    run(50);
    CHECK(focused() == dd, "the drop-down is focused");
    key(KEY_DOWN);
    key(KEY_RIGHT);
    CHECK(lv_dropdown_get_selected(dd) == 2, "Down, Right: third (%u)", (unsigned)lv_dropdown_get_selected(dd));
    key(KEY_UP);
    CHECK(lv_dropdown_get_selected(dd) == 1 && !lv_dropdown_is_open(dd), "Up: second, closed");
    key(KEY_ENTER);
    CHECK(lv_dropdown_is_open(dd), "Enter opens the list");
    key(KEY_UP);
    key(KEY_ENTER);
    CHECK(!lv_dropdown_is_open(dd) && lv_dropdown_get_selected(dd) == 0, "Up, Enter: first, closed");
    key(KEY_ENTER);
    key(KEY_ESC);
    CHECK(!lv_dropdown_is_open(dd) && ui_page_top() == p, "Esc closes the list, not the page");
    key(KEY_ESC);
    CHECK(!ui_page_top(), "Esc: the page");
}

static void osk_cancel_cb(lv_event_t *e) { ui_osk_hide(lv_event_get_target(e)); }

/* Press the on-screen keyboard's key `text` (by its text: the buttons
 * have no labels of their own to click). */
static int osk_key(lv_obj_t *kb, const char *text)
{
    for (uint32_t i = 0;; ++i) {
        const char *t = lv_buttonmatrix_get_button_text(kb, i);
        if (!t) return -1;
        if (strcmp(t, text)) continue;
        lv_buttonmatrix_set_selected_button(kb, i);
        lv_obj_send_event(kb, LV_EVENT_VALUE_CHANGED, &i);
        run(30);
        return 0;
    }
}

static lv_obj_t *osk(void)
{
    /* A window's own is over it; else the page's. */
    lv_obj_t *kb = ui_popup_is_open() ? first_of(lv_layer_top(), &lv_keyboard_class) : NULL;
    if (!kb) kb = lv_obj_get_child(lv_screen_active(), -1);
    return kb && lv_obj_check_type(kb, &lv_keyboard_class) ? kb : NULL;
}

/* An empty slot's "+": Channels with that channel marked; its row's "+"
 * opens the add window for it; the on-screen keyboard (mouse only) next
 * to the field; a camera added at channel 4 with 2 and 3 left empty. Then
 * Channel info. */
static void test_empty_slot(void)
{
    vigil_config_t c;
    config_get(&c);
    CHECK(!ui_keyboard_in_use() && c.n_cameras == 1, "mouse only; one camera (%d)", c.n_cameras);
    lv_obj_t *plus = NULL;
    lv_obj_t *t4 = tile("CAM 4");
    for (uint32_t i = 0; t4 && i < lv_obj_get_child_count(t4); ++i) {
        lv_obj_t *o = lv_obj_get_child(t4, (int32_t)i);
        if (lv_obj_check_type(o, &lv_button_class) && visible(o)) plus = o;
    }
    CHECK(plus, "CAM 4: a \"+\"");
    if (!plus) return;
    int x, y;
    center_of(plus, &x, &y);
    click_at(x, y);
    run(100);
    char sel[32] = "";
    lv_obj_t *dd;
    CHECK(find("Channel 4: check a device above", 1) && !find("Add channel 4", 0),
          "\"+\": Channels, for channel 4 (not the add window)");
    shot("tile_add_channels");
    /* Its row's "+", nothing checked above: the same window, channel 4. */
    click_chan_icon(3, CH_OP, OP_DEL);
    sel[0] = 0;
    dd = dd_near("Channel");
    if (dd) lv_dropdown_get_selected_str(dd, sel, sizeof sel);
    CHECK(find("Add channel 4", 0) && !strcmp(sel, "D04  empty"), "+: Add channel 4 (%s)", sel);
    button(BTN_RIGHT);
    run(100);
    /* Its edit icon: the window as well; a camera typed with the mouse. */
    click_chan_icon(3, CH_OP, OP_EDIT);
    run(100);
    CHECK(find("Add channel 4", 0), "edit on an empty channel: Add channel 4");
    man_proto(UI_MANUAL_RTSP);
    lv_obj_t *url = ta_near("Address");
    center_of(url, &x, &y);
    click_at(x, y);
    lv_obj_t *kb = osk();
    lv_area_t ka, ua;
    if (kb) lv_obj_get_coords(kb, &ka);
    lv_obj_get_coords(url, &ua);
    CHECK(kb && visible(kb) && ka.y1 > ua.y2 && ka.x1 == ua.x1 && lv_obj_get_width(kb) <= 600 &&
          lv_obj_get_height(kb) <= 200, "the keyboard: small, right below the field (%d,%d %dx%d)",
          kb ? ka.x1 : -1, kb ? ka.y1 : -1, kb ? lv_obj_get_width(kb) : 0, kb ? lv_obj_get_height(kb) : 0);
    shot("osk");
    static const char *const typed[] = { "1", "0", ".", "1", ".", "1", ".", "4" };
    for (size_t i = 0; kb && i < sizeof typed / sizeof typed[0]; ++i) osk_key(kb, typed[i]);
    CHECK(!strcmp(lv_textarea_get_text(url), "10.1.1.4"), "typed with the mouse: %s", lv_textarea_get_text(url));
    osk_key(kb, LV_SYMBOL_OK);
    CHECK(kb && !visible(kb), "done: closed");
    lv_obj_t *path = ta_near("Main stream");
    center_of(path, &x, &y);
    click_at(x, y);
    kb = osk();
    static const char *const typed2[] = { "/", LV_SYMBOL_UP, "C", "a", "m" };
    for (size_t i = 0; kb && i < sizeof typed2 / sizeof typed2[0]; ++i) osk_key(kb, typed2[i]);
    osk_key(kb, "#+=");
    shot("osk_symbols");
    osk_key(kb, "?");
    osk_key(kb, "a");                           /* not on this page */
    osk_key(kb, "abc");
    osk_key(kb, "x");
    CHECK(!strcmp(lv_textarea_get_text(path), "/Cam?x"), "the path, symbols too: %s", lv_textarea_get_text(path));
    osk_key(kb, LV_SYMBOL_OK);
    shot("osk_window");
    click_text(LV_SYMBOL_SAVE "  Save");
    run(400);
    CHECK(g_dj_manual_ch == 4 && !strcmp(g_dj_manual.host, "10.1.1.4") && !strcmp(g_dj_manual.main_path, "/Cam?x"),
          "saved to channel 4: %s%s", g_dj_manual.host, g_dj_manual.main_path);
    /* The fake adds nothing: the camera there, as the core adds it, 2 and 3
     * empty (the tests after this one use it). */
    cam_addr_t na = cam_url("rtsp://10.1.1.4/Cam?x");
    char *was = config_get_json("cameras", 0), *now = was ? disc_cameras_with(was, 4, &na, "", 0, NULL) : NULL;
    schema_errors_t nse = { 0 };
    CHECK(now && config_put_json("cameras", now, strlen(now), &nse) == CONFIG_OK, "a camera at channel 4");
    free(was);
    free(now);
    run(300);
    config_get(&c);
    CHECK(c.n_cameras == 4 && !c.cameras[1].addr.protocol[0] && !c.cameras[2].addr.protocol[0], "2 and 3 empty (%d)",
          c.n_cameras);
    CHECK(find("Search settings", 1) && find("10.1.1.4", 0), "back on Channels, its camera there");
    button(BTN_RIGHT);
    run(100);

    /* A field low on the screen: the keyboard opens above it; a click
     * outside closes it (the page hides it on LV_EVENT_CANCEL). */
    ui_page_t *p = ui_page_push("Test");
    lv_obj_t *low = lv_textarea_create(p->scr);
    lv_textarea_set_one_line(low, 1);
    lv_obj_set_width(low, 400);
    lv_obj_set_pos(low, 800, H - 60);
    kb = ui_osk_create(p->scr);
    lv_obj_add_event_cb(kb, osk_cancel_cb, LV_EVENT_CANCEL, NULL);
    ui_osk_show(kb, low, 0);
    run(50);
    lv_obj_get_coords(kb, &ka);
    lv_obj_get_coords(low, &ua);
    CHECK(visible(kb) && ka.y2 < ua.y1 && ka.x2 <= W - VG_SPACE_SM, "a low field: the keyboard above it, on the "
          "screen (%d,%d-%d,%d)", ka.x1, ka.y1, ka.x2, ka.y2);
    shot("osk_above");
    click_at(200, 200);
    CHECK(!visible(kb), "a click outside closes it");
    button(BTN_RIGHT);
    move_to(W / 2, H - 1);
    run(300);
    click_text("Main menu");
    click_text("OPERATION");
    click_text("Bitrate");
    g_xm_chan4 = 1;
    click_text("Channel info");
    run(1100);
    CHECK(find("Channel info", 0) && find("1920x1080", 0) && find("motion, human", 0) &&
          find("Connecting", 0), "Channel info: state, size, events");
    CHECK(find("Front door", 0) && find("monitor refused (Ret 103)", 0) && find("640x360", 0),
          "Channel info: the sub-stream live, the main stream's failure in its own column");
    shot("channel_info");
    g_xm_chan4 = 0;
    button(BTN_RIGHT);
    /* Bitrate: each channel's streams, state and what it brings in, every 2 s. */
    click_text("Bitrate");
    run(100);
    CHECK(find("1920x1080", 0) && find("704x576", 0) && find("Connected", 0) && find("4.60 Mbit/s", 0) &&
              find("Connecting", 0) && find("Total: 4.60 Mbit/s", 0),
          "Bitrate: CAM1's main and sub, connected, 4.60 Mbit/s; CAM2 connecting");
    shot("operation_bitrate");
    button(BTN_RIGHT);
    button(BTN_RIGHT);
    CHECK(!ui_page_top(), "back on the live view");
}

/* Pick `text` in drop-down `dd`. */
static void dd_pick_text(lv_obj_t *dd, const char *text)
{
    char opts[512];
    snprintf(opts, sizeof opts, "%s", lv_dropdown_get_options(dd));
    int i = 0;
    for (char *p = strtok(opts, "\n"); p; p = strtok(NULL, "\n"), ++i)
        if (!strcmp(p, text)) {
            lv_dropdown_set_selected(dd, (uint32_t)i);
            return;
        }
}

/* Exit: reboot and shutdown asked, then done; the on-screen login: off by
 * default, then on: the menu needs a user, a wrong password is refused,
 * a user without the permission is told, Exit > Logout and idle end it. */
static void test_session(void)
{
    CHECK(!ui_login_required(), "the on-screen login is off by default");
    move_to(300, 200);
    button(BTN_RIGHT);
    click_text("Exit");
    CHECK(ui_popup_is_open() && find("Shutdown", 1) && !find("the on-screen login is off", 1),
          "Exit: the chooser, without a note under it");
    lv_obj_t *out = find("Logout", 1);
    CHECK(out && lv_obj_has_state(lv_obj_get_parent(out), LV_STATE_DISABLED), "Logout: off without a login");
    shot("exit");
    click_text("Reboot");
    CHECK(ui_popup_is_open() && find("Reboot the recorder?", 1), "Reboot asks first");
    shot("reboot_confirm");
    click_text("Cancel");
    CHECK(g_power == -1 && !ui_popup_is_open(), "Cancel: nothing");
    button(BTN_RIGHT);
    click_text("Exit");
    click_text("Shutdown");
    lv_obj_t *yes = find_in(lv_layer_top(), "Shutdown", 0);
    if (yes) {
        int x, y;
        center_of(yes, &x, &y);
        click_at(x, y);
    }
    CHECK(g_power == 0 && find("Shutting down", 1), "Shutdown, confirmed: asked of the system");
    run(VG_DURATION_TOAST + 100);

    /* The login on, out after a minute without use. */
    schema_errors_t se = { 0 };
    static const char on[] = "{\"login\":true,\"idle_logout\":1}", off[] = "{\"login\":false}";
    CHECK(config_put_json("ui", on, strlen(on), &se) == CONFIG_OK, "login on");
    ui_app_refresh();
    run(300);
    CHECK(ui_login_required() && !ui_logged_in(), "required, nobody in");
    move_to(W / 2, H - 1);
    run(300);
    click_text("Main menu");
    CHECK(ui_popup_is_open() && find("Log in", 1) && !ui_page_top(), "the menu asks for a user");
    lv_obj_t *dd = NULL, *pw = NULL;
    int seen = 0;
    pw = find_textarea(lv_layer_top(), 0, &seen);
    shot("login");
    CHECK(pw && lv_textarea_get_password_mode(pw), "a password field");
    if (pw) lv_textarea_set_text(pw, "nope");
    click_text("Log in");                       /* the title: nothing */
    lv_obj_t *btn = find_nth(lv_layer_top(), "Log in", 1);
    int bx, by;
    if (btn) {
        center_of(btn, &bx, &by);
        click_at(bx, by);
    }
    CHECK(find("Wrong user or password", 1) && !ui_logged_in(), "a wrong password: refused");
    shot("login_wrong");
    if (pw) lv_textarea_set_text(pw, "rootpw");
    /* the refusal's line moved the button */
    if ((btn = find_nth(lv_layer_top(), "Log in", 1))) {
        center_of(btn, &bx, &by);
        click_at(bx, by);
    }
    CHECK(ui_logged_in() && !strcmp(ui_session_user(), "root") && ui_page_top(), "root: in, the menu opens");
    button(BTN_RIGHT);
    move_to(300, 200);
    button(BTN_RIGHT);
    click_text("Exit");
    out = find("Logout", 1);
    CHECK(out && !lv_obj_has_state(lv_obj_get_parent(out), LV_STATE_DISABLED), "Logout: there now");
    click_text("Logout");
    CHECK(!ui_logged_in() && find("Logged out", 1), "logged out");
    run(VG_DURATION_TOAST + 100);

    /* A user with the live view only: in, but not into Camera. */
    g_fu[g_nfu] = (ui_user_t){ .name = "liv", .group = "watch", .enabled = 1, .password_set = 1 };
    g_fg[g_nfg] = (ui_group_t){ .name = "watch", .perms = UI_PERM_LIVE, .editable = 1 };
    ++g_nfu;
    ++g_nfg;
    move_to(W / 2, H - 1);
    run(300);
    click_text("Main menu");
    dd = NULL;
    seen = 0;
    pw = find_textarea(lv_layer_top(), 0, &seen);
    /* the drop-down: the first one on the top layer */
    lv_obj_t *stack[64];
    int sp = 0;
    stack[sp++] = lv_layer_top();
    while (sp && !dd) {
        lv_obj_t *o = stack[--sp];
        if (lv_obj_check_type(o, &lv_dropdown_class)) dd = o;
        for (uint32_t i = 0; i < lv_obj_get_child_count(o) && sp < 64; ++i) stack[sp++] = lv_obj_get_child(o, (int32_t)i);
    }
    CHECK(dd && pw, "the dialog again");
    if (dd) dd_pick_text(dd, "liv");
    if (pw) lv_textarea_set_text(pw, "livpw");
    btn = find_nth(lv_layer_top(), "Log in", 1);
    if (btn) {
        center_of(btn, &bx, &by);
        click_at(bx, by);
    }
    CHECK(ui_logged_in() && !strcmp(ui_session_user(), "liv") && ui_page_top(), "liv: in, the menu");
    click_text("CAMERA");
    CHECK(find("no permission", 1) && find("Main menu", 0), "liv: not into Camera");
    {
        /* Events: the rules seen, their editors read only */
        char *rules_was = config_get_json("alarm_rules", 0);
        const char *one = "[{\"source\": \"motion\", \"camera\": 0, \"enabled\": true, \"alarm_out\": \"1\"}]";
        schema_errors_t re = { 0 };
        CHECK(config_put_json("alarm_rules", one, strlen(one), &re) == CONFIG_OK, "a motion rule for every camera");
        run(VG_DURATION_TOAST);
        click_text("EVENTS");
        run(200);
        nav_to("Camera events");
        lv_obj_t *mr = row_with("Motion");
        CHECK(find("needs the system permission", 1) && mr && btn_in(mr, "Actions"), "liv: Camera events seen");
        if (mr) click_obj(btn_in(mr, "Actions"));
        run(100);
        lv_obj_t *sw = switch_in_row("Buzzer"), *out = row_with("Alarm output");
        CHECK(find("Read only: changing what events do needs the system permission.", 1) && find_btn_text("Close") &&
                  !find_btn_text("OK") &&
                  sw && lv_obj_has_state(sw, LV_STATE_DISABLED) && out &&
                  lv_obj_has_state(first_of(out, &lv_textarea_class), LV_STATE_DISABLED),
              "liv: the actions editor read only, Close alone");
        shot("events_readonly");
        click_btn("Close");
        run(100);
        click_obj(btn_in(row_with("Motion"), "Schedule"));
        run(100);
        CHECK(find("Read only", 1) && find_btn_text("Close") && find_btn_text("Custom") &&
                  lv_obj_has_state(find_btn_text("Custom"), LV_STATE_DISABLED),
              "liv: the schedule read only");
        click_btn("Close");
        run(100);
        click_btn("Copy to...");
        run(100);
        CHECK(!find("Copy CAM", 0), "liv: Copy to refused");
        run(VG_DURATION_TOAST);
        if (rules_was) {
            /* the section's JSON is the array */
            CHECK(config_put_json("alarm_rules", rules_was, strlen(rules_was), &re) == CONFIG_OK, "the rules back");
            free(rules_was);
        }
        button(BTN_RIGHT);
        run(100);
        button(BTN_RIGHT);
        run(100);
    }
    button(BTN_RIGHT);

    /* A minute without a key or the mouse: out. */
    run(61 * 1000);
    CHECK(!ui_logged_in() && !ui_page_top(), "idle: logged out, the live view");
    CHECK(config_put_json("ui", off, strlen(off), &se) == CONFIG_OK, "login off again");
    ui_app_refresh();
    run(300);
    --g_nfu;
    --g_nfg;
}


/* ---- PTZ ----------------------------------------------------------------------------------- */

/* The `nth` image showing `src` under `o` (depth first), or NULL. */
static lv_obj_t *img_in(lv_obj_t *o, const void *src, int *nth)
{
    if (lv_obj_check_type(o, &lv_image_class) && is_icon(lv_image_get_src(o), src) && visible(o) && (*nth)-- == 0) return o;
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *r = img_in(lv_obj_get_child(o, (int32_t)i), src, nth);
        if (r) return r;
    }
    return NULL;
}

/* The button showing icon `src` (the `nth`), its middle in x, y. */
static lv_obj_t *icon_button(const void *src, int nth, int *x, int *y)
{
    lv_obj_t *i = img_in(front(), src, &nth);
    lv_obj_t *b = i ? lv_obj_get_parent(i) : NULL;
    if (b && x) center_of(b, x, y);
    return b;
}

static void press(int down)
{
    ev(EV_KEY, BTN_LEFT, down);
    ev(EV_SYN, SYN_REPORT, 0);
}

/* The last move's pan, tilt, zoom; -1 when the last call was not one. */
static int last_move(double *p, double *t, double *z)
{
    int ch;
    return sscanf(fplast(), "move %d %lf %lf %lf", &ch, p, t, z) == 4 ? ch : -1;
}

static int stopped(void) { return !strncmp(fplast(), "stop", 4); }

static void test_ptz(void)
{
    run(VG_DURATION_TOAST);
    fptz_reset();
    double p, t, z;
    int x, y;

    /* The context menu on CAM2 (top right of the 2x2): its PTZ. */
    move_to(900, 200);
    button(BTN_RIGHT);
    run(50);
    lv_obj_t *item = find("PTZ", 1);
    CHECK(item && lv_obj_get_style_text_color(lv_obj_get_parent(item), 0).red != UI_C(TEXT2).red,
          "PTZ is in the context menu, no longer muted");
    click_text("PTZ");
    run(100);
    CHECK(ui_ptz_is_open() && ui_ptz_channel() == 1, "PTZ opened on the camera the menu was opened on");
    CHECK(g_tiles[1].w == W && g_tiles[1].h == H && g_tiles[0].w == 0, "that camera full screen under the panel");
    CHECK(find("Gate", 1) && find("Driveway", 1) && find("NETIP", 1), "the presets and the protocol");
    CHECK(icon_button(&ui_icon_ptz_up_left, 0, NULL, NULL) && icon_button(&ui_icon_ptz_home, 0, NULL, NULL),
          "the pad, home in the middle");
    CHECK(img_in(lv_screen_active(), &ui_icon_ptz_iris, &(int){ 0 }) && find("Tour", 1),
          "zoom, focus, iris rows and the tours, all of which this camera has");

    /* Held on the picture, up and left of the middle: a move that way,
     * faster further out, kept going, stopped on release. */
    g_pn = 0;
    move_to(160, 90);
    press(1);
    run(100);
    CHECK(last_move(&p, &t, &z) == 1 && p < -0.6 && t > 0.6 && z == 0, "pressed up left: '%s'", fplast());
    int n = fpcount("move");
    run(800);
    CHECK(fpcount("move") >= n + 2, "held: repeated while it holds (%d)", fpcount("move") - n);
    CHECK(find("Moving up left", 1), "the chip says what moves");
    move_to(170, 95);                           /* a nudge is not a new command */
    CHECK(last_move(&p, &t, &z) == 1, "still the move");
    press(0);
    run(60);
    CHECK(stopped(), "released: stopped ('%s')", fplast());

    /* Pressed, then the pointer onto the panel: stopped there. */
    g_pn = 0;
    move_to(800, 600);
    press(1);
    run(100);
    CHECK(last_move(&p, &t, &z) == 1 && p > 0 && t < 0, "pressed down right: '%s'", fplast());
    move_to(1100, 600);
    run(60);
    CHECK(stopped(), "the pointer left the picture: stopped ('%s')", fplast());
    press(0);
    run(60);

    /* The wheel over the picture zooms for a moment. */
    g_pn = 0;
    move_to(400, 300);
    ev(EV_REL, REL_WHEEL, 1);
    ev(EV_SYN, SYN_REPORT, 0);
    run(100);
    CHECK(last_move(&p, &t, &z) == 1 && z > 0 && !p && !t, "wheel up: zoom in ('%s')", fplast());
    run(700);
    CHECK(stopped(), "and stopped after it");
    g_pn = 0;
    ev(EV_REL, REL_WHEEL, -1);
    ev(EV_SYN, SYN_REPORT, 0);
    run(100);
    CHECK(last_move(&p, &t, &z) == 1 && z < 0, "wheel down: zoom out");
    run(700);

    /* The pad's buttons and the lens ones, held. */
    g_pn = 0;
    CHECK(icon_button(&ui_icon_ptz_up, 0, &x, &y), "the up button");
    move_to(x, y);
    press(1);
    run(400);
    CHECK(last_move(&p, &t, &z) == 1 && p == 0 && t > 0.6 && t < 0.7, "up at the speed (5 of 8): '%s'", fplast());
    press(0);
    run(60);
    CHECK(stopped(), "released: stopped");
    g_pn = 0;
    icon_button(&ui_icon_ptz_plus, 0, &x, &y);  /* zoom + (the first +) */
    move_to(x, y);
    press(1);
    run(300);
    CHECK(last_move(&p, &t, &z) == 1 && z > 0, "zoom + held: '%s'", fplast());
    move_to(x + 200, y + 300);                   /* slid off it */
    run(60);
    CHECK(stopped(), "slid off the button: stopped");
    press(0);
    run(60);
    g_pn = 0;
    icon_button(&ui_icon_ptz_minus, 1, &x, &y);  /* focus - */
    move_to(x, y);
    press(1);
    run(100);
    CHECK(!strcmp(fplast(), "focus 1 -1.00"), "focus near: '%s'", fplast());
    press(0);
    run(60);
    CHECK(stopped(), "and stopped");
    icon_button(&ui_icon_ptz_home, 0, &x, &y);
    click_at(x, y);
    CHECK(fpcount("home 1") == 1, "the middle: home");

    /* Keys: arrows held and let go, two at once, one whose release is
     * never told; + and -, PgUp, digits, Home. */
    move_to(400, 300);
    g_pn = 0;
    kev(g_kbd[1], KEY_LEFT, 1);
    run(100);
    CHECK(last_move(&p, &t, &z) == 1 && p < 0 && t == 0, "Left: '%s'", fplast());
    for (int i = 0; i < 6; ++i) {
        kev(g_kbd[1], KEY_LEFT, 2);
        run(100);
    }
    CHECK(!fpcount("stop"), "held (the kernel's repeats): still moving");
    kev(g_kbd[1], KEY_UP, 1);
    run(100);
    CHECK(last_move(&p, &t, &z) == 1 && p < 0 && t > 0, "Left and Up: a diagonal");
    kev(g_kbd[1], KEY_LEFT, 0);
    run(100);
    CHECK(last_move(&p, &t, &z) == 1 && p == 0 && t > 0, "Left let go: up only");
    kev(g_kbd[1], KEY_UP, 0);
    run(100);
    CHECK(stopped(), "both let go: stopped");
    g_pn = 0;
    kev(g_kbd[1], KEY_DOWN, 1);
    run(100);
    CHECK(last_move(&p, &t, &z) == 1 && t < 0, "Down");
    run(VG_DURATION_PTZ_HOLD + 300);
    CHECK(stopped(), "no repeat and no release (a keyboard gone): stopped after the hold");
    kev(g_kbd[1], KEY_DOWN, 0);
    run(60);
    g_pn = 0;
    kev(g_kbd[1], KEY_KPPLUS, 1);
    run(100);
    CHECK(last_move(&p, &t, &z) == 1 && z > 0, "+: zoom in");
    kev(g_kbd[1], KEY_KPPLUS, 0);
    run(60);
    CHECK(stopped(), "+ let go");
    kev(g_kbd[1], KEY_MINUS, 1);
    run(100);
    CHECK(last_move(&p, &t, &z) == 1 && z < 0, "-: zoom out");
    kev(g_kbd[1], KEY_MINUS, 0);
    run(60);
    kev(g_kbd[1], KEY_PAGEUP, 1);
    run(100);
    CHECK(!strcmp(fplast(), "focus 1 1.00"), "PgUp: focus far");
    kev(g_kbd[1], KEY_PAGEUP, 0);
    run(60);
    CHECK(stopped(), "PgUp let go");
    g_pn = 0;
    key(KEY_2);
    CHECK(!strcmp(fplast(), "preset 1 0 2 -"), "2: preset 2 ('%s')", fplast());
    key(KEY_7);
    CHECK(fpcount("preset") == 1 && find("no preset 7", 1), "7: no such preset, said");
    key(KEY_HOME);
    CHECK(fpcount("home 1") == 1, "Home: the home position");
    CHECK(ui_ptz_is_open() && g_tiles[1].w == W, "the keys did not change the live view");

    /* A click on a preset goes there; a new one named with the keyboard. */
    g_pn = 0;
    click_text("Driveway");
    CHECK(!strcmp(fplast(), "preset 1 0 2 -"), "a click on a preset: goto");
    icon_button(&ui_icon_ptz_plus, 3, &x, &y);  /* the presets' + (after zoom, focus, iris) */
    click_at(x, y);
    CHECK(ui_popup_is_open() && find("New preset", 1), "+: the name dialog");
    type("Porch");
    key(KEY_ENTER);
    run(300);
    CHECK(fpcount("preset 1 1 - Porch") == 1 && !ui_popup_is_open(), "stored as a new preset: '%s'", fplast());
    CHECK(find("Porch", 1), "and listed");
    icon_button(&ui_icon_ptz_delete, 2, &x, &y);    /* the third row's */
    click_at(x, y);
    CHECK(find("Delete preset 3?", 1), "delete asks first");
    lv_obj_t *yes = find_in(lv_layer_top(), "Delete", 0);
    if (yes) {
        center_of(yes, &x, &y);
        click_at(x, y);
    }
    CHECK(!strcmp(fplast(), "preset 1 2 3 -"), "deleted: '%s'", fplast());
    icon_button(&ui_icon_ptz_edit, 1, &x, &y);
    click_at(x, y);
    CHECK(find("Rename preset 2", 1), "rename: the dialog");
    int seen = 0;
    lv_obj_t *ta = find_textarea(lv_layer_top(), 0, &seen);
    CHECK(ta && !strcmp(lv_textarea_get_text(ta), "Driveway"), "with the name in it");
    if (ta) lv_textarea_set_text(ta, "Lane");
    key(KEY_ENTER);
    run(100);
    CHECK(!strcmp(fplast(), "preset 1 3 2 Lane"), "renamed: '%s'", fplast());
    icon_button(&ui_icon_ptz_save, 0, &x, &y);
    click_at(x, y);
    CHECK(find("Store the camera's position now as preset 1 (Gate)?", 1), "store asks first");
    yes = find_in(lv_layer_top(), "Store", 0);
    if (yes) {
        center_of(yes, &x, &y);
        click_at(x, y);
    }
    CHECK(!strcmp(fplast(), "preset 1 1 1 -"), "stored again: '%s'", fplast());
    icon_button(&ui_icon_ptz_play, 0, &x, &y);
    click_at(x, y);
    CHECK(!strcmp(fplast(), "tour 1 1 1"), "tour 1 started: '%s'", fplast());

    /* Esc: closed, stopped, the grid back. */
    move_to(400, 300);
    press(1);
    run(100);
    g_pn = 0;
    key(KEY_ESC);
    press(0);
    run(100);
    CHECK(!ui_ptz_is_open() && fpcount("stop 1") >= 1, "Esc while moving: closed and stopped");
    CHECK(g_tiles[0].w == 640 && g_tiles[1].x == 640 && g_tiles[1].w == 640, "the 2x2 back");

    /* P on the selected camera; the right button closes it, stopping. */
    click_at(300, 200);
    run(VG_DURATION_DOUBLE_CLICK + 100);
    key(KEY_P);
    run(100);
    CHECK(ui_ptz_is_open() && ui_ptz_channel() == 0, "P: PTZ on the selected camera");
    move_to(200, 600);
    press(1);
    run(100);
    g_pn = 0;
    button(BTN_RIGHT);
    run(60);
    press(0);
    run(60);
    CHECK(!ui_ptz_is_open() && fpcount("stop 0") >= 1, "right button: closed and stopped");

    /* A camera without PTZ says so; one being asked shows its controls
     * when it has answered; a lens-only camera has no pad. */
    g_fptz.state = UI_PTZ_NONE;
    snprintf(g_fptz.error, sizeof g_fptz.error, "the camera has no PTZ (Ret 607)");
    key(KEY_P);
    run(100);
    CHECK(find("This camera has no PTZ: the camera has no PTZ (Ret 607)", 1) &&
              !icon_button(&ui_icon_ptz_up, 0, NULL, NULL),
          "no PTZ: said, no controls");
    g_fptz.state = UI_PTZ_PROBING;
    g_fptz.error[0] = 0;
    ++g_fptz.gen;
    run(300);
    CHECK(find("Asking the camera", 1), "probing");
    g_fptz.state = UI_PTZ_READY;
    g_fptz.caps = UI_PTZ_CAP_ZOOM | UI_PTZ_CAP_FOCUS | UI_PTZ_CAP_FOCUS_AUTO;
    ++g_fptz.gen;
    run(300);
    CHECK(!icon_button(&ui_icon_ptz_up, 0, NULL, NULL) && icon_button(&ui_icon_ptz_plus, 0, NULL, NULL) &&
              !find("Presets", 0) && find("AF", 0),
          "a lens without pan/tilt or presets: zoom, focus, AF");
    g_pn = 0;
    move_to(400, 300);
    press(1);
    run(100);
    press(0);
    run(60);
    CHECK(fpcount("move") == 0, "the picture does not pan a lens");
    click_text("AF");
    CHECK(!strcmp(fplast(), "af 0"), "AF: the camera's own focus");
    key(KEY_ESC);
    run(100);
    fptz_reset();

    /* With the on-screen login on, PTZ asks for a user with ptz. */
    schema_errors_t se = { 0 };
    static const char on[] = "{\"login\":true}", off[] = "{\"login\":false}";
    CHECK(config_put_json("ui", on, strlen(on), &se) == CONFIG_OK, "login on");
    ui_app_refresh();
    run(300);
    key(KEY_P);
    run(100);
    CHECK(!ui_ptz_is_open() && ui_popup_is_open() && find("Log in", 1), "PTZ: the login first");
    key(KEY_ESC);
    run(100);
    CHECK(config_put_json("ui", off, strlen(off), &se) == CONFIG_OK, "login off");
    ui_app_refresh();
    run(VG_DURATION_TOAST);
}


/* ---- an analog camera's UTC control and Color ------------------------------------------- */

/* CAM2 an analog input whose decoder chip has coax (no "menu close", as
 * AHD's protocols) and picture adjustments; what it is asked, logged. */
static char     g_ax_log[2048];
static unsigned g_ax_seq;
static int      g_ax_last = -1, g_ax_pic[UI_PICS], g_ax_saved[UI_PICS], g_ax_saves;

static void ax_log(const char *fmt, int a, int b, int c)
{
    char l[64];
    snprintf(l, sizeof l, fmt, a, b, c);
    if (strlen(g_ax_log) + strlen(l) + 2 < sizeof g_ax_log) {
        strcat(g_ax_log, l);
        strcat(g_ax_log, ";");
    }
}
static int      ax_analog(int ch) { return ch == 1; }
static unsigned ax_caps(int ch) { return ch == 1 ? UI_CAP_COAX | UI_CAP_PICTURE : 0x1F; }
static unsigned ax_cmds(int ch)
{
    return ch == 1 ? ((1u << UI_COAX_CMDS) - 1) & ~(1u << UI_COAX_MENU_CLOSE) : 0;
}
static int ax_send(int ch, int cmd)
{
    if (!(ax_cmds(ch) & (1u << cmd))) return -1;
    ax_log("coax %d %d", ch, cmd, 0);
    ++g_ax_seq;
    g_ax_last = cmd;
    return 0;
}
static void ax_last(int ch, ui_coax_last_t *o)
{
    memset(o, 0, sizeof *o);
    o->cmd = ch == 1 ? g_ax_last : -1;
    o->seq = ch == 1 ? g_ax_seq : 0;
    snprintf(o->state, sizeof o->state, "sent");
    snprintf(o->protocol, sizeof o->protocol, "acp16");
}
static int ax_pic_get(int ch, int *v)
{
    if (ch != 1) return -1;
    memcpy(v, g_ax_saved, sizeof g_ax_saved);
    return 0;
}
static int ax_pic_preview(int ch, int w, int v)
{
    ax_log("pic %d %d %d", ch, w, v);
    g_ax_pic[w] = v;
    return 0;
}
static int ax_pic_save(int ch, const int *v)
{
    ax_log("save %d %d %d", ch, v[0], v[2]);
    memcpy(g_ax_saved, v, sizeof g_ax_saved);
    ++g_ax_saves;
    return 0;
}

/* CAM2's signal kind: AHD, CVI and TVI offered (an HD Mode's), the chip
 * finding AHD; what is saved, logged. */
static int g_ax_sig;
static int ax_sig_get(int ch, int *want, int *now, unsigned *offered)
{
    if (ch != 1) return -1;
    *want = g_ax_sig;
    *now = g_ax_sig ? g_ax_sig : UI_SIG_AHD;
    *offered = 1u << UI_SIG_AHD | 1u << UI_SIG_CVI | 1u << UI_SIG_TVI;
    return 0;
}
static int ax_sig_save(int ch, int sig)
{
    ax_log("signal %d %d%c", ch, sig, ' ');
    g_ax_sig = sig;
    return 0;
}

static void fake_analog(int on)
{
    static int (*was_analog)(int);
    static unsigned (*was_caps)(int);
    if (on) {
        was_analog = g_model.chan_analog;
        was_caps = g_model.chan_caps;
    }
    g_model.chan_analog = on ? ax_analog : was_analog;
    g_model.chan_caps = on ? ax_caps : was_caps;
    g_model.coax_cmds = on ? ax_cmds : NULL;
    g_model.coax_send = on ? ax_send : NULL;
    g_model.coax_last = on ? ax_last : NULL;
    g_model.pic_get = on ? ax_pic_get : NULL;
    g_model.pic_preview = on ? ax_pic_preview : NULL;
    g_model.pic_save = on ? ax_pic_save : NULL;
    g_model.sig_get = on ? ax_sig_get : NULL;
    g_model.sig_save = on ? ax_sig_save : NULL;
    g_ax_sig = UI_SIG_AUTO;
    g_ax_log[0] = 0;
    g_ax_seq = 0;
    g_ax_last = -1;
    g_ax_saves = 0;
    for (int w = 0; w < UI_PICS; ++w) g_ax_pic[w] = g_ax_saved[w] = UI_PIC_DEFAULT;
}

/* The signal's plate beside CAM2's name: the kind the chip found while
 * on auto; each click the next kind offered, saved; after the last, auto
 * again. CAM1 (IP) has none. */
static void test_signal_plate(void)
{
    run(VG_DURATION_TOAST);
    fake_analog(1);
    run(1100);                                  /* the plates' once a second */
    lv_obj_t *p = find("AUTO", 0);
    CHECK(p && !find("AHD", 0) && !find("CVI", 0) && !find("TVI", 0) && !find("CVBS", 0),
          "CAM2's plate: AUTO, the default; none on CAM1");
    lv_obj_t *name = find("CAM2", 1);
    if (p && name) {
        lv_area_t a, b;
        lv_obj_get_coords(lv_obj_get_parent(p), &a);
        lv_obj_get_coords(name, &b);
        CHECK(a.x1 > b.x2 && a.x1 - b.x2 < 20 && a.y1 < b.y2 && a.y2 > b.y1,
              "right of the name, on its line (%d..%d past %d)", (int)a.x1, (int)a.x2, (int)b.x2);
    }
    shot("live_signal_auto");
    g_ax_log[0] = 0;
    static const char *const want[] = { "AHD", "CVI", "TVI", "CVBS", "AUTO" };
    for (int k = 0; k < 5; ++k) {
        lv_obj_t *l = find(k ? want[k - 1] : "AUTO", 0);
        if (l) click_obj(lv_obj_get_parent(l));
        run(100);
        CHECK(find(want[k], 0) != NULL, "click %d: %s on the plate", k + 1, want[k]);
        if (k == 1) shot("live_signal_cvi");
        if (k == 3) CHECK(find("not in this Mode", 1) != NULL, "CVBS in an HD Mode: kept, and said so");
    }
    CHECK(!strcmp(g_ax_log, "signal 1 2 ;signal 1 4 ;signal 1 3 ;signal 1 1 ;signal 1 0 ;"),
          "saved: AHD, CVI, TVI, CVBS, then auto again (%s)", g_ax_log);
    CHECK(g_tiles[0].w == 640, "the plate's clicks leave the view as it was");
    fake_analog(0);
    run(1100);
    CHECK(!find("AUTO", 0), "no plate without the platform's kinds");
    click_at(300, 200);                         /* CAM1 selected again, as the tests after expect */
    run(VG_DURATION_DOUBLE_CLICK + 100);
    run(VG_DURATION_TOAST);
}

/* An analog input's tile (CAM2): never "Connecting...", "No video"
 * without a camera's signal and nothing with one, whatever its encoder
 * does; its format a moment in the middle when the signal comes or the
 * format changes. An IP camera still connects. */
static void an_set(ui_ch_status_t status, int signal, const char *label, unsigned seq)
{
    g_an_set = 1;
    g_an_status = status;
    g_an_signal = signal;
    snprintf(g_an_label, sizeof g_an_label, "%s", label);
    g_an_seq = seq;
    run(300);
}

/* A visible label `text` in CAM2's tile (CAM3's error says "No video" too). */
static lv_obj_t *in_cam2(const char *text)
{
    lv_obj_t *o;
    for (int n = 0; (o = find_nth(lv_screen_active(), text, n)) != NULL; ++n) {
        int x, y;
        center_of(o, &x, &y);
        const ui_rect_t *t = &g_tiles[1];
        if (x >= t->x && x < t->x + t->w && y >= t->y && y < t->y + t->h) return o;
    }
    return NULL;
}

static void test_analog_tile(void)
{
    run(VG_DURATION_TOAST);
    CHECK(in_cam2("Connecting...") != NULL, "CAM2 an IP camera: Connecting...");
    fake_analog(1);
    an_set(UI_CH_CONNECTING, UI_SIGNAL_UNKNOWN, "", 0);
    CHECK(!in_cam2("Connecting...") && in_cam2("No video"), "analog, the capture starting, signal not known: No video");
    an_set(UI_CH_NO_VIDEO, UI_SIGNAL_NONE, "", 0);
    CHECK(!in_cam2("Connecting...") && in_cam2("No video"), "analog, no signal: No video");
    shot("live_analog_no_signal");

    /* A camera plugged in: its encoder has no frame yet, the chip says a
     * signal. Nothing but its format, a moment, in the tile's middle. */
    an_set(UI_CH_CONNECTING, UI_SIGNAL_ON, "1080P (AHD)", 7);
    lv_obj_t *f = in_cam2("1080P (AHD)");
    CHECK(f && !in_cam2("Connecting...") && !in_cam2("No video"), "analog, a signal: no state, its format shown");
    if (f) {
        int x, y;
        center_of(f, &x, &y);
        CHECK(abs(x - g_tiles[1].x - g_tiles[1].w / 2) <= 2 && abs(y - g_tiles[1].y - g_tiles[1].h / 2) <= 2,
              "the format in the middle of CAM2's tile (%d,%d)", x, y);
    }
    shot("live_analog_format");
    an_set(UI_CH_LIVE, UI_SIGNAL_ON, "1080P (AHD)", 7);
    CHECK(in_cam2("1080P (AHD)") != NULL, "live: still shown, under 3 s");
    run(3000);
    CHECK(!in_cam2("1080P (AHD)") && !in_cam2("No video"), "gone after 3 s; nothing over the picture");
    an_set(UI_CH_NO_VIDEO, UI_SIGNAL_ON, "1080P (AHD)", 7);
    CHECK(!in_cam2("No video") && !in_cam2("1080P (AHD)"), "the encoder late (no video for 5 s), a signal: nothing");

    /* Another format: named again. */
    an_set(UI_CH_LIVE, UI_SIGNAL_ON, "720P (TVI)", 8);
    CHECK(in_cam2("720P (TVI)") != NULL, "a new format: shown");
    shot("live_analog_format_change");
    an_set(UI_CH_NO_VIDEO, UI_SIGNAL_NONE, "", 8);
    CHECK(in_cam2("No video") && !in_cam2("720P (TVI)"), "unplugged: No video, the format gone at once");
    run(3000);

    /* A platform that cannot tell: the picture arriving says. */
    an_set(UI_CH_LIVE, UI_SIGNAL_UNKNOWN, "", 8);
    CHECK(!in_cam2("No video") && !in_cam2("Connecting..."), "not known, live: nothing");
    an_set(UI_CH_NO_VIDEO, UI_SIGNAL_UNKNOWN, "", 8);
    CHECK(in_cam2("No video") != NULL, "not known, no video: No video");
    g_an_set = 0;
    fake_analog(0);
    run(300);
    CHECK(in_cam2("Connecting...") != NULL, "an IP camera again: Connecting...");
    run(VG_DURATION_TOAST);
}

static void test_utc_color(void)
{
    run(VG_DURATION_TOAST);
    fake_analog(1);
    /* An IP camera's menu: neither. */
    move_to(300, 200);
    button(BTN_RIGHT);
    run(50);
    CHECK(find("PTZ", 1) && !find("UTC Control", 1) && !find("Color", 1), "CAM1 (IP): no UTC Control, no Color");
    button(BTN_RIGHT);
    run(50);

    /* CAM2's: both, right below PTZ, in that order. */
    move_to(900, 200);
    button(BTN_RIGHT);
    run(50);
    lv_obj_t *ptz = find("PTZ", 1), *utc = find("UTC Control", 1), *col = find("Color", 1), *disp = find("Display", 1);
    int yp = 0, yu = 0, yc = 0, yd = 0, x;
    if (ptz) center_of(ptz, &x, &yp);
    if (utc) center_of(utc, &x, &yu);
    if (col) center_of(col, &x, &yc);
    if (disp) center_of(disp, &x, &yd);
    CHECK(ptz && utc && col && disp && yp < yu && yu < yc && yc < yd,
          "CAM2 (analog): PTZ, UTC Control, Color, Display (%d %d %d %d)", yp, yu, yc, yd);
    shot("utc_menu");
    click_text("UTC Control");
    run(100);
    CHECK(ui_ptz_is_open() && ui_ptz_kind() == UI_PANEL_UTC && ui_ptz_channel() == 1,
          "UTC Control opened on the camera the menu was opened on");
    CHECK(g_tiles[1].w == W && g_tiles[1].h == H, "that camera full screen under the panel");
    lv_obj_t *close = find("Close", 0);
    CHECK(find("Menu", 0) && find("Set", 0) && close && lv_obj_has_state(lv_obj_get_parent(close), LV_STATE_DISABLED) &&
              icon_button(&ui_icon_ptz_iris, 0, NULL, NULL) && find("Presets", 0),
          "the menu's pad, Menu, Close greyed (no such command), the lens, the presets");
    shot("utc_panel");

    click_text("Menu");
    run(100);
    CHECK(strstr(g_ax_log, "coax 1 1;") != NULL, "Menu: the camera's menu opened (%s)", g_ax_log);
    run(300);
    CHECK(!find("Menu sent", 1), "a command that went out is not announced (the camera's picture shows it)");
    g_ax_log[0] = 0;
    kev(g_kbd[1], KEY_DOWN, 1);
    run(100);
    kev(g_kbd[1], KEY_DOWN, 2);                 /* the kernel's repeat: not another step */
    run(100);
    kev(g_kbd[1], KEY_DOWN, 0);
    run(400);
    key(KEY_RIGHT);
    click_text("Set");
    key(KEY_ENTER);                             /* the focused button: Set again */
    CHECK(!strcmp(g_ax_log, "coax 1 4;coax 1 6;coax 1 7;coax 1 7;"), "Down once, Right, Set, Enter (%s)", g_ax_log);
    g_ax_log[0] = 0;
    run(400);
    key(KEY_BACKSPACE);
    CHECK(!g_ax_log[0] && find("no Close", 1), "Backspace: Close, which this protocol has not, said (%s)", g_ax_log);
    run(400);
    key(KEY_M);
    run(400);
    key(KEY_2);
    CHECK(!strcmp(g_ax_log, "coax 1 1;coax 1 15;"), "M: Menu; 2: preset 2 (%s)", g_ax_log);
    key(KEY_ESC);
    run(100);
    CHECK(!ui_ptz_is_open() && g_tiles[0].w == 640, "Esc: closed, the 2x2 back");

    /* Color: sliders tried on the picture, Default, saved on closing. */
    run(VG_DURATION_TOAST);
    g_ax_log[0] = 0;
    move_to(900, 200);
    button(BTN_RIGHT);
    run(50);
    click_text("Color");
    run(100);
    CHECK(ui_ptz_is_open() && ui_ptz_kind() == UI_PANEL_COLOR && ui_ptz_channel() == 1, "Color opened on CAM2");
    CHECK(find("Brightness", 0) && find("Sharpness", 0) && find("V gain", 0) && find("Default", 0),
          "its sliders and Default");
    shot("color_panel");
    for (int i = 0; i < 4; ++i) key(KEY_RIGHT);    /* the focused slider: brightness */
    run(300);
    CHECK(g_ax_pic[0] > UI_PIC_DEFAULT && strstr(g_ax_log, "pic 1 0 ") && !g_ax_saves,
          "the arrows move brightness, tried on the picture, not saved yet (%s)", g_ax_log);
    int bright = g_ax_pic[0];
    key(KEY_ESC);
    run(100);
    CHECK(!ui_ptz_is_open() && g_ax_saves == 1 && g_ax_saved[0] == bright, "closed: saved (%s)", g_ax_log);
    move_to(900, 200);
    button(BTN_RIGHT);
    run(50);
    click_text("Color");
    run(100);
    click_text("Default");
    run(300);
    CHECK(g_ax_pic[0] == UI_PIC_DEFAULT, "Default: the format's own");
    button(BTN_RIGHT);                          /* the right button closes it too */
    run(100);
    CHECK(!ui_ptz_is_open() && g_ax_saves == 2 && g_ax_saved[0] == UI_PIC_DEFAULT, "and saved so");
    fake_analog(0);
    click_at(300, 200);                         /* CAM1 selected again, as the tests after expect */
    run(VG_DURATION_DOUBLE_CLICK + 100);
    run(VG_DURATION_TOAST);
}

/* Caps Lock, Num Lock, a second keyboard, and unplugging with Shift held. */
static void test_keyboard_plug(void)
{
    ui_page_t *p = ui_page_push("Test");
    lv_obj_t *ta = lv_textarea_create(p->body);
    lv_textarea_set_one_line(ta, 1);
    lv_group_add_obj(p->group, ta);
    ui_page_ready(p);
    run(50);
    key(KEY_CAPSLOCK);
    type("aB");
    key(KEY_CAPSLOCK);
    key(KEY_KP5);
    key(KEY_NUMLOCK);
    key(KEY_KP4);                               /* Num Lock off: Left */
    key(KEY_KP1);                               /* Num Lock off: End */
    key(KEY_NUMLOCK);
    key(KEY_KPPLUS);
    CHECK(!strcmp(lv_textarea_get_text(ta), "Ab5+"), "Caps Lock, keypad: '%s'", lv_textarea_get_text(ta));

    int k2[2];
    if (pipe(k2) < 0) abort();
    fcntl(k2[0], F_SETFL, O_NONBLOCK);
    input_evdev_attach_keyboard(k2[0], "second keyboard");
    kev(g_kbd[1], KEY_LEFTSHIFT, 1);            /* held on the first */
    kev(k2[1], KEY_X, 1);
    kev(k2[1], KEY_X, 0);
    run(100);
    close(g_kbd[1]);                            /* the first unplugged, Shift down */
    run(100);
    kev(k2[1], KEY_X, 1);
    kev(k2[1], KEY_X, 0);
    run(100);
    CHECK(!strcmp(lv_textarea_get_text(ta), "Ab5+Xx"), "Shift from either keyboard, gone with it: '%s'",
          lv_textarea_get_text(ta));
    CHECK(ui_keyboard_in_use(), "a keyboard is left");
    /* A burst of more keys than the reader queues: none lost. */
    size_t before = strlen(lv_textarea_get_text(ta));
    for (int i = 0; i < 40; ++i) {
        kev(k2[1], KEY_A, 1);
        kev(k2[1], KEY_A, 0);
    }
    run(3000);
    CHECK(strlen(lv_textarea_get_text(ta)) == before + 40, "40 keys at once: %zu typed",
          strlen(lv_textarea_get_text(ta)) - before);
    kev(k2[1], KEY_ESC, 1);
    kev(k2[1], KEY_ESC, 0);
    run(100);
    CHECK(!ui_page_top(), "Esc from the second keyboard");
    close(k2[1]);
    run(100);
    CHECK(!ui_keyboard_in_use(), "no keyboard: the UI is for the mouse again");
    g_kbd[1] = -1;

    /* A keyboard unplugged with a key still unread: the key goes with it. */
    int k3[2];
    if (pipe(k3) < 0) abort();
    fcntl(k3[0], F_SETFL, O_NONBLOCK);
    input_evdev_attach_keyboard(k3[0], "third keyboard");
    kev(k3[1], KEY_DOWN, 1);
    kev(k3[1], KEY_DOWN, 0);
    close(k3[1]);
    run(200);
    CHECK(!ui_keyboard_in_use(), "a key read with the unplug does not bring the keyboard UI back");
}

static int rect_is(int ch, int x, int y, int w, int h)
{
    const ui_rect_t *r = &g_tiles[ch];
    if (r->x == x && r->y == y && r->w == w && r->h == h) return 1;
    fprintf(stderr, "CAM%d at %d,%d %dx%d, not %d,%d %dx%d\n", ch + 1, r->x, r->y, r->w, r->h, x, y, w, h);
    return 0;
}

/* A platform with 16 channels: Split offers 1, 4, 8, 9, 10, 16. */
static void test_split16(void)
{
    move_to(300, 200);
    button(BTN_RIGHT);
    click_text("Split");
    CHECK(find("8 windows", 1) && find("9 windows", 1) && find("10 windows", 1) && find("16 windows", 1) &&
              !find("32 windows", 1),
          "16 channels: Split up to 16");
    shot("split_menu16");
    click_text("8 windows");
    CHECK(rect_is(0, 0, 0, 960, 540) && rect_is(1, 960, 0, 320, 180) && rect_is(3, 960, 360, 320, 180) &&
          rect_is(4, 0, 540, 320, 180) && rect_is(7, 960, 540, 320, 180) && g_tiles[8].w == 0,
          "8: one 3x3 window, three down the right, four along the bottom");
    /* The splits offered: every one up to the channels, and the smallest
     * square that has them all (its tiles past them empty). */
    {
        int was = g_model.channels;
        g_model.channels = 8;
        int o8 = ui_live_layout_offered(8) && ui_live_layout_offered(9) && !ui_live_layout_offered(16);
        g_model.channels = 32;
        int o32 = ui_live_layout_offered(32) && !ui_live_layout_offered(36) && !ui_live_layout_offered(64);
        g_model.channels = 36;
        int o36 = ui_live_layout_offered(36) && !ui_live_layout_offered(32);
        g_model.channels = 64;
        int o64 = ui_live_layout_offered(36) && ui_live_layout_offered(64) && !ui_live_layout_offered(32);
        g_model.channels = 30;
        int o30 = ui_live_layout_offered(32) && !ui_live_layout_offered(36);
        g_model.channels = 16;
        int o16 = ui_live_layout_offered(16) && !ui_live_layout_offered(25);
        g_model.channels = 2;
        int o2 = ui_live_layout_offered(4) && !ui_live_layout_offered(8) && !ui_live_layout_offered(9);
        g_model.channels = was;
        CHECK(o8 && o32 && o16 && o2, "splits: 9 for 8 channels, 32 (no 36) for 32, 16 for 16, 4 for 2 (%d %d %d %d)",
              o8, o32, o16, o2);
        CHECK(o36 && o64 && o30, "splits: 36 (no 32) for 36 and 64 channels, 32 for 30 (%d %d %d)", o36, o64, o30);
    }
    shot("split8");
    key(KEY_9);
    CHECK(rect_is(0, 0, 0, 416, 240) && rect_is(8, 848, 480, 432, 240), "9: 3x3 on 16-pixel columns");
    key(KEY_0);
    CHECK(rect_is(0, 0, 0, 320, 180) && rect_is(15, 960, 540, 320, 180), "0: 16");
    shot("split16");
    /* 10 (2+8): CAM1 and CAM2 large across the top, CAM3-CAM10 in two rows */
    move_to(300, 200);
    button(BTN_RIGHT);
    click_text("Split");
    CHECK(find("10 windows", 1), "16 channels: 10 windows (2+8) offered");
    click_text("10 windows");
    CHECK(rect_is(0, 0, 0, 640, 360) && rect_is(1, 640, 0, 640, 360) && rect_is(2, 0, 360, 320, 180) &&
              rect_is(5, 960, 360, 320, 180) && rect_is(9, 960, 540, 320, 180) && g_tiles[10].w == 0,
          "10: two large on top, two rows of four");
    shot("split10");
    key(KEY_8);
    CHECK(rect_is(0, 0, 0, 960, 540), "8: the 8-split again");
    key(KEY_PAGEDOWN);
    CHECK(rect_is(8, 0, 0, 960, 540) && g_tiles[0].w == 0, "PageDown: CAM9 in the large window");

    /* Channels opened for channel 14 (an empty tile's "+"): its row is
     * scrolled into view in the channel table. */
    ui_channels_open_at(13);
    run(100);
    lv_obj_t *n14 = find("14", 0);
    lv_obj_t *table = n14 ? lv_obj_get_parent(lv_obj_get_parent(n14)) : NULL;
    lv_area_t ra, ta;
    if (table) {
        lv_obj_get_coords(lv_obj_get_parent(n14), &ra);
        lv_obj_get_coords(table, &ta);
    }
    CHECK(find("Channel 14: check a device above", 1) && table && lv_obj_get_scroll_y(table) > 0 &&
          ra.y1 >= ta.y1 && ra.y2 <= ta.y2 + 1, "Channels for channel 14: its row scrolled into view");
    shot("channels16_target");
    button(BTN_RIGHT);
    run(100);
}

/* live.* as stored: "3x3 2". */
static const char *live_cfg(void)
{
    static char t[24];
    vigil_config_t c;
    config_get(&c);
    snprintf(t, sizeof t, "%s %d", c.live.layout, c.live.page);
    return t;
}

/* The button of Display > Views' shape `id` (a shape's four sizes each):
 * plain, with nothing in it. */
static lv_obj_t *shape_in(lv_obj_t *o, int id)
{
    if (lv_obj_check_type(o, &lv_button_class) && !lv_obj_get_child_count(o) && visible(o) &&
        (int)(intptr_t)lv_obj_get_user_data(o) == id && lv_obj_has_flag(o, LV_OBJ_FLAG_PRESS_LOCK))
        return o;
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *f = shape_in(lv_obj_get_child(o, (int32_t)i), id);
        if (f) return f;
    }
    return NULL;
}

/* Pressed at x0, y0, moved to x1, y1 and let go; `held`: a picture before. */
static void drag_to(int x0, int y0, int x1, int y1, const char *held)
{
    move_to(x0, y0);
    ev(EV_KEY, BTN_LEFT, 1);
    ev(EV_SYN, SYN_REPORT, 0);
    run(60);
    move_to((x0 + x1) / 2, (y0 + y1) / 2);
    move_to(x1, y1);
    if (held) shot(held);
    ev(EV_KEY, BTN_LEFT, 0);
    ev(EV_SYN, SYN_REPORT, 0);
    run(60);
}

static int stored_is(int i, const char *name, const char *tiles)
{
    static vigil_config_t c;
    config_get(&c);
    return i < c.n_views && !strcmp(c.views[i].name, name) && !strcmp(c.views[i].tiles, tiles);
}

/* A view of the user's own: made in Display > Views from the Split menu's
 * New view (shapes dragged in and clicked, a camera given its window),
 * saved, chosen in Split, paged; a camera enlarged and back; renamed,
 * changed and removed while it is shown. */
static void test_views(void)
{
    move_to(300, 200);
    button(BTN_RIGHT);
    click_text("Split");
    click_text("16 windows");
    click_at(100, 100);                         /* CAM1 selected: the page with it */
    ui_app_flush();
    move_to(300, 200);
    button(BTN_RIGHT);
    click_text("Split");
    click_text(LV_SYMBOL_PLUS "  New view...");
    run(100);
    lv_area_t a;
    CHECK(ui_views_canvas(&a) == 0, "New view: Display > Views, a view to fill");
    if (ui_views_canvas(&a) < 0) return;
    int u = lv_area_get_width(&a) / UI_VIEW_GRID, h = lv_area_get_height(&a) / UI_VIEW_GRID;
    lv_obj_t *b = shape_in(lv_screen_active(), 4 + 2);
    CHECK(b, "a panoramic shape");
    if (!b) return;
    int x, y;
    center_of(b, &x, &y);
    drag_to(x, y, a.x1 + 12 * u, a.y1 + 7 * h, "views_drag");
    for (int k = 0; k < 2; ++k) click_obj(shape_in(lv_screen_active(), 2));      /* 12 x 12, clicked */
    click_obj(shape_in(lv_screen_active(), 2));
    CHECK(wait_text("No room for this window", 500), "a full screen takes no more");
    /* Delete with the mouse holding a window: nothing, and it can be let go */
    move_to(a.x1 + 6 * u, a.y1 + 18 * h);
    press(1);
    run(50);
    move_to(a.x1 + 7 * u, a.y1 + 18 * h);
    run(50);
    for (int k = 0; k < 3; ++k) key(KEY_DELETE);
    press(0);
    run(100);
    click_at(a.x1 + 12 * u, a.y1 + 3 * h);
    dd_pick(nth_of(&lv_dropdown_class, 2), 3);
    /* the two under it change places: the order stays the reading one */
    drag_to(a.x1 + 6 * u, a.y1 + 18 * h, a.x1 + 18 * u, a.y1 + 18 * h, NULL);
    lv_textarea_set_text(nth_of(&lv_textarea_class, 0), "Front");
    run(100);
    shot("views_made");
    click_text(SAVE);
    CHECK(stored_is(0, "Front", "0,0,24,12,3 0,12,12,12 12,12,12,12"), "saved");
    button(BTN_RIGHT);
    run(100);
    CHECK(!ui_page_top(), "back on the live view");

    move_to(300, 200);
    button(BTN_RIGHT);
    click_text("Split");
    shot("views_split");
    click_text("Front");
    CHECK(rect_is(2, 0, 0, W, 360) && rect_is(0, 0, 360, 640, 360) && rect_is(1, 640, 360, 640, 360) && !g_tiles[3].w,
          "Front: CAM3 across the top, CAM1 and CAM2 under it");
    shot("views_live");
    key(KEY_PAGEDOWN);
    CHECK(rect_is(2, 0, 0, W, 360) && rect_is(3, 0, 360, 640, 360) && rect_is(4, 640, 360, 640, 360) && !g_tiles[0].w,
          "page 2: CAM3 stays, CAM4 and CAM5");
    for (int k = 0; k < 2; ++k) {
        click_at(200, 100);
        run(100);
        click_at(200, 100);
        run(500);
        if (!k) CHECK(rect_is(2, 0, 0, W, H), "CAM3 full screen");
    }
    CHECK(rect_is(3, 0, 360, 640, 360), "and back on the same page");
    ui_app_flush();
    static vigil_config_t c;
    config_get(&c);
    CHECK(!strcmp(c.live.view, "Front") && c.live.page == 2, "kept: %s %d", c.live.view, c.live.page);

    /* Renamed and changed in the page: the live view stays on it. */
    ui_display_open_at(UI_DISPLAY_VIEWS);
    run(100);
    ui_views_canvas(&a);
    lv_textarea_set_text(nth_of(&lv_textarea_class, 0), "Двор");
    drag_to(a.x1 + 24 * u - 3, a.y1 + 24 * h - 3, a.x1 + 16 * u, a.y1 + 24 * h - 3, NULL);
    click_text(SAVE);
    CHECK(stored_is(0, "Двор", "0,0,24,12,3 0,12,12,12 12,12,4,12"), "a corner dragged, a new name");
    button(BTN_RIGHT);
    run(100);
    config_get(&c);
    CHECK(!strcmp(c.live.view, "Двор") && rect_is(4, 640, 360, 208, 360) && rect_is(3, 0, 360, 640, 360),
          "the live view follows it (%s)", c.live.view);

    /* Removed: the split from before it. */
    ui_display_open_at(UI_DISPLAY_VIEWS);
    run(100);
    click_btn("Remove");
    run(100);
    CHECK(ui_views_canvas(&a) < 0 && find("No views yet", 1), "none left");
    shot("views_none");
    click_text(SAVE);
    button(BTN_RIGHT);
    run(300);
    config_get(&c);
    CHECK(!c.n_views && rect_is(0, 0, 0, 320, 180) && rect_is(15, 960, 540, 320, 180),
          "removed: the 16 windows again (%d views, %s %s %d, CAM1 %dx%d)", c.n_views, c.live.layout, c.live.view, c.live.page,
          g_tiles[0].w, g_tiles[0].h);
}

/* 16 channels, the layout and page kept: saved SAVE_DELAY (3 s) after the
 * last of a run of changes, in one write; at once when vigild stops; a
 * full screen by double click is not kept; live.* through the API is
 * shown at once. The file is left for test_layout_restart. */
/* The AI events beside the live view (ui_feed.c). */
static ui_ai_t  g_fai;                  /* fake_ai's, below */
static uint32_t g_fai_pic_wait;
static void     ai_settle(const char *says);
static uint64_t g_ffeed_cams;
static unsigned g_ffeed_types;
static ui_ai_event_t g_ffeed[8];        /* newest first, ages in .time (s) from g_now0 */
static int      g_ffeed_n, g_ffeed_asked;
static long long g_ffeed_from;
static unsigned g_ffeed_seen;
static char     g_ffeed_keys[32][96];
static int      g_ffeed_keys_n, g_ffeed_kept;
static int ffeed_search(uint64_t cams, unsigned types, long long from, long long to, ui_ai_event_t *out, int max)
{
    int n = 0;
    ++g_ffeed_asked;
    g_ffeed_from = from;
    g_ffeed_cams = cams;
    g_ffeed_types = types;
    for (int i = 0; i < g_ffeed_n; ++i)
        if ((!cams || cams >> (g_ffeed[i].cam - 1) & 1) && types >> g_ffeed[i].type & 1 && g_ffeed[i].time >= from && g_ffeed[i].time < to && n++ < max) out[n - 1] = g_ffeed[i];
    return n;
}
static int ffeed_picture(const char *key, int w, int h, ui_pic_t *out)
{
    int i = 0;
    while (i < g_ffeed_keys_n && strcmp(g_ffeed_keys[i], key)) ++i;
    if (i == g_ffeed_keys_n && i < 32) snprintf(g_ffeed_keys[g_ffeed_keys_n++], sizeof g_ffeed_keys[0], "%s", key);
    unsigned long long id;
    char which, k[24];
    if (sscanf(key, "img:%llu:%c", &id, &which) == 2)
        snprintf(k, sizeof k, "live:%d", which == 'p' ? 94 : (id % 10 == 1 ? 92 : 90) + (which == 't'));
    else
        snprintf(k, sizeof k, "live:9");
    int rc = ui_ai_model()->feed_picture(k, w, h, out);
    if (rc == 0) g_fai_pic_wait = g_ms;
    return rc;
}
static void ffeed_keep(const char *const *keys, int n) { (void)keys; g_ffeed_kept = n; }
static unsigned ffeed_detections(void) { return g_ffeed_seen; }
static int ffeed_key(const char *key)
{
    for (int i = 0; i < g_ffeed_keys_n; ++i)
        if (!strcmp(g_ffeed_keys[i], key)) return 1;
    return 0;
}
static void ffeed_put(int ago, int cam, int type, int recorded, unsigned long long img, const char *plate)
{
    memmove(&g_ffeed[1], &g_ffeed[0], sizeof g_ffeed - sizeof g_ffeed[0]);
    g_ffeed[0] = (ui_ai_event_t){ .time = (long long)g_now - ago, .cam = cam, .type = type, .recorded = recorded,
                                  .from_log = !recorded, .img = img, .img_pics = img ? 3 : 0 };
    snprintf(g_ffeed[0].plate, sizeof g_ffeed[0].plate, "%s", plate);
    if (g_ffeed_n < 8) ++g_ffeed_n;
}
static int feed_cfg(void)
{
    static vigil_config_t c;
    config_get(&c);
    return c.live.ai_events;
}
/* A camera's full-size JPEG made small for the web's lists
 * (rec_thumb_small): its size, its shape, its colours. */
static void test_small_picture(void)
{
    enum { BW = 2688, BH = 1520 };
    /* 4 colours, a quarter each: R G / B grey, and noise in the luma so that it is large */
    static const unsigned char q[4][3] = { { 100, 100, 200 }, { 140, 70, 60 }, { 70, 200, 110 }, { 120, 128, 128 } };
    static const int rgb[4][3] = { { 201, 58, 51 }, { 45, 211, 19 }, { 45, 58, 197 }, { 120, 120, 120 } };
    unsigned char *y = malloc((size_t)BW * BH * 3 / 2), *u = y + BW * BH, *v = u + BW * BH / 4;
    unsigned seed = 1;
    for (int r = 0; r < BH; ++r)
        for (int c = 0; c < BW; ++c) {
            int k = (r >= BH / 2) * 2 + (c >= BW / 2);
            seed = seed * 1103515245u + 12345;
            y[r * BW + c] = (unsigned char)(q[k][0] + (int)(seed >> 16 & 15) - 8);
            u[r / 2 * (BW / 2) + c / 2] = q[k][1];
            v[r / 2 * (BW / 2) + c / 2] = q[k][2];
        }
    jpeg_planes_t p = { y, u, v, BW, BH, BW, BW / 2 };
    jpeg_buf_t big = { 0 };
    CHECK(jpeg_encode(&p, 0, 0, BW, BH, 85, &big) > 100000, "a 2688x1520 JPEG");
    free(y);
    uint8_t *out = NULL;
    size_t n = 0;
    CHECK(rec_thumb_small("test-small", big.p, big.len, &out, &n) == -1, "no decoder: the picture itself");
    rec_thumb_set_dec(jpeg_dec_xrgb);
    CHECK(rec_thumb_small("test-small", big.p, 1000, &out, &n) == -1, "small already");
    CHECK(rec_thumb_small("test-small", big.p, big.len, &out, &n) == 0 && n < 60000, "made small: %zu bytes of %zu", n, big.len);
    uint32_t *px = NULL;
    int w = 0, h = 0;
    CHECK(out && jpeg_dec_xrgb(out, n, 4096, 4096, &px, &w, &h) == 0 && w <= REC_SMALL_W && h <= REC_SMALL_H && w > 460 && h > 260,
          "%dx%d", w, h);
    for (int k = 0; px && k < 4; ++k) {
        uint32_t c = px[(h / 4 + (k >> 1) * h / 2) * w + w / 4 + (k & 1) * w / 2];
        int d = abs((int)(c >> 16 & 255) - rgb[k][0]) + abs((int)(c >> 8 & 255) - rgb[k][1]) + abs((int)(c & 255) - rgb[k][2]);
        CHECK(d < 45, "quarter %d: %06x, %d off", k, (unsigned)(c & 0xffffff), d);
    }
    free(px);
    free(out);
    big.p[700] ^= 0xff;
    memset(big.p + 100, 0xff, 400);
    CHECK(rec_thumb_small("test-broken", big.p, big.len, &out, &n) == -1, "a broken one: the picture itself");
    free(big.p);
    rec_thumb_set_dec(NULL);
}

static void test_feed(void)
{
    time_t now0 = g_now;
    ui_ai_t was = g_fai;
    g_fai.search = ffeed_search;
    g_fai.feed_picture = ffeed_picture;
    g_fai.feed_keep = ffeed_keep;
    g_fai.detections = ffeed_detections;
    key(KEY_4);
    run(100);
    CHECK(rect_is(0, 0, 0, 640, 360) && !feed_cfg(), "2x2, the whole screen; no AI events at first");
    ffeed_put(7000, 1, 5, 1, 0, "");            /* a line crossed two hours ago: past the first hour asked for */
    ffeed_put(300, 1, 2, 1, 20261126000001ull, "");
    move_to(300, 200);
    button(BTN_RIGHT);
    click_text("AI Events");
    /* 1280 less the bar is a multiple of 16: 1104 for the tiles */
    CHECK(rect_is(0, 0, 0, 544, 360) && rect_is(3, 544, 360, 560, 360) && feed_cfg() == 1,
          "the tiles beside the bar, the setting kept at once");
    run(5000);
    CHECK(find("Person", 0) && find("Line crossed", 0) && ffeed_key("img:20261126000001:t"),
          "the person with the camera's picture, and past the first hour the day's");
    CHECK(!g_ffeed_cams && g_ffeed_types == UI_AI_FEED_TYPES && !(g_ffeed_types & (1u << 1)),
          "every camera, the detections, no plain motion");
    int asked = g_ffeed_asked;
    run(10000);
    CHECK(g_ffeed_asked == asked, "nothing reported, no picture awaited: nothing asked (%d)", g_ffeed_asked - asked);
    /* A plate read now, on a recorder with no disk: its picture kept in memory, by a snapshot's name. */
    char k[64];
    ffeed_put(1, 2, 12, 0, 0, "A123BC 77");
    snprintf(k, sizeof k, "ch02_20261126-143204-001_plate.jpg");
    snprintf(g_ffeed[0].snapshot, sizeof g_ffeed[0].snapshot, "%s", k);
    ++g_ffeed_seen;
    run(2600);
    CHECK(find("Plate", 0) && find("A123BC 77", 0) && find("CAM2", 0) && ffeed_key(k),
          "a plate as it is read: its text and its picture");
    CHECK(g_ffeed_from >= (long long)g_now - 120 && find("Line crossed", 0),
          "only the last minutes asked for, the older ones still there");
    /* The camera's own pictures come behind: they replace that one. */
    g_ffeed[0].img = 20261126000002ull;
    g_ffeed[0].img_pics = 3;
    ++g_ffeed_seen;
    run(6000);
    CHECK(ffeed_key("img:20261126000002:t"), "the plate's picture as the camera sent it");
    /* Recorded, no picture from the camera: the recording's, once it is written. */
    ffeed_put(0, 3, 4, 1, 0, "");
    snprintf(k, sizeof k, "rec:3:%lld:all", g_ffeed[0].time);
    ++g_ffeed_seen;
    run(2600);
    CHECK(find("Vehicle", 0) && !ffeed_key(k), "a vehicle: the recording has no picture yet");
    g_now += 13;
    run(6000);
    CHECK(ffeed_key(k) && g_ffeed_kept <= 4, "... made once it is there");
    ai_settle("A123BC 77");
    shot("ai_feed");
    button(BTN_RIGHT);
    CHECK(find(LV_SYMBOL_OK "  AI Events", 0) != NULL, "in the menu, ticked");
    shot("ai_feed_menu");
    key(KEY_ESC);
    run(100);
    /* The plate's row: its pictures larger. */
    click_text("A123BC 77");
    run(100);
    CHECK(ui_ai_viewer_open(), "a click: the pictures the camera sent, larger");
    key(KEY_ESC);
    run(100);
    CHECK(!ui_ai_viewer_open() && find("A123BC 77", 0), "closed: the live view with its events");
    /* PTZ has the whole screen, the bar comes back after it. */
    ui_live_ptz(0);
    run(200);
    CHECK(rect_is(0, 0, 0, W, H) && !find("A123BC 77", 0) && feed_cfg() == 1, "PTZ: the bar away, the setting kept");
    ui_ptz_close();
    run(3000);
    CHECK(rect_is(0, 0, 0, 544, 360) && find("A123BC 77", 0), "PTZ closed: the grid and the bar again");
    /* One camera by a double click: the bar stays, and back to the grid. */
    click_at(200, 100);
    run(100);
    click_at(200, 100);
    run(100);
    CHECK(rect_is(0, 0, 0, 1104, H), "one camera beside the bar");
    click_at(200, 100);
    run(100);
    click_at(200, 100);
    run(700);
    CHECK(rect_is(0, 0, 0, 544, 360), "and back");
    /* Off through the API, on through it, off by the bar's cross. */
    schema_errors_t e;
    memset(&e, 0, sizeof e);
    const char *j = "{\"layout\":\"2x2\",\"page\":1}";
    CHECK(config_put_json("live", j, strlen(j), &e) == CONFIG_OK, "PUT live without it: off");
    run(300);
    CHECK(rect_is(0, 0, 0, 640, 360) && !find("A123BC 77", 0), "the whole screen again");
    j = "{\"layout\":\"2x2\",\"page\":1,\"ai_events\":true}";
    CHECK(config_put_json("live", j, strlen(j), &e) == CONFIG_OK, "PUT live with it");
    run(3000);
    CHECK(rect_is(0, 0, 0, 544, 360) && find("A123BC 77", 0), "shown");
    /* A login required and nobody in: what was recorded is not for who passes by. */
    static const char must[] = "{\"login\":true}", open_[] = "{\"login\":false}";
    CHECK(config_put_json("ui", must, strlen(must), &e) == CONFIG_OK, "login on");
    ui_app_refresh();
    run(700);
    CHECK(rect_is(0, 0, 0, 640, 360) && !find("A123BC 77", 0) && !ui_feed_is_open() && feed_cfg() == 1,
          "nobody logged in: no bar, the choice kept");
    CHECK(config_put_json("ui", open_, strlen(open_), &e) == CONFIG_OK, "login off");
    ui_app_refresh();
    run(3000);
    CHECK(rect_is(0, 0, 0, 544, 360) && find("A123BC 77", 0), "allowed again: back by itself");
    /* The same again from a camera: one entry, with how many. */
    ffeed_put(20, 4, 2, 1, 0, "");
    ffeed_put(10, 4, 2, 1, 0, "");
    ffeed_put(1, 4, 2, 1, 0, "");
    ++g_ffeed_seen;
    run(2600);
    CHECK(find("Person ×3", 0) && find("Person", 0), "three people on CAM4 one entry, CAM1's its own");
    /* The title's list: what to show, at once and kept. */
    static vigil_config_t c;
    click_text("AI Events " LV_SYMBOL_DOWN);
    CHECK(find("All", 0) && find("Animal", 0), "the list of kinds");
    click_btn("Plate");
    run(3000);
    CHECK(g_ffeed_types == 1u << 12 && find("A123BC 77", 0) && !find("Person ×3", 0) && find("Plate " LV_SYMBOL_DOWN, 0),
          "plates alone, looked for alone");
    shot("ai_feed_kinds");
    click_btn("Face");
    run(3000);
    CHECK(g_ffeed_types == (1u << 12 | 1u << 3) && find("AI Events (2) " LV_SYMBOL_DOWN, 0), "and faces");
    key(KEY_ESC);
    config_get(&c);
    CHECK(!strcmp(c.live.ai_show, "face,plate") && c.live.ai_events, "kept (%s)", c.live.ai_show);
    /* Display > AI Events: which may show at all. */
    move_to(300, 200);
    button(BTN_RIGHT);
    click_text("Display");
    click_text("AI Events");
    run(100);
    shot("display_ai");
    click_btn("Animal");
    click_btn("Face");
    click_btn("4");
    dd_pick(nth_of(&lv_dropdown_class, 0), 0);
    click_text(SAVE);
    run(100);
    config_get(&c);
    CHECK(!strcmp(c.ai_feed.kinds, "human,vehicle,plate,line_crossing,intrusion,loitering") && c.ai_feed.repeat_s == 0 &&
              !strncmp(c.ai_feed.cameras, "1,2,3,5,6", 9) && c.live.ai_events && !strcmp(c.live.ai_show, "face,plate"),
          "saved: %s, %s, %d, %s", c.ai_feed.cameras, c.ai_feed.kinds, c.ai_feed.repeat_s, c.live.ai_show);
    button(BTN_RIGHT);
    run(3000);
    CHECK(g_ffeed_types == 1u << 12 && g_ffeed_cams && !(g_ffeed_cams & 8), "the bar keeps to it (%x)", g_ffeed_types);
    click_text("Plate " LV_SYMBOL_DOWN);
    CHECK(!find("Animal", 0) && find("Vehicle", 0), "its list has only what may show");
    click_btn("All");
    run(3000);
    key(KEY_ESC);
    j = "{}";
    CHECK(config_put_json("ai_feed", j, strlen(j), &e) == CONFIG_OK, "PUT ai_feed: its defaults");
    run(3000);
    CHECK(find("Person ×3", 0) && g_ffeed_types == UI_AI_FEED_TYPES, "all again");
    click_text(LV_SYMBOL_CLOSE);
    run(100);
    CHECK(rect_is(0, 0, 0, 640, 360) && !feed_cfg() && !g_ffeed_kept, "its cross: off, kept so, the pictures let go");
    g_now = now0;
    g_fai = was;

    /* The pictures' store: a slot let go of is taken again. */
    const ui_ai_t *real = ui_ai_model();
    ui_pic_t p;
    char key[24];
    int got = 0;
    for (int i = 0; i < 100; ++i) {
        const char *keys[] = { key };
        snprintf(key, sizeof key, "now:9:%d", i);
        int rc = 0;
        for (int t = 0; t < 500 && (rc = real->feed_picture(key, 64, 36, &p)) == 0; ++t) usleep(2000);
        got += rc == 1;
        real->feed_keep(keys, 1);
        if (rc == 1) CHECK(real->feed_picture(key, 64, 36, &p) == 1, "the one kept is there");
    }
    CHECK(got == 100, "a hundred pictures one after another, of a store of 32 (%d)", got);
    real->feed_keep(NULL, 0);
}

static void test_layout_kept(void)
{
    ui_app_flush();                             /* whatever test_split16 left */
    unsigned gen = config_generation();
    char before[24];
    snprintf(before, sizeof before, "%s", live_cfg());
    key(KEY_9);
    if (g_tiles[0].w) key(KEY_PAGEDOWN);        /* to page 2, CAM10..CAM16 */
    run(1000);
    CHECK(rect_is(9, 0, 0, 416, 240) && g_tiles[0].w == 0, "3x3, page 2");
    key(KEY_PAGEDOWN);                          /* a run of flips: page 1, page 2 */
    run(1000);
    key(KEY_PAGEDOWN);
    run(2000);
    CHECK(!strcmp(live_cfg(), before) && config_generation() == gen,
          "2 s after the last flip: not saved yet (%s)", live_cfg());
    run(1200);
    CHECK(!strcmp(live_cfg(), "3x3 2") && config_generation() == gen + 1, "3 s after: 3x3 page 2, one write (%s, %u)",
          live_cfg(), config_generation() - gen);

    /* Full screen by double click: not kept, while it lasts or after. */
    click_at(200, 100);                         /* CAM10 */
    run(100);
    click_at(200, 100);
    run(50);
    CHECK(g_tiles[9].w == W && g_tiles[10].w == 0, "CAM10 full screen");
    run(4000);
    ui_app_flush();
    CHECK(!strcmp(live_cfg(), "3x3 2") && config_generation() == gen + 1, "full screen not saved (%s)", live_cfg());

    /* Set through the API: shown at once (out of full screen). */
    schema_errors_t e;
    memset(&e, 0, sizeof e);
    const char *j = "{\"layout\":\"4x4\",\"page\":1}";
    CHECK(config_put_json("live", j, strlen(j), &e) == CONFIG_OK, "PUT live 4x4");
    run(300);
    CHECK(rect_is(0, 0, 0, 320, 180) && rect_is(15, 960, 540, 320, 180), "the API's 4x4 shown");
    j = "{\"layout\":\"8x8\",\"page\":9}";
    CHECK(config_put_json("live", j, strlen(j), &e) == CONFIG_OK, "PUT live 8x8 page 9");
    run(300);
    CHECK(rect_is(0, 0, 0, 320, 180) && !strcmp(live_cfg(), "8x8 9"), "8x8 on 16 channels: 4x4, its one page");
    j = "{\"layout\":\"3x3\",\"page\":0}";
    CHECK(config_put_json("live", j, strlen(j), &e) == CONFIG_EINVAL, "PUT live page 0 ...");
    j = "{\"layout\":\"7x7\"}";
    CHECK(config_put_json("live", j, strlen(j), &e) == CONFIG_EINVAL, "... and 7x7 are refused");
    run(300);
    CHECK(!strcmp(live_cfg(), "8x8 9") && rect_is(0, 0, 0, 320, 180), "nothing changed");

    /* A change, then the stop before the delay: saved by the flush
     * (frontend_run's, the Exit menu's). */
    key(KEY_9);
    run(100);
    if (g_tiles[0].w) key(KEY_PAGEDOWN);
    run(100);
    CHECK(!strcmp(live_cfg(), "8x8 9"), "not saved yet");
    ui_app_flush();
    CHECK(!strcmp(live_cfg(), "3x3 2"), "flushed: %s", live_cfg());

    /* Left full screen: the restart shows the grid. */
    click_at(200, 100);
    run(100);
    click_at(200, 100);
    run(50);
    ui_app_flush();
    CHECK(g_tiles[9].w == W && !strcmp(live_cfg(), "3x3 2"), "stopped in full screen: 3x3 page 2 kept");
}

/* A restart on that file: the same layout and page. */
static void test_layout_restart(void)
{
    CHECK(rect_is(9, 0, 0, 416, 240) && rect_is(15, 0, 480, 416, 240) && g_tiles[0].w == 0 && g_tiles[8].w == 0,
          "restarted: 3x3, page 2 (CAM10..CAM16)");
    lv_obj_t *nav_page = find("2 / 2", 0);
    CHECK(nav_page != NULL, "the navigation bar says page 2 / 2");
    shot("layout_restart");
}

/* 64 channels: 36 (6x6) and 64 (8x8) too; 32 is a smaller board's 6x6. */
static void test_split64(void)
{
    move_to(300, 200);
    button(BTN_RIGHT);
    click_text("Split");
    CHECK(find("36 windows", 1) && find("64 windows", 1) && !find("32 windows", 1),
          "64 channels: 36 and 64, not 32");
    shot("split_menu64");
    click_text("36 windows");
    CHECK(rect_is(0, 0, 0, 208, 120) && rect_is(35, 1056, 600, 224, 120), "36: 6x6");
    shot("split36");
    /* A saved 8x4 (32 windows, from a board of up to 32 channels) is this
     * board's 6x6 of 36, not 25 windows: CAM26-CAM36 stay on page 1. */
    {
        schema_errors_t e;
        memset(&e, 0, sizeof e);
        const char *j = "{\"layout\":\"4x4\",\"page\":1}";
        config_put_json("live", j, strlen(j), &e);
        run(300);
        j = "{\"layout\":\"8x4\",\"page\":1}";
        CHECK(config_put_json("live", j, strlen(j), &e) == CONFIG_OK, "PUT live 8x4");
        run(300);
        CHECK(rect_is(0, 0, 0, 208, 120) && rect_is(35, 1056, 600, 224, 120) && g_tiles[36].w == 0,
              "8x4 on 64 channels: the 6x6 of 36");
    }
    button(BTN_RIGHT);
    click_text("Split");
    click_text("64 windows");
    CHECK(rect_is(0, 0, 0, 160, 90) && rect_is(63, 1120, 630, 160, 90), "64: 8x8");
    shot("split64");
    /* A tile 160 px wide, with snapshots too: the toolbar keeps to the
     * icons' line beside them, the name hidden meanwhile (no room for
     * it to be read). */
    g_model.snapshot = fake_snapshot;
    g_model.snapshot_result = fake_snapshot_result;
    move_to(80, 40);
    run(200);
    CHECK(toolbar_on_icons_line(first_tile(), 0, NULL) && icon_btn(&ui_icon_tb_snapshot) &&
              icon_btn(&ui_icon_tb_quick) && !find("Gate", 0),
          "64: CAM1's toolbar on its icons' line, the name hidden");
    shot("tile_toolbar64");
    move_to(240, 40);
    run(200);
    CHECK(find("Gate", 0) && !icon_btn_in(first_tile(), &ui_icon_tb_snapshot), "the pointer gone: the name back");
}

/* The UI with `channels` channels, a configuration `json`, a mouse and a
 * keyboard (in a fresh process). Returns 0 when set up. */
static int setup(int channels, const char *json, char *path, size_t cap)
{
    g_channels = channels;
    snprintf(path, cap, "%s/vigil-%d.json", g_out, channels);
    if (json) {                                 /* else the one a run before left */
        unlink(path);
        FILE *f = fopen(path, "w");
        if (!f) return -1;
        fputs(json, f);
        fclose(f);
    }
    CHECK(config_init(path) == 0, "config");
    if (g_scale_opt) {
        char js[48];
        snprintf(js, sizeof js, "{\"ui_scale\":%d}", g_scale_opt);
        schema_errors_t e;
        memset(&e, 0, sizeof e);
        CHECK(config_put_json("display", js, strlen(js), &e) == CONFIG_OK, "ui_scale %d", g_scale_opt);
    }
    if (g_fmt_opt || (g_lang_opt && !g_pseudo)) {
        char js[96], d[16] = "YYYY-MM-DD", t[8] = "24h";
        if (g_fmt_opt) sscanf(g_fmt_opt, "%15[^,],%7s", d, t);
        snprintf(js, sizeof js, "{\"language\":\"%s\",\"date_format\":\"%s\",\"time_format\":\"%s\"}",
                 g_lang_opt && !g_pseudo ? g_lang_opt : "en", d, t);
        schema_errors_t e;
        memset(&e, 0, sizeof e);
        CHECK(config_put_json("ui", js, strlen(js), &e) == CONFIG_OK, "language and formats %s", js);
    }
    lv_init();
    lv_tick_set_cb(fake_ms);
    lv_display_t *disp = lv_display_create(W, H);
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_XRGB8888);
    lv_display_set_buffers(disp, g_fb, NULL, sizeof g_fb, LV_DISPLAY_RENDER_MODE_DIRECT);
    lv_display_set_flush_cb(disp, flush_cb);
    if (ui_bridge_init(&g_model) < 0) return -1;
    g_model.channels = channels;
    g_model.chan_status = g_shots ? shots_status : fake_status;
    g_model.show_tiles = fake_tiles;
    g_model.now = fake_now;
    g_model.system_info = fake_info;
    g_model.status = fake_stat;
    if (!g_live) fake_discovery(&g_model);
    fake_mgmt(&g_model);
    fake_ptz(&g_model);
    fake_ai(&g_model);
    fake_camset(&g_model);
    g_model.zero_status = fake_zero_status;
    ui_app_create(&g_model);
    if (pipe(g_mouse) < 0 || pipe(g_kbd) < 0) return -1;
    fcntl(g_mouse[0], F_SETFL, O_NONBLOCK);
    fcntl(g_kbd[0], F_SETFL, O_NONBLOCK);
    static const input_hooks_t hooks = { ui_app_back, ui_app_key, ui_app_keyboards, ui_app_wheel, ui_app_key_up };
    ui_app_set_pointer(input_evdev_create(disp, &hooks, 0));
    ui_app_set_keypad(input_evdev_keypad());
    input_evdev_attach(g_mouse[0], "test mouse", 0, 0, 0, 0, 0);
    input_evdev_attach_keyboard(g_kbd[0], "test keyboard");
    run(300);
    return 0;
}

/* The UI on a platform with `channels` channels (a fresh process);
 * `restart`: on the file the run before left (16 channels). */
static int run_split(int channels, int restart)
{
    char path[512];
    if (setup(channels,
              restart ? NULL : "{\"version\":1,\"cameras\":[{\"url\":\"rtsp://192.168.1.10/s\",\"name\":\"Gate\"}]}",
              path, sizeof path) < 0)
        return 1;
    if (restart) test_layout_restart();
    else if (channels == 16) test_split16(), test_views(), test_small_picture(), test_feed(), test_layout_kept();
    else test_split64();
    input_evdev_delete();
    if (restart || channels != 16) unlink(path);
    printf("%d channels: %d checks, %d failed\n", channels, g_checks, g_fail);
    fflush(NULL);
    return g_fail ? 1 : 0;
}

/* ---- every screen, for people (test_ui --shots DIR, scripts/screenshots.sh) ----------- */

static const char k_shots_json[] =
    "{\"version\":1,\"cameras\":["
    "{\"url\":\"rtsp://admin:secret@192.168.1.10/stream1\",\"name\":\"Front gate\"},"
    "{\"url\":\"rtsp://192.168.1.11/stream1\",\"name\":\"Yard\"},"
    "{\"url\":\"netip://admin:@192.168.1.12/?ch=0&stream=main\",\"name\":\"Garage\"},"
    "{\"url\":\"rtsp://192.168.1.13/live\",\"name\":\"Back door\"}],"
    "\"record\":{\"path\":\"/mnt/disk/rec\",\"segment\":300,\"keep\":48}}";

static void shots_status(int idx, ui_chan_t *st)
{
    static const char *const names[] = { "Front gate", "Yard", "Garage", "Back door", "Parking", "Lobby",
                                         "Office", "Warehouse", "Loading bay", "Roof", "Side street",
                                         "Reception", "Stairs", "Corridor", "Server room", "Fence" };
    *st = (ui_chan_t){ .configured = 1, .status = UI_CH_LIVE, .live = 1, .codec = "H.264", .width = 1920,
                       .height = 1080, .fps = 25, .view = "main" };
    snprintf(st->name, sizeof st->name, "%s", names[idx % 16]);
    st->recording = idx % 3 != 2;
    snprintf(st->rec_state, sizeof st->rec_state, "%s", st->recording ? "recording" : "waiting for disk");
    if (g_channels > 4) snprintf(st->view, sizeof st->view, "sub"), st->width = 704, st->height = 576;
    static const ui_ch_status_t k_state[16] = { [2] = UI_CH_CONNECTING, [3] = UI_CH_AUTH, [4] = UI_CH_OFFLINE,
                                                [5] = UI_CH_CODEC, [7] = UI_CH_DISABLED, [8] = UI_CH_NO_VIDEO,
                                                [10] = UI_CH_ERROR, [14] = UI_CH_EMPTY, [15] = UI_CH_EMPTY };
    ui_ch_status_t k = idx < 16 ? k_state[idx] : UI_CH_LIVE;
    if (g_channels == 4 && idx == 3) k = UI_CH_EMPTY;               /* a "+" among four */
    if (k != UI_CH_LIVE && (k || idx >= 14 || (g_channels == 4 && idx == 3))) {
        st->status = k;
        st->live = 0;
        st->codec[0] = st->view[0] = 0;
        st->recording = 0;
        st->rec_state[0] = 0;
        if (k == UI_CH_EMPTY) st->configured = 0, st->name[0] = 0;
        if (k == UI_CH_ERROR) snprintf(st->state, sizeof st->state, "DESCRIBE: 404");
    }
    if (idx == 9) st->no_decoder = 1;
    if (idx == 0) st->events = UI_EV_MOTION, snprintf(st->codec, sizeof st->codec, "H.265");
    if (idx == 1) st->events = UI_EV_HUMAN | UI_EV_VEHICLE;
    if (idx == 6) st->events = UI_EV_FACE | UI_EV_MOTION;
}

static void quiet(void) { run(VG_DURATION_TOAST + 100); }

/* Display, its five parts and the resolution question (the page open). */
static void shots_display(void)
{
    shot("display-output");
    lv_dropdown_open(nth_of(&lv_dropdown_class, 0));
    shot("display-output-list");
    lv_dropdown_close(nth_of(&lv_dropdown_class, 0));
    dd_pick(nth_of(&lv_dropdown_class, 0), 1);
    click_text(SAVE);
    run(2000);
    shot("display-keep");
    click_text(LV_SYMBOL_REFRESH "  Undo");
    quiet();
    click_text("OSD");
    shot("display-osd");
    lv_obj_t *names = find("Camera names", 0);
    lv_obj_t *pane = names ? lv_obj_get_parent(names) : NULL;
    if (pane) {
        lv_obj_scroll_to_y(pane, lv_obj_get_y(names), LV_ANIM_OFF);
        run(50);
        shot("display-osd-names-icons");
        lv_obj_scroll_to_y(pane, LV_COORD_MAX, LV_ANIM_OFF);
        run(50);
        shot("display-osd-video-tiles");
    }
    lv_obj_t *aspect = nth_of(&lv_dropdown_class, 10);
    if (aspect) {
        lv_dropdown_open(aspect);
        shot("display-osd-video-list");
        lv_dropdown_close(aspect);
    }
    click_text("Views");
    shot("display-views-none");
    click_btn("Add");
    run(100);
    dd_pick(nth_of(&lv_dropdown_class, 1), 3);
    shot("display-views");
    click_btn("Remove");
    run(100);
    click_text("Output");
}

/* The live view's text and icons over a picture, as display.* places
 * and dresses them (the live view shown, 2x2). */
static void shots_osd(void)
{
    static const struct { const char *name, *json; } k[] = {
        { "osd-default", "{}" },
        { "osd-clock-top-left-box", "{\"clock_position\":\"top-left\",\"clock_background\":\"box\"}" },
        { "osd-clock-top-center-xl", "{\"clock_position\":\"top-center\",\"clock_size\":\"xlarge\","
                                     "\"name_position\":\"top-right\"}" },
        { "osd-clock-bottom-center-none", "{\"clock_position\":\"bottom-center\",\"clock_size\":\"large\","
                                          "\"clock_background\":\"none\",\"name_background\":\"none\","
                                          "\"icons_background\":\"none\"}" },
        { "osd-all-top-left", "{\"clock_position\":\"top-left\",\"name_position\":\"top-left\","
                              "\"icons_position\":\"top-left\",\"name_size\":\"large\"}" },
        { "osd-boxes", "{\"clock_background\":\"box\",\"name_background\":\"box\",\"icons_background\":\"box\"}" },
        { "osd-names-off-clock-bottom-left", "{\"clock_position\":\"bottom-left\",\"name_position\":\"off\"}" },
    };
    g_video_all = 1;
    for (size_t i = 0; i < sizeof k / sizeof k[0]; ++i) {
        put_display(k[i].json);
        lv_obj_invalidate(lv_screen_active());
        shot(k[i].name);
    }
    /* The clock with narrow and wide digits: it stays where it is. */
    static const char *const bgs[] = { "outline", "none", "box" };
    static const struct { time_t t; const char *name; } times[] = { { 1321009871, "111111" },
                                                                    { 3744565138, "205858" } };
    for (size_t b = 0; b < sizeof bgs / sizeof bgs[0]; ++b)
        for (size_t i = 0; i < sizeof times / sizeof times[0]; ++i) {
            char json[128], name[64];
            snprintf(json, sizeof json, "{\"clock_size\":\"xlarge\",\"clock_background\":\"%s\"}", bgs[b]);
            put_display(json);
            g_now = times[i].t;
            ui_app_refresh();
            run(50);
            lv_obj_invalidate(lv_screen_active());
            snprintf(name, sizeof name, "osd-clock-digits-%s-%s", bgs[b], times[i].name);
            shot(name);
        }
    g_now = 1795703525;
    ui_app_refresh();
    put_display("{}");
    lv_obj_invalidate(lv_screen_active());
    g_video_all = 0;
}

/* The PTZ panel (screens for people; test_ptz checks it). */
static void shots_ptz(void)
{
    ui_popup_close();
    fptz_reset();
    move_to(300, 200);
    button(BTN_RIGHT);
    click_text("PTZ");
    move_to(700, 500);
    run(300);
    shot("ptz-panel");
    move_to(150, 100);
    press(1);
    run(400);
    shot("ptz-moving");
    press(0);
    run(100);
    int x, y;
    icon_button(&ui_icon_ptz_plus, 3, &x, &y);
    click_at(x, y);
    int seen = 0;
    lv_obj_t *ta = find_textarea(lv_layer_top(), 0, &seen);
    if (ta) lv_textarea_set_text(ta, "Porch");
    shot("ptz-new-preset");
    button(BTN_RIGHT);                          /* the dialog closed */
    icon_button(&ui_icon_ptz_delete, 1, &x, &y);
    click_at(x, y);
    shot("ptz-delete-preset");
    button(BTN_RIGHT);
    run(100);
    g_fptz.caps = UI_PTZ_CAP_ZOOM | UI_PTZ_CAP_FOCUS | UI_PTZ_CAP_FOCUS_AUTO;
    ++g_fptz.gen;
    run(300);
    shot("ptz-lens-only");
    g_fptz.state = UI_PTZ_NONE;
    snprintf(g_fptz.error, sizeof g_fptz.error, "the camera has no PTZ (Ret 607)");
    ++g_fptz.gen;
    run(300);
    shot("ptz-none");
    button(BTN_RIGHT);                          /* PTZ closed */
    run(100);
    fptz_reset();
    move_to(300, 200);
    button(BTN_RIGHT);
    click_text("Split");
}

/* A camera's detection drawn on its picture (its camera settings); AI:
 * the events, the plates, the heatmap, the counts. */
static void shots_ai(void)
{
    ui_camset_open(0, UI_CAMSET_DETECTION);
    wait_text("Detects", 3000);
    for (int t = 0; t < 30; ++t) {
        run(50);
        struct timespec ts = { 0, 20 * 1000000L };
        nanosleep(&ts, NULL);
    }
    shot("camset-detection");
    click_btn("Lines");
    shot("camset-detection-lines");
    button(BTN_RIGHT);
    if (ui_popup_is_open()) click_text("Discard");
    run(100);
    click_text("AI");
    run(100);
    click_btn(TR(S_SEARCH));
    for (int t = 0; t < 40; ++t) {
        run(50);
        struct timespec ts = { 0, 20 * 1000000L };
        nanosleep(&ts, NULL);
    }
    shot("ai-search");
    /* The person's pictures, larger (the first row's thumbnail). */
    lv_obj_t *pthumb = NULL;
    for (lv_obj_t *o = find("14:31:05", 1); o && !pthumb; o = lv_obj_get_parent(o))
        pthumb = lv_obj_get_child_count(o) && lv_obj_check_type(o, &lv_button_class) ? first_of(o, &lv_image_class) : NULL;
    if (pthumb) click_obj(lv_obj_get_parent(pthumb));
    for (int t = 0; t < 30; ++t) {
        run(50);
        struct timespec ts = { 0, 20 * 1000000L };
        nanosleep(&ts, NULL);
    }
    CHECK(ui_ai_viewer_open(), "Event search: the person's pictures, larger");
    shot("ai-view-person");
    button(BTN_RIGHT);
    nav_to("Licence plates");
    CHECK(find("Type a plate or part of it", 1), "Licence plates: says what to do");
    shot("ai-plates");
    click_btn(TR(S_SEARCH));
    run(100);
    CHECK(find("6 plates", 1) && find("\xd0\x90" "123" "\xd0\x92\xd0\xa1" " 77", 1) && (g_scale_opt == 100 || find("\xd0\xa2" "321" "\xd0\xa3\xd0\xa5" " 777", 1)),
          "Licence plates: every plate of today (at 100 %% five a page), Cyrillic as written");
    for (int t = 0; t < 40; ++t) {
        run(50);
        struct timespec ts = { 0, 20 * 1000000L };
        nanosleep(&ts, NULL);
    }
    shot("ai-plates-all");
    lv_obj_t *cthumb = NULL;
    for (lv_obj_t *o = find("\xd0\x90" "123" "\xd0\x92\xd0\xa1" " 77", 1); o && !cthumb; o = lv_obj_get_parent(o))
        cthumb = lv_obj_get_child_count(o) && lv_obj_check_type(o, &lv_button_class) ? first_of(o, &lv_image_class) : NULL;
    if (cthumb) click_obj(lv_obj_get_parent(cthumb));
    for (int t = 0; t < 30; ++t) {
        run(50);
        struct timespec ts = { 0, 20 * 1000000L };
        nanosleep(&ts, NULL);
    }
    CHECK(ui_ai_viewer_open(), "Licence plates: the car and its plate, larger");
    shot("ai-view-plate");
    button(BTN_RIGHT);
    /* Typed on a Latin keyboard, it finds the Cyrillic plate too. */
    lv_textarea_set_text(textarea(0), "a123");
    click_btn(TR(S_SEARCH));
    run(100);
    CHECK(find("2 plates", 1) && find("\xd0\x90" "123" "\xd0\x92\xd0\xa1" " 77", 1) && find("A123BC 750", 1) && !find("\xd0\x9a" "777" "\xd0\x9e\xd0\x9e" " 99", 1),
          "Licence plates: a123 finds the Cyrillic and the Latin plate");
    for (int t = 0; t < 40; ++t) {
        run(50);
        struct timespec ts = { 0, 20 * 1000000L };
        nanosleep(&ts, NULL);
    }
    shot("ai-plates-match");
    lv_textarea_set_text(textarea(0), "x999");
    click_btn(TR(S_SEARCH));
    run(100);
    CHECK(find("0 plates", 1) && find("No such plate in that time.", 1), "Licence plates: none found, said");
    shot("ai-plates-none");
    lv_textarea_set_text(textarea(0), "");
    nav_to("Heatmap");
    for (int t = 0; t < 30; ++t) {
        run(50);
        struct timespec ts = { 0, 20 * 1000000L };
        nanosleep(&ts, NULL);
    }
    shot("ai-heatmap");
    nav_to("Activity");
    shot("ai-activity");
    button(BTN_RIGHT);
}

/* Digital zoom over the made-up pictures: a grid tile, an area drawn and
 * zoomed to in single view, panned; back to 2x2 at 1x. */
static void shots_zoom(void)
{
    move_to(W / 2, H / 2);
    run(VG_DURATION_NAVBAR_HIDE + 300);
    move_to(200, 150);
    wheel(3);
    shot("zoom-grid-2x");
    wheel(4);
    shot("zoom-grid-5x");
    click_obj(lv_obj_get_parent(find("5.0x", 0)));
    run(VG_DURATION_DOUBLE_CLICK + 100);
    click_at(300, 200);
    run(100);
    click_at(300, 200);                         /* CAM1 full screen */
    run(VG_DURATION_DOUBLE_CLICK + 100);
    move_to(W / 2, H / 2);
    run(VG_DURATION_NAVBAR_HIDE + 300);
    drag(560, 300, 820, 420);
    shot("zoom-select");
    click_at(690, 360);
    shot("zoom-area");
    drag(690, 360, 500, 300);
    shot("zoom-area-panned");
    move_to(1100, 600);
    wheel(-30);
    shot("zoom-back-1x");
    run(VG_DURATION_DOUBLE_CLICK + 100);
    click_at(640, 300);
    run(100);
    click_at(640, 300);
    run(VG_DURATION_DOUBLE_CLICK + 100);
}

static int shots_4(void)
{
    char path[512];
    if (setup(4, k_shots_json, path, sizeof path) < 0) return 1;
    shot("live-2x2");
    shots_osd();
    move_to(300, 200);
    button(BTN_RIGHT);
    shot("context-menu");
    click_text("Split");
    shot("context-split");
    shots_ptz();
    click_text("1 window");
    shot("live-1x1");
    move_to(W - 20, H / 2);                     /* one camera a page: the page arrows */
    run(150);
    shot("live-page-arrow-next");
    move_to(20, H / 2);
    run(150);
    shot("live-page-arrow-prev");
    move_to(W / 2, H - 1);
    run(300);
    shot("live-navbar");
    /* The bell: what came unasked, counted; its list (the model here is
     * the real bridge's: noted as the live view would). */
    ui_note(UI_NOTE_WARN, "CAM4", NULL, "offline");
    ui_note(UI_NOTE_WARN, "CAM2", NULL, "REC failed");
    ui_note(UI_NOTE_BAD, "CAM3", NULL, "no decoder");
    ui_note(UI_NOTE_INFO, "CAM2", NULL, "A123BC 77");
    run(300);
    shot("live-navbar-bell");
    move_to(W / 2, H / 2);
    run(VG_DURATION_NAVBAR_HIDE + 300);
    shot("live-bell");
    move_to(W / 2, H - 1);
    run(300);
    click_text("Main menu");
    shot("menu-bell");
    click_obj(bell_find(lv_screen_active(), 0, VG_SIZE_PAGE_HEADER));
    run(300);
    shot("alarm-notifications");
    while (ui_page_top()) button(BTN_RIGHT);
    ui_notes_clear();
    move_to(300, 200);
    button(BTN_RIGHT);
    click_text("Split");
    click_text("4 windows");
    move_to(W / 2, H / 2);
    run(VG_DURATION_NAVBAR_HIDE + 300);
    click_at(300, 200);
    run(100);
    click_at(300, 200);                         /* double click: the camera full screen */
    shot("live-overlays");
    click_at(640, 300);
    run(100);
    click_at(640, 300);
    shots_zoom();
    move_to(W / 2, H - 1);
    run(300);
    click_text("Main menu");
    shot("menu-p1");
    click_text("CAMERA");
    shot("cameras");
    int x, y;
    /* The channel table: every channel checked from its header; a
     * camera's link (Diag), by ICMP and by TCP. */
    click_obj(chan_all());
    shot("channels-check-all");
    click_obj(chan_all());
    click_chan_icon(0, CH_DIAG, 0);
    run(45000);
    shot("channels-diag");
    button(BTN_RIGHT);
    g_fd_tcp = 1;
    click_chan_icon(1, CH_DIAG, 0);
    run(8000);
    shot("channels-diag-tcp");
    button(BTN_RIGHT);
    g_fd_tcp = 0;
    run(100);
    shots_camset();
    /* The search pane: a search running, its results, the dialogs. */
    g_dj_hold = 1;
    click_text(LV_SYMBOL_REFRESH "  Search");
    run(300);
    shot("channels-searching");
    fake_job_end();
    g_dj_hold = 0;
    run(300);
    shot("channels-search-results");
    /* A device's picture before it is added (Preview), and one that
     * refuses the password. */
    lv_obj_t *o = preview_btn("192.168.1.108");
    if (o) click_obj(o);
    run(1500);
    shot("channels-preview");
    if (ui_popup_is_open()) button(BTN_RIGHT);
    o = preview_btn("192.168.1.22");
    if (o) click_obj(o);
    run(500);
    shot("channels-preview-refused");
    if (ui_popup_is_open()) button(BTN_RIGHT);
    run(100);
    lv_obj_scroll_to_y(lv_obj_get_parent(lv_obj_get_parent(find("192.168.1.108", 0))), 0, LV_ANIM_OFF);
    o = find("192.168.1.108", 0);
    if (o) {
        center_of(o, &x, &y);
        click_at(x, y);
        run(100);
    }
    shot("channels-device-checked");
    o = find_nth(lv_screen_active(), LV_SYMBOL_PLUS "  Add to...", 2);
    if (o) {
        center_of(o, &x, &y);
        click_at(x, y);
        run(100);
    }
    shot("channels-add-to-menu");
    button(BTN_RIGHT);
    click_text("Change IP...");
    if (textarea(0)) lv_textarea_set_text(textarea(0), "192.168.0.31");
    if (textarea(4)) lv_textarea_set_text(textarea(4), "secret");
    shot("channels-change-ip");
    click_text(LV_SYMBOL_OK "  Change");
    run(400);
    shot("channels-change-ip-done");
    button(BTN_RIGHT);
    run(100);
    click_text("Select all");
    run(100);
    click_text("Mass change...");
    if (textarea(0)) lv_textarea_set_text(textarea(0), "192.168.0.20");
    shot("channels-mass-change");
    click_text(LV_SYMBOL_EYE_OPEN "  Preview");
    run(400);
    shot("channels-mass-preview");
    click_text(LV_SYMBOL_OK "  Apply");
    run(400);
    shot("channels-mass-applied");
    button(BTN_RIGHT);
    run(100);
    click_text("Select none");
    run(100);
    click_text("Auto add all");
    shot("channels-autoadd");
    click_text(LV_SYMBOL_OK "  Add all");
    run(400);
    shot("channels-autoadd-result");
    button(BTN_RIGHT);
    run(100);
    click_text("Search settings");
    shot("channels-search-settings");
    button(BTN_RIGHT);
    run(VG_DURATION_TOAST + 100);
    click_chan_icon(0, CH_OP, OP_EDIT);
    shot("camera-edit");                        /* Manual add's window, filled in */
    lv_obj_t *url = textarea(0);
    if (url) {
        center_of(url, &x, &y);
        click_at(x, y);
    }
    shot("osk-letters");
    lv_obj_t *kb = osk();
    if (kb) {
        osk_key(kb, LV_SYMBOL_UP);
        shot("osk-shifted");
        osk_key(kb, "#+=");
        shot("osk-symbols");
        osk_key(kb, "abc");
    }
    button(BTN_RIGHT);                          /* the on-screen keyboard */
    button(BTN_RIGHT);
    open_form("record");
    shot("record");
    lv_obj_t *p = textarea(0);
    if (p) lv_textarea_set_text(p, "rec");
    click_text(SAVE);
    shot("validation-error");
    button(BTN_RIGHT);
    shot("confirm-discard");
    click_text("Discard");
    quiet();
    click_text("NETWORK");
    shot("network");
    button(BTN_RIGHT);
    click_text("DISPLAY");
    shot("display");
    shots_display();
    button(BTN_RIGHT);
    quiet();
    shots_network();
    quiet();
    shots_storage();
    quiet();
    shots_system();
    quiet();
    shots_account();
    quiet();
    shots_ai();
    quiet();
    click_text("OPERATION");
    run(100);
    shot("operation-status");
    g_fstat_ifs = 3;
    run(UI_STAT_MS + 200);
    shot("operation-status-ifs");
    g_fstat_ifs = 1;
    click_text("Bitrate");
    shot("operation-bitrate");
    click_text("Channel info");
    shot("channel-info");
    button(BTN_RIGHT);
    upgrade_walk("operation-upgrade");
    click_text("Maintenance");
    run(1100);
    shot("operation-maintenance");
    click_text("Export");
    shot("config-export");
    click_text("Import");
    lv_textarea_set_text(textarea(0), "export-pw");
    click_btn("Check");
    run(600);
    shot("config-import");
    click_text("Factory reset");
    shot("config-reset");
    shots_logs();                               /* its Back closes Operation */
    button(BTN_RIGHT);

    /* A text field low on the screen: the keyboard above it. */
    ui_page_t *tp = ui_page_push("A field low on the screen");
    lv_obj_t *low = lv_textarea_create(tp->scr);
    lv_textarea_set_one_line(low, 1);
    lv_textarea_set_text(low, "rtsp://admin:***@192.168.1.10/stream1");
    lv_obj_set_width(low, 520);
    lv_obj_set_pos(low, 700, H - 70);
    lv_obj_t *kb2 = ui_osk_create(tp->scr);
    ui_osk_show(kb2, low, 0);
    shot("osk-above");
    button(BTN_RIGHT);

    /* An empty channel's "+": Channels, that channel's row marked. */
    lv_obj_t *t4 = tile("CAM 4");
    for (uint32_t i = 0; t4 && i < lv_obj_get_child_count(t4); ++i) {
        lv_obj_t *o = lv_obj_get_child(t4, (int32_t)i);
        if (lv_obj_check_type(o, &lv_button_class) && visible(o)) {
            center_of(o, &x, &y);
            move_to(x, y);
            shot("live-empty-plus-hover");
            click_at(x, y);
            run(100);
            CHECK(find("Set password", 1) && !find("Camera address", 1), "the + opens Channels, not the add window");
            shot("channels-from-plus");
            button(BTN_RIGHT);
            run(100);
            break;
        }
    }

    /* With the keyboard: the focus shows. */
    key(KEY_RIGHT);
    shot("live-focus");
    key(KEY_F1);
    shot("help-f1");
    key(KEY_ESC);
    key(KEY_M);
    key(KEY_DOWN);
    shot("menu-focus");
    key(KEY_TAB);
    key(KEY_RIGHT);
    key(KEY_RIGHT);
    key(KEY_ENTER);
    key(KEY_DOWN);
    shot("record-focus");
    key(KEY_ESC);
    key(KEY_ESC);
    key(KEY_ESC);

    test_backup_page();

    /* Exit, a reboot asked, and the on-screen login (turned on here);
     * the keyboard unplugged: the on-screen keyboard is back. */
    close(g_kbd[1]);
    run(200);
    move_to(300, 200);
    button(BTN_RIGHT);
    shot("context-menu-exit");
    click_text("Exit");
    shot("exit-chooser");
    click_text("Reboot");
    shot("reboot-confirm");
    click_text("Cancel");
    button(BTN_RIGHT);
    click_text("Exit");
    click_text("Shutdown");
    shot("shutdown-confirm");
    click_text("Cancel");
    schema_errors_t se = { 0 };
    char on[80];
    snprintf(on, sizeof on, "{\"login\":true,\"idle_logout\":10,\"language\":\"%s\"}",
             g_lang_opt && !g_pseudo ? g_lang_opt : "en");
    config_put_json("ui", on, strlen(on), &se);
    ui_app_refresh();
    run(300);
    move_to(W / 2, H - 1);
    run(300);
    click_text("Main menu");
    shot("login");
    int seen = 0;
    lv_obj_t *pw = find_textarea(lv_layer_top(), 0, &seen);
    if (pw) {
        int x, y;
        center_of(pw, &x, &y);
        click_at(x, y);
        shot("login-keyboard");
    }
    input_evdev_delete();
    unlink(path);
    return g_fail ? 1 : 0;
}

/* Sixteen channels: cameras on 1-14 (8 disabled), 15 and 16 empty. */
static const char k_shots16_json[] =
    "{\"version\":1,\"cameras\":["
    "{\"url\":\"rtsp://admin:secret@192.168.1.10/stream1\",\"name\":\"Front gate\"},"
    "{\"url\":\"rtsp://192.168.1.11/stream1\",\"name\":\"Yard\"},"
    "{\"url\":\"netip://admin:@192.168.1.12/?ch=0&stream=main\",\"name\":\"Garage\"},"
    "{\"url\":\"rtsp://admin:x@192.168.1.13/live\",\"name\":\"Back door\"},"
    "{\"url\":\"netip://admin:@192.168.1.14/?ch=0&stream=main\",\"name\":\"Parking\"},"
    "{\"url\":\"rtsp://192.168.1.15/cam/realmonitor?channel=1&subtype=0\",\"name\":\"Lobby\"},"
    "{\"url\":\"rtsp://192.168.1.16/main\",\"name\":\"Office\"},"
    "{\"url\":\"netip://192.168.1.17/\",\"name\":\"Warehouse\",\"enabled\":false},"
    "{\"url\":\"netip://192.168.1.18/\",\"name\":\"Loading bay\"},"
    "{\"url\":\"rtsp://192.168.1.19/live\",\"name\":\"Roof\"},"
    "{\"url\":\"rtsp://192.168.1.20/live\",\"name\":\"Side street\"},"
    "{\"url\":\"netip://192.168.1.21/\",\"name\":\"Reception\"},"
    "{\"url\":\"netip://192.168.1.22/\",\"name\":\"Stairs\"},"
    "{\"url\":\"rtsp://192.168.1.23/live\",\"name\":\"Corridor\"}],"
    "\"record\":{\"path\":\"/mnt/disk/rec\",\"segment\":300,\"keep\":48}}";

static int shots_16(void)
{
    char path[512];
    if (setup(16, k_shots16_json, path, sizeof path) < 0) return 1;
    move_to(300, 200);
    button(BTN_RIGHT);
    click_text("Channels");
    run(300);
    shot("channels-16-states");
    lv_obj_t *t = NULL;
    for (lv_obj_t *l = find("Corridor", 0); l && !t; l = lv_obj_get_parent(l))
        if (lv_obj_has_flag(l, UI_FLAG_ARROWS)) t = l;
    if (t) lv_obj_scroll_to_y(t, 2000, LV_ANIM_OFF);
    run(100);
    shot("channels-16-states-end");
    button(BTN_RIGHT);
    move_to(300, 200);
    button(BTN_RIGHT);
    click_text("Split");
    shot("context-split-16");
    click_text("8 windows");
    move_to(W / 2, H / 2);
    shot("live-8");
    key(KEY_9);
    shot("live-9");
    key(KEY_0);
    shot("live-16");                            /* every state, icons, "+" on 15 and 16 */
    g_video_all = 1;
    lv_obj_invalidate(lv_screen_active());
    shot("live-16-text-over-video");            /* the outlined text over a picture */
    g_video_all = 0;
    move_to(W / 2, H - 1);
    run(300);
    click_text("Main menu");
    click_text("OPERATION");
    click_text("Bitrate");
    click_text("Channel info");
    shot("channel-info-16");
    shots_playback();
    shots_quick();
    input_evdev_delete();
    unlink(path);
    return g_fail ? 1 : 0;
}

/* ---- a live search, for people (tests/live_search_shots.sh) ------------------------------ */

/* The real discovery and bridge against fake_discovery.py's devices,
 * which answer late (0.2 s to 3 s): screenshots while the search runs
 * show the rows coming in. The search asks only 127.0.0.1 on the fake's
 * ports, by unicast: nothing leaves the machine. */
static int g_live_port[3];

static int live_scan(unsigned protos, char *err, size_t cap)
{
    disc_scan_opts_t o;
    memset(&o, 0, sizeof o);
    o.protos = protos;
    o.seconds = 4;
    o.no_broadcast = 1;
    snprintf(o.targets, sizeof o.targets, "127.0.0.1");
    memcpy(o.port, g_live_port, sizeof o.port);
    int id = disc_scan(&o);
    if (id < 0) snprintf(err, cap, "cannot start");
    return id;
}

static long long real_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

/* The UI in step with the clock (the search's thread runs on it) until
 * `ms` after `t0`. */
static void run_until(long long t0, int ms)
{
    while (real_ms() - t0 < ms) {
        usleep(5000);
        g_ms += 5;
        lv_timer_handler();
    }
}

static void live_shot(long long t0, const char *what)
{
    char name[64];
    snprintf(name, sizeof name, "live-%05.2fs-%s", (double)(real_ms() - t0) / 1000.0, what);
    shot(name);
    printf("%s\n", name);
}

static int live_search(const char *ports)
{
    if (sscanf(ports, "%d,%d,%d", &g_live_port[0], &g_live_port[1], &g_live_port[2]) != 3) return 2;
    char path[512];
    g_live = 1;
    /* Channel 1's camera is one of the fakes: its row says so. */
    if (setup(4, "{\"version\":1,\"cameras\":[{\"url\":\"rtsp://10.20.0.31/stream1\",\"name\":\"Gate\"}]}", path,
              sizeof path) < 0)
        return 1;
    g_model.disc_scan = live_scan;
    ui_channels_open();
    run(300);
    move_to(640, 600);
    click_text(LV_SYMBOL_REFRESH "  Search");
    long long t0 = real_ms();
    static const struct { int ms; const char *what; } at[] = {
        { 100, "started" }, { 450, "first" }, { 1100, "more" }, { 1700, "merged" }, { 2300, "filling" },
        { 3200, "late" }, { 4600, "done" },
    };
    for (size_t i = 0; i < sizeof at / sizeof at[0]; ++i) {
        run_until(t0, at[i].ms);
        live_shot(t0, at[i].what);
    }
    lv_obj_t *top = find("10.20.0.31", 0);
    if (top) {
        int x, y;
        center_of(top, &x, &y);
        move_to(x + 300, y);
        for (int i = 0; i < 4; ++i) ev(EV_REL, REL_WHEEL, -1);
        ev(EV_SYN, SYN_REPORT, 0);
        run(100);
        live_shot(t0, "wheel-middle");
        for (int i = 0; i < 30; ++i) ev(EV_REL, REL_WHEEL, -1);
        ev(EV_SYN, SYN_REPORT, 0);
        run(100);
        live_shot(t0, "wheel-bottom");
        for (int i = 0; i < 40; ++i) ev(EV_REL, REL_WHEEL, 1);
        ev(EV_SYN, SYN_REPORT, 0);
        run(100);
    }
    /* Again: what the last search found is dimmed until it answers. */
    move_to(640, 600);
    click_text(LV_SYMBOL_REFRESH "  Search");
    t0 = real_ms();
    run_until(t0, 700);
    live_shot(t0, "again");
    run_until(t0, 4600);
    live_shot(t0, "again-done");
    disc_shutdown();
    input_evdev_delete();
    unlink(path);
    return 0;
}

static int shots(void)
{
    int (*const run_one[])(void) = { shots_4, shots_16 };
    int rc = 0;
    for (size_t i = 0; i < sizeof run_one / sizeof run_one[0]; ++i) {
        fflush(NULL);
        pid_t pid = fork();
        if (pid == 0) _exit(run_one[i]());
        int st = 0;
        if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st)) rc = 1;
    }
    return rc;
}

/* ---- PLAYBACK ------------------------------------------------------------------------------- */

/* A pool of the clips (rec_fill.h), on the fake clock's day (2026-11-26,
 * UTC): CAM1 13:00-13:02, 13:30-13:32 and 14:26-14:31; CAM2 13:01-13:04
 * and 14:27-14:31 (H.265); CAM1 on the 25th, CAM2 on the 20th; events
 * of several types. Under 64 MB (the tests' cap on a pool, which would
 * otherwise go round). The player runs on a clock of the test's own. */
static rec_pool_t g_ppool;
static int        g_ppool_up;
static volatile uint64_t g_pclock = 5000000000ull;

static rec_pool_t *ppool(void) { return g_ppool_up ? &g_ppool : NULL; }
static uint64_t pclock(void *u) { (void)u; return __atomic_load_n(&g_pclock, __ATOMIC_SEQ_CST); }

#define DAY0 1795651200ull                       /* 2026-11-26 00:00 UTC */
#define AT(h, m, s) ((DAY0 + (uint64_t)(h) * 3600 + (uint64_t)(m) * 60 + (uint64_t)(s)) * 1000000ull)

static void *slurp_data(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    void *b = f ? malloc(1 << 20) : NULL;
    *len = b ? fread(b, 1, 1 << 20, f) : 0;
    if (f) fclose(f);
    return b;
}

static void play_images(void)
{
    char root[600], err[200];
    snprintf(root, sizeof root, "%s/play-images", g_out);
    rm_rf(root);
    ai_img_store_t st;
    if (ai_img_open(&st, root, err, sizeof err) < 0) {
        CHECK(0, "an images share: %s", err);
        return;
    }
    static const struct { int cam; ai_kind_t kind; int h, m, s; const char *full, *target, *plate; } k_img[] = {
        { 1, AI_KIND_HUMAN, 14, 25, 2, "ai_person_640x360.jpg", "ai_person_90x200.jpg", "" },
        { 2, AI_KIND_PLATE, 14, 28, 10, "ai_car_640x360.jpg", "ai_plate_200x60.jpg", "A123BC 77" },
        /* the late ones test_playback_page puts in the log at its end */
        { 2, AI_KIND_HUMAN, 14, 30, 2, "ai_person_640x360.jpg", "ai_person_90x200.jpg", "" },
        { 2, AI_KIND_PLATE, 14, 30, 45, "ai_car_640x360.jpg", "ai_plate_200x60.jpg", "B777BB 77" },
    };
    for (size_t i = 0; i < sizeof k_img / sizeof k_img[0]; ++i) {
        char pf[600], pt[600];
        snprintf(pf, sizeof pf, VIGIL_TEST_DATA "/%s", k_img[i].full);
        snprintf(pt, sizeof pt, VIGIL_TEST_DATA "/%s", k_img[i].target);
        size_t fl, tl;
        void *f = slurp_data(pf, &fl), *t = slurp_data(pt, &tl);
        ai_img_rec_t r;
        memset(&r, 0, sizeof r);
        r.time_ms = (int64_t)(AT(k_img[i].h, k_img[i].m, k_img[i].s) / 1000) + 400;
        r.cam = k_img[i].cam;
        r.kind = k_img[i].kind;
        r.conf = r.color = -1;
        snprintf(r.plate, sizeof r.plate, "%s", k_img[i].plate);
        CHECK(ai_img_put(&st, &r, f, fl, t, tl, NULL, 0, 1u << 30, 0, err, sizeof err) == 0, "a detection's pictures: %s", err);
        free(f);
        free(t);
    }
    ai_img_close(&st);
    ai_img_force(root, 64u << 20);
    ai_img_start();
    char got[300];
    for (int i = 0; i < 200 && ai_img_root(got, sizeof got) < 0; ++i) usleep(10000);
    CHECK(ai_img_root(got, sizeof got) == 0, "the images share open");
}

static int fake_settling(int ch) { (void)ch; return 0; }

static void play_fill(void)
{
    if (g_ppool_up) return;
    g_data = VIGIL_TEST_DATA;
    clip_load(&g_h264, "testsrc_640x360.h264", VG_CODEC_H264);
    clip_load(&g_h265, "testsrc_640x360.h265", VG_CODEC_H265);
    char dir[600];
    snprintf(dir, sizeof dir, "%s/play-pool", g_out);
    rm_rf(dir);
    rec_pool_init(&g_ppool);
    rec_pool_cfg_t cfg = pool_cfg(dir, 2, 64);
    if (mount_full(&g_ppool, &cfg) < 0) {
        CHECK(0, "a pool for playback in %s", dir);
        return;
    }
    /* Each piece, then a stop long enough for its chunk to close as the
     * writer closes an idle one; the two cameras one after the other. */
    static const struct { int cam, h, m, secs; } k_rec[] = {
        { 0, -24 + 10, 0, 20 }, { 0, 13, 0, 120 }, { 0, 13, 30, 120 }, { 0, 14, 26, 300 },
        { 1, -6 * 24 + 9, 0, 20 }, { 1, 13, 1, 180 }, { 1, 14, 27, 240 },
    }, k_shots[] = {                            /* --shots: four cameras, a little each */
        { 0, 13, 0, 120 }, { 0, 13, 30, 120 }, { 0, 14, 28, 150 }, { 1, 13, 1, 180 }, { 1, 14, 28, 150 },
        { 2, 14, 28, 150 }, { 3, 13, 40, 60 }, { 3, 14, 28, 150 },
    };
    const __typeof__(k_rec[0]) *rec = g_shots ? k_shots : k_rec;
    size_t nrec = g_shots ? sizeof k_shots / sizeof k_shots[0] : sizeof k_rec / sizeof k_rec[0];
    for (size_t i = 0; i < nrec; ++i) {
        int c = rec[i].cam;
        record(&g_ppool, c % 2 ? &g_h265 : &g_h264, c, AT(rec[i].h, rec[i].m, 0), rec[i].secs);
        rec_pool_break(&g_ppool, c, 0);
        if (i + 1 < nrec && rec[i + 1].cam == c) rec_pool_close_stream(&g_ppool, c, 0);
    }
    /* Their sub-streams (record_sub) for part of it: a picture every
     * 320 ms, so the pool stays under its cap. CAM1 13:31-13:31:30 (inside
     * its main stream's 13:30-13:32) and 14:26-14:31, CAM2 13:01-13:04
     * and 14:27-14:31. */
    static const struct { int cam, h, m, secs; } k_sub[] = {
        { 0, 13, 31, 30 }, { 0, 14, 26, 300 }, { 1, 13, 1, 180 }, { 1, 14, 27, 240 },
    };
    for (size_t i = 0; !g_shots && i < sizeof k_sub / sizeof k_sub[0]; ++i) {
        uint64_t t = AT(k_sub[i].h, k_sub[i].m, 0);
        for (int f = 0; f < k_sub[i].secs * 25 / 8; ++f, t += 8 * FRAME) {
            feed_s(&g_ppool, &g_h264, f, k_sub[i].cam, 1, t);
            if (f % 4 == 3) rec_pool_tick(&g_ppool, (time_t)(t / 1000000), t);
        }
        rec_pool_break(&g_ppool, k_sub[i].cam, 1);
        rec_pool_close_stream(&g_ppool, k_sub[i].cam, 1);
    }
    /* Events, their starts and ends in time order, as the log keeps them:
     * CAM1's alarm input 13:28..13:31:30 has its line crossing inside. */
    static const struct { int cam, type, h, m, s, dur; } k_ev[] = {
        { 0, REC_EV_MOTION, 13, 1, 0, 20 }, { 1, REC_EV_HUMAN, 13, 3, 0, 10 }, { 0, REC_EV_ALARM_IN, 13, 28, 0, 210 },
        { 0, REC_EV_LINE, 13, 31, 0, 5 },   { 0, REC_EV_HUMAN, 14, 25, 0, 15 }, { 1, REC_EV_VEHICLE, 14, 27, 0, 8 },
        { 0, REC_EV_MOTION, 14, 29, 0, 40 },
    };
    enum { NEV = sizeof k_ev / sizeof k_ev[0] };
    struct { uint64_t t; int cam, type, on; } evr[2 * NEV];
    for (int i = 0; i < NEV; ++i) {
        uint64_t t = AT(k_ev[i].h, k_ev[i].m, k_ev[i].s);
        evr[2 * i] = (__typeof__(evr[0])){ t, k_ev[i].cam, k_ev[i].type, 1 };
        evr[2 * i + 1] = (__typeof__(evr[0])){ t + (uint64_t)k_ev[i].dur * 1000000, k_ev[i].cam, k_ev[i].type, 0 };
    }
    for (int i = 1; i < 2 * NEV; ++i)           /* in time order */
        for (int j = i; j > 0 && evr[j].t < evr[j - 1].t; --j) {
            __typeof__(evr[0]) x = evr[j];
            evr[j] = evr[j - 1];
            evr[j - 1] = x;
        }
    for (int i = 0; i < 2 * NEV; ++i) rec_pool_event(&g_ppool, evr[i].cam, evr[i].type, evr[i].on, evr[i].t);
    /* A plate CAM2's camera read at 14:28:10, and the pictures the
     * cameras sent with it and with CAM1's person at 14:25 (ai_img.h), in
     * an images share of the test's own. */
    rec_plate_t pl;
    memset(&pl, 0, sizeof pl);
    snprintf(pl.text, sizeof pl.text, "A123BC 77");
    pl.conf = 94;
    rec_pool_plate(&g_ppool, 1, &pl, AT(14, 28, 10));
    play_images();
    rec_pool_tick(&g_ppool, (time_t)(AT(14, 31, 5) / 1000000), AT(14, 31, 5));
    for (int c = 0; c < 4; ++c) rec_pool_close_stream(&g_ppool, c, 0);
    rec_pool_flush(&g_ppool);
    g_ppool_up = 1;
    ui_play_bridge_test(ppool, pclock);
}

static ui_play_status_t pstatus(void)
{
    ui_play_status_t st;
    ui_play_source()->status(&st);
    return st;
}

/* The engine's threads a moment of real time, the UI's timers too. */
static void psettle(int ms)
{
    for (int i = 0; i < ms / 10; ++i) {
        usleep(10000);
        run(10);
    }
}

/* Its clock on `ms`, a little at a time. */
static void pplay(int ms)
{
    for (int i = 0; i < ms / 20; ++i) {
        __atomic_add_fetch(&g_pclock, 20000, __ATOMIC_SEQ_CST);
        usleep(3000);
        run(20);
    }
    psettle(150);
}

/* ui_play.c's geometry at the UI's size (geo_set): four tracks of 14 px
 * at 100 % (1 apart) under an axis of 18, in a box at the bottom; the
 * tracks' numbers a column of 28. */
#define TLX0  (VG_SPACE_SM + UI_PX(28))
#define TLW   (W - 2 * VG_SPACE_SM - UI_PX(28) - VG_SPACE_SM)
#define TLH   (UI_PX(18) + 2 + 4 * (UI_PX(14) + 1) + UI_PX(4))
#define TLY0  (H - VG_SPACE_SM - TLH + UI_PX(18) + 2)
#define TLROW (UI_PX(14) + 1)

static int tl_x(uint64_t t) { return TLX0 + (int)((t / 1000 - DAY0 * 1000) * (uint64_t)TLW / 86400000ull); }

/* The middle of track `row`'s bar at time `t` (UTC us), 24 h shown. */
static uint32_t tl_pixel(uint64_t t, int row)
{
    lv_refr_now(NULL);
    return g_fb[(TLY0 + row * TLROW + UI_PX(14) / 2) * W + tl_x(t)] & 0xFFFFFF;
}

/* The pointer on track `row` at time `t` (UTC us), 24 h shown. */
static void hover_tl(uint64_t t, int row) { move_to(tl_x(t), TLY0 + row * TLROW + UI_PX(14) / 2); }

static int wait_card(int ms)
{
    for (int i = 0; i < ms / 20 && !ui_play_card_shown(); ++i) psettle(20);
    psettle(300);                               /* its pictures decoded */
    return ui_play_card_shown();
}

static int wait_pixel(uint64_t t, int row, uint32_t want)
{
    for (int i = 0; i < 100; ++i) {
        if (tl_pixel(t, row) == want) return 1;
        psettle(20);
    }
    return 0;
}

/* `c` at `opa` over `bg`, as LVGL blends (within 2 a channel). */
static int blended(uint32_t got, uint32_t c, uint32_t bg, int opa)
{
    for (int sh = 0; sh < 24; sh += 8) {
        int a = (int)(c >> sh & 0xFF), b = (int)(bg >> sh & 0xFF), g = (int)(got >> sh & 0xFF);
        int want = (a * opa + b * (255 - opa)) / 255;
        if (g < want - 2 || g > want + 2) return 0;
    }
    return 1;
}

/* A button showing icon `img` (with or without a text beside it). */
static lv_obj_t *btn_icon_in(lv_obj_t *o, const void *img)
{
    if (lv_obj_check_type(o, &lv_button_class) && visible(o))
        for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
            lv_obj_t *c = lv_obj_get_child(o, (int32_t)i);
            if (lv_obj_check_type(c, &lv_image_class) && is_icon(lv_image_get_src(c), img)) return o;
        }
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *r = btn_icon_in(lv_obj_get_child(o, (int32_t)i), img);
        if (r) return r;
    }
    return NULL;
}

static lv_obj_t *pbtn(const void *img)
{
    lv_obj_t *b = btn_icon_in(lv_screen_active(), img);
    CHECK(b != NULL, "PLAYBACK: a button with that icon");
    return b ? b : lv_screen_active();
}

/* The label of the button whose label starts with `prefix`. */
static const char *btn_text(const char *prefix)
{
    lv_obj_t *l = find(prefix, 1);
    return l ? lv_label_get_text(l) : "";
}

static lv_obj_t *cal_day(const char *d)
{
    /* the calendar's day buttons, past the weekday names */
    lv_obj_t *l = find(d, 0);
    return l ? lv_obj_get_parent(l) : NULL;
}

/* Day `d` has video: filled with the accent, as its style says and as it
 * is drawn (a pixel inside it, clear of its number and its outline). */
static int cal_marked(const char *d)
{
    lv_obj_t *b = cal_day(d);
    if (!b || !lv_color_eq(lv_obj_get_style_bg_color(b, 0), UI_C(ACCENT))) return 0;
    lv_refr_now(NULL);
    lv_area_t a;
    lv_obj_get_coords(b, &a);
    return (g_fb[((a.y1 + a.y2) / 2) * W + a.x1 + 4] & 0xFFFFFF) == VG_COLOR_ACCENT;
}

/* ... and the day chosen: outlined too. */
static int cal_chosen(const char *d)
{
    lv_obj_t *b = cal_day(d);
    return b && lv_obj_has_state(b, LV_STATE_CHECKED) && lv_obj_get_style_border_width(b, 0) == 2;
}

/* The day's calendar: always in the panel at the right of the video. */
static void cal_open(void)
{
    lv_obj_t *m = find("November 2026", 0);
    lv_area_t a = { 0, 0, 0, 0 };
    if (m) lv_obj_get_coords(m, &a);
    CHECK(m && !ui_popup_is_open() && a.x1 > g_htile[0].x + g_htile[0].w, "the calendar at the right, on November 2026");
}

/* "HH:MM:SS" of a Unix ms time (the tests run in UTC). */
static void hm_utc(long long ms, char *out, size_t cap)
{
    time_t t = (time_t)(ms / 1000);
    struct tm tm;
    gmtime_r(&t, &tm);
    snprintf(out, cap, "%02d:%02d:%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
}

/* A click on the tracks at time `t` (24 h shown). */
static void seek_page(uint64_t t) { click_at(tl_x(t), TLY0 + 2); }

/* PLAYBACK's square for channel `n` (1-based), in the panel under the
 * calendar: a square as high as a button (ui_chan_btn), with just its
 * number (the calendar's days are lower). */
static lv_obj_t *play_cam_in(lv_obj_t *o, const char *t)
{
    if (lv_obj_check_type(o, &lv_button_class) && lv_obj_get_width(o) == VG_SIZE_BUTTON &&
        lv_obj_get_height(o) == VG_SIZE_BUTTON && visible(o)) {
        lv_obj_t *l = lv_obj_get_child(o, 0);
        if (l && lv_obj_check_type(l, &lv_label_class) && !tcmp(lv_label_get_text(l), t)) return o;
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *r = play_cam_in(lv_obj_get_child(o, (int32_t)i), t);
        if (r) return r;
    }
    return NULL;
}

static lv_obj_t *play_cam(int n)
{
    char t[8];
    snprintf(t, sizeof t, "%d", n);
    lv_obj_t *b = play_cam_in(lv_screen_active(), t);
    CHECK(b != NULL, "PLAYBACK's square %d", n);
    return b ? b : lv_screen_active();
}

/* A drop-down's item: its popup opened from the button labelled
 * `button...`, then the item clicked. */
static void play_pick(const char *button, const char *item)
{
    lv_obj_t *b = find(button, 1);
    CHECK(b != NULL, "the '%s' drop-down", button);
    if (b) click_obj(lv_obj_get_parent(b));
    run(100);
    click_text(item);
    run(100);
}

static int g_psnap;
static int fake_psnap(int slot) { g_psnap = slot + 1; return 77; }

/* The sound, faked (the clips have none): the source's own otherwise. */
static int g_psound, g_pslot = -1, g_pvol = -1;
static const ui_play_src_t *g_preal;
static int fake_paudio(int slot, int on)
{
    g_pslot = on ? slot : -1;
    return 0;
}
static void fake_pvolume(int pct) { g_pvol = pct; }
static void fake_pstatus(ui_play_status_t *st)
{
    g_preal->status(st);
    if (!g_psound) return;
    for (int i = 0; i < st->n; ++i) snprintf(st->t[i].acodec, sizeof st->t[i].acodec, "G.711A");
    st->audio_slot = g_pslot;
}
static void fake_pstop(void)
{
    g_pslot = -1;
    g_preal->stop();
}

/* The day's answer: 0 the source's own, 1 not come yet, -1 failed; how
 * often it was asked for. */
static int g_pday_hold, g_pday_asked;
static unsigned fake_pday_query(const int *chs, int n, long long from, long long to)
{
    ++g_pday_asked;
    return g_preal->day_query(chs, n, from, to);
}
static int fake_pday_result(unsigned id, ui_play_day_t *out)
{
    return g_pday_hold > 0 ? 0 : g_pday_hold < 0 ? -1 : g_preal->day_result(id, out);
}

/* Quick playback's seekbar, shown (its bar: -30 s, pause, +30 s, the
 * seekbar, the time, close). */
static lv_obj_t *quick_seekbar(void)
{
    lv_obj_t *b = icon_btn(&ui_icon_tb_back30);
    if (!b) b = icon_btn(&ui_icon_tb_close);
    lv_obj_t *bar = b ? lv_obj_get_parent(b) : NULL;
    return bar && lv_obj_get_child_count(bar) == 6 ? lv_obj_get_child(bar, 3) : NULL;
}

static void test_playback_page(void)
{
    play_fill();
    /* The still of a paused picture is the snapshots' worker's (not
     * running here): the source's own otherwise. */
    static ui_play_src_t src;
    src = *ui_play_source();
    g_preal = ui_play_source();
    src.snapshot = fake_psnap;
    src.volume = fake_pvolume;
    src.status = fake_pstatus;
    src.stop = fake_pstop;
    src.day_query = fake_pday_query;
    src.day_result = fake_pday_result;
    ui_play_set_source(&src);
    if (g_kbd[1] < 0 && pipe(g_kbd) == 0) {
        fcntl(g_kbd[0], F_SETFL, O_NONBLOCK);
        input_evdev_attach_keyboard(g_kbd[0], "test keyboard");
    }
    int tiles0 = g_tile_calls;
    ui_menu_open();
    click_text("PLAYBACK");
    CHECK(ui_play_is_open() && find("Playback", 0), "PLAYBACK: the page");
    psettle(300);
    ui_play_status_t st = pstatus();
    CHECK(st.running && !st.paused && st.n == 1 && st.pos_ms >= (long long)(AT(14, 27, 5) / 1000) &&
              st.pos_ms < (long long)(AT(14, 27, 7) / 1000),
          "playing CAM1 from five minutes ago (%lld)", st.pos_ms);
    CHECK(g_fdec[0].opens >= 1 && g_fdec[0].sent > 0, "its decoder (slot 0) fed: %lu", g_fdec[0].sent);
    CHECK(!find("CAM1  main", 0) && !find("CAM1", 1), "nothing written over the video");
    CHECK(lv_obj_has_state(play_cam(1), LV_STATE_CHECKED) && !lv_obj_has_state(play_cam(2), LV_STATE_CHECKED),
          "the header's square 1 lit");
    CHECK(!strcmp(btn_text("Auto ("), "Auto (main) " LV_SYMBOL_DOWN), "Stream: Auto, the main stream (%s)",
          btn_text("Auto ("));
    CHECK(g_pvol == 80, "the sound's volume given at the opening (%d)", g_pvol);

    /* The video: from the header to the controls, the panel at its right. */
    /* ... at the left of the calendar's panel (seven days of 36 px at 100 %) */
    int side_w = ui_cal_width(36);
    CHECK(g_htile[0].x == VG_SPACE_SM && g_htile[0].w == W - 3 * VG_SPACE_SM - side_w &&
              g_htile[0].y == VG_SIZE_PAGE_HEADER + VG_SPACE_XS &&
              g_htile[0].y + g_htile[0].h == H - VG_SPACE_SM - TLH - 2 * VG_SPACE_XS - VG_SIZE_BUTTON,
          "the video: %dx%d at %d,%d", g_htile[0].w, g_htile[0].h, g_htile[0].x, g_htile[0].y);

    /* The calendar, in the panel: the days with video of CAM1 marked, the
     * day chosen. */
    cal_open();
    CHECK(cal_marked("26") && cal_marked("25") && !cal_marked("20") && !cal_marked("24"),
          "CAM1's days marked: the 25th and 26th");
    CHECK(cal_chosen("26") && cal_marked("26") && !cal_chosen("25"),
          "the 26th chosen: outlined, and filled (it has video)");

    /* The tracks: one bar each, the recording green, the events over it
     * in their kind's colour, in the owner's order. */
    CHECK(wait_pixel(AT(13, 0, 1), 0, VG_COLOR_REC), "CAM1's recording at 13:00 (%06x)",
          tl_pixel(AT(13, 0, 1), 0));
    CHECK(tl_pixel(AT(13, 15, 0), 0) == VG_COLOR_PANEL2, "nothing in its gap at 13:15");
    CHECK(tl_pixel(AT(13, 1, 0), 0) == VG_COLOR_TRACK_MOTION, "the motion at 13:01 over the recording: yellow");
    CHECK(tl_pixel(AT(13, 28, 30), 0) == VG_COLOR_TRACK_ALARM, "the alarm input at 13:28: red");
    CHECK(tl_pixel(AT(13, 31, 0), 0) == VG_COLOR_TRACK_MOTION, "the line crossed at 13:31 (motion) over the alarm");
    CHECK(tl_pixel(AT(14, 25, 0), 0) == VG_COLOR_TRACK_HUMAN, "the person at 14:25: purple");
    CHECK(tl_pixel(AT(14, 29, 0), 0) == VG_COLOR_TRACK_MOTION, "the motion at 14:29 over the recording");
    CHECK(tl_pixel(AT(13, 1, 0), 1) == VG_COLOR_PANEL2, "the other tracks empty");
    /* The event filter: unchecked, the layer below shows. */
    CHECK(find("All", 0), "events: all shown at first");
    play_pick("All", "Motion");
    CHECK(find("5 of 6", 0), "Motion unchecked: 5 of 6 shown");
    CHECK(tl_pixel(AT(13, 31, 0), 0) == VG_COLOR_TRACK_ALARM, "the alarm under the line crossing shows");
    CHECK(tl_pixel(AT(13, 1, 0), 0) == VG_COLOR_REC, "the recording under the motion at 13:01 shows");
    shot("playback_filter");
    click_text("Alarm");
    run(100);
    CHECK(tl_pixel(AT(13, 31, 0), 0) == VG_COLOR_REC && tl_pixel(AT(13, 28, 30), 0) == VG_COLOR_PANEL2,
          "Alarm unchecked too: the recording at 13:31, nothing at 13:28");
    click_text("Recording");
    run(100);
    CHECK(tl_pixel(AT(13, 31, 0), 0) == VG_COLOR_PANEL2 && tl_pixel(AT(14, 25, 0), 0) == VG_COLOR_TRACK_HUMAN,
          "the recording unchecked: nothing at 13:31, the person still");
    click_text("All");
    run(100);
    CHECK(!find("of 6", 1), "All: every kind checked again");
    CHECK(tl_pixel(AT(13, 31, 0), 0) == VG_COLOR_TRACK_MOTION, "every kind shown again");
    key(KEY_ESC);
    run(100);

    /* Today asked for again as it grows: the tracks stay as they were
     * until the answer comes, and when it fails. */
    for (int hold = 1; hold >= -1; hold -= 2) {
        g_pday_hold = hold;
        int asked = g_pday_asked;
        run(11000);
        CHECK(g_pday_asked > asked, "today asked for again (%d)", g_pday_asked - asked);
        lv_obj_invalidate(lv_screen_active());  /* drawn again, as a moving playhead does */
        run(50);
        CHECK(tl_pixel(AT(13, 0, 1), 0) == VG_COLOR_REC && tl_pixel(AT(14, 25, 0), 0) == VG_COLOR_TRACK_HUMAN,
              "the tracks stay while the answer %s (%06x)", hold > 0 ? "is awaited" : "failed",
              tl_pixel(AT(13, 0, 1), 0));
    }
    g_pday_hold = 0;
    run(11000);
    CHECK(wait_pixel(AT(13, 0, 1), 0, VG_COLOR_REC), "and after the next answer");

    /* Files: the chosen camera's segments of the day (record.block), as a
     * recorder lists them; recorded before the marks, each span is one,
     * continuous; a click plays one from its start. */
    lv_obj_t *fb = find("Files", 1);
    CHECK(fb != NULL, "the Files button");
    if (fb) click_obj(lv_obj_get_parent(fb));
    run(100);
    lv_obj_t *row = find("Continuous", 1);
    CHECK(find("CAM1: ", 1) && find(" files", 1) && row, "Files: CAM1's segments, continuous");
    shot("playback_files");
    if (row) click_obj(lv_obj_get_parent(row));
    run(100);
    CHECK(!ui_popup_is_open(), "a file chosen: the list closes");

    /* Digital zoom, as the live view's: the wheel over the tile, Esc; an
     * area drawn in the 1-camera view; 1x when the cameras change and when
     * the page closes. */
    const int ONE = UI_ZOOM_ONE;
    psettle(200);
    CHECK(pstatus().t[0].state == UI_PLAY_T_SHOWING, "CAM1 showing");
    move_to(640, 300);
    wheel(3);
    psettle(50);
    CHECK(abs(g_hzoom[0].w - ONE / 2) <= 2 && g_hzoom[0].w == g_hzoom[0].h && find("2.0x", 0),
          "the wheel over the tile: 2x about the pointer (%d)", g_hzoom[0].w);
    shot("playback_zoomed");
    key(KEY_ESC);
    run(100);
    CHECK(zoom_is(0, 0) && ui_play_is_open() && !find("2.0x", 0), "Esc: 1x, the page still open");
    run(VG_DURATION_DOUBLE_CLICK + 100);
    drag(400, 150, 600, 250);
    CHECK(zoom_is(0, 0), "a drag at 1x: an area, no zoom yet");
    click_at(500, 200);
    psettle(50);
    CHECK(g_hzoom[0].w > 0 && g_hzoom[0].w < ONE / 4 && g_hzoom[0].w == g_hzoom[0].h,
          "a click in it: zoomed to the area (%d)", g_hzoom[0].w);
    run(VG_DURATION_DOUBLE_CLICK + 100);
    key(KEY_ESC);
    run(100);
    CHECK(zoom_is(0, 0) && ui_play_is_open(), "Esc: 1x");
    move_to(640, 300);
    wheel(3);
    psettle(50);
    CHECK(!zoom_is(0, 0), "zoomed again");
    click_obj(play_cam(2));
    psettle(100);
    CHECK(zoom_is(0, 0) && !zoom_is(1, 1) && !find("2.0x", 0), "CAM2 added: every tile at 1x");
    click_obj(play_cam(2));
    psettle(300);
    CHECK(pstatus().n == 1, "CAM2 off again");
    CHECK(!cal_marked("20") && cal_marked("25") && cal_marked("26") && cal_chosen("26"),
          "CAM2 off: its 20th no longer marked, CAM1's days still");

    /* Transport: pause, keyboard seeks, a picture on. */
    key(KEY_SPACE);
    psettle(100);
    st = pstatus();
    CHECK(st.paused && btn_icon_in(lv_screen_active(), &ui_icon_tb_play), "Space: paused, the button says play");
    long long p0 = st.pos_ms;
    key(KEY_RIGHT);
    psettle(100);
    CHECK(pstatus().pos_ms == p0 + 10000, "Right: on 10 s (%lld)", pstatus().pos_ms - p0);
    key_with(KEY_LEFTSHIFT, KEY_RIGHT);
    psettle(100);
    CHECK(pstatus().pos_ms == p0 + 70000, "Shift+Right: on a minute");
    key(KEY_LEFT);
    psettle(100);
    CHECK(pstatus().pos_ms == p0 + 60000, "Left: back 10 s");
    char tb[16];
    hm_utc(p0 + 60000, tb, sizeof tb);
    CHECK(find(tb, 1), "the clock shows %s", tb);
    unsigned long sent = g_fdec[0].sent;
    key(KEY_DOT);
    psettle(200);
    CHECK(pstatus().paused && g_fdec[0].sent > sent, "'.': a picture forward");

    /* Speeds: 8x every picture (this decoder keeps up); from 16x this
     * recording's keyframes alone come at 16 a second or more, smooth, and
     * only they are decoded; 128x keyframes. The stream stays the one
     * chosen: the speed never changes it. */
    click_obj(pbtn(&ui_icon_pb_faster));
    CHECK(find("2x", 0) && !pstatus().paused, "Faster: 2x, playing");
    key_with(KEY_LEFTSHIFT, KEY_EQUAL);
    key_with(KEY_LEFTSHIFT, KEY_EQUAL);
    psettle(200);
    st = pstatus();
    CHECK(find("8x", 0) && !st.keyframes && st.speed == 8 * UI_PLAY_Q, "8x: every picture, not said keyframes");
    CHECK(!strcmp(btn_text("Auto ("), "Auto (main) " LV_SYMBOL_DOWN), "8x: still the main stream (%s)",
          btn_text("Auto ("));
    static const char *const k_up[] = { "16x keyframes", "32x keyframes", "64x keyframes" };
    for (int i = 0; i < 3; ++i) {
        key_with(KEY_LEFTSHIFT, KEY_EQUAL);
        pplay(300);
        move_to(300, 200);
        psettle(200);
        st = pstatus();
        CHECK(find(k_up[i], 0) && st.keyframes && !st.fell_back, "%s: keyframes alone, smooth, not fallen back",
              k_up[i]);
    }
    key_with(KEY_LEFTSHIFT, KEY_EQUAL);
    psettle(100);
    CHECK(find("128x keyframes", 0) && pstatus().keyframes, "128x: keyframes, said");
    key_with(KEY_LEFTSHIFT, KEY_EQUAL);
    CHECK(find("128x keyframes", 0), "128x the fastest");
    /* 8x on a decoder of 50 pictures a second: it falls behind and goes
     * to keyframes, said. */
    seek_page(AT(14, 26, 10));
    for (int i = 0; i < 4; ++i) key(KEY_MINUS);
    __atomic_store_n(&g_fdec_rate, 50, __ATOMIC_SEQ_CST);
    for (int i = 0; i < 40 && !pstatus().fell_back; ++i) pplay(100);
    st = pstatus();
    CHECK(st.fell_back && st.keyframes && st.speed == 8 * UI_PLAY_Q, "8x on a slow decoder: fell back (%d %d)",
          st.fell_back, st.keyframes);
    move_to(300, 200);
    psettle(200);
    CHECK(find("8x keyframes", 0), "said: 8x keyframes");
    __atomic_store_n(&g_fdec_rate, 0, __ATOMIC_SEQ_CST);
    for (int i = 0; i < 3; ++i) click_obj(pbtn(&ui_icon_pb_slower));
    psettle(200);
    CHECK(find("1x", 0) && !pstatus().keyframes && !strcmp(btn_text("Auto ("), "Auto (main) " LV_SYMBOL_DOWN),
          "Slower: back to 1x, the main stream");
    click_obj(pbtn(&ui_icon_pb_slower));
    click_obj(pbtn(&ui_icon_pb_slower));
    CHECK(find("1/4x", 0) && pstatus().speed == 1, "1/4x the slowest");
    click_obj(pbtn(&ui_icon_pb_slower));
    CHECK(pstatus().speed == 1, "... and no slower");
    /* Backwards: from 1x, keyframes; again: forwards. */
    click_obj(pbtn(&ui_icon_pb_reverse));
    psettle(100);
    st = pstatus();
    CHECK(st.speed == -UI_PLAY_Q && find("-1x keyframes", 0) && lv_obj_has_state(pbtn(&ui_icon_pb_reverse), LV_STATE_CHECKED),
          "Backwards: -1x, keyframes (%d)", st.speed);
    key(KEY_R);
    psettle(100);
    CHECK(pstatus().speed == UI_PLAY_Q && find("1x", 0), "R: forwards at 1x");
    key(KEY_SPACE);
    psettle(100);
    shot("playback");

    /* Stop: paused at the day's first video. */
    seek_page(AT(14, 28, 0));
    key(KEY_SPACE);
    psettle(100);
    click_obj(pbtn(&ui_icon_pb_stop));
    psettle(100);
    st = pstatus();
    CHECK(st.paused && st.pos_ms == (long long)(AT(13, 0, 0) / 1000), "Stop: paused at the day's first video (%lld)",
          st.pos_ms - (long long)(AT(13, 0, 0) / 1000));
    /* The previous and next fragment: the starts of the recording and of
     * the events shown. */
    click_obj(pbtn(&ui_icon_pb_next));
    psettle(100);
    CHECK(pstatus().pos_ms == (long long)(AT(13, 1, 0) / 1000), "Next: the motion at 13:01");
    click_obj(pbtn(&ui_icon_pb_next));
    psettle(100);
    CHECK(pstatus().pos_ms == (long long)(AT(13, 28, 0) / 1000), "Next: the alarm at 13:28");
    key(KEY_RIGHTBRACE);
    psettle(100);
    CHECK(pstatus().pos_ms == (long long)(AT(13, 30, 0) / 1000), "]: the recording again at 13:30");
    click_obj(pbtn(&ui_icon_pb_prev));
    psettle(100);
    CHECK(pstatus().pos_ms == (long long)(AT(13, 28, 0) / 1000), "Previous: 13:28");
    key(KEY_LEFTBRACE);
    psettle(100);
    CHECK(pstatus().pos_ms == (long long)(AT(13, 1, 0) / 1000), "[: 13:01");
    key(KEY_LEFTBRACE);
    key(KEY_LEFTBRACE);
    psettle(100);
    CHECK(pstatus().pos_ms == (long long)(AT(13, 0, 0) / 1000) && find("Nothing before this day", 1),
          "[: the day's first video, then nothing before, said");
    run(VG_DURATION_TOAST + 600);

    /* A gap: "no recording", then on to the next video. */
    key(KEY_HOME);
    psettle(100);
    CHECK(pstatus().pos_ms == (long long)DAY0 * 1000, "Home: the day's start");
    seek_page(AT(13, 10, 0));
    psettle(300);
    st = pstatus();
    CHECK(st.t[0].state == UI_PLAY_T_NONE && find("No recording", 0), "in the gap: no recording (%d)", st.t[0].state);
    key(KEY_SPACE);
    pplay(400);
    st = pstatus();
    CHECK(st.pos_ms >= (long long)(AT(13, 30, 0) / 1000) && find("No recording: on to 13:30:00", 0),
          "played: on to 13:30, said (%lld)", st.pos_ms);
    key(KEY_SPACE);

    /* Two cameras: 2x2, two tracks. */
    click_obj(play_cam(2));
    for (int i = 0; i < 100 && !__atomic_load_n(&g_fdec[1].opens, __ATOMIC_SEQ_CST); ++i) psettle(20);
    psettle(300);
    st = pstatus();
    /* Two cameras: Auto plays a camera's sub-stream where it has video at
     * the clock, its main stream where only that has: CAM1 at 13:30 has
     * only its main stream (its sub-stream from 13:31). */
    CHECK(st.n == 2 && st.pos_ms < (long long)(AT(13, 31, 0) / 1000) &&
              !strcmp(btn_text("Auto ("), "Auto (main) " LV_SYMBOL_DOWN),
          "CAM2 added at 13:30: two tracks, CAM1 on its main stream there (%s)", btn_text("Auto ("));
    CHECK(wait_pixel(AT(13, 2, 0), 1, VG_COLOR_REC), "CAM2's recording on the second track");
    CHECK(tl_pixel(AT(13, 0, 1), 0) == VG_COLOR_REC,
          "CAM1 at 13:00: no sub-stream, its main stream full, which Auto plays (%06x)", tl_pixel(AT(13, 0, 1), 0));
    /* Played into CAM1's sub-stream at 13:31, and out of it at 13:31:30. */
    ui_play_source()->seek((long long)(AT(13, 30, 55) / 1000));
    key(KEY_SPACE);
    for (int i = 0; i < 40 && strcmp(btn_text("Auto ("), "Auto (sub) " LV_SYMBOL_DOWN); ++i) pplay(400);
    st = pstatus();
    CHECK(!strcmp(btn_text("Auto ("), "Auto (sub) " LV_SYMBOL_DOWN) && st.t[0].sub &&
              st.t[0].state == UI_PLAY_T_SHOWING && st.pos_ms >= (long long)(AT(13, 31, 0) / 1000),
          "played past 13:31: CAM1's sub-stream (%s, %lld)", btn_text("Auto ("), st.pos_ms);
    for (int i = 0; i < 60 && strcmp(btn_text("Auto ("), "Auto (main) " LV_SYMBOL_DOWN); ++i) pplay(1000);
    st = pstatus();
    CHECK(!strcmp(btn_text("Auto ("), "Auto (main) " LV_SYMBOL_DOWN) && !st.t[0].sub &&
              st.t[0].state == UI_PLAY_T_SHOWING && st.pos_ms >= (long long)(AT(13, 31, 30) / 1000),
          "and past 13:31:30: its main stream again, still a picture (%s, %d)", btn_text("Auto ("), st.t[0].state);
    key(KEY_SPACE);
    /* A seek into the sub-stream: it at once. */
    ui_play_source()->seek((long long)(AT(13, 31, 10) / 1000));
    for (int i = 0; i < 40 && strcmp(btn_text("Auto ("), "Auto (sub) " LV_SYMBOL_DOWN); ++i) psettle(50);
    CHECK(!strcmp(btn_text("Auto ("), "Auto (sub) " LV_SYMBOL_DOWN), "a seek to 13:31:10: CAM1's sub-stream");
    CHECK(tl_pixel(AT(14, 27, 0), 1) == VG_COLOR_TRACK_VEHICLE, "CAM2's vehicle at 14:27: blue");
    CHECK(tl_pixel(AT(14, 28, 10), 1) == VG_COLOR_TRACK_VEHICLE, "its plate at 14:28:10: a vehicle");
    CHECK(tl_pixel(AT(13, 3, 0), 1) == VG_COLOR_TRACK_HUMAN, "CAM2's person at 13:03");
    /* Main, chosen for CAM1 (the chosen tile): its main stream again. */
    play_pick("Auto (", "Main");
    psettle(300);
    CHECK(!strcmp(btn_text("Main"), "Main " LV_SYMBOL_DOWN) && tl_pixel(AT(13, 0, 1), 0) == VG_COLOR_REC,
          "CAM1 on Main: its main stream's recording full");
    play_pick("Main", "Sub");
    play_pick("Sub", "Auto");
    CHECK(!strcmp(btn_text("Auto ("), "Auto (sub) " LV_SYMBOL_DOWN), "back to Auto: sub");
    /* CAM2's track's number chooses its tile. */
    click_at(VG_SPACE_SM + UI_PX(10), TLY0 + TLROW + UI_PX(14) / 2);
    run(100);
    play_pick("Auto (", "Main");
    psettle(200);
    CHECK(!strcmp(btn_text("Main"), "Main " LV_SYMBOL_DOWN), "CAM2 chosen from its track: Main for it");
    click_at(VG_SPACE_SM + UI_PX(10), TLY0 + UI_PX(14) / 2);
    run(100);
    CHECK(!strcmp(btn_text("Auto ("), "Auto (sub) " LV_SYMBOL_DOWN), "CAM1's track: its Auto");
    click_at(VG_SPACE_SM + UI_PX(10), TLY0 + TLROW + UI_PX(14) / 2);
    run(100);
    play_pick("Main", "Auto");
    click_at(VG_SPACE_SM + UI_PX(10), TLY0 + UI_PX(14) / 2);
    run(100);
    cal_open();
    CHECK(cal_marked("20") && cal_marked("25") && cal_marked("26") && cal_chosen("26"),
          "the calendar marks CAM2's days too, the chosen 26th still filled");
    /* A third camera (CAM3 recorded nothing; CAM4 has no camera here:
     * shots_playback has four): the same days. */
    click_obj(play_cam(3));
    psettle(300);
    CHECK(pstatus().n == 3 && cal_marked("20") && cal_marked("25") && cal_marked("26") && cal_chosen("26") &&
              !cal_marked("24"),
          "three cameras: the 20th, 25th and 26th marked, the 26th chosen and filled");
    click_obj(play_cam(3));
    psettle(300);
    CHECK(pstatus().n == 2 && cal_marked("20") && cal_marked("26"), "back to two: the same");
    seek_page(AT(14, 29, 0));
    psettle(400);
    st = pstatus();
    CHECK(st.t[0].state == UI_PLAY_T_SHOWING && st.t[1].state == UI_PLAY_T_SHOWING, "both showing at about 14:29");
    CHECK(g_fdec[1].opens >= 1 && g_fdec[1].sent > 0, "slot 1's decoder fed");
    move_to(300, 200);                          /* off the tracks: no event's pictures over them */
    psettle(150);
    shot("playback_quad");
    /* The pointer on CAM2's plate at 14:28:10: the car and the plate the
     * camera sent, over the tracks; off it, gone. */
    hover_tl(AT(14, 28, 10), 1);
    CHECK(wait_card(2000) && find("14:28:10   Plate A123BC 77", 0), "the plate's pictures over the tracks");
    shot("playback_card");
    hover_tl(AT(13, 50, 0), 1);
    psettle(200);
    CHECK(!ui_play_card_shown(), "off the event: gone");
    hover_tl(AT(14, 25, 2), 0);
    CHECK(wait_card(2000) && find("14:25:00   Person", 0), "CAM1's person too");
    move_to(300, 200);
    psettle(200);
    play_pick("24h", "1h");
    CHECK(find("1h " LV_SYMBOL_DOWN, 0), "zoom: 1h");
    shot("playback_zoom");
    play_pick("1h", "24h");

    /* The scissors: a start and an end, Save to the backup jobs. */
    lv_obj_t *ta_in = nth_of(&lv_textarea_class, 0), *ta_out = nth_of(&lv_textarea_class, 1);
    CHECK(ta_in && ta_out && !visible(ta_in) && !visible(ta_out), "the scissors' fields hidden at first");
    click_obj(pbtn(&ui_icon_pb_scissors));
    run(100);
    CHECK(ta_in && visible(ta_in) && visible(ta_out), "Scissors: a start and an end");
    click_obj(pbtn(&ui_icon_pb_save));
    CHECK(find("set the start and the end first", 1), "Save without them: said what to do");
    run(VG_DURATION_TOAST + 600);
    long long in_ms = pstatus().pos_ms;
    key(KEY_I);
    key(KEY_RIGHT);
    key(KEY_RIGHT);
    psettle(100);
    long long out_ms = pstatus().pos_ms;
    key(KEY_O);
    run(100);
    char hin[16], hout[16];
    hm_utc(in_ms, hin, sizeof hin);
    hm_utc(out_ms, hout, sizeof hout);
    CHECK(find(hin, 0) && find(hout, 0), "I, O: %s - %s in the fields", hin, hout);
    click_obj(pbtn(&ui_icon_tb_snapshot));
    CHECK(g_psnap == 1, "Snapshot: of the first tile");
    memset(&g_fb_last, 0, sizeof g_fb_last);
    click_obj(pbtn(&ui_icon_pb_save));
    CHECK(g_fb_last.n == 1 && g_fb_last.rows[0].cam == 1 &&
              g_fb_last.rows[0].from_us == (unsigned long long)in_ms * 1000 &&
              g_fb_last.rows[0].to_us == (unsigned long long)out_ms * 1000 && !strcmp(g_fb_last.dest, "sdb1"),
          "Save: start..end of CAM1 (%lld s) to the USB stick (%d rows, %s)", (out_ms - in_ms) / 1000,
          g_fb_last.n, g_fb_last.dest);
    CHECK(find("Backing up", 1) && find("to SanDisk Ultra sdb1", 1), "a toast says so");
    run(VG_DURATION_TOAST + 600);
    CHECK(!ui_popup_is_open() && ui_play_is_open(), "the page still there");
    /* Typed: Tab to the start, a time, Enter. */
    lv_obj_t *fta = NULL;
    for (int i = 0; i < 40 && (fta = focused()) && !lv_obj_check_type(fta, &lv_textarea_class); ++i) key(KEY_TAB);
    CHECK(fta && lv_obj_check_type(fta, &lv_textarea_class), "Tab reaches the start");
    if (fta) {
        lv_textarea_set_text(fta, "");
        type("142700");
        key(KEY_ENTER);
        run(100);
        key(KEY_TAB);                           /* off the end's field: the page's keys again */
        run(100);
    }
    CHECK(find("14:27:00", 0), "typed: the start at 14:27:00");
    /* Stop with a start: paused there. */
    key(KEY_SPACE);
    psettle(100);
    key(KEY_X);
    psettle(100);
    CHECK(pstatus().paused && pstatus().pos_ms == (long long)(AT(14, 27, 0) / 1000), "X (Stop): at the start (%lld)",
          pstatus().pos_ms);
    shot("playback_scissors");

    /* The sound: muted at the opening; the speaker turns the chosen
     * tile's on, the slider sets its volume. These clips have none: */
    CHECK(btn_icon_in(lv_screen_active(), &ui_icon_tb_mute) != NULL, "a muted speaker");
    src.audio = g_preal->audio;
    key(KEY_A);
    CHECK(find("No sound recorded for CAM1", 1), "A: no sound recorded, said so");
    run(VG_DURATION_TOAST + 600);
    g_psound = 1;                               /* ... from here, as if they had */
    src.audio = fake_paudio;
    psettle(200);
    click_obj(pbtn(&ui_icon_tb_mute));
    psettle(150);
    CHECK(g_pslot == 0 && btn_icon_in(lv_screen_active(), &ui_icon_audio), "the speaker: CAM1's sound on");
    lv_obj_t *vol = nth_of(&lv_slider_class, 0);
    CHECK(vol != NULL && lv_slider_get_value(vol) == 80, "the volume at 80 %%");
    if (vol) {
        lv_slider_set_value(vol, 30, LV_ANIM_OFF);
        lv_obj_send_event(vol, LV_EVENT_VALUE_CHANGED, NULL);
    }
    CHECK(g_pvol == 30, "the slider: 30 %% (%d)", g_pvol);
    click_at(VG_SPACE_SM + UI_PX(10), TLY0 + TLROW + UI_PX(14) / 2);
    psettle(150);
    CHECK(g_pslot == 1, "CAM2's tile chosen: its sound instead (%d)", g_pslot);
    click_obj(pbtn(&ui_icon_audio));
    psettle(150);
    CHECK(g_pslot == -1 && btn_icon_in(lv_screen_active(), &ui_icon_tb_mute), "the speaker again: muted");
    if (vol) {
        lv_slider_set_value(vol, 60, LV_ANIM_OFF);
        lv_obj_send_event(vol, LV_EVENT_VALUE_CHANGED, NULL);
        lv_obj_send_event(vol, LV_EVENT_RELEASED, NULL);
    }
    psettle(150);
    CHECK(g_pslot == 1 && g_pvol == 60, "a volume chosen while muted is heard (%d, %d)", g_pslot, g_pvol);
    click_at(VG_SPACE_SM + UI_PX(10), TLY0 + UI_PX(14) / 2);
    run(100);

    /* Another day: PgUp, the calendar follows. */
    key(KEY_PAGEUP);
    psettle(100);
    cal_open();
    CHECK(cal_day("25") && lv_obj_has_state(cal_day("25"), LV_STATE_CHECKED), "PgUp: the 25th");
    click_obj(cal_day("26"));
    psettle(100);
    CHECK(lv_obj_has_state(cal_day("26"), LV_STATE_CHECKED) && pstatus().pos_ms >= (long long)DAY0 * 1000,
          "the 26th clicked: played from it");

    /* Closed while zoomed: the decoder's channel back to the live view at 1x. */
    seek_page(AT(14, 29, 0));
    psettle(400);
    move_to(320, 200);
    wheel(3);
    psettle(50);
    CHECK(!zoom_is(0, 0), "a tile zoomed before closing");
    ui_page_close(ui_page_top());
    run(200);
    CHECK(!ui_play_is_open() && zoom_is(0, 0) && zoom_is(1, 0), "closed: no zoom left on the channels");
    click_text("PLAYBACK");
    psettle(300);

    /* Esc: back, the live view's decoders and tiles back. */
    key(KEY_ESC);
    run(200);
    CHECK(!ui_play_is_open() && g_tile_calls > tiles0, "Esc: closed, the live tiles placed again");
    CHECK(!g_fdec[0].open && !g_fdec[1].open, "playback's decoders closed");
    CHECK(ui_page_top() && find("MANAGEMENT", 0), "back on the main menu it came from");
    click_text("PLAYBACK");
    psettle(300);
    CHECK(ui_play_is_open() && g_pslot == -1 && btn_icon_in(lv_screen_active(), &ui_icon_tb_mute),
          "opened again: muted again");
    key(KEY_ESC);
    run(200);
    g_psound = 0;
    button(BTN_RIGHT);
    run(100);
    CHECK(!ui_page_top(), "the live view");

    /* The AI page's Play (the real bridge's hook): that camera from then. */
    ui_ai_model()->play(1, (long long)(AT(14, 29, 0) / 1000000) - 5);
    psettle(300);
    st = pstatus();
    CHECK(ui_play_is_open() && st.n == 1 && lv_obj_has_state(play_cam(2), LV_STATE_CHECKED) &&
              st.pos_ms == (long long)(AT(14, 28, 55) / 1000),
          "AI's Play: Yard at the event less pre_s (%lld)", st.pos_ms);
    key(KEY_ESC);
    run(200);
    CHECK(!ui_page_top(), "back on the live view");

    /* A plate read while a person walks by (14:30:00..14:31:30, after the
     * reference pictures: they are without them). */
    rec_pool_event(&g_ppool, 1, REC_EV_HUMAN, 1, AT(14, 30, 0));
    rec_plate_t late;
    memset(&late, 0, sizeof late);
    snprintf(late.text, sizeof late.text, "B777BB 77");
    late.conf = 94;
    rec_pool_plate(&g_ppool, 1, &late, AT(14, 30, 45));
    rec_pool_event(&g_ppool, 1, REC_EV_HUMAN, 0, AT(14, 31, 30));
    rec_pool_flush(&g_ppool);

    /* The live view's context menu: that camera, five minutes ago. */
    move_to(960, 180);                          /* CAM2's tile in 2x2 */
    button(BTN_RIGHT);
    click_text("Playback");
    psettle(300);
    st = pstatus();
    CHECK(ui_play_is_open() && st.n == 1 && lv_obj_has_state(play_cam(2), LV_STATE_CHECKED),
          "context menu Playback: CAM2");
    /* The pointer on the plate is on the person's mark too: the plate's
     * pictures, the shorter event's. */
    hover_tl(AT(14, 30, 45), 0);
    CHECK(wait_card(2000) && find("14:30:45   Plate B777BB 77", 0), "a plate inside a person's event: its pictures");
    move_to(300, 200);
    psettle(200);
    key(KEY_ESC);
    run(200);

    /* Quick playback in CAM1's tile, from its toolbar: its own decoder
     * (channel 0), the rest of the grid left live. */
    move_to(320, 180);
    run(200);
    lv_obj_t *q = icon_btn(&ui_icon_tb_quick);
    CHECK(q != NULL, "CAM1's toolbar: Quick playback");
    int opens0 = g_fdec[0].opens;
    unsigned long sent1 = g_fdec[1].sent;
    if (q) click_obj(q);
    psettle(400);
    st = pstatus();
    CHECK(!ui_play_is_open() && st.running && st.n == 1 && ui_play_source()->in_tile() == 0 &&
              st.pos_ms >= (long long)(AT(14, 27, 5) / 1000) && st.pos_ms < (long long)(AT(14, 27, 8) / 1000),
          "quick playback: CAM1 from five minutes ago, in its tile (%lld)", st.pos_ms);
    CHECK(g_fdec[0].opens > opens0 && g_fdec[0].sent > 0 && g_fdec[1].sent == sent1,
          "on CAM1's own decoder (channel 0) alone");
    CHECK(find("14:27:0", 1) != NULL, "its bar: the recorded time");
    lv_obj_t *sk = quick_seekbar();
    lv_area_t ka, ta;
    if (sk) {
        lv_obj_get_coords(lv_obj_get_parent(sk), &ka);
        lv_obj_get_coords(tile("Gate"), &ta);
    }
    CHECK(sk && ka.x1 < ta.x1 + 12 && ka.x2 > ta.x2 - 12 && ka.y2 < ta.y2 - 24 && ka.y1 > (ta.y1 + ta.y2) / 2,
          "its bar the tile's width, at the bottom above the icons' line");
    shot("quick_playback");
    /* The seekbar: the last five minutes up to now (14:27:05 .. 14:32:05);
     * a click half way plays from 14:29:35. */
    if (sk) {
        lv_obj_get_coords(sk, &ka);
        click_at((ka.x1 + ka.x2) / 2, (ka.y1 + ka.y2) / 2);
    }
    psettle(300);
    st = pstatus();
    CHECK(st.pos_ms >= (long long)(AT(14, 29, 32) / 1000) && st.pos_ms < (long long)(AT(14, 29, 42) / 1000),
          "a click half way along the seekbar: 14:29:35 (%lld)", st.pos_ms);
    shot("quick_seekbar");
    lv_obj_t *qb = icon_btn(&ui_icon_tb_back30);
    if (qb) click_obj(qb);
    psettle(300);
    st = pstatus();
    CHECK(st.pos_ms >= (long long)(AT(14, 29, 2) / 1000) && st.pos_ms < (long long)(AT(14, 29, 12) / 1000),
          "30 s back (%lld)", st.pos_ms);
    if ((qb = icon_btn(&ui_icon_tb_pause))) click_obj(qb);
    psettle(200);
    CHECK(pstatus().paused && icon_btn(&ui_icon_tb_play) && find("14:29:", 1), "paused, said on its bar");
    /* The full page takes the player over; back from it, the tile is live. */
    move_to(960, 180);
    button(BTN_RIGHT);
    click_text("Playback");
    psettle(300);
    CHECK(ui_play_is_open() && ui_play_source()->in_tile() == -1, "the page instead");
    key(KEY_ESC);
    run(300);
    CHECK(!quick_seekbar() && !find("14:29:", 1), "no quick playback bar left");
    /* Again, and closed: the decoder lent back. */
    move_to(320, 180);
    run(200);
    if ((q = icon_btn(&ui_icon_tb_quick))) click_obj(q);
    psettle(400);
    CHECK(ui_play_source()->in_tile() == 0, "quick playback again");
    if ((qb = icon_btn(&ui_icon_tb_close))) click_obj(qb);
    run(300);
    st = pstatus();
    CHECK(ui_play_source()->in_tile() == -1 && !st.running && !g_fdec[0].open && !quick_seekbar(),
          "closed: live again, its decoder given back");
    /* The keyboard: Q plays the selected tile's camera with its seekbar
     * focused, whose keys are PLAYBACK's; Esc back to the tiles, Tab to
     * it again, End live. */
    click_at(320, 180);
    run(VG_DURATION_DOUBLE_CLICK + 100);
    key(KEY_Q);
    psettle(400);
    sk = quick_seekbar();
    long long q0 = pstatus().pos_ms;
    CHECK(ui_play_source()->in_tile() == 0 && sk && focused() == sk, "Q: CAM1 plays in its tile, its seekbar focused");
    key(KEY_RIGHT);
    psettle(200);
    st = pstatus();
    CHECK(st.pos_ms >= q0 + 10000 && st.pos_ms < q0 + 14000, "Right: 10 s on (%lld)", st.pos_ms - q0);
    key_with(KEY_LEFTSHIFT, KEY_LEFT);
    psettle(200);
    st = pstatus();
    CHECK(st.pos_ms >= q0 - 50000 && st.pos_ms < q0 - 45000, "Shift+Left: a minute back (%lld)", st.pos_ms - q0);
    key(KEY_SPACE);
    psettle(200);
    CHECK(pstatus().paused && icon_btn(&ui_icon_tb_play), "Space: paused");
    key(KEY_ESC);
    run(200);
    CHECK(focused() == lv_obj_get_child(lv_screen_active(), 0) && ui_play_source()->in_tile() == 0,
          "Esc: the focus back on the tiles, still playing back");
    key(KEY_TAB);
    run(100);
    CHECK(focused() == sk, "Tab: the seekbar");
    key(KEY_END);
    run(300);
    CHECK(ui_play_source()->in_tile() == -1 && !quick_seekbar() && focused() == lv_obj_get_child(lv_screen_active(), 0),
          "End: live, the focus back on the tiles");
    ui_play_set_source(ui_play_bridge());
}

/* Lost things (AI > Lost things, ui_ai.c): the search is the job's own
 * (lost_job.c) over a made-up recording, the box's picture changing at
 * 14:27:30. */
static uint64_t g_lost_change;
static int g_lost_asked, g_lost_cam;
static void lost_cells(lost_sample_t *o, int busy)
{
    memset(o, 0, sizeof *o);
    for (int i = 0; i < LOST_G * LOST_G; ++i) {
        int x = i % LOST_G, y = i / LOST_G;
        int inside = x >= LOST_OFF && x < LOST_OFF + LOST_IN && y >= LOST_OFF && y < LOST_OFF + LOST_IN;
        o->l[i] = (uint8_t)(inside && busy ? (((x / 4 + y / 4) & 1) ? 40 : 210) : 120 + (x * 7 + y * 13) % 40);
        o->in[i] = 1;
    }
    lost_sample_finish(o);
}
static int fake_lost_sampler(int cam1, int stream, uint64_t at, uint64_t within, const lost_box_t *box, lost_sample_t *out,
                             uint64_t *key_us, unsigned *w, unsigned *h, unsigned *shrink, char *err,
                             size_t cap)
{
    (void)stream;
    (void)shrink;
    __atomic_add_fetch(&g_lost_asked, 1, __ATOMIC_SEQ_CST);
    g_lost_cam = cam1;
    if (!box || box->w <= 0) {
        snprintf(err, cap, "asked for CAM%d, box %.3f x %.3f", cam1, box ? box->w : 0, box ? box->h : 0);
        return -1;
    }
    uint64_t k = (at + 1999999) / 2000000 * 2000000;
    if (k >= at + within) k = at / 2000000 * 2000000;
    if (k < AT(13, 0, 0) || k >= AT(14, 31, 0)) return 1;
    lost_cells(out, k < g_lost_change);
    *key_us = k;
    *w = 640;
    *h = 360;
    return 0;
}

/* PLAYBACK for the screenshots: one camera, four, zoomed in, a gap, the
 * drop-downs, the scissors. */
static void shots_playback(void)
{
    play_fill();
    ui_menu_open();
    click_text("PLAYBACK");
    psettle(400);
    key(KEY_SPACE);
    seek_page(AT(14, 29, 0));
    psettle(300);
    run(VG_DURATION_TOAST + 500);               /* "no recording" said, gone */
    move_to(640, 300);
    shot("playback-1cam");
    click_obj(play_cam(2));
    click_obj(play_cam(3));
    click_obj(play_cam(4));
    psettle(400);
    seek_page(AT(14, 29, 0));
    psettle(400);
    run(VG_DURATION_TOAST + 500);
    move_to(640, 300);
    /* Here only the 26th has video, of every camera. */
    CHECK(pstatus().n == 4 && cal_marked("26") && cal_chosen("26") && !cal_marked("25"),
          "four cameras: the chosen 26th filled and outlined");
    shot("playback-4cam");
    hover_tl(AT(14, 28, 10), 1);
    wait_card(2000);
    shot("playback-card");
    move_to(640, 300);
    psettle(200);
    play_pick("All", "Motion");
    shot("playback-filter");
    key(KEY_ESC);
    run(100);
    play_pick("24h", "10m");
    psettle(200);
    run(VG_DURATION_TOAST + 500);
    shot("playback-zoom-10m");
    play_pick("10m", "24h");
    play_pick("5 of 6", "All");
    key(KEY_ESC);
    run(100);
    key(KEY_I);
    key_with(KEY_LEFTSHIFT, KEY_RIGHT);
    psettle(100);
    key(KEY_O);
    move_to(640, 300);
    psettle(100);
    shot("playback-scissors");
    seek_page(AT(13, 20, 0));
    psettle(300);
    run(VG_DURATION_TOAST + 500);
    move_to(640, 300);
    shot("playback-no-recording");
    key(KEY_ESC);
    run(200);
    button(BTN_RIGHT);
    run(200);
}

/* A 16-way tile's toolbar beside its icons and its quick playback, at
 * every UI size (the gap check). */
static void shots_quick(void)
{
    while (ui_page_top()) button(BTN_RIGHT);
    g_model.snapshot = fake_snapshot;
    g_model.snapshot_result = fake_snapshot_result;
    move_to(160, 60);
    run(200);
    shot("live-16-toolbar");
    lv_obj_t *q = icon_btn(&ui_icon_tb_quick);
    if (q) click_obj(q);
    psettle(400);
    CHECK(q && ui_play_source()->in_tile() == 0, "quick playback in CAM1's 16-way tile");
    shot("live-16-quick-playback");
    if ((q = icon_btn(&ui_icon_tb_close))) click_obj(q);
    run(300);
    g_model.snapshot = NULL;
    g_model.snapshot_result = NULL;
}

/* ---- Operation -> Logs ---------------------------------------------------------------------- */

static char g_log_dir[256];

static int fake_targets(char out[][96], int max)
{
    if (max < 1) return 0;
    snprintf(out[0], 96, "%.95s", g_log_dir);
    return 1;
}

static int logs_run(const char *const *argv, const char *input, int timeout_s, char *out, size_t cap)
{
    (void)input;
    (void)timeout_s;
    if (strcmp(argv[0], "logread")) {
        snprintf(out, cap, "%s: not found", argv[0]);
        return 127;
    }
    snprintf(out, cap,
             "Nov 26 14:20:01 nvr daemon.info vigil[812]: platform generic: display yes, decoder yes; 2 camera(s)\n"
             "Nov 26 14:20:02 nvr daemon.info vigil[812]: CAM1 192.168.1.10: online\n"
             "Nov 26 14:21:40 nvr daemon.warn vigil[812]: CAM2 192.168.1.11: no video for 10 s, 0 frames\n"
             "Nov 26 14:25:13 nvr daemon.err udhcpc[301]: sending discover failed\n"
             "Nov 26 14:30:00 nvr user.notice kernel: usb 1-1: new high-speed USB device number 2\n"
             "Nov 26 14:31:59 nvr daemon.info vigil[812]: auth: login failed from 192.168.1.66 (3 in a row)\n");
    return 0;
}

static int logs_klog(char *buf, size_t cap)
{
    snprintf(buf, cap, "<6>[    0.000000] Booting Linux on physical CPU 0x0\n<4>[   12.500000] eth0: link down\n");
    return (int)strlen(buf);
}

/* What the logs hold: alarms over the last hours of the fake clock, of
 * every kind, more than two pages; operations by a few people. */
static void logs_fill(void)
{
    logbook_clear(logs_alarms());
    logbook_clear(logs_ops());
    static const struct { int ch; const char *type; int active; const char *detail; } k_al[] = {
        { 1, "motion", 1, "" }, { 1, "motion", 0, "" }, { 2, "human", 1, "RuleEngine/People" },
        { 2, "human", 0, "" }, { 3, "offline", 1, "192.168.1.12: connection refused" },
        { 3, "offline", 0, "online" }, { 4, "rec_failed", -1, "" }, { 0, "disk_full", 1, "sda1" },
        { 0, "disk_smart", 1, "sda: warning: 8 reallocated sectors" }, { 2, "video_loss", 1, "" },
    };
    for (int i = 0; i < 130; ++i) {
        logrec_t r = { 0 };
        const int k = i % (int)(sizeof k_al / sizeof k_al[0]);
        r.time = g_now - (129 - i) * 97;
        r.ch = k_al[k].ch;
        r.active = k_al[k].active;
        snprintf(r.source, sizeof r.source, "vigild");
        snprintf(r.type, sizeof r.type, "%s", k_al[k].type);
        snprintf(r.detail, sizeof r.detail, "%s", k_al[k].detail);
        logbook_push(logs_alarms(), &r);
    }
    static const struct { const char *who, *src, *act, *detail; } k_op[] = {
        { "root", "screen", "login", "" }, { "root", "screen", "config_saved", "record: path, segment" },
        { "", "api", "login_failed", "from 192.168.1.66, 3 in a row" },
        { "", "api", "lockout", "from 192.168.1.66 refused for 2 s after 5 failed logins" },
        { "anna", "web", "login", "from 192.168.1.30" }, { "root", "api", "user_added", "vera (group user)" },
        { "root", "api", "disk_format", "sda1 as ext4" }, { "root", "screen", "logout", "" },
        { "anna", "api", "config_saved", "cameras: [2] url, name" }, { "root", "screen", "reboot", "" },
    };
    for (int i = 0; i < 70; ++i) {
        logrec_t r = { 0 };
        const int k = i % (int)(sizeof k_op / sizeof k_op[0]);
        r.time = g_now - (69 - i) * 311;
        r.active = -1;
        snprintf(r.who, sizeof r.who, "%s", k_op[k].who);
        snprintf(r.source, sizeof r.source, "%s", k_op[k].src);
        snprintf(r.type, sizeof r.type, "%s", k_op[k].act);
        snprintf(r.detail, sizeof r.detail, "%s", k_op[k].detail);
        logbook_push(logs_ops(), &r);
    }
}

static int logs_rows_shown(void)
{
    int n = 0;
    lv_obj_t *t = NULL;
    /* The table: the gridnav container whose children are the rows. */
    for (int i = 0; i < 400 && !t; ++i) {
        lv_obj_t *o = nth_of(&lv_obj_class, i);
        if (o && lv_obj_get_child_count(o) == 50 && lv_obj_check_type(lv_obj_get_child(o, 0), &lv_button_class)) t = o;
    }
    if (!t) return -1;
    for (uint32_t i = 0; i < lv_obj_get_child_count(t); ++i) n += !lv_obj_has_flag(lv_obj_get_child(t, i), LV_OBJ_FLAG_HIDDEN);
    return n;
}

static long file_lines_in(const char *dir, const char *prefix)
{
    char cmd[600];
    snprintf(cmd, sizeof cmd, "cat %s/%s* 2>/dev/null | wc -l", dir, prefix);
    FILE *p = popen(cmd, "r");
    long n = -1;
    if (p && fscanf(p, "%ld", &n) != 1) n = -1;
    if (p) pclose(p);
    return n;
}

/* The logs' source with an export target of the test's, a system log of
 * its own and the logs filled (logs_fill). */
static void logs_setup(void)
{
    static ui_logs_src_t src;
    static const sys_ops_t ops = { .run = logs_run, .klog = logs_klog };
    if (ui_logs_source() != &src) src = *ui_logs_source();
    src.export_targets = fake_targets;
    ui_logs_set_source(&src);
    snprintf(g_log_dir, sizeof g_log_dir, "%s/logs-export", g_out);
    /* An export target is at most 95 characters (fake_targets): a build
     * tree deep down exports to a short directory of its own instead. */
    if (strlen(g_log_dir) > 95) {
        const char *t = getenv("TMPDIR");
        snprintf(g_log_dir, sizeof g_log_dir, "%s/vigil-ui-logs-%d", t && *t && strlen(t) < 60 ? t : "/tmp",
                 (int)getuid());
    }
    mkdir(g_log_dir, 0755);
    char cmd[400];
    snprintf(cmd, sizeof cmd, "rm -f '%s'/vigil-*", g_log_dir);
    if (system(cmd)) {}
    sys_set_ops(&ops);
    sys_log_set_clock(fake_now);
    logs_fill();
}

static void logs_done(void)
{
    sys_set_ops(NULL);
    sys_log_set_clock(NULL);
}

/* The Logs screen's three pages, for looking at (--shots). */
static void shots_logs(void)
{
    logs_setup();
    click_text("Logs");
    shot("logs-alarms");
    click_text("Older " LV_SYMBOL_RIGHT);
    shot("logs-alarms-page2");
    click_text("Operation log");
    shot("logs-operations");
    click_text("System log");
    shot("logs-system");
    button(BTN_RIGHT);
    logs_done();
}

static void *logs_pane_open(ui_set_t *s, lv_obj_t *pane) { return ui_logs_pane_open(s, pane, UI_LOG_ALARMS); }

static void test_logs_page(void)
{
    logs_setup();

    lv_mem_monitor_t m0, m1;
    ui_menu_open();
    click_text("OPERATION");
    CHECK(find("Logs", 1), "Operation has Logs");
    click_text("Logs");
    CHECK(find("Alarm log", 0) && find("Detail", 0), "the Logs screen, on the alarm log");
    CHECK(logs_rows_shown() == 50 && find("1 - 50", 0), "a page of 50 (%d)", logs_rows_shown());
    CHECK(find("disk_smart", 0) && find("sda: warning: 8 reallocated sectors", 0), "the newest first");
    shot("logs_alarms");
    lv_mem_monitor(&m0);
    click_text("Older " LV_SYMBOL_RIGHT);
    CHECK(find("51 - 100", 0) && logs_rows_shown() == 50, "page 2");
    click_text("Older " LV_SYMBOL_RIGHT);
    CHECK(find("101 - 130 (the oldest)", 0) && logs_rows_shown() == 30, "page 3: the last 30 (%d)", logs_rows_shown());
    lv_mem_monitor(&m1);
    CHECK(m1.total_size - m1.free_size <= m0.total_size - m0.free_size + 2048,
          "paging makes no widgets: %u -> %u bytes", (unsigned)(m0.total_size - m0.free_size),
          (unsigned)(m1.total_size - m1.free_size));
    click_text("Newer");
    CHECK(find("51 - 100", 0), "back a page");

    /* Filters: a type, a channel, the text. */
    lv_obj_t *type = nth_of(&lv_dropdown_class, 1), *chan = pick_near("Channel");
    CHECK(chan && find_in(chan, "All", 0) && find_in(chan, "4", 0) && !find_in(chan, "CAM", 1),
          "the channels as their numbers, after All");
    dd_pick_text(type, "offline");
    lv_obj_send_event(type, LV_EVENT_VALUE_CHANGED, NULL);
    run(50);
    CHECK(find("1 - 26 (the oldest)", 0) && find("offline", 0), "offline only: 26 (from 1)");
    pick(chan, 4);
    CHECK(find("No entries match.", 0), "offline on channel 4: none");
    pick(chan, 3);
    CHECK(find("1 - 26 (the oldest)", 0), "channel 3: all of them");
    dd_pick(type, 0);
    pick(chan, 0);
    lv_obj_t *search = textarea(0);
    if (search) {
        lv_textarea_set_text(search, "REALLOCATED");
        lv_obj_send_event(search, LV_EVENT_READY, NULL);
        run(50);
    }
    CHECK(find("1 - 13 (the oldest)", 0), "text, any case: 13");
    shot("logs_alarms_search");
    if (search) {
        lv_textarea_set_text(search, "");
        run(700);                                   /* the search follows the typing */
    }
    CHECK(find("1 - 50", 0), "the search cleared");

    /* An entry, whole: Enter on a row from the keyboard. */
    lv_obj_t *t = NULL;
    for (int i = 0; i < 400 && !t; ++i) {
        lv_obj_t *o = nth_of(&lv_obj_class, i);
        if (o && lv_obj_get_child_count(o) == 50 && lv_obj_check_type(lv_obj_get_child(o, 0), &lv_button_class)) t = o;
    }
    if (pipe(g_kbd) == 0) {                     /* a keyboard, for this */
        fcntl(g_kbd[0], F_SETFL, O_NONBLOCK);
        input_evdev_attach_keyboard(g_kbd[0], "test keyboard");
    }
    run(50);
    if (t) {
        lv_group_focus_obj(t);                  /* the newest row */
        key(KEY_DOWN);                          /* the next one */
        key(KEY_ENTER);
    }
    CHECK(ui_popup_is_open() && find("Alarm", 0) && find("sda: warning: 8 reallocated sectors", 0),
          "Enter on a row: the entry");
    shot("logs_entry");
    key(KEY_ENTER);                             /* Close has the focus */
    CHECK(!ui_popup_is_open(), "closed");
    close(g_kbd[1]);
    g_kbd[1] = -1;
    run(200);

    /* Export: every page, to the disk chosen (the button: Operation's list
     * has an Export too). */
    click_btn("Export");
    CHECK(ui_popup_is_open() && find("Export", 0), "export: where to");
    char csv[300];
    snprintf(csv, sizeof csv, "CSV  %s", g_log_dir);
    click_text(csv);
    run(2500);
    for (int i = 0; i < 40 && file_lines_in(g_log_dir, "vigil-alarms-") != 131; ++i) run(100);  /* written by a thread */
    CHECK(file_lines_in(g_log_dir, "vigil-alarms-") == 131, "exported: a header and 130 entries (%ld)",
          file_lines_in(g_log_dir, "vigil-alarms-"));
    /* the export's toast comes when its job ends, maybe after quiet(): gone
     * before the shots */
    quiet();
    for (int i = 0; i < 50 && find("exported to", 1); ++i) run(200);
    logs_fill();                                /* without the export's own entry (the real clock's) */

    click_text("Operation log");
    CHECK(find("Action", 0) && find("1 - 50", 0), "the operation log");
    CHECK(find("lockout", 0) || find("reboot", 0), "its entries");
    shot("logs_operations");
    dd_pick(nth_of(&lv_dropdown_class, 2), 3);      /* from: api */
    CHECK(find("1 - 35 (the oldest)", 0), "from the API: 35");

    click_text("System log");
    CHECK(find("Message", 0) && find("sending discover failed", 0) && find("udhcpc", 0), "the system log");
    shot("logs_system");
    dd_pick(nth_of(&lv_dropdown_class, 2), 1);      /* errors */
    CHECK(find("1 - 1 (the oldest)", 0) && find("sending discover failed", 0), "errors only");
    dd_pick(nth_of(&lv_dropdown_class, 1), 1);      /* the kernel's */
    dd_pick(nth_of(&lv_dropdown_class, 2), 0);
    CHECK(find("eth0: link down", 0) && find("Booting Linux on physical CPU 0x0", 0), "dmesg");

    button(BTN_RIGHT);
    button(BTN_RIGHT);
    CHECK(!ui_page_top() && !ui_popup_is_open(), "back on the live view");

    /* The three logs as one entry of another settings screen (Operation's
     * list): the buttons on top switch the log. */
    logs_fill();
    static const ui_set_item_t items[] = { { "Logs", NULL, logs_pane_open, NULL, NULL, NULL, ui_logs_pane_close } };
    ui_settings_open("Operation", items, 1, 0);
    run(100);
    CHECK(find("Channel", 0) && find("1 - 50", 0), "one entry: the alarm log first");
    click_text("Operation log");
    CHECK(find("Action", 0) && find("1 - 50", 0) && !find("Channel", 0), "its button: the operation log");
    click_text("System log");
    CHECK(find("Message", 0) && find("sending discover failed", 0), "and the system log");
    button(BTN_RIGHT);
    CHECK(!ui_page_top(), "closed");
    logs_done();
}

static int greyed(lv_obj_t *o) { return o && lv_obj_has_state(o, LV_STATE_DISABLED); }

/* ---- AI: the detection core with a fake camera, the search and counts faked ---------------- */

static det_set_t g_fd_set, g_fd_last;
static int       g_fd_stubborn, g_fd_writes;
static ui_ai_t   g_fai;
static int       g_play_ch = -1;
static long long g_play_t;

static det_caps_t fd_caps(void)
{
    det_caps_t c;
    memset(&c, 0, sizeof c);
    c.supported = c.switchable = CH_EV_MOTION | CH_EV_HUMAN | CH_EV_VEHICLE | CH_EV_LINE | CH_EV_INTRUSION;
    c.sensitive = CH_EV_MOTION | CH_EV_HUMAN;
    for (int k = 0; k < DET_KINDS; ++k) c.sens_step[k] = 1;
    c.sens_step[0] = 20;
    c.sens_step[1] = 50;
    c.cols = 22;
    c.rows = 18;
    c.max_lines = c.max_fields = 4;
    c.max_shapes = 4;
    c.line_dir = 1;
    c.field_pts = 8;
    c.siren = c.repeat = c.light = c.traces = 1;
    c.n_sounds = 2;
    c.sounds[0] = (det_sound_t){ 520, "Please leave" };
    c.sounds[1] = (det_sound_t){ 529, "Howl" };
    return c;
}

static void fd_reset(void)
{
    memset(&g_fd_set, 0, sizeof g_fd_set);
    for (int k = 0; k < DET_KINDS; ++k) g_fd_set.sens[k] = -1;
    g_fd_set.enabled = CH_EV_MOTION | CH_EV_HUMAN | CH_EV_LINE;
    g_fd_set.sens[0] = 60;
    g_fd_set.sens[1] = 50;
    for (int r = 6; r < 18; ++r) g_fd_set.grid[r] = 0x3FFFFF;
    g_fd_set.n_lines = 1;
    g_fd_set.lines[0] = (det_line_t){ { 1000, 6000 }, { 9000, 6600 }, DET_DIR_AB };
    g_fd_set.alarm = (det_alarm_t){ .sound = 520, .light = 1 };
    g_fd_stubborn = g_fd_writes = 0;
}

static int fd_read(const det_camera_t *cam, int ch, const volatile int *quit, det_caps_t *caps, det_set_t *set,
                   char *err, size_t cap)
{
    (void)ch, (void)quit;
    if (cam_is(&cam->addr, "netip")) {
        snprintf(err, cap, "the camera has no detection settings over NETIP (no Detect configuration)");
        return 1;
    }
    *caps = fd_caps();
    *set = g_fd_set;
    return 0;
}

static int fd_write(const det_camera_t *cam, int ch, const volatile int *quit, const det_set_t *want, char *err,
                    size_t cap)
{
    (void)cam, (void)ch, (void)quit, (void)err, (void)cap;
    ++g_fd_writes;
    g_fd_last = *want;
    if (!g_fd_stubborn) g_fd_set = *want;
    return 0;
}

static const det_ops_t k_fdet = { fd_read, fd_write };

/* The camera's own JPEG is 4:4:0 (the NETIP fake's test card), which
 * TJpgDec cannot take; the decoder's is 4:2:0, as jpeg_enc.c writes. */
static int g_fake_jpeg_nvr;
/* Channels 90..94 stand for the pictures a camera sent with its
 * detections (fake_ai_picture): a car, its plate, a person, the crop,
 * the plate's own picture. */
static const char *const k_ai_jpegs[] = { VIGIL_TEST_DATA "/ai_car_640x360.jpg", VIGIL_TEST_DATA "/ai_plate_200x60.jpg",
                                          VIGIL_TEST_DATA "/ai_person_640x360.jpg",
                                          VIGIL_TEST_DATA "/ai_person_90x200.jpg",
                                          VIGIL_TEST_DATA "/ai_plate_128x64.jpg" };
static int fake_jpeg(int ch, int nvr, unsigned char **jpeg, size_t *len)
{
    if (ch >= 90 && ch <= 94 && nvr) return -1;
    if (!(ch >= 90 && ch <= 94)) g_fake_jpeg_nvr += nvr;
    FILE *f = fopen(ch >= 90 && ch <= 94 ? k_ai_jpegs[ch - 90]
                    : nvr ? VIGIL_TEST_DATA "/snapshot_640x360_420.jpg" : VIGIL_TEST_DATA "/snapshot_640x360.jpg", "rb");
    if (!f) return -1;
    *jpeg = malloc(65536);
    *len = *jpeg ? fread(*jpeg, 1, 65536, f) : 0;
    fclose(f);
    return *len > 0 ? 0 : -1;
}

/* An event's picture: the same test card; a detection's (img:<id>:f|t),
 * detection 1 a person's, 2 a car's (fake_jpeg's channels 90..93). */
static uint32_t g_fai_pic_wait;         /* g_ms when one was last not there yet */
static char     g_fai_rec[16][48];      /* the recording's pictures asked for ("rec:" keys) */
static int      g_fai_rec_n;
static int fake_ai_picture_of(const char *key, int w, int h, ui_pic_t *out)
{
    const ui_ai_t *real = ui_ai_model();
    unsigned long long id;
    char which, k[24];
    if (!strncmp(key, "rec:", 4)) {
        int i = 0;
        while (i < g_fai_rec_n && strcmp(g_fai_rec[i], key)) ++i;
        if (i == g_fai_rec_n && i < 16) snprintf(g_fai_rec[g_fai_rec_n++], sizeof g_fai_rec[0], "%s", key);
    }
    if (sscanf(key, "img:%llu:%c", &id, &which) == 2) {
        snprintf(k, sizeof k, "live:%d", which == 'p' ? 94 : (id % 10 == 1 ? 92 : 90) + (which == 't'));
        return real->picture(k, w, h, out);
    }
    return real->picture(strncmp(key, "live:", 5) ? "live:9" : key, w, h, out);
}
/* The recording's picture of camera `cam`, `ago` s ago, was asked for. */
static int fai_rec(int ago, int cam)
{
    for (int i = 0; i < g_fai_rec_n; ++i) {
        int c;
        long long t;
        char box[12];
        if (sscanf(g_fai_rec[i], "rec:%d:%lld:%11s", &c, &t, box) == 3 && c == cam && !strcmp(box, "all") &&
            llabs((long long)g_now - ago - t) <= 5)
            return 1;
    }
    return 0;
}
static int fake_ai_picture(const char *key, int w, int h, ui_pic_t *out)
{
    int rc = fake_ai_picture_of(key, w, h, out);
    if (rc == 0) g_fai_pic_wait = g_ms;
    return rc;
}

/* What an AI page shows comes from workers, in real time: settled once it
 * says `says` (NULL: nothing to wait for) and no picture has been waited
 * for in a while; 10 s at most. A shot of one taken sooner is of a page
 * still loading, on a slow machine or a fast one. */
static void ai_settle(const char *says)
{
    uint32_t since = g_ms;
    for (int t = 0; t < 1000 && g_ms - since < 1000; ++t) {
        usleep(10000);
        run(50);
        if (says && !find(says, 1)) since = g_ms;
        else if (g_fai_pic_wait > since) since = g_fai_pic_wait;
    }
    CHECK(!says || find(says, 1), "settled: \"%s\" on the page", says ? says : "");
}

/* What the camera said of those two detections. */
static int fake_ai_image(unsigned long long id, ui_ai_image_t *o)
{
    memset(o, 0, sizeof *o);
    o->id = id;
    o->pics = UI_AI_PIC_FULL | UI_AI_PIC_TARGET;
    o->full_w = 640;
    o->full_h = 360;
    o->conf = -1;
    if (id % 10 == 1) {
        o->time_ms = ((long long)g_now - 60) * 1000;
        o->cam = 1;
        o->type = 2;
        o->target_w = 90;
        o->target_h = 200;
        o->box_x = 285, o->box_y = 110, o->box_w = 70, o->box_h = 190;
        o->conf = 88;
        snprintf(o->object, sizeof o->object, "person-7");
        snprintf(o->detect, sizeof o->detect, "HumanDetection");
        return 0;
    }
    if (id % 10 == 2) {
        o->time_ms = ((long long)g_now - 120) * 1000;
        o->cam = 2;
        o->type = 12;
        o->pics |= UI_AI_PIC_PLATE;
        o->target_w = 200;
        o->target_h = 60;
        o->box_x = 270, o->box_y = 255, o->box_w = 100, o->box_h = 30;
        o->conf = 94;
        snprintf(o->color, sizeof o->color, "blue");
        snprintf(o->plate, sizeof o->plate, "A123BC 77");
        snprintf(o->object, sizeof o->object, "track-0001");
        snprintf(o->detect, sizeof o->detect, "VehicleDetection");
        return 0;
    }
    return -1;
}

/* Nine events of the fake day (2026-11-26, the clock 14:32:05 UTC). */
static int fake_ai_search(uint64_t cams, unsigned types, long long from, long long to, ui_ai_event_t *out, int max)
{
    /* Face search's faces to pick from: three faces, their pictures the person's */
    if (types == 1u << 3) {
        int n = 0;
        for (int i = 0; i < 3 && n < max; ++i, ++n) {
            memset(&out[n], 0, sizeof out[n]);
            out[n].time = (long long)g_now - 600 - i * 3600;
            out[n].cam = 1 + i % 2;
            out[n].type = 3;
            out[n].recorded = 1;
            out[n].img = 20261126000001ull + 10 * (unsigned)i;
            out[n].img_pics = UI_AI_PIC_FULL | UI_AI_PIC_TARGET;
        }
        return n;
    }
    static const struct { int ago, cam, type, dur, rec, log; const char *snap; } E[] = {
        { 60, 1, 2, 4000, 1, 0, "ch01_20261126-143105-000_human.jpg" }, { 300, 1, 1, 12000, 1, 0, "" },
        { 900, 2, 4, 3000, 1, 0, "ch02_20261126-141705-000_vehicle.jpg" }, { 1500, 1, 5, 0, 1, 0, "" },
        { 2400, 2, 1, 8000, 0, 0, "" }, { 3300, 1, 6, 6000, 1, 0, "" }, { 4000, 2, 2, 2000, 1, 0, "" },
        { 5000, 1, 7, 0, 0, 1, "" }, { 7000, 2, 4, 5000, 1, 0, "" },
    };
    int n = 0;
    for (size_t i = 0; i < sizeof E / sizeof E[0]; ++i) {
        long long t = (long long)g_now - E[i].ago;
        if (t < from || t >= to || (cams && !(cams & (1ull << (E[i].cam - 1)))) || (types && !(types & (1u << E[i].type))))
            continue;
        if (n < max) {
            ui_ai_event_t *o = &out[n];
            memset(o, 0, sizeof *o);
            o->time = t;
            o->dur_ms = (unsigned)E[i].dur;
            o->cam = E[i].cam;
            o->type = E[i].type;
            o->recorded = E[i].rec;
            o->from_log = E[i].log;
            snprintf(o->snapshot, sizeof o->snapshot, "%s", E[i].snap);
            if (i == 0) {                       /* the person: the camera sent its pictures */
                o->img = 20261126000001ull;
                o->img_pics = UI_AI_PIC_FULL | UI_AI_PIC_TARGET;
            }
        }
        ++n;
    }
    return n;
}

/* The same, with the boxes: the person (event 0) was in the top left
 * quarter of CAM1's picture, the motion (event 1) at its bottom right;
 * the rest had none. */
static ui_ai_area_t g_fai_area;
static int g_fai_area_n;
static int fake_ai_search_area(uint64_t cams, unsigned types, long long from, long long to, const ui_ai_area_t *area,
                               ui_ai_event_t *out, int max)
{
    ui_ai_event_t all[16];
    int n = fake_ai_search(cams, types, from, to, all, 16), k = 0;
    if (area) {
        g_fai_area = *area;
        ++g_fai_area_n;
    }
    for (int i = 0; i < n && i < 16; ++i) {
        long long ago = (long long)g_now - all[i].time;
        float bx = ago == 60 ? 0.1f : ago == 300 ? 0.7f : -1, by = bx;
        if (area && !(bx >= 0 && bx < area->x + area->w && bx + 0.2f > area->x && by < area->y + area->h &&
                      by + 0.2f > area->y))
            continue;
        if (k < max) out[k] = all[i];
        ++k;
    }
    return k;
}

/* CAM1's activity, as a day's looks: a doorway the people come out of
 * (the top left, the busiest), the path they walk down to the bottom
 * right, and a bush the wind moves (motion only); CAM2 nothing; with
 * g_fai_heat_nodisk, no recording disk (nothing kept). */
static int g_fai_heat_kind = -1, g_fai_heat_nodisk;
static int fake_ai_heatmap(int ch, long long from, long long to, int kind, unsigned *cells)
{
    (void)from;
    (void)to;
    g_fai_heat_kind = kind;
    memset(cells, 0, sizeof(unsigned) * UI_AI_HEAT_W * UI_AI_HEAT_H);
    if (g_fai_heat_nodisk) return 0;
    if (ch != 0) return 1;
    for (int y = 0; y < UI_AI_HEAT_H; ++y)
        for (int x = 0; x < UI_AI_HEAT_W; ++x) {
            float dx = x - 6.0f, dy = y - 4.0f;
            float door = 420 * expf(-(dx * dx + dy * dy) / 5.0f);
            /* the path: from the door to (28, 15) */
            float px = 22, py = 11, ux = x - 6.0f, uy = y - 4.0f;
            float u = (ux * px + uy * py) / (px * px + py * py);
            u = u < 0 ? 0 : u > 1 ? 1 : u;
            float ex = ux - u * px, ey = uy - u * py;
            float path = 140 * expf(-(ex * ex + ey * ey) / 2.5f);
            float bx = x - 25.0f, by = y - 4.0f;
            float bush = 90 * expf(-(bx * bx + by * by) / 6.0f);
            float people = door + path, motion = people * 0.8f + bush;
            float v = kind == UI_AI_HEAT_MOTION ? motion : kind == UI_AI_HEAT_PEOPLE ? people
                    : kind == UI_AI_HEAT_VEHICLES ? 0 : people + motion;
            cells[y * UI_AI_HEAT_W + x] = (unsigned)(v + 0.5f);
        }
    return 1;
}

/* Licence plates of the fake day, as cameras wrote them (Cyrillic, one
 * Latin), matched and drawn as the bridge does (plate_match; drawn as written). */
static int fake_ai_plates(uint64_t cams, const char *match, long long from, long long to, ui_ai_plate_t *out, int max)
{
    static const struct { int ago, cam; const char *text, *cc; int conf, rec; const char *snap; } P[] = {
        { 120, 2, "\xd0\x90" "123" "\xd0\x92\xd0\xa1" " 77", "RU", 94, 1, "ch02_20261126-143005-000_plate.jpg" },
        { 700, 1, "\xd0\x9a" "777" "\xd0\x9e\xd0\x9e" " 99", "RU", 88, 1, "" },
        { 1300, 2, "A123BC 750", "", -1, 0, "" },
        { 2000, 2, "\xd0\x95" "001" "\xd0\x9a\xd0\xa5" " 197", "RU", 90, 1, "ch02_20261126-135845-000_plate.jpg" },
        { 3600, 1, "\xd0\x9c" "456" "\xd0\xa0\xd0\xa2" " 50", "RU", 79, 1, "" },
        { 5400, 2, "\xd0\xa2" "321" "\xd0\xa3\xd0\xa5" " 777", "RU", 97, 1, "" },
    };
    int n = 0;
    for (size_t i = 0; i < sizeof P / sizeof P[0]; ++i) {
        long long t = (long long)g_now - P[i].ago;
        if (t < from || t >= to || (cams && !(cams & (1u << (P[i].cam - 1)))) || !plate_match(P[i].text, match))
            continue;
        if (n < max) {
            ui_ai_plate_t *o = &out[n];
            memset(o, 0, sizeof *o);
            o->time = t;
            o->cam = P[i].cam;
            schema_clean_text(P[i].text, o->plate, sizeof o->plate);
            snprintf(o->country, sizeof o->country, "%s", P[i].cc);
            o->conf = P[i].conf;
            o->recorded = P[i].rec;
            snprintf(o->snapshot, sizeof o->snapshot, "%s", P[i].snap);
            if (i == 0) {                       /* the car and its plate, as the camera sent them */
                o->img = 20261126000002ull;
                o->img_pics = UI_AI_PIC_FULL | UI_AI_PIC_TARGET | UI_AI_PIC_PLATE;
            }
        }
        ++n;
    }
    return n;
}

/* A slow store: the count takes this long, on the jobs' worker (ms of real time). */
static volatile int g_fai_slow_ms;

static int fake_ai_stats(uint64_t cams, long long from, long long to, int bucket_s, ui_ai_stats_t *st)
{
    for (int i = 0; i < g_fai_slow_ms / 10; ++i) {
        struct timespec ts = { 0, 10 * 1000000L };
        nanosleep(&ts, NULL);
    }
    memset(st, 0, sizeof *st);
    st->bucket_s = bucket_s;
    int n = (int)((to - from + bucket_s - 1) / bucket_s);
    if (n > UI_AI_BUCKETS) n = UI_AI_BUCKETS;
    st->n_buckets = n;
    for (int b = 0; b <= n; ++b) st->start[b] = from + (long long)b * bucket_s;
    for (int b = 0; b < n; ++b) {
        for (int cam = 1; cam <= 2; ++cam) {
            if (cams && !(cams & (1ull << (cam - 1)))) continue;
            unsigned m = (unsigned)((b * 7 + cam * 3) % 11), p = (unsigned)((b * 5 + cam) % 6), v = (unsigned)(b % 4),
                     l = (unsigned)(b % 3 == 0);
            st->by_bucket[b][1] += m;
            st->by_bucket[b][2] += p;
            st->by_bucket[b][4] += v;
            st->by_bucket[b][5] += l;
            st->by_cam[cam][1] += m;
            st->by_cam[cam][2] += p;
            st->by_cam[cam][4] += v;
            st->by_cam[cam][5] += l;
            if (l) {
                time_t bt = (time_t)st->start[b];
                struct tm tm;
                localtime_r(&bt, &tm);
                st->by_hod[tm.tm_hour][5] += l;
            }
        }
    }
    for (int cam = 1; cam <= UI_AI_CAMS; ++cam)
        for (int t = 0; t < UI_BAK_EV_TYPES; ++t) {
            st->total[t] += st->by_cam[cam][t];
            st->events += st->by_cam[cam][t];
        }
    return 0;
}

static void fake_play(int ch, long long t)
{
    g_play_ch = ch;
    g_play_t = t;
}

/* Lost things: the moment stepped, a box drawn, 3 hours searched, the
 * change played in PLAYBACK. */
static uint32_t g_lf_px[64 * 36];
static int g_lf_asked;
static long long g_lf_t;
static int g_lf_cam;
static int fake_frame_ask(int cam, long long t, int w, int h)
{
    g_lf_cam = cam;
    (void)w;
    (void)h;
    g_lf_t = t;
    return ++g_lf_asked;
}
static int fake_frame_get(int id, ui_pic_t *out, char *why, size_t cap)
{
    if (id != g_lf_asked) return -1;
    if (g_lf_t < (long long)(AT(13, 0, 0) / 1000000)) {
        snprintf(why, cap, "nothing recorded then");
        return -1;
    }
    for (int i = 0; i < 64 * 36; ++i) g_lf_px[i] = 0xFF000000u | (uint32_t)((i % 64) * 3 << 16) | (uint32_t)((i / 64) * 6 << 8);
    *out = (ui_pic_t){ 64, 36, g_lf_px };
    return 1;
}
static void fake_frame_drop(void) {}
static int fake_spans(int cam, long long from, long long to, long long *out, int max)
{
    (void)cam;
    (void)from;
    (void)to;
    if (max < 2) return 0;
    out[0] = (long long)(AT(13, 0, 0) / 1000000);
    out[1] = (long long)(AT(13, 5, 0) / 1000000);
    out[2] = (long long)(AT(14, 26, 0) / 1000000);
    out[3] = (long long)(AT(14, 31, 0) / 1000000);
    return 2;
}

static void test_ai_lost(void)
{
    play_fill();
    ui_play_set_source(ui_play_bridge());
    const ui_ai_t *real = ui_ai_model();
    g_fai.frame_ask = fake_frame_ask;
    g_fai.frame_get = fake_frame_get;
    g_fai.frame_drop = fake_frame_drop;
    g_fai.spans = fake_spans;
    g_fai.lost_start = real->lost_start;
    g_fai.lost_status = real->lost_status;
    g_fai.lost_cancel = real->lost_cancel;
    g_fai.play = real->play;
    g_lost_change = AT(14, 27, 30);
    lost_job_set_sampler(fake_lost_sampler);
    while (ui_page_top()) button(BTN_RIGHT);
    run(200);
    ui_menu_open();
    click_text("AI");
    click_text("Lost things");
    run(300);
    int ch = -1;
    CHECK(find("Lost things", 0) && find("drag a box round it", 1), "AI > Lost things");
    psettle(400);
    CHECK(g_lf_asked > 0 && llabs(g_lf_t - ((long long)g_now - 3600)) <= 5, "first the picture of an hour ago (%lld)",
          g_lf_t - (long long)g_now);
    lv_obj_t *go = find(TR(S_SEARCH), 0);
    CHECK(go && lv_obj_has_state(lv_obj_get_parent(go), LV_STATE_DISABLED), "no box yet: no search");
    /* another camera, and back: its picture asked for */
    int cam0 = g_lf_cam;
    click_text(cam0 == 2 ? "1" : "2");
    psettle(500);
    CHECK(g_lf_cam == (cam0 == 2 ? 1 : 2), "another camera's square: its picture (CAM%d, was CAM%d)", g_lf_cam, cam0);
    char sq[8];
    snprintf(sq, sizeof sq, "%d", cam0);
    click_text(sq);
    psettle(500);
    CHECK(g_lf_cam == cam0, "and back (CAM%d)", g_lf_cam);
    /* a step: the picture asked again, a moment later */
    int asked = g_lf_asked;
    long long t0 = g_lf_t;
    click_text("+1m");
    psettle(500);
    CHECK(g_lf_asked == asked + 1 && g_lf_t == t0 + 60, "+1m: the next picture (%d, %lld)", g_lf_asked - asked,
          g_lf_t - t0);
    lv_area_t pa, ba;
    CHECK(ui_ai_lost_areas(&pa, &ba) == 0, "the picture and the day on the screen");
    /* the day: a click at 14:28 */
    click_at(ba.x1 + (int)((long long)lv_area_get_width(&ba) * (14 * 3600 + 28 * 60) / 86400), (ba.y1 + ba.y2) / 2);
    psettle(400);
    /* a pixel of the day is minutes: within one of it */
    long long px_s = 86400 / lv_area_get_width(&ba) + 1;
    CHECK(llabs(g_lf_t - (long long)(AT(14, 28, 0) / 1000000)) <= px_s, "a click on the day: 14:28 (%lld, a pixel %lld s)",
          g_lf_t - (long long)(AT(14, 28, 0) / 1000000), px_s);
    /* back before the change, and the box */
    click_at(ba.x1 + (int)((long long)lv_area_get_width(&ba) * (13 * 3600 + 2 * 60) / 86400), (ba.y1 + ba.y2) / 2);
    psettle(400);
    int w = lv_area_get_width(&pa), h = lv_area_get_height(&pa);
    drag(pa.x1 + w / 3, pa.y1 + h / 3, pa.x1 + w / 2, pa.y1 + h / 2);
    run(200);
    CHECK(!lv_obj_has_state(lv_obj_get_parent(find(TR(S_SEARCH), 0)), LV_STATE_DISABLED), "the box drawn: Search");
    CHECK(w >= W / 2, "the picture has the page: %d of %d wide", w, W);
    shot("ai_lost");
    int nd = 0;
    lv_obj_t *way = nth_of_in(lv_screen_active(), &lv_dropdown_class, 0, &nd);
    nd = 0;
    lv_obj_t *len = nth_of_in(lv_screen_active(), &lv_dropdown_class, 1, &nd);
    CHECK(way && len, "which way, how long: two drop-downs");
    dd_pick(way, 0);                            /* After */
    dd_pick(len, 1);                            /* 3 hours */
    click_btn(TR(S_SEARCH));
    int ok = 0;
    for (int i = 0; i < 200 && !ok; ++i) {
        psettle(50);
        ok = find("change found", 1) || find("changes found", 1) || find("no change", 1) || find("failed", 1);
    }
    CHECK(find("1 change found", 1) != NULL, "the search: one change");
    lost_status_t st;
    lost_job_status(&st);
    CHECK(st.req.from_us == st.req.at_us && st.req.to_us <= st.req.at_us + 3 * 3600 * 1000000ull &&
              st.req.to_us > st.req.at_us, "3 hours from the picture, no later than now (%lld s)",
          (long long)(st.req.to_us - st.req.from_us) / 1000000);
    CHECK(st.state == LOST_DONE && st.n_cand == 1 && st.cand[0].kind == LOST_GONE && st.cand[0].after_us == AT(14, 27, 30) &&
              st.req.box.x > 0.3f && st.req.box.x < 0.36f && st.req.box.w > 0.14f && st.req.box.w < 0.2f,
          "the job's: gone at 14:27:30, the box a third in (%.3f %.3f)", st.req.box.x, st.req.box.w);
    ch = st.req.cam1 - 1;
    CHECK(find("Gone", 1) != NULL, "a row: Gone");
    ai_settle("Gone");
    shot("ai_lost_found");
    /* Play: PLAYBACK, open under it, there */
    click_btn("Play");
    psettle(600);
    ui_play_status_t ps = pstatus();
    CHECK(ui_play_is_open() && ps.n >= 1 && ps.pos_ms >= (long long)(AT(14, 27, 20) / 1000) &&
              ps.pos_ms < (long long)(AT(14, 27, 30) / 1000) && !ps.paused,
          "Play: PLAYBACK, CAM%d from just before (%lld s)", ch + 1,
          ps.pos_ms / 1000 - (long long)(AT(14, 27, 30) / 1000000));
    while (ui_page_top()) button(BTN_RIGHT);
    run(200);
    /* 36 cameras: their squares wrap, the picture gives way, and the day
     * and its steps are still on the screen */
    int ch0 = g_channels;
    g_channels = g_model.channels = 36;
    run(500);
    ui_menu_open();
    click_text("AI");
    click_text("Lost things");
    psettle(500);
    lv_obj_t *step = find("+10m", 0);
    lv_area_t sa = { 0, 0, 0, 0 };
    if (step) lv_obj_get_coords(step, &sa);
    CHECK(find("36", 0) && lv_obj_is_visible(find("36", 0)), "36 cameras: the last one's square on the screen");
    CHECK(ui_ai_lost_areas(&pa, &ba) == 0 && sa.y2 > ba.y2 && sa.y2 < H - 4 && lv_area_get_width(&pa) >= W / 2,
          "36 cameras: picture %d wide, the steps end at %d of %d", lv_area_get_width(&pa), sa.y2, H);
    ai_settle("Gone");
    shot("ai_lost36");
    while (ui_page_top()) button(BTN_RIGHT);
    g_channels = g_model.channels = ch0;
    run(500);
    lost_job_stop();
    lost_job_set_sampler(NULL);
    g_fai.play = NULL;
}

/* A picker of 36 cameras in `o`, whatever stands after them ("All"). */
static lv_obj_t *pick36(lv_obj_t *o)
{
    if (lv_obj_has_flag(o, UI_FLAG_ARROWS) && lv_obj_get_child_count(o) >= 36 && find_in(o, "36", 0)) return o;
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *r = pick36(lv_obj_get_child(o, (int32_t)i));
        if (r) return r;
    }
    return NULL;
}
static lv_obj_t *pick36_near(const char *label)
{
    lv_obj_t *r = row_with(label);
    return r ? pick36(r) : NULL;
}

/* The camera pickers with 36 cameras: on every page the last choice is
 * inside whatever holds the row, left to right (a row wider than the
 * page was cut at camera 33 on a 1280 wide screen). */
static void last_shown(const char *page, lv_obj_t *pk)
{
    lv_obj_t *o = pk ? lv_obj_get_child(pk, -1) : NULL;
    lv_area_t a = { 0, 0, 0, 0 }, b;
    const char *cut = o ? NULL : "no picker";
    if (o) {
        lv_obj_update_layout(o);
        lv_obj_get_coords(o, &a);
        for (lv_obj_t *up = lv_obj_get_parent(o); up && !cut; up = lv_obj_get_parent(up)) {
            lv_obj_get_coords(up, &b);
            if (a.x2 > b.x2 || a.x1 < b.x1) cut = "cut off";
        }
    }
    CHECK(!cut && pick_count(pk) >= 36, "36 cameras, %s: the last of %d choices %s (at %d)", page, pick_count(pk),
          cut ? cut : "", a.x2);
}

static void test_pickers_36(void)
{
    int ch0 = g_channels;
    while (ui_page_top()) button(BTN_RIGHT);
    g_channels = g_model.channels = 36;
    run(500);
    ui_ai_open(0);
    run(300);
    static const char *const AI_PAGES[] = { "Day summary", "Heatmap", "Activity", "Lost things" };
    for (int i = 0; i < 4; ++i) {
        click_text(AI_PAGES[i]);
        run(400);
        static const char *const SAYS[] = { "26 seen", "448 s", "line crossings in that time", NULL };
        ai_settle(SAYS[i]);
        last_shown(AI_PAGES[i], pick36(lv_screen_active()));
        /* the page's own content gives way: it does not scroll for it */
        static const char *const SHOT[] = { "ai_summary36", "ai_heatmap36", "ai_activity36" };
        if (i < 3) shot(SHOT[i]);
    }
    while (ui_page_top()) button(BTN_RIGHT);
    ui_storage_open(UI_STORAGE_SCHEDULE);
    run(400);
    last_shown("Schedule", pick36(lv_screen_active()));
    shot("storage_schedule36");
    while (ui_page_top()) button(BTN_RIGHT);
    ui_logs_open(UI_LOG_ALARMS);
    run(400);
    last_shown("Alarm log", pick36(lv_screen_active()));
    while (ui_page_top()) button(BTN_RIGHT);
    ui_storage_open(UI_STORAGE_NAS);
    run(400);
    click_btn(TR(S_ADD));
    dd_pick(win_type(), 2);
    last_shown("FTP, Upload video", pick36_near("Upload video"));
    last_shown("FTP, Upload snapshots", pick36_near("Upload snapshots"));
    nas_shot("storage_nas_ftp36");
    click_btn(TR(S_CANCEL));
    while (ui_page_top()) button(BTN_RIGHT);
    ui_alarm_open(UI_ALARM_CAMERAS);
    run(400);
    set_switch(switch_in_row("Motion"), 1);
    run(100);
    click_obj(btn_in(row_with("Motion"), "Actions"));
    run(200);
    last_shown("an alarm's PTZ camera", pick36_near("PTZ camera"));
    for (int i = 0; ui_page_top() && i < 6; ++i) {
        if (btn("Discard")) click_btn("Discard");
        else button(BTN_RIGHT);
        run(100);
    }
    CHECK(!ui_page_top(), "back on the live view");
    g_channels = g_model.channels = ch0;
    run(500);
}

/* The real AI bridge, its detection over a fake camera; search and counts faked. */
/* Day summary: a busy morning of camera 1, the person at the door with
 * the camera's pictures, the others with a snapshot or the recording's. */
static int g_fai_sum_ch = -1, g_fai_sum_gap = -1;
static int fake_ai_summary(int ch, long long from, long long to, int gap_s, ui_ai_tile_t *out, int max, int *events)
{
    static const struct { int ago, type, events, img, rec; const char *plate; } T[] = {
        { 30, 2, 3, 1, 1, "" },  { 200, 4, 1, 0, 1, "" },  { 260, 12, 1, 2, 1, "A123BC 77" }, { 600, 2, 1, 0, 1, "" },
        { 900, 14, 2, 0, 1, "" }, { 1300, 3, 1, 0, 1, "" }, { 1800, 2, 5, 0, 1, "" },  { 2400, 4, 2, 0, 1, "" },
        { 3000, 13, 1, 0, 0, "" }, { 3600, 2, 1, 0, 1, "" }, { 4200, 4, 1, 0, 1, "" },  { 5000, 2, 2, 0, 1, "" },
        { 6000, 2, 1, 0, 1, "" },  { 7000, 4, 1, 0, 1, "" },  { 8000, 2, 1, 0, 1, "" },  { 9000, 4, 1, 0, 1, "" },
        { 10000, 2, 1, 0, 1, "" }, { 11000, 2, 1, 0, 1, "" }, { 12000, 4, 1, 0, 1, "" }, { 13000, 2, 1, 0, 1, "" },
        { 14000, 2, 1, 0, 1, "" }, { 15000, 4, 1, 0, 1, "" }, { 16000, 2, 1, 0, 1, "" }, { 17000, 2, 1, 0, 1, "" },
        { 18000, 4, 1, 0, 1, "" }, { 19000, 2, 1, 0, 1, "" },
    };
    g_fai_sum_ch = ch;
    g_fai_sum_gap = gap_s;
    (void)to;
    int n = 0, ev = 0;
    for (int i = (int)(sizeof T / sizeof T[0]) - 1; i >= 0; --i) {
        long long t = (long long)g_now - T[i].ago;
        if (t < from || ch != 0) continue;
        ev += T[i].events;
        if (n >= max) continue;
        ui_ai_tile_t *o = &out[n++];
        memset(o, 0, sizeof *o);
        o->time = o->pic_time = t;
        o->last = t + 5;
        o->cam = 1;
        o->type = T[i].type;
        o->events = T[i].events;
        o->recorded = T[i].rec;
        o->has_box = 1;
        o->box[0] = 110, o->box[1] = 70, o->box[2] = 30, o->box[3] = 130;
        if (T[i].img) {
            o->img = (unsigned long long)T[i].img;
            o->img_pics = UI_AI_PIC_FULL | UI_AI_PIC_TARGET;
        }
        snprintf(o->plate, sizeof o->plate, "%s", T[i].plate);
    }
    if (events) *events = ev;
    return n;
}

/* Face search: a model or not; the faces like one, five of them. */
static int g_fai_faces = 0, g_fai_face_cam = -1;
static int fake_ai_face_ready(char *why, size_t cap)
{
    snprintf(why, cap, "%s", g_fai_faces ? "" : "No face embedding model on this recorder yet");
    return g_fai_faces;
}

static int fake_ai_face_search(int cam, long long time_ms, long long from, long long to, int min, ui_ai_face_t *out,
                               int max)
{
    (void)time_ms, (void)from, (void)to, (void)min;
    g_fai_face_cam = cam;
    static const int sim[] = { 1000, 712, 655, 540, 401 };
    int n = 0;
    for (int i = 0; i < 5 && n < max; ++i, ++n)
        out[n] = (ui_ai_face_t){ ((long long)g_now - 600 - i * 5000) * 1000, 1 + i % 2, sim[i], 20261126000001ull,
                                 UI_AI_PIC_FULL | UI_AI_PIC_TARGET };
    return n;
}

static void fake_ai(ui_model_t *m)
{
    fd_reset();
    det_set_ops_for_tests(&k_fdet);
    static vigil_config_t c;
    config_get(&c);
    det_camera_t cams[DET_CH_MAX];
    memset(cams, 0, sizeof cams);
    int n = c.n_cameras < DET_CH_MAX ? c.n_cameras : DET_CH_MAX;
    for (int i = 0; i < n; ++i) {
        cams[i].addr = c.cameras[i].addr;
        snprintf(cams[i].events, sizeof cams[i].events, "%s", c.cameras[i].events);
        cams[i].enabled = c.cameras[i].enabled;
    }
    det_apply(cams, n);
    ui_ai_set_jpeg(fake_jpeg);
    g_fai = *ui_ai_model();
    g_fai.picture = fake_ai_picture;
    g_fai.search = fake_ai_search;
    g_fai.search_area = fake_ai_search_area;
    g_fai.heatmap = fake_ai_heatmap;
    g_fai.plates = fake_ai_plates;
    g_fai.stats = fake_ai_stats;
    g_fai.summary = fake_ai_summary;
    g_fai.face_ready = fake_ai_face_ready;
    g_fai.face_search = fake_ai_face_search;
    g_fai.image = fake_ai_image;
    /* the questions answered in place, so each page's results are there
     * as the click returns; the jobs' worker has its own test (Activity) */
    g_fai.job_start = NULL;
    m->ai = &g_fai;
}

/* Wait (the fake clock and the workers' real time) for `text` on screen. */
static int wait_text(const char *text, int ms)
{
    for (int t = 0; t < ms; t += 50) {
        if (find(text, 1)) return 1;
        run(25);
        struct timespec ts = { 0, 25 * 1000000L };
        nanosleep(&ts, NULL);
    }
    return find(text, 1) != NULL;
}

/* A point of the picture (0..10000) on the screen. */
static void pic_xy(int px, int py, int *x, int *y)
{
    lv_area_t a;
    if (ui_det_picture_area(&a) < 0) {
        *x = *y = 0;
        return;
    }
    *x = a.x1 + (int)((long)px * (lv_area_get_width(&a) - 1) / 10000);
    *y = a.y1 + (int)((long)py * (lv_area_get_height(&a) - 1) / 10000);
}

static void pic_drag(int x0, int y0, int x1, int y1)
{
    int x, y;
    pic_xy(x0, y0, &x, &y);
    move_to(x, y);
    ev(EV_KEY, BTN_LEFT, 1);
    ev(EV_SYN, SYN_REPORT, 0);
    run(40);
    for (int k = 1; k <= 6; ++k) {
        pic_xy(x0 + (x1 - x0) * k / 6, y0 + (y1 - y0) * k / 6, &x, &y);
        move_to(x, y);
    }
    ev(EV_KEY, BTN_LEFT, 0);
    ev(EV_SYN, SYN_REPORT, 0);
    run(60);
}

static void pic_click(int px, int py)
{
    int x, y;
    pic_xy(px, py, &x, &y);
    click_at(x, y);
}

/* Save, yes, and wait for the camera's answer. */
static int ai_save_wait(const char *expect)
{
    click_btn(TR(S_SAVE));
    run(100);
    return wait_text(expect, 3000);
}

static void test_ai_pages(void)
{
    /* The decoder: a 4:2:0 JPEG made small, every pixel set; 4:4:0 refused. */
    FILE *jf = fopen(VIGIL_TEST_DATA "/snapshot_640x360_420.jpg", "rb");
    static unsigned char jb[65536];
    size_t jn = jf ? fread(jb, 1, sizeof jb, jf) : 0;
    if (jf) fclose(jf);
    uint32_t *jp = NULL;
    int jw = 0, jh = 0, holes = 0;
    CHECK(jpeg_dec_xrgb(jb, jn, 96, 54, &jp, &jw, &jh) == 0 && jw == 96 && jh == 54, "a thumbnail 96x54");
    for (int i = 0; jp && i < jw * jh; ++i) holes += !(jp[i] >> 24);
    CHECK(jp && !holes && (jp[3 * jw + 75] & 0xFF0000) > 0xC00000 && (jp[3 * jw + 75] & 0xFF) < 0x40,
          "every pixel set, the right red bar red (%06x)", jp ? (unsigned)(jp[3 * jw + 75] & 0xFFFFFF) : 0);
    free(jp);
    jf = fopen(VIGIL_TEST_DATA "/snapshot_640x360.jpg", "rb");
    jn = jf ? fread(jb, 1, sizeof jb, jf) : 0;
    if (jf) fclose(jf);
    CHECK(jpeg_dec_xrgb(jb, jn, 96, 54, &jp, &jw, &jh) < 0, "4:4:0: not taken");

    while (ui_page_top()) button(BTN_RIGHT);
    run(VG_DURATION_TOAST);
    fd_reset();
    move_to(W / 2, H - 1);
    run(300);
    click_text("Main menu");
    click_text("AI");
    CHECK(ui_page_top() && find("Event search", 0) && find("Licence plates", 0) && find("Heatmap", 0) &&
              find("Activity", 0) && !find("Detection", 0) && !find("Statistics", 0),
          "AI: Event search, Licence plates, Heatmap, Activity; no Detection");
    while (ui_page_top()) button(BTN_RIGHT);
    run(200);
    /* Detection is the camera's own setting: Channels > the camera's
     * settings > Detection (and Events > Camera events' Area links). */
    ui_camset_open(0, UI_CAMSET_DETECTION);
    run(100);
    CHECK(ui_page_top() && find("Image", 0) && find("Encode", 0) && find("OSD", 0) && find("Detection", 0),
          "IPC Settings, Detection among its sub-pages");
    CHECK(wait_text("Detects", 3000), "Gate's detection read (ONVIF: an RTSP camera)");
    CHECK(wait_text("Drag over the picture to mark", 500) && find("Motion area", 0) && find("Lines", 0) && find("Fields", 0),
          "the motion area, lines and fields can be drawn");
    CHECK(!find("Faces", 0) && find("People", 0), "faces, which this camera does not detect, are not listed");
    lv_area_t pa;
    /* The box has the room the kinds' column and the live picture under
     * the sub-pages leave it; the 640x360 picture fills it. */
    int pw = 0, ph = 0;
    CHECK(ui_det_picture_area(&pa) == 0 && (pw = lv_area_get_width(&pa)) >= 560 &&
              (ph = lv_area_get_height(&pa)) >= 315 && abs(pw * 9 - ph * 16) <= 16,
          "the camera's 640x360 picture in a 16:9 box of at least 560x315 (%dx%d)", pw, ph);
    /* The picture is the camera's: the test card's right red bar, at the top. */
    run(100);
    lv_refr_now(NULL);
    uint32_t px = g_fb[(pa.y1 + 18 * ph / 324) * W + pa.x1 + 450 * pw / 576];
    CHECK(((px >> 16) & 0xFF) > 160 && ((px >> 8) & 0xFF) < 120, "the picture's red bar is red (%06x)",
          (unsigned)(px & 0xFFFFFF));
    CHECK(g_fake_jpeg_nvr > 0, "the camera's 4:4:0 JPEG could not be decoded: the decoder's picture instead");
    shot("ai_detection");

    /* The motion area: none, then a stroke across the top row's first cells. */
    click_btn("None");
    pic_drag(100, 200, 2600, 200);              /* columns 0..5 of row 0 */
    CHECK(btn(TR(S_SAVE)) != NULL, "edits: Save is there");
    /* A line: new, dragged across the middle; its direction turned. */
    click_btn("Lines");
    click_btn("New line");
    pic_drag(1000, 5000, 9000, 5000);
    click_btn("Both ways");                     /* the new line is picked: A to B */
    CHECK(find("A to B", 1), "the new line's direction: A to B");
    /* A field: four corners, the first again closes it. */
    click_btn("Fields");
    click_btn("New field");
    pic_click(2000, 2000);
    pic_click(5000, 2000);
    pic_click(5000, 4500);
    pic_click(2000, 4500);
    pic_click(2000, 2000);
    shot("ai_shapes");
    int writes = g_fd_writes;
    CHECK(ai_save_wait("Written to CAM1 and read back"), "Save, yes: written and read back");
    CHECK(g_fd_writes == writes + 1, "one write");
    CHECK(g_fd_last.grid[0] == 0x3F && g_fd_last.grid[6] == 0 && g_fd_last.sens[0] == 60,
          "the cells: the stroke only (%#x)", (unsigned)g_fd_last.grid[0]);
    CHECK(g_fd_last.n_lines == 2 && g_fd_last.lines[1].dir == DET_DIR_AB && abs(g_fd_last.lines[1].a.y - 5000) < 80 &&
              abs(g_fd_last.lines[1].a.x - 1000) < 80 && abs(g_fd_last.lines[1].b.x - 9000) < 80,
          "the line: (%d,%d)-(%d,%d)", g_fd_last.lines[1].a.x, g_fd_last.lines[1].a.y, g_fd_last.lines[1].b.x,
          g_fd_last.lines[1].b.y);
    CHECK(g_fd_last.n_fields == 1 && g_fd_last.fields[0].n == 4 && abs(g_fd_last.fields[0].p[2].x - 5000) < 80 &&
              (g_fd_last.enabled & CH_EV_INTRUSION), "the field: four corners, intrusion on");
    CHECK(!btn(TR(S_SAVE)) || !lv_obj_has_flag(btn(TR(S_SAVE)), LV_OBJ_FLAG_HIDDEN), "the page stays");

    /* What the camera does itself on motion, and draws. */
    lv_obj_t *snd = nth_of(&lv_dropdown_class, 1);
    CHECK(find("On motion", 0) && find("On the picture", 0) && snd && !strcmp(lv_dropdown_get_options(snd), "Please leave\nHowl") &&
              greyed(snd), "its siren's sounds, grey while it is off (%s)", snd ? lv_dropdown_get_options(snd) : "-");
    set_switch(switch_in_row("Siren"), 1);
    CHECK(snd && !greyed(snd), "the siren on: which sound");
    if (snd) dd_pick(snd, 1);
    set_switch(switch_in_row("Traces"), 1);
    CHECK(ai_save_wait("Written to CAM1 and read back") && g_fd_last.alarm.siren && g_fd_last.alarm.sound == 529 &&
              g_fd_last.alarm.traces && g_fd_last.alarm.light && g_fd_last.n_lines == 2,
          "written: the siren, the second sound, traces, the light as it was (%d %d)", g_fd_last.alarm.siren, g_fd_last.alarm.sound);

    /* A sensitivity and a kind switched; Cancel takes them back. */
    lv_obj_t *sw = switch_in_row("Vehicles");
    set_switch(sw, 1);
    click_btn(TR(S_CANCEL));
    run(100);
    CHECK(sw = switch_in_row("Vehicles"), "Vehicles' switch");
    CHECK(sw && !lv_obj_has_state(sw, LV_STATE_CHECKED), "Cancel: vehicles off again");

    /* A camera that says OK and keeps its own: said so. */
    g_fd_stubborn = 1;
    click_btn("Motion area");
    click_btn("All");
    CHECK(ai_save_wait("reads back otherwise"), "a camera that keeps its own: the toast says so");
    CHECK(find("The camera reads back otherwise: motion grid", 1), "and the page too");
    shot("ai_mismatch");
    g_fd_stubborn = 0;

    CHECK(!pick_near("Camera"), "no camera to pick: the page is the camera's");
    /* Another camera: Yard (NETIP, no Detect configuration), its own settings. */
    while (ui_page_top()) button(BTN_RIGHT);
    if (ui_popup_is_open()) click_text("Discard");
    while (ui_page_top()) button(BTN_RIGHT);
    run(200);
    ui_camset_open(1, UI_CAMSET_DETECTION);
    run(100);
    CHECK(wait_text("no detection settings vigil can set", 3000), "Yard: none, why");
    CHECK(!find("Motion area", 0), "nothing to draw");
    while (ui_page_top()) button(BTN_RIGHT);
    run(200);

    /* Event search: today's nine, seven a page, the pictures. */
    ui_ai_open(UI_AI_SEARCH);
    run(100);
    CHECK(find("Choose cameras, kinds and a time", 1), "nothing searched yet");
    {
        /* The cameras' chips: All, then each number in a square of one size. */
        lv_obj_t *all = find("All", 0), *row = all ? lv_obj_get_parent(lv_obj_get_parent(all)) : NULL;
        lv_obj_t *c1 = row ? find_in(row, "1", 0) : NULL, *c3 = row ? find_in(row, "3", 0) : NULL;
        CHECK(c1 && c3 && !find_in(row, "CAM", 1) &&
                  lv_obj_get_width(lv_obj_get_parent(c1)) == lv_obj_get_width(lv_obj_get_parent(c3)) &&
                  lv_obj_get_width(lv_obj_get_parent(c1)) == VG_SIZE_BUTTON,
              "Cameras: All, 1, 2, 3, the numbers in squares");
    }
    click_btn(TR(S_SEARCH));
    CHECK(find("9 events", 0) && find("1 / 2", 0), "nine events, two pages");
    CHECK(find("Person", 1) && find("Vehicle", 1) && find("Line crossed", 1), "their kinds");
    /* The pictures come from the bridge's worker, in real time. */
    for (int t = 0; t < 60; ++t) {
        run(50);
        struct timespec ts = { 0, 20 * 1000000L };
        nanosleep(&ts, NULL);
    }
    CHECK(fai_rec(300, 1) && fai_rec(1500, 1) && !fai_rec(60, 1) && !fai_rec(900, 2) && !fai_rec(2400, 2),
          "a recorded event with no picture: the recording's; none with one, none not recorded");
    lv_obj_t *thumb = NULL;
    for (lv_obj_t *o = find("Person", 1); o && !thumb; o = lv_obj_get_parent(o))
        thumb = lv_obj_get_child_count(o) && lv_obj_check_type(o, &lv_button_class) ? first_of(o, &lv_image_class) : NULL;
    CHECK(thumb && lv_image_get_src(thumb), "the person's event has its picture");
    {
        const lv_image_dsc_t *d = thumb ? lv_image_get_src(thumb) : NULL;
        CHECK(d && d->header.h == 54 && d->header.w < 30, "it is the crop the camera sent (%ux%u), not the snapshot",
              d ? d->header.w : 0, d ? d->header.h : 0);
    }
    shot("ai_search");
    /* Its picture, larger: the frame with the person's box, the crop, what
     * the camera said; Close. */
    if (thumb) click_obj(lv_obj_get_parent(thumb));
    CHECK(ui_ai_viewer_open() && wait_text("HumanDetection", 1000) && find("person-7", 0) && find("88 %", 0),
          "the viewer: the detection's fields");
    for (int t = 0; t < 40; ++t) {
        run(50);
        struct timespec ts = { 0, 20 * 1000000L };
        nanosleep(&ts, NULL);
    }
    shot("ai_view_person");
    click_btn("Close");
    CHECK(!ui_ai_viewer_open(), "Close closes it");
    g_fai.play = NULL;                          /* a build without the playback screen */
    click_btn("Play");
    CHECK(find("Playback is not available yet", 1), "Play: no playback screen yet, said so");
    button(BTN_RIGHT);
    g_fai.play = fake_play;
    click_btn("Play");
    CHECK(g_play_ch == 0 && g_play_t == (long long)g_now - 60 - 5, "Play: CAM1 from 5 s before (%lld)",
          g_play_t - (long long)g_now);
    g_fai.play = NULL;
    click_btn("Back up");
    run(100);
    CHECK(g_fb_last.n >= 1 && g_fb_last.rows[0].cam == 1 &&
              g_fb_last.rows[0].from_us >= FB_US(g_now - 60 - 5) && g_fb_last.rows[0].to_us <= FB_US(g_now - 60 + 4 + 10),
          "Back up: CAM1 around the event (%d)", g_fb_last.n);
    /* Filters: Vehicles of Yard only. */
    click_btn("Vehicles");
    lv_obj_t *yard = btn("Yard");
    if (yard) click_obj(yard);
    click_btn(TR(S_SEARCH));
    CHECK(find("2 events", 0), "Yard's vehicles: two");
    click_btn("All");
    click_btn("All");
    click_btn("Vehicles");                      /* off: every kind again */
    /* An area: only with one camera; drawn on its picture; only the events
     * with a box in it. */
    lv_obj_t *ab = btn("Draw on the picture");
    CHECK(ab && lv_obj_has_state(ab, LV_STATE_DISABLED) && find("Anywhere (one camera to draw)", 1),
          "Area: needs one camera");
    {
        lv_obj_t *all = find("All", 0), *row = all ? lv_obj_get_parent(lv_obj_get_parent(all)) : NULL;
        lv_obj_t *c1 = row ? find_in(row, "1", 0) : NULL;
        if (c1) click_obj(lv_obj_get_parent(c1));
    }
    CHECK(ab && !lv_obj_has_state(ab, LV_STATE_DISABLED) && find("Anywhere", 1), "Area: CAM1 alone, it may be drawn");
    click_btn("Draw on the picture");
    CHECK(ui_ai_area_open() && wait_text("The area to search on", 500), "the area's window");
    for (int t = 0; t < 30; ++t) {
        run(50);
        struct timespec ts = { 0, 20 * 1000000L };
        nanosleep(&ts, NULL);
    }
    {
        lv_obj_t *pic = NULL;
        lv_obj_t *title = find("The area to search on", 1);
        lv_obj_t *panel = title ? lv_obj_get_parent(title) : NULL;
        if (panel && lv_obj_get_child_count(panel) > 1) pic = lv_obj_get_child(panel, 1);
        lv_area_t a;
        if (pic) lv_obj_get_coords(pic, &a);
        if (pic) {
            /* from (5 %, 5 %) to (40 %, 40 %): the person's corner */
            int x0 = a.x1 + lv_area_get_width(&a) / 20, y0 = a.y1 + lv_area_get_height(&a) / 20;
            int x1 = a.x1 + lv_area_get_width(&a) * 2 / 5, y1 = a.y1 + lv_area_get_height(&a) * 2 / 5;
            move_to(x0, y0);
            ev(EV_KEY, BTN_LEFT, 1);
            ev(EV_SYN, SYN_REPORT, 0);
            run(40);
            for (int k = 1; k <= 6; ++k) move_to(x0 + (x1 - x0) * k / 6, y0 + (y1 - y0) * k / 6);
            ev(EV_KEY, BTN_LEFT, 0);
            ev(EV_SYN, SYN_REPORT, 0);
            run(60);
        }
        shot("ai_area_draw");
    }
    click_btn("OK");
    run(100);
    CHECK(!ui_ai_area_open() && find("Area set", 1) && btn("Clear"), "the area set, Clear offered");
    g_fai_area_n = 0;
    click_btn(TR(S_SEARCH));
    CHECK(g_fai_area_n == 1 && g_fai_area.x < 0.1f && g_fai_area.x + g_fai_area.w > 0.35f && find("1 event", 0) &&
              find("Person", 1),
          "searched in the area: the person alone (%.2f %.2f %.2f %.2f)", g_fai_area.x, g_fai_area.y, g_fai_area.w,
          g_fai_area.h);
    shot("ai_search_area");
    click_btn("Clear");
    CHECK(find("Anywhere", 1) && !find("Area set", 1), "Clear: anywhere again");
    click_btn("All");
    /* Licence plates: every one of today, then by part of a plate typed in
     * Latin letters, which finds the Cyrillic ones; Play and Back up. */
    nav_to("Licence plates");
    CHECK(find("Type a plate or part of it", 1), "plates: nothing searched yet");
    click_btn(TR(S_SEARCH));
    CHECK(find("6 plates", 0) && find("\xd0\xa2" "321" "\xd0\xa3\xd0\xa5" " 777", 1), "plates: six, on one page");
    for (int t = 0; t < 60; ++t) {
        run(50);
        struct timespec ts = { 0, 20 * 1000000L };
        nanosleep(&ts, NULL);
    }
    thumb = NULL;
    for (lv_obj_t *o = find("\xd0\x90" "123" "\xd0\x92\xd0\xa1" " 77", 1); o && !thumb; o = lv_obj_get_parent(o))
        thumb = lv_obj_get_child_count(o) && lv_obj_check_type(o, &lv_button_class) ? first_of(o, &lv_image_class) : NULL;
    CHECK(thumb && lv_image_get_src(thumb), "plates: А123ВС 77 has its picture");
    {
        lv_obj_t *row = thumb ? lv_obj_get_parent(lv_obj_get_parent(thumb)) : NULL;
        lv_obj_t *second = row && lv_obj_get_child_count(row) > 1 ? first_of(lv_obj_get_child(row, 1), &lv_image_class) : NULL;
        const lv_image_dsc_t *car = thumb ? lv_image_get_src(thumb) : NULL;
        const lv_image_dsc_t *pl = second ? lv_image_get_src(second) : NULL;
        CHECK(car && pl && car->header.w == 96 && pl->header.w == 96 && pl->header.h < 30,
              "plates: the car and its plate side by side (%ux%u, %ux%u)", car ? car->header.w : 0,
              car ? car->header.h : 0, pl ? pl->header.w : 0, pl ? pl->header.h : 0);
    }
    CHECK(fai_rec(700, 1) && !fai_rec(1300, 2), "a plate with no picture: the recording's, when recorded");
    shot("ai_plates");
    if (thumb) click_obj(lv_obj_get_parent(thumb));
    CHECK(ui_ai_viewer_open() && wait_text("track-0001", 1000) && find("blue", 0) && find("94 %", 0),
          "plates: the viewer with the plate's colour and confidence");
    for (int t = 0; t < 40; ++t) {
        run(50);
        struct timespec ts = { 0, 20 * 1000000L };
        nanosleep(&ts, NULL);
    }
    shot("ai_view_plate");
    button(BTN_RIGHT);
    CHECK(!ui_ai_viewer_open(), "plates: the right button closes the viewer");
    lv_textarea_set_text(textarea(0), "a123 ");
    click_btn(TR(S_SEARCH));
    CHECK(find("2 plates", 0) && find("\xd0\x90" "123" "\xd0\x92\xd0\xa1" " 77", 1) && find("A123BC 750", 1) && !find("\xd0\x9a" "777" "\xd0\x9e\xd0\x9e" " 99", 0),
          "plates: \"a123\" finds the Cyrillic and the Latin one");
    for (int t = 0; t < 40; ++t) {
        run(50);
        struct timespec ts = { 0, 20 * 1000000L };
        nanosleep(&ts, NULL);
    }
    shot("ai_plates_match");
    g_fai.play = fake_play;
    click_btn("Play");
    CHECK(g_play_ch == 1 && g_play_t == (long long)g_now - 120 - 5, "plates: Play CAM2 from 5 s before (%lld)",
          g_play_t - (long long)g_now);
    g_fai.play = NULL;
    click_btn("Back up");
    run(100);
    CHECK(g_fb_last.n >= 1 && g_fb_last.rows[0].cam == 2 && g_fb_last.rows[0].from_us >= FB_US(g_now - 120 - 5) &&
              g_fb_last.rows[0].to_us <= FB_US(g_now - 120 + 1 + 10),
          "plates: Back up CAM2 around the plate (%d)", g_fb_last.n);
    lv_textarea_set_text(textarea(0), "\xd0\xa5" "999");                   /* Х999: none */
    click_btn(TR(S_SEARCH));
    CHECK(find("No such plate in that time.", 1), "plates: none, said");
    lv_textarea_set_text(textarea(0), "");
    /* Heatmap: CAM1's day, painted over its picture; a hot spot clicked
     * searches its events. */
    run(VG_DURATION_TOAST + 500);
    nav_to("Heatmap");
    for (int t = 0; t < 40; ++t) {
        run(50);
        struct timespec ts = { 0, 20 * 1000000L };
        nanosleep(&ts, NULL);
    }
    lv_area_t ha;
    CHECK(ui_ai_heat_area(&ha) == 0 && g_fai_heat_kind == UI_AI_HEAT_ALL && find("0", 0) && !find("Least", 0),
          "the heatmap: all kinds, its scale under the picture");
    CHECK(ha.y2 > H * 85 / 100, "the picture takes the page's height (%d of %d)", (int)ha.y2, H);
    lv_refr_now(NULL);
    {
        int hw = lv_area_get_width(&ha), hh = lv_area_get_height(&ha);
        /* the doorway (cell 6, 4) orange, a corner nothing was in deep blue */
        uint32_t hot = g_fb[(ha.y1 + hh * 9 / 36) * W + ha.x1 + hw * 13 / 64];
        uint32_t cold = g_fb[(ha.y1 + hh * 33 / 36) * W + ha.x1 + hw * 2 / 64];
        CHECK(((hot >> 16) & 0xFF) > (hot & 0xFF) + 60 && (cold & 0xFF) > ((cold >> 16) & 0xFF) + 30,
              "a thermal picture: the doorway orange, the empty corner blue (%06x, %06x)", (unsigned)(hot & 0xFFFFFF),
              (unsigned)(cold & 0xFFFFFF));
        /* smooth, not blocks: across a cell's edge near the door the colour moves a little at a time */
        /* cell 7's edge, inside one of the test card's bars (their own edges are steps) */
        int y = ha.y1 + hh * 9 / 36, xa = ha.x1 + hw * 7 / 32 - 2, steps = 0;
        for (int x = xa; x < xa + 4; ++x) {
            uint32_t p0 = g_fb[y * W + x], p1 = g_fb[y * W + x + 1];
            int d = abs((int)((p0 >> 16) & 255) - (int)((p1 >> 16) & 255)) + abs((int)(p0 & 255) - (int)(p1 & 255));
            if (d > 40) ++steps;
        }
        CHECK(steps == 0, "smoothed: no step at a cell's edge (%d)", steps);
        shot("ai_heatmap");
        g_fai_area_n = 0;
        click_at(ha.x1 + hw * 13 / 64, ha.y1 + hh * 9 / 36);
        run(200);
        CHECK(find("Area set", 1) && g_fai_area_n == 1 && find("1 event", 0) && find("Person", 1),
              "the hot spot's click: Event search there, the person (%d)", g_fai_area_n);
        CHECK(g_fai_area.w > 0.08f && g_fai_area.w < 0.1f && g_fai_area.x > 0.1f && g_fai_area.x < 0.2f,
              "the 3 x 3 cells around it (%.3f %.3f)", g_fai_area.x, g_fai_area.w);
        click_btn("Clear");
        click_btn("All");
    }
    /* No recording disk: nothing kept, said so; the picture in grey alone. */
    g_fai_heat_nodisk = 1;
    nav_to("Heatmap");
    for (int t = 0; t < 30; ++t) {
        run(50);
        struct timespec ts = { 0, 20 * 1000000L };
        nanosleep(&ts, NULL);
    }
    CHECK(find("it needs a recording disk", 1), "no recording disk: the heatmap says it needs one");
    shot("ai_heatmap_nodisk");
    g_fai_heat_nodisk = 0;
    nav_to("Heatmap");
    run(100);
    lv_obj_t *kd = dd_with(lv_obj_get_parent(find("  Kind", 0)), "Motion");
    if (kd) {
        lv_dropdown_set_selected(kd, UI_AI_HEAT_MOTION);
        lv_obj_send_event(kd, LV_EVENT_VALUE_CHANGED, NULL);
    }
    run(100);
    CHECK(g_fai_heat_kind == UI_AI_HEAT_MOTION && find("0", 0), "Motion only: its own scale");
    /* Day summary: camera 1's day as tiles, oldest first, a page of them;
     * a tile plays from a few seconds before. */
    nav_to("Day summary");
    for (int t = 0; t < 30; ++t) {
        run(50);
        struct timespec ts = { 0, 20 * 1000000L };
        nanosleep(&ts, NULL);
    }
    CHECK(g_fai_sum_ch == 0 && g_fai_sum_gap == 60 && find("26 seen, from 35 events", 1) && !find(" / ", 1),
          "Day summary: camera 1, repeats within a minute folded; one page holds them (%d %d)", g_fai_sum_ch, g_fai_sum_gap);
    shot("ai_summary");
    lv_obj_t *gd = dd_with(lv_obj_get_parent(find("  Repeats within", 0)), "1 minute");
    if (gd) {
        lv_dropdown_set_selected(gd, 3);
        lv_obj_send_event(gd, LV_EVENT_VALUE_CHANGED, NULL);
    }
    run(100);
    CHECK(g_fai_sum_gap == 0, "Every event: no folding asked (%d)", g_fai_sum_gap);
    if (gd) {
        lv_dropdown_set_selected(gd, 0);
        lv_obj_send_event(gd, LV_EVENT_VALUE_CHANGED, NULL);
    }
    run(100);
    /* Face search: without a model, why; with one, the week's faces to
     * pick from, then those like the one picked, newest first. */
    g_fai_faces = 0;
    nav_to("Face search");
    CHECK(find("No face embedding model on this recorder yet", 0) && find("finds a person again by their face", 1),
          "Face search without a model: why, and what it does");
    shot("ai_faces_none");
    g_fai_faces = 1;
    nav_to("Activity");
    nav_to("Face search");
    for (int t = 0; t < 20; ++t) {
        run(50);
        struct timespec ts = { 0, 20 * 1000000L };
        nanosleep(&ts, NULL);
    }
    CHECK(find("Pick a face (the last 7 days' faces):", 0) && find("CAM2", 1), "Face search: the faces to pick from");
    lv_obj_t *ft = find("CAM1", 1);
    if (ft) click_obj(lv_obj_get_parent(ft));
    for (int t = 0; t < 20; ++t) {
        run(50);
        struct timespec ts = { 0, 20 * 1000000L };
        nanosleep(&ts, NULL);
    }
    CHECK(g_fai_face_cam == 1 && find("5 faces like it in the last 30 days, newest first:", 0) && find("100 %", 1) &&
              find("Another face", 1),
          "a face picked: those like it, how alike (%d)", g_fai_face_cam);
    shot("ai_faces");
    click_btn("Another face");
    run(100);
    g_fai_faces = 0;
    /* Activity: as Statistics was, and the line crossings by the hour. */
    nav_to("Activity");
    CHECK(find("People", 0) && find("Vehicles", 0) && find("Lines and fields", 0) && find("CAM1", 0) && find("CAM2", 0),
          "counts: tiles, legend, a row per camera");
    lv_obj_t *cams = pick_near("  Camera");
    CHECK(pick_count(cams) == 4 && find_in(cams, "All", 0) && find_in(cams, "3", 0) && !find_in(cams, "CAM", 1) &&
              ui_chan_pick_get(cams) == 0,
          "the cameras to count: All (chosen), 1, 2, 3 (%d)", pick_count(cams));
    CHECK(find("Line crossings by the hour of the day", 1) && find("line crossings in that time", 1),
          "Activity: the line crossings by the hour of the day");
    shot("ai_activity");
    /* A slow store: the count runs off the UI thread, the page says it is
     * loading with a Cancel, the screen keeps going, then the counts. */
    {
        g_fai.job_start = ui_ai_model()->job_start;
        g_fai_slow_ms = 800;
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC, &a);
        click_btn("Refresh");
        clock_gettime(CLOCK_MONOTONIC, &b);
        long click_ms = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
        CHECK(click_ms < 400, "Refresh returns at once with a slow store (%ld ms)", click_ms);
        run(20);
        CHECK(find("Loading", 1) && btn("Cancel"), "Activity: Loading... and Cancel while it counts");
        /* the main loop ticks while the worker counts */
        int ticks = 0;
        long worst = 0;
        for (int t = 0; t < 400 && find("Loading", 1); ++t) {
            clock_gettime(CLOCK_MONOTONIC, &a);
            run(10);
            clock_gettime(CLOCK_MONOTONIC, &b);
            long d = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
            if (d > worst) worst = d;
            ++ticks;
            struct timespec ts = { 0, 5 * 1000000L };
            nanosleep(&ts, NULL);
        }
        CHECK(ticks >= 20 && worst < 200, "the screen kept going while it counted (%d ticks, the longest %ld ms)", ticks,
              worst);
        CHECK(!find("Loading", 1) && find("CAM1", 0) && find("People", 0), "then the counts");
        /* Cancel: stopped, said so; the worker drops its answer */
        click_btn("Refresh");
        run(20);
        CHECK(find("Loading", 1), "counting again");
        click_btn("Cancel");
        run(20);
        CHECK(!find("Loading", 1) && find("Stopped", 1), "Cancel: stopped, and the page says so");
        /* leaving the page while it counts: nothing left behind */
        click_btn("Refresh");
        run(20);
        g_fai_slow_ms = 0;
        g_fai.job_start = NULL;
    }
    for (int i = 0; i < 6 && ui_page_top(); ++i) button(BTN_RIGHT);
    if (ui_popup_is_open()) click_text("Discard");
    for (int i = 0; i < 6 && ui_page_top(); ++i) button(BTN_RIGHT);
    run(200);
}

/* ---- a camera's own settings (ui_camset.c) over the real core and bridge, fake protocols ---- */

/* "onvif" for the RTSP cameras: Media2-like (H.264 and H.265, CBR/VBR,
 * profiles, GOP in frames), Imaging, Rotate, OSDs; "netip" for the NETIP
 * one: XM-like (named resolutions, GOP in seconds, no profile). */
static cs_caps_t g_fcs_oc, g_fcs_nc;

static void fcs_reset(void)
{
    cs_caps_t *c = &g_fcs_oc;
    cs_set_t *s = &g_fcs_os;
    cs_caps_none(c);
    cs_set_none(s);
    c->image.brightness = c->image.contrast = c->image.saturation = (cs_range_t){ 0, 100 };
    c->image.sharpness = (cs_range_t){ 0, 10 };
    c->image.wdr_level = (cs_range_t){ 0, 100 };
    c->image.daynight = 7;
    c->image.mirror = c->image.flip = c->image.rotate_only = 1;
    c->image.wdr = 1;
    s->image = (cs_image_t){ 50, 50, 50, 5, 0, CS_DN_AUTO, 0, 0, 0, 50 };
    for (int i = 0; i < 2; ++i) {
        cs_stream_caps_t *m = &c->stream[i];
        m->present = 1;
        m->codecs = 1u << CS_CODEC_H264 | 1u << CS_CODEC_H265;
        m->n_res = 2;
        m->res[0] = (cs_res_t){ i ? 640 : 1920, i ? 360 : 1080, "" };
        m->res[1] = (cs_res_t){ i ? 352 : 1280, i ? 288 : 720, "" };
        m->fps = (cs_range_t){ 1, 25 };
        m->bitrate = (cs_range_t){ 64, 8192 };
        m->gop = (cs_range_t){ 1, 150 };
        m->quality = (cs_range_t){ 1, 6 };
        m->rcs = 3;
        m->profiles[CS_CODEC_H264] = 7;
        m->profiles[CS_CODEC_H265] = 1u << CS_PROF_MAIN;
        s->stream[i] = (cs_stream_t){ 1, 0, CS_CODEC_H264, m->res[0], i ? 15 : 25, i ? 512 : 4096, CS_RC_VBR, 50,
                                      CS_PROF_HIGH, 4 };
    }
    c->osd.name_len = 31;
    c->osd.name_switch = c->osd.time_switch = 1;
    c->osd.positions = 15;
    snprintf(s->osd.name, sizeof s->osd.name, "Gate");
    s->osd.title = (cs_osd_item_t){ 1, CS_POS_UL, 0, 0 };
    s->osd.time = (cs_osd_item_t){ 1, CS_POS_UR, 0, 0 };
    /* Light and parameters, as a NETIP camera has them. */
    cs_x_caps_t *x = &c->x;
    static const int us[] = { 20000, 8333, 4000, 2000, 1000, 500, 250, 100, 65536, 256 };
    x->n_fixed = 8;
    x->n_shutters = 10;
    memcpy(x->shutter, us, sizeof us);
    for (int i = 0; i < CS_X_N; ++i) {
        const cs_x_def_t *d = cs_x_def(i);
        if (i == CS_X_LDC || i == CS_X_IRCUT_SWAP) continue;
        x->r[i] = (cs_range_t){ 0, d->kind == CS_K_BOOL ? 1 : d->kind == CS_K_CHOICE ? d->n_opts - 1
                                      : d->kind == CS_K_TIME ? 1439 : d->kind == CS_K_SHUTTER ? 65536 : 100 };
        if (d->kind == CS_K_CHOICE) x->opts[i] = (1u << d->n_opts) - 1;
        s->x.v[i] = d->kind == CS_K_NUM ? 50 : d->kind == CS_K_BOOL ? i == CS_X_AGC : 0;
    }
    s->x.v[CS_X_WHITE_FROM] = 18 * 60;
    s->x.v[CS_X_WHITE_TO] = 6 * 60;
    s->x.v[CS_X_DAY_FROM] = 7 * 60;
    s->x.v[CS_X_DAY_TO] = 18 * 60;
    s->x.v[CS_X_EXP_MIN] = 100;
    s->x.v[CS_X_EXP_MAX] = 65536;
    c->texts = (cs_texts_caps_t){ 2, 31, 15 };
    snprintf(s->texts.t[0].s, sizeof s->texts.t[0].s, "Dock");
    s->texts.t[0].pos = CS_POS_LL;
    c->masks.max = 4;
    s->masks.n = 1;
    s->masks.a[0] = (cs_area_t){ 1000, 1000, 2000, 2500, 0 };
    c->roi = (cs_areas_caps_t){ 3, { 0, 5 } };
    /* The NETIP one: encoding only, as XM names it. */
    c = &g_fcs_nc;
    s = &g_fcs_ns;
    cs_caps_none(c);
    cs_set_none(s);
    for (int i = 0; i < 2; ++i) {
        cs_stream_caps_t *m = &c->stream[i];
        m->present = m->audio = m->gop_secs = 1;
        m->enable = i ? CS_EN_SET : CS_EN_FIXED;
        m->codecs = i ? (1u << CS_CODEC_H265PP) - 1 : (1u << CS_CODEC_N) - 1;
        m->n_res = 3;
        m->res[0] = i ? (cs_res_t){ 352, 288, "CIF" } : (cs_res_t){ 1280, 720, "720P" };
        m->res[1] = i ? (cs_res_t){ 800, 448, "HD1" } : (cs_res_t){ 1920, 1080, "1080P" };
        m->res[2] = i ? (cs_res_t){ 704, 576, "D1" } : (cs_res_t){ 2560, 1440, "4M" };
        m->fps = (cs_range_t){ 1, 25 };
        m->bitrate = (cs_range_t){ 32, 16384 };
        m->gop = (cs_range_t){ 1, 12 };
        m->quality = (cs_range_t){ 1, 6 };
        m->rcs = 3;
    }
    c->stream[1].with_main[2] = 3;              /* no D1 under 4M */
    c->power = 1920LL * 1080 * 45;              /* 4M at 25 or less, whatever the sub leaves */
    c->vbr_fps = 25;
    s->stream[0] = (cs_stream_t){ 1, 1, CS_CODEC_H265P, c->stream[0].res[1], 25, 2662, CS_RC_VBR, 2, -1, 4 };
    s->stream[1] = (cs_stream_t){ 1, 0, CS_CODEC_H264, c->stream[1].res[2], 25, 1275, CS_RC_CBR, 2, -1, 3 };
    g_fcs_writes = g_fcs_refuse_osd = 0;
}

static int g_fcs_xm;                    /* every camera as the NETIP one (the shots) */
static int fcs_nc(const cs_camera_t *cam) { return g_fcs_xm || cam_is(&cam->addr, "netip"); }
static int fcs_fits(const cs_camera_t *cam) { return fcs_nc(cam) ? 2 : 1; }

static int fcs_read(const cs_camera_t *cam, const volatile int *quit, unsigned rd, cs_caps_t *caps, cs_set_t *set,
                   char *err, size_t cap)
{
    (void)quit, (void)rd;
    if (g_fcs_read_ms) usleep((useconds_t)g_fcs_read_ms * 1000);
    if (!strcmp(cam->addr.host, "192.168.1.13")) return snprintf(err, cap, "no answer from 192.168.1.13 on port 80"), -1;
    int netip = fcs_nc(cam);
    *caps = netip ? g_fcs_nc : g_fcs_oc;
    *set = netip ? g_fcs_ns : g_fcs_os;
    return 0;
}

static int fcs_write(const cs_camera_t *cam, const volatile int *quit, unsigned parts, const cs_set_t *cur,
                    const cs_set_t *want, char refused[][160], int max, int *n)
{
    (void)quit, (void)cur;
    if (g_fcs_slow_ms) usleep((useconds_t)g_fcs_slow_ms * 1000);
    ++g_fcs_writes;
    g_fcs_parts = parts;
    g_fcs_last = *want;
    cs_set_t *s = fcs_nc(cam) ? &g_fcs_ns : &g_fcs_os;
    if (g_fcs_refuse_osd == 3) {
        cs_refuse(refused, max, n, "no answer from the camera");
        return -1;
    }
    if (parts & CS_PART_IMAGE) s->image = want->image;
    if (parts & CS_PART_ENC) memcpy(s->stream, want->stream, sizeof s->stream);
    if ((parts & CS_PART_OSD) && g_fcs_refuse_osd == 2) {
        /* As many refusals as are kept, each as long as one may be. */
        for (int k = 0; k < CS_REFUSED; ++k)
            cs_refuse(refused, max, n, "SetOSD %d: %0150d", k, 0);
        return 1;
    }
    if ((parts & CS_PART_OSD) && g_fcs_refuse_osd) {
        cs_refuse(refused, max, n, "DeleteOSD: the OSD cannot be changed");
        return 1;
    }
    if (parts & CS_PART_OSD) s->osd = want->osd;
    if (parts & (CS_PART_LIGHT | CS_PART_PARAM)) s->x = want->x;
    if (parts & CS_PART_MASKS) s->masks = want->masks;
    if (parts & CS_PART_ROI) s->roi = want->roi;
    if (parts & CS_PART_TEXTS) s->texts = want->texts;
    return 0;
}

static const cs_ops_t k_fcs = { "onvif", fcs_fits, fcs_read, fcs_write, 0 };

/* Its maintenance: 120 lines of log, a newer firmware, a reboot counted. */
static int g_fcm_reboots, g_fcm_fail, g_fcm_slow_ms;

static int fcm_info(const cs_camera_t *cam, const volatile int *quit, cm_info_t *o, char *err, size_t cap)
{
    (void)cam, (void)quit;
    if (g_fcm_fail) {
        snprintf(err, cap, "no answer");
        return -1;
    }
    *o = (cm_info_t){ "IPC-DM-G6S", "GK7205V300", "V5.00.R02.000A", "2026-05-25 14:45:45", "0123456789abcdef",
                      "02:00:5e:00:53:01", "192.0.2.10", "2026-12-26 12:00:00", 9842 };
    return 0;
}

static int fcm_log(const cs_camera_t *cam, const volatile int *quit, const char *from, const char *to,
                   int (*line)(void *u, const cm_log_t *l), void *u, char *err, size_t cap)
{
    (void)cam, (void)quit, (void)from, (void)to, (void)err, (void)cap;
    if (g_fcm_slow_ms) usleep((useconds_t)g_fcm_slow_ms * 1000);
    for (int i = 0; i < 120; ++i) {
        cm_log_t l = { "", "LogIn", "admin", "" };
        snprintf(l.time, sizeof l.time, "2026-11-26 00:%02d:%02d", i / 60, i % 60);
        if (i % 5 == 0) snprintf(l.type, sizeof l.type, "SaveConfig");
        snprintf(l.text, sizeof l.text, "line %d", i + 1);
        if (!line(u, &l)) break;
    }
    return 0;
}

static int fcm_update(const cs_camera_t *cam, const volatile int *quit, cm_update_t *o, char *err, size_t cap)
{
    (void)cam, (void)quit, (void)err, (void)cap;
    *o = (cm_update_t){ 1, "V5.00.R03", "2026-11-02", "Night picture improved.", 8388608 };
    return 0;
}

static int fcm_reboot(const cs_camera_t *cam, const volatile int *quit, char *err, size_t cap)
{
    (void)cam, (void)quit, (void)err, (void)cap;
    ++g_fcm_reboots;
    return 0;
}

static int g_fcm_defaults;
static char g_fcm_whose[64];            /* the camera set to its defaults last */
static int fcm_defaults(const cs_camera_t *cam, const volatile int *quit, char *err, size_t cap)
{
    (void)quit, (void)err, (void)cap;
    snprintf(g_fcm_whose, sizeof g_fcm_whose, "%s", cam->addr.host);
    ++g_fcm_defaults;
    return 0;
}

static const cm_ops_t k_fcm = { "netip", fcm_info, fcm_log, fcm_update, fcm_reboot, fcm_defaults };

static void fake_camset(ui_model_t *m)
{
    fcs_reset();
    static const cs_ops_t *const ops[] = { &k_fcs };
    cs_set_ops_for_tests(ops, 1);
    cm_set_ops_for_tests(&k_fcm);
    static vigil_config_t c;
    config_get(&c);
    cs_camera_t cams[CS_CH_MAX];
    memset(cams, 0, sizeof cams);
    int n = c.n_cameras < CS_CH_MAX ? c.n_cameras : CS_CH_MAX;
    for (int i = 0; i < n; ++i) {
        cams[i].addr = c.cameras[i].addr;
        /* Looked after only in a protocol that can: not RTSP. */
        if (cam_is(&cams[i].addr, "rtsp")) snprintf(cams[i].addr.protocol, sizeof cams[i].addr.protocol, "dahua");
        cams[i].enabled = c.cameras[i].enabled;
    }
    cs_apply(cams, n);
    m->camset = ui_camset_model();
}

static lv_obj_t *in_row(const char *label, const lv_obj_class_t *cls) { return first_of(row_with(label), cls); }

/* Save, which asks nothing, and wait for `expect`. */
static int camset_save_wait(const char *expect)
{
    run(VG_DURATION_TOAST + 500);               /* the last write's toast gone */
    click_btn(TR(S_SAVE));
    run(100);
    return wait_text(expect, 3000);
}

/* The window's live picture: channel `ch`'s alone, in the window, 16:9. */
static int camset_pic(int ch)
{
    run(300);
    lv_area_t w;
    lv_obj_get_coords(lv_obj_get_parent(ui_page_top()->body), &w);
    for (int i = 0; i < UI_MAX_CHANNELS; ++i)
        if ((g_tiles[i].w > 0) != (i == ch)) return 0;
    const ui_rect_t *r = &g_tiles[ch];
    return r->x > w.x1 && r->y > w.y1 && r->x + r->w < w.x2 && r->y + r->h < w.y2 && r->w > (w.x2 - w.x1) / 5 &&
           abs(r->w * 9 - r->h * 16) <= 16 && r->w * r->h * 4 <= W * H;
}

/* The same where the video shows through transparent pixels: the window
 * and the page under it are drawn there, and the hole is through both. */
static void test_camset_hole(void)
{
    g_hole_alpha = 1;
    lv_display_set_color_format(NULL, LV_COLOR_FORMAT_ARGB8888);
    ui_camset_open(0, UI_CAMSET_IMAGE);
    CHECK(wait_text("Brightness", 3000) && camset_pic(0), "holes by alpha: the picture's place");
    lv_obj_invalidate(lv_screen_active());
    run(100);
    const ui_rect_t *r = &g_tiles[0];
    int in = 0, out = 0;
    for (int y = r->y - 1; y <= r->y + r->h; ++y)
        for (int x = r->x - 1; x <= r->x + r->w; ++x) {
            int edge = y < r->y || y == r->y + r->h || x < r->x || x == r->x + r->w, a = (int)(g_fb[y * W + x] >> 24);
            if (edge ? a != 255 : a != 0) ++*(edge ? &out : &in);
        }
    CHECK(!in && !out, "through to the video in the hole alone (%d not clear, %d cut around it)", in, out);
    /* a part of it drawn again: a line, a column */
    for (int k = 0; k < 2; ++k) {
        lv_area_t a = { r->x + 5, r->y + 5, r->x + (k ? 5 : 40), r->y + (k ? 40 : 5) };
        for (int y = a.y1; y <= a.y2; ++y)
            for (int x = a.x1; x <= a.x2; ++x) g_fb[y * W + x] = 0xFF112233;
        lv_obj_invalidate_area(lv_screen_active(), &a);
        run(50);
        in = 0;
        for (int y = a.y1; y <= a.y2; ++y)
            for (int x = a.x1; x <= a.x2; ++x) in += g_fb[y * W + x] >> 24 != 0;
        CHECK(!in, "a %s of it drawn again: clear (%d)", k ? "column" : "line", in);
    }
    button(BTN_RIGHT);
    run(100);
    g_hole_alpha = 0;
    lv_display_set_color_format(NULL, LV_COLOR_FORMAT_XRGB8888);
    lv_obj_invalidate(lv_screen_active());
    run(50);
}

/* A drag over the picture of the areas, in hundredths of it. */
static void area_drag(int x0, int y0, int x1, int y1)
{
    lv_area_t p;
    ui_areas_picture(&p);
    int w = lv_area_get_width(&p), h = lv_area_get_height(&p);
    drag(p.x1 + w * x0 / 100, p.y1 + h * y0 / 100, p.x1 + w * x1 / 100, p.y1 + h * y1 / 100);
}

static int near_area(const cs_area_t *a, int x, int y, int w, int h)
{
    return abs(a->x - x * 100) < 100 && abs(a->y - y * 100) < 100 && abs(a->w - w * 100) < 150 && abs(a->h - h * 100) < 150;
}

static int areas_ready(void)
{
    lv_area_t p;
    int rc = -1;
    for (int t = 0; t < 1000 && (rc = ui_areas_picture(&p)) != 0; ++t) run_slept(20);
    return rc == 0;
}

/* Privacy masks and ROI: rectangles drawn with the mouse. */
static void test_camset_areas(void)
{
    nav_to("Privacy masks");
    CHECK(wait_text("1 of 4", 3000) && areas_ready() && !row_with("Level") && greyed(btn("Delete")) && !greyed(btn("Delete all")),
          "one mask of four, none picked");
    area_drag(50, 50, 80, 70);
    CHECK(find("2 of 4", 0) && !greyed(btn("Delete")), "a drag over the free picture: another, picked");
    area_drag(20, 20, 30, 40);                  /* the first moved */
    area_drag(40, 55, 50, 60);                  /* its corner */
    area_drag(90, 90, 90, 90);                  /* a click beside them */
    CHECK(find("2 of 4", 0) && greyed(btn("Delete")), "a click makes none, picks none");
    shot("camset_masks");
    CHECK(camset_save_wait("Written to CAM1 and read back") && g_fcs_parts == CS_PART_MASKS && g_fcs_last.masks.n == 2 &&
              near_area(&g_fcs_last.masks.a[0], 20, 30, 30, 30) && near_area(&g_fcs_last.masks.a[1], 50, 50, 30, 20),
          "one moved and sized, one drawn (%d: %d,%d %dx%d; %d,%d %dx%d)", g_fcs_last.masks.n, g_fcs_last.masks.a[0].x,
          g_fcs_last.masks.a[0].y, g_fcs_last.masks.a[0].w, g_fcs_last.masks.a[0].h, g_fcs_last.masks.a[1].x,
          g_fcs_last.masks.a[1].y, g_fcs_last.masks.a[1].w, g_fcs_last.masks.a[1].h);
    area_drag(65, 60, 65, 60);
    click_btn("Delete");
    CHECK(find("1 of 4", 0) && camset_save_wait("Written to CAM1 and read back") && g_fcs_last.masks.n == 1 &&
              near_area(&g_fcs_last.masks.a[0], 20, 30, 30, 30), "picked and deleted (%d)", g_fcs_last.masks.n);
    click_btn("Delete all");
    CHECK(find("0 of 4", 0) && camset_save_wait("Written to CAM1 and read back") && g_fcs_last.masks.n == 0, "Delete all: none");
    nav_to("ROI");
    CHECK(wait_text("0 of 3", 3000) && areas_ready(), "no regions yet, the camera's picture there");
    area_drag(10, 10, 40, 40);
    lv_obj_t *lv = first_of(ui_page_top()->body, &lv_textarea_class);
    if (lv) lv_textarea_set_text(lv, "5");
    shot("camset_roi");
    CHECK(camset_save_wait("Written to CAM1 and read back") && g_fcs_parts == CS_PART_ROI && g_fcs_last.roi.n == 1 &&
              near_area(&g_fcs_last.roi.a[0], 10, 10, 30, 30) && g_fcs_last.roi.a[0].level == 5,
          "a region at level 5 (%d, %d)", g_fcs_last.roi.n, g_fcs_last.roi.a[0].level);
}

static void test_camset_page(void)
{
    int live0 = g_tiles[0].w;
    while (ui_page_top()) button(BTN_RIGHT);
    run(VG_DURATION_TOAST);
    fcs_reset();
    move_to(W / 2, H - 1);
    run(300);
    click_text("Main menu");
    click_text("CAMERA");
    run(300);
    ui_page_t *under = ui_page_top();
    click_text("IPC Settings");
    CHECK(wait_text("Main stream", 3000) && find("IPC Settings", 0) && find("Encode", 0) && find("Light", 0) &&
              find("Image", 0) && !find("Parameters", 0) && find("OSD", 0) && find("Privacy masks", 0) && find("ROI", 0) &&
              find("Maintenance", 0) && find("Info", 0),
          "the toolbar's IPC Settings: the first camera, its sub-pages");
    CHECK(ui_page_top() != under && lv_screen_active() == under->scr && !find("Reorder", 1),
          "a window: the Channels page still under it, out of reach");
    lv_obj_t *cam = first_of(ui_page_top()->tools, &lv_dropdown_class);
    char sel[64] = "";
    if (cam) lv_dropdown_get_selected_str(cam, sel, sizeof sel);
    CHECK(cam && !strncmp(sel, "D01", 3),
          "the header's camera: %s of %s", sel, cam ? lv_dropdown_get_options(cam) : "-");
    CHECK(row_with("Bitrate mode") && row_with("Profile") && row_with("GOP, frames") && find("Sub-stream", 0),
          "both streams, the bitrate mode, the profile, GOP in frames");
    lv_area_t a, b;
    lv_obj_get_coords(find("Main stream", 0), &a);
    lv_obj_get_coords(find("Sub-stream", 0), &b);
    CHECK(a.y1 == b.y1 && b.x1 > a.x2, "side by side");
    CHECK(camset_pic(0), "CAM1's picture under the sub-pages (%dx%d at %d,%d)", g_tiles[0].w, g_tiles[0].h, g_tiles[0].x,
          g_tiles[0].y);
    shot("camset_encoding");
    /* H.265: its profiles are Main alone. */
    lv_obj_t *codec = in_row("Codec", &lv_dropdown_class);
    dd_pick(codec, 1);                  /* of its two */
    lv_obj_t *prof = in_row("Profile", &lv_dropdown_class);
    CHECK(prof && !strcmp(lv_dropdown_get_options(prof), "Main"), "H.265: Main alone (%s)",
          prof ? lv_dropdown_get_options(prof) : "-");
    dd_pick(in_row("Resolution", &lv_dropdown_class), 1);
    CHECK(camset_save_wait("Written to CAM1 and read back"), "the encoding written");
    CHECK(g_fcs_parts == CS_PART_ENC && g_fcs_last.stream[0].codec == CS_CODEC_H265 &&
              g_fcs_last.stream[0].profile == CS_PROF_MAIN && g_fcs_last.stream[0].res.w == 1280 &&
              g_fcs_last.stream[1].res.w == 640,
          "main: H.265 Main 1280x720; the sub-stream as it was");

    nav_to("Light");
    CHECK(row_with("Mode") && row_with("Backlight mode") && row_with("Warm Light") && row_with("On from") &&
              !row_with("IR-cut reversed"), "the light as the camera offers it");
    CHECK(greyed(in_row("On from", &lv_textarea_class)), "its times only with By time");
    CHECK(greyed(in_row("Switching sensitivity", &lv_textarea_class)) && greyed(in_row("Day from", &lv_textarea_class)) &&
              !greyed(in_row("Switching threshold", &lv_textarea_class)), "a mode without lights: the threshold");
    shot("camset_light");
    dd_pick(in_row("Switching", &lv_dropdown_class), 3);
    CHECK(!greyed(in_row("Day from", &lv_textarea_class)) && greyed(in_row("Switching threshold", &lv_textarea_class)),
          "switched by time: the day's hours instead");
    dd_pick(in_row("Mode", &lv_dropdown_class), 2);
    dd_pick(in_row("Warm Light", &lv_dropdown_class), 2);
    lv_obj_t *ta = in_row("On from", &lv_textarea_class);
    CHECK(ta && !greyed(ta), "By time: they can be set");
    if (ta) lv_textarea_set_text(ta, "25:99");
    int w0 = g_fcs_writes;
    click_btn(TR(S_SAVE));
    run(100);
    CHECK(find("Enter the time as", 1) && g_fcs_writes == w0, "not a time: said, nothing written");
    if (ta) lv_textarea_set_text(ta, "19:30");
    int w = g_fcs_writes;
    CHECK(camset_save_wait("Written to CAM1 and read back"), "Save, yes: written and read back");
    CHECK(g_fcs_writes == w + 1 && g_fcs_parts == (CS_PART_IMAGE | CS_PART_LIGHT) &&
              g_fcs_last.image.daynight == CS_DN_NIGHT && g_fcs_last.x.v[CS_X_WHITE] == 2 &&
              g_fcs_last.x.v[CS_X_DN_SWITCH] == 3 && g_fcs_last.x.v[CS_X_DAY_FROM] == 7 * 60 &&
              g_fcs_last.x.v[CS_X_WHITE_FROM] == 19 * 60 + 30 && g_fcs_last.x.v[CS_X_WHITE_TO] == 6 * 60,
          "night, the white light from 19:30 (%u)", g_fcs_parts);

    nav_to("Image");
    CHECK(row_with("Brightness") && row_with("Sharpness") && !row_with("Hue") && row_with("Turned 180 degrees") &&
              !row_with("Mirror") && row_with("Style"),
          "the image as the camera offers it: no hue, mirror and flip as one turn");
    shot("camset_image");
    ta = in_row("Brightness", &lv_slider_class);
    if (ta) lv_slider_set_value(ta, 70, LV_ANIM_OFF);
    set_switch(in_row("Turned 180 degrees", &lv_switch_class), 1);
    CHECK(camset_save_wait("Written to CAM1 and read back"), "the image written");
    CHECK(g_fcs_parts == CS_PART_IMAGE && g_fcs_last.image.brightness == 70 && g_fcs_last.image.mirror &&
              g_fcs_last.image.flip, "the image only: 70, turned (%u %d)", g_fcs_parts, g_fcs_last.image.brightness);

    CHECK(row_with("Slow shutter") && row_with("Auto gain (AGC)") && row_with("Defog") && !row_with("Lens correction") &&
              in_row("Gain", &lv_slider_class) && find("WDR", 0),
          "exposure and the rest as the camera offers them, its gain a slider");
    lv_obj_t *gain = in_row("Gain", &lv_slider_class);
    if (gain) {
        lv_obj_t *sc = gain;
        while (sc && lv_obj_get_scroll_bottom(sc) <= 0) sc = lv_obj_get_parent(sc);
        if (sc) lv_obj_scroll_by(sc, 0, -lv_obj_get_scroll_bottom(sc), LV_ANIM_OFF);
        shot("camset_image_end");
        lv_area_t sa, ha;
        lv_obj_get_coords(gain, &sa);
        lv_obj_get_coords(lv_obj_get_parent(gain), &ha);
        CHECK(abs((sa.y1 + sa.y2) - (ha.y1 + ha.y2)) <= 2, "the slider is in the middle of its row (%d..%d in %d..%d)",
              (int)sa.y1, (int)sa.y2, (int)ha.y1, (int)ha.y2);
    }
    lv_obj_t *ex = in_row("Shutter", &lv_dropdown_class);
    CHECK(ex && !strncmp(lv_dropdown_get_options(ex), "Auto\n1/50 s\n1/120 s\n", 20) &&
              !strstr(lv_dropdown_get_options(ex), "1/15 s"), "shutter times in words: %s",
          ex ? lv_dropdown_get_options(ex) : "-");
    CHECK(!greyed(in_row("Longest", &lv_dropdown_class)) && greyed(in_row("Defog level", &lv_textarea_class)),
          "automatic: its limits can be set; no defog: its level not");
    dd_pick(ex, 2);
    CHECK(greyed(in_row("Longest", &lv_dropdown_class)), "a fixed time has no limits");
    set_switch(in_row("Defog", &lv_switch_class), 1);
    CHECK(camset_save_wait("Written to CAM1 and read back"), "the shutter and defog written");
    CHECK(g_fcs_parts == CS_PART_PARAM && g_fcs_last.x.v[CS_X_EXPOSURE] == 8333 && g_fcs_last.x.v[CS_X_DEFOG] == 1 &&
              g_fcs_last.x.v[CS_X_EXP_MAX] == 65536, "1/120 s, defog, the rest as it was (%u)", g_fcs_parts);
    /* A slow camera: the page stays, and so does what is changed while it
     * is written; a Save meanwhile goes out after it. */
    run(VG_DURATION_TOAST + 500);
    ex = in_row("Shutter", &lv_dropdown_class);
    w = g_fcs_writes;
    g_fcs_slow_ms = 600;
    dd_pick(ex, 3);
    click_btn(TR(S_SAVE));
    run(20);
    CHECK(find("Writing to the camera", 1) && in_row("Shutter", &lv_dropdown_class) == ex && lv_dropdown_get_selected(ex) == 3,
          "Save asks nothing, the page stays as set");
    set_switch(in_row("Defog", &lv_switch_class), 0);
    CHECK(find("Writing to the camera", 1) && wait_text("Written to CAM1 and read back", 3000) && g_fcs_writes == w + 1 &&
              g_fcs_last.x.v[CS_X_DEFOG] == 1 && in_row("Shutter", &lv_dropdown_class) == ex && lv_dropdown_get_selected(ex) == 3 &&
              !lv_obj_has_state(in_row("Defog", &lv_switch_class), LV_STATE_CHECKED),
          "written: what was changed meanwhile is still there, the page not made again (%d)", g_fcs_writes - w);
    click_btn(TR(S_SAVE));
    dd_pick(ex, 1);
    click_btn(TR(S_SAVE));
    for (int t = 0; t < 40 && g_fcs_writes < w + 3; ++t) run_slept(100);
    CHECK(g_fcs_writes == w + 3 && g_fcs_last.x.v[CS_X_EXPOSURE] == 20000 && g_fcs_last.x.v[CS_X_DEFOG] == 0,
          "Save during a write: another after it (%d, %d)", g_fcs_writes - w, g_fcs_last.x.v[CS_X_EXPOSURE]);
    g_fcs_slow_ms = 0;
    for (int t = 0; t < 40 && find("Writing to the camera", 1); ++t) run_slept(100);

    nav_to("OSD");
    CHECK(row_with("Name") && find("Channel name", 0) && find("Date and time", 0), "the name and the time");
    shot("camset_osd");
    CHECK(row_with("Line 1") && row_with("Line 2") && !row_with("Line 3"), "two lines of text");
    ta = in_row("Line 2", &lv_textarea_class);
    if (ta) lv_textarea_set_text(ta, "Gate 2");
    dd_pick(in_row("Line 2", &lv_dropdown_class), 1);
    CHECK(camset_save_wait("Written to CAM1 and read back") && g_fcs_parts == CS_PART_TEXTS &&
              !strcmp(g_fcs_last.texts.t[0].s, "Dock") && g_fcs_last.texts.t[0].pos == CS_POS_LL &&
              !strcmp(g_fcs_last.texts.t[1].s, "Gate 2") && g_fcs_last.texts.t[1].pos == CS_POS_UR,
          "a second line written, the first as it was (%u, \"%s\")", g_fcs_parts, g_fcs_last.texts.t[1].s);
    /* Four refusals as long as they come: as much of them as the page
     * holds, and the page still itself. */
    g_fcs_refuse_osd = 2;
    set_switch(nth_of(&lv_switch_class, 1), 0);
    CHECK(camset_save_wait("refused part of it"), "four long refusals: the toast says so");
    CHECK(find("The camera refused: SetOSD 0: ", 1) && find("; SetOSD 2: ", 1) && !find("; SetOSD 3: ", 1) &&
              find("Date and time", 0), "the page shows what fits of them (%d)", ui_page_top() != NULL);
    g_fcs_refuse_osd = 1;
    set_switch(nth_of(&lv_switch_class, 1), 0);
    CHECK(camset_save_wait("refused part of it"), "a refusal: the toast says so");
    CHECK(find("The camera refused: DeleteOSD: the OSD cannot be changed", 1), "and the page too");
    shot("camset_refused");
    /* Nothing taken at all: said so, and what was set stays to be saved again. */
    g_fcs_refuse_osd = 3;
    ta = in_row("Name", &lv_textarea_class);
    if (ta) lv_textarea_set_text(ta, "Hall");
    CHECK(camset_save_wait("no answer from the camera") && !find("already has these settings", 1), "a write that failed: not told as done");
    run_slept(200);
    ta = in_row("Name", &lv_textarea_class);
    CHECK(ta && !strcmp(lv_textarea_get_text(ta), "Hall") && find("Not written: ", 1), "the name set is still there (%s)",
          ta ? lv_textarea_get_text(ta) : "-");
    g_fcs_refuse_osd = 0;
    CHECK(camset_save_wait("Written to CAM1 and read back") && !strcmp(g_fcs_last.osd.name, "Hall"), "and saved the second time");

    test_camset_areas();

    nav_to("Maintenance");
    CHECK(wait_text("line 120", 3000) && find("line 71", 0) && !find("line 70", 0) && find("1-50 of 120", 0),
          "the camera's log, the newest first, a page of it");
    click_btn("Older " LV_SYMBOL_RIGHT);
    run(100);
    CHECK(find("line 70", 0) && !find("line 71", 0) && find("51-100 of 120", 0), "Older: the next page");
    click_btn("Check updates");
    CHECK(wait_text("Newer firmware: V5.00.R03", 3000) && find("Night picture improved.", 1), "a newer firmware: said");
    shot("camset_maint");
    click_btn("Reboot");
    run(100);
    CHECK(find("Reboot the camera CAM1?", 0) && !g_fcm_reboots, "a reboot is asked about");
    click_btn("Reboot");
    CHECK(wait_text("The camera restarts", 3000) && g_fcm_reboots == 1, "yes: sent once (%d)", g_fcm_reboots);

    click_btn("Restore defaults");
    run(100);
    CHECK(find("Restore the default settings of CAM1? Its address and password stay.", 0) && !g_fcm_defaults, "its defaults are asked about");
    click_btn("Restore");
    CHECK(wait_text("Defaults restored", 3000) && g_fcm_defaults == 1, "yes: sent once (%d)", g_fcm_defaults);

    nav_to("Info");
    CHECK(wait_text("IPC-DM-G6S", 3000) && find("V5.00.R02.000A", 0) && find("6 d 20 h", 0) && row_with("Build date"),
          "the model, the versions, how long it has run");
    shot("camset_info");

    button(BTN_RIGHT);
    run(100);
    CHECK(ui_page_top() == under && lv_screen_active() == under->scr, "closed: the Channels page as it was");
    CHECK(g_tiles[0].w == live0 && g_tiles[1].w > 0, "... and the live view's tiles (%d, %d)", g_tiles[0].w, live0);
    test_camset_hole();

    /* Opened again: what was read before is there at once, to be changed
     * and saved while the camera is read anew; what it has meanwhile shows. */
    ui_camset_open(0, UI_CAMSET_IMAGE);
    CHECK(wait_text("Brightness", 3000), "read");
    button(BTN_RIGHT);
    run(100);
    int con0 = g_fcs_os.image.contrast;
    g_fcs_read_ms = 700;
    g_fcs_os.image.contrast = con0 + 3;
    w = g_fcs_writes;
    ui_camset_open(0, UI_CAMSET_IMAGE);
    run(50);
    ta = in_row("Brightness", &lv_slider_class);
    CHECK(ta && find("Reading the camera", 1), "shown at once, read under it");
    if (ta) lv_slider_set_value(ta, 44, LV_ANIM_OFF);
    click_btn(TR(S_SAVE));
    for (int t = 0; t < 40 && (g_fcs_writes == w || find("the camera...", 1)); ++t) run_slept(100);
    ta = in_row("Contrast", &lv_slider_class);
    CHECK(g_fcs_writes == w + 1 && g_fcs_last.image.brightness == 44 && ta && lv_slider_get_value(ta) == con0 + 3,
          "saved after the reading, with what the camera had of its own (%d, %d)", g_fcs_writes - w,
          ta ? (int)lv_slider_get_value(ta) : -1);
    g_fcs_read_ms = 0;
    button(BTN_RIGHT);
    run(100);

    /* Another camera chosen in the header, with changes: asked first, the
     * choice as it was meanwhile. */
    ui_camset_open(1, UI_CAMSET_IMAGE);
    CHECK(wait_text("This camera has none of these settings.", 3000), "Yard: no image settings: said");
    cam = first_of(ui_page_top()->tools, &lv_dropdown_class);
    CHECK(camset_pic(1), "CAM2's picture");
    CHECK(cam && lv_dropdown_get_selected(cam) == 1 && !strncmp(lv_dropdown_get_options(cam), "D01-", 4),
          "CAM2 chosen of %s", cam ? lv_dropdown_get_options(cam) : "-");
    dd_pick(cam, 0);
    CHECK(wait_text("Brightness", 3000) && lv_dropdown_get_selected(cam) == 0, "CAM1 chosen: the same sub-page of it");
    ta = in_row("Brightness", &lv_slider_class);
    if (ta) lv_slider_set_value(ta, 33, LV_ANIM_OFF);
    dd_pick(cam, 1);
    CHECK(ui_popup_is_open() && find("Discard", 1) && lv_dropdown_get_selected(cam) == 0, "changes: asks first");
    click_btn("Discard");
    CHECK(wait_text("This camera has none of these settings.", 3000) && lv_dropdown_get_selected(cam) == 1,
          "discarded: the other camera");

    /* Restore defaults said yes to while the log is still read, and another
     * camera chosen: it goes to the one it was asked about. */
    g_fcm_slow_ms = 600;
    int fd0 = g_fcm_defaults;
    nav_to("Maintenance");
    run_slept(200);
    click_btn("Restore defaults");
    run(100);
    CHECK(find("Restore the default settings of CAM2?", 1), "CAM2's defaults are asked about");
    click_btn("Restore");
    dd_pick(cam, 0);
    for (int t = 0; t < 40 && g_fcm_defaults == fd0; ++t) run_slept(100);
    CHECK(g_fcm_defaults == fd0 + 1 && !strcmp(g_fcm_whose, "192.168.1.11"), "CAM2 restored, not the one chosen after (%s)", g_fcm_whose);
    g_fcm_slow_ms = 0;
    dd_pick(cam, 1);
    run_slept(300);

    /* The NETIP camera: XM's names, GOP in seconds, no profile. */
    nav_to("Encode");
    lv_obj_t *res = wait_text("GOP, s", 3000) ? in_row("Resolution", &lv_dropdown_class) : NULL;
    sel[0] = 0;
    if (res) lv_dropdown_get_selected_str(res, sel, sizeof sel);
    CHECK(res && !row_with("Profile") && !strcmp(sel, "1920x1080 (1080P)") &&
              strstr(lv_dropdown_get_options(res), "2560x1440 (4M)"),
          "Yard over NETIP: 1080P of XM's names, GOP in seconds, no profile (%s)", sel);
    lv_obj_t *q = in_row("Quality", &lv_dropdown_class), *br = in_row("Bitrate, kbit/s", &lv_textarea_class),
             *cd = in_row("Codec", &lv_dropdown_class), *fr = in_row("Frame rate", &lv_dropdown_class);
    CHECK(cd && !strcmp(lv_dropdown_get_options(cd), "H.264\nH.264+\nH.265\nH.265+\nH.265++"), "its codecs with their smart modes");
    CHECK(greyed(in_row("Enabled", &lv_switch_class)) && in_row("Sound", &lv_switch_class) && q && br && fr,
          "the main stream's switch shown, always on; its sound; quality and rate drop-downs");
    CHECK(greyed(br) && !strcmp(lv_textarea_get_text(br), "2662"), "VBR: the bitrate shown, not set");
    shot("camset_netip");
    dd_pick(q, 5);
    CHECK(!strcmp(lv_textarea_get_text(br), "5324") && lv_dropdown_get_option_count(fr) == 25,
          "Best: 5324 kbit/s (%s)", lv_textarea_get_text(br));
    dd_pick(res, 2);
    run(50);
    sel[0] = 0;
    lv_dropdown_get_selected_str(fr, sel, sizeof sel);
    CHECK(lv_dropdown_get_option_count(fr) == 22 && !strcmp(sel, "22"),
          "4M: the power left by the sub-stream gives 22 pictures a second, not 25 (%s of %u)", sel,
          (unsigned)lv_dropdown_get_option_count(fr));
    lv_obj_t *sub = find("Sub-stream", 0);
    CHECK(sub && !find("704x576 (D1)", 1), "D1 does not go with it");
    dd_pick(in_row("Bitrate mode", &lv_dropdown_class), 0);
    CHECK(!greyed(br) && greyed(q), "CBR: the bitrate set, the quality without effect");
    CHECK(camset_save_wait("Written to CAM2 and read back") && g_fcs_last.stream[0].fps == 22 &&
              g_fcs_last.stream[1].res.w == 800 && g_fcs_last.stream[0].rc == CS_RC_CBR && g_fcs_last.stream[0].quality == 6,
          "written as shown (%d fps, the sub %d wide)", g_fcs_last.stream[0].fps, g_fcs_last.stream[1].res.w);
    while (ui_page_top()) button(BTN_RIGHT);
    run(100);
}

/* IPC Settings > All channels: a table of every camera's Encode or Light,
 * a choice in its first row to all that offer it. */
static lv_obj_t *all_dd(int k)          /* the first row's drop-down k */
{
    lv_obj_t *row = lv_obj_get_parent(find("To all", 0));
    return lv_obj_get_child(lv_obj_get_child(row, 1 + k), 0);
}

static lv_obj_t *all_cell(int row, int k)       /* camera `row`'s cell k */
{
    lv_obj_t *to = lv_obj_get_parent(find("To all", 0));
    lv_obj_t *body = lv_obj_get_child(lv_obj_get_parent(to), lv_obj_get_index(to) + 1);
    return lv_obj_get_child(lv_obj_get_child(body, row), 1 + k);
}

static const char *all_text(int row, int k) { return lv_label_get_text(lv_obj_get_child(all_cell(row, k), 0)); }

static void all_pick(lv_obj_t *dd, const char *text)
{
    dd_pick_text(dd, text);
    lv_obj_send_event(dd, LV_EVENT_VALUE_CHANGED, NULL);
    run(50);
}

static int all_full(int ch, unsigned parts, const ui_cs_set_t *base, const ui_cs_set_t *want) { return (void)ch, (void)parts, (void)base, (void)want, -1; }

static void test_camset_all(void)
{
    enum { CODEC, RES, FPS, RC, QUALITY, BITRATE, GOP, SOUND };
    while (ui_page_top()) button(BTN_RIGHT);
    run(VG_DURATION_TOAST);
    fcs_reset();
    /* two cameras, one of each kind, one switched off, one that does not
     * answer; the list as it was after */
    char *back = config_get_json("cameras", 0);
    static const char two[] = "[{\"protocol\":\"rtsp\",\"host\":\"192.168.1.10\",\"name\":\"Gate\"},"
                              "{\"protocol\":\"netip\",\"host\":\"192.168.1.11\",\"name\":\"Yard\"},"
                              "{\"protocol\":\"rtsp\",\"host\":\"192.168.1.12\",\"name\":\"Spare\",\"enabled\":false},"
                              "{\"protocol\":\"rtsp\",\"host\":\"192.168.1.13\",\"name\":\"Garage\"}]";
    schema_errors_t se = { 0 };
    CHECK(back && config_put_json("cameras", two, strlen(two), &se) == CONFIG_OK, "the cameras: %s", se.n ? se.e[0].msg : "");
    run(300);
    fake_camset(&g_model);
    ui_camset_open(0, UI_CAMSET_ENCODING);
    wait_text("Main stream", 3000);
    nav_to("Image");
    CHECK(!find("All channels", 0) || lv_obj_has_flag(lv_obj_get_parent(find("All channels", 0)), LV_OBJ_FLAG_HIDDEN),
          "Image: no All channels");
    nav_to("Encode");
    click_btn("All channels");
    run(100);
    for (int t = 0; t < 200 && find("Reading the cameras", 1); ++t) run_slept(20);
    CHECK(find("Encode: All channels", 0) && find("To all", 0) && !strcmp(all_text(0, RES), "1920x1080") &&
              !strcmp(all_text(1, CODEC), "H.265+"), "Encode's All channels: every camera's (%s, %s)",
          all_text(0, RES), all_text(1, CODEC));
    CHECK(!strcmp(all_text(0, GOP), "2") && !strcmp(all_text(1, GOP), "2"), "GOP in seconds for both (%s)",
          all_text(0, GOP));
    CHECK(lv_obj_has_state(all_cell(1, BITRATE), LV_STATE_DISABLED) && !strcmp(all_text(0, SOUND), "-"),
          "VBR's bitrate not set; no sound switch: a dash");
    lv_obj_t *save = btn(TR(S_SAVE));
    CHECK(save && lv_obj_has_state(save, LV_STATE_DISABLED), "nothing chosen: nothing to save");
    shot("camset_all_encode");
    /* one only the NETIP camera has, one both have, one capped by each */
    all_pick(all_dd(CODEC), "H.265++");
    CHECK(!strcmp(all_text(0, CODEC), "H.264") && !strcmp(all_text(1, CODEC), "H.265++"),
          "H.265++: where there is one (%s, %s)", all_text(0, CODEC), all_text(1, CODEC));
    all_pick(all_dd(RES), "2560x1440 (4M)");
    CHECK(!strcmp(all_text(0, RES), "1920x1080") && !strcmp(all_text(1, RES), "2560x1440") &&
              !strcmp(all_text(1, FPS), "22"), "4M likewise, its frame rate what the camera's power leaves (%s)",
          all_text(1, FPS));
    all_pick(all_dd(GOP), "4");
    CHECK(!strcmp(all_text(0, GOP), "4") && !strcmp(all_text(1, GOP), "4"), "4 seconds for both");
    /* a cell by itself */
    click_obj(all_cell(0, FPS));
    run(100);
    lv_obj_t *dd = lv_group_get_focused(ui_popup_group());
    CHECK(dd && lv_obj_check_type(dd, &lv_dropdown_class) && lv_dropdown_is_open(dd) &&
              lv_dropdown_get_selected(dd) == 24, "a cell clicked: its choices open, the one it has selected");
    if (dd) all_pick(dd, "10");
    run(100);
    CHECK(!strcmp(all_text(0, FPS), "10") && !strcmp(all_text(1, FPS), "22") &&
              !strcmp(all_text(0, GOP), "4"), "only that camera's (%s)", all_text(0, FPS));
    click_text("Sub-stream");
    all_pick(all_dd(FPS), "5");
    click_text("Main stream");
    CHECK(!strcmp(all_text(0, FPS), "10"), "the main stream's choices kept while the other is shown");
    int w0 = g_fcs_writes;
    lv_obj_t *cams = lv_obj_get_parent(lv_obj_get_parent(all_cell(0, 0)));
    int n = (int)lv_obj_get_child_count(cams);
    CHECK(n == 3 && find_in(cams, "D04", 1) && !find_in(cams, "D03", 1), "the camera switched off is not listed (%d)", n);
    int dashes = 0;
    for (int k = 0; k <= SOUND; ++k) dashes += !strcmp(all_text(2, k), "-");
    CHECK(dashes == SOUND + 1 && !find_in(cams, "no answer", 1), "the one that cannot be read: a dash in each column (%d)", dashes);
    --n;                                        /* nothing to write to it */
    click_btn(TR(S_SAVE));
    CHECK(wait_text("cameras and read back", 5000) && !find("To all", 0) && g_fcs_writes == w0 + n,
          "Save: every camera written once, the window closed (%d of %d)", g_fcs_writes - w0, n);
    CHECK(g_fcs_os.stream[0].fps == 10 && g_fcs_os.stream[0].gop == 40 && g_fcs_os.stream[1].fps == 5 &&
              g_fcs_ns.stream[0].codec == CS_CODEC_H265PP && g_fcs_ns.stream[0].res.w == 2560 && g_fcs_ns.stream[0].gop == 4 &&
              g_fcs_ns.stream[1].fps == 5, "as chosen (%d fps, GOP %d; %d)", g_fcs_os.stream[0].fps, g_fcs_os.stream[0].gop,
          g_fcs_ns.stream[1].fps);
    CHECK(wait_text("GOP, frames", 3000), "the page under it read again");
    run(VG_DURATION_TOAST + 500);
    nav_to("Light");
    click_btn("All channels");
    run(100);
    for (int t = 0; t < 200 && find("Reading the cameras", 1); ++t) run_slept(20);
    CHECK(find("Light: All channels", 0) && !strcmp(all_text(0, 0), "Auto") && !strcmp(all_text(1, 0), "-"),
          "Light: CAM1's; CAM2 has none (%s)", all_text(1, 0));
    shot("camset_all_light");
    all_pick(all_dd(0), "B/W");
    all_pick(all_dd(3), "Off");
    click_btn(TR(S_SAVE));
    CHECK(wait_text("read back", 5000) && g_fcs_os.image.daynight == CS_DN_NIGHT && g_fcs_os.x.v[CS_X_WHITE] == 3,
          "B/W, the light off, on those that have them");
    /* Cancel: nothing goes out */
    run(VG_DURATION_TOAST + 500);
    w0 = g_fcs_writes;
    click_btn("All channels");
    run(100);
    all_pick(all_dd(0), "Color");
    /* no room for the write: the row says so, Save is there to try again */
    const ui_camset_t *real = g_model.camset;
    ui_camset_t full = *real;
    full.write = all_full;
    g_model.camset = &full;
    click_btn(TR(S_SAVE));
    run(100);
    CHECK(find("try again", 1) && !lv_obj_has_state(btn(TR(S_SAVE)), LV_STATE_DISABLED) && !strcmp(all_text(0, 0), "Color"),
          "not taken: said, the choice kept, Save again");
    g_model.camset = real;
    click_btn(TR(S_CANCEL));
    run(200);
    CHECK(!find("To all", 0) && g_fcs_writes == w0 && ui_page_top(), "Cancel: nothing written, IPC Settings still there");
    while (ui_page_top()) button(BTN_RIGHT);
    run(VG_DURATION_TOAST);
    config_put_json("cameras", back, strlen(back), &se);
    free(back);
    run(300);
    fake_camset(&g_model);
}

static void shots_camset(void)
{
    click_text("IPC Settings");
    wait_text("Main stream", 3000);
    g_fcs_xm = 1;
    dd_pick(first_of(ui_page_top()->tools, &lv_dropdown_class), 1);
    wait_text("GOP, s", 3000);
    shot("ipc-encode");
    for (int k = 0; k < 2; ++k) {
        nav_to(k ? "Light" : "Encode");
        g_fcs_xm = !k;
        click_btn("All channels");
        run(100);
        for (int t = 0; t < 200 && find("Reading the cameras", 1); ++t) run_slept(20);
        shot(k ? "ipc-all-light" : "ipc-all-encode");
        click_btn(TR(S_CANCEL));
        run(100);
    }
    nav_to("Encode");
    dd_pick(first_of(ui_page_top()->tools, &lv_dropdown_class), 0);
    wait_text("GOP, frames", 3000);
    static const char *const k[][2] = { { "Light", "ipc-light" }, { "Image", "ipc-image" },
                                        { "OSD", "ipc-osd" },
                                        { "Privacy masks", "ipc-masks" }, { "ROI", "ipc-roi" }, { "Detection", "ipc-detection" },
                                        { "Maintenance", "ipc-maintenance" }, { "Info", "ipc-info" } };
    for (size_t i = 0; i < sizeof k / sizeof k[0]; ++i) {
        nav_to(k[i][0]);
        for (int t = 0; t < 20; ++t) {          /* its worker's answer */
            run(50);
            struct timespec ts = { 0, 5 * 1000000L };
            nanosleep(&ts, NULL);
        }
        shot(k[i][1]);
        lv_obj_t *sl = i == 1 ? in_row("Gain", &lv_slider_class) : NULL;
        if (sl) {
            lv_obj_scroll_to_view_recursive(sl, LV_ANIM_OFF);
            shot("ipc-image-end");
        }
    }
    button(BTN_RIGHT);
    run(100);
}

/* Operation > Maintenance: the scheduled reboot's and the watchdog's
 * forms, nothing above them; set weekly and saved; a bad time refused. */
static void test_maintenance(void)
{
    memset(&g_fmaint, 0, sizeof g_fmaint);
    g_fmaint.wd_enabled = g_fmaint.wd_armed = g_fmaint.wd_fed = g_fmaint.wd_magic_close = 1;
    g_fmaint.wd_timeout = 60;
    snprintf(g_fmaint.wd_driver, sizeof g_fmaint.wd_driver, "Hisilicon Watchdog");
    snprintf(g_fmaint.wd_state, sizeof g_fmaint.wd_state, "fed every second");
    ui_operation_open(UI_OPERATION_MAINT);
    run(300);
    CHECK(!find("Next reboot", 1) && !find("fed every second", 1) && !find("Hisilicon Watchdog", 1) &&
          find("Scheduled reboot", 0) && find("Schedule", 0),
          "Maintenance: the settings only, no Now block");
    lv_obj_t *sched = nth_of(&lv_dropdown_class, 0), *day = nth_of(&lv_dropdown_class, 1);
    CHECK(sched && day, "the schedule and the day");
    if (sched) dd_pick_text(sched, "weekly");
    if (day) dd_pick_text(day, "sat");
    lv_textarea_set_text(textarea(0), "04:30");
    click_btn("Save");
    run(300);
    vigil_config_t *c = malloc(sizeof *c);
    config_get(c);
    CHECK(!strcmp(c->reboot.schedule, "weekly") && !strcmp(c->reboot.day, "sat") && !strcmp(c->reboot.time, "04:30") &&
          c->watchdog.enabled && c->watchdog.timeout == 60,
          "saved: %s %s %s", c->reboot.schedule, c->reboot.day, c->reboot.time);
    lv_textarea_set_text(textarea(0), "24:30");
    click_btn("Save");
    run(300);
    CHECK(find("must be HH:MM", 1) && find("Not saved", 1), "a bad time: refused, said at the field");
    click_btn("Cancel");
    quiet();
    run(300);
    shot("operation_maintenance");
    const char *off = "{\"schedule\":\"off\",\"day\":\"sun\",\"time\":\"03:00\"}";
    schema_errors_t e = { 0 };
    config_put_json("reboot", off, strlen(off), &e);
    free(c);
    memset(&g_fmaint, 0, sizeof g_fmaint);
    if (ui_popup_is_open()) click_text("Discard");
    for (int i = 0; i < 4 && ui_page_top(); ++i) button(BTN_RIGHT);
    run(200);
}

/* ---- Operation > Mode --------------------------------------------------------------------- */

/* A refused channel square numbered `num` (ui_chan_btn_refuse). */
static lv_obj_t *refused_chan(lv_obj_t *o, const char *num)
{
    if (lv_obj_check_type(o, &lv_button_class) && ui_chan_btn_refused(o) && lv_obj_get_child_count(o) &&
        lv_obj_check_type(lv_obj_get_child(o, 0), &lv_label_class) &&
        !tcmp(lv_label_get_text(lv_obj_get_child(o, 0)), num))
        return o;
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *r = refused_chan(lv_obj_get_child(o, (int32_t)i), num);
        if (r) return r;
    }
    return NULL;
}

/* A channel button numbered `num`, refused or not. */
static lv_obj_t *chan_btn_of(lv_obj_t *o, const char *num)
{
    if (lv_obj_check_type(o, &lv_button_class) && lv_obj_get_child_count(o) &&
        lv_obj_check_type(lv_obj_get_child(o, 0), &lv_label_class) &&
        !tcmp(lv_label_get_text(lv_obj_get_child(o, 0)), num))
        return o;
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *r = chan_btn_of(lv_obj_get_child(o, (int32_t)i), num);
        if (r) return r;
    }
    return NULL;
}

/* The U-Boot environment as the Mode page's model reads it: fw_printenv
 * counted when it runs on the UI thread, and held (up to 5 s) while
 * g_fw_hold is set, as a slow flash would. */
static pthread_t g_ui_thread;
static int       g_fw_on_ui, g_fw_calls;
static volatile int g_fw_hold;
static int fw_run(const char *const *argv, const char *input, int timeout_s, char *out, size_t cap)
{
    (void)input;
    (void)timeout_s;
    if (cap) out[0] = 0;
    if (strncmp(argv[0], "fw_", 3)) return 127;
    __atomic_add_fetch(&g_fw_calls, 1, __ATOMIC_SEQ_CST);
    if (pthread_equal(pthread_self(), g_ui_thread)) ++g_fw_on_ui;
    for (int i = 0; i < 500 && g_fw_hold; ++i) usleep(10000);
    return 1;                               /* "not defined" */
}

/* The radio button of the Mode table's row `nth` (0-based). */
static lv_obj_t *mode_radio(int nth) { return nth_of(&lv_checkbox_class, nth); }

/* Operation > Mode: an NVR's channel counts; a hybrid DVR's table, a row
 * chosen that moves the IP cameras and has no room for one, the warning
 * and the red Apply; applied (this test's system is not one vigild
 * reboots: saved, in force), the analog inputs first; then a channel
 * picker for what only IP cameras have, the inputs greyed with the reason
 * under the pointer. The configuration goes back after. */
static int two_inputs(int ch) { return ch < 2; }

/* A channel's number with its camera's name: analog inputs and IP cameras
 * each count from 1. */
static void test_chan_label(void)
{
    int (*was)(int) = g_model.chan_analog;
    char a[16], b[16], c[16], l[64];
    g_model.chan_analog = two_inputs;
    ui_chan_num(1, a, sizeof a);
    ui_chan_num(2, b, sizeof b);
    ui_chan_num(5, c, sizeof c);
    CHECK(!strcmp(a, "A02") && !strcmp(b, "D01") && !strcmp(c, "D04"), "two inputs, then IP cameras from D01 (%s %s %s)", a, b, c);
    g_model.chan_analog = NULL;
    ui_chan_num(2, b, sizeof b);
    CHECK(!strcmp(b, "D03"), "no inputs: D03 (%s)", b);
    ui_chan_label(60, l, sizeof l);
    CHECK(!strcmp(l, "D61"), "no name: the number alone (%s)", l);
    g_model.chan_analog = was;
}

static void test_mode_page(void)
{
    test_chan_label();
    vigil_config_t *saved = malloc(sizeof *saved);
    config_get(saved);
    /* Three IP cameras, CAM1-CAM3; no mode chosen yet. */
    {
        const char *cams = "[{\"protocol\":\"rtsp\",\"host\":\"192.168.1.10\",\"name\":\"Gate\"},"
                           "{\"protocol\":\"rtsp\",\"host\":\"192.168.1.11\",\"name\":\"Yard\"},"
                           "{\"protocol\":\"rtsp\",\"host\":\"192.168.1.12\",\"name\":\"Garage\"}]";
        schema_errors_t e0 = { 0 };
        CHECK(saved->mode.ip == -1 && config_put_json("cameras", cams, strlen(cams), &e0) == CONFIG_OK,
              "three cameras: %s", e0.n ? e0.e[0].msg : "");
    }
    /* An NVR of 16 channels. */
    static const hal_mode_budget_t nvr = { .ip_max = 16, .channels_max = 16 };
    ui_mode_bridge_budget(&nvr);
    static const sys_ops_t fw_ops = { .run = fw_run };
    g_ui_thread = pthread_self();
    g_fw_on_ui = 0;
    sys_set_ops(&fw_ops);
    sys_set_managed(1);                 /* the words of a recorder that reboots */
    ui_operation_open(UI_OPERATION_MODE);
    run(300);
    CHECK(mode_radio(0) && !strcmp(lv_checkbox_get_text(mode_radio(0)), "1 channel") && mode_radio(4) &&
              !strcmp(lv_checkbox_get_text(mode_radio(4)), "10 channels") && mode_radio(5) &&
              !strcmp(lv_checkbox_get_text(mode_radio(5)), "16 channels") && !mode_radio(6),
          "an NVR: its channel counts");
    CHECK(!find("Now", 0) && !find("none chosen yet", 0), "no Now section: the row chosen is what is in force");
    CHECK(mode_radio(5) && lv_obj_has_state(mode_radio(5), LV_STATE_CHECKED) && find("In force", 0),
          "16 in force");
    if (mode_radio(2)) {
        lv_area_t a;
        lv_obj_get_coords(mode_radio(2), &a);
        click_at(a.x1 + UI_PX(10), (a.y1 + a.y2) / 2);
    }
    run(200);
    CHECK(find("Applying 8 channels restarts the recorder", 1) && btn("Apply and reboot"), "8: the warning, Apply");
    CHECK(find("Not verified", 0), "none of these ran on a board here");
    shot("operation_mode_nvr");
    while (ui_page_top()) button(BTN_RIGHT);
    run(200);

    /* An NVR whose decoders and analytics share its video memory: the
     * picture size and the display above, each row's analytics (an
     * NT98332's decoder figures, 280 MB of video memory). */
    {
        static const hal_mem_point_t det[] = { { 704, 576, 2948 }, { 1920, 1080, 10624 } };
        static const hal_mem_point_t key[] = { { 1920, 1080, 7268 }, { 3840, 2160, 16341 }, { 4000, 3000, 21868 } };
        static const hal_mem_budget_t mb = {
            .video_kb = 280 * 1024, .base_kb = 46296, .plane_kb = 40960, .gui_kb = 8160, .zero_kb = 12800,
            .dec = NVR_FX_NT_DEC, .det_chan = det, .n_det_chan = 2, .key = key, .n_key = 3, .main_decoders = 2,
            .max_w = 4096, .max_h = 4096, .det_kb = 600, .plate_kb = 1648, .face_kb = 1024, .embed_kb = 64,
            .det_arena_kb = 7576, .plate_arena_kb = 13100, .face_arena_kb = 1007, .embed_arena_kb = 22701,
            .det_us = 15300, .plate_us = 30000, .face_us = 3600, .embed_us = 20000, .npu_us = 1000000,
            .analytics = 1, .measured = 1,
        };
        ui_mode_bridge_mem(&mb);
        ui_operation_open(UI_OPERATION_MODE);
        run(300);
        CHECK(find("Max Resolution", 0) && find("Sub-stream playback", 0) && find("Local display", 0) && find("Face search", 0) &&
                  mode_radio(0) && !strcmp(lv_checkbox_get_text(mode_radio(0)), "4 channels") && mode_radio(3) &&
                  !strcmp(lv_checkbox_get_text(mode_radio(3)), "16 channels") && !mode_radio(4),
              "an NVR's trade: picture size, display, 4/9/10/16 channels, the kinds as columns");
        {
            lv_obj_t *rd = nth_of(&lv_dropdown_class, 0), *pd = nth_of(&lv_dropdown_class, 2);
            CHECK(rd && !strcmp(lv_dropdown_get_options(rd), "2MP\n4MP\n5MP\n8MP\n12MP"),
                  "Max Resolution: 2MP, 4MP, 5MP, 8MP, 12MP (%s)", rd ? lv_dropdown_get_options(rd) : "-");
            CHECK(pd && !strncmp(lv_dropdown_get_options(pd), "1", 1), "Playback: numbers (%s)",
                  pd ? lv_dropdown_get_options(pd) : "-");
        }
        CHECK(find("does not fit", 0) && mode_radio(3) && lv_obj_has_state(mode_radio(3), LV_STATE_CHECKED),
              "12MP's two main streams: 16 channels do not fit; the 16 in force chosen");
        CHECK(!find("Now", 0) && !find("Analysed", 0) && !find("takes effect after the reboot", 0),
              "no Now section, no Analysed column, nothing pending");
        shot("operation_mode_nvr_trade");
        /* a trade saved that this start did not lay out: one line */
        while (ui_page_top()) button(BTN_RIGHT);
        nvr_boot_set(NVR_RES_2MP, HAL_DISP_LIVE, 16);
        ui_operation_open(UI_OPERATION_MODE);
        run(300);
        CHECK(find("Saved: takes effect after the reboot.", 1), "pending: takes effect after the reboot");
        nvr_boot_set(NVR_RES_NONE, HAL_DISP_LIVE, 0);
        while (ui_page_top()) button(BTN_RIGHT);
        ui_operation_open(UI_OPERATION_MODE);
        run(300);
        /* 16 channels at 2MP: what is greyed says why */
        lv_obj_t *dd = nth_of(&lv_dropdown_class, 0);
        if (dd) {
            lv_dropdown_set_selected(dd, 0);
            lv_obj_send_event(dd, LV_EVENT_VALUE_CHANGED, NULL);
        }
        run(200);
        if (mode_radio(3)) {
            lv_area_t a;
            lv_obj_get_coords(mode_radio(3), &a);
            click_at(a.x1 + UI_PX(10), (a.y1 + a.y2) / 2);
        }
        run(200);
        CHECK(find("16 channels: decoders", 1) && find("16 channels at 2MP, live view: the recorder reboots", 1),
              "2MP, 16 channels: its memory and the warning");
        shot("operation_mode_nvr_2mp");
        /* the menus only: the grid's memory to the analytics */
        dd = nth_of(&lv_dropdown_class, 1);
        if (dd) {
            lv_dropdown_set_selected(dd, 1);
            lv_obj_send_event(dd, LV_EVENT_VALUE_CHANGED, NULL);
        }
        run(200);
        CHECK(find("Menus only here; cameras on the web and the app.", 1) && !find("Sub-stream playback", 0), "menus only: what it gives up");
        shot("operation_mode_nvr_menus");
        ui_mode_bridge_mem(NULL);
        while (ui_page_top()) button(BTN_RIGHT);
        run(200);
    }

    /* An SSR621Q's media heap (hal_sigmastar.c's measured figures): no
     * analytics engine, said once instead of columns of dashes; the rows
     * are what fits, and with the SDK's mi_vdec (4 decoders) why a split
     * of more does not. */
    {
        static hal_mem_budget_t mb = {
            .video_kb = 161788, .base_kb = 4096, .zero_kb = 1368, .dec = NVR_FX_SS_DEC, .main_decoders = 2,
            .shown_only = 1, .max_decoders = 32, .max_w = 4096, .max_h = 4096, .measured = 1,
        };
        ui_mode_bridge_mem(&mb);
        ui_operation_open(UI_OPERATION_MODE);
        run(300);
        CHECK(find("No analytics engine.", 1) && !find("Face search", 0) && !find("Detection", 0) &&
                  !find("For analytics", 0) && find("Video memory", 0) && !find("does not fit", 0),
              "no engine: said once, no kinds' columns; every row fits 157 MB at 12MP");
        CHECK(mode_radio(3) && lv_obj_has_state(mode_radio(3), LV_STATE_CHECKED) &&
                  find("16 channels: decoders 144 MB, 13 MB free.", 1) && !find("Only shown tiles decode", 0),
              "16 in force: what its decoders take, the grid's with a still beside it");
        shot("operation_mode_nvr_sigmastar");
        /* 4 at 12MP: full screen and a playback take more than the grid,
         * so 4 and 9 cost the same, and the row says why */
        if (mode_radio(0)) {
            lv_area_t a;
            lv_obj_get_coords(mode_radio(0), &a);
            click_at(a.x1 + UI_PX(10), (a.y1 + a.y2) / 2);
        }
        run(200);
        CHECK(find("4 channels: decoders 132 MB", 1) &&
                  find("Only shown tiles decode: full screen and 2 main streams take more than 4 tiles.", 1),
              "4 at 12MP: the main streams' figure, and why");
        shot("operation_mode_nvr_sigmastar_4ch");
        /* measured rates (as an NT98332's, every tile scaled at the 30 Hz
         * tick): 16 tiles near the pipeline's limit say so */
        while (ui_page_top()) button(BTN_RIGHT);
        static hal_mem_budget_t rt;
        rt = mb;
        rt.dec_pic_us = 100, rt.dec_mpx_us = 1800, rt.dec_busy_pct = 90, rt.rate_shown_only = 1;
        rt.tile_hz = HAL_TICK_HZ, rt.pipe_jobs_s = 1000;
        ui_mode_bridge_mem(&rt);
        ui_operation_open(UI_OPERATION_MODE);
        run(300);
        CHECK(find("Near the limit: 880 pictures and scaler jobs a second (of about 1000).", 1),
              "16 tiles near the pipeline's measured limit: said");
        shot("operation_mode_nvr_rates");
        ui_mode_bridge_mem(&mb);
        while (ui_page_top()) button(BTN_RIGHT);
        mb.max_decoders = 4;
        ui_operation_open(UI_OPERATION_MODE);
        run(300);
        CHECK(find("does not fit", 0) &&
                  find("16 channels: needs 16 decoders, it has 4.", 1),
              "the SDK's 4 decoders: 9 and 16 do not fit, the reason");
        shot("operation_mode_nvr_sigmastar_4dec");
        while (ui_page_top()) button(BTN_RIGHT);
        /* a HiSilicon NVR's (hal_hi_mpp.c): its MMZ, estimated from the
         * SDK's sizing (7 bytes a pixel a decoder), every channel decoded */
        static hal_mem_budget_t hi = {
            .video_kb = 96 * 1024, .base_kb = 40 * 1024, .dec = { .align = 16, .pics = 1, .pic_num = 7, .pic_den = 1 },
            .main_decoders = 1, .max_w = 4096, .max_h = 4096,
        };
        ui_mode_bridge_mem(&hi);
        ui_operation_open(UI_OPERATION_MODE);
        run(300);
        CHECK(find("Estimated, not measured.", 1) &&
                  find("No analytics engine.", 1),
              "an estimated board's figures: said so");
        shot("operation_mode_nvr_estimated");
        ui_mode_bridge_mem(NULL);
        while (ui_page_top()) button(BTN_RIGHT);
        run(200);
    }

    /* A hybrid DVR: 4 inputs, IP cameras beside them. */
    static const hal_mode_budget_t dvr = {
        .analog_inputs = 4,
        .analog_fmts = HAL_FMT_BIT(HAL_FMT_960H) | HAL_FMT_BIT(HAL_FMT_720P) | HAL_FMT_BIT(HAL_FMT_1080N) |
                       HAL_FMT_BIT(HAL_FMT_1080P),
        .analog_fmt = HAL_FMT_720P, .ip_fmts = HAL_FMT_BIT(HAL_FMT_1080P) | HAL_FMT_BIT(HAL_FMT_4M), .mixed = 1,
        /* Two IP cameras at most beside the inputs (the decoder would
         * take four at their sub-streams): a row where one of the three
         * cameras below has no room. */
        .ip_max = 2, .channels_max = 8, .enc_px_s = 4ull * 960 * 1080 * 25 * 5 / 4,
        .dec_px_s = 2ull * 1920 * 1080 * 25,
    };
    static const char *const verified[] = { "4x720p", NULL };
    hal_mode_budget_t *dv = malloc(sizeof *dv);
    *dv = dvr;
    dv->verified = verified;
    ui_mode_bridge_budget(dv);
    ui_operation_open(UI_OPERATION_MODE);
    run(300);
    CHECK(find("Channel modes", 0) && find("1080N", 0) && find("960H", 0) && find("IP 1080P", 0) && find("IP 4MP", 0),
          "the table's columns");
    shot("operation_mode_dvr");
    /* 4x720P + 2xIP 1080P: the table's 8th row (1080P: 2, +2, +1; 1080N: 3; 720P: 4x, then +2). */
    int row = -1;
    for (int i = 0; i < 20 && row < 0; ++i) {
        lv_obj_t *r = mode_radio(i);
        if (!r) break;
        lv_obj_t *line = lv_obj_get_parent(r);
        /* cells: 1080P 1080N 720P 960H IP1080P IP4MP */
        lv_obj_t *c720 = lv_obj_get_child(line, 3), *cip = lv_obj_get_child(line, 5);
        if (c720 && cip && !tcmp(lv_label_get_text(c720), "4") && !tcmp(lv_label_get_text(cip), "2")) row = i;
    }
    CHECK(row >= 0, "a row 4x720P + 2xIP 1080P");
    if (row >= 0) {
        lv_area_t a;
        lv_obj_get_coords(mode_radio(row), &a);
        click_at(a.x1 + UI_PX(10), (a.y1 + a.y2) / 2);
        run(200);
    }
    CHECK(find("CAM1 becomes CAM5, CAM2 becomes CAM6", 1), "the IP cameras move after the inputs");
    CHECK(find("No room for this IP camera", 1) && find("D03-Garage", 1), "CAM3 has no room, said");
    CHECK(find("Not verified: this mode", 1), "not run on a board: said");
    shot("operation_mode_renumber");
    CHECK(g_fw_on_ui == 0, "the U-Boot environment never read on the UI thread (%d times)", g_fw_on_ui);

    /* The zero channel's stream on: the rows that leave the encoder no
     * room for it say so (4x1080N fills it). */
    while (ui_page_top()) button(BTN_RIGHT);
    chmode_zero_t zs = { 720, 400, 15 };
    zero_stream_want(&zs);
    ui_operation_open(UI_OPERATION_MODE);
    run(300);
    CHECK(find("Stream: no room", 0) && !find("does not fit the mode in force", 0), "the stream on: a row without room for it says so");
    shot("operation_mode_zero");
    zero_stream_want(NULL);

    /* Applied, on a recorder that reboots: the environment held, the UI
     * goes on, Apply off and "Applying..." until the worker is done. */
    while (ui_page_top()) button(BTN_RIGHT);
    ui_operation_open(UI_OPERATION_MODE);
    run(300);
    if (row >= 0) {
        lv_area_t a;
        lv_obj_get_coords(mode_radio(row), &a);
        click_at(a.x1 + UI_PX(10), (a.y1 + a.y2) / 2);
        run(200);
    }
    click_btn("Apply and reboot");
    run(200);
    CHECK(ui_popup_is_open(), "asked first");
    int calls = __atomic_load_n(&g_fw_calls, __ATOMIC_SEQ_CST);
    g_fw_hold = 1;
    click_text("Apply and reboot");
    for (int i = 0; i < 100 && __atomic_load_n(&g_fw_calls, __ATOMIC_SEQ_CST) == calls; ++i) usleep(10000);
    run(300);
    vigil_config_t *c = malloc(sizeof *c);
    config_get(c);
    CHECK(find("Applying...", 1) && btn("Apply and reboot") &&
              lv_obj_has_state(btn("Apply and reboot"), LV_STATE_DISABLED) && c->mode.ip == -1 && g_fw_on_ui == 0,
          "applying in the background: the UI runs, Apply off, nothing saved yet");
    g_fw_hold = 0;
    for (int i = 0; i < 200 && !find("Saved: the recorder reboots", 1); ++i) {
        usleep(10000);
        run(100);
    }
    sys_set_ops(NULL);
    sys_set_managed(0);
    config_get(c);
    CHECK(c->mode.analog == 4 && !strcmp(c->mode.analog_format, "720p") && c->mode.ip == 2 &&
              !strcmp(c->cameras[0].addr.protocol, "capture") && !strcmp(c->cameras[4].name, "Gate") &&
              !strcmp(c->cameras[5].name, "Yard") && c->n_cameras == 6 && !c->cameras[6].addr.protocol[0],
          "applied: CAM1-4 inputs, Gate and Yard at CAM5 and CAM6 (%d cameras)", c->n_cameras);
    CHECK(c->cameras[4].rec_id == 1 && c->cameras[5].rec_id == 2, "their recordings with them");
    CHECK(find("Saved: the recorder reboots", 1), "said: it reboots");
    while (ui_page_top()) button(BTN_RIGHT);
    run(200);

    /* The inputs on the Channels page and in Channel info: never
     * "Connecting"; by CAM2's signal, live with the format its chip
     * detects, or no video. */
    an_set(UI_CH_CONNECTING, UI_SIGNAL_ON, "1080P (AHD)", 3);
    ui_channels_open();
    run(1100);
    CHECK(find("1080P (AHD)", 1) && !find("Connecting", 0) && find("Live", 0),
          "Channels: CAM2 live by its signal, its format");
    shot("channels_analog");
    an_set(UI_CH_NO_VIDEO, UI_SIGNAL_NONE, "", 3);
    run(1100);
    CHECK(find("No signal", 1) && find("No video", 0) && !find("Connecting", 0),
          "Channels: CAM2 without a signal, No video");
    while (ui_page_top()) button(BTN_RIGHT);
    an_set(UI_CH_CONNECTING, UI_SIGNAL_ON, "1080P (AHD)", 3);
    ui_channel_info_open();
    run(1100);
    CHECK(find("1080P (AHD)", 0) && !find("Connecting", 0), "Channel info: CAM2 live, its format as the resolution");
    shot("channel_info_analog");
    an_set(UI_CH_NO_VIDEO, UI_SIGNAL_NONE, "", 3);
    run(1100);
    CHECK(!find("1080P (AHD)", 0) && find("No video", 0) && !find("Connecting", 0), "Channel info: CAM2 No video");
    g_an_set = 0;
    while (ui_page_top()) button(BTN_RIGHT);
    run(200);

    /* Camera events on an analog input: it can be picked (its video loss
     * is its own), the rest greyed with the reason. */
    int was = g_model.channels;
    g_model.channels = 8;
    ui_alarm_open(UI_ALARM_CAMERAS);
    run(300);
    ev_cam_menu();
    CHECK(find("Analog inputs", 0) && find("IP cameras", 0), "the camera's list: IP cameras, then analog inputs");
    click_obj(ev_cam_item(1));
    run(100);
    lv_obj_t *mo = switch_in_row("Motion"), *vl = switch_in_row("Video loss");
    CHECK(mo && lv_obj_has_state(mo, LV_STATE_DISABLED) && vl && !lv_obj_has_state(vl, LV_STATE_DISABLED) &&
              find("An analog input reports its video loss only", 0) && find("An analog input: vigil reports", 1),
          "CAM2, an analog input: Video loss to switch on, the camera's events greyed with the reason");
    shot("events_camera_analog");
    while (ui_page_top()) button(BTN_RIGHT);
    run(200);

    /* AI > Activity counts an analog input's events too (its video loss,
     * the recorder's own detections): none greyed, each to choose. */
    ui_ai_open(UI_AI_ACTIVITY);
    run(300);
    CHECK(!refused_chan(lv_screen_active(), "1") && !refused_chan(lv_screen_active(), "2") &&
              !refused_chan(lv_screen_active(), "3"),
          "the analog inputs offered");
    lv_obj_t *b2 = chan_btn_of(lv_screen_active(), "2");
    if (b2) {
        int x, y;
        center_of(b2, &x, &y);
        click_at(x, y);
        run(300);
        CHECK(lv_obj_has_state(b2, LV_STATE_CHECKED), "CAM2, an analog input, chosen");
    } else CHECK(0, "CAM2's button");
    shot("ai_activity_analog");
    move_to(10, 10);
    while (ui_page_top()) button(BTN_RIGHT);
    run(200);
    g_model.channels = was;

    schema_errors_t e = { 0 };
    config_replace(saved, &e);
    ui_mode_bridge_budget(NULL);
    free(c);
    free(dv);
    free(saved);
    if (ui_popup_is_open()) click_text("Discard");
    for (int i = 0; i < 4 && ui_page_top(); ++i) button(BTN_RIGHT);
    run(200);
}

int main(int argc, char **argv)
{
    if (argc > 2 && !strcmp(argv[1], "--shots")) {
        g_out = argv[2];
        g_shots = 1;
        for (int i = 3; i < argc; ++i) {
            if (!strcmp(argv[i], "--scale") && i + 1 < argc) g_scale_opt = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--lint")) g_lint = 1;
            else if (!strcmp(argv[i], "--miss")) g_miss = 1;
            else if (!strcmp(argv[i], "--lang") && i + 1 < argc) g_lang_opt = argv[++i];
            else if (!strcmp(argv[i], "--formats") && i + 1 < argc) g_fmt_opt = argv[++i];   /* DD.MM.YYYY,12h */
        }
        g_pseudo = g_lang_opt && !strcmp(g_lang_opt, "pseudo");
        if (g_pseudo) ui_i18n_hook(pseudo);
        else if (g_lang_opt && g_miss) ui_i18n_hook(miss);
        mkdir(g_out, 0755);                     /* may be there */
        setenv("TZ", "UTC", 1);
        tzset();
        return shots();
    }
    if (argc > 3 && !strcmp(argv[1], "--live-search")) {
        g_out = argv[2];
        mkdir(g_out, 0755);
        return live_search(argv[3]);
    }
    g_out = argc > 1 ? argv[1] : ".";
    setenv("TZ", "UTC", 1);
    tzset();
    if (argc > 2 && !strcmp(argv[2], "--split")) return run_split(16, 0);   /* the live view's part alone */
    test_formats();
    test_layout_math();
    test_zoom_math();
    test_cam_url();

    /* More channels than the test platform has: each in a process of its
     * own, since LVGL and the UI are set up once per process. */
    static const struct { int ch, restart; } k_more[] = { { 16, 0 }, { 16, 1 }, { 64, 0 } };
    for (size_t i = 0; i < sizeof k_more / sizeof k_more[0]; ++i) {
        fflush(NULL);
        pid_t pid = fork();
        if (pid == 0) _exit(run_split(k_more[i].ch, k_more[i].restart));
        int st = 0;
        CHECK(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0,
              "the %d-channel run%s", k_more[i].ch, k_more[i].restart ? ", restarted" : "");
    }

    char path[512];
    snprintf(path, sizeof path, "%s/vigil.yaml", g_out);
    unlink(path);
    FILE *f = fopen(path, "w");
    fputs("version: 1\n"
          "cameras:\n"
          "  - url: \"rtsp://admin:secret@192.168.1.10/stream1\"\n"
          "    name: Gate\n"
          "  - url: \"netip://192.168.1.11/\"\n"
          "    name: Yard\n"
          "  - url: \"rtsp://192.168.1.12/live\"\n"
          "    enabled: false\n", f);
    fclose(f);
    CHECK(config_init(path) == 0, "config");

    lv_init();
    lv_tick_set_cb(fake_ms);
    lv_display_t *disp = lv_display_create(W, H);
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_XRGB8888);
    lv_display_set_buffers(disp, g_fb, NULL, sizeof g_fb, LV_DISPLAY_RENDER_MODE_DIRECT);
    lv_display_set_flush_cb(disp, flush_cb);

    if (ui_bridge_init(&g_model) < 0) return 1;
    test_status_sampler();
    g_model.chan_status = fake_status;
    g_model.next_event = fake_event;
    g_model.snapshot = fake_snapshot;
    g_model.snapshot_result = fake_snapshot_result;
    g_model.show_tiles = fake_tiles;
    g_model.now = fake_now;
    g_model.system_info = fake_info;
    g_model.status = fake_stat;
    fake_discovery(&g_model);
    fake_mgmt(&g_model);
    fake_ptz(&g_model);
    fake_ai(&g_model);
    fake_camset(&g_model);
    g_model.zero_status = fake_zero_status;
    ui_app_create(&g_model);

    if (pipe(g_mouse) < 0) return 1;
    fcntl(g_mouse[0], F_SETFL, O_NONBLOCK);
    static const input_hooks_t hooks = { ui_app_back, ui_app_key, ui_app_keyboards, ui_app_wheel, ui_app_key_up };
    lv_indev_t *ptr = input_evdev_create(disp, &hooks, 0);
    ui_app_set_pointer(ptr);
    ui_app_set_keypad(input_evdev_keypad());
    input_evdev_attach(g_mouse[0], "test mouse", 0, 0, 0, 0, 0);
    run(300);

    test_gap_check();
    test_live();
    test_navbar();
    test_context_and_full_screen();
    test_bell();
    test_snapshot_menu();
    test_submenu_hover();
    test_menu_and_settings();
    test_cameras();
    test_channels_bandwidth();
    test_channels_diag();
    test_link_ping_local();
    test_channels_discovery();
    test_channels_scroll();
    test_channels_manual();
    test_system();
    test_upgrade();
    test_logs_page();
    test_backup_pages();
    test_same_redacted_urls();
    test_channel_edit();
    test_stale_and_cancel();
    test_two_mice(ptr);
    test_keyboard_live();
    test_snapshot_keys();
    test_keyboard_settings();
    test_keyboard_dropdown();
    test_ptz();
    test_utc_color();
    test_signal_plate();
    test_analog_tile();
    test_keyboard_plug();
    test_empty_slot();
    test_session();
    test_maintenance();
    test_network_pages();
    test_network_aliases();
    test_storage_pages();
    test_raid_page();
    test_backup_page();
    test_system_pages();
    test_account_pages();
    test_display_pages();
    test_camera_event_icons();
    test_audio_selection();
    test_talk_chip();
    test_zoom_live();
    test_clock_digits();
    test_alarm_pages();
    test_ai_pages();
    test_ai_lost();
    test_pickers_36();
    test_camset_page();
    test_camset_all();
    test_cursor_plane(disp);
    test_playback_page();
    test_mode_page();
    test_ui_scale();
    test_ui_language();

    lv_mem_monitor_t mon;
    lv_mem_monitor(&mon);
    printf("LVGL heap: %u KB used at most of %u KB\n", (unsigned)(mon.max_used >> 10),
           (unsigned)(mon.total_size >> 10));
    /* Stopped with PLAYBACK open: LVGL deletes the live view before the
     * page over it, whose closing gives the live view its tiles back. */
    g_model.settling = fake_settling;
    ui_menu_open();
    click_text("PLAYBACK");
    CHECK(ui_play_is_open(), "PLAYBACK open at the stop");
    input_evdev_delete();
    int tiles = g_tile_calls;
    lv_deinit();
    CHECK(g_tile_calls == tiles, "no tiles given to a live view that is gone");
    close(g_mouse[1]);
    unlink(path);
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
