/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_kvm.c — the zero channel: its JPEG encoder, changed-parts encoder
 * and input mapping as units, then the whole of src/app/kvm.c on an
 * in-memory LVGL display (PARTIAL rendering, as the fbdev UI) with the
 * real evdev reader: pictures come out, and input put in moves, clicks,
 * types into and right-clicks a small UI.
 *
 *   test_kvm                 the tests
 *   test_kvm --serve FILE    that UI with the web server (web.c) as
 *                            FILE configures it, until stdin closes, for
 *                            web_test.py; it prints what the UI got
 *                            ("clicks 1", "text ab", "menu 1", "wheel -1")
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <linux/input.h>

#include "lvgl.h"

#include "config.h"
#include "hal.h"
#include "hal_capture.h"
#include "hal_decoder.h"
#include "hal_display.h"
#include "hal_ui.h"
#include "hal_zero.h"
#include "input_evdev.h"
#include "jpeg_enc.h"
#include "kvm.h"
#include "kvm_app.h"
#include "kvm_enc.h"
#include "kvm_input.h"
#include "web.h"
#include "fake_h264.h"
#include "zero_stream.h"
#include <pthread.h>

#define W 1280
#define H 720

static int g_fail, g_checks;
#define CHECK(c, ...)                                                                \
    do {                                                                             \
        ++g_checks;                                                                  \
        if (!(c)) {                                                                  \
            ++g_fail;                                                                \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                     \
            fprintf(stderr, __VA_ARGS__);                                            \
            fputc('\n', stderr);                                                     \
        }                                                                            \
    } while (0)

/* ---- the platform, faked ----------------------------------------------------------------- */

static const hal_caps_t g_caps = { .name = "test", .display = 1, .decoder = 1, .max_channels = 4 };
const hal_caps_t *hal_caps(void) { return &g_caps; }
const hal_mem_budget_t *hal_mem_budget(void) { return NULL; }
/* api.c (the login check is there) comes with the channels: no decoders. */
int  hal_dec_open(int ch, vg_codec_t c, const vg_stream_info_t *si) { (void)ch; (void)c; (void)si; return -1; }
int  hal_dec_send(int ch, const vg_au_t *au) { (void)ch; (void)au; return -1; }
void hal_dec_catch_up(int ch, int on) { (void)ch; (void)on; }
void hal_dec_reset(int ch) { (void)ch; }
void hal_dec_close(int ch) { (void)ch; }
int  hal_display_set_tile(int ch, const vg_rect_t *r) { (void)ch; (void)r; return 0; }
int  hal_display_settling(int ch) { (void)ch; return 0; }
void hal_display_clear_tile(int ch) { (void)ch; }
void hal_display_set_aspect(int ch, unsigned w, unsigned h, vg_aspect_t how) { (void)ch; (void)w; (void)h; (void)how; }
/* No cursor plane: LVGL draws the pointer, so the pictures have it. */
int  hal_ui_cursor_create(const uint32_t *argb, int w, int h) { (void)argb; (void)w; (void)h; return -1; }
void hal_ui_cursor_move(int x, int y) { (void)x; (void)y; }
void hal_ui_cursor_show(int on) { (void)on; }
void hal_ui_cursor_delete(void) {}
int  hal_cap_start(int in, int ch, hal_cap_cb cb, void *user) { (void)in; (void)ch; (void)cb; (void)user; return -1; }
void hal_cap_stop(int in) { (void)in; }
int  hal_cap_sub_start(int in, hal_cap_cb cb, void *user) { (void)in; (void)cb; (void)user; return -1; }
void hal_cap_sub_stop(int in) { (void)in; }
int  hal_cap_force_idr(int in, int sub) { (void)in; (void)sub; return -1; }
void hal_cap_status(int in, hal_cap_status_t *st) { (void)in; *st = (hal_cap_status_t){ 0 }; }
int  hal_cap_signal(int in) { (void)in; return 0; }

/* The platform's JPEG encoder, faked when VIGIL_TEST_HWJPEG is set: the
 * software one's file with a comment segment "vigil-hw" after its SOI,
 * so a viewer (web_test.py) can tell which encoder made a picture. */
static unsigned g_hw_calls, g_hw_released;
static int      g_hw_fail;
void hal_zero_caps(hal_zero_caps_t *c)
{
    memset(c, 0, sizeof *c);
    c->jpeg = getenv("VIGIL_TEST_HWJPEG") != NULL;
    c->why = "a test";
}
int hal_zero_start(const hal_zero_cfg_t *cfg, hal_cap_cb cb, void *user, char *why, size_t cap)
{
    (void)cfg, (void)cb, (void)user;
    snprintf(why, cap, "a test");
    return -1;
}
void hal_zero_stop(void) {}

/* The stream's encoder, as a platform without writeback has it: what the
 * feed hands over, counted and kept. */
