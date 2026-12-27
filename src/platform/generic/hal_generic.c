/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_generic.c — the platform without media hardware: any Linux host or
 * cloud instance. Channels ingest and record; nothing is decoded or shown,
 * and status goes to the log (frontend_headless.c). */
#define _POSIX_C_SOURCE 200809L
#include "hal.h"
#include "hal_analog.h"
#include "hal_capture.h"
#include "hal_decoder.h"
#include "hal_display.h"
#include "hal_audio.h"
#ifdef VIGIL_HAVE_ALSA
#include "alsa_out.h"
#endif
#include "vg_thread.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* The Mode's budgets: an NVR of vigild's channels. VIGIL_GENERIC_ANALOG=N
 * makes it a made-up hybrid DVR of N analog inputs instead, for trying
 * the Mode page and /api/v1/system/mode on a host: the figures are invented
 * (N inputs at 1080N, eight IP 1080P cameras decoded), and the memory
 * split is not set (no osmem). Its inputs start only with a file to play
 * (VIGIL_GENERIC_CAPTURE, below). VIGIL_GENERIC_SPLIT=MB makes either one
 * split MB of RAM through osmem as OpenIPC's HiSilicon images do (made-up
 * figures: 24 MB and 7 bytes an IP pixel, 15 an analog one, in steps of
 * 8 MB, Linux at least 40 MB), for the split set at start on a fake system
 * (tests/autosplit_test.py); "MB:nvr" splits by the NVR's table instead
 * (HAL_SPLIT_NVR, with VIGIL_NVR_BUDGET), Linux at least 80 MB. */
static hal_mode_budget_t g_nvr = { .ip_max = 64 };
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

static void split_init(hal_mode_budget_t *b, int mb)
{
    b->mem_mb = (unsigned)mb;
    b->mmz_base_mb = 24;
    b->mmz_analog_bpp = 15;
    b->mmz_ip_bpp = 7;
    b->mmz_step_mb = 8;
    b->os_min_mb = 40;
    b->split = 1;
}

static void caps_init(void)
{
    const char *sp = getenv("VIGIL_GENERIC_SPLIT");
    int mb = sp ? atoi(sp) : 0;
    int by_table = sp && strstr(sp, ":nvr") != NULL;
    if (mb >= 64 && mb <= 65536) {
        split_init(&g_nvr, mb);
        if (by_table) g_nvr.split = HAL_SPLIT_NVR, g_nvr.os_min_mb = 80, g_nvr.os_mb = 96;
        split_init(&g_dvr, mb);
    }
    const char *ds = getenv("VIGIL_GENERIC_STILL");
    g_caps.dec_still = ds && atoi(ds) > 0;
    const char *e = getenv("VIGIL_GENERIC_ANALOG");
    int n = e ? atoi(e) : 0;
    if (n <= 0 || n > 16) return;
    g_dvr.analog_inputs = n;
    g_dvr.enc_px_s = (uint64_t)n * 960 * 1080 * 25 * 5 / 4;
    g_caps.capture = n;
    g_caps.mode = &g_dvr;
}

int hal_init(unsigned w, unsigned h, const vg_mode_t *out)
{
    (void)w;
    (void)h;
    (void)out;
#ifdef VIGIL_HAVE_ALSA
    /* No screen here, so no card of its own choosing: sound only where
     * $VIGIL_ALSA_DEVICE names a device (a desktop's "default", a test's
     * file), which keeps a host's sound card out of every other run. */
    hal_caps();
    g_caps.audio_out = alsa_out_init("generic", NULL, 1);
#endif
    return 0;
}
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
/* No output; for the tests of Display > Output's API (try, keep, undo),
 * VIGIL_GENERIC_OUTPUTS="1920x1080@60,1280x720@60" makes up one with those
 * modes, the first in use and the monitor's own. Nothing is shown. */
#define GEN_OUTS 8
static vg_mode_t g_outs[GEN_OUTS], g_out_now;
static int       g_n_outs = -1;

