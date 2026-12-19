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
 * Plates (nvt_lpr.c, src/platform/lpr) are read from single keyframes of
 * a camera's main stream (hal_detect.h): one more decoder, shared by the
 * cameras, opened at the stream's size when a keyframe comes and given
 * back when none has for a while (hal_det_plate_close); a videoproc
 * device crops each vehicle's plate area from that picture at full
 * resolution, so the picture is never scaled whole.
 *
 * The network is loaded and run through nvt_net.h. The arena and the
 * pictures come from the user pool, which hal_novatek's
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
#include "models.h"
#include "nvt_lpr.h"
#include "nvt_net.h"
#include "mblock.h"
#include "mgate.h"
#include "sp420.h"
#include "yolo.h"
#include "vg_thread.h"

/* ---- sizes ---- */

#define DET_CH          CHANNEL_MAX             /* channels that may be looked at (by number) */
#define DET_PROC_DEV    120                     /* the videoproc device that scales for looks */
#define IN_W            640
#define IN_H            384
#define DET_STILL_DEV   123                     /* the one that untiles a picture decoded on the side (nvt_still) */
#define DET_LPR_DEV     121                     /* the one that crops a vehicle for its plate */
#define LPR_CROP_MIN    64                      /* the least window it crops without enlarging it */
#define BS_SUB          (1u << 20)              /* an access unit of a sub-stream, at most */
#define BS_MAIN         (4u << 20)              /* of a main stream (looked at where a camera has no other) */
#define BS_GROW_MAX     (8u << 20)              /* a block grown for a larger access unit (bs_grow), at most */
#define SUB_MAX_PX      (1920u * 1088u)         /* a picture larger than this is a main stream's */
#define DEC_MAX_W       4096                    /* a stream looked at, at most: a main stream, for plates */
#define DEC_MAX_H       2176
#define Q_MAX           16
#define LOOK_US_DEFAULT 15300u                  /* until measured: NT98332, nvtnpu-models yolov8n */
#define PLATE_US_DEFAULT 30000u                 /* a look's plate stage until measured: the spotter, and the
                                                 * STN and recognizer once or twice (NT98566: 6 + 0.1 + 10.6 ms) */
/* Detection's ask grows by the plates' whatever the cameras: the plate
 * networks and the vehicle's picture (LPR_SHARED_KB), and the keyframes'
 * decoder (key_kb: at the Mode's largest picture, else LPR_KEY_KB). */
#define LPR_KEY_KB      (24u * 1024u)           /* the keyframes' decoder at 4096x2176: one picture (14.7 MiB,
                                                 * 13.7 measured at 3840x2176) and a bitstream block of up
                                                 * to 8 MiB */
#define LPR_SHARED_KB   (16u * 1024u)           /* the networks (12.8 MB) and the vehicle's 832x512 picture */
/* HDAL's YUV420 here is Cr first (NUE2's YUV mode 1, as nue2_list
 * takes it); the plate reader wants Cb first. */
#define LOOK_CR_FIRST   1
#define MODEL_NAME      "yolov8n.nvtm"
#define DET_MIN_KB      (24u * 1024u)           /* the shared part (10.3 MB) and a 1080p channel (10.4 MB) */
#ifndef VIGIL_MODELS_DIR
#define VIGIL_MODELS_DIR "/usr/share/vigil/models"
#endif

/* nvtnpu-models' yolov8n classes: the core's table (yolo_classes), which
 * the class filters of Recorder events name too */
#define k_cls yolo_classes

/* ---- the model ---- */

static struct {
    int       loaded, failed;
    int       failed_for_good;      /* tried and refused: no detection until vigild starts again */
    nvt_net_t net;
    const nvt_tensor_t *in, *out[6]; /* p0b, p0c, p1b, p1c, p2b, p2c */
    unsigned  look_us;
    LprReader *lpr;                 /* the plate reader, opened at the first look for plates */
    int       lpr_failed;           /* its set refused: none until another set is chosen */
    char      lpr_set[64];          /* models.plates when the reader opened ("" none chosen) */
    unsigned  lpr_gen;              /* bumped with each reader opened: the channels' votes are its */
    unsigned  plate_us;             /* a look's plate stage, when it ran (moving average) */
} g_m;

static pthread_mutex_t g_look_lock = PTHREAD_MUTEX_INITIALIZER;   /* the engines, the model */
static unsigned long long g_busy_us, g_looks;

static long long now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

static const char *models_dir(void)
{
    const char *d = getenv("VIGIL_MODELS");
    return d && *d ? d : VIGIL_MODELS_DIR;
}

