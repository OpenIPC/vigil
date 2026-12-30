/* SPDX-License-Identifier: GPL-3.0-or-later */
/* web.c — the web interface's server (web.h, docs/web.md).
 *
 * A second CivetWeb server, at web.listen (port 80): the browser's pages
 * (built in, web_int.h), the API behind them, the live view's video
 * (web_live.c) and the zero channel, the monitor's picture with the
 * browser's mouse and keyboard going back to the UI.
 *
 *   - Logging in is always required, whatever api.auth says, with the
 *     API's accounts and its check (api_login: vigil's users, the system
 *     account; failures from an address count with the API's and lock it
 *     out the same way). Until an account has a password, nobody gets in.
 *   - A login is a session cookie (HttpOnly, SameSite=Strict), not cached
 *     Basic credentials. What a user may do is what the group's
 *     permissions allow, and the API itself decides it: /api/... here is
 *     the API's own handlers (api_mount), run as the session's user.
 *     A request that changes something must come from this host's page
 *     (Origin) and carry X-Vigil-Request, which another site's page cannot
 *     send without a CORS preflight this server never grants; the
 *     WebSockets must come from this host's page too, and the pages may
 *     not be framed.
 *   - The zero channel is the console: only users whose group has the
 *     "remote" permission (admin's has every permission) get it. What they
 *     do on screen is then what someone at the monitor could do: with
 *     ui.login on, the menus still ask for the UI's own login.
 *
 * The zero channel talks over one WebSocket (/ws): binary pictures
 * (kvm_enc.h), acked by the browser, so at most two are on the way and a
 * slow link or browser slows the pictures down rather than queueing them;
 * JSON for input (kvm_input.h), options, pings and stats. The pictures and
 * the input are the app's (kvm.h): this file never touches the UI.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>

#include <mbedtls/sha256.h>

#include "civetweb.h"
#include "cJSON.h"

#include "api_int.h"
#include "auth.h"
#include "config.h"
#include "hal.h"
#include "kvm.h"
#include "log.h"
#include "mgmt.h"
#include "secret.h"
#include "logs.h"
#include "net.h"
#include "users.h"
#include "vg_random.h"
#include "web.h"
#include "web_int.h"
#include "zero_stream.h"
#include "vg_thread.h"
#include "vg_wait.h"

/* Each WebSocket holds a worker: KVM_CLIENTS zero channels, up to 16 live
 * views (web_live.c, LIVE_MAX), the API's status WebSockets (6, shared with the API's port),
 * up to 4 talking to cameras and 4 listening to them (each shared too),
 * and a few for pages, logins and API calls. */
#define THREADS      "36"
#define SESS_MAX     16
#define SESS_SECS    (12 * 3600)    /* a login lasts this long at most */
/* "Stay signed in": a session that lasts this long, kept across a restart
 * of vigild or the board in SESS_FILE (beside the key, root only) as a
 * hash of its token, never the token, so the file cannot sign anyone in. */
#define REMEMBER_SECS (30 * 24 * 3600)
#define SESS_FILE    "vigil.sessions"
/* The session's cookie, with the port the browser asked: a browser has one
 * set of cookies per host, whatever the port, and recorders behind one
 * router's address are told apart by it alone (cookie_name). */
#define COOKIE       "vigil_zc"
#define COOKIE_CAP   (sizeof COOKIE + 6)
#define INFLIGHT     2              /* pictures sent and not yet acked */
#define ACK_WAIT_MS  3000           /* ... after which the next goes anyway */
#define STATS_MS     1000

extern const unsigned char web_login_html[];
extern const size_t        web_login_html_len;

static struct mg_context *g_ctx;

