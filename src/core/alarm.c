/* SPDX-License-Identifier: GPL-3.0-or-later */
/* alarm.c — the alarm rules and their actions (see alarm.h). */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "alarm.h"
#include "rec_store.h"
#include "cJSON.h"
#include "cam_events.h"
#include "channel.h"
#include "log.h"
#include "logs.h"
#include "plate.h"
#include "vg_thread.h"

/* The sources' names: alarm_src.c (config_schema.c needs them without
 * the engine). */
extern const char *const alarm_src_labels[ALARM_SRC_N];
#define k_labels alarm_src_labels

/* ---- state -------------------------------------------------------------------------- */

#define QUEUE    256
#define UI_RING  16
#define CH_KEYS  (CHANNEL_MAX + 1)          /* [0] the system's, [1 + ch] a channel's or a subject's */
_Static_assert(ALARM_SUBJECTS <= CHANNEL_MAX, "a system source's subjects take the channels' keys");
#define MAIL_MAX 4096

typedef struct {
    int    src, ch, what;
    alarm_orig_t orig;
    time_t time;
    char   detail[48];
    char   subject[ALARM_SUBJECT_MAX];      /* "": keyed by the channel */
} input_t;

/* One source on one channel. */
typedef struct {
    char     subject[ALARM_SUBJECT_MAX];    /* a system source's key 1.. : whose ("" free) */
    unsigned origins;               /* (1 << alarm_orig_t) saying it is on */
    time_t   pulse_until;
    int      on;                    /* held, as the engine last saw it */
    alarm_entry_t e;                /* e.id 0: never listed */
    int      listed;
    time_t   fired_at;              /* the actions last ran (the cooldown's start); 0 never */
    uint64_t rec_mask;              /* the channels its record action keeps recording */
    int      center;                /* its stop goes to the alarm center too */
    char     hook[24];              /* the webhook its start went to: its stop too (the hook says if sent) */
    int      buzz;
    time_t   buzz_until;            /* 0: no limit */
    unsigned char out, cam_out;     /* the alarm outputs it holds on: the recorder's, its camera's */
    time_t   out_until;             /* 0: no limit */
    int      ftp_clip;              /* its clip goes to alarm_actions.ftp_share */
    time_t   ftp_told;              /* the clip's span last told the uploader (a second's turns tell it once) */
} akey_t;

static pthread_mutex_t g_qlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_qwake = PTHREAD_COND_INITIALIZER;
static input_t         g_q[QUEUE];
static int             g_qhead, g_qn;
static unsigned        g_dropped;

/* g_proc serialises alarm_process (and the ops it calls); g_lock guards
 * the keys, the history and the rules for the readers. */
static pthread_mutex_t g_proc = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static akey_t           g_key[ALARM_SRC_N][CH_KEYS];
static unsigned        g_next_id = 1, g_gen = 1;
static alarm_rec_t     g_hist[ALARM_HISTORY];
static uint64_t        g_seq;
static alarm_ui_t      g_ui[UI_RING];
static uint64_t        g_ui_w, g_ui_r;
static int             g_buzz_on;
static unsigned        g_out_on;                   /* the recorder's alarm outputs on, bit k output k+1 */
static unsigned char   g_cam_out_on[CHANNEL_MAX];  /* each camera's */

static config_alarm_rule_t    g_rules[ALARM_RULES_MAX];
static int                    g_n_rules;
/* The rule for (source, camera 0..CHANNEL_MAX) in g_rules, + 1; 0 none:
 * rule_for looks it up instead of going through up to ALARM_RULES_MAX. */
static unsigned short         g_rule_at[ALARM_SRC_N][CHANNEL_MAX + 1];
_Static_assert(ALARM_RULES_MAX < 65535, "g_rule_at holds an index + 1");
static config_alarm_actions_t g_set = { .popup_secs = 10, .buzzer_gpio = -1, .buzzer_secs = 30,
                                        .record_post = 30, .mail_interval = 60, .out_secs = 10, .tour_secs = 10,
                                        .ftp_what = "both" };
static alarm_ops_t            g_ops;

/* The mail being gathered. */
static char   g_mail[MAIL_MAX];
static int    g_mail_n;
static time_t g_mail_first, g_mail_last;
static char   g_mail_subject[96];

static pthread_t     g_thread;
static volatile int  g_thread_stop;
static int           g_thread_up, g_sub = -1, g_plate_sub = -1;

/* Zero `n` bytes at `p`, writing only if they are not zero already: the
 * table (~160 KiB at 36 channels) is still untouched at the first start,
 * and writing it would make all of it resident on a 40 MiB board. */
static void zero_unwritten(void *p, size_t n)
{
    const unsigned char *b = p;
    for (size_t i = 0; i < n; ++i)
        if (b[i]) {
            memset(p, 0, n);
            return;
        }
}

/* ---- reports -------------------------------------------------------------------------- */

static void report(int src, int ch, const char *subject, alarm_orig_t orig, int what, const char *detail, time_t now)
{
    pthread_mutex_lock(&g_qlock);
    if (g_qn == QUEUE) {
        if (g_dropped++ % 100 == 0) vg_log("alarm: the queue is full; reports dropped (%u so far)", g_dropped);
        pthread_mutex_unlock(&g_qlock);
        return;
    }
    input_t *in = &g_q[(g_qhead + g_qn++) % QUEUE];
    in->src = src;
    in->ch = ch;
    in->orig = orig;
    in->what = what;
    in->time = now;
    snprintf(in->detail, sizeof in->detail, "%s", detail ? detail : "");
    snprintf(in->subject, sizeof in->subject, "%s", subject ? subject : "");
    pthread_cond_signal(&g_qwake);
    pthread_mutex_unlock(&g_qlock);
}

