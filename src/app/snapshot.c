/* SPDX-License-Identifier: GPL-3.0-or-later */
/* snapshot.c — still pictures of the cameras (snapshot.h). */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "ai_img.h"
#include "face_emb.h"
#include "cam_events.h"
#include "channel.h"
#include "config.h"
#include "events.h"
#include "hal_capture.h"
#include "hal.h"
#include "hal_decoder.h"
#include "hal_detect.h"
#include "hal_display.h"
#include "hw_jpeg.h"
#include "jpeg_enc.h"
#include "log.h"
#include "dahua_proto.h"
#include "ev_ram.h"
#include "hik_proto.h"
#include "snap_cam.h"
#include "nas_up.h"
#include "snap_store.h"
#include "snap_where.h"
#include "plate.h"
#include "snapshot.h"
#include "stream_tap.h"
#include "sys_curl.h"
#include "rec_sched.h"
#include "rec_store.h"
#include "rec_thumb.h"
#include "pic_room.h"
#include "sys_stat.h"
#include "vg_thread.h"
#include "vg_wait.h"

/* A detection's picture for the images share (event 4): at most this
 * size; a keyframe looked for from the detection on, once recorded. */
#define AI_SHOT_W 640
#define AI_SHOT_H 360
#define AI_SHOT_Q 60                    /* tens of KiB, as the cameras' own (640x360): snapshot.quality made 400 KB at 720p */
#define AI_SHOT_WITHIN_S 8              /* a keyframe looked for from the detection on */
#define AI_SHOT_WAIT_MS 4000            /* ... once recorded: the writer's last seconds */

#define CAMERA_MS    8000           /* the camera's whole answer */
#define STILL_MS     1000           /* a decoder's next picture (1 fps is the slowest camera) */
#define JOBS         16
#define RAM_JOBS     6              /* of them for pictures kept in memory: the rest stay for those asked for */
#define RAM_LATE_MS  5000           /* such a picture so long after its event shows something else */
#define RESULTS      16
#define AUTH_RETRY   60             /* s before a camera that refused the password is asked again */

int snapshot_src(const char *s)
{
    if (!s || !*s || !strcmp(s, "auto")) return SNAPSHOT_AUTO;
    if (!strcmp(s, "camera")) return SNAPSHOT_CAMERA;
    if (!strcmp(s, "nvr")) return SNAPSHOT_NVR;
    return -1;
}

static long long mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static vigil_config_t *cfg_get(void)
{
    vigil_config_t *c = malloc(sizeof *c);
    if (c) config_get(c);
    return c;
}

/* ---- from the camera ------------------------------------------------------------- */

/* One request at a time to each camera: a camera's web server or NETIP
 * stack is small, and an alarm burst and an API client together should
 * not knock it over. */
static pthread_mutex_t g_cam_lock[CHANNEL_MAX] = { [0 ... CHANNEL_MAX - 1] = PTHREAD_MUTEX_INITIALIZER };

/* What ONVIF said, per channel, for the camera it was asked of. */
static pthread_mutex_t g_onvif_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    char   key[1100];               /* cam_key: the camera and its login */
    char   uri[512];
    time_t fail_until;              /* not asked again before then */
} g_onvif[CHANNEL_MAX];

/* A camera found to have no snapshot of its own: "auto" goes straight to
 * the decoder's picture for SNAPSHOT_ONVIF_RETRY s (a NETIP camera that
 * never answers OPSNAP would otherwise cost every request CAMERA_MS). */
static struct {
    char   key[sizeof g_onvif[0].key + 256];
    time_t until;
} g_nocam[CHANNEL_MAX];

/* Which camera, logged in how: a change asks it again. In memory only. */
static void cam_key(const config_camera_t *cam, char *out, size_t cap)
{
    char where[512], onvif[160], snap[256];
    cam_addr_str(&cam->addr, where, sizeof where);
    cam_addr_onvif_url(&cam->addr, onvif, sizeof onvif);
    cam_addr_snapshot_url(&cam->addr, snap, sizeof snap);
    snprintf(out, cap, "%s|%s|%s|%s|%s", where, cam->addr.user, cam->addr.password, onvif, snap);
}

static int self_onvif_port(const vigil_config_t *c) { return c->onvif_server.enabled ? c->onvif_server.port : 0; }

static snap_rc_t by_onvif(const vigil_config_t *c, int ch, const char *user, const char *pass, snap_jpeg_t *j,
                          char *err, size_t cap)
{
    const config_camera_t *cam = &c->cameras[ch];
    char key[sizeof g_onvif[0].key], uri[sizeof g_onvif[0].uri] = "";
    cam_key(cam, key, sizeof key);
    time_t now = time(NULL);
    pthread_mutex_lock(&g_onvif_lock);
    int known = !strcmp(g_onvif[ch].key, key);
    if (known) snprintf(uri, sizeof uri, "%s", g_onvif[ch].uri);
    time_t until = known ? g_onvif[ch].fail_until : 0;
    pthread_mutex_unlock(&g_onvif_lock);
    if (!uri[0] && until > now) {
        snprintf(err, cap, "no ONVIF snapshot (asked again in %ld s)", (long)(until - now));
        return SNAP_EUNSUPPORTED;
    }
    for (int pass_n = 0; pass_n < 2; ++pass_n) {
        if (!uri[0]) {
            snap_rc_t rc = snap_onvif_uri(&cam->addr, self_onvif_port(c), NULL, uri, sizeof uri, err, cap);
            pthread_mutex_lock(&g_onvif_lock);
            snprintf(g_onvif[ch].key, sizeof g_onvif[ch].key, "%s", key);
            snprintf(g_onvif[ch].uri, sizeof g_onvif[ch].uri, "%s", rc == SNAP_OK ? uri : "");
            g_onvif[ch].fail_until = rc == SNAP_OK ? 0 : now + (rc == SNAP_EAUTH ? AUTH_RETRY : SNAPSHOT_ONVIF_RETRY);
            pthread_mutex_unlock(&g_onvif_lock);
            if (rc != SNAP_OK) return rc;
            vg_log("CAM%d: ONVIF snapshot at %.*s", ch + 1, (int)strcspn(uri, "?"), uri);
            pass_n = 1;                 /* a fresh address: no second try */
        }
        snap_rc_t rc = snap_http_get(uri, user, pass, CAMERA_MS, NULL, j, err, cap);
        if (rc == SNAP_OK || rc == SNAP_EAUTH) return rc;
        /* The address it gave may be stale (the camera's settings changed):
         * ask again once. */
        uri[0] = 0;
        pthread_mutex_lock(&g_onvif_lock);
        g_onvif[ch].uri[0] = 0;
        pthread_mutex_unlock(&g_onvif_lock);
    }
    return SNAP_EFAIL;
}

/* The camera's own JPEG. */
static snap_rc_t by_camera(const vigil_config_t *c, int ch, snap_jpeg_t *j, char *used, size_t ucap, char *err,
                           size_t cap)
{
    const config_camera_t *cam = &c->cameras[ch];
    char user[CAM_USER_MAX], pass[CAM_PASS_MAX], host[128], snap[256];
    if (cam_addr_login(&cam->addr, NULL, host, sizeof host, user, sizeof user, pass, sizeof pass) < 0) {
        snprintf(err, cap, "a local input has no camera of its own to ask");
        return SNAP_EUNSUPPORTED;
    }
    snap_rc_t rc;
    pthread_mutex_lock(&g_cam_lock[ch]);
    cam_addr_snapshot_url(&cam->addr, snap, sizeof snap);
    if (snap[0]) {
        snprintf(used, ucap, "camera/url");
        rc = snap_http_get(snap, user, pass, CAMERA_MS, NULL, j, err, cap);
    } else if (cam_is(&cam->addr, "hikvision")) {
        /* ISAPI's picture of the channel's main stream: the camera's own
         * JPEG at its full size. */
        snprintf(used, ucap, "camera/hikvision");
        hik_snapshot_url(host, cam->addr.snapshot_port, cam->addr.channel, 0, snap, sizeof snap);
        rc = snap_http_get(snap, user, pass, CAMERA_MS, NULL, j, err, cap);
    } else if (cam_is(&cam->addr, "netip")) {
        snprintf(used, ucap, "camera/netip");
        rc = snap_netip(&cam->addr, CAMERA_MS, NULL, j, err, cap);
    } else if (cam_is(&cam->addr, "dahua")) {
        /* Dahua's own HTTP picture: it may have no ONVIF. */
        snprintf(used, ucap, "camera/dahua");
        dh_snapshot_url(host, cam->addr.snapshot_port, cam->addr.channel, snap, sizeof snap);
        rc = snap_http_get(snap, user, pass, CAMERA_MS, NULL, j, err, cap);
    } else if (!cam_by_onvif(&cam->addr)) {
        snprintf(err, cap, "no snapshot over this camera's protocol");
        rc = SNAP_EUNSUPPORTED;
    } else {
        snprintf(used, ucap, "camera/onvif");
        rc = by_onvif(c, ch, user, pass, j, err, cap);
    }
    pthread_mutex_unlock(&g_cam_lock[ch]);
    memset(pass, 0, sizeof pass);
    return rc;
}

