/* SPDX-License-Identifier: GPL-3.0-or-later */
/* bak_jobs.h — copying recordings off the recorder (docs/recording.md,
 * "Export"; docs/ui.md, "Backup"): a queue of jobs run by one thread of
 * vigild, each writing MP4 files into a directory on a USB disk or a
 * network share.
 *
 * The recordings come from a source (bak_src_t): the recording store's
 * queries and its export (rec_read.h, adapted in bak_rec.c), or a fake in
 * the tests. A job is a list of ranges (camera, stream, from, to); the
 * thread plans them into files and writes one after the other:
 *
 *   plan     the recorded spans inside each range (with `events`, only
 *            the windows around those events: pre_s before, post_s
 *            after), one file per run of spans of the same segment
 *            (record.block; the source's `seg_us`) with no other
 *            recorded video between them (gaps kept on the clock or
 *            removed), or one file per span (BAK_GAPS_SPLIT): each
 *            segment a file of its own at least.
 *   split    a file larger than `split_bytes` (vfat: under 4 GiB) is cut
 *            at a fragment where the source says, and so is one whose
 *            stream changes format inside it (the export stops there).
 *   write    <dir>/<name>.part, renamed to <name> once complete and
 *            synced; a file that fails or is cancelled is removed.
 *            CAM<n>_<name>_<YYYYmmdd-HHMMSS>-<HHMMSS>.mp4 (local time;
 *            "_sub" for the sub-stream; "_2" when the name is taken).
 *
 * Recording goes first: the job's bytes are paced to `rate` (bytes/s),
 * the `pace` hook may hold it back while the recording writer is busy,
 * and what was written leaves the page cache every few MiB (the boards
 * have ~84 MB of RAM). Cancelling stops at the next write. Leaving the
 * page or the API client changes nothing: jobs belong to vigild.
 *
 * Times are UTC microseconds; cameras 1-based; streams 0 main, 1 sub.
 * Thread-safe; nothing here blocks on the disk except the worker.
 */
#ifndef BAK_JOBS_H
#define BAK_JOBS_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define BAK_CAMS        36              /* = REC_CAMS */
#define BAK_ITEMS_MAX   256             /* ranges in one request */
#define BAK_JOBS        16              /* jobs remembered (queued, running and finished) */
#define BAK_QUEUE_MAX   8               /* queued or running at once */
#define BAK_FILES_MAX   4096            /* files one job may make */
#define BAK_FAT_SPLIT   (4096ull * 1024 * 1024 - 64ull * 1024 * 1024)   /* vfat: under 4 GiB, with room */
#define BAK_RATE_DEFAULT (12u * 1024 * 1024)
#define BAK_DIR         "vigil-backup"  /* under the destination's mount point */

enum { BAK_LAYOUT_FRAG, BAK_LAYOUT_FASTSTART };
enum { BAK_GAPS_KEEP, BAK_GAPS_REMOVE, BAK_GAPS_SPLIT };
enum { BAK_QUEUED, BAK_RUNNING, BAK_DONE, BAK_FAILED, BAK_CANCELLED };
enum { BAK_F_WAITING, BAK_F_WRITING, BAK_F_DONE, BAK_F_FAILED, BAK_F_EMPTY };

/* Event types, the recording store's (REC_EV_*: 1 motion .. 11 disk, 12
 * plate, 13 animal); as bits in masks: 1u << type. */
#define BAK_EV_TYPES 15
extern const char *const bak_event_names[BAK_EV_TYPES];     /* [0] "" */
unsigned bak_event_bit(const char *name);                   /* 0: none */

/* ---- the source ------------------------------------------------------------------------- */

typedef struct {
    uint64_t from_us, to_us;
    uint64_t bytes;                     /* an estimate (the chunk table's) */
    uint64_t seg_us;                    /* the segment it is (its start, record.block); 0: each span its own */
    int      event;                     /* recorded for an event; 0 all the time */
    unsigned events;                    /* the event types during it (bits), when the source knows */
} bak_span_t;

typedef struct {
    uint64_t at_us;
    uint32_t dur_ms;
    int      type;
} bak_event_t;

/* Where an export's bytes go: 0 to go on, -1 to stop. */
typedef int (*bak_sink_fn)(void *user, const void *data, size_t len);

enum { BAK_EFAIL = -1, BAK_ESTOP = -2, BAK_ENOTSUP = -3 };

