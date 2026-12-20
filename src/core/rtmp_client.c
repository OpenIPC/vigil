/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rtmp_client.c — one RTMP connection (rtmp_client.h). */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "rtmp_client.h"
#include "vg_random.h"

#define READ_CHUNK  16384
#define IN_MAX      (RTMP_MSG_MAX + 64)

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int stopped(const rtmp_conn_t *c) { return c->stop && *c->stop; }

static void be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/* Exactly `n` bytes before `deadline`. */
static int read_full(rtmp_conn_t *c, uint8_t *p, size_t n, int64_t deadline)
{
    while (n) {
        if (stopped(c)) {
            snprintf(c->err, sizeof c->err, "stopped");
            return -1;
        }
        if (now_ms() > deadline) {
            snprintf(c->err, sizeof c->err, "the server did not answer the handshake");
            return -1;
        }
        ssize_t k = vg_conn_read(c->c, p, n, c->err, sizeof c->err);
        if (k < 0) return -1;
        p += k;
        n -= (size_t)k;
    }
    return 0;
}

static int send_msg(rtmp_conn_t *c, unsigned csid, uint32_t ts, uint8_t type, uint32_t msid, const uint8_t *p,
                    size_t len, int write_ms)
{
    size_t room = rtmp_chunk_room(len, RTMP_CHUNK_OUT);
    if (room > c->out_cap) {
        uint8_t *nb = realloc(c->out, room);
        if (!nb) {
            snprintf(c->err, sizeof c->err, "out of memory");
            return -1;
        }
        c->out = nb;
        c->out_cap = room;
    }
    size_t n = rtmp_chunk_pack(c->out, c->out_cap, csid, ts, type, msid, p, len, RTMP_CHUNK_OUT);
    if (!n) {
        snprintf(c->err, sizeof c->err, "a message of %zu bytes is too large", len);
        return -1;
    }
    return vg_conn_write(c->c, c->out, n, write_ms, c->stop, c->err, sizeof c->err);
}

static int send_cmd(rtmp_conn_t *c, uint32_t msid, const amf_w_t *w)
{
    if (w->err) {
        snprintf(c->err, sizeof c->err, "a command too long (the address?)");
        return -1;
    }
    return send_msg(c, RTMP_CSID_CMD, 0, RTMP_MSG_CMD, msid, w->p, w->len, 5000);
}

static int send_ctrl(rtmp_conn_t *c, uint8_t type, const uint8_t *p, size_t n)
{
    return send_msg(c, RTMP_CSID_CTRL, 0, type, 0, p, n, 5000);
}

/* A message, as it comes: the control ones acted on. */
static int poll_raw(rtmp_conn_t *c, rtmp_msg_t *m, int wait_ms)
{
    int64_t deadline = now_ms() + wait_ms;
    for (;;) {
        int done = 0;
        if (c->in_len) {
            long k = rtmp_rx_feed(&c->rx, c->in, c->in_len, m, &done);
            if (k < 0) {
                snprintf(c->err, sizeof c->err, "%s", c->rx.err);
                return -1;
            }
            if (k > 0) {
                memmove(c->in, c->in + k, c->in_len - (size_t)k);
                c->in_len -= (size_t)k;
            }
            if (done) {
                if (m->type == RTMP_MSG_WIN_ACK && m->len >= 4)
                    c->win = (uint32_t)m->data[0] << 24 | m->data[1] << 16 | m->data[2] << 8 | m->data[3];
                if (m->type == RTMP_MSG_USER && m->len >= 6 && m->data[0] == 0 && m->data[1] == 6) {
                    uint8_t pong[6] = { 0, 7 };
                    memcpy(pong + 2, m->data + 2, 4);
                    if (send_ctrl(c, RTMP_MSG_USER, pong, sizeof pong) < 0) return -1;
                }
                return 1;
            }
            if (k > 0) continue;            /* a chunk taken, the message not whole */
        }
        if (stopped(c)) {
            snprintf(c->err, sizeof c->err, "stopped");
            return -1;
        }
        int left = (int)(deadline - now_ms());
        if (left < 0) return 0;
        if (!vg_conn_readable(c->c, left > 1000 ? 1000 : left)) continue;
        /* Room for what is read: a whole chunk of the largest message
         * the server may send, no more. */
        if (c->in_cap - c->in_len < READ_CHUNK) {
            size_t nc = c->in_cap ? c->in_cap * 2 : 2 * READ_CHUNK;
            if (nc > IN_MAX) nc = IN_MAX;
            if (nc - c->in_len < 1) {
                snprintf(c->err, sizeof c->err, "the server sends more than a message at once");
                return -1;
            }
            uint8_t *nb = realloc(c->in, nc);
            if (!nb) {
                snprintf(c->err, sizeof c->err, "out of memory");
                return -1;
            }
            c->in = nb;
            c->in_cap = nc;
        }
        ssize_t k = vg_conn_read(c->c, c->in + c->in_len, c->in_cap - c->in_len, c->err, sizeof c->err);
        if (k < 0) return -1;
        c->in_len += (size_t)k;
        c->got += (uint64_t)k;
        if (c->win && c->got - c->acked >= c->win / 2) {
            uint8_t a[4];
            be32(a, (uint32_t)c->got);
            if (send_ctrl(c, RTMP_MSG_ACK, a, 4) < 0) return -1;
            c->acked = c->got;
        }
    }
}

