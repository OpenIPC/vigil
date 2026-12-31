/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rec_store.h — the recording store: where the cameras' streams are
 * recorded (docs/recording.md).
 *
 * Each target (a disk's directory, a share's; record_targets, or
 * record.path alone) holds a pool of pre-allocated fragmented-MP4 chunks
 * used as a ring, with a chunk table, a journal, an event log and an
 * owner lock of its own (rec_pool.h), and has a writer thread that does
 * every write to it: the camera sessions hand it their access units
 * through a bounded queue (a copy, never waiting on the disk; ~10 s at
 * the measured rate, within a share of the board's RAM), and a stream whose AUs do
 * not fit drops to its next keyframe, the gap marked. A background
 * thread per target rebuilds a lost index and creates the chunk files
 * still wanted. A target is used only where rec_place.h allows, checked
 * again every few seconds; it is set up by itself once its disk is there
 * (a disk named by its filesystem's UUID is found wherever it is
 * mounted: rec_store_set_resolver).
 *
 * Targets form groups: a group is one ring for the streams assigned to
 * it, each camera's main stream and sub-stream on their own. A stream's next chunk goes to the group's target with the most
 * free chunks, or, when none has any, to the one whose oldest chunk is
 * the oldest (so the group's oldest video goes first); the stream is
 * handed over at that keyframe, its clock with it. A target that goes
 * away or fails is offline: its streams go on in the group's other
 * targets, its chunk table stays for the queries, and it is mounted
 * again (recovered) when it comes back. A redundant group's cameras are
 * recorded there too, a second copy; a read-only target is for playback
 * only. The cameras' events (cam_events.h) go into the event logs of the
 * targets of their groups as they begin and end. rec_store_pool() is a
 * view over all targets for rec_read.h's queries.
 *
 * Cameras are 0-based here (as channel.c), streams 0 main, 1 sub.
 */
#ifndef REC_STORE_H
#define REC_STORE_H

#include <stddef.h>
#include <stdint.h>

#include "rec_pool.h"
#include "vg_types.h"

/* A target's queue: ~10 s of what comes in, at least this and at most
 * mem_budget()->queue (a share of the board's RAM, mem_budget.h); before
 * its rate is known, a MiB a stream routed to it, up to
 * mem_budget()->queue_start: every camera hands over the GOP it holds as
 * it connects. */
#define REC_QUEUE_MIN  (4u << 20)

#define REC_TARGETS    8
#define REC_GROUPS     8

enum { REC_ROLE_RECORD = 0, REC_ROLE_REDUNDANT, REC_ROLE_READONLY };

typedef struct {
    char id[24];
    char path[192];                     /* the pool's directory; with `disk`, found by the resolver */
    char disk[64];                      /* "uuid:...", "label:...", "dev:sda1": the disk, wherever it is mounted */
    char dir[64];                       /* with `disk`: under its mount point ("" rec) */
    int  role;                          /* REC_ROLE_* */
    int  group;                         /* index in groups[] */
    unsigned size_mb;                   /* the most its pool takes, cut to it when lower (0: pool.pool_mb) */
    uint64_t size_bytes;                /* that limit as set (size_gb's bytes), shown as limit_bytes */
} rec_target_cfg_t;

typedef struct {
    char     name[24];
    uint64_t cams;                      /* bit c: camera c + 1's main stream (a redundant group's: copied there) */
    uint64_t sub;                       /* bit c: its sub-stream, the same way */
} rec_group_cfg_t;

typedef struct rec_store_cfg {
    rec_pool_cfg_t pool;                /* settings of every pool; pool.path: the one target
                                           when there is no targets[] (record.path) */
    int            allow_rootfs;
    int            n_targets;
    rec_target_cfg_t targets[REC_TARGETS];
    /* A camera's main stream records in the first group that is not
     * redundant (whose targets are not all REC_ROLE_REDUNDANT) and has
     * its bit in `cams`; with none, in group 0. A redundant group with
     * its bit records a copy. Its sub-stream the same by `sub`, and with
     * its bit in no group's `sub` (of that kind, redundant or not) beside
     * its main stream. No groups: one, every camera, every target. */
    int            n_groups;
    rec_group_cfg_t groups[REC_GROUPS];
    unsigned       check_s, retry_s;    /* a mounted target looked at, one not there tried again (0: 5, 10) */
    unsigned       pre_s;               /* record.pre_s: kept before an event (rec_store_pre) */
    /* A recording's segments (record.block, docs/recording.md "Segments"):
     * a stream's segment ends at its first keyframe seg_s after the
     * segment began, or once it holds seg_bytes; 0: not by that. A
     * segment also begins where recording starts again (rec_store_break,
     * rec_store_pre) and where its kind changes (rec_store_kind). */
    unsigned       seg_s;
    uint64_t       seg_bytes;
    /* Each channel's number in the store (rec_ids.h), 1-based; 0: its
     * own. groups[].cams and pool.quota[].cams are in store numbers. */
    int            ids[REC_CAMS];
} rec_store_cfg_t;

/* Apply settings (from the main thread): a target whose place or role
 * changes is closed and opened again; the rest applies at once. */
void rec_store_configure(const rec_store_cfg_t *cfg);

/* Where a disk named by `disk` ("uuid:...") is mounted, for the targets
 * that name one (the app's: sys_disk.h). 0 with `mnt`, or -1 with `why`
 * ("not connected", "not mounted"). Called from the writer threads. */
typedef int (*rec_resolve_fn)(const char *disk, char *mnt, size_t cap, char *why, size_t wcap);
void rec_store_set_resolver(rec_resolve_fn fn);
/* Close every chunk, save the index, stop the threads. */
void rec_store_shutdown(void);

/* An AU of a stream, as au_norm gave it (Annex-B, a keyframe with its
 * parameter sets). 0 queued, 1 not recording (no pool), -1 dropped (the
 * queue is full: the stream waits for its next keyframe). Any thread. */
int  rec_store_put(int cam, int stream, const vg_au_t *au);
/* The same for an AU that came at `wall_us` (tests). */
int  rec_store_put_at(int cam, int stream, const vg_au_t *au, uint64_t wall_us);
/* The writer's copy of an AU: `head` bytes of the caller's, then the
 * rec_au_t, then the data it points to; free() the start. NULL when the
 * AU holds nothing to record. */
rec_au_t *rec_au_from(int cam, int stream, const vg_au_t *au, uint64_t wall_us, size_t head);

/* An audio frame of the stream (the camera's sound, source.h), recorded
 * as the chunk's track 2: the same as rec_store_put. */
int  rec_store_put_audio(int cam, int stream, const vg_audio_t *a);

/* The stream stops (a reconnect, a pause): what comes next follows a gap.
 * Its pre-buffer is forgotten. */
void rec_store_break(int cam, int stream);
/* Why the stream is recorded now: 0 all the time (a continuous half
 * hour, Record Mode manual), 1 for an event. A change starts a new
 * segment at its next keyframe. The stream's own thread, before its
 * rec_store_put. */
void rec_store_kind(int cam, int stream, int event);

/* Pre-record (record.pre_s, rec_pre.h): an AU of a stream that is not
 * recorded now but would be at an event (a motion slot waiting for one).
 * The store keeps the last pre_s seconds of such a stream, whole GOPs,
 * with the times they came; the next rec_store_put of the stream records
 * them first, then the stream goes on live. A stream that was being
 * recorded records its GOP to its end first. 0 kept, 1 not (no pool,
 * pre_s 0, before the first keyframe). The stream's own thread, as
 * rec_store_put. */
int  rec_store_pre(int cam, int stream, const vg_au_t *au);
/* The camera's sound of such a stream: kept with its pictures (behind a
 * keyframe kept), recorded with a GOP being recorded to its end. */
int  rec_store_pre_audio(int cam, int stream, const vg_audio_t *a);
/* An event of camera `cam` (0-based) of `type` (REC_EV_*) begins or ends
 * at `us`, in the event logs of the camera's targets (the camera event
 * hub's edges come here; tests). */
void rec_store_event_at(int cam, int type, int active, uint64_t us);
/* A licence plate camera `cam` (0-based) read at `us`, into the same logs
 * (plate.h's plates come here; tests). */
struct plate;
void rec_store_plate_at(int cam, const struct plate *pl, uint64_t us);
/* A detection's box (det_box.h, kept by its thinning) of camera `cam`
 * (0-based), type `type` (REC_EV_*), seen at `t`, into the boxes' logs of
 * the camera's targets. */
void rec_store_box_at(int cam, int type, float x, float y, float w, float h, time_t t);
/* rec_store_pre for an AU that came at `wall_us` (tests). */
int  rec_store_pre_at(int cam, int stream, const vg_au_t *au, uint64_t wall_us);

/* Disk work under `dir` (an unmount, a format): the pool there closes
 * its files and opens none until rec_store_release. 0 when it is closed
 * within `timeout_ms` (or was not there), 1 still open. */
int  rec_store_hold(const char *dir, int timeout_ms);
void rec_store_release(void);
/* Is `path` under the disk work's directory now? */
int  rec_store_held(const char *path);

/* Recording onto the targets under `dirs` (`n` of them, at most
 * REC_SUSPEND: a disk's mounts) suspended, for a surface scan: their
 * pools close as for a hold and stay closed, shown "paused for a scan",
 * and their groups' other targets take their cameras (a group with none
 * left does not record), until rec_store_resume. Beside the hold, which
 * disk work takes for minutes meanwhile. Kept in memory only: a restart
 * resumes. 0 when the pools there are closed within `timeout_ms`, 1
 * still open. A new call replaces the directories. */
#define REC_SUSPEND 8
int  rec_store_suspend(const char *const *dirs, int n, int timeout_ms);
void rec_store_resume(void);
/* Is `path` under a suspended directory now? */
int  rec_store_suspended(const char *path);

/* What a camera's stream holds in the pool: its video's oldest and
 * newest times, the bytes written into its chunks, the chunks. */
typedef struct {
    uint64_t oldest_us, newest_us, bytes;
    uint32_t chunks;
    uint64_t dropped;                   /* AUs dropped for a full queue since vigild started */
} rec_store_cam_t;

/* A stream kind, every camera's (the main streams, the sub-streams). */
typedef struct {
    uint32_t chunks;
    uint64_t bytes;
    unsigned rate;                      /* bytes/s written, over 10 s */
    uint64_t oldest_us, newest_us;
    uint64_t dropped;                   /* AUs dropped for a full queue */
} rec_store_kind_t;

typedef struct {
    rec_pstate_t state;
    char         why[160];              /* waiting, error, read-only: why */
    char         place[24];             /* RP_WAITING: rec_place_name */
    char         path[192];
    uint64_t     pool_id;
    uint32_t     chunk_mb, chunks, want, free, open, closed, bad;
    uint64_t     size_bytes, used_bytes;
    int          rebuilding;
    uint32_t     rebuild_done;
    unsigned     rate;                  /* bytes/s written, over 10 s */
    unsigned     flush_s;
    char         media[8];
    uint32_t     queue_bytes, queue_max;
    uint64_t     dropped;               /* AUs dropped for a full queue */
    unsigned     pre_s;                 /* record.pre_s */
    uint64_t     pre_bytes, pre_peak, pre_budget;  /* the pre-record buffers: now, the most, their cap */
    uint64_t     pre_trimmed;           /* GOPs they gave up for the cap */
    uint64_t     oldest_us, newest_us;
    unsigned     sub_share;             /* record.sub_share, percent (0: no split) */
    rec_store_kind_t kind[REC_STREAMS]; /* [0] main, [1] sub */
    rec_store_cam_t cam[REC_CAMS];      /* the main streams */
    rec_store_cam_t sub[REC_CAMS];      /* the sub-streams */
} rec_store_status_t;

/* Every target together: the state of the best (ready, read-only,
 * offline, waiting, error), sizes and counts summed. */
void rec_store_status(rec_store_status_t *st);

/* Whether a target is recorded into now: that status' RP_READY without its
 * walk over every chunk, for who asks at each event. */
int rec_store_ready(void);

/* One target. */
typedef struct rec_target_status {
    char         id[24], path[192], disk[64], group[24];
    int          role;                  /* REC_ROLE_* */
    rec_pstate_t state;
    char         why[160];
    char         place[24];             /* not there or failed: rec_place_name, "I/O errors", ... */
    int          fault;                 /* 0, 1 its disk is missing, 2 it failed (alarm.c) */
    time_t       since;                 /* in this state since */
    uint64_t     pool_id;
    uint32_t     chunk_mb, chunks, want, free, open, closed, bad;
    uint64_t     size_bytes, used_bytes;
    uint64_t     limit_bytes;           /* its own size (record_targets[].size_gb); 0 none */
    int          rebuilding;
    uint32_t     rebuild_done;
    unsigned     rate, flush_s;
    char         media[8];
    uint32_t     queue_bytes, queue_max;
    uint64_t     dropped;
    /* Its queue full, the disk not keeping up: the last time it dropped
     * pictures to a keyframe (0 never), since when it has with no
     * REC_SLOW_HOLD s between, and how many (alarm.c: rec_slow). */
    time_t       drop_last, drop_since;
    uint64_t     drop_run;
    uint32_t     io_errors;
    uint64_t     oldest_us, newest_us;
    uint64_t     writing;               /* bit c: camera c + 1 writing here now */
    unsigned     sub_share;             /* record.sub_share, applied in this pool */
    rec_store_kind_t kind[REC_STREAMS]; /* its main streams' and sub-streams' chunks (no dropped: the store's) */
    /* RP_READONLY in a target meant to be recorded onto: the pool is
     * another recorder's (its vigil-rec.id names another owner), played
     * back, not recorded into until it is taken over (rec_store_takeover). */
    int          foreign;
    char         owner[64], owner_host[64];
} rec_target_status_t;

#define REC_SLOW_HOLD 60            /* s without a drop before the rec_slow alarm is over */
/* Whether target `t` is not keeping up at `now`: it dropped within the
 * last REC_SLOW_HOLD s (a clock set back by more than a few seconds ends it). */
int rec_target_slow(const struct rec_target_status *t, time_t now);

/* The targets, in the configuration's order. Returns how many. */
int rec_store_targets(rec_target_status_t *out, int max);
/* record.allow_rootfs in force: recording may be on any filesystem
 * (development, tests), not only a disk's. */
int rec_store_allow_rootfs(void);

typedef struct {
    char     name[24];
    uint64_t cams;                      /* bit c: camera c + 1's main stream records here (a redundant group: copied) */
    uint64_t sub;                       /* bit c: its sub-stream, the same */
    uint32_t targets;                   /* bit i: rec_store_targets' i */
    int      redundant;
    int      ready, total;              /* targets writing, of all */
    uint64_t size_bytes, used_bytes, oldest_us, newest_us;
} rec_group_status_t;

int rec_store_groups(rec_group_status_t *out, int max);

typedef struct {
    int      on;                        /* a pool to record into */
    int      open;                      /* a chunk open */
    int      writing;                   /* written in the last 3 s */
    int      failed, full, dropping;
    uint64_t bytes, dropped;
    char     target[24];                /* the target it goes to */
    char     why[24];                   /* not on: its group's targets' place ("waiting for disk") */
    uint64_t pre_bytes;                 /* its pre-record buffer ... */
    unsigned pre_ms;                    /* ... and the time it covers */
} rec_stream_status_t;

void rec_store_stream(int cam, int stream, rec_stream_status_t *s);

/* The view over every target's pool, for rec_read.h's queries. */
rec_pool_t *rec_store_pool(void);

/* Take over another recorder's pool (every target that is one, or the
 * target `id`); free the chunks of `cam` (1-based, 0 all) and `stream`
 * (0 main, 1 sub, -1 both) wholly inside [from, to) on every target.
 * Done by the writer threads. */
int  rec_store_takeover(void);
int  rec_store_takeover_target(const char *id);
int  rec_store_delete(int cam, int stream, uint64_t from_us, uint64_t to_us);

/* Is a target's pool under `dir` (a mount point; "/": any)? Disk work there
 * holds recording first (rec_store_hold). */
int  rec_store_under(const char *dir);
/* The directory of the first record target that is writing (the logs and
 * snapshots go beside it when record.path is empty). 0, or -1 none. */
int  rec_store_main_dir(char *out, size_t cap);
/* The same within the group named `group` ("": main): the snapshots of
 * the channels that keep theirs on it go beside it (snap_where.h). */
int  rec_store_group_dir(const char *group, char *out, size_t cap);

/* The targets' pool directories mounted now (ours, or another
 * recorder's, or a read-only target's), in the configuration's order:
 * what else is kept on a recording disk goes beside them (models.h).
 * `writable`: recorded into (RP_READY, not a read-only target);
 * `foreign`: another recorder's pool, `host` its host name. Returns how
 * many. Any thread, cheap (no chunk table walked). */
typedef struct {
    char path[192];
    int  writable, foreign;
    char host[64];
} rec_store_dir_t;
int  rec_store_dirs(rec_store_dir_t *out, int max);

/* Every AU queued so far written and flushed (tests). 0, -1 not running. */
int  rec_store_sync(void);

#endif /* REC_STORE_H */
