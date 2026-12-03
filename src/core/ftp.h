/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ftp.h — a small FTP client (RFC 959) for uploads: plain TCP, passive
 * mode, binary, one transfer at a time.
 *
 *   log in     the server's greeting (220), USER, PASS when it asks
 *              (331), anonymous as "anonymous" with an address for a
 *              password; then TYPE I.
 *   a file     EPSV (RFC 2428), PASV when the server does not know it;
 *              the data connection goes to the control connection's
 *              server whatever address PASV names (a server behind NAT
 *              names its inside one; and no third host is ever reached
 *              on a server's word), then STOR, the bytes, the end (226).
 *   folders    MKD of each part of a path, "exists already" (550)
 *              ignored: STOR says whether the folder is there.
 *
 * Every wait is bounded (ftp_opts_t.timeout_ms for each reply, each
 * connection and each write) and gives up early once *stop is set. A
 * path, a user or a password holding a line break is refused before
 * anything is sent: it would end the command and start another. The
 * password is never in a message.
 */
#ifndef FTP_H
#define FTP_H

#include <stddef.h>

#define FTP_PORT 21

typedef struct {
    const char *host;
    int         port;               /* 0: 21 */
    const char *user;               /* NULL or "": anonymous */
    const char *password;
    int         timeout_ms;         /* each wait; 0: 10 s */
    const volatile int *stop;       /* may be NULL */
} ftp_opts_t;

typedef struct ftp ftp_t;

/* What went wrong, for a caller that decides whether to try again: the
 * server could not be reached or would not log in (the session's fault:
 * every file waits), or one file failed (that file's). */
enum { FTP_OK = 0, FTP_ECONN = -1, FTP_ELOGIN = -2, FTP_EFILE = -3 };

/* Connect and log in. The session, or NULL with *rc (FTP_ECONN,
 * FTP_ELOGIN) and `err`. */
ftp_t *ftp_open(const ftp_opts_t *o, int *rc, char *err, size_t cap);

/* QUIT and close; NULL is nothing. */
void ftp_close(ftp_t *f);

/* Make each folder of `dir` ("a/b/c", "/up/a"), the ones there already
 * left. Remembers the last one made: the same again sends nothing. 0, or
 * FTP_ECONN when the session broke. */
int ftp_mkdirs(ftp_t *f, const char *dir);

/* Writing a file: begin (the data connection open and STOR accepted),
 * any number of writes, end (the server's 226). 0, or FTP_EFILE (the
 * server refused that file) / FTP_ECONN, with `err` (ftp_error). After a
 * failed write, end still closes the transfer. */
int ftp_put_begin(ftp_t *f, const char *path);
int ftp_put_write(ftp_t *f, const void *p, size_t len);
int ftp_put_end(ftp_t *f);

/* `path` removed. 0 or FTP_EFILE / FTP_ECONN. */
int ftp_delete(ftp_t *f, const char *path);

/* The last failure's words ("STOR x: 553 Could not create file"). */
const char *ftp_error(const ftp_t *f);

/* The reply code of a line ("230 Logged in" -> 230); -1 when it is not
 * one. A multi-line reply's first line ("230-Welcome") is its code too;
 * *more says whether lines follow (the '-'). */
int ftp_reply_code(const char *line, int *more);

/* The port of an EPSV reply ("229 Entering Extended Passive Mode
 * (|||6446|)"), or of a PASV one ("227 Entering Passive Mode
 * (10,0,0,5,25,46)"): its address is not used. -1 when there is none. */
int ftp_pasv_port(const char *reply, int epsv);

#endif /* FTP_H */
