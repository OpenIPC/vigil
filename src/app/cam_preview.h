/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cam_preview.h — Channels -> Preview: a device a search found, shown in
 * a popup before it is added, by a thread of this file's.
 *
 * The device's own JPEG snapshot, fetched again as soon as the last has
 * been shown (at most one each PREVIEW_EVERY_MS) and made small for the
 * popup (jpeg_dec.h), with the user and password the page would add it
 * with: NETIP's OPSNAP for a NETIP device, else ONVIF's GetSnapshotUri
 * (a Dahua answers it too), else Dahua's /cgi-bin/snapshot.cgi
 * (snap_cam.h). The first way that gives a picture is kept. A refused
 * password ends it at once (one refusal, not one a second).
 *
 * Why not the sub-stream through a decoder: a decoder and its window are
 * the live view's (channels_lend takes one from a camera on screen), the
 * picture would need a hole through the menu page and the popup, and the
 * stream's first picture waits for a keyframe (seconds on cameras with a
 * long GOP) and a decoder being made; a snapshot needs none of it, shows
 * on every platform (the generic one has no decoder), and costs the
 * camera a JPEG it makes anyway.
 *
 * One preview at a time; every call returns at once.
 */
#ifndef CAM_PREVIEW_H
#define CAM_PREVIEW_H

#include <stddef.h>
#include <stdint.h>

#include "ui_model.h"

#define PREVIEW_EVERY_MS 500
#define PREVIEW_CAMERA_MS 4000          /* one picture's time limit */

int  cam_preview_start(const char *key, const char *user, const char *pass, int max_w, int max_h, char *err,
                       size_t cap);
int  cam_preview_get(ui_preview_t *st, unsigned have, uint32_t *px, size_t cap);
void cam_preview_stop(void);
/* The preview running's number (each start its own; 0: none), and a stop
 * of that one only (cam_tools.c's, as link_ping's). */
unsigned cam_preview_seq(void);
void cam_preview_stop_seq(unsigned seq);

/* max_w and max_h 0: no pixels, the device's JPEG kept as it came, for a
 * browser (the API's preview); cam_preview_jpeg copies the newest out (to
 * free), 0, or -1 when there is none yet. */
int  cam_preview_jpeg(unsigned char **out, size_t *len, unsigned *gen);

/* The screen's JPEG decoder (jpeg_dec_xrgb), set by its front end. */
void cam_preview_set_decoder(int (*dec)(const unsigned char *, size_t, int, int, uint32_t **, int *, int *));

#endif /* CAM_PREVIEW_H */
