/* SPDX-License-Identifier: GPL-3.0-or-later */
/* recdet_cfg.c — what the recorder's detection is set to look for
 * (recdet.h): the kinds from Recorder events' rules, and cameras[].rec_detect
 * kept in step with them, and the settings' words. Pure: no platform, no
 * thread, so the unit tests and the configuration store use it alone. */
#include "recdet.h"

#include <stdio.h>
#include <string.h>

#include "yolo.h"

static const char *const k_rates[RECDET_RATES] = { "off", "low", "normal", "high" };

int recdet_rate_of(const char *s)
{
    for (int r = 0; s && r < RECDET_RATES; ++r)
        if (!strcmp(s, k_rates[r])) return r;
    return s && !strcmp(s, "motion") ? RECDET_NORMAL : RECDET_OFF;
}

int recdet_rate_looks(int r)
{
    static const int looks[RECDET_RATES] = { 0, 1, 4, 8 };
    return r >= 0 && r < RECDET_RATES ? looks[r] : 0;
}

int recdet_min_score(const char *s)
{
    /* the network's class scores: below 30 it guesses, above 60 it misses far
     * and partly hidden ones (measured on COCO's people with nvtnpu-models'
     * yolov8n) */
    if (s && !strcmp(s, "low")) return 60;
    if (s && !strcmp(s, "high")) return 30;
    return 45;
}

int recdet_face_min_score(const char *s)
{
    /* the face network's score: nvtnpu-models checks its int8 build against
     * FP32 at 0.6 (its model's "uncertain" band is 0.6..0.9); below 0.5 it
     * finds faces in ears and collars on these crops */
    if (s && !strcmp(s, "low")) return 75;
    if (s && !strcmp(s, "high")) return 50;
    return 60;
}

unsigned recdet_ignore_mask(const char *list)
{
    unsigned m = 0;
    char name[24];
    for (const char *p = list; p && *p;) {
        size_t n = strcspn(p, ",");
        if (n < sizeof name) {
            memcpy(name, p, n);
            name[n] = 0;
            int ci = yolo_class_of(name);
            if (ci >= 0) m |= 1u << ci;
        }
        p += n + (p[n] == ',');
    }
    return m;
}

int recdet_class_reported(unsigned ignore, const char *label)
{
    int ci = yolo_class_of(label);
    return ci < 0 || !(ignore >> ci & 1);
}

void recdet_ignore_text(unsigned mask, char *out, size_t cap)
{
    if (!cap) return;
    out[0] = 0;
    for (int i = 0; i < YOLO_CLASSES; ++i) {
        if (!(mask >> i & 1)) continue;
        size_t l = strlen(out);
        snprintf(out + l, cap - l, "%s%s", l ? "," : "", yolo_classes[i].name);
    }
}

/* The classes reported as `kind`, a bit per index. */
static unsigned classes_of(unsigned kind)
{
    unsigned m = 0;
    for (int i = 0; i < YOLO_CLASSES; ++i)
        if (yolo_classes[i].kind == kind) m |= 1u << i;
    return m;
}

int recdet_ignore_check(const char *v, char *msg, size_t cap)
{
    char name[24];
    unsigned m = 0;
    for (const char *p = v; p && *p;) {
        size_t n = strcspn(p, ",");
        if (n >= sizeof name) n = sizeof name - 1;
        memcpy(name, p, n);
        name[n] = 0;
        int ci = yolo_class_of(name);
        if (ci < 0 || classes_of(yolo_classes[ci].kind) == 1u << ci) {
            /* the ones there are, from the table */
            char list[96] = "";
            for (int i = 0; i < YOLO_CLASSES; ++i)
                if (classes_of(yolo_classes[i].kind) != 1u << i) {
                    size_t l = strlen(list);
                    snprintf(list + l, sizeof list - l, "%s%s", l ? ", " : "", yolo_classes[i].name);
                }
            snprintf(msg, cap, "'%s' is not a class to leave out (%s)", name, list);
            return -1;
        }
        m |= 1u << ci;
        p += strcspn(p, ",");
        p += *p == ',';
    }
    for (int i = 0; i < YOLO_CLASSES; ++i) {
        unsigned k = classes_of(yolo_classes[i].kind);
        if ((m & k) == k) {
            snprintf(msg, cap, "every class of a kind left out: switch the kind off instead");
            return -1;
        }
    }
    return 0;
}