typedef struct {
    int      cam, stream;
    uint64_t from_us, to_us;
    int      layout, gaps;              /* gaps: BAK_GAPS_KEEP or _REMOVE */
    int      cont;                      /* from is where the file before it ended (a cut, a format
                                           change): start at the fragment starting there, not at
                                           the one holding it */
    /* A time-lapse (lapse.h) of the range instead: this many times
     * faster (0: no), only the hours [day_a, day_b) of each day (minutes;
     * the same: all), the file at most `max_bytes` (0: no limit; *end_us
     * is where the rest starts). */
    double   lapse;
    int      day_a, day_b;
    uint64_t max_bytes;
    unsigned fps;                       /* bak_lapse_t's, so that each file of several is as they all are; 0: none said */
} bak_export_t;

typedef struct {
    double   recorded_s;                /* what there is to show */
    double   speed, slowest;            /* as it is made; the slowest there is here */
    double   length_s;
    uint64_t bytes;                     /* an estimate */
    int      files;
    unsigned fps;
} bak_lapse_t;

typedef struct {
    void *user;
    int   faststart;                    /* BAK_LAYOUT_FASTSTART can be made */
    /* Days of `year`-`month` (local) with video: bit d-1 for day d. 0 or -1. */
    int (*days)(void *user, int cam, int stream, int year, int month, uint32_t *mask);
    /* The recorded spans inside [from, to), in time order, *out malloc'ed;
     * how many, or -1. The recording store's are its segments. */
    int (*spans)(void *user, int cam, int stream, uint64_t from, uint64_t to, bak_span_t **out);
    /* Events of `types` (a mask; 0 any) starting in [from, to), oldest first. */
    int (*events)(void *user, int cam, unsigned types, uint64_t from, uint64_t to, bak_event_t **out);
    /* Where to end a file starting at `from` so that it holds at most
     * `max` bytes: a fragment's start, after `from`, or `to` when all of
     * it fits. 0, or -1. */
    int (*cut)(void *user, int cam, int stream, uint64_t from, uint64_t to, uint64_t max, uint64_t *cut_us);
    /* Write the range as one MP4. 0 with *end_us where the file ends (`to`,
     * or earlier where the stream changed format: the rest follows in
     * another file), or BAK_EFAIL / BAK_ESTOP (the sink stopped) /
     * BAK_ENOTSUP (that layout cannot be made yet), with `err`. */
    int (*export_mp4)(void *user, const bak_export_t *x, bak_sink_fn fn, void *sink_user, uint64_t *end_us,
                      char *err, size_t cap);
    /* What a time-lapse would be (x->lapse times faster, or 0 and as fast
     * as makes it `length_s` long). 0, or -1 with `err`. NULL: none can be
     * made. */
    int (*lapse)(void *user, const bak_export_t *x, double length_s, bak_lapse_t *out, char *err, size_t cap);
} bak_src_t;

/* ---- searching ---------------------------------------------------------------------------- */

typedef struct {
    int      cam, stream;
    uint64_t from_us, to_us;
    uint64_t bytes;                     /* estimate */
    unsigned events;                    /* the event types inside (an events search: those asked for) */
    uint64_t seg_us;                    /* the segment it is part of (bak_span_t) */
    int      event;                     /* that segment recorded for an event; 0 all the time */
} bak_row_t;

typedef struct {
    uint64_t cams;                      /* bit cam-1 */
    int      stream;
    uint64_t from_us, to_us;
    unsigned events;                    /* 0: every recording; else these types' windows */
    unsigned pre_s, post_s;             /* around each event */
} bak_query_t;

/* What a search finds: camera by camera, in time order (*out malloc'ed).
 * How many, or -1 when there is no source. */
int bak_search(const bak_query_t *q, bak_row_t **out);
/* Days of a month with video on any of `cams`. 0, or -1. */
int bak_days(uint64_t cams, int stream, int year, int month, uint32_t *mask);

/* ---- jobs ----------------------------------------------------------------------------------- */

typedef struct {
    int      cam, stream;
    uint64_t from_us, to_us;
} bak_item_t;

typedef struct {
    bak_item_t items[BAK_ITEMS_MAX];
    int        n;
    unsigned   events, pre_s, post_s;   /* as bak_query_t */
    int        layout, gaps;
    char       names[BAK_CAMS][32];     /* the cameras' names, for the files' ("" none) */
    char       dir[256];                /* made if missing (one level) */
    char       dest[32];                /* which destination, for the status ("sdb1", "nas") */
    char       label[64];               /* how to call it ("SanDisk Ultra (USB)") */
    uint64_t   split_bytes;             /* 0: no limit */
    unsigned   rate;                    /* bytes/s; 0 BAK_RATE_DEFAULT */
    int        eject;                   /* unmount when done (bak_cfg_t.done does it) */
    char       user[32];                /* who asked */
    /* A time-lapse of each range: `lapse` times faster, or `lapse_s` long
     * (both 0: copies), of the hours [day_a, day_b) (bak_export_t). */
    double     lapse, lapse_s;
    int        day_a, day_b;
} bak_req_t;

