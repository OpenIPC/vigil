/* SPDX-License-Identifier: GPL-3.0-or-later */
/* tile_motion.h — the activity grid's motion (det_box.h's det_motion_map,
 * the Heatmap) where the recorder has no detection engine to measure it
 * (hal_det_caps()->kinds 0): each decoded tile's picture read back
 * (hal_display_still) about once a second and measured on the CPU
 * (mgate.h, the same measure Novatek's detection falls back to), its map
 * of moved blocks given to the grid. Only what is decoded: on a recorder
 * that decodes only the tiles on screen, a camera off the screen has no
 * motion here, and with the local display off none has. Platforms that
 * cannot read their video back (hal_caps()->video_grab 0) run nothing. */
#ifndef TILE_MOTION_H
#define TILE_MOTION_H

int  tile_motion_start(void);           /* 0, or -1 (not started: said why) */
void tile_motion_stop(void);

#endif /* TILE_MOTION_H */
