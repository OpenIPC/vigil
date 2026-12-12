/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nvt_hal.h — what the Novatek HAL's parts share. */
#ifndef NVT_HAL_H
#define NVT_HAL_H

/* The display planes' size (hal_init): the UI plane's and the tiles'. */
unsigned nvt_plane_w(void);
unsigned nvt_plane_h(void);
/* UI point x,y on the screen: where the margins put the UI plane (the
 * hardware cursor's place, which the display does not scale). */
void nvt_ui_point(int x, int y, int *sx, int *sy);
/* The hardware cursor placed again after the margins moved the UI plane
 * (hal_ui_nvtfb.c; nothing when there is none). */
void nvt_cursor_remap(void);
/* Old windows of moved tiles painted black when due (from the UI's flushes). */
void nvt_stale_sweep(void);

#endif /* NVT_HAL_H */
