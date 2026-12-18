/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mgmt_models.c — the plate model sets' catalogue and downloads (mgmt_models.h). */
#define _GNU_SOURCE
#include "mgmt_models.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

#include <mbedtls/sha256.h>
#include <mbedtls/version.h>

/* mbedTLS 2 (Debian's and Ubuntu's 2.28, CI's) returns the steps' results
 * from the _ret functions, the plain ones void; 3 renamed _ret to plain. */
#if MBEDTLS_VERSION_MAJOR < 3
#define sha256_starts mbedtls_sha256_starts_ret
#define sha256_update mbedtls_sha256_update_ret
#define sha256_finish mbedtls_sha256_finish_ret
#else
#define sha256_starts mbedtls_sha256_starts
#define sha256_update mbedtls_sha256_update
#define sha256_finish mbedtls_sha256_finish
#endif

#include "cJSON.h"
#include "config.h"
#include "log.h"
#include "logs.h"
#include "sys.h"
#include "vg_thread.h"


/* The catalogue's documents and curl's words go to a directory of vigild's
 * own in RAM, not the models directory: made with mkdtemp (0700, a name no
 * one else knows beforehand), so no other user of the system can have put
 * a link where curl writes. Each worker has its own curl log. */
#define TMP_TEMPLATE "/tmp/vigil-models-XXXXXX"
#define CHECK_LOG    "check.log"
#define DL_LOG       "download.log"
#define REL_FILE     "releases.json"
#define MAN_FILE     "manifest.json"
#define RELEASES     8
#define ROOM_SPARE   (1ull << 20)   /* left free on the disk past the set */

static pthread_mutex_t      L = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t       C = PTHREAD_COND_INITIALIZER;
static mgmt_models_status_t g_st;
static int                  g_cancel, g_stop, g_threads;
static int                  g_owned;                /* a download or a removal changes the directory */
static models_set_t         g_job;                  /* the offer being downloaded */
static int                  g_use;
static char                 g_tmp[sizeof TMP_TEMPLATE];  /* under sys_path's root; "" not made yet */

const char *mgmt_models_state_name(mm_state_t s)
{
    static const char *const n[] = { "idle", "downloading", "done", "failed", "cancelled" };
    return (unsigned)s <= MM_CANCELLED ? n[s] : "idle";
}

void mgmt_models_status(mgmt_models_status_t *st)
{
    pthread_mutex_lock(&L);
    *st = g_st;
    pthread_mutex_unlock(&L);
}

void mgmt_models_face_why(const char *hal_why, char *out, size_t cap)
{
    char p[MODELS_PATH + MODELS_FILE], tag[32];
    int installed = models_path(MODELS_FACE, p, sizeof p) == 0;
    pthread_mutex_lock(&L);
    int checked = g_st.checked && !g_st.check_error[0];
    snprintf(tag, sizeof tag, "%s", g_st.face_tag);
    pthread_mutex_unlock(&L);
    models_face_why(installed, hal_why, checked, tag, out, cap);
}

static const char *api_base(void)
{
    const char *e = getenv("VIGIL_MODELS_API");
    return e && *e ? e : "https://api.github.com";
}

/* TLS only, as the firmware's downloads; the tests' server is plain. */
static const char *protos(void) { return getenv("VIGIL_MODELS_API") ? "=https,http,file" : "=https"; }

static int thread(void *(*fn)(void *))
{
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    int rc = pthread_create(&th, &at, fn, NULL);
    pthread_attr_destroy(&at);
    return rc;
}

/* The private directory (TMP_TEMPLATE), made once and again when it went
 * (a /tmp cleaned): `name` in it into `rel` (under the root, as spawn and
 * sys_read take it). 0, or -1. */
static int tmp_file(const char *name, char *rel, size_t cap)
{
    char abs[512];
    struct stat st;
    int rc = 0;
    pthread_mutex_lock(&L);
    if (!g_tmp[0] || lstat(sys_path(abs, sizeof abs, g_tmp), &st) < 0 || !S_ISDIR(st.st_mode) ||
        st.st_uid != geteuid() || (st.st_mode & 077)) {
        char t[sizeof TMP_TEMPLATE] = TMP_TEMPLATE;
        sys_path(abs, sizeof abs, t);
        size_t n = strlen(abs);
        if (n < 6 || !mkdtemp(abs)) {
            rc = -1;
        } else {
            memcpy(t + sizeof t - 7, abs + n - 6, 6);
            memcpy(g_tmp, t, sizeof t);
        }
    }
    if (rc == 0) snprintf(rel, cap, "%s/%s", g_tmp, name);
    pthread_mutex_unlock(&L);
    return rc;
}

/* Run argv to its end, its output into `log`; `tick` every 100 ms. Stopped
 * when vigild stops, and by Cancel when `cancellable` (the download's, not
 * a check's). `keep`: an fd the child inherits (curl's output), made
 * close-on-exec once it has. Its exit status; -2 when stopped (killed);
 * -1 when it could not start. */
