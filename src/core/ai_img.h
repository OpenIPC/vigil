/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ai_img.h — the pictures the cameras send with their AI detections
 * (ai_push.h: the whole frame and the target, a car and its plate), kept
 * with what they say in the images share of the recording disk
 * (docs/recording.md, "Event images").
 *
 * Where: vigil-images beside the recording directory, on its disk, as
 * the logs are (/mnt/sda1/rec -> /mnt/sda1/vigil-images; inside it when
 * its parent is another filesystem: a share's mount point); with several
 * targets, beside the first one recording. Never on the flash or a RAM
 * disk (rec_place.h).
 *
 *   vigil-images/
 *     days                  "#vigil-images 1", then a line per day kept:
 *                           "YYYYMMDD <bytes> <records>"; rewritten whole
 *     2026/11/29/
 *       index               a line per detection, appended (below)
 *       pics                the day's pictures, appended: each detection's
 *                           frame, then its target, where its line says;
 *       pics.1, pics.2 ...  the next packs, each a sixteenth of the room
 *                           (1 to 64 MiB)
 *       000012-f.jpg        (days written before the pack: detection 12's
 *       000012-t.jpg         frame and target, a file each)
 *
 * An index line, tab-separated: seq, time (Unix ms), camera (1-based),
 * kind (ai_kind_name), pictures (AI_PIC_* bits), the frame's and the
 * target's bytes, width and height (each), the box (x y w h, in the
 * frame's pixels), confidence, plate colour, object id, plate, the
 * camera's word for it, the unconfirmed mark, the frame's offset in the
 * pack plus the pack's number << 40 (-1 or none: a file each), the plate's
 * own picture's bytes, width and height (0 or none: none). A torn last line (a power cut) has no
 * newline and is not read; the pictures are written before their line,
 * so a cut leaves at most bytes in the pack no line points to. A file a
 * picture would cost thousands of inodes a day (a plate camera's 17,000)
 * and on exFAT a cluster each; packs are a few files a day. A detection's id is its day and seq,
 * YYYYMMDD * 1000000 + seq, so it leads to its file without listing a
 * directory.
 *
 * Room: record.images_pct of the disk (1 % by default; 0: none kept),
 * which a pool made or grown on that disk leaves free (rec_pool.h's
 * images_pct). An older pool is not made smaller: the share is what is
 * free beside it, and the status says so. When the pictures would take
 * more, the oldest pack goes, whichever day's, today's too; a day with
 * its last one. The lines of a pack gone stay with their day, without
 * pictures.
 *
 * The camera's connection hands a detection to ai_img_report (any
 * thread): its plate to plate.h, its kind to cam_events.h, its pictures
 * queued for the writer thread here, which owns the files. Readers (the
 * API, the screen) read the index files themselves.
 */
#ifndef AI_IMG_H
#define AI_IMG_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "ai_push.h"

#define AI_IMG_DIR      "vigil-images"
#define AI_IMG_DAYS_MAX 4000
#define AI_IMG_QUEUE    16
#define AI_IMG_QUEUE_MB 24

typedef struct {
    uint64_t  id;                       /* YYYYMMDD * 1000000 + seq */
    int64_t   time_ms;                  /* wall clock */
    int       cam;                      /* 1-based */
    ai_kind_t kind;
    int       pics;                     /* AI_PIC_* kept */
    uint32_t  full_len, target_len, plate_len;
    int       full_w, full_h, target_w, target_h, plate_w, plate_h;
    ai_box_t  box;
    int       conf, color;              /* -1 not said */
    int       unconfirmed;              /* a plate: the camera's unconfirmed guess */
    int64_t   pack_off;                 /* the frame in the day's pack (its number << 40), the target after it, then the plate; -1 a file each */
    char      object[AI_TEXT], plate[AI_TEXT], detect[AI_DETECT];
} ai_img_rec_t;

/* The REC_EV_* type a detection of kind `k` is in the event log. */
int ai_img_rec_type(ai_kind_t k);

/* The day (YYYYMMDD, local) of `time_ms`, and an id's day and seq. */
int ai_img_day_of(int64_t time_ms);
int ai_img_id_day(uint64_t id);
int ai_img_id_seq(uint64_t id);

/* ---- the files (any thread) --------------------------------------------------------------- */

/* Where the images go for recording directory `rec_path`: 0 with `out`
 * when that is on a disk now, else -1. */
int ai_img_dir(const char *rec_path, int allow_rootfs, char *out, size_t cap);

/* Day `ymd`'s detections under `root`, in the order kept: how many (0
 * none that day), *out malloc'd (the caller's), or -1. */
int ai_img_day_read(const char *root, int ymd, ai_img_rec_t **out);
/* Detection `id`. 0, or -1 (errno ENOENT). */
int ai_img_get(const char *root, uint64_t id, ai_img_rec_t *r);
/* Its picture's file, for a day written before the pack (pic
 * AI_PIC_FULL or AI_PIC_TARGET). 0, or -1. */
int ai_img_path(const char *root, uint64_t id, int pic, char *out, size_t cap);
/* Detection `r`'s picture `pic` (AI_PIC_FULL, _TARGET, _PLATE), from the
 * day's pack or its own file: 0 with *out (malloc'd) and *len, or -1
 * (not kept, gone with its day, unreadable). Any thread. */
int ai_img_read(const char *root, const ai_img_rec_t *r, int pic, uint8_t **out, size_t *len);
/* ... by id (its day's index read for it). */
int ai_img_read_id(const char *root, uint64_t id, int pic, uint8_t **out, size_t *len);

/* Of a sorted-by-time list, the detection of camera `cam`, kind `k`
 * nearest after `t_ms - 2 s` and within `window_ms` of it, whose plate
 * (plate_norm's form) is `plate` when that is given. Its index, or -1. */
int ai_img_match(const ai_img_rec_t *r, int n, int cam, ai_kind_t k, int64_t t_ms, int64_t window_ms,
                 const char *plate);

/* ---- the store (the writer's; the tests drive it directly) --------------------------------- */

typedef struct {
    int      ymd;
    uint64_t bytes;
    uint32_t n;
} ai_img_day_t;

typedef struct {
    char          root[256];
    ai_img_day_t *days;                 /* oldest first */
    int           n_days, cap_days;
    uint64_t      used;
    int           dirty;                /* days not written since a change */
    int64_t       saved_ms;
    unsigned      days_gone, packs_gone;    /* days, and packs of a day that stays, removed for room since open */
    int           pack_ymd, pack;       /* the day written into (0: to be looked at) and its pack */
    uint64_t      pack_len;
    uint64_t      pack_max;             /* a pack's size; 0 by the room. Tests set it */
    /* The disk's files (inodes), all and those left; NULL: statvfs. The
     * pictures are small: a disk made with few inodes (an ext4 with an
     * inode per 4 MiB) runs out of files long before bytes. Tests set it. */
    int         (*files)(const char *root, uint64_t *total, uint64_t *avail);
} ai_img_store_t;

/* Whether a disk of `total` files with `avail` left is short of them for
 * a detection's (`need` files): it keeps AI_IMG_FILES_PCT % of its files
 * (AI_IMG_FILES_MIN at least) for the rest (the recordings' index, the
 * activity grids, the thumbnails, logs). A disk that does not count its
 * files (total 0) never is. */
#define AI_IMG_FILES_PCT 2
#define AI_IMG_FILES_MIN 256
int  ai_img_files_short(uint64_t total, uint64_t avail, unsigned need);

/* Open (creating) `root`: its days from the days file (rebuilt from the
 * directories when there is none), the newest day counted again from its
 * index. 0, or -1 with `err`. */
int  ai_img_open(ai_img_store_t *s, const char *root, char *err, size_t cap);
/* Write the days file and forget. */
void ai_img_close(ai_img_store_t *s);
/* Keep a detection (r->time_ms, cam, kind, ... set; id, pics and the
 * lengths filled here) with its pictures (NULL or 0 length: none), the
 * oldest packs removed first while the store would pass `limit` bytes, the
 * oldest days (not this one) while the disk is short of files
 * (ai_img_files_short). 0, or -1 with `err` (errno ENOSPC: no room). */
int  ai_img_put(ai_img_store_t *s, ai_img_rec_t *r, const void *full, size_t full_len, const void *target,
                size_t target_len, const void *plate, size_t plate_len, uint64_t limit, int64_t now_ms, char *err, size_t cap);
/* The days file now when it changed (and `force`, or a minute since). */
void ai_img_save(ai_img_store_t *s, int force, int64_t now_ms);

/* What the pictures may still take of a disk with `bfree` bytes free, of
 * which `avail` are anyone's: what is beside rec_pool's reserve, or half
 * of it where the filesystem itself holds back as much (ext4's 5 % for
 * root): the disk is far from full then. */
uint64_t ai_img_room(uint64_t total, uint64_t bfree, uint64_t avail);

/* How much the share may take on `root`'s disk: `pct` of it, at most
 * what is free there beside the reserve (rec_pool's) and what the
 * pictures hold already. *share (may be NULL): the whole share. */
uint64_t ai_img_limit(const char *root, int pct, uint64_t used, uint64_t *share);

/* Whether "only `limit` of the share's `share` free beside the pool" is
 * worth logging again after it was told with `told_limit` and
 * `told_share` (0: not told): the share changed (images_pct, or the disk
 * did), or the room moved by a tenth or more; the free space moves by a
 * MiB from one look to the next, and those are not. */
int ai_img_retell(uint64_t told_limit, uint64_t told_share, uint64_t limit, uint64_t share);

/* ---- the running vigild ------------------------------------------------------------------- */

typedef struct {
    int      pct;                       /* record.images_pct */
    int      ready;                     /* a store open */
    char     root[256];                 /* where; "" none */
    char     why[160];                  /* not ready: why; ready: a note ("" none) */
    uint64_t share, limit, used;        /* bytes: pct of the disk, what may be taken, what is */
    unsigned days, records;
    int      oldest_day, newest_day;    /* YYYYMMDD; 0 none */
    unsigned kept, dropped;             /* detections kept, pictures not kept (no room, no disk, busy) */
} ai_img_status_t;

/* The writer thread (and its look for the disk every few seconds). 0, or -1. */
int  ai_img_start(void);
void ai_img_stop(void);

/* A detection of channel `ch` (0-based) with its pictures: the plate
 * reported (plate.h) or the kind (cam_events.h), the pictures queued for
 * the writer unless the same detection's were kept moments ago. Any
 * thread; it does not wait. */
void ai_img_report(int ch, const ai_shot_t *shot);

/* A detection's pictures kept, its event reported elsewhere: the
 * recorder's own (recdet.h: a face with its frame and crop). The
 * pictures queued for the writer; any thread, it does not wait. */
void ai_img_keep(int ch, const ai_shot_t *shot);

/* Those told of each detection ai_img_report has, before it is kept (the
 * NETIP server's pushes): `fn` on the reporting thread, quick, its
 * pointers the shot's for the call only. An id (>= 0), or -1 when
 * AI_SHOT_SUBS are taken; after unsubscribe returns, `fn` is not running
 * and is not called again. */
#define AI_SHOT_SUBS 4
typedef void (*ai_shot_sub_fn)(void *user, int ch, const ai_shot_t *shot);
int  ai_shot_subscribe(ai_shot_sub_fn fn, void *user);
void ai_shot_unsubscribe(int id);

/* Where the pictures are now: 0 with `out`, or -1 (none kept: no disk,
 * record.images_pct 0). */
int  ai_img_root(char *out, size_t cap);
void ai_img_status(ai_img_status_t *st);

/* Tests: keep the pictures in `root` (NULL: back to the settings) at most
 * `limit` bytes (0: by images_pct). */
void ai_img_force(const char *root, uint64_t limit);

#endif /* AI_IMG_H */
