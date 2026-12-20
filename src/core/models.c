/* SPDX-License-Identifier: GPL-3.0-or-later */
/* models.c — where the models are, the plate sets, the catalogue (models.h). */
#define _DEFAULT_SOURCE
#include "models.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "cJSON.h"
#include "rec_place.h"
#include "rec_store.h"

#ifndef VIGIL_MODELS_DIR
#define VIGIL_MODELS_DIR "/usr/share/vigil/models"
#endif
#define JSON_MAX (512u << 10)

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    char path[sizeof(((config_models_t *)0)->path)];
    char plates[sizeof(((config_models_t *)0)->plates)];
    char rec_path[sizeof(((config_record_t *)0)->path)];
    int  allow_rootfs;
    unsigned gen;                   /* config_generation() taken */
} g;

static void take(const vigil_config_t *c)
{
    snprintf(g.path, sizeof g.path, "%s", c->models.path);
    snprintf(g.plates, sizeof g.plates, "%s", c->models.plates);
    snprintf(g.rec_path, sizeof g.rec_path, "%s", c->record.path);
    g.allow_rootfs = c->record.allow_rootfs;
}

void models_apply(const vigil_config_t *c)
{
    pthread_mutex_lock(&g_lock);
    take(c);
    g.gen = config_generation();
    pthread_mutex_unlock(&g_lock);
}

/* The settings saved since the last models_apply, taken now: a page that
 * saves models.path asks where downloads go before the main thread has
 * applied the new generation. Under g_lock. */
static void fresh(void)
{
    unsigned gen = config_generation();
    if (gen == g.gen) return;
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return;
    config_get(c);
    take(c);
    g.gen = gen;
    free(c);
}

void models_plates(char *out, size_t cap)
{
    pthread_mutex_lock(&g_lock);
    fresh();
    snprintf(out, cap, "%s", g.plates);
    pthread_mutex_unlock(&g_lock);
}

const char *models_dir_kind_name(models_dir_kind_t k)
{
    return k == MODELS_DIR_CUSTOM ? "custom" : k == MODELS_DIR_DISK ? "disk" : "firmware";
}

