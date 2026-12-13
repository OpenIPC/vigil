/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nvt_detect.c — hal_detect.h on Novatek NA51103 (NT98331/NT98332): the
 * CNN engine runs OpenIPC/nvtnpu-models' YOLOv8n (.nvtm, its FORMAT.md)
 * through open_kdrv_ai's user link-list commands on /dev/nvt_ai_module0,
 * NUE2 turning each picture into the network's input
 * (docs/platforms/novatek.md, "Recorder detection").
 *
 * A channel looked at has a decoder of its own, unbound, on a decoder path
 * past the display's (nvt_display_paths(): one each for the recorder's
 * channels; the 64 paths' rest are these, taken as channels open): a thread of its own here decodes
 * each access unit hal_det_send queued into a picture block (HDAL's user
 * trigger: push_in_buf, pull_out_buf) and keeps the latest one. A look
 * scales that picture to 640x384 (one videoproc device, user trigger
 * too), NUE2 converts it to the network's planar R, G, B in the arena,
 * the CNN runs (15.3 ms measured on NT98332 silicon) and yolo.h decodes
 * its six output maps.
 *
 * The arena and the pictures come from the user pool, which hal_novatek's
 * pools_init makes larger by nvt_det_reserve_kb when there is a model.
 * Without the model file or the engine's device there is no detection
 * (hal_det_caps' kinds 0). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "hdal.h"
#include "hal_detect.h"
#include "channel.h"
#include "nvt_face.h"
#include "nvt_hal.h"
#include "mgate.h"
#include "yolo.h"

/* ---- the engine's user link-list commands (opennovatek kflow_ai_net_abi.h) ---- */

#define AI_IOC_OPEN         _IOWR('M', 7, uint32_t)
#define AI_IOC_SET_MODE     _IOWR('M', 10, uint32_t)
#define AI_IOC_SET_LL       _IOWR('M', 12, uint32_t)
#define AI_IOC_TRIGGER      _IOWR('M', 16, uint32_t)
#define AI_IOC_SET_MAP_ADDR _IOWR('M', 19, uint32_t)
#define AI_IOC_ENG_INIT     _IOWR('M', 21, uint32_t)

typedef struct { uint32_t user_pa, user_va, kerl_pa, kerl_va, net_id; } ai_map_t;
typedef struct { uint32_t mode, engine, net_id; } ai_mode_t;
typedef struct { uint32_t mode, parm_addr, parm_size, eng; } ai_head_t;
typedef struct { uint32_t p_head, head_cnt, engine, net_id; } ai_ll32_t;
typedef struct { unsigned long long p_head; uint32_t head_cnt, engine, net_id, pad; } ai_ll64_t;
typedef struct { uint32_t is_nonblock, time_out_ms, is_isr_trigger, engine, net_id; } ai_trig_t;

#define ENG_CNN  0
#define ENG_NUE2 2

/* ---- sizes ---- */

#define DET_CH          CHANNEL_MAX             /* channels that may be looked at (by number) */
#define DET_PROC_DEV    120                     /* the videoproc device that scales for looks */
#define IN_W            640
#define IN_H            384
#define BS_MAX          (1u << 20)              /* an access unit of a sub-stream, at most */
#define DEC_MAX_W       1920                    /* a stream looked at, at most: its sub-stream */
#define DEC_MAX_H       1088
#define Q_MAX           16
#define Q_BYTES         (2u << 20)              /* queued per channel, at most: past it, to the next keyframe */
#define LOOK_US_DEFAULT 15300u                  /* until measured: NT98332, nvtnpu-models yolov8n */
#define MODEL_NAME      "yolov8n.nvtm"
#define ARENA_MAX       (64u << 20)
#define DET_MIN_KB      (24u * 1024u)           /* the shared part (10.3 MB) and a 1080p channel (10.4 MB) */
#ifndef VIGIL_MODELS_DIR
#define VIGIL_MODELS_DIR "/usr/share/vigil/models"
#endif

/* nvtnpu-models' yolov8n classes: the core's table (yolo_classes), which
 * the class filters of Recorder events name too */
#define k_cls yolo_classes

/* ---- the model ---- */

typedef struct {
    char     name[33];
    uint32_t off;
    unsigned c, h, w, bytes, flags;
    float    scale;
} tensor_t;

static struct {
    int       loaded, failed;
    int       failed_for_good;      /* tried and refused: no detection until vigild starts again */
    UINTPTR   pa;
    uint8_t  *va;                   /* cached: what the CPU writes (cleaned before a run) */
    const uint8_t *va_nc;           /* uncached: what the engines wrote, where it cannot be invalidated */
    uint32_t  size;                 /* the allocation: arena, then the NUE2 list */
    uint32_t  arena, prog_off, prog_size;
    tensor_t  in, out[6];           /* p0b, p0c, p1b, p1c, p2b, p2c */
    uint32_t  out_lo, out_hi;       /* the six outputs' span in the arena */
    uint32_t  nue2_off;             /* the NUE2 list, past the arena */
    int       fd;
    unsigned  look_us;
} g_m = { .fd = -1 };

static pthread_mutex_t g_look_lock = PTHREAD_MUTEX_INITIALIZER;   /* the engines, the model */
static unsigned long long g_busy_us, g_looks;

static uint32_t rd32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static long long now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

static void model_path(char *out, size_t cap)
{
    const char *d = getenv("VIGIL_MODELS");
    snprintf(out, cap, "%s/%s", d && *d ? d : VIGIL_MODELS_DIR, MODEL_NAME);
}

/* Whether this board can detect at all: the engine's device and the model
 * file (pools_init asks before HDAL is up). */
static int det_possible(void)
{
    char p[256];
    struct stat st;
    model_path(p, sizeof p);
    return access("/dev/nvt_ai_module0", R_OK | W_OK) == 0 && stat(p, &st) == 0 && st.st_size > 32;
}

/* pools_init: the user pool's room set aside for detection, KiB (0 none) */
static unsigned g_reserved_kb;
/* What the open channels may hold of it at most (chan_bytes), and the
 * model's, the scaled picture's and the face stage's share. Under g_dlock. */
static unsigned long long g_chan_used;

void nvt_det_reserved(unsigned kb) { __atomic_store_n(&g_reserved_kb, kb, __ATOMIC_RELAXED); }

/* Detection can be offered: the engine and the model are there, the
 * memory for it was set aside, and the model did not fail to load. */
static int det_usable(void)
{
    return det_possible() && __atomic_load_n(&g_reserved_kb, __ATOMIC_RELAXED) >= DET_MIN_KB &&
           !__atomic_load_n(&g_m.failed_for_good, __ATOMIC_RELAXED);
}

unsigned nvt_det_reserve_kb(void)
{
    /* the arena (7.8 MB), the scaled picture, and per channel looked at a
     * bitstream block and two decoded pictures of a D1 / 720p sub-stream */
    return det_possible() ? 96u * 1024u + nvt_face_reserve_kb() : 0;
}

/* The least room worth detecting in (pools_init gives less memory than
 * nvt_det_reserve_kb asks where that is all there is: an NT98321's HDAL
 * memory beside its analog inputs' pools): the shared part and one
 * channel of a 1080p stream. */
unsigned nvt_det_min_kb(void) { return det_possible() ? DET_MIN_KB : 0; }

static UINT32 dec_sign(vg_codec_t c);

/* A channel's worst case in the user pool: its bitstream block and three
 * pictures (the latest, one a look holds, the one being decoded), each as
 * dec_one sizes it. */
static unsigned long long chan_bytes(vg_codec_t c, unsigned w, unsigned h)
{
    HD_VIDEO_FRAME f;
    memset(&f, 0, sizeof f);
    f.sign = dec_sign(c);
    f.ddr_id = DDR_ID0;
    f.dim.w = ALIGN_CEIL(w, 64);
    f.dim.h = ALIGN_CEIL(h, 64);
    return BS_MAX + 3ull * hd_common_mem_calc_buf_size(&f);
}

/* The part of the room every look shares: the model (its arena and list),
 * the scaled picture, the face stage's. */
static unsigned long long shared_bytes(void)
{
    return (unsigned long long)g_m.size + ALIGN_CEIL(IN_W * IN_H * 3 / 2, 4096) +
           ((unsigned long long)nvt_face_reserve_kb() << 10);
}

/* Loads, relocates and readies the model. Under g_look_lock. 0, -1. */
static int model_load(void)
{
    if (g_m.loaded) return 0;
    if (g_m.failed) return -1;
    g_m.failed = 1;
    char path[256];
    model_path(path, sizeof path);
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *m = len > 32 ? malloc((size_t)len) : NULL;
    if (!m || fread(m, 1, (size_t)len, f) != (size_t)len) {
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
    g_m.arena = rd32(m + 8), g_m.prog_off = rd32(m + 12), g_m.prog_size = rd32(m + 16);
    /* a YOLOv8n arena is 7.8 MB: far past that the file is not one (and the
     * sizes below must not wrap) */
    if (!g_m.arena || g_m.arena > ARENA_MAX) {
        fprintf(stderr, "novatek: %s: arena of %u bytes refused\n", path, g_m.arena);
        goto out;
    }
    uint32_t nt = rd32(m + 20), nb = rd32(m + 24), nr = rd32(m + 28);
    size_t o = 32;
    int nin = 0, nout = 0;
    for (uint32_t i = 0; i < nt; ++i, o += 48) {
        if (o + 48 > (size_t)len) goto out;
        tensor_t t;
        memcpy(t.name, m + o, 32);
        t.name[32] = 0;
        t.off = rd32(m + o + 32);
        t.c = m[o + 36] | m[o + 37] << 8;
        t.h = m[o + 38] | m[o + 39] << 8;
        t.w = m[o + 40] | m[o + 41] << 8;
        t.bytes = m[o + 42];
        t.flags = m[o + 43];
        memcpy(&t.scale, m + o + 44, 4);
        if ((uint64_t)t.off + (uint64_t)t.c * t.h * t.w * t.bytes > g_m.arena) goto out;
        if (t.flags & 1) {
            g_m.in = t;
            ++nin;
        } else if (nout < 6) {
            g_m.out[nout++] = t;
        }
    }
    /* the network this file holds: 640x384 planar uint8 R, G, B in (flags 1 | 4), six maps out */
    /* the outputs as yolo.h reads them: per stride 8, 16, 32 a box map of
     * 64 and a class map of 8 channels, int16, at the input's size over the stride */
    int shapes_ok = nout == 6;
    for (int l = 0; shapes_ok && l < 3; ++l) {
        const tensor_t *b = &g_m.out[2 * l], *c = &g_m.out[2 * l + 1];
        unsigned st = 8u << l;
        shapes_ok = b->c == 64 && c->c == 8 && b->bytes == 2 && c->bytes == 2 && b->w == IN_W / st &&
                    b->h == IN_H / st && c->w == b->w && c->h == b->h && b->scale > 0 && c->scale > 0;
    }
    if (nin != 1 || !shapes_ok || g_m.in.c != 3 || g_m.in.w != IN_W || g_m.in.h != IN_H || g_m.in.bytes != 1 ||
        !(g_m.in.flags & 4) || (uint64_t)g_m.prog_off + g_m.prog_size > g_m.arena) {
        fprintf(stderr, "novatek: %s: not the 640x384 YOLOv8n this expects\n", path);
        goto out;
    }
    g_m.out_lo = g_m.arena, g_m.out_hi = 0;
    for (int i = 0; i < 6; ++i) {
        uint32_t end = g_m.out[i].off + g_m.out[i].c * g_m.out[i].h * g_m.out[i].w * g_m.out[i].bytes;
        if (g_m.out[i].off < g_m.out_lo) g_m.out_lo = g_m.out[i].off;
        if (end > g_m.out_hi) g_m.out_hi = end;
    }
    g_m.nue2_off = (g_m.arena + 63u) & ~63u;
    g_m.size = (g_m.nue2_off + 512u + 4095u) & ~4095u;
    void *va = NULL;
    if (hd_common_mem_alloc("vigil-det", &g_m.pa, &va, g_m.size, DDR_ID0) != HD_OK || !va) {
        fprintf(stderr, "novatek: no %u bytes of HDAL memory for the detection model\n", g_m.size);
        goto out;
    }
    if ((uint64_t)g_m.pa + g_m.size > 0x100000000ull) {
        /* the relocations and the engines' list addresses are 32-bit */
        fprintf(stderr, "novatek: the detection model's memory is above 4 GiB\n");
        hd_common_mem_free(g_m.pa, va);
        goto out;
    }
    g_m.va = va;
    memset(g_m.va, 0, g_m.size);
    for (uint32_t i = 0; i < nb; ++i) {
        if (o + 8 > (size_t)len) goto bad;
        uint32_t off = rd32(m + o), sz = rd32(m + o + 4);
        o += 8;
        if (o + sz > (size_t)len || (uint64_t)off + sz > g_m.arena) goto bad;
        memcpy(g_m.va + off, m + o, sz);
        o += (sz + 3) & ~3u;
    }
    for (uint32_t i = 0; i < nr; ++i, o += 4) {
        if (o + 4 > (size_t)len) goto bad;
        uint32_t e = rd32(m + o), off = e & 0x7fffffff;
        if ((uint64_t)off + 8 > g_m.arena) goto bad;
        if (e & 0x80000000u) {          /* a jump: its address at bit 8 of the 64-bit command */
            uint64_t v;
            memcpy(&v, g_m.va + off, 8);
            v += (uint64_t)g_m.pa << 8;
            memcpy(g_m.va + off, &v, 8);
        } else {                        /* an update: the low word is the address */
            uint32_t v;
            memcpy(&v, g_m.va + off, 4);
            v += (uint32_t)g_m.pa;
            memcpy(g_m.va + off, &v, 4);
        }
    }
    hd_common_mem_flush_cache(g_m.va, g_m.size);
    g_m.va_nc = hd_common_mem_mmap(HD_COMMON_MEM_MEM_TYPE_NONCACHE, g_m.pa, g_m.size);
    if (!g_m.va_nc) {
        fprintf(stderr, "novatek: no uncached mapping of the detection model's memory\n");
        goto bad;
    }
    g_m.fd = open("/dev/nvt_ai_module0", O_RDWR | O_CLOEXEC);
    if (g_m.fd < 0) {
        fprintf(stderr, "novatek: /dev/nvt_ai_module0: %s\n", strerror(errno));
        goto bad;
    }
    {
        /* the program's addresses are physical (relocated); the heads' go
         * through this mapping, the identity from 0: open_kdrv_ai refuses a
         * head below the mapping's start, and the face model's allocation
         * (nvt_face.c) may lie below the detector's */
        ai_map_t map = { 0, 0, 0, 0, 0 };
        uint32_t eng = ENG_CNN;
        if (ioctl(g_m.fd, AI_IOC_SET_MAP_ADDR, &map) || ioctl(g_m.fd, AI_IOC_ENG_INIT, &eng) ||
            ioctl(g_m.fd, AI_IOC_OPEN, &eng)) {
            fprintf(stderr, "novatek: the engine's link-list commands: %s (open_kdrv_ai with them, "
                            "OpenIPC/opennovatek#28)\n", strerror(errno));
            goto bad;
        }
    }
    __atomic_store_n(&g_m.look_us, LOOK_US_DEFAULT, __ATOMIC_RELAXED);
    __atomic_store_n(&g_m.loaded, 1, __ATOMIC_RELEASE);
    g_m.failed = 0;
    fprintf(stderr, "novatek: detection model %s, %u bytes at %#lx\n", path, g_m.arena, (unsigned long)g_m.pa);
    rc = 0;
    goto out;
bad:
    if (g_m.fd >= 0) close(g_m.fd);
    g_m.fd = -1;
    if (g_m.va_nc) hd_common_mem_munmap((void *)g_m.va_nc, g_m.size);
    g_m.va_nc = NULL;
    hd_common_mem_free(g_m.pa, g_m.va);
    g_m.va = NULL;
out:
    free(m);
    return rc;
}

/* The outputs are read through the cached mapping, invalidated first: an
 * uncached read is slow on these CPUs (NA51068's Cortex-A9: 0.35 us an
 * int16, 13 ms for the detector's class maps alone, the YOLO decode 1.1 ms
 * from cached memory). The arena's lines around them hold nothing the CPU
 * wrote since its flush, so the span is widened to whole lines. */
const uint8_t *nvt_engine_out(uint8_t *va, const uint8_t *va_nc, uint32_t lo, uint32_t hi)
{
    lo &= ~63u;
    hi = (hi + 63u) & ~63u;
    if (va && hi > lo && hd_common_mem_cache_sync(va + lo, hi - lo, HD_COMMON_MEM_DMA_FROM_DEVICE) == HD_OK)
        return va;
    return va_nc;
}

/* One list on engine `eng` from `head`'s program; blocks till its end
 * (nvt_face.h: the face stage runs its networks through it too). */
int nvt_engine_run(uint32_t eng, uint32_t prog_pa, uint32_t prog_size)
{
    ai_mode_t mode = { 1, eng, 0 };
    ai_head_t head = { 1, prog_pa, prog_size, eng };
    ai_trig_t trig = { 0, 1000, 0, eng, 0 };
    int r;
    if (sizeof(void *) == 8) {
        ai_ll64_t ll = { (uintptr_t)&head, 1, eng, 0, 0 };
        r = ioctl(g_m.fd, AI_IOC_SET_MODE, &mode) || ioctl(g_m.fd, AI_IOC_SET_LL, &ll);
    } else {
        ai_ll32_t ll = { (uint32_t)(uintptr_t)&head, 1, eng, 0 };
        r = ioctl(g_m.fd, AI_IOC_SET_MODE, &mode) || ioctl(g_m.fd, AI_IOC_SET_LL, &ll);
    }
    if (r || ioctl(g_m.fd, AI_IOC_TRIGGER, &trig)) return -1;
    return 0;
}

static uint64_t upd(uint32_t reg, uint32_t val)
{
    return (uint64_t)8 << 60 | (uint64_t)0xF << 44 | (uint64_t)reg << 32 | val;
}

/* NUE2: the scaled picture (YUV 4:2:0, Cr first: this platform's YUV420)
 * into the network's input, planar uint8 R, G, B, no mean. The same size
 * in and out: a step of 1 (rate 0, fraction 0). NA51068's NUE2 (the
 * NT98520 generation) takes the same list: there 0x05C is the mean's input
 * size, which the DC mean left off does not read, and its output was
 * checked byte for byte against NA51103's (docs/platforms/novatek.md). */
static void nue2_list(const HD_VIDEO_FRAME *f)
{
    uint64_t l[24];
    int n = 0;
    uint32_t in = (uint32_t)g_m.pa + g_m.in.off, plane = IN_W * IN_H;
    l[n++] = upd(0x008, (uint32_t)f->phy_addr[0]);
    l[n++] = upd(0x00C, (uint32_t)f->phy_addr[1]);
    l[n++] = upd(0x010, 0);
    l[n++] = upd(0x018, in);
    l[n++] = upd(0x01C, in + plane);
    l[n++] = upd(0x020, in + 2 * plane);
    l[n++] = upd(0x004, 1u | 1u << 21);         /* YUV to RGB, NV21 (YUV mode 1) */
    l[n++] = upd(0x024, f->loff[0] ? f->loff[0] : IN_W);
    l[n++] = upd(0x028, f->loff[1] ? f->loff[1] : IN_W);
    l[n++] = upd(0x030, IN_W);
    l[n++] = upd(0x034, IN_W);
    l[n++] = upd(0x038, IN_W);
    l[n++] = upd(0x044, IN_W | IN_H << 16);
    l[n++] = upd(0x058, IN_W | IN_H << 16);
    l[n++] = upd(0x048, 0);
    l[n++] = upd(0x04C, 0);
    l[n++] = upd(0x050, 0);
    l[n++] = upd(0x054, 0);
    l[n++] = upd(0x05C, 0x00010001);
    l[n++] = upd(0x060, 0);
    l[n++] = 0;
    memcpy(g_m.va + g_m.nue2_off, l, (size_t)n * 8);
    hd_common_mem_flush_cache(g_m.va + g_m.nue2_off, (unsigned)n * 8);
}

/* ---- the detection decoders ---- */

typedef struct {
    uint8_t *data;
    size_t   len;
    int      key;
} dq_t;

typedef struct {
    int               open, failed;
    int               path_no;      /* its decoder path (past the display's), -1 none */
    vg_codec_t        codec;
    unsigned          w, h;
    HD_PATH_ID        path;
    HD_COMMON_MEM_VB_BLK bs_blk;
    UINTPTR           bs_pa;
    void             *bs_va;
    dq_t              q[Q_MAX];
    int               qn;
    size_t            qbytes;
    int               need_key;     /* something was dropped: nothing before the next keyframe */
    int               busy;         /* the decoder thread decodes one of its access units now */
    unsigned long long budget;      /* its share of the reserved room (chan_bytes), 0 none */
    /* the latest picture, and whether a look holds it */
    HD_VIDEO_FRAME    pic;
    int               have, held;
    HD_VIDEO_FRAME    stale;        /* replaced while held: freed after the look */
    int               have_stale;
    unsigned long long seq, seq_looked;
    mgate_t          *gate;         /* its motion gate (the look's, under g_look_lock), NULL none yet */
} dch_t;

static pthread_mutex_t g_dlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_dcond = PTHREAD_COND_INITIALIZER;
static dch_t           g_d[DET_CH];
/* The decoder paths left for detection, after the display's: which
 * channel has each (-1 free). Under g_dlock. */
static signed char     g_path_of[HD_VIDEODEC_MAX_IN];
static int             g_paths_init;

static int det_paths(void) { return HD_VIDEODEC_MAX_IN - nvt_display_paths(); }

static int path_take(int ch)
{
    if (!g_paths_init) {
        memset(g_path_of, -1, sizeof g_path_of);
        g_paths_init = 1;
    }
    for (int p = nvt_display_paths(); p < HD_VIDEODEC_MAX_IN; ++p)
        if (g_path_of[p] < 0) {
            g_path_of[p] = (signed char)ch;
            return p;
        }
    return -1;
}

static void path_give(int p)
{
    if (p >= 0 && p < HD_VIDEODEC_MAX_IN) g_path_of[p] = -1;
}

static pthread_t       g_dthread;
static int             g_dthread_up, g_dstop;

static UINT32 dec_sign(vg_codec_t c)
{
    return c == VG_CODEC_H265 ? MAKEFOURCC('2', '6', '5', 'D') : MAKEFOURCC('2', '6', '4', 'D');
}

/* A picture's buffer is vigil's own get_block block (dec_one), so it goes
 * back as a block. release_out_buf would hand it to ms with the decoder's
 * tag, which never owned it: ms refuses, and logs a line in the kernel log
 * for every picture decoded. */
static void pic_free(HD_VIDEO_FRAME *f)
{
    if (!f->phy_addr[0]) return;
    hd_common_mem_release_block(f->blk);
    memset(f, 0, sizeof *f);
}

/* Decodes one access unit of channel ch into a new picture. Decoder thread,
 * d->busy set (the channel's paths stay meanwhile). 0, or -1: it did not
 * decode (what follows needs a keyframe). */
static int dec_one(int ch, const dq_t *a)
{
    dch_t *d = &g_d[ch];
    if (a->len > BS_MAX) return -1;
    memcpy(d->bs_va, a->data, a->len);
    hd_common_mem_flush_cache(d->bs_va, (unsigned)a->len);
    HD_VIDEODEC_BS in;
    memset(&in, 0, sizeof in);
    in.sign = MAKEFOURCC('V', 'S', 'T', 'M');
    in.vcodec_format = d->codec == VG_CODEC_H265 ? HD_CODEC_TYPE_H265 : HD_CODEC_TYPE_H264;
    in.ddr_id = DDR_ID0;
    in.phy_addr = d->bs_pa;
    in.size = (UINT32)a->len;
    in.blk = d->bs_blk;
    HD_VIDEO_FRAME f;
    memset(&f, 0, sizeof f);
    f.sign = dec_sign(d->codec);
    f.ddr_id = DDR_ID0;
    f.dim.w = ALIGN_CEIL(d->w, 64);
    f.dim.h = ALIGN_CEIL(d->h, 64);
    UINT32 sz = hd_common_mem_calc_buf_size(&f);
    HD_COMMON_MEM_VB_BLK blk = sz ? hd_common_mem_get_block(HD_COMMON_MEM_USER_BLK, sz, DDR_ID0)
                                  : HD_COMMON_MEM_VB_INVALID_BLK;
    if (blk == HD_COMMON_MEM_VB_INVALID_BLK) return -1;
    f.phy_addr[0] = hd_common_mem_blk2pa(blk);
    f.blk = blk;
    if (hd_videodec_push_in_buf(d->path, &in, &f, 500) != HD_OK ||
        hd_videodec_pull_out_buf(d->path, &f, 500) != HD_OK) {
        hd_common_mem_release_block(blk);
        return -1;
    }
    f.blk = blk;    /* the block pic_free gives back, whatever pull_out_buf left there */
    pthread_mutex_lock(&g_dlock);
    if (d->have) {
        if (!d->held) {
            pic_free(&d->pic);
        } else if (!d->have_stale) {
            /* a look reads this one: it frees it when done */
            d->stale = d->pic;
            d->have_stale = 1;
        } else {
            /* the look reads the stale one; this one came after it and
             * was never looked at */
            pic_free(&d->pic);
        }
    }
    d->pic = f;
    d->have = 1;
    ++d->seq;
    pthread_mutex_unlock(&g_dlock);
    return 0;
}

static void q_drop(dch_t *d)
{
    for (int i = 0; i < d->qn; ++i) free(d->q[i].data);
    d->qn = 0;
    d->qbytes = 0;
}

static void *dec_thread(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&g_dlock);
    while (!g_dstop) {
        int any = 0;
        for (int ch = 0; ch < DET_CH && !g_dstop; ++ch) {
            dch_t *d = &g_d[ch];
            if (!d->open || !d->qn) continue;
            dq_t a = d->q[0];
            memmove(&d->q[0], &d->q[1], sizeof d->q[0] * (size_t)--d->qn);
            d->qbytes -= a.len;
            any = 1;
            d->busy = 1;
            pthread_mutex_unlock(&g_dlock);
            int rc = dec_one(ch, &a);
            free(a.data);
            pthread_mutex_lock(&g_dlock);
            d->busy = 0;
            if (rc < 0) {
                /* a picture missing: what depends on it waits for a keyframe */
                q_drop(d);
                d->need_key = 1;
            }
            pthread_cond_broadcast(&g_dcond);
        }
        if (!any && !g_dstop) pthread_cond_wait(&g_dcond, &g_dlock);
    }
    pthread_mutex_unlock(&g_dlock);
    return NULL;
}

/* ---- hal_detect.h ---- */

void hal_det_caps(hal_det_caps_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!det_usable()) return;
    out->kinds = HAL_DET_PERSON | HAL_DET_VEHICLE | HAL_DET_ANIMAL;
    unsigned us = __atomic_load_n(&g_m.look_us, __ATOMIC_RELAXED);
    if (!us) us = LOOK_US_DEFAULT;
    for (int i = 0; i < 3; ++i) out->look_us[i] = us;
    /* faces: a second stage, where its model is (models.h) */
    if (nvt_face_usable()) {
        out->kinds |= HAL_DET_FACE;
        out->look_us[4] = nvt_face_stage_us();
    }
    out->budget_us = 1000000;
    out->max_channels = det_paths() < DET_CH ? det_paths() : DET_CH;
    out->in_w = IN_W;
    out->in_h = IN_H;
}

