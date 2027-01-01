/* SPDX-License-Identifier: GPL-3.0-or-later */
/* bak_fake.h — a recording store made up for the backup tests: spans of
 * video at a constant byte rate per camera, events, a format change, and
 * an export that writes that many bytes (a byte pattern, not an MP4). */
#ifndef BAK_FAKE_H
#define BAK_FAKE_H

#include <stdint.h>

#include "bak_jobs.h"

#define FAKE_SPANS  16
#define FAKE_EVENTS 32

typedef struct {
    struct {
        int        n;
        bak_span_t s[FAKE_SPANS];       /* bytes unused: from `rate` */
        unsigned   rate;                /* bytes/s */
        uint64_t   format_at;           /* the stream changes format here (0: never) */
    } cam[BAK_CAMS + 1][2];
    int         n_ev;
    struct { int cam; bak_event_t e; } ev[FAKE_EVENTS];
    unsigned    piece_ms;               /* sleep after each piece the export writes */
    int         lapse_bad;              /* a time-lapse of this camera cannot be told (1-based) */
    int         no_faststart;
    int         fail_cam;               /* exports of this camera fail (a chunk was reused) */
    int         exports;                /* counted */
    bak_export_t last;                  /* the last one asked for */
} bak_fake_t;

/* The source over `f` (which must outlive it). */
bak_src_t bak_fake_src(bak_fake_t *f);

/* The bytes [from, to) of a camera's stream hold. */
uint64_t bak_fake_bytes(const bak_fake_t *f, int cam, int stream, uint64_t from, uint64_t to);

#endif /* BAK_FAKE_H */
