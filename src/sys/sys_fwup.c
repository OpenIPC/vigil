/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sys_fwup.c — builds, archives, the manifest and sysupgrade's output
 * (sys_fwup.h). */
#define _DEFAULT_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

#include "sys.h"
#include "sys_fwup.h"

#define TAR_TIMEOUT 180             /* a 16 MiB archive through gzip on a slow ARM core */

/* Copy, cut to fit. A loop, not strnlen(s, n - 1): the source is often
 * the smaller buffer, and a bound past its end is what _FORTIFY_SOURCE's
 * strnlen check aborts on (gcc -O2 warns of it, -Wstringop-overread). */
static void cp(char *d, size_t n, const char *s)
{
    size_t l = 0;
    if (s)
        while (l + 1 < n && s[l]) ++l;
    if (l) memcpy(d, s, l);
    d[l] = 0;
}
#define CP(dst, src) cp((dst), sizeof(dst), (src))

static int ends_with(const char *s, const char *suf)
{
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && !strcmp(s + a - b, suf);
}

/* ---- builds ------------------------------------------------------------------------------- */

int fw_release_parse(const char *text, fw_build_t *b)
{
    memset(b, 0, sizeof *b);
    for (const char *l = text; l && *l;) {
        const char *nl = strchr(l, '\n');
        size_t n = nl ? (size_t)(nl - l) : strlen(l);
        char line[256];
        cp(line, n + 1 < sizeof line ? n + 1 : sizeof line, l);
        l = nl ? nl + 1 : NULL;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *v = eq + 1;
        sys_trim(v);
        size_t vl = strlen(v);
        if (vl >= 2 && (v[0] == '"' || v[0] == '\'') && v[vl - 1] == v[0]) {
            v[vl - 1] = 0;
            ++v;
        }
        if (!strcmp(line, "BUILD_ID")) CP(b->id, v);
        else if (!strcmp(line, "GITHUB_VERSION")) CP(b->version, v);
        else if (!strcmp(line, "BUILD_PLATFORM")) CP(b->platform, v);
        else if (!strcmp(line, "BUILD_OPTION")) CP(b->option, v);
        else if (!strcmp(line, "OPENIPC_VERSION")) CP(b->openipc, v);
        else if (!strcmp(line, "TIME_STAMP")) b->stamp = strtoll(v, NULL, 10);
    }
    if (b->platform[0]) {
        size_t k = strcspn(b->platform, "_");
        cp(b->soc, k + 1 < sizeof b->soc ? k + 1 : sizeof b->soc, b->platform);
    }
    return b->id[0] || b->platform[0] ? 0 : -1;
}

void fw_current(fw_build_t *b)
{
    char buf[2048];
    if (sys_read("/etc/os-release", buf, sizeof buf) < 0) buf[0] = 0;
    fw_release_parse(buf, b);
    if (!b->soc[0]) {
        char out[64];
        if (sys_run(out, sizeof out, 10, "fw_printenv", "-n", "soc", NULL) == 0) {
            sys_trim(out);
            if (!strchr(out, ' ') && !strchr(out, '\n')) CP(b->soc, out);
        }
    }
}

time_t fw_id_date(const char *id)
{
    for (const char *p = id ? strchr(id, '-') : NULL; p; p = strchr(p + 1, '-')) {
        /* eight digits, stopping at the first that is not one: an id
         * that ends sooner ends there, and nothing past it is read */
        int ok = 1;
        for (int i = 1; i <= 8 && ok; ++i) ok = isdigit((unsigned char)p[i]) != 0;
        if (!ok || isdigit((unsigned char)p[9])) continue;
        struct tm tm;
        memset(&tm, 0, sizeof tm);
        int d = atoi(p + 1);
        tm.tm_year = d / 10000 - 1900;
        tm.tm_mon = d / 100 % 100 - 1;
        tm.tm_mday = d % 100;
        if (tm.tm_year < 100 || tm.tm_mon < 0 || tm.tm_mon > 11 || tm.tm_mday < 1 || tm.tm_mday > 31) continue;
        return timegm(&tm);
    }
    return 0;
}

/* ---- the manifest ----------------------------------------------------------------------- */

void fw_manifest_url(const fw_build_t *cur, char *out, size_t cap)
{
    const char *env = getenv("MANIFEST_URL");
    if (env && *env) {
        snprintf(out, cap, "%s", env);
        return;
    }
    const char *p = cur->platform, *repo = "builder";
    const char *u1 = strchr(p, '_'), *u2 = u1 ? strchr(u1 + 1, '_') : NULL;
    if (!*p) {
        const char *o = cur->option[0] ? cur->option : "lite";
        if (!strcmp(o, "lite") || !strcmp(o, "ultimate") || !strcmp(o, "neo")) repo = "firmware";
    } else if (u1 && !u2 && (!strcmp(u1, "_lite") || !strcmp(u1, "_ultimate") || !strcmp(u1, "_neo"))) {
        repo = "firmware";
    }
    snprintf(out, cap, "https://openipc.github.io/%s/manifest.flat", repo);
}

int fw_url_ok(const char *url, int local)
{
    return !strncmp(url, "https://", 8) || (local && !strncmp(url, "file://", 7));
}

/* "<model>_<the platform past its SoC>", sysupgrade's manifest key. */
static void key_for(const fw_build_t *cur, const char *model, char *out, size_t cap)
{
    const char *u = strchr(cur->platform, '_');
    if (cur->platform[0] && u) snprintf(out, cap, "%s%s", model, u);
    else if (cur->platform[0]) snprintf(out, cap, "%s", cur->platform);
    else snprintf(out, cap, "%s_%s", model, cur->option[0] ? cur->option : "lite");
}

#define FW_RETIRED 3    /* builds without a lite that make it retired */