/* The rules' sources and the events they stand for, in the switches' order. */
static const struct {
    const char *src;
    unsigned    ev;
} k_kinds[] = {
    { "rec_human", CH_EV_HUMAN },
    { "rec_vehicle", CH_EV_VEHICLE },
    { "rec_animal", CH_EV_ANIMAL },
    { "rec_face", CH_EV_FACE },     /* a second stage on the people found: looks for them too */
    { "rec_plate", RECDET_KIND_PLATE }, /* its vehicles' plates: their main stream decoded */
    { "rec_loiter", CH_EV_LOITER }, /* people and vehicles tracked, not reported (loiter.h) */
};
#define N_KINDS (int)(sizeof k_kinds / sizeof k_kinds[0])
#define N_FIRST 3                   /* the kinds there were before faces: what "as it did" means */

/* The rule in force for (src, camera ch): the camera's own, else every
 * camera's (alarm.c's rule_for); -1 none. */
static int in_force(const vigil_config_t *c, const char *src, int ch, int *own)
{
    int all = -1;
    *own = 0;
    for (int i = 0; i < c->n_alarm_rules; ++i) {
        const config_alarm_rule_t *r = &c->alarm_rule[i];
        if (strcmp(r->source, src)) continue;
        if (r->camera == ch + 1) {
            *own = 1;
            return i;
        }
        if (r->camera == 0 && all < 0) all = i;
    }
    return all;
}

unsigned recdet_kinds(const vigil_config_t *c, int ch)
{
    unsigned k = 0;
    for (int t = 0; c && t < N_KINDS; ++t) {
        int own, i = in_force(c, k_kinds[t].src, ch, &own);
        if (i >= 0 && c->alarm_rule[i].enabled) k |= k_kinds[t].ev;
    }
    return k;
}

/* A new rule with the schema's defaults (alarm_rules' rows). */
static void rule_defaults(config_alarm_rule_t *r)
{
    memset(r, 0, sizeof *r);
    const schema_section_t *sec = schema_section(&config_schema, "alarm_rules");
    if (sec) schema_fields_default(sec, r);
}

/* Does the rule do anything when it goes off (alarm.c's actions)? */
static int rule_acts(const config_alarm_rule_t *r)
{
    return r->popup || r->toast || r->buzzer || r->record || r->record_cameras || r->snapshot || r->mail ||
           r->center || r->telegram || r->hook[0] || r->ptz_camera || r->alarm_out || r->camera_out || r->ftp ||
           r->tour;
}

/* What switching kind `t` on or off for camera ch takes: 0 nothing, 1 a
 * rule of its own made, -1 not done here: a rule of its own that is off
 * and has actions. The rate is the cameras' to write and a file loaded is
 * no one's choice; arming what a rule does is the alarm rules' (system)
 * alone, so neither switches such a rule on. */
static int kind_need(const vigil_config_t *c, int t, int ch, int on)
{
    int own, i = in_force(c, k_kinds[t].src, ch, &own);
    if (i >= 0 ? !c->alarm_rule[i].enabled == !on : !on) return 0;
    if (on && own && rule_acts(&c->alarm_rule[i])) return -1;
    return i < 0 || !own;
}

/* Kind `t` on or off for camera ch (kind_need said it can be): its own
 * rule, made from the one in force when that does nothing more than it
 * did, else (switched on where there was none, or from an every-camera
 * rule that is off with actions) a rule that does nothing but list it, as
 * the event was before. */
static void kind_set(vigil_config_t *c, int t, int ch, int on)
{
    int own, i = in_force(c, k_kinds[t].src, ch, &own);
    if (i >= 0 ? !c->alarm_rule[i].enabled == !on : !on) return;
    if (i < 0 || !own) {
        config_alarm_rule_t *r = &c->alarm_rule[c->n_alarm_rules];
        if (i >= 0 && !(on && rule_acts(&c->alarm_rule[i]))) {
            *r = c->alarm_rule[i];
        } else {
            rule_defaults(r);
            snprintf(r->source, sizeof r->source, "%s", k_kinds[t].src);
            r->toast = 0;
        }
        r->camera = ch + 1;
        i = c->n_alarm_rules++;
    }
    c->alarm_rule[i].enabled = on;
}

