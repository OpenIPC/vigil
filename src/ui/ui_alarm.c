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
    char record_cameras[128];          /* config_alarm_rule_t's: every channel listed */
    int  snapshot, mail, center, telegram;
    char hook[24];                      /* a webhook's name, "all", "" none */
    int  ptz_camera;
    char ptz_preset[32];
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
typedef enum { F_STR, F_INT } fkind_t;
typedef struct {
    const char *key;
    fkind_t     kind;
    size_t      off, size;
} rfield_t;

#define RS(K, M) { K, F_STR, offsetof(rule_t, M), sizeof(((rule_t *)0)->M) }
#define RI(K, M) { K, F_INT, offsetof(rule_t, M), 0 }
static const rfield_t k_rfields[] = {
    RS("source", source), RI("camera", camera), RI("enabled", enabled),
    RS("mon", day[0]), RS("tue", day[1]), RS("wed", day[2]), RS("thu", day[3]), RS("fri", day[4]),
    RS("sat", day[5]), RS("sun", day[6]),
    RI("latch", latch), RI("cooldown", cooldown), RI("popup", popup), RI("toast", toast), RI("buzzer", buzzer),
    RI("record", record), RS("record_cameras", record_cameras), RI("snapshot", snapshot), RI("mail", mail),
    RI("telegram", telegram), RS("hook", hook), RI("center", center), RI("ptz_camera", ptz_camera), RS("ptz_preset", ptz_preset),
};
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
        if (!rf) continue;
        if (rf->kind == F_INT) *(int *)((char *)r + rf->off) = atoi(s->fields[f].def);
        else snprintf((char *)r + rf->off, rf->size, "%s", s->fields[f].def);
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
            if (rf->kind == F_INT) *(int *)((char *)&out[k] + rf->off) = atoi(v);
            else snprintf((char *)&out[k] + rf->off, rf->size, "%s", v);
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
        ui_toast(UI_TOAST_WARN, "%s", errs->n ? errs->e[0].msg : "Saved, but may not survive a power cut");
        return 0;
    case UI_SAVE_STALE:
        ui_toast(UI_TOAST_WARN, "Not saved: the settings were changed elsewhere meanwhile. Showing them now.");
        return -1;
    default:
        ui_toast(UI_TOAST_BAD, "Not saved: %s", errs->n ? errs->e[0].msg : "error");
        return -1;
    }
}

static int rules_save(const rule_t *r, int n, unsigned gen)
{
    int sec = section("alarm_rules");
    if (sec < 0) return -1;
    const ui_section_t *s = &ui_model()->sections[sec];
    int nf = s->n_fields;
    char(*v)[VAL_MAX] = calloc((size_t)(n ? n : 1) * (size_t)nf, VAL_MAX);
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
            if (!rf) snprintf(o, VAL_MAX, "%s", s->fields[f].def);
            else if (rf->kind == F_INT) snprintf(o, VAL_MAX, "%d", *(const int *)((const char *)&r[k] + rf->off));
            else snprintf(o, VAL_MAX, "%s", (const char *)&r[k] + rf->off);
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

static int ev_modes_save(const int *mode, int n)
{
    cam_field_t f = { "events", k_ev_modes, mode, NULL };
    return cam_fields_save(&f, 1, n);
}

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
    if (ch < 0) snprintf(out, cap, "Recorder");
    else ui_chan_ref(ch, out, cap);
}

static void hm_text(long long t, char *out, size_t cap)
{
    time_t tt = (time_t)t;
    struct tm tm;
    localtime_r(&tt, &tm);
    strftime(out, cap, "%H:%M:%S", &tm);
}

/* "Full screen, Mail, PTZ CAM1 -> 3" */
static void actions_text(const rule_t *r, int with_popup, char *out, size_t cap)
{
    out[0] = 0;
#define ADD(...) do { size_t l_ = strlen(out); snprintf(out + l_, cap - l_, "%s", l_ ? ", " : ""); \
                      l_ = strlen(out); snprintf(out + l_, cap - l_, __VA_ARGS__); } while (0)
    if (r->popup && with_popup) ADD("Full screen");
    if (r->toast) ADD("Message");
    if (r->buzzer) ADD("Buzzer");
    if (r->record || r->record_cameras[0])
        ADD("Record%s%s%s", r->record_cameras[0] ? " (+" : "", r->record_cameras, r->record_cameras[0] ? ")" : "");
    if (r->snapshot) ADD("Snapshot");
    if (r->mail) ADD("Mail");
    if (r->telegram) ADD("Telegram");
    if (r->hook[0]) ADD("Webhook %s", strcmp(r->hook, "all") ? r->hook : "(all)");
    if (r->center) ADD("Alarm center");
    if (r->ptz_camera > 0 && r->ptz_preset[0]) ADD("PTZ CAM%d " LV_SYMBOL_RIGHT " %s", r->ptz_camera, r->ptz_preset);
    if (!out[0]) ADD("listed only");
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
    if (!id) ui_toast(UI_TOAST_OK, n ? "%d alarm%s acknowledged" : "Nothing to acknowledge", n, n == 1 ? "" : "s");
    ui_bell_sync();
    live_build(v);
}

static void state_text(const ui_alarm_t *a, char *out, size_t cap, lv_color_t *c)
{
    if (!a->armed) {
        snprintf(out, cap, a->active ? "on, not armed" : "over");
        *c = UI_C(TEXT2);
    } else if (a->active) {
        snprintf(out, cap, a->acked ? "on, acknowledged" : a->cooled ? "on (cooldown)" : "on");
        *c = a->acked ? UI_C(WARN) : UI_C(BAD);
    } else {
        snprintf(out, cap, "over, waiting");
        *c = UI_C(WARN);
    }
}

static void acts_names(unsigned acts, char *out, size_t cap)
{
    static const char *const n[UI_ALARM_N_ACTS] = { "full screen", "message", "buzzer", "record", "snapshot",
                                                    "mail", "alarm center", "PTZ", "Telegram",
                                                    "webhook" };
    out[0] = 0;
    for (int b = 0; b < UI_ALARM_N_ACTS; ++b)
        if (acts & (1u << b)) {
            size_t l = strlen(out);
            snprintf(out + l, cap - l, "%s%s", l ? ", " : "", n[b]);
        }
    if (!out[0]) snprintf(out, cap, "-");
}

