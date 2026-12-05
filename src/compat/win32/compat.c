/* SPDX-License-Identifier: GPL-3.0-or-later */
/* compat.c — vg_w32.h's POSIX calls on Windows. */

/* the real calls under the names vg_w32.h takes over */
#undef open
#undef fopen
#undef close
#undef read
#undef write
#undef rename
#undef mkdir
#undef fcntl
#undef fsync
#undef fdatasync
#undef ftruncate
#undef pread
#undef pwrite
#undef link
#undef realpath
#undef memmem
#undef strcasestr
#undef mkstemp
#undef socket
#undef bind
#undef listen
#undef accept
#undef connect
#undef send
#undef recv
#undef sendto
#undef recvfrom
#undef setsockopt
#undef getsockopt
#undef getsockname
#undef getpeername
#undef shutdown
#undef poll
#undef sendmsg
#undef recvmsg
#undef if_indextoname
#undef in_pktinfo
#undef posix_fallocate
#undef strndup
#undef mkdtemp
#undef setenv
#undef unsetenv
#undef symlink
#undef readlink
#undef utimes
#undef socketpair
#undef stat
#undef fstat
#undef lstat

#include <windows.h>
#include <bcrypt.h>
#include <iphlpapi.h>
#include <mswsock.h>
#include <ctype.h>
#include <limits.h>
#include <stdarg.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/utime.h>

#include "sys/statvfs.h"
#include "sys/syscall.h"
#include "sys/resource.h"
#include "ifaddrs.h"
#include "net/if.h"

/* ---- start-up ---------------------------------------------------------------- */

__attribute__((constructor)) static void vg_w32_start(void)
{
    WSADATA wd;
    WSAStartup(MAKEWORD(2, 2), &wd);
    /* Every file binary, fopen() included: the C runtime would otherwise
     * turn "\n" into "\r\n" in what vigil writes. */
    _fmode = _O_BINARY;
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
}

/* ---- errors ------------------------------------------------------------------- */

static int errno_of_wsa(int e)
{
    switch (e) {
    case WSAEWOULDBLOCK:    return EAGAIN;
    case WSAEINPROGRESS:    return EINPROGRESS;
    case WSAEALREADY:       return EALREADY;
    case WSAENOTSOCK:       return ENOTSOCK;
    case WSAEDESTADDRREQ:   return EDESTADDRREQ;
    case WSAEMSGSIZE:       return EMSGSIZE;
    case WSAEPROTOTYPE:     return EPROTOTYPE;
    case WSAENOPROTOOPT:    return ENOPROTOOPT;
    case WSAEPROTONOSUPPORT: return EPROTONOSUPPORT;
    case WSAEOPNOTSUPP:     return EOPNOTSUPP;
    case WSAEAFNOSUPPORT:   return EAFNOSUPPORT;
    case WSAEADDRINUSE:     return EADDRINUSE;
    case WSAEADDRNOTAVAIL:  return EADDRNOTAVAIL;
    case WSAENETDOWN:       return ENETDOWN;
    case WSAENETUNREACH:    return ENETUNREACH;
    case WSAENETRESET:      return ENETRESET;
    case WSAECONNABORTED:   return ECONNABORTED;
    case WSAECONNRESET:     return ECONNRESET;
    case WSAENOBUFS:        return ENOBUFS;
    case WSAEISCONN:        return EISCONN;
    case WSAENOTCONN:       return ENOTCONN;
    case WSAETIMEDOUT:      return ETIMEDOUT;
    case WSAECONNREFUSED:   return ECONNREFUSED;
    case WSAELOOP:          return ELOOP;
    case WSAENAMETOOLONG:   return ENAMETOOLONG;
    case WSAEHOSTUNREACH:   return EHOSTUNREACH;
    case WSAEHOSTDOWN:      return EHOSTUNREACH;
    case WSAEINTR:          return EINTR;
    case WSAEBADF:          return EBADF;
    case WSAEACCES:         return EACCES;
    case WSAEFAULT:         return EFAULT;
    case WSAEINVAL:         return EINVAL;
    case WSAEMFILE:         return EMFILE;
    case WSAESHUTDOWN:      return EPIPE;
    default:                return EIO;
    }
}

static int wsa_fail(void)
{
    errno = errno_of_wsa(WSAGetLastError());
    return -1;
}

static int errno_of_win(DWORD e)
{
    switch (e) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_INVALID_DRIVE:
    case ERROR_BAD_NETPATH:     return ENOENT;
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:  return EACCES;
    case ERROR_ALREADY_EXISTS:
    case ERROR_FILE_EXISTS:     return EEXIST;
    case ERROR_NOT_SAME_DEVICE: return EXDEV;
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL: return ENOSPC;
    case ERROR_DIR_NOT_EMPTY:   return ENOTEMPTY;
    case ERROR_INVALID_HANDLE:  return EBADF;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY:     return ENOMEM;
    case ERROR_FILENAME_EXCED_RANGE: return ENAMETOOLONG;
    case ERROR_WRITE_PROTECT:   return EROFS;
    default:                    return EIO;
    }
}

static int win_fail(void)
{
    errno = errno_of_win(GetLastError());
    return -1;
}

/* ---- descriptors: files and sockets ------------------------------------------- */

/* A socket's descriptor is a slot of this table, numbered from SK_BASE
 * (files keep the C runtime's below it; vigil opens far fewer), all of it
 * under the descriptor limit getrlimit() says, for code that looks for its
 * sockets by number (vg_qos.c). Wrapping the SOCKET in
 * a runtime descriptor instead (_open_osfhandle, gnulib's way) makes
 * _close() call CloseHandle() on a handle closesocket() already freed,
 * which by then may be another thread's (a WSAPoll in progress hung for
 * good so). Slots are taken in turn, so a number closed is not soon given
 * to another socket; `gen` tells a blocked call when it was.
 *
 * Per socket, what Winsock cannot be asked or does not do as POSIX says:
 * non-blocking or not; SO_RCVTIMEO and SO_SNDTIMEO in milliseconds, waited
 * for here with WSAPoll (Winsock's own leave the socket in no defined
 * state when they expire, and do not expire at all on some systems); shut
 * for reading (shutdown, close), which wakes a thread blocked in accept()
 * or recv() on Linux and not on Winsock: those calls wait in slices of
 * SHUT_POLL_MS to see it. */
