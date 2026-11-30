/* SPDX-License-Identifier: GPL-3.0-or-later */
/* link_stats.h — a camera link's round trips as the Channels page's Diag
 * window shows them: the last LINK_HIST probes (one a second: two
 * minutes), each a round-trip time or lost, and what they come to over
 * that window. Arithmetic only; the probes are the app's (link_ping.c).
 *
 *   min, avg, max  of the probes answered
 *   jitter         the mean change between consecutive answers (|rtt[i] -
 *                  rtt[i-1]| over the answered probes in order, a lost
 *                  one between them skipped), as mtr's "Javg": what a
 *                  stream feels, where ping's mdev spreads around the mean
 *   loss           lost / sent, in tenths of a percent
 */
#ifndef LINK_STATS_H
#define LINK_STATS_H

#include <stdint.h>

#define LINK_HIST 120

typedef struct {
    int32_t rtt_us[LINK_HIST];      /* a ring: -1 lost */
    int     head, n;                /* the next slot, the probes held */
} link_ring_t;

typedef struct {
    int sent, lost;                 /* probes in the window */
    int min_us, avg_us, max_us;     /* -1: none answered */
    int jitter_us;                  /* -1: fewer than two answered */
    int loss_permille;              /* 0 with nothing sent */
} link_sum_t;

void link_ring_init(link_ring_t *r);
/* One probe: its round trip in microseconds, or -1 when it was lost. */
void link_ring_add(link_ring_t *r, int32_t rtt_us);
/* The probes held, oldest first, at most `max`: how many. */
int  link_ring_get(const link_ring_t *r, int32_t *out, int max);
void link_ring_sum(const link_ring_t *r, link_sum_t *out);

#endif /* LINK_STATS_H */
