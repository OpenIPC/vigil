/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vde_out.h — the Ingenic A1's display (the ingenic-vde DRM driver): one
 * CRTC whose video layer has 28 NV12 windows read in place from the
 * decoder's or the scaler's memory, the UI's ARGB plane over it and a
 * cursor plane on top. No plane scales, so the video comes at the output's
 * size and the UI buffers are the output's.
 *
 * Every change goes on screen in one atomic commit, vde_commit, from one
 * thread (the presenter, hal_a1.c); the UI's and the cursor's newest state
 * ride along with the windows'. */
#ifndef VDE_OUT_H
#define VDE_OUT_H

#include <stddef.h>
#include <stdint.h>

#include "a1media.h"
#include "vg_types.h"

#define VDE_WINDOWS 28

typedef struct {
    struct a1_frame *f;             /* NULL: the window is off */
    vg_rect_t src;                  /* its part shown, frame pixels (x a multiple of 8, the rest even) */
    int       x, y;                 /* where, output pixels, even */
} vde_win_t;

typedef struct {
    uint8_t *map;
    uint32_t pitch, w, h;
} vde_buf_t;

/* The display at `out` (all zero: the monitor's own mode), with the UI
 * plane transparent and no window. 0 or -1. */
int  vde_open(const vg_mode_t *out);
void vde_close(void);

/* The output's size; the value returned changes whenever it does. */
unsigned vde_size(unsigned *w, unsigned *h);
int  vde_modes(vg_mode_t *out, int max);
void vde_mode(vg_mode_t *cur);
int  vde_preferred(vg_mode_t *m);
/* Another mode: the windows go off and the UI's buffers are new and
 * transparent. The UI's thread. 0, or -1 with the output as it was. */
int  vde_set_mode(const vg_mode_t *m);
/* The monitor's connector as the kernel names it, "" without one. */
void vde_connector(char *buf, size_t cap);

/* Called (from any thread) when there is something to commit. */
void vde_on_change(void (*cb)(void));

/* Show `win` (VDE_WINDOWS of them) and whatever the UI and the cursor have
 * new, at one vertical blank, and wait for it. The frames' references are
 * taken over whatever is returned. `gen` is vde_size's the windows were
 * placed for. 0 done, 1 the mode has changed since (place them again), -1
 * refused (the screen stays as it was). */
int  vde_commit(vde_win_t win[VDE_WINDOWS], unsigned gen);

/* The UI's thread: the buffer not on screen, once the last one posted is
 * on it (NULL: the display does not take it), and showing it. */
vde_buf_t *vde_ui_back(int *index);
void vde_ui_post(int index);

/* The pointer: w x h ARGB8888, x and y in output pixels. */
int  vde_cursor_create(const uint32_t *argb, int w, int h);
void vde_cursor_set(int x, int y, int show);
void vde_cursor_delete(void);

#endif /* VDE_OUT_H */