static void det_teardown(int ch)
{
    dch_t *d = &g_d[ch];
    if (!d->open) return;
    q_drop(d);
    /* a decode or a look of it in flight finishes first: its paths and blocks go after */
    while (d->held || d->busy) pthread_cond_wait(&g_dcond, &g_dlock);
    /* no look holds it: a new camera's gate learns its scene afresh */
    free(d->gate);
    d->gate = NULL;
    if (d->have) pic_free(&d->pic);
    if (d->have_stale) pic_free(&d->stale);
    d->have = d->have_stale = 0;
    hd_videodec_stop(d->path);
    hd_videodec_close(d->path);
    path_give(d->path_no);
    d->path_no = -1;
    if (d->bs_va) hd_common_mem_munmap(d->bs_va, BS_MAX);
    if (d->bs_blk != HD_COMMON_MEM_VB_INVALID_BLK) hd_common_mem_release_block(d->bs_blk);
    d->bs_va = NULL;
    d->bs_blk = HD_COMMON_MEM_VB_INVALID_BLK;
    g_chan_used -= d->budget;
    d->budget = 0;
    d->open = 0;
}

int hal_det_open(int ch, vg_codec_t codec, const vg_stream_info_t *si)
{
    if (ch < 0 || ch >= DET_CH || !si || !det_usable() || (codec != VG_CODEC_H264 && codec != VG_CODEC_H265))
        return -1;
    if (si->width > DEC_MAX_W || si->height > DEC_MAX_H || !si->width || !si->height) return -1;
    pthread_mutex_lock(&g_look_lock);
    int ml = model_load();
    if (ml < 0) __atomic_store_n(&g_m.failed_for_good, 1, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&g_look_lock);
    if (ml < 0) return -1;
    pthread_mutex_lock(&g_dlock);
    if (!g_dthread_up) {
        for (int i = 0; i < DET_CH; ++i) {
            g_d[i].bs_blk = HD_COMMON_MEM_VB_INVALID_BLK;
            g_d[i].path_no = -1;
        }
        if (pthread_create(&g_dthread, NULL, dec_thread, NULL) != 0) {
            pthread_mutex_unlock(&g_dlock);
            return -1;
        }
        g_dthread_up = 1;
    }
    dch_t *d = &g_d[ch];
    det_teardown(ch);
    /* the room pools_init set aside, not the previews' and JPEG's blocks:
     * a channel past it is not looked at */
    unsigned long long need = chan_bytes(codec, si->width, si->height);
    unsigned long long room = (unsigned long long)__atomic_load_n(&g_reserved_kb, __ATOMIC_RELAXED) << 10;
    if (shared_bytes() + g_chan_used + need > room) {
        pthread_mutex_unlock(&g_dlock);
        fprintf(stderr, "novatek: CH%d detection decoder %ux%u: no room left in the %llu KiB set aside for "
                        "detection\n", ch + 1, si->width, si->height, room >> 10);
        return -1;
    }
    int p = path_take(ch);
    HD_RESULT r = HD_ERR_NOT_AVAIL;
    if (p < 0) goto bad;                /* every path past the display's is in use */
    r = hd_videodec_open(HD_VIDEODEC_IN(0, p), HD_VIDEODEC_OUT(0, p), &d->path);
    if (r != HD_OK) {
        path_give(p);
        goto bad;
    }
    d->path_no = p;
    HD_VIDEODEC_PATH_CONFIG dc;
    memset(&dc, 0, sizeof dc);
    dc.max_mem.codec_type = codec == VG_CODEC_H265 ? HD_CODEC_TYPE_H265 : HD_CODEC_TYPE_H264;
    dc.max_mem.dim.w = ALIGN_CEIL(si->width, 64);
    dc.max_mem.dim.h = ALIGN_CEIL(si->height, 64);
    dc.max_mem.frame_rate = 30;
    dc.max_mem.bs_counts = 8;
    dc.max_mem.max_ref_num = si->refs < 1 ? 1 : si->refs > 16 ? 16 : si->refs;
    dc.max_mem.max_bitrate = 8 * 1024 * 1024;
    dc.data_pool[0].mode = HD_VIDEODEC_POOL_ENABLE;
    dc.data_pool[0].counts = HD_VIDEODEC_SET_COUNT(3, 0);
    dc.data_pool[0].max_counts = HD_VIDEODEC_SET_COUNT(3, 0);
    dc.data_pool[1].mode = HD_VIDEODEC_POOL_DISABLE;
    dc.data_pool[2].mode = HD_VIDEODEC_POOL_DISABLE;
    dc.data_pool[3].mode = HD_VIDEODEC_POOL_DISABLE;
    HD_VIDEODEC_IN din = { .codec_type = dc.max_mem.codec_type };
    if ((r = hd_videodec_set(d->path, HD_VIDEODEC_PARAM_PATH_CONFIG, &dc)) != HD_OK ||
        (r = hd_videodec_set(d->path, HD_VIDEODEC_PARAM_IN, &din)) != HD_OK ||
        (r = hd_videodec_start(d->path)) != HD_OK) {
        hd_videodec_close(d->path);
        path_give(d->path_no);
        d->path_no = -1;
        goto bad;
    }
    d->bs_blk = hd_common_mem_get_block(HD_COMMON_MEM_USER_BLK, BS_MAX, DDR_ID0);
    d->bs_pa = d->bs_blk != HD_COMMON_MEM_VB_INVALID_BLK ? hd_common_mem_blk2pa(d->bs_blk) : 0;
    d->bs_va = d->bs_pa ? hd_common_mem_mmap(HD_COMMON_MEM_MEM_TYPE_CACHE, d->bs_pa, BS_MAX) : NULL;
    d->open = 1;
    d->budget = need;
    g_chan_used += need;
    if (!d->bs_va) {
        det_teardown(ch);
        r = HD_ERR_NOMEM;
        goto bad;
    }
    d->codec = codec;
    d->w = si->width;
    d->h = si->height;
    d->seq = d->seq_looked = 0;
    d->need_key = 1;
    pthread_mutex_unlock(&g_dlock);
    return 0;
bad:
    pthread_mutex_unlock(&g_dlock);
    fprintf(stderr, "novatek: CH%d detection decoder %s %ux%u: %d\n", ch + 1, vg_codec_name(codec), si->width,
            si->height, (int)r);
    return -1;
}

