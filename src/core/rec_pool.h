/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rec_pool.h — one recording target's pool of chunks (docs/recording.md).
 *
 * The part of the store that touches the disk, without threads of its
 * own: rec_store.c runs it on the writer thread (and the rebuild and the
 * pre-allocation on a background thread), the tests drive it directly.
 * Everything a reader needs (the chunk table, the open chunks' fragment
 * tables) is guarded by `mu`; the writer's own state is the writer's.
 *
 *   <path>/vigil-rec.id   pool id, owner, host, chunk size, chunks wanted
 *   <path>/pool/c<6 digits>.mp4
 *   <path>/index/chunks.a, chunks.b, journal, events.log, plates.log, boxes.log
 */
#ifndef REC_POOL_H
#define REC_POOL_H

#include <pthread.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#include "rec_fmt.h"
#include "vg_types.h"

#define REC_CAMS        36              /* = CHANNEL_MAX: a store number a channel */
#define REC_STREAMS     2
#define REC_PS_BYTES    256
#define REC_IDLE_CLOSE  60              /* a stream silent this long closes its chunk (s) */

/* A quota: cameras (bit c for camera c + 1) sharing, per stream kind (0
 * main, 1 sub), the most their chunks may take together, in bytes (each
 * chunk counted at its full size), and the oldest any of them may be.
 * 0: none. A camera is in one quota at most (the first that has it). */
#define REC_QUOTAS      REC_CAMS
typedef struct {
    uint64_t cams;
    uint64_t bytes[REC_STREAMS];
    time_t   age[REC_STREAMS];
} rec_quota_t;

/* The pool's file operations, replaceable by the power-cut tests. */
typedef struct {
    ssize_t (*pwrite)(int fd, const void *buf, size_t len, off_t off);
    int     (*fdatasync)(int fd);
    void    *user;
} rec_io_t;

typedef struct {
    char     path[192];
    unsigned chunk_mb;                  /* for a new pool */
    unsigned pool_mb;                   /* the most the pool may take (0: the target less the reserve) */
    /* pool_mb is the target's own size (record_targets[].size_gb): a pool
     * larger than it is cut to it when mounted, the chunks past it deleted
     * with what they hold. Without it a pool never shrinks. */
    int      shrink;
    unsigned fragment_s;
    unsigned flush_s;                   /* 0: by the medium (rec_media_flush) */
    unsigned index_save_s;
    int      stop_when_full;
    /* The quotas (rec_quota_t); an entry without cameras is none. */
    rec_quota_t quota[REC_QUOTAS];
    /* The sub-streams' share of the pool when it is full, percent (0: no
     * split, the oldest chunk goes whichever stream it holds): each
     * stream kind is a ring of its own inside its share (pick_chunk,
     * docs/recording.md "Sub-streams"). */
    unsigned sub_share;
    char     owner[64], host[64];
    /* What others keep on the same disk, left free beside the reserve
     * (docs/recording.md "Phase 1 as built"): the snapshots' directory
     * when it is there (snap_path ""; or on the pool's filesystem) up to
     * snap_mb, and the logs (logs.h). */
    char     snap_path[192];
    unsigned snap_mb;
    /* The event images' share of the disk, percent (ai_img.h,
     * record.images_pct): left free too when the pool is made or grows.
     * A pool made before is not made smaller for it. */
    unsigned images_pct;
    /* A target in the role read-only (rec_store.h): mounted as another
     * recorder's pool is, for playback only; nothing is created. */
    int      readonly;
} rec_pool_cfg_t;

/* An access unit handed to the writer: NAL units with 4-byte big-endian
 * lengths (no start codes), the stream's parameter sets left out of it
 * and carried beside it (a keyframe's). Either `data` holds them, or
 * (`blk`, data NULL) they are the units of a shared block (au_blk.h)
 * other than its parameter sets and access unit delimiters, which the
 * writer puts after their lengths as it writes; `len` counts the
 * lengths either way, ps[] point into the block. */
typedef struct {
    uint8_t        cam, stream;         /* 0-based camera */
    uint8_t        key, gap;            /* gap: data was dropped or the stream stopped before it */
    uint8_t        seg;                 /* a keyframe that starts a segment (rec_store.c, record.block) */
    uint8_t        event;               /* its segment is recorded for an event, not all the time */
    vg_codec_t     codec;
    uint64_t       pts_us, wall_us;
    const uint8_t *data;
    const struct au_blk *blk;           /* a reference, the item's (rec_store.c) */
    uint32_t       len;
    int            n_ps;
    const uint8_t *ps[3];
    uint16_t       ps_len[3];
} rec_au_t;

typedef struct {
    uint32_t size;
    int64_t  p;                         /* presentation, absolute 90 kHz ticks */
    uint8_t  key;
} rec_wsamp_t;