/* atomic: written by the feed's thread, read here while it runs */
static atomic_int              g_pushes;
static atomic_int              g_watched;                /* the stream's clients, as the feed asks */
static int watched(void) { return g_watched; }
static _Atomic unsigned        g_push_w, g_push_h;
static _Atomic unsigned char   g_push_tile, g_push_ui;   /* a luma of the video tile, of the UI */
/* The last picture whole, when it is the screen's size. */
static unsigned char  *g_push_pic;
static pthread_mutex_t g_push_lock = PTHREAD_MUTEX_INITIALIZER;
int hal_zero_push(const hal_pic_t *pic)
{
    pthread_mutex_lock(&g_push_lock);
    if (g_push_pic && pic->w == W && pic->h == H) {
        memcpy(g_push_pic, pic->y, (size_t)W * H);
        memcpy(g_push_pic + W * H, pic->u, (size_t)W * H / 4);
        memcpy(g_push_pic + W * H * 5 / 4, pic->v, (size_t)W * H / 4);
    }
    pthread_mutex_unlock(&g_push_lock);
    ++g_pushes;
    g_push_w = pic->w;
    g_push_h = pic->h;
    g_push_tile = pic->y[(size_t)(pic->h / 8) * pic->ys + pic->w * 7 / 8];
    g_push_ui = pic->y[(size_t)(pic->h * 7 / 8) * pic->ys + pic->w / 8];
    return 0;
}
int hal_zero_jpeg(const unsigned char *y, const unsigned char *u, const unsigned char *v, unsigned w, unsigned h,
                  unsigned ys, unsigned cs, int quality, unsigned char **out, size_t *len)
{
    ++g_hw_calls;
    if (g_hw_fail) return -1;
    jpeg_planes_t p = { y, u, v, w, h, ys, cs };
    jpeg_buf_t b = { 0 };
    long n = jpeg_encode(&p, 0, 0, w, h, quality, &b);
    static const unsigned char com[] = { 0xff, 0xfe, 0, 10, 'v', 'i', 'g', 'i', 'l', '-', 'h', 'w' };
    if (n < 0 || jpeg_buf_reserve(&b, sizeof com) < 0) {
        free(b.p);
        return -1;
    }
    memmove(b.p + 2 + sizeof com, b.p + 2, (size_t)n - 2);
    memcpy(b.p + 2, com, sizeof com);
    *out = b.p;
    *len = (size_t)n + sizeof com;
    return 0;
}
void hal_zero_jpeg_release(void) { ++g_hw_released; }

void hal_ui_hole(lv_color_t *c, lv_opa_t *o)
{
    *c = lv_color_make(0xff, 0x00, 0xff);       /* SigmaStar's colour key */
    *o = LV_OPA_COVER;
}

/* One tile, top right, whose "camera" shows a bar moving with time. */
static atomic_int g_keep;         /* set by the feed's thread too */
static int        g_video_frame;
static atomic_int g_video_still;     /* the bar stays where it starts */
void hal_display_grab_keep(int on) { g_keep = on; }
int hal_display_grab(const hal_pic_t *p)
{
    if (!g_keep) return -1;
    int bar = g_video_still ? 0 : (g_video_frame++ * 16) % 640;
    for (unsigned y = 0; y < 360; ++y)
        for (unsigned x = 640; x < 1280; ++x)
            p->y[(size_t)y * p->ys + x] = (unsigned char)((int)(x - 640) >= bar && (int)(x - 640) < bar + 32 ? 235 : 80);
    for (unsigned y = 0; y < 180; ++y)
        for (unsigned x = 320; x < 640; ++x) {
            p->u[(size_t)y * p->cs + x] = 160;   /* bluish */
            p->v[(size_t)y * p->cs + x] = 110;
        }
    return 0;
}

/* ---- a small UI --------------------------------------------------------------------------- */

static int       g_clicks, g_wheel, g_menu, g_serve;
static lv_obj_t *g_ta, *g_label, *g_menu_obj;
static char      g_said[256];

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...)
{
    if (!g_serve) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_said, sizeof g_said, fmt, ap);
    va_end(ap);
    printf("%s\n", g_said);
    fflush(stdout);
}

static void clicked(lv_event_t *e)
{
    (void)e;
    lv_label_set_text_fmt(g_label, "Clicked %d", ++g_clicks);
    say("clicks %d", g_clicks);
}

static void ta_changed(lv_event_t *e)
{
    (void)e;
    say("text %s", lv_textarea_get_text(g_ta));
}

static lv_indev_t *pointer(void)
{
    lv_indev_t *i = NULL;
    while ((i = lv_indev_get_next(i)) && lv_indev_get_type(i) != LV_INDEV_TYPE_POINTER) {}
    return i;
}

static void right(void)
{
    lv_point_t p;
    lv_indev_get_point(pointer(), &p);
    lv_obj_set_pos(g_menu_obj, p.x, p.y);
    lv_obj_remove_flag(g_menu_obj, LV_OBJ_FLAG_HIDDEN);
    g_menu = 1;
    say("menu 1");
}

static void wheel(int steps)
{
    g_wheel += steps;
    say("wheel %d", g_wheel);
}

static void build_ui(void)
{
    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x202830), 0);
    lv_obj_t *hole = lv_obj_create(scr);
    lv_obj_remove_style_all(hole);
    lv_obj_set_pos(hole, 640, 0);
    lv_obj_set_size(hole, 640, 360);
    lv_obj_set_style_bg_color(hole, lv_color_make(0xff, 0, 0xff), 0);
    lv_obj_set_style_bg_opa(hole, LV_OPA_COVER, 0);
    lv_obj_t *b = lv_button_create(scr);
    lv_obj_set_pos(b, 100, 100);
    lv_obj_set_size(b, 200, 60);
    lv_obj_add_event_cb(b, clicked, LV_EVENT_CLICKED, NULL);
    g_label = lv_label_create(b);
    lv_label_set_text(g_label, "Click me");
    lv_obj_center(g_label);
    g_ta = lv_textarea_create(scr);
    lv_obj_set_pos(g_ta, 100, 200);
    lv_obj_set_size(g_ta, 400, 50);
    lv_textarea_set_one_line(g_ta, true);
    lv_obj_add_event_cb(g_ta, ta_changed, LV_EVENT_VALUE_CHANGED, NULL);
    lv_group_t *grp = lv_group_create();
    lv_group_add_obj(grp, g_ta);
    lv_indev_set_group(input_evdev_keypad(), grp);
    lv_group_focus_obj(g_ta);
    g_menu_obj = lv_obj_create(scr);
    lv_obj_set_size(g_menu_obj, 220, 160);
    lv_obj_set_style_bg_color(g_menu_obj, lv_color_hex(0x16233a), 0);
    lv_obj_t *ml = lv_label_create(g_menu_obj);
    lv_label_set_text(ml, "Context menu\nLive view\nPlayback\nSettings");
    lv_obj_add_flag(g_menu_obj, LV_OBJ_FLAG_HIDDEN);
}