int hal_det_send(int ch, const vg_au_t *au)
{
    if (ch < 0 || ch >= DET_CH || !au || !au->len || au->len > BS_MAX) return -1;
    pthread_mutex_lock(&g_dlock);
    dch_t *d = &g_d[ch];
    if (!d->open) {
        pthread_mutex_unlock(&g_dlock);
        return -1;
    }
    if (d->qn == Q_MAX || d->qbytes + au->len > Q_BYTES) {
        /* behind: drop what waits, as the core's own queue does, and start
         * again at a keyframe (a P-frame without its references would
         * decode into nonsense) */
        q_drop(d);
        d->need_key = 1;
    }
    if (d->need_key && !au->key) {
        pthread_mutex_unlock(&g_dlock);
        return -1;
    }
    uint8_t *b = malloc(au->len);
    if (b) {
        memcpy(b, au->data, au->len);
        d->q[d->qn++] = (dq_t){ b, au->len, au->key };
        d->qbytes += au->len;
        d->need_key = 0;
        pthread_cond_signal(&g_dcond);
    } else {
        d->need_key = 1;
    }
    pthread_mutex_unlock(&g_dlock);
    return b ? 0 : -1;
}

void hal_det_reset(int ch)
{
    if (ch < 0 || ch >= DET_CH) return;
    pthread_mutex_lock(&g_dlock);
    dch_t *d = &g_d[ch];
    q_drop(d);
    if (d->open) {
        while (d->busy) pthread_cond_wait(&g_dcond, &g_dlock);
        hd_videodec_stop(d->path);
        hd_videodec_start(d->path);
        d->need_key = 1;
    }
    pthread_mutex_unlock(&g_dlock);
}

