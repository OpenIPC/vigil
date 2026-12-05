/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vg_w32.h — POSIX where Windows (MinGW-w64) differs, included before
 * anything else in every file of vigil's own on a Windows build
 * (-include): the code itself stays POSIX, without an #ifdef on the
 * system.
 *
 * Descriptors: a socket is a Winsock SOCKET wrapped in a C runtime
 * descriptor (_open_osfhandle), as gnulib does, so an int is a descriptor
 * whatever it refers to and close() works on both. The socket calls take
 * that int and set errno from Winsock's error; read() and write() on a
 * socket are recv() and send(); poll() takes sockets only (WSAPoll).
 *
 * Files: rename() replaces an existing file (MoveFileEx), as POSIX's does
 * and the C runtime's does not; offsets are 64-bit; pread() and pwrite()
 * at an offset; fsync() is _commit(). What has no counterpart is a no-op
 * that says it worked where POSIX would only change modes or owners
 * (fchmod, FD_CLOEXEC), and an error otherwise (a directory's descriptor).
 *
 * The calls are renamed by object-like macros, so that a structure's
 * member of the same name (ops->close(), d->poll()) is renamed alike in
 * its declaration and its uses: every file sees all of them from its
 * first line. */
#ifndef VG_W32_H
#define VG_W32_H

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00             /* Windows 10: WSAPoll, inet_pton, GetTickCount64 */
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L         /* localtime_r, gmtime_r, strtok_r */
#endif
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64            /* the recording pool's files are larger than 2 GiB */
#endif
#ifndef __USE_MINGW_ANSI_STDIO
#define __USE_MINGW_ANSI_STDIO 1        /* C99's printf (%zu, %lld) on msvcrt too */
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <direct.h>
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/* windows.h's names that are ordinary words in the code */
#undef ERROR
#undef DELETE
#undef IN
#undef OUT
#undef OPTIONAL
#undef interface
#undef small
#undef near
#undef far
#undef NEAR
#undef FAR

/* The code's format(printf) attributes are checked against Microsoft's
 * printf on this target, though its calls go to MinGW's C99 one
 * (__USE_MINGW_ANSI_STDIO): %zu would warn everywhere. The Linux builds
 * check the formats. */
#pragma GCC diagnostic ignored "-Wformat"
#pragma GCC diagnostic ignored "-Wformat-extra-args"

#ifndef O_CLOEXEC
#define O_CLOEXEC _O_NOINHERIT
#endif
#ifndef O_NONBLOCK
#define O_NONBLOCK 0x40000              /* fcntl(F_SETFL) on a socket only */
#endif
#ifndef O_DIRECTORY
#define O_DIRECTORY 0x80000             /* open() refuses it: no directory descriptors */
#endif
#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif
#ifndef O_ACCMODE
#define O_ACCMODE (O_RDONLY | O_WRONLY | O_RDWR)
#endif
#define F_GETFD    1
#define F_SETFD    2
#define F_GETFL    3
#define F_SETFL    4
#define FD_CLOEXEC 1

#ifndef S_IRWXG
#define S_IRWXG 0
#define S_IRWXO 0
#define S_IRGRP 0
#define S_IWGRP 0
#define S_IXGRP 0
#define S_IROTH 0
#define S_IWOTH 0
#define S_IXOTH 0
#endif
/* stat(): the C runtime's, with the mode's group and other bits cleared.
 * It makes them up from the owner's (0666 for any writable file), where
 * what others may do is an ACL's business: the code's checks for a file
 * others can read (the key, the configuration) would always fire. The
 * struct has _stat64's fields (64-bit size and times). */
#undef stat
#undef fstat
#undef lstat
struct vg_w32_stat {
    _dev_t         st_dev;
    _ino_t         st_ino;
    unsigned short st_mode;
    short          st_nlink, st_uid, st_gid;
    _dev_t         st_rdev;
    long long      st_size;
    long long      st_atime, st_mtime, st_ctime;
};
int vg_w32_stat(const char *path, struct vg_w32_stat *st);
int vg_w32_fstat(int fd, struct vg_w32_stat *st);
#define stat  vg_w32_stat
#define fstat vg_w32_fstat
#define lstat vg_w32_stat

#ifndef S_ISLNK
#define S_ISLNK(m) 0
#endif
#ifndef S_ISSOCK
#define S_ISSOCK(m) 0
#endif

/* sockets */
#ifndef AF_UNIX
#define AF_UNIX 1
#endif
#define SHUT_RD     SD_RECEIVE
#define SHUT_WR     SD_SEND
#define SHUT_RDWR   SD_BOTH
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0                  /* no SIGPIPE on Windows */
#endif
#ifndef MSG_DONTWAIT
#define MSG_DONTWAIT 0x4000000          /* the call made non-blocking for its duration */
#endif
typedef unsigned long nfds_t;
#define SOCK_NONBLOCK 0x0800            /* socket()'s type flags, as Linux's */
#define SOCK_CLOEXEC  0x80000

/* sendmsg() and recvmsg() as Linux's, IP_PKTINFO's data included: the
 * wrappers translate to Winsock's WSASendMsg and WSARecvMsg (the control
 * headers have the same layout on x86-64; in_pktinfo does not). */
struct iovec { void *iov_base; size_t iov_len; };
struct msghdr {
    void         *msg_name;
    socklen_t     msg_namelen;
    struct iovec *msg_iov;
    size_t        msg_iovlen;
    void         *msg_control;
    size_t        msg_controllen;
    int           msg_flags;
};
struct cmsghdr { size_t cmsg_len; int cmsg_level; int cmsg_type; };
#define VG_CMSG_ALIGN(n)   (((n) + sizeof(size_t) - 1) & ~(sizeof(size_t) - 1))
#undef CMSG_ALIGN
#undef CMSG_SPACE
#undef CMSG_LEN
#undef CMSG_DATA
#undef CMSG_FIRSTHDR
#undef CMSG_NXTHDR
#define CMSG_ALIGN(n)      VG_CMSG_ALIGN(n)
#define VG_CMSG_SPACE(n)   (VG_CMSG_ALIGN(sizeof(struct cmsghdr)) + VG_CMSG_ALIGN(n))
#define VG_CMSG_LEN(n)     (VG_CMSG_ALIGN(sizeof(struct cmsghdr)) + (n))
#define VG_CMSG_DATA(c)    ((unsigned char *)(c) + VG_CMSG_ALIGN(sizeof(struct cmsghdr)))
#define VG_CMSG_FIRSTHDR(m) ((m)->msg_controllen >= sizeof(struct cmsghdr) ? (struct cmsghdr *)(m)->msg_control : NULL)
#define CMSG_SPACE(n)      VG_CMSG_SPACE(n)
#define CMSG_LEN(n)        VG_CMSG_LEN(n)
#define CMSG_DATA(c)       VG_CMSG_DATA(c)
#define CMSG_FIRSTHDR(m)   VG_CMSG_FIRSTHDR(m)
#define CMSG_NXTHDR(m, c)  vg_w32_cmsg_nxthdr(m, c)
struct cmsghdr *vg_w32_cmsg_nxthdr(struct msghdr *m, struct cmsghdr *c);
/* Linux's layout and fields; ws2ipdef.h's struct of that name lacks ipi_spec_dst */
struct vg_w32_in_pktinfo { int ipi_ifindex; struct in_addr ipi_spec_dst, ipi_addr; };
#define in_pktinfo vg_w32_in_pktinfo

int     vg_w32_open(const char *path, int flags, ...);
FILE   *vg_w32_fopen(const char *path, const char *mode);
int     vg_w32_close(int fd);
ssize_t vg_w32_read(int fd, void *buf, size_t n);
ssize_t vg_w32_write(int fd, const void *buf, size_t n);
int     vg_w32_rename(const char *from, const char *to);
int     vg_w32_mkdir(const char *path, int mode);
int     vg_w32_fcntl(int fd, int cmd, ...);
int     vg_w32_fsync(int fd);
int     vg_w32_ftruncate(int fd, off_t len);
ssize_t vg_w32_pread(int fd, void *buf, size_t n, off_t off);
ssize_t vg_w32_pwrite(int fd, const void *buf, size_t n, off_t off);
int     vg_w32_link(const char *from, const char *to);
char   *vg_w32_realpath(const char *path, char *resolved);
void   *vg_w32_memmem(const void *h, size_t hn, const void *n, size_t nn);
char   *vg_w32_strcasestr(const char *h, const char *n);
int     vg_w32_mkstemp(char *tmpl);
int     vg_w32_posix_fallocate(int fd, off_t off, off_t len);
char   *vg_w32_strndup(const char *s, size_t n);
char   *vg_w32_mkdtemp(char *tmpl);
int     vg_w32_setenv(const char *name, const char *value, int overwrite);
int     vg_w32_unsetenv(const char *name);
int     vg_w32_symlink(const char *target, const char *path);
ssize_t vg_w32_readlink(const char *path, char *buf, size_t cap);
struct timeval;
int     vg_w32_utimes(const char *path, const struct timeval tv[2]);
/* a connected pair: loopback TCP (Windows has no socketpair) */
int     vg_w32_socketpair(int domain, int type, int proto, int sv[2]);

int     vg_w32_socket(int domain, int type, int proto);
int     vg_w32_bind(int fd, const struct sockaddr *a, socklen_t n);
int     vg_w32_listen(int fd, int backlog);
int     vg_w32_accept(int fd, struct sockaddr *a, socklen_t *n);
int     vg_w32_connect(int fd, const struct sockaddr *a, socklen_t n);
ssize_t vg_w32_send(int fd, const void *buf, size_t n, int flags);
ssize_t vg_w32_recv(int fd, void *buf, size_t n, int flags);
ssize_t vg_w32_sendto(int fd, const void *buf, size_t n, int flags, const struct sockaddr *a, socklen_t an);
ssize_t vg_w32_recvfrom(int fd, void *buf, size_t n, int flags, struct sockaddr *a, socklen_t *an);
int     vg_w32_setsockopt(int fd, int level, int name, const void *v, socklen_t n);
int     vg_w32_getsockopt(int fd, int level, int name, void *v, socklen_t *n);
int     vg_w32_getsockname(int fd, struct sockaddr *a, socklen_t *n);
int     vg_w32_getpeername(int fd, struct sockaddr *a, socklen_t *n);
int     vg_w32_shutdown(int fd, int how);
int     vg_w32_poll(struct pollfd *fds, nfds_t n, int timeout_ms);
ssize_t vg_w32_sendmsg(int fd, const struct msghdr *m, int flags);
ssize_t vg_w32_recvmsg(int fd, struct msghdr *m, int flags);
char   *vg_w32_if_indextoname(unsigned index, char *name);

#define open        vg_w32_open
#define fopen       vg_w32_fopen
#define close       vg_w32_close
#define read        vg_w32_read
#define write       vg_w32_write
#define rename      vg_w32_rename
#define mkdir       vg_w32_mkdir
#define fcntl       vg_w32_fcntl
#define fsync       vg_w32_fsync
#define fdatasync   vg_w32_fsync
#undef ftruncate
#define ftruncate   vg_w32_ftruncate
#define pread       vg_w32_pread
#define pwrite      vg_w32_pwrite
#define link        vg_w32_link
#define realpath    vg_w32_realpath
#define memmem      vg_w32_memmem
#define strcasestr  vg_w32_strcasestr
#define mkstemp     vg_w32_mkstemp
#define posix_fallocate vg_w32_posix_fallocate
#define strndup     vg_w32_strndup
#define timegm      _mkgmtime
#define mkdtemp     vg_w32_mkdtemp
#define setenv      vg_w32_setenv
#define unsetenv    vg_w32_unsetenv
#define symlink     vg_w32_symlink
#define readlink    vg_w32_readlink
#define utimes      vg_w32_utimes
#define socketpair  vg_w32_socketpair
#define tell        vg_w32_code_tell    /* io.h's tell() would clash with the code's own */

#define socket      vg_w32_socket
#define bind        vg_w32_bind
#define listen      vg_w32_listen
#define accept      vg_w32_accept
#define connect     vg_w32_connect
#define send        vg_w32_send
#define recv        vg_w32_recv
#define sendto      vg_w32_sendto
#define recvfrom    vg_w32_recvfrom
#define setsockopt  vg_w32_setsockopt
#define getsockopt  vg_w32_getsockopt
#define getsockname vg_w32_getsockname
#define getpeername vg_w32_getpeername
#define shutdown    vg_w32_shutdown
#define poll        vg_w32_poll
#define sendmsg     vg_w32_sendmsg
#define recvmsg     vg_w32_recvmsg
#define if_indextoname vg_w32_if_indextoname

/* advice only */
#define POSIX_FADV_NORMAL     0
#define POSIX_FADV_SEQUENTIAL 2
#define POSIX_FADV_WILLNEED   3
#define POSIX_FADV_DONTNEED   4
static inline int vg_w32_posix_fadvise(int fd, off_t off, off_t len, int adv)
{
    (void)fd; (void)off; (void)len; (void)adv;
    return 0;
}
#define posix_fadvise vg_w32_posix_fadvise
/* modes and owners: Windows has ACLs; these say they did what they could */
static inline int vg_w32_fchmod(int fd, int mode) { (void)fd; (void)mode; return 0; }
static inline int vg_w32_chown(const char *p, int u, int g) { (void)p; (void)u; (void)g; return 0; }
static inline int vg_w32_fchown(int fd, int u, int g) { (void)fd; (void)u; (void)g; return 0; }
#define fchmod vg_w32_fchmod
#define chown  vg_w32_chown
#define fchown vg_w32_fchown
/* one user: every file is its own, as root's are on the boards */
#define geteuid()       0
#define getuid()        0

#endif /* VG_W32_H */
