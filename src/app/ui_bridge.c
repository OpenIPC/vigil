/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_bridge.c — the UI's model (ui_model.h) on top of the core: channel
 * snapshots, the UI's own events cursor, the tiles, and the settings as
 * the configuration store and its schema hold them.
 *
 * The UI never includes the core; this file translates. Settings go
 * through config_put_json, the function behind PUT /api/v1/config/<section>,
 * so the on-screen UI and the HTTP API validate, save and apply a change
 * the same way, and the schema (config_schema.c) drives both. */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <sys/sysinfo.h>

#include "view_tiles.h"
#include "schema.h"
#include "zero_stream.h"
#include "audio_fmt.h"
#include "audio_out.h"
#include "alarm.h"
#include "hal_detect.h"
#include "recdet.h"
#include "yolo.h"
#include "aspect.h"
#include "buzzer.h"
#include "cam_io.h"
#include "cam_preview.h"
#include "camset.h"
#include "cJSON.h"
#include "channel.h"
#include "config.h"
#include "config_mode.h"
#include "nvr_budget.h"
#include "discovery.h"
#include "events.h"
#include "frontend.h"
#include "plate.h"
#include "hal.h"
#include "hal_display.h"
#include "hal_audio.h"
#include "link_ping.h"
#include "logs.h"
#include "log.h"
#include "ptz.h"
#include "talk_local.h"
#include "ui_ai_bridge.h"
#include "mgmt_models.h"
#include "ui_i18n.h"
#include "ui_models_bridge.h"
#include "ui_cam_bridge.h"
#include "ui_bridge.h"
#include "ui_logs.h"
#include "ui_play_bridge.h"

#ifndef VIGIL_VERSION
#define VIGIL_VERSION "dev"
#endif

#define FIELDS_MAX 48                   /* per section; sections_build checks */
_Static_assert(UI_MAX_ITEMS >= CONFIG_SCHED_MAX && UI_MAX_ITEMS >= CHANNEL_MAX && UI_MAX_ITEMS >= ALARM_RULES_MAX,
               "the UI holds every item of the longest section");

static ui_section_t *g_sections;
static uint64_t      g_ev_cursor;

/* The settings, held again when the generation moves: the settings pages
 * read field by field. The store's own copy (config_ref), not one more. */
static const vigil_config_t *g_cfg;
static unsigned              g_cfg_gen;

static const vigil_config_t *cfg(void)
{
    if (!g_cfg || config_generation() != g_cfg_gen) {
        unsigned gen;
        const vigil_config_t *c = config_ref(&gen);
        if (c) {
            config_unref(g_cfg);
            g_cfg = c;
            g_cfg_gen = gen;
        } else if (!g_cfg) {
            /* no memory for the store: a copy of the defaults, once */
            static vigil_config_t fallback;
            g_cfg_gen = config_get(&fallback);
            return &fallback;
        }
    }
    return g_cfg;
}

/* ---- live view -------------------------------------------------------------------- */

/* The UI's copies of the core's states and event bits. */
_Static_assert((int)UI_CH_EMPTY == (int)CH_EMPTY && (int)UI_CH_DISABLED == (int)CH_DISABLED &&
                   (int)UI_CH_LIVE == (int)CH_LIVE && (int)UI_CH_AUTH == (int)CH_AUTH &&
                   (int)UI_CH_ERROR == (int)CH_ERROR,
               "ui_ch_status_t follows ch_state_t");
_Static_assert((unsigned)UI_EV_MOTION == (unsigned)CH_EV_MOTION && (unsigned)UI_EV_HUMAN == (unsigned)CH_EV_HUMAN &&
                   (unsigned)UI_EV_FACE == (unsigned)CH_EV_FACE && (unsigned)UI_EV_VEHICLE == (unsigned)CH_EV_VEHICLE &&
                   (unsigned)UI_EV_LINE == (unsigned)CH_EV_LINE &&
                   (unsigned)UI_EV_INTRUSION == (unsigned)CH_EV_INTRUSION &&
                   (unsigned)UI_EV_VIDEO_LOSS == (unsigned)CH_EV_VIDEO_LOSS &&
                   (unsigned)UI_EV_TAMPER == (unsigned)CH_EV_TAMPER &&
                   (unsigned)UI_EV_ALARM_IN == (unsigned)CH_EV_ALARM_IN &&
                   (unsigned)UI_EV_OTHER == (unsigned)CH_EV_OTHER &&
                   (unsigned)UI_EV_ANIMAL == (unsigned)CH_EV_ANIMAL &&
                   (unsigned)UI_EV_LOITER == (unsigned)CH_EV_LOITER && (int)UI_EV_N == (int)CH_EV_TYPES,
               "UI_EV_* are CH_EV_*");

_Static_assert((int)UI_SIGNAL_UNKNOWN == (int)CH_SIG_UNKNOWN && (int)UI_SIGNAL_NONE == (int)CH_SIG_NONE &&
                   (int)UI_SIGNAL_ON == (int)CH_SIG_ON,
               "UI_SIGNAL_* are CH_SIG_*");

static void chan_status(int idx, ui_chan_t *st)
{
    channel_status_t cs;
    channels_status(idx, &cs);
    st->configured = cs.configured;
    st->live = cs.live;
    st->recording = cs.recording;
    st->status = (ui_ch_status_t)cs.status;         /* the same order (ui_model.h) */
    st->main_status = (ui_ch_status_t)cs.main_status;
    st->sub_status = (ui_ch_status_t)cs.sub_status;
    snprintf(st->main_state, sizeof st->main_state, "%s", cs.main_state);
    snprintf(st->sub_state, sizeof st->sub_state, "%s", cs.sub_state);
    snprintf(st->title, sizeof st->title, "%s", cs.title);
    st->own_name = cs.live && cs_draws_name(idx);
    st->events = cs.events;                         /* the same bits */
    snprintf(st->view, sizeof st->view, "%s", cs.view);
    snprintf(st->rec_state, sizeof st->rec_state, "%s", cs.rec_state);
    st->rec_bytes = cs.rec_bytes;
    snprintf(st->name, sizeof st->name, "%s", cs.name);
    snprintf(st->state, sizeof st->state, "%s", cs.state);
    snprintf(st->codec, sizeof st->codec, "%s", cs.codec != VG_CODEC_NONE ? vg_codec_name(cs.codec) : "");
    st->width = cs.width;
    st->height = cs.height;
    st->fps = cs.fps;
    st->main_kbps = cs.main_kbps;
    st->sub_kbps = cs.sub_kbps;
    st->main_w = cs.streams[0].width;
    st->main_h = cs.streams[0].height;
    st->sub_w = cs.streams[1].width;
    st->sub_h = cs.streams[1].height;
    st->main_fps = cs.streams[0].fps;
    st->sub_fps = cs.streams[1].fps;
    snprintf(st->main_codec, sizeof st->main_codec, "%s", cs.streams[0].codec == VG_CODEC_NONE ? "" : vg_codec_name(cs.streams[0].codec));
    snprintf(st->sub_codec, sizeof st->sub_codec, "%s", cs.streams[1].codec == VG_CODEC_NONE ? "" : vg_codec_name(cs.streams[1].codec));
    st->no_decoder = cs.no_decoder;
    st->main_capped = cs.main_capped;
    st->main_refused = cs.main_refused;
    st->slow_link = cs.slow_link;
    st->signal = cs.signal;
    snprintf(st->sig_label, sizeof st->sig_label, "%s", cs.signal_label);
    st->sig_seq = cs.signal_seq;
    st->audio[0] = 0;
    if (cs.audio.codec != VG_AUDIO_NONE)
        snprintf(st->audio, sizeof st->audio, _("%s %u kHz"), audio_codec_name(cs.audio.codec),
                 (cs.audio.rate + 500) / 1000);
}

