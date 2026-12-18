/* SPDX-License-Identifier: GPL-3.0-or-later */
/* models.h — where the neural networks' files are, and the licence-plate
 * model sets (docs/detection.md, "Models").
 *
 * The models do not fit a 16 MB NOR flash image beside the firmware, so
 * vigild looks for them, by file name, in this order:
 *
 *   1. models.path, a directory of the user's (a mounted NFS share);
 *   2. vigil-models beside the recordings on each recording disk (as
 *      vigil-images, ai_img.h): every record target whose pool is mounted
 *      (rec_store_dirs), another recorder's too (played back, not
 *      recorded into: looked in all the same);
 *   3. the firmware's own, /usr/share/vigil/models (VIGIL_MODELS in the
 *      environment, else VIGIL_MODELS_DIR at build time).
 *
 * models_path is that lookup, for every loader (the detector's YOLO, the
 * plate reader's networks): any thread, cheap. A set of files that belong
 * together (a plate set: its manifest and the files it names) is read
 * from the directory its manifest was found in (models_path of the
 * manifest, then its directory).
 *
 * Downloads go to the first of 1 and 2 there is that vigild writes
 * (models_install_dir: not another recorder's disk, not a read-only
 * target): a
 * model set's files flat in that directory, as the releases name them, its
 * manifest written last, so a loader never finds a manifest whose files
 * are not all there yet.
 *
 * A plate set (OpenIPC/nvtnpu-models, scripts/lpr_set.py) is either
 *
 *   named        its manifest <name>.json names the rest ("files":
 *                spotter, stn, rec, decoder, region), each network a
 *                <file>.nvtm and the STN's pooled head <stn>_head.bin;
 *                majestic's lpr.model and models.plates pick it by name
 *                (release v3: lpr-world-v2);
 *   fixed names  lpr_spotter.nvtm, lpr_stn.nvtm, lpr_stn_head.bin,
 *                lpr_rec.nvtm, lpr_dec.bin, with lpr_recognizer.json
 *                (release v2's Russian set), which majestic reads where
 *                there is no manifest: named "lpr" here.
 *
 * The catalogue of what can be downloaded comes from the repository's
 * releases (GitHub's API: each release's assets, with their sizes and
 * sha256 digests) and the set manifests among them: models_releases_parse
 * and models_offer_from turn those documents into offers; src/sys fetches
 * them (mgmt_models.h). A model no release has yet (the face networks,
 * merged before a release was made) is looked for on master: its tree
 * (models_tree_parse) as a release of its own, tag "master", its files'
 * sha256 from master's SHA256SUMS (models_sums_apply), else from the
 * model's own manifest; such offers are marked unreleased.
 *
 * The face networks are offered as files of their own, beside the plate
 * sets (models_face_offer): the detector YuNet (MODELS_FACE) and the
 * recognizer SFace (MODELS_FACE_EMB), each with its manifest <name>.json
 * where there is one.
 */
#ifndef MODELS_H
#define MODELS_H

#include <stddef.h>

#include "config.h"

#define MODELS_DIR_NAME   "vigil-models"
#define MODELS_PATH       256
#define MODELS_DIRS       10                 /* models.path, a disk per target, the firmware's */
#define MODELS_FILE       64
#define MODELS_SET_FILES  12
#define MODELS_ASSETS     48
#define MODELS_INDEX      "vigil-models.json"     /* what vigild downloaded there: tag, sizes, hashes */
#define MODELS_FIXED_NAME "lpr"
#define MODELS_REPO       "OpenIPC/nvtnpu-models"
#define MODELS_FACE       "yunet-160x160.nvtm"   /* the face network (OpenIPC/nvtnpu-models' YuNet) */
#define MODELS_FACE_EMB   "sface-112.nvtm"       /* the face recognizer (OpenCV's SFace, compiled there) */
#define MODELS_MASTER     "master"               /* the tag of the files on master, not in a release */

/* What a set or offer is: a plate set, or one of the face networks. */
enum { MODELS_KIND_PLATES = 0, MODELS_KIND_FACE, MODELS_KIND_FACE_EMB };
/* "plates", "face", "face_embed". */
const char *models_kind_name(int kind);
/* The kind of a face network's file or name ("yunet-160x160.nvtm",
 * "sface-112"); MODELS_KIND_PLATES for anything else. */
