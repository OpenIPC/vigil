/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Decoded pictures put in the order they are shown, for a platform whose
 * decoder gives them out as decoded (a stream with B-frames): a picture is
 * held until `depth` later ones came, the most the stream says may come
 * before one shown earlier (vg_stream_info_t.reorder). Pure: a picture is
 * a slot number of the caller's.
 */
#ifndef VIGIL_PIC_ORDER_H
#define VIGIL_PIC_ORDER_H

#include <string.h>

#define PIC_ORDER_DEPTH 6           /* held at most */
#define PIC_ORDER_JUMP  1000000     /* us back: another timeline, not a B-frame */

typedef struct {
    int depth, n, given;
    long long last;                 /* the time of the last given */
    struct { long long pts; int slot, old; } p[PIC_ORDER_DEPTH + 2];    /* by time, those of a timeline left first */
} pic_order_t;

static inline void pic_order_init(pic_order_t *o, unsigned depth)
{
    memset(o, 0, sizeof *o);
    o->depth = depth > PIC_ORDER_DEPTH ? PIC_ORDER_DEPTH : (int)depth;
}

/* The next to show into *slot: 1; 0: none yet. Called until 0 after each
 * put. */
static inline int pic_order_get(pic_order_t *o, int *slot)
{
    if (!o->n || (o->n <= o->depth && !o->p[0].old)) return 0;
    *slot = o->p[0].slot;
    o->given = !o->p[0].old;
    o->last = o->p[0].pts;
    memmove(&o->p[0], &o->p[1], sizeof o->p[0] * (size_t)--o->n);
    return 1;
}

/* A picture decoded. -1: too late, one after it was shown (the caller
 * drops it). */
static inline int pic_order_put(pic_order_t *o, long long pts, int slot)
{
    long long ref = o->n && !o->p[o->n - 1].old ? o->p[o->n - 1].pts : o->last;
    if ((o->n || o->given) && (pts < ref - PIC_ORDER_JUMP || pts > ref + 10 * PIC_ORDER_JUMP)) {
        for (int i = 0; i < o->n; ++i) o->p[i].old = 1;
        o->given = 0;
    }
    if (o->given && pts <= o->last) return -1;
    if (o->n >= (int)(sizeof o->p / sizeof o->p[0])) return -1;
    int i = o->n++;
    for (; i > 0 && !o->p[i - 1].old && o->p[i - 1].pts > pts; --i) o->p[i] = o->p[i - 1];
    o->p[i].pts = pts;
    o->p[i].slot = slot;
    o->p[i].old = 0;
    return 0;
}

#endif
