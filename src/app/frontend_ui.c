/* SPDX-License-Identifier: GPL-3.0-or-later */
/* frontend_ui.c — the LVGL UI on platforms with a display. All LVGL calls
 * happen on this (the main) thread: channel threads reach the UI only
 * through channels_status() snapshots and the events ring (ui_bridge.c);
 * a new configuration, from the API or from the UI's own settings pages,
 * is applied here too, between frames (tick). */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <time.h>
#include <unistd.h>

#include "lvgl.h"

#include "cam_preview.h"
#include "frontend.h"
#include "jpeg_dec.h"
#include "hal_ui.h"
#include "health.h"
#include "input_evdev.h"
#include "kvm_app.h"
#include "log.h"
#include "snapshot.h"
#include "ui_app.h"
#include "ui_ai_bridge.h"
#include "rec_thumb.h"
#include "ui_bridge.h"

/* The AI page's picture of a camera: the camera's own JPEG (else the
 * decoder's), or the decoder's (on the page's picture worker; seconds at
 * most). */
static int ai_jpeg(int ch, int nvr, unsigned char **jpeg, size_t *len)
{
    char used[32], err[160];
    int status;
    return snapshot_take(ch, nvr ? SNAPSHOT_NVR : SNAPSHOT_AUTO, jpeg, len, used, sizeof used, &status, err,
                         sizeof err);
}

static uint32_t tick_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

int frontend_zero_feed(unsigned w, unsigned h, unsigned fps, int (*watched)(void), char *why, size_t cap)
{
    if (frontend_display_off()) {
        snprintf(why, cap, "no local display (Operation > Mode)");
        return -1;
    }
    return kvm_feed_start(w, h, fps, watched, why, cap);
}

void frontend_zero_feed_stop(void) { kvm_feed_stop(); }

int frontend_run(int run_secs, volatile sig_atomic_t *stop, void (*tick)(void))
{
    static ui_model_t model;
    /* the Mode's "no local display": no UI plane to draw on */
    if (frontend_display_off()) return frontend_run_quiet(run_secs, stop, tick);
    lv_init();
    lv_tick_set_cb(tick_ms);
    lv_display_t *disp = hal_ui_create(SCREEN_W, SCREEN_H);
    if (!disp || ui_bridge_init(&model) < 0) {
        vg_log("no UI layer");
        lv_deinit();
        return -1;
    }
    model.snapshot = snapshot_request;
    model.snapshot_result = snapshot_result;
    model.status = ui_status_get;
    ui_status_start();
    cam_preview_set_decoder(jpeg_dec_xrgb);     /* Preview's pixels for the screen's popup */
    ui_ai_set_jpeg(ai_jpeg);
    ui_ai_set_thumb(rec_thumb_get);    /* the Day summary's pictures of recordings */
    ui_ai_set_frame(rec_thumb_frame);  /* Lost things' pictures to find a moment in */
    ui_app_create(&model);
    static const input_hooks_t hooks = { ui_app_back, ui_app_key, ui_app_keyboards, ui_app_wheel, ui_app_key_up };
    ui_app_set_pointer(input_evdev_create(disp, &hooks, 1));
    ui_app_set_keypad(input_evdev_keypad());
    kvm_attach(disp);                   /* the zero channel's picture and input (web.c) */

    time_t t0 = time(NULL);
    /* The watchdog's (health.h): the screen and everything run on it. */
    int hb = health_add("main loop", HEALTH_MAIN_MS);
    while (!*stop) {
        health_beat(hb);
        tick();
        /* Asleep until LVGL's next timer is due (its next frame at the
         * latest), not longer: a frame late is a pointer late. */
        uint32_t ms = lv_timer_handler();
        usleep((ms > LV_DEF_REFR_PERIOD ? LV_DEF_REFR_PERIOD : ms) * 1000u);
        if (run_secs > 0 && time(NULL) - t0 >= run_secs) break;
    }
    health_del(hb);
    /* The last picture is drawn now: under a firmware upgrade it stays on
     * the screen after vigild has gone (hal_keep_screen). */
    ui_app_refresh();
    lv_refr_now(NULL);
    ui_app_flush();                     /* a layout chosen just before the stop */
    kvm_detach();
    ui_status_stop();
    ui_ai_stop();                       /* its pictures' worker, before LVGL goes */
    input_evdev_delete();
    lv_deinit();
    return 0;
}
