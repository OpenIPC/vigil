/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_lapse.h — BACKUP's Timelapse page (ui_lapse.c), opened by
 * ui_backup.c. LVGL thread only. */
#ifndef UI_LAPSE_H
#define UI_LAPSE_H

#include "ui_settings.h"

#define UI_LAPSE_JOBS_PAGE 2            /* BACKUP's page of the jobs, shown once one is queued */

void *ui_lapse_page_open(ui_set_t *s, lv_obj_t *pane);
void  ui_lapse_page_close(void *st);
/* What the page shows when it opens next: channel `ch` (0-based), from
 * and to in Unix seconds. */
void  ui_lapse_preset(int ch, long long from, long long to);

#endif /* UI_LAPSE_H */
