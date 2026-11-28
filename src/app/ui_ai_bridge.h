/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_ai_bridge.h — the AI page's part of the UI's model (ui_ai_bridge.c). */
#ifndef UI_AI_BRIDGE_H
#define UI_AI_BRIDGE_H

#include <stddef.h>

#include "ui_model.h"

const ui_ai_t *ui_ai_model(void);

/* Where a camera's picture now comes from: channel `ch` (0-based) as a
 * JPEG (*jpeg malloc'd); `nvr` 0 the camera's own when it has one, 1 the
 * decoder's (a camera's JPEG the page cannot decode: TJpgDec takes 4:4:4,
 * 4:2:2 and 4:2:0 only). 0, or -1. Called on the pictures' worker. The
 * app's is snapshot.h's. */
typedef int (*ui_ai_jpeg_fn)(int ch, int nvr, unsigned char **jpeg, size_t *len);
void ui_ai_set_jpeg(ui_ai_jpeg_fn fn);

/* End the pictures' worker and forget the pictures. */
void ui_ai_stop(void);

#endif /* UI_AI_BRIDGE_H */
