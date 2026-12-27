/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_mode_bridge.c — Operation > Mode's model (ui_model.h: ui_modes_t)
 * and each channel's kind and capabilities, from the platform's budgets
 * (hal_caps()->mode), the configuration and mgmt_mode.c. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "zero_stream.h"
#include "analog.h"
#include "chmode.h"
#include "config_mode.h"
#include "hal_detect.h"
#include "nvr_budget.h"
#include "playback.h"
#include "hal.h"
#include "mgmt.h"
#include "sys.h"
#include "ui_bridge.h"
#include "vg_thread.h"
#include "ui_i18n.h"

static const hal_mode_budget_t *g_override;
static hal_mode_budget_t        g_tmp;
static unsigned                 g_gen;      /* the generation g_cfg is of; 0: read it again */

void ui_mode_bridge_budget(const hal_mode_budget_t *b)
{
    g_override = b;
    g_gen = 0;                          /* the mode in force again, under these */
}

const hal_mode_budget_t *ui_mode_budget(void)
{
    return g_override ? g_override : chmode_budget(hal_caps(), CHANNEL_MAX, &g_tmp);
}

/* The configuration and the mode in force, kept until the next generation:
 * the pickers ask for every channel they draw. */
static const vigil_config_t *g_cfg;  /* the store's own (config_ref), not a copy */
static chmode_row_t          g_row;
static int                   g_chosen;

static const vigil_config_t *cfg(void)
{
    unsigned gen = config_generation();
    if (!g_cfg || gen != g_gen || !g_gen) {
        const vigil_config_t *c = config_ref(&gen);
        if (!c) return g_cfg;
        config_unref(g_cfg);
        g_cfg = c;
        g_gen = gen;
        g_chosen = config_mode_row(g_cfg, ui_mode_budget(), 0, &g_row, NULL, 0) == 1;
    }
    return g_cfg;
}

int ui_mode_channels(void)
{
    const vigil_config_t *c = cfg();
    if (!c) return 0;
    int n = chmode_row_channels(&g_row);
    if (hal_caps()->max_channels > 0 && n > hal_caps()->max_channels) n = hal_caps()->max_channels;
    return n > CHANNEL_MAX ? CHANNEL_MAX : n;
}

static int chan_analog(int ch)
{
    const vigil_config_t *c = cfg();
    return c ? config_chan_analog(c, &g_row, ch) : 0;
}

static unsigned chan_caps(int ch)
{
    const vigil_config_t *c = cfg();
    /* CHMODE_CAP_* and UI_CAP_* are the same bits. */
    return c ? config_chan_caps(c, &g_row, ch) : (unsigned)CHMODE_CAP_IP;
}

static int col_of(ui_mode_cat_t *o, const char *name)
{
    for (int i = 0; i < o->n_cols; ++i)
        if (!strcmp(o->cols[i], name)) return i;
    if (o->n_cols >= UI_MODE_COLS) return -1;
    snprintf(o->cols[o->n_cols], sizeof o->cols[0], "%s", name);
    return o->n_cols++;
}

