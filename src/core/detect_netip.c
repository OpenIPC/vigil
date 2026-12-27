/* SPDX-License-Identifier: GPL-3.0-or-later */
/* detect_netip.c — a camera's detection over Xiongmai NETIP (detect.h):
 * its configuration, read with ConfigGet (1042) and written back whole
 * with ConfigSet (1040) on a connection of its own (netip_ctl.h).
 *
 *   SystemFunction (1360)       AlarmFunction: MotionDetect,
 *                               HumanDection / HumanPedDetection,
 *                               PEAInHumanPed (lines and areas for people)
 *   Detect.MotionDetect         [{"Enable": true, "Level": 1..6,
 *                                 "Region": ["0x003FFFFF", ... a row each],
 *                                 "EventHandler": {...}}, ... a channel each]
 *   Detect.HumanDetection       [{"Enable", "Sensitivity": 1..3,
 *                                 "PedRule": [{"Enable", "RuleType": 0 line,
 *                                   1 area, "RuleLine": {"AlarmDirect",
 *                                   "Pts": {"StartX", "StartY", "StopX",
 *                                   "StopY"}}, "RuleRegion": {"AlarmDirect",
 *                                   "PtsNum", "Pts": [{"X", "Y"}, ...]}}, ...]}]
 *   Detect.FaceDetection        [{"Enable", ...}]
 *   Detect.CarShapeDetection    [{"Enable", ...}]
 *
 * Sources: Xiongmai's "configuration exchange format" V2.0 (1.15
 * MotionDetect: Level 1..6, Region a 32-bit integer per row, a bit per
 * block; 8.1 SystemFunction), OpenIPC python-dvr (get_info/set_info,
 * the Detect path, SystemFunction's AlarmFunction as cameras answer it),
 * and an XM IPC as measured: Region has 18 rows of which 22 columns are
 * honoured (0xFFFFFFFF reads back 0x003FFFFF), the 22 x 18 cells its
 * ONVIF CellLayout has. Which bit is the leftmost block, HumanDetection's
 * Sensitivity range, PedRule's coordinate range (0..8191, as OSD
 * positions are) and AlarmDirect's values (0 both ways, 1 start to stop,
 * 2 back) are what XM configuration dumps show; not measured on a camera.
 *
 * Every object is written back as it was read with only vigil's fields
 * changed (EventHandler, TimeSection and the rest untouched): a sparse
 * write is merged by some firmwares and taken as the whole by others.
 */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "detect.h"
#include "netip_ctl.h"
#include "netip_proto.h"
#include "schema.h"

#define XM_COLS    22
#define XM_COORD   8192
#define XM_LEVELS  6                    /* motion Level 1..6 */
#define XM_HLEVELS 3                    /* HumanDetection Sensitivity 1..3 */

static const char *const CFG[4] = { "Detect.MotionDetect", "Detect.HumanDetection", "Detect.FaceDetection",
                                    "Detect.CarShapeDetection" };

/* ---- the wire --------------------------------------------------------------------------- */

static const cJSON *item(const cJSON *o, const char *k) { return o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL; }

static int num(const cJSON *v, int def)
{
    if (cJSON_IsNumber(v)) return v->valueint;
    if (cJSON_IsString(v)) return (int)strtol(v->valuestring, NULL, 0);
    return def;
}

static int on(const cJSON *v) { return cJSON_IsTrue(v) || (cJSON_IsNumber(v) && v->valueint); }

/* An AlarmFunction flag: 1 yes, 0 no, -1 not said. */
static int flag(const cJSON *fn, const char *k)
{
    const cJSON *v = item(fn, k);
    return v ? on(v) : -1;
}

/* Neither flag says yes and one says no: the camera has not got the kind.
 * OpenIPC's cameras answer Detect.* for kinds they lack ({"Enable": false}),
 * and leave out the flags they do not know. */