void alarm_report_at(int src, int ch, alarm_orig_t orig, int what, const char *detail, time_t now)
{
    if (src < 0 || src >= ALARM_SRC_N || ch < -1 || ch >= CHANNEL_MAX || (unsigned)orig >= ALARM_ORIG_N) return;
    if (!alarm_src_per_camera(src)) ch = -1;
    else if (ch < 0) return;
    report(src, ch, NULL, orig, what, detail, now);
}

void alarm_report(int src, int ch, alarm_orig_t orig, int what, const char *detail)
{
    alarm_report_at(src, ch, orig, what, detail, time(NULL));
}

void alarm_report_subject_at(int src, const char *subject, alarm_orig_t orig, int what, const char *detail,
                             time_t now)
{
    if (src < 0 || src >= ALARM_SRC_N || alarm_src_per_camera(src) || !subject || !*subject ||
        (unsigned)orig >= ALARM_ORIG_N)
        return;
    report(src, -1, subject, orig, what, detail, now);
}

void alarm_report_subject(int src, const char *subject, alarm_orig_t orig, int what, const char *detail)
{
    alarm_report_subject_at(src, subject, orig, what, detail, time(NULL));
}

unsigned alarm_dropped(void)
{
    pthread_mutex_lock(&g_qlock);
    unsigned n = g_dropped;
    pthread_mutex_unlock(&g_qlock);
    return n;
}

/* ---- configuration -------------------------------------------------------------------- */

void alarm_apply(const vigil_config_t *c)
{
    pthread_mutex_lock(&g_lock);
    g_n_rules = c->n_alarm_rules < ALARM_RULES_MAX ? c->n_alarm_rules : ALARM_RULES_MAX;
    memcpy(g_rules, c->alarm_rule, sizeof g_rules[0] * (size_t)g_n_rules);
    memset(g_rule_at, 0, sizeof g_rule_at);
    for (int i = 0; i < g_n_rules; ++i) {
        int src = alarm_src_bit(g_rules[i].source), cam = g_rules[i].camera;
        /* the first for (source, camera) wins, as it always did */
        if (src >= 0 && cam >= 0 && cam <= CHANNEL_MAX && !g_rule_at[src][cam])
            g_rule_at[src][cam] = (unsigned short)(i + 1);
    }
    g_set = c->alarm_actions;
    pthread_mutex_unlock(&g_lock);
}

void alarm_set_ops(const alarm_ops_t *ops)
{
    pthread_mutex_lock(&g_proc);
    if (ops) g_ops = *ops;
    else memset(&g_ops, 0, sizeof g_ops);
    pthread_mutex_unlock(&g_proc);
}

/* The rule for (src, ch), under g_lock: the camera's own, else the one
 * for every camera; -1 none. */
static int rule_for(int src, int ch)
{
    if (src < 0 || src >= ALARM_SRC_N) return -1;
    if (ch >= 0 && ch < CHANNEL_MAX && alarm_src_per_camera(src) && g_rule_at[src][ch + 1])
        return g_rule_at[src][ch + 1] - 1;
    return (int)g_rule_at[src][0] - 1;
}

/* ---- what the actions do, after g_lock is let go ------------------------------------- */

typedef enum {
    D_BUZZER, D_RECORD, D_SNAPSHOT, D_POST, D_PTZ, D_MAIL, D_TELEGRAM, D_HOOK, D_OUT, D_CAM_OUT, D_FTP_SNAP, D_FTP_CLIP
} dkind_t;

typedef struct {
    dkind_t kind;
    int     ch, on, n;                  /* n: D_OUT's and D_CAM_OUT's output (0-based) */
    time_t  from, until;
    char    a[256];
    char   *text;                   /* D_POST's JSON, D_MAIL's body, D_TELEGRAM's line (malloc'd) */
    alarm_hook_ev_t ev;             /* D_HOOK's (a: the hook) */
    char    share[CONFIG_NAS_NAME_MAX + 1];  /* D_FTP_*'s */
} deferred_t;

#define DEFERRED_MAX 128

typedef struct {
    int        n;
    deferred_t d[DEFERRED_MAX];
} todo_t;

static deferred_t *todo_add(todo_t *t, dkind_t k)
{
    if (t->n == DEFERRED_MAX) return NULL;
    deferred_t *d = &t->d[t->n++];
    memset(d, 0, sizeof *d);
    d->kind = k;
    return d;
}

static void todo_run(todo_t *t)
{
    for (int i = 0; i < t->n; ++i) {
        deferred_t *d = &t->d[i];
        switch (d->kind) {
        case D_BUZZER:   if (g_ops.buzzer) g_ops.buzzer(g_ops.user, d->on); break;
        case D_RECORD:   if (g_ops.record) g_ops.record(g_ops.user, d->ch, d->until); break;
        case D_SNAPSHOT: if (g_ops.snapshot) g_ops.snapshot(g_ops.user, d->ch, d->a); break;
        case D_POST:     if (g_ops.post && d->text) g_ops.post(g_ops.user, d->text); break;
        case D_PTZ:      if (g_ops.ptz_goto) g_ops.ptz_goto(g_ops.user, d->ch, d->a); break;
        case D_MAIL:     if (g_ops.mail && d->text) g_ops.mail(g_ops.user, d->a, g_mail_subject, d->text); break;
        case D_TELEGRAM: if (g_ops.telegram && d->text) g_ops.telegram(g_ops.user, d->ch, d->until, d->text); break;
        case D_HOOK:     if (g_ops.hook) g_ops.hook(g_ops.user, d->a, &d->ev); break;
        case D_OUT:      if (g_ops.alarm_out) g_ops.alarm_out(g_ops.user, d->n, d->on); break;
        case D_CAM_OUT:  if (g_ops.camera_out) g_ops.camera_out(g_ops.user, d->ch, d->n, d->on); break;
        case D_FTP_SNAP: if (g_ops.ftp_snapshot) g_ops.ftp_snapshot(g_ops.user, d->ch, d->a, d->share); break;
        case D_FTP_CLIP: if (g_ops.ftp_clip) g_ops.ftp_clip(g_ops.user, d->ch, d->from, d->until, d->share); break;
        }
        free(d->text);
    }
    t->n = 0;
}

