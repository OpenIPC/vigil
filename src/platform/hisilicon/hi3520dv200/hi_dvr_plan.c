/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi_dvr_plan.c — hi3520dv200's modes as numbers (hi_dvr_plan.h). */
#include <string.h>

#include "hi_dvr_plan.h"

static const char *const k_class[HAL_FMT_N] = {
    [HAL_FMT_D1] = "D1",       [HAL_FMT_720N] = "720N",   [HAL_FMT_960H] = "960H",
    [HAL_FMT_720P] = "720P",   [HAL_FMT_1080N] = "1080N", [HAL_FMT_1080P] = "1080P",
    [HAL_FMT_3M] = "3MP",      [HAL_FMT_4M] = "4MP",      [HAL_FMT_5M] = "5MP",
};

const char *hi_dvr_class(hal_fmt_t f) { return f > HAL_FMT_NONE && f < HAL_FMT_N ? k_class[f] : NULL; }

int hi_dvr_vi(const afe_plan_t *p, hi_dvr_vi_t *vi)
{
    memset(vi, 0, sizeof *vi);
    const afe_fmt_info_t *pic = afe_fmt_info(p->pic);
    if (p->nport < 1 || p->nport > HI_DVR_VI_DEVS || p->inputs > HI_DVR_IN_MAX || pic->w > HI_DVR_ENC_MAX_W ||
        (p->mux != 1 && p->mux != 2 && p->mux != 4))
        return -1;
    vi->n = p->inputs;
    vi->mux = p->mux;
    vi->interlaced = pic->interlaced;
    /* The byte clock a port runs at for one input, which VI's port mode
     * follows: CVBS 37.125 MHz or less (D1/960H mode), HD formats 74.25
     * or 148.5 (720P mode, as the SDK's 4x720P sample and the board's
     * run with it). */
    vi->hd = pic->signal != AFE_SIG_CVBS;
    vi->w = pic->w;
    vi->h = pic->h;
    vi->sub_w = (pic->w / 2) & ~3u;
    vi->sub_h = (pic->h / 2) & ~1u;
    vi->fps = (pic->fps_num + pic->fps_den / 2) / (pic->fps_den ? pic->fps_den : 1);
    if (vi->fps > 25) vi->fps = 30;
    for (int k = 0; k < p->nport; ++k) {
        for (int s = 0; s < p->mux; ++s) {
            int in = p->port[k].in[s];
            if (in < 0) continue;
            if (in >= HI_DVR_IN_MAX) return -1;
            int chn = 4 * k + (p->mux == 2 ? 2 * s : s);
            vi->in[in].dev = k;
            vi->in[in].chn = chn;
            vi->in[in].way = p->mux == 1 ? 0 : s;
            vi->devs |= 1u << k;
        }
    }
    return 0;
}

uint32_t hi_dvr_pic_bytes(unsigned w, unsigned h) { return ((w + 15) & ~15u) * ((h + 15) & ~15u) * 3 / 2; }

/* A 2x2 tile of a 1080p output: the largest picture VPSS makes for a
 * tile in the layouts the display usually runs (the capture pool's
 * blocks serve them too: VPSS takes its output pictures from the common
 * pools). */
#define TILE_W 960
#define TILE_H 540

int hi_dvr_pools(const hi_dvr_vi_t *vi, int ip, hi_dvr_pool_t *out)
{
    (void)ip;
    int n = vi ? vi->n : 0, k = 0;
    /* VPSS's histogram buffers (196 * 4 bytes, 6 a group), as the
     * vendor's samples give them: every decoder's group and every
     * input's. */
    out[k++] = (hi_dvr_pool_t){ 196 * 4, 6u * (HI_DVR_MAX_CH + (unsigned)n) };
    if (n) {
        /* VI takes its pictures from the common pools only (no private
         * pool on this SDK), and each is held by VPSS and the encoder at
         * once: with 12 720p blocks for four inputs one of them lost most
         * of its frames, with 20 none did (OpenIPC/vigil#29). Five a
         * input, at least a 2x2 tile's size, so that VPSS's pictures for
         * the tiles come from the same pool. */
        uint32_t pic = hi_dvr_pic_bytes(vi->w, vi->h), tile = hi_dvr_pic_bytes(TILE_W, TILE_H);
        out[k++] = (hi_dvr_pool_t){ pic > tile ? pic : tile, 5u * (unsigned)n };
        /* The quarter pictures VPSS makes for the sub-streams' encoders:
         * a running sub-stream held one at most (MinFree in
         * /proc/umap/vb over hours), so two an input. */
        out[k++] = (hi_dvr_pool_t){ hi_dvr_pic_bytes(vi->sub_w, vi->sub_h), 2u * (unsigned)n };
    }
    /* No pool for the decoders' pictures: VDEC keeps its own ("_Vdh"),
     * and their VPSS groups take no common block (VPSS in auto mode feeds
     * VO's composed pictures): 12 and 6 720p blocks set aside for them
     * were never taken (/proc/umap/vb MinFree, an NVR's four 1080p
     * cameras, 2x960H with two, at 1080p in 2x2 and 1x1). */
    return k;
}

