/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nvt_face.c — faces as a second stage on the people the detector found
 * (nvt_face.h; docs/platforms/novatek.md, "Faces").
 *
 * For each person (the biggest few) the square on the top of its box
 * (yunet_head_crop: what nvtnpu-models calibrated and checked
 * yunet-160x160 on) is cut from the decoded picture and scaled to 160x160
 * by a second videoproc device, NUE2 turns it into the network's planar
 * R, G, B in the face model's arena, the CNN runs it (1.58 ms measured on
 * NT98332 silicon) and yunet.h decodes its twelve maps; the faces are
 * mapped back to the picture and those two crops found alike kept once.
 *
 * The model is loaded and run as the detector's is, through nvt_net.h (one
 * HDAL allocation, the program relocated, FORMAT.md). Where the file is
 * comes from models_path (models.h): the user's
 * models directory, the recording disk's vigil-models, the firmware's.
 *
 * The whole-frame model (yunet-320x192) is not run: a face big enough to
 * be worth an event image belongs to a person the detector finds on the
 * same picture, and the second stage costs 1.6 ms per person only when
 * there are people, where the whole frame would cost 3.6 ms on every look
 * of every camera with faces on, on engines already shared by many
 * cameras (docs/detection.md, "Faces"). */
#define _GNU_SOURCE
#include "nvt_face.h"

#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "face_emb.h"
#include "models.h"
#include "nvt_net.h"
#include "yunet.h"

#define FACE_MODEL      MODELS_FACE             /* models.h */
#define FACE_IN         160                     /* the network's input, square */
#define FACE_PROC_DEV   122                     /* the videoproc device that crops for faces (#88: 121 for plates) */
#define FACE_CROPS      4                       /* persons looked at for faces in one look, at most */
#define FACE_MIN_PX     48                      /* a person shorter than this (decoded pixels): its face is a few */
#define FACE_MIN_SIDE   24                      /* a crop smaller: scaled up more than the scaler likes, and no face */
#define FACE_CROP_MIN   64                      /* the scaler's least source window (usr_proc's USR_MIN_CROP) */
#define FACE_CONF       0.5f                    /* the decode's floor; recdet holds each camera's own threshold */
#define FACE_NMS        0.3f                    /* the reference's (yunet_eval.py) */
#define FACE_US_DEFAULT 3600u                   /* a stage until measured: two persons, NUE2 and the CNN each */
#define FACE_TAIL       512u                    /* the NUE2 list, past the arena */
#define EMBED_US_DEFAULT 20000u                 /* sface-112 a face until measured: nvtc's MACs against yolov8n's */
#define FACE_RESERVE_KB 2048u                   /* the arena (1.0 MB), the list, the crop */

/* ---- the face model in vigil ---- */

static struct {
    int      loaded, failed;        /* failed: refused, no faces until vigild starts again */
    nvt_net_t   net;
    int      in;                    /* the input tensor */
    int      out[3][4];             /* per stride 8, 16, 32: cls, obj, bbox, kps */
    unsigned stage_us;              /* moving average, when it ran */
} g_f;

/* Where the model is (models.h): 0 with `out`, or -1. */
static int face_model_path(char *out, size_t cap) { return models_path(FACE_MODEL, out, cap); }

int nvt_face_usable(void)
{
    if (__atomic_load_n(&g_f.failed, __ATOMIC_RELAXED)) return 0;
    if (__atomic_load_n(&g_f.loaded, __ATOMIC_ACQUIRE)) return 1;
    char p[MODELS_PATH + MODELS_FILE];
    struct stat st;
    return face_model_path(p, sizeof p) == 0 && stat(p, &st) == 0 && st.st_size > 32;
}

unsigned nvt_face_stage_us(void)
{
    unsigned u = __atomic_load_n(&g_f.stage_us, __ATOMIC_RELAXED);
    return u ? u : FACE_US_DEFAULT;
}

unsigned nvt_face_reserve_kb(void) { return FACE_RESERVE_KB; }

/* Face search's network (nvtnpu-models' sface-112: OpenCV's SFace): the
 * face aligned on YuNet's five landmarks to ArcFace's 112x112 template
 * (face_emb.h), planar R, G, B less 128 in, 128 int16 out. */
#define EMB_IN 112
static struct {
    int      loaded, failed;        /* failed: refused, none until vigild starts again */
    nvt_net_t net;
    int      in, out;
    unsigned us;                    /* a face's run, moving average */
} g_e;

unsigned nvt_face_embed_us(void)
{
    unsigned u = __atomic_load_n(&g_e.us, __ATOMIC_RELAXED);
    return u ? u : EMBED_US_DEFAULT;
}

unsigned nvt_face_embed_kb(void)
{
    return __atomic_load_n(&g_e.loaded, __ATOMIC_ACQUIRE) ? (g_e.net.size + 1023) / 1024 : 0;
}

int nvt_face_embed_there(void)
{
    if (__atomic_load_n(&g_e.failed, __ATOMIC_RELAXED)) return 0;
    if (__atomic_load_n(&g_e.loaded, __ATOMIC_ACQUIRE)) return 1;
    char p[MODELS_PATH + MODELS_FILE];
    return models_path(MODELS_FACE_EMB, p, sizeof p) == 0;
}

unsigned nvt_face_embed_need_kb(void)
{
    char p[MODELS_PATH + MODELS_FILE];
    struct stat st;
    if (models_path(MODELS_FACE_EMB, p, sizeof p) < 0 || stat(p, &st) < 0) return 0;
    /* its arena (the file's header says; the blobs are less) and the list */
    FILE *f = fopen(p, "rb");
    unsigned char h[12] = { 0 };
    size_t got = f ? fread(h, 1, sizeof h, f) : 0;
    if (f) fclose(f);
    uint32_t arena = got == sizeof h ? (uint32_t)h[8] | (uint32_t)h[9] << 8 | (uint32_t)h[10] << 16 | (uint32_t)h[11] << 24 : 0;
    return arena ? (arena + 4096 + 1023) / 1024 : 0;
}