static int is_dir(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

/* vigil-models beside a pool's directory `rp`: in its parent when that is
 * on the same disk (as vigil-images), else inside it; 0, or -1 (not on a
 * disk). A disk mounted read-only is still looked in (`ro_ok`). */
static int beside(const char *rp, int allow, int ro_ok, char *out, size_t cap)
{
    if (rp[0] != '/') return -1;
    struct stat rs, ps;
    if (stat(rp, &rs) < 0 || !S_ISDIR(rs.st_mode)) return -1;
    char parent[256], cand[300];
    snprintf(parent, sizeof parent, "%s", rp);
    size_t n = strlen(parent);
    while (n > 1 && parent[n - 1] == '/') parent[--n] = 0;
    char *slash = strrchr(parent, '/');
    if (slash && slash != parent) *slash = 0;
    else parent[1] = 0;
    if (strcmp(parent, "/") && stat(parent, &ps) == 0 && ps.st_dev == rs.st_dev)
        snprintf(cand, sizeof cand, "%s/" MODELS_DIR_NAME, parent);
    else
        snprintf(cand, sizeof cand, "%.250s/" MODELS_DIR_NAME, rp);
    char why[160];
    rec_place_t pl = rec_place_check(cand, allow, NULL, why, sizeof why);
    if (pl != REC_PLACE_OK && !(ro_ok && pl == REC_PLACE_READONLY)) return -1;
    snprintf(out, cap, "%.255s", cand);
    return 0;
}

/* The recording disks' vigil-models, as the store's targets are now:
 * every pool mounted, ours or another recorder's (played back, so looked
 * in too), one directory per disk. Without a target (the store not
 * configured), record.path's. Their number. */
typedef struct {
    char path[MODELS_PATH];
    int  writable, foreign;
    char host[64];
} disk_dir_t;

static int disk_dirs(disk_dir_t *out, int max)
{
    char rp[256];
    int allow;
    pthread_mutex_lock(&g_lock);
    fresh();
    snprintf(rp, sizeof rp, "%s", g.rec_path);
    allow = g.allow_rootfs;
    pthread_mutex_unlock(&g_lock);
    rec_store_dir_t sd[REC_TARGETS];
    int ns = rec_store_dirs(sd, REC_TARGETS), n = 0;
    for (int i = 0; i < ns && n < max; ++i) {
        disk_dir_t d = { .writable = sd[i].writable, .foreign = sd[i].foreign };
        snprintf(d.host, sizeof d.host, "%s", sd[i].host);
        if (beside(sd[i].path, allow, 1, d.path, sizeof d.path) < 0) continue;
        int dup = 0;
        for (int k = 0; k < n && !dup; ++k)
            if (!strcmp(out[k].path, d.path)) {
                dup = 1;
                out[k].writable |= d.writable;      /* a disk we record onto is ours to write */
                out[k].foreign &= d.foreign;
            }
        if (!dup) out[n++] = d;
    }
    if (!ns && rp[0] && n < max) {
        disk_dir_t d = { .writable = 1 };
        if (beside(rp, allow, 0, d.path, sizeof d.path) == 0) out[n++] = d;
    }
    return n;
}

int models_dirs(models_dir_t out[MODELS_DIRS])
{
    int n = 0;
    char p[MODELS_PATH];
    pthread_mutex_lock(&g_lock);
    fresh();
    snprintf(p, sizeof p, "%s", g.path);
    pthread_mutex_unlock(&g_lock);
    if (p[0]) {
        out[n].kind = MODELS_DIR_CUSTOM;
        snprintf(out[n].path, sizeof out[n].path, "%s", p);
        out[n].exists = is_dir(p);
        out[n].writable = 0;
        ++n;
    }
    disk_dir_t dd[MODELS_DIRS - 2];
    int nd = disk_dirs(dd, MODELS_DIRS - 2);
    for (int i = 0; i < nd; ++i) {
        out[n].kind = MODELS_DIR_DISK;
        snprintf(out[n].path, sizeof out[n].path, "%.255s", dd[i].path);
        out[n].exists = is_dir(dd[i].path);
        out[n].writable = dd[i].writable;
        ++n;
    }
    const char *e = getenv("VIGIL_MODELS");
    out[n].kind = MODELS_DIR_BUILTIN;
    snprintf(out[n].path, sizeof out[n].path, "%s", e && *e ? e : VIGIL_MODELS_DIR);
    out[n].exists = is_dir(out[n].path);
    out[n].writable = 0;
    return ++n;
}

static int plain(const char *n)
{
    return n && *n && *n != '.' && !strchr(n, '/') && strlen(n) < MODELS_FILE;
}

int models_path(const char *name, char *out, size_t cap)
{
    if (!plain(name)) return -1;
    models_dir_t d[MODELS_DIRS];
    int n = models_dirs(d);
    for (int i = 0; i < n; ++i) {
        if (!d[i].exists) continue;
        struct stat st;
        char p[MODELS_PATH + MODELS_FILE + 2];
        snprintf(p, sizeof p, "%s/%s", d[i].path, name);
        if (stat(p, &st) == 0 && S_ISREG(st.st_mode)) {
            snprintf(out, cap, "%s", p);
            return 0;
        }
    }
    return -1;
}

int models_install_dir(char *out, size_t cap, models_dir_kind_t *kind, char *why, size_t wcap)
{
    char p[MODELS_PATH];
    pthread_mutex_lock(&g_lock);
    fresh();
    snprintf(p, sizeof p, "%s", g.path);
    pthread_mutex_unlock(&g_lock);
    if (p[0]) {
        if (!is_dir(p)) {
            snprintf(why, wcap, "%.180s is not a directory (is the share mounted?)", p);
            return -1;
        }
        if (access(p, W_OK) < 0) {
            snprintf(why, wcap, "%.180s cannot be written", p);
            return -1;
        }
        if (kind) *kind = MODELS_DIR_CUSTOM;
        snprintf(out, cap, "%s", p);
        return 0;
    }
    disk_dir_t dd[MODELS_DIRS - 2];
    int nd = disk_dirs(dd, MODELS_DIRS - 2), foreign = -1;
    for (int i = 0; i < nd; ++i) {
        if (dd[i].foreign && foreign < 0) foreign = i;
        if (!dd[i].writable) continue;
        /* not made here: a page that only looks leaves the disk as it is
         * (the download makes it) */
        if (kind) *kind = MODELS_DIR_DISK;
        snprintf(out, cap, "%s", dd[i].path);
        return 0;
    }
    if (foreign >= 0)
        snprintf(why, wcap, "the recording disk is another recorder's%s%.60s (read-only): take it over, or set a "
                 "models directory of your own (models.path)", dd[foreign].host[0] ? ", " : "", dd[foreign].host);
    else if (nd)
        snprintf(why, wcap, "the recording disk is read-only (playback only): set a models directory of your own "
                 "(models.path)");
    else
        snprintf(why, wcap, "no recording disk: set a models directory of your own (models.path)");
    return -1;
}

int models_free_bytes(const char *dir, unsigned long long *bytes)
{
    struct statvfs vs;
    char up[MODELS_PATH];
    snprintf(up, sizeof up, "%s", dir ? dir : "");
    if (up[0] != '/') return -1;
    /* a directory not made yet: the room of the one it would be made in */
    while (statvfs(up, &vs) < 0) {
        char *sl = strrchr(up, '/');
        if (sl != up) {
            *sl = 0;
        } else {
            if (!up[1]) return -1;
            up[1] = 0;
        }
    }
    *bytes = (unsigned long long)vs.f_bavail * vs.f_frsize;
    return 0;
}

/* ---- JSON helpers ---------------------------------------------------------------- */

static cJSON *json_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    struct stat st;
    cJSON *j = NULL;
    if (fstat(fileno(f), &st) == 0 && st.st_size > 0 && (unsigned long long)st.st_size <= JSON_MAX) {
        char *b = malloc((size_t)st.st_size + 1);
        if (b && fread(b, 1, (size_t)st.st_size, f) == (size_t)st.st_size) j = cJSON_ParseWithLength(b, (size_t)st.st_size);
        free(b);
    }
    fclose(f);
    return j;
}

