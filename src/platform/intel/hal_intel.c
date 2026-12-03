/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_intel.c — x86 boxes with an Intel iGPU (i915/xe, the iHD VA-API
 * driver): the GPU's decoder per channel, its video processor to compose,
 * DRM/KMS to show.
 *
 *   channel thread:  hal_dec_send -> libavcodec (the vaapi hwaccel: the CPU
 *                    reads the headers, the GPU decodes) -> the newest
 *                    picture, a VA surface, into the channel's slot of the
 *                    mosaic (mosaic.c)
 *   compositor:      VA-VPP scales each new picture into its tile of the
 *                    back NV12 mosaic, a VA surface the display scans out
 *                    as it is (kms.c), which is flipped onto the video plane
 *
 * No picture passes through the CPU, and a stream the GPU cannot decode is
 * refused, not decoded in software: on these boxes software decoding of a
 * few cameras would take the whole CPU and most of the power.
 *
 * Headless check: SIGUSR1 reads the next composed mosaic back into
 * $VIGIL_SNAPSHOT (default /tmp/vigil-snapshot.argb; raw NV12 here, the
 * video layer without the UI: i915 has no writeback connector).
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <va/va.h>
#include <va/va_drmcommon.h>
#include <va/va_vpp.h>
#include <xf86drm.h>

#include "hal.h"
#include "hal_capture.h"
#include "hal_analog.h"
#include "hal_decoder.h"
#include "hal_zero.h"
#include "hal_display.h"
#include "hal_audio.h"
#include "kms.h"
#include "mosaic.h"

#define MAX_CH        36                /* the 6x6 view; CHANNEL_MAX */
#define COMPOSE_HZ    30
/* Pictures a channel holds beyond what its decoder references: the one in
 * the mosaic's slot, the one being composed into each mosaic, one in hand. */
#define EXTRA_FRAMES  4

/* The Mode (hal_mode.h): an NVR of up to 36 channels, each shown from its
 * sub-stream in the larger grids. Measured on a J6412: 36 sub-streams at
 * 25 fps decode with the GPU's video engine a fifth busy; composing the
 * grid at 30 rounds a second takes most of its render engine. */
static const char *const k_verified[] = { "4xip", "16xip", "25xip", "32xip", "36xip", NULL };
static const hal_mode_budget_t g_mode_budget = { .ip_max = MAX_CH, .channels_max = MAX_CH, .verified = k_verified };

static const hal_caps_t g_caps = {
    .name = "intel", .mode = &g_mode_budget, .display = 1, .decoder = 1,
    .dec_max_w = 4096, .dec_max_h = 2304,
    .max_channels = MAX_CH,
    .zoom = 1,                          /* VPP's source rectangle (vpp_compose) */
};

typedef struct {
    AVCodecContext *cc;
    AVPacket       *pkt;
    AVFrame        *fr;
    vg_codec_t      codec;
    int             first;              /* the first picture is still to come */
    int             refused;            /* this decoder: not decodable on the GPU */
    int             refused_told;       /* said, until a picture decodes (the core retries) */
} chan_t;

static chan_t       g_ch[MAX_CH];
static AVBufferRef *g_hwdev;            /* the VA device every decoder shares */
static VADisplay    g_dpy;
static int          g_up;

const hal_caps_t *hal_caps(void) { return &g_caps; }

/* ---- the mosaic's engine: VA-VPP ------------------------------------------- */

/* A round's pictures for one mosaic. */
#define LAYERS_MAX MAX_CH
/* The most layers one VPP job composes where iHD puts them: measured on a
 * J6412 (iHD 26.1.2), 8 or 9 layers land on their rectangles to the pixel,
 * 16 a few pixels larger and to the right of them, 36 about 13 (a 6x6
 * grid's pictures over its lines). More are composed a row at a time. */
#define JOB_LAYERS 8
#define BANDS_MAX  8

typedef struct {
    VASurfaceID s;
    VARectangle src, dst;
} layer_t;

