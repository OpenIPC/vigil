/* SPDX-License-Identifier: GPL-3.0-or-later */
/* config_mode.c — the recorder's Mode in the configuration (config_mode.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config_mode.h"

#include "analog.h"
#include "cJSON.h"
#include "view_tiles.h"

static int capture_cams(const vigil_config_t *c)
{
    int n = 0;
    for (int i = 0; i < c->n_cameras && i < CHANNEL_MAX; ++i) n += cam_is(&c->cameras[i].addr, "capture");
    return n;
}

int config_mode_row(const vigil_config_t *c, const hal_mode_budget_t *b, unsigned mem_mb, chmode_row_t *row,
                    char *why, size_t cap)
{
    if (why && cap) why[0] = 0;
    if (c->mode.ip >= 0) {
        chmode_row_t r = { c->mode.analog, chmode_fmt_parse(c->mode.analog_format), c->mode.ip,
                           chmode_fmt_parse(c->mode.ip_format) };
        /* a saved mode keeps running past the measured hybrid limits
         * (they decide what is offered and applied, not what was) */
        hal_mode_budget_t kept = *b;
        kept.hy_slots = 0;
        kept.hy_scl_px_s = 0;
        if (chmode_check(&kept, &r, mem_mb, CHANNEL_MAX, why, cap) == 0) {
            *row = r;
            return 1;
        }
        *row = chmode_default(b, capture_cams(c), CHANNEL_MAX);
        return -1;
    }
    *row = chmode_default(b, capture_cams(c), CHANNEL_MAX);
    return 0;
}

void config_mode_set(config_mode_t *m, const chmode_row_t *row)
{
    /* settings of their own, not the row's */
    int auto_split = m->auto_split;
    char res[sizeof m->max_res], disp[sizeof m->display];
    memcpy(res, m->max_res, sizeof res);
    memcpy(disp, m->display, sizeof disp);
    int play_n = m->play_n;
    memset(m, 0, sizeof *m);
    m->auto_split = auto_split;
    memcpy(m->max_res, res, sizeof res);
    memcpy(m->display, disp, sizeof disp);
    m->play_n = play_n;
    m->analog = row->analog;
    snprintf(m->analog_format, sizeof m->analog_format, "%s", row->analog ? chmode_fmt_key(row->afmt) : "");
    m->ip = row->ip;
    snprintf(m->ip_format, sizeof m->ip_format, "%s", row->ip ? chmode_fmt_key(row->ipfmt) : "");
}

static void kinds(const vigil_config_t *c, int *kind, int *input)
{
    for (int i = 0; i < CHANNEL_MAX; ++i) {
        const cam_addr_t *a = &c->cameras[i].addr;
        int has = i < c->n_cameras && a->protocol[0];
        kind[i] = !has ? CHMODE_SLOT_EMPTY : cam_is(a, "capture") ? CHMODE_SLOT_ANALOG : CHMODE_SLOT_IP;
        input[i] = kind[i] == CHMODE_SLOT_ANALOG ? a->channel : -1;
    }
}

int config_mode_plan(const vigil_config_t *c, const chmode_row_t *cur, const chmode_row_t *row, chmode_plan_t *p)
{
    int kind[CHANNEL_MAX], input[CHANNEL_MAX];
    kinds(c, kind, input);
    int n = c->n_cameras < CHANNEL_MAX ? c->n_cameras : CHANNEL_MAX;
    return chmode_renumber(kind, input, n, cur->analog, row, p);
}

/* A camera as an item of the cameras section has it by default. */
static void camera_defaults(config_camera_t *cam)
{
    memset(cam, 0, sizeof *cam);
    const schema_section_t *sec = schema_section(&config_schema, "cameras");
    if (sec) schema_fields_default(sec, cam);
}

/* A channel mask through `map` (old 0-based -> new, -1 gone). */
static uint64_t remap_mask(uint64_t m, const int *map)
{
    uint64_t o = 0;
    for (int k = 0; k < CHANNEL_MAX; ++k)
        if (m >> k & 1 && map[k] >= 0) o |= 1ull << map[k];
    return o;
}

/* "1,3,5" through `map` (old 0-based -> new, -1 gone), sorted. */
static void remap_list(char *s, size_t cap, const int *map)
{
    if (!strcmp(s, "all")) return;
    uint64_t bits = config_channels_bits(s), out = 0;
    for (int c = 0; c < CHANNEL_MAX; ++c)
        if (bits >> c & 1 && map[c] >= 0) out |= 1ull << map[c];
    size_t n = 0;
    s[0] = 0;
    for (int c = 0; c < CHANNEL_MAX && n < cap; ++c)
        if (out >> c & 1) n += (size_t)snprintf(s + n, cap - n, "%s%d", n ? "," : "", c + 1);
}