int fw_manifest_read(const char *path, const fw_build_t *cur, fw_index_t *x, char *err, size_t cap)
{
    memset(x, 0, sizeof *x);
    char p[512];
    FILE *f = fopen(sys_path(p, sizeof p, path), "r");
    if (!f) {
        snprintf(err, cap, "cannot read the manifest: %s", strerror(errno));
        return -1;
    }
    /* The records come after the rows: the model's alias first. */
    char line[1024], model[24], nightly[64] = "", latest[64] = "";
    CP(model, cur->soc);
    int rows = 0;
    while (fgets(line, sizeof line, f)) {
        char a[64], b[64], c[64], d[64], e[256];
        if (line[0] != '@') {
            rows += line[0] != '#' && sscanf(line, "%63s %63s %63s %63s %255s", a, b, c, d, e) == 5;
            continue;
        }
        if (sscanf(line, "%63s %63s %63s", a, b, c) != 3) continue;
        if (!strcmp(a, "@alias") && !strcmp(b, cur->soc)) CP(model, c);
        else if (!strcmp(a, "@channel") && !strcmp(b, "nightly")) CP(nightly, c);
        else if (!strcmp(a, "@channel") && !strcmp(b, "latest")) CP(latest, c);
    }
    if (!rows) {
        fclose(f);
        snprintf(err, cap, "the manifest lists no builds (not a manifest?)");
        return -1;
    }
    /* Under the aliased key, or the platform's own name when only that
     * is listed (builder publishes a device profile under its chip). */
    char key[48], own[48], ult[48] = "";
    key_for(cur, model, key, sizeof key);
    key_for(cur, cur->soc, own, sizeof own);
    /* A lite build of a SoC that is no longer built lite (the glibc
     * boards, ultimate only since firmware #3231): its ultimate, as
     * sysupgrade moves it. The manifest keeps the old lite builds for
     * months: retired is none listed, or FW_RETIRED newer builds with an
     * ultimate and no lite (one is a nightly whose lite failed). */
    size_t kl = strlen(key);
    if (kl > 5 && !strcmp(key + kl - 5, "_lite")) snprintf(ult, sizeof ult, "%.*s_ultimate", (int)(kl - 5), key);
    int n_key = 0, n_own = 0, n_ult = 0, lites = 0, n_newer = 0;
    char seen[64] = "", last[64] = "";
    for (int pass = 0; pass < 2; ++pass) {
        rewind(f);
        if (pass == 1) x->to_ultimate = n_ult && ((!n_key && !n_own) || n_newer >= FW_RETIRED);
        const char *want = pass == 0 ? NULL : x->to_ultimate ? ult : n_key ? key : n_own ? own : key;
        if (pass == 1) CP(x->key, want);
        while (fgets(line, sizeof line, f)) {
            char id[64], plat[48], flash[12], url[256];
            unsigned long long size;
            if (line[0] == '@' || line[0] == '#') continue;
            if (sscanf(line, "%63s %47s %11s %llu %255s", id, plat, flash, &size, url) != 5) continue;
            if (strcmp(flash, "nor") && strcmp(flash, "nor_split")) continue;
            if (pass == 0) {
                const int lite = !strcmp(plat, key) || !strcmp(plat, own);
                n_key += !strcmp(plat, key);
                n_own += !strcmp(plat, own);
                /* Rows come newest build first, a build's together: the
                 * ultimates before the first lite's build are counted. */
                if (lite && !strcmp(last, id) && !lites) --n_newer;
                lites += lite;
                if (!ult[0] || strcmp(plat, ult)) continue;
                ++n_ult;
                if (!lites && strcmp(last, id)) ++n_newer;
                CP(last, id);
                continue;
            }
            if (strcmp(plat, want)) continue;
            if (cur->id[0] && !strcmp(id, cur->id)) x->listed = 1;
            int k = 0;
            while (k < x->n && strcmp(x->b[k].id, id)) ++k;
            if (k < x->n) {
                /* The split package of the same build is the one this
                 * layout takes; the plain one stays for the others. */
                if (!strcmp(flash, "nor_split") && strcmp(x->b[k].flash, "nor_split")) {
                    CP(x->b[k].flash, flash);
                    x->b[k].size = size;
                    CP(x->b[k].url, url);
                }
                continue;
            }
            if (x->n == FW_OFFERS) {
                /* Counted once per build: a second row of one already
                 * counted is that build's other package. */
                if (strcmp(seen, id)) ++x->more;
                CP(seen, id);
                continue;
            }
            fw_offer_t *o = &x->b[x->n++];
            CP(o->id, id);
            CP(o->flash, flash);
            o->size = size;
            CP(o->url, url);
        }
    }
    fclose(f);
    CP(x->nightly, nightly);
    CP(x->latest, latest);
    return 0;
}

const fw_offer_t *fw_index_pick(const fw_index_t *x, const char *what)
{
    if (!what || !*what) return NULL;
    const char *id = !strcmp(what, "nightly") ? x->nightly : !strcmp(what, "latest") ? x->latest : what;
    for (int i = 0; id[0] && i < x->n; ++i)
        if (!strcmp(x->b[i].id, id)) return &x->b[i];
    return NULL;
}

/* ---- archives --------------------------------------------------------------------------------- */

/* An image member's kind and SoC: 1 firmware.bin, 2 uImage, 3
 * rootfs.squashfs, 4 a NAND image (fitImage, rootfs.ubifs); 0 none. */
static int image_kind(const char *name, char *soc, size_t cap)
{
    static const struct { const char *pre; int kind; } K[] = {
        { "firmware.bin.", 1 }, { "uImage.", 2 }, { "rootfs.squashfs.", 3 }, { "fitImage.", 4 }, { "rootfs.ubifs.", 4 },
    };
    for (size_t i = 0; i < sizeof K / sizeof K[0]; ++i) {
        size_t n = strlen(K[i].pre);
        if (strncmp(name, K[i].pre, n) || !name[n] || strchr(name + n, '.')) continue;
        snprintf(soc, cap, "%s", name + n);
        return K[i].kind;
    }
    return 0;
}

static const char *member_name(const char *s)
{
    while (s[0] == '.' && s[1] == '/') s += 2;
    return s;
}

