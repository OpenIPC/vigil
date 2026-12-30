/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rtsp_server.c — the cameras' streams over RTSP (see rtsp_server.h).
 *
 * Each stream being served has a tap (stream_tap.h) and a ring of RTP
 * packets (their headers, and where in the camera's access unit, which
 * every viewer shares, the rest is), written by the camera's session
 * thread: an AU is packetized
 * there once (RFC 6184 FU-A, RFC 7798 FU; the zero channel's MJPEG on a
 * platform that encodes nothing else, RFC 2435), whatever the number of
 * clients, with one sequence number and SSRC per stream. A client is a
 * position in that ring; the server thread copies the packets from its
 * position into the client's output (framed for interleaved TCP, or sent
 * as UDP datagrams) as fast as the client takes them. A client the ring
 * overtakes (it stopped reading, or its link is slower than the camera)
 * has lost packets anyway: it skips to the next keyframe, and its RTP
 * sequence numbers show the gap.
 *
 * A new client starts at the newest keyframe in the ring; on a stream
 * not yet served, the tap hands over the camera's GOP so far first, so
 * the picture is there at once either way.
 *
 * The camera's sound, when it has some (stream_tap_open_av), is a second
 * track (trackID=1) in the same ring: each frame packetized once too
 * (G.711 as it is, AAC per RFC 3640 AAC-hbr, Opus per RFC 7587) between
 * the video's packets, in the order they came, so a client starting at a
 * keyframe gets the sound from there. A client that did not set the track
 * up skips its packets.
 *
 * The RTSP part is what VMSs and players use: OPTIONS, DESCRIBE, SETUP,
 * PLAY, PAUSE, TEARDOWN, GET_PARAMETER/SET_PARAMETER as keepalives; one
 * session (the video track, and the audio track if asked for) per
 * connection, ended with it.
 *
 * A recording (a URL with start=, /playback/...) is a session of its own
 * stream: a ring filled by a player thread (rtsp_play.c) that waits for
 * room instead of being overtaken. Its DESCRIBE waits for the player to
 * find the format and its PLAY for the player to start, the request kept
 * meanwhile (conn_pending): this thread never reads the disk.
 */
#define _DEFAULT_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "audio_fmt.h"
#include "auth.h"
#include "cJSON.h"
#include "channel.h"
#include "au_blk.h"
#include "mem_budget.h"
#include "config.h"
#include "events.h"
#include "log.h"
#include "logs.h"
#include "md5.h"
#include "vg_qos.h"
#include "jpeg_std.h"
#include "rtsp_int.h"
#include "rtsp_server.h"
#include "sha1.h"
#include "stream_tap.h"
#include "users.h"
#include "view_mem.h"
#include "vg_random.h"
#include "vg_thread.h"

/* Connections, one a stream: every camera's main and sub-stream to two
 * clients at once. Sessions have no limit of their own (unless
 * rtsp_server.clients_max sets one); this one keeps the process its file
 * descriptors, which the recordings need first. */
#define CONN_MAX        160
#define IN_CAP          4096        /* a request with its headers */
#define OUT_CAP         (64u << 10) /* a client's output, replies and packets */
#define OUT_REPLY       4096        /* of it kept for replies */
#define SNDBUF          (96 << 10)  /* a live client's socket, doubled by the kernel (as netip_srv.c) */
#define SNDBUF_ALL      (16 * SNDBUF)
#define SNDBUF_MIN      (24 << 10)
#define PLAY_MIN        8           /* recordings played at once, on the smallest board */
#define RTP_PAYLOAD     RS_RTP_PAYLOAD
/* A live stream's ring holds its packets' headers and references to the
 * camera's access units, which every viewer shares (view_mem.h), not the
 * pictures: a GOP for the next client to start from, and how far a client
 * may fall behind before it skips. RING_*: the headers' room, doubled at
 * a keyframe when the GOP before did not fit; HELD_*: the pictures kept,
 * at most (an 8 Mbit/s main stream with a 4 s GOP is 4 MiB). While the
 * viewers' memory is short, only what a client has not taken is kept. */
#define RING_MAIN       (64u << 10)
#define RING_MAIN_MAX   (512u << 10)
#define RING_SUB        (32u << 10)
#define RING_SUB_MAX    (256u << 10)
#define HELD_MAIN       (4u << 20)
#define HELD_SUB        (1u << 20)
/* UDP has no flow control: a GOP sent at once to a new client overflows
 * socket buffers on the way, so a UDP client gets at most this much a
 * turn, turns UDP_TURN_MS apart while it is behind (about 64 Mbit/s). */
#define UDP_TURN        (32u << 10)
#define UDP_TURN_MS     4
#define SESSION_SECS    60          /* RTP/UDP without a request or RTCP for this long: gone */
#define IDLE_SECS       60          /* a connection without a session */
#define STALL_SECS      20          /* a TCP client that takes no data */
#define LINGER_SECS     10          /* a stream nobody watches stays tapped (a client back at once) */
#define SR_SECS         5           /* RTCP sender reports */
#define UDP_PORT_FIRST  6970
#define FAIL_ADDRS      16
#define FAIL_FREE       5           /* failed logins in a row before an address waits */
#define LOCKOUT_MAX     300
#define PT              96
#define PT_JPEG         26          /* RFC 3551's static JPEG */
#define PT_AUDIO        97          /* AAC, Opus, G.711 other than 8 kHz mono */

/* Ring records: [len lo, len hi, flags, 0] + an RTP packet, padded to 4
 * bytes; len 0 marks the rest of the ring unused (the next record is at
 * its start). */
enum { R_AU = 1, R_KEY = 2, R_AUDIO = 4, R_REF = 8, R_END = 16 };
/* A record with R_REF: the packet's headers, then this, where the rest of
 * the packet is. R_END: the access unit's last, which holds its block. */
typedef struct {
    const au_blk_t *blk;
    const uint8_t  *data;
    size_t          len;
} rs_ref_t;
/* The UDP loop's framing: a record's length, its top bit for audio. */
#define UDP_AUDIO       0x8000u
#define REC_SIZE(len)   ((4 + (size_t)(len) + 3) & ~(size_t)3)


typedef struct {
    int             fd;
    char            addr[48];
    struct sockaddr_in peer;
    uint8_t         in[IN_CAP];
    size_t          in_len;
    uint8_t        *out;
    size_t          out_off, out_len;
    time_t          last_rx, last_progress, since;
    char            nonce[33];
    int             authed;
    char            user[USERS_NAME_MAX];
    int             close_after;    /* when the output is out */
    /* The session. */
    char            session[17];
    rs_stream_t    *st;
    int             ch, sub;
    int             playing;
    int             tcp;
    int             ich;            /* interleaved channel of RTP (RTCP: + 1) */
    uint16_t        cport, cport_rtcp;
    /* The audio track, when set up: its channel or ports. */
    int             video;          /* the video track was set up */
    int             audio;
    int             aich;
    uint16_t        acport, acport_rtcp;
    uint32_t        apkts, aoctets;
    uint64_t        pos;
    int             wait_key;
    uint64_t        wait_from;
    uint32_t        pkts, octets, last_ts;
    time_t          sr_at, play_at;
    uint64_t        pend_at;        /* VIGIL_DEBUG: when the request began to wait (monotonic us) */
    unsigned        drops;
    uint64_t        bytes;
    unsigned        perms;          /* the logged-in user's (users.h) */
    /* Playing a recording (rtsp_play.c): its player, and the URL it was
     * made for. A request that waits for the player (the format for a
     * DESCRIBE, the start of a PLAY) is kept in `pend` and handled again
     * when the player has its answer; the requests after it wait. */
    rs_play_t      *play;
    uint64_t        play_origin;    /* npt 0: the URL's start (or the oldest recording) */
    uint64_t        play_end;       /* the URL's end (0: none) */
    int             onvif;          /* Require: onvif-replay */
    int             pending;        /* a request waits: 1 its format, 2 its PLAY's start */
    int             range_clock;    /* the PLAY's answer in clock= (else npt=) */
    uint64_t        play_start;     /* the URL's start (0: none) */
    char           *pend;
    char            pend_url[512], pend_cseq[16];
    rs_play_req_t   preq;
    int             bye_sent;
} rs_conn_t;

typedef struct {
    char   addr[48];
    int    fails;
    time_t locked_until, last;
} rs_fail_t;

static rs_stream_t     g_streams[STREAM_TAP_SLOTS * 2];
static rs_conn_t      *g_conns[CONN_MAX];
static rs_fail_t       g_fails[FAIL_ADDRS];
static pthread_t       g_thread;
static int             g_up;
static volatile int    g_stop;
static int             g_lfd = -1, g_udp[2] = { -1, -1 }, g_wake[2] = { -1, -1 };
static int             g_udp_port;
static atomic_int      g_wake_pending;
static int             g_port, g_enabled;          /* what runs */
static int             g_auth = 1, g_max;          /* read as the configuration changes; g_max 0: no limit */
static unsigned        g_cfg_gen;
static uint8_t         g_udp_buf[UDP_TURN];
static int             g_behind;   /* a UDP client has more to send now */