static void model_path(char *out, size_t cap)
{
    snprintf(out, cap, "%s/%s", models_dir(), MODEL_NAME);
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
/* The DEI motion measure's destination: what the engine writes besides a
 * channel's reference and nobody reads (one for all), from the user pool
 * as the references are (dch_t): the kernel had no 240 KiB in one piece
 * for them on an NT98321 that had run for a day. Counted in shared_bytes
 * once made. */
static HD_COMMON_MEM_VB_BLK g_dm_dst_blk = HD_COMMON_MEM_VB_INVALID_BLK;
static UINTPTR g_dm_dst_pa;
static unsigned long long g_dm_dst_bytes;

void nvt_det_reserved(unsigned kb) { __atomic_store_n(&g_reserved_kb, kb, __ATOMIC_RELAXED); }

/* Detection can be offered: the engine and the model are there, the
 * memory for it was set aside, and the model did not fail to load. */
static int det_usable(void)
{
    return det_possible() && __atomic_load_n(&g_reserved_kb, __ATOMIC_RELAXED) >= DET_MIN_KB &&
           !__atomic_load_n(&g_m.failed_for_good, __ATOMIC_RELAXED);
}

/* Whether a whole plate set is there (nvt_lpr_files: the one chosen, where
 * models_path finds it), looked for at most every LPR_LOOKUP_S seconds:
 * hal_det_caps asks often, and a set downloaded or copied in is picked up
 * without a restart. */
#define LPR_LOOKUP_S 10
/* g_lpr_find_lock is held across the look in the directories, which may
 * be an NFS share that stopped answering: never taken by a look, which
 * reads g_lpr_found as last found. g_lpr_fail_lock is never held across
 * file I/O. */
static pthread_mutex_t g_lpr_find_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_lpr_fail_lock = PTHREAD_MUTEX_INITIALIZER;
static int       g_lpr_found;
static long long g_lpr_found_at;
static char      g_lpr_failed_set[64];  /* the set whose networks were refused (g_m.lpr_failed) */

static int lpr_possible(void)
{
    if (!det_possible()) return 0;
    pthread_mutex_lock(&g_lpr_find_lock);
    long long now = now_us() / 1000000;
    if (!g_lpr_found_at || now - g_lpr_found_at >= LPR_LOOKUP_S) {
        char dir[MODELS_PATH];
        LprFiles f;
        __atomic_store_n(&g_lpr_found, nvt_lpr_files(0, dir, sizeof dir, &f), __ATOMIC_RELAXED);
        g_lpr_found_at = now;
        /* another set chosen than the one refused: it is tried */
        char set[sizeof g_lpr_failed_set];
        models_plates(set, sizeof set);
        pthread_mutex_lock(&g_lpr_fail_lock);
        if (__atomic_load_n(&g_m.lpr_failed, __ATOMIC_RELAXED) && strcmp(set, g_lpr_failed_set))
            __atomic_store_n(&g_m.lpr_failed, 0, __ATOMIC_RELAXED);
        pthread_mutex_unlock(&g_lpr_fail_lock);
    }
    pthread_mutex_unlock(&g_lpr_find_lock);
    return __atomic_load_n(&g_lpr_found, __ATOMIC_RELAXED);
}

static unsigned key_kb(void);

unsigned nvt_det_reserve_kb(void)
{
    /* the arena (7.8 MB), the scaled picture, and per channel looked at a
     * bitstream block and two decoded pictures of a D1 / 720p sub-stream;
     * and the plates' (asked before the disks are mounted, so whenever
     * detection can be: the plate set may be on the recording disk or a
     * share, models.h) */
    return det_possible() ? 96u * 1024u + nvt_face_reserve_kb() + nvt_face_embed_need_kb() + LPR_SHARED_KB + key_kb()
                          : 0;
}

/* Plates have their room: the detector's least (its shared part and a
 * channel) and the plates' whole, in what pools_init found set aside (on
 * an NT98321 less than detection asks for; on an NA51103 whose pools an
 * earlier vigild laid out, what that one asked for). What is left is the
 * channels', each counted as it opens (chan_bytes, the keyframes' decoder
 * as it opens). */
static int lpr_room(void)
{
    return __atomic_load_n(&g_reserved_kb, __ATOMIC_RELAXED) >= DET_MIN_KB + LPR_SHARED_KB + key_kb();
}

/* Plates can be offered (hal_det_caps): detection can, the plate model is
 * whole, its memory was set aside, and it did not fail to load. For a
 * look: the set as hal_det_caps last found it (recdet asks
 * that on a thread of its own every few seconds), with no file looked at,
 * so a share that stopped answering does not stop every camera's looks. */
static int lpr_usable_now(void)
{
    return det_usable() && lpr_room() && __atomic_load_n(&g_lpr_found, __ATOMIC_RELAXED) &&
           !__atomic_load_n(&g_m.lpr_failed, __ATOMIC_RELAXED);
}

/* The least room worth detecting in (pools_init gives less memory than
 * nvt_det_reserve_kb asks where that is all there is: an NT98321's HDAL
 * memory beside its analog inputs' pools): the shared part and one
 * channel of a 1080p stream. */
unsigned nvt_det_min_kb(void) { return det_possible() ? DET_MIN_KB : 0; }

/* The Mode's largest main stream decoded (nvt_det_set_max: 0 x 0, none
 * chosen): the plates' keyframe decoder is held back at its size, and a
 * keyframe larger is not read (its camera's full screen shows the
 * sub-stream too). */
static unsigned g_max_w, g_max_h;

void nvt_det_set_max(unsigned w, unsigned h)
{
    g_max_w = w;
    g_max_h = h;
}

static UINT32 pic_bytes(vg_codec_t c, unsigned w, unsigned h);

unsigned nvt_det_key_kb(unsigned w, unsigned h)
{
    /* one picture and a main stream's bitstream block */
    return (unsigned)(((unsigned long long)pic_bytes(VG_CODEC_H265, w, h) + BS_MAIN + 1023) >> 10);
}

/* The keyframes' decoder held back: at the Mode's largest picture, else
 * the most it takes (LPR_KEY_KB). */
static unsigned key_kb(void) { return g_max_w && g_max_h ? nvt_det_key_kb(g_max_w, g_max_h) : LPR_KEY_KB; }

static unsigned long long chan_bytes(vg_codec_t c, unsigned w, unsigned h);

unsigned nvt_det_chan_kb(unsigned w, unsigned h)
{
    return (unsigned)((chan_bytes(VG_CODEC_H265, w, h) + 1023) >> 10);
}

void nvt_det_budget(hal_mem_budget_t *b)
{
    b->analytics = access("/dev/nvt_ai_module0", R_OK | W_OK) == 0;
    /* the scaled picture and the motion measure's destination */
    b->det_kb = (ALIGN_CEIL(IN_W * IN_H * 3 / 2, 4096) >> 10) + 240;
    /* the vehicle's 832x512 picture beside the plate networks (LPR_SHARED_KB's rest) */
    b->plate_kb = (ALIGN_CEIL(832 * 512 * 3 / 2, 4096) >> 10) + 1024;
    /* FACE_RESERVE_KB less YuNet's arena: the crops and the list */
    b->face_kb = nvt_face_reserve_kb() > 1024 ? nvt_face_reserve_kb() - 1024 : 0;
    /* the aligned 112x112 face and SFace's list */
    b->embed_kb = 64;
    /* nvtnpu-models' networks: yolov8n, lpr-world-v2 (spotter, STN,
     * recognizer), yunet-160x160, sface-112; their headers say their own
     * once the files are there */
    b->det_arena_kb = 7576;
    b->plate_arena_kb = 13100;
    b->face_arena_kb = 1007;
    b->embed_arena_kb = 22701;
    b->det_us = LOOK_US_DEFAULT;
    b->plate_us = PLATE_US_DEFAULT;
    b->face_us = nvt_face_stage_us();
    b->embed_us = nvt_face_embed_us();
    b->npu_us = 1000000;
}

static UINT32 dec_sign(vg_codec_t c);

/* A decoded picture's block of a w x h stream, as dec_one sizes it. */
static UINT32 pic_bytes(vg_codec_t c, unsigned w, unsigned h)
{
    HD_VIDEO_FRAME f;
    memset(&f, 0, sizeof f);
    f.sign = dec_sign(c);
    f.ddr_id = DDR_ID0;
    f.dim.w = ALIGN_CEIL(w, 64);
    f.dim.h = ALIGN_CEIL(h, 64);
    return hd_common_mem_calc_buf_size(&f);
}

/* A channel's worst case in the user pool: its bitstream block and three
 * pictures (the latest, one a look holds, the one being decoded), each as
 * dec_one sizes it. */
static unsigned long long chan_bytes(vg_codec_t c, unsigned w, unsigned h)
{
    unsigned long long bs = (unsigned long long)w * h > SUB_MAX_PX ? BS_MAIN : BS_SUB;
    return bs + 3ull * pic_bytes(c, w, h);
}

/* The part of the room every look shares: the model (its arena and list),
 * the scaled picture, the face stage's, the plates' where they have room. */
static unsigned long long pd_held_back(void);

static unsigned long long shared_bytes(void)
{
    return (unsigned long long)g_m.net.size + ALIGN_CEIL(IN_W * IN_H * 3 / 2, 4096) +
           ((unsigned long long)nvt_face_reserve_kb() << 10) + (lpr_room() ? (unsigned long long)LPR_SHARED_KB << 10 : 0) +
           g_dm_dst_bytes + ((unsigned long long)nvt_face_embed_kb() << 10);
}

/* Loads, relocates and readies the model. Under g_look_lock. 0, -1. */
static int model_load(void)
{
    if (g_m.loaded) return 0;
    if (g_m.failed) return -1;
    g_m.failed = 1;
    char path[256];
    model_path(path, sizeof path);
    /* the NUE2 list lives past the arena, in the same allocation */
    if (nvt_net_load(path, 512, "vigil-det", &g_m.net) < 0) return -1;
    const nvt_net_t *n = &g_m.net;
    int nin = 0, nout = 0;
    for (int i = 0; i < n->nt; ++i) {
        if (n->t[i].flags & NVT_T_INPUT) {
            g_m.in = &n->t[i];
            ++nin;
        } else if (nout < 6) {
            g_m.out[nout++] = &n->t[i];
        }
    }
    /* the network this file holds: 640x384 planar uint8 R, G, B in (flags 1 | 4), six maps out */
    /* the outputs as yolo.h reads them: per stride 8, 16, 32 a box map of
     * 64 and a class map of 8 channels, int16, at the input's size over the stride */
    int shapes_ok = nout == 6;
    for (int l = 0; shapes_ok && l < 3; ++l) {
        const nvt_tensor_t *b = g_m.out[2 * l], *c = g_m.out[2 * l + 1];
        unsigned st = 8u << l;
        shapes_ok = b->c == 64 && c->c == 8 && b->bytes == 2 && c->bytes == 2 && b->w == IN_W / st &&
                    b->h == IN_H / st && c->w == b->w && c->h == b->h && b->scale > 0 && c->scale > 0;
    }
    if (nin != 1 || !shapes_ok || g_m.in->c != 3 || g_m.in->w != IN_W || g_m.in->h != IN_H || g_m.in->bytes != 1 ||
        !(g_m.in->flags & NVT_T_IMAGE)) {
        fprintf(stderr, "novatek: %s: not the 640x384 YOLOv8n this expects\n", path);
        nvt_net_free(&g_m.net);
        return -1;
    }
    if (nvt_engine_open() < 0) {
        nvt_net_free(&g_m.net);
        return -1;
    }
    __atomic_store_n(&g_m.look_us, LOOK_US_DEFAULT, __ATOMIC_RELAXED);
    __atomic_store_n(&g_m.loaded, 1, __ATOMIC_RELEASE);
    g_m.failed = 0;
    fprintf(stderr, "novatek: detection model %s, %u bytes at %#lx\n", path, n->arena, (unsigned long)n->pa);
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
    uint32_t in = (uint32_t)g_m.net.pa + g_m.in->off, plane = IN_W * IN_H;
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
    memcpy(g_m.net.va + g_m.net.tail_off, l, (size_t)n * 8);
    hd_common_mem_flush_cache(g_m.net.va + g_m.net.tail_off, (unsigned)n * 8);
}

/* ---- the DEI motion module (the motion measure below) ---- */

/* opennovatek's include/kdrv_videoprocess/dei_motion_abi.h */
#define DM_SLOTS 64
#define DM_RESET (1u << 0)
typedef struct {
    uint32_t slot, flags;
    uint64_t luma_pa, ref_pa, dst_pa;
    uint16_t w, h, stride;
    uint8_t  mult, y_var;
    uint32_t status, eng_us;
    uint16_t rows, cols, blocks, first;
    uint32_t map[34];
} dm_req_t;
#define DM_IOC_RUN    _IOWR('D', 1, dm_req_t)
#define DM_IOC_FORGET _IOW('D', 2, uint32_t)

_Static_assert(MBLOCK_ROWS <= HAL_DET_MAP_ROWS && MBLOCK_COLS <= 32, "a DEI map fits hal_det_result_t's");

static int g_dm_fd = -1;            /* /dev/dei_motion, -1 not open */
static long long g_dm_open_ms;      /* its open last tried (ms): again a minute on, the module loaded since */
static int g_dm_said;               /* its absence said */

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
    size_t            bs_size;      /* an access unit at most, and twice it queued at most */
    int               bs_refused;   /* bs_grow found no room once: said */
    LprChan          *lpr;          /* its plate reads (the look's, under g_look_lock), NULL none yet */
    unsigned          lpr_gen;      /* the reader they were voted with (g_m.lpr_gen) */
    unsigned          pf_w, pf_h;   /* its main stream's size (hal_det_plate_frame), 0 unknown */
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
    mgate_t          *mg;           /* its CPU motion measure (the look's, under g_look_lock), NULL none yet */
    int               dm_fresh;     /* its DEI slot holds its last picture measured */
    HD_COMMON_MEM_VB_BLK dm_ref_blk; /* its DEI reference (user pool, in its budget), INVALID none */
    UINTPTR           dm_ref_pa;
    unsigned long long dm_ref_bytes;
    long long         dm_retry_ms;  /* the DEI failed it: the CPU measures it until then */
    mblock_t         *mb;           /* its DEI map's habitual blocks (the look's), NULL none yet */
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
    if (a->len > d->bs_size) return -1;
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
    UINT32 sz = pic_bytes(d->codec, d->w, d->h);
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
    vg_thread_name("det-decode");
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

static void mem_now(hal_det_caps_t *out);

/* Face search's model file there and what it needs, looked for at most
 * every LPR_LOOKUP_S seconds: hal_det_caps is asked often, from the UI's
 * thread too, and the models directory may be a share. */
static pthread_mutex_t g_emb_lock = PTHREAD_MUTEX_INITIALIZER;
static int       g_emb_there;
static unsigned  g_emb_need_kb;
static long long g_emb_at;

static void embed_lookup(void)
{
    pthread_mutex_lock(&g_emb_lock);
    long long now = now_us() / 1000000;
    if (!g_emb_at || now - g_emb_at >= LPR_LOOKUP_S) {
        g_emb_there = nvt_face_embed_there();
        g_emb_need_kb = g_emb_there ? nvt_face_embed_need_kb() : 0;
        g_emb_at = now;
    }
    pthread_mutex_unlock(&g_emb_lock);
}

static int embed_there_cached(void)
{
    embed_lookup();
    return __atomic_load_n(&g_emb_there, __ATOMIC_RELAXED);
}

/* Face search's network fits detection's room beside what is held now. */
static int embed_room(void)
{
    embed_lookup();
    unsigned long long need = (unsigned long long)__atomic_load_n(&g_emb_need_kb, __ATOMIC_RELAXED) << 10;
    unsigned long long room = (unsigned long long)__atomic_load_n(&g_reserved_kb, __ATOMIC_RELAXED) << 10;
    pthread_mutex_lock(&g_dlock);
    int ok = need && shared_bytes() + pd_held_back() + g_chan_used + need <= room;
    pthread_mutex_unlock(&g_dlock);
    return ok;
}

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
    } else {
        /* the model there (it did not load) or not: the screen says which */
        snprintf(out->why_face, sizeof out->why_face, "The face model did not load (see the log)");
    }
    /* plates: their room, a whole set, not refused; each kept, for why not */
    int room = lpr_room(), found = room ? lpr_possible() : 0,
        failed = __atomic_load_n(&g_m.lpr_failed, __ATOMIC_RELAXED);
    if (room && found && !failed) {
        out->kinds |= HAL_DET_PLATE;
        unsigned pu = __atomic_load_n(&g_m.plate_us, __ATOMIC_RELAXED);
        out->look_us[3] = pu ? pu : PLATE_US_DEFAULT;
    } else {
        char set[64];
        models_plates(set, sizeof set);
        /* too little room: whether a set is there does not matter, and is
         * not looked for (lpr_possible walks the directories) */
        models_plate_why(set, room ? found : 1, room, __atomic_load_n(&g_reserved_kb, __ATOMIC_RELAXED),
                         DET_MIN_KB + LPR_SHARED_KB + key_kb(), failed, out->why_plate, sizeof out->why_plate);
    }
    out->budget_us = 1000000;
    out->max_channels = det_paths() < DET_CH ? det_paths() : DET_CH;
    out->in_w = IN_W;
    out->in_h = IN_H;
    /* faces' likeness: nvtnpu-models' sface-112 where it is (models.h),
     * with its room (hal_det_face_embed) */
    if (!(out->kinds & HAL_DET_FACE))
        snprintf(out->why_embed, sizeof out->why_embed, "Face search needs face detection");
    else if (!embed_there_cached())
        snprintf(out->why_embed, sizeof out->why_embed, "No face search model (%s)", MODELS_FACE_EMB);
    else if (!nvt_face_embed_kb() && !embed_room())
        snprintf(out->why_embed, sizeof out->why_embed, "Too little video memory for face search: %u MB more needed",
                 (__atomic_load_n(&g_emb_need_kb, __ATOMIC_RELAXED) + 1023) / 1024);
    else
        out->face_embed = 1;
    /* the DEI motion module (open_dei_motion.ko) loaded: its map for the heatmap */
    out->motion_map = access("/dev/dei_motion", F_OK) == 0;
    mem_now(out);
}