static int embed_load(void)
{
    if (g_e.loaded) return 0;
    if (g_e.failed) return -1;
    char path[MODELS_PATH + MODELS_FILE];
    if (models_path(MODELS_FACE_EMB, path, sizeof path) < 0) return -1;
    /* not marked failed: the HDAL memory may only be short now; a file
     * that is no network is (below). Tried again a minute later at the
     * soonest, not for every face (a file that cannot be read is read,
     * and logged, once a minute). */
    static time_t retry_at;
    time_t now = time(NULL);
    if (now < retry_at) return -1;
    if (nvt_net_load(path, 64, "vigil-sface", &g_e.net) < 0) {
        retry_at = now + 60;
        return -1;
    }
    const nvt_net_t *n = &g_e.net;
    g_e.in = g_e.out = -1;
    for (int i = 0; i < n->nt; ++i) {
        if (n->t[i].flags & NVT_T_INPUT) g_e.in = i;
        else if (g_e.out < 0) g_e.out = i;
    }
    const nvt_tensor_t *I = g_e.in >= 0 ? &n->t[g_e.in] : NULL, *O = g_e.out >= 0 ? &n->t[g_e.out] : NULL;
    if (!I || !O || I->c != 3 || I->w != EMB_IN || I->h != EMB_IN || I->bytes != 1 || !(I->flags & NVT_T_SIGNED) ||
        (I->flags & NVT_T_YUV) || O->c != FACE_EMB_DIM || O->w != 1 || O->h != 1 || O->bytes != 2 || !(O->scale > 0) ||
        !isfinite(O->scale)) {
        fprintf(stderr, "novatek: %s: not the 112x112 SFace this expects\n", path);
        nvt_net_free(&g_e.net);
        __atomic_store_n(&g_e.failed, 1, __ATOMIC_RELAXED);
        return -1;
    }
    __atomic_store_n(&g_e.loaded, 1, __ATOMIC_RELEASE);
    fprintf(stderr, "novatek: face search model %s, arena %u bytes (allocation %u) at %#lx\n", path, n->arena, n->size,
            (unsigned long)n->pa);
    return 0;
}

static void embed_probe(void);



static long long now_us(void);
static void levels(yunet_level_t lv[3]);

/* VIGIL_FACE_PROBE=<dir>: once the face model is loaded, every .rgb file
 * in <dir> (160x160 planar R, G, B, uint8: nvtnpu-models' person crops as
 * the network takes them) run on its own and its faces logged: the
 * network and the decode checked on this engine against the reference
 * decode, without a camera. Under the look lock. */
static void probe(void)
{
    const char *dir = getenv("VIGIL_FACE_PROBE");
    if (!dir || !*dir) return;
    DIR *dd = opendir(dir);
    if (!dd) return;
    const nvt_tensor_t *in = &g_f.net.t[g_f.in];
    size_t bytes = 3u * FACE_IN * FACE_IN;
    for (struct dirent *e; (e = readdir(dd));) {
        size_t len = strlen(e->d_name);
        if (len < 5 || strcmp(e->d_name + len - 4, ".rgb")) continue;
        char path[512];
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        FILE *f = fopen(path, "rb");
        size_t got = f ? fread(g_f.net.va + in->off, 1, bytes, f) : 0;
        if (f) fclose(f);
        if (got != bytes) continue;
        hd_common_mem_flush_cache(g_f.net.va + in->off, (unsigned)bytes);
        long long t0 = now_us();
        int rc = nvt_engine_run(0, (uint32_t)g_f.net.pa + g_f.net.prog_off, g_f.net.prog_size);
        long long t1 = now_us();
        yunet_level_t lv[3];
        levels(lv);
        yunet_face_t fc[8];
        int nf = rc == 0 ? yunet_decode(lv, 3, FACE_CONF, FACE_NMS, fc, 8) : -1;
        fprintf(stderr, "novatek: face probe: %s: %d face(s), CNN %.2f ms\n", e->d_name, nf, (t1 - t0) / 1000.0);
        for (int i = 0; i < nf; ++i)
            fprintf(stderr, "novatek: face probe:   %.3f  %.2f %.2f %.2f %.2f  eyes %.2f %.2f %.2f %.2f\n",
                    (double)fc[i].score, (double)fc[i].x1, (double)fc[i].y1, (double)fc[i].x2, (double)fc[i].y2,
                    (double)fc[i].kp[0], (double)fc[i].kp[1], (double)fc[i].kp[2], (double)fc[i].kp[3]);
    }
    closedir(dd);
}

/* VIGIL_FACE_DUMP=<dir>: the crops given to the face network kept there as
 * raw NV21 (160x160, ch<N>-<ms>-<k>.nv21), the first 200: to see the crop
 * and its colours. */
static void dump_crop(int ch, int k, const uint8_t *nv21)
{
    static int dumped;
    const char *dir = getenv("VIGIL_FACE_DUMP");
    if (!dir || !*dir || dumped >= 200) return;
    char path[320];
    snprintf(path, sizeof path, "%s/ch%d-%lld-%d.nv21", dir, ch + 1, now_us() / 1000, k);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    if (fwrite(nv21, 1, FACE_IN * FACE_IN * 3 / 2, f) == FACE_IN * FACE_IN * 3 / 2) ++dumped;
    fclose(f);
}

/* The twelve maps as yunet.h reads them. */
static void levels(yunet_level_t lv[3])
{
    const uint8_t *ov = nvt_net_outputs(&g_f.net);
    for (int l = 0; l < 3; ++l) {
        const nvt_tensor_t *T[4];
        for (int k = 0; k < 4; ++k) T[k] = &g_f.net.t[g_f.out[l][k]];
        lv[l] = (yunet_level_t){ (const int16_t *)(ov + T[0]->off),
                                 (const int16_t *)(ov + T[1]->off),
                                 (const int16_t *)(ov + T[2]->off),
                                 (const int16_t *)(ov + T[3]->off),
                                 (int)T[0]->w, (int)T[0]->h, 8 << l,
                                 T[0]->scale, T[1]->scale, T[2]->scale, T[3]->scale };
    }
}

