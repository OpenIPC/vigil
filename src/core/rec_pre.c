/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rec_pre.c — pre-record buffers (see rec_pre.h). */
#include <stdlib.h>
#include <string.h>

#include "au_blk.h"
#include "log.h"
#include "rec_pre.h"
#include "rec_store.h"

void rec_pre_init(rec_pre_t *p, unsigned pre_s, size_t budget, size_t most)
{
    memset(p, 0, sizeof *p);
    p->budget = p->base = budget;
    p->most = most > budget ? most : budget;
    rec_pre_set(p, pre_s);
}

/* The budget: the base, or what the streams that wait need to keep their
 * current GOP each when that is more (bounded by `most`). Run when a
 * measurement or the set of waiting streams changes (a keyframe, a
 * flush, a drop), not at every AU. */
static void relimit(rec_pre_t *p)
{
    size_t need = 0;
    if (p->most > p->base)
        for (int c = 0; c < REC_CAMS; ++c)
            for (int k = 0; k < REC_STREAMS; ++k) {
                const rec_pre_stream_t *s = &p->s[c][k];
                if (s->head && !s->live) need += s->gop + s->gop / 8 + s->keyb;    /* GOPs vary */
            }
    p->budget = need < p->base ? p->base : need > p->most ? p->most : need;
}

void rec_pre_set(rec_pre_t *p, unsigned pre_s)
{
    p->pre_ms = (pre_s > REC_PRE_MAX_S ? REC_PRE_MAX_S : pre_s) * 1000u;
}

void rec_pre_free(rec_pre_t *p)
{
    for (int c = 0; c < REC_CAMS; ++c)
        for (int s = 0; s < REC_STREAMS; ++s) rec_pre_drop(p, c, s);
}

rec_item_t *rec_item_au(int cam, int stream, const vg_au_t *au, uint64_t wall_us)
{
    rec_au_t *a = rec_au_from(cam, stream, au, wall_us, offsetof(rec_item_t, au));
    return a ? (rec_item_t *)((uint8_t *)a - offsetof(rec_item_t, au)) : NULL;
}

rec_item_t *rec_item_mark(int cam, int stream, int kind)
{
    rec_item_t *it = calloc(1, sizeof *it);
    if (!it) return NULL;
    it->brk = kind;
    it->au.cam = (uint8_t)cam;
    it->au.stream = (uint8_t)stream;
    return it;
}

rec_item_t *rec_item_audio(int cam, int stream, const vg_audio_t *a, uint64_t wall_us)
{
    rec_item_t *it = calloc(1, sizeof *it);
    rec_aframe_t *f = it ? malloc(sizeof *f + a->len) : NULL;
    if (!f) {
        free(it);
        return NULL;
    }
    *f = (rec_aframe_t){ .cam = (uint8_t)cam, .stream = (uint8_t)stream, .info = *a->info, .pts_us = a->pts_us,
                         .samples = a->samples, .data = (const uint8_t *)(f + 1), .len = (uint32_t)a->len };
    memcpy(f + 1, a->data, a->len);
    it->af = f;
    it->au.cam = (uint8_t)cam;
    it->au.stream = (uint8_t)stream;
    it->au.wall_us = wall_us;
    return it;
}

void rec_item_free(rec_item_t *it)
{
    if (!it) return;
    au_blk_unref(it->au.blk);
    free(it->af);
    free(it);
}

size_t rec_item_size(const rec_item_t *it)
{
    if (it->af) return sizeof *it + sizeof *it->af + it->af->len;
    size_t n = sizeof *it + it->au.len;
    for (int i = 0; i < 3; ++i) n += it->au.ps_len[i];
    return n;
}

void rec_list_add(rec_list_t *l, rec_item_t *it)
{
    if (!it) return;
    it->next = NULL;
    if (l->tail) l->tail->next = it;
    else l->head = it;
    l->tail = it;
    if (it->brk == REC_ITEM_AU) l->bytes += rec_item_size(it);
}

static rec_pre_stream_t *at(rec_pre_t *p, int cam, int stream)
{
    return cam >= 0 && cam < REC_CAMS && stream >= 0 && stream < REC_STREAMS ? &p->s[cam][stream] : NULL;
}

