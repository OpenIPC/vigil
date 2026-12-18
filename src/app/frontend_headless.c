/* SPDX-License-Identifier: GPL-3.0-or-later */
/* frontend_headless.c — no display: log each channel's status every 10 s
 * and the events as they happen. */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <time.h>
#include <unistd.h>

#include "channel.h"
#include "events.h"
#include "frontend.h"
#include "health.h"
#include "log.h"
#include "ui_bridge.h"

#define STATUS_SECS 10

int frontend_zero_feed(unsigned w, unsigned h, unsigned fps, int (*watched)(void), char *why, size_t cap)
{
    (void)w, (void)h, (void)fps, (void)watched;
    snprintf(why, cap, "no screen (vigild runs without its UI)");
    return -1;
}

void frontend_zero_feed_stop(void) {}

int frontend_run(int run_secs, volatile sig_atomic_t *stop, void (*tick)(void))
{
    time_t t0 = time(NULL), last = t0;
    uint64_t cursor = events_head();
    ui_status_start();                  /* Operation -> Status's samples, for the API (status_json.c) */
    int hb = health_add("main loop", HEALTH_MAIN_MS);
    while (!*stop) {
        health_beat(hb);
        usleep(200 * 1000);
        tick();
        event_t ev;
        while (events_next(&cursor, &ev)) (void)0;     /* already logged where they happen */
        time_t now = time(NULL);
        if (now - last >= STATUS_SECS) {
            last = now;
            for (int i = 0; i < channels_count(); ++i) {
                channel_status_t st;
                channels_status(i, &st);
                if (!st.configured) continue;
                vg_log("CAM%d %s: %s %s %ux%u %u fps, REC %s %llu KiB", i + 1, st.host,
                       st.live ? "live" : st.state, vg_codec_name(st.codec), st.width, st.height,
                       st.fps, st.recording ? "on" : "off", (unsigned long long)(st.rec_bytes >> 10));
            }
        }
        if (run_secs > 0 && now - t0 >= run_secs) break;
    }
    health_del(hb);
    ui_status_stop();
    return 0;
}
