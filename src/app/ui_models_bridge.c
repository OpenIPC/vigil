/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_models_bridge.c — the models directory and the plate sets for the
 * screen (ui_model.h's ui_models_t), from models.h and mgmt_models.h: what
 * GET /api/v1/ai/models says, as C. */
#include "ui_models_bridge.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>

#include "cJSON.h"
#include "config.h"
#include "hal_detect.h"
#include "log.h"
#include "mgmt_models.h"
#include "models.h"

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
}

static void status_ui(ui_models_st_t *out)
{
    memset(out, 0, sizeof *out);
    vigil_config_t *c = malloc(sizeof *c);
    mgmt_models_status_t *st = malloc(sizeof *st);
    models_set_t *inst = calloc(SETS_MAX, sizeof *inst);
    if (!c || !st || !inst) goto out;
    config_get(c);
    snprintf(out->path, sizeof out->path, "%s", c->models.path);
    snprintf(out->plates, sizeof out->plates, "%s", c->models.plates);
    models_dir_kind_t kind;
    if (models_install_dir(out->install_dir, sizeof out->install_dir, &kind, out->install_error,
                           sizeof out->install_error) == 0) {
        snprintf(out->install_kind, sizeof out->install_kind, "%s", models_dir_kind_name(kind));
        struct statvfs vs;
        if (statvfs(out->install_dir, &vs) == 0) out->free_bytes = (unsigned long long)vs.f_bavail * vs.f_frsize;
    } else {
        out->install_dir[0] = 0;
    }
    hal_det_caps_t caps;
    hal_det_caps(&caps);
    out->engine_plates = (caps.kinds & HAL_DET_PLATE) != 0;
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
    mgmt_models_status(st);
    out->checking = st->checking;
    out->checked = st->checked;
    snprintf(out->check_error, sizeof out->check_error, "%s", st->check_error);
    for (int i = 0; i < st->n_offers && out->n_offers < UI_MODEL_SETS; ++i) {
        ui_model_set_t *o = &out->offers[out->n_offers++];
        set_of(o, &st->offers[i]);
        snprintf(o->state, sizeof o->state, "%s", models_offer_state(&st->offers[i], inst, n));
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

static int set_ui(const char *path, const char *plates, char *err, size_t cap)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "path", path ? path : "");
    cJSON_AddStringToObject(o, "plates", plates ? plates : "");
    char *t = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (!t) {
        snprintf(err, cap, "out of memory");
        return -1;
    }
    schema_errors_t errs = { 0 };
    config_rc_t rc = config_put_json("models", t, strlen(t), &errs);
    free(t);
    if (rc == CONFIG_OK || rc == CONFIG_EUNSYNCED) return 0;
    snprintf(err, cap, "%s", errs.n ? errs.e[0].msg : "not saved");
    return -1;
}

static const ui_models_t k_models = {
    .status = status_ui,
    .check = mgmt_models_check,
    .download = mgmt_models_download,
    .cancel = mgmt_models_cancel,
    .remove = mgmt_models_delete,
    .set = set_ui,
};

const ui_models_t *ui_models_model(void) { return &k_models; }
