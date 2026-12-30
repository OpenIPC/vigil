/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fy_audio.c — HDMI sound on FY01 behind the shared HAL's AO calls
 * (include/hi_comm_aio.h). The transmitter takes its sound from I2S
 * device 3, as master, two channels in 32-bit slots, one mixed buffer a
 * frame (the SDK's xvr_demo). That device has no volume of its own (the
 * SDK's is the codec's): the samples are scaled here. */
#include "fy_audio.h"

#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>

#define DEV        I2S_DEV3
#define PTS_MAX    2048
#define UNITY      65536

static struct {
    pthread_mutex_t lock;                           /* the gain: set from the UI, used by the audio thread */
    int32_t         gain;                           /* 16.16 */
    int             mute;
    unsigned        pts;                            /* samples a frame */
    unsigned        frames;                         /* frames in the device's queue */
    int32_t         mix[PTS_MAX * 2];
} g = { .lock = PTHREAD_MUTEX_INITIALIZER, .gain = UNITY };

FY_S32 vg_ao_set_pub_attr(int dev, const vg_aio_attr_t *a)
{
    (void)dev;
    if (a->u32ChnCnt != 2 || a->enBitwidth != AUDIO_BIT_WIDTH_16 || !a->u32PtNumPerFrm || a->u32PtNumPerFrm > PTS_MAX)
        return FY_FAILURE;
    g.pts = a->u32PtNumPerFrm;
    g.frames = a->u32FrmNum;
    AIO_ATTR_S d;
    memset(&d, 0, sizeof d);
    d.fs_rate = a->enSamplerate;
    d.chn_num = AUDIO_CHN_NUM_2;
    d.chn_width = AUDIO_BIT_WIDTH_32;
    d.is_slave = AIO_MODE_I2S_MASTER;
    d.set_param = I2S_CLK_DIV;
    d.i2s_rxt_mode = I2S_TXF_MODE;
    d.i2s_data_format = I2S_MIX_DATA_FORMAT;
    d.u32DmaSize = g.pts * 2 * sizeof g.mix[0];
    return FY_MPI_AO_SetPubAttr(DEV, IOC_AICMD_BUTT, &d);
}

/* The channel before its device, as the SDK's StartAo has them; the shared
 * HAL enables the device first, so both start with the channel. */
FY_S32 vg_ao_enable(int dev) { (void)dev; return FY_SUCCESS; }
FY_S32 vg_ao_disable(int dev) { (void)dev; return FY_MPI_AO_Disable(DEV); }

FY_S32 vg_ao_enable_chn(int dev, int chn)
{
    (void)dev;
    AUDIO_FRAME_E f;
    memset(&f, 0, sizeof f);
    f.frame_cnt = g.frames;
    f.frame_size = g.pts * 2 * sizeof g.mix[0];
    FY_S32 rc = FY_MPI_AO_SetChnParam(DEV, chn, &f);
    /* 1: the frames are stereo in the slots' width already. By default the
     * library takes 16-bit mono and makes the second channel itself. */
    if (rc == FY_SUCCESS) rc = FY_MPI_AO_DisableReSmp(DEV, chn, 1);
    if (rc == FY_SUCCESS) rc = FY_MPI_AO_EnableChn(DEV, chn);
    if (rc == FY_SUCCESS && (rc = FY_MPI_AO_Enable(DEV)) != FY_SUCCESS) FY_MPI_AO_DisableChn(DEV, chn);
    return rc;
}

FY_S32 vg_ao_disable_chn(int dev, int chn) { (void)dev; return FY_MPI_AO_DisableChn(DEV, chn); }

FY_S32 vg_ao_send(int dev, int chn, const vg_audio_frame_t *f, int ms)
{
    (void)dev;
    const int16_t *l = f->pVirAddr[0], *r = f->pVirAddr[1];
    unsigned n = f->u32Len / sizeof *l;
    if (n != g.pts) return FY_FAILURE;
    pthread_mutex_lock(&g.lock);
    int32_t k = g.mute ? 0 : g.gain;
    pthread_mutex_unlock(&g.lock);
    /* 16 bits at the top of the 32-bit slot: sample * 65536 * gain; the
     * gain is at most 1 (vg_ao_volume), so it cannot overflow. */
    for (unsigned i = 0; i < n; ++i) {
        g.mix[2 * i] = l[i] * k;
        g.mix[2 * i + 1] = r[i] * k;
    }
    AUDIO_FRAME_S d;
    memset(&d, 0, sizeof d);
    d.enBitwidth = AUDIO_BIT_WIDTH_32;
    d.enSoundmode = AUDIO_SOUND_MODE_STEREO;
    d.pVirAddr = g.mix;
    d.u32Len = n * 2 * sizeof g.mix[0];
    return FY_MPI_AO_SendFrame(DEV, chn, &d, ms);
}

FY_S32 vg_ao_volume(int dev, int db)
{
    (void)dev;
    pthread_mutex_lock(&g.lock);
    g.gain = db >= 0 ? UNITY : (int32_t)(UNITY * pow(10, db / 20.0));
    pthread_mutex_unlock(&g.lock);
    return FY_SUCCESS;
}

FY_S32 vg_ao_mute(int dev, FY_BOOL on, const void *fade)
{
    (void)dev;
    (void)fade;
    pthread_mutex_lock(&g.lock);
    g.mute = on == FY_TRUE;
    pthread_mutex_unlock(&g.lock);
    return FY_SUCCESS;
}
