/* SPDX-License-Identifier: GPL-3.0-or-later */
/* netip_srv.c — vigild as a NETIP device (see netip_srv.h).
 *
 * The protocol as XM's documents give it (netip_proto.h) and as XM
 * devices behave towards their clients. Its sources, besides XM's 2013
 * protocol document (DVRIP/NETIP 1.0, which has none of the analytics):
 * XM's NetSDK of 2020 (netsdk.h: SDK_SearchByTimeResult for 1444, the
 * file subtype letters, the event and capability names) and the NetSdk of
 * XM's VMS client (2024-25: the 1362 channel abilities, OPBreviaryPic's
 * replies, SetIntelligentType's names, the AlarmInfo names it knows), both
 * read as binaries; OpenIPC/majestic#375 for OPIntelAnalysePushImg's
 * records; OpenIPC/vigil#60's stock captures (OPSCalendar's Mask, the
 * 2062 claim). Inferred, not seen on the wire: the 0x1FE frame of
 * OPBreviaryPic's pictures (how VMS reads them). 1444's nibble order is as
 * XMEye draws it (OpenIPC/vigil#136).
 * As XM devices behave:
 *   - login (1000) with the 8-character hash of the password; the reply
 *     says "DeviceType " (with the space: python-dvr reads that key),
 *     the channels and the keepalive interval;
 *   - live view: an OPMonitor Claim (1413) on a connection, then an
 *     OPMonitor Start (1410). XM's clients claim on a new connection that
 *     never logs in, with the session's id in the header, and start on
 *     the logged-in one: the media goes to the claiming connection and the
 *     start is answered (1411). python-dvr and vigil's own source claim
 *     and start on the logged-in connection and read media from it at
 *     once, so there the start gets no answer (a JSON reply among the
 *     media would be taken for a frame);
 *   - media as 1412 messages of at most 8 KiB, each frame its XM header
 *     and payload, the channel in the header's byte 12, sequence from 1;
 *     the camera's sound among the pictures as 0x1FA frames, its codec in
 *     XM's numbering (audio_fmt.h: 14 G.711A, 10 G.711U, 26 AAC in ADTS
 *     frames, 0x30 Opus, vigil's own). XM's clients play G.711; what they
 *     make of AAC and Opus is theirs to say, vigil's NETIP source plays
 *     all of them.
 * Besides live view, by the logged-in user's permissions: PTZ (1400:
 * moves, presets, tours), the clock and a reboot (1450: OPTimeSetting,
 * OPMachine), camera alarms and licence plate reads pushed as AlarmInfo
 * (1504) after a 1500, recordings by XM's event letters (OPFileQuery 1440)
 * and the month's days with them (OPSCalendar 1446),
 * snapshots (1560, the JPEG as the reply's body), the disks
 * (StorageInfo) and the cameras' state (NetWork.ChnStatus). The other
 * configurations clients read are answered from the channels' status;
 * configuration writes are refused (107, no permission), unknown
 * configurations get 607 (no such configuration) and unknown messages a
 * plain OK, each logged once.
 *
 * Encrypted as an XM camera does (netip_crypt.h), when the client asks:
 * a claim on session 99999, or 1010, gets our key; its login (1000) comes
 * wrapped with it, with a key for the bodies of all but the media's and a
 * few other messages, both ways.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netpacket/packet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include "alarm.h"
#include "api.h"
#include "api_int.h"
#include "audio_dec.h"
#include "audio_fmt.h"
#include "auth.h"
#include "au_blk.h"
#include "cam_events.h"
#include "camset.h"
#include "cJSON.h"
#include "channel.h"
#include "disc_proto.h"
#include "events.h"
#include "hal.h"
#include "discovery.h"
#include "cam_addr.h"
#include "log.h"
#include "mem_budget.h"
#include "logbook.h"
#include "logs.h"
#include "md5.h"
#include "mgmt.h"
#include "config_mode.h"
#include "netip_crypt.h"
#include "netip_play.h"
#include "netip_proto.h"
#include "rec_read.h"
#include "netip_srv.h"
#include "ai_push.h"
#include "plate.h"
#include "detect.h"
#include "ai_img.h"
#include "ptz.h"
#include "rec_store.h"
#include "secret.h"
#include "vg_qos.h"
#include "key_req.h"
#include "stream_tap.h"
#include "talk.h"
#include "sys_net.h"
#include "users.h"
#include "view_mem.h"
#include "vg_random.h"
#include "vg_thread.h"

#ifndef VIGIL_VERSION
#define VIGIL_VERSION "0"
#endif

/* Connections, logged in or carrying media: a client opens one for every
 * stream it shows, so every camera's main and sub-stream to three clients
 * at once. There is no limit on the streams themselves; this one keeps
 * the process its file descriptors, which the recordings need first. */
#define CONN_MAX     256
/* What may wait for a client, at most: references to the pictures every
 * viewer of the stream shares (view_mem.h), a GOP to start from included. */
#define QUEUE_MAIN   (4u << 20)
#define QUEUE_SUB    (1u << 20)
#define MEDIA_SNDBUF (96 << 10)         /* a media socket's, doubled by the kernel: left to grow, one
                                         * stalled client's takes hundreds of KiB a stream */
#define SNDBUF_ALL   (16 * MEDIA_SNDBUF)    /* ... every stream's together: past sixteen, each less */
#define SNDBUF_MIN   (24 << 10)         /* 4 Mbit/s over a 90 ms round trip, doubled */
#define CONN_STACK   (256u << 10)       /* a connection's thread: the default may be 8 MiB, and a 32-bit
                                         * board has no room for that hundreds of times */
#define RX_FIRST     1024               /* its requests' buffer, grown to the message (REQ_MAX) */
#define CHUNK        8192               /* media bytes per message, as XM devices send */
#define REQ_MAX      (32u << 10)        /* a request's body; XM's are 16 KiB at most */
#define ALIVE_SECS   20                 /* the keepalive interval clients are given */
/* The session a client claims with to ask whether the device encrypts:
 * 99999, no login's (session_id). */
#define SESSION_ENC  0x0001869Fu
#define LOGIN_SECS   15                 /* to log in or claim after connecting */
#define SEND_SECS    5                  /* a client that takes no data this long is gone */
#define BURST        (512u << 10)       /* media sent between looks at the requests */
#define VIA_CONNS    192                /* the plugins' clients' connections, together: the rest stay the LAN's */
#define VIA_WAITING  16                 /* ... not logged in yet, of a plugin */
#define VIA_FAILS    20                 /* wrong logins through a plugin, whoever sent them, in LOCK_SECS */
#define FAILS_MAX    5                  /* wrong logins from an address ... */
#define LOCK_SECS    60                 /* ... lock it out this long */
#define SEARCH_RATE  20                 /* search answers a second, at most */
#define TOLD_MAX     64
#define ALARMS_Q     16                 /* AlarmInfo pushes waiting for a connection's thread */
#define AIQ_MAX      12                 /* AI push records waiting for one (the oldest dropped) */
#define AIQ_BYTES    (6u << 20)         /* ... their bytes at most, a connection; all
                                         * connections' together: mem_budget()->netip_ai */
#define AIQ_BURST    2                  /* records sent a turn of the connection's loop */
#define AI_CHUNK     (32u << 10)        /* a record's bytes a message, the rest in the next */
#define PTZ_HOLD     10000              /* ms a started PTZ move runs without its stop: XM's
                                         * clients send the stop when the button is let go */

enum { MON_NONE, MON_CLAIMED, MON_START, MON_ON };
enum { PB_NONE, PB_CLAIMED, PB_START, PB_ON };
enum { TK_NONE, TK_CLAIMED, TK_START, TK_ON };
#define FQ_WINDOW_S  (6 * 3600)        /* a file query reads the store this much at a time */
#define FILES_PAGE   64                 /* OPFileQuery items an answer, as XM devices: the client asks on */
#define PB_BURST     (1u << 20)         /* playback bytes sent between looks at the requests */

/* A frame waiting for a client: XM's header, and the camera's access unit
 * (a reference, view_mem.h) or, for sound, its bytes. */
typedef struct frame {
    struct frame   *next;
    const au_blk_t *blk;
    size_t          own_len;
    uint8_t         hl, head[NETIP_FRAME_HEAD];
    uint8_t         own[];
} frame_t;

typedef struct {
    int             used, done;         /* slot taken; its thread has ended (to join) */
    pthread_t       th;
    int             fd;
    int             wake;               /* an eventfd: media queued, or end: wakes the thread */
    uint32_t        peer;               /* IPv4, host order; 0 a plugin's client whose address is not known */
    char            peer_s[48];         /* ... and how it came: "198.51.100.7 (P2P)" */
    int             via;                /* 0 to our own port; the plugin that brought it (netip_origin_t) */
    int             via_level;          /* the account's right to it: RIGHT_VIEW, RIGHT_FULL */
    char            via_right[USERS_RIGHT_MAX];
    int             via_def;
    atomic_int      kill;
    time_t          since, last_rx;
    /* Under g_lock (other connections look them up). */
    uint32_t        session;            /* logged in: its session; 0 not */
    uint32_t        owner;              /* a media connection: the session it serves */
    unsigned        perms;
    char            user[USERS_NAME_MAX];
    int             mon, mon_ch, mon_sub;
    int             counted;            /* in g_streams */
    int             mon_self;           /* the logged-in connection carries its own media */
    int             pend, pend_ch, pend_sub;    /* a start that came before its claim */
    /* The media queue, oldest first. */
    pthread_mutex_t qlock;
    int             q_open;
    frame_t        *q_head, *q_tail;
    size_t          q_bytes;            /* waiting or being sent */
    int             need_key;
    int             started;            /* its first keyframe is in */
    int             too_big;            /* a picture larger than the queue was logged */
    int             audio_told;         /* a sound XM's frames cannot carry was logged */
    unsigned        dropped;            /* frames a full queue lost */
    stream_tap_t   *tap;
    /* The tap's thread only. */
    unsigned        fps, fcount;
    struct timespec f_t0;
    uint32_t        mseq;
    /* The connection's thread only. */
    uint8_t        *rx;
    size_t          rx_len, rx_cap;
    /* Under g_lock: a recording claimed (1424) and started (1420) on this
     * connection; what its logged-in connection asks of it meanwhile. */
    int             pb, pb_ch, pb_sub, pb_dl, pb_self;
    uint64_t        pb_pic_id;              /* a picture file's download: its detection, 0 none */
    int             pb_pic_n, pb_pic_sent;  /* ... which picture, and whether it went */
    uint8_t        *pb_pic;                 /* ... its JPEG, read at the start */
    size_t          pb_pic_len;
    time_t          pb_from, pb_to;
    int             pb_pend, pb_pend_dl;    /* on a logged-in one: a start before its claim */
    int             pb_pend_ok, pb_pend_ch, pb_pend_sub;    /* that start's target (pb_pend_ok) */
    int             pb_pend_named;                          /* ... naming its channel and stream */
    time_t          pb_pend_from, pb_pend_to;
    int             pb_speed, pb_pause;     /* asked: 0 nothing, else the speed / 1 pause 2 go on */
    int             pb_smart, pb_smart_speed;   /* SetIntelligentType asked, its quiet parts' speed */
    unsigned        pb_smart_mask;              /* ... the REC_EV_* types played at the speed set */
    int             pb_stop;
    unsigned        pb_seq;                 /* its claim's order: the newest a session's Start takes */
    int             pb_kept;                /* a media connection's played and kept for the next Start */
    nplay_t        *play;                   /* the connection's thread only */
    /* Under g_lock: talk claimed (1434) on this connection and started
     * (1430); the session itself the connection's thread's. */
    int             tk, tk_ch, tk_self, tk_stop;
    talk_sess_t    *talk;
    /* Under g_lock: alarms subscribed (1500), and those to send. */
    int             guard;
    int             al_n;
    struct { int ch; unsigned type; int active; time_t t; char plate[PLATE_TEXT]; } al[ALARMS_Q];
    /* The last full page of OPFileQuery: the client asks for the next
     * from its last item's BeginTime, which the files starting in that
     * second (fq_skip of them were sent) would repeat. */
    int             fq_valid, fq_skip;
    char            fq_key[160];        /* the search: channel, stream, range, kinds, plate, type */
    /* AI pushes (OPIntelAnalysePushImg): per channel the kinds asked
     * (AI_SUB_*) and the pictures (ImgTypeMsk: 1 whole, 2 target); a
     * second connection that claimed a session's pushes; the records
     * waiting for this connection's thread. */
    uint8_t         ai_k[CHANNEL_MAX], ai_m[CHANNEL_MAX][3];   /* ai_m: per kind (plate, human, face) */
    int             ai_claim;
    struct { uint8_t *b; size_t n; uint16_t id; } aq[AIQ_MAX];
    int             aq_n;
    size_t          aq_bytes;
    int             aq_sending;             /* aq[0] is being sent: not to be dropped */
    time_t          fq_from;
    /* Its client's key, once it encrypts (netip_crypt.h). Changed by the
     * connection's thread under g_lock, which the others read it under. */
    int             enc;
    uint8_t         aes[NETIP_AES_KEY];
} conn_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static conn_t          g_conn[CONN_MAX];
static int             g_streams;       /* live streams going, under g_lock */
static pthread_t       g_listen_th;
static pthread_mutex_t g_take = PTHREAD_MUTEX_INITIALIZER;     /* g_running, against netip_server_take */
static int             g_running, g_tcp = -1, g_udp = -1, g_stop_pipe[2] = { -1, -1 };
static int             g_evsub = -1;    /* cam_events subscription: the AlarmInfo pushes */
static int             g_platesub = -1; /* the plate hub's: PlateDetect */
static int             g_shotsub = -1;  /* ai_img's: OPIntelAnalysePushImg */
static size_t          g_aq_all;        /* the AI records waiting in all queues, bytes (under g_lock) */
static atomic_int      g_plates_seen;   /* a confirmed plate read since the server started */
static atomic_int      g_stop;
static config_netip_server_t g_cfg;
static char            g_platform[48];
static pthread_mutex_t g_sn_lock = PTHREAD_MUTEX_INITIALIZER;  /* the two serials, and telling discovery */
static char            g_serial[24], g_given_sn[40];    /* our own; the one a plugin gives us */

/* Wrong logins: per address and way in, and of each plugin's clients
 * together, apart, so that neither pushes the other out. Under g_lock. */
typedef struct { uint32_t ip; int via, fails; time_t last, until; } fail_t;
static fail_t g_fail[32], g_fail_via[CONFIG_PLUGINS + 1];       /* the second by `via` */
static struct { int msgid; char name[40]; } g_told[TOLD_MAX];         /* under g_lock */
static int g_ntold;
static pthread_t       g_key_th;        /* makes the RSA key; the main thread's */
static int             g_key_th_on;     /* ... to be joined */

static time_t mono(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

/* Say a request we do not serve once per process, not at every login. */
static void tell_once(int msgid, const char *name, const char *what)
{
    pthread_mutex_lock(&g_lock);
    int seen = 0;
    for (int i = 0; i < g_ntold && !seen; ++i)
        seen = g_told[i].msgid == msgid && !strncmp(g_told[i].name, name, sizeof g_told[i].name - 1);
    if (!seen && g_ntold < TOLD_MAX) {
        g_told[g_ntold].msgid = msgid;
        snprintf(g_told[g_ntold].name, sizeof g_told[g_ntold].name, "%s", name);
        ++g_ntold;
    }
    pthread_mutex_unlock(&g_lock);
    if (!seen) vg_log("netip server: %s: msg %d%s%s", what, msgid, name[0] ? " " : "", name);
}

/* ---- this device: addresses, serial ------------------------------------------------- */

/* The interface holding `addr` (host order), or the first that is up and
 * not loopback when addr is 0: name and what it has (sys_net.h). */
static int iface_of(uint32_t addr, char *name, size_t cap)
{
    struct ifaddrs *ifa = NULL;
    if (getifaddrs(&ifa) < 0) return -1;
    int rc = -1;
    for (struct ifaddrs *i = ifa; i && rc < 0; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !(i->ifa_flags & IFF_UP)) continue;
        uint32_t a = ntohl(((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr);
        if (addr ? a == addr : !(i->ifa_flags & IFF_LOOPBACK)) {
            snprintf(name, cap, "%s", i->ifa_name);
            rc = 0;
        }
    }
    freeifaddrs(ifa);
    return rc;
}

static void serial_now(char *out, size_t cap)
{
    pthread_mutex_lock(&g_sn_lock);
    snprintf(out, cap, "%s", g_given_sn[0] ? g_given_sn : g_serial);
    pthread_mutex_unlock(&g_sn_lock);
}

/* What the search answer and NetWork.NetCommon say about us, reached at
 * `addr` (host order). */
static void this_device(uint32_t addr, disc_device_t *d)
{
    memset(d, 0, sizeof *d);
    char ifn[IF_NAMESIZE] = "";
    disc_ip_str(addr, d->ip, sizeof d->ip);
    if (iface_of(addr, ifn, sizeof ifn) == 0) {
        net_status_t st;
        net_status(ifn, &st);
        snprintf(d->mac, sizeof d->mac, "%s", st.mac);
        if (!strcmp(st.address, d->ip)) {
            snprintf(d->mask, sizeof d->mask, "%s", st.netmask);
            snprintf(d->gateway, sizeof d->gateway, "%s", st.gateway);
        }
    }
    if (!d->mask[0]) snprintf(d->mask, sizeof d->mask, "255.255.255.0");
    gethostname(d->name, sizeof d->name - 1);
    serial_now(d->serial, sizeof d->serial);
    snprintf(d->version, sizeof d->version, "V" VIGIL_VERSION ".vigil");
    d->netip_port = g_cfg.port;
    d->http_port = 80;
    d->channels = channels_count();
}

/* The serial clients tell devices apart by: XM's are 16 hex digits; ours
 * the MAC of the first Ethernet interface (else any but loopback), so it
 * stays the same across restarts, whether or not it has an address yet. */
static void make_serial(void)
{
    char hex[13] = "";
    struct ifaddrs *ifa = NULL;
    if (getifaddrs(&ifa) == 0) {
        for (int pass = 0; pass < 2 && !hex[0]; ++pass)
            for (struct ifaddrs *i = ifa; i && !hex[0]; i = i->ifa_next) {
                if (!i->ifa_addr || i->ifa_addr->sa_family != AF_PACKET || (i->ifa_flags & IFF_LOOPBACK)) continue;
                if (!pass && strncmp(i->ifa_name, "eth", 3)) continue;
                const struct sockaddr_ll *ll = (const struct sockaddr_ll *)i->ifa_addr;
                unsigned any = 0;
                for (int k = 0; k < 6 && ll->sll_halen == 6; ++k) any |= ll->sll_addr[k];
                if (!any) continue;
                for (int k = 0; k < 6; ++k) snprintf(hex + 2 * k, 3, "%02X", ll->sll_addr[k]);
            }
        freeifaddrs(ifa);
    }
    if (!hex[0]) {
        /* No MAC to be had: the host name's, stable as well. */
        char host[64] = "";
        uint8_t d[16];
        gethostname(host, sizeof host - 1);
        md5_raw(host, strlen(host), d);
        for (int i = 0; i < 6; ++i) snprintf(hex + 2 * i, 3, "%02X", d[i]);
    }
    pthread_mutex_lock(&g_sn_lock);
    snprintf(g_serial, sizeof g_serial, "0000%s", hex);
    pthread_mutex_unlock(&g_sn_lock);
}

/* ---- sending -------------------------------------------------------------------------- */

static int send_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    while (len) {
        ssize_t r = send(fd, p, len, MSG_NOSIGNAL);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;              /* SO_SNDTIMEO: a client that takes nothing */
        p += r;
        len -= (size_t)r;
    }
    return 0;
}

/* All of `iov` (changed on the way), as send_all. */
static int sendv_all(int fd, struct iovec *iov, int n)
{
    while (n > 0) {
        struct msghdr m = { .msg_iov = iov, .msg_iovlen = (size_t)n };
        ssize_t r = sendmsg(fd, &m, MSG_NOSIGNAL);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        size_t l = (size_t)r;
        while (n > 0 && l >= iov->iov_len) {
            l -= iov->iov_len;
            ++iov;
            --n;
        }
        if (n > 0) {
            iov->iov_base = (uint8_t *)iov->iov_base + l;
            iov->iov_len -= l;
        }
    }
    return 0;
}

/* One message, its body `a` then `b`: encrypted once the client is,
 * except those that never are. */
static int send_msg(conn_t *c, netip_hdr_t *h, const void *a, size_t al, const void *b, size_t bl)
{
    char *sealed = NULL;
    if (c->enc && al + bl && !netip_is_clear(h->msgid)) {
        uint8_t *whole = NULL;
        if (bl) {
            whole = malloc(al + bl);
            if (!whole) return -1;
            memcpy(whole, a, al);
            memcpy(whole + al, b, bl);
        }
        sealed = netip_body_seal(c->aes, whole ? whole : a, al + bl, &al);
        free(whole);
        if (!sealed) return -1;
        a = sealed;
        bl = 0;
    }
    uint8_t hdr[NETIP_HDR_LEN];
    h->len = (uint32_t)(al + bl);
    netip_hdr_put(hdr, h);
    struct iovec iov[3] = { { hdr, sizeof hdr }, { (void *)a, al }, { (void *)b, bl } };
    int rc = sendv_all(c->fd, iov, bl ? 3 : al ? 2 : 1);
    free(sealed);
    return rc;
}

static void hex_session(uint32_t s, char out[12]) { snprintf(out, 12, "0x%08X", s); }

/* A JSON reply (+ "\n\0") to request `req`, `sess` in its header; deletes
 * `doc`. */
static int reply_as(conn_t *c, const netip_hdr_t *req, cJSON *doc, uint32_t sess)
{
    char *text = doc ? cJSON_PrintUnformatted(doc) : NULL;
    cJSON_Delete(doc);
    if (!text) return -1;
    netip_hdr_t h = { .version = 1, .session = sess, .seq = req->seq, .msgid = (uint16_t)(req->msgid + 1) };
    int rc = send_msg(c, &h, text, strlen(text), "\n", 2);
    free(text);
    return rc;
}

static int reply(conn_t *c, const netip_hdr_t *req, cJSON *doc)
{
    pthread_mutex_lock(&g_lock);
    uint32_t sess = c->session ? c->session : c->owner;
    pthread_mutex_unlock(&g_lock);
    return reply_as(c, req, doc, sess);
}

/* {"Name": name, "Ret": ret, "SessionID": ...}, for adding to. */
static cJSON *answer(conn_t *c, const char *name, int ret)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) return NULL;
    char s[12];
    pthread_mutex_lock(&g_lock);
    hex_session(c->session ? c->session : c->owner, s);
    pthread_mutex_unlock(&g_lock);
    cJSON_AddStringToObject(o, "Name", name);
    cJSON_AddNumberToObject(o, "Ret", ret);
    cJSON_AddStringToObject(o, "SessionID", s);
    return o;
}

static int reply_ret(conn_t *c, const netip_hdr_t *req, const char *name, int ret)
{
    return reply(c, req, answer(c, name, ret));
}

/* ---- the media queue ------------------------------------------------------------------- */

static void wake_up(conn_t *c)
{
    uint64_t one = 1;
    if (write(c->wake, &one, sizeof one) < 0) { /* full: awake anyway */ }
}

static void frame_free(frame_t *f)
{
    view_mem_give(f->blk);
    free(f);
}

/* Under c->qlock: a frame at the queue's end, `blk` by reference or `own`
 * copied. 0 (*wake: it was empty), or -1 when it does not fit. */
static int q_put(conn_t *c, const uint8_t *head, size_t hl, const au_blk_t *blk, const uint8_t *own, size_t own_len,
                 int *wake)
{
    size_t cap = c->mon_sub ? QUEUE_SUB : QUEUE_MAIN, len = blk ? blk->size : own_len;
    if (!blk && c->q_bytes + len > cap) return -1;
    frame_t *f = malloc(sizeof *f + own_len);
    if (!f) return -1;
    if (blk && view_mem_take(blk, c->q_bytes, cap) < 0) {
        free(f);
        return -1;
    }
    f->next = NULL;
    f->blk = blk;
    f->own_len = own_len;
    f->hl = (uint8_t)hl;
    memcpy(f->head, head, hl);
    if (own_len) memcpy(f->own, own, own_len);
    *wake = !c->q_head;
    if (c->q_tail) c->q_tail->next = f;
    else c->q_head = f;
    c->q_tail = f;
    c->q_bytes += len;
    return 0;
}

static void q_open(conn_t *c)
{
    pthread_mutex_lock(&c->qlock);
    c->q_open = 1;
    c->q_head = c->q_tail = NULL;
    c->q_bytes = 0;
    c->need_key = 1;                        /* a tap may open mid-GOP */
    c->started = 0;
    c->too_big = 0;
    c->audio_told = 0;
    c->dropped = 0;
    pthread_mutex_unlock(&c->qlock);
    view_mem_open();
}

static void q_close(conn_t *c)
{
    pthread_mutex_lock(&c->qlock);
    int was = c->q_open;
    frame_t *f = c->q_head;
    c->q_open = 0;
    c->q_head = c->q_tail = NULL;
    c->q_bytes = 0;
    pthread_mutex_unlock(&c->qlock);
    for (frame_t *n; f; f = n) {
        n = f->next;
        frame_free(f);
    }
    if (was) view_mem_close();
}

/* The tap: on the channel's session thread, so queue or drop, never wait. */
static void on_au(void *user, const vg_au_t *au, const vg_stream_info_t *si, vg_codec_t codec)
{
    conn_t *c = user;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    /* The frame rate the I-frame header says, counted over 2 s. */
    ++c->fcount;
    long ms = (now.tv_sec - c->f_t0.tv_sec) * 1000 + (now.tv_nsec - c->f_t0.tv_nsec) / 1000000;
    if (ms >= 2000) {
        if (c->f_t0.tv_sec) c->fps = (unsigned)((c->fcount * 1000u + (unsigned)ms / 2) / (unsigned)ms);
        c->fcount = 0;
        c->f_t0 = now;
    }
    uint8_t head[NETIP_FRAME_HEAD];
    struct tm tm;
    time_t t = time(NULL);
    localtime_r(&t, &tm);
    size_t hl = netip_frame_head(head, au->key, codec, si->width, si->height, c->fps ? c->fps : 25, &tm,
                                 (uint32_t)au->len);
    if (!hl) return;
    int wake = 0, big = 0;
    pthread_mutex_lock(&c->qlock);
    if (c->q_open) {
        size_t cap = c->mon_sub ? QUEUE_SUB : QUEUE_MAIN;
        if (c->need_key && !au->key) {
            c->dropped += c->started;           /* not before the first keyframe */
        } else if (!au->blk || q_put(c, head, hl, au->blk, NULL, 0, &wake) < 0) {
            /* Behind: drop up to the next keyframe that fits. */
            c->need_key = 1;
            ++c->dropped;
            if (au->len > cap && !c->too_big) c->too_big = big = 1;
        } else {
            c->need_key = 0;
            c->started = 1;
        }
    }
    pthread_mutex_unlock(&c->qlock);
    if (wake) wake_up(c);
    if (big)
        vg_log("netip server: CAM%d %s: a %zu KB picture is larger than a client's queue (%u KB)",
               c->mon_ch + 1, c->mon_sub ? "sub" : "main", au->len >> 10,
               (unsigned)((c->mon_sub ? QUEUE_SUB : QUEUE_MAIN) >> 10));
}

/* The camera's sound: an XM audio frame between the pictures, once the
 * pictures have started; dropped while the queue is behind. */
static void on_audio(void *user, const vg_audio_t *a)
{
    conn_t *c = user;
    uint8_t head[8 + 7];
    uint8_t code = netip_audio_code(a->info->codec);
    uint8_t rate = a->info->codec == VG_AUDIO_OPUS ? netip_audio_rate_code(48000) : netip_audio_rate_code(a->info->rate);
    size_t hl = 8, pl = a->len;
    if (a->info->codec == VG_AUDIO_AAC) {
        if (adts_make(a->info, a->len, head + 8) < 0) code = 0;
        hl += 7;
        pl += 7;
    }
    if (!code || !rate || pl > 0xFFFF) {
        if (!c->audio_told) {
            c->audio_told = 1;
            char t[48];
            audio_info_text(a->info, t, sizeof t);
            vg_log("netip server: CAM%d: %s does not fit XM's audio frames; pictures only", c->mon_ch + 1, t);
        }
        return;
    }
    head[0] = head[1] = 0;
    head[2] = 1;
    head[3] = 0xFA;
    head[4] = code;
    head[5] = rate;
    head[6] = (uint8_t)pl;
    head[7] = (uint8_t)(pl >> 8);
    int wake = 0;
    pthread_mutex_lock(&c->qlock);
    if (c->q_open && c->started && !c->need_key) q_put(c, head, hl, NULL, a->data, a->len, &wake);
    pthread_mutex_unlock(&c->qlock);
    if (wake) wake_up(c);
}

/* Start the claimed stream on this connection (its own thread). */
static int mon_start(conn_t *c)
{
    pthread_mutex_lock(&g_lock);
    int ch = c->mon_ch, sub = c->mon_sub;
    int n = ++g_streams;
    c->counted = 1;
    pthread_mutex_unlock(&g_lock);
    int sb = n * MEDIA_SNDBUF > SNDBUF_ALL ? SNDBUF_ALL / n : MEDIA_SNDBUF;
    if (sb < SNDBUF_MIN) sb = SNDBUF_MIN;
    setsockopt(c->fd, SOL_SOCKET, SO_SNDBUF, &sb, sizeof sb);
    channel_status_t st;
    channels_status(ch, &st);
    c->fps = st.fps;
    c->fcount = 0;
    memset(&c->f_t0, 0, sizeof c->f_t0);
    c->mseq = 1;
    q_open(c);
    c->tap = stream_tap_open_av(ch, sub, on_au, on_audio, c);
    if (!c->tap) {
        q_close(c);
        return -1;
    }
    /* Its media from now on: the video class (vg_qos.h); a connection
     * starts as its listener's, management. */
    qos_mark(c->fd, QOS_VIDEO, 1);
    pthread_mutex_lock(&g_lock);
    c->mon = MON_ON;
    pthread_mutex_unlock(&g_lock);
    vg_log("netip server: %s (%s): live CAM%d %s", c->peer_s, c->user, ch + 1, sub ? "sub" : "main");
    return 0;
}

static void mon_stop(conn_t *c)
{
    if (c->tap) {
        stream_tap_close(c->tap);           /* on_au is not called after this */
        c->tap = NULL;
    }
    pthread_mutex_lock(&c->qlock);
    unsigned dropped = c->dropped;
    pthread_mutex_unlock(&c->qlock);
    q_close(c);
    pthread_mutex_lock(&g_lock);
    int was = c->mon == MON_ON;
    c->mon = MON_NONE;
    c->mon_self = 0;
    g_streams -= c->counted;
    c->counted = 0;
    pthread_mutex_unlock(&g_lock);
    if (was)
        vg_log("netip server: %s: CAM%d %s ended%s", c->peer_s, c->mon_ch + 1, c->mon_sub ? "sub" : "main",
               dropped ? ", the client was too slow for some pictures" : "");
}

/* One frame in messages of CHUNK bytes, straight from the shared block:
 * only the headers are this client's. */
