/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rec_fill.h — a recording pool filled with the test clips, for the tests
 * of the store (test_rec.c), of playback (test_play.c) and of the UI's
 * playback page (test_ui.c): a clip split into access units, fed to a
 * pool as a camera's stream at chosen times, 25 pictures a second.
 * Header-only: each test is one file. */
#ifndef REC_FILL_H
#define REC_FILL_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "au_norm.h"
#include "rec_pool.h"
#include "rec_store.h"

static const char *g_data;              /* the clips' directory */

static uint8_t *load(const char *name, size_t *len)
{
    char path[600];
    snprintf(path, sizeof path, "%s/%s", g_data, name);
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "cannot open %s\n", path); exit(1); }
    fseek(f, 0, SEEK_END);
    *len = (size_t)ftell(f);
    rewind(f);
    uint8_t *b = malloc(*len);
    if (fread(b, 1, *len, f) != *len) exit(1);
    fclose(f);
    return b;
}

static double ms_since(const struct timespec *a)
{
    struct timespec b;
    clock_gettime(CLOCK_MONOTONIC, &b);
    return (b.tv_sec - a->tv_sec) * 1e3 + (b.tv_nsec - a->tv_nsec) / 1e6;
}

static void rm_rf(const char *dir)
{
    char cmd[600];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    if (system(cmd)) {}
}

/* ---- a clip as access units --------------------------------------------------- */

typedef struct {
    vg_codec_t codec;
    int        n;
    struct { const uint8_t *p; size_t len; int key; } au[4096];
    uint8_t   *buf;
} clip_t;

/* Split an Annex-B stream into access units: one starts at the first VCL
 * unit of a picture, with the units before it. */
static void clip_load(clip_t *c, const char *name, vg_codec_t codec)
{
    size_t len, pos = 0, nl;
    memset(c, 0, sizeof *c);
    c->codec = codec;
    c->buf = load(name, &len);
    const uint8_t *nal, *start = NULL;
    int vcl_seen = 0, key = 0;
    size_t prev_end = 0;
    while ((nal = au_next_nal(c->buf, len, &pos, &nl))) {
        /* back up to the start code */
        const uint8_t *sc = nal;
        while (sc > c->buf && sc[-1] == 0) --sc;
        if (sc > c->buf && sc[-1] == 1) --sc;
        while (sc > c->buf && sc[-1] == 0) --sc;
        int h265 = codec == VG_CODEC_H265;
        int type = h265 ? (nal[0] >> 1) & 0x3F : nal[0] & 0x1F;
        int vcl = h265 ? type < 32 : type >= 1 && type <= 5;
        int first = vcl && (h265 ? nal[2] & 0x80 : nal[1] & 0x80);
        if ((first || (!vcl && vcl_seen)) && vcl_seen && start) {
            c->au[c->n].p = start;
            c->au[c->n].len = (size_t)(sc - start);
            c->au[c->n].key = key;
            if (++c->n == 4096) break;
            start = NULL;
            vcl_seen = 0;
            key = 0;
        }
        if (!start) start = sc;
        if (vcl) {
            vcl_seen = 1;
            key |= h265 ? type >= 16 && type <= 21 : type == 5;
        }
        prev_end = (size_t)(nal - c->buf) + nl;
    }
    if (start && vcl_seen && c->n < 4096) {
        c->au[c->n].p = start;
        c->au[c->n].len = c->buf + prev_end - start;
        c->au[c->n].key = key;
        c->n++;
    }
}

static clip_t g_h264, g_h265;

/* Feed AU i of a clip as camera `cam`'s, at `t_us` (pts and wall alike). */
static void feed_s(rec_pool_t *p, const clip_t *c, int i, int cam, int stream, uint64_t t_us)
{
    vg_au_t au = { .codec = c->codec, .data = c->au[i % c->n].p, .len = c->au[i % c->n].len,
                   .pts_us = t_us, .key = c->au[i % c->n].key };
    rec_au_t *a = rec_au_from(cam, stream, &au, t_us, 0);
    if (!a) return;
    rec_pool_put(p, a);
    free(a);
}

static void feed(rec_pool_t *p, const clip_t *c, int i, int cam, uint64_t t_us) { feed_s(p, c, i, cam, 0, t_us); }

#define T0 1795000000000000ull            /* 2026-11-18, a Unix time in us */
#define FRAME 40000ull

/* Record `secs` seconds of camera `cam`'s stream from `t0`, 25 fps, ticking the
 * pool every second; returns the time after. */
static uint64_t record_s(rec_pool_t *p, const clip_t *c, int cam, int stream, uint64_t t0, int secs)
{
    uint64_t t = t0;
    for (int i = 0; i < secs * 25; ++i, t += FRAME) {
        feed_s(p, c, i, cam, stream, t);
        if (i % 25 == 24) rec_pool_tick(p, (time_t)(t / 1000000), t);
    }
    return t;
}

static uint64_t record(rec_pool_t *p, const clip_t *c, int cam, uint64_t t0, int secs)
{
    return record_s(p, c, cam, 0, t0, secs);
}

static rec_pool_cfg_t pool_cfg(const char *dir, unsigned chunk_mb, unsigned pool_mb)
{
    rec_pool_cfg_t c;
    memset(&c, 0, sizeof c);
    snprintf(c.path, sizeof c.path, "%s", dir);
    c.chunk_mb = chunk_mb;
    c.pool_mb = pool_mb;
    c.fragment_s = 4;
    c.flush_s = 2;
    c.index_save_s = 300;
    snprintf(c.owner, sizeof c.owner, "test");
    snprintf(c.host, sizeof c.host, "testhost");
    return c;
}

static int mount_full(rec_pool_t *p, const rec_pool_cfg_t *c)
{
    if (rec_pool_mount(p, c, (time_t)(T0 / 1000000)) < 0) return -1;
    volatile int stop = 0;
    while (rec_pool_rebuild_due(p)) rec_pool_rebuild(p, &stop);
    while (rec_pool_prealloc_due(p)) rec_pool_prealloc(p, &stop);
    return 0;
}

#endif /* REC_FILL_H */
