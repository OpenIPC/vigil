/* SPDX-License-Identifier: GPL-3.0-or-later */
/* bak_rec.h — the recording store (rec_store.h, rec_read.h) as the source
 * the backup jobs read (bak_jobs.h's bak_src_t). */
#ifndef BAK_REC_H
#define BAK_REC_H

#include "bak_jobs.h"

/* The source over rec_store_pool(); its calls answer -1 while no pool is
 * mounted. */
const bak_src_t *bak_rec_source(void);

/* How long a backup holds back now: while the recording writer's queue
 * is over half full (a disk that cannot keep up with both), 200 ms;
 * else 0. For mgmt_backup_set_pace. */
unsigned bak_rec_pace(void);

/* Bytes on the filesystem of `dir` that a backup must leave free: the
 * recording pool's reserve and the logs' and snapshots' room when the
 * pool is on that filesystem, else 0. For mgmt_backup_set_kept. */
unsigned long long bak_rec_kept(const char *dir);

/* Does a recording target (any role) have its pool at or under `dir`,
 * or `dir` under its pool? Backups never go there. For
 * mgmt_backup_set_recorded. */
int bak_rec_holds(const char *dir);

#endif /* BAK_REC_H */
