/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_alarm.c — Alarm: what is going off now and what the alarms do
 * (docs/ui.md, Alarm; the rules are alarm.h's).
 *
 *   Live alarms      the alarms listed now (on, or over and waiting to be
 *                    acknowledged), Acknowledge one or all (the buzzer
 *                    stops), the notifications (ui_notes.c: what the
 *                    bell counts besides), and the latest of the history
 *   Camera events    per camera, or for every camera: where its events
 *                    come from (cameras[].events) and, per event type,
 *                    whether it is armed and what it does
 *   Recorder events  on a board with a neural-network engine, the
 *                    recorder looking at the cameras itself (recdet.h):
 *                    the engine's load, the person, vehicle and animal
 *                    events it reports, as Camera events has them, and
 *                    per camera which of them it looks for (the rules'
 *                    switches: they turn its looking on and off), how
 *                    often and how sure it must be
 *   System alarms    the recorder's own: a camera offline, the disk full
 *                    or failing, recording failed, the cable out, ...
 *   Actions          alarm_actions (the popup's time, the buzzer's GPIO,
 *                    the mail's addresses, ...) and a buzzer test
 *
 * A rule's editor opens in the pane in place of the list: its switches,
 * the PTZ preset and the arming week (ui_week.h, A armed). Edits are kept
 * until Save, which writes alarm_rules (and cameras, for an event source)
 * through the model like every settings page. Seeing the page needs the
 * live permission; saving the rules needs system, an event source
 * cameras. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "icons.h"
#include "ui_i18n.h"
#include "ui_settings.h"
#include "ui_theme.h"
#include "ui_week.h"

#define VAL_MAX    512
#define RULES_MAX  UI_MAX_ITEMS
#define CAMS       UI_MAX_CHANNELS
#define POLL_MS    1000
#define HIST_SHOWN 14
#define SLOTS      UI_WEEK_SLOTS

static const ui_alarms_t *AL(void) { return ui_model()->alarms; }


/* ---- the model's rules, as C ---------------------------------------------------------- */

typedef struct {
    char source[16];
    int  camera, enabled;
    char day[7][SLOTS + 1];
    int  latch, cooldown;
    int  popup, toast, buzzer, record;
    unsigned long long record_cameras;  /* bit k channel k + 1 ("1,3" in the model) */
    int  snapshot, mail, center, telegram, ftp;
    char hook[24];                      /* a webhook's name, "all", "" none */
    int  ptz_camera;
    char ptz_preset[32];
    unsigned long long tour;            /* as record_cameras */
    unsigned char alarm_out, camera_out;    /* bit k output k + 1 ("1,2") */
} rule_t;

static int section(const char *key) { return ui_set_section_index(key); }

static int field_of(int sec, const char *key)
{
    const ui_section_t *s = &ui_model()->sections[sec];
    for (int i = 0; i < s->n_fields; ++i)
        if (!strcmp(s->fields[i].key, key)) return i;
    return -1;
}

static unsigned generation(void)
{
    return ui_model()->config_generation ? ui_model()->config_generation() : 0;
}

/* A rule's fields by name, for loading and saving alike. */
typedef enum { F_STR, F_INT, F_CHANS, F_OUTS } fkind_t;
typedef struct {
    const char *key;
    fkind_t     kind;
    size_t      off, size;
} rfield_t;

#define RS(K, M) { K, F_STR, offsetof(rule_t, M), sizeof(((rule_t *)0)->M) }
#define RI(K, M) { K, F_INT, offsetof(rule_t, M), 0 }
#define RC(K, M) { K, F_CHANS, offsetof(rule_t, M), 0 }
#define RO(K, M) { K, F_OUTS, offsetof(rule_t, M), 0 }
static const rfield_t k_rfields[] = {
    RS("source", source), RI("camera", camera), RI("enabled", enabled),
    RS("mon", day[0]), RS("tue", day[1]), RS("wed", day[2]), RS("thu", day[3]), RS("fri", day[4]),
    RS("sat", day[5]), RS("sun", day[6]),
    RI("latch", latch), RI("cooldown", cooldown), RI("popup", popup), RI("toast", toast), RI("buzzer", buzzer),
    RI("record", record), RC("record_cameras", record_cameras), RI("snapshot", snapshot), RI("mail", mail),
    RI("telegram", telegram), RS("hook", hook), RI("center", center), RI("ptz_camera", ptz_camera), RS("ptz_preset", ptz_preset),
    RI("ftp", ftp), RC("tour", tour), RO("alarm_out", alarm_out), RO("camera_out", camera_out),
};

/* "1,3" (numbers 1..max, separated by commas or spaces) as bits: 0, or -1
 * for anything else. */
static int list_parse(const char *t, int max, unsigned long long *out)
{
    unsigned long long m = 0;
    for (const char *p = t; *p;) {
        while (*p == ',' || *p == ' ') ++p;
        if (!*p) break;
        char *end;
        long n = strtol(p, &end, 10);
        if (end == p || n < 1 || n > max || n > 64 || (*end && *end != ',' && *end != ' ')) return -1;
        m |= 1ull << (n - 1);
        p = end;
    }
    *out = m;
    return 0;
}

static void list_text(unsigned long long m, char *out, size_t cap)
{
    if (cap) out[0] = 0;
    for (int k = 0; k < 64; ++k) {
        if (!(m >> k & 1)) continue;
        size_t l = strlen(out);
        snprintf(out + l, cap - l, "%s%d", l ? "," : "", k + 1);
    }
}

/* A field's value from the model's text, and back. */
static void rf_put(const rfield_t *rf, void *r, const char *v)
{
    char *at = (char *)r + rf->off;
    unsigned long long m = 0;
    switch (rf->kind) {
    case F_INT:   *(int *)(void *)at = atoi(v); break;
    case F_STR:   snprintf(at, rf->size, "%s", v); break;
    case F_CHANS: list_parse(v, 64, &m); *(unsigned long long *)(void *)at = m; break;
    case F_OUTS:  list_parse(v, 8, &m); *(unsigned char *)at = (unsigned char)m; break;
    }
}

static void rf_get(const rfield_t *rf, const void *r, char *out, size_t cap)
{
    const char *at = (const char *)r + rf->off;
    switch (rf->kind) {
    case F_INT:   snprintf(out, cap, "%d", *(const int *)(const void *)at); break;
    case F_STR:   snprintf(out, cap, "%s", at); break;
    case F_CHANS: list_text(*(const unsigned long long *)(const void *)at, out, cap); break;
    case F_OUTS:  list_text(*(const unsigned char *)at, out, cap); break;
    }
}
#define N_RFIELDS (int)(sizeof k_rfields / sizeof k_rfields[0])

static const rfield_t *rfield(const char *key)
{
    for (int i = 0; i < N_RFIELDS; ++i)
        if (!strcmp(k_rfields[i].key, key)) return &k_rfields[i];
    return NULL;
}

/* A new rule: the schema's defaults. */
static void rule_default(rule_t *r, const char *source, int camera)
{
    memset(r, 0, sizeof *r);
    int sec = section("alarm_rules");
    const ui_section_t *s = sec >= 0 ? &ui_model()->sections[sec] : NULL;
    for (int f = 0; s && f < s->n_fields; ++f) {
        const rfield_t *rf = rfield(s->fields[f].key);
        if (rf) rf_put(rf, r, s->fields[f].def);
    }
    snprintf(r->source, sizeof r->source, "%s", source);
    r->camera = camera;
}

static int rules_load(rule_t *out, int max)
{
    int sec = section("alarm_rules");
    if (sec < 0) return -1;
    const ui_section_t *s = &ui_model()->sections[sec];
    int n = ui_model()->item_count(sec);
    char v[VAL_MAX];
    for (int k = 0; k < n && k < max; ++k) {
        memset(&out[k], 0, sizeof out[k]);
        for (int f = 0; f < s->n_fields; ++f) {
            const rfield_t *rf = rfield(s->fields[f].key);
            if (!rf) continue;
            ui_model()->get_value(sec, k, f, v, sizeof v);
            rf_put(rf, &out[k], v);
        }
    }
    return n < max ? n : max;
}

static int save_report(ui_save_rc_t rc, const ui_errors_t *errs)
{
    switch (rc) {
    case UI_SAVE_OK:
        return 0;
    case UI_SAVE_UNSYNCED:
        ui_toast(UI_TOAST_WARN, "%s", errs->n ? ui_tm(errs->e[0].msg) : _("Saved, but may not survive a power cut"));
        return 0;
    case UI_SAVE_STALE:
        ui_toast(UI_TOAST_WARN, _("Not saved: the settings were changed elsewhere meanwhile. Showing them now."));
        return -1;
    default:
        ui_toast(UI_TOAST_BAD, _("Not saved: %s"), errs->n ? ui_tm(errs->e[0].msg) : _("error"));
        return -1;
    }
}

static int rules_save(const rule_t *r, int n, unsigned gen)
{
    int sec = section("alarm_rules");
    if (sec < 0) return -1;
    const ui_section_t *s = &ui_model()->sections[sec];
    int nf = s->n_fields;
    /* a rule's longest value is a list of every channel ("1,2,...", the
     * cameras to record or tour): not VAL_MAX each, which a full table
     * would make megabytes of */
    enum { RV = 2 * 9 - 1 + (UI_MAX_CHANNELS - 9) * 3 + 1 };
    char(*v)[RV] = calloc((size_t)(n ? n : 1) * (size_t)nf, RV);
    const char **p = calloc((size_t)(n ? n : 1) * (size_t)nf, sizeof *p);
    if (!v || !p) {
        free(v);
        free(p);
        return -1;
    }
    for (int k = 0; k < n; ++k)
        for (int f = 0; f < nf; ++f) {
            const rfield_t *rf = rfield(s->fields[f].key);
            char *o = v[k * nf + f];
            if (!rf) snprintf(o, RV, "%s", s->fields[f].def);
            else rf_get(rf, &r[k], o, RV);
            p[k * nf + f] = o;
        }
    ui_errors_t errs;
    memset(&errs, 0, sizeof errs);
    ui_save_rc_t rc = ui_model()->save(sec, n, p, NULL, gen, &errs);
    free(v);
    free(p);
    return save_report(rc, &errs);
}

/* The cameras' event sources (cameras[].events), by channel: the mode's
 * index. (Whether their events take pictures is the Snapshot week's:
 * Storage > Schedule.) */
/* cameras[].loiter_kinds, as Loitering's Who lists them. */
static const char *const k_loit_who[] = { "both", "people", "vehicles" };
static const char *const k_ev_modes[] = { "auto", "netip", "onvif", "off", "majestic" };
#define EV_MODE 0x0f

static int ev_modes_load(int *mode, int max)
{
    int sec = section("cameras"), f = sec >= 0 ? field_of(sec, "events") : -1;
    if (f < 0) return 0;
    int n = ui_model()->item_count(sec);
    char v[16];
    for (int k = 0; k < n && k < max; ++k) {
        ui_model()->get_value(sec, k, f, v, sizeof v);
        mode[k] = 0;
        for (int m = 0; m < (int)(sizeof k_ev_modes / sizeof k_ev_modes[0]); ++m)
            if (!strcmp(v, k_ev_modes[m])) mode[k] = m;
    }
    return n < max ? n : max;
}

/* A cameras[] field read as the index of its value in `vals`, per camera:
 * how many cameras. */
static int cam_field_load(const char *field, const char *const *vals, int n_vals, int *out, int max)
{
    int sec = section("cameras"), f = sec >= 0 ? field_of(sec, field) : -1;
    if (f < 0) return 0;
    int n = ui_model()->item_count(sec);
    char v[16];
    for (int k = 0; k < n && k < max; ++k) {
        ui_model()->get_value(sec, k, f, v, sizeof v);
        out[k] = 0;
        for (int m = 0; m < n_vals; ++m)
            if (!strcmp(v, vals[m])) out[k] = m;
    }
    return n < max ? n : max;
}

/* cameras[] again with some fields set per camera, each the value its
 * index in `vals[i]` names: every other field as it is read (a redacted
 * URL keeps its password: `origin`). */
typedef struct {
    const char        *field;
    const char *const *vals;
    const int         *idx;
    const int         *was;         /* as the page read them: a camera left the same keeps what is there now */
    void             (*to_text)(int v, char *out, size_t cap);    /* a value that is no index into vals */
} cam_field_t;
static int cam_fields_save(const cam_field_t *cf, int n_cf, int n);


static int cam_fields_save(const cam_field_t *cf, int n_cf, int n)
{
    int sec = section("cameras"), fe = sec >= 0 ? field_of(sec, cf[0].field) : -1;
    if (fe < 0) return -1;
    int fi[4];
    for (int i = 0; i < n_cf && i < 4; ++i) {
        fi[i] = field_of(sec, cf[i].field);
        if (fi[i] < 0) return -1;
    }
    const ui_section_t *s = &ui_model()->sections[sec];
    int nf = s->n_fields, items = ui_model()->item_count(sec);
    if (items > n) items = n;
    char(*v)[VAL_MAX] = calloc((size_t)(items ? items : 1) * (size_t)nf, VAL_MAX);
    const char **p = calloc((size_t)(items ? items : 1) * (size_t)nf, sizeof *p);
    int origin[UI_MAX_ITEMS];
    if (!v || !p) {
        free(v);
        free(p);
        return -1;
    }
    unsigned gen = generation();
    for (int k = 0; k < items; ++k) {
        origin[k] = k;
        for (int f = 0; f < nf; ++f) {
            ui_model()->get_value(sec, k, f, v[k * nf + f], VAL_MAX);
            for (int i = 0; i < n_cf && i < 4; ++i)
                if (f == fi[i] && (!cf[i].was || cf[i].idx[k] != cf[i].was[k])) {
                    if (cf[i].to_text) cf[i].to_text(cf[i].idx[k], v[k * nf + f], VAL_MAX);
                    else snprintf(v[k * nf + f], VAL_MAX, "%s", cf[i].vals[cf[i].idx[k] & EV_MODE]);
                }
            p[k * nf + f] = v[k * nf + f];
        }
    }
    ui_errors_t errs;
    memset(&errs, 0, sizeof errs);
    ui_save_rc_t rc = ui_model()->save(sec, items, p, origin, gen, &errs);
    memset(v, 0, (size_t)(items ? items : 1) * (size_t)nf * VAL_MAX);   /* camera passwords */
    free(v);
    free(p);
    return save_report(rc, &errs);
}

/* cameras[].rec_ignore: the classes named, a bit per AL()->class_names'
 * index; and back. */
static int ign_of(const char *list)
{
    int m = 0;
    for (const char *p = list; p && *p;) {
        size_t n = strcspn(p, ",");
        for (int i = 0; AL() && i < AL()->n_classes && i < 31; ++i)
            if (strlen(AL()->class_names[i]) == n && !strncmp(p, AL()->class_names[i], n)) m |= 1 << i;
        p += n + (p[n] == ',');
    }
    return m;
}

static void ign_text(int m, char *out, size_t cap)
{
    out[0] = 0;
    for (int i = 0; AL() && i < AL()->n_classes && i < 31; ++i) {
        if (!(m >> i & 1)) continue;
        size_t l = strlen(out);
        snprintf(out + l, cap - l, "%s%s", l ? "," : "", AL()->class_names[i]);
    }
}

static int ign_load(int *out, int max)
{
    int sec = section("cameras"), f = sec >= 0 ? field_of(sec, "rec_ignore") : -1;
    if (f < 0) return 0;
    int n = ui_model()->item_count(sec);
    char v[VAL_MAX];
    for (int k = 0; k < n && k < max; ++k) {
        ui_model()->get_value(sec, k, f, v, sizeof v);
        out[k] = ign_of(v);
    }
    return n < max ? n : max;
}

/* cameras[].loiter_area as 4 bytes (x, y, w, h of 255; 0 the whole
 * picture), and back. */
static int area_pack(const char *s)
{
    float x, y, w, h;
    if (!s || sscanf(s, "%f,%f,%f,%f", &x, &y, &w, &h) != 4 || !(w > 0) || !(h > 0)) return 0;
    int q[4] = { (int)(x * 255 + 0.5f), (int)(y * 255 + 0.5f), (int)(w * 255 + 0.5f), (int)(h * 255 + 0.5f) };
    for (int i = 0; i < 4; ++i) q[i] = q[i] < 0 ? 0 : q[i] > 255 ? 255 : q[i];
    if (!q[2]) q[2] = 1;
    if (!q[3]) q[3] = 1;
    return (int)((unsigned)q[0] << 24 | (unsigned)q[1] << 16 | (unsigned)q[2] << 8 | (unsigned)q[3]);
}

static void area_unpack(int v, float *x, float *y, float *w, float *h)
{
    unsigned u = (unsigned)v;
    *x = (u >> 24) / 255.0f;
    *y = (u >> 16 & 255) / 255.0f;
    *w = (u >> 8 & 255) / 255.0f;
    *h = (u & 255) / 255.0f;
}

static void area_text(int v, char *out, size_t cap)
{
    if (!v) {
        snprintf(out, cap, "%s", "");
        return;
    }
    float x, y, w, h;
    area_unpack(v, &x, &y, &w, &h);
    if (x + w > 1) w = 1 - x;
    if (y + h > 1) h = 1 - y;
    snprintf(out, cap, "%.3f,%.3f,%.3f,%.3f", x, y, w, h);
}

static void int_text(int v, char *out, size_t cap) { snprintf(out, cap, "%d", v); }

static int loit_load(int *secs, int *who, int *area, int max)
{
    int sec = section("cameras"), fs = sec >= 0 ? field_of(sec, "loiter_s") : -1;
    int fa = sec >= 0 ? field_of(sec, "loiter_area") : -1;
    if (fs < 0 || fa < 0) return 0;
    int n = ui_model()->item_count(sec);
    char v[VAL_MAX];
    for (int k = 0; k < n && k < max; ++k) {
        ui_model()->get_value(sec, k, fs, v, sizeof v);
        secs[k] = atoi(v) > 0 ? atoi(v) : 30;          /* 0: a camera from before the setting, 30 s (loiter.h) */
        ui_model()->get_value(sec, k, fa, v, sizeof v);
        area[k] = area_pack(v);
    }
    cam_field_load("loiter_kinds", k_loit_who, 3, who, max);
    return n < max ? n : max;
}

/* The classes of kind `kind` (UI_DET_*), a bit per index: a kind with one
 * (a person) or none (a plate) has nothing to leave out. */
static int classes_of(unsigned kind)
{
    int m = 0;
    for (int i = 0; AL() && i < AL()->n_classes && i < 31; ++i)
        if (AL()->class_kinds[i] == kind) m |= 1 << i;
    return m;
}

/* ---- small things ------------------------------------------------------------------------ */

/* A column `w` pixels wide at 100 %: the tables were laid out for the
 * width of a settings pane's section at 100 % (CONTENT_W100); they keep
 * that share of the section at every UI size, so a smaller UI widens its
 * columns into the room it leaves (and its smaller text fits better). */
#define CONTENT_W100 (1280 - 260 - 2 * 24 - 2 * 16 - 2)   /* ui_settings.c: NAV_W, pane and section */
static int col_w(int w)
{
    int sw = lv_display_get_horizontal_resolution(NULL);
    int content = sw - UI_PX(260) - 2 * VG_SPACE_XL - 2 * VG_SPACE_LG - 2;
    return w * content / CONTENT_W100;
}

/* One line, cut with "..." when it does not fit; `w` at 100 % (col_w). */
static lv_obj_t *cell(lv_obj_t *row, const char *text, int w, lv_color_t c)
{
    lv_obj_t *l = ui_label(row, text, VG_FONT_MD_LV, c);
    lv_obj_set_size(l, col_w(w), lv_font_get_line_height(VG_FONT_MD_LV));
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    return l;
}

static lv_obj_t *trow(lv_obj_t *parent, int header)
{
    lv_obj_t *r = lv_obj_create(parent);
    ui_plain(r);
    ui_ring_room(r);
    lv_obj_set_size(r, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_min_height(r, UI_PX(40), 0);
    lv_obj_set_style_pad_ver(r, header ? VG_SPACE_XS : 2, 0);
    lv_obj_set_style_border_color(r, UI_C(LINE), 0);
    lv_obj_set_style_border_side(r, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(r, 1, 0);
    lv_obj_set_layout(r, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(r, VG_SPACE_MD, 0);
    return r;
}

static lv_obj_t *column(lv_obj_t *parent)
{
    lv_obj_t *c = lv_obj_create(parent);
    ui_plain(c);
    ui_ring_room(c);
    lv_obj_set_size(c, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(c, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(c, VG_SPACE_MD, 0);
    return c;
}

static int src_index(const char *key)
{
    for (int s = 0; AL() && s < AL()->n_sources; ++s)
        if (!strcmp(AL()->source_keys[s], key)) return s;
    return -1;
}

static const char *src_label(int src) { return AL() && src >= 0 ? AL()->source_label(src) : "?"; }

static void who_text(int ch, char *out, size_t cap)
{
    if (ch < 0) snprintf(out, cap, _("Recorder"));
    else ui_chan_ref(ch, out, cap);
}

static void hm_text(long long t, char *out, size_t cap) { ui_time_clock(t, 1, out, cap); }

/* "Full screen, Mail, PTZ CAM1 -> 3" */
static void actions_text(const rule_t *r, int with_popup, char *out, size_t cap)
{
    out[0] = 0;
#define ADD(...) do { size_t l_ = strlen(out); snprintf(out + l_, cap - l_, "%s", l_ ? ", " : ""); \
                      l_ = strlen(out); snprintf(out + l_, cap - l_, __VA_ARGS__); } while (0)
    if (r->popup && with_popup) ADD(_("Full screen"));
    if (r->toast) ADD(_("Message"));
    if (r->buzzer) ADD(_("Buzzer"));
    char l[200];
    list_text(r->record_cameras, l, sizeof l);
    if (r->record || r->record_cameras) ADD(_("Record%s%s%s"), l[0] ? " (+" : "", l, l[0] ? ")" : "");
    if (r->snapshot) ADD(_("Snapshot"));
    if (r->mail) ADD(_("Mail"));
    if (r->telegram) ADD(_("Telegram"));
    if (r->hook[0]) ADD(_("Webhook %s"), strcmp(r->hook, "all") ? r->hook : _("(all)"));
    if (r->center) ADD(_("Alarm center"));
    if (r->ptz_camera > 0 && r->ptz_preset[0]) ADD("PTZ CAM%d " LV_SYMBOL_RIGHT " %s", r->ptz_camera, r->ptz_preset);
    list_text(r->alarm_out, l, sizeof l);
    if (r->alarm_out) ADD(_("Alarm out %s"), l);
    list_text(r->camera_out, l, sizeof l);
    if (r->camera_out && with_popup) ADD(_("Camera's out %s"), l);
    if (r->ftp && with_popup) ADD(_("FTP"));
    list_text(r->tour, l, sizeof l);
    if (r->tour) ADD(_("Tour %s"), l);
    if (!out[0]) ADD(_("listed only"));
#undef ADD
}

static int week_all(const rule_t *r, char c)
{
    for (int d = 0; d < 7; ++d)
        if ((int)strspn(r->day[d], (char[]){ c, 0 }) != SLOTS) return 0;
    return 1;
}

/* ---- Live alarms -------------------------------------------------------------------------- */

typedef struct {
    ui_set_t   *s;
    unsigned    gen, notes_gen;
    lv_obj_t   *now, *recent, *summary, *ack_all, *notes, *notes_sum;
    lv_timer_t *timer;
    ui_alarm_t  list[UI_ALARMS_MAX];
    int         n;
} live_t;

static void live_build(live_t *v);
static void notes_build(live_t *v);

static void ack_cb(lv_event_t *e)
{
    live_t *v = lv_event_get_user_data(e);
    unsigned id = (unsigned)(uintptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    const char *who = ui_session_user();
    int n = AL()->ack(id, who && who[0] ? who : "screen", (long long)ui_model()->now());
    if (!id && n) ui_toast(UI_TOAST_OK, ui_tn(n, "%d alarm acknowledged", "%d alarms acknowledged"), n);
    else if (!id) ui_toast(UI_TOAST_OK, "%s", _("Nothing to acknowledge"));
    ui_bell_sync();
    live_build(v);
}

static void state_text(const ui_alarm_t *a, char *out, size_t cap, lv_color_t *c)
{
    if (!a->armed) {
        snprintf(out, cap, a->active ? _("active, not armed") : _("ended"));
        *c = UI_C(TEXT2);
    } else if (a->active) {
        snprintf(out, cap, a->acked ? _("active, acknowledged") : a->cooled ? _("active (cooldown)") : _("active now"));
        *c = a->acked ? UI_C(WARN) : UI_C(BAD);
    } else {
        snprintf(out, cap, _("ended, waiting"));
        *c = UI_C(WARN);
    }
}

static void acts_names(unsigned acts, char *out, size_t cap)
{
    static const char *const n[UI_ALARM_N_ACTS] = { N_("full screen"), "message", "buzzer", "record", "snapshot",
                                                    "mail", N_("alarm center"), "PTZ", N_("Telegram"),
                                                    "webhook", N_("alarm output"), N_("camera's output"), N_("FTP"), "tour" };
    out[0] = 0;
    for (int b = 0; b < UI_ALARM_N_ACTS; ++b)
        if (acts & (1u << b)) {
            size_t l = strlen(out);
            snprintf(out + l, cap - l, "%s%s", l ? ", " : "", _(n[b]));
        }
    if (!out[0]) snprintf(out, cap, "-");
}

static void live_build(live_t *v)
{
    v->gen = AL()->gen();
    v->n = AL()->list(v->list, UI_ALARMS_MAX);
    int unacked = 0;
    for (int i = 0; i < v->n; ++i) unacked += v->list[i].armed && !v->list[i].acked;
    char sum[128];
    if (!v->n) snprintf(sum, sizeof sum, _("No alarm now."));
    else snprintf(sum, sizeof sum, _("%d listed, %d to acknowledge%s"), v->n, unacked,
                  AL()->buzzing && AL()->buzzing() ? _("; the buzzer sounds") : "");
    lv_label_set_text(v->summary, sum);
    lv_obj_set_style_text_color(v->summary, unacked ? UI_C(BAD) : UI_C(TEXT2), 0);

    lv_obj_clean(v->now);
    lv_obj_t *h = trow(v->now, 1);
    cell(h, _("Since"), 90, UI_C(TEXT2));
    cell(h, _("Camera"), 140, UI_C(TEXT2));
    cell(h, _("Alarm"), 230, UI_C(TEXT2));
    cell(h, _("State"), 170, UI_C(TEXT2));
    cell(h, _("Actions"), 130, UI_C(TEXT2));
    if (!v->n) ui_set_empty(v->now, _("Nothing is going off."));
    for (int i = v->n - 1; i >= 0; --i) {               /* newest first */
        const ui_alarm_t *a = &v->list[i];
        lv_obj_t *r = trow(v->now, 0);
        char t[32], who[48], al[96], st[40], acts[96];
        hm_text(a->start, t, sizeof t);
        who_text(a->ch, who, sizeof who);
        snprintf(al, sizeof al, "%s%s%s", src_label(a->src), a->detail[0] ? ": " : "", a->detail);
        lv_color_t c;
        state_text(a, st, sizeof st, &c);
        acts_names(a->actions, acts, sizeof acts);
        cell(r, t, ui_fmt_12h() ? 110 : 90, UI_C(TEXT));
        cell(r, who, 140, UI_C(TEXT));
        cell(r, al, 230, UI_C(TEXT));
        cell(r, st, 170, c);
        cell(r, acts, 130, UI_C(TEXT2));
        if (!a->acked) {
            lv_obj_t *b = ui_set_button(v->s, r, LV_SYMBOL_OK, _("OK"));
            lv_obj_set_user_data(b, (void *)(uintptr_t)a->id);
            lv_obj_add_event_cb(b, ack_cb, LV_EVENT_CLICKED, v);
        }
    }

    lv_obj_clean(v->recent);
    static ui_alarm_rec_t hist[HIST_SHOWN];
    int k = AL()->history(hist, HIST_SHOWN);
    h = trow(v->recent, 1);
    cell(h, _("Time"), 90, UI_C(TEXT2));
    cell(h, _("Camera"), 140, UI_C(TEXT2));
    cell(h, _("Alarm"), 230, UI_C(TEXT2));
    cell(h, "", 340, UI_C(TEXT2));
    if (!k) ui_set_empty(v->recent, _("No alarm since vigild started."));
    for (int i = 0; i < k; ++i) {
        const ui_alarm_rec_t *x = &hist[i];
        lv_obj_t *r = trow(v->recent, 0);
        char t[32], who[48], what[160];
        hm_text(x->time, t, sizeof t);
        who_text(x->ch, who, sizeof who);
        cell(r, t, ui_fmt_12h() ? 110 : 90, UI_C(TEXT2));
        cell(r, who, 140, UI_C(TEXT));
        cell(r, src_label(x->src), 230, UI_C(TEXT));
        if (x->what == UI_ALARM_ACK) {
            snprintf(what, sizeof what, _("acknowledged%s%s"), x->detail[0] ? _(" by ") : "", x->detail);
        } else if (x->what == UI_ALARM_STOP) {
            snprintf(what, sizeof what, _("ended"));
        } else {
            char acts[96];
            acts_names(x->actions, acts, sizeof acts);
            snprintf(what, sizeof what, "%s%s%s", !x->armed ? _("began, not armed") : x->cooled ? _("began (cooldown)") : _("began: "),
                     x->armed && !x->cooled ? acts : "", "");
        }
        cell(r, what, 340, x->what == UI_ALARM_START && x->armed ? UI_C(WARN) : UI_C(TEXT2));
    }
}

/* ---- the notifications (ui_notes.c): what came without being asked for ---------------- */

static void when_text(long long t, char *out, size_t cap)
{
    time_t tt = (time_t)t, now = (time_t)ui_model()->now();
    struct tm tm, tn;
    localtime_r(&tt, &tm);
    localtime_r(&now, &tn);
    if (tm.tm_year == tn.tm_year && tm.tm_yday == tn.tm_yday) ui_format_time(&tm, 1, out, cap);
    else ui_format_datetime(&tm, 0, out, cap);          /* another day: its date too */
}

static lv_color_t note_color(ui_note_sev_t sev)
{
    return sev == UI_NOTE_BAD || sev == UI_NOTE_ALARM ? UI_C(BAD) : sev == UI_NOTE_WARN ? UI_C(WARN) : UI_C(TEXT);
}

/* Newest first; a dot on those not read before (opening the page reads
 * what was there; what comes while it is open waits for Mark all read). */
static void notes_build(live_t *v)
{
    v->notes_gen = ui_notes_gen();
    int n = ui_notes_count(), unread = 0;
    for (int i = 0; i < n; ++i) unread += !ui_note_at(i)->read;
    if (!n) lv_label_set_text(v->notes_sum, "");
    else lv_label_set_text_fmt(v->notes_sum, _("%d, %d new"), n, unread);
    lv_obj_clean(v->notes);
    lv_obj_t *h = trow(v->notes, 1);
    cell(h, "", 16, UI_C(TEXT2));
    cell(h, _("Time"), 150, UI_C(TEXT2));
    cell(h, _("Camera"), 124, UI_C(TEXT2));
    cell(h, _("What"), 470, UI_C(TEXT2));
    if (!n) ui_set_note(v->notes, _("Nothing new. A camera off the screen going offline, recording trouble, an "
                                  "alarm's message, a plate read come here."), UI_C(TEXT2));
    for (int i = 0; i < n; ++i) {
        const ui_note_t *x = ui_note_at(i);
        lv_obj_t *r = trow(v->notes, 0);
        char t[48];
        when_text(x->time, t, sizeof t);
        lv_obj_t *dot = lv_obj_create(r);              /* new: a dot */
        ui_plain(dot);
        ui_inert(dot);
        lv_obj_set_size(dot, col_w(16), UI_PX(8));
        if (!x->read) lv_obj_align(ui_disc(dot, UI_PX(8), VG_COLOR_ACCENT), LV_ALIGN_LEFT_MID, 0, 0);
        cell(r, t, ui_fmt_12h() ? 180 : 150, UI_C(TEXT2));
        cell(r, x->who, 124, UI_C(TEXT));
        cell(r, x->text, 470, note_color(x->sev));
    }
}

static void notes_read_cb(lv_event_t *e)
{
    ui_notes_read_all();
    notes_build(lv_event_get_user_data(e));
}

static void notes_clear_cb(lv_event_t *e)
{
    ui_notes_clear();
    notes_build(lv_event_get_user_data(e));
}

static void live_poll(lv_timer_t *t)
{
    live_t *v = lv_timer_get_user_data(t);
    if (AL()->gen() != v->gen) live_build(v);
    if (ui_notes_gen() != v->notes_gen) notes_build(v);
}

static void *live_open(ui_set_t *s, lv_obj_t *pane)
{
    ui_set_hide_actions(s);
    if (!AL()) {
        ui_set_note(pane, _("This vigild has no alarm rules."), UI_C(TEXT2));
        return NULL;
    }
    live_t *v = calloc(1, sizeof *v);
    if (!v) return NULL;
    v->s = s;
    lv_obj_t *top = ui_set_hbox(pane);
    v->ack_all = ui_set_button(s, top, LV_SYMBOL_OK, _("Acknowledge all"));
    ui_btn_accent(v->ack_all);
    lv_obj_set_user_data(v->ack_all, (void *)(uintptr_t)0);
    lv_obj_add_event_cb(v->ack_all, ack_cb, LV_EVENT_CLICKED, v);
    v->summary = ui_label(top, "", VG_FONT_MD_LV, UI_C(TEXT2));
    lv_obj_t *sec = ui_set_section(pane, _("Now"));
    v->now = column(sec);
    lv_obj_set_style_pad_row(v->now, 0, 0);
    sec = ui_set_section(pane, _("Notifications"));
    lv_obj_t *bar = ui_set_hbox(sec);
    lv_obj_t *b = ui_set_button(s, bar, LV_SYMBOL_EYE_OPEN, _("Mark all read"));
    lv_obj_add_event_cb(b, notes_read_cb, LV_EVENT_CLICKED, v);
    b = ui_set_button(s, bar, LV_SYMBOL_TRASH, _("Clear"));
    lv_obj_add_event_cb(b, notes_clear_cb, LV_EVENT_CLICKED, v);
    v->notes_sum = ui_label(bar, "", VG_FONT_MD_LV, UI_C(TEXT2));
    v->notes = column(sec);
    lv_obj_set_style_pad_row(v->notes, 0, 0);
    sec = ui_set_section(pane, _("Recent"));
    v->recent = column(sec);
    lv_obj_set_style_pad_row(v->recent, 0, 0);
    ui_set_note(pane, _("Acknowledging stops the buzzer and clears alarms that are over (F9 does it from any "
                      "screen). What each alarm does is set on the next pages."), UI_C(TEXT2));
    live_build(v);
    notes_build(v);
    ui_notes_read_all();                /* seen: the bell keeps the alarms only */
    v->notes_gen = ui_notes_gen();      /* ... and the dots on what was new till then */
    v->timer = lv_timer_create(live_poll, POLL_MS, v);
    return v;
}

static void live_close(void *st)
{
    live_t *v = st;
    if (!v) return;
    lv_timer_delete(v->timer);
    free(v);
}

/* ---- the rules' pages: Camera events, Recorder events, System alarms ---------------------- */

/* Every page is the same: a row per source, its switch, its Schedule and
 * its Actions, each of which opens its editor in place of the rows. On
 * Camera events and Recorder events the rows are the camera's picked at
 * the top (every channel), and Copy to... gives them to others. */
enum { PG_CAM, PG_SYS, PG_REC };
enum { ED_NONE, ED_SCHED, ED_ACTS, ED_LOITER };

typedef struct {
    ui_set_t  *s;
    int        mode;                    /* PG_* */
    unsigned   gen;
    rule_t    *r, *stored;              /* RULES_MAX each */
    int        n, n_stored;
    int        ev[CAMS], ev_stored[CAMS], n_ev;
    int        proto[CAMS];             /* k_protos' index, per camera */
    int        cams[CAMS], n_cams;      /* channels with a camera (0-based): the PTZ picker's */
    int        chans[CAMS], n_chans;    /* every channel the pages set (0-based) */
    uint64_t   has_cam;                 /* of chans, those with a camera */
    int        cam;                     /* the channel picked (0-based); System alarms: -1 */
    lv_obj_t  *top, *cam_btn, *list_sec, *list, *editor, *footer;
    /* Recorder events: how often each camera is looked at and how sure it
     * must be (cameras[].rec_detect, rec_sensitivity), the engine's bar */
    int        rate[CAMS], rate_stored[CAMS], sens[CAMS], sens_stored[CAMS], n_rate;
    int        rate_kept[CAMS];     /* a camera's rate while its last kind is off (not saved yet); 0 none */
    unsigned   kinds;
    char       why_face[96], why_plate[160];   /* not in kinds: why (ui_rec_det_t) */
    lv_obj_t  *now_lbl, *bar_fill, *bar_mark, *bar_lbl, *rate_box, *sens_dd;
    /* the analytics' video memory (an NVR's Mode): a segment per part */
    lv_obj_t  *mem_box, *mem_seg[4], *mem_lbl;
    /* per camera the classes its kinds leave out (cameras[].rec_ignore), a
     * bit per class of the model's table (AL()->class_names) */
    int        ign[CAMS], ign_stored[CAMS];
    /* per camera, Loitering's (cameras[].loiter_s, loiter_kinds,
     * loiter_area: its box packed as 4 bytes x, y, w, h of 255, 0 the
     * whole picture) */
    int        loit_s[CAMS], loit_s_st[CAMS], loit_who[CAMS], loit_who_st[CAMS], loit_area[CAMS], loit_area_st[CAMS];
    int        loit_from[3];            /* the camera's three when the editor opened: Cancel's */
    lv_obj_t  *num_loit, *dd_loit_who, *loit_area_lbl;
    lv_timer_t *tick;
    void      *models;                  /* the Plate models section (ui_set_models.c) */
    /* Camera events: what the camera picked says it reports (cam_io.h) */
    ui_ev_caps_t caps;
    lv_obj_t  *caps_lbl, *caps_btn;
    /* the editor */
    int        edit;                    /* rule index, -1 closed */
    int        edit_kind;               /* ED_* */
    int        edit_created;            /* made from another rule on opening: dropped if left the same */
    rule_t     edit_from;               /* the rule in force when it opened: Cancel's */
    int        ign_from;                /* the camera's classes when it opened: Cancel's */
    lv_obj_t  *sw_latch, *num_cool, *sw_popup, *sw_toast, *sw_buzz, *sw_rec, *ta_rec, *sw_snap,
              *sw_mail, *sw_tg, *sw_center, *dd_ptz, *ta_preset, *brush_btn[2], *dd_hook, *preset_btn[4], *brushes,
              *ta_out, *ta_camout, *sw_ftp, *ta_tour;
    int        ro;                      /* the editor open read only (no permission to change it) */
    char       hook_names[8][24];       /* the drop-down's after None and All */
    int        n_hook_names;
    ui_week_t *week;
    /* Copy to... */
    lv_obj_t  *copy_all, *copy_box[CAMS];      /* All, then a box per channel (NULL: the one copied from) */
} rules_t;

/* A camera's events, as the cameras send them (cam_events.h), and the
 * plates listed in Actions that a camera or the recorder read. */
static const char *const k_cam_sources[] = { "motion", "human", "face", "vehicle", "line_crossing", "intrusion",
                                             "video_loss", "tamper", "alarm_input", "other", "animal", "plate_read",
                                             "plate" };
#define CAM_EV_KINDS 11                /* k_cam_sources' first: the camera's event types, by their bit */
/* What the recorder finds itself; the first REC_CLASSED are made of the
 * network's classes. */
static const char *const k_rec_sources[] = { "rec_human", "rec_vehicle", "rec_animal", "rec_face", "rec_plate",
                                             "rec_loiter" };
#define REC_CLASSED 3                  /* person, vehicle, animal */
#define REC_FACE    3                  /* k_rec_sources' face */
#define REC_PLATE   4
#define REC_LOITER  5
#define REC_ALL     6
static const char *const k_rec_rates[] = { "off", "low", "normal", "high", "motion" };
static const char *const k_rec_sens[] = { "low", "normal", "high" };
/* The storage's alarms together (the disks', RAID's, the shares'), then the rest. */
static const char *const k_sys_sources[] = { "camera_offline", "disk_full", "disk_error", "disk_warning", "no_disk",
                                             "raid_degraded", "nas_lost", "rec_failed", "rec_slow", "net_down",
                                             "ip_conflict", "login_lockout" };
static const char *const k_protos[] = { "", "rtsp", "netip", "dahua", "hikvision", "capture" };
#define PROTO_DAHUA 3
#define PROTO_HIK   4

static int n_srcs(const rules_t *p, const char *const **srcs)
{
    switch (p->mode) {
    case PG_SYS: *srcs = k_sys_sources; return (int)(sizeof k_sys_sources / sizeof *k_sys_sources);
    case PG_REC: *srcs = k_rec_sources; return REC_ALL;
    default:     *srcs = k_cam_sources; return (int)(sizeof k_cam_sources / sizeof *k_cam_sources);
    }
}

/* The rules' camera for the page's pick: 1-based, 0 every camera (System alarms). */
static int rcam(const rules_t *p) { return p->cam < 0 ? 0 : p->cam + 1; }

static int find_rule(const rules_t *p, const char *src, int camera)
{
    for (int i = 0; i < p->n; ++i)
        if (p->r[i].camera == camera && !strcmp(p->r[i].source, src)) return i;
    return -1;
}

/* The rule in force for (src, camera): its own, else every camera's. */
static int rule_in_force(const rules_t *p, const char *src, int camera, int *own)
{
    int i = find_rule(p, src, camera);
    *own = i >= 0;
    if (i < 0 && camera) i = find_rule(p, src, 0);
    return i;
}

static int may_change(void)
{
    if (ui_allowed(UI_PERM_SYSTEM)) return 1;
    ui_toast(UI_TOAST_WARN, _("Changing what alarms do needs the system permission"));
    return 0;
}

/* A rule for (src, camera) of its own, made from the one in force (or
 * the defaults); its index, -1 when the list is full. */
static int rule_make(rules_t *p, const char *src, int camera)
{
    int own, i = rule_in_force(p, src, camera, &own);
    if (i >= 0 && own) return i;
    if (p->n == RULES_MAX) {
        ui_toast(UI_TOAST_WARN, _("No room for another alarm rule"));
        return -1;
    }
    rule_t *r = &p->r[p->n];
    if (i >= 0) *r = p->r[i];
    else rule_default(r, src, camera);
    r->camera = camera;
    return p->n++;
}

static void rule_drop(rules_t *p, int i)
{
    if (i < 0 || i >= p->n) return;
    memmove(&p->r[i], &p->r[i + 1], sizeof p->r[0] * (size_t)(p->n - i - 1));
    --p->n;
}

/* Two rules alike but for their camera. */
static int rule_same(const rule_t *a, const rule_t *b)
{
    rule_t x = *a, y = *b;
    x.camera = y.camera = 0;
    return !memcmp(&x, &y, sizeof x);
}

/* A camera's own rule for `src` that is every camera's again: dropped,
 * so that it follows every camera's. */
static void rule_fold(rules_t *p, const char *src, int camera)
{
    int i = find_rule(p, src, camera), a = find_rule(p, src, 0);
    if (camera && i >= 0 && a >= 0 && rule_same(&p->r[i], &p->r[a])) rule_drop(p, i);
}

/* Can channel `ch` (0-based) have source `src` on this page? 1; 0 with
 * why not (`why` may be NULL). */
static int src_avail(const rules_t *p, const char *src, int ch, char *why, size_t cap)
{
    char tmp[8];
    if (!why) {
        why = tmp;
        cap = sizeof tmp;
    }
    why[0] = 0;
    if (p->mode == PG_REC) {
        if (!strcmp(src, "rec_face") && !(p->kinds & UI_DET_FACE)) {
            snprintf(why, cap, "%s", p->why_face[0] ? ui_tm(p->why_face) : _("No face model on this recorder"));
            return 0;
        }
        if (!strcmp(src, "rec_loiter") && !(p->kinds & (UI_DET_PERSON | UI_DET_VEHICLE))) {
            snprintf(why, cap, _("No person or vehicle model on this recorder"));
            return 0;
        }
        if (!strcmp(src, "rec_plate") && !(p->kinds & UI_DET_PLATE)) {
            snprintf(why, cap, "%s", p->why_plate[0] ? ui_tm(p->why_plate) : _("No plate model: see Plate models below"));
            return 0;
        }
        return 1;
    }
    if (p->mode != PG_CAM || ch < 0) return 1;
    if (!strcmp(src, "video_loss")) return 1;          /* vigil's own too: no picture for 3 s */
    int analog = ch < UI_MAX_CHANNELS && ui_channel(ch)->analog;
    if (!strcmp(src, "plate_read") && analog) {
        snprintf(why, cap, _("An analog input reads no plates"));
        return 0;
    }
    if (!strcmp(src, "plate")) {
        if (!analog || (p->kinds & UI_DET_PLATE)) return 1;
        snprintf(why, cap, _("An analog input reads no plates; the recorder's plates are off"));
        return 0;
    }
    if (analog) {
        snprintf(why, cap, _("An analog input reports its video loss only"));
        return 0;
    }
    if (ch < p->n_ev && p->ev[ch] == 3) {
        snprintf(why, cap, _("Its events are off (Channels, the camera's Events from)"));
        return 0;
    }
    /* What the camera says it reports, where it was asked and said so */
    int bit = -1;
    for (int k = 0; k < CAM_EV_KINDS; ++k)
        if (!strcmp(src, k_cam_sources[k])) bit = k;
    if (bit >= 0 && AL()->ev_caps) {
        ui_ev_caps_t c;
        if (ch == p->cam) c = p->caps;
        else AL()->ev_caps(ch, 0, &c);
        if (c.state == UI_EVC_KNOWN && (c.said >> bit & 1) && !(c.events >> bit & 1)) {
            snprintf(why, cap, _("Not supported by this camera (it says so%s%s)"), c.via[0] ? _(" over ") : "",
                     !strcmp(c.via, "netip") ? "NETIP" : !strcmp(c.via, "onvif") ? "ONVIF"
                     : !strcmp(c.via, "dahua") ? _("Dahua's protocol") : !strcmp(c.via, "hikvision") ? _("ISAPI") : c.via);
            return 0;
        }
        if (c.state == UI_EVC_KNOWN && (c.said >> bit & 1)) return 1;
    }
    if (!strcmp(src, "animal") && ch < CAMS && (p->proto[ch] == PROTO_DAHUA || p->proto[ch] == PROTO_HIK)) {
        snprintf(why, cap, _("%s cameras do not report animals"), p->proto[ch] == PROTO_DAHUA ? _("Dahua") : _("Hikvision"));
        return 0;
    }
    return 1;
}

/* "Always", "Never", "22:00-06:00" (every day the same, one stretch), "Custom". */
static void sched_text(const rule_t *r, char *out, size_t cap)
{
    if (week_all(r, 'A')) {
        snprintf(out, cap, _("Always"));
        return;
    }
    if (week_all(r, '-')) {
        snprintf(out, cap, _("Never"));
        return;
    }
    for (int d = 1; d < 7; ++d)
        if (strcmp(r->day[d], r->day[0])) {
            snprintf(out, cap, _("Custom"));
            return;
        }
    /* one stretch, maybe over midnight: one slot where it starts */
    int starts = 0, from = 0, to = 0;
    for (int s = 0; s < SLOTS; ++s) {
        int on = r->day[0][s] == 'A', prev = r->day[0][(s + SLOTS - 1) % SLOTS] == 'A';
        if (on && !prev) {
            ++starts;
            from = s;
        }
        if (!on && prev) to = s;
    }
    if (starts != 1) {
        snprintf(out, cap, _("Custom"));
        return;
    }
    char a[24], b[24];
    ui_format_min(from * 30, a, sizeof a);
    ui_format_min(to * 30, b, sizeof b);
    snprintf(out, cap, "%s\xe2\x80\x93%s", a, b);
}

/* The schedule's presets: Always, Night 22-06, Day 06-22 (their half
 * hours from-to, over midnight when from > to); Custom draws. */
static const struct { const char *name; int from, to; } k_presets[] = {
    { N_("Always"), 0, SLOTS }, { N_("Night %s"), 44, 12 }, { N_("Day %s"), 12, 44 },
};
#define N_PRESETS 3

/* "Night 22-06", "Night 10 PM-6 AM". */
static void preset_name(int k, char *out, size_t cap)
{
    char a[16], b[16], r[40];
    ui_format_hour(k_presets[k].from / 2, a, sizeof a);
    ui_format_hour(k_presets[k].to / 2, b, sizeof b);
    snprintf(r, sizeof r, "%s\xe2\x80\x93%s", a, b);
    if (k) snprintf(out, cap, _(k_presets[k].name), r);
    else snprintf(out, cap, "%s", _(k_presets[k].name));
}

static void preset_fill(rule_t *r, int k)
{
    for (int d = 0; d < 7; ++d) {
        for (int s = 0; s < SLOTS; ++s) {
            int f = k_presets[k].from, t = k_presets[k].to;
            int on = f < t ? s >= f && s < t : s >= f || s < t;
            r->day[d][s] = on ? 'A' : '-';
        }
        r->day[d][SLOTS] = 0;
    }
}

/* The preset the week is, N_PRESETS for Custom. */
static int preset_of(const rule_t *r)
{
    for (int k = 0; k < N_PRESETS; ++k) {
        rule_t x = *r;
        preset_fill(&x, k);
        if (!memcmp(x.day, r->day, sizeof x.day)) return k;
    }
    return N_PRESETS;
}

static void rules_list(rules_t *p);
static int  loit_changed(const rules_t *p);
static void editor_open(rules_t *p, const char *src, int kind);
static void footer_build(rules_t *p);

static void armed_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    lv_obj_t *sw = lv_event_get_target(e);
    const char *src = lv_obj_get_user_data(sw);
    int on = lv_obj_has_state(sw, LV_STATE_CHECKED);
    if (!may_change()) {
        rules_list(p);
        return;
    }
    int i = rule_make(p, src, rcam(p));
    if (i >= 0) {
        p->r[i].enabled = on;
        rule_fold(p, src, rcam(p));
    }
    rules_list(p);
    if (p->mode == PG_REC) footer_build(p);
}

/* Kind `t`'s classes reported, after its name, when some are left out
 * for the camera picked: "Vehicle: car, truck". */
static void classes_label(const rules_t *p, int t, char *lbl, size_t cap)
{
    int all = classes_of(UI_DET_PERSON << t), ch = p->cam;
    if (ch < 0 || ch >= CAMS) return;
    int m = p->ign[ch] & all;
    if (m <= 0) return;
    char on[96];
    ign_text(all & ~m, on, sizeof on);
    for (char *q = on; (q = strchr(q, ',')); ) {      /* "car, truck" */
        memmove(q + 2, q + 1, strlen(q + 1) + 1);
        q[1] = ' ';
        q += 2;
    }
    snprintf(lbl + strlen(lbl), cap - strlen(lbl), ": %s", on);
}

/* Loitering's for camera ch: "30 s, people, an area". */
static void loit_text(const rules_t *p, int ch, char *out, size_t cap)
{
    int s = p->loit_s[ch] ? p->loit_s[ch] : 30;
    char t[32];
    if (s % 60 == 0) snprintf(t, sizeof t, _("%d min"), s / 60);
    else snprintf(t, sizeof t, _("%d s"), s);
    snprintf(out, cap, "%s, %s%s", t, p->loit_who[ch] == 1 ? _("people") : p->loit_who[ch] == 2 ? _("vehicles") : _("anyone"),
             p->loit_area[ch] ? _(", an area") : "");
}

static void loit_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    editor_open(p, lv_obj_get_user_data(lv_event_get_current_target(e)), ED_LOITER);
}

static void sched_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    editor_open(p, lv_obj_get_user_data(lv_event_get_current_target(e)), ED_SCHED);
}

static void acts_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    editor_open(p, lv_obj_get_user_data(lv_event_get_current_target(e)), ED_ACTS);
}

/* A field of a row: its name dimmed, its value, a chevron; a click opens
 * its editor. `w` at 100 % (col_w). */
static lv_obj_t *field_btn(rules_t *p, lv_obj_t *row, const char *name, const char *value, int w)
{
    lv_obj_t *b = ui_set_button(p->s, row, NULL, "");
    lv_obj_clean(b);
    lv_obj_set_width(b, col_w(w));
    lv_obj_set_flex_align(b, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(b, VG_SPACE_SM, 0);
    ui_label(b, name, VG_FONT_MD_LV, UI_C(TEXT2));
    lv_obj_t *v = ui_label(b, value, VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_flex_grow(v, 1);
    lv_label_set_long_mode(v, LV_LABEL_LONG_DOT);
    lv_obj_set_height(v, lv_font_get_line_height(VG_FONT_MD_LV));
    ui_label(b, LV_SYMBOL_RIGHT, VG_FONT_SM_LV, UI_C(ACCENT));
    return b;
}

/* The kinds a camera's Detection draws on its picture: its motion area,
 * its lines, its fields. */
static int has_area(const char *src)
{
    return !strcmp(src, "motion") || !strcmp(src, "line_crossing") || !strcmp(src, "intrusion");
}

static void area_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    if (p->cam >= 0) ui_camset_open(p->cam, UI_CAMSET_DETECTION);
}

static void rules_list(rules_t *p)
{
    lv_obj_clean(p->list);
    const char *const *srcs;
    int n = n_srcs(p, &srcs);
    for (int k = 0; k < n; ++k) {
        int own, i = rule_in_force(p, srcs[k], rcam(p), &own);
        const rule_t *r = i >= 0 ? &p->r[i] : NULL;
        char why[160];
        int avail = src_avail(p, srcs[k], p->cam, why, sizeof why), on = r && r->enabled;
        lv_obj_t *row = trow(p->list, 0);
        lv_obj_set_style_min_height(row, UI_PX(48), 0);
        lv_obj_t *box = lv_obj_create(row);
        ui_plain(box);
        lv_obj_set_size(box, col_w(64), LV_SIZE_CONTENT);
        lv_obj_t *sw = ui_set_switch(p->s, box, on);
        lv_obj_set_user_data(sw, (void *)srcs[k]);
        lv_obj_add_event_cb(sw, armed_cb, LV_EVENT_VALUE_CHANGED, p);
        /* one that cannot happen here can still be switched off */
        if (!avail && !on) lv_obj_add_state(sw, LV_STATE_DISABLED);
        char lbl[128];
        snprintf(lbl, sizeof lbl, "%s", src_label(src_index(srcs[k])));
        char *paren = p->mode == PG_REC ? strstr(lbl, " (recorder)") : NULL;   /* this page is the recorder's */
        if (paren) *paren = 0;
        if (p->mode == PG_REC && k < REC_CLASSED) classes_label(p, k, lbl, sizeof lbl);
        /* where the camera looks for it: its Detection (Channels > the
         * camera), for the kinds drawn on its picture */
        int area = p->mode == PG_CAM && avail && p->cam >= 0 && has_area(srcs[k]) &&
                   !ui_chan_lacks(p->cam, UI_CAP_ANALYTICS, NULL, 0) && !ui_chan_lacks(p->cam, UI_CAP_CAMSET, NULL, 0);
        cell(row, lbl, area ? 130 : 200, avail ? UI_C(TEXT) : UI_C(TEXT2));
        if (area) {
            lv_obj_t *lk = lv_button_create(row);
            lv_obj_remove_style_all(lk);
            /* the label and the link as wide as the label alone: the columns line up */
            lv_obj_set_size(lk, col_w(70) - lv_obj_get_style_pad_column(row, 0), LV_SIZE_CONTENT);
            lv_obj_add_style(lk, &ui_st_focus, LV_STATE_FOCUSED);
            lv_obj_set_style_text_color(lk, UI_C(ACCENT), LV_STATE_HOVERED);
            lv_obj_t *t = ui_label(lk, _("Area " LV_SYMBOL_RIGHT), VG_FONT_SM_LV, UI_C(TEXT2));
            ui_inert(t);
            lv_obj_add_event_cb(lk, area_cb, LV_EVENT_CLICKED, p);
            lv_group_add_obj(ui_set_group(p->s), lk);
        }
        if (!avail) {
            cell(row, ui_tm(why), 560, UI_C(TEXT2));
            continue;
        }
        if (!on) {
            cell(row, p->mode == PG_REC ? _("Off: not looked for") : _("Off: shown and listed only"), 560, UI_C(TEXT2));
            continue;
        }
        char st[48], acts[160];
        sched_text(r, st, sizeof st);
        actions_text(r, p->mode != PG_SYS, acts, sizeof acts);
        int loit = p->mode == PG_REC && k == REC_LOITER && p->cam >= 0 && p->cam < CAMS;
        if (loit) {
            /* how long, who, where: its own editor */
            char lt[64];
            loit_text(p, p->cam, lt, sizeof lt);
            lv_obj_t *b = field_btn(p, row, _("Stay"), lt, 230);
            lv_obj_set_user_data(b, (void *)srcs[k]);
            lv_obj_add_event_cb(b, loit_cb, LV_EVENT_CLICKED, p);
        }
        lv_obj_t *b = field_btn(p, row, _("Schedule"), st, loit ? 170 : 230);
        lv_obj_set_user_data(b, (void *)srcs[k]);
        lv_obj_add_event_cb(b, sched_cb, LV_EVENT_CLICKED, p);
        b = field_btn(p, row, _("Actions"), acts, loit ? 230 : 400);
        lv_obj_set_user_data(b, (void *)srcs[k]);
        lv_obj_add_event_cb(b, acts_cb, LV_EVENT_CLICKED, p);
    }
}

/* ---- Recorder events: the camera's looking ---- */

/* What camera `ch` is switched on for, bit k for k_rec_sources[k]: the
 * rules in force switched on, those whose model is not here too, as
 * recdet_kinds counts them for the rate it keeps in step (vigild does not
 * look for those, and the page shows them greyed, to be switched off). */
static unsigned rec_kinds_of(const rules_t *p, int ch)
{
    unsigned k = 0;
    for (int t = 0; t < REC_ALL; ++t) {
        int own, i = rule_in_force(p, k_rec_sources[t], ch + 1, &own);
        if (i >= 0 && p->r[i].enabled) k |= 1u << t;
    }
    return k;
}

/* Looking follows the switches, as vigild keeps it (recdet_sync): a camera
 * with a kind on that did not look looks at Normal, one with none does not
 * look; another rate stays the one chosen. A camera whose last kind goes
 * off and on again before Save gets back the rate it had (kept), or the
 * one saved: not Normal over a rate chosen. */
static void rate_follow(rules_t *p)
{
    for (int c = 0; c < p->n_cams; ++c) {
        int ch = p->cams[c];
        if (ch >= p->n_rate) continue;
        unsigned k = rec_kinds_of(p, ch);
        if (k && !p->rate[ch]) {
            p->rate[ch] = p->rate_kept[ch] ? p->rate_kept[ch] : p->rate_stored[ch] ? p->rate_stored[ch] : 2;
            p->rate_kept[ch] = 0;
        } else if (!k && p->rate[ch]) {
            p->rate_kept[ch] = p->rate[ch];
            p->rate[ch] = 0;
        }
    }
}

static void cam_rate_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    int ch = p->cam;
    if (ch >= 0 && ch < p->n_rate) p->rate[ch] = (int)lv_dropdown_get_selected(lv_event_get_target(e)) + 1;
}

static void cam_sens_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    int ch = p->cam;
    if (ch >= 0 && ch < p->n_rate) p->sens[ch] = (int)lv_dropdown_get_selected(lv_event_get_target(e));
}

/* Under the rows, the camera's own: Camera events, an analog input's
 * note (where its events come from is the camera's own setting, Channels,
 * its Events from); Recorder events, how often it is looked at and how
 * sure. */
static void footer_build(rules_t *p)
{
    if (!p->footer) return;
    lv_obj_clean(p->footer);
    p->now_lbl = p->rate_box = p->sens_dd = NULL;
    int ch = p->cam;
    if (p->mode == PG_CAM) {
        int an = ch >= 0 && ch < UI_MAX_CHANNELS && ui_channel(ch)->analog;
        if (an) ui_set_note(p->footer, _("An analog input: vigil reports its video loss. The recorder's own detection of "
                                       "it is in Recorder events."), UI_C(TEXT2));
        else if (ch < 0 || !(p->has_cam >> ch & 1))
            ui_set_note(p->footer, _("No camera on this channel yet: its rules apply once one is added."), UI_C(TEXT2));
        if (lv_obj_get_child_count(p->footer)) lv_obj_remove_flag(p->footer, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(p->footer, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (p->mode != PG_REC) return;
    rate_follow(p);
    if (ch < 0 || ch >= p->n_rate) {
        ui_set_note(p->footer, _("No camera on this channel yet: its switches apply once one is added."), UI_C(TEXT2));
        return;
    }
    p->rate_box = ui_set_row(p->footer, _("Looks"), _("How often the recorder looks at this camera while a kind is on; "
                                                 "each look waits for something to move."));
    if (!p->rate[ch]) {
        ui_label(p->rate_box, _("Off: no kind switched on"), VG_FONT_MD_LV, UI_C(TEXT2));
    } else {
        lv_obj_t *dd = ui_set_dropdown(p->s, p->rate_box, _("Low (1/s)\nNormal (4/s)\nHigh (8/s)"),
                                       p->rate[ch] >= 1 && p->rate[ch] <= 3 ? p->rate[ch] - 1 : 1, 160);
        lv_obj_add_event_cb(dd, cam_rate_cb, LV_EVENT_VALUE_CHANGED, p);
    }
    lv_obj_t *sb = ui_set_row(p->footer, _("Sensitivity"), _("How sure it must be: Low, fewer false reports; High, finds more."));
    p->sens_dd = ui_set_dropdown(p->s, sb, _("Low\nNormal\nHigh"), p->sens[ch], 160);
    lv_obj_add_event_cb(p->sens_dd, cam_sens_cb, LV_EVENT_VALUE_CHANGED, p);
    lv_obj_t *nb = ui_set_row(p->footer, _("Now"), NULL);
    p->now_lbl = ui_label(nb, "", VG_FONT_MD_LV, UI_C(TEXT2));
    if (p->tick) lv_timer_ready(p->tick);
}

/* ---- the camera picked ---- */

static void chan_name(int ch, char *out, size_t cap)
{
    char ref[24];
    ui_chan_ref(ch, ref, sizeof ref);
    const char *nm = ch < UI_MAX_CHANNELS ? ui_channel(ch)->name : "";
    if (nm[0]) snprintf(out, cap, "%s \xc2\xb7 %s", ref, nm);
    else snprintf(out, cap, "%s", ref);
}

static void cam_btn_show(rules_t *p)
{
    char t[64];
    chan_name(p->cam, t, sizeof t);
    lv_obj_t *l = lv_obj_get_child(p->cam_btn, 0);
    if (l) lv_label_set_text_fmt(l, "%s  " LV_SYMBOL_DOWN, t);
}

/* Camera events: what the camera picked says it reports, in words. */
static void caps_text(rules_t *p)
{
    if (!p->caps_lbl) return;
    const ui_ev_caps_t *c = &p->caps;
    const char *via = !strcmp(c->via, "netip") ? "NETIP" : !strcmp(c->via, "onvif") ? "ONVIF"
                    : !strcmp(c->via, "dahua") ? _("Dahua's protocol") : !strcmp(c->via, "hikvision") ? _("ISAPI") : c->via;
    char t[320], hm[16] = "";
    if (c->when) hm_text(c->when, hm, sizeof hm);
    switch (c->state) {
    case UI_EVC_KNOWN:
        snprintf(t, sizeof t, _("Rows as the camera says over %s (asked %.5s); kinds it did not mention as its "
                 "protocol can send them.%s"), via, hm, "");
        if (c->outputs >= 0) {
            size_t l = strlen(t);
            snprintf(t + l, sizeof t - l, ui_tn(c->outputs, " It has %d alarm output.", " It has %d alarm outputs."), c->outputs);
        }
        break;
    case UI_EVC_ERROR:
        snprintf(t, sizeof t, _("The camera could not be asked what it reports (%s): rows as its protocol can send "
                 "them."), ui_tm(c->error));
        break;
    case UI_EVC_NONE:
        snprintf(t, sizeof t, _("Rows as the camera's events can come."));
        break;
    default:
        snprintf(t, sizeof t, _("Asking the camera what it reports..."));
        break;
    }
    lv_label_set_text(p->caps_lbl, t);
    if (p->caps_btn) {
        if (c->state == UI_EVC_NONE || c->state == UI_EVC_BUSY || c->state == UI_EVC_UNKNOWN)
            lv_obj_add_state(p->caps_btn, LV_STATE_DISABLED);
        else
            lv_obj_remove_state(p->caps_btn, LV_STATE_DISABLED);
    }
}

static void caps_load(rules_t *p, int ask)
{
    memset(&p->caps, 0, sizeof p->caps);
    p->caps.state = UI_EVC_NONE;
    if (p->mode == PG_CAM && p->cam >= 0 && AL()->ev_caps) AL()->ev_caps(p->cam, ask, &p->caps);
    caps_text(p);
}

static void caps_ask_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    if (p->cam >= 0 && AL()->ev_caps_refresh) AL()->ev_caps_refresh(p->cam);
    caps_load(p, 0);
}

/* Camera events: the camera's answer as it comes. */
static void cam_tick(lv_timer_t *t)
{
    rules_t *p = lv_timer_get_user_data(t);
    if (!AL()->ev_caps || p->cam < 0) return;
    ui_ev_caps_t c = { 0 };
    c.state = UI_EVC_NONE;
    AL()->ev_caps(p->cam, 0, &c);
    if (c.gen == p->caps.gen && c.state == p->caps.state) return;
    p->caps = c;
    caps_text(p);
    if (p->edit < 0) rules_list(p);
}

static void cam_set(rules_t *p, int ch)
{
    p->cam = ch;
    caps_load(p, 1);
    cam_btn_show(p);
    rules_list(p);
    footer_build(p);
}

static void cam_item_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    int ch = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_current_target(e));
    ui_popup_close();
    cam_set(p, ch);
}

/* The channels to pick from, a list over the page: the IP cameras', then
 * the analog inputs' (each under its heading where there are both); a
 * channel without a camera yet dimmed (its rules can be set ahead of it). */
static void cam_menu_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    lv_area_t a;
    lv_obj_get_coords(p->cam_btn, &a);
    lv_point_t at = { a.x1, a.y2 + UI_PX(4) };
    lv_obj_t *panel = ui_popup_open(&at, 320);
    lv_obj_set_style_max_height(panel, lv_display_get_vertical_resolution(NULL) * 2 / 3, 0);
    lv_obj_add_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    int any_an = 0, any_ip = 0;
    for (int c = 0; c < p->n_chans; ++c) {
        if (ui_channel(p->chans[c])->analog) any_an = 1;
        else any_ip = 1;
    }
    lv_obj_t *sel = NULL;
    for (int g = 0; g < 2; ++g) {
        if (any_an && any_ip)
            ui_label(panel, g ? _("Analog inputs") : _("IP cameras"), VG_FONT_SM_LV, UI_C(TEXT2));
        for (int c = 0; c < p->n_chans; ++c) {
            int ch = p->chans[c];
            if (!!ui_channel(ch)->analog != g) continue;
            char t[64];
            chan_name(ch, t, sizeof t);
            lv_obj_t *b = ui_btn(panel, NULL, t);
            lv_obj_set_width(b, LV_PCT(100));
            lv_obj_set_flex_align(b, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
            if (!(p->has_cam >> ch & 1)) lv_obj_set_style_text_color(b, UI_C(TEXT2), 0);
            if (ch == p->cam) {
                lv_obj_add_state(b, LV_STATE_CHECKED);
                sel = b;
            }
            lv_obj_set_user_data(b, (void *)(intptr_t)ch);
            lv_obj_add_event_cb(b, cam_item_cb, LV_EVENT_CLICKED, p);
        }
    }
    ui_popup_focus(panel, sel, LV_GRIDNAV_CTRL_NONE);
    ui_popup_place(&at);
    if (sel) lv_obj_scroll_to_view(sel, LV_ANIM_OFF);
}

/* ---- Copy to... ---- */

/* The page's events of channel `from` (0-based) to the channels of
 * `to` (bit k: channel k), or to every camera (`all`): what it does, its
 * switch, schedule and actions. Every camera's is every camera's rule;
 * the others' own rules that would be the same as it go. A kind the
 * target cannot have is left as it is there. */
static int copy_events(rules_t *p, int from, uint64_t to, int all)
{
    const char *const *srcs;
    int n = n_srcs(p, &srcs);
    for (int k = 0; k < n; ++k) {
        if (!src_avail(p, srcs[k], from, NULL, 0)) continue;
        int own, i = rule_in_force(p, srcs[k], from + 1, &own);
        rule_t fr;
        int has = i >= 0;
        if (has) fr = p->r[i];
        if (all) {
            /* a camera that cannot have the kind keeps its own rule */
            for (int j = p->n - 1; j >= 0; --j)
                if (!strcmp(p->r[j].source, srcs[k]) &&
                    (p->r[j].camera == 0 || src_avail(p, srcs[k], p->r[j].camera - 1, NULL, 0)))
                    rule_drop(p, j);
            if (has && p->n < RULES_MAX) {
                p->r[p->n] = fr;
                p->r[p->n++].camera = 0;
            }
            continue;
        }
        for (int t = 0; t < CAMS && t < 64; ++t) {
            if (!(to >> t & 1) || t == from || !src_avail(p, srcs[k], t, NULL, 0)) continue;
            int ti = find_rule(p, srcs[k], t + 1);
            if (!has) {
                rule_drop(p, ti);       /* nothing here, nothing every camera's either */
                continue;
            }
            if (ti < 0) {
                if (p->n == RULES_MAX) {
                    ui_toast(UI_TOAST_WARN, _("No room for another alarm rule: copied in part"));
                    return -1;
                }
                ti = p->n++;
            }
            p->r[ti] = fr;
            p->r[ti].camera = t + 1;
            rule_fold(p, srcs[k], t + 1);
        }
    }
    return 0;
}

static void copy_cancel_cb(lv_event_t *e)
{
    (void)e;
    ui_popup_close();
}

/* Every channel's box ticked (the one copied from aside). */
static int copy_every(const rules_t *p)
{
    int any = 0;
    for (int c = 0; c < p->n_chans && c < CAMS; ++c) {
        if (!p->copy_box[c]) continue;
        if (!lv_obj_has_state(p->copy_box[c], LV_STATE_CHECKED)) return 0;
        any = 1;
    }
    return any;
}

/* All ticks or unticks every channel's box. */
static void copy_all_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    int on = lv_obj_has_state(p->copy_all, LV_STATE_CHECKED);
    for (int c = 0; c < p->n_chans && c < CAMS; ++c) {
        if (!p->copy_box[c]) continue;
        if (on) lv_obj_add_state(p->copy_box[c], LV_STATE_CHECKED);
        else lv_obj_remove_state(p->copy_box[c], LV_STATE_CHECKED);
    }
}

/* A channel's box: All follows whether every one is ticked. */
static void copy_box_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    if (copy_every(p)) lv_obj_add_state(p->copy_all, LV_STATE_CHECKED);
    else lv_obj_remove_state(p->copy_all, LV_STATE_CHECKED);
}

