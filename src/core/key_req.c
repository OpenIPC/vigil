/* SPDX-License-Identifier: GPL-3.0-or-later */
/* key_req.c — asking a camera for a keyframe (see key_req.h). */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "disc_ops.h"
#include "disc_proto.h"
#include "discovery.h"
#include "key_req.h"
#include "onvif_proto.h"
#include "vg_thread.h"

/* ---- the policy ------------------------------------------------------------ */

void key_req_reset(key_req_t *k)
{
    k->off = KEY_ON;
    k->ignored_new = 0;
    k->pending = 0;
    k->unanswered = 0;
    k->sent_ms = 0;
    k->win_ms = 0;
    k->win_n = 0;
}

void key_req_want(key_req_t *k) { atomic_store(&k->want, 1); }

/* The pending request has had its time: it went unanswered. */
static int expire(key_req_t *k, int64_t now_ms)
{
    if (!k->pending) return 0;
    if (atomic_load(&k->busy)) {    /* not gone yet: its time starts when it has */
        k->sent_ms = now_ms;
        return 0;
    }
    if (now_ms - k->sent_ms < KEY_ANSWER_MS) return 0;
    k->pending = 0;
    if (++k->unanswered < KEY_IGNORED_N || k->off != KEY_ON) return 0;
    k->off = KEY_IGNORED;
    k->ignored_new = 1;
    return 1;
}

int key_req_due(key_req_t *k, int64_t now_ms)
{
    expire(k, now_ms);
    if (k->ignored_new) {
        k->ignored_new = 0;
        atomic_store(&k->want, 0);
        return KEY_DUE_IGNORED;
    }
    if (!atomic_load(&k->want)) return 0;
    if (k->off != KEY_ON) {
        atomic_store(&k->want, 0);
        return 0;
    }
    /* One out: its keyframe is on its way (the wish stays for after). */
    if (k->pending) return 0;
    if (k->sent_ms && now_ms - k->sent_ms < KEY_MIN_MS) return 0;
    if (!k->win_ms || now_ms - k->win_ms >= 60000) {
        k->win_ms = now_ms;
        k->win_n = 0;
    }
    if (k->win_n >= KEY_PER_MIN) return 0;
    ++k->win_n;
    k->pending = 1;
    k->sent_ms = now_ms;
    atomic_store(&k->want, 0);
    return 1;
}

long key_req_seen(key_req_t *k, int64_t now_ms)
{
    atomic_store(&k->want, 0);
    if (!k->pending) return -1;
    long ms = (long)(now_ms - k->sent_ms);
    if (ms > KEY_ANSWER_MS) {
        expire(k, now_ms);          /* the camera's own keyframe, not an answer */
        return -1;
    }
    k->pending = 0;
    k->unanswered = 0;
    return ms;
}

void key_req_unsent(key_req_t *k)
{
    if (!k->pending) return;
    k->pending = 0;
    if (k->win_n > 0) --k->win_n;
    atomic_store(&k->want, 1);      /* sent_ms stays: tried again a second later */
}

void key_req_refused(key_req_t *k)
{
    k->off = KEY_UNSUPPORTED;
    k->pending = 0;
    atomic_store(&k->want, 0);
}

int key_req_said_no(key_req_t *k)
{
    /* an answer after its time: that request was counted unanswered then */
    if (!k->pending) return 0;
    /* busy, most likely: as a request that went unanswered, and whoever
     * waited still does */
    k->pending = 0;
    if (++k->unanswered >= KEY_IGNORED_N) {
        key_req_refused(k);
        return 1;
    }
    atomic_store(&k->want, 1);
    return 0;
}

/* ---- RTCP ------------------------------------------------------------------- */