static time_t mono(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

static long long mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

config_web_t web_config(config_api_t *api)
{
    config_web_t w = { 0 };
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return w;
    config_get(c);
    w = c->web;
    if (api) *api = c->api;
    free(c);
    return w;
}

/* ---- sessions -------------------------------------------------------------------------- */

typedef struct {
    int         used;
    unsigned char hash[32];         /* SHA-256 of the token */
    char        user[USERS_NAME_MAX];
    unsigned    perms;
    time_t      made;               /* mono() */
    int         remember;           /* stay signed in: kept in SESS_FILE */
    time_t      until;              /* ... until this wall-clock time */
    struct stat shadow_st, users_st;    /* the files it was checked against */
    unsigned char shadow_h[32], users_h[32];   /* ... and their contents' SHA-256 */
    unsigned    users_gen;              /* and vigild's users then */
} sess_t;

static pthread_mutex_t g_sess_lock = PTHREAD_MUTEX_INITIALIZER;
static sess_t          g_sess[SESS_MAX];
static int             g_sess_loaded;

static void stat_or_none(const char *path, struct stat *st)
{
    if (stat(path, st) < 0) memset(st, 0, sizeof *st);
}

/* A session token: strong or none (vg_random.h); -1 just after power-on,
 * before the kernel's random numbers are ready, and the login is asked to
 * come back. */
static int random_hex(char *out, size_t bytes)
{
    unsigned char r[32];
    if (bytes > sizeof r) return -1;
    if (vg_random(r, bytes, VG_RAND_STRONG) < 0) return -1;
    for (size_t i = 0; i < bytes; ++i) snprintf(out + 2 * i, 3, "%02x", r[i]);
    return 0;
}

static void tok_hash(const char *tok, unsigned char h[32])
{
    mbedtls_sha256((const unsigned char *)tok, strlen(tok), h, 0);
}

static int hash_equal(const unsigned char *a, const unsigned char *b)
{
    unsigned char d = 0;
    for (int i = 0; i < 32; ++i) d |= (unsigned char)(a[i] ^ b[i]);
    return d == 0;
}

static time_t wall(void) { return time(NULL); }

/* SESS_FILE's path: beside the key (secret.h), wherever that is. */
static void sess_path(char *out, size_t cap)
{
    char key[256];
    secret_key_path(key, sizeof key);
    char *slash = strrchr(key, '/');
    if (slash) *slash = 0;
    snprintf(out, cap, "%s/%s", slash ? key : ".", SESS_FILE);
}

static void put_hex(FILE *f, const unsigned char *h)
{
    fputc(' ', f);
    for (int b = 0; b < 32; ++b) fprintf(f, "%02x", h[b]);
}

static int get_hex(char **p, unsigned char *h)
{
    char hex[65];
    int used = 0;
    if (sscanf(*p, " %64[0-9a-f]%n", hex, &used) != 1 || strlen(hex) != 64) return -1;
    for (int b = 0; b < 32; ++b) {
        unsigned v;
        sscanf(hex + 2 * b, "%2x", &v);
        h[b] = (unsigned char)v;
    }
    *p += used;
    return 0;
}

static void put_stat(FILE *f, const struct stat *st)
{
    fprintf(f, " %llu %lld %lld %ld %lld %ld", (unsigned long long)st->st_ino, (long long)st->st_size,
            (long long)st->st_mtim.tv_sec, (long)st->st_mtim.tv_nsec, (long long)st->st_ctim.tv_sec,
            (long)st->st_ctim.tv_nsec);
}

/* The remembered sessions into SESS_FILE, whole, atomically, root only;
 * none: no file. Locked. */
static void sess_save(void)
{
    char path[300], tmp[310];
    sess_path(path, sizeof path);
    int n = 0;
    for (int i = 0; i < SESS_MAX; ++i) n += g_sess[i].used && g_sess[i].remember;
    if (!n) {
        unlink(path);
        return;
    }
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    FILE *f = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (!f) {
        if (fd >= 0) close(fd);
        vg_log("web: %s: cannot keep the remembered logins (%s)", tmp, strerror(errno));
        return;
    }
    fprintf(f, "# vigil: remembered web logins (SHA-256 of each token), root only\n");
    for (int i = 0; i < SESS_MAX; ++i) {
        const sess_t *s = &g_sess[i];
        if (!s->used || !s->remember) continue;
        fprintf(f, "1 ");
        for (int b = 0; b < 32; ++b) fprintf(f, "%02x", s->hash[b]);
        fprintf(f, " %lld %x", (long long)s->until, s->perms);
        put_stat(f, &s->shadow_st);
        put_stat(f, &s->users_st);
        put_hex(f, s->shadow_h);
        put_hex(f, s->users_h);
        fprintf(f, " %s\n", s->user);
    }
    int ok = fflush(f) == 0 && fsync(fileno(f)) == 0;
    ok &= fclose(f) == 0;
    if (!ok || rename(tmp, path) < 0) {
        vg_log("web: %s: cannot keep the remembered logins (%s)", path, strerror(errno));
        unlink(tmp);
    }
}

static int get_stat(char **p, struct stat *st)
{
    unsigned long long ino;
    long long size, ms, cs;
    long mn, cn;
    int used = 0;
    if (sscanf(*p, " %llu %lld %lld %ld %lld %ld%n", &ino, &size, &ms, &mn, &cs, &cn, &used) != 6) return -1;
    memset(st, 0, sizeof *st);
    st->st_ino = (ino_t)ino;
    st->st_size = (off_t)size;
    st->st_mtim.tv_sec = (time_t)ms;
    st->st_mtim.tv_nsec = mn;
    st->st_ctim.tv_sec = (time_t)cs;
    st->st_ctim.tv_nsec = cn;
    *p += used;
    return 0;
}

/* The remembered sessions from SESS_FILE, once: each still in its time
 * and with the users and shadow files as they were at its login; the
 * others are left out (and the file rewritten without them). Locked. */
static void sess_load(void)
{
    if (g_sess_loaded) return;
    g_sess_loaded = 1;
    char path[300], line[512];
    sess_path(path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return;
    config_api_t api;
    web_config(&api);
    struct stat sh, us;
    stat_or_none(api.shadow, &sh);
    stat_or_none(api.users, &us);
    int n = 0, dropped = 0;
    while (n < SESS_MAX && fgets(line, sizeof line, f)) {
        if (line[0] != '1' || line[1] != ' ') continue;
        char hex[65], *p = line + 2;
        long long until;
        unsigned perms;
        int used = 0;
        if (sscanf(p, "%64s %lld %x%n", hex, &until, &perms, &used) != 3 || strlen(hex) != 64) continue;
        p += used;
        struct stat ksh, kus;
        unsigned char hsh[32], hus[32];
        char user[USERS_NAME_MAX];
        if (get_stat(&p, &ksh) < 0 || get_stat(&p, &kus) < 0 || get_hex(&p, hsh) < 0 || get_hex(&p, hus) < 0 ||
            sscanf(p, " %31s", user) != 1)
            continue;
        if ((time_t)until <= wall() || !users_same_version(api.shadow, &sh, &ksh, hsh) ||
            !users_same_version(api.users, &us, &kus, hus)) {
            ++dropped;
            continue;
        }
        sess_t *s = &g_sess[n++];
        memset(s, 0, sizeof *s);
        s->used = 1;
        for (int b = 0; b < 32; ++b) {
            unsigned v;
            sscanf(hex + 2 * b, "%2x", &v);
            s->hash[b] = (unsigned char)v;
        }
        snprintf(s->user, sizeof s->user, "%s", user);
        s->perms = perms;
        s->made = mono();
        s->remember = 1;
        s->until = (time_t)until;
        s->shadow_st = sh;
        s->users_st = us;
        memcpy(s->shadow_h, hsh, 32);
        memcpy(s->users_h, hus, 32);
        s->users_gen = users_generation();
    }
    fclose(f);
    if (n || dropped) vg_log("web: %d remembered login%s kept, %d over", n, n == 1 ? "" : "s", dropped);
    if (dropped) sess_save();
}

/* A session expired, or its users changed: gone, and from SESS_FILE too.
 * Locked. */
static void sess_clear(sess_t *s)
{
    int kept = s->remember;
    memset(s, 0, sizeof *s);
    if (kept) sess_save();
}

static int sess_new(const char *user, unsigned perms, int remember, char tok[65])
{
    config_api_t api;
    web_config(&api);
    if (random_hex(tok, 32) < 0) return -1;
    unsigned gen = users_generation();
    pthread_mutex_lock(&g_sess_lock);
    sess_load();
    sess_t *s = &g_sess[0];
    for (int i = 0; i < SESS_MAX; ++i) {
        if (!g_sess[i].used) {
            s = &g_sess[i];
            break;
        }
        if (g_sess[i].made < s->made) s = &g_sess[i];       /* the oldest goes */
    }
    int was_kept = s->used && s->remember;
    memset(s, 0, sizeof *s);
    s->used = 1;
    tok_hash(tok, s->hash);
    snprintf(s->user, sizeof s->user, "%.*s", (int)sizeof s->user - 1, user);
    s->perms = perms;
    s->made = mono();
    s->remember = remember;
    s->until = remember ? wall() + REMEMBER_SECS : 0;
    stat_or_none(api.shadow, &s->shadow_st);
    stat_or_none(api.users, &s->users_st);
    users_file_hash(api.shadow, s->shadow_h);
    users_file_hash(api.users, s->users_h);
    s->users_gen = gen;
    if (remember || was_kept) sess_save();
    pthread_mutex_unlock(&g_sess_lock);
    return 0;
}

/* The session of token `t`: 1 with its user and permissions. A session
 * ends after SESS_SECS (a remembered one at its `until`), and when the
 * shadow or users file changes (a password changed, a user disabled or
 * moved to another group: log in again). */
static int sess_find(const char *t, char *user, size_t ucap, unsigned *perms)
{
    config_api_t api;
    web_config(&api);
    struct stat sh, us;
    stat_or_none(api.shadow, &sh);
    stat_or_none(api.users, &us);
    unsigned gen = users_generation();
    unsigned char h[32];
    tok_hash(t, h);
    int ok = 0;
    pthread_mutex_lock(&g_sess_lock);
    sess_load();
    for (int i = 0; i < SESS_MAX && !ok; ++i) {
        sess_t *s = &g_sess[i];
        if (!s->used || !hash_equal(s->hash, h)) continue;
        int over = s->remember ? wall() >= s->until : mono() - s->made >= SESS_SECS;
        if (over || !users_same_version(api.shadow, &sh, &s->shadow_st, s->shadow_h) ||
            !users_same_version(api.users, &us, &s->users_st, s->users_h) || s->users_gen != gen) {
            sess_clear(s);
            break;
        }
        /* The same files read back without nanoseconds: kept as they read
         * now, so the next request compares the stat only. */
        s->shadow_st = sh;
        s->users_st = us;
        if (user) snprintf(user, ucap, "%s", s->user);
        if (perms) *perms = s->perms;
        ok = 1;
    }
    pthread_mutex_unlock(&g_sess_lock);
    return ok;
}

int web_session_alive(const char *tok) { return sess_find(tok, NULL, 0, NULL); }

/* COOKIE, and "_PORT" when the request's Host names one. */
static const char *cookie_name(const struct mg_connection *conn, char out[COOKIE_CAP])
{
    const char *host = mg_get_header(conn, "Host"), *p = host ? strrchr(host, ':') : NULL;
    size_t n = p ? strspn(p + 1, "0123456789") : 0;     /* [::1] without a port has ']' last */
    if (n >= 1 && n <= 5 && !p[1 + n]) snprintf(out, COOKIE_CAP, COOKIE "_%.5s", p + 1);
    else snprintf(out, COOKIE_CAP, COOKIE);
    return out;
}

/* The request's session (its cookie), with its token. */
int web_session(const struct mg_connection *conn, char *user, size_t ucap, unsigned *perms, char tok[65])
{
    const char *hdr = mg_get_header(conn, "Cookie");
    char t[80], cn[COOKIE_CAP];
    if (!hdr || mg_get_cookie(hdr, cookie_name(conn, cn), t, sizeof t) != 64) return 0;
    if (!sess_find(t, user, ucap, perms)) return 0;
    if (tok) memcpy(tok, t, 65);
    return 1;
}

static void sess_drop(const char *tok)
{
    unsigned char h[32];
    tok_hash(tok, h);
    pthread_mutex_lock(&g_sess_lock);
    sess_load();
    for (int i = 0; i < SESS_MAX; ++i)
        if (g_sess[i].used && hash_equal(g_sess[i].hash, h)) sess_clear(&g_sess[i]);
    pthread_mutex_unlock(&g_sess_lock);
}

/* ---- pages ----------------------------------------------------------------------------- */

static void common_headers(struct mg_connection *conn, const char *cache)
{
    mg_response_header_add(conn, "Cache-Control", cache ? cache : "no-store", -1);
    mg_response_header_add(conn, "X-Frame-Options", "DENY", -1);
    mg_response_header_add(conn, "X-Content-Type-Options", "nosniff", -1);
    /* Not no-referrer: with it browsers send "Origin: null" with the
     * login form, which origin_ok must refuse. */
    mg_response_header_add(conn, "Referrer-Policy", "same-origin", -1);
    mg_response_header_add(conn, "Content-Security-Policy",
                           "default-src 'none'; script-src 'self' 'wasm-unsafe-eval'; worker-src 'self'; style-src 'self' 'unsafe-inline'; "
                           "img-src 'self' blob: data:; media-src 'self' blob:; connect-src 'self'; "
                           "form-action 'self'; frame-ancestors 'none'; base-uri 'none'", -1);
}

static int send_body(struct mg_connection *conn, int status, const char *type, const void *body, size_t len,
                     const char *h1, const char *v1, const char *h2, const char *v2)
{
    char cl[24];
    snprintf(cl, sizeof cl, "%zu", len);
    mg_response_header_start(conn, status);
    mg_response_header_add(conn, "Content-Type", type, -1);
    mg_response_header_add(conn, "Content-Length", cl, -1);
    common_headers(conn, NULL);
    if (h1) mg_response_header_add(conn, h1, v1, -1);
    if (h2) mg_response_header_add(conn, h2, v2, -1);
    mg_response_header_send(conn);
    if (strcmp(mg_get_request_info(conn)->request_method, "HEAD") != 0) mg_write(conn, body, len);
    return status;
}

static int redirect(struct mg_connection *conn, int status, const char *to, const char *cookie)
{
    return send_body(conn, status, "text/plain; charset=utf-8", "", 0, "Location", to,
                     cookie ? "Set-Cookie" : NULL, cookie);
}

static const web_asset_t *asset(const char *name);

/* The language the pages are in: the browser's choice (the cookie
 * vigil_lang), else the recorder's (ui.language). The name of its table:
 * i18n_<language>.js (docs/i18n.md). */
static const web_asset_t *lang_asset(const struct mg_connection *conn)
{
    char l[8] = "", name[32];
    const char *hdr = mg_get_header(conn, "Cookie");
    if (hdr && mg_get_cookie(hdr, "vigil_lang", l, sizeof l) == 2) {
        snprintf(name, sizeof name, "i18n_%s.js", l);
        const web_asset_t *a = asset(name);
        if (a) return a;
    }
    vigil_config_t *c = malloc(sizeof *c);
    snprintf(l, sizeof l, "en");
    if (c) {
        config_get(c);
        snprintf(l, sizeof l, "%s", c->ui.language);
        free(c);
    }
    snprintf(name, sizeof name, "i18n_%s.js", l);
    const web_asset_t *a = asset(name);
    return a ? a : asset("i18n_en.js");
}

/* The login page with `msg` (plain text, escaped here) in its place. */
static int login_page(struct mg_connection *conn, int status, const char *msg, const char *h, const char *v)
{
    const char *page = (const char *)web_login_html, *mark = "<!--MSG-->";
    const char *at = strstr(page, mark);
    char esc[512] = "";
    size_t n = 0;
    if (msg && *msg) {
        n = (size_t)snprintf(esc, sizeof esc, "<p class=\"err\">");
        for (const char *p = msg; *p && n + 8 < sizeof esc; ++p) {
            const char *r = *p == '<' ? "&lt;" : *p == '>' ? "&gt;" : *p == '&' ? "&amp;" : *p == '"' ? "&quot;" : NULL;
            if (r) n += (size_t)snprintf(esc + n, sizeof esc - n, "%s", r);
            else esc[n++] = *p;
        }
        n += (size_t)snprintf(esc + n, sizeof esc - n, "</p>");
    }
    size_t len = web_login_html_len, pre = at ? (size_t)(at - page) : len;
    const web_asset_t *la = lang_asset(conn);
    char *out = malloc(len + n + 1);
    if (!out) return send_body(conn, 500, "text/plain", "out of memory", 13, NULL, NULL, NULL, NULL);
    memcpy(out, page, pre);
    memcpy(out + pre, esc, n);
    size_t tail = at ? len - pre - strlen(mark) : 0;
    if (at) memcpy(out + pre + n, at + strlen(mark), tail);
    /* The language: two letters, "en" in the page (its script does the rest). */
    char *l = memmem(out, pre, "<html lang=\"en\"", 15);
    if (l && la) memcpy(l + 12, la->name + 5, 2);           /* "i18n_xx.js" */
    int rc = send_body(conn, status, "text/html; charset=utf-8", out, pre + n + tail, h, v, NULL, NULL);
    free(out);
    return rc;
}

/* A browser sends its page's Origin with a POST and a WebSocket upgrade:
 * it must be this host's, so another site cannot log a browser in or
 * drive the console through its cookie. */
int web_origin_ok(const struct mg_connection *conn)
{
    const char *origin = mg_get_header(conn, "Origin");
    const char *host = mg_get_header(conn, "Host");
    if (!origin) return 1;
    const char *p = strstr(origin, "://");
    p = p ? p + 3 : origin;
    return host && !strcasecmp(p, host);
}

static int do_login(struct mg_connection *conn)
{
    const struct mg_request_info *ri = mg_get_request_info(conn);
    if (!web_origin_ok(conn)) return login_page(conn, 403, "This login did not come from this page.", NULL, NULL);
    char body[1024];
    int n = 0, r;
    while (n < (int)sizeof body - 1 && (r = mg_read(conn, body + n, sizeof body - 1 - (size_t)n)) > 0) n += r;
    body[n] = 0;
    char user[64] = "", pass[256] = "", keep[8] = "";
    mg_get_var(body, (size_t)n, "user", user, sizeof user);
    mg_get_var(body, (size_t)n, "password", pass, sizeof pass);
    mg_get_var(body, (size_t)n, "remember", keep, sizeof keep);
    int remember = keep[0] != 0;
    volatile char *w = body;
    for (size_t i = 0; i < sizeof body; ++i) w[i] = 0;
    unsigned perms = 0;
    long retry = 0;
    oplog_actor("", "web", ri->remote_addr);
    int rc = api_login(ri->remote_addr, user, pass, &perms, &retry);
    w = pass;
    for (size_t i = 0; i < sizeof pass; ++i) w[i] = 0;
    if (rc == -2) {
        char m[96], ra[24];
        snprintf(m, sizeof m, "Too many failed logins from this address: try again in %ld s.", retry);
        snprintf(ra, sizeof ra, "%ld", retry);
        return login_page(conn, 429, m, "Retry-After", ra);
    }
    if (rc != 1) return login_page(conn, 401, "Wrong user name or password.", NULL, NULL);
    char tok[65], cookie[200], cn[COOKIE_CAP];
    cookie_name(conn, cn);
    if (sess_new(user, perms, remember, tok) < 0) {
        vg_log("web: %s from %s: no random numbers for a session yet (just started); asked to retry", user,
               ri->remote_addr);
        return login_page(conn, 503, "The recorder has just started: try again in a few seconds.", "Retry-After",
                          "5");
    }
    /* Remembered: the browser keeps the cookie past its own restart too. */
    if (remember)
        snprintf(cookie, sizeof cookie, "%s=%s; Path=/; HttpOnly; SameSite=Strict; Max-Age=%d", cn,
                 tok, REMEMBER_SECS);
    else
        snprintf(cookie, sizeof cookie, "%s=%s; Path=/; HttpOnly; SameSite=Strict", cn, tok);
    vg_log("web: %s logged in from %s%s", user, ri->remote_addr, remember ? ", staying signed in" : "");
    return redirect(conn, 303, "/", cookie);
}

/* ---- the pages' files ------------------------------------------------------------------ */

static const web_asset_t *asset(const char *name)
{
    for (size_t i = 0; i < web_assets_n; ++i)
        if (!strcmp(web_assets[i].name, name)) return &web_assets[i];
    return NULL;
}

/* A token of a comma-separated header (Accept-Encoding, If-None-Match). */
static int header_has(const char *hdr, const char *tok)
{
    size_t n = strlen(tok);
    for (const char *p = hdr; p && *p;) {
        while (*p == ' ' || *p == ',') ++p;
        if (!strncasecmp(p, tok, n) && (p[n] == 0 || p[n] == ',' || p[n] == ';' || p[n] == ' ')) return 1;
        p = strchr(p, ',');
    }
    return 0;
}

/* A built-in file, as stored: compressed ones say so (every browser takes
 * gzip; vigild does not inflate them for a client that does not), each
 * with its ETag, so a browser asks again cheaply (304) and never keeps an
 * old page after vigild was updated. */
static int send_asset(struct mg_connection *conn, const web_asset_t *a)
{
    const char *inm = mg_get_header(conn, "If-None-Match");
    if (a->gzip && !header_has(mg_get_header(conn, "Accept-Encoding"), "gzip")) {
        static const char no[] = "This page is sent gzip-compressed, and this client does not take that.\n";
        return send_body(conn, 406, "text/plain; charset=utf-8", no, sizeof no - 1, NULL, NULL, NULL, NULL);
    }
    int same = inm && (header_has(inm, a->etag) || !strcmp(inm, "*"));
    char cl[24];
    snprintf(cl, sizeof cl, "%zu", same ? (size_t)0 : a->len);
    mg_response_header_start(conn, same ? 304 : 200);
    if (!same) {
        mg_response_header_add(conn, "Content-Type", a->type, -1);
        mg_response_header_add(conn, "Content-Length", cl, -1);
        if (a->gzip) mg_response_header_add(conn, "Content-Encoding", "gzip", -1);
    }
    mg_response_header_add(conn, "ETag", a->etag, -1);
    mg_response_header_add(conn, "Vary", "Accept-Encoding, Cookie", -1);
    common_headers(conn, "no-cache, private");
    mg_response_header_send(conn);
    if (!same && strcmp(mg_get_request_info(conn)->request_method, "HEAD") != 0) mg_write(conn, a->data, a->len);
    return same ? 304 : 200;
}

/* ---- the API, as the session's user --------------------------------------------------------- */

static int send_json_error(struct mg_connection *conn, int status, const char *msg)
{
    char j[160];
    int n = snprintf(j, sizeof j, "{\"error\":\"%s\"}\n", msg);
    return send_body(conn, status, "application/json", j, (size_t)n, NULL, NULL, NULL, NULL);
}

/* CivetWeb's authorization hook for /api here: the session's user, with
 * the group's permissions, which the API's own table then checks
 * (api_perm.c). No Basic login on this port: a browser would offer its
 * own dialog and then send the password with every request. */
static int api_auth(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;
    const struct mg_request_info *ri = mg_get_request_info(conn);
    const char *m = ri->request_method;
    if (!web_config(NULL).enabled) {
        send_json_error(conn, 503, "the web interface is turned off (web.enabled)");
        return 0;
    }
    char user[USERS_NAME_MAX], tok[65];
    unsigned perms = 0;
    if (!web_session(conn, user, sizeof user, &perms, tok)) {
        if (mg_get_header(conn, "Upgrade")) web_refuse(conn, 401, "log in first\n");
        else send_json_error(conn, 401, "log in first");
        return 0;
    }
    int safe = !strcmp(m, "GET") || !strcmp(m, "HEAD");
    if (!safe && (!web_origin_ok(conn) || !mg_get_header(conn, "X-Vigil-Request"))) {
        vg_log("web: %s %s from %s refused: not from this host's page", m, ri->local_uri, ri->remote_addr);
        send_json_error(conn, 403, "not from this host's page");
        return 0;
    }
    oplog_actor(user, "web", ri->remote_addr);    /* the operation log's "who" */
    api_request_as(user, perms, tok);
    return 1;
}

static int request_handler(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;
    const struct mg_request_info *ri = mg_get_request_info(conn);
    const char *uri = ri->local_uri, *m = ri->request_method;
    int get = !strcmp(m, "GET") || !strcmp(m, "HEAD"), post = !strcmp(m, "POST");
    if (!web_config(NULL).enabled) {
        static const char off[] = "The web interface is turned off (web.enabled).\n";
        return send_body(conn, 503, "text/plain; charset=utf-8", off, sizeof off - 1, NULL, NULL, NULL, NULL);
    }
    char user[USERS_NAME_MAX], tok[65];
    unsigned perms = 0;
    int in = web_session(conn, user, sizeof user, &perms, tok);
    /* Reached at the address just set: by who is logged in, or by the link
     * the Ethernet page gave (its token; the login is another address's). */
    if (in) {
        mgmt_net_reached(ri->server_addr, NULL);
    } else if (!strcmp(uri, "/") && ri->query_string) {
        char nt[40];
        if (mg_get_var(ri->query_string, strlen(ri->query_string), "net", nt, sizeof nt) == 32)
            mgmt_net_reached(ri->server_addr, nt);
    }

    /* majestic's still, for scripts and other recorders as much as pages:
     * the session's login, else the request's own (Basic or Digest, as
     * the API port takes), with a challenge, unlike the pages. */
    if (!strcmp(uri, "/image.jpg")) {
        if (!get) return send_body(conn, 405, "text/plain", "", 0, "Allow", "GET, HEAD", NULL, NULL);
        if (!in) {
            oplog_actor("", "web", ri->remote_addr);    /* this request's, for the login's log */
            if (!api_http_login(conn, user, sizeof user, &perms)) return 1;
        }
        if (!(perms & PERM_LIVE)) {
            static const char no[] = "{\"error\":\"permission denied\",\"needs\":\"live\"}\n";
            return send_body(conn, 403, "application/json", no, sizeof no - 1, NULL, NULL, NULL, NULL);
        }
        api_image_jpg(conn);
        return 1;
    }

    if (!strcmp(uri, "/") || !strcmp(uri, "/console")) {
        if (!get) return send_body(conn, 405, "text/plain", "", 0, "Allow", "GET, HEAD", NULL, NULL);
        if (!in) return redirect(conn, 302, "/login", NULL);
        if (uri[1] && !(perms & PERM_REMOTE)) {
            static const char no[] = "The zero channel needs the remote permission.\n";
            return send_body(conn, 403, "text/plain; charset=utf-8", no, sizeof no - 1, NULL, NULL, NULL, NULL);
        }
        const web_asset_t *a = asset(uri[1] ? "kvm.html" : "index.html");
        return a ? send_asset(conn, a) : send_body(conn, 500, "text/plain", "", 0, NULL, NULL, NULL, NULL);
    }
    if (!strcmp(uri, "/login")) {
        if (post) return do_login(conn);
        if (!get) return send_body(conn, 405, "text/plain", "", 0, "Allow", "GET, HEAD, POST", NULL, NULL);
        if (in) return redirect(conn, 302, "/", NULL);
        return login_page(conn, 200, NULL, NULL, NULL);
    }
    if (!strcmp(uri, "/logout")) {
        if (!post) return send_body(conn, 405, "text/plain", "", 0, "Allow", "POST", NULL, NULL);
        if (!web_origin_ok(conn)) return send_body(conn, 403, "text/plain", "", 0, NULL, NULL, NULL, NULL);
        if (in) {
            sess_drop(tok);
            vg_log("web: %s logged out", user);
            oplog_pushf(user, "web", "logout", "from %s", ri->remote_addr);
        }
        char cn[COOKIE_CAP], gone[96];
        snprintf(gone, sizeof gone, "%s=; Path=/; HttpOnly; SameSite=Strict; Max-Age=0", cookie_name(conn, cn));
        return redirect(conn, 303, "/login", gone);
    }
    if (!strcmp(uri, "/session")) {
        /* For the pages: still logged in, as whom, allowed what? */
        if (!in) return send_body(conn, 401, "application/json", "{\"user\":null}", 13, NULL, NULL, NULL, NULL);
        char j[448];
        int n = snprintf(j, sizeof j, "{\"user\":\"%s\",\"permissions\":[", user);
        for (int i = 0, first = 1; i < PERM_N && n < (int)sizeof j - 104; ++i)
            if (perms & (1u << i)) {
                n += snprintf(j + n, sizeof j - (size_t)n, "%s\"%s\"", first ? "" : ",", users_perm_names[i]);
                first = 0;
            }
        /* the dates' and times' formats, before the first status says them */
        char fmt[64] = "";
        vigil_config_t *c = malloc(sizeof *c);
        if (c) {
            config_get(c);
            snprintf(fmt, sizeof fmt, ",\"formats\":{\"date\":\"%s\",\"time\":\"%s\"}", c->ui.date_format, c->ui.time_format);
            free(c);
        }
        n += snprintf(j + n, sizeof j - (size_t)n, "],\"console\":%s%s}", kvm_available() ? "true" : "false", fmt);
        return send_body(conn, 200, "application/json", j, (size_t)n, NULL, NULL, NULL, NULL);
    }
    if (!strcmp(uri, "/ws") || !strcmp(uri, "/live"))
        return send_body(conn, 400, "text/plain", "WebSocket upgrade required\n", 27, NULL, NULL, NULL, NULL);
    /* The pages' scripts and styles: nothing in them is secret, and the
     * login form needs none of them. The two pages are the routes above. */
    const web_asset_t *a = !strcmp(uri, "/i18n.js") ? lang_asset(conn) : uri[0] == '/' ? asset(uri + 1) : NULL;
    if (a && strcmp(a->name, "index.html") != 0 && strcmp(a->name, "kvm.html") != 0) {
        if (!get) return send_body(conn, 405, "text/plain", "", 0, "Allow", "GET, HEAD", NULL, NULL);
        return send_asset(conn, a);
    }
    return send_body(conn, 404, "text/plain", "not found\n", 10, NULL, NULL, NULL, NULL);
}

/* ---- the WebSocket ----------------------------------------------------------------------- */

typedef struct {
    const struct mg_connection *reserved;   /* accepted, handshake not done */
    struct mg_connection       *conn;
    char            user[USERS_NAME_MAX], addr[48], tok[65];
    kvm_client_t   *k;
    pthread_t       thread;
    int             thread_up, stop;
    unsigned        sent, acked;
    long long       sent_at;                /* ms, the last picture */
    int             paused;                 /* the page plays the stream (opts pictures false) */
} ws_t;

static pthread_mutex_t g_ws_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_ws_cond = PTHREAD_COND_INITIALIZER;
static ws_t            g_ws[KVM_CLIENTS];

/* A refused upgrade, written as it goes on the wire (CivetWeb's header
 * API is closed to those). */
void web_refuse(const struct mg_connection *conn, int status, const char *why)
{
    struct mg_connection *c = (struct mg_connection *)conn;
    mg_printf(c, "HTTP/1.1 %d %s\r\nContent-Type: text/plain\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
              status, mg_get_response_code_text(c, status), strlen(why), why);
}

static int ws_connect(const struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;
    const char *addr = mg_get_request_info(conn)->remote_addr;
    char user[USERS_NAME_MAX], tok[65];
    unsigned perms = 0;
    if (!web_config(NULL).enabled) {
        web_refuse(conn, 503, "the zero channel is turned off\n");
        return 1;
    }
    if (!web_session(conn, user, sizeof user, &perms, tok)) {
        web_refuse(conn, 401, "log in first\n");
        return 1;
    }
    if (!(perms & PERM_REMOTE)) {
        web_refuse(conn, 403, "needs the remote permission\n");
        return 1;
    }
    if (!web_origin_ok(conn)) {
        vg_log("web: WebSocket from %s refused: Origin %s is not this host", addr, mg_get_header(conn, "Origin"));
        web_refuse(conn, 403, "not from this host's page\n");
        return 1;
    }
    ws_t *w = NULL;
    pthread_mutex_lock(&g_ws_lock);
    for (int i = 0; i < KVM_CLIENTS && !w; ++i)
        if (!g_ws[i].conn && !g_ws[i].reserved && !g_ws[i].thread_up) w = &g_ws[i];
    if (w) {
        memset(w, 0, sizeof *w);
        w->reserved = conn;
        snprintf(w->user, sizeof w->user, "%s", user);
        snprintf(w->addr, sizeof w->addr, "%s", addr);
        snprintf(w->tok, sizeof w->tok, "%s", tok);
    }
    pthread_mutex_unlock(&g_ws_lock);
    if (!w) {
        vg_log("web: zero channel for %s at %s refused: %d viewers already", user, addr, KVM_CLIENTS);
        web_refuse(conn, 503, "too many viewers\n");
        return 1;
    }
    return 0;
}

int web_ws_text(struct mg_connection *conn, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) return -1;
    if (n >= (int)sizeof buf) n = sizeof buf - 1;
    return mg_websocket_write(conn, MG_WEBSOCKET_OPCODE_TEXT, buf, (size_t)n);
}

static void *viewer(void *arg)
{
    vg_thread_name("kvm-view");
    ws_t *w = arg;
    /* Below the channel threads: a viewer never slows the cameras. */
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 10);
    unsigned sw, sh;
    kvm_screen(&sw, &sh);
    char who[96];
    snprintf(who, sizeof who, "%s at %s", w->user, w->addr);
    char why[128] = "";
    kvm_client_t *k = kvm_open(who, why, sizeof why);
    pthread_mutex_lock(&g_ws_lock);
    w->k = k;
    struct mg_connection *conn = w->conn;
    pthread_mutex_unlock(&g_ws_lock);
    if (!k) {
        web_ws_text(conn, "{\"type\":\"error\",\"message\":\"%s\"}", why);
        mg_websocket_write(conn, MG_WEBSOCKET_OPCODE_CONNECTION_CLOSE, "", 0);
        return NULL;
    }
    config_web_t cfg = web_config(NULL);
    /* "stream": the screen is encoded by the platform (zero_stream.h): the
     * page may play it from /live (camera 0) and pause the pictures. */
    zs_status_t zs;
    zero_stream_status(&zs);
    /* "video": the pictures show the cameras under the UI (the platform
     * reads its video layer back); false: the menus over black */
    web_ws_text(conn,
                "{\"type\":\"hello\",\"width\":%u,\"height\":%u,\"user\":\"%s\",\"fps\":%d,\"stream\":%s,"
                "\"video\":%s}",
                sw, sh, w->user, cfg.fps, zs.state == ZS_RUNNING ? "true" : "false",
                hal_caps()->video_grab ? "true" : "false");
    long long stats_at = mono_ms(), cfg_at = stats_at;
    unsigned frames = 0;
    size_t bytes = 0;
    for (;;) {
        long long now = mono_ms();
        if (now - cfg_at >= 1000) {
            cfg = web_config(NULL);
            cfg_at = now;
            if (!cfg.enabled) {
                web_ws_text(conn, "{\"type\":\"error\",\"message\":\"the zero channel was turned off\"}");
                break;
            }
            /* Logged out elsewhere, the password or the group changed: the
             * console is not kept open on an old login. */
            if (!sess_find(w->tok, NULL, 0, NULL)) {
                vg_log("web: %s's session ended; zero channel closed", w->user);
                web_ws_text(conn, "{\"type\":\"error\",\"message\":\"the session ended: log in again\"}");
                break;
            }
        }
        if (now - stats_at >= STATS_MS) {
            unsigned ms;
            size_t last;
            kvm_last(k, &ms, &last);
            if (web_ws_text(conn, "{\"type\":\"stats\",\"fps\":%.1f,\"kbps\":%.0f,\"ms\":%u}",
                        frames * 1000.0 / (double)(now - stats_at), bytes * 8.0 / (double)(now - stats_at), ms) <= 0)
                break;
            frames = 0;
            bytes = 0;
            stats_at = now;
        }
        pthread_mutex_lock(&g_ws_lock);
        int stop = w->stop;
        int wait = !stop && ((w->sent - w->acked >= INFLIGHT && now - w->sent_at < ACK_WAIT_MS) || w->paused);
        if (wait) {
            vg_cond_wait_ms(&g_ws_cond, &g_ws_lock, 100);
        }
        stop = w->stop;
        pthread_mutex_unlock(&g_ws_lock);
        if (stop) break;
        if (wait) continue;
        unsigned char *msg;
        size_t len;
        int rc = kvm_next(k, cfg.fps, &msg, &len, 250);
        if (rc < 0) {
            web_ws_text(conn, "{\"type\":\"error\",\"message\":\"the screen is gone\"}");
            break;
        }
        if (!rc) continue;
        pthread_mutex_lock(&g_ws_lock);
        unsigned seq = ++w->sent;
        w->sent_at = mono_ms();
        pthread_mutex_unlock(&g_ws_lock);
        /* the web server's own numbering: the browser acks these */
        msg[8] = (unsigned char)seq;
        msg[9] = (unsigned char)(seq >> 8);
        msg[10] = (unsigned char)(seq >> 16);
        msg[11] = (unsigned char)(seq >> 24);
        int wr = mg_websocket_write(conn, MG_WEBSOCKET_OPCODE_BINARY, (const char *)msg, len);
        free(msg);
        if (wr <= 0) break;
        ++frames;
        bytes += len;
    }
    mg_websocket_write(conn, MG_WEBSOCKET_OPCODE_CONNECTION_CLOSE, "", 0);
    return NULL;
}