static void outs_init(void)
{
    if (g_n_outs >= 0) return;
    g_n_outs = 0;
    const char *e = getenv("VIGIL_GENERIC_OUTPUTS");
    while (e && *e && g_n_outs < GEN_OUTS) {
        unsigned w, h, hz;
        if (sscanf(e, "%ux%u@%u", &w, &h, &hz) == 3) g_outs[g_n_outs++] = (vg_mode_t){ w, h, hz };
        e = strchr(e, ',');
        if (e) ++e;
    }
    if (g_n_outs) g_out_now = g_outs[0];
}

int hal_display_modes(vg_mode_t *out, int max)
{
    outs_init();
    int n = 0;
    for (; n < g_n_outs && n < max; ++n) out[n] = g_outs[n];
    return n;
}
void hal_display_mode(vg_mode_t *cur)
{
    outs_init();
    *cur = g_out_now;
}
int hal_display_set_mode(const vg_mode_t *m)
{
    outs_init();
    for (int i = 0; i < g_n_outs; ++i)
        if (g_outs[i].w == m->w && g_outs[i].h == m->h && g_outs[i].hz == m->hz) {
            g_out_now = *m;
            return 0;
        }
    return -1;
}
int hal_display_preferred(vg_mode_t *m)
{
    outs_init();
    if (!g_n_outs) return -1;
    *m = g_outs[0];
    return 0;
}

int  hal_dec_open(int ch, vg_codec_t codec, const vg_stream_info_t *si) { (void)ch; (void)codec; (void)si; return -1; }
int  hal_dec_send(int ch, const vg_au_t *au) { (void)ch; (void)au; return -1; }
/* Nothing is shown here. */
void hal_dec_catch_up(int ch, int on) { (void)ch; (void)on; }

void hal_dec_reset(int ch) { (void)ch; }
void hal_dec_close(int ch) { (void)ch; }
void hal_dec_stats(hal_dec_stats_t *out) { *out = (hal_dec_stats_t){ 0, 0, -1, -1 }; }

/* A picture decoded on the side (hal_decoder.h). This platform decodes
 * nothing; for the tests, VIGIL_GENERIC_STILL=1 makes one at the stream's
 * size (or `shrink` times smaller): a grey ramp left to right, video
 * range, as a decoder's. */
int hal_dec_still(vg_codec_t codec, const vg_stream_info_t *si, const vg_au_t *key, unsigned shrink, int timeout_ms,
                  hal_pic_t *pic, char *why, size_t cap)
{
    (void)codec, (void)timeout_ms;
    const char *e = getenv("VIGIL_GENERIC_STILL");
    if (!e || atoi(e) <= 0 || !key || !key->key || !si->width || !si->height) {
        snprintf(why, cap, "this platform decodes nothing");
        return -1;
    }
    unsigned w = si->width / shrink & ~1u, h = si->height / shrink & ~1u;
    unsigned char *y = malloc((size_t)w * h * 3 / 2);
    if (!y) {
        snprintf(why, cap, "out of memory");
        return -1;
    }
    unsigned char *u = y + (size_t)w * h, *v = u + (size_t)(w / 2) * (h / 2);
    for (unsigned r = 0; r < h; ++r)
        for (unsigned x = 0; x < w; ++x) y[(size_t)r * w + x] = (unsigned char)(16 + x * 219 / (w - 1));
    memset(u, 128, (size_t)(w / 2) * (h / 2) * 2);
    *pic = (hal_pic_t){ y, u, v, w, h, w, w / 2 };
    return 0;
}

/* ---- a made-up DVR's inputs, for the host tests -------------------------------------
 *
 * With VIGIL_GENERIC_ANALOG=N and VIGIL_GENERIC_CAPTURE=<an H.264
 * elementary stream>, each input "encodes" that file: its access units in
 * a loop at 25 a second (the sub-stream the same, or
 * VIGIL_GENERIC_CAPTURE_SUB's), as a board's encoder hands them over.
 * VIGIL_GENERIC_SIGNAL names a file of a character per input, 1 a
 * camera's signal, 0 none (read at each status; none: all have one);
 * VIGIL_GENERIC_CAPTURE_JPEG a JPEG every snapshot of an input returns.
 * A forced IDR (hal_cap_force_idr) starts the file again at its first
 * access unit, its keyframe; VIGIL_GENERIC_CAPTURE_NOIDR set: an encoder
 * that cannot be asked. */

