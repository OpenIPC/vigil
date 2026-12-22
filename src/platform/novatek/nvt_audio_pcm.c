/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nvt_audio_pcm.c — see nvt_audio_pcm.h. */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "nvt_audio_pcm.h"

unsigned nvt_ao_gain(unsigned volume, int mute)
{
    if (mute || !volume) return 0;
    if (volume >= 100) return 32768;
    return (unsigned)lrint(32768.0 * pow(10.0, ((double)volume - 100.0) / 40.0));
}

void nvt_ao_mono(const int16_t *s, unsigned n, unsigned gain, int16_t *m)
{
    /* |l + r| <= 65536 and gain <= 32768: the product fits in 32 bits
     * (-65536 x 32768 is INT32_MIN itself) */
    int g = (int)gain;
    if (g == 32768) {
        for (unsigned i = 0; i < n; ++i) m[i] = (int16_t)(((int)s[2 * i] + s[2 * i + 1]) >> 1);
        return;
    }
    for (unsigned i = 0; i < n; ++i) m[i] = (int16_t)((((int)s[2 * i] + s[2 * i + 1]) * g) >> 16);
}

void nvt_ao_gain_mono(const int16_t *in, unsigned n, unsigned gain, int16_t *out)
{
    if (gain == 32768) {
        if (out != in) memcpy(out, in, (size_t)n * sizeof *out);
        return;
    }
    for (unsigned i = 0; i < n; ++i) out[i] = (int16_t)((in[i] * (int)gain) >> 15);
}

void nvt_ao_pick(const nvt_ao_dev_t *d, int n, unsigned src_rate, unsigned *rate, unsigned *channels)
{
    if (n <= 0) {
        *rate = 48000;
        *channels = 2;
        return;
    }
    unsigned best = 0;
    for (int i = 0; i < n; ++i) {
        if (d[i].rate == src_rate) {
            *rate = src_rate;
            *channels = 1;
            return;
        }
        if (d[i].rate > best) best = d[i].rate;
    }
    *rate = best;
    *channels = 1;
}

int nvt_ao_vg_info(const char *text, nvt_ao_dev_t *out, int max)
{
    int n = 0;
    const char *p = text;
    while (p && *p && n < max) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        char line[256];
        if (len >= sizeof line) len = sizeof line - 1;
        memcpy(line, p, len);
        line[len] = 0;
        int chip, dev;
        unsigned engine, rate;
        if (sscanf(line, " TX %d %d: %x %u", &chip, &dev, &engine, &rate) == 4 && chip == 0 && dev >= 0 && rate) {
            out[n].dev = dev;
            out[n].rate = rate;
            out[n].hdmi = strstr(line, "HDMI") != NULL;
            ++n;
        }
        p = e ? e + 1 : NULL;
    }
    return n;
}

int nvt_ao_slots(const int ssp[4], const int pb_en[4], const int rate[4], nvt_ao_dev_t *out, int max)
{
    int n = 0;
    for (int s = 0; s < 4 && n < max; ++s) {
        if (ssp[s] < 0 || !pb_en[s] || rate[s] <= 0) continue;
        out[n].dev = n;
        out[n].rate = (unsigned)rate[s];
        out[n].hdmi = ssp[s] == 6;
        ++n;
    }
    return n;
}

int nvt_ao_fail(nvt_ao_health_t *h, long long now)
{
    int news = h->state == NVT_AO_UP;
    *h = (nvt_ao_health_t){ .state = NVT_AO_DOWN, .at = now };
    return news;
}

int nvt_ao_due(const nvt_ao_health_t *h, long long now)
{
    return h->state == NVT_AO_DOWN && now - h->at >= NVT_AO_RETRY_MS;
}

void nvt_ao_trial(nvt_ao_health_t *h, long long now) { *h = (nvt_ao_health_t){ .state = NVT_AO_TRIAL, .at = now }; }

int nvt_ao_wrote(nvt_ao_health_t *h, long long now, long long waited, unsigned taken, unsigned refused, unsigned rate)
{
    if (h->state == NVT_AO_DOWN) return NVT_AO_SAME;
    if (taken) h->refused = 0;
    else if (refused && !h->refused) h->refused = now - waited > 0 ? now - waited : 1;
    if (h->refused && now - h->refused >= NVT_AO_STUCK_MS) return nvt_ao_fail(h, now) ? NVT_AO_FAILED : NVT_AO_SAME;
    if (h->state != NVT_AO_TRIAL) return NVT_AO_SAME;
    h->taken += taken;
    if (h->taken * 1000 >= (unsigned long long)rate * NVT_AO_TRIAL_NEED_MS) {
        *h = (nvt_ao_health_t){ .state = NVT_AO_UP };
        return NVT_AO_BACK;
    }
    if (now - h->at >= NVT_AO_TRIAL_MS) nvt_ao_fail(h, now);
    return NVT_AO_SAME;
}

int nvt_ao_pacer(const nvt_ao_dev_t *const *d, const nvt_ao_health_t *const *h, int n)
{
    int up = -1, trial = -1;
    for (int i = 0; i < n; ++i) {
        if (h[i]->state == NVT_AO_UP && d[i]->hdmi) return i;
        if (h[i]->state == NVT_AO_UP && up < 0) up = i;
        if (h[i]->state == NVT_AO_TRIAL && trial < 0) trial = i;
    }
    return up >= 0 ? up : trial;
}