static int frame_send(conn_t *c, uint32_t sess, const frame_t *f)
{
    enum { MSGS = 16 };                         /* messages a system call */
    uint8_t h[MSGS][NETIP_HDR_LEN];
    struct iovec iov[MSGS * 2 + 1];             /* the first message has the frame's header too */
    const uint8_t *data = f->blk ? f->blk->data : f->own;
    size_t len = f->blk ? f->blk->len : f->own_len, off = 0;
    int first = 1;
    while (first || off < len) {
        int n = 0;
        for (int k = 0; k < MSGS && (first || off < len); ++k) {
            size_t hl = first ? f->hl : 0, l = len - off < CHUNK - hl ? len - off : CHUNK - hl;
            netip_hdr_t m = { .version = 1, .session = sess, .seq = c->mseq++, .total = (uint8_t)c->mon_ch,
                              .msgid = NETIP_MONITOR_DATA, .len = (uint32_t)(hl + l) };
            netip_hdr_put(h[k], &m);
            iov[n++] = (struct iovec){ h[k], NETIP_HDR_LEN };
            if (hl) iov[n++] = (struct iovec){ (void *)f->head, hl };
            if (l) iov[n++] = (struct iovec){ (void *)(data + off), l };
            off += l;
            first = 0;
        }
        if (sendv_all(c->fd, iov, n) < 0) return -1;
    }
    return 0;
}

/* Send what the queue holds, up to BURST bytes. -1 when the client is gone. */
static int mon_send(conn_t *c)
{
    size_t sent = 0;
    pthread_mutex_lock(&g_lock);
    uint32_t sess = c->owner ? c->owner : c->session;
    pthread_mutex_unlock(&g_lock);
    while (sent < BURST) {
        pthread_mutex_lock(&c->qlock);
        frame_t *f = c->q_head;
        if (f) {
            c->q_head = f->next;
            if (!f->next) c->q_tail = NULL;
        }
        pthread_mutex_unlock(&c->qlock);
        if (!f) return 0;
        int rc = frame_send(c, sess, f);
        size_t len = f->blk ? f->blk->size : f->own_len;
        /* counted as waiting until it is sent: a stalled client's too */
        pthread_mutex_lock(&c->qlock);
        c->q_bytes -= len;
        pthread_mutex_unlock(&c->qlock);
        frame_free(f);
        if (rc < 0) return -1;
        sent += len;
    }
    return 0;
}

/* ---- requests ------------------------------------------------------------------------- */

static const char *jstr(const cJSON *o, const char *k)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

static int jint(const cJSON *o, const char *k, int dflt)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (cJSON_IsNumber(v)) return v->valueint;
    if (cJSON_IsString(v)) return atoi(v->valuestring);
    return dflt;
}

/* Wrong logins per address: FAILS_MAX within LOCK_SECS lock it out for
 * LOCK_SECS (an 8-character hash is not much of a password). */
static int locked_out(uint32_t ip, int via)
{
    time_t now = mono();
    int out = 0;
    pthread_mutex_lock(&g_lock);
    for (size_t i = 0; i < sizeof g_fail / sizeof g_fail[0]; ++i)
        if (g_fail[i].via == via && g_fail[i].ip == ip && g_fail[i].until > now) out = 1;
    if (via && g_fail_via[via].until > now) out = 1;
    pthread_mutex_unlock(&g_lock);
    return out;
}

/* The entry of (ip, via), the oldest one's place when there is none
 * (`make`), or -1. Under g_lock. */
static int fail_slot(uint32_t ip, int via, int make)
{
    int n = (int)(sizeof g_fail / sizeof g_fail[0]), old = 0;
    time_t now = mono();
    for (int i = 0; i < n; ++i) {
        if (g_fail[i].last && g_fail[i].ip == ip && g_fail[i].via == via) return i;
        /* One locked out now is forgotten last: guesses elsewhere do not free it. */
        int li = g_fail[i].until > now, lo = g_fail[old].until > now;
        if (li != lo ? lo : g_fail[i].last < g_fail[old].last) old = i;
    }
    if (!make) return -1;
    memset(&g_fail[old], 0, sizeof g_fail[old]);
    g_fail[old].ip = ip;
    g_fail[old].via = via;
    return old;
}

static int fail_count(fail_t *f, int most, time_t now)
{
    if (now - f->last > LOCK_SECS) f->fails = 0;
    f->last = now;
    if (++f->fails < most) return 0;
    f->fails = 0;
    f->until = now + LOCK_SECS;
    return 1;
}

/* Returns 1 when this failure starts a lockout. A plugin's clients share
 * a limit too: from outside, whoever guesses has many addresses; those
 * whose address is not known have only that one, or a stranger's five
 * tries would lock out everyone who comes that way. */
static int login_result(const conn_t *c, int ok)
{
    int locked = 0;
    time_t now = mono();
    pthread_mutex_lock(&g_lock);
    if (ok) {
        int k = fail_slot(c->peer, c->via, 0);
        if (k >= 0) memset(&g_fail[k], 0, sizeof g_fail[k]);
    } else {
        if (c->peer || !c->via) locked = fail_count(&g_fail[fail_slot(c->peer, c->via, 1)], FAILS_MAX, now);
        if (c->via) locked |= fail_count(&g_fail_via[c->via], VIA_FAILS, now);
    }
    pthread_mutex_unlock(&g_lock);
    if (locked) {
        char a[64];
        snprintf(a, sizeof a, "NETIP %s", c->peer_s);
        alarm_report(ALARM_SRC_LOGIN_LOCKOUT, -1, ALARM_ORIG_AUTH, ALARM_PULSE, a);
    }
    return locked;
}

/* A session id nobody can guess: a second connection that names it gets
 * its login's media (do_monitor). 31 bits, never 0: some clients read
 * "0x%08X" into a signed int. 0, or -1 without strong randomness (just
 * after power-on, before the kernel's pool is ready: vg_random.h). */
static int session_id(uint32_t *s)
{
    int rc = vg_random(s, sizeof *s, VG_RAND_STRONG);
    *s &= 0x7fffffffu;
    return rc;
}

/* May `c` name the session of `o`? One address has one; a plugin's client
 * may come over another path each time (an address of its provider's
 * many, or none known): the session's number, not to be guessed, says it. */
static int same_client(const conn_t *o, const conn_t *c)
{
    return o->via == c->via && (c->via || o->peer == c->peer);
}

enum { ENC_OFF, ENC_ON, ENC_FORCE };

/* netip_server.encryption. */
static int enc_mode(void)
{
    pthread_mutex_lock(&g_lock);
    int m = !strcmp(g_cfg.encryption, "force") ? ENC_FORCE : !strcmp(g_cfg.encryption, "enable") ? ENC_ON : ENC_OFF;
    pthread_mutex_unlock(&g_lock);
    return m;
}

static int do_login(conn_t *c, const netip_hdr_t *h, const cJSON *req)
{
    const char *user = jstr(req, "UserName"), *pass = jstr(req, "PassWord");
    if (!user || !pass) return reply_ret(c, h, "", 117) < 0 ? -1 : 0;
    if (locked_out(c->peer, c->via)) {
        vg_log("netip server: %s: login as '%s' refused: too many wrong ones, wait %d s", c->peer_s, user, LOCK_SECS);
        return reply_ret(c, h, "", 205) < 0 ? -1 : 0;
    }
    unsigned perms = 0;
    char why[200] = "";
    oplog_actor("", "netip", c->peer_s);
    /* The names and the hash wrapped with our RSA key, and the client's own
     * key for what follows. */
    const char *wrap = jstr(req, "CommunicateKey");
    if (wrap && !*wrap) wrap = NULL;
    int mode = enc_mode(), rsa = strlen(user) == NETIP_RSA_HEX;
    if (rsa ? mode == ENC_OFF : mode == ENC_FORCE) {
        vg_log("netip server: %s: login refused: %s", c->peer_s,
               rsa ? "encrypted, and encryption is off" : "not encrypted, and encryption is forced");
        return reply_ret(c, h, "", 124) < 0 ? -1 : 0;
    }
    if (rsa && !wrap && mode == ENC_FORCE) {
        vg_log("netip server: %s: login refused: no key to encrypt with, and encryption is forced", c->peer_s);
        return reply_ret(c, h, "", 124) < 0 ? -1 : 0;
    }
    char ruser[NETIP_RSA_MAX + 1], rpass[NETIP_RSA_MAX + 1], rkey[NETIP_RSA_MAX + 1] = "";
    int opened = 1;
    if (rsa) {
        opened = netip_rsa_open(user, ruser, sizeof ruser) >= 0;
        opened &= netip_rsa_open(pass, rpass, sizeof rpass) >= 0;
        if (wrap) opened &= netip_rsa_open(wrap, rkey, sizeof rkey) >= NETIP_AES_KEY;
        user = opened ? ruser : "?";
        pass = rpass;
    }
    int ok = 0;
    int level = c->via && opened ? users_right(user, c->via_right, c->via_def) : 0;
    /* What does not open is answered and counted as a wrong password: told
     * apart, the answers would open a recorded login guess by guess
     * (Bleichenbacher's attack on PKCS#1 v1.5). */
    if (!opened) snprintf(why, sizeof why, "not encrypted with this recorder's key");
    else if (c->via && !level) snprintf(why, sizeof why, "not allowed from outside");
    else ok = users_login_netip(user, pass, &perms, why, sizeof why);
    if (rsa) secret_wipe(rpass, sizeof rpass);
    if (ok != 1) {
        secret_wipe(rkey, sizeof rkey);
        oplog_login(user, 0, 0, 0);
        /* Not allowed in is no guess at a password: none was looked at, and
         * an app that tries again and again would shut the way for others. */
        if ((!c->via || level || !opened) && login_result(c, 0)) oplog_lockout(FAILS_MAX, LOCK_SECS);
        vg_log("netip server: %s: login as '%.31s' refused%s%s", c->peer_s, user, why[0] ? ": " : "", why);
        reply_ret(c, h, "", 203);
        return -1;                          /* as XM devices: the connection ends */
    }
    login_result(c, 1);
    oplog_login(user, 1, 0, 1800);
    pthread_mutex_lock(&g_lock);
    uint32_t s = 0;
    for (int clash = 1; clash;) {
        if (session_id(&s) < 0) {
            pthread_mutex_unlock(&g_lock);
            /* Refused rather than given a guessable id; XM clients log in
             * again on their own. */
            vg_log("netip server: %s: no random numbers for a session yet (just started): login refused, to be "
                   "tried again", c->peer_s);
            reply_ret(c, h, "", 101);
            return -1;
        }
        clash = !s || s == SESSION_ENC;
        for (int i = 0; i < CONN_MAX; ++i) clash |= g_conn[i].used && g_conn[i].session == s;
    }
    c->session = s;
    c->perms = perms;
    c->via_level = level;
    snprintf(c->user, sizeof c->user, "%s", user);
    c->enc = rsa && wrap;
    if (c->enc) memcpy(c->aes, rkey, sizeof c->aes);
    pthread_mutex_unlock(&g_lock);
    secret_wipe(rkey, sizeof rkey);
    /* Changed as it logged in: netip_server_recheck may have looked before there was a session. */
    if (c->via && users_right(user, c->via_right, c->via_def) != level) return -1;
    if (!c->enc && enc_mode() == ENC_FORCE) return -1;      /* nor may drop_clear have seen it */
    vg_log("netip server: %s: %s logged in%s", c->peer_s, c->user, c->enc ? ", encrypted" : "");
    cJSON *o = answer(c, "", 100);
    if (!o) return -1;
    cJSON_DeleteItemFromObject(o, "Name");
    cJSON_AddNumberToObject(o, "AliveInterval", ALIVE_SECS);
    cJSON_AddNumberToObject(o, "ChannelNum", channels_count());
    /* "DeviceType " with the space, as the documents and XM devices have
     * it; DVR is the documents' name for a recorder. */
    cJSON_AddStringToObject(o, "DeviceType ", "DVR");
    cJSON_AddNumberToObject(o, "ExtraChannel", 0);
    return reply(c, h, o);
}

static void put_time(char *out, size_t cap)
{
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(out, cap, "%Y-%m-%d %H:%M:%S", &tm);
}

static void chan_name(int ch, char *out, size_t cap)
{
    channel_status_t st;
    channels_status(ch, &st);
    if (st.name[0]) snprintf(out, cap, "%s", st.name);
    else snprintf(out, cap, "CAM%d", ch + 1);
}

static cJSON *channel_titles(void)
{
    cJSON *a = cJSON_CreateArray();
    for (int i = 0; a && i < channels_count(); ++i) {
        char n[48];
        chan_name(i, n, sizeof n);
        cJSON_AddItemToArray(a, cJSON_CreateString(n));
    }
    return a;
}

static cJSON *system_info(void)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) return NULL;
    char up[16], hw[64], sn[48];
    serial_now(sn, sizeof sn);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    snprintf(up, sizeof up, "0x%08X", (unsigned)(ts.tv_sec / 60));      /* minutes, as XM's */
    snprintf(hw, sizeof hw, "OpenIPC %s", g_platform);
    cJSON_AddNumberToObject(o, "AlarmInChannel", 0);
    cJSON_AddNumberToObject(o, "AlarmOutChannel", 0);
    cJSON_AddNumberToObject(o, "AudioInChannel", 0);
    cJSON_AddNumberToObject(o, "CombineSwitch", 0);
    cJSON_AddStringToObject(o, "DeviceModel", "vigil");
    cJSON_AddStringToObject(o, "DeviceRunTime", up);
    cJSON_AddNumberToObject(o, "DigChannel", channels_count());
    cJSON_AddStringToObject(o, "EncryptVersion", "Unknown");
    cJSON_AddNumberToObject(o, "ExtraChannel", 0);
    cJSON_AddStringToObject(o, "HardWare", hw);
    cJSON_AddStringToObject(o, "HardWareVersion", "Unknown");
    cJSON_AddStringToObject(o, "SerialNo", sn);
    cJSON_AddStringToObject(o, "SoftWareVersion", "V" VIGIL_VERSION ".vigil");
    cJSON_AddNumberToObject(o, "TalkInChannel", 1);
    cJSON_AddNumberToObject(o, "TalkOutChannel", 1);
    cJSON_AddStringToObject(o, "UpdataTime", "");
    cJSON_AddStringToObject(o, "UpdataType", "0x00000000");
    /* The cameras are network channels (an NVR's): no analog inputs. */
    cJSON_AddNumberToObject(o, "VideoInChannel", 0);
    cJSON_AddNumberToObject(o, "VideoOutChannel", 1);
    return o;
}

static cJSON *work_state(void)
{
    cJSON *o = cJSON_CreateObject(), *al = cJSON_CreateObject(), *chs = cJSON_CreateArray();
    if (!o || !al || !chs) {
        cJSON_Delete(o);
        cJSON_Delete(al);
        cJSON_Delete(chs);
        return NULL;
    }
    /* XM's AlarmState fields are 32-bit masks: channels past the 32nd
     * have their ChannelState, not a bit there. */
    unsigned loss = 0, motion = 0, blind = 0, alarm_in = 0;
    for (int i = 0; i < channels_count(); ++i) {
        channel_status_t st;
        channels_status(i, &st);
        unsigned bit = i < 32 ? 1u << i : 0;
        if ((st.configured && !st.live) || (st.events & CH_EV_VIDEO_LOSS)) loss |= bit;
        if (st.events & CH_EV_DETECTIONS) motion |= bit;
        if (st.events & CH_EV_TAMPER) blind |= bit;
        if (st.events & CH_EV_ALARM_IN) alarm_in |= bit;
        cJSON *c = cJSON_CreateObject();
        if (!c) continue;
        cJSON_AddNumberToObject(c, "Bitrate", 0);
        cJSON_AddBoolToObject(c, "Record", st.recording);
        cJSON_AddItemToArray(chs, c);
    }
    cJSON_AddNumberToObject(al, "AlarmIn", alarm_in);
    cJSON_AddNumberToObject(al, "AlarmOut", 0);
    cJSON_AddNumberToObject(al, "VideoBlind", blind);
    cJSON_AddNumberToObject(al, "VideoLoss", loss);
    cJSON_AddNumberToObject(al, "VideoMotion", motion);
    cJSON_AddItemToObject(o, "AlarmState", al);
    cJSON_AddItemToObject(o, "ChannelState", chs);
    return o;
}

static cJSON *net_common(conn_t *c)
{
    struct sockaddr_in a;
    socklen_t al = sizeof a;
    /* a plugin's client may be on a socket of another kind: the first interface's then */
    uint32_t addr = getsockname(c->fd, (struct sockaddr *)&a, &al) == 0 && a.sin_family == AF_INET
                        ? ntohl(a.sin_addr.s_addr) : 0;
    disc_device_t d;
    this_device(addr, &d);
    uint8_t buf[2048];
    size_t n = disc_netip_reply(buf, sizeof buf, &d);
    if (!n) return NULL;
    cJSON *doc = cJSON_ParseWithLength((const char *)buf + NETIP_HDR_LEN, n - NETIP_HDR_LEN - 2);
    cJSON *nc = doc ? cJSON_DetachItemFromObject(doc, "NetWork.NetCommon") : NULL;
    cJSON_Delete(doc);
    return nc;
}

static const char *res_name(unsigned w, unsigned h)
{
    static const struct { unsigned w, h; const char *n; } names[] = {
        { 3840, 2160, "8M" }, { 2592, 1944, "5M" }, { 2560, 1440, "4M" }, { 2304, 1296, "3M" },
        { 2048, 1536, "3M" }, { 1920, 1080, "1080P" }, { 1280, 960, "960P" }, { 1280, 720, "720P" },
        { 960, 576, "960H" }, { 704, 576, "D1" }, { 640, 480, "VGA" }, { 640, 360, "nHD" },
        { 352, 288, "CIF" }, { 320, 240, "QVGA" },
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; ++i)
        if (names[i].w == w && names[i].h == h) return names[i].n;
    return NULL;
}

static cJSON *stream_format(int ch, int sub)
{
    cJSON *f = cJSON_CreateObject(), *v = cJSON_CreateObject();
    if (!f || !v) {
        cJSON_Delete(f);
        cJSON_Delete(v);
        return NULL;
    }
    vg_stream_info_t si;
    vg_codec_t codec = VG_CODEC_NONE;
    int known = stream_tap_info(ch, sub, &si, &codec) == 0;
    channel_status_t st;
    channels_status(ch, &st);
    char wh[24];
    const char *res = known ? res_name(si.width, si.height) : NULL;
    if (known && !res) {
        snprintf(wh, sizeof wh, "%ux%u", si.width, si.height);
        res = wh;
    }
    cJSON_AddBoolToObject(f, "AudioEnable", 0);
    cJSON_AddBoolToObject(f, "VideoEnable", known);
    cJSON_AddStringToObject(v, "BitRateControl", "VBR");
    cJSON_AddStringToObject(v, "Compression", codec == VG_CODEC_H265 ? "H.265" : "H.264");
    cJSON_AddNumberToObject(v, "FPS", st.fps ? (int)st.fps : 25);
    cJSON_AddNumberToObject(v, "GOP", 2);
    cJSON_AddNumberToObject(v, "Quality", 4);
    cJSON_AddStringToObject(v, "Resolution", res ? res : "1080P");
    cJSON_AddItemToObject(f, "Video", v);
    return f;
}

/* ---- a camera's own settings as XM's configurations ------------------------------------ */

/* What an XM NVR passes through to the camera of digital channel N, here
 * vigil's camera settings (camset.h) whatever the camera's protocol:
 * NetUse.DigitalEncode.[N] (one channel's Simplify.Encode), Camera.Param.[N]
 * (day/night, mirror, flip), Camera.ParamEx.[N] (WDR), AVEnc.VideoColor.[N]
 * (one time section: brightness, contrast, saturation, hue 0..100,
 * Acutance). Only what the camera offers is in them; numbers are scaled
 * between XM's ranges and the camera's. */
enum { XC_ENCODE, XC_PARAM, XC_PARAMEX, XC_COLOR, XC_N };
static const char *const k_xc[XC_N] = { "NetUse.DigitalEncode", "Camera.Param", "Camera.ParamEx", "AVEnc.VideoColor" };

/* "Camera.Param.[2]": XC_PARAM, *ch 2 (Simplify.Encode.[N] is an encoding
 * too); -1 not one of these or no such channel. */
static int xc_of(const char *name, int *ch)
{
    const char *b = strstr(name, ".[");
    if (!b) return -1;
    char *end;
    long n = strtol(b + 2, &end, 10);
    if (end == b + 2 || strcmp(end, "]") || n < 0 || n >= channels_count()) return -1;
    size_t l = (size_t)(b - name);
    *ch = (int)n;
    if (l == strlen("Simplify.Encode") && !strncmp(name, "Simplify.Encode", l)) return XC_ENCODE;
    for (int k = 0; k < XC_N; ++k)
        if (strlen(k_xc[k]) == l && !strncmp(name, k_xc[k], l)) return k;
    return -1;
}

static int to_xm(int v, cs_range_t r, int top)
{
    if (r.max <= r.min) return v;
    return (int)(((long)(v - r.min) * top + (r.max - r.min) / 2) / (r.max - r.min));
}

static int from_xm(int v, cs_range_t r, int top)
{
    if (r.max <= r.min) return v;
    if (v < 0) v = 0;
    if (v > top) v = top;
    return r.min + (int)(((long)v * (r.max - r.min) + top / 2) / top);
}

static void xc_res_text(const cs_res_t *r, char *out, size_t cap)
{
    const char *n = r->name[0] ? r->name : res_name((unsigned)r->w, (unsigned)r->h);
    if (n) snprintf(out, cap, "%s", n);
    else snprintf(out, cap, "%dx%d", r->w, r->h);
}

/* XM counts the GOP in seconds; a camera that counts frames has it converted. */
static int gop_xm(const cs_stream_caps_t *cp, const cs_stream_t *s)
{
    if (cp->gop_secs || s->fps <= 0) return s->gop;
    int g = (s->gop + s->fps / 2) / s->fps;
    return g < 1 ? 1 : g;
}

static cJSON *xc_format(const cs_stream_caps_t *cp, const cs_stream_t *s)
{
    cJSON *f = cJSON_CreateObject(), *v = cJSON_CreateObject();
    if (!f || !v) {
        cJSON_Delete(f);
        cJSON_Delete(v);
        return NULL;
    }
    char res[32];
    xc_res_text(&s->res, res, sizeof res);
    cJSON_AddBoolToObject(f, "AudioEnable", cp->audio && s->audio);
    cJSON_AddBoolToObject(f, "VideoEnable", cp->present && s->on);
    cJSON_AddNumberToObject(v, "BitRate", s->bitrate);
    cJSON_AddStringToObject(v, "BitRateControl", s->rc == CS_RC_CBR ? "CBR" : "VBR");
    cJSON_AddStringToObject(v, "Compression", cs_codec_base(s->codec) == CS_CODEC_H265 ? "H.265" : "H.264");
    cJSON_AddNumberToObject(v, "FPS", s->fps);
    cJSON_AddNumberToObject(v, "GOP", gop_xm(cp, s));
    cJSON_AddNumberToObject(v, "Quality", CS_OFFERED(cp->quality) ? to_xm(s->quality, cp->quality, 5) + 1 : 4);
    cJSON_AddStringToObject(v, "Resolution", res);
    cJSON_AddItemToObject(f, "Video", v);
    return f;
}

static cJSON *xc_encode(const cs_info_t *i)
{
    cJSON *e = cJSON_CreateObject();
    if (!e) return NULL;
    cJSON_AddItemToObject(e, "MainFormat", xc_format(&i->caps.stream[0], &i->set.stream[0]));
    if (i->caps.stream[1].present)
        cJSON_AddItemToObject(e, "ExtraFormat", xc_format(&i->caps.stream[1], &i->set.stream[1]));
    return e;
}

static const struct { const char *k; size_t c, v; } k_color[] = {
    { "Brightness", offsetof(cs_image_caps_t, brightness), offsetof(cs_image_t, brightness) },
    { "Contrast", offsetof(cs_image_caps_t, contrast), offsetof(cs_image_t, contrast) },
    { "Saturation", offsetof(cs_image_caps_t, saturation), offsetof(cs_image_t, saturation) },
    { "Hue", offsetof(cs_image_caps_t, hue), offsetof(cs_image_t, hue) },
};
#define CAPS_RANGE(ic, off) (*(const cs_range_t *)((const char *)(ic) + (off)))
#define IMG_VAL(iv, off)    (*(int *)((char *)(iv) + (off)))

/* DayNightColor for the client: a mode past day and night (smart, white
 * light, infrared) is automatic to it. */
static int xc_daynight(int dn) { return dn == CS_DN_DAY ? 1 : dn == CS_DN_NIGHT ? 2 : 0; }

static cJSON *xc_json(int kind, const cs_info_t *i)
{
    const cs_image_caps_t *ic = &i->caps.image;
    cs_image_t iv = i->set.image;
    if (kind == XC_ENCODE) return i->caps.stream[0].present ? xc_encode(i) : NULL;
    cJSON *o = cJSON_CreateObject();
    if (!o) return NULL;
    if (kind == XC_PARAM) {
        char hx[16];
        if (!ic->daynight && !ic->mirror && !ic->flip) goto none;
        if (ic->daynight) {
            snprintf(hx, sizeof hx, "0x%08X", (unsigned)xc_daynight(iv.daynight));
            cJSON_AddStringToObject(o, "DayNightColor", hx);
        }
        if (ic->mirror) cJSON_AddStringToObject(o, "PictureMirror", iv.mirror ? "0x00000001" : "0x00000000");
        if (ic->flip) cJSON_AddStringToObject(o, "PictureFlip", iv.flip ? "0x00000001" : "0x00000000");
        return o;
    }
    if (kind == XC_PARAMEX) {
        if (!ic->wdr && !CS_OFFERED(ic->wdr_level)) goto none;
        cJSON *bt = cJSON_AddObjectToObject(o, "BroadTrends");
        if (ic->wdr) cJSON_AddNumberToObject(bt, "AutoGain", iv.wdr ? 1 : 0);
        if (CS_OFFERED(ic->wdr_level)) cJSON_AddNumberToObject(bt, "Gain", to_xm(iv.wdr_level, ic->wdr_level, 100));
        return o;
    }
    /* AVEnc.VideoColor: one section, all day */
    cJSON *p = cJSON_CreateObject();
    int any = 0;
    for (size_t k = 0; p && k < sizeof k_color / sizeof k_color[0]; ++k)
        if (CS_OFFERED(CAPS_RANGE(ic, k_color[k].c))) {
            cJSON_AddNumberToObject(p, k_color[k].k, to_xm(IMG_VAL(&iv, k_color[k].v), CAPS_RANGE(ic, k_color[k].c), 100));
            any = 1;
        }
    if (p && CS_OFFERED(ic->sharpness)) {
        int a = to_xm(iv.sharpness, ic->sharpness, 15);
        cJSON_AddNumberToObject(p, "Acutance", a << 8 | a);
        any = 1;
    }
    cJSON_Delete(o);
    if (!p || !any) {
        cJSON_Delete(p);
        return NULL;
    }
    cJSON *a = cJSON_CreateArray(), *sec = cJSON_CreateObject();
    if (!a || !sec) {
        cJSON_Delete(a);
        cJSON_Delete(sec);
        cJSON_Delete(p);
        return NULL;
    }
    cJSON_AddBoolToObject(sec, "Enable", 1);
    cJSON_AddStringToObject(sec, "TimeSection", "0 00:00:00-24:00:00");
    cJSON_AddItemToObject(sec, "VideoColorParam", p);
    cJSON_AddItemToArray(a, sec);
    return a;
none:
    cJSON_Delete(o);
    return NULL;
}

/* Channel `ch`'s camera read now (blocks): NULL unless it answered. */
static cs_info_t *xc_read(int ch)
{
    cs_info_t *i = malloc(sizeof *i);
    if (i && (cs_read(ch, i) != 0 || i->state != CS_READY)) {
        free(i);
        return NULL;
    }
    return i;
}

static cJSON *xc_get(int kind, int ch)
{
    cs_info_t *i = xc_read(ch);
    cJSON *v = i ? xc_json(kind, i) : NULL;
    free(i);
    return v;
}

static int num_of(const cJSON *o, const char *k, int *out)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (cJSON_IsNumber(v)) *out = v->valueint;
    else if (cJSON_IsString(v) && v->valuestring[0]) *out = (int)strtol(v->valuestring, NULL, 0);
    else return 0;
    return 1;
}

static int xc_stream_put(const cJSON *f, const cs_stream_caps_t *cp, cs_stream_t *s, char *why, size_t cap)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(f, "Video");
    if (!cJSON_IsObject(v) || !cp->present) return 0;
    /* What cannot be switched is left alone by cs_check. */
    const cJSON *b = cJSON_GetObjectItemCaseSensitive(f, "VideoEnable");
    if (cJSON_IsBool(b)) s->on = cJSON_IsTrue(b);
    b = cJSON_GetObjectItemCaseSensitive(f, "AudioEnable");
    if (cJSON_IsBool(b)) s->audio = cJSON_IsTrue(b);
    const char *t = jstr(v, "Compression");
    if (t) {
        int c = !strcmp(t, "H.264") ? CS_CODEC_H264 : !strcmp(t, "H.265") ? CS_CODEC_H265 : -1;
        if (c < 0) {
            snprintf(why, cap, "compression %s: not one vigil sets", t);
            return -1;
        }
        /* The client does not see the smart mode: kept where the codec is. */
        if (cs_codec_base(s->codec) != c) s->codec = c;
    }
    if ((t = jstr(v, "Resolution"))) {
        int found = -1;
        for (int k = 0; k < cp->n_res && found < 0; ++k) {
            char n[32];
            xc_res_text(&cp->res[k], n, sizeof n);
            if (!strcasecmp(n, t) || !strcasecmp(cp->res[k].name, t)) found = k;
        }
        if (found < 0) {
            snprintf(why, cap, "resolution %s: the camera does not offer it", t);
            return -1;
        }
        s->res = cp->res[found];
    }
    if ((t = jstr(v, "BitRateControl"))) s->rc = !strcasecmp(t, "CBR") ? CS_RC_CBR : CS_RC_VBR;
    int n;
    if (num_of(v, "FPS", &n)) s->fps = n;
    if (num_of(v, "BitRate", &n)) s->bitrate = n;
    if (num_of(v, "GOP", &n)) s->gop = cp->gop_secs || s->fps <= 0 ? n : n * s->fps;
    if (num_of(v, "Quality", &n) && CS_OFFERED(cp->quality)) s->quality = from_xm(n - 1, cp->quality, 5);
    return 0;
}

