/* SPDX-License-Identifier: GPL-3.0-or-later */
/* web_live.c — the live view's video for browsers (web_int.h, docs/web.md
 * "Live video").
 *
 * One WebSocket per browser window (/live) carries all of its tiles: the
 * page says which camera and stream each tile shows, and gets, per tile,
 * a "track" message (the codec string for Media Source Extensions), an
 * fMP4 init segment, then one moof+mdat fragment per access unit, as the
 * camera sent it (stream_tap.h: no re-encoding; the SoC has no encoder).
 * A tile starts at the stream's cached GOP, so a picture is there at once,
 * and one frame per fragment keeps the delay at what the network adds.
 *
 * The taps' callbacks run on the channels' session threads and must not
 * block: they queue a reference to the AU, the one every viewer of the
 * stream shares (view_mem.h). One writer thread per browser makes each
 * queued AU's fragment as it sends it (4-byte NAL lengths instead of start
 * codes, the parameter sets and delimiters left out, the boxes in front).
 * What a browser may have queued is bounded (LIVE_QUEUE): when it is
 * full, a tile drops pictures until its next
 * keyframe, and goes on with keyframes only while its browser stays
 * behind, so a slow link or browser gets fewer pictures, never a backlog
 * held in the recorder's memory.
 *
 * Binary messages: 8 bytes (kind 'I' init / 'M' media, the tile, flags:
 * bit 0 a keyframe; a sequence number, little-endian), then the segment.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "civetweb.h"
#include "cJSON.h"

#include "api_int.h"
#include "au_blk.h"
#include "channel.h"
#include "live_order.h"
#include "log.h"
#include "mp4.h"
#include "vg_qos.h"
#include "stream_tap.h"
#include "users.h"
#include "view_mem.h"
#include "web_int.h"
#include "vg_thread.h"
#include "vg_wait.h"

#define LIVE_MAX     16                 /* browsers: each holds a server's worker (web.c, THREADS);
                                         * web.viewers_max says how many may come */
#define LIVE_TILES   CHANNEL_MAX        /* a browser's tiles: every camera */
/* What one browser may have waiting, references to the pictures every
 * viewer shares (view_mem.h): a 4 MP keyframe, and more for each tile (a
 * page opened starts with every tile's GOP so far). */
#define LIVE_QUEUE   (1536u << 10)
#define LIVE_QUEUE_TILE (256u << 10)
#define LIVE_LAG_MS  1500               /* ... or what waits that long: the browser is behind */
#define HDR          8                  /* our message header */
#define MOOF1        mp4_moof_size(1, 1) /* one sample with its composition offset; without, it starts later */
#define MSG_KEEP     (64u << 10)        /* the writer's buffer kept between pictures */
#define STATS_MS     2000
#define LIVE_SNDBUF  (96 << 10)         /* the kernel doubles it */

typedef struct item {
    struct item *next;
    int          tile;
    unsigned     gen;
    int          key;
    vg_codec_t   codec;
    unsigned     width, height, reorder;
    uint64_t     t_us;                  /* the camera's time, or when it came */
    long long    in_ms;                 /* when it was queued */
    const au_blk_t *blk;                /* the picture, shared (view_mem.h) */
} item_t;

struct viewer;

typedef struct {
    struct viewer *v;
    int            id;
    int            want;                /* the page asked for this tile */
    int            ch, sub;             /* asked: 0-based channel, 1 the sub-stream */
    int            cur_sub;             /* what plays (a camera without a sub-stream: main) */
    int            keys_only;           /* the page asked for keyframes only */
    stream_tap_t  *tap;
    unsigned       gen;                 /* bumped when what the tile shows changes */
    int            skipping;            /* behind: dropping up to a keyframe */
    unsigned       dropped, bad;
    char           told[96];            /* the last state the page was told */
} tile_t;

/* A picture's parts for the page: the sample's length (each unit after its
 * length) and the parameter sets. */
typedef struct {
    size_t         len;
    int            n_ps;
    const uint8_t *ps[3];
    size_t         ps_len[3];
} parts_t;

/* The writer's own, per tile. */
typedef struct {
    unsigned   gen;
    int        inited;
    vg_codec_t codec;
    uint64_t   ps_hash;                 /* of the parameter sets its init segment has */
    uint32_t   seq;
    uint64_t   tfdt, last_us;
    uint64_t   last_pts;                /* the last picture's display time, had it none of its own (90 kHz) */
    uint32_t   pace;                    /* the gap before the last one's */
    uint32_t   last_dur;
    int        have_last;
    int        reorders;                /* it has B-frames: the times are order's */
    live_order_t order;
    uint64_t   bytes;
    unsigned   frames;
} wtile_t;

