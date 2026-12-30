/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fy_wbc.c — VO's write-back to an encoder on FY01. The two can be bound,
 * but the encoder takes only VPSS's pictures that way and drops the
 * write-back's without a word (its frame count stays 0). So a thread takes
 * each written picture and sends it: the picture's address, no copy. */
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "fy_vgs.h"
#include "mpi_venc.h"
#include "mpi_vo.h"
#include "vg_thread.h"

#define WBC      0
#define WAIT_MS  200

static pthread_t g_thr;
static int g_on, g_venc;                /* hi_zero_mpp.c starts and stops it under its lock */
static volatile int g_stop;
/* Held while the thread has a picture of the write-back's. g_down keeps
 * the thread from taking the lock again while vg_wbc_disable waits for it. */
static pthread_mutex_t g_pic = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_down;

static void *pump_main(void *arg)
{
    (void)arg;
    vg_thread_name("zero-wbc");
    int told = 0;
    while (!g_stop) {
        VIDEO_FRAME_INFO_S f;
        memset(&f, 0, sizeof f);
        int got = 0;
        pthread_mutex_lock(&g_pic);
        if (!g_down) got = FY_MPI_VO_GetWbcFrame(WBC, &f, WAIT_MS) == FY_SUCCESS;
        if (!got) {
            pthread_mutex_unlock(&g_pic);
            /* nothing written yet, or VO is down for a new output mode,
             * when it answers at once */
            nanosleep(&(struct timespec){ 0, 20 * 1000 * 1000 }, NULL);
            continue;
        }
        f.stVFrame.u32Stride[1] = f.stVFrame.u32Stride[0];      /* as in fy_vo.c */
        FY_S32 rc = FY_MPI_VENC_SendFrame(g_venc, &f, WAIT_MS);
        /* the first pictures may come before the channel is started */
        if (rc != FY_SUCCESS && ++told == 20)
            fprintf(stderr, "fy01: zero channel: the encoder refuses the write-back's pictures (0x%x)\n", rc);
        if (rc == FY_SUCCESS) told = 0;
        FY_MPI_VO_ReleaseWbcFrame(WBC, &f);
        pthread_mutex_unlock(&g_pic);
    }
    return NULL;
}

/* The write-back goes off, on a new output mode with the thread running:
 * not while the encoder still reads one of its pictures. */
FY_S32 vg_wbc_disable(int wbc)
{
    g_down = 1;
    pthread_mutex_lock(&g_pic);
    FY_S32 rc = FY_MPI_VO_DisableWbc(wbc);
    pthread_mutex_unlock(&g_pic);
    g_down = 0;
    return rc;
}

FY_S32 vg_wbc_pump_start(int venc)
{
    if (g_on) return FY_FAILURE;
    g_venc = venc;
    g_stop = 0;
    if (pthread_create(&g_thr, NULL, pump_main, NULL) != 0) return FY_FAILURE;
    g_on = 1;
    return FY_SUCCESS;
}

FY_S32 vg_wbc_pump_stop(void)
{
    if (!g_on) return FY_SUCCESS;
    g_stop = 1;
    pthread_join(g_thr, NULL);
    g_on = 0;
    return FY_SUCCESS;
}
