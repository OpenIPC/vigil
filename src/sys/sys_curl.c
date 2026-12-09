/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sys_curl.c — mail, DDNS and the alarm center through curl (sys_curl.h). */
#define _DEFAULT_SOURCE
#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#include "cJSON.h"
#include "sha1.h"
#include "vg_qos.h"
#include "sys.h"
#include "sys_curl.h"
#include "hook_tmpl.h"

#ifndef VIGIL_VERSION
#define VIGIL_VERSION "dev"
#endif

#define CA_BUNDLE "/etc/ssl/certs/ca-certificates.crt"

int curl_available(void) { return sys_have("curl"); }

/* A private file under /tmp with `data`; its real path into `path`. */
static int temp_file(const char *what, const char *data, char *path, size_t cap)
{
    char rel[64], p[512];
    snprintf(rel, sizeof rel, "/tmp/vigil-%s.XXXXXX", what);
    snprintf(path, cap, "%s", sys_path(p, sizeof p, rel));
    int fd = mkstemp(path);
    if (fd < 0) return -1;
    fchmod(fd, 0600);
    size_t len = strlen(data);
    for (size_t done = 0; done < len;) {
        ssize_t n = write(fd, data + done, len - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            close(fd);
            unlink(path);
            return -1;
        }
        done += (size_t)n;
    }
    close(fd);
    return 0;
}

/* Common options; curl's TLS checks the server against the firmware's CA
 * bundle when it is there. The traffic class's DSCP (vg_qos.h) goes as
 * ip-tos, which curl has since 8.9; only when it is set, so that an older
 * curl still works with QoS off. */
static void base_opts(char *cfg, size_t cap, qos_class_t cls)
{
    char ca[512];
    size_t l = strlen(cfg);
    snprintf(cfg + l, cap - l, "silent\nshow-error\nconnect-timeout = 15\nmax-time = 60\n"
                               "user-agent = \"OpenIPC vigil/%s\"\n", VIGIL_VERSION);
    int tos = qos_tos(qos_dscp(cls));
    if (tos > 0) {
        l = strlen(cfg);
        snprintf(cfg + l, cap - l, "ip-tos = %d\n", tos);
    }
    if (sys_exists(CA_BUNDLE)) {
        l = strlen(cfg);
        snprintf(cfg + l, cap - l, "cacert = \"%s\"\n", sys_path(ca, sizeof ca, CA_BUNDLE));
    }
}

/* curl with `cfg`, killed after `secs` (its own max-time and a margin
 * to end by itself), or at once when the calling thread is stopped
 * (sys_run_cancel_on). */
static int run_curl_for(const char *cfg, int secs, char *out, size_t cap)
{
    const char *argv[] = { "curl", "-K", "-", NULL };
    if (sys_run_cancelled()) {
        snprintf(out, cap, "stopped");
        return 125;
    }
    int rc = sys_ops()->run(argv, cfg, secs, out, cap);
    sys_trim(out);
    return rc;
}

static int run_curl(const char *cfg, char *out, size_t cap) { return run_curl_for(cfg, 75, out, cap); }

/* Every `secret` in `s` starred: a message never carries a token or key. */
static void scrub(char *s, const char *secret)
{
    size_t n = strlen(secret);
    if (!n) return;
    for (char *p = strstr(s, secret); p; p = strstr(p + n, secret)) memset(p, '*', n);
}

/* The message: headers, a blank line, the text; CRLF throughout, as SMTP
 * wants it on the wire. */
static char *message(const config_smtp_t *s, const char *subject, const char *body)
{
    size_t cap = strlen(body) * 2 + 1024;
    char *m = malloc(cap), date[64];
    if (!m) return NULL;
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(date, sizeof date, "%a, %d %b %Y %H:%M:%S %z", &tm);
    size_t len = (size_t)snprintf(m, cap,
                                  "From: %s\r\nTo: %s\r\nSubject: %s\r\nDate: %s\r\nMIME-Version: 1.0\r\n"
                                  "Content-Type: text/plain; charset=UTF-8\r\n\r\n",
                                  s->from, s->to, subject, date);
    for (const char *p = body; *p && len + 3 < cap; ++p) {
        if (*p == '\n' && (p == body || p[-1] != '\r')) m[len++] = '\r';
        m[len++] = *p;
    }
    if (len + 3 < cap && (len < 2 || m[len - 1] != '\n')) {
        m[len++] = '\r';
        m[len++] = '\n';
    }
    m[len] = 0;
    return m;
}