/* ---- the history and the screen's ring (under g_lock) ---------------------------------- */

static void hist_add(const akey_t *k, alarm_what_t what, time_t t, const char *detail)
{
    alarm_rec_t *r = &g_hist[g_seq % ALARM_HISTORY];
    memset(r, 0, sizeof *r);
    r->seq = ++g_seq;
    r->id = k->e.id;
    r->what = what;
    r->src = k->e.src;
    r->ch = k->e.ch;
    r->time = t;
    r->armed = k->e.armed;
    r->cooled = k->e.cooled;
    r->actions = what == ALARM_REC_START ? k->e.actions : 0;
    snprintf(r->detail, sizeof r->detail, "%s", detail ? detail : k->e.detail);
    ++g_gen;
}

static void ui_add(alarm_ui_kind_t kind, int ch, int src, int secs, const char *text)
{
    alarm_ui_t *u = &g_ui[g_ui_w++ % UI_RING];
    u->kind = kind;
    u->chans = 0;
    u->ch = ch;
    u->src = src;
    u->secs = secs;
    snprintf(u->text, sizeof u->text, "%s", text ? text : "");
}

int alarm_ui_next(alarm_ui_t *out)
{
    pthread_mutex_lock(&g_lock);
    if (g_ui_w - g_ui_r > UI_RING) g_ui_r = g_ui_w - UI_RING;
    int have = g_ui_r < g_ui_w;
    if (have) *out = g_ui[g_ui_r++ % UI_RING];
    pthread_mutex_unlock(&g_lock);
    return have;
}

/* ---- starting and stopping (under g_lock) --------------------------------------------- */

static void who_text(int ch, char *out, size_t cap)
{
    if (ch < 0) {
        out[0] = 0;
        return;
    }
    channel_status_t st;
    channels_status(ch, &st);
    if (st.name[0]) snprintf(out, cap, "CAM%d %s", ch + 1, st.name);
    else snprintf(out, cap, "CAM%d", ch + 1);
}

static char *center_json(const akey_t *k, const char *state, time_t t)
{
    cJSON *d = cJSON_CreateObject();
    if (!d) return NULL;
    cJSON_AddStringToObject(d, "type", "alarm");
    cJSON_AddStringToObject(d, "state", state);
    cJSON_AddNumberToObject(d, "id", k->e.id);
    cJSON_AddStringToObject(d, "source", alarm_src_keys[k->e.src]);
    cJSON_AddStringToObject(d, "label", k_labels[k->e.src]);
    cJSON_AddNumberToObject(d, "camera", k->e.ch + 1);
    cJSON_AddNumberToObject(d, "time", (double)t);
    if (k->e.detail[0]) cJSON_AddStringToObject(d, "detail", k->e.detail);
    char *s = cJSON_PrintUnformatted(d);
    cJSON_Delete(d);
    return s;
}

/* 0, or -1 when this pass has no room left for it (said in the log). */
static int hook_add(todo_t *todo, const akey_t *k, int stop, time_t t)
{
    deferred_t *d = todo_add(todo, D_HOOK);
    if (!d) {
        vg_log("alarm: too many actions at once: webhook %s for %s on CAM%d not sent", k->hook,
               stop ? "a stop" : "a start", k->e.ch + 1);
        return -1;
    }
    snprintf(d->a, sizeof d->a, "%s", k->hook);
    d->ev.id = k->e.id;
    d->ev.src = k->e.src;
    d->ev.ch = k->e.ch;
    d->ev.stop = stop;
    d->ev.time = t;
    snprintf(d->ev.detail, sizeof d->ev.detail, "%s", k->e.detail);
    return 0;
}

static void mail_add(const akey_t *k, time_t t, const char *who)
{
    char when[32], line[200];
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", &tm);
    snprintf(line, sizeof line, "%s  %s%s%s%s%s%s\n", when, who, who[0] ? ": " : "", k_labels[k->e.src],
             k->e.detail[0] ? " (" : "", k->e.detail, k->e.detail[0] ? ")" : "");
    size_t l = strlen(g_mail);
    if (l + strlen(line) < sizeof g_mail - 64) {
        memcpy(g_mail + l, line, strlen(line) + 1);
    } else if (!strstr(g_mail, "...\n")) {
        snprintf(g_mail + l, sizeof g_mail - l, "...\n");
    }
    if (!g_mail_n++) {
        g_mail_first = t;
        snprintf(g_mail_subject, sizeof g_mail_subject, "%s%s%s", who, who[0] ? ": " : "", k_labels[k->e.src]);
    }
}


