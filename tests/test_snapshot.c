/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_snapshot.c — snapshot.c's choices and the recorder's own pictures,
 * on a faked platform: a decoder picture (video range, a known pattern)
 * for channel 1, none for channel 2; channels 4 and 5 local inputs 1 and
 * 2, the platform's JPEG for input 2 only. Writes the JPEGs it made into DIR
 * (nvr.jpg at 704x576, full.jpg at 1920x1080) for snapshot_test.py to
 * decode with PIL.
 *
 *   test_snapshot DIR
 */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#include "config.h"
#include "hal.h"
#include "hal_capture.h"
#include "hal_decoder.h"
#include "hal_display.h"
#include "hal_zero.h"
#include "jpeg_enc.h"
#include "snap_cam.h"
#include "snap_store.h"
#include "snapshot.h"
#include "sys.h"

/* No JPEG encoder of the platform's: snapshots in software (hw_jpeg.c). */
void hal_zero_caps(hal_zero_caps_t *c) { memset(c, 0, sizeof *c); }
int hal_zero_jpeg(const unsigned char *y, const unsigned char *u, const unsigned char *v, unsigned w, unsigned h,
                  unsigned ys, unsigned cs, int quality, unsigned char **out, size_t *len)
{
    (void)y, (void)u, (void)v, (void)w, (void)h, (void)ys, (void)cs, (void)quality, (void)out, (void)len;
    return -1;
}
void hal_zero_jpeg_release(void) {}
/* A keyframe decoded on the side: none, or (g_side) a black one, `shrink`
 * times smaller as asked. */
static int g_side;
static unsigned g_shrink;
int hal_dec_still(vg_codec_t codec, const vg_stream_info_t *si, const vg_au_t *key, unsigned shrink, int timeout_ms,
                  hal_pic_t *pic, char *why, size_t cap)
{
    (void)codec, (void)key, (void)timeout_ms;
    g_shrink = shrink;
    if (!g_side) {
        snprintf(why, cap, "no decoder on the side here");
        return -1;
    }
    unsigned w = si->width / shrink & ~1u, h = si->height / shrink & ~1u;
    unsigned char *y = calloc(1, (size_t)w * h * 3 / 2);
    if (!y) return -1;
    *pic = (hal_pic_t){ y, y + (size_t)w * h, y + (size_t)w * h * 5 / 4, w, h, w, w / 2 };
    return 0;
}

static int g_fail, g_checks;
#define CHECK(c, ...)                                                                \
    do {                                                                             \
        ++g_checks;                                                                  \
        if (!(c)) {                                                                  \
            ++g_fail;                                                                \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                     \
            fprintf(stderr, __VA_ARGS__);                                            \
            fputc('\n', stderr);                                                     \
        } else {                                                                     \
            printf("ok   ");                                                         \
            printf(__VA_ARGS__);                                                     \
            putchar('\n');                                                           \
        }                                                                            \
    } while (0)

/* ---- the platform, faked ----------------------------------------------------------- */

static hal_caps_t g_caps = { .name = "test", .display = 1, .decoder = 1, .max_channels = 4 };
const hal_caps_t *hal_caps(void) { return &g_caps; }
const hal_mem_budget_t *hal_mem_budget(void) { return NULL; }
int  hal_dec_open(int ch, vg_codec_t c, const vg_stream_info_t *si) { (void)ch; (void)c; (void)si; return -1; }
int  hal_dec_send(int ch, const vg_au_t *au) { (void)ch; (void)au; return -1; }
void hal_dec_catch_up(int ch, int on) { (void)ch; (void)on; }
void hal_dec_reset(int ch) { (void)ch; }
void hal_dec_close(int ch) { (void)ch; }
int  hal_display_set_tile(int ch, const vg_rect_t *r) { (void)ch; (void)r; return 0; }
int  hal_display_settling(int ch) { (void)ch; return 0; }
void hal_display_clear_tile(int ch) { (void)ch; }
void hal_display_set_aspect(int ch, unsigned w, unsigned h, vg_aspect_t how) { (void)ch; (void)w; (void)h; (void)how; }
int  hal_cap_start(int in, int ch, hal_cap_cb cb, void *user) { (void)in; (void)ch; (void)cb; (void)user; return -1; }
void hal_cap_stop(int in) { (void)in; }
int  hal_cap_sub_start(int in, hal_cap_cb cb, void *user) { (void)in; (void)cb; (void)user; return -1; }
void hal_cap_sub_stop(int in) { (void)in; }
int  hal_cap_force_idr(int in, int sub) { (void)in; (void)sub; return -1; }
void hal_cap_status(int in, hal_cap_status_t *st) { (void)in; *st = (hal_cap_status_t){ 0 }; }
int  hal_cap_signal(int in) { (void)in; return 0; }