uint32_t hi_dvr_stream_buf(unsigned w, unsigned h) { return w * h * 3 / 4; }

uint32_t hi_dvr_jpeg_buf(unsigned w, unsigned h) { return (w * h + 63) & ~63u; }

uint32_t hi_dvr_dec_stream_buf(unsigned w, unsigned h) { return w * h * 3 / 4; }

/* ---- media memory -------------------------------------------------------------
 * What each allocation takes in the MMZ, as /proc/media-mem lists it on
 * the Xiongmai DVR (MPP V2.0.5.1, the firmware's module parameters:
 * H264eVBSource=1, H264eRcnEqualRef=0), worked out from 4x720P, 4x960H,
 * 4xD1, 4x720N, 2x720P with an IP 1080P camera and 2x960H with two runs
 * (test_dvr_plan holds each to the KiB): every allocation is whole 4 KiB
 * pages. Not run: analog inputs 1080 lines high (1080N, 1080P), costed
 * with their height aligned to 16 as the others are. */
#define KIB          1024ull
#define PAGES(b)     (((uint64_t)(b) + 4095) & ~4095ull)
#define VB_BLK_HDR   2048u          /* a common pool's block: its size and this (2832 for 784) */
/* At hal_init, whatever the mode: VO's coefficient tables and channel
 * contexts ("VoCoef" 36, "Chnl" 12 + 8 + 12, "sclcoeffset" 8 KiB) and
 * IVE's two queues (32 KiB each). */
#define SYS_TABLES   (140 * KIB)

static unsigned g_load_kb = HI_DVR_MMZ_LOAD_KB;

void hi_dvr_mmz_load_set(unsigned kb)
{
    if (kb) g_load_kb = kb;
}

unsigned hi_dvr_mmz_load_kb(void) { return g_load_kb; }

/* An H.264 encoder of w x h: its stream buffer ("h264eN_Str", u32BufSize
 * and 12 KiB), its context ("h264eN_Ctx", 12 KiB) and, with
 * H264eVBSource=1, its private pool of two pictures ("vb", H264E's: the
 * reference and the one reconstructed). */
static uint64_t h264e_bytes(unsigned w, unsigned h)
{
    return PAGES(hi_dvr_stream_buf(w, h)) + 12 * KIB + 12 * KIB + PAGES(2ull * hi_dvr_pic_bytes(w, h));
}

/* An analog input's VPSS group, its pictures at SYS_ALIGN_WIDTH's 64-byte
 * stride: noise reduction's "Ref&Mad buf" (two pictures and an eighth of
 * one for the motion), its "model buf" (164 KiB at every size) and, for
 * interlaced CVBS, the de-interlacer's "Die" (a picture's luma). */
static uint64_t vpss_analog_bytes(const hi_dvr_vi_t *vi)
{
    uint64_t stride = (vi->w + 63) & ~63u, h = (vi->h + 15) & ~15u;
    uint64_t b = PAGES(2 * (stride * h * 3 / 2) + stride * h / 8) + 164 * KIB;
    if (vi->interlaced) b += PAGES(stride * h);
    return b;
}