/* ---- from the recorder ----------------------------------------------------------- */

/* The decoder's picture is video range (BT.601, Y 16..235); JFIF is full. */
static unsigned char g_lut_y[256], g_lut_c[256];
static pthread_once_t g_lut_once = PTHREAD_ONCE_INIT;

static void lut_init(void)
{
    for (int i = 0; i < 256; ++i) {
        int y = (i - 16) * 255 / 219, u = (i - 128) * 255 / 224 + 128;
        g_lut_y[i] = (unsigned char)(y < 0 ? 0 : y > 255 ? 255 : y);
        g_lut_c[i] = (unsigned char)(u < 0 ? 0 : u > 255 ? 255 : u);
    }
}

/* The size to make of a w x h picture: what `sz` asks, never larger than
 * the picture (scaled down only: the decoder's picture is all there is),
 * one side alone keeping its shape; even, at least 16x16. */
static void fit_size(unsigned w, unsigned h, const snapshot_size_t *sz, unsigned *ow, unsigned *oh)
{
    unsigned tw = sz ? sz->w : 0, th = sz ? sz->h : 0;
    if (!tw && !th) {
        *ow = w;
        *oh = h;
        return;
    }
    if ((!tw && th < 16) || (!th && tw < 16)) {     /* one side, below 16: the picture's shape, 16 its short side */
        if (w <= h) {
            tw = 16;
            th = (unsigned)((unsigned long long)h * 16 / w);
        } else {
            th = 16;
            tw = (unsigned)((unsigned long long)w * 16 / h);
        }
    }
    if (!tw) tw = (unsigned)((unsigned long long)w * th / h);
    if (!th) th = (unsigned)((unsigned long long)h * tw / w);
    if (tw > w || th > h) {                     /* too large: the largest of that shape that fits */
        if ((unsigned long long)tw * h > (unsigned long long)th * w) {
            th = (unsigned)((unsigned long long)th * w / tw);
            tw = w;
        } else {
            tw = (unsigned)((unsigned long long)tw * h / th);
            th = h;
        }
    }
    if (tw < 16 || th < 16) {                   /* below 16: the smallest of that shape, 16 its short side */
        if (tw <= th) {
            th = (unsigned)((unsigned long long)th * 16 / (tw ? tw : 1));
            tw = 16;
        } else {
            tw = (unsigned)((unsigned long long)tw * 16 / (th ? th : 1));
            th = 16;
        }
        if (tw > w) tw = w;
        if (th > h) th = h;
    }
    *ow = tw & ~1u;
    *oh = th & ~1u;
}

/* One plane scaled down by averaging the source pixels each output
 * pixel covers (no aliasing at any ratio), through `lut`. */
static void plane_down(const unsigned char *src, unsigned sw, unsigned sh, unsigned ss, unsigned char *dst,
                       unsigned dw, unsigned dh, unsigned ds, const unsigned char *lut)
{
    for (unsigned y = 0; y < dh; ++y) {
        unsigned y0 = (unsigned)((unsigned long long)y * sh / dh), y1 = (unsigned)((unsigned long long)(y + 1) * sh / dh);
        if (y1 <= y0) y1 = y0 + 1;
        for (unsigned x = 0; x < dw; ++x) {
            unsigned x0 = (unsigned)((unsigned long long)x * sw / dw), x1 = (unsigned)((unsigned long long)(x + 1) * sw / dw);
            if (x1 <= x0) x1 = x0 + 1;
            unsigned sum = 0;
            for (unsigned yy = y0; yy < y1; ++yy) {
                const unsigned char *r = src + (size_t)yy * ss;
                for (unsigned xx = x0; xx < x1; ++xx) sum += r[xx];
            }
            dst[(size_t)y * ds + x] = lut[sum / ((y1 - y0) * (x1 - x0))];
        }
    }
}

/* JPEG of `pl` at `quality`: the platform's encoder where it has one,
 * else (or where it refuses this one) ours. */
static long encode(const jpeg_planes_t *pl, int quality, jpeg_buf_t *out, int *hw)
{
    *hw = 0;
    if (hw_jpeg_available()) {
        unsigned char *p = NULL;
        size_t n = 0;
        int rc = hw_jpeg_try(pl, quality, &p, &n);
        if (rc == 0) {
            *hw = 1;
            out->p = p;
            out->len = out->cap = n;
            return (long)n;
        }
    }
    return jpeg_encode(pl, 0, 0, pl->w, pl->h, quality, out);
}

/* `pic` (the decoder's, video range; freed here) scaled and encoded:
 * 0 with *jpeg, *len and the size made in *ow, *oh. `what` says where the
 * picture came from, for the log. */
static int pic_encode(const vigil_config_t *c, int ch, hal_pic_t *pic, const snapshot_size_t *sz, const char *what,
                      unsigned char **jpeg, size_t *len, unsigned *ow, unsigned *oh, char *err, size_t cap)
{
    pthread_once(&g_lut_once, lut_init);
    long long t0 = mono_ms();
    unsigned w, h;
    fit_size(pic->w, pic->h, sz, &w, &h);
    unsigned char *buf = NULL;
    jpeg_planes_t pl;
    if (w == pic->w && h == pic->h) {
        /* as it is: video range -> full range in place, no second frame
         * (a 4K picture is 12 MiB) */
        for (unsigned r = 0; r < h; ++r)
            for (unsigned x = 0; x < w; ++x) pic->y[(size_t)r * pic->ys + x] = g_lut_y[pic->y[(size_t)r * pic->ys + x]];
        for (unsigned r = 0; r < h / 2; ++r)
            for (unsigned x = 0; x < w / 2; ++x) {
                pic->u[(size_t)r * pic->cs + x] = g_lut_c[pic->u[(size_t)r * pic->cs + x]];
                pic->v[(size_t)r * pic->cs + x] = g_lut_c[pic->v[(size_t)r * pic->cs + x]];
            }
        pl = (jpeg_planes_t){ pic->y, pic->u, pic->v, w, h, pic->ys, pic->cs };
    } else {
        buf = malloc((size_t)w * h * 3 / 2);
        if (!buf) {
            free(pic->y);
            snprintf(err, cap, "out of memory");
            return -1;
        }
        /* scaled into video range -> full range at once */
        unsigned char *y = buf, *u = buf + (size_t)w * h, *v = u + (size_t)(w / 2) * (h / 2);
        plane_down(pic->y, pic->w, pic->h, pic->ys, y, w, h, w, g_lut_y);
        plane_down(pic->u, pic->w / 2, pic->h / 2, pic->cs, u, w / 2, h / 2, w / 2, g_lut_c);
        plane_down(pic->v, pic->w / 2, pic->h / 2, pic->cs, v, w / 2, h / 2, w / 2, g_lut_c);
        free(pic->y);
        pic->y = NULL;
        pl = (jpeg_planes_t){ y, u, v, w, h, w, w / 2 };
    }
    unsigned pw = pic->w, ph = pic->h;
    int q = sz && sz->quality ? sz->quality : c->snapshot.quality;
    jpeg_buf_t out = { 0 };
    int hw = 0;
    long n = encode(&pl, q, &out, &hw);
    long long ms = mono_ms() - t0;
    free(buf);
    free(pic->y);
    if (n < 0) {
        free(out.p);
        snprintf(err, cap, "out of memory");
        return -1;
    }
    char of[32] = "";
    if (w != pw || h != ph) snprintf(of, sizeof of, " (of %ux%u)", pw, ph);
    vg_log("CAM%d: snapshot %ux%u%s from %s, encoded %s in %lld ms (%ld KB, quality %d)", ch + 1, w, h, of, what,
           hw ? "by the platform" : "here", ms, n >> 10, q);
    *jpeg = out.p;
    *len = out.len;
    if (ow) *ow = w;
    if (oh) *oh = h;
    return 0;
}

/* ---- the recorder's faces (recdet.h) ------------------------------------------------
 *
 * A face the recorder found, kept as a camera's AI pictures are (ai_img.h):
 * the frame the detector looked at and the crop the face network was
 * given, encoded here because they are pixels, which the core never holds. */

