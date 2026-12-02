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
            /* The minor outputs are on channels 4k (up to 960 wide) and
             * 4k+2 (up to 640x720): SAMPLE_COMM_VI_GetSubChnSize. */
            int minor = chn % 4 == 0 ? vi->sub_w <= 960 : chn % 4 == 2 ? vi->sub_w <= 640 && vi->sub_h <= 720 : 0;
            vi->in[in].dev = k;
            vi->in[in].chn = chn;
            vi->in[in].way = p->mux == 1 ? 0 : s;
            vi->in[in].minor = minor;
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
        /* The minor channels' quarter pictures, for the sub-streams' encoders. */
        out[k++] = (hi_dvr_pool_t){ hi_dvr_pic_bytes(vi->sub_w, vi->sub_h), 3u * (unsigned)n };
    }
    /* The decoders' VPSS pictures for the tiles (the decoders make their
     * own picture pools): 720p blocks, 12 for an NVR's four cameras as
     * it ran, three a camera beside analog inputs. */
    unsigned ipb = n ? 3u * (unsigned)ip : (3u * (unsigned)ip > 12 ? 3u * (unsigned)ip : 12);
    if (ipb) out[k++] = (hi_dvr_pool_t){ hi_dvr_pic_bytes(1280, 720), ipb };
    return k;
}

uint32_t hi_dvr_stream_buf(unsigned w, unsigned h) { return w * h * 3 / 4; }

/* hifb's video memory (load_hisilicon: vram0 8100, vram1 and vram2 1620,
 * vram3 32 KiB) and the private pool registered before the first VENC
 * call (768 KiB x 10, hal_cap_start). */
#define HIFB_BYTES      ((8100u + 1620 + 1620 + 32) * 1024)
#define VENC_PRIV_BYTES (768u * 1024 * 10)

uint64_t hi_dvr_mmz_bytes(const hi_dvr_vi_t *vi, int ip, unsigned ip_w, unsigned ip_h)
{
    hi_dvr_pool_t pools[HI_DVR_POOLS];
    int np = hi_dvr_pools(vi, ip, pools);
    uint64_t b = HIFB_BYTES;
    for (int i = 0; i < np; ++i) b += (uint64_t)pools[i].size * pools[i].count;
    if (vi && vi->n) {
        b += VENC_PRIV_BYTES;
        b += (uint64_t)vi->n * (hi_dvr_stream_buf(vi->w, vi->h) + hi_dvr_stream_buf(vi->sub_w, vi->sub_h));
        b += (uint64_t)vi->w * vi->h / 2;       /* the JPEG channel's buffer */
    }
    /* A decoder: its reference and the picture being decoded (the
     * pictures shown are VPSS's, in the pools above), and its stream
     * buffer (half a raw picture, hal_dec_open). */
    b += (uint64_t)ip * (2ull * hi_dvr_pic_bytes(ip_w, ip_h) + (uint64_t)ip_w * ip_h * 3 / 4);
    return b;
}

/* The Mode's figures (hal_mode.h). Estimates, but for the 4x720P row,
 * which ran (capture, display, encoding: OpenIPC/vigil#29) in the 64 MB
 * of MMZ a 128 MB board gives it with load_hisilicon's osmem 64:
 *  - the encoder: four 1080N inputs at 25 fps with their quarter
 *    sub-streams, what Xiongmai's firmware sells on this SoC;
 *  - IP cameras up to 1920 wide (the decoder's limit), four at most, as
 *    the NVR ran; costed as 1080P at 25 fps (not measured);
 *  - analog inputs and IP cameras together: the inputs' VPSS groups are
 *    numbered apart from the decoders' (HI_DVR_VPSS_ANALOG);
 *  - media memory: the display, the UI, the encoders' private pool (24 MB),
 *    then per analog pixel VI/VPSS/VENC's five 4:2:0 blocks, the
 *    sub-stream's and the stream buffers (9 bytes), per IP pixel the
 *    decoder's pictures and VPSS's (6), in steps of 16 MB;
 *    hi_dvr_mmz_bytes stays inside it for every row (test_dvr_plan). */
static const char *const k_verified[] = { "4x720p", NULL };

void hi_dvr_budget(hal_mode_budget_t *b, const afe_dev_t *devs, int n)
{
    memset(b, 0, sizeof *b);
    b->ip_fmts = HAL_FMT_BIT(HAL_FMT_1080P);
    b->ip_max = HI_DVR_IP_MAX;
    b->channels_max = HI_DVR_IP_MAX;            /* an NVR: its decoders' four */
    b->dec_px_s = (uint64_t)HI_DVR_IP_MAX * 1920 * 1080 * 25;
    b->mem_mb = 128;
    b->mmz_base_mb = 24;
    b->mmz_analog_bpp = 9;
    b->mmz_ip_bpp = 6;
    b->mmz_step_mb = 16;
    b->os_min_mb = 40;
    b->split = 1;
    b->verified = k_verified;
    if (!devs || n < 1) return;
    int inputs = 0;
    for (int c = 0; c < n; ++c) inputs += devs[c].caps->inputs;
    if (inputs > HI_DVR_IN_MAX) inputs = HI_DVR_IN_MAX;
    for (int f = 1; f < HAL_FMT_N; ++f) {
        int counts[2] = { inputs, inputs % 2 ? 0 : inputs / 2 };
        for (int k = 0; k < 2; ++k) {
            afe_plan_t p;
            hi_dvr_vi_t vi;
            if (!counts[k] ||
                afe_plan(devs, n, k_class[f], counts[k], 0, AFE_SIG_NONE, HI_DVR_PORT_KHZ, HI_DVR_VI_DEVS, &p) ||
                hi_dvr_vi(&p, &vi))
                continue;
            b->analog_fmts |= HAL_FMT_BIT(f);
            for (int c = 0; c < n; ++c)
                if (devs[c].caps->partial_fmts & AFE_FMT_BIT(p.in)) b->analog_partial |= HAL_FMT_BIT(f);
            break;
        }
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
    if (vi->fps <= HI_DVR_ENC_FPS) return vi->fps;
    uint64_t px = (uint64_t)vi->n * vi->w * vi->h * vi->fps * 5 / 4;
    return px > HI_DVR_ENC_PX_S ? HI_DVR_ENC_FPS : vi->fps;
}