static void free_list(rec_item_t *it)
{
    while (it) {
        rec_item_t *n = it->next;
        rec_item_free(it);
        it = n;
    }
}

/* Give up the oldest GOP: everything before the second keyframe. */
static void pop_gop(rec_pre_t *p, rec_pre_stream_t *s)
{
    rec_item_t *stop = s->nkey > 1 ? s->key[1] : NULL;
    while (s->head && s->head != stop) {
        rec_item_t *it = s->head;
        s->head = it->next;
        size_t n = rec_item_size(it);
        s->bytes -= n;
        p->used -= n;
        rec_item_free(it);
    }
    if (!s->head) s->tail = NULL;
    if (s->nkey) memmove(s->key, s->key + 1, (s->nkey - 1) * sizeof *s->key), --s->nkey;
    s->hole = 1;
}

static void forget(rec_pre_t *p, rec_pre_stream_t *s)
{
    free_list(s->head);
    p->used -= s->bytes;
    s->head = s->tail = NULL;
    s->bytes = 0;
    s->nkey = 0;
    s->run = 0;
    s->seen = 0;
}

void rec_pre_drop(rec_pre_t *p, int cam, int stream)
{
    rec_pre_stream_t *s = at(p, cam, stream);
    if (!s) return;
    forget(p, s);
    s->live = 0;
    s->hole = 0;
    /* a reconnect, another camera: its GOPs are measured again */
    s->gop = s->keyb = 0;
    relimit(p);
}

int rec_pre_tail(const rec_pre_t *p, int cam, int stream)
{
    return cam >= 0 && cam < REC_CAMS && stream >= 0 && stream < REC_STREAMS && p->s[cam][stream].live;
}

int rec_pre_wants(rec_pre_t *p, int cam, int stream, int key)
{
    rec_pre_stream_t *s = at(p, cam, stream);
    if (!s) return 0;
    if (s->live) return 1;              /* its GOP's end, or the pause at the keyframe */
    if (p->pre_ms && (key || s->head)) return 1;
    s->hole = 1;
    return 0;
}

/* Over the budget: the biggest buffers give up their oldest GOPs, then,
 * when every buffer holds only its current GOP, the biggest goes whole. */
static void fit(rec_pre_t *p, uint64_t now_us)
{
    while (p->used > p->budget) {
        rec_pre_stream_t *big = NULL, *any = NULL;
        for (int c = 0; c < REC_CAMS; ++c)
            for (int k = 0; k < REC_STREAMS; ++k) {
                rec_pre_stream_t *s = &p->s[c][k];
                if (!s->head) continue;
                if (s->nkey > 1 && (!big || s->bytes > big->bytes)) big = s;
                if (!any || s->bytes > any->bytes) any = s;
            }
        if (!any) break;
        if (!p->over_told) {
            vg_log("rec: the pre-record buffers are over their %zu KiB: the busiest cameras keep less than "
                   "%u s before an event", p->budget >> 10, p->pre_ms / 1000);
            p->over_told = 1;
        }
        p->trimmed++;
        if (big) {
            pop_gop(p, big);
        } else {
            /* Its GOP is at least what it had of it: what the budget
             * makes room for from its next keyframe on (a GOP never
             * kept whole would never be measured). */
            if (any->seen && any->run > any->gop) any->gop = any->run;
            forget(p, any);
            any->hole = 1;
        }
    }
    /* Said again only after a minute well within the cap: a cap that
     * cannot hold even the current GOPs is said once, not at every one. */
    if (p->used >= p->budget / 4 * 3) p->under_since = 0;
    else if (!p->under_since) p->under_since = now_us;
    else if (p->over_told && now_us - p->under_since >= 60000000) p->over_told = 0;
}

