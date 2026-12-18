/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nvt_decmem — what a Novatek decoder takes of the HDAL pools, by size
 * and codec: the figures src/platform/novatek keeps per SoC for the
 * recorder's Mode (hal_mode.h, hal_mem_budget; docs/platforms/novatek.md,
 * "Video memory").
 *
 *   nvt_decmem h265:3840x2160:2 [h264:704x576:1 ...]
 *
 * Each argument is one decoder, opened as vigild opens a channel's
 * (hal_novatek.c dec_make: videodec -> videoproc -> videoout, the same
 * path config, its window hidden),
 * on decoder paths from 48 up so that they are not a channel's. The pools
 * are those the first vigild of the boot laid out (an HDAL process lays
 * them out only once a boot); stop vigild first: two processes do not
 * share HDAL here. With every decoder started, the pools' layouts are
 * printed from /proc/videograph/ms; run it with one argument and with
 * none to see what a decoder of that size adds.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "hdal.h"

#define FIRST 48
#define MAX   16

static void layouts(void)
{
    static const char *const pools[] = { "disp_dec_out_ddr0", "disp_dec_out_ratio_ddr0", "disp0_in_ddr0",
                                         "user_blk_ddr0", "common_ddr0" };
    char path[128], line[256];
    for (size_t i = 0; i < sizeof pools / sizeof pools[0]; ++i) {
        snprintf(path, sizeof path, "/proc/videograph/ms/fixed/%s", pools[i]);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        int on = 0;
        printf("%s:\n", pools[i]);
        while (fgets(line, sizeof line, f)) {
            if (strstr(line, "Current layout")) on = 1;
            else if (strstr(line, "All buf in")) on = 0;
            if (on) fputs(line, stdout);
        }
        fclose(f);
    }
    /* the bitstream's: a slot per decoder in the variable-length pool */
    FILE *f = fopen("/proc/videograph/ms/varlen/disp_dec_in_ddr0", "r");
    if (f) {
        int on = 0;
        printf("disp_dec_in_ddr0:\n");
        while (fgets(line, sizeof line, f)) {
            if (strstr(line, "Current layout")) on = 1;
            if (on && strstr(line, "0x7")) fputs(line, stdout);
        }
        fclose(f);
    }
    f = fopen("/proc/videograph/ms/pool_max_used_sz", "r");
    if (f) {
        while (fgets(line, sizeof line, f)) fputs(line, stdout);
        fclose(f);
    }
}

