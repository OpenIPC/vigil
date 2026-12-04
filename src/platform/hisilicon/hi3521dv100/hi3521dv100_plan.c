/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi3521dv100_plan.c — Hi3521DV100 / Hi3520DV400 modes as numbers
 * (hi3521dv100_plan.h).
 *
 * Where the figures come from: the SDK (Hi3521DV100_SDK_V2.0.4.0:
 * hi_defines.h's limits, sample_comm_vi.c's devices, masks and channels,
 * sample_venc.c's 4x1080P (Hi3521DV100) and 2x1080P (any other chip ID)
 * encoding, the samples' pools and stream buffers) and the firmware's
 * load_hisilicon (hifb's video memory). No data sheet of either chip is at
 * hand: the encoder's and decoder's rates are ESTIMATES (below), and
 * nothing here has been measured on a board. */
#include <string.h>

#include "hi3521dv100_plan.h"

static const char *const k_class[HAL_FMT_N] = {
    [HAL_FMT_D1] = "D1",       [HAL_FMT_720N] = "720N",   [HAL_FMT_960H] = "960H",
    [HAL_FMT_720P] = "720P",   [HAL_FMT_1080N] = "1080N", [HAL_FMT_1080P] = "1080P",
    [HAL_FMT_3M] = "3MP",      [HAL_FMT_4M] = "4MP",      [HAL_FMT_5M] = "5MP",
};

const char *hi3521dv100_class(hal_fmt_t f) { return f > HAL_FMT_NONE && f < HAL_FMT_N ? k_class[f] : NULL; }

int hi3521dv100_ports(hi3521dv100_model_t model)
{
    return model == HI3521DV100_MODEL_HI3520DV400 ? HI3521DV100_VI_DEVS / 2 : HI3521DV100_VI_DEVS;
}

uint32_t hi3521dv100_vi_mask(int dev) { return 0xFF000000u >> (8 * (dev % 2)); }

int hi3521dv100_vi(const afe_plan_t *p, hi3521dv100_model_t model, hi3521dv100_vi_t *vi)
{
    memset(vi, 0, sizeof *vi);
    const afe_fmt_info_t *pic = afe_fmt_info(p->pic);
    if (p->nport < 1 || p->nport > hi3521dv100_ports(model) || p->inputs > HI3521DV100_IN_MAX ||
        pic->w > HI3521DV100_ENC_MAX_W || (p->mux != 1 && p->mux != 2 && p->mux != 4))
        return -1;
    vi->n = p->inputs;
    vi->mux = p->mux;
    vi->interlaced = pic->interlaced;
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
            if (in >= HI3521DV100_IN_MAX) return -1;
            vi->in[in].dev = k;
            vi->in[in].chn = 4 * k + s;
            vi->in[in].way = s;
            vi->devs |= 1u << k;
        }
    }
    return 0;
}

/* ESTIMATES, main streams and CIF (352x288) sub-streams at 30 fps: the
 * Hi3521DV100 as the SDK's sample_venc runs it (four 1080P inputs), the
 * Hi3520DV400 at half (the sample's two 1080P inputs on its two VI
 * devices; sold as a 4x1080N DVR chip, the same pixels). */
uint64_t hi3521dv100_enc_px_s(hi3521dv100_model_t model)
{
    uint64_t n = model == HI3521DV100_MODEL_HI3520DV400 ? 2 : 4;
    return n * (1920 * 1080 + 352 * 288) * 30;
}

/* ESTIMATES: 4x1080p30 (Hi3521DV100), 2x1080p30 (Hi3520DV400). */
uint64_t hi3521dv100_dec_px_s(hi3521dv100_model_t model)
{
    return (model == HI3521DV100_MODEL_HI3520DV400 ? 2ull : 4ull) * 1920 * 1080 * 30;
}