uint64_t hi_dvr_mmz_bytes(const hi_dvr_vi_t *vi, int sub, int ip, unsigned ip_w, unsigned ip_h)
{
    hi_dvr_pool_t pools[HI_DVR_POOLS];
    int np = hi_dvr_pools(vi, ip, pools);
    /* VO's composed pictures: the output's size, its height not aligned
     * (3 x 3110400 bytes at 1080p). */
    uint64_t b = SYS_TABLES + PAGES((uint64_t)HI_DVR_VO_BUFS * HI_DVR_VO_MAX_W * HI_DVR_VO_MAX_H * 3 / 2);
    for (int i = 0; i < np; ++i) b += PAGES((uint64_t)pools[i].count * (pools[i].size + VB_BLK_HDR));
    if (vi && vi->n) {
        b += PAGES((uint64_t)HI_DVR_VENC_REG_BLK * HI_DVR_VENC_REG_CNT);
        b += (uint64_t)vi->n * (h264e_bytes(vi->w, vi->h) + vpss_analog_bytes(vi));
        if (sub) b += (uint64_t)vi->n * h264e_bytes(vi->sub_w, vi->sub_h);
        b += PAGES(hi_dvr_jpeg_buf(vi->w, vi->h)) + 16 * KIB;           /* "Jpege16", the snapshots' */
    }
    /* The decoders (vfmw's, VDEC's): once vfmw's own ("vfmw_hal_0" 576,
     * "vfmw_scd_msg" 128, "vfmw_tracer" 32 KiB), then a channel's context
     * and small buffers ("VdecN_Ctx" 308, "_SliceData" 12, "_NodeData" 4,
     * "_UsrBuf" 8 KiB), its stream splitter's buffer ("_Scd": a raw
     * picture, unaligned, and 8 KiB), its pictures ("_Vdh": the references,
     * those shown and the one decoded, and up to 2 KiB: 1 KiB counted;
     * 9184 KiB at 1080p, 4052 at 720p), its stream
     * buffer ("_StreamBuf": hal_dec_open's u32BufSize, three quarters of
     * the pixels, and half the pixels more) and its VPSS group's "model
     * buf" (164 KiB, as an analog input's). */
    if (ip > 0) {
        uint64_t px = (uint64_t)ip_w * ip_h;
        b += 736 * KIB;
        b += (uint64_t)ip * (332 * KIB + PAGES(px * 3 / 2) + 8 * KIB +
                             PAGES((HI_DVR_DEC_REFS + HI_DVR_DEC_SHOWN + 1ull) * hi_dvr_pic_bytes(ip_w, ip_h) + KIB) +
                             PAGES(hi_dvr_dec_stream_buf(ip_w, ip_h) + px / 2) + 164 * KIB);
    }
    return b;
}

/* The largest picture of a class: its AFE formats' (PAL's height for
 * CVBS), as VI captures it. */
static int class_vi(hal_fmt_t f, int n, hi_dvr_vi_t *vi)
{
    memset(vi, 0, sizeof *vi);
    const char *cls = hi_dvr_class(f);
    if (!cls || n < 1) return -1;
    for (int a = 1; a < AFE_FMT_COUNT; ++a) {
        const afe_fmt_info_t *fi = afe_fmt_info((afe_fmt_t)a);
        if (!fi->name || strcmp(fi->name, cls)) continue;
        if (fi->w > vi->w) vi->w = fi->w;
        if (fi->h > vi->h) vi->h = fi->h;
        if (fi->interlaced) vi->interlaced = 1;
    }
    if (!vi->w) return -1;
    vi->n = n;
    vi->sub_w = (vi->w / 2) & ~3u;
    vi->sub_h = (vi->h / 2) & ~1u;
    return 0;
}

uint64_t hi_dvr_mode_bytes(const hi_dvr_vi_t *vi, int ip, unsigned main_w, unsigned main_h)
{
    /* Up to HI_DVR_IP_MAIN, and beside analog inputs, every camera at its
     * main stream's size: cameras without a sub-stream show their main
     * stream in the tile, and a playback of several decodes main streams
     * (the split measured with three 1080p cameras and a 720p one). An
     * NVR of more: the grid shows sub-streams and full screen one main
     * stream (chmode's ip_px), and VDEC sizes each decoder's pictures from
     * its stream's SPS (VBSource=1), so eight 1080p cameras take some
     * 64 MiB, not 148. A decoder's share is linear in the count (the
     * pools do not depend on it): the difference of two and one. */
    if (vi || ip <= HI_DVR_IP_MAIN) return hi_dvr_mmz_bytes(vi, 1, ip > 0 ? ip : 0, main_w, main_h);
    uint64_t sub = hi_dvr_mmz_bytes(NULL, 0, 2, HAL_SUB_W, HAL_SUB_H) - hi_dvr_mmz_bytes(NULL, 0, 1, HAL_SUB_W, HAL_SUB_H);
    return hi_dvr_mmz_bytes(NULL, 1, 1, main_w, main_h) + (uint64_t)(ip - 1) * sub;
}

uint64_t hi_dvr_mode_mmz_kb(const hal_run_mode_t *m)
{
    hi_dvr_vi_t vi;
    int analog = m->analog > 0 && class_vi(m->afmt, m->analog, &vi) == 0;
    /* An IP camera is costed at its class's picture, 1080P unclassed
     * (the largest the decoder takes that a class names). */
    hi_dvr_vi_t ipv;
    if (m->ip <= 0 || class_vi(m->ipfmt != HAL_FMT_NONE ? m->ipfmt : HAL_FMT_1080P, 1, &ipv) < 0)
        class_vi(HAL_FMT_1080P, 1, &ipv);
    uint64_t b = hi_dvr_mode_bytes(analog ? &vi : NULL, m->ip, ipv.w, ipv.h);
    /* The zero channel's stream (hi_zero.c): its encoder's, as measured
     * at 720x400 ("h264e17_Str" 224, "_Ctx" 12, its "vb" 844 KiB: 1080
     * KiB, MMZ free 11300 -> 10220 KiB); WBC's pictures are blocks of the
     * common pools that are there anyway, nothing more. */
    if (m->zero_w && m->zero_h) b += h264e_bytes(m->zero_w, m->zero_h);
    return g_load_kb + (b + KIB - 1) / KIB + HI_DVR_MMZ_MARGIN_KB;
}

