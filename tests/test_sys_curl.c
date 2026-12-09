/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_sys_curl.c — mail, DDNS and the alarm center's requests, as the
 * curl options they become (sys_curl.h). */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "vg_qos.h"
#include "sys.h"
#include "sys_curl.h"
#include "hook_tmpl.h"
#include "sys_fake.h"

void test_sys_curl(void);

/* Telegram: every call's curl options kept; "Unauthorized" for a bad
 * token, sendVideo refused so that sendDocument is tried. */
static char g_tg_seen[16384];
static int fake_telegram(const char *const *argv, char *out, size_t cap)
{
    (void)argv;
    size_t n = strlen(g_tg_seen);
    snprintf(g_tg_seen + n, sizeof g_tg_seen - n, "%s---\n", fake_stdin);
    if (strstr(fake_stdin, "/botBAD:")) {
        snprintf(out, cap, "{\"ok\":false,\"error_code\":401,\"description\":\"Unauthorized\"}");
        return 0;
    }
    /* Chat 222: a video taken, its answer longer than any buffer (cut). */
    if (strstr(fake_stdin, "chat_id=222") && strstr(fake_stdin, "/sendVideo\"")) {
        size_t k = (size_t)snprintf(out, cap, "{\"ok\":true,\"result\":{\"video\":\"");
        while (k + 1 < cap) out[k++] = 'v';
        out[k] = 0;
        return 0;
    }
    /* Chat 333: a refusal whose description repeats the token. */
    if (strstr(fake_stdin, "chat_id=333")) {
        snprintf(out, cap, "{\"ok\":false,\"error_code\":400,\"description\":\"Bad Request: bot123456:AAbbCC_dd-ee "
                           "and 123456:AAbbCC_dd-ee again\"}");
        return 0;
    }
    if (strstr(fake_stdin, "/sendVideo\"")) {
        snprintf(out, cap, "{\"ok\":false,\"error_code\":400,\"description\":\"Bad Request: wrong file\"}");
        return 0;
    }
    snprintf(out, cap, "{\"ok\":true,\"result\":{}}");
    return 0;
}

/* freedns.afraid.org: the account's list, then the update. */
static char g_fd_seen[2048];
static int fake_freedns(const char *const *argv, char *out, size_t cap)
{
    (void)argv;
    size_t n = strlen(g_fd_seen);
    snprintf(g_fd_seen + n, sizeof g_fd_seen - n, "%s", fake_stdin);
    if (strstr(fake_stdin, "/api/?action=getdyndns&v=2&sha=")) {
        /* sha1("u|p") */
        if (!strstr(fake_stdin, "sha=d69e73bfb901bfc003ce93c17dacd09384dce592")) {
            snprintf(out, cap, "ERROR: Could not authenticate.");
            return 0;
        }
        /* Over 4 KiB of other hosts first: the host's record past them. */
        size_t k = 0;
        for (int i = 0; i < 80 && k + 100 < cap; ++i)
            k += (size_t)snprintf(out + k, cap - k, "host%02d.mooo.com|203.0.113.%d|http://freedns.afraid.org/dynamic/"
                                                    "update.php?OTHERKEY%02d\n", i, i, i);
        snprintf(out + k, cap - k, "nvr.mooo.com|2001:db8::1|http://freedns.afraid.org/dynamic/update.php?V6KEY\n"
                           "other.mooo.com|203.0.113.9|http://freedns.afraid.org/dynamic/update.php?OTHER\n"
                           "NVR.mooo.com|203.0.113.5|http://freedns.afraid.org/dynamic/update.php?S3cr3tKey%%3D\n");
        return 0;
    }
    if (strstr(fake_stdin, "update.php?S3cr3tKey%3D") || strstr(fake_stdin, "update.php?DirectKey")) {
        snprintf(out, cap, "Updated 1 host(s) nvr.mooo.com to 203.0.113.7 in 0.2 seconds");
        return 0;
    }
    snprintf(out, cap, "ERROR: Unable to locate this record");
    return 0;
}

