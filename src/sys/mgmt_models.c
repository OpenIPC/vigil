/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mgmt_models.c — the plate model sets' catalogue and downloads (mgmt_models.h). */
#define _GNU_SOURCE
#include "mgmt_models.h"

#include <errno.h>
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

/* the catalogue's documents and curl's words: RAM, not the models directory */
#define TMP_DIR    "/tmp/vigil-models-dl"
#define CURL_LOG   TMP_DIR "/curl.log"
#define REL_FILE   TMP_DIR "/releases.json"
#define MAN_FILE   TMP_DIR "/manifest.json"
#define RELEASES   8
#define ROOM_SPARE (1ull << 20)     /* left free on the disk past the set */

static pthread_mutex_t      L = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t       C = PTHREAD_COND_INITIALIZER;
static mgmt_models_status_t g_st;
static int                  g_cancel, g_stop, g_threads;
static pid_t                g_child;
static models_set_t         g_job;                  /* the offer being downloaded */
static int                  g_use;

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

/* Run argv to its end, its output into `log`; `tick` every 100 ms. Its exit
 * status; -2 when cancelled (killed); -1 when it could not start. */
static int watch(const char *const *argv, void (*tick)(void))
{
    pid_t pid = sys_ops()->spawn(argv, CURL_LOG);
    if (pid < 0) return -1;
    pthread_mutex_lock(&L);
    g_child = pid;
    pthread_mutex_unlock(&L);
    int status = 0, killed = 0;
    for (;;) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid || (w < 0 && errno != EINTR)) break;
        pthread_mutex_lock(&L);
        int stop = g_stop || g_cancel;
        pthread_mutex_unlock(&L);
        if (stop && !killed) {
            kill(-pid, SIGTERM);
            kill(pid, SIGTERM);
            killed = 1;
        }
        if (tick) tick();
        usleep(100 * 1000);
    }
    pthread_mutex_lock(&L);
    g_child = 0;
    pthread_mutex_unlock(&L);
    if (killed) return -2;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
}