static void det_teardown(int ch)
{
    dch_t *d = &g_d[ch];
    if (!d->open) return;
    q_drop(d);
    /* a decode or a look of it in flight finishes first: its paths and blocks go after */
    while (d->held || d->busy) pthread_cond_wait(&g_dcond, &g_dlock);
    /* no look holds it: a new camera's measure learns its scene afresh */
    free(d->mg);
    d->mg = NULL;
    free(d->mb);
    d->mb = NULL;
    if ((d->dm_fresh || d->dm_ref_pa) && g_dm_fd >= 0) {
        uint32_t slot = (uint32_t)ch;
        ioctl(g_dm_fd, DM_IOC_FORGET, &slot);
    }
    d->dm_fresh = 0;
    if (d->dm_ref_blk != HD_COMMON_MEM_VB_INVALID_BLK) hd_common_mem_release_block(d->dm_ref_blk);
    d->dm_ref_blk = HD_COMMON_MEM_VB_INVALID_BLK;
    d->dm_ref_pa = 0;
    d->dm_ref_bytes = 0;
    d->dm_retry_ms = 0;
    if (d->have) pic_free(&d->pic);
    if (d->have_stale) pic_free(&d->stale);
    d->have = d->have_stale = 0;
    hd_videodec_stop(d->path);
    hd_videodec_close(d->path);
    path_give(d->path_no);
    d->path_no = -1;
    if (d->bs_va) hd_common_mem_munmap(d->bs_va, d->bs_size);
    /* no look holds it (waited for above): a new camera's reads start afresh */
    lpr_chan_free(d->lpr);
    d->lpr = NULL;
    if (d->bs_blk != HD_COMMON_MEM_VB_INVALID_BLK) hd_common_mem_release_block(d->bs_blk);
    d->bs_va = NULL;
    d->bs_blk = HD_COMMON_MEM_VB_INVALID_BLK;
    g_chan_used -= d->budget;
    d->budget = 0;
    d->open = 0;
}

/* Decoder path p opened, set up for `codec` at w x h with `refs` reference
 * pictures and `bufs` pictures in flight, and started. HD_OK, or why not
 * (closed again). */
static HD_RESULT dec_path_open(int p, vg_codec_t codec, unsigned w, unsigned h, int refs, int bufs, HD_PATH_ID *path)
{
    HD_RESULT r = hd_videodec_open(HD_VIDEODEC_IN(0, p), HD_VIDEODEC_OUT(0, p), path);
    if (r != HD_OK) return r;
    HD_VIDEODEC_PATH_CONFIG dc;
    memset(&dc, 0, sizeof dc);
    dc.max_mem.codec_type = codec == VG_CODEC_H265 ? HD_CODEC_TYPE_H265 : HD_CODEC_TYPE_H264;
    dc.max_mem.dim.w = ALIGN_CEIL(w, 64);
    dc.max_mem.dim.h = ALIGN_CEIL(h, 64);
    dc.max_mem.frame_rate = 30;
    dc.max_mem.bs_counts = 8;
    dc.max_mem.max_ref_num = refs < 1 ? 1 : refs > 16 ? 16 : refs;
    dc.max_mem.max_bitrate = 8 * 1024 * 1024;
    dc.data_pool[0].mode = HD_VIDEODEC_POOL_ENABLE;
    dc.data_pool[0].counts = HD_VIDEODEC_SET_COUNT(bufs, 0);
    dc.data_pool[0].max_counts = HD_VIDEODEC_SET_COUNT(bufs, 0);
    dc.data_pool[1].mode = HD_VIDEODEC_POOL_DISABLE;
    dc.data_pool[2].mode = HD_VIDEODEC_POOL_DISABLE;
    dc.data_pool[3].mode = HD_VIDEODEC_POOL_DISABLE;
    HD_VIDEODEC_IN din = { .codec_type = dc.max_mem.codec_type };
    if ((r = hd_videodec_set(*path, HD_VIDEODEC_PARAM_PATH_CONFIG, &dc)) != HD_OK ||
        (r = hd_videodec_set(*path, HD_VIDEODEC_PARAM_IN, &din)) != HD_OK ||
        (r = hd_videodec_start(*path)) != HD_OK)
        hd_videodec_close(*path);
    return r;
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
            g_d[i].dm_ref_blk = HD_COMMON_MEM_VB_INVALID_BLK;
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
    if (shared_bytes() + pd_held_back() + g_chan_used + need > room) {
        pthread_mutex_unlock(&g_dlock);
        fprintf(stderr, "novatek: CH%d detection decoder %ux%u: no room left in the %llu KiB set aside for "
                        "detection\n", ch + 1, si->width, si->height, room >> 10);
        return -1;
    }
    int p = path_take(ch);
    HD_RESULT r = HD_ERR_NOT_AVAIL;
    if (p < 0) goto bad;                /* every path past the display's is in use */
    if ((r = dec_path_open(p, codec, si->width, si->height, si->refs, 3, &d->path)) != HD_OK) {
        path_give(p);
        goto bad;
    }
    d->path_no = p;
    d->bs_size = (size_t)si->width * si->height > SUB_MAX_PX ? BS_MAIN : BS_SUB;
    d->bs_blk = hd_common_mem_get_block(HD_COMMON_MEM_USER_BLK, (UINT32)d->bs_size, DDR_ID0);
    d->bs_pa = d->bs_blk != HD_COMMON_MEM_VB_INVALID_BLK ? hd_common_mem_blk2pa(d->bs_blk) : 0;
    d->bs_va = d->bs_pa ? hd_common_mem_mmap(HD_COMMON_MEM_MEM_TYPE_CACHE, d->bs_pa, (UINT32)d->bs_size) : NULL;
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
    d->bs_refused = 0;
    pthread_mutex_unlock(&g_dlock);
    return 0;
bad:
    pthread_mutex_unlock(&g_dlock);
    fprintf(stderr, "novatek: CH%d detection decoder %s %ux%u: %d\n", ch + 1, vg_codec_name(codec), si->width,
            si->height, (int)r);
    return -1;
}

/* Channel ch's bitstream block made big enough for an access unit of len
 * bytes. The block is sized by the picture (BS_SUB, BS_MAIN), but a main
 * stream read for plates can be 1080p, under SUB_MAX_PX, and a 4K
 * keyframe can pass 4 MiB at a high bit rate: such a keyframe dropped is
 * every picture up to the next one lost. Under g_dlock; 0, or -1 when it
 * does not fit the room set aside (or the pool). */
static int bs_grow(int ch, size_t len)
{
    dch_t *d = &g_d[ch];
    if (len > BS_GROW_MAX) return -1;
    size_t want = (len + len / 4 + (1u << 20) - 1) & ~(size_t)((1u << 20) - 1);
    if (want > BS_GROW_MAX) want = BS_GROW_MAX;
    /* dec_one copies into the block: the one decoding finishes first */
    while (d->open && d->busy) pthread_cond_wait(&g_dcond, &g_dlock);
    if (!d->open) return -1;
    if (len <= d->bs_size) return 0;
    unsigned long long more = want - d->bs_size;
    unsigned long long room = (unsigned long long)__atomic_load_n(&g_reserved_kb, __ATOMIC_RELAXED) << 10;
    HD_COMMON_MEM_VB_BLK blk = HD_COMMON_MEM_VB_INVALID_BLK;
    UINTPTR pa = 0;
    void *va = NULL;
    if (shared_bytes() + pd_held_back() + g_chan_used + more <= room &&
        (blk = hd_common_mem_get_block(HD_COMMON_MEM_USER_BLK, (UINT32)want, DDR_ID0)) != HD_COMMON_MEM_VB_INVALID_BLK &&
        (pa = hd_common_mem_blk2pa(blk)) != 0)
        va = hd_common_mem_mmap(HD_COMMON_MEM_MEM_TYPE_CACHE, pa, (UINT32)want);
    if (!va) {
        if (blk != HD_COMMON_MEM_VB_INVALID_BLK) hd_common_mem_release_block(blk);
        if (!d->bs_refused) {
            d->bs_refused = 1;
            fprintf(stderr, "novatek: CH%d detection: no room for a %zu-byte access unit (a block of %zu KiB): "
                            "pictures until the next keyframe are lost\n", ch + 1, len, want >> 10);
        }
        return -1;
    }
    hd_common_mem_munmap(d->bs_va, d->bs_size);
    hd_common_mem_release_block(d->bs_blk);
    fprintf(stderr, "novatek: CH%d detection: bitstream block %zu KiB, for a %zu-byte access unit\n", ch + 1,
            want >> 10, len);
    d->bs_blk = blk;
    d->bs_pa = pa;
    d->bs_va = va;
    d->bs_size = want;
    d->budget += more;
    g_chan_used += more;
    return 0;
}

