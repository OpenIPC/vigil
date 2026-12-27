/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_camset_int.h — between IPC Settings (ui_camset.c) and its All
 * channels window (ui_camset_all.c). */
#ifndef UI_CAMSET_INT_H
#define UI_CAMSET_INT_H

#include "ui_settings.h"

#define UI_FPS_USUAL 25                 /* a stream that says no frame rate */

/* A value's word, translated; "-" for none of them. */
const char *ui_camset_dn_word(int v);
const char *ui_camset_codec_word(int v);
const char *ui_camset_quality_word(int v);
const char *ui_camset_x_word(int id, int v);    /* of choice UI_CSX_* */
const char *ui_camset_x_label(int id);          /* its name, in English */

/* A write that came to nothing (`got->error`): not one with nothing to change. */
int ui_camset_failed(const ui_cs_t *got);

/* Every camera of `chans`' (0-based) Encode, or its Light, in a table over
 * the page; `closed`: it is gone, `wrote` when it wrote to any. */
void ui_camset_all_open(int light, const int *chans, int n, void (*closed)(int wrote));

#endif /* UI_CAMSET_INT_H */