static time_t mono(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

static uint64_t mono_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static void wake(void)
{
    if (!atomic_exchange(&g_wake_pending, 1) && g_wake[1] >= 0) {
        ssize_t r = write(g_wake[1], "", 1);
        (void)r;
    }
}

static void put16(uint8_t *p, unsigned v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

/* The audio track's payload type: RFC 3551's static ones for G.711 at
 * 8 kHz mono, else a dynamic one. */
static int audio_pt(const vg_audio_info_t *ai)
{
    if ((ai->codec == VG_AUDIO_PCMA || ai->codec == VG_AUDIO_PCMU) && ai->rate == 8000 && ai->channels == 1)
        return ai->codec == VG_AUDIO_PCMA ? 8 : 0;
    return PT_AUDIO;
}

/* ---- the ring and the packetizer (session threads, under st->lock) ----------- */

/* The oldest record goes, and with an access unit's last its block. */
static void ring_drop(rs_stream_t *st)
{
    size_t phys = (size_t)(st->tail % st->size);
    const uint8_t *r = st->ring + phys;
    size_t len = r[0] | (size_t)r[1] << 8;
    if (len && (r[2] & R_REF) && (r[2] & R_END)) {
        rs_ref_t f;
        memcpy(&f, r + 4 + len - sizeof f, sizeof f);
        st->held -= f.blk->size;
        view_mem_give(f.blk);
    }
    st->tail += len ? REC_SIZE(len) : st->size - phys;
}

/* Make room for `n` more bytes at head: the oldest records go. */
static void ring_room(rs_stream_t *st, size_t n)
{
    while (st->head + n - st->tail > st->size) ring_drop(st);
    if (st->have_key && st->key < st->tail) st->tight = 1;
}

/* All of it let go. */
static void ring_empty(rs_stream_t *st)
{
    while (st->tail < st->head) ring_drop(st);
}

/* After an access unit: the oldest go while the stream holds more than it
 * may, or, the viewers' memory short, what every client has taken, and
 * past the stream's part of it what the slowest has not. The newest
 * stays. */
static void ring_trim(rs_stream_t *st)
{
    size_t cap = st->sub ? HELD_SUB : HELD_MAIN;
    int low = view_mem_short();
    size_t part = low ? view_mem_share() : 0;
    while (st->tail < st->au_at) {
        if (st->held <= cap && (!low || (st->tail >= st->taken && st->held <= part))) break;
        ring_drop(st);
        if (low) low = view_mem_short();
    }
}

/* A record of `pkt` bytes at head; its virtual offset in *at. */
static uint8_t *ring_put(rs_stream_t *st, size_t pkt, unsigned flags, uint64_t *at)
{
    size_t need = REC_SIZE(pkt), phys = (size_t)(st->head % st->size);
    if (phys + need > st->size) {
        size_t skip = st->size - phys;
        ring_room(st, skip);
        st->ring[phys] = st->ring[phys + 1] = 0;
        st->head += skip;
        phys = 0;
    }
    ring_room(st, need);
    uint8_t *r = st->ring + phys;
    r[0] = (uint8_t)pkt;
    r[1] = (uint8_t)(pkt >> 8);
    r[2] = (uint8_t)flags;
    r[3] = 0;
    *at = st->head;
    st->head += need;
    return r + 4;
}

/* At a keyframe: when the GOP before it did not fit (its keyframe was
 * overwritten), a ring twice the size, starting with this keyframe. The
 * clients' positions are all before it: they go on from it. */
static void ring_fit(rs_stream_t *st)
{
    size_t cap = st->sub ? RING_SUB_MAX : RING_MAIN_MAX;
    int tight = st->tight;                      /* not: let go to save memory (ring_trim) */
    st->tight = 0;
    if (!tight || !st->have_key || st->key >= st->tail || st->size >= cap) return;
    size_t size = st->size * 2 < cap ? st->size * 2 : cap;
    uint8_t *ring = malloc(size);
    if (!ring) return;
    ring_empty(st);
    free(st->ring);
    st->ring = ring;
    st->moved_from = st->head;
    st->head = st->tail = st->moved_to = (st->head + size - 1) / size * size;
    st->size = size;
    st->have_key = 0;
}

/* One RTP packet: the header extension `ext` (RS_EXT_LEN bytes, or NULL),
 * `pre` (a FU's headers), then `data`. */
static void rtp_put(rs_stream_t *st, uint32_t ts, int marker, unsigned flags, const uint8_t *ext, const uint8_t *pre,
                    size_t pre_len, const uint8_t *data, size_t len)
{
    uint64_t at;
    size_t xl = ext ? RS_EXT_LEN : 0;
    int audio = (flags & R_AUDIO) != 0;
    const rs_ref_t ref = { st->blk, data, len };
    int by_ref = st->blk && !audio;             /* a camera's picture: where it is, not a copy */
    uint8_t *p = ring_put(st, 12 + xl + pre_len + (by_ref ? sizeof ref : len), flags | (by_ref ? R_REF : 0), &at);
    if (by_ref) st->last = p - 4;
    p[0] = ext ? 0x90 : 0x80;
    p[1] = (uint8_t)((marker ? 0x80 : 0) | (audio ? audio_pt(&st->ai) : st->codec == VG_CODEC_MJPEG ? PT_JPEG : PT));
    put16(p + 2, audio ? st->aseq++ : st->seq++);
    put32(p + 4, ts);
    put32(p + 8, audio ? st->assrc : st->ssrc);
    if (ext) memcpy(p + 12, ext, xl);
    if (pre_len) memcpy(p + 12 + xl, pre, pre_len);    /* a whole NAL unit: no FU headers, pre NULL */
    if (by_ref) memcpy(p + 12 + xl + pre_len, &ref, sizeof ref);
    else if (len) memcpy(p + 12 + xl + pre_len, data, len);
    if (flags & R_KEY) {
        st->key = at;
        st->have_key = 1;
    }
}

/* One NAL unit (no start code): as it is, or in fragments. *ext goes in
 * the first packet (and is used up). */
static void nal_put(rs_stream_t *st, uint32_t ts, int marker, unsigned *flags, const uint8_t **ext,
                    const uint8_t *nal, size_t len)
{
    if (len <= RTP_PAYLOAD) {
        rtp_put(st, ts, marker, *flags, *ext, NULL, 0, nal, len);
        *flags = 0;
        *ext = NULL;
        return;
    }
    uint8_t pre[3];
    size_t hl, skip;
    if (st->codec == VG_CODEC_H265) {           /* RFC 7798 4.4.3: PayloadHdr type 49, FU header */
        pre[0] = (uint8_t)((nal[0] & 0x81) | 49 << 1);
        pre[1] = nal[1];
        pre[2] = (nal[0] >> 1) & 0x3f;
        hl = 3;
        skip = 2;
    } else {                                    /* RFC 6184 5.8: FU-A */
        pre[0] = (uint8_t)((nal[0] & 0xe0) | 28);
        pre[1] = nal[0] & 0x1f;
        hl = 2;
        skip = 1;
    }
    uint8_t type = pre[hl - 1];
    const uint8_t *p = nal + skip;
    size_t left = len - skip, chunk = RTP_PAYLOAD - hl;
    int first = 1;
    while (left) {
        size_t n = left < chunk ? left : chunk;
        int last = n == left;
        pre[hl - 1] = (uint8_t)(type | (first ? 0x80 : 0) | (last ? 0x40 : 0));
        rtp_put(st, ts, marker && last, *flags, *ext, pre, hl, p, n);
        *flags = 0;
        *ext = NULL;
        p += n;
        left -= n;
        first = 0;
    }
}

/* The byte after the next start code at or after i, or len. */
static size_t after_sc(const uint8_t *b, size_t len, size_t i)
{
    while (i + 3 <= len) {
        if (b[i + 2] > 1) i += 3;
        else if (b[i + 2] == 1 && b[i] == 0 && b[i + 1] == 0) return i + 3;
        else ++i;
    }
    return len;
}

/* The AU's RTP timestamp: 90 kHz from its pts, going on smoothly over a
 * jump (a reconnect, a camera whose clock restarts). */
static uint32_t rtp_ts(rs_stream_t *st, const vg_au_t *au)
{
    uint64_t now = mono_us(), p = au->pts_us ? au->pts_us : now;
    if (!st->have_ts) {
        st->have_ts = 1;
        st->pts_ref = p;
        st->ts_ref = st->ssrc * 2654435761u;
    } else if (p < st->last_pts || p - st->last_pts > 10000000u) {
        st->ts_ref = st->last_ts + 3600;
        st->pts_ref = p;
    }
    st->last_pts = p;
    st->last_ts = st->ts_ref + (uint32_t)((p - st->pts_ref) * 9 / 100);
    st->last_at = now;
    return st->last_ts;
}

/* ---- RFC 2435: a JPEG picture as RTP/JPEG -------------------------------------- */

static unsigned be16(const uint8_t *p) { return (unsigned)p[0] << 8 | p[1]; }

int rs_jpeg_parse(const uint8_t *b, size_t len, jpeg_rtp_t *j)
{
    memset(j, 0, sizeof *j);
    if (len < 4 || b[0] != 0xFF || b[1] != 0xD8) return -1;
    size_t i = 2;
    int have_sof = 0;
    unsigned cid[3] = { 0 }, ytq = 0, ctq = 0;
    uint8_t q[4][64];
    int qset[4] = { 0 };
    while (i + 4 <= len) {
        if (b[i] != 0xFF) return -1;
        unsigned m = b[i + 1];
        if (m == 0xFF) {                        /* fill */
            ++i;
            continue;
        }
        if (m == 0xD8 || (m >= 0xD0 && m <= 0xD7)) {
            i += 2;
            continue;
        }
        unsigned seg = be16(b + i + 2);
        if (seg < 2 || i + 2 + seg > len) return -1;
        const uint8_t *d = b + i + 4;
        size_t dl = seg - 2;
        if (m == 0xC0) {                        /* SOF0: baseline, three components */
            if (dl < 6 + 3 * 3 || d[0] != 8 || d[5] != 3) return -1;
            j->h = be16(d + 1);
            j->w = be16(d + 3);
            for (int k = 0; k < 3; ++k) cid[k] = d[6 + 3 * k];
            unsigned ys = d[7], cbs = d[10], crs = d[13];
            if (cbs != 0x11 || crs != 0x11) return -1;
            if (ys == 0x21) j->type = 0;        /* 4:2:2 */
            else if (ys == 0x22) j->type = 1;   /* 4:2:0 */
            else return -1;
            /* RTP/JPEG carries one luma and one chroma table: Cb and Cr
             * must share theirs, whatever their numbers */
            ytq = d[8];
            ctq = d[11];
            if (ytq > 3 || ctq > 3 || d[14] != ctq) return -1;
            have_sof = 1;
        } else if (m == 0xC1 || m == 0xC2 || m == 0xC3 || (m >= 0xC5 && m <= 0xCF && m != 0xC8 && m != 0xCC)) {
            return -1;                          /* not baseline */
        } else if (m == 0xDB) {                 /* DQT: 8-bit tables */
            size_t k = 0;
            while (k + 65 <= dl) {
                unsigned pq = d[k] >> 4, tq = d[k] & 15;
                if (pq || tq > 3) return -1;
                memcpy(q[tq], d + k + 1, 64);
                qset[tq] = 1;
                k += 65;
            }
        } else if (m == 0xC4) {                 /* DHT: the receiver knows only the standard ones */
            size_t k = 0;
            while (k + 17 <= dl) {
                size_t n = 0;
                for (int l = 0; l < 16; ++l) n += d[k + 1 + l];
                if (k + 17 + n > dl || !jpeg_std_table(d[k] >> 4, d[k] & 15, d + k + 1, d + k + 17, n)) return -1;
                k += 17 + n;
            }
        } else if (m == 0xDD) {                 /* DRI */
            if (dl < 2) return -1;
            j->dri = be16(d);
        } else if (m == 0xDA) {                 /* SOS: one scan of the three, in order, all of it */
            if (!have_sof || dl < 1 + 3 * 2 + 3 || d[0] != 3) return -1;
            for (int k = 0; k < 3; ++k) {
                unsigned tables = d[2 + 2 * k];   /* DC << 4 | AC: luma 0, chroma 1, as the receiver has them */
                if (d[1 + 2 * k] != cid[k] || tables != (k ? 0x11u : 0x00u)) return -1;
            }
            const uint8_t *ss = d + 1 + 3 * 2;
            if (ss[0] != 0 || ss[1] != 63 || ss[2] != 0) return -1;
            /* the entropy-coded data, to the EOI: only stuffed bytes and
             * restart markers in it (another marker: a second scan) */
            size_t s0 = i + 2 + seg, e = s0;
            for (;;) {
                if (e + 1 >= len) return -1;
                if (b[e] == 0xFF && b[e + 1] == 0xFF) {     /* fill before a marker */
                    ++e;
                    continue;
                }
                if (b[e] == 0xFF && b[e + 1] != 0x00 && !(b[e + 1] >= 0xD0 && b[e + 1] <= 0xD7)) {
                    if (b[e + 1] != 0xD9) return -1;
                    break;
                }
                e += b[e] == 0xFF ? 2 : 1;
            }
            j->scan = b + s0;
            j->scan_len = e - s0;
            /* the fill before the EOI is no part of it (a 0xFF of the
             * data itself is always followed by its stuffed 0x00) */
            while (j->scan_len && j->scan[j->scan_len - 1] == 0xFF) --j->scan_len;
            break;
        }
        i += 2 + seg;
    }
    if (!have_sof || !j->scan || !qset[ytq] || !qset[ctq]) return -1;
    if (!j->w || !j->h || j->w > 2040 || j->h > 2040 || (j->w & 7) || (j->h & 7)) return -1;
    memcpy(j->qt, q[ytq], 64);
    memcpy(j->qt + 64, q[ctq], 64);
    j->qt_len = 128;
    return 0;
}

/* One picture: the scan in fragments, each with the RTP/JPEG header (and
 * the restart marker header with a restart interval), the first with the
 * tables (Q 255: in-band). */
static void jpeg_put(rs_stream_t *st, uint32_t ts, int key, const uint8_t *b, size_t len, const uint8_t *ext)
{
    jpeg_rtp_t j;
    if (rs_jpeg_parse(b, len, &j) < 0) {
        static atomic_int told;
        if (!atomic_exchange(&told, 1))
            vg_log("rtsp: a JPEG picture RTP/JPEG cannot carry (it takes baseline 4:2:0 or 4:2:2, one scan, "
                   "the standard Huffman tables, sizes in 8s up to 2040x2040): not sent");
        return;
    }
    unsigned flags = R_AU | (key ? R_KEY : 0);
    uint8_t pre[8 + 4 + 4 + 128];
    size_t off = 0;
    while (off < j.scan_len || !off) {
        size_t hl = 0;
        pre[hl++] = 0;                          /* type-specific */
        pre[hl++] = (uint8_t)(off >> 16);
        pre[hl++] = (uint8_t)(off >> 8);
        pre[hl++] = (uint8_t)off;
        pre[hl++] = (uint8_t)(j.type + (j.dri ? 64 : 0));
        pre[hl++] = 255;                        /* Q: tables in the packet */
        pre[hl++] = (uint8_t)(j.w / 8);
        pre[hl++] = (uint8_t)(j.h / 8);
        if (j.dri) {                            /* RFC 2435 3.1.7: F=1 L=1, count 0x3FFF */
            pre[hl++] = (uint8_t)(j.dri >> 8);
            pre[hl++] = (uint8_t)j.dri;
            pre[hl++] = 0xFF;
            pre[hl++] = 0xFF;
        }
        if (!off) {                             /* 3.1.8: MBZ, precision 0, length 128 */
            pre[hl++] = 0;
            pre[hl++] = 0;
            pre[hl++] = 0;
            pre[hl++] = (uint8_t)j.qt_len;
            memcpy(pre + hl, j.qt, j.qt_len);
            hl += j.qt_len;
        }
        size_t room = RTP_PAYLOAD - hl, n = j.scan_len - off < room ? j.scan_len - off : room;
        int last = off + n >= j.scan_len;
        rtp_put(st, ts, last, flags, ext, pre, hl, j.scan + off, n);
        flags = 0;
        ext = NULL;
        off += n;
        if (!n) break;
    }
}

void rs_put_video(rs_stream_t *st, uint32_t ts, int key, const uint8_t *b, size_t len, const uint8_t *ext)
{
    if (st->codec == VG_CODEC_MJPEG) {
        jpeg_put(st, ts, key, b, len, ext);
        return;
    }
    unsigned flags = R_AU | (key ? R_KEY : 0);
    const uint8_t *pend = NULL;
    size_t i = after_sc(b, len, 0), pend_len = 0;
    while (i < len) {
        size_t next = after_sc(b, len, i), end = next < len ? next - 3 : len;
        while (end > i && b[end - 1] == 0) --end;   /* a 4-byte start code's zero */
        if (end - i >= 2) {
            if (pend) nal_put(st, ts, 0, &flags, &ext, pend, pend_len);
            pend = b + i;
            pend_len = end - i;
        }
        i = next;
    }
    if (pend) nal_put(st, ts, 1, &flags, &ext, pend, pend_len);
}

size_t rs_room(size_t len)
{
    /* per packet a record header, RTP, the extension, a FU header and
     * padding; per NAL unit a packet more at most; a wrap of the ring
     * (recordings only: never MJPEG, the screen not being recorded) */
    return len + (len / (RTP_PAYLOAD - 3) + 64) * (4 + 12 + RS_EXT_LEN + 3 + 3) + REC_SIZE(12 + RS_EXT_LEN + RTP_PAYLOAD);
}

void rs_wake(void) { wake(); }

uint32_t rs_ssrc(void)
{
    uint8_t r[4];
    vg_random(r, sizeof r, VG_RAND_WEAK);   /* an SSRC only has to differ */
    return (uint32_t)r[0] << 24 ^ (uint32_t)r[1] << 16 ^ (uint32_t)r[2] << 8 ^ r[3];
}

/* Room for a picture in the viewers' memory: the stream's own older ones
 * go for it. -1: the others hold all of it, and the picture is left out,
 * as are those after it up to a keyframe that fits (the clients see a
 * pause, not a broken picture); without this a recorder's RTSP streams
 * could take what the NETIP clients and the browsers are to have. */
static int blk_hold(rs_stream_t *st, const au_blk_t *b, int key)
{
    if (!st->lost || key) {
        while (view_mem_take(b, 0, SIZE_MAX) < 0) {
            if (st->tail >= st->head) {
                st->lost = 1;
                return -1;
            }
            ring_drop(st);
        }
        st->lost = 0;
        st->held += b->size;
        return 0;
    }
    return -1;
}

static void on_au(void *user, const vg_au_t *au, const vg_stream_info_t *si, vg_codec_t codec)
{
    (void)si;
    rs_stream_t *st = user;
    pthread_mutex_lock(&st->lock);
    if (codec != st->codec) {
        st->codec_changed = 1;
    } else if (!au->blk || !blk_hold(st, au->blk, au->key)) {
        if (au->key) ring_fit(st);
        st->blk = au->blk;
        st->last = NULL;
        st->au_at = st->head;
        /* the block's bytes: the AU's own are the session's, gone after this call */
        rs_put_video(st, rtp_ts(st, au), au->key, st->blk ? st->blk->data : au->data, au->len, NULL);
        if (st->last) {
            st->last[2] |= R_END;
        } else if (st->blk) {                   /* nothing of it was sent */
            st->held -= st->blk->size;
            view_mem_give(st->blk);
        }
        st->blk = NULL;
        ring_trim(st);
    }
    pthread_mutex_unlock(&st->lock);
    wake();
}

/* The audio frame's RTP timestamp, at its rate from its pts, as rtp_ts. */
static uint32_t rtp_ts_audio(rs_stream_t *st, const vg_audio_t *a)
{
    uint64_t now = mono_us(), p = a->pts_us ? a->pts_us : now;
    unsigned rate = st->ai.rate;
    if (!st->a_have_ts) {
        st->a_have_ts = 1;
        st->a_pts_ref = p;
        st->a_ts_ref = st->assrc * 2654435761u;
    } else if (p < st->a_last_pts || p - st->a_last_pts > 10000000u) {
        st->a_ts_ref = st->a_last_ts + rate / 50;
        st->a_pts_ref = p;
    }
    st->a_last_pts = p;
    st->a_last_ts = st->a_ts_ref + (uint32_t)((p - st->a_pts_ref) * rate / 1000000u);
    st->a_last_at = now;
    return st->a_last_ts;
}

void rs_put_audio(rs_stream_t *st, uint32_t ts, const uint8_t *d, size_t len, const uint8_t *ext)
{
    if (st->ai.codec == VG_AUDIO_AAC) {
        /* RFC 3640 AAC-hbr: one 16-bit AU header (13-bit size, 3-bit
         * index), the AU after it; one larger than a packet goes in
         * parts, each with the same header (3.2.3). */
        uint8_t hdr[4] = { 0, 16, (uint8_t)(len >> 5), (uint8_t)(len << 3) };
        for (size_t off = 0; len < 8192 && off < len;) {
            size_t n = len - off < RTP_PAYLOAD - 4 ? len - off : RTP_PAYLOAD - 4;
            rtp_put(st, ts, off + n == len, R_AUDIO, ext, hdr, 4, d + off, n);
            off += n;
        }
    } else if (st->ai.codec == VG_AUDIO_OPUS) {
        if (len <= RTP_PAYLOAD) rtp_put(st, ts, 0, R_AUDIO, ext, NULL, 0, d, len);
    } else if (st->ai.channels) {
        /* G.711: whole sample frames to a packet, the timestamp on. */
        size_t step = RTP_PAYLOAD / st->ai.channels * st->ai.channels;
        for (size_t off = 0; off < len; off += step) {
            size_t n = len - off < step ? len - off : step;
            rtp_put(st, ts + (uint32_t)(off / st->ai.channels), 0, R_AUDIO, ext, NULL, 0, d + off, n);
        }
    }
}

static void on_audio(void *user, const vg_audio_t *a)
{
    rs_stream_t *st = user;
    pthread_mutex_lock(&st->lock);
    /* What the SDP said, or nothing: a camera that changed its sound gets
     * a new stream for the next client (stream_get). */
    if (st->ai.codec != VG_AUDIO_NONE && audio_info_same(&st->ai, a->info))
        rs_put_audio(st, rtp_ts_audio(st, a), a->data, a->len, NULL);
    pthread_mutex_unlock(&st->lock);
    wake();
}

/* A stream's number in the log: CH1.., CH0 the zero channel's screen. */
static int ch_no(int ch) { return ch == STREAM_TAP_ZERO ? 0 : ch + 1; }

/* ---- streams (server thread) ---------------------------------------------------- */

static rs_stream_t *stream_get(int ch, int sub, vg_codec_t codec, const vg_audio_info_t *ai)
{
    rs_stream_t *free_st = NULL;
    for (int i = 0; i < STREAM_TAP_SLOTS * 2; ++i) {
        rs_stream_t *st = &g_streams[i];
        if (st->used && st->ch == ch && st->sub == sub && !st->codec_changed && st->codec == codec &&
            audio_info_same(&st->ai, ai))
            return st;
        if (!st->used && !free_st) free_st = st;
    }
    if (!free_st) return NULL;
    rs_stream_t *st = free_st;
    size_t size = sub ? RING_SUB : RING_MAIN;
    uint8_t *ring = malloc(size);
    if (!ring) return NULL;
    pthread_mutex_lock(&st->lock);
    st->ring = ring;
    st->size = size;
    st->head = st->tail = st->key = st->moved_from = st->moved_to = 0;
    st->have_key = st->have_ts = st->codec_changed = 0;
    st->held = 0;
    st->tight = st->lost = 0;
    st->taken = st->au_at = 0;
    st->blk = NULL;
    st->ch = ch;
    st->sub = sub;
    st->codec = codec;
    uint8_t r[4];
    vg_random(r, sizeof r, VG_RAND_WEAK);   /* an SSRC only has to differ */
    st->ssrc = (uint32_t)r[0] << 24 ^ (uint32_t)r[1] << 16 ^ (uint32_t)r[2] << 8 ^ r[3] ^ (uint32_t)(ch * 2 + sub);
    st->seq = (uint16_t)(st->ssrc >> 7);
    st->ai = *ai;
    uint8_t ra[4];
    vg_random(ra, sizeof ra, VG_RAND_WEAK); /* the audio track's: its own */
    st->assrc = (uint32_t)ra[0] << 24 ^ (uint32_t)ra[1] << 16 ^ (uint32_t)ra[2] << 8 ^ ra[3];
    if (st->assrc == st->ssrc) st->assrc ^= 1;
    st->aseq = (uint16_t)(st->assrc >> 9);
    st->a_have_ts = 0;
    pthread_mutex_unlock(&st->lock);
    st->tap = stream_tap_open_av(ch, sub, on_au, ai->codec != VG_AUDIO_NONE ? on_audio : NULL, st);
    if (!st->tap) {
        free(ring);
        st->ring = NULL;
        return NULL;
    }
    view_mem_open();
    st->used = 1;
    st->clients = 0;
    st->idle_since = mono();
    return st;
}

static void stream_drop(rs_stream_t *st)
{
    stream_tap_close(st->tap);              /* on_au is not called after this */
    st->tap = NULL;
    ring_empty(st);
    view_mem_close();
    free(st->ring);
    st->ring = NULL;
    st->used = 0;
}

/* ---- connections ------------------------------------------------------------------- */

static int open_streams(void)
{
    int n = 0;
    for (int i = 0; i < STREAM_TAP_SLOTS * 2; ++i) n += g_streams[i].used;
    return n;
}

static int sessions(void)
{
    int n = 0;
    for (int i = 0; i < CONN_MAX; ++i) n += g_conns[i] && g_conns[i]->st;
    return n;
}

/* Live sessions: those being sent a camera's stream, not a recording. */
static int live_sessions(void)
{
    int n = 0;
    for (int i = 0; i < CONN_MAX; ++i) n += g_conns[i] && g_conns[i]->st && !g_conns[i]->play;
    return n;
}

static const char *stream_name(int sub) { return sub ? "sub" : "main"; }

/* The player and its URL gone (its thread ends on its own). */
static void play_drop(rs_conn_t *c)
{
    rsp_free(c->play);
    c->play = NULL;
    c->pending = 0;
    free(c->pend);
    c->pend = NULL;
}

static void session_end(rs_conn_t *c, const char *why)
{
    if (!c->st) {
        if (c->play) play_drop(c);
        return;
    }
    if (c->play_at && c->play)
        vg_log("rtsp: %s%s%s CH%d %s playback: %s after %ld s, %llu KB, %llu frames", c->addr,
               c->user[0] ? " " : "", c->user, ch_no(c->ch), stream_name(c->sub), why, (long)(mono() - c->play_at),
               (unsigned long long)(c->bytes >> 10), (unsigned long long)rsp_units(c->play));
    else if (c->play_at)
        vg_log("rtsp: %s%s%s CH%d %s: %s after %ld s, %llu KB, skipped to a keyframe %u times", c->addr,
               c->user[0] ? " " : "", c->user, ch_no(c->ch), stream_name(c->sub), why, (long)(mono() - c->play_at),
               (unsigned long long)(c->bytes >> 10), c->drops);
    rs_stream_t *st = c->st;
    if (c->play) {
        /* its own stream: freed with the player */
        if (c->tcp && c->play_at) qos_mark(c->fd, QOS_MANAGEMENT, 1);
        c->st = NULL;
        c->playing = 0;
        c->video = c->audio = 0;
        c->apkts = c->aoctets = 0;
        c->session[0] = 0;
        c->play_at = 0;
        c->bytes = 0;
        c->bye_sent = 0;
        play_drop(c);
        return;
    }
    if (c->tcp && c->play_at) qos_mark(c->fd, QOS_MANAGEMENT, 1);
    c->st = NULL;
    c->playing = 0;
    c->video = c->audio = 0;
    c->apkts = c->aoctets = 0;
    c->session[0] = 0;
    c->play_at = 0;
    c->bytes = 0;
    c->drops = 0;
    if (--st->clients == 0) {
        st->idle_since = mono();
        /* Lingering costs a tap and its ring: only while memory allows. */
        if (view_mem_short() || (g_max && open_streams() > g_max)) stream_drop(st);
    }
}

static void conn_close(int i, const char *why)
{
    rs_conn_t *c = g_conns[i];
    if (!c) return;
    session_end(c, why);
    qos_forget(c->fd);
    close(c->fd);
    free(c->out);
    free(c);
    g_conns[i] = NULL;
}

/* A Digest nonce, strong (vg_random.h): "" just after power-on, before
 * the kernel's random numbers are ready, and no login is asked for then
 * (503, come back) rather than with a nonce that could be guessed. */
static void make_nonce(char out[33])
{
    unsigned char r[16];
    out[0] = 0;
    if (vg_random(r, sizeof r, VG_RAND_STRONG) < 0) return;
    for (int i = 0; i < 16; ++i) snprintf(out + 2 * i, 3, "%02x", r[i]);
}

static void conn_accept(void)
{
    struct sockaddr_in a;
    socklen_t al = sizeof a;
    int fd = accept(g_lfd, (struct sockaddr *)&a, &al);
    if (fd < 0) return;
    int slot = -1;
    for (int i = 0; i < CONN_MAX && slot < 0; ++i)
        if (!g_conns[i]) slot = i;
    rs_conn_t *c = slot < 0 ? NULL : calloc(1, sizeof *c);
    if (!c) {
        close(fd);
        return;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    c->fd = fd;
    c->peer = a;
    inet_ntop(AF_INET, &a.sin_addr, c->addr, sizeof c->addr);
    c->last_rx = c->last_progress = c->since = mono();
    make_nonce(c->nonce);
    g_conns[slot] = c;
}

/* The output buffer, had only while there is something to send: a client
 * that keeps up needs none between packets, so one goes round them all
 * and only those that are behind keep theirs. NULL: no memory. */
static uint8_t *g_spare;

static uint8_t *out_buf(rs_conn_t *c)
{
    if (!c->out) {
        c->out = g_spare ? g_spare : malloc(OUT_CAP);
        g_spare = NULL;
    }
    return c->out;
}

static void out_done(rs_conn_t *c)
{
    if (g_spare) free(c->out);
    else g_spare = c->out;
    c->out = NULL;
}

/* Send what the output holds. -1: the connection is gone. */
static int conn_flush(rs_conn_t *c)
{
    while (c->out_off < c->out_len) {
        ssize_t n = send(c->fd, c->out + c->out_off, c->out_len - c->out_off, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n > 0) {
            c->out_off += (size_t)n;
            c->last_progress = mono();
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) break;
        return -1;
    }
    if (c->out_off == c->out_len) {
        c->out_off = c->out_len = 0;
        out_done(c);
        if (c->close_after) return -1;
    } else if (c->out_off > OUT_CAP / 2) {
        memmove(c->out, c->out + c->out_off, c->out_len - c->out_off);
        c->out_len -= c->out_off;
        c->out_off = 0;
    }
    return 0;
}

static void out_add(rs_conn_t *c, const void *data, size_t len)
{
    if (c->out_len + len > OUT_CAP) {           /* a reply that does not fit: the client is stuck */
        c->close_after = 1;
        return;
    }
    if (!out_buf(c)) {
        c->close_after = 1;
        return;
    }
    memcpy(c->out + c->out_len, data, len);
    c->out_len += len;
}

/* ---- media (server thread) ------------------------------------------------------- */

/* Copy the client's next packets into `buf` (up to `cap`), framed for
 * interleaved TCP ($, channel, length) or for the UDP loop (length).
 * Returns the bytes added. */
static size_t media_fill(rs_conn_t *c, uint8_t *buf, size_t cap)
{
    rs_stream_t *st = c->st;
    size_t used = 0, hl = c->tcp ? 4 : 2;
    pthread_mutex_lock(&st->lock);
    if (st->play) {
        /* A recording: nothing it has not taken is overwritten, except
         * what a new PLAY threw away (or a ring made larger, empty). */
        if (c->pos < st->tail) c->pos = st->tail;
        c->wait_key = 0;
    } else if (c->pos == st->moved_from) {
        c->pos = st->moved_to;     /* up to date when it grew */
    }
    if (!st->play && !c->wait_key && c->pos < st->tail) {
        /* Overtaken: what it missed is gone; on at the next keyframe
         * still in the ring, or the next to come. */
        ++c->drops;
        c->wait_key = 1;
        c->wait_from = c->pos;
    }
    if (c->wait_key) {
        if (st->have_key && st->key >= st->tail && st->key >= c->wait_from) {
            c->pos = st->key;
            c->wait_key = 0;
        } else {
            pthread_mutex_unlock(&st->lock);
            return 0;
        }
    }
    while (c->pos < st->head) {
        size_t phys = (size_t)(c->pos % st->size);
        const uint8_t *r = st->ring + phys;
        size_t len = r[0] | (size_t)r[1] << 8;
        if (!len) {
            c->pos += st->size - phys;
            continue;
        }
        int audio = (r[2] & R_AUDIO) != 0;
        if (audio ? !c->audio : !c->video) {    /* a track it did not set up */
            c->pos += REC_SIZE(len);
            continue;
        }
        size_t rec = REC_SIZE(len);
        const uint8_t *rest = NULL;
        size_t rest_len = 0;
        if (r[2] & R_REF) {
            rs_ref_t f;
            len -= sizeof f;
            memcpy(&f, r + 4 + len, sizeof f);
            rest = f.data;
            rest_len = f.len;
        }
        size_t own = len;
        len += rest_len;
        if (used + hl + len > cap) break;
        uint8_t *o = buf + used;
        if (c->tcp) {
            o[0] = '$';
            o[1] = (uint8_t)(audio ? c->aich : c->ich);
            put16(o + 2, (unsigned)len);
        } else {
            put16(o, (unsigned)len | (audio ? UDP_AUDIO : 0));
        }
        memcpy(o + hl, r + 4, own);
        if (rest_len) memcpy(o + hl + own, rest, rest_len);
        used += hl + len;
        c->pos += rec;
        if (audio) {
            ++c->apkts;
            c->aoctets += (uint32_t)(len - 12);
        } else {
            c->last_ts = (uint32_t)r[8] << 24 | (uint32_t)r[9] << 16 | (uint32_t)r[10] << 8 | r[11];
            ++c->pkts;
            c->octets += (uint32_t)(len - 12);
        }
    }
    if (st->play && st->rpos != c->pos) {
        st->rpos = c->pos;
        pthread_cond_signal(&st->room);
    }
    pthread_mutex_unlock(&st->lock);
    c->bytes += used;
    return used;
}

static void udp_send(rs_conn_t *c, const uint8_t *buf, size_t len, int rtcp, int audio)
{
    struct sockaddr_in to = c->peer;
    to.sin_port = htons(audio ? (rtcp ? c->acport_rtcp : c->acport) : rtcp ? c->cport_rtcp : c->cport);
    sendto(g_udp[rtcp], buf, len, MSG_DONTWAIT, (struct sockaddr *)&to, sizeof to);
}

static void send_sr(rs_conn_t *c, int audio, int bye);

/* A recording played to its end: once the client has every packet, an
 * RTCP BYE on each track, so that a plain client (ffmpeg) knows it is
 * over. */
static void play_bye(rs_conn_t *c)
{
    rs_stream_t *st = c->st;
    pthread_mutex_lock(&st->lock);
    int done = st->bye && c->pos >= st->head;
    pthread_mutex_unlock(&st->lock);
    if (!done) return;
    c->bye_sent = 1;
    if (c->video) send_sr(c, 0, 1);
    if (c->audio) send_sr(c, 1, 1);
}

/* Send the client what it can take now. -1: the connection is gone. */
static int media_pump(rs_conn_t *c)
{
    if (c->playing && c->st && c->play && !c->bye_sent) play_bye(c);
    if (!c->playing || !c->st) return conn_flush(c);
    if (c->tcp) {
        size_t cap = OUT_CAP - OUT_REPLY;
        for (int round = 0; round < 8; ++round) {
            size_t n = c->out_len < cap && out_buf(c) ? media_fill(c, c->out + c->out_len, cap - c->out_len) : 0;
            c->out_len += n;
            if (conn_flush(c) < 0) return -1;
            if (!n || c->out_len) break;        /* caught up, or the socket is full */
        }
        return 0;
    }
    size_t n = media_fill(c, g_udp_buf, sizeof g_udp_buf);
    for (size_t o = 0; o + 2 <= n;) {
        size_t l = (size_t)g_udp_buf[o] << 8 | g_udp_buf[o + 1];
        int audio = (l & UDP_AUDIO) != 0;
        l &= ~(size_t)UDP_AUDIO;
        udp_send(c, g_udp_buf + o + 2, l, 0, audio);
        o += 2 + l;
    }
    pthread_mutex_lock(&c->st->lock);
    if (!c->wait_key && c->pos < c->st->head) g_behind = 1;
    pthread_mutex_unlock(&c->st->lock);
    return conn_flush(c);
}

/* An RTCP sender report with the CNAME (RFC 3550 6.4.1, 6.5.1), for the
 * video track or the audio track. Both from the same wall clock and the
 * same pts, so a client lines the tracks up by them. With `bye`, a BYE
 * after them (6.6): a recording played to its end. A recording sent as
 * fast as the client takes it (Rate-Control: no) has no timing to
 * report: both times zero (ONVIF Streaming Specification 6.11). */
static void send_sr(rs_conn_t *c, int audio, int bye)
{
    rs_stream_t *st = c->st;
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    pthread_mutex_lock(&st->lock);
    int zero = st->play && !st->ratectl;
    uint32_t ts, ssrc;
    if (st->play && st->ratectl && st->clk_at) {
        /* a recording: the RTP time its pacing clock reads now */
        int64_t c_us = st->clk_us + (int64_t)(mono_us() - st->clk_at);
        ts = audio ? st->clk_abase + (uint32_t)(c_us * (int64_t)st->ai.rate / 1000000)
                   : st->clk_vbase + (uint32_t)(c_us * 9 / 100);
        ssrc = audio ? st->assrc : st->ssrc;
    } else if (audio) {
        ts = st->a_last_ts + (uint32_t)((mono_us() - st->a_last_at) * st->ai.rate / 1000000u);
        ssrc = st->assrc;
    } else {
        ts = st->last_ts + (uint32_t)((mono_us() - st->last_at) * 9 / 100);
        ssrc = st->ssrc;
    }
    pthread_mutex_unlock(&st->lock);
    if (zero) {
        ts = 0;
        now.tv_sec = 0;
        now.tv_nsec = 0;
    }
    uint8_t p[4 + 28 + 20 + 8];
    uint8_t *sr = p + 4;
    sr[0] = 0x80;
    sr[1] = 200;
    put16(sr + 2, 6);
    put32(sr + 4, ssrc);
    put32(sr + 8, zero ? 0 : (uint32_t)now.tv_sec + 2208988800u);
    put32(sr + 12, (uint32_t)(((uint64_t)now.tv_nsec << 32) / 1000000000u));
    put32(sr + 16, ts);
    put32(sr + 20, audio ? c->apkts : c->pkts);
    put32(sr + 24, audio ? c->aoctets : c->octets);
    uint8_t *sd = sr + 28;                      /* SDES: CNAME "vigil", padded to a word */
    sd[0] = 0x81;
    sd[1] = 202;
    put16(sd + 2, 4);
    put32(sd + 4, ssrc);
    sd[8] = 1;
    sd[9] = 5;
    memcpy(sd + 10, "vigil", 5);
    memset(sd + 15, 0, 5);
    size_t len = 28 + 20;
    if (bye) {
        uint8_t *b = sd + 20;
        b[0] = 0x81;
        b[1] = 203;
        put16(b + 2, 1);
        put32(b + 4, ssrc);
        len += 8;
    }
    if (c->tcp) {
        if (c->out_len + 4 + len > OUT_CAP - OUT_REPLY) return;     /* behind anyway */
        p[0] = '$';
        p[1] = (uint8_t)((audio ? c->aich : c->ich) + 1);
        put16(p + 2, (unsigned)len);
        out_add(c, p, 4 + len);
    } else {
        udp_send(c, sr, len, 1, audio);
    }
}

/* ---- RTSP requests --------------------------------------------------------------- */

/* Header `name`'s value in a request's header block, or NULL. */
static const char *header(const char *req, const char *name, char *out, size_t cap)
{
    size_t nl = strlen(name);
    for (const char *p = strstr(req, "\r\n"); p; p = strstr(p, "\r\n")) {
        p += 2;
        if (!strncasecmp(p, name, nl) && p[nl] == ':') {
            const char *v = p + nl + 1;
            while (*v == ' ' || *v == '\t') ++v;
            size_t n = strcspn(v, "\r\n");
            if (n >= cap) n = cap - 1;
            memcpy(out, v, n);
            out[n] = 0;
            return out;
        }
    }
    return NULL;
}

/* key=value or key="value" of an Authorization or Transport header. */
static int param(const char *h, const char *key, char *out, size_t cap)
{
    size_t kl = strlen(key);
    for (const char *p = h; (p = strstr(p, key)) != NULL; p += kl) {
        if (p > h && p[-1] != ' ' && p[-1] != ',' && p[-1] != ';') continue;
        if (p[kl] != '=') continue;
        const char *v = p + kl + 1;
        size_t n;
        if (*v == '"') {
            ++v;
            n = strcspn(v, "\"");
        } else {
            n = strcspn(v, ",; \r\n");
        }
        if (n >= cap) return -1;
        memcpy(out, v, n);
        out[n] = 0;
        return 0;
    }
    return -1;
}

void rtsp_server_digest(const char *ha1, const char *nonce, const char *method, const char *uri,
                        const char *nc, const char *cnonce, const char *qop, char out[33])
{
    char buf[1024], ha2[33];
    int n = snprintf(buf, sizeof buf, "%s:%s", method, uri);
    md5_hex(buf, (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1, ha2);
    if (qop && *qop)
        n = snprintf(buf, sizeof buf, "%s:%s:%s:%s:%s:%s", ha1, nonce, nc, cnonce, qop, ha2);
    else
        n = snprintf(buf, sizeof buf, "%s:%s:%s", ha1, nonce, ha2);
    md5_hex(buf, (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1, out);
}

static rs_fail_t *fail_entry(const char *addr, int make)
{
    rs_fail_t *old = &g_fails[0];
    for (int i = 0; i < FAIL_ADDRS; ++i) {
        rs_fail_t *f = &g_fails[i];
        if (f->addr[0] && !strcmp(f->addr, addr)) return f;
        if (!f->addr[0] || (old->addr[0] && f->last < old->last)) old = f;
    }
    if (!make) return NULL;
    memset(old, 0, sizeof *old);
    snprintf(old->addr, sizeof old->addr, "%s", addr);
    return old;
}

/* The request's credentials: 1 let in (c->user, *perms), 0 refused, -1
 * none given, -2 the address waits after failures. */
static int login(rs_conn_t *c, const char *method, const char *auth, unsigned *perms)
{
    *perms = 0;
    time_t now = mono();
    rs_fail_t *f = fail_entry(c->addr, 0);
    if (f && f->locked_until > now) return -2;
    char who[USERS_NAME_MAX] = "";
    oplog_actor("", "rtsp", c->addr);
    if (!auth || strncasecmp(auth, "Digest ", 7)) {
        if (!auth) return -1;
        /* Basic is not offered: the password would cross the network. */
        f = fail_entry(c->addr, 1);
    } else {
        char user[USERS_NAME_MAX], nonce[64], uri[512], resp[40], nc[16] = "", cnonce[80] = "", qop[16] = "";
        if (param(auth, "username", user, sizeof user) == 0 && param(auth, "nonce", nonce, sizeof nonce) == 0 &&
            param(auth, "uri", uri, sizeof uri) == 0 && param(auth, "response", resp, sizeof resp) == 0) {
            param(auth, "qop", qop, sizeof qop);
            param(auth, "nc", nc, sizeof nc);
            param(auth, "cnonce", cnonce, sizeof cnonce);
            char ha1[33], want[33];
            int known = users_digest(user, ha1, perms);
            if (known > 0 && c->nonce[0] && !strcmp(nonce, c->nonce)) {
                rtsp_server_digest(ha1, nonce, method, uri, nc, cnonce, qop, want);
                if (auth_equal(want, resp)) {
                    if (f) memset(f, 0, sizeof *f);
                    snprintf(c->user, sizeof c->user, "%s", user);
                    /* Every request of a session logs in again: once a half hour. */
                    oplog_login(user, 1, 0, 1800);
                    return 1;
                }
            } else if (known < 0) {
                vg_log("rtsp: %s cannot log in yet: vigil does not know its password; set it again, "
                       "or log in once on the screen, the web page or the API", user);
            }
            if (!c->nonce[0] || strcmp(nonce, c->nonce)) {
                *perms = 0;
                return 0;                       /* stale: a fresh challenge, not a failure */
            }
            snprintf(who, sizeof who, "%s", user);
        }
        *perms = 0;
        f = fail_entry(c->addr, 1);
    }
    f->last = now;
    if (++f->fails >= FAIL_FREE) {
        int s = f->fails - FAIL_FREE + 1;
        f->locked_until = now + (s >= 8 ? LOCKOUT_MAX : 1 << s);
    }
    vg_log("rtsp: login failed from %s (%d in a row)", c->addr, f->fails);
    oplog_login(who, 0, f->fails, 0);
    if (f->fails >= FAIL_FREE) oplog_lockout(f->fails, (long)(f->locked_until - now));
    return 0;
}

static void reply(rs_conn_t *c, int code, const char *reason, const char *cseq, const char *extra,
                  const char *body, size_t blen)
{
    char h[1536];
    int n = snprintf(h, sizeof h, "RTSP/1.0 %d %s\r\nCSeq: %s\r\nServer: vigil\r\n", code, reason, cseq);
    if (c->session[0] && n < (int)sizeof h)
        n += snprintf(h + n, sizeof h - (size_t)n, "Session: %s;timeout=%d\r\n", c->session, SESSION_SECS);
    if (extra && n < (int)sizeof h) n += snprintf(h + n, sizeof h - (size_t)n, "%s", extra);
    if (body && n < (int)sizeof h)
        n += snprintf(h + n, sizeof h - (size_t)n, "Content-Length: %zu\r\n", blen);
    if (n < (int)sizeof h) n += snprintf(h + n, sizeof h - (size_t)n, "\r\n");
    if (n >= (int)sizeof h) return;
    out_add(c, h, (size_t)n);
    if (body) out_add(c, body, blen);
}

int rtsp_server_path(const char *url, int *ch, int *sub)
{
    const char *p = url;
    if (!strncasecmp(p, "rtsp://", 7)) {
        p = strchr(p + 7, '/');
        if (!p) return -1;
    }
    char path[256];
    if (snprintf(path, sizeof path, "%s", p) >= (int)sizeof path) return -1;
    char *t = strstr(path, "/trackID=");
    if (t) *t = 0;
    int dahua = !strncmp(path, "/cam/realmonitor", 16) && (path[16] == '?' || !path[16]);
    if (!dahua && (t = strchr(path, '?')) != NULL) *t = 0;  /* ?transportmode=unicast and such */
    size_t n = strlen(path);
    while (n > 1 && path[n - 1] == '/') path[--n] = 0;

    int c = 0, s = 0, k = 0;
    char word[16];
    if (dahua) {
        const char *q = path + 16;
        c = 1;
        for (const char *a = q; a && *a; a = strchr(a, '&')) {
            ++a;
            if (!strncmp(a, "channel=", 8)) c = atoi(a + 8);
            else if (!strncmp(a, "subtype=", 8)) s = atoi(a + 8);
        }
        if (s != 0 && s != 1) return -1;
    } else if (!strncasecmp(path, "/Streaming/Channels/", 20) || !strncasecmp(path, "/ISAPI/Streaming/Channels/", 26)) {
        const char *d = strrchr(path, '/') + 1;
        if (!*d || strspn(d, "0123456789") != strlen(d) || strlen(d) > 4) return -1;
        int v = atoi(d);
        c = v / 100;
        if (v % 100 != 1 && v % 100 != 2) return -1;
        s = v % 100 == 2;
    } else if (sscanf(path, "/h264/ch%d/%15[a-z]/av_stream%n", &c, word, &k) == 2 && !path[k]) {
        if (!strcmp(word, "sub")) s = 1;
        else if (strcmp(word, "main")) return -1;
    } else if (sscanf(path, "/ch%d/%15[a-z]%n", &c, word, &k) == 2 && !path[k]) {
        if (!strcmp(word, "sub")) s = 1;
        else if (strcmp(word, "main")) return -1;
        if (c == 0 && s) return -1;
    } else if (!(sscanf(path, "/ch%d%n", &c, &k) == 1 && !path[k])) {
        return -1;
    }
    /* ch0: the zero channel, the screen as the platform encodes it
     * (zero_stream.h), vigil's own paths only, main only. */
    if (c == 0 && !dahua && !strncmp(path, "/ch0", 4) && path[4] != '0') {
        *ch = STREAM_TAP_ZERO;
        *sub = 0;
        return 0;
    }
    if (c < 1 || c > CHANNEL_MAX) return -1;
    *ch = c - 1;
    *sub = s;
    return 0;
}

static int hexval(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* "%3A" and the like decoded, in place. */
static void url_decode(char *s)
{
    char *o = s;
    for (const char *i = s; *i; ++i) {
        int h1, h2;
        if (*i == '%' && (h1 = hexval(i[1])) >= 0 && (h2 = hexval(i[2])) >= 0) {
            *o++ = (char)(h1 << 4 | h2);
            i += 2;
        } else {
            *o++ = *i == '+' ? ' ' : *i;
        }
    }
    *o = 0;
}

int rtsp_server_time(const char *s, uint64_t *us)
{
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    int n = 0, utc = 0;
    long frac_us = 0;
    size_t len = strlen(s);
    if (len && strspn(s, "0123456789") == len) {
        /* Unix seconds, or milliseconds */
        unsigned long long v = strtoull(s, NULL, 10);
        if (len >= 12) v /= 1000;
        if (v < 946684800ull || v > 4102444800ull) return -1;
        *us = (uint64_t)v * 1000000u;
        return 0;
    }
    if (sscanf(s, "%4d%2d%2dT%2d%2d%2d%n", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min,
               &tm.tm_sec, &n) == 6 && n == 15) {
    } else if (sscanf(s, "%4d-%2d-%2d%*1[T ]%2d:%2d:%2d%n", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour,
                      &tm.tm_min, &tm.tm_sec, &n) == 6 && n == 19) {
    } else if (sscanf(s, "%4d_%2d_%2d_%2d_%2d_%2d%n", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min,
                      &tm.tm_sec, &n) == 6 && n == 19) {
    } else {
        return -1;
    }
    const char *r = s + n;
    if (*r == '.') {
        long scale = 100000;
        for (++r; *r >= '0' && *r <= '9'; ++r) {
            frac_us += (*r - '0') * scale;
            scale /= 10;
        }
    }
    long off = 0;
    if (*r == 'Z' || *r == 'z') {
        utc = 1;
        ++r;
    } else if (*r == '+' || *r == '-') {
        int hh = 0, mm = 0, k = 0;
        if (sscanf(r + 1, "%2d:%2d%n", &hh, &mm, &k) == 2 && k == 5) {
        } else if (sscanf(r + 1, "%2d%2d%n", &hh, &mm, &k) == 2 && k == 4) {
        } else {
            return -1;
        }
        off = (hh * 3600L + mm * 60L) * (*r == '-' ? -1 : 1);
        utc = 1;
        r += 1 + k;
    }
    if (*r) return -1;
    if (tm.tm_year < 2000 || tm.tm_year > 2099 || tm.tm_mon < 1 || tm.tm_mon > 12 || tm.tm_mday < 1 ||
        tm.tm_mday > 31 || tm.tm_hour > 23 || tm.tm_min > 59 || tm.tm_sec > 60)
        return -1;
    tm.tm_year -= 1900;
    tm.tm_mon -= 1;
    time_t t;
    if (utc) {
        t = timegm(&tm) - off;
    } else {
        /* no zone: the recorder's local time, as its screen shows it */
        tm.tm_isdst = -1;
        t = mktime(&tm);
    }
    if (t == (time_t)-1) return -1;
    *us = (uint64_t)t * 1000000u + (uint64_t)frac_us;
    return 0;
}

int rtsp_server_url(const char *url, int *ch, int *sub, uint64_t *start_us, uint64_t *end_us)
{
    const char *p = url;
    if (!strncasecmp(p, "rtsp://", 7)) {
        p = strchr(p + 7, '/');
        if (!p) return -1;
    }
    char path[512];
    if (snprintf(path, sizeof path, "%s", p) >= (int)sizeof path) return -1;
    char *t = strstr(path, "/trackID=");
    if (t) *t = 0;
    *start_us = *end_us = 0;
    int play = 0, have_start = 0;
    /* the query's times */
    char *q = strchr(path, '?');
    if (q) {
        char query[400];
        snprintf(query, sizeof query, "%s", q + 1);
        for (char *a = query, *next; a && *a; a = next) {
            next = strchr(a, '&');
            if (next) *next++ = 0;
            char *eq = strchr(a, '=');
            if (!eq) continue;
            *eq = 0;
            char v[64];
            snprintf(v, sizeof v, "%s", eq + 1);
            size_t vl = strlen(v);
            while (vl && v[vl - 1] == '/') v[--vl] = 0;
            url_decode(v);
            int is_start = !strcasecmp(a, "start") || !strcasecmp(a, "starttime");
            int is_end = !strcasecmp(a, "end") || !strcasecmp(a, "endtime");
            if (!is_start && !is_end) continue;
            uint64_t us;
            if (rtsp_server_time(v, &us) < 0) return -1;
            if (is_start) {
                *start_us = us;
                have_start = 1;
            } else {
                *end_us = us;
            }
        }
    }
    /* the playback paths, as the live ones they name */
    char live[sizeof path + 32];
    if (!strncmp(path, "/playback/", 10) || !strcmp(path, "/playback")) {
        play = 1;
        snprintf(live, sizeof live, "%s", path + 9);
    } else if (!strncasecmp(path, "/Streaming/tracks/", 18) || !strncasecmp(path, "/ISAPI/Streaming/tracks/", 24)) {
        play = 1;
        const char *d = strrchr(path, '/');
        snprintf(live, sizeof live, "/Streaming/Channels%s", d);
    } else if (!strncmp(path, "/cam/playback", 13) && (path[13] == '?' || !path[13])) {
        play = 1;
        snprintf(live, sizeof live, "/cam/realmonitor%s", path + 13);
    } else {
        snprintf(live, sizeof live, "%s", path);
    }
    if (rtsp_server_path(live, ch, sub) < 0) return -1;
    if (have_start) play = 1;
    if (play && *ch == STREAM_TAP_ZERO) return -1;     /* the screen is never recorded */
    if (!play && *end_us) return -1;
    if (*start_us && *end_us && *end_us <= *start_us) return -1;
    return play;
}

int rtsp_server_range(const char *h, uint64_t origin_us, uint64_t *from_us, uint64_t *to_us, int *clock)
{
    char a[64] = "", b[64] = "";
    *from_us = *to_us = 0;
    *clock = 0;
    while (*h == ' ') ++h;
    if (!strncasecmp(h, "clock=", 6)) {
        *clock = 1;
        h += 6;
    } else if (!strncasecmp(h, "npt=", 4)) {
        h += 4;
    } else {
        return -1;
    }
    if (*clock) {
        /* The times have dashes of their own (2026-11-30T10:15:00-03:00):
         * the range's is the one with a time, or nothing, on each side. */
        size_t vl = strcspn(h, ";, \r\n");
        for (const char *d = memchr(h, '-', vl); d; d = memchr(d + 1, '-', (size_t)(h + vl - d - 1))) {
            size_t al = (size_t)(d - h), bl = vl - al - 1;
            if (al >= sizeof a || bl >= sizeof b) continue;
            memcpy(a, h, al);
            a[al] = 0;
            memcpy(b, d + 1, bl);
            b[bl] = 0;
            uint64_t x = 0, y = 0;
            if ((a[0] && rtsp_server_time(a, &x) < 0) || (b[0] && rtsp_server_time(b, &y) < 0)) continue;
            *from_us = x;
            *to_us = y;
            return a[0] ? 1 : 0;
        }
        return -1;
    }
    const char *dash = strchr(h, '-');
    if (!dash || (size_t)(dash - h) >= sizeof a) return -1;
    memcpy(a, h, (size_t)(dash - h));
    a[dash - h] = 0;
    snprintf(b, sizeof b, "%s", dash + 1);
    b[strcspn(b, ";, \r\n")] = 0;
    uint64_t v[2] = { 0, 0 };
    const char *s[2] = { a, b };
    for (int i = 0; i < 2; ++i) {
        if (!s[i][0] || !strcmp(s[i], "now")) continue;
        /* npt: seconds, or h:m:s, from the session's start */
        double secs = 0;
        int hh, mm, k = 0;
        double ss;
        if (sscanf(s[i], "%d:%d:%lf%n", &hh, &mm, &ss, &k) == 3 && !s[i][k]) secs = hh * 3600.0 + mm * 60.0 + ss;
        else if (sscanf(s[i], "%lf%n", &ss, &k) == 1 && !s[i][k]) secs = ss;
        else return -1;
        if (secs < 0 || secs > 1e9) return -1;
        v[i] = origin_us + (uint64_t)(secs * 1e6);
    }
    *from_us = v[0];
    *to_us = v[1];
    return a[0] && strcmp(a, "now") ? 1 : 0;
}

/* "20261130T101500.040Z" */
static void clock_text(uint64_t us, char *out, size_t cap)
{
    time_t t = (time_t)(us / 1000000);
    struct tm tm;
    gmtime_r(&t, &tm);
    size_t n = strftime(out, cap, "%Y%m%dT%H%M%S", &tm);
    snprintf(out + n, cap - n, ".%03uZ", (unsigned)(us % 1000000 / 1000));
}

/* The audio track's lines of the SDP (trackID=1); "" for none. */
static int sdp_audio(char *out, size_t cap, const vg_audio_info_t *ai, int onvif)
{
    out[0] = 0;
    if (!ai || ai->codec == VG_AUDIO_NONE) return 0;
    int pt = audio_pt(ai), n;
    char ch[16] = "";
    if (ai->channels > 1) snprintf(ch, sizeof ch, "/%u", ai->channels);
    if (ai->codec == VG_AUDIO_AAC) {
        char hex[2 * VG_AUDIO_CONFIG_MAX + 1] = "";
        for (size_t i = 0; i < ai->config_len && i < VG_AUDIO_CONFIG_MAX; ++i) snprintf(hex + 2 * i, 3, "%02X", ai->config[i]);
        n = snprintf(out, cap,
                     "m=audio 0 RTP/AVP %d\r\n"
                     "a=rtpmap:%d MPEG4-GENERIC/%u/%u\r\n"
                     "a=fmtp:%d streamtype=5;profile-level-id=1;mode=AAC-hbr;sizelength=13;indexlength=3;"
                     "indexdeltalength=3;config=%s\r\n"
                     "a=control:trackID=1\r\n",
                     pt, pt, ai->rate, ai->channels, pt, hex);
    } else if (ai->codec == VG_AUDIO_OPUS) {
        n = snprintf(out, cap,
                     "m=audio 0 RTP/AVP %d\r\n"
                     "a=rtpmap:%d opus/48000/2\r\n"
                     "a=fmtp:%d sprop-stereo=%d\r\n"
                     "a=control:trackID=1\r\n",
                     pt, pt, pt, ai->channels > 1);
    } else {
        n = snprintf(out, cap,
                     "m=audio 0 RTP/AVP %d\r\n"
                     "a=rtpmap:%d %s/%u%s\r\n"
                     "a=control:trackID=1\r\n",
                     pt, pt, ai->codec == VG_AUDIO_PCMA ? "PCMA" : "PCMU", ai->rate, ch);
    }
    /* a recording's track, as ONVIF's replay names it (Streaming 6.2) */
    if (onvif && n > 0 && (size_t)n < cap) n += snprintf(out + n, cap - (size_t)n, "a=x-onvif-track:AUDIO001\r\n");
    return n < 0 || (size_t)n >= cap ? -1 : n;
}

/* The SDP, with `range` its a=range ("npt=0-") and, for a recording to an
 * ONVIF client, each track's x-onvif-track. */
static int sdp_build(char *out, size_t cap, vg_codec_t codec, const stream_tap_ps_t *ps, const vg_audio_info_t *ai,
                     const char *local_ip, const char *title, unsigned long id, const char *range, int onvif)
{
    char audio[512];
    if (sdp_audio(audio, sizeof audio, ai, onvif) < 0) return -1;
    char fmtp[1400] = "", b64[3][AU_NORM_PS_BYTES * 4 / 3 + 8];
    for (int i = 0; i < ps->n && i < AU_NORM_PS_MAX; ++i)
        if (base64_encode(ps->ps[i], ps->len[i], b64[i], sizeof b64[i]) < 0) return -1;
    int pt = codec == VG_CODEC_MJPEG ? PT_JPEG : PT;
    if (codec == VG_CODEC_MJPEG) {
        /* RTP/JPEG: the size and tables are in each picture */
    } else if (codec == VG_CODEC_H264) {
        int n = snprintf(fmtp, sizeof fmtp, "a=fmtp:%d packetization-mode=1", PT);
        if (ps->n == 2 && ps->len[0] >= 4)
            snprintf(fmtp + n, sizeof fmtp - (size_t)n, ";profile-level-id=%02X%02X%02X;sprop-parameter-sets=%s,%s",
                     ps->ps[0][1], ps->ps[0][2], ps->ps[0][3], b64[0], b64[1]);
    } else if (ps->n == 3) {
        snprintf(fmtp, sizeof fmtp, "a=fmtp:%d sprop-vps=%s;sprop-sps=%s;sprop-pps=%s", PT, b64[0], b64[1], b64[2]);
    }
    int n = snprintf(out, cap,
                     "v=0\r\n"
                     "o=- %lu 1 IN IP4 %s\r\n"
                     "s=%s\r\n"
                     "c=IN IP4 0.0.0.0\r\n"
                     "t=0 0\r\n"
                     "a=tool:vigil\r\n"
                     "a=range:%s\r\n"
                     "a=control:*\r\n"
                     "m=video 0 RTP/AVP %d\r\n"
                     "a=rtpmap:%d %s/90000\r\n"
                     "%s%s"
                     "a=control:trackID=0\r\n"
                     "%s"
                     "%s",
                     id, local_ip, title, range, pt, pt,
                     codec == VG_CODEC_MJPEG ? "JPEG" : codec == VG_CODEC_H265 ? "H265" : "H264", fmtp,
                     fmtp[0] ? "\r\n" : "", onvif ? "a=x-onvif-track:VIDEO001\r\n" : "", audio);
    return n < 0 || (size_t)n >= cap ? -1 : n;
}

int rtsp_server_sdp(char *out, size_t cap, vg_codec_t codec, const stream_tap_ps_t *ps,
                    const vg_audio_info_t *ai, const char *local_ip, const char *title, unsigned long id)
{
    return sdp_build(out, cap, codec, ps, ai, local_ip, title, id, "npt=0-", 0);
}

/* Does channel ch have that stream? 1 yes, 0 not now (connecting), -1 no. */
static int stream_exists(int ch, int sub)
{
    if (!stream_tap_exists(ch, sub)) return -1;
    return stream_tap_info(ch, sub, NULL, NULL) == 0;
}

static void do_describe(rs_conn_t *c, const char *url, const char *cseq, int ch, int sub)
{
    int ex = stream_exists(ch, sub);
    vg_stream_info_t si;
    vg_codec_t codec;
    if (ex < 0) {
        reply(c, 404, "Not Found", cseq, NULL, NULL, 0);
        return;
    }
    if (!ex || stream_tap_info(ch, sub, &si, &codec) < 0) {
        reply(c, 503, "Service Unavailable", cseq, "Retry-After: 2\r\n", NULL, 0);
        return;
    }
    stream_tap_ps_t ps;
    stream_tap_params(ch, sub, &ps);
    if (ps.n && ps.codec != codec) ps.n = 0;
    struct sockaddr_in me;
    socklen_t ml = sizeof me;
    char ip[48] = "0.0.0.0";
    if (getsockname(c->fd, (struct sockaddr *)&me, &ml) == 0) inet_ntop(AF_INET, &me.sin_addr, ip, sizeof ip);
    char title[32];
    if (ch == STREAM_TAP_ZERO) snprintf(title, sizeof title, "Zero channel");
    else snprintf(title, sizeof title, "CAM%d %s", ch + 1, stream_name(sub));
    char sdp[2560], extra[600];
    vg_audio_info_t ai;
    if (stream_tap_audio_info(ch, &ai) < 0) memset(&ai, 0, sizeof ai);
    int n = rtsp_server_sdp(sdp, sizeof sdp, codec, &ps, &ai, ip, title, (unsigned long)mono_us());
    if (n < 0) {
        reply(c, 500, "Internal Server Error", cseq, NULL, NULL, 0);
        return;
    }
    size_t ul = strlen(url);
    snprintf(extra, sizeof extra, "Content-Base: %s%s\r\nContent-Type: application/sdp\r\n", url,
             ul && url[ul - 1] == '/' ? "" : "/");
    reply(c, 200, "OK", cseq, extra, sdp, (size_t)n);
}

static void do_setup(rs_conn_t *c, const char *req, const char *cseq, int ch, int sub, int track, int play)
{
    char tr[256], v[64];
    if (!header(req, "Transport", tr, sizeof tr)) {
        reply(c, 461, "Unsupported Transport", cseq, NULL, NULL, 0);
        return;
    }
    /* one stream per session, live or a recording */
    if (c->st && (c->ch != ch || c->sub != sub || !c->play != !play)) {
        reply(c, 459, "Aggregate Operation Not Allowed", cseq, NULL, NULL, 0);
        return;
    }
    /* The first transport the client offers that the server has. */
    int tcp = -1, a = 0, b = 0;
    for (char *t = tr, *next; t && *t && tcp < 0; t = next) {
        next = strchr(t, ',');
        if (next) *next++ = 0;
        if (strstr(t, "multicast")) continue;
        if (!strncmp(t, "RTP/AVP/TCP", 11)) {
            tcp = 1;
            if (param(t, "interleaved", v, sizeof v) == 0 && sscanf(v, "%d-%d", &a, &b) >= 1 && a >= 0 && a < 254) {
            } else {
                a = track ? 2 : 0;              /* the other track's channels when the client says none */
            }
        } else if (!strncmp(t, "RTP/AVP", 7) && g_udp[0] >= 0 && param(t, "client_port", v, sizeof v) == 0) {
            int n = sscanf(v, "%d-%d", &a, &b);
            if (n < 1 || a <= 0 || a > 65535) continue;
            if (n < 2 || b <= 0 || b > 65535) b = a + 1;
            if (b > 65535) continue;        /* RTP on 65535: no port left for its RTCP */
            tcp = 0;
        }
    }
    /* Both tracks the same way: interleaved, or both over UDP. */
    if (tcp < 0 || ((c->video || c->audio) && tcp != c->tcp) ||
        (tcp && (track ? c->video && (a == c->ich || a == c->ich + 1) : c->audio && (a == c->aich || a == c->aich + 1)))) {
        reply(c, 461, "Unsupported Transport", cseq, NULL, NULL, 0);
        return;
    }
    int ex = play ? 1 : stream_exists(ch, sub);
    vg_codec_t codec = VG_CODEC_NONE;
    if (ex < 0) {
        reply(c, 404, "Not Found", cseq, NULL, NULL, 0);
        return;
    }
    if (!play && (!ex || stream_tap_info(ch, sub, NULL, &codec) < 0)) {
        reply(c, 503, "Service Unavailable", cseq, "Retry-After: 2\r\n", NULL, 0);
        return;
    }
    if (!c->st && play) {
        if (g_max && sessions() >= g_max) {
            vg_log("rtsp: %s: %d clients already (rtsp_server.clients_max)", c->addr, g_max);
            reply(c, 453, "Not Enough Bandwidth", cseq, NULL, NULL, 0);
            return;
        }
        rs_stream_t *st = rsp_stream(c->play);
        if (!st) {
            reply(c, 503, "Service Unavailable", cseq, NULL, NULL, 0);
            return;
        }
        c->st = st;
        c->ch = ch;
        c->sub = sub;
        c->pos = 0;                         /* a ring of its own, from its start */
        c->wait_key = 0;
        uint8_t r[8];
        vg_random(r, sizeof r, VG_RAND_WEAK);
        for (int i = 0; i < 8; ++i) snprintf(c->session + i * 2, 3, "%02X", r[i]);
    }
    if (!c->st) {
        if (g_max && sessions() >= g_max) {
            vg_log("rtsp: %s: %d clients already (rtsp_server.clients_max)", c->addr, g_max);
            reply(c, 453, "Not Enough Bandwidth", cseq, NULL, NULL, 0);
            return;
        }
        vg_audio_info_t ai;
        if (stream_tap_audio_info(ch, &ai) < 0) memset(&ai, 0, sizeof ai);
        rs_stream_t *st = stream_get(ch, sub, codec, &ai);
        if (!st) {
            reply(c, 503, "Service Unavailable", cseq, NULL, NULL, 0);
            return;
        }
        ++st->clients;
        c->st = st;
        c->ch = ch;
        c->sub = sub;
        /* Only this connection's requests name it (one session per
         * connection), so it only has to differ. */
        uint8_t r[8];
        vg_random(r, sizeof r, VG_RAND_WEAK);
        for (int i = 0; i < 8; ++i) snprintf(c->session + i * 2, 3, "%02X", r[i]);
    }
    if (track == 1 && c->st->ai.codec == VG_AUDIO_NONE) {
        /* No sound (any more): a session without its audio track. */
        reply(c, 404, "Not Found", cseq, NULL, NULL, 0);
        return;
    }
    c->tcp = tcp;
    char extra[256];
    if (track == 1) {
        c->audio = 1;
        if (tcp) {
            c->aich = a;
            snprintf(extra, sizeof extra, "Transport: RTP/AVP/TCP;unicast;interleaved=%d-%d;ssrc=%08X\r\n", a, a + 1,
                     (unsigned)c->st->assrc);
        } else {
            c->acport = (uint16_t)a;
            c->acport_rtcp = (uint16_t)b;
            snprintf(extra, sizeof extra,
                     "Transport: RTP/AVP;unicast;client_port=%d-%d;server_port=%d-%d;ssrc=%08X\r\n", a, b,
                     g_udp_port, g_udp_port + 1, (unsigned)c->st->assrc);
        }
        reply(c, 200, "OK", cseq, extra, NULL, 0);
        return;
    }
    c->video = 1;
    if (tcp) {
        c->ich = a;
        snprintf(extra, sizeof extra, "Transport: RTP/AVP/TCP;unicast;interleaved=%d-%d;ssrc=%08X\r\n", a, a + 1,
                 (unsigned)c->st->ssrc);
    } else {
        c->cport = (uint16_t)a;
        c->cport_rtcp = (uint16_t)b;
        snprintf(extra, sizeof extra,
                 "Transport: RTP/AVP;unicast;client_port=%d-%d;server_port=%d-%d;ssrc=%08X\r\n", a, b, g_udp_port,
                 g_udp_port + 1, (unsigned)c->st->ssrc);
    }
    reply(c, 200, "OK", cseq, extra, NULL, 0);
}

static void do_play(rs_conn_t *c, const char *url, const char *cseq)
{
    rs_stream_t *st = c->st;
    char extra[1200];
    size_t ul = strlen(url);
    const char *slash = ul && url[ul - 1] == '/' ? "" : "/";
    int n = snprintf(extra, sizeof extra, "Range: npt=0.000-\r\n");
    int ask = 0;
    pthread_mutex_lock(&st->lock);
    c->pkts = c->octets = c->apkts = c->aoctets = 0;
    if (st->have_key && st->key >= st->tail) {
        /* The newest keyframe in the ring: the picture at once. */
        c->pos = st->key;
        if (c->pos < st->taken) st->taken = c->pos;
        c->wait_key = 0;
        const uint8_t *r = st->ring + st->key % st->size + 4;
        unsigned seq = (unsigned)r[2] << 8 | r[3];
        uint32_t ts = (uint32_t)r[4] << 24 | (uint32_t)r[5] << 16 | (uint32_t)r[6] << 8 | r[7];
        n += snprintf(extra + n, sizeof extra - (size_t)n, "RTP-Info: url=%s%strackID=0;seq=%u;rtptime=%u", url,
                      slash, seq, (unsigned)ts);
        /* ... and the first sound after it, when there is some yet. */
        for (uint64_t at = st->key; c->audio && at < st->head && n < (int)sizeof extra;) {
            const uint8_t *q = st->ring + at % st->size;
            size_t len = q[0] | (size_t)q[1] << 8;
            if (!len) {
                at += st->size - at % st->size;
                continue;
            }
            if (q[2] & R_AUDIO) {
                n += snprintf(extra + n, sizeof extra - (size_t)n, ",url=%s%strackID=1;seq=%u;rtptime=%u", url,
                              slash, (unsigned)q[6] << 8 | q[7],
                              (unsigned)((uint32_t)q[8] << 24 | (uint32_t)q[9] << 16 | (uint32_t)q[10] << 8 | q[11]));
                break;
            }
            at += REC_SIZE(len);
        }
        if (n < (int)sizeof extra) snprintf(extra + n, sizeof extra - (size_t)n, "\r\n");
    } else {
        c->wait_key = 1;
        c->wait_from = 0;
        ask = st->tap != NULL;                  /* its GOP was let go (ring_trim), or none yet */
    }
    pthread_mutex_unlock(&st->lock);
    if (ask) stream_tap_keyframe(c->ch, c->sub);
    reply(c, 200, "OK", cseq, extra, NULL, 0);
    if (!c->playing) {
        c->playing = 1;
        /* Interleaved: the connection is the video now. What the kernel
         * holds for a client that stalls is bounded, less each the more
         * there are: left to grow it is megabytes a stream. */
        if (c->tcp) {
            int n = live_sessions(), sb = n * SNDBUF > SNDBUF_ALL ? SNDBUF_ALL / n : SNDBUF;
            if (sb < SNDBUF_MIN) sb = SNDBUF_MIN;
            setsockopt(c->fd, SOL_SOCKET, SO_SNDBUF, &sb, sizeof sb);
            qos_mark(c->fd, QOS_VIDEO, 1);
        }
        if (!c->play_at) {
            c->play_at = mono();
            vg_log("rtsp: %s%s%s plays CH%d %s over %s%s", c->addr, c->user[0] ? " " : "", c->user, ch_no(c->ch),
                   stream_name(c->sub), c->tcp ? "TCP" : "UDP",
                   c->audio && c->video ? ", with sound" : c->audio ? ", sound only" : "");
        }
        c->sr_at = mono();
    }
}

/* ---- recordings (rtsp_play.c) ----------------------------------------------------------- */

/* The connection's player for a recording URL, made when it is another
 * one. 0, or -1 answered. */
/* Recordings played at once: unlike the live streams, each has a reader
 * and a buffer of its own (1 MiB and more), so a limit whatever
 * clients_max: a MiB each of what the viewers may have. */
static int play_max(void)
{
    size_t n = mem_budget()->views >> 20;
    return n > PLAY_MIN ? (int)n : PLAY_MIN;
}

static int player_for(rs_conn_t *c, const char *cseq, int ch, int sub, uint64_t start, uint64_t end)
{
    if (c->play && c->ch == ch && c->sub == sub && c->play_start == start && c->play_end == end) return 0;
    if (c->st) {
        reply(c, 459, "Aggregate Operation Not Allowed", cseq, NULL, NULL, 0);
        return -1;
    }
    int had = c->play != NULL;
    if (had) play_drop(c);
    /* A player reads the disk on a thread of its own from the DESCRIBE
     * on: it counts as a client from then, not from its SETUP, or clients
     * that only describe would have up to CONN_MAX of them. The one just
     * dropped (still ending) is not held against its own connection. */
    if (rsp_count() - had >= play_max()) {
        vg_log("rtsp: %s: %d recordings are being played already", c->addr, play_max());
        reply(c, 453, "Not Enough Bandwidth", cseq, NULL, NULL, 0);
        return -1;
    }
    if (g_max && live_sessions() + rsp_count() - had >= g_max) {
        vg_log("rtsp: %s: %d clients already (rtsp_server.clients_max)", c->addr, g_max);
        reply(c, 453, "Not Enough Bandwidth", cseq, NULL, NULL, 0);
        return -1;
    }
    c->play = rsp_new(ch, sub, start, end);
    if (!c->play) {
        reply(c, 503, "Service Unavailable", cseq, NULL, NULL, 0);
        return -1;
    }
    c->ch = ch;
    c->sub = sub;
    c->play_start = start;
    c->play_end = end;
    c->play_origin = 0;
    return 0;
}

/* The recording's format: 1 known (*f), 0 the request waits for it
 * (kept, handled again when the player has it), -1 answered. */
static int play_format(rs_conn_t *c, const char *req, const char *cseq, rr_format_t *f)
{
    uint64_t first = 0;
    int rc = rsp_probe(c->play, f, &first);
    if (rc == RSP_PENDING) {
        free(c->pend);
        c->pend = strdup(req);
        if (!c->pend) {
            reply(c, 500, "Internal Server Error", cseq, NULL, NULL, 0);
            return -1;
        }
        c->pending = 1;
        c->pend_at = mono_us();
        return 0;
    }
    if (rc == RSP_NONE) {
        reply(c, 404, "Not Found", cseq, NULL, NULL, 0);
        return -1;
    }
    if (rc != RSP_OK) {
        reply(c, 503, "Service Unavailable", cseq, "Retry-After: 5\r\n", NULL, 0);
        return -1;
    }
    if (!c->play_origin) c->play_origin = first;
    return 1;
}

static void do_describe_play(rs_conn_t *c, const char *req, const char *url, const char *cseq)
{
    rr_format_t f;
    if (play_format(c, req, cseq, &f) <= 0) return;
    stream_tap_ps_t ps;
    memset(&ps, 0, sizeof ps);
    ps.codec = f.codec;
    ps.n = f.n_ps;
    for (int i = 0; i < f.n_ps && i < AU_NORM_PS_MAX; ++i) {
        memcpy(ps.ps[i], f.ps[i], f.ps_len[i]);
        ps.len[i] = f.ps_len[i];
    }
    struct sockaddr_in me;
    socklen_t ml = sizeof me;
    char ip[48] = "0.0.0.0";
    if (getsockname(c->fd, (struct sockaddr *)&me, &ml) == 0) inet_ntop(AF_INET, &me.sin_addr, ip, sizeof ip);
    char title[48], range[96], a[32], b[32];
    snprintf(title, sizeof title, "CAM%d %s playback", ch_no(c->ch), stream_name(c->sub));
    clock_text(c->play_origin, a, sizeof a);
    if (c->play_end) clock_text(c->play_end, b, sizeof b);
    if (c->onvif) snprintf(range, sizeof range, "clock=%s-%s", a, c->play_end ? b : "");
    else if (c->play_end) snprintf(range, sizeof range, "npt=0-%.3f", (double)(c->play_end - c->play_origin) / 1e6);
    else snprintf(range, sizeof range, "npt=0-");
    char sdp[2560], extra[600];
    int n = sdp_build(sdp, sizeof sdp, f.codec, &ps, &f.ai, ip, title, (unsigned long)mono_us(), range, c->onvif);
    if (n < 0) {
        reply(c, 500, "Internal Server Error", cseq, NULL, NULL, 0);
        return;
    }
    size_t ul = strlen(url);
    snprintf(extra, sizeof extra, "Content-Base: %s%s\r\nContent-Type: application/sdp\r\n", url,
             ul && url[ul - 1] == '/' ? "" : "/");
    reply(c, 200, "OK", cseq, extra, sdp, (size_t)n);
}

int rtsp_server_scale(const char *h, int *scale_q)
{
    char *end;
    while (*h == ' ' || *h == '\t') ++h;
    double v = strtod(h, &end);
    /* NaN passes every comparison below and is no int: refused first, as
     * is anything but the number (a parameter after ';' aside). */
    if (end == h || !isfinite(v) || (*end && !strchr(" \t;\r\n", *end)) || v == 0 || v > 64 || v < -64) return -1;
    int q = (int)(v * 4 + (v < 0 ? -0.5 : 0.5));
    *scale_q = q ? q : v < 0 ? -1 : 1;
    return 0;
}

/* A PLAY of a recording: what it asks for to the player; answered when
 * the player has started (play_answer). */
static void do_play_rec(rs_conn_t *c, const char *req, const char *url, const char *cseq)
{
    rs_play_req_t r;
    memset(&r, 0, sizeof r);
    r.scale_q = 4;
    r.ratectl = 1;
    char h[128];
    int clock = 0;
    if (header(req, "Range", h, sizeof h)) {
        int rc = rtsp_server_range(h, c->play_origin, &r.from_us, &r.to_us, &clock);
        if (rc < 0) {
            reply(c, 457, "Invalid Range", cseq, NULL, NULL, 0);
            return;
        }
        r.has_range = rc == 1;
    }
    if (header(req, "Scale", h, sizeof h)) {
        if (rtsp_server_scale(h, &r.scale_q) < 0) {
            reply(c, 400, "Bad Request", cseq, NULL, NULL, 0);
            return;
        }
        snprintf(r.scale, sizeof r.scale, "%.15s", h);
        r.scale[strcspn(r.scale, " ;\r\n")] = 0;
    }
    if (header(req, "Rate-Control", h, sizeof h) && !strncasecmp(h, "no", 2)) {
        /* as fast as the client takes it: forward or back, 1x either way */
        r.ratectl = 0;
        r.scale_q = r.scale_q < 0 ? -4 : 4;
    }
    if (header(req, "Frames", h, sizeof h) && !strncasecmp(h, "intra", 5)) {
        unsigned ms = h[5] == '/' ? (unsigned)strtoul(h + 6, NULL, 10) : 0;
        r.intra_ms = ms ? ms : 1;
    }
    if (!r.has_range && !c->play_at) r.to_us = c->play_end;
    if (r.has_range && !r.to_us && c->play_end && r.scale_q > 0) r.to_us = c->play_end;
    if (r.has_range && r.to_us && (r.scale_q < 0 ? r.to_us >= r.from_us : r.to_us <= r.from_us)) {
        reply(c, 457, "Invalid Range", cseq, NULL, NULL, 0);
        return;
    }
    r.cseq = (uint8_t)strtoul(cseq, NULL, 10);
    r.video = c->video;
    r.audio = c->audio;
    r.onvif = c->onvif;
    c->preq = r;
    c->range_clock = clock || c->onvif;
    snprintf(c->pend_url, sizeof c->pend_url, "%s", url);
    snprintf(c->pend_cseq, sizeof c->pend_cseq, "%s", cseq);
    /* Nothing sent until the answer: the packets of the new place after it. */
    c->playing = 0;
    c->pending = 2;
    rsp_play(c->play, &r);
}

static void range_text(const rs_conn_t *c, uint64_t us, char *out, size_t cap)
{
    if (c->range_clock) clock_text(us, out, cap);
    else snprintf(out, cap, "%.3f", us > c->play_origin ? (double)(us - c->play_origin) / 1e6 : 0.0);
}

static void play_answer(rs_conn_t *c)
{
    rs_play_ack_t a;
    rsp_played(c->play, &a);
    const rs_play_req_t *r = &c->preq;
    const char *url = c->pend_url, *cseq = c->pend_cseq;
    size_t ul = strlen(url);
    const char *slash = ul && url[ul - 1] == '/' ? "" : "/";
    char from[32], to[32] = "", extra[1200];
    range_text(c, a.from_us, from, sizeof from);
    if (a.to_us) range_text(c, a.to_us, to, sizeof to);
    int n = snprintf(extra, sizeof extra, "Range: %s=%s-%s\r\n", c->range_clock ? "clock" : "npt", from, to);
    if (r->scale[0]) n += snprintf(extra + n, sizeof extra - (size_t)n, "Scale: %s\r\n", r->scale);
    if (!r->ratectl) n += snprintf(extra + n, sizeof extra - (size_t)n, "Rate-Control: no\r\n");
    if (c->video && c->audio)
        n += snprintf(extra + n, sizeof extra - (size_t)n,
                      "RTP-Info: url=%s%strackID=0;seq=%u;rtptime=%u,url=%s%strackID=1;seq=%u;rtptime=%u\r\n", url,
                      slash, a.seq, (unsigned)a.ts, url, slash, a.aseq, (unsigned)a.ats);
    else if (c->audio)
        n += snprintf(extra + n, sizeof extra - (size_t)n, "RTP-Info: url=%s%strackID=1;seq=%u;rtptime=%u\r\n", url,
                      slash, a.aseq, (unsigned)a.ats);
    else
        n += snprintf(extra + n, sizeof extra - (size_t)n, "RTP-Info: url=%s%strackID=0;seq=%u;rtptime=%u\r\n", url,
                      slash, a.seq, (unsigned)a.ts);
    reply(c, 200, "OK", cseq, extra, NULL, 0);
    c->playing = 1;
    c->bye_sent = 0;
    /* A sender report before the first packet: players line the tracks
     * up by them, and one that comes later moves their clock. */
    if (r->ratectl) {
        if (c->video) send_sr(c, 0, 0);
        if (c->audio) send_sr(c, 1, 0);
    }
    c->sr_at = mono();
    if (!c->play_at) {
        c->play_at = mono();
        if (c->tcp) qos_mark(c->fd, QOS_VIDEO, 1);
    }
    char when[32];
    clock_text(a.from_us, when, sizeof when);
    vg_log("rtsp: %s%s%s plays CH%d %s recorded from %s%s at %s%s over %s%s", c->addr, c->user[0] ? " " : "",
           c->user, ch_no(c->ch), stream_name(c->sub), when, a.nothing ? " (nothing recorded there yet)" : "",
           r->scale[0] ? r->scale : "1", r->ratectl ? "x" : "x, as fast as it takes", c->tcp ? "TCP" : "UDP",
           c->audio && c->video ? ", with sound" : c->audio ? ", sound only" : "");
}

/* "Require: onvif-replay" is what a recording's session takes; any other
 * option there is answered 551 (RFC 2326 12.32). 0, or -1 answered. */
static int require_ok(rs_conn_t *c, const char *req, const char *cseq, int play)
{
    char h[256];
    if (!header(req, "Require", h, sizeof h)) return 0;
    char bad[256] = "";
    char *save = NULL;
    for (char *t = strtok_r(h, ", ", &save); t; t = strtok_r(NULL, ", ", &save)) {
        if (!strcasecmp(t, "onvif-replay")) c->onvif = 1;
        else if (strlen(bad) + strlen(t) + 3 < sizeof bad) snprintf(bad + strlen(bad), sizeof bad - strlen(bad), "%s%s", bad[0] ? ", " : "", t);
    }
    /* Live streams take a back channel's tag without one, as before. */
    if (!play || !bad[0]) return 0;
    char extra[300];
    snprintf(extra, sizeof extra, "Unsupported: %s\r\n", bad);
    reply(c, 551, "Option not supported", cseq, extra, NULL, 0);
    return -1;
}

/* One request: `req` is its header block, NUL-terminated. */
static void handle(rs_conn_t *c, char *req)
{
    char method[24], url[512], cseq[16] = "0", sess[64], auth[1024];
    if (sscanf(req, "%23s %511s RTSP/", method, url) != 2) {
        reply(c, 400, "Bad Request", cseq, NULL, NULL, 0);
        c->close_after = 1;
        return;
    }
    header(req, "CSeq", cseq, sizeof cseq);
    cseq[strspn(cseq, "0123456789")] = 0;

    if (!strcmp(method, "OPTIONS")) {
        reply(c, 200, "OK", cseq,
              "Public: OPTIONS, DESCRIBE, SETUP, PLAY, PAUSE, TEARDOWN, GET_PARAMETER, SET_PARAMETER\r\n", NULL, 0);
        return;
    }
    int ds = !strcmp(method, "DESCRIBE") || !strcmp(method, "SETUP");
    int ch = 0, sub = 0, play = 0;
    uint64_t pstart = 0, pend = 0;
    if (ds) play = rtsp_server_url(url, &ch, &sub, &pstart, &pend);
    else play = c->play != NULL;
    /* Live view needs the live permission, recordings the playback one.
     * The zero channel is the whole screen, its menus too: as the web
     * interface's Console and its camera 0, it needs the remote permission
     * besides, and so a login (no one has it without one). */
    int zero = play == 0 && (ds ? ch == STREAM_TAP_ZERO : c->st && c->ch == STREAM_TAP_ZERO);
    unsigned need = play > 0 ? PERM_PLAYBACK : zero ? PERM_LIVE | PERM_REMOTE : PERM_LIVE;
    if (zero && !g_auth) {
        vg_log("rtsp: %s: the zero channel needs a login with the remote permission (rtsp_server.auth is off)",
               c->addr);
        reply(c, 403, "Forbidden", cseq, NULL, NULL, 0);
        return;
    }
    if (g_auth) {
        unsigned perms = 0;
        int given = header(req, "Authorization", auth, sizeof auth) != NULL;
        int rc = given ? login(c, method, auth, &perms) : c->authed ? 1 : -1;
        if (rc == 1) {
            if (given) c->perms = perms;
            c->authed = 1;
            if ((c->perms & need) != need) {
                vg_log("rtsp: %s %s: its group has no %s permission", c->addr, c->user,
                       need == PERM_PLAYBACK ? "playback" : !(c->perms & PERM_LIVE) ? "live" : "remote");
                reply(c, 403, "Forbidden", cseq, NULL, NULL, 0);
                return;
            }
        } else {
            char ch[160];
            if (rc != -2) make_nonce(c->nonce);
            if (!c->nonce[0]) {
                vg_log("rtsp: %s: no random numbers for a login yet (just started); asked to retry", c->addr);
                reply(c, 503, "Service Unavailable", cseq, "Retry-After: 5\r\n", NULL, 0);
                return;
            }
            snprintf(ch, sizeof ch, "WWW-Authenticate: Digest realm=\"%s\", nonce=\"%s\"\r\n", USERS_REALM, c->nonce);
            reply(c, 401, "Unauthorized", cseq, ch, NULL, 0);
            return;
        }
    }
    if (header(req, "Session", sess, sizeof sess)) {
        sess[strcspn(sess, "; ")] = 0;
        if (strcmp(sess, c->session) && strcmp(method, "SETUP")) {
            reply(c, 454, "Session Not Found", cseq, NULL, NULL, 0);
            return;
        }
    }
    if (require_ok(c, req, cseq, play > 0) < 0) return;
    if (ds) {
        if (play < 0) {
            reply(c, 404, "Not Found", cseq, NULL, NULL, 0);
            return;
        }
        const char *tk = strstr(url, "/trackID=");
        int track = tk ? atoi(tk + 9) : 0;
        if (track != 0 && track != 1) {
            reply(c, 404, "Not Found", cseq, NULL, NULL, 0);
            return;
        }
        if (play) {
            if (player_for(c, cseq, ch, sub, pstart, pend) < 0) return;
            if (!strcmp(method, "DESCRIBE")) {
                do_describe_play(c, req, url, cseq);
            } else {
                rr_format_t f;
                if (play_format(c, req, cseq, &f) > 0) do_setup(c, req, cseq, ch, sub, track, 1);
            }
            return;
        }
        if (c->play && !c->st) play_drop(c);   /* a recording described, then the camera live */
        if (!strcmp(method, "DESCRIBE")) do_describe(c, url, cseq, ch, sub);
        else do_setup(c, req, cseq, ch, sub, track, 0);
    } else if (!strcmp(method, "PLAY")) {
        if (!c->st) reply(c, 455, "Method Not Valid in This State", cseq, NULL, NULL, 0);
        else {
            char base[512];
            snprintf(base, sizeof base, "%s", url);
            char *t = strstr(base, "/trackID=");
            if (t) *t = 0;
            if (c->play) do_play_rec(c, req, base, cseq);
            else do_play(c, base, cseq);
        }
    } else if (!strcmp(method, "PAUSE")) {
        if (!c->st) reply(c, 455, "Method Not Valid in This State", cseq, NULL, NULL, 0);
        else {
            c->playing = 0;
            if (c->play) rsp_pause(c->play);
            reply(c, 200, "OK", cseq, NULL, NULL, 0);
        }
    } else if (!strcmp(method, "TEARDOWN")) {
        reply(c, 200, "OK", cseq, NULL, NULL, 0);
        session_end(c, "teardown");
    } else if (!strcmp(method, "GET_PARAMETER") || !strcmp(method, "SET_PARAMETER")) {
        reply(c, 200, "OK", cseq, NULL, NULL, 0);
    } else {
        reply(c, 501, "Not Implemented", cseq, NULL, NULL, 0);
    }
}

/* Handle each whole request in the input; RTCP from the client is passed
 * over. A request waiting for a player holds the ones after it. -1: a
 * request too big to be one. */
static int conn_parse(rs_conn_t *c)
{
    for (;;) {
        if (!c->in_len) break;
        if (c->in[0] == '$') {                  /* interleaved RTCP from the client */
            if (c->in_len < 4) break;
            size_t len = 4 + ((size_t)c->in[2] << 8 | c->in[3]);
            if (c->in_len < len) {
                if (len > IN_CAP) return -1;
                break;
            }
            memmove(c->in, c->in + len, c->in_len - len);
            c->in_len -= len;
            continue;
        }
        if (c->pending || c->close_after) break;
        uint8_t *end = NULL;
        for (size_t i = 0; i + 4 <= c->in_len; ++i)
            if (!memcmp(c->in + i, "\r\n\r\n", 4)) {
                end = c->in + i + 4;
                break;
            }
        if (!end) {
            if (c->in_len == IN_CAP) return -1;     /* a request too big to be one */
            break;
        }
        size_t hl = (size_t)(end - c->in), body = 0;
        char req[IN_CAP + 1], v[16];
        memcpy(req, c->in, hl);
        req[hl] = 0;
        if (header(req, "Content-Length", v, sizeof v)) body = (size_t)strtoul(v, NULL, 10);
        if (hl + body > IN_CAP) return -1;
        if (c->in_len < hl + body) break;
        handle(c, req);
        memmove(c->in, c->in + hl + body, c->in_len - hl - body);
        c->in_len -= hl + body;
    }
    return 0;
}

/* Read what the client sent; handle each whole request. -1: gone. */
static int conn_read(rs_conn_t *c)
{
    if (c->in_len == IN_CAP) return c->pending ? 0 : -1;
    ssize_t n = recv(c->fd, c->in + c->in_len, IN_CAP - c->in_len, MSG_DONTWAIT);
    if (n == 0) return -1;
    if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? 0 : -1;
    c->in_len += (size_t)n;
    c->last_rx = mono();
    return conn_parse(c);
}

/* A request that waited for its player, now that it has the answer. */
static int conn_pending(rs_conn_t *c)
{
    if (!c->pending || !c->play) return 0;
    if (c->pending == 1) {
        if (rsp_probe(c->play, NULL, NULL) == RSP_PENDING) return 0;
        if (vg_debug() && c->pend_at)
            vg_log("rtsp: debug: a request waited %llu ms for its recording's format",
                   (unsigned long long)((mono_us() - c->pend_at) / 1000));
        c->pend_at = 0;
        char *r = c->pend;
        c->pend = NULL;
        c->pending = 0;
        if (r) handle(c, r);
        free(r);
    } else {
        if (rsp_played(c->play, NULL) != RSP_OK) return 0;
        c->pending = 0;
        play_answer(c);
    }
    return conn_parse(c);
}

/* RTCP (receiver reports) from a UDP client: it is still there. */
static void udp_read(int fd)
{
    uint8_t buf[1500];
    for (int k = 0; k < 64; ++k) {
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        ssize_t n = recvfrom(fd, buf, sizeof buf, MSG_DONTWAIT, (struct sockaddr *)&from, &fl);
        if (n < 0) return;
        for (int i = 0; i < CONN_MAX; ++i) {
            rs_conn_t *c = g_conns[i];
            if (c && c->st && !c->tcp && c->peer.sin_addr.s_addr == from.sin_addr.s_addr &&
                (ntohs(from.sin_port) == c->cport_rtcp || ntohs(from.sin_port) == c->cport ||
                 (c->audio && (ntohs(from.sin_port) == c->acport_rtcp || ntohs(from.sin_port) == c->acport))))
                c->last_rx = mono();
        }
    }
}

/* ---- the thread ------------------------------------------------------------------- */

static void read_config(void)
{
    unsigned gen = config_generation();
    if (gen == g_cfg_gen) return;
    vigil_config_t *cfg = malloc(sizeof *cfg);
    if (!cfg) return;
    config_get(cfg);
    g_cfg_gen = gen;
    g_auth = cfg->rtsp_server.auth;
    g_max = cfg->rtsp_server.clients_max;
    free(cfg);
}

static void tick(void)
{
    time_t now = mono();
    read_config();
    for (int i = 0; i < CONN_MAX; ++i) {
        rs_conn_t *c = g_conns[i];
        if (!c) continue;
        if (c->st && c->st->codec_changed) {
            conn_close(i, "the camera changed its codec");
            continue;
        }
        if (!c->st && now - c->last_rx > IDLE_SECS) {
            conn_close(i, "idle");
            continue;
        }
        if (c->st && !c->tcp && now - c->last_rx > SESSION_SECS + 5) {
            conn_close(i, "timed out");
            continue;
        }
        if (c->out_len > c->out_off && now - c->last_progress > STALL_SECS) {
            conn_close(i, "not reading");
            continue;
        }
        if (c->playing && c->pkts && now - c->sr_at >= SR_SECS) {
            c->sr_at = now;
            send_sr(c, 0, 0);
            if (c->audio && c->apkts) send_sr(c, 1, 0);
        }
    }
    for (int i = 0; i < STREAM_TAP_SLOTS * 2; ++i) {
        rs_stream_t *st = &g_streams[i];
        if (st->used && !st->clients && (now - st->idle_since >= LINGER_SECS || st->codec_changed))
            stream_drop(st);
    }
}

/* Where each stream's slowest client is: what is before it is kept only
 * for clients to come (ring_trim). */
static void streams_taken(void)
{
    uint64_t at[STREAM_TAP_SLOTS * 2];
    for (int i = 0; i < STREAM_TAP_SLOTS * 2; ++i) at[i] = UINT64_MAX;
    for (int i = 0; i < CONN_MAX; ++i) {
        const rs_conn_t *c = g_conns[i];
        if (!c || !c->st || c->play || !c->playing || c->wait_key) continue;
        size_t k = (size_t)(c->st - g_streams);
        if (c->pos < at[k]) at[k] = c->pos;
    }
    for (int i = 0; i < STREAM_TAP_SLOTS * 2; ++i) {
        rs_stream_t *st = &g_streams[i];
        if (!st->used) continue;
        pthread_mutex_lock(&st->lock);
        st->taken = at[i] < st->head ? at[i] : st->head;
        pthread_mutex_unlock(&st->lock);
    }
}

static void *server_thread(void *arg)
{
    vg_thread_name("rtsp-server");
    (void)arg;
    struct pollfd pf[4 + CONN_MAX];
    int map[4 + CONN_MAX];
    time_t last_tick = mono();
    while (!g_stop) {
        int n = 0;
        pf[n] = (struct pollfd){ g_wake[0], POLLIN, 0 };
        map[n++] = -1;
        int conns = 0;
        for (int i = 0; i < CONN_MAX; ++i) conns += g_conns[i] != NULL;
        pf[n] = (struct pollfd){ g_lfd, conns < CONN_MAX ? POLLIN : 0, 0 };
        map[n++] = -2;
        for (int u = 0; u < 2; ++u)
            if (g_udp[u] >= 0) {
                pf[n] = (struct pollfd){ g_udp[u], POLLIN, 0 };
                map[n++] = -3 - u;
            }
        for (int i = 0; i < CONN_MAX; ++i) {
            rs_conn_t *c = g_conns[i];
            if (!c) continue;
            pf[n] = (struct pollfd){ c->fd, (short)(POLLIN | (c->out_len > c->out_off ? POLLOUT : 0)), 0 };
            map[n++] = i;
        }
        int rc = poll(pf, (nfds_t)n, g_behind ? UDP_TURN_MS : 500);
        g_behind = 0;
        if (rc < 0 && errno != EINTR) break;
        for (int k = 0; rc > 0 && k < n; ++k) {
            if (!pf[k].revents) continue;
            if (map[k] == -1) {
                /* Drained before the flag is cleared: a wake in between
                 * finds it still set and writes nothing, and what it
                 * announced is sent below. */
                char b[64];
                while (read(g_wake[0], b, sizeof b) > 0) {}
                atomic_store(&g_wake_pending, 0);
            } else if (map[k] == -2) {
                conn_accept();
            } else if (map[k] <= -3) {
                udp_read(g_udp[-3 - map[k]]);
            } else {
                rs_conn_t *c = g_conns[map[k]];
                if (!c) continue;
                if ((pf[k].revents & (POLLIN | POLLHUP | POLLERR)) && conn_read(c) < 0) {
                    conn_close(map[k], "closed");
                    continue;
                }
            }
        }
        /* Every client, whatever woke the thread: new packets are what
         * usually does, or a player with the answer a request waits for. */
        for (int i = 0; i < CONN_MAX; ++i) {
            rs_conn_t *c = g_conns[i];
            if (c && c->pending && conn_pending(c) < 0) {
                conn_close(i, "closed");
                continue;
            }
            if (c && media_pump(c) < 0) conn_close(i, c->close_after ? "done" : "closed");
        }
        streams_taken();
        time_t now = mono();
        if (now != last_tick) {
            last_tick = now;
            tick();
        }
    }
    for (int i = 0; i < CONN_MAX; ++i) conn_close(i, "stopping");
    for (int i = 0; i < STREAM_TAP_SLOTS * 2; ++i)
        if (g_streams[i].used) stream_drop(&g_streams[i]);
    free(g_spare);
    g_spare = NULL;
    /* the players end on their own, out of their reads */
    rsp_wait_all(5000);
    return NULL;
}

static void close_fd(int *fd)
{
    if (*fd >= 0) {
        qos_forget(*fd);
        close(*fd);
    }
    *fd = -1;
}

/* A UDP socket on `port`, or -1. */
static int udp_bind(int port)
{
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port),
                             .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        if (fd >= 0) close(fd);
        return -1;
    }
    /* A keyframe goes out as a burst of packets. */
    int sz = 512 << 10;
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof sz);
    return fd;
}

/* What runs, for rtsp_server_listening (Network -> Ports). */
static pthread_mutex_t g_state_lock = PTHREAD_MUTEX_INITIALIZER;
static int             g_listening;
static char            g_listen_on[24], g_why[160];

static void set_state(int on, const char *why)
{
    pthread_mutex_lock(&g_state_lock);
    g_listening = on;
    if (on) snprintf(g_listen_on, sizeof g_listen_on, "0.0.0.0:%d", g_port);
    else g_listen_on[0] = 0;
    snprintf(g_why, sizeof g_why, "%s", why);
    pthread_mutex_unlock(&g_state_lock);
}

int rtsp_server_listening(char *listen, size_t cap, char *why, size_t wcap)
{
    pthread_mutex_lock(&g_state_lock);
    int on = g_listening;
    if (listen && cap) snprintf(listen, cap, "%s", g_listen_on);
    if (why && wcap) snprintf(why, wcap, "%s", g_why);
    pthread_mutex_unlock(&g_state_lock);
    return on;
}

/* Serve on `port`: 0, or -1 with `err` (nothing runs then). */
static int serve(int port, int auth, char *err, size_t cap)
{
    g_port = port;
    g_lfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int one = 1;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port),
                             .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (g_lfd >= 0) setsockopt(g_lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (g_lfd < 0 || bind(g_lfd, (struct sockaddr *)&a, sizeof a) < 0 || listen(g_lfd, 16) < 0) {
        snprintf(err, cap, "port %d: %s", port, strerror(errno));
        close_fd(&g_lfd);
        return -1;
    }
    fcntl(g_lfd, F_SETFL, fcntl(g_lfd, F_GETFL) | O_NONBLOCK);
    /* Requests are management; a connection becomes video at its PLAY,
     * and the UDP ports carry only RTP and RTCP. */
    qos_mark(g_lfd, QOS_MANAGEMENT, 1);
    for (int p = UDP_PORT_FIRST; p < UDP_PORT_FIRST + 200; p += 2) {
        g_udp[0] = udp_bind(p);
        g_udp[1] = g_udp[0] >= 0 ? udp_bind(p + 1) : -1;
        if (g_udp[1] >= 0) {
            g_udp_port = p;
            break;
        }
        close_fd(&g_udp[0]);
    }
    if (g_udp[0] < 0) vg_log("rtsp: no UDP port pair free from %d; RTP over TCP only", UDP_PORT_FIRST);
    for (int u = 0; u < 2; ++u)
        if (g_udp[u] >= 0) qos_mark(g_udp[u], QOS_VIDEO, 1);
    if (pipe(g_wake) < 0) {
        snprintf(err, cap, "no pipe: %s", strerror(errno));
        goto fail;
    }
    for (int i = 0; i < 2; ++i) {
        fcntl(g_wake[i], F_SETFL, fcntl(g_wake[i], F_GETFL) | O_NONBLOCK);
        fcntl(g_wake[i], F_SETFD, FD_CLOEXEC);
    }
    atomic_store(&g_wake_pending, 0);
    g_stop = 0;
    if (pthread_create(&g_thread, NULL, server_thread, NULL) != 0) {
        snprintf(err, cap, "cannot start its thread");
        goto fail;
    }
    g_up = 1;
    stream_tap_standby(1);
    if (g_udp[0] >= 0)
        vg_log("rtsp: listening on port %d (RTP/UDP from %d-%d)%s", port, g_udp_port, g_udp_port + 1,
               auth ? "" : " WITHOUT authentication (rtsp_server.auth is off)");
    else
        vg_log("rtsp: listening on port %d%s", port, auth ? "" : " WITHOUT authentication (rtsp_server.auth is off)");
    return 0;
fail:
    close_fd(&g_lfd);
    close_fd(&g_udp[0]);
    close_fd(&g_udp[1]);
    close_fd(&g_wake[0]);
    close_fd(&g_wake[1]);
    return -1;
}

static void unserve(void)
{
    if (!g_up) return;
    g_stop = 1;
    wake();
    pthread_join(g_thread, NULL);
    g_up = 0;
    stream_tap_standby(0);
    close_fd(&g_lfd);
    close_fd(&g_udp[0]);
    close_fd(&g_udp[1]);
    close_fd(&g_wake[0]);
    close_fd(&g_wake[1]);
}

/* The main thread's: g_cfg_gen is the server thread's own (read_config).
 * Marking a generation read here, as this did, kept the thread from
 * taking that generation's auth and clients_max whenever the main thread's
 * rtsp_server_apply came first: a changed auth did not count until the
 * next restart. */
static int read_section(config_rtsp_server_t *rs)
{
    vigil_config_t *cfg = malloc(sizeof *cfg);
    if (!cfg) return -1;
    config_get(cfg);
    *rs = cfg->rtsp_server;
    free(cfg);
    return 0;
}

int rtsp_server_start(void)
{
    static int locks_made;
    if (!locks_made) {
        for (int i = 0; i < STREAM_TAP_SLOTS * 2; ++i) pthread_mutex_init(&g_streams[i].lock, NULL);
        locks_made = 1;
    }
    config_rtsp_server_t rs;
    if (read_section(&rs) < 0) return -1;
    g_enabled = rs.enabled;
    g_port = rs.port;
    g_auth = rs.auth;
    g_max = rs.clients_max;
    if (!rs.enabled) {
        vg_log("rtsp: off (rtsp_server.enabled)");
        set_state(0, "off: rtsp_server.enabled is off");
        return 0;
    }
    char err[160];
    if (serve(rs.port, rs.auth, err, sizeof err) < 0) {
        vg_log("rtsp: cannot listen: %s; running without the RTSP server", err);
        set_state(0, err);
        return -1;
    }
    set_state(1, "");
    return 0;
}

void rtsp_server_stop(void)
{
    unserve();
    set_state(0, "stopped");
}

/* The port setting back to what runs (`port`), so the file says it. */
static void put_port_back(int port)
{
    char *json = config_get_json("rtsp_server", 0);
    cJSON *doc = json ? cJSON_Parse(json) : NULL;
    free(json);
    if (!doc) return;
    cJSON_ReplaceItemInObjectCaseSensitive(doc, "port", cJSON_CreateNumber(port));
    char *body = cJSON_PrintUnformatted(doc);
    schema_errors_t errs = { 0 };
    if (!body || config_put_json("rtsp_server", body, strlen(body), &errs) != CONFIG_OK)
        vg_log("rtsp_server.port: cannot put %d back: %s", port, errs.n ? errs.e[0].msg : "out of memory");
    free(body);
    cJSON_Delete(doc);
}

void rtsp_server_apply(void)
{
    config_rtsp_server_t rs;
    if (read_section(&rs) < 0) return;
    if (rs.enabled == g_enabled && (!rs.enabled || rs.port == g_port)) return;
    int was_on = g_up, was_port = g_port;
    unserve();
    g_enabled = rs.enabled;
    g_auth = rs.auth;
    g_max = rs.clients_max;
    if (!rs.enabled) {
        vg_log("rtsp: off (rtsp_server.enabled)");
        set_state(0, "off: rtsp_server.enabled is off");
        return;
    }
    char err[160];
    if (serve(rs.port, rs.auth, err, sizeof err) == 0) {
        vg_log("rtsp: now on port %d", rs.port);
        set_state(1, "");
        return;
    }
    /* The port was taken since the store checked it: back where it was. */
    vg_log("rtsp_server.port %d: %s", rs.port, err);
    events_push(0, "rtsp port: %.24s", err);
    char why[200];
    snprintf(why, sizeof why, "port %d refused: %s", rs.port, err);
    if (was_on && serve(was_port, rs.auth, err, sizeof err) == 0) {
        set_state(1, why);
        put_port_back(was_port);
    } else {
        set_state(0, why);
    }
}
