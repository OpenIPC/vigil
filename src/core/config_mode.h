/* SPDX-License-Identifier: GPL-3.0-or-later */
/* config_mode.h — the recorder's Mode (chmode.h) in the configuration:
 * the mode in force, the channels a new one moves, and the configuration
 * rewritten for it (cameras, their store numbers, and every setting that
 * names a channel). Pure C11. */
#ifndef CONFIG_MODE_H
#define CONFIG_MODE_H

#include "chmode.h"
#include "config.h"

/* The mode in force: the configuration's (mode.ip >= 0) when it fits `b`
 * (with `mem_mb` of RAM, 0: the budget's), else chmode_default from the
 * capture cameras set. Returns 1 when it is the configuration's, 0 when
 * none was chosen, -1 when the chosen one does not fit here (`why`; the
 * default is in `row`). */
int config_mode_row(const vigil_config_t *c, const hal_mode_budget_t *b, unsigned mem_mb, chmode_row_t *row,
                    char *why, size_t cap);

/* The row as the mode section's fields. */
void config_mode_set(config_mode_t *m, const chmode_row_t *row);

/* Where `c`'s cameras go under `row`, with `cur` the mode in force. */
int config_mode_plan(const vigil_config_t *c, const chmode_row_t *cur, const chmode_row_t *row, chmode_plan_t *p);

/* `c` rewritten for `row` along `p` (config_mode_plan): analog channels
 * CAM1.. as capture inputs 0.., the IP cameras moved, each camera's
 * recordings kept with it (rec_id), the schedules, quotas, disk groups and
 * alarm rules following their channels (those of a channel no longer
 * there removed), and the mode section set. 0, or -1. */
int config_mode_apply(vigil_config_t *c, const chmode_row_t *row, const chmode_plan_t *p);

/* Channels `a` and `b` (0-based) trade cameras, an empty one too: each
 * camera keeps its settings and its recordings (rec_id), and the
 * schedules, quotas, disk groups and alarm rules naming either channel
 * follow its camera. Not an analog input (capture: its place is the
 * Mode's). 0, or -1. */
int config_swap_channels(vigil_config_t *c, int a, int b);

/* The channels 0..n-1 in a new order: channel i takes channel order[i]'s
 * camera (an empty one too), each camera with its settings and its
 * recordings (rec_id), and everything naming a channel follows its
 * camera, as config_swap_channels does for two. `order` is a permutation
 * of 0..n-1 (n at most CHANNEL_MAX) that keeps every analog input where
 * it is: a capture camera, and an empty channel below `analog` (the mode
 * in force's analog inputs, config_mode_row: one the mode gives an input
 * though no camera is set up there). 0, or one of these (nothing
 * changed). */
enum { CONFIG_REORDER_EORDER = -1, CONFIG_REORDER_EANALOG = -2, CONFIG_REORDER_ENOMEM = -3 };
int config_reorder_channels(vigil_config_t *c, const int *order, int n, int analog);

/* Channel `ch` (0-based) is an analog input under `row`: a capture camera,
 * or an empty channel among the mode's analog ones. */
int config_chan_analog(const vigil_config_t *c, const chmode_row_t *row, int ch);
/* The number people know it by: analog inputs and IP cameras each count from
 * 1 (A01.. then D01..), so the IP cameras keep theirs whatever inputs come
 * before them. */
int config_chan_no(const vigil_config_t *c, const chmode_row_t *row, int ch);
/* Its capabilities (CHMODE_CAP_*). */
unsigned config_chan_caps(const vigil_config_t *c, const chmode_row_t *row, int ch);
/* Channel `ch`'s capture input (0-based), -1 when it is no analog input. */
int config_chan_input(const vigil_config_t *c, const chmode_row_t *row, int ch);
/* Does any capture camera record its sub-stream (record_sub not stop)? The
 * platform's analog sub-encoders are set up, or not, when the inputs
 * start: wherever the camera sits, since a mode not chosen yet takes its
 * analog count from the capture cameras anywhere in the list. */
int config_analog_sub(const vigil_config_t *c);

#endif /* CONFIG_MODE_H */