static int watch(const char *const *argv, const char *log, int cancellable, int keep, void (*tick)(void))
{
    pid_t pid = sys_ops()->spawn(argv, log);
    if (keep >= 0) fcntl(keep, F_SETFD, FD_CLOEXEC);
    if (pid < 0) return -1;
    int status = 0, killed = 0;
    for (;;) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid || (w < 0 && errno != EINTR)) break;
        pthread_mutex_lock(&L);
        int stop = g_stop || (cancellable && g_cancel);
        pthread_mutex_unlock(&L);
        if (stop && !killed) {
            kill(-pid, SIGTERM);
            kill(pid, SIGTERM);
            killed = 1;
        }
        if (tick) tick();
        usleep(100 * 1000);
    }
    if (killed) return -2;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
}

/* curl's failure in words, with what it wrote to `log`. */
static void curl_error(int rc, const char *log, char *err, size_t cap)
{
    char said[200] = "";
    if (sys_read(log, said, sizeof said) > 0) {
        said[strcspn(said, "\n")] = 0;
        sys_trim(said);
    }
    const char *w = rc == -1 ? "cannot run curl"
                  : rc == 6 ? "cannot resolve the server's name (DNS)"
                  : rc == 7 ? "cannot connect to the server"
                  : rc == 28 ? "the server did not answer in time"
                  : rc == 22 ? "the server answered with an error"
                  : rc == 23 ? "cannot write the file (disk full or read-only?)"
                  : rc == 35 ? "the secure connection failed"
                  : rc == 60 ? "the server's certificate could not be verified: is the clock right?"
                  : rc == 63 ? "the server sends more than the release says"
                  : rc == 127 ? "this firmware has no curl"
                  : NULL;
    if (w && said[0]) snprintf(err, cap, "%s (%.120s)", w, said);
    else if (w) snprintf(err, cap, "%s", w);
    else if (said[0]) snprintf(err, cap, "%.180s", said);
    else snprintf(err, cap, "curl failed (status %d)", rc);
}

/* `url` into `rel` (a small document in the private directory). 0, or -1
 * with `err`. */
static int fetch_small(const char *url, const char *rel, const char *log, char *err, size_t cap)
{
    char abs[512];
    sys_path(abs, sizeof abs, rel);
    const char *argv[] = { "curl", "-s", "-S", "-f", "-L", "--proto", protos(), "--proto-redir", "=https",
                           "--connect-timeout", "20", "-m", "90", "--max-filesize", "4194304",
                           "-H", "Accept: application/vnd.github+json", "-o", abs, url, NULL };
    int rc = watch(argv, log, 0, -1, NULL);
    if (rc == 0) return 0;
    if (rc == -2) snprintf(err, cap, "cancelled");
    else curl_error(rc, log, err, cap);
    unlink(abs);
    return -1;
}

static char *slurp(const char *rel, size_t *len)
{
    char abs[512];
    FILE *f = fopen(sys_path(abs, sizeof abs, rel), "rb");
    if (!f) return NULL;
    struct stat st;
    char *b = NULL;
    if (fstat(fileno(f), &st) == 0 && st.st_size > 0 && st.st_size < (8 << 20)) {
        b = malloc((size_t)st.st_size + 1);
        if (b && fread(b, 1, (size_t)st.st_size, f) != (size_t)st.st_size) {
            free(b);
            b = NULL;
        }
        if (b) {
            b[st.st_size] = 0;
            *len = (size_t)st.st_size;
        }
    }
    fclose(f);
    unlink(abs);
    return b;
}

static int sha256_buf(const void *b, size_t n, char out[65])
{
    mbedtls_sha256_context c;
    unsigned char h[32];
    mbedtls_sha256_init(&c);
    int rc = sha256_starts(&c, 0);
    if (!rc) rc = sha256_update(&c, b, n);
    if (!rc) rc = sha256_finish(&c, h);
    mbedtls_sha256_free(&c);
    if (rc) return -1;
    for (int i = 0; i < 32; ++i) snprintf(out + 2 * i, 3, "%02x", h[i]);
    return 0;
}

/* ---- the catalogue -------------------------------------------------------------------------- */

/* Where master's files are read from: raw.githubusercontent.com, or the
 * tests' server (VIGIL_MODELS_RAW, else VIGIL_MODELS_API's /raw/). */
static const char *raw_base(char *buf, size_t cap)
{
    const char *e = getenv("VIGIL_MODELS_RAW");
    if (e && *e) return e;
    const char *a = getenv("VIGIL_MODELS_API");
    if (a && *a) {
        snprintf(buf, cap, "%s/raw/" MODELS_REPO "/" MODELS_MASTER, a);
        return buf;
    }
    return "https://raw.githubusercontent.com/" MODELS_REPO "/" MODELS_MASTER;
}

/* Asset k of `r`, a small document, into a malloc'd text (*len): checked
 * against its sha256 where the release gives one (a manifest decides a
 * set's files and some of their hashes). NULL with `err` ("cancelled":
 * stop looking). */