int main(int argc, char **argv)
{
    HD_PATH_ID dec[MAX], proc[MAX], out[MAX];
    int n = 0;
    if (hd_common_init(1) != HD_OK || hd_videodec_init() != HD_OK || hd_videoproc_init() != HD_OK ||
        hd_videoout_init() != HD_OK) {
        fprintf(stderr, "HDAL init failed (is vigild running?)\n");
        return 1;
    }
    for (int a = 1; a < argc && n < MAX; ++a) {
        char codec[8];
        unsigned w, h, refs = 1;
        if (sscanf(argv[a], "%7[^:]:%ux%u:%u", codec, &w, &h, &refs) < 3) {
            fprintf(stderr, "%s: codec:WxH[:refs]\n", argv[a]);
            continue;
        }
        int ch = FIRST + n;
        if (hd_videodec_open(HD_VIDEODEC_IN(0, ch), HD_VIDEODEC_OUT(0, ch), &dec[n]) != HD_OK ||
            hd_videoproc_open(HD_VIDEOPROC_IN(ch, 0), HD_VIDEOPROC_OUT(ch, 0), &proc[n]) != HD_OK ||
            hd_videoout_open(HD_VIDEOOUT_IN(0, ch), HD_VIDEOOUT_OUT(0, 0), &out[n]) != HD_OK) {
            fprintf(stderr, "%s: open failed\n", argv[a]);
            continue;
        }
        HD_VIDEODEC_PATH_CONFIG dc;
        memset(&dc, 0, sizeof dc);
        dc.max_mem.codec_type = !strcmp(codec, "h264") ? HD_CODEC_TYPE_H264 : HD_CODEC_TYPE_H265;
        dc.max_mem.dim.w = ALIGN_CEIL(w, 64);
        dc.max_mem.dim.h = ALIGN_CEIL(h, 64);
        dc.max_mem.frame_rate = 30;
        dc.max_mem.bs_counts = 8;
        dc.max_mem.max_ref_num = refs;
        dc.max_mem.max_bitrate = 16 * 1024 * 1024;
        dc.data_pool[0].mode = HD_VIDEODEC_POOL_ENABLE;
        dc.data_pool[0].counts = HD_VIDEODEC_SET_COUNT(3, 0);
        dc.data_pool[0].max_counts = HD_VIDEODEC_SET_COUNT(3, 0);
#if HD_VIDEOOUT_MAX_IN == 32
        dc.data_pool[1].mode = HD_VIDEODEC_POOL_DISABLE;
#else
        dc.data_pool[1].mode = HD_VIDEODEC_POOL_ENABLE;
        dc.data_pool[1].counts = HD_VIDEODEC_SET_COUNT(3, 0);
        dc.data_pool[1].max_counts = HD_VIDEODEC_SET_COUNT(3, 0);
#endif
        dc.data_pool[2].mode = HD_VIDEODEC_POOL_DISABLE;
        dc.data_pool[3].mode = HD_VIDEODEC_POOL_DISABLE;
        HD_VIDEODEC_IN din = { .codec_type = dc.max_mem.codec_type };
        HD_VIDEOPROC_DEV_CONFIG pc;
        memset(&pc, 0, sizeof pc);
        pc.data_pool[0].mode = HD_VIDEOPROC_POOL_ENABLE;
        pc.data_pool[0].counts = HD_VIDEOPROC_SET_COUNT(3, 0);
        pc.data_pool[1].mode = HD_VIDEOPROC_POOL_DISABLE;
        pc.data_pool[2].mode = HD_VIDEOPROC_POOL_DISABLE;
        pc.data_pool[3].mode = HD_VIDEOPROC_POOL_DISABLE;
        /* a hidden window: the line is whole (libhdal lays a line's
         * buffers out when it starts), nothing is shown */
        HD_VIDEOPROC_OUT po;
        memset(&po, 0, sizeof po);
        po.rect = (HD_URECT){ 0, 0, 480, 272 };
        po.bg.w = 1920;
        po.bg.h = 1080;
        po.pxlfmt = HD_VIDEO_PXLFMT_YUV420;
        po.dir = HD_VIDEO_DIR_NONE;
        HD_VIDEOOUT_WIN_ATTR win;
        memset(&win, 0, sizeof win);
        win.rect = (HD_URECT){ 0, 0, 16, 2 };
        win.visible = 0;
        HD_RESULT r;
        if ((r = hd_videodec_set(dec[n], HD_VIDEODEC_PARAM_PATH_CONFIG, &dc)) != HD_OK ||
            (r = hd_videodec_set(dec[n], HD_VIDEODEC_PARAM_IN, &din)) != HD_OK ||
            (r = hd_videoproc_set(proc[n], HD_VIDEOPROC_PARAM_DEV_CONFIG, &pc)) != HD_OK ||
            (r = hd_videoproc_set(proc[n], HD_VIDEOPROC_PARAM_OUT, &po)) != HD_OK ||
            (r = hd_videoout_set(out[n], HD_VIDEOOUT_PARAM_IN_WIN_ATTR, &win)) != HD_OK ||
            (r = hd_videodec_bind(HD_VIDEODEC_OUT(0, ch), HD_VIDEOPROC_IN(ch, 0))) != HD_OK ||
            (r = hd_videoproc_bind(HD_VIDEOPROC_OUT(ch, 0), HD_VIDEOOUT_IN(0, ch))) != HD_OK ||
            (r = hd_videoout_start(out[n])) != HD_OK || (r = hd_videoproc_start(proc[n])) != HD_OK ||
            (r = hd_videodec_start(dec[n])) != HD_OK) {
            fprintf(stderr, "%s: set-up failed: %d\n", argv[a], (int)r);
            continue;
        }
        printf("decoder %d: %s %ux%u refs %u\n", ch, codec, w, h, refs);
        ++n;
    }
    usleep(300 * 1000);
    layouts();
    for (int i = 0; i < n; ++i) {
        hd_videodec_stop(dec[i]);
        hd_videoproc_stop(proc[i]);
        hd_videoout_stop(out[i]);
        hd_videodec_unbind(HD_VIDEODEC_OUT(0, FIRST + i));
        hd_videoproc_unbind(HD_VIDEOPROC_OUT(FIRST + i, 0));
        hd_videodec_close(dec[i]);
        hd_videoproc_close(proc[i]);
        hd_videoout_close(out[i]);
    }
    hd_videodec_uninit();
    hd_videoproc_uninit();
    hd_videoout_uninit();
    hd_common_uninit();
    return 0;
}