int models_face_kind(const char *name);

/* The settings in force (main thread, each new generation). */
void models_apply(const vigil_config_t *c);

typedef enum { MODELS_DIR_CUSTOM = 0, MODELS_DIR_DISK, MODELS_DIR_BUILTIN } models_dir_kind_t;
const char *models_dir_kind_name(models_dir_kind_t k);      /* "custom", "disk", "firmware" */

typedef struct {
    models_dir_kind_t kind;
    char              path[MODELS_PATH];
    int               exists;                /* a directory there now */
    int               writable;              /* a disk's: recorded onto (not another recorder's, not read-only) */
} models_dir_t;

/* The directories looked in, in order: their number. A disk's for each
 * recording disk whose pool is mounted (ours or another recorder's);
 * models.path's when it is set. */
int models_dirs(models_dir_t out[MODELS_DIRS]);

/* The first existing `name` (a plain file name) in models_dirs' order,
 * into `out`: 0, or -1 (nowhere). Any thread. */
int models_path(const char *name, char *out, size_t cap);

/* Where downloads go: models.path when set, else the vigil-models of the
 * first disk recorded onto (not made here: the download makes it). 0 with
 * `out`, or -1 with `why` (no recording disk, only another recorder's or
 * read-only ones, a custom path that is not a directory). *kind may be
 * NULL. */
int models_install_dir(char *out, size_t cap, models_dir_kind_t *kind, char *why, size_t wcap);

/* The room free in `dir`, or (not there yet) in the directory it would be
 * made in: 0 with *bytes, or -1. */
int models_free_bytes(const char *dir, unsigned long long *bytes);

/* models.plates in force ("" none). */
void models_plates(char *out, size_t cap);

/* ---- plate sets ------------------------------------------------------------------- */

typedef struct {
    char               name[MODELS_FILE];
    unsigned long long size;                 /* the release's, or on disk */
    char               sha256[65];           /* lower-case hex; "" not known */
    char               url[320];             /* an offer's: where to download it */
} models_file_t;

typedef struct {
    char               name[48];             /* "lpr-world-v2", "lpr" */
    int                fixed;
    char               codes[64];            /* the countries it tells apart, "ru,cn,nl"; "" */
    int                n_files;              /* the manifest last */
    models_file_t      file[MODELS_SET_FILES];
    unsigned long long bytes;
    /* installed: */
    char               dir[MODELS_PATH];
    int                complete;             /* every file there, at its size where the index knows it */
    char               missing[MODELS_FILE]; /* not complete: the first file missing */
    char               tag[32];              /* the release it was downloaded from (the index); "" by hand */
    /* an offer: */
    char               id[80];               /* "<tag>/<name>" */
    char               published[24];        /* the release's date, "2026-12-10" */
    int                kind;                 /* MODELS_KIND_* */
    int                unreleased;           /* an offer from master's files, in no release yet */
} models_set_t;

/* The plate sets in directory `dir`, by name, at most `max`: their number. */
int models_sets_scan(const char *dir, models_set_t *out, int max);

/* The plate sets in every directory looked in; a name in an earlier
 * directory hides the same in a later one (models_path's order). */
int models_sets_all(models_set_t *out, int max);

/* Offer `offer` against the sets installed (`inst`, n): "no" (none of its
 * name), "same" (every file's sha256 the offer's), "differs" (a file not
 * the offer's: another release), "partial" (installed, files missing),
 * "installed" (its name, hashes not known: copied by hand). */
const char *models_offer_state(const models_set_t *offer, const models_set_t *inst, int n);

/* ---- the catalogue (pure) --------------------------------------------------------- */

typedef struct {
    char          tag[32];
    char          published[24];
    int           unreleased;               /* master's tree (models_tree_parse), not a release */
    int           n;
    models_file_t a[MODELS_ASSETS];         /* the release's assets */
} models_release_t;