static char *fetch_doc(const models_release_t *r, int k, const char *man, const char *log, size_t *len, char *err,
                       size_t cap)
{
    err[0] = 0;
    if (k < 0 || r->a[k].size > (256u << 10)) {
        snprintf(err, cap, "too large");
        return NULL;
    }
    if (fetch_small(r->a[k].url, man, log, err, cap) < 0) return NULL;
    char *m = slurp(man, len), sha[65];
    if (m && r->a[k].sha256[0] && (sha256_buf(m, *len, sha) < 0 || strcmp(sha, r->a[k].sha256))) {
        snprintf(err, cap, "not the release's sha256, left out");
        free(m);
        return NULL;
    }
    if (!m) snprintf(err, cap, "empty");
    return m;
}

/* An offer named `name` there already. */
static int offered(const models_set_t *o, int n, const char *name)
{
    for (int i = 0; i < n; ++i)
        if (!strcmp(o[i].name, name)) return 1;
    return 0;
}

/* The plate sets of release `r` not offered yet, into offers[*n..]. -1
 * when cancelled. */
static int plate_offers(const models_release_t *r, const char *man, const char *log, models_set_t *offers, int *n)
{
    int idx[8], nc = models_manifest_candidates(r, idx, 8);
    /* the last two places are the face networks' */
    for (int k = 0; k < nc && *n < MODELS_OFFERS - 2; ++k) {
        if (!strcmp(r->a[idx[k]].name, "manifests.json")) continue;     /* master's list of every model */
        /* a release's manifest is taken only as its digest has it; master's
         * (no digest without a SHA256SUMS) comes over TLS from the same
         * tree, and each file it names still needs a sha256 to be offered */
        if (!r->a[idx[k]].sha256[0] && !r->unreleased) continue;
        char e2[200];
        size_t len = 0;
        char *m = fetch_doc(r, idx[k], man, log, &len, e2, sizeof e2);
        if (!m) {
            if (!strcmp(e2, "cancelled")) return -1;
            vg_log("models: %s %s: %s", r->tag, r->a[idx[k]].name, e2);
            continue;
        }
        models_set_t *o = &offers[*n];
        /* master's: only a set no release has */
        if (models_offer_from(r, idx[k], m, len, o) == 0 && (!r->unreleased || !offered(offers, *n, o->name))) {
            o->unreleased = r->unreleased;
            ++*n;
        }
        free(m);
    }
    return 0;
}

/* Face network `file`'s offer from `r`, its manifest fetched where the
 * file's sha256 has to come from it. 1 offered, 0 not, -1 cancelled. */
static int face_offer(const models_release_t *r, const char *file, const char *man, const char *log,
                      models_set_t *o)
{
    int k = models_release_asset(r, file);
    if (k < 0) return 0;
    char j[MODELS_FILE + 8], e2[200];
    snprintf(j, sizeof j, "%.*s.json", (int)(strlen(file) - 5), file);
    char *m = NULL;
    size_t len = 0;
    int jk = models_release_asset(r, j);
    if (!r->a[k].sha256[0] && jk >= 0) {
        m = fetch_doc(r, jk, man, log, &len, e2, sizeof e2);
        if (!m && !strcmp(e2, "cancelled")) return -1;
        if (!m) vg_log("models: %s %s: %s", r->tag, j, e2);
    }
    int rc = models_face_offer(r, file, m, len, o) == 0;
    free(m);
    if (!rc) vg_log("models: %s %s: no sha256 to check it against, not offered", r->tag, file);
    return rc;
}

/* The catalogue into *n offers (the plate sets, then the face networks),
 * and where the face model is offered into face_tag (a release's tag,
 * MODELS_MASTER, "" none). 0, or -1 with `err`. */