/* `m` (the whole message) to every address of s->to. */
static int mail_run(const config_smtp_t *s, char *m, char *msg, size_t cap)
{
    char file[512];
    if (!m || temp_file("mail", m, file, sizeof file) < 0) {
        free(m);
        snprintf(msg, cap, "cannot write the message to /tmp");
        return -1;
    }
    free(m);
    char cfg[2048] = "";
    int tls = !strcmp(s->security, "tls");
    size_t l = (size_t)snprintf(cfg, sizeof cfg, "url = \"%s://%s:%d\"\nmail-from = \"%s\"\nupload-file = \"%s\"\n",
                                tls ? "smtps" : "smtp", s->server, s->port, s->from, file);
    if (strcmp(s->security, "none") != 0) l += (size_t)snprintf(cfg + l, sizeof cfg - l, "ssl-reqd\n");
    if (s->user[0])
        l += (size_t)snprintf(cfg + l, sizeof cfg - l, "user = \"%s:%s\"\n", s->user, s->password);
    for (const char *p = s->to; *p && l < sizeof cfg;) {
        while (*p == ' ' || *p == ',') ++p;
        size_t n = strcspn(p, ", ");
        if (n) l += (size_t)snprintf(cfg + l, sizeof cfg - l, "mail-rcpt = \"%.*s\"\n", (int)n, p);
        p += n;
    }
    base_opts(cfg, sizeof cfg, QOS_ALARM);
    char out[512];
    int rc = run_curl(cfg, out, sizeof out);
    memset(cfg, 0, sizeof cfg);             /* it held the password */
    unlink(file);
    if (rc == 0) {
        snprintf(msg, cap, "sent to %s", s->to);
        return 0;
    }
    snprintf(msg, cap, "%s", out[0] ? out : "curl failed");
    if (rc == 127) snprintf(msg, cap, "this firmware has no curl");
    return -1;
}

static int mail_check(const config_smtp_t *s, char *msg, size_t cap)
{
    if (!curl_available()) {
        snprintf(msg, cap, "this firmware has no curl to send mail with");
        return -1;
    }
    if (!s->server[0] || !s->from[0] || !s->to[0]) {
        snprintf(msg, cap, "set the server, the sender and at least one address first");
        return -1;
    }
    return 0;
}

int mail_send(const config_smtp_t *s, const char *subject, const char *body, char *msg, size_t cap)
{
    if (mail_check(s, msg, cap) < 0) return -1;
    return mail_run(s, message(s, subject, body), msg, cap);
}

/* A file's bytes (malloc'd), at most `max`, under the root (sys_path).
 * NULL when it cannot be read. */
static unsigned char *read_file(const char *path, size_t max, size_t *len)
{
    char p[640];
    FILE *f = fopen(sys_path(p, sizeof p, path), "rb");
    if (!f) return NULL;
    unsigned char *b = NULL;
    size_t n = 0, cap = 0;
    for (;;) {
        if (n == cap) {
            size_t nc = cap ? cap * 2 : 65536;
            if (nc > max + 1) nc = max + 1;
            if (nc <= cap) break;
            unsigned char *nb = realloc(b, nc);
            if (!nb) break;
            b = nb;
            cap = nc;
        }
        size_t r = fread(b + n, 1, cap - n, f);
        if (!r) break;
        n += r;
    }
    int bad = ferror(f) || n > max;
    fclose(f);
    if (bad) {
        free(b);
        return NULL;
    }
    *len = n;
    return b;
}

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* base64 in lines of 76, CRLF (RFC 2045), appended at m + *len. */
static void put_b64(char *m, size_t *len, const unsigned char *p, size_t n)
{
    size_t col = 0, o = *len;
    for (size_t i = 0; i < n; i += 3) {
        unsigned v = (unsigned)p[i] << 16 | (i + 1 < n ? (unsigned)p[i + 1] << 8 : 0) | (i + 2 < n ? p[i + 2] : 0);
        m[o++] = B64[v >> 18 & 63];
        m[o++] = B64[v >> 12 & 63];
        m[o++] = i + 1 < n ? B64[v >> 6 & 63] : '=';
        m[o++] = i + 2 < n ? B64[v & 63] : '=';
        if ((col += 4) == 76) {
            m[o++] = '\r';
            m[o++] = '\n';
            col = 0;
        }
    }
    if (col) {
        m[o++] = '\r';
        m[o++] = '\n';
    }
    *len = o;
}

#define ATTACH_MAX (8u << 20)               /* per file */

