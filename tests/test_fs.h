/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_fs.h — the tests' file helpers in C rather than through a shell
 * (rm -rf, rm -f DIR/PREFIX*, cp -a), so that they run where there is no
 * POSIX shell (Windows). Header-only: static, each test takes what it
 * uses. */
#ifndef TEST_FS_H
#define TEST_FS_H

#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

/* `path` and everything under it, like rm -rf. */
static __attribute__((unused)) void fs_rm_rf(const char *path)
{
    struct stat st;
    if (stat(path, &st) < 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        struct dirent *e;
        while (d && (e = readdir(d)) != NULL) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char sub[1024];
            if (snprintf(sub, sizeof sub, "%s/%s", path, e->d_name) < (int)sizeof sub) fs_rm_rf(sub);
        }
        if (d) closedir(d);
        rmdir(path);
    } else {
        unlink(path);
    }
}

/* The files of `dir` whose names start with `prefix` ("" every one), like
 * rm -f DIR/PREFIX*. */
static __attribute__((unused)) void fs_rm_prefix(const char *dir, const char *prefix)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    size_t n = strlen(prefix);
    while (d && (e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || strncmp(e->d_name, prefix, n)) continue;
        char p[1024];
        struct stat st;
        if (snprintf(p, sizeof p, "%s/%s", dir, e->d_name) < (int)sizeof p && stat(p, &st) == 0 &&
            !S_ISDIR(st.st_mode))
            unlink(p);
    }
    if (d) closedir(d);
}

/* `from` copied to `to` (a file, or a directory and what is under it), its
 * modification times kept, like cp -a. 0, or -1. */
static __attribute__((unused)) int fs_cp_a(const char *from, const char *to)
{
    struct stat st;
    if (stat(from, &st) < 0) return -1;
    if (S_ISDIR(st.st_mode)) {
        if (mkdir(to, 0755) < 0) return -1;
        DIR *d = opendir(from);
        struct dirent *e;
        int rc = d ? 0 : -1;
        while (d && rc == 0 && (e = readdir(d)) != NULL) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char a[1024], b[1024];
            if (snprintf(a, sizeof a, "%s/%s", from, e->d_name) >= (int)sizeof a ||
                snprintf(b, sizeof b, "%s/%s", to, e->d_name) >= (int)sizeof b)
                rc = -1;
            else
                rc = fs_cp_a(a, b);
        }
        if (d) closedir(d);
        return rc;
    }
    FILE *in = fopen(from, "rb"), *out = in ? fopen(to, "wb") : NULL;
    int rc = in && out ? 0 : -1;
    char buf[65536];
    size_t n;
    while (rc == 0 && (n = fread(buf, 1, sizeof buf, in)) > 0)
        if (fwrite(buf, 1, n, out) != n) rc = -1;
    if (in) fclose(in);
    if (out && fclose(out) != 0) rc = -1;
    if (rc == 0) {
        struct timeval tv[2] = { { .tv_sec = st.st_atime }, { .tv_sec = st.st_mtime } };
        utimes(to, tv);
    }
    return rc;
}

#endif /* TEST_FS_H */