static void live_build(live_t *v)
{
    v->gen = AL()->gen();
    v->n = AL()->list(v->list, UI_ALARMS_MAX);
    int unacked = 0;
    for (int i = 0; i < v->n; ++i) unacked += v->list[i].armed && !v->list[i].acked;
    char sum[96];
    if (!v->n) snprintf(sum, sizeof sum, "No alarm now.");
    else snprintf(sum, sizeof sum, "%d listed, %d to acknowledge%s", v->n, unacked,
                  AL()->buzzing && AL()->buzzing() ? "; the buzzer sounds" : "");
    lv_label_set_text(v->summary, sum);
    lv_obj_set_style_text_color(v->summary, unacked ? UI_C(BAD) : UI_C(TEXT2), 0);

    lv_obj_clean(v->now);
    lv_obj_t *h = trow(v->now, 1);
    cell(h, "Since", 90, UI_C(TEXT2));
    cell(h, "Camera", 140, UI_C(TEXT2));
    cell(h, "Alarm", 230, UI_C(TEXT2));
    cell(h, "State", 170, UI_C(TEXT2));
    cell(h, "Done", 130, UI_C(TEXT2));
    if (!v->n) ui_set_empty(v->now, "Nothing is going off.");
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
        cell(r, t, 90, UI_C(TEXT));
        cell(r, who, 140, UI_C(TEXT));
        cell(r, al, 230, UI_C(TEXT));
        cell(r, st, 170, c);
        cell(r, acts, 130, UI_C(TEXT2));
        if (!a->acked) {
            lv_obj_t *b = ui_set_button(v->s, r, LV_SYMBOL_OK, "OK");
            lv_obj_set_user_data(b, (void *)(uintptr_t)a->id);
            lv_obj_add_event_cb(b, ack_cb, LV_EVENT_CLICKED, v);
        }
    }

    lv_obj_clean(v->recent);
    static ui_alarm_rec_t hist[HIST_SHOWN];
    int k = AL()->history(hist, HIST_SHOWN);
    h = trow(v->recent, 1);
    cell(h, "Time", 90, UI_C(TEXT2));
    cell(h, "Camera", 140, UI_C(TEXT2));
    cell(h, "Alarm", 230, UI_C(TEXT2));
    cell(h, "", 340, UI_C(TEXT2));
    if (!k) ui_set_empty(v->recent, "No alarm since vigild started.");
    for (int i = 0; i < k; ++i) {
        const ui_alarm_rec_t *x = &hist[i];
        lv_obj_t *r = trow(v->recent, 0);
        char t[32], who[48], what[160];
        hm_text(x->time, t, sizeof t);
        who_text(x->ch, who, sizeof who);
        cell(r, t, 90, UI_C(TEXT2));
        cell(r, who, 140, UI_C(TEXT));
        cell(r, src_label(x->src), 230, UI_C(TEXT));
        if (x->what == UI_ALARM_ACK) {
            snprintf(what, sizeof what, "acknowledged%s%s", x->detail[0] ? " by " : "", x->detail);
        } else if (x->what == UI_ALARM_STOP) {
            snprintf(what, sizeof what, "ended");
        } else {
            char acts[96];
            acts_names(x->actions, acts, sizeof acts);
            snprintf(what, sizeof what, "%s%s%s", !x->armed ? "began, not armed" : x->cooled ? "began (cooldown)" : "began: ",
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
    if (tm.tm_year == tn.tm_year && tm.tm_yday == tn.tm_yday) strftime(out, cap, "%H:%M:%S", &tm);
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
    else lv_label_set_text_fmt(v->notes_sum, "%d, %d new", n, unread);
    lv_obj_clean(v->notes);
    lv_obj_t *h = trow(v->notes, 1);
    cell(h, "", 16, UI_C(TEXT2));
    cell(h, "Time", 150, UI_C(TEXT2));
    cell(h, "Camera", 124, UI_C(TEXT2));
    cell(h, "What", 470, UI_C(TEXT2));
    if (!n) ui_set_note(v->notes, "Nothing new. A camera off the screen going offline, recording trouble, an "
                                  "alarm's message, a plate read come here.", UI_C(TEXT2));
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
        cell(r, t, 150, UI_C(TEXT2));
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
        ui_set_note(pane, "This vigild has no alarm rules.", UI_C(TEXT2));
        return NULL;
    }
    live_t *v = calloc(1, sizeof *v);
    if (!v) return NULL;
    v->s = s;
    lv_obj_t *top = ui_set_hbox(pane);
    v->ack_all = ui_set_button(s, top, LV_SYMBOL_OK, "Acknowledge all");
    ui_btn_accent(v->ack_all);
    lv_obj_set_user_data(v->ack_all, (void *)(uintptr_t)0);
    lv_obj_add_event_cb(v->ack_all, ack_cb, LV_EVENT_CLICKED, v);
    v->summary = ui_label(top, "", VG_FONT_MD_LV, UI_C(TEXT2));
    lv_obj_t *sec = ui_set_section(pane, "Now");
    v->now = column(sec);
    lv_obj_set_style_pad_row(v->now, 0, 0);
    sec = ui_set_section(pane, "Notifications");
    lv_obj_t *bar = ui_set_hbox(sec);
    lv_obj_t *b = ui_set_button(s, bar, LV_SYMBOL_EYE_OPEN, "Mark all read");
    lv_obj_add_event_cb(b, notes_read_cb, LV_EVENT_CLICKED, v);
    b = ui_set_button(s, bar, LV_SYMBOL_TRASH, "Clear");
    lv_obj_add_event_cb(b, notes_clear_cb, LV_EVENT_CLICKED, v);
    v->notes_sum = ui_label(bar, "", VG_FONT_MD_LV, UI_C(TEXT2));
    v->notes = column(sec);
    lv_obj_set_style_pad_row(v->notes, 0, 0);
    sec = ui_set_section(pane, "Recent");
    v->recent = column(sec);
    lv_obj_set_style_pad_row(v->recent, 0, 0);
    ui_set_note(pane, "Acknowledging stops the buzzer and clears alarms that are over (F9 does it from any "
                      "screen). What each alarm does is set on the next pages.", UI_C(TEXT2));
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

/* ---- the rules' pages: Camera events and System alarms ------------------------------------ */

typedef struct {
    ui_set_t  *s;
    int        system;                  /* the recorder's own alarms, else the camera events */
    int        rec;                     /* Recorder events: the camera events the recorder finds itself */
    unsigned   gen;
    rule_t     r[RULES_MAX], stored[RULES_MAX];
    int        n, n_stored;
    int        ev[CAMS], ev_stored[CAMS], n_ev;
    int        cams[CAMS], n_cams;      /* channels with a camera (0-based) */
    int        cam;                     /* 0: every camera, else channel cam - 1 */
    lv_obj_t  *list, *editor, *cam_dd, *ev_dd, *ev_row, *note;
    /* Recorder events: per camera how often it looks and how sure it must
     * be (cameras[].rec_detect, rec_sensitivity), the cameras' table, the
     * engine's bar */
    int        rate[CAMS], rate_stored[CAMS], sens[CAMS], sens_stored[CAMS], n_rate;
    int        rate_kept[CAMS];     /* a camera's rate while its last kind is off (not saved yet); 0 none */
    unsigned   kinds;
    lv_obj_t  *cams_list, *now_lbl[CAMS], *bar_fill, *bar_mark, *bar_lbl;
    /* per camera the classes its kinds leave out (cameras[].rec_ignore), a
     * bit per class of the model's table (AL()->class_names) */
    int        ign[CAMS], ign_stored[CAMS];
    lv_timer_t *tick;
    void      *models;                  /* the Plate models section (ui_set_models.c) */
    /* the editor */
    int        edit;                    /* rule index, -1 closed */
    int        edit_created;            /* made from another rule on opening: dropped if left the same */
    rule_t     edit_from;
    lv_obj_t  *sw_en, *sw_latch, *num_cool, *sw_popup, *sw_toast, *sw_buzz, *sw_rec, *ta_rec, *sw_snap,
              *sw_mail, *sw_tg, *sw_center, *dd_ptz, *ta_preset, *brush_btn[2], *dd_hook;
    char       hook_names[8][24];       /* the drop-down's after None and All */
    int        n_hook_names;
    ui_week_t *week;
} rules_t;

static const char *const k_cam_sources[] = { "motion", "human", "face", "vehicle", "line_crossing", "intrusion",
                                             "video_loss", "tamper", "alarm_input", "other", "animal" };
/* What the recorder finds itself (faces and plates only where the platform
 * has them). The first REC_SWITCHES are what a camera is looked for, each
 * a switch in the Cameras table; the first REC_CLASSED are made of the
 * network's classes. */
static const char *const k_rec_sources[] = { "rec_human", "rec_vehicle", "rec_animal", "rec_face", "rec_plate" };
#define REC_CLASSED 3                  /* person, vehicle, animal */
#define REC_FACE    3                  /* k_rec_sources' face */
#define REC_PLATE   4
static const char *const k_rec_rates[] = { "off", "low", "normal", "high", "motion" };
static const char *const k_rec_sens[] = { "low", "normal", "high" };
/* The storage's alarms together (the disks', RAID's, the shares'), then the rest. */
static const char *const k_sys_sources[] = { "camera_offline", "disk_full", "disk_error", "disk_warning", "no_disk",
                                             "raid_degraded", "nas_lost", "rec_failed", "net_down", "ip_conflict",
                                             "login_lockout" };

/* The switches a camera has in the Cameras table, by k_rec_sources' index:
 * person, vehicle, animal, and face and plates where the platform looks for
 * them. */
#define REC_ALL 5
static int rec_has(const rules_t *p, int t)
{
    return t < REC_CLASSED || (t == REC_FACE && (p->kinds & UI_DET_FACE)) || (t == REC_PLATE && (p->kinds & UI_DET_PLATE));
}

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

static void rules_list(rules_t *p);
static void editor_open(rules_t *p, const char *src);
static void cams_list(rules_t *p);

static int may_change(void)
{
    if (ui_allowed(UI_PERM_SYSTEM)) return 1;
    ui_toast(UI_TOAST_WARN, "Changing what alarms do needs the system permission");
    return 0;
}

/* A rule for (src, camera) of its own, made from the one in force (or
 * the defaults); its index, -1 when the list is full. */
static int rule_make(rules_t *p, const char *src, int camera)
{
    int own, i = rule_in_force(p, src, camera, &own);
    if (i >= 0 && own) return i;
    if (p->n == RULES_MAX) {
        ui_toast(UI_TOAST_WARN, "At most %d alarm rules", RULES_MAX);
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
    int i = rule_make(p, src, p->cam);
    if (i >= 0) p->r[i].enabled = on;
    rules_list(p);
}

/* Kind `t`'s classes reported, after its name, when some are left out:
 * "Vehicle: car, truck" for the camera picked, or for every camera when
 * they all leave out the same. */
static void classes_label(const rules_t *p, int t, char *lbl, size_t cap)
{
    int all = classes_of(UI_DET_PERSON << t), m = -1;
    for (int c = 0; c < p->n_cams; ++c) {
        int ch = p->cams[c];
        if (ch >= CAMS || (p->cam && ch != p->cam - 1)) continue;
        int mc = p->ign[ch] & all;
        if (m >= 0 && mc != m) {
            snprintf(lbl + strlen(lbl), cap - strlen(lbl), ": classes per camera");
            return;
        }
        m = mc;
    }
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

static void edit_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    editor_open(p, lv_obj_get_user_data(lv_event_get_target(e)));
}

static void rules_list(rules_t *p)
{
    lv_obj_clean(p->list);
    lv_obj_t *h = trow(p->list, 1);
    cell(h, "Alarm", 230, UI_C(TEXT2));
    cell(h, p->rec ? "Detect" : "Armed", 70, UI_C(TEXT2));
    cell(h, "Rule", 140, UI_C(TEXT2));
    cell(h, "What it does", 300, UI_C(TEXT2));
    const char *rec_srcs[REC_PLATE + 1];
    int n_rec = 0;
    for (int k = 0; k <= REC_PLATE; ++k)
        if (k < REC_CLASSED || (k == REC_FACE && (p->kinds & UI_DET_FACE)) || (k == REC_PLATE && (p->kinds & UI_DET_PLATE)))
            rec_srcs[n_rec++] = k_rec_sources[k];
    const char *const *srcs = p->system ? k_sys_sources : p->rec ? rec_srcs : k_cam_sources;
    int n = p->system ? (int)(sizeof k_sys_sources / sizeof *k_sys_sources)
            : p->rec  ? n_rec
                      : (int)(sizeof k_cam_sources / sizeof *k_cam_sources);
    for (int k = 0; k < n; ++k) {
        int own, i = rule_in_force(p, srcs[k], p->cam, &own);
        const rule_t *r = i >= 0 ? &p->r[i] : NULL;
        lv_obj_t *row = trow(p->list, 0);
        char lbl[128];
        snprintf(lbl, sizeof lbl, "%s", src_label(src_index(srcs[k])));
        char *paren = p->rec ? strstr(lbl, " (recorder)") : NULL;   /* this page is the recorder's */
        if (paren) *paren = 0;
        if (p->rec && k < REC_CLASSED) classes_label(p, k, lbl, sizeof lbl);
        cell(row, lbl, 230, UI_C(TEXT));
        lv_obj_t *box = lv_obj_create(row);
        ui_plain(box);
        lv_obj_set_size(box, col_w(70), LV_SIZE_CONTENT);
        lv_obj_t *sw = ui_set_switch(p->s, box, r && r->enabled);
        lv_obj_set_user_data(sw, (void *)srcs[k]);
        lv_obj_add_event_cb(sw, armed_cb, LV_EVENT_VALUE_CHANGED, p);
        const char *which = !r ? "none" : p->cam ? (own ? "this camera's" : "every camera's")
                                         : p->system ? "set" : "every camera";
        cell(row, which, 140, r ? UI_C(TEXT) : UI_C(TEXT2));
        char acts[160] = "";
        if (r) {
            actions_text(r, !p->system, acts, sizeof acts);
            if (!week_all(r, 'A')) {
                size_t l = strlen(acts);
                snprintf(acts + l, sizeof acts - l, "; %s", week_all(r, '-') ? "never armed" : "armed part of the week");
            }
        } else {
            snprintf(acts, sizeof acts, "shown and listed, nothing else");
        }
        cell(row, acts, 300, r && r->enabled ? UI_C(TEXT) : UI_C(TEXT2));
        lv_obj_t *ed = ui_set_button(p->s, row, LV_SYMBOL_EDIT, TR(S_EDIT));
        lv_obj_set_user_data(ed, (void *)srcs[k]);
        lv_obj_add_event_cb(ed, edit_cb, LV_EVENT_CLICKED, p);
    }
    if (p->rec) cams_list(p);
}

/* ---- Recorder events: the cameras ---- */

/* What camera `ch` is looked for, bit k for k_rec_sources[k]: the rules in
 * force switched on (recdet_kinds' on the page's own rules). Face and Plate
 * count even where their switch is not shown (the model not there now, say
 * a share down): a face- or plate-only camera keeps its rate, and vigild
 * its rule. */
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

static void cam_kind_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    lv_obj_t *sw = lv_event_get_target(e);
    int v = (int)(intptr_t)lv_obj_get_user_data(sw), on = lv_obj_has_state(sw, LV_STATE_CHECKED);
    if (!may_change()) {
        rules_list(p);
        return;
    }
    int i = rule_make(p, k_rec_sources[v >> 8], (v & 0xff) + 1);
    if (i >= 0) p->r[i].enabled = on;
    rules_list(p);
}

static void cam_rate_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    lv_obj_t *dd = lv_event_get_target(e);
    int ch = (int)(intptr_t)lv_obj_get_user_data(dd);
    if (ch >= 0 && ch < p->n_rate) p->rate[ch] = (int)lv_dropdown_get_selected(dd) + 1;
}

static void cam_sens_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    lv_obj_t *dd = lv_event_get_target(e);
    int ch = (int)(intptr_t)lv_obj_get_user_data(dd);
    if (ch >= 0 && ch < p->n_rate) p->sens[ch] = (int)lv_dropdown_get_selected(dd);
}