/* A status that ends the stream, or refuses it. */
static int status_bad(const char *code)
{
    return strstr(code, "Error") || strstr(code, "Failed") || strstr(code, "BadName") || strstr(code, "NotFound") ||
           strstr(code, "Rejected") || strstr(code, "Unpublish") || !strcmp(code, "NetStream.Play.Stop") ||
           strstr(code, "Closed");
}

static void say_status(rtmp_conn_t *c, const amf_cmd_t *a, const char *what)
{
    if (a->code[0] && a->desc[0]) snprintf(c->err, sizeof c->err, "%s: %s: %s", what, a->code, a->desc);
    else if (a->code[0] || a->desc[0]) snprintf(c->err, sizeof c->err, "%s: %s", what, a->code[0] ? a->code : a->desc);
    else snprintf(c->err, sizeof c->err, "%s: refused", what);
}

/* The answer to transaction `txn`: 0 (_result, *out), -1 (_error or lost). */
static int wait_result(rtmp_conn_t *c, double txn, const char *what, int64_t deadline, amf_cmd_t *out)
{
    rtmp_msg_t m;
    for (;;) {
        int left = (int)(deadline - now_ms());
        if (left <= 0) {
            snprintf(c->err, sizeof c->err, "%s: no answer from the server", what);
            return -1;
        }
        int rc = poll_raw(c, &m, left);
        if (rc < 0) return -1;
        if (rc == 0 || m.type != RTMP_MSG_CMD) continue;
        amf_cmd_t a;
        if (amf_cmd_parse(m.data, m.len, &a) < 0 || a.txn != txn) continue;
        if (!strcmp(a.name, "_result")) {
            *out = a;
            return 0;
        }
        if (!strcmp(a.name, "_error")) {
            say_status(c, &a, what);
            return -1;
        }
    }
}

/* onStatus with `ok` (a prefix), or -1. */
static int wait_status(rtmp_conn_t *c, const char *ok, const char *what, int64_t deadline)
{
    rtmp_msg_t m;
    for (;;) {
        int left = (int)(deadline - now_ms());
        if (left <= 0) {
            snprintf(c->err, sizeof c->err, "%s: no answer from the server", what);
            return -1;
        }
        int rc = poll_raw(c, &m, left);
        if (rc < 0) return -1;
        if (rc == 0) continue;
        if (m.type != RTMP_MSG_CMD) continue;
        amf_cmd_t a;
        if (amf_cmd_parse(m.data, m.len, &a) < 0) continue;
        if (!strcmp(a.name, "_error") || (!strcmp(a.name, "onStatus") && status_bad(a.code))) {
            say_status(c, &a, what);
            return -1;
        }
        if (!strcmp(a.name, "onStatus") && !strncmp(a.code, ok, strlen(ok))) return 0;
    }
}