/* `v` (XM's) into `want`: the part it sets, 0 none, -1 refused (`why`). */
static int xc_put(int kind, const cJSON *v, const cs_caps_t *caps, cs_set_t *want, char *why, size_t cap)
{
    cs_image_t *iv = &want->image;
    const cs_image_caps_t *ic = &caps->image;
    int n;
    if (kind == XC_ENCODE) {
        if (!cJSON_IsObject(v)) return -1;
        if (xc_stream_put(cJSON_GetObjectItemCaseSensitive(v, "MainFormat"), &caps->stream[0], &want->stream[0], why, cap) < 0 ||
            xc_stream_put(cJSON_GetObjectItemCaseSensitive(v, "ExtraFormat"), &caps->stream[1], &want->stream[1], why, cap) < 0)
            return -1;
        return CS_PART_ENC;
    }
    if (kind == XC_PARAM) {
        /* one it was told as another: kept, unless that is changed */
        if (ic->daynight && num_of(v, "DayNightColor", &n) && n != xc_daynight(iv->daynight))
            iv->daynight = n == 1 ? CS_DN_DAY : n == 2 ? CS_DN_NIGHT : CS_DN_AUTO;
        if (ic->mirror && num_of(v, "PictureMirror", &n)) iv->mirror = n != 0;
        if (ic->flip && num_of(v, "PictureFlip", &n)) iv->flip = n != 0;
        return CS_PART_IMAGE;
    }
    if (kind == XC_PARAMEX) {
        const cJSON *bt = cJSON_GetObjectItemCaseSensitive(v, "BroadTrends");
        if (ic->wdr && num_of(bt, "AutoGain", &n)) iv->wdr = n != 0;
        if (CS_OFFERED(ic->wdr_level) && num_of(bt, "Gain", &n)) iv->wdr_level = from_xm(n, ic->wdr_level, 100);
        return CS_PART_IMAGE;
    }
    /* VideoColor: the first enabled section, else the first */
    const cJSON *sec = NULL, *it;
    cJSON_ArrayForEach(it, v) {
        if (!sec) sec = it;
        if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(it, "Enable"))) {
            sec = it;
            break;
        }
    }
    if (cJSON_IsObject(v)) sec = v;
    const cJSON *p = cJSON_GetObjectItemCaseSensitive(sec, "VideoColorParam");
    if (!p) return 0;
    for (size_t k = 0; k < sizeof k_color / sizeof k_color[0]; ++k)
        if (CS_OFFERED(CAPS_RANGE(ic, k_color[k].c)) && num_of(p, k_color[k].k, &n))
            IMG_VAL(iv, k_color[k].v) = from_xm(n, CAPS_RANGE(ic, k_color[k].c), 100);
    if (CS_OFFERED(ic->sharpness) && num_of(p, "Acutance", &n))
        iv->sharpness = from_xm((((n >> 8) & 0xFF) + (n & 0xFF) + 1) / 2, ic->sharpness, 15);
    return CS_PART_IMAGE;
}

/* Write XM's `v` of `kind` to channel `ch`'s camera, `cur` what it was
 * read as: a NETIP Ret. */
static int xc_apply(conn_t *c, int kind, int ch, const cJSON *v, const cs_info_t *cur, char *why, size_t cap)
{
    cs_info_t *out = malloc(sizeof *out);
    int ret = 103;
    if (!out) goto done;
    cs_set_t want = cur->set;
    int part = xc_put(kind, v, &cur->caps, &want, why, cap);
    if (part < 0) goto done;
    if (!part || !cs_differ(&cur->caps, (unsigned)part, &cur->set, &want)) {
        ret = 100;                      /* nothing changes: the camera is not touched */
        goto done;
    }
    if (cs_write(ch, (unsigned)part, &cur->set, &want, out) != 0) {
        snprintf(why, cap, "channel %d: %s", ch + 1, out->error);
        goto done;
    }
    if (out->n_refused) {
        snprintf(why, cap, "channel %d: the camera refused: %s", ch + 1, out->refused[0]);
        goto done;
    }
    if (out->verified == 0) vg_log("netip server: %s: channel %d reads back otherwise: %s", c->peer_s, ch + 1, out->mismatch);
    vg_log("netip server: %s: channel %d's camera %s set", c->peer_s, ch + 1, cs_part_name(part == CS_PART_ENC ? CS_ENC : CS_IMAGE));
    ret = 100;
done:
    free(out);
    return ret;
}

/* The same, the camera read now (one channel's configuration). */
static int xc_set(conn_t *c, int kind, int ch, const cJSON *v, char *why, size_t cap)
{
    cs_info_t *cur = xc_read(ch);
    if (!cur) {
        snprintf(why, cap, "channel %d: its camera's settings cannot be read now", ch + 1);
        return 103;
    }
    int ret = xc_apply(c, kind, ch, v, cur, why, cap);
    free(cur);
    return ret;
}

/* Simplify.Encode written whole: each channel whose encoding changes,
 * against what was last read of its camera (cs_poll: nothing is read
 * just to compare, so one write never waits on every camera in turn).
 * A channel with no camera is passed over; one whose camera has not been
 * read (offline, not yet) cannot be compared: said, the others written. */
static int xc_encode_all(conn_t *c, const cJSON *v, char *why, size_t cap)
{
    if (!cJSON_IsArray(v)) return 103;
    int ret = 100, ch = 0;
    char unknown[96] = "";
    size_t ul = 0;
    const cJSON *e;
    cs_info_t *cur = malloc(sizeof *cur);
    if (!cur) return 101;
    cJSON_ArrayForEach(e, v) {
        if (ch >= channels_count()) break;
        cs_poll(ch, cur);
        /* An entry with no BitRate is what simplify_encode gave before the
         * camera was read (the stream's codec and size as received, not the
         * camera's settings): written back unchanged, it is not a change,
         * and writing it would set the camera to it. */
        const cJSON *mv = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(e, "MainFormat"), "Video");
        int placeholder = !cJSON_GetObjectItemCaseSensitive(mv, "BitRate");
        if (cur->state == CS_READY && placeholder) {
            /* nothing */
        } else if (cur->state == CS_READY) {
            int r = xc_apply(c, XC_ENCODE, ch, e, cur, why, cap);
            if (r != 100) ret = r;
        } else if (cur->state != CS_OFF) {
            /* Read in the background (the camset worker), for a next try. */
            if (cur->state != CS_BUSY) cs_request_read(ch);
            if (ul < sizeof unknown - 8)
                ul += (size_t)snprintf(unknown + ul, sizeof unknown - ul, "%s%d", ul ? ", " : "", ch + 1);
        }
        ++ch;
    }
    free(cur);
    if (ul && ret == 100) {
        snprintf(why, cap, "channel %s: the camera's encoding is not known yet (being read now, or offline): "
                 "not written, try again", unknown);
        ret = 103;
    }
    return ret;
}

static cJSON *simplify_encode(void)
{
    cJSON *a = cJSON_CreateArray();
    for (int i = 0; a && i < channels_count(); ++i) {
        cs_info_t *ci = malloc(sizeof *ci);
        if (ci) cs_poll(i, ci);
        cJSON *e = ci && ci->state == CS_READY ? xc_json(XC_ENCODE, ci) : NULL;
        free(ci);
        if (e) {
            cJSON_AddItemToArray(a, e);
            continue;
        }
        e = cJSON_CreateObject();
        if (!e) break;
        cJSON *m = stream_format(i, 0), *x = stream_format(i, 1);
        if (m) cJSON_AddItemToObject(e, "MainFormat", m);
        if (x) cJSON_AddItemToObject(e, "ExtraFormat", x);
        cJSON_AddItemToArray(a, e);
    }
    return a;
}

static cJSON *general(void)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) return NULL;
    char host[64] = "";
    gethostname(host, sizeof host - 1);
    cJSON_AddNumberToObject(o, "AutoLogout", 0);
    cJSON_AddNumberToObject(o, "LocalNo", 0);
    cJSON_AddStringToObject(o, "MachineName", host);
    cJSON_AddStringToObject(o, "OverWrite", "OverWrite");
    cJSON_AddNumberToObject(o, "ScreenAutoShutdown", 0);
    cJSON_AddNumberToObject(o, "ScreenSaveTime", 0);
    cJSON_AddStringToObject(o, "VideoOutPut", "Auto");
    return o;
}

static cJSON *location(void)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddStringToObject(o, "DSTRule", "Off");
    cJSON_AddStringToObject(o, "DateFormat", "YYMMDD");
    cJSON_AddStringToObject(o, "DateSeparator", "-");
    cJSON_AddStringToObject(o, "Language", "English");
    cJSON_AddStringToObject(o, "TimeFormat", "24");
    cJSON_AddStringToObject(o, "VideoFormat", "PAL");
    cJSON_AddNumberToObject(o, "WorkDay", 62);
    return o;
}

/* What vigil has (AI_SUB_* bits): the pushes the cameras accepted, and
 * plates when one was read (any source: a camera's push, ONVIF, the API).
 * The AI keys of SystemFunction, so that a client hides the filters
 * nothing fills. */
static unsigned ai_kinds(void)
{
    return ai_push_accepted() | (atomic_load(&g_plates_seen) ? AI_SUB_PLATE : 0);
}

static cJSON *system_function(void)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) return NULL;
    unsigned ai = ai_kinds();
    cJSON *enc = cJSON_AddObjectToObject(o, "EncodeFunction");
    if (enc) {
        cJSON_AddBoolToObject(enc, "DoubleStream", 1);
        cJSON_AddBoolToObject(enc, "SnapStream", 0);
        cJSON_AddBoolToObject(enc, "WaterMark", 0);
    }
    cJSON *pre = cJSON_AddObjectToObject(o, "PreviewFunction");
    if (pre) {
        cJSON_AddBoolToObject(pre, "GUISet", 0);
        cJSON_AddBoolToObject(pre, "Talk", 1);
        cJSON_AddBoolToObject(pre, "PTZ", 1);
        cJSON_AddBoolToObject(pre, "Tour", 0);
    }
    cJSON *al = cJSON_AddObjectToObject(o, "AlarmFunction");
    if (al) {
        cJSON_AddBoolToObject(al, "MotionDetect", 1);
        cJSON_AddBoolToObject(al, "VideoLoss", 1);
        cJSON_AddBoolToObject(al, "BlindDetect", 1);
        cJSON_AddBoolToObject(al, "AlarmConfig", 0);
        /* XM's spellings (HumanDection) */
        if (ai & AI_SUB_HUMAN) cJSON_AddBoolToObject(al, "HumanDection", 1);
        if (ai & AI_SUB_PLATE) cJSON_AddBoolToObject(al, "CarShapeDetection", 1);
    }
    cJSON_AddObjectToObject(o, "CommFunction");
    cJSON_AddObjectToObject(o, "NetServerFunction");
    cJSON *oth = cJSON_AddObjectToObject(o, "OtherFunction");
    if (oth) {
        cJSON_AddBoolToObject(oth, "SupportNetLocalSearch", 1);
        cJSON_AddBoolToObject(oth, "SupportIntelligentPlayBack", 1);   /* OPPlayBack SetIntelligentType */
        if (ai & AI_SUB_PLATE) cJSON_AddBoolToObject(oth, "SupportPlateDetect", 1);
        if (ai & AI_SUB_FACE) cJSON_AddBoolToObject(oth, "SupportFaceDetect", 1);
    }
    return o;
}

/* The recording disks and shares as XM's StorageInfo: one "physical
 * disk" each, its one partition with sizes in KiB as hex strings, its
 * type (0 read/write, 1 read-only, 3 redundant) and status (0 normal),
 * and the time its recordings span. */
static cJSON *storage_info(void)
{
    cJSON *a = cJSON_CreateArray();
    rec_target_status_t *ts = calloc(REC_TARGETS, sizeof *ts);
    int n = ts && a ? rec_store_targets(ts, REC_TARGETS) : 0;
    for (int i = 0; i < n; ++i) {
        const rec_target_status_t *t = &ts[i];
        cJSON *d = cJSON_CreateObject(), *parts = cJSON_CreateArray(), *pt = cJSON_CreateObject();
        if (!d || !parts || !pt) {
            cJSON_Delete(d);
            cJSON_Delete(parts);
            cJSON_Delete(pt);
            break;
        }
        char tot[20], rem[20], b0[24] = "", b1[24] = "";
        uint64_t free_b = t->size_bytes > t->used_bytes ? t->size_bytes - t->used_bytes : 0;
        snprintf(tot, sizeof tot, "0x%08llX", (unsigned long long)(t->size_bytes >> 10));
        snprintf(rem, sizeof rem, "0x%08llX", (unsigned long long)(free_b >> 10));
        for (int k = 0; k < 2; ++k) {
            uint64_t us = k ? t->newest_us : t->oldest_us;
            time_t tt = (time_t)(us / 1000000);
            struct tm tm;
            if (us && localtime_r(&tt, &tm)) strftime(k ? b1 : b0, 24, "%Y-%m-%d %H:%M:%S", &tm);
        }
        int type = t->role == REC_ROLE_REDUNDANT ? 3 : t->role == REC_ROLE_READONLY ? 1 : 0;
        int ok = t->state == RP_READY || t->state == RP_READONLY;
        cJSON_AddNumberToObject(pt, "DirverType", type);   /* sic, XM's */
        cJSON_AddBoolToObject(pt, "IsCurrent", t->state == RP_READY);
        cJSON_AddNumberToObject(pt, "LogicSerialNo", 0);
        cJSON_AddStringToObject(pt, "NewStartTime", b0);
        cJSON_AddStringToObject(pt, "NewEndTime", b1);
        cJSON_AddStringToObject(pt, "OldStartTime", b0);
        cJSON_AddStringToObject(pt, "OldEndTime", b1);
        cJSON_AddStringToObject(pt, "RemainSpace", rem);
        cJSON_AddNumberToObject(pt, "Status", ok ? 0 : 1);
        cJSON_AddStringToObject(pt, "TotalSpace", tot);
        cJSON_AddItemToArray(parts, pt);
        cJSON_AddNumberToObject(d, "PartNumber", 1);
        cJSON_AddItemToObject(d, "Partition", parts);
        cJSON_AddNumberToObject(d, "PlysicalNo", i);       /* sic */
        cJSON_AddItemToArray(a, d);
    }
    free(ts);
    return a;
}

/* NetWork.ChnStatus: each channel's camera, as an XM NVR lists its digital
 * channels. */
static cJSON *chn_status(void)
{
    cJSON *a = cJSON_CreateArray();
    for (int i = 0; a && i < channels_count(); ++i) {
        channel_status_t st;
        channels_status(i, &st);
        cJSON *o = cJSON_CreateObject();
        if (!o) break;
        char n[48];
        chan_name(i, n, sizeof n);
        cJSON_AddStringToObject(o, "ChnName", n);
        cJSON_AddStringToObject(o, "Status", !st.configured ? "NoConfig" : st.live ? "Connected" : "Disconnected");
        cJSON_AddStringToObject(o, "MainRes", "");
        cJSON_AddStringToObject(o, "ExtraRes", "");
        cJSON_AddBoolToObject(o, "Record", st.recording);
        cJSON_AddItemToArray(a, o);
    }
    return a;
}

/* ---- the channels' cameras: NetWork.RemoteDeviceV3 ------------------------------------- */

/* XM's Protocol for a camera: TCP (NETIP), ONVIF, RTSP. */
static const char *xm_protocol(const cam_addr_t *a)
{
    if (cam_is(a, "netip")) return "TCP";
    if (a->onvif_port > 0 || a->onvif_path[0]) return "ONVIF";
    return "RTSP";
}

/* Each channel as an XM NVR's digital channel: on or off, its camera (the
 * Decoder) or none. The password is never sent: an empty PassWord written
 * back keeps it. */
static cJSON *remote_devices(void)
{
    vigil_config_t *cf = malloc(sizeof *cf);
    cJSON *a = cJSON_CreateArray();
    if (!cf || !a) {
        free(cf);
        cJSON_Delete(a);
        return NULL;
    }
    config_get(cf);
    for (int i = 0; i < channels_count(); ++i) {
        const config_camera_t *cam = i < cf->n_cameras ? &cf->cameras[i] : NULL;
        const cam_addr_t *ad = cam ? &cam->addr : NULL;
        int has = ad && ad->protocol[0] && !cam_is(ad, "capture");
        cJSON *e = cJSON_CreateObject();
        if (!e) break;
        cJSON_AddStringToObject(e, "ConnType", "SINGLE");
        cJSON_AddBoolToObject(e, "EnCheckTime", 1);
        cJSON_AddBoolToObject(e, "Enable", cam && cam->enabled && (has || (ad && cam_is(ad, "capture"))));
        cJSON_AddStringToObject(e, "SingleConnId", "0x00000001");
        cJSON_AddBoolToObject(e, "SynchResolution", 0);
        cJSON_AddNumberToObject(e, "TourIntv", 10);
        if (!has) {
            cJSON_AddNullToObject(e, "Decoder");
        } else {
            cJSON *dl = cJSON_AddArrayToObject(e, "Decoder"), *d = cJSON_CreateObject();
            if (dl && d) {
                char n[48];
                chan_name(i, n, sizeof n);
                cJSON_AddNumberToObject(d, "Channel", ad->channel);
                cJSON_AddStringToObject(d, "ConfName", n);
                cJSON_AddStringToObject(d, "DevType", "IPC");
                cJSON_AddBoolToObject(d, "Enable", cam->enabled);
                cJSON_AddStringToObject(d, "IPAddress", ad->host);
                cJSON_AddNumberToObject(d, "Interval", 10);
                cJSON_AddStringToObject(d, "MacAddr", "");
                cJSON_AddStringToObject(d, "MainRtspUrl", "");
                cJSON_AddStringToObject(d, "PassWord", "");
                cJSON_AddNumberToObject(d, "Port", cam_port(ad));
                cJSON_AddStringToObject(d, "Protocol", xm_protocol(ad));
                cJSON_AddStringToObject(d, "SerialNo", "");
                cJSON_AddStringToObject(d, "StreamType", "MAIN");
                cJSON_AddStringToObject(d, "SubRtspUrl", "");
                cJSON_AddNumberToObject(d, "TransModel", 0);
                cJSON_AddStringToObject(d, "UserName", ad->user);
                cJSON_AddItemToArray(dl, d);
            } else {
                cJSON_Delete(d);
            }
        }
        cJSON_AddItemToArray(a, e);
    }
    free(cf);
    return a;
}

/* A channel with no camera, every field the schema's default (an empty
 * enum is not a valid value): what the API's PUT of {"protocol": ""}
 * makes. 0, or -1. */
static int camera_empty(config_camera_t *cam)
{
    static config_camera_t def;
    static int have;
    if (!have) {
        vigil_config_t *tmp = calloc(1, sizeof *tmp);
        cJSON *doc = cJSON_Parse("{\"cameras\": [{\"protocol\": \"\"}]}");
        schema_errors_t e = { 0 };
        const schema_section_t *sec = NULL;
        for (int i = 0; i < config_schema.n_sections && !sec; ++i)
            if (!strcmp(config_schema.sections[i].key, "cameras")) sec = &config_schema.sections[i];
        if (tmp && doc && sec &&
            schema_section_from_json(&config_schema, sec, cJSON_GetObjectItem(doc, "cameras"), tmp, 1, &e) == 0 &&
            tmp->n_cameras == 1) {
            def = tmp->cameras[0];
            have = 1;
        }
        cJSON_Delete(doc);
        free(tmp);
        if (!have) return -1;
    }
    *cam = def;
    return 0;
}

/* A RemoteDeviceV3 written: the channels in the client's order, each its
 * camera on or off, the camera's address and login. An entry is the
 * camera it names (the same address and device channel; the same address
 * on another port too); one that moved goes to its new channel with its
 * settings and recordings, and what names its channel follows it
 * (config_swap_channels, as the Channels page's Order). A new NETIP or
 * RTSP camera is written as it is given; a new ONVIF one is asked for its
 * streams first (the discovery's manual add). 100, or XM's error code
 * with the reason in `why`. */
static int remote_devices_set(conn_t *c, const cJSON *list, char *why, size_t cap)
{
    vigil_config_t *cf = malloc(sizeof *cf);
    if (!cf) return 101;
    config_get(cf);
    /* Up to the channels the recorder has, not those running now (with
     * every camera emptied or off none runs, and a client must still be
     * able to give them back): the Mode's, analog and IP, else the
     * platform's most, as the Channels page's Reorder (api.c). */
    int nch = cf->mode.analog + cf->mode.ip, n = cJSON_GetArraySize(list);
    if (nch <= 0) nch = hal_caps()->max_channels > 0 ? hal_caps()->max_channels : CHANNEL_MAX;
    if (nch < cf->n_cameras) nch = cf->n_cameras;
    if (nch > CHANNEL_MAX) nch = CHANNEL_MAX;
    if (!cJSON_IsArray(list) || n < 1 || n > nch) {
        snprintf(why, cap, "%d entries for %d channels", n, nch);
        free(cf);
        return 103;
    }
    int want[CHANNEL_MAX], pos[CHANNEL_MAX], used[CHANNEL_MAX] = { 0 };
    const cJSON *dec[CHANNEL_MAX];
    /* What each entry is: -2 no camera, -1 a new one, else the camera it was. */
    for (int pass = 0; pass < 2; ++pass)
        for (int i = 0; i < n; ++i) {
            const cJSON *e = cJSON_GetArrayItem(list, i), *dl = cJSON_GetObjectItemCaseSensitive(e, "Decoder");
            const cJSON *d = cJSON_IsArray(dl) ? cJSON_GetArrayItem(dl, 0) : NULL;
            const char *ip = jstr(d, "IPAddress");
            if (pass == 0) {
                dec[i] = d;
                want[i] = d && ip && ip[0] ? -1 : -2;
            }
            if (want[i] != -1) continue;
            int port = jint(d, "Port", 0), dch = jint(d, "Channel", 0);
            const char *rp = jstr(d, "Protocol");
            for (int j = 0; j < cf->n_cameras && j < CHANNEL_MAX && want[i] == -1; ++j) {
                const cam_addr_t *a = &cf->cameras[j].addr;
                if (used[j] || !a->protocol[0] || cam_is(a, "capture") || strcmp(a->host, ip) || a->channel != dch)
                    continue;
                /* Another protocol at the same address is another camera:
                 * written as a new one, not moved. */
                if (rp && rp[0] && strcasecmp(rp, xm_protocol(a))) continue;
                if (pass == 0 && port && cam_port(a) != port) continue;     /* the same port first */
                want[i] = j;
                used[j] = 1;
            }
        }
    for (int j = 0; j < CHANNEL_MAX; ++j) pos[j] = j;
    int rc = 100;
    /* The cameras to their new channels, one swap at a time. */
    for (int i = 0; i < n && rc == 100; ++i) {
        int j = want[i];
        if (j < 0 || pos[j] == i) continue;
        int k = pos[j];
        if (config_swap_channels(cf, k, i) < 0) {
            snprintf(why, cap, "channel %d or %d is a local input, which stays where the mode puts it", k + 1, i + 1);
            rc = 103;
            break;
        }
        for (int x = 0; x < CHANNEL_MAX; ++x)
            if (pos[x] == i) pos[x] = k;
        pos[j] = i;
    }
    int onvif_ch = -1;
    disc_manual_t onvif;
    memset(&onvif, 0, sizeof onvif);
    /* The slots past the cameras configured may hold an older, longer
     * list's (config_get copies them all): cleared before the list grows. */
    for (int j = cf->n_cameras; j < n && j < CHANNEL_MAX; ++j) camera_empty(&cf->cameras[j]);
    for (int i = 0; i < n && rc == 100; ++i) {
        const cJSON *e = cJSON_GetArrayItem(list, i), *d = dec[i];
        if (i >= cf->n_cameras) {
            if (want[i] == -2) continue;
            camera_empty(&cf->cameras[i]);
            cf->n_cameras = i + 1;
        }
        config_camera_t *cam = &cf->cameras[i];
        if (cam_is(&cam->addr, "capture")) {        /* a local input: only on or off */
            cam->enabled = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(e, "Enable"));
            continue;
        }
        if (want[i] == -2) {                        /* no camera there now */
            if (cam->addr.protocol[0]) camera_empty(cam);
            continue;
        }
        const char *proto = jstr(d, "Protocol"), *user = jstr(d, "UserName"), *pass = jstr(d, "PassWord");
        const char *name = jstr(d, "ConfName");
        if (!proto) proto = "TCP";
        cam->enabled = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(e, "Enable"));
        if (want[i] == -1) {
            /* A new camera on this channel. An ONVIF one is asked for its
             * streams first (the search's manual add, which writes it):
             * the channel keeps what it had until then, so a search that
             * cannot take it now loses nothing. */
            if (!strcasecmp(proto, "ONVIF")) {
                onvif.kind = DISC_MANUAL_ONVIF;
                snprintf(onvif.host, sizeof onvif.host, "%s", jstr(d, "IPAddress"));
                onvif.port = jint(d, "Port", 0) == 34567 ? 0 : jint(d, "Port", 0);
                snprintf(onvif.user, sizeof onvif.user, "%s", user ? user : "admin");
                snprintf(onvif.pass, sizeof onvif.pass, "%s", pass ? pass : "");
                onvif.dev_channel = jint(d, "Channel", 0) + 1;
                if (onvif_ch >= 0) {
                    snprintf(why, cap, "one new ONVIF camera at a time (it is asked for its streams)");
                    rc = 103;
                }
                onvif_ch = i;
                continue;
            }
            {
                /* the new camera's address from blank; its channel's other
                 * settings (recording, name) stay */
                config_camera_t blank;
                if (camera_empty(&blank) == 0) cam->addr = blank.addr;
                else memset(&cam->addr, 0, sizeof cam->addr);
            }
            int rtsp = !strcasecmp(proto, "RTSP");
            const char *url = jstr(d, "MainRtspUrl");
            char uwhy[96];
            if (rtsp && url && url[0] && cam_addr_from_url(url, &cam->addr, uwhy, sizeof uwhy) == 0) {
                /* The URL says where the camera is (its host and port,
                 * not IPAddress and XM's Port); a sub-stream URL is a path
                 * on the same camera, or refused. */
                const char *sub = jstr(d, "SubRtspUrl");
                cam_addr_t s2;
                if (sub && sub[0]) {
                    if (cam_addr_from_url(sub, &s2, uwhy, sizeof uwhy) < 0 || strcmp(s2.protocol, cam->addr.protocol) ||
                        strcasecmp(s2.host, cam->addr.host) || cam_port(&s2) != cam_port(&cam->addr)) {
                        snprintf(why, cap, "channel %d: SubRtspUrl is not a stream of the camera MainRtspUrl names", i + 1);
                        rc = 103;
                    } else {
                        snprintf(cam->addr.sub_path, sizeof cam->addr.sub_path, "%s", s2.path);
                    }
                }
                memset(&s2, 0, sizeof s2);
            } else {
                snprintf(cam->addr.protocol, sizeof cam->addr.protocol, "%s", rtsp ? "rtsp" : "netip");
                snprintf(cam->addr.host, sizeof cam->addr.host, "%s", jstr(d, "IPAddress"));
                cam->addr.port = jint(d, "Port", 0);
            }
            cam->addr.channel = jint(d, "Channel", 0);
        } else {
            /* The camera it was: its address may have moved to another port. */
            int port = jint(d, "Port", 0);
            if (port > 0 && port < 65536) cam->addr.port = port;
        }
        if (user && user[0]) snprintf(cam->addr.user, sizeof cam->addr.user, "%s", user);
        /* An empty password (the one this server sends) or "***" keeps the stored one. */
        if (pass && pass[0] && strcmp(pass, SCHEMA_REDACTED))
            snprintf(cam->addr.password, sizeof cam->addr.password, "%s", pass);
        if (name && name[0]) snprintf(cam->name, sizeof cam->name, "%.31s", name);
    }
    /* The list is every channel's state: the channels after a shorter one
     * have no camera now (a local input stays, the Mode's). */
    for (int j = n; rc == 100 && j < cf->n_cameras && j < CHANNEL_MAX; ++j)
        if (!cam_is(&cf->cameras[j].addr, "capture") && cf->cameras[j].addr.protocol[0]) camera_empty(&cf->cameras[j]);
    if (rc == 100) {
        schema_errors_t e = { 0 };
        config_rc_t r = config_replace(cf, &e);
        if (r != CONFIG_OK && r != CONFIG_EUNSYNCED) {
            snprintf(why, cap, "%s%s%s", e.n ? e.e[0].path : "", e.n ? ": " : "", e.n ? e.e[0].msg : "not saved");
            rc = 103;
        }
    }
    free(cf);
    if (rc == 100 && onvif_ch >= 0 && disc_assign_manual_job(&onvif, onvif_ch + 1, "", 1) < 0) {
        snprintf(why, cap, "the new ONVIF camera on channel %d: the search is busy, try again (the other "
                 "channels are saved, that one is as it was)", onvif_ch + 1);
        rc = 103;
    }
    memset(&onvif, 0, sizeof onvif);
    if (rc == 100) {
        oplog_actor(c->user, "netip", c->peer_s);
        vg_log("netip server: %s: %s set the channels' cameras (NetWork.RemoteDeviceV3)", c->peer_s, c->user);
    }
    return rc;
}

/* ChannelTitle written (1046): the channels' names. */
static int titles_set(conn_t *c, const cJSON *list, char *why, size_t cap)
{
    if (!cJSON_IsArray(list)) return 103;
    vigil_config_t *cf = malloc(sizeof *cf);
    if (!cf) return 101;
    config_get(cf);
    int n = cJSON_GetArraySize(list);
    for (int i = 0; i < n && i < cf->n_cameras; ++i) {
        const cJSON *t = cJSON_GetArrayItem(list, i);
        if (cJSON_IsString(t)) snprintf(cf->cameras[i].name, sizeof cf->cameras[i].name, "%.31s", t->valuestring);
    }
    schema_errors_t e = { 0 };
    config_rc_t r = config_replace(cf, &e);
    free(cf);
    if (r != CONFIG_OK && r != CONFIG_EUNSYNCED) {
        snprintf(why, cap, "%s", e.n ? e.e[0].msg : "not saved");
        return 103;
    }
    vg_log("netip server: %s: %s renamed the channels", c->peer_s, c->user);
    return 100;
}

/* ---- AI pushes (2060 subscribe, 2062 claim, 2064 / 3016 records: OPIntelAnalysePushImg) --- */

static conn_t *session_conn(uint32_t session);


/* A detection's record, as XM's cameras push it (OpenIPC/majestic#375;
 * vigil's camera side reads it, ai_push.h): u32 the picture's length, 0,
 * the JSON's with its NUL, 0, 16 reserved bytes, the JPEG, the JSON and
 * its NUL, little-endian. One picture a record: ImgType 1 the whole
 * frame, 2 the target, 3 the plate cut out of the picture it was read
 * in (as OpenIPC majestic says it), given to who asks with 4. The JSON: the plate's in both of XM's schemas,
 * a person's or a face's as Pedestrian / Face. */