static lv_obj_t *cell_box(lv_obj_t *row, int w)
{
    lv_obj_t *box = lv_obj_create(row);
    ui_plain(box);
    lv_obj_set_size(box, col_w(w), LV_SIZE_CONTENT);
    return box;
}

/* Every camera: its switches (what it is looked for), how often, how sure,
 * what it gets now (rec_tick). */
static void cams_list(rules_t *p)
{
    if (!p->cams_list) return;
    rate_follow(p);
    lv_obj_clean(p->cams_list);
    memset(p->now_lbl, 0, sizeof p->now_lbl);
    lv_obj_t *h = trow(p->cams_list, 1);
    cell(h, "Camera", 170, UI_C(TEXT2));
    for (int t = 0; t < REC_ALL; ++t) {
        if (!rec_has(p, t)) continue;
        char lbl[48];
        snprintf(lbl, sizeof lbl, "%s", src_label(src_index(k_rec_sources[t])));
        char *paren = strstr(lbl, " (recorder)");
        if (paren) *paren = 0;
        cell(h, lbl, 80, UI_C(TEXT2));
    }
    cell(h, "Looks", 150, UI_C(TEXT2));
    cell(h, "Sensitivity", 110, UI_C(TEXT2));
    cell(h, "Now", 180, UI_C(TEXT2));
    for (int c = 0; c < p->n_cams; ++c) {
        int ch = p->cams[c];
        if (ch >= p->n_rate || ch >= CAMS) continue;
        lv_obj_t *row = trow(p->cams_list, 0);
        char who[48];
        ui_chan_ref(ch, who, sizeof who);
        cell(row, who, 170, p->cam == ch + 1 ? UI_C(ACCENT) : UI_C(TEXT));
        unsigned k = rec_kinds_of(p, ch);
        for (int t = 0; t < REC_ALL; ++t) {
            if (!rec_has(p, t)) continue;
            lv_obj_t *sw = ui_set_switch(p->s, cell_box(row, 80), k >> t & 1);
            lv_obj_set_user_data(sw, (void *)(intptr_t)(t << 8 | ch));
            lv_obj_add_event_cb(sw, cam_kind_cb, LV_EVENT_VALUE_CHANGED, p);
        }
        if (!k) {
            cell(row, "Off", 150, UI_C(TEXT2));
        } else {
            lv_obj_t *dd = ui_set_dropdown(p->s, cell_box(row, 150), "Low (1/s)\nNormal (4/s)\nHigh (8/s)\nWith motion",
                                           p->rate[ch] ? p->rate[ch] - 1 : 1, 140);
            lv_obj_set_user_data(dd, (void *)(intptr_t)ch);
            lv_obj_add_event_cb(dd, cam_rate_cb, LV_EVENT_VALUE_CHANGED, p);
        }
        lv_obj_t *dd = ui_set_dropdown(p->s, cell_box(row, 110), "Low\nNormal\nHigh", p->sens[ch], 100);
        lv_obj_set_user_data(dd, (void *)(intptr_t)ch);
        lv_obj_add_event_cb(dd, cam_sens_cb, LV_EVENT_VALUE_CHANGED, p);
        p->now_lbl[ch] = cell(row, "", 180, UI_C(TEXT2));
    }
    if (p->tick) lv_timer_ready(p->tick);
}