static int next_event(ui_event_t *ev)
{
    event_t e;
    /* A camera's events are on its tile (icons, the alarm frame), not
     * news for the live view's toasts and flashes; a plate it read is. */
    do {
        if (!events_next(&g_ev_cursor, &e)) return 0;
        if (e.plate[0] || (e.cam_active && (e.cam_type & CH_EV_DETECTIONS & ~CH_EV_MOTION))) ui_ai_detection();
    } while (e.cam_type);
    ev->ch = e.ch;
    ev->time = e.time;
    snprintf(ev->text, sizeof ev->text, "%s", e.text);
    schema_clean_text(e.plate, ev->plate, sizeof ev->plate);
    return 1;
}

static void show_tiles(const ui_rect_t *r, int n)
{
    vg_rect_t tiles[CHANNEL_MAX];
    memset(tiles, 0, sizeof tiles);
    for (int i = 0; i < n && i < CHANNEL_MAX; ++i) tiles[i] = (vg_rect_t){ r[i].x, r[i].y, r[i].w, r[i].h };
    channels_set_tiles(tiles);
}

/* ui_zoom.h's UI_ZOOM_ONE: the HAL's unit, passed as it is. */
_Static_assert(VG_ZOOM_ONE == 65536, "UI_ZOOM_ONE");
static void zoom(int ch, const ui_rect_t *z)
{
    vg_rect_t r = z ? (vg_rect_t){ z->x, z->y, z->w, z->h } : (vg_rect_t){ 0, 0, 0, 0 };
    hal_display_set_zoom(ch, z ? &r : NULL);
}

static time_t now(void) { return time(NULL); }

static int settling(int ch) { return channels_settling(ch); }

/* ---- settings ---------------------------------------------------------------------- */

static const schema_section_t *ssec(int sec) { return &config_schema.sections[sec]; }

static int item_count(int sec)
{
    const schema_section_t *s = ssec(sec);
    if (!s->is_array) return 1;
    return *(const int *)(const void *)((const char *)cfg() + s->count_off);
}

static const char *field_at(int sec, int item, const schema_field_t *f)
{
    const schema_section_t *s = ssec(sec);
    const char *base = (const char *)cfg() + s->off;
    if (s->is_array) base += s->item_size * (size_t)(item < 0 ? 0 : item);
    return base + f->off;
}

static void get_value(int sec, int item, int field, char *buf, size_t cap)
{
    const schema_section_t *s = ssec(sec);
    if (field < 0 || field >= s->n_fields || (s->is_array && (item < 0 || item >= item_count(sec)))) {
        snprintf(buf, cap, "%s", "");
        return;
    }
    const schema_field_t *f = &s->fields[field];
    const char *p = field_at(sec, item, f);
    if (f->type == SCHEMA_STRING || f->type == SCHEMA_ENUM) {
        schema_redact_field(f, p - f->off, buf, cap);
    } else {
        int v = schema_int_get(f, p - f->off);
        snprintf(buf, cap, "%d", f->type == SCHEMA_BOOL ? !!v : v);
    }
}

/* One item's values as a JSON object, typed by the schema. A number that
 * does not parse goes as a string, so the store says what is wrong with
 * it, at its path. */
static cJSON *object_json(const schema_section_t *s, const char *const *v)
{
    cJSON *o = cJSON_CreateObject();
    for (int i = 0; o && i < s->n_fields; ++i) {
        const schema_field_t *f = &s->fields[i];
        cJSON *j;
        if (f->type == SCHEMA_INT) {
            char *end;
            long n = strtol(v[i], &end, 10);
            j = *v[i] && !*end ? cJSON_CreateNumber((double)n) : cJSON_CreateString(v[i]);
        } else if (f->type == SCHEMA_BOOL) {
            j = cJSON_CreateBool(!strcmp(v[i], "1"));
        } else {
            j = cJSON_CreateString(v[i]);
        }
        if (!j || !cJSON_AddItemToObject(o, f->key, j)) {
            cJSON_Delete(j);
            cJSON_Delete(o);
            return NULL;
        }
    }
    return o;
}

/* "cameras[1].url" -> item 1, the index of "url"; "record.segment" ->
 * item -1, the index of "segment"; anything else -> field -1. */
static void map_error(const schema_section_t *s, const schema_error_t *se, ui_error_t *ue)
{
    ue->item = -1;
    ue->field = -1;
    size_t kl = strlen(s->key);
    const char *p = se->path;
    if (!strncmp(p, s->key, kl)) {
        p += kl;
        if (*p == '[') {
            char *end;
            ue->item = (int)strtol(p + 1, &end, 10);
            p = *end == ']' ? end + 1 : "";
        }
        if (*p == '.') {
            const schema_field_t *f = schema_field(s, p + 1);
            if (f) ue->field = (int)(f - s->fields);
        }
    }
    if (ue->field >= 0 || !se->path[0])
        snprintf(ue->msg, sizeof ue->msg, "%s", se->msg);
    else
        snprintf(ue->msg, sizeof ue->msg, "%s: %s", se->path, se->msg);
}

static void one_error(ui_errors_t *errs, const char *msg)
{
    snprintf(errs->e[0].msg, sizeof errs->e[0].msg, "%s", msg);
    errs->e[0].item = errs->e[0].field = -1;
    errs->n = errs->total = 1;
}

static ui_save_rc_t save(int sec, int n_items, const char *const *values, const int *origin,
                         unsigned gen, ui_errors_t *errs)
{
    const schema_section_t *s = ssec(sec);
    cfg();                              /* the snapshot of the generation in force */
    memset(errs, 0, sizeof *errs);
    if (gen && g_cfg_gen != gen) {
        one_error(errs, _("the settings were changed elsewhere meanwhile"));
        return UI_SAVE_STALE;
    }
    cJSON *doc;
    if (s->is_array) {
        int stored = item_count(sec);
        doc = cJSON_CreateArray();
        for (int k = 0; doc && k < n_items; ++k) {
            const char *row[FIELDS_MAX];
            const char *const *v = values + (size_t)k * (size_t)s->n_fields;
            for (int i = 0; i < s->n_fields && i < FIELDS_MAX; ++i) {
                row[i] = v[i];
                /* An unchanged "***" stands for this item's own password:
                 * the store would take the first camera whose URL redacts
                 * the same way, maybe another one's, or the share of the
                 * same name, which a renamed one is not. */
                const schema_field_t *f = &s->fields[i];
                int o = origin ? origin[k] : -1;
                if (f->secret == SCHEMA_SECRET_URL && o >= 0 && o < stored) {
                    char red[1024];
                    const char *real = field_at(sec, o, f);
                    schema_redact_url(real, red, sizeof red);
                    if (!strcmp(red, v[i])) row[i] = real;
                } else if (f->secret == SCHEMA_SECRET && o >= 0 && o < stored && !strcmp(v[i], SCHEMA_REDACTED)) {
                    row[i] = field_at(sec, o, f);
                }
            }
            cJSON *o = object_json(s, row);
            if (!o || !cJSON_AddItemToArray(doc, o)) {
                cJSON_Delete(o);
                cJSON_Delete(doc);
                doc = NULL;
            }
        }
    } else {
        doc = object_json(s, values);
    }
    char *text = doc ? cJSON_PrintUnformatted(doc) : NULL;
    cJSON_Delete(doc);
    if (!text) {
        one_error(errs, _("out of memory"));
        return UI_SAVE_FAILED;
    }
    schema_errors_t se = { 0 };
    config_rc_t rc = config_put_json_at(s->key, text, strlen(text), gen, &se);
    /* It may hold camera passwords. */
    memset(text, 0, strlen(text));
    free(text);
    for (int i = 0; i < se.n && i < UI_ERRORS_MAX; ++i) map_error(s, &se.e[i], &errs->e[i]);
    errs->n = se.n < UI_ERRORS_MAX ? se.n : UI_ERRORS_MAX;
    errs->total = se.total;
    switch (rc) {
    case CONFIG_OK: return UI_SAVE_OK;
    case CONFIG_EINVAL: return UI_SAVE_INVALID;
    case CONFIG_EUNSYNCED: return UI_SAVE_UNSYNCED;
    case CONFIG_ESTALE: return UI_SAVE_STALE;
    default: return UI_SAVE_FAILED;
    }
}