static uint32_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

static uint32_t g_buf[W * 40];
static uint32_t g_scr[W * H];           /* what the monitor shows, 0xRRGGBB */
static int      g_odd;                  /* areas flushed with an odd edge */

static void flush_cb(lv_display_t *d, const lv_area_t *a, uint8_t *px)
{
    lv_draw_buf_t *db = lv_display_get_buf_active(d);
    g_odd += (a->x1 & 1) || (a->y1 & 1) || !(a->x2 & 1) || !(a->y2 & 1);
    for (int y = a->y1; y <= a->y2; ++y) {
        const uint8_t *s = px + (size_t)(y - a->y1) * db->header.stride;
        for (int x = a->x1; x <= a->x2; ++x) {
            uint32_t v;
            if (db->header.cf == LV_COLOR_FORMAT_RGB565) {
                unsigned p = ((const uint16_t *)s)[x - a->x1], r = p >> 11, gg = p >> 5 & 63, b = p & 31;
                v = (r << 3 | r >> 2) << 16 | (gg << 2 | gg >> 4) << 8 | (b << 3 | b >> 2);
            } else {
                v = ((const uint32_t *)s)[x - a->x1] & 0xffffffu;
            }
            g_scr[(size_t)y * W + (unsigned)x] = v;
        }
    }
    lv_display_flush_ready(d);
}

static lv_display_t *ui_up(void)
{
    lv_init();
    lv_tick_set_cb(now_ms);
    lv_display_t *disp = lv_display_create(W, H);
    lv_display_set_flush_cb(disp, flush_cb);
    lv_display_set_buffers(disp, g_buf, NULL, sizeof g_buf, LV_DISPLAY_RENDER_MODE_PARTIAL);
    static const input_hooks_t hooks = { .right = right, .wheel = wheel };
    input_evdev_create(disp, &hooks, 0);
    build_ui();
    kvm_attach(disp);
    return disp;
}

static void pump(int ms)
{
    uint32_t end = now_ms() + (uint32_t)ms;
    while ((int32_t)(end - now_ms()) > 0) {
        lv_timer_handler();
        usleep(2000);
    }
}

/* ---- units --------------------------------------------------------------------------------- */

static void test_jpeg(void)
{
    static unsigned char y[64 * 48], u[32 * 24], v[32 * 24];
    for (int i = 0; i < 64 * 48; ++i) y[i] = (unsigned char)(i % 64 * 4);
    memset(u, 100, sizeof u);
    memset(v, 150, sizeof v);
    jpeg_planes_t p = { y, u, v, 64, 48, 64, 32 };
    jpeg_buf_t b = { 0 };
    long n = jpeg_encode(&p, 0, 0, 64, 48, 75, &b);
    CHECK(n > 600 && b.p[0] == 0xff && b.p[1] == 0xd8 && b.p[n - 2] == 0xff && b.p[n - 1] == 0xd9,
          "jpeg: a whole file (%ld bytes)", n);
    /* SOF0: height and width of the part */
    long sof = -1;
    for (long i = 0; i + 1 < n && sof < 0; ++i)
        if (b.p[i] == 0xff && b.p[i + 1] == 0xc0) sof = i;
    CHECK(sof > 0 && b.p[sof + 5] * 256 + b.p[sof + 6] == 48 && b.p[sof + 7] * 256 + b.p[sof + 8] == 64,
          "jpeg: SOF0 says 64x48");
    size_t before = b.len;
    n = jpeg_encode(&p, 18, 6, 10, 6, 50, &b);         /* odd edges: repeated, not read past */
    CHECK(n > 0 && b.len == before + (size_t)n, "jpeg: a small part, appended");
    CHECK(jpeg_encode(&p, 60, 0, 8, 8, 50, &b) == -1, "jpeg: a part past the edge is refused");
    free(b.p);
}

/* The encoder's integer DCT against the DCT's definition (ITU T.81 A.3.3)
 * in double precision, quantized the same way: blocks of noise, ramps,
 * edges, flat ones and the extremes. The integer one may round a
 * coefficient to the next step where the exact value lies near a half;
 * nothing more. */
static void test_jpeg_dct(void)
{
    static const unsigned char k_zz[64] = {
        0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
        41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
        30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
    };
    static const unsigned char k_ql[64] = {
        16, 11, 10, 16, 24,  40,  51,  61,  12, 12, 14, 19, 26,  58,  60,  55,
        14, 13, 16, 24, 40,  57,  69,  56,  14, 17, 22, 29, 51,  87,  80,  62,
        18, 22, 37, 56, 68,  109, 103, 77,  24, 35, 55, 64, 81,  104, 113, 92,
        49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99,
    };
    unsigned seed = 12345;
    int blocks = 0, coefs = 0, off1 = 0, worse = 0;
    for (int b = 0; b < 400; ++b) {
        unsigned char px[64];
        for (int i = 0; i < 64; ++i) {
            seed = seed * 1103515245u + 12345u;
            int x = i % 8, y = i / 8, v;
            switch (b % 5) {
            case 0: v = (int)(seed >> 16 & 255); break;                       /* noise */
            case 1: v = (b * 7 + x * 20 + y * 9) & 255; break;                 /* ramps */
            case 2: v = x < (b % 8) ? 16 : 235; break;                         /* an edge */
            case 3: v = (b * 13) & 255; break;                                 /* flat */
            default: v = (seed >> 20 & 1) ? 255 : 0; break;                    /* extremes */
            }
            px[i] = (unsigned char)v;
        }
        int quality = 50 + b % 50, q[64];
        jpeg_block_coefs(px, 8, quality, 0, q);
        int scale = quality < 50 ? 5000 / quality : 200 - quality * 2;
        for (int k = 0; k < 64; ++k) {
            int n = k_zz[k], u = n % 8, v = n / 8;
            double sum = 0;
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x)
                    sum += (px[y * 8 + x] - 128) * cos((2 * x + 1) * u * M_PI / 16) * cos((2 * y + 1) * v * M_PI / 16);
            sum *= (u ? 1 : M_SQRT1_2) * (v ? 1 : M_SQRT1_2) / 4;
            int qv = (k_ql[n] * scale + 50) / 100;
            qv = qv < 1 ? 1 : qv > 255 ? 255 : qv;
            int want = (int)lround(sum / qv), d = abs(q[k] - want);
            ++coefs;
            off1 += d == 1;
            worse += d > 1;
        }
        ++blocks;
    }
    CHECK(!worse && off1 * 100 < coefs, "jpeg: integer DCT, %d blocks: %d of %d coefficients one step off, %d more",
          blocks, off1, coefs, worse);
}

