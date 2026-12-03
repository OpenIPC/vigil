/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_ftp.c — the FTP client (src/core/ftp.c) and the uploads to the FTP
 * shares (src/core/nas_up.c) against a small FTP server of the test's
 * own, on a thread (python's pyftpdlib is not everywhere); the FTP share
 * in the configuration. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "config.h"
#include "ftp.h"
#include "nas_up.h"
#include "rec_sched.h"
#include "secret.h"

static int g_fail;
#define CHECK(c, ...)                                                                                                  \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                                       \
            fprintf(stderr, __VA_ARGS__);                                                                              \
            fprintf(stderr, "\n");                                                                                     \
            g_fail = 1;                                                                                                \
        }                                                                                                              \
    } while (0)

/* ---- the server -------------------------------------------------------------------------------- */

#define SRV_FILES 64

static struct {
    pthread_mutex_t lock;
    int      lfd, port;
    pthread_t thr;
    volatile int stop;
    /* what it takes */
    char     user[32], pass[32];
    int      anonymous_ok;
    int      no_epsv;                   /* EPSV: 500 */
    int      refuse_login;              /* PASS: 530 */
    int      refuse_stor;               /* the next n STORs: 553 */
    /* what it has */
    int      n;
    char     name[SRV_FILES][256];
    char    *data[SRV_FILES];
    size_t   len[SRV_FILES];
    char     dirs[2048];                /* "|a|a/b|" */
    int      logins, stors, deles, pasv, epsv;
} S;

static void srv_say(int fd, const char *fmt, ...)
{
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b - 2, fmt, ap);
    va_end(ap);
    memcpy(b + n, "\r\n", 2);
    if (send(fd, b, (size_t)n + 2, MSG_NOSIGNAL) < 0) {}
}

static int srv_line(int fd, char *out, size_t cap)
{
    size_t n = 0;
    while (n + 1 < cap) {
        char c;
        ssize_t r = recv(fd, &c, 1, 0);
        if (r <= 0) return -1;
        if (c == '\n') break;
        if (c != '\r') out[n++] = c;
    }
    out[n] = 0;
    return 0;
}

static int srv_find(const char *name)
{
    for (int i = 0; i < S.n; ++i)
        if (!strcmp(S.name[i], name)) return i;
    return -1;
}

static void srv_session(int fd)
{
    srv_say(fd, "220-Welcome to the test server");
    srv_say(fd, "220 ready");
    char line[512], user[64] = "";
    int in = 0, dfd = -1;
    while (!S.stop && srv_line(fd, line, sizeof line) == 0) {
        char *arg = strchr(line, ' ');
        if (arg) *arg++ = 0;
        else arg = "";
        pthread_mutex_lock(&S.lock);
        if (!strcmp(line, "USER")) {
            snprintf(user, sizeof user, "%s", arg);
            srv_say(fd, "331 password please");
        } else if (!strcmp(line, "PASS")) {
            int ok = !S.refuse_login && ((!strcmp(user, "anonymous") && S.anonymous_ok) ||
                                         (!strcmp(user, S.user) && !strcmp(arg, S.pass)));
            if (ok) S.logins++;
            in = ok;
            srv_say(fd, ok ? "230 logged in" : "530 Login incorrect.");
        } else if (!in && strcmp(line, "QUIT")) {
            srv_say(fd, "530 log in first");
        } else if (!strcmp(line, "TYPE")) {
            srv_say(fd, "200 binary");
        } else if (!strcmp(line, "MKD")) {
            char k[300];
            snprintf(k, sizeof k, "|%s|", arg);
            if (strstr(S.dirs, k)) {
                srv_say(fd, "550 exists");
            } else {
                size_t l = strlen(S.dirs);
                snprintf(S.dirs + l, sizeof S.dirs - l, "%s%s|", l ? "" : "|", arg);
                srv_say(fd, "257 \"%s\" made", arg);
            }
        } else if (!strcmp(line, "EPSV") || !strcmp(line, "PASV")) {
            int epsv = !strcmp(line, "EPSV");
            if (epsv && S.no_epsv) {
                srv_say(fd, "500 unknown");
            } else {
                int l = socket(AF_INET, SOCK_STREAM, 0);
                struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
                socklen_t al = sizeof a;
                bind(l, (struct sockaddr *)&a, sizeof a);
                listen(l, 1);
                getsockname(l, (struct sockaddr *)&a, &al);
                int p = ntohs(a.sin_port);
                if (dfd >= 0) close(dfd);
                dfd = l;
                if (epsv) {
                    S.epsv++;
                    srv_say(fd, "229 Entering Extended Passive Mode (|||%d|)", p);
                } else {
                    /* An address the client must not go to: it is not this server's. */
                    S.pasv++;
                    srv_say(fd, "227 Entering Passive Mode (10,9,9,9,%d,%d)", p >> 8, p & 255);
                }
            }
        } else if (!strcmp(line, "STOR")) {
            S.stors++;
            if (S.refuse_stor > 0 || dfd < 0) {
                if (S.refuse_stor > 0) S.refuse_stor--;
                srv_say(fd, "553 Could not create file.");
                if (dfd >= 0) close(dfd);
                dfd = -1;
            } else {
                srv_say(fd, "150 go on");
                pthread_mutex_unlock(&S.lock);
                int c = accept(dfd, NULL, NULL);
                close(dfd);
                dfd = -1;
                char *buf = NULL;
                size_t len = 0, cap = 0;
                char b[8192];
                ssize_t r;
                while (c >= 0 && (r = recv(c, b, sizeof b, 0)) > 0) {
                    if (len + (size_t)r > cap) buf = realloc(buf, cap = (len + (size_t)r) * 2);
                    memcpy(buf + len, b, (size_t)r);
                    len += (size_t)r;
                }
                if (c >= 0) close(c);
                pthread_mutex_lock(&S.lock);
                int i = srv_find(arg);
                if (i < 0 && S.n < SRV_FILES) {
                    i = S.n++;
                    snprintf(S.name[i], sizeof S.name[i], "%s", arg);
                } else if (i >= 0) {
                    free(S.data[i]);
                }
                if (i >= 0) {
                    S.data[i] = buf;
                    S.len[i] = len;
                } else {
                    free(buf);
                }
                srv_say(fd, "226 done");
            }
        } else if (!strcmp(line, "DELE")) {
            int i = srv_find(arg);
            S.deles++;
            if (i < 0) {
                srv_say(fd, "550 no such file");
            } else {
                free(S.data[i]);
                S.n--;
                memmove(&S.name[i], &S.name[i + 1], sizeof S.name[0] * (size_t)(S.n - i));
                memmove(&S.data[i], &S.data[i + 1], sizeof S.data[0] * (size_t)(S.n - i));
                memmove(&S.len[i], &S.len[i + 1], sizeof S.len[0] * (size_t)(S.n - i));
                srv_say(fd, "250 deleted");
            }
        } else if (!strcmp(line, "QUIT")) {
            srv_say(fd, "221 bye");
            pthread_mutex_unlock(&S.lock);
            break;
        } else {
            srv_say(fd, "502 not here");
        }
        pthread_mutex_unlock(&S.lock);
    }
    if (dfd >= 0) close(dfd);
    close(fd);
}

