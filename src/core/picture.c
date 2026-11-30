/* SPDX-License-Identifier: GPL-3.0-or-later */
/* picture.c — the output's picture presets (picture.h has the table and
 * why). */
#include "picture.h"

#include <string.h>

const char *const picture_presets[] = { "standard", "bright", "soft", "vivid", NULL };

static const vg_picture_t k_values[] = {
    { 50, 50, 50, 50, 50 },             /* standard */
    { 50, 60, 50, 50, 50 },             /* bright */
    { 50, 44, 50, 45, 25 },             /* soft */
    { 50, 58, 50, 64, 60 },             /* vivid */
};

int picture_preset(const char *name, vg_picture_t *out)
{
    for (int i = 0; picture_presets[i]; ++i)
        if (name && !strcmp(name, picture_presets[i])) {
            *out = k_values[i];
            return 0;
        }
    *out = k_values[0];
    return -1;
}
