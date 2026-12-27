/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_rockchip.c — Rockchip (RK3588 / RK356x) with the vendor kernel:
 * MPP hardware decoder per channel, RGA to compose, DRM/KMS to show.
 *
 *   channel thread:  hal_dec_send -> MPP decode -> newest frame into the
 *                    channel's slot of the mosaic (mosaic.c)
 *   compositor:      RGA scales each new frame into its tile of the back
 *                    NV12 mosaic (a dumb buffer, kms.c), which is flipped
 *                    onto the video plane
 *
 * Libraries: rockchip-linux/mpp and librga, built from source by
 * scripts/rockchip/build-deps.sh.
 *
 * Headless check: SIGUSR1 makes the next flip also capture the composed
 * output through the writeback connector into $VIGIL_SNAPSHOT (default
 * /tmp/vigil-snapshot.argb, raw ARGB8888).
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <rockchip/rk_mpi.h>
#include <rga/im2d.h>
#include <rga/rga.h>

#include "hal.h"
#include "hal_capture.h"
#include "hal_analog.h"
#include "hal_decoder.h"
#include "hal_zero.h"
#include "hal_display.h"
#include "hal_audio.h"
#include "alsa_out.h"
#include "kms.h"
#include "mosaic.h"
#include "sp420.h"

#define MAX_CH        4                 /* quad view */
#define COMPOSE_HZ    30

/* The Mode (hal_mode.h): an NVR of the quad view's four channels (run
 * headless, writeback captures). */
static const char *const k_verified[] = { "4xip", NULL };
static const hal_mode_budget_t g_mode_budget = { .ip_max = MAX_CH, .channels_max = MAX_CH, .verified = k_verified };

static hal_caps_t g_caps = {     /* .audio_out: hal_init, alsa_out_init's */
    .name = "rockchip", .mode = &g_mode_budget, .display = 1, .decoder = 1,
    .dec_max_w = 8192, .dec_max_h = 4320,
    .max_channels = MAX_CH,
    .dec_still = 1,                     /* an MPP context for one keyframe */
    .video_grab = 1,                    /* the mosaic on screen (mosaic.c) */
    .zoom = 1,                          /* RGA's source rectangle (rga_compose) */
};

typedef struct {
    MppCtx           ctx;
    MppApi          *mpi;
    MppBufferGroup   grp;
    vg_codec_t       codec;
} chan_t;

static chan_t          g_ch[MAX_CH];
static int             g_up;

const hal_caps_t *hal_caps(void) { return &g_caps; }

/* ---- the mosaic's engine: RGA ------------------------------------------------ */

static void rga_frame_size(void *f, unsigned *w, unsigned *h)
{
    *w = mpp_frame_get_buffer(f) ? mpp_frame_get_width(f) : 0;
    *h = mpp_frame_get_height(f);
}

/* Paint a rectangle black in one mosaic buffer (Y 16, UV 128). */
static void rga_clear(int buf, const vg_rect_t *r)
{
    kms_buf_t *b = kms_mosaic_buf(buf);
    for (int y = 0; y < r->h; ++y)
        memset(b->map + (size_t)(r->y + y) * b->pitch + r->x, 16, (size_t)r->w);
    uint8_t *uv = b->map + (size_t)b->pitch * b->height;
    for (int y = 0; y < r->h / 2; ++y)
        memset(uv + (size_t)(r->y / 2 + y) * b->pitch + r->x, 128, (size_t)r->w);
}

