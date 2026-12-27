/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A camera on a slow link (link_late.h). */
#include "link_late.h"

#define MINUTE ((1ull << 60) - 1)

static void to_second(link_late_t *l, int64_t now_ms)
{
    int64_t s = now_ms / 1000, n = s - l->sec;
    if (n <= 0) return;
    l->late = n < 60 ? l->late << n & MINUTE : 0;
    l->sec = s;
}

void link_late_restart(link_late_t *l) { l->have = 0; }

void link_late_push(link_late_t *l, uint64_t pts_us, int64_t now_ms)
{
    int64_t pts = pts_us ? (int64_t)(pts_us / 1000) : now_ms, off = now_ms - pts;
    to_second(l, now_ms);
    int64_t step = pts - l->pts, gap = now_ms - l->at;
    if (l->have && !l->gap16) {
        l->gap16 = gap * 16;                    /* the first: nothing yet to call it long by */
    } else if (l->have) {
        if (gap > LATE_MS && gap > l->gap16 / 4) l->late |= 1;      /* 4 of the usual */
        l->gap16 += gap - l->gap16 / 16;
    } else {
        l->gap16 = 0;
    }
    l->at = now_ms;
    if (!l->have || step < -LATE_WINDOW_MS / 10 || step > LATE_JUMP_MS) {
        l->have = 1;
        l->best[0] = l->best[1] = off;
        l->half = now_ms;
    }
    l->pts = pts;
    if (now_ms - l->half >= LATE_WINDOW_MS / 2) {
        l->best[0] = l->best[1];
        l->best[1] = off;
        l->half = now_ms;
    }
    if (off < l->best[1]) l->best[1] = off;
    int64_t best = l->best[0] < l->best[1] ? l->best[0] : l->best[1];
    int64_t late = off - best;
    if (late > LATE_JUMP_MS) l->have = 0;       /* no link holds a picture that long: a clock set back */
    else if (late > LATE_MS) l->late |= 1;
}

int link_late_slow(link_late_t *l, int64_t now_ms)
{
    to_second(l, now_ms);
    if (!l->late) l->slow = 0;
    else if (__builtin_popcountll(l->late) >= LATE_ON) l->slow = 1;
    return l->slow;
}