static int catalogue(ui_mode_cat_t *o)
{
    memset(o, 0, sizeof *o);
    const hal_mode_budget_t *b = ui_mode_budget();
    unsigned total = 0, os = 0;
    mgmt_mode_mem_known(&total, &os);       /* not fw_printenv on the UI thread */
    chmode_row_t *rows = malloc(CHMODE_ROWS_MAX * sizeof *rows);
    if (!rows || !cfg()) {
        free(rows);
        return -1;
    }
    int n = chmode_catalogue(b, total, CHANNEL_MAX, rows, CHMODE_ROWS_MAX);
    if (n > UI_MODE_ROWS) n = UI_MODE_ROWS;
    o->dvr = b->analog_inputs > 0;
    o->chosen = g_chosen;
    o->restart = sys_managed();
    chmode_zero_t z;
    int zon = zero_stream_wanted(&z);
    if (zon) {
        unsigned rm = 0, ro = 0;
        char why[200];
        int room = chmode_zero_room(b, &g_row, total, b->split && total > os && os ? total - os : 0, &z, &rm, &ro, why,
                                    sizeof why);
        o->resplit = room == 1;
        if (room == 1)
            snprintf(o->zero_note, sizeof o->zero_note,
                     _("The zero channel's video stream is on, and the memory split in force has no room for it: "
                     "applying the mode in force again sets %u MB of video memory and %u MB for Linux."), rm, ro);
        else if (room < 0 && chmode_check(b, &g_row, total, CHANNEL_MAX, NULL, 0) == 0)
            snprintf(o->zero_note, sizeof o->zero_note, _("The zero channel's video stream is on but does not fit "
                                                        "the mode in force: %.150s."), why);
    }
    chmode_row_id(&g_row, o->current, sizeof o->current);
    chmode_row_label(b, &g_row, o->current_name, sizeof o->current_name);
    /* The columns: the analog formats from the largest, then the IP classes. */
    if (o->dvr) {
        for (int f = HAL_FMT_N - 1; f > HAL_FMT_NONE; --f)
            for (int i = 0; i < n; ++i)
                if (rows[i].analog && rows[i].afmt == (hal_fmt_t)f) {
                    col_of(o, chmode_fmt_name((hal_fmt_t)f));
                    break;
                }
        for (int f = HAL_FMT_NONE; f < HAL_FMT_N; ++f)
            for (int i = 0; i < n; ++i)
                if (rows[i].ip && rows[i].ipfmt == (hal_fmt_t)f) {
                    char name[16];
                    snprintf(name, sizeof name, "IP%s%s", f ? " " : "", chmode_fmt_name((hal_fmt_t)f));
                    col_of(o, name);
                    break;
                }
    }
    for (int i = 0; i < n; ++i) {
        ui_mode_row_t *r = &o->rows[o->n_rows++];
        chmode_row_id(&rows[i], r->id, sizeof r->id);
        chmode_row_label(b, &rows[i], r->name, sizeof r->name);
        r->verified = chmode_verified(b, &rows[i]);
        r->fps = (int)chmode_analog_fps(b, &rows[i]);
        r->current = chmode_row_eq(&rows[i], &g_row);
        r->no_zero = zon && chmode_check_zero(b, &rows[i], total, CHANNEL_MAX, &z, NULL, 0) < 0;
        if (!o->dvr) continue;
        if (rows[i].analog) {
            int k = col_of(o, chmode_fmt_name(rows[i].afmt));
            if (k >= 0) r->cells[k] = rows[i].analog;
        }
        if (rows[i].ip) {
            char name[16];
            snprintf(name, sizeof name, "IP%s%s", rows[i].ipfmt ? " " : "", chmode_fmt_name(rows[i].ipfmt));
            int k = col_of(o, name);
            if (k >= 0) r->cells[k] = rows[i].ip;
        }
    }
    free(rows);
    return 0;
}

/* ---- an NVR's trade (nvr_budget.h) ------------------------------------------------ */

static const hal_mem_budget_t *g_mem_override;

void ui_mode_bridge_mem(const hal_mem_budget_t *b) { g_mem_override = b; }

/* What the table judges its rows by (`tmp`: mgmt_mode_mem_budget's). */
static const hal_mem_budget_t *mem_budget(hal_mem_budget_t *tmp)
{
    return g_mem_override ? g_mem_override : mgmt_mode_mem_budget(ui_mode_budget(), hal_mem_budget(), tmp);
}

/* The networks as found (their files' arenas), read off the UI's thread
 * when the page asks; the board's defaults until then. */
static pthread_mutex_t g_mm_lock = PTHREAD_MUTEX_INITIALIZER;
static nvr_models_t    g_mm;
static int             g_mm_busy;

static void *models_main(void *arg)
{
    vg_thread_name("mode-models");
    (void)arg;
    nvr_models_t m;
    nvr_models_find(&m);
    pthread_mutex_lock(&g_mm_lock);
    g_mm = m;
    g_mm_busy = 0;
    pthread_mutex_unlock(&g_mm_lock);
    return NULL;
}

static void models_known(nvr_models_t *out)
{
    pthread_mutex_lock(&g_mm_lock);
    *out = g_mm;
    int start = !g_mm_busy && !g_mem_override;
    if (start) g_mm_busy = 1;
    pthread_mutex_unlock(&g_mm_lock);
    if (start) {
        pthread_t t;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&t, &at, models_main, NULL) != 0) g_mm_busy = 0;
        pthread_attr_destroy(&at);
    }
    /* the looks' times as measured */
    hal_det_caps_t c;
    hal_det_caps(&c);
    if (c.kinds) {
        out->det_us = c.look_us[0];
        if (c.kinds & HAL_DET_PLATE) out->plate_us = c.look_us[3];
        if (c.kinds & HAL_DET_FACE) out->face_us = c.look_us[4];
    }
}

