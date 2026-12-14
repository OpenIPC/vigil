/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nvt_lpr.c — the plate networks on the NA51103 CNN engine: a backend for
 * the reader in src/platform/lpr (lpr_run.h), which does everything but
 * run them. nvt_net.c runs them on the engine the detector opened;
 * OpenIPC/nvtnpu-models compiles them (its nvtc) for the NT9856x, whose
 * CNN engine and .nvtm format these are.
 *
 * What the compiler made of them, and so what is done here:
 *
 * - Every input is int8, the picture less 128, planar: the networks' own
 *   (pixel - 128) / 128, whose zero is the engine's padding as it was in
 *   training.
 * - The spotter's first layer, RGB to BT.601 YUV, is gone: it takes the
 *   picture's Y, U and V, chroma spread over its 2x2 block. HDAL's pictures
 *   are BT.601 full range already, which is also why the crops are not
 *   converted (LprBackend.bt601).
 * - The STN is split: its convolutions run on the engine, and the average
 *   over their maps and the two fully connected layers after it run here in
 *   float (lpr_head.h), from <stn>_head.bin beside the STN.
 * - The recognizer is either whole (the 64-row plate in, a feat and a proj
 *   output per stream of LPR_STREAM steps) or half of one (32 rows in, one
 *   stream out), run here on the top and on the bottom half and joined:
 *   the same arithmetic.
 * - Every output is int16 C x H x W with a scale: the reader's int16 NHWC
 *   as it is, no rounding. */
#include "nvt_lpr.h"

#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "lpr_head.h"
#include "models.h"
#include "nvt_net.h"

#define REC_HALF_H     (LPR_RECT_H / 2)
#define REC_STREAMS    (LPR_T_MAX / LPR_STREAM)
#define LPR_STN_MAX_HW 65536        /* the most places an STN map may have: 65536 int16 sum in an int32 */

typedef struct {
    int16_t *data;
    int      w, h, c;
} map16_t;

typedef struct {
    nvt_net_t   spot, stn, rec;
    int         spot_in, spot_s8, spot_s16, stn_in, stn_out, rec_in;
    int         rec_h, rec_streams, rec_feat[REC_STREAMS], rec_proj[REC_STREAMS];
    LprStnHead  head;
    uint8_t     spot_nv12[LPR_SPOT_W * LPR_SPOT_H * 3 / 2];
    map16_t     s8, s16, feat, proj;
    float       feat_scale[REC_STREAMS], proj_scale[REC_STREAMS];
} nets_t;

static uint64_t mono_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

static int map_alloc(map16_t *m, int w, int h, int c)
{
    m->w = w;
    m->h = h;
    m->c = c;
    m->data = malloc((size_t)w * h * c * sizeof *m->data);
    return m->data != NULL;
}

/* Output tensor `i` (int16 C x H x W) into columns x0.. of `m`, NHWC. */
static void to_nhwc(const nvt_net_t *n, int i, map16_t *m, int x0)
{
    const nvt_tensor_t *t = &n->t[i];
    const int16_t *p = nvt_net_out(n, i);
    for (unsigned k = 0; k < t->c; k++)
        for (unsigned y = 0; y < t->h; y++)
            for (unsigned x = 0; x < t->w; x++)
                m->data[((size_t)y * m->w + x0 + x) * m->c + k] = p[((size_t)k * t->h + y) * t->w + x];
}

static LprMap lpr_map(const map16_t *m, float scale)
{
    return (LprMap){ m->data, m->w, m->h, m->c, m->c, scale, NULL };
}

/* The input, int8 of the flags the network was compiled for: c x h x w. */
static int input(const nvt_net_t *n, unsigned flags, unsigned c, unsigned h, unsigned w)
{
    int i = nvt_net_find(n, NVT_T_INPUT);
    if (i < 0) return -1;
    const nvt_tensor_t *t = &n->t[i];
    return (t->flags & (NVT_T_SIGNED | NVT_T_YUV | NVT_T_IMAGE)) == flags && t->bytes == 1 && t->c == c && t->h == h &&
                   t->w == w
               ? i
               : -1;
}