static int catalogue(models_set_t *offers, int *n, char face_tag[32], char *err, size_t cap)
{
    *n = 0;
    face_tag[0] = 0;
    char log[96], rel[96], man[96];
    if (tmp_file(CHECK_LOG, log, sizeof log) < 0 || tmp_file(REL_FILE, rel, sizeof rel) < 0 ||
        tmp_file(MAN_FILE, man, sizeof man) < 0) {
        snprintf(err, cap, "cannot make a directory in /tmp");
        return -1;
    }
    if (!sys_have("curl")) {
        snprintf(err, cap, "this firmware has no curl to fetch the catalogue with");
        return -1;
    }
    char url[300];
    snprintf(url, sizeof url, "%s/repos/" MODELS_REPO "/releases?per_page=%d", api_base(), RELEASES);
    if (fetch_small(url, rel, log, err, cap) < 0) return -1;
    size_t len = 0;
    char *t = slurp(rel, &len);
    /* the releases, and master's tree after them as one more */
    models_release_t *r = calloc(RELEASES + 1, sizeof *r);
    int nr = t && r ? models_releases_parse(t, len, r, RELEASES) : -1;
    free(t);
    if (nr < 0) {
        free(r);
        snprintf(err, cap, "the releases' list is not what GitHub sends");
        return -1;
    }
    static const char *const faces[] = { MODELS_FACE, MODELS_FACE_EMB };
    models_set_t face[2];
    int have_face[2] = { 0, 0 }, rc = 0;
    for (int i = 0; i < nr && rc == 0; ++i) rc = plate_offers(&r[i], man, log, offers, n);
    for (int f = 0; f < 2 && rc == 0; ++f)
        for (int i = 0; i < nr && !have_face[f] && rc == 0; ++i) {
            int got = face_offer(&r[i], faces[f], man, log, &face[f]);
            if (got < 0) rc = -1;
            have_face[f] = got > 0;
            if (got > 0 && f == 0) snprintf(face_tag, 32, "%s", r[i].tag);
        }
    /* Master: what no release has yet (the face networks were merged
     * before a release was made). Its tree is one more document; a failure
     * to read it leaves the releases' catalogue as it is. */
    models_release_t *m = &r[nr];
    char rb[300];
    snprintf(url, sizeof url, "%s/repos/" MODELS_REPO "/git/trees/" MODELS_MASTER "?recursive=1", api_base());
    char e2[200];
    if (rc == 0 && fetch_small(url, rel, log, e2, sizeof e2) == 0) {
        t = slurp(rel, &len);
        int na = t ? models_tree_parse(t, len, raw_base(rb, sizeof rb), m) : -1;
        free(t);
        if (na < 0) vg_log("models: master's tree is not what GitHub sends");
        /* the hashes: master's SHA256SUMS, else its list of models */
        static const char *const docs[] = { "SHA256SUMS", "manifests.json" };
        for (int d = 0; na > 0 && d < 2; ++d) {
            int k = models_release_asset(m, docs[d]);
            char *x = k >= 0 ? fetch_doc(m, k, man, log, &len, e2, sizeof e2) : NULL;
            if (x && d == 0) models_sums_apply(m, x, len);
            else if (x) models_manifests_apply(m, x, len);
            free(x);
        }
        if (na > 0 && plate_offers(m, man, log, offers, n) < 0) rc = -1;
        for (int f = 0; na > 0 && f < 2 && rc == 0; ++f) {
            if (have_face[f]) continue;
            int got = face_offer(m, faces[f], man, log, &face[f]);
            if (got < 0) rc = -1;
            have_face[f] = got > 0;
            if (got > 0 && f == 0) snprintf(face_tag, 32, MODELS_MASTER);
        }
    } else if (rc == 0) {
        vg_log("models: master's tree: %s", e2);
    }
    for (int f = 0; f < 2; ++f)
        if (have_face[f] && *n < MODELS_OFFERS) offers[(*n)++] = face[f];
    free(r);
    if (rc < 0) {
        snprintf(err, cap, "cancelled");
        return -1;
    }
    return 0;
}

static void *check_main(void *arg)
{
    vg_thread_name("models-check");
    (void)arg;
    models_set_t *o = calloc(MODELS_OFFERS, sizeof *o);
    char err[200] = "", face[32] = "";
    int n = 0, rc = o ? catalogue(o, &n, face, err, sizeof err) : -1;
    if (!o) snprintf(err, sizeof err, "out of memory");
    pthread_mutex_lock(&L);
    g_st.checking = 0;
    g_st.checked = time(NULL);
    snprintf(g_st.check_error, sizeof g_st.check_error, "%s", rc < 0 ? err : "");
    if (rc == 0) {
        g_st.n_offers = n;
        memcpy(g_st.offers, o, sizeof *o * (size_t)n);
        snprintf(g_st.face_tag, sizeof g_st.face_tag, "%s", face);
    }
    --g_threads;
    pthread_cond_broadcast(&C);
    pthread_mutex_unlock(&L);
    if (rc == 0)
        vg_log("models: %d offer(s) in %s's releases and master; the face model: %s", n, MODELS_REPO,
               face[0] ? face : "in neither");
    else vg_log("models: the catalogue: %s", err);
    free(o);
    return NULL;
}

int mgmt_models_check(char *err, size_t cap)
{
    err[0] = 0;
    pthread_mutex_lock(&L);
    if (g_st.checking) {
        pthread_mutex_unlock(&L);
        return 0;
    }
    if (g_stop) {
        pthread_mutex_unlock(&L);
        snprintf(err, cap, "stopping");
        return -1;
    }
    g_st.checking = 1;
    ++g_threads;
    pthread_mutex_unlock(&L);
    if (thread(check_main) != 0) {
        pthread_mutex_lock(&L);
        g_st.checking = 0;
        --g_threads;
        pthread_mutex_unlock(&L);
        snprintf(err, cap, "cannot start the check");
        return -1;
    }
    return 0;
}

/* ---- the download ------------------------------------------------------------------------------- */

/* The models directory may be a share others write too: a file vigild
 * reads, writes or renames there is opened without following a link and
 * looked at through its descriptor, so no name put there (a link to a
 * file of the recorder's) makes vigild touch anything else. */

static int sha256_fd(int fd, char out[65])
{
    if (lseek(fd, 0, SEEK_SET) < 0) return -1;
    mbedtls_sha256_context c;
    mbedtls_sha256_init(&c);
    unsigned char buf[16384], h[32];
    ssize_t n;
    int rc = sha256_starts(&c, 0);
    while (!rc && (n = read(fd, buf, sizeof buf)) != 0) {
        if (n < 0) {
            if (errno == EINTR) continue;
            rc = -1;
            break;
        }
        rc = sha256_update(&c, buf, (size_t)n);
    }
    if (!rc) rc = sha256_finish(&c, h);
    mbedtls_sha256_free(&c);
    if (rc) return -1;
    for (int i = 0; i < 32; ++i) snprintf(out + 2 * i, 3, "%02x", h[i]);
    return 0;
}

