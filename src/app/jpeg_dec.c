/* SPDX-License-Identifier: GPL-3.0-or-later */
/* jpeg_dec.c — a JPEG made small for the screen (jpeg_dec.h). */
#include <stdlib.h>
#include <string.h>

#include "jpeg_dec.h"
#include "lvgl.h"
#include "src/libs/tjpgd/tjpgd.h"

#define POOL (16u << 10)                /* TJpgDec's work area: its tables and one MCU (~6 KiB for 4:2:0) */

typedef struct {
    const uint8_t *p;
    size_t         len, off;
    uint32_t      *out;
    int            w, h;                /* the result */
    int            sw, sh;              /* the source */
} job_t;

static size_t in_fn(JDEC *jd, uint8_t *buf, size_t n)
{
    job_t *j = jd->device;
    size_t left = j->len - j->off;
    if (n > left) n = left;
    if (buf) memcpy(buf, j->p + j->off, n);
    j->off += n;
    return n;
}

/* An MCU's pixels (LVGL's TJpgDec gives them B, G, R; rect's size): each of the result's pixels takes
 * the source pixel at its centre. */
static int out_fn(JDEC *jd, void *bitmap, JRECT *r)
{
    job_t *j = jd->device;
    const uint8_t *src = bitmap;
    int bw = r->right - r->left + 1;
    /* The result's rows and columns whose sample falls in this block: from
     * one before the block's start (the sample is taken at the centre). */
    int y0 = (int)((long)r->top * j->h / j->sh) - 1;
    int x0 = (int)((long)r->left * j->w / j->sw) - 1;
    if (y0 < 0) y0 = 0;
    if (x0 < 0) x0 = 0;
    for (int y = y0; y < j->h; ++y) {
        int sy = (int)(((long)y * j->sh + j->sh / 2) / j->h);
        if (sy < r->top) continue;
        if (sy > r->bottom) break;
        for (int x = x0; x < j->w; ++x) {
            int sx = (int)(((long)x * j->sw + j->sw / 2) / j->w);
            if (sx < r->left) continue;
            if (sx > r->right) break;
            const uint8_t *q = src + 3 * ((sy - r->top) * bw + (sx - r->left));
            j->out[(size_t)y * j->w + x] = 0xFF000000u | (uint32_t)q[2] << 16 | (uint32_t)q[1] << 8 | q[0];
        }
    }
    return 1;
}

int jpeg_dec_xrgb(const uint8_t *jpg, size_t len, int max_w, int max_h, uint32_t **px, int *w, int *h)
{
    *px = NULL;
    if (!jpg || len < 4 || max_w <= 0 || max_h <= 0) return -1;
    void *pool = malloc(POOL);
    if (!pool) return -1;
    JDEC jd;
    job_t j = { jpg, len, 0, NULL, 0, 0, 0, 0 };
    int rc = -1;
    if (jd_prepare(&jd, in_fn, pool, POOL, &j) == JDR_OK && jd.width && jd.height) {
        j.sw = jd.width;
        j.sh = jd.height;
        j.w = j.sw;
        j.h = j.sh;
        if (j.w > max_w) {
            j.h = (int)((long)j.h * max_w / j.w);
            j.w = max_w;
        }
        if (j.h > max_h) {
            j.w = (int)((long)j.w * max_h / j.h);
            j.h = max_h;
        }
        if (j.w < 1) j.w = 1;
        if (j.h < 1) j.h = 1;
        j.out = calloc((size_t)j.w * j.h, sizeof *j.out);
        if (j.out && jd_decomp(&jd, out_fn, 0) == JDR_OK) {
            *px = j.out;
            *w = j.w;
            *h = j.h;
            rc = 0;
        } else {
            free(j.out);
        }
    }
    free(pool);
    return rc;
}
