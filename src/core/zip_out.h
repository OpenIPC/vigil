/* SPDX-License-Identifier: GPL-3.0-or-later */
/* zip_out.h — a ZIP archive written as it is sent, nothing kept but its
 * directory: several recordings in one download (api_rec.c). Stored, not
 * compressed (video does not shrink); each file under 4 GiB, the archive
 * as large as it gets (ZIP64 once an offset needs it). */
#ifndef ZIP_OUT_H
#define ZIP_OUT_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

typedef int (*zip_sink_fn)(void *user, const void *data, size_t len);   /* 0, or -1 to stop */

typedef struct zip_ent zip_ent_t;
typedef struct {
    zip_sink_fn fn;
    void       *user;
    uint64_t    off;                    /* bytes sent */
    zip_ent_t  *e;
    int         n, cap, open;
} zip_out_t;

/* The CRC-32 ZIP uses (IEEE 802.3), from `crc` (0 to start). */
uint32_t zip_crc32(uint32_t crc, const void *data, size_t len);

void zip_init(zip_out_t *z, zip_sink_fn fn, void *user);
/* A file: opened by its name (the one before it closed), then its bytes. 0, or -1. */
int  zip_file(zip_out_t *z, const char *name, time_t mtime);
int  zip_data(zip_out_t *z, const void *data, size_t len);
/* The directory, the archive's end. 0, or -1. */
int  zip_end(zip_out_t *z);
void zip_free(zip_out_t *z);

#endif /* ZIP_OUT_H */