static int catalogue_nvr(const char *res, const char *disp, int play, ui_mode_cat_t *o)
{
    if (catalogue(o) < 0) return -1;
    hal_mem_budget_t most;
    const hal_mem_budget_t *mb = mem_budget(&most);
    const vigil_config_t *c = cfg();
    if (o->dvr || !mb || !c) return 0;
    o->nvr = 1;
    snprintf(o->res_now, sizeof o->res_now, "%s", c->mode.max_res);
    snprintf(o->disp_now, sizeof o->disp_now, "%s", c->mode.display[0] ? c->mode.display : "live");
    o->pending = nvr_boot_pending(c->mode.max_res, c->mode.display, chmode_row_channels(&g_row)) ||
                 nvr_boot_play_pending(c->mode.play_n);
    /* the split in force short of what the mode, the zero channel's stream
     * and the connected cameras need */
    chmode_zero_t z;
    mgmt_mode_need_t need;
    const hal_mode_budget_t *mode_b = ui_mode_budget();
    const hal_mem_budget_t *own = hal_mem_budget();
    if (mgmt_mode_need(mode_b, own, &g_row, &c->mode, zero_stream_wanted(&z) ? &z : NULL,
                       mgmt_mode_cams_mb(mode_b, own, &g_row, c->mode.max_res, c->mode.display, c->mode.play_n), &need) == 0 &&
        need.is_short) {
        o->resplit = need.helps;
        if (need.helps)
            snprintf(o->zero_note, sizeof o->zero_note,
                     _("%u MB of video memory needed, %u MB set. Applying again sets %u MB and %u MB for Linux."),
                     need.need_mb, need.now_mb, need.mmz_mb, need.os_mb);
        else
            snprintf(o->zero_note, sizeof o->zero_note,
                     _("%u MB of video memory needed, %u MB is the most here: large cameras may show their sub-stream."),
                     need.need_mb, need.now_mb);
    }
    nvr_res_t cls[NVR_RES_N];
    int nc = nvr_classes(mb, cls, NVR_RES_N);
    for (int i = 0; i < nc && o->n_res < UI_NVR_RES; ++i) {
        snprintf(o->res[o->n_res], sizeof o->res[0], "%s", nvr_res_key(cls[i]));
        snprintf(o->res_name[o->n_res++], sizeof o->res_name[0], "%s", nvr_res_name(cls[i]));
    }
    /* the size asked for, else the one in force, else the default */
    nvr_res_t r = nvr_res_parse(res ? res : o->res_now);
    if (r == NVR_RES_NONE) r = nvr_res_default(mb);
    int d = nvr_disp_parse(disp ? disp : o->disp_now);
    if (d < 0) d = HAL_DISP_LIVE;
    snprintf(o->res_sel, sizeof o->res_sel, "%s", nvr_res_key(r));
    snprintf(o->disp_sel, sizeof o->disp_sel, "%s", nvr_disp_key(d));
    /* the playback: main streams at once, in force, else asked for */
    o->play_now = c->mode.play_n;
    int pn = play > 0 ? play : c->mode.play_n > 0 ? c->mode.play_n : 1;
    for (int k = 0; k < UI_NVR_KINDS && k < NVR_KINDS; ++k)
        snprintf(o->kinds[k], sizeof o->kinds[0], "%s", nvr_kind_name(k));
    o->video_mb = mb->video_kb / 1024;
    o->analytics = mb->analytics;
    o->estimated = !mb->measured;
    o->no_decoder = mb->max_decoders < 0;
    nvr_models_t m;
    models_known(&m);
    /* the rows: the table's counts the board takes */
    const hal_mode_budget_t *b = ui_mode_budget();
    int cap = b->channels_max > 0 ? b->channels_max : CHANNEL_MAX;
    if (cap > CHANNEL_MAX) cap = CHANNEL_MAX;
    int counts[8], n = nvr_counts(cap, counts, 8);
    int same_choice = !strcmp(o->res_sel, o->res_now) && !strcmp(o->disp_sel, o->disp_now);
    /* the counts offered: those some row fits at this size and display */
    o->n_play = nvr_play_offered(mb, &m, counts, n, r, d, o->play, UI_NVR_PLAYS);
    if (o->n_play && pn > o->play[o->n_play - 1]) pn = o->play[o->n_play - 1];
    o->play_sel = pn;
    o->n_rows = 0;
    for (int i = 0; i < n && o->n_rows < UI_MODE_ROWS; ++i) {
        ui_mode_row_t *row = &o->rows[o->n_rows++];
        memset(row, 0, sizeof *row);
        chmode_row_t cr = { 0, HAL_FMT_NONE, counts[i], HAL_FMT_NONE };
        chmode_row_id(&cr, row->id, sizeof row->id);
        chmode_row_name(&cr, row->name, sizeof row->name);
        row->verified = 1;
        row->in_force_count = chmode_row_eq(&cr, &g_row);
        row->current = same_choice && row->in_force_count;
        nvr_row_t nr;
        nvr_row_play(mb, &m, counts[i], r, d, pn < counts[i] ? pn : counts[i], &nr);
        row->nvr_fits = nr.fits;
        snprintf(row->nvr_why, sizeof row->nvr_why, "%s", nr.why);
        for (int k = 0; k < UI_NVR_KINDS && k < NVR_KINDS; ++k) {
            row->kind_fits[k] = nr.kind[k].fits;
            snprintf(row->kind_why[k], sizeof row->kind_why[0], "%s", nr.kind[k].why);
        }
        row->analysed = nr.analysed;
        row->look_ms = nr.look_ms;
        row->left_mb = nr.left_kb / 1024;
        row->dec_mb = nvr_dec_kb(&nr) / 1024;
        snprintf(row->dec_note, sizeof row->dec_note, "%s", nr.note);
        snprintf(row->rate_note, sizeof row->rate_note, "%s", nr.fits ? nr.rate_note : "");
        snprintf(row->play_note, sizeof row->play_note, "%s", nr.fits ? nr.play_note : "");
        row->play_subs = nr.fits ? nr.play_subs : 0;
    }
    return 0;
}

