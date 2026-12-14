/* SPDX-License-Identifier: GPL-3.0-or-later */
/* recdet_key.c — a plate camera's main-stream keyframes, when to ask for
 * one, wait for it and give the decoder back (recdet.h, recdet_key_*).
 * Pure: no platform, no thread, so the unit tests use it alone. */
#include "recdet.h"

int recdet_key_look(recdet_key_t *k, int want, long long now_ms)
{
    if (!want || k->waiting || now_ms < k->next_ms) return RECDET_KEY_NONE;
    k->waiting = 1;
    k->asked_ms = now_ms;
    ++k->asked;
    return RECDET_KEY_ASK;
}

int recdet_key_came(recdet_key_t *k, long long now_ms)
{
    if (!k->waiting) return 0;
    k->waiting = 0;
    k->read_ms = now_ms;
    k->next_ms = now_ms + RECDET_KEY_GAP_MS;
    ++k->read;
    k->wait_ms += (unsigned long long)(now_ms - k->asked_ms);
    return 1;
}

int recdet_key_tick(recdet_key_t *k, long long now_ms)
{
    if (!k->waiting || now_ms - k->asked_ms < RECDET_KEY_WAIT_MS) return 0;
    /* none came (a camera that does not answer, and a GOP longer than
     * this): the next look that still has a vehicle due waits again */
    k->waiting = 0;
    ++k->missed;
    return 1;
}

void recdet_key_failed(recdet_key_t *k, long long now_ms)
{
    k->waiting = 0;
    k->next_ms = now_ms + RECDET_KEY_RETRY_MS;
}

int recdet_key_busy(const recdet_key_t *k, long long now_ms)
{
    return k->waiting || (k->read_ms && now_ms - k->read_ms < RECDET_KEY_KEEP_MS);
}