static void copy_ok_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    uint64_t to = 0;
    for (int c = 0; c < p->n_chans && c < CAMS; ++c)
        if (p->copy_box[c] && lv_obj_has_state(p->copy_box[c], LV_STATE_CHECKED)) to |= 1ull << p->chans[c];
    /* every camera ticked: they become every camera's rules */
    int all = copy_every(p);
    ui_popup_close();
    p->copy_all = NULL;
    memset(p->copy_box, 0, sizeof p->copy_box);
    if (!to) return;
    int rc = copy_events(p, p->cam, to, all);
    rules_list(p);
    footer_build(p);
    if (rc < 0) return;
    char who[24];
    ui_chan_ref(p->cam, who, sizeof who);
    if (all) ui_toast(UI_TOAST_OK, _("%s's events are every camera's now; Save writes them"), who);
    else ui_toast(UI_TOAST_OK, ui_tn(__builtin_popcountll(to), "%s's events copied to %d camera; Save writes them", "%s's events copied to %d cameras; Save writes them"), who, __builtin_popcountll(to));
}

static void copy_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    if (!may_change()) return;
    lv_obj_t *panel = ui_popup_open(NULL, 760);
    ui_popup_modal();
    lv_obj_set_style_pad_all(panel, VG_SPACE_XL, 0);
    lv_obj_set_style_pad_row(panel, VG_SPACE_MD, 0);
    lv_obj_set_style_border_color(panel, UI_C(ACCENT), 0);
    char who[48];
    ui_chan_ref(p->cam, who, sizeof who);
    lv_obj_t *t = ui_label(panel, "", VG_FONT_LG_LV, UI_C(TEXT));
    lv_label_set_text_fmt(t, _("Copy %s's %s to..."), who, p->mode == PG_REC ? _("recorder events") : _("events"));
    /* All, then a box per channel (in columns), the one copied from left
     * out; one without a camera dimmed */
    p->copy_all = lv_checkbox_create(panel);
    lv_checkbox_set_text(p->copy_all, _("All"));
    ui_focus_style(p->copy_all);
    ui_popup_focus_add(p->copy_all);
    lv_obj_add_event_cb(p->copy_all, copy_all_cb, LV_EVENT_VALUE_CHANGED, p);
    lv_obj_t *grid = lv_obj_create(panel);
    ui_plain(grid);
    ui_ring_room(grid);
    lv_obj_set_size(grid, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_max_height(grid, lv_display_get_vertical_resolution(NULL) / 2, 0);
    lv_obj_set_layout(grid, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_row(grid, VG_SPACE_SM, 0);
    lv_obj_set_style_pad_column(grid, VG_SPACE_MD, 0);
    memset(p->copy_box, 0, sizeof p->copy_box);
    for (int c = 0; c < p->n_chans && c < CAMS; ++c) {
        if (p->chans[c] == p->cam) continue;
        char nm[64];
        chan_name(p->chans[c], nm, sizeof nm);
        lv_obj_t *cb = lv_checkbox_create(grid);
        lv_checkbox_set_text(cb, nm);
        lv_obj_set_width(cb, UI_PX(220));
        if (!(p->has_cam >> p->chans[c] & 1)) lv_obj_set_style_text_color(cb, UI_C(TEXT2), 0);
        ui_focus_style(cb);
        ui_popup_focus_add(cb);
        lv_obj_add_event_cb(cb, copy_box_cb, LV_EVENT_VALUE_CHANGED, p);
        p->copy_box[c] = cb;
    }
    lv_obj_t *note = ui_label(panel, _("Copies the switches, schedules and actions. A kind the target camera cannot "
                                     "have is left as it is there. With every camera ticked they become every "
                                     "camera's."),
                              VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_set_width(note, LV_PCT(100));
    lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
    lv_obj_t *row = lv_obj_create(panel);
    ui_plain(row);
    ui_ring_room(row);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(row, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, VG_SPACE_MD, 0);
    lv_obj_t *no = ui_btn(row, LV_SYMBOL_CLOSE, TR(S_CANCEL));
    lv_obj_add_event_cb(no, copy_cancel_cb, LV_EVENT_CLICKED, p);
    lv_obj_t *ok = ui_btn(row, LV_SYMBOL_COPY, _("Copy"));
    ui_btn_accent(ok);
    lv_obj_add_event_cb(ok, copy_ok_cb, LV_EVENT_CLICKED, p);
    ui_popup_focus(row, ok, LV_GRIDNAV_CTRL_ROLLOVER);
    ui_popup_focus_obj(p->copy_all);
    ui_popup_place(NULL);
}

/* ---- the editors ---- */

static lv_color_t arm_color(char c) { return c == 'A' ? UI_C(ACCENT) : UI_C(PANEL2); }

static int sw_on(lv_obj_t *sw) { return sw && lv_obj_has_state(sw, LV_STATE_CHECKED); }

/* A rule's text field set, the bytes after it zero: rules are compared
 * whole (memcmp), as left the same or changed. */
static void str_set(char *dst, size_t cap, const char *v)
{
    memset(dst, 0, cap);
    snprintf(dst, cap, "%s", v);
}

#define ALARM_OUTS 8                    /* config.h's ALARM_OUTS_MAX: a rule's outputs 1..8 */

/* A list field's text as bits into *m; one that does not read leaves *m
 * as it was, said in a toast. */
static void list_read(lv_obj_t *ta, int max, const char *what, unsigned long long *m)
{
    if (!ta) return;
    unsigned long long v;
    if (list_parse(lv_textarea_get_text(ta), max, &v) == 0) *m = v;
    else ui_toast(UI_TOAST_WARN, _("%s: numbers 1..%d, separated by commas; kept as it was"), what, max);
}

/* What the actions editor's widgets say, into the rule. */
static void editor_read(rules_t *p)
{
    if (p->edit >= 0 && p->edit_kind == ED_LOITER && p->cam >= 0 && p->cam < CAMS) {
        p->loit_s[p->cam] = ui_set_number_get(p->num_loit);
        p->loit_who[p->cam] = (int)lv_dropdown_get_selected(p->dd_loit_who);
        return;
    }
    if (p->edit < 0 || p->edit_kind != ED_ACTS || p->ro) return;
    rule_t *r = &p->r[p->edit];
    r->latch = sw_on(p->sw_latch);
    r->cooldown = ui_set_number_get(p->num_cool);
    if (p->sw_popup) r->popup = sw_on(p->sw_popup);
    r->toast = sw_on(p->sw_toast);
    r->buzzer = sw_on(p->sw_buzz);
    if (p->sw_rec) r->record = sw_on(p->sw_rec);
    list_read(p->ta_rec, UI_MAX_CHANNELS, _("Also record cameras"), &r->record_cameras);
    unsigned long long m = r->alarm_out;
    list_read(p->ta_out, ALARM_OUTS, _("Alarm output"), &m);
    r->alarm_out = (unsigned char)m;
    m = r->camera_out;
    if (p->ta_camout) list_read(p->ta_camout, ALARM_OUTS, _("Camera's alarm output"), &m);
    r->camera_out = (unsigned char)m;
    if (p->sw_ftp) r->ftp = sw_on(p->sw_ftp);
    list_read(p->ta_tour, UI_MAX_CHANNELS, _("Tour cameras"), &r->tour);
    if (p->sw_snap) r->snapshot = sw_on(p->sw_snap);
    r->mail = sw_on(p->sw_mail);
    r->telegram = sw_on(p->sw_tg);
    r->center = sw_on(p->sw_center);
    if (p->dd_hook) {
        int h = (int)lv_dropdown_get_selected(p->dd_hook);
        char hk[sizeof r->hook];
        snprintf(hk, sizeof hk, "%s", h == 0 ? "" : h == 1 ? _("all") : h - 2 < p->n_hook_names ? p->hook_names[h - 2] : r->hook);
        str_set(r->hook, sizeof r->hook, hk);
    }
    int sel = ui_chan_pick_get(p->dd_ptz);
    r->ptz_camera = sel > 0 && sel <= p->n_cams ? p->cams[sel - 1] + 1 : 0;
    str_set(r->ptz_preset, sizeof r->ptz_preset, lv_textarea_get_text(p->ta_preset));
}

static void editor_shut(rules_t *p)
{
    p->edit = -1;
    p->edit_kind = ED_NONE;
    p->week = NULL;
    p->sw_popup = p->sw_rec = p->sw_snap = p->dd_hook = p->brushes = NULL;
    p->num_loit = p->dd_loit_who = p->loit_area_lbl = NULL;
    p->ta_out = p->ta_camout = p->sw_ftp = p->ta_tour = NULL;
    p->ro = 0;
    lv_obj_clean(p->editor);
    lv_obj_add_flag(p->editor, LV_OBJ_FLAG_HIDDEN);
    if (p->top) lv_obj_remove_flag(p->top, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(p->list_sec, LV_OBJ_FLAG_HIDDEN);
    if (p->footer) lv_obj_remove_flag(p->footer, LV_OBJ_FLAG_HIDDEN);
    rules_list(p);
    footer_build(p);
    lv_obj_scroll_to_y(lv_obj_get_parent(p->editor), 0, LV_ANIM_OFF);
}

/* OK: kept on the page (a camera's rule made on opening and left as it
 * was goes again); Save writes it. */
static void editor_close(rules_t *p)
{
    if (p->edit < 0) return;
    editor_read(p);
    const char *src = p->r[p->edit].source;
    char s[16];
    snprintf(s, sizeof s, "%s", src);
    if (p->edit_created && rule_same(&p->r[p->edit], &p->edit_from)) rule_drop(p, p->edit);
    else rule_fold(p, s, rcam(p));
    editor_shut(p);
}

static void editor_cancel(rules_t *p)
{
    if (p->edit < 0) return;
    if (p->edit_created) rule_drop(p, p->edit);
    else p->r[p->edit] = p->edit_from;
    if (p->cam >= 0 && p->cam < CAMS) {
        p->ign[p->cam] = p->ign_from;
        if (p->edit_kind == ED_LOITER) {
            p->loit_s[p->cam] = p->loit_from[0];
            p->loit_who[p->cam] = p->loit_from[1];
            p->loit_area[p->cam] = p->loit_from[2];
        }
    }
    editor_shut(p);
}

static void ok_cb(lv_event_t *e) { editor_close(lv_event_get_user_data(e)); }
static void cancel_cb(lv_event_t *e) { editor_cancel(lv_event_get_user_data(e)); }

static void brush_set(rules_t *p, int i)
{
    p->week->brush = i ? '-' : 'A';
    for (int k = 0; k < 2; ++k) {
        if (k == i) lv_obj_add_state(p->brush_btn[k], LV_STATE_CHECKED);
        else lv_obj_remove_state(p->brush_btn[k], LV_STATE_CHECKED);
    }
}

static void brush_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    brush_set(p, lv_event_get_target(e) == p->brush_btn[1]);
}

/* The preset lit: the one the week is, else Custom (with its brushes). */
static void presets_show(rules_t *p, int custom)
{
    int k = p->edit >= 0 ? preset_of(&p->r[p->edit]) : N_PRESETS;
    if (custom) k = N_PRESETS;
    for (int i = 0; i <= N_PRESETS; ++i) {
        if (i == k) lv_obj_add_state(p->preset_btn[i], LV_STATE_CHECKED);
        else lv_obj_remove_state(p->preset_btn[i], LV_STATE_CHECKED);
    }
    if (k == N_PRESETS) lv_obj_remove_flag(p->brushes, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(p->brushes, LV_OBJ_FLAG_HIDDEN);
}

static void preset_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    int k = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    if (p->edit < 0) return;
    if (k < N_PRESETS) preset_fill(&p->r[p->edit], k);
    lv_obj_invalidate(p->week->obj);
    presets_show(p, k == N_PRESETS);
}

static void week_changed(void *user)
{
    rules_t *p = user;
    presets_show(p, 1);
}

static void copy_day_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    rule_t *r = &p->r[p->edit];
    for (int d = 0; d < 7; ++d)
        if (d != p->week->cy) memcpy(r->day[d], r->day[p->week->cy], SLOTS + 1);
    ui_toast(UI_TOAST_OK, _("%s copied to every day"), _(ui_week_day_names[p->week->cy]));
    lv_obj_invalidate(p->week->obj);
}

/* A class ticked: reported by the camera picked. */
static void class_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    lv_obj_t *cb = lv_event_get_target(e);
    int ci = (int)(intptr_t)lv_obj_get_user_data(cb), on = lv_obj_has_state(cb, LV_STATE_CHECKED);
    int all = classes_of(AL()->class_kinds[ci]), ch = p->cam;
    if (ch < 0 || ch >= CAMS) return;
    if (!on && ((p->ign[ch] | 1 << ci) & all) == all) {
        ui_toast(UI_TOAST_WARN, _("One class at least: to report none, switch the kind off"));
        lv_obj_add_state(cb, LV_STATE_CHECKED);
        return;
    }
    if (on) p->ign[ch] &= ~(1 << ci);
    else p->ign[ch] |= 1 << ci;
}

