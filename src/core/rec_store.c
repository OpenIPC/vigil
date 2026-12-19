/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rec_store.c — the recording store's targets, groups, threads and
 * queues (rec_store.h).
 *
 * Locks: `qmu` guards the queues, the routes, the settings, the hold and
 * the commands; each pool's own `mu` what readers see of it. qmu may be
 * held while a pool's mu is taken, never the other way round. */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "au_blk.h"
#include "au_norm.h"
#include "cam_events.h"
#include "channel.h"
#include "events.h"
#include "log.h"
#include "mem_budget.h"
#include "det_box.h"
#include "plate.h"
#include "rec_place.h"
#include "rec_pre.h"
#include "health.h"
#include "rec_ids.h"
#include "rec_store.h"
#include "vg_thread.h"

#define RETRY_SECS  10                  /* a target not there yet is looked at again */
#define CHECK_SECS  5                   /* a mounted target: is its disk still there? */
#define SUMMARY_SECS 2                  /* a target's free chunks and oldest, for the choice of one */
#define IO_ERRORS_OFF 3                 /* failed writes within CHECK_SECS: the target is failing */

/* An AU, an audio frame, a break, a hand-over's clock or a pause
 * (rec_pre.h's rec_item_t). */
enum { ITEM_AU = REC_ITEM_AU, ITEM_BREAK = REC_ITEM_BREAK, ITEM_CLOCK = REC_ITEM_CLOCK, ITEM_PAUSE = REC_ITEM_PAUSE };
typedef rec_item_t qitem_t;

enum { CMD_NONE, CMD_TAKEOVER, CMD_DELETE, CMD_SYNC };
enum { LANE_MAIN = 0, LANE_COPY = 1, LANES };

/* A stream as its session thread sees it: dropping to a keyframe, a gap to mark. */
typedef struct {
    int      drop, gap;
    int      seg;                       /* a segment's first AU was dropped: the next one queued starts it */
    uint64_t dropped, run;              /* AUs dropped in all, and in this drop */
} sess_t;

/* A stream's segment (rec_store_cfg_t.seg_s, seg_bytes): marked on the
 * AUs before they are queued, so every copy and every target has the
 * same ones. */
typedef struct {
    int      open;                      /* 0: the next keyframe starts one */
    int      kind, want;                /* its kind; the kind asked for now (rec_store_kind) */
    uint64_t start_us, bytes;
} segst_t;

typedef struct {
    int              slot, used;
    rec_target_cfg_t cfg;               /* wanted (qmu) */
    unsigned         gen;               /* cfg or the common settings changed (qmu) */
    /* the queue (qmu) */
    qitem_t         *head, *tail;
    uint32_t         qbytes, qmax;
    int              rated;             /* qmax from the measured rate, not the streams */
    uint64_t         in_bytes, dropped;
    /* the queue full: when it last dropped, and since when it has, with
     * no stretch of REC_SLOW_HOLD s between (the rec_slow alarm) */
    time_t           drop_last, drop_since;
    uint64_t         drop_run;          /* AUs dropped since drop_since */
    size_t           qpre;              /* flushed pre-record items not yet taken (not in qbytes) */
    pthread_cond_t   qcond;
    unsigned         hold_seen, susp_seen;
    int              cmd, cmd_cam, cmd_stream, cmd_rc, cmd_done;
    uint64_t         cmd_from, cmd_to;
    /* for the choice of a target (qmu; the writer fills it) */
    uint64_t         free_bytes, oldest_us;
    uint64_t         oldest_kind[REC_STREAMS];  /* the oldest closed chunk of each stream kind */
    uint32_t         want_chunks;
    unsigned         quota_pm;          /* its share of the group's quotas, per mille */
    /* shown (qmu) */
    char             place[24];
    int              fault;
    time_t           since;
    /* threads */
    pthread_t        writer, bg;
    int              running;
    atomic_int       accept;            /* mounted, ready, not held: AUs go here */
    /* the writer's own */
    rec_pool_t       pool;
    char             path[192];         /* resolved (written under qmu) */
    char             wid[24];           /* the id, as the writer has it */
    time_t           retry_at, checked_at, summary_at;
    int              told;
    char             told_place[24];
    uint32_t         err_mark;
    int              move_to;           /* on_chunk's choice */
    volatile int     bg_kick;
} tgt_t;

static struct {
    pthread_once_t  once;
    pthread_mutex_t qmu;
    pthread_cond_t  done;
    sess_t          sess[LANES][REC_CAMS][REC_STREAMS];
    segst_t         seg[REC_CAMS][REC_STREAMS];
    int8_t          route[LANES][REC_CAMS][REC_STREAMS];   /* target slot, -1 none */
    int8_t          cam_group[LANES][REC_CAMS][REC_STREAMS]; /* group, -1 none */
    uint32_t        gslots[REC_GROUPS];                     /* the slots of a group */
    int             n_groups;
    rec_group_cfg_t groups[REC_GROUPS];
    int             group_redundant[REC_GROUPS];
    int             order[REC_TARGETS], n_order;           /* slots in the configuration's order */
    rec_store_cfg_t cfg;
    char            hold[192];
    int             hold_on;
    unsigned        hold_seq;
    /* Recording suspended onto the disks under these (a surface scan),
     * beside the hold: a scan takes hours, a format or an unmount the
     * hold for minutes, and either may come during the other. */
    char            susp[REC_SUSPEND][192];
    int             n_susp;
    unsigned        susp_seq;
    int             cmd_busy;
    volatile int    stop;
    int             started;
    atomic_int      any_accept;
    int             ev_sub;             /* cam_events subscription, -1 none */
    int             pl_sub;             /* plate.h subscription, -1 none */
    rec_resolve_fn  resolve;
    rec_pre_t       pre;                /* the pre-record buffers (rec_pre.h; qmu) */
    tgt_t           t[REC_TARGETS];
    rec_pool_t     *members[REC_TARGETS];
    rec_pool_t      view;
} g = { .once = PTHREAD_ONCE_INIT };    /* the rest set in init_once: zeroes keep
                                          * this out of the binary (it is ~1 MiB) */

static int  on_chunk(void *user, rec_pool_t *p, int cam, int stream);

/* Until the rate is known (20 s): a MiB a stream routed to `t`, so that
 * cameras connecting together are not cut. 36 at once overflowed the
 * 4 MiB floor (measured on a J6412: each dropped to its next keyframe,
 * twice). Under qmu, and as a stream is routed, before its first AU. */
static void start_qmax(tgt_t *t)
{
    if (t->rated) return;
    unsigned streams = 0;
    for (int l = 0; l < LANES; ++l)
        for (int c = 0; c < REC_CAMS; ++c)
            for (int st = 0; st < REC_STREAMS; ++st) streams += g.route[l][c][st] == t->slot;
    size_t most = mem_budget()->queue_start, q = (size_t)streams << 20;
    if (q > most) q = most;
    t->qmax = q < REC_QUEUE_MIN ? REC_QUEUE_MIN : (uint32_t)q;
}

static void init_once(void)
{
    pthread_mutex_init(&g.qmu, NULL);
    pthread_cond_init(&g.done, NULL);
    g.ev_sub = g.pl_sub = -1;
    memset(g.route, -1, sizeof g.route);
    memset(g.cam_group, -1, sizeof g.cam_group);
    for (int i = 0; i < REC_TARGETS; ++i) {
        tgt_t *t = &g.t[i];
        t->slot = i;
        pthread_cond_init(&t->qcond, NULL);
        rec_pool_init(&t->pool);
        t->pool.on_chunk = on_chunk;
        t->pool.on_chunk_user = t;
        t->qmax = REC_QUEUE_MIN;
        t->move_to = -1;
        g.members[i] = &t->pool;
    }
    rec_pre_init(&g.pre, 0, mem_budget()->pre, mem_budget()->pre_gops);
    rec_pool_init(&g.view);
    g.view.members = g.members;
    g.view.n_members = REC_TARGETS;
}

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000;
}

/* Is `dir` `top` or below it? "/" holds every absolute path. */
static int under(const char *dir, const char *top)
{
    size_t n = strlen(top);
    while (n > 1 && top[n - 1] == '/') --n;
    if (n == 1 && top[0] == '/') return dir[0] == '/';
    return n && !strncmp(dir, top, n) && (dir[n] == 0 || dir[n] == '/');
}

static unsigned check_secs(void) { return g.cfg.check_s ? g.cfg.check_s : CHECK_SECS; }

/* Is `dir` under one of the `n` suspended directories in `s`? */
static int suspended_in(const char (*s)[192], int n, const char *dir)
{
    for (int i = 0; i < n; ++i)
        if (dir[0] && under(dir, s[i])) return 1;
    return 0;
}
static unsigned retry_secs(void) { return g.cfg.retry_s ? g.cfg.retry_s : RETRY_SECS; }

/* The lane a target serves for a camera's stream: its group, or its copy. Under qmu. */
static int lane_of(const tgt_t *t, int cam, int stream)
{
    int c = g.cam_group[LANE_COPY][cam][stream];
    return c >= 0 && c == t->cfg.group ? LANE_COPY : LANE_MAIN;
}

/* ---- the choice of a target ------------------------------------------------------ */

/* The target of group `grp` a stream's next chunk goes to: the one with
 * the most free chunks; when none has any, the one whose oldest chunk is
 * the oldest, so the group is one ring. `prefer` wins a tie. -1 none
 * ready. Under qmu. */
static int pick_target(int grp, int prefer, int stream)
{
    /* With record.sub_share each pool keeps the sub-streams' share inside
     * itself, a ring per kind: the ring of the stream's kind goes across
     * the group's targets. */
    int by_kind = g.cfg.pool.sub_share && stream >= 0 && stream < REC_STREAMS;
    if (grp < 0 || grp >= REC_GROUPS) return -1;
    int best = -1;
    uint64_t best_free = 0, best_old = 0;
    for (int s = 0; s < REC_TARGETS; ++s) {
        tgt_t *t = &g.t[s];
        if (!(g.gslots[grp] >> s & 1) || !t->used || !atomic_load(&t->accept)) continue;
        uint64_t o = by_kind ? t->oldest_kind[stream] : t->oldest_us, old = o ? o : UINT64_MAX;
        int better;
        if (best < 0) better = 1;
        else if (t->free_bytes || best_free) better = t->free_bytes > best_free;
        else better = old < best_old;
        int tie = best >= 0 && t->free_bytes == best_free && (t->free_bytes || old == best_old);
        if (better || (tie && s == prefer)) {
            best = s;
            best_free = t->free_bytes;
            best_old = old;
        }
    }
    return best;
}

/* What the choice needs of a target: its free chunks, its oldest. */
static void summarize(tgt_t *t)
{
    rec_pool_t *p = &t->pool;
    uint64_t free_b = 0, oldest = 0, ok[REC_STREAMS] = { 0 };
    uint32_t want = 0;
    pthread_mutex_lock(&p->mu);
    if (p->mounted && p->state == RP_READY) {
        for (uint32_t i = 0; i < p->n; ++i) {
            const rec_chunk_t *c = &p->tab[i];
            if (!p->known[i]) continue;
            if (c->state == RC_FREE) {
                free_b += p->chunk_bytes;
            } else if (c->state == RC_CLOSED) {
                if (!oldest || c->start_us < oldest) oldest = c->start_us;
                if (c->stream < REC_STREAMS && (!ok[c->stream] || c->start_us < ok[c->stream]))
                    ok[c->stream] = c->start_us;
            }
        }
        want = p->want;
    }
    pthread_mutex_unlock(&p->mu);
    pthread_mutex_lock(&g.qmu);
    t->free_bytes = free_b;
    t->oldest_us = oldest;
    memcpy(t->oldest_kind, ok, sizeof ok);
    t->want_chunks = want;
    pthread_mutex_unlock(&g.qmu);
}

/* A stream on target `user` is about to take a chunk (rec_pool_t.on_chunk):
 * another target of its group may be the better one. */
