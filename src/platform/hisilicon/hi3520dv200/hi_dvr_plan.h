/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi_dvr_plan.h — hi3520dv200: what a recorder mode means for the SoC,
 * as plain numbers (no SDK header, so the host tests run it): the analog
 * front end's plan on VI's devices and channels, the common picture
 * pools, the media memory it all takes, and the Mode's budgets with the
 * board's decoder chip. hi_video_pipe.c and hal_hi3520dv200.c turn them
 * into MPP calls. */
#ifndef HI_DVR_PLAN_H
#define HI_DVR_PLAN_H

#include <stdint.h>

#include "afe_plan.h"
#include "hal_mode.h"

#define HI_DVR_IN_MAX     8         /* VI's physical channels (VIU_MAX_PHYCHN_NUM) */
#define HI_DVR_VI_DEVS    2         /* VIU_MAX_DEV_NUM: two BT.656 ports */
#define HI_DVR_PORT_KHZ   148500    /* a VI port's fastest byte clock (VI_PORTMODE_720P, one edge) */
#define HI_DVR_ENC_MAX_W  1920      /* H264E_MAX_WIDTH */
#define HI_DVR_MAX_CH     8         /* channels at once: the display's tiles, the HAL's tables */
/* Network cameras decoded at once: the eight tiles, as the stock firmware
 * of an 8-channel Hi3520D NVR offers. Up to HI_DVR_IP_MAIN they are costed
 * at their main streams, as before (cameras without a sub-stream, a
 * playback of several); past that the grid's sub-streams, some 3 MiB of
 * the MMZ each, and one main stream (hi_dvr_mode_bytes). The decoder
 * itself opens no more than three at 1080p. */
#define HI_DVR_IP_MAX     8
#define HI_DVR_IP_MAIN    4         /* of them costed at their main streams */
#define HI_DVR_DEC_1080P  3         /* of them at 1080p (hi_dvr_budget) */
#define HI_DVR_SD_KHZ     37125     /* below this per input: a CVBS input, VI_PORTMODE_D1 */

/* VPSS groups: a decoder's is its channel's number (0..HI_DVR_MAX_CH-1),
 * an analog input's HI_DVR_VPSS_ANALOG + the input, so that the two never
 * meet (VPSS_MAX_GRP_NUM is 128). VENC: an input's main stream is group
 * and channel `in`, its sub-stream HI_DVR_VENC_SUB + in, the snapshots'
 * JPEG channel HI_DVR_VENC_JPEG, the zero channel's stream
 * HI_DVR_VENC_ZERO and its JPEG channel HI_DVR_VENC_ZJPEG (hi_zero.c;
 * VENC_MAX_GRP_NUM, _CHN_NUM 64). */
#define HI_DVR_VPSS_ANALOG 32
#define HI_DVR_VENC_SUB    8
#define HI_DVR_VENC_JPEG   16
#define HI_DVR_VENC_ZERO   17
#define HI_DVR_VENC_ZJPEG  18

typedef struct {
    int      n;                     /* inputs captured: 0..n-1 */
    int      mux;                   /* VI_WORK_MODE: 1, 2 or 4 inputs a device */
    int      hd;                    /* VI_PORTMODE_720P (HD byte rates); else VI_PORTMODE_D1 */
    int      interlaced;            /* CVBS: VI_SCAN_INTERLACED, both fields */
    unsigned w, h;                  /* each input's picture: VI's capture, the main encoder's */
    unsigned sub_w, sub_h;          /* the sub-stream's, a quarter: its VPSS group's PRE0 channel scales to it */
    unsigned fps;                   /* 25 or 30 */
    unsigned devs;                  /* bit per VI device in use */
    struct {
        int dev, chn, way;          /* VI device, channel and way (the slot in the multiplex) */
    } in[HI_DVR_IN_MAX];
} hi_dvr_vi_t;

/* VI's side of an AFE plan: port k of the plan on VI device k; in 2-mux
 * a device's ways 0 and 1 on channels 4k and 4k+2 (the second re-bound
 * to way 1, as the SDK's SAMPLE_VI_MODE_4_720P does), in 4-mux channels
 * 4k..4k+3, in 1-mux channel 4k. 0, or -1 when VI cannot take it (more
 * than two ports, a picture wider than the encoder takes). */
int hi_dvr_vi(const afe_plan_t *p, hi_dvr_vi_t *vi);

/* The encoder's pixels a second the Mode offers rows on (hal_mode_budget_t
 * enc_px_s): four 1080N inputs at 25 fps with their quarter sub-streams. */
#define HI_DVR_ENC_PX_S (4ull * 960 * 1080 * 25 * 5 / 4)
#define HI_DVR_ENC_FPS  25          /* the rate the Mode costs every class at (chmode.h CHMODE_FPS) */

/* The frame rate the encoders take the inputs at: their own (vi->fps)
 * where the encoder takes all of them at it (HI_DVR_ENC_PX_S, with
 * quarter sub-streams), else the most whole frames a second it takes them
 * at: the cap the Mode offered the row with (chmode_analog_fps). Cameras
 * at 30 fps pick the 30 fps variant of a class (afe_plan_vote): 4x1080N at
 * 30 is more than the encoder, encoded at 25 (VENC drops frames). */
unsigned hi_dvr_enc_fps(const hi_dvr_vi_t *vi);

/* A 4:2:0 semi-planar picture's bytes, both sides aligned to 16. */
uint32_t hi_dvr_pic_bytes(unsigned w, unsigned h);