typedef struct viewer {
    const struct mg_connection *reserved;
    struct mg_connection       *conn;
    char            user[USERS_NAME_MAX], addr[48], tok[65];
    unsigned        perms;              /* the session's, at the upgrade */
    pthread_t       thread;
    int             thread_up, stop;
    pthread_mutex_t ops;                /* opening and closing taps */
    tile_t          tiles[LIVE_TILES];
    wtile_t         w[LIVE_TILES];
    unsigned        codecs;             /* bit per vg_codec_t the browser plays */
    /* the queue, under g_lock */
    item_t         *head, *tail;
    size_t          queued, queued_max;
    int             open;               /* tiles with a tap */
    uint32_t        msg_seq;
    uint8_t        *msg;                /* the writer's: a message being put together */
    size_t          msg_cap;
} viewer_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;   /* the slots and every queue */
static pthread_cond_t  g_cond = PTHREAD_COND_INITIALIZER;
static viewer_t        g_v[LIVE_MAX];
static int             g_streams;                            /* taps open, every browser */

static long long mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

static int codec_bit(vg_codec_t c) { return 1 << (int)c; }

static const char *codec_word(vg_codec_t c) { return c == VG_CODEC_H265 ? "h265" : c == VG_CODEC_H264 ? "h264" : "?"; }

void web_live_counts(int *viewers, int *streams)
{
    pthread_mutex_lock(&g_lock);
    int n = 0;
    for (int i = 0; i < LIVE_MAX; ++i) n += g_v[i].conn != NULL;
    if (viewers) *viewers = n;
    if (streams) *streams = g_streams;
    pthread_mutex_unlock(&g_lock);
}

/* ---- the taps' side: an AU into the queue ------------------------------------------- */

static void item_free(item_t *it)
{
    if (!it) return;
    view_mem_give(it->blk);
    free(it);
}

/* Under g_lock. */
static size_t queue_cap(const viewer_t *v) { return LIVE_QUEUE + (size_t)v->open * LIVE_QUEUE_TILE; }

