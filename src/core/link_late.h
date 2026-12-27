/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A camera on a slow link, told from how its pictures arrive.
 *
 * Each picture has the camera's time; how much later than the best of the
 * last half minute one comes is what the way here held it up. The two
 * clocks' offset does not matter, nor a slow drift between them (a camera
 * whose rate is not quite the one it stamps): only the last LATE_WINDOW_MS
 * are compared. Where a picture's time is only when it came (NETIP, Dahua),
 * a hold-up is a gap between two pictures far longer than usual. A second
 * with a picture over LATE_MS behind, or after such a gap, is a late one;
 * LATE_ON of them within a minute is a slow link, and a whole minute
 * without one ends it, so what shows it does not blink with each stall. */
#ifndef LINK_LATE_H
#define LINK_LATE_H

#include <stdint.h>

#define LATE_MS        1000
#define LATE_WINDOW_MS 30000
#define LATE_ON        3
#define LATE_JUMP_MS   10000    /* the camera's clock was set, not a delay */

typedef struct {
    int      have, slow;
    int64_t  pts, at;               /* the last picture's time, and when it came, ms */
    int64_t  gap16;                 /* the usual gap between two, ms * 16 */
    int64_t  best[2];               /* least arrival - pts: the window's half before, this half */
    int64_t  half;                  /* when this half began */
    int64_t  sec;                   /* the second `late` ends at */
    uint64_t late;                  /* a bit a second, the newest lowest: late */
} link_late_t;

/* A picture stamped `pts_us` (0: no time) came at `now_ms`, a
 * monotonic clock. */
void link_late_push(link_late_t *l, uint64_t pts_us, int64_t now_ms);
/* A new connection, or the recorder itself was busy meanwhile: the next
 * picture is compared with none before it; what was seen of the link stays. */
void link_late_restart(link_late_t *l);
/* 1 while the link is slow, as of `now_ms`. */
int  link_late_slow(link_late_t *l, int64_t now_ms);

#endif