static void ref(const vigil_config_t *c, int slot, char *out, size_t cap)
{
    const char *name = slot < c->n_cameras ? c->cameras[slot].name : "";
    snprintf(out, cap, "D%02d%s%.38s", config_chan_no(c, &g_row, slot), name[0] ? "-" : "", name);    /* only IP cameras are taken off */
}

static int plan(const char *id, ui_mode_plan_t *o, char *err, size_t cap)
{
    memset(o, 0, sizeof *o);
    chmode_row_t row;
    if (chmode_row_parse(id, &row) < 0) {
        snprintf(err, cap, _("no such mode"));
        return -1;
    }
    chmode_plan_t p;
    hal_mem_budget_t most;
    if (mgmt_mode_preview_nvr(ui_mode_budget(), mem_budget(&most), &row, NULL, NULL, 0, &p, &o->mmz_mb, &o->os_mb, err,
                              cap) != MGMT_OK) return -1;
    const vigil_config_t *c = cfg();
    if (!c) return -1;
    o->moved = p.moved;
    size_t k = 0;
    int shown = 0;
    for (int i = 0; i < p.n_old && k < sizeof o->moves; ++i) {
        int to = p.new_of_old[i];
        if (to < 0 || to == i || !c->cameras[i].addr.protocol[0] || cam_is(&c->cameras[i].addr, "capture")) continue;
        if (shown++ == 3) {
            snprintf(o->moves + k, sizeof o->moves - k, _(" and %d more"), p.moved - 3);
            break;
        }
        k += (size_t)snprintf(o->moves + k, sizeof o->moves - k, _("%sCAM%d becomes CAM%d"), k ? ", " : "", i + 1, to + 1);
    }
    for (int i = 0; i < p.n_dropped && o->n_dropped < UI_MODE_DROPPED; ++i)
        ref(c, p.dropped[i], o->dropped[o->n_dropped++], sizeof o->dropped[0]);
    return 0;
}

/* Applying runs in a worker: fw_setenv (up to 10 s each), the
 * configuration's save and fw_printenv would hold the UI still. */