#define CAP_MAX 16

typedef struct {
    pthread_mutex_t lock;
    pthread_t thr;
    int       running;
    volatile int stop;
    hal_cap_cb cb;
    void     *user;
    uint8_t  *data;                 /* the file */
    size_t    len;
    atomic_int idr;                 /* hal_cap_force_idr: the file's start next */
} fake_in_t;

static fake_in_t g_in[2][CAP_MAX] = {
    [0][0 ... CAP_MAX - 1] = { .lock = PTHREAD_MUTEX_INITIALIZER },
    [1][0 ... CAP_MAX - 1] = { .lock = PTHREAD_MUTEX_INITIALIZER },
};

static uint8_t *read_file(const char *path, size_t *len)
{
    FILE *f = path && *path ? fopen(path, "rb") : NULL;
    if (!f) return NULL;
    size_t cap = 1 << 16, n = 0;
    uint8_t *b = malloc(cap);
    while (b) {
        size_t r = fread(b + n, 1, cap - n, f);
        n += r;
        if (n < cap) break;
        uint8_t *nb = realloc(b, cap *= 2);
        if (!nb) {
            free(b);
            b = NULL;
        } else {
            b = nb;
        }
    }
    fclose(f);
    *len = n;
    return b;
}

/* The next NAL unit's start code at or after `at` (its first byte after
 * 00 00 01); len when none. */
static size_t nal_next(const uint8_t *d, size_t len, size_t at)
{
    for (size_t i = at; i + 3 <= len; ++i)
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) return i + 3;
    return len;
}

/* An access unit starts at an AUD, SPS or PPS, or at a slice whose
 * first_mb_in_slice is 0 (its ue(v)'s first bit 1) after a slice. */
static void *fake_main(void *arg)
{
    vg_thread_name("fake-dec");
    fake_in_t *f = arg;
    const uint8_t *d = f->data;
    size_t len = f->len, at = nal_next(d, len, 0), start = at >= 3 ? at - 3 : 0;
    int had_slice = 0;
    uint64_t pts = 0;
    while (!f->stop) {
        if (at >= len) {
            at = nal_next(d, len, 0);
            start = at - 3;
            had_slice = 0;
            continue;
        }
        size_t next = nal_next(d, len, at), end = next < len ? next - 3 : len;
        while (end > at && d[end - 1] == 0) --end;
        int type = d[at] & 0x1F, slice = type == 1 || type == 5;
        int first = slice && at + 1 < len && (d[at + 1] & 0x80);
        if (had_slice && (type == 9 || type == 7 || type == 8 || first)) {
            vg_au_t au = { .codec = VG_CODEC_H264, .data = d + start, .len = (at - 3) - start, .pts_us = pts };
            while (au.len && au.data[au.len - 1] == 0 && au.len > 4) --au.len;
            f->cb(f->user, &au);
            pts += 40000;
            nanosleep(&(struct timespec){ 0, 40 * 1000000L }, NULL);
            start = at - 3;
            had_slice = 0;
            if (atomic_exchange(&f->idr, 0)) {
                at = nal_next(d, len, 0);
                start = at - 3;
                continue;
            }
        }
        had_slice |= slice;
        at = next;
    }
    return NULL;
}

static int fake_start(int sub, int in, hal_cap_cb cb, void *user)
{
    if (in < 0 || in >= CAP_MAX || in >= g_caps.capture) return -1;
    const char *path = getenv(sub && getenv("VIGIL_GENERIC_CAPTURE_SUB") ? "VIGIL_GENERIC_CAPTURE_SUB"
                                                                          : "VIGIL_GENERIC_CAPTURE");
    fake_in_t *f = &g_in[sub][in];
    pthread_mutex_lock(&f->lock);
    int rc = -1;
    if (!f->running && (f->data = read_file(path, &f->len)) != NULL && nal_next(f->data, f->len, 0) < f->len) {
        f->cb = cb;
        f->user = user;
        f->stop = 0;
        rc = pthread_create(&f->thr, NULL, fake_main, f) == 0 ? 0 : -1;
        f->running = rc == 0;
    }
    if (rc < 0 && !f->running) {
        free(f->data);
        f->data = NULL;
    }
    pthread_mutex_unlock(&f->lock);
    return rc;
}

