/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nas_up.h — uploads to the FTP shares (vigil.yaml's nas entries of type
 * ftp; docs/recording.md, "Uploads to FTP").
 *
 * The boards have no FTP filesystem (and no FUSE), so an FTP server is
 * not a disk to record onto: it is where copies go. What goes is each
 * share's choice, per channel and kind of event (the schedule's,
 * rec_sched.h's SCHED_EV_*), for video and snapshots apart
 * (video_cameras/video_events, snapshot_cameras/snapshot_events):
 *
 *   snapshots    each one saved (snapshot.c) of a channel the share takes,
 *                when its kind is one the share takes (nas_up_snap_kind:
 *                the Snapshot week's interval pictures continuous, an
 *                event's pictures that event's kind; one taken by hand
 *                always): the file read from the snapshot directory when
 *                its turn comes.
 *   event clips  when a camera's events have ended and record.post_s gone
 *                by, the MP4 of record.pre_s before they began to
 *                record.post_s after they ended (one event running into
 *                the next is one clip; one that goes on is cut every
 *                NAS_UP_CLIP_MAX s), to the shares that take the channel
 *                and one of the kinds in it: motion, AI (what the camera
 *                recognised), alarm (its alarm input or another alarm it
 *                raises, or an alarm rule's record action, nas_up_alarm).
 *   continuous   the recording itself, cut on the clock every
 *                record.block_min minutes (record.block time; else
 *                NAS_UP_SEG_MIN) from local midnight, each piece sent
 *                once it has ended, for the channels with a camera.
 * Clips are read from the recording store (bak_src_t, as a backup reads
 * it) straight into the data connection, so a clip is never held in
 * memory or written to a disk; nothing recorded then, no file.
 *
 * Remote names (local time):
 *   <path>/chNN/YYYY-MM-DD/HHMMSS-mmm_<why>.jpg       a snapshot
 *   <path>/chNN/YYYY-MM-DD/HHMMSS-HHMMSS_<why>.mp4    a clip
 * <why> is the snapshot's kind ("manual", "motion"), the event that began
 * the clip (the first of a kind the share takes), or "continuous".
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

#define NAS_UP_QUEUE    64          /* room for a continuous clip of every channel, twice */
#define NAS_UP_TRIES    5
#define NAS_UP_CLIP_MAX 600         /* s: a longer event is cut into clips this long */
#define NAS_UP_SEG_MIN  60          /* min: a continuous clip, the recording's blocks not by time */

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
 * `ms` for `kind`: queued for every share that takes that channel's
 * snapshots of that kind. How many shares. */
int nas_up_snapshot(int ch, const char *local, time_t t, int ms, const char *kind);
/* The SCHED_EV_* kind of a snapshot of `kind` ("schedule": continuous;
 * an event's name: its kind, "plate" AI, an alarm rule's other sources
 * alarm); 0 for one taken by hand ("manual", "playback"). */
unsigned nas_up_snap_kind(const char *kind);

/* A recording of channel `ch` (1-based) from `from` to `to` (wall clock
 * s) of kinds `kinds` (SCHED_EV_*), named after `kind`: queued for every
 * share that takes that channel's video of one of those kinds. How many
 * shares. */
int nas_up_event(int ch, time_t from, time_t to, unsigned kinds, const char *kind);

/* An alarm rule's record action (alarm.h): channel `ch` (0-based)
 * recorded from `t` until `until`, an alarm clip. */
void nas_up_alarm(int ch, time_t t, time_t until);
/* The same for an alarm rule's FTP upload: the clip also to share
 * `share`, whatever that share's own choice of channels and events. */
void nas_up_alarm_share(int ch, time_t t, time_t until, const char *share);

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
/* For the tests: a camera event's edge (cam_events' subscriber's), and
 * the clock that closes the clips and cuts the continuous ones (the
 * worker calls it every second, unless nas_up_manual_clock(1)). */
void nas_up_manual_clock(int on);
void nas_up_detection(int ch, unsigned type, unsigned held, time_t t);
void nas_up_tick(time_t now);
/* For the tests: wait until nothing is queued or being sent (at most
 * `ms`). 0 when idle. */
int  nas_up_idle_wait(int ms);

#endif /* NAS_UP_H */