int fw_archive_list(const char *path, const char *soc, fw_archive_t *a, char *err, size_t cap)
{
    memset(a, 0, sizeof *a);
    err[0] = 0;
    char p[512];
    sys_path(p, sizeof p, path);
    struct stat st;
    if (stat(p, &st) < 0 || !S_ISREG(st.st_mode)) {
        snprintf(err, cap, "%s: %s", path, stat(p, &st) < 0 ? strerror(errno) : "not a file");
        return -1;
    }
    a->bytes = (unsigned long long)st.st_size;
    char *out = malloc(8192);
    if (!out) {
        snprintf(err, cap, "out of memory");
        return -1;
    }
    /* gzip's own status is lost in the pipe: it says so on the way out. */
    int rc = sys_run(out, 8192, TAR_TIMEOUT, "sh", "-c",
                     "{ gzip -dc \"$1\" || echo '@gzip failed' >&2; } | tar -tvf -; echo \"@tar $?\"", "sh", p,
                     NULL);
    if (rc != 0 || strstr(out, "@gzip failed") || !strstr(out, "@tar 0")) {
        int gz = strstr(out, "@gzip failed") != NULL;
        snprintf(err, cap, "%s", rc == 124 ? "reading the archive took too long"
                                 : gz ? "not a complete gzip archive (cut short, or damaged)"
                                      : "not a tar archive");
        free(out);
        return -1;
    }
    char names[16][64], members[16][72], socs[16][24];
    unsigned long long sizes[16];
    long long mtimes[16];
    int kinds[16], n = 0;
    char md5s[4][128];
    int n_md5 = 0, nand = 0;
    for (char *l = out, *nl; l && *l; l = nl) {
        nl = strchr(l, '\n');
        if (nl) *nl++ = 0;
        char perm[16], owner[64], date[16], tm[16], name[128];
        unsigned long long size;
        if (sscanf(l, "%15s %63s %llu %15s %15s %127s", perm, owner, &size, date, tm, name) != 6) continue;
        if (perm[0] != '-') continue;
        const char *m = member_name(name);
        char s[24];
        int k = image_kind(m, s, sizeof s);
        if (k == 4) nand = 1;
        if ((k == 1 || k == 2 || k == 3) && n < 16) {
            CP(names[n], m);
            CP(members[n], name);
            CP(socs[n], s);
            sizes[n] = size;
            struct tm t;
            memset(&t, 0, sizeof t);
            int hh = 0, mi = 0, ss = 0;
            if (sscanf(date, "%d-%d-%d", &t.tm_year, &t.tm_mon, &t.tm_mday) == 3 &&
                sscanf(tm, "%d:%d:%d", &hh, &mi, &ss) >= 2) {
                t.tm_year -= 1900;
                t.tm_mon -= 1;
                t.tm_hour = hh;
                t.tm_min = mi;
                t.tm_sec = ss;
                t.tm_isdst = -1;
                mtimes[n] = (long long)mktime(&t);
            } else {
                mtimes[n] = 0;
            }
            kinds[n++] = k;
        } else if (ends_with(m, ".md5sum") && n_md5 < 4) {
            snprintf(md5s[n_md5++], sizeof md5s[0], "%s", name);
        }
    }
    free(out);
    /* Whose images: this recorder's, else the one SoC the archive has. */
    const char *pick = NULL;
    for (int i = 0; i < n && !pick; ++i)
        if (soc && *soc && !strcmp(socs[i], soc)) pick = soc;
    if (!pick) {
        if (!n) {
            snprintf(err, cap, nand ? "a NAND (UBIFS) package: this recorder boots from NOR flash"
                                    : "no firmware in it (no firmware.bin, uImage or rootfs.squashfs)");
            return -1;
        }
        if (soc && *soc) {
            snprintf(err, cap, "the firmware in it is for %.23s: this recorder is an %.23s", socs[0], soc);
            return -1;
        }
        pick = socs[0];
    }
    CP(a->soc, pick);
    int fw = -1, ui = -1, rf = -1;
    for (int i = 0; i < n; ++i) {
        if (strcmp(socs[i], pick)) continue;
        if (kinds[i] == 1) fw = i;
        else if (kinds[i] == 2) ui = i;
        else rf = i;
    }
    int take[2] = { -1, -1 };
    if (fw >= 0) {
        a->combined = 1;
        take[0] = fw;
    } else if (ui >= 0 && rf >= 0) {
        take[0] = ui;
        take[1] = rf;
    } else {
        snprintf(err, cap, "it has %s.%.23s but not %s.%.23s", ui >= 0 ? "uImage" : "rootfs.squashfs", pick,
                 ui >= 0 ? "rootfs.squashfs" : "uImage", pick);
        return -1;
    }
    for (int k = 0; k < 2 && take[k] >= 0; ++k) {
        fw_image_t *im = &a->img[a->n++];
        CP(im->name, names[take[k]]);
        CP(im->member, members[take[k]]);
        im->size = sizes[take[k]];
        if (!a->mtime) a->mtime = mtimes[take[k]];
    }
    /* The checksum files, all in one pass. */
    if (n_md5) {
        char *txt = malloc(2048);
        if (!txt) {
            snprintf(err, cap, "out of memory");
            return -1;
        }
        const char *argv[12] = { "sh", "-c", "a=$1; shift; gzip -dc \"$a\" | tar -xOf - \"$@\"", "sh", p };
        int k = 5;
        for (int i = 0; i < n_md5; ++i) argv[k++] = md5s[i];
        argv[k] = NULL;
        rc = sys_ops()->run(argv, NULL, TAR_TIMEOUT, txt, 2048);
        for (char *l = rc == 0 ? txt : NULL, *nl; l && *l; l = nl) {
            nl = strchr(l, '\n');
            if (nl) *nl++ = 0;
            char hash[64], name[128];
            if (sscanf(l, "%63s %127s", hash, name) != 2 || strlen(hash) != 32) continue;
            const char *m = name[0] == '*' ? name + 1 : name;
            m = member_name(m);
            for (int i = 0; i < a->n; ++i)
                if (!strcmp(a->img[i].name, m))
                    for (int c = 0; c < 33; ++c) a->img[i].md5[c] = (char)tolower((unsigned char)hash[c]);
        }
        free(txt);
    }
    for (int i = 0; i < a->n; ++i)
        if (!a->img[i].md5[0]) {
            snprintf(err, cap, "nothing in it checksums %s (no .md5sum for it)", a->img[i].name);
            return -1;
        }
    return 0;
}

static unsigned be32(const unsigned char *b)
{
    return (unsigned)b[0] << 24 | (unsigned)b[1] << 16 | (unsigned)b[2] << 8 | b[3];
}