/* A stream's clock (map_time in rec_pool.c), handed from one target to
 * another with the stream (rec_pool_clock_set): its times go on where
 * they were instead of anchoring again. */
typedef struct {
    int      clock;
    uint64_t anchor_pts;
    int64_t  anchor_tick, last_p, last_dur, last_end, last_raw, avg, sum_int, avg_next;
    int      n_int, hole, bframes;
} rec_wclock_t;

/* An audio frame handed to the writer: the camera's sound as the source
 * gave it (vg_audio_t), on the video's clock; data right after it. */
typedef struct {
    uint8_t         cam, stream;
    vg_audio_info_t info;
    uint64_t        pts_us;
    unsigned        samples;
    const uint8_t  *data;
    uint32_t        len;
} rec_aframe_t;

/* An audio frame of the open fragment, its bytes in rec_wstream_t.a_buf. */
typedef struct {
    uint32_t size, samples;
    int64_t  p;                         /* its time, absolute 90 kHz ticks */
} rec_wafr_t;

/* A stream's writer state. */
typedef struct {
    /* time: P = anchor_tick + (pts - anchor_pts) at 90 kHz */
    int        clock;
    uint64_t   anchor_pts;
    int64_t    anchor_tick;
    int64_t    last_p, last_dur, last_end;
    int64_t    last_raw, avg;               /* the camera's last time; the average interval */
    int64_t    sum_int, avg_next;           /* the intervals being measured; an average to be confirmed */
    int        n_int, hole;                 /* ... how many; one of them a second or more */
    int        bframes;                     /* seen: its times are taken as they are */
    /* the open chunk */
    int        open;
    uint32_t   idx;
    int        fd;
    rec_chunk_t rec;                    /* also in the table, under mu */
    int64_t    start_tick;
    vg_codec_t codec;
    unsigned   width, height;
    int        n_ps;
    uint8_t    ps[3][REC_PS_BYTES];
    uint16_t   ps_len[3];
    /* the fragment being written */
    int        frag_open, frag_key, frag_gap, frag_seg, frag_event;
    uint32_t   frag_at, data_at, cursor, reserve_n;
    uint32_t   hw;                      /* pages from here not written yet in this use (rec_pool.c ws_write) */
    rec_wsamp_t *smp;
    uint32_t   n_smp, cap_smp;
    uint32_t   max_frag_bytes, max_frag_smp;
    /* the chunk's fragments (under mu: readers copy them) */
    rec_frag_t *frags;
    uint32_t   nfrag, cap_frag, journaled;
    rec_event_t *ev;                    /* events for vgix (under mu) */
    uint32_t   nev, cap_ev;
    int        dirty, need_key, gap_next, seg_next;
    time_t     last_au;
    /* The camera's sound: the latest frames' format (a_known); the open
     * chunk's track (a_chunk, a_cinfo); sound of another format waiting
     * for the next keyframe to start a chunk of its own (a_change); room
     * kept in the first fragment for an init with sound (a_room); where
     * the next fragment's sound starts, in samples from the chunk's start;
     * the open fragment's frames. */
    vg_audio_info_t a_info, a_cinfo;
    int        a_known, a_chunk, a_change, a_room, a_have_next;
    int64_t    a_next;
    uint8_t   *a_buf;
    uint32_t   a_len, a_cap;
    rec_wafr_t *a_fr;
    uint32_t   a_n, a_capn, a_dropped;
    /* status (under mu) */
    uint64_t   bytes_total;
    time_t     last_write;
    int        failed, full;
    uint32_t   dbg_no_chunk;            /* VIGIL_DEBUG: opens refused since the last one */
} rec_wstream_t;

typedef enum {
    RP_OFF = 0,                         /* no path */
    RP_WAITING,                         /* the place is not usable: `why` */
    RP_READY,                           /* mounted, writing */
    RP_READONLY,                        /* another recorder's pool: playback only */
    RP_ERROR,                           /* cannot be set up: `why` */
    RP_OFFLINE,                         /* gone (unplugged, I/O errors): its table kept for the
                                           queries, its chunks not read (rec_pool_offline) */
} rec_pstate_t;

/* An event going on: its record in the log, when it began (and ended).
 * `attach`: the streams (bit 0 main, bit 1 sub) that were not being
 * recorded when it began; a recording of one that reaches its start
 * within REC_ATTACH_US (one flushed from the pre-record buffer,
 * rec_pre.h) takes it into its chunk. */
typedef struct {
    uint32_t seq;
    uint64_t start, last;
    int      on;
    unsigned attach;
} rec_active_t;
#define REC_ATTACH_US 2000000