int hal_det_send(int ch, const vg_au_t *au)
{
    if (ch < 0 || ch >= DET_CH || !au || !au->len) return -1;
    pthread_mutex_lock(&g_dlock);
    dch_t *d = &g_d[ch];
    if (!d->open) {
        pthread_mutex_unlock(&g_dlock);
        return -1;
    }
    if (au->len > d->bs_size && bs_grow(ch, au->len) < 0) {
        /* what follows it refers to it: nothing is decoded until a keyframe */
        if (d->open) d->need_key = 1;
        pthread_mutex_unlock(&g_dlock);
        return -1;
    }
    if (d->qn == Q_MAX || d->qbytes + au->len > 2 * d->bs_size) {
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
static const uint8_t *g_out_va;     /* uncached: a face's frame picture (nvt_face.c), the CPU's motion measure */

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

/* ---- plates (nvt_lpr.c, src/platform/lpr) ---- */

/* The cropper for plates: a second videoproc device, its output the
 * reader's look of a vehicle, LPR_ROI_W x LPR_ROI_H, read by the CPU
 * through an uncached mapping (the scaler wrote it). */
static HD_PATH_ID g_lproc;
static int        g_lproc_open;
static HD_COMMON_MEM_VB_BLK g_lout_blk = HD_COMMON_MEM_VB_INVALID_BLK;
static UINTPTR    g_lout_pa;
static UINT32     g_lout_size;
static const uint8_t *g_lout_va;
static uint8_t    g_look_nv12[LPR_ROI_W * LPR_ROI_H * 3 / 2];

static int lproc_ready(void)
{
    if (g_lproc_open) return 0;
    if (hd_videoproc_open(HD_VIDEOPROC_IN(DET_LPR_DEV, 0), HD_VIDEOPROC_OUT(DET_LPR_DEV, 0), &g_lproc) != HD_OK)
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
    po.rect = (HD_URECT){ 0, 0, LPR_ROI_W, LPR_ROI_H };
    po.bg = (HD_DIM){ LPR_ROI_W, LPR_ROI_H };
    po.pxlfmt = HD_VIDEO_PXLFMT_YUV420;
    po.dir = HD_VIDEO_DIR_NONE;
    HD_VIDEO_FRAME t;
    memset(&t, 0, sizeof t);
    t.sign = MAKEFOURCC('V', 'F', 'R', 'M');
    t.pxlfmt = HD_VIDEO_PXLFMT_YUV420;
    t.dim = (HD_DIM){ LPR_ROI_W, LPR_ROI_H };
    g_lout_size = hd_common_mem_calc_buf_size(&t);
    if (hd_videoproc_set(g_lproc, HD_VIDEOPROC_PARAM_DEV_CONFIG, &pc) != HD_OK ||
        hd_videoproc_set(g_lproc, HD_VIDEOPROC_PARAM_OUT, &po) != HD_OK || !g_lout_size) {
        hd_videoproc_close(g_lproc);
        return -1;
    }
    g_lout_blk = hd_common_mem_get_block(HD_COMMON_MEM_USER_BLK, g_lout_size, DDR_ID0);
    g_lout_pa = g_lout_blk != HD_COMMON_MEM_VB_INVALID_BLK ? hd_common_mem_blk2pa(g_lout_blk) : 0;
    g_lout_va = g_lout_pa ? hd_common_mem_mmap(HD_COMMON_MEM_MEM_TYPE_NONCACHE, g_lout_pa, g_lout_size) : NULL;
    if (!g_lout_va) {
        if (g_lout_blk != HD_COMMON_MEM_VB_INVALID_BLK) hd_common_mem_release_block(g_lout_blk);
        g_lout_blk = HD_COMMON_MEM_VB_INVALID_BLK;
        hd_videoproc_close(g_lproc);
        return -1;
    }
    g_lproc_open = 1;
    return 0;
}

/* `roi` (the picture's pixels) of the decoded picture, scaled to the look
 * and copied out as packed NV12 into g_look_nv12. Under g_look_lock. 0, -2
 * a window too small to crop as asked, or -1. */
static int crop_look(const HD_VIDEO_FRAME *dec, LprRect roi)
{
    if (lproc_ready() < 0) return -1;
    unsigned bw = (unsigned)dec->reserved[0], bh = (unsigned)dec->reserved[1];
    if (!bw || !bh || bw >= 0x10000) {
        bw = dec->dim.w;
        bh = dec->dim.h;
    }
    /* the scaler's windows start and run on even pixels (4:2:0) */
    int x = roi.x & ~1, y = roi.y & ~1, w = (roi.w + (roi.x & 1)) & ~1, h = (roi.h + (roi.y & 1)) & ~1;
    /* under the scaler's least window it enlarges it from its corner, and
     * the spotter's boxes would map back through the wrong one (nvt_face.c,
     * FACE_CROP_MIN); a vehicle that small has no plate to read anyway */
    if (x < 0 || y < 0 || x + w > (int)dec->dim.w || y + h > (int)dec->dim.h) return -1;
    if (w < LPR_CROP_MIN || h < LPR_CROP_MIN) return -2;
    HD_VIDEOPROC_IN pin;
    memset(&pin, 0, sizeof pin);
    pin.dim = (HD_DIM){ bw, bh };
    pin.pxlfmt = dec->pxlfmt;
    pin.dir = HD_VIDEO_DIR_NONE;
    HD_VIDEOPROC_CROP crop;
    memset(&crop, 0, sizeof crop);
    crop.mode = HD_CROP_ON;
    crop.win.coord = (HD_DIM){ bw, bh };
    crop.win.rect = (HD_IRECT){ x, y, (UINT32)w, (UINT32)h };
    if (hd_videoproc_set(g_lproc, HD_VIDEOPROC_PARAM_IN, &pin) != HD_OK ||
        hd_videoproc_set(g_lproc, HD_VIDEOPROC_PARAM_IN_CROP, &crop) != HD_OK)
        return -1;
    HD_VIDEO_FRAME out;
    memset(&out, 0, sizeof out);
    out.sign = MAKEFOURCC('V', 'F', 'R', 'M');
    out.ddr_id = DDR_ID0;
    out.pxlfmt = HD_VIDEO_PXLFMT_YUV420;
    out.dim = (HD_DIM){ LPR_ROI_W, LPR_ROI_H };
    out.phy_addr[0] = g_lout_pa;
    out.blk = g_lout_blk;
    HD_VIDEO_FRAME in = *dec;
    if (hd_videoproc_push_in_buf(g_lproc, &in, &out, 500) != HD_OK) return -1;
    memset(&out, 0, sizeof out);
    if (hd_videoproc_pull_out_buf(g_lproc, &out, 500) != HD_OK || out.phy_addr[0] != g_lout_pa) return -1;
    unsigned ys = out.loff[0] ? out.loff[0] : LPR_ROI_W, cs = out.loff[1] ? out.loff[1] : LPR_ROI_W;
    UINTPTR cpa = out.phy_addr[1] ? out.phy_addr[1] : g_lout_pa + (UINTPTR)ys * LPR_ROI_H;
    if (ys < LPR_ROI_W || cs < LPR_ROI_W || cpa < g_lout_pa ||
        (uint64_t)(cpa - g_lout_pa) + (uint64_t)cs * (LPR_ROI_H / 2) > g_lout_size ||
        (uint64_t)ys * LPR_ROI_H > g_lout_size)
        return -1;
    const uint8_t *yp = g_lout_va, *cp = g_lout_va + (cpa - g_lout_pa);
    for (int r = 0; r < LPR_ROI_H; ++r) memcpy(g_look_nv12 + (size_t)r * LPR_ROI_W, yp + (size_t)r * ys, LPR_ROI_W);
    uint8_t *uv = g_look_nv12 + (size_t)LPR_ROI_W * LPR_ROI_H;
    for (int r = 0; r < LPR_ROI_H / 2; ++r) {
        const uint8_t *src = cp + (size_t)r * cs;
        uint8_t *dst = uv + (size_t)r * LPR_ROI_W;
        if (LOOK_CR_FIRST) {
            for (int i = 0; i < LPR_ROI_W; i += 2) {
                dst[i] = src[i + 1];
                dst[i + 1] = src[i];
            }
        } else {
            memcpy(dst, src, LPR_ROI_W);
        }
    }
    return 0;
}

/* `src` cut to fit `cap` bytes on a UTF-8 character's boundary. */
static void utf8_copy(char *dst, size_t cap, const char *src)
{
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
        while (n && ((unsigned char)src[n] & 0xC0) == 0x80) --n;
    }
    memcpy(dst, src, n);
    dst[n] = 0;
}

/* The plate reader open on the set chosen (another set chosen: opened
 * again on it). Under g_look_lock. 0, or -1 (none: refused, said once). */
static int lpr_ready(void)
{
    char set[sizeof g_m.lpr_set];
    models_plates(set, sizeof set);
    if (strcmp(set, g_m.lpr_set)) {
        lpr_reader_close(g_m.lpr);
        g_m.lpr = NULL;
        snprintf(g_m.lpr_set, sizeof g_m.lpr_set, "%s", set);
    }
    if (g_m.lpr) return 0;
    if (g_m.lpr_failed) return -1;
    char dir[MODELS_PATH];
    LprFiles f;
    if (nvt_lpr_files(1, dir, sizeof dir, &f) && (g_m.lpr = nvt_lpr_open(dir, &f))) ++g_m.lpr_gen;
    if (g_m.lpr) return 0;
    pthread_mutex_lock(&g_lpr_fail_lock);
    snprintf(g_lpr_failed_set, sizeof g_lpr_failed_set, "%s", set);
    pthread_mutex_unlock(&g_lpr_fail_lock);
    __atomic_store_n(&g_m.lpr_failed, 1, __ATOMIC_RELAXED);
    fprintf(stderr, "novatek: no plate reading\n");
    return -1;
}

/* Channel d's plate reads at a picture of pw x ph: made again for another
 * size, or another set (a vehicle's votes are glyph and country indices
 * of the model they were read with, meaningless to another's). Under
 * g_look_lock. 0, or -1 without memory. */
static int lpr_chan_for(dch_t *d, int pw, int ph)
{
    if (d->lpr && (lpr_chan_size_is(d->lpr, pw, ph) == 0 || d->lpr_gen != g_m.lpr_gen)) {
        lpr_chan_free(d->lpr);
        d->lpr = NULL;
    }
    if (!d->lpr) {
        if (!(d->lpr = lpr_chan_new(pw, ph))) return -1;
        d->lpr_gen = g_m.lpr_gen;
    }
    return 0;
}

/* Vehicle `aim` of picture `pic` cropped and read. Under g_look_lock.
 * -1 when the scaler refused the crop, else 0. */
static int lpr_read_one(dch_t *d, const HD_VIDEO_FRAME *pic, const LprAim *aim, uint64_t pts_us, uint64_t now)
{
    long long t0 = now_us();
    int cr = crop_look(pic, aim->roi);
    if (cr == 0) {
        lpr_chan_read(g_m.lpr, d->lpr, aim, g_look_nv12, pts_us, now);
    } else {
        static int said;
        if (cr == -1 && !said) {
            said = 1;
            fprintf(stderr, "novatek: the scaler refused a vehicle's crop for its plate\n");
        }
        lpr_chan_refused(d->lpr, aim, now);
    }
    unsigned took = (unsigned)(now_us() - t0), was = __atomic_load_n(&g_m.plate_us, __ATOMIC_RELAXED);
    __atomic_store_n(&g_m.plate_us, was ? (was * 7 + took) / 8 : took, __ATOMIC_RELAXED);
    return cr == -1 ? -1 : 0;
}

/* What channel d's reads decided, added to *out (fractions of a pw x ph
 * picture). Under g_look_lock. */
static void lpr_take(dch_t *d, int pw, int ph, hal_det_result_t *out)
{
    LprOut o;
    while (d->lpr && lpr_chan_take(d->lpr, &o)) {
        hal_det_obj_t *ob;
        if (out->n < HAL_DET_OBJS) {
            ob = &out->obj[out->n++];
        } else {
            /* full: the weakest of the detector's own makes room, in its
             * place (a face's pictures are kept by its index, nvt_face_still);
             * with none, the read is not reported */
            int w = -1;
            for (int i = 0; i < out->n; ++i)
                if (out->obj[i].kind != HAL_DET_FACE && out->obj[i].kind != HAL_DET_PLATE &&
                    (w < 0 || out->obj[i].score < out->obj[w].score))
                    w = i;
            static int said;
            if (!said) {
                said = 1;
                fprintf(stderr, "novatek: a look found %d objects and a plate: %s\n", HAL_DET_OBJS,
                        w >= 0 ? "the weakest detection left out for the plate" : "the plate left out");
            }
            if (w < 0) continue;
            ob = &out->obj[w];
        }
        memset(ob, 0, sizeof *ob);
        ob->kind = HAL_DET_PLATE;
        ob->score = o.conf;
        ob->x = (float)o.plate.x / pw;
        ob->y = (float)o.plate.y / ph;
        ob->w = (float)o.plate.w / pw;
        ob->h = (float)o.plate.h / ph;
        ob->unconfirmed = o.unconfirmed;
        snprintf(ob->label, sizeof ob->label, "%s", o.region);
        utf8_copy(ob->plate, sizeof ob->plate, o.text);
    }
}

/* The vehicles the detector found (`det`, n of them, the network's 640x384
 * of the whole picture) in a pw x ph picture's pixels. */
static int vehicle_boxes(const yolo_det_t *det, int n, int pw, int ph, DetectBox *boxes)
{
    int nb = 0;
    for (int i = 0; i < n && nb < HAL_DET_OBJS; ++i) {
        if (det[i].cls < 0 || det[i].cls >= YOLO_CLASSES || k_cls[det[i].cls].kind != HAL_DET_VEHICLE) continue;
        boxes[nb++] = lpr_box_scale(det[i].x1, det[i].y1, det[i].x2, det[i].y2, IN_W, IN_H, pw, ph, det[i].score);
    }
    return nb;
}

/* The plate stage of a look at channel `d`'s picture `pic` when it is the
 * main stream's (a camera without a sub-stream): the vehicles the detector
 * found (`det`) tracked, one still to be read cropped from the same
 * picture and read, and what the reads decided added to *out. Under
 * g_look_lock, the picture held. */
static void plate_stage(dch_t *d, const HD_VIDEO_FRAME *pic, const yolo_det_t *det, int n,
                        hal_det_result_t *out)
{
    const int pw = (int)pic->dim.w, ph = (int)pic->dim.h;
    if (lpr_ready() < 0 || lpr_chan_for(d, pw, ph) < 0) return;
    DetectBox boxes[HAL_DET_OBJS];
    int nb = vehicle_boxes(det, n, pw, ph, boxes);
    uint64_t now = (uint64_t)now_us() / 1000;
    LprAim aim;
    if (lpr_chan_aim(d->lpr, boxes, nb, now, &aim)) lpr_read_one(d, pic, &aim, pic->timestamp, now);
    out->plate_new = lpr_chan_fresh(d->lpr) > 0;
    lpr_take(d, pw, ph, out);
}

/* The plate stage of a look at another picture than the main stream's (its
 * sub-stream): the vehicles tracked in the main stream's pixels, pw x ph,
 * and out->want_key set when one is due a read (hal_det_plate reads it)
 * or only just seen (its keyframe asked for ahead).
 * Under g_look_lock. */
static void plate_track(dch_t *d, int pw, int ph, const yolo_det_t *det, int n, hal_det_result_t *out)
{
    if (lpr_ready() < 0 || lpr_chan_for(d, pw, ph) < 0) return;
    DetectBox boxes[HAL_DET_OBJS];
    int nb = vehicle_boxes(det, n, pw, ph, boxes);
    const int t = lpr_chan_track(d->lpr, boxes, nb, (uint64_t)now_us() / 1000);
    out->want_key = t == LPR_TRACK_DUE         ? HAL_DET_KEY_DUE
                    : t == LPR_TRACK_DUE_QUIET ? HAL_DET_KEY_DUE_QUIET
                    : t == LPR_TRACK_SOON      ? HAL_DET_KEY_SOON
                                               : 0;
    out->plate_new = lpr_chan_fresh(d->lpr) > 0;
    /* vehicles that left unconfirmed */
    lpr_take(d, pw, ph, out);
}

/* ---- the keyframes' decoder (plates) ---- */

/* One decoder for the plate cameras' main-stream keyframes, whichever the
 * camera: a keyframe needs no other picture, so one decoder reads them all
 * in turn, opened at the size of the camera whose keyframe it is, into one
 * picture block kept with it. The detection
 * thread's (hal_det_plate, hal_det_plate_close); its memory is counted in
 * g_chan_used while open, under g_dlock. */
static struct {
    int                  open;
    int                  path_no;
    HD_PATH_ID           path;
    vg_codec_t           codec;
    unsigned             w, h;          /* opened for */
    int                  refs;
    HD_COMMON_MEM_VB_BLK bs_blk, pic_blk;
    UINTPTR              bs_pa, pic_pa;
    void                *bs_va;
    size_t               bs_size;
    UINT32               pic_size;
    unsigned long long   budget;
    int                  said;          /* no room for it: said once until it opens */
    unsigned             opens;         /* times opened, for the log's reason */
} g_pd = { .path_no = -1, .bs_blk = HD_COMMON_MEM_VB_INVALID_BLK, .pic_blk = HD_COMMON_MEM_VB_INVALID_BLK };

/* What the detection channels leave for the keyframes' decoder while a
 * camera is read for plates from keyframes: its room, less what it holds
 * open (in g_chan_used), which the channels opening or growing first would
 * otherwise take, as the cars come later; a larger camera's keyframe opens
 * it again in that room. Under g_dlock. */
static unsigned long long pd_held_back(void)
{
    if (!lpr_room()) return 0;
    const unsigned long long all = (unsigned long long)key_kb() << 10;
    for (int ch = 0; ch < DET_CH; ++ch)
        if (g_d[ch].pf_w) return g_pd.open ? (g_pd.budget < all ? all - g_pd.budget : 0) : all;
    return 0;
}

/* A bitstream block for an access unit of len bytes: a quarter more,
 * rounded up to a MiB, BS_GROW_MAX at most. */
static size_t bs_for(size_t len)
{
    size_t want = (len + len / 4 + (1u << 20) - 1) & ~(size_t)((1u << 20) - 1);
    return want > BS_GROW_MAX ? BS_GROW_MAX : want < (1u << 20) ? (1u << 20) : want;
}

static void pd_bs_free(void)
{
    if (g_pd.bs_va) hd_common_mem_munmap(g_pd.bs_va, (UINT32)g_pd.bs_size);
    if (g_pd.bs_blk != HD_COMMON_MEM_VB_INVALID_BLK) hd_common_mem_release_block(g_pd.bs_blk);
    g_pd.bs_va = NULL;
    g_pd.bs_blk = HD_COMMON_MEM_VB_INVALID_BLK;
    g_pd.bs_pa = 0;
    g_pd.bs_size = 0;
}

/* A bitstream block of `size` bytes. 0, or -1 (the pool has none). */
static int pd_bs_get(size_t size)
{
    g_pd.bs_blk = hd_common_mem_get_block(HD_COMMON_MEM_USER_BLK, (UINT32)size, DDR_ID0);
    g_pd.bs_pa = g_pd.bs_blk != HD_COMMON_MEM_VB_INVALID_BLK ? hd_common_mem_blk2pa(g_pd.bs_blk) : 0;
    g_pd.bs_va = g_pd.bs_pa ? hd_common_mem_mmap(HD_COMMON_MEM_MEM_TYPE_CACHE, g_pd.bs_pa, (UINT32)size) : NULL;
    if (!g_pd.bs_va) {
        pd_bs_free();
        return -1;
    }
    g_pd.bs_size = size;
    return 0;
}

/* Under g_dlock. */
static void pd_close(void)
{
    if (!g_pd.open) return;
    hd_videodec_stop(g_pd.path);
    hd_videodec_close(g_pd.path);
    path_give(g_pd.path_no);
    g_pd.path_no = -1;
    pd_bs_free();
    if (g_pd.pic_blk != HD_COMMON_MEM_VB_INVALID_BLK) hd_common_mem_release_block(g_pd.pic_blk);
    g_pd.pic_blk = HD_COMMON_MEM_VB_INVALID_BLK;
    g_pd.pic_pa = 0;
    g_chan_used -= g_pd.budget;
    g_pd.budget = 0;
    g_pd.open = 0;
}

/* The decoder ready for a keyframe of `codec` at w x h, len bytes: opened
 * (again) for another codec or size, its bitstream block grown for a
 * larger one, within the room set aside. 0, or -1 (said once). */
static int pd_ready(vg_codec_t codec, unsigned w, unsigned h, int refs, size_t len)
{
    pthread_mutex_lock(&g_dlock);
    /* Another camera's size or codec: opened again for it. Kept at the
     * larger of two sizes, a 3840x2160 keyframe decoded into its 4096x2176
     * block and the videoproc refused to crop from it (NT98332). And a
     * stream that says more reference pictures than the decoder was set up
     * for (as a detection decoder is set up with its stream's: a keyframe
     * refers to none, but what the decoder makes of an SPS past its
     * set-up is not known); one that says fewer is decoded on it as it is. */
    const char *again = !g_pd.opens ? "" : g_pd.open ? " (again: another camera's size or codec)" : " (again: idle)";
    if (g_pd.open && (g_pd.codec != codec || w != g_pd.w || h != g_pd.h || refs > g_pd.refs)) pd_close();
    unsigned long long room = (unsigned long long)__atomic_load_n(&g_reserved_kb, __ATOMIC_RELAXED) << 10;
    size_t bs = bs_for(len);
    if (g_pd.open && len > g_pd.bs_size) {
        /* a larger keyframe than the block took: a larger block */
        unsigned long long more = bs - g_pd.bs_size;
        pd_bs_free();
        if (shared_bytes() + g_chan_used + more > room || pd_bs_get(bs) < 0) {
            pd_close();             /* counted at its old block: given back whole */
            goto none;
        }
        g_pd.budget += more;
        g_chan_used += more;
    }
    if (!g_pd.open) {
        UINT32 pic = pic_bytes(codec, w, h);
        unsigned long long need = (unsigned long long)bs + pic;
        int p = -1;
        HD_RESULT r = HD_ERR_NOT_AVAIL;
        if (!pic || shared_bytes() + g_chan_used + need > room) goto none;
        if ((p = path_take(DET_CH)) < 0 || (r = dec_path_open(p, codec, w, h, refs, 1, &g_pd.path)) != HD_OK) {
            path_give(p);
            if (!g_pd.said) {
                g_pd.said = 1;
                fprintf(stderr, "novatek: plates: no decoder for a %s %ux%u keyframe: %d\n", vg_codec_name(codec), w,
                        h, (int)r);
            }
            pthread_mutex_unlock(&g_dlock);
            return -1;
        }
        g_pd.path_no = p;
        g_pd.open = 1;
        g_pd.codec = codec;
        g_pd.w = w;
        g_pd.h = h;
        g_pd.refs = refs;
        g_pd.budget = need;
        g_chan_used += need;
        g_pd.pic_blk = hd_common_mem_get_block(HD_COMMON_MEM_USER_BLK, pic, DDR_ID0);
        g_pd.pic_pa = g_pd.pic_blk != HD_COMMON_MEM_VB_INVALID_BLK ? hd_common_mem_blk2pa(g_pd.pic_blk) : 0;
        g_pd.pic_size = pic;
        if (!g_pd.pic_pa || pd_bs_get(bs) < 0) {
            pd_close();
            goto none;
        }
        g_pd.said = 0;
        ++g_pd.opens;
        fprintf(stderr, "novatek: plates: keyframes' decoder %s %ux%u, %u + %zu KiB%s\n", vg_codec_name(codec), w, h,
                pic >> 10, bs >> 10, again);
    }
    pthread_mutex_unlock(&g_dlock);
    return 0;
none:
    if (!g_pd.said) {
        g_pd.said = 1;
        fprintf(stderr, "novatek: plates: no room for a %s %ux%u keyframe's decoder in the %llu KiB set aside for "
                        "detection\n", vg_codec_name(codec), w, h, room >> 10);
    }
    pthread_mutex_unlock(&g_dlock);
    return -1;
}

/* Keyframe `key`, a w x h picture, decoded into the decoder's picture,
 * *pic. 0, or -1. */
static int pd_decode(const vg_au_t *key, unsigned w, unsigned h, HD_VIDEO_FRAME *pic)
{
    memcpy(g_pd.bs_va, key->data, key->len);
    hd_common_mem_flush_cache(g_pd.bs_va, (unsigned)key->len);
    HD_VIDEODEC_BS in;
    memset(&in, 0, sizeof in);
    in.sign = MAKEFOURCC('V', 'S', 'T', 'M');
    in.vcodec_format = g_pd.codec == VG_CODEC_H265 ? HD_CODEC_TYPE_H265 : HD_CODEC_TYPE_H264;
    in.ddr_id = DDR_ID0;
    in.phy_addr = g_pd.bs_pa;
    in.size = (UINT32)key->len;
    in.blk = g_pd.bs_blk;
    HD_VIDEO_FRAME f;
    memset(&f, 0, sizeof f);
    f.sign = dec_sign(g_pd.codec);
    f.ddr_id = DDR_ID0;
    f.dim.w = ALIGN_CEIL(w, 64);
    f.dim.h = ALIGN_CEIL(h, 64);
    f.phy_addr[0] = g_pd.pic_pa;
    f.blk = g_pd.pic_blk;
    if (hd_videodec_push_in_buf(g_pd.path, &in, &f, 500) != HD_OK || hd_videodec_pull_out_buf(g_pd.path, &f, 500) != HD_OK)
        return -1;
    f.blk = g_pd.pic_blk;
    *pic = f;
    return 0;
}

void hal_det_plate_frame(int ch, unsigned w, unsigned h)
{
    if (ch < 0 || ch >= DET_CH) return;
    pthread_mutex_lock(&g_dlock);
    g_d[ch].pf_w = w;
    g_d[ch].pf_h = h;
    pthread_mutex_unlock(&g_dlock);
}

int hal_det_plate(int ch, vg_codec_t codec, const vg_stream_info_t *si, const vg_au_t *key, long long at_ms,
                  hal_det_result_t *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof *out);
    if (ch < 0 || ch >= DET_CH || !si || !key || !key->key || !key->len || key->len > BS_GROW_MAX ||
        (codec != VG_CODEC_H264 && codec != VG_CODEC_H265) || !si->width || !si->height || si->width > DEC_MAX_W ||
        si->height > DEC_MAX_H || !g_m.loaded || !lpr_usable_now())
        return -1;
    /* over the Mode's largest picture: no room was set aside for it */
    if (g_max_w && g_max_h && (unsigned long long)si->width * si->height > (unsigned long long)g_max_w * g_max_h) {
        static int said;
        if (!said++)
            fprintf(stderr, "novatek: CH%d plates: a %ux%u keyframe is over the mode's %ux%u: not read\n", ch + 1,
                    si->width, si->height, g_max_w, g_max_h);
        return -1;
    }
    /* a channel's reads are its looks': none for one not looked at (its
     * reader would outlive the channel, det_teardown being its end) */
    pthread_mutex_lock(&g_dlock);
    int open = g_d[ch].open;
    pthread_mutex_unlock(&g_dlock);
    if (!open) return -1;
    if (pd_ready(codec, si->width, si->height, si->refs, key->len) < 0) return -1;
    long long t0 = now_us();
    HD_VIDEO_FRAME pic;
    if (pd_decode(key, si->width, si->height, &pic) < 0) {
        /* opened afresh for the next one, which waits as after any failure */
        static int said;
        if (!said++) fprintf(stderr, "novatek: CH%d plates: a %ux%u keyframe did not decode\n", ch + 1, si->width,
                             si->height);
        pthread_mutex_lock(&g_dlock);
        pd_close();
        pthread_mutex_unlock(&g_dlock);
        return -1;
    }
    dch_t *d = &g_d[ch];
    pthread_mutex_lock(&g_look_lock);
    const int pw = (int)si->width, ph = (int)si->height;
    /* the looks track in the main stream's pixels as hal_det_plate_frame
     * said; a keyframe of another size (the camera's encoding changed)
     * starts its reads again */
    int reads = 0, refused = 0;
    if (lpr_ready() == 0 && lpr_chan_for(d, pw, ph) == 0) {
        LprAim aim;
        for (int k = 0; k < LPR_KEY_READS && lpr_chan_aim_at(d->lpr, (uint64_t)at_ms, &aim); ++k, ++reads)
            refused += lpr_read_one(d, &pic, &aim, key->pts_us, (uint64_t)at_ms) < 0;
        lpr_take(d, pw, ph, out);
    }
    long long all = now_us() - t0;
    __atomic_fetch_add(&g_busy_us, (unsigned long long)all, __ATOMIC_RELAXED);
    out->engine_us = (unsigned)all;
    pthread_mutex_unlock(&g_look_lock);
    /* the scaler refused every crop of it: not read, and waited for as
     * after any failure, not asked again a second on */
    return reads && refused == reads ? -1 : 0;
}