static unsigned generation(void) { return config_generation(); }

_Static_assert(UI_VIEW_GRID == VIEW_GRID && UI_VIEW_TILES == VIEW_TILES_MAX && UI_VIEW_TILE_MIN == VIEW_TILE_MIN &&
                   UI_VIEWS_MAX == CONFIG_VIEWS,
               "ui_layout.h and view_tiles.h");

static int views_get(ui_view_t *v, int max)
{
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return 0;
    config_get(c);
    int n = 0;
    for (int i = 0; i < c->n_views && n < max; ++i) {
        view_tile_t t[VIEW_TILES_MAX];
        char msg[80];
        memset(&v[n], 0, sizeof v[n]);
        snprintf(v[n].name, sizeof v[n].name, "%s", c->views[i].name);
        v[n].n = view_tiles_parse(c->views[i].tiles, t, msg, sizeof msg);
        if (v[n].n < 0) v[n].n = 0;             /* checked as it was stored */
        for (int k = 0; k < v[n].n; ++k) v[n].t[k] = (ui_view_tile_t){ t[k].x, t[k].y, t[k].w, t[k].h, t[k].cam };
        ++n;
    }
    free(c);
    return n;
}

static int views_save(const ui_view_t *v, int n, const int *origin, char *err, size_t cap)
{
    vigil_config_t *c = malloc(sizeof *c);
    cJSON *doc = cJSON_CreateArray();
    char renamed[sizeof c->live.view] = "";
    snprintf(err, cap, "%s", "out of memory");
    if (!c || !doc) {
        free(c);
        cJSON_Delete(doc);
        return -1;
    }
    config_get(c);
    for (int i = 0; i < n; ++i) {
        view_tile_t t[VIEW_TILES_MAX];
        char tiles[sizeof c->views[0].tiles];
        for (int k = 0; k < v[i].n; ++k)
            t[k] = (view_tile_t){ v[i].t[k].x, v[i].t[k].y, v[i].t[k].w, v[i].t[k].h, v[i].t[k].cam };
        view_tiles_text(t, v[i].n, tiles, sizeof tiles);
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", v[i].name);
        cJSON_AddStringToObject(o, "tiles", tiles);
        cJSON_AddItemToArray(doc, o);
        int was = origin[i];
        if (was >= 0 && was < c->n_views && c->live.view[0] && !strcmp(c->views[was].name, c->live.view) &&
            strcmp(v[i].name, c->live.view))
            snprintf(renamed, sizeof renamed, "%s", v[i].name);
    }
    config_live_t live = c->live;
    free(c);
    char *text = cJSON_PrintUnformatted(doc);
    cJSON_Delete(doc);
    if (!text) return -1;
    schema_errors_t e = { 0 };
    config_rc_t rc = config_put_json("views", text, strlen(text), &e);
    cJSON_free(text);
    if (rc != CONFIG_OK && rc != CONFIG_EUNSYNCED) {
        snprintf(err, cap, "%s", e.n ? e.e[0].msg : "cannot save");
        return -1;
    }
    if (renamed[0]) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "layout", live.layout);      /* left out, they would be the defaults */
        cJSON_AddNumberToObject(o, "page", live.page);
        cJSON_AddStringToObject(o, "view", renamed);
        cJSON_AddBoolToObject(o, "ai_events", live.ai_events);
        cJSON_AddStringToObject(o, "ai_show", live.ai_show);
        text = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
        if (text) config_put_json("live", text, strlen(text), &e);
        cJSON_free(text);
    }
    return 0;
}

/* The schema as the UI's tables; built once, kept for the process. */
static int sections_build(void)
{
    int n = config_schema.n_sections;
    g_sections = calloc((size_t)n, sizeof *g_sections);
    if (!g_sections) return -1;
    for (int i = 0; i < n; ++i) {
        const schema_section_t *s = ssec(i);
        if (s->n_fields > FIELDS_MAX || s->max_items > UI_MAX_ITEMS) return -1;
        ui_field_t *fs = calloc((size_t)s->n_fields, sizeof *fs);
        if (!fs) return -1;
        for (int k = 0; k < s->n_fields; ++k) {
            const schema_field_t *f = &s->fields[k];
            ui_field_t *u = &fs[k];
            u->key = f->key;
            u->label = f->label ? f->label : f->key;
            u->help = f->help ? f->help : "";
            u->live = f->live;
            u->required = f->required;
            u->hidden = f->internal;
            u->secret = f->secret != SCHEMA_PLAIN;
            switch (f->type) {
            case SCHEMA_STRING:
                u->kind = UI_FIELD_STRING;
                u->max_len = (int)(f->codec ? f->codec->text_max : f->size - 1);
                u->def = f->def_str ? f->def_str : "";
                break;
            case SCHEMA_ENUM:
                u->kind = UI_FIELD_ENUM;
                u->values = f->values;
                u->def = f->def_str ? f->def_str : "";
                break;
            case SCHEMA_INT:
            case SCHEMA_BOOL: {
                u->kind = f->type == SCHEMA_INT ? UI_FIELD_INT : UI_FIELD_BOOL;
                u->min = f->min;
                u->max = f->max;
                char *d = malloc(16);
                if (!d) return -1;
                snprintf(d, 16, "%d", f->type == SCHEMA_BOOL ? !!f->def_int : f->def_int);
                u->def = d;
                break;
            }
            }
        }
        g_sections[i] = (ui_section_t){ .key = s->key, .label = s->label ? s->label : s->key,
                                        .help = s->help ? s->help : "", .is_array = s->is_array,
                                        /* cameras[i] is channel i + 1 (config_to_channels) */
                                        .slots = !strcmp(s->key, "cameras"),
                                        .max_items = s->max_items, .fields = fs,
                                        .n_fields = s->n_fields };
    }
    return 0;
}

/* ---- system page ------------------------------------------------------------------------ */

static long meminfo_kib(const char *key)
{
    FILE *f = fopen("/proc/meminfo", "r");
    char line[128];
    long v = -1;
    size_t kl = strlen(key);
    while (f && fgets(line, sizeof line, f))
        if (!strncmp(line, key, kl) && line[kl] == ':') {
            v = atol(line + kl + 1);
            break;
        }
    if (f) fclose(f);
    return v;
}

static long self_rss_kib(void)
{
    FILE *f = fopen("/proc/self/status", "r");
    char line[128];
    long v = -1;
    while (f && fgets(line, sizeof line, f))
        if (!strncmp(line, "VmRSS:", 6)) {
            v = atol(line + 6);
            break;
        }
    if (f) fclose(f);
    return v;
}