typedef struct rec_pool {
    pthread_mutex_t mu;
    rec_pool_cfg_t  cfg;
    rec_io_t        io;
    rec_pstate_t    state;
    char            why[160];
    /* RP_READONLY for another recorder's pool (not a read-only target's):
     * the owner and host its vigil-rec.id names, for the pages' Take over. */
    char            other_owner[64], other_host[64];
    int             mounted;            /* files open */
    char            dir[256];           /* cfg.path */
    uint64_t        pool_id;
    uint32_t        chunk_bytes;
    uint32_t        want;               /* chunks the pool is to have */
    /* the chunk table (under mu) */
    rec_chunk_t    *tab;
    uint32_t        n, cap;             /* n: chunk files ready */
    uint8_t        *known;              /* per chunk: its state is known (a rebuild has not reached it: 0) */
    uint64_t        generation;
    int             table_fd, journal_fd, events_fd;
    uint32_t        journal_len;        /* bytes, header included */
    int             save_due;
    /* the event log (under mu) */
    uint32_t        ev_cap, ev_head;    /* the next event's seq */
    uint64_t        ev_gen;
    rec_active_t    active[REC_CAMS][REC_EV_TYPES];
    rec_event_t    *ev_pend;            /* records to write at the next flush */
    uint32_t        n_ev_pend, cap_ev_pend;
    /* the plates' log (under mu): a REC_EV_PLATE event's text */
    int             plates_fd;
    uint32_t        pl_cap, pl_head;
    uint64_t        pl_gen;
    rec_plate_t    *pl_pend;
    uint32_t        n_pl_pend, cap_pl_pend;
    /* the boxes' log (under mu): where in the picture the events' detections were */
    int             boxes_fd;
    uint32_t        bx_cap, bx_head;
    uint64_t        bx_gen;
    rec_box_t      *bx_pend;
    uint32_t        n_bx_pend, cap_bx_pend;
    /* writing */
    rec_wstream_t   ws[REC_CAMS][REC_STREAMS];
    uint8_t        *jbuf;               /* journal records to append at the next flush */
    uint32_t        jlen, jcap;
    unsigned        flush_s;
    char            media[8];           /* "disk", "flash", "share" */
    time_t          next_flush, next_save, next_quota;
    /* background work (under mu) */
    int             rebuilding;
    uint32_t        rebuild_done;
    int             prealloc_running;
    int             events_rebuild;     /* the event log was lost: refill it from the chunks' vgix */
    /* rate (bytes/s over the last 10 s), in all and per stream kind */
    uint64_t        rate_bytes, rate_kind_bytes[REC_STREAMS];
    time_t          rate_at;
    unsigned        rate, rate_kind[REC_STREAMS];
    /* flush hook for the tests: what the disk now holds for sure */
    void          (*on_flush)(void *user);
    void           *on_flush_user;
    /* Several targets (rec_store.c). on_chunk: a stream is about to take
     * a chunk; nonzero sends it to another target instead, and
     * rec_pool_put returns with `moved` set (the AU not written, the
     * stream's clock before it in clk_key). io_errors: writes and syncs
     * that failed. members: a view over several pools (rec_store_pool),
     * which rec_read.h's queries merge; such a pool holds no chunk itself. */
    int           (*on_chunk)(void *user, struct rec_pool *p, int cam, int stream);
    void           *on_chunk_user;
    int             moved;
    rec_wclock_t    clk_key;
    uint32_t        io_errors;
    struct rec_pool *const *members;
    int             n_members;
} rec_pool_t;

void rec_pool_init(rec_pool_t *p);
void rec_pool_free(rec_pool_t *p);

/* Set up or open the pool in cfg->path (which rec_place.h has allowed).
 * 0 mounted (state RP_READY or RP_READONLY), -1 (state, why). Recovers
 * open chunks; with no valid index, sets `rebuilding` (rec_pool_rebuild
 * does the rest). */
int  rec_pool_mount(rec_pool_t *p, const rec_pool_cfg_t *cfg, time_t now);
/* Close every chunk, save, close the files. */
void rec_pool_unmount(rec_pool_t *p);
/* Like a power cut: close the files, write nothing more. */
void rec_pool_abandon(rec_pool_t *p);
/* Settings that change while mounted: quotas, on_full, fragment, flush. */
void rec_pool_update(rec_pool_t *p, const rec_pool_cfg_t *cfg);

/* The writer: one AU of a stream; the stream stops (a gap follows);
 * timers (flush, save, idle chunks, events, age quota). */
void rec_pool_put(rec_pool_t *p, const rec_au_t *au);
/* An audio frame of a stream: into its open fragment, as track 2 of the
 * chunk (docs/recording.md, "The sound"). */
void rec_pool_put_audio(rec_pool_t *p, const rec_aframe_t *a);
void rec_pool_break(rec_pool_t *p, int cam, int stream);
/* The stream pauses without a gap (rec_pre.h: it waits for an event,
 * and may go on where it stopped): its fragment is closed now, its
 * clock kept. */