static void on_au(void *user, const vg_au_t *au, const vg_stream_info_t *si, vg_codec_t codec)
{
    tile_t *t = user;
    viewer_t *v = t->v;
    if (codec == VG_CODEC_MJPEG) return;    /* no browser track for it: the writer closes the tile, says why */
    pthread_mutex_lock(&g_lock);
    unsigned gen = t->gen;
    int skip = v->stop || (!au->key && (t->skipping || t->keys_only));
    if (skip && !v->stop) ++t->dropped;
    pthread_mutex_unlock(&g_lock);
    if (skip) return;

    const au_blk_t *b = au->blk;
    if (!b) return;                         /* out of memory */
    size_t alloc = b->size;
    item_t *it = calloc(1, sizeof *it);
    if (!it) return;
    it->tile = t->id;
    it->gen = gen;
    it->key = au->key;
    it->codec = codec;
    it->width = si ? si->width : 0;
    it->height = si ? si->height : 0;
    it->reorder = si ? si->reorder : 0;
    if (au->pts_us) {
        it->t_us = au->pts_us;
    } else {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        it->t_us = (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
    }
    it->in_ms = mono_ms();
    pthread_mutex_lock(&g_lock);
    int ok = !v->stop && gen == t->gen;
    size_t cap = queue_cap(v);
    int behind = v->queued + alloc > cap || (v->head && it->in_ms - v->head->in_ms > LIVE_LAG_MS);
    if (ok && au->key && behind) {
        /* A keyframe while the browser is behind: what this tile still has
         * waiting is old news, and this picture starts it again. */
        for (item_t **pp = &v->head; *pp;) {
            item_t *x = *pp;
            if (x->tile == t->id) {
                *pp = x->next;
                v->queued -= x->blk->size;
                ++t->dropped;
                item_free(x);
            } else {
                pp = &x->next;
            }
        }
        for (v->tail = v->head; v->tail && v->tail->next;) v->tail = v->tail->next;
        behind = v->queued + alloc > cap || (v->head && it->in_ms - v->head->in_ms > LIVE_LAG_MS);
        t->skipping = 1;
    }
    if (ok && behind && !au->key) {
        /* Behind: this picture goes, and the next ones up to a keyframe. */
        ok = 0;
        t->skipping = 1;
        ++t->dropped;
    } else if (ok && v->queued + alloc > cap) {
        ok = 0;                         /* a keyframe that does not fit either */
        ++t->dropped;
    } else if (ok && au->key && t->skipping && !behind && v->queued <= cap / 4) {
        t->skipping = 0;
    }
    /* A tile's part of the queue, which all the browser's tiles share. */
    if (ok && view_mem_take(b, v->queued / (size_t)(v->open > 0 ? v->open : 1), cap) < 0) {
        /* the viewers' memory is short: as behind */
        ok = 0;
        t->skipping = 1;
        ++t->dropped;
    }
    if (ok) {
        it->blk = b;
        if (v->tail) v->tail->next = it;
        else v->head = it;
        v->tail = it;
        v->queued += alloc;
        if (v->queued > v->queued_max) v->queued_max = v->queued;
        pthread_cond_broadcast(&g_cond);
    }
    pthread_mutex_unlock(&g_lock);
    if (!ok) free(it);                  /* it holds no block */
}

/* ---- tiles ---------------------------------------------------------------------------- */

/* The page's number of a tile's stream: 1.. the cameras, 0 the screen. */
static int cam_no(int ch) { return ch == STREAM_TAP_ZERO ? 0 : ch + 1; }

/* Tile messages for the page (on the writer's or the worker's thread;
 * CivetWeb serialises writes to one connection). */
static void tell(viewer_t *v, tile_t *t, const char *type, const char *code, const char *msg)
{
    char key[96];
    snprintf(key, sizeof key, "%s:%s", type, code);
    if (!strcmp(key, t->told)) return;
    snprintf(t->told, sizeof t->told, "%s", key);
    web_ws_text(v->conn, "{\"type\":\"%s\",\"id\":%d,\"camera\":%d,\"code\":\"%s\",\"message\":\"%s\"}", type, t->id,
                cam_no(t->ch), code, msg);
}

static void tile_close(viewer_t *v, tile_t *t)
{
    pthread_mutex_lock(&g_lock);
    stream_tap_t *tap = t->tap;
    t->tap = NULL;
    ++t->gen;
    t->skipping = 0;
    if (tap) --g_streams, --v->open;
    pthread_mutex_unlock(&g_lock);
    stream_tap_close(tap);              /* after it, on_au is not running for it */
    if (tap) view_mem_close();
}

/* The stream tile `t` should show now: the sub-stream in a grid, the
 * main one enlarged; the sub-stream only where it gives video or neither
 * does yet (a camera connecting): an analog input whose platform starts
 * no sub-stream encoder runs a sub-stream session without video. A codec
 * the browser cannot play: the other stream when that one can be played
 * (*other set), else -1. *asked: the one it would show but for the
 * codec. */
static int stream_for(const viewer_t *v, const tile_t *t, int *other, int *asked)
{
    *other = 0;
    int sub = t->sub && stream_tap_exists(t->ch, 1) &&
                      (stream_tap_info(t->ch, 1, NULL, NULL) == 0 || stream_tap_info(t->ch, 0, NULL, NULL) != 0)
                  ? 1 : 0;
    *asked = sub;
    vg_codec_t c, c2;
    if (stream_tap_info(t->ch, sub, NULL, &c) == 0 && !(v->codecs & codec_bit(c))) {
        if (stream_tap_exists(t->ch, !sub) && stream_tap_info(t->ch, !sub, NULL, &c2) == 0 &&
            (v->codecs & codec_bit(c2))) {
            *other = 1;
            return !sub;
        }
        return -1;
    }
    return sub;
}

/* Open the stream the tile should show (stream_for), if it can be.
 * Caller holds v->ops. */
static void tile_open(viewer_t *v, tile_t *t)
{
    if (t->tap || !t->want) return;
    int other, asked;
    int sub = stream_for(v, t, &other, &asked);
    if (sub < 0 || other) {
        vg_codec_t c = VG_CODEC_NONE, c2 = VG_CODEC_NONE;
        stream_tap_info(t->ch, asked, NULL, &c);
        if (sub >= 0) {
            stream_tap_info(t->ch, sub, NULL, &c2);
            char m[160];
            snprintf(m, sizeof m, "%s %s stream: this browser cannot play it; the %s stream (%s) instead",
                     vg_codec_name(c), asked ? "sub" : "main", sub ? "sub" : "main", vg_codec_name(c2));
            tell(v, t, "note", "codec", m);
        } else {
            char m[200];
            if (c == VG_CODEC_MJPEG)    /* the zero channel where the platform encodes only JPEG */
                snprintf(m, sizeof m, "MJPEG: for RTSP players (rtsp://<recorder>/ch0); the Console shows the screen");
            else
                snprintf(m, sizeof m, "%s: this browser cannot play it, and the camera has no stream it can; "
                         "the Console (zero channel) shows it", vg_codec_name(c));
            tell(v, t, "error", "codec", m);
            return;
        }
    }
    config_web_t cfg = web_config(NULL);
    pthread_mutex_lock(&g_lock);
    int full = cfg.streams_max && g_streams >= cfg.streams_max;
    if (!full) ++g_streams, ++v->open;
    ++t->gen;
    t->cur_sub = sub;
    t->skipping = 0;
    pthread_mutex_unlock(&g_lock);
    if (full) {
        char m[120];
        snprintf(m, sizeof m, "%d camera streams go to browsers already (web.streams_max)", cfg.streams_max);
        tell(v, t, "error", "limit", m);
        return;
    }
    view_mem_open();                    /* a tile is a queue of its own to the budget */
    stream_tap_t *tap = stream_tap_open(t->ch, sub, on_au, t);
    pthread_mutex_lock(&g_lock);
    if (tap) t->tap = tap;
    else --g_streams, --v->open;
    pthread_mutex_unlock(&g_lock);
    if (!tap) {
        view_mem_close();
        tell(v, t, "error", "offline", "no video from this camera");
    } else {
        t->told[0] = 0;
    }
}

/* {"t":"play","codecs":["h264","h265"],"tiles":[{"id":0,"camera":1,"stream":"sub","keys":false}]} */
static void play(viewer_t *v, const cJSON *o)
{
    const cJSON *codecs = cJSON_GetObjectItemCaseSensitive(o, "codecs");
    const cJSON *tiles = cJSON_GetObjectItemCaseSensitive(o, "tiles"), *e;
    pthread_mutex_lock(&v->ops);
    /* What the browser plays changed (its software H.265 decoder came up,
     * or failed): see `stale` below. */
    int recodec = 0;
    if (cJSON_IsArray(codecs)) {
        unsigned b = 0;
        cJSON_ArrayForEach(e, codecs) if (cJSON_IsString(e)) {
            if (!strcmp(e->valuestring, "h264")) b |= codec_bit(VG_CODEC_H264);
            if (!strcmp(e->valuestring, "h265")) b |= codec_bit(VG_CODEC_H265);
        }
        recodec = b != v->codecs;
        v->codecs = b;
    }
    int asked[LIVE_TILES] = { 0 };
    cJSON_ArrayForEach(e, tiles)
    {
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(e, "id");
        const cJSON *cam = cJSON_GetObjectItemCaseSensitive(e, "camera");
        const cJSON *st = cJSON_GetObjectItemCaseSensitive(e, "stream");
        const cJSON *keys = cJSON_GetObjectItemCaseSensitive(e, "keys");
        /* Camera 0: the zero channel's stream (zero_stream.h), the
         * screen as the monitor has it, for whom the Console is. */
        if (!cJSON_IsNumber(id) || !cJSON_IsNumber(cam) || id->valueint < 0 || id->valueint >= LIVE_TILES ||
            cam->valueint < 0 || cam->valueint > CHANNEL_MAX || (!cam->valueint && !(v->perms & PERM_REMOTE)))
            continue;
        tile_t *t = &v->tiles[id->valueint];
        int ch = cam->valueint ? cam->valueint - 1 : STREAM_TAP_ZERO;
        int sub = ch != STREAM_TAP_ZERO && !(cJSON_IsString(st) && !strcmp(st->valuestring, "main"));
        asked[t->id] = 1;
        /* After a change of what the browser plays: a tile on the other
         * stream than asked for, or on a codec it no longer plays (its
         * software decoder failed), is opened again. */
        vg_codec_t now_c = VG_CODEC_NONE;
        int stale = recodec && t->tap &&
                    (t->cur_sub != t->sub ||
                     (stream_tap_info(t->ch, t->cur_sub, NULL, &now_c) == 0 && !(v->codecs & codec_bit(now_c))));
        int same = t->want && t->ch == ch && t->sub == sub && !stale;
        pthread_mutex_lock(&g_lock);
        t->keys_only = cJSON_IsTrue(keys);
        pthread_mutex_unlock(&g_lock);
        if (same && t->tap) continue;
        tile_close(v, t);
        t->want = 1;
        t->ch = ch;
        t->sub = sub;
        t->told[0] = 0;
        tile_open(v, t);
    }
    for (int i = 0; i < LIVE_TILES; ++i)
        if (!asked[i] && v->tiles[i].want) {
            tile_close(v, &v->tiles[i]);
            v->tiles[i].want = 0;
        }
    pthread_mutex_unlock(&v->ops);
}

/* ---- the writer -------------------------------------------------------------------------- */

static void put_le32(uint8_t *p, uint32_t x)
{
    p[0] = (uint8_t)x;
    p[1] = (uint8_t)(x >> 8);
    p[2] = (uint8_t)(x >> 16);
    p[3] = (uint8_t)(x >> 24);
}

static int send_bin(viewer_t *v, uint8_t *msg, size_t len, char kind, int tile, int key)
{
    msg[0] = (uint8_t)kind;
    msg[1] = (uint8_t)tile;
    msg[2] = (uint8_t)(key ? 1 : 0);
    msg[3] = 0;
    put_le32(msg + 4, ++v->msg_seq);
    return mg_websocket_write(v->conn, MG_WEBSOCKET_OPCODE_BINARY, (const char *)msg, len);
}

/* What of the block goes to the page. */
static void parts_of(const au_blk_t *b, parts_t *p)
{
    memset(p, 0, sizeof *p);
    for (uint32_t i = 0; i < b->n_nal; ++i) {
        const uint8_t *nal = b->data + b->nal[i].off;
        size_t len = b->nal[i].len;
        if (au_blk_unit_sample(b->codec, nal)) {
            p->len += 4 + len;
            continue;
        }
        int t = b->codec == VG_CODEC_H265 ? (nal[0] >> 1) & 0x3f : nal[0] & 0x1f;
        int ps = b->codec == VG_CODEC_H265 ? t >= 32 && t <= 34 : t == 7 || t == 8;
        if (ps && b->key && p->n_ps < 3) {
            p->ps[p->n_ps] = nal;
            p->ps_len[p->n_ps++] = len;
        }
    }
}

/* The sample: each unit after its length. */
static void sample_put(const au_blk_t *b, uint8_t *o)
{
    for (uint32_t i = 0; i < b->n_nal; ++i) {
        const uint8_t *nal = b->data + b->nal[i].off;
        uint32_t len = b->nal[i].len;
        if (!au_blk_unit_sample(b->codec, nal)) continue;
        o[0] = (uint8_t)(len >> 24);
        o[1] = (uint8_t)(len >> 16);
        o[2] = (uint8_t)(len >> 8);
        o[3] = (uint8_t)len;
        memcpy(o + 4, nal, len);
        o += 4 + len;
    }
}

/* FNV-1a over a keyframe's parameter sets, their lengths between them. */
static uint64_t ps_hash(const parts_t *p)
{
    uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < p->n_ps; ++i) {
        h = (h ^ p->ps_len[i]) * 1099511628211ull;
        for (size_t k = 0; k < p->ps_len[i]; ++k) h = (h ^ p->ps[i][k]) * 1099511628211ull;
    }
    return h;
}