/* ---- the editor ---- */

static lv_color_t arm_color(char c) { return c == 'A' ? UI_C(BAD) : UI_C(PANEL2); }

static int sw_on(lv_obj_t *sw) { return sw && lv_obj_has_state(sw, LV_STATE_CHECKED); }

/* What the editor's widgets say, into the rule. */
static void editor_read(rules_t *p)
{
    if (p->edit < 0) return;
    rule_t *r = &p->r[p->edit];
    r->enabled = sw_on(p->sw_en);
    r->latch = sw_on(p->sw_latch);
    r->cooldown = ui_set_number_get(p->num_cool);
    if (p->sw_popup) r->popup = sw_on(p->sw_popup);
    r->toast = sw_on(p->sw_toast);
    r->buzzer = sw_on(p->sw_buzz);
    if (p->sw_rec) r->record = sw_on(p->sw_rec);
    snprintf(r->record_cameras, sizeof r->record_cameras, "%s", lv_textarea_get_text(p->ta_rec));
    if (p->sw_snap) r->snapshot = sw_on(p->sw_snap);
    r->mail = sw_on(p->sw_mail);
    r->telegram = sw_on(p->sw_tg);
    r->center = sw_on(p->sw_center);
    if (p->dd_hook) {
        int h = (int)lv_dropdown_get_selected(p->dd_hook);
        snprintf(r->hook, sizeof r->hook, "%s", h == 0 ? "" : h == 1 ? "all"
                                                : h - 2 < p->n_hook_names ? p->hook_names[h - 2] : r->hook);
    }
    int sel = ui_chan_pick_get(p->dd_ptz);
    r->ptz_camera = sel > 0 && sel <= p->n_cams ? p->cams[sel - 1] + 1 : 0;
    snprintf(r->ptz_preset, sizeof r->ptz_preset, "%s", lv_textarea_get_text(p->ta_preset));
}