static uint8_t *ai_record(int ch, const ai_shot_t *sh, int type, size_t *len)
{
    const ai_push_t *m = &sh->meta;
    const uint8_t *jpg = type == 1 ? sh->full : type == 2 ? sh->target : sh->plate;
    size_t jl = type == 1 ? sh->full_len : type == 2 ? sh->target_len : sh->plate_len;
    if (!jpg || !jl) return NULL;
    cJSON *doc = cJSON_CreateObject(), *o = cJSON_CreateObject();
    if (!doc || !o) {
        cJSON_Delete(doc);
        cJSON_Delete(o);
        return NULL;
    }
    time_t now = time(NULL);
    char t1[24], t2[16];
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(t1, sizeof t1, "%Y-%m-%d %H:%M:%S", &tm);
    strftime(t2, sizeof t2, "%Y%m%d%H%M%S", &tm);
    cJSON_AddNumberToObject(o, "Channel", ch);
    cJSON_AddNumberToObject(o, "ImgType", type);
    cJSON_AddNumberToObject(o, "EnterOrLeave", m->enter >= 0 ? m->enter : 0);
    cJSON_AddStringToObject(o, "PictureType", "jpg");
    /* the recorder's clock, as its recordings and file lists are: an app
     * plays the recording from this time, and a camera's own (its Time)
     * may be off when its clock is not set from the recorder */
    cJSON_AddStringToObject(o, "Time", t1);
    if (m->cam_time[0]) cJSON_AddStringToObject(o, "CameraTime", m->cam_time);
    cJSON_AddStringToObject(o, "TCPTime", t2);
    const ai_box_t *bx = &m->box;
    if (m->kind == AI_KIND_PLATE) {
        cJSON_AddStringToObject(o, "FaceDetectType", "VehicleDetection");
        cJSON_AddStringToObject(o, "VehicleID", m->object);
        cJSON_AddStringToObject(o, "CarPlate", m->plate);
        cJSON_AddNumberToObject(o, "CarPlateColor", m->color >= 0 ? m->color : 0);
        cJSON_AddNumberToObject(o, "CarPlateAccuracy", m->conf >= 0 ? m->conf : 0);
        cJSON_AddNumberToObject(o, "CarPlateX", bx->x);
        cJSON_AddNumberToObject(o, "CarPlateY", bx->y);
        cJSON_AddNumberToObject(o, "CarPlateWidth", bx->w);
        cJSON_AddNumberToObject(o, "CarPlateHeight", bx->h);
        cJSON_AddStringToObject(o, "PlateCode", m->plate);
        cJSON_AddNumberToObject(o, "PlateType", m->plate_type >= 0 ? m->plate_type : 1);
        cJSON *r = cJSON_AddObjectToObject(o, "PlateRect");
        if (r) {
            cJSON_AddNumberToObject(r, "TopY", bx->y);
            cJSON_AddNumberToObject(r, "LeftX", bx->x);
            cJSON_AddNumberToObject(r, "Width", bx->w);
            cJSON_AddNumberToObject(r, "Height", bx->h);
        }
    } else {
        cJSON_AddStringToObject(o, "FaceDetectType", m->kind == AI_KIND_FACE ? "Face" : "Pedestrian");
        cJSON_AddStringToObject(o, "FaceID", m->object);
        cJSON *r = cJSON_AddObjectToObject(o, "OriginalCoordinates");
        if (r) {
            cJSON_AddNumberToObject(r, "left", bx->x);
            cJSON_AddNumberToObject(r, "top", bx->y);
            cJSON_AddNumberToObject(r, "right", bx->x + bx->w);
            cJSON_AddNumberToObject(r, "bottom", bx->y + bx->h);
        }
    }
    cJSON_AddStringToObject(doc, "Name", "OPIntelAnalysePushImg");
    cJSON_AddItemToObject(doc, "OPIntelAnalysePushImg", o);
    char *js = cJSON_PrintUnformatted(doc);
    cJSON_Delete(doc);
    if (!js) return NULL;
    size_t sl = strlen(js) + 1, n = AI_PUSH_HDR + jl + sl;
    uint8_t *b = calloc(1, n);
    if (b) {
        uint32_t w[3] = { (uint32_t)jl, 0, (uint32_t)sl };
        for (int k = 0; k < 3; ++k)
            for (int i = 0; i < 4; ++i) b[k * 4 + i] = (uint8_t)(w[k] >> (8 * i));
        memcpy(b + AI_PUSH_HDR, jpg, jl);
        memcpy(b + AI_PUSH_HDR + jl, js, sl);
        *len = n;
    }
    free(js);
    return b;
}

static unsigned ai_sub_of(ai_kind_t k)
{
    return k == AI_KIND_PLATE ? AI_SUB_PLATE : k == AI_KIND_HUMAN ? AI_SUB_HUMAN : k == AI_KIND_FACE ? AI_SUB_FACE : 0;
}

/* The message a kind's records go in: an XM recorder reads the plates' from
 * 2064 and people's and faces' from 3016 only (its firmware, V4.03.R11;
 * XM's cameras send them so). */
static uint16_t ai_msgid(unsigned k) { return k == AI_SUB_PLATE ? 2064 : 3016; }

/* ai_m's index of AI_SUB_* bit `k`. */
static int ai_ix(unsigned k) { return k == AI_SUB_PLATE ? 0 : k == AI_SUB_HUMAN ? 1 : 2; }

/* Under g_lock: queue entry `i` of `c` freed and taken out. */
static void ai_unqueue(conn_t *c, int i)
{
    free(c->aq[i].b);
    c->aq_bytes -= c->aq[i].n;
    g_aq_all -= c->aq[i].n;
    memmove(&c->aq[i], &c->aq[i + 1], sizeof c->aq[0] * (size_t)(c->aq_n - i - 1));
    --c->aq_n;
}

/* Under g_lock: a copy of record `b`, to go as message `id`, into `c`'s
 * queue (the oldest dropped when it is full). */
static void ai_enqueue(conn_t *c, uint16_t id, const uint8_t *b, size_t n)
{
    /* room: this connection's oldest go first; past what all may hold, the new one is not kept */
    int first = c->aq_sending ? 1 : 0;
    while (c->aq_n > first && (c->aq_n == AIQ_MAX || c->aq_bytes + n > AIQ_BYTES || g_aq_all + n > mem_budget()->netip_ai))
        ai_unqueue(c, first);
    if (c->aq_n == AIQ_MAX || c->aq_bytes + n > AIQ_BYTES || g_aq_all + n > mem_budget()->netip_ai) return;
    uint8_t *x = malloc(n);
    if (!x) return;
    memcpy(x, b, n);
    c->aq[c->aq_n].b = x;
    c->aq[c->aq_n].n = n;
    c->aq[c->aq_n].id = id;
    ++c->aq_n;
    c->aq_bytes += n;
    g_aq_all += n;
    wake_up(c);
}

/* Under g_lock: where `c`'s pushes go: the connection that claimed them,
 * or `c`. */
static conn_t *ai_dest(conn_t *c)
{
    for (int i = 0; i < CONN_MAX; ++i) {
        conn_t *x = &g_conn[i];
        if (x->used && !x->done && x->ai_claim && x->owner == c->session) return x;
    }
    return c;
}

/* ai_img's thread: each subscription of the detection's channel and kind
 * gets its pictures, the records built once. */
static void on_shot(void *user, int ch, const ai_shot_t *sh)
{
    (void)user;
    unsigned k = ai_sub_of(sh->meta.kind);
    if (!k || ch < 0 || ch >= CHANNEL_MAX || sh->meta.unconfirmed) return;
    int ix = ai_ix(k);
    pthread_mutex_lock(&g_lock);
    int want = 0;
    for (int i = 0; i < CONN_MAX; ++i)
        if (g_conn[i].used && !g_conn[i].done && g_conn[i].session && (g_conn[i].ai_k[ch] & k)) want |= g_conn[i].ai_m[ch][ix];
    pthread_mutex_unlock(&g_lock);
    if (!want) return;
    size_t rl[3] = { 0 };
    uint8_t *rec[3];                        /* ImgTypeMsk's bits, ImgType less 1 */
    for (int j = 0; j < 3; ++j) rec[j] = want & 1 << j ? ai_record(ch, sh, j + 1, &rl[j]) : NULL;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < CONN_MAX; ++i) {
        conn_t *c = &g_conn[i];
        if (!c->used || c->done || !c->session || !(c->ai_k[ch] & k) || !(c->perms & PERM_LIVE)) continue;
        conn_t *d = ai_dest(c);
        for (int j = 0; j < 3; ++j)
            if (rec[j] && (c->ai_m[ch][ix] & 1 << j)) ai_enqueue(d, ai_msgid(k), rec[j], rl[j]);
    }
    pthread_mutex_unlock(&g_lock);
    for (int j = 0; j < 3; ++j) free(rec[j]);
}

/* Send what on_shot queued (the connection's thread): each record in
 * messages of AI_CHUNK bytes at most, the rest in the next. -1: gone. */
static int ai_send(conn_t *c)
{
    for (int sent = 0;; ++sent) {
        pthread_mutex_lock(&g_lock);
        if (!c->aq_n) {
            pthread_mutex_unlock(&g_lock);
            return 0;
        }
        if (sent == AIQ_BURST || atomic_load(&g_stop) || atomic_load(&c->kill)) {
            /* the rest next turn: the requests and the other streams between */
            wake_up(c);
            pthread_mutex_unlock(&g_lock);
            return 0;
        }
        uint8_t *b = c->aq[0].b;
        size_t n = c->aq[0].n;
        uint16_t id = c->aq[0].id;
        c->aq[0].b = NULL;                      /* sent from here: its bytes still counted until freed */
        c->aq_sending = 1;
        uint32_t sess = c->owner ? c->owner : c->session;
        pthread_mutex_unlock(&g_lock);
        int rc = 0;
        for (size_t at = 0; at < n && rc == 0; at += AI_CHUNK) {
            size_t part = n - at > AI_CHUNK ? AI_CHUNK : n - at;
            uint8_t hdr[NETIP_HDR_LEN];
            netip_hdr_t r = { .version = 1, .session = sess, .seq = c->mseq++, .msgid = id, .len = (uint32_t)part };
            netip_hdr_put(hdr, &r);
            rc = send_all(c->fd, hdr, sizeof hdr) < 0 || send_all(c->fd, b + at, part) < 0 ? -1 : 0;
        }
        free(b);
        pthread_mutex_lock(&g_lock);
        ai_unqueue(c, 0);
        c->aq_sending = 0;
        pthread_mutex_unlock(&g_lock);
        if (rc < 0) return -1;
    }
}

/* Under g_lock: the queue emptied (the connection ends). */
static void ai_drop(conn_t *c)
{
    while (c->aq_n) ai_unqueue(c, 0);
    memset(c->ai_k, 0, sizeof c->ai_k);
}

/* 2060: {"OPIntelAnalysePushImg": {Channel, IntelType (CarPlate,
 * HumanDetection, Face), Opr (Start, Stop, Request), ImgTypeMsk}}: 2061.
 * 2062 Opr Claim (or any 2062): a second connection from the address that
 * logged in, naming its session, takes that session's pushes: 2063 (Name
 * "", as a stock IPC answers). A Request is answered and sends nothing
 * more than what comes (vigil keeps no last result to send again). */
static int do_ai_push(conn_t *c, const netip_hdr_t *h, const cJSON *req)
{
    const cJSON *op = cJSON_GetObjectItemCaseSensitive(req, "OPIntelAnalysePushImg");
    const char *opr = jstr(op, "Opr"), *intel = jstr(op, "IntelType");
    int claim = h->msgid == 2062 || (opr && !strcasecmp(opr, "Claim"));
    pthread_mutex_lock(&g_lock);
    if (claim) {
        int ret = 100;
        if (!c->session && (!c->owner || c->ai_claim)) {
            uint32_t s = h->session;
            const char *js = jstr(req, "SessionID");
            if (js) netip_session_parse(js, &s);
            conn_t *o = session_conn(s);
            if (!o || !same_client(o, c)) ret = 105;
            else if (!(o->perms & PERM_LIVE)) ret = 107;
            else {
                /* one connection takes a session's pushes: the last to claim them */
                for (int i = 0; i < CONN_MAX; ++i)
                    if (&g_conn[i] != c && g_conn[i].used && g_conn[i].ai_claim && g_conn[i].owner == s) g_conn[i].ai_claim = 0;
                c->owner = s;
                c->perms = o->perms;
                c->via_level = o->via_level;
                c->ai_claim = 1;
                snprintf(c->user, sizeof c->user, "%s", o->user);
            }
        } else if (c->session) {
            /* the logged-in connection: the pushes come back to it */
            for (int i = 0; i < CONN_MAX; ++i)
                if (g_conn[i].used && g_conn[i].ai_claim && g_conn[i].owner == c->session) g_conn[i].ai_claim = 0;
        } else {
            ret = 103;                          /* a connection already carrying live view or playback */
        }
        pthread_mutex_unlock(&g_lock);
        if (ret != 100) vg_log("netip server: %s: AI push claim refused (Ret %d)", c->peer_s, ret);
        if (reply_ret(c, h, "", ret) < 0) return -1;
        return ret == 100 || c->session ? 0 : -1;
    }
    int ch = jint(op, "Channel", -1), mask = jint(op, "ImgTypeMsk", 1) & AI_PIC_ALL;
    unsigned k = !intel ? 0 : !strcasecmp(intel, "CarPlate") ? AI_SUB_PLATE
               : !strcasecmp(intel, "HumanDetection") || !strcasecmp(intel, "Pedestrian") ? AI_SUB_HUMAN
               : !strcasecmp(intel, "Face") ? AI_SUB_FACE : 0;
    int ret = !c->session ? 105 : !(c->perms & PERM_LIVE) ? 107 : ch < 0 || ch >= channels_count() || ch >= CHANNEL_MAX ? 103
            : !k ? (intel && (!strcasecmp(intel, "FDR") || !strcasecmp(intel, "RSP")) ? 605 : 607)
            : !opr ? 103 : 100;
    if (ret == 100) {
        if (!strcasecmp(opr, "Start")) {
            c->ai_k[ch] |= (uint8_t)k;
            c->ai_m[ch][ai_ix(k)] = (uint8_t)(mask ? mask : 1);
        } else if (!strcasecmp(opr, "Stop")) {
            c->ai_k[ch] &= (uint8_t)~k;
        } else if (strcasecmp(opr, "Request")) {
            ret = 103;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return reply_ret(c, h, "OPIntelAnalysePushImg", ret);
}

/* ---- a camera's detection as XM's Detect.* (detect.h, whatever the camera's protocol) ----- */

/* Detect.MotionDetect.[N], Detect.HumanDetection.[N] (with its tripwire and
 * perimeter rules, PedRule), Detect.FaceDetection.[N],
 * Detect.CarShapeDetection.[N]: what an XM client sets on the camera of
 * channel N, read from and written to the camera (det_read, det_write,
 * which block: the connection's thread). */
enum { XD_MOTION, XD_HUMAN, XD_FACE, XD_CAR, XD_N };
static const char *const k_xd[XD_N] = { "Detect.MotionDetect", "Detect.HumanDetection", "Detect.FaceDetection",
                                        "Detect.CarShapeDetection" };
/* XM's HumanDetection holds the tripwire and perimeter rules (PedRule),
 * which vigil has as line and intrusion events: its kind carries those
 * bits as well as CH_EV_HUMAN. */
static const unsigned k_xd_ev[XD_N] = { CH_EV_MOTION, CH_EV_HUMAN | CH_EV_LINE | CH_EV_INTRUSION, CH_EV_FACE,
                                        CH_EV_VEHICLE };

/* "Detect.HumanDetection.[2]": XD_HUMAN, *ch 2; -1 not one or no such channel. */
static int xd_of(const char *name, int *ch)
{
    const char *b = strstr(name, ".[");
    if (!b) return -1;
    char *end;
    long n = strtol(b + 2, &end, 10);
    if (end == b + 2 || strcmp(end, "]") || n < 0 || n >= channels_count()) return -1;
    size_t l = (size_t)(b - name);
    for (int k = 0; k < XD_N; ++k)
        if (strlen(k_xd[k]) == l && !strncmp(name, k_xd[k], l)) {
            *ch = (int)n;
            return k;
        }
    return -1;
}

/* XM's motion grid is 22 columns (Region's hex rows); a camera's wider one
 * (ONVIF's, up to 32) cannot be said in it and is left out, not cut. */
#define XD_COLS 22

/* XM's shape of kind `k`, to be filled by det_netip_apply: the motion grid's
 * rows, the rule slots (a line or a field each). */
static cJSON *xd_template(int k, const det_caps_t *caps)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddBoolToObject(o, "Enable", 0);
    if (k == XD_MOTION) {
        cJSON_AddNumberToObject(o, "Level", 3);
        cJSON *reg = caps->cols <= XD_COLS ? cJSON_AddArrayToObject(o, "Region") : NULL;
        for (int r = 0; reg && r < caps->rows; ++r) cJSON_AddItemToArray(reg, cJSON_CreateString("0x00000000"));
    } else if (k == XD_HUMAN) {
        cJSON_AddNumberToObject(o, "Sensitivity", 2);
        cJSON_AddBoolToObject(o, "ShowRule", 0);
        cJSON_AddBoolToObject(o, "ShowTrack", 0);
        int slots = caps->max_shapes ? caps->max_shapes : caps->max_lines + caps->max_fields;
        cJSON *rules = slots > 0 ? cJSON_AddArrayToObject(o, "PedRule") : NULL;
        for (int i = 0; rules && i < slots; ++i) {
            cJSON *r = cJSON_CreateObject();
            if (!r) break;
            cJSON_AddBoolToObject(r, "Enable", 0);
            cJSON_AddNumberToObject(r, "RuleType", 0);
            cJSON_AddItemToArray(rules, r);
        }
    }
    return o;
}

static cJSON *xd_get(conn_t *c, int k, int ch)
{
    (void)c;
    det_info_t *i = malloc(sizeof *i);
    if (!i) return NULL;
    cJSON *o = NULL;
    if (det_read(ch, i) == 0 && i->state == DET_READY && (i->caps.supported & k_xd_ev[k])) {
        o = xd_template(k, &i->caps);
        det_netip_apply(k == XD_MOTION ? o : NULL, k == XD_HUMAN ? o : NULL, k == XD_FACE ? o : NULL,
                        k == XD_CAR ? o : NULL, &i->caps, &i->set);
    }
    free(i);
    return o;
}

/* Whether XM's PedRule `rules` can be written as vigil writes rules: the
 * lines first, then the fields, then the empty slots; one switch for all
 * the lines and one for all the fields. A camera's own layout outside
 * that is refused, not rewritten. */
static int xd_rules_fit(const cJSON *rules, const det_set_t *in, char *why, size_t cap)
{
    int phase = 0, nl = 0, nf = 0, len = -1, fen = -1;
    const cJSON *r;
    cJSON_ArrayForEach(r, rules) {
        const cJSON *t = cJSON_GetObjectItemCaseSensitive(r, "RuleType");
        int type = cJSON_IsNumber(t) ? t->valueint : 0, en = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(r, "Enable"));
        const cJSON *pts = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(r, "RuleLine"), "Pts");
        const cJSON *pn = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(r, "RuleRegion"), "PtsNum");
        int used = type == 0 ? (jint(pts, "StartX", 0) || jint(pts, "StopX", 0) || jint(pts, "StartY", 0) ||
                                jint(pts, "StopY", 0))
                             : cJSON_IsNumber(pn) && pn->valueint > 0;
        if (!used) {
            if (en) { snprintf(why, cap, "a rule switched on with no line or field"); return 0; }
            phase = 2;
            continue;
        }
        if (phase == 2 || (type == 0 && phase == 1)) { snprintf(why, cap, "the rules are not lines first, then fields"); return 0; }
        if (type == 0) {
            if (len >= 0 && len != en) { snprintf(why, cap, "the lines are not all on or all off"); return 0; }
            len = en;
            ++nl;
        } else {
            phase = 1;
            if (fen >= 0 && fen != en) { snprintf(why, cap, "the fields are not all on or all off"); return 0; }
            fen = en;
            ++nf;
        }
    }
    if (nl != in->n_lines || nf != in->n_fields) { snprintf(why, cap, "more lines or fields than the camera takes, or one it cannot read"); return 0; }
    return 1;
}

typedef struct {
    int          k;
    const cJSON *v;
} xd_ctx_t;

/* det_update's merge: the client's object for kind `k` over what the
 * camera has now (read under the channel's lock): only the switches,
 * sensitivity, grid and rules the object holds change. */
static int xd_merge(void *ctx, const det_caps_t *caps, det_set_t *want, char *why, size_t cap)
{
    const xd_ctx_t *x = ctx;
    int k = x->k;
    const cJSON *v = x->v;
    det_set_t in;
    det_caps_t icaps;
    memset(&in, 0, sizeof in);
    det_netip_parse(k == XD_MOTION ? v : NULL, k == XD_HUMAN ? v : NULL, k == XD_FACE ? v : NULL, k == XD_CAR ? v : NULL,
                    NULL, &icaps, &in);
    unsigned main = k == XD_MOTION ? CH_EV_MOTION : k == XD_HUMAN ? CH_EV_HUMAN : k == XD_FACE ? CH_EV_FACE : CH_EV_VEHICLE;
    if (cJSON_GetObjectItemCaseSensitive(v, "Enable")) want->enabled = (want->enabled & ~main) | (in.enabled & main);
    if (k == XD_MOTION) {
        if (in.sens[0] >= 0) want->sens[0] = in.sens[0];
        if (cJSON_GetObjectItemCaseSensitive(v, "Region")) {
            if (caps->cols > XD_COLS) {
                snprintf(why, cap, "the camera's grid is %d columns, wider than XM's %d", caps->cols, XD_COLS);
                return -1;
            }
            for (int r = 0; r < icaps.rows && r < caps->rows; ++r) want->grid[r] = in.grid[r];
        }
    } else if (k == XD_HUMAN) {
        if (in.sens[1] >= 0) want->sens[1] = in.sens[1];
        const cJSON *rules = cJSON_GetObjectItemCaseSensitive(v, "PedRule");
        if (cJSON_IsArray(rules)) {
            if (!xd_rules_fit(rules, &in, why, cap)) return -1;
            want->n_lines = in.n_lines;
            memcpy(want->lines, in.lines, sizeof want->lines);
            want->n_fields = in.n_fields;
            memcpy(want->fields, in.fields, sizeof want->fields);
            unsigned rb = CH_EV_LINE | CH_EV_INTRUSION;
            want->enabled = (want->enabled & ~rb) | (in.enabled & rb);
        }
    }
    return 0;
}

static int xd_set(conn_t *c, int k, int ch, const cJSON *v, char *why, size_t cap)
{
    if (!cJSON_IsObject(v)) {
        snprintf(why, cap, "no %s object", k_xd[k]);
        return 103;
    }
    det_info_t *out = malloc(sizeof *out);
    if (!out) return 103;
    xd_ctx_t x = { k, v };
    oplog_actor(c->user, "netip", c->peer_s);
    int ret = 100;
    if (det_update(ch, xd_merge, &x, out) != 0) {
        snprintf(why, cap, "%s", out->error[0] ? out->error : "not written");
        ret = out->state == DET_READY ? 103 : 607;
    } else if (out->verified == 0) {
        /* XM has no answer for written but read back otherwise: the write
         * stands (100), the difference is logged */
        vg_log("netip server: %s: %s.[%d] written, the camera reads back otherwise: %s", c->peer_s, k_xd[k], ch,
               out->mismatch);
    }
    free(out);
    return ret;
}

static int do_set(conn_t *c, const netip_hdr_t *h, const cJSON *req)
{
    const char *name = h->msgid == NETIP_TITLE_SET ? "ChannelTitle" : jstr(req, "Name");
    if (!name) name = "";
    int xch, xk = xc_of(name, &xch), dch, dk = xd_of(name, &dch);
    int known = !strcmp(name, "NetWork.RemoteDeviceV3") || !strcmp(name, "ChannelTitle") ||
                !strcmp(name, "Simplify.Encode") || xk >= 0 || dk >= 0;
    if (!known) {
        tell_once(h->msgid, name, "refused, read-only (107)");
        return reply_ret(c, h, name, 107);
    }
    if (!(c->perms & PERM_CAMERAS)) return reply_ret(c, h, name, 107);
    char why[320] = "";
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(req, name);
    oplog_actor(c->user, "netip", c->peer_s);
    int ret = dk >= 0                              ? xd_set(c, dk, dch, v, why, sizeof why)
            : xk >= 0                              ? xc_set(c, xk, xch, v, why, sizeof why)
            : !strcmp(name, "Simplify.Encode")     ? xc_encode_all(c, v, why, sizeof why)
            : !strcmp(name, "ChannelTitle")        ? titles_set(c, v, why, sizeof why)
                                                   : remote_devices_set(c, v, why, sizeof why);
    if (ret != 100) vg_log("netip server: %s: %s refused (Ret %d): %s", c->peer_s, name, ret, why);
    return reply_ret(c, h, name, ret);
}

/* ---- each channel's camera's abilities (1362, as VMS asks an NVR) -------------------------- */

#define CAPS_WAIT_MS 3000               /* a reply waits this long at most for cameras not asked yet */

/* What vigil knows of channel `ch`'s camera: the detection (det_poll) and
 * talk. One not asked yet is asked (a read queued, talk's probe) and
 * waited for while *budget_ms lasts, so that a client asking once after
 * vigild started is not told "no" for a camera that has it. */
static void chan_caps(int ch, unsigned *det, int *talk, int *budget_ms)
{
    det_info_t *i = malloc(sizeof *i);
    talk_info_t t;
    *det = 0;
    *talk = 0;
    if (!i) return;
    det_poll(ch, i);
    if (i->state == DET_IDLE) det_request_read(ch);
    int tk = talk_info(ch, &t, 1);
    while (*budget_ms > 0 && (i->state == DET_IDLE || i->state == DET_BUSY ||
                              (tk == 0 && (t.state == TALK_UNKNOWN || t.state == TALK_PROBING)))) {
        usleep(100 * 1000);
        *budget_ms -= 100;
        det_poll(ch, i);
        tk = talk_info(ch, &t, 0);
    }
    if (i->state == DET_READY) *det = i->caps.supported;
    *talk = tk == 0 && t.state == TALK_READY;
    free(i);
}

/* ChannelSystemFunction@<key>'s value for one channel: 1, 0. */
static int chan_key(const char *key, unsigned det, int talk)
{
    static const struct { const char *k; unsigned ev; } m[] = {
        { "CarShapeDetection", CH_EV_VEHICLE }, { "SupportPeaInHumanPed", CH_EV_LINE | CH_EV_INTRUSION },
        { "HumanDection", CH_EV_HUMAN }, { "HumanDetection", CH_EV_HUMAN }, { "FaceDetection", CH_EV_FACE },
        { "SupportFaceDetect", CH_EV_FACE }, { "MotionDetect", CH_EV_MOTION },
    };
    if (!strcmp(key, "SupportIPCTalk")) return talk;
    for (size_t i = 0; i < sizeof m / sizeof m[0]; ++i)
        if (!strcmp(key, m[i].k)) return (det & m[i].ev) != 0;
    return 0;                                   /* white light, music bulb, ...: none vigil knows of */
}

/* A camera's SystemFunction as vigil knows it (bypass@SystemFunction). */
static cJSON *chan_sysfn(unsigned det, int talk)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON *al = cJSON_AddObjectToObject(o, "AlarmFunction");
    if (al) {
        cJSON_AddBoolToObject(al, "MotionDetect", !!(det & CH_EV_MOTION));
        cJSON_AddBoolToObject(al, "HumanDection", !!(det & CH_EV_HUMAN));
        cJSON_AddBoolToObject(al, "PEAInHumanPed", !!(det & (CH_EV_LINE | CH_EV_INTRUSION)));
        cJSON_AddBoolToObject(al, "CarShapeDetection", !!(det & CH_EV_VEHICLE));
    }
    cJSON *oth = cJSON_AddObjectToObject(o, "OtherFunction");
    if (oth) {
        cJSON_AddBoolToObject(oth, "SupportFaceDetect", !!(det & CH_EV_FACE));
        cJSON_AddBoolToObject(oth, "SupportListCameraDayLightModes", 0);
    }
    cJSON *pre = cJSON_AddObjectToObject(o, "PreviewFunction");
    if (pre) cJSON_AddBoolToObject(pre, "Talk", talk);
    return o;
}

/* 1362: {"Name": "ChannelSystemFunction@<key>"} or "bypass@SystemFunction"
 * (a ".[N]" suffix for one channel): the Name echoed, its value an array
 * a channel each, whichever was asked (the client indexes it by channel).
 * 607 for another name. */
static int do_chan_ability(conn_t *c, const netip_hdr_t *h, const cJSON *req)
{
    const char *name = jstr(req, "Name");
    if (!name) name = "";
    char base[96];
    snprintf(base, sizeof base, "%s", name);
    char *sfx = strstr(base, ".[");
    if (sfx) *sfx = 0;
    int sysfn = !strcmp(base, "bypass@SystemFunction");
    const char *key = !strncmp(base, "ChannelSystemFunction@", 22) ? base + 22 : NULL;
    if (!sysfn && !(key && key[0])) {
        tell_once(h->msgid, name, "no such ability (607)");
        return reply_ret(c, h, name, 607);
    }
    cJSON *a = cJSON_CreateArray();
    int budget = CAPS_WAIT_MS;
    for (int ch = 0; a && ch < channels_count(); ++ch) {
        unsigned det;
        int talk;
        chan_caps(ch, &det, &talk, &budget);
        cJSON_AddItemToArray(a, sysfn ? chan_sysfn(det, talk) : cJSON_CreateNumber(chan_key(key, det, talk)));
    }
    cJSON *o = answer(c, name, 100);
    if (!o || !a) {
        cJSON_Delete(o);
        cJSON_Delete(a);
        return -1;
    }
    cJSON_AddItemToObject(o, name, a);
    return reply(c, h, o);
}

/* A configuration or information by name: NULL when we have no such. */
static cJSON *named(conn_t *c, int msgid, const char *name)
{
    if (msgid == NETIP_SYSINFO) {
        if (!strcmp(name, "SystemInfo")) return system_info();
        if (!strcmp(name, "WorkState")) return work_state();
        if (!strcmp(name, "StorageInfo")) return storage_info();
        return NULL;
    }
    if (msgid == NETIP_ABILITY_GET && !strcmp(name, "TalkAudioFormat")) {
        /* What the voice may come in: G.711 at 8 kHz, as XM's devices take it. */
        cJSON *a = cJSON_CreateArray();
        const char *const fmts[] = { "G711_ALAW", "G711_ULAW" };
        for (int i = 0; a && i < 2; ++i) {
            cJSON *f = cJSON_CreateObject();
            if (!f) break;
            cJSON_AddNumberToObject(f, "BitRate", 64);
            cJSON_AddStringToObject(f, "EncodeType", fmts[i]);
            cJSON_AddNumberToObject(f, "SampleBit", 8);
            cJSON_AddNumberToObject(f, "SampleRate", 8);
            cJSON_AddItemToArray(a, f);
        }
        return a;
    }
    if (msgid == NETIP_ABILITY_GET) return !strcmp(name, "SystemFunction") ? system_function() : NULL;
    if (!strcmp(name, "ChannelTitle")) return channel_titles();
    if (!strcmp(name, "General.General")) return general();
    if (!strcmp(name, "General")) {
        cJSON *o = cJSON_CreateObject();
        if (o) {
            cJSON_AddItemToObject(o, "General", general());
            cJSON_AddItemToObject(o, "Location", location());
        }
        return o;
    }
    if (!strcmp(name, "General.Location")) return location();
    if (!strcmp(name, "NetWork.NetCommon")) return net_common(c);
    if (!strcmp(name, "Simplify.Encode")) return simplify_encode();
    int xch, xk = xc_of(name, &xch);
    if (xk >= 0) return xc_get(xk, xch);
    int dch, dk = xd_of(name, &dch);
    if (dk >= 0) return xd_get(c, dk, dch);
    if (!strcmp(name, "NetWork.ChnStatus")) return chn_status();
    if (!strcmp(name, "NetWork.RemoteDeviceV3")) return remote_devices();
    if (!strcmp(name, "SystemInfo")) return system_info();
    return NULL;
}

