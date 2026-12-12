/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_ui_nvtfb.c — the UI layer on Novatek: LVGL drawing into the display's
 * GUI plane, /dev/fb1 (plane 1, ARGB8888, hal_novatek.c's display_init),
 * above the video plane. A tile is a hole: pixels of alpha 0, through
 * which the video plane shows. The pointer is the display controller's
 * hardware cursor (LCD300_IOC_SET_IOCURSOR on the same device): it is in
 * neither plane, so the zero channel's picture does not carry it (the web
 * console's viewer has its own) and it moves without LVGL redrawing. */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/fb.h>

#include "lvgl.h"

#include "hal_ui.h"
#include "nvt_hal.h"

#define FB_DEV "/dev/fb1"

static struct {
    int       fd;
    uint8_t  *p;
    size_t    len;
    unsigned  w, h, line;
} F = { .fd = -1 };

static void flush_cb(lv_display_t *disp, const lv_area_t *a, uint8_t *px)
{
    if (F.p && a->x1 >= 0 && a->y1 >= 0 && a->x2 >= a->x1 && a->y2 >= a->y1 && (unsigned)a->x2 < F.w &&
        (unsigned)a->y2 < F.h) {
        int32_t w = lv_area_get_width(a);
        uint32_t stride = lv_draw_buf_width_to_stride((uint32_t)w, lv_display_get_color_format(disp));
        for (int32_t y = a->y1; y <= a->y2; ++y, px += stride)
            memcpy(F.p + (size_t)y * F.line + (size_t)a->x1 * 4, px, (size_t)w * 4);
    }
    if (lv_display_flush_is_last(disp)) nvt_stale_sweep();
    lv_display_flush_ready(disp);
}

lv_display_t *hal_ui_create(unsigned w, unsigned h)
{
    F.fd = open(FB_DEV, O_RDWR | O_CLOEXEC);
    if (F.fd < 0) {
        fprintf(stderr, "open %s: %s\n", FB_DEV, strerror(errno));
        return NULL;
    }
    struct fb_var_screeninfo var;
    struct fb_fix_screeninfo fix;
    if (ioctl(F.fd, FBIOGET_VSCREENINFO, &var) < 0 || ioctl(F.fd, FBIOGET_FSCREENINFO, &fix) < 0) {
        fprintf(stderr, "%s: screen info: %s\n", FB_DEV, strerror(errno));
        return NULL;
    }
    /* The plane is set up at the display's mode (hal_init); the UI draws
     * at its size. */
    if (var.bits_per_pixel != 32 || var.xres < w || var.yres < h) {
        fprintf(stderr, "%s is %ux%u at %u bpp; the UI needs %ux%u at 32\n", FB_DEV, var.xres, var.yres,
                var.bits_per_pixel, w, h);
        return NULL;
    }
    F.len = fix.smem_len;
    F.line = fix.line_length;
    F.w = w;
    F.h = h;
    void *p = mmap(NULL, F.len, PROT_READ | PROT_WRITE, MAP_SHARED, F.fd, 0);
    if (p == MAP_FAILED) {
        fprintf(stderr, "mmap %s: %s\n", FB_DEV, strerror(errno));
        return NULL;
    }
    F.p = p;
    memset(F.p, 0, F.len);              /* clear: the video plane shows until the UI draws */
    lv_display_t *disp = lv_display_create((int32_t)w, (int32_t)h);
    if (!disp) return NULL;
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_ARGB8888);
    /* LVGL draws into its own buffer, copied to the plane line by line. */
    static uint8_t *buf;
    size_t bl = (size_t)w * h / 8 * 4;
    if (!buf) buf = lv_malloc(bl);
    if (!buf) return NULL;
    lv_display_set_buffers(disp, buf, NULL, (uint32_t)bl, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(disp, flush_cb);
    return disp;
}

/* A tile: transparent, the video plane under it. */
void hal_ui_hole(lv_color_t *color, lv_opa_t *opa)
{
    *color = lv_color_black();
    *opa = LV_OPA_TRANSP;
}

/* The display driver's cursor ioctl (opennovatek's and the vendor's
 * flcd300: LCD300_IOC_SET_IOCURSOR). Its argument, despite the int in the
 * command, is the kernel's struct fb_cursor as the kernel lays it out (72
 * bytes on 32-bit ARM, 104 on AArch64), so userland of the kernel's width.
 * The image: 64 x 64 at 4 bits a pixel, the first pixel in a byte's high
 * nibble; value 0 transparent, k the colour map's entry k - 1 (15 at most).
 * No hot spot: the place is the image's top left, as vigil's arrow's tip. */
#define NVT_IOC_SET_IOCURSOR _IOW('g', 7, unsigned int)
#define CUR_SETIMAGE 0x01
#define CUR_SETPOS   0x02
#define CUR_SETCMAP  0x08
#define CUR_SIZE     64
#define CUR_COLOURS  15

typedef struct {
    unsigned short set, enable, rop, pad;
    unsigned long  mask;
    unsigned short hot_x, hot_y;
    struct {
        unsigned int  dx, dy, width, height, fg_color, bg_color;
        unsigned char depth;
        unsigned long data;
        struct {
            unsigned int  start, len;
            unsigned long red, green, blue, transp;
        } cmap;
    } image;
} nvt_cursor_t;
_Static_assert(sizeof(nvt_cursor_t) == (sizeof(long) == 8 ? 104 : 72), "struct fb_cursor's layout");

static struct {
    pthread_mutex_t lock;
    int             on;             /* created */
    int             show;
    int             x, y;           /* on the screen */
} C = { .lock = PTHREAD_MUTEX_INITIALIZER };

/* Under C.lock: the place and the shown state, which every call sets (the
 * driver turns the cursor on or off with each). */
static int cursor_apply(void)
{
    nvt_cursor_t c;
    memset(&c, 0, sizeof c);
    c.set = CUR_SETPOS;
    c.enable = (unsigned short)C.show;
    c.image.dx = (unsigned)C.x;
    c.image.dy = (unsigned)C.y;
    return ioctl(F.fd, NVT_IOC_SET_IOCURSOR, &c);
}

int hal_ui_cursor_create(const uint32_t *argb, int w, int h)
{
    if (F.fd < 0 || !argb || w <= 0 || h <= 0 || w > CUR_SIZE || h > CUR_SIZE) return -1;
    /* the arrow's colours into the map, the first 15 kept and any further
     * one drawn in its nearest (vigil's arrow has two) */
    static uint8_t img[CUR_SIZE * CUR_SIZE / 2];
    uint16_t red[CUR_COLOURS], green[CUR_COLOURS], blue[CUR_COLOURS];
    uint32_t pal[CUR_COLOURS];
    unsigned n = 0;
    memset(img, 0, sizeof img);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            uint32_t p = argb[y * w + x];
            if (p >> 24 < 0x80) continue;
            p &= 0xffffff;
            unsigned k = 0, best = 0;
            long dbest = -1;
            for (k = 0; k < n && pal[k] != p; ++k) {
                long dr = (long)(p >> 16) - (long)(pal[k] >> 16), dg = (long)(p >> 8 & 0xff) - (long)(pal[k] >> 8 & 0xff),
                     db = (long)(p & 0xff) - (long)(pal[k] & 0xff), d = dr * dr + dg * dg + db * db;
                if (dbest < 0 || d < dbest) dbest = d, best = k;
            }
            if (k == n && n < CUR_COLOURS) pal[n++] = p;
            else if (k == n) k = best;
            uint8_t v = (uint8_t)(k + 1);
            img[y * (CUR_SIZE / 2) + x / 2] |= x & 1 ? v : (uint8_t)(v << 4);
        }
    for (unsigned k = 0; k < n; ++k) {
        red[k] = (uint16_t)(pal[k] >> 16);
        green[k] = (uint16_t)(pal[k] >> 8 & 0xff);
        blue[k] = (uint16_t)(pal[k] & 0xff);
    }
    nvt_cursor_t c;
    memset(&c, 0, sizeof c);
    c.set = CUR_SETIMAGE | CUR_SETCMAP;
    c.image.width = c.image.height = CUR_SIZE;
    c.image.depth = 4;
    c.image.data = (unsigned long)(uintptr_t)img;
    c.image.cmap.len = n;
    c.image.cmap.red = (unsigned long)(uintptr_t)red;
    c.image.cmap.green = (unsigned long)(uintptr_t)green;
    c.image.cmap.blue = (unsigned long)(uintptr_t)blue;
    pthread_mutex_lock(&C.lock);
    int rc = n ? ioctl(F.fd, NVT_IOC_SET_IOCURSOR, &c) : -1;
    if (rc == 0) {
        nvt_ui_point((int)F.w / 2, (int)F.h / 2, &C.x, &C.y);
        C.show = 0;
        rc = cursor_apply();
    }
    C.on = rc == 0;
    pthread_mutex_unlock(&C.lock);
    if (rc) fprintf(stderr, "%s: no hardware cursor (%s): the pointer is drawn with the UI\n", FB_DEV, strerror(errno));
    return rc ? -1 : 0;
}

/* One register write in the driver: cheap enough for every mouse report. */
void hal_ui_cursor_move(int x, int y)
{
    int sx, sy;
    nvt_ui_point(x, y, &sx, &sy);
    pthread_mutex_lock(&C.lock);
    if (C.on && (sx != C.x || sy != C.y)) {
        C.x = sx;
        C.y = sy;
        cursor_apply();
    }
    pthread_mutex_unlock(&C.lock);
}

void hal_ui_cursor_show(int on)
{
    pthread_mutex_lock(&C.lock);
    if (C.on && !on != !C.show) {
        C.show = on != 0;
        cursor_apply();
    }
    pthread_mutex_unlock(&C.lock);
}

/* Hidden: vigild gone, no pointer is left standing over the picture. */
void hal_ui_cursor_delete(void)
{
    pthread_mutex_lock(&C.lock);
    if (C.on) {
        C.show = 0;
        cursor_apply();
        C.on = 0;
    }
    pthread_mutex_unlock(&C.lock);
}
