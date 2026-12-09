/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_ui_nvtfb.c — the UI layer on Novatek: LVGL drawing into the display's
 * GUI plane, /dev/fb1 (plane 1, ARGB8888, hal_novatek.c's display_init),
 * above the video plane. A tile is a hole: pixels of alpha 0, through
 * which the video plane shows. The pointer is LVGL's own (no cursor
 * plane is used yet: hal_ui_cursor_create declines). */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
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

int  hal_ui_cursor_create(const uint32_t *argb, int w, int h) { (void)argb, (void)w, (void)h; return -1; }
void hal_ui_cursor_move(int x, int y) { (void)x, (void)y; }
void hal_ui_cursor_show(int on) { (void)on; }
void hal_ui_cursor_delete(void) {}