static int do_get(conn_t *c, const netip_hdr_t *h, const cJSON *req)
{
    const char *name = jstr(req, "Name");
    if (!name) name = "";
    if (h->msgid == NETIP_TIME_QUERY) {
        cJSON *o = answer(c, "OPTimeQuery", 100);
        char t[24];
        put_time(t, sizeof t);
        if (o) cJSON_AddStringToObject(o, "OPTimeQuery", t);
        return reply(c, h, o);
    }
    if (h->msgid == NETIP_TITLE_GET) name = "ChannelTitle";
    /* The cameras' addresses, logins and own settings are the cameras
     * permission's, as in the API (GET /api/v1/channels, .../camera). */
    int xch;
    if ((!strcmp(name, "NetWork.RemoteDeviceV3") || xc_of(name, &xch) >= 0 || xd_of(name, &xch) >= 0) &&
        !(c->perms & PERM_CAMERAS))
        return reply_ret(c, h, name, 107);
    cJSON *v = named(c, h->msgid, name);
    if (!v) {
        tell_once(h->msgid, name, "no such configuration (607)");
        return reply_ret(c, h, name, 607);
    }
    cJSON *o = answer(c, name, 100);
    if (!o) {
        cJSON_Delete(v);
        return -1;
    }
    cJSON_AddItemToObject(o, name, v);
    return reply(c, h, o);
}

/* The logged-in connection of `session` (under g_lock), or NULL. */
static conn_t *session_conn(uint32_t session)
{
    for (int i = 0; i < CONN_MAX && session; ++i)
        if (g_conn[i].used && !g_conn[i].done && g_conn[i].session == session) return &g_conn[i];
    return NULL;
}

static int do_monitor(conn_t *c, const netip_hdr_t *h, const cJSON *req)
{
    const cJSON *op = cJSON_GetObjectItemCaseSensitive(req, "OPMonitor");
    const cJSON *par = cJSON_GetObjectItemCaseSensitive(op, "Parameter");
    const char *action = jstr(op, "Action");
    int ch = jint(par, "Channel", 0), sub = netip_stream_type(jstr(par, "StreamType"));
    if (sub < 0) sub = 0;
    int claim = h->msgid == NETIP_MONITOR_CLAIM;
    if (!claim && !action) return reply_ret(c, h, "OPMonitor", 117) < 0 ? -1 : 0;
    int start = !claim && !strcasecmp(action, "Start"), stop = !claim && !strcasecmp(action, "Stop");

    pthread_mutex_lock(&g_lock);
    if (claim) {
        int ret = 100;
        if (!c->session && !c->owner) {
            /* A new connection claiming a logged-in session's media: only
             * from the address that logged in (a client opens both), the
             * id being random; a wrong one ends the connection. */
            uint32_t s = h->session;
            const char *js = jstr(req, "SessionID");
            if (js) netip_session_parse(js, &s);
            conn_t *o = session_conn(s);
            if (!o || !same_client(o, c)) ret = 105;
            else {
                c->owner = s;
                c->perms = o->perms;
                c->via_level = o->via_level;
                snprintf(c->user, sizeof c->user, "%s", o->user);
            }
        }
        if (ret == 100 && !(c->perms & PERM_LIVE)) ret = 107;
        if (ret == 100 && (ch < 0 || ch >= channels_count())) ret = 103;
        if (ret == 100 && c->mon != MON_NONE) ret = 103;        /* one stream per connection */
        if (ret == 100) {
            c->mon = MON_CLAIMED;
            c->mon_ch = ch;
            c->mon_sub = sub;
            c->mon_self = c->session != 0;
            /* Its start came first (on the logged-in connection). */
            conn_t *o = c->owner ? session_conn(c->owner) : NULL;
            if (o && o->pend && o->pend_ch == ch && o->pend_sub == sub) {
                o->pend = 0;
                c->mon = MON_START;
            }
        }
        pthread_mutex_unlock(&g_lock);
        if (ret != 100)
            vg_log("netip server: %s: claim of CAM%d %s refused (Ret %d)", c->peer_s, ch + 1, sub ? "sub" : "main", ret);
        if (reply_ret(c, h, "OPMonitor", ret) < 0) return -1;
        return ret == 100 || c->session ? 0 : -1;
    }
    if (!c->session && c->owner) {
        /* A start on the media connection itself: no answer among the media. */
        if (start && c->mon == MON_CLAIMED) c->mon = MON_START;
        if (stop) atomic_store(&c->kill, 1);
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    if (c->mon_self && c->mon != MON_NONE && (start || stop)) {
        /* python-dvr, vigil: the media on this connection, read at once. */
        if (start && c->mon == MON_CLAIMED) c->mon = MON_START;
        int stopping = stop;
        pthread_mutex_unlock(&g_lock);
        if (stopping) {
            mon_stop(c);
            return reply_ret(c, h, "OPMonitor", 100);
        }
        return 0;
    }
    int ret = 100;
    conn_t *m = NULL;
    for (int i = 0; i < CONN_MAX && !m; ++i) {
        conn_t *x = &g_conn[i];
        if (x->used && !x->done && x->owner == c->session && x->mon != MON_NONE && x->mon_ch == ch &&
            x->mon_sub == sub)
            m = x;
    }
    if (!(c->perms & PERM_LIVE)) ret = 107;
    else if (start && m && m->mon == MON_CLAIMED) {
        m->mon = MON_START;
        wake_up(m);
    } else if (start && !m) {
        c->pend = 1;                        /* its claim is still to come */
        c->pend_ch = ch;
        c->pend_sub = sub;
    } else if (stop && m) {
        atomic_store(&m->kill, 1);
        wake_up(m);
    }
    pthread_mutex_unlock(&g_lock);
    /* tell_once takes g_lock itself. */
    if (ret == 100 && !start && !stop) tell_once(h->msgid, action, "OPMonitor action not served (OK)");
    return reply_ret(c, h, "OPMonitor", ret);
}

/* ---- PTZ (1400, OPPTZControl) ------------------------------------------------------------ */

/* XM's clients start a move with the command and Preset 65535 (or 0) and
 * stop it with the same command and Preset -1; Step 1..8 is its speed
 * (ptz_netip.c, the other side of the same commands). Presets and tours
 * by number. */
static int ptz_op(int ch, const char *cmd, int preset, int step, int tour)
{
    static const struct { const char *name; double pan, tilt; } dirs[] = {
        { "DirectionUp", 0, 1 }, { "DirectionDown", 0, -1 }, { "DirectionLeft", -1, 0 },
        { "DirectionRight", 1, 0 }, { "DirectionLeftUp", -1, 1 }, { "DirectionLeftDown", -1, -1 },
        { "DirectionRightUp", 1, 1 }, { "DirectionRightDown", 1, -1 },
    };
    double v = (step < 1 ? 5 : step > 8 ? 8 : step) / 8.0;
    int stop = preset == -1;
    char tok[16];
    snprintf(tok, sizeof tok, "%d", preset);
    for (size_t i = 0; i < sizeof dirs / sizeof dirs[0]; ++i)
        if (!strcmp(cmd, dirs[i].name))
            return stop ? ptz_stop(ch) : ptz_move(ch, dirs[i].pan * v, dirs[i].tilt * v, 0, PTZ_HOLD);
    if (!strcmp(cmd, "ZoomTile") || !strcmp(cmd, "ZoomWide"))
        return stop ? ptz_stop(ch) : ptz_move(ch, 0, 0, cmd[4] == 'T' ? v : -v, PTZ_HOLD);
    if (!strcmp(cmd, "FocusFar") || !strcmp(cmd, "FocusNear"))
        return stop ? ptz_stop(ch) : ptz_focus(ch, cmd[5] == 'F' ? v : -v, PTZ_HOLD);
    if (!strcmp(cmd, "IrisLarge") || !strcmp(cmd, "IrisSmall"))
        return stop ? ptz_stop(ch) : ptz_iris(ch, cmd[4] == 'L' ? v : -v, PTZ_HOLD);
    if (preset >= 0 && preset < 65535) {
        if (!strcmp(cmd, "GotoPreset")) return ptz_preset_goto(ch, tok);
        if (!strcmp(cmd, "SetPreset")) return ptz_preset_set(ch, tok, NULL);
        if (!strcmp(cmd, "ClearPreset")) return ptz_preset_remove(ch, tok);
    }
    if (!strcmp(cmd, "StartTour") || !strcmp(cmd, "StopTour"))
        return ptz_tour(ch, tour > 0 ? tour : 1, cmd[2] == 'a');
    return PTZ_ENOTSUP;
}

static int do_ptz(conn_t *c, const netip_hdr_t *h, const cJSON *req)
{
    const cJSON *op = cJSON_GetObjectItemCaseSensitive(req, "OPPTZControl");
    const cJSON *par = cJSON_GetObjectItemCaseSensitive(op, "Parameter");
    const char *cmd = jstr(op, "Command");
    int ch = jint(par, "Channel", 0);
    if (!(c->perms & PERM_PTZ) || (c->via && c->via_level != RIGHT_FULL)) return reply_ret(c, h, "OPPTZControl", 107);
    if (!cmd || ch < 0 || ch >= channels_count()) return reply_ret(c, h, "OPPTZControl", 103);
    int rc = ptz_op(ch, cmd, jint(par, "Preset", 65535), jint(par, "Step", 5), jint(par, "Tour", 0));
    if (rc == PTZ_ENOTSUP) tell_once(h->msgid, cmd, "PTZ command not served (102)");
    return reply_ret(c, h, "OPPTZControl", rc == PTZ_OK ? 100 : rc == PTZ_ENOTSUP || rc == PTZ_ENOPTZ ? 102 : 103);
}

/* ---- system management (1450): the clock, a reboot ----------------------------------- */

static int do_sysmgr(conn_t *c, const netip_hdr_t *h, const cJSON *req)
{
    const char *name = jstr(req, "Name");
    if (!name) name = "";
    if (!(c->perms & PERM_SYSTEM)) return reply_ret(c, h, name, 107);
    char err[200] = "";
    if (!strcmp(name, "OPTimeSetting")) {
        /* The client's local time, "YYYY-MM-DD HH:MM:SS", as XM's. */
        const char *t = jstr(req, "OPTimeSetting");
        time_t when = netip_time_parse(t);
        if (when == (time_t)-1) {
            vg_log("netip server: %s: %s: clock not set: \"%.40s\" is not a time", c->peer_s, c->user, t ? t : "");
            return reply_ret(c, h, name, 103);
        }
        int rc = mgmt_time_set(NULL, "", 1, when, err, sizeof err);
        if (rc != MGMT_OK) {
            vg_log("netip server: %s: %s: clock not set: %s", c->peer_s, c->user, err);
            return reply_ret(c, h, name, rc == MGMT_EUNMANAGED ? 102 : 101);
        }
        vg_log("netip server: %s: %s set the clock to %s", c->peer_s, c->user, t);
        return reply_ret(c, h, name, 100);
    }
    if (!strcmp(name, "OPMachine")) {
        const char *act = jstr(cJSON_GetObjectItemCaseSensitive(req, "OPMachine"), "Action");
        if (act && !strcasecmp(act, "Reboot")) {
            /* The reboot is the management's job (it ends vigild first):
             * asked for, it is answered at once. */
            int rc = mgmt_power_request(MGMT_POWER_REBOOT);
            vg_log("netip server: %s: %s asked for a reboot%s", c->peer_s, c->user, rc == MGMT_OK ? "" : ": refused");
            return reply_ret(c, h, name, rc == MGMT_OK ? 100 : rc == MGMT_EUNMANAGED ? 102 : 101);
        }
    }
    tell_once(h->msgid, name, "system management not served (102)");
    return reply_ret(c, h, name, 102);
}

/* ---- alarms (1500 subscribe, 1502 unsubscribe; pushed as 1504 AlarmInfo) ------------------ */

/* A plate read, among the CH_EV_* types queued: XM's PlateDetect, its own
 * event (not CarShapeDetect), a moment: Start then Stop. */
#define AL_PLATE (1u << 31)

/* Under g_lock. */
static void alarm_queue(int ch, unsigned type, int active, time_t t, const char *plate)
{
    for (int i = 0; i < CONN_MAX; ++i) {
        conn_t *c = &g_conn[i];
        if (!c->used || c->done || !c->guard || !c->session || !(c->perms & PERM_LIVE)) continue;
        if (c->al_n == ALARMS_Q) {                  /* a client that reads nothing: the oldest go */
            memmove(&c->al[0], &c->al[1], sizeof c->al[0] * (ALARMS_Q - 1));
            --c->al_n;
        }
        c->al[c->al_n].ch = ch;
        c->al[c->al_n].type = type;
        c->al[c->al_n].active = active;
        c->al[c->al_n].t = t;
        snprintf(c->al[c->al_n].plate, sizeof c->al[c->al_n].plate, "%s", plate ? plate : "");
        ++c->al_n;
        wake_up(c);
    }
}

static void on_cam_event(void *user, const cam_event_t *ev)
{
    (void)user;
    pthread_mutex_lock(&g_lock);
    alarm_queue(ev->channel, ev->type, ev->active, ev->time, NULL);
    pthread_mutex_unlock(&g_lock);
}

/* The plate hub's thread: a confirmed read only (a guess raises no alarm, as alarm.c's). */
static void on_plate(void *user, const plate_t *p)
{
    (void)user;
    if (p->unconfirmed || p->again || p->ch < 0 || p->ch >= channels_count()) return;
    time_t t = (time_t)(p->time_us / 1000000u);
    atomic_store(&g_plates_seen, 1);
    pthread_mutex_lock(&g_lock);
    alarm_queue(p->ch, AL_PLATE, 1, t, p->text);
    alarm_queue(p->ch, AL_PLATE, 0, t, p->text);
    pthread_mutex_unlock(&g_lock);
}

/* Send what on_cam_event queued (the connection's thread). -1: gone. */
static int alarms_send(conn_t *c)
{
    for (;;) {
        pthread_mutex_lock(&g_lock);
        if (!c->al_n) {
            pthread_mutex_unlock(&g_lock);
            return 0;
        }
        int ch = c->al[0].ch, active = c->al[0].active;
        unsigned type = c->al[0].type;
        time_t t = c->al[0].t;
        char plate[PLATE_TEXT];
        snprintf(plate, sizeof plate, "%s", c->al[0].plate);
        memmove(&c->al[0], &c->al[1], sizeof c->al[0] * (size_t)(--c->al_n));
        uint32_t sess = c->session;
        pthread_mutex_unlock(&g_lock);
        cJSON *o = cJSON_CreateObject(), *ai = cJSON_CreateObject();
        if (!o || !ai) {
            cJSON_Delete(o);
            cJSON_Delete(ai);
            return 0;
        }
        char ts[24], s[12];
        struct tm tm;
        localtime_r(&t, &tm);
        strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tm);
        hex_session(sess, s);
        cJSON_AddNumberToObject(ai, "Channel", ch);
        cJSON_AddStringToObject(ai, "Event", type == AL_PLATE ? "PlateDetect" : netip_alarm_name(type));
        /* extra keys stock clients ignore: what a VideoMotion is, a plate's text */
        const char *obj = type == AL_PLATE ? NULL : netip_alarm_object(type);
        if (obj) cJSON_AddStringToObject(ai, "ObjectType", obj);
        if (type == AL_PLATE && plate[0]) cJSON_AddStringToObject(ai, "CarPlate", plate);
        cJSON_AddStringToObject(ai, "StartTime", ts);
        cJSON_AddStringToObject(ai, "Status", active ? "Start" : "Stop");
        cJSON_AddItemToObject(o, "AlarmInfo", ai);
        cJSON_AddStringToObject(o, "Name", "AlarmInfo");
        cJSON_AddStringToObject(o, "SessionID", s);
        /* A push, not a reply: 1504 itself (reply() adds one to the id). */
        netip_hdr_t r = { .msgid = NETIP_ALARM_INFO - 1 };
        if (reply(c, &r, o) < 0) return -1;
    }
}

static int do_guard(conn_t *c, const netip_hdr_t *h)
{
    int on = h->msgid == NETIP_ALARM_SET;
    if (on && !(c->perms & PERM_LIVE)) return reply_ret(c, h, "", 107);
    pthread_mutex_lock(&g_lock);
    c->guard = on;
    if (!on) c->al_n = 0;
    pthread_mutex_unlock(&g_lock);
    return reply_ret(c, h, "", 100);
}

/* ---- a keyframe (1562, OPForceIframe) ------------------------------------------------- */

/* As XM's devices read it: the channel in header byte 12, the stream (0
 * main, 1 extra) in byte 13. The camera is asked in its own protocol
 * (key_req.h); the answer is the keyframe itself, as from a camera. */
static int do_iframe(conn_t *c, const netip_hdr_t *h)
{
    if (!(c->perms & PERM_LIVE)) return reply_ret(c, h, "OPForceIframe", 107);
    if (h->total >= channels_count()) return reply_ret(c, h, "OPForceIframe", 103);
    stream_tap_keyframe(h->total, h->cur != 0);
    return reply_ret(c, h, "OPForceIframe", 100);
}

/* ---- a snapshot (1560, OPSNAP): the JPEG as the reply's body ---------------------------- */

static int do_snap(conn_t *c, const netip_hdr_t *h, const cJSON *req)
{
    int ch = jint(cJSON_GetObjectItemCaseSensitive(req, "OPSNAP"), "Channel", 0);
    const api_snapshot_ops_t *ops = api_snapshot_ops();
    if (!(c->perms & PERM_LIVE)) return reply_ret(c, h, "OPSNAP", 107);
    if (ch < 0 || ch >= channels_count()) return reply_ret(c, h, "OPSNAP", 103);
    if (!ops || !ops->take) return reply_ret(c, h, "OPSNAP", 102);
    unsigned char *jpeg = NULL;
    size_t len = 0;
    char used[24], err[160];
    int status = 0;
    if (ops->take(ch, "auto", &jpeg, &len, used, sizeof used, &status, err, sizeof err) < 0 || !jpeg) {
        vg_log("netip server: %s: CAM%d snapshot: %s", c->peer_s, ch + 1, err);
        return reply_ret(c, h, "OPSNAP", 101);
    }
    pthread_mutex_lock(&g_lock);
    uint32_t sess = c->session;
    pthread_mutex_unlock(&g_lock);
    netip_hdr_t r = { .version = 1, .session = sess, .seq = h->seq, .msgid = (uint16_t)(h->msgid + 1) };
    int rc = send_msg(c, &r, jpeg, len, NULL, 0);
    free(jpeg);
    return rc;
}

/* ---- recordings: OPFileQuery (1440), OPPlayBack (1424 claim, 1420 control) ------------- */

static rec_pool_t *play_pool(void)
{
    rec_store_status_t st;
    rec_store_status(&st);
    return st.state == RP_READY || st.state == RP_READONLY || st.state == RP_OFFLINE ? rec_store_pool() : NULL;
}

/* ---- the cameras' event pictures as XM picture files (ai_img.h) --------------------------- */

/* XM's letter for a detection's kind: N a plate, U a person, F a face, T a
 * vehicle (car shape, XMApp's), A another. */
static char pic_letter(ai_kind_t k)
{
    return k == AI_KIND_PLATE ? 'N' : k == AI_KIND_HUMAN ? 'U' : k == AI_KIND_FACE ? 'F' : k == AI_KIND_VEHICLE ? 'T' : 'A';
}

/* The next local midnight after `t`'s day (a day is 23 or 25 hours across
 * a change of daylight saving time). */
static time_t next_midnight(time_t t)
{
    struct tm tm;
    localtime_r(&t, &tm);
    tm.tm_mday += 1;
    tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
    tm.tm_isdst = -1;
    return mktime(&tm);
}

static time_t day_start(time_t t)
{
    struct tm tm;
    localtime_r(&t, &tm);
    tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
    tm.tm_isdst = -1;
    return mktime(&tm);
}

#define PICS_DAYS_MAX 400               /* days of pictures one search reads at most */

static int pic_cmp(const void *a, const void *b)
{
    const ai_img_rec_t *x = a, *y = b;
    if (x->time_ms != y->time_ms) return x->time_ms < y->time_ms ? -1 : 1;
    return x->id < y->id ? -1 : x->id > y->id;
}

/* Whether detection `r` is one of camera `ch`'s in [from, to) with its
 * whole picture, of the letters `ev` asks and a plate holding `pmatch`. */
static int pic_wanted(const ai_img_rec_t *r, int ch, time_t from, time_t to, const char *ev, const char *pmatch)
{
    int64_t t = r->time_ms / 1000;
    if (r->cam != ch + 1 || t < from || t >= to || !(r->pics & AI_PIC_FULL)) return 0;
    char l = pic_letter(r->kind);
    if (ev && ev[0] && !strchr(ev, '*') && !strchr(ev, l)) return 0;
    return !pmatch || (r->kind == AI_KIND_PLATE && plate_match(r->plate, pmatch));
}

/* Each day the store holds in [from, to), local, in order, its detections
 * to `fn` (a day's in the order kept). Stops when fn returns nonzero, at
 * PICS_DAYS_MAX days, or when the server stops. */
static void pics_days(time_t from, time_t to, const char *root, int (*fn)(void *u, ai_img_rec_t *r, int n), void *u)
{
    ai_img_status_t st;
    ai_img_status(&st);
    int days = 0;
    for (time_t d = day_start(from); d < to && days < PICS_DAYS_MAX && !atomic_load(&g_stop); d = next_midnight(d), ++days) {
        int ymd = ai_img_day_of((int64_t)d * 1000);
        if ((st.oldest_day && ymd < st.oldest_day) || (st.newest_day && ymd > st.newest_day)) continue;
        ai_img_rec_t *r = NULL;
        int n = ai_img_day_read(root, ymd, &r);
        int stop = n > 0 && fn(u, r, n);
        free(r);
        if (stop) break;
    }
}

typedef struct {
    int ch; time_t from, to; const char *ev, *pmatch;
    ai_img_rec_t *res; int n, max;
} pq_t;

static int pq_day(void *u, ai_img_rec_t *r, int n)
{
    pq_t *q = u;
    int k = 0;
    for (int i = 0; i < n; ++i)
        if (pic_wanted(&r[i], q->ch, q->from, q->to, q->ev, q->pmatch)) r[k++] = r[i];
    if (k > 1) qsort(r, (size_t)k, sizeof *r, pic_cmp);    /* kept order is not time order: cameras report late */
    for (int i = 0; i < k && q->n < q->max; ++i) q->res[q->n++] = r[i];
    return q->n >= q->max;
}

/* Camera `ch`'s detections with a picture in [from, to), by time (then id),
 * of the letters `ev` asks ("*", none: all) and a plate holding `pmatch`
 * (NULL any): the first `max` into *out (malloc'ed), their number. */
static int pics_query(int ch, time_t from, time_t to, const char *ev, const char *pmatch, int max,
                      ai_img_rec_t **out, char *root, size_t rcap)
{
    *out = NULL;
    if (ai_img_root(root, rcap) != 0 || max <= 0) return 0;
    pq_t q = { ch, from, to, ev, pmatch, malloc(sizeof(ai_img_rec_t) * (size_t)max), 0, max };
    if (!q.res) return 0;
    pics_days(from, to, root, pq_day, &q);
    *out = q.res;
    return q.n;
}

/* A detection's picture file: 0 with its JPEG (*jpg malloc'ed), -1. */
static int pic_read(uint64_t id, int pic, uint8_t **jpg, size_t *len)
{
    char root[256];
    *jpg = NULL;
    *len = 0;
    if (ai_img_root(root, sizeof root) != 0) return -1;
    return ai_img_read_id(root, id, pic == 2 ? AI_PIC_TARGET : AI_PIC_FULL, jpg, len);
}

/* OPFileQuery Type "jpg": the cameras' event pictures as files (their
 * whole frame), into `list`, from `skip` past the first second's (a next
 * page). Their number. */
static int pics_list(cJSON *list, int ch, time_t from, time_t to, const char *ev, const char *pmatch, int skip,
                     time_t *last, int *last_n)
{
    ai_img_rec_t *r = NULL;
    char root[256];
    int n = pics_query(ch, from, to, ev, pmatch, FILES_PAGE + skip, &r, root, sizeof root), put = 0;
    for (int i = 0; i < n && put < FILES_PAGE; ++i) {
        time_t t = (time_t)(r[i].time_ms / 1000);
        if (t == from && skip > 0) {
            --skip;
            continue;
        }
        char name[128], ts[24], len[24];
        if (!netip_pic_name(name, sizeof name, ch, t, pic_letter(r[i].kind), r[i].id, 1)) continue;
        struct tm tm;
        localtime_r(&t, &tm);
        strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tm);
        snprintf(len, sizeof len, "0x%08X", (unsigned)((r[i].full_len + 1023) >> 10));
        cJSON *f = cJSON_CreateObject();
        if (!f) break;
        cJSON_AddStringToObject(f, "BeginTime", ts);
        cJSON_AddNumberToObject(f, "DiskNo", 0);
        cJSON_AddStringToObject(f, "EndTime", ts);
        cJSON_AddStringToObject(f, "FileLength", len);
        cJSON_AddStringToObject(f, "FileName", name);
        cJSON_AddNumberToObject(f, "SerialNo", 0);
        if (r[i].kind == AI_KIND_PLATE && r[i].plate[0]) {
            cJSON_AddStringToObject(f, "CarPlate", r[i].plate);
            cJSON_AddStringToObject(f, "PlateCode", r[i].plate);
        }
        cJSON_AddItemToArray(list, f);
        ++put;
        *last_n = t == *last ? *last_n + 1 : 1;
        *last = t;
    }
    free(r);
    return put;
}

/* OPFileQuery's and OPSCalendar's StreamType: 0 main, 1 sub, a number or a
 * string ("0x00000001"). */
static int stream_sel(const cJSON *q)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(q, "StreamType");
    if (cJSON_IsString(v)) return strtoul(v->valuestring, NULL, 0) ? 1 : 0;
    return cJSON_IsNumber(v) && v->valueint ? 1 : 0;
}

/* XM's file subtype letters (* A M H K V R P I S U F N G) and T, a car
 * shape (XMApp's and the XM timeline's, not in the SDK's enum: stock
 * clients do not send it): 0 when `ev` holds another (a stock XVR
 * answers OPFileQuery 119). */
static int letters_known(const char *ev)
{
    for (const char *p = ev ? ev : ""; *p; ++p)
        if (!strchr("*AMHKVRPISUFNGT", *p)) return 0;
    return 1;
}

/* Whether `ev` asks for a kind vigil records (R M A N U F I T, or all):
 * H K V P S G alone are none, answered without reading the store. */
static int letters_any(const char *ev)
{
    if (!ev || !ev[0]) return 1;
    for (const char *p = ev; *p; ++p)
        if (strchr("*RMANUFIT", *p)) return 1;
    return 0;
}

/* A recording's XM kind letter: R a continuous one, M one with motion,
 * A another event's. */
static char seg_kind(const rec_seg_t *g)
{
    return !g->event ? 'R' : (g->events & (1u << REC_EV_MOTION)) ? 'M' : 'A';
}

/* Which XM file subtype letters a recording has (XM's codes: * A M H K V
 * R P I S U F N G): R, M or A as seg_kind, and those of its events N a
 * plate, U a person, F a face, I an intrusion or a line, T a vehicle (car
 * shape: XMApp's, not in the SDK's enum). H (manual), K, V, P, S
 * (linger) and G (scene change): none here. */
static int seg_has(const rec_seg_t *g, char k)
{
    switch (k) {
    case 'N': return !!(g->events & (1u << REC_EV_PLATE));
    case 'U': return !!(g->events & (1u << REC_EV_HUMAN));
    case 'F': return !!(g->events & (1u << REC_EV_FACE));
    case 'I': return !!(g->events & ((1u << REC_EV_INTRUSION) | (1u << REC_EV_LINE)));
    case 'T': return !!(g->events & (1u << REC_EV_VEHICLE));
    case 'R': case 'M': case 'A': return seg_kind(g) == k;
    default: return 0;
    }
}

/* The letters a query asks for ("*", none: all); the first of them the
 * recording has (its name's letter), or 0 when it has none. */
static char seg_wanted(const char *ev, const rec_seg_t *g)
{
    if (!ev || !ev[0] || strchr(ev, '*')) return seg_kind(g);
    for (const char *p = ev; *p; ++p)
        if (seg_has(g, *p)) return *p;
    return 0;
}

/* Recording `g`'s first plate (camera `cam`, 1-based) whose text holds
 * `match` (NULL: any), into `out`: 1, or 0 none. */
static int seg_plate(rec_pool_t *pool, int cam, const rec_seg_t *g, const char *match, char *out, size_t cap)
{
    if (!(g->events & (1u << REC_EV_PLATE))) return 0;
    rec_plate_q_t *q = NULL;
    int n = rec_q_plates(pool, cam, g->from_us, g->to_us, match, 0, 1, &q);
    if (n > 0) snprintf(out, cap, "%s", q[0].pl.text);
    free(q);
    return n > 0;
}

