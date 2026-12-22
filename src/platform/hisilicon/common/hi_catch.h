/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi_catch.h — hal_dec_catch_up on HiSilicon: the tile's VO channel hidden
 * (its pictures still go through) until the decoder has nothing left. The
 * decoder is asked with each picture sent and from hal_display_settling,
 * so no thread of its own. */
#ifndef HI_CATCH_H
#define HI_CATCH_H

#include <string.h>
#include <time.h>

#include "catch_up.h"
#include "mpi_vdec.h"

static inline long long hi_catch_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

/* 1, once, when channel ch is to show again. The decoder counts what waits
 * (frame mode), so catch_up_t's own count is not used. */
static inline int hi_catch_done(int ch, catch_up_t *c)
{
    if (!c->on) return 0;
    VDEC_CHN_STAT_S st;
    memset(&st, 0, sizeof st);
    int empty = c->on == 2 && (HI_MPI_VDEC_Query(ch, &st) != HI_SUCCESS || st.u32LeftStreamFrames + st.u32LeftPics <= 1);
    if (!empty && hi_catch_now() - c->at < CATCH_UP_MAX_MS) return 0;
    c->on = 0;
    return 1;
}

#endif /* HI_CATCH_H */