/* Everything that names a channel follows it: `map` old 0-based -> new,
 * -1 gone (its schedules and alarm rules go too). */
static void remap_refs(vigil_config_t *c, const int *map)
{
    int ns = 0;
    for (int i = 0; i < c->n_schedules; ++i) {
        int k = c->schedule[i].camera - 1;
        if (k < 0 || k >= CHANNEL_MAX || map[k] < 0) continue;
        c->schedule[ns] = c->schedule[i];
        c->schedule[ns++].camera = map[k] + 1;
    }
    c->n_schedules = ns;
    remap_list(c->ai_feed.cameras, sizeof c->ai_feed.cameras, map);
    for (int i = 0; i < c->n_quotas; ++i) remap_list(c->quota[i].cameras, sizeof c->quota[i].cameras, map);
    for (int i = 0; i < c->n_rec_groups; ++i) {
        config_rec_group_t *g = &c->rec_group[i];
        remap_list(g->cameras, sizeof g->cameras, map);
        remap_list(g->sub, sizeof g->sub, map);
        remap_list(g->snap, sizeof g->snap, map);
    }
    for (int i = 0; i < c->n_nas; ++i) {
        remap_list(c->nas[i].video_cams, sizeof c->nas[i].video_cams, map);
        remap_list(c->nas[i].snap_cams, sizeof c->nas[i].snap_cams, map);
    }
    for (int i = 0; i < c->n_views; ++i) {
        view_tile_t t[VIEW_TILES_MAX];
        char msg[80];
        int n = view_tiles_parse(c->views[i].tiles, t, msg, sizeof msg);
        for (int k = 0; k < n; ++k)
            if (t[k].cam) t[k].cam = (unsigned char)(map[t[k].cam - 1] + 1);     /* gone: the next in order */
        if (n > 0) view_tiles_text(t, n, c->views[i].tiles, sizeof c->views[i].tiles);
    }
    int nr = 0;
    for (int i = 0; i < c->n_alarm_rules; ++i) {
        config_alarm_rule_t *r = &c->alarm_rule[i];
        int k = r->camera - 1;
        if (r->camera > 0 && (k >= CHANNEL_MAX || map[k] < 0)) continue;
        if (r->camera > 0) r->camera = map[k] + 1;
        r->record_cameras = remap_mask(r->record_cameras, map);
        r->tour = remap_mask(r->tour, map);
        int pk = r->ptz_camera - 1;
        r->ptz_camera = pk >= 0 && pk < CHANNEL_MAX && map[pk] >= 0 ? map[pk] + 1 : 0;
        c->alarm_rule[nr++] = *r;
    }
    c->n_alarm_rules = nr;
}