static unsigned rd16(const unsigned char *p) { return p[0] | p[1] << 8; }

static void test_enc(void)
{
    test_jpeg_dct();
    enum { PW = 320, PH = 200 };
    static unsigned char pic[PW * PH * 3 / 2];
    memset(pic, 60, sizeof pic);
    jpeg_planes_t p = { pic, pic + PW * PH, pic + PW * PH * 5 / 4, PW, PH, PW, PW / 2 };
    kvm_enc_t e;
    CHECK(kvm_enc_init(&e, PW, PH) == 0, "enc: init");
    unsigned char *m;
    size_t len;
    CHECK(kvm_enc_frame(&e, &p, 70, &m, &len) == 1 && m[0] == 'F' && m[1] == 1 && rd16(m + 2) == PW &&
          rd16(m + 4) == PH && rd16(m + 6) == 1, "enc: the first picture is whole");
    free(m);
    CHECK(kvm_enc_frame(&e, &p, 70, &m, &len) == 0 && !m, "enc: nothing changed, nothing sent");
    pic[105 * PW + 100] = 200;                          /* block (6, 6) */
    CHECK(kvm_enc_frame(&e, &p, 70, &m, &len) == 1 && m[1] == 0 && rd16(m + 6) == 1 && rd16(m + 12) == 96 &&
          rd16(m + 14) == 96 && rd16(m + 16) == 16 && rd16(m + 18) == 16, "enc: one pixel: its block (%u,%u %ux%u)",
          m ? rd16(m + 12) : 0, m ? rd16(m + 14) : 0, m ? rd16(m + 16) : 0, m ? rd16(m + 18) : 0);
    unsigned seq1 = m ? m[8] : 0;
    free(m);
    pic[5 * PW + 5] = 1;                                /* two far apart in one band */
    pic[40 * PW + 300] = 1;
    pic[PW * PH] = 7;                                   /* chroma counts too (block 0, 0) */
    CHECK(kvm_enc_frame(&e, &p, 70, &m, &len) == 1 && rd16(m + 6) == 2, "enc: two places, two parts (%u)",
          m ? rd16(m + 6) : 0);
    CHECK(m && m[8] == seq1 + 1, "enc: numbered");
    if (m) {
        size_t off = KVM_MSG_HEADER;
        unsigned x0 = rd16(m + off), y0 = rd16(m + off + 2), w0 = rd16(m + off + 4), h0 = rd16(m + off + 6);
        off += KVM_PART_HEADER + (m[off + 8] | m[off + 9] << 8 | m[off + 10] << 16);
        unsigned x1 = rd16(m + off), y1 = rd16(m + off + 2), h1 = rd16(m + off + 6);
        CHECK(x0 == 0 && y0 == 0 && w0 == 16 && h0 == 16 && x1 == 288 && y1 == 32 && h1 == 16,
              "enc: parts (%u,%u %ux%u) (%u,%u h %u)", x0, y0, w0, h0, x1, y1, h1);
        CHECK(off + KVM_PART_HEADER + (m[off + 8] | m[off + 9] << 8) == len, "enc: the lengths add up");
    }
    free(m);
    memset(pic, 90, PW * PH);                           /* most of it */
    CHECK(kvm_enc_frame(&e, &p, 70, &m, &len) == 1 && m[1] == 1 && rd16(m + 6) == 1, "enc: most changed: whole");
    free(m);
    kvm_enc_free(&e);
}

/* Only a sum of each block is kept: a change of any byte of a block, by
 * little, is found, and one that only moves its bytes; nothing else is
 * sent for it. */
static void test_enc_blocks(void)
{
    enum { PW = 48, PH = 40 };                          /* the last row of blocks is cut */
    static unsigned char pic[PW * PH * 3 / 2];
    for (size_t i = 0; i < sizeof pic; ++i) pic[i] = (unsigned char)(i * 37 + i / 97);
    jpeg_planes_t p = { pic, pic + PW * PH, pic + PW * PH * 5 / 4, PW, PH, PW, PW / 2 };
    kvm_enc_t e;
    CHECK(kvm_enc_init(&e, PW, PH) == 0, "sums: init");
    unsigned char *m;
    size_t len;
    kvm_enc_frame(&e, &p, 50, &m, &len);
    free(m);
    int missed = 0, wrong = 0;
    for (size_t i = 0; i < sizeof pic; ++i) {
        size_t c = i < PW * PH ? i : (i - PW * PH) % (PW * PH / 4);
        unsigned x = i < PW * PH ? (unsigned)(c % PW) : (unsigned)(c % (PW / 2)) * 2;
        unsigned y = i < PW * PH ? (unsigned)(c / PW) : (unsigned)(c / (PW / 2)) * 2;
        pic[i] ^= 1;
        int rc = kvm_enc_frame(&e, &p, 50, &m, &len);
        if (rc != 1) ++missed;
        else if (rd16(m + 6) != 1 || rd16(m + 12) != (x & ~15u) || rd16(m + 14) != (y & ~15u) || rd16(m + 16) != 16) ++wrong;
        free(m);
    }
    CHECK(!missed && !wrong, "sums: each of %zu bytes changed: its block, and only it (%d missed, %d wrong)", sizeof pic,
          missed, wrong);
    /* the same bytes in another order: two words, two rows */
    unsigned char t[16];
    memcpy(t, pic, 4);
    memcpy(pic, pic + 4, 4);
    memcpy(pic + 4, t, 4);
    CHECK(kvm_enc_frame(&e, &p, 50, &m, &len) == 1, "sums: two words swapped");
    free(m);
    memcpy(t, pic + 16, 16);
    memcpy(pic + 16, pic + 16 + PW, 16);
    memcpy(pic + 16 + PW, t, 16);
    CHECK(kvm_enc_frame(&e, &p, 50, &m, &len) == 1, "sums: two rows swapped");
    free(m);
    CHECK(kvm_enc_frame(&e, &p, 50, &m, &len) == 0, "sums: then nothing");
    kvm_enc_free(&e);
}