static int face_load(void)
{
    if (g_f.loaded) return 0;
    if (g_f.failed) return -1;
    char path[MODELS_PATH + MODELS_FILE];
    if (face_model_path(path, sizeof path) < 0) return -1;     /* not there (yet): asked again next look */
    if (nvt_net_load(path, FACE_TAIL, "vigil-face", &g_f.net) < 0) {
        __atomic_store_n(&g_f.failed, 1, __ATOMIC_RELAXED);
        return -1;
    }
    /* the network this expects: 160x160 planar R, G, B (the image mode) in,
     * twelve int16 maps out by name, each at the input's size over its stride */
    static const char *const kind[4] = { "cls", "obj", "bbox", "kps" };
    static const unsigned ch[4] = { 1, 1, 4, 10 };
    const nvt_net_t *n = &g_f.net;
    int ok = 0;
    for (int i = 0; i < n->nt; ++i)
        if (n->t[i].flags & 1) {
            g_f.in = i;
            ok = n->t[i].c == 3 && n->t[i].w == FACE_IN && n->t[i].h == FACE_IN && n->t[i].bytes == 1 &&
                 (n->t[i].flags & 4);
        }
    for (int l = 0; ok && l < 3; ++l)
        for (int k = 0; ok && k < 4; ++k) {
            char name[16];
            snprintf(name, sizeof name, "%s_%d", kind[k], 8 << l);
            int t = nvt_net_named(n, name);
            const nvt_tensor_t *T = t >= 0 ? &n->t[t] : NULL;
            ok = T && T->c == ch[k] && T->bytes == 2 && T->w == FACE_IN >> (3 + l) && T->h == FACE_IN >> (3 + l) &&
                 T->scale > 0 && isfinite(T->scale);
            g_f.out[l][k] = t;
        }
    if (!ok) {
        fprintf(stderr, "novatek: %s: not the 160x160 YuNet this expects\n", path);
        nvt_net_free(&g_f.net);
        __atomic_store_n(&g_f.failed, 1, __ATOMIC_RELAXED);
        return -1;
    }
    __atomic_store_n(&g_f.loaded, 1, __ATOMIC_RELEASE);
    fprintf(stderr, "novatek: face model %s, %u bytes at %#lx\n", path, n->arena, (unsigned long)n->pa);
    probe();
    if (getenv("VIGIL_EMBED_PROBE") && embed_load() == 0) embed_probe();
    return 0;
}

/* ---- the cropper: a videoproc device, its output 160x160 YUV420 ---- */

static HD_PATH_ID g_fproc;
static int        g_fproc_open;
static HD_COMMON_MEM_VB_BLK g_fout_blk = HD_COMMON_MEM_VB_INVALID_BLK;
static UINTPTR    g_fout_pa;
static UINT32     g_fout_size;
static const uint8_t *g_fout_va;

static int fproc_ready(void)
{
    if (g_fproc_open) return 0;
    if (hd_videoproc_open(HD_VIDEOPROC_IN(FACE_PROC_DEV, 0), HD_VIDEOPROC_OUT(FACE_PROC_DEV, 0), &g_fproc) != HD_OK)
        return -1;
    HD_VIDEOPROC_DEV_CONFIG pc;
    memset(&pc, 0, sizeof pc);
    pc.data_pool[0].mode = HD_VIDEOPROC_POOL_ENABLE;
    pc.data_pool[0].counts = HD_VIDEOPROC_SET_COUNT(1, 0);
    pc.data_pool[1].mode = HD_VIDEOPROC_POOL_DISABLE;
    pc.data_pool[2].mode = HD_VIDEOPROC_POOL_DISABLE;
    pc.data_pool[3].mode = HD_VIDEOPROC_POOL_DISABLE;
    HD_VIDEOPROC_OUT po;
    memset(&po, 0, sizeof po);
    po.rect = (HD_URECT){ 0, 0, FACE_IN, FACE_IN };
    po.bg = (HD_DIM){ FACE_IN, FACE_IN };
    po.pxlfmt = HD_VIDEO_PXLFMT_YUV420;
    po.dir = HD_VIDEO_DIR_NONE;
    HD_VIDEO_FRAME t;
    memset(&t, 0, sizeof t);
    t.sign = MAKEFOURCC('V', 'F', 'R', 'M');
    t.pxlfmt = HD_VIDEO_PXLFMT_YUV420;
    t.dim = (HD_DIM){ FACE_IN, FACE_IN };
    g_fout_size = hd_common_mem_calc_buf_size(&t);
    if (hd_videoproc_set(g_fproc, HD_VIDEOPROC_PARAM_DEV_CONFIG, &pc) != HD_OK ||
        hd_videoproc_set(g_fproc, HD_VIDEOPROC_PARAM_OUT, &po) != HD_OK || !g_fout_size) {
        hd_videoproc_close(g_fproc);
        return -1;
    }
    g_fout_blk = hd_common_mem_get_block(HD_COMMON_MEM_USER_BLK, g_fout_size, DDR_ID0);
    g_fout_pa = g_fout_blk != HD_COMMON_MEM_VB_INVALID_BLK ? hd_common_mem_blk2pa(g_fout_blk) : 0;
    g_fout_va = g_fout_pa ? hd_common_mem_mmap(HD_COMMON_MEM_MEM_TYPE_NONCACHE, g_fout_pa, g_fout_size) : NULL;
    if (!g_fout_va) {
        if (g_fout_blk != HD_COMMON_MEM_VB_INVALID_BLK) hd_common_mem_release_block(g_fout_blk);
        g_fout_blk = HD_COMMON_MEM_VB_INVALID_BLK;
        hd_videoproc_close(g_fproc);
        return -1;
    }
    g_fproc_open = 1;
    return 0;
}

/* The square x, y, side (the picture's pixels) of `dec` scaled to 160x160
 * into *out (the cropper's block); r: the window it cut (x, y, w, h: on
 * even pixels, inside the picture). 0, -1. */