/* The parameter sets of a keyframe changed (or came first): a new init
 * segment, and the page starts the tile's player again. -1: the
 * connection failed; 0: sent; 1: not playable here (told). */
static int send_init(viewer_t *v, tile_t *t, wtile_t *w, const item_t *it, const parts_t *p)
{
    mp4_track_t tr = { .codec = it->codec, .width = it->width, .height = it->height, .n_ps = p->n_ps };
    for (int i = 0; i < p->n_ps; ++i) {
        tr.ps[i] = p->ps[i];
        tr.ps_len[i] = p->ps_len[i];
    }
    if (!(v->codecs & codec_bit(it->codec))) return 1;
    char codecs[64];
    mp4_buf_t b = { 0 };
    mp4_put(&b, "\0\0\0\0\0\0\0\0", HDR);
    if (mp4_codec_string(&tr, codecs, sizeof codecs) < 0 || mp4_init(&b, &tr, -1, 0) < 0 || b.err) {
        mp4_buf_free(&b);
        ++t->bad;
        return 2;
    }
    w->inited = 1;
    w->codec = it->codec;
    w->ps_hash = ps_hash(p);
    w->seq = 0;
    w->tfdt = 0;
    w->have_last = 0;
    w->reorders = it->reorder > 0;
    if (w->reorders) live_order_start(&w->order, it->reorder, 0, w->last_dur * 100ll / 9);
    channel_status_t cs;
    memset(&cs, 0, sizeof cs);
    if (t->ch == STREAM_TAP_ZERO) snprintf(cs.name, sizeof cs.name, "Zero channel");
    else channels_status(t->ch, &cs);
    char name[sizeof cs.name * 2 + 8] = "";
    for (size_t i = 0, n = 0; cs.name[i] && n + 7 < sizeof name; ++i) {
        unsigned char c = (unsigned char)cs.name[i];
        if (c == '"' || c == '\\') name[n++] = '\\';
        if (c >= 0x20) name[n++] = (char)c;
        name[n] = 0;
    }
    int rc = web_ws_text(v->conn,
                         "{\"type\":\"track\",\"id\":%d,\"camera\":%d,\"stream\":\"%s\",\"codec\":\"%s\","
                         "\"codecs\":\"%s\",\"width\":%u,\"height\":%u,\"name\":\"%s\"}",
                         t->id, cam_no(t->ch), t->cur_sub ? "sub" : "main", codec_word(it->codec), codecs, it->width,
                         it->height, name);
    if (rc > 0) rc = send_bin(v, b.p, b.len, 'I', t->id, 1);
    mp4_buf_free(&b);
    t->told[0] = 0;
    return rc > 0 ? 0 : -1;
}