static int on_chunk(void *user, rec_pool_t *p, int cam, int stream)
{
    (void)p;
    tgt_t *t = user;
    if (stream < 0 || stream >= REC_STREAMS) stream = 0;
    pthread_mutex_lock(&g.qmu);
    int lane = lane_of(t, cam, stream), grp = g.cam_group[lane][cam][stream];
    uint32_t slots = grp >= 0 ? g.gslots[grp] : 0;
    pthread_mutex_unlock(&g.qmu);
    /* Every target of the group as it is now: chunks made or freed
     * since the last summaries count. */
    for (int s = 0; s < REC_TARGETS; ++s)
        if (slots >> s & 1 || s == t->slot) summarize(&g.t[s]);
    pthread_mutex_lock(&g.qmu);
    int best = pick_target(grp, t->slot, stream);
    pthread_mutex_unlock(&g.qmu);
    t->move_to = best;
    return best >= 0 && best != t->slot;
}

/* ---- queues ------------------------------------------------------------------------ */

/* The bytes an item holds in a queue. */
static uint32_t item_bytes(const qitem_t *it)
{
    if (it->pre) return 0;                  /* counted in qpre */
    return it->af ? it->af->len : it->brk == ITEM_AU ? it->au.len : 0;
}

static void item_free(qitem_t *it)
{
    au_blk_unref(it->au.blk);
    free(it->af);
    free(it);
}

static void q_append(tgt_t *t, qitem_t *it)
{
    it->next = NULL;
    if (t->tail) t->tail->next = it;
    else t->head = it;
    t->tail = it;
    t->qbytes += item_bytes(it);
}

static void drain(qitem_t *it)
{
    while (it) {
        qitem_t *n = it->next;
        item_free(it);
        it = n;
    }
}

/* Every stream routed to target `t` looks for another at its next
 * keyframe, after a gap; what was queued for `t` is let go. Under qmu. */
static void unroute(tgt_t *t)
{
    for (int l = 0; l < LANES; ++l)
        for (int c = 0; c < REC_CAMS; ++c)
            for (int s = 0; s < REC_STREAMS; ++s)
                if (g.route[l][c][s] == t->slot) {
                    g.route[l][c][s] = -1;
                    g.sess[l][c][s].gap = 1;
                }
    drain(t->head);
    t->head = t->tail = NULL;
    t->qbytes = 0;
}

static void set_any_accept(void)
{
    int any = 0;
    for (int i = 0; i < REC_TARGETS; ++i) any |= atomic_load(&g.t[i].accept);
    atomic_store(&g.any_accept, any);
}

/* ---- the session side --------------------------------------------------------------- */

static int ps_slot(vg_codec_t c, int type)
{
    if (c == VG_CODEC_H264) return type == 7 ? 0 : type == 8 ? 1 : -1;
    return type >= 32 && type <= 34 ? type - 32 : -1;
}

/* The AU as the writer's, its units those of the shared block au->blk
 * (a reference taken): no copy. */
static rec_au_t *rec_au_blk(int cam, int stream, const vg_au_t *au, uint64_t wall_us, size_t head)
{
    const au_blk_t *b = au->blk;
    int h265 = b->codec == VG_CODEC_H265;
    uint64_t out = 0;
    uint8_t *mem = calloc(1, head + sizeof(rec_au_t));
    if (!mem) return NULL;
    rec_au_t *a = (rec_au_t *)(mem + head);
    for (uint32_t k = 0; k < b->n_nal; ++k) {
        const uint8_t *nal = b->data + b->nal[k].off;
        uint32_t nl = b->nal[k].len;
        /* the writer's units: the same as rec_pool.c writes */
        if (au_blk_unit_sample(b->codec, nal)) {
            out += 4 + (uint64_t)nl;
            continue;
        }
        int s = ps_slot(b->codec, h265 ? (nal[0] >> 1) & 0x3F : nal[0] & 0x1F);
        if (s >= 0 && !a->ps_len[s] && nl <= 0xFFFF) {
            a->ps[s] = nal;
            a->ps_len[s] = (uint16_t)nl;
        }
    }
    if (!out || out > 0xFFFFFFFFu) {
        free(mem);
        return NULL;
    }
    a->blk = au_blk_ref(b);
    a->len = (uint32_t)out;
    return a;
}

rec_au_t *rec_au_from(int cam, int stream, const vg_au_t *au, uint64_t wall_us, size_t head)
{
    if (au->blk && (au->codec == VG_CODEC_H264 || au->codec == VG_CODEC_H265)) {
        rec_au_t *a = rec_au_blk(cam, stream, au, wall_us, head);
        if (!a) return NULL;
        int want = au->codec == VG_CODEC_H265 ? 3 : 2, have = 0;
        for (int i = 0; i < want; ++i) have += a->ps_len[i] != 0;
        a->n_ps = have == want ? want : 0;
        a->cam = (uint8_t)cam;
        a->stream = (uint8_t)stream;
        a->key = (uint8_t)!!au->key;
        a->gap = (uint8_t)!!au->discont;
        a->codec = au->codec;
        a->pts_us = au->pts_us;
        a->wall_us = wall_us;
        return a;
    }
    /* Length-prefixed NAL units, the parameter sets beside them, access
     * unit delimiters left out: one scan for the units, then a pass to
     * size it and one to copy. */
    size_t nl, out = 0, ps = 0;
    const uint8_t *nal;
    int h265 = au->codec == VG_CODEC_H265;
    au_nals_t w;
    au_nals_init(&w, au->data, au->len);
    while ((nal = au_nals_next(&w, &nl))) {
        if (!nl) continue;
        int type = h265 ? (nal[0] >> 1) & 0x3F : nal[0] & 0x1F;
        if (type == (h265 ? 35 : 9)) continue;
        if (ps_slot(au->codec, type) >= 0) ps += nl;
        else out += 4 + nl;
    }
    if (!out || out > 0xFFFFFFFFu) return NULL;
    uint8_t *mem = malloc(head + sizeof(rec_au_t) + out + ps);
    if (!mem) return NULL;
    memset(mem, 0, head + sizeof(rec_au_t));
    rec_au_t *a = (rec_au_t *)(mem + head);
    uint8_t *d = (uint8_t *)(a + 1), *pd = d + out;
    a->data = d;
    au_nals_rewind(&w);
    while ((nal = au_nals_next(&w, &nl))) {
        if (!nl) continue;
        int type = h265 ? (nal[0] >> 1) & 0x3F : nal[0] & 0x1F;
        if (type == (h265 ? 35 : 9)) continue;
        int s = ps_slot(au->codec, type);
        if (s >= 0) {
            if (!a->ps_len[s] && nl <= 0xFFFF) {
                a->ps[s] = pd;
                a->ps_len[s] = (uint16_t)nl;
            }
            memcpy(pd, nal, nl);
            pd += nl;
            continue;
        }
        d[0] = (uint8_t)(nl >> 24);
        d[1] = (uint8_t)(nl >> 16);
        d[2] = (uint8_t)(nl >> 8);
        d[3] = (uint8_t)nl;
        memcpy(d + 4, nal, nl);
        d += 4 + nl;
    }
    int want = h265 ? 3 : 2, have = 0;
    for (int i = 0; i < want; ++i) have += a->ps_len[i] != 0;
    a->n_ps = have == want ? want : 0;
    a->cam = (uint8_t)cam;
    a->stream = (uint8_t)stream;
    a->key = (uint8_t)!!au->key;
    a->gap = (uint8_t)!!au->discont;
    a->codec = au->codec;
    a->pts_us = au->pts_us;
    a->wall_us = wall_us;
    a->len = (uint32_t)out;
    return a;
}

/* A second copy of a queued AU (a redundant group's), its pointers into
 * itself; of a block's, another reference to the block. */
static qitem_t *item_copy(const qitem_t *it)
{
    const rec_au_t *a = &it->au;
    if (a->blk) {
        qitem_t *c = malloc(sizeof *c);
        if (!c) return NULL;
        *c = *it;
        au_blk_ref(a->blk);
        c->next = NULL;
        return c;
    }
    size_t ps = 0;
    for (int i = 0; i < 3; ++i) ps += a->ps[i] ? a->ps_len[i] : 0;
    size_t total = sizeof *it + a->len + ps;
    qitem_t *c = malloc(total);
    if (!c) return NULL;
    memcpy(c, it, total);
    const uint8_t *base = (const uint8_t *)(&it->au + 1);
    uint8_t *nb = (uint8_t *)(&c->au + 1);
    c->au.data = nb;
    for (int i = 0; i < 3; ++i)
        if (a->ps[i]) c->au.ps[i] = nb + (a->ps[i] - base);
    c->next = NULL;
    return c;
}

/* An AU of a stream about to be queued, in the order they are: whether
 * it starts a segment (a keyframe, the segment's time or size reached,
 * or none open), and its segment's kind. Under qmu. */
static void seg_mark(rec_au_t *a)
{
    segst_t *s = &g.seg[a->cam][a->stream];
    if (a->key) {
        int cut = !s->open || s->kind != s->want;
        if (!cut && g.cfg.seg_s && a->wall_us >= s->start_us + (uint64_t)g.cfg.seg_s * 1000000) cut = 1;
        if (!cut && g.cfg.seg_bytes && s->bytes >= g.cfg.seg_bytes) cut = 1;
        if (cut) {
            a->seg = 1;
            s->open = 1;
            s->kind = s->want;
            s->start_us = a->wall_us;
            s->bytes = 0;
        }
    }
    a->event = (uint8_t)s->kind;
    s->bytes += a->len;
}

/* A queued AU goes, or is let go: a segment's mark it carried moves on
 * to the next one queued. */
static void seg_lost(sess_t *ss, const qitem_t *it)
{
    if (it->brk == ITEM_AU && !it->af && it->au.seg) ss->seg = 1;
}
static void seg_keep(sess_t *ss, qitem_t *it)
{
    if (it->brk != ITEM_AU || it->af) return;
    if (ss->seg) it->au.seg = 1;
    ss->seg = 0;
}

/* One lane of a stream (its group, or its copy): onto its target's
 * queue, a target chosen at a keyframe when it has none. Takes `it`.
 * 0 queued, 1 nowhere to record, -1 dropped. Under qmu. */
static int lane_put(int lane, int cam, int stream, int key, int discont, qitem_t *it)
{
    sess_t *ss = &g.sess[lane][cam][stream];
    int8_t *r = &g.route[lane][cam][stream];
    if (*r >= 0 && !atomic_load(&g.t[*r].accept)) {
        *r = -1;
        ss->gap = 1;
    }
    if (*r < 0) {
        int t = key ? pick_target(g.cam_group[lane][cam][stream], -1, stream) : -1;
        if (t < 0) {
            seg_lost(ss, it);
            item_free(it);
            return key ? 1 : -1;
        }
        *r = (int8_t)t;
        ss->drop = 0;
        start_qmax(&g.t[t]);
    }
    tgt_t *t = &g.t[*r];
    uint32_t out = it->au.len;
    t->in_bytes += out;
    if (ss->drop && !key) {
        ss->dropped++;
        ss->run++;
        t->dropped++;
        seg_lost(ss, it);
        item_free(it);
        return -1;
    }
    /* A sub-stream gives up first: it may fill three quarters of the
     * target's queue, so a disk that falls behind costs the main streams
     * last. */
    uint32_t room = stream ? t->qmax / 4 * 3 : t->qmax;
    if (t->qbytes + out > room) {
        time_t now = time(NULL);
        if (!t->drop_last || now - t->drop_last >= REC_SLOW_HOLD || now < t->drop_last) {
            t->drop_since = now;
            t->drop_run = 0;
        }
        t->drop_last = now;
        t->drop_run++;
        if (!ss->drop) {
            rec_note("CAM%d%s: target %s does not keep up; dropping to the next keyframe", cam + 1,
                     stream ? " sub" : "", t->cfg.id);
            events_push(cam + 1, "REC dropped");
            ss->run = 0;
        }
        ss->drop = 1;
        ss->gap = 1;
        ss->dropped++;
        ss->run++;
        t->dropped++;
        seg_lost(ss, it);
        item_free(it);
        return -1;
    }
    if (ss->drop)
        rec_note("CAM%d%s: recording again at a keyframe, %llu AUs dropped", cam + 1, stream ? " sub" : "",
                 (unsigned long long)ss->run);
    ss->drop = 0;
    it->au.gap = (uint8_t)(ss->gap || discont);
    ss->gap = 0;
    seg_keep(ss, it);
    q_append(t, it);
    pthread_cond_signal(&t->qcond);
    return 0;
}

