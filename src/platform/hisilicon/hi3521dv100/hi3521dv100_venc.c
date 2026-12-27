/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi3521dv100_venc.c — Hi3521DV100 / Hi3520DV400: drain a VENC channel (an
 * input's main stream, or its sub-stream) and hand each encoded access unit to a callback
 * (hi_cap.h's readers).
 *
 * One thread per channel: select() on HI_MPI_VENC_GetFd with a 200 ms
 * timeout (so a stop is seen quickly), then Query -> GetStream -> the
 * packs (each pu8Addr + u32Offset .. u32Len on this SDK, one address, as
 * SAMPLE_COMM_VENC_SaveH264 writes them) copied into one Annex-B access
 * unit -> callback -> ReleaseStream. Keyframes are recognised downstream
 * from the NAL types (au_norm). hi3521a_venc.c's, for this SDK (the same
 * VENC_PACK_S and calls).
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/select.h>

#include "hi_type.h"
#include "hi_comm_venc.h"
#include "mpi_venc.h"

#include "hi_cap.h"
#include "hi3521dv100_plan.h"
#include "vg_thread.h"
#include "vg_wait.h"

#define READERS    (HI3521DV100_VENC_SUB + HI3521DV100_IN_MAX)
#define SELECT_MS  200
#define AU_MAX     (4u << 20)

typedef struct {
    pthread_mutex_t lock;           /* start/stop of this reader */
    pthread_t       thr;
    int             running;
    int             fd;             /* HI_MPI_VENC_GetFd's, taken at start */
    int             discont;        /* an AU was dropped: flag the next one */
    volatile int    stop;
    hal_cap_cb      cb;
    void           *user;
    uint8_t        *buf;
    size_t          cap;
    volatile time_t last_data;
} reader_t;

static reader_t g_r[READERS] = {
    [0 ... READERS - 1] = { .lock = PTHREAD_MUTEX_INITIALIZER },
};

static void drain_one(int chn, reader_t *r)
{
    VENC_CHN_STAT_S stat;
    if (HI_MPI_VENC_Query(chn, &stat) != HI_SUCCESS || stat.u32CurPacks == 0) return;
    VENC_STREAM_S stream;
    memset(&stream, 0, sizeof stream);
    stream.pstPack = calloc(stat.u32CurPacks, sizeof(VENC_PACK_S));
    if (!stream.pstPack) return;
    stream.u32PackCount = stat.u32CurPacks;
    if (HI_MPI_VENC_GetStream(chn, &stream, 0) != HI_SUCCESS) {
        free(stream.pstPack);
        return;
    }
    size_t len = 0;
    uint64_t pts = 0;
    int whole = 1;                  /* every pack fitted */
    for (HI_U32 i = 0; i < stream.u32PackCount && whole; ++i) {
        const VENC_PACK_S *p = &stream.pstPack[i];
        if (!p->pu8Addr || p->u32Len <= p->u32Offset) continue;
        size_t n = p->u32Len - p->u32Offset;
        if (len + n > AU_MAX) {
            whole = 0;
            break;
        }
        if (len + n > r->cap) {
            size_t c = r->cap ? r->cap : 256 * 1024;
            while (c < len + n) c *= 2;
            uint8_t *b = realloc(r->buf, c);
            if (!b) {
                whole = 0;
                break;
            }
            r->buf = b;
            r->cap = c;
        }
        memcpy(r->buf + len, p->pu8Addr + p->u32Offset, n);
        len += n;
        pts = p->u64PTS;
    }
    HI_MPI_VENC_ReleaseStream(chn, &stream);
    free(stream.pstPack);
    /* A frame missing a pack is not a frame: dropped, and the next one
     * flagged, so nothing that depends on it is used before a keyframe. */
    if (!whole) {
        r->discont = 1;
        return;
    }
    if (len) {
        vg_au_t au = { .codec = VG_CODEC_H264, .data = r->buf, .len = len, .pts_us = pts, .discont = r->discont };
        r->discont = 0;
        r->last_data = vg_mono_s();
        r->cb(r->user, &au);
    }
}

static void *reader_main(void *arg)
{
    int chn = (int)(intptr_t)arg;
    vg_thread_name("venc%d", chn);
    reader_t *r = &g_r[chn];
    int fd = r->fd;
    while (!r->stop) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        struct timeval tv = { .tv_sec = 0, .tv_usec = SELECT_MS * 1000 };
        int rs = select(fd + 1, &rfds, NULL, NULL, &tv);
        if (rs < 0 && errno != EINTR) break;
        if (rs > 0) drain_one(chn, r);
    }
    return NULL;
}

int hi_cap_reader_start(int chn, hal_cap_cb cb, void *user)
{
    if (chn < 0 || chn >= READERS) return -1;
    reader_t *r = &g_r[chn];
    pthread_mutex_lock(&r->lock);
    int rc = -1;
    /* The channel's fd before the thread: no VENC channel (its bring-up
     * failed) fails the start, and the source tries again later. */
    HI_S32 fd = r->running ? 0 : HI_MPI_VENC_GetFd(chn);
    if (fd < 0) fprintf(stderr, "hi3521dv100: VENC_GetFd(%d) 0x%x\n", chn, fd);
    else if (!r->running) {
        r->fd = fd;
        r->cb = cb;
        r->user = user;
        r->stop = 0;
        r->discont = 0;
        if (pthread_create(&r->thr, NULL, reader_main, (void *)(intptr_t)chn) == 0) {
            r->running = 1;
            rc = 0;
        }
    }
    pthread_mutex_unlock(&r->lock);
    return rc;
}

void hi_cap_reader_stop(int chn)
{
    if (chn < 0 || chn >= READERS) return;
    reader_t *r = &g_r[chn];
    /* Under the lock: a stop that races a start waits for it, then joins
     * the thread it created, so the callback never outlives its source. */
    pthread_mutex_lock(&r->lock);
    if (r->running) {
        r->stop = 1;
        pthread_join(r->thr, NULL);
        r->running = 0;
        free(r->buf);
        r->buf = NULL;
        r->cap = 0;
    }
    pthread_mutex_unlock(&r->lock);
}

int hi_cap_reader_active(int chn) { return chn >= 0 && chn < READERS && vg_mono_s() - g_r[chn].last_data < 2; }

/* At once (bInstant): the next picture out of the encoder is the IDR. */
int hi_cap_force_idr(int chn) { return chn >= 0 && HI_MPI_VENC_RequestIDR(chn, HI_TRUE) == HI_SUCCESS ? 0 : -1; }