static int do_filequery(conn_t *c, const netip_hdr_t *h, const cJSON *req)
{
    const cJSON *q = cJSON_GetObjectItemCaseSensitive(req, "OPFileQuery");
    if (!(c->perms & PERM_PLAYBACK)) return reply_ret(c, h, "OPFileQuery", 107);
    int ch = jint(q, "Channel", 0);
    time_t from = netip_time_parse(jstr(q, "BeginTime")), to = netip_time_parse(jstr(q, "EndTime"));
    const char *type = jstr(q, "Type"), *ev = jstr(q, "Event");
    /* vigil's: a plate's text (plate_match: look-alikes, case, spaces) */
    const char *pmatch = jstr(q, "Plate");
    if (pmatch && !pmatch[0]) pmatch = NULL;
    int sub = stream_sel(q);
    if (ch < 0 || ch >= channels_count() || from < 0 || to <= from) return reply_ret(c, h, "OPFileQuery", 103);
    if (!letters_known(ev)) return reply_ret(c, h, "OPFileQuery", 119);
    /* The search a next page continues: the same channel, stream, start,
     * end, kinds, plate and file type. */
    /* (not its start: a next page starts where the last one ended, c->fq_from) */
    char key[sizeof c->fq_key];
    snprintf(key, sizeof key, "%d|%d|%lld|%s|%s|%s", ch, sub, (long long)to, ev ? ev : "", pmatch ? pmatch : "",
             type ? type : "");
    cJSON *o = answer(c, "OPFileQuery", 100), *list = cJSON_CreateArray();
    if (!o || !list) {
        cJSON_Delete(o);
        cJSON_Delete(list);
        return -1;
    }
    /* Pictures ("jpg"): the cameras' event pictures, not the recordings. */
    int jpg = type && !strcasecmp(type, "jpg");
    rec_pool_t *pool = jpg ? NULL : play_pool();
    int put = 0;
    /* The next page of the last full one: what it ended with is skipped. */
    int same = c->fq_valid && !strcmp(c->fq_key, key);
    int skip = same && c->fq_from == from ? c->fq_skip : 0;
    time_t last = 0;
    int last_n = 0;
    if (jpg) put = pics_list(list, ch, from, to, ev, pmatch, skip, &last, &last_n);
    /* The range a window at a time, until a page is full: a search over
     * months of recordings reads no more of the store than a page needs.
     * A recording across a window's start was in the window before. Only
     * where something was recorded (the spans, from the chunk table): a
     * range of years with nothing in it is no work, and a page reaches the
     * matching recordings however far into the range they are (XM's
     * clients ask on only after a full page). None once the server or the
     * connection stops. */
    rec_span_t *spv = NULL;
    int nsp = pool ? rec_q_spans(pool, ch + 1, sub, (uint64_t)from * 1000000u, (uint64_t)to * 1000000u, &spv) : 0;
    int si = 0;
    for (time_t w0 = from; pool && w0 < to && put < FILES_PAGE;) {
        while (si < nsp && spv[si].to_us <= (uint64_t)w0 * 1000000u) ++si;
        if (si >= nsp || atomic_load(&g_stop) || atomic_load(&c->kill)) break;
        if (spv[si].from_us > (uint64_t)w0 * 1000000u) w0 = (time_t)(spv[si].from_us / 1000000u);
        time_t w1 = to - w0 > FQ_WINDOW_S ? w0 + FQ_WINDOW_S : to;
        rec_seg_t *sg = NULL;
        int n = rec_q_segments(pool, ch + 1, sub, (uint64_t)w0 * 1000000u, (uint64_t)w1 * 1000000u, &sg);
        for (int i = 0; i < n && put < FILES_PAGE; ++i) {
            if (w0 != from && sg[i].from_us < (uint64_t)w0 * 1000000u) continue;
            time_t a = (time_t)(sg[i].from_us / 1000000u), b = (time_t)((sg[i].to_us + 999999u) / 1000000u);
            /* A recording that began before the range: the first (the one the
             * range starts in) only; on a next page, those were sent. */
            if (a < from && (i > 0 || skip)) continue;
            char kind = seg_wanted(ev, &sg[i]);
            if (!kind) continue;
            /* N's plate text (CarPlate, PlateCode: keys stock clients ignore);
             * a Plate asked for, only the recordings with it */
            char ptext[PLATE_TEXT] = "";
            int has_plate = (kind == 'N' || pmatch) && seg_plate(pool, ch + 1, &sg[i], pmatch, ptext, sizeof ptext);
            if (pmatch && !has_plate) continue;
            /* the files of that second the page before sent: those that pass, counted */
            if (a == from && skip > 0) {
                --skip;
                continue;
            }
            char name[96], ta[24], tb[24], len[24];
            if (!netip_file_name(name, sizeof name, ch, sub, a, b, kind)) continue;
            struct tm tm;
            localtime_r(&a, &tm);
            strftime(ta, sizeof ta, "%Y-%m-%d %H:%M:%S", &tm);
            localtime_r(&b, &tm);
            strftime(tb, sizeof tb, "%Y-%m-%d %H:%M:%S", &tm);
            snprintf(len, sizeof len, "0x%08llX", (unsigned long long)(sg[i].bytes >> 10));
            cJSON *f = cJSON_CreateObject();
            if (!f) break;
            cJSON_AddStringToObject(f, "BeginTime", ta);
            cJSON_AddNumberToObject(f, "DiskNo", 0);
            cJSON_AddStringToObject(f, "EndTime", tb);
            cJSON_AddStringToObject(f, "FileLength", len);
            cJSON_AddStringToObject(f, "FileName", name);
            cJSON_AddNumberToObject(f, "SerialNo", 0);
            if (has_plate) {
                cJSON_AddStringToObject(f, "CarPlate", ptext);
                cJSON_AddStringToObject(f, "PlateCode", ptext);
            }
            cJSON_AddItemToArray(list, f);
            ++put;
            last_n = a == last ? last_n + 1 : 1;
            last = a;
        }
        free(sg);
        w0 = w1;
    }
    free(spv);
    /* A full page: the client will ask on from `last`. The files of that
     * second sent on this page are skipped then (and those of a page
     * before, if the second is the same). */
    int carried = same && c->fq_from == from && last == from ? c->fq_skip : 0;
    c->fq_valid = put == FILES_PAGE;
    snprintf(c->fq_key, sizeof c->fq_key, "%s", key);
    c->fq_from = last;
    c->fq_skip = last_n + carried;
    cJSON_AddItemToObject(o, "OPFileQuery", list);
    return reply(c, h, o);
}

/* ---- OPSCalendar (1446): the days of a month with recordings ----------------------------- */

/* Its Mask: bit 0 day 1 (a stock XVR: 2047, days 1 to 11). With an Event
 * other than "*" (or none, R), only the days with a recording of those
 * kinds; letters vigil has none of, 0, as a stock XVR answers them. */
static int do_calendar(conn_t *c, const netip_hdr_t *h, const cJSON *req)
{
    const cJSON *q = cJSON_GetObjectItemCaseSensitive(req, "OPSCalendar");
    if (!(c->perms & PERM_PLAYBACK)) return reply_ret(c, h, "OPSCalendar", 107);
    int ch = jint(q, "Channel", 0), year = jint(q, "Year", 0), month = jint(q, "Month", 0);
    const char *ev = jstr(q, "Event"), *ft = jstr(q, "FileType");
    int sub = stream_sel(q);
    if (ch < 0 || ch >= channels_count() || year < 1970 || year > 2100 || month < 1 || month > 12)
        return reply_ret(c, h, "OPSCalendar", 103);
    uint32_t mask = 0;
    /* kinds vigil never records (H K V P S G), or letters not XM's (T, as a
     * stock XVR answers it): an empty Mask, the store not read */
    rec_pool_t *pool = (ft && !strcasecmp(ft, "jpg")) || !letters_any(ev) || !letters_known(ev) ? NULL : play_pool();
    if (pool && rec_q_days(pool, ch + 1, sub, year, month, &mask) != 0) mask = 0;
    if (mask && ev && ev[0] && !strchr(ev, '*')) {
        /* only the days with a recording of the kinds asked (a day at a time) */
        uint32_t any = mask;
        mask = 0;
        for (int d = 1; d <= 31 && !atomic_load(&g_stop) && !atomic_load(&c->kill); ++d) {
            if (!(any & (1u << (d - 1)))) continue;
            struct tm tm = { .tm_year = year - 1900, .tm_mon = month - 1, .tm_mday = d, .tm_isdst = -1 };
            time_t a = mktime(&tm);
            tm = (struct tm){ .tm_year = year - 1900, .tm_mon = month - 1, .tm_mday = d + 1, .tm_isdst = -1 };
            time_t b = mktime(&tm);
            rec_seg_t *sg = NULL;
            int n = rec_q_segments(pool, ch + 1, sub, (uint64_t)a * 1000000u, (uint64_t)b * 1000000u, &sg);
            for (int i = 0; i < n; ++i)
                if (seg_wanted(ev, &sg[i])) {
                    mask |= 1u << (d - 1);
                    break;
                }
            free(sg);
        }
    }
    cJSON *o = answer(c, "OPSCalendar", 100);
    if (!o) return -1;
    cJSON *cal = cJSON_AddObjectToObject(o, "OPSCalendar");
    if (cal) cJSON_AddNumberToObject(cal, "Mask", mask);
    return reply(c, h, o);
}

/* ---- thumbnails (2038, OPBreviaryPic): a range's pictures ---------------------------------- */

/* {Channel, NumJpg, Type (F faces, N plates, U people, * all), StartTime,
 * EndTime}: the first 2039 says JpgNum, then a 2039 a picture, each the
 * JPEG in a 0x1FE media frame whose header has its time (VMS's face
 * playback reads them so). NumJpg spread over what the range has: the
 * cameras' event pictures, and for * the recording's own pictures where
 * a slice has none (XM's apps' playback strip; stock firmware answers
 * 2038 with 2039s only). */
#define BREVIARY_MAX 64

typedef struct {
    int ch; time_t from, to; const char *ev;
    int want;
    ai_img_rec_t pick[BREVIARY_MAX];
    int has[BREVIARY_MAX];
} bq_t;

/* A thumbnail a slice of the range (want slices): the first picture in each. */
static int bq_day(void *u, ai_img_rec_t *r, int n)
{
    bq_t *q = u;
    for (int i = 0; i < n; ++i) {
        if (!pic_wanted(&r[i], q->ch, q->from, q->to, q->ev, NULL)) continue;
        int b = (int)(((int64_t)(r[i].time_ms / 1000) - q->from) * q->want / (q->to - q->from));
        if (b < 0 || b >= q->want) continue;
        if (!q->has[b] || pic_cmp(&r[i], &q->pick[b]) < 0) {
            q->pick[b] = r[i];
            q->has[b] = 1;
        }
    }
    return 0;
}

/* A JPEG's size from its frame header (SOF0..SOF2); 0, -1 none. */
static int jpeg_dims(const uint8_t *j, size_t n, unsigned *w, unsigned *h)
{
    for (size_t i = 2; i + 9 < n;) {
        if (j[i] != 0xFF) return -1;
        uint8_t m = j[i + 1];
        size_t l = (size_t)j[i + 2] << 8 | j[i + 3];
        if (m >= 0xC0 && m <= 0xC2) {
            *h = (unsigned)j[i + 5] << 8 | j[i + 6];
            *w = (unsigned)j[i + 7] << 8 | j[i + 8];
            return 0;
        }
        i += 2 + l;
    }
    return -1;
}

/* The first recorded moment of camera `ch` in [a, b), either stream; -1 none. */
static time_t recorded_in(rec_pool_t *pool, int ch, time_t a, time_t b)
{
    time_t t = -1;
    for (int sub = 0; sub < 2 && pool; ++sub) {
        rec_seg_t *sg = NULL;
        int n = rec_q_segments(pool, ch + 1, sub, (uint64_t)a * 1000000u, (uint64_t)b * 1000000u, &sg);
        for (int i = 0; i < n; ++i) {
            time_t f = (time_t)(sg[i].from_us / 1000000u);
            if (f < a) f = a;
            if (f < b && (t < 0 || f < t)) t = f;
        }
        free(sg);
    }
    return t;
}

typedef struct {
    time_t t;
    uint64_t id;                /* an event picture's; 0: the recording's (either read before JpgNum is said) */
    unsigned w, h;
    uint8_t *jpg;
    size_t len;
} brev_t;

static int do_breviary(conn_t *c, const netip_hdr_t *h, const cJSON *req)
{
    const cJSON *q = cJSON_GetObjectItemCaseSensitive(req, "OPBreviaryPic");
    if (!(c->perms & PERM_PLAYBACK)) return reply_ret(c, h, "OPBreviaryPic", 107);
    int ch = jint(q, "Channel", 0), want = jint(q, "NumJpg", 0);
    const char *type = jstr(q, "Type");
    time_t from = netip_time_parse(jstr(q, "StartTime")), to = netip_time_parse(jstr(q, "EndTime"));
    if (ch < 0 || ch >= channels_count() || from < 0 || to <= from) return reply_ret(c, h, "OPBreviaryPic", 103);
    if (want <= 0 || want > BREVIARY_MAX) want = want <= 0 ? 24 : BREVIARY_MAX;
    int any = !type || !type[0] || !strcmp(type, "*");
    bq_t *bq = calloc(1, sizeof *bq);
    brev_t *sel = calloc((size_t)want, sizeof *sel);
    char root[256];
    if (!bq || !sel) {
        free(bq);
        free(sel);
        return -1;
    }
    *bq = (bq_t){ .ch = ch, .from = from, .to = to, .ev = any ? NULL : type, .want = want };
    int have_root = ai_img_root(root, sizeof root) == 0;
    if (have_root) pics_days(from, to, root, bq_day, bq);
    /* Each slice: its first event picture that can still be read; for
     * all types (XM's playback strip: a clip's pictures), else the
     * recording's picture at the slice's first recorded moment, as stock
     * recorders give. Made before JpgNum is said: none announced and then
     * missing. */
    rec_pool_t *pool = any ? play_pool() : NULL;
    int take = 0;
    for (int b = 0; b < want; ++b) {
        uint8_t *pj;
        size_t pl;
        if (bq->has[b] && have_root && ai_img_read(root, &bq->pick[b], AI_PIC_FULL, &pj, &pl) == 0) {
            const ai_img_rec_t *x = &bq->pick[b];
            sel[take++] = (brev_t){ .t = (time_t)(x->time_ms / 1000), .id = x->id, .w = (unsigned)x->full_w,
                                    .h = (unsigned)x->full_h, .jpg = pj, .len = pl };
            continue;
        }
        if (!pool) continue;
        time_t a = from + (time_t)((int64_t)(to - from) * b / want), e = from + (time_t)((int64_t)(to - from) * (b + 1) / want);
        time_t t = recorded_in(pool, ch, a, e > a ? e : a + 1);
        brev_t *x = &sel[take];
        if (t < 0 || api_rec_picture(ch + 1, t, &x->jpg, &x->len) != 0) {
            free(x->jpg);
            *x = (brev_t){ 0 };
            continue;
        }
        if (jpeg_dims(x->jpg, x->len, &x->w, &x->h) != 0) x->w = x->h = 0;
        x->t = t;
        ++take;
    }
    free(bq);
    cJSON *o = answer(c, "OPBreviaryPic", 100);
    int rc = o ? 0 : -1;
    if (o) cJSON_AddNumberToObject(o, "JpgNum", take);
    if (o && reply(c, h, o) < 0) rc = -1;
    pthread_mutex_lock(&g_lock);
    uint32_t sess = c->session;
    pthread_mutex_unlock(&g_lock);
    for (int k = 0; k < take && rc == 0; ++k) {
        brev_t *x = &sel[k];

        struct tm tm;
        localtime_r(&x->t, &tm);
        uint8_t fh[16];
        netip_pic_head(fh, x->w, x->h, &tm, (uint32_t)x->len);
        netip_hdr_t mh = { .version = 1, .session = sess, .seq = h->seq, .msgid = 2039 };
        rc = send_msg(c, &mh, fh, sizeof fh, x->jpg, x->len);
    }
    for (int k = 0; k < take; ++k) free(sel[k].jpg);
    free(sel);
    return rc;
}

/* ---- by-time search (1444): a day's recordings minute by minute ---------------------------- */

/* XM's SDK_SearchByTimeResult, raw (the client copies 1445's body into it;
 * VMS's NetSdk, not JSON): a u32 count, then per channel a u32 iChannel
 * and 720 bytes, 1440 minutes at 4 bits: 0 nothing, 1 regular, 2 alarm,
 * 3 motion (4 card, 5 manual: none here). The minute's nibble: the low
 * one first (the earlier minute in bits 0-3), not confirmed on a stock
 * device. Request: LowChannel / HighChannel bit masks (channels 1-32,
 * 33-64), BeginTime (its day), Type, Event (as OPFileQuery's), the
 * streams LowStreamType / HighStreamType (hex, a bit a channel: sub). */
#define BYTIME_MAP   720
#define BYTIME_MAX   64                 /* 46340 bytes at most: 4 + 64 x 724 */

/* A 32-bit mask a JSON number (to 4294967295) or a string ("0xFFFFFFFF")
 * says; 0 none. */
static uint32_t mask32(const cJSON *o, const char *k)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (cJSON_IsNumber(v)) return v->valuedouble >= 0 && v->valuedouble <= 4294967295.0 ? (uint32_t)(uint64_t)v->valuedouble : 0;
    if (cJSON_IsString(v)) {
        char *end;
        unsigned long long x = strtoull(v->valuestring, &end, 0);
        return end != v->valuestring && x <= 0xFFFFFFFFull ? (uint32_t)x : 0;
    }
    return 0;
}

static int do_bytime(conn_t *c, const netip_hdr_t *h, const cJSON *req)
{
    const char *nm = jstr(req, "Name");
    const cJSON *q = cJSON_GetObjectItemCaseSensitive(req, nm ? nm : "OPFileQuery");
    if (!cJSON_IsObject(q)) q = req;
    if (!(c->perms & PERM_PLAYBACK)) return reply_ret(c, h, nm ? nm : "", 107);
    uint64_t chans = mask32(q, "LowChannel") | (uint64_t)mask32(q, "HighChannel") << 32;
    uint64_t subs = mask32(q, "LowStreamType") | (uint64_t)mask32(q, "HighStreamType") << 32;
    time_t t = netip_time_parse(jstr(q, "BeginTime"));
    const char *ev = jstr(q, "Event"), *type = jstr(q, "Type");
    if (t < 0 || !letters_known(ev)) return reply_ret(c, h, nm ? nm : "", t < 0 ? 103 : 119);
    /* the local day: to the next local midnight (23 or 25 hours across a
     * change of daylight saving time), each minute its wall-clock slot */
    time_t day = day_start(t), day_end = next_midnight(day);
    rec_pool_t *pool = (type && !strcasecmp(type, "jpg")) || !letters_any(ev) ? NULL : play_pool();
    size_t cap = 4 + (size_t)BYTIME_MAX * (4 + BYTIME_MAP);
    uint8_t *body = calloc(1, cap);
    if (!body) return -1;
    uint32_t n = 0;
    for (int ch = 0; ch < channels_count() && ch < BYTIME_MAX; ++ch) {
        if (!(chans & (1ull << ch))) continue;
        uint8_t *e = body + 4 + (size_t)n * (4 + BYTIME_MAP);
        e[0] = (uint8_t)ch;                    /* iChannel, little-endian */
        uint8_t *map = e + 4;
        rec_seg_t *sg = NULL;
        int ns = pool ? rec_q_segments(pool, ch + 1, (subs >> ch) & 1, (uint64_t)day * 1000000u,
                                       (uint64_t)day_end * 1000000u, &sg) : 0;
        for (int i = 0; i < ns; ++i) {
            char k = seg_wanted(ev, &sg[i]);
            if (!k) continue;
            int code = k == 'R' ? 1 : k == 'M' ? 3 : 2;      /* plates, people ...: alarm recordings */
            time_t a = (time_t)(sg[i].from_us / 1000000u), b = (time_t)((sg[i].to_us + 999999u) / 1000000u);
            if (a < day) a = day;
            if (b > day_end) b = day_end;
            for (time_t ts = a - (a - day) % 60; ts < b; ts += 60) {
                struct tm lt;
                localtime_r(&ts, &lt);
                int m = lt.tm_hour * 60 + lt.tm_min;   /* a repeated hour's minutes share their slots */
                if (m < 0 || m >= 1440) continue;
                int sh = (m & 1) * 4, cur = (map[m / 2] >> sh) & 15;
                /* an alarm over motion over regular, as XM's types rank */
                int rank = code == 2 ? 3 : code == 3 ? 2 : 1, crank = cur == 2 ? 3 : cur == 3 ? 2 : cur == 1 ? 1 : 0;
                if (rank > crank) map[m / 2] = (uint8_t)((map[m / 2] & ~(15 << sh)) | code << sh);
            }
        }
        free(sg);
        ++n;
    }
    body[0] = (uint8_t)n;
    size_t len = 4 + (size_t)n * (4 + BYTIME_MAP);
    pthread_mutex_lock(&g_lock);
    uint32_t sess = c->session;
    pthread_mutex_unlock(&g_lock);
    netip_hdr_t r = { .version = 1, .session = sess, .seq = h->seq, .msgid = (uint16_t)(h->msgid + 1) };
    int rc = send_msg(c, &r, body, len, NULL, 0);
    free(body);
    return rc;
}

/* What an OPPlayBack names: the camera, stream and range. 0, -1. */
/* *named: the request names its channel and stream (Channel, or a
 * recording's FileName), not only a time. Played by time (PlayMode
 * ByTime) the Channel counts and the FileName does not: XMEye sends the
 * same made-up one, of camera 001, whichever camera it plays. */
static int play_target(const cJSON *op, int *ch, int *sub, time_t *from, time_t *to, int *named)
{
    const cJSON *par = cJSON_GetObjectItemCaseSensitive(op, "Parameter");
    const char *fn = jstr(par, "FileName"), *mode = jstr(par, "PlayMode");
    time_t a = netip_time_parse(jstr(op, "StartTime")), b = netip_time_parse(jstr(op, "EndTime"));
    char kind;
    time_t fa;
    *ch = jint(par, "Channel", -1);
    *sub = jint(par, "StreamType", 0) ? 1 : 0;
    *named = *ch >= 0;
    int by_time = *named && mode && !strcasecmp(mode, "ByTime");
    if (fn && !by_time && netip_file_parse(fn, ch, sub, &fa, &kind) == 0) {
        *named = 1;
        if (a < 0) a = fa;
    }
    if (*ch < 0) *ch = 0;
    if (a < 0 || b <= a) return -1;
    *from = a;
    *to = b;
    return 0;
}

static void play_close(conn_t *c)
{
    nplay_close(c->play);
    c->play = NULL;
    free(c->pb_pic);
    c->pb_pic = NULL;
    pthread_mutex_lock(&g_lock);
    if (c->pb == PB_START) {
        /* a seek's Start came while this one was ending: it stands, with
         * its target and controls, for the next turn to open */
        pthread_mutex_unlock(&g_lock);
        return;
    }
    c->pb_pic_id = 0;
    /* A media connection stays claimed for its session's next Start: XM's
     * SDK seeks with Stop, Stop, Start on the logged-in connection and
     * no new claim, the old media connection waiting (stock recorders
     * play on it). One that also logged in claims again (python-dvr). */
    int keep = c->pb != PB_NONE && c->owner && !c->session;
    c->pb = keep ? PB_CLAIMED : PB_NONE;
    c->pb_kept = keep;
    c->pb_speed = c->pb_pause = c->pb_stop = c->pb_smart = 0;
    pthread_mutex_unlock(&g_lock);
}

/* Smart playback's IntelligentPlayBackEvent: XM's names joined with '|'
 * ("MOTION|TRIPWIRE"), as REC_EV_* bits. IPC: any camera event;
 * ALLALARM: all; HUMAN, FACE, VEHICLE, PLATE, ANIMAL: vigil's, besides
 * XM's. COMMON, SPEED, GSENSOR, SERIAL, PIR, CARDNUMBER, ABANDUM, STOLEN,
 * CHANGE: nothing vigil records. */
static unsigned smart_mask(const char *names)
{
    static const struct { const char *n; unsigned m; } k[] = {
        { "MOTION", 1u << REC_EV_MOTION }, { "LOCALALARM", 1u << REC_EV_ALARM_IN }, { "NETALARM", 1u << REC_EV_OTHER },
        { "LOSS", 1u << REC_EV_VIDEO_LOSS }, { "BLIND", 1u << REC_EV_TAMPER }, { "PERIMETER", 1u << REC_EV_INTRUSION },
        { "TRIPWIRE", 1u << REC_EV_LINE }, { "HUMAN", 1u << REC_EV_HUMAN }, { "FACE", 1u << REC_EV_FACE },
        { "VEHICLE", 1u << REC_EV_VEHICLE }, { "PLATE", 1u << REC_EV_PLATE }, { "ANIMAL", 1u << REC_EV_ANIMAL },
        { "IPC", (1u << REC_EV_MOTION) | (1u << REC_EV_HUMAN) | (1u << REC_EV_FACE) | (1u << REC_EV_VEHICLE) |
                 (1u << REC_EV_LINE) | (1u << REC_EV_INTRUSION) | (1u << REC_EV_OTHER) | (1u << REC_EV_PLATE) |
                 (1u << REC_EV_ANIMAL) | (1u << REC_EV_VIDEO_LOSS) | (1u << REC_EV_TAMPER) | (1u << REC_EV_ALARM_IN) },
        { "ALLALARM", ~0u },
    };
    unsigned m = 0;
    char buf[256];
    snprintf(buf, sizeof buf, "%s", names ? names : "");
    char *save = NULL;
    for (char *t = strtok_r(buf, "|, ", &save); t; t = strtok_r(NULL, "|, ", &save))
        for (size_t i = 0; i < sizeof k / sizeof k[0]; ++i)
            if (!strcasecmp(t, k[i].n)) m |= k[i].m;
    return m & ~(1u << REC_EV_DISK);
}

#define SMART_EVENTS   20000            /* events of a type one playback reads at most */
#define SMART_LOOKBACK 3600             /* s before the range: an event still going on at its start */

static int iv_cmp(const void *a, const void *b)
{
    const uint64_t *x = a, *y = b;
    return x[0] < y[0] ? -1 : x[0] > y[0];
}

/* The events of `mask` on camera `ch` over [from, to) as playback's
 * intervals (each at least a second, from two seconds before it, merged):
 * a type at a time (a busy type does not crowd out another), and those
 * begun up to SMART_LOOKBACK before the range and lasting into it. *iv
 * malloc'ed, their number. */
static int smart_intervals(int ch, time_t from, time_t to, unsigned mask, uint64_t **iv)
{
    *iv = NULL;
    rec_pool_t *pool = play_pool();
    uint64_t *v = NULL;
    size_t k = 0, cap = 0;
    for (int ty = 1; pool && ty < REC_EV_TYPES && ty < 32; ++ty) {
        if (!(mask & (1u << ty))) continue;
        rec_event_t *ev = NULL;
        int n = rec_q_events(pool, ch + 1, ty, (uint64_t)(from > SMART_LOOKBACK ? from - SMART_LOOKBACK : 0) * 1000000u,
                             (uint64_t)to * 1000000u, 0, SMART_EVENTS, &ev);
        for (int i = 0; i < n; ++i) {
            uint64_t a = ev[i].time_us > 2000000u ? ev[i].time_us - 2000000u : 0;
            uint64_t b = ev[i].time_us + (uint64_t)(ev[i].dur_ms > 1000 ? ev[i].dur_ms : 1000) * 1000u;
            if (b <= (uint64_t)from * 1000000u) continue;          /* over before the range */
            if (k == cap) {
                size_t nc = cap ? cap * 2 : 256;
                uint64_t *nv = realloc(v, sizeof *v * 2 * nc);
                if (!nv) break;
                v = nv;
                cap = nc;
            }
            v[2 * k] = a;
            v[2 * k + 1] = b;
            ++k;
        }
        free(ev);
    }
    if (!k) {
        free(v);
        return 0;
    }
    if (k > 1) qsort(v, k, sizeof *v * 2, iv_cmp);
    size_t m = 0;
    for (size_t i = 0; i < k; ++i) {
        if (m && v[2 * i] <= v[2 * m - 1]) {   /* overlapping: joined */
            if (v[2 * i + 1] > v[2 * m - 1]) v[2 * m - 1] = v[2 * i + 1];
            continue;
        }
        v[2 * m] = v[2 * i];
        v[2 * m + 1] = v[2 * i + 1];
        ++m;
    }
    *iv = v;
    return (int)m;
}

static int do_playback(conn_t *c, const netip_hdr_t *h, const cJSON *req)
{
    const cJSON *op = cJSON_GetObjectItemCaseSensitive(req, "OPPlayBack");
    const char *action = jstr(op, "Action");
    int claim = h->msgid == 1424;
    int ch = 0, sub = 0;
    time_t from = 0, to = 0;
    int named = 0;
    int target = play_target(op, &ch, &sub, &from, &to, &named);
    /* a picture file (OPFileQuery Type jpg): downloaded as a recording is */
    int pch, ppic;
    uint64_t pid = 0;
    const char *pfn = jstr(cJSON_GetObjectItemCaseSensitive(op, "Parameter"), "FileName");
    if (pfn && netip_pic_parse(pfn, &pch, &pid, &ppic) == 0) {
        target = 0;
        ch = pch;
    } else {
        pid = 0;
    }
    pthread_mutex_lock(&g_lock);
    if (claim) {
        int ret = 100;
        if (!c->session && !c->owner) {
            /* As a live view's claim: a new connection naming the session,
             * from the address that logged in. */
            uint32_t s = h->session;
            const char *js = jstr(req, "SessionID");
            if (js) netip_session_parse(js, &s);
            conn_t *o = session_conn(s);
            if (!o || !same_client(o, c)) ret = 105;
            else {
                c->owner = s;
                c->perms = o->perms;
                c->via_level = o->via_level;
                snprintf(c->user, sizeof c->user, "%s", o->user);
            }
        }
        if (ret == 100 && !(c->perms & PERM_PLAYBACK)) ret = 107;
        /* XM's SDK claims with its template's dates (2018-09-12), the real
         * range coming with the Start: the claim reserves the connection,
         * its range is only a fallback for a Start without one. */
        if (ret == 100 && (ch < 0 || ch >= channels_count())) ret = 103;
        if (ret == 100 && ((c->pb != PB_NONE && !c->pb_kept) || c->mon != MON_NONE)) ret = 103;
        if (ret == 100) {
            static unsigned seq;
            c->pb = PB_CLAIMED;
            c->pb_seq = ++seq;
            c->pb_kept = 0;
            c->pb_smart_mask = 0;
            c->pb_pic_id = pid;
            c->pb_pic_n = pid ? ppic : 0;
            c->pb_pic_sent = 0;
            c->pb_ch = ch;
            c->pb_sub = sub;
            c->pb_from = target == 0 ? from : 0;
            c->pb_to = target == 0 ? to : 0;
            c->pb_self = c->session != 0;
            conn_t *o = c->owner ? session_conn(c->owner) : NULL;
            if (o && o->pb_pend) {                     /* its start came first */
                c->pb_dl = o->pb_pend_dl;
                if (o->pb_pend_ok && !c->pb_pic_id) {
                    if (o->pb_pend_named) {
                        c->pb_ch = o->pb_pend_ch;
                        c->pb_sub = o->pb_pend_sub;
                    }
                    c->pb_from = o->pb_pend_from;
                    c->pb_to = o->pb_pend_to;
                }
                o->pb_pend = 0;
                if (!c->pb_pic_id && c->pb_to <= c->pb_from) {
                    /* neither the start nor the claim named a range: nothing to play */
                    c->pb = PB_NONE;
                    ret = 103;
                } else {
                    c->pb = PB_START;
                }
            }
        }
        pthread_mutex_unlock(&g_lock);
        if (ret != 100) vg_log("netip server: %s: playback claim refused (Ret %d)", c->peer_s, ret);
        if (reply_ret(c, h, "OPPlayBack", ret) < 0) return -1;
        return ret == 100 || c->session ? 0 : -1;
    }
    if (!action) {
        pthread_mutex_unlock(&g_lock);
        return reply_ret(c, h, "OPPlayBack", 117);
    }
    int start = !strcasecmp(action, "Start") || !strcasecmp(action, "DownloadStart");
    int dl = !strncasecmp(action, "Download", 8);
    int stop = !strcasecmp(action, "Stop") || !strcasecmp(action, "DownloadStop");
    int pause = !strcasecmp(action, "Pause"), cont = !strcasecmp(action, "Continue");
    int smart = !strcasecmp(action, "SetIntelligentType");
    const cJSON *spar = cJSON_GetObjectItemCaseSensitive(op, "Parameter");
    unsigned smask = smart ? smart_mask(jstr(spar, "IntelligentPlayBackEvent")) : 0;
    int sspeed = smart ? jint(spar, "IntelligentPlayBackSpeed", 0) : 0;
    int speed = 0;
    if (!strcasecmp(action, "Fast") || !strcasecmp(action, "Slow")) {
        int v = jint(cJSON_GetObjectItemCaseSensitive(op, "Parameter"), "Value", 2);
        v = v < 1 ? 1 : v > 8 ? 8 : v;
        speed = action[0] == 'F' || action[0] == 'f' ? v : v == 1 ? 1 : -v;
    }
    /* The connection carrying it: this one (python-dvr) or the one that
     * claimed for this session (XM's clients). */
    conn_t *m = NULL;
    if (c->pb != PB_NONE && c->pb_self) m = c;
    for (int i = 0; i < CONN_MAX && m != c; ++i) {   /* the newest claim: a kept one may be older */
        conn_t *x = &g_conn[i];
        if (x->used && !x->done && x->owner == c->session && c->session && x->pb != PB_NONE &&
            (!m || (int)(x->pb_seq - m->pb_seq) > 0))
            m = x;
    }
    if (!c->session && c->owner && c->pb != PB_NONE) m = c;   /* control on the media connection itself */
    int ret = !(c->perms & PERM_PLAYBACK) ? 107 : 100, answer_it = 1, unserved = 0;
    if (ret == 100) {
        /* Start's own target, when it names one: what stock recorders play */
        int s_ok = start && target == 0 && !pid && ch < channels_count();
        if (start && m) {
            /* claimed, or playing still (a seek's Stop not yet done, or no
             * Stop at all): the Start (re)starts it with its own target;
             * a Start naming only a time keeps the claim's camera */
            if (pid) {
                m->pb_pic_id = pid;
                m->pb_pic_n = ppic;
            } else if (s_ok && !m->pb_pic_id) {
                if (named) {
                    m->pb_ch = ch;
                    m->pb_sub = sub;
                }
                m->pb_from = from;
                m->pb_to = to;
            }
            if (!m->pb_pic_id && m->pb_to <= m->pb_from) {
                ret = 103;              /* neither the claim nor the start named a range */
            } else {
                m->pb_pic_sent = 0;
                m->pb_dl = dl;
                m->pb_stop = m->pb_speed = m->pb_pause = 0;
                m->pb = PB_START;
                wake_up(m);
                /* The data follows on this very connection: no answer among it. */
                answer_it = m != c;
            }
        } else if (start && !m) {
            c->pb_pend = 1;
            c->pb_pend_dl = dl;
            c->pb_pend_ok = s_ok;
            c->pb_pend_named = named;
            c->pb_pend_ch = ch;
            c->pb_pend_sub = sub;
            c->pb_pend_from = from;
            c->pb_pend_to = to;
        } else if (stop && m && m->pb == PB_CLAIMED) {
            /* Not started (or over): nothing to end but the claim, which a
             * media connection keeps for its session's next Start */
            if (!m->owner || m->session) m->pb = PB_NONE;
            m->pb_stop = 0;
            wake_up(m);
        } else if (stop && m) {
            m->pb_stop = 1;
            wake_up(m);
        } else if ((pause || cont) && m) {
            m->pb_pause = pause ? 1 : 2;
            wake_up(m);
        } else if (speed && m) {
            m->pb_speed = speed;
            wake_up(m);
        } else if (smart && m) {
            m->pb_smart = 1;
            m->pb_smart_mask = smask;
            m->pb_smart_speed = sspeed;
            wake_up(m);
        } else if (!start && !stop) {
            unserved = 1;
        }
    }
    pthread_mutex_unlock(&g_lock);
    /* tell_once takes g_lock itself. */
    if (unserved) tell_once(h->msgid, action, "OPPlayBack action not served (OK)");
    return answer_it ? reply_ret(c, h, "OPPlayBack", ret) : 0;
}