/* ---- pre-record (rec_pre.h) ------------------------------------------------------- */

/* A second copy of a pre-record item or mark for another lane. */
static qitem_t *pre_copy(const qitem_t *it)
{
    if (it->brk == ITEM_AU && !it->af) return item_copy(it);
    qitem_t *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    *c = *it;
    c->next = NULL;
    c->af = NULL;
    if (it->af) {
        c->af = malloc(sizeof *it->af + it->af->len);
        if (!c->af) {
            free(c);
            return NULL;
        }
        memcpy(c->af, it->af, sizeof *it->af + it->af->len);
        c->af->data = (const uint8_t *)(c->af + 1);
    }
    return c;
}

/* An item of a stream's flushed pre-record buffer (or the break or pause
 * before it) onto one lane: its target's queue, a target chosen at a
 * keyframe when it has none, as lane_put does. Outside the live limit
 * (it is not in qbytes, a flush never makes the live AUs drop) but
 * within mem_budget()->queue per target until the writer takes it: over it,
 * the stream drops to its next keyframe. Takes `it`. Under qmu. */
static void pre_lane(int lane, int cam, int stream, qitem_t *it)
{
    sess_t *ss = &g.sess[lane][cam][stream];
    int8_t *r = &g.route[lane][cam][stream];
    if (*r >= 0 && !atomic_load(&g.t[*r].accept)) {
        *r = -1;
        ss->gap = 1;
    }
    if (it->brk != ITEM_AU) {               /* a break or a pause: where the stream goes now */
        if (*r < 0) {
            if (it->brk == ITEM_BREAK) ss->gap = 1;
            item_free(it);
            return;
        }
        q_append(&g.t[*r], it);
        pthread_cond_signal(&g.t[*r].qcond);
        return;
    }
    int key = !it->af && it->au.key;
    if (*r < 0) {
        int t = key ? pick_target(g.cam_group[lane][cam][stream], -1, stream) : -1;
        if (t < 0) {
            seg_lost(ss, it);
            item_free(it);
            return;
        }
        *r = (int8_t)t;
        ss->drop = 0;
        start_qmax(&g.t[t]);
    }
    tgt_t *t = &g.t[*r];
    uint32_t out = it->af ? it->af->len : it->au.len;
    if ((ss->drop && (it->af || !key)) || t->qpre + out > mem_budget()->queue) {
        if (!it->af) {
            ss->drop = 1;
            ss->gap = 1;
        }
        seg_lost(ss, it);
        item_free(it);
        return;
    }
    if (!it->af) {
        ss->drop = 0;
        it->au.gap = (uint8_t)(ss->gap || it->au.gap);
        ss->gap = 0;
        seg_keep(ss, it);
    }
    it->pre = 1;
    t->qpre += out;
    q_append(t, it);
    pthread_cond_signal(&t->qcond);
}

/* Onto every lane of the camera: the item, a copy for a redundant
 * group's. Takes `it`. Under qmu. */
static void pre_deliver(int cam, int stream, qitem_t *it)
{
    int lanes[LANES], n = 0;
    for (int l = 0; l < LANES; ++l)
        if (g.cam_group[l][cam][stream] >= 0) lanes[n++] = l;
    if (!n) {
        item_free(it);
        return;
    }
    for (int i = 0; i < n; ++i) {
        qitem_t *x = i + 1 < n ? pre_copy(it) : it;
        if (x) pre_lane(lanes[i], cam, stream, x);
    }
}

static void pre_deliver_list(int cam, int stream, rec_list_t *l)
{
    for (qitem_t *it = l->head, *n; it; it = n) {
        n = it->next;
        it->next = NULL;
        pre_deliver(cam, stream, it);
    }
    l->head = l->tail = NULL;
}

/* The stream is recorded again: its pre-buffer (and a break first, when
 * something was let go) goes ahead of its next AU. Under qmu. */
static void pre_flush(int cam, int stream)
{
    if (rec_pre_tail(&g.pre, cam, stream)) return;     /* recording already */
    rec_list_t l = { 0 };
    rec_pre_flush(&g.pre, cam, stream, SIZE_MAX, &l);
    for (qitem_t *it = l.head; it; it = it->next)
        if (it->brk == ITEM_AU && !it->af) seg_mark(&it->au);
    pre_deliver_list(cam, stream, &l);
}

static int st_put_at(int cam, int stream, const vg_au_t *au, uint64_t wall_us);
static int st_put_audio(int cam, int stream, const vg_audio_t *a);

int rec_store_pre(int cam, int stream, const vg_au_t *au) { return rec_store_pre_at(cam, stream, au, now_us()); }

static int st_pre_at(int cam, int stream, const vg_au_t *au, uint64_t wall_us)
{
    pthread_once(&g.once, init_once);
    if (cam < 0 || cam >= REC_CAMS || stream < 0 || stream >= REC_STREAMS) return 1;
    pthread_mutex_lock(&g.qmu);
    g.seg[cam][stream].open = 0;            /* not recorded now: the next recording is a segment of its own */
    int accept = atomic_load(&g.any_accept);
    if (!accept) rec_pre_drop(&g.pre, cam, stream);
    int tail = accept && rec_pre_tail(&g.pre, cam, stream) && !au->key;
    int want = accept && !tail && rec_pre_wants(&g.pre, cam, stream, au->key);
    pthread_mutex_unlock(&g.qmu);
    if (tail) return st_put_at(cam, stream, au, wall_us);   /* the GOP being recorded, to its end */
    if (!want) return 1;
    qitem_t *it = rec_item_au(cam, stream, au, wall_us);
    if (!it) return 1;
    rec_list_t l = { 0 };
    pthread_mutex_lock(&g.qmu);
    it->au.gap = (uint8_t)!!au->discont;
    rec_pre_keep(&g.pre, it, &l);
    pre_deliver_list(cam, stream, &l);      /* the pause that ends a recorded GOP */
    pthread_mutex_unlock(&g.qmu);
    return 0;
}

static int st_pre_audio(int cam, int stream, const vg_audio_t *a)
{
    pthread_once(&g.once, init_once);
    if (cam < 0 || cam >= REC_CAMS || stream < 0 || stream >= REC_STREAMS || !a->len || a->len > (1u << 20)) return 1;
    pthread_mutex_lock(&g.qmu);
    int accept = atomic_load(&g.any_accept);
    int tail = accept && rec_pre_tail(&g.pre, cam, stream);
    int want = accept && !tail && rec_pre_bytes(&g.pre, cam, stream) > 0;
    pthread_mutex_unlock(&g.qmu);
    if (tail) return st_put_audio(cam, stream, a);    /* with the GOP being recorded */
    if (!want) return 1;
    qitem_t *it = rec_item_audio(cam, stream, a, now_us());
    if (!it) return 1;
    rec_list_t l = { 0 };
    pthread_mutex_lock(&g.qmu);
    rec_pre_keep(&g.pre, it, &l);
    pre_deliver_list(cam, stream, &l);
    pthread_mutex_unlock(&g.qmu);
    return 0;
}

static int st_put_at(int cam, int stream, const vg_au_t *au, uint64_t wall_us)
{
    pthread_once(&g.once, init_once);
    if (cam < 0 || cam >= REC_CAMS || stream < 0 || stream >= REC_STREAMS) return 1;
    if (!atomic_load(&g.any_accept)) {
        /* What was kept before the targets went away must not come after
         * what follows their return. */
        pthread_mutex_lock(&g.qmu);
        rec_pre_drop(&g.pre, cam, stream);
        pthread_mutex_unlock(&g.qmu);
        return 1;
    }
    rec_au_t *a = rec_au_from(cam, stream, au, wall_us, offsetof(qitem_t, au));
    if (!a) return 0;
    qitem_t *it = (qitem_t *)((uint8_t *)a - offsetof(qitem_t, au));
    pthread_mutex_lock(&g.qmu);
    pre_flush(cam, stream);
    seg_mark(&it->au);
    qitem_t *copy = g.cam_group[LANE_COPY][cam][stream] >= 0 ? item_copy(it) : NULL;
    int main_on = g.cam_group[LANE_MAIN][cam][stream] >= 0;
    int rc = main_on ? lane_put(LANE_MAIN, cam, stream, au->key, au->discont, it) : 1;
    if (!main_on) item_free(it);
    if (copy) {
        int rc2 = lane_put(LANE_COPY, cam, stream, au->key, au->discont, copy);
        if (rc == 1) rc = rc2;
    }
    pthread_mutex_unlock(&g.qmu);
    return rc;
}

int rec_store_put(int cam, int stream, const vg_au_t *au) { return rec_store_put_at(cam, stream, au, now_us()); }

/* An audio frame of a stream: after its pictures, onto the target its
 * pictures go to now; none while they have none or drop to a keyframe.
 * Takes `it`. 0 queued, -1 dropped. Under qmu. */
static int lane_put_audio(int lane, int cam, int stream, qitem_t *it)
{
    int r = g.route[lane][cam][stream];
    uint32_t out = it->af->len;
    /* With the pictures: dropped while they drop to a keyframe, and a
     * sub-stream's in three quarters of the queue as its pictures. */
    if (r < 0 || !atomic_load(&g.t[r].accept) || g.sess[lane][cam][stream].drop ||
        g.t[r].qbytes + out > (stream ? g.t[r].qmax / 4 * 3 : g.t[r].qmax)) {
        item_free(it);
        return -1;
    }
    tgt_t *t = &g.t[r];
    t->in_bytes += out;
    q_append(t, it);
    pthread_cond_signal(&t->qcond);
    return 0;
}

static qitem_t *audio_item(int cam, int stream, const vg_audio_t *a)
{
    qitem_t *it = calloc(1, sizeof *it);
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
    return it;
}

static int st_put_audio(int cam, int stream, const vg_audio_t *a)
{
    pthread_once(&g.once, init_once);
    if (cam < 0 || cam >= REC_CAMS || stream < 0 || stream >= REC_STREAMS || !a->len || a->len > (1u << 20)) return 1;
    if (!atomic_load(&g.any_accept)) return 1;
    qitem_t *it = audio_item(cam, stream, a);
    if (!it) return -1;
    pthread_mutex_lock(&g.qmu);
    pre_flush(cam, stream);                 /* what was kept goes first */
    qitem_t *copy = g.cam_group[LANE_COPY][cam][stream] >= 0 ? audio_item(cam, stream, a) : NULL;
    int rc = -1;
    if (g.cam_group[LANE_MAIN][cam][stream] >= 0) rc = lane_put_audio(LANE_MAIN, cam, stream, it);
    else item_free(it);
    if (copy && lane_put_audio(LANE_COPY, cam, stream, copy) == 0 && rc < 0) rc = 0;
    pthread_mutex_unlock(&g.qmu);
    return rc;
}

static void st_break(int cam, int stream)
{
    pthread_once(&g.once, init_once);
    if (cam < 0 || cam >= REC_CAMS || stream < 0 || stream >= REC_STREAMS) return;
    pthread_mutex_lock(&g.qmu);
    rec_pre_drop(&g.pre, cam, stream);
    g.seg[cam][stream].open = 0;
    pthread_mutex_unlock(&g.qmu);
    if (!atomic_load(&g.any_accept)) return;
    pthread_mutex_lock(&g.qmu);
    for (int l = 0; l < LANES; ++l) {
        int r = g.route[l][cam][stream];
        if (r < 0) continue;
        qitem_t *it = calloc(1, sizeof *it);
        if (!it) break;
        it->brk = ITEM_BREAK;
        it->au.cam = (uint8_t)cam;
        it->au.stream = (uint8_t)stream;
        q_append(&g.t[r], it);
        pthread_cond_signal(&g.t[r].qcond);
    }
    pthread_mutex_unlock(&g.qmu);
}