static void editor_close(rules_t *p)
{
    editor_read(p);
    if (p->edit >= 0 && p->edit_created) {
        /* Opened, left as it was: no rule of its own after all. */
        rule_t a = p->r[p->edit], b = p->edit_from;
        a.camera = b.camera = 0;
        if (!memcmp(&a, &b, sizeof a)) rule_drop(p, p->edit);
    }
    p->edit = -1;
    p->week = NULL;
    p->sw_popup = p->sw_rec = p->sw_snap = p->dd_hook = NULL;
    lv_obj_clean(p->editor);
    lv_obj_add_flag(p->editor, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(lv_obj_get_parent(p->list), LV_OBJ_FLAG_HIDDEN);
    if (p->cams_list) lv_obj_remove_flag(lv_obj_get_parent(p->cams_list), LV_OBJ_FLAG_HIDDEN);
    if (p->ev_row) lv_obj_remove_flag(p->ev_row, LV_OBJ_FLAG_HIDDEN);
    rules_list(p);
    lv_obj_scroll_to_y(lv_obj_get_parent(p->editor), 0, LV_ANIM_OFF);
}

static void done_cb(lv_event_t *e) { editor_close(lv_event_get_user_data(e)); }

static void inherit_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    int i = p->edit;
    p->edit = -1;
    rule_drop(p, i);
    p->edit_created = 0;
    editor_close(p);
}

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

enum { WK_ALWAYS, WK_NEVER, WK_COPY_DAY };

static void week_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    int act = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    rule_t *r = &p->r[p->edit];
    for (int d = 0; d < 7; ++d) {
        if (act == WK_COPY_DAY) {
            if (d != p->week->cy) memcpy(r->day[d], r->day[p->week->cy], SLOTS + 1);
        } else {
            memset(r->day[d], act == WK_ALWAYS ? 'A' : '-', SLOTS);
            r->day[d][SLOTS] = 0;
        }
    }
    if (act == WK_COPY_DAY) ui_toast(UI_TOAST_OK, "%s copied to every day", ui_week_day_names[p->week->cy]);
    lv_obj_invalidate(p->week->obj);
}

/* A class ticked: reported by the camera picked, or by every camera. */
static int class_on(const rules_t *p, int ci)
{
    for (int c = 0; c < p->n_cams; ++c) {
        int ch = p->cams[c];
        if (ch < CAMS && (!p->cam || ch == p->cam - 1) && p->ign[ch] >> ci & 1) return 0;
    }
    return 1;
}

static void class_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    lv_obj_t *cb = lv_event_get_target(e);
    int ci = (int)(intptr_t)lv_obj_get_user_data(cb), on = lv_obj_has_state(cb, LV_STATE_CHECKED);
    int all = classes_of(AL()->class_kinds[ci]);
    if (!on)
        for (int c = 0; c < p->n_cams; ++c) {
            int ch = p->cams[c];
            if (ch < CAMS && (!p->cam || ch == p->cam - 1) && ((p->ign[ch] | 1 << ci) & all) == all) {
                ui_toast(UI_TOAST_WARN, "One class at least: to report none, switch the kind off");
                lv_obj_add_state(cb, LV_STATE_CHECKED);
                return;
            }
        }
    for (int c = 0; c < p->n_cams; ++c) {
        int ch = p->cams[c];
        if (ch >= CAMS || (p->cam && ch != p->cam - 1)) continue;
        if (on) p->ign[ch] &= ~(1 << ci);
        else p->ign[ch] |= 1 << ci;
    }
}

/* Recorder events: the classes a kind is made of (a vehicle: bicycle, car,
 * ...), each ticked when reported; a kind of one class has none to tick. */
static void classes_section(rules_t *p, const char *src)
{
    int t = -1;
    for (int k = 0; k < REC_CLASSED; ++k)
        if (!strcmp(src, k_rec_sources[k])) t = k;
    if (t < 0 || !AL()->n_classes) return;
    int all = classes_of(UI_DET_PERSON << t);
    if (!all || !(all & (all - 1))) return;
    lv_obj_t *sec = ui_set_section(p->editor, "Classes");
    lv_obj_t *box = ui_set_hbox(ui_set_row(sec, "Reported",
                                           p->cam ? "What this camera reports; a class not ticked it leaves out "
                                                    "(its finds are no event)."
                                                  : "What every camera reports; a class not ticked they leave out. "
                                                    "Ticked here, it is ticked for every camera."));
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_ROW_WRAP);
    for (int ci = 0; ci < AL()->n_classes && ci < 31; ++ci) {
        if (!(all >> ci & 1)) continue;
        lv_obj_t *cb = lv_checkbox_create(box);
        lv_checkbox_set_text(cb, AL()->class_names[ci]);
        ui_focus_style(cb);
        lv_group_add_obj(ui_set_group(p->s), cb);
        if (class_on(p, ci)) lv_obj_add_state(cb, LV_STATE_CHECKED);
        lv_obj_set_user_data(cb, (void *)(intptr_t)ci);
        lv_obj_add_event_cb(cb, class_cb, LV_EVENT_VALUE_CHANGED, p);
    }
}

static lv_obj_t *switch_row(rules_t *p, lv_obj_t *sec, const char *label, const char *help, int on)
{
    return ui_set_switch(p->s, ui_set_row(sec, label, help), on);
}