static const char *jstr(const cJSON *o, const char *k)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

static int ends(const char *s, const char *suf)
{
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && !strcmp(s + a - b, suf);
}

/* ---- a set's files ---------------------------------------------------------------- */

static int named_manifest(const cJSON *m)
{
    const cJSON *f = cJSON_GetObjectItemCaseSensitive(m, "files");
    const char *n = jstr(m, "name");
    return n && plain(n) && strlen(n) < 48 && cJSON_IsObject(f) && plain(jstr(f, "spotter")) &&
           plain(jstr(f, "stn")) && plain(jstr(f, "rec")) && plain(jstr(f, "decoder"));
}

static int fixed_manifest(const cJSON *m)
{
    const cJSON *mo = cJSON_GetObjectItemCaseSensitive(m, "model");
    const char *out = jstr(mo, "output");
    return out && !strcmp(out, "text") && cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(mo, "files")) &&
           !cJSON_GetObjectItemCaseSensitive(m, "files");
}

static void add_file(models_set_t *s, const char *name)
{
    if (s->n_files >= MODELS_SET_FILES || !plain(name)) return;
    for (int i = 0; i < s->n_files; ++i)
        if (!strcmp(s->file[i].name, name)) return;
    memset(&s->file[s->n_files], 0, sizeof s->file[0]);
    snprintf(s->file[s->n_files++].name, MODELS_FILE, "%s", name);
}

/* The set manifest `m` (file `manifest`) describes, its files listed (the
 * manifest last). `optional` adds a network's own manifest where there is
 * one (has(name) says). -1 not a plate set's manifest. */
static int set_of(const cJSON *m, const char *manifest, models_set_t *s, int (*has)(void *, const char *), void *u)
{
    memset(s, 0, sizeof *s);
    char n[MODELS_FILE + 16];
    if (named_manifest(m)) {
        const cJSON *f = cJSON_GetObjectItemCaseSensitive(m, "files");
        snprintf(s->name, sizeof s->name, "%s", jstr(m, "name"));
        const char *sp = jstr(f, "spotter"), *stn = jstr(f, "stn"), *rec = jstr(f, "rec");
        snprintf(n, sizeof n, "%s.nvtm", sp), add_file(s, n);
        snprintf(n, sizeof n, "%s.json", sp);
        if (has && has(u, n)) add_file(s, n);
        snprintf(n, sizeof n, "%s.nvtm", stn), add_file(s, n);
        snprintf(n, sizeof n, "%s_head.bin", stn), add_file(s, n);
        snprintf(n, sizeof n, "%s.nvtm", rec), add_file(s, n);
        add_file(s, jstr(f, "decoder"));
        if (plain(jstr(f, "region"))) add_file(s, jstr(f, "region"));
        const cJSON *c;
        cJSON_ArrayForEach(c, cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(m, "region_head"), "codes"))
        {
            if (!cJSON_IsString(c) || strlen(c->valuestring) > 3) continue;
            size_t l = strlen(s->codes);
            if (l + strlen(c->valuestring) + 2 < sizeof s->codes)
                snprintf(s->codes + l, sizeof s->codes - l, "%s%s", l ? "," : "", c->valuestring);
        }
    } else if (fixed_manifest(m)) {
        s->fixed = 1;
        snprintf(s->name, sizeof s->name, MODELS_FIXED_NAME);
        add_file(s, "lpr_spotter.nvtm");
        if (has && has(u, "lpr_spotter.json")) add_file(s, "lpr_spotter.json");
        const cJSON *e;
        cJSON_ArrayForEach(e, cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(m, "model"), "files"))
            add_file(s, e->string);
    } else {
        return -1;
    }
    if (strcmp(manifest, s->n_files ? s->file[s->n_files - 1].name : "")) add_file(s, manifest);
    /* the manifest last: a loader finds it only once the rest is there */
    for (int i = 0; i < s->n_files - 1; ++i)
        if (!strcmp(s->file[i].name, manifest)) {
            models_file_t t = s->file[i];
            memmove(&s->file[i], &s->file[i + 1], sizeof t * (size_t)(s->n_files - 1 - i));
            s->file[s->n_files - 1] = t;
            break;
        }
    return s->n_files >= 5 ? 0 : -1;
}