static int lacks(const cJSON *fn, const char *a, const char *b)
{
    int x = flag(fn, a), y = flag(fn, b);
    return x != 1 && y != 1 && (x == 0 || y == 0);
}

/* To the nearest both ways: a point read and written back is the camera's
 * own number again. Rounded down, every save moved the areas a unit. */
static int to_coord(int v)
{
    return v <= 0 ? 0 : v >= XM_COORD ? DET_COORD : (int)(((long)v * DET_COORD + XM_COORD / 2) / XM_COORD);
}
static int to_xm(int v)
{
    int u = v <= 0 ? 0 : (int)(((long)v * XM_COORD + DET_COORD / 2) / DET_COORD);
    return u < XM_COORD ? u : XM_COORD - 1;
}

static int level_to_sens(int v, int levels) { return v < 1 ? 0 : v > levels ? 100 : (v - 1) * 100 / (levels - 1); }
static int sens_to_level(int s, int levels) { return 1 + (s * (levels - 1) + 50) / 100; }

static int line_dir(int alarm_direct) { return alarm_direct == 1 ? DET_DIR_AB : alarm_direct == 2 ? DET_DIR_BA : DET_DIR_BOTH; }
static int xm_dir(int dir) { return dir == DET_DIR_AB ? 1 : dir == DET_DIR_BA ? 2 : 0; }

/* A PedRule's line, or its area: 1 when it has one (not all zero). */
static int rule_line(const cJSON *r, det_line_t *l)
{
    const cJSON *rl = item(r, "RuleLine"), *p = item(rl, "Pts");
    if (!p) return 0;
    l->a.x = to_coord(num(item(p, "StartX"), 0));
    l->a.y = to_coord(num(item(p, "StartY"), 0));
    l->b.x = to_coord(num(item(p, "StopX"), 0));
    l->b.y = to_coord(num(item(p, "StopY"), 0));
    l->dir = line_dir(num(item(rl, "AlarmDirect"), 0));
    return l->a.x != l->b.x || l->a.y != l->b.y;
}

static int rule_area(const cJSON *r, det_field_t *f)
{
    const cJSON *rr = item(r, "RuleRegion"), *p = item(rr, "Pts");
    if (!cJSON_IsArray(p)) return 0;
    int n = num(item(rr, "PtsNum"), cJSON_GetArraySize(p)), nz = 0;
    if (n > cJSON_GetArraySize(p)) n = cJSON_GetArraySize(p);
    if (n > DET_PTS_MAX) n = DET_PTS_MAX;
    f->n = 0;
    for (int k = 0; k < n; ++k) {
        const cJSON *q = cJSON_GetArrayItem(p, k);
        f->p[k].x = to_coord(num(item(q, "X"), 0));
        f->p[k].y = to_coord(num(item(q, "Y"), 0));
        nz |= f->p[k].x | f->p[k].y;
        ++f->n;
    }
    return f->n >= 3 && nz;
}

/* The rules' lines and areas, and the slot each is in. The camera has a
 * switch per rule, the recorder one per kind: of a kind that is on, the
 * rules that are off are not in use (cameras come with every slot filled,
 * only the first on) and are left out; of a kind that is off all are
 * listed, for turning it on again, a repeated one once. */
typedef struct { int line[DET_LINES_MAX], field[DET_FIELDS_MAX]; } slots_t;
#define SLOTS_MAX 64                    /* cameras have 8 */

static int same_pts(const det_pt_t *a, const det_pt_t *b, int n)
{
    for (int k = 0; k < n; ++k)
        if (a[k].x != b[k].x || a[k].y != b[k].y) return 0;
    return 1;
}

static int same_line(const det_line_t *a, const det_line_t *b)
{
    return a->dir == b->dir && same_pts(&a->a, &b->a, 1) && same_pts(&a->b, &b->b, 1);
}

static int same_field(const det_field_t *a, const det_field_t *b) { return a->n == b->n && same_pts(a->p, b->p, a->n); }