/* The first 64 bytes of member `m`: 0, or -1. */
static int member_head(const char *ap, const char *m, unsigned char *hdr)
{
    char out[512];
    if (sys_run(out, sizeof out, TAR_TIMEOUT, "sh", "-c",
                "gzip -dc \"$1\" | tar -xOf - \"$2\" | head -c 64 | od -An -tx1 -v", "sh", ap, m, NULL) != 0)
        return -1;
    int n = 0;
    for (char *s = out; *s && n < 64;) {
        while (*s && !isxdigit((unsigned char)*s)) ++s;
        if (!*s) break;
        unsigned v;
        if (sscanf(s, "%2x", &v) != 1) break;
        hdr[n++] = (unsigned char)v;
        while (isxdigit((unsigned char)*s)) ++s;
    }
    return n == 64 ? 0 : -1;
}

/* ---- a file out of a squashfs, without mounting it ---------------------------------------------
 *
 * The ssr621q's kernel has no loop device, so neither vigild nor
 * sysupgrade (whose own look fails there) can mount the new rootfs to
 * read its build. Its os-release is found by walking the squashfs (v4)
 * instead: the superblock, the root directory, etc, os-release (a
 * symlink followed), and its bytes in a fragment or a data block. Blocks
 * are xz streams (OpenIPC builds squashfs with -comp xz), decompressed
 * one at a time by the system's xzcat (busybox has it); a block stored
 * uncompressed is read as it is. */

#define SQ_META 8192u

typedef struct {
    FILE              *f;
    unsigned long long len;
    int                comp;            /* 4: xz */
    unsigned           block;           /* data block size */
    unsigned long long root, inode_tbl, dir_tbl, frag_tbl;
} sq_t;

typedef struct {
    int                type;            /* 1 dir, 2 file, 3 symlink (extended ones folded in) */
    unsigned           start, offset;   /* dir: listing's block and offset */
    unsigned long long size;            /* dir: listing's size + 3; file: bytes */
    unsigned long long blocks;          /* file: its first data block */
    unsigned           frag, frag_off;  /* file: fragment, 0xFFFFFFFF none */
    unsigned           bsize0;          /* file: the first block's stored size */
    char               target[256];     /* symlink */
} sq_ino_t;

static unsigned long long le(const unsigned char *b, int n)
{
    unsigned long long v = 0;
    for (int i = n - 1; i >= 0; --i) v = v << 8 | b[i];
    return v;
}

static int sq_pread(sq_t *s, unsigned long long at, void *buf, size_t n)
{
    if (at + n > s->len || fseeko(s->f, (off_t)at, SEEK_SET) != 0) return -1;
    return fread(buf, 1, n, s->f) == n ? 0 : -1;
}

/* `n` stored bytes at `at`, decompressed (or not: `raw`) into out. The
 * length, or -1. */
static long sq_block(sq_t *s, unsigned long long at, size_t n, int raw, unsigned char *out, size_t cap)
{
    unsigned char *in = malloc(n ? n : 1);
    if (!in || sq_pread(s, at, in, n) < 0) {
        free(in);
        return -1;
    }
    if (raw) {
        size_t k = n < cap ? n : cap;
        memcpy(out, in, k);
        free(in);
        return (long)k;
    }
    char ip[512], op[512], msg[160];
    sys_path(ip, sizeof ip, FW_DIR "/sq.in");
    sys_path(op, sizeof op, FW_DIR "/sq.out");
    FILE *f = fopen(ip, "wb");
    int ok = f && fwrite(in, 1, n, f) == n;
    if (f && fclose(f) != 0) ok = 0;
    free(in);
    long got = -1;
    if (ok && sys_run(msg, sizeof msg, 30, "sh", "-c", "xzcat \"$1\" > \"$2\"", "sh", ip, op, NULL) == 0) {
        FILE *g = fopen(op, "rb");
        if (g) {
            got = (long)fread(out, 1, cap, g);
            fclose(g);
        }
    }
    unlink(ip);
    unlink(op);
    return got;
}

/* `n` bytes of metadata from the block at `at` (absolute), `off` into its
 * contents, on into the blocks after it. 0, or -1. */
static int sq_meta(sq_t *s, unsigned long long at, unsigned off, unsigned char *out, size_t n)
{
    unsigned char *blk = malloc(SQ_META);
    if (!blk) return -1;
    size_t done = 0;
    int rc = 0;
    while (done < n) {
        unsigned char h[2];
        if (sq_pread(s, at, h, 2) < 0) {
            rc = -1;
            break;
        }
        unsigned hdr = (unsigned)le(h, 2), size = hdr & 0x7FFF;
        long got = sq_block(s, at + 2, size, (hdr & 0x8000) != 0, blk, SQ_META);
        if (got < 0 || off > (unsigned long)got) {
            rc = -1;
            break;
        }
        size_t k = (size_t)got - off < n - done ? (size_t)got - off : n - done;
        memcpy(out + done, blk + off, k);
        done += k;
        off = 0;
        at += 2 + size;
    }
    free(blk);
    return rc;
}

static int sq_inode(sq_t *s, unsigned long long ref, sq_ino_t *ino)
{
    memset(ino, 0, sizeof *ino);
    unsigned char b[64 + 256];
    unsigned long long at = s->inode_tbl + (ref >> 16);
    if (sq_meta(s, at, (unsigned)(ref & 0xFFFF), b, 64) < 0) return -1;
    int t = (int)le(b, 2);
    switch (t) {
    case 1:
        ino->type = 1;
        ino->start = (unsigned)le(b + 16, 4);
        ino->size = le(b + 24, 2);
        ino->offset = (unsigned)le(b + 26, 2);
        return 0;
    case 8:
        ino->type = 1;
        ino->size = le(b + 20, 4);
        ino->start = (unsigned)le(b + 24, 4);
        ino->offset = (unsigned)le(b + 34, 2);
        return 0;
    case 2:
        ino->type = 2;
        ino->blocks = le(b + 16, 4);
        ino->frag = (unsigned)le(b + 20, 4);
        ino->frag_off = (unsigned)le(b + 24, 4);
        ino->size = le(b + 28, 4);
        ino->bsize0 = (unsigned)le(b + 32, 4);
        return 0;
    case 9:
        ino->type = 2;
        ino->blocks = le(b + 16, 8);
        ino->size = le(b + 24, 8);
        ino->frag = (unsigned)le(b + 44, 4);
        ino->frag_off = (unsigned)le(b + 48, 4);
        ino->bsize0 = (unsigned)le(b + 56, 4);
        return 0;
    case 3:
    case 10: {
        unsigned n = (unsigned)le(b + 20, 4);
        if (n >= sizeof ino->target) return -1;
        if (sq_meta(s, at, (unsigned)(ref & 0xFFFF), b, 24 + n) < 0) return -1;
        memcpy(ino->target, b + 24, n);
        ino->target[n] = 0;
        ino->type = 3;
        return 0;
    }
    default: return -1;
    }
}