/* A manifest's own record of a file's sha256 ("model": "files"), as
 * nvtnpu-models' manifest.py writes it. */
static const char *manifest_sha(const cJSON *m, const char *name)
{
    const char *v = jstr(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(m, "model"), "files"), name);
    return v && strlen(v) == 64 ? v : NULL;
}

static int has_file(void *dir, const char *name)
{
    char p[MODELS_PATH + MODELS_FILE + 2];
    struct stat st;
    snprintf(p, sizeof p, "%s/%s", (const char *)dir, name);
    return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

static int by_name(const void *a, const void *b)
{
    return strcmp(((const models_set_t *)a)->name, ((const models_set_t *)b)->name);
}

int models_sets_scan(const char *dir, models_set_t *out, int max)
{
    DIR *d = dir && *dir ? opendir(dir) : NULL;
    if (!d) return 0;
    int n = 0;
    struct dirent *e;
    while (n < max && (e = readdir(d))) {
        if (e->d_name[0] == '.' || !ends(e->d_name, ".json") || !strcmp(e->d_name, MODELS_INDEX) ||
            strlen(e->d_name) >= MODELS_FILE)
            continue;
        char p[MODELS_PATH + MODELS_FILE + 2];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        cJSON *m = json_file(p);
        models_set_t *s = &out[n];
        if (!m || set_of(m, e->d_name, s, has_file, (void *)dir) < 0) {
            cJSON_Delete(m);
            continue;
        }
        int dup = 0;
        for (int k = 0; k < n && !dup; ++k) dup = !strcmp(out[k].name, s->name);
        if (dup) {
            cJSON_Delete(m);
            continue;
        }
        snprintf(s->dir, sizeof s->dir, "%s", dir);
        s->complete = 1;
        for (int i = 0; i < s->n_files; ++i) {
            models_file_t *f = &s->file[i];
            struct stat st;
            snprintf(p, sizeof p, "%s/%s", dir, f->name);
            unsigned long long isz = 0;
            char tag[32] = "";
            int known = models_index_get(dir, f->name, &isz, f->sha256, tag, sizeof tag) == 0;
            if (!f->sha256[0] && manifest_sha(m, f->name)) snprintf(f->sha256, sizeof f->sha256, "%s", manifest_sha(m, f->name));
            if (stat(p, &st) < 0 || !S_ISREG(st.st_mode) || !st.st_size || (known && isz != (unsigned long long)st.st_size)) {
                if (s->complete) snprintf(s->missing, sizeof s->missing, "%s", f->name);
                s->complete = 0;
                continue;
            }
            f->size = (unsigned long long)st.st_size;
            s->bytes += f->size;
            if (i == s->n_files - 1 && known) snprintf(s->tag, sizeof s->tag, "%s", tag);
        }
        cJSON_Delete(m);
        ++n;
    }
    closedir(d);
    qsort(out, (size_t)n, sizeof *out, by_name);
    return n;
}

int models_sets_all(models_set_t *out, int max)
{
    models_dir_t d[MODELS_DIRS];
    int nd = models_dirs(d), n = 0;
    models_set_t *tmp = malloc(sizeof *tmp * (size_t)max);
    if (!tmp) return 0;
    for (int i = 0; i < nd && n < max; ++i) {
        if (!d[i].exists) continue;
        int k = models_sets_scan(d[i].path, tmp, max);
        for (int j = 0; j < k && n < max; ++j) {
            int seen = 0;
            for (int x = 0; x < n && !seen; ++x) seen = !strcmp(out[x].name, tmp[j].name);
            if (!seen) out[n++] = tmp[j];
        }
    }
    free(tmp);
    return n;
}

/* ---- the catalogue ----------------------------------------------------------------- */

static void hex_lower(char *s)
{
    for (; *s; ++s) *s = (char)tolower((unsigned char)*s);
}

int models_releases_parse(const char *json, size_t len, models_release_t *out, int max)
{
    cJSON *a = cJSON_ParseWithLength(json, len);
    if (!cJSON_IsArray(a)) {
        cJSON_Delete(a);
        return -1;
    }
    int n = 0;
    const cJSON *r;
    cJSON_ArrayForEach(r, a)
    {
        if (n == max) break;
        const char *tag = jstr(r, "tag_name");
        const cJSON *draft = cJSON_GetObjectItemCaseSensitive(r, "draft");
        if (!tag || strlen(tag) >= sizeof out->tag || cJSON_IsTrue(draft)) continue;
        models_release_t *x = &out[n];
        memset(x, 0, sizeof *x);
        snprintf(x->tag, sizeof x->tag, "%s", tag);
        const char *pub = jstr(r, "published_at");
        if (pub) snprintf(x->published, sizeof x->published, "%.10s", pub);
        const cJSON *as;
        cJSON_ArrayForEach(as, cJSON_GetObjectItemCaseSensitive(r, "assets"))
        {
            const char *name = jstr(as, "name"), *url = jstr(as, "browser_download_url"), *dg = jstr(as, "digest");
            const cJSON *sz = cJSON_GetObjectItemCaseSensitive(as, "size");
            if (x->n == MODELS_ASSETS || !plain(name) || !url || strlen(url) >= sizeof x->a[0].url || !cJSON_IsNumber(sz) ||
                sz->valuedouble <= 0)
                continue;
            models_file_t *f = &x->a[x->n++];
            snprintf(f->name, sizeof f->name, "%s", name);
            snprintf(f->url, sizeof f->url, "%s", url);
            f->size = (unsigned long long)sz->valuedouble;
            if (dg && !strncmp(dg, "sha256:", 7) && strlen(dg + 7) == 64) {
                snprintf(f->sha256, sizeof f->sha256, "%s", dg + 7);
                hex_lower(f->sha256);
            }
        }
        ++n;
    }
    cJSON_Delete(a);
    return n;
}

static int asset_of(const models_release_t *r, const char *name)
{
    for (int i = 0; i < r->n; ++i)
        if (!strcmp(r->a[i].name, name)) return i;
    return -1;
}

int models_manifest_candidates(const models_release_t *r, int *idx, int max)
{
    int n = 0;
    for (int i = 0; i < r->n && n < max; ++i) {
        const char *nm = r->a[i].name;
        if (!ends(nm, ".json")) continue;
        char nv[MODELS_FILE + 8];
        snprintf(nv, sizeof nv, "%.*s.nvtm", (int)(strlen(nm) - 5), nm);
        if (asset_of(r, nv) < 0) idx[n++] = i;
    }
    return n;
}

static int has_asset(void *rel, const char *name) { return asset_of(rel, name) >= 0; }

int models_release_asset(const models_release_t *r, const char *name) { return r && name ? asset_of(r, name) : -1; }

int models_offer_from(const models_release_t *r, int asset, const char *json, size_t len, models_set_t *o)
{
    if (asset < 0 || asset >= r->n) return -1;
    cJSON *m = cJSON_ParseWithLength(json, len);
    if (!m) return -1;
    int rc = set_of(m, r->a[asset].name, o, has_asset, (void *)r);
    for (int i = 0; rc == 0 && i < o->n_files; ++i) {
        int k = asset_of(r, o->file[i].name);
        if (k < 0) {
            rc = -1;
            break;
        }
        o->file[i] = r->a[k];
        if (!o->file[i].sha256[0] && manifest_sha(m, o->file[i].name))
            snprintf(o->file[i].sha256, sizeof o->file[i].sha256, "%s", manifest_sha(m, o->file[i].name));
        /* a file whose bytes nothing vouches for is not offered: the
         * engine loads these, and the download checks each one's hash */
        if (!o->file[i].sha256[0]) {
            rc = -1;
            break;
        }
        o->bytes += o->file[i].size;
    }
    cJSON_Delete(m);
    if (rc < 0) return -1;
    snprintf(o->tag, sizeof o->tag, "%s", r->tag);
    snprintf(o->published, sizeof o->published, "%s", r->published);
    snprintf(o->id, sizeof o->id, "%s/%s", r->tag, o->name);
    return 0;
}

/* ---- master's files and the face networks ------------------------------------------ */

const char *models_kind_name(int kind)
{
    return kind == MODELS_KIND_FACE ? "face" : kind == MODELS_KIND_FACE_EMB ? "face_embed" : "plates";
}

int models_face_kind(const char *name)
{
    if (!name) return MODELS_KIND_PLATES;
    static const struct {
        const char *file;
        int         kind;
    } k[] = { { MODELS_FACE, MODELS_KIND_FACE }, { MODELS_FACE_EMB, MODELS_KIND_FACE_EMB } };
    for (size_t i = 0; i < sizeof k / sizeof k[0]; ++i) {
        size_t stem = strlen(k[i].file) - 5;            /* less ".nvtm" */
        if (!strcmp(name, k[i].file) || (strlen(name) == stem && !strncmp(name, k[i].file, stem))) return k[i].kind;
    }
    return MODELS_KIND_PLATES;
}

/* A path in the tree a release's file could be: letters, digits and
 * ._-/ only (it goes into a URL as it is), not the compiler's, the
 * scripts', the workflows' or the licences' directories. */
static int tree_path_ok(const char *p)
{
    static const char *const skip[] = { ".", "nvtc/", "scripts/", "licenses/", "tests/" };
    for (size_t i = 0; i < sizeof skip / sizeof skip[0]; ++i)
        if (!strncmp(p, skip[i], strlen(skip[i]))) return 0;
    for (const char *c = p; *c; ++c)
        if (!isalnum((unsigned char)*c) && !strchr("._-/", *c)) return 0;
    return !strstr(p, "..") && !strstr(p, "/.");
}

int models_tree_parse(const char *json, size_t len, const char *raw_base, models_release_t *out)
{
    cJSON *t = cJSON_ParseWithLength(json, len);
    const cJSON *tree = cJSON_GetObjectItemCaseSensitive(t, "tree");
    if (!cJSON_IsArray(tree) || !raw_base) {
        cJSON_Delete(t);
        return -1;
    }
    memset(out, 0, sizeof *out);
    snprintf(out->tag, sizeof out->tag, MODELS_MASTER);
    out->unreleased = 1;
    const cJSON *e;
    cJSON_ArrayForEach(e, tree)
    {
        const char *path = jstr(e, "path"), *type = jstr(e, "type");
        const cJSON *sz = cJSON_GetObjectItemCaseSensitive(e, "size");
        if (out->n == MODELS_ASSETS) break;
        if (!path || !type || strcmp(type, "blob") || !cJSON_IsNumber(sz) || sz->valuedouble <= 0 || !tree_path_ok(path))
            continue;
        const char *base = strrchr(path, '/');
        base = base ? base + 1 : path;
        /* the compiler's calibration notes (<model>.nvtm.scales.json) are no
         * model's and no set's: not fetched as a candidate manifest */
        if (!plain(base) || strlen(base) >= MODELS_FILE || ends(base, ".scales.json") ||
            !(ends(base, ".nvtm") || ends(base, ".bin") || ends(base, ".json") || !strcmp(base, "SHA256SUMS")))
            continue;
        /* one of a name: the first the tree lists (it sorts by path) */
        int dup = 0;
        for (int i = 0; i < out->n && !dup; ++i) dup = !strcmp(out->a[i].name, base);
        if (dup) continue;
        models_file_t *f = &out->a[out->n];
        memset(f, 0, sizeof *f);
        if ((size_t)snprintf(f->url, sizeof f->url, "%s/%s", raw_base, path) >= sizeof f->url) continue;
        snprintf(f->name, sizeof f->name, "%s", base);
        f->size = (unsigned long long)sz->valuedouble;
        ++out->n;
    }
    cJSON_Delete(t);
    return out->n;
}

int models_sums_apply(models_release_t *r, const char *text, size_t len)
{
    int n = 0;
    const char *p = text, *end = text + len;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        const char *le = nl ? nl : end;
        char line[MODELS_FILE + 160];
        size_t l = (size_t)(le - p);
        if (l < sizeof line) {
            memcpy(line, p, l);
            line[l] = 0;
            if (l && line[l - 1] == '\r') line[--l] = 0;
            char hex[65] = "", *name = line + 64;
            int ok = l > 66 && (line[64] == ' ' || line[64] == '\t');
            for (int i = 0; ok && i < 64; ++i) ok = isxdigit((unsigned char)line[i]) != 0;
            if (ok) {
                memcpy(hex, line, 64);
                hex_lower(hex);
                while (*name == ' ' || *name == '\t') ++name;
                if (*name == '*') ++name;                       /* binary mode's mark */
                const char *b = strrchr(name, '/');
                b = b ? b + 1 : name;
                int k = asset_of(r, b);
                if (k >= 0 && !r->a[k].sha256[0]) {
                    snprintf(r->a[k].sha256, sizeof r->a[k].sha256, "%s", hex);
                    ++n;
                }
            }
        }
        p = le + 1;
    }
    return n;
}