/* The platform's JPEG of input 1 (0-based; the second): 320x180 grey. */
static int g_jpegs, g_jpeg_in = -1;
int hal_cap_jpeg(int in, unsigned char **jpeg, size_t *len, int timeout_ms)
{
    (void)timeout_ms;
    ++g_jpegs;
    g_jpeg_in = in;
    *jpeg = NULL;
    *len = 0;
    if (in != 1) return -1;
    static unsigned char y[320 * 180], c[160 * 90];
    memset(y, 128, sizeof y);
    memset(c, 128, sizeof c);
    jpeg_planes_t pl = { y, c, c, 320, 180, 320, 160 };
    jpeg_buf_t out = { 0 };
    if (jpeg_encode(&pl, 0, 0, 320, 180, 80, &out) < 0) {
        free(out.p);
        return -1;
    }
    *jpeg = out.p;
    *len = out.len;
    return 0;
}

/* The recorder's faces (snapshot_face): none here. */
int hal_det_still(int ch, int obj, int which, hal_pic_t *pic, int box[4])
{
    (void)ch, (void)obj, (void)which, (void)pic, (void)box;
    return -1;
}

int hal_det_face_embed(int ch, int obj, float out[HAL_FACE_EMB], char *why, size_t cap)
{
    (void)ch, (void)obj, (void)out;
    snprintf(why, cap, "none here");
    return -1;
}

/* Channel 1's decoder: g_w x g_h, Y from 16 (left) to 235 (right) in video
 * range, grey, with a red block (Cr 240) in the top left quarter of it.
 * Channel 2 has none. */
static unsigned g_w = 704, g_h = 576;
static int      g_stills;
int hal_display_still(int ch, hal_pic_t *pic, int timeout_ms)
{
    (void)timeout_ms;
    ++g_stills;
    if (ch != 0) return -1;
    unsigned w = g_w, h = g_h;
    unsigned char *y = malloc((size_t)w * h * 3 / 2), *u = y + (size_t)w * h, *v = u + (size_t)(w / 2) * (h / 2);
    for (unsigned r = 0; r < h; ++r)
        for (unsigned x = 0; x < w; ++x) y[(size_t)r * w + x] = (unsigned char)(16 + x * 219 / (w - 1));
    for (unsigned r = 0; r < h / 2; ++r)
        for (unsigned x = 0; x < w / 2; ++x) {
            int red = r < h / 8 && x < w / 8;
            u[(size_t)r * (w / 2) + x] = 128;
            v[(size_t)r * (w / 2) + x] = red ? 240 : 128;
        }
    *pic = (hal_pic_t){ y, u, v, w, h, w, w / 2 };
    return 0;
}

static void write_file(const char *path, const void *p, size_t n)
{
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fwrite(p, 1, n, f);
    fclose(f);
}

