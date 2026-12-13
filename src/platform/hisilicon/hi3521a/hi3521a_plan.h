/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi3521a_plan.h — Hi3521A and Hi3520DV300: what a recorder mode means for
 * the SoC, as plain numbers (no SDK header, so the host tests run it): the
 * analog front end's plan on VI's devices and channels, the common picture
 * pools, the media memory it takes, and the Mode's budgets with the board's
 * decoder chips. hi3521a_pipe.c and the shared HAL turn them into MPP
 * calls.
 *
 * The two are one die (one SC_SYSID, one SDK, one kernel); the Hi3520DV300
 * has two of the four VI ports and a slower codec. vigild cannot tell
 * them apart at run time, so the build says which (HI3521A_MODEL, from
 * the firmware's board). */
#ifndef HI3521A_PLAN_H
#define HI3521A_PLAN_H

#include <stdint.h>

#include "afe_plan.h"
#include "hal_mode.h"

#define HI3521A_IN_MAX     8        /* analog inputs: the Hi3521A's 8x720P */
#define HI3521A_VI_DEVS    4        /* VIU_MAX_DEV_NUM: four 8-bit BT.656 ports (the Hi3520DV300: two, channels 0-7) */
/* A port's byte clock on one edge: 148.5 MHz carries 2x720P or 1x1080P
 * (the data sheets' "144 MHz/148.5 MHz 2x720p TDM inputs for each 8-bit
 * interface"). Both edges of it carry 297 MHz of data, two 1080P: the
 * SDK's SAMPLE_VI_MODE_8_1080P sets VI_CLK_EDGE_DOUBLE for the NVP6124's
 * 2MUX_FHD (sample_comm_vi.c SAMPLE_COMM_VI_StartDev). */
#define HI3521A_PORT_KHZ   148500
#define HI3521A_PORT_KHZ_DUAL 297000
#define HI3521A_ENC_MAX_W  2592     /* H264E_MAX_WIDTH */
#define HI3521A_CH_MAX     16       /* the HAL's tables (hi_soc.h HI_MAX_CH) */
#define HI3521A_IP_MAX     16       /* network cameras: the HAL's tables; sub-streams decoded (hal_mode.h) */

/* VPSS groups: a decoder's is its channel's number (0..HI3521A_CH_MAX-1),
 * an analog input's HI3521A_VPSS_ANALOG + the input. VENC channels: an
 * input's main stream `in`, its sub-stream HI3521A_VENC_SUB + in, the
 * snapshots' JPEG channel HI3521A_VENC_JPEG. */
#define HI3521A_VPSS_ANALOG 32
#define HI3521A_VENC_SUB    8
#define HI3521A_VENC_JPEG   16

typedef enum { HI3521A_MODEL_HI3521A = 0, HI3521A_MODEL_HI3520DV300 } hi3521a_model_t;

typedef struct {
    int      n;                     /* inputs captured: 0..n-1 */
    int      mux;                   /* VI_WORK_MODE: 1, 2 or 4 inputs a device */
    int      interlaced;            /* CVBS: VI_SCAN_INTERLACED */
    int      dual_edge;             /* VI_CLK_EDGE_DOUBLE: the chips send 297 MHz of data on 148.5 */
    unsigned w, h;                  /* each input's picture: VI's capture, the main encoder's */
    unsigned sub_w, sub_h;          /* the sub-stream's, a quarter */
    int half;                       /* half-width pictures (1080N, 720N): 16:9 at a 2:1 pixel shape */
    unsigned fps;                   /* 25 or 30 */
    unsigned devs;                  /* bit per VI device in use */
    /* A 960x1080 (1080N) capture cropped to 944 from x 16, as Sofia's
     * 1080N on the Hi3520DV300 (its ImageSize 19). */
    int crop_n;
    struct {
        int dev, chn, way;          /* VI device, channel and way (the slot in the multiplex) */
        unsigned w, h;              /* its capture: the plan's, or its camera's own (afe_host_on_input) */
    } in[HI3521A_IN_MAX];
} hi3521a_vi_t;

/* Which of each decoder chip's ports the board sends to VI, as the
 * SDK's samples use them (afe_dev_t.wired): an NVP6124's ports 3 and 4
 * (sample_comm_vi.c VI_MST_NVP6124_CfgV: portsel 2 and 3, chid 0 and
 * 1); every other chip's from its first. afe_host_probe's `wire`. */
void hi3521a_wire(afe_dev_t *devs, int n);
/* hi3521a_wire, an NVP6134 on its first port alone (the Hi3520DV300
 * boards known: Xiongmai AHB7004T-MH-V2, four inputs on it). */
void hi3520dv300_wire(afe_dev_t *devs, int n);

/* The VI ports of a model. */
int hi3521a_ports(hi3521a_model_t model);

/* A port's clock limits for a plan, the model's choices in order of
 * preference (`k` 0, 1...: 0 and *max_khz set; -1 past the last). The
 * Hi3520DV300 first at 297 MHz on one edge: the NVP6134's "single up"
 * (0x66) with VI on one edge, as Xiongmai's Sofia runs the AHB7004T-MH-V2
 * (its Comm_ViPubConfig: one edge for the NVP6134; 148.5 MHz on both
 * edges gave VI no frame there); then 148.5 MHz with 297 on both edges
 * (the Hi3521A's, the SDK's SAMPLE_VI_MODE_8_1080P), first when
 * `dual_first` (vigild's VIGIL_VI_CLOCK=dual, for bring-up). */
int hi3521a_port_limits(hi3521a_model_t model, int k, int dual_first, unsigned *max_khz, unsigned *max_khz_dual);

/* VI's side of an AFE plan: port k of the plan on VI device k; in 2-mux a
 * device's ways 0 and 1 on channels 4k and 4k+2 (the second bound to way
 * 1, as the SDK's SAMPLE_VI_MODE_8_720P does), in 4-mux channels
 * 4k..4k+3, in 1-mux channel 4k (SAMPLE_VI_MODE_4_1080P). 0, or -1 when
 * VI cannot take it (more ports than the model has, a picture wider than
 * the encoder takes). */
int hi3521a_vi(const afe_plan_t *p, hi3521a_model_t model, hi3521a_vi_t *vi);

/* The encoder's pixels a second the Mode offers rows on (the data sheets'
 * rated encoding, main streams and CIF sub-streams at 30 fps), and the
 * decoder's (their rated decoding). */
uint64_t hi3521a_enc_px_s(hi3521a_model_t model);
uint64_t hi3521a_dec_px_s(hi3521a_model_t model);
#define HI3521A_ENC_FPS 25          /* the rate the Mode costs every class at (CHMODE_FPS) */

/* The frame rate the encoders take the inputs at: their own where the
 * encoder takes all of them at it (with quarter sub-streams), else the
 * most whole frames a second it takes them at: the cap the Mode offered
 * the row with (chmode_analog_fps), "8x1080N at 15 fps". */
unsigned hi3521a_enc_fps(const hi3521a_vi_t *vi, hi3521a_model_t model);

/* A 4:2:0 semi-planar picture's bytes, both sides aligned to 16. */
uint32_t hi3521a_pic_bytes(unsigned w, unsigned h);

typedef struct {
    uint32_t size, count;
} hi3521a_pool_t;

#define HI3521A_POOLS 3
/* The common pools the analog inputs of a mode need (`vi` NULL or n 0:
 * none), besides the decoders' tile pool the shared HAL always has
 * (HI3521A_TILE_POOL_*). `sub`: their sub-streams recorded. How many. */
int hi3521a_pools(const hi3521a_vi_t *vi, int sub, hi3521a_pool_t *out);
#define HI3521A_TILE_POOL_SIZE  (640u * 320 * 3 / 2)
#define HI3521A_TILE_POOL_COUNT 24u

/* The encoders' stream buffers (u32BufSize) for a picture of w x h, and
 * the JPEG channel's: the SDK's samples' (SAMPLE_COMM_VENC_Start,
 * SnapStart) took two bytes a pixel; one here (hi3521a_plan.c). */
uint32_t hi3521a_stream_buf(unsigned w, unsigned h);

/* The media memory the mode takes, bytes: hifb's frame buffers, the
 * common pools, the encoders' stream buffers and the snapshot channel,
 * and for each of `ip` cameras of `ip_w` x `ip_h` its decoder's private
 * pool (two references, the picture being decoded and the one VPSS holds)
 * and stream buffer. An estimate of what vigild allocates, not of the
 * drivers' own bookkeeping. */
uint64_t hi3521a_mmz_bytes(const hi3521a_vi_t *vi, int sub, int ip, unsigned ip_w, unsigned ip_h);

/* The Mode's budgets for this board: `devs[0..n)` its decoder chips (n 0:
 * an NVR). The formats are those a plan exists for with all the inputs
 * (never fewer channels than the inputs), on the model's VI ports. */
void hi3521a_budget(hal_mode_budget_t *b, hi3521a_model_t model, const afe_dev_t *devs, int n);

/* The AFE class of a Mode format ("720P", "1080N"...). */
const char *hi3521a_class(hal_fmt_t f);

#endif /* HI3521A_PLAN_H */
