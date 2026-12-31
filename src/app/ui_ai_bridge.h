/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_ai_bridge.h — the AI page's part of the UI's model (ui_ai_bridge.c). */
#ifndef UI_AI_BRIDGE_H
#define UI_AI_BRIDGE_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "ui_model.h"

const ui_ai_t *ui_ai_model(void);

/* Where a camera's picture now comes from: channel `ch` (0-based) as a
 * JPEG (*jpeg malloc'd); `nvr` 0 the camera's own when it has one, 1 the
 * decoder's (a camera's JPEG the page cannot decode: TJpgDec takes 4:4:4,
 * 4:2:2 and 4:2:0 only). 0, or -1. Called on the pictures' worker. The
 * app's is snapshot.h's. */
typedef int (*ui_ai_jpeg_fn)(int ch, int nvr, unsigned char **jpeg, size_t *len);
void ui_ai_set_jpeg(ui_ai_jpeg_fn fn);

/* A recording's picture around a box, for the "rec:" keys (the app's is
 * rec_thumb.h's rec_thumb_get): as it (-2: not now, asked again a few
 * times). Called on the pictures' worker. */
typedef int (*ui_ai_thumb_fn)(int cam1, time_t t, const uint8_t *box, unsigned char **jpeg, size_t *len, char *err,
                              size_t cap);
void ui_ai_set_thumb(ui_ai_thumb_fn fn);

/* A recording's whole picture (Lost things' frame_ask; the app's is
 * rec_thumb.h's rec_thumb_frame): as it. Called on a thread of its own. */
typedef int (*ui_ai_frame_fn)(int cam1, time_t t, int within_s, unsigned max_w, unsigned max_h, unsigned char **jpeg,
                              size_t *len, unsigned *w, unsigned *h, char *err, size_t cap);
void ui_ai_set_frame(ui_ai_frame_fn fn);

/* The pictures' owners (ui_ai_t.picture's cache): the AI page's,
 * PLAYBACK's (ui_play_src_t.picture), which opens on top of it, the
 * Channels page's reorder window (ui_model_t.chan_picture) and the live
 * view's AI events (ui_ai_t.feed_picture). */
enum { UI_AI_PICS_PAGE = 0, UI_AI_PICS_PLAY = 1, UI_AI_PICS_CHANS = 2, UI_AI_PICS_FEED = 3 };
int  ui_ai_picture(int owner, const char *key, int max_w, int max_h, ui_pic_t *out);
void ui_ai_pictures_drop(int owner);
/* All of the owner's but `keys` forgotten. */
void ui_ai_pictures_keep(int owner, const char *const *keys, int n);

/* A detection a camera reported (ui_ai_t.detections). The UI's thread. */
void ui_ai_detection(void);

/* End the pictures' worker and forget the pictures. */
void ui_ai_stop(void);

#endif /* UI_AI_BRIDGE_H */