void hal_det_plate_close(void)
{
    pthread_mutex_lock(&g_dlock);
    pd_close();
    pthread_mutex_unlock(&g_dlock);
}

/* ---- a keyframe decoded on the side (hal_dec_still, nvt_hal.h) ----
 *
 * The plates' keyframe decoder's way, on a decoder path and user blocks
 * of its own, opened for one keyframe and closed at once: a free path
 * after the display's, one picture at the stream's size and a bitstream
 * block. Its memory is counted in detection's room (g_chan_used, under
 * g_dlock) where that has it free, the plates' keyframe decoder's share
 * kept; else, with no room set aside for detection, the user pool's own
 * part (the zero channel's and JPEG's blocks; a block it does not have
 * is refused, nothing else is touched). The picture is read through an
 * uncached mapping: a cached alias of a hardware-written block was once
 * followed by the board resetting (the motion measure, above). */

static pthread_mutex_t g_still_lock = PTHREAD_MUTEX_INITIALIZER;

int nvt_still(vg_codec_t codec, const vg_stream_info_t *si, const vg_au_t *key, int timeout_ms, hal_pic_t *pic,
              char *why, size_t cap)
{
    if (codec != VG_CODEC_H264 && codec != VG_CODEC_H265) {
        snprintf(why, cap, "not H.264 or H.265");
        return -1;
    }
    if (!si || !si->width || !si->height || !key || !key->len) {
        snprintf(why, cap, "no picture size or keyframe");
        return -1;
    }
    if (si->width > DEC_MAX_W || si->height > DEC_MAX_H || key->len > BS_GROW_MAX) {
        snprintf(why, cap, "a %ux%u keyframe of %zu bytes is past the decoder's", si->width, si->height, key->len);
        return -1;
    }
    const unsigned w = si->width, h = si->height;
    const unsigned ow = w & ~1u, oh = h & ~1u;
    const size_t bs = bs_for(key->len);
    const UINT32 pb = pic_bytes(codec, w, h);
    /* the decoder's picture comes tiled (YUV420_MB2 on an NT98332): the
     * scaler writes it out plain, at its size, into a block of its own */
    HD_VIDEO_FRAME t;
    memset(&t, 0, sizeof t);
    t.sign = MAKEFOURCC('V', 'F', 'R', 'M');
    t.pxlfmt = HD_VIDEO_PXLFMT_YUV420;
    t.dim = (HD_DIM){ ALIGN_CEIL(ow, 16), oh };
    const UINT32 qb = hd_common_mem_calc_buf_size(&t);
    const unsigned long long need = (unsigned long long)bs + pb + qb;
    pthread_mutex_lock(&g_still_lock);
    pthread_mutex_lock(&g_dlock);
    unsigned long long room = (unsigned long long)__atomic_load_n(&g_reserved_kb, __ATOMIC_RELAXED) << 10;
    int counted = 0;
    if (room) {
        unsigned long long used = shared_bytes() + g_chan_used + pd_held_back();
        if (used + need > room) {
            pthread_mutex_unlock(&g_dlock);
            pthread_mutex_unlock(&g_still_lock);
            snprintf(why, cap, "%ux%u needs %llu MiB of the HDAL user pool, %llu MiB free beside detection now", w,
                     h, (need + (1u << 20) - 1) >> 20, used < room ? (room - used) >> 20 : 0);
            return -1;
        }
        g_chan_used += need;
        counted = 1;
    }
    int p = path_take(DET_CH + 1);
    pthread_mutex_unlock(&g_dlock);
    HD_PATH_ID path = 0, proc = 0;
    HD_COMMON_MEM_VB_BLK pblk = HD_COMMON_MEM_VB_INVALID_BLK, bblk = HD_COMMON_MEM_VB_INVALID_BLK,
                         qblk = HD_COMMON_MEM_VB_INVALID_BLK;
    UINTPTR ppa = 0, bpa = 0, qpa = 0;
    void *bva = NULL;
    const uint8_t *pva = NULL;
    UINT32 pmap = 0;
    int rc = -1, opened = 0, proc_open = 0;
    long long t_dec = 0;
    HD_RESULT r = HD_OK;
    long long t0 = now_us();
    if (p < 0) {
        snprintf(why, cap, "no decoder path free now");
        goto out;
    }
    pblk = hd_common_mem_get_block(HD_COMMON_MEM_USER_BLK, pb, DDR_ID0);
    ppa = pblk != HD_COMMON_MEM_VB_INVALID_BLK ? hd_common_mem_blk2pa(pblk) : 0;
    bblk = ppa ? hd_common_mem_get_block(HD_COMMON_MEM_USER_BLK, (UINT32)bs, DDR_ID0) : HD_COMMON_MEM_VB_INVALID_BLK;
    bpa = bblk != HD_COMMON_MEM_VB_INVALID_BLK ? hd_common_mem_blk2pa(bblk) : 0;
    bva = bpa ? hd_common_mem_mmap(HD_COMMON_MEM_MEM_TYPE_CACHE, bpa, (UINT32)bs) : NULL;
    if (!bva) {
        snprintf(why, cap, "no %llu MiB of the HDAL user pool free now", (need + (1u << 20) - 1) >> 20);
        goto out;
    }
    if ((r = dec_path_open(p, codec, w, h, (int)si->refs, 1, &path)) != HD_OK) {
        snprintf(why, cap, "the decoder path did not open (%d)", (int)r);
        goto out;
    }
    opened = 1;
    memcpy(bva, key->data, key->len);
    hd_common_mem_flush_cache(bva, (unsigned)key->len);
    HD_VIDEODEC_BS in;
    memset(&in, 0, sizeof in);
    in.sign = MAKEFOURCC('V', 'S', 'T', 'M');
    in.vcodec_format = codec == VG_CODEC_H265 ? HD_CODEC_TYPE_H265 : HD_CODEC_TYPE_H264;
    in.ddr_id = DDR_ID0;
    in.phy_addr = bpa;
    in.size = (UINT32)key->len;
    in.blk = bblk;
    HD_VIDEO_FRAME f;
    memset(&f, 0, sizeof f);
    f.sign = dec_sign(codec);
    f.ddr_id = DDR_ID0;
    f.dim.w = ALIGN_CEIL(w, 64);
    f.dim.h = ALIGN_CEIL(h, 64);
    f.phy_addr[0] = ppa;
    f.blk = pblk;
    int wait = timeout_ms > 0 ? timeout_ms : 500;
    if ((r = hd_videodec_push_in_buf(path, &in, &f, wait)) != HD_OK ||
        (r = hd_videodec_pull_out_buf(path, &f, wait)) != HD_OK) {
        snprintf(why, cap, "the keyframe did not decode (%d)", (int)r);
        goto out;
    }
    /* the picture in the block given: plain 4:2:0 read as it is, its luma
     * rows bg_w apart and the chroma (interleaved) after bg_h of them
     * unless said; another layout through the scaler first */
    unsigned bw = (unsigned)f.reserved[0], bh = (unsigned)f.reserved[1];
    if (!bw || !bh || bw >= 0x10000) bw = ALIGN_CEIL(w, 64), bh = ALIGN_CEIL(h, 64);
    if (f.phy_addr[0] != ppa) {
        snprintf(why, cap, "the decoder's picture is not in its block");
        goto out;
    }
    UINTPTR ypa = ppa, uvpa = f.phy_addr[1] ? f.phy_addr[1] : ppa + (UINTPTR)bw * bh;
    UINT32 ys = bw, have = pb;
    if (f.pxlfmt != HD_VIDEO_PXLFMT_YUV420) {
        qblk = hd_common_mem_get_block(HD_COMMON_MEM_USER_BLK, qb, DDR_ID0);
        qpa = qblk != HD_COMMON_MEM_VB_INVALID_BLK ? hd_common_mem_blk2pa(qblk) : 0;
        if (!qpa) {
            snprintf(why, cap, "no %u MiB of the HDAL user pool for the plain picture", (qb + (1u << 20) - 1) >> 20);
            goto out;
        }
        if ((r = hd_videoproc_open(HD_VIDEOPROC_IN(DET_STILL_DEV, 0), HD_VIDEOPROC_OUT(DET_STILL_DEV, 0), &proc)) !=
            HD_OK) {
            snprintf(why, cap, "the scaler did not open (%d)", (int)r);
            goto out;
        }
        proc_open = 1;
        HD_VIDEOPROC_DEV_CONFIG pc;
        memset(&pc, 0, sizeof pc);
        pc.data_pool[0].mode = HD_VIDEOPROC_POOL_ENABLE;
        pc.data_pool[0].counts = HD_VIDEOPROC_SET_COUNT(1, 0);
        pc.data_pool[1].mode = HD_VIDEOPROC_POOL_DISABLE;
        pc.data_pool[2].mode = HD_VIDEOPROC_POOL_DISABLE;
        pc.data_pool[3].mode = HD_VIDEOPROC_POOL_DISABLE;
        HD_VIDEOPROC_OUT po;
        memset(&po, 0, sizeof po);
        po.rect = (HD_URECT){ 0, 0, ow, oh };
        po.bg = t.dim;
        po.pxlfmt = HD_VIDEO_PXLFMT_YUV420;
        po.dir = HD_VIDEO_DIR_NONE;
        HD_VIDEOPROC_IN pin;
        memset(&pin, 0, sizeof pin);
        pin.dim = (HD_DIM){ bw, bh };
        pin.pxlfmt = f.pxlfmt;
        pin.dir = HD_VIDEO_DIR_NONE;
        HD_VIDEOPROC_CROP crop;
        memset(&crop, 0, sizeof crop);
        crop.mode = HD_CROP_ON;
        crop.win.coord = (HD_DIM){ bw, bh };
        crop.win.rect = (HD_IRECT){ 0, 0, ow, oh };
        HD_VIDEO_FRAME q;
        memset(&q, 0, sizeof q);
        q.sign = MAKEFOURCC('V', 'F', 'R', 'M');
        q.ddr_id = DDR_ID0;
        q.pxlfmt = HD_VIDEO_PXLFMT_YUV420;
        q.dim = t.dim;
        q.phy_addr[0] = qpa;
        q.blk = qblk;
        HD_VIDEO_FRAME qo = q;
        if ((r = hd_videoproc_set(proc, HD_VIDEOPROC_PARAM_DEV_CONFIG, &pc)) != HD_OK ||
            (r = hd_videoproc_set(proc, HD_VIDEOPROC_PARAM_OUT, &po)) != HD_OK ||
            (r = hd_videoproc_set(proc, HD_VIDEOPROC_PARAM_IN, &pin)) != HD_OK ||
            (r = hd_videoproc_set(proc, HD_VIDEOPROC_PARAM_IN_CROP, &crop)) != HD_OK ||
            (r = hd_videoproc_push_in_buf(proc, &f, &qo, wait)) != HD_OK) {
            snprintf(why, cap, "the scaler refused the decoder's picture (format %#x, %ux%u): %d",
                     (unsigned)f.pxlfmt, bw, bh, (int)r);
            goto out;
        }
        memset(&qo, 0, sizeof qo);
        if ((r = hd_videoproc_pull_out_buf(proc, &qo, wait)) != HD_OK || qo.phy_addr[0] != qpa) {
            snprintf(why, cap, "the scaler gave no plain picture (%d)", (int)r);
            goto out;
        }
        ypa = qpa;
        ys = t.dim.w;
        uvpa = qo.phy_addr[1] ? qo.phy_addr[1] : qpa + (UINTPTR)ys * oh;
        have = qb;
    }
    if (uvpa < ypa || uvpa - ypa + (UINTPTR)ys * (oh / 2) > have || (UINTPTR)ys * oh > have || ys < ow) {
        snprintf(why, cap, "the picture's chroma is not in its block");
        goto out;
    }
    t_dec = now_us();
    pmap = have;
    pva = hd_common_mem_mmap(HD_COMMON_MEM_MEM_TYPE_NONCACHE, ypa, have);
    /* HD_VIDEO_PXLFMT_YUV420 is NV21 on these chips: Cr first */
    sp420_t sp = { pva, pva + (uvpa - ypa), ow, oh, ys, ys, 1 };
    if (!pva || sp420_copy(&sp, NULL, pic) < 0) {
        snprintf(why, cap, pva ? "out of memory" : "the picture could not be mapped");
        goto out;
    }
    rc = 0;
out:
    if (pva) hd_common_mem_munmap((void *)pva, pmap);
    if (proc_open) hd_videoproc_close(proc);
    if (qblk != HD_COMMON_MEM_VB_INVALID_BLK) hd_common_mem_release_block(qblk);
    if (opened) {
        hd_videodec_stop(path);
        hd_videodec_close(path);
    }
    if (bva) hd_common_mem_munmap(bva, (UINT32)bs);
    if (bblk != HD_COMMON_MEM_VB_INVALID_BLK) hd_common_mem_release_block(bblk);
    if (pblk != HD_COMMON_MEM_VB_INVALID_BLK) hd_common_mem_release_block(pblk);
    pthread_mutex_lock(&g_dlock);
    path_give(p);
    if (counted) g_chan_used -= need;
    pthread_mutex_unlock(&g_dlock);
    pthread_mutex_unlock(&g_still_lock);
    if (rc == 0)
        fprintf(stderr, "novatek: still: %s %ux%u decoded on path %d%s in %lld ms, read in %lld\n",
                vg_codec_name(codec), w, h, p, qpa ? ", untiled by the scaler" : "", (t_dec - t0) / 1000,
                (now_us() - t_dec) / 1000);
    return rc;
}

