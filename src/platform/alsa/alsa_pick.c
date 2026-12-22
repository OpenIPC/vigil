/* SPDX-License-Identifier: GPL-3.0-or-later */
/* alsa_pick.c — see alsa_pick.h. */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "alsa_pick.h"

/* `s` lowered into `out`. */
static void lower(char *out, size_t cap, const char *s)
{
    size_t i = 0;
    for (; s && s[i] && i + 1 < cap; ++i) out[i] = (char)tolower((unsigned char)s[i]);
    out[i] = 0;
}

/* "dp" as a name's own word or followed by a digit ("DP0", "rockchip-dp1",
 * "DP 1"), not inside another ("dpcm"). */
static int has_dp(const char *s)
{
    for (const char *p = strstr(s, "dp"); p; p = strstr(p + 1, "dp")) {
        int before = p == s || !isalpha((unsigned char)p[-1]);
        int after = !isalpha((unsigned char)p[2]);
        if (before && after) return 1;
    }
    return strstr(s, "displayport") != NULL;
}

int alsa_pick(const alsa_cand_t *c, int n, const char *conn)
{
    /* The connector's kind and number as the sound cards name them: the
     * RK3588's HDMI-A-1 and HDMI-A-2 are hdmi0 and hdmi1 ("rockchip-hdmi0",
     * mainline's "HDMI0"), DP-1 dp0. Intel's HDA names none: its ELD says. */
    char want[16] = "";
    if (conn && *conn) {
        const char *num = strrchr(conn, '-');
        int k = num ? atoi(num + 1) : 0;
        if (k >= 1 && !strncmp(conn, "HDMI-", 5)) snprintf(want, sizeof want, "hdmi%d", k - 1);
        else if (k >= 1 && !strncmp(conn, "DP-", 3)) snprintf(want, sizeof want, "dp%d", k - 1);
    }
    int best = -1, best_score = 0;
    for (int i = 0; i < n; ++i) {
        char card[144], pcm[96];
        char id[40], name[96];
        lower(id, sizeof id, c[i].card_id);
        lower(name, sizeof name, c[i].card_name);
        snprintf(card, sizeof card, "%s %s", id, name);
        lower(pcm, sizeof pcm, c[i].pcm_name);
        if (!strstr(card, "hdmi") && !strstr(pcm, "hdmi") && !has_dp(card) && !has_dp(pcm)) continue;
        /* A monitor with sound on it wins: the one the picture is on in
         * practice. Then the connector's own card; then the first. */
        int score = 1 + (c[i].eld ? 4 : 0) + (want[0] && strstr(card, want) ? 2 : 0);
        if (score > best_score) {
            best = i;
            best_score = score;
        }
    }
    return best;
}

unsigned alsa_gain_q8(unsigned volume, int mute)
{
    if (mute) return 0;
    if (volume > 100) volume = 100;
    return volume * volume * 256 / 10000;
}

void alsa_scale(int16_t *dst, const int16_t *src, size_t n, unsigned gain)
{
    /* A plain loop the compiler turns into NEON/SSE multiplies. */
    int g = (int)gain;
    for (size_t i = 0; i < n; ++i) dst[i] = (int16_t)((src[i] * g) >> 8);
}