static struct {
    unsigned     w, h;
    VAConfigID   cfg;
    VAContextID  ctx;
    VASurfaceID  mosaic[2];
    VASurfaceID  black;                 /* a black picture the mosaics' size, copied to clear */
    /* A round of more than JOB_LAYERS: each row of pictures composed into a
     * band of its own (the mosaics' width, the row's height), then the
     * bands into the mosaic. Made when a row of that height first comes. */
    VASurfaceID  band[BANDS_MAX];
    unsigned     band_h[BANDS_MAX];
    layer_t      layer[LAYERS_MAX];
    int          nlayer;
    /* Pictures composed this round: kept until the GPU has read them
     * (end), or the decoder could be writing one meanwhile. */
    AVFrame     *hold[MAX_CH];
    int          nhold;
} V = { .cfg = VA_INVALID_ID, .ctx = VA_INVALID_ID,
        .mosaic = { VA_INVALID_SURFACE, VA_INVALID_SURFACE }, .black = VA_INVALID_SURFACE,
        .band = { VA_INVALID_SURFACE, VA_INVALID_SURFACE, VA_INVALID_SURFACE, VA_INVALID_SURFACE,
                  VA_INVALID_SURFACE, VA_INVALID_SURFACE, VA_INVALID_SURFACE, VA_INVALID_SURFACE } };

static int va_ok(VAStatus st, const char *what)
{
    if (st == VA_STATUS_SUCCESS) return 1;
    fprintf(stderr, "intel: %s: %s\n", what, vaErrorStr(st));
    return 0;
}

static void vpp_frame_size(void *frame, unsigned *w, unsigned *h)
{
    const AVFrame *f = frame;
    *w = (unsigned)f->width;
    *h = (unsigned)f->height;
}

static void layer_add(VASurfaceID s, const vg_rect_t *src, const vg_rect_t *dst)
{
    if (V.nlayer >= LAYERS_MAX) return;
    V.layer[V.nlayer++] = (layer_t){
        s,
        { (int16_t)src->x, (int16_t)src->y, (uint16_t)src->w, (uint16_t)src->h },
        { (int16_t)dst->x, (int16_t)dst->y, (uint16_t)dst->w, (uint16_t)dst->h },
    };
}

static void vpp_params(VAProcPipelineParameterBuffer *p, layer_t *l)
{
    memset(p, 0, sizeof *p);
    p->surface = l->s;
    p->surface_region = &l->src;
    p->output_region = &l->dst;
    /* The parts of the mosaic no picture covers: black. A job of several
     * layers (iHD's composition) writes the whole mosaic, so they would
     * otherwise be whatever the memory held. */
    p->output_background_color = 0xff000000;
    /* The cameras' pictures and the mosaic are both BT.601 video range:
     * no conversion, only scaling. */
    p->surface_color_standard = VAProcColorStandardBT601;
    p->output_color_standard = VAProcColorStandardBT601;
    p->filter_flags = VA_FILTER_SCALING_DEFAULT;
}

/* Layers `l`, `n` of them, into surface `target` as one VPP job. */
static int vpp_job(const layer_t *l, int n, VASurfaceID target)
{
    VAProcPipelineParameterBuffer p;
    VABufferID pb[LAYERS_MAX];
    int ok = 1, nb = 0;
    for (int i = 0; i < n && ok; ++i) {
        vpp_params(&p, (layer_t *)&l[i]);
        ok = va_ok(vaCreateBuffer(g_dpy, V.ctx, VAProcPipelineParameterBufferType, sizeof p, 1, &p, &pb[nb]),
                   "VPP parameters");
        nb += ok;
    }
    if (ok) ok = va_ok(vaBeginPicture(g_dpy, V.ctx, target), "VPP begin");
    if (ok) {
        ok = va_ok(vaRenderPicture(g_dpy, V.ctx, pb, nb), "VPP render");
        ok &= va_ok(vaEndPicture(g_dpy, V.ctx), "VPP end");
    }
    for (int i = 0; i < nb; ++i) vaDestroyBuffer(g_dpy, pb[i]);
    return ok;
}