static int ps_changed(const wtile_t *w, const item_t *it, const parts_t *p)
{
    return !w->inited || w->codec != it->codec || w->ps_hash != ps_hash(p);
}

/* One AU out: -1 when the connection failed. */
static int send_item(viewer_t *v, item_t *it)
{
    tile_t *t = &v->tiles[it->tile];
    wtile_t *w = &v->w[it->tile];
    pthread_mutex_lock(&g_lock);
    unsigned cur = t->gen;
    pthread_mutex_unlock(&g_lock);
    if (it->gen != cur) return 0;               /* the tile shows something else now */
    if (w->gen != cur) {
        memset(w, 0, sizeof *w);
        w->gen = cur;
    }
    parts_t p;
    parts_of(it->blk, &p);
    if (!p.len) return 0;
    if (it->key && p.n_ps && ps_changed(w, it, &p)) {
        int rc = send_init(v, t, w, it, &p);
        if (rc < 0) return -1;
        if (rc == 1) {
            /* Learnt only now (the stream's codec was not known when the
             * tile opened): close it and open it again, which picks the
             * other stream or says why not. */
            pthread_mutex_lock(&v->ops);
            tile_close(v, t);
            tile_open(v, t);
            pthread_mutex_unlock(&v->ops);
            return 0;
        }
        if (rc) return 0;
    }
    if (!w->inited) return 0;
    /* Durations from the camera's clock, one sample behind: this one
     * lasts what the last gap was. Gapless decode times (their sum), so
     * a dropped run of pictures is no hole the player stops at. */
    uint32_t dur = w->last_dur ? w->last_dur : 3600;        /* 40 ms until known */
    int64_t d = w->have_last ? (int64_t)(it->t_us - w->last_us) : 0;
    if (!w->reorders && d < 0 && d >= -1000000) {
        /* Shown before the picture sent last: B-frames the SPS did not
         * announce. The last one was sent too early, its B-frames go
         * between the one before it and its right time. */
        w->reorders = 1;
        live_order_resume(&w->order, w->last_us, w->tfdt - w->last_dur, w->last_pts, w->pace * 100ll / 9);
    }
    mp4_sample_t s = { .size = (uint32_t)p.len, .flags = it->key ? MP4_SYNC : MP4_NON_SYNC };
    if (w->reorders) {
        live_time_t lt;
        live_order_next(&w->order, it->t_us, &lt);
        w->tfdt = lt.dts;
        s.cts = lt.cts;
        dur = lt.dur;
        /* Before the first picture: those a stream joined at an open GOP's
         * keyframe cannot decode, and a browser drops the rest with them. */
        if ((int64_t)lt.dts + lt.cts < 0) return 0;
    } else {
        if (d >= 1000 && d <= 1000000) dur = (uint32_t)(d * 9 / 100);
        w->pace = w->last_dur;
        w->last_pts = w->have_last ? w->tfdt - w->last_dur + dur : w->tfdt;
    }
    s.dur = dur;
    w->last_us = it->t_us;
    w->have_last = 1;
    w->last_dur = dur;
    size_t moof = mp4_moof_size(1, w->reorders), head = HDR + moof + 8;
    if (head + p.len > v->msg_cap) {
        free(v->msg);
        v->msg_cap = 0;
        v->msg = malloc(head + p.len);
        if (!v->msg) return -1;
        v->msg_cap = head + p.len;
    }
    uint8_t *m = v->msg;
    mp4_moof_build(m + HDR, ++w->seq, w->tfdt, &s, 1, w->reorders);
    w->tfdt += dur;
    uint8_t *mdat = m + HDR + moof;
    uint32_t ml = (uint32_t)(8 + p.len);
    mdat[0] = (uint8_t)(ml >> 24);
    mdat[1] = (uint8_t)(ml >> 16);
    mdat[2] = (uint8_t)(ml >> 8);
    mdat[3] = (uint8_t)ml;
    memcpy(mdat + 4, "mdat", 4);
    sample_put(it->blk, mdat + 8);
    int rc = send_bin(v, m, head + p.len, 'M', t->id, it->key);
    if (v->msg_cap > MSG_KEEP) {
        free(v->msg);                   /* a keyframe's: not kept for the small ones */
        v->msg = NULL;
        v->msg_cap = 0;
    }
    if (rc <= 0) return -1;
    w->bytes += head + p.len;
    ++w->frames;
    return 0;
}