int config_mode_apply(vigil_config_t *c, const chmode_row_t *row, const chmode_plan_t *p)
{
    if (chmode_row_channels(row) > CHANNEL_MAX) return -1;
    int oid[CHANNEL_MAX], kind[CHANNEL_MAX], input[CHANNEL_MAX];
    config_rec_ids(c, oid);
    kinds(c, kind, input);
    config_camera_t *old = malloc(sizeof c->cameras);
    if (!old) return -1;
    memcpy(old, c->cameras, sizeof c->cameras);
    int n_old = c->n_cameras < CHANNEL_MAX ? c->n_cameras : CHANNEL_MAX;

    /* map[old] = new slot, or -1. A channel set up ahead of its camera
     * (empty) keeps its number when that is still an empty IP channel. */
    int map[CHANNEL_MAX], taken[CHANNEL_MAX] = { 0 };
    for (int i = 0; i < CHANNEL_MAX; ++i) map[i] = i < n_old ? p->new_of_old[i] : -1;
    for (int i = 0; i < CHANNEL_MAX; ++i)
        if (map[i] >= 0) taken[map[i]] = 1;
    for (int i = 0; i < CHANNEL_MAX; ++i)
        if (kind[i] == CHMODE_SLOT_EMPTY && i >= row->analog && i < chmode_row_channels(row) && !taken[i]) {
            map[i] = i;
            taken[i] = 1;
        }

    /* The store numbers: moved cameras keep theirs; a new analog input
     * gets one no camera had (nor one taken off before), so it does not
     * inherit anyone's video; the numbers of the cameras taken off are
     * retired, so that their recordings stay no channel's. */
    uint64_t retired = config_channels_bits(c->mode.rec_retired);
    int used[CHANNEL_MAX + 1] = { 0 }, nid[CHANNEL_MAX] = { 0 };
    for (int i = 0; i < CHANNEL_MAX; ++i)
        if (map[i] >= 0 && oid[i] > 0) {
            nid[map[i]] = oid[i];
            used[oid[i]] = 2;
        }
    for (int i = 0; i < n_old; ++i)
        if (kind[i] != CHMODE_SLOT_EMPTY && oid[i] > 0 && !used[oid[i]]) {
            used[oid[i]] = 1;
            retired |= 1ull << (oid[i] - 1);
        }
    for (int r = 1; r <= CHANNEL_MAX; ++r)
        if (retired >> (r - 1) & 1 && !used[r]) used[r] = 1;

    memset(c->cameras, 0, sizeof c->cameras);
    int n = 0;
    for (int i = 0; i < n_old; ++i) {
        int to = map[i];
        if (to < 0 || kind[i] == CHMODE_SLOT_EMPTY) continue;
        c->cameras[to] = old[i];
        if (to + 1 > n) n = to + 1;
    }
    for (int k = 0; k < row->analog; ++k) {
        config_camera_t *cam = &c->cameras[k];
        if (p->from_analog[k] < 0) {
            camera_defaults(cam);
            snprintf(cam->addr.protocol, sizeof cam->addr.protocol, "capture");
            cam->enabled = 1;
            int r = 1;
            while (r <= CHANNEL_MAX && used[r]) ++r;
            if (r > CHANNEL_MAX)
                for (r = 1; r <= CHANNEL_MAX && used[r] == 2; ++r) {}
            nid[k] = r <= CHANNEL_MAX ? r : 0;
            if (r <= CHANNEL_MAX) used[r] = 2;
        }
        cam->addr.channel = k;
        if (k + 1 > n) n = k + 1;
    }
    for (int k = 0; k < n; ++k)
        if (c->cameras[k].addr.protocol[0]) {
            c->cameras[k].rec_id = nid[k];
            if (nid[k] > 0) retired &= ~(1ull << (nid[k] - 1));
        }
    c->n_cameras = n;
    free(old);

    /* Everything that names a channel follows it. */
    remap_refs(c, map);
    config_mode_set(&c->mode, row);
    config_channels_list(retired, c->mode.rec_retired, sizeof c->mode.rec_retired);
    return 0;
}

int config_chan_analog(const vigil_config_t *c, const chmode_row_t *row, int ch)
{
    if (ch < 0 || ch >= CHANNEL_MAX) return 0;
    const cam_addr_t *a = &c->cameras[ch].addr;
    if (ch < c->n_cameras && a->protocol[0]) return cam_is(a, "capture");
    return ch < row->analog;
}

int config_chan_no(const vigil_config_t *c, const chmode_row_t *row, int ch)
{
    int analog = config_chan_analog(c, row, ch), no = 1;
    for (int i = 0; i < ch && i < CHANNEL_MAX; ++i) no += config_chan_analog(c, row, i) == analog;
    return no;
}

int config_chan_input(const vigil_config_t *c, const chmode_row_t *row, int ch)
{
    if (ch < 0 || ch >= CHANNEL_MAX) return -1;
    const cam_addr_t *a = &c->cameras[ch].addr;
    if (ch < c->n_cameras && a->protocol[0]) return cam_is(a, "capture") ? (int)a->channel : -1;
    return ch < row->analog ? ch : -1;
}

unsigned config_chan_caps(const vigil_config_t *c, const chmode_row_t *row, int ch)
{
    int analog = config_chan_analog(c, row, ch);
    unsigned caps = chmode_caps(analog);
    if (analog) {
        unsigned a = analog_caps(config_chan_input(c, row, ch));
        if (a & HAL_ANALOG_COAX) caps |= CHMODE_CAP_COAX;
        if (a & HAL_ANALOG_PICTURE) caps |= CHMODE_CAP_PICTURE;
        if (analog_signal_caps(config_chan_input(c, row, ch))) caps |= CHMODE_CAP_SIGNAL;
    }
    return caps;
}

int config_analog_sub(const vigil_config_t *c)
{
    for (int i = 0; i < c->n_cameras && i < CHANNEL_MAX; ++i)
        if (cam_is(&c->cameras[i].addr, "capture") && strcmp(c->cameras[i].record_sub, "stop") != 0) return 1;
    return 0;
}

