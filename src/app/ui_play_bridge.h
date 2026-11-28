/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_play_bridge.h — PLAYBACK's source on the core (ui_play_bridge.c). */
#ifndef UI_PLAY_BRIDGE_H
#define UI_PLAY_BRIDGE_H

#include <stdint.h>

#include "rec_pool.h"
#include "ui_play.h"

const ui_play_src_t *ui_play_bridge(void);

/* The tests: play from `pool` (NULL: the store's) on the clock `now_us`
 * (NULL: the monotonic one). */
void ui_play_bridge_test(rec_pool_t *(*pool)(void), uint64_t (*now_us)(void *));

#endif /* UI_PLAY_BRIDGE_H */