static int crop(const HD_VIDEO_FRAME *dec, int x, int y, int side, HD_VIDEO_FRAME *out, int r[4])
{
    if (fproc_ready() < 0) return -1;
    unsigned bw = (unsigned)dec->reserved[0], bh = (unsigned)dec->reserved[1];
    if (!bw || !bh || bw >= 0x10000) {
        bw = dec->dim.w;
        bh = dec->dim.h;
    }
    /* the scaler's windows start and run on even pixels (4:2:0) */
    int cx = x & ~1, cy = y & ~1, cw = (side + (x & 1)) & ~1, ch = (side + (y & 1)) & ~1;
    /* A window under the scaler's least it enlarges itself from its corner
     * ("src_crop resized to the minimum" in the kernel's log), and the
     * faces would map back through the wrong one: the least, about the
     * same centre, inside the picture. */
    if (cw < FACE_CROP_MIN) {
        cx -= ((FACE_CROP_MIN - cw) / 2) & ~1;
        cw = FACE_CROP_MIN;
        if (cx + cw > (int)dec->dim.w) cx = ((int)dec->dim.w - cw) & ~1;
        if (cx < 0) cx = 0;
    }
    if (ch < FACE_CROP_MIN) {
        cy -= ((FACE_CROP_MIN - ch) / 2) & ~1;
        ch = FACE_CROP_MIN;
        if (cy + ch > (int)dec->dim.h) cy = ((int)dec->dim.h - ch) & ~1;
        if (cy < 0) cy = 0;
    }
    if (cx + cw > (int)dec->dim.w) cw = ((int)dec->dim.w - cx) & ~1;
    if (cy + ch > (int)dec->dim.h) ch = ((int)dec->dim.h - cy) & ~1;
    if (cx < 0 || cy < 0 || cw < FACE_CROP_MIN || ch < FACE_CROP_MIN) return -1;
    HD_VIDEOPROC_IN pin;
    memset(&pin, 0, sizeof pin);
    pin.dim = (HD_DIM){ bw, bh };
    pin.pxlfmt = dec->pxlfmt;
    pin.dir = HD_VIDEO_DIR_NONE;
    HD_VIDEOPROC_CROP cr;
    memset(&cr, 0, sizeof cr);
    cr.mode = HD_CROP_ON;
    cr.win.coord = (HD_DIM){ bw, bh };
    cr.win.rect = (HD_IRECT){ cx, cy, (UINT32)cw, (UINT32)ch };
    if (hd_videoproc_set(g_fproc, HD_VIDEOPROC_PARAM_IN, &pin) != HD_OK ||
        hd_videoproc_set(g_fproc, HD_VIDEOPROC_PARAM_IN_CROP, &cr) != HD_OK)
        return -1;
    HD_VIDEO_FRAME o;
    memset(&o, 0, sizeof o);
    o.sign = MAKEFOURCC('V', 'F', 'R', 'M');
    o.ddr_id = DDR_ID0;
    o.pxlfmt = HD_VIDEO_PXLFMT_YUV420;
    o.dim = (HD_DIM){ FACE_IN, FACE_IN };
    o.phy_addr[0] = g_fout_pa;
    o.blk = g_fout_blk;
    HD_VIDEO_FRAME in = *dec;
    if (hd_videoproc_push_in_buf(g_fproc, &in, &o, 500) != HD_OK) return -1;
    memset(&o, 0, sizeof o);
    if (hd_videoproc_pull_out_buf(g_fproc, &o, 500) != HD_OK || o.phy_addr[0] != g_fout_pa) return -1;
    if (!o.phy_addr[1]) o.phy_addr[1] = g_fout_pa + (UINTPTR)(o.loff[0] ? o.loff[0] : FACE_IN) * FACE_IN;
    unsigned ys = o.loff[0] ? o.loff[0] : FACE_IN, cs = o.loff[1] ? o.loff[1] : FACE_IN;
    if (ys < FACE_IN || cs < FACE_IN || o.phy_addr[1] < g_fout_pa ||
        (uint64_t)(o.phy_addr[1] - g_fout_pa) + (uint64_t)cs * (FACE_IN / 2) > g_fout_size ||
        (uint64_t)ys * FACE_IN > g_fout_size)
        return -1;
    *out = o;
    r[0] = cx, r[1] = cy, r[2] = cw, r[3] = ch;
    return 0;
}

static uint64_t upd(uint32_t reg, uint32_t val)
{
    return (uint64_t)8 << 60 | (uint64_t)0xF << 44 | (uint64_t)reg << 32 | val;
}

/* NUE2: the crop (YUV 4:2:0, Cr first) into the face network's input,
 * planar uint8 R, G, B, no mean; the same list as the detector's
 * (nvt_detect.c's nue2_list) at 160x160. Its length in bytes. */
static uint32_t nue2_face_list(const HD_VIDEO_FRAME *f)
{
    uint64_t l[24];
    int n = 0;
    uint32_t in = (uint32_t)g_f.net.pa + g_f.net.t[g_f.in].off, plane = FACE_IN * FACE_IN;
    l[n++] = upd(0x008, (uint32_t)f->phy_addr[0]);
    l[n++] = upd(0x00C, (uint32_t)f->phy_addr[1]);
    l[n++] = upd(0x010, 0);
    l[n++] = upd(0x018, in);
    l[n++] = upd(0x01C, in + plane);
    l[n++] = upd(0x020, in + 2 * plane);
    l[n++] = upd(0x004, 1u | 1u << 21);         /* YUV to RGB, NV21 (YUV mode 1) */
    l[n++] = upd(0x024, f->loff[0] ? f->loff[0] : FACE_IN);
    l[n++] = upd(0x028, f->loff[1] ? f->loff[1] : FACE_IN);
    l[n++] = upd(0x030, FACE_IN);
    l[n++] = upd(0x034, FACE_IN);
    l[n++] = upd(0x038, FACE_IN);
    l[n++] = upd(0x044, FACE_IN | FACE_IN << 16);
    l[n++] = upd(0x058, FACE_IN | FACE_IN << 16);
    l[n++] = upd(0x048, 0);
    l[n++] = upd(0x04C, 0);
    l[n++] = upd(0x050, 0);
    l[n++] = upd(0x054, 0);
    l[n++] = upd(0x05C, 0x00010001);
    l[n++] = upd(0x060, 0);
    l[n++] = 0;
    memcpy(g_f.net.va + g_f.net.tail_off, l, (size_t)n * 8);
    hd_common_mem_flush_cache(g_f.net.va + g_f.net.tail_off, (unsigned)n * 8);
    return (uint32_t)n * 8;
}

/* ---- the last look's pictures, for hal_det_still ---- */

#define CROP_BYTES (FACE_IN * FACE_IN * 3 / 2)

static struct {
    int              valid, ch;
    nvt_face_frame_t frame;
    int              crop_of[HAL_DET_OBJS];     /* per out->obj: its crop, -1 none */
    float            box[HAL_DET_OBJS][4];      /* the face in its crop's pixels */
    float            fbox[HAL_DET_OBJS][4];     /* ... and in the picture's fractions */
    float            kp[HAL_DET_OBJS][10];      /* its landmarks in its crop's pixels (face search's alignment) */
    uint8_t          crop[FACE_CROPS][CROP_BYTES];  /* Y, then V and U interleaved, Cr first */
} g_shot;

void nvt_face_forget(void) { g_shot.valid = 0; }

static long long now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

static float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