static int system_info(ui_info_t *info, int max)
{
    const hal_caps_t *c = hal_caps();
    int n = 0;
#define ADD(l, ...) do { if (n < max) { snprintf(info[n].label, sizeof info[n].label, "%s", l); \
        snprintf(info[n].value, sizeof info[n].value, __VA_ARGS__); ++n; } } while (0)
    ADD(_("Version"), _("vigild %s"), VIGIL_VERSION);
    ADD(_("Platform"), "%s", c->name);
    if (c->decoder)
        ADD(_("Decoder"), _("H.264 / H.265, up to %ux%u"), c->dec_max_w, c->dec_max_h);
    else
        ADD(_("Decoder"), "%s", _("none"));
    ADD(_("Channels"), "%d%s", c->max_channels ? c->max_channels : CHANNEL_MAX,
        c->capture ? _(" (local inputs)") : "");
    struct sysinfo si;
    if (sysinfo(&si) == 0) {
        long up = si.uptime;
        ADD(_("Uptime"), "%ld d %02ld:%02ld:%02ld", up / 86400, up / 3600 % 24, up / 60 % 60, up % 60);
    }
    long total = meminfo_kib("MemTotal"), avail = meminfo_kib("MemAvailable"), rss = self_rss_kib();
    if (total > 0 && avail >= 0)
        ADD(_("Memory"), _("%ld MB available of %ld MB; vigild uses %ld MB"), avail >> 10, total >> 10,
            rss > 0 ? rss >> 10 : 0);
    const vigil_config_t *k = cfg();
    int cams = 0, live = 0;
    for (int i = 0; i < CHANNEL_MAX; ++i) {
        channel_status_t st;
        channels_status(i, &st);
        cams += st.configured;
        live += st.configured && st.live;
    }
    ADD(_("Cameras"), _("%d configured, %d live"), cams, live);
    if (k->record.path[0]) {
        struct statvfs fs;
        if (statvfs(k->record.path, &fs) == 0)
            ADD(_("Recording"), _("%.48s: %llu MB free of %llu MB"), k->record.path,
                (unsigned long long)fs.f_bavail * fs.f_frsize >> 20,
                (unsigned long long)fs.f_blocks * fs.f_frsize >> 20);
        else
            ADD(_("Recording"), _("%.60s: not mounted"), k->record.path);
    } else {
        ADD(_("Recording"), "off");
    }
    ADD(_("Configuration"), _("%.48s, generation %u (applied %u)"), config_path(), config_generation(),
        config_applied());
    ADD(_("HTTP API"), "%s", k->api.listen[0] ? k->api.listen : "off");
#undef ADD
    return n;
}

/* ---- camera discovery --------------------------------------------------------------- */

_Static_assert(UI_DISC_NETIP == DISC_NETIP && UI_DISC_ONVIF == DISC_ONVIF && UI_DISC_DHIP == DISC_DHIP &&
                   UI_DISC_SADP == DISC_SADP,
               "UI_DISC_* are DISC_*");
_Static_assert(UI_DISC_MAX >= DISC_JOB_MAX && UI_DISC_MAX >= DISC_MAX, "the UI holds every result");
_Static_assert((int)UI_JOB_SCAN == (int)DISC_JOB_SCAN && (int)UI_JOB_AUTOADD == (int)DISC_JOB_AUTOADD &&
                   (int)UI_JOB_TEST == (int)DISC_JOB_TEST && (int)UI_JOB_PASSWORD == (int)DISC_JOB_PASSWORD &&
                   (int)UI_MANUAL_RTSP == (int)DISC_MANUAL_RTSP &&
                   (int)UI_MANUAL_DAHUA == (int)DISC_MANUAL_DAHUA &&
                   (int)UI_MANUAL_DAHUA_TCP == (int)DISC_MANUAL_DAHUA_TCP &&
                   (int)UI_MANUAL_HIK == (int)DISC_MANUAL_HIK && (int)UI_MANUAL_RTMP == (int)DISC_MANUAL_RTMP &&
                   (int)UI_MANUAL_RTMPS == (int)DISC_MANUAL_RTMPS &&
                   (int)UI_MANUAL_HLS == (int)DISC_MANUAL_HLS,
               "ui_job_kind_t follows disc_job_kind_t");

static void job_err(char *err, size_t cap)
{
    if (errno == EBUSY) snprintf(err, cap, _("Another search or change is running"));
    else if (errno == EAGAIN && disc_auth_wait() > 0)
        snprintf(err, cap, _("Too many refused passwords: try again in %d s"), disc_auth_wait());
    else if (errno == EINVAL) snprintf(err, cap, _("Check the values"));
    else snprintf(err, cap, _("Cannot start"));
}

static int disc_scan_ui(unsigned protos, char *err, size_t cap)
{
    disc_scan_opts_t o;
    memset(&o, 0, sizeof o);
    o.protos = protos;
    o.seconds = 4;
    int id = disc_scan(&o);
    if (id < 0) job_err(err, cap);
    return id;
}

static int disc_devices_ui(ui_disc_dev_t *out, int max)
{
    disc_device_t *d = malloc(DISC_MAX * sizeof *d);
    if (!d) return 0;
    /* The settings' snapshot for every device's "on channel N", not a copy
     * per device: the screen asks again each time a scan hears news. */
    const vigil_config_t *c = cfg();
    unsigned last = disc_last_scan();
    int n = disc_devices(d, DISC_MAX);
    if (n > max) n = max;
    for (int i = 0; i < n; ++i) {
        ui_disc_dev_t *u = &out[i];
        memset(u, 0, sizeof *u);
        snprintf(u->key, sizeof u->key, "%s", d[i].mac[0] ? d[i].mac : d[i].ip);
        snprintf(u->ip, sizeof u->ip, "%s", d[i].ip);
        snprintf(u->mac, sizeof u->mac, "%s", d[i].mac);
        snprintf(u->mask, sizeof u->mask, "%s", d[i].mask);
        snprintf(u->gateway, sizeof u->gateway, "%s", d[i].gateway);
        snprintf(u->vendor, sizeof u->vendor, "%s", d[i].vendor);
        snprintf(u->model, sizeof u->model, "%s", d[i].model);
        snprintf(u->name, sizeof u->name, "%s", d[i].name);
        u->protos = d[i].protos;
        u->port = d[i].protos & DISC_NETIP ? d[i].netip_port : d[i].http_port;
        for (int k = 0; k < c->n_cameras && d[i].ip[0] && !u->channel; ++k) {
            if (!strcmp(c->cameras[k].addr.host, d[i].ip)) u->channel = k + 1;
        }
        u->stale = last && d[i].scan != last;
    }
    free(d);
    return n;
}

static unsigned disc_gen_ui(void) { return disc_generation(); }

static int disc_stop_ui(void) { return disc_scan_stop(); }

static void disc_job_ui(ui_disc_job_t *out)
{
    disc_job_t *j = malloc(sizeof *j);
    memset(out, 0, sizeof *out);
    if (!j) return;
    disc_job_get(j);
    out->id = j->id;
    out->kind = (ui_job_kind_t)j->kind;
    out->running = j->running;
    out->dry_run = j->dry_run;
    out->progress = j->progress;
    out->found = j->found;
    snprintf(out->msg, sizeof out->msg, "%s", j->msg);
    out->n = j->n;
    for (int i = 0; i < j->n; ++i) {
        const disc_result_t *r = &j->r[i];
        ui_disc_res_t *u = &out->r[i];
        snprintf(u->key, sizeof u->key, "%s", r->key);
        snprintf(u->ip, sizeof u->ip, "%s", r->ip);
        snprintf(u->new_ip, sizeof u->new_ip, "%s", r->new_ip);
        u->proto = r->proto;
        u->channel = r->channel;
        u->done = r->done;
        u->ok = r->done && r->rc == DISC_OK;
        u->reprobed = r->reprobed;
        snprintf(u->msg, sizeof u->msg, "%s", r->msg);
        if (r->done && r->rc != DISC_OK) snprintf(u->error, sizeof u->error, "%s", disc_rc_name(r->rc));
        snprintf(u->codec, sizeof u->codec, "%s", r->codec);
        u->width = r->width;
        u->height = r->height;
    }
    free(j);
}