static int vpp_begin(int buf)
{
    (void)buf;
    V.nlayer = 0;
    return 0;
}

static void vpp_compose(void *frame, const vg_rect_t *s, const vg_rect_t *d, int buf)
{
    (void)buf;
    AVFrame *f = frame;
    if (V.nhold >= MAX_CH || V.nlayer >= LAYERS_MAX) return;
    AVFrame *ref = av_frame_clone(f);
    if (!ref) return;
    V.hold[V.nhold++] = ref;
    layer_add((VASurfaceID)(uintptr_t)f->data[3], s, d);
}

/* Band `b` at least `h` lines high. */
static VASurfaceID band_surface(int b, unsigned h)
{
    if (V.band[b] != VA_INVALID_SURFACE && V.band_h[b] == h) return V.band[b];
    if (V.band[b] != VA_INVALID_SURFACE) vaDestroySurfaces(g_dpy, &V.band[b], 1);
    V.band[b] = VA_INVALID_SURFACE;
    VASurfaceAttrib at = { .type = VASurfaceAttribPixelFormat, .flags = VA_SURFACE_ATTRIB_SETTABLE,
                           .value = { .type = VAGenericValueTypeInteger, .value.i = VA_FOURCC_NV12 } };
    if (!va_ok(vaCreateSurfaces(g_dpy, VA_RT_FORMAT_YUV420, V.w, h, &V.band[b], 1, &at, 1), "band surface"))
        return VA_INVALID_SURFACE;
    V.band_h[b] = h;
    return V.band[b];
}

/* The round's layers in rows: a layer belongs to the row whose lines it
 * shares (the grid's rows do not overlap). 0 with the bands in `y0`, `y1`
 * and each layer's in `of`; -1 when they are not rows of JOB_LAYERS at most
 * (the round is then composed as one job). */
static int bands_of(int *nb, int y0[BANDS_MAX], int y1[BANDS_MAX], int of[LAYERS_MAX])
{
    *nb = 0;
    for (int i = 0; i < V.nlayer; ++i) {
        int a = V.layer[i].dst.y, z = a + V.layer[i].dst.height, b = 0;
        while (b < *nb && (z <= y0[b] || a >= y1[b])) ++b;
        if (b == *nb) {
            if (*nb == BANDS_MAX) return -1;
            y0[b] = a;
            y1[b] = z;
            ++*nb;
        } else {
            if (a < y0[b]) y0[b] = a;
            if (z > y1[b]) y1[b] = z;
        }
        of[i] = b;
    }
    /* a layer that widened a band may now overlap another */
    for (int b = 0; b < *nb; ++b)
        for (int k = b + 1; k < *nb; ++k)
            if (y0[k] < y1[b] && y0[b] < y1[k]) return -1;
    for (int b = 0; b < *nb; ++b) {
        int n = 0;
        for (int i = 0; i < V.nlayer; ++i) n += of[i] == b;
        if (n > JOB_LAYERS) return -1;
    }
    return 0;
}

/* More than JOB_LAYERS: a job a row into its band, then one of the bands
 * into the mosaic, every job within what iHD places exactly. */
