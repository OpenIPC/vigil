/* SPDX-License-Identifier: GPL-3.0-or-later */
/* disp_api.h — the output for /api/v1/system/display, made on the main
 * thread (disp_api.c). */
#ifndef DISP_API_H
#define DISP_API_H

#include "api.h"

/* For api_set_display. */
const api_display_ops_t *disp_api_ops(void);
/* The main loop's tick: the API's call waiting, and a try whose time is up. */
void disp_api_poll(void);

#endif
