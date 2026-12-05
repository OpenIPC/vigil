/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nvt_hal.h — what the Novatek HAL's parts share. */
#ifndef NVT_HAL_H
#define NVT_HAL_H

/* The display planes' size (hal_init): the UI plane's and the tiles'. */
unsigned nvt_plane_w(void);
unsigned nvt_plane_h(void);

#endif /* NVT_HAL_H */