static void fake_stop(int sub, int in)
{
    if (in < 0 || in >= CAP_MAX) return;
    fake_in_t *f = &g_in[sub][in];
    pthread_mutex_lock(&f->lock);
    if (f->running) {
        f->stop = 1;
        pthread_join(f->thr, NULL);
        f->running = 0;
        free(f->data);
        f->data = NULL;
    }
    pthread_mutex_unlock(&f->lock);
}

int  hal_cap_start(int in, int ch, hal_cap_cb cb, void *user) { (void)ch; return fake_start(0, in, cb, user); }
void hal_cap_stop(int in) { fake_stop(0, in); }
int  hal_cap_sub_start(int in, hal_cap_cb cb, void *user) { return fake_start(1, in, cb, user); }
void hal_cap_sub_stop(int in) { fake_stop(1, in); }

int hal_cap_force_idr(int in, int sub)
{
    if (in < 0 || in >= CAP_MAX || getenv("VIGIL_GENERIC_CAPTURE_NOIDR")) return -1;
    fake_in_t *f = &g_in[sub ? 1 : 0][in];
    if (!f->running) return -1;
    atomic_store(&f->idr, 1);
    return 0;
}

void hal_cap_status(int in, hal_cap_status_t *st)
{
    memset(st, 0, sizeof *st);
    if (in < 0 || in >= g_caps.capture) return;
    /* $VIGIL_GENERIC_SIGNAL: a line of a 1 or 0 per input (its signal),
     * then a line per input of what the chip detects there ("AHD
     * 1080P25"; none or empty: "test input"). */
    char buf[CAP_MAX + 2] = "", fmt[64] = "";
    FILE *f = getenv("VIGIL_GENERIC_SIGNAL") ? fopen(getenv("VIGIL_GENERIC_SIGNAL"), "r") : NULL;
    if (f) {
        if (!fgets(buf, sizeof buf, f)) buf[0] = 0;
        for (int i = 0; i <= in; ++i)
            if (!fgets(fmt, sizeof fmt, f)) {
                fmt[0] = 0;
                break;
            }
        fclose(f);
    }
    fmt[strcspn(fmt, "\r\n")] = 0;
    st->known = 1;
    st->signal = (int)strlen(buf) <= in || buf[in] != '0';
    if (st->signal) {
        snprintf(st->format, sizeof st->format, "%.23s", fmt[0] ? fmt : "test input");
        st->w = 640;
        st->h = 360;
    }
}

int hal_cap_signal(int in)
{
    hal_cap_status_t st;
    hal_cap_status(in, &st);
    return st.signal;
}

int hal_cap_jpeg(int in, unsigned char **jpeg, size_t *len, int timeout_ms)
{
    (void)timeout_ms;
    *jpeg = NULL;
    *len = 0;
    if (in < 0 || in >= CAP_MAX || !g_in[0][in].running) return -1;
    *jpeg = read_file(getenv("VIGIL_GENERIC_CAPTURE_JPEG"), len);
    return *jpeg ? 0 : -1;
}

/* ---- hal_analog.h: a fake decoder chip ------------------------------------
 * Each capture input takes every coax command but "menu_close" (as AHD's
 * protocols; "cvi": all but the presets) and every picture adjustment.
 * What it is asked is appended to $VIGIL_GENERIC_ANALOG_LOG, a line each
 * ("coax IN CMD", "protocol IN NAME", "pic IN WHICH VALUE"), for the tests. */
static int g_coax_cvi[CAP_MAX];