static void start(akey_t *k, int src, int ch, time_t t, const char *detail, time_t now, todo_t *todo)
{
    memset(&k->e, 0, sizeof k->e);
    k->e.id = g_next_id++;
    k->e.src = src;
    k->e.ch = ch;
    k->e.active = 1;
    k->e.start = t;
    snprintf(k->e.detail, sizeof k->e.detail, "%s", detail);
    k->listed = 1;
    k->rec_mask = 0;
    k->center = 0;
    k->hook[0] = 0;
    k->buzz = 0;
    k->out = k->cam_out = 0;
    k->ftp_clip = 0;
    int r = rule_for(src, ch);
    k->e.rule = r;
    const config_alarm_rule_t *rule = r >= 0 ? &g_rules[r] : NULL;
    struct tm tm;
    localtime_r(&t, &tm);
    k->e.armed = rule && rule->enabled && alarm_week_armed(rule->day, &tm);
    char who[48];
    who_text(ch, who, sizeof who);
    if (!k->e.armed) {
        hist_add(k, ALARM_REC_START, t, NULL);
        /* nothing done: told only with VIGIL_DEBUG (the alarm log has it) */
        if (vg_debug())
            vg_log("alarm: %s%s%s start (%s)", who, who[0] ? " " : "", alarm_src_keys[src],
                   !rule ? "no rule" : !rule->enabled ? "rule off" : "not armed now");
        return;
    }
    k->e.latched = rule->latch;
    if (k->fired_at && now - k->fired_at < rule->cooldown) {
        k->e.cooled = 1;
        hist_add(k, ALARM_REC_START, t, NULL);
        if (vg_debug()) vg_log("alarm: %s%s%s start (cooldown: no actions)", who, who[0] ? " " : "", alarm_src_keys[src]);
        return;
    }
    k->fired_at = now;
    unsigned acts = 0;
    if (rule->toast) {
        char text[96];
        snprintf(text, sizeof text, "%s%s%s", k_labels[src], detail[0] ? ": " : "", detail);
        ui_add(ALARM_UI_TOAST, ch, src, 0, text);
        acts |= ALARM_ACT_TOAST;
    }
    if (rule->popup && ch >= 0 && src != ALARM_SRC_CAMERA_OFFLINE) {
        ui_add(ALARM_UI_POPUP, ch, src, g_set.popup_secs, NULL);
        acts |= ALARM_ACT_POPUP;
    }
    if (rule->buzzer && g_ops.buzzer) {
        k->buzz = 1;
        k->buzz_until = g_set.buzzer_secs ? now + g_set.buzzer_secs : 0;
        acts |= ALARM_ACT_BUZZER;
    }
    if (rule->record && g_ops.record) {
        uint64_t also = rule->record_cameras & (CHANNEL_MAX >= 64 ? ~0ull : (1ull << CHANNEL_MAX) - 1);
        k->rec_mask = (ch >= 0 ? 1ull << ch : 0) | also;
        if (k->rec_mask) acts |= ALARM_ACT_RECORD;
    }
    if (rule->snapshot && g_ops.snapshot && ch >= 0) {
        deferred_t *d = todo_add(todo, D_SNAPSHOT);
        if (d) {
            d->ch = ch;
            snprintf(d->a, sizeof d->a, "%s", alarm_src_keys[src]);
            acts |= ALARM_ACT_SNAPSHOT;
        }
    }
    if (rule->mail && g_ops.mail) {
        mail_add(k, t, who);
        acts |= ALARM_ACT_MAIL;
    }
    if (rule->telegram && g_ops.telegram) {
        deferred_t *d = todo_add(todo, D_TELEGRAM);
        char line[200];
        snprintf(line, sizeof line, "%s%s%s%s%s%s", who, who[0] ? ": " : "", k_labels[src],
                 k->e.detail[0] ? " (" : "", k->e.detail, k->e.detail[0] ? ")" : "");
        if (d && (d->text = strdup(line)) != NULL) {
            d->ch = ch;
            d->until = t;
            acts |= ALARM_ACT_TELEGRAM;
        }
    }
    if (rule->center && g_ops.post) {
        deferred_t *d = todo_add(todo, D_POST);
        if (d) {
            d->text = center_json(k, "start", t);
            k->center = 1;
            acts |= ALARM_ACT_CENTER;
        }
    }
    /* The stop is sent only for a start that went out. */
    if (rule->hook[0] && g_ops.hook) {
        snprintf(k->hook, sizeof k->hook, "%s", rule->hook);
        if (hook_add(todo, k, 0, t) == 0) acts |= ALARM_ACT_HOOK;
        else k->hook[0] = 0;
    }
    if ((rule->alarm_out || (rule->camera_out && ch >= 0)) && (g_ops.alarm_out || g_ops.camera_out)) {
        k->out = g_ops.alarm_out ? rule->alarm_out : 0;
        k->cam_out = ch >= 0 && g_ops.camera_out ? rule->camera_out : 0;
        k->out_until = g_set.out_secs ? now + g_set.out_secs : 0;
        if (k->out) acts |= ALARM_ACT_OUT;
        if (k->cam_out) acts |= ALARM_ACT_CAM_OUT;
    }
    if (rule->ftp && ch >= 0 && g_set.ftp_share[0]) {
        int snap = strcmp(g_set.ftp_what, "clip") != 0, clip = strcmp(g_set.ftp_what, "snapshot") != 0;
        deferred_t *d = snap && g_ops.ftp_snapshot ? todo_add(todo, D_FTP_SNAP) : NULL;
        if (d) {
            d->ch = ch;
            snprintf(d->a, sizeof d->a, "%s", alarm_src_keys[src]);
            snprintf(d->share, sizeof d->share, "%s", g_set.ftp_share);
            acts |= ALARM_ACT_FTP;
        }
        if (clip && g_ops.ftp_clip) {
            k->ftp_clip = 1;
            acts |= ALARM_ACT_FTP;
        }
    }
    if (rule->tour) {
        uint64_t m = rule->tour & (CHANNEL_MAX >= 64 ? ~0ull : (1ull << CHANNEL_MAX) - 1);
        if (m) {
            ui_add(ALARM_UI_TOUR, ch, src, g_set.tour_secs, NULL);
            g_ui[(g_ui_w - 1) % UI_RING].chans = m;
            acts |= ALARM_ACT_TOUR;
        }
    }
    if (rule->ptz_camera > 0 && rule->ptz_preset[0] && g_ops.ptz_goto) {
        deferred_t *d = todo_add(todo, D_PTZ);
        if (d) {
            d->ch = rule->ptz_camera - 1;
            snprintf(d->a, sizeof d->a, "%s", rule->ptz_preset);
            acts |= ALARM_ACT_PTZ;
        }
    }
    k->e.actions = acts;
    hist_add(k, ALARM_REC_START, t, NULL);
    char names[96] = "";
    for (int b = 0; b < ALARM_N_ACTS; ++b)
        if (acts & (1u << b)) {
            size_t l = strlen(names);
            snprintf(names + l, sizeof names - l, "%s%s", l ? ", " : "", alarm_act_name(b));
        }
    vg_log("alarm: %s%s%s start: %s", who, who[0] ? " " : "", alarm_src_keys[src], names[0] ? names : "no actions");
}