int nvt_face_stage(int ch, const HD_VIDEO_FRAME *pic, const yolo_det_t *det, int n, int iw, int ih,
                   const nvt_face_frame_t *frame, hal_det_result_t *out)
{
    if (face_load() < 0) return -1;
    const int pw = (int)pic->dim.w, ph = (int)pic->dim.h;
    /* the persons, in the picture's pixels, biggest first */
    struct { float x1, y1, x2, y2, area; } P[HAL_DET_OBJS];
    int np = 0;
    for (int i = 0; i < n && np < HAL_DET_OBJS; ++i) {
        if (det[i].cls < 0 || det[i].cls >= YOLO_CLASSES || yolo_classes[det[i].cls].kind != HAL_DET_PERSON) continue;
        float x1 = det[i].x1 / (float)iw * pw, y1 = det[i].y1 / (float)ih * ph;
        float x2 = det[i].x2 / (float)iw * pw, y2 = det[i].y2 / (float)ih * ph;
        if (y2 - y1 < FACE_MIN_PX) continue;
        int k = np++;
        while (k > 0 && P[k - 1].area < (x2 - x1) * (y2 - y1)) {
            P[k] = P[k - 1];
            --k;
        }
        P[k].x1 = x1, P[k].y1 = y1, P[k].x2 = x2, P[k].y2 = y2, P[k].area = (x2 - x1) * (y2 - y1);
    }
    if (np > FACE_CROPS) np = FACE_CROPS;
    if (!np) return 0;
    long long t0 = now_us();
    g_shot.valid = 0;
    g_shot.ch = ch;
    /* no frame this look (its mapping refused): none, not the last look's,
     * whose buffer the scaler has written over since */
    if (frame) g_shot.frame = *frame;
    else memset(&g_shot.frame, 0, sizeof g_shot.frame);
    for (int i = 0; i < HAL_DET_OBJS; ++i) g_shot.crop_of[i] = -1;
    int first = out->n, ran = 0;
    for (int p = 0; p < np; ++p) {
        int cx, cy, side;
        yunet_head_crop(P[p].x1, P[p].y1, P[p].x2, P[p].y2, pw, ph, &cx, &cy, &side);
        if (side < FACE_MIN_SIDE) continue;
        HD_VIDEO_FRAME c;
        int win[4];
        if (crop(pic, cx, cy, side, &c, win) < 0) continue;
        uint32_t ll = nue2_face_list(&c);
        if (nvt_engine_run(2, (uint32_t)g_f.net.pa + g_f.net.tail_off, ll) < 0 ||
            nvt_engine_run(0, (uint32_t)g_f.net.pa + g_f.net.prog_off, g_f.net.prog_size) < 0)
            continue;
        ++ran;
        yunet_level_t lv[3];
        levels(lv);
        yunet_face_t f[8];
        int nf = yunet_decode(lv, 3, FACE_CONF, FACE_NMS, f, 8);
        /* the crop's square as the scaler cut it (even), its 160 pixels */
        float sx = (float)win[2] / FACE_IN, sy = (float)win[3] / FACE_IN, ox = (float)win[0], oy = (float)win[1];
        int kept_crop = 0;
        for (int i = 0; i < nf && out->n < HAL_DET_OBJS; ++i) {
            float x1 = ox + f[i].x1 * sx, y1 = oy + f[i].y1 * sy, x2 = ox + f[i].x2 * sx, y2 = oy + f[i].y2 * sy;
            /* found on another person's crop too (they overlap): the better kept */
            int dup = -1;
            for (int j = first; j < out->n; ++j) {
                const hal_det_obj_t *o = &out->obj[j];
                if (o->kind != HAL_DET_FACE) continue;
                yolo_det_t a = { x1, y1, x2, y2, 0, 0 },
                           b = { o->x * pw, o->y * ph, (o->x + o->w) * pw, (o->y + o->h) * ph, 0, 0 };
                if (yolo_iou(&a, &b) > FACE_NMS) dup = j;
            }
            int score = (int)(f[i].score * 100.f + 0.5f);
            if (dup >= 0 && out->obj[dup].score >= score) continue;
            hal_det_obj_t *o = dup >= 0 ? &out->obj[dup] : &out->obj[out->n++];
            memset(o, 0, sizeof *o);
            o->kind = HAL_DET_FACE;
            o->score = score;
            o->x = clamp01(x1 / pw);
            o->y = clamp01(y1 / ph);
            o->w = clamp01(x2 / pw) - o->x;
            o->h = clamp01(y2 / ph) - o->y;
            for (int k = 0; k < 10; ++k)
                o->kp[k] = k & 1 ? clamp01((oy + f[i].kp[k] * sy) / ph) : clamp01((ox + f[i].kp[k] * sx) / pw);
            snprintf(o->label, sizeof o->label, "face");
            int idx = (int)(o - out->obj);
            g_shot.crop_of[idx] = p;
            g_shot.box[idx][0] = f[i].x1, g_shot.box[idx][1] = f[i].y1;
            g_shot.box[idx][2] = f[i].x2 - f[i].x1, g_shot.box[idx][3] = f[i].y2 - f[i].y1;
            memcpy(g_shot.kp[idx], f[i].kp, sizeof g_shot.kp[idx]);
            kept_crop = 1;
        }
        if (kept_crop || getenv("VIGIL_FACE_DUMP")) {
            /* the crop kept for its picture: the next person's overwrites the block */
            unsigned ys = c.loff[0] ? c.loff[0] : FACE_IN, cs = c.loff[1] ? c.loff[1] : FACE_IN;
            const uint8_t *yp = g_fout_va, *cp = g_fout_va + (c.phy_addr[1] - g_fout_pa);
            uint8_t *d = g_shot.crop[p];
            for (int r = 0; r < FACE_IN; ++r) memcpy(d + r * FACE_IN, yp + (size_t)r * ys, FACE_IN);
            for (int r = 0; r < FACE_IN / 2; ++r)
                memcpy(d + FACE_IN * FACE_IN + r * FACE_IN, cp + (size_t)r * cs, FACE_IN);
            dump_crop(ch, p, d);
        }
    }
    for (int j = first; j < out->n; ++j) {
        g_shot.fbox[j][0] = out->obj[j].x, g_shot.fbox[j][1] = out->obj[j].y;
        g_shot.fbox[j][2] = out->obj[j].w, g_shot.fbox[j][3] = out->obj[j].h;
    }
    g_shot.valid = out->n > first;
    int us = (int)(now_us() - t0);
    if (ran) {
        unsigned was = __atomic_load_n(&g_f.stage_us, __ATOMIC_RELAXED);
        __atomic_store_n(&g_f.stage_us, was ? (unsigned)((was * 7 + (unsigned)us) / 8) : (unsigned)us,
                         __ATOMIC_RELAXED);
    }
    return ran ? us : 0;
}