static int vpp_rows(int buf)
{
    int nb, y0[BANDS_MAX], y1[BANDS_MAX], of[LAYERS_MAX];
    if (bands_of(&nb, y0, y1, of) < 0) return -1;
    layer_t row[JOB_LAYERS], top[BANDS_MAX];
    int sent = 0, ok = 1;
    for (int b = 0; ok && b < nb; ++b) {
        unsigned h = (unsigned)(y1[b] - y0[b]);
        VASurfaceID s = band_surface(b, h);
        if (s == VA_INVALID_SURFACE) {
            ok = 0;
            break;
        }
        int n = 0;
        for (int i = 0; i < V.nlayer; ++i)
            if (of[i] == b) {
                row[n] = V.layer[i];
                row[n].dst.y = (int16_t)(row[n].dst.y - y0[b]);
                ++n;
            }
        ok = vpp_job(row, n, s);
        sent = b + 1;                   /* a failed job may have been sent in part */
        top[b] = (layer_t){ s, { 0, 0, (uint16_t)V.w, (uint16_t)h }, { 0, (int16_t)y0[b], (uint16_t)V.w, (uint16_t)h } };
    }
    if (ok && vpp_job(top, nb, V.mosaic[buf])) return 0;
    /* The mosaic's sync does not wait for band jobs it never read: these
     * wait here, before their pictures go back to the decoders and their
     * bands are used again (the caller composes the round as one job). */
    for (int b = 0; b < sent; ++b) vaSyncSurface(g_dpy, V.band[b]);
    return -1;
}

/* The round: every shown picture scaled into its rectangle, the rest
 * black (mosaic_ops_t.whole). As few jobs as iHD composes exactly: it
 * builds a whole pipeline on the CPU for each, and a job a tile was a
 * fifth of vigild's CPU time with four cameras. Then the engine has
 * written the mosaic: the display may show it, and the pictures it read
 * may go back to their decoders. */
static int vpp_end(int buf)
{
    if (!V.nlayer) {                    /* no picture shown: all black */
        vg_rect_t all = { 0, 0, (int)V.w, (int)V.h };
        layer_add(V.black, &all, &all);
    }
    int ok = V.nlayer > JOB_LAYERS && vpp_rows(buf) == 0;
    if (!ok) ok = vpp_job(V.layer, V.nlayer, V.mosaic[buf]);
    ok = ok && va_ok(vaSyncSurface(g_dpy, V.mosaic[buf]), "VPP sync");
    for (int i = 0; i < V.nhold; ++i) av_frame_free(&V.hold[i]);
    V.nhold = 0;
    V.nlayer = 0;
    return ok ? 0 : -1;
}

static void vpp_release(void *frame)
{
    AVFrame *f = frame;
    av_frame_free(&f);
}

/* The mosaic read back (VPP output is tiled: vaGetImage untiles it). */
static void vpp_shot(int buf, const char *path)
{
    VAImageFormat fmt = { .fourcc = VA_FOURCC_NV12, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 12 };
    VAImage img;
    if (!va_ok(vaCreateImage(g_dpy, &fmt, (int)V.w, (int)V.h, &img), "snapshot image")) return;
    void *p = NULL;
    if (va_ok(vaGetImage(g_dpy, V.mosaic[buf], 0, 0, V.w, V.h, img.image_id), "snapshot read") &&
        va_ok(vaMapBuffer(g_dpy, img.buf, &p), "snapshot map")) {
        FILE *f = fopen(path, "wb");
        if (f) {
            const uint8_t *b = p;
            for (unsigned y = 0; y < V.h; ++y) fwrite(b + img.offsets[0] + (size_t)y * img.pitches[0], 1, V.w, f);
            for (unsigned y = 0; y < V.h / 2; ++y) fwrite(b + img.offsets[1] + (size_t)y * img.pitches[1], 1, V.w, f);
            fclose(f);
            fprintf(stderr, "intel: mosaic snapshot %ux%u NV12 -> %s\n", V.w, V.h, path);
        } else {
            fprintf(stderr, "intel: mosaic snapshot: cannot write %s\n", path);
        }
        vaUnmapBuffer(g_dpy, img.buf);
    }
    vaDestroyImage(g_dpy, img.image_id);
}

static const mosaic_ops_t k_vpp = {
    .frame_size = vpp_frame_size,
    .begin      = vpp_begin,
    .end        = vpp_end,
    .compose    = vpp_compose,
    .whole      = 1,
    .release    = vpp_release,
    .shot       = vpp_shot,
};