/* Recorder events: the classes a kind is made of (a vehicle: bicycle, car,
 * ...), each ticked when reported; a kind of one class has none to tick. */
static void classes_section(rules_t *p, const char *src)
{
    int t = -1;
    for (int k = 0; k < REC_CLASSED; ++k)
        if (!strcmp(src, k_rec_sources[k])) t = k;
    if (t < 0 || !AL()->n_classes || p->cam < 0 || p->cam >= p->n_rate) return;
    int all = classes_of(UI_DET_PERSON << t);
    if (!all || !(all & (all - 1))) return;
    lv_obj_t *sec = ui_set_section(p->editor, _("Classes"));
    lv_obj_t *box = ui_set_hbox(ui_set_row(sec, _("Reported"), _("What this camera reports; a class not ticked it leaves "
                                                            "out (its finds are no event).")));
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_ROW_WRAP);
    for (int ci = 0; ci < AL()->n_classes && ci < 31; ++ci) {
        if (!(all >> ci & 1)) continue;
        lv_obj_t *cb = lv_checkbox_create(box);
        lv_checkbox_set_text(cb, AL()->class_names[ci]);
        ui_focus_style(cb);
        lv_group_add_obj(ui_set_group(p->s), cb);
        if (!(p->ign[p->cam] >> ci & 1)) lv_obj_add_state(cb, LV_STATE_CHECKED);
        lv_obj_set_user_data(cb, (void *)(intptr_t)ci);
        lv_obj_add_event_cb(cb, class_cb, LV_EVENT_VALUE_CHANGED, p);
    }
}

