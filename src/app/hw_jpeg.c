/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hw_jpeg.c — the platform's JPEG encoder, shared (hw_jpeg.h). */
#include <pthread.h>
#include <stdlib.h>

#include "hal_zero.h"
#include "hw_jpeg.h"
#include "log.h"

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int             g_users;
static int             g_failed;        /* refused once: software until the last drop */

int hw_jpeg_available(void)
{
    if (getenv("VIGIL_KVM_SOFT_JPEG")) return 0;
    hal_zero_caps_t zc;
    hal_zero_caps(&zc);
    return zc.jpeg;
}

void hw_jpeg_hold(void)
{
    pthread_mutex_lock(&g_lock);
    ++g_users;
    pthread_mutex_unlock(&g_lock);
}

void hw_jpeg_drop(void)
{
    pthread_mutex_lock(&g_lock);
    if (g_users > 0 && --g_users == 0) {
        hal_zero_jpeg_release();
        g_failed = 0;
    }
    pthread_mutex_unlock(&g_lock);
}

static int encode_locked(const jpeg_planes_t *p, int quality, unsigned char **out, size_t *len);

int hw_jpeg(const jpeg_planes_t *p, int quality, unsigned char **out, size_t *len)
{
    pthread_mutex_lock(&g_lock);
    return encode_locked(p, quality, out, len);
}

int hw_jpeg_try(const jpeg_planes_t *p, int quality, unsigned char **out, size_t *len)
{
    if (pthread_mutex_trylock(&g_lock) != 0) return -2;
    return encode_locked(p, quality, out, len);
}

/* Called with g_lock held; returns with it released. */
static int encode_locked(const jpeg_planes_t *p, int quality, unsigned char **out, size_t *len)
{
    int rc = g_failed ? -1 : hal_zero_jpeg(p->y, p->u, p->v, p->w, p->h, p->ys, p->cs, quality, out, len);
    /* -2: not this size (an encoder that takes multiples of 16): this
     * picture in software, the encoder kept for the others. */
    if (rc < 0 && rc != -2 && !g_failed) {
        g_failed = 1;
        vg_log("jpeg: the platform's encoder refused a %ux%u picture; encoding in software", p->w, p->h);
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}
