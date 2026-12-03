/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi_mmz.c — the MMZ's free size from /proc/media-mem (hi_mmz.h). */
#include "hi_mmz.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

long hi_mmz_free_kb(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[256];
    long kb = -1;
    while (fgets(line, sizeof line, f)) {
        const char *r = strstr(line, "remain=");
        if (!r || !strstr(line, "total size=")) continue;
        char *end;
        long v = strtol(r + 7, &end, 10);
        if (end != r + 7 && !strncmp(end, "KB", 2) && v >= 0) kb = v;
    }
    fclose(f);
    return kb;
}

int hi_mmz_room(const char *path, uint64_t bytes, unsigned margin_kb)
{
    long kb = hi_mmz_free_kb(path);
    if (kb < 0) return 1;
    return (uint64_t)kb >= (bytes + 1023) / 1024 + margin_kb;
}
