/* SPDX-License-Identifier: GPL-3.0-or-later */
/* snap_where.c — where a channel's snapshots go (snap_where.h). */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "rec_store.h"
#include "snap_store.h"
#include "snap_where.h"

/* Where they went before groups had them. */
static int snap_default(const vigil_config_t *c, char *out, size_t cap, char *why, size_t wcap)
{
    char main_dir[192];
    const char *rp = c->record.path[0] || rec_store_main_dir(main_dir, sizeof main_dir) < 0 ? c->record.path : main_dir;
    return snap_dir(c->snapshot.path, rp, c->record.allow_rootfs, out, cap, why, wcap);
}

/* Beside group `gi`'s first record target writing now. */
static int snap_group(const vigil_config_t *c, int gi, char *out, size_t cap)
{
    char gdir[192], why[200];
    if (rec_store_group_dir(c->rec_group[gi].name, gdir, sizeof gdir) < 0) return -1;
    return snap_dir(NULL, gdir, c->record.allow_rootfs, out, cap, why, sizeof why);
}

int snap_where(const vigil_config_t *c, int ch, char *out, size_t cap, char *why, size_t wcap)
{
    for (int i = 0; ch >= 0 && ch < CHANNEL_MAX && i < c->n_rec_groups; ++i) {
        if (!(config_channels_bits(c->rec_group[i].snap) >> ch & 1)) continue;
        if (snap_group(c, i, out, cap) == 0) return 0;
        break;                          /* the first group that lists it, else as before */
    }
    return snap_default(c, out, cap, why, wcap);
}

static void add(snap_dirs_t *dirs, const char *d)
{
    for (int i = 0; i < dirs->n; ++i)
        if (!strcmp(dirs->d[i], d)) return;
    if (dirs->n < SNAP_DIRS) snprintf(dirs->d[dirs->n++], sizeof dirs->d[0], "%s", d);
}

int snap_where_all(const vigil_config_t *c, snap_dirs_t *dirs)
{
    char d[256], why[200];
    dirs->n = 0;
    if (snap_default(c, d, sizeof d, why, sizeof why) == 0) add(dirs, d);
    for (int i = 0; i < c->n_rec_groups; ++i)
        if (config_channels_bits(c->rec_group[i].snap) && snap_group(c, i, d, sizeof d) == 0) add(dirs, d);
    return dirs->n;
}

int snap_find(const snap_dirs_t *dirs, const char *name, char *path, size_t cap)
{
    snap_file_t f;
    if (snap_name_parse(name, &f) < 0) return -1;
    for (int i = 0; i < dirs->n; ++i) {
        int n = snprintf(path, cap, "%s/%s", dirs->d[i], name);
        if (n > 0 && (size_t)n < cap && access(path, F_OK) == 0) return 0;
    }
    return -1;
}