/* `pic` (video range; freed here) as a JPEG at `q`: 0 with *jpeg, *len. */
static int still_jpeg(hal_pic_t *pic, int q, unsigned char **jpeg, size_t *len)
{
    pthread_once(&g_lut_once, lut_init);
    for (unsigned r = 0; r < pic->h; ++r)
        for (unsigned x = 0; x < pic->w; ++x) pic->y[(size_t)r * pic->ys + x] = g_lut_y[pic->y[(size_t)r * pic->ys + x]];
    for (unsigned r = 0; r < pic->h / 2; ++r)
        for (unsigned x = 0; x < pic->w / 2; ++x) {
            pic->u[(size_t)r * pic->cs + x] = g_lut_c[pic->u[(size_t)r * pic->cs + x]];
            pic->v[(size_t)r * pic->cs + x] = g_lut_c[pic->v[(size_t)r * pic->cs + x]];
        }
    jpeg_planes_t pl = { pic->y, pic->u, pic->v, pic->w, pic->h, pic->ys, pic->cs };
    jpeg_buf_t out = { 0 };
    int hw;
    long n = encode(&pl, q, &out, &hw);
    free(pic->y);
    pic->y = NULL;
    if (n < 0) {
        free(out.p);
        return -1;
    }
    *jpeg = out.p;
    *len = out.len;
    return 0;
}

void snapshot_face(int ch, const hal_det_result_t *r, int obj)
{
    if (!r || obj < 0 || obj >= r->n) return;
    const hal_det_obj_t *o = &r->obj[obj];
    vigil_config_t *c = cfg_get();
    int q = c && c->snapshot.quality > 0 ? c->snapshot.quality : 80;
    free(c);
    ai_shot_t shot;
    memset(&shot, 0, sizeof shot);
    shot.meta.kind = AI_KIND_FACE;
    snprintf(shot.meta.detect, sizeof shot.meta.detect, "recorder");
    shot.meta.color = shot.meta.plate_type = shot.meta.enter = -1;
    shot.meta.conf = o->score;
    unsigned char *full = NULL, *target = NULL;
    size_t full_len = 0, target_len = 0;
    hal_pic_t pic;
    int box[4];
    if (hal_det_still(ch, obj, HAL_DET_STILL_FRAME, &pic, box) == 0) {
        unsigned w = pic.w, h = pic.h;
        if (still_jpeg(&pic, q, &full, &full_len) == 0) {
            shot.full = full;
            shot.full_len = full_len;
            shot.full_w = (int)w;
            shot.full_h = (int)h;
            shot.meta.box = (ai_box_t){ box[0], box[1], box[2], box[3] };
        }
    }
    if (hal_det_still(ch, obj, HAL_DET_STILL_CROP, &pic, NULL) == 0) {
        unsigned w = pic.w, h = pic.h;
        if (still_jpeg(&pic, q, &target, &target_len) == 0) {
            shot.target = target;
            shot.target_len = target_len;
            shot.target_w = (int)w;
            shot.target_h = (int)h;
        }
    }
    if (shot.full || shot.target) ai_img_keep(ch, &shot);
    free(full);
    free(target);
    /* its likeness, for Face search (face_emb.h), where the platform has a
     * recognizer: kept beside the pictures, found by camera and time */
    float f[HAL_FACE_EMB];
    int8_t v[FACE_EMB_DIM];
    char why[96];
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    if (hal_det_face_embed(ch, obj, f, why, sizeof why) == 0 && face_emb_quant(f, HAL_FACE_EMB, v) == 0)
        face_emb_add(ch + 1, (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000, v);
}

/* The tile's decoder's picture (the sub-stream in a grid, where it decodes
 * one). `live`: for a live picture, not a decoder lent to playback (a
 * user may have live but not playback). */
static int by_nvr(const vigil_config_t *c, int ch, int live, const snapshot_size_t *sz, unsigned char **jpeg,
                  size_t *len, unsigned *ow, unsigned *oh, char *err, size_t cap)
{
    if (live && channels_lent(ch)) {
        snprintf(err, cap, "no picture: the channel's decoder is playing a recording");
        return -1;
    }
    hal_pic_t pic;
    if (hal_display_still(ch, &pic, STILL_MS) < 0) {
        snprintf(err, cap, "no picture: the channel is not being decoded (not on the screen, or no decoder free)");
        return -1;
    }
    /* lent while the picture was taken: it may be the recording's */
    if (live && channels_lent(ch)) {
        free(pic.y);
        snprintf(err, cap, "no picture: the channel's decoder is playing a recording");
        return -1;
    }
    return pic_encode(c, ch, &pic, sz, "the tile's decoder", jpeg, len, ow, oh, err, cap);
}

/* ---- the main stream's keyframe, decoded on the side ------------------------------
 *
 * XM's cameras (and others) give their sub-stream's size as their own
 * snapshot, and the tile decodes the sub-stream in a grid: the picture at
 * the camera's full size is the main stream's. Its next keyframe (or the
 * one the session keeps, gop_cache.h) through a tap, decoded once by the
 * platform on a decoder of its own (hal_dec_still). */

#define MAIN_KEY_MS  5000           /* the camera's next keyframe, its GOP being two seconds or so */
#define MAIN_DEC_MS  2000
#define MAIN_INFLIGHT 2             /* main-stream pictures being made at once */

typedef struct {
    pthread_mutex_t  lock;
    pthread_cond_t   cv;
    int              done;
    unsigned char   *data;
    vg_au_t          au;
    vg_stream_info_t si;
    vg_codec_t       codec;
} key_wait_t;

static void key_cb(void *user, const vg_au_t *au, const vg_stream_info_t *si, vg_codec_t codec)
{
    key_wait_t *k = user;
    if (!au->key) return;
    pthread_mutex_lock(&k->lock);
    if (!k->done) {
        k->data = malloc(au->len);
        if (k->data) {
            memcpy(k->data, au->data, au->len);
            k->au = *au;
            k->au.data = k->data;
            k->au.blk = NULL;           /* its own copy: not the session's block */
            k->si = *si;
            k->codec = codec;
        }
        k->done = 1;
        pthread_cond_signal(&k->cv);
    }
    pthread_mutex_unlock(&k->lock);
}

/* One decoder on the side at a time, and one picture of a camera's full
 * size in memory: held from before it is decoded until its pixels are
 * freed. A 4K one is 12 MiB and, encoded here, 15 with its JPEG: a board
 * with 80 MiB for everything had room for one, not for a camera's and a
 * recording's together. */
static pthread_mutex_t g_main_lock = PTHREAD_MUTEX_INITIALIZER;

/* `key` decoded on the side at its own size, or smaller where the memory
 * left has no room for that (pic_room.h, `more` as its). *fixed (may be
 * NULL): how many times smaller each way it is to be, no picture where there
 * is no room for it; 0: as the memory allows, set to what that was.
 * g_main_lock held; 0, or -1 with `why`. */
static int side_pic(vg_codec_t codec, const vg_stream_info_t *si, const vg_au_t *key, const long long more[3],
                    unsigned *fixed, hal_pic_t *pic, char *why, size_t cap)
{
    unsigned w = si->width, h = si->height;
    sys_mem_t mem;
    long long avail = sys_mem_read(&mem) == 0 ? (long long)mem.avail : -1;
    unsigned by = pic_room(w, h, more, avail), want = fixed ? *fixed : 0;
    if (!by || (want && by > want)) {
        snprintf(why, cap, "%lld MB of memory left: no room for a %ux%u picture", avail >> 20, w, h);
        return -1;
    }
    if (want) by = want;
    else if (fixed) *fixed = by;
    int rc = hal_dec_still(codec, si, key, by, MAIN_DEC_MS, pic, why, cap);
    /* its decoder given back: a tile that could not get one tries again
     * now, not after its retry time */
    channels_decoder_freed();
    /* a search takes hundreds of pictures: said once a minute */
    static long long said;
    if (rc == 0 && by > 1 && (!said || mono_ms() - said > 60000)) {
        said = mono_ms();
        vg_log("snapshot: %lld MB of memory left: a %ux%u picture made at %ux%u", avail >> 20, w, h, pic->w, pic->h);
    }
    return rc;
}

static int by_main(const vigil_config_t *c, int ch, const snapshot_size_t *sz, unsigned char **jpeg, size_t *len,
                   unsigned *ow, unsigned *oh, char *err, size_t cap)
{
    if (!hal_caps()->dec_still) {
        snprintf(err, cap, "this platform decodes no picture on the side");
        return -1;
    }
    /* each one in flight holds a keyframe's copy (and waits for the one
     * decoder): a few at once, the rest take the tile's picture or the
     * camera's (every caller: API, web, events, NETIP) */
    static atomic_int inflight;
    if (atomic_fetch_add(&inflight, 1) >= MAIN_INFLIGHT) {
        atomic_fetch_sub(&inflight, 1);
        snprintf(err, cap, "the main stream's picture: busy with others");
        return -1;
    }
    key_wait_t k = { .lock = PTHREAD_MUTEX_INITIALIZER };
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&k.cv, &ca);
    pthread_condattr_destroy(&ca);
    int rc = -1;
    stream_tap_t *t = stream_tap_open(ch, 0, key_cb, &k);
    if (!t) {
        snprintf(err, cap, "the main stream is not connected");
    } else {
        struct timespec until;
        clock_gettime(CLOCK_MONOTONIC, &until);
        until.tv_sec += MAIN_KEY_MS / 1000;
        pthread_mutex_lock(&k.lock);
        while (!k.done && pthread_cond_timedwait(&k.cv, &k.lock, &until) == 0) {}
        pthread_mutex_unlock(&k.lock);
        stream_tap_close(t);                /* no callback after this */
        if (!k.done || !k.data) {
            snprintf(err, cap, k.done ? "out of memory" : "no keyframe from the main stream in %d s", MAIN_KEY_MS / 1000);
        } else {
            /* one picture on the side at a time (a decoder, a whole
             * picture's memory), not the keyframe's wait above */
            hal_pic_t pic;
            char why[160];
            /* what pic_encode scales it into, where it does */
            long long more[3] = { 0 };
            for (unsigned i = 0; i < 3; ++i) {
                unsigned w = k.si.width >> i, h = k.si.height >> i, sw = w, sh = h;
                if (w && h) fit_size(w, h, sz, &sw, &sh);
                if (sw != w || sh != h) more[i] = (long long)sw * sh * 3 / 2;
            }
            pthread_mutex_lock(&g_main_lock);
            if (side_pic(k.codec, &k.si, &k.au, more, NULL, &pic, why, sizeof why) < 0)
                snprintf(err, cap, "the main stream's picture: %s", why);
            else
                rc = pic_encode(c, ch, &pic, sz, "the main stream", jpeg, len, ow, oh, err, cap);
            pthread_mutex_unlock(&g_main_lock);
        }
    }
    free(k.data);
    pthread_cond_destroy(&k.cv);
    pthread_mutex_destroy(&k.lock);
    atomic_fetch_sub(&inflight, 1);
    return rc;
}