/* `name` in directory `dir`: its inode reference. */
static int sq_lookup(sq_t *s, const sq_ino_t *dir, const char *name, unsigned long long *ref)
{
    if (dir->type != 1 || dir->size < 3 || dir->size > (1u << 20)) return -1;
    size_t n = (size_t)dir->size - 3;
    unsigned char *b = malloc(n ? n : 1);
    if (!b || sq_meta(s, s->dir_tbl + dir->start, dir->offset, b, n) < 0) {
        free(b);
        return -1;
    }
    size_t want = strlen(name), pos = 0;
    int rc = -1;
    while (rc < 0 && pos + 12 <= n) {
        unsigned count = (unsigned)le(b + pos, 4) + 1, start = (unsigned)le(b + pos + 4, 4);
        pos += 12;
        for (unsigned i = 0; i < count && pos + 8 <= n; ++i) {
            unsigned off = (unsigned)le(b + pos, 2);
            size_t len = (size_t)le(b + pos + 6, 2) + 1;
            if (pos + 8 + len > n) break;
            if (len == want && !memcmp(b + pos + 8, name, len)) {
                *ref = (unsigned long long)start << 16 | off;
                rc = 0;
                break;
            }
            pos += 8 + len;
        }
    }
    free(b);
    return rc;
}

/* The first `cap` - 1 bytes of regular file `f`, NUL-terminated. */
static long sq_file(sq_t *s, const sq_ino_t *f, char *out, size_t cap)
{
    unsigned char *blk = malloc(s->block);
    if (!blk) return -1;
    size_t want = f->size < cap - 1 ? (size_t)f->size : cap - 1;
    long got = -1;
    if (f->frag != 0xFFFFFFFFu && f->size < s->block) {
        unsigned char ptr[8], e[16];
        if (sq_pread(s, s->frag_tbl + (unsigned long long)(f->frag / 512) * 8, ptr, 8) == 0 &&
            sq_meta(s, le(ptr, 8), (f->frag % 512) * 16, e, 16) == 0) {
            unsigned sz = (unsigned)le(e + 8, 4);
            got = sq_block(s, le(e, 8), sz & 0xFFFFFF, (sz & (1u << 24)) != 0, blk, s->block);
            if (got >= 0 && (unsigned long)got >= f->frag_off + want) memmove(blk, blk + f->frag_off, want);
            else got = -1;
        }
    } else {
        got = sq_block(s, f->blocks, f->bsize0 & 0xFFFFFF, (f->bsize0 & (1u << 24)) != 0, blk, s->block);
        if (got >= 0 && (size_t)got < want) got = -1;
    }
    if (got >= 0) {
        memcpy(out, blk, want);
        out[want] = 0;
        got = (long)want;
    }
    free(blk);
    return got;
}

/* The inode at absolute `path` (symlinks followed, a few deep). */
static int sq_path(sq_t *s, const char *path, sq_ino_t *ino, int depth)
{
    char p[256], parent[256] = "";
    snprintf(p, sizeof p, "%s", path);
    if (sq_inode(s, s->root, ino) < 0) return -1;
    for (char *save = NULL, *c = strtok_r(p, "/", &save); c; c = strtok_r(NULL, "/", &save)) {
        unsigned long long ref;
        if (sq_lookup(s, ino, c, &ref) < 0 || sq_inode(s, ref, ino) < 0) return -1;
        if (ino->type == 3) {
            if (depth > 4) return -1;
            char t[512];
            if (ino->target[0] == '/') snprintf(t, sizeof t, "%s", ino->target);
            else snprintf(t, sizeof t, "%s/%s", parent, ino->target);
            char rest[256] = "";
            for (char *r = strtok_r(NULL, "", &save); r; r = NULL) snprintf(rest, sizeof rest, "/%s", r);
            /* "a/../b" in place. */
            char norm[512] = "", part[1024];
            snprintf(part, sizeof part, "%s%s", t, rest);
            for (char *sv = NULL, *q = strtok_r(part, "/", &sv); q; q = strtok_r(NULL, "/", &sv)) {
                if (!strcmp(q, ".")) continue;
                if (!strcmp(q, "..")) {
                    char *sl = strrchr(norm, '/');
                    if (sl) *sl = 0;
                    continue;
                }
                size_t l = strlen(norm);
                snprintf(norm + l, sizeof norm - l, "/%s", q);
            }
            return sq_path(s, norm, ino, depth + 1);
        }
        size_t l = strlen(parent);
        snprintf(parent + l, sizeof parent - l, "/%s", c);
    }
    return 0;
}

/* `path` out of the squashfs image at `img` (under the root), into `out`.
 * Its length, or -1 with `why`. */
long fw_squashfs_read(const char *img, const char *path, char *out, size_t cap, char *why, size_t wcap)
{
    char p[512];
    sq_t s;
    memset(&s, 0, sizeof s);
    s.f = fopen(sys_path(p, sizeof p, img), "rb");
    if (!s.f) {
        snprintf(why, wcap, "cannot open the rootfs");
        return -1;
    }
    struct stat st;
    fstat(fileno(s.f), &st);
    s.len = (unsigned long long)st.st_size;
    unsigned char sb[96];
    long rc = -1;
    if (sq_pread(&s, 0, sb, sizeof sb) < 0 || memcmp(sb, "hsqs", 4) || le(sb + 28, 2) != 4) {
        snprintf(why, wcap, "the rootfs is not a squashfs (version 4)");
    } else {
        s.comp = (int)le(sb + 20, 2);
        s.block = (unsigned)le(sb + 12, 4);
        s.root = le(sb + 32, 8);
        s.inode_tbl = le(sb + 64, 8);
        s.dir_tbl = le(sb + 72, 8);
        s.frag_tbl = le(sb + 80, 8);
        sq_ino_t ino;
        if (s.comp != 4) snprintf(why, wcap, "the rootfs is not xz-compressed: not read before writing");
        else if (s.block < 4096 || s.block > (1u << 20)) snprintf(why, wcap, "the rootfs is damaged");
        else if (sq_path(&s, path, &ino, 0) < 0 || ino.type != 2) snprintf(why, wcap, "the image has no %s", path);
        else if ((rc = sq_file(&s, &ino, out, cap)) < 0) snprintf(why, wcap, "cannot read %s in the image", path);
    }
    fclose(s.f);
    return rc;
}