void hal_det_close(int ch)
{
    if (ch < 0 || ch >= DET_CH) return;
    pthread_mutex_lock(&g_dlock);
    det_teardown(ch);
    pthread_mutex_unlock(&g_dlock);
}

/* The scaler for looks: opened once, its input set for each picture. */
static HD_PATH_ID g_proc;
static int        g_proc_open;
static HD_COMMON_MEM_VB_BLK g_out_blk = HD_COMMON_MEM_VB_INVALID_BLK;
static UINTPTR    g_out_pa;
static UINT32     g_out_size;
static const uint8_t *g_out_va;     /* uncached: a face's frame picture (nvt_face.c) and the motion gate's luma */

static int proc_ready(void)
{
    if (g_proc_open) return 0;
    if (hd_videoproc_open(HD_VIDEOPROC_IN(DET_PROC_DEV, 0), HD_VIDEOPROC_OUT(DET_PROC_DEV, 0), &g_proc) != HD_OK)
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
    po.rect = (HD_URECT){ 0, 0, IN_W, IN_H };
    po.bg = (HD_DIM){ IN_W, IN_H };
    po.pxlfmt = HD_VIDEO_PXLFMT_YUV420;
    po.dir = HD_VIDEO_DIR_NONE;
    HD_VIDEO_FRAME t;
    memset(&t, 0, sizeof t);
    t.sign = MAKEFOURCC('V', 'F', 'R', 'M');
    t.pxlfmt = HD_VIDEO_PXLFMT_YUV420;
    t.dim = (HD_DIM){ IN_W, IN_H };
    g_out_size = hd_common_mem_calc_buf_size(&t);
    if (hd_videoproc_set(g_proc, HD_VIDEOPROC_PARAM_DEV_CONFIG, &pc) != HD_OK ||
        hd_videoproc_set(g_proc, HD_VIDEOPROC_PARAM_OUT, &po) != HD_OK || !g_out_size) {
        hd_videoproc_close(g_proc);
        return -1;
    }
    g_out_blk = hd_common_mem_get_block(HD_COMMON_MEM_USER_BLK, g_out_size, DDR_ID0);
    if (g_out_blk == HD_COMMON_MEM_VB_INVALID_BLK) {
        hd_videoproc_close(g_proc);
        return -1;
    }
    g_out_pa = hd_common_mem_blk2pa(g_out_blk);
    g_out_va = hd_common_mem_mmap(HD_COMMON_MEM_MEM_TYPE_NONCACHE, g_out_pa, g_out_size);
    g_proc_open = 1;
    return 0;
}

