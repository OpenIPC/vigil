/* SPDX-License-Identifier: GPL-3.0-or-later */
/* kms.h — DRM/KMS output shared by the platforms that compose their video
 * into one NV12 "mosaic" (rockchip, intel): one CRTC, the mosaic on a video
 * plane (double-buffered) and an ARGB8888 plane above it for the UI, with
 * per-pixel alpha. SoC-neutral: libdrm only.
 *
 * Bring-up order: kms_open (device, connector, mode, UI buffers), then the
 * two mosaic buffers (kms_mosaic_dumb, or kms_mosaic_import of the
 * platform's own), then kms_start (CRTC, planes for the mosaics' format and
 * modifier, modeset). */
#ifndef KMS_H
#define KMS_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int      fd;            /* dmabuf fd (for a 2D engine), or -1 */
    uint8_t *map;           /* CPU mapping (dumb buffers), or NULL */
    uint32_t pitch;         /* bytes per line (Y plane for NV12) */
    uint32_t width, height;
} kms_buf_t;

/* The first card (/dev/dri/card*, or $VIGIL_DRM_CARD) with a connected
 * HDMI/DP connector, at w x h @ 60 when the monitor offers it, else its
 * preferred mode (the planes scale); with no monitor anywhere, a card's
 * writeback connector alone (headless: the composed output is still made
 * and can be captured). `tag` prefixes the log lines ("rockchip"). */
int  kms_open(unsigned w, unsigned h, const char *tag);
int  kms_fd(void);

/* The mosaics: two w x h NV12 dumb buffers, mapped, with dmabuf fds ... */
int  kms_mosaic_dumb(void);
/* ... or buffer `i` (0, 1) from a dmabuf of the platform's: NV12, Y at
 * offsets[0] / pitches[0] and UV at offsets[1] / pitches[1] of one object,
 * in `modifier`'s layout. The fd stays the caller's. */
int  kms_mosaic_import(int i, int fd, const uint32_t offsets[2], const uint32_t pitches[2],
                       uint64_t modifier);
/* A dumb mosaic's buffer (NULL for an imported one). */
kms_buf_t *kms_mosaic_buf(int i);

/* Pick the CRTC and planes, modeset with mosaic 0 and UI buffer 0 shown. */
int  kms_start(void);
void kms_close(void);

/* The mosaic not on screen: compose into it, then kms_flip. */
int  kms_back(void);
/* Show the back mosaic (blocks until the next vblank). 0 or -1. */
int  kms_flip(void);

/* The UI plane's two ARGB8888 buffers (draw into the one not on screen,
 * then show it), and putting buffer i on screen (blocks to vblank). */
kms_buf_t *kms_ui_buf(int i);
int  kms_ui_show(int i);

/* Capture the output of the next flip through the writeback connector into
 * `path` (raw ARGB8888 at the output's size). kms_can_shot: 1 when the
 * display has a writeback connector. */
void kms_request_shot(const char *path);
int  kms_can_shot(void);

int  kms_connected(void);           /* 1 = a monitor, 0 = headless */
/* The monitor's connector as the kernel names it ("HDMI-A-1", "DP-2"):
 * which output's sound card plays (alsa_out.h). -1 (empty) headless. */
int  kms_connector_name(char *buf, size_t cap);

/* The pointer on the CRTC's cursor plane (hal_ui.h's hal_ui_cursor_*):
 * only once the platform has enabled it (kms_cursor_enable before
 * kms_start), and only where the CRTC has a cursor plane. The arrow is
 * w x h ARGB8888 in UI pixels, alpha 0 or 255, hot spot top left; x, y in
 * UI coordinates. move and show never wait for the display: a thread of
 * the cursor's applies the newest state. */
void kms_cursor_enable(int on);
int  kms_cursor_create(const uint32_t *argb, int w, int h);
void kms_cursor_move(int x, int y);
void kms_cursor_show(int on);
void kms_cursor_delete(void);

#endif /* KMS_H */
