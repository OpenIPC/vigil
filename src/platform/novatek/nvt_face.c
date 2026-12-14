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
 * The model is loaded the way nvt_detect.c loads the detector's (one HDAL
 * allocation, the program relocated, FORMAT.md): face_net_load has the
 * shape of OpenIPC/vigil#88's nvt_net_load, which replaces it when that
 * lands. Where the file is comes from models_path (models.h): the user's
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

#include "models.h"
#include "yunet.h"

#define FACE_MODEL      "yunet-160x160.nvtm"
#define FACE_IN         160                     /* the network's input, square */
#define FACE_PROC_DEV   122                     /* the videoproc device that crops for faces (#88: 121 for plates) */
#define FACE_CROPS      4                       /* persons looked at for faces in one look, at most */
#define FACE_MIN_PX     48                      /* a person shorter than this (decoded pixels): its face is a few */
#define FACE_MIN_SIDE   24                      /* a crop smaller: scaled up more than the scaler likes, and no face */
#define FACE_CROP_MIN   64                      /* the scaler's least source window (usr_proc's USR_MIN_CROP) */
#define FACE_CONF       0.5f                    /* the decode's floor; recdet holds each camera's own threshold */
#define FACE_NMS        0.3f                    /* the reference's (yunet_eval.py) */
#define FACE_US_DEFAULT 3600u                   /* a stage until measured: two persons, NUE2 and the CNN each */
#define FACE_ARENA_MAX  (8u << 20)
#define FACE_TAIL       512u                    /* the NUE2 list, past the arena */
/* a file's most: its arena's contents and a relocation word per 4 bytes of
 * it, the tensors' table and headers besides */
#define FACE_FILE_MAX   (2ull * FACE_ARENA_MAX + (64u << 10))
#define FACE_RESERVE_KB 2048u                   /* the arena (1.0 MB), the list, the crop */

/* ---- the model: face_net_load, the shape of #88's nvt_net_load ---- */

typedef struct {
    char     name[33];
    uint32_t off;
    unsigned c, h, w, bytes, flags;
    float    scale;
} fnet_tensor_t;

#define FNET_MAX_T 16

typedef struct {
    int            nt;
    fnet_tensor_t  t[FNET_MAX_T];
    uint32_t       arena, prog_off, prog_size;
    UINTPTR        pa;
    uint8_t       *va;              /* cached: what the CPU writes */
    const uint8_t *va_nc;           /* uncached: what the engines wrote, where it cannot be invalidated */
    uint32_t       size, tail_off;
} fnet_t;

static uint32_t rd32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static void face_net_free(fnet_t *n)
{
    if (n->va_nc) hd_common_mem_munmap((void *)n->va_nc, n->size);
    if (n->va) hd_common_mem_free(n->pa, n->va);
    memset(n, 0, sizeof *n);
}

/* `path` into one HDAL allocation named `who` with `tail` bytes past the
 * arena, relocated and flushed out. 0, or -1 saying why. */