/* Fill a surface with black (Y 16, UV 128) through the CPU, once. */
static int surface_black(VASurfaceID s, unsigned w, unsigned h)
{
    VAImageFormat fmt = { .fourcc = VA_FOURCC_NV12, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 12 };
    VAImage img;
    if (!va_ok(vaCreateImage(g_dpy, &fmt, (int)w, (int)h, &img), "black image")) return -1;
    void *p = NULL;
    int rc = -1;
    if (va_ok(vaMapBuffer(g_dpy, img.buf, &p), "black map")) {
        uint8_t *b = p;
        for (unsigned y = 0; y < h; ++y) memset(b + img.offsets[0] + (size_t)y * img.pitches[0], 16, w);
        for (unsigned y = 0; y < h / 2; ++y) memset(b + img.offsets[1] + (size_t)y * img.pitches[1], 128, w);
        vaUnmapBuffer(g_dpy, img.buf);
        rc = va_ok(vaPutImage(g_dpy, s, img.image_id, 0, 0, w, h, 0, 0, w, h), "black put") ? 0 : -1;
    }
    vaDestroyImage(g_dpy, img.image_id);
    return rc;
}

/* The two mosaics: NV12 surfaces the video processor writes and the display
 * scans out, exported once as dmabufs (the layout, tiling included, the
 * driver's; kms.c checks the plane takes it). */
static int va_mosaics(unsigned w, unsigned h)
{
    V.w = w;
    V.h = h;
    VASurfaceAttrib at[2] = {
        { .type = VASurfaceAttribPixelFormat, .flags = VA_SURFACE_ATTRIB_SETTABLE,
          .value = { .type = VAGenericValueTypeInteger, .value.i = VA_FOURCC_NV12 } },
        { .type = VASurfaceAttribUsageHint, .flags = VA_SURFACE_ATTRIB_SETTABLE,
          .value = { .type = VAGenericValueTypeInteger,
                     .value.i = VA_SURFACE_ATTRIB_USAGE_HINT_VPP_WRITE | VA_SURFACE_ATTRIB_USAGE_HINT_DISPLAY } },
    };
    if (!va_ok(vaCreateSurfaces(g_dpy, VA_RT_FORMAT_YUV420, w, h, V.mosaic, 2, at, 2), "mosaic surfaces"))
        return -1;
    if (!va_ok(vaCreateSurfaces(g_dpy, VA_RT_FORMAT_YUV420, w, h, &V.black, 1, at, 1), "black surface") ||
        surface_black(V.black, w, h) < 0)
        return -1;
    if (!va_ok(vaCreateConfig(g_dpy, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &V.cfg), "VPP config") ||
        !va_ok(vaCreateContext(g_dpy, V.cfg, (int)w, (int)h, VA_PROGRESSIVE, V.mosaic, 2, &V.ctx), "VPP context"))
        return -1;
    /* Both black before the display shows one: the first round writes the
     * other, and new surfaces hold whatever the memory held. */
    for (int i = 0; i < 2; ++i) {
        layer_t l = { V.black, { 0, 0, (uint16_t)w, (uint16_t)h }, { 0, 0, (uint16_t)w, (uint16_t)h } };
        if (!vpp_job(&l, 1, V.mosaic[i]) || !va_ok(vaSyncSurface(g_dpy, V.mosaic[i]), "mosaic black"))
            return -1;
    }
    for (int i = 0; i < 2; ++i) {
        VADRMPRIMESurfaceDescriptor d;
        memset(&d, 0, sizeof d);
        if (!va_ok(vaExportSurfaceHandle(g_dpy, V.mosaic[i], VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                         VA_EXPORT_SURFACE_READ_WRITE | VA_EXPORT_SURFACE_COMPOSED_LAYERS, &d),
                   "mosaic export"))
            return -1;
        int rc = -1;
        if (d.num_objects == 1 && d.num_layers == 1 && d.layers[0].num_planes == 2) {
            uint32_t off[2] = { d.layers[0].offset[0], d.layers[0].offset[1] };
            uint32_t pitch[2] = { d.layers[0].pitch[0], d.layers[0].pitch[1] };
            rc = kms_mosaic_import(i, d.objects[0].fd, off, pitch, d.objects[0].drm_format_modifier);
            if (i == 0)
                fprintf(stderr, "intel: mosaic %ux%u NV12, modifier 0x%llx\n", w, h,
                        (unsigned long long)d.objects[0].drm_format_modifier);
        } else {
            fprintf(stderr, "intel: mosaic export: %u objects, %u layers: not one NV12 buffer\n",
                    d.num_objects, d.num_layers);
        }
        for (uint32_t o = 0; o < d.num_objects; ++o) close(d.objects[o].fd);   /* the GEM handle holds it */
        if (rc < 0) return -1;
    }
    return 0;
}