/* ---- a recording's picture, a part of it (the Day summary's tiles) ---------------------- */

static int key_pic(vg_codec_t codec, const vg_stream_info_t *si, const vg_au_t *key, const long long more[3],
                   unsigned *shrink, hal_pic_t *pic, char *err, size_t cap)
{
    if (!hal_caps()->dec_still) {
        snprintf(err, cap, "this platform decodes no picture on the side");
        return -1;
    }
    char why[160];
    /* the one decoder on the side, as the main stream's snapshots take it */
    pthread_mutex_lock(&g_main_lock);
    if (side_pic(codec, si, key, more, shrink, pic, why, sizeof why) < 0) {
        pthread_mutex_unlock(&g_main_lock);
        snprintf(err, cap, "%s", why);
        return -1;
    }
    return 0;                           /* locked until snapshot_key_pic_done */
}

int snapshot_key_pic(vg_codec_t codec, const vg_stream_info_t *si, const vg_au_t *key, unsigned *shrink,
                     hal_pic_t *pic, char *err, size_t cap)
{
    return key_pic(codec, si, key, NULL, shrink, pic, err, cap);
}

void snapshot_key_pic_done(hal_pic_t *pic)
{
    free(pic->y);
    pic->y = NULL;
    pthread_mutex_unlock(&g_main_lock);
}

int snapshot_key_crop(vg_codec_t codec, const vg_stream_info_t *si, const vg_au_t *key, float cx, float cy, float cw,
                      float ch, unsigned *ow, unsigned *oh, int quality, unsigned char **jpeg, size_t *len, int *shrunk,
                      char *err, size_t cap)
{
    unsigned w = *ow, h = *oh;
    *jpeg = NULL;
    *len = 0;
    pthread_once(&g_lut_once, lut_init);
    hal_pic_t pic;
    /* the part is a second picture while the whole one is still here */
    long long more[3];
    for (unsigned i = 0; i < 3; ++i) {
        unsigned pw = (unsigned)(cw * (si->width >> i)) + 2, ph = (unsigned)(ch * (si->height >> i)) + 2;
        more[i] = (long long)(w < pw ? w : pw) * (h < ph ? h : ph) * 3 / 2;
    }
    unsigned by = 0;
    if (key_pic(codec, si, key, more, &by, &pic, err, cap) < 0) return -1;
    if (shrunk) *shrunk = by > 1;
    /* the part, on even pixels (4:2:0), at least the size made: never
     * scaled up past the picture */
    unsigned x0 = (unsigned)(cx * pic.w) & ~1u, y0 = (unsigned)(cy * pic.h) & ~1u;
    unsigned pw = (unsigned)(cw * pic.w + 1) & ~1u, ph = (unsigned)(ch * pic.h + 1) & ~1u;
    if (pw < 2) pw = 2;
    if (ph < 2) ph = 2;
    if (x0 + pw > pic.w) x0 = (pic.w - pw) & ~1u;
    if (y0 + ph > pic.h) y0 = (pic.h - ph) & ~1u;
    w &= ~1u;
    h &= ~1u;
    if (w > pw) w = pw;
    if (h > ph) h = ph;
    unsigned char *buf = w && h ? malloc((size_t)w * h * 3 / 2) : NULL;
    long n = -1;
    jpeg_buf_t out = { 0 };
    if (buf) {
        unsigned char *y = buf, *u = buf + (size_t)w * h, *v = u + (size_t)(w / 2) * (h / 2);
        plane_down(pic.y + (size_t)y0 * pic.ys + x0, pw, ph, pic.ys, y, w, h, w, g_lut_y);
        size_t co = (size_t)(y0 / 2) * pic.cs + x0 / 2;
        plane_down(pic.u + co, pw / 2, ph / 2, pic.cs, u, w / 2, h / 2, w / 2, g_lut_c);
        plane_down(pic.v + co, pw / 2, ph / 2, pic.cs, v, w / 2, h / 2, w / 2, g_lut_c);
    }
    snapshot_key_pic_done(&pic);
    if (buf) {
        unsigned char *y = buf, *u = buf + (size_t)w * h, *v = u + (size_t)(w / 2) * (h / 2);
        /* ours, not the platform's encoder: a tile is a few KiB, and the
         * platform's is set up for one size at a time (the Console's) */
        jpeg_planes_t pl = { y, u, v, w, h, w, w / 2 };
        n = jpeg_encode(&pl, 0, 0, w, h, quality, &out);
    }
    free(buf);
    if (n < 0) {
        free(out.p);
        snprintf(err, cap, "out of memory");
        return -1;
    }
    *jpeg = out.p;
    *len = out.len;
    *ow = w;
    *oh = h;
    return 0;
}

/* The recorder's own picture: the main stream's, else the tile's. `dec`
 * >= 0: that decoder's (playback's), never the main stream's. */
static int by_recorder(const vigil_config_t *c, int ch, int dec, const snapshot_size_t *sz, unsigned char **jpeg,
                       size_t *len, unsigned *ow, unsigned *oh, char *err, size_t cap)
{
    char merr[200] = "";
    if (dec < 0 && by_main(c, ch, sz, jpeg, len, ow, oh, merr, sizeof merr) == 0) return 0;
    /* said where the platform has a decoder on the side: why its picture
     * is the tile's (the sub-stream's size) this time */
    if (merr[0] && hal_caps()->dec_still) fprintf(stderr, "vigil: CAM%d: %s; the tile's picture instead\n", ch + 1, merr);
    char nerr[200];
    if (by_nvr(c, dec >= 0 ? dec : ch, dec < 0, sz, jpeg, len, ow, oh, nerr, sizeof nerr) == 0) return 0;
    if (merr[0] && hal_caps()->dec_still) snprintf(err, cap, "%s; %s", merr, nerr);
    else snprintf(err, cap, "%s", nerr);
    return -1;
}

/* ---- from a local input ------------------------------------------------------------ */

/* A DVR board's analog input: its whole picture as the platform's own
 * JPEG encoder makes it (hal_cap_jpeg), at the captured size. */
static int by_input(const config_camera_t *cam, unsigned char **jpeg, size_t *len, char *err, size_t cap)
{
    long long t0 = mono_ms();
    if (hal_cap_jpeg(cam->addr.channel, jpeg, len, STILL_MS) < 0) {
        snprintf(err, cap, "no picture from local input %d", cam->addr.channel + 1);
        return -1;
    }
    vg_log("input %d: snapshot from the platform's encoder in %lld ms (%zu KB)", cam->addr.channel + 1,
           mono_ms() - t0, *len >> 10);
    return 0;
}