static unsigned long long fd_size(int fd)
{
    struct stat st;
    return fd >= 0 && fstat(fd, &st) == 0 ? (unsigned long long)st.st_size : 0;
}

/* A plain file there now (not a link) of `size` bytes: cheap, no hash. */
static int there(const char *p, unsigned long long size)
{
    struct stat st;
    return lstat(p, &st) == 0 && S_ISREG(st.st_mode) && (unsigned long long)st.st_size == size;
}

/* Is file `f` already in `dir` as the release has it: a plain file of its
 * size whose bytes hash to its sha256 (the bytes now, not the index's
 * record of them: a file damaged since is fetched again)? */
static int have_already(const char *dir, const models_file_t *f)
{
    char p[MODELS_PATH + MODELS_FILE + 2], sha[65];
    snprintf(p, sizeof p, "%s/%s", dir, f->name);
    if (!f->sha256[0]) return 0;
    int fd = open(p, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return 0;
    struct stat st;
    int ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && (unsigned long long)st.st_size == f->size &&
             sha256_fd(fd, sha) == 0 && !strcmp(sha, f->sha256);
    close(fd);
    return ok;
}

/* `path`'s .part, a plain file of vigild's (made 0644 when not there; a
 * link or another file's hard link there is removed first): its fd, open
 * for curl to write into (not close-on-exec: watch makes it so once curl
 * has it), or -1. */
static int part_open(const char *path)
{
    for (int tries = 0; tries < 2; ++tries) {
        struct stat st;
        if (lstat(path, &st) == 0 && (!S_ISREG(st.st_mode) || st.st_nlink != 1)) unlink(path);
        int fd = open(path, O_RDWR | O_CREAT | O_NOFOLLOW, 0644);
        if (fd < 0) return -1;
        if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_nlink == 1) {
            /* readable by whoever else reads the share (vigild's umask aside) */
            fchmod(fd, 0644);
            return fd;
        }
        close(fd);
    }
    return -1;
}

/* Is the name `path` still the file `want` (dev, ino) checked? */
static int same_file(const char *path, const struct stat *want)
{
    struct stat st;
    return lstat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_dev == want->st_dev && st.st_ino == want->st_ino;
}

static unsigned long long g_base;            /* the bytes of the files before the current one */
static int g_fd = -1;                        /* the .part being fetched */

static void progress_tick(void)
{
    unsigned long long n = fd_size(g_fd);
    pthread_mutex_lock(&L);
    g_st.done = g_base + n;
    g_st.percent = g_st.total ? (int)(g_st.done * 100 / g_st.total) : 0;
    if (g_st.percent > 99) g_st.percent = 99;
    pthread_mutex_unlock(&L);
}

static void finish(mm_state_t s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void finish(mm_state_t s, const char *fmt, ...)
{
    char msg[240];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&L);
    g_st.state = s;
    snprintf(g_st.msg, sizeof g_st.msg, "%s", msg);
    g_st.finished = time(NULL);
    if (s == MM_DONE) g_st.percent = 100;
    pthread_mutex_unlock(&L);
    vg_log("models: %s %s: %s", g_job.id, mgmt_models_state_name(s), msg);
    char d[320];
    snprintf(d, sizeof d, "%.80s: %s: %.200s", g_job.id, mgmt_models_state_name(s), msg);
    oplog_push("", "system", "models_download", d);
}

/* models.plates := name, the directory kept. */
static void use_set(const char *name)
{
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return;
    config_get(c);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "path", c->models.path);
    cJSON_AddStringToObject(o, "plates", name);
    char *t = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    free(c);
    if (!t) return;
    schema_errors_t errs = { 0 };
    config_rc_t rc = config_put_json("models", t, strlen(t), &errs);
    if (rc != CONFIG_OK && rc != CONFIG_EUNSYNCED)
        vg_log("models: models.plates not set to %s: %s", name, errs.n ? errs.e[0].msg : "?");
    free(t);
}