unsigned hi3521dv100_enc_fps(const hi3521dv100_vi_t *vi, hi3521dv100_model_t model)
{
    uint64_t load = (uint64_t)vi->n * vi->w * vi->h * 5 / 4;
    if (!load) return vi->fps;
    uint64_t cap = hi3521dv100_enc_px_s(model) / load;
    if (cap >= vi->fps) return vi->fps;
    /* Over the encoder: the Mode's rate (it costs rows at HI3521DV100_ENC_FPS), or what
     * fits below it, the row's cap (chmode_analog_fps). */
    return cap >= HI3521DV100_ENC_FPS ? HI3521DV100_ENC_FPS : (unsigned)(cap ? cap : 1);
}

uint32_t hi3521dv100_pic_bytes(unsigned w, unsigned h) { return ((w + 15) & ~15u) * ((h + 15) & ~15u) * 3 / 2; }

/* A 2x2 tile of a 1080p output: the largest picture VPSS makes for an
 * input's tile in the layouts the display usually runs. */
#define TILE_W 960
#define TILE_H 540

int hi3521dv100_pools(const hi3521dv100_vi_t *vi, int sub, hi3521dv100_pool_t *out)
{
    int n = vi ? vi->n : 0, k = 0;
    if (!n) return 0;
    /* VI's captures and VPSS's full-size pictures for the main encoder
     * (and the snapshots), and the tile's, from the common pools: six
     * blocks an input, at least a 2x2 tile's size, as hi3521a's (the
     * samples' eight less the SD output's). An estimate, not measured. */
    uint32_t pic = hi3521dv100_pic_bytes(vi->w, vi->h), tile = hi3521dv100_pic_bytes(TILE_W, TILE_H);
    out[k++] = (hi3521dv100_pool_t){ pic > tile ? pic : tile, 6u * (unsigned)n };
    /* The quarter pictures VPSS makes for the sub-streams' encoders. */
    if (sub) out[k++] = (hi3521dv100_pool_t){ hi3521dv100_pic_bytes(vi->sub_w, vi->sub_h), 2u * (unsigned)n };
    return k;
}

uint32_t hi3521dv100_stream_buf(unsigned w, unsigned h) { return w * h * 2; }

/* hifb's video memory as the firmware's load_hisilicon gives it on a vigil
 * image (vram0 8100 KiB for the UI at 1080p ARGB8888, vram1 128, vram3 128
 * for the cursor layer). */
#define HIFB_BYTES ((8100u + 128 + 128) * 1024)

uint64_t hi3521dv100_mmz_bytes(const hi3521dv100_vi_t *vi, int sub, int ip, unsigned ip_w, unsigned ip_h)
{
    hi3521dv100_pool_t pools[HI3521DV100_POOLS];
    int np = hi3521dv100_pools(vi, sub, pools);
    uint64_t b = HIFB_BYTES + (uint64_t)HI3521DV100_TILE_POOL_SIZE * HI3521DV100_TILE_POOL_COUNT;
    for (int i = 0; i < np; ++i) b += (uint64_t)pools[i].size * pools[i].count;
    if (vi && vi->n) {
        b += (uint64_t)vi->n * hi3521dv100_stream_buf(vi->w, vi->h);
        if (sub) b += (uint64_t)vi->n * hi3521dv100_stream_buf(vi->sub_w, vi->sub_h);
        b += hi3521dv100_stream_buf(vi->w, vi->h);  /* the JPEG channel's */
    }
    /* A decoder's private pool (VBSource=1): two references, the picture
     * being decoded and the one VPSS holds; and its stream buffer (half a
     * raw picture, hal_dec_open). Sized from the stream it decodes: the
     * sub-stream's (HAL_SUB_W x HAL_SUB_H) but for the one camera in a
     * large tile, whose main stream is ip_w x ip_h. */
    if (ip > 0) {
        b += (uint64_t)(ip - 1) * (4ull * hi3521dv100_pic_bytes(HAL_SUB_W, HAL_SUB_H) + (uint64_t)HAL_SUB_W * HAL_SUB_H * 3 / 4);
        b += 4ull * hi3521dv100_pic_bytes(ip_w, ip_h) + (uint64_t)ip_w * ip_h * 3 / 4;
    }
    return b;
}