static void rules_read(const cJSON *rules, det_set_t *s, slots_t *at)
{
    const cJSON *r;
    s->n_lines = s->n_fields = 0;
    s->enabled &= ~(unsigned)(CH_EV_LINE | CH_EV_INTRUSION);
    cJSON_ArrayForEach(r, rules) {
        det_line_t l;
        det_field_t f;
        if (!on(item(r, "Enable"))) continue;
        if (num(item(r, "RuleType"), 0) == 0 ? rule_line(r, &l) : 0) s->enabled |= CH_EV_LINE;
        if (num(item(r, "RuleType"), 0) == 1 ? rule_area(r, &f) : 0) s->enabled |= CH_EV_INTRUSION;
    }
    int slot = -1;
    cJSON_ArrayForEach(r, rules) {
        int type = num(item(r, "RuleType"), 0), en = on(item(r, "Enable")), dup = 0;
        if (++slot >= SLOTS_MAX) break;
        if (type == 0 && s->n_lines < DET_LINES_MAX && (en || !(s->enabled & CH_EV_LINE))) {
            det_line_t *l = &s->lines[s->n_lines];
            if (!rule_line(r, l)) continue;
            for (int i = 0; i < s->n_lines && !en; ++i) dup |= same_line(l, &s->lines[i]);
            if (!dup) at->line[s->n_lines++] = slot;
        } else if (type == 1 && s->n_fields < DET_FIELDS_MAX && (en || !(s->enabled & CH_EV_INTRUSION))) {
            det_field_t *f = &s->fields[s->n_fields];
            if (!rule_area(r, f)) continue;
            for (int i = 0; i < s->n_fields && !en; ++i) dup |= same_field(f, &s->fields[i]);
            if (!dup) at->field[s->n_fields++] = slot;
        }
    }
}

void det_netip_parse(const cJSON *motion, const cJSON *human, const cJSON *face, const cJSON *car,
                     const cJSON *alarm_fn, det_caps_t *caps, det_set_t *s)
{
    memset(caps, 0, sizeof *caps);
    memset(s, 0, sizeof *s);
    for (int k = 0; k < DET_KINDS; ++k) {
        s->sens[k] = -1;
        caps->sens_step[k] = 1;
    }
    if (flag(alarm_fn, "MotionDetect") == 0) motion = NULL;
    if (lacks(alarm_fn, "HumanDection", "HumanPedDetection")) human = NULL;
    if (lacks(alarm_fn, "FaceDetect", "FaceDetection")) face = NULL;
    if (flag(alarm_fn, "CarShapeDetection") == 0) car = NULL;
    if (cJSON_IsObject(motion)) {
        caps->supported |= CH_EV_MOTION;
        if (item(motion, "Enable")) caps->switchable |= CH_EV_MOTION;
        if (on(item(motion, "Enable"))) s->enabled |= CH_EV_MOTION;
        if (item(motion, "Level")) {
            caps->sensitive |= CH_EV_MOTION;
            caps->sens_step[0] = 100 / (XM_LEVELS - 1);
            s->sens[0] = level_to_sens(num(item(motion, "Level"), 3), XM_LEVELS);
        }
        const cJSON *reg = item(motion, "Region");
        if (cJSON_IsArray(reg) && cJSON_GetArraySize(reg) > 0) {
            caps->rows = cJSON_GetArraySize(reg) > DET_GRID_MAX ? DET_GRID_MAX : cJSON_GetArraySize(reg);
            caps->cols = XM_COLS;
            for (int r = 0; r < caps->rows; ++r)
                s->grid[r] = (uint32_t)strtoul(cJSON_IsString(cJSON_GetArrayItem(reg, r))
                                                   ? cJSON_GetArrayItem(reg, r)->valuestring : "0", NULL, 0) &
                             ((1u << XM_COLS) - 1);
        }
    }
    if (cJSON_IsObject(human)) {
        caps->supported |= CH_EV_HUMAN;
        if (item(human, "Enable")) caps->switchable |= CH_EV_HUMAN;
        if (on(item(human, "Enable"))) s->enabled |= CH_EV_HUMAN;
        if (item(human, "Sensitivity")) {
            caps->sensitive |= CH_EV_HUMAN;
            caps->sens_step[1] = 100 / (XM_HLEVELS - 1);
            s->sens[1] = level_to_sens(num(item(human, "Sensitivity"), 2), XM_HLEVELS);
        }
        const cJSON *rules = item(human, "PedRule");
        if (cJSON_IsArray(rules) && cJSON_GetArraySize(rules) > 0 && flag(alarm_fn, "PEAInHumanPed") != 0) {
            int slots = cJSON_GetArraySize(rules);
            caps->supported |= CH_EV_LINE | CH_EV_INTRUSION;
            caps->switchable |= CH_EV_LINE | CH_EV_INTRUSION;
            caps->max_lines = slots < DET_LINES_MAX ? slots : DET_LINES_MAX;
            caps->max_fields = slots < DET_FIELDS_MAX ? slots : DET_FIELDS_MAX;
            caps->line_dir = 1;
            caps->field_pts = DET_PTS_MAX;
            caps->max_shapes = slots;
            slots_t at;
            rules_read(rules, s, &at);
        }
    }
    if (cJSON_IsObject(face)) {
        caps->supported |= CH_EV_FACE;
        if (item(face, "Enable")) caps->switchable |= CH_EV_FACE;
        if (on(item(face, "Enable"))) s->enabled |= CH_EV_FACE;
    }
    if (cJSON_IsObject(car)) {
        caps->supported |= CH_EV_VEHICLE;
        if (item(car, "Enable")) caps->switchable |= CH_EV_VEHICLE;
        if (on(item(car, "Enable"))) s->enabled |= CH_EV_VEHICLE;
    }
}