int mail_send_files(const config_smtp_t *s, const char *subject, const char *body, const char *const *files, int n,
                    char *msg, size_t cap)
{
    if (mail_check(s, msg, cap) < 0) return -1;
    unsigned char *data[MAIL_FILES_MAX] = { 0 };
    size_t dlen[MAIL_FILES_MAX] = { 0 }, total = strlen(body) * 2 + 2048;
    if (n > MAIL_FILES_MAX) n = MAIL_FILES_MAX;
    for (int i = 0; i < n; ++i) {
        data[i] = read_file(files[i], ATTACH_MAX, &dlen[i]);
        if (!data[i]) {
            snprintf(msg, cap, "cannot read %s", files[i]);
            for (int k = 0; k < i; ++k) free(data[k]);
            return -1;
        }
        total += dlen[i] / 57 * 78 + 160 + 512;
    }
    char *m = malloc(total), date[64], boundary[48];
    if (!m) {
        for (int i = 0; i < n; ++i) free(data[i]);
        snprintf(msg, cap, "out of memory");
        return -1;
    }
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(date, sizeof date, "%a, %d %b %Y %H:%M:%S %z", &tm);
    snprintf(boundary, sizeof boundary, "vigil-%ld-%d", (long)now, (int)getpid());
    size_t len = (size_t)snprintf(m, total,
                                  "From: %s\r\nTo: %s\r\nSubject: %s\r\nDate: %s\r\nMIME-Version: 1.0\r\n"
                                  "Content-Type: multipart/mixed; boundary=\"%s\"\r\n\r\n"
                                  "--%s\r\nContent-Type: text/plain; charset=UTF-8\r\n\r\n",
                                  s->from, s->to, subject, date, boundary, boundary);
    for (const char *p = body; *p && len + 3 < total; ++p) {
        if (*p == '\n' && (p == body || p[-1] != '\r')) m[len++] = '\r';
        m[len++] = *p;
    }
    len += (size_t)snprintf(m + len, total - len, "\r\n");
    for (int i = 0; i < n; ++i) {
        const char *base = strrchr(files[i], '/');
        base = base ? base + 1 : files[i];
        len += (size_t)snprintf(m + len, total - len,
                                "--%s\r\nContent-Type: image/jpeg; name=\"%.80s\"\r\n"
                                "Content-Disposition: attachment; filename=\"%.80s\"\r\n"
                                "Content-Transfer-Encoding: base64\r\n\r\n",
                                boundary, base, base);
        put_b64(m, &len, data[i], dlen[i]);
        free(data[i]);
    }
    len += (size_t)snprintf(m + len, total - len, "--%s--\r\n", boundary);
    m[len] = 0;
    return mail_run(s, m, msg, cap);
}

/* `tmpl` with {host}, {user} and {password} replaced. */
static void expand(const char *tmpl, const config_ddns_t *d, char *out, size_t cap)
{
    size_t len = 0;
    for (const char *p = tmpl; *p && len + 1 < cap;) {
        const char *v = NULL;
        size_t skip = 0;
        if (!strncmp(p, "{host}", 6)) v = d->host, skip = 6;
        else if (!strncmp(p, "{user}", 6)) v = d->user, skip = 6;
        else if (!strncmp(p, "{password}", 10)) v = d->password, skip = 10;
        if (v) {
            len += (size_t)snprintf(out + len, cap - len, "%s", v);
            if (len >= cap) len = cap - 1;
            p += skip;
        } else {
            out[len++] = *p++;
        }
    }
    out[len] = 0;
}

/* freedns.afraid.org. Its update URL is a key that stands for the host
 * and the account (http://freedns.afraid.org/dynamic/update.php?KEY):
 * with no user, the password is that key; with one, the account's list
 * (the API's getdyndns, signed by the SHA-1 of "user|password") gives
 * the host's. The update takes the address the request comes from, and
 * answers "Updated ..." or "... has not changed"; anything else, among
 * them "ERROR: ...", is a failure. The key never reaches a message. */
#define FREEDNS "https://freedns.afraid.org"

static int key_ok(const char *k)
{
    if (!*k) return 0;
    for (; *k; ++k)
        if (!isalnum((unsigned char)*k) && !strchr("=_-.%", *k)) return 0;
    return 1;
}