/* ---- taking one ----------------------------------------------------------------- */

/* `dec` >= 0: the picture of that decoder (the platform's channel),
 * not of the channel's own (playback's, which plays the camera there). */
static int take_cfg(const vigil_config_t *c, int ch, int dec, snapshot_src_t src, const snapshot_size_t *sz,
                    unsigned char **jpeg, size_t *len, unsigned *ow, unsigned *oh, char *used, size_t ucap,
                    int *status, char *err, size_t cap)
{
    if (ow) *ow = 0;
    if (oh) *oh = 0;
    *jpeg = NULL;
    *len = 0;
    if (ucap) used[0] = 0;
    /* A recording's still needs no camera there now (one since removed). */
    if (ch < 0 || ch >= CHANNEL_MAX ||
        (dec < 0 && (ch >= c->n_cameras || !cam_addr_set(&c->cameras[ch].addr) || !c->cameras[ch].enabled))) {
        *status = 404;
        snprintf(err, cap, "no camera on channel %d", ch + 1);
        return -1;
    }
    char cerr[160] = "", key[sizeof g_nocam[0].key] = "";
    if (dec < 0) cam_key(&c->cameras[ch], key, sizeof key);
    time_t now = time(NULL);
    pthread_mutex_lock(&g_onvif_lock);
    long none_for = !strcmp(g_nocam[ch].key, key) && g_nocam[ch].until > now ? (long)(g_nocam[ch].until - now) : 0;
    pthread_mutex_unlock(&g_onvif_lock);
    /* the channel's own choice (cameras[].snapshot_source): camera, the
     * camera's only; nvr, the recorder's first and the camera's when the
     * recorder has none (a still decoder busy, no room), as a size does */
    int rec_first = 0;
    if (dec >= 0) {
        src = SNAPSHOT_NVR;
    } else if (src == SNAPSHOT_AUTO) {
        int own = snapshot_src(c->cameras[ch].snapshot_source);
        if (own == SNAPSHOT_CAMERA) src = SNAPSHOT_CAMERA;
        rec_first = own == SNAPSHOT_NVR;
    }
    /* A size or a quality asked for: the decoder's picture first, the
     * only one that can be scaled or encoded here; the camera's (or a
     * local input's) as it is only without one. */
    char nerr[420] = "";
    int sized = sz && sz->asked, nvr_tried = 0;   /* the recorder asked once, not twice */
    if ((sized || rec_first) && src == SNAPSHOT_AUTO && dec < 0) {
        nvr_tried = 1;
        if (by_recorder(c, ch, -1, sz, jpeg, len, ow, oh, nerr, sizeof nerr) == 0) {
            snprintf(used, ucap, "nvr");
            return 0;
        }
    }
    /* A local input has no camera to ask: "camera" and "auto" are the
     * input's own picture, "nvr" what its tile shows. */
    char ierr[160] = "";
    if (dec < 0 && src != SNAPSHOT_NVR && cam_is(&c->cameras[ch].addr, "capture")) {
        if (by_input(&c->cameras[ch], jpeg, len, ierr, sizeof ierr) == 0) {
            snprintf(used, ucap, "input");
            return 0;
        }
        if (src == SNAPSHOT_CAMERA) {
            *status = 503;
            snprintf(err, cap, "%s", ierr);
            return -1;
        }
        src = SNAPSHOT_NVR;
    }
    if (src == SNAPSHOT_AUTO && none_for)
        snprintf(cerr, sizeof cerr, "it has no snapshot of its own (asked again in %ld s)", none_for);
    else if (src != SNAPSHOT_NVR) {
        snap_jpeg_t j;
        snap_rc_t rc = by_camera(c, ch, &j, used, ucap, cerr, sizeof cerr);
        pthread_mutex_lock(&g_onvif_lock);
        snprintf(g_nocam[ch].key, sizeof g_nocam[ch].key, "%s", key);
        g_nocam[ch].until = rc == SNAP_EUNSUPPORTED ? now + SNAPSHOT_ONVIF_RETRY : 0;
        pthread_mutex_unlock(&g_onvif_lock);
        if (rc == SNAP_OK) {
            *jpeg = j.p;
            *len = j.len;
            return 0;
        }
        if (src == SNAPSHOT_CAMERA) {
            *status = rc == SNAP_EUNSUPPORTED ? 503 : 502;
            snprintf(err, cap, "the camera: %s", cerr);
            return -1;
        }
    }
    if (nvr_tried) {    /* the decoder tried first, above: the camera too now */
        *status = 503;
        snprintf(err, cap, "%s%s%s", cerr[0] ? "the camera: " : "", cerr, cerr[0] ? "; " : "");
        snprintf(err + strlen(err), cap - strlen(err), "%s", nerr);
        return -1;
    }
    if (!nvr_tried && by_recorder(c, ch, dec, sz, jpeg, len, ow, oh, nerr, sizeof nerr) == 0) {
        snprintf(used, ucap, "nvr");
        return 0;
    }
    *status = 503;
    if (cerr[0]) snprintf(err, cap, "the camera: %s; %s", cerr, nerr);
    else if (ierr[0]) snprintf(err, cap, "%s; %s", ierr, nerr);
    else snprintf(err, cap, "%s", nerr);
    return -1;
}

int snapshot_take(int ch, snapshot_src_t src, unsigned char **jpeg, size_t *len, char *used, size_t ucap,
                  int *status, char *err, size_t cap)
{
    vigil_config_t *c = cfg_get();
    if (!c) {
        *status = 500;
        snprintf(err, cap, "out of memory");
        return -1;
    }
    int rc = take_cfg(c, ch, -1, src, NULL, jpeg, len, NULL, NULL, used, ucap, status, err, cap);
    free(c);
    return rc;
}

int snapshot_take_sized(int ch, snapshot_src_t src, const snapshot_size_t *sz, unsigned char **jpeg, size_t *len,
                        unsigned *w, unsigned *h, char *used, size_t ucap, int *status, char *err, size_t cap)
{
    vigil_config_t *c = cfg_get();
    if (!c) {
        *status = 500;
        snprintf(err, cap, "out of memory");
        return -1;
    }
    int rc = take_cfg(c, ch, -1, src, sz, jpeg, len, w, h, used, ucap, status, err, cap);
    free(c);
    return rc;
}

/* `dec` >= 0: take_cfg's; the file named after `at_ms` (the recorded
 * moment) instead of now. */
static int save_cfg(const vigil_config_t *c, int ch, int dec, long long at_ms, snapshot_src_t src, const char *kind,
                    char *name, size_t ncap, char *used, size_t ucap, char *path, size_t pcap, int *status, char *err,
                    size_t cap)
{
    char dir[256], why[200];
    if (snap_where(c, ch, dir, sizeof dir, why, sizeof why) < 0) {
        *status = 507;
        snprintf(err, cap, "nowhere to keep it: %s", why);
        return -1;
    }
    if (channels_rec_held(dir)) {
        *status = 503;
        snprintf(err, cap, "the disk is being worked on");
        return -1;
    }
    unsigned char *jpeg;
    size_t len;
    if (take_cfg(c, ch, dec, src, NULL, &jpeg, &len, NULL, NULL, used, ucap, status, err, cap) < 0) return -1;
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    if (dec >= 0 && at_ms > 0) {
        now.tv_sec = (time_t)(at_ms / 1000);
        now.tv_nsec = (long)(at_ms % 1000) * 1000000;
    }
    char nm[SNAP_NAME_MAX];
    int rc = snap_name(nm, sizeof nm, ch + 1, now.tv_sec, (int)(now.tv_nsec / 1000000), kind);
    if (rc == 0) rc = snap_save(dir, nm, jpeg, len, err, cap);
    else snprintf(err, cap, "no name for it");
    free(jpeg);
    if (rc < 0) {
        *status = 507;
        return -1;
    }
    int gone = snap_trim(dir, (uint64_t)c->snapshot.max_mb << 20);
    vg_log("CAM%d: snapshot %s (%s, %zu KB) in %s%s", ch + 1, nm, used, len >> 10, dir,
           gone ? ", the oldest removed for room" : "");
    events_push(ch + 1, "snapshot %s", kind);
    /* A copy to each FTP share that wants snapshots, read from the file
     * when the uploader gets to it. */
    char full[320];
    snprintf(full, sizeof full, "%s/%s", dir, nm);
    nas_up_snapshot(ch + 1, full, now.tv_sec, (int)(now.tv_nsec / 1000000), kind);
    snprintf(name, ncap, "%s", nm);
    if (path) snprintf(path, pcap, "%s/%s", dir, nm);
    return 0;
}