static void ws_ready(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;
    /* The pages and the login were management; this is the picture. */
    api_qos_conn(conn, QOS_VIDEO);
    pthread_mutex_lock(&g_ws_lock);
    for (int i = 0; i < KVM_CLIENTS; ++i) {
        ws_t *w = &g_ws[i];
        if (w->reserved != conn) continue;
        w->reserved = NULL;
        w->conn = conn;
        w->thread_up = pthread_create(&w->thread, NULL, viewer, w) == 0;
        if (w->thread_up) vg_log("web: zero channel to %s at %s", w->user, w->addr);
        else vg_log("web: cannot start a thread for %s", w->user);
        break;
    }
    pthread_mutex_unlock(&g_ws_lock);
}

static ws_t *ws_of(const struct mg_connection *conn)
{
    for (int i = 0; i < KVM_CLIENTS; ++i)
        if (g_ws[i].conn == conn) return &g_ws[i];
    return NULL;
}

static int ws_data(struct mg_connection *conn, int bits, char *data, size_t len, void *cbdata)
{
    (void)cbdata;
    int op = bits & 0x0f;
    if (op == MG_WEBSOCKET_OPCODE_CONNECTION_CLOSE) return 0;
    if (op != MG_WEBSOCKET_OPCODE_TEXT || len > 1024) return 1;
    pthread_mutex_lock(&g_ws_lock);
    ws_t *w = ws_of(conn);
    kvm_client_t *k = w ? w->k : NULL;
    pthread_mutex_unlock(&g_ws_lock);
    if (!w || !k) return 1;
    /* Input first: most of what comes is the mouse. */
    if (kvm_input(k, data, len) == 0) return 1;
    cJSON *o = cJSON_ParseWithLength(data, len);
    const cJSON *t = cJSON_GetObjectItemCaseSensitive(o, "t");
    if (cJSON_IsString(t)) {
        if (!strcmp(t->valuestring, "ack")) {
            const cJSON *s = cJSON_GetObjectItemCaseSensitive(o, "seq");
            if (cJSON_IsNumber(s)) {
                pthread_mutex_lock(&g_ws_lock);
                unsigned seq = (unsigned)s->valuedouble;
                if (seq - w->acked <= w->sent - w->acked) w->acked = seq;
                pthread_cond_broadcast(&g_ws_cond);
                pthread_mutex_unlock(&g_ws_lock);
            }
        } else if (!strcmp(t->valuestring, "opts")) {
            const cJSON *sc = cJSON_GetObjectItemCaseSensitive(o, "scale");
            const cJSON *q = cJSON_GetObjectItemCaseSensitive(o, "quality");
            const cJSON *pics = cJSON_GetObjectItemCaseSensitive(o, "pictures");
            kvm_options(k, cJSON_IsNumber(sc) ? sc->valueint : 1, cJSON_IsNumber(q) ? q->valueint : 75);
            if (cJSON_IsBool(pics)) {
                pthread_mutex_lock(&g_ws_lock);
                int was = w->paused;
                w->paused = cJSON_IsFalse(pics);
                pthread_cond_broadcast(&g_ws_cond);
                pthread_mutex_unlock(&g_ws_lock);
                if (was && !w->paused) kvm_options(k, 0, 0), kvm_options(k, cJSON_IsNumber(sc) ? sc->valueint : 1,
                                                                          cJSON_IsNumber(q) ? q->valueint : 75);
            }
        } else if (!strcmp(t->valuestring, "ping")) {
            const cJSON *c = cJSON_GetObjectItemCaseSensitive(o, "c");
            web_ws_text(conn, "{\"type\":\"pong\",\"c\":%.3f}", cJSON_IsNumber(c) ? c->valuedouble : 0.0);
        }
    }
    cJSON_Delete(o);
    return 1;
}