static void editor_open(rules_t *p, const char *src)
{
    if (p->edit >= 0) editor_close(p);
    int own, i = rule_in_force(p, src, p->cam, &own);
    int created = !own;
    p->edit_from = i >= 0 ? p->r[i] : (rule_t){ 0 };
    if (i < 0) rule_default(&p->edit_from, src, p->cam);
    /* Recorder events: a kind with no rule is not looked for, and editing
     * what it does does not start looking for it */
    if (i < 0 && p->rec) p->edit_from.enabled = 0;
    if (created) {
        int none = i < 0;
        i = rule_make(p, src, p->cam);
        if (i < 0) return;
        if (none && p->rec) p->r[i].enabled = 0;
    }
    p->edit = i;
    p->edit_created = created;
    rule_t *r = &p->r[i];
    ui_set_t *s = p->s;
    lv_obj_add_flag(lv_obj_get_parent(p->list), LV_OBJ_FLAG_HIDDEN);
    if (p->cams_list) lv_obj_add_flag(lv_obj_get_parent(p->cams_list), LV_OBJ_FLAG_HIDDEN);
    if (p->ev_row) lv_obj_add_flag(p->ev_row, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(p->editor, LV_OBJ_FLAG_HIDDEN);

    char title[96], who[48];
    if (p->cam) ui_chan_ref(p->cam - 1, who, sizeof who);
    snprintf(title, sizeof title, "%s: %s", src_label(src_index(src)),
             p->cam ? who : p->system ? "the recorder" : "every camera");
    lv_obj_t *sec = ui_set_section(p->editor, title);
    if (created && p->cam)
        ui_set_note(sec, "Changed here, this camera gets a rule of its own; left as it is, it keeps every camera's.",
                    UI_C(TEXT2));
    p->sw_en = p->rec ? switch_row(p, sec, "Detect", "The recorder looks for it on this camera (on every camera, for "
                                                     "All), and the camera looks while one kind is on. Off: not "
                                                     "looked for.", r->enabled)
                      : switch_row(p, sec, "Enabled", "Off: this alarm is shown and listed, nothing more.", r->enabled);
    p->sw_latch = switch_row(p, sec, "Until acknowledged",
                             "Listed (and the buzzer on) after it ends, until somebody acknowledges it.", r->latch);
    p->num_cool = ui_set_number(s, ui_set_row(sec, "Cooldown (s)",
                                              "A new start this soon after the actions ran runs none."),
                                r->cooldown, 0, 86400);

    if (p->rec) classes_section(p, src);

    sec = ui_set_section(p->editor, "What it does");
    if (!p->system)
        p->sw_popup = switch_row(p, sec, "Show full screen", "The camera full screen for a while (Actions), "
                                                             "then the view before; not while a menu is open.",
                                 r->popup);
    p->sw_toast = switch_row(p, sec, "Message on screen", NULL, r->toast);
    p->sw_buzz = switch_row(p, sec, "Buzzer", "While the alarm lasts, at most the time set in Actions.", r->buzzer);
    if (!p->system || !strcmp(src, "camera_offline"))
        p->sw_rec = switch_row(p, sec, "Record", "The camera records in the schedule's motion hours while the "
                                                 "alarm lasts, and a while after.", r->record);
    lv_obj_t *box = ui_set_row(sec, "Also record cameras", "Channels, separated by commas: 1,3.");
    p->ta_rec = ui_set_text(s, box, r->record_cameras, sizeof r->record_cameras - 1, 200);
    if (!p->system) {
        p->sw_snap = switch_row(p, sec, "Snapshot",
                                AL()->snapshots ? NULL : "Kept for when this vigild has snapshots: none are taken now.",
                                r->snapshot);
    }
    p->sw_mail = switch_row(p, sec, "Mail", "Through Network > SMTP, to the addresses in Actions; alarms "
                                            "together go in one mail.", r->mail);
    p->sw_tg = switch_row(p, sec, "Telegram", "Through Network > Telegram's bot: the alarm, a picture of the "
                                              "camera and a clip, as set there.", r->telegram);
    p->sw_center = switch_row(p, sec, "Alarm center", "Its start and stop, to Network > Alarm center.", r->center);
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
        p->dd_hook = ui_set_dropdown(s, ui_set_row(sec, "Webhook", "Its start, and its end where the hook says so, "
                                                                     "to a webhook of Network > Webhooks, or to all."),
                                     opts, hsel, 200);
    }
    int sel = 0;
    for (int c = 0; c < p->n_cams; ++c)
        if (r->ptz_camera == p->cams[c] + 1) sel = c + 1;
    box = ui_set_row(sec, "PTZ camera", "Goes to the preset when the alarm starts.");
    p->dd_ptz = ui_chan_pick(box, ui_set_group(s), "None", p->cams, p->n_cams, sel);
    ui_chan_pick_need(p->dd_ptz, 1, p->cams, p->n_cams, UI_CAP_PTZ);
    lv_obj_t *hb = ui_set_hbox(box);
    ui_label(hb, "preset", VG_FONT_MD_LV, UI_C(TEXT2));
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

    sec = ui_set_section(p->editor, "Armed");
    lv_obj_set_style_pad_row(sec, VG_SPACE_SM, 0);        /* the brushes off the week's grid */
    lv_obj_t *top = ui_set_hbox(sec);
    p->brush_btn[0] = ui_set_button(s, top, NULL, "Armed");
    p->brush_btn[1] = ui_set_button(s, top, NULL, "Off");
    for (int k = 0; k < 2; ++k) lv_obj_add_event_cb(p->brush_btn[k], brush_cb, LV_EVENT_CLICKED, p);
    static const struct { const char *t; int act; } acts[] = {
        { "Always", WK_ALWAYS }, { "Never", WK_NEVER }, { "Copy the day to all days", WK_COPY_DAY },
    };
    for (size_t k = 0; k < sizeof acts / sizeof acts[0]; ++k) {
        lv_obj_t *b = ui_set_button(s, top, k == 2 ? LV_SYMBOL_COPY : NULL, acts[k].t);
        lv_obj_set_user_data(b, (void *)(intptr_t)acts[k].act);
        lv_obj_add_event_cb(b, week_cb, LV_EVENT_CLICKED, p);
    }
    p->week = ui_week_create(sec, ui_set_group(s), r->day, arm_color);
    if (p->week) brush_set(p, 0);
    ui_set_note(sec, "Red half hours are armed: the alarm does what is set above. In the others it is only "
                     "shown and listed.", UI_C(TEXT2));

    lv_obj_t *row = ui_set_hbox(p->editor);
    if (p->cam && !created) {
        lv_obj_t *b = ui_set_button(s, row, LV_SYMBOL_REFRESH, "Use every camera's rule");
        lv_obj_add_event_cb(b, inherit_cb, LV_EVENT_CLICKED, p);
    }
    lv_obj_t *done = ui_set_button(s, row, LV_SYMBOL_OK, "Done");
    ui_btn_accent(done);
    lv_obj_add_event_cb(done, done_cb, LV_EVENT_CLICKED, p);
    ui_set_note(p->editor, "Done keeps the changes on this page; Save writes them.", UI_C(TEXT2));
    lv_obj_scroll_to_y(lv_obj_get_parent(p->editor), 0, LV_ANIM_OFF);
    lv_group_focus_obj(p->sw_en);
}

static void rules_reload(rules_t *p)
{
    p->gen = generation();
    p->n = rules_load(p->r, RULES_MAX);
    if (p->n < 0) p->n = 0;
    memcpy(p->stored, p->r, sizeof p->r);
    p->n_stored = p->n;
    p->n_ev = ev_modes_load(p->ev, CAMS);
    memcpy(p->ev_stored, p->ev, sizeof p->ev);
    p->n_rate = cam_field_load("rec_detect", k_rec_rates, 5, p->rate, CAMS);
    cam_field_load("rec_sensitivity", k_rec_sens, 3, p->sens, CAMS);
    memcpy(p->rate_stored, p->rate, sizeof p->rate);
    memset(p->rate_kept, 0, sizeof p->rate_kept);
    memcpy(p->sens_stored, p->sens, sizeof p->sens);
    ign_load(p->ign, CAMS);
    memcpy(p->ign_stored, p->ign, sizeof p->ign);
}