void rec_pool_pause(rec_pool_t *p, int cam, int stream);
void rec_pool_tick(rec_pool_t *p, time_t now, uint64_t now_us);
/* fdatasync the open chunks, append the journal, write the events. */
int  rec_pool_flush(rec_pool_t *p);
/* Flush and save the chunk table to its older copy, empty the journal. */
int  rec_pool_save(rec_pool_t *p);
/* Close a stream's chunk now. */
void rec_pool_close_stream(rec_pool_t *p, int cam, int stream);

/* Background: read every chunk's header the table does not know yet
 * (rebuild), recover open ones; then refill a lost event log. Runs until
 * done; `stop` is watched. */
void rec_pool_rebuild(rec_pool_t *p, volatile int *stop);
/* Background: create the chunk files still wanted. */
void rec_pool_prealloc(rec_pool_t *p, volatile int *stop);
/* Is there background work for the two above? */
int  rec_pool_rebuild_due(rec_pool_t *p);
int  rec_pool_prealloc_due(rec_pool_t *p);

/* An event of camera `cam` (0-based) of `type` (REC_EV_*) begins
 * (`active`) or ends now (cam_events.h's edges). */
void rec_pool_event(rec_pool_t *p, int cam, int type, int active, uint64_t now_us);
/* A licence plate camera `cam` (0-based) read at `us`: a REC_EV_PLATE
 * event of no length in the event log (and the chunks being written),
 * its text, country, kind and conf (pl's; the rest set here) in the
 * plates' log. */
void rec_pool_plate(rec_pool_t *p, int cam, const rec_plate_t *pl, uint64_t us);
/* A detection's box (b's time, type and place; cam and seq set here) of
 * camera `cam` (0-based), into the boxes' log. */
void rec_pool_box(rec_pool_t *p, int cam, const rec_box_t *b);

/* Free the chunks of `cam` (1-based; 0 every camera) and `stream` (0
 * main, 1 sub, -1 both) wholly inside [from, to); returns how many. */
int  rec_pool_delete(rec_pool_t *p, int cam, int stream, uint64_t from_us, uint64_t to_us);

/* The target went away (unplugged, failing): close every file and write
 * nothing more, as a power cut would, but keep the chunk table, so the
 * queries still show what it holds (state RP_OFFLINE; its chunks are not
 * read). rec_pool_mount starts afresh. */
void rec_pool_offline(rec_pool_t *p, const char *why);

/* A stream's clock comes from another target (rec_pool_t.clk_key there). */
void rec_pool_clock_set(rec_pool_t *p, int cam, int stream, const rec_wclock_t *c);

/* Take over another recorder's pool (RP_READONLY): it becomes ours. */
int  rec_pool_takeover(rec_pool_t *p, time_t now);

/* ---- reading (any thread; rec_read.c) ---- */

/* A chunk's fragment table: from the writer's RAM while it is open, from
 * its vgix when closed. *rec gets the chunk record it belongs to. Returns
 * the count (*out malloc'ed), or -1. */
int  rec_pool_frags(rec_pool_t *p, uint32_t idx, rec_chunk_t *rec, rec_frag_t **out);
/* The chunk's events from its vgix (closed) or RAM (open). */
int  rec_pool_chunk_events(rec_pool_t *p, uint32_t idx, rec_event_t **out);
/* The chunk file's path. */
void rec_pool_chunk_path(const rec_pool_t *p, uint32_t idx, char *out, size_t cap);

/* The store's own lines ("rec: ..."): logged, and the last REC_NOTES of
 * them kept in RAM for record/status, since a board's syslog ring can be
 * flooded by its kernel's debug lines (the SSR621Q's display interrupt)
 * and lose them within seconds. Any thread. */
#define REC_NOTES 32
typedef struct {
    uint64_t time_us;
    char     text[160];
} rec_note_t;
void rec_note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* The notes kept, oldest first; returns how many. */
int  rec_notes(rec_note_t *out, int max);

/* What the medium under `dir` is ("disk", "flash", "share") and its
 * default flush interval, from the mount and /sys/block's rotational flag. */
unsigned rec_media_flush(const char *dir, char *kind, size_t cap);

/* What the pool leaves free on its disk and others must not take (a
 * backup written there): the reserve and the logs' and snapshots' share,
 * as want_of counts them. 0 when not mounted. */
uint64_t rec_pool_kept(rec_pool_t *p);

/* The reserve a pool leaves on a filesystem of `total` bytes: 2 %, at
 * least 1 GiB, at most a tenth of a small one. */
uint64_t rec_pool_reserve(uint64_t total);

#endif /* REC_POOL_H */