static void analog_log(const char *fmt, int a, int b, int c, const char *s)
{
    const char *path = getenv("VIGIL_GENERIC_ANALOG_LOG");
    FILE *f = path && *path ? fopen(path, "a") : NULL;
    if (!f) return;
    if (s) fprintf(f, fmt, a, s);
    else fprintf(f, fmt, a, b, c);
    fputc('\n', f);
    fclose(f);
}

unsigned hal_analog_caps(int in)
{
    return in >= 0 && in < g_caps.capture && in < CAP_MAX ? HAL_ANALOG_COAX | HAL_ANALOG_PICTURE : 0;
}

unsigned hal_coax_cmds(int in)
{
    if (!hal_analog_caps(in)) return 0;
    unsigned all = (1u << HAL_COAX_CMDS) - 1;
    if (g_coax_cvi[in])
        return all & ~((1u << HAL_COAX_PRESET1) | (1u << HAL_COAX_PRESET2) | (1u << HAL_COAX_PRESET3));
    return all & ~(1u << HAL_COAX_MENU_CLOSE);
}

int hal_coax_protocol(int in, const char *proto, char *now, unsigned cap)
{
    if (!hal_analog_caps(in)) return -1;
    if (proto) {
        if (strcmp(proto, "auto") && strcmp(proto, "acp16") && strcmp(proto, "acp8") && strcmp(proto, "cvi"))
            return -1;
        g_coax_cvi[in] = !strcmp(proto, "cvi");
        analog_log("protocol %d %s", in, 0, 0, proto);
    }
    if (now && cap) snprintf(now, cap, "%s", g_coax_cvi[in] ? "cvi" : "acp16");
    return 0;
}

int hal_coax_send(int in, int cmd)
{
    if (cmd < 0 || cmd >= HAL_COAX_CMDS || !(hal_coax_cmds(in) & (1u << cmd))) return -1;
    analog_log("coax %d %d", in, cmd, 0, NULL);
    return 0;
}

int hal_pic_set(int in, int which, int value)
{
    if (!hal_analog_caps(in) || which < 0 || which >= HAL_PICS || value < 0 || value > 100) return -1;
    analog_log("pic %d %d %d", in, which, value, NULL);
    return 0;
}

/* The signal kinds: every capture input offers AHD, CVI, TVI and CVBS,
 * as a board that takes each camera at its own picture does (NA51068's
 * mixed slots: any kind on any input in one Mode), set to AHD; AUTO
 * keeps the one in force. Logged as "signal IN NAME". */
static int g_sig[CAP_MAX];

unsigned hal_signal_caps(int in)
{
    return hal_analog_caps(in) ? (1u << HAL_SIG_AHD) | (1u << HAL_SIG_TVI) | (1u << HAL_SIG_CVI) | (1u << HAL_SIG_CVBS)
                               : 0;
}

int hal_signal_now(int in)
{
    if (!hal_analog_caps(in)) return HAL_SIG_AUTO;
    return g_sig[in] ? g_sig[in] : HAL_SIG_AHD;
}

int hal_signal_set(int in, int sig)
{
    static const char *const k[HAL_SIGS] = { "auto", "cvbs", "ahd", "tvi", "cvi" };
    if (!hal_analog_caps(in) || sig < 0 || sig >= HAL_SIGS) return -1;
    if (sig && (hal_signal_caps(in) & (1u << sig))) g_sig[in] = sig;    /* else kept for another Mode */
    analog_log("signal %d %s", in, 0, 0, k[sig]);
    return 0;
}

/* The mode does not change what this platform does. */
void hal_mode_set(const hal_run_mode_t *m) { (void)m; }
/* No video memory to share here; VIGIL_NVR_BUDGET=<MB> gives the tests an
 * NT98332's decoder figures (hal_novatek.c dec_parts) with that much of
 * it: the Mode's NVR table, the API and the web page without a board.
 * VIGIL_NVR_BUDGET=<MB>:sigmastar[:<decoders>] an SSR621Q's instead
 * (hal_sigmastar.c's measured figures: no analytics engine, only the
 * tiles on screen decoded, mi_vdec's channels), <MB>:hisilicon a
 * Hi3536DV100's (hal_hi_mpp.c's, for VIGIL_GENERIC_SPLIT=<MB>:nvr). */