/* The host's key from the account's list, lines of host|address|URL. */
static int freedns_key(const config_ddns_t *d, char *key, size_t kcap, char *msg, size_t cap)
{
    char sig[128], hex[41];
    uint8_t h[20];
    snprintf(sig, sizeof sig, "%s|%s", d->user, d->password);
    sha1_raw(sig, strlen(sig), h);
    memset(sig, 0, sizeof sig);
    for (int i = 0; i < 20; ++i) snprintf(hex + i * 2, 3, "%02x", h[i]);
    /* An account's list, a line a record: room for thousands. Cut even
     * so, it says so rather than that the host is not there. */
    enum { LIST_MAX = 256 * 1024 };
    char cfg[1024], *out = malloc(LIST_MAX);
    if (!out) {
        snprintf(msg, cap, "out of memory");
        return -1;
    }
    snprintf(cfg, sizeof cfg, "url = \"" FREEDNS "/api/?action=getdyndns&v=2&sha=%s\"\nfail\n", hex);
    base_opts(cfg, sizeof cfg, QOS_MANAGEMENT);
    int rc = run_curl(cfg, out, LIST_MAX);
    int cut = strlen(out) >= LIST_MAX - 1;
    memset(cfg, 0, sizeof cfg);
    scrub(out, hex);                    /* the account's signature, should curl repeat the URL */
    memset(hex, 0, sizeof hex);
    if (rc != 0) {
        snprintf(msg, cap, "%.200s", out[0] ? out : "the account's list could not be read");
        free(out);
        return -1;
    }
    if (strstr(out, "Failed authenticating") || !strncmp(out, "ERROR", 5)) {
        snprintf(msg, cap, "freedns.afraid.org refused the user name or password");
        free(out);
        return -1;
    }
    int found = 0;
    for (char *line = out, *next; line && *line; line = next) {
        next = strchr(line, '\n');
        if (!next && cut) break;                /* the last line, cut: not read as a record */
        if (next) *next++ = 0;
        char *a = strchr(line, '|'), *u = a ? strchr(a + 1, '|') : NULL, *q = u ? strchr(u + 1, '?') : NULL;
        if (!q) continue;
        *a = 0;
        *u = 0;
        /* An AAAA record's: this updates IPv4 (the address the request
         * comes from), as the A record's or a record with none yet. */
        if (strcasecmp(line, d->host) || strchr(a + 1, ':')) continue;
        size_t n = strcspn(q + 1, "\r& ");
        if (n && n < kcap) {
            memcpy(key, q + 1, n);
            key[n] = 0;
            found = key_ok(key);
        }
        if (found) break;
    }
    free(out);
    if (!found && cut) snprintf(msg, cap, "the freedns.afraid.org account's list is over %d KiB: %s not found in it",
                                LIST_MAX / 1024, d->host);
    else if (!found) snprintf(msg, cap, "the freedns.afraid.org account has no IPv4 record %s", d->host);
    return found ? 0 : -1;
}

static int freedns_update(const config_ddns_t *d, char *msg, size_t cap)
{
    char key[160];
    if (d->user[0]) {
        if (freedns_key(d, key, sizeof key, msg, cap) < 0) return -1;
    } else {
        snprintf(key, sizeof key, "%s", d->password);
        if (!key_ok(key)) {
            snprintf(msg, cap, "no update key: the user name and password, or the host's key as the password");
            return -1;
        }
    }
    char cfg[1024], out[512];
    snprintf(cfg, sizeof cfg, "url = \"" FREEDNS "/dynamic/update.php?%s\"\nfail\n", key);
    base_opts(cfg, sizeof cfg, QOS_MANAGEMENT);
    int rc = run_curl(cfg, out, sizeof out);
    memset(cfg, 0, sizeof cfg);
    /* Whatever is said, scrubbed of the key first (curl's error may
     * repeat the URL, the answer the request). */
    scrub(out, key);
    memset(key, 0, sizeof key);
    if (rc != 0 || !out[0]) {
        snprintf(msg, cap, "%s", out[0] ? out : "the update request failed");
        return -1;
    }
    if (strstr(out, "Updated") || strstr(out, "has not changed")) {
        snprintf(msg, cap, "updated: %.100s", out);
        return 0;
    }
    snprintf(msg, cap, "the service answered: %.100s", out);
    return -1;
}

