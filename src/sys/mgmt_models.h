/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mgmt_models.h — the plate model sets and the face networks from
 * OpenIPC/nvtnpu-models' releases (and master's files where no release
 * has a model yet): the catalogue, downloading one into the models
 * directory, removing one (models.h; docs/detection.md, "Models").
 *
 * The catalogue is GitHub's list of the repository's releases (each
 * asset's size and sha256) and the set manifests among their assets,
 * then master's tree for what no release has (its files from
 * raw.githubusercontent.com, their sha256 from master's SHA256SUMS or
 * the model's manifest), fetched with curl like the firmware's manifest
 * (mgmt_fw.c).
 *
 * A download takes the set's files one at a time into the directory
 * models_install_dir names (made then, if missing), each into
 * ".<name>.part" (continued with curl -C - when it is there from an
 * earlier try, so a download stopped half way starts where it was), its
 * size and sha256 checked against the release's, then renamed into place;
 * the manifest last. A file already there is kept when its bytes hash to
 * the release's. One that would not fit the disk's free room is refused
 * before anything is fetched. A set downloaded again (a newer release, or
 * a file of it damaged) has its manifest withdrawn first, so no loader
 * reads it while its files change, and the manifest back last.
 *
 * The directory may be a share that others write: vigild opens what it
 * writes there without following links (curl writes into the .part vigild
 * opened, through its descriptor), and the catalogue's documents and
 * curl's logs go to a private directory of its own in /tmp (mkdtemp).
 * A download and a removal do not run at once.
 *
 * VIGIL_MODELS_API in the environment replaces https://api.github.com
 * (and then lets http:// and file:// through): the tests' local server;
 * master's files then come from its /raw/OpenIPC/nvtnpu-models/master
 * (VIGIL_MODELS_RAW, when set, instead).
 */
#ifndef MGMT_MODELS_H
#define MGMT_MODELS_H

#include <stddef.h>
#include <time.h>

#include "models.h"

#define MODELS_OFFERS 12                    /* plate sets, and the two face networks */

typedef enum { MM_IDLE = 0, MM_DOWNLOADING, MM_DONE, MM_FAILED, MM_CANCELLED } mm_state_t;
const char *mgmt_models_state_name(mm_state_t s);   /* "idle", "downloading", "done", "failed", "cancelled" */

typedef struct {
    /* the catalogue */
    int                checking;
    time_t             checked;                     /* 0: never */
    char               check_error[200];
    int                n_offers;
    models_set_t       offers[MODELS_OFFERS];
    char               face_tag[32];                /* where the face model (MODELS_FACE) is offered: the newest
                                                     * release with it, MODELS_MASTER, "" none */
    /* the download */
    mm_state_t         state;
    char               id[80];                      /* the offer's "<tag>/<name>" */
    char               dir[MODELS_PATH];
    char               file[MODELS_FILE];           /* the one being fetched now */
    int                file_no, n_files;            /* 1-based */
    unsigned long long done, total;                 /* bytes */
    int                percent;
    char               msg[240];                    /* the outcome, or a failure's reason */
    time_t             started, finished;
} mgmt_models_status_t;

/* Fetch the catalogue again (a thread; mgmt_models_status says when it is
 * there). 0, or -1 with `err`. */
int  mgmt_models_check(char *err, size_t cap);
/* Download offer `id` ("v3/lpr-world-v2", "master/yunet-160x160", from the
 * catalogue; checked first when there is none yet). `use`: a plate set's,
 * models.plates names it once it is there (it does anyway while
 * models.plates is empty); a face network is used wherever it is. 0 started, or -1 with
 * `err` (one under way, not in the catalogue, no directory, no room). */
int  mgmt_models_download(const char *id, int use, char *err, size_t cap);
void mgmt_models_cancel(void);
/* Remove the set `name` from the directory downloads go to (its manifest
 * first, then its files no other set there names), or a face network
 * ("yunet-160x160": its manifest, then the network). `dir_shown` (NULL or
 * "": not checked): the directory the question named; refused when
 * downloads go elsewhere now. 0, or -1 with `err`. */
int  mgmt_models_delete(const char *name, const char *dir_shown, char *err, size_t cap);
/* A copy (large: the caller's memory). */
void mgmt_models_status(mgmt_models_status_t *st);
/* Why faces are not looked for (models_face_why): the platform's `hal_why`
 * where the face model is in a models directory, else what the last
 * catalogue check found (none published, or the release that has it).
 * Looks in the models directories: not on the UI's thread. */
void mgmt_models_face_why(const char *hal_why, char *out, size_t cap);
/* vigild stops: a download is cancelled (its .part kept, to continue). */
void mgmt_models_shutdown(void);

#endif /* MGMT_MODELS_H */