int models_manifests_apply(models_release_t *r, const char *json, size_t len)
{
    cJSON *m = cJSON_ParseWithLength(json, len);
    int n = 0;
    const cJSON *model, *all = cJSON_IsObject(m) ? m : NULL;
    cJSON_ArrayForEach(model, all)
    {
        const cJSON *files = cJSON_GetObjectItemCaseSensitive(model, "files"), *f;
        if (!cJSON_IsObject(files)) continue;           /* a list of names says nothing of them */
        cJSON_ArrayForEach(f, files)
        {
            int k = f->string ? asset_of(r, f->string) : -1;
            if (k < 0 || r->a[k].sha256[0] || !cJSON_IsString(f) || strlen(f->valuestring) != 64) continue;
            int hex = 1;
            for (int i = 0; hex && i < 64; ++i) hex = isxdigit((unsigned char)f->valuestring[i]) != 0;
            if (!hex) continue;
            snprintf(r->a[k].sha256, sizeof r->a[k].sha256, "%s", f->valuestring);
            hex_lower(r->a[k].sha256);
            ++n;
        }
    }
    cJSON_Delete(m);
    return n;
}

int models_face_offer(const models_release_t *r, const char *file, const char *manifest, size_t len, models_set_t *o)
{
    int kind = models_face_kind(file), k = r && file ? asset_of(r, file) : -1;
    if (k < 0 || kind == MODELS_KIND_PLATES || !ends(file, ".nvtm")) return -1;
    memset(o, 0, sizeof *o);
    snprintf(o->name, sizeof o->name, "%.*s", (int)(strlen(file) - 5), file);
    o->kind = kind;
    o->file[0] = r->a[k];
    cJSON *m = manifest ? cJSON_ParseWithLength(manifest, len) : NULL;
    if (!o->file[0].sha256[0] && manifest_sha(m, file)) {
        snprintf(o->file[0].sha256, sizeof o->file[0].sha256, "%s", manifest_sha(m, file));
        hex_lower(o->file[0].sha256);
    }
    cJSON_Delete(m);
    /* the network the engine loads: nothing to check it against, no offer */
    if (!o->file[0].sha256[0]) return -1;
    o->n_files = 1;
    char j[MODELS_FILE + 8];
    snprintf(j, sizeof j, "%s.json", o->name);
    int jk = asset_of(r, j);
    if (jk >= 0 && r->a[jk].sha256[0]) o->file[o->n_files++] = r->a[jk];
    for (int i = 0; i < o->n_files; ++i) o->bytes += o->file[i].size;
    snprintf(o->tag, sizeof o->tag, "%s", r->tag);
    snprintf(o->published, sizeof o->published, "%s", r->published);
    snprintf(o->id, sizeof o->id, "%s/%s", r->tag, o->name);
    o->unreleased = r->unreleased;
    return 0;
}

