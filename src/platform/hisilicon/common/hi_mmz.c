/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi_mmz.c — the MMZ's free size from /proc/media-mem (hi_mmz.h). */
#include "hi_mmz.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The KiB after `key` on the summary line ("total size=", "remain="). */
static long summary_kb(const char *path, const char *key)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[256];
    long kb = -1;
    while (fgets(line, sizeof line, f)) {
        const char *r = strstr(line, key);
        if (!r || !strstr(line, "total size=")) continue;
        size_t k = strlen(key);
        char *end;
        long v = strtol(r + k, &end, 10);
        if (end != r + k && !strncmp(end, "KB", 2) && v >= 0) kb = v;
    }
    fclose(f);
    return kb;
}

long hi_mmz_free_kb(const char *path) { return summary_kb(path, "remain="); }
long hi_mmz_total_kb(const char *path) { return summary_kb(path, "total size="); }

int hi_mmz_room(const char *path, uint64_t bytes, unsigned margin_kb)
{
    long kb = hi_mmz_free_kb(path);
    if (kb < 0) return 1;
    return (uint64_t)kb >= (bytes + 1023) / 1024 + margin_kb;
}