/* Channel ch's picture scaled into the look's frame *s. Under g_look_lock. */
static int scale(const HD_VIDEO_FRAME *dec, HD_VIDEO_FRAME *s)
{
    if (proc_ready() < 0) return -1;
    unsigned bw = (unsigned)dec->reserved[0], bh = (unsigned)dec->reserved[1];
    if (!bw || !bh || bw >= 0x10000) {
        bw = dec->dim.w;
        bh = dec->dim.h;
    }
    HD_VIDEOPROC_IN pin;
    memset(&pin, 0, sizeof pin);
    pin.dim = (HD_DIM){ bw, bh };
    pin.pxlfmt = dec->pxlfmt;
    pin.dir = HD_VIDEO_DIR_NONE;
    HD_VIDEOPROC_CROP crop;
    memset(&crop, 0, sizeof crop);
    crop.mode = HD_CROP_ON;
    crop.win.coord = (HD_DIM){ bw, bh };
    crop.win.rect = (HD_IRECT){ 0, 0, dec->dim.w, dec->dim.h };
    if (hd_videoproc_set(g_proc, HD_VIDEOPROC_PARAM_IN, &pin) != HD_OK ||
        hd_videoproc_set(g_proc, HD_VIDEOPROC_PARAM_IN_CROP, &crop) != HD_OK)
        return -1;
    memset(s, 0, sizeof *s);
    s->sign = MAKEFOURCC('V', 'F', 'R', 'M');
    s->ddr_id = DDR_ID0;
    s->pxlfmt = HD_VIDEO_PXLFMT_YUV420;
    s->dim = (HD_DIM){ IN_W, IN_H };
    s->phy_addr[0] = g_out_pa;
    s->blk = g_out_blk;
    HD_VIDEO_FRAME in = *dec;
    HD_VIDEO_FRAME out = *s;
    if (hd_videoproc_push_in_buf(g_proc, &in, &out, 500) != HD_OK) return -1;
    memset(&out, 0, sizeof out);
    if (hd_videoproc_pull_out_buf(g_proc, &out, 500) != HD_OK || out.phy_addr[0] != g_out_pa) return -1;
    *s = out;
    if (!s->phy_addr[1]) s->phy_addr[1] = g_out_pa + (UINTPTR)IN_W * IN_H;     /* chroma after luma */
    return 0;
}