int snapshot_save(int ch, snapshot_src_t src, const char *kind, char *name, size_t ncap, char *used, size_t ucap,
                  int *status, char *err, size_t cap)
{
    vigil_config_t *c = cfg_get();
    if (!c) {
        *status = 500;
        snprintf(err, cap, "out of memory");
        return -1;
    }
    int rc = save_cfg(c, ch, -1, 0, src, kind, name, ncap, used, ucap, NULL, 0, status, err, cap);
    free(c);
    return rc;
}

/* ---- the worker: the screen's requests and the events' pictures ----------------------- */

typedef struct {
    int       id;                   /* 0: free */
    int       ch;
    char      kind[SNAP_KIND_MAX];
    /* Taken for a camera event (its settings apply): 1, or 2 a licence
     * plate; 3 a Snapshot week's continuous half hour (one picture). */
    int       event;                /* ... 5 a detection not recorded: its picture into memory (ev_ram.h) */
    unsigned  ram;                  /* ... which (ev_ram_note) */
    int       dec;                  /* >= 0: from that decoder (snapshot_request_still) */
    long long at_ms;                /* ... the moment it shows */
    int       taken, left;          /* event: pictures so far and to come */
    long long next_at;              /* monotonic ms */
    time_t    when;                 /* the event's start */
    char      ftp[CONFIG_NAS_NAME_MAX + 1];     /* an alarm rule's FTP upload: to this share too */
    char      files[MAIL_FILES_MAX][320];
    /* event 4: a detection that came without a picture (the recorder's
     * own, a plate read elsewhere), its picture to the images share */
    ai_kind_t ai_kind;
    float     bx, by, bw, bh;               /* its box, fractions; bw 0: none */
    int       conf;
    char      plate[PLATE_TEXT];
    char      object[AI_TEXT];
    int       unconfirmed;
} job_t;

static struct {
    pthread_mutex_t lock;
    pthread_cond_t  wake;
    pthread_t       thread;
    int             up, stop, sub, plate_sub;
    int             next_id;
    job_t           jobs[JOBS];
    struct { int id, rc; char msg[200], path[320]; } res[RESULTS];
    int             res_at;
    /* The continuous half hours: snapshot.interval and the channels with
     * a camera as of configuration generation `cont_gen`, and when each
     * channel's last picture was asked for. */
    unsigned        cont_gen;
    int             cont_interval;
    uint64_t        cont_cams;
    time_t          cont_at[CHANNEL_MAX];
} W = { .lock = PTHREAD_MUTEX_INITIALIZER, .wake = PTHREAD_COND_INITIALIZER, .sub = -1, .plate_sub = -1 };

/* Locked. */
static int job_add(int ch, const char *kind, int event, time_t when)
{
    job_t *free_job = NULL;
    for (int i = 0; i < JOBS; ++i) {
        job_t *j = &W.jobs[i];
        /* An event's pictures under way are that event's: a second type
         * starting with it (motion, then a person) adds none. */
        if (j->id && (event == 1 || event == 3) && j->event == event && j->ch == ch) return -1;
        /* a detection's picture still to take: the one taken serves */
        if (j->id && event == 4 && j->event == 4 && j->ch == ch && !strcmp(j->kind, kind)) return -1;
        if (!j->id && !free_job) free_job = j;
    }
    if (!free_job) return -1;
    memset(free_job, 0, sizeof *free_job);
    free_job->id = ++W.next_id > 0 ? W.next_id : (W.next_id = 1);
    free_job->ch = ch;
    snprintf(free_job->kind, sizeof free_job->kind, "%s", kind);
    free_job->event = event;
    free_job->left = 1;
    free_job->next_at = mono_ms();
    free_job->when = when;
    free_job->dec = -1;
    pthread_cond_signal(&W.wake);
    return free_job->id;
}

/* Locked. */
static void result_put(int id, int rc, const char *msg, const char *path)
{
    W.res[W.res_at].id = id;
    W.res[W.res_at].rc = rc;
    snprintf(W.res[W.res_at].msg, sizeof W.res[W.res_at].msg, "%s", msg);
    snprintf(W.res[W.res_at].path, sizeof W.res[W.res_at].path, "%s", path ? path : "");
    W.res_at = (W.res_at + 1) % RESULTS;
}

int snapshot_request_as(int ch, const char *kind)
{
    pthread_mutex_lock(&W.lock);
    int id = W.up && !W.stop ? job_add(ch, kind && kind[0] ? kind : "manual", 0, time(NULL)) : -1;
    pthread_mutex_unlock(&W.lock);
    return id;
}

int snapshot_request_still(int ch, int dec, long long at_ms)
{
    pthread_mutex_lock(&W.lock);
    int id = W.up && !W.stop ? job_add(ch, "playback", 0, time(NULL)) : -1;
    for (int i = 0; id > 0 && i < JOBS; ++i)
        if (W.jobs[i].id == id) {
            W.jobs[i].dec = dec;
            W.jobs[i].at_ms = at_ms;
        }
    pthread_mutex_unlock(&W.lock);
    return id;
}

int snapshot_request(int ch) { return snapshot_request_as(ch, "manual"); }

int snapshot_request_ftp(int ch, const char *kind, const char *share)
{
    pthread_mutex_lock(&W.lock);
    int id = W.up && !W.stop ? job_add(ch, kind && kind[0] ? kind : "alarm", 0, time(NULL)) : -1;
    for (int i = 0; id > 0 && i < JOBS; ++i)
        if (W.jobs[i].id == id) snprintf(W.jobs[i].ftp, sizeof W.jobs[i].ftp, "%s", share);
    pthread_mutex_unlock(&W.lock);
    return id;
}

int snapshot_result_path(int id, char *path, size_t cap)
{
    pthread_mutex_lock(&W.lock);
    int rc = -1;
    path[0] = 0;
    for (int i = 0; i < JOBS; ++i)
        if (W.jobs[i].id == id) rc = 0;
    for (int i = 0; i < RESULTS && rc; ++i)
        if (W.res[i].id == id) {
            rc = W.res[i].rc;
            snprintf(path, cap, "%s", W.res[i].path);
        }
    pthread_mutex_unlock(&W.lock);
    return rc;
}

int snapshot_result(int id, char *msg, size_t cap)
{
    pthread_mutex_lock(&W.lock);
    int rc = -1;
    snprintf(msg, cap, "forgotten");
    for (int i = 0; i < JOBS; ++i)
        if (W.jobs[i].id == id) rc = 0;
    for (int i = 0; i < RESULTS && rc; ++i)
        if (W.res[i].id == id) {
            rc = W.res[i].rc;
            snprintf(msg, cap, "%s", W.res[i].msg);
        }
    if (rc == 0) snprintf(msg, cap, "taking it");
    pthread_mutex_unlock(&W.lock);
    return rc;
}

/* Camera `ch` is in no recording now: nothing is written (no disk, or only a
 * store that is played from: a read-only share, another recorder's), or
 * this camera is not recorded. */
static int unrecorded(int ch, unsigned kind, time_t t)
{
    if (!rec_store_ready()) return 1;
    channel_status_t st;
    channels_status(ch, &st);
    if (st.recording || st.sub_recording) return 0;
    /* recorded on events, and this one is just starting it */
    return !((!strcmp(st.rec_state, "waiting for motion") || !strcmp(st.sub_rec_state, "waiting for motion")) &&
             rec_sched_slot(REC_SCHED_RECORD, ch, t) & kind);
}

/* A detection no recording can show later: its picture is kept in
 * memory, the camera's own if it sends one, the recorder's of this moment
 * meanwhile. With a disk the camera's own go there (ai_img.h), and Event
 * search takes those first. */
static void ram_note(int ch, int type, unsigned kind, time_t t, const char *plate, int unconfirmed)
{
    if (type < 1 || !unrecorded(ch, kind, t)) return;
    unsigned id = ev_ram_note(ch + 1, type, t, plate, unconfirmed);
    pthread_mutex_lock(&W.lock);
    int n = 0;
    for (int i = 0; i < JOBS; ++i) n += W.jobs[i].id && W.jobs[i].event == 5;
    int job = id && n < RAM_JOBS && W.up && !W.stop ? job_add(ch, rec_event_name(type), 5, t) : -1;
    for (int i = 0; job > 0 && i < JOBS; ++i)
        if (W.jobs[i].id == job) W.jobs[i].ram = id;
    pthread_mutex_unlock(&W.lock);
}

/* A camera event began (on the reporting thread: only queued here), in
 * a half hour of its channel's Snapshot week that takes pictures of its
 * kind (rec_sched.h). */
