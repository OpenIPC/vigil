/* SPDX-License-Identifier: GPL-3.0-or-later */
/* link_stats.c — a camera link's round trips over a window (link_stats.h). */
#include "link_stats.h"

#include <string.h>

void link_ring_init(link_ring_t *r) { memset(r, 0, sizeof *r); }

void link_ring_add(link_ring_t *r, int32_t rtt_us)
{
    r->rtt_us[r->head] = rtt_us < 0 ? -1 : rtt_us;
    r->head = (r->head + 1) % LINK_HIST;
    if (r->n < LINK_HIST) ++r->n;
}

int link_ring_get(const link_ring_t *r, int32_t *out, int max)
{
    int n = r->n < max ? r->n : max;
    /* The newest `n`, oldest first. */
    for (int i = 0; i < n; ++i) out[i] = r->rtt_us[(r->head - n + i + LINK_HIST) % LINK_HIST];
    return n;
}

void link_ring_sum(const link_ring_t *r, link_sum_t *s)
{
    int32_t v[LINK_HIST];
    int n = link_ring_get(r, v, LINK_HIST);
    int64_t sum = 0, dsum = 0;
    int got = 0, diffs = 0;
    int32_t prev = -1;
    s->sent = n;
    s->lost = 0;
    s->min_us = s->max_us = -1;
    for (int i = 0; i < n; ++i) {
        if (v[i] < 0) {
            ++s->lost;
            continue;
        }
        if (s->min_us < 0 || v[i] < s->min_us) s->min_us = v[i];
        if (v[i] > s->max_us) s->max_us = v[i];
        sum += v[i];
        ++got;
        if (prev >= 0) {
            dsum += v[i] > prev ? v[i] - prev : prev - v[i];
            ++diffs;
        }
        prev = v[i];
    }
    s->avg_us = got ? (int)((sum + got / 2) / got) : -1;
    s->jitter_us = diffs ? (int)((dsum + diffs / 2) / diffs) : -1;
    s->loss_permille = n ? (s->lost * 1000 + n / 2) / n : 0;
}