static void va_mosaics_free(void)
{
    for (int i = 0; i < V.nhold; ++i) av_frame_free(&V.hold[i]);
    V.nhold = 0;
    if (V.ctx != VA_INVALID_ID) vaDestroyContext(g_dpy, V.ctx);
    if (V.cfg != VA_INVALID_ID) vaDestroyConfig(g_dpy, V.cfg);
    if (V.mosaic[0] != VA_INVALID_SURFACE) vaDestroySurfaces(g_dpy, V.mosaic, 2);
    if (V.black != VA_INVALID_SURFACE) vaDestroySurfaces(g_dpy, &V.black, 1);
    for (int b = 0; b < BANDS_MAX; ++b)
        if (V.band[b] != VA_INVALID_SURFACE) vaDestroySurfaces(g_dpy, &V.band[b], 1), V.band[b] = VA_INVALID_SURFACE;
    V.ctx = VA_INVALID_ID;
    V.cfg = VA_INVALID_ID;
    V.mosaic[0] = V.mosaic[1] = V.black = VA_INVALID_SURFACE;
}

/* ---- platform ---------------------------------------------------------------- */

/* libavcodec's own messages: errors only (a lossy network stream makes
 * plenty of warnings), with the decoder's name. */
static void av_log_cb(void *avcl, int level, const char *fmt, va_list vl)
{
    if (level > AV_LOG_ERROR) return;
    char line[512];
    int pfx = 1;
    av_log_format_line(avcl, level, fmt, vl, line, sizeof line, &pfx);
    fprintf(stderr, "intel: libavcodec: %s", line);
}

int hal_init(unsigned w, unsigned h, const vg_mode_t *out)
{
    (void)out;                                  /* the screen's size */
    av_log_set_callback(av_log_cb);
    if (kms_open(w, h, "intel") < 0) return -1;
    /* The VA device on the render node of the card that drives the
     * monitor: decoding, composing and scanning out on one GPU. */
    char *node = drmGetRenderDeviceNameFromFd(kms_fd());
    int rc = av_hwdevice_ctx_create(&g_hwdev, AV_HWDEVICE_TYPE_VAAPI, node, NULL, 0);
    if (rc < 0) {
        fprintf(stderr, "intel: no VA-API device on %s: %s\n", node ? node : "(no render node)", av_err2str(rc));
        free(node);
        kms_close();
        return -1;
    }
    AVHWDeviceContext *dev = (AVHWDeviceContext *)g_hwdev->data;
    g_dpy = ((AVVAAPIDeviceContext *)dev->hwctx)->display;
    fprintf(stderr, "intel: VA-API on %s: %s\n", node ? node : "?", vaQueryVendorString(g_dpy));
    free(node);
    kms_cursor_enable(1);
    if (va_mosaics(w, h) < 0 || kms_start() < 0 || mosaic_start(&k_vpp, MAX_CH, w, h, COMPOSE_HZ) < 0) {
        va_mosaics_free();
        kms_close();
        av_buffer_unref(&g_hwdev);
        return -1;
    }
    g_up = 1;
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
    va_mosaics_free();
    av_buffer_unref(&g_hwdev);
}

/* ---- decoder ------------------------------------------------------------------ */