/* The cameras' events (cam_events.h), as they begin and end: into the
 * event logs of the targets of the camera's groups. Quick: a record
 * queued under each pool's lock. */
_Static_assert((int)REC_EV_OTHER == 10 && CH_EV_OTHER == 1u << (REC_EV_OTHER - 1) && CH_EV_ANIMAL == 1u << 10 &&
                   CH_EV_LOITER == 1u << 11 && (int)CH_EV_TYPES == 12,
               "REC_EV_* type b + 1 is CH_EV_* bit b up to other; animal and loitering are rec_event_of_bit's");

static uint32_t slots_of_cam(int cam)
{
    uint32_t m = 0;
    for (int l = 0; l < LANES; ++l)
        for (int s = 0; s < REC_STREAMS; ++s)
            if (g.cam_group[l][cam][s] >= 0) m |= g.gslots[g.cam_group[l][cam][s]];
    return m;
}

static void st_event_at(int cam, int type, int active, uint64_t us)
{
    pthread_once(&g.once, init_once);
    if (cam < 0 || cam >= REC_CAMS) return;
    pthread_mutex_lock(&g.qmu);
    uint32_t slots = slots_of_cam(cam);
    pthread_mutex_unlock(&g.qmu);
    for (int s = 0; s < REC_TARGETS; ++s)
        if (slots >> s & 1) rec_pool_event(&g.t[s].pool, cam, type, active, us);
}

static void on_cam_event(void *user, const cam_event_t *ev)
{
    (void)user;
    if (ev->channel < 0 || ev->channel >= REC_CAMS) return;
    uint64_t us = now_us();
    for (int b = 0; b < CH_EV_TYPES; ++b)
        if (ev->type & (1u << b)) rec_store_event_at(ev->channel, rec_event_of_bit(b), ev->active, us);
}

static void st_plate_at(int cam, const plate_t *pl, uint64_t us)
{
    pthread_once(&g.once, init_once);
    if (cam < 0 || cam >= REC_CAMS || !pl) return;
    rec_plate_t r;
    memset(&r, 0, sizeof r);
    snprintf(r.text, sizeof r.text, "%s", pl->text);
    snprintf(r.country, sizeof r.country, "%s", pl->country);
    snprintf(r.kind, sizeof r.kind, "%s", pl->kind);
    r.conf = pl->conf >= 0 && pl->conf <= 100 ? (uint8_t)pl->conf : 255;
    r.unconfirmed = pl->unconfirmed ? 1 : 0;
    pthread_mutex_lock(&g.qmu);
    uint32_t slots = slots_of_cam(cam);
    pthread_mutex_unlock(&g.qmu);
    for (int s = 0; s < REC_TARGETS; ++s)
        if (slots >> s & 1) rec_pool_plate(&g.t[s].pool, cam, &r, us);
}

static void on_plate(void *user, const plate_t *pl)
{
    (void)user;
    if (pl->again) return;      /* the camera's read of it is logged */
    rec_store_plate_at(pl->ch, pl, pl->time_us ? pl->time_us : now_us());
}

static void st_box_at(int cam, int type, float x, float y, float w, float h, time_t t)
{
    pthread_once(&g.once, init_once);
    if (cam < 0 || cam >= REC_CAMS || type < 1 || type >= REC_EV_TYPES || t <= 0) return;
    det_box_t b = { x, y, w, h };
    uint8_t q[4];
    det_box_q(&b, q);
    rec_box_t r = { .time = (uint32_t)t, .type = (uint8_t)type, .x = q[0], .y = q[1], .w = q[2], .h = q[3] };
    pthread_mutex_lock(&g.qmu);
    uint32_t slots = slots_of_cam(cam);
    pthread_mutex_unlock(&g.qmu);
    for (int s = 0; s < REC_TARGETS; ++s)
        if (slots >> s & 1) rec_pool_box(&g.t[s].pool, cam, &r);
}

static void on_box(int ch, int type, const det_box_t *b, time_t t)
{
    rec_store_box_at(ch, type, b->x, b->y, b->w, b->h, t);
}

/* Events going on when a pool is mounted: they begin now in its log. */
static void events_late_start(tgt_t *t)
{
    time_t now = time(NULL);
    uint64_t us = now_us();
    for (int ch = 0; ch < REC_CAMS; ++ch) {
        pthread_mutex_lock(&g.qmu);
        int mine = slots_of_cam(ch) >> t->slot & 1;
        pthread_mutex_unlock(&g.qmu);
        if (!mine) continue;
        unsigned bits = cam_events_held(ch, now);
        for (int b = 0; b < CH_EV_TYPES; ++b)
            if (bits & (1u << b)) rec_pool_event(&t->pool, ch, rec_event_of_bit(b), 1, us);
    }
}

/* ---- the writer ------------------------------------------------------------------- */

static void set_accept(tgt_t *t, int held)
{
    pthread_mutex_lock(&t->pool.mu);
    int ok = t->pool.mounted && t->pool.state == RP_READY;
    pthread_mutex_unlock(&t->pool.mu);
    int was = atomic_exchange(&t->accept, ok && !held && t->used);
    if (was && !atomic_load(&t->accept)) {
        pthread_mutex_lock(&g.qmu);
        unroute(t);
        pthread_mutex_unlock(&g.qmu);
    }
    set_any_accept();
}

static void shown(tgt_t *t, const char *place, int fault, time_t now)
{
    pthread_mutex_lock(&g.qmu);
    if (strcmp(t->place, place) || t->fault != fault || !t->since) t->since = now;
    snprintf(t->place, sizeof t->place, "%s", place);
    t->fault = fault;
    pthread_mutex_unlock(&g.qmu);
}

static void unmount(tgt_t *t)
{
    atomic_store(&t->accept, 0);
    set_any_accept();
    pthread_mutex_lock(&g.qmu);
    unroute(t);
    pthread_mutex_unlock(&g.qmu);
    if (t->pool.mounted) {
        rec_pool_unmount(&t->pool);
        rec_note("%s: %s closed", t->wid, t->pool.dir);
    }
}

/* The pool's settings for target `t`: the common ones, its place, its
 * role, and its share of the group's quotas. */
static void pool_cfg_of(const tgt_t *t, const rec_target_cfg_t *tc, const char *path, unsigned pm, rec_pool_cfg_t *pc)
{
    *pc = g.cfg.pool;
    snprintf(pc->path, sizeof pc->path, "%s", path);
    pc->readonly = tc->role == REC_ROLE_READONLY;
    if (tc->size_mb) {
        pc->pool_mb = tc->size_mb;
        pc->shrink = 1;
    }
    (void)t;
    for (int q = 0; q < REC_QUOTAS; ++q)
        for (int k = 0; k < REC_STREAMS; ++k)
            if (pc->quota[q].bytes[k] && pm < 1000) {
                pc->quota[q].bytes[k] = pc->quota[q].bytes[k] / 1000 * pm;
                if (!pc->quota[q].bytes[k]) pc->quota[q].bytes[k] = 1;
            }
}

/* Where target `t` is now: its path, or its disk's mount point. 0, or
 * -1 with `why`. */
static int resolve(const rec_target_cfg_t *tc, char *path, size_t cap, char *why, size_t wcap)
{
    if (!tc->disk[0]) {
        snprintf(path, cap, "%s", tc->path);
        return path[0] ? 0 : (snprintf(why, wcap, "no path"), -1);
    }
    char mnt[192];
    if (!g.resolve) {
        snprintf(why, wcap, "disks are not looked up in this build");
        return -1;
    }
    if (g.resolve(tc->disk, mnt, sizeof mnt, why, wcap) < 0) return -1;
    snprintf(path, cap, "%.127s/%.63s", mnt, tc->dir[0] ? tc->dir : "rec");
    return 0;
}

/* An event of target `t`: "REC <what>" with one target (as before
 * there were several), "REC <id> <what>" with more. */
static void rec_event(const tgt_t *t, const char *what)
{
    pthread_mutex_lock(&g.qmu);
    int several = g.n_order > 1;
    pthread_mutex_unlock(&g.qmu);
    if (several) events_push(0, "REC %s %s", t->wid, what);
    else events_push(0, "REC %s", what);
}

/* Once per state: `what` in the log, the place in the events. */
static void tell(tgt_t *t, const char *place, const char *what)
{
    if (t->told && !strcmp(t->told_place, place)) return;
    t->told = 1;
    snprintf(t->told_place, sizeof t->told_place, "%s", place);
    rec_note("%s: %s", t->wid, what);
    rec_event(t, place);
}

/* Is the target where a recording may go? Mount it when it is. */
static void try_mount(tgt_t *t, const rec_target_cfg_t *tc, time_t now)
{
    char why[400], path[192];
    if (resolve(tc, path, sizeof path, why, sizeof why) < 0) {
        pthread_mutex_lock(&t->pool.mu);
        if (t->pool.state != RP_OFFLINE) t->pool.state = RP_WAITING;
        snprintf(t->pool.why, sizeof t->pool.why, "%.40s: %.110s", tc->disk[0] ? tc->disk : tc->id, why);
        pthread_mutex_unlock(&t->pool.mu);
        shown(t, "waiting for disk", 1, now);
        char msg[460];
        snprintf(msg, sizeof msg, "not recording: %s", why);
        tell(t, "waiting for disk", msg);
        return;
    }
    rec_place_t pl = rec_place_check(path, g.cfg.allow_rootfs, NULL, why, sizeof why);
    if (pl == REC_PLACE_READONLY && tc->role == REC_ROLE_READONLY) pl = REC_PLACE_OK;
    if (pl != REC_PLACE_OK) {
        pthread_mutex_lock(&t->pool.mu);
        if (t->pool.state != RP_OFFLINE) {
            t->pool.state = RP_WAITING;
            snprintf(t->pool.dir, sizeof t->pool.dir, "%s", path);
        }
        snprintf(t->pool.why, sizeof t->pool.why, "%.159s", why);
        pthread_mutex_unlock(&t->pool.mu);
        int fault = pl == REC_PLACE_NO_DISK ? 1 : 2;
        shown(t, rec_place_name(pl), fault, now);
        char msg[640];
        snprintf(msg, sizeof msg, "not recording into %s: %s; trying again", path, why);
        tell(t, rec_place_name(pl), msg);
        return;
    }
    pthread_mutex_lock(&g.qmu);
    unsigned pm = t->quota_pm ? t->quota_pm : 1000;
    pthread_mutex_unlock(&g.qmu);
    rec_pool_cfg_t pc;
    pool_cfg_of(t, tc, path, pm, &pc);
    if (rec_pool_mount(&t->pool, &pc, now) < 0) {
        shown(t, "error", 2, now);
        char msg[200];
        snprintf(msg, sizeof msg, "cannot record: %s", t->pool.why);
        tell(t, "error", msg);
        return;
    }
    pthread_mutex_lock(&g.qmu);
    snprintf(t->path, sizeof t->path, "%s", path);
    pthread_mutex_unlock(&g.qmu);
    t->err_mark = t->pool.io_errors;
    t->checked_at = now;
    t->bg_kick = 1;
    shown(t, "", 0, now);
    if (!t->told || t->told_place[0]) rec_event(t, "on");
    t->told = 1;
    t->told_place[0] = 0;
    events_late_start(t);
}

/* The target went away or fails: its streams go on elsewhere in their
 * groups; its table stays for the queries. */
static void go_offline(tgt_t *t, const char *place, int fault, const char *why, time_t now)
{
    rec_note("%s: offline (%s): %s; its cameras go on in their group's other targets", t->wid, place, why);
    rec_event(t, place);
    atomic_store(&t->accept, 0);
    set_any_accept();
    pthread_mutex_lock(&g.qmu);
    unroute(t);
    pthread_mutex_unlock(&g.qmu);
    char w[160];
    snprintf(w, sizeof w, "%s: %.140s", place, why);
    rec_pool_offline(&t->pool, w);
    t->retry_at = now + retry_secs();
    t->told = 1;
    snprintf(t->told_place, sizeof t->told_place, "%s", place);
    shown(t, place, fault, now);
}