/* GitHub's /repos/<repo>/releases document (an array): the releases, newest
 * first as it lists them, at most `max`. Their number, -1 not that. */
int models_releases_parse(const char *json, size_t len, models_release_t *out, int max);

/* The assets of release `r` that may be a set's manifest (a .json with no
 * .nvtm of the same name beside it: a network's own manifest has one).
 * Their indexes into r->a, at most `max`: their number. */
int models_manifest_candidates(const models_release_t *r, int *idx, int max);

/* The offer manifest r->a[asset] (its text `json`) makes: 0 with *o, -1
 * not a plate set's manifest, one naming a file the release lacks, or one
 * with a file whose sha256 neither the release nor the manifest gives. */
int models_offer_from(const models_release_t *r, int asset, const char *json, size_t len, models_set_t *o);

/* Asset `name` of release `r`: its index into r->a, or -1. */
int models_release_asset(const models_release_t *r, const char *name);

/* GitHub's /repos/<repo>/git/trees/master?recursive=1 document as a
 * release tagged MODELS_MASTER, unreleased: the files a release would
 * have (.nvtm, .bin, .json, SHA256SUMS; not the compiler's, the scripts',
 * the workflows'), each at raw_base/<its path>, with its size and no
 * sha256 yet. Its asset count, or -1 not a tree. */
int models_tree_parse(const char *json, size_t len, const char *raw_base, models_release_t *out);
/* A SHA256SUMS text ("<hex>  <name>" a line, sha256sum's) onto r's assets
 * that have no sha256 yet, by file name: how many it gave one. */
int models_sums_apply(models_release_t *r, const char *text, size_t len);
/* nvtnpu-models' manifests.json onto r's assets without a sha256, where a
 * model's "files" is an object of name: sha256 (a list says nothing):
 * how many it gave one. */
int models_manifests_apply(models_release_t *r, const char *json, size_t len);

/* The offer of face network `file` (MODELS_FACE, MODELS_FACE_EMB) in `r`:
 * the file and, last, its manifest <name>.json where `r` has it. A file's
 * sha256 is the release's, else the manifest's (`manifest`, its text, may
 * be NULL) record of it; the manifest without one of its own is left out
 * (the network is what is loaded). 0 with *o, -1 not in `r` or with no
 * sha256 to check it against. */
int models_face_offer(const models_release_t *r, const char *file, const char *manifest, size_t len, models_set_t *o);

/* The face networks in the directories looked in (models_path's order),
 * as sets of their own (kind, file and manifest, where, size, the tag the
 * index has): their number, at most `max`. */
int models_faces_all(models_set_t *out, int max);

/* ---- why a kind is not looked for (pure) ------------------------------------------ */

/* Faces not offered: why, for the screen and the API. `installed`: the
 * face model (MODELS_FACE) is in a models directory; then `hal_why`, the
 * platform's (it did not load). Otherwise what the catalogue says:
 * `checked` (it was fetched), `tag` where it offers the model ("" none:
 * neither a release nor master has it; MODELS_MASTER: master's files,
 * unreleased): none published yet, or that it can be downloaded. */
void models_face_why(int installed, const char *hal_why, int checked, const char *tag, char *out, size_t cap);

/* Plates not offered on a board that can read them: why. `set` the
 * chosen set (models.plates, "" none chosen), `found` a whole one is
 * there (the chosen, or any), `room` the memory set aside for detection
 * holds the plates' (`have_kb` of `need_kb`), `failed` its networks did
 * not load. The memory first: a download does not help there. */
void models_plate_why(const char *set, int found, int room, unsigned have_kb, unsigned need_kb, int failed, char *out,
                      size_t cap);

/* The index of what vigild downloaded into `dir` (MODELS_INDEX): file `name`'s
 * size and sha256 (and the release's tag) as it was downloaded. 0, -1 not
 * in it. */
int models_index_get(const char *dir, const char *name, unsigned long long *size, char sha[65], char *tag,
                     size_t tcap);
/* Record (or, with size 0, forget) file `name` there. 0, -1. */
int models_index_put(const char *dir, const char *name, unsigned long long size, const char *sha, const char *tag);

#endif /* MODELS_H */