int rtmp_open(rtmp_conn_t *c, const rtmp_url_t *u, int publish, int timeout_ms, const volatile int *stop)
{
    memset(c, 0, sizeof *c);
    c->stop = stop;
    rtmp_rx_init(&c->rx);
    int64_t deadline = now_ms() + timeout_ms;
    c->c = vg_conn_open(u->host, u->port, u->tls, publish ? QOS_VIDEO : QOS_CAMERA, timeout_ms, stop, c->err,
                        sizeof c->err);
    if (!c->c) return -1;

    /* The handshake: C0 C1, S0 S1, C2 (S1 again), S2. */
    uint8_t *hs = malloc(1 + 2 * RTMP_HS_SIZE);
    if (!hs) {
        snprintf(c->err, sizeof c->err, "out of memory");
        return -1;
    }
    vg_random(hs + 1 + RTMP_HS_SIZE, RTMP_HS_SIZE - 8, VG_RAND_WEAK);
    rtmp_hs_c0c1(hs, hs + 1 + RTMP_HS_SIZE);
    int rc = vg_conn_write(c->c, hs, 1 + RTMP_HS_SIZE, 5000, stop, c->err, sizeof c->err);
    if (rc == 0) rc = read_full(c, hs, 1 + RTMP_HS_SIZE, deadline);
    if (rc == 0 && !rtmp_hs_s0_ok(hs[0])) {
        snprintf(c->err, sizeof c->err, "not an RTMP server (it answered %u to version 3)", hs[0]);
        rc = -1;
    }
    if (rc == 0) rc = vg_conn_write(c->c, hs + 1, RTMP_HS_SIZE, 5000, stop, c->err, sizeof c->err);
    if (rc == 0) rc = read_full(c, hs + 1, RTMP_HS_SIZE, deadline);     /* S2: not checked, as players do */
    free(hs);
    if (rc < 0) return -1;

    uint8_t cs[4];
    be32(cs, RTMP_CHUNK_OUT);
    if (send_ctrl(c, RTMP_MSG_CHUNK_SIZE, cs, 4) < 0) return -1;

    uint8_t buf[2048];
    amf_w_t w = { buf, 0, sizeof buf, 0 };
    amf_str(&w, "connect");
    amf_num(&w, 1);
    amf_obj_begin(&w);
    amf_key(&w, "app");
    amf_str(&w, u->app);
    amf_key(&w, "type");
    amf_str(&w, "nonprivate");
    amf_key(&w, "flashVer");
    amf_str(&w, publish ? "FMLE/3.0 (compatible; vigil)" : "LNX 9,0,124,2");
    amf_key(&w, "tcUrl");
    amf_str(&w, u->tc_url);
    if (!publish) {
        amf_key(&w, "fpad");
        amf_bool(&w, 0);
        amf_key(&w, "capabilities");
        amf_num(&w, 15);
        amf_key(&w, "audioCodecs");
        amf_num(&w, 0x0FFF);
        amf_key(&w, "videoCodecs");
        amf_num(&w, 0x00FF);
        amf_key(&w, "videoFunction");
        amf_num(&w, 1);
    }
    amf_key(&w, "fourCcList");
    amf_array_begin(&w, 2);
    amf_str(&w, "hvc1");
    amf_str(&w, "avc1");
    amf_obj_end(&w);
    amf_cmd_t a;
    if (send_cmd(c, 0, &w) < 0 || wait_result(c, 1, "connect", deadline, &a) < 0) return -1;

    double txn = 2;
    if (publish) {
        w.len = 0;
        amf_str(&w, "releaseStream");
        amf_num(&w, txn++);
        amf_null(&w);
        amf_str(&w, u->stream);
        if (send_cmd(c, 0, &w) < 0) return -1;
        w.len = 0;
        amf_str(&w, "FCPublish");
        amf_num(&w, txn++);
        amf_null(&w);
        amf_str(&w, u->stream);
        if (send_cmd(c, 0, &w) < 0) return -1;
    }
    w.len = 0;
    double cs_txn = txn++;
    amf_str(&w, "createStream");
    amf_num(&w, cs_txn);
    amf_null(&w);
    if (send_cmd(c, 0, &w) < 0 || wait_result(c, cs_txn, "createStream", deadline, &a) < 0) return -1;
    if (!a.has_num || a.num < 1 || a.num > 0xFFFFFF) {
        snprintf(c->err, sizeof c->err, "createStream: the server gave no stream");
        return -1;
    }
    c->msid = (uint32_t)a.num;

    w.len = 0;
    amf_str(&w, publish ? "publish" : "play");
    amf_num(&w, txn++);
    amf_null(&w);
    amf_str(&w, u->stream);
    if (publish) amf_str(&w, "live");
    else amf_num(&w, -1000);            /* live, else the recorded one */
    if (send_cmd(c, c->msid, &w) < 0) return -1;
    if (!publish) {
        /* SetBufferLength 1 s, as players send it. */
        uint8_t sb[10] = { 0, 3 };
        be32(sb + 2, c->msid);
        be32(sb + 6, 1000);
        if (send_ctrl(c, RTMP_MSG_USER, sb, sizeof sb) < 0) return -1;
    }
    return wait_status(c, publish ? "NetStream.Publish.Start" : "NetStream.Play.Start", publish ? "publish" : "play",
                       deadline);
}

void rtmp_close(rtmp_conn_t *c)
{
    if (c->c) vg_conn_close(c->c);
    c->c = NULL;
    rtmp_rx_free(&c->rx);
    free(c->in);
    free(c->out);
    c->in = c->out = NULL;
    c->in_len = c->in_cap = c->out_cap = 0;
}