#define SK_BASE      4096
#define SK_MAX       4096
#define SHUT_POLL_MS 250

typedef struct {
    atomic_uintptr_t s;                 /* 0: free */
    atomic_uint      gen;
    atomic_uchar     nonblock, shut;
    atomic_int       rcv_ms, snd_ms;
} sk_t;

static sk_t            g_sk[SK_MAX];
static unsigned        g_sk_next;
static pthread_mutex_t g_sk_lock = PTHREAD_MUTEX_INITIALIZER;

static sk_t *sk_of(int fd)
{
    if (fd < SK_BASE || fd >= SK_BASE + SK_MAX) return NULL;
    sk_t *k = &g_sk[fd - SK_BASE];
    return atomic_load(&k->s) ? k : NULL;
}

static SOCKET sock_of(int fd)
{
    sk_t *k = sk_of(fd);
    return k ? (SOCKET)atomic_load(&k->s) : INVALID_SOCKET;
}

/* Socket calls on a descriptor: EBADF/ENOTSOCK as POSIX says. */
#define SOCK_OR_FAIL(s, fd)                                                     \
    SOCKET s = sock_of(fd);                                                     \
    if (s == INVALID_SOCKET) {                                                  \
        errno = fd >= SK_BASE || _get_osfhandle(fd) == -1 ? EBADF : ENOTSOCK;   \
        return -1;                                                              \
    }

static int wrap_socket(SOCKET s)
{
    pthread_mutex_lock(&g_sk_lock);
    for (unsigned i = 0; i < SK_MAX; ++i) {
        unsigned slot = (g_sk_next + i) % SK_MAX;
        sk_t *k = &g_sk[slot];
        if (atomic_load(&k->s)) continue;
        atomic_store(&k->nonblock, 0);
        atomic_store(&k->shut, 0);
        atomic_store(&k->rcv_ms, 0);
        atomic_store(&k->snd_ms, 0);
        atomic_fetch_add(&k->gen, 1);
        atomic_store(&k->s, (uintptr_t)s);
        g_sk_next = slot + 1;
        pthread_mutex_unlock(&g_sk_lock);
        return SK_BASE + (int)slot;
    }
    pthread_mutex_unlock(&g_sk_lock);
    closesocket(s);
    errno = EMFILE;
    return -1;
}

static int set_nonblock(SOCKET s, int fd, int on)
{
    u_long v = on ? 1 : 0;
    if (ioctlsocket(s, FIONBIO, &v) != 0) return wsa_fail();
    sk_t *k = fd >= 0 ? sk_of(fd) : NULL;
    if (k) atomic_store(&k->nonblock, (unsigned char)on);
    return 0;
}

static int is_nonblock(int fd)
{
    sk_t *k = sk_of(fd);
    return k && atomic_load(&k->nonblock);
}

static unsigned gen_of(int fd)
{
    sk_t *k = sk_of(fd);
    return k ? atomic_load(&k->gen) : 0;
}

/* Shut, or closed: the descriptor no longer the socket `s` of generation
 * `gen`. */
static int is_shut(int fd, SOCKET s, unsigned gen)
{
    sk_t *k = sk_of(fd);
    return !k || atomic_load(&k->shut) || atomic_load(&k->gen) != gen || (SOCKET)atomic_load(&k->s) != s;
}

static int rcv_ms(int fd)
{
    sk_t *k = sk_of(fd);
    return k ? atomic_load(&k->rcv_ms) : 0;
}

static int snd_ms(int fd)
{
    sk_t *k = sk_of(fd);
    return k ? atomic_load(&k->snd_ms) : 0;
}

/* Wait until `s` can be read (or written) for up to `ms`: 1 ready, 0 the
 * time is up (errno EAGAIN, as a POSIX timeout says), -1 an error. */
static int wait_for(SOCKET s, int wr, int ms)
{
    WSAPOLLFD p = { .fd = s, .events = wr ? POLLWRNORM : POLLRDNORM };
    int rc = WSAPoll(&p, 1, ms);
    if (rc == SOCKET_ERROR) return wsa_fail();
    if (rc == 0) {
        errno = EAGAIN;
        return 0;
    }
    return 1;
}

/* Files open with every sharing mode, FILE_SHARE_DELETE included: as on
 * POSIX, a file another handle has open can be replaced by rename() or
 * deleted (the C runtime's _open() shares neither, and a reader then
 * makes the configuration's atomic save fail). */
int vg_w32_open(const char *path, int flags, ...)
{
    int mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
    }
    /* No descriptor for a directory: syncing one has nothing to offer here
     * (rename writes through), which the callers take EINVAL to mean. */
    if (flags & O_DIRECTORY) {
        errno = EINVAL;
        return -1;
    }
    DWORD access = (flags & O_ACCMODE) == O_RDONLY ? GENERIC_READ
                 : (flags & O_ACCMODE) == O_WRONLY ? GENERIC_WRITE : GENERIC_READ | GENERIC_WRITE;
    DWORD disp = (flags & O_CREAT) && (flags & O_EXCL) ? CREATE_NEW
               : (flags & O_CREAT) && (flags & O_TRUNC) ? CREATE_ALWAYS
               : (flags & O_CREAT) ? OPEN_ALWAYS
               : (flags & O_TRUNC) ? TRUNCATE_EXISTING : OPEN_EXISTING;
    DWORD attr = (flags & O_CREAT) && mode && !(mode & 0200) ? FILE_ATTRIBUTE_READONLY : FILE_ATTRIBUTE_NORMAL;
    HANDLE h = CreateFileA(path, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, disp, attr,
                           NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        /* a directory: the C runtime's EACCES; POSIX's EISDIR for writing */
        if (e == ERROR_ACCESS_DENIED) {
            DWORD a = GetFileAttributesA(path);
            if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) {
                errno = (flags & O_ACCMODE) == O_RDONLY ? EACCES : EISDIR;
                return -1;
            }
        }
        errno = errno_of_win(e);
        return -1;
    }
    int cflags = _O_BINARY | (flags & O_APPEND ? _O_APPEND : 0) |
                 ((flags & O_ACCMODE) == O_RDONLY ? _O_RDONLY : (flags & O_ACCMODE) == O_WRONLY ? _O_WRONLY : _O_RDWR);
    int fd = _open_osfhandle((intptr_t)h, cflags);
    if (fd < 0) {
        CloseHandle(h);
        errno = EMFILE;
        return -1;
    }
    if (fd >= SK_BASE) {                /* the sockets' numbers */
        _close(fd);
        errno = EMFILE;
        return -1;
    }
    return fd;
}

