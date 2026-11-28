/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rtp_audio.c — a camera's audio track over RTP (see rtp_audio.h). */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "audio_fmt.h"
#include "rtp_audio.h"

#define AU_MAX  (64u << 10)     /* the largest AAC access unit taken */

/* The value of `key` in an fmtp parameter list ("a=1; b=2"), or "". */
static void fmtp_get(const char *fmtp, const char *key, char *out, size_t cap)
{
    out[0] = 0;
    size_t kl = strlen(key);
    for (const char *p = fmtp; p && *p;) {
        while (*p == ' ' || *p == ';') ++p;
        if (!strncasecmp(p, key, kl) && p[kl] == '=') {
            p += kl + 1;
            size_t n = strcspn(p, "; \r\n");
            if (n >= cap) n = cap - 1;
            memcpy(out, p, n);
            out[n] = 0;
            return;
        }
        p = strchr(p, ';');
    }
}

static int hex_val(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    c = tolower(c);
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

int rtp_audio_fmt(rtp_audio_fmt_t *f, int pt, const char *rtpmap, const char *fmtp, char *other, size_t ocap)
{
    memset(f, 0, sizeof *f);
    f->pt = pt;
    if (other && ocap) other[0] = 0;
    char name[32] = "";
    unsigned rate = 0, ch = 1;
    if (rtpmap) {
        size_t n = strcspn(rtpmap, "/ \r\n");
        if (n >= sizeof name) n = sizeof name - 1;
        memcpy(name, rtpmap, n);
        name[n] = 0;
        const char *s = rtpmap + n;
        if (*s == '/') {
            rate = (unsigned)strtoul(s + 1, (char **)&s, 10);
            if (*s == '/') ch = (unsigned)strtoul(s + 1, NULL, 10);
        }
    } else if (pt == 0 || pt == 8) {        /* RFC 3551's static types */
        snprintf(name, sizeof name, "%s", pt ? "PCMA" : "PCMU");
        rate = 8000;
    } else {
        snprintf(name, sizeof name, "payload type %d", pt);
    }
    if (!ch || ch > 8) ch = 1;
    vg_audio_info_t *ai = &f->info;
    ai->rate = rate;
    ai->channels = ch;
    if (!strcasecmp(name, "PCMA") || !strcasecmp(name, "PCMU")) {
        ai->codec = toupper((unsigned char)name[3]) == 'A' ? VG_AUDIO_PCMA : VG_AUDIO_PCMU;
    } else if (!strcasecmp(name, "MPEG4-GENERIC") && fmtp) {
        char v[2 * VG_AUDIO_CONFIG_MAX + 2];
        fmtp_get(fmtp, "mode", v, sizeof v);
        int hbr = !strcasecmp(v, "AAC-hbr"), lbr = !strcasecmp(v, "AAC-lbr");
        fmtp_get(fmtp, "sizelength", v, sizeof v);
        f->sizelength = (unsigned)atoi(v);
        fmtp_get(fmtp, "indexlength", v, sizeof v);
        f->indexlength = (unsigned)atoi(v);
        fmtp_get(fmtp, "indexdeltalength", v, sizeof v);
        f->indexdeltalength = (unsigned)atoi(v);
        fmtp_get(fmtp, "config", v, sizeof v);
        size_t hl = strlen(v);
        for (size_t i = 0; i + 1 < hl && ai->config_len < VG_AUDIO_CONFIG_MAX; i += 2) {
            int a = hex_val((unsigned char)v[i]), b = hex_val((unsigned char)v[i + 1]);
            if (a < 0 || b < 0) break;
            ai->config[ai->config_len++] = (uint8_t)(a << 4 | b);
        }
        aac_asc_t asc;
        if ((hbr || lbr) && f->sizelength >= 6 && f->sizelength <= 16 && f->indexlength <= 8 &&
            f->indexdeltalength <= 8 && aac_asc_parse(ai->config, ai->config_len, &asc) == 0) {
            ai->codec = VG_AUDIO_AAC;
            if (!ai->rate) ai->rate = asc.rate;
            if (asc.channels) ai->channels = asc.channels;
        }
    } else if (!strcasecmp(name, "opus")) {
        /* Always "opus/48000/2" (RFC 7587 7): what is sent is in
         * sprop-stereo, mono unless it says 1. */
        char v[8];
        fmtp_get(fmtp, "sprop-stereo", v, sizeof v);
        ai->codec = VG_AUDIO_OPUS;
        ai->rate = 48000;
        ai->channels = atoi(v) == 1 ? 2 : 1;
    }
    if (ai->codec != VG_AUDIO_NONE && ai->rate >= 4000 && ai->rate <= 96000) return 1;
    if (other && ocap) {
        if (rtpmap) snprintf(other, ocap, "%.*s", (int)strcspn(rtpmap, " \r\n"), rtpmap);
        else snprintf(other, ocap, "%s", name);
    }
    memset(&f->info, 0, sizeof f->info);
    return 0;
}

int audio_depay_init(audio_depay_t *d, const rtp_audio_fmt_t *f)
{
    memset(d, 0, sizeof *d);
    d->f = *f;
    if (f->info.codec == VG_AUDIO_AAC) {
        d->cap = 2048;
        d->buf = malloc(d->cap);
        if (!d->buf) return -1;
    }
    return 0;
}

void audio_depay_free(audio_depay_t *d)
{
    free(d->buf);
    memset(d, 0, sizeof *d);
}

static unsigned bits_at(const uint8_t *p, size_t bitpos, unsigned n)
{
    unsigned v = 0;
    for (unsigned i = 0; i < n; ++i, ++bitpos) v = v << 1 | ((p[bitpos >> 3] >> (7 - (bitpos & 7))) & 1u);
    return v;
}

/* RFC 3640 3.2/3.3: AU-headers-length (bits), the AU headers, the AUs. */
static int push_aac(audio_depay_t *d, const uint8_t *p, size_t n, uint32_t ts, int marker, audio_depay_cb cb,
                    void *user)
{
    unsigned spf = aac_au_samples(&d->f.info);
    if (n < 2) return -1;
    size_t hbits = (size_t)p[0] << 8 | p[1];
    size_t hbytes = (hbits + 7) / 8;
    if (2 + hbytes > n || !hbits) return -1;
    const uint8_t *h = p + 2, *data = p + 2 + hbytes;
    size_t left = n - 2 - hbytes, pos = 0;
    unsigned first = d->f.sizelength + d->f.indexlength, next = d->f.sizelength + d->f.indexdeltalength;
    if (d->frag && ts != d->frag_ts) {
        /* The access unit's last part never came: a new one begins here. */
        d->frag = 0;
        d->discont = 1;
    }
    if (d->frag) {
        /* The rest of an access unit: one header giving its whole size. */
        size_t size = bits_at(h, 0, d->f.sizelength);
        if (size != d->want || d->len + left > d->want) {
            d->frag = 0;
            d->discont = 1;
            return -1;
        }
        memcpy(d->buf + d->len, data, left);
        d->len += left;
        if (d->len == d->want || marker) {
            int whole = d->len == d->want;
            d->frag = 0;
            if (!whole) { d->discont = 1; return -1; }
            cb(user, d->buf, d->len, ts, spf, d->discont);
            d->discont = 0;
        }
        return 0;
    }
    for (unsigned i = 0; pos + (i ? next : first) <= hbits; ++i) {
        unsigned hb = i ? next : first;
        size_t size = bits_at(h, pos, d->f.sizelength);
        pos += hb;
        if (!size) continue;
        if (size > left) {
            /* The first part of an access unit larger than a packet. */
            /* With the marker it can only be a last part, its first lost. */
            if (i != 0 || pos + next <= hbits || size > AU_MAX || marker) {
                d->discont = 1;
                return -1;
            }
            if (size > d->cap) {
                uint8_t *b = realloc(d->buf, size);
                if (!b) return -1;
                d->buf = b;
                d->cap = size;
            }
            memcpy(d->buf, data, left);
            d->len = left;
            d->want = size;
            d->frag = 1;
            d->frag_ts = ts;
            return 0;
        }
        cb(user, data, size, ts + i * spf, spf, d->discont);
        d->discont = 0;
        data += size;
        left -= size;
    }
    return 0;
}

int audio_depay_push(audio_depay_t *d, const uint8_t *pkt, size_t len, audio_depay_cb cb, void *user)
{
    if (len < 12 || (pkt[0] >> 6) != 2) goto bad;
    size_t off = 12 + (size_t)(pkt[0] & 0x0F) * 4;
    if (pkt[0] & 0x10) {                    /* header extension */
        if (off + 4 > len) goto bad;
        off += 4 + ((size_t)pkt[off + 2] << 8 | pkt[off + 3]) * 4;
    }
    size_t end = len;
    if (pkt[0] & 0x20) {                    /* padding */
        if (pkt[len - 1] > len - off) goto bad;
        end -= pkt[len - 1];
    }
    if (off > end || (pkt[1] & 0x7F) != d->f.pt) goto bad;
    int marker = pkt[1] >> 7;
    uint16_t seq = (uint16_t)(pkt[2] << 8 | pkt[3]);
    uint32_t ts = (uint32_t)pkt[4] << 24 | (uint32_t)pkt[5] << 16 | (uint32_t)pkt[6] << 8 | pkt[7];
    if (d->have_seq && seq != (uint16_t)(d->seq + 1)) {
        uint16_t gap = (uint16_t)(seq - d->seq - 1);
        if (gap < 0x8000) {
            d->lost += gap;
            d->discont = 1;
            d->frag = 0;                    /* an access unit with a hole */
        } else {
            return 0;                       /* late or repeated: dropped */
        }
    }
    d->seq = seq;
    d->have_seq = 1;
    const uint8_t *p = pkt + off;
    size_t n = end - off;
    if (!n) return 0;
    switch (d->f.info.codec) {
    case VG_AUDIO_PCMA:
    case VG_AUDIO_PCMU:
        cb(user, p, n, ts, (unsigned)(n / d->f.info.channels), d->discont);
        d->discont = 0;
        return 0;
    case VG_AUDIO_OPUS: {
        unsigned s = opus_packet_samples(p, n);
        if (!s) goto bad;
        cb(user, p, n, ts, s, d->discont);
        d->discont = 0;
        return 0;
    }
    case VG_AUDIO_AAC:
        if (push_aac(d, p, n, ts, marker, cb, user) < 0) goto bad;
        return 0;
    default:
        goto bad;
    }
bad:
    ++d->bad;
    return -1;
}