/* ---- the motion gate (mgate.h) ----
 *
 * Before the engines, the scaled picture's luma decides whether the look is
 * worth them: a still scene is skipped, a forced cycle looks at it again
 * every so often. VIGIL_MGATE=off turns it off; VIGIL_MGATE="force_ms=3000,
 * ..." sets its parameters (mgate_params_parse); VIGIL_MGATE_STEP=<n> reads
 * every n-th pixel only. What it decided and what it cost are logged every
 * MGATE_LOG_S seconds, for measuring it on a recorder. */
#define MGATE_LOG_S 10

static int g_mgate_on = -1, g_mgate_step = 1;
static mgate_params_t g_mgate_p;
static unsigned long long g_mgate_us, g_mgate_pics, g_mgate_skips;
static long long g_mgate_logged;

static void mgate_setup(void)
{
    if (g_mgate_on >= 0) return;
    const char *e = getenv("VIGIL_MGATE"), *st = getenv("VIGIL_MGATE_STEP");
    g_mgate_on = !(e && (!strcmp(e, "off") || !strcmp(e, "0")));
    mgate_defaults(&g_mgate_p);
    if (g_mgate_on && e) mgate_params_parse(&g_mgate_p, e);
    if (st && atoi(st) > 0) g_mgate_step = atoi(st);
    fprintf(stderr, "novatek: motion gate %s (%dx%d, force %d ms x %d, step %d)\n", g_mgate_on ? "on" : "off",
            g_mgate_p.w, g_mgate_p.h, g_mgate_p.force_ms, g_mgate_p.force_frames, g_mgate_step);
}