int models_faces_all(models_set_t *out, int max)
{
    static const char *const files[] = { MODELS_FACE, MODELS_FACE_EMB };
    int n = 0;
    for (size_t i = 0; i < sizeof files / sizeof files[0] && n < max; ++i) {
        char p[MODELS_PATH + MODELS_FILE + 2];
        struct stat st;
        if (models_path(files[i], p, sizeof p) < 0 || stat(p, &st) < 0 || !S_ISREG(st.st_mode)) continue;
        models_set_t *s = &out[n++];
        memset(s, 0, sizeof *s);
        s->kind = models_face_kind(files[i]);
        snprintf(s->name, sizeof s->name, "%.*s", (int)(strlen(files[i]) - 5), files[i]);
        char *slash = strrchr(p, '/');
        snprintf(s->dir, sizeof s->dir, "%.*s", slash ? (int)(slash - p) : 0, p);
        models_file_t *f = &s->file[s->n_files++];
        snprintf(f->name, sizeof f->name, "%s", files[i]);
        f->size = (unsigned long long)st.st_size;
        unsigned long long isz = 0;
        char tag[32] = "";
        int known = models_index_get(s->dir, f->name, &isz, f->sha256, tag, sizeof tag) == 0;
        s->complete = !known || isz == f->size;
        if (!s->complete) snprintf(s->missing, sizeof s->missing, "%s", f->name);
        snprintf(s->tag, sizeof s->tag, "%s", known ? tag : "");
        /* its manifest beside it, where there is one (downloaded with it) */
        char j[MODELS_PATH + MODELS_FILE + 8];
        snprintf(j, sizeof j, "%s/%s.json", s->dir, s->name);
        if (stat(j, &st) == 0 && S_ISREG(st.st_mode)) {
            models_file_t *m = &s->file[s->n_files++];
            snprintf(m->name, sizeof m->name, "%s.json", s->name);
            m->size = (unsigned long long)st.st_size;
            models_index_get(s->dir, m->name, &isz, m->sha256, NULL, 0);
        }
        for (int k = 0; k < s->n_files; ++k) s->bytes += s->file[k].size;
    }
    return n;
}