static void send_stats(viewer_t *v, long long ms)
{
    char buf[256 + LIVE_TILES * 160];
    int n = snprintf(buf, sizeof buf, "{\"type\":\"stats\",\"queued\":%zu,\"queued_max\":%zu,\"tiles\":[", v->queued,
                     v->queued_max);
    int first = 1;
    for (int i = 0; i < LIVE_TILES && n < (int)sizeof buf - 160; ++i) {
        tile_t *t = &v->tiles[i];
        wtile_t *w = &v->w[i];
        if (!t->want) continue;
        pthread_mutex_lock(&g_lock);
        int skipping = t->skipping;
        unsigned dropped = t->dropped;
        pthread_mutex_unlock(&g_lock);
        n += snprintf(buf + n, sizeof buf - (size_t)n,
                      "%s{\"id\":%d,\"kbps\":%.0f,\"fps\":%.1f,\"keys_only\":%s,\"dropped\":%u}", first ? "" : ",",
                      i, w->bytes * 8.0 / (double)ms, w->frames * 1000.0 / (double)ms,
                      skipping || t->keys_only ? "true" : "false", dropped);
        w->bytes = 0;
        w->frames = 0;
        first = 0;
    }
    n += snprintf(buf + n, sizeof buf - (size_t)n, "]}");
    mg_websocket_write(v->conn, MG_WEBSOCKET_OPCODE_TEXT, buf, (size_t)n);
    v->queued_max = v->queued;
}