static int disc_ip_ui(const ui_disc_ip_t *items, int n, const char *start, const char *mask, const char *gw,
                      const char *user, const char *pass, int dry_run, char *err, size_t cap)
{
    disc_ip_item_t *it = calloc((size_t)(n > 0 ? n : 1), sizeof *it);
    if (!it) return -1;
    for (int i = 0; i < n; ++i) {
        snprintf(it[i].key, sizeof it[i].key, "%s", items[i].key);
        snprintf(it[i].ip, sizeof it[i].ip, "%s", items[i].ip);
    }
    int id = disc_ip_job(it, n, start, mask, gw, user, pass, dry_run);
    if (id < 0) job_err(err, cap);
    free(it);
    return id;
}

static int disc_assign_ui(const char *key, int channel, const char *user, const char *pass, int replace,
                          char *err, size_t cap)
{
    int id = disc_assign_job(key, channel, 0, user, pass, "", replace);
    if (id < 0) job_err(err, cap);
    return id;
}

static int disc_password_ui(const char *const *keys, int n, unsigned proto, const char *user, const char *pass,
                            const char *newpw, char *err, size_t cap)
{
    int id = disc_password_job(keys, n, proto, user, pass, newpw);
    if (id < 0) job_err(err, cap);
    return id;
}

static int disc_autoadd_ui(const char *user, const char *pass, char *err, size_t cap)
{
    int id = disc_autoadd_job(user, pass);
    if (id < 0) job_err(err, cap);
    return id;
}

static void manual_to_core(const ui_manual_t *u, disc_manual_t *m)
{
    memset(m, 0, sizeof *m);
    m->kind = (disc_manual_kind_t)u->kind;
    snprintf(m->host, sizeof m->host, "%s", u->host);
    m->port = u->port;
    snprintf(m->user, sizeof m->user, "%s", u->user);
    snprintf(m->pass, sizeof m->pass, "%s", u->pass);
    m->dev_channel = u->dev_channel;
    snprintf(m->main_path, sizeof m->main_path, "%s", u->main_path);
    snprintf(m->sub_path, sizeof m->sub_path, "%s", u->sub_path);
    m->stored = u->stored;
    snprintf(m->transport, sizeof m->transport, "%s", u->transport);
    m->time_sync = u->time_sync;
    snprintf(m->extra.events, sizeof m->extra.events, "%s", u->events);
    snprintf(m->extra.snapshot, sizeof m->extra.snapshot, "%s", u->snapshot);
    m->extra.http_port = u->http_port;
}

static int disc_test_ui(const ui_manual_t *u, char *err, size_t cap)
{
    disc_manual_t m;
    manual_to_core(u, &m);
    int id = disc_test_job(&m);
    if (id < 0) job_err(err, cap);
    volatile char *w = (volatile char *)&m;
    for (size_t i = 0; i < sizeof m; ++i) w[i] = 0;
    return id;
}

static int disc_assign_manual_ui(const ui_manual_t *u, int channel, const char *name, int replace, char *err,
                                 size_t cap)
{
    disc_manual_t m;
    manual_to_core(u, &m);
    int id = disc_assign_manual_job(&m, channel, name, replace);
    if (id < 0) job_err(err, cap);
    volatile char *w = (volatile char *)&m;
    for (size_t i = 0; i < sizeof m; ++i) w[i] = 0;
    return id;
}

static int disc_edit_manual_ui(const ui_manual_t *u, int channel, const char *name, char *err, size_t cap)
{
    disc_manual_t m;
    if (u) manual_to_core(u, &m);
    int id = disc_edit_manual_job(u ? &m : NULL, channel, name);
    if (id < 0) job_err(err, cap);
    volatile char *w = (volatile char *)&m;
    for (size_t i = 0; u && i < sizeof m; ++i) w[i] = 0;
    return id;
}

/* ---- the output ------------------------------------------------------------------- */

static int out_modes(ui_mode_t *out, int max)
{
    vg_mode_t v[UI_MODES_MAX];
    int n = hal_display_modes(v, max < UI_MODES_MAX ? max : UI_MODES_MAX);
    for (int i = 0; i < n; ++i) out[i] = (ui_mode_t){ (int)v[i].w, (int)v[i].h, (int)v[i].hz };
    return n;
}

static void out_mode(ui_mode_t *cur)
{
    vg_mode_t v;
    hal_display_mode(&v);
    *cur = (ui_mode_t){ (int)v.w, (int)v.h, (int)v.hz };
}

static int out_auto(ui_mode_t *m)
{
    vg_mode_t v;
    int mon = hal_display_preferred(&v) == 0;
    if (!mon) v = (vg_mode_t){ SCREEN_W, SCREEN_H, 60 };    /* main.c's apply_output */
    *m = (ui_mode_t){ (int)v.w, (int)v.h, (int)v.hz };
    return mon;
}

static int out_set(const ui_mode_t *m)
{
    if (m->w <= 0 || m->h <= 0 || m->hz <= 0) return -1;
    vg_mode_t v = { (unsigned)m->w, (unsigned)m->h, (unsigned)m->hz };
    return hal_display_set_mode(&v);
}

/* ---- the output's adjustments: previews, the same calls main.c makes on a save ------- */

static unsigned out_adj_caps(void)
{
    const hal_caps_t *c = hal_caps();
    return (c->margins ? UI_OUT_MARGINS : 0u) | (c->picture ? UI_OUT_PICTURE : 0u) |
           (c->audio_out ? UI_OUT_AUDIO : 0u) | (c->tv_out ? UI_OUT_TV : 0u);
}

static int ui_depth(void) { return hal_caps()->ui_depth; }

static unsigned pct(int v) { return v < 0 ? 0u : v > OVERSCAN_MAX_PCT ? OVERSCAN_MAX_PCT : (unsigned)v; }

static int out_margins(int top, int bottom, int left, int right)
{
    vg_margins_t m = { pct(top), pct(bottom), pct(left), pct(right) };
    return hal_display_set_margins(&m);
}

static int out_picture(const char *preset)
{
    vg_picture_t p;
    if (picture_preset(preset, &p) < 0) return -1;
    return hal_display_set_picture(&p);
}

static int out_tv(const char *standard, int margin)
{
    int std = !strcmp(standard, "pal") ? HAL_TV_PAL : !strcmp(standard, "ntsc") ? HAL_TV_NTSC : HAL_TV_OFF;
    return hal_display_set_tv(std, pct(margin));
}

static int out_volume(int volume, int mute)
{
    return hal_audio_set_volume(volume < 0 ? 0u : volume > 100 ? 100u : (unsigned)volume, mute);
}

/* ---- PTZ ---------------------------------------------------------------------------------- */

_Static_assert((int)UI_PTZ_READY == (int)PTZ_READY && (int)UI_PTZ_ERROR == (int)PTZ_ERROR &&
                   (unsigned)UI_PTZ_CAP_PAN_TILT == (unsigned)PTZ_CAP_PAN_TILT &&
                   (unsigned)UI_PTZ_CAP_HOME == (unsigned)PTZ_CAP_HOME &&
                   (unsigned)UI_PTZ_CAP_IRIS == (unsigned)PTZ_CAP_IRIS && UI_PTZ_PRESETS == PTZ_PRESETS_MAX,
               "ui_ptz_t follows ptz_info_t");