/* ---- the index ---------------------------------------------------------------------- */

static cJSON *index_load(const char *dir)
{
    char p[MODELS_PATH + 32];
    snprintf(p, sizeof p, "%s/" MODELS_INDEX, dir);
    cJSON *j = json_file(p);
    if (!cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(j, "files"))) {
        cJSON_Delete(j);
        j = cJSON_CreateObject();
        if (j) cJSON_AddObjectToObject(j, "files");
    }
    return j;
}

int models_index_get(const char *dir, const char *name, unsigned long long *size, char sha[65], char *tag,
                     size_t tcap)
{
    cJSON *j = index_load(dir);
    const cJSON *f = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(j, "files"), name);
    const cJSON *sz = cJSON_GetObjectItemCaseSensitive(f, "size");
    int rc = -1;
    if (cJSON_IsNumber(sz)) {
        *size = (unsigned long long)sz->valuedouble;
        const char *h = jstr(f, "sha256"), *t = jstr(f, "tag");
        snprintf(sha, 65, "%s", h && strlen(h) == 64 ? h : "");
        if (tag) snprintf(tag, tcap, "%s", t ? t : "");
        rc = 0;
    }
    cJSON_Delete(j);
    return rc;
}

int models_index_put(const char *dir, const char *name, unsigned long long size, const char *sha, const char *tag)
{
    cJSON *j = index_load(dir);
    if (!j) return -1;
    cJSON *files = cJSON_GetObjectItemCaseSensitive(j, "files");
    cJSON_DeleteItemFromObjectCaseSensitive(files, name);
    if (size) {
        cJSON *f = cJSON_AddObjectToObject(files, name);
        cJSON_AddNumberToObject(f, "size", (double)size);
        cJSON_AddStringToObject(f, "sha256", sha ? sha : "");
        cJSON_AddStringToObject(f, "tag", tag ? tag : "");
    }
    char *t = cJSON_Print(j);
    cJSON_Delete(j);
    if (!t) return -1;
    char p[MODELS_PATH + 32], tmp[MODELS_PATH + 40];
    snprintf(p, sizeof p, "%s/" MODELS_INDEX, dir);
    snprintf(tmp, sizeof tmp, "%s/." MODELS_INDEX ".tmp", dir);
    /* a new file of its own: the directory may be a share others write,
     * and a link left at that name is not followed (O_EXCL) */
    unlink(tmp);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    FILE *f = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (fd >= 0 && !f) close(fd);
    int rc = -1;
    if (f) {
        rc = fputs(t, f) < 0 ? -1 : 0;
        if (fflush(f) || fsync(fileno(f))) rc = -1;
        if (rc == 0) fchmod(fileno(f), 0644);
        if (fclose(f)) rc = -1;
        if (rc == 0 && rename(tmp, p) < 0) rc = -1;
        if (rc < 0) unlink(tmp);
    }
    free(t);
    return rc;
}