/* Send what is due of a started playback (the connection's thread): 1422
 * messages of at most CHUNK bytes (1426 for a download), the end as an
 * empty 1423. -1: the connection is gone; *wait_ms until more is due. */
static int play_pump(conn_t *c, int *wait_ms)
{
    *wait_ms = 1000;
    pthread_mutex_lock(&g_lock);
    int state = c->pb, ch = c->pb_ch, sub = c->pb_sub, dl = c->pb_dl, stop = c->pb_stop;
    int speed = c->pb_speed, pause = c->pb_pause, smart = c->pb_smart, sspeed = c->pb_smart_speed;
    unsigned smask = c->pb_smart_mask;
    time_t from = c->pb_from, to = c->pb_to;
    uint32_t sess = c->owner ? c->owner : c->session;
    c->pb_speed = c->pb_pause = 0;
    /* a SetIntelligentType before Start stays until the playback is open */
    if (state == PB_START || state == PB_ON) c->pb_smart = 0;
    if (state == PB_START) c->pb = PB_ON;
    pthread_mutex_unlock(&g_lock);
    if (stop) {
        play_close(c);
        return 0;
    }
    if (state == PB_START) {               /* a Start again on a playing connection: the old one ends */
        nplay_close(c->play);
        c->play = NULL;
        free(c->pb_pic);
        c->pb_pic = NULL;
        if (smask) smart = 1;              /* smart playback goes on over a seek */
    }
    if (state == PB_START && c->pb_pic_id) {
        if (pic_read(c->pb_pic_id, c->pb_pic_n, &c->pb_pic, &c->pb_pic_len) != 0) c->pb_pic = NULL;
        vg_log("netip server: %s: picture %llx of CAM%d%s", c->peer_s, (unsigned long long)c->pb_pic_id, ch + 1,
               c->pb_pic ? "" : ": not kept any more");
    } else if (state == PB_START) {
        c->play = play_pool() ? nplay_open(ch, sub, (uint64_t)from * 1000000u, (uint64_t)to * 1000000u, !dl) : NULL;
        vg_log("netip server: %s: %s CAM%d %s from %ld to %ld%s", c->peer_s, dl ? "download of" : "playback of", ch + 1,
               sub ? "sub" : "main", (long)from, (long)to, c->play ? "" : ": nothing recorded there");
    } else if (state != PB_ON) {
        return 0;
    }
    if (c->play && speed) nplay_speed(c->play, speed);
    if (c->play && smart) {
        uint64_t *iv;
        int n = smart_intervals(ch, from, to, smask, &iv);
        nplay_smart(c->play, smask != 0, iv, n, sspeed);
        vg_log("netip server: %s: smart playback of CAM%d: %d event stretch%s at the speed set, the rest at %dx", c->peer_s,
               ch + 1, n, n == 1 ? "" : "es", sspeed > 0 && sspeed <= 16 ? sspeed : 16);
        free(iv);
    }
    if (c->play && pause) nplay_pause(c->play, pause == 1);
    uint8_t msg[NETIP_HDR_LEN + CHUNK];
    size_t sent = 0;
    for (;;) {
        const uint8_t *f;
        size_t len;
        int r = -1;
        if (c->pb_pic_id) {                     /* a picture: its bytes, once */
            if (c->pb_pic && !c->pb_pic_sent) {
                f = c->pb_pic;
                len = c->pb_pic_len;
                c->pb_pic_sent = r = 1;
            }
        } else if (c->play) {
            r = nplay_next(c->play, &f, &len, wait_ms);
        }
        if (r < 0) {
            /* The end: an empty 1423, as python-dvr's downloader reads it. */
            netip_hdr_t eh = { .version = 1, .session = sess, .seq = c->mseq++, .total = (uint8_t)ch,
                               .cur = 1, .msgid = 1423, .len = 0 };
            netip_hdr_put(msg, &eh);
            play_close(c);
            *wait_ms = 1000;
            return send_all(c->fd, msg, NETIP_HDR_LEN);
        }
        if (r == 0) return 0;
        for (size_t off = 0; off < len;) {
            size_t n = len - off > CHUNK ? CHUNK : len - off;
            netip_hdr_t mh = { .version = 1, .session = sess, .seq = c->mseq++, .total = (uint8_t)ch,
                               .msgid = (uint16_t)(dl ? 1426 : 1422), .len = (uint32_t)n };
            netip_hdr_put(msg, &mh);
            memcpy(msg + NETIP_HDR_LEN, f + off, n);
            if (send_all(c->fd, msg, NETIP_HDR_LEN + n) < 0) return -1;
            off += n;
        }
        sent += len;
        if (sent >= PB_BURST) {
            *wait_ms = 0;
            return 0;
        }
    }
}

/* ---- talk (1434 claim, 1430 start / stop, 1432 the voice) -------------------------------- */

/* Which channel's camera a client talks to: OPTalk's Channel (or its
 * Parameter's) where it says, else the first: XM's own NVR protocol
 * names none. */
static int talk_channel(const cJSON *op)
{
    int ch = jint(op, "Channel", -1);
    if (ch < 0) ch = jint(cJSON_GetObjectItemCaseSensitive(op, "Parameter"), "Channel", 0);
    return ch < 0 ? 0 : ch;
}

static void talk_end(conn_t *c)
{
    if (c->talk) talk_close(c->talk);
    c->talk = NULL;
    pthread_mutex_lock(&g_lock);
    c->tk = TK_NONE;
    c->tk_stop = 0;
    pthread_mutex_unlock(&g_lock);
}

/* The connection's thread: a start taken, a stop asked for. */
static void talk_step(conn_t *c)
{
    pthread_mutex_lock(&g_lock);
    int st = c->tk, stop = c->tk_stop, ch = c->tk_ch;
    if (st == TK_START) c->tk = TK_ON;
    char who[USERS_NAME_MAX + 64];
    snprintf(who, sizeof who, "%s (NETIP %s)", c->user, c->peer_s);
    pthread_mutex_unlock(&g_lock);
    if (stop) {
        talk_end(c);
        return;
    }
    if (st != TK_START) return;
    char holder[64] = "";
    int rc = talk_open(ch, who, &c->talk, holder, sizeof holder);
    if (rc != TALK_OK) {
        vg_log("netip server: %s: talk to CAM%d: %s%s%s", c->peer_s, ch + 1, talk_rc_text(rc), holder[0] ? ", " : "",
               holder);
        talk_end(c);
    } else {
        vg_log("netip server: %s: %s talks to CAM%d", c->peer_s, c->user, ch + 1);
    }
}

/* 1432: one or more XM audio frames (00 00 01 FA, codec, rate, length) of
 * G.711 at 8 kHz, decoded for the camera's talk. */
static void talk_data(conn_t *c, const uint8_t *b, size_t len)
{
    if (!c->talk) return;
    int16_t pcm[2048];
    uint8_t code, rate;
    const uint8_t *d;
    size_t n, took;
    while ((took = netip_audio_frame(b, len, &code, &rate, &d, &n)) > 0) {
        vg_acodec_t ac = netip_audio_codec(code);
        if ((ac == VG_AUDIO_PCMA || ac == VG_AUDIO_PCMU) && n <= sizeof pcm / sizeof pcm[0]) {
            for (size_t i = 0; i < n; ++i) pcm[i] = ac == VG_AUDIO_PCMA ? g711_alaw(d[i]) : g711_ulaw(d[i]);
            talk_write(c->talk, pcm, n, 8000);
        }
        b += took;
        len -= took;
    }
}

/* Its account's right, and from outside all of the way's: View looks and
 * plays, no more. */
static int may_talk(const conn_t *c) { return c->perms & PERM_TALK && (!c->via || c->via_level == RIGHT_FULL); }

static int do_talk(conn_t *c, const netip_hdr_t *h, const cJSON *req)
{
    const cJSON *op = cJSON_GetObjectItemCaseSensitive(req, "OPTalk");
    const char *action = jstr(op, "Action");
    int claim = h->msgid == 1434;
    int ch = talk_channel(op);
    pthread_mutex_lock(&g_lock);
    int ret = 100;
    if (claim) {
        if (!c->session && !c->owner) {
            uint32_t s = h->session;
            const char *js = jstr(req, "SessionID");
            if (js) netip_session_parse(js, &s);
            conn_t *o = session_conn(s);
            if (!o || !same_client(o, c)) ret = 105;
            else {
                c->owner = s;
                c->perms = o->perms;
                c->via_level = o->via_level;
                snprintf(c->user, sizeof c->user, "%s", o->user);
            }
        }
        if (ret == 100 && !may_talk(c)) ret = 107;
        if (ret == 100 && ch >= channels_count()) ret = 103;
        if (ret == 100 && c->tk != TK_NONE) ret = 503;              /* XM's "talk is already open" */
        if (ret == 100) {
            c->tk = TK_CLAIMED;
            c->tk_ch = ch;
            c->tk_self = c->session != 0;
        }
        pthread_mutex_unlock(&g_lock);
        if (reply_ret(c, h, "OPTalk", ret) < 0) return -1;
        return ret == 100 || c->session ? 0 : -1;
    }
    conn_t *m = c->tk != TK_NONE ? c : NULL;
    for (int i = 0; i < CONN_MAX && !m; ++i) {
        conn_t *x = &g_conn[i];
        if (x->used && !x->done && c->session && x->owner == c->session && x->tk != TK_NONE) m = x;
    }
    if (!may_talk(c)) ret = 107;
    else if (action && !strcasecmp(action, "Start")) {
        if (!m) ret = 504;                                          /* XM's "not open": no claim */
        else if (m->tk == TK_CLAIMED) {
            m->tk = TK_START;
            wake_up(m);
        }
    } else if (action && !strcasecmp(action, "Stop")) {
        if (m) {
            m->tk_stop = 1;
            wake_up(m);
        }
    } else {
        ret = 117;
    }
    pthread_mutex_unlock(&g_lock);
    return reply_ret(c, h, "OPTalk", ret);
}

/* ---- the device's log (1442, OPLogQuery) ----------------------------------------------- */

#define LOG_PAGE  128                   /* records an answer, as XM devices: the client asks on */
#define LOG_DEPTH 4096                  /* how far back a client can page */

/* XM's Type for a record of vigil's operations or alarm log. */
static void xm_log_type(const logrec_t *r, int alarm, char *type, size_t tcap, char *data, size_t dcap)
{
    if (alarm) {
        snprintf(type, tcap, "%s", r->active == 0 ? "AlarmEnd" : "AlarmStart");
        snprintf(data, dcap, "%s,%d%s%.80s", r->type, r->ch > 0 ? r->ch - 1 : 0, r->detail[0] ? "," : "", r->detail);
        return;
    }
    static const struct { const char *v, *xm; } map[] = {
        { "login", "LogIn" }, { "logout", "LogOut" }, { "login_failed", "LogIn" }, { "lockout", "LogIn" },
        { "config_saved", "SaveConfig" }, { "reboot", "Reboot" }, { "rebooting", "Reboot" },
        { "scheduled_reboot", "Reboot" }, { "stop", "ShutDown" }, { "start", "PowerOn" },
        { "time_zone_set", "SetTime" }, { "user_added", "AddUser" }, { "user_deleted", "DelUser" },
        { "user_changed", "ModifyUser" }, { "password_changed", "ModifyPassword" },
        { "firmware_upgrade", "Upgrade" }, { "disk_format", "StorageFormat" }, { "format", "StorageFormat" },
        { "disk_mount", "StorageAdd" }, { "disk_unmount", "StorageRemove" }, { "mode", "SaveConfig" },
    };
    const char *xm = NULL;
    for (size_t i = 0; i < sizeof map / sizeof map[0] && !xm; ++i)
        if (!strcmp(r->type, map[i].v)) xm = map[i].xm;
    snprintf(type, tcap, "%s", xm ? xm : r->type);
    snprintf(data, dcap, "%.120s", r->detail[0] ? r->detail : r->source);
}

static int do_logquery(conn_t *c, const netip_hdr_t *h, const cJSON *req)
{
    const cJSON *q = cJSON_GetObjectItemCaseSensitive(req, "OPLogQuery");
    if (!(c->perms & PERM_SYSTEM)) return reply_ret(c, h, "OPLogQuery", 107);
    const char *type = jstr(q, "Type");
    int pos = jint(q, "LogPosition", 0);
    time_t from = netip_time_parse(jstr(q, "BeginTime")), to = netip_time_parse(jstr(q, "EndTime"));
    if (pos < 0) pos = 0;
    int want_ops = 1, want_al = 1;
    const char *ops_types = NULL;
    if (type && strcasecmp(type, "LogAll") && strcasecmp(type, "All")) {
        want_al = !strcasecmp(type, "Alarm");
        want_ops = !want_al;
        if (!strcasecmp(type, "Account"))
            ops_types = "login,logout,login_failed,lockout,user_added,user_deleted,user_changed,password_changed";
        else if (!strcasecmp(type, "Config")) ops_types = "config_saved";
    }
    logfilter_t f = { .from = from > 0 ? from : 0, .to = to > 0 ? to : 0, .ch = -1, .type = ops_types };
    logfilter_t fa = { .from = f.from, .to = f.to, .ch = -1 };
    /* Both logs' newest records to pos + a page, merged by time, newest first. */
    int need = pos + LOG_PAGE;
    if (need > LOG_DEPTH) need = LOG_DEPTH;
    logrec_t *o = want_ops ? calloc((size_t)need, sizeof *o) : NULL, *a = want_al ? calloc((size_t)need, sizeof *a) : NULL;
    int no = o ? logbook_query(logs_ops(), &f, 0, need, o, NULL) : 0;
    int na = a ? logbook_query(logs_alarms(), &fa, 0, need, a, NULL) : 0;
    cJSON *ans = answer(c, "OPLogQuery", 100), *list = cJSON_CreateArray();
    for (int i = 0, io = 0, ia = 0; ans && list && i < pos + LOG_PAGE && (io < no || ia < na); ++i) {
        int from_al = io >= no || (ia < na && a[ia].time > o[io].time);
        const logrec_t *r = from_al ? &a[ia++] : &o[io++];
        if (i < pos) continue;
        char t[24], ty[32], data[160];
        struct tm tm;
        localtime_r(&r->time, &tm);
        strftime(t, sizeof t, "%Y-%m-%d %H:%M:%S", &tm);
        xm_log_type(r, from_al, ty, sizeof ty, data, sizeof data);
        cJSON *e = cJSON_CreateObject();
        if (!e) break;
        cJSON_AddStringToObject(e, "Data", data);
        cJSON_AddNumberToObject(e, "Position", i);
        cJSON_AddStringToObject(e, "Time", t);
        cJSON_AddStringToObject(e, "Type", ty);
        cJSON_AddStringToObject(e, "User", r->who[0] ? r->who : "System");
        cJSON_AddItemToArray(list, e);
    }
    free(o);
    free(a);
    if (!ans || !list) {
        cJSON_Delete(ans);
        cJSON_Delete(list);
        return -1;
    }
    cJSON_AddItemToObject(ans, "OPLogQuery", list);
    return reply(c, h, ans);
}

/* ---- users and groups (1470-1488) ------------------------------------------------------- */

/* vigil's permissions as XM's authority names (an XM device lists these
 * in AuthorityList; per-channel ones, Monitor_NN and Replay_NN, for each
 * channel). A permission is had when any of its names is listed. */
static const struct { unsigned perm; const char *name; } k_auth[] = {
    { PERM_PTZ, "PTZControl" }, { PERM_PTZ, "PtzConfig" },
    { PERM_CAMERAS, "IPCCamera" }, { PERM_CAMERAS, "ChannelTitle" }, { PERM_CAMERAS, "EncodeConfig" },
    { PERM_CAMERAS, "VideoConfig" },
    { PERM_STORAGE, "RecordConfig" }, { PERM_STORAGE, "StorageManager" },
    { PERM_NETWORK, "NetConfig" }, { PERM_NETWORK, "CommConfig" },
    { PERM_SYSTEM, "GeneralConfig" }, { PERM_SYSTEM, "SysInfo" }, { PERM_SYSTEM, "QueryLog" },
    { PERM_SYSTEM, "DelLog" }, { PERM_SYSTEM, "ShutDown" }, { PERM_SYSTEM, "AutoMaintain" },
    { PERM_SYSTEM, "DefaultConfig" }, { PERM_SYSTEM, "ImExport" }, { PERM_SYSTEM, "SysUpgrade" },
    { PERM_SYSTEM, "AlarmConfig" },
    { PERM_USERS, "Account" }, { PERM_BACKUP, "Backup" }, { PERM_TALK, "Talk_01" },
};

static cJSON *auth_list(unsigned perms)
{
    cJSON *a = cJSON_CreateArray();
    for (size_t i = 0; a && i < sizeof k_auth / sizeof k_auth[0]; ++i)
        if (perms & k_auth[i].perm) cJSON_AddItemToArray(a, cJSON_CreateString(k_auth[i].name));
    for (int ch = 0; a && ch < channels_count(); ++ch) {
        char n[24];
        if (perms & PERM_LIVE) {
            snprintf(n, sizeof n, "Monitor_%02d", ch + 1);
            cJSON_AddItemToArray(a, cJSON_CreateString(n));
        }
        if (perms & PERM_PLAYBACK) {
            snprintf(n, sizeof n, "Replay_%02d", ch + 1);
            cJSON_AddItemToArray(a, cJSON_CreateString(n));
        }
    }
    return a;
}

static unsigned auth_perms(const cJSON *list)
{
    unsigned p = 0;
    const cJSON *it;
    cJSON_ArrayForEach(it, list) {
        if (!cJSON_IsString(it)) continue;
        const char *n = it->valuestring;
        for (size_t i = 0; i < sizeof k_auth / sizeof k_auth[0]; ++i)
            if (!strcmp(n, k_auth[i].name)) p |= k_auth[i].perm;
        if (!strncmp(n, "Monitor_", 8) || !strncmp(n, "NetPreview", 10)) p |= PERM_LIVE;
        if (!strncmp(n, "Replay_", 7) || !strncmp(n, "NetReplay", 9)) p |= PERM_PLAYBACK;
    }
    return p;
}

static unsigned group_perms(const char *group)
{
    users_group_t g[GROUPS_MAX];
    int n = users_groups(g, GROUPS_MAX);
    for (int i = 0; i < n; ++i)
        if (!strcmp(g[i].name, group)) return g[i].perms;
    return 0;
}

static int users_ret(users_rc_t rc)
{
    return rc == USERS_OK ? 100 : rc == USERS_EEXIST || rc == USERS_EINUSE ? 103
         : rc == USERS_ENOENT ? 103 : rc == USERS_EPROTECTED ? 107 : 101;
}

static int do_users(conn_t *c, const netip_hdr_t *h, const cJSON *req)
{
    static const char *const names[] = { "AuthorityList", "", "Users", "", "Groups", "", "AddGroup", "",
                                         "ModifyGroup", "", "DelGroup", "", "AddUser", "", "ModifyUser", "",
                                         "DelUser", "", "ModifyPassword" };
    int k = h->msgid - 1470;
    const char *name = k >= 0 && k < (int)(sizeof names / sizeof names[0]) ? names[k] : "";
    int read = h->msgid <= 1474;
    /* Reading the accounts is the users permission's as in the API, the
     * authority names anyone's. */
    if (h->msgid != 1470 && !(c->perms & PERM_USERS)) return reply_ret(c, h, name, 107);
    if (read) {
        cJSON *o = answer(c, name, 100), *v = NULL;
        if (h->msgid == 1470) {
            v = auth_list(PERM_ALL);
        } else if (h->msgid == 1472) {
            users_user_t u[USERS_MAX];
            int n = users_list(u, USERS_MAX);
            v = cJSON_CreateArray();
            for (int i = 0; v && i < n; ++i) {
                cJSON *e = cJSON_CreateObject();
                if (!e) break;
                cJSON_AddItemToObject(e, "AuthorityList", auth_list(group_perms(u[i].group)));
                cJSON_AddStringToObject(e, "Group", u[i].group);
                cJSON_AddStringToObject(e, "Memo", "");
                cJSON_AddStringToObject(e, "Name", u[i].name);
                cJSON_AddStringToObject(e, "Password", "");
                cJSON_AddBoolToObject(e, "Reserved", users_is_system(u[i].name));
                cJSON_AddBoolToObject(e, "Sharable", 1);
                cJSON_AddItemToArray(v, e);
            }
        } else {
            users_group_t g[GROUPS_MAX];
            int n = users_groups(g, GROUPS_MAX);
            v = cJSON_CreateArray();
            for (int i = 0; v && i < n; ++i) {
                cJSON *e = cJSON_CreateObject();
                if (!e) break;
                cJSON_AddItemToObject(e, "AuthorityList", auth_list(g[i].perms));
                cJSON_AddStringToObject(e, "Memo", "");
                cJSON_AddStringToObject(e, "Name", g[i].name);
                cJSON_AddItemToArray(v, e);
            }
        }
        if (!o || !v) {
            cJSON_Delete(o);
            cJSON_Delete(v);
            return -1;
        }
        cJSON_AddItemToObject(o, name, v);
        return reply(c, h, o);
    }
    users_err_t e;
    memset(&e, 0, sizeof e);
    users_rc_t rc = USERS_OK;
    oplog_actor(c->user, "netip", c->peer_s);
    if (h->msgid == 1476 || h->msgid == 1478) {         /* a group made or changed */
        const cJSON *g = cJSON_GetObjectItemCaseSensitive(req, "Group");
        const char *gn = jstr(g, "Name"), *old = jstr(req, "GroupName");
        if (!gn) return reply_ret(c, h, name, 103);
        if (h->msgid == 1478 && old && strcmp(old, gn)) {
            vg_log("netip server: %s: renaming group %s refused: vigil's groups keep their names", c->peer_s, old);
            return reply_ret(c, h, name, 103);
        }
        /* The permissions XM has no name for (the zero channel's
         * screen, remote) are not in the list it sends back: a group
         * changed keeps them, a new one has them off. */
        unsigned named = PERM_LIVE | PERM_PLAYBACK;
        for (size_t k = 0; k < sizeof k_auth / sizeof k_auth[0]; ++k) named |= k_auth[k].perm;
        unsigned keep = h->msgid == 1478 ? group_perms(gn) & ~named : 0;
        rc = users_group_set(gn, keep | auth_perms(cJSON_GetObjectItemCaseSensitive(g, "AuthorityList")),
                             h->msgid == 1476, &e);
    } else if (h->msgid == 1480) {
        const char *gn = jstr(req, "Name");
        rc = gn ? users_group_delete(gn, &e) : USERS_EINVAL;
    } else if (h->msgid == 1486) {
        const char *un = jstr(req, "Name");
        rc = !un ? USERS_EINVAL : users_is_system(un) ? USERS_EPROTECTED : users_delete(un, &e);
    } else if (h->msgid == 1484) {                      /* a user's group; not its name or password */
        const cJSON *u = cJSON_GetObjectItemCaseSensitive(req, "User");
        const char *un = jstr(req, "UserName"), *nn = jstr(u, "Name"), *gr = jstr(u, "Group"), *pw = jstr(u, "Password");
        if (!un || (nn && strcmp(nn, un)) || (pw && pw[0])) {
            vg_log("netip server: %s: changing %s refused: a user's name and password change on vigil's screen or "
                   "web page (XM's clients send only a hash of the password)", c->peer_s, un ? un : "?");
            return reply_ret(c, h, name, 102);
        }
        rc = users_update(un, gr && gr[0] ? gr : NULL, -1, NULL, &e);
    } else {                                            /* 1482 a new user, 1488 a password */
        vg_log("netip server: %s: %s refused: XM's clients send only an 8-character hash of the password, "
               "and vigil needs the password itself: add users and set passwords on vigil's screen or web page",
               c->peer_s, name);
        return reply_ret(c, h, name, 102);
    }
    if (rc != USERS_OK) vg_log("netip server: %s: %s: %s", c->peer_s, name, e.msg[0] ? e.msg : "refused");
    return reply_ret(c, h, name, users_ret(rc));
}

/* What netip_server.changes off refuses: every change a client can make. */
static int is_change(int msgid)
{
    return msgid == NETIP_CONFIG_SET || msgid == NETIP_TITLE_SET || msgid == 1450 ||
           (msgid >= 1476 && msgid <= 1488 && !(msgid & 1));
}

static int changes_on(void)
{
    pthread_mutex_lock(&g_lock);
    int on = g_cfg.changes;
    pthread_mutex_unlock(&g_lock);
    return on;
}

static int is_write(int msgid)
{
    switch (msgid) {
    case NETIP_CONFIG_SET: case NETIP_TITLE_SET: case 1050:    /* the title's bitmap */
    case 1460:                                                 /* disks */
    case 1520: case 1522:                                      /* upgrade */
    case 1532: case 1540: case 1590:                           /* IP set, config import, time sync */
        return 1;
    }
    return 0;
}

/* Asked whether we encrypt, a request whose session is SESSION_ENC: XMEye
 * claims a stream so before anything else. 100 with the key says yes
 * (enc_accept), 103 and the number given back no, as XM's devices do, and
 * the connection stays: the client logs in on it next, after a 103 in the
 * clear, and has often sent the login already. The header's number
 * counts, the JSON's where the header has none. Media are refused so on a
 * logged-in connection too; what else comes there is served, a login and
 * a Stop always. */
static int enc_offer(const netip_hdr_t *h, const cJSON *req, const char *name, int known)
{
    uint32_t s = h->session;
    const char *js = jstr(req, "SessionID");
    if (!s && js) netip_session_parse(js, &s);
    if (s != SESSION_ENC || h->msgid == NETIP_LOGIN) return 0;
    if (!known) return 1;
    switch (h->msgid) {
    case NETIP_MONITOR_CLAIM: case 1424: case 1434: case 2062:
        return 1;
    case NETIP_MONITOR: case 1420: case 1430: {
        const char *action = name ? jstr(cJSON_GetObjectItemCaseSensitive(req, name), "Action") : NULL;
        return action && !strcasecmp(action, "Start");
    }
    }
    return 0;
}

static int enc_refuse(conn_t *c, const netip_hdr_t *h, const char *name)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) return -1;
    char s[12];
    hex_session(SESSION_ENC, s);
    cJSON_AddStringToObject(o, "Name", name ? name : "");
    cJSON_AddNumberToObject(o, "Ret", 103);
    cJSON_AddStringToObject(o, "SessionID", s);
    return reply_as(c, h, o, SESSION_ENC);
}

static void add_clear_ids(cJSON *o)
{
    size_t n;
    const uint16_t *id = netip_clear_ids(&n);
    cJSON *a = cJSON_AddArrayToObject(o, "NotEncryptMsgID");
    for (size_t i = 0; a && i < n; ++i) cJSON_AddItemToArray(a, cJSON_CreateNumber(id[i]));
}

/* The claim's answer from a device that encrypts, as an XM camera's: the
 * kinds of login it takes (only RSA: the client must encrypt), its key,
 * and what is never encrypted. AESV2, the media's own encryption, is not
 * served. -2: no key (yet), or encryption is off. */
static int enc_accept(conn_t *c, const netip_hdr_t *h)
{
    char pub[NETIP_RSA_HEX + 16];
    int mode = enc_mode();
    if (mode == ENC_OFF || netip_rsa_public(pub, sizeof pub) < 0) return -2;
    cJSON *o = cJSON_CreateObject();
    if (!o) return -1;
    cJSON_AddNumberToObject(o, "Ret", 100);
    cJSON *l = cJSON_AddObjectToObject(o, "LoginEncryptionType");
    cJSON_AddBoolToObject(l, "MD5", mode != ENC_FORCE);
    cJSON_AddBoolToObject(l, "NONE", mode != ENC_FORCE);
    cJSON_AddBoolToObject(l, "RSA", 1);
    cJSON *d = cJSON_AddObjectToObject(o, "DataEncryptionType");
    cJSON_AddBoolToObject(d, "AES", 1);
    cJSON_AddBoolToObject(d, "AESV2", 0);
    cJSON_AddStringToObject(o, "EncryptAlgo", "RSA_V1.5");
    cJSON_AddNumberToObject(o, "Bits", NETIP_RSA_BITS);
    cJSON_AddStringToObject(o, "PublicKey", pub);
    add_clear_ids(o);
    return reply_as(c, h, o, SESSION_ENC);
}

/* 1010: the same asked by its own message, before the login. */
static int do_encrypt_info(conn_t *c, const netip_hdr_t *h)
{
    char pub[NETIP_RSA_HEX + 16];
    if (enc_mode() == ENC_OFF || netip_rsa_public(pub, sizeof pub) < 0) return reply_ret(c, h, "", 102);
    cJSON *o = answer(c, "", 100);
    if (!o) return -1;
    cJSON_AddStringToObject(o, "PublicKey", pub);
    cJSON_AddStringToObject(o, "EncryptAlgo", "RSA_V1.5");
    cJSON_AddNumberToObject(o, "Bits", NETIP_RSA_BITS);
    cJSON_AddStringToObject(o, "CommunicateEncryptAlgo", "AES");
    cJSON_AddNumberToObject(o, "CommunicateBits", 8 * NETIP_AES_KEY);
    add_clear_ids(o);
    return reply(c, h, o);
}