unsigned key_sdp_fb(const char *line, int pt)
{
    if (strncmp(line, "a=rtcp-fb:", 10)) return 0;
    const char *p = line + 10;
    if (*p == '*') {
        ++p;
    } else {
        char *end;
        long v = strtol(p, &end, 10);
        if (end == p || v != pt) return 0;
        p = end;
    }
    while (*p == ' ' || *p == '\t') ++p;
    /* "nack pli" (RFC 4585 6.3.1), "ccm fir" (RFC 5104 7.1); a plain
     * "nack" is retransmission, which a TCP stream never needs. */
    if (!strncasecmp(p, "nack", 4) && (p[4] == ' ' || p[4] == '\t')) {
        p += 4;
        while (*p == ' ' || *p == '\t') ++p;
        if (!strncasecmp(p, "pli", 3) && (!p[3] || strchr(" \t\r\n", p[3]))) return KEY_FB_PLI;
    } else if (!strncasecmp(p, "ccm", 3) && (p[3] == ' ' || p[3] == '\t')) {
        p += 3;
        while (*p == ' ' || *p == '\t') ++p;
        if (!strncasecmp(p, "fir", 3) && (!p[3] || strchr(" \t\r\n", p[3]))) return KEY_FB_FIR;
    }
    return 0;
}

static void be32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

size_t key_rtcp(uint8_t *buf, size_t cap, unsigned fb, uint32_t ssrc, uint32_t media_ssrc, uint8_t seq)
{
    int fir = (fb & KEY_FB_FIR) != 0;
    size_t len = 8 + (fir ? 20 : 12);
    if (!(fb & (KEY_FB_PLI | KEY_FB_FIR)) || cap < len) return 0;
    /* RFC 3550 6.1: a compound packet starts with a report; an empty RR. */
    buf[0] = 0x80;                  /* V=2, RC=0 */
    buf[1] = 201;
    buf[2] = 0;
    buf[3] = 1;
    be32(buf + 4, ssrc);
    uint8_t *f = buf + 8;
    if (fir) {                      /* RFC 5104 4.3.1: PSFB FMT 4, the FCI names the SSRC */
        f[0] = 0x80 | 4;
        f[1] = 206;
        f[2] = 0;
        f[3] = 4;
        be32(f + 4, ssrc);
        be32(f + 8, 0);
        be32(f + 12, media_ssrc);
        f[16] = seq;
        f[17] = f[18] = f[19] = 0;
    } else {                        /* RFC 4585 6.3.1: PSFB FMT 1, no FCI */
        f[0] = 0x80 | 1;
        f[1] = 206;
        f[2] = 0;
        f[3] = 2;
        be32(f + 4, ssrc);
        be32(f + 8, media_ssrc);
    }
    return len;
}

/* ---- NETIP ------------------------------------------------------------------- */