static void put_bool(cJSON *o, const char *k, int v)
{
    if (!o) return;
    cJSON_DeleteItemFromObjectCaseSensitive(o, k);
    cJSON_AddBoolToObject(o, k, v);
}

static void put_num(cJSON *o, const char *k, int v)
{
    if (!o) return;
    cJSON_DeleteItemFromObjectCaseSensitive(o, k);
    cJSON_AddNumberToObject(o, k, v);
}

/* "Enable", only when it differs. */
static void switch_to(cJSON *o, int v)
{
    if (o && on(item(o, "Enable")) != !!v) put_bool(o, "Enable", v);
}

static cJSON *child(cJSON *o, const char *k)
{
    cJSON *c = cJSON_GetObjectItemCaseSensitive(o, k);
    if (!cJSON_IsObject(c)) {
        cJSON_DeleteItemFromObjectCaseSensitive(o, k);
        c = cJSON_AddObjectToObject(o, k);
    }
    return c;
}

/* PedRule slot `r` as line `l`, area `f`, or neither (both NULL: off, no
 * geometry). What the other kind has in the slot stays: it is not used. */
static void put_rule(cJSON *r, const det_line_t *l, const det_field_t *f, int en)
{
    put_bool(r, "Enable", en && (l || f));
    if (l || f) put_num(r, "RuleType", l ? 0 : 1);
    if (!f) {
        cJSON *rl = child(r, "RuleLine"), *pts = child(rl, "Pts");
        put_num(pts, "StartX", l ? to_xm(l->a.x) : 0);
        put_num(pts, "StartY", l ? to_xm(l->a.y) : 0);
        put_num(pts, "StopX", l ? to_xm(l->b.x) : 0);
        put_num(pts, "StopY", l ? to_xm(l->b.y) : 0);
        if (l) put_num(rl, "AlarmDirect", xm_dir(l->dir));
    }
    if (l) return;
    cJSON *rr = child(r, "RuleRegion");
    cJSON *old = cJSON_GetObjectItemCaseSensitive(rr, "Pts");
    int slots = cJSON_IsArray(old) ? cJSON_GetArraySize(old) : 0;
    int n = f ? f->n : 0;
    if (slots < n) slots = n;
    cJSON *a = cJSON_CreateArray();
    for (int k = 0; k < slots; ++k) {
        cJSON *q = cJSON_CreateObject();
        cJSON_AddNumberToObject(q, "X", k < n ? to_xm(f->p[k].x) : 0);
        cJSON_AddNumberToObject(q, "Y", k < n ? to_xm(f->p[k].y) : 0);
        cJSON_AddItemToArray(a, q);
    }
    cJSON_DeleteItemFromObjectCaseSensitive(rr, "Pts");
    cJSON_AddItemToObject(rr, "Pts", a);
    put_num(rr, "PtsNum", n);
}