/* curl's failure in words. */
static void curl_error(int rc, char *err, size_t cap)
{
    char said[200] = "";
    if (sys_read(CURL_LOG, said, sizeof said) > 0) {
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

/* `url` into `abs` (a small document). 0, or -1 with `err`. */
static int fetch_small(const char *url, const char *abs, char *err, size_t cap)
{
    const char *argv[] = { "curl", "-s", "-S", "-f", "-L", "--proto", protos(), "--proto-redir", "=https",
                           "--connect-timeout", "20", "-m", "90", "--max-filesize", "4194304",
                           "-H", "Accept: application/vnd.github+json", "-o", abs, url, NULL };
    int rc = watch(argv, NULL);
    if (rc == 0) return 0;
    if (rc == -2) snprintf(err, cap, "cancelled");
    else curl_error(rc, err, cap);
    unlink(abs);
    return -1;
}

static char *slurp(const char *abs, size_t *len)
{
    FILE *f = fopen(abs, "rb");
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
    return b;
}

/* ---- the catalogue -------------------------------------------------------------------------- */

static int tmp_dir(void)
{
    char d[512];
    sys_path(d, sizeof d, TMP_DIR);
    return mkdir(d, 0700) == 0 || errno == EEXIST ? 0 : -1;
}

/* The catalogue into *n offers. 0, or -1 with `err`. */
static int catalogue(models_set_t *offers, int *n, char *err, size_t cap)
{
    *n = 0;
    if (tmp_dir() < 0) {
        snprintf(err, cap, "cannot make " TMP_DIR);
        return -1;
    }
    if (!sys_have("curl")) {
        snprintf(err, cap, "this firmware has no curl to fetch the catalogue with");
        return -1;
    }
    char url[300], rel[512], man[512];
    snprintf(url, sizeof url, "%s/repos/" MODELS_REPO "/releases?per_page=%d", api_base(), RELEASES);
    sys_path(rel, sizeof rel, REL_FILE);
    sys_path(man, sizeof man, MAN_FILE);
    if (fetch_small(url, rel, err, cap) < 0) return -1;
    size_t len = 0;
    char *t = slurp(rel, &len);
    unlink(rel);
    models_release_t *r = calloc(RELEASES, sizeof *r);
    int nr = t && r ? models_releases_parse(t, len, r, RELEASES) : -1;
    free(t);
    if (nr < 0) {
        free(r);
        snprintf(err, cap, "the releases' list is not what GitHub sends");
        return -1;
    }
    for (int i = 0; i < nr && *n < MODELS_OFFERS; ++i) {
        int idx[8], nc = models_manifest_candidates(&r[i], idx, 8);
        for (int k = 0; k < nc && *n < MODELS_OFFERS; ++k) {
            if (r[i].a[idx[k]].size > (256u << 10)) continue;
            char e2[200];
            if (fetch_small(r[i].a[idx[k]].url, man, e2, sizeof e2) < 0) {
                if (!strcmp(e2, "cancelled")) {
                    free(r);
                    snprintf(err, cap, "cancelled");
                    return -1;
                }
                vg_log("models: %s %s: %s", r[i].tag, r[i].a[idx[k]].name, e2);
                continue;
            }
            char *m = slurp(man, &len);
            unlink(man);
            if (m && models_offer_from(&r[i], idx[k], m, len, &offers[*n]) == 0) ++*n;
            free(m);
        }
    }
    free(r);
    return 0;
}

static void *check_main(void *arg)
{
    (void)arg;
    models_set_t *o = calloc(MODELS_OFFERS, sizeof *o);
    char err[200] = "";
    int n = 0, rc = o ? catalogue(o, &n, err, sizeof err) : -1;
    if (!o) snprintf(err, sizeof err, "out of memory");
    pthread_mutex_lock(&L);
    g_st.checking = 0;
    g_st.checked = time(NULL);
    snprintf(g_st.check_error, sizeof g_st.check_error, "%s", rc < 0 ? err : "");
    if (rc == 0) {
        g_st.n_offers = n;
        memcpy(g_st.offers, o, sizeof *o * (size_t)n);
    }
    --g_threads;
    pthread_cond_broadcast(&C);
    pthread_mutex_unlock(&L);
    if (rc == 0) vg_log("models: %d plate model set(s) in %s's releases", n, MODELS_REPO);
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

static int sha256_file(const char *path, char out[65])
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    mbedtls_sha256_context c;
    mbedtls_sha256_init(&c);
    unsigned char buf[16384], h[32];
    size_t n;
    int rc = sha256_starts(&c, 0);
    while (!rc && (n = fread(buf, 1, sizeof buf, f)) > 0) rc = sha256_update(&c, buf, n);
    if (!rc && ferror(f)) rc = -1;
    if (!rc) rc = sha256_finish(&c, h);
    mbedtls_sha256_free(&c);
    fclose(f);
    if (rc) return -1;
    for (int i = 0; i < 32; ++i) snprintf(out + 2 * i, 3, "%02x", h[i]);
    return 0;
}

static unsigned long long fsize(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0 ? (unsigned long long)st.st_size : 0;
}

/* Is file `f` already in `dir` as the release has it? */
static int have_already(const char *dir, const models_file_t *f)
{
    char p[MODELS_PATH + MODELS_FILE + 2], sha[65];
    snprintf(p, sizeof p, "%s/%s", dir, f->name);
    if (fsize(p) != f->size) return 0;
    unsigned long long isz;
    if (models_index_get(dir, f->name, &isz, sha, NULL, 0) == 0 && isz == f->size && sha[0] && f->sha256[0])
        return !strcmp(sha, f->sha256);
    return f->sha256[0] && sha256_file(p, sha) == 0 && !strcmp(sha, f->sha256);
}

static unsigned long long g_base;            /* the bytes of the files before the current one */
static char g_part[MODELS_PATH + MODELS_FILE + 8];

static void progress_tick(void)
{
    unsigned long long n = g_part[0] ? fsize(g_part) : 0;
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
    (void)arg;
    const models_set_t *o = &g_job;
    char dir[MODELS_PATH], err[200];
    pthread_mutex_lock(&L);
    snprintf(dir, sizeof dir, "%s", g_st.dir);
    pthread_mutex_unlock(&L);
    const char *man = o->file[o->n_files - 1].name;
    char p[MODELS_PATH + MODELS_FILE + 2];
    g_base = 0;
    int ok = 1, fetched[MODELS_SET_FILES] = { 0 };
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
        snprintf(p, sizeof p, "%s/%s", dir, f->name);
        snprintf(g_part, sizeof g_part, "%s/.%s.part", dir, f->name);
        if (have_already(dir, f)) {
            models_index_put(dir, f->name, f->size, f->sha256, o->tag);
            g_base += f->size;
            g_part[0] = 0;
            progress_tick();
            continue;
        }
        /* a .part longer than the file can only be another's: from scratch */
        if (fsize(g_part) > f->size) unlink(g_part);
        if (fsize(g_part) < f->size) {
            char maxs[24];
            snprintf(maxs, sizeof maxs, "%llu", f->size);
            const char *argv[] = { "curl", "-s", "-S", "-f", "-L", "--proto", protos(), "--proto-redir", "=https",
                                   "--max-filesize", maxs, "-C", "-", "--connect-timeout", "30", "--speed-limit",
                                   "1024", "--speed-time", "60", "-m", "1800", "-o", g_part, f->url, NULL };
            int rc = watch(argv, progress_tick);
            if (rc == -2) {
                finish(MM_CANCELLED, "cancelled at %s; what was fetched is kept, a new download continues it", f->name);
                ok = 0;
                break;
            }
            if (rc != 0) {
                curl_error(rc, err, sizeof err);
                finish(MM_FAILED, "%s: %s; a new download continues it", f->name, err);
                ok = 0;
                break;
            }
        }
        char sha[65] = "";
        if (fsize(g_part) != f->size) {
            finish(MM_FAILED, "%s: %llu bytes, the release says %llu", f->name, fsize(g_part), f->size);
            unlink(g_part);
            ok = 0;
        } else if (f->sha256[0] && (sha256_file(g_part, sha) < 0 || strcmp(sha, f->sha256))) {
            finish(MM_FAILED, "%s: its sha256 is not the release's: removed, try again", f->name);
            unlink(g_part);
            ok = 0;
        } else {
            fetched[i] = 1;
            g_base += f->size;
            g_part[0] = 0;
            progress_tick();
        }
    }
    /* Every file checked: into place together, the manifest last, so that
     * neither a manifest nor a set of fixed names is seen half there; a set
     * being replaced loses its manifest first, while its files change. */
    int need = 0;
    for (int i = 0; i < o->n_files; ++i) need |= fetched[i];
    snprintf(p, sizeof p, "%s/%s", dir, man);
    if (ok && need && fsize(p)) {
        unlink(p);
        models_index_put(dir, man, 0, NULL, NULL);
    }
    for (int i = 0; ok && i < o->n_files; ++i) {
        const models_file_t *f = &o->file[i];
        if (!fetched[i]) continue;
        snprintf(p, sizeof p, "%s/%s", dir, f->name);
        snprintf(g_part, sizeof g_part, "%s/.%s.part", dir, f->name);
        /* readable by whoever else reads the share (curl leaves vigild's umask) */
        chmod(g_part, 0644);
        if (rename(g_part, p) < 0) {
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
        if (use || !cur[0]) use_set(o->name);
        finish(MM_DONE, "%s (%s, %llu bytes) is in %s%s", o->name, o->tag, o->bytes, dir,
               use || !cur[0] ? "; in use" : "");
    }
    pthread_mutex_lock(&L);
    --g_threads;
    pthread_cond_broadcast(&C);
    pthread_mutex_unlock(&L);
    return NULL;
}

int mgmt_models_download(const char *id, int use, char *err, size_t cap)
{
    err[0] = 0;
    char dir[MODELS_PATH];
    models_dir_kind_t kind;
    if (models_install_dir(dir, sizeof dir, &kind, err, cap) < 0) return -1;
    pthread_mutex_lock(&L);
    if (g_st.state == MM_DOWNLOADING) {
        pthread_mutex_unlock(&L);
        snprintf(err, cap, "%s is being downloaded", g_st.id);
        return -1;
    }
    int k = -1;
    for (int i = 0; i < g_st.n_offers && k < 0; ++i)
        if (id && !strcmp(g_st.offers[i].id, id)) k = i;
    if (k < 0) {
        pthread_mutex_unlock(&L);
        snprintf(err, cap, g_st.checked ? "%.80s is not in the catalogue" : "%.80s: fetch the catalogue first", id ? id : "");
        return -1;
    }
    models_set_t o = g_st.offers[k];
    pthread_mutex_unlock(&L);
    /* the room: what is still to come, against the disk's free space */
    unsigned long long want = 0;
    for (int i = 0; i < o.n_files; ++i) {
        char part[MODELS_PATH + MODELS_FILE + 8];
        snprintf(part, sizeof part, "%s/.%s.part", dir, o.file[i].name);
        if (!have_already(dir, &o.file[i])) {
            unsigned long long have = fsize(part);
            want += o.file[i].size > have ? o.file[i].size - have : 0;
        }
    }
    struct statvfs vs;
    if (statvfs(dir, &vs) == 0) {
        unsigned long long room = (unsigned long long)vs.f_bavail * vs.f_frsize;
        if (room < want + ROOM_SPARE) {
            snprintf(err, cap, "%s has %llu MB free; %s needs %llu MB more", dir, room >> 20, o.name,
                     (want + ROOM_SPARE + (1 << 20) - 1) >> 20);
            return -1;
        }
    }
    if (!sys_have("curl")) {
        snprintf(err, cap, "this firmware has no curl to download with");
        return -1;
    }
    pthread_mutex_lock(&L);
    if (g_st.state == MM_DOWNLOADING || g_stop) {
        pthread_mutex_unlock(&L);
        snprintf(err, cap, g_stop ? "stopping" : "a download is under way");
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

int mgmt_models_delete(const char *name, char *err, size_t cap)
{
    char dir[MODELS_PATH];
    if (models_install_dir(dir, sizeof dir, NULL, err, cap) < 0) return -1;
    pthread_mutex_lock(&L);
    int busy = g_st.state == MM_DOWNLOADING;
    pthread_mutex_unlock(&L);
    if (busy) {
        snprintf(err, cap, "a download is under way");
        return -1;
    }
    models_set_t *s = calloc(16, sizeof *s);
    if (!s) {
        snprintf(err, cap, "out of memory");
        return -1;
    }
    int n = models_sets_scan(dir, s, 16), k = -1;
    for (int i = 0; i < n && k < 0; ++i)
        if (!strcmp(s[i].name, name)) k = i;
    if (k < 0) {
        free(s);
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
            return -1;
        }
        models_index_put(dir, f, 0, NULL, NULL);
    }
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
    pthread_mutex_unlock(&L);
}
