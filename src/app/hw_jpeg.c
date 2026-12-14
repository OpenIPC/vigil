/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hw_jpeg.c — the platform's JPEG encoder, shared (hw_jpeg.h). */
#include <pthread.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "hal_zero.h"
#include "hw_jpeg.h"
#include "log.h"
#include "vg_thread.h"

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int             g_users;
static int             g_failed;        /* refused once: software until the last drop */
static int             g_set_up;        /* the platform may hold an encoder for us */
static time_t          g_last_use;      /* CLOCK_MONOTONIC seconds */
static pthread_once_t  g_idle_once = PTHREAD_ONCE_INIT;
static pthread_cond_t  g_idle_cv;       /* wakes the idle thread to stop */
static pthread_t       g_idle_th;
static int             g_idle_up, g_stop;

#define IDLE_S  30                      /* an encoder only snapshots used, given back after this */

static time_t now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec;
}

/* The snapshots hold no encoder: what they set up, with no viewer
 * holding it, goes after IDLE_S without use (the media memory it takes,
 * up to some MiB, is the decoders' too). */
static void *idle_main(void *arg)
{
    vg_thread_name("jpeg-idle");
    (void)arg;
    pthread_mutex_lock(&g_lock);
    while (!g_stop) {
        struct timespec until;
        clock_gettime(CLOCK_MONOTONIC, &until);
        until.tv_sec += 5;
        pthread_cond_timedwait(&g_idle_cv, &g_lock, &until);
        if (!g_stop && g_set_up && !g_users && now_s() - g_last_use >= IDLE_S) {
            hal_zero_jpeg_release();
            g_set_up = 0;
            g_failed = 0;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

static void idle_start(void)
{
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(&g_idle_cv, &a);
    pthread_condattr_destroy(&a);
    pthread_mutex_lock(&g_lock);
    g_idle_up = !g_stop && pthread_create(&g_idle_th, NULL, idle_main, NULL) == 0;
    pthread_mutex_unlock(&g_lock);
}

void hw_jpeg_stop(void)
{
    pthread_mutex_lock(&g_lock);
    g_stop = 1;
    int up = g_idle_up;
    if (up) pthread_cond_signal(&g_idle_cv);
    pthread_mutex_unlock(&g_lock);
    if (up) pthread_join(g_idle_th, NULL);
    pthread_mutex_lock(&g_lock);
    if (g_set_up) hal_zero_jpeg_release();
    g_set_up = 0;
    pthread_mutex_unlock(&g_lock);
}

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
        g_set_up = 0;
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
    pthread_once(&g_idle_once, idle_start);
    if (pthread_mutex_trylock(&g_lock) != 0) return -2;
    return encode_locked(p, quality, out, len);
}

/* Called with g_lock held; returns with it released. */
static int encode_locked(const jpeg_planes_t *p, int quality, unsigned char **out, size_t *len)
{
    if (g_stop) {                       /* the platform is going: software */
        pthread_mutex_unlock(&g_lock);
        return -2;
    }
    int rc = g_failed ? -1 : hal_zero_jpeg(p->y, p->u, p->v, p->w, p->h, p->ys, p->cs, quality, out, len);
    /* in use (a refusal too: after IDLE_S it is tried again) */
    g_set_up = 1;
    g_last_use = now_s();
    /* -2: not this size (an encoder that takes multiples of 16): this
     * picture in software, the encoder kept for the others. */
    if (rc < 0 && rc != -2 && !g_failed) {
        g_failed = 1;
        vg_log("jpeg: the platform's encoder refused a %ux%u picture; encoding in software", p->w, p->h);
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}
