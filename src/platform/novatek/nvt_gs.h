/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nvt_gs.h — what the display's graph scheduler (the open gs module,
 * OpenIPC/opennovatek) says of keep-frame. Plain C, so the host tests run
 * it.
 *
 * The vendor's scheduler scales every tile again at each tick of the
 * display, new picture or not. With keep-frame the open gs starts a
 * display frame as a copy of the last one (HWCOPY on NA51103, the GM2D on
 * NA51068) and scales only the tiles with a new picture: the scaler's
 * work follows the cameras' rates, not the tick. Its line in
 * /proc/videograph/gs/sch reads "keep-frame on: ..." while it is on and
 * its engine works ("off" / "off (copies failed)" else; the vendor's
 * module has no such line). */
#ifndef NVT_GS_H
#define NVT_GS_H

#include <string.h>

#define NVT_GS_SCH "/proc/videograph/gs/sch"

/* 1 when the text of NVT_GS_SCH says keep-frame is on */
static inline int nvt_gs_keep_frame(const char *sch)
{
    for (const char *p = sch; p && (p = strstr(p, "keep-frame ")) != NULL; p += 11) {
        if (p != sch && p[-1] != '\n') continue;        /* a line's start only */
        return strncmp(p + 11, "on:", 3) == 0;
    }
    return 0;
}

#endif