const hal_mem_budget_t *hal_mem_budget(void)
{
    static const hal_mem_point_t det[] = { { 704, 576, 2948 }, { 1920, 1080, 10624 } };
    static const hal_mem_point_t key[] = { { 1920, 1080, 7268 }, { 3840, 2160, 16341 }, { 4000, 3000, 21868 } };
    static hal_mem_budget_t b = {
        .base_kb = 46296, .plane_kb = 40960, .gui_kb = 8160, .zero_kb = 12800,
        .dec = { .align = 64, .pics = 3, .pic_num = 25, .pic_den = 16, .copy_num = 3, .copy_den = 8, .bs_num = 9,
                 .bs_den = 10, .bs_kb = 410 },
        .det_chan = det, .n_det_chan = 2, .key = key, .n_key = 3, .main_decoders = 2, .max_w = 4096,
        .max_h = 4096, .det_kb = 600, .plate_kb = 1648, .face_kb = 1024, .embed_kb = 64, .det_arena_kb = 7576,
        .plate_arena_kb = 13100, .face_arena_kb = 1007, .embed_arena_kb = 22701, .det_us = 15300,
        .plate_us = 30000, .face_us = 3600, .embed_us = 20000, .npu_us = 1000000, .analytics = 1, .measured = 1,
    };
    static const hal_mem_point_t ss_bs[] = { { 720, 576, 512 }, { 1920, 1088, 1024 }, { 2592, 1944, 2048 },
                                             { 8192, 8192, 4096 } };
    static hal_mem_budget_t ss = {
        .base_kb = 4096, .zero_kb = 1368,
        .dec = { .align = 32, .pics = 2, .pic_num = 19, .pic_den = 10, .pic_kb = 32, .bs_steps = ss_bs,
                 .n_bs_steps = 4, .work_kb = 172, .outs = 4, .out_w = 1920, .out_h = 1080, .once_num = 17,
                 .once_den = 25, .once_less_kb = 512 },
        .main_decoders = 2, .shown_only = 1, .max_w = 4096, .max_h = 4096, .measured = 1,
    };
    static hal_mem_budget_t hi = {
        .base_kb = 32 * 1024, .zero_bpp = 8,
        .dec = { .align = 16, .pics = 4, .pic_num = 8, .pic_den = 5, .bs_num = 11, .bs_den = 4, .work_kb = 608 },
        .main_pics = 6, .dec_refs = 2, .main_decoders = 1, .shown_only = 1, .side_subs = 7, .max_w = 4096, .max_h = 4096,
        .def_w = 3840, .def_h = 2160,
    };
    const char *e = getenv("VIGIL_NVR_BUDGET");
    char *end = NULL;
    unsigned mb = e ? (unsigned)strtoul(e, &end, 10) : 0;
    if (!mb) return NULL;
    if (end && !strncmp(end, ":sigmastar", 10)) {
        ss.video_kb = mb * 1024;
        ss.max_decoders = end[10] == ':' ? atoi(end + 11) : 32;
        return &ss;
    }
    if (end && !strcmp(end, ":hisilicon")) {
        hi.video_kb = mb * 1024;
        return &hi;
    }
    b.video_kb = mb * 1024;
    return &b;
}

/* No picture to read back: the zero channel shows the UI over black. */
void hal_display_grab_keep(int on) { (void)on; }
int  hal_display_grab(const hal_pic_t *pic) { (void)pic; return -1; }
int  hal_display_still(int ch, hal_pic_t *pic, int timeout_ms) { (void)ch; (void)pic; (void)timeout_ms; return -1; }

/* No margins or picture controls here (hal_caps: 0); sound only through
 * ALSA, when built with it and $VIGIL_ALSA_DEVICE names a device. */