/* Bilinear sample of plane p (w x h, stride s) at x, y; `edge` outside. */
static inline float sample(const uint8_t *p, int w, int h, unsigned s, float x, float y, float edge)
{
    if (x < 0 || y < 0 || x > w - 1 || y > h - 1) return edge;
    int x0 = (int)x, y0 = (int)y, x1 = x0 + 1 < w ? x0 + 1 : x0, y1 = y0 + 1 < h ? y0 + 1 : y0;
    float fx = x - x0, fy = y - y0;
    float a = p[(size_t)y0 * s + x0], b = p[(size_t)y0 * s + x1], c = p[(size_t)y1 * s + x0], d = p[(size_t)y1 * s + x1];
    return (a + (b - a) * fx) + ((c + (d - c) * fx) - (a + (b - a) * fx)) * fy;
}

static inline int8_t s8(float v)
{
    int i = (int)lrintf(v) - 128;
    return (int8_t)(i < -128 ? -128 : i > 127 ? 127 : i);
}

/* VIGIL_EMBED_PROBE=<dir>: once face search's model is loaded, every .rgb
 * file in <dir> (112x112 planar R, G, B, uint8: an aligned face as
 * nvtnpu-models' sface_crops.py makes them) run on its own and its
 * embedding logged with the run's time: the network checked on this
 * engine against its FP32 reference, without a camera. Under the look
 * lock. */
static void embed_probe(void)
{
    const char *dir = getenv("VIGIL_EMBED_PROBE");
    DIR *d = dir ? opendir(dir) : NULL;
    if (!d) return;
    struct dirent *e;
    size_t bytes = 3u * EMB_IN * EMB_IN;
    uint8_t *buf = malloc(bytes);
    while (buf && (e = readdir(d)) != NULL) {
        size_t l = strlen(e->d_name);
        if (l < 5 || strcmp(e->d_name + l - 4, ".rgb")) continue;
        char p[512];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        FILE *f = fopen(p, "rb");
        size_t got = f ? fread(buf, 1, bytes, f) : 0;
        if (f) fclose(f);
        if (got != bytes) continue;
        int8_t *in = (int8_t *)nvt_net_in(&g_e.net, g_e.in);
        for (size_t i = 0; i < bytes; ++i) in[i] = (int8_t)((int)buf[i] - 128);
        long long t0 = now_us();
        int rc = nvt_net_run(&g_e.net);
        unsigned us = (unsigned)(now_us() - t0);
        if (rc < 0) {
            fprintf(stderr, "novatek: embed probe %s: the run failed\n", e->d_name);
            continue;
        }
        /* the embedding beside it, <name>.emb (128 int16, the output's
         * scale in the log): a log line holds a quarter of it */
        const int16_t *o = nvt_net_out(&g_e.net, g_e.out);
        snprintf(p, sizeof p, "%s/%.*s.emb", dir, (int)(l - 4), e->d_name);
        f = fopen(p, "wb");
        int saved = f && fwrite(o, sizeof *o, FACE_EMB_DIM, f) == FACE_EMB_DIM;
        if (f) fclose(f);
        fprintf(stderr, "novatek: embed probe %s: %u us, scale %g%s\n", e->d_name, us, (double)g_e.net.t[g_e.out].scale,
                saved ? ", saved" : "");
    }
    free(buf);
    closedir(d);
}

int nvt_face_embed(int ch, int obj, float out[HAL_FACE_EMB], char *why, size_t cap)
{
    if (!g_shot.valid || g_shot.ch != ch || obj < 0 || obj >= HAL_DET_OBJS || g_shot.crop_of[obj] < 0) {
        snprintf(why, cap, "the look is gone");
        return -1;
    }
    if (embed_load() < 0) {
        snprintf(why, cap, g_e.failed ? "the face search model is not one this runs (see the log)"
                                      : "the face search model could not be loaded now (its memory, or no file)");
        return -1;
    }
    long long t0 = now_us();
    /* the template's similarity, in the crop's pixels: the crop is the
     * scaler's cut of the decoded picture at its full size (a 160x160 head
     * square, faces 17 to 82 pixels wide in it), so nothing is lost there
     * that a warp from the picture would keep */
    float m[6];
    if (face_align_fit(g_shot.kp[obj], m) < 0) {
        snprintf(why, cap, "its landmarks are all in one place");
        return -1;
    }
    float a = m[0], b = m[3], tx = m[2], ty = m[5], d = a * a + b * b;
    if (!(d > 1e-9f)) {
        snprintf(why, cap, "its landmarks are all in one place");
        return -1;
    }
    const uint8_t *Y = g_shot.crop[g_shot.crop_of[obj]], *VU = Y + FACE_IN * FACE_IN;
    int8_t *R = (int8_t *)nvt_net_in(&g_e.net, g_e.in), *G = R + EMB_IN * EMB_IN, *B = G + EMB_IN * EMB_IN;
    for (int v = 0; v < EMB_IN; ++v)
        for (int u = 0; u < EMB_IN; ++u) {
            /* the template's pixel back into the crop: the inverse similarity */
            float du = u - tx, dv = v - ty;
            float x = (a * du + b * dv) / d, y = (-b * du + a * dv) / d;
            size_t o = (size_t)v * EMB_IN + u;
            if (x < 0 || y < 0 || x > FACE_IN - 1 || y > FACE_IN - 1) {
                R[o] = G[o] = B[o] = -128;      /* outside the picture: black, as the reference */
                continue;
            }
            /* 4:2:0, Cr first; the decoder's video range to full-range RGB (BT.601) */
            float yy = (sample(Y, FACE_IN, FACE_IN, FACE_IN, x, y, 16) - 16) * 1.164f;
            /* the chroma, interleaved (V at even bytes, U at odd): its nearest sample */
            float xc = x / 2 - 0.25f, yc = y / 2 - 0.25f;
            if (xc < 0) xc = 0;
            if (yc < 0) yc = 0;
            int cx0 = (int)xc, cy0 = (int)yc;
            if (cx0 > FACE_IN / 2 - 1) cx0 = FACE_IN / 2 - 1;
            if (cy0 > FACE_IN / 2 - 1) cy0 = FACE_IN / 2 - 1;
            float V = VU[(size_t)cy0 * FACE_IN + 2 * cx0] - 128.f, U = VU[(size_t)cy0 * FACE_IN + 2 * cx0 + 1] - 128.f;
            R[o] = s8(yy + 1.596f * V);
            G[o] = s8(yy - 0.392f * U - 0.813f * V);
            B[o] = s8(yy + 2.017f * U);
        }
    if (nvt_net_run(&g_e.net) < 0) {
        snprintf(why, cap, "the engine failed");
        return -1;
    }
    const int16_t *e = nvt_net_out(&g_e.net, g_e.out);
    float sc = g_e.net.t[g_e.out].scale;
    for (int i = 0; i < FACE_EMB_DIM && i < HAL_FACE_EMB; ++i) out[i] = e[i] * sc;
    unsigned us = (unsigned)(now_us() - t0), was = __atomic_load_n(&g_e.us, __ATOMIC_RELAXED);
    __atomic_store_n(&g_e.us, was ? (was * 7 + us) / 8 : us, __ATOMIC_RELAXED);
    static int told;
    if (told < 3) {
        ++told;
        fprintf(stderr, "novatek: CH%d face search: a face aligned and run in %u us\n", ch + 1, us);
    }
    return 0;
}

