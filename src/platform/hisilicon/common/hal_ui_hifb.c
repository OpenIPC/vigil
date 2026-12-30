/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_ui_hifb.c — the UI layer on HiSilicon: LVGL on hifb /dev/fb0 in
 * ARGB8888 (hi_display.h), above the VO video layer.
 * Tiles are holes keyed out by hifb's colorkey.
 *
 * LVGL draws the screen (the UI's coordinates, w x h) a band at a time
 * into its own buffers; each band is copied into the framebuffer at its
 * place on the output (hi_ui_place: the output's inner rectangle). hifb
 * cannot scale this layer on these SoCs (HIFB_CAPABILITY_S.bVoScale 0: a
 * screen size larger than the display only shows more of the buffer), so
 * on an output larger than the screen the framebuffer runs at the output's
 * size and the copy scales. Bilinear, for text that is not jagged at 1.5x,
 * except where one of the four pixels blended is the colour key: there
 * the nearest pixel, so the key stays exact (no pink edges round the
 * tiles). The scaling reads the screen from a copy of it (g_shadow): a
 * band's edge rows blend with the rows next to it, which LVGL may not
 * redraw. Same size, no margins: a plain copy, as before. The framebuffer
 * outside the inner rectangle holds the key: the video layer's black
 * background shows. */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/fb.h>

#include "lvgl.h"
#include "hifb.h"

#include "hal_ui.h"
#include "hi_display.h"
#include "vg_thread.h"

#define FB_DEV        "/dev/fb0"
/* hifb compares its colorkey against the pixel's RGB888 value. */
#define COLORKEY_RGB  0xFF00FFu
#define BAND_LINES    30                    /* 300 KiB of draw buffers */
#define PX            (HI_DISPLAY_FB_BPP / 8)

/* What makes the tiles' colour see-through in the framebuffer: hifb's
 * colour key, or, where the display has none (HI_FB_PIXEL_ALPHA, from the
 * platform's CMake file: FY01, whose driver only imitates one when a
 * picture is flipped), the pixels' own alpha, 0 for that colour. */
#ifdef HI_FB_PIXEL_ALPHA
#define FB_KEY        0u
static void px_copy(void *dst, const void *src, size_t bytes)
{
    uint32_t *d = dst;
    const uint32_t *s = src;
    for (size_t i = 0; i < bytes / 4; ++i) d[i] = (s[i] & 0xFFFFFFu) == COLORKEY_RGB ? FB_KEY : s[i] | 0xFF000000u;
}
#define FB_PX(p)      ((((p) & 0xFFFFFFu) == COLORKEY_RGB) ? FB_KEY : (p) | 0xFF000000u)
#else
#define FB_KEY        (0xFF000000u | COLORKEY_RGB)
#define px_copy       memcpy
#define FB_PX(p)      (p)
#endif

/* The fd stays open for the life of the process: hifb resets the layer to
 * its default format (ARGB1555 on hi3536dv100) when the last fd closes. */
static int g_fd = -1;
static uint8_t *g_fb;                   /* mmap'd, g_fb_len bytes */
static size_t g_fb_len;
static unsigned g_pitch;                /* bytes a line of the framebuffer */
static unsigned g_sw, g_sh;             /* the screen: LVGL's w x h */
static unsigned g_ow, g_oh;             /* the framebuffer: the output's size */
static struct { int set, x, y; unsigned ow, oh, w, h; } g_place;   /* hi_ui_place's */
static int g_ix, g_iy;                  /* the inner rectangle in force */
static unsigned g_iw, g_ih;
/* Inner x (y) -> the screen's pixel at or left of (above) where its centre
 * falls, and the next one's weight (0..255); g_xfirst[s] (g_yfirst): the
 * first inner pixel whose left (upper) one is s or past it, for s up to
 * and including the screen's size. */
static uint16_t *g_xmap, *g_ymap;
static uint8_t *g_xw, *g_yw;
static uint16_t *g_xfirst, *g_yfirst;
static uint8_t *g_shadow;               /* the screen as last drawn, w x h (32 bpp only) */
static lv_display_t *g_disp;

static void fb_fill_key(void)
{
    for (unsigned y = 0; y < g_oh; ++y) {
        uint8_t *row = g_fb + (size_t)y * g_pitch;
        uint32_t *p = (uint32_t *)row;
        for (unsigned x = 0; x < g_ow; ++x) p[x] = FB_KEY;
    }
}

/* The framebuffer at w x h, mapped. 0, or -1 (hifb refused the size, or
 * its memory does not hold it). */
static int fb_open(unsigned w, unsigned h)
{
    if (g_fb) munmap(g_fb, g_fb_len);
    g_fb = NULL;
    if (hi_display_fb_set_mode(g_fd, w, h) < 0) return -1;
    struct fb_fix_screeninfo fi;
    struct fb_var_screeninfo vi;
    if (ioctl(g_fd, FBIOGET_FSCREENINFO, &fi) < 0 || ioctl(g_fd, FBIOGET_VSCREENINFO, &vi) < 0) {
        perror("FBIOGET_FSCREENINFO");
        return -1;
    }
    /* What hifb really runs at: everything here writes w x h in ARGB8888,
     * so a framebuffer smaller or in another format (memory too small for
     * the size asked) is not used. */
    if (vi.xres < w || vi.yres < h || vi.bits_per_pixel != HI_DISPLAY_FB_BPP || fi.line_length < w * PX ||
        (size_t)fi.line_length * h > fi.smem_len) {
        fprintf(stderr, "hifb: the framebuffer is %ux%u %ubpp (%u bytes a line, %u in all), not %ux%u %dbpp\n",
                vi.xres, vi.yres, vi.bits_per_pixel, fi.line_length, fi.smem_len, w, h, HI_DISPLAY_FB_BPP);
        return -1;
    }
    fprintf(stderr, "hifb: %ux%u %ubpp, A %u/%u R %u/%u G %u/%u B %u/%u\n", vi.xres, vi.yres, vi.bits_per_pixel,
            vi.transp.offset, vi.transp.length, vi.red.offset, vi.red.length, vi.green.offset, vi.green.length,
            vi.blue.offset, vi.blue.length);
    g_pitch = fi.line_length;
    g_fb_len = fi.smem_len;
    void *p = mmap(NULL, g_fb_len, PROT_READ | PROT_WRITE, MAP_SHARED, g_fd, 0);
    if (p == MAP_FAILED) {
        perror("mmap " FB_DEV);
        return -1;
    }
    g_fb = p;
    g_ow = w;
    g_oh = h;
    return 0;
}

/* One axis: `in` inner pixels showing `scr` screen pixels, centres
 * aligned: inner pixel i shows screen position (i + 0.5) * scr / in - 0.5. */
static void axis_map(unsigned in, unsigned scr, uint16_t *map, uint8_t *w, uint16_t *first)
{
    for (unsigned s = 0; s <= scr; ++s) first[s] = (uint16_t)in;
    for (unsigned i = 0; i < in; ++i) {
        long f = (long)((2UL * i + 1) * scr * 128UL / in) - 128;    /* 1/256ths */
        if (f < 0) f = 0;
        unsigned s0 = (unsigned)(f >> 8), wt = (unsigned)(f & 255);
        if (s0 >= scr - 1) {
            s0 = scr - 1;
            wt = 0;
        }
        map[i] = (uint16_t)s0;
        w[i] = (uint8_t)wt;
    }
    for (unsigned i = in; i-- > 0;) first[map[i]] = (uint16_t)i;
    for (unsigned s = scr; s-- > 0;)
        if (first[s] > first[s + 1]) first[s] = first[s + 1];
}

/* The maps for the inner rectangle in force: 0, or -1 without the memory
 * for them (some may then be grown, none is filled: they are used only
 * with an inner rectangle they were made for). */
static int maps_make(void)
{
    void *p;
#define GROW(v, n)                                      \
    if (!(p = realloc((v), (n) * sizeof *(v)))) return -1; \
    (v) = p;
    GROW(g_xmap, g_iw)
    GROW(g_ymap, g_ih)
    GROW(g_xw, g_iw)
    GROW(g_yw, g_ih)
    GROW(g_xfirst, g_sw + 1)
    GROW(g_yfirst, g_sh + 1)
#undef GROW
    axis_map(g_iw, g_sw, g_xmap, g_xw, g_xfirst);
    axis_map(g_ih, g_sh, g_ymap, g_yw, g_yfirst);
    return 0;
}

static uint32_t lerp(uint32_t a, uint32_t b, unsigned w)    /* XRGB, w/256 of b */
{
    uint32_t rb = (a & 0xFF00FFu) * (256 - w) + (b & 0xFF00FFu) * w;
    uint32_t g = (a & 0x00FF00u) * (256 - w) + (b & 0x00FF00u) * w;
    return 0xFF000000u | ((rb >> 8) & 0xFF00FFu) | ((g >> 8) & 0x00FF00u);
}

static int is_key(uint32_t p) { return (p & 0xFFFFFFu) == COLORKEY_RGB; }

/* Inner rows y0..y1-1, columns x0..x1-1 from the shadow. */
static void scale_rect(unsigned x0, unsigned x1, unsigned y0, unsigned y1)
{
    const uint32_t *sh = (const uint32_t *)g_shadow;
    for (unsigned y = y0; y < y1; ++y) {
        unsigned sy = g_ymap[y], wy = g_yw[y];
        const uint32_t *r0 = sh + (size_t)sy * g_sw, *r1 = wy ? r0 + g_sw : r0;
        uint32_t *d = (uint32_t *)(g_fb + (size_t)(g_iy + (int)y) * g_pitch) + g_ix;
        for (unsigned x = x0; x < x1; ++x) {
            unsigned sx = g_xmap[x], wx = g_xw[x], nx = wx ? sx + 1 : sx;
            uint32_t a = r0[sx], b = r0[nx], c = r1[sx], e = r1[nx];
            if (is_key(a) || is_key(b) || is_key(c) || is_key(e))
                d[x] = FB_PX(wy < 128 ? (wx < 128 ? a : b) : (wx < 128 ? c : e));
            else
                d[x] = lerp(lerp(a, b, wx), lerp(c, e, wx), wy);
        }
    }
}

/* The first inner pixel whose screen pixel is at or past screen pixel s,
 * along an edge of `in` pixels showing `scr`. */
static unsigned first_at(unsigned s, unsigned scr, unsigned in)
{
    return (unsigned)(((unsigned long)s * in + scr - 1) / scr);
}

static void flush_cb(lv_display_t *disp, const lv_area_t *a, uint8_t *px)
{
    if (!g_fb) {
        lv_display_flush_ready(disp);
        return;
    }
    unsigned aw = (unsigned)lv_area_get_width(a);
    size_t stride = (size_t)aw * PX;
    if (g_iw == g_sw && g_ih == g_sh) {             /* 1:1: rows as they are */
        for (int y = a->y1; y <= a->y2; ++y)
            px_copy(g_fb + (size_t)(g_iy + y) * g_pitch + (size_t)(g_ix + a->x1) * PX,
                    px + (size_t)(y - a->y1) * stride, stride);
    } else if (g_shadow) {
        for (int y = a->y1; y <= a->y2; ++y)
            memcpy(g_shadow + ((size_t)y * g_sw + (size_t)a->x1) * PX, px + (size_t)(y - a->y1) * stride, stride);
        /* every inner pixel that blends one of the area's: the ones whose
         * left (upper) neighbour is just before it too */
        unsigned sx0 = a->x1 ? (unsigned)a->x1 - 1 : 0, sy0 = a->y1 ? (unsigned)a->y1 - 1 : 0;
        scale_rect(g_xfirst[sx0], g_xfirst[a->x2 + 1], g_yfirst[sy0], g_yfirst[a->y2 + 1]);
    } else {                                        /* nearest */
        unsigned x0 = first_at((unsigned)a->x1, g_sw, g_iw), x1 = first_at((unsigned)a->x2 + 1, g_sw, g_iw);
        unsigned y0 = first_at((unsigned)a->y1, g_sh, g_ih), y1 = first_at((unsigned)a->y2 + 1, g_sh, g_ih);
        if (x1 > g_iw) x1 = g_iw;
        if (y1 > g_ih) y1 = g_ih;
        for (unsigned y = y0; y < y1; ++y) {
            unsigned sy = (unsigned)((unsigned long)y * g_sh / g_ih);
            const uint8_t *src = px + (size_t)(sy - (unsigned)a->y1) * stride;
            uint8_t *dst = g_fb + (size_t)(g_iy + (int)y) * g_pitch + (size_t)g_ix * PX;
            const uint32_t *sp = (const uint32_t *)src;
            uint32_t *d = (uint32_t *)dst;
            for (unsigned x = x0; x < x1; ++x) d[x] = FB_PX(sp[(unsigned long)x * g_sw / g_iw - (unsigned)a->x1]);
        }
    }
    lv_display_flush_ready(disp);
}

/* The tile colour see-through on a layer. */
static void key_set(int fd)
{
#ifdef HI_FB_PIXEL_ALPHA
    HIFB_ALPHA_S al = { .bAlphaEnable = HI_TRUE, .bAlphaChannel = HI_TRUE, .u8GlobalAlpha = HI_FB_PIXEL_ALPHA };
    if (ioctl(fd, FBIOPUT_ALPHA_HIFB, &al) < 0) fprintf(stderr, "FBIOPUT_ALPHA_HIFB: %s\n", strerror(errno));
#else
    HIFB_COLORKEY_S ck = { .bKeyEnable = HI_TRUE, .u32Key = COLORKEY_RGB };
    if (ioctl(fd, FBIOPUT_COLORKEY_HIFB, &ck) < 0)
        fprintf(stderr, "FBIOPUT_COLORKEY_HIFB: %s\n", strerror(errno));
#endif
}

/* The tile colour see-through onto the video layer, and the UI's layer shown
 * (some hifb builds default to hidden); again after each resize, which
 * may reset the layer's state. */
static void key_apply(void)
{
    key_set(g_fd);
    HI_BOOL show = HI_TRUE;
    ioctl(g_fd, FBIOPUT_SHOW_HIFB, &show);
}

static void redraw_all(void)
{
    if (!g_disp) return;
    lv_obj_invalidate(lv_display_get_screen_active(g_disp));
    lv_obj_invalidate(lv_display_get_layer_top(g_disp));
    lv_obj_invalidate(lv_display_get_layer_sys(g_disp));
}

/* The output's size and the inner rectangle into force: the framebuffer
 * resized (keyed out) when the output's size changed, the maps made, the
 * whole screen drawn again. The main thread, the layer open. */
static void cursor_relayout(void);

static int place_apply(void)
{
    if (g_fd < 0 || !g_place.set) return 0;
    int rc = 0;
    if (g_place.ow < g_sw || g_place.oh < g_sh) {
        fprintf(stderr, "hifb: an output smaller than the screen (%ux%u) is not drawn on\n", g_place.ow,
                g_place.oh);
        rc = -1;
    } else if (!g_fb || g_place.ow != g_ow || g_place.oh != g_oh) {
        if (fb_open(g_place.ow, g_place.oh) < 0) {
            fprintf(stderr, "hifb: the UI layer at %ux%u refused\n", g_place.ow, g_place.oh);
            rc = -1;
        }
    }
    if (rc < 0) {                       /* the screen as it is, top left */
        if (!g_fb || g_ow != g_sw || g_oh != g_sh) fb_open(g_sw, g_sh);
        g_ix = g_iy = 0;
        g_iw = g_sw;
        g_ih = g_sh;
    } else {
        g_ix = g_place.x;
        g_iy = g_place.y;
        g_iw = g_place.w;
        g_ih = g_place.h;
    }
    if (g_fb) fb_fill_key();
    key_apply();
    if (maps_make() < 0) {
        /* no memory for the scaling's maps: the screen unscaled, top
         * left, which needs none (flush_cb's plain copy) */
        fprintf(stderr, "hifb: no memory to scale the UI, drawn at %ux%u\n", g_sw, g_sh);
        g_ix = g_iy = 0;
        g_iw = g_sw;
        g_ih = g_sh;
        rc = -1;
    }
    redraw_all();
    cursor_relayout();
    return rc;
}

int hi_ui_place(unsigned ow, unsigned oh, int x, int y, unsigned w, unsigned h)
{
    g_place.set = 1;
    g_place.ow = ow;
    g_place.oh = oh;
    g_place.x = x;
    g_place.y = y;
    g_place.w = w;
    g_place.h = h;
    return place_apply();
}

lv_display_t *hal_ui_create(unsigned w, unsigned h)
{
    if (g_fd < 0) {
        g_fd = open(FB_DEV, O_RDWR);
        if (g_fd < 0) {
            fprintf(stderr, "open %s: %s\n", FB_DEV, strerror(errno));
            return NULL;
        }
    }
    g_sw = w;
    g_sh = h;
    if (fb_open(w, h) < 0) return NULL;
    g_iw = w;
    g_ih = h;
    if (maps_make() < 0) return NULL;
    g_shadow = calloc((size_t)w * h, PX);   /* NULL: scaled to the nearest pixel */

    size_t band = (size_t)w * PX * BAND_LINES;
    void *b1 = malloc(band), *b2 = malloc(band);
    lv_display_t *disp = b1 && b2 ? lv_display_create((int32_t)w, (int32_t)h) : NULL;
    if (!disp) {
        free(b1);
        free(b2);
        return NULL;
    }
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_XRGB8888);
    lv_display_set_buffers(disp, b1, b2, (uint32_t)band, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(disp, flush_cb);
    g_disp = disp;

    HIFB_CAPABILITY_S cap;
    memset(&cap, 0, sizeof cap);
    if (ioctl(g_fd, FBIOGET_CAPABILITY_HIFB, &cap) == 0)
        fprintf(stderr, "hifb: the UI layer scales %d (0: vigild scales it), max %ux%u, ARGB8888 %d\n", cap.bVoScale,
                cap.u32MaxWidth, cap.u32MaxHeight, cap.bColFmt[HIFB_FMT_ARGB8888]);
    key_apply();
    place_apply();                      /* the output's, set before the layer was open */
    return disp;
}

void hal_ui_hole(lv_color_t *color, lv_opa_t *opa)
{
    *color = lv_color_hex(COLORKEY_RGB);
    *opa = LV_OPA_COVER;
}

/*
 * The pointer on hifb's cursor layer (/dev/fb3, where the chip has one:
 * hi3520dv200, up to 128x128; /dev/fb2 on hi3521a, HI_CURSOR_FB from its
 * CMake file), so that moving it redraws nothing: drawn by
 * LVGL it costs a redraw, and on a scaled output a scale, of both its old
 * and new places at every move. The arrow is scaled to the output like the
 * UI (nearest pixel) and placed at the pointer's point on it
 * (FBIOPUT_SCREEN_ORIGIN_HIFB); its transparent pixels are the colour key,
 * as the UI's holes are (this chip's per-pixel alpha is not used: alpha on
 * an hifb layer blacked the layer out). Positions are applied by a thread,
 * the newest one each time, so the input thread never waits on the driver.
 */
#ifndef HI_CURSOR_ALIGN
#define HI_CURSOR_ALIGN 1               /* pixels a line must be a multiple of (FY01's VO: 8, or it shows nothing) */
#endif
#ifndef HI_CURSOR_FB
#define HI_CURSOR_FB "/dev/fb3"
#endif
#define CUR_DEV  HI_CURSOR_FB
#define CUR_MAX  128

/* Where the UI is drawn on the output, as place_apply left it (not as
 * asked: it falls back to the screen unscaled, top left). */
typedef struct {
    int      ix, iy;                    /* the UI's rectangle on the output */
    unsigned iw, ih;
    unsigned sw, sh;                    /* the screen it maps from */
    unsigned ow, oh;                    /* the output */
} cur_geo_t;

/* The worker owns fb, len, cw, ch once it runs; arrow, aw, ah are set
 * before it starts. The rest is shared under lock, never held across an
 * ioctl, so a mouse move never waits for the driver. */
static struct {
    int             fd;                 /* -1: no cursor layer */
    uint32_t       *fb;
    size_t          len;
    uint32_t        arrow[CUR_MAX * CUR_MAX];
    int             aw, ah;             /* the arrow, UI pixels */
    int             cw, ch;             /* ... on the output */
    int             x, y, show;         /* wanted: UI coordinates */
    cur_geo_t       geo;
    int             new_pos, new_show, relayout, stop, running;
    pthread_t       thread;
    pthread_mutex_t lock;
    pthread_cond_t  cond;
} C = { .fd = -1, .lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER };

/* The main thread's view of where the UI is now. */
static cur_geo_t geo_now(void)
{
    cur_geo_t g = { g_ix, g_iy, g_iw ? g_iw : g_sw, g_ih ? g_ih : g_sh, g_sw, g_sh,
                    g_place.set ? g_place.ow : g_sw, g_place.set ? g_place.oh : g_sh };
    return g;
}

/* The arrow drawn at the output's scale into the layer. */
static int cursor_draw(const cur_geo_t *g)
{
    unsigned sw = g->sw ? g->sw : 1, sh = g->sh ? g->sh : 1;
    unsigned iw = g->iw, ih = g->ih;
    int cw = (int)((unsigned long)C.aw * iw / sw), ch = (int)((unsigned long)C.ah * ih / sh);
    if (cw < 1) cw = 1;
    if (ch < 1) ch = 1;
    if (cw > CUR_MAX) cw = CUR_MAX;
    if (ch > CUR_MAX) ch = CUR_MAX;
    if (C.fb) munmap(C.fb, C.len);
    C.fb = NULL;
    struct fb_var_screeninfo v;
    struct fb_fix_screeninfo f;
    if (ioctl(C.fd, FBIOGET_VSCREENINFO, &v) < 0) return -1;
    static const struct fb_bitfield a32 = { 24, 8, 0 }, r32 = { 16, 8, 0 }, g32 = { 8, 8, 0 }, b32 = { 0, 8, 0 };
    v.transp = a32;
    v.red = r32;
    v.green = g32;
    v.blue = b32;
    v.bits_per_pixel = 32;
    v.xres = (unsigned)cw;
    v.xres_virtual = ((unsigned)cw + HI_CURSOR_ALIGN - 1) / HI_CURSOR_ALIGN * HI_CURSOR_ALIGN;
    v.yres = v.yres_virtual = (unsigned)ch;
    v.xoffset = v.yoffset = 0;
    v.activate = FB_ACTIVATE_NOW;
    if (ioctl(C.fd, FBIOPUT_VSCREENINFO, &v) < 0 || ioctl(C.fd, FBIOGET_FSCREENINFO, &f) < 0 ||
        f.line_length < (unsigned)cw * 4) {
        fprintf(stderr, "hifb: the cursor layer at %dx%d: %s\n", cw, ch, strerror(errno));
        return -1;
    }
    void *p = mmap(NULL, f.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, C.fd, 0);
    if (p == MAP_FAILED) return -1;
    C.fb = p;
    C.len = f.smem_len;
    for (int y = 0; y < ch; ++y) {
        uint32_t *row = (uint32_t *)((uint8_t *)C.fb + (size_t)y * f.line_length);
        const uint32_t *src = C.arrow + (size_t)(y * C.ah / ch) * (size_t)C.aw;
        for (int x = 0; x < cw; ++x) {
            uint32_t px = src[x * C.aw / cw];
            row[x] = px >> 24 ? 0xFF000000u | (px & 0xFFFFFFu) : FB_KEY;
        }
    }
    key_set(C.fd);
    C.cw = cw;
    C.ch = ch;
    return 0;
}

/* The pointer's point on the output; the layer's origin there, kept on
 * the output (hifb refuses an origin that puts the layer past its edge). */
static void cursor_place(const cur_geo_t *g, int x, int y)
{
    if (g->sw && g->sh) {
        x = g->ix + (int)((long)x * (long)g->iw / (long)g->sw);
        y = g->iy + (int)((long)y * (long)g->ih / (long)g->sh);
    }
    int ow = (int)g->ow, oh = (int)g->oh;
    if (x > ow - C.cw) x = ow - C.cw;
    if (y > oh - C.ch) y = oh - C.ch;
    HIFB_POINT_S pt = { x < 0 ? 0 : x, y < 0 ? 0 : y };
    static int told;
    if (ioctl(C.fd, FBIOPUT_SCREEN_ORIGIN_HIFB, &pt) < 0 && told++ < 3)
        fprintf(stderr, "hifb: cursor origin %d,%d: %s\n", pt.s32XPos, pt.s32YPos, strerror(errno));

}

static void *cursor_thread(void *arg)
{
    vg_thread_name("cursor");
    (void)arg;
    pthread_mutex_lock(&C.lock);
    while (!C.stop) {
        while (!C.stop && !C.new_pos && !C.new_show && !C.relayout) pthread_cond_wait(&C.cond, &C.lock);
        if (C.stop) break;
        int relayout = C.relayout, pos = C.new_pos || relayout, show = C.new_show, on = C.show;
        int x = C.x, y = C.y;
        cur_geo_t g = C.geo;
        C.relayout = C.new_pos = C.new_show = 0;
        pthread_mutex_unlock(&C.lock);
        if (!relayout || cursor_draw(&g) == 0) {
            if (pos) cursor_place(&g, x, y);
        }
        if (show) {
            HI_BOOL b = on ? HI_TRUE : HI_FALSE;
            ioctl(C.fd, FBIOPUT_SHOW_HIFB, &b);
        }
        pthread_mutex_lock(&C.lock);
    }
    pthread_mutex_unlock(&C.lock);
    return NULL;
}

/* A new output size or margins: the arrow scaled and placed again. */
static void cursor_relayout(void)
{
    if (!C.running) return;
    pthread_mutex_lock(&C.lock);
    C.geo = geo_now();
    C.relayout = 1;
    pthread_cond_signal(&C.cond);
    pthread_mutex_unlock(&C.lock);
}

int hal_ui_cursor_create(const uint32_t *argb, int w, int h)
{
    if (w <= 0 || h <= 0 || w > CUR_MAX || h > CUR_MAX || C.running) return -1;
    if (C.fd < 0) C.fd = open(CUR_DEV, O_RDWR);     /* kept open: closing it resets the layer */
    if (C.fd < 0) return -1;                        /* no cursor layer: LVGL draws the pointer */
    pthread_mutex_lock(&C.lock);
    memcpy(C.arrow, argb, (size_t)w * (size_t)h * sizeof *argb);
    C.aw = w;
    C.ah = h;
    C.x = (int)g_sw / 2;
    C.y = (int)g_sh / 2;
    C.show = 0;
    C.stop = 0;
    C.geo = geo_now();
    int ok = cursor_draw(&C.geo) == 0;
    if (ok) {
        HI_BOOL off = HI_FALSE;
        ioctl(C.fd, FBIOPUT_SHOW_HIFB, &off);
        C.new_pos = 1;
        C.running = pthread_create(&C.thread, NULL, cursor_thread, NULL) == 0;
    }
    pthread_mutex_unlock(&C.lock);
    if (C.running) fprintf(stderr, "hifb: the pointer on the cursor layer, %dx%d\n", C.cw, C.ch);
    return C.running ? 0 : -1;
}

void hal_ui_cursor_move(int x, int y)
{
    pthread_mutex_lock(&C.lock);
    if (x != C.x || y != C.y) {
        C.x = x;
        C.y = y;
        C.new_pos = 1;
        pthread_cond_signal(&C.cond);
    }
    pthread_mutex_unlock(&C.lock);
}

void hal_ui_cursor_show(int on)
{
    pthread_mutex_lock(&C.lock);
    if (!on != !C.show) {
        C.show = on != 0;
        C.new_show = 1;
        pthread_cond_signal(&C.cond);
    }
    pthread_mutex_unlock(&C.lock);
}

/* Hidden, the thread stopped: no pointer is left standing over the picture. */
void hal_ui_cursor_delete(void)
{
    if (!C.running) return;
    pthread_mutex_lock(&C.lock);
    C.stop = 1;
    pthread_cond_signal(&C.cond);
    pthread_mutex_unlock(&C.lock);
    pthread_join(C.thread, NULL);
    C.running = 0;
    HI_BOOL off = HI_FALSE;
    ioctl(C.fd, FBIOPUT_SHOW_HIFB, &off);
}