/* Lines and areas into the slots they are in; one that is new into a slot
 * of a line or area taken out, then an empty one, and over a rule that is
 * off, which the page does not list, only when there is no other. What is
 * as the camera has it is not written, and rules not listed stay. */
static void rules_apply(cJSON *rules, const det_set_t *s)
{
    det_set_t cur = { 0 };
    slots_t at;
    rules_read(rules, &cur, &at);
    int slots = cJSON_GetArraySize(rules), on_of[3] = { 0, !!(s->enabled & CH_EV_LINE), !!(s->enabled & CH_EV_INTRUSION) };
    if (slots > SLOTS_MAX) slots = SLOTS_MAX;
    /* what a slot is listed as, and what it is to be: 0 nothing, 1 a line, 2 an area */
    char was[SLOTS_MAX] = { 0 }, use[SLOTS_MAX] = { 0 };
    int left[3] = { 0, s->n_lines - cur.n_lines, s->n_fields - cur.n_fields };
    for (int i = 0; i < cur.n_lines; ++i) {
        was[at.line[i]] = 1;
        if (i < s->n_lines) use[at.line[i]] = 1;
    }
    for (int i = 0; i < cur.n_fields; ++i) {
        was[at.field[i]] = 2;
        if (i < s->n_fields) use[at.field[i]] = 2;
    }
    for (int what = 1; what <= 2; ++what)
        for (int pass = 0; pass < 3; ++pass)
            for (int k = 0; k < slots && left[what] > 0; ++k) {
                const cJSON *r = cJSON_GetArrayItem(rules, k);
                det_line_t l;
                det_field_t f;
                int empty = !on(item(r, "Enable")) &&
                            !(num(item(r, "RuleType"), 0) == 0 ? rule_line(r, &l) : rule_area(r, &f));
                if (use[k] || (pass == 0 && !was[k]) || (pass == 1 && !empty)) continue;
                use[k] = (char)what;
                --left[what];
            }
    /* in the slots' order, as they are read */
    int nl = 0, nf = 0;
    for (int k = 0; k < slots; ++k) {
        cJSON *r = cJSON_GetArrayItem(rules, k);
        int type = num(item(r, "RuleType"), 0);
        if (use[k] == 1) {
            const det_line_t *w = &s->lines[nl++];
            det_line_t l;
            if (type == 0 && rule_line(r, &l) && same_line(&l, w)) switch_to(r, on_of[1]);
            else put_rule(r, w, NULL, on_of[1]);
        } else if (use[k] == 2) {
            const det_field_t *w = &s->fields[nf++];
            det_field_t f;
            if (type == 1 && rule_area(r, &f) && same_field(&f, w)) switch_to(r, on_of[2]);
            else put_rule(r, NULL, w, on_of[2]);
        } else if (was[k]) {
            put_rule(r, NULL, NULL, 0);
        }
    }
}