/* ---- a picture given (face search by a picture: hal_det_face_embed_pic) ----
 *
 * The CPU's work, the engine's networks: the picture (XRGB, decoded by the
 * caller) scaled into YuNet's 160x160 input by the CPU (no scaler: the
 * picture is in user memory, not an HDAL block), the largest face found,
 * then found again on a square around it for its landmarks at a scale
 * the network likes, aligned on them from the picture itself and run
 * through SFace. */

static inline float px_at(const uint32_t *px, int w, int h, float x, float y, int sh)
{
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x > w - 1) x = (float)(w - 1);
    if (y > h - 1) y = (float)(h - 1);
    int x0 = (int)x, y0 = (int)y, x1 = x0 + 1 < w ? x0 + 1 : x0, y1 = y0 + 1 < h ? y0 + 1 : y0;
    float fx = x - x0, fy = y - y0;
    float a = (float)(px[(size_t)y0 * w + x0] >> sh & 255), b = (float)(px[(size_t)y0 * w + x1] >> sh & 255);
    float c = (float)(px[(size_t)y1 * w + x0] >> sh & 255), d = (float)(px[(size_t)y1 * w + x1] >> sh & 255);
    return (a + (b - a) * fx) + ((c + (d - c) * fx) - (a + (b - a) * fx)) * fy;
}

/* YuNet on the square (sx, sy, side) of the picture: its faces in the
 * picture's pixels, the largest first. How many (0..max), -1 the engine. */
static int faces_in(const uint32_t *px, int w, int h, float sx, float sy, float side, yunet_face_t *f, int max)
{
    uint8_t *R = g_f.net.va + g_f.net.t[g_f.in].off, *G = R + FACE_IN * FACE_IN, *B = G + FACE_IN * FACE_IN;
    float k = side / FACE_IN;
    for (int v = 0; v < FACE_IN; ++v)
        for (int u = 0; u < FACE_IN; ++u) {
            float x = sx + (u + 0.5f) * k - 0.5f, y = sy + (v + 0.5f) * k - 0.5f;
            size_t o = (size_t)v * FACE_IN + u;
            if (x < -0.5f || y < -0.5f || x > w - 0.5f || y > h - 0.5f) {
                R[o] = G[o] = B[o] = 0;     /* past the picture: black, as a letterbox */
                continue;
            }
            R[o] = (uint8_t)lrintf(px_at(px, w, h, x, y, 16));
            G[o] = (uint8_t)lrintf(px_at(px, w, h, x, y, 8));
            B[o] = (uint8_t)lrintf(px_at(px, w, h, x, y, 0));
        }
    hd_common_mem_flush_cache(R, 3u * FACE_IN * FACE_IN);
    if (nvt_engine_run(0, (uint32_t)g_f.net.pa + g_f.net.prog_off, g_f.net.prog_size) < 0) return -1;
    yunet_level_t lv[3];
    levels(lv);
    int n = yunet_decode(lv, 3, FACE_CONF, FACE_NMS, f, max);
    for (int i = 0; i < n; ++i) {
        f[i].x1 = sx + f[i].x1 * k, f[i].y1 = sy + f[i].y1 * k;
        f[i].x2 = sx + f[i].x2 * k, f[i].y2 = sy + f[i].y2 * k;
        for (int j = 0; j < 10; ++j) f[i].kp[j] = (j & 1 ? sy : sx) + f[i].kp[j] * k;
    }
    /* the largest first */
    for (int i = 1; i < n; ++i)
        for (int j = i; j > 0 && (f[j].x2 - f[j].x1) * (f[j].y2 - f[j].y1) > (f[j - 1].x2 - f[j - 1].x1) * (f[j - 1].y2 - f[j - 1].y1); --j) {
            yunet_face_t t = f[j];
            f[j] = f[j - 1];
            f[j - 1] = t;
        }
    return n;
}

