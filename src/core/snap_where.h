/* SPDX-License-Identifier: GPL-3.0-or-later */
/* snap_where.h — where a channel's snapshots go, and where the kept ones
 * are found (docs/recording.md, "Several targets").
 *
 * A channel listed in a disk group's `snap` (record_groups[].snap) keeps
 * them beside that group's first record target writing now, by
 * snap_dir's rule (/mnt/sdb1/rec: /mnt/sdb1/snapshots). Otherwise, and
 * while that group has no disk writing, where they went before groups
 * had them: snapshot.path, else beside the first record target writing
 * (record.path in a file without targets).
 *
 * Only directories so far. A group's destination of another kind (an FTP
 * share's upload) is decided in snap_where: everything that keeps a
 * snapshot asks it and nothing else.
 */
#ifndef SNAP_WHERE_H
#define SNAP_WHERE_H

#include <stddef.h>

#include "config.h"

/* The directories snapshots may be in: the one before groups, each group's. */
#define SNAP_DIRS (CONFIG_REC_GROUPS + 1)

typedef struct snap_dirs {
    int  n;
    char d[SNAP_DIRS][256];
} snap_dirs_t;

/* The directory for channel `ch` (0-based) now: 0 with `out`, or -1 with
 * `why` (snap_dir's). */
int snap_where(const vigil_config_t *c, int ch, char *out, size_t cap, char *why, size_t wcap);

/* Every directory that holds snapshots now, each once, the one before
 * groups first (snapshot.max_mb is each one's cap). Their number. */
int snap_where_all(const vigil_config_t *c, snap_dirs_t *dirs);

/* The directory of `dirs` that has the file `name`: 0 with its full path,
 * or -1. */
int snap_find(const snap_dirs_t *dirs, const char *name, char *path, size_t cap);

#endif /* SNAP_WHERE_H */