static void stop(akey_t *k, time_t t, todo_t *todo)
{
    k->e.active = 0;
    k->e.end = t;
    hist_add(k, ALARM_REC_STOP, t, NULL);
    for (int c = 0; c < CHANNEL_MAX; ++c)
        if (k->rec_mask & (1ull << c)) {
            deferred_t *d = todo_add(todo, D_RECORD);
            if (d) {
                d->ch = c;
                d->until = t + g_set.record_post;
            }
        }
    k->rec_mask = 0;
    if (k->ftp_clip) {
        deferred_t *d = todo_add(todo, D_FTP_CLIP);
        if (d) {
            d->ch = k->e.ch;
            d->from = k->e.start;
            d->until = t + g_set.record_post;
            snprintf(d->share, sizeof d->share, "%s", g_set.ftp_share);
        }
        k->ftp_clip = 0;
    }
    if (k->center) {
        deferred_t *d = todo_add(todo, D_POST);
        if (d) d->text = center_json(k, "stop", t);
        k->center = 0;
    }
    if (k->hook[0]) {
        hook_add(todo, k, 1, t);
        k->hook[0] = 0;
    }
    if (!k->e.latched || k->e.acked) k->listed = 0;
    ++g_gen;
}

static int held(const akey_t *k, time_t now) { return k->origins || (k->pulse_until && now < k->pulse_until); }

/* The key of `subject` for system source `src` (under g_lock): its own,
 * else one no subject holds any more (neither on nor listed), its
 * cooldown forgotten with its old subject. NULL when all are taken, or
 * for a stop of a subject that has none. */
static akey_t *subject_key(int src, const char *subject, int what)
{
    akey_t *free_k = NULL;
    for (int c = 1; c <= ALARM_SUBJECTS; ++c) {
        akey_t *k = &g_key[src][c];
        if (!strcmp(k->subject, subject)) return k;
        if (!free_k && !k->on && !k->listed && !k->origins) free_k = k;
    }
    if (!free_k || what == ALARM_STOP) return NULL;
    memset(free_k, 0, sizeof *free_k);
    snprintf(free_k->subject, sizeof free_k->subject, "%s", subject);
    return free_k;
}

/* ---- the engine's turn ------------------------------------------------------------------ */

static void flush_mail(time_t now, todo_t *todo)
{
    if (!g_mail_n || now - g_mail_first < ALARM_MAIL_GATHER) return;
    if (g_mail_last && now - g_mail_last < g_set.mail_interval) return;
    deferred_t *d = todo_add(todo, D_MAIL);
    if (!d) return;
    if (g_mail_n > 1) snprintf(g_mail_subject, sizeof g_mail_subject, "%d alarms", g_mail_n);
    snprintf(d->a, sizeof d->a, "%s", g_set.mail_to);
    size_t need = strlen(g_mail) + 64;
    d->text = malloc(need);
    if (d->text) snprintf(d->text, need, "Alarms on this recorder:\n\n%s", g_mail);
    g_mail[0] = 0;
    g_mail_n = 0;
    g_mail_last = now;
}