static void rga_compose(void *frame, const vg_rect_t *s, const vg_rect_t *d, int buf)
{
    MppFrame f = frame;
    kms_buf_t *dst = kms_mosaic_buf(buf);
    unsigned w = mpp_frame_get_width(f), h = mpp_frame_get_height(f);
    unsigned hs = mpp_frame_get_hor_stride(f), vs = mpp_frame_get_ver_stride(f);
    int fd = mpp_buffer_get_fd(mpp_frame_get_buffer(f));
    rga_buffer_t src = wrapbuffer_fd_t(fd, (int)w, (int)h, (int)hs, (int)vs, RK_FORMAT_YCbCr_420_SP);
    rga_buffer_t out = wrapbuffer_fd_t(dst->fd, (int)dst->width, (int)dst->height,
                                       (int)dst->pitch, (int)dst->height, RK_FORMAT_YCbCr_420_SP);
    rga_buffer_t pat;
    memset(&pat, 0, sizeof pat);
    im_rect srect = { s->x, s->y, s->w, s->h }, drect = { d->x, d->y, d->w, d->h }, prect = { 0, 0, 0, 0 };
    IM_STATUS st = improcess(src, out, pat, srect, drect, prect, IM_SYNC);
    if (st != IM_STATUS_SUCCESS && st != IM_STATUS_NOERROR)
        fprintf(stderr, "rockchip: RGA compose failed: %s\n", imStrError_t(st));
}

static void rga_release(void *frame)
{
    MppFrame f = frame;
    mpp_frame_deinit(&f);
}

static const mosaic_ops_t k_rga = {
    .frame_size = rga_frame_size,
    .compose    = rga_compose,
    .clear      = rga_clear,
    .release    = rga_release,
};

/* ---- platform ---------------------------------------------------------------- */

int hal_init(unsigned w, unsigned h, const vg_mode_t *out)
{
    (void)out;                                  /* the screen's size */
    if (kms_open(w, h, "rockchip") < 0 || kms_mosaic_dumb() < 0 || kms_start() < 0) {
        kms_close();
        return -1;
    }
    if (mosaic_start(&k_rga, MAX_CH, w, h, COMPOSE_HZ) < 0) {
        kms_close();
        return -1;
    }
    g_up = 1;
    char conn[32];
    kms_connector_name(conn, sizeof conn);
    g_caps.audio_out = alsa_out_init("rockchip", conn, 0);
    return 0;
}

/* The planes are this process's DRM framebuffers: the kernel takes them
 * down when vigild exits whatever is done here, so only the explicit
 * blanking is skipped. */
static int g_keep_screen;

void hal_keep_screen(void) { g_keep_screen = 1; }

void hal_shutdown(void)
{
    for (int i = 0; i < MAX_CH; ++i) hal_dec_close(i);
    if (g_up) {
        mosaic_stop();
        g_up = 0;
    }
    if (!g_keep_screen) kms_close();
}

/* ---- decoder ------------------------------------------------------------------ */

void hal_dec_close(int ch)
{
    if (ch < 0 || ch >= MAX_CH) return;
    chan_t *c = &g_ch[ch];
    if (g_up) mosaic_drop(ch);
    if (c->ctx) {
        c->mpi->reset(c->ctx);
        mpp_destroy(c->ctx);
        c->ctx = NULL;
    }
    if (c->grp) {
        mpp_buffer_group_put(c->grp);
        c->grp = NULL;
    }
    c->codec = VG_CODEC_NONE;
}

/* An MPP context per channel; their buffers come from the system's
 * memory (DMA heaps), not a heap of their own. A context is made and
 * dropped on its channel's thread: the count may be a moment behind. */

/* A picture decoded on the side (hal_decoder.h): an MPP context of its
 * own for the one keyframe, sent with the end of the stream so the picture
 * comes out at once, its frame (8-bit NV12, MPP's own buffer group) read
 * by the CPU and the context destroyed before this returns: its buffers
 * are the system's memory, given back. Not run on a board yet. */
static pthread_mutex_t g_still_lock = PTHREAD_MUTEX_INITIALIZER;