int rtmp_send_av(rtmp_conn_t *c, uint8_t type, uint32_t ts, const uint8_t *head, size_t hl, const uint8_t *body,
                 size_t bl, int write_ms)
{
    size_t len = hl + bl;
    if (len > 0xFFFFFF) {
        snprintf(c->err, sizeof c->err, "a frame of %zu bytes is more than RTMP carries", len);
        return -1;
    }
    size_t room = rtmp_chunk_room(len, RTMP_CHUNK_OUT);
    if (room > c->out_cap) {
        uint8_t *nb = realloc(c->out, room);
        if (!nb) {
            snprintf(c->err, sizeof c->err, "out of memory");
            return -1;
        }
        c->out = nb;
        c->out_cap = room;
    }
    /* The chunks written straight from the two parts: the header bytes,
     * then the body's, a chunk header each RTMP_CHUNK_OUT. */
    unsigned csid = type == RTMP_MSG_AUDIO ? RTMP_CSID_AUDIO : RTMP_CSID_VIDEO;
    uint8_t first[RTMP_CHUNK_OUT];
    size_t f = len < RTMP_CHUNK_OUT ? len : RTMP_CHUNK_OUT, fh = hl < f ? hl : f;
    if (fh) memcpy(first, head, fh);
    if (f > fh) memcpy(first + fh, body, f - fh);
    size_t n = rtmp_chunk_pack(c->out, c->out_cap, csid, ts, type, c->msid, first, f, RTMP_CHUNK_OUT);
    if (!n) {
        snprintf(c->err, sizeof c->err, "cannot pack a frame");
        return -1;
    }
    /* rtmp_chunk_pack wrote the type 0 header for a message of f bytes:
     * its length field is the whole message's. */
    size_t lo = 4;
    c->out[lo] = (uint8_t)(len >> 16);
    c->out[lo + 1] = (uint8_t)(len >> 8);
    c->out[lo + 2] = (uint8_t)len;
    int ext = ts >= 0xFFFFFF;
    size_t at = f;
    while (at < len) {
        c->out[n++] = (uint8_t)(0xC0 | csid);
        if (ext) {
            be32(c->out + n, ts);
            n += 4;
        }
        size_t k = len - at < RTMP_CHUNK_OUT ? len - at : RTMP_CHUNK_OUT;
        size_t from_head = at < hl ? (hl - at < k ? hl - at : k) : 0;
        if (from_head) memcpy(c->out + n, head + at, from_head);
        if (k > from_head) memcpy(c->out + n + from_head, body + (at + from_head - hl), k - from_head);
        n += k;
        at += k;
    }
    return vg_conn_write(c->c, c->out, n, write_ms, c->stop, c->err, sizeof c->err);
}

int rtmp_send_meta(rtmp_conn_t *c, vg_codec_t codec, unsigned w_, unsigned h, int audio_aac, unsigned arate,
                   unsigned achannels)
{
    uint8_t buf[512];
    amf_w_t w = { buf, 0, sizeof buf, 0 };
    amf_str(&w, "@setDataFrame");
    amf_str(&w, "onMetaData");
    amf_ecma_begin(&w, audio_aac ? 8 : 4);
    amf_key(&w, "width");
    amf_num(&w, w_);
    amf_key(&w, "height");
    amf_num(&w, h);
    amf_key(&w, "videocodecid");
    amf_num(&w, codec == VG_CODEC_H265 ? (double)0x68766331u : 7);   /* Enhanced RTMP: the FourCC as a number */
    amf_key(&w, "encoder");
    amf_str(&w, "vigil");
    if (audio_aac) {
        amf_key(&w, "audiocodecid");
        amf_num(&w, 10);
        amf_key(&w, "audiosamplerate");
        amf_num(&w, arate);
        amf_key(&w, "audiosamplesize");
        amf_num(&w, 16);
        amf_key(&w, "stereo");
        amf_bool(&w, achannels > 1);
    }
    amf_obj_end(&w);
    if (w.err) return -1;
    return send_msg(c, RTMP_CSID_DATA, 0, RTMP_MSG_DATA, c->msid, w.p, w.len, 5000);
}

int rtmp_poll(rtmp_conn_t *c, rtmp_msg_t *m, int wait_ms)
{
    int rc = poll_raw(c, m, wait_ms);
    if (rc != 1 || m->type != RTMP_MSG_CMD) return rc;
    amf_cmd_t a;
    if (amf_cmd_parse(m->data, m->len, &a) == 0 && !strcmp(a.name, "onStatus") && status_bad(a.code)) {
        say_status(c, &a, "the server ended the stream");
        return -1;
    }
    return 1;
}