/* More changed places than a message takes: the rest in the next one. */
static void test_enc_many(void)
{
    enum { PW = 1920, PH = 1088 };
    unsigned char *pic = calloc(PW * PH * 3 / 2, 1), *m;
    jpeg_planes_t p = { pic, pic + PW * PH, pic + PW * PH * 5 / 4, PW, PH, PW, PW / 2 };
    kvm_enc_t e;
    size_t len;
    CHECK(pic && kvm_enc_init(&e, PW, PH) == 0, "many: init");
    kvm_enc_frame(&e, &p, 50, &m, &len);
    free(m);
    int places = 0;
    for (unsigned y = 0; y < PH; y += 64)
        for (unsigned x = 0; x < PW; x += 64, ++places) pic[(size_t)y * PW + x] = 255;
    int sent = 0, msgs = 0;
    while (msgs < 10 && kvm_enc_frame(&e, &p, 50, &m, &len) == 1) {
        sent += (int)rd16(m + 6);
        ++msgs;
        free(m);
    }
    CHECK(sent == places && msgs == 2, "many: %d places in %d messages (%d sent)", places, msgs, sent);
    kvm_enc_free(&e);
    free(pic);
}

static int fake_hw(const jpeg_planes_t *p, int quality, unsigned char **out, size_t *len)
{
    return hal_zero_jpeg(p->y, p->u, p->v, p->w, p->h, p->ys, p->cs, quality, out, len);
}

/* Whole pictures to the platform's encoder, small parts to software, and
 * software when the platform's refuses. */
static void test_enc_hw(void)
{
    enum { PW = 320, PH = 200 };
    static unsigned char pic[PW * PH * 3 / 2];
    memset(pic, 60, sizeof pic);
    jpeg_planes_t p = { pic, pic + PW * PH, pic + PW * PH * 5 / 4, PW, PH, PW, PW / 2 };
    kvm_enc_t e;
    CHECK(kvm_enc_init(&e, PW, PH) == 0, "hw: init");
    e.hw = fake_hw;
    unsigned char *m;
    size_t len;
    g_hw_calls = 0;
    CHECK(kvm_enc_frame(&e, &p, 70, &m, &len) == 1 && m[1] == 1 && e.n_hw == 1 && e.n_sw == 0 && g_hw_calls == 1,
          "hw: the first, whole picture by the platform's encoder");
    CHECK(m && len > KVM_MSG_HEADER + KVM_PART_HEADER + 16 && !memcmp(m + KVM_MSG_HEADER + KVM_PART_HEADER + 6, "vigil-hw", 8),
          "hw: its file is in the message, its length right");
    if (m) {
        size_t jl = m[KVM_MSG_HEADER + 8] | m[KVM_MSG_HEADER + 9] << 8 | m[KVM_MSG_HEADER + 10] << 16;
        CHECK(KVM_MSG_HEADER + KVM_PART_HEADER + jl == len, "hw: the lengths add up");
    }
    free(m);
    pic[105 * PW + 100] = 200;
    CHECK(kvm_enc_frame(&e, &p, 70, &m, &len) == 1 && m[1] == 0 && e.n_hw == 1 && e.n_sw == 1,
          "hw: a small part in software");
    free(m);
    g_hw_fail = 1;
    memset(pic, 90, PW * PH);
    CHECK(kvm_enc_frame(&e, &p, 70, &m, &len) == 1 && m[1] == 1 && e.n_hw == 1 && e.n_sw == 2,
          "hw: refused: software makes the whole picture");
    free(m);
    g_hw_fail = 0;
    kvm_enc_free(&e);
}