/* A mounted target: still where it was, its disk still there, writes
 * still going through? */
static void check(tgt_t *t, const rec_target_cfg_t *tc, time_t now)
{
    char why[400], path[192];
    if (resolve(tc, path, sizeof path, why, sizeof why) < 0) {
        go_offline(t, "waiting for disk", 1, why, now);
        return;
    }
    if (strcmp(path, t->path)) {
        /* Its disk is mounted elsewhere now (the devices named anew):
         * closed here, opened there. */
        snprintf(why, sizeof why, "now at %s", path);
        go_offline(t, "moved", 1, why, now);
        t->retry_at = now;
        return;
    }
    /* A disk pulled out leaves its mount point on the root filesystem:
     * stop before anything goes there. */
    rec_place_t pl = rec_place_check(path, g.cfg.allow_rootfs, NULL, why, sizeof why);
    if (pl == REC_PLACE_READONLY && tc->role == REC_ROLE_READONLY) pl = REC_PLACE_OK;
    if (pl != REC_PLACE_OK) {
        go_offline(t, rec_place_name(pl), pl == REC_PLACE_NO_DISK ? 1 : 2, why, now);
        return;
    }
    if (t->pool.io_errors - t->err_mark >= IO_ERRORS_OFF) {
        snprintf(why, sizeof why, "%u writes failed", t->pool.io_errors - t->err_mark);
        go_offline(t, "I/O errors", 2, why, now);
        return;
    }
    t->err_mark = t->pool.io_errors;
}

/* Hand stream (cam, stream) over to the target on_chunk chose: a clock
 * item, the AU, then everything of the stream still queued here, in
 * order. Returns the rest of `rest` without the stream's items. */
static qitem_t *hand_over(tgt_t *t, qitem_t *it, qitem_t *rest)
{
    int cam = it->au.cam, stream = it->au.stream, to = t->move_to;
    qitem_t *clk = calloc(1, sizeof *clk + sizeof(rec_wclock_t));
    pthread_mutex_lock(&g.qmu);
    int lane = lane_of(t, cam, stream);
    if (to < 0 || to == t->slot || !atomic_load(&g.t[to].accept)) {
        /* Gone meanwhile: this stream waits for its next keyframe here. */
        pthread_mutex_unlock(&g.qmu);
        free(clk);
        item_free(it);
        return rest;
    }
    tgt_t *d = &g.t[to];
    if (clk) {
        clk->brk = ITEM_CLOCK;
        clk->au.cam = (uint8_t)cam;
        clk->au.stream = (uint8_t)stream;
        memcpy(clk + 1, &t->pool.clk_key, sizeof(rec_wclock_t));
        q_append(d, clk);
    }
    q_append(d, it);
    qitem_t *keep = NULL, **kt = &keep;
    for (qitem_t *x = rest, *n; x; x = n) {
        n = x->next;
        if (x->au.cam == cam && x->au.stream == stream) {
            q_append(d, x);
        } else {
            x->next = NULL;
            *kt = x;
            kt = &x->next;
        }
    }
    /* And what came for it since the writer took its batch. */
    qitem_t *q = t->head, *qkeep = NULL, *qtail = NULL;
    t->head = t->tail = NULL;
    t->qbytes = 0;
    for (qitem_t *n; q; q = n) {
        n = q->next;
        if (q->au.cam == cam && q->au.stream == stream) {
            q_append(d, q);
        } else {
            q->next = NULL;
            if (qtail) qtail->next = q;
            else qkeep = q;
            qtail = q;
            t->qbytes += item_bytes(q);
        }
    }
    t->head = qkeep;
    t->tail = qtail;
    g.route[lane][cam][stream] = (int8_t)to;
    pthread_cond_signal(&d->qcond);
    pthread_mutex_unlock(&g.qmu);
    return keep;
}

/* The group's quotas split between its targets by their size. */
static void quota_share(tgt_t *t, const rec_target_cfg_t *tc)
{
    pthread_mutex_lock(&g.qmu);
    uint64_t all = 0;
    int grp = tc->group;
    for (int s = 0; grp >= 0 && grp < REC_GROUPS && s < REC_TARGETS; ++s)
        if (g.gslots[grp] >> s & 1 && g.t[s].used) all += g.t[s].want_chunks;
    unsigned pm = all && t->want_chunks ? (unsigned)((uint64_t)t->want_chunks * 1000 / all) : 1000;
    if (!pm) pm = 1;
    int changed = pm != t->quota_pm;
    t->quota_pm = pm;
    pthread_mutex_unlock(&g.qmu);
    if (changed && t->pool.mounted) {
        rec_pool_cfg_t pc;
        pool_cfg_of(t, tc, t->path, pm, &pc);
        rec_pool_update(&t->pool, &pc);
    }
}

static void commands(tgt_t *t)
{
    if (!t->cmd || t->cmd_done) return;
    int cmd = t->cmd, cam = t->cmd_cam, stream = t->cmd_stream;
    uint64_t from = t->cmd_from, to = t->cmd_to;
    pthread_mutex_unlock(&g.qmu);
    int rc = -1;
    if (cmd == CMD_TAKEOVER) {
        rc = rec_pool_takeover(&t->pool, time(NULL));
        t->bg_kick = 1;
    } else if (cmd == CMD_DELETE) {
        rc = rec_pool_delete(&t->pool, cam, stream, from, to);
    } else if (cmd == CMD_SYNC) {
        rc = rec_pool_flush(&t->pool) < 0 ? -1 : 0;
    }
    pthread_mutex_lock(&g.qmu);
    t->cmd_rc = rc;
    t->cmd_done = 1;
    pthread_cond_broadcast(&g.done);
}

static int same_place(const rec_target_cfg_t *a, const rec_target_cfg_t *b)
{
    return !strcmp(a->path, b->path) && !strcmp(a->disk, b->disk) && !strcmp(a->dir, b->dir) && a->role == b->role;
}

static void *writer_main(void *arg)
{
    tgt_t *t = arg;
    vg_thread_name("rec-write%d", (int)(t - g.t));
    rec_target_cfg_t tc = { 0 };
    int used = 0, allow_rootfs = -1;
    unsigned applied = 0;
    time_t rate_at = 0;
    uint64_t rate_in = 0;
    pthread_mutex_lock(&g.qmu);
    t->rated = 0;
    pthread_mutex_unlock(&g.qmu);
    /* The watchdog's (health.h): a disk that stops answering stops this
     * loop in the kernel, and the board is reset. */
    char hname[HEALTH_NAME];
    snprintf(hname, sizeof hname, "rec %.18s", t->cfg.id[0] ? t->cfg.id : "main");
    int hb = health_add(hname, HEALTH_WRITER_MS);
    for (;;) {
        health_beat(hb);
        pthread_mutex_lock(&g.qmu);
        if (!t->head && !g.stop && t->gen == applied && !(g.hold_on && t->hold_seen != g.hold_seq) &&
            t->susp_seen == g.susp_seq && !(t->cmd && !t->cmd_done)) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 200 * 1000000L;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000L;
            }
            pthread_cond_timedwait(&t->qcond, &g.qmu, &ts);
        }
        qitem_t *list = t->head;
        t->head = t->tail = NULL;
        t->qbytes = 0;
        t->qpre = 0;
        int stop = g.stop, newcfg = t->gen != applied;
        rec_target_cfg_t want = t->cfg;
        int want_used = t->used, want_rootfs = g.cfg.allow_rootfs;
        rec_pool_cfg_t common = g.cfg.pool;
        unsigned pm = t->quota_pm ? t->quota_pm : 1000;
        applied = t->gen;
        int hold = g.hold_on;
        unsigned hold_seq = g.hold_seq;
        char hold_dir[192];
        snprintf(hold_dir, sizeof hold_dir, "%s", g.hold);
        char susp[REC_SUSPEND][192];
        int n_susp = g.n_susp;
        unsigned susp_seq = g.susp_seq;
        memcpy(susp, g.susp, sizeof susp);
        uint64_t in = t->in_bytes;
        pthread_mutex_unlock(&g.qmu);

        time_t now = time(NULL);
        if (newcfg) {
            /* Its own size changed: mounted again, which holds the pool to
             * it (cut, or grown); rec_pool_update changes neither. */
            if (!want_used || !used || !same_place(&want, &tc) || want_rootfs != allow_rootfs ||
                strcmp(want.id, tc.id) || want.size_mb != tc.size_mb) {
                unmount(t);
                rec_pool_abandon(&t->pool);         /* nothing of the old place stays in the queries */
                t->told = 0;
                t->retry_at = 0;
                pthread_mutex_lock(&t->pool.mu);
                t->pool.state = RP_OFF;
                t->pool.why[0] = 0;
                pthread_mutex_unlock(&t->pool.mu);
                shown(t, "", 0, now);
            } else if (t->pool.mounted) {
                rec_pool_cfg_t pc;
                (void)common;
                pool_cfg_of(t, &want, t->path, pm, &pc);
                rec_pool_update(&t->pool, &pc);
            }
            tc = want;
            snprintf(t->wid, sizeof t->wid, "%s", tc.id);
            used = want_used;
            allow_rootfs = want_rootfs;
        }
        int susp_here = suspended_in(susp, n_susp, t->path) || suspended_in(susp, n_susp, t->pool.dir) ||
                        (!tc.disk[0] && suspended_in(susp, n_susp, tc.path));
        if (t->pool.mounted && ((hold && under(t->pool.dir, hold_dir)) || susp_here)) {
            drain(list);
            list = NULL;
            unmount(t);
        }
        if (susp_here && !t->pool.mounted) {
            /* Said where the disk is listed: not a fault, it comes back. */
            pthread_mutex_lock(&t->pool.mu);
            t->pool.state = RP_WAITING;
            snprintf(t->pool.why, sizeof t->pool.why, "paused for a surface scan of its disk");
            pthread_mutex_unlock(&t->pool.mu);
            shown(t, "paused for a scan", 0, now);
        }
        pthread_mutex_lock(&g.qmu);
        if ((hold && t->hold_seen != hold_seq) || t->susp_seen != susp_seq) {
            if (hold) t->hold_seen = hold_seq;
            t->susp_seen = susp_seq;
            pthread_cond_broadcast(&g.done);
        }
        pthread_mutex_unlock(&g.qmu);
        int held = susp_here || (hold && (under(t->path, hold_dir) || (!tc.disk[0] && under(tc.path, hold_dir))));
        if (stop) {
            drain(list);
            unmount(t);
            break;
        }
        if (!t->pool.mounted && used && !held && now >= t->retry_at) {
            t->retry_at = now + retry_secs();
            try_mount(t, &tc, now);
            if (t->pool.mounted) summarize(t);
        }
        if (t->pool.mounted && (unsigned)(now - t->checked_at) >= check_secs()) {
            t->checked_at = now;
            check(t, &tc, now);
        }
        set_accept(t, held);
        for (qitem_t *it; (it = list);) {
            list = it->next;
            if (!t->pool.mounted) {
                item_free(it);
                continue;
            }
            if (it->brk == ITEM_BREAK) {
                rec_pool_break(&t->pool, it->au.cam, it->au.stream);
            } else if (it->brk == ITEM_PAUSE) {
                rec_pool_pause(&t->pool, it->au.cam, it->au.stream);
            } else if (it->brk == ITEM_CLOCK) {
                rec_pool_clock_set(&t->pool, it->au.cam, it->au.stream, (const rec_wclock_t *)(it + 1));
            } else if (it->af) {
                rec_pool_put_audio(&t->pool, it->af);
            } else {
                rec_pool_put(&t->pool, &it->au);
                if (t->pool.moved) {
                    list = hand_over(t, it, list);
                    continue;
                }
            }
            item_free(it);
        }
        if (t->pool.mounted) {
            rec_pool_tick(&t->pool, now, now_us());
            if (t->pool.io_errors - t->err_mark >= IO_ERRORS_OFF) check(t, &tc, now);
        }
        if (t->pool.mounted && now - t->summary_at >= SUMMARY_SECS) {
            t->summary_at = now;
            summarize(t);
            quota_share(t, &tc);
        }
        pthread_mutex_lock(&g.qmu);
        commands(t);
        start_qmax(t);                  /* streams routed elsewhere since */
        if (now - rate_at >= 10) {
            /* ~10 s of what comes in, within bounds */
            if (rate_at) {
                uint64_t q = (in - rate_in) / (uint64_t)(now - rate_at) * 10, most = mem_budget()->queue;
                t->qmax = q < REC_QUEUE_MIN ? REC_QUEUE_MIN : q > most ? (uint32_t)most : (uint32_t)q;
                t->rated = 1;
            }
            rate_at = now;
            rate_in = in;
        }
        pthread_mutex_unlock(&g.qmu);
    }
    health_del(hb);
    return NULL;
}