typedef struct {
    unsigned id;
    int      state;                     /* BAK_QUEUED .. BAK_CANCELLED */
    char     dest[32], label[64], dir[256], user[32];
    int      layout, gaps, eject;
    unsigned events;
    uint64_t from_us, to_us;            /* the whole request */
    uint64_t cams;                      /* bits */
    int      planned;                   /* the files are known */
    int      n_files, files_done, files_failed, cur;    /* cur: the file being written, -1 */
    uint64_t total_bytes, done_bytes;   /* estimate (exact for the files done), written */
    uint64_t cur_bytes, cur_est;
    unsigned bps;                       /* lately */
    long     eta;                       /* s; -1 unknown */
    int      held;                      /* waiting for recording (pace) */
    int      ejected;                   /* unmounted: safe to remove */
    time_t   created, started, finished;
    char     msg[200];
} bak_job_t;

typedef struct {
    int      cam, stream;
    uint64_t from_us, to_us;
    uint64_t est, bytes;
    int      state;                     /* BAK_F_* */
    int      cont;                      /* follows the file before it (bak_export_t.cont) */
    double   lapse;                     /* a time-lapse, this many times faster; 0: a copy */
    unsigned fps;                       /* ... at this many pictures a second */
    char     name[96];
} bak_file_t;

typedef struct {
    bak_src_t src;                      /* none (NULL spans): bak_set_source's */
    /* On the worker as it starts (I/O priority). NULL: nothing. */
    void (*thread_init)(void *user);
    /* Before each write: milliseconds to hold back (recording is busy), 0 go on. */
    unsigned (*pace)(void *user);
    /* A job ended (any end), on the worker: eject, events. It may set
     * `ejected` and replace `msg`. */
    void (*done)(bak_job_t *j, void *user);
    /* As a job starts: 0, or -1 with `why` when its place may not be
     * written now (recording took it since it was queued). NULL: any. */
    int (*check)(const char *dir, char *why, size_t cap, void *user);
    /* Free bytes under `dir` (tests); NULL: statvfs. */
    long long (*avail)(const char *dir, void *user);
    /* The writes (tests: a full disk); NULL: write(2). */
    long (*write)(int fd, const void *buf, size_t len, void *user);
    void *user;
} bak_cfg_t;

/* Start the worker. 0, or -1. bak_stop cancels what runs (waiting 2 s at
 * most for a write under way) and forgets every job. */
int  bak_start(const bak_cfg_t *cfg);
void bak_stop(void);
/* Replace the source (the store came up, the tests). */
void bak_set_source(const bak_src_t *src);
int  bak_have_source(void);
/* What a time-lapse would be (bak_src_t.lapse); reads the disk. */
int  bak_lapse(const bak_export_t *x, double length_s, bak_lapse_t *out, char *err, size_t cap);
int  bak_faststart(void);                   /* the source makes classic MP4 */

/* Queue a job. Its id (> 0), or -1 with `err` (nothing to back up, a bad
 * value, the queue is full, the directory cannot be made). */
int  bak_submit(const bak_req_t *r, char *err, size_t cap);
/* Cancel a queued or running job. 0, or -1 when it is not queued or running. */
int  bak_cancel(unsigned id);
/* Forget a finished job. 0, or -1. */
int  bak_forget(unsigned id);
/* The jobs remembered, newest first. How many. */
int  bak_jobs(bak_job_t *out, int max);
/* One job (0), and up to `max` of its files from `first` (*n_files: how many
 * were copied); -1 when it is not remembered. */
int  bak_job(unsigned id, bak_job_t *out, bak_file_t *files, int first, int max, int *n_files);
/* Is a queued or running job writing under `dir` (a mount point)? */
int  bak_busy(const char *dir);

/* The file name of a part: CAM3_Gate_20261128-140000-141500.mp4. */
void bak_file_name(int cam, const char *cam_name, int stream, uint64_t from_us, uint64_t to_us, char *out,
                   size_t cap);

const char *bak_state_name(int state);      /* "queued", "running", "done", "failed", "cancelled" */
const char *bak_layout_name(int layout);    /* "frag", "faststart" */
const char *bak_gaps_name(int gaps);        /* "keep", "remove", "split" */
int bak_layout_parse(const char *s);        /* -1 */
int bak_gaps_parse(const char *s);          /* -1 */

#endif /* BAK_JOBS_H */