/* The build in the squashfs: copied out of member `m` from byte `off`
 * into FW_DIR, its os-release read. Fails open into to_note, as
 * sysupgrade's own look does. */
static void peek_rootfs(const char *ap, fw_archive_t *a, const char *m, unsigned long long off,
                        unsigned long long len)
{
    char top[512];
    mkdir(sys_path(top, sizeof top, FW_DIR), 0700);
    long long mem = fw_mem_available(), room = fw_fs_free(FW_DIR);
    /* With room to spare: vigild is still running beside it, and
     * sysupgrade unpacks the whole image again after it. */
    if ((mem >= 0 && (unsigned long long)mem < len + (12ull << 20)) ||
        (room >= 0 && (unsigned long long)room < len + (1ull << 20))) {
        snprintf(a->to_note, sizeof a->to_note, "not enough free memory to look inside before writing");
        return;
    }
    char img[512], out[256];
    sys_path(img, sizeof img, FW_DIR "/peek.squashfs");
    char offs[24];
    snprintf(offs, sizeof offs, "%llu", off + 1);
    int rc = sys_run(out, sizeof out, TAR_TIMEOUT, "sh", "-c",
                     "gzip -dc \"$1\" | tar -xOf - \"$2\" | tail -c +\"$3\" > \"$4\"", "sh", ap, m, offs, img, NULL);
    char buf[2048], why[96];
    if (rc != 0) snprintf(a->to_note, sizeof a->to_note, "could not copy the rootfs out to look at it");
    else if (fw_squashfs_read(FW_DIR "/peek.squashfs", "/etc/os-release", buf, sizeof buf, why, sizeof why) < 0)
        snprintf(a->to_note, sizeof a->to_note, "%s", why);
    else if (fw_release_parse(buf, &a->to) < 0) snprintf(a->to_note, sizeof a->to_note, "the image carries no build ID");
    unlink(img);
}

int fw_archive_check(const char *path, fw_archive_t *a, char *err, size_t cap)
{
    err[0] = 0;
    memset(&a->to, 0, sizeof a->to);
    a->to_note[0] = a->kernel[0] = 0;
    a->kernel_time = 0;
    char ap[512];
    sys_path(ap, sizeof ap, path);
    for (int i = 0; i < a->n; ++i) {
        char out[256];
        if (sys_run(out, sizeof out, TAR_TIMEOUT, "sh", "-c", "gzip -dc \"$1\" | tar -xOf - \"$2\" | md5sum", "sh",
                    ap, a->img[i].member, NULL) != 0) {
            snprintf(err, cap, "cannot read %s out of the archive", a->img[i].name);
            return -1;
        }
        if (strncmp(out, a->img[i].md5, 32) || strlen(out) < 32) {
            snprintf(err, cap, "%s does not match its checksum: the archive is damaged", a->img[i].name);
            return -1;
        }
    }
    /* The kernel: a uImage's header says what it is and when it was made. */
    unsigned char h[64];
    if (member_head(ap, a->img[0].member, h) < 0) {
        snprintf(err, cap, "cannot read %s's header", a->img[0].name);
        return -1;
    }
    unsigned long long sq_off = 0, sq_len = 0;
    const char *sq = a->combined ? a->img[0].member : a->img[1].member;
    if (be32(h) == 0x27051956u) {
        a->kernel_time = be32(h + 8);
        memcpy(a->kernel, h + 32, 32);
        a->kernel[32] = 0;
        const char *dash = strrchr(a->kernel, '-');
        if (dash && strcmp(dash + 1, a->soc) && strstr(a->kernel, "Linux")) {
            snprintf(err, cap, "its kernel is built for %.23s, not %.23s", dash + 1, a->soc);
            return -1;
        }
        if (a->combined) {
            unsigned long long blocks = (64ull + be32(h + 12) + 65535) / 65536;
            sq_off = blocks * 65536;
            if (sq_off >= a->img[0].size) {
                snprintf(err, cap, "%s is not a kernel followed by a rootfs", a->img[0].name);
                return -1;
            }
            sq_len = a->img[0].size - sq_off;
        }
    } else if (be32(h) == 0xd00dfeedu) {
        snprintf(a->kernel, sizeof a->kernel, "FIT image");
        if (a->combined) {
            snprintf(a->to_note, sizeof a->to_note, "a FIT image: its rootfs is not looked at before writing");
            return 0;
        }
    } else {
        snprintf(err, cap, "%s does not start with a kernel", a->img[0].name);
        return -1;
    }
    if (!a->combined) sq_len = a->img[1].size;
    peek_rootfs(ap, a, sq, sq_off, sq_len);
    return 0;
}

/* ---- archives on disks ------------------------------------------------------------------------ */

/* The SoC a release archive's name is for, or -1 when the name is not
 * one: openipc.<soc>-nor-lite[-split].tgz, <soc>_<variant>_<device>-nor.tgz. */
static int archive_soc(const char *name, char *soc, size_t cap)
{
    const char *s = name, *end;
    if (!strncmp(name, "openipc.", 8)) {
        s = name + 8;
        end = strchr(s, '-');
    } else {
        end = strchr(name, '_');
    }
    if (!end || end == s || (size_t)(end - s) >= cap) return -1;
    for (const char *c = s; c < end; ++c)
        if (!isalnum((unsigned char)*c)) return -1;
    memcpy(soc, s, (size_t)(end - s));
    soc[end - s] = 0;
    return 0;
}