int hal_dec_still(vg_codec_t codec, const vg_stream_info_t *si, const vg_au_t *key, unsigned shrink, int timeout_ms,
                  hal_pic_t *pic, char *why, size_t cap)
{
    if (codec != VG_CODEC_H264 && codec != VG_CODEC_H265) {
        snprintf(why, cap, "not H.264 or H.265");
        return -1;
    }
    if (!si || !si->width || !si->height || !key || !key->len) {
        snprintf(why, cap, "no picture size or keyframe");
        return -1;
    }
    pthread_mutex_lock(&g_still_lock);
    MppCtx ctx = NULL;
    MppApi *mpi = NULL;
    MppBufferGroup grp = NULL;
    MppPacket pkt = NULL;
    int out = -1, inited = 0;
    if (mpp_create(&ctx, &mpi) != MPP_OK) {
        ctx = NULL;
        snprintf(why, cap, "no MPP context");
        goto done;
    }
    RK_U32 split = 0;
    mpi->control(ctx, MPP_DEC_SET_PARSER_SPLIT_MODE, &split);
    RK_S64 wait = timeout_ms > 0 ? timeout_ms : 500;
    mpi->control(ctx, MPP_SET_OUTPUT_TIMEOUT, &wait);
    if (mpp_init(ctx, MPP_CTX_DEC, codec == VG_CODEC_H264 ? MPP_VIDEO_CodingAVC : MPP_VIDEO_CodingHEVC) != MPP_OK) {
        snprintf(why, cap, "MPP did not take %s", vg_codec_name(codec));
        goto done;
    }
    inited = 1;
    if (mpp_packet_init(&pkt, (void *)key->data, key->len) != MPP_OK) {
        pkt = NULL;
        snprintf(why, cap, "out of memory");
        goto done;
    }
    mpp_packet_set_pts(pkt, (RK_S64)key->pts_us);
    mpp_packet_set_eos(pkt);            /* the picture out now, not held for the next */
    if (mpi->decode_put_packet(ctx, pkt) != MPP_OK) {
        snprintf(why, cap, "MPP refused the keyframe");
        goto done;
    }
    for (int tries = 0; tries < 4 && out < 0; ++tries) {
        MppFrame f = NULL;
        if (mpi->decode_get_frame(ctx, &f) != MPP_OK || !f) {
            snprintf(why, cap, "no picture in %lld ms", (long long)wait);
            break;
        }
        if (mpp_frame_get_info_change(f)) {
            /* its pictures' buffers, for the size the stream said */
            if (!grp && mpp_buffer_group_get_internal(&grp, MPP_BUFFER_TYPE_DRM) != MPP_OK) {
                mpp_frame_deinit(&f);
                snprintf(why, cap, "no picture buffers");
                break;
            }
            mpi->control(ctx, MPP_DEC_SET_EXT_BUF_GROUP, grp);
            mpi->control(ctx, MPP_DEC_SET_INFO_CHANGE_READY, NULL);
            mpp_frame_deinit(&f);
            continue;
        }
        MppBuffer b = mpp_frame_get_buffer(f);
        const uint8_t *p = b ? mpp_buffer_get_ptr(b) : NULL;
        unsigned w = mpp_frame_get_width(f), h = mpp_frame_get_height(f);
        unsigned hs = mpp_frame_get_hor_stride(f), vs = mpp_frame_get_ver_stride(f);
        if (mpp_frame_get_errinfo(f) || mpp_frame_get_discard(f) || !p) {
            snprintf(why, cap, "the keyframe did not decode");
        } else if ((mpp_frame_get_fmt(f) & MPP_FRAME_FMT_MASK) != MPP_FMT_YUV420SP || hs < w || vs < h) {
            snprintf(why, cap, "the picture is format %#x, not 8-bit NV12", (unsigned)mpp_frame_get_fmt(f));
        } else {
            mpp_buffer_sync_begin(b);
            sp420_t sp = { p, p + (size_t)hs * vs, w & ~1u, h & ~1u, hs, hs, 0 };
            out = sp420_shrink(&sp, shrink, pic);
            mpp_buffer_sync_end(b);
            if (out < 0) snprintf(why, cap, "out of memory");
        }
        mpp_frame_deinit(&f);
        break;
    }
done:
    if (pkt) mpp_packet_deinit(&pkt);
    if (ctx) {
        if (inited) mpi->reset(ctx);
        mpp_destroy(ctx);
    }
    if (grp) mpp_buffer_group_put(grp);
    pthread_mutex_unlock(&g_still_lock);
    if (out == 0) fprintf(stderr, "rockchip: still: %s %ux%u decoded\n", vg_codec_name(codec), pic->w, pic->h);
    return out;
}
void hal_dec_stats(hal_dec_stats_t *out)
{
    *out = (hal_dec_stats_t){ 0, MAX_CH, -1, -1 };
    for (int i = 0; i < MAX_CH; ++i) out->open += g_ch[i].codec != VG_CODEC_NONE;
}