FILE *vg_w32_fopen(const char *path, const char *mode)
{
    int plus = strchr(mode, '+') != NULL, flags;
    switch (mode[0]) {
    case 'r': flags = plus ? O_RDWR : O_RDONLY; break;
    case 'w': flags = (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_TRUNC; break;
    case 'a': flags = (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_APPEND; break;
    default: errno = EINVAL; return NULL;
    }
    if (strchr(mode, 'x')) flags |= O_EXCL;
    int fd = vg_w32_open(path, flags, 0666);
    if (fd < 0) return NULL;
    char m[4] = { mode[0], 'b', plus ? '+' : 0, 0 };
    FILE *f = _fdopen(fd, m);
    if (!f) _close(fd);
    return f;
}

int vg_w32_close(int fd)
{
    sk_t *k = sk_of(fd);
    if (k) {
        atomic_store(&k->shut, 1);
        SOCKET s = (SOCKET)atomic_exchange(&k->s, 0);
        if (!s) {
            errno = EBADF;
            return -1;
        }
        return closesocket(s) == 0 ? 0 : wsa_fail();
    }
    if (fd >= SK_BASE) {
        errno = EBADF;
        return -1;
    }
    return _close(fd);
}

ssize_t vg_w32_read(int fd, void *buf, size_t n)
{
    if (sock_of(fd) != INVALID_SOCKET) return vg_w32_recv(fd, buf, n, 0);
    return _read(fd, buf, n > INT_MAX ? INT_MAX : (unsigned)n);
}

ssize_t vg_w32_write(int fd, const void *buf, size_t n)
{
    if (sock_of(fd) != INVALID_SOCKET) return vg_w32_send(fd, buf, n, 0);
    return _write(fd, buf, n > INT_MAX ? INT_MAX : (unsigned)n);
}

static void from_stat64(struct vg_w32_stat *o, const struct _stat64 *i)
{
    _Static_assert(sizeof(struct vg_w32_stat) == sizeof(struct _stat64), "_stat64's layout");
    o->st_dev = i->st_dev;
    o->st_ino = i->st_ino;
    o->st_mode = (unsigned short)(i->st_mode & ~077);
    o->st_nlink = i->st_nlink;
    o->st_uid = i->st_uid;
    o->st_gid = i->st_gid;
    o->st_rdev = i->st_rdev;
    o->st_size = i->st_size;
    o->st_atime = i->st_atime;
    o->st_mtime = i->st_mtime;
    o->st_ctime = i->st_ctime;
}

int vg_w32_stat(const char *path, struct vg_w32_stat *st)
{
    struct _stat64 i;
    if (_stat64(path, &i) < 0) return -1;
    from_stat64(st, &i);
    return 0;
}

int vg_w32_fstat(int fd, struct vg_w32_stat *st)
{
    struct _stat64 i;
    if (_fstat64(fd, &i) < 0) return -1;
    from_stat64(st, &i);
    return 0;
}

int vg_w32_rename(const char *from, const char *to)
{
    /* A virus scanner or indexer may hold either file for a moment. */
    for (int tries = 0;; ++tries) {
        if (MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return 0;
        DWORD e = GetLastError();
        if (tries == 20 || (e != ERROR_ACCESS_DENIED && e != ERROR_SHARING_VIOLATION)) {
            errno = errno_of_win(e);
            return -1;
        }
        Sleep(10);
    }
}

int vg_w32_mkdir(const char *path, int mode)
{
    (void)mode;
    return _mkdir(path);
}

int vg_w32_fcntl(int fd, int cmd, ...)
{
    va_list ap;
    va_start(ap, cmd);
    long arg = cmd == F_SETFD || cmd == F_SETFL ? va_arg(ap, long) : 0;
    va_end(ap);
    SOCKET sk = sock_of(fd);
    intptr_t h = sk != INVALID_SOCKET ? (intptr_t)sk : fd < SK_BASE ? _get_osfhandle(fd) : -1;
    if (h == -1) {
        errno = EBADF;
        return -1;
    }
    switch (cmd) {
    case F_GETFD: {
        DWORD f = 0;
        GetHandleInformation((HANDLE)h, &f);
        return f & HANDLE_FLAG_INHERIT ? 0 : FD_CLOEXEC;
    }
    case F_SETFD:
        SetHandleInformation((HANDLE)h, HANDLE_FLAG_INHERIT, arg & FD_CLOEXEC ? 0 : HANDLE_FLAG_INHERIT);
        return 0;
    case F_GETFL:
        return O_RDWR | (is_nonblock(fd) ? O_NONBLOCK : 0);
    case F_SETFL:
        if (sk == INVALID_SOCKET) return 0; /* a file: nothing that changes here */
        return set_nonblock(sk, fd, (arg & O_NONBLOCK) != 0);
    default:
        errno = EINVAL;
        return -1;
    }
}

int vg_w32_fsync(int fd)
{
    if (fd >= SK_BASE) {
        errno = EINVAL;
        return -1;
    }
    return _commit(fd);
}

int vg_w32_ftruncate(int fd, off_t len)
{
    errno_t e = _chsize_s(fd, (long long)len);
    if (e) {
        errno = e;
        return -1;
    }
    return 0;
}

static ssize_t at_offset(int fd, void *buf, size_t n, off_t off, int wr)
{
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (h == INVALID_HANDLE_VALUE) {
        errno = EBADF;
        return -1;
    }
    if (off < 0) {
        errno = EINVAL;
        return -1;
    }
    OVERLAPPED o = { 0 };
    o.Offset = (DWORD)((uint64_t)off & 0xffffffffu);
    o.OffsetHigh = (DWORD)((uint64_t)off >> 32);
    DWORD done = 0, want = n > 0x7fffffff ? 0x7fffffff : (DWORD)n;
    BOOL ok = wr ? WriteFile(h, buf, want, &done, &o) : ReadFile(h, buf, want, &done, &o);
    if (!ok) {
        if (!wr && GetLastError() == ERROR_HANDLE_EOF) return 0;
        return win_fail();
    }
    return (ssize_t)done;
}

ssize_t vg_w32_pread(int fd, void *buf, size_t n, off_t off) { return at_offset(fd, buf, n, off, 0); }
ssize_t vg_w32_pwrite(int fd, const void *buf, size_t n, off_t off) { return at_offset(fd, (void *)buf, n, off, 1); }

int vg_w32_link(const char *from, const char *to)
{
    if (CreateHardLinkA(to, from, NULL)) return 0;
    return win_fail();
}

char *vg_w32_realpath(const char *path, char *resolved)
{
    char full[MAX_PATH];
    if (!_fullpath(full, path, sizeof full)) {
        errno = ENAMETOOLONG;
        return NULL;
    }
    if (GetFileAttributesA(full) == INVALID_FILE_ATTRIBUTES) {
        win_fail();
        return NULL;
    }
    for (char *p = full; *p; ++p)
        if (*p == '\\') *p = '/';
    if (!resolved) return _strdup(full);
    snprintf(resolved, PATH_MAX, "%s", full);
    return resolved;
}

void *vg_w32_memmem(const void *h, size_t hn, const void *n, size_t nn)
{
    if (!nn) return (void *)h;
    if (hn < nn) return NULL;
    const unsigned char *p = h, *e = p + hn - nn;
    for (; p <= e; ++p)
        if (*p == *(const unsigned char *)n && !memcmp(p, n, nn)) return (void *)p;
    return NULL;
}

char *vg_w32_strcasestr(const char *h, const char *n)
{
    size_t nn = strlen(n);
    for (; *h; ++h)
        if (!_strnicmp(h, n, nn)) return (char *)h;
    return nn ? NULL : (char *)h;
}

int vg_w32_mkstemp(char *tmpl)
{
    size_t len = strlen(tmpl);
    if (len < 6 || strcmp(tmpl + len - 6, "XXXXXX")) {
        errno = EINVAL;
        return -1;
    }
    static const char k[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    for (int tries = 0; tries < 100; ++tries) {
        unsigned char r[6];
        BCryptGenRandom(NULL, r, sizeof r, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        for (int i = 0; i < 6; ++i) tmpl[len - 6 + i] = k[r[i] % (sizeof k - 1)];
        int fd = vg_w32_open(tmpl, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd >= 0 || errno != EEXIST) return fd;
    }
    errno = EEXIST;
    return -1;
}

int vg_w32_posix_fallocate(int fd, off_t off, off_t len)
{
    /* NTFS allocates what SetEndOfFile extends to (not sparse) */
    struct _stati64 st;
    if (_fstati64(fd, &st) < 0) return errno;
    long long want = (long long)off + (long long)len;
    if (st.st_size >= want) return 0;
    errno_t e = _chsize_s(fd, want);
    return e ? e : 0;
}

char *vg_w32_strndup(const char *s, size_t n)
{
    size_t len = strnlen(s, n);
    char *d = malloc(len + 1);
    if (!d) return NULL;
    memcpy(d, s, len);
    d[len] = 0;
    return d;
}

char *vg_w32_mkdtemp(char *tmpl)
{
    size_t len = strlen(tmpl);
    if (len < 6 || strcmp(tmpl + len - 6, "XXXXXX")) {
        errno = EINVAL;
        return NULL;
    }
    static const char k[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    for (int tries = 0; tries < 100; ++tries) {
        unsigned char r[6];
        BCryptGenRandom(NULL, r, sizeof r, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        for (int i = 0; i < 6; ++i) tmpl[len - 6 + i] = k[r[i] % (sizeof k - 1)];
        if (_mkdir(tmpl) == 0) return tmpl;
        if (errno != EEXIST) return NULL;
    }
    return NULL;
}

int vg_w32_setenv(const char *name, const char *value, int overwrite)
{
    if (!overwrite && getenv(name)) return 0;
    errno_t e = _putenv_s(name, value);
    if (e) {
        errno = e;
        return -1;
    }
    return 0;
}

int vg_w32_unsetenv(const char *name) { return _putenv_s(name, "") ? -1 : 0; }

int vg_w32_symlink(const char *target, const char *path)
{
    DWORD f = GetFileAttributesA(target);
    DWORD flags = SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE;
    if (f != INVALID_FILE_ATTRIBUTES && (f & FILE_ATTRIBUTE_DIRECTORY)) flags |= SYMBOLIC_LINK_FLAG_DIRECTORY;
    if (CreateSymbolicLinkA(path, target, flags)) return 0;
    return win_fail();
}

ssize_t vg_w32_readlink(const char *path, char *buf, size_t cap)
{
    HANDLE h = CreateFileA(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) return win_fail();
    char full[MAX_PATH];
    DWORD n = GetFinalPathNameByHandleA(h, full, sizeof full, FILE_NAME_NORMALIZED);
    CloseHandle(h);
    DWORD a = GetFileAttributesA(path);
    if (!n || n >= sizeof full || a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_REPARSE_POINT)) {
        errno = EINVAL;                 /* not a link */
        return -1;
    }
    const char *p = !strncmp(full, "\\\\?\\", 4) ? full + 4 : full;
    size_t len = strlen(p);
    if (len > cap) len = cap;
    memcpy(buf, p, len);
    return (ssize_t)len;
}

int vg_w32_utimes(const char *path, const struct timeval tv[2])
{
    struct _utimbuf u;
    if (tv) {
        u.actime = tv[0].tv_sec;
        u.modtime = tv[1].tv_sec;
    } else {
        u.actime = u.modtime = time(NULL);
    }
    return _utime(path, &u);
}

/* ---- sockets ------------------------------------------------------------------- */

int vg_w32_socket(int domain, int type, int proto)
{
    int nb = type & SOCK_NONBLOCK;
    type &= ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
    SOCKET s = WSASocketW(domain, type, proto, NULL, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (s == INVALID_SOCKET) return wsa_fail();
    int fd = wrap_socket(s);
    if (fd >= 0 && nb && set_nonblock(s, fd, 1) < 0) {
        vg_w32_close(fd);
        return -1;
    }
    return fd;
}

int vg_w32_socketpair(int domain, int type, int proto, int sv[2])
{
    (void)domain;
    (void)proto;
    int l = vg_w32_socket(AF_INET, SOCK_STREAM, 0);
    if (l < 0) return -1;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t al = sizeof a;
    int c = -1, s = -1;
    if (vg_w32_bind(l, (struct sockaddr *)&a, sizeof a) < 0 || vg_w32_listen(l, 1) < 0 ||
        vg_w32_getsockname(l, (struct sockaddr *)&a, &al) < 0)
        goto fail;
    c = vg_w32_socket(AF_INET, SOCK_STREAM | (type & SOCK_NONBLOCK), 0);
    if (c < 0 || vg_w32_connect(c, (struct sockaddr *)&a, sizeof a) < 0) {
        if (c < 0 || errno != EINPROGRESS) goto fail;
    }
    s = vg_w32_accept(l, NULL, NULL);
    if (s < 0) goto fail;
    if (type & SOCK_NONBLOCK) vg_w32_fcntl(s, F_SETFL, O_NONBLOCK);
    vg_w32_close(l);
    int one = 1;
    vg_w32_setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    vg_w32_setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    sv[0] = c;
    sv[1] = s;
    return 0;
fail:
    if (c >= 0) vg_w32_close(c);
    if (s >= 0) vg_w32_close(s);
    vg_w32_close(l);
    return -1;
}

int vg_w32_bind(int fd, const struct sockaddr *a, socklen_t n)
{
    SOCK_OR_FAIL(s, fd);
    if (bind(s, a, n) == 0) return 0;
    /* a port another socket holds exclusively (SO_EXCLUSIVEADDRUSE, below):
     * in use, not a permission (which a port's number needs on Linux) */
    int e = WSAGetLastError();
    errno = e == WSAEACCES ? EADDRINUSE : errno_of_wsa(e);
    return -1;
}

int vg_w32_listen(int fd, int backlog)
{
    SOCK_OR_FAIL(s, fd);
    return listen(s, backlog) == 0 ? 0 : wsa_fail();
}

int vg_w32_accept(int fd, struct sockaddr *a, socklen_t *n)
{
    SOCK_OR_FAIL(s, fd);
    unsigned gen = gen_of(fd);
    if (!is_nonblock(fd))
        for (;;) {
            if (is_shut(fd, s, gen)) {
                errno = EINVAL;         /* Linux's, after shutdown() of a listener */
                return -1;
            }
            int w = wait_for(s, 0, SHUT_POLL_MS);
            if (w < 0) return -1;
            if (w > 0) break;
        }
    SOCKET c = accept(s, a, n);
    if (c == INVALID_SOCKET) return wsa_fail();
    SetHandleInformation((HANDLE)c, HANDLE_FLAG_INHERIT, 0);
    return wrap_socket(c);
}

int vg_w32_connect(int fd, const struct sockaddr *a, socklen_t n)
{
    SOCK_OR_FAIL(s, fd);
    if (connect(s, a, n) == 0) return 0;
    int e = WSAGetLastError();
    /* a non-blocking connect under way: POSIX's EINPROGRESS */
    errno = e == WSAEWOULDBLOCK ? EINPROGRESS : errno_of_wsa(e);
    return -1;
}

/* MSG_DONTWAIT: the socket non-blocking for the call, unless it is. */
#define DONTWAIT_BEGIN(s, fd, flags)                                        \
    int tmp_nb = ((flags) & MSG_DONTWAIT) && !is_nonblock(fd);              \
    (flags) &= ~MSG_DONTWAIT;                                               \
    if (tmp_nb && set_nonblock(s, -1, 1) < 0) return -1;
#define DONTWAIT_END(s)                                                     \
    if (tmp_nb) {                                                           \
        int keep = WSAGetLastError();                                       \
        set_nonblock(s, -1, 0);                                             \
        WSASetLastError(keep);                                              \
    }

ssize_t vg_w32_send(int fd, const void *buf, size_t n, int flags)
{
    SOCK_OR_FAIL(s, fd);
    int ms = (flags & MSG_DONTWAIT) || is_nonblock(fd) ? 0 : snd_ms(fd);
    if (ms > 0) {
        /* POSIX's send timeout: what fits is sent, the count of it
         * returned when the time is up; EAGAIN if nothing fitted */
        flags &= ~MSG_DONTWAIT;
        ULONGLONG end = GetTickCount64() + (ULONGLONG)ms;
        size_t done = 0;
        if (set_nonblock(s, -1, 1) < 0) return -1;
        for (;;) {
            size_t left = n - done;
            int r = send(s, (const char *)buf + done, left > INT_MAX ? INT_MAX : (int)left, flags);
            if (r > 0) {
                done += (size_t)r;
                if (done == n) break;
                continue;
            }
            int e = WSAGetLastError();
            if (e != WSAEWOULDBLOCK) {
                set_nonblock(s, -1, 0);
                if (done) break;
                errno = errno_of_wsa(e);
                return -1;
            }
            ULONGLONG now = GetTickCount64();
            int w = now >= end ? 0 : wait_for(s, 1, (int)(end - now));
            if (w <= 0) {
                int keep = errno;
                set_nonblock(s, -1, 0);
                if (done) break;
                errno = w == 0 ? EAGAIN : keep;
                return -1;
            }
        }
        set_nonblock(s, -1, 0);
        return (ssize_t)done;
    }
    DONTWAIT_BEGIN(s, fd, flags);
    int r = send(s, buf, n > INT_MAX ? INT_MAX : (int)n, flags);
    DONTWAIT_END(s);
    return r == SOCKET_ERROR ? wsa_fail() : r;
}

ssize_t vg_w32_recv(int fd, void *buf, size_t n, int flags)
{
    SOCK_OR_FAIL(s, fd);
    int blocking = !(flags & MSG_DONTWAIT) && !is_nonblock(fd);
    int ms = blocking ? rcv_ms(fd) : 0;
    unsigned gen = gen_of(fd);
    ULONGLONG end = GetTickCount64() + (ULONGLONG)ms;
    while (blocking) {
        if (is_shut(fd, s, gen)) return 0;      /* Linux: the end of the stream after shutdown() */
        ULONGLONG now = GetTickCount64();
        int slice = SHUT_POLL_MS;
        if (ms > 0) {
            if (now >= end) {
                errno = EAGAIN;
                return -1;
            }
            if (end - now < (ULONGLONG)slice) slice = (int)(end - now);
        }
        int w = wait_for(s, 0, slice);
        if (w < 0) return -1;
        if (w > 0) break;
    }
    DONTWAIT_BEGIN(s, fd, flags);
    int r = recv(s, buf, n > INT_MAX ? INT_MAX : (int)n, flags);
    DONTWAIT_END(s);
    return r == SOCKET_ERROR ? wsa_fail() : r;
}

ssize_t vg_w32_sendto(int fd, const void *buf, size_t n, int flags, const struct sockaddr *a, socklen_t an)
{
    SOCK_OR_FAIL(s, fd);
    DONTWAIT_BEGIN(s, fd, flags);
    int r = sendto(s, buf, n > INT_MAX ? INT_MAX : (int)n, flags, a, an);
    DONTWAIT_END(s);
    return r == SOCKET_ERROR ? wsa_fail() : r;
}

ssize_t vg_w32_recvfrom(int fd, void *buf, size_t n, int flags, struct sockaddr *a, socklen_t *an)
{
    SOCK_OR_FAIL(s, fd);
    int ms = (flags & MSG_DONTWAIT) || is_nonblock(fd) ? 0 : rcv_ms(fd);
    if (ms > 0 && wait_for(s, 0, ms) <= 0) return -1;
    DONTWAIT_BEGIN(s, fd, flags);
    int r = recvfrom(s, buf, n > INT_MAX ? INT_MAX : (int)n, flags, a, an);
    DONTWAIT_END(s);
    /* a datagram larger than the buffer: POSIX truncates and returns it */
    if (r == SOCKET_ERROR && WSAGetLastError() == WSAEMSGSIZE) return (ssize_t)n;
    return r == SOCKET_ERROR ? wsa_fail() : r;
}

int vg_w32_setsockopt(int fd, int level, int name, const void *v, socklen_t n)
{
    SOCK_OR_FAIL(s, fd);
    /* a timeout: kept here (sk_t), not given to Winsock */
    if (level == SOL_SOCKET && (name == SO_RCVTIMEO || name == SO_SNDTIMEO)) {
        sk_t *k = sk_of(fd);
        if (n != sizeof(struct timeval) || !k) {
            errno = EINVAL;
            return -1;
        }
        const struct timeval *tv = v;
        long long ms = (long long)tv->tv_sec * 1000 + tv->tv_usec / 1000;
        if (!ms && tv->tv_usec) ms = 1;
        atomic_store(name == SO_RCVTIMEO ? &k->rcv_ms : &k->snd_ms, ms > INT_MAX ? INT_MAX : (int)ms);
        return 0;
    }
    /* SO_REUSEADDR lets another socket take a TCP port in use on Windows;
     * what it means on Linux (a listener rebinds past TIME_WAIT, and no one
     * shares it) is SO_EXCLUSIVEADDRUSE. Datagram sockets share a port with
     * it on both, as discovery wants. */
    if (level == SOL_SOCKET && name == SO_REUSEADDR) {
        int type = 0, tl = sizeof type;
        getsockopt(s, SOL_SOCKET, SO_TYPE, (char *)&type, &tl);
        if (type == SOCK_STREAM) {
            int on = n >= (socklen_t)sizeof(int) && *(const int *)v;
            if (!on) return 0;
            return setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&on, sizeof on) == 0 ? 0 : wsa_fail();
        }
    }
    /* a byte where Winsock wants a DWORD */
    if (level == IPPROTO_IP && n == 1 && (name == IP_MULTICAST_TTL || name == IP_MULTICAST_LOOP || name == IP_TTL)) {
        DWORD d = *(const unsigned char *)v;
        return setsockopt(s, level, name, (const char *)&d, sizeof d) == 0 ? 0 : wsa_fail();
    }
    return setsockopt(s, level, name, v, n) == 0 ? 0 : wsa_fail();
}

int vg_w32_getsockopt(int fd, int level, int name, void *v, socklen_t *n)
{
    SOCK_OR_FAIL(s, fd);
    if (getsockopt(s, level, name, v, n) != 0) return wsa_fail();
    /* SO_ERROR holds a Winsock code: the caller reads an errno */
    if (level == SOL_SOCKET && name == SO_ERROR && *n >= (socklen_t)sizeof(int) && *(int *)v)
        *(int *)v = errno_of_wsa(*(int *)v);
    return 0;
}

int vg_w32_getsockname(int fd, struct sockaddr *a, socklen_t *n)
{
    SOCK_OR_FAIL(s, fd);
    return getsockname(s, a, n) == 0 ? 0 : wsa_fail();
}

int vg_w32_getpeername(int fd, struct sockaddr *a, socklen_t *n)
{
    SOCK_OR_FAIL(s, fd);
    return getpeername(s, a, n) == 0 ? 0 : wsa_fail();
}

int vg_w32_shutdown(int fd, int how)
{
    SOCK_OR_FAIL(s, fd);
    sk_t *k = sk_of(fd);
    if (k && (how == SHUT_RD || how == SHUT_RDWR)) atomic_store(&k->shut, 1);
    return shutdown(s, how) == 0 ? 0 : wsa_fail();
}

int vg_w32_poll(struct pollfd *fds, nfds_t n, int timeout_ms)
{
    if (!n) {
        Sleep(timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms);
        return 0;
    }
    WSAPOLLFD stack[16], *w = n <= 16 ? stack : calloc(n, sizeof *w);
    if (!w) {
        errno = ENOMEM;
        return -1;
    }
    int bad = 0;
    for (nfds_t i = 0; i < n; ++i) {
        fds[i].revents = 0;
        SOCKET s = fds[i].fd < 0 ? INVALID_SOCKET : sock_of(fds[i].fd);
        /* a negative descriptor is skipped, as POSIX says; one that is not
         * a socket cannot be waited for here */
        if (fds[i].fd >= 0 && s == INVALID_SOCKET) {
            fds[i].revents = POLLNVAL;
            ++bad;
        }
        w[i].fd = s;
        /* WSAPoll refuses the events it does not report */
        w[i].events = fds[i].events & (POLLRDNORM | POLLRDBAND | POLLWRNORM);
        if (fds[i].events & POLLIN) w[i].events |= POLLRDNORM;
        if (fds[i].events & POLLOUT) w[i].events |= POLLWRNORM;
        w[i].revents = 0;
    }
    int rc;
    if (bad) {
        rc = bad;
    } else {
        rc = WSAPoll(w, (ULONG)n, timeout_ms);
        if (rc == SOCKET_ERROR) rc = wsa_fail();
        else
            for (nfds_t i = 0; i < n; ++i) {
                short r = w[i].revents;
                if (r & POLLRDNORM) r |= POLLIN;
                if (r & POLLWRNORM) r |= POLLOUT;
                fds[i].revents = r & (fds[i].events | POLLERR | POLLHUP | POLLNVAL);
            }
    }
    if (w != stack) free(w);
    return rc;
}

struct cmsghdr *vg_w32_cmsg_nxthdr(struct msghdr *m, struct cmsghdr *c)
{
    unsigned char *next = (unsigned char *)c + VG_CMSG_ALIGN(c->cmsg_len);
    unsigned char *end = (unsigned char *)m->msg_control + m->msg_controllen;
    if (c->cmsg_len < sizeof *c || next + sizeof(struct cmsghdr) > end) return NULL;
    return (struct cmsghdr *)next;
}

/* Linux's IP_PKTINFO data to Winsock's and back; other control data as it is. */
static size_t control_out(const struct msghdr *m, char *buf, size_t cap)
{
    size_t used = 0;
    for (struct cmsghdr *c = VG_CMSG_FIRSTHDR((struct msghdr *)m); c; c = vg_w32_cmsg_nxthdr((struct msghdr *)m, c)) {
        if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO) {
            struct vg_w32_in_pktinfo pi;
            memcpy(&pi, VG_CMSG_DATA(c), sizeof pi);
            IN_PKTINFO w = { .ipi_addr = pi.ipi_spec_dst, .ipi_ifindex = (ULONG)pi.ipi_ifindex };
            if (used + WSA_CMSG_SPACE(sizeof w) > cap) break;
            WSACMSGHDR *o = (WSACMSGHDR *)(buf + used);
            o->cmsg_len = WSA_CMSG_LEN(sizeof w);
            o->cmsg_level = IPPROTO_IP;
            o->cmsg_type = IP_PKTINFO;
            memcpy(WSA_CMSG_DATA(o), &w, sizeof w);
            used += WSA_CMSG_SPACE(sizeof w);
        } else {
            size_t sz = VG_CMSG_ALIGN(c->cmsg_len);
            if (used + sz > cap) break;
            memcpy(buf + used, c, c->cmsg_len);
            used += sz;
        }
    }
    return used;
}

static void control_in(struct msghdr *m, const char *buf, size_t len)
{
    size_t used = 0;
    unsigned char *out = m->msg_control;
    WSAMSG wm = { .Control = { .buf = (char *)buf, .len = (ULONG)len } };
    for (WSACMSGHDR *c = WSA_CMSG_FIRSTHDR(&wm); c; c = WSA_CMSG_NXTHDR(&wm, c)) {
        struct cmsghdr *o = (struct cmsghdr *)(out + used);
        if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO) {
            IN_PKTINFO w;
            memcpy(&w, WSA_CMSG_DATA(c), sizeof w);
            struct vg_w32_in_pktinfo pi = { .ipi_ifindex = (int)w.ipi_ifindex, .ipi_spec_dst = w.ipi_addr,
                                            .ipi_addr = w.ipi_addr };
            if (used + VG_CMSG_SPACE(sizeof pi) > m->msg_controllen) break;
            o->cmsg_len = VG_CMSG_LEN(sizeof pi);
            o->cmsg_level = IPPROTO_IP;
            o->cmsg_type = IP_PKTINFO;
            memcpy(VG_CMSG_DATA(o), &pi, sizeof pi);
            used += VG_CMSG_SPACE(sizeof pi);
        }
    }
    m->msg_controllen = used;
}

ssize_t vg_w32_sendmsg(int fd, const struct msghdr *m, int flags)
{
    SOCK_OR_FAIL(s, fd);
    WSABUF b[16];
    if (m->msg_iovlen > 16) {
        errno = EMSGSIZE;
        return -1;
    }
    for (size_t i = 0; i < m->msg_iovlen; ++i) {
        b[i].buf = m->msg_iov[i].iov_base;
        b[i].len = (ULONG)m->msg_iov[i].iov_len;
    }
    char cbuf[256];
    size_t clen = m->msg_controllen ? control_out(m, cbuf, sizeof cbuf) : 0;
    WSAMSG wm = { .name = m->msg_name, .namelen = (INT)m->msg_namelen, .lpBuffers = b,
                  .dwBufferCount = (ULONG)m->msg_iovlen, .Control = { .buf = clen ? cbuf : NULL, .len = (ULONG)clen } };
    flags &= ~(MSG_NOSIGNAL | MSG_DONTWAIT);
    DWORD sent = 0;
    if (WSASendMsg(s, &wm, (DWORD)flags, &sent, NULL, NULL) != 0) return wsa_fail();
    return (ssize_t)sent;
}

ssize_t vg_w32_recvmsg(int fd, struct msghdr *m, int flags)
{
    SOCK_OR_FAIL(s, fd);
    static LPFN_WSARECVMSG fn;
    if (!fn) {
        GUID g = WSAID_WSARECVMSG;
        DWORD got = 0;
        LPFN_WSARECVMSG f = NULL;
        if (WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER, &g, sizeof g, &f, sizeof f, &got, NULL, NULL) != 0)
            return wsa_fail();
        fn = f;
    }
    WSABUF b[16];
    if (m->msg_iovlen > 16) {
        errno = EMSGSIZE;
        return -1;
    }
    for (size_t i = 0; i < m->msg_iovlen; ++i) {
        b[i].buf = m->msg_iov[i].iov_base;
        b[i].len = (ULONG)m->msg_iov[i].iov_len;
    }
    char cbuf[256];
    WSAMSG wm = { .name = m->msg_name, .namelen = (INT)m->msg_namelen, .lpBuffers = b,
                  .dwBufferCount = (ULONG)m->msg_iovlen, .Control = { .buf = cbuf, .len = sizeof cbuf } };
    int ms = (flags & MSG_DONTWAIT) || is_nonblock(fd) ? 0 : rcv_ms(fd);
    if (ms > 0 && wait_for(s, 0, ms) <= 0) return -1;
    DONTWAIT_BEGIN(s, fd, flags);
    wm.dwFlags = (DWORD)flags;
    DWORD got = 0;
    int r = fn(s, &wm, &got, NULL, NULL);
    DONTWAIT_END(s);
    if (r != 0) return wsa_fail();
    m->msg_namelen = (socklen_t)wm.namelen;
    m->msg_flags = (int)wm.dwFlags;
    if (m->msg_control && m->msg_controllen) control_in(m, cbuf, wm.Control.len);
    return (ssize_t)got;
}

/* ---- interfaces ---------------------------------------------------------------- */

static IP_ADAPTER_ADDRESSES *adapters(void)
{
    ULONG len = 16 * 1024;
    for (int tries = 0; tries < 3; ++tries) {
        IP_ADAPTER_ADDRESSES *a = malloc(len);
        if (!a) return NULL;
        ULONG rc = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                                                     GAA_FLAG_SKIP_DNS_SERVER, NULL, a, &len);
        if (rc == NO_ERROR) return a;
        free(a);
        if (rc != ERROR_BUFFER_OVERFLOW) return NULL;
    }
    return NULL;
}

static void name_of(const IP_ADAPTER_ADDRESSES *a, char *out, size_t cap)
{
    if (!WideCharToMultiByte(CP_UTF8, 0, a->FriendlyName, -1, out, (int)cap, NULL, NULL))
        snprintf(out, cap, "if%lu", (unsigned long)a->IfIndex);
}

typedef struct {
    struct ifaddrs     ifa;
    struct sockaddr_in addr, mask, bcast;
    char               name[IF_NAMESIZE];
} ifa_node_t;

int vg_w32_getifaddrs(struct ifaddrs **out)
{
    *out = NULL;
    IP_ADAPTER_ADDRESSES *list = adapters();
    if (!list) {
        errno = ENOMEM;
        return -1;
    }
    struct ifaddrs **tail = out;
    for (IP_ADAPTER_ADDRESSES *a = list; a; a = a->Next) {
        for (IP_ADAPTER_UNICAST_ADDRESS *u = a->FirstUnicastAddress; u; u = u->Next) {
            if (u->Address.lpSockaddr->sa_family != AF_INET) continue;
            ifa_node_t *n = calloc(1, sizeof *n);
            if (!n) break;
            name_of(a, n->name, sizeof n->name);
            memcpy(&n->addr, u->Address.lpSockaddr, sizeof n->addr);
            ULONG m = 0;
            ConvertLengthToIpv4Mask(u->OnLinkPrefixLength, &m);
            n->mask.sin_family = AF_INET;
            n->mask.sin_addr.s_addr = m;
            n->bcast.sin_family = AF_INET;
            n->bcast.sin_addr.s_addr = (n->addr.sin_addr.s_addr & m) | ~m;
            n->ifa.ifa_name = n->name;
            n->ifa.ifa_addr = (struct sockaddr *)&n->addr;
            n->ifa.ifa_netmask = (struct sockaddr *)&n->mask;
            n->ifa.ifa_broadaddr = (struct sockaddr *)&n->bcast;
            unsigned f = 0;
            if (a->OperStatus == IfOperStatusUp) f |= IFF_UP | IFF_RUNNING;
            if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) f |= IFF_LOOPBACK;
            else f |= IFF_BROADCAST | IFF_MULTICAST;
            n->ifa.ifa_flags = f;
            *tail = &n->ifa;
            tail = &n->ifa.ifa_next;
        }
    }
    free(list);
    return 0;
}

void vg_w32_freeifaddrs(struct ifaddrs *ifa)
{
    while (ifa) {
        struct ifaddrs *next = ifa->ifa_next;
        free(ifa);                      /* the node's first member */
        ifa = next;
    }
}

unsigned vg_w32_if_nametoindex(const char *name)
{
    IP_ADAPTER_ADDRESSES *list = adapters();
    unsigned idx = 0;
    for (IP_ADAPTER_ADDRESSES *a = list; a && !idx; a = a->Next) {
        char n[IF_NAMESIZE];
        name_of(a, n, sizeof n);
        if (!strcmp(n, name)) idx = (unsigned)a->IfIndex;
    }
    free(list);
    return idx;
}

char *vg_w32_if_indextoname(unsigned index, char *name)
{
    IP_ADAPTER_ADDRESSES *list = adapters();
    char *rc = NULL;
    for (IP_ADAPTER_ADDRESSES *a = list; a && !rc; a = a->Next)
        if (a->IfIndex == index) {
            name_of(a, name, IF_NAMESIZE);
            rc = name;
        }
    free(list);
    if (!rc) errno = ENXIO;
    return rc;
}

/* ---- the rest ------------------------------------------------------------------- */

int vg_w32_statvfs(const char *path, struct statvfs *st)
{
    ULARGE_INTEGER avail, total, fr;
    if (!GetDiskFreeSpaceExA(path, &avail, &total, &fr)) return win_fail();
    memset(st, 0, sizeof *st);
    st->f_bsize = st->f_frsize = 4096;
    st->f_blocks = total.QuadPart / 4096;
    st->f_bfree = fr.QuadPart / 4096;
    st->f_bavail = avail.QuadPart / 4096;
    st->f_namemax = 255;
    return 0;
}

long vg_w32_syscall(long nr, ...)
{
    if (nr != SYS_getrandom) {
        errno = ENOSYS;
        return -1;
    }
    va_list ap;
    va_start(ap, nr);
    void *buf = va_arg(ap, void *);
    size_t n = va_arg(ap, size_t);
    va_end(ap);
    if (n > 0x7fffffff) n = 0x7fffffff;
    if (BCryptGenRandom(NULL, buf, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        errno = EIO;
        return -1;
    }
    return (long)n;
}

int vg_w32_getrlimit(int res, struct rlimit *rl)
{
    if (res != RLIMIT_NOFILE) {
        errno = EINVAL;
        return -1;
    }
    rl->rlim_cur = rl->rlim_max = SK_BASE + SK_MAX;     /* files below SK_BASE, sockets above */
    return 0;
}
