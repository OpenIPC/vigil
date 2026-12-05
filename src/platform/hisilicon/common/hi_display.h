/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi_display.h — per-SoC MPP display bring-up shared by fbtest and the
 * HiSilicon platforms: SYS/VB init, VO device + video layer, HDMI, and the
 * hifb pixel format.
 *
 * Everything that differs between the supported SoCs lives behind this
 * interface (hi_display.c), selected at build time by the platform's CMake
 * file (-DVG_HI3520DV200 / -DVG_HI3536DV100 / -DVG_HI3521A / -DVG_HI3521DV100 / -DVG_HI3536CV100).
 */
#ifndef HI_DISPLAY_H
#define HI_DISPLAY_H

#include "hi_type.h"
#include "hi_comm_vb.h"
#include "hi_comm_vo.h"
#include "hi_comm_hdmi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HI_DISPLAY_VO_DEV    0      /* DHD0 */
#define HI_DISPLAY_VO_LAYER  0      /* VHD0, sits under the hifb layer */
/* hi3520dv200: the pictures VO composes the video layer into (its
 * HI_MPI_VO_SetDispBufLen; the driver's default is 4). */
#define HI_DISPLAY_VO_BUFS   3

/* hifb bits per pixel these SoCs are driven at: 32, ARGB8888. Both
 * power the layer up in ARGB1555 (hi3520dv200's as read on the lab NVR:
 * A 15/1 R 10/5 G 5/5 B 0/5, which the vendor's sample_hifb uses too), a
 * format LVGL does not draw; RGB565 written into it reads as other
 * colours, and the tiles' magenta as a purple no colour key matches. */
#define HI_DISPLAY_FB_BPP  32

/* SYS/VB init, then VO device `intf`/`sync`, the w x h video layer, and
 * HDMI when intf is VO_INTF_HDMI. Returns 0 on success, -1 if SYS or the
 * VO device fails (video-layer and HDMI failures are logged only). */
int hi_display_start(VB_CONF_S *vb, VO_INTF_TYPE_E intf, VO_INTF_SYNC_E sync,
                     unsigned w, unsigned h);

/* Reverse of hi_display_start. */
void hi_display_stop(void);

/* hi_display_start in its steps, for a platform that picks the output
 * mode from the monitor (hi_display_hdmi_sink) and changes it while
 * running:
 *   hi_display_sys_start   SYS/VB (0, or -1)
 *   hi_display_hdmi_open   the HDMI transmitter opened, its sink readable
 *   hi_display_vo_start    VO device at `sync`, the w x h video layer
 *                          (0, or -1 when the device will not start)
 *   hi_display_hdmi_start  HDMI out at `fmt`, with I2S sound at 48 kHz
 *                          when `audio` (started again if it runs)
 *   hi_display_vo_stop     the video layer and the device off; the
 *                          channels' attributes go with the layer */
int  hi_display_sys_start(VB_CONF_S *vb);
void hi_display_hdmi_open(void);
int  hi_display_vo_start(VO_INTF_TYPE_E intf, VO_INTF_SYNC_E sync, unsigned w, unsigned h);
void hi_display_vo_stop(void);
void hi_display_hdmi_start(HI_HDMI_VIDEO_FMT_E fmt, int audio);
void hi_display_hdmi_stop(void);
/* The sink as the transmitter read it: 0, or -1 (no transmitter open, or
 * the call failed). bConnected and bIsRealEDID say what the rest is worth. */
int  hi_display_hdmi_sink(HI_HDMI_SINK_CAPABILITY_S *cap);

/* The UI layer (hifb /dev/fb0) on an ow x oh output, the screen drawn
 * into its x,y w x h (the margins' inner rectangle), scaled: kept, and in
 * force once the UI's layer is open (hal_ui_create). 0, or -1 when hifb
 * refuses the output's size (the screen then shows at its own size, top
 * left). The main thread. */
int hi_ui_place(unsigned ow, unsigned oh, int x, int y, unsigned w, unsigned h);

/* Put the framebuffer behind `fd` into this SoC's pixel format
 * (HI_DISPLAY_FB_BPP, ARGB8888) at w x h. Returns 0 on success. */
int hi_display_fb_set_mode(int fd, unsigned w, unsigned h);

#ifdef __cplusplus
}
#endif

#endif /* HI_DISPLAY_H */