int hal_dec_open(int ch, vg_codec_t codec, const vg_stream_info_t *si)
{
    if (ch < 0 || ch >= MAX_CH || codec == VG_CODEC_NONE) return -1;
    if (si->width > g_caps.dec_max_w || si->height > g_caps.dec_max_h) return -1;
    hal_dec_close(ch);
    chan_t *c = &g_ch[ch];
    if (mpp_create(&c->ctx, &c->mpi) != MPP_OK) { c->ctx = NULL; return -1; }
    /* Whole access units in, frames out without blocking. */
    RK_U32 split = 0;
    c->mpi->control(c->ctx, MPP_DEC_SET_PARSER_SPLIT_MODE, &split);
    MppPollType nb = MPP_POLL_NON_BLOCK;
    c->mpi->control(c->ctx, MPP_SET_OUTPUT_TIMEOUT, &nb);
    MppCodingType coding = codec == VG_CODEC_H264 ? MPP_VIDEO_CodingAVC : MPP_VIDEO_CodingHEVC;
    if (mpp_init(c->ctx, MPP_CTX_DEC, coding) != MPP_OK) {
        mpp_destroy(c->ctx);
        c->ctx = NULL;
        return -1;
    }
    c->codec = codec;
    fprintf(stderr, "rockchip: decoder %d: %s %ux%u\n", ch,
            codec == VG_CODEC_H264 ? "H.264" : "H.265", si->width, si->height);
    return 0;
}

static void drain(int ch)
{
    chan_t *c = &g_ch[ch];
    for (;;) {
        MppFrame f = NULL;
        if (c->mpi->decode_get_frame(c->ctx, &f) != MPP_OK || !f) return;
        if (mpp_frame_get_info_change(f)) {
            /* Picture buffers: DRM dmabufs (RGA reads them by fd) from an
             * internal group, allocated by MPP for the new size. */
            if (!c->grp && mpp_buffer_group_get_internal(&c->grp, MPP_BUFFER_TYPE_DRM) != MPP_OK) {
                mpp_frame_deinit(&f);
                return;
            }
            c->mpi->control(c->ctx, MPP_DEC_SET_EXT_BUF_GROUP, c->grp);
            c->mpi->control(c->ctx, MPP_DEC_SET_INFO_CHANGE_READY, NULL);
            mpp_frame_deinit(&f);
            continue;
        }
        if (mpp_frame_get_errinfo(f) || mpp_frame_get_discard(f) || !mpp_frame_get_buffer(f)) {
            mpp_frame_deinit(&f);
            continue;
        }
        mosaic_put(ch, f);
    }
}

int hal_dec_send(int ch, const vg_au_t *au)
{
    if (ch < 0 || ch >= MAX_CH || !g_ch[ch].ctx) return -1;
    chan_t *c = &g_ch[ch];
    MppPacket pkt = NULL;
    if (mpp_packet_init(&pkt, (void *)au->data, au->len) != MPP_OK) return -1;
    mpp_packet_set_pts(pkt, (RK_S64)au->pts_us);
    int rc = -1;
    for (int tries = 0; tries < 50; ++tries) {          /* <= ~100 ms */
        MPP_RET r = c->mpi->decode_put_packet(c->ctx, pkt);
        if (r == MPP_OK) mosaic_sent(ch);           /* before its picture is counted */
        drain(ch);
        if (r == MPP_OK) { rc = 0; break; }
        if (r != MPP_ERR_BUFFER_FULL) break;
        usleep(2000);
    }
    mpp_packet_deinit(&pkt);
    return rc;
}