/* Rebuild and pre-allocation, out of the writer's way. */
static void *bg_main(void *arg)
{
    tgt_t *t = arg;
    vg_thread_name("rec-bg%d", (int)(t - g.t));
    while (!g.stop) {
        uint64_t a = now_us();
        const char *did = NULL;
        if (rec_pool_rebuild_due(&t->pool)) {
            rec_pool_rebuild(&t->pool, &g.stop);
            did = "rebuild";
        } else if (rec_pool_prealloc_due(&t->pool)) {
            rec_pool_prealloc(&t->pool, &g.stop);
            did = "pre-allocation";
        }
        if (did && vg_debug())
            vg_log("rec: debug: %s: %s pass, %llu ms", t->cfg.path[0] ? t->cfg.path : "(the pool)", did,
                   (unsigned long long)((now_us() - a) / 1000));
        for (int i = 0; i < 10 && !g.stop && !t->bg_kick; ++i) {
            struct timespec ts = { 0, 100 * 1000000L };
            nanosleep(&ts, NULL);
        }
        t->bg_kick = 0;
    }
    return NULL;
}

/* ---- settings ------------------------------------------------------------------------ */

/* No targets: record.path is the one, every camera in one group. */
static void normalize(rec_store_cfg_t *c)
{
    if (!c->n_targets && c->pool.path[0]) {
        c->n_targets = 1;
        memset(&c->targets[0], 0, sizeof c->targets[0]);
        snprintf(c->targets[0].id, sizeof c->targets[0].id, "main");
        snprintf(c->targets[0].path, sizeof c->targets[0].path, "%s", c->pool.path);
    }
    if (c->n_targets > REC_TARGETS) c->n_targets = REC_TARGETS;
    if (c->n_groups > REC_GROUPS) c->n_groups = REC_GROUPS;
    if (!c->n_groups) {
        c->n_groups = 1;
        snprintf(c->groups[0].name, sizeof c->groups[0].name, "main");
        c->groups[0].cams = (1ull << REC_CAMS) - 1;
        for (int i = 0; i < c->n_targets; ++i) c->targets[i].group = 0;
    }
    for (int i = 0; i < c->n_targets; ++i)
        if (c->targets[i].group < 0 || c->targets[i].group >= c->n_groups) c->targets[i].group = 0;
}

/* Under qmu: the groups' slots, the cameras' groups. */
static void groups_apply(void)
{
    const rec_store_cfg_t *c = &g.cfg;
    memset(g.gslots, 0, sizeof g.gslots);
    g.n_groups = c->n_groups;
    memcpy(g.groups, c->groups, sizeof g.groups);
    int writers[REC_GROUPS] = { 0 }, copies[REC_GROUPS] = { 0 };
    for (int k = 0; k < g.n_order; ++k) {
        int s = g.order[k];
        const rec_target_cfg_t *tc = &g.t[s].cfg;
        if (tc->role == REC_ROLE_READONLY) continue;
        g.gslots[tc->group] |= 1u << s;
        if (tc->role == REC_ROLE_REDUNDANT) copies[tc->group]++;
        else writers[tc->group]++;
    }
    for (int i = 0; i < REC_GROUPS; ++i) g.group_redundant[i] = i < g.n_groups && copies[i] && !writers[i];
    int8_t old[LANES][REC_CAMS][REC_STREAMS];
    memcpy(old, g.cam_group, sizeof old);
    memset(g.cam_group, -1, sizeof g.cam_group);
    for (int cam = 0; cam < REC_CAMS; ++cam) {
        int8_t(*cg)[REC_CAMS][REC_STREAMS] = g.cam_group;
        for (int s = 0; s < REC_STREAMS; ++s)
            for (int i = 0; i < g.n_groups; ++i) {
                if (!((s ? c->groups[i].sub : c->groups[i].cams) >> cam & 1)) continue;
                int lane = g.group_redundant[i] ? LANE_COPY : LANE_MAIN;
                if (cg[lane][cam][s] < 0) cg[lane][cam][s] = (int8_t)i;
            }
        if (cg[LANE_MAIN][cam][0] < 0 && !g.group_redundant[0]) cg[LANE_MAIN][cam][0] = 0;
        /* A sub-stream no group names goes with its main stream (a file
         * of before the groups had sub-streams). */
        for (int l = 0; l < LANES; ++l)
            if (cg[l][cam][1] < 0) cg[l][cam][1] = cg[l][cam][0];
    }
    /* A stream whose group changed starts afresh in the new one. */
    for (int l = 0; l < LANES; ++l)
        for (int cam = 0; cam < REC_CAMS; ++cam)
            for (int s = 0; s < REC_STREAMS; ++s) {
                int r = g.route[l][cam][s], grp = g.cam_group[l][cam][s];
                if (r < 0) continue;
                if (old[l][cam][s] != grp || grp < 0 || !(g.gslots[grp] >> r & 1)) {
                    g.route[l][cam][s] = -1;
                    g.sess[l][cam][s].gap = 1;
                }
            }
}

void rec_store_set_resolver(rec_resolve_fn fn)
{
    pthread_once(&g.once, init_once);
    pthread_mutex_lock(&g.qmu);
    g.resolve = fn;
    pthread_mutex_unlock(&g.qmu);
}

static int start_target(tgt_t *t)
{
    if (t->running) return 0;
    if (pthread_create(&t->writer, NULL, writer_main, t) != 0) {
        rec_note("cannot start the writer thread of %s", t->cfg.id);
        return -1;
    }
    if (pthread_create(&t->bg, NULL, bg_main, t) != 0) {
        rec_note("cannot start the background thread of %s", t->cfg.id);
        g.stop = 1;
        pthread_join(t->writer, NULL);
        g.stop = 0;
        return -1;
    }
    t->running = 1;
    return 0;
}

void rec_store_configure(const rec_store_cfg_t *cfg)
{
    pthread_once(&g.once, init_once);
    rec_store_cfg_t c = *cfg;
    normalize(&c);
    if (rec_ids_set(c.ids) < 0) vg_log("recording: the channels' store numbers repeat; kept as they were");
    pthread_mutex_lock(&g.qmu);
    int common = memcmp(&c.pool, &g.cfg.pool, sizeof c.pool) || c.allow_rootfs != g.cfg.allow_rootfs;
    g.cfg = c;
    rec_pre_set(&g.pre, c.pre_s);
    int taken[REC_TARGETS] = { 0 };
    g.n_order = 0;
    for (int i = 0; i < c.n_targets; ++i) {
        const rec_target_cfg_t *tc = &c.targets[i];
        int s = -1;
        for (int k = 0; k < REC_TARGETS && s < 0; ++k)
            if (g.t[k].used && !taken[k] && !strcmp(g.t[k].cfg.id, tc->id)) s = k;
        for (int k = 0; k < REC_TARGETS && s < 0; ++k)
            if (!g.t[k].used && !taken[k]) s = k;
        if (s < 0) break;
        taken[s] = 1;
        tgt_t *t = &g.t[s];
        if (!t->used || memcmp(&t->cfg, tc, sizeof *tc) || common) t->gen++;
        t->used = 1;
        t->cfg = *tc;
        g.order[g.n_order++] = s;
    }
    for (int k = 0; k < REC_TARGETS; ++k)
        if (!taken[k] && g.t[k].used) {
            g.t[k].used = 0;
            g.t[k].gen++;
        }
    groups_apply();
    int subscribe = g.n_order && g.ev_sub < 0;
    if (g.n_order) g.started = 1;
    for (int k = 0; k < REC_TARGETS; ++k) pthread_cond_signal(&g.t[k].qcond);
    pthread_mutex_unlock(&g.qmu);
    if (subscribe) g.ev_sub = cam_events_subscribe(on_cam_event, NULL);
    if (subscribe && g.pl_sub < 0) g.pl_sub = plate_subscribe(on_plate, NULL);
    if (subscribe) det_box_set_sink(on_box);
    for (int k = 0; k < REC_TARGETS; ++k)
        if (taken[k]) start_target(&g.t[k]);
}

void rec_store_shutdown(void)
{
    pthread_once(&g.once, init_once);
    pthread_mutex_lock(&g.qmu);
    if (vg_debug())
        for (int k = 0; k < REC_TARGETS; ++k)
            if (g.t[k].used)
                vg_log("rec: debug: stopping: target %d queued %u bytes (+%u pre), dropped %llu", k, g.t[k].qbytes,
                       (unsigned)g.t[k].qpre, (unsigned long long)g.t[k].dropped);
    g.stop = 1;
    for (int k = 0; k < REC_TARGETS; ++k) pthread_cond_broadcast(&g.t[k].qcond);
    pthread_mutex_unlock(&g.qmu);
    if (g.ev_sub >= 0) cam_events_unsubscribe(g.ev_sub);
    g.ev_sub = -1;
    if (g.pl_sub >= 0) plate_unsubscribe(g.pl_sub);
    det_box_set_sink(NULL);
    g.pl_sub = -1;
    for (int k = 0; k < REC_TARGETS; ++k) {
        tgt_t *t = &g.t[k];
        if (!t->running) continue;
        pthread_join(t->bg, NULL);
        pthread_join(t->writer, NULL);
        t->running = 0;
        atomic_store(&t->accept, 0);
    }
    atomic_store(&g.any_accept, 0);
    pthread_mutex_lock(&g.qmu);
    rec_pre_free(&g.pre);                   /* nothing kept outlives the store */
    g.stop = 0;
    g.started = 0;
    pthread_mutex_unlock(&g.qmu);
}

/* ---- the hold, commands ------------------------------------------------------------------ */

int rec_store_hold(const char *dir, int timeout_ms)
{
    pthread_once(&g.once, init_once);
    pthread_mutex_lock(&g.qmu);
    snprintf(g.hold, sizeof g.hold, "%s", dir);
    g.hold_on = 1;
    unsigned seq = ++g.hold_seq;
    for (int k = 0; k < REC_TARGETS; ++k) {
        tgt_t *t = &g.t[k];
        if (t->running && (under(t->path, dir) || under(t->pool.dir, dir))) atomic_store(&t->accept, 0);
        pthread_cond_signal(&t->qcond);
    }
    set_any_accept();
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    int still;
    for (;;) {
        still = 0;
        for (int k = 0; k < REC_TARGETS; ++k) still |= g.t[k].running && g.t[k].hold_seen != seq;
        if (!still || pthread_cond_timedwait(&g.done, &g.qmu, &ts) == ETIMEDOUT) break;
    }
    still = 0;
    for (int k = 0; k < REC_TARGETS; ++k) still |= g.t[k].running && g.t[k].hold_seen != seq;
    pthread_mutex_unlock(&g.qmu);
    return still;
}