int main(int argc, char **argv)
{
    const char *out = argc > 1 ? argv[1] : ".";
    mkdir(out, 0755);
    char path[512], text[1024], rec[512];
    /* The recordings (and so the snapshots) beside the output, on the
     * build's disk: tmpfs is refused, as on a board. */
    snprintf(rec, sizeof rec, "%s/rec/cams", out);
    snprintf(path, sizeof path, "%s/vigil.yaml", out);
    /* Nobody at 127.0.0.1:1: the camera's ONVIF is refused at once. */
    snprintf(text, sizeof text,
             "version: 1\ncameras:\n"
             "  - url: \"rtsp://admin:pw@127.0.0.1:1/main\"\n"
             "    onvif_url: \"http://127.0.0.1:1/onvif/device_service\"\n"
             "  - url: \"rtsp://admin:pw@127.0.0.1:1/other\"\n"
             "    onvif_url: \"http://127.0.0.1:1/onvif/device_service\"\n"
             "  - url: \"rtsp://127.0.0.1:1/off\"\n    enabled: false\n"
             "  - protocol: capture\n    channel: 0\n"
             "  - protocol: capture\n    channel: 1\n"
             "record:\n  path: %s\n  allow_rootfs: true\nsnapshot:\n  quality: 85\n", rec);
    write_file(path, text, strlen(text));
    if (config_init(path) != 0) {
        fprintf(stderr, "config_init %s failed\n", path);
        return 1;
    }

    unsigned char *jpeg;
    size_t len;
    char used[32], err[300];
    int status = 0, before;
    unsigned w, h;

    CHECK(snapshot_take(0, SNAPSHOT_NVR, &jpeg, &len, used, sizeof used, &status, err, sizeof err) == 0 &&
              !strcmp(used, "nvr"), "nvr: the decoder's picture (%s)", used);
    size_t n = len;
    CHECK(snap_jpeg_check(jpeg, &n, &w, &h) == 0 && w == 704 && h == 576, "nvr: a JPEG at the decoder's size (%ux%u)",
          w, h);
    snprintf(path, sizeof path, "%s/nvr.jpg", out);
    write_file(path, jpeg, len);
    free(jpeg);

    /* A recording's 5 MP keyframe with memory for it, short of it (an
     * SSR621Q after a day: the picture took the recorder down), and with
     * next to none: smaller, and the size made said. */
    static const struct { int kib; unsigned shrink, w, h; } mem[] = {
        { 34000, 1, 1280, 960 }, { 15000, 2, 1280, 960 }, { 13500, 4, 648, 486 }, { 9000, 4, 648, 486 },
        { 4300, 4, 648, 486 },
    };
    snprintf(path, sizeof path, "%s/proc", out);
    mkdir(path, 0755);
    snprintf(path, sizeof path, "%s/proc/meminfo", out);
    g_side = g_caps.dec_still = 1;
    for (size_t i = 0; i < sizeof mem / sizeof mem[0]; ++i) {
        snprintf(text, sizeof text, "MemTotal: 82740 kB\nMemFree: 900 kB\nMemAvailable: %d kB\n", mem[i].kib);
        write_file(path, text, strlen(text));
        sys_set_root(out);
        vg_stream_info_t si = { .width = 2592, .height = 1944 };
        vg_au_t key = { VG_CODEC_H265, (const uint8_t *)"k", 1, 0, 1, 0 };
        unsigned ow = 1280, oh = 960;
        int small = -1;
        g_shrink = 0;
        jpeg = NULL;
        int rc = snapshot_key_crop(VG_CODEC_H265, &si, &key, 0, 0, 1, 1, &ow, &oh, 80, &jpeg, &len, &small, err,
                                   sizeof err);
        sys_set_root("");
        n = len;
        CHECK(rc == 0 && g_shrink == mem[i].shrink && snap_jpeg_check(jpeg, &n, &w, &h) == 0 && w == mem[i].w &&
                  h == mem[i].h && ow == w && oh == h && small == (mem[i].shrink > 1),
              "%d KiB left: a 2592x1944 keyframe decoded at 1/%u, a %ux%u JPEG", mem[i].kib, g_shrink, w, h);
        free(jpeg);
    }
    g_side = g_caps.dec_still = 0;

    /* At a size (majestic's image.jpg): scaled down, never up. */
    static const struct { unsigned w, h, ew, eh; const char *what; } sz[] = {
        { 352, 288, 352, 288, "the size asked" },
        { 320, 0, 320, 260, "width alone: the picture's shape (704x576), even" },
        { 0, 144, 176, 144, "height alone" },
        { 1920, 1080, 704, 396, "larger than the picture: that shape, as large as fits" },
        { 8, 8, 16, 16, "below 16x16: 16x16" },
        { 16, 0, 18, 16, "width 16 alone: still the picture's shape, 16 its short side" },
        { 8, 0, 18, 16, "width 8 alone: the picture's shape, not rounded off" },
        { 0, 0, 704, 576, "width=0 (given): as it is, encoded here" },
    };
    for (size_t i = 0; i < sizeof sz / sizeof sz[0]; ++i) {
        snapshot_size_t want = { sz[i].w, sz[i].h, 60, 1 };
        unsigned ow = 0, oh = 0;
        int ok = snapshot_take_sized(0, SNAPSHOT_NVR, &want, &jpeg, &len, &ow, &oh, used, sizeof used, &status, err,
                                     sizeof err) == 0;
        n = len;
        CHECK(ok && snap_jpeg_check(jpeg, &n, &w, &h) == 0 && w == sz[i].ew && h == sz[i].eh && ow == w && oh == h,
              "sized %ux%u: %s (%ux%u, said %ux%u)", sz[i].w, sz[i].h, sz[i].what, ok ? w : 0, ok ? h : 0, ow, oh);
        if (ok && i == 0) {
            snprintf(path, sizeof path, "%s/nvr_352.jpg", out);
            write_file(path, jpeg, len);
        }
        if (ok) free(jpeg);
    }
    before = g_stills;
    snapshot_size_t s320 = { 320, 0, 0, 1 };
    CHECK(snapshot_take_sized(0, SNAPSHOT_AUTO, &s320, &jpeg, &len, NULL, NULL, used, sizeof used, &status, err,
                              sizeof err) == 0 && !strcmp(used, "nvr") && g_stills == before + 1,
          "sized auto: the decoder's picture first, the camera not asked (%s)", used);
    if (!strcmp(used, "nvr")) free(jpeg);

    before = g_stills;
    CHECK(snapshot_take(0, SNAPSHOT_AUTO, &jpeg, &len, used, sizeof used, &status, err, sizeof err) == 0 &&
              !strcmp(used, "nvr") && g_stills == before + 1,
          "auto: the camera has no snapshot (refused), the decoder's then (%s)", used);
    free(jpeg);
    CHECK(snapshot_take(0, SNAPSHOT_CAMERA, &jpeg, &len, used, sizeof used, &status, err, sizeof err) < 0 &&
              status >= 502 && strstr(err, "the camera"),
          "camera: none, said (%d %s)", status, err);
    CHECK(snapshot_take(1, SNAPSHOT_NVR, &jpeg, &len, used, sizeof used, &status, err, sizeof err) < 0 &&
              status == 503 && strstr(err, "not being decoded"),
          "nvr of a channel with no decoder: 503 (%s)", err);
    CHECK(snapshot_take(1, SNAPSHOT_AUTO, &jpeg, &len, used, sizeof used, &status, err, sizeof err) < 0 &&
              status == 503 && strstr(err, "the camera") && strstr(err, "not being decoded"),
          "auto, neither: both reasons (%s)", err);
    CHECK(snapshot_take(2, SNAPSHOT_AUTO, &jpeg, &len, used, sizeof used, &status, err, sizeof err) < 0 &&
              status == 404, "a disabled camera: 404");
    CHECK(snapshot_take(7, SNAPSHOT_AUTO, &jpeg, &len, used, sizeof used, &status, err, sizeof err) < 0 &&
              status == 404, "no camera: 404");

    /* Local inputs: the platform's own JPEG of the input, at its size. */
    before = g_stills;
    CHECK(snapshot_take(4, SNAPSHOT_AUTO, &jpeg, &len, used, sizeof used, &status, err, sizeof err) == 0 &&
              !strcmp(used, "input") && g_jpeg_in == 1 && g_stills == before,
          "a local input, auto: the platform's JPEG of input 2 (%s), no tile read", used);
    n = len;
    CHECK(snap_jpeg_check(jpeg, &n, &w, &h) == 0 && w == 320 && h == 180, "... a JPEG of the input's picture (%ux%u)",
          w, h);
    free(jpeg);
    CHECK(snapshot_take(4, SNAPSHOT_CAMERA, &jpeg, &len, used, sizeof used, &status, err, sizeof err) == 0 &&
              !strcmp(used, "input"), "a local input, camera: the input's picture (%s)", used);
    free(jpeg);
    before = g_stills;
    int jpegs = g_jpegs;
    CHECK(snapshot_take(3, SNAPSHOT_AUTO, &jpeg, &len, used, sizeof used, &status, err, sizeof err) < 0 &&
              status == 503 && g_jpeg_in == 0 && g_jpegs == jpegs + 1 && g_stills == before + 1 &&
              strstr(err, "local input 1") && strstr(err, "not being decoded"),
          "a local input without a picture: its tile tried next, 503 with both reasons (%s)", err);
    jpegs = g_jpegs;
    CHECK(snapshot_take(3, SNAPSHOT_CAMERA, &jpeg, &len, used, sizeof used, &status, err, sizeof err) < 0 &&
              status == 503 && g_jpegs == jpegs + 1, "camera: the input's picture only (%d %s)", status, err);
    jpegs = g_jpegs;
    before = g_stills;
    CHECK(snapshot_take(3, SNAPSHOT_NVR, &jpeg, &len, used, sizeof used, &status, err, sizeof err) < 0 &&
              g_jpegs == jpegs && g_stills == before + 1, "nvr: the tile's picture only (%s)", err);

    char name[SNAP_NAME_MAX];
    CHECK(snapshot_save(0, SNAPSHOT_NVR, "manual", name, sizeof name, used, sizeof used, &status, err, sizeof err) ==
              0, "kept: %s", name);
    snprintf(path, sizeof path, "%s/rec/snapshots/%s", out, name);
    CHECK(access(path, R_OK) == 0, "in the directory next to the recordings: %s", path);

    /* The encoder's cost at the size a full-screen main stream decodes to. */
    g_w = 1920;
    g_h = 1080;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int ok = snapshot_take(0, SNAPSHOT_NVR, &jpeg, &len, used, sizeof used, &status, err, sizeof err) == 0;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    CHECK(ok, "1920x1080: %zu KiB in %ld ms (fake picture and encode, this host)", len >> 10,
          (long)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000));
    if (ok) {
        snprintf(path, sizeof path, "%s/full.jpg", out);
        write_file(path, jpeg, len);
        free(jpeg);
    }
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