static lv_obj_t *switch_row(rules_t *p, lv_obj_t *sec, const char *label, const char *help, int on)
{
    return ui_set_switch(p->s, ui_set_row(sec, label, help), on);
}

static void acts_editor(rules_t *p, rule_t *r, const char *src)
{
    ui_set_t *s = p->s;
    lv_obj_t *sec = ui_set_section(p->editor, NULL);
    p->sw_latch = switch_row(p, sec, _("Until acknowledged"),
                             _("Listed (and the buzzer on) after it ends, until somebody acknowledges it."), r->latch);
    p->num_cool = ui_set_number(s, ui_set_row(sec, _("Cooldown (s)"),
                                              _("A new start this soon after the actions ran runs none.")),
                                r->cooldown, 0, 86400);
    if (p->mode == PG_REC) classes_section(p, src);

    sec = ui_set_section(p->editor, _("What it does"));
    if (p->mode != PG_SYS)
        p->sw_popup = switch_row(p, sec, _("Show full screen"), _("The camera full screen for a while (Actions), "
                                                             "then the view before; not while a menu is open."),
                                 r->popup);
    p->sw_toast = switch_row(p, sec, _("Message on screen"), NULL, r->toast);
    p->sw_buzz = switch_row(p, sec, _("Buzzer"), _("While the alarm lasts, at most the time set in Actions."), r->buzzer);
    if (p->mode != PG_SYS || !strcmp(src, "camera_offline"))
        p->sw_rec = switch_row(p, sec, _("Record"), _("The camera records while the alarm lasts and a while after "
                                                 "(Actions), whatever its Record schedule says; not when its Record "
                                                 "Mode is Stop."), r->record);
    lv_obj_t *box = ui_set_row(sec, _("Also record cameras"), _("Channels, separated by commas: 1,3."));
    char l[200];
    list_text(r->record_cameras, l, sizeof l);
    p->ta_rec = ui_set_text(s, box, l, 2 * 9 - 1 + (UI_MAX_CHANNELS - 9) * 3, 200);
    if (p->mode != PG_SYS) {
        p->sw_snap = switch_row(p, sec, _("Snapshot"),
                                AL()->snapshots ? NULL : _("Kept for when this vigild has snapshots: none are taken now."),
                                r->snapshot);
    }
    p->sw_mail = switch_row(p, sec, _("Mail"), _("Through Network > SMTP, to the addresses in Actions; alarms "
                                            "together go in one mail."), r->mail);
    p->sw_tg = switch_row(p, sec, _("Telegram"), _("Through Network > Telegram's bot: the alarm, a picture of the "
                                              "camera and a clip, as set there."), r->telegram);
    p->sw_center = switch_row(p, sec, _("Alarm center"), _("Its start and stop, to Network > Alarm center."), r->center);
    {
        /* the recorder's relays: as many as Actions' GPIOs, else the board's own */
        int outs = AL()->outputs ? AL()->outputs() : 0;
        char help[320];
        if (outs)
            snprintf(help, sizeof help, _("The recorder's alarm outputs (relays) switched on, separated by commas: "
                     "1,2 (this one has %d). For the time set in Actions; acknowledging switches them off."), outs);
        else
            snprintf(help, sizeof help, _("The recorder's alarm outputs, separated by commas: 1,2. This one has none "
                     "vigil knows: set their GPIOs in Actions."));
        list_text(r->alarm_out, l, sizeof l);
        p->ta_out = ui_set_text(s, ui_set_row(sec, _("Alarm output"), help), l, 2 * ALARM_OUTS - 1, 120);
    }
    if (p->mode != PG_SYS) {
        char help[200] = "The camera's own alarm outputs (relays), switched over its protocol the same way: 1.";
        ui_ev_caps_t c;
        if (p->cam >= 0 && AL()->ev_caps) {
            AL()->ev_caps(p->cam, 0, &c);
            if (c.state == UI_EVC_KNOWN && c.outputs >= 0)
                snprintf(help + strlen(help), sizeof help - strlen(help), _(" This camera says it has %d."), c.outputs);
        }
        list_text(r->camera_out, l, sizeof l);
        p->ta_camout = ui_set_text(s, ui_set_row(sec, _("Camera's alarm output"), help), l, 2 * ALARM_OUTS - 1, 120);
        char share[24] = "";
        int asec = section("alarm_actions"), f = asec >= 0 ? field_of(asec, "ftp_share") : -1;
        if (f >= 0) ui_model()->get_value(asec, -1, f, share, sizeof share);
        char fh[256];
        if (share[0])
            snprintf(fh, sizeof fh, _("The alarm's snapshot and clip to the FTP share %s (Actions); the clip of what "
                     "the camera recorded."), share);
        else
            snprintf(fh, sizeof fh, _("No FTP share is chosen in Actions: nothing is sent until one is."));
        p->sw_ftp = switch_row(p, sec, _("FTP upload"), fh, r->ftp);
    }
    list_text(r->tour, l, sizeof l);
    p->ta_tour = ui_set_text(s, ui_set_row(sec, _("Tour cameras"), _("Shown full screen in turn on this screen, each for "
                                                                "the time set in Actions, then the view before: "
                                                                "1,2,5. One camera: that one.")),
                             l, 2 * 9 - 1 + (UI_MAX_CHANNELS - 9) * 3, 200);
    {
        /* None, All, then each webhook of Network > Webhooks; a name no
         * hook has any more is kept, listed last. */
        char opts[400] = "None\nAll";
        int hsec = section("hooks"), hsel = !strcmp(r->hook, "all") ? 1 : 0, nf = hsec >= 0 ? field_of(hsec, "name") : -1;
        p->n_hook_names = 0;
        int n = hsec >= 0 && nf >= 0 ? ui_model()->item_count(hsec) : 0;
        for (int k = 0; k < n && p->n_hook_names < 8; ++k) {
            char *nm = p->hook_names[p->n_hook_names];
            ui_model()->get_value(hsec, k, nf, nm, sizeof p->hook_names[0]);
            if (!nm[0]) continue;
            if (!strcmp(nm, r->hook)) hsel = 2 + p->n_hook_names;
            ++p->n_hook_names;
        }
        if (r->hook[0] && strcmp(r->hook, "all") && hsel == 0 && p->n_hook_names < 8) {
            /* Copied by length: GCC cannot tell the rule's name from the
             * list (-Wrestrict on snprintf). */
            char *dst = p->hook_names[p->n_hook_names];
            size_t len = strnlen(r->hook, sizeof p->hook_names[0] - 1);
            memmove(dst, r->hook, len);
            dst[len] = 0;
            hsel = 2 + p->n_hook_names++;
        }
        for (int k = 0; k < p->n_hook_names; ++k) {
            size_t l = strlen(opts);
            snprintf(opts + l, sizeof opts - l, "\n%s", p->hook_names[k]);
        }
        p->dd_hook = ui_set_dropdown(s, ui_set_row(sec, _("Webhook"), _("Its start, and its end where the hook says so, "
                                                                     "to a webhook of Network > Webhooks, or to all.")),
                                     opts, hsel, 200);
    }
    int sel = 0;
    for (int c = 0; c < p->n_cams; ++c)
        if (r->ptz_camera == p->cams[c] + 1) sel = c + 1;
    box = ui_set_row(sec, _("PTZ camera"), _("Goes to the preset when the alarm starts."));
    p->dd_ptz = ui_chan_pick(box, ui_set_group(s), _("None"), p->cams, p->n_cams, sel);
    ui_chan_pick_need(p->dd_ptz, 1, p->cams, p->n_cams, UI_CAP_PTZ);
    ui_chan_pick_fit(p->dd_ptz);
    lv_obj_t *hb = ui_set_hbox(box);
    ui_label(hb, _("preset"), VG_FONT_MD_LV, UI_C(TEXT2));
    p->ta_preset = ui_set_text(s, hb, r->ptz_preset, 31, 120);
    if (r->ptz_camera > 0 && ui_model()->ptz_info) {
        ui_ptz_t pi;
        if (ui_model()->ptz_info(r->ptz_camera - 1, &pi) == 0 && pi.n_presets) {
            char hint[200] = "Its presets:";
            for (int k = 0; k < pi.n_presets && k < 8; ++k) {
                size_t l = strlen(hint);
                snprintf(hint + l, sizeof hint - l, " %s%s%s%s", pi.presets[k].token, pi.presets[k].name[0] ? " (" : "",
                         pi.presets[k].name, pi.presets[k].name[0] ? ")" : "");
            }
            ui_set_note(lv_obj_get_parent(box), hint, UI_C(TEXT2));
        }
    }
}

