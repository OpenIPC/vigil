/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The plate STN's head in float (lpr_head.h). */
#include "lpr_head.h"

#include "lpr_compat.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

bool lpr_stn_head_path(char *out, size_t size, const char *stn_path) {
    /* Named after its STN: lpr-world-v2-stn.nvtm's is lpr-world-v2-stn_head.bin,
     * and the first models' lpr_stn.nvtm's lpr_stn_head.bin, as it always was. */
    const char *slash = strrchr(stn_path, '/'), *dot = strrchr(stn_path, '.');
    const int base = dot && dot > (slash ? slash : stn_path) ? (int)(dot - stn_path)
                                                                : (int)strlen(stn_path);
    const int n = snprintf(out, size, "%.*s_head.bin", base, stn_path);
    return n >= 0 && (size_t)n < size;
}

bool lpr_stn_head_load(LprStnHead *h, const char *stn_path) {
    char path[512];
    if (!lpr_stn_head_path(path, sizeof path, stn_path)) {
        log_e("Plate reading: %s is too long a path for its STN head", stn_path);
        return false;
    }
    FILE *f = fopen(path, "rb");
    char magic[4];
    uint32_t hdr[4];
    bool ok = f && fread(magic, 1, 4, f) == 4 && !memcmp(magic, "LPRS", 4) &&
              fread(hdr, 4, 4, f) == 4 && hdr[0] == 1 && hdr[1] >= 1 &&
              hdr[1] <= LPR_HEAD_MAX && hdr[2] >= 1 && hdr[2] <= LPR_HEAD_MAX &&
              hdr[3] == 2 * LPR_K;
    if (ok) {
        h->in = (int)hdr[1];
        h->hidden = (int)hdr[2];
        for (int r = 0; ok && r < h->hidden; r++)
            ok = fread(h->w1[r], 4, (size_t)h->in, f) == (size_t)h->in;
        ok = ok && fread(h->b1, 4, (size_t)h->hidden, f) == (size_t)h->hidden;
        for (int r = 0; ok && r < 2 * LPR_K; r++)
            ok = fread(h->w2[r], 4, (size_t)h->hidden, f) == (size_t)h->hidden;
        ok = ok && fread(h->b2, 4, 2 * LPR_K, f) == 2 * LPR_K && fgetc(f) == EOF;
        for (int r = 0; ok && r < h->hidden; r++)
            ok = lpr_floats_finite(h->w1[r], (size_t)h->in);
        for (int r = 0; ok && r < 2 * LPR_K; r++)
            ok = lpr_floats_finite(h->w2[r], (size_t)h->hidden);
        ok = ok && lpr_floats_finite(h->b1, (size_t)h->hidden) && lpr_floats_finite(h->b2, 2 * LPR_K);
    }
    if (f)
        fclose(f);
    if (!ok)
        log_e("Plate reading: %s is missing or not an STN head", path);
    return ok;
}

void lpr_stn_head_run(const LprStnHead *h, const float *x, float *raw) {
    float y[LPR_HEAD_MAX];
    for (int r = 0; r < h->hidden; r++) {
        float a = h->b1[r];
        for (int k = 0; k < h->in; k++)
            a += h->w1[r][k] * x[k];
        y[r] = a > 0 ? a : 0;
    }
    for (int r = 0; r < 2 * LPR_K; r++) {
        float a = h->b2[r];
        for (int k = 0; k < h->hidden; k++)
            a += h->w2[r][k] * y[k];
        raw[r] = a;
    }
}