/* The GPU or nothing: libavcodec offers the software format when the
 * hwaccel cannot take the stream (a profile the GPU lacks), and asks again
 * without vaapi when its set-up fails. */
static enum AVPixelFormat get_format(AVCodecContext *cc, const enum AVPixelFormat *fmts)
{
    for (const enum AVPixelFormat *f = fmts; *f != AV_PIX_FMT_NONE; ++f)
        if (*f == AV_PIX_FMT_VAAPI) return *f;
    chan_t *c = cc->opaque;
    if (c) c->refused = 1;
    if (c && !c->refused_told) {
        c->refused_told = 1;
        fprintf(stderr, "intel: decoder %d: %s profile %d is not decodable on this GPU; not decoding it in software\n",
                (int)(c - g_ch), avcodec_get_name(cc->codec_id), cc->profile);
    }
    return AV_PIX_FMT_NONE;
}

void hal_dec_close(int ch)
{
    if (ch < 0 || ch >= MAX_CH) return;
    chan_t *c = &g_ch[ch];
    if (g_up) mosaic_drop(ch);
    avcodec_free_context(&c->cc);
    av_packet_free(&c->pkt);
    av_frame_free(&c->fr);
    c->codec = VG_CODEC_NONE;
}

void hal_dec_stats(hal_dec_stats_t *out)
{
    *out = (hal_dec_stats_t){ 0, MAX_CH, -1, -1 };
    for (int i = 0; i < MAX_CH; ++i) out->open += g_ch[i].codec != VG_CODEC_NONE;
}

int hal_dec_open(int ch, vg_codec_t codec, const vg_stream_info_t *si)
{
    if (ch < 0 || ch >= MAX_CH || codec == VG_CODEC_NONE || !g_hwdev) return -1;
    if (si->width > g_caps.dec_max_w || si->height > g_caps.dec_max_h) return -1;
    hal_dec_close(ch);
    chan_t *c = &g_ch[ch];
    const AVCodec *dec = avcodec_find_decoder(codec == VG_CODEC_H264 ? AV_CODEC_ID_H264 : AV_CODEC_ID_HEVC);
    if (!dec) return -1;
    c->cc = avcodec_alloc_context3(dec);
    c->pkt = av_packet_alloc();
    c->fr = av_frame_alloc();
    if (!c->cc || !c->pkt || !c->fr) goto fail;
    c->cc->opaque = c;
    c->cc->get_format = get_format;
    c->cc->hw_device_ctx = av_buffer_ref(g_hwdev);
    /* One thread: the CPU only parses, frame threads would only add
     * latency and pictures held. */
    c->cc->thread_count = 1;
    c->cc->extra_hw_frames = EXTRA_FRAMES;
    /* Cameras often state a level below what they send. */
    c->cc->hwaccel_flags |= AV_HWACCEL_FLAG_IGNORE_LEVEL;
    c->refused = 0;
    if (avcodec_open2(c->cc, dec, NULL) < 0) goto fail;
    c->codec = codec;
    c->first = 1;
    fprintf(stderr, "intel: decoder %d: %s %ux%u (vaapi)\n", ch,
            codec == VG_CODEC_H264 ? "H.264" : "H.265", si->width, si->height);
    return 0;
fail:
    hal_dec_close(ch);
    return -1;
}

static void drain(int ch)
{
    chan_t *c = &g_ch[ch];
    while (avcodec_receive_frame(c->cc, c->fr) == 0) {
        if (c->fr->format != AV_PIX_FMT_VAAPI || c->fr->decode_error_flags ||
            (c->fr->flags & AV_FRAME_FLAG_CORRUPT)) {
            av_frame_unref(c->fr);
            continue;
        }
        if (c->first) {
            c->first = 0;
            c->refused_told = 0;
            fprintf(stderr, "intel: decoder %d: first picture %dx%d, decoded on the GPU\n", ch,
                    c->fr->width, c->fr->height);
        }
        AVFrame *f = av_frame_alloc();
        if (!f) {
            av_frame_unref(c->fr);
            continue;
        }
        av_frame_move_ref(f, c->fr);
        mosaic_put(ch, f);
    }
}