/* ---- talking to a camera from the recorder (talk_local.h) ---------------------------- */

static int talk_start_ui(int ch, const char *user, char *why, size_t cap)
{
    char owner[TALK_OWNER_LEN];
    snprintf(owner, sizeof owner, _("%s (screen)"), user && user[0] ? user : _("the recorder"));
    char who[TALK_OWNER_LEN];
    int rc = talk_local_start(ch, owner, who, sizeof who);
    if (rc == TALK_OK) return 0;
    if (rc == TALK_EBUSY) snprintf(why, cap, _("%s is talking to this camera"), who);
    else if (rc == TALK_ENOTALK) snprintf(why, cap, _("No talk: %s"), who);
    else snprintf(why, cap, "%s", who[0] ? who : talk_rc_text(rc));
    return -1;
}

static void talk_get_ui(int ch, ui_talk_t *out)
{
    memset(out, 0, sizeof *out);
    talk_info_t in;
    if (talk_info(ch, &in, 1) < 0) return;
    out->supported = in.state == TALK_READY ? 1 : in.state == TALK_NONE || in.state == TALK_OFF ? 0 : -1;
    if (out->supported == 0) snprintf(out->error, sizeof out->error, "%s", in.error);
    talk_local_t l;
    talk_local_state(&l);
    if (l.ch == ch) {
        out->state = l.st.state == TALK_S_TALKING ? UI_TALK_TALKING : UI_TALK_CONNECTING;
        snprintf(out->codec, sizeof out->codec, "%s", audio_codec_name(l.st.codec));
        out->level = l.level;
    } else {
        if (l.error[0]) snprintf(out->error, sizeof out->error, "%s", l.error);
        if (in.busy) {
            out->busy = 1;
            snprintf(out->who, sizeof out->who, "%s", in.owner);
        }
    }
}

static int ptz_info_ui(int ch, ui_ptz_t *out)
{
    static ptz_info_t i;                /* the UI's thread only */
    memset(out, 0, sizeof *out);
    if (ptz_info(ch, &i) < 0) return -1;
    out->state = (ui_ptz_state_t)i.state;
    snprintf(out->backend, sizeof out->backend, "%s", ptz_backend_name(i.backend));
    out->caps = i.caps;
    snprintf(out->error, sizeof out->error, "%s", i.error);
    out->error_seq = i.error_seq;
    out->n_presets = i.n_presets;
    for (int k = 0; k < i.n_presets && k < UI_PTZ_PRESETS; ++k) {
        snprintf(out->presets[k].token, sizeof out->presets[k].token, "%s", i.presets[k].token);
        snprintf(out->presets[k].name, sizeof out->presets[k].name, "%s", i.presets[k].name);
    }
    out->tours = i.tours;
    out->moving = i.moving;
    out->gen = i.gen;
    return 0;
}

static int ptz_lens_ui(int ch, int what, double dir, int hold_ms)
{
    return what == UI_PTZ_IRIS ? ptz_iris(ch, dir, hold_ms) : ptz_focus(ch, dir, hold_ms);
}

static int ptz_preset_ui(int ch, int op, const char *token, const char *name)
{
    switch (op) {
    case UI_PTZ_PRESET_GOTO:   return ptz_preset_goto(ch, token);
    case UI_PTZ_PRESET_SET:    return ptz_preset_set(ch, token, name);
    case UI_PTZ_PRESET_REMOVE: return ptz_preset_remove(ch, token);
    case UI_PTZ_PRESET_RENAME: return ptz_preset_rename(ch, token, name);
    }
    return PTZ_EINVAL;
}

/* ---- alarms (alarm.h) ----------------------------------------------------------------- */

_Static_assert((unsigned)UI_ALARM_ACT_POPUP == (unsigned)ALARM_ACT_POPUP &&
                   (unsigned)UI_ALARM_ACT_PTZ == (unsigned)ALARM_ACT_PTZ &&
                   (int)UI_ALARM_N_ACTS == (int)ALARM_N_ACTS && (int)UI_ALARMS_MAX == (int)ALARM_ACTIVE_MAX &&
                   (int)UI_ALARM_HIST == (int)ALARM_HISTORY && (int)UI_ALARM_START == (int)ALARM_REC_START &&
                   (int)UI_ALARM_ACK == (int)ALARM_REC_ACK && (int)UI_ALARM_NOTE_TOAST == (int)ALARM_UI_TOAST &&
                   (int)UI_ALARM_NOTE_TOUR == (int)ALARM_UI_TOUR && (unsigned)UI_ALARM_ACT_TOUR == (unsigned)ALARM_ACT_TOUR &&
                   (int)UI_EVC_ERROR == (int)CIO_ERROR,
               "the UI's alarm bits and kinds are the core's");

static int alarms_list_ui(ui_alarm_t *out, int max)
{
    alarm_entry_t l[ALARM_ACTIVE_MAX];
    int n = alarm_list(l, max < ALARM_ACTIVE_MAX ? max : ALARM_ACTIVE_MAX);
    for (int i = 0; i < n; ++i) {
        ui_alarm_t *u = &out[i];
        memset(u, 0, sizeof *u);
        u->id = l[i].id;
        u->src = l[i].src;
        u->ch = l[i].ch;
        u->active = l[i].active;
        u->armed = l[i].armed;
        u->latched = l[i].latched;
        u->acked = l[i].acked;
        u->cooled = l[i].cooled;
        u->actions = l[i].actions;
        u->start = l[i].start;
        u->end = l[i].end;
        snprintf(u->detail, sizeof u->detail, "%s", l[i].detail);
    }
    return n;
}

static int alarms_history_ui(ui_alarm_rec_t *out, int max)
{
    static alarm_rec_t h[ALARM_HISTORY];
    int k = 0;
    alarm_rec_t r;
    for (uint64_t cur = 0; alarm_next(&cur, &r);) h[k++ % ALARM_HISTORY] = r;
    int n = 0;
    for (int i = 0; i < k && i < ALARM_HISTORY && n < max; ++i, ++n) {
        const alarm_rec_t *x = &h[(k - 1 - i) % ALARM_HISTORY];
        ui_alarm_rec_t *u = &out[n];
        memset(u, 0, sizeof *u);
        u->id = x->id;
        u->what = (int)x->what;
        u->src = x->src;
        u->ch = x->ch;
        u->time = x->time;
        u->armed = x->armed;
        u->cooled = x->cooled;
        u->actions = x->actions;
        snprintf(u->detail, sizeof u->detail, "%s", x->detail);
    }
    return n;
}

static int alarms_note_ui(ui_alarm_note_t *n)
{
    alarm_ui_t a;
    if (!alarm_ui_next(&a)) return 0;
    n->kind = (int)a.kind;
    n->ch = a.ch;
    n->secs = a.secs;
    n->src = a.src;
    n->chans = a.chans;
    snprintf(n->text, sizeof n->text, "%s", a.text);
    return 1;
}

static void ev_caps_ui(int ch, int ask, ui_ev_caps_t *out)
{
    cio_caps_t c;
    cam_io_caps(ch, ask, &c);
    memset(out, 0, sizeof *out);
    out->state = c.state;
    out->events = c.events;
    out->said = c.said;
    out->inputs = c.inputs;
    out->outputs = c.outputs;
    snprintf(out->via, sizeof out->via, "%s", c.via);
    out->when = (long long)c.when;
    snprintf(out->error, sizeof out->error, "%s", c.error);
    out->gen = c.gen;
}

