/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi_tlv320aic31.h — TI's TLV320AIC31, the audio codec the HiSilicon SDKs
 * have a driver for on these SoCs (extdrv/tlv320aic31: openhisilicon's
 * open_tlv_320aic31.ko on hi3536dv100, the firmware's tlv_320aic31.ko on
 * hi3520dv200), for a board's audio input on AI device 0. Both drivers
 * take the same ioctl numbers; hi3520dv200's Audio_Ctrl ends before
 * sampleRate, which the driver then does not read. */
#ifndef HI_TLV320AIC31_H
#define HI_TLV320AIC31_H

#define HI_TLV_DEV "/dev/tlv320aic31"

/* The board has the codec: its driver refuses to load where the chip does
 * not answer on I2C, so its device is there only then. */
int hi_tlv_present(void);

/* The codec reset (its driver's reset routes IN1L and IN2L to the left
 * ADC at 0 dB), I2S, an I2S slave of AI (which drives the clocks), its
 * ADC and DAC at `rate` (8000, 16000 or 48000): 0, or -1 (logged with
 * `who` in front). */
int hi_tlv_setup(unsigned rate, const char *who);

#endif /* HI_TLV320AIC31_H */