/* ---- the motion measure (the gate before a look: src/core/detgate.h) ----
 *
 * The scaled picture's motion against the channel's last one measured,
 * for the gate in the core: the DEI engine where open_dei_motion.ko is
 * loaded (opennovatek; NA51103's and NA51068's deinterlacer, idle on an
 * NVR and on a DVR's network cameras, its temporal noise reduction's
 * motion map: 0.7 ms (NT98332) to 0.9 ms (NT98321) at 640x384 and
 * microseconds of the CPU), else the CPU (mgate.h) on the luma, where
 * that costs well under a look. */

/* The CPU's: every 4th pixel each way of the luma, read uncached (the
 * 80x48 cells average 8x8 pixels, so 4 of each), and given up where a
 * picture costs over a third of a look. Measured on an NT98332's A53 at
 * 640x384: uncached 39-44 ms every pixel, 3.2-4.4 ms every 4th; cached
 * 2-2.6 and 1 ms, but a cached alias of the scaler's block, invalidated
 * before each read, was followed by the board resetting within two
 * minutes of its first run, cause not established: not used. */
#define MG_STEP 4

static int        g_mg_off;         /* the CPU's measure costs too much here */
static unsigned long long g_meas_n, g_meas_us, g_mg_n, g_mg_us;
static const char *g_meas_name;

