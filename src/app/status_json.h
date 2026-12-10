/* SPDX-License-Identifier: GPL-3.0-or-later */
/* status_json.h — Operation -> Status's samples as JSON (status_json.c). */
#ifndef STATUS_JSON_H
#define STATUS_JSON_H

#include "cJSON.h"

/* Fill `d` with the last samples (ui_status_get): 0, or -1 (none yet, or
 * out of memory). Any thread. */
int status_json(cJSON *d);

#endif /* STATUS_JSON_H */