void alarm_process(time_t now)
{
    static input_t in[QUEUE];       /* under g_proc */
    static todo_t  todo;
    pthread_mutex_lock(&g_proc);
    pthread_mutex_lock(&g_qlock);
    int n = g_qn;
    for (int i = 0; i < n; ++i) in[i] = g_q[(g_qhead + i) % QUEUE];
    g_qhead = (g_qhead + n) % QUEUE;
    g_qn = 0;
    pthread_mutex_unlock(&g_qlock);

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < n; ++i) {
        const input_t *x = &in[i];
        akey_t *k = x->subject[0] ? subject_key(x->src, x->subject, x->what) : &g_key[x->src][x->ch + 1];
        if (!k) {
            if (x->what != ALARM_STOP) vg_log("alarm: %s %s: no room for another", alarm_src_keys[x->src], x->subject);
            continue;
        }
        if (x->what == ALARM_START) k->origins |= 1u << x->orig;
        else if (x->what == ALARM_STOP) k->origins &= ~(1u << x->orig);
        else k->pulse_until = x->time + ALARM_PULSE_SECS;
        time_t t = x->time > now ? now : x->time;
        int h = held(k, now);
        if (h && !k->on) {
            k->on = 1;
            start(k, x->src, x->ch, t, x->detail, now, &todo);
        } else if (!h && k->on) {
            k->on = 0;
            stop(k, t, &todo);
        } else if (h && x->detail[0] && !k->e.detail[0]) {
            snprintf(k->e.detail, sizeof k->e.detail, "%s", x->detail);
        }
    }
    int buzz = 0;
    unsigned outs = 0;
    unsigned char cam_outs[CHANNEL_MAX];
    memset(cam_outs, 0, sizeof cam_outs);
    for (int s = 0; s < ALARM_SRC_N; ++s)
        for (int c = 0; c < CH_KEYS; ++c) {
            akey_t *k = &g_key[s][c];
            if (k->on && !held(k, now)) {
                k->on = 0;
                k->pulse_until = 0;
                stop(k, now, &todo);
            }
            if (!k->listed) continue;
            if (k->buzz && !k->e.acked && (k->e.active || k->e.latched) && (!k->buzz_until || now < k->buzz_until))
                buzz = 1;
            if ((k->out || k->cam_out) && !k->e.acked && (k->e.active || k->e.latched) &&
                (!k->out_until || now < k->out_until)) {
                outs |= k->out;
                if (k->e.ch >= 0 && k->e.ch < CHANNEL_MAX) cam_outs[k->e.ch] |= k->cam_out;
            }
            if (k->e.active && k->ftp_clip && k->ftp_told != now) {
                k->ftp_told = now;
                /* the clip's span as it stands: the uploader keeps it open */
                deferred_t *d = todo_add(&todo, D_FTP_CLIP);
                if (d) {
                    d->ch = k->e.ch;
                    d->from = k->e.start;
                    d->until = now + g_set.record_post;
                    snprintf(d->share, sizeof d->share, "%s", g_set.ftp_share);
                }
            }
            for (int ch = 0; k->e.active && ch < CHANNEL_MAX; ++ch)
                if (k->rec_mask & (1ull << ch)) {
                    deferred_t *d = todo_add(&todo, D_RECORD);
                    if (d) {
                        d->ch = ch;
                        d->until = now + g_set.record_post;
                    }
                }
        }
    if (buzz != g_buzz_on) {
        g_buzz_on = buzz;
        deferred_t *d = todo_add(&todo, D_BUZZER);
        if (d) d->on = buzz;
        ++g_gen;
    }
    for (int o = 0; o < ALARM_OUTS_MAX; ++o)
        if ((outs ^ g_out_on) >> o & 1) {
            deferred_t *d = todo_add(&todo, D_OUT);
            if (!d) continue;           /* tried again at the next turn */
            d->n = o;
            d->on = outs >> o & 1;
            g_out_on ^= 1u << o;
            ++g_gen;
        }
    for (int ch = 0; ch < CHANNEL_MAX; ++ch)
        for (int o = 0; cam_outs[ch] != g_cam_out_on[ch] && o < ALARM_OUTS_MAX; ++o)
            if ((cam_outs[ch] ^ g_cam_out_on[ch]) >> o & 1) {
                deferred_t *d = todo_add(&todo, D_CAM_OUT);
                if (!d) break;
                d->ch = ch;
                d->n = o;
                d->on = cam_outs[ch] >> o & 1;
                g_cam_out_on[ch] = (unsigned char)(g_cam_out_on[ch] ^ (1u << o));
                ++g_gen;
            }
    flush_mail(now, &todo);
    pthread_mutex_unlock(&g_lock);
    todo_run(&todo);
    pthread_mutex_unlock(&g_proc);
}

/* ---- readers ----------------------------------------------------------------------------- */

int alarm_list(alarm_entry_t *out, int max)
{
    int n = 0;
    pthread_mutex_lock(&g_lock);
    for (int s = 0; s < ALARM_SRC_N; ++s)
        for (int c = 0; c < CH_KEYS; ++c)
            if (g_key[s][c].listed && n < max) out[n++] = g_key[s][c].e;
    pthread_mutex_unlock(&g_lock);
    /* Oldest first: by id, which grows with each start. */
    for (int i = 1; i < n; ++i)
        for (int j = i; j > 0 && out[j - 1].id > out[j].id; --j) {
            alarm_entry_t t = out[j];
            out[j] = out[j - 1];
            out[j - 1] = t;
        }
    return n;
}

int alarm_ack_by(unsigned id, const char *who) { return alarm_ack_at(id, who, time(NULL)); }

int alarm_ack_at(unsigned id, const char *who, time_t now)
{
    int n = 0;
    pthread_mutex_lock(&g_lock);
    for (int s = 0; s < ALARM_SRC_N; ++s)
        for (int c = 0; c < CH_KEYS; ++c) {
            akey_t *k = &g_key[s][c];
            if (!k->listed || k->e.acked || (id && k->e.id != id)) continue;
            k->e.acked = 1;
            ++n;
            hist_add(k, ALARM_REC_ACK, now, who ? who : "");
            if (!k->e.active) k->listed = 0;
        }
    pthread_mutex_unlock(&g_lock);
    if (n) {
        vg_log("alarm: %d acknowledged%s%s", n, who && who[0] ? " by " : "", who ? who : "");
        /* The buzzer follows now, not at the next turn. */
        pthread_mutex_lock(&g_qlock);
        pthread_cond_signal(&g_qwake);
        pthread_mutex_unlock(&g_qlock);
    }
    return n;
}

int alarm_ack(unsigned id) { return alarm_ack_by(id, ""); }

int alarm_next(uint64_t *cursor, alarm_rec_t *out)
{
    pthread_mutex_lock(&g_lock);
    uint64_t oldest = g_seq > ALARM_HISTORY ? g_seq - ALARM_HISTORY : 0;
    if (*cursor < oldest) *cursor = oldest;
    int have = *cursor < g_seq;
    if (have) *out = g_hist[(*cursor)++ % ALARM_HISTORY];
    pthread_mutex_unlock(&g_lock);
    return have;
}

uint64_t alarm_head(void)
{
    pthread_mutex_lock(&g_lock);
    uint64_t s = g_seq;
    pthread_mutex_unlock(&g_lock);
    return s;
}

unsigned alarm_gen(void)
{
    pthread_mutex_lock(&g_lock);
    unsigned g = g_gen;
    pthread_mutex_unlock(&g_lock);
    return g;
}

int alarm_buzzing(void)
{
    pthread_mutex_lock(&g_lock);
    int b = g_buzz_on;
    pthread_mutex_unlock(&g_lock);
    return b;
}