/* A user pool block of `bytes` within the room set aside: its address, 0
 * none. Under g_dlock. */
static UINTPTR dm_block(unsigned long long bytes, HD_COMMON_MEM_VB_BLK *blk)
{
    unsigned long long room = (unsigned long long)__atomic_load_n(&g_reserved_kb, __ATOMIC_RELAXED) << 10;
    *blk = HD_COMMON_MEM_VB_INVALID_BLK;
    /* within what the channels may take: the plates' keyframe decoder's
     * room held back as hal_det_open holds it */
    if (shared_bytes() + pd_held_back() + g_chan_used + bytes > room) return 0;
    *blk = hd_common_mem_get_block(HD_COMMON_MEM_USER_BLK, (UINT32)bytes, DDR_ID0);
    if (*blk == HD_COMMON_MEM_VB_INVALID_BLK) return 0;
    UINTPTR pa = hd_common_mem_blk2pa(*blk);
    if (!pa || (uint64_t)pa + bytes > 0x100000000ull) {
        hd_common_mem_release_block(*blk);
        *blk = HD_COMMON_MEM_VB_INVALID_BLK;
        return 0;
    }
    return pa;
}

/* Channel ch's DEI reference (stride x IN_H bytes) and the shared
 * destination, made on its first measure: 0, -1 no room (the CPU measures
 * it). Under g_look_lock, while a look holds the channel. */
static int dm_bufs(dch_t *d, unsigned stride)
{
    unsigned long long ref = ALIGN_CEIL((unsigned long long)stride * IN_H, 4096);
    if (d->dm_ref_pa && d->dm_ref_bytes >= ref && g_dm_dst_pa) return 0;
    pthread_mutex_lock(&g_dlock);
    if (!g_dm_dst_pa) {
        unsigned long long dst = ALIGN_CEIL((unsigned long long)IN_W * IN_H, 4096);
        if ((g_dm_dst_pa = dm_block(dst, &g_dm_dst_blk)) != 0) g_dm_dst_bytes = dst;
    }
    if (g_dm_dst_pa && d->open && (!d->dm_ref_pa || d->dm_ref_bytes < ref)) {
        if (d->dm_ref_blk != HD_COMMON_MEM_VB_INVALID_BLK) {
            hd_common_mem_release_block(d->dm_ref_blk);
            d->budget -= d->dm_ref_bytes;
            g_chan_used -= d->dm_ref_bytes;
        }
        d->dm_ref_pa = 0;
        d->dm_ref_bytes = 0;
        d->dm_fresh = 0;
        if ((d->dm_ref_pa = dm_block(ref, &d->dm_ref_blk)) != 0) {
            d->dm_ref_bytes = ref;
            d->budget += ref;
            g_chan_used += ref;
        }
    }
    int ok = g_dm_dst_pa && d->dm_ref_pa;
    pthread_mutex_unlock(&g_dlock);
    return ok ? 0 : -1;
}

/* The DEI's verdict on channel ch's scaled picture `s`: 1 moved, 0 still,
 * -1 none here (or it failed: the CPU measures the channel for a minute).
 * Under g_look_lock. */
static int dm_motion(int ch, dch_t *d, const HD_VIDEO_FRAME *s, int *blocks, hal_det_result_t *out)
{
    long long now = now_us() / 1000;
    if (g_dm_fd < 0 && (!g_dm_open_ms || now - g_dm_open_ms >= 60000)) {
        g_dm_open_ms = now;
        g_dm_fd = open("/dev/dei_motion", O_RDWR | O_CLOEXEC);
        if (g_dm_fd >= 0)
            fprintf(stderr, "novatek: motion: the DEI engine measures it\n");
        else if (!g_dm_said++)
            fprintf(stderr, "novatek: motion: no /dev/dei_motion (open_dei_motion.ko): the CPU measures it\n");
    }
    if (g_dm_fd < 0 || ch >= DM_SLOTS) return -1;
    if (d->dm_retry_ms && now < d->dm_retry_ms) return -1;
    unsigned stride = s->loff[0] ? s->loff[0] : IN_W;
    if (dm_bufs(d, stride) < 0) {
        static int said;
        if (!said++) fprintf(stderr, "novatek: motion: no room for the DEI's pictures; the CPU measures it\n");
        d->dm_retry_ms = now + 60000;
        return -1;
    }
    dm_req_t q;
    memset(&q, 0, sizeof q);
    q.slot = (uint32_t)ch;
    q.flags = d->dm_fresh ? 0 : DM_RESET;
    q.luma_pa = (uint64_t)s->phy_addr[0];
    q.ref_pa = (uint64_t)d->dm_ref_pa;
    q.dst_pa = (uint64_t)g_dm_dst_pa;
    q.w = IN_W;
    q.h = IN_H;
    q.stride = (uint16_t)stride;
    if (ioctl(g_dm_fd, DM_IOC_RUN, &q) != 0) {
        static int said;
        if (!said++) fprintf(stderr, "novatek: motion: the DEI failed (%s); the CPU measures it\n", strerror(errno));
        d->dm_fresh = 0;
        d->dm_retry_ms = now + 60000;
        return -1;
    }
    d->dm_fresh = 1;
    d->dm_retry_ms = 0;
    if (!d->mb && (d->mb = malloc(sizeof *d->mb)) != NULL) mblock_init(d->mb, NULL);
    int rows = q.rows > MBLOCK_ROWS ? MBLOCK_ROWS : q.rows, cols = q.cols > MBLOCK_COLS ? MBLOCK_COLS : q.cols;
    int n = d->mb ? mblock_picture_out(d->mb, q.map, q.rows, q.cols, out->motion_map) : q.blocks;
    *blocks = n;
    /* the moved blocks, for the heatmap; a slot's first picture's map is
     * against nothing */
    if (d->mb && !q.first && rows > 0 && cols > 0 && rows <= HAL_DET_MAP_ROWS) {
        out->map_rows = rows;
        out->map_cols = cols;
    } else {
        memset(out->motion_map, 0, sizeof out->motion_map);
    }
    /* one moved block is motion, but for the habitual ones (mblock.h). On
     * an NT98332's cameras (40-picture runs of 11 of them) still scenes,
     * the night's noise and exposure drift moved none; a person-sized
     * object of modest contrast, one to three. A slot's first picture is
     * compared with nothing: looked at */
    return q.first || n >= (d->mb ? d->mb->p.min_blocks : 1);
}

static int mg_motion(dch_t *d, const HD_VIDEO_FRAME *s, hal_det_result_t *out)
{
    if (g_mg_off || !g_out_va || s->phy_addr[0] != g_out_pa) return -1;
    unsigned stride = s->loff[0] ? s->loff[0] : IN_W;
    if (stride < IN_W || (uint64_t)stride * IN_H > g_out_size) return -1;
    if (!d->mg) {
        if (!(d->mg = malloc(sizeof *d->mg))) return -1;
        mgate_init(d->mg, NULL);
    }
    long long t0 = now_us();
    int m = mgate_picture(d->mg, g_out_va, IN_W, IN_H, (int)stride, MG_STEP);
    /* its moved blocks for the heatmap, the scene's habitual ones left
     * out as the DEI's are (mblock.h) */
    uint32_t map[HAL_DET_MAP_ROWS];
    int rows, cols;
    if (!d->mb && (d->mb = malloc(sizeof *d->mb)) != NULL) mblock_init(d->mb, NULL);
    if (d->mb && mgate_map(d->mg, 4, 4, MGATE_MAP_DELTA, map, HAL_DET_MAP_ROWS, &rows, &cols) == 0 && rows > 0) {
        mblock_picture_out(d->mb, map, rows, cols, out->motion_map);
        out->map_rows = rows;
        out->map_cols = cols;
    }
    g_mg_us += (unsigned long long)(now_us() - t0);
    /* every 50 pictures: costlier than a third of a look, it saves too
     * little (a look skipped saves look_us, every picture pays this) */
    unsigned look = __atomic_load_n(&g_m.look_us, __ATOMIC_RELAXED);
    if (++g_mg_n % 50 == 0 && look && g_mg_us / g_mg_n > look / 3) {
        fprintf(stderr, "novatek: motion: the CPU takes %llu us a picture, a look %u: no measure\n",
                g_mg_us / g_mg_n, look);
        g_mg_off = 1;
    }
    return m;
}

