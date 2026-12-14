/* SPDX-License-Identifier: GPL-3.0-or-later */
/* au_norm.c — normalize access units from any source (see au_norm.h). */
#include <stdlib.h>
#include <string.h>

#include "au_norm.h"
#include "sps.h"

#define PEND_MAX  (64 * 1024)           /* picture-less units kept at most */

static const uint8_t START_CODE[4] = { 0, 0, 0, 1 };

int au_norm_init(au_norm_t *n, vg_codec_t codec)
{
    memset(n, 0, sizeof *n);
    n->codec = codec;
    n->need_key = 1;
    return 0;
}

void au_norm_free(au_norm_t *n)
{
    free(n->pend);
    free(n->out);
    memset(n, 0, sizeof *n);
}

void au_norm_reset(au_norm_t *n)
{
    n->need_key = 1;
    n->pend_len = 0;
    n->pend_ps = 0;
}

size_t au_find_start_code(const uint8_t *b, size_t len, size_t i)
{
    /* b[i + 2] decides: above 1, no start code begins at i, i + 1 or i + 2;
     * a 1 that does not end 00 00 01 rules the same three out. */
    while (i + 3 <= len) {
        uint8_t c = b[i + 2];
        if (c > 1) i += 3;
        else if (c == 1) {
            if (b[i] == 0 && b[i + 1] == 0) return i;
            i += 3;
        } else {
            i += b[i + 1] ? 2 : 1;
        }
    }
    return len;
}

const uint8_t *au_next_nal(const uint8_t *buf, size_t len, size_t *pos, size_t *nal_len)
{
    size_t i = *pos;
    for (;;) {
        size_t sc = au_find_start_code(buf, len, i);
        if (sc >= len) return NULL;
        size_t start = sc + 3;
        size_t end = au_find_start_code(buf, len, start);
        if (end >= len) end = len;
        else if (end > start && buf[end - 1] == 0) --end;   /* 00 00 00 01 */
        if (end > start) {
            *pos = end;
            *nal_len = end - start;
            return buf + start;
        }
        i = end;                                            /* empty: the next one */
    }
}

void au_nals_init(au_nals_t *w, const uint8_t *buf, size_t len)
{
    size_t pos = 0, nl;
    const uint8_t *nal;
    w->buf = buf;
    w->len = len;
    w->n = 0;
    while ((nal = au_next_nal(buf, len, &pos, &nl)) != NULL) {
        if (w->n == AU_NALS_MAX) { w->n = -1; break; }
        w->idx[w->n].off = (size_t)(nal - buf);
        w->idx[w->n++].len = nl;
    }
    au_nals_rewind(w);
}

void au_nals_rewind(au_nals_t *w)
{
    w->i = 0;
    w->pos = 0;
}

const uint8_t *au_nals_next(au_nals_t *w, size_t *nal_len)
{
    if (w->n < 0) return au_next_nal(w->buf, w->len, &w->pos, nal_len);
    if (w->i >= w->n) return NULL;
    *nal_len = w->idx[w->i].len;
    return w->buf + w->idx[w->i++].off;
}

/* NAL properties. */
enum { NAL_OTHER, NAL_VPS, NAL_SPS, NAL_PPS };

static int nal_ps(vg_codec_t c, const uint8_t *nal)
{
    if (c == VG_CODEC_H264) {
        switch (nal[0] & 0x1f) { case 7: return NAL_SPS; case 8: return NAL_PPS; }
    } else {
        switch ((nal[0] >> 1) & 0x3f) { case 32: return NAL_VPS; case 33: return NAL_SPS; case 34: return NAL_PPS; }
    }
    return NAL_OTHER;
}

static int nal_vcl(vg_codec_t c, const uint8_t *nal)
{
    if (c == VG_CODEC_H264) { int t = nal[0] & 0x1f; return t >= 1 && t <= 5; }
    return ((nal[0] >> 1) & 0x3f) < 32;
}

static int nal_key(vg_codec_t c, const uint8_t *nal)
{
    if (c == VG_CODEC_H264) return (nal[0] & 0x1f) == 5;
    int t = (nal[0] >> 1) & 0x3f;
    return t >= 16 && t <= 21;
}

/* Cache slot: H.264 SPS 0, PPS 1; H.265 VPS 0, SPS 1, PPS 2. */
static int ps_slot(vg_codec_t c, int kind)
{
    if (c == VG_CODEC_H264) return kind == NAL_SPS ? 0 : kind == NAL_PPS ? 1 : -1;
    return kind == NAL_VPS ? 0 : kind == NAL_SPS ? 1 : kind == NAL_PPS ? 2 : -1;
}