static void on_event(void *user, const cam_event_t *ev)
{
    (void)user;
    if (!ev->active || ev->channel < 0 || ev->channel >= CHANNEL_MAX) return;
    if (ev->type & CH_EV_DETECTIONS & ~CH_EV_MOTION) {
        int b = 0;
        while (!(ev->type >> b & 1)) ++b;
        const char *n = ch_event_name(b);
        ram_note(ev->channel, n ? rec_event_type(n) : 0, rec_sched_kind(ev->type), ev->time, NULL, 0);
    }
    if (!(rec_sched_snap(ev->channel, ev->time) & rec_sched_kind(ev->type))) return;
    int bit = 0;
    while (bit < CH_EV_TYPES && !(ev->type & 1u << bit)) ++bit;
    const char *name = ch_event_name(bit);
    pthread_mutex_lock(&W.lock);
    if (W.up && !W.stop) job_add(ev->channel, name ? name : "event", 1, ev->time);
    pthread_mutex_unlock(&W.lock);
}

/* A licence plate (plate.h): a picture named "plate", in the Snapshot
 * week's AI half hours. */
static void ai_job_add(int ch, ai_kind_t k, const hal_det_obj_t *o, const char *plate, const char *object, int conf);

static void on_plate(void *user, const plate_t *p)
{
    (void)user;
    if (p->ch < 0 || p->ch >= CHANNEL_MAX || p->again) return;
    /* with a disk the plates' log has it, and its picture is below */
    if (!rec_store_ready()) ram_note(p->ch, REC_EV_PLATE, SCHED_EV_AI, (time_t)(p->time_us / 1000000), p->text, p->unconfirmed);
    int snap = rec_sched_snap(p->ch, (time_t)(p->time_us / 1000000)) & SCHED_EV_AI;
    pthread_mutex_lock(&W.lock);
    if (snap && W.up && !W.stop) job_add(p->ch, "plate", 2, (time_t)(p->time_us / 1000000));
    /* a plate that came without its picture (a NETIP camera's push brings
     * its own): the camera's picture now, for the event lists */
    if (p->src != PLATE_SRC_NETIP) {
        ai_job_add(p->ch, AI_KIND_PLATE, NULL, p->text, p->object, p->conf);
        for (int i = 0; i < JOBS; ++i)
            if (W.jobs[i].id && W.jobs[i].event == 4 && W.jobs[i].ch == p->ch && W.jobs[i].ai_kind == AI_KIND_PLATE)
                W.jobs[i].unconfirmed = p->unconfirmed;
    }
    pthread_mutex_unlock(&W.lock);
}

/* Locked. A detection's picture for the images share (event 4). */
static void ai_job_add(int ch, ai_kind_t k, const hal_det_obj_t *o, const char *plate, const char *object, int conf)
{
    if (!W.up || W.stop) return;
    int id = job_add(ch, ai_kind_name(k), 4, time(NULL) - 1);
    for (int i = 0; id > 0 && i < JOBS; ++i) {
        job_t *j = &W.jobs[i];
        if (j->id != id) continue;
        j->next_at = mono_ms() + AI_SHOT_WAIT_MS;
        j->ai_kind = k;
        j->conf = conf;
        if (o) {
            j->bx = o->x;
            j->by = o->y;
            j->bw = o->w;
            j->bh = o->h;
        }
        snprintf(j->plate, sizeof j->plate, "%s", plate ? plate : "");
        snprintf(j->object, sizeof j->object, "%s", object ? object : "");
    }
}

void snapshot_object(int ch, const hal_det_obj_t *o)
{
    if (ch < 0 || ch >= CHANNEL_MAX || !o) return;
    ai_kind_t k = o->kind == HAL_DET_PERSON ? AI_KIND_HUMAN : o->kind == HAL_DET_VEHICLE ? AI_KIND_VEHICLE : AI_KIND_NONE;
    if (k == AI_KIND_NONE) return;
    pthread_mutex_lock(&W.lock);
    ai_job_add(ch, k, o, NULL, o->label, o->score);
    pthread_mutex_unlock(&W.lock);
}

static void mail_event(const vigil_config_t *c, const job_t *j, int n)
{
    if (!c->snapshot.mail || !c->smtp.enabled || n <= 0) return;
    const char *files[MAIL_FILES_MAX];
    for (int i = 0; i < n; ++i) files[i] = j->files[i];
    const config_camera_t *cam = &c->cameras[j->ch];
    char subject[160], body[512], when[32], msg[256];
    struct tm tm;
    localtime_r(&j->when, &tm);
    strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", &tm);
    char ref[64];
    config_chan_ref(j->ch, cam->name, ref, sizeof ref);
    snprintf(subject, sizeof subject, "vigil: %s: %s", ref, j->kind);
    snprintf(body, sizeof body, "Camera %d%s%s%s reported %s at %s.\n%d snapshot%s attached.\n", j->ch + 1,
             cam->name[0] ? " (" : "", cam->name, cam->name[0] ? ")" : "", j->kind, when, n, n == 1 ? "" : "s");
    int rc = mail_send_files(&c->smtp, subject, body, files, n, msg, sizeof msg);
    vg_log("CAM%d: %s snapshots %s: %s", j->ch + 1, j->kind, rc == 0 ? "mailed" : "not mailed", msg);
}

/* A JPEG's size from its frame header; 0, -1 none. */
static int jpeg_size(const unsigned char *j, size_t n, unsigned *w, unsigned *h)
{
    for (size_t i = 2; i + 9 < n;) {
        if (j[i] != 0xFF) return -1;
        unsigned m = j[i + 1];
        size_t l = (size_t)j[i + 2] << 8 | j[i + 3];
        if (m >= 0xC0 && m <= 0xC2) {
            *h = (unsigned)j[i + 5] << 8 | j[i + 6];
            *w = (unsigned)j[i + 7] << 8 | j[i + 8];
            return 0;
        }
        i += 2 + l;
    }
    return -1;
}

/* Event 4: the detection's picture, kept in the images share as its
 * frame, so the event lists (the screen's, the web's, XM's apps') show it
 * as they show a camera's own detection. */
static void ai_job(const vigil_config_t *c, job_t *j)
{
    snapshot_size_t sz = { .w = AI_SHOT_W, .h = AI_SHOT_H, .quality = AI_SHOT_Q, .asked = 1 };
    unsigned char *jpg = NULL;
    size_t len = 0;
    unsigned w = 0, h = 0;
    char used[24], err[160], err2[160] = "";
    int status;
    /* The screen's picture when it decodes the camera (the moment itself);
     * else the recording's keyframe from the detection on (the sub-stream:
     * tens of KiB); else the camera's own JPEG, full size (hundreds). */
    int rc = snapshot_take_sized(j->ch, SNAPSHOT_NVR, &sz, &jpg, &len, &w, &h, used, sizeof used, &status, err,
                                 sizeof err);
    if (rc < 0)
        rc = rec_thumb_frame(j->ch + 1, j->when, AI_SHOT_WITHIN_S, AI_SHOT_W, AI_SHOT_H, &jpg, &len, &w, &h, err2,
                             sizeof err2);
    if (rc < 0) {
        int src = snapshot_src(c->snapshot.source);
        if (j->ch < c->n_cameras && snapshot_src(c->cameras[j->ch].snapshot_source) > SNAPSHOT_AUTO) src = SNAPSHOT_AUTO;
        rc = snapshot_take_sized(j->ch, src < 0 ? SNAPSHOT_AUTO : (snapshot_src_t)src, &sz, &jpg, &len, &w, &h, used,
                                 sizeof used, &status, err, sizeof err);
    }
    if (rc < 0) {
        vg_log("CAM%d: no picture of the recorder's %s: %s; %s", j->ch + 1, ai_kind_name(j->ai_kind), err2, err);
        return;
    }
    if ((!w || !h) && jpeg_size(jpg, len, &w, &h) < 0) w = h = 0;
    ai_shot_t shot;
    memset(&shot, 0, sizeof shot);
    shot.meta.kind = j->ai_kind;
    snprintf(shot.meta.detect, sizeof shot.meta.detect, "recorder");
    snprintf(shot.meta.object, sizeof shot.meta.object, "%s", j->object);
    snprintf(shot.meta.plate, sizeof shot.meta.plate, "%s", j->plate);
    shot.meta.color = shot.meta.plate_type = shot.meta.enter = -1;
    shot.meta.conf = j->conf;
    shot.meta.unconfirmed = j->unconfirmed;
    if (j->bw > 0 && w && h)
        shot.meta.box = (ai_box_t){ (int)(j->bx * w + 0.5f), (int)(j->by * h + 0.5f), (int)(j->bw * w + 0.5f),
                                    (int)(j->bh * h + 0.5f) };
    shot.full = jpg;
    shot.full_len = len;
    shot.full_w = (int)w;
    shot.full_h = (int)h;
    ai_img_keep(j->ch, &shot);
    free(jpg);
}