void alarm_reset(void)
{
    pthread_mutex_lock(&g_proc);
    pthread_mutex_lock(&g_qlock);
    g_qhead = g_qn = 0;
    g_dropped = 0;
    pthread_mutex_unlock(&g_qlock);
    pthread_mutex_lock(&g_lock);
    zero_unwritten(g_key, sizeof g_key);
    memset(g_hist, 0, sizeof g_hist);
    g_seq = 0;
    g_ui_w = g_ui_r = 0;
    g_buzz_on = 0;
    g_out_on = 0;
    memset(g_cam_out_on, 0, sizeof g_cam_out_on);
    g_mail[0] = 0;
    g_mail_n = 0;
    g_mail_first = g_mail_last = 0;
    ++g_gen;
    pthread_mutex_unlock(&g_lock);
    pthread_mutex_unlock(&g_proc);
}

/* ---- the channels' state ----------------------------------------------------------------- */

/* Each channel's last told state, and the system's, for the edges. */
static struct {
    int    told[ALARM_SRC_N][CH_KEYS];
    time_t down_since[CHANNEL_MAX];
    uint64_t slow_lost;                 /* rec_slow: AUs dropped while it is on */
} g_poll;

static void tell(int src, int ch, int on, const char *detail, time_t now)
{
    int *t = &g_poll.told[src][ch + 1];
    if (*t == on) return;
    *t = on;
    alarm_report_at(src, ch, ALARM_ORIG_STATE, on ? ALARM_START : ALARM_STOP, detail, now);
}

void alarm_poll_channels(time_t now)
{
    static const struct { int src; const char *const states[4]; } rec[] = {
        { ALARM_SRC_DISK_FULL, { "disk full" } },
        { ALARM_SRC_REC_FAILED, { "failed" } },
        { ALARM_SRC_DISK_ERROR, { "read-only", "error", "not a disk", "I/O errors" } },
        { ALARM_SRC_NO_DISK, { "waiting for disk", "moved" } },
    };
    char cams[sizeof rec / sizeof rec[0]][64];
    memset(cams, 0, sizeof cams);
    for (int i = 0; i < CHANNEL_MAX; ++i) {
        channel_status_t st;
        channels_status(i, &st);
        int there = st.configured && st.status != CH_DISABLED && st.status != CH_EMPTY;
        int up = there && (st.main_status == CH_LIVE || st.main_status == CH_NO_VIDEO);
        if (!there || up) g_poll.down_since[i] = 0;
        else if (!g_poll.down_since[i]) g_poll.down_since[i] = now;
        int offline = g_poll.down_since[i] && now - g_poll.down_since[i] >= ALARM_OFFLINE_SECS;
        tell(ALARM_SRC_CAMERA_OFFLINE, i, offline, st.main_state, now);
        tell(ALARM_SRC_VIDEO_LOSS, i, there && st.main_status == CH_NO_VIDEO, "no video", now);
        for (size_t r = 0; there && r < sizeof rec / sizeof rec[0]; ++r)
            for (int k = 0; k < 4 && rec[r].states[k]; ++k)
                if (!strcmp(st.rec_state, rec[r].states[k])) {
                    size_t l = strlen(cams[r]);
                    snprintf(cams[r] + l, sizeof cams[r] - l, "%sCAM%d", l ? ", " : "", i + 1);
                }
    }
    /* And each recording target that is away or failing, by its name:
     * its cameras may go on in the other targets of their group. */
    rec_target_status_t *ts = calloc(REC_TARGETS, sizeof *ts);
    int nt = ts ? rec_store_targets(ts, REC_TARGETS) : 0;
    /* Another recorder's disk (a disk moved from another box, mounted for
     * playback only until it is taken over) stays disk_error: nothing is
     * recorded there, which is what that alarm's rules are for. The detail
     * says why first, ahead of the cameras it stops; when and whether it
     * is raised stays as it was (by those cameras), so rules keep working. */
    char foreign[64] = "";
    for (int i = 0; i < nt; ++i) {
        if (!ts[i].foreign) continue;
        size_t l = strlen(foreign);
        snprintf(foreign + l, sizeof foreign - l, "%s%.23s", l ? ", " : "", ts[i].id);
    }
    if (foreign[0] && cams[2][0]) {
        char rest[64];
        snprintf(rest, sizeof rest, "%s", cams[2]);
        snprintf(cams[2], sizeof cams[2], "%.24s: another recorder's; %.16s", foreign, rest);
    }
    for (int i = 0; i < nt; ++i) {
        if (!ts[i].fault) continue;
        size_t r = ts[i].fault == 1 ? 3 : 2;           /* rec[]: no disk, disk error */
        size_t l = strlen(cams[r]);
        snprintf(cams[r] + l, sizeof cams[r] - l, "%s%.23s", l ? ", " : "", ts[i].id);
    }
    /* A target whose disk does not keep up: its queue full, pictures
     * dropped to the next keyframe within the last REC_SLOW_HOLD s. In
     * the alarm log too, with what it cost when it is over. */
    char slow[64] = "";
    uint64_t lost = 0;
    for (int i = 0; i < nt; ++i) {
        if (!rec_target_slow(&ts[i], now)) continue;
        size_t l = strlen(slow);
        snprintf(slow + l, sizeof slow - l, "%s%.23s", l ? ", " : "", ts[i].id);
        lost += ts[i].drop_run;
    }
    free(ts);
    for (size_t r = 0; r < sizeof rec / sizeof rec[0]; ++r) tell(rec[r].src, -1, cams[r][0] != 0, cams[r], now);
    int was = g_poll.told[ALARM_SRC_REC_SLOW][0];
    char detail[80];
    snprintf(detail, sizeof detail, "%s: pictures dropped", slow);
    if (slow[0] && !was) alarmlog_pushf(0, ALARM_REC_SLOW, 1, "%s: the disk does not keep up, pictures dropped", slow);
    if (!slow[0] && was) alarmlog_pushf(0, ALARM_REC_SLOW, 0, "keeps up again; %llu pictures dropped",
                                        (unsigned long long)g_poll.slow_lost);
    if (slow[0]) g_poll.slow_lost = lost;
    tell(ALARM_SRC_REC_SLOW, -1, slow[0] != 0, detail, now);
}