/* The first n kinds on or off for camera ch, all of them or none: 0, -1
 * no room for their rules, -2 a rule of its own with actions in the way
 * (kind_need). A part done would leave some kinds on, and recdet would
 * look for only those instead of all three. */
static int kinds_set(vigil_config_t *c, int ch, int on, int n)
{
    int rows = 0;
    for (int t = 0; t < n; ++t) {
        int k = kind_need(c, t, ch, on);
        if (k < 0) return -2;
        rows += k;
    }
    if (c->n_alarm_rules + rows > ALARM_RULES_MAX) return -1;
    for (int t = 0; t < n; ++t) kind_set(c, t, ch, on);
    return 0;
}

static void note_add(char *note, size_t cap, int ch, const char *what)
{
    if (!note || !cap) return;
    size_t l = strlen(note);
    if (l < cap) snprintf(note + l, cap - l, "%sCAM%d %s", l ? "; " : "", ch + 1, what);
}

int recdet_sync(const vigil_config_t *old, vigil_config_t *nc, char *note, size_t cap)
{
    if (note && cap) note[0] = 0;
    int changed = 0;
    for (int ch = 0; ch < nc->n_cameras && ch < CHANNEL_MAX; ++ch) {
        config_camera_t *k = &nc->cameras[ch];
        if (!strcmp(k->rec_detect, "motion")) {
            /* what it is read as (recdet_rate_of), written so */
            snprintf(k->rec_detect, sizeof k->rec_detect, "normal");
            if (k->addr.protocol[0]) note_add(note, cap, ch, "looks at normal: \"with motion\" is what normal does now");
            ++changed;
        }
        if (!k->addr.protocol[0]) continue;
        unsigned kn = recdet_kinds(nc, ch);
        int rn = recdet_rate_of(k->rec_detect);
        int had = old && ch < old->n_cameras && old->cameras[ch].addr.protocol[0];
        unsigned ko = had ? recdet_kinds(old, ch) : 0;
        int ro = had ? recdet_rate_of(old->cameras[ch].rec_detect) : RECDET_OFF;
        if (kn && rn == RECDET_OFF) {
            /* Looking turned off with the kinds left as they were (or a
             * file from before the kinds were switches, whose camera did
             * not look): the kinds go off with it. Else a kind just
             * switched on: the camera starts looking. */
            if (!old || (ro != RECDET_OFF && ko == kn)) {
                if (kinds_set(nc, ch, 0, N_KINDS) < 0) {
                    /* no room for its own rules: it does not look (the
                     * rate is off), its switches stay as they are */
                    note_add(note, cap, ch, "not looked at; no room for alarm rules to switch its kinds off");
                    continue;
                }
                note_add(note, cap, ch, "not looked at: its switches off");
            } else if (ro == RECDET_OFF && ko == kn) {
                continue;               /* so already (no room above): as it was */
            } else {
                snprintf(k->rec_detect, sizeof k->rec_detect, "normal");
                note_add(note, cap, ch, "looked at, normal: a kind switched on");
            }
            ++changed;
        } else if (!kn && rn != RECDET_OFF) {
            /* The last kind switched off: not looked at. Else looking set
             * (or a file from before) with no kind on: all three, as it
             * looked for before the kinds were switches. */
            if (old && ko) {
                snprintf(k->rec_detect, sizeof k->rec_detect, "off");
                note_add(note, cap, ch, "not looked at: no kind switched on");
            } else {
                int rc = kinds_set(nc, ch, 1, N_FIRST);
                if (rc < 0) {
                    /* recdet looks for all three still (none on), and
                     * nothing a rule does is armed by it */
                    note_add(note, cap, ch, rc == -1 ? "looks for all three; no room for their alarm rules"
                                                     : "looks for all three; its rules that are off stay off");
                    continue;
                }
                note_add(note, cap, ch, "looks for people, vehicles and animals, as it did");
            }
            ++changed;
        }
    }
    return changed;
}