/* CivetWeb frees the connection after this returns: the viewer's thread
 * goes first (a write under way ends at its timeout, or at once on
 * mg_stop), then its mouse and keyboard. */
static void ws_close(const struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;
    pthread_mutex_lock(&g_ws_lock);
    ws_t *w = NULL;
    for (int i = 0; i < KVM_CLIENTS && !w; ++i) {
        if (g_ws[i].reserved == conn) {
            g_ws[i].reserved = NULL;
            pthread_mutex_unlock(&g_ws_lock);
            return;
        }
        if (g_ws[i].conn == conn) w = &g_ws[i];
    }
    if (!w) {
        pthread_mutex_unlock(&g_ws_lock);
        return;
    }
    w->stop = 1;
    kvm_client_t *k = w->k;
    pthread_cond_broadcast(&g_ws_cond);
    pthread_mutex_unlock(&g_ws_lock);
    if (k) kvm_wake(k);
    if (w->thread_up) pthread_join(w->thread, NULL);
    pthread_mutex_lock(&g_ws_lock);
    k = w->k;
    vg_log("web: zero channel to %s at %s closed", w->user, w->addr);
    memset(w, 0, sizeof *w);
    pthread_mutex_unlock(&g_ws_lock);
    kvm_close(k);
}

/* ---- server ------------------------------------------------------------------------------- */

