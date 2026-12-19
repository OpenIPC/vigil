/* SPDX-License-Identifier: GPL-3.0-or-later */
/* tile_motion.c — the Heatmap's motion from the tiles' pictures (tile_motion.h). */
#define _GNU_SOURCE
#include "tile_motion.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "channel.h"
#include "det_box.h"
#include "hal.h"
#include "hal_detect.h"
#include "hal_display.h"
#include "log.h"
#include "mgate.h"
#include "vg_thread.h"

/* A round of every decoded channel at most this often; a picture waited
 * for at most PIC_MS (a platform that hands out the next one, SigmaStar's,
 * waits for it), so a round of many channels takes longer and the next
 * one follows it. A second a camera is the grid's own resolution. */
#define ROUND_MS 1000
#define PIC_MS   80
/* Every other pixel each way into the 80x48 cells: a tile of a 4x4 split
 * at 1080p (480x270) still gives each cell 18 of its 34 pixels. */
#define STEP     2

static pthread_t       g_thr;
static int             g_up;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cond = PTHREAD_COND_INITIALIZER;
static int             g_stop;
static struct {
    mgate_t *g;                                 /* made when first measured */
    unsigned w, h;                              /* the picture it learnt */
} g_gate[CHANNEL_MAX];

static void forget(int ch)
{
    free(g_gate[ch].g);
    g_gate[ch].g = NULL;
}

static void measure(int ch)
{
    hal_pic_t pic;
    if (hal_display_still(ch, &pic, PIC_MS) < 0) return;
    /* another size: another layout or a zoom, another view of the scene,
     * learnt afresh rather than seen as motion */
    if (g_gate[ch].g && (g_gate[ch].w != pic.w || g_gate[ch].h != pic.h)) forget(ch);
    if (!g_gate[ch].g && (g_gate[ch].g = malloc(sizeof *g_gate[ch].g))) {
        mgate_init(g_gate[ch].g, NULL);
        g_gate[ch].w = pic.w;
        g_gate[ch].h = pic.h;
    }
    if (g_gate[ch].g) {
        mgate_picture(g_gate[ch].g, pic.y, (int)pic.w, (int)pic.h, (int)pic.ys, STEP);
        uint32_t map[32];
        int rows = 0, cols = 0;
        if (mgate_map(g_gate[ch].g, 4, 4, MGATE_MAP_DELTA, map, 32, &rows, &cols) == 0)
            det_motion_map(ch, map, rows, cols, time(NULL));
    }
    free(pic.y);
}

static void *run(void *arg)
{
    (void)arg;
    vg_thread_name("tile-motion");
    for (;;) {
        struct timespec t0;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        /* an engine that came (detection usable after all) measures it */
        hal_det_caps_t dc;
        hal_det_caps(&dc);
        for (int ch = 0; ch < CHANNEL_MAX; ++ch) {
            pthread_mutex_lock(&g_lock);
            int stop = g_stop;
            pthread_mutex_unlock(&g_lock);
            if (stop) goto out;
            channel_status_t st;
            channels_status(ch, &st);
            if (st.decoding && !dc.kinds) measure(ch);
            else if (g_gate[ch].g) forget(ch);  /* a picture to come may be another camera's */
        }
        struct timespec until = t0;
        until.tv_sec += ROUND_MS / 1000;
        until.tv_nsec += (ROUND_MS % 1000) * 1000000L;
        if (until.tv_nsec >= 1000000000L) until.tv_nsec -= 1000000000L, ++until.tv_sec;
        pthread_mutex_lock(&g_lock);
        while (!g_stop && pthread_cond_timedwait(&g_cond, &g_lock, &until) == 0) {}
        int stop = g_stop;
        pthread_mutex_unlock(&g_lock);
        if (stop) break;
    }
out:
    for (int ch = 0; ch < CHANNEL_MAX; ++ch) forget(ch);
    return NULL;
}

int tile_motion_start(void)
{
    /* a platform with an engine's code (Novatek) runs it too: its looks
     * measure motion while the engine is usable, the tiles otherwise
     * (each round asks) */
    if (!hal_caps()->video_grab || !hal_caps()->decoder) return 0;
    g_stop = 0;
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&g_cond, &ca);
    pthread_condattr_destroy(&ca);
    if (pthread_create(&g_thr, NULL, run, NULL) != 0) {
        vg_log("heatmap: cannot start the tiles' motion measure; no motion in the activity grid");
        return -1;
    }
    g_up = 1;
    vg_log("heatmap: where no detection engine measures it, the motion is measured on the tiles' pictures on the CPU");
    return 0;
}

void tile_motion_stop(void)
{
    if (!g_up) return;
    pthread_mutex_lock(&g_lock);
    g_stop = 1;
    pthread_cond_signal(&g_cond);
    pthread_mutex_unlock(&g_lock);
    pthread_join(g_thr, NULL);
    g_up = 0;
}