static void sched_editor(rules_t *p, rule_t *r)
{
    ui_set_t *s = p->s;
    lv_obj_t *sec = ui_set_section(p->editor, NULL);
    lv_obj_set_style_pad_row(sec, VG_SPACE_SM, 0);        /* the buttons off the week's grid */
    lv_obj_t *top = ui_set_hbox(sec);
    for (int k = 0; k <= N_PRESETS; ++k) {
        char name[96];
        if (k < N_PRESETS) preset_name(k, name, sizeof name);
        p->preset_btn[k] = ui_set_button(s, top, NULL, k < N_PRESETS ? name : _("Custom"));
        lv_obj_set_user_data(p->preset_btn[k], (void *)(intptr_t)k);
        lv_obj_add_event_cb(p->preset_btn[k], preset_cb, LV_EVENT_CLICKED, p);
    }
    p->brushes = ui_set_hbox(sec);
    p->brush_btn[0] = ui_set_button(s, p->brushes, NULL, _("Armed"));
    p->brush_btn[1] = ui_set_button(s, p->brushes, NULL, _("Off"));
    for (int k = 0; k < 2; ++k) lv_obj_add_event_cb(p->brush_btn[k], brush_cb, LV_EVENT_CLICKED, p);
    lv_obj_t *b = ui_set_button(s, p->brushes, LV_SYMBOL_COPY, _("Copy the day to all days"));
    lv_obj_add_event_cb(b, copy_day_cb, LV_EVENT_CLICKED, p);
    p->week = ui_week_create(sec, ui_set_group(s), r->day, arm_color);
    if (p->week) {
        p->week->changed = week_changed;
        p->week->user = p;
        brush_set(p, 0);
    }
    presets_show(p, 0);
    ui_set_note(sec, p->mode == PG_REC
                         ? _("Blue half hours are armed: the actions run. Outside them it is still looked for, recorded "
                           "by the Record schedule and listed; the actions stay quiet.")
                         : _("Blue half hours are armed: the actions run. Outside them it is still shown, recorded by "
                           "the Record schedule and listed; the actions stay quiet."),
                UI_C(TEXT2));
}