/* An int16 output of `c` maps of h x w (h, w 0: any), the first after `from`. */
static int output(const nvt_net_t *n, int from, unsigned c, unsigned h, unsigned w)
{
    for (int i = from + 1; i < n->nt; i++) {
        const nvt_tensor_t *t = &n->t[i];
        if (!(t->flags & NVT_T_INPUT) && t->bytes == 2 && t->c == c && (!h || t->h == h) && (!w || t->w == w) &&
            t->scale > 0 && isfinite(t->scale))
            return i;
    }
    return -1;
}

/* The tensors are the ones the reader expects: a model built for something
 * else reads garbage rather than failing, so it is refused here. */
static int bind_nets(nets_t *n)
{
    n->spot_in = input(&n->spot, NVT_T_SIGNED | NVT_T_YUV, 3, LPR_SPOT_H, LPR_SPOT_W);
    n->spot_s8 = output(&n->spot, -1, 8, LPR_SPOT_H / 8, LPR_SPOT_W / 8);
    n->spot_s16 = output(&n->spot, -1, 8, LPR_SPOT_H / 16, LPR_SPOT_W / 16);
    if (n->spot_in < 0 || n->spot_s8 < 0 || n->spot_s16 < 0 || n->spot.nt != 3) {
        fprintf(stderr, "novatek: the plate spotter is not one Y, U, V input of %dx%d and 8 maps of %dx%d and "
                        "of %dx%d\n",
                LPR_SPOT_W, LPR_SPOT_H, LPR_SPOT_W / 8, LPR_SPOT_H / 8, LPR_SPOT_W / 16, LPR_SPOT_H / 16);
        return 0;
    }
    n->stn_in = input(&n->stn, NVT_T_SIGNED, 3, LPR_CROP_H, LPR_CROP_W);
    n->stn_out = output(&n->stn, -1, (unsigned)n->head.in, 0, 0);
    const nvt_tensor_t *so = n->stn_out < 0 ? NULL : &n->stn.t[n->stn_out];
    if (n->stn_in < 0 || !so || !so->h || !so->w || so->h * so->w > LPR_STN_MAX_HW || n->stn.nt != 2) {
        fprintf(stderr, "novatek: the plate STN is not one %dx%d crop in and the %d maps its head takes out\n",
                LPR_CROP_W, LPR_CROP_H, n->head.in);
        return 0;
    }
    n->rec_h = LPR_RECT_H;
    if ((n->rec_in = input(&n->rec, NVT_T_SIGNED, 3, LPR_RECT_H, LPR_RECT_W)) < 0) {
        n->rec_h = REC_HALF_H;
        n->rec_in = input(&n->rec, NVT_T_SIGNED, 3, REC_HALF_H, LPR_RECT_W);
    }
    /* each stream's feat and proj, in the order they are joined */
    int f = -1, p = -1, streams = 0;
    while (streams < REC_STREAMS && (f = output(&n->rec, f, LPR_FEAT, 1, LPR_STREAM)) >= 0 &&
           (p = output(&n->rec, p, LPR_HIDDEN, 1, LPR_STREAM)) >= 0) {
        n->rec_feat[streams] = f;
        n->rec_proj[streams++] = p;
    }
    n->rec_streams = n->rec_h == REC_HALF_H ? 2 : streams;
    if (n->rec_in < 0 || !streams || n->rec.nt != 1 + 2 * streams || (n->rec_h == REC_HALF_H && streams != 1) ||
        !lpr_steps_ok(n->rec_streams * LPR_STREAM)) {
        fprintf(stderr, "novatek: the plate recognizer is not a plate (%dx%d, or half of one) in and, for each "
                        "stream, %d and %d maps of 1x%d out\n",
                LPR_RECT_W, LPR_RECT_H, LPR_FEAT, LPR_HIDDEN, LPR_STREAM);
        return 0;
    }
    const int t = n->rec_streams * LPR_STREAM;
    return map_alloc(&n->s8, LPR_SPOT_W / 8, LPR_SPOT_H / 8, 8) &&
           map_alloc(&n->s16, LPR_SPOT_W / 16, LPR_SPOT_H / 16, 8) && map_alloc(&n->feat, t, 1, LPR_FEAT) &&
           map_alloc(&n->proj, t, 1, LPR_HIDDEN);
}