/* The Mode's figures (hal_mode.h), none of them run on a board:
 *  - the encoder and the decoder as estimated above. The Mode budgets
 *    them apart; on these chips one codec block does both, so a row with
 *    both at their most is offered and may not run;
 *  - analog formats a plan exists for with every input (a DVR never
 *    offers fewer channels than it has inputs); where the encoder does
 *    not take them all at 25 fps the Mode caps the rate (chmode.h);
 *  - IP cameras: 720P and 1080P classes (H.264 and H.265), as many as
 *    the HAL's tables (16), each costed at its sub-stream and one of them
 *    at its main stream (hal_mode.h HAL_SUB_W): the decoder rate and the
 *    media memory decide each row;
 *  - media memory: as hi3521a's (the same allocations): 24 MB of base,
 *    15 bytes an analog pixel, 7 an IP pixel, in steps of 8 MB;
 *    hi3521dv100_mmz_bytes stays inside it for every row
 *    (test_hi3521dv100_plan);
 *  - RAM when U-Boot's totalmem does not say: 256 MB (Hi3521DV100),
 *    128 MB (Hi3520DV400), a guess at the boards sold (the SDK's demo
 *    boards have 1 GB and 512 MB). */
void hi3521dv100_budget(hal_mode_budget_t *b, hi3521dv100_model_t model, const afe_dev_t *devs, int n)
{
    memset(b, 0, sizeof *b);
    int dv400 = model == HI3521DV100_MODEL_HI3520DV400;
    b->ip_fmts = HAL_FMT_BIT(HAL_FMT_720P) | HAL_FMT_BIT(HAL_FMT_1080P);
    b->ip_max = HI3521DV100_IP_MAX;
    b->channels_max = b->ip_max;                /* an NVR: its decoders */
    b->dec_px_s = hi3521dv100_dec_px_s(model);
    b->mem_mb = dv400 ? 128 : 256;
    b->mmz_base_mb = 24;
    b->mmz_analog_bpp = 15;
    b->mmz_ip_bpp = 7;
    b->mmz_step_mb = 8;
    b->os_min_mb = 40;
    b->split = 1;
    b->verified = NULL;
    if (!devs || n < 1) return;
    int inputs = 0;
    for (int c = 0; c < n; ++c) inputs += devs[c].caps->inputs;
    if (inputs > HI3521DV100_IN_MAX) inputs = HI3521DV100_IN_MAX;
    for (int f = 1; f < HAL_FMT_N; ++f) {
        afe_plan_t p;
        hi3521dv100_vi_t vi;
        if (afe_plan(devs, n, k_class[f], inputs, 0, AFE_SIG_NONE, HI3521DV100_PORT_KHZ, hi3521dv100_ports(model), &p) ||
            hi3521dv100_vi(&p, model, &vi))
            continue;
        b->analog_fmts |= HAL_FMT_BIT(f);
        for (int c = 0; c < n; ++c)
            if (devs[c].caps->partial_fmts & AFE_FMT_BIT(p.in)) b->analog_partial |= HAL_FMT_BIT(f);
    }
    if (!b->analog_fmts) return;
    b->analog_inputs = inputs;
    b->channels_max = inputs + b->ip_max > HI3521DV100_CH_MAX ? HI3521DV100_CH_MAX : inputs + b->ip_max;
    b->one_format = devs[0].caps->one_format;
    b->analog_fmt = b->analog_fmts & HAL_FMT_BIT(HAL_FMT_720P) ? HAL_FMT_720P : HAL_FMT_NONE;
    b->mixed = 1;
    b->enc_px_s = hi3521dv100_enc_px_s(model);
}