/* A request's body opened with the connection's key; on a media connection,
 * which has no login of its own, with its session's, and answered so from
 * then on. NULL: as it came; `*bad`: not to be served, a clear one where
 * the client encrypts (it may be somebody else's, put in on the way), or
 * one that does not open. */
static uint8_t *enc_open(conn_t *c, const netip_hdr_t *h, const uint8_t *body, size_t *len, int *bad)
{
    uint8_t key[NETIP_AES_KEY];
    if (!*len || netip_is_clear(h->msgid)) return NULL;
    if (body[0] == '{') {
        *bad = c->enc;
        if (*bad) tell_once(h->msgid, "", "refused: in the clear from a client that encrypts (124)");
        return NULL;
    }
    pthread_mutex_lock(&g_lock);
    const conn_t *o = c->enc || !c->owner ? c : session_conn(c->owner);
    int enc = o && o->enc;
    if (enc) memcpy(key, o->aes, sizeof key);
    pthread_mutex_unlock(&g_lock);
    if (!enc) return NULL;
    size_t n = 0;
    uint8_t *open = netip_body_open(key, body, *len, &n);
    if (open && open[0] != '{') {           /* another key's gives noise, not an error */
        free(open);
        open = NULL;
    }
    if (open) {
        *len = n;
        if (!c->enc) {
            pthread_mutex_lock(&g_lock);
            memcpy(c->aes, key, sizeof c->aes);
            c->enc = 1;
            pthread_mutex_unlock(&g_lock);
        }
    } else {
        tell_once(h->msgid, "", "refused: encrypted, and does not open (124)");
        *bad = 1;
    }
    secret_wipe(key, sizeof key);
    return open;
}

static int request_json(conn_t *c, const netip_hdr_t *h, const uint8_t *body, size_t len);

/* One request. -1 ends the connection. */
static int request(conn_t *c, const netip_hdr_t *h, const uint8_t *body, size_t len)
{
    if (h->msgid == 1432) {                         /* the voice: no JSON, no answer */
        talk_data(c, body, len);
        return 0;
    }
    int bad = 0;
    uint8_t *open = enc_open(c, h, body, &len, &bad);
    int rc = bad ? reply_ret(c, h, "", 124) : request_json(c, h, open ? open : body, len);
    free(open);
    return rc;
}

static int request_json(conn_t *c, const netip_hdr_t *h, const uint8_t *body, size_t len)
{
    while (len && (body[len - 1] == 0 || body[len - 1] == '\n')) --len;
    cJSON *req = len ? cJSON_ParseWithLength((const char *)body, len) : cJSON_CreateObject();
    if (!req) req = cJSON_CreateObject();
    if (!req) return -1;
    const char *name = jstr(req, "Name");
    int rc = 0;
    pthread_mutex_lock(&g_lock);
    int logged = c->session != 0, media = c->owner != 0;
    pthread_mutex_unlock(&g_lock);

    if (h->msgid == 1010) {
        rc = do_encrypt_info(c, h);
    } else if (enc_offer(h, req, name, logged || media)) {
        /* Only before the login: a session stays as it began. */
        rc = h->msgid == NETIP_MONITOR_CLAIM && !logged && !media ? enc_accept(c, h) : -2;
        if (rc == -2) rc = enc_refuse(c, h, name);
    } else if (h->msgid == NETIP_LOGIN) {
        rc = logged ? reply_ret(c, h, "", 104) : do_login(c, h, req);
    } else if (h->msgid == NETIP_MONITOR_CLAIM || h->msgid == NETIP_MONITOR) {
        rc = do_monitor(c, h, req);
    } else if (h->msgid == 1424 || h->msgid == 1420) {
        rc = do_playback(c, h, req);
    } else if (h->msgid == 1434 || h->msgid == 1430) {
        rc = do_talk(c, h, req);
    } else if (h->msgid == 2062) {                  /* an AI push claim: a second connection, as the media's */
        rc = do_ai_push(c, h, req);
    } else if (h->msgid == KEY_NETIP_REQ && (logged || media)) {
        rc = do_iframe(c, h);
    } else if (media) {
        /* A media connection only claims and streams; keepalives and the
         * rest go over the logged-in one. */
        if (h->msgid == NETIP_KEEPALIVE) rc = 0;
        else tell_once(h->msgid, name ? name : "", "on a media connection, ignored");
    } else if (!logged) {
        rc = reply_ret(c, h, name ? name : "", 105);   /* not logged in */
    } else if (h->msgid == NETIP_KEEPALIVE) {
        rc = reply_ret(c, h, "KeepAlive", 100);
    } else if (h->msgid == NETIP_LOGOUT) {
        reply_ret(c, h, "", 100);
        rc = -1;
    } else if (c->via && c->via_level != RIGHT_FULL && (is_change(h->msgid) || is_write(h->msgid))) {
        rc = reply_ret(c, h, name ? name : "", 107);
    } else if (is_change(h->msgid) && !changes_on()) {
        tell_once(h->msgid, name ? name : "", "refused: netip_server.changes is off (107)");
        rc = reply_ret(c, h, name ? name : "", 107);
    } else if (h->msgid == NETIP_SYSINFO || h->msgid == NETIP_CONFIG_GET || h->msgid == NETIP_DEFAULT_GET ||
               h->msgid == NETIP_TITLE_GET || h->msgid == NETIP_ABILITY_GET || h->msgid == NETIP_TIME_QUERY) {
        rc = do_get(c, h, req);
    } else if (h->msgid == 1400) {
        rc = do_ptz(c, h, req);
    } else if (h->msgid == 1450) {
        rc = do_sysmgr(c, h, req);
    } else if (h->msgid == NETIP_ALARM_SET || h->msgid == 1502) {
        rc = do_guard(c, h);
    } else if (h->msgid == 1560) {
        rc = do_snap(c, h, req);
    } else if (h->msgid == 1440) {
        rc = do_filequery(c, h, req);
    } else if (h->msgid == 1446) {
        rc = do_calendar(c, h, req);
    } else if (h->msgid == 1444) {
        rc = do_bytime(c, h, req);
    } else if (h->msgid == 2038) {
        rc = do_breviary(c, h, req);
    } else if (h->msgid == 2060) {
        rc = do_ai_push(c, h, req);
    } else if (h->msgid == 1362) {
        rc = do_chan_ability(c, h, req);
    } else if (h->msgid == 1442) {
        rc = do_logquery(c, h, req);
    } else if (h->msgid >= 1470 && h->msgid <= 1488 && !(h->msgid & 1)) {
        rc = do_users(c, h, req);
    } else if (h->msgid == NETIP_CONFIG_SET || h->msgid == NETIP_TITLE_SET) {
        rc = do_set(c, h, req);
    } else if (is_write(h->msgid)) {
        tell_once(h->msgid, name ? name : "", "refused, read-only (107)");
        rc = reply_ret(c, h, name ? name : "", 107);
    } else {
        tell_once(h->msgid, name ? name : "", "not served, answered OK");
        rc = reply_ret(c, h, name ? name : "", 100);
    }
    cJSON_Delete(req);
    return rc;
}

/* Read what has come; each whole message goes to request(). -1: closed. */
static int receive(conn_t *c)
{
    size_t room = c->rx_cap - c->rx_len;
    ssize_t r = recv(c->fd, c->rx + c->rx_len, room, MSG_DONTWAIT);
    if (r == 0) return -1;
    if (r < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? 0 : -1;
    c->rx_len += (size_t)r;
    c->last_rx = mono();
    for (;;) {
        netip_hdr_t h;
        if (c->rx_len < NETIP_HDR_LEN) return 0;
        if (netip_hdr_get(c->rx, &h) < 0 || h.len > REQ_MAX) {
            vg_log("netip server: %s: not NETIP, closing", c->peer_s);
            return -1;
        }
        size_t whole = NETIP_HDR_LEN + h.len;
        if (c->rx_len < whole) {
            if (whole > c->rx_cap) {
                uint8_t *b = realloc(c->rx, whole);
                if (!b) return -1;
                c->rx = b;
                c->rx_cap = whole;
            }
            return 0;
        }
        if (request(c, &h, c->rx + NETIP_HDR_LEN, h.len) < 0) return -1;
        memmove(c->rx, c->rx + whole, c->rx_len - whole);
        c->rx_len -= whole;
    }
}

/* ---- connections ----------------------------------------------------------------------- */

static void *conn_main(void *arg)
{
    vg_thread_name("netip-conn");
    conn_t *c = arg;
    c->rx_cap = RX_FIRST;
    c->rx = malloc(c->rx_cap);
    while (c->rx && !atomic_load(&g_stop) && !atomic_load(&c->kill)) {
        pthread_mutex_lock(&g_lock);
        int state = c->mon, logged = c->session != 0, self = c->mon_self;
        uint32_t owner = c->owner;
        int owner_gone = owner && !session_conn(owner);
        /* Sending media (live view, playback, talk going on) keeps a
         * connection without keepalives; a claim that never started does
         * not, on the logged-in connection or a second one. */
        int busy = ((self || owner) && state != MON_NONE && state != MON_CLAIMED) || c->pb == PB_START ||
                   c->pb == PB_ON || (c->pb == PB_CLAIMED && c->pb_kept) || c->tk == TK_START || c->tk == TK_ON || c->ai_claim;
        pthread_mutex_unlock(&g_lock);
        time_t now = mono();
        if (owner_gone) break;                              /* its session logged out */
        if (!logged && !owner && now - c->since > LOGIN_SECS) break;
        if ((logged || owner) && !busy && now - c->last_rx > 3 * ALIVE_SECS) {
            vg_log("netip server: %s: no keepalive for %d s, closing", c->peer_s, 3 * ALIVE_SECS);
            break;
        }
        if (state == MON_START && mon_start(c) < 0) break;
        talk_step(c);
        pthread_mutex_lock(&g_lock);
        int pb = c->pb;
        pthread_mutex_unlock(&g_lock);
        int pb_wait = 1000;
        if ((pb == PB_START || pb == PB_ON) && play_pump(c, &pb_wait) < 0) break;
        int queued = 0;
        if (state == MON_ON || state == MON_START) {
            pthread_mutex_lock(&c->qlock);
            queued = c->q_head != NULL;
            pthread_mutex_unlock(&c->qlock);
        }
        struct pollfd pf[2] = { { .fd = c->fd, .events = POLLIN }, { .fd = c->wake, .events = POLLIN } };
        int tmo = queued ? 0 : 1000;
        if ((pb == PB_START || pb == PB_ON) && pb_wait < tmo) tmo = pb_wait;
        if (poll(pf, 2, tmo) < 0 && errno != EINTR) break;
        if (pf[1].revents & POLLIN) {
            uint64_t b;
            if (read(c->wake, &b, sizeof b) < 0) { /* taken already */ }
        }
        if ((pf[0].revents & (POLLIN | POLLHUP | POLLERR)) && receive(c) < 0) break;
        if (queued && mon_send(c) < 0) break;
        if (logged && alarms_send(c) < 0) break;
        if ((logged || c->ai_claim) && ai_send(c) < 0) break;
    }
    mon_stop(c);
    pthread_mutex_lock(&g_lock);
    c->pb = PB_NONE;                        /* going: not kept for a Start (play_close) */
    pthread_mutex_unlock(&g_lock);
    play_close(c);
    talk_end(c);
    pthread_mutex_lock(&g_lock);
    if (c->session) vg_log("netip server: %s: %s logged out", c->peer_s, c->user);
    ai_drop(c);
    c->session = c->owner = 0;
    c->ai_claim = 0;
    c->done = 1;
    pthread_mutex_unlock(&g_lock);
    qos_forget(c->fd);
    close(c->fd);
    c->fd = -1;
    free(c->rx);
    c->rx = NULL;
    return NULL;
}

/* Join the connections that ended (listener thread, or the stop). */
static void reap(int all)
{
    for (int i = 0; i < CONN_MAX; ++i) {
        conn_t *c = &g_conn[i];
        pthread_mutex_lock(&g_lock);
        int join = c->used && (c->done || all);
        pthread_mutex_unlock(&g_lock);
        if (!join) continue;
        pthread_join(c->th, NULL);
        close(c->wake);
        pthread_mutex_destroy(&c->qlock);
        pthread_mutex_lock(&g_lock);
        c->used = 0;
        pthread_mutex_unlock(&g_lock);
    }
}

/* A slot for a connection, or NULL. `via`: the plugin that brings it. */
static conn_t *slot_take(int via)
{
    conn_t *c = NULL;
    int n = 0, waiting = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < CONN_MAX; ++i) {
        if (!g_conn[i].used) {
            if (!c) c = &g_conn[i];
        } else if (via && g_conn[i].via && !g_conn[i].done) {
            ++n;
            waiting += g_conn[i].via == via && !g_conn[i].session && !g_conn[i].owner;
        }
    }
    if (via && (n >= VIA_CONNS || waiting >= VIA_WAITING)) c = NULL;
    if (c) {
        memset(c, 0, sizeof *c);
        c->via = via;
        c->fd = -1;
        c->used = 1;
    }
    pthread_mutex_unlock(&g_lock);
    return c;
}

/* Serve `c` on a thread of its own. -1: not (its slot given back, its
 * descriptor the caller's). */
static int conn_start(conn_t *c)
{
    c->since = c->last_rx = mono();
    struct timeval tv = { .tv_sec = SEND_SECS };
    setsockopt(c->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    int one = 1;
    setsockopt(c->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    pthread_mutex_init(&c->qlock, NULL);
    c->wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, CONN_STACK);
    int ok = c->wake >= 0 && pthread_create(&c->th, &at, conn_main, c) == 0;
    pthread_attr_destroy(&at);
    if (ok) return 0;
    if (c->wake >= 0) close(c->wake);
    pthread_mutex_destroy(&c->qlock);
    pthread_mutex_lock(&g_lock);
    c->used = 0;
    pthread_mutex_unlock(&g_lock);
    return -1;
}

static void accept_one(void)
{
    struct sockaddr_in a;
    socklen_t al = sizeof a;
    int fd = accept4(g_tcp, (struct sockaddr *)&a, &al, SOCK_CLOEXEC);
    if (fd < 0) return;
    conn_t *c = slot_take(0);
    if (!c) {
        vg_log("netip server: %d connections already; refusing another", CONN_MAX);
        close(fd);
        return;
    }
    c->fd = fd;
    c->peer = ntohl(a.sin_addr.s_addr);
    inet_ntop(AF_INET, &a.sin_addr, c->peer_s, sizeof c->peer_s);
    if (conn_start(c) < 0) close(fd);
}

/* ---- the clients plugins bring ----------------------------------------------------------- */

int netip_server_take(int fd, const netip_origin_t *o)
{
    int type = 0, fl = fcntl(fd, F_GETFL);
    socklen_t l = sizeof type;
    if (o->via <= 0 || o->via > CONFIG_PLUGINS || getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &l) < 0 || type != SOCK_STREAM || fl < 0) return -1;
    int rc = -1;
    /* Held against halt(): no connection starts once it counts them. */
    pthread_mutex_lock(&g_take);
    if (g_running) {
        conn_t *c = slot_take(o->via);
        if (!c) {
            vg_log("netip server: %s brings more connections than it may: one refused", o->plugin);
        } else {
            fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
            fcntl(fd, F_SETFD, FD_CLOEXEC);
            struct in_addr ip;
            c->peer = inet_pton(AF_INET, o->client, &ip) == 1 ? ntohl(ip.s_addr) : 0;
            snprintf(c->peer_s, sizeof c->peer_s, "%s (%.16s %s)", c->peer ? o->client : "?", o->plugin, o->path);
            snprintf(c->via_right, sizeof c->via_right, "%s", o->right);
            c->via_def = o->right_def;
            c->fd = fd;
            rc = conn_start(c);
        }
    }
    pthread_mutex_unlock(&g_take);
    return rc;
}

void netip_server_drop(int via)
{
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < CONN_MAX; ++i)
        if (g_conn[i].used && !g_conn[i].done && g_conn[i].via == via && g_conn[i].fd >= 0) {
            atomic_store(&g_conn[i].kill, 1);
            shutdown(g_conn[i].fd, SHUT_RDWR);
        }
    pthread_mutex_unlock(&g_lock);
}

/* Encryption is forced from now on: those logged in without it are sent to
 * log in again; their media connections end with them. */
static void drop_clear(void)
{
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < CONN_MAX; ++i)
        if (g_conn[i].used && !g_conn[i].done && g_conn[i].session && !g_conn[i].enc && g_conn[i].fd >= 0) {
            atomic_store(&g_conn[i].kill, 1);
            shutdown(g_conn[i].fd, SHUT_RDWR);
        }
    pthread_mutex_unlock(&g_lock);
}

void netip_server_recheck(void)
{
    static atomic_uint seen;
    unsigned gen = users_generation();
    if (atomic_exchange(&seen, gen) == gen) return;
    for (int i = 0; i < CONN_MAX; ++i) {
        char user[sizeof g_conn[0].user], right[USERS_RIGHT_MAX];
        pthread_mutex_lock(&g_lock);
        const conn_t *c = &g_conn[i];
        uint32_t s = c->used && !c->done && c->via ? c->session : 0;
        int level = c->via_level, def = c->via_def;
        memcpy(user, c->user, sizeof user);
        memcpy(right, c->via_right, sizeof right);
        pthread_mutex_unlock(&g_lock);
        if (!s || users_right(user, right, def) == level) continue;
        vg_log("netip server: %s: its right to come in from outside changed", user);
        pthread_mutex_lock(&g_lock);
        for (int k = 0; k < CONN_MAX; ++k)
            if (g_conn[k].used && !g_conn[k].done && g_conn[k].fd >= 0 && (g_conn[k].session == s || g_conn[k].owner == s)) {
                atomic_store(&g_conn[k].kill, 1);
                shutdown(g_conn[k].fd, SHUT_RDWR);
            }
        pthread_mutex_unlock(&g_lock);
    }
}

int netip_server_remotes(netip_remote_t *out, int max)
{
    int n = 0;
    time_t now = mono();
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < CONN_MAX && n < max; ++i) {
        const conn_t *c = &g_conn[i];
        if (!c->used || c->done || !c->via || !c->session) continue;
        netip_remote_t *r = &out[n++];
        memset(r, 0, sizeof *r);
        r->via = c->via;
        r->secs = (long)(now - c->since);
        snprintf(r->from, sizeof r->from, "%s", c->peer_s);
        snprintf(r->user, sizeof r->user, "%s", c->user);
        for (int k = 0; k < CONN_MAX; ++k)
            r->streams += g_conn[k].used && !g_conn[k].done && g_conn[k].mon == MON_ON &&
                          (g_conn[k].owner == c->session || (k == i && c->mon_self));
    }
    pthread_mutex_unlock(&g_lock);
    return n;
}

int netip_server_port(void)
{
    pthread_mutex_lock(&g_take);
    int p = g_running ? g_cfg.port : 0;
    pthread_mutex_unlock(&g_take);
    return p;
}

/* ---- the LAN search (UDP 34569) --------------------------------------------------------- */

static void search_answer(void)
{
    static time_t sec;
    static int in_sec;
    uint8_t pkt[512];
    char cbuf[CMSG_SPACE(sizeof(struct in_pktinfo))];
    struct sockaddr_in from;
    struct iovec iov = { .iov_base = pkt, .iov_len = sizeof pkt };
    struct msghdr mh = { .msg_name = &from, .msg_namelen = sizeof from, .msg_iov = &iov, .msg_iovlen = 1,
                         .msg_control = cbuf, .msg_controllen = sizeof cbuf };
    ssize_t r = recvmsg(g_udp, &mh, MSG_DONTWAIT);
    if (r <= 0 || !disc_netip_is_search(pkt, (size_t)r)) return;
    time_t now = mono();
    if (now != sec) sec = now, in_sec = 0;
    if (++in_sec > SEARCH_RATE) return;         /* not an amplifier */
    struct in_pktinfo pi = { 0 };
    for (struct cmsghdr *cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm))
        if (cm->cmsg_level == IPPROTO_IP && cm->cmsg_type == IP_PKTINFO) memcpy(&pi, CMSG_DATA(cm), sizeof pi);
    /* Answer with the address of the interface the search came in on. */
    uint32_t local = ntohl(pi.ipi_spec_dst.s_addr);
    char ifn[IF_NAMESIZE] = "";
    if (pi.ipi_ifindex && if_indextoname((unsigned)pi.ipi_ifindex, ifn)) {
        net_status_t st;
        net_status(ifn, &st);
        uint32_t a;
        if (disc_ip_parse(st.address, &a) == 0) local = a;
    }
    if (!local) return;
    disc_device_t d;
    this_device(local, &d);
    uint8_t out[1024];                          /* XM's search tools read 1 KiB */
    size_t n = disc_netip_reply(out, sizeof out, &d);
    if (!n) return;
    /* XM devices answer to the broadcast address, port 34569, where the
     * searching tools listen; a search from another port (vigil asking
     * an address) also gets the answer back where it came from. */
    struct in_pktinfo spi = { .ipi_ifindex = pi.ipi_ifindex };
    char sbuf[CMSG_SPACE(sizeof(struct in_pktinfo))];
    memset(sbuf, 0, sizeof sbuf);
    struct iovec oiov = { .iov_base = out, .iov_len = n };
    struct sockaddr_in bc = { .sin_family = AF_INET, .sin_port = htons(DISC_NETIP_UDP),
                              .sin_addr.s_addr = htonl(0xffffffffu) };
    struct msghdr om = { .msg_name = &bc, .msg_namelen = sizeof bc, .msg_iov = &oiov, .msg_iovlen = 1,
                         .msg_control = sbuf, .msg_controllen = sizeof sbuf };
    struct cmsghdr *cm = CMSG_FIRSTHDR(&om);
    cm->cmsg_level = IPPROTO_IP;
    cm->cmsg_type = IP_PKTINFO;
    cm->cmsg_len = CMSG_LEN(sizeof spi);
    memcpy(CMSG_DATA(cm), &spi, sizeof spi);
    if ((local >> 24) != 127 && pi.ipi_ifindex) sendmsg(g_udp, &om, 0);
    if (ntohs(from.sin_port) != DISC_NETIP_UDP || (local >> 24) == 127)
        sendto(g_udp, out, n, 0, (struct sockaddr *)&from, sizeof from);
}

static void *listen_main(void *arg)
{
    vg_thread_name("netip-server");
    (void)arg;
    while (!atomic_load(&g_stop)) {
        struct pollfd pf[3] = { { .fd = g_tcp, .events = POLLIN }, { .fd = g_udp, .events = POLLIN },
                                { .fd = g_stop_pipe[0], .events = POLLIN } };
        int r = poll(pf, 3, 1000);
        if (r < 0 && errno != EINTR) break;
        if (pf[0].revents & POLLIN) accept_one();
        if (pf[1].revents & POLLIN) search_answer();
        reap(0);
    }
    return NULL;
}

static int open_tcp(int port)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(fd, 16) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int open_udp(void)
{
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    int one = 1;
    /* Shared with the camera search's own socket (discovery.c), which
     * listens there for the devices' broadcast answers. */
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
    setsockopt(fd, IPPROTO_IP, IP_PKTINFO, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(DISC_NETIP_UDP) };
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void state(const char *why)
{
    char l[24] = "";
    if (g_running) snprintf(l, sizeof l, "0.0.0.0:%d", g_cfg.port);
    api_server_state(3, l, why);
}

static int stopping(void) { return atomic_load(&g_stop); }

static void *key_main(void *arg)
{
    (void)arg;
    vg_thread_name("netip-key");
    if (netip_rsa_make(stopping) == 0) vg_log("netip server: encryption ready");
    else if (!stopping()) vg_log("netip server: no key made: clients cannot encrypt");
    return NULL;
}

/* The RSA key, made once a run beside the serving: until it is there
 * clients are told there is no encryption, and log in in the clear or,
 * where it is forced, again a moment later. Main thread. */
static void key_start(void)
{
    if (g_key_th_on || enc_mode() == ENC_OFF) return;
    g_key_th_on = pthread_create(&g_key_th, NULL, key_main, NULL) == 0;
    if (!g_key_th_on) vg_log("netip server: cannot start the thread that makes its key");
}

/* What the camera search knows our own answer by; port 0: we give none. */
static void self_tell(int port)
{
    static int told;
    pthread_mutex_lock(&g_sn_lock);
    if (port >= 0) told = port;
    disc_set_self_netip(!told ? "" : g_given_sn[0] ? g_given_sn : g_serial, told);
    pthread_mutex_unlock(&g_sn_lock);
}

void netip_server_serial(const char *sn)
{
    char now[48];
    pthread_mutex_lock(&g_sn_lock);
    snprintf(g_given_sn, sizeof g_given_sn, "%s", sn);
    pthread_mutex_unlock(&g_sn_lock);
    self_tell(-1);
    serial_now(now, sizeof now);
    if (now[0]) vg_log("netip server: serial %s", now);
}

/* Listen on cfg->port and start the listener thread. 0, or -1 with
 * `why` (nothing listens then). */
static int serve(const config_netip_server_t *cfg, char *why, size_t cap)
{
    g_tcp = open_tcp(cfg->port);
    if (g_tcp < 0) {
        int e = errno;
        snprintf(why, cap, "port %d: %s", cfg->port,
                 e == EADDRINUSE ? "in use (another program, or another of vigild's servers)" : strerror(e));
        return -1;
    }
    g_udp = open_udp();
    if (g_udp < 0) vg_log("netip server: cannot answer searches on UDP %d: %s", DISC_NETIP_UDP, strerror(errno));
    if (pipe2(g_stop_pipe, O_CLOEXEC | O_NONBLOCK) < 0) {
        snprintf(why, cap, "pipe: %s", strerror(errno));
        goto fail;
    }
    /* Logins and requests, and the search answers: the management class;
     * the connections take the listener's (vg_qos.h), a media connection
     * becomes video when its stream starts. */
    qos_mark(g_tcp, QOS_MANAGEMENT, 1);
    if (g_udp >= 0) qos_mark(g_udp, QOS_MANAGEMENT, 1);
    make_serial();
    g_cfg = *cfg;
    atomic_store(&g_stop, 0);
    if (pthread_create(&g_listen_th, NULL, listen_main, NULL) != 0) {
        snprintf(why, cap, "cannot start its thread");
        close(g_stop_pipe[0]);
        close(g_stop_pipe[1]);
        goto fail;
    }
    pthread_mutex_lock(&g_take);
    g_running = 1;
    pthread_mutex_unlock(&g_take);
    g_evsub = cam_events_subscribe(on_cam_event, NULL);
    g_platesub = plate_subscribe(on_plate, NULL);
    g_shotsub = ai_shot_subscribe(on_shot, NULL);
    char sn[48];
    self_tell(cfg->port);
    serial_now(sn, sizeof sn);
    stream_tap_standby(1);
    key_start();
    vg_log("netip server: on TCP %d%s (serial %s)", cfg->port, g_udp >= 0 ? ", answering searches" : "",
           sn);
    return 0;
fail:
    qos_forget(g_tcp);
    close(g_tcp);
    if (g_udp >= 0) {
        qos_forget(g_udp);
        close(g_udp);
    }
    g_tcp = g_udp = -1;
    return -1;
}

int netip_server_start(const config_netip_server_t *cfg, const char *platform)
{
    if (platform) snprintf(g_platform, sizeof g_platform, "%s", platform);
    if (g_running) return 0;
    g_cfg = *cfg;
    if (!cfg->enabled) {
        state("off: netip_server.enabled is off");
        return 0;
    }
    char why[160];
    if (serve(cfg, why, sizeof why) < 0) {
        vg_log("netip server: not listening: %s", why);
        state(why);
        return -1;
    }
    state("");
    return 0;
}

static void halt(void)
{
    if (!g_running) return;
    pthread_mutex_lock(&g_take);
    g_running = 0;
    pthread_mutex_unlock(&g_take);
    if (g_evsub >= 0) cam_events_unsubscribe(g_evsub);
    g_evsub = -1;
    if (g_platesub >= 0) plate_unsubscribe(g_platesub);
    g_platesub = -1;
    if (g_shotsub >= 0) ai_shot_unsubscribe(g_shotsub);
    g_shotsub = -1;
    atomic_store(&g_stop, 1);
    if (write(g_stop_pipe[1], "s", 1) < 0) { /* the poll's timeout ends it */ }
    pthread_join(g_listen_th, NULL);
    if (g_key_th_on) pthread_join(g_key_th, NULL);
    g_key_th_on = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < CONN_MAX; ++i)
        if (g_conn[i].used && !g_conn[i].done) {
            atomic_store(&g_conn[i].kill, 1);
            shutdown(g_conn[i].fd, SHUT_RDWR);
            wake_up(&g_conn[i]);
        }
    pthread_mutex_unlock(&g_lock);
    reap(1);
    qos_forget(g_tcp);
    close(g_tcp);
    if (g_udp >= 0) {
        qos_forget(g_udp);
        close(g_udp);
    }
    close(g_stop_pipe[0]);
    close(g_stop_pipe[1]);
    g_tcp = g_udp = g_stop_pipe[0] = g_stop_pipe[1] = -1;
    self_tell(0);
    stream_tap_standby(0);
}

void netip_server_stop(void)
{
    if (!g_running) return;
    halt();
    state("stopped");
    vg_log("netip server: stopped");
}

void netip_server_apply(const config_netip_server_t *cfg)
{
    /* Changes on or off: no restart, the next request sees it. */
    if (cfg->changes != g_cfg.changes) {
        pthread_mutex_lock(&g_lock);
        g_cfg.changes = cfg->changes;
        pthread_mutex_unlock(&g_lock);
        vg_log("netip server: changes from XM's clients %s", cfg->changes ? "allowed" : "refused");
    }
    if (strcmp(cfg->encryption, g_cfg.encryption)) {
        pthread_mutex_lock(&g_lock);
        memcpy(g_cfg.encryption, cfg->encryption, sizeof g_cfg.encryption);
        pthread_mutex_unlock(&g_lock);
        vg_log("netip server: encryption: %s", cfg->encryption);
        if (g_running) key_start();
        if (enc_mode() == ENC_FORCE) drop_clear();
    }
    if (cfg->enabled == g_cfg.enabled && cfg->port == g_cfg.port && (g_running || !cfg->enabled)) return;
    if (!cfg->enabled) {
        halt();
        g_cfg = *cfg;
        state("off: netip_server.enabled is off");
        vg_log("netip server: off");
        return;
    }
    /* On, or to another port: its clients reconnect (XM's clients find it
     * again by the search). The store tried the port before saving it
     * (config_set_listen_check), so this fails only when something took
     * it meanwhile: back to the old port then, and the move's failure
     * said on Network -> Ports. */
    config_netip_server_t old = g_cfg;
    int was = g_running;
    halt();
    char why[160], l[16];
    snprintf(l, sizeof l, "%d", cfg->port);
    if (serve(cfg, why, sizeof why) == 0) {
        state("");
        api_server_moved(3, l, 0, 1, NULL, 0);
        return;
    }
    vg_log("netip server: port %d: %s%s", cfg->port, why, was ? "; back on the old port" : "");
    events_push(0, "netip port: %.24s", why);
    char why2[160];
    if (was && serve(&old, why2, sizeof why2) == 0) {
        state(why);                         /* listening on the old port; the move's failure: */
        api_server_moved(3, l, 1, 1, NULL, 0);
    } else {
        g_cfg = *cfg;
        state(why);
    }
}