/* What the gates did since the last line, every MGATE_LOG_S. Under g_look_lock. */
static void mgate_log(long long now)
{
    if (!g_mgate_logged) g_mgate_logged = now;
    if (now - g_mgate_logged < MGATE_LOG_S * 1000000LL || !g_mgate_pics) return;
    fprintf(stderr, "novatek: motion gate: %llu pictures, %llu skipped (%.0f %%), %.3f ms a picture;",
            g_mgate_pics, g_mgate_skips, 100.0 * g_mgate_skips / g_mgate_pics, g_mgate_us / 1000.0 / g_mgate_pics);
    for (int ch = 0; ch < DET_CH; ++ch) {
        const mgate_t *g = g_d[ch].gate;
        if (g && g->pictures)
            fprintf(stderr, " CH%d %llu/%llu looked (%llu forced), motion %.2f of %.2f;", ch + 1, g->looked,
                    g->pictures, g->forced, (double)g->motion, (double)g->mean_motion);
    }
    fputc('\n', stderr);
    g_mgate_logged = now;
    g_mgate_us = g_mgate_pics = g_mgate_skips = 0;
}

/* Whether channel d's scaled picture `s` is worth the engines. Under
 * g_look_lock. */
static int mgate_pass(dch_t *d, const HD_VIDEO_FRAME *s)
{
    mgate_setup();
    if (!g_mgate_on || !g_out_va) return 1;
    if (!d->gate) {
        if (!(d->gate = malloc(sizeof *d->gate))) return 1;
        mgate_init(d->gate, &g_mgate_p);
    }
    unsigned stride = s->loff[0] ? s->loff[0] : IN_W;
    if (stride < IN_W || (uint64_t)stride * IN_H > g_out_size) return 1;
    long long t0 = now_us();
    int pass = mgate_picture(d->gate, g_out_va, IN_W, IN_H, (int)stride, g_mgate_step, t0 / 1000);
    long long t1 = now_us();
    g_mgate_us += (unsigned long long)(t1 - t0);
    ++g_mgate_pics;
    if (!pass) ++g_mgate_skips;
    mgate_log(t1);
    return pass;
}