int rec_store_suspend(const char *const *dirs, int n, int timeout_ms)
{
    pthread_once(&g.once, init_once);
    pthread_mutex_lock(&g.qmu);
    g.n_susp = 0;
    for (int i = 0; i < n && g.n_susp < REC_SUSPEND; ++i)
        if (dirs[i] && dirs[i][0]) snprintf(g.susp[g.n_susp++], sizeof g.susp[0], "%s", dirs[i]);
    unsigned seq = ++g.susp_seq;
    for (int k = 0; k < REC_TARGETS; ++k) {
        tgt_t *t = &g.t[k];
        if (t->running && (suspended_in(g.susp, g.n_susp, t->path) || suspended_in(g.susp, g.n_susp, t->pool.dir)))
            atomic_store(&t->accept, 0);
        pthread_cond_signal(&t->qcond);
    }
    set_any_accept();
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    int still;
    for (;;) {
        still = 0;
        for (int k = 0; k < REC_TARGETS; ++k) still |= g.t[k].running && g.t[k].susp_seen != seq;
        if (!still || pthread_cond_timedwait(&g.done, &g.qmu, &ts) == ETIMEDOUT) break;
    }
    still = 0;
    for (int k = 0; k < REC_TARGETS; ++k) still |= g.t[k].running && g.t[k].susp_seen != seq;
    pthread_mutex_unlock(&g.qmu);
    return still;
}

void rec_store_resume(void)
{
    pthread_once(&g.once, init_once);
    pthread_mutex_lock(&g.qmu);
    int was = g.n_susp;
    g.n_susp = 0;
    ++g.susp_seq;
    for (int k = 0; k < REC_TARGETS; ++k) {
        if (was) g.t[k].retry_at = 0;
        pthread_cond_signal(&g.t[k].qcond);
    }
    pthread_mutex_unlock(&g.qmu);
}

int rec_store_suspended(const char *path)
{
    pthread_once(&g.once, init_once);
    pthread_mutex_lock(&g.qmu);
    int s = suspended_in(g.susp, g.n_susp, path);
    pthread_mutex_unlock(&g.qmu);
    return s;
}

int rec_store_held(const char *path)
{
    pthread_once(&g.once, init_once);
    pthread_mutex_lock(&g.qmu);
    int held = g.hold_on && g.hold[0] && under(path, g.hold);
    pthread_mutex_unlock(&g.qmu);
    return held;
}

void rec_store_release(void)
{
    pthread_once(&g.once, init_once);
    pthread_mutex_lock(&g.qmu);
    g.hold_on = 0;
    g.hold[0] = 0;
    for (int k = 0; k < REC_TARGETS; ++k) {
        g.t[k].retry_at = 0;
        pthread_cond_signal(&g.t[k].qcond);
    }
    pthread_mutex_unlock(&g.qmu);
}

/* Command `cmd` on each running target of `mask`, one after the other.
 * The results summed (a delete's chunks); -1 when none ran or all failed. */
static int command(int cmd, int cam, int stream, uint64_t from, uint64_t to, uint32_t mask)
{
    pthread_once(&g.once, init_once);
    pthread_mutex_lock(&g.qmu);
    while (g.cmd_busy) pthread_cond_wait(&g.done, &g.qmu);
    g.cmd_busy = 1;
    int sum = 0, ok = 0;
    for (int k = 0; k < REC_TARGETS; ++k) {
        tgt_t *t = &g.t[k];
        if (!(mask >> k & 1) || !t->running || !t->used) continue;
        t->cmd = cmd;
        t->cmd_cam = cam;
        t->cmd_stream = stream;
        t->cmd_from = from;
        t->cmd_to = to;
        t->cmd_done = 0;
        pthread_cond_signal(&t->qcond);
        while (!t->cmd_done && t->running && !g.stop) pthread_cond_wait(&g.done, &g.qmu);
        if (t->cmd_done && t->cmd_rc >= 0) {
            ok = 1;
            sum += t->cmd_rc;
        }
        t->cmd = CMD_NONE;
    }
    g.cmd_busy = 0;
    pthread_cond_broadcast(&g.done);
    pthread_mutex_unlock(&g.qmu);
    return ok ? sum : -1;
}

static uint32_t readonly_slots(void)
{
    uint32_t m = 0;
    for (int k = 0; k < REC_TARGETS; ++k) {
        rec_pool_t *p = &g.t[k].pool;
        pthread_mutex_lock(&p->mu);
        if (p->mounted && p->state == RP_READONLY && !p->cfg.readonly) m |= 1u << k;
        pthread_mutex_unlock(&p->mu);
    }
    return m;
}

int rec_store_takeover(void)
{
    pthread_once(&g.once, init_once);
    uint32_t m = readonly_slots();
    return m ? command(CMD_TAKEOVER, 0, -1, 0, 0, m) : -1;
}

int rec_store_takeover_target(const char *id)
{
    pthread_once(&g.once, init_once);
    uint32_t m = readonly_slots(), one = 0;
    pthread_mutex_lock(&g.qmu);
    for (int k = 0; k < REC_TARGETS; ++k)
        if (g.t[k].used && !strcmp(g.t[k].cfg.id, id)) one = 1u << k;
    pthread_mutex_unlock(&g.qmu);
    return m & one ? command(CMD_TAKEOVER, 0, -1, 0, 0, one) : -1;
}

int rec_store_delete(int cam, int stream, uint64_t from_us, uint64_t to_us)
{
    int st = rec_ids_store1(cam);
    if (st < 0) return -1;
    return command(CMD_DELETE, st, stream, from_us, to_us, 0xFFFFFFFFu);
}

int rec_store_under(const char *dir)
{
    pthread_once(&g.once, init_once);
    int on = 0;
    pthread_mutex_lock(&g.qmu);
    for (int k = 0; k < REC_TARGETS && !on; ++k) {
        tgt_t *t = &g.t[k];
        if (!t->used) continue;
        on = (t->path[0] && under(t->path, dir)) || (!t->cfg.disk[0] && t->cfg.path[0] && under(t->cfg.path, dir));
    }
    pthread_mutex_unlock(&g.qmu);
    return on;
}

int rec_store_main_dir(char *out, size_t cap)
{
    pthread_once(&g.once, init_once);
    int rc = -1;
    pthread_mutex_lock(&g.qmu);
    for (int i = 0; i < g.n_order && rc < 0; ++i) {
        tgt_t *t = &g.t[g.order[i]];
        if (t->cfg.role != REC_ROLE_RECORD || !atomic_load(&t->accept) || !t->path[0]) continue;
        snprintf(out, cap, "%s", t->path);
        rc = 0;
    }
    pthread_mutex_unlock(&g.qmu);
    return rc;
}

int rec_store_group_dir(const char *group, char *out, size_t cap)
{
    pthread_once(&g.once, init_once);
    const char *name = group && group[0] ? group : "main";
    int rc = -1;
    pthread_mutex_lock(&g.qmu);
    for (int i = 0; i < g.n_order && rc < 0; ++i) {
        tgt_t *t = &g.t[g.order[i]];
        if (t->cfg.role != REC_ROLE_RECORD || !atomic_load(&t->accept) || !t->path[0]) continue;
        if (t->cfg.group < 0 || t->cfg.group >= g.n_groups || strcmp(g.groups[t->cfg.group].name, name)) continue;
        snprintf(out, cap, "%s", t->path);
        rc = 0;
    }
    pthread_mutex_unlock(&g.qmu);
    return rc;
}

int rec_store_dirs(rec_store_dir_t *out, int max)
{
    pthread_once(&g.once, init_once);
    pthread_mutex_lock(&g.qmu);
    int order[REC_TARGETS], n = g.n_order, used[REC_TARGETS];
    memcpy(order, g.order, sizeof order);
    for (int i = 0; i < n; ++i) used[i] = g.t[order[i]].used;
    pthread_mutex_unlock(&g.qmu);
    int k = 0;
    for (int i = 0; i < n && k < max; ++i) {
        if (!used[i]) continue;
        rec_pool_t *p = &g.t[order[i]].pool;
        pthread_mutex_lock(&p->mu);
        if (p->mounted && p->dir[0] && (p->state == RP_READY || p->state == RP_READONLY)) {
            rec_store_dir_t *o = &out[k++];
            memset(o, 0, sizeof *o);
            snprintf(o->path, sizeof o->path, "%.191s", p->dir);
            o->writable = p->state == RP_READY && !p->cfg.readonly;
            o->foreign = p->state == RP_READONLY && !p->cfg.readonly;
            snprintf(o->host, sizeof o->host, "%s", o->foreign ? p->other_host : "");
        }
        pthread_mutex_unlock(&p->mu);
    }
    return k;
}

int rec_store_sync(void) { return command(CMD_SYNC, 0, -1, 0, 0, 0xFFFFFFFFu) < 0 ? -1 : 0; }

rec_pool_t *rec_store_pool(void)
{
    pthread_once(&g.once, init_once);
    return &g.view;
}

/* ---- status ------------------------------------------------------------------------- */

static int state_rank(rec_pstate_t s)
{
    switch (s) {
    case RP_READY: return 5;
    case RP_READONLY: return 4;
    case RP_OFFLINE: return 3;
    case RP_WAITING: return 2;
    case RP_ERROR: return 1;
    default: return 0;
    }
}

/* A chunk into a stream kind's totals. */
static void kind_add(rec_store_kind_t *kd, const rec_chunk_t *c)
{
    kd->chunks++;
    kd->bytes += c->bytes;
    if (!kd->oldest_us || c->start_us < kd->oldest_us) kd->oldest_us = c->start_us;
    if (c->end_us > kd->newest_us) kd->newest_us = c->end_us;
}

static void target_status(int slot, rec_target_status_t *o)
{
    tgt_t *t = &g.t[slot];
    memset(o, 0, sizeof *o);
    pthread_mutex_lock(&g.qmu);
    snprintf(o->id, sizeof o->id, "%s", t->cfg.id);
    snprintf(o->disk, sizeof o->disk, "%s", t->cfg.disk);
    o->role = t->cfg.role;
    if (t->cfg.group >= 0 && t->cfg.group < g.n_groups)
        snprintf(o->group, sizeof o->group, "%s", g.groups[t->cfg.group].name);
    snprintf(o->place, sizeof o->place, "%s", t->place);
    o->fault = t->fault;
    o->since = t->since;
    o->queue_bytes = t->qbytes;
    o->queue_max = t->qmax;
    o->dropped = t->dropped;
    o->drop_last = t->drop_last;
    o->drop_since = t->drop_since;
    o->drop_run = t->drop_run;
    for (int c = 0; c < REC_CAMS; ++c)
        for (int l = 0; l < LANES; ++l)
            if (g.route[l][c][0] == slot) o->writing |= 1ull << c;
    o->writing = rec_ids_bits_chan(o->writing);
    /* As set (a whole number of GB, which the editors show back), not the
     * whole MiB the pool is held to: 1 GB is not 0.999. */
    o->limit_bytes = t->cfg.size_bytes ? t->cfg.size_bytes : (uint64_t)t->cfg.size_mb << 20;
    int used = t->used;
    pthread_mutex_unlock(&g.qmu);
    rec_pool_t *p = &t->pool;
    pthread_mutex_lock(&p->mu);
    o->state = used ? p->state : RP_OFF;
    snprintf(o->why, sizeof o->why, "%s", p->why);
    if (used && p->mounted && p->state == RP_READONLY && !p->cfg.readonly) {
        o->foreign = 1;
        snprintf(o->owner, sizeof o->owner, "%s", p->other_owner);
        snprintf(o->owner_host, sizeof o->owner_host, "%s", p->other_host);
    }
    snprintf(o->path, sizeof o->path, "%.191s", p->dir[0] ? p->dir : t->cfg.path);
    o->io_errors = p->io_errors;
    if (p->mounted || p->state == RP_OFFLINE) {
        o->pool_id = p->pool_id;
        o->chunk_mb = p->chunk_bytes >> 20;
        o->chunks = p->n;
        o->want = p->want;
        o->rebuilding = p->rebuilding;
        o->rebuild_done = p->rebuild_done;
        o->rate = p->mounted ? p->rate : 0;
        o->sub_share = p->cfg.sub_share;
        for (int k = 0; k < REC_STREAMS; ++k) o->kind[k].rate = p->mounted ? p->rate_kind[k] : 0;
        o->flush_s = p->flush_s;
        snprintf(o->media, sizeof o->media, "%s", p->media);
        o->size_bytes = (uint64_t)p->n * p->chunk_bytes;
        for (uint32_t i = 0; i < p->n; ++i) {
            const rec_chunk_t *c = &p->tab[i];
            switch (c->state) {
            case RC_FREE: o->free++; break;
            case RC_OPEN: o->open++; break;
            case RC_CLOSED: o->closed++; break;
            default: o->bad++; break;
            }
            if ((c->state != RC_OPEN && c->state != RC_CLOSED) || !c->nfrag) continue;
            o->used_bytes += c->bytes;
            if (!o->oldest_us || c->start_us < o->oldest_us) o->oldest_us = c->start_us;
            if (c->end_us > o->newest_us) o->newest_us = c->end_us;
            if (c->stream < REC_STREAMS) kind_add(&o->kind[c->stream], c);
        }
    }
    pthread_mutex_unlock(&p->mu);
}