/* Recorder events: the engine's bar, and what each camera gets now. */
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
    char t1[160], plan_t[32];
    if (st->planned_min_pct < st->planned_pct)
        snprintf(plan_t, sizeof plan_t, "%d-%d %%", st->planned_min_pct, st->planned_pct);
    else
        snprintf(plan_t, sizeof plan_t, "%d %%", st->planned_pct);
    if (st->planned_pct > 100)
        snprintf(t1, sizeof t1, "Engine: %d %% used now. The settings ask for %s: each camera gets its share, "
                 "fewer looks than set.", st->actual_pct, plan_t);
    else
        snprintf(t1, sizeof t1, "Engine: %d %% used now; the settings ask for %s. Room left: %d more camera%s "
                 "at Normal.", st->actual_pct, plan_t, st->room_normal, st->room_normal == 1 ? "" : "s");
    lv_label_set_text(p->bar_lbl, t1);
    for (int ch = 0; ch < CAMS && ch < UI_MAX_CHANNELS; ++ch) {
        if (!p->now_lbl[ch]) continue;
        /* the settings saved are what runs: nothing to say of a camera that
         * does not look by them */
        char t2[96] = "";
        if (ch < p->n_rate && p->rate_stored[ch]) {
            if (!st->ch[ch].looking)
                snprintf(t2, sizeof t2, "Not looking: %s", st->ch[ch].why[0] ? st->ch[ch].why : "starting");
            else if (st->ch[ch].want_ps <= 0)
                snprintf(t2, sizeof t2, "Waiting for motion");
            else
                snprintf(t2, sizeof t2, "%.1f of %.0f a second", (double)st->ch[ch].got_ps, (double)st->ch[ch].want_ps);
        }
        lv_label_set_text(p->now_lbl[ch], t2);
        int behind = st->ch[ch].looking && st->ch[ch].want_ps > 0 && st->ch[ch].got_ps < st->ch[ch].want_ps * 0.8f;
        lv_obj_set_style_text_color(p->now_lbl[ch], behind ? UI_C(WARN) : UI_C(TEXT2), 0);
    }
    free(st);
}