int ddns_update(const config_ddns_t *d, char *msg, size_t cap)
{
    if (!curl_available()) {
        snprintf(msg, cap, "this firmware has no curl");
        return -1;
    }
    if (!d->host[0]) {
        snprintf(msg, cap, "no host name to update");
        return -1;
    }
    if (!strcmp(d->provider, "freedns")) return freedns_update(d, msg, cap);
    char url[512];
    int custom = !strcmp(d->provider, "custom");
    if (custom) {
        if (!d->url[0]) {
            snprintf(msg, cap, "a custom provider needs its update URL");
            return -1;
        }
        expand(d->url, d, url, sizeof url);
    } else if (!strcmp(d->provider, "noip")) {
        snprintf(url, sizeof url, "https://dynupdate.no-ip.com/nic/update?hostname=%s", d->host);
    } else {
        snprintf(url, sizeof url, "https://members.dyndns.org/nic/update?hostname=%s", d->host);
    }
    char cfg[2048];
    size_t l = (size_t)snprintf(cfg, sizeof cfg, "url = \"%s\"\nfail\n", url);
    if (d->user[0] && (!custom || !strstr(d->url, "{password}")))
        snprintf(cfg + l, sizeof cfg - l, "user = \"%s:%s\"\n", d->user, d->password);
    base_opts(cfg, sizeof cfg, QOS_MANAGEMENT);
    char out[512];
    int rc = run_curl(cfg, out, sizeof out);
    memset(cfg, 0, sizeof cfg);
    memset(url, 0, sizeof url);
    if (rc != 0) {
        snprintf(msg, cap, "%s", out[0] ? out : "the update request failed");
        return -1;
    }
    /* dyndns2 answers in words: good / nochg are success; badauth,
     * nohost, notfqdn, abuse, 911, ... are not. */
    if (!custom && strncmp(out, "good", 4) && strncmp(out, "nochg", 5)) {
        snprintf(msg, cap, "the service answered: %.100s", out);
        return -1;
    }
    snprintf(msg, cap, "updated%s%.100s", out[0] ? ": " : "", out);
    return 0;
}

int http_post_json(const char *url, const char *json, char *msg, size_t cap)
{
    if (!curl_available()) {
        snprintf(msg, cap, "this firmware has no curl");
        return -1;
    }
    char file[512];
    if (temp_file("post", json, file, sizeof file) < 0) {
        snprintf(msg, cap, "cannot write to /tmp");
        return -1;
    }
    char cfg[1024];
    snprintf(cfg, sizeof cfg, "url = \"%s\"\nfail\nheader = \"Content-Type: application/json\"\n"
                              "data-binary = \"@%s\"\n", url, file);
    base_opts(cfg, sizeof cfg, QOS_ALARM);
    char out[256];
    int rc = run_curl(cfg, out, sizeof out);
    unlink(file);
    if (rc != 0) {
        snprintf(msg, cap, "%s", out[0] ? out : "the request failed");
        return -1;
    }
    snprintf(msg, cap, "sent");
    return 0;
}

/* A quoted value for curl's config: " and \ escaped, nothing on a new line. */
static int cfg_quote(char *out, size_t cap, const char *v)
{
    size_t k = 0;
    for (; *v; ++v) {
        if (*v == '\n' || *v == '\r') return -1;
        if ((*v == '"' || *v == '\\') && k + 1 < cap) out[k++] = '\\';
        if (k + 1 >= cap) return -1;
        out[k++] = *v;
    }
    out[k] = 0;
    return 0;
}

/* ---- Telegram -------------------------------------------------------------------------- */

/* A value in a curl config's double quotes: \ and " escaped, a line
 * break as \n (curl turns it back), other control bytes left out. */
static void tg_quote(char *out, size_t cap, const char *v)
{
    size_t k = 0;
    for (; *v && k + 3 < cap; ++v) {
        unsigned char c = (unsigned char)*v;
        if (c == '\n') {
            out[k++] = '\\';
            out[k++] = 'n';
        } else if (c == '"' || c == '\\') {
            out[k++] = '\\';
            out[k++] = (char)c;
        } else if (c >= 0x20 && c != 0x7f) {
            out[k++] = (char)c;
        }
    }
    out[k] = 0;
}

#define TG_ANSWER_MAX 16384     /* Telegram's answer kept: a sent video's describes it at length */

/* One call: `method` with chat_id and, when given, the text field and
 * the file field. 0 when Telegram said "ok":true; -1 when it said
 * "ok":false, with its description; -2 with no answer from it (curl's
 * words). */