/* Entries k from c->n_cameras up to `to`: empty slots, every field at its
 * default (the file's {"protocol": ""}), so one moved into the list is a
 * valid entry. 0, or -1. */
static int empty_slots(vigil_config_t *c, int to)
{
    if (to <= c->n_cameras) return 0;
    vigil_config_t *t = malloc(sizeof *t);
    cJSON *j = cJSON_Parse("[{\"protocol\": \"\"}]");
    schema_errors_t e = { 0 };
    int ok = t && j;
    if (ok) {
        config_defaults(t);
        ok = schema_section_from_json(&config_schema, schema_section(&config_schema, "cameras"), j, t, 1, &e) == 0 &&
             t->n_cameras == 1;
    }
    for (int k = c->n_cameras; ok && k < to; ++k) c->cameras[k] = t->cameras[0];
    if (ok) c->n_cameras = to;
    cJSON_Delete(j);
    free(t);
    return ok ? 0 : -1;
}

/* Channel k is an analog input's: its capture camera, or empty below the
 * mode's analog inputs. */
static int analog_slot(const vigil_config_t *c, int k, int analog)
{
    const cam_addr_t *a = &c->cameras[k].addr;
    if (k < c->n_cameras && a->protocol[0]) return cam_is(a, "capture");
    return k < analog;
}

int config_reorder_channels(vigil_config_t *c, const int *order, int n, int analog)
{
    if (!order || n < 1 || n > CHANNEL_MAX) return CONFIG_REORDER_EORDER;
    char used[CHANNEL_MAX] = { 0 };
    for (int i = 0; i < n; ++i) {
        int o = order[i];
        if (o < 0 || o >= n || used[o]) return CONFIG_REORDER_EORDER;
        used[o] = 1;
    }
    /* An analog input's place is the Mode's: it stays, and no other
     * camera takes it. */
    for (int i = 0; i < n; ++i)
        if (order[i] != i && (analog_slot(c, i, analog) || analog_slot(c, order[i], analog)))
            return CONFIG_REORDER_EANALOG;
    int oid[CHANNEL_MAX];
    config_rec_ids(c, oid);
    config_camera_t *was = malloc(sizeof *was * (size_t)n);
    if (!was) return CONFIG_REORDER_ENOMEM;
    if (empty_slots(c, n) < 0) {
        free(was);
        return CONFIG_REORDER_ENOMEM;
    }
    memcpy(was, c->cameras, sizeof *was * (size_t)n);
    int map[CHANNEL_MAX];
    for (int i = 0; i < CHANNEL_MAX; ++i) map[i] = i;
    for (int i = 0; i < n; ++i) {
        int o = order[i];
        c->cameras[i] = was[o];
        c->cameras[i].rec_id = c->cameras[i].addr.protocol[0] && oid[o] > 0 ? oid[o] : 0;
        map[o] = i;
    }
    free(was);
    while (c->n_cameras > 0 && !c->cameras[c->n_cameras - 1].addr.protocol[0]) --c->n_cameras;
    remap_refs(c, map);
    return 0;
}

int config_swap_channels(vigil_config_t *c, int a, int b)
{
    if (a < 0 || b < 0 || a >= CHANNEL_MAX || b >= CHANNEL_MAX || a == b) return -1;
    if (!strcmp(c->cameras[a].addr.protocol, "capture") || !strcmp(c->cameras[b].addr.protocol, "capture")) return -1;
    int top = (a > b ? a : b) + 1;
    if (top > c->n_cameras && !c->cameras[a].addr.protocol[0] && !c->cameras[b].addr.protocol[0]) return -1;
    /* The recordings go with the camera: each keeps its store number. */
    int oid[CHANNEL_MAX];
    config_rec_ids(c, oid);
    if (empty_slots(c, top) < 0) return -1;
    config_camera_t t = c->cameras[a];
    c->cameras[a] = c->cameras[b];
    c->cameras[b] = t;
    c->cameras[a].rec_id = c->cameras[a].addr.protocol[0] && oid[b] > 0 ? oid[b] : 0;
    c->cameras[b].rec_id = c->cameras[b].addr.protocol[0] && oid[a] > 0 ? oid[a] : 0;
    while (c->n_cameras > 0 && !c->cameras[c->n_cameras - 1].addr.protocol[0]) --c->n_cameras;
    int map[CHANNEL_MAX];
    for (int i = 0; i < CHANNEL_MAX; ++i) map[i] = i;
    map[a] = b;
    map[b] = a;
    remap_refs(c, map);
    return 0;
}