static int face_net_load(const char *path, uint32_t tail, const char *who, fnet_t *n)
{
    memset(n, 0, sizeof *n);
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    /* A plain file whose header is an NVTM v1's and whose length the arena
     * can account for, before its length is allocated: whatever else lies
     * in the models directory is refused without reading it all. */
    struct stat st;
    uint8_t hd[32];
    if (fstat(fileno(f), &st) < 0 || !S_ISREG(st.st_mode) || st.st_size <= 32 || fread(hd, 1, 32, f) != 32 ||
        memcmp(hd, "NVTM", 4) || rd32(hd + 4) != 1) {
        fprintf(stderr, "novatek: %s: not an NVTM v1 file\n", path);
        fclose(f);
        return -1;
    }
    if (!rd32(hd + 8) || rd32(hd + 8) > FACE_ARENA_MAX || (unsigned long long)st.st_size > FACE_FILE_MAX) {
        fprintf(stderr, "novatek: %s: %lld bytes, an arena of %u: refused\n", path, (long long)st.st_size, rd32(hd + 8));
        fclose(f);
        return -1;
    }
    long len = (long)st.st_size;
    uint8_t *m = malloc((size_t)len);
    if (!m || fseek(f, 0, SEEK_SET) != 0 || fread(m, 1, (size_t)len, f) != (size_t)len) {
        fclose(f);
        free(m);
        return -1;
    }
    fclose(f);
    int rc = -1;
    if (memcmp(m, "NVTM", 4) || rd32(m + 4) != 1) {
        fprintf(stderr, "novatek: %s: not an NVTM v1 file\n", path);
        goto out;
    }
    n->arena = rd32(m + 8), n->prog_off = rd32(m + 12), n->prog_size = rd32(m + 16);
    if (!n->arena || n->arena > FACE_ARENA_MAX || (uint64_t)n->prog_off + n->prog_size > n->arena) {
        fprintf(stderr, "novatek: %s: arena of %u bytes refused\n", path, n->arena);
        goto out;
    }
    uint32_t nt = rd32(m + 20), nb = rd32(m + 24), nr = rd32(m + 28);
    size_t o = 32;
    for (uint32_t i = 0; i < nt; ++i, o += 48) {
        if (o + 48 > (size_t)len || n->nt == FNET_MAX_T) goto out;
        fnet_tensor_t *t = &n->t[n->nt++];
        memcpy(t->name, m + o, 32);
        t->name[32] = 0;
        t->off = rd32(m + o + 32);
        t->c = m[o + 36] | m[o + 37] << 8;
        t->h = m[o + 38] | m[o + 39] << 8;
        t->w = m[o + 40] | m[o + 41] << 8;
        t->bytes = m[o + 42];
        t->flags = m[o + 43];
        memcpy(&t->scale, m + o + 44, 4);
        if ((uint64_t)t->off + (uint64_t)t->c * t->h * t->w * t->bytes > n->arena) goto out;
    }
    n->tail_off = (n->arena + 63u) & ~63u;
    n->size = (n->tail_off + tail + 4095u) & ~4095u;
    void *va = NULL;
    if (hd_common_mem_alloc((char *)who, &n->pa, &va, n->size, DDR_ID0) != HD_OK || !va) {
        fprintf(stderr, "novatek: no %u bytes of HDAL memory for %s\n", n->size, path);
        n->pa = 0;
        goto out;
    }
    n->va = va;
    if ((uint64_t)n->pa + n->size > 0x100000000ull) {
        fprintf(stderr, "novatek: %s's memory is above 4 GiB\n", path);
        goto bad;
    }
    memset(n->va, 0, n->size);
    for (uint32_t i = 0; i < nb; ++i) {
        if (o + 8 > (size_t)len) goto bad;
        uint32_t off = rd32(m + o), sz = rd32(m + o + 4);
        o += 8;
        if (o + sz > (size_t)len || (uint64_t)off + sz > n->arena) goto bad;
        memcpy(n->va + off, m + o, sz);
        o += (sz + 3) & ~3u;
    }
    for (uint32_t i = 0; i < nr; ++i, o += 4) {
        if (o + 4 > (size_t)len) goto bad;
        uint32_t e = rd32(m + o), off = e & 0x7fffffff;
        if ((uint64_t)off + 8 > n->arena) goto bad;
        if (e & 0x80000000u) {
            uint64_t v;
            memcpy(&v, n->va + off, 8);
            v += (uint64_t)n->pa << 8;
            memcpy(n->va + off, &v, 8);
        } else {
            uint32_t v;
            memcpy(&v, n->va + off, 4);
            v += (uint32_t)n->pa;
            memcpy(n->va + off, &v, 4);
        }
    }
    hd_common_mem_flush_cache(n->va, n->size);
    n->va_nc = hd_common_mem_mmap(HD_COMMON_MEM_MEM_TYPE_NONCACHE, n->pa, n->size);
    if (!n->va_nc) {
        fprintf(stderr, "novatek: no uncached mapping of %s's memory\n", path);
        goto bad;
    }
    rc = 0;
    goto out;
bad:
    face_net_free(n);
out:
    free(m);
    return rc;
}

static int fnet_find(const fnet_t *n, const char *name)
{
    for (int i = 0; i < n->nt; ++i)
        if (!strcmp(n->t[i].name, name)) return i;
    return -1;
}

/* ---- the face model in vigil ---- */

static struct {
    int      loaded, failed;        /* failed: refused, no faces until vigild starts again */
    fnet_t   net;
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
    const fnet_tensor_t *in = &g_f.net.t[g_f.in];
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
    uint32_t lo = g_f.net.arena, hi = 0;
    for (int l = 0; l < 3; ++l)
        for (int k = 0; k < 4; ++k) {
            const fnet_tensor_t *t = &g_f.net.t[g_f.out[l][k]];
            uint32_t end = t->off + t->c * t->h * t->w * t->bytes;
            if (t->off < lo) lo = t->off;
            if (end > hi) hi = end;
        }
    const uint8_t *ov = nvt_engine_out(g_f.net.va, g_f.net.va_nc, lo, hi);
    for (int l = 0; l < 3; ++l) {
        const fnet_tensor_t *T[4];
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
    if (face_net_load(path, FACE_TAIL, "vigil-face", &g_f.net) < 0) {
        __atomic_store_n(&g_f.failed, 1, __ATOMIC_RELAXED);
        return -1;
    }
    /* the network this expects: 160x160 planar R, G, B (the image mode) in,
     * twelve int16 maps out by name, each at the input's size over its stride */
    static const char *const kind[4] = { "cls", "obj", "bbox", "kps" };
    static const unsigned ch[4] = { 1, 1, 4, 10 };
    const fnet_t *n = &g_f.net;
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
            int t = fnet_find(n, name);
            const fnet_tensor_t *T = t >= 0 ? &n->t[t] : NULL;
            ok = T && T->c == ch[k] && T->bytes == 2 && T->w == FACE_IN >> (3 + l) && T->h == FACE_IN >> (3 + l) &&
                 T->scale > 0 && isfinite(T->scale);
            g_f.out[l][k] = t;
        }
    if (!ok) {
        fprintf(stderr, "novatek: %s: not the 160x160 YuNet this expects\n", path);
        face_net_free(&g_f.net);
        __atomic_store_n(&g_f.failed, 1, __ATOMIC_RELAXED);
        return -1;
    }
    __atomic_store_n(&g_f.loaded, 1, __ATOMIC_RELEASE);
    fprintf(stderr, "novatek: face model %s, %u bytes at %#lx\n", path, n->arena, (unsigned long)n->pa);
    probe();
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
        face_net_free(&g_f.net);
        g_f.loaded = 0;
    }
}