/* Channels `from` and `to` trade cameras (config_swap_channels), if the
 * settings are still generation `gen`. */
static int chan_swap_ui(int from, int to, unsigned gen, char *err, size_t cap)
{
    cfg();
    err[0] = 0;
    if (gen && g_cfg_gen != gen) {
        snprintf(err, cap, _("the settings were changed elsewhere meanwhile"));
        return -1;
    }
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) {
        snprintf(err, cap, _("out of memory"));
        return -1;
    }
    config_get(c);
    if (config_swap_channels(c, from, to) < 0) {
        snprintf(err, cap, _("an analog input stays where the Mode puts it"));
        free(c);
        return -1;
    }
    schema_errors_t e = { 0 };
    config_rc_t rc = config_replace(c, &e);
    free(c);
    if (rc != CONFIG_OK && rc != CONFIG_EUNSYNCED) {
        snprintf(err, cap, "%s", e.n ? e.e[0].msg : _("not saved"));
        return -1;
    }
    vg_log("channel %d moved to %d", from + 1, to + 1);
    return 0;
}

/* The channels in a new order at once (config_reorder_channels), if the
 * settings are still generation `gen`. */
static int chan_reorder_ui(const int *order, int n, unsigned gen, char *err, size_t cap)
{
    err[0] = 0;
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) {
        snprintf(err, cap, _("out of memory"));
        return -1;
    }
    /* Over the configuration the window was opened on (gen), checked as
     * it is saved: a save in between is not undone. */
    unsigned now = config_get(c);
    if (gen && now != gen) {
        snprintf(err, cap, _("the settings were changed elsewhere meanwhile"));
        free(c);
        return -1;
    }
    hal_mode_budget_t tmp;
    chmode_row_t row;
    config_mode_row(c, chmode_budget(hal_caps(), CHANNEL_MAX, &tmp), 0, &row, NULL, 0);
    int r = config_reorder_channels(c, order, n, row.analog);
    if (r < 0) {
        snprintf(err, cap, "%s", r == CONFIG_REORDER_EANALOG ? _("an analog input stays where the Mode puts it")
                               : r == CONFIG_REORDER_ENOMEM  ? _("out of memory") : _("not a new order of the channels"));
        free(c);
        return -1;
    }
    schema_errors_t e = { 0 };
    config_rc_t rc = config_replace_at(c, now, &e);
    free(c);
    if (rc == CONFIG_ESTALE) {
        snprintf(err, cap, _("the settings were changed elsewhere meanwhile"));
        return -1;
    }
    if (rc != CONFIG_OK && rc != CONFIG_EUNSYNCED) {
        snprintf(err, cap, "%s", e.n ? e.e[0].msg : _("not saved"));
        return -1;
    }
    vg_log("channels reordered");
    return 0;
}

static int chan_picture_ui(int ch, int max_w, int max_h, ui_pic_t *out)
{
    char key[24];
    /* The decoder's picture first: at once for a channel on the screen. */
    snprintf(key, sizeof key, "now:%d", ch);
    return ui_ai_picture(UI_AI_PICS_CHANS, key, max_w, max_h, out);
}

static void chan_pictures_drop_ui(void) { ui_ai_pictures_drop(UI_AI_PICS_CHANS); }

static int alarms_ack_ui(unsigned id, const char *who, long long now)
{
    int n = alarm_ack_at(id, who, (time_t)now);
    if (n && id) oplog_pushf(who, "screen", "alarm_ack", "alarm %u", id);
    else if (n) oplog_pushf(who, "screen", "alarm_ack", "all: %d", n);
    return n;
}

static int buzzer_test_ui(int on)
{
    char err[160];
    int rc = app_buzzer(on, err, sizeof err);
    if (rc < 0) vg_log("alarm: buzzer: %s", err);
    return rc;
}

static void rec_status_ui(ui_rec_det_t *out)
{
    recdet_status_t *st = calloc(1, sizeof *st);
    memset(out, 0, sizeof *out);
    if (!st) return;
    recdet_status(st);
    out->kinds = (st->kinds & HAL_DET_PERSON ? UI_DET_PERSON : 0) | (st->kinds & HAL_DET_VEHICLE ? UI_DET_VEHICLE : 0) |
                 (st->kinds & HAL_DET_ANIMAL ? UI_DET_ANIMAL : 0) | (st->kinds & HAL_DET_PLATE ? UI_DET_PLATE : 0) |
                 (st->kinds & HAL_DET_FACE ? UI_DET_FACE : 0);
    out->planned_pct = st->planned_pct;
    out->planned_min_pct = st->planned_min_pct;
    out->actual_pct = st->actual_pct;
    out->room_normal = st->room_normal;
    if (st->kinds && !(st->kinds & HAL_DET_FACE)) mgmt_models_face_why(st->why_face, out->why_face, sizeof out->why_face);
    snprintf(out->why_plate, sizeof out->why_plate, "%s", st->why_plate);
    out->mem_mb = st->mem_kb / 1024;
    for (int k = 0; k < 4; ++k) out->mem_used_mb[k] = (st->mem_used_kb[k] + 1023) / 1024;
    /* the kinds the Mode in force has no room for: which mode has */
    nvr_boot_whys(hal_mem_budget(), out->why_mode, 5);
    if (out->why_mode[NVR_K_PLATE][0] && !(out->kinds & UI_DET_PLATE))
        snprintf(out->why_plate, sizeof out->why_plate, _("Plates %s"), out->why_mode[NVR_K_PLATE]);
    if (out->why_mode[NVR_K_FACE][0] && !(out->kinds & UI_DET_FACE))
        snprintf(out->why_face, sizeof out->why_face, _("Faces %s"), out->why_mode[NVR_K_FACE]);
    for (int c = 0; c < UI_MAX_CHANNELS && c < CHANNEL_MAX; ++c) {
        out->ch[c].looking = st->ch[c].looking;
        out->ch[c].want_ps = st->ch[c].want_ps;
        out->ch[c].got_ps = st->ch[c].got_ps;
        snprintf(out->ch[c].why, sizeof out->ch[c].why, "%s", st->ch[c].why);
    }
    free(st);
}

/* yolo_classes as the UI's (ui_model.h): the names, the kinds as UI_DET_* */
static const char *k_class_names[YOLO_CLASSES];
static unsigned    k_class_kinds[YOLO_CLASSES];

static void classes_ui(void)
{
    for (int i = 0; i < YOLO_CLASSES; ++i) {
        unsigned k = yolo_classes[i].kind;
        k_class_names[i] = yolo_classes[i].name;
        k_class_kinds[i] = (k & HAL_DET_PERSON ? UI_DET_PERSON : 0) | (k & HAL_DET_VEHICLE ? UI_DET_VEHICLE : 0) |
                           (k & HAL_DET_ANIMAL ? UI_DET_ANIMAL : 0) | (k & HAL_DET_PLATE ? UI_DET_PLATE : 0);
    }
}

static const ui_alarms_t k_alarms = {
    .n_sources = ALARM_SRC_N, .source_keys = alarm_src_keys, .source_label = alarm_src_label,
    .per_camera = alarm_src_per_camera, .gen = alarm_gen, .list = alarms_list_ui, .history = alarms_history_ui,
    .ack = alarms_ack_ui, .next_note = alarms_note_ui, .buzzing = alarm_buzzing, .buzzer_test = buzzer_test_ui,
    /* vigild's snapshots (snapshot.h) take the action's pictures. */
    .snapshots = 1,
    .rec_status = rec_status_ui,
    .n_classes = YOLO_CLASSES, .class_names = k_class_names, .class_kinds = k_class_kinds,
    .ev_caps = ev_caps_ui, .ev_caps_refresh = cam_io_refresh, .outputs = app_alarm_outs,
};