/* Only what differs from the camera's: the rest stays as it wrote it. */
void det_netip_apply(cJSON *motion, cJSON *human, cJSON *face, cJSON *car, const det_caps_t *caps,
                     const det_set_t *s)
{
    if (motion && (caps->switchable & CH_EV_MOTION)) switch_to(motion, !!(s->enabled & CH_EV_MOTION));
    if (motion && (caps->sensitive & CH_EV_MOTION) && s->sens[0] >= 0 &&
        s->sens[0] != level_to_sens(num(item(motion, "Level"), 3), XM_LEVELS))
        put_num(motion, "Level", sens_to_level(s->sens[0], XM_LEVELS));
    if (motion && caps->cols > 0 && caps->rows > 0) {
        cJSON *reg = cJSON_GetObjectItemCaseSensitive(motion, "Region");
        int n = cJSON_IsArray(reg) ? cJSON_GetArraySize(reg) : 0;
        for (int r = 0; r < n && r < caps->rows; ++r) {
            char v[16];
            const cJSON *q = cJSON_GetArrayItem(reg, r);
            uint32_t was = cJSON_IsString(q) ? (uint32_t)strtoul(q->valuestring, NULL, 0) : 0, all = (1u << XM_COLS) - 1;
            if (cJSON_IsString(q) && ((was ^ s->grid[r]) & all) == 0) continue;
            snprintf(v, sizeof v, "0x%08X", (unsigned)((was & ~all) | (s->grid[r] & all)));
            cJSON_ReplaceItemInArray(reg, r, cJSON_CreateString(v));
        }
    }
    if (human && (caps->switchable & CH_EV_HUMAN)) switch_to(human, !!(s->enabled & CH_EV_HUMAN));
    if (human && (caps->sensitive & CH_EV_HUMAN) && s->sens[1] >= 0 &&
        s->sens[1] != level_to_sens(num(item(human, "Sensitivity"), 2), XM_HLEVELS))
        put_num(human, "Sensitivity", sens_to_level(s->sens[1], XM_HLEVELS));
    cJSON *rules = human ? cJSON_GetObjectItemCaseSensitive(human, "PedRule") : NULL;
    if (cJSON_IsArray(rules) && (caps->max_lines > 0 || caps->max_fields > 0)) rules_apply(rules, s);
    if (face && (caps->switchable & CH_EV_FACE)) switch_to(face, !!(s->enabled & CH_EV_FACE));
    if (car && (caps->switchable & CH_EV_VEHICLE)) switch_to(car, !!(s->enabled & CH_EV_VEHICLE));
}

/* ---- what the camera does itself on motion ------------------------------------------------ */

void det_netip_parse_alarm(const cJSON *motion, const cJSON *human, const cJSON *other_fn, const cJSON *voices,
                           det_caps_t *caps, det_set_t *s)
{
    /* Every camera has the handler's fields, and TipEnable true: only its
     * abilities say whether there is a speaker or a lamp behind them. */
    const cJSON *h = item(motion, "EventHandler"), *v;
    if (item(h, "VoiceEnable") && flag(other_fn, "SupportAlarmVoiceTips") == 1) {
        caps->siren = 1;
        s->alarm.siren = on(item(h, "VoiceEnable"));
        s->alarm.sound = num(item(h, "VoiceType"), 0);
        if (item(h, "VoiceTipInterval") && flag(other_fn, "SupportAlarmVoiceTipInterval") == 1) {
            caps->repeat = 1;
            s->alarm.repeat = num(item(h, "VoiceTipInterval"), 0);
        }
        if (item(h, "VoiceType")) cJSON_ArrayForEach(v, item(voices, "VoiceTip")) {
            const cJSON *t = item(v, "VoiceText");
            if (caps->n_sounds >= DET_SOUNDS || !cJSON_IsString(t)) continue;
            det_sound_t *d = &caps->sounds[caps->n_sounds];
            d->id = num(item(v, "VoiceEnum"), -1);
            schema_clean_text(t->valuestring, d->name, sizeof d->name);
            for (size_t l = strlen(d->name); l && d->name[l - 1] == ' ';) d->name[--l] = 0;
            if (d->id >= 0 && d->name[0]) ++caps->n_sounds;
        }
    }
    if (item(h, "TipEnable") && flag(other_fn, "SupportAlarmLinkLight") == 1) {
        caps->light = 1;
        s->alarm.light = on(item(h, "TipEnable"));
    }
    /* A camera that follows nobody (no rules) answers the field too. */
    if (item(human, "ShowTrack") && cJSON_GetArraySize(item(human, "PedRule")) > 0) {
        caps->traces = 1;
        s->alarm.traces = on(item(human, "ShowTrack"));
    }
}