/* ---- Loitering's editor: how long, who, where ---- */

static void loit_area_show(rules_t *p)
{
    if (!p->loit_area_lbl || p->cam < 0 || p->cam >= CAMS) return;
    int v = p->loit_area[p->cam];
    if (!v) {
        lv_label_set_text(p->loit_area_lbl, _("The whole picture"));
        return;
    }
    float x, y, w, h;
    area_unpack(v, &x, &y, &w, &h);
    lv_label_set_text_fmt(p->loit_area_lbl, _("A box: %d %% across from %d %%, %d %% down from %d %%"), (int)(w * 100 + 0.5f),
                          (int)(x * 100 + 0.5f), (int)(h * 100 + 0.5f), (int)(y * 100 + 0.5f));
}

static void loit_area_done(void *user, const ui_ai_area_t *a)
{
    rules_t *p = user;
    if (p->edit < 0 || p->edit_kind != ED_LOITER || p->cam < 0 || p->cam >= CAMS) return;
    char t[64];
    snprintf(t, sizeof t, "%.3f,%.3f,%.3f,%.3f", a->x, a->y, a->w, a->h);
    p->loit_area[p->cam] = area_pack(t);
    loit_area_show(p);
}

static void loit_draw_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    if (p->cam < 0 || p->cam >= CAMS) return;
    ui_ai_area_t a, *init = NULL;
    if (p->loit_area[p->cam]) {
        area_unpack(p->loit_area[p->cam], &a.x, &a.y, &a.w, &a.h);
        init = &a;
    }
    char cam[48], title[128];
    ui_chan_ref(p->cam, cam, sizeof cam);
    snprintf(title, sizeof title, _("Where loitering counts on %s"), cam);
    ui_ai_area_pick(p->cam, init, title,
                    _("Drag across the picture: a person counts by where their feet are, a vehicle by its middle."),
                    loit_area_done, p);
}