/* System -> Zero channel: the stream's state in words (ui_model.h). */
static int zero_status_ui(char *text, size_t cap)
{
    zs_status_t z;
    zero_stream_status(&z);
    switch (z.state) {
    case ZS_RUNNING: {
        /* Where RTSP clients find it, as the RTSP server is set: /ch0
         * needs a login, so it is not offered with authentication off. */
        const config_rtsp_server_t *r = &cfg()->rtsp_server;
        char at[96];
        if (!r->enabled)
            snprintf(at, sizeof at, _("the RTSP server is off"));
        else if (!r->auth)
            snprintf(at, sizeof at, _("RTSP needs its login on (rtsp_server.auth)"));
        else if (r->port == 554)
            snprintf(at, sizeof at, _("rtsp://<this recorder>/ch0"));
        else
            snprintf(at, sizeof at, _("rtsp://<this recorder>:%d/ch0"), r->port);
        snprintf(text, cap, _("Running: %ux%u, %u fps, %u kbit/s, %s, %s"), z.w, z.h, z.fps, z.kbps,
                 vg_codec_name(z.codec), at);
        return 1;
    }
    case ZS_OFF:
        snprintf(text, cap, _("Off"));
        return 0;
    case ZS_UNSUPPORTED:
        snprintf(text, cap, _("Not available on this recorder: %s"), z.why);
        return -1;
    case ZS_OVER_BUDGET:
        snprintf(text, cap, _("Not running: no room beside the cameras in the mode in force (Operation -> Mode): %s"),
                 z.why);
        return -1;
    default:
        snprintf(text, cap, _("Not running: %s"), z.why[0] ? z.why : _("the encoder did not start"));
        return -1;
    }
}

/* ---- Channels -> Diag ---------------------------------------------------------------- */

/* Channel `ch`'s camera, at its address and port. */
static int diag_start_ui(int ch, char *err, size_t cap)
{
    const vigil_config_t *c = cfg();
    if (ch < 0 || ch >= c->n_cameras || !c->cameras[ch].addr.protocol[0]) {
        snprintf(err, cap, _("no camera on this channel"));
        return -1;
    }
    const cam_addr_t *a = &c->cameras[ch].addr;
    if (!a->host[0] || cam_is(a, "capture")) {
        snprintf(err, cap, _("not a network camera"));
        return -1;
    }
    return link_ping_start(a->host, cam_port(a), err, cap);
}

int ui_bridge_init(ui_model_t *m)
{
    if (!g_sections && sections_build() < 0) return -1;
    const hal_caps_t *c = hal_caps();
    memset(m, 0, sizeof *m);
    m->role = c->capture ? _("DVR") : _("NVR");
    /* The mode's channels: analog inputs and IP cameras (Operation > Mode). */
    ui_mode_bridge_init(m);
    m->channels = ui_mode_channels();
    if (m->channels <= 0) m->channels = c->max_channels > 0 && c->max_channels < CHANNEL_MAX ? c->max_channels : CHANNEL_MAX;
    if (m->channels > UI_MAX_CHANNELS) m->channels = UI_MAX_CHANNELS;
    m->fixed_tiles = c->fixed_tiles;
    m->max_in_kbps = c->max_in_kbps;
    /* the Mode's trade as this start laid it out (an NVR's) */
    {
        vigil_config_t *cfg = malloc(sizeof *cfg);
        if (cfg) {
            config_get(cfg);
            nvr_res_t r = nvr_res_parse(cfg->mode.max_res);
            if (r != NVR_RES_NONE && !c->capture) {
                snprintf(m->max_res, sizeof m->max_res, "%s", nvr_res_name(r));
                m->max_res_w = nvr_res_w(r);
                m->max_res_h = nvr_res_h(r);
                /* as this start laid it out (a menus only saved since waits) */
                int bd;
                m->menus_only = nvr_boot_res(&bd, NULL) != NVR_RES_NONE && bd == HAL_DISP_MENUS;
            }
            free(cfg);
        }
    }
    m->chan_status = chan_status;
    m->next_event = next_event;
    m->show_tiles = show_tiles;
    m->views_get = views_get;
    m->views_save = views_save;
    m->settling = settling;
    m->zoom = c->zoom && c->display && !c->fixed_tiles ? zoom : NULL;
    m->now = now;
    m->sections = g_sections;
    m->n_sections = config_schema.n_sections;
    m->config_generation = generation;
    m->item_count = item_count;
    m->get_value = get_value;
    m->save = save;
    m->system_info = system_info;
    m->out_modes = out_modes;
    m->out_mode = out_mode;
    m->out_set = out_set;
    m->out_auto = out_auto;
    m->disc_scan = disc_scan_ui;
    m->disc_devices = disc_devices_ui;
    m->disc_gen = disc_gen_ui;
    m->disc_stop = disc_stop_ui;
    m->disc_job = disc_job_ui;
    m->disc_ip = disc_ip_ui;
    m->disc_password = disc_password_ui;
    m->disc_assign = disc_assign_ui;
    m->disc_autoadd = disc_autoadd_ui;
    m->disc_test = disc_test_ui;
    m->disc_assign_manual = disc_assign_manual_ui;
    m->disc_edit_manual = disc_edit_manual_ui;
    m->chan_swap = chan_swap_ui;
    m->chan_reorder = chan_reorder_ui;
    m->chan_picture = chan_picture_ui;
    m->chan_pictures_drop = chan_pictures_drop_ui;
    classes_ui();
    m->alarms = &k_alarms;
    m->ptz_info = ptz_info_ui;
    m->ptz_move = ptz_move;
    m->ptz_lens = ptz_lens_ui;
    m->ptz_stop = ptz_stop;
    m->ptz_preset = ptz_preset_ui;
    m->ptz_home = ptz_home;
    m->ptz_focus_auto = ptz_focus_auto;
    m->ptz_tour = ptz_tour;
    g_ev_cursor = 0;                    /* every event still kept, the start-up ones too */
    m->mgmt = ui_mgmt_model();
    m->vbackup = ui_vbackup_model();
    m->ai = ui_ai_model();
    m->models = ui_models_model();
    m->camset = ui_camset_model();
    m->out_adj_caps = out_adj_caps;
    m->ui_depth = ui_depth;
    m->out_margins = out_margins;
    m->out_picture = out_picture;
    m->out_volume = out_volume;
    m->out_tv = out_tv;
    /* The cameras' sound, where the board plays some (audio_out.h runs). */
    m->audio_select = hal_caps()->audio_out ? audio_out_select : NULL;
    m->audio_selected = hal_caps()->audio_out ? audio_out_selected : NULL;
    /* Talking to the cameras, where the board has an input (or -A). */
    m->talk_start = talk_local_available() ? talk_start_ui : NULL;
    m->talk_stop = talk_local_available() ? talk_local_stop : NULL;
    m->talk_get = talk_local_available() ? talk_get_ui : NULL;
    m->diag_start = diag_start_ui;
    m->zero_status = zero_status_ui;
    m->diag_get = link_ping_get;
    m->diag_stop = link_ping_stop;
    m->preview_start = cam_preview_start;
    m->preview_get = cam_preview_get;
    m->preview_stop = cam_preview_stop;
    ui_logs_set_source(ui_logs_bridge());
    ui_play_set_source(ui_play_bridge());
    return 0;
}