static struct {
    pthread_mutex_t lock;
    int             busy, done, rc;
    chmode_row_t    row;
    char            res[8], disp[8];    /* an NVR's trade ("": kept) */
    int             play;               /* ... main streams at once (0: kept) */
    char            msg[240];
} g_ap = { .lock = PTHREAD_MUTEX_INITIALIZER };

static void *apply_main(void *arg)
{
    vg_thread_name("mode-apply");
    (void)arg;
    char msg[240] = "";
    pthread_mutex_lock(&g_ap.lock);
    chmode_row_t row = g_ap.row;
    char res[8], disp[8];
    snprintf(res, sizeof res, "%s", g_ap.res);
    snprintf(disp, sizeof disp, "%s", g_ap.disp);
    int play = g_ap.play;
    pthread_mutex_unlock(&g_ap.lock);
    hal_mem_budget_t most;
    int rc = mgmt_mode_apply_nvr_play(ui_mode_budget(), mem_budget(&most), &row, res[0] ? res : NULL,
                                      disp[0] ? disp : NULL, play, "", msg, sizeof msg) == MGMT_OK
                 ? 0
                 : -1;
    pthread_mutex_lock(&g_ap.lock);
    g_ap.rc = rc;
    snprintf(g_ap.msg, sizeof g_ap.msg, "%s", msg);
    g_ap.busy = 0;
    g_ap.done = 1;
    pthread_mutex_unlock(&g_ap.lock);
    return NULL;
}

static int apply_nvr(const char *id, const char *res, const char *disp, int play, char *msg, size_t cap);

static int apply(const char *id, char *msg, size_t cap) { return apply_nvr(id, NULL, NULL, 0, msg, cap); }

static int apply_nvr(const char *id, const char *res, const char *disp, int play, char *msg, size_t cap)
{
    chmode_row_t row;
    msg[0] = 0;
    if (chmode_row_parse(id, &row) < 0) {
        snprintf(msg, cap, _("no such mode"));
        return -1;
    }
    pthread_mutex_lock(&g_ap.lock);
    if (g_ap.busy) {
        pthread_mutex_unlock(&g_ap.lock);
        snprintf(msg, cap, _("a mode is being applied already"));
        return -1;
    }
    g_ap.row = row;
    snprintf(g_ap.res, sizeof g_ap.res, "%s", res ? res : "");
    snprintf(g_ap.disp, sizeof g_ap.disp, "%s", disp ? disp : "");
    g_ap.play = play;
    g_ap.busy = 1;
    g_ap.done = 0;
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    int rc = pthread_create(&t, &at, apply_main, NULL);
    pthread_attr_destroy(&at);
    if (rc != 0) {
        g_ap.busy = 0;
        snprintf(msg, cap, _("cannot start it (no thread)"));
    }
    pthread_mutex_unlock(&g_ap.lock);
    return rc ? -1 : 0;
}

static int apply_poll(char *msg, size_t cap)
{
    pthread_mutex_lock(&g_ap.lock);
    int rc = g_ap.busy || !g_ap.done ? 1 : g_ap.rc;
    if (rc != 1) {
        snprintf(msg, cap, "%s", g_ap.msg);
        g_ap.done = 0;
    }
    pthread_mutex_unlock(&g_ap.lock);
    return rc;
}

static int auto_split(char *mode, size_t cap) { return mgmt_mode_auto_notice(mode, cap); }

static const ui_modes_t k_modes = { catalogue, catalogue_nvr, apply_nvr, plan, apply, apply_poll, auto_split };

/* ---- an analog camera's UTC control and color (analog.c) ---------------------- */

_Static_assert((int)UI_COAX_CMDS == (int)HAL_COAX_CMDS && (int)UI_COAX_MENU_CLOSE == (int)HAL_COAX_MENU_CLOSE &&
               (int)UI_COAX_PRESET3 == (int)HAL_COAX_PRESET3 && (int)UI_PICS == (int)HAL_PICS &&
               (int)UI_PIC_V_GAIN == (int)HAL_PIC_V_GAIN &&
               (int)UI_PIC_DEFAULT == (int)HAL_PIC_DEFAULT && (int)UI_CAP_COAX == (int)CHMODE_CAP_COAX &&
               (int)UI_CAP_PICTURE == (int)CHMODE_CAP_PICTURE && (int)UI_CAP_SIGNAL == (int)CHMODE_CAP_SIGNAL &&
               (int)UI_SIGS == (int)HAL_SIGS && (int)UI_SIG_CVI == (int)HAL_SIG_CVI &&
               (int)UI_SIG_CVBS == (int)HAL_SIG_CVBS,
               "ui_model.h numbers as hal_analog.h and chmode.h");

