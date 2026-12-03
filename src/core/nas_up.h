/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nas_up.h — uploads to the FTP shares (vigil.yaml's nas entries of type
 * ftp; docs/recording.md, "Uploads to FTP").
 *
 * The boards have no FTP filesystem (and no FUSE), so an FTP server is
 * not a disk to record onto: it is where copies go. What goes:
 *
 *   snapshots    each one saved (snapshot.c), to the shares with
 *                upload_snapshots: the file read from the snapshot
 *                directory when its turn comes.
 *   event clips  when a camera's detection has ended and record.post_s
 *                gone by, the MP4 of record.pre_s before it began to
 *                record.post_s after it ended (one detection running into
 *                the next is one clip; a detection that goes on is cut
 *                every NAS_UP_CLIP_MAX s), to the shares with
 *                upload_events: read from the recording store (bak_src_t,
 *                as a backup reads it) straight into the data connection,
 *                so a clip is never held in memory or written to a disk.
 *
 * Remote names (local time):
 *   <path>/chNN/YYYY-MM-DD/HHMMSS-mmm_<why>.jpg       a snapshot
 *   <path>/chNN/YYYY-MM-DD/HHMMSS-HHMMSS_<why>.mp4    an event clip
 * <why> is the snapshot's kind ("manual", "motion") or the detection that
 * began the clip.
 *
 * One thread does the uploads, one share's session at a time, from a
 * bounded queue (NAS_UP_QUEUE; full, the oldest goes): nothing here
 * blocks recording, the UI or the API. A server that cannot be reached
 * or will not log in holds that share's files, tried again after 5 s,
 * 15 s, 45 s, ... at most 5 min; a file the server refuses is tried
 * NAS_UP_TRIES times, 5 s, 10 s, 15 s ... apart. A snapshot deleted meanwhile, or a clip whose
 * recording the ring took, is left out.
 *
 * Any thread may call these.
 */
#ifndef NAS_UP_H
#define NAS_UP_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "bak_jobs.h"
#include "config.h"

#define NAS_UP_QUEUE    32
#define NAS_UP_TRIES    5
#define NAS_UP_CLIP_MAX 600         /* s: a longer detection is cut into clips this long */

typedef struct {
    char     name[CONFIG_NAS_NAME_MAX + 1];
    int      connected;             /* the last session logged in and has not failed since */
    int      fails;                 /* sessions in a row that could not connect or log in */
    time_t   last_try;              /* the last session's start; 0 none yet */
    time_t   last_ok;               /* the last file uploaded; 0 none yet */
    char     last_file[96];         /* its remote name */
    char     error[160];            /* the last failure ("" none since the last success) */
    int      queued;                /* files waiting */
    unsigned done, dropped;         /* since vigild started */
} nas_up_state_t;

/* The worker, reading event clips from `src` (bak_rec_source(); NULL: no
 * clips). Subscribes to the camera events. 0, or -1. */
int  nas_up_start(const bak_src_t *src);
void nas_up_stop(void);

/* The shares and record.pre_s / post_s in force. Files queued for a share
 * no longer there (or no longer FTP) are dropped. */
void nas_up_apply(const vigil_config_t *c);

/* Queue `local` to be uploaded to share `share` as `remote` (relative to
 * the share's path: "ch01/2026-12-03/x.jpg"; its folders are made);
 * `del_after`: `local` removed once uploaded or given up. 0, or -1 (no
 * such FTP share). */
int nas_up_file(const char *share, const char *local, const char *remote, int del_after);

/* Queue the recording of camera `cam` (1-based), `stream` (0 main, 1 sub)
 * from `from_us` to `to_us` (UTC µs) as one MP4 `remote`. 0, or -1. */
int nas_up_clip(const char *share, int cam, int stream, uint64_t from_us, uint64_t to_us, const char *remote);

/* A snapshot saved as `local` for channel `ch` (1-based), taken at `t` +
 * `ms` for `kind`: queued for every share with upload_snapshots. How many
 * shares. */
int nas_up_snapshot(int ch, const char *local, time_t t, int ms, const char *kind);

/* An event recording of channel `ch` (1-based) from `from` to `to` (wall
 * clock s), begun by `kind`: queued for every share with upload_events.
 * The worker calls it as detections end; how many shares. */
int nas_up_event(int ch, time_t from, time_t to, const char *kind);

/* The remote names above, relative to the share's path. 0, or -1. */
int nas_up_snap_name(char *out, size_t cap, int ch, time_t t, int ms, const char *kind);
int nas_up_clip_name(char *out, size_t cap, int ch, time_t from, time_t to, const char *kind);

/* Share `name`'s state. 0, or -1 when it is not an FTP share in force. */
int nas_up_status(const char *name, nas_up_state_t *out);

/* Log in to `n`, make its path, write a small file there and delete it.
 * 0 when all of it worked, -1 otherwise; `msg` says how far it got. */
int nas_up_test(const config_nas_t *n, char *msg, size_t cap);

/* For the tests: the first retry's wait (s; 5) and how long after a
 * detection's post the clip waits for the recording to reach the store
 * (s; 5). */
void nas_up_set_timing(int retry_s, int settle_s);
/* For the tests: a detection edge (cam_events' subscriber's), and the
 * clock that closes the clips (the worker calls it every second). */
void nas_up_detection(int ch, unsigned type, unsigned held, time_t t);
void nas_up_tick(time_t now);
/* For the tests: wait until nothing is queued or being sent (at most
 * `ms`). 0 when idle. */
int  nas_up_idle_wait(int ms);

#endif /* NAS_UP_H */