int nvt_face_embed_rgb(const uint32_t *px, int w, int h, float out[HAL_FACE_EMB], char *why, size_t cap)
{
    if (!px || w < 16 || h < 16) {
        snprintf(why, cap, "the picture is too small");
        return -1;
    }
    if (face_load() < 0) {
        snprintf(why, cap, "no face detection model (yunet) to find the face with");
        return -1;
    }
    long long t0 = now_us();
    yunet_face_t f[8];
    /* the whole picture, letterboxed into the square; where that finds
     * none, squares of its height, then of a half, a third and a quarter
     * of it, half a square apart: a face in a camera's whole picture is a
     * few pixels of the 160, under what YuNet finds (a 360-pixel face
     * pasted into a 2560x1440 snapshot was found at a quarter, 0.45 s) */
    float side = (float)(w > h ? w : h);
    int n = faces_in(px, w, h, (w - side) / 2, (h - side) / 2, side, f, 8);
    for (int level = 1; n == 0 && level <= 4; ++level) {
        float sq = (float)(w < h ? w : h) / (float)level;
        if (sq < FACE_IN) break;
        for (float y = 0; n == 0 && y + sq <= h + 0.5f; y += sq / 2)
            for (float x = 0; n == 0 && x + sq <= w + 0.5f; x += sq / 2) {
                n = faces_in(px, w, h, x, y, sq, f, 8);
                if (n > 0) side = sq;
            }
    }
    if (n < 0) {
        snprintf(why, cap, "the engine failed");
        return -1;
    }
    if (!n) {
        snprintf(why, cap, "no face found in that picture");
        return -1;
    }
    /* again on a square around it, the face a third of it (as yunet_head_crop's
     * heads are): its box and landmarks where the network reads them best */
    float fw = f[0].x2 - f[0].x1, fh = f[0].y2 - f[0].y1, cx = (f[0].x1 + f[0].x2) / 2, cy = (f[0].y1 + f[0].y2) / 2;
    float s2 = 3 * (fw > fh ? fw : fh);
    if (s2 < side) {
        yunet_face_t g[8];
        int m = faces_in(px, w, h, cx - s2 / 2, cy - s2 / 2, s2, g, 8);
        int best = -1;
        float bd = 0;
        for (int i = 0; i < m; ++i) {
            float dx = (g[i].x1 + g[i].x2) / 2 - cx, dy = (g[i].y1 + g[i].y2) / 2 - cy, d = dx * dx + dy * dy;
            if (best < 0 || d < bd) best = i, bd = d;
        }
        if (best >= 0) f[0] = g[best];
    }
    if (embed_load() < 0) {
        snprintf(why, cap, g_e.failed ? "the face search model is not one this runs (see the log)"
                                      : "the face search model could not be loaded now (its memory, or no file)");
        return -1;
    }
    float m[6];
    if (face_align_fit(f[0].kp, m) < 0) {
        snprintf(why, cap, "its landmarks are all in one place");
        return -1;
    }
    float a = m[0], b = m[3], tx = m[2], ty = m[5], d = a * a + b * b;
    if (!(d > 1e-9f)) {
        snprintf(why, cap, "its landmarks are all in one place");
        return -1;
    }
    int8_t *R = (int8_t *)nvt_net_in(&g_e.net, g_e.in), *G = R + EMB_IN * EMB_IN, *B = G + EMB_IN * EMB_IN;
    for (int v = 0; v < EMB_IN; ++v)
        for (int u = 0; u < EMB_IN; ++u) {
            float du = u - tx, dv = v - ty;
            float x = (a * du + b * dv) / d, y = (-b * du + a * dv) / d;
            size_t o = (size_t)v * EMB_IN + u;
            if (x < 0 || y < 0 || x > w - 1 || y > h - 1) {
                R[o] = G[o] = B[o] = -128;
                continue;
            }
            R[o] = s8(px_at(px, w, h, x, y, 16));
            G[o] = s8(px_at(px, w, h, x, y, 8));
            B[o] = s8(px_at(px, w, h, x, y, 0));
        }
    if (nvt_net_run(&g_e.net) < 0) {
        snprintf(why, cap, "the engine failed");
        return -1;
    }
    const int16_t *e = nvt_net_out(&g_e.net, g_e.out);
    float sc = g_e.net.t[g_e.out].scale;
    for (int i = 0; i < FACE_EMB_DIM && i < HAL_FACE_EMB; ++i) out[i] = e[i] * sc;
    fprintf(stderr, "novatek: face search by a picture: %dx%d, a %.0fx%.0f face (%.2f), found, aligned and run in %lld us\n",
            w, h, (double)(f[0].x2 - f[0].x1), (double)(f[0].y2 - f[0].y1), (double)f[0].score, now_us() - t0);
    return 0;
}

/* w x h of `y` (stride ys) and its Cr-first chroma (stride cs) as a
 * hal_pic_t of planes, video range as the decoder gave it. */
static int to_pic(const uint8_t *y, const uint8_t *vu, unsigned w, unsigned h, unsigned ys, unsigned cs, hal_pic_t *pic)
{
    uint8_t *b = malloc((size_t)w * h * 3 / 2);
    if (!b) return -1;
    uint8_t *u = b + (size_t)w * h, *v = u + (size_t)(w / 2) * (h / 2);
    for (unsigned r = 0; r < h; ++r) memcpy(b + (size_t)r * w, y + (size_t)r * ys, w);
    for (unsigned r = 0; r < h / 2; ++r) {
        const uint8_t *s = vu + (size_t)r * cs;
        for (unsigned i = 0; i < w / 2; ++i) {
            v[(size_t)r * (w / 2) + i] = s[2 * i];
            u[(size_t)r * (w / 2) + i] = s[2 * i + 1];
        }
    }
    *pic = (hal_pic_t){ b, u, v, w, h, w, w / 2 };
    return 0;
}

int nvt_face_still(int ch, int obj, int which, hal_pic_t *pic, int box[4])
{
    if (!g_shot.valid || g_shot.ch != ch || obj < 0 || obj >= HAL_DET_OBJS || g_shot.crop_of[obj] < 0 || !pic)
        return -1;
    if (which == HAL_DET_STILL_CROP) {
        const uint8_t *c = g_shot.crop[g_shot.crop_of[obj]];
        if (to_pic(c, c + FACE_IN * FACE_IN, FACE_IN, FACE_IN, FACE_IN, FACE_IN, pic) < 0) return -1;
        if (box)
            for (int k = 0; k < 4; ++k) box[k] = (int)(g_shot.box[obj][k] + 0.5f);
        return 0;
    }
    const nvt_face_frame_t *f = &g_shot.frame;
    if (!f->y || !f->vu || !f->w || !f->h) return -1;
    if (to_pic(f->y, f->vu, f->w, f->h, f->ys, f->cs, pic) < 0) return -1;
    if (box) {
        const float *b = g_shot.fbox[obj];
        box[0] = (int)(b[0] * f->w + 0.5f), box[1] = (int)(b[1] * f->h + 0.5f);
        box[2] = (int)(b[2] * f->w + 0.5f), box[3] = (int)(b[3] * f->h + 0.5f);
    }
    return 0;
}

void nvt_face_shutdown(void)
{
    g_shot.valid = 0;
    if (g_fproc_open) {
        hd_videoproc_close(g_fproc);
        g_fproc_open = 0;
    }
    if (g_fout_va) hd_common_mem_munmap((void *)g_fout_va, g_fout_size);
    g_fout_va = NULL;
    if (g_fout_blk != HD_COMMON_MEM_VB_INVALID_BLK) hd_common_mem_release_block(g_fout_blk);
    g_fout_blk = HD_COMMON_MEM_VB_INVALID_BLK;
    if (g_f.loaded) {
        nvt_net_free(&g_f.net);
        g_f.loaded = 0;
    }
    if (g_e.loaded) {
        nvt_net_free(&g_e.net);
        g_e.loaded = 0;
    }
}
