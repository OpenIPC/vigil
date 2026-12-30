/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rtsp_int.h — what the RTSP server (rtsp_server.c) and its playback of
 * recordings (rtsp_play.c) share: a stream's ring of RTP packets and the
 * packetizer that fills it. Not for other files. */
#ifndef RTSP_INT_H
#define RTSP_INT_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "rec_replay.h"
#include "vg_types.h"

#define RS_RTP_PAYLOAD  1400        /* fits a 1500-byte Ethernet MTU with IP/UDP/RTP */
#define RS_EXT_LEN      16          /* ONVIF's replay header extension, its 4-byte header included */

/* A stream being served: a live camera's (shared by its clients), or a
 * recording played to one client (`play`). */
typedef struct rs_stream {
    int             used;
    int             ch, sub;
    struct stream_tap *tap;
    pthread_mutex_t lock;           /* the ring, with the session thread */
    uint8_t        *ring;
    size_t          size;
    uint64_t        head, tail;     /* virtual offsets: [tail, head) is valid */
    uint64_t        key;            /* where the newest keyframe starts */
    /* A live stream's pictures, by reference (rtsp_server.c, rs_ref_t):
     * NULL and 0 in a recording's, whose ring has the bytes. */
    const struct au_blk *blk;       /* of the access unit being put */
    uint8_t        *last;           /* its last record so far */
    uint64_t        au_at;          /* where the newest access unit starts */
    uint64_t        taken;          /* every client has what is before this */
    int             tight;          /* the ring itself was too small for the last GOP */
    int             lost;           /* no memory for a picture: none until a keyframe fits */
    size_t          held;           /* bytes of the blocks its records hold */
    uint64_t        moved_from, moved_to;   /* the ring's last growth: its old head, new start */
    int             have_key;
    uint16_t        seq;
    uint32_t        ssrc;
    vg_codec_t      codec;          /* what its SDP said */
    int             codec_changed;
    int             have_ts;
    uint64_t        pts_ref, last_pts;
    uint32_t        ts_ref, last_ts;
    uint64_t        last_at;        /* monotonic us of the last AU */
    /* The audio track (its SDP's): VG_AUDIO_NONE when there is none. */
    vg_audio_info_t ai;
    uint16_t        aseq;
    uint32_t        assrc;
    int             a_have_ts;
    uint64_t        a_pts_ref, a_last_pts;
    uint32_t        a_ts_ref, a_last_ts;
    uint64_t        a_last_at;
    /* The server thread's own. */
    int             clients;
    time_t          idle_since;
    /* A recording played (rtsp_play.c), under `lock`: nothing is ever
     * overwritten that its client has not taken; the player waits on
     * `room` instead. `rpos` is where the client is. */
    struct rs_play *play;
    uint64_t        rpos;
    pthread_cond_t  room;
    int             ratectl;        /* the client's Rate-Control (sender reports as RTP timing), else zeros */
    /* With Rate-Control, the clock the player paces by, for the sender
     * reports: at monotonic `clk_at` it read `clk_us` (us of RTP time past
     * the bases). Not the last packet's send time: a late send moved the
     * reports' mapping, and a client that follows them jumped its times. */
    uint64_t        clk_at;         /* 0: none (live, or nothing played yet) */
    int64_t         clk_us;
    uint32_t        clk_vbase, clk_abase;
    int             bye;            /* all sent: an RTCP BYE once the client has it all */
} rs_stream_t;

/* Under st->lock: an access unit (Annex-B) as RTP packets into the ring,
 * `ext` (RS_EXT_LEN bytes, or NULL) in its first; a frame of the sound,
 * `ext` in each of its packets. They take the room they need: a player
 * waits for it first (rs_room). */
void   rs_put_video(rs_stream_t *st, uint32_t ts, int key, const uint8_t *au, size_t len, const uint8_t *ext);
void   rs_put_audio(rs_stream_t *st, uint32_t ts, const uint8_t *d, size_t len, const uint8_t *ext);
/* The ring bytes an access unit or frame of `len` bytes takes, at most. */
size_t rs_room(size_t len);

/* What RTP/JPEG carries of a JPEG file: the scan, and from the headers
 * the type, size, quantisation tables and restart interval. The receiver
 * rebuilds the rest with the standard Huffman tables (RFC 2435
 * appendix A), as baseline encoders write them. */
typedef struct {
    unsigned       type, w, h, dri;
    uint8_t        qt[128];
    size_t         qt_len;
    const uint8_t *scan;
    size_t         scan_len;
} jpeg_rtp_t;

int rs_jpeg_parse(const uint8_t *b, size_t len, jpeg_rtp_t *j);
/* Wake the server thread: there are packets. */
void   rs_wake(void);
/* A new SSRC (and the sequence from it). */
uint32_t rs_ssrc(void);

/* ---- playing a recording (rtsp_play.c), from the server thread ------------------- */

typedef struct rs_play rs_play_t;

/* What a client's PLAY asked for. */
typedef struct {
    int      has_range;             /* from (and to) given; else on from where it is, or the start */
    uint64_t from_us, to_us;        /* to 0: open */
    int      scale_q;               /* the speed in quarters (4: 1x); < 0 back */
    char     scale[16];             /* as the client wrote it, to say it back */
    int      ratectl;               /* Rate-Control: yes (the default): paced; no: as fast as it takes them */
    unsigned intra_ms;              /* Frames: intra[/ms]: keyframes only, this far apart (1: any) */
    uint8_t  cseq;                  /* its CSeq's low byte, in every packet's replay extension */
    int      video, audio;          /* the tracks set up */
    int      onvif;                 /* Require: onvif-replay; else an RTCP BYE when it is all sent */
} rs_play_req_t;

/* What the PLAY's reply says. */
typedef struct {
    uint64_t from_us, to_us;        /* the first unit's time (the keyframe), the end asked (0 none) */
    uint16_t seq, aseq;
    uint32_t ts, ats;               /* the RTP times at from_us */
    int      nothing;               /* nothing recorded that way (yet) */
} rs_play_ack_t;

enum { RSP_PENDING = 0, RSP_OK = 1, RSP_NONE = -1, RSP_NOTREADY = -2 };

/* A player of camera `ch` (0-based) stream `sub`, its thread started:
 * it finds the format at `start_us` (0: the oldest recording). NULL: no
 * memory or thread. */
rs_play_t   *rsp_new(int ch, int sub, uint64_t start_us, uint64_t end_us);
/* The format found: RSP_OK with *f and where it starts, or RSP_PENDING,
 * RSP_NONE (nothing recorded), RSP_NOTREADY (no recordings to read). */
int          rsp_probe(rs_play_t *p, rr_format_t *f, uint64_t *first_us);
/* Its ring for the client's session (after RSP_OK). NULL: no memory. */
rs_stream_t *rsp_stream(rs_play_t *p);
void         rsp_play(rs_play_t *p, const rs_play_req_t *req);
/* The last PLAY under way: RSP_OK with *ack, or RSP_PENDING. */
int          rsp_played(rs_play_t *p, rs_play_ack_t *ack);
void         rsp_pause(rs_play_t *p);
/* Ends it: its thread frees it and its ring once out of a read. */
void         rsp_free(rs_play_t *p);
/* Players still ending, waited for up to `ms` (the server stopping). */
void         rsp_wait_all(int ms);
/* Players whose thread runs: made and not yet ended (rsp_free'd ones
 * still finishing a read included). */
int          rsp_count(void);
/* Units sent, for the log. */
uint64_t     rsp_units(rs_play_t *p);

#endif /* RTSP_INT_H */