void hal_dec_catch_up(int ch, int on) { mosaic_catch_up(ch, on); }

void hal_dec_reset(int ch)
{
    if (ch < 0 || ch >= MAX_CH || !g_ch[ch].ctx) return;
    g_ch[ch].mpi->reset(g_ch[ch].ctx);
    /* Do not keep showing the picture from before the reconnect. */
    mosaic_drop(ch);
}

/* ---- capture: none --------------------------------------------------------------- */

int  hal_cap_start(int in, int ch, hal_cap_cb cb, void *user) { (void)in; (void)ch; (void)cb; (void)user; return -1; }
void hal_cap_stop(int in) { (void)in; }
int  hal_cap_signal(int in) { (void)in; return 0; }
int  hal_cap_sub_start(int in, hal_cap_cb cb, void *user) { (void)in; (void)cb; (void)user; return -1; }
void hal_cap_sub_stop(int in) { (void)in; }
/* No encoder of its own here. */
int  hal_cap_force_idr(int in, int sub) { (void)in; (void)sub; return -1; }
void hal_cap_status(int in, hal_cap_status_t *st) { (void)in; *st = (hal_cap_status_t){ 0 }; }
int  hal_cap_jpeg(int in, unsigned char **jpeg, size_t *len, int timeout_ms) { (void)in; (void)jpeg; (void)len; (void)timeout_ms; return -1; }
/* No decoder chip: no coax control, no picture adjustments (hal_analog.h). */
unsigned hal_analog_caps(int in) { (void)in; return 0; }
unsigned hal_coax_cmds(int in) { (void)in; return 0; }
int  hal_coax_protocol(int in, const char *proto, char *now, unsigned cap)
{
    (void)in; (void)proto;
    if (now && cap) now[0] = 0;
    return -1;
}
int  hal_coax_send(int in, int cmd) { (void)in; (void)cmd; return -1; }
int  hal_pic_set(int in, int which, int value) { (void)in; (void)which; (void)value; return -1; }
/* No decoder chip: no signal kinds to choose (hal_analog.h). */
unsigned hal_signal_caps(int in) { (void)in; return 0; }
int  hal_signal_now(int in) { (void)in; return HAL_SIG_AUTO; }
int  hal_signal_set(int in, int sig) { (void)in; (void)sig; return -1; }
/* No analog inputs: nothing follows the mode here. */
void hal_mode_set(const hal_run_mode_t *m) { (void)m; }
/* MemTotal of /proc/meminfo, KiB; 0 unread. */
static unsigned long long mem_total_kb(void)
{
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return 0;
    char line[128];
    unsigned long long kb = 0;
    while (fgets(line, sizeof line, f) && !kb)
        if (sscanf(line, "MemTotal: %llu kB", &kb) != 1) kb = 0;
    fclose(f);
    return kb;
}

/* The Mode's NVR table (hal_mem_budget): vigil has no analytics engine
 * here (the RK3588's NPU is not used). The decoders' buffers are DRM
 * dma-bufs from system RAM (MPP's internal group), so the video memory
 * counted is half the RAM, the other half Linux's and vigild's.
 * Estimated from MPP's sizing, not measured: a picture 1.5 bytes a
 * 64-aligned pixel and its co-located motion vectors (an eighth: H.264's
 * 32 bytes a macroblock), six of them for a stream of one reference (its
 * two and the ones MPP keeps for output, the mosaic's), a 1 MiB packet
 * buffer; the plane's three NV12 mosaics and the UI's two ARGB8888 frames
 * at 1920x1080. Every channel decodes, shown or not; a full-screen tile
 * decodes that channel's main stream on its own decoder. */
