/* SPDX-License-Identifier: GPL-3.0-or-later */
/* recdet_key.c — a plate camera's main-stream keyframes, when to ask for
 * one, keep it until a vehicle is due, and give the decoder back
 * (recdet.h, recdet_key_*). Pure: no platform, no thread, so the unit
 * tests use it alone. */
#include "recdet.h"

/* How long the wait going on may last. */
static long long wait_max(const recdet_key_t *k) { return k->quiet ? RECDET_KEY_QUIET_WAIT_MS : RECDET_KEY_WAIT_MS; }

int recdet_key_look(recdet_key_t *k, int want, long long now_ms)
{
    k->due = want == RECDET_WANT_DUE || want == RECDET_WANT_DUE_QUIET;
    /* a vehicle that moves or is new while a parked car's re-check waits
     * on the camera's own keyframe: asked for now */
    if (k->waiting && k->quiet &&
        (want == RECDET_WANT_DUE || (want == RECDET_WANT_SOON && now_ms >= k->soon_ms))) {
        k->quiet = 0;
        k->early = want == RECDET_WANT_SOON;
        k->asked_ms = now_ms;
        ++k->asked;
        return RECDET_KEY_ASK;
    }
    if (!want || k->waiting || k->held || now_ms < k->next_ms) return RECDET_KEY_NONE;
    if (want == RECDET_WANT_DUE_QUIET) {
        k->waiting = 1;
        k->early = 0;
        k->quiet = 1;
        k->asked_ms = now_ms;
        ++k->quiet_waits;
        return RECDET_KEY_WAIT;
    }
    /* a vehicle only just seen: asked for ahead of its read, unless the
     * last one asked for so was never used */
    if (want == RECDET_WANT_SOON && now_ms < k->soon_ms) return RECDET_KEY_NONE;
    k->waiting = 1;
    k->early = want == RECDET_WANT_SOON;
    k->quiet = 0;
    k->asked_ms = now_ms;
    ++k->asked;
    return RECDET_KEY_ASK;
}

int recdet_key_came(recdet_key_t *k, long long now_ms)
{
    if (!k->waiting) return 0;
    if (now_ms - k->asked_ms >= wait_max(k)) {
        /* after the wait's end, its tick not run yet: missed, as late */
        k->waiting = 0;
        ++k->missed;
        return 0;
    }
    k->waiting = 0;
    k->held = 1;
    k->held_ms = now_ms;
    k->wait_ms += (unsigned long long)(now_ms - k->asked_ms);
    ++k->came;
    return 1;
}

int recdet_key_take(recdet_key_t *k, long long now_ms)
{
    if (!k->held || !k->due) return 0;
    k->held = 0;
    k->due = 0;
    k->read_ms = now_ms;
    k->next_ms = now_ms + RECDET_KEY_GAP_MS;
    ++k->read;
    return 1;
}

int recdet_key_tick(recdet_key_t *k, long long now_ms)
{
    if (k->held && now_ms - k->held_ms >= RECDET_KEY_HOLD_MS) {
        /* no vehicle due since it came: dropped. Asked for ahead of one
         * that never came due (a box the tracks never confirmed), the next
         * ask ahead waits; asked for one due that left, it does not. */
        k->held = 0;
        if (k->early) {
            k->soon_ms = now_ms + RECDET_KEY_SOON_BACKOFF_MS;
            ++k->unused;
        }
        return RECDET_KEY_DROP;
    }
    if (!k->waiting || now_ms - k->asked_ms < wait_max(k)) return RECDET_KEY_NONE;
    /* none came (a camera that does not answer, and a GOP longer than
     * this): the next look that still has a vehicle due waits again */
    k->waiting = 0;
    ++k->missed;
    return RECDET_KEY_GIVEN_UP;
}

void recdet_key_failed(recdet_key_t *k, long long now_ms)
{
    /* the one taken to read (recdet_key_take) was not read: neither
     * counted nor a reason to keep the decoder */
    if (k->read) --k->read;
    k->read_ms = 0;
    k->waiting = 0;
    k->held = 0;
    k->next_ms = now_ms + RECDET_KEY_RETRY_MS;
}

int recdet_key_busy(const recdet_key_t *k, long long now_ms)
{
    /* a quiet wait does not hold the decoder: the camera's own keyframe
     * may be seconds off, and a parked car's re-check can open it again */
    return (k->waiting && !k->quiet) || k->held || (k->read_ms && now_ms - k->read_ms < RECDET_KEY_KEEP_MS);
}