/* true/false or 0/1, as the camera has it. */
static void put_flag(cJSON *o, const char *k, int v)
{
    if (cJSON_IsNumber(item(o, k))) put_num(o, k, v);
    else put_bool(o, k, v);
}

void det_netip_apply_alarm(cJSON *motion, cJSON *human, const det_caps_t *caps, const det_alarm_t *cur,
                           const det_alarm_t *want)
{
    cJSON *h = motion ? cJSON_GetObjectItemCaseSensitive(motion, "EventHandler") : NULL;
    if (h && caps->siren && cur->siren != want->siren) put_flag(h, "VoiceEnable", want->siren);
    if (h && caps->siren && cur->sound != want->sound) put_num(h, "VoiceType", want->sound);
    if (h && caps->repeat && cur->repeat != want->repeat) put_num(h, "VoiceTipInterval", want->repeat);
    if (h && caps->light && cur->light != want->light) put_flag(h, "TipEnable", want->light);
    if (human && caps->traces && cur->traces != want->traces) put_flag(human, "ShowTrack", want->traces);
}

/* ---- the backend ---------------------------------------------------------------------- */

typedef struct {
    netip_ctl_t c;
    cJSON      *cfg[4];                 /* as read, the whole arrays */
    cJSON      *alarm_fn;               /* SystemFunction */
} raw_t;

static void raw_free(raw_t *r)
{
    for (int i = 0; i < 4; ++i) cJSON_Delete(r->cfg[i]);
    cJSON_Delete(r->alarm_fn);
    netip_ctl_close(&r->c);
}

/* This channel's object in a configuration (an array, a channel each, or
 * the object itself). */
static cJSON *of_channel(cJSON *v, int ch)
{
    if (cJSON_IsArray(v)) return cJSON_GetArrayItem(v, ch);
    return cJSON_IsObject(v) ? v : NULL;
}

static int raw_read(raw_t *r, const det_camera_t *cam, const volatile int *quit, char *err, size_t cap)
{
    memset(r, 0, sizeof *r);
    if (netip_ctl_init(&r->c, &cam->addr, quit, err, cap) < 0) return -1;
    netip_ask_t q[5] = { { .id = NETIP_ABILITY_GET, .name = "SystemFunction" } };
    for (int i = 0; i < 4; ++i) q[1 + i] = (netip_ask_t){ .id = NETIP_CONFIG_GET, .name = CFG[i] };
    if (netip_ctl_ask(&r->c, q, 5, err, cap) < 0) return -1;
    int any = 0, lost = 0;
    char e[160];
    for (int i = 0; i < 5; ++i) {
        /* one that does not take them together: by itself */
        if (q[i].got == NETIP_ASK_NOT && !lost) {
            q[i].v = netip_ctl_get(&r->c, q[i].id, q[i].name, &q[i].ret, e, sizeof e);
            if (q[i].ret < 0 && r->c.fd < 0) {
                snprintf(err, cap, "%s", e);
                lost = 1;
            }
        }
        if (i) r->cfg[i - 1] = q[i].v;
        else r->alarm_fn = q[i].v;
        if (i) any |= of_channel(q[i].v, r->c.channel) != NULL;
    }
    if (lost) return -1;
    if (!any) {
        snprintf(err, cap, "the camera has no detection settings over NETIP (no Detect configuration)");
        return 1;
    }
    return 0;
}