/* `rows` rows of a packed three-channel picture into the network's input:
 * planar, less 128. */
static void planar(nvt_net_t *net, int in, const uint8_t *src, int rows, int w)
{
    int8_t *dst = (int8_t *)nvt_net_in(net, in);
    const size_t plane = (size_t)rows * w;
    for (size_t at = 0; at < plane; at++) {
        dst[at] = (int8_t)(src[3 * at] - 128);
        dst[plane + at] = (int8_t)(src[3 * at + 1] - 128);
        dst[2 * plane + at] = (int8_t)(src[3 * at + 2] - 128);
    }
}

static int run(nvt_net_t *net, uint64_t *us)
{
    uint64_t t0 = mono_us();
    if (nvt_net_run(net) < 0) {
        fprintf(stderr, "novatek: a plate network failed on the engine\n");
        return 0;
    }
    *us += mono_us() - t0;
    return 1;
}

static uint8_t *spot_in(void *be) { return ((nets_t *)be)->spot_nv12; }

static bool run_spot(void *be, LprMap *s8, LprMap *s16, uint64_t *us)
{
    nets_t *n = be;
    const size_t plane = (size_t)LPR_SPOT_W * LPR_SPOT_H;
    int8_t *y = (int8_t *)nvt_net_in(&n->spot, n->spot_in), *u = y + plane, *v = u + plane;
    const uint8_t *src = n->spot_nv12, *uv = n->spot_nv12 + plane;
    for (size_t at = 0; at < plane; at++) y[at] = (int8_t)(src[at] - 128);
    for (int r = 0; r < LPR_SPOT_H; r++) {
        const uint8_t *c = uv + (size_t)(r / 2) * LPR_SPOT_W;
        const size_t row = (size_t)r * LPR_SPOT_W;
        for (int x = 0; x < LPR_SPOT_W; x++) {
            u[row + x] = (int8_t)(c[x & ~1] - 128);
            v[row + x] = (int8_t)(c[x | 1] - 128);
        }
    }
    if (!run(&n->spot, us)) return false;
    to_nhwc(&n->spot, n->spot_s8, &n->s8, 0);
    to_nhwc(&n->spot, n->spot_s16, &n->s16, 0);
    *s8 = lpr_map(&n->s8, n->spot.t[n->spot_s8].scale);
    *s16 = lpr_map(&n->s16, n->spot.t[n->spot_s16].scale);
    return true;
}

static bool run_stn(void *be, const uint8_t *crop, float *raw, uint64_t *us)
{
    nets_t *n = be;
    planar(&n->stn, n->stn_in, crop, LPR_CROP_H, LPR_CROP_W);
    if (!run(&n->stn, us)) return false;
    /* the head, in float: each map's average, then the two layers */
    const nvt_tensor_t *t = &n->stn.t[n->stn_out];
    const int16_t *q = nvt_net_out(&n->stn, n->stn_out);
    const int hw = (int)(t->h * t->w);
    float x[LPR_HEAD_MAX];
    for (int k = 0; k < n->head.in; k++) {
        int32_t sum = 0;
        for (int i = 0; i < hw; i++) sum += q[(size_t)k * hw + i];
        x[k] = (float)sum / (float)hw * t->scale;
    }
    lpr_stn_head_run(&n->head, x, raw);
    return true;
}

static bool run_rec(void *be, const uint8_t *rect, LprMap *feat, LprMap *proj, uint64_t *us)
{
    nets_t *n = be;
    if (n->rec_h == REC_HALF_H) {
        for (int half = 0; half < 2; half++) {
            planar(&n->rec, n->rec_in, rect + (size_t)half * REC_HALF_H * LPR_RECT_W * 3, REC_HALF_H, LPR_RECT_W);
            if (!run(&n->rec, us)) return false;
            to_nhwc(&n->rec, n->rec_feat[0], &n->feat, half * LPR_STREAM);
            to_nhwc(&n->rec, n->rec_proj[0], &n->proj, half * LPR_STREAM);
        }
        *feat = lpr_map(&n->feat, n->rec.t[n->rec_feat[0]].scale);
        *proj = lpr_map(&n->proj, n->rec.t[n->rec_proj[0]].scale);
        return true;
    }
    planar(&n->rec, n->rec_in, rect, LPR_RECT_H, LPR_RECT_W);
    if (!run(&n->rec, us)) return false;
    for (int k = 0; k < n->rec_streams; k++) {
        to_nhwc(&n->rec, n->rec_feat[k], &n->feat, k * LPR_STREAM);
        to_nhwc(&n->rec, n->rec_proj[k], &n->proj, k * LPR_STREAM);
        n->feat_scale[k] = n->rec.t[n->rec_feat[k]].scale;
        n->proj_scale[k] = n->rec.t[n->rec_proj[k]].scale;
    }
    *feat = lpr_map(&n->feat, n->feat_scale[0]);
    *proj = lpr_map(&n->proj, n->proj_scale[0]);
    feat->streams = n->feat_scale;
    proj->streams = n->proj_scale;
    return true;
}