static void scan_dir(const char *rel, int depth, const char *soc, fw_file_t *out, int max, int *n, int *others)
{
    char p[512];
    DIR *d = opendir(sys_path(p, sizeof p, rel));
    if (!d) return;
    int seen = 0;
    for (struct dirent *e; (e = readdir(d)) && seen < 1024; ++seen) {
        if (e->d_name[0] == '.') continue;
        char child[512], full[600];
        snprintf(child, sizeof child, "%s/%s", rel, e->d_name);
        struct stat st;
        if (lstat(sys_path(full, sizeof full, child), &st) < 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth < 1) scan_dir(child, depth + 1, soc, out, max, n, others);
            continue;
        }
        size_t l = strlen(e->d_name);
        if (!S_ISREG(st.st_mode) || l < 5 || strcasecmp(e->d_name + l - 4, ".tgz")) continue;
        char s[24];
        if (archive_soc(e->d_name, s, sizeof s) < 0 || strlen(child) >= sizeof out[0].path) {
            ++*others;
            continue;
        }
        if (*n >= max) continue;
        fw_file_t *f = &out[(*n)++];
        CP(f->path, child);
        f->size = (unsigned long long)st.st_size;
        f->mtime = (long long)st.st_mtime;
        CP(f->soc, s);
        f->ours = soc && !strcmp(s, soc);
    }
    closedir(d);
}

static int file_order(const void *a, const void *b)
{
    const fw_file_t *x = a, *y = b;
    if (x->ours != y->ours) return y->ours - x->ours;
    return x->mtime < y->mtime ? 1 : x->mtime > y->mtime ? -1 : strcmp(x->path, y->path);
}

int fw_find_archives(const char *soc, fw_file_t *out, int max, int *others)
{
    int n = 0, o = 0;
    char p[512];
    DIR *d = opendir(sys_path(p, sizeof p, "/mnt"));
    if (d) {
        for (struct dirent *e; (e = readdir(d));) {
            if (e->d_name[0] == '.') continue;
            char rel[300], full[600];
            snprintf(rel, sizeof rel, "/mnt/%s", e->d_name);
            struct stat st;
            if (lstat(sys_path(full, sizeof full, rel), &st) == 0 && S_ISDIR(st.st_mode))
                scan_dir(rel, 0, soc, out, max, &n, &o);
        }
        closedir(d);
    }
    if (n > 1) qsort(out, (size_t)n, sizeof *out, file_order);
    if (others) *others = o;
    return n;
}

/* ---- sysupgrade's progress --------------------------------------------------------------- */

const char *fw_su_stage_name(int stage)
{
    static const char *const N[] = { "starting", "starting", "stopping services", "downloading", "unpacking",
                                     "checking", "checking", "moving into RAM", "writing the kernel",
                                     "writing the rootfs", "writing the firmware", "writing the settings",
                                     "written", "rebooting" };
    return stage >= 0 && stage <= FW_SU_REBOOT ? N[stage] : "";
}

static int starts(const char *s, const char *p) { return !strncmp(s, p, strlen(p)); }

static void reach(fw_su_t *p, int stage, int pct, const char *text)
{
    if (stage > p->stage) p->stage = stage;
    if (pct > p->percent) p->percent = pct;
    if (text) CP(p->text, text);
}

/* The "(NN%)" of flashcp's lines, or ubiupdatevol's "Written: NN%". */
static int line_pct(const char *s)
{
    const char *q = strstr(s, "Written: ");
    if (q) return atoi(q + 9);
    q = strrchr(s, '(');
    if (q && isdigit((unsigned char)q[1]) && strchr(q, '%')) return atoi(q + 1);
    return -1;
}

static void su_segment(fw_su_t *p, char *s)
{
    while (*s == ' ' || *s == '\t') ++s;
    sys_trim(s);
    if (!*s) return;
    CP(p->last, s);
    size_t n = strlen(s);
    if (n > 9 && ends_with(s, "Aborting.")) {
        p->failed = 1;
        s[n - 9] = 0;
        sys_trim(s);
        CP(p->error, s);
        CP(p->text, s);
        return;
    }
    if (starts(s, "Another sysupgrade process is already running") || starts(s, "Unknown option")) {
        p->failed = 1;
        CP(p->error, s);
        return;
    }
    if (starts(s, "OpenIPC System Updater")) reach(p, FW_SU_START, 2, s);
    else if (starts(s, "Stop services, sync files")) reach(p, FW_SU_SERVICES, 8, "stopping services");
    else if (starts(s, "Download from ")) reach(p, FW_SU_DOWNLOAD, 10, s);
    else if (!strcmp(s, "Firmware")) reach(p, FW_SU_UNPACK, 15, "unpacking the firmware");
    else if (starts(s, "Local archive unpacked") || starts(s, "Received and unpacked")) reach(p, FW_SU_UNPACK, 30, s);
    else if (starts(s, "UPDATING:")) reach(p, FW_SU_TRANSITION, 40, s);
    else if (starts(s, "TO:")) {
        const char *t = s + 3;
        while (*t == ' ') ++t;
        CP(p->to, t);
        reach(p, FW_SU_TRANSITION, 45, NULL);
    } else if (starts(s, "Protected: flashing continues")) reach(p, FW_SU_TRANSITION, 48, NULL);
    else if (starts(s, "Moving the flash phase into RAM")) reach(p, FW_SU_PIVOT, 50, "moving into RAM");
    else if (starts(s, "Handing PID 1 over")) reach(p, FW_SU_PIVOT, 52, s);
    else if (starts(s, "Flashing from RAM") || starts(s, "Flashing in place")) reach(p, FW_SU_PIVOT, 55, s);
    else if (!strcmp(s, "Kernel")) reach(p, FW_SU_KERNEL, 58, "writing the kernel");
    else if (starts(s, "Kernel updated to")) reach(p, FW_SU_KERNEL, 75, s);
    else if (!strcmp(s, "RootFS")) reach(p, FW_SU_ROOTFS, 76, "writing the rootfs");
    else if (starts(s, "RootFS updated to")) reach(p, FW_SU_WRITTEN, 95, s);
    else if (starts(s, "Firmware (split NOR image)")) reach(p, FW_SU_FIRMWARE, 58, "writing the firmware");
    else if (starts(s, "Writing ") && strstr(s, " at 0x")) {
        p->wrote = 1;
        reach(p, FW_SU_FIRMWARE, 60, s);
    } else if (starts(s, "Settings staged at")) reach(p, FW_SU_SETTINGS, 92, s);
    else if (starts(s, "Firmware updated")) reach(p, FW_SU_WRITTEN, 95, s);
    else if (starts(s, "Unconditional reboot")) reach(p, FW_SU_REBOOT, 100, "rebooting");
    else if (starts(s, "Erasing blocks:") || starts(s, "Writing data:") || starts(s, "Verifying data:") ||
             starts(s, "Written: ")) {
        int w = line_pct(s);
        if (w < 0 || w > 100) return;
        p->wrote = 1;
        p->write_pct = w;
        /* flashcp's three passes, one third each, so the bar never goes back. */
        int part = starts(s, "Erasing") ? 0 : starts(s, "Writing") ? 1 : starts(s, "Verifying") ? 2 : -1;
        int f = part < 0 ? w : (part * 100 + w) / 3;
        if (p->stage == FW_SU_KERNEL) reach(p, FW_SU_KERNEL, 58 + f * 17 / 100, NULL);
        else if (p->stage == FW_SU_ROOTFS) reach(p, FW_SU_ROOTFS, 76 + f * 19 / 100, NULL);
        else if (p->stage == FW_SU_FIRMWARE) reach(p, FW_SU_FIRMWARE, 60 + f * 32 / 100, NULL);
    }
}