static int tg_call(const config_telegram_t *t, const char *chat, const char *method, const char *tkey,
                   const char *text, const char *fkey, const char *file, const char *type, char *msg, size_t cap)
{
    char q[2 * TG_TEXT_MAX + 64], cfg[4096 + 2 * TG_TEXT_MAX];
    char base[128];
    snprintf(base, sizeof base, "%s", t->api[0] ? t->api : "https://api.telegram.org");
    for (size_t b = strlen(base); b && base[b - 1] == '/';) base[--b] = 0;
    size_t l = (size_t)snprintf(cfg, sizeof cfg, "url = \"%s/bot%s/%s\"\n", base, t->token, method);
    tg_quote(q, sizeof q, chat);
    l += (size_t)snprintf(cfg + l, sizeof cfg - l, "form-string = \"chat_id=%s\"\n", q);
    if (tkey && text && *text) {
        char cut[TG_TEXT_MAX + 1];
        snprintf(cut, sizeof cut, "%s", text);
        tg_quote(q, sizeof q, cut);
        l += (size_t)snprintf(cfg + l, sizeof cfg - l, "form-string = \"%s=%s\"\n", tkey, q);
    }
    if (fkey && file) {
        tg_quote(q, sizeof q, file);
        /* The type, and a name Telegram shows instead of the path's. */
        l += (size_t)snprintf(cfg + l, sizeof cfg - l, "form = \"%s=@%s;type=%s;filename=%s\"\n", fkey,
                              q, type, strcmp(type, "video/mp4") ? "alarm.jpg" : "alarm.mp4");
    }
    base_opts(cfg, sizeof cfg, QOS_ALARM);
    /* A clip can take a while up a slow line: curl's max-time, and the
     * runner's limit past it. */
    int video = fkey && !strcmp(type, "video/mp4");
    if (video) {
        l = strlen(cfg);
        snprintf(cfg + l, sizeof cfg - l, "max-time = 300\n");
    }
    /* A sent message's answer describes it (a video's runs to kilobytes):
     * room for it, and its "ok" read from its start when it is cut. */
    char *out = malloc(TG_ANSWER_MAX);
    if (!out) {
        memset(cfg, 0, sizeof cfg);
        snprintf(msg, cap, "%s: out of memory", method);
        return -2;
    }
    int rc = run_curl_for(cfg, video ? 310 : 75, out, TG_ANSWER_MAX);
    memset(cfg, 0, sizeof cfg);
    /* Telegram answers JSON: {"ok":true,...} or {"ok":false,"description":...}. */
    char desc[200] = "";
    int ok = -1;
    cJSON *j = cJSON_Parse(out);
    if (j) {
        ok = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "ok"));
        const cJSON *d = cJSON_GetObjectItemCaseSensitive(j, "description");
        if (cJSON_IsString(d)) snprintf(desc, sizeof desc, "%s", d->valuestring);
        cJSON_Delete(j);
    } else if (!strncmp(out, "{\"ok\":true", 10)) {
        ok = 1;
    }
    if (ok == 1) {
        free(out);
        return 0;
    }
    /* What is shown never carries the token, whichever of Telegram's
     * words or curl's it is. */
    scrub(desc, t->token);
    scrub(out, t->token);
    snprintf(msg, cap, "%s: %s", method, desc[0] ? desc : out[0] ? out : rc ? "the request failed" : "no answer");
    free(out);
    /* -1: Telegram refused it ("ok":false); -2: no answer from it. */
    return ok == 0 ? -1 : -2;
}

int tg_send(const config_telegram_t *t, const char *text, const char *photo, const char *video, int *sent, char *msg,
            size_t cap)
{
    if (sent) *sent = 0;
    if (cap) msg[0] = 0;
    if (!curl_available()) {
        snprintf(msg, cap, "this firmware has no curl");
        return -1;
    }
    if (!t->token[0] || !strchr(t->token, ':')) {
        snprintf(msg, cap, "no bot token");
        return -1;
    }
    int n = 0, bad = 0;
    for (const char *p = t->chats; *p;) {
        p += strspn(p, ", ");
        size_t k = strcspn(p, ", ");
        if (!k) break;
        char chat[64], err[240] = "";
        snprintf(chat, sizeof chat, "%.*s", (int)(k < sizeof chat ? k : sizeof chat - 1), p);
        p += k;
        ++n;
        int rc;
        if (video) {
            /* A fragmented MP4 Telegram cannot show as a video still
             * arrives as a file to play. */
            /* The other form only for what Telegram refused (a send that
             * may have gone is not sent twice). */
            rc = tg_call(t, chat, "sendVideo", "caption", text, "video", video, "video/mp4", err, sizeof err);
            if (rc == -1 && !strstr(err, "Unauthorized") && !strstr(err, "chat not found"))
                rc = tg_call(t, chat, "sendDocument", "caption", text, "document", video, "video/mp4", err,
                             sizeof err);
        } else {
            rc = photo ? tg_call(t, chat, "sendPhoto", "caption", text, "photo", photo, "image/jpeg", err, sizeof err)
                       : tg_call(t, chat, "sendMessage", "text", text, NULL, NULL, NULL, err, sizeof err);
            /* A picture Telegram refuses (too small, too big): the text alone. */
            if (rc == -1 && photo && !strstr(err, "Unauthorized") && !strstr(err, "chat not found"))
                rc = tg_call(t, chat, "sendMessage", "text", text, NULL, NULL, NULL, err, sizeof err);
        }
        if (rc == 0 && sent) ++*sent;
        if (rc < 0 && !bad++) snprintf(msg, cap, "%s: %s", chat, err);
    }
    if (!n) {
        snprintf(msg, cap, "no chat to send to");
        return -1;
    }
    if (!bad) snprintf(msg, cap, "sent to %d chat%s", n, n == 1 ? "" : "s");
    return bad ? -1 : 0;
}