int rec_store_allow_rootfs(void)
{
    pthread_once(&g.once, init_once);
    pthread_mutex_lock(&g.qmu);
    int v = g.cfg.allow_rootfs;
    pthread_mutex_unlock(&g.qmu);
    return v;
}

int rec_target_slow(const rec_target_status_t *t, time_t now)
{
    return t->drop_last && t->drop_last <= now + 5 && now - t->drop_last < REC_SLOW_HOLD;
}

int rec_store_targets(rec_target_status_t *out, int max)
{
    pthread_once(&g.once, init_once);
    pthread_mutex_lock(&g.qmu);
    int order[REC_TARGETS], n = g.n_order;
    memcpy(order, g.order, sizeof order);
    pthread_mutex_unlock(&g.qmu);
    int k = 0;
    for (int i = 0; i < n && k < max; ++i) target_status(order[i], &out[k++]);
    return k;
}

int rec_store_groups(rec_group_status_t *out, int max)
{
    pthread_once(&g.once, init_once);
    rec_target_status_t *ts = calloc(REC_TARGETS, sizeof *ts);
    if (!ts) return 0;
    int nt = rec_store_targets(ts, REC_TARGETS);
    pthread_mutex_lock(&g.qmu);
    int n = g.n_groups < max ? g.n_groups : max;
    int tgroup[REC_TARGETS];
    for (int i = 0; i < nt && i < g.n_order; ++i) tgroup[i] = g.t[g.order[i]].cfg.group;
    for (int i = 0; i < n; ++i) {
        rec_group_status_t *o = &out[i];
        memset(o, 0, sizeof *o);
        snprintf(o->name, sizeof o->name, "%s", g.groups[i].name);
        o->redundant = g.group_redundant[i];
        int lane = o->redundant ? LANE_COPY : LANE_MAIN;
        for (int c = 0; c < REC_CAMS; ++c) {
            if (g.cam_group[lane][c][0] == i) o->cams |= 1ull << c;
            if (g.cam_group[lane][c][1] == i) o->sub |= 1ull << c;
        }
        o->cams = rec_ids_bits_chan(o->cams);
        o->sub = rec_ids_bits_chan(o->sub);
    }
    pthread_mutex_unlock(&g.qmu);
    for (int k = 0; k < nt; ++k) {
        int gi = tgroup[k];
        if (gi < 0 || gi >= n || ts[k].role == REC_ROLE_READONLY) continue;
        rec_group_status_t *o = &out[gi];
        o->targets |= 1u << k;
        o->total++;
        o->ready += ts[k].state == RP_READY;
        o->size_bytes += ts[k].size_bytes;
        o->used_bytes += ts[k].used_bytes;
        if (ts[k].oldest_us && (!o->oldest_us || ts[k].oldest_us < o->oldest_us)) o->oldest_us = ts[k].oldest_us;
        if (ts[k].newest_us > o->newest_us) o->newest_us = ts[k].newest_us;
    }
    free(ts);
    return n;
}

void rec_store_status(rec_store_status_t *st)
{
    pthread_once(&g.once, init_once);
    memset(st, 0, sizeof *st);
    st->state = RP_OFF;
    pthread_mutex_lock(&g.qmu);
    int order[REC_TARGETS], n = g.n_order;
    memcpy(order, g.order, sizeof order);
    st->pre_s = g.pre.pre_ms / 1000;
    st->pre_bytes = g.pre.used;
    st->pre_peak = g.pre.peak;
    st->pre_budget = g.pre.budget;
    st->pre_trimmed = g.pre.trimmed;
    for (int k = 0; k < REC_TARGETS; ++k) {
        st->queue_bytes += g.t[k].qbytes + (uint32_t)g.t[k].qpre;
        if (g.t[k].used) st->queue_max += g.t[k].qmax;
        st->dropped += g.t[k].dropped;
    }
    /* What each stream dropped, in both lanes (its group, its copy). */
    for (int c = 0; c < REC_CAMS; ++c)
        for (int l = 0; l < LANES; ++l) {
            st->cam[c].dropped += g.sess[l][c][0].dropped;
            st->sub[c].dropped += g.sess[l][c][1].dropped;
            for (int s = 0; s < REC_STREAMS; ++s) st->kind[s].dropped += g.sess[l][c][s].dropped;
        }
    st->sub_share = g.cfg.pool.sub_share;
    pthread_mutex_unlock(&g.qmu);
    int best = -1;
    for (int i = 0; i < n; ++i) {
        tgt_t *t = &g.t[order[i]];
        rec_pool_t *p = &t->pool;
        pthread_mutex_lock(&g.qmu);
        char place[24];
        snprintf(place, sizeof place, "%s", t->place);
        pthread_mutex_unlock(&g.qmu);
        pthread_mutex_lock(&p->mu);
        int rank = state_rank(p->state);
        if (best < 0 || rank > best) {
            best = rank;
            st->state = p->state;
            snprintf(st->why, sizeof st->why, "%s", p->why);
            snprintf(st->place, sizeof st->place, "%s", p->state == RP_WAITING || p->state == RP_OFFLINE ? place : "");
            snprintf(st->path, sizeof st->path, "%.191s", p->dir[0] ? p->dir : t->cfg.path);
            st->pool_id = p->pool_id;
            st->chunk_mb = p->chunk_bytes >> 20;
            st->flush_s = p->flush_s;
            snprintf(st->media, sizeof st->media, "%s", p->media);
        }
        if (p->mounted || p->state == RP_OFFLINE) {
            st->chunks += p->n;
            st->want += p->want;
            st->rebuilding |= p->rebuilding;
            st->rebuild_done += p->rebuild_done;
            if (p->mounted) {
                st->rate += p->rate;
                for (int k = 0; k < REC_STREAMS; ++k) st->kind[k].rate += p->rate_kind[k];
            }
            st->size_bytes += (uint64_t)p->n * p->chunk_bytes;
            for (uint32_t k = 0; k < p->n; ++k) {
                const rec_chunk_t *c = &p->tab[k];
                switch (c->state) {
                case RC_FREE: st->free++; break;
                case RC_OPEN: st->open++; break;
                case RC_CLOSED: st->closed++; break;
                default: st->bad++; break;
                }
                if ((c->state != RC_OPEN && c->state != RC_CLOSED) || !c->nfrag) continue;
                st->used_bytes += c->bytes;
                if (!st->oldest_us || c->start_us < st->oldest_us) st->oldest_us = c->start_us;
                if (c->end_us > st->newest_us) st->newest_us = c->end_us;
                if (c->stream >= REC_STREAMS) continue;
                kind_add(&st->kind[c->stream], c);
                if (c->cam < 1 || c->cam > REC_CAMS) continue;
                rec_store_cam_t *k2 = c->stream ? &st->sub[c->cam - 1] : &st->cam[c->cam - 1];
                k2->chunks++;
                k2->bytes += c->bytes;
                if (!k2->oldest_us || c->start_us < k2->oldest_us) k2->oldest_us = c->start_us;
                if (c->end_us > k2->newest_us) k2->newest_us = c->end_us;
            }
        }
        pthread_mutex_unlock(&p->mu);
    }
    /* By channel, as the callers count cameras. */
    rec_store_cam_t cam[REC_CAMS], sub[REC_CAMS];
    memcpy(cam, st->cam, sizeof cam);
    memcpy(sub, st->sub, sizeof sub);
    rec_ids_map_t m;
    rec_ids_get(&m);
    for (int c = 0; c < REC_CAMS; ++c) {
        int s = rec_ids_m_store(&m, c);
        if (s < 0) {
            memset(&st->cam[c], 0, sizeof st->cam[c]);
            memset(&st->sub[c], 0, sizeof st->sub[c]);
            continue;
        }
        st->cam[c] = cam[s];
        st->sub[c] = sub[s];
    }
}

void rec_store_stream(int cam, int stream, rec_stream_status_t *s)
{
    pthread_once(&g.once, init_once);
    memset(s, 0, sizeof *s);
    cam = rec_ids_store(cam);
    if (cam < 0 || cam >= REC_CAMS || stream < 0 || stream >= REC_STREAMS) return;
    pthread_mutex_lock(&g.qmu);
    int r = g.route[LANE_MAIN][cam][stream], grp = g.cam_group[LANE_MAIN][cam][stream];
    s->dropping = g.sess[LANE_MAIN][cam][stream].drop;
    s->dropped = g.sess[LANE_MAIN][cam][stream].dropped;
    s->pre_bytes = rec_pre_bytes(&g.pre, cam, stream);
    s->pre_ms = (unsigned)(rec_pre_span_us(&g.pre, cam, stream) / 1000);
    if (grp >= 0) {
        for (int k = 0; k < REC_TARGETS; ++k) {
            if (!(g.gslots[grp] >> k & 1)) continue;
            if (atomic_load(&g.t[k].accept)) s->on = 1;
            else if (!s->why[0] && g.t[k].place[0]) snprintf(s->why, sizeof s->why, "%s", g.t[k].place);
        }
    }
    if (r >= 0) snprintf(s->target, sizeof s->target, "%s", g.t[r].cfg.id);
    pthread_mutex_unlock(&g.qmu);
    if (r < 0) return;
    rec_pool_t *p = &g.t[r].pool;
    pthread_mutex_lock(&p->mu);
    const rec_wstream_t *w = &p->ws[cam][stream];
    if (p->mounted) {
        s->open = w->open;
        s->writing = w->open && time(NULL) - w->last_write < 3;
        s->failed = w->failed;
        s->full = w->full;
        s->bytes = w->bytes_total;
    }
    pthread_mutex_unlock(&p->mu);
}

/* ---- channels in, the store's numbers inside (rec_ids.h) ------------------------------ */

int rec_store_pre_at(int cam, int stream, const vg_au_t *au, uint64_t wall_us)
{
    return st_pre_at(rec_ids_store(cam), stream, au, wall_us);
}
int rec_store_pre_audio(int cam, int stream, const vg_audio_t *a) { return st_pre_audio(rec_ids_store(cam), stream, a); }
int rec_store_put_at(int cam, int stream, const vg_au_t *au, uint64_t wall_us)
{
    return st_put_at(rec_ids_store(cam), stream, au, wall_us);
}
int rec_store_put_audio(int cam, int stream, const vg_audio_t *a) { return st_put_audio(rec_ids_store(cam), stream, a); }
void rec_store_break(int cam, int stream) { st_break(rec_ids_store(cam), stream); }
void rec_store_kind(int cam, int stream, int event)
{
    pthread_once(&g.once, init_once);
    cam = rec_ids_store(cam);
    if (cam < 0 || cam >= REC_CAMS || stream < 0 || stream >= REC_STREAMS) return;
    pthread_mutex_lock(&g.qmu);
    g.seg[cam][stream].want = !!event;
    pthread_mutex_unlock(&g.qmu);
}
void rec_store_event_at(int cam, int type, int active, uint64_t us) { st_event_at(rec_ids_store(cam), type, active, us); }
void rec_store_plate_at(int cam, const plate_t *pl, uint64_t us) { st_plate_at(rec_ids_store(cam), pl, us); }
void rec_store_box_at(int cam, int type, float x, float y, float w, float h, time_t t)
{
    st_box_at(rec_ids_store(cam), type, x, y, w, h, t);
}
