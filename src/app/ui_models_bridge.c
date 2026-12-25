/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_models_bridge.c — the models directory and the plate sets for the
 * screen (ui_model.h's ui_models_t), from models.h and mgmt_models.h: what
 * GET /api/v1/ai/models says, as C. */
#include "ui_i18n.h"
#include "ui_models_bridge.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cJSON.h"
#include "config.h"
#include "hal_detect.h"
#include "log.h"
#include "mgmt_models.h"
#include "models.h"
#include "vg_thread.h"

#define SETS_MAX 16

static void set_of(ui_model_set_t *o, const models_set_t *s)
{
    memset(o, 0, sizeof *o);
    snprintf(o->name, sizeof o->name, "%s", s->name);
    snprintf(o->countries, sizeof o->countries, "%s", s->codes);
    snprintf(o->release, sizeof o->release, "%s", s->tag);
    snprintf(o->id, sizeof o->id, "%s", s->id);
    snprintf(o->published, sizeof o->published, "%s", s->published);
    o->bytes = s->bytes;
    o->fixed = s->fixed;
    o->complete = s->complete;
    snprintf(o->kind, sizeof o->kind, "%s", models_kind_name(s->kind));
    o->unreleased = s->unreleased;
}

static void status_ui(ui_models_st_t *out)
{
    memset(out, 0, sizeof *out);
    vigil_config_t *c = malloc(sizeof *c);
    mgmt_models_status_t *st = malloc(sizeof *st);
    models_set_t *inst = calloc(SETS_MAX, sizeof *inst), faces[UI_MODEL_FACES];
    if (!c || !st || !inst) goto out;
    config_get(c);
    snprintf(out->path, sizeof out->path, "%s", c->models.path);
    snprintf(out->plates, sizeof out->plates, "%s", c->models.plates);
    models_dir_kind_t kind;
    if (models_install_dir(out->install_dir, sizeof out->install_dir, &kind, out->install_error,
                           sizeof out->install_error) == 0) {
        snprintf(out->install_kind, sizeof out->install_kind, "%s", models_dir_kind_name(kind));
        models_free_bytes(out->install_dir, &out->free_bytes);
    } else {
        out->install_dir[0] = 0;
    }
    hal_det_caps_t caps;
    hal_det_caps(&caps);
    out->engine = caps.kinds != 0;
    out->engine_plates = (caps.kinds & HAL_DET_PLATE) != 0;
    if (out->engine && !out->engine_plates) snprintf(out->plates_why, sizeof out->plates_why, "%s", caps.why_plate);
    models_dir_t d[MODELS_DIRS];
    int nd = models_dirs(d), n = models_sets_all(inst, SETS_MAX);
    for (int i = 0; i < n && out->n_installed < UI_MODEL_SETS; ++i) {
        ui_model_set_t *o = &out->installed[out->n_installed++];
        set_of(o, &inst[i]);
        for (int k = 0; k < nd; ++k)
            if (!strcmp(d[k].path, inst[i].dir)) snprintf(o->where, sizeof o->where, "%s", models_dir_kind_name(d[k].kind));
        o->selected = !strcmp(inst[i].name, out->plates);
        o->removable = out->install_dir[0] && !strcmp(inst[i].dir, out->install_dir);
    }
    int nf = models_faces_all(faces, UI_MODEL_FACES);
    for (int i = 0; i < nf; ++i) {
        ui_model_set_t *o = &out->faces[out->n_faces++];
        set_of(o, &faces[i]);
        for (int k = 0; k < nd; ++k)
            if (!strcmp(d[k].path, faces[i].dir)) snprintf(o->where, sizeof o->where, "%s", models_dir_kind_name(d[k].kind));
        o->removable = out->install_dir[0] && !strcmp(faces[i].dir, out->install_dir);
    }
    mgmt_models_status(st);
    out->checking = st->checking;
    out->checked = st->checked;
    snprintf(out->check_error, sizeof out->check_error, "%s", st->check_error);
    for (int i = 0; i < st->n_offers && out->n_offers < UI_MODEL_SETS; ++i) {
        ui_model_set_t *o = &out->offers[out->n_offers++];
        set_of(o, &st->offers[i]);
        /* a face network against the face networks there, a set against the sets */
        int face = st->offers[i].kind != MODELS_KIND_PLATES;
        snprintf(o->state, sizeof o->state, "%s", models_offer_state(&st->offers[i], face ? faces : inst, face ? nf : n));
    }
    snprintf(out->dl_state, sizeof out->dl_state, "%s", mgmt_models_state_name(st->state));
    snprintf(out->dl_id, sizeof out->dl_id, "%s", st->id);
    snprintf(out->dl_file, sizeof out->dl_file, "%s", st->file);
    snprintf(out->dl_msg, sizeof out->dl_msg, "%s", st->msg);
    out->dl_file_no = st->file_no;
    out->dl_files = st->n_files;
    out->dl_percent = st->percent;
    out->dl_done = st->done;
    out->dl_total = st->total;
out:
    free(c);
    free(st);
    free(inst);
}

/* The screen asks once a second from LVGL's thread; the answer walks the
 * models directories (stat, statvfs, the manifests), and one of them may
 * be an NFS share that stopped answering. So a thread of its own looks and
 * the screen takes the last answer: it shows a share that hangs as one
 * that has not answered yet, and its input and drawing go on. */
static pthread_mutex_t g_scan_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_scan_cv = PTHREAD_COND_INITIALIZER;
static ui_models_st_t  g_scan;               /* the last answer */
static int             g_scan_have, g_scan_busy;

static void *scan_main(void *arg)
{
    vg_thread_name("models-scan");
    (void)arg;
    ui_models_st_t *st = malloc(sizeof *st);
    if (st) status_ui(st);
    pthread_mutex_lock(&g_scan_mu);
    if (st) {
        g_scan = *st;
        g_scan_have = 1;
    }
    g_scan_busy = 0;
    pthread_cond_broadcast(&g_scan_cv);
    pthread_mutex_unlock(&g_scan_mu);
    free(st);
    return NULL;
}

static void status_async(ui_models_st_t *out)
{
    pthread_mutex_lock(&g_scan_mu);
    int started = 0;
    if (!g_scan_busy) {
        pthread_t th;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &at, scan_main, NULL) == 0) g_scan_busy = started = 1;
        pthread_attr_destroy(&at);
    }
    /* the look just started is waited for a moment (the page's first, an
     * action's outcome); one still running from before (a share that
     * hangs) is not */
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 300 * 1000 * 1000;
    if (ts.tv_nsec >= 1000000000) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000;
    }
    while (started && g_scan_busy && pthread_cond_timedwait(&g_scan_cv, &g_scan_mu, &ts) == 0) {}
    if (g_scan_have) {
        *out = g_scan;
    } else {
        memset(out, 0, sizeof *out);
        snprintf(out->install_error, sizeof out->install_error, _("the models directories have not answered yet"));
    }
    pthread_mutex_unlock(&g_scan_mu);
}

static int set_ui(const char *path, const char *plates, char *err, size_t cap)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "path", path ? path : "");
    cJSON_AddStringToObject(o, "plates", plates ? plates : "");
    char *t = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (!t) {
        snprintf(err, cap, _("out of memory"));
        return -1;
    }
    schema_errors_t errs = { 0 };
    config_rc_t rc = config_put_json("models", t, strlen(t), &errs);
    free(t);
    if (rc == CONFIG_OK || rc == CONFIG_EUNSYNCED) return 0;
    snprintf(err, cap, "%s", errs.n ? errs.e[0].msg : _("not saved"));
    return -1;
}

static const ui_models_t k_models = {
    .status = status_async,
    .check = mgmt_models_check,
    .download = mgmt_models_download,
    .cancel = mgmt_models_cancel,
    .remove = mgmt_models_delete,
    .set = set_ui,
};

const ui_models_t *ui_models_model(void) { return &k_models; }