static void test_input(void)
{
    CHECK(kvm_key_code("KeyA") == KEY_A && kvm_key_code("Enter") == KEY_ENTER && kvm_key_code("Escape") == KEY_ESC &&
          kvm_key_code("F1") == KEY_F1 && kvm_key_code("ArrowUp") == KEY_UP && kvm_key_code("Tab") == KEY_TAB &&
          kvm_key_code("ContextMenu") == KEY_COMPOSE && kvm_key_code("ShiftLeft") == KEY_LEFTSHIFT &&
          kvm_key_code("Numpad5") == KEY_KP5 && kvm_key_code("Digit0") == KEY_0, "input: key codes");
    CHECK(kvm_key_code("MetaLeft") == 0 && kvm_key_code("") == 0 && kvm_key_code(NULL) == 0, "input: no such key");
    kvm_ev_t ev[8];
    const char *m = "{\"t\":\"move\",\"x\":2000,\"y\":-5}";
    int n = kvm_input_events(m, strlen(m), W, H, ev, 8);
    CHECK(n == 3 && ev[0].dev == KVM_DEV_POINTER && ev[0].type == EV_ABS && ev[0].code == ABS_X &&
          ev[0].value == W - 1 && ev[1].code == ABS_Y && ev[1].value == 0 && ev[2].type == EV_SYN,
          "input: move, clamped to the screen");
    m = "{\"t\":\"btn\",\"b\":2,\"down\":true}";
    n = kvm_input_events(m, strlen(m), W, H, ev, 8);
    CHECK(n == 2 && ev[0].type == EV_KEY && ev[0].code == BTN_RIGHT && ev[0].value == 1, "input: right button");
    m = "{\"t\":\"btn\",\"b\":0,\"down\":false}";
    n = kvm_input_events(m, strlen(m), W, H, ev, 8);
    CHECK(n == 2 && ev[0].code == BTN_LEFT && ev[0].value == 0, "input: left button up");
    m = "{\"t\":\"wheel\",\"n\":-40}";
    n = kvm_input_events(m, strlen(m), W, H, ev, 8);
    CHECK(n == 2 && ev[0].type == EV_REL && ev[0].code == REL_WHEEL && ev[0].value == -10, "input: wheel, bounded");
    m = "{\"t\":\"key\",\"code\":\"KeyQ\",\"v\":2}";
    n = kvm_input_events(m, strlen(m), W, H, ev, 8);
    CHECK(n == 2 && ev[0].dev == KVM_DEV_KEYBOARD && ev[0].code == KEY_Q && ev[0].value == 2, "input: key repeat");
    m = "{\"t\":\"key\",\"code\":\"MetaLeft\",\"v\":1}";
    CHECK(kvm_input_events(m, strlen(m), W, H, ev, 8) == 0, "input: a key the console has no use for: nothing");
    m = "{\"t\":\"ack\",\"seq\":3}";
    CHECK(kvm_input_events(m, strlen(m), W, H, ev, 8) == -1, "input: not input");
    m = "{\"t\":\"btn\",\"b\":7,\"down\":true}";
    CHECK(kvm_input_events(m, strlen(m), W, H, ev, 8) == -1, "input: no such button");
    CHECK(kvm_input_events("nonsense", 8, W, H, ev, 8) == -1, "input: not JSON");
}

/* ---- the whole: kvm.c on a display ------------------------------------------------------------ */

static int next(kvm_client_t *c, unsigned char **m, size_t *len)
{
    /* kvm_next waits for the UI the LVGL thread draws: this is that thread */
    for (int i = 0; i < 100; ++i) {
        pump(10);
        int rc = kvm_next(c, 30, m, len, 5);
        if (rc) return rc;
    }
    return 0;
}