static void nets_free(void *be)
{
    nets_t *n = be;
    if (!n) return;
    nvt_net_free(&n->spot);
    nvt_net_free(&n->stn);
    nvt_net_free(&n->rec);
    free(n->s8.data);
    free(n->s16.data);
    free(n->feat.data);
    free(n->proj.data);
    free(n);
}

/* The directory of `name` as models_path finds it. */
static int dir_of(const char *name, char *dir, size_t cap)
{
    char path[MODELS_PATH];
    if (models_path(name, path, sizeof path) < 0) return -1;
    char *slash = strrchr(path, '/');
    if (!slash) return -1;
    *slash = 0;
    snprintf(dir, cap, "%s", path);
    return 0;
}

/* A set's manifest by its name: "lpr", the fixed-names set, has
 * lpr_recognizer.json beside its networks and is read as the first models. */
static int set_files(const char *set, int log, char *dir, size_t cap, LprFiles *f)
{
    char manifest[MODELS_FILE + 8];
    const int fixed = !strcmp(set, MODELS_FIXED_NAME);
    snprintf(manifest, sizeof manifest, "%s.json", fixed ? "lpr_recognizer" : set);
    if (dir_of(manifest, dir, cap) < 0) {
        if (log) fprintf(stderr, "novatek: the plate set %s is not installed (%s)\n", set, manifest);
        return 0;
    }
    return lpr_set_files(dir, fixed ? NULL : manifest, ".nvtm", true, log, f);
}

int nvt_lpr_files(int log, char *dir, size_t cap, LprFiles *out)
{
    char set[64];
    models_plates(set, sizeof set);
    if (set[0]) return set_files(set, log, dir, cap, out);
    /* none chosen: the first whole set installed. Its own list: the caps
     * thread and a look's first plate stage both ask (some 50 KiB, not on the
     * stack) */
    models_set_t *sets = malloc(8 * sizeof *sets);
    int n = sets ? models_sets_all(sets, 8) : 0, found = 0;
    for (int i = 0; i < n && !found; ++i)
        found = sets[i].complete && set_files(sets[i].name, 0, dir, cap, out);
    free(sets);
    if (!found && log) fprintf(stderr, "novatek: no whole plate set installed\n");
    return found;
}

LprReader *nvt_lpr_open(const char *dir, const LprFiles *fp)
{
    LprFiles f = *fp;
    nets_t *n = calloc(1, sizeof *n);
    if (!n) return NULL;
    if (!lpr_stn_head_load(&n->head, f.path[1]) || nvt_net_load(f.path[0], 0, "vigil-lpr-spot", &n->spot) < 0 ||
        nvt_net_load(f.path[1], 0, "vigil-lpr-stn", &n->stn) < 0 ||
        nvt_net_load(f.path[2], 0, "vigil-lpr-rec", &n->rec) < 0 || !bind_nets(n)) {
        nets_free(n);
        return NULL;
    }
    fprintf(stderr, "novatek: plate networks %s, %s, %s: arenas of %u, %u and %u bytes\n", f.path[0], f.path[1],
            f.path[2], n->spot.arena, n->stn.arena, n->rec.arena);
    const LprBackend be = { .be = n, .ext = ".nvtm", .stn_head = true, .bt601 = true, .spot_in = spot_in,
                            .spot = run_spot, .stn = run_stn, .rec = run_rec, .free = nets_free };
    return lpr_reader_open(&be, dir, &f);
}
