/* SPDX-License-Identifier: GPL-3.0-or-later */
/* catch_up.h — hal_dec_catch_up's count: when a decoder given a stream's
 * GOP so far at once has made the picture of now. Pure (the caller's clock
 * and lock), for the platforms that see each picture come out. */
#ifndef CATCH_UP_H
#define CATCH_UP_H

#define CATCH_UP_MAX_MS  1500           /* kept off the screen at most this long */
#define CATCH_UP_IDLE_MS 60             /* ... and none more came of those sent */
#define CATCH_UP_BEHIND  3              /* this many at once are not seen to run */
#define CATCH_UP_FLAT    6              /* pictures in a row that brought it no nearer */

typedef struct {
    int       on;                       /* 1 the past is being sent, 2 all of it was, 0 not catching up */
    unsigned  sent, got;                /* since it began, the live ones that queue behind it too */
    unsigned  low, flat;                /* the least it was behind; pictures since */
    long long at, last;                 /* ms: when it began, when the last picture came */
} catch_up_t;

static inline void catch_up_begin(catch_up_t *c, long long now) { *c = (catch_up_t){ 1, 0, 0, ~0u, 0, now, now }; }
static inline void catch_up_end(catch_up_t *c) { if (c->on) c->on = 2; }
static inline void catch_up_sent(catch_up_t *c) { if (c->on) ++c->sent; }

static inline void catch_up_got(catch_up_t *c, long long now)
{
    if (!c->on) return;
    ++c->got;
    c->last = now;
    unsigned behind = c->sent > c->got ? c->sent - c->got : 0;
    if (c->on == 1 || behind < c->low) {
        c->low = c->on == 1 ? ~0u : behind;
        c->flat = 0;
    } else {
        ++c->flat;
    }
}

/* 1, once, when the pictures are to show from here: all but the last few
 * of those sent have come; none came for a while, or it gains no more (some
 * the decoder made nothing of, or holds back, never close the count while
 * live ones keep it going); or it takes too long. */
static inline int catch_up_done(catch_up_t *c, long long now)
{
    if (!c->on) return 0;
    int stuck = (c->got && now - c->last >= CATCH_UP_IDLE_MS) || c->flat >= CATCH_UP_FLAT;
    if (!(c->on == 2 && (c->got + CATCH_UP_BEHIND >= c->sent || stuck)) && now - c->at < CATCH_UP_MAX_MS) return 0;
    c->on = 0;
    return 1;
}

#endif /* CATCH_UP_H */