/* Channel `ch`'s input when it has capability `need`, else -1. */
static int chan_input(int ch, unsigned need)
{
    const vigil_config_t *c = cfg();
    if (!c || !(config_chan_caps(c, &g_row, ch) & need)) return -1;
    return config_chan_input(c, &g_row, ch);
}

static unsigned coax_cmds(int ch)
{
    int in = chan_input(ch, CHMODE_CAP_COAX);
    return in < 0 ? 0 : analog_cmds(in);
}

static int coax_send(int ch, int cmd)
{
    int in = chan_input(ch, CHMODE_CAP_COAX);
    return in < 0 ? ANALOG_EUNSUP : analog_coax_send(ch, in, cmd);
}

static void coax_last(int ch, ui_coax_last_t *out)
{
    analog_last_t l;
    analog_last(ch, &l);
    memset(out, 0, sizeof *out);
    out->seq = l.seq;
    out->cmd = l.cmd;
    snprintf(out->state, sizeof out->state, "%s", analog_last_state(l.state));
    snprintf(out->protocol, sizeof out->protocol, "%s", l.protocol);
}

static int pic_get(int ch, int *vals)
{
    /* chan_input first: it may take a new generation and let the one
     * before go, so the snapshot is read after it */
    if (chan_input(ch, CHMODE_CAP_PICTURE) < 0) return -1;
    const vigil_config_t *c = cfg();
    if (!c || ch >= c->n_cameras) return -1;
    memcpy(vals, c->cameras[ch].pic, sizeof c->cameras[ch].pic);
    return 0;
}

static int pic_preview(int ch, int which, int value)
{
    int in = chan_input(ch, CHMODE_CAP_PICTURE);
    return in < 0 ? -1 : analog_pic_set(in, which, value);
}

/* Saved as the API saves it (config_camera_analog); the main thread
 * applies the new generation (main.c apply_analog). */
static int pic_save(int ch, const int *vals)
{
    schema_errors_t errs = { 0 };
    config_rc_t rc = config_camera_analog(ch, vals, NULL, &errs);
    return rc == CONFIG_OK || rc == CONFIG_EUNSYNCED ? 0 : -1;
}

static int sig_get(int ch, int *want, int *now, unsigned *offered)
{
    int in = chan_input(ch, CHMODE_CAP_SIGNAL);     /* first: see pic_get */
    if (in < 0) return -1;
    const vigil_config_t *c = cfg();
    int w = ch < c->n_cameras ? analog_signal_by_name(c->cameras[ch].signal) : HAL_SIG_AUTO;
    *want = w < 0 ? HAL_SIG_AUTO : w;
    *now = analog_signal_now(in);
    *offered = analog_signal_caps(in);
    return 0;
}

/* Saved (config_camera_signal); the main thread applies it (main.c
 * apply_analog). */
static int sig_save(int ch, int sig)
{
    if (chan_input(ch, CHMODE_CAP_SIGNAL) < 0 || sig < 0 || sig >= HAL_SIGS) return -1;
    schema_errors_t errs = { 0 };
    config_rc_t rc = config_camera_signal(ch, analog_signal_name(sig), &errs);
    return rc == CONFIG_OK || rc == CONFIG_EUNSYNCED ? 0 : -1;
}

void ui_mode_bridge_init(ui_model_t *m)
{
    g_gen = 0;
    mgmt_mode_mem_sample();             /* the RAM's split, read once, off this thread */
    m->modes = &k_modes;
    m->chan_analog = chan_analog;
    m->chan_caps = chan_caps;
    m->coax_cmds = coax_cmds;
    m->coax_send = coax_send;
    m->coax_last = coax_last;
    m->pic_get = pic_get;
    m->pic_preview = pic_preview;
    m->pic_save = pic_save;
    m->sig_get = sig_get;
    m->sig_save = sig_save;
}
