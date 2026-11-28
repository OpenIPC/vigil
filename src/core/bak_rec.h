/* SPDX-License-Identifier: GPL-3.0-or-later */
/* bak_rec.h — the recording store (rec_store.h, rec_read.h) as the source
 * the backup jobs read (backup.h's bak_src_t). */
#ifndef BAK_REC_H
#define BAK_REC_H

#include "backup.h"

/* The source over rec_store_pool(); its calls answer -1 while no pool is
 * mounted. */
const bak_src_t *bak_rec_source(void);

/* How long a backup holds back now: while the recording writer's queue
 * is over half full (a disk that cannot keep up with both), 200 ms;
 * else 0. For mgmt_backup_set_pace. */
unsigned bak_rec_pace(void);

#endif /* BAK_REC_H */
