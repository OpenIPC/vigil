/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_intel.c — x86 boxes with an Intel iGPU (i915/xe, the iHD VA-API
 * driver): the GPU's decoder per channel, its video processor to compose,
 * DRM/KMS to show.
 *
 *   channel thread:  hal_dec_send (x86/av_dec.c, the vaapi hwaccel: the CPU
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
#include "hal_zero.h"
#include "hal_display.h"
#include "hal_audio.h"
#include "av_dec.h"
#include "alsa_out.h"
#include "kms.h"
#include "mosaic.h"

#define MAX_CH        36                /* the 6x6 view; CHANNEL_MAX */
#define COMPOSE_HZ    30
/* Pictures a channel holds beyond what its decoder references: the one in
 * the mosaic's slot, the one being composed into each mosaic, one in hand. */
#define EXTRA_FRAMES  4

/* The Mode (hal_mode.h): an NVR of up to 36 channels, each shown from its
 * sub-stream in the larger grids. Measured on a J6412 with an earlier
 * revision of this file: 36 sub-streams at 25 fps decode with the GPU's
 * video engine a fifth busy. Only 4 has run on this code. */
static const char *const k_verified[] = { "4xip", NULL };
static const hal_mode_budget_t g_mode_budget = { .ip_max = MAX_CH, .channels_max = MAX_CH, .verified = k_verified };

static hal_caps_t g_caps = {     /* .audio_out: hal_init, alsa_out_init's */
    .name = "intel", .mode = &g_mode_budget, .display = 1, .decoder = 1,
    .dec_max_w = 4096, .dec_max_h = 2304,
    .max_channels = MAX_CH,
    .dec_still = 1,                     /* a decoder of its own on the GPU for one keyframe (av_dec.c) */
    .video_grab = 1,                    /* the mosaic on screen, untiled by vaGetImage (mosaic.c) */
    .zoom = 1,                          /* VPP's source rectangle (vpp_compose) */
};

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

/* The mosaic on screen for the CPU (mosaic.h's read): untiled by
 * vaGetImage into an image of its own, mapped until read_done. */
typedef struct {
    VAImage img;
} vpp_read_t;

static int vpp_read(int buf, const vg_rect_t *rc, sp420_t *v, void **priv)
{
    VAImageFormat fmt = { .fourcc = VA_FOURCC_NV12, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 12 };
    vpp_read_t *r = calloc(1, sizeof *r);
    if (!r) return -1;
    if (rc->x < 0 || rc->y < 0 || rc->w < 2 || rc->h < 2 || (unsigned)(rc->x + rc->w) > V.w ||
        (unsigned)(rc->y + rc->h) > V.h ||
        !va_ok(vaCreateImage(g_dpy, &fmt, rc->w, rc->h, &r->img), "read image")) {
        free(r);
        return -1;
    }
    void *p = NULL;
    /* only the part asked for: a tile's still, not the whole screen */
    if (!va_ok(vaGetImage(g_dpy, V.mosaic[buf], rc->x, rc->y, (unsigned)rc->w, (unsigned)rc->h, r->img.image_id),
               "read") ||
        !va_ok(vaMapBuffer(g_dpy, r->img.buf, &p), "read map")) {
        vaDestroyImage(g_dpy, r->img.image_id);
        free(r);
        return -1;
    }
    const uint8_t *b = p;
    *v = (sp420_t){ b + r->img.offsets[0], b + r->img.offsets[1], (unsigned)rc->w, (unsigned)rc->h, r->img.pitches[0],
                    r->img.pitches[1], 0 };
    *priv = r;
    return 0;
}

static void vpp_read_done(int buf, void *priv)
{
    (void)buf;
    vpp_read_t *r = priv;
    if (!r) return;
    vaUnmapBuffer(g_dpy, r->img.buf);
    vaDestroyImage(g_dpy, r->img.image_id);
    free(r);
}

static const mosaic_ops_t k_vpp = {
    .frame_size = vpp_frame_size,
    .begin      = vpp_begin,
    .end        = vpp_end,
    .compose    = vpp_compose,
    .whole      = 1,
    .release    = vpp_release,
    .shot       = vpp_shot,
    .read       = vpp_read,
    .read_done  = vpp_read_done,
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

static void put(int ch, AVFrame *f) { mosaic_put(ch, f); }

int hal_init(unsigned w, unsigned h, const vg_mode_t *out)
{
    (void)out;                                  /* the screen's size */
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
    av_dec_cfg_t dc = { .tag = "intel", .api = "vaapi", .device = g_hwdev, .hw_format = AV_PIX_FMT_VAAPI,
                        .max_ch = MAX_CH, .max_w = g_caps.dec_max_w, .max_h = g_caps.dec_max_h,
                        .extra_frames = EXTRA_FRAMES, .put = put, .drop = mosaic_drop,
                        .catch_up = mosaic_catch_up, .sent = mosaic_sent };
    int mosaic = 0;
    if (va_mosaics(w, h) < 0 || kms_start() < 0 || !(mosaic = mosaic_start(&k_vpp, MAX_CH, w, h, COMPOSE_HZ) == 0) ||
        av_dec_init(&dc) < 0) {
        if (mosaic) mosaic_stop();
        va_mosaics_free();
        kms_close();
        av_buffer_unref(&g_hwdev);
        return -1;
    }
    g_up = 1;
    char conn[32];
    kms_connector_name(conn, sizeof conn);
    g_caps.audio_out = alsa_out_init("intel", conn, 0);
    return 0;
}

/* The planes are this process's DRM framebuffers: the kernel takes them
 * down when vigild exits whatever is done here, so only the explicit
 * blanking is skipped. */
static int g_keep_screen;

void hal_keep_screen(void) { g_keep_screen = 1; }

void hal_shutdown(void)
{
    av_dec_shutdown();                  /* each decoder's tile dropped while the mosaic runs */
    if (g_up) {
        mosaic_stop();
        g_up = 0;
    }
    if (!g_keep_screen) kms_close();
    va_mosaics_free();
    av_buffer_unref(&g_hwdev);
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

/* The Mode's NVR table (hal_mem_budget): no analytics engine. The
 * GPU's surfaces are system RAM (an integrated GPU's), so the video
 * memory counted is half the RAM, the other half Linux's and vigild's.
 * Estimated from libavcodec's VA-API pool, not measured: a picture 1.5
 * bytes a 64-aligned pixel (the driver's tiling) and its motion vectors
 * (a sixteenth), the decoder's references and the one decoded (two for a
 * stream of one reference) and EXTRA_FRAMES more, the packets in vigild's
 * RAM (512 KiB counted); the plane's three NV12 mosaics and the UI's two
 * ARGB8888 frames at 1920x1080. Every channel decodes, shown or not. */
static hal_mem_budget_t g_mem = {
    .plane_kb = 3 * 1920 * 1088 * 3 / 2 / 1024, .gui_kb = 2 * 1920 * 1080 * 4 / 1024,
    .dec = { .align = 64, .pics = 2 + EXTRA_FRAMES, .pic_num = 25, .pic_den = 16, .bs_kb = 512 },
    .main_decoders = 1, .max_w = 4096, .max_h = 2304,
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
/* No buzzer on these boxes (alarm_actions.buzzer_gpio names one). */
int hal_buzzer(int on) { (void)on; return -1; }
int hal_soc_temp(void) { return HAL_TEMP_NONE; }
/* No alarm outputs vigil knows on these boards: alarm_actions.out_gpios. */
int hal_alarm_outs(void) { return 0; }
int hal_alarm_out(int n, int on) { (void)n; (void)on; return -1; }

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
