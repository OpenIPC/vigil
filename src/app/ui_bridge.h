/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_bridge.h — fill the UI's model from the core (see ui_bridge.c). */
#ifndef UI_BRIDGE_H
#define UI_BRIDGE_H

#include "hal_mode.h"
#include "ui_model.h"

/* Every member of `m`; channels, events and settings come from the core
 * (channels_status, events, the configuration store). Returns 0 or -1. */
int ui_bridge_init(ui_model_t *m);

/* The management pages' part of the model (ui_mgmt.c). */
const ui_mgmt_t *ui_mgmt_model(void);

/* Operation > Mode and the channels' kinds (ui_mode_bridge.c): into `m`.
 * ui_mode_channels: the channels of the mode in force (the platform's
 * own until one is chosen). ui_mode_budget: the platform's budgets, or
 * those ui_mode_bridge_budget gave (the tests'; NULL: the platform's). */
void ui_mode_bridge_init(ui_model_t *m);
int  ui_mode_channels(void);
const hal_mode_budget_t *ui_mode_budget(void);
void ui_mode_bridge_budget(const hal_mode_budget_t *b);
/* The NVR trade's figures the tests give (NULL: the platform's, hal_mem_budget). */
void ui_mode_bridge_mem(const hal_mem_budget_t *b);

/* The Backup page's part (ui_bak.c). */
const ui_vbackup_t *ui_vbackup_model(void);

/* The Logs page's source (ui_logs_bridge.c, ui_logs.h). */
struct ui_logs_src;
const struct ui_logs_src *ui_logs_bridge(void);

/* Operation -> Status (ui_status_bridge.c): the sampling thread, from
 * vigild's start to its end, and ui_model_t.status. */
void ui_status_start(void);
void ui_status_stop(void);
int  ui_status_get(ui_status_t *out);

#endif /* UI_BRIDGE_H */
