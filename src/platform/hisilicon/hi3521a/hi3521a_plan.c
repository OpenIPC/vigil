/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi3521a_plan.c — Hi3521A / Hi3520DV300 modes as numbers (hi3521a_plan.h).
 *
 * Where the figures come from: the data sheets (Hi3521A and Hi3520D V300
 * Brief Data Sheets, Issue 04: VI ports and rates, the rated encoding and
 * decoding), the SDK (Hi3521A_SDK_V1.0.5.0: hi_defines.h's limits, the
 * samples' VI channels, pools and stream buffers). Nothing here has been
 * measured on a board; the per-pixel memory figures are estimates from
 * those allocations. */
#include <string.h>

#include "hi3521a_plan.h"

static const char *const k_class[HAL_FMT_N] = {
    [HAL_FMT_D1] = "D1",       [HAL_FMT_720N] = "720N",   [HAL_FMT_960H] = "960H",
    [HAL_FMT_720P] = "720P",   [HAL_FMT_1080N] = "1080N", [HAL_FMT_1080P] = "1080P",
    [HAL_FMT_3M] = "3MP",      [HAL_FMT_4M] = "4MP",      [HAL_FMT_5M] = "5MP",
};

const char *hi3521a_class(hal_fmt_t f) { return f > HAL_FMT_NONE && f < HAL_FMT_N ? k_class[f] : NULL; }

void hi3521a_wire(afe_dev_t *devs, int n)
{
    for (int c = 0; c < n; ++c) {
        afe_dev_t *d = &devs[c];
        d->nwired = 0;
        if (d->caps && d->caps->chip == AFE_CHIP_NVP6124) {
            d->wired[0] = 2;
            d->wired[1] = 3;
            d->nwired = 2;
        }
    }
}

/* As hi3521a_wire, an NVP6134 on its first port alone: the vendor's port
 * 1 (`portsel` 1, vigil's 0). Xiongmai's Hi3520DV300 DVR (AHB7004T-MH-V2)
 * carries two NVP6134B, at 0x60 and 0x62, each with its four inputs 4-mux
 * on that port to one VI device (qemu-bench: bank 1 0xC2/0xC3 =
 * 0x10/0x32, 0xCA = 0x22, 0xCD = 0x66 on both chips; Sofia's
 * ViAttrReConfigV3 sets up four channels on one device with its 4-mux
 * template, one edge for the NVP6134, its chip type 18). */
void hi3520dv300_wire(afe_dev_t *devs, int n)
{
    hi3521a_wire(devs, n);
    for (int c = 0; c < n; ++c) {
        afe_dev_t *d = &devs[c];
        if (d->caps && d->caps->chip == AFE_CHIP_NVP6134) {
            d->wired[0] = 0;
            d->nwired = 1;
            /* Sofia's channel table puts its input k of a chip on VI way
             * (k + 2) % 4 (hi3521a_vi), and way w carries the chip's
             * channel w: its input k is the chip's channel (k + 2) % 4 (a
             * camera on input 2 showed there with the chip's channel 3
             * the one with video). */
            static const uint8_t rot[4] = { 2, 3, 0, 1 };
            memcpy(d->inmap, rot, sizeof rot);
            d->ninmap = 4;
        }
    }
}

/* The Hi3520DV300's VI has channels 0-7 alone, two devices of four (a
 * channel's device its number / 4, as Sofia's Comm_ViChnConfig takes it):
 * on the AHB7004T-MH-V2 the channels of devices 2 and 3 did not start. */
int hi3521a_ports(hi3521a_model_t model) { return model == HI3521A_MODEL_HI3520DV300 ? 2 : HI3521A_VI_DEVS; }

int hi3521a_port_limits(hi3521a_model_t model, int k, int dual_first, unsigned *max_khz, unsigned *max_khz_dual)
{
    /* The Hi3520DV300: 297 MHz on one edge first, as Sofia runs its VI
     * with an NVP6134, then 148.5 MHz with both edges past it (first when
     * dual_first); the Hi3521A: the latter alone. */
    int kinds = model == HI3521A_MODEL_HI3520DV300 ? 2 : 1;
    if (k < 0 || k >= kinds) return -1;
    int single = kinds == 2 && (dual_first ? k == 1 : k == 0);
    *max_khz = single ? HI3521A_PORT_KHZ_DUAL : HI3521A_PORT_KHZ;
    *max_khz_dual = single ? 0 : HI3521A_PORT_KHZ_DUAL;
    return 0;
}

int hi3521a_vi(const afe_plan_t *p, hi3521a_model_t model, hi3521a_vi_t *vi)
{
    memset(vi, 0, sizeof *vi);
    const afe_fmt_info_t *pic = afe_fmt_info(p->pic);
    if (p->nport < 1 || p->nport > hi3521a_ports(model) || p->inputs > HI3521A_IN_MAX ||
        pic->w > HI3521A_ENC_MAX_W || (p->mux != 1 && p->mux != 2 && p->mux != 4))
        return -1;
    vi->n = p->inputs;
    vi->mux = p->mux;
    vi->interlaced = pic->interlaced;
    vi->half = p->half;
    vi->dual_edge = p->dual_edge;
    vi->w = pic->w;
    vi->h = pic->h;
    vi->sub_w = (pic->w / 2) & ~3u;
    vi->sub_h = (pic->h / 2) & ~1u;
    vi->fps = (pic->fps_num + pic->fps_den / 2) / (pic->fps_den ? pic->fps_den : 1);
    if (vi->fps > 25) vi->fps = 30;
    /* The Hi3520DV300 with four inputs a port, as Xiongmai's Sofia maps
     * the AHB7004T-MH-V2's (its HiSplitDevInit channel table, 0x8EEE4C,
     * for the NVP6134: inputs 1-8 on VI channels 6,7,4,5,2,3,0,1): the
     * plan's first port on the last VI device, and a port's slot s on the
     * device's way (s + 2) % 4. */
    int dv300_4 = model == HI3521A_MODEL_HI3520DV300 && p->mux == 4;
    vi->crop_n = model == HI3521A_MODEL_HI3520DV300 && pic->w == 960 && pic->h == 1080;
    for (int k = 0; k < p->nport; ++k) {
        for (int s = 0; s < p->mux; ++s) {
            int in = p->port[k].in[s];
            if (in < 0) continue;
            if (in >= HI3521A_IN_MAX) return -1;
            int dev = dv300_4 ? p->nport - 1 - k : k, way = dv300_4 ? (s + 2) % 4 : p->mux == 1 ? 0 : s;
            vi->in[in].dev = dev;
            vi->in[in].chn = 4 * dev + (p->mux == 2 ? 2 * s : way);
            vi->in[in].way = way;
            vi->in[in].w = vi->w;
            vi->in[in].h = vi->h;
            vi->devs |= 1u << vi->in[in].dev;
        }
    }
    return 0;
}

/* Main streams and CIF (352x288) sub-streams at 30 fps: the Hi3521A's
 * "4x1080p@30 fps H.264 encoding+4xCIF@30 fps", the Hi3520DV300's
 * "8x960H@30 fps H.264 encoding+8xCIF@30 fps" (its largest). */
uint64_t hi3521a_enc_px_s(hi3521a_model_t model)
{
    if (model == HI3521A_MODEL_HI3520DV300) return 8ull * (960 * 576 + 352 * 288) * 30;
    return 4ull * (1920 * 1080 + 352 * 288) * 30;
}

/* "5x1080p@30 fps H.264 decoding" (Hi3521A), "4x1080p@30 fps" (Hi3520DV300). */
uint64_t hi3521a_dec_px_s(hi3521a_model_t model)
{
    return (model == HI3521A_MODEL_HI3520DV300 ? 4ull : 5ull) * 1920 * 1080 * 30;
}

unsigned hi3521a_enc_fps(const hi3521a_vi_t *vi, hi3521a_model_t model)
{
    uint64_t load = (uint64_t)vi->n * vi->w * vi->h * 5 / 4;
    if (!load) return vi->fps;
    uint64_t cap = hi3521a_enc_px_s(model) / load;
    if (cap >= vi->fps) return vi->fps;
    /* Over the encoder: the Mode's rate (it costs rows at HI3521A_ENC_FPS), or what
     * fits below it, the row's cap (chmode_analog_fps). */
    return cap >= HI3521A_ENC_FPS ? HI3521A_ENC_FPS : (unsigned)(cap ? cap : 1);
}

uint32_t hi3521a_pic_bytes(unsigned w, unsigned h) { return ((w + 15) & ~15u) * ((h + 15) & ~15u) * 3 / 2; }

/* A 2x2 tile of a 1080p output: the largest picture VPSS makes for an
 * input's tile in the layouts the display usually runs. */
#define TILE_W 960
#define TILE_H 540

int hi3521a_pools(const hi3521a_vi_t *vi, int sub, hi3521a_pool_t *out)
{
    int n = vi ? vi->n : 0, k = 0;
    if (!n) return 0;
    /* VI's captures and VPSS's full-size pictures for the main encoder
     * (and the snapshots), and the tile's, all from the common pools. The
     * SDK's samples give eight blocks a VI channel, for VI, VPSS's encoder
     * channel and two VO outputs (HD and SD); there is no SD output here:
     * six, at least a 2x2 tile's size. An estimate, not measured. */
    uint32_t pic = hi3521a_pic_bytes(vi->w, vi->h), tile = hi3521a_pic_bytes(TILE_W, TILE_H);
    out[k++] = (hi3521a_pool_t){ pic > tile ? pic : tile, 6u * (unsigned)n };
    /* The quarter pictures VPSS makes for the sub-streams' encoders. */
    if (sub) out[k++] = (hi3521a_pool_t){ hi3521a_pic_bytes(vi->sub_w, vi->sub_h), 2u * (unsigned)n };
    return k;
}

/* One byte a pixel: at the main streams' 2-4 Mbit/s that is seconds of
 * video, and the SDK takes it (VENC_CHN_ATTR's u32BufSize: at least a
 * picture's luma). Two, the samples', left the AHB7004T-MH-V2's 8x1080N
 * two encoders short of media memory (HI_ERR_VENC_NOMEM). */
uint32_t hi3521a_stream_buf(unsigned w, unsigned h) { return w * h; }

/* hifb's video memory as load_hisilicon gives it (vram0 8100, vram1 1620,
 * vram2 128 KiB). */
#define HIFB_BYTES ((8100u + 1620 + 128) * 1024)
/* The zero channel's JPEG encoder (hi_zero_mpp.c jpeg_setup): a 1080p
 * screen's picture (w*h*3/2), its stream buffer (w*h) and the 2 MB of MMZ
 * it leaves free. */
#define ZERO_JPEG_BYTES (1920u * 1080 * 5 / 2 + 2048u * 1024)

uint64_t hi3521a_mmz_bytes(const hi3521a_vi_t *vi, int sub, int ip, unsigned ip_w, unsigned ip_h)
{
    hi3521a_pool_t pools[HI3521A_POOLS];
    int np = hi3521a_pools(vi, sub, pools);
    uint64_t b = HIFB_BYTES + (uint64_t)HI3521A_TILE_POOL_SIZE * HI3521A_TILE_POOL_COUNT +
                 ZERO_JPEG_BYTES;
    for (int i = 0; i < np; ++i) b += (uint64_t)pools[i].size * pools[i].count;
    if (vi && vi->n) {
        b += (uint64_t)vi->n * hi3521a_stream_buf(vi->w, vi->h);
        if (sub) b += (uint64_t)vi->n * hi3521a_stream_buf(vi->sub_w, vi->sub_h);
        b += hi3521a_stream_buf(vi->w, vi->h);  /* the JPEG channel's */
    }
    /* A decoder's private pool (VBSource=1): two references, the picture
     * being decoded and the one VPSS holds; and its stream buffer (half a
     * raw picture, hal_dec_open). Sized from the stream it decodes: the
     * sub-stream's (HAL_SUB_W x HAL_SUB_H) but for the one camera in a
     * large tile, whose main stream is ip_w x ip_h. */
    if (ip > 0) {
        b += (uint64_t)(ip - 1) * (4ull * hi3521a_pic_bytes(HAL_SUB_W, HAL_SUB_H) + (uint64_t)HAL_SUB_W * HAL_SUB_H * 3 / 4);
        b += 4ull * hi3521a_pic_bytes(ip_w, ip_h) + (uint64_t)ip_w * ip_h * 3 / 4;
    }
    return b;
}

/* The Mode's figures (hal_mode.h), none of them run on a board:
 *  - the encoder and the decoder as the data sheets rate them
 *    (hi3521a_enc_px_s, hi3521a_dec_px_s). The data sheets' DVR figures
 *    share one codec between encoding and decoding ("4x1080p encoding +
 *    1x1080p decoding"); the Mode budgets them apart, so a row with both
 *    at their most is offered and may not run;
 *  - analog formats a plan exists for with every input (a DVR never
 *    offers fewer channels than it has inputs); where the encoder does
 *    not take them all at 25 fps the Mode caps the rate (chmode.h);
 *  - IP cameras: 720P and 1080P classes, as many as the HAL's tables
 *    (16), each costed at its sub-stream and one of them at its main
 *    stream (hal_mode.h HAL_SUB_W), for the decoder and its pools: the
 *    decoder rate and the media memory then decide each row;
 *  - media memory: hifb, the decoders' tile pool, the JPEG channel and
 *    the zero channel's JPEG encoder with the 2 MB it leaves free
 *    (hi_zero_mpp.c: a 1080p screen's picture and stream buffer, ~5 MB;
 *    without room for it the zero channel encodes in software, which the
 *    AHB7004T-MH-V2's 8x1080N did) (32 MB with room), per analog pixel VI's and VPSS's six blocks (at
 *    least a tile's: a D1 input's are larger than its picture), the
 *    sub-stream's two and the stream buffers (15 bytes), per IP pixel the
 *    decoder's pool and stream buffer (7), in steps of 8 MB (so that a
 *    128 MB Hi3520DV300 NVR keeps four 1080P cameras with Linux at 40 MB);
 *    hi3521a_mmz_bytes stays inside it for every row (test_hi3521a_plan);
 *  - RAM when U-Boot's totalmem does not say: 256 MB (Hi3521A), 128 MB
 *    (Hi3520DV300), a guess at the boards sold. */
void hi3521a_budget(hal_mode_budget_t *b, hi3521a_model_t model, const afe_dev_t *devs, int n)
{
    memset(b, 0, sizeof *b);
    int dv300 = model == HI3521A_MODEL_HI3520DV300;
    b->ip_fmts = HAL_FMT_BIT(HAL_FMT_720P) | HAL_FMT_BIT(HAL_FMT_1080P);
    b->ip_max = HI3521A_IP_MAX;
    b->channels_max = b->ip_max;                /* an NVR: its decoders */
    b->dec_px_s = hi3521a_dec_px_s(model);
    b->mem_mb = dv300 ? 128 : 256;
    b->mmz_base_mb = 32;
    b->mmz_analog_bpp = 15;
    b->mmz_ip_bpp = 7;
    b->mmz_step_mb = 8;
    b->os_min_mb = 40;
    b->split = 1;
    b->verified = NULL;
    if (!devs || n < 1) return;
    int inputs = 0;
    for (int c = 0; c < n; ++c) inputs += devs[c].caps->inputs;
    if (inputs > HI3521A_IN_MAX) inputs = HI3521A_IN_MAX;
    for (int f = 1; f < HAL_FMT_N; ++f) {
        afe_plan_t p;
        hi3521a_vi_t vi;
        unsigned mk, md;
        int ok = 0;
        for (int k = 0; !ok && hi3521a_port_limits(model, k, 0, &mk, &md) == 0; ++k)
            ok = !afe_plan_ex(devs, n, k_class[f], inputs, 0, AFE_SIG_NONE, mk, md, hi3521a_ports(model), &p) &&
                 !hi3521a_vi(&p, model, &vi);
        if (!ok) continue;
        b->analog_fmts |= HAL_FMT_BIT(f);
        for (int c = 0; c < n; ++c)
            if (devs[c].caps->partial_fmts & AFE_FMT_BIT(p.in)) b->analog_partial |= HAL_FMT_BIT(f);
    }
    if (!b->analog_fmts) return;
    b->analog_inputs = inputs;
    b->channels_max = inputs + b->ip_max > HI3521A_CH_MAX ? HI3521A_CH_MAX : inputs + b->ip_max;
    b->one_format = devs[0].caps->one_format;
    b->analog_fmt = b->analog_fmts & HAL_FMT_BIT(HAL_FMT_720P) ? HAL_FMT_720P : HAL_FMT_NONE;
    b->mixed = 1;
    b->enc_px_s = hi3521a_enc_px_s(model);
}
