/* SPDX-License-Identifier: GPL-3.0-or-later */
/* zip_out.c — see zip_out.h. */
#define _DEFAULT_SOURCE
#include "zip_out.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX32 0xFFFFFFFFull
#define FLAGS 0x0808                    /* sizes and CRC after the data; names in UTF-8 */

struct zip_ent {
    char     name[96];
    uint32_t crc, dos;                  /* dos: the date and time as MS-DOS wrote them */
    uint64_t size, off;
};

/* Four bytes a step: gigabytes go through it on a recorder's slow core. */
static uint32_t       g_t[4][256];
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static void crc_tables(void)
{
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = c & 1 ? (c >> 1) ^ 0xEDB88320u : c >> 1;
        g_t[0][i] = c;
    }
    for (int i = 0; i < 256; ++i)
        for (int k = 1; k < 4; ++k) g_t[k][i] = (g_t[k - 1][i] >> 8) ^ g_t[0][g_t[k - 1][i] & 0xFF];
}

uint32_t zip_crc32(uint32_t crc, const void *data, size_t len)
{
    pthread_once(&g_once, crc_tables);
    const uint8_t *p = data;
    crc = ~crc;
    for (; len >= 4; len -= 4, p += 4) {
        crc ^= (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
        crc = g_t[3][crc & 0xFF] ^ g_t[2][crc >> 8 & 0xFF] ^ g_t[1][crc >> 16 & 0xFF] ^ g_t[0][crc >> 24];
    }
    while (len--) crc = g_t[0][(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

static uint8_t *le(uint8_t *p, uint64_t v, int bytes)
{
    while (bytes--) {
        *p++ = (uint8_t)v;
        v >>= 8;
    }
    return p;
}

static int put(zip_out_t *z, const void *data, size_t len)
{
    if (z->fn(z->user, data, len) < 0) return -1;
    z->off += len;
    return 0;
}

void zip_init(zip_out_t *z, zip_sink_fn fn, void *user)
{
    memset(z, 0, sizeof *z);
    z->fn = fn;
    z->user = user;
}

void zip_free(zip_out_t *z)
{
    free(z->e);
    z->e = NULL;
    z->n = z->cap = 0;
}

static int file_close(zip_out_t *z)
{
    if (!z->open) return 0;
    z->open = 0;
    const zip_ent_t *e = &z->e[z->n - 1];
    uint8_t b[16], *p = le(b, 0x08074b50, 4);
    p = le(p, e->crc, 4);
    p = le(p, e->size, 4);
    le(p, e->size, 4);
    return put(z, b, sizeof b);
}

int zip_file(zip_out_t *z, const char *name, time_t mtime)
{
    if (file_close(z) < 0) return -1;
    if (z->n == z->cap) {
        int cap = z->cap ? z->cap * 2 : 16;
        zip_ent_t *e = realloc(z->e, (size_t)cap * sizeof *e);
        if (!e) return -1;
        z->e = e;
        z->cap = cap;
    }
    zip_ent_t *e = &z->e[z->n];
    memset(e, 0, sizeof *e);
    snprintf(e->name, sizeof e->name, "%s", name);
    struct tm tm;
    localtime_r(&mtime, &tm);
    int y = tm.tm_year < 80 ? 0 : tm.tm_year - 80;
    e->dos = (uint32_t)(y << 9 | (tm.tm_mon + 1) << 5 | tm.tm_mday) << 16 |
             (uint32_t)(tm.tm_hour << 11 | tm.tm_min << 5 | tm.tm_sec / 2);
    e->off = z->off;
    size_t nl = strlen(e->name);
    uint8_t b[30 + sizeof e->name], *p = le(b, 0x04034b50, 4);
    p = le(p, 20, 2);
    p = le(p, FLAGS, 2);
    p = le(p, 0, 2);                    /* stored */
    p = le(p, e->dos, 4);
    p = le(p, 0, 4 + 4 + 4);            /* CRC, sizes: after the data */
    p = le(p, nl, 2);
    p = le(p, 0, 2);
    memcpy(p, e->name, nl);
    ++z->n;
    z->open = 1;
    return put(z, b, 30 + nl);
}

int zip_data(zip_out_t *z, const void *data, size_t len)
{
    if (!z->open) return -1;
    zip_ent_t *e = &z->e[z->n - 1];
    if (e->size + len > MAX32) return -1;
    e->crc = zip_crc32(e->crc, data, len);
    e->size += len;
    return put(z, data, len);
}

int zip_end(zip_out_t *z)
{
    if (file_close(z) < 0) return -1;
    uint64_t at = z->off;
    for (int i = 0; i < z->n; ++i) {
        const zip_ent_t *e = &z->e[i];
        size_t nl = strlen(e->name);
        int big = e->off >= MAX32;
        uint8_t b[46 + sizeof e->name + 12], *p = le(b, 0x02014b50, 4);
        p = le(p, 3 << 8 | (big ? 45 : 20), 2);     /* made on Unix: the mode below holds */
        p = le(p, big ? 45 : 20, 2);
        p = le(p, FLAGS, 2);
        p = le(p, 0, 2);
        p = le(p, e->dos, 4);
        p = le(p, e->crc, 4);
        p = le(p, e->size, 4);
        p = le(p, e->size, 4);
        p = le(p, nl, 2);
        p = le(p, big ? 12 : 0, 2);
        p = le(p, 0, 2 + 2 + 2);
        p = le(p, 0100644u << 16, 4);
        p = le(p, big ? MAX32 : e->off, 4);
        memcpy(p, e->name, nl);
        p += nl;
        if (big) {
            p = le(p, 1, 2);
            p = le(p, 8, 2);
            p = le(p, e->off, 8);
        }
        if (put(z, b, (size_t)(p - b)) < 0) return -1;
    }
    uint64_t end = z->off, dir = end - at, n = (uint64_t)z->n;
    int big = at >= MAX32 || dir >= MAX32 || n >= 0xFFFF;
    uint8_t b[56 + 20 + 22], *p = b;
    if (big) {
        p = le(p, 0x06064b50, 4);
        p = le(p, 44, 8);
        p = le(p, 3 << 8 | 45, 2);
        p = le(p, 45, 2);
        p = le(p, 0, 4 + 4);
        p = le(p, n, 8);
        p = le(p, n, 8);
        p = le(p, dir, 8);
        p = le(p, at, 8);
        p = le(p, 0x07064b50, 4);
        p = le(p, 0, 4);
        p = le(p, end, 8);
        p = le(p, 1, 4);
    }
    p = le(p, 0x06054b50, 4);
    p = le(p, 0, 2 + 2);
    p = le(p, n >= 0xFFFF ? 0xFFFF : n, 2);
    p = le(p, n >= 0xFFFF ? 0xFFFF : n, 2);
    p = le(p, big ? MAX32 : dir, 4);
    p = le(p, big ? MAX32 : at, 4);
    p = le(p, 0, 2);
    return put(z, b, (size_t)(p - b));
}