int key_netip_body(char *out, size_t cap, uint32_t session, int channel, int sub)
{
    int n = snprintf(out, cap,
                     "{\"Name\":\"OPForceIframe\",\"OPForceIframe\":{\"Channel\":%d,\"Stream\":\"%s\"},"
                     "\"SessionID\":\"0x%08X\"}",
                     channel, sub ? "Extra" : "Main", (unsigned)session);
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

/* ---- ONVIF ------------------------------------------------------------------- */

#define NS_MEDIA  "http://www.onvif.org/ver10/media/wsdl"
#define NS_MEDIA2 "http://www.onvif.org/ver20/media/wsdl"
#define TR2       "xmlns:tr2=\"" NS_MEDIA2 "\""
#define ONVIF_MS  2000

int key_onvif_body(char *out, size_t cap, int media2, const char *token)
{
    char te[160];
    onvif_xml_escape(token, te, sizeof te);
    int n = media2 ? snprintf(out, cap,
                              "<tr2:SetSynchronizationPoint " TR2 "><tr2:ProfileToken>%s</tr2:ProfileToken>"
                              "</tr2:SetSynchronizationPoint>", te)
                   : snprintf(out, cap,
                              "<trt:SetSynchronizationPoint><trt:ProfileToken>%s</trt:ProfileToken>"
                              "</trt:SetSynchronizationPoint>", te);
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

/* A service's XAddr: under capability element `el` (GetCapabilities), or
 * the Service with namespace `ns` (GetServices). 0, or -1. */
static int service_of(const char *xml, size_t len, const char *el, const char *ns, char *out, size_t cap)
{
    size_t c0, c1, after, from = 0;
    if (el && disc_xml_elem(xml, len, el, 0, NULL, &c0, &c1, NULL) == 0 &&
        disc_xml_text(xml + c0, c1 - c0, "XAddr", out, cap, NULL) == 0 && !strncasecmp(out, "http://", 7))
        return 0;
    while (ns && disc_xml_elem(xml, len, "Service", from, NULL, &c0, &c1, &after) == 0) {
        char n[96];
        if (disc_xml_text(xml + c0, c1 - c0, "Namespace", n, sizeof n, NULL) == 0 && !strcmp(n, ns) &&
            disc_xml_text(xml + c0, c1 - c0, "XAddr", out, cap, NULL) == 0 && !strncasecmp(out, "http://", 7))
            return 0;
        from = after;
    }
    out[0] = 0;
    return -1;
}

/* The path of profile `tok`'s RTSP URI (GetStreamUri), "" when it gives
 * none. */
static void uri_path(disc_onvif_t *svc, int m2, const char *tok, char *path, size_t pcap, char *err, size_t cap)
{
    char te[160], body[512], uri[512];
    disc_http_t r;
    path[0] = 0;
    onvif_xml_escape(tok, te, sizeof te);
    if (m2)
        snprintf(body, sizeof body, "<tr2:GetStreamUri " TR2 "><tr2:Protocol>RTSP</tr2:Protocol>"
                 "<tr2:ProfileToken>%s</tr2:ProfileToken></tr2:GetStreamUri>", te);
    else
        snprintf(body, sizeof body, "<trt:GetStreamUri><trt:StreamSetup><tt:Stream>RTP-Unicast</tt:Stream>"
                 "<tt:Transport><tt:Protocol>RTSP</tt:Protocol></tt:Transport></trt:StreamSetup>"
                 "<trt:ProfileToken>%s</trt:ProfileToken></trt:GetStreamUri>", te);
    if (disc_onvif_call(svc, NULL, NULL, body, ONVIF_MS, &r, "GetStreamUri", err, cap) != DISC_OK) return;
    int got = disc_xml_text(r.body, r.len, "Uri", uri, sizeof uri, NULL) == 0;
    free(r.body);
    cam_addr_t u = { 0 };
    char why[64];
    if (got && cam_addr_from_url(uri, &u, why, sizeof why) == 0) snprintf(path, pcap, "%s", u.path);
    cam_addr_wipe(&u);
}

/* The profile of device channel `channel` that streams `path` (the RTSP
 * path played, which the camera's settings may have set to any of its
 * streams); else its stream `sub`, the recorder's slot, as discovery
 * names them (disc_onvif_stream_uris). 0, or -1 with none. */
static int profile_of(disc_onvif_t *svc, int m2, const char *xml, size_t len, int channel, int sub, const char *path,
                      char *tok, size_t cap, char *err, size_t ecap)
{
    char mine[2][64];
    int n = disc_onvif_channel_profiles(xml, len, channel, mine, NULL);
    for (int i = 0; path && path[0] && i < n; ++i) {
        char p[160];
        uri_path(svc, m2, mine[i], p, sizeof p, err, ecap);
        if (p[0] && !strcmp(p, path)) {
            snprintf(tok, cap, "%s", mine[i]);
            return 0;
        }
    }
    if (n > sub) {
        snprintf(tok, cap, "%s", mine[sub]);
        return 0;
    }
    return -1;
}

/* The ways to the stream's SetSynchronizationPoint, from device service
 * `dev`, Media's first (the profiles that named the stream when it was
 * found are Media's), then Media2's: 0 found, 1 none, -1 a call failed
 * and none was found (tried again next time, not taken for "none"). */
static int onvif_find(key_onvif_t *o, disc_onvif_t *dev, int channel, int sub, const char *path, char *err,
                      size_t cap)
{
    disc_http_t r;
    char media[192] = "", media2[192] = "";
    disc_rc_t rc = disc_onvif_call(dev, NULL, NULL,
                                   "<tds:GetCapabilities><tds:Category>Media</tds:Category></tds:GetCapabilities>",
                                   ONVIF_MS, &r, "GetCapabilities", err, cap);
    if (rc == DISC_EAUTH) return -1;
    if (rc == DISC_OK) {
        service_of(r.body, r.len, "Media", NULL, media, sizeof media);
        free(r.body);
    }
    disc_rc_t rs = disc_onvif_call(dev, NULL, NULL,
                                   "<tds:GetServices><tds:IncludeCapability>false</tds:IncludeCapability>"
                                   "</tds:GetServices>", ONVIF_MS, &r, "GetServices", err, cap);
    if (rs == DISC_OK) {
        if (!media[0]) service_of(r.body, r.len, NULL, NS_MEDIA, media, sizeof media);
        service_of(r.body, r.len, NULL, NS_MEDIA2, media2, sizeof media2);
        free(r.body);
    } else if (rc != DISC_OK) {
        return -1;
    }
    int failed = rs != DISC_OK && rs != DISC_EUNSUPPORTED;
    o->n = 0;
    for (int m2 = 0; m2 < 2; ++m2) {
        const char *xa = m2 ? media2 : media;
        if (!xa[0]) continue;
        disc_onvif_t svc;
        if (disc_onvif_init(&svc, xa, dev->host, dev->user, dev->pass) < 0) continue;
        svc.clock_offset = dev->clock_offset;
        svc.stop = dev->stop;
        rc = disc_onvif_call(&svc, NULL, NULL,
                             m2 ? "<tr2:GetProfiles " TR2 "><tr2:Type>All</tr2:Type></tr2:GetProfiles>"
                                : "<trt:GetProfiles/>",
                             ONVIF_MS, &r, "GetProfiles", err, cap);
        if (rc != DISC_OK) {
            if (rc != DISC_EUNSUPPORTED) failed = 1;
            continue;
        }
        int ok = profile_of(&svc, m2, r.body, r.len, channel, sub, path, o->way[o->n].token,
                            sizeof o->way[0].token, err, cap) == 0;
        free(r.body);
        if (!ok) continue;
        snprintf(o->way[o->n].xaddr, sizeof o->way[0].xaddr, "%s", xa);
        o->way[o->n].media2 = m2;
        ++o->n;
    }
    if (o->n) {
        o->cur = 0;
        o->clock_offset = dev->clock_offset;
        snprintf(o->reach, sizeof o->reach, "%s", dev->host);
        o->found = 1;
        return 0;
    }
    if (failed) return -1;
    if (!media[0] && !media2[0]) snprintf(err, cap, "no ONVIF media service");
    else snprintf(err, cap, "no ONVIF profile for its %s stream", sub ? "sub" : "main");
    return 1;
}

int key_onvif_request(key_onvif_t *o, const cam_addr_t *a, int sub, const volatile int *stop, char *err,
                      size_t cap)
{
    char user[CAM_USER_MAX], pass[CAM_PASS_MAX], host[128], url[160];
    if (o->found < 0) return 1;
    if (cam_addr_login(a, "admin", host, sizeof host, user, sizeof user, pass, sizeof pass) < 0) {
        snprintf(err, cap, "no host");
        return 1;
    }
    int rc = -1;
    if (!o->found) {
        cam_addr_onvif_url(a, url, sizeof url);
        char cand[3][192];
        int n = 0;
        if (url[0]) {
            snprintf(cand[n++], sizeof cand[0], "%s", url);
        } else {
            char x[160];
            if (disc_xaddr_of(host, x, sizeof x) == 0 && !strncasecmp(x, "http://", 7))
                snprintf(cand[n++], sizeof cand[0], "%s", x);
            /* Not this recorder's own ONVIF server, which would pass the
             * request back to the channel. */
            if (strncmp(host, "127.", 4) && strcmp(host, "localhost")) {
                snprintf(cand[n++], sizeof cand[0], "http://%s/onvif/device_service", host);
                snprintf(cand[n++], sizeof cand[0], "http://%s:8899/onvif/device_service", host);
            }
        }
        snprintf(err, cap, "no ONVIF device service");
        int none = 1;
        for (int i = 0; i < n && !(stop && *stop) && !o->found; ++i) {
            disc_onvif_t dev;
            if (disc_onvif_init(&dev, cand[i], url[0] ? NULL : host, user, pass) < 0) continue;
            dev.stop = stop;
            disc_onvif_clock(&dev);
            int f = onvif_find(o, &dev, a->channel, sub, a->path, err, cap);
            if (f < 0) none = 0;    /* there, but it failed: try again next time */
            if (f == 0) break;
        }
        if (!o->found) {
            if (none && !(stop && *stop)) o->found = -1;
            rc = none ? 1 : -1;
            goto out;
        }
    }
    /* A service that does not have the call gives way to the other
     * (a camera may list its profiles in Media and take the call only in
     * Media2). */
    while (o->cur < o->n && !(stop && *stop)) {
        disc_onvif_t svc;
        if (disc_onvif_init(&svc, o->way[o->cur].xaddr, o->reach, user, pass) < 0) {
            snprintf(err, cap, "bad media address");
            ++o->cur;
            continue;
        }
        svc.clock_offset = o->clock_offset;
        svc.stop = stop;
        char body[320];
        if (key_onvif_body(body, sizeof body, o->way[o->cur].media2, o->way[o->cur].token) < 0) {
            snprintf(err, cap, "profile token too long");
            ++o->cur;
            continue;
        }
        disc_http_t r;
        disc_rc_t d = disc_onvif_call(&svc, NULL, NULL, body, ONVIF_MS, &r, "SetSynchronizationPoint", err, cap);
        if (d == DISC_OK) {
            free(r.body);
            rc = 0;
            goto out;
        }
        if (d != DISC_EUNSUPPORTED) goto out;   /* rc -1: no answer, tried again next time */
        ++o->cur;
    }
    if (o->cur >= o->n) {
        o->found = -1;
        rc = 1;
    }
out:
    memset(pass, 0, sizeof pass);
    return rc;
}

/* ---- the job ------------------------------------------------------------------- */

static void *job_main(void *arg)
{
    vg_thread_name("key-req");
    key_job_t *j = arg;
    j->rc = j->fn(j->arg, &j->quit);
    if (j->k) atomic_store(&j->k->busy, 0);
    atomic_store(&j->done, 1);
    return NULL;
}

int key_job_result(key_job_t *j, int *rc)
{
    if (!j->up || !atomic_load(&j->done)) return 0;
    pthread_join(j->th, NULL);
    j->up = 0;
    atomic_store(&j->done, 0);
    *rc = j->rc;
    return 1;
}

int key_job_start(key_job_t *j, int (*fn)(void *, const volatile int *), void *arg, int *last)
{
    int rc;
    if (j->up) {
        if (!key_job_result(j, &rc)) return 1;
        if (last) *last = rc;
    }
    j->quit = 0;
    j->fn = fn;
    j->arg = arg;
    atomic_store(&j->done, 0);
    if (j->k) atomic_store(&j->k->busy, 1);
    if (pthread_create(&j->th, NULL, job_main, j) != 0) {
        if (j->k) atomic_store(&j->k->busy, 0);
        return -1;
    }
    j->up = 1;
    return 0;
}

void key_job_stop(key_job_t *j)
{
    if (!j->up) return;
    j->quit = 1;
    pthread_join(j->th, NULL);
    if (j->k) atomic_store(&j->k->busy, 0);
    j->up = 0;
    atomic_store(&j->done, 0);
}