static void loit_whole_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    if (p->cam < 0 || p->cam >= CAMS) return;
    p->loit_area[p->cam] = 0;
    loit_area_show(p);
}

static void loit_editor(rules_t *p)
{
    ui_set_t *s = p->s;
    int ch = p->cam >= 0 && p->cam < CAMS ? p->cam : 0;
    lv_obj_t *sec = ui_set_section(p->editor, NULL);
    p->num_loit = ui_set_number(s, ui_set_row(sec, _("Staying at least (s)"),
                                              _("How long a person or vehicle stays in the area before it is loitering: "
                                              "5 s to an hour.")),
                                p->loit_s[ch] ? p->loit_s[ch] : 30, 5, 3600);
    lv_obj_t *wb = ui_set_row(sec, _("Who"), _("What is watched: people, vehicles, or both."));
    p->dd_loit_who = ui_set_dropdown(s, wb, _("People and vehicles\nPeople\nVehicles"), p->loit_who[ch], 240);
    lv_obj_t *ab = ui_set_row(sec, _("Area"), _("Where in the picture it counts."));
    p->loit_area_lbl = ui_label(ab, "", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_t *b = ui_set_button(s, ab, LV_SYMBOL_EDIT, _("Draw on the picture"));
    lv_obj_add_event_cb(b, loit_draw_cb, LV_EVENT_CLICKED, p);
    b = ui_set_button(s, ab, LV_SYMBOL_CLOSE, _("Whole picture"));
    lv_obj_add_event_cb(b, loit_whole_cb, LV_EVENT_CLICKED, p);
    loit_area_show(p);
    ui_set_note(sec, _("The recorder follows each person and vehicle it finds from one look to the next; one that stays "
                     "in the area this long is loitering: the camera's Loitering event, for as long as it stays, with "
                     "this row's actions in its schedule. It is recorded, found in Event search and counted in "
                     "Activity."),
                UI_C(TEXT2));
}

/* Everything in `o` one can change, disabled: an editor shown read only. */
static void lock_tree(rules_t *p, lv_obj_t *o)
{
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *c = lv_obj_get_child(o, (int32_t)i);
        if (lv_obj_check_type(c, &lv_switch_class) || lv_obj_check_type(c, &lv_textarea_class) ||
            lv_obj_check_type(c, &lv_dropdown_class) || lv_obj_check_type(c, &lv_checkbox_class) ||
            lv_obj_check_type(c, &lv_button_class) || (p->week && c == p->week->obj)) {
            lv_obj_add_state(c, LV_STATE_DISABLED);
            continue;
        }
        lock_tree(p, c);
    }
}