const char *models_offer_state(const models_set_t *offer, const models_set_t *inst, int n)
{
    for (int i = 0; i < n; ++i) {
        if (strcmp(inst[i].name, offer->name)) continue;
        if (!inst[i].complete) return "partial";
        int same = 1, known = 1;
        for (int f = 0; f < offer->n_files; ++f) {
            const models_file_t *w = NULL;
            for (int k = 0; k < inst[i].n_files && !w; ++k)
                if (!strcmp(inst[i].file[k].name, offer->file[f].name)) w = &inst[i].file[k];
            if (!w) {
                same = 0;
                continue;
            }
            if (!w->sha256[0] || !offer->file[f].sha256[0]) known = 0;
            else if (strcmp(w->sha256, offer->file[f].sha256)) same = 0;
        }
        return !same ? "differs" : known ? "same" : "installed";
    }
    return "no";
}

/* ---- why a kind is not looked for -------------------------------------------------- */

/* Short: Recorder events shows them in a rule's row. */
void models_face_why(int installed, const char *hal_why, int checked, const char *tag, char *out, size_t cap)
{
    if (!cap) return;
    if (installed)
        snprintf(out, cap, "%s", hal_why && *hal_why ? hal_why : "The face model is not in use");
    else if (tag && !strcmp(tag, MODELS_MASTER))
        snprintf(out, cap, "No face model: download it in Plate models (from master, unreleased)");
    else if (tag && *tag)
        snprintf(out, cap, "No face model: download it in Plate models (release %.20s)", tag);
    else if (checked)
        snprintf(out, cap, "No face model: not published in a release or on master yet");
    else
        snprintf(out, cap, "No face model (" MODELS_FACE ")");
}

void models_plate_why(const char *set, int found, int room, unsigned have_kb, unsigned need_kb, int failed, char *out,
                      size_t cap)
{
    if (!cap) return;
    if (!room)
        snprintf(out, cap, "Too little video memory for plates: %u of %u MiB", have_kb >> 10, (need_kb + 1023) >> 10);
    else if (!found && set && *set)
        snprintf(out, cap, "Plate set %.47s is not installed: see Plate models", set);
    else if (!found)
        snprintf(out, cap, "No plate model set installed: see Plate models");
    else if (failed)
        snprintf(out, cap, "Plate set %.47s did not load (see the log)", set && *set ? set : "");
    else
        out[0] = 0;
}