void fw_su_line(fw_su_t *p, const char *line)
{
    char buf[512];
    size_t o = 0;
    /* Colour codes out (ESC [ ... letter). */
    for (const char *s = line; *s && o + 1 < sizeof buf; ++s) {
        if (*s == '\033') {
            if (s[1] == '[') {
                s += 2;
                while (*s && !isalpha((unsigned char)*s)) ++s;
                if (!*s) break;
            }
            continue;
        }
        if (*s == '\n') continue;
        buf[o++] = *s;
    }
    buf[o] = 0;
    /* flashcp rewrites its line with \r: each part is a line of its own. */
    for (char *seg = buf, *cr; seg; seg = cr) {
        cr = strchr(seg, '\r');
        if (cr) *cr++ = 0;
        su_segment(p, seg);
    }
}

void fw_su_log(const char *path, fw_su_t *p)
{
    char fp[512];
    FILE *f = fopen(sys_path(fp, sizeof fp, path), "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) fw_su_line(p, line);
    fclose(f);
}

/* ---- the system ------------------------------------------------------------------------------------ */

long long fw_mem_available(void)
{
    char buf[4096];
    if (sys_read("/proc/meminfo", buf, sizeof buf) < 0) return -1;
    const char *m = strstr(buf, "MemAvailable:");
    return m ? strtoll(m + 13, NULL, 10) * 1024 : -1;
}

long long fw_self_rss(void)
{
    char buf[4096];
    if (sys_read("/proc/self/status", buf, sizeof buf) < 0) return -1;
    const char *m = strstr(buf, "VmRSS:");
    return m ? strtoll(m + 6, NULL, 10) * 1024 : -1;
}

/* What sysupgrade needs in RAM besides the image it unpacks: its RAM
 * root (about 1.5 MB, a tmpfs capped at 8 MB) and the 2 MB it keeps free
 * for what still runs from the old root. */
#define FW_RAM_ROOM (8ull << 20)

int fw_dl_place(unsigned long long size, long long disk_free, long long tmp_free, long long mem_avail,
                long long self_rss, int knows_vigil, int *on_disk, char *err, size_t cap)
{
    *on_disk = disk_free >= 0 && (unsigned long long)disk_free >= size + FW_DISK_SPARE;
    /* the image unpacked (about the archive's size), the archive too when it is in /tmp */
    unsigned long long need = size * (*on_disk ? 1 : 2) + FW_RAM_ROOM;
    long long room = mem_avail;
    if (room >= 0 && knows_vigil && self_rss > 0) room += self_rss;
    if (room >= 0 && (unsigned long long)room < need) {
        snprintf(err, cap,
                 "not enough memory: the upgrade needs %llu MB of RAM (%s and sysupgrade's work), %lld MB can be "
                 "had%s",
                 (need + (1 << 20) - 1) >> 20, *on_disk ? "the unpacked image" : "the archive in /tmp, its unpacked image",
                 room >> 20,
                 *on_disk ? "" : disk_free >= 0 ? "; the recording disk has no room for the archive"
                                                : "; with a recording disk the archive would go there instead of RAM");
        return 0;
    }
    if (!*on_disk && tmp_free >= 0 && (unsigned long long)tmp_free < size + (1ull << 20)) {
        snprintf(err, cap, "/tmp has room for %lld MB, the archive is %llu MB", tmp_free >> 20,
                 (size + (1 << 20) - 1) >> 20);
        return 0;
    }
    return 1;
}

long long fw_fs_free(const char *dir)
{
    char p[512];
    struct statvfs v;
    if (statvfs(sys_path(p, sizeof p, dir), &v) < 0) return -1;
    return (long long)v.f_bavail * (long long)v.f_frsize;
}

int fw_lock_pid(void)
{
    char b[32];
    if (sys_read(FW_LOCK, b, sizeof b) <= 0) return 0;
    int pid = atoi(b);
    if (pid <= 0) return 0;
    return kill(pid, 0) == 0 || errno == EPERM ? pid : 0;
}

int fw_history(fw_hist_t *out, int max)
{
    char *buf = malloc(8192);
    if (!buf) return 0;
    int n = 0;
    if (sys_read(FW_HISTORY, buf, 8192) > 0) {
        /* Oldest first in the file: the last `max` lines, reversed. */
        fw_hist_t all[64];
        int k = 0;
        for (char *l = buf, *nl; l && *l; l = nl) {
            nl = strchr(l, '\n');
            if (nl) *nl++ = 0;
            fw_hist_t h;
            memset(&h, 0, sizeof h);
            if (sscanf(l, "%23s %63s %95s %7s", h.when, h.from, h.to, h.door) < 3) continue;
            if (k == 64) {
                memmove(all, all + 1, sizeof all - sizeof all[0]);
                --k;
            }
            all[k++] = h;
        }
        for (int i = k - 1; i >= 0 && n < max; --i) out[n++] = all[i];
    }
    free(buf);
    return n;
}
