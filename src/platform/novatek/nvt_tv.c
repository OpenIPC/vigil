/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nvt_tv.c — the TV output (CVBS) of a Novatek NVR (hal_display_set_tv;
 * docs/platforms/novatek.md, "TV out").
 *
 * The second display controller, LCD210 (HDAL videoout device 1), drives
 * the composite output through the TV encoder. It shows what LCD310 (HDMI,
 * VGA) shows, as the stock Apps do (the vendor's "d1wb" mirror): LCD310
 * writes its whole screen back, scaled to the TV's 720x576 or 720x480, into
 * a ring of three 4:2:2 buffers, and LCD210's video plane follows the ring
 * (open_flcd300-pip / open_flcd200-pip, SET_WBADDR_EX on both, with a
 * shared block where each keeps its index). So the TV has the video and
 * the menus with nothing drawn twice; the margin is the write-back's own
 * (the picture placed inside the buffer), black round it.
 *
 * The memory (the ring, the shared block, LCD210's three planes) is one
 * block of HDAL's user pool, set aside at start (nvt_tv_reserve_kb, from
 * what pools_init has left over) and taken at the first use.
 *
 * The zero channel's write-back jobs (hal_novatek.c) borrow the same
 * write-back: the driver puts the ring back after each, so the TV may
 * stutter while a browser watches the zero channel. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>

#include "hdal.h"
#include "hal_display.h"
#include "nvt_hal.h"

#define TV_W      720
#define TV_H_MAX  576
#define RING      3
#define BUF_BYTES (TV_W * TV_H_MAX * 2)         /* one 4:2:2 picture at PAL */
#define SHM_BYTES 4096u                         /* the drivers use 128 of it; a page keeps it aligned */
#define ALIGN4K(x) (((x) + 4095u) & ~4095u)
/* LCD210's planes as HDAL's own tool sets them for CVBS: the video plane
 * 4:2:2, the GUI plane 16 bit, the cursor plane 8 bit (unused here, but
 * its set-up wants all three) */
#define P0_BYTES  ALIGN4K(TV_W * TV_H_MAX * 16 / 8)
#define P1_BYTES  ALIGN4K(TV_W * TV_H_MAX * 16 / 8)
#define P2_BYTES  ALIGN4K(TV_W * TV_H_MAX * 8 / 8)
#define TV_BYTES  (SHM_BYTES + P0_BYTES + P1_BYTES + P2_BYTES + RING * ALIGN4K(BUF_BYTES))

/* the drivers' struct lcd300_wbaddr_ex / lcd200_wbaddr_ex (the same 64 /
 * 96 bytes: unsigned long as the caller's) */
typedef struct {
    int           enable;
    int           wb_lx, wb_ty, wb_rx, wb_by;
    int           wb_width, wb_height;
    unsigned long wb_ba[5];
    unsigned int  piece_buffer_sz;
    unsigned int  num_of_piece;
    unsigned long share_mem_ba;
    unsigned int  share_mem_sz;
} wbaddr_ex_t;

#define LCD300_IOC_SET_WBADDR_EX _IOW('g', 50, wbaddr_ex_t)
#define LCD200_IOC_SET_WBADDR_EX _IOW('h', 51, wbaddr_ex_t)
#define LCD200_IOC_SET_CHIPSTATE _IOW('h', 33, unsigned int)

static struct {
    int       avail;                    /* LCD210 there and the memory set aside */
    UINTPTR   pa;
    void     *va;
    int       std;                      /* HAL_TV_* in force */
    unsigned  margin;
} g_tv = { .std = HAL_TV_OFF };

int nvt_tv_present(void) { return access("/dev/hdal_lcd200_0", F_OK) == 0; }

unsigned nvt_tv_reserve_kb(void) { return nvt_tv_present() ? (TV_BYTES + 1023u) / 1024u : 0; }

void nvt_tv_reserved(int ok) { g_tv.avail = ok && nvt_tv_present(); }

int nvt_tv_available(void) { return g_tv.avail; }

/* /dev/fbN of the frame buffer named `id` (/sys/class/graphics/fbN/name) */
static int fb_open(const char *id)
{
    DIR *d = opendir("/sys/class/graphics");
    if (!d) return -1;
    int fd = -1;
    struct dirent *e;
    while (fd < 0 && (e = readdir(d))) {
        if (strncmp(e->d_name, "fb", 2) || strlen(e->d_name) > 8) continue;
        char p[300], name[32] = "";
        snprintf(p, sizeof p, "/sys/class/graphics/%s/name", e->d_name);
        FILE *f = fopen(p, "r");
        if (!f) continue;
        if (fgets(name, sizeof name, f)) name[strcspn(name, "\n")] = 0;
        fclose(f);
        if (strcmp(name, id)) continue;
        snprintf(p, sizeof p, "/dev/%s", e->d_name);
        fd = open(p, O_RDWR | O_CLOEXEC);
    }
    closedir(d);
    return fd;
}

static int ring_ioctl(const char *fb, unsigned long req, const void *x)
{
    int fd = fb_open(fb);
    if (fd < 0) return -1;
    int r = ioctl(fd, req, x);
    int e = errno;
    close(fd);
    errno = e;
    return r;
}

/* the TV's lines at standard `std` */
static unsigned tv_h(int std) { return std == HAL_TV_NTSC ? 480u : 576u; }

static UINTPTR ring_pa(int i) { return g_tv.pa + SHM_BYTES + P0_BYTES + P1_BYTES + P2_BYTES + (UINTPTR)i * ALIGN4K(BUF_BYTES); }

/* every ring buffer black (4:2:2 U Y V Y), so the margins the write-back
 * leaves alone are */
static void ring_black(void)
{
    unsigned char *p = (unsigned char *)g_tv.va + SHM_BYTES + P0_BYTES + P1_BYTES + P2_BYTES;
    size_t n = (size_t)RING * ALIGN4K(BUF_BYTES);
    for (size_t i = 0; i + 3 < n; i += 4) {
        p[i] = 0x80;
        p[i + 1] = 0x10;
        p[i + 2] = 0x80;
        p[i + 3] = 0x10;
    }
    hd_common_mem_flush_cache(p, (unsigned)n);
}

/* LCD210 at `std` (HAL_TV_OFF: its output off) */
static int lcd210_mode(int std)
{
    HD_PATH_ID ctrl;
    HD_RESULT r = hd_videoout_open(0, (HD_OUT_ID)HD_VIDEOOUT_1_CTRL, &ctrl);
    if (r != HD_OK) return (int)r;
    HD_VIDEOOUT_DEV_CONFIG dev;
    memset(&dev, 0, sizeof dev);
    HD_VIDEOOUT_DEVNVR_CONFIG *n = &dev.devnvr_cfg;
    if (std == HAL_TV_OFF) {
        n->mode.output_type = HD_COMMON_VIDEO_OUT_TYPE_NONE;
    } else {
        n->mode.output_type = HD_COMMON_VIDEO_OUT_CVBS;
        n->mode.input_dim = std == HAL_TV_NTSC ? HD_VIDEOOUT_IN_720x480 : HD_VIDEOOUT_IN_720x576;
        n->mode.output_mode.cvbs = std == HAL_TV_NTSC ? HD_VIDEOOUT_CVBS_NTSC : HD_VIDEOOUT_CVBS_PAL;
    }
    /* 0: the driver stops LCD210 and powers the CVBS DAC down (SET_CHIPSTATE) */
    n->chip_state = std != HAL_TV_OFF;
    static const unsigned bpp[3] = { 16, 16, 8 }, len[3] = { P0_BYTES, P1_BYTES, P2_BYTES };
    UINTPTR at = g_tv.pa + SHM_BYTES;
    for (int p = 0; p < 3; ++p) {
        n->plane[p].max_w = TV_W;
        n->plane[p].max_h = (int)tv_h(std);
        n->plane[p].max_bpp = (int)bpp[p];
        n->plane[p].ddr_id = DDR_ID0;
        n->plane[p].buf_paddr = at;
        n->plane[p].buf_len = len[p];
        at += len[p];
    }
    r = hd_videoout_set(ctrl, HD_VIDEOOUT_PARAM_DEV_CONFIG, &dev);
    if (r == HD_ERR_NG) {
        /* set up by an earlier vigild (LCD210 is not taken down at the
         * end, as LCD310 is not): its set-up stays, the standard is the
         * mode's, and on / off the driver's chip state */
        r = std == HAL_TV_OFF ? HD_OK : hd_videoout_set(ctrl, HD_VIDEOOUT_PARAM_MODE, &n->mode);
        unsigned on = std != HAL_TV_OFF;
        if (r == HD_OK && ring_ioctl("flcd", LCD200_IOC_SET_CHIPSTATE, &on) < 0) r = HD_ERR_SYS;
    }
    hd_videoout_close(ctrl);
    return (int)r;
}

/* the ring off on both sides: the reader first, so it never shows a
 * buffer the writer has let go */
static void ring_off(void)
{
    wbaddr_ex_t off;
    memset(&off, 0, sizeof off);
    ring_ioctl("flcd", LCD200_IOC_SET_WBADDR_EX, &off);
    ring_ioctl("lcd300:0_fb0", LCD300_IOC_SET_WBADDR_EX, &off);
}

static int ring_on(int std, unsigned margin)
{
    unsigned h = tv_h(std);
    /* % of the picture at each edge; the write-back wants even left / right */
    int lx = (int)(TV_W * margin / 100u) & ~1, ty = (int)(h * margin / 100u);
    wbaddr_ex_t x;
    memset(&x, 0, sizeof x);
    x.enable = 1;
    x.wb_lx = x.wb_rx = lx;
    x.wb_ty = x.wb_by = ty;
    x.wb_width = TV_W;
    x.wb_height = (int)h;
    for (int i = 0; i < RING; ++i) x.wb_ba[i] = (unsigned long)ring_pa(i);
    x.piece_buffer_sz = TV_W * h * 2;
    x.num_of_piece = RING;
    x.share_mem_ba = (unsigned long)g_tv.pa;
    x.share_mem_sz = 128;
    ring_black();
    if (ring_ioctl("lcd300:0_fb0", LCD300_IOC_SET_WBADDR_EX, &x) < 0) {
        fprintf(stderr, "novatek: TV out: LCD310's write-back ring: %s\n", strerror(errno));
        return -1;
    }
    if (ring_ioctl("flcd", LCD200_IOC_SET_WBADDR_EX, &x) < 0) {
        fprintf(stderr, "novatek: TV out: LCD210 on the ring: %s\n", strerror(errno));
        ring_off();
        return -1;
    }
    return 0;
}

int hal_display_set_tv(int standard, unsigned margin_pct)
{
    if (!g_tv.avail) return -1;
    if (standard != HAL_TV_PAL && standard != HAL_TV_NTSC) standard = HAL_TV_OFF;
    if (margin_pct > 10) margin_pct = 10;
    if (standard == g_tv.std && (standard == HAL_TV_OFF || margin_pct == g_tv.margin)) return 0;
    if (!g_tv.va && standard != HAL_TV_OFF) {
        void *va = NULL;
        if (hd_common_mem_alloc("vigil-tv", &g_tv.pa, &va, TV_BYTES, DDR_ID0) != HD_OK || !va) {
            fprintf(stderr, "novatek: TV out: no %u bytes of HDAL memory\n", (unsigned)TV_BYTES);
            return -1;
        }
        g_tv.va = va;
        memset(va, 0, SHM_BYTES);
        hd_common_mem_flush_cache(va, SHM_BYTES);
    }
    if (g_tv.std != HAL_TV_OFF) ring_off();
    if (standard != g_tv.std) {
        int r = lcd210_mode(standard);
        if (r != HD_OK) {
            fprintf(stderr, "novatek: TV out: LCD210 %s: %d\n",
                    standard == HAL_TV_OFF ? "off" : standard == HAL_TV_PAL ? "PAL" : "NTSC", r);
            g_tv.std = HAL_TV_OFF;
            return -1;
        }
    }
    g_tv.std = standard;
    g_tv.margin = margin_pct;
    if (standard == HAL_TV_OFF) return 0;
    if (ring_on(standard, margin_pct) < 0) return -1;
    fprintf(stderr, "novatek: TV out %s %ux%u, the HD picture written back to it, margin %u %%\n",
            standard == HAL_TV_PAL ? "PAL" : "NTSC", TV_W, tv_h(standard), margin_pct);
    return 0;
}

void nvt_tv_shutdown(void)
{
    if (g_tv.std != HAL_TV_OFF) {
        ring_off();
        lcd210_mode(HAL_TV_OFF);
        g_tv.std = HAL_TV_OFF;
    }
    if (g_tv.va) hd_common_mem_free(g_tv.pa, g_tv.va);
    g_tv.va = NULL;
}