int hal_display_set_margins(const vg_margins_t *m) { (void)m; return -1; }
int hal_display_set_picture(const vg_picture_t *p) { (void)p; return -1; }
/* A fixed output format whatever the camera's (hal_audio.h). */
void hal_audio_pick(unsigned src_rate, unsigned src_channels, unsigned *rate, unsigned *channels)
{
    (void)src_rate, (void)src_channels;
    *rate = 48000;
    *channels = 2;
}
#ifdef VIGIL_HAVE_ALSA
/* kept even before hal_init knows the card: in force once one opens */
int hal_audio_set_volume(unsigned volume, int mute) { alsa_out_set_volume(volume, mute); return g_caps.audio_out ? 0 : -1; }
int  hal_audio_open(unsigned rate, unsigned channels) { return g_caps.audio_out ? alsa_out_open(rate, channels) : -1; }
int  hal_audio_write(const int16_t *pcm, unsigned frames) { return alsa_out_write(pcm, frames); }
void hal_audio_close(void) { alsa_out_close(); }
#else
int hal_audio_set_volume(unsigned volume, int mute) { (void)volume; (void)mute; return -1; }
int  hal_audio_open(unsigned rate, unsigned channels) { (void)rate; (void)channels; return -1; }
int  hal_audio_write(const int16_t *pcm, unsigned frames) { (void)pcm; (void)frames; return -1; }
void hal_audio_close(void) {}
#endif
int  hal_audio_in_open(unsigned rate) { (void)rate; return -1; }
int  hal_audio_in_read(int16_t *pcm, unsigned frames, int timeout_ms) { (void)pcm; (void)frames; (void)timeout_ms; return -1; }
void hal_audio_in_close(void) {}
/* No buzzer known on these boards (alarm_actions.buzzer_gpio names one). */
int hal_buzzer(int on) { (void)on; return -1; }
int hal_soc_temp(void) { return HAL_TEMP_NONE; }
/* No alarm outputs vigil knows on these boards: alarm_actions.out_gpios. */
int hal_alarm_outs(void) { return 0; }
int hal_alarm_out(int n, int on) { (void)n; (void)on; return -1; }

/* ---- the zero channel's stream, made up --------------------------------------------
 *
 * No screen here. With VIGIL_GENERIC_ZERO=1 the platform says it encodes
 * one anyway, for the host tests of what serves the stream (RTSP /ch0,
 * the web interface's fMP4, the API's status): a picture of grey bars
 * with a white band that moves a step each picture, as I_PCM H.264
 * (fake_h264.c), at most 640x360, H.264 only. VIGIL_GENERIC_ZERO=2: the
 * same picture as MJPEG only (jpeg_enc.c, vigild's own), as a platform
 * whose encoder makes JPEG and nothing else (SigmaStar's i2m). No JPEG
 * encoder for the Console (hal_zero_jpeg). */

#include "hal_zero.h"
#include "fake_h264.h"
#include "../../app/jpeg_enc.h"

#define ZERO_MAX_W 640
#define ZERO_MAX_H 360

static struct {
    pthread_t      thr;
    int            running;
    volatile int   stop;
    hal_zero_cfg_t cfg;
    hal_cap_cb     cb;
    void          *user;
} g_zero;

static int zero_on(void)
{
    const char *e = getenv("VIGIL_GENERIC_ZERO");
    return e && atoi(e) > 0;
}

static vg_codec_t zero_codec(void)
{
    const char *e = getenv("VIGIL_GENERIC_ZERO");
    return e && atoi(e) == 2 ? VG_CODEC_MJPEG : VG_CODEC_H264;
}

void hal_zero_caps(hal_zero_caps_t *c)
{
    memset(c, 0, sizeof *c);
    if (!zero_on()) {
        c->why = "this platform has no screen to encode";
        return;
    }
    c->stream = 1;
    c->max_w = ZERO_MAX_W;
    c->max_h = ZERO_MAX_H;
    c->codecs = 1u << zero_codec();
    c->align = zero_codec() == VG_CODEC_MJPEG ? 16 : 0;
    c->why = "";
}