int http_post_parts(const char *url, const char *bearer, const char *const *fields, int nfields,
                    const char *const *files, int nfiles, int *code, char *body, size_t cap)
{
    *code = 0;
    if (cap) body[0] = 0;
    if (!curl_available()) return -1;
    size_t ccap = 2048 + 600 * (size_t)(nfields + nfiles);
    char *cfg = malloc(ccap), q[600];
    if (!cfg) return -1;
    if (cfg_quote(q, sizeof q, url) < 0) goto bad;
    size_t l = (size_t)snprintf(cfg, ccap, "url = \"%s\"\nwrite-out = \"\\n%%{http_code}\"\n", q);
    if (bearer && *bearer) {
        if (cfg_quote(q, sizeof q, bearer) < 0) goto bad;
        l += (size_t)snprintf(cfg + l, ccap - l, "header = \"Authorization: Bearer %s\"\n", q);
    }
    for (int i = 0; i < nfields; ++i) {
        if (cfg_quote(q, sizeof q, fields[i]) < 0) goto bad;
        l += (size_t)snprintf(cfg + l, ccap - l, "data-urlencode = \"%s\"\n", q);
    }
    for (int i = 0; i < nfiles; ++i) {
        if (cfg_quote(q, sizeof q, files[i]) < 0) goto bad;
        l += (size_t)snprintf(cfg + l, ccap - l, "form = \"%s\"\n", q);
    }
    base_opts(cfg, ccap, QOS_MANAGEMENT);
    char out[2048];
    int rc = run_curl(cfg, out, sizeof out);
    memset(cfg, 0, ccap);                   /* it held the token */
    free(cfg);
    /* The body, then a line with the status (write-out). */
    char *nl = strrchr(out, '\n');
    const char *status = nl ? nl + 1 : out;
    int c = atoi(status);
    if (c >= 100 && c < 600) {
        *code = c;
        if (nl) *nl = 0;
        snprintf(body, cap, "%s", nl ? out : "");
        return 0;
    }
    snprintf(body, cap, "%s", out[0] ? out : "the request failed");
    return rc == 0 ? 0 : -1;
bad:
    memset(cfg, 0, ccap);
    free(cfg);
    return -1;
}

/* ---- webhooks ---------------------------------------------------------------------------- */