/* A picture somebody asked for, or a stop, that a slow camera would hold up. */
static int others_wait(void)
{
    pthread_mutex_lock(&W.lock);
    int n = W.stop;
    for (int i = 0; i < JOBS; ++i) n += W.jobs[i].id && W.jobs[i].event != 5 && W.jobs[i].next_at <= mono_ms();
    pthread_mutex_unlock(&W.lock);
    return n;
}

/* Event 5: the picture now, the screen's decoder's first (at once), else
 * whatever snapshot the channel has, while nothing else is to be taken. Not
 * taken when the camera's came. */
static void ram_job(const vigil_config_t *c, job_t *j)
{
    if (mono_ms() - j->next_at > RAM_LATE_MS || !ev_ram_wants(j->ram)) return;
    snapshot_size_t sz = { .w = AI_SHOT_W, .h = AI_SHOT_H, .quality = AI_SHOT_Q, .asked = 1 };
    unsigned char *jpg = NULL;
    size_t len = 0;
    unsigned w, h;
    char used[24], err[160];
    int status, rc = -1;
    static const snapshot_src_t from[] = { SNAPSHOT_NVR, SNAPSHOT_AUTO };
    snprintf(err, sizeof err, "%s", "other pictures wait");
    for (int i = 0; rc < 0 && i < 2 && (!i || !others_wait()); ++i)
        rc = take_cfg(c, j->ch, -1, from[i], &sz, &jpg, &len, &w, &h, used, sizeof used, &status, err, sizeof err);
    if (rc < 0) {
        vg_log("CAM%d: no picture of its %s: %s", j->ch + 1, j->kind, err);
        return;
    }
    ev_ram_fill(j->ram, jpg, len);
    free(jpg);
}

static void run_job(job_t *j)
{
    vigil_config_t *c = cfg_get();
    if (!c) return;
    if (j->event == 5) {
        ram_job(c, j);
        j->left = 0;
        free(c);
        return;
    }
    if (j->event == 4) {
        ai_job(c, j);
        j->left = 0;
        free(c);
        return;
    }
    if (j->event && j->taken == 0) {
        /* A plate: the one picture of the vehicle as it was read; a
         * continuous half hour's: one each snapshot.interval. */
        j->left = j->event == 1 ? c->snapshot.event_count : 1;
    }
    char name[SNAP_NAME_MAX] = "", used[24], err[160], path[320];
    int status;
    int src = snapshot_src(c->snapshot.source);
    /* a channel's own choice comes first (take_cfg reads it under auto) */
    if (j->dec < 0 && j->ch >= 0 && j->ch < c->n_cameras && snapshot_src(c->cameras[j->ch].snapshot_source) > SNAPSHOT_AUTO)
        src = SNAPSHOT_AUTO;
    int rc = save_cfg(c, j->ch, j->dec, j->at_ms, src < 0 ? SNAPSHOT_AUTO : (snapshot_src_t)src, j->kind, name, sizeof name, used,
                      sizeof used, path, sizeof path, &status, err, sizeof err);
    if (rc < 0) vg_log("CAM%d: %s snapshot failed: %s", j->ch + 1, j->kind, err);
    if (rc == 0 && j->ftp[0]) {
        /* to the millisecond, as the file saved: two pictures of a second
         * are two files on the share too */
        char remote[128];
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        if (j->dec >= 0 && j->at_ms > 0) {
            ts.tv_sec = (time_t)(j->at_ms / 1000);
            ts.tv_nsec = (long)(j->at_ms % 1000) * 1000000;
        }
        if (nas_up_snap_name(remote, sizeof remote, j->ch + 1, ts.tv_sec, (int)(ts.tv_nsec / 1000000), j->kind) < 0 ||
            nas_up_file(j->ftp, path, remote, 0) < 0)
            vg_log("CAM%d: %s snapshot not sent to %s: no such FTP share", j->ch + 1, j->kind, j->ftp);
    }
    if (rc == 0 && j->taken < MAIL_FILES_MAX) snprintf(j->files[j->taken], sizeof j->files[0], "%s", path);
    if (rc == 0) ++j->taken;
    --j->left;
    if (!j->event) {
        pthread_mutex_lock(&W.lock);
        result_put(j->id, rc == 0 ? 1 : -1, rc == 0 ? name : err, rc == 0 ? path : NULL);
        pthread_mutex_unlock(&W.lock);
    } else if (j->left <= 0 && j->event == 1) {
        mail_event(c, j, j->taken < MAIL_FILES_MAX ? j->taken : MAIL_FILES_MAX);
    }
    j->next_at = mono_ms() + (long long)c->snapshot.event_interval * 1000;
    free(c);
}

/* Locked. The continuous half hours' pictures due now: one per channel
 * with a camera, its snapshots on and its Snapshot week continuous now,
 * snapshot.interval apart. */
static void cont_due(void)
{
    unsigned gen = config_generation();
    if (gen != W.cont_gen || !W.cont_interval) {
        pthread_mutex_unlock(&W.lock);
        vigil_config_t *c = cfg_get();
        int iv = c ? c->snapshot.interval : 60;
        uint64_t cams = 0;
        for (int i = 0; c && i < c->n_cameras && i < CHANNEL_MAX; ++i)
            if (c->cameras[i].addr.protocol[0] && c->cameras[i].enabled) cams |= 1ull << i;
        free(c);
        pthread_mutex_lock(&W.lock);
        W.cont_gen = gen;
        W.cont_interval = iv > 0 ? iv : 60;
        W.cont_cams = cams;
    }
    time_t now = time(NULL);
    for (int ch = 0; ch < CHANNEL_MAX; ++ch) {
        if (!(W.cont_cams >> ch & 1) || now - W.cont_at[ch] < W.cont_interval) continue;
        if (!(rec_sched_snap(ch, now) & SCHED_EV_CONT)) continue;
        if (job_add(ch, "schedule", 3, now) > 0) W.cont_at[ch] = now;
    }
}

static void *worker(void *arg)
{
    vg_thread_name("snapshot");
    (void)arg;
    pthread_mutex_lock(&W.lock);
    while (!W.stop) {
        cont_due();
        job_t *due = NULL;
        long long now = mono_ms(), wait = 1000;
        for (int i = 0; i < JOBS; ++i) {
            job_t *j = &W.jobs[i];
            if (!j->id) continue;
            if (j->next_at <= now) {
                /* those kept in memory after all the others */
                int a = j->event == 5, b = due && due->event == 5;
                if (!due || a < b || (a == b && j->next_at < due->next_at)) due = j;
            } else if (j->next_at - now < wait) {
                wait = j->next_at - now;
            }
        }
        if (!due) {
            vg_cond_wait_ms(&W.wake, &W.lock, (unsigned)wait);
            continue;
        }
        /* The job is the worker's while it runs (nothing else frees it). */
        job_t j = *due;
        pthread_mutex_unlock(&W.lock);
        run_job(&j);
        pthread_mutex_lock(&W.lock);
        if (j.left > 0) *due = j;
        else memset(due, 0, sizeof *due);
    }
    pthread_mutex_unlock(&W.lock);
    return NULL;
}

int snapshot_start(void)
{
    pthread_mutex_lock(&W.lock);
    if (W.up) {
        pthread_mutex_unlock(&W.lock);
        return 0;
    }
    W.stop = 0;
    W.up = pthread_create(&W.thread, NULL, worker, NULL) == 0;
    pthread_mutex_unlock(&W.lock);
    if (!W.up) return -1;
    W.sub = cam_events_subscribe(on_event, NULL);
    if (W.sub < 0) vg_log("snapshots: no room for another camera events subscriber; no pictures on events");
    W.plate_sub = plate_subscribe(on_plate, NULL);
    return 0;
}

void snapshot_stop(void)
{
    if (W.sub >= 0) cam_events_unsubscribe(W.sub);
    W.sub = -1;
    if (W.plate_sub >= 0) plate_unsubscribe(W.plate_sub);
    W.plate_sub = -1;
    pthread_mutex_lock(&W.lock);
    int up = W.up;
    W.stop = 1;
    pthread_cond_signal(&W.wake);
    pthread_mutex_unlock(&W.lock);
    if (up) pthread_join(W.thread, NULL);
    pthread_mutex_lock(&W.lock);
    W.up = 0;
    memset(W.jobs, 0, sizeof W.jobs);
    pthread_mutex_unlock(&W.lock);
}
