/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi_tlv320aic31.c — the board's TLV320AIC31 audio codec (hi_tlv320aic31.h). */
#define _POSIX_C_SOURCE 200809L
#include "hi_tlv320aic31.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>

/* The drivers' Audio_Ctrl (tlv320aic31.h) and the commands used here: their
 * ioctl takes the bare numbers. */
typedef struct {
    unsigned int chip_num : 3;
    unsigned int audio_in_out : 2;
    unsigned int if_mute_route : 1;
    unsigned int if_powerup : 1;
    unsigned int input_level : 7;
    unsigned int sample : 4;
    unsigned int if_44100hz_series : 1;
    unsigned int data_length : 2;
    unsigned int ctrl_mode : 1;
    unsigned int dac_path : 2;
    unsigned int trans_mode : 2;
    unsigned int reserved : 6;
    unsigned int data_offset : 8;
    unsigned int sampleRate;                    /* hi3536dv100's driver only */
} tlv_ctrl_t;
#define TLV_SET_ADC_SAMPLE    0x21
#define TLV_SET_DAC_SAMPLE    0x22
#define TLV_SET_CTRL_MODE     0x24
#define TLV_SOFT_RESET        0x33
#define TLV_SET_TRANSFER_MODE 0x34

int hi_tlv_present(void) { return access(HI_TLV_DEV, R_OK | W_OK) == 0; }

int hi_tlv_setup(unsigned rate, const char *who)
{
    /* the ADC's divider of its 48 kHz reference (AC31_SET_*K_SAMPLERATE) */
    unsigned div = rate == 8000 ? 0xa : rate == 16000 ? 0x4 : rate == 48000 ? 0x0 : 0xf;
    if (div == 0xf) return -1;
    int fd = open(HI_TLV_DEV, O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "%s: audio input: %s: %s\n", who, HI_TLV_DEV, strerror(errno));
        return -1;
    }
    tlv_ctrl_t c;
    memset(&c, 0, sizeof c);
    const char *step = "reset";
    int r = ioctl(fd, TLV_SOFT_RESET, &c);
    c.ctrl_mode = 0;                            /* slave: AI gives the clocks */
    c.sample = div;
    c.sampleRate = rate;
    if (r == 0) step = "clocks", r = ioctl(fd, TLV_SET_CTRL_MODE, &c);
    c.trans_mode = 0;                           /* I2S, not PCM */
    if (r == 0) step = "I2S", r = ioctl(fd, TLV_SET_TRANSFER_MODE, &c);
    if (r == 0) step = "DAC rate", r = ioctl(fd, TLV_SET_DAC_SAMPLE, &c);
    if (r == 0) step = "ADC rate", r = ioctl(fd, TLV_SET_ADC_SAMPLE, &c);
    if (r != 0) fprintf(stderr, "%s: audio input: the codec's %s at %u Hz: %s\n", who, step, rate, strerror(errno));
    close(fd);
    return r == 0 ? 0 : -1;
}