int hal_dec_send(int ch, const vg_au_t *au)
{
    if (ch < 0 || ch >= MAX_CH || !g_ch[ch].cc || au->len > INT32_MAX - AV_INPUT_BUFFER_PADDING_SIZE) return -1;
    chan_t *c = &g_ch[ch];
    if (c->refused) return -2;
    if (av_new_packet(c->pkt, (int)au->len) < 0) return -1;
    memcpy(c->pkt->data, au->data, au->len);
    c->pkt->pts = au->pts_us ? (int64_t)au->pts_us : AV_NOPTS_VALUE;
    if (au->key) c->pkt->flags |= AV_PKT_FLAG_KEY;
    int rc = avcodec_send_packet(c->cc, c->pkt);
    if (rc == AVERROR(EAGAIN)) {                /* output first, then it takes the packet */
        drain(ch);
        rc = avcodec_send_packet(c->cc, c->pkt);
    }
    av_packet_unref(c->pkt);
    drain(ch);
    /* get_format turned vaapi down: no packet will ever decode here. */
    if (c->refused) return -2;
    return rc < 0 ? -1 : 0;
}

void hal_dec_reset(int ch)
{
    if (ch < 0 || ch >= MAX_CH || !g_ch[ch].cc) return;
    avcodec_flush_buffers(g_ch[ch].cc);
    /* Do not keep showing the picture from before the reconnect. */
    mosaic_drop(ch);
}

/* ---- capture: none --------------------------------------------------------------- */

int  hal_cap_start(int in, int ch, hal_cap_cb cb, void *user) { (void)in; (void)ch; (void)cb; (void)user; return -1; }
void hal_cap_stop(int in) { (void)in; }
int  hal_cap_signal(int in) { (void)in; return 0; }
int  hal_cap_sub_start(int in, hal_cap_cb cb, void *user) { (void)in; (void)cb; (void)user; return -1; }
void hal_cap_sub_stop(int in) { (void)in; }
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
/* No analog inputs: nothing follows the mode here. */
void hal_mode_set(const hal_run_mode_t *m) { (void)m; }

/* No picture to read back yet: the zero channel shows the UI over black. */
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
/* No buzzer on these boxes (alarm_actions.buzzer_gpio names one). */
int hal_buzzer(int on) { (void)on; return -1; }

/* ---- the zero channel in hardware (hal_zero.h) --------------------------------------
 *
 * Not here yet. i915 has no writeback connector, but the mosaic is a VA
 * surface and the UI a dumb buffer, so the stream would be VPP (mosaic +
 * UI blended into an NV12 surface) -> VA-API's H.264 encoder; Gen11's
 * low-power encoder needs the HuC firmware loaded (i915.enable_guc=2). */

#define ZERO_WHY "not written for this platform yet (VPP blend -> VA-API H.264 encoder)"

void hal_zero_caps(hal_zero_caps_t *c)
{
    memset(c, 0, sizeof *c);
    c->why = ZERO_WHY;
}

int hal_zero_start(const hal_zero_cfg_t *cfg, hal_cap_cb cb, void *user, char *why, size_t cap)
{
    (void)cfg, (void)cb, (void)user;
    snprintf(why, cap, "%s", ZERO_WHY);
    return -1;
}

void hal_zero_stop(void) {}

int hal_zero_jpeg(const unsigned char *y, const unsigned char *u, const unsigned char *v, unsigned w, unsigned h,
                  unsigned ys, unsigned cs, int quality, unsigned char **out, size_t *len)
{
    (void)y, (void)u, (void)v, (void)w, (void)h, (void)ys, (void)cs, (void)quality;
    *out = NULL;
    *len = 0;
    return -1;
}

void hal_zero_jpeg_release(void) {}