static int nread(const det_camera_t *cam, int ch, const volatile int *quit, det_caps_t *caps, det_set_t *set,
                 char *err, size_t cap)
{
    (void)ch;
    raw_t r;
    int rc = raw_read(&r, cam, quit, err, cap);
    if (rc == 0) {
        int c = r.c.channel;
        det_netip_parse(of_channel(r.cfg[0], c), of_channel(r.cfg[1], c), of_channel(r.cfg[2], c),
                        of_channel(r.cfg[3], c), cJSON_GetObjectItemCaseSensitive(r.alarm_fn, "AlarmFunction"), caps,
                        set);
        if (!caps->supported) {             /* settings answered, every kind denied: nothing to show */
            err[0] = 0;
            raw_free(&r);
            return 1;
        }
        const cJSON *fn = cJSON_GetObjectItemCaseSensitive(r.alarm_fn, "OtherFunction");
        cJSON *voices = NULL;
        if (flag(fn, "SupportAlarmVoiceTips") == 1 && flag(fn, "SupportAlarmVoiceTipsType") == 1) {
            int ret;
            char e[160];
            voices = netip_ctl_get(&r.c, NETIP_CONFIG_GET, "Ability.VoiceTipType", &ret, e, sizeof e);
        }
        det_netip_parse_alarm(of_channel(r.cfg[0], c), of_channel(r.cfg[1], c), fn, voices, caps, set);
        cJSON_Delete(voices);
    }
    raw_free(&r);
    return rc;
}

static int nwrite(const det_camera_t *cam, int ch, const volatile int *quit, const det_set_t *want, char *err,
                  size_t cap)
{
    (void)ch;
    raw_t r;
    int rc = raw_read(&r, cam, quit, err, cap);
    if (rc != 0) {
        raw_free(&r);
        return rc;
    }
    int c = r.c.channel;
    cJSON *o[4];
    for (int i = 0; i < 4; ++i) o[i] = of_channel(r.cfg[i], c);
    det_caps_t caps;
    det_set_t cur;
    det_netip_parse(o[0], o[1], o[2], o[3], cJSON_GetObjectItemCaseSensitive(r.alarm_fn, "AlarmFunction"), &caps,
                    &cur);
    det_netip_parse_alarm(o[0], o[1], cJSON_GetObjectItemCaseSensitive(r.alarm_fn, "OtherFunction"), NULL, &caps, &cur);
    const cJSON *rules = o[1] ? cJSON_GetObjectItemCaseSensitive(o[1], "PedRule") : NULL;
    int slots = cJSON_IsArray(rules) ? cJSON_GetArraySize(rules) : 0;
    if ((caps.max_lines || caps.max_fields) && want->n_lines + want->n_fields > slots) {
        snprintf(err, cap, "the camera has %d rules for lines and fields together", slots);
        raw_free(&r);
        return -1;
    }
    /* Copies, so that only what changed is sent. */
    cJSON *before[4];
    for (int i = 0; i < 4; ++i) before[i] = o[i] ? cJSON_Duplicate(o[i], 1) : NULL;
    det_netip_apply(o[0], o[1], o[2], o[3], &caps, want);
    det_netip_apply_alarm(o[0], o[1], &caps, &cur.alarm, &want->alarm);
    rc = 0;
    for (int i = 0; i < 4 && rc == 0; ++i) {
        if (!o[i] || cJSON_Compare(before[i], o[i], 1)) continue;
        int ret = netip_ctl_set(&r.c, CFG[i], r.cfg[i], err, cap);
        if (ret != 100 && ret != 603) rc = -1;
    }
    for (int i = 0; i < 4; ++i) cJSON_Delete(before[i]);
    raw_free(&r);
    return rc;
}

const det_ops_t det_netip_ops = { nread, nwrite };