static int log_message(const struct mg_connection *conn, const char *msg)
{
    (void)conn;
    vg_log("web: %s", msg);
    return 1;
}

/* What the server listens on, for Network -> Ports (kept by api.c). */
static void set_listening(const char *listen, const char *why) { api_server_state(1, listen, why); }

static int start_at(const char *listen)
{
    config_web_t cfg = web_config(NULL);
    snprintf(cfg.listen, sizeof cfg.listen, "%s", listen);
    if (!cfg.enabled || !cfg.listen[0]) {
        vg_log("web: web interface off (web.%s)", cfg.enabled ? "listen is empty" : "enabled is false");
        set_listening("", cfg.enabled ? "off: web.listen is empty" : "off: web.enabled is off");
        return 0;
    }
    char why[128];
    if (net_listen_check(cfg.listen, why, sizeof why) < 0) {
        vg_log("web: cannot listen on %s: %s; no web interface", cfg.listen, why);
        set_listening("", why);
        return -1;
    }
    api_auth_init();
    const char *options[] = {
        "listening_ports", cfg.listen,
        "num_threads", THREADS,
        "request_timeout_ms", "10000",
        "websocket_timeout_ms", "10000",
        "enable_websocket_ping_pong", "yes",
        "max_request_size", "16384",
        NULL,
    };
    struct mg_callbacks cb;
    memset(&cb, 0, sizeof cb);
    cb.log_message = log_message;
    mg_init_library(0);
    g_ctx = mg_start(&cb, NULL, options);
    if (!g_ctx) {
        vg_log("web: cannot listen on %s; no web interface", cfg.listen);
        set_listening("", "the web server library could not start there");
        mg_exit_library();
        return -1;
    }
    set_listening(cfg.listen, "");
    api_qos_listeners(g_ctx, QOS_MANAGEMENT);
    mg_set_request_handler(g_ctx, "/", request_handler, NULL);
    mg_set_websocket_handler(g_ctx, "/ws", ws_connect, ws_ready, ws_data, ws_close, NULL);
    /* The API behind the pages, as each session's user. */
    mg_set_auth_handler(g_ctx, "/api", api_auth, NULL);
    api_session_check(web_session_alive);
    api_mount(g_ctx);
    web_live_mount(g_ctx);
    /* Not whether the Console has a screen: the display comes up after the
     * web server, and kvm_attach says so when it does. */
    vg_log("web: web interface on %s", cfg.listen);
    return 0;
}

int web_start(void) { return start_at(web_config(NULL).listen); }

int web_restart(const char *listen, char *err, size_t cap)
{
    api_settle();
    web_stop();
    int rc = start_at(listen);
    api_server_moved(1, listen, rc < 0, err != NULL, err, cap);
    return rc;
}

void web_stop(void)
{
    if (!g_ctx) return;
    /* mg_stop closes every connection; ws_close ends each viewer. */
    mg_stop(g_ctx);
    g_ctx = NULL;
    web_live_stop();
    api_unmount();
    mg_exit_library();
    set_listening("", "stopped");
}