static void cache_ps(au_norm_t *n, const uint8_t *nal, size_t len, int kind)
{
    int s = ps_slot(n->codec, kind);
    if (s < 0 || len > AU_NORM_PS_BYTES || len < 2) return;
    if (n->ps_len[s] == len && memcmp(n->ps[s], nal, len) == 0) return;
    memcpy(n->ps[s], nal, len);
    n->ps_len[s] = len;
    if (kind == NAL_SPS) {
        vg_stream_info_t si;
        if (sps_parse(n->codec, nal, len, &si) == 0 &&
            (n->info_gen == 0 || si.width != n->info.width ||
             si.height != n->info.height || si.refs != n->info.refs ||
             si.sar_w != n->info.sar_w || si.sar_h != n->info.sar_h)) {
            n->info = si;
            ++n->info_gen;
        }
    }
}

void au_norm_add_param_set(au_norm_t *n, const uint8_t *nal, size_t len)
{
    if (len >= 2) cache_ps(n, nal, len, nal_ps(n->codec, nal));
}

static int grow(uint8_t **buf, size_t *cap, size_t need)
{
    if (need <= *cap) return 0;
    size_t c = *cap ? *cap : 64 * 1024;
    while (c < need) c *= 2;
    uint8_t *p = realloc(*buf, c);
    if (!p) return -1;
    *buf = p;
    *cap = c;
    return 0;
}

void au_norm_push(au_norm_t *n, const vg_au_t *in, au_emit_fn emit, void *user)
{
    int vcl = 0, key = 0;
    unsigned have = 0;                      /* parameter-set slots this AU carries */
    size_t pos = 0, nl;
    const uint8_t *nal;
    while ((nal = au_next_nal(in->data, in->len, &pos, &nl)) != NULL) {
        if (nl < 2) continue;
        int kind = nal_ps(n->codec, nal);
        if (kind != NAL_OTHER) {
            cache_ps(n, nal, nl, kind);
            int s = ps_slot(n->codec, kind);
            if (s >= 0) have |= 1u << s;
        }
        if (nal_vcl(n->codec, nal)) {
            /* The first slice says what the picture is, and the SPS and
             * VPS come before it (H.264 7.4.1.2.3, H.265 7.4.2.4.4), so
             * the slice data, nearly all of the bytes, is not scanned. A
             * PPS between two slices, which H.265 allows and no camera has
             * been seen to send, is then not cached. */
            vcl = 1;
            key = nal_key(n->codec, nal);
            break;
        }
    }
    if (in->discont) {
        n->need_key = 1;
        n->pend_len = 0;
        n->pend_ps = 0;
    }

    if (!vcl) {
        /* Parameter sets / SEI on their own: keep them for the next picture. */
        if (n->pend_len + in->len > PEND_MAX || grow(&n->pend, &n->pend_cap, n->pend_len + in->len) < 0) {
            n->pend_len = 0;
            n->pend_ps = 0;
            return;
        }
        memcpy(n->pend + n->pend_len, in->data, in->len);
        n->pend_len += in->len;
        n->pend_ps |= have;
        return;
    }
    if (n->need_key && !key) {
        n->pend_len = 0;
        n->pend_ps = 0;
        return;
    }
    n->need_key = 0;

    /* Output: [cached parameter sets this keyframe lacks]
     *         + [carried picture-less units] + the AU. */
    have |= n->pend_ps;
    unsigned add = 0;
    size_t ps = 0;
    if (key)
        for (int i = 0; i < AU_NORM_PS_MAX; ++i)
            if (n->ps_len[i] && !(have & (1u << i))) {
                add |= 1u << i;
                ps += sizeof START_CODE + n->ps_len[i];
            }

    vg_au_t out = *in;
    out.key = key;
    out.discont = 0;
    if (ps || n->pend_len) {
        size_t total = ps + n->pend_len + in->len;
        if (grow(&n->out, &n->out_cap, total) < 0) return;
        size_t o = 0;
        for (int i = 0; i < AU_NORM_PS_MAX; ++i) {
            if (!(add & (1u << i))) continue;
            memcpy(n->out + o, START_CODE, sizeof START_CODE);
            o += sizeof START_CODE;
            memcpy(n->out + o, n->ps[i], n->ps_len[i]);
            o += n->ps_len[i];
        }
        memcpy(n->out + o, n->pend, n->pend_len);
        o += n->pend_len;
        memcpy(n->out + o, in->data, in->len);
        out.data = n->out;
        out.len = total;
    }
    n->pend_len = 0;
    n->pend_ps = 0;
    emit(user, &out);
}