static void ev_show(rules_t *p)
{
    if (!p->ev_dd) return;              /* not on Recorder events */
    int ch = p->cam - 1;
    if (ch < 0 || ch >= p->n_ev) {
        lv_obj_add_flag(lv_obj_get_parent(p->ev_dd), LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_remove_flag(lv_obj_get_parent(p->ev_dd), LV_OBJ_FLAG_HIDDEN);
    lv_dropdown_set_selected(p->ev_dd, (uint32_t)(p->ev[ch] & EV_MODE));
}

static void cam_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    if (p->edit >= 0) editor_close(p);
    p->cam = ui_chan_pick_get(p->cam_dd);       /* every channel after "All": a rule ahead of its camera */
    ev_show(p);
    rules_list(p);
}

static void ev_cb(lv_event_t *e)
{
    rules_t *p = lv_event_get_user_data(e);
    int ch = p->cam - 1;
    if (ch >= 0 && ch < p->n_ev)
        p->ev[ch] = (int)lv_dropdown_get_selected(p->ev_dd);
}

/* mode: 0 Camera events, 1 System alarms, 2 Recorder events */
static void *rules_open(ui_set_t *s, lv_obj_t *pane, int mode)
{
    int system = mode == 1, rec = mode == 2;
    if (!AL() || section("alarm_rules") < 0) {
        ui_set_hide_actions(s);
        ui_set_note(pane, "This vigild has no alarm rules.", UI_C(TEXT2));
        return NULL;
    }
    unsigned kinds = 0;
    if (rec && AL()->rec_status) {
        ui_rec_det_t *st = calloc(1, sizeof *st);
        if (st) {
            AL()->rec_status(st);
            kinds = st->kinds;
            free(st);
        }
    }
    if (rec && !kinds) {
        ui_set_hide_actions(s);
        ui_set_note(pane, "This recorder has no neural-network engine (or no detection model): it cannot look at "
                          "the cameras itself. What the cameras detect on their own is in Camera events.",
                    UI_C(TEXT2));
        return NULL;
    }
    rules_t *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->s = s;
    p->system = system;
    p->rec = rec;
    p->kinds = kinds;
    p->edit = -1;
    rules_reload(p);
    for (int c = 0; c < ui_model()->channels && c < CAMS; ++c)
        if (ui_channel(c)->configured) p->cams[p->n_cams++] = c;
    if (!ui_allowed(UI_PERM_SYSTEM))
        ui_set_note(pane, LV_SYMBOL_WARNING "  Changing what alarms do needs the system permission.", UI_C(WARN));
    if (rec) {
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
    }
    if (!system) {
        p->ev_row = ui_set_hbox(pane);
        ui_label(p->ev_row, "Camera", VG_FONT_MD_LV, UI_C(TEXT));
        p->cam_dd = ui_set_chan_pick(s, p->ev_row, "All", 0, UI_CAP_CAM_EVENTS);
        lv_obj_add_event_cb(p->cam_dd, cam_cb, LV_EVENT_VALUE_CHANGED, p);
        if (!rec) {
            lv_obj_t *evbox = ui_set_hbox(p->ev_row);
            lv_obj_set_style_pad_left(evbox, VG_SPACE_XL, 0);
            ui_label(evbox, "Its events from", VG_FONT_MD_LV, UI_C(TEXT));
            p->ev_dd = ui_set_dropdown(s, evbox, "Auto\nNETIP\nONVIF\nOff\nmajestic", 0, 130);
            lv_obj_add_event_cb(p->ev_dd, ev_cb, LV_EVENT_VALUE_CHANGED, p);
            ev_show(p);
        }
    }
    p->editor = column(pane);
    lv_obj_add_flag(p->editor, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *sec = ui_set_section(pane, NULL);
    p->list = column(sec);
    lv_obj_set_style_pad_row(p->list, 0, 0);
    if (rec) {
        lv_obj_t *csec = ui_set_section(pane, "Cameras");
        p->cams_list = column(csec);
        lv_obj_set_style_pad_row(p->cams_list, 0, 0);
        p->tick = lv_timer_create(rec_tick, 1000, p);
    }
    rules_list(p);
    if (rec) {
        ui_set_note(pane, "The recorder looks at each camera itself, on its own engine, and reports people, "
                          "vehicles and animals as that camera's events: recorded, searched and shown like the "
                          "camera's own. A camera is looked at for the kinds switched on for it, and only while "
                          "one is: switching one on makes it look (at Normal), the last one off stops it. Each "
                          "kind's rule (Edit) says what its events do. The engine is shared: when the cameras ask "
                          "for more than it has, each gets its share.", UI_C(TEXT2));
        if (p->kinds & UI_DET_FACE)
            ui_set_note(pane, "Face: the top of each person found is looked at again for a face, so a camera with "
                              "Face on is looked at for people even with Person off (people are then not "
                              "reported). Each face event keeps the frame and the face's crop in the event "
                              "images (AI). Faces cost engine time only while there are people in view.",
                        UI_C(TEXT2));
        rec_tick(p->tick);
        p->models = ui_models_open(s, pane);
    } else if (system)
        ui_set_note(pane, "The recorder's own alarms. Video loss is a camera's (Camera events): the camera's report, "
                          "or a stream with no picture for 3 s. Disk health warning: SMART's early signs of a "
                          "failing disk (Storage > Disk Maintenance), one alarm per disk. Network storage lost: a "
                          "share that recordings or pictures go to, not mounted or not answering, one per share.",
                    UI_C(TEXT2));
    else
        ui_set_note(pane, "Every camera's rule applies to a camera without one of its own. An alarm without a rule "
                          "(or with its rule off, or outside its armed hours) is still shown on its tile and "
                          "listed in Live alarms.", UI_C(TEXT2));
    return p;
}

static void *cam_rules_open(ui_set_t *s, lv_obj_t *pane) { return rules_open(s, pane, 0); }
static void *sys_rules_open(ui_set_t *s, lv_obj_t *pane) { return rules_open(s, pane, 1); }
static void *rec_rules_open(ui_set_t *s, lv_obj_t *pane) { return rules_open(s, pane, 2); }

static void rules_close(void *st)
{
    rules_t *p = st;
    if (!p) return;
    if (p->tick) lv_timer_delete(p->tick);
    ui_models_close(p->models);
    free(p);
}

static int rules_dirty(void *st)
{
    rules_t *p = st;
    if (!p) return 0;
    editor_read(p);
    return p->n != p->n_stored || memcmp(p->r, p->stored, sizeof p->r[0] * (size_t)p->n) ||
           memcmp(p->ev, p->ev_stored, sizeof p->ev) || memcmp(p->rate, p->rate_stored, sizeof p->rate) ||
           memcmp(p->sens, p->sens_stored, sizeof p->sens) || memcmp(p->ign, p->ign_stored, sizeof p->ign);
}

static int rules_save_cb(void *st)
{
    rules_t *p = st;
    if (!p) return 0;
    if (p->edit >= 0) editor_close(p);
    int rules_changed = p->n != p->n_stored || memcmp(p->r, p->stored, sizeof p->r[0] * (size_t)p->n);
    int ev_changed = memcmp(p->ev, p->ev_stored, sizeof p->ev) != 0;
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
    if (rules_changed && !may_change()) return -1;
    if ((ev_changed || rec_changed) && !ui_allowed(UI_PERM_CAMERAS)) {
        ui_toast(UI_TOAST_WARN, rec_changed ? "Changing how the recorder looks at a camera needs the cameras permission"
                                            : "Changing where a camera's events come from needs the cameras permission");
        return -1;
    }
    if (rules_changed && rules_save(p->r, p->n, p->gen) < 0) return -1;
    if (ev_changed && ev_modes_save(p->ev, p->n_ev) < 0) return -1;
    if (rec_changed) {
        cam_field_t f[3] = { { "rec_detect", k_rec_rates, p->rate, p->rate_stored, NULL },
                             { "rec_sensitivity", k_rec_sens, p->sens, p->sens_stored, NULL },
                             { "rec_ignore", NULL, p->ign, p->ign_stored, ign_text } };
        if (cam_fields_save(f, 3, p->n_rate) < 0) return -1;
    }
    ui_toast(UI_TOAST_OK, "%s", TR(S_SAVED));
    rules_reload(p);
    rules_list(p);
    return 0;
}

static void rules_cancel(void *st)
{
    rules_t *p = st;
    if (!p) return;
    if (p->edit >= 0) {
        p->edit_created = 0;
        p->edit = -1;
        lv_obj_clean(p->editor);
        lv_obj_add_flag(p->editor, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(lv_obj_get_parent(p->list), LV_OBJ_FLAG_HIDDEN);
        if (p->cams_list) lv_obj_remove_flag(lv_obj_get_parent(p->cams_list), LV_OBJ_FLAG_HIDDEN);
        if (p->ev_row) lv_obj_remove_flag(p->ev_row, LV_OBJ_FLAG_HIDDEN);
    }
    memcpy(p->r, p->stored, sizeof p->r);
    p->n = p->n_stored;
    memcpy(p->ev, p->ev_stored, sizeof p->ev);
    memcpy(p->rate, p->rate_stored, sizeof p->rate);
    memset(p->rate_kept, 0, sizeof p->rate_kept);
    memcpy(p->sens, p->sens_stored, sizeof p->sens);
    memcpy(p->ign, p->ign_stored, sizeof p->ign);
    ev_show(p);
    rules_list(p);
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
        ui_toast(UI_TOAST_WARN, "Save the settings first: the test uses the saved ones");
        return;
    }
    if (a->beep) return;
    if (AL()->buzzer_test(1) < 0) {
        lv_label_set_text(a->buzz_state, "No buzzer: set the GPIO it is on");
        lv_obj_set_style_text_color(a->buzz_state, UI_C(WARN), 0);
        return;
    }
    lv_label_set_text(a->buzz_state, "Sounding for a second");
    lv_obj_set_style_text_color(a->buzz_state, UI_C(OK), 0);
    a->beep = lv_timer_create(beep_off, 1000, a);
    lv_timer_set_repeat_count(a->beep, 1);
}

static void *acts_open(ui_set_t *s, lv_obj_t *pane)
{
    if (section("alarm_actions") < 0 || !AL()) {
        ui_set_hide_actions(s);
        ui_set_note(pane, "This vigild has no alarm rules.", UI_C(TEXT2));
        return NULL;
    }
    acts_t *a = calloc(1, sizeof *a);
    if (!a) return NULL;
    lv_obj_t *row = ui_set_hbox(pane);
    lv_obj_t *b = ui_btn(row, LV_SYMBOL_AUDIO, "Test the buzzer");
    a->buzz_state = ui_label(row, "", VG_FONT_SM_LV, UI_C(TEXT2));
    a->form = ui_set_form(s, pane, "alarm_actions");
    lv_obj_add_event_cb(b, buzz_cb, LV_EVENT_CLICKED, a);
    lv_group_add_obj(ui_set_group(s), b);
    /* The snapshots' settings: a rule's Snapshot, the Snapshot weeks
     * (Storage > Schedule) and the live view's (S, F12) take them. */
    if (AL()->snapshots && section("snapshot") >= 0) {
        ui_label(pane, "Snapshots", VG_FONT_LG_LV, UI_C(TEXT));
        a->snap = ui_set_form(s, pane, "snapshot");
    } else {
        ui_set_note(pane, "Snapshots on an alarm come with vigild's snapshots; this one has none.", UI_C(TEXT2));
    }
    ui_set_note(pane, "Mails go through Network > SMTP and posts to Network > Alarm center; each rule says "
                      "whether it sends them.", UI_C(TEXT2));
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
            ui_toast(UI_TOAST_WARN, "Changing the snapshots needs the storage permission");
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
        { "Live alarms", &ui_icon_nav_alarm, live_open, NULL, NULL, NULL, live_close },
        { "Camera events", &ui_icon_nav_cam_events, cam_rules_open, rules_dirty, rules_save_cb, rules_cancel, free },
        { "Recorder events", &ui_icon_nav_cam_events, rec_rules_open, rules_dirty, rules_save_cb, rules_cancel,
          rules_close },
        { "System alarms", &ui_icon_nav_sys_alarms, sys_rules_open, rules_dirty, rules_save_cb, rules_cancel, free },
        { "Actions", &ui_icon_nav_actions, acts_open, acts_dirty, acts_save, acts_cancel, acts_close },
    };
    memcpy(g_items, items, sizeof items);
    ui_settings_open("Alarm", g_items, 5, first);
}
