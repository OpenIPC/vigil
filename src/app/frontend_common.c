/* SPDX-License-Identifier: GPL-3.0-or-later */
/* frontend_common.c — the tiles the channels start in: the live view's
 * first layout (2x2, page 1), from the geometry the UI uses (ui_layout.c),
 * so the video and the UI's holes agree; and the loop without a screen. */
#define _DEFAULT_SOURCE
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "channel.h"
#include "events.h"
#include "frontend.h"
#include "health.h"
#include "log.h"
#include "ui_bridge.h"
#include "ui_layout.h"

#define STATUS_SECS 10

static int g_no_display;

void frontend_no_display(void) { g_no_display = 1; }
int  frontend_display_off(void) { return g_no_display; }

int frontend_run_quiet(int run_secs, volatile sig_atomic_t *stop, void (*tick)(void))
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

void frontend_tiles(vg_rect_t *tiles, int n)
{
    ui_cell_t cells[4];
    int k = ui_layout_cells(SCREEN_W, SCREEN_H, 4, 0, n, cells);
    memset(tiles, 0, sizeof *tiles * (size_t)n);    /* past the first page: not shown */
    for (int i = 0; i < k; ++i)
        if (cells[i].ch >= 0) tiles[cells[i].ch] = (vg_rect_t){ cells[i].x, cells[i].y, cells[i].w, cells[i].h };
}