static void editor_open(rules_t *p, const char *src, int kind)
{
    if (p->edit >= 0) editor_close(p);
    int own, i = rule_in_force(p, src, rcam(p), &own);
    int created = !own;
    p->edit_from = i >= 0 ? p->r[i] : (rule_t){ 0 };
    if (i < 0) rule_default(&p->edit_from, src, rcam(p));
    p->edit_from.camera = rcam(p);
    if (created) {
        i = rule_make(p, src, rcam(p));
        if (i < 0) return;
    }
    p->edit = i;
    p->edit_kind = kind;
    p->edit_created = created;
    p->ign_from = p->cam >= 0 && p->cam < CAMS ? p->ign[p->cam] : 0;
    if (p->cam >= 0 && p->cam < CAMS) {
        p->loit_from[0] = p->loit_s[p->cam];
        p->loit_from[1] = p->loit_who[p->cam];
        p->loit_from[2] = p->loit_area[p->cam];
    }
    rule_t *r = &p->r[i];
    if (p->top) lv_obj_add_flag(p->top, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(p->list_sec, LV_OBJ_FLAG_HIDDEN);
    if (p->footer) lv_obj_add_flag(p->footer, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(p->editor, LV_OBJ_FLAG_HIDDEN);

    char title[128], who[48], lbl[64];
    snprintf(lbl, sizeof lbl, "%s", src_label(src_index(src)));
    char *paren = strstr(lbl, " (recorder)");
    if (paren) *paren = 0;
    if (p->cam >= 0) ui_chan_ref(p->cam, who, sizeof who);
    snprintf(title, sizeof title, "%s \xc2\xb7 %s " "\xe2\x80\x94" " %s", lbl, p->cam >= 0 ? who : _("the recorder"),
             kind == ED_SCHED ? _("schedule") : kind == ED_LOITER ? _("how long, who, where") : _("actions"));
    ui_label(p->editor, title, VG_FONT_LG_LV, UI_C(TEXT));
    /* without the permission to change it, it is shown, not edited */
    p->ro = !ui_allowed(UI_PERM_SYSTEM);
    if (p->ro)
        ui_set_note(p->editor, _(LV_SYMBOL_WARNING "  Read only: changing what events do needs the system permission."),
                    UI_C(WARN));
    if (kind == ED_SCHED) sched_editor(p, r);
    else if (kind == ED_LOITER) loit_editor(p);
    else acts_editor(p, r, src);
    if (p->ro) lock_tree(p, p->editor);

    lv_obj_t *row = ui_set_hbox(p->editor);
    lv_obj_t *no = ui_set_button(p->s, row, LV_SYMBOL_CLOSE, p->ro ? _("Close") : TR(S_CANCEL));
    lv_obj_add_event_cb(no, cancel_cb, LV_EVENT_CLICKED, p);
    if (!p->ro) {
        lv_obj_t *ok = ui_set_button(p->s, row, LV_SYMBOL_OK, _("OK"));
        ui_btn_accent(ok);
        lv_obj_add_event_cb(ok, ok_cb, LV_EVENT_CLICKED, p);
        ui_set_note(p->editor, _("OK keeps the changes on this page; Save writes them."), UI_C(TEXT2));
    }
    lv_obj_scroll_to_y(lv_obj_get_parent(p->editor), 0, LV_ANIM_OFF);
    lv_group_focus_obj(p->ro ? no : kind == ED_SCHED ? p->preset_btn[0] : kind == ED_LOITER ? p->num_loit : p->sw_latch);
}

static void rules_reload(rules_t *p)
{
    p->gen = generation();
    p->n = rules_load(p->r, RULES_MAX);
    if (p->n < 0) p->n = 0;
    memcpy(p->stored, p->r, sizeof p->r[0] * (size_t)p->n);
    p->n_stored = p->n;
    p->n_ev = ev_modes_load(p->ev, CAMS);
    memcpy(p->ev_stored, p->ev, sizeof p->ev);
    cam_field_load("protocol", k_protos, 6, p->proto, CAMS);
    p->n_rate = cam_field_load("rec_detect", k_rec_rates, 5, p->rate, CAMS);
    for (int ch = 0; ch < p->n_rate; ++ch)
        if (p->rate[ch] == 4) p->rate[ch] = 2;  /* "motion", from before the motion gate: normal (recdet_rate_of) */
    cam_field_load("rec_sensitivity", k_rec_sens, 3, p->sens, CAMS);
    memcpy(p->rate_stored, p->rate, sizeof p->rate);
    memset(p->rate_kept, 0, sizeof p->rate_kept);
    memcpy(p->sens_stored, p->sens, sizeof p->sens);
    ign_load(p->ign, CAMS);
    memcpy(p->ign_stored, p->ign, sizeof p->ign);
    loit_load(p->loit_s, p->loit_who, p->loit_area, CAMS);
    memcpy(p->loit_s_st, p->loit_s, sizeof p->loit_s);
    memcpy(p->loit_who_st, p->loit_who, sizeof p->loit_who);
    memcpy(p->loit_area_st, p->loit_area, sizeof p->loit_area);
}

/* Recorder events: the engine's bar, and what the camera picked gets now. */
static void rec_tick(lv_timer_t *t)
{
    rules_t *p = lv_timer_get_user_data(t);
    if (!AL() || !AL()->rec_status) return;
    ui_rec_det_t *st = calloc(1, sizeof *st);
    if (!st) return;
    AL()->rec_status(st);
    int used = st->actual_pct > 100 ? 100 : st->actual_pct < 0 ? 0 : st->actual_pct;
    int plan = st->planned_pct > 100 ? 100 : st->planned_pct;
    lv_obj_t *track = lv_obj_get_parent(p->bar_fill);
    int32_t tw = lv_obj_get_width(track);
    lv_obj_set_width(p->bar_fill, tw * used / 100);
    lv_obj_set_style_bg_color(p->bar_fill, st->planned_pct > 100 ? UI_C(BAD) : used >= 80 ? UI_C(WARN) : UI_C(OK), 0);
    lv_obj_set_x(p->bar_mark, tw * plan / 100 - 1);
    char t1[288];
    if (st->planned_pct > 100)
        snprintf(t1, sizeof t1, _("Engine: %d %% used now. The settings ask for up to %d %%: each camera gets its "
                 "share, fewer looks than set."), st->actual_pct, st->planned_pct);
    else
        snprintf(t1, sizeof t1, ui_tn(st->room_normal, "Engine: %d %% used now; the settings ask for up to %d %% (less while nothing "
                 "moves). Room left: %d more camera at Normal.", "Engine: %d %% used now; the settings ask for up to %d %% (less while nothing "
                 "moves). Room left: %d more cameras at Normal."), st->actual_pct, st->planned_pct, st->room_normal);
    lv_label_set_text(p->bar_lbl, t1);
    if (p->mem_box && st->mem_mb) {
        lv_obj_remove_flag(p->mem_box, LV_OBJ_FLAG_HIDDEN);
        lv_obj_update_layout(p->mem_box);
        int32_t mw = lv_obj_get_width(lv_obj_get_parent(p->mem_seg[0]));
        unsigned sum = 0;
        for (int k = 0; k < 4; ++k) {
            unsigned u = st->mem_used_mb[k];
            if (sum + u > st->mem_mb) u = st->mem_mb > sum ? st->mem_mb - sum : 0;
            sum += u;
            lv_obj_set_width(p->mem_seg[k], (int32_t)((int64_t)mw * u / st->mem_mb));
        }
        char t3[448];
        snprintf(t3, sizeof t3,
                 _("Video memory for the analytics: %u MB of %u MB held now (detection %u, plates %u, faces %u, face "
                 "search %u MB). Operation > Mode trades channels and picture size for more."),
                 sum, st->mem_mb, st->mem_used_mb[0], st->mem_used_mb[1], st->mem_used_mb[2], st->mem_used_mb[3]);
        lv_label_set_text(p->mem_lbl, t3);
    } else if (p->mem_box) {
        lv_obj_add_flag(p->mem_box, LV_OBJ_FLAG_HIDDEN);
    }
    int ch = p->cam;
    if (p->now_lbl && ch >= 0 && ch < UI_MAX_CHANNELS) {
        /* the settings saved are what runs: nothing to say of a camera that
         * does not look by them */
        char t2[160] = "";
        if (ch < p->n_rate && p->rate_stored[ch]) {
            if (!st->ch[ch].looking)
                snprintf(t2, sizeof t2, _("Not looking: %s"), st->ch[ch].why[0] ? ui_tm(st->ch[ch].why) : _("starting"));
            else
                snprintf(t2, sizeof t2, _("%.1f looks a second (at most %.0f; none while nothing moves)"),
                         (double)st->ch[ch].got_ps, (double)st->ch[ch].want_ps);
        } else {
            snprintf(t2, sizeof t2, _("Not looked at"));
        }
        lv_label_set_text(p->now_lbl, t2);
    }
    free(st);
}

/* mode: PG_CAM, PG_SYS, PG_REC */
static void *rules_open(ui_set_t *s, lv_obj_t *pane, int mode)
{
    if (!AL() || section("alarm_rules") < 0) {
        ui_set_hide_actions(s);
        ui_set_note(pane, _("This vigild has no alarm rules."), UI_C(TEXT2));
        return NULL;
    }
    unsigned kinds = 0;
    char why_face[96] = "", why_plate[160] = "";
    if (AL()->rec_status) {
        ui_rec_det_t *st = calloc(1, sizeof *st);
        if (st) {
            AL()->rec_status(st);
            kinds = st->kinds;
            snprintf(why_face, sizeof why_face, "%s", st->why_face);
            snprintf(why_plate, sizeof why_plate, "%s", st->why_plate);
            free(st);
        }
    }
    if (mode == PG_REC && !kinds) {
        ui_set_hide_actions(s);
        ui_set_note(pane, _("This recorder has no neural-network engine (or no detection model): it cannot look at "
                          "the cameras itself. What the cameras detect on their own is in Camera events."),
                    UI_C(TEXT2));
        return NULL;
    }
    rules_t *p = calloc(1, sizeof *p);
    rule_t *r = calloc(RULES_MAX, sizeof *r), *stored = calloc(RULES_MAX, sizeof *stored);
    if (!p || !r || !stored) {
        free(p);
        free(r);
        free(stored);
        return NULL;
    }
    p->r = r;
    p->stored = stored;
    p->s = s;
    p->mode = mode;
    p->kinds = kinds;
    snprintf(p->why_face, sizeof p->why_face, "%s", why_face);
    snprintf(p->why_plate, sizeof p->why_plate, "%s", why_plate);
    p->edit = -1;
    rules_reload(p);
    for (int c = 0; c < ui_model()->channels && c < CAMS; ++c)
        if (ui_channel(c)->configured) p->cams[p->n_cams++] = c;
    p->n_chans = ui_set_channels(p->chans, CAMS, &p->has_cam);
    p->cam = mode == PG_SYS ? -1 : 0;
    if (mode != PG_SYS)
        for (int c = 0; c < p->n_chans; ++c)       /* the first with a camera */
            if (p->has_cam >> p->chans[c] & 1) {
                p->cam = p->chans[c];
                break;
            }
    if (!ui_allowed(UI_PERM_SYSTEM))
        ui_set_note(pane, _(LV_SYMBOL_WARNING "  Changing what alarms do needs the system permission."), UI_C(WARN));
    if (mode != PG_SYS) {
        p->top = ui_set_hbox(pane);
        lv_obj_set_width(p->top, LV_PCT(100));
        ui_label(p->top, _("Camera"), VG_FONT_MD_LV, UI_C(TEXT2));
        p->cam_btn = ui_set_button(s, p->top, NULL, "");
        lv_obj_set_style_min_width(p->cam_btn, UI_PX(300), 0);
        lv_obj_set_flex_align(p->cam_btn, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_add_event_cb(p->cam_btn, cam_menu_cb, LV_EVENT_CLICKED, p);
        cam_btn_show(p);
        lv_obj_t *gap = lv_obj_create(p->top);
        ui_plain(gap);
        lv_obj_set_size(gap, 1, 1);
        lv_obj_set_flex_grow(gap, 1);
        lv_obj_t *cp = ui_set_button(s, p->top, LV_SYMBOL_COPY, _("Copy to..."));
        lv_obj_add_event_cb(cp, copy_cb, LV_EVENT_CLICKED, p);
    }
    p->editor = column(pane);
    lv_obj_add_flag(p->editor, LV_OBJ_FLAG_HIDDEN);
    p->list_sec = ui_set_section(pane, NULL);
    if (mode == PG_CAM && AL()->ev_caps) {
        lv_obj_t *cr = ui_set_hbox(p->list_sec);
        lv_obj_set_width(cr, LV_PCT(100));
        lv_obj_set_style_pad_bottom(cr, VG_SPACE_SM, 0);
        p->caps_lbl = ui_label(cr, "", VG_FONT_SM_LV, UI_C(TEXT2));
        lv_obj_set_flex_grow(p->caps_lbl, 1);
        lv_label_set_long_mode(p->caps_lbl, LV_LABEL_LONG_WRAP);
        p->caps_btn = ui_set_button(s, cr, LV_SYMBOL_REFRESH, _("Ask again"));
        lv_obj_add_event_cb(p->caps_btn, caps_ask_cb, LV_EVENT_CLICKED, p);
        caps_load(p, 1);
        p->tick = lv_timer_create(cam_tick, POLL_MS, p);
    }
    p->list = column(p->list_sec);
    lv_obj_set_style_pad_row(p->list, 0, 0);
    if (mode != PG_SYS) {
        p->footer = ui_set_section(pane, NULL);
        lv_obj_set_style_pad_row(p->footer, VG_SPACE_SM, 0);
    }
    if (mode == PG_REC) {
        p->tick = lv_timer_create(rec_tick, 1000, p);
        /* the engine: a bar of its use now, a mark where the settings put it */
        lv_obj_t *sec0 = ui_set_section(pane, NULL);
        lv_obj_t *track = lv_obj_create(sec0);
        ui_plain(track);
        lv_obj_set_size(track, lv_pct(100), 14);
        lv_obj_set_style_bg_color(track, UI_C(PANEL2), 0);
        lv_obj_set_style_bg_opa(track, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(track, 4, 0);
        lv_obj_remove_flag(track, LV_OBJ_FLAG_SCROLLABLE);
        p->bar_fill = lv_obj_create(track);
        ui_plain(p->bar_fill);
        lv_obj_set_size(p->bar_fill, 0, lv_pct(100));
        lv_obj_set_style_bg_opa(p->bar_fill, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(p->bar_fill, 4, 0);
        p->bar_mark = lv_obj_create(track);
        ui_plain(p->bar_mark);
        lv_obj_set_size(p->bar_mark, 2, lv_pct(100));
        lv_obj_set_style_bg_color(p->bar_mark, UI_C(TEXT), 0);
        lv_obj_set_style_bg_opa(p->bar_mark, LV_OPA_COVER, 0);
        p->bar_lbl = ui_label(sec0, "", VG_FONT_MD_LV, UI_C(TEXT));
        lv_obj_set_width(p->bar_lbl, lv_pct(100));
        lv_label_set_long_mode(p->bar_lbl, LV_LABEL_LONG_WRAP);
        /* the video memory set aside for the analytics, what each part holds */
        p->mem_box = lv_obj_create(sec0);
        ui_plain(p->mem_box);
        lv_obj_set_size(p->mem_box, lv_pct(100), LV_SIZE_CONTENT);
        lv_obj_set_layout(p->mem_box, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(p->mem_box, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(p->mem_box, VG_SPACE_SM, 0);
        lv_obj_set_style_pad_top(p->mem_box, VG_SPACE_SM, 0);
        lv_obj_t *mt = lv_obj_create(p->mem_box);
        ui_plain(mt);
        lv_obj_set_size(mt, lv_pct(100), 14);
        lv_obj_set_style_bg_color(mt, UI_C(PANEL2), 0);
        lv_obj_set_style_bg_opa(mt, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(mt, 4, 0);
        lv_obj_remove_flag(mt, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_layout(mt, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(mt, LV_FLEX_FLOW_ROW);
        static const lv_palette_t pal[4] = { LV_PALETTE_GREEN, LV_PALETTE_AMBER, LV_PALETTE_CYAN, LV_PALETTE_PURPLE };
        for (int k = 0; k < 4; ++k) {
            p->mem_seg[k] = lv_obj_create(mt);
            ui_plain(p->mem_seg[k]);
            lv_obj_set_size(p->mem_seg[k], 0, lv_pct(100));
            lv_obj_set_style_bg_color(p->mem_seg[k], lv_palette_main(pal[k]), 0);
            lv_obj_set_style_bg_opa(p->mem_seg[k], LV_OPA_COVER, 0);
        }
        p->mem_lbl = ui_label(p->mem_box, "", VG_FONT_MD_LV, UI_C(TEXT));
        lv_obj_set_width(p->mem_lbl, lv_pct(100));
        lv_label_set_long_mode(p->mem_lbl, LV_LABEL_LONG_WRAP);
        lv_obj_add_flag(p->mem_box, LV_OBJ_FLAG_HIDDEN);
    }
    rules_list(p);
    footer_build(p);
    if (mode == PG_REC) {
        ui_set_note(pane, _("The switch turns the recorder's own detection of that kind on for this camera: it looks "
                          "at the camera on its own engine and reports what it finds as the camera's events, "
                          "recorded, searched and shown like the camera's own. Off, it does not look for it. "
                          "Switching a kind on makes the camera looked at (Normal); the last one off stops it. The "
                          "engine is shared: when the cameras ask for more than it has, each gets its share."),
                    UI_C(TEXT2));
        if (p->kinds & UI_DET_FACE)
            ui_set_note(pane, _("Face: the top of each person found is looked at again for a face, so a camera with "
                              "Face on is looked at for people even with Person off (people are then not "
                              "reported). Each face event keeps the frame and the face's crop in the event "
                              "images (AI). Faces cost engine time only while there are people in view."),
                        UI_C(TEXT2));
        rec_tick(p->tick);
        p->models = ui_models_open(s, pane);
    } else if (mode == PG_SYS) {
        ui_set_note(pane, _("The recorder's own alarms. The switch arms an alarm's actions; off, it is only listed. "
                          "Video loss is a camera's (Camera events): the camera's report, or a stream with no "
                          "picture for 3 s. Disk health warning: SMART's early signs of a failing disk (Storage > "
                          "Disk Maintenance), one alarm per disk. Network storage lost: a share that recordings or "
                          "pictures go to, not mounted or not answering, one per share."),
                    UI_C(TEXT2));
    } else {
        ui_set_note(pane, _("The switch arms the event's actions: on, it does what Actions says in its Schedule's "
                          "hours; off, it is only shown on its tile and listed in Live alarms. What the camera itself "
                          "detects, and where, is set in its camera settings' Detection (Area); Listed plate is a plate of Actions' list, read by the "
                          "camera or the recorder."),
                    UI_C(TEXT2));
    }
    return p;
}

static void *cam_rules_open(ui_set_t *s, lv_obj_t *pane) { return rules_open(s, pane, PG_CAM); }
static void *sys_rules_open(ui_set_t *s, lv_obj_t *pane) { return rules_open(s, pane, PG_SYS); }
static void *rec_rules_open(ui_set_t *s, lv_obj_t *pane) { return rules_open(s, pane, PG_REC); }

static void rules_close(void *st)
{
    rules_t *p = st;
    if (!p) return;
    if (p->tick) lv_timer_delete(p->tick);
    if (p->models) ui_models_close(p->models);
    free(p->r);
    free(p->stored);
    free(p);
}

static int rules_dirty(void *st)
{
    rules_t *p = st;
    if (!p) return 0;
    editor_read(p);
    return p->n != p->n_stored || memcmp(p->r, p->stored, sizeof p->r[0] * (size_t)p->n) ||
           memcmp(p->rate, p->rate_stored, sizeof p->rate) ||
           memcmp(p->sens, p->sens_stored, sizeof p->sens) || memcmp(p->ign, p->ign_stored, sizeof p->ign) ||
           loit_changed(p);
}

static int loit_changed(const rules_t *p)
{
    return memcmp(p->loit_s, p->loit_s_st, sizeof p->loit_s) || memcmp(p->loit_who, p->loit_who_st, sizeof p->loit_who) ||
           memcmp(p->loit_area, p->loit_area_st, sizeof p->loit_area);
}

static int rules_save_cb(void *st)
{
    rules_t *p = st;
    if (!p) return 0;
    if (p->edit >= 0) editor_close(p);
    int rules_changed = p->n != p->n_stored || memcmp(p->r, p->stored, sizeof p->r[0] * (size_t)p->n);
    /* A rate that only followed the switches is vigild's to set with the
     * rules (recdet_sync): no cameras permission, no write of its own. */
    int rec_changed = 0;
    for (int ch = 0; ch < p->n_rate && ch < CAMS; ++ch) {
        int k = rec_kinds_of(p, ch) != 0;
        int follow = (!p->rate_stored[ch] && p->rate[ch] == 2 && k) || (!p->rate[ch] && !k);
        if (p->sens[ch] != p->sens_stored[ch] || p->ign[ch] != p->ign_stored[ch] ||
            (p->rate[ch] != p->rate_stored[ch] && !follow))
            rec_changed = 1;
    }
    if (loit_changed(p)) rec_changed = 1;
    if (rules_changed && !may_change()) return -1;
    if (rec_changed && !ui_allowed(UI_PERM_CAMERAS)) {
        ui_toast(UI_TOAST_WARN, _("Changing how the recorder looks at a camera needs the cameras permission"));
        return -1;
    }
    if (rules_changed && rules_save(p->r, p->n, p->gen) < 0) return -1;
    if (rec_changed) {
        cam_field_t f[3] = { { "rec_detect", k_rec_rates, p->rate, p->rate_stored, NULL },
                             { "rec_sensitivity", k_rec_sens, p->sens, p->sens_stored, NULL },
                             { "rec_ignore", NULL, p->ign, p->ign_stored, ign_text } };
        if (cam_fields_save(f, 3, p->n_rate) < 0) return -1;
        if (loit_changed(p)) {
            cam_field_t g[3] = { { "loiter_s", NULL, p->loit_s, p->loit_s_st, int_text },
                                 { "loiter_kinds", k_loit_who, p->loit_who, p->loit_who_st, NULL },
                                 { "loiter_area", NULL, p->loit_area, p->loit_area_st, area_text } };
            if (cam_fields_save(g, 3, p->n_rate) < 0) return -1;
        }
    }
    ui_toast(UI_TOAST_OK, "%s", TR(S_SAVED));
    rules_reload(p);
    rules_list(p);
    footer_build(p);
    return 0;
}

static void rules_cancel(void *st)
{
    rules_t *p = st;
    if (!p) return;
    if (p->edit >= 0) {
        p->edit_created = 0;
        p->edit = -1;
        editor_shut(p);
    }
    memcpy(p->r, p->stored, sizeof p->r[0] * (size_t)p->n_stored);
    p->n = p->n_stored;
    memcpy(p->ev, p->ev_stored, sizeof p->ev);
    memcpy(p->rate, p->rate_stored, sizeof p->rate);
    memset(p->rate_kept, 0, sizeof p->rate_kept);
    memcpy(p->sens, p->sens_stored, sizeof p->sens);
    memcpy(p->ign, p->ign_stored, sizeof p->ign);
    memcpy(p->loit_s, p->loit_s_st, sizeof p->loit_s);
    memcpy(p->loit_who, p->loit_who_st, sizeof p->loit_who);
    memcpy(p->loit_area, p->loit_area_st, sizeof p->loit_area);
    rules_list(p);
    footer_build(p);
}

/* ---- Actions --------------------------------------------------------------------------------- */

typedef struct {
    ui_form_t  *form, *snap;            /* alarm_actions; snapshot (NULL: none in this build) */
    lv_obj_t   *buzz_state;
    lv_timer_t *beep;
} acts_t;

static void beep_off(lv_timer_t *t)
{
    acts_t *a = lv_timer_get_user_data(t);
    AL()->buzzer_test(0);
    a->beep = NULL;
    lv_label_set_text(a->buzz_state, "");
}

static void buzz_cb(lv_event_t *e)
{
    acts_t *a = lv_event_get_user_data(e);
    if (ui_form_embed_dirty(a->form)) {
        ui_toast(UI_TOAST_WARN, _("Save the settings first: the test uses the saved ones"));
        return;
    }
    if (a->beep) return;
    if (AL()->buzzer_test(1) < 0) {
        lv_label_set_text(a->buzz_state, _("No buzzer: set the GPIO it is on"));
        lv_obj_set_style_text_color(a->buzz_state, UI_C(WARN), 0);
        return;
    }
    lv_label_set_text(a->buzz_state, _("Sounding for a second"));
    lv_obj_set_style_text_color(a->buzz_state, UI_C(OK), 0);
    a->beep = lv_timer_create(beep_off, 1000, a);
    lv_timer_set_repeat_count(a->beep, 1);
}

static void *acts_open(ui_set_t *s, lv_obj_t *pane)
{
    if (section("alarm_actions") < 0 || !AL()) {
        ui_set_hide_actions(s);
        ui_set_note(pane, _("This vigild has no alarm rules."), UI_C(TEXT2));
        return NULL;
    }
    acts_t *a = calloc(1, sizeof *a);
    if (!a) return NULL;
    lv_obj_t *row = ui_set_hbox(pane);
    lv_obj_t *b = ui_btn(row, LV_SYMBOL_AUDIO, _("Test the buzzer"));
    a->buzz_state = ui_label(row, "", VG_FONT_SM_LV, UI_C(TEXT2));
    a->form = ui_set_form(s, pane, "alarm_actions");
    lv_obj_add_event_cb(b, buzz_cb, LV_EVENT_CLICKED, a);
    lv_group_add_obj(ui_set_group(s), b);
    /* The snapshots' settings: a rule's Snapshot, the Snapshot weeks
     * (Storage > Schedule) and the live view's (S, F12) take them. */
    if (AL()->snapshots && section("snapshot") >= 0) {
        ui_label(pane, _("Snapshots"), VG_FONT_LG_LV, UI_C(TEXT));
        a->snap = ui_set_form(s, pane, "snapshot");
    } else {
        ui_set_note(pane, _("Snapshots on an alarm come with vigild's snapshots; this one has none."), UI_C(TEXT2));
    }
    ui_set_note(pane, _("Mails go through Network > SMTP and posts to Network > Alarm center; each rule says "
                      "whether it sends them."), UI_C(TEXT2));
    {
        /* the shares FTP upload to can name */
        char t[200] = "";
        int ns = section("nas"), fn = ns >= 0 ? field_of(ns, "name") : -1, ft = ns >= 0 ? field_of(ns, "type") : -1;
        int n = fn >= 0 && ft >= 0 ? ui_model()->item_count(ns) : 0;
        for (int k = 0; k < n; ++k) {
            char nm[24], ty[8];
            ui_model()->get_value(ns, k, ft, ty, sizeof ty);
            if (strcmp(ty, "ftp")) continue;
            ui_model()->get_value(ns, k, fn, nm, sizeof nm);
            size_t l = strlen(t);
            snprintf(t + l, sizeof t - l, "%s%s", l ? ", " : "", nm);
        }
        char note[260];
        if (t[0]) snprintf(note, sizeof note, _("FTP upload to: one of the FTP shares of Storage > Network shares: %s."), t);
        else snprintf(note, sizeof note, _("FTP upload to: no FTP share in Storage > Network shares yet."));
        ui_set_note(pane, note, UI_C(TEXT2));
    }
    return a;
}

static int acts_dirty(void *st)
{
    acts_t *a = st;
    return a && (ui_form_embed_dirty(a->form) || (a->snap && ui_form_embed_dirty(a->snap)));
}

/* One write per section changed. */
static int acts_save(void *st)
{
    acts_t *a = st;
    if (!a) return 0;
    if (!may_change()) return -1;
    if (ui_form_embed_dirty(a->form) && ui_form_embed_save(a->form) != 0) return -1;
    if (a->snap && ui_form_embed_dirty(a->snap)) {
        if (!ui_allowed(UI_PERM_STORAGE)) {
            ui_toast(UI_TOAST_WARN, _("Changing the snapshots needs the storage permission"));
            return -1;
        }
        if (ui_form_embed_save(a->snap) != 0) return -1;
    }
    return 0;
}

static void acts_cancel(void *st)
{
    acts_t *a = st;
    if (!a) return;
    ui_form_embed_reset(a->form);
    if (a->snap) ui_form_embed_reset(a->snap);
}

static void acts_close(void *st)
{
    acts_t *a = st;
    if (!a) return;
    if (a->beep) {
        lv_timer_delete(a->beep);
        AL()->buzzer_test(0);
    }
    ui_form_embed_free(a->form);
    if (a->snap) ui_form_embed_free(a->snap);
    free(a);
}

/* ---- the screen -------------------------------------------------------------------------------- */

static ui_set_item_t g_items[5];

void ui_alarm_open(int first)
{
    const ui_set_item_t items[] = {
        { N_("Live alarms"), &ui_icon_nav_alarm, live_open, NULL, NULL, NULL, live_close },
        { N_("Camera events"), &ui_icon_nav_cam_events, cam_rules_open, rules_dirty, rules_save_cb, rules_cancel,
          rules_close },
        { N_("Recorder events"), &ui_icon_nav_cam_events, rec_rules_open, rules_dirty, rules_save_cb, rules_cancel,
          rules_close },
        { N_("System alarms"), &ui_icon_nav_sys_alarms, sys_rules_open, rules_dirty, rules_save_cb, rules_cancel,
          rules_close },
        { N_("Actions"), &ui_icon_nav_actions, acts_open, acts_dirty, acts_save, acts_cancel, acts_close },
    };
    memcpy(g_items, items, sizeof items);
    ui_settings_open(_("Events"), g_items, 5, first);
}