/* ---- the worker -------------------------------------------------------------------------- */

static void on_cam_event(void *user, const cam_event_t *ev)
{
    (void)user;
    int b = __builtin_ctz(ev->type);
    /* The recorder's own detection goes to its own rules (Recorder events);
     * the event is the camera's all the same (recorded, searched, shown). */
    if (ev->source == CAM_EV_SRC_RECORDER) {
        if (ev->type == CH_EV_HUMAN) b = ALARM_SRC_REC_HUMAN;
        else if (ev->type == CH_EV_VEHICLE) b = ALARM_SRC_REC_VEHICLE;
        else if (ev->type == CH_EV_ANIMAL) b = ALARM_SRC_REC_ANIMAL;
        else if (ev->type == CH_EV_FACE) b = ALARM_SRC_REC_FACE;
        else if (ev->type == CH_EV_LOITER) b = ALARM_SRC_REC_LOITER;
        else return;
    }
    alarm_report_at(b, ev->channel, ALARM_ORIG_CAMERA, ev->active ? ALARM_START : ALARM_STOP, ev->detail, ev->time);
}

/* A plate read: an alarm when it is one of alarm_actions.plates. */
static void on_plate(void *user, const plate_t *p)
{
    (void)user;
    /* An unconfirmed plate is the camera's best guess: it can match a
     * listed plate the vehicle does not have. */
    if (p->unconfirmed) return;
    /* A plate the recorder read itself goes to its own rule (Recorder
     * events), every one; listed, to Listed plate's as well. */
    if (p->src == PLATE_SRC_RECORDER)
        alarm_report_at(ALARM_SRC_REC_PLATE, p->ch, ALARM_ORIG_CAMERA, ALARM_PULSE, p->text,
                        (time_t)(p->time_us / 1000000));
    /* the camera's read of it raised Listed plate's already */
    if (p->again) return;
    if (p->src != PLATE_SRC_RECORDER)
        alarm_report_at(ALARM_SRC_PLATE_READ, p->ch, ALARM_ORIG_CAMERA, ALARM_PULSE, p->text,
                        (time_t)(p->time_us / 1000000));
    pthread_mutex_lock(&g_lock);
    int listed = plate_listed(p->text, g_set.plates);
    pthread_mutex_unlock(&g_lock);
    if (listed)
        alarm_report_at(ALARM_SRC_PLATE, p->ch, ALARM_ORIG_CAMERA, ALARM_PULSE, p->text, (time_t)(p->time_us / 1000000));
}

static void *worker(void *arg)
{
    vg_thread_name("alarm");
    (void)arg;
    time_t polled = 0;
    pthread_mutex_lock(&g_qlock);
    while (!g_thread_stop) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 500 * 1000 * 1000;
        if (ts.tv_nsec >= 1000000000) {
            ts.tv_nsec -= 1000000000;
            ++ts.tv_sec;
        }
        if (!g_qn) pthread_cond_timedwait(&g_qwake, &g_qlock, &ts);
        pthread_mutex_unlock(&g_qlock);
        time_t now = time(NULL);
        if (now != polled) {
            alarm_poll_channels(now);
            polled = now;
        }
        alarm_process(now);
        pthread_mutex_lock(&g_qlock);
    }
    pthread_mutex_unlock(&g_qlock);
    return NULL;
}

int alarm_start(void)
{
    if (g_thread_up) return 0;
    g_thread_stop = 0;
    if (pthread_create(&g_thread, NULL, worker, NULL) != 0) return -1;
    g_thread_up = 1;
    g_sub = cam_events_subscribe(on_cam_event, NULL);
    if (g_sub < 0) vg_log("alarm: cannot subscribe to the camera events");
    g_plate_sub = plate_subscribe(on_plate, NULL);
    return 0;
}

void alarm_stop(void)
{
    if (!g_thread_up) return;
    cam_events_unsubscribe(g_sub);
    g_sub = -1;
    plate_unsubscribe(g_plate_sub);
    g_plate_sub = -1;
    pthread_mutex_lock(&g_qlock);
    g_thread_stop = 1;
    pthread_cond_signal(&g_qwake);
    pthread_mutex_unlock(&g_qlock);
    pthread_join(g_thread, NULL);
    g_thread_up = 0;
    /* The buzzer is not left sounding. */
    pthread_mutex_lock(&g_proc);
    if (g_buzz_on && g_ops.buzzer) g_ops.buzzer(g_ops.user, 0);
    g_buzz_on = 0;
    /* nor the alarm outputs on */
    for (int o = 0; o < ALARM_OUTS_MAX; ++o)
        if (g_out_on >> o & 1 && g_ops.alarm_out) g_ops.alarm_out(g_ops.user, o, 0);
    g_out_on = 0;
    for (int ch = 0; ch < CHANNEL_MAX; ++ch)
        for (int o = 0; o < ALARM_OUTS_MAX; ++o)
            if (g_cam_out_on[ch] >> o & 1 && g_ops.camera_out) g_ops.camera_out(g_ops.user, ch, o, 0);
    memset(g_cam_out_on, 0, sizeof g_cam_out_on);
    pthread_mutex_unlock(&g_proc);
}
