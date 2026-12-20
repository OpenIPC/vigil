/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_detect_none.c — hal_detect.h on a platform without a neural-network
 * engine: it detects nothing, and Recorder events says so. */
#include <stdio.h>
#include <string.h>

#include "hal_detect.h"

void hal_det_caps(hal_det_caps_t *out)
{
    if (out) memset(out, 0, sizeof *out);
}

int hal_det_open(int ch, vg_codec_t codec, const vg_stream_info_t *si)
{
    (void)ch, (void)codec, (void)si;
    return -1;
}

int hal_det_send(int ch, const vg_au_t *au)
{
    (void)ch, (void)au;
    return -1;
}

void hal_det_reset(int ch) { (void)ch; }
void hal_det_close(int ch) { (void)ch; }

int hal_det_look(int ch, unsigned kinds, int min_score, int motion, hal_det_result_t *out)
{
    (void)ch, (void)kinds, (void)min_score, (void)motion;
    if (out) memset(out, 0, sizeof *out);
    return -1;
}

void hal_det_plate_frame(int ch, unsigned w, unsigned h) { (void)ch, (void)w, (void)h; }

int hal_det_plate(int ch, vg_codec_t codec, const vg_stream_info_t *si, const vg_au_t *key, long long at_ms,
                  hal_det_result_t *out)
{
    (void)ch, (void)codec, (void)si, (void)key, (void)at_ms;
    if (out) memset(out, 0, sizeof *out);
    return -1;
}

void hal_det_plate_close(void) {}

void hal_det_stats(hal_det_stats_t *out)
{
    if (out) memset(out, 0, sizeof *out);
}

int hal_det_still(int ch, int obj, int which, hal_pic_t *pic, int box[4])
{
    (void)ch, (void)obj, (void)which, (void)pic, (void)box;
    return -1;
}

int hal_det_face_embed(int ch, int obj, float out[HAL_FACE_EMB], char *why, size_t cap)
{
    (void)ch, (void)obj, (void)out;
    snprintf(why, cap, "no face embedding model");
    return -1;
}

int hal_det_face_embed_pic(const uint32_t *xrgb, int w, int h, float out[HAL_FACE_EMB], char *why, size_t cap)
{
    (void)xrgb, (void)w, (void)h, (void)out;
    snprintf(why, cap, "no face embedding model");
    return -1;
}