static void *srv_main(void *arg)
{
    (void)arg;
    while (!S.stop) {
        int fd = accept(S.lfd, NULL, NULL);
        if (fd < 0) continue;
        struct timeval tv = { .tv_sec = 5 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        srv_session(fd);
    }
    return NULL;
}

static void srv_start(void)
{
    pthread_mutex_init(&S.lock, NULL);
    snprintf(S.user, sizeof S.user, "nvr");
    snprintf(S.pass, sizeof S.pass, "pw1");
    S.lfd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(S.lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t al = sizeof a;
    bind(S.lfd, (struct sockaddr *)&a, sizeof a);
    listen(S.lfd, 4);
    getsockname(S.lfd, (struct sockaddr *)&a, &al);
    S.port = ntohs(a.sin_port);
    struct timeval tv = { .tv_usec = 200000 };
    setsockopt(S.lfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    pthread_create(&S.thr, NULL, srv_main, NULL);
}

static void srv_stop(void)
{
    S.stop = 1;
    pthread_join(S.thr, NULL);
    close(S.lfd);
    for (int i = 0; i < S.n; ++i) free(S.data[i]);
}

/* The file `name` holds `want`. */
static int srv_has(const char *name, const char *want)
{
    pthread_mutex_lock(&S.lock);
    int i = srv_find(name);
    int ok = i >= 0 && (!want || (S.len[i] == strlen(want) && !memcmp(S.data[i], want, S.len[i])));
    pthread_mutex_unlock(&S.lock);
    return ok;
}

static void srv_list(void)
{
    pthread_mutex_lock(&S.lock);
    for (int i = 0; i < S.n; ++i) fprintf(stderr, "  server has %s (%zu)\n", S.name[i], S.len[i]);
    pthread_mutex_unlock(&S.lock);
}

/* A port nothing listens on. */
static int dead_port(void)
{
    int s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t al = sizeof a;
    bind(s, (struct sockaddr *)&a, sizeof a);
    getsockname(s, (struct sockaddr *)&a, &al);
    close(s);
    return ntohs(a.sin_port);
}

/* ---- the client ------------------------------------------------------------------------------ */

static void test_parse(void)
{
    int more;
    CHECK(ftp_reply_code("230 Logged in", &more) == 230 && !more, "a reply's code");
    CHECK(ftp_reply_code("220-Welcome", &more) == 220 && more, "a multi-line reply's first line");
    CHECK(ftp_reply_code("hello", &more) == -1 && ftp_reply_code("22", NULL) == -1, "not a reply");
    CHECK(ftp_pasv_port("229 Entering Extended Passive Mode (|||6446|)", 1) == 6446, "EPSV's port");
    CHECK(ftp_pasv_port("229 x (!!!21!)", 1) == 21, "EPSV, another delimiter");
    CHECK(ftp_pasv_port("229 x (|||abc|)", 1) == -1 && ftp_pasv_port("229 x", 1) == -1, "EPSV without a port");
    CHECK(ftp_pasv_port("227 Entering Passive Mode (10,0,0,5,25,46)", 0) == 25 * 256 + 46, "PASV's port");
    CHECK(ftp_pasv_port("227 =10,0,0,5,1,2", 0) == 258, "PASV without brackets");
    CHECK(ftp_pasv_port("227 (10,0,0,5,300,1)", 0) == -1 && ftp_pasv_port("227 (10,0,0)", 0) == -1, "PASV, bad");
}

static void test_client(void)
{
    char err[256];
    int rc;
    ftp_opts_t o = { .host = "127.0.0.1", .port = S.port, .user = "nvr", .password = "pw1", .timeout_ms = 3000 };
    ftp_t *f = ftp_open(&o, &rc, err, sizeof err);
    CHECK(f && rc == FTP_OK, "logged in: %s", f ? "" : err);
    if (!f) return;
    CHECK(ftp_mkdirs(f, "/up/a/b") == 0 && strstr(S.dirs, "|/up|") && strstr(S.dirs, "|/up/a/b|"),
          "each folder of the path made (%s)", S.dirs);
    int mk = (int)strlen(S.dirs);
    CHECK(ftp_mkdirs(f, "/up/a/b") == 0 && (int)strlen(S.dirs) == mk, "the same path again: nothing sent");
    CHECK(ftp_put_begin(f, "/up/a/b/one.bin") == 0 && ftp_put_write(f, "hello ", 6) == 0 &&
              ftp_put_write(f, "world", 5) == 0 && ftp_put_end(f) == 0,
          "a file written: %s", ftp_error(f));
    CHECK(srv_has("/up/a/b/one.bin", "hello world"), "the server has it");
    CHECK(ftp_put_begin(f, "x\r\nDELE /up/a/b/one.bin") == FTP_EFILE && srv_has("/up/a/b/one.bin", NULL),
          "a line break in a path refused, nothing sent");
    S.refuse_stor = 1;
    CHECK(ftp_put_begin(f, "/up/no.bin") == FTP_EFILE && strstr(ftp_error(f), "553"),
          "a STOR refused: the file's error (%s)", ftp_error(f));
    CHECK(ftp_delete(f, "/up/a/b/one.bin") == 0 && !srv_has("/up/a/b/one.bin", NULL), "deleted");
    CHECK(ftp_delete(f, "/up/none") == FTP_EFILE, "deleting what is not there: the file's error");
    ftp_close(f);

    /* EPSV unknown: PASV, to this server whatever address it names. */
    S.no_epsv = 1;
    int pasv = S.pasv;
    f = ftp_open(&o, &rc, err, sizeof err);
    CHECK(f && ftp_put_begin(f, "p.bin") == 0 && ftp_put_write(f, "pasv", 4) == 0 && ftp_put_end(f) == 0 &&
              S.pasv == pasv + 1 && srv_has("p.bin", "pasv"),
          "PASV when EPSV is unknown, to the control connection's server: %s", f ? ftp_error(f) : err);
    ftp_close(f);
    S.no_epsv = 0;

    o.password = "wrong";
    f = ftp_open(&o, &rc, err, sizeof err);
    CHECK(!f && rc == FTP_ELOGIN && strstr(err, "530") && !strstr(err, "wrong"),
          "a wrong password: a login error, the password not in it (%s)", err);
    o.password = "pw\r\nDELE p.bin";
    f = ftp_open(&o, &rc, err, sizeof err);
    CHECK(!f && rc == FTP_ELOGIN && srv_has("p.bin", NULL), "a line break in a password: refused, nothing sent");
    ftp_opts_t an = { .host = "127.0.0.1", .port = S.port, .timeout_ms = 3000 };
    f = ftp_open(&an, &rc, err, sizeof err);
    CHECK(!f && rc == FTP_ELOGIN, "anonymous where the server does not take it");
    S.anonymous_ok = 1;
    f = ftp_open(&an, &rc, err, sizeof err);
    CHECK(f && rc == FTP_OK, "anonymous: %s", err);
    ftp_close(f);
    an.port = dead_port();
    f = ftp_open(&an, &rc, err, sizeof err);
    CHECK(!f && rc == FTP_ECONN && strstr(err, "cannot connect"), "nobody there: a connection error (%s)", err);
}

/* ---- the configuration ------------------------------------------------------------------------- */

static char g_dir[64];

static void test_config(void)
{
    char path[128], key[128];
    snprintf(key, sizeof key, "%s/key", g_dir);
    secret_set_key_path(key);
    snprintf(path, sizeof path, "%s/vigil.yaml", g_dir);
    CHECK(config_init(path) == 0, "config");
    schema_errors_t e = { 0 };
    static const char ok[] = "[{\"name\":\"cloud\",\"type\":\"ftp\",\"server\":\"ftp.example.org\",\"user\":\"nvr\","
                             "\"password\":\"Ftp-Pass1\",\"path\":\"/nvr/up\",\"upload_events\":false}]";
    CHECK(config_put_json("nas", ok, strlen(ok), &e) == CONFIG_OK, "an FTP share: %s", e.n ? e.e[0].msg : "");
    vigil_config_t c;
    config_get(&c);
    CHECK(c.n_nas == 1 && !strcmp(c.nas[0].type, "ftp") && c.nas[0].port == 21 && !c.nas[0].anonymous &&
              !strcmp(c.nas[0].path, "/nvr/up") && !strcmp(c.nas[0].password, "Ftp-Pass1"),
          "its fields, port 21");
    /* upload_events off (an older share): no channel's video, the kinds it
     * uploaded kept; its snapshots by default: every channel, every kind. */
    CHECK(!c.nas[0].video_cams[0] && !strcmp(c.nas[0].video_events, "motion,ai") &&
              !strcmp(c.nas[0].snap_cams, "all") && !strcmp(c.nas[0].snap_events, "continuous,motion,alarm,ai,pos"),
          "upload_events false: video of no channel (%s: %s); snapshots %s: %s", c.nas[0].video_cams,
          c.nas[0].video_events, c.nas[0].snap_cams, c.nas[0].snap_events);
    FILE *fp = fopen(path, "r");
    static char raw[1 << 20];
    raw[0] = 0;
    if (fp) {
        size_t n = fread(raw, 1, sizeof raw - 1, fp);
        raw[n] = 0;
        fclose(fp);
    }
    const char *nas = strstr(raw, "\nnas:");
    CHECK(!strstr(raw, "Ftp-Pass1") && nas && strstr(nas, "type: ftp") && strstr(nas, "password: \"enc:v1:"),
          "the password sealed in the file: %.400s", nas ? nas : "(no nas)");

    static const char anon[] = "[{\"name\":\"pub\",\"type\":\"ftp\",\"server\":\"10.0.0.9\",\"port\":2121,"
                               "\"anonymous\":true}]";
    e.n = 0;
    CHECK(config_put_json("nas", anon, strlen(anon), &e) == CONFIG_OK, "anonymous, no share needed: %s",
          e.n ? e.e[0].msg : "");
    static const char nouser[] = "[{\"name\":\"x\",\"type\":\"ftp\",\"server\":\"10.0.0.9\"}]";
    e.n = 0;
    CHECK(config_put_json("nas", nouser, strlen(nouser), &e) == CONFIG_EINVAL && e.n &&
              !strcmp(e.e[0].path, "nas[0].user"),
          "no user and not anonymous: refused (%s)", e.n ? e.e[0].path : "");
    static const char dots[] = "[{\"name\":\"x\",\"type\":\"ftp\",\"server\":\"h\",\"anonymous\":true,"
                               "\"path\":\"/up/../etc\"}]";
    e.n = 0;
    CHECK(config_put_json("nas", dots, strlen(dots), &e) == CONFIG_EINVAL, "a path with .. refused");
    static const char brk[] = "[{\"name\":\"x\",\"type\":\"ftp\",\"server\":\"h\",\"anonymous\":true,"
                              "\"path\":\"/up\\r\\nDELE x\"}]";
    e.n = 0;
    CHECK(config_put_json("nas", brk, strlen(brk), &e) == CONFIG_EINVAL, "a path with a line break refused");
    static const char port[] = "[{\"name\":\"x\",\"type\":\"ftp\",\"server\":\"h\",\"anonymous\":true,"
                               "\"port\":70000}]";
    e.n = 0;
    CHECK(config_put_json("nas", port, strlen(port), &e) == CONFIG_EINVAL, "port 70000 refused");
    static const char smb[] = "[{\"name\":\"s\",\"type\":\"smb\",\"server\":\"h\",\"guest\":true}]";
    e.n = 0;
    CHECK(config_put_json("nas", smb, strlen(smb), &e) == CONFIG_EINVAL && e.n && !strcmp(e.e[0].path, "nas[0].share"),
          "SMB still needs its share");

    /* The lists: channels as the disk groups take them, the schedule's
     * kinds of event; another word refused. */
    static const char lists[] = "[{\"name\":\"l\",\"type\":\"ftp\",\"server\":\"h\",\"anonymous\":true,"
                                "\"video_cameras\":\"2,4\",\"video_events\":\"continuous, alarm\","
                                "\"snapshot_cameras\":\"\",\"snapshot_events\":\"\"}]";
    e.n = 0;
    CHECK(config_put_json("nas", lists, strlen(lists), &e) == CONFIG_OK, "lists: %s", e.n ? e.e[0].msg : "");
    config_get(&c);
    CHECK(config_channels_bits(c.nas[0].video_cams) == 0xAu &&
              config_events_bits(c.nas[0].video_events) == (SCHED_EV_CONT | SCHED_EV_ALARM) &&
              !config_channels_bits(c.nas[0].snap_cams) && !config_events_bits(c.nas[0].snap_events),
          "video of 2 and 4, continuous and alarm; no snapshots");
    static const char badev[] = "[{\"name\":\"l\",\"type\":\"ftp\",\"server\":\"h\",\"anonymous\":true,"
                                "\"video_events\":\"motion,human\"}]";
    e.n = 0;
    CHECK(config_put_json("nas", badev, strlen(badev), &e) == CONFIG_EINVAL && e.n &&
              !strcmp(e.e[0].path, "nas[0].video_events"),
          "an event that is not a kind of the schedule refused (%s)", e.n ? e.e[0].path : "");
    static const char badch[] = "[{\"name\":\"l\",\"type\":\"ftp\",\"server\":\"h\",\"anonymous\":true,"
                                "\"snapshot_cameras\":\"1,99\"}]";
    e.n = 0;
    CHECK(config_put_json("nas", badch, strlen(badch), &e) == CONFIG_EINVAL && e.n &&
              !strcmp(e.e[0].path, "nas[0].snapshot_cameras"), "a channel out of range refused");

    /* An older file: upload_snapshots / upload_events read as the lists,
     * the file written anew without them. */
    char old_path[128];
    snprintf(old_path, sizeof old_path, "%s/old.yaml", g_dir);
    fp = fopen(old_path, "w");
    if (fp) {
        fputs("version: 2\nnas:\n"
              "- name: a\n  type: ftp\n  server: h\n  anonymous: true\n  upload_snapshots: false\n"
              "  upload_events: true\n"
              "- name: b\n  type: ftp\n  server: h\n  anonymous: true\n  upload_snapshots: true\n"
              "  upload_events: false\n  video_events: alarm\n",
              fp);
        fclose(fp);
    }
    CHECK(config_init(old_path) == 0, "an older file loads");
    config_get(&c);
    CHECK(c.n_nas == 2 && !c.nas[0].snap_cams[0] && !strcmp(c.nas[0].snap_events, "continuous,motion,alarm,ai,pos") &&
              !strcmp(c.nas[0].video_cams, "all") && !strcmp(c.nas[0].video_events, "motion,ai") &&
              !strcmp(c.nas[1].snap_cams, "all") && !c.nas[1].video_cams[0] && !strcmp(c.nas[1].video_events, "alarm"),
          "a: snapshots off, clips on; b: snapshots on, clips off, its own video_events kept (%s/%s %s/%s)",
          c.nas[0].snap_cams, c.nas[0].video_cams, c.nas[1].snap_cams, c.nas[1].video_events);
    raw[0] = 0;
    fp = fopen(old_path, "r");
    if (fp) {
        size_t n = fread(raw, 1, sizeof raw - 1, fp);
        raw[n] = 0;
        fclose(fp);
    }
    CHECK(!strstr(raw, "upload_snapshots") && !strstr(raw, "upload_events") && strstr(raw, "video_cameras: all"),
          "written anew with the lists: %.300s", strstr(raw, "\nnas:") ? strstr(raw, "\nnas:") : raw);
    CHECK(config_init(path) == 0, "back to the test's file");
}

/* ---- the uploads -------------------------------------------------------------------------------- */

static struct {
    int      exports, empty, fail;
    int      cam, stream;
    uint64_t from, to;
} F;

static int fake_export(void *user, const bak_export_t *x, bak_sink_fn fn, void *su, uint64_t *end, char *err,
                       size_t cap)
{
    (void)user;
    F.exports++;
    F.cam = x->cam;
    F.stream = x->stream;
    F.from = x->from_us;
    F.to = x->to_us;
    *end = x->to_us;
    if (F.fail) {
        snprintf(err, cap, "a chunk was reused");
        return BAK_EFAIL;
    }
    if (F.empty) return 0;
    if (fn(su, "MP4-", 4) < 0 || fn(su, "CLIP", 4) < 0) return BAK_ESTOP;
    return 0;
}

static void ftp_share(vigil_config_t *c, const char *name, int port, int snaps, int events)
{
    config_nas_t *n = &c->nas[c->n_nas++];
    memset(n, 0, sizeof *n);
    snprintf(n->name, sizeof n->name, "%s", name);
    snprintf(n->type, sizeof n->type, "ftp");
    snprintf(n->server, sizeof n->server, "127.0.0.1");
    snprintf(n->user, sizeof n->user, "nvr");
    snprintf(n->password, sizeof n->password, "pw1");
    snprintf(n->path, sizeof n->path, "/up/%s", name);
    n->port = port;
    snprintf(n->snap_cams, sizeof n->snap_cams, "%s", snaps ? "all" : "");
    snprintf(n->snap_events, sizeof n->snap_events, "continuous,motion,alarm,ai,pos");
    snprintf(n->video_cams, sizeof n->video_cams, "%s", events ? "all" : "");
    snprintf(n->video_events, sizeof n->video_events, "motion,alarm,ai,pos");
}

static int wait_for(int (*cond)(void), int ms)
{
    for (int t = 0; t < ms; t += 20) {
        if (cond()) return 1;
        usleep(20000);
    }
    return cond();
}

static int st_fails(void)
{
    nas_up_state_t st;
    return nas_up_status("box", &st) == 0 && st.fails >= 1;
}

static int st_done2(void)
{
    nas_up_state_t st;
    return nas_up_status("box", &st) == 0 && st.done >= 2;
}

static void test_uploads(void)
{
    static bak_src_t src = { .export_mp4 = fake_export };
    static vigil_config_t c;
    memset(&c, 0, sizeof c);
    c.record.pre_s = 5;
    c.record.post_s = 10;
    ftp_share(&c, "box", S.port, 1, 1);
    ftp_share(&c, "snaps", S.port, 1, 0);
    nas_up_set_timing(1, 0);
    nas_up_manual_clock(1);
    nas_up_apply(&c);
    CHECK(nas_up_start(&src) == 0, "the uploader");

    /* The names. */
    struct tm tm = { .tm_year = 126, .tm_mon = 11, .tm_mday = 3, .tm_hour = 10, .tm_min = 15, .tm_sec = 7,
                     .tm_isdst = -1 };
    time_t t = mktime(&tm);
    char name[160];
    CHECK(nas_up_snap_name(name, sizeof name, 1, t, 123, "manual") == 0 &&
              !strcmp(name, "ch01/2026-12-03/101507-123_manual.jpg"), "a snapshot's name: %s", name);
    CHECK(nas_up_clip_name(name, sizeof name, 12, t, t + 75, "line crossing/x") == 0 &&
              !strcmp(name, "ch12/2026-12-03/101507-101622_line_crossing_x.mp4"), "a clip's name: %s", name);

    /* A snapshot: to both shares. */
    char local[128];
    snprintf(local, sizeof local, "%s/ch01_x.jpg", g_dir);
    FILE *fp = fopen(local, "w");
    fputs("JPEGDATA", fp);
    fclose(fp);
    CHECK(nas_up_snapshot(1, local, t, 123, "manual") == 2, "queued for both shares");
    CHECK(nas_up_idle_wait(5000) == 0, "sent");
    CHECK(srv_has("/up/box/ch01/2026-12-03/101507-123_manual.jpg", "JPEGDATA") &&
              srv_has("/up/snaps/ch01/2026-12-03/101507-123_manual.jpg", "JPEGDATA"),
          "the snapshot on the server, in each share's path");
    nas_up_state_t st;
    CHECK(nas_up_status("box", &st) == 0 && st.done == 1 && st.connected && !st.fails && st.last_ok &&
              !strcmp(st.last_file, "ch01/2026-12-03/101507-123_manual.jpg") && !st.queued,
          "box's state: one uploaded");
    CHECK(nas_up_status("none", &st) < 0, "no state for a share that is not there");

    /* An event: a detection from t to t+20 on channel 3; its clip once
     * the post is over: pre before, post after, to box only. */
    nas_up_detection(2, 1u << 0, 1u << 0, t);
    nas_up_detection(2, 1u << 1, 3u, t + 4);
    nas_up_detection(2, 1u << 0, 1u << 1, t + 8);
    nas_up_detection(2, 1u << 1, 0, t + 20);
    nas_up_tick(t + 25);
    CHECK(F.exports == 0, "nothing while the post goes on");
    nas_up_tick(t + 30);
    CHECK(nas_up_idle_wait(5000) == 0, "the clip sent");
    CHECK(F.exports == 1 && F.cam == 3 && F.stream == 0 && F.from == (uint64_t)(t - 5) * 1000000u &&
              F.to == (uint64_t)(t + 30) * 1000000u,
          "the clip's range: pre_s before, post_s after (%d, cam %d)", F.exports, F.cam);
    CHECK(nas_up_clip_name(name, sizeof name, 3, t - 5, t + 30, "motion") == 0, "name");
    char full[256];
    snprintf(full, sizeof full, "/up/box/%s", name);
    CHECK(srv_has(full, "MP4-CLIP") && !srv_has("/up/snaps/ch03", NULL), "the clip on box: %s", full);
    if (g_fail) srv_list();

    /* A new detection within the post goes on with it: one clip. */
    nas_up_detection(4, 1u, 1u, t);
    nas_up_detection(4, 1u, 0, t + 2);
    nas_up_tick(t + 5);
    nas_up_detection(4, 1u, 1u, t + 6);
    nas_up_detection(4, 1u, 0, t + 9);
    nas_up_tick(t + 15);
    nas_up_tick(t + 19);
    CHECK(nas_up_idle_wait(5000) == 0 && F.exports == 2 && F.from == (uint64_t)(t - 5) * 1000000u &&
              F.to == (uint64_t)(t + 19) * 1000000u,
          "two detections a post apart: one clip");

    /* Nothing recorded then: no file. */
    int n0 = S.n;
    F.empty = 1;
    nas_up_event(6, t, t + 10, SCHED_EV_MOTION, "motion");
    CHECK(nas_up_idle_wait(5000) == 0 && S.n == n0, "nothing recorded: no file on the server");
    F.empty = 0;

    /* The server refuses the login: the share's files wait, it says why;
     * let in, they go. */
    S.refuse_login = 1;
    nas_up_event(7, t, t + 10, SCHED_EV_AI, "human");
    CHECK(wait_for(st_fails, 5000), "a failed login counted");
    nas_up_status("box", &st);
    CHECK(!st.connected && strstr(st.error, "530") && st.queued == 1, "the state: why, one waiting (%s)", st.error);
    S.refuse_login = 0;
    CHECK(nas_up_idle_wait(8000) == 0, "sent after the retry");
    nas_up_status("box", &st);
    CHECK(st.connected && !st.fails && !st.error[0], "logged in again");

    /* A file the server refuses: tried again, then given up. */
    unsigned dropped = st.dropped;
    S.refuse_stor = 100;
    nas_up_file("box", local, "refused.jpg", 0);
    CHECK(nas_up_idle_wait(30000) == 0, "given up after its tries");
    nas_up_status("box", &st);
    CHECK(st.dropped == dropped + 1 && st.connected && strstr(st.error, "553"), "dropped, said (%s)", st.error);
    S.refuse_stor = 0;

    /* A snapshot deleted before its turn: left out. A file to delete
     * once sent: gone. */
    char tmp[128];
    snprintf(tmp, sizeof tmp, "%s/tmp.bin", g_dir);
    fp = fopen(tmp, "w");
    fputs("T", fp);
    fclose(fp);
    nas_up_file("box", "/nonexistent/x.jpg", "gone.jpg", 0);
    nas_up_file("box", tmp, "tmp.bin", 1);
    struct stat sb;
    CHECK(nas_up_idle_wait(5000) == 0 && !srv_has("/up/box/gone.jpg", NULL) && srv_has("/up/box/tmp.bin", "T") &&
              stat(tmp, &sb) < 0,
          "a missing file left out; a temporary one removed once sent");

    /* The queue is bounded: with the server down, the oldest go. */
    static vigil_config_t d;
    d = c;
    d.nas[0].port = dead_port();
    nas_up_apply(&d);
    for (int i = 0; i < NAS_UP_QUEUE + 5; ++i) {
        char r[32];
        snprintf(r, sizeof r, "q%02d.jpg", i);
        nas_up_file("box", local, r, 0);
    }
    usleep(300000);
    nas_up_status("box", &st);
    CHECK(st.queued <= NAS_UP_QUEUE && st.dropped >= dropped + 5 && st.fails >= 1 && strstr(st.error, "connect"),
          "at most %d waiting (%d), the oldest dropped; why: %s", NAS_UP_QUEUE, st.queued, st.error);
    /* The share removed: its files go with it. */
    d.n_nas = 1;
    snprintf(d.nas[0].name, sizeof d.nas[0].name, "snaps");
    d.nas[0] = c.nas[1];
    nas_up_apply(&d);
    CHECK(nas_up_status("box", &st) < 0 && nas_up_idle_wait(3000) == 0, "box removed: nothing waits for it");
    CHECK(nas_up_file("box", local, "x.jpg", 0) < 0, "no queue for a share not there");
    nas_up_stop();
    (void)st_done2;
}

/* What each share takes, video and snapshots apart: its channels, and of
 * those the kinds of event it ticked (a snapshot by hand: any). Clips
 * named after the first event of a kind the share takes; an alarm rule's
 * record action a clip of its own length; the continuous recording cut on
 * the clock every record.block_min minutes (an hour with blocks by size). */
static void test_filters(void)
{
    static bak_src_t src = { .export_mp4 = fake_export };
    static vigil_config_t c;
    memset(&c, 0, sizeof c);
    c.record.pre_s = 5;
    c.record.post_s = 10;
    snprintf(c.record.block, sizeof c.record.block, "time");
    c.record.block_min = 15;
    c.n_cameras = 4;
    for (int i = 0; i < 4; ++i) {
        snprintf(c.cameras[i].addr.protocol, sizeof c.cameras[i].addr.protocol, "rtsp");
        c.cameras[i].enabled = 1;
    }
    ftp_share(&c, "fa", S.port, 1, 1);
    snprintf(c.nas[0].video_cams, sizeof c.nas[0].video_cams, "1,2");
    snprintf(c.nas[0].video_events, sizeof c.nas[0].video_events, "motion");
    snprintf(c.nas[0].snap_cams, sizeof c.nas[0].snap_cams, "1");
    snprintf(c.nas[0].snap_events, sizeof c.nas[0].snap_events, "continuous");
    ftp_share(&c, "fb", S.port, 1, 1);
    snprintf(c.nas[1].video_events, sizeof c.nas[1].video_events, "continuous,alarm,ai");
    snprintf(c.nas[1].snap_cams, sizeof c.nas[1].snap_cams, "2,3");
    snprintf(c.nas[1].snap_events, sizeof c.nas[1].snap_events, "motion,alarm");
    nas_up_set_timing(1, 0);
    nas_up_manual_clock(1);
    nas_up_apply(&c);
    CHECK(nas_up_start(&src) == 0, "the uploader");

    CHECK(nas_up_snap_kind("manual") == 0 && nas_up_snap_kind("playback") == 0 &&
              nas_up_snap_kind("schedule") == SCHED_EV_CONT && nas_up_snap_kind("motion") == SCHED_EV_MOTION &&
              nas_up_snap_kind("human") == SCHED_EV_AI && nas_up_snap_kind("plate") == SCHED_EV_AI &&
              nas_up_snap_kind("alarm_input") == SCHED_EV_ALARM && nas_up_snap_kind("video_loss") == SCHED_EV_ALARM &&
              nas_up_snap_kind("disk_full") == SCHED_EV_ALARM,
          "a snapshot's kind: by hand none, the schedule's continuous, an event's its kind, the rest alarm");

    struct tm tm = { .tm_year = 126, .tm_mon = 11, .tm_mday = 3, .tm_hour = 10, .tm_min = 0, .tm_sec = 0,
                     .tm_isdst = -1 };
    time_t t0 = mktime(&tm), t = t0 + 300;
    char local[128], name[160], full[256];
    snprintf(local, sizeof local, "%s/f.jpg", g_dir);
    FILE *fp = fopen(local, "w");
    fputs("SNAP", fp);
    fclose(fp);
    CHECK(nas_up_snapshot(1, local, t, 1, "schedule") == 1 && nas_up_snapshot(2, local, t, 2, "schedule") == 0 &&
              nas_up_snapshot(1, local, t, 3, "motion") == 0 && nas_up_snapshot(2, local, t, 4, "motion") == 1 &&
              nas_up_snapshot(3, local, t, 5, "alarm_input") == 1 && nas_up_snapshot(3, local, t, 6, "human") == 0 &&
              nas_up_snapshot(3, local, t, 7, "manual") == 1 && nas_up_snapshot(4, local, t, 8, "manual") == 0,
          "snapshots: each to the shares that take its channel and kind (by hand: its channel)");
    CHECK(nas_up_idle_wait(5000) == 0, "sent");
    nas_up_snap_name(name, sizeof name, 1, t, 1, "schedule");
    snprintf(full, sizeof full, "/up/fa/%s", name);
    int ok = srv_has(full, "SNAP");
    nas_up_snap_name(name, sizeof name, 3, t, 7, "manual");
    snprintf(full, sizeof full, "/up/fb/%s", name);
    CHECK(ok && srv_has(full, "SNAP") && !srv_has("/up/fa/ch03", NULL), "on fa and fb as chosen");

    /* Clips. Motion on CAM1: fa (1,2 motion), not fb (no motion). */
    int x0 = F.exports;
    nas_up_detection(0, CH_EV_MOTION, CH_EV_MOTION, t);
    nas_up_detection(0, CH_EV_MOTION, 0, t + 5);
    nas_up_tick(t + 15);
    CHECK(nas_up_idle_wait(5000) == 0 && F.exports == x0 + 1, "motion on CAM1: one clip (%d)", F.exports - x0);
    nas_up_clip_name(name, sizeof name, 1, t - 5, t + 15, "motion");
    snprintf(full, sizeof full, "/up/fa/%s", name);
    CHECK(srv_has(full, "MP4-CLIP"), "to fa: %s", full);
    /* A person on CAM3: fb (every channel's AI), not fa (1,2). */
    x0 = F.exports;
    nas_up_detection(2, CH_EV_HUMAN, CH_EV_HUMAN, t);
    nas_up_detection(2, CH_EV_HUMAN, 0, t + 5);
    nas_up_tick(t + 15);
    nas_up_clip_name(name, sizeof name, 3, t - 5, t + 15, "human");
    snprintf(full, sizeof full, "/up/fb/%s", name);
    CHECK(nas_up_idle_wait(5000) == 0 && F.exports == x0 + 1 && srv_has(full, "MP4-CLIP"), "a person on CAM3: to fb");
    /* Motion then a vehicle on CAM2, one clip: fa names it after the
     * motion, fb after the vehicle. */
    x0 = F.exports;
    nas_up_detection(1, CH_EV_MOTION, CH_EV_MOTION, t);
    nas_up_detection(1, CH_EV_VEHICLE, CH_EV_MOTION | CH_EV_VEHICLE, t + 2);
    nas_up_detection(1, CH_EV_MOTION | CH_EV_VEHICLE, 0, t + 6);
    nas_up_tick(t + 16);
    CHECK(nas_up_idle_wait(5000) == 0 && F.exports == x0 + 2, "motion and a vehicle on CAM2: a clip to each");
    nas_up_clip_name(name, sizeof name, 2, t - 5, t + 16, "motion");
    snprintf(full, sizeof full, "/up/fa/%s", name);
    ok = srv_has(full, "MP4-CLIP");
    nas_up_clip_name(name, sizeof name, 2, t - 5, t + 16, "vehicle");
    snprintf(full, sizeof full, "/up/fb/%s", name);
    CHECK(ok && srv_has(full, "MP4-CLIP"), "each named after the first event it takes");
    /* The camera's alarm input on CAM2: fb only. An alarm rule's record
     * action on CAM4 for 30 s: its clip ends then, not at the post. */
    x0 = F.exports;
    nas_up_detection(1, CH_EV_ALARM_IN, CH_EV_ALARM_IN, t);
    nas_up_detection(1, CH_EV_ALARM_IN, 0, t + 1);
    nas_up_alarm(3, t, t + 30);
    nas_up_tick(t + 29);
    CHECK(nas_up_idle_wait(5000) == 0 && F.exports == x0 + 1, "the alarm input's clip; the rule's not yet");
    nas_up_tick(t + 30);
    CHECK(nas_up_idle_wait(5000) == 0 && F.exports == x0 + 2 && F.cam == 4 &&
              F.from == (uint64_t)(t - 5) * 1000000u && F.to == (uint64_t)(t + 30) * 1000000u,
          "the rule's: pre_s before to its end (%d)", F.exports - x0);
    nas_up_clip_name(name, sizeof name, 4, t - 5, t + 30, "alarm");
    snprintf(full, sizeof full, "/up/fb/%s", name);
    CHECK(srv_has(full, "MP4-CLIP") && !srv_has("/up/fa/ch04", NULL), "named alarm, on fb");

    /* Continuous, blocks of 15 min: fb's every channel with a camera, cut
     * at 10:15 and 10:30. */
    x0 = F.exports;
    nas_up_tick(t0 + 120);
    nas_up_tick(t0 + 899);
    CHECK(nas_up_idle_wait(3000) == 0 && F.exports == x0, "nothing before the cut");
    nas_up_tick(t0 + 900);
    CHECK(nas_up_idle_wait(5000) == 0 && F.exports == x0 + 4, "10:15: a clip of each camera (%d)", F.exports - x0);
    nas_up_clip_name(name, sizeof name, 1, t0, t0 + 900, "continuous");
    snprintf(full, sizeof full, "/up/fb/%s", name);
    CHECK(srv_has(full, "MP4-CLIP") && !srv_has("/up/fa/ch01/2026-12-03/100000-101500_continuous.mp4", NULL),
          "10:00 to 10:15 on fb: %s", full);
    nas_up_tick(t0 + 1800);
    CHECK(nas_up_idle_wait(5000) == 0 && F.exports == x0 + 8 && F.cam == 4 &&
              F.from == (uint64_t)(t0 + 900) * 1000000u && F.to == (uint64_t)(t0 + 1800) * 1000000u,
          "10:30: the next quarter");
    /* Blocks by size: an hour, on the hour. */
    snprintf(c.record.block, sizeof c.record.block, "size");
    nas_up_apply(&c);
    x0 = F.exports;
    nas_up_tick(t0 + 1860);
    nas_up_tick(t0 + 3599);
    CHECK(nas_up_idle_wait(3000) == 0 && F.exports == x0, "an hour: nothing at 10:45");
    nas_up_tick(t0 + 3600);
    CHECK(nas_up_idle_wait(5000) == 0 && F.exports == x0 + 4 && F.from == (uint64_t)t0 * 1000000u &&
              F.to == (uint64_t)(t0 + 3600) * 1000000u,
          "11:00: 10:00 to 11:00");
    /* No share takes it: nothing. */
    snprintf(c.nas[1].video_events, sizeof c.nas[1].video_events, "alarm");
    nas_up_apply(&c);
    x0 = F.exports;
    nas_up_tick(t0 + 3700);
    nas_up_tick(t0 + 7200);
    CHECK(nas_up_idle_wait(3000) == 0 && F.exports == x0, "continuous unticked: no clips");
    nas_up_stop();
}

static void test_button(void)
{
    config_nas_t n = { 0 };
    snprintf(n.type, sizeof n.type, "ftp");
    snprintf(n.server, sizeof n.server, "127.0.0.1");
    snprintf(n.user, sizeof n.user, "nvr");
    snprintf(n.password, sizeof n.password, "pw1");
    snprintf(n.path, sizeof n.path, "/test/dir");
    n.port = S.port;
    char msg[256];
    int files = S.n, deles = S.deles;
    CHECK(nas_up_test(&n, msg, sizeof msg) == 0 && strstr(msg, "wrote and deleted") && S.n == files &&
              S.deles == deles + 1 && strstr(S.dirs, "|/test/dir|"),
          "Test: logged in, wrote and deleted a file in the path: %s", msg);
    snprintf(n.password, sizeof n.password, "bad");
    CHECK(nas_up_test(&n, msg, sizeof msg) < 0 && strstr(msg, "refused") && !strstr(msg, "bad"),
          "Test, a wrong password: %s", msg);
    snprintf(n.password, sizeof n.password, "pw1");
    S.refuse_stor = 1;
    CHECK(nas_up_test(&n, msg, sizeof msg) < 0 && strstr(msg, "cannot write"), "Test, no writing: %s", msg);
    S.refuse_stor = 0;
    n.port = dead_port();
    CHECK(nas_up_test(&n, msg, sizeof msg) < 0 && strstr(msg, "cannot connect"), "Test, nobody there: %s", msg);
}

int main(void)
{
    snprintf(g_dir, sizeof g_dir, "/tmp/vigil-ftp-XXXXXX");
    if (!mkdtemp(g_dir)) return 1;
    srv_start();
    test_parse();
    test_client();
    test_config();
    test_uploads();
    test_filters();
    test_button();
    srv_stop();
    char cmd[128];
    snprintf(cmd, sizeof cmd, "rm -rf %s", g_dir);
    if (system(cmd)) {}
    if (!g_fail) printf("test_ftp: all passed\n");
    return g_fail;
}