static void *zero_main(void *arg)
{
    vg_thread_name("zero-stream");
    (void)arg;
    unsigned w = g_zero.cfg.w, h = g_zero.cfg.h, n = 0;
    uint8_t *y = malloc((size_t)w * h * 3 / 2);
    if (!y) return NULL;
    uint8_t *u = y + (size_t)w * h, *v = u + (size_t)w * h / 4;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    uint64_t t0 = (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
    while (!g_zero.stop) {
        unsigned band = (n * 8) % w;
        for (unsigned r = 0; r < h; ++r)
            for (unsigned x = 0; x < w; ++x)
                y[(size_t)r * w + x] = x >= band && x < band + 16 ? 235 : (uint8_t)(16 + (x * 8 / w) * 25);
        memset(u, 128, (size_t)w * h / 4);
        memset(v, 128, (size_t)w * h / 4);
        fake_pic_t p = { y, u, v, w, h, w, w / 2 };
        uint8_t *au = NULL;
        size_t len = 0;
        if (g_zero.cfg.codec == VG_CODEC_MJPEG) {
            jpeg_planes_t jp = { y, u, v, w, h, w, w / 2 };
            jpeg_buf_t jb = { 0 };
            if (jpeg_encode(&jp, 0, 0, w, h, 80, &jb) > 0) {
                vg_au_t a = { .codec = VG_CODEC_MJPEG, .data = jb.p, .len = jb.len,
                              .pts_us = t0 + (uint64_t)n * 1000000u / g_zero.cfg.fps, .key = 1 };
                g_zero.cb(g_zero.user, &a);
            }
            free(jb.p);
        } else if (fake_h264_frame(&p, n, &au, &len) == 0) {
            vg_au_t a = { .codec = VG_CODEC_H264, .data = au, .len = len,
                          .pts_us = t0 + (uint64_t)n * 1000000u / g_zero.cfg.fps, .key = 1 };
            g_zero.cb(g_zero.user, &a);
            free(au);
        }
        ++n;
        long ns = 1000000000L / (long)g_zero.cfg.fps;
        nanosleep(&(struct timespec){ ns / 1000000000L, ns % 1000000000L }, NULL);
    }
    free(y);
    return NULL;
}

int hal_zero_start(const hal_zero_cfg_t *cfg, hal_cap_cb cb, void *user, char *why, size_t cap)
{
    if (!zero_on()) {
        snprintf(why, cap, "this platform has no screen to encode");
        return -1;
    }
    if (g_zero.running) {
        snprintf(why, cap, "running already");
        return -1;
    }
    if (cfg->codec != zero_codec() || cfg->w < 16 || cfg->h < 16 || cfg->w > ZERO_MAX_W || cfg->h > ZERO_MAX_H ||
        !cfg->fps) {
        snprintf(why, cap, "the encoder takes %s up to %ux%u", vg_codec_name(zero_codec()), ZERO_MAX_W, ZERO_MAX_H);
        return -1;
    }
    g_zero.cfg = *cfg;
    g_zero.cb = cb;
    g_zero.user = user;
    g_zero.stop = 0;
    if (pthread_create(&g_zero.thr, NULL, zero_main, NULL) != 0) {
        snprintf(why, cap, "no thread");
        return -1;
    }
    g_zero.running = 1;
    return 0;
}

void hal_zero_stop(void)
{
    if (!g_zero.running) return;
    g_zero.stop = 1;
    pthread_join(g_zero.thr, NULL);
    g_zero.running = 0;
}

int hal_zero_push(const hal_pic_t *pic)
{
    (void)pic;
    return -1;                          /* the stream reads the output back itself, or there is none */
}

int hal_zero_jpeg(const unsigned char *y, const unsigned char *u, const unsigned char *v, unsigned w, unsigned h,
                  unsigned ys, unsigned cs, int quality, unsigned char **out, size_t *len)
{
    (void)y, (void)u, (void)v, (void)w, (void)h, (void)ys, (void)cs, (void)quality;
    *out = NULL;
    *len = 0;
    return -1;
}

void hal_zero_jpeg_release(void) {}

/* No TV (CVBS) output driven here (hal_caps()->tv_out 0). */
int hal_display_set_tv(int standard, unsigned margin_pct)
{
    (void)standard, (void)margin_pct;
    return -1;
}

void hal_display_set_ui_depth(int bits) { (void)bits; }
