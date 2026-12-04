/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi3521dv100_plan.h — Hi3521DV100 and Hi3520DV400: what a recorder mode
 * means for the SoC, as plain numbers (no SDK header, so the host tests
 * run it): the analog front end's plan on VI's devices and channels, the
 * common picture pools, the media memory it takes, and the Mode's budgets
 * with the board's decoder chips. hi3521dv100_pipe.c and the shared HAL
 * turn them into MPP calls.
 *
 * The two are one die and one SDK (Hi3521DV100_SDK_V2.0.4.0, Linux 3.18,
 * OSAL): the SDK's samples give the Hi3520DV400 half the VI devices
 * (SAMPLE_COMM_VI_GetMaxDev: VIU_MAX_DEV_NUM / 2 for any chip ID but
 * HI3521D_V100) and half the inputs to encode. The build says which
 * (HI3521DV100_MODEL, from the firmware's board), as hi3521a's does. */
#ifndef HI3521DV100_PLAN_H
#define HI3521DV100_PLAN_H

#include <stdint.h>

#include "afe_plan.h"
#include "hal_mode.h"

#define HI3521DV100_IN_MAX     8        /* analog inputs the HAL takes */
#define HI3521DV100_VI_DEVS    4        /* VIU_MAX_DEV_NUM: four 8-bit BT.656 ports (the Hi3520DV400 two) */
/* A port's byte clock on one edge: 148.5 MHz carries 2x720P or 1x1080P,
 * as hi3521a's (HI3521A_PORT_KHZ). The double-edge modes (the SDK's
 * SAMPLE_VI_MODE_6134_2MUX_FHD names one, no sample runs it) are not used. */
#define HI3521DV100_PORT_KHZ   148500
#define HI3521DV100_ENC_MAX_W  4096     /* H264E_MAX_WIDTH */
#define HI3521DV100_CH_MAX     16       /* the HAL's tables (hi_soc.h HI_MAX_CH) */
#define HI3521DV100_IP_MAX     16       /* network cameras: the HAL's tables; sub-streams decoded (hal_mode.h) */

/* VPSS groups: a decoder's is its channel's number (0..CH_MAX-1), an
 * analog input's HI3521DV100_VPSS_ANALOG + the input. VENC channels: an
 * input's main stream `in`, its sub-stream HI3521DV100_VENC_SUB + in, the
 * snapshots' JPEG channel HI3521DV100_VENC_JPEG. */
#define HI3521DV100_VPSS_ANALOG 32
#define HI3521DV100_VENC_SUB    8
#define HI3521DV100_VENC_JPEG   16

typedef enum { HI3521DV100_MODEL_HI3521DV100 = 0, HI3521DV100_MODEL_HI3520DV400 } hi3521dv100_model_t;

typedef struct {
    int      n;                     /* inputs captured: 0..n-1 */
    int      mux;                   /* VI_WORK_MODE: 1, 2 or 4 inputs a device */
    int      interlaced;            /* CVBS: VI_SCAN_INTERLACED */
    unsigned w, h;                  /* each input's picture: VI's capture, the main encoder's */
    unsigned sub_w, sub_h;          /* the sub-stream's, a quarter */
    unsigned fps;                   /* 25 or 30 */
    unsigned devs;                  /* bit per VI device in use */
    struct {
        int dev, chn, way;          /* VI device, channel and way (the slot in the multiplex) */
    } in[HI3521DV100_IN_MAX];
} hi3521dv100_vi_t;

/* The VI ports of a model. */
int hi3521dv100_ports(hi3521dv100_model_t model);

/* The byte of the VI bus device `dev` takes (VI_DEV_ATTR_S.au32CompMask[0]):
 * SAMPLE_COMM_VI_SetMask's, the top byte on an even device and the next
 * one down on an odd one. */
uint32_t hi3521dv100_vi_mask(int dev);

/* VI's side of an AFE plan: port k of the plan on VI device k, its inputs
 * on channels 4k .. 4k+mux-1, input s of the port on way s (each channel
 * bound to its device and way: SAMPLE_COMM_VI_Start binds them in 1-mux,
 * this does in every mux). 0, or -1 when VI cannot take it (more ports
 * than the model has, a picture wider than the encoder takes). */
int hi3521dv100_vi(const afe_plan_t *p, hi3521dv100_model_t model, hi3521dv100_vi_t *vi);

/* The encoder's pixels a second the Mode offers rows on, and the
 * decoder's. ESTIMATES (no data sheet here, hi3521dv100_plan.c). */
uint64_t hi3521dv100_enc_px_s(hi3521dv100_model_t model);
uint64_t hi3521dv100_dec_px_s(hi3521dv100_model_t model);
#define HI3521DV100_ENC_FPS 25      /* the rate the Mode costs every class at (CHMODE_FPS) */

/* The frame rate the encoders take the inputs at: their own where the
 * encoder takes all of them at it (with quarter sub-streams), else the
 * most whole frames a second it takes them at: the cap the Mode offered
 * the row with (chmode_analog_fps). */
unsigned hi3521dv100_enc_fps(const hi3521dv100_vi_t *vi, hi3521dv100_model_t model);

/* A 4:2:0 semi-planar picture's bytes, both sides aligned to 16. */
uint32_t hi3521dv100_pic_bytes(unsigned w, unsigned h);

typedef struct {
    uint32_t size, count;
} hi3521dv100_pool_t;

#define HI3521DV100_POOLS 3
/* The common pools the analog inputs of a mode need (`vi` NULL or n 0:
 * none), besides the decoders' tile pool the shared HAL always has
 * (HI3521DV100_TILE_POOL_*). `sub`: their sub-streams recorded. How many. */
int hi3521dv100_pools(const hi3521dv100_vi_t *vi, int sub, hi3521dv100_pool_t *out);
#define HI3521DV100_TILE_POOL_SIZE  (640u * 320 * 3 / 2)
#define HI3521DV100_TILE_POOL_COUNT 24u

/* The encoders' stream buffers (u32BufSize) for a picture of w x h, and
 * the JPEG channel's: the SDK's samples' (SAMPLE_COMM_VENC_Start), two
 * bytes a pixel. */
uint32_t hi3521dv100_stream_buf(unsigned w, unsigned h);

/* The media memory the mode takes, bytes: hifb's frame buffers, the
 * common pools, the encoders' stream buffers and the snapshot channel,
 * and for each of `ip` cameras of `ip_w` x `ip_h` its decoder's private
 * pool and stream buffer. An estimate of what vigild allocates, not of
 * the drivers' own bookkeeping. */
uint64_t hi3521dv100_mmz_bytes(const hi3521dv100_vi_t *vi, int sub, int ip, unsigned ip_w, unsigned ip_h);

/* The Mode's budgets for this board: `devs[0..n)` its decoder chips (n 0:
 * an NVR). The formats are those a plan exists for with all the inputs
 * (never fewer channels than the inputs), on the model's VI ports. */
void hi3521dv100_budget(hal_mode_budget_t *b, hi3521dv100_model_t model, const afe_dev_t *devs, int n);

/* The AFE class of a Mode format ("720P", "1080N"...). */
const char *hi3521dv100_class(hal_fmt_t f);

#endif /* HI3521DV100_PLAN_H */