int hal_det_look(int ch, unsigned kinds, int min_score, hal_det_result_t *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof *out);
    if (ch < 0 || ch >= DET_CH) return -1;
    pthread_mutex_lock(&g_dlock);
    dch_t *d = &g_d[ch];
    if (!d->open || !d->have) {
        int rc = d->open ? 1 : -1;
        pthread_mutex_unlock(&g_dlock);
        return rc;
    }
    if (d->seq == d->seq_looked) {
        pthread_mutex_unlock(&g_dlock);
        return 1;
    }
    d->seq_looked = d->seq;
    d->held = 1;
    HD_VIDEO_FRAME pic = d->pic;
    pthread_mutex_unlock(&g_dlock);

    int rc = -1;
    long long t0 = now_us();
    pthread_mutex_lock(&g_look_lock);
    nvt_face_forget();
    int face_us = 0;
    HD_VIDEO_FRAME s;
    int skipped = 0, scaled = g_m.loaded && scale(&pic, &s) == 0;
    if (scaled && !mgate_pass(d, &s)) {
        /* a still scene: nothing found, nothing spent */
        skipped = 1;
        rc = 0;
    } else if (scaled) {
        nue2_list(&s);
        uint32_t in_bytes = 3u * IN_W * IN_H;
        if (nvt_engine_run(ENG_NUE2, (uint32_t)g_m.pa + g_m.nue2_off, 21 * 8) == 0 &&
            nvt_engine_run(ENG_CNN, (uint32_t)g_m.pa + g_m.prog_off, g_m.prog_size) == 0) {
            (void)in_bytes;
            yolo_level_t lv[3];
            const uint8_t *ov = nvt_engine_out(g_m.va, g_m.va_nc, g_m.out_lo, g_m.out_hi);
            for (int i = 0; i < 3; ++i) {
                const tensor_t *b = &g_m.out[2 * i], *c = &g_m.out[2 * i + 1];
                lv[i] = (yolo_level_t){ (const int16_t *)(ov + b->off), (const int16_t *)(ov + c->off),
                                        (int)b->w, (int)b->h, b->scale, c->scale };
            }
            yolo_det_t det[HAL_DET_OBJS];
            float conf = (min_score > 0 && min_score < 100 ? min_score : 45) / 100.f;
            int n = yolo_decode(lv, 3, YOLO_CLASSES, IN_W, IN_H, conf, 0.45f, det, HAL_DET_OBJS);
            for (int i = 0; i < n && out->n < HAL_DET_OBJS; ++i) {
                if (det[i].cls < 0 || det[i].cls >= YOLO_CLASSES || !(k_cls[det[i].cls].kind & kinds)) continue;
                hal_det_obj_t *o = &out->obj[out->n++];
                o->kind = k_cls[det[i].cls].kind;
                o->score = (int)(det[i].score * 100.f + 0.5f);
                o->x = det[i].x1 / IN_W;
                o->y = det[i].y1 / IN_H;
                o->w = (det[i].x2 - det[i].x1) / IN_W;
                o->h = (det[i].y2 - det[i].y1) / IN_H;
                snprintf(o->label, sizeof o->label, "%s", k_cls[det[i].cls].name);
            }
            if ((kinds & HAL_DET_FACE) && nvt_face_usable()) {
                /* the frame as the detector saw it, for a face's picture */
                nvt_face_frame_t fr = { 0 };
                unsigned ys = s.loff[0] ? s.loff[0] : IN_W, cs = s.loff[1] ? s.loff[1] : IN_W;
                if (g_out_va && s.phy_addr[1] >= g_out_pa &&
                    (uint64_t)(s.phy_addr[1] - g_out_pa) + (uint64_t)cs * (IN_H / 2) <= g_out_size &&
                    (uint64_t)ys * IN_H <= g_out_size)
                    fr = (nvt_face_frame_t){ g_out_va, g_out_va + (s.phy_addr[1] - g_out_pa), IN_W, IN_H, ys, cs };
                int fu = nvt_face_stage(ch, &pic, det, n, IN_W, IN_H, fr.y ? &fr : NULL, out);
                if (fu > 0) face_us = fu;
            }
            /* the gate learns what a find here usually scores */
            float best = 0;
            for (int i = 0; i < n; ++i)
                if (det[i].cls >= 0 && det[i].cls < 8 && (k_cls[det[i].cls].kind & kinds) && det[i].score > best)
                    best = det[i].score;
            if (d->gate) mgate_looked(d->gate, best, now_us() / 1000);
            rc = 0;
        }
    }
    long long took = now_us() - t0;
    if (rc == 0 && !skipped) {
        /* the engines' time: the look less the scaler's share, near enough
         * the whole (the scaler takes well under a millisecond) */
        g_busy_us += (unsigned long long)took;
        ++g_looks;
        /* the detector's own cost, the face stage's apart (nvt_face_stage_us) */
        unsigned was = __atomic_load_n(&g_m.look_us, __ATOMIC_RELAXED), det_us = (unsigned)(took - face_us);
        __atomic_store_n(&g_m.look_us, (unsigned)((was * 7 + det_us) / 8), __ATOMIC_RELAXED);
        out->engine_us = (unsigned)took;
    }
    pthread_mutex_unlock(&g_look_lock);

    pthread_mutex_lock(&g_dlock);
    d->held = 0;
    if (d->have_stale) {
        pic_free(&d->stale);
        d->have_stale = 0;
    }
    pthread_cond_broadcast(&g_dcond);
    pthread_mutex_unlock(&g_dlock);
    return rc;
}

int hal_det_still(int ch, int obj, int which, hal_pic_t *pic, int box[4])
{
    pthread_mutex_lock(&g_look_lock);
    int rc = nvt_face_still(ch, obj, which, pic, box);
    pthread_mutex_unlock(&g_look_lock);
    return rc;
}

void hal_det_stats(hal_det_stats_t *out)
{
    if (!out) return;
    pthread_mutex_lock(&g_look_lock);
    out->busy_us = g_busy_us;
    out->looks = g_looks;
    pthread_mutex_unlock(&g_look_lock);
}

/* Before HDAL goes (hal_shutdown): the decoder thread stopped, every
 * detection decoder closed, the scaler and the model's memory given back. */
void nvt_det_shutdown(void)
{
    pthread_mutex_lock(&g_dlock);
    if (g_dthread_up) {
        g_dstop = 1;
        pthread_cond_broadcast(&g_dcond);
        pthread_mutex_unlock(&g_dlock);
        pthread_join(g_dthread, NULL);
        pthread_mutex_lock(&g_dlock);
        g_dthread_up = 0;
        g_dstop = 0;
    }
    for (int ch = 0; ch < DET_CH; ++ch) det_teardown(ch);
    pthread_mutex_unlock(&g_dlock);
    pthread_mutex_lock(&g_look_lock);
    nvt_face_shutdown();
    if (g_proc_open) {
        hd_videoproc_close(g_proc);
        g_proc_open = 0;
    }
    if (g_out_va) hd_common_mem_munmap((void *)g_out_va, g_out_size);
    g_out_va = NULL;
    if (g_out_blk != HD_COMMON_MEM_VB_INVALID_BLK) hd_common_mem_release_block(g_out_blk);
    g_out_blk = HD_COMMON_MEM_VB_INVALID_BLK;
    if (g_m.loaded) {
        close(g_m.fd);
        g_m.fd = -1;
        if (g_m.va_nc) hd_common_mem_munmap((void *)g_m.va_nc, g_m.size);
        g_m.va_nc = NULL;
        hd_common_mem_free(g_m.pa, g_m.va);
        g_m.va = NULL;
        g_m.loaded = 0;
    }
    pthread_mutex_unlock(&g_look_lock);
}