/* The Mode's figures (hal_mode.h). Estimates of the encoder and the
 * decoder, but for the 4x720P row, which ran (capture, display,
 * encoding: OpenIPC/vigil#29):
 *  - the encoder: four 1080N inputs at 25 fps with their quarter
 *    sub-streams, what Xiongmai's firmware sells on this SoC;
 *  - IP cameras up to 1920 wide (the decoder's limit), three of them
 *    1080P at once; up to HI_DVR_IP_MAIN (as the NVR ran) and beside
 *    analog inputs costed at their main streams, 1080P at 25 fps, an NVR
 *    of more (up to HI_DVR_IP_MAX) at one main stream and the others'
 *    sub-streams (hi_dvr_mode_bytes): an estimate, five ran;
 *  - analog inputs and IP cameras together: the inputs' VPSS groups are
 *    numbered apart from the decoders' (HI_DVR_VPSS_ANALOG);
 *  - media memory: what the row allocates, worked out from its parts as
 *    measured on the board (hi_dvr_mode_mmz_kb, docs/platforms/hisilicon.md
 *    "Memory split"), every sub-stream counted; Linux has the rest. */
static const char *const k_verified[] = { "4x720p", NULL };

void hi_dvr_budget(hal_mode_budget_t *b, const afe_dev_t *devs, int n)
{
    memset(b, 0, sizeof *b);
    b->ip_fmts = HAL_FMT_BIT(HAL_FMT_1080P);
    b->ip_max = HI_DVR_IP_MAX;
    b->channels_max = HI_DVR_IP_MAX;            /* an NVR: as many channels as decoders */
    /* Three 1080p decoders at once: a fourth's VDEC_CreateChn fails
     * ("valg alloc mmz buffer failed", its stream buffer) with 18 MB of
     * the MMZ free, where a fourth at 720p opens (the Xiongmai DVR, four
     * RTSP cameras). An NVR's channels are not classed: four at their
     * main streams run where one is smaller, more on their sub-streams. */
    b->dec_px_s = (uint64_t)HI_DVR_DEC_1080P * 1920 * 1080 * 25;
    b->mem_mb = 128;
    b->mmz_kb = hi_dvr_mode_mmz_kb;
    b->os_min_mb = HI_DVR_OS_MIN_MB;
    b->split = 1;
    b->verified = k_verified;
    if (!devs || n < 1) return;
    int inputs = 0;
    for (int c = 0; c < n; ++c) inputs += devs[c].caps->inputs;
    if (inputs > HI_DVR_IN_MAX) inputs = HI_DVR_IN_MAX;
    for (int f = 1; f < HAL_FMT_N; ++f) {
        afe_plan_t p;
        hi_dvr_vi_t vi;
        if (afe_plan(devs, n, k_class[f], inputs, 0, AFE_SIG_NONE, HI_DVR_PORT_KHZ, HI_DVR_VI_DEVS, &p) ||
            hi_dvr_vi(&p, &vi))
            continue;
        b->analog_fmts |= HAL_FMT_BIT(f);
        for (int c = 0; c < n; ++c)
            if (devs[c].caps->partial_fmts & AFE_FMT_BIT(p.in)) b->analog_partial |= HAL_FMT_BIT(f);
    }
    if (!b->analog_fmts) return;
    /* Analog inputs and decoded cameras side by side: eight tiles. */
    b->channels_max = HI_DVR_MAX_CH;
    b->analog_inputs = inputs;
    b->one_format = devs[0].caps->one_format;
    b->analog_fmt = b->analog_fmts & HAL_FMT_BIT(HAL_FMT_720P) ? HAL_FMT_720P : HAL_FMT_NONE;
    b->mixed = 1;
    b->enc_px_s = HI_DVR_ENC_PX_S;
}

unsigned hi_dvr_enc_fps(const hi_dvr_vi_t *vi)
{
    uint64_t load = (uint64_t)vi->n * vi->w * vi->h * 5 / 4;
    if (!load) return vi->fps;
    uint64_t cap = HI_DVR_ENC_PX_S / load;
    if (cap >= vi->fps) return vi->fps;
    /* Over the encoder: the Mode's rate (it costs rows at HI_DVR_ENC_FPS), or what
     * fits below it, the row's cap (chmode_analog_fps). */
    return cap >= HI_DVR_ENC_FPS ? HI_DVR_ENC_FPS : (unsigned)(cap ? cap : 1);
}