typedef struct {
    uint32_t size, count;
} hi_dvr_pool_t;

#define HI_DVR_POOLS 4
/* The common pools (VB_CONF_S) for a mode: `vi` its analog inputs (NULL
 * or n 0: none), `ip` its IP cameras. Returns how many pools (at most
 * HI_DVR_POOLS). */
int hi_dvr_pools(const hi_dvr_vi_t *vi, int ip, hi_dvr_pool_t *out);

/* ---- media memory (the MMZ), as measured on the board ----------------------
 *
 * What the kernel modules take when load_hisilicon loads them, before
 * vigild: TDE's 2672 KiB (its 800x600 temporary buffer), hifb's 11372
 * (the vram sizes load_hisilicon gives it: 8100 + 1620 + 1620 + 32),
 * higo_log's 52. vigild adds those up from /proc/media-mem when it
 * starts (hi_dvr_mmz_load_set), so a load script with other sizes is
 * counted as it is. */
#define HI_DVR_MMZ_LOAD_KB   14096
/* Room above what the parts below add up to: allocations not counted
 * (HDMI sound's AO buffers, the drivers' small ones) and the rounding. */
#define HI_DVR_MMZ_MARGIN_KB 2048
/* The least Linux runs vigild in, MB of osmem, as measured on the DVR
 * at its heaviest (an NVR's four decoded cameras, two RTSP clients,
 * snapshots, mem=42M): 4.9 MB the kernel reserves, 31.2 MB in use with
 * vigild at 19-21 MB (11.4 MB the kernel's slab, the MPP modules and
 * the other daemons), some 4 MB of page cache for vigild's code: 40, and
 * 2 MB to spare. mem=32M (28 MB for Linux) ran out with vigild's 10 MB. */
#define HI_DVR_OS_MIN_MB     42
/* VO's composed pictures (hi_display.h HI_DISPLAY_VO_BUFS), at the
 * largest output. */
#define HI_DVR_VO_BUFS       3
#define HI_DVR_VO_MAX_W      1920
#define HI_DVR_VO_MAX_H      1080
/* The private pool registered before the first VENC call (pipe_up). */
#define HI_DVR_VENC_REG_BLK  4096
#define HI_DVR_VENC_REG_CNT  1
/* The reference frames an IP camera's decoder is costed with: VDEC
 * takes the camera's own (its SPS, hal_dec_open), each a picture, 3 MiB
 * at 1080p. Cameras send one; one that sends more gets its decoder where
 * the MMZ has room left, else it is shown as having none. */
#define HI_DVR_DEC_REFS      1
/* The pictures a decoder keeps shown (VDEC_PRTCL_PARAM_S
 * .s32DisplayFrameNum; the driver's default is 2). */
#define HI_DVR_DEC_SHOWN     1
/* A decoder's stream buffer (VDEC_CHN_ATTR_S.u32BufSize): half a raw
 * picture, the least it takes. */
uint32_t hi_dvr_dec_stream_buf(unsigned w, unsigned h);

void     hi_dvr_mmz_load_set(unsigned kb);      /* 0: keep HI_DVR_MMZ_LOAD_KB */
unsigned hi_dvr_mmz_load_kb(void);

/* What vigild allocates in the MMZ for a mode, bytes: VO's tables and
 * composed pictures, the common pools, per analog input its encoder, its
 * VPSS group's noise reduction and (`sub`) its sub-stream's encoder, the
 * snapshot channel, and per IP camera of `ip_w` x `ip_h` its decoder. */
uint64_t hi_dvr_mmz_bytes(const hi_dvr_vi_t *vi, int sub, int ip, unsigned ip_w, unsigned ip_h);
/* What `ip` cameras and the inputs `vi` (NULL: none) allocate, bytes.
 * With analog inputs, or up to HI_DVR_IP_MAIN cameras, every camera at
 * its main stream's main_w x main_h (hi_dvr_mmz_bytes); an NVR of more:
 * one camera's main stream and the others' sub-streams at HAL_SUB_W x
 * HAL_SUB_H, as the Mode's decoder budget counts them. */
uint64_t hi_dvr_mode_bytes(const hi_dvr_vi_t *vi, int ip, unsigned main_w, unsigned main_h);
/* The MMZ mode `m` needs, KiB: the modules' (hi_dvr_mmz_load_kb), what
 * vigild allocates with every sub-stream running, the margin. The
 * budget's mmz_kb. */
uint64_t hi_dvr_mode_mmz_kb(const hal_run_mode_t *m);

/* The encoders' stream buffers (u32BufSize) for a picture of w x h. */
uint32_t hi_dvr_stream_buf(unsigned w, unsigned h);
/* The JPEG channel's: at least the picture's pixels, which jpege.ko asks
 * for ("JPEGE_CreateChn: Buffer [460800] not enough!At least 921600" for
 * 1280x720, and CreateChn's 0xa0078003). */
uint32_t hi_dvr_jpeg_buf(unsigned w, unsigned h);

/* The Mode's budgets for this board: `devs[0..n)` its decoder chips
 * (n 0: an NVR). The formats are those a plan exists for with all the
 * inputs, on VI's two ports: a DVR never offers fewer channels than it
 * has inputs (the Mode caps the frame rate instead, chmode.h). */
void hi_dvr_budget(hal_mode_budget_t *b, const afe_dev_t *devs, int n);

/* The AFE class of a Mode format ("720P", "1080N"...). */
const char *hi_dvr_class(hal_fmt_t f);

#endif /* HI_DVR_PLAN_H */
