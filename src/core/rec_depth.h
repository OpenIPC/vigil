/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rec_depth.h — how many days of video the disks keep at the rate the
 * cameras send now: Disk Manager's Estimated depth and the API's
 * record/depth (docs/recording.md, "Estimated depth").
 *
 * Each recorded stream's incoming rate (its long average, channel.h) is
 * taken as recorded all the time; a group's days are the size of its
 * pools, made whole, over what its cameras take of it a day. Quotas and the sub-streams' share are not counted: they share out the
 * same days, they do not add any. */
#ifndef REC_DEPTH_H
#define REC_DEPTH_H

#include <stdint.h>

#include "rec_store.h"

typedef struct {
    int      ch;                        /* 1-based channel */
    char     name[32];
    int      rec[REC_STREAMS];          /* recording of the stream asked for ([0] main, [1] sub) */
    unsigned kbps[REC_STREAMS];         /* its incoming rate, kbit/s; 0: not coming now */
    uint64_t bytes_day;                 /* its recorded streams, a day (rec_depth_calc) */
} rec_depth_ch_t;

typedef struct {
    char     name[24];
    int      redundant;                 /* holds a copy of its cameras */
    uint64_t cams;                      /* bit c: channel c + 1's main stream records here */
    uint64_t sub;                       /* bit c: its sub-stream records here (the store's choice:
                                         * its own group, else beside the main stream) */
    uint64_t size;                      /* its pools' bytes, made whole; 0: none ready */
    uint64_t bytes_day;                 /* its cameras' recorded streams, a day */
    double   days;                      /* size / bytes_day; 0: not known */
} rec_depth_grp_t;

typedef struct {
    int             n_ch;
    rec_depth_ch_t  ch[REC_CAMS];
    int             n_groups;
    rec_depth_grp_t g[REC_GROUPS];
    uint64_t        bytes_day;          /* every channel's */
} rec_depth_t;

/* From ch[] (rec, kbps) and g[] (cams, size): the rest. Pure. */
void rec_depth_calc(rec_depth_t *d);

/* All of it now: the channels' status, the store's groups and targets,
 * the configuration. Any thread. */
void rec_depth_now(rec_depth_t *d);

#endif /* REC_DEPTH_H */