static void *writer(void *arg)
{
    vg_thread_name("web-live");
    viewer_t *v = arg;
    /* Below the channel threads: a browser never slows the cameras. */
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 10);
    web_ws_text(v->conn, "{\"type\":\"hello\",\"user\":\"%s\",\"tiles\":%d}", v->user, LIVE_TILES);
    long long check_at = mono_ms(), stats_at = check_at;
    for (;;) {
        pthread_mutex_lock(&g_lock);
        while (!v->stop && !v->head) {
            if (vg_cond_wait_ms(&g_cond, &g_lock, 250) != 0) break;
        }
        item_t *it = v->stop ? NULL : v->head;
        if (it) {
            v->head = it->next;
            if (!v->head) v->tail = NULL;
            v->queued -= it->blk->size;
        }
        int stop = v->stop;
        pthread_mutex_unlock(&g_lock);
        if (stop) {
            item_free(it);
            break;
        }
        int rc = it ? send_item(v, it) : 0;
        item_free(it);
        if (rc < 0) break;
        long long now = mono_ms();
        if (now - check_at >= 1000) {
            check_at = now;
            config_web_t cfg = web_config(NULL);
            if (!cfg.enabled || !cfg.viewers_max) {
                web_ws_text(v->conn, "{\"type\":\"error\",\"message\":\"the live view in browsers was turned off\"}");
                break;
            }
            if (!web_session_alive(v->tok)) {
                vg_log("web: %s's session ended; live view closed", v->user);
                web_ws_text(v->conn, "{\"type\":\"error\",\"message\":\"the session ended: log in again\"}");
                break;
            }
            /* tiles whose camera was not there yet; and the screen's
             * stream when it stopped (switched off, its encoder failed):
             * unlike a camera's session it does not come back by itself,
             * so its tile is closed and reopened, which tells the viewer
             * (the Console goes back to its pictures) rather than leaving
             * it on the last picture. */
            pthread_mutex_lock(&v->ops);
            for (int i = 0; i < LIVE_TILES; ++i) {
                tile_t *t = &v->tiles[i];
                if (t->tap && t->ch == STREAM_TAP_ZERO && !stream_tap_exists(STREAM_TAP_ZERO, 0)) tile_close(v, t);
                /* opened before the screen's stream had a picture: once its
                 * codec is one this browser cannot play (MJPEG), closed and
                 * opened again, which tells the viewer why */
                vg_codec_t zc;
                if (t->tap && t->ch == STREAM_TAP_ZERO && stream_tap_info(STREAM_TAP_ZERO, 0, NULL, &zc) == 0 &&
                    !(v->codecs & codec_bit(zc)))
                    tile_close(v, t);
                /* A tile opened before its streams were known: the one it
                 * should show now (the sub-stream giving video at last, or
                 * the main one where the sub-stream gives none). */
                int other, asked;
                if (t->tap && t->ch != STREAM_TAP_ZERO && stream_for(v, t, &other, &asked) == !t->cur_sub)
                    tile_close(v, t);
                if (t->want && !t->tap) tile_open(v, t);
            }
            pthread_mutex_unlock(&v->ops);
        }
        if (now - stats_at >= STATS_MS) {
            send_stats(v, now - stats_at);
            stats_at = now;
        }
    }
    mg_websocket_write(v->conn, MG_WEBSOCKET_OPCODE_CONNECTION_CLOSE, "", 0);
    return NULL;
}

/* ---- the WebSocket ------------------------------------------------------------------------ */

static int ws_connect(const struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;
    const char *addr = mg_get_request_info(conn)->remote_addr;
    char user[USERS_NAME_MAX], tok[65];
    unsigned perms = 0;
    config_web_t cfg = web_config(NULL);
    if (!cfg.enabled) {
        web_refuse(conn, 503, "the web interface is turned off\n");
        return 1;
    }
    if (!web_session(conn, user, sizeof user, &perms, tok)) {
        web_refuse(conn, 401, "log in first\n");
        return 1;
    }
    if (!(perms & PERM_LIVE)) {
        web_refuse(conn, 403, "needs the live permission\n");
        return 1;
    }
    if (!web_origin_ok(conn)) {
        vg_log("web: live view from %s refused: Origin %s is not this host", addr, mg_get_header(conn, "Origin"));
        web_refuse(conn, 403, "not from this host's page\n");
        return 1;
    }
    viewer_t *v = NULL;
    int n = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < LIVE_MAX; ++i) n += g_v[i].conn || g_v[i].reserved || g_v[i].thread_up;
    for (int i = 0; i < LIVE_MAX && !v && n < cfg.viewers_max; ++i)
        if (!g_v[i].conn && !g_v[i].reserved && !g_v[i].thread_up) v = &g_v[i];
    if (v) {
        v->reserved = conn;
        snprintf(v->user, sizeof v->user, "%s", user);
        snprintf(v->addr, sizeof v->addr, "%s", addr);
        snprintf(v->tok, sizeof v->tok, "%s", tok);
        v->perms = perms;
    }
    pthread_mutex_unlock(&g_lock);
    if (!v) {
        vg_log("web: live view for %s at %s refused: %d browsers already (web.viewers_max)", user, addr, n);
        web_refuse(conn, 503, "too many browsers with the live view\n");
        return 1;
    }
    return 0;
}