static hal_mem_budget_t g_mem = {
    .plane_kb = 3 * 1920 * 1088 * 3 / 2 / 1024, .gui_kb = 2 * 1920 * 1080 * 4 / 1024,
    .dec = { .align = 64, .pics = 6, .pic_num = 13, .pic_den = 8, .bs_kb = 1024 },
    .main_decoders = 1, .max_w = 8192, .max_h = 4320,
};
static pthread_once_t g_mem_once = PTHREAD_ONCE_INIT;

static void mem_once(void) { g_mem.video_kb = (unsigned)(mem_total_kb() / 2); }

const hal_mem_budget_t *hal_mem_budget(void)
{
    pthread_once(&g_mem_once, mem_once);
    return g_mem.video_kb ? &g_mem : NULL;
}

/* The video layer read back (the zero channel's picture, snapshots of a
 * tile): the mosaic on screen, mosaic.c's hal_display_grab and
 * hal_display_still. */

/* No margins or picture controls here yet (hal_caps: 0). */
int hal_display_set_margins(const vg_margins_t *m) { (void)m; return -1; }
int hal_display_set_picture(const vg_picture_t *p) { (void)p; return -1; }
/* The cameras' sound on the monitor's HDMI/DP sound card, through ALSA
 * (alsa_out.h); the volume a gain on the PCM, as HDMI cards have no
 * mixer control of their own. */
/* kept even before hal_init knows the card: in force once one opens */
int hal_audio_set_volume(unsigned volume, int mute) { alsa_out_set_volume(volume, mute); return g_caps.audio_out ? 0 : -1; }
/* A fixed output format whatever the camera's (hal_audio.h). */
void hal_audio_pick(unsigned src_rate, unsigned src_channels, unsigned *rate, unsigned *channels)
{
    (void)src_rate, (void)src_channels;
    *rate = 48000;
    *channels = 2;
}

int  hal_audio_open(unsigned rate, unsigned channels) { return g_caps.audio_out ? alsa_out_open(rate, channels) : -1; }
int  hal_audio_write(const int16_t *pcm, unsigned frames) { return alsa_out_write(pcm, frames); }
void hal_audio_close(void) { alsa_out_close(); }
int  hal_audio_in_open(unsigned rate) { (void)rate; return -1; }
int  hal_audio_in_read(int16_t *pcm, unsigned frames, int timeout_ms) { (void)pcm; (void)frames; (void)timeout_ms; return -1; }
void hal_audio_in_close(void) {}
/* No buzzer known on these boards (alarm_actions.buzzer_gpio names one). */
int hal_buzzer(int on) { (void)on; return -1; }
int hal_soc_temp(void) { return HAL_TEMP_NONE; }
/* No alarm outputs vigil knows on these boards: alarm_actions.out_gpios. */
int hal_alarm_outs(void) { return 0; }
int hal_alarm_out(int n, int on) { (void)n; (void)on; return -1; }

/* ---- the zero channel in hardware (hal_zero.h) --------------------------------------
 *
 * Not here yet. VOP2's writeback connector gives the composed output
 * (kms.c, snapshots), and MPP has H.264/H.265 and JPEG encoders,
 * so the stream is VOP2 writeback -> RGA (ARGB to NV12) -> MPP; not
 * written: no RK3588 board was at hand to run it. */

void hal_zero_caps(hal_zero_caps_t *c)
{
    memset(c, 0, sizeof *c);
    c->why = "not written for this platform yet (VOP2 writeback -> RGA -> MPP encoder)";
}

int hal_zero_start(const hal_zero_cfg_t *cfg, hal_cap_cb cb, void *user, char *why, size_t cap)
{
    (void)cfg, (void)cb, (void)user;
    snprintf(why, cap, "not written for this platform yet (VOP2 writeback -> RGA -> MPP encoder)");
    return -1;
}

void hal_zero_stop(void) {}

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
