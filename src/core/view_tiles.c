/* SPDX-License-Identifier: GPL-3.0-or-later */
/* view_tiles.c — a split view's windows, read and written (view_tiles.h). */
#include "view_tiles.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "channel.h"

/* One number of at most 3 digits; NULL when there is none. */
static const char *number(const char *s, int *v)
{
    int n = 0;
    for (*v = 0; n < 3 && isdigit((unsigned char)s[n]); ++n) *v = *v * 10 + (s[n] - '0');
    return n && !isdigit((unsigned char)s[n]) ? s + n : NULL;
}

int view_tiles_parse(const char *s, view_tile_t *t, char *msg, size_t cap)
{
    int n = 0;
    for (;;) {
        while (*s == ' ') ++s;
        if (!*s) break;
        if (n >= VIEW_TILES_MAX) return snprintf(msg, cap, "%d windows at most", VIEW_TILES_MAX), -1;
        int v[5] = { 0 }, k = 0;
        do {
            if (k && *s == ',') ++s;
            s = number(s, &v[k]);
        } while (s && ++k < 5 && *s == ',');
        if (!s || k < 4 || (*s && *s != ' '))
            return snprintf(msg, cap, "window %d: x,y,w,h or x,y,w,h,camera", n + 1), -1;
        if (v[2] < VIEW_TILE_MIN || v[3] < VIEW_TILE_MIN || v[0] + v[2] > VIEW_GRID || v[1] + v[3] > VIEW_GRID)
            return snprintf(msg, cap, "window %d is outside the screen or too small", n + 1), -1;
        if (k == 5 && (v[4] < 1 || v[4] > CHANNEL_MAX))
            return snprintf(msg, cap, "window %d: cameras are 1 to %d", n + 1, CHANNEL_MAX), -1;
        for (int i = 0; i < n; ++i) {
            if (v[0] < t[i].x + t[i].w && t[i].x < v[0] + v[2] && v[1] < t[i].y + t[i].h && t[i].y < v[1] + v[3])
                return snprintf(msg, cap, "windows %d and %d overlap", i + 1, n + 1), -1;
            if (v[4] && t[i].cam == v[4]) return snprintf(msg, cap, "CAM%d is in two windows", v[4]), -1;
        }
        t[n++] = (view_tile_t){ (unsigned char)v[0], (unsigned char)v[1], (unsigned char)v[2], (unsigned char)v[3],
                                (unsigned char)v[4] };
    }
    if (!n) return snprintf(msg, cap, "at least one window"), -1;
    return n;
}

void view_tiles_text(const view_tile_t *t, int n, char *out, size_t cap)
{
    size_t l = 0;
    if (cap) out[0] = 0;
    for (int i = 0; i < n && l < cap; ++i) {
        l += (size_t)snprintf(out + l, cap - l, "%s%d,%d,%d,%d", i ? " " : "", t[i].x, t[i].y, t[i].w, t[i].h);
        if (t[i].cam && l < cap) l += (size_t)snprintf(out + l, cap - l, ",%d", t[i].cam);
    }
}