void rec_pre_keep(rec_pre_t *p, rec_item_t *it, rec_list_t *out)
{
    rec_pre_stream_t *s = at(p, it->au.cam, it->au.stream);
    if (!s) {
        rec_item_free(it);
        return;
    }
    if (it->af) {
        /* Sound: behind the pictures kept, or not at all. */
        if (s->live || !p->pre_ms || !s->head) {
            rec_item_free(it);
            return;
        }
        it->next = NULL;
        s->tail->next = it;
        s->tail = it;
        size_t n = rec_item_size(it);
        s->bytes += n;
        s->run += n;
        p->used += n;
        fit(p, it->au.wall_us);
        if (p->used > p->peak) p->peak = p->used;
        return;
    }
    if (s->live) {
        /* A recorded GOP has ended: the writer closes its fragment, and
         * what follows is kept from this keyframe on. */
        s->live = 0;
        rec_list_add(out, rec_item_mark(it->au.cam, it->au.stream, REC_ITEM_PAUSE));
    }
    if (s->tail && it->au.wall_us < s->tail->au.wall_us) {
        /* The clock went back (set by hand, NTP): what is kept would come
         * after what follows it. */
        forget(p, s);
        s->hole = 1;
    }
    if (!p->pre_ms || (!s->head && !it->au.key)) {
        rec_item_free(it);
        s->hole = 1;
        if (!p->pre_ms) forget(p, s);
        return;
    }
    it->next = NULL;
    if (s->tail) s->tail->next = it;
    else s->head = it;
    s->tail = it;
    size_t n = rec_item_size(it);
    s->bytes += n;
    p->used += n;
    if (it->au.key) {
        if (s->nkey == REC_PRE_KEYS) pop_gop(p, s);
        s->key[s->nkey++] = it;
        /* A bigger GOP is learned at once, a smaller one only slowly:
         * a camera whose GOP grows with motion (a short one between two
         * long) would otherwise lose the long one, the one an event is
         * in, each time a short one brought the budget back down. */
        if (s->seen) s->gop = s->run >= s->gop ? s->run : s->gop - (s->gop - s->run) / 16;
        s->run = 0;
        s->seen = 1;
        s->keyb = n;
        relimit(p);
    }
    s->run += n;
    /* The newest keyframe at least pre_s old and what follows it: pre_s
     * to pre_s plus a GOP before the next AU, whenever it comes. */
    uint64_t keep = (uint64_t)p->pre_ms * 1000;
    while (s->nkey > 1 && s->key[1]->au.wall_us + keep <= it->au.wall_us) pop_gop(p, s);
    fit(p, it->au.wall_us);
    if (p->used > p->peak) p->peak = p->used;
}

void rec_pre_flush(rec_pre_t *p, int cam, int stream, size_t max_bytes, rec_list_t *out)
{
    rec_pre_stream_t *s = at(p, cam, stream);
    if (!s) return;
    if (s->head && s->bytes > max_bytes) {
        vg_log("rec: CAM%d%s: the queue to the disk is full; the %zu KiB before the event are not recorded",
               cam + 1, stream ? " sub" : "", s->bytes >> 10);
        forget(p, s);
        s->hole = 1;
    }
    if (s->hole) rec_list_add(out, rec_item_mark(cam, stream, REC_ITEM_BREAK));
    if (s->head) {
        if (out->tail) out->tail->next = s->head;
        else out->head = s->head;
        out->tail = s->tail;
        out->bytes += s->bytes;
        p->used -= s->bytes;
        s->head = s->tail = NULL;
        s->bytes = 0;
        s->nkey = 0;
    }
    s->hole = 0;
    s->live = 1;
    s->run = 0;
    s->seen = 0;
    relimit(p);
}

uint64_t rec_pre_span_us(const rec_pre_t *p, int cam, int stream)
{
    if (cam < 0 || cam >= REC_CAMS || stream < 0 || stream >= REC_STREAMS) return 0;
    const rec_pre_stream_t *s = &p->s[cam][stream];
    return s->head ? s->tail->au.wall_us - s->head->au.wall_us : 0;
}

size_t rec_pre_bytes(const rec_pre_t *p, int cam, int stream)
{
    if (cam < 0 || cam >= REC_CAMS || stream < 0 || stream >= REC_STREAMS) return 0;
    return p->s[cam][stream].bytes;
}
