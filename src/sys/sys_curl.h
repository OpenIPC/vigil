/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sys_curl.h — mail, dynamic DNS and the alarm center, through curl.
 *
 * OpenIPC images carry curl built against mbedTLS with HTTP(S) and SMTP(S)
 * (libcurl-openipc; IMAP, POP3 and the like are left out). vigild uses it
 * rather than linking a TLS library of its own. Passwords never go on a
 * command line (any user can read those in /proc): curl reads its
 * options from stdin (-K -), and the message or payload from a file
 * vigild writes with mode 0600 and removes afterwards.
 */
#ifndef SYS_CURL_H
#define SYS_CURL_H

#include <stddef.h>

#include "config.h"

/* Is curl there? (Without it nothing here works; the pages say so.) */
int curl_available(void);

/* One mail to every address of s->to. 0 when the server took it, -1 with
 * `msg` (curl's own words: "Login denied", "SSL connect error", ...). */
int mail_send(const config_smtp_t *s, const char *subject, const char *body, char *msg, size_t cap);

/* The same with files attached (JPEGs, image/jpeg in base64, each named
 * by its base name), at most MAIL_FILES_MAX of 8 MiB each. */
#define MAIL_FILES_MAX 10
int mail_send_files(const config_smtp_t *s, const char *subject, const char *body, const char *const *files, int n,
                    char *msg, size_t cap);

/* Tell the dynamic DNS service this host's address (the service sees
 * where the request comes from). 0 on "good"/"nochg" (or a 2xx for a
 * custom URL), -1 with `msg`. */
int ddns_update(const config_ddns_t *d, char *msg, size_t cap);

/* POST `json` to `url` (http://host:port/path). 0 on a 2xx. */
int http_post_json(const char *url, const char *json, char *msg, size_t cap);

/* A POST to `url` -- form fields `fields` ("name=value", URL-encoded by
 * curl) or, with `files`, multipart: each file "name=@path;filename=...;type=..."
 * -- with "Authorization: Bearer <bearer>" when one is given (passed on
 * curl's stdin, never its command line). The HTTP status into *code (0: no
 * answer), the answer's body into `body`. 0 when an answer came, -1. */
int http_post_parts(const char *url, const char *bearer, const char *const *fields, int nfields,
                    const char *const *files, int nfiles, int *code, char *body, size_t cap);

/* Telegram's Bot API (core.telegram.org/bots/api), to each chat of
 * t->chats: the text (sendMessage), or the picture with the text as its
 * caption (sendPhoto) when `photo` is a JPEG's path; or, when `video` is
 * an MP4's path, that clip alone with the text as its caption
 * (sendVideo, else as a file: sendDocument).
 * The token is in the URL, which goes on curl's stdin, never a command
 * line or a message. 0 when every chat took everything, -1 with `msg`
 * (Telegram's own words: "Unauthorized", "Bad Request: chat not found").
 * `sent` (may be NULL): how many chats took at least the text. */
#define TG_TEXT_MAX 1000
int tg_send(const config_telegram_t *t, const char *text, const char *photo, const char *video, int *sent, char *msg,
            size_t cap);

/* A webhook's request (config hooks[], src/app/hooks.c): `url` and
 * `body` already filled (hook_tmpl.h), `ctype` the body's type; `photo`
 * (may be NULL; post and put only): the body goes as the form field
 * event and the JPEG as the file snapshot. The token or password goes
 * on curl's stdin, never its command line. 0 when the server answered
 * 2xx; -1 with why ("HTTP 401", curl's words). *code: the status, 0 none. */
int hook_send(const config_hook_t *h, const char *url, const char *body, const char *ctype, const char *photo,
              int *code, char *msg, size_t cap);
/* The same with the hook's templates filled from `v` (hook_tmpl.h): its
 * URL, and its body or the alarm as JSON. */
struct hook_vars;
int hook_fire(const config_hook_t *h, const struct hook_vars *v, const char *photo, int *code, char *msg,
              size_t cap);

#endif /* SYS_CURL_H */