static void ws_ready(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;
    api_qos_conn(conn, QOS_VIDEO);
    /* What the kernel holds for a browser is bounded too (Linux would let
     * it grow to megabytes): a slow one then backs up into our queue,
     * where pictures are dropped up to a keyframe, not into seconds of
     * delay in the socket. Enough for 8 Mbit/s over 200 ms. */
    const struct mg_request_info *ri = mg_get_request_info(conn);
    int fd = qos_find_peer(ri->server_port, ri->remote_addr, ri->remote_port), sb = LIVE_SNDBUF;
    if (fd >= 0) setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sb, sizeof sb);
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < LIVE_MAX; ++i) {
        viewer_t *v = &g_v[i];
        if (v->reserved != conn) continue;
        v->reserved = NULL;
        v->conn = conn;
        v->stop = 0;
        v->codecs = codec_bit(VG_CODEC_H264);
        for (int k = 0; k < LIVE_TILES; ++k) {
            memset(&v->tiles[k], 0, sizeof v->tiles[k]);
            memset(&v->w[k], 0, sizeof v->w[k]);
            v->tiles[k].v = v;
            v->tiles[k].id = k;
        }
        v->thread_up = pthread_create(&v->thread, NULL, writer, v) == 0;
        if (v->thread_up) {
            vg_log("web: live view to %s at %s", v->user, v->addr);
            /* Every stream's GOP kept while a browser watches, room
             * permitting, so a tile opened or enlarged starts at once. */
            stream_tap_standby(1);
        } else {
            vg_log("web: cannot start a thread for %s's live view", v->user);
        }
        break;
    }
    pthread_mutex_unlock(&g_lock);
}

static viewer_t *viewer_of(const struct mg_connection *conn)
{
    for (int i = 0; i < LIVE_MAX; ++i)
        if (g_v[i].conn == conn) return &g_v[i];
    return NULL;
}

static int ws_data(struct mg_connection *conn, int bits, char *data, size_t len, void *cbdata)
{
    (void)cbdata;
    int op = bits & 0x0f;
    if (op == MG_WEBSOCKET_OPCODE_CONNECTION_CLOSE) return 0;
    if (op != MG_WEBSOCKET_OPCODE_TEXT || len > 4096) return 1;
    pthread_mutex_lock(&g_lock);
    viewer_t *v = viewer_of(conn);
    int up = v && v->thread_up && !v->stop;
    pthread_mutex_unlock(&g_lock);
    if (!up) return 1;
    cJSON *o = cJSON_ParseWithLength(data, len);
    const cJSON *t = cJSON_GetObjectItemCaseSensitive(o, "t");
    if (cJSON_IsString(t)) {
        if (!strcmp(t->valuestring, "play")) {
            play(v, o);
        } else if (!strcmp(t->valuestring, "ping")) {
            const cJSON *c = cJSON_GetObjectItemCaseSensitive(o, "c");
            web_ws_text(conn, "{\"type\":\"pong\",\"c\":%.3f}", cJSON_IsNumber(c) ? c->valuedouble : 0.0);
        }
    }
    cJSON_Delete(o);
    return 1;
}

static void viewer_end(viewer_t *v)
{
    pthread_mutex_lock(&g_lock);
    v->stop = 1;
    pthread_cond_broadcast(&g_cond);
    pthread_mutex_unlock(&g_lock);
    if (v->thread_up) pthread_join(v->thread, NULL);
    pthread_mutex_lock(&v->ops);
    for (int i = 0; i < LIVE_TILES; ++i) {
        tile_close(v, &v->tiles[i]);
        v->tiles[i].want = 0;
    }
    pthread_mutex_unlock(&v->ops);
    pthread_mutex_lock(&g_lock);
    for (item_t *it = v->head, *nx; it; it = nx) {
        nx = it->next;
        item_free(it);
    }
    v->head = v->tail = NULL;
    v->queued = 0;
    free(v->msg);
    v->msg = NULL;
    v->msg_cap = 0;
    int was_up = v->thread_up;
    if (was_up) vg_log("web: live view to %s at %s closed", v->user, v->addr);
    v->thread_up = 0;
    v->conn = NULL;
    pthread_mutex_unlock(&g_lock);
    if (was_up) stream_tap_standby(0);
}

/* CivetWeb frees the connection after this returns: the writer goes
 * first (a write under way ends at its timeout, or at once on mg_stop),
 * then the taps. */
static void ws_close(const struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;
    pthread_mutex_lock(&g_lock);
    viewer_t *v = NULL;
    for (int i = 0; i < LIVE_MAX && !v; ++i) {
        if (g_v[i].reserved == conn) {
            g_v[i].reserved = NULL;
            pthread_mutex_unlock(&g_lock);
            return;
        }
        if (g_v[i].conn == conn) v = &g_v[i];
    }
    pthread_mutex_unlock(&g_lock);
    if (v) viewer_end(v);
}

static void init_locks(void)
{
    for (int i = 0; i < LIVE_MAX; ++i) pthread_mutex_init(&g_v[i].ops, NULL);
}

void web_live_mount(struct mg_context *ctx)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, init_locks);
    mg_set_websocket_handler(ctx, "/live", ws_connect, ws_ready, ws_data, ws_close, NULL);
}

/* After mg_stop every connection was closed (ws_close): nothing is left
 * but what a failed handshake may have reserved. */
void web_live_stop(void)
{
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < LIVE_MAX; ++i) g_v[i].reserved = NULL;
    pthread_mutex_unlock(&g_lock);
}
