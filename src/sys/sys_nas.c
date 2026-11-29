/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sys_nas.c — network storage (see sys_nas.h). */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>

#include "sys.h"
#include "sys_nas.h"

/* ---- what the kernel has -------------------------------------------------------------- */

static int fs_registered(const char *fs)
{
    char buf[4096];
    if (sys_read("/proc/filesystems", buf, sizeof buf) <= 0) return 0;
    for (char *save = NULL, *l = strtok_r(buf, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        char *t = strrchr(l, '\t');
        t = t ? t + 1 : l;
        while (*t == ' ') ++t;
        if (!strcmp(t, fs)) return 1;
    }
    return 0;
}

/* Is <mod>.ko anywhere under /lib/modules? (The tree is small on a
 * board; the depth is bounded all the same.) */
static int find_ko(const char *dir, const char *ko, int depth)
{
    char p[512];
    DIR *d = opendir(sys_path(p, sizeof p, dir));
    if (!d) return 0;
    int found = 0;
    struct dirent *e;
    while (!found && (e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        if (!strcmp(e->d_name, ko)) {
            found = 1;
            break;
        }
        char sub[512];
        struct stat st;
        snprintf(sub, sizeof sub, "%s/%s", dir, e->d_name);
        if (depth > 0 && stat(sys_path(p, sizeof p, sub), &st) == 0 && S_ISDIR(st.st_mode))
            found = find_ko(sub, ko, depth - 1);
    }
    closedir(d);
    return found;
}

static int have_module(const char *mod)
{
    char ko[64];
    snprintf(ko, sizeof ko, "%s.ko", mod);
    return find_ko("/lib/modules", ko, 6);
}

static int is_smb(const char *type) { return !strcmp(type, "smb") || !strcmp(type, "cifs"); }

int sys_nas_support(const char *type, int nfs_version, char *why, size_t cap)
{
    if (is_smb(type)) {
        if (fs_registered("cifs") || have_module("cifs")) return 1;
        snprintf(why, cap, "No SMB client in this kernel (CONFIG_CIFS)");
        return 0;
    }
    if (!strcmp(type, "nfs")) {
        /* NFS_V3 and NFS_V4 are modules of their own when NFS is a
         * module, so the module tree tells. A kernel with NFS built in
         * registers "nfs4" with version 4; whether it has version 3
         * cannot be asked, and it is taken at its word. */
        int nfs = have_module("nfs") || fs_registered("nfs");
        int v3 = have_module("nfsv3") || (fs_registered("nfs") && !have_module("nfs"));
        int v4 = have_module("nfsv4") || fs_registered("nfs4");
        if (nfs_version == 3 ? v3 : nfs_version == 4 ? v4 : v3 || v4) return 1;
        if (!nfs) snprintf(why, cap, "No NFS client in this kernel (CONFIG_NFS_FS)");
        else if (nfs_version == 4) snprintf(why, cap, "No NFSv4 in this kernel (CONFIG_NFS_V4)");
        else snprintf(why, cap, "No NFSv3 in this kernel (CONFIG_NFS_V3)");
        return 0;
    }
    snprintf(why, cap, "Unknown network storage type '%s'", type);
    return 0;
}

/* ---- the mount ---------------------------------------------------------------------- */

/* `s` with each comma doubled: the cifs option parser's escape. */
static int doubled(const char *s, char *out, size_t cap)
{
    size_t n = 0;
    for (; *s; ++s) {
        if (n + 3 > cap) return -1;
        out[n++] = *s;
        if (*s == ',') out[n++] = ',';
    }
    out[n] = 0;
    return 0;
}

int sys_nas_mount_args(const config_nas_t *n, const char *ip, const char *nfs_vers, char *src, size_t scap,
                       char *data, size_t dcap, char *why, size_t wcap)
{
    int r;
    int own_vers = strstr(n->options, "vers=") != NULL;
    if (is_smb(n->type)) {
        const char *share = n->share;
        while (*share == '/') ++share;
        size_t sl = strcspn(share, "/");
        const char *prefix = share[sl] ? share + sl + 1 : "";
        if (!sl) {
            snprintf(why, wcap, "no share given");
            return -1;
        }
        int guest = n->guest || !n->user[0];
        if (!guest && strchr(n->user, ',')) {
            snprintf(why, wcap, "the user name must not contain a comma");
            return -1;
        }
        char pw[160];
        if (doubled(guest ? "" : n->password, pw, sizeof pw) < 0) {
            snprintf(why, wcap, "the password is too long");
            return -1;
        }
        char cred[300];
        /* Guest: the 4.9 kernel's client ignores "guest" and refuses the
         * mount ("No username specified", EINVAL); a user with an empty
         * password is what a guest login is on the wire. */
        if (guest) snprintf(cred, sizeof cred, "user=guest,password=");
        else snprintf(cred, sizeof cred, "username=%s,password=%s", n->user, pw);
        memset(pw, 0, sizeof pw);
        snprintf(src, scap, "//%s/%s", ip, share);
        r = snprintf(data, dcap, "unc=\\\\%s\\%.*s,ip=%s,%s%s%s%s%s%s", ip, (int)sl, share, ip, cred,
                     *prefix ? ",prefixpath=" : "", prefix, own_vers ? "" : ",vers=2.1",
                     n->options[0] ? "," : "", n->options);
        memset(cred, 0, sizeof cred);
    } else if (!strcmp(n->type, "nfs")) {
        if (n->share[0] != '/') {
            snprintf(why, wcap, "an NFS share is the exported path (/export/nvr)");
            return -1;
        }
        const char *v = nfs_vers ? nfs_vers : n->nfs_version == 3 ? "3" : "4.2";
        snprintf(src, scap, "%s:%s", ip, n->share);
        /* nolock: version 3 locks through statd, which the board has not;
         * version 4 locks in the protocol itself. */
        int v3 = own_vers ? strstr(n->options, "vers=3") != NULL : v[0] == '3';
        r = snprintf(data, dcap, "addr=%s%s%s%s%s%s", ip, v3 ? ",nolock" : "", own_vers ? "" : ",vers=",
                     own_vers ? "" : v, n->options[0] ? "," : "", n->options);
    } else {
        snprintf(why, wcap, "no network storage type set");
        return -1;
    }
    if (r < 0 || (size_t)r >= dcap) {
        snprintf(why, wcap, "the mount options are too long");
        return -1;
    }
    return 0;
}

/* The server as an IPv4 address (the kernel resolves no names). */
static int resolve(const char *host, char *ip, size_t cap, char *why, size_t wcap)
{
    struct in_addr a;
    if (inet_pton(AF_INET, host, &a) == 1) {
        snprintf(ip, cap, "%s", host);
        return 0;
    }
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *res = NULL;
    int rc = getaddrinfo(host, NULL, &hints, &res);
    if (rc != 0 || !res) {
        snprintf(why, wcap, "cannot find the server %s: %s", host, gai_strerror(rc));
        return -1;
    }
    inet_ntop(AF_INET, &((struct sockaddr_in *)(void *)res->ai_addr)->sin_addr, ip, (socklen_t)cap);
    freeaddrinfo(res);
    return 0;
}

static const char *mount_error(int e)
{
    switch (e) {
    case EACCES:
    case EPERM:        return "the server refused the user or the password";
    case ENOENT:       return "the server has no such share";
    case ENODEV:       return "the kernel cannot mount this kind of share";
    case EHOSTUNREACH:
    case ENETUNREACH:  return "the server cannot be reached";
    case ETIMEDOUT:    return "the server did not answer";
    case ECONNREFUSED: return "the server refused the connection";
    case EPROTONOSUPPORT:
    case EOPNOTSUPP:   return "the server does not speak this protocol version (try vers= in the options)";
    case EBUSY:        return "something is already mounted there";
    default:           return strerror(e);
    }
}

/* The newest "CIFS VFS:" line of the kernel log, without the prefix;
 * "" when there is none. */
static void kernel_says(char *out, size_t cap)
{
    out[0] = 0;
    if (!sys_ops()->klog) return;
    char *buf = malloc(8192);
    if (!buf) return;
    if (sys_ops()->klog(buf, 8192) > 0) {
        char *last = NULL;
        for (char *p = strstr(buf, "CIFS VFS: "); p; p = strstr(p + 1, "CIFS VFS: ")) last = p;
        if (last) {
            last += 10;
            size_t n = strcspn(last, "\r\n");
            snprintf(out, cap, "%.*s", (int)(n < cap ? n : cap - 1), last);
        }
    }
    free(buf);
}

/* mkdir -p for the mount point (under the root): /mnt/nas/<name>. */
static int make_dirs(const char *target)
{
    char rel[256], p[512];
    snprintf(rel, sizeof rel, "%s", target);
    for (char *s = rel + 1; ; ++s) {
        if (*s && *s != '/') continue;
        char c = *s;
        *s = 0;
        if (mkdir(sys_path(p, sizeof p, rel), 0755) < 0 && errno != EEXIST) return -1;
        if (!c) return 0;
        *s = c;
    }
}

/* Errors after which another NFS 4 minor version may still mount: the
 * kernel's (EINVAL for a minor version it was built without) or the
 * server's (EPROTONOSUPPORT for one it does not speak). Not a server that
 * cannot be reached, or refuses the export: every version would. */
static int nfs_try_older(int e)
{
    return e == EINVAL || e == EPROTONOSUPPORT || e == EOPNOTSUPP || e == 524 /* ENOTSUPP */ || e == EIO;
}

static int mount_nfs(const config_nas_t *n, const char *ip, const char *p, char *src, size_t scap, char *proto,
                     size_t pcap, char *why, size_t wcap)
{
    static const char *const v4[] = { "4.2", "4.1", "4.0" };
    const char *own = strstr(n->options, "vers=");
    int tries = !own && n->nfs_version == 4 ? 3 : 1, last = 0;
    char data[700];
    for (int i = 0; i < tries; ++i) {
        const char *v = tries > 1 ? v4[i] : n->nfs_version == 3 ? "3" : "4.2";
        if (sys_nas_mount_args(n, ip, v, src, scap, data, sizeof data, why, wcap) < 0) return -1;
        if (sys_ops()->mount(src, p, "nfs", 0, data) == 0) {
            if (own) snprintf(proto, pcap, "NFS %.*s", (int)strcspn(own + 5, ","), own + 5);
            else snprintf(proto, pcap, "NFS %s", v);
            return 0;
        }
        last = errno;
        if (!nfs_try_older(last)) break;
    }
    errno = last;
    return -1;
}

int sys_nas_mount(const config_nas_t *n, const char *target, char *msg, size_t cap, char *proto, size_t pcap)
{
    char why[200], ip[64], src[300], data[700], pr[16] = "";
    msg[0] = 0;
    if (proto && pcap) proto[0] = 0;
    int nfs = !strcmp(n->type, "nfs");
    if (!sys_nas_support(n->type, nfs ? n->nfs_version : 0, why, sizeof why)) {
        snprintf(msg, cap, "%s", why);
        return -1;
    }
    if (!n->server[0]) {
        snprintf(msg, cap, "no server given");
        return -1;
    }
    if (resolve(n->server, ip, sizeof ip, why, sizeof why) < 0 ||
        sys_nas_mount_args(n, ip, NULL, src, sizeof src, data, sizeof data, why, sizeof why) < 0) {
        memset(data, 0, sizeof data);
        snprintf(msg, cap, "%s", why);
        return -1;
    }
    char p[512], out[256];
    sys_path(p, sizeof p, target);
    if (make_dirs(target) < 0) {
        snprintf(msg, cap, "cannot create %s: %s", target, strerror(errno));
        memset(data, 0, sizeof data);
        return -1;
    }
    /* The client is a module on the firmware's kernels, and nothing else
     * loads it. */
    const char *mod = !nfs ? (fs_registered("cifs") ? NULL : "cifs")
                    : n->nfs_version == 3 ? (have_module("nfsv3") ? "nfsv3" : NULL)
                                          : (have_module("nfsv4") ? "nfsv4" : NULL);
    if (mod) sys_run(out, sizeof out, 30, "modprobe", mod, NULL);
    int rc, e, smb1 = 0;
    char klast[160] = "";
    if (nfs) {
        memset(data, 0, sizeof data);
        rc = mount_nfs(n, ip, p, src, sizeof src, pr, sizeof pr, why, sizeof why);
        e = errno;
    } else {
        rc = sys_ops()->mount(src, p, "cifs", 0, data);
        e = errno;
        memset(data, 0, sizeof data);
        /* EINVAL says little: the kernel log says why. Only "Unknown vers="
         * (a kernel without CONFIG_CIFS_SMB2) means SMB1 is all there is;
         * then SMB1 is tried before anything is said. */
        if (rc < 0 && e == EINVAL) {
            kernel_says(klast, sizeof klast);
            if (!strstr(n->options, "vers=") && strstr(klast, "Unknown vers=")) {
                config_nas_t v1 = *n;
                snprintf(v1.options, sizeof v1.options, "vers=1.0%s%.110s", n->options[0] ? "," : "", n->options);
                if (sys_nas_mount_args(&v1, ip, NULL, src, sizeof src, data, sizeof data, why, sizeof why) == 0) {
                    rc = sys_ops()->mount(src, p, "cifs", 0, data);
                    e = errno;
                    smb1 = 1;
                    if (rc < 0 && e == EINVAL) kernel_says(klast, sizeof klast);
                    else klast[0] = 0;
                }
                memset(data, 0, sizeof data);
                memset(v1.password, 0, sizeof v1.password);
            }
        }
        const char *own = strstr(n->options, "vers=");
        if (smb1) snprintf(pr, sizeof pr, "SMB 1.0");
        else if (own) snprintf(pr, sizeof pr, "SMB %.*s", (int)strcspn(own + 5, ","), own + 5);
        else snprintf(pr, sizeof pr, "SMB 2.1");
    }
    if (rc < 0) {
        snprintf(msg, cap, "cannot mount %s: %s%s%.120s%s", src, mount_error(e), klast[0] ? " (kernel: " : "",
                 klast, klast[0] ? ")" : smb1 ? " (this kernel speaks SMB1 only: SMB2/3 need CONFIG_CIFS_SMB2)" : "");
        return -1;
    }
    if (proto && pcap) snprintf(proto, pcap, "%s", pr);
    snprintf(msg, cap, "%s mounted at %s, %s%s", src, target, pr,
             smb1 ? " (SMB1 only: this kernel has no SMB2/3, CONFIG_CIFS_SMB2)" : "");
    return 0;
}

int sys_nas_umount(const char *target, char *msg, size_t cap)
{
    char p[512];
    if (sys_ops()->umount(sys_path(p, sizeof p, target), 0) < 0) {
        if (errno == EBUSY) snprintf(msg, cap, "%s is in use; stop recording onto it first", target);
        else snprintf(msg, cap, "cannot unmount %s: %s", target, strerror(errno));
        return -1;
    }
    snprintf(msg, cap, "%s unmounted", target);
    return 0;
}

int sys_nas_mounted(const char *target)
{
    char *buf = malloc(32768);
    int found = 0;
    if (buf && sys_read("/proc/mounts", buf, 32768) > 0)
        for (char *save = NULL, *l = strtok_r(buf, "\n", &save); l && !found; l = strtok_r(NULL, "\n", &save)) {
            char dev[256], mnt[256], fs[32];
            if (sscanf(l, "%255s %255s %31s", dev, mnt, fs) != 3) continue;
            found = !strcmp(mnt, target) && (!strcmp(fs, "cifs") || !strncmp(fs, "nfs", 3) || !strcmp(fs, "smb3"));
        }
    free(buf);
    return found;
}

int sys_nas_test(const config_nas_t *n, char *msg, size_t cap)
{
    char m[300], p[512];
    char pr[16];
    if (sys_nas_mount(n, SYS_NAS_TEST_DIR, m, sizeof m, pr, sizeof pr) < 0) {
        snprintf(msg, cap, "%s", m);
        rmdir(sys_path(p, sizeof p, SYS_NAS_TEST_DIR));
        return -1;
    }
    char rel[128], f[600];
    snprintf(rel, sizeof rel, "%s/.vigil-test-%d", SYS_NAS_TEST_DIR, (int)getpid());
    sys_path(f, sizeof f, rel);
    static const char probe[] = "vigil network storage test\n";
    const char *fail = NULL;
    int e = 0;
    int fd = open(f, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0 || write(fd, probe, sizeof probe - 1) != (ssize_t)(sizeof probe - 1) || fsync(fd) < 0) {
        e = errno;
        fail = "cannot write to it";
    }
    if (fd >= 0) close(fd);
    if (!fail) {
        char back[64] = "";
        fd = open(f, O_RDONLY | O_CLOEXEC);
        ssize_t r = fd >= 0 ? read(fd, back, sizeof back - 1) : -1;
        e = errno;
        if (fd >= 0) close(fd);
        if (r != (ssize_t)(sizeof probe - 1) || memcmp(back, probe, sizeof probe - 1)) fail = "what was written did not read back";
    }
    unlink(f);
    char um[200];
    int urc = sys_nas_umount(SYS_NAS_TEST_DIR, um, sizeof um);
    rmdir(sys_path(p, sizeof p, SYS_NAS_TEST_DIR));
    if (fail) {
        snprintf(msg, cap, "mounted, but %s%s%s", fail, e && e != ENOENT ? ": " : "",
                 e && e != ENOENT ? (e == EROFS ? "the share is read-only" : e == EACCES ? "no permission" : strerror(e)) : "");
        return -1;
    }
    if (urc < 0) {
        snprintf(msg, cap, "mounted, written and read, but %s", um);
        return -1;
    }
    snprintf(msg, cap, "%s: mounted, written to, read back and unmounted: it can be recorded onto", pr);
    return 0;
}