static void *download_main(void *arg)
{
    vg_thread_name("models-get");
    (void)arg;
    const models_set_t *o = &g_job;
    char dir[MODELS_PATH], err[200], log[96];
    pthread_mutex_lock(&L);
    snprintf(dir, sizeof dir, "%s", g_st.dir);
    pthread_mutex_unlock(&L);
    const int mi = o->n_files - 1;           /* the manifest */
    char p[MODELS_PATH + MODELS_FILE + 2], part[MODELS_PATH + MODELS_FILE + 8];
    g_base = 0;
    int ok = 1, fetched[MODELS_SET_FILES] = { 0 };
    struct stat staged[MODELS_SET_FILES];
    memset(staged, 0, sizeof staged);
    if (tmp_file(DL_LOG, log, sizeof log) < 0) {
        finish(MM_FAILED, "cannot make a directory in /tmp");
        ok = 0;
    }
    for (int i = 0; ok && i < o->n_files; ++i) {
        const models_file_t *f = &o->file[i];
        pthread_mutex_lock(&L);
        g_st.file_no = i + 1;
        snprintf(g_st.file, sizeof g_st.file, "%s", f->name);
        int stop = g_cancel || g_stop;
        pthread_mutex_unlock(&L);
        if (stop) {
            finish(MM_CANCELLED, "cancelled; what was fetched is kept, a new download continues it");
            ok = 0;
            break;
        }
        if (have_already(dir, f)) {
            models_index_put(dir, f->name, f->size, f->sha256, o->tag);
            g_base += f->size;
            progress_tick();
            continue;
        }
        snprintf(part, sizeof part, "%s/.%s.part", dir, f->name);
        int fd = part_open(part);
        if (fd < 0) {
            finish(MM_FAILED, "%s: cannot write .%s.part: %s", f->name, f->name, strerror(errno));
            ok = 0;
            break;
        }
        /* a .part longer than the file can only be another's: from scratch */
        if (fd_size(fd) > f->size && ftruncate(fd, 0) < 0) {
            finish(MM_FAILED, "%s: %s", f->name, strerror(errno));
            close(fd);
            ok = 0;
            break;
        }
        if (fd_size(fd) < f->size) {
            /* curl writes into the file opened here (its fd, inherited),
             * not to a name in the directory it would follow; -C - takes
             * the size it has */
            char maxs[24], out[40];
            snprintf(maxs, sizeof maxs, "%llu", f->size);
            snprintf(out, sizeof out, "/proc/self/fd/%d", fd);
            const char *argv[] = { "curl", "-s", "-S", "-f", "-L", "--proto", protos(), "--proto-redir", "=https",
                                   "--max-filesize", maxs, "-C", "-", "--connect-timeout", "30", "--speed-limit",
                                   "1024", "--speed-time", "60", "-m", "1800", "-o", out, f->url, NULL };
            g_fd = fd;
            int rc = watch(argv, log, 1, fd, progress_tick);
            g_fd = -1;
            if (rc == -2) {
                finish(MM_CANCELLED, "cancelled at %s; what was fetched is kept, a new download continues it", f->name);
                close(fd);
                ok = 0;
                break;
            }
            if (rc != 0) {
                curl_error(rc, log, err, sizeof err);
                finish(MM_FAILED, "%s: %s; a new download continues it", f->name, err);
                close(fd);
                ok = 0;
                break;
            }
        }
        char sha[65] = "";
        if (fd_size(fd) != f->size) {
            finish(MM_FAILED, "%s: %llu bytes, the release says %llu", f->name, fd_size(fd), f->size);
            unlink(part);
            ok = 0;
        } else if (!f->sha256[0] || sha256_fd(fd, sha) < 0 || strcmp(sha, f->sha256)) {
            /* models_offer_from offers no file without a sha256 */
            finish(MM_FAILED, "%s: its sha256 is not the release's: removed, try again", f->name);
            unlink(part);
            ok = 0;
        } else if (fstat(fd, &staged[i]) < 0 || !same_file(part, &staged[i])) {
            finish(MM_FAILED, "%s: .%s.part was replaced while it was fetched", f->name, f->name);
            ok = 0;
        } else {
            fetched[i] = 1;
            g_base += f->size;
            progress_tick();
        }
        close(fd);
    }
    /* Every file checked: into place together, the manifest last, so that
     * neither a manifest nor a set of fixed names is seen half there; a set
     * being replaced loses its manifest first, while its files change. A
     * manifest that is the release's already is set aside as staged and
     * put back last, so a set repaired keeps it. */
    int need = 0;
    for (int i = 0; i < o->n_files; ++i) need |= fetched[i];
    if (ok && need) {
        snprintf(p, sizeof p, "%s/%s", dir, o->file[mi].name);
        snprintf(part, sizeof part, "%s/.%s.part", dir, o->file[mi].name);
        if (!fetched[mi]) {
            struct stat st;
            if (rename(p, part) < 0 || lstat(part, &st) < 0 || !S_ISREG(st.st_mode)) {
                finish(MM_FAILED, "%s: cannot set it aside: %s", o->file[mi].name, strerror(errno));
                ok = 0;
            } else {
                staged[mi] = st;
                fetched[mi] = 1;
            }
        } else if (unlink(p) < 0 && errno != ENOENT) {
            finish(MM_FAILED, "%s: cannot withdraw it: %s", o->file[mi].name, strerror(errno));
            ok = 0;
        }
        if (ok) models_index_put(dir, o->file[mi].name, 0, NULL, NULL);
    }
    for (int i = 0; ok && i < o->n_files; ++i) {
        const models_file_t *f = &o->file[i];
        if (!fetched[i]) continue;
        snprintf(p, sizeof p, "%s/%s", dir, f->name);
        snprintf(part, sizeof part, "%s/.%s.part", dir, f->name);
        if (!same_file(part, &staged[i])) {
            finish(MM_FAILED, "%s: .%s.part was replaced before it went into place", f->name, f->name);
            ok = 0;
            break;
        }
        if (rename(part, p) < 0) {
            finish(MM_FAILED, "%s: %s", f->name, strerror(errno));
            ok = 0;
            break;
        }
        models_index_put(dir, f->name, f->size, f->sha256, o->tag);
    }
    if (ok) {
        sync();
        char cur[48];
        models_plates(cur, sizeof cur);
        int use;
        pthread_mutex_lock(&L);
        use = g_use;
        pthread_mutex_unlock(&L);
        /* a plate set becomes the one in use; a face network is used
         * wherever it is found (models_path) */
        int plates = o->kind == MODELS_KIND_PLATES;
        if (plates && (use || !cur[0])) use_set(o->name);
        finish(MM_DONE, "%s (%s, %llu bytes) is in %s%s", o->name, o->unreleased ? "from master, unreleased" : o->tag,
               o->bytes, dir, plates && (use || !cur[0]) ? "; in use" : "");
    }
    pthread_mutex_lock(&L);
    g_cancel = 0;                            /* a Cancel is this download's: none left for the next */
    g_owned = 0;
    --g_threads;
    pthread_cond_broadcast(&C);
    pthread_mutex_unlock(&L);
    return NULL;
}