/* Channel ch's scaled picture `s`: 1 moved, 0 still, -1 not measured. */
static int det_motion(int ch, dch_t *d, const HD_VIDEO_FRAME *s, int *blocks, hal_det_result_t *out)
{
    long long t0 = now_us();
    *blocks = 0;
    int m = dm_motion(ch, d, s, blocks, out);
    const char *name = "dei";
    if (m < 0) {
        m = mg_motion(d, s, out);
        name = "cpu";
    }
    if (m >= 0) {
        __atomic_fetch_add(&g_meas_us, (unsigned long long)(now_us() - t0), __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_meas_n, 1ull, __ATOMIC_RELAXED);
        __atomic_store_n(&g_meas_name, name, __ATOMIC_RELAXED);
    }
    return m;
}

int hal_det_look(int ch, unsigned kinds, int min_score, int motion, hal_det_result_t *out)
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
    /* its main stream's size, where it is not what is looked at (a
     * sub-stream): its plates come from that stream's keyframes */
    int pf_w = (int)d->pf_w, pf_h = (int)d->pf_h;
    int by_key = pf_w && pf_h && (d->w != d->pf_w || d->h != d->pf_h);
    pthread_mutex_unlock(&g_dlock);

    int rc = -1;
    long long t0 = now_us(), took = 0;
    pthread_mutex_lock(&g_look_lock);
    nvt_face_forget();
    HD_VIDEO_FRAME s;
    int skipped = 0, scaled = g_m.loaded && scale(&pic, &s) == 0;
    long long te = 0;
    out->motion = -1;
    if (scaled && motion != HAL_DET_MOTION_OFF) out->motion = det_motion(ch, d, &s, &out->motion_blocks, out);
    if (scaled && motion == HAL_DET_MOTION_GATE && out->motion == 0) {
        /* still: nothing run, nothing spent */
        skipped = 1;
        out->skipped = 1;
        rc = 0;
    } else if (scaled) {
        /* the engines' time from here: the gate's is its own (hal_det_stats) */
        te = now_us();
        nue2_list(&s);
        uint32_t in_bytes = 3u * IN_W * IN_H;
        if (nvt_engine_run(NVT_ENG_NUE2, (uint32_t)g_m.net.pa + g_m.net.tail_off, 21 * 8) == 0 &&
            nvt_engine_run(NVT_ENG_CNN, (uint32_t)g_m.net.pa + g_m.net.prog_off, g_m.net.prog_size) == 0) {
            (void)in_bytes;
            yolo_level_t lv[3];
            const uint8_t *ov = nvt_net_outputs(&g_m.net);
            for (int i = 0; i < 3; ++i) {
                const nvt_tensor_t *b = g_m.out[2 * i], *c = g_m.out[2 * i + 1];
                lv[i] = (yolo_level_t){ (const int16_t *)(ov + b->off), (const int16_t *)(ov + c->off),
                                        (int)b->w, (int)b->h, b->scale, c->scale };
            }
            yolo_det_t det[HAL_DET_OBJS];
            float conf = (min_score > 0 && min_score < 100 ? min_score : 45) / 100.f;
            int n = yolo_decode(lv, 3, YOLO_CLASSES, IN_W, IN_H, conf, 0.45f, det, HAL_DET_OBJS);
            /* the detector's own time, before the face and plate stages add theirs */
            took = now_us() - te;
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
                nvt_face_stage(ch, &pic, det, n, IN_W, IN_H, fr.y ? &fr : NULL, out);
            }
            if ((kinds & HAL_DET_PLATE) && lpr_usable_now()) {
                if (by_key) plate_track(d, pf_w, pf_h, det, n, out);
                else plate_stage(d, &pic, det, n, out);
            }
            rc = 0;
        }
    }
    /* the engines' time from te on: the gate's CPU time is its own (hal_det_stats) */
    long long all = now_us() - (te ? te : t0);
    if (rc == 0 && !skipped) {
        /* the engines' time: the look less the scaler's share, near enough
         * the whole (the scaler takes well under a millisecond). The
         * engine was busy for all of it; a look's own cost (look_us) is
         * the detector's, the plate stage's is plate_us. */
        __atomic_fetch_add(&g_busy_us, (unsigned long long)all, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_looks, 1ull, __ATOMIC_RELAXED);
        /* the detector's own cost (took ends at its decode): the face and
         * plate stages' are apart (nvt_face_stage_us, plate_us) */
        unsigned was = __atomic_load_n(&g_m.look_us, __ATOMIC_RELAXED);
        __atomic_store_n(&g_m.look_us, (unsigned)((was * 7 + (unsigned)took) / 8), __ATOMIC_RELAXED);
        out->engine_us = (unsigned)all;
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
    memset(out, 0, sizeof *out);
    /* not under g_look_lock, held through a look and a plate read (some
     * hundreds of ms): the status (the UI's timer) does not wait for them */
    out->busy_us = __atomic_load_n(&g_busy_us, __ATOMIC_RELAXED);
    out->looks = __atomic_load_n(&g_looks, __ATOMIC_RELAXED);
    out->measured = __atomic_load_n(&g_meas_n, __ATOMIC_RELAXED);
    out->measure_us = __atomic_load_n(&g_meas_us, __ATOMIC_RELAXED);
    out->measure = __atomic_load_n(&g_meas_name, __ATOMIC_RELAXED);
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
    pd_close();
    if (g_dm_dst_blk != HD_COMMON_MEM_VB_INVALID_BLK) hd_common_mem_release_block(g_dm_dst_blk);
    g_dm_dst_blk = HD_COMMON_MEM_VB_INVALID_BLK;
    g_dm_dst_pa = 0;
    g_dm_dst_bytes = 0;
    pthread_mutex_unlock(&g_dlock);
    pthread_mutex_lock(&g_look_lock);
    /* (the measure's, under g_look_lock: the channels forgot their slots above) */
    if (g_dm_fd >= 0) close(g_dm_fd);
    g_dm_fd = -1;
    g_dm_open_ms = 0;
    nvt_face_shutdown();
    if (g_proc_open) {
        hd_videoproc_close(g_proc);
        g_proc_open = 0;
    }
    if (g_out_va) hd_common_mem_munmap((void *)g_out_va, g_out_size);
    g_out_va = NULL;
    if (g_out_blk != HD_COMMON_MEM_VB_INVALID_BLK) hd_common_mem_release_block(g_out_blk);
    g_out_blk = HD_COMMON_MEM_VB_INVALID_BLK;
    if (g_lproc_open) {
        hd_videoproc_close(g_lproc);
        g_lproc_open = 0;
    }
    if (g_lout_va) hd_common_mem_munmap((void *)g_lout_va, g_lout_size);
    g_lout_va = NULL;
    if (g_lout_blk != HD_COMMON_MEM_VB_INVALID_BLK) hd_common_mem_release_block(g_lout_blk);
    g_lout_blk = HD_COMMON_MEM_VB_INVALID_BLK;
    lpr_reader_close(g_m.lpr);
    g_m.lpr = NULL;
    if (g_m.loaded) {
        nvt_engine_close();
        nvt_net_free(&g_m.net);
        g_m.loaded = 0;
    }
    pthread_mutex_unlock(&g_look_lock);
}

/* What the analytics hold of their room now (hal_det_caps_t.mem_*). */
static void mem_now(hal_det_caps_t *out)
{
    out->mem_kb = __atomic_load_n(&g_reserved_kb, __ATOMIC_RELAXED);
    pthread_mutex_lock(&g_dlock);
    unsigned long long chans = g_chan_used > g_pd.budget ? g_chan_used - g_pd.budget : 0, key = g_pd.budget;
    pthread_mutex_unlock(&g_dlock);
    unsigned long long det = (unsigned long long)g_m.net.size + ALIGN_CEIL(IN_W * IN_H * 3 / 2, 4096) +
                             g_dm_dst_bytes + chans;
    out->mem_used_kb[HAL_DET_MEM_DETECT] = (unsigned)(det >> 10);
    /* the plate networks while they are loaded, the keyframe decoder while it is open */
    out->mem_used_kb[HAL_DET_MEM_PLATE] =
        (__atomic_load_n(&g_m.lpr, __ATOMIC_RELAXED) ? LPR_SHARED_KB : 0) + (unsigned)(key >> 10);
    out->mem_used_kb[HAL_DET_MEM_FACE] = nvt_face_usable() ? nvt_face_reserve_kb() : 0;
    out->mem_used_kb[HAL_DET_MEM_EMBED] = nvt_face_embed_kb();
}

/* Faces' likeness: OpenCV's SFace compiles for this engine (nvtnpu-models,
 * sface-112: 23 MB of arena, checked in nvtc's simulator only); running it
 * here (the face aligned from the decoded picture on its landmarks, the
 * network's int16 output) waits for a run on silicon. */
/* nvt_face_embed (a look's face, ch >= 0) or nvt_face_embed_rgb (a
 * picture given, px), with face search's room. */
static int face_embed_any(int ch, int obj, const uint32_t *px, int w, int h, float out[HAL_FACE_EMB], char *why,
                          size_t cap)
{
    if (!out || !why) return -1;
    pthread_mutex_lock(&g_look_lock);
    /* Its arena comes out of detection's room, as the channels' do: taken
     * there under g_dlock before it is loaded (a channel opening meanwhile
     * cannot have it too), given back where the load fails; once loaded
     * shared_bytes counts it. */
    int rc = -1;
    unsigned long long held = 0;
    if (!nvt_face_embed_kb()) {
        unsigned long long need = (unsigned long long)nvt_face_embed_need_kb() << 10;
        unsigned long long room = (unsigned long long)__atomic_load_n(&g_reserved_kb, __ATOMIC_RELAXED) << 10;
        pthread_mutex_lock(&g_dlock);
        if (need && shared_bytes() + pd_held_back() + g_chan_used + need <= room) {
            g_chan_used += need;
            held = need;
        }
        pthread_mutex_unlock(&g_dlock);
        if (!held) snprintf(why, cap, "too little video memory for face search");
    }
    if (px && !g_m.loaded) snprintf(why, cap, "the recorder's detection is not running (no engine open)");
    else if (held || nvt_face_embed_kb())
        rc = px ? nvt_face_embed_rgb(px, w, h, out, why, cap) : nvt_face_embed(ch, obj, out, why, cap);
    if (held) {
        pthread_mutex_lock(&g_dlock);
        g_chan_used -= held;
        pthread_mutex_unlock(&g_dlock);
    }
    pthread_mutex_unlock(&g_look_lock);
    return rc;
}

int hal_det_face_embed(int ch, int obj, float out[HAL_FACE_EMB], char *why, size_t cap)
{
    return face_embed_any(ch, obj, NULL, 0, 0, out, why, cap);
}

int hal_det_face_embed_pic(const uint32_t *xrgb, int w, int h, float out[HAL_FACE_EMB], char *why, size_t cap)
{
    if (!out || !why) return -1;
    if (!nvt_face_embed_there()) {
        snprintf(why, cap, "no face embedding model");
        return -1;
    }
    if (!xrgb) {
        snprintf(why, cap, "no picture");
        return -1;
    }
    return face_embed_any(-1, -1, xrgb, w, h, out, why, cap);
}