static int tmp_files(void)
{
    char p[512];
    snprintf(p, sizeof p, "%s/tmp", fake_root);
    DIR *d = opendir(p);
    int n = 0;
    struct dirent *e;
    while (d && (e = readdir(d)) != NULL) n += e->d_name[0] != '.';
    if (d) closedir(d);
    return n;
}

void test_sys_curl(void)
{
    fake_init();
    fake_mkdir("/tmp");
    fake_file("/etc/ssl/certs/ca-certificates.crt", "x");
    config_smtp_t s = { .enabled = 1, .server = "smtp.example.org", .port = 587, .security = "starttls",
                        .user = "nvr", .password = "pa:ss", .from = "nvr@example.org",
                        .to = "a@example.org, b@example.org" };
    char msg[256];
    fake_clear_log();
    CHECK(mail_send(&s, "Test", "line 1\nline 2\n", msg, sizeof msg) == 0, "mail: %s", msg);
    CHECK(fake_ran("curl -K -") && !strstr(fake_log, "pa:ss"), "the password is not on the command line");
    CHECK(strstr(fake_stdin, "url = \"smtp://smtp.example.org:587\"\n") && strstr(fake_stdin, "ssl-reqd\n") &&
          strstr(fake_stdin, "user = \"nvr:pa:ss\"\n") && strstr(fake_stdin, "mail-rcpt = \"a@example.org\"\n") &&
          strstr(fake_stdin, "mail-rcpt = \"b@example.org\"\n") &&
          strstr(fake_stdin, "mail-from = \"nvr@example.org\"\n") && strstr(fake_stdin, "cacert = \""),
          "curl options:\n%s", fake_stdin);
    CHECK(tmp_files() == 0, "the message file is removed");
    s.security[0] = 0;
    snprintf(s.security, sizeof s.security, "tls");
    s.port = 465;
    mail_send(&s, "Test", "x", msg, sizeof msg);
    CHECK(strstr(fake_stdin, "url = \"smtps://smtp.example.org:465\"") && strstr(fake_stdin, "ssl-reqd"), "TLS");
    snprintf(s.security, sizeof s.security, "none");
    s.user[0] = 0;
    mail_send(&s, "Test", "x", msg, sizeof msg);
    CHECK(!strstr(fake_stdin, "ssl-reqd") && !strstr(fake_stdin, "user ="), "no TLS, no login:\n%s", fake_stdin);
    fake_answer("curl", 67, "curl: (67) Login denied");
    CHECK(mail_send(&s, "T", "x", msg, sizeof msg) < 0 && strstr(msg, "Login denied"), "failure: %s", msg);
    /* Attachments: a file that cannot be read is said, nothing is sent */
    fake_answer("curl", 0, "");
    fake_clear_log();
    const char *files[] = { "/nonexistent/ch01_x.jpg" };
    CHECK(mail_send_files(&s, "T", "x", files, 1, msg, sizeof msg) < 0 && strstr(msg, "cannot read") &&
          !fake_ran("curl"), "an unreadable attachment: %s", msg);
    /* The picture is read under the root, as every file here: the fake
     * system's, not the host's. */
    fake_file("/mnt/sda1/snapshots/ch01_x.jpg", "\xff\xd8jpeg\xff\xd9");
    const char *ok_files[] = { "/mnt/sda1/snapshots/ch01_x.jpg" };
    CHECK(mail_send_files(&s, "T", "x", ok_files, 1, msg, sizeof msg) == 0 && fake_ran("curl -K -") &&
          strstr(fake_stdin, "upload-file = \"") && tmp_files() == 0,
          "with an attachment under the root: sent, the message removed (%s)", msg);
    fake_have("curl", 0);
    CHECK(mail_send(&s, "T", "x", msg, sizeof msg) < 0 && strstr(msg, "no curl"), "no curl: %s", msg);
    fake_have("curl", 1);
    s.to[0] = 0;
    CHECK(mail_send(&s, "T", "x", msg, sizeof msg) < 0, "no recipient");

    config_ddns_t d = { .enabled = 1, .provider = "dyndns", .host = "nvr.example.org", .user = "u",
                        .password = "p", .interval = 10 };
    fake_answer("curl", 0, "good 203.0.113.5\n");
    CHECK(ddns_update(&d, msg, sizeof msg) == 0 && strstr(msg, "good 203.0.113.5"), "dyndns: %s", msg);
    CHECK(strstr(fake_stdin, "url = \"https://members.dyndns.org/nic/update?hostname=nvr.example.org\"") &&
          strstr(fake_stdin, "user = \"u:p\""), "dyndns request:\n%s", fake_stdin);
    fake_answer("curl", 0, "badauth\n");
    CHECK(ddns_update(&d, msg, sizeof msg) < 0 && strstr(msg, "badauth"), "badauth: %s", msg);
    snprintf(d.provider, sizeof d.provider, "noip");
    fake_answer("curl", 0, "nochg 203.0.113.5");
    CHECK(ddns_update(&d, msg, sizeof msg) == 0 && strstr(fake_stdin, "dynupdate.no-ip.com"), "noip");
    snprintf(d.provider, sizeof d.provider, "custom");
    snprintf(d.url, sizeof d.url, "https://dns.example/update?h={host}&k={password}");
    fake_answer("curl", 0, "OK");
    CHECK(ddns_update(&d, msg, sizeof msg) == 0 &&
          strstr(fake_stdin, "url = \"https://dns.example/update?h=nvr.example.org&k=p\"") &&
          !strstr(fake_stdin, "user ="), "custom URL:\n%s", fake_stdin);

    /* freedns.afraid.org: by the account (its list gives the host's key)
     * or by the key alone, never in a message. */
    snprintf(d.provider, sizeof d.provider, "freedns");
    snprintf(d.host, sizeof d.host, "nvr.mooo.com");
    fake_handler("curl", fake_freedns);
    g_fd_seen[0] = 0;
    CHECK(ddns_update(&d, msg, sizeof msg) == 0 && strstr(msg, "Updated 1 host") && !strstr(msg, "S3cr3t") &&
          strstr(g_fd_seen, "url = \"https://freedns.afraid.org/dynamic/update.php?S3cr3tKey%3D\"") &&
          !strstr(g_fd_seen, "V6KEY") && !strstr(g_fd_seen, "OTHER") && !strstr(g_fd_seen, "user ="),
          "freedns by the account: %s\n%s", msg, g_fd_seen);
    snprintf(d.password, sizeof d.password, "wrong");
    CHECK(ddns_update(&d, msg, sizeof msg) < 0 && strstr(msg, "refused"), "freedns, a wrong password: %s", msg);
    snprintf(d.password, sizeof d.password, "p");
    snprintf(d.host, sizeof d.host, "missing.mooo.com");
    CHECK(ddns_update(&d, msg, sizeof msg) < 0 && strstr(msg, "no IPv4 record missing.mooo.com"),
          "freedns, no such record: %s", msg);
    d.user[0] = 0;
    snprintf(d.password, sizeof d.password, "DirectKey");
    g_fd_seen[0] = 0;
    CHECK(ddns_update(&d, msg, sizeof msg) == 0 && !strstr(g_fd_seen, "getdyndns") &&
          strstr(g_fd_seen, "update.php?DirectKey\""), "freedns by the key: %s", msg);
    snprintf(d.password, sizeof d.password, "BadKey");
    CHECK(ddns_update(&d, msg, sizeof msg) < 0 && strstr(msg, "Unable to locate"), "freedns, a bad key: %s", msg);
    fake_handler("curl", NULL);
    fake_answer("curl", 0, "ERROR: Address 203.0.113.7 has not changed.");
    snprintf(d.password, sizeof d.password, "DirectKey");
    CHECK(ddns_update(&d, msg, sizeof msg) == 0, "freedns, no change is success: %s", msg);
    snprintf(d.password, sizeof d.password, "bad key\"x");
    CHECK(ddns_update(&d, msg, sizeof msg) < 0 && strstr(msg, "no update key"), "freedns, a key curl cannot take");
    snprintf(d.user, sizeof d.user, "u");
    snprintf(d.password, sizeof d.password, "p");
    snprintf(d.host, sizeof d.host, "nvr.example.org");
    snprintf(d.provider, sizeof d.provider, "dyndns");

    /* Telegram: a text to two chats, a picture with its caption, a clip
     * (sendVideo refused: sent as a file), a bad token; the token only
     * in the URL on stdin, never on the command line or in a message. */
    config_telegram_t tg = { .enabled = 1, .token = "123456:AAbbCC_dd-ee", .chats = "111, -1002003004005", .photo = 1 };
    fake_handler("curl", fake_telegram);
    g_tg_seen[0] = 0;
    fake_clear_log();
    int sent = 0;
    CHECK(tg_send(&tg, "CAM1 Gate: Motion\n\"quoted\"", NULL, NULL, &sent, msg, sizeof msg) == 0 && sent == 2 &&
          strstr(msg, "2 chats"), "telegram: a text to two chats: %s", msg);
    CHECK(strstr(g_tg_seen, "url = \"https://api.telegram.org/bot123456:AAbbCC_dd-ee/sendMessage\"") &&
          strstr(g_tg_seen, "form-string = \"chat_id=111\"") &&
          strstr(g_tg_seen, "form-string = \"chat_id=-1002003004005\"") &&
          strstr(g_tg_seen, "form-string = \"text=CAM1 Gate: Motion\\n\\\"quoted\\\"\"") &&
          !strstr(fake_log, "AAbbCC"), "telegram: the request:\n%s", g_tg_seen);
    fake_file("/tmp/snap.jpg", "\xff\xd8x\xff\xd9");
    g_tg_seen[0] = 0;
    CHECK(tg_send(&tg, "CAM1 Gate: Motion", "/tmp/snap.jpg", NULL, NULL, msg, sizeof msg) == 0 &&
          strstr(g_tg_seen, "/sendPhoto\"") && strstr(g_tg_seen, "form-string = \"caption=CAM1 Gate: Motion\"") &&
          strstr(g_tg_seen, "form = \"photo=@/tmp/snap.jpg;type=image/jpeg;filename=alarm.jpg\""),
          "telegram: a picture with its caption:\n%s", g_tg_seen);
    {
        char p[512];
        snprintf(p, sizeof p, "%s/tmp/snap.jpg", fake_root);
        unlink(p);
    }
    g_tg_seen[0] = 0;
    CHECK(tg_send(&tg, "CAM1 Gate: Motion (15 s clip)", NULL, "/tmp/clip.mp4", NULL, msg, sizeof msg) == 0 &&
          strstr(g_tg_seen, "/sendVideo\"") && strstr(g_tg_seen, "/sendDocument\"") &&
          strstr(g_tg_seen, "form = \"document=@/tmp/clip.mp4;type=video/mp4;filename=alarm.mp4\"") &&
          !strstr(g_tg_seen, "sendMessage"), "telegram: a clip, as a file when not as a video:\n%s", g_tg_seen);
    /* A video taken whose answer is cut: sent, once (no file after it). */
    snprintf(tg.chats, sizeof tg.chats, "222");
    g_tg_seen[0] = 0;
    CHECK(tg_send(&tg, "clip", NULL, "/tmp/clip.mp4", NULL, msg, sizeof msg) == 0 && !strstr(g_tg_seen, "sendDocument"),
          "telegram: a video taken, its long answer cut: sent once (%s)", msg);
    /* A refusal that repeats the token: starred wherever it is. */
    snprintf(tg.chats, sizeof tg.chats, "333");
    CHECK(tg_send(&tg, "x", NULL, NULL, NULL, msg, sizeof msg) < 0 && !strstr(msg, "AAbbCC") && strstr(msg, "Bad Request"),
          "telegram: the token in Telegram's words starred: %s", msg);
    snprintf(tg.chats, sizeof tg.chats, "111, -1002003004005");
    snprintf(tg.token, sizeof tg.token, "BAD:token");
    CHECK(tg_send(&tg, "x", NULL, NULL, &sent, msg, sizeof msg) < 0 && sent == 0 && strstr(msg, "Unauthorized") &&
          strstr(msg, "111") && !strstr(msg, "BAD:token"), "telegram: a bad token: %s", msg);
    tg.token[0] = 0;
    CHECK(tg_send(&tg, "x", NULL, NULL, NULL, msg, sizeof msg) < 0 && strstr(msg, "no bot token"), "telegram: no token");
    snprintf(tg.token, sizeof tg.token, "1:a");
    tg.chats[0] = 0;
    CHECK(tg_send(&tg, "x", NULL, NULL, NULL, msg, sizeof msg) < 0 && strstr(msg, "no chat"), "telegram: no chat");
    fake_handler("curl", NULL);

    /* Webhooks: the templates filled, the token on stdin only, the method,
     * the body as JSON or a form with the picture, the status read. */
    {
        config_hook_t h = { .name = "ha", .enabled = 1, .url = "https://ha.local/api/webhook/{event}?cam={camera}",
                            .method = "post", .auth = "bearer", .token = "LongLivedT0ken", .timeout = 7,
                            .verify_tls = 1 };
        hook_vars_t v = { .id = 3, .camera = 1, .name = "Gate", .event = "motion", .label = "Motion",
                          .state = "start", .time = 1800000000, .detail = "", .device = "nvr" };
        int code = 0;
        fake_clear_log();
        fake_answer("curl", 0, "201");
        CHECK(hook_fire(&h, &v, NULL, &code, msg, sizeof msg) == 0 && code == 201 && !strcmp(msg, "HTTP 201") &&
                  strstr(fake_stdin, "url = \"https://ha.local/api/webhook/motion?cam=1\"") &&
                  strstr(fake_stdin, "request = \"POST\"") && strstr(fake_stdin, "Content-Type: application/json") &&
                  strstr(fake_stdin, "data-binary = \"@") &&
                  strstr(fake_stdin, "header = \"Authorization: Bearer LongLivedT0ken\"") &&
                  strstr(fake_stdin, "max-time = 7\n") && !strstr(fake_stdin, "insecure") &&
                  !strstr(fake_log, "LongLivedT0ken") && tmp_files() == 0,
              "webhook: POST, the alarm as JSON, bearer on stdin (%s):\n%s", msg, fake_stdin);
        snprintf(h.method, sizeof h.method, "put");
        snprintf(h.auth, sizeof h.auth, "basic");
        snprintf(h.user, sizeof h.user, "nvr");
        snprintf(h.token, sizeof h.token, "pa\"ss");
        snprintf(h.body, sizeof h.body, "{name} {label}");
        h.verify_tls = 0;
        fake_answer("curl", 0, "200");
        CHECK(hook_fire(&h, &v, NULL, &code, msg, sizeof msg) == 0 && strstr(fake_stdin, "request = \"PUT\"") &&
                  strstr(fake_stdin, "user = \"nvr:pa\\\"ss\"") && strstr(fake_stdin, "insecure\n") &&
                  strstr(fake_stdin, "Content-Type: text/plain") && !strstr(fake_stdin, "Authorization"),
              "webhook: PUT, basic, a text body, the certificate not checked:\n%s", fake_stdin);
        snprintf(h.method, sizeof h.method, "get");
        snprintf(h.auth, sizeof h.auth, "none");
        fake_answer("curl", 0, "204");
        CHECK(hook_fire(&h, &v, "/tmp/snap.jpg", &code, msg, sizeof msg) == 0 && !strstr(fake_stdin, "request") &&
                  !strstr(fake_stdin, "data-binary") && !strstr(fake_stdin, "form =") && !strstr(fake_stdin, "user ="),
              "webhook: GET, no body, no picture:\n%s", fake_stdin);
        snprintf(h.method, sizeof h.method, "post");
        h.body[0] = 0;
        fake_answer("curl", 0, "200");
        CHECK(hook_fire(&h, &v, "/tmp/snap.jpg", &code, msg, sizeof msg) == 0 &&
                  strstr(fake_stdin, "form = \"event=<") && strstr(fake_stdin, ";type=application/json\"") &&
                  strstr(fake_stdin, "form = \"snapshot=@/tmp/snap.jpg;type=image/jpeg;filename=snapshot.jpg\"") &&
                  !strstr(fake_stdin, "data-binary"),
              "webhook: with the picture, a form:\n%s", fake_stdin);
        fake_answer("curl", 0, "500");
        CHECK(hook_fire(&h, &v, NULL, &code, msg, sizeof msg) < 0 && code == 500 && !strcmp(msg, "HTTP 500"),
              "webhook: a 500: %s", msg);
        fake_answer("curl", 28, "curl: (28) Operation timed out after 7000 milliseconds\n200");
        CHECK(hook_fire(&h, &v, NULL, &code, msg, sizeof msg) < 0 && code == 200 && strstr(msg, "may have arrived"),
              "webhook: a 200, then curl timed out: not a success (%s)", msg);
        fake_answer("curl", 7, "curl: (7) Failed to connect to ha.local port 443: Connection refused\n000");
        CHECK(hook_fire(&h, &v, NULL, &code, msg, sizeof msg) < 0 && code == 0 && strstr(msg, "Connection refused") &&
                  !strstr(msg, "000"),
              "webhook: no answer: %s", msg);
        snprintf(h.url, sizeof h.url, "http://x/%s", "{detail}");
        char longd[200];
        memset(longd, '"', sizeof longd - 1);
        longd[sizeof longd - 1] = 0;
        v.detail = longd;
        fake_answer("curl", 0, "200");
        CHECK(hook_fire(&h, &v, NULL, &code, msg, sizeof msg) == 0 && strstr(fake_stdin, "http://x/%22%22%22"),
              "webhook: a detail URL-encoded in the URL");
    }

    fake_answer("curl", 0, "");
    CHECK(http_post_json("http://10.0.0.5:8000/alarm", "{\"a\":1}", msg, sizeof msg) == 0 &&
          strstr(fake_stdin, "url = \"http://10.0.0.5:8000/alarm\"") && strstr(fake_stdin, "data-binary = \"@") &&
          strstr(fake_stdin, "Content-Type: application/json") && tmp_files() == 0, "alarm POST:\n%s", fake_stdin);
    CHECK(!strstr(fake_stdin, "ip-tos"), "QoS off: no ip-tos (an older curl still works)");

    /* QoS: the alarm class for the alarm center and mail, management for DDNS */
    int dscp[QOS_CLASSES] = { [QOS_MANAGEMENT] = 16, [QOS_ALARM] = 18 };
    qos_set(dscp);
    http_post_json("http://10.0.0.5:8000/alarm", "{}", msg, sizeof msg);
    CHECK(strstr(fake_stdin, "ip-tos = 72\n") != NULL, "alarm POST: AF21 as ip-tos 72:\n%s", fake_stdin);
    fake_answer("curl", 0, "good 203.0.113.5");
    ddns_update(&d, msg, sizeof msg);
    CHECK(strstr(fake_stdin, "ip-tos = 64\n") != NULL, "DDNS: CS2 as ip-tos 64:\n%s", fake_stdin);
    int zero[QOS_CLASSES] = { 0 };
    qos_set(zero);
    fake_done();
}