/* The directory's changes, one at a time: a download from its check of the
 * room to its last rename, a removal from its scan to its last unlink.
 * 0, or -1 with `err`. */
static int own(char *err, size_t cap)
{
    pthread_mutex_lock(&L);
    int dl = g_st.state == MM_DOWNLOADING, busy = g_owned || dl, stop = g_stop;
    if (!busy && !stop) g_owned = 1;
    pthread_mutex_unlock(&L);
    if (busy || stop) {
        snprintf(err, cap, "%s", stop ? "stopping" : dl ? "a download is under way" : "the models directory is being changed");
        return -1;
    }
    return 0;
}

static void disown(void)
{
    pthread_mutex_lock(&L);
    g_owned = 0;
    pthread_mutex_unlock(&L);
}

/* models_install_dir, checked against `want` when that is given: the one
 * a question showed. 0, or -1 with `err`. */
static int install_dir(char *dir, size_t dcap, models_dir_kind_t *kind, const char *want, char *err, size_t cap)
{
    if (models_install_dir(dir, dcap, kind, err, cap) < 0) return -1;
    if (want && *want && strcmp(want, dir)) {
        snprintf(err, cap, "the models directory is %.150s now, not %.150s: look again", dir, want);
        return -1;
    }
    return 0;
}

int mgmt_models_download(const char *id, int use, char *err, size_t cap)
{
    err[0] = 0;
    char dir[MODELS_PATH];
    models_dir_kind_t kind;
    if (own(err, cap) < 0) return -1;
    if (install_dir(dir, sizeof dir, &kind, NULL, err, cap) < 0) {
        disown();
        return -1;
    }
    pthread_mutex_lock(&L);
    int k = -1;
    for (int i = 0; i < g_st.n_offers && k < 0; ++i)
        if (id && !strcmp(g_st.offers[i].id, id)) k = i;
    if (k < 0) {
        int checked = g_st.checked != 0;
        pthread_mutex_unlock(&L);
        disown();
        snprintf(err, cap, checked ? "%.80s is not in the catalogue" : "%.80s: fetch the catalogue first", id ? id : "");
        return -1;
    }
    models_set_t o = g_st.offers[k];
    pthread_mutex_unlock(&L);
    /* the directory made now, not when the page only looks at it */
    if (mkdir(dir, 0755) < 0 && errno != EEXIST) {
        disown();
        snprintf(err, cap, "%.180s: %s", dir, strerror(errno));
        return -1;
    }
    /* the room: what is still to come, against the disk's free space (the
     * sizes only: hashing is the download's, off this thread) */
    unsigned long long want = 0;
    for (int i = 0; i < o.n_files; ++i) {
        char p[MODELS_PATH + MODELS_FILE + 2], part[MODELS_PATH + MODELS_FILE + 8];
        snprintf(p, sizeof p, "%s/%s", dir, o.file[i].name);
        snprintf(part, sizeof part, "%s/.%s.part", dir, o.file[i].name);
        if (!there(p, o.file[i].size)) {
            struct stat st;
            unsigned long long have = lstat(part, &st) == 0 && S_ISREG(st.st_mode) ? (unsigned long long)st.st_size : 0;
            want += o.file[i].size > have ? o.file[i].size - have : 0;
        }
    }
    struct statvfs vs;
    if (statvfs(dir, &vs) == 0) {
        unsigned long long room = (unsigned long long)vs.f_bavail * vs.f_frsize;
        if (room < want + ROOM_SPARE) {
            disown();
            snprintf(err, cap, "%s has %llu MB free; %s needs %llu MB more", dir, room >> 20, o.name,
                     (want + ROOM_SPARE + (1 << 20) - 1) >> 20);
            return -1;
        }
    }
    if (!sys_have("curl")) {
        disown();
        snprintf(err, cap, "this firmware has no curl to download with");
        return -1;
    }
    pthread_mutex_lock(&L);
    if (g_stop) {
        g_owned = 0;
        pthread_mutex_unlock(&L);
        snprintf(err, cap, "stopping");
        return -1;
    }
    g_job = o;
    g_use = use;
    g_cancel = 0;
    g_st.state = MM_DOWNLOADING;
    snprintf(g_st.id, sizeof g_st.id, "%s", o.id);
    snprintf(g_st.dir, sizeof g_st.dir, "%s", dir);
    g_st.file[0] = 0;
    g_st.file_no = 0;
    g_st.n_files = o.n_files;
    g_st.done = 0;
    g_st.total = o.bytes;
    g_st.percent = 0;
    g_st.msg[0] = 0;
    g_st.started = time(NULL);
    g_st.finished = 0;
    ++g_threads;
    pthread_mutex_unlock(&L);
    vg_log("models: downloading %s (%llu bytes, %d files) into %s (%s)", o.id, o.bytes, o.n_files, dir,
           models_dir_kind_name(kind));
    if (thread(download_main) != 0) {
        pthread_mutex_lock(&L);
        g_st.state = MM_FAILED;
        snprintf(g_st.msg, sizeof g_st.msg, "cannot start the download");
        g_owned = 0;
        --g_threads;
        pthread_mutex_unlock(&L);
        snprintf(err, cap, "cannot start the download");
        return -1;
    }
    return 0;
}