int hook_send(const config_hook_t *h, const char *url, const char *body, const char *ctype, const char *photo,
              int *code, char *msg, size_t cap)
{
    *code = 0;
    if (cap) msg[0] = 0;
    if (!curl_available()) {
        snprintf(msg, cap, "this firmware has no curl");
        return -1;
    }
    int get = !strcmp(h->method, "get");
    char file[512] = "", q[1200], cfg[6144];
    if (!get && temp_file("hook", body ? body : "", file, sizeof file) < 0) {
        snprintf(msg, cap, "cannot write to /tmp");
        return -1;
    }
    int rc = -1;
    size_t l = 0;
    if (cfg_quote(q, sizeof q, url) < 0) {
        snprintf(msg, cap, "the URL is too long, or has a line break");
        goto out;
    }
    l += (size_t)snprintf(cfg + l, sizeof cfg - l, "url = \"%s\"\noutput = \"/dev/null\"\n"
                          "write-out = \"%%{http_code}\"\n", q);
    if (!get) {
        l += (size_t)snprintf(cfg + l, sizeof cfg - l, "request = \"%s\"\n", strcmp(h->method, "put") ? "POST" : "PUT");
        if (photo && *photo) {
            if (cfg_quote(q, sizeof q, photo) < 0) goto out;
            /* `<`: the field's value read from the file, so the body may hold anything. */
            l += (size_t)snprintf(cfg + l, sizeof cfg - l, "form = \"event=<%s;type=%s\"\n"
                                  "form = \"snapshot=@%s;type=image/jpeg;filename=snapshot.jpg\"\n",
                                  file, ctype, q);
        } else {
            l += (size_t)snprintf(cfg + l, sizeof cfg - l, "header = \"Content-Type: %s\"\ndata-binary = \"@%s\"\n",
                                  ctype, file);
        }
    }
    if (!strcmp(h->auth, "bearer") && h->token[0]) {
        if (cfg_quote(q, sizeof q, h->token) < 0) goto out;
        l += (size_t)snprintf(cfg + l, sizeof cfg - l, "header = \"Authorization: Bearer %s\"\n", q);
    } else if (!strcmp(h->auth, "basic")) {
        char up[200];
        snprintf(up, sizeof up, "%s:%s", h->user, h->token);
        int bad = cfg_quote(q, sizeof q, up);
        memset(up, 0, sizeof up);
        if (bad < 0) goto out;
        l += (size_t)snprintf(cfg + l, sizeof cfg - l, "user = \"%s\"\n", q);
    }
    memset(q, 0, sizeof q);
    if (!h->verify_tls) l += (size_t)snprintf(cfg + l, sizeof cfg - l, "insecure\n");
    base_opts(cfg, sizeof cfg, QOS_ALARM);
    /* After base_opts: the hook's own time, not curl's 60 s. */
    l = strlen(cfg);
    int t = h->timeout > 0 ? h->timeout : 10;
    snprintf(cfg + l, sizeof cfg - l, "max-time = %d\nconnect-timeout = %d\n", t, t < 15 ? t : 15);
    char out[512];
    int crc = run_curl(cfg, out, sizeof out);
    /* write-out's status is the last thing said; curl's error before it. */
    size_t ol = strlen(out);
    while (ol && out[ol - 1] >= '0' && out[ol - 1] <= '9') --ol;
    int c = atoi(out + ol);
    out[ol] = 0;
    sys_trim(out);
    char *sec = h->token[0] ? strstr(out, h->token) : NULL;
    if (sec) memset(sec, '*', strlen(h->token));
    if (c >= 100 && c < 600) *code = c;
    if (c >= 200 && c < 300 && crc == 0) {
        snprintf(msg, cap, "HTTP %d", c);
        rc = 0;
    } else if (c >= 200 && c < 300) {
        /* The status came, the transfer did not end (cut, timed out): it
         * may have arrived. A failure, with its code, which the worker
         * does not send again (no duplicate). */
        snprintf(msg, cap, "HTTP %d, then the transfer failed%s%s: it may have arrived", c, out[0] ? ": " : "",
                 out);
    } else if (c >= 100 && c < 600) {
        snprintf(msg, cap, "HTTP %d", c);
    } else {
        snprintf(msg, cap, "%s", out[0] ? out : crc ? "the request failed" : "no answer");
    }
out:
    memset(cfg, 0, sizeof cfg);
    if (file[0]) unlink(file);
    if (rc < 0 && !msg[0]) snprintf(msg, cap, "a value has a line break");
    return rc;
}

int hook_fire(const config_hook_t *h, const struct hook_vars *v, const char *photo, int *code, char *msg, size_t cap)
{
    char url[1024];
    *code = 0;
    if (hook_render(h->url, v, HOOK_ESC_URL, url, sizeof url) < 0) {
        snprintf(msg, cap, "the URL is over %zu bytes with the alarm put in", sizeof url - 1);
        return -1;
    }
    char *body = NULL;
    if (strcmp(h->method, "get")) {
        if (h->body[0]) {
            size_t bcap = strlen(h->body) * 2 + 4096;
            body = malloc(bcap);
            if (body && hook_render(h->body, v, HOOK_ESC_JSON, body, bcap) < 0) {
                free(body);
                snprintf(msg, cap, "the body is too long with the alarm put in");
                return -1;
            }
        } else {
            body = hook_default_body(v);
        }
        if (!body) {
            snprintf(msg, cap, "out of memory");
            return -1;
        }
    }
    int rc = hook_send(h, url, body ? body : "", body ? hook_content_type(body) : "text/plain",
                       body ? photo : NULL, code, msg, cap);
    free(body);
    return rc;
}