static void send(kvm_client_t *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void send(kvm_client_t *c, const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    CHECK(kvm_input(c, buf, (size_t)n) == 0, "input accepted: %s", buf);
    pump(60);
}

/* The picture the viewers get, worked out here from what the monitor
 * shows (g_scr) and the camera's tile: the UI in full-range YUV, chroma
 * averaged over each 2x2, the colour key showing the video. */
static int expect_pic(unsigned char *out)
{
    static unsigned char vid[W * H * 3 / 2];
    memset(vid, 16, W * H);
    memset(vid + W * H, 128, W * H / 2);
    hal_pic_t p = { vid, vid + W * H, vid + W * H * 5 / 4, W, H, W, W / 2 };
    hal_display_grab(&p);
    int mixed = 0;
    for (unsigned y = 0; y < H; y += 2)
        for (unsigned x = 0; x < W; x += 2) {
            int su = 0, sv = 0, sa = 0;
            for (unsigned k = 0; k < 4; ++k) {
                size_t i = (size_t)(y + (k >> 1)) * W + x + (k & 1);
                int r = (int)(g_scr[i] >> 16), g = (int)(g_scr[i] >> 8 & 255), b = (int)(g_scr[i] & 255);
                int a = g_scr[i] == 0xff00ff ? 0 : 255, Yv = ((int)vid[i] - 16) * 255 / 219;
                int U = ((-43 * r - 85 * g + 128 * b + 128) >> 8) + 128, V = ((128 * r - 107 * g - 21 * b + 128) >> 8) + 128;
                out[i] = (unsigned char)(a ? (77 * r + 150 * g + 29 * b + 128) >> 8 : Yv);
                su += (U < 0 ? 0 : U > 255 ? 255 : U) * a;
                sv += (V < 0 ? 0 : V > 255 ? 255 : V) * a;
                sa += a;
            }
            size_t j = (size_t)(y / 2) * (W / 2) + x / 2;
            mixed += sa && sa != 1020;
            for (int c = 0; c < 2; ++c) {
                int ui = ((c ? sv : su) + 510) / 1020, vv = ((int)p.u[j] - 128) * 255 / 224 + 128;
                if (c) vv = ((int)p.v[j] - 128) * 255 / 224 + 128;
                int o = sa == 1020 ? ui : ui + (vv * (1020 - sa) + 510) / 1020;
                out[W * H + (size_t)c * (W * H / 4) + j] = (unsigned char)(o > 255 ? 255 : o);
            }
        }
    return mixed;
}

/* Byte for byte what expect_pic says, with the UI changing at odd places
 * after the first whole picture. */
static void test_picture(void)
{
    char why[64];
    unsigned char *want = malloc(W * H * 3 / 2);
    g_push_pic = calloc(W * H * 3 / 2, 1);
    g_video_still = 1;
    /* a small change waiting from before anyone watched, one row high */
    lv_obj_t *o = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(o);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(o, lv_color_make(250, 30, 20), 0);
    lv_obj_set_pos(o, 701, 101);
    lv_obj_set_size(o, 33, 1);
    CHECK(kvm_feed_start(W, H, 20, NULL, why, sizeof why) == 0, "picture: the feed (%s)", why);
    pump(400);
    static const struct { int x, y, w, h; } at[] = { { 701, 101, 33, 1 }, { 633, 351, 21, 19 }, { 901, 77, 1, 1 },
                                                      { 5, 715, 7, 5 }, { 1273, 3, 7, 9 } };
    int bad = 0, mixed = 0;
    g_odd = 0;
    for (size_t k = 0; k < sizeof at / sizeof at[0]; ++k) {
        lv_obj_set_pos(o, at[k].x, at[k].y);
        lv_obj_set_size(o, at[k].w, at[k].h);
        /* a text field's cursor blinks: the picture may be of just before it */
        size_t diff = 1, first = 0;
        for (int t = 0; t < 8 && diff; ++t) {
            pump(t ? 130 : 300);
            int part = expect_pic(want);
            if (!t) mixed += part;
            diff = 0;
            pthread_mutex_lock(&g_push_lock);
            for (size_t i = 0; i < W * H * 3 / 2; ++i)
                if (want[i] != g_push_pic[i] && !diff++) first = i;
            pthread_mutex_unlock(&g_push_lock);
        }
        if (diff && !bad++)
            fprintf(stderr, "  place %zu: %zu bytes differ, the first at %zu\n", k, diff, first);
    }
    CHECK(!bad && mixed, "picture: as the monitor shows it, in %zu places (%d wrong; %d 2x2s partly video)",
          sizeof at / sizeof at[0], bad, mixed);
    CHECK(!g_odd, "picture: whole 2x2s drawn while someone watches (%d areas with an odd edge)", g_odd);
    kvm_feed_stop();
    pump(100);
    lv_obj_set_pos(o, 701, 101);
    pump(100);
    CHECK(g_odd, "picture: ... and as before after that");
    lv_obj_delete(o);
    pthread_mutex_lock(&g_push_lock);
    free(g_push_pic);
    g_push_pic = NULL;
    pthread_mutex_unlock(&g_push_lock);
    free(want);
    g_video_still = 0;
}

static void test_kvm(void)
{
    ui_up();
    pump(50);
    char why[128] = "";
    CHECK(kvm_available(), "kvm: a screen");
    unsigned w, h;
    kvm_screen(&w, &h);
    CHECK(w == W && h == H, "kvm: the screen's size");
    kvm_client_t *a = kvm_open("test a", why, sizeof why), *b = kvm_open("test b", why, sizeof why);
    CHECK(a && b && g_keep, "kvm: two viewers, the platform keeps pictures (%s)", why);
    CHECK(!kvm_open("test c", why, sizeof why) && strstr(why, "viewers"), "kvm: a third is refused (%s)", why);
    unsigned char *m = NULL;
    size_t len = 0;
    CHECK(next(a, &m, &len) == 1 && m[1] == 1 && rd16(m + 2) == W && rd16(m + 4) == H,
          "kvm: a whole first picture at the screen's size");
    free(m);
    /* The video moves: the next picture is the tile (its part of the screen). */
    CHECK(next(a, &m, &len) == 1 && m[1] == 0, "kvm: then only what changed");
    if (m) {
        unsigned x = rd16(m + 12), y = rd16(m + 14);
        CHECK(x >= 640 && y < 360, "kvm: ... in the video's tile (%u,%u)", x, y);
    }
    free(m);
    kvm_options(b, 2, 50);
    CHECK(next(b, &m, &len) == 1 && m[1] == 1 && rd16(m + 2) == W / 2 && rd16(m + 4) == H / 2,
          "kvm: half size, whole after the change");
    free(m);
    kvm_close(b);

    /* Input: the viewer's pointer and keyboard reach the UI through the
     * evdev reader. */
    send(a, "{\"t\":\"move\",\"x\":200,\"y\":130}");
    send(a, "{\"t\":\"btn\",\"b\":0,\"down\":true}");
    send(a, "{\"t\":\"btn\",\"b\":0,\"down\":false}");
    CHECK(g_clicks == 1, "kvm: a click on the button (%d)", g_clicks);
    lv_point_t pt;
    lv_indev_get_point(pointer(), &pt);
    CHECK(pt.x == 200 && pt.y == 130, "kvm: the pointer is where the browser put it (%d,%d)", (int)pt.x, (int)pt.y);
    send(a, "{\"t\":\"key\",\"code\":\"ShiftLeft\",\"v\":1}");
    send(a, "{\"t\":\"key\",\"code\":\"KeyH\",\"v\":1}");
    send(a, "{\"t\":\"key\",\"code\":\"KeyH\",\"v\":0}");
    send(a, "{\"t\":\"key\",\"code\":\"ShiftLeft\",\"v\":0}");
    send(a, "{\"t\":\"key\",\"code\":\"KeyI\",\"v\":1}");
    send(a, "{\"t\":\"key\",\"code\":\"KeyI\",\"v\":0}");
    CHECK(!strcmp(lv_textarea_get_text(g_ta), "Hi"), "kvm: typed (%s)", lv_textarea_get_text(g_ta));
    send(a, "{\"t\":\"move\",\"x\":700,\"y\":500}");
    send(a, "{\"t\":\"btn\",\"b\":2,\"down\":true}");
    send(a, "{\"t\":\"btn\",\"b\":2,\"down\":false}");
    CHECK(g_menu == 1, "kvm: the right button opens the menu");
    send(a, "{\"t\":\"wheel\",\"n\":-2}");
    CHECK(g_wheel == -2, "kvm: the wheel (%d)", g_wheel);
    /* What the UI drew since: the button's new label, the text, the menu. */
    CHECK(next(a, &m, &len) == 1 && rd16(m + 6) >= 2, "kvm: the UI's changes come as parts (%u)",
          m ? rd16(m + 6) : 0);
    free(m);
    /* A button held when the viewer goes is let go (the pipe ends). */
    send(a, "{\"t\":\"move\",\"x\":200,\"y\":130}");
    send(a, "{\"t\":\"btn\",\"b\":0,\"down\":true}");
    kvm_close(a);
    pump(100);
    CHECK(g_clicks == 2 && !g_keep, "kvm: closed: the press ends as a click, the platform lets go (%d)", g_clicks);

    /* The zero channel's stream where the platform has no writeback: the
     * screen composed here, at the stream's size and rate, to its encoder. */
    CHECK(kvm_feed_start(W + 2, H, 10, NULL, why, sizeof why) < 0 && strstr(why, "larger"), "feed: not past the screen (%s)",
          why);
    g_pushes = 0;
    CHECK(kvm_feed_start(W / 2, H / 2, 20, NULL, why, sizeof why) == 0 && g_keep, "feed: started, the platform keeps pictures (%s)",
          why);
    pump(1500);
    CHECK(g_pushes >= 8 && g_pushes <= 32 && g_push_w == W / 2 && g_push_h == H / 2,
          "feed: pictures at the stream's size, about its rate (%d of %ux%u)", g_pushes, g_push_w, g_push_h);
    CHECK(g_push_tile == 74 || g_push_tile == 255, "feed: the video's tile in it, full range (%u)", g_push_tile);
    a = kvm_open("with the feed", why, sizeof why);
    CHECK(a != NULL, "feed: a viewer beside it (%s)", why);
    kvm_close(a);
    CHECK(g_keep, "feed: the viewer gone, the feed keeps the platform's pictures");
    kvm_feed_stop();
    int n = g_pushes;
    pump(300);
    CHECK(!g_keep && g_pushes == n, "feed: stopped, nothing more, the platform lets go");
    CHECK(kvm_feed_start(W, H, 10, NULL, why, sizeof why) == 0, "feed: at the screen's own size (%s)", why);
    pump(400);
    CHECK(g_push_w == W && g_push_h == H, "feed: ... copied as it is");

    /* Composed only while someone watches the stream: a few seconds from
     * its start (its size known to the servers), then nothing and the
     * picture let go until a client comes, with a whole UI again. */
    g_watched = 0;
    CHECK(kvm_feed_start(W / 2, H / 2, 20, watched, why, sizeof why) == 0 && g_keep,
          "feed (watched): started, composing at first (%s)", why);
    pump(6000);
    n = g_pushes;
    pump(400);
    CHECK(!g_keep && g_pushes == n, "feed (watched): no one watches: nothing composed, the platform lets go");
    a = kvm_open("a viewer, unwatched stream", why, sizeof why);
    CHECK(a != NULL && g_keep, "feed (watched): a viewer still gets the screen (%s)", why);
    kvm_close(a);
    CHECK(!g_keep, "feed (watched): ... and the platform lets go after it");
    g_watched = 1;
    g_push_ui = 0;
    pump(600);
    CHECK(g_keep && g_pushes > n && g_push_ui != 0, "feed (watched): a client: composed again, the UI in it (%d, %u)",
          g_pushes - n, g_push_ui);
    g_watched = 0;
    pump(6000);
    n = g_pushes;
    pump(300);
    CHECK(!g_keep && g_pushes == n, "feed (watched): the client gone: stopped again after a while");
    kvm_feed_stop();
    CHECK(!g_keep, "feed (watched): stopped");
    test_picture();
    CHECK(kvm_feed_start(W, H, 10, NULL, why, sizeof why) == 0, "feed: again for the detach (%s)", why);

    kvm_detach();                       /* stops the feed too */
    CHECK(!kvm_available() && !kvm_open("late", why, sizeof why), "kvm: detached: no screen");
    CHECK(!g_keep, "feed: stopped with the screen");
}

/* ---- --serve ---------------------------------------------------------------------------------- */

static volatile sig_atomic_t g_stop;
static void on_signal(int s) { (void)s; g_stop = 1; }

/* VIGIL_TEST_STREAM: the zero channel's stream as if the platform
 * encoded the screen (a grey picture with a moving band, I_PCM H.264,
 * 320x176 at 10 a second), for the Console page's video (webui shots). */
static void *stream_main(void *arg)
{
    (void)arg;
    enum { SW = 320, SH = 176 };
    static uint8_t y[SW * SH], u[SW * SH / 4], v[SW * SH / 4];
    memset(u, 128, sizeof u);
    memset(v, 128, sizeof v);
    zero_stream_started(SW, SH, 10, 1024, VG_CODEC_H264);
    for (unsigned n = 0; !g_stop; ++n) {
        for (unsigned r = 0; r < SH; ++r)
            for (unsigned x = 0; x < SW; ++x) y[r * SW + x] = (x + n * 8) % SW < 24 ? 235 : (uint8_t)(40 + r / 2);
        fake_pic_t p = { y, u, v, SW, SH, SW, SW / 2 };
        uint8_t *au;
        size_t len;
        if (fake_h264_frame(&p, n, &au, &len) == 0) {
            vg_au_t a = { .codec = VG_CODEC_H264, .data = au, .len = len, .pts_us = (uint64_t)n * 100000u + 1, .key = 1 };
            zero_stream_au(NULL, &a);
            free(au);
        }
        usleep(100000);
    }
    return NULL;
}

static int serve(const char *cfg)
{
    g_serve = 1;
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN);
    if (config_init(cfg) < 0) {
        fprintf(stderr, "config %s\n", cfg);
        return 1;
    }
    ui_up();
    if (web_start() < 0) return 1;
    pthread_t st;
    int streaming = getenv("VIGIL_TEST_STREAM") && pthread_create(&st, NULL, stream_main, NULL) == 0;
    printf("ready\n");
    fflush(stdout);
    struct pollfd pf = { .fd = 0, .events = POLLIN };
    while (!g_stop) {
        lv_timer_handler();
        if (poll(&pf, 1, 5) > 0) {
            char b[64];
            if (read(0, b, sizeof b) <= 0) break;
        }
    }
    g_stop = 1;
    if (streaming) {
        pthread_join(st, NULL);
        zero_stream_stopped(ZS_OFF, "");
    }
    web_stop();
    kvm_detach();
    input_evdev_delete();
    lv_deinit();
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "--serve")) return serve(argv[2]);
    test_jpeg();
    test_enc();
    test_enc_blocks();
    test_enc_many();
    test_enc_hw();
    test_input();
    test_kvm();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