void mgmt_models_cancel(void)
{
    pthread_mutex_lock(&L);
    if (g_st.state == MM_DOWNLOADING) g_cancel = 1;
    pthread_mutex_unlock(&L);
}

/* A face network `name` ("yunet-160x160") out of `dir`: its manifest,
 * then the network. 0, or -1 with `err`. */
static int delete_face(const char *dir, const char *name, char *err, size_t cap)
{
    char p[MODELS_PATH + MODELS_FILE + 2], f[MODELS_FILE + 8];
    struct stat st;
    snprintf(p, sizeof p, "%s/%s.nvtm", dir, name);
    if (lstat(p, &st) < 0) {
        snprintf(err, cap, "%.60s is not in %.150s", name, dir);
        return -1;
    }
    static const char *const ext[] = { ".json", ".nvtm" };
    for (int i = 0; i < 2; ++i) {
        snprintf(f, sizeof f, "%s%s", name, ext[i]);
        snprintf(p, sizeof p, "%s/%s", dir, f);
        if (unlink(p) < 0 && errno != ENOENT) {
            snprintf(err, cap, "%.60s: %s", f, strerror(errno));
            return -1;
        }
        models_index_put(dir, f, 0, NULL, NULL);
    }
    vg_log("models: %s removed from %s", name, dir);
    char d[200];
    snprintf(d, sizeof d, "%.60s removed from %.120s", name, dir);
    oplog_push("", "system", "models_delete", d);
    return 0;
}

int mgmt_models_delete(const char *name, const char *dir_shown, char *err, size_t cap)
{
    char dir[MODELS_PATH];
    if (own(err, cap) < 0) return -1;
    if (install_dir(dir, sizeof dir, NULL, dir_shown, err, cap) < 0) {
        disown();
        return -1;
    }
    if (models_face_kind(name) != MODELS_KIND_PLATES) {
        int rc = delete_face(dir, name, err, cap);
        disown();
        return rc;
    }
    models_set_t *s = calloc(16, sizeof *s);
    if (!s) {
        disown();
        snprintf(err, cap, "out of memory");
        return -1;
    }
    int n = models_sets_scan(dir, s, 16), k = -1;
    for (int i = 0; i < n && k < 0; ++i)
        if (!strcmp(s[i].name, name)) k = i;
    if (k < 0) {
        free(s);
        disown();
        snprintf(err, cap, "%.60s is not in %.150s", name, dir);
        return -1;
    }
    /* the manifest first: no loader finds the set while it goes */
    char p[MODELS_PATH + MODELS_FILE + 2];
    for (int i = s[k].n_files - 1; i >= 0; --i) {
        const char *f = s[k].file[i].name;
        int shared = 0;
        for (int j = 0; j < n && !shared; ++j)
            for (int x = 0; j != k && x < s[j].n_files && !shared; ++x) shared = !strcmp(s[j].file[x].name, f);
        if (shared) continue;
        snprintf(p, sizeof p, "%s/%s", dir, f);
        if (unlink(p) < 0 && errno != ENOENT) {
            snprintf(err, cap, "%.60s: %s", f, strerror(errno));
            free(s);
            disown();
            return -1;
        }
        models_index_put(dir, f, 0, NULL, NULL);
    }
    disown();
    vg_log("models: %s removed from %s", name, dir);
    char d[200];
    snprintf(d, sizeof d, "%.60s removed from %.120s", name, dir);
    oplog_push("", "system", "models_delete", d);
    free(s);
    return 0;
}

void mgmt_models_shutdown(void)
{
    pthread_mutex_lock(&L);
    g_stop = 1;
    g_cancel = 1;
    while (g_threads) pthread_cond_wait(&C, &L);
    if (g_tmp[0]) {
        static const char *const left[] = { CHECK_LOG, DL_LOG, REL_FILE, MAN_FILE };
        char rel[96], abs[512];
        for (size_t i = 0; i < sizeof left / sizeof left[0]; ++i) {
            snprintf(rel, sizeof rel, "%s/%s", g_tmp, left[i]);
            unlink(sys_path(abs, sizeof abs, rel));
        }
        rmdir(sys_path(abs, sizeof abs, g_tmp));
        g_tmp[0] = 0;
    }
    pthread_mutex_unlock(&L);
}
