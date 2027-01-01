/* SPDX-License-Identifier: GPL-3.0-or-later */
/* config.c — the configuration file and store (see config.h). */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <pthread.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/stat.h>

#include "ai_push.h"
#include "cJSON.h"
#include "config.h"
#include "config_mode.h"
#include "rtmp_proto.h"
#include "rec_store.h"
#include "recdet.h"
#include "log.h"
#include "logs.h"
#include "schema_yaml.h"
#include "secret.h"
#include "vg_random.h"
#include "vg_thread.h"

/* far above any real configuration: the alarm rules at their most (a rule of
 * their own for every camera and kind, each with a week drawn) are some 400 KiB */
#define FILE_MAX (1024u << 10)

void config_defaults(vigil_config_t *c)
{
    memset(c, 0, sizeof *c);
    schema_defaults(&config_schema, c);
}

static int has_cam(const vigil_config_t *c, int i) { return i < c->n_cameras && c->cameras[i].addr.protocol[0]; }

void config_channels_list(uint64_t bits, char *s, size_t cap)
{
    size_t n = 0;
    if (cap) s[0] = 0;
    for (int k = 0; k < CHANNEL_MAX && n < cap; ++k)
        if (bits >> k & 1) n += (size_t)snprintf(s + n, cap - n, "%s%d", n ? "," : "", k + 1);
}

void config_rec_ids(const vigil_config_t *c, int ids[CHANNEL_MAX])
{
    uint64_t retired = config_channels_bits(c->mode.rec_retired);
    int held[CHANNEL_MAX + 1] = { 0 };
    for (int i = 0; i < CHANNEL_MAX; ++i) ids[i] = 0;
    /* The cameras first: those with a number keep it... */
    for (int i = 0; i < CHANNEL_MAX; ++i) {
        int r = has_cam(c, i) ? c->cameras[i].rec_id : 0;
        if (r >= 1 && r <= CHANNEL_MAX && !held[r]) {
            ids[i] = r;
            held[r] = 1;
        }
    }
    /* ...the others take their channel's... */
    for (int i = 0; i < CHANNEL_MAX; ++i)
        if (has_cam(c, i) && !ids[i] && !held[i + 1] && !(retired >> i & 1)) {
            ids[i] = i + 1;
            held[i + 1] = 1;
        }
    /* ...or a free one, a retired one (its recordings before) only when
     * nothing else is left. */
    for (int i = 0; i < CHANNEL_MAX; ++i) {
        if (!has_cam(c, i) || ids[i]) continue;
        int r = 1;
        while (r <= CHANNEL_MAX && (held[r] || retired >> (r - 1) & 1)) ++r;
        if (r > CHANNEL_MAX)
            for (r = 1; r <= CHANNEL_MAX && held[r]; ++r) {}
        ids[i] = r;
        held[r] = 1;
    }
    /* A channel without a camera: its own number, or none. */
    for (int i = 0; i < CHANNEL_MAX; ++i)
        if (!has_cam(c, i)) ids[i] = !held[i + 1] && !(retired >> i & 1) ? i + 1 : -1;
}

void config_rec_retire(const vigil_config_t *old, vigil_config_t *nc)
{
    int oid[CHANNEL_MAX], nid[CHANNEL_MAX];
    config_rec_ids(old, oid);
    config_rec_ids(nc, nid);
    uint64_t now = 0, gone = 0;
    for (int i = 0; i < CHANNEL_MAX; ++i)
        if (has_cam(nc, i) && nid[i] > 0) now |= 1ull << (nid[i] - 1);
    for (int i = 0; i < CHANNEL_MAX; ++i)
        if (has_cam(old, i) && oid[i] > 0 && oid[i] != i + 1) gone |= 1ull << (oid[i] - 1);
    uint64_t r = config_channels_bits(nc->mode.rec_retired) | (gone & ~now);
    config_channels_list(r, nc->mode.rec_retired, sizeof nc->mode.rec_retired);
}

void config_trim(vigil_config_t *c)
{
    while (c->n_cameras > 0 && !c->cameras[c->n_cameras - 1].addr.protocol[0]) --c->n_cameras;
    /* Once a Mode has moved a camera, every camera's number in the store
     * is written down: a camera added later to a channel whose own number
     * another one has gets a free one, and keeps it. A retired number a
     * camera has again is no longer retired. */
    int any = c->mode.rec_retired[0] != 0, ids[CHANNEL_MAX];
    for (int i = 0; i < c->n_cameras; ++i) any |= c->cameras[i].rec_id != 0;
    if (!any) return;
    config_rec_ids(c, ids);
    uint64_t held = 0;
    for (int i = 0; i < c->n_cameras; ++i)
        if (c->cameras[i].addr.protocol[0]) {
            c->cameras[i].rec_id = ids[i];
            held |= 1ull << (ids[i] - 1);
        }
    config_channels_list(config_channels_bits(c->mode.rec_retired) & ~held, c->mode.rec_retired,
                         sizeof c->mode.rec_retired);
}

unsigned config_ai_push(const char *mode, const char *protocol)
{
    if (!protocol || strcmp(protocol, "netip") || !mode || !strcmp(mode, "off")) return 0;
    if (!strcmp(mode, "plates")) return AI_SUB_PLATE;
    if (!strcmp(mode, "people")) return AI_SUB_HUMAN;
    if (!strcmp(mode, "faces")) return AI_SUB_FACE;
    return AI_SUB_PLATE | AI_SUB_HUMAN | AI_SUB_FACE;       /* all, auto */
}

void config_to_channels(const vigil_config_t *c, channels_config_t *cc)
{
    memset(cc, 0, sizeof *cc);
    cc->n = c->n_cameras;
    for (int i = 0; i < c->n_cameras && i < CHANNEL_MAX; ++i) {
        /* No protocol is an empty slot: cameras are in tile order, so a
         * camera can sit at channel 7 with nothing at 3 to 6. One whose
         * address is incomplete (an older file's URL that did not read)
         * shows as switched off until it is set. */
        const cam_addr_t *a = &c->cameras[i].addr;
        int has = a->protocol[0] != 0;
        cc->cams[i] = has && c->cameras[i].enabled && cam_addr_set(a) ? a : NULL;
        cc->disabled[i] = has && !cc->cams[i];
        cc->names[i] = c->cameras[i].name;
        int m = ch_events_mode(c->cameras[i].events);
        cc->events[i] = m < 0 ? CH_EVENTS_AUTO : (ch_events_mode_t)m;
        cc->record_sub[i] = strcmp(c->cameras[i].record_sub, "stop") != 0;
        cc->ai_push[i] = (unsigned char)config_ai_push(c->cameras[i].ai_push, a->protocol);
        cc->audio_off[i] = !strcmp(c->cameras[i].audio, "off");
        cc->time_sync[i] = !strcmp(c->cameras[i].time_sync, "on");
        const char *md = c->cameras[i].metadata;
        int rtsp = cam_is(a, "rtsp");
        cc->metadata[i] = rtsp && (!strcmp(md, "on") || (strcmp(md, "off") && (cc->events[i] == CH_EVENTS_AUTO ||
                                                                                cc->events[i] == CH_EVENTS_ONVIF)));
    }
    /* The cameras record into the store: record.path, or record_targets
     * without it (local inputs record into record.path only). */
    cc->rec_dir = c->record.path[0] ? c->record.path : c->n_rec_targets ? "" : NULL;
    cc->stop_when_full = !strcmp(c->record.on_full, "stop");
    /* A local input's files are its own (seg_writer.h), not counted
     * together with the others': each channel of a quota gets an equal
     * part of its size, so that together they stay within it. */
    uint64_t taken = 0;
    for (int i = 0; i < c->n_quotas; ++i) {
        uint64_t m = config_channels_bits(c->quota[i].cameras) & ~taken;
        taken |= m;
        int n = 0;
        for (int k = 0; k < CHANNEL_MAX; ++k) n += m >> k & 1;
        for (int k = 0; n && k < CHANNEL_MAX; ++k) {
            if (!(m >> k & 1)) continue;
            cc->quota_bytes[k] = (uint64_t)c->quota[i].max_gb * 1000000000ull / (uint64_t)n;
            cc->quota_age[k] = (time_t)c->quota[i].max_days * 86400;
        }
    }
    cc->seg_secs = c->record.segment;
    cc->keep = c->record.keep;
    cc->allow_rootfs = c->record.allow_rootfs;
}

/* record_targets and record_groups as the store takes them. The groups:
 * the record targets' in the order they first appear (so the first
 * record target's group is group 0, where a camera of no group records),
 * then the others named. */
static int group_index(rec_store_cfg_t *rc, const char *name)
{
    const char *n = name[0] ? name : "main";
    for (int i = 0; i < rc->n_groups; ++i)
        if (!strcmp(rc->groups[i].name, n)) return i;
    if (rc->n_groups >= REC_GROUPS) return 0;
    snprintf(rc->groups[rc->n_groups].name, sizeof rc->groups[0].name, "%s", n);
    rc->groups[rc->n_groups].cams = rc->groups[rc->n_groups].sub = 0;
    return rc->n_groups++;
}

/* Channel bits (bit c: CAMc+1) as the store's numbers' bits. */
static uint64_t bits_to_store(uint64_t chans, const int ids[CHANNEL_MAX])
{
    uint64_t m = 0;
    for (int c = 0; c < CHANNEL_MAX && c < REC_CAMS; ++c)
        if (chans >> c & 1 && ids[c] > 0) m |= 1ull << (ids[c] - 1);
    return m;
}

static uint64_t cams_of(const char *s) { return config_channels_bits(s) & ((1ull << REC_CAMS) - 1); }

static void config_rec_targets(const vigil_config_t *c, rec_store_cfg_t *rc)
{
    if (!c->n_rec_targets) return;              /* record.path: the store's one target */
    for (int pass = 0; pass < 2; ++pass)
        for (int i = 0; i < c->n_rec_targets; ++i) {
            const config_rec_target_t *t = &c->rec_target[i];
            int record = strcmp(t->role, "redundant") && strcmp(t->role, "read-only");
            if (pass == !record) group_index(rc, t->group);
        }
    for (int i = 0; i < c->n_rec_groups; ++i) {
        int g = group_index(rc, c->rec_group[i].name);
        rc->groups[g].cams |= cams_of(c->rec_group[i].cameras);
        rc->groups[g].sub |= cams_of(c->rec_group[i].sub);
    }
    for (int i = 0; i < c->n_rec_targets && rc->n_targets < REC_TARGETS; ++i) {
        const config_rec_target_t *t = &c->rec_target[i];
        rec_target_cfg_t *o = &rc->targets[rc->n_targets++];
        snprintf(o->id, sizeof o->id, "%s", t->id);
        snprintf(o->disk, sizeof o->disk, "%s", t->disk);
        snprintf(o->dir, sizeof o->dir, "%s", t->dir);
        snprintf(o->path, sizeof o->path, "%s", t->disk[0] ? "" : t->path);
        o->role = !strcmp(t->role, "redundant") ? REC_ROLE_REDUNDANT
                : !strcmp(t->role, "read-only") ? REC_ROLE_READONLY : REC_ROLE_RECORD;
        o->group = group_index(rc, t->group);
        o->size_bytes = (uint64_t)(t->size_gb > 0 ? t->size_gb : 0) * 1000000000ull;
        uint64_t mb = o->size_bytes >> 20;
        o->size_mb = mb > 0xffffffffu ? 0xffffffffu : (unsigned)mb;
    }
}

void config_to_store(const vigil_config_t *c, rec_store_cfg_t *rc)
{
    memset(rc, 0, sizeof *rc);
    snprintf(rc->pool.path, sizeof rc->pool.path, "%s", c->record.path);
    rc->allow_rootfs = c->record.allow_rootfs;
    rc->pool.chunk_mb = (unsigned)c->record.chunk_mb;
    rc->pool.pool_mb = (unsigned)c->record.pool_mb;
    rc->pool.fragment_s = (unsigned)c->record.fragment_s;
    rc->pool.flush_s = (unsigned)c->record.flush_s;
    rc->pool.index_save_s = (unsigned)c->record.index_save_s;
    rc->pre_s = c->record.pre_s > 0 ? (unsigned)c->record.pre_s : 0;
    if (!strcmp(c->record.block, "size")) rc->seg_bytes = c->record.block_mb > 0 ? (uint64_t)c->record.block_mb << 20 : 0;
    else rc->seg_s = c->record.block_min > 0 ? (unsigned)c->record.block_min * 60 : 0;
    rc->pool.stop_when_full = !strcmp(c->record.on_full, "stop");
    snprintf(rc->pool.snap_path, sizeof rc->pool.snap_path, "%s", c->snapshot.path);
    /* Snapshots kept on a disk group's disks (snap_where.h): every pool
     * leaves their room, as with snapshot.path empty. */
    for (int i = 0; i < c->n_rec_groups; ++i)
        if (config_channels_bits(c->rec_group[i].snap)) rc->pool.snap_path[0] = 0;
    rc->pool.snap_mb = c->snapshot.max_mb > 0 ? (unsigned)c->snapshot.max_mb : 0;
    rc->pool.images_pct = c->record.images_pct > 0 ? (unsigned)c->record.images_pct : 0;
    /* A channel in two quotas (a file written by hand): the first has it. */
    uint64_t taken = 0;
    for (int i = 0; i < c->n_quotas && i < REC_QUOTAS; ++i) {
        rec_quota_t *q = &rc->pool.quota[i];
        q->cams = cams_of(c->quota[i].cameras) & ~taken;
        taken |= q->cams;
        q->bytes[0] = (uint64_t)c->quota[i].max_gb * 1000000000ull;
        q->age[0] = (time_t)c->quota[i].max_days * 86400;
        q->bytes[1] = (uint64_t)c->quota[i].sub_max_gb * 1000000000ull;
        q->age[1] = (time_t)c->quota[i].sub_max_days * 86400;
    }
    rc->pool.sub_share = c->record.sub_share > 0 ? (unsigned)c->record.sub_share : 0;
    config_rec_targets(c, rc);
    /* The store counts its cameras by their numbers there (rec_ids.h). */
    int ids[CHANNEL_MAX];
    config_rec_ids(c, ids);
    for (int i = 0; i < REC_CAMS && i < CHANNEL_MAX; ++i) rc->ids[i] = ids[i];
    for (int i = 0; i < REC_QUOTAS; ++i) rc->pool.quota[i].cams = bits_to_store(rc->pool.quota[i].cams, ids);
    for (int i = 0; i < rc->n_groups; ++i) {
        rc->groups[i].cams = bits_to_store(rc->groups[i].cams, ids);
        rc->groups[i].sub = bits_to_store(rc->groups[i].sub, ids);
    }
}

const char *const config_sched_events[SCHED_EV_KINDS] = { "continuous", "motion", "alarm", "ai", "pos" };

int config_sched_week(const config_sched_t *s)
{
    return !strcmp(s->kind, "snapshot") ? REC_SCHED_SNAP : REC_SCHED_RECORD;
}

unsigned config_sched_bits(const config_sched_t *s, int d, int slot)
{
    if (d < 0 || d > 6 || slot < 0 || slot >= CONFIG_DAY_SLOTS) return 0;
    char l = config_sched_letter(s->day[d], slot);
    if (l == '-') return 0;
    /* An older entry: M was what the camera detected, motion or what it
     * recognised, and an alarm rule's record action. */
    if (!s->event[0]) return l == 'M' ? SCHED_EV_MOTION | SCHED_EV_AI | SCHED_EV_ALARM : SCHED_EV_CONT;
    for (int k = 0; k < SCHED_EV_KINDS; ++k)
        if (!strcmp(s->event, config_sched_events[k])) return 1u << k;
    return 0;
}

int config_to_schedule(const vigil_config_t *c, int which, rec_week_t weeks[CHANNEL_MAX])
{
    memset(weeks, 0, sizeof(rec_week_t) * CHANNEL_MAX);
    for (int i = 0; i < c->n_schedules; ++i) {
        const config_sched_t *s = &c->schedule[i];
        int k = s->camera - 1;
        if (k < 0 || k >= CHANNEL_MAX || config_sched_week(s) != which) continue;
        weeks[k].set = 1;
        for (int d = 0; d < 7; ++d)
            for (int h = 0; h < CONFIG_DAY_SLOTS; ++h) weeks[k].slot[d][h] |= (unsigned char)config_sched_bits(s, d, h);
    }
    return CHANNEL_MAX;
}

static unsigned char rec_mode_of(const char *v, unsigned char def)
{
    return !strcmp(v, "auto") ? REC_MODE_AUTO : !strcmp(v, "manual") ? REC_MODE_MANUAL
                                              : !strcmp(v, "stop")   ? REC_MODE_STOP
                                                                     : def;
}

int config_to_rec_modes(const vigil_config_t *c, rec_mode_t modes[CHANNEL_MAX])
{
    for (int i = 0; i < CHANNEL_MAX; ++i) {
        modes[i] = (rec_mode_t){ REC_MODE_AUTO, REC_MODE_STOP, 1 };
        if (i >= c->n_cameras) continue;
        const config_camera_t *cam = &c->cameras[i];
        modes[i].main = rec_mode_of(cam->record_main, REC_MODE_AUTO);
        modes[i].sub = rec_mode_of(cam->record_sub, REC_MODE_STOP);
        modes[i].snap = strcmp(cam->snapshots, "off") != 0;
    }
    return CHANNEL_MAX;
}

/* ---- files ---------------------------------------------------------------------- */

/* `text` holds `len` bytes and a NUL after them. Anything but white space
 * after the document is an error, not ignored. */
static cJSON *parse_json(const char *text, size_t len, schema_errors_t *errs)
{
    const char *end = NULL;
    cJSON *doc = cJSON_ParseWithLengthOpts(text, len + 1, &end, 1);
    if (!doc) schema_error(errs, "", "not valid JSON (at byte %ld)", end ? (long)(end - text) : 0L);
    return doc;
}

config_format_t config_format(const char *path)
{
    size_t n = strlen(path);
    return n >= 5 && !strcmp(path + n - 5, ".json") ? CONFIG_JSON : CONFIG_YAML;
}

/* ---- the passwords in the file (docs/security.md) -------------------------------------
 * In memory every password is itself (the channels connect with it, the
 * API hides it); in the file each is sealed (secret.h), the field's path
 * its additional data: a camera's `password: "enc:v1:..."`. (A camera URL
 * of a version 1 file kept its shape, only the password in it sealed:
 * "rtsp://admin:enc:v1:...@10.0.0.2/stream"; opened when it is read.) */

/* A sealed value that did not open (no key, another key). Its field in
 * memory is unknown ("", or the URL without a password); the file keeps
 * the sealed text as it was, so that saving other settings does not turn
 * it into no password, and putting the old key back brings it back. Once
 * the field holds anything else (a password set again, another URL), that
 * is sealed instead. */
typedef struct kept {
    struct kept *next;
    char        aad[128];           /* the field */
    char       *mem;                /* its value in memory */
    char       *file;               /* its value in the file */
    int         used;               /* written back by the last save */
} kept_t;

typedef struct {
    int plain;                      /* passwords found in the clear (an older file, a hand edit) */
    int lost;                       /* sealed ones that did not open */
    int upgraded;                   /* an older file's document, upgraded (upgrade_doc) */
    secret_rc_t why;                /* the first failure */
    kept_t *kept;                   /* opening: those that did not open; sealing: those to keep */
    config_secret_fn fn;            /* instead of sealing or opening: an export's (config_export_text) */
    void *ctx;
} seal_stats_t;

/* The sealed values of the store's file that did not open (config_init). */
static pthread_mutex_t g_kept_lock = PTHREAD_MUTEX_INITIALIZER;
static kept_t         *g_kept;

static void kept_free(kept_t *k)
{
    while (k) {
        kept_t *next = k->next;
        free(k->mem);
        free(k->file);
        free(k);
        k = next;
    }
}

/* The password of a URL's credentials: [*b, *e) (the same span
 * schema_redact_url hides). 0 when the URL has one, non-empty. */
static int url_password(const char *url, size_t *b, size_t *e)
{
    const char *auth = strstr(url, "://");
    if (!auth) return -1;
    auth += 3;
    const char *at = strrchr(auth, '@');
    const char *colon = at ? memchr(auth, ':', (size_t)(at - auth)) : NULL;
    if (!colon || colon + 1 == at) return -1;
    *b = (size_t)(colon + 1 - url);
    *e = (size_t)(at - url);
    return 0;
}

/* Sealing: a field that still holds what a sealed value that did not
 * open left in memory gets that sealed value back. 1 when it did. */
static int keep_field(cJSON *v, const char *aad, seal_stats_t *st)
{
    for (kept_t *k = st->kept; k; k = k->next) {
        if (strcmp(k->aad, aad) != 0) continue;
        if (!cJSON_IsString(v) || strcmp(v->valuestring, k->mem) != 0) return 0;
        if (!cJSON_SetValuestring(v, k->file)) return -1;
        k->used = 1;
        return 1;
    }
    return 0;
}

/* One secret field's value in `o`, sealed (`seal`) or opened in place.
 * -1 (`st->why`) when sealing fails, or there is no memory for an opened
 * value: a field is never left in the clear when it should be sealed, or
 * sealed when it should be in the clear. */
static int seal_field(cJSON *o, const schema_field_t *f, const char *aad, int seal, seal_stats_t *st)
{
    cJSON *v = cJSON_GetObjectItemCaseSensitive(o, f->key);
    if (seal && st->kept && !st->fn) {
        int k = keep_field(v, aad, st);
        if (k) {
            if (k < 0) st->why = SECRET_ENOMEM;
            return k < 0 ? -1 : 0;
        }
    }
    if (!cJSON_IsString(v) || !v->valuestring[0]) return 0;
    const char *s = v->valuestring;
    size_t b = 0, e = strlen(s);
    if (f->secret == SCHEMA_SECRET_URL && url_password(s, &b, &e) < 0) return 0;
    size_t plen = e - b, cap = SECRET_SEALED_SIZE(plen) + 1;
    char *part = malloc(plen + 1), *res = malloc(cap > plen + 1 ? cap : plen + 1);
    char *text = NULL;
    kept_t *k = NULL;
    int rc = 0;
    if (!part || !res) {
        st->why = SECRET_ENOMEM;
        rc = -1;
        goto out;
    }
    memcpy(part, s + b, plen);
    part[plen] = 0;
    res[0] = 0;
    if (st->fn) {
        if (st->fn(st->ctx, aad, part, res, cap) < 0) {
            st->why = SECRET_EAUTH;
            rc = -1;
            goto out;
        }
    } else if (seal) {
        /* Even one that looks sealed: it is opened once, and is itself again. */
        secret_rc_t r = secret_seal(aad, part, res, cap);
        if (r != SECRET_OK) {
            st->why = r;
            rc = -1;
            goto out;
        }
    } else if (secret_is_sealed(part)) {
        secret_rc_t r = secret_open(aad, part, res, plen + 1);
        if (r != SECRET_OK) {
            vg_log("%s: the stored password cannot be read (%s); set it again", aad + 7, secret_strerror(r));
            if (!st->lost++) st->why = r;
            res[0] = 0;
            k = calloc(1, sizeof *k);
            if (!k || !(k->file = strdup(s))) {
                st->why = SECRET_ENOMEM;
                rc = -1;
                goto out;
            }
            snprintf(k->aad, sizeof k->aad, "%s", aad);
        }
    } else {
        ++st->plain;
        goto out;
    }
    /* A URL whose password did not open loses the ':' with it. */
    size_t rl = strlen(res), lead = b - (!res[0] && f->secret == SCHEMA_SECRET_URL);
    text = malloc(lead + rl + strlen(s + e) + 1);
    if (text) {
        memcpy(text, s, lead);
        memcpy(text + lead, res, rl);
        strcpy(text + lead + rl, s + e);
    }
    if (!text || (k && !(k->mem = strdup(text))) || !cJSON_SetValuestring(v, text)) {
        st->why = SECRET_ENOMEM;
        rc = -1;
        goto out;
    }
    if (k) {
        k->next = st->kept;
        st->kept = k;
        k = NULL;
    }
out:
    kept_free(k);
    if (part) secret_wipe(part, plen);
    if (res) secret_wipe(res, strlen(res));
    if (text) secret_wipe(text, strlen(text));
    free(part);
    free(res);
    free(text);
    return rc;
}

/* Every secret field of the configuration document `doc`. An array
 * section that is one object is an older file's (nas, "Older files"):
 * its password was sealed under the object's path. */
static int seal_doc(cJSON *doc, int seal, seal_stats_t *st)
{
    for (int i = 0; i < config_schema.n_sections; ++i) {
        const schema_section_t *sec = &config_schema.sections[i];
        cJSON *so = cJSON_GetObjectItemCaseSensitive(doc, sec->key);
        int list = sec->is_array && !cJSON_IsObject(so), k = 0;
        for (cJSON *o = list ? (cJSON_IsArray(so) ? so->child : NULL) : so; o; o = list ? o->next : NULL, ++k) {
            if (!cJSON_IsObject(o)) continue;
            for (int j = 0; j < sec->n_fields; ++j) {
                const schema_field_t *f = &sec->fields[j];
                if (!f->secret) continue;
                char aad[128];
                if (list) snprintf(aad, sizeof aad, "config:%s[%d].%s", sec->key, k, f->key);
                else snprintf(aad, sizeof aad, "config:%s.%s", sec->key, f->key);
                if (seal_field(o, f, aad, seal, st) < 0) return -1;
            }
        }
    }
    return 0;
}

/* ---- older files ---------------------------------------------------------------------
 * Until shares were a list, `nas:` was one object (type none, cifs or
 * nfs) mounted at /mnt/nas itself. Read now, such an object becomes the
 * list's one share, named "nas" (mounted at /mnt/nas/nas), NFS at version
 * 3 as it was, SMB without a user as the guest; none, an empty list. The
 * recording paths under /mnt/nas move with it to /mnt/nas/nas, so that
 * recording goes on where it was. Done to the document as read, its
 * password already opened (seal_doc), before it is typed. */

static const char *doc_str(const cJSON *o, const char *k)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsString(v) ? v->valuestring : "";
}

static void note_add(char *note, size_t cap, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

/* "cifs", the old name, is "smb". */
static void nas_types(cJSON *list)
{
    cJSON *it;
    cJSON_ArrayForEach(it, list) {
        cJSON *t = cJSON_GetObjectItemCaseSensitive(it, "type");
        if (cJSON_IsString(t) && !strcmp(t->valuestring, "cifs")) cJSON_SetValuestring(t, "smb");
    }
}

/* Until an FTP share had its channels and kinds of event, it uploaded
 * every snapshot of every channel (upload_snapshots) and a clip of every
 * detection, motion or AI, of every channel (upload_events). Read now, on
 * is every channel and those kinds; off is no channel, the kinds kept for
 * when one is ticked. Lists given as well (a hand edit) win. The count of
 * shares changed, or -1 out of memory. */
static const struct {
    const char *old, *cams, *events, *was;
} k_nas_up[] = {
    { "upload_snapshots", "snapshot_cameras", "snapshot_events", "continuous,motion,alarm,ai,pos" },
    { "upload_events", "video_cameras", "video_events", "motion,ai" },
};

static int nas_up_upgrade(cJSON *list, char *note, size_t cap)
{
    int n = 0;
    cJSON *it;
    cJSON_ArrayForEach(it, list) {
        int changed = 0;
        for (size_t k = 0; k < sizeof k_nas_up / sizeof k_nas_up[0]; ++k) {
            cJSON *v = cJSON_GetObjectItemCaseSensitive(it, k_nas_up[k].old);
            if (!v) continue;
            int on = cJSON_IsTrue(v) || (cJSON_IsNumber(v) && v->valuedouble != 0) ||
                     (cJSON_IsString(v) && (!strcmp(v->valuestring, "true") || !strcmp(v->valuestring, "on")));
            if (!cJSON_HasObjectItem(it, k_nas_up[k].cams) &&
                !cJSON_AddStringToObject(it, k_nas_up[k].cams, on ? "all" : ""))
                return -1;
            if (!cJSON_HasObjectItem(it, k_nas_up[k].events) &&
                !cJSON_AddStringToObject(it, k_nas_up[k].events, k_nas_up[k].was))
                return -1;
            cJSON_DeleteItemFromObjectCaseSensitive(it, k_nas_up[k].old);
            changed = 1;
        }
        n += changed;
    }
    if (n)
        note_add(note, cap, "nas: %d FTP share%s with upload_snapshots/upload_events, now channels and events", n,
                 n == 1 ? "" : "s");
    return n;
}

/* `o`[k] under /mnt/nas moved under the share "nas". 1 when it was. */
static int nas_path(cJSON *o, const char *k, char *note, size_t cap)
{
    cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (!cJSON_IsString(v) || strncmp(v->valuestring, "/mnt/nas", 8) ||
        (v->valuestring[8] && v->valuestring[8] != '/'))
        return 0;
    char p[256];
    snprintf(p, sizeof p, "/mnt/nas/nas%s", v->valuestring + 8);
    size_t l = strlen(note);
    snprintf(note + l, cap - l, "; %s %s -> %s", k, v->valuestring, p);
    return cJSON_SetValuestring(v, p) != NULL;
}

/* Until channels shared a quota, an entry was one camera's: {camera: N,
 * max_gb, ...}. Such an entry is now a quota of that channel alone, named
 * CAMN: the same limits on the same recordings. A name taken already
 * (the camera listed twice) gets a number. 1 when there was one (`note`
 * says so), 0 when not, -1 when out of memory. */
static int quota_upgrade(cJSON *list, char *note, size_t cap)
{
    int n = 0;
    cJSON *it;
    cJSON_ArrayForEach(it, list) {
        cJSON *cam = cJSON_GetObjectItemCaseSensitive(it, "camera");
        if (!cam) continue;
        char ch[24] = "";
        if (cJSON_IsNumber(cam)) snprintf(ch, sizeof ch, "%d", cam->valueint);
        else if (cJSON_IsString(cam)) snprintf(ch, sizeof ch, "%.20s", cam->valuestring);
        if (!cJSON_HasObjectItem(it, "cameras") && !cJSON_AddStringToObject(it, "cameras", ch)) return -1;
        if (!cJSON_HasObjectItem(it, "name")) {
            char name[24];
            snprintf(name, sizeof name, "CAM%.18s", ch);
            for (int k = 2, taken = 1; taken && k < 100; ++k) {
                taken = 0;
                cJSON *o;
                cJSON_ArrayForEach(o, list) taken |= o != it && !strcmp(doc_str(o, "name"), name);
                if (taken) snprintf(name, sizeof name, "CAM%.12s-%d", ch, k);
            }
            if (!cJSON_AddStringToObject(it, "name", name)) return -1;
        }
        cJSON_DeleteItemFromObjectCaseSensitive(it, "camera");
        ++n;
    }
    if (n) {
        size_t l = strlen(note);
        snprintf(note + l, cap - l, "%squota: %d camera entr%s, now a quota of one channel each", l ? "; " : "", n,
                 n == 1 ? "y" : "ies");
    }
    return n > 0;
}

/* ---- cameras as URLs (version 1) ------------------------------------------------------
 * Until version 2 a camera was a URL with the credentials in it
 * (url: rtsp://user:pass@host:554/path, sub_url, onvif_url, snapshot_url),
 * which could not carry a password with '@', '/', '?', '#', quotes or
 * spaces. Read now, each becomes the fields of cam_addr.h:
 *   url           protocol, host, port, user, password (the sealed one
 *                 opened under its old path), channel and stream (NETIP
 *                 and Dahua: ch=, stream=), path (RTSP); the credentials
 *                 taken as written (vigil never escaped them)
 *   sub_url       RTSP on the same host and port: sub_path; NETIP and
 *                 Dahua: nothing (their sub-stream is derived); anything
 *                 else is dropped and logged. Its own user or password,
 *                 when they differ from the main's, are not kept: one
 *                 login per camera, the main's (logged).
 *   onvif_url, snapshot_url   on the camera's host: onvif_port/onvif_path,
 *                 snapshot_port/snapshot_path; on another host, or https
 *                 (vigil has no TLS, the fields are plain http), dropped
 *                 and logged (ONVIF is then found from the camera's host).
 * A url that does not read keeps the camera, switched off, with no host
 * (its tile says so): it is logged, to be set again, rather than dropped.
 * The API takes the same keys in a PUT (deprecated), converted alike. */

static int jset(cJSON *o, const char *k, cJSON *v)
{
    if (!v) return -1;
    int ok = cJSON_HasObjectItem(o, k) ? cJSON_ReplaceItemInObjectCaseSensitive(o, k, v) : cJSON_AddItemToObject(o, k, v);
    if (!ok) cJSON_Delete(v);
    return ok ? 0 : -1;
}

static void note_add(char *note, size_t cap, const char *fmt, ...)
{
    size_t l = strlen(note);
    if (l + 3 >= cap) return;
    if (l) {
        memcpy(note + l, "; ", 3);
        l += 2;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(note + l, cap - l, fmt, ap);
    va_end(ap);
}

/* `o`[key] wiped and removed. */
static void drop_key(cJSON *o, const char *key)
{
    cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    if (cJSON_IsString(v)) secret_wipe(v->valuestring, strlen(v->valuestring));
    cJSON_DeleteItemFromObjectCaseSensitive(o, key);
}

/* An http URL on camera `a`'s host into `*port` and `path`: 1, 0 when on
 * another host (or not one: logged). */
static int http_on_host(const cam_addr_t *a, const char *url, int *port, char *path, size_t cap, int k,
                        const char *key, char *note, size_t ncap)
{
    char u[CAM_USER_MAX], pw[CAM_PASS_MAX], h[128], p[256];
    int pt = 0;
    int ok = cam_http_split(url, u, sizeof u, pw, sizeof pw, h, sizeof h, &pt, p, sizeof p) == 0 && strlen(p) < cap;
    secret_wipe(pw, sizeof pw);
    if (ok && a->host[0] && !strcasecmp(h, a->host)) {
        *port = pt;
        memcpy(path, p, strlen(p) + 1);
        return 1;
    }
    vg_log("config: cameras[%d].%s %s is %s: dropped", k, key, ok ? h : "?",
           ok ? "not on the camera's host"
              : !strncasecmp(url, "https://", 8) ? "https, which vigil does not speak (no TLS)"
                                                : "not an http URL vigil reads");
    note_add(note, ncap, "cameras[%d].%s dropped", k, key);
    return 0;
}

/* An older URL's path as a request path the schema takes: a space or a
 * control character, which the RTSP client sent as it was, %-escaped (as
 * it should have been on the request line). 0, or -1 when it no longer
 * fits. */
static int path_escape(char *p, size_t cap)
{
    char out[256];
    size_t k = 0;
    for (const unsigned char *q = (const unsigned char *)p; *q; ++q) {
        if (k + 4 > sizeof out) return -1;
        if (*q <= 0x20 || *q == 0x7f) k += (size_t)snprintf(out + k, sizeof out - k, "%%%02X", *q);
        else out[k++] = (char)*q;
    }
    out[k] = 0;
    if (k >= cap) return -1;
    memcpy(p, out, k + 1);
    return 0;
}

/* A host the schema takes (config_schema.c's check). */
static int host_ok(const char *h)
{
    for (const unsigned char *p = (const unsigned char *)h; *p; ++p)
        if (*p <= 0x20 || *p == 0x7f || strchr("/?#@[]\\\"'", *p)) return 0;
    return 1;
}

/* Camera item `o` (cameras[k]) with any of the older keys: converted in
 * place. 1 when it had some, 0 when not, -1 out of memory or a sealed
 * password that cannot be opened for want of memory. `errs`: an API
 * client's document, where a url that does not read is an error (at
 * cameras[k].url) rather than a camera kept for later. */
static int camera_upgrade(cJSON *o, int k, seal_stats_t *st, schema_errors_t *errs, char *note, size_t ncap)
{
    static const schema_field_t f_url = { .key = "url", .type = SCHEMA_STRING, .secret = SCHEMA_SECRET_URL };
    static const schema_field_t f_sub = { .key = "sub_url", .type = SCHEMA_STRING, .secret = SCHEMA_SECRET_URL };
    /* "- rtsp://...": an item written as its first field, then url. */
    cJSON *proto = cJSON_GetObjectItemCaseSensitive(o, "protocol");
    if (cJSON_IsString(proto) && proto->valuestring[0] && !cam_protocol_known(proto->valuestring) &&
        strchr(proto->valuestring, ':') && !cJSON_HasObjectItem(o, "url")) {
        cJSON *v = cJSON_DetachItemFromObjectCaseSensitive(o, "protocol");
        if (!cJSON_AddItemToObject(o, "url", v)) {
            cJSON_Delete(v);
            return -1;
        }
    }
    static const char *const old_keys[] = { "url", "sub_url", "onvif_url", "snapshot_url" };
    int any = 0;
    for (size_t i = 0; i < sizeof old_keys / sizeof old_keys[0]; ++i) any |= cJSON_HasObjectItem(o, old_keys[i]);
    if (!any) return 0;
    char aad[64];
    if (st) {
        snprintf(aad, sizeof aad, "config:cameras[%d].url", k);
        if (seal_field(o, &f_url, aad, 0, st) < 0) return -1;
        snprintf(aad, sizeof aad, "config:cameras[%d].sub_url", k);
        if (seal_field(o, &f_sub, aad, 0, st) < 0) return -1;
    }
    cam_addr_t *a = calloc(1, sizeof *a), *sub = calloc(1, sizeof *sub);
    int rc = -1;
    if (!a || !sub) goto out;
    const char *url = doc_str(o, "url"), *sub_url = doc_str(o, "sub_url");
    char why[96] = "", red[600];
    int fields = cJSON_HasObjectItem(o, "host"), readable = 0;
    if (!fields && *url) {
        readable = cam_addr_from_url(url, a, why, sizeof why) == 0;
        if (readable && !host_ok(a->host)) readable = 0, snprintf(why, sizeof why, "not a host name");
        if (readable && path_escape(a->path, sizeof a->path) < 0) readable = 0, snprintf(why, sizeof why, "too long");
        if (!readable) a->protocol[0] = 0;
    }
    if (fields) {
        /* Both shapes (a hand edit): the fields win. */
        note_add(note, ncap, "cameras[%d]: url and host both given, url dropped", k);
    } else if (*url && !readable && errs) {
        char path[48];
        snprintf(path, sizeof path, "cameras[%d].url", k);
        schema_error(errs, path, "not a camera URL: %s", why);
    } else if (*url && !readable) {
        schema_redact_url(url, red, sizeof red);
        vg_log("config: cameras[%d].url '%s' cannot be read (%s): the camera is kept, switched off, until its "
               "address is set again", k, red, why);
        note_add(note, ncap, "cameras[%d]: its url did not read, switched off", k);
        char scheme[12] = "rtsp";
        const char *sep = strstr(url, "://");
        if (sep && (size_t)(sep - url) < sizeof scheme) {
            char t[12];
            memcpy(t, url, (size_t)(sep - url));
            t[sep - url] = 0;
            if (cam_protocol_known(t)) memcpy(scheme, t, sizeof t);
        }
        if (jset(o, "protocol", cJSON_CreateString(scheme)) < 0 || jset(o, "host", cJSON_CreateString("")) < 0 ||
            jset(o, "enabled", cJSON_CreateBool(0)) < 0)
            goto out;
    } else if (*url) {
        if (*sub_url) {
            int sub_ok = cam_addr_from_url(sub_url, sub, why, sizeof why) == 0;
            int same = sub_ok && !strcmp(sub->protocol, a->protocol) && !strcasecmp(sub->host, a->host) &&
                       cam_port(sub) == cam_port(a);
            if (same && (strcmp(sub->user, a->user) || strcmp(sub->password, a->password))) {
                vg_log("config: cameras[%d]: sub_url logs in otherwise than url; the camera now has one login, "
                       "url's", k);
                note_add(note, ncap, "cameras[%d]: one login, url's", k);
            }
            if (same && cam_is(a, "rtsp") && path_escape(sub->path, sizeof sub->path) == 0) {
                snprintf(a->sub_path, sizeof a->sub_path, "%s", sub->path);
            } else if (!(same && (cam_is(a, "netip") || cam_is(a, "dahua")) && sub->channel == a->channel)) {
                schema_redact_url(sub_url, red, sizeof red);
                vg_log("config: cameras[%d].sub_url '%s' is not this camera's sub-stream (%s): dropped", k, red,
                       sub_ok ? "another address or protocol" : why);
                note_add(note, ncap, "cameras[%d].sub_url dropped", k);
            }
        }
        const char *onvif = doc_str(o, "onvif_url"), *snap = doc_str(o, "snapshot_url");
        if (*onvif &&
            http_on_host(a, onvif, &a->onvif_port, a->onvif_path, sizeof a->onvif_path, k, "onvif_url", note, ncap) &&
            path_escape(a->onvif_path, sizeof a->onvif_path) < 0)
            a->onvif_path[0] = 0, a->onvif_port = 0;
        if (*snap &&
            http_on_host(a, snap, &a->snapshot_port, a->snapshot_path, sizeof a->snapshot_path, k, "snapshot_url",
                         note, ncap) &&
            path_escape(a->snapshot_path, sizeof a->snapshot_path) < 0)
            a->snapshot_path[0] = 0, a->snapshot_port = 0;
        if (jset(o, "protocol", cJSON_CreateString(a->protocol)) < 0 ||
            jset(o, "host", cJSON_CreateString(a->host)) < 0 || jset(o, "port", cJSON_CreateNumber(a->port)) < 0 ||
            jset(o, "user", cJSON_CreateString(a->user)) < 0 ||
            jset(o, "password", cJSON_CreateString(a->password)) < 0 ||
            jset(o, "channel", cJSON_CreateNumber(a->channel)) < 0 ||
            jset(o, "stream", cJSON_CreateString(cam_stream_sub(a) ? "sub" : "main")) < 0 ||
            jset(o, "path", cJSON_CreateString(a->path)) < 0 ||
            (a->transport[0] && jset(o, "transport", cJSON_CreateString(a->transport)) < 0) ||
            jset(o, "sub_path", cJSON_CreateString(a->sub_path)) < 0 ||
            jset(o, "onvif_port", cJSON_CreateNumber(a->onvif_port)) < 0 ||
            jset(o, "onvif_path", cJSON_CreateString(a->onvif_path)) < 0 ||
            jset(o, "snapshot_port", cJSON_CreateNumber(a->snapshot_port)) < 0 ||
            jset(o, "snapshot_path", cJSON_CreateString(a->snapshot_path)) < 0)
            goto out;
    } else if (!cJSON_HasObjectItem(o, "protocol")) {
        if (jset(o, "protocol", cJSON_CreateString("")) < 0) goto out;          /* an empty slot */
    }
    for (size_t i = 0; i < sizeof old_keys / sizeof old_keys[0]; ++i) drop_key(o, old_keys[i]);
    rc = 1;
out:
    if (a) cam_addr_wipe(a);
    if (sub) cam_addr_wipe(sub);
    free(a);
    free(sub);
    return rc;
}

/* Every camera of a cameras list. The count converted, or -1. */
static int cameras_upgrade(cJSON *list, seal_stats_t *st, schema_errors_t *errs, char *note, size_t cap)
{
    int n = 0, k = 0;
    cJSON *it;
    cJSON_ArrayForEach(it, list) {
        int r = cJSON_IsObject(it) ? camera_upgrade(it, k, st, errs, note, cap) : 0;
        if (r < 0) return -1;
        n += r;
        ++k;
    }
    if (n) note_add(note, cap, "cameras: %d URL%s now host, port, user, password and the protocol's fields", n,
                    n == 1 ? "" : "s");
    return n;
}

/* Until the Record Mode page, a camera's sub-stream was recorded or not
 * (record_sub on, off) and its events took pictures or not
 * (snapshot_on_event). record_sub on is now auto (by the same week as the
 * main stream, as it was), off stop; snapshot_on_event goes, its
 * channels' bits in `*snap` (snap_events adds their Snapshot weeks). The
 * count of cameras changed. */
static int cameras_rec_upgrade(cJSON *list, uint64_t *snap, char *note, size_t cap)
{
    int n = 0, k = 0;
    *snap = 0;
    cJSON *it;
    cJSON_ArrayForEach(it, list) {
        int changed = 0;
        cJSON *sub = cJSON_GetObjectItemCaseSensitive(it, "record_sub");
        if (cJSON_IsString(sub) && (!strcmp(sub->valuestring, "on") || !strcmp(sub->valuestring, "off"))) {
            cJSON_SetValuestring(sub, !strcmp(sub->valuestring, "on") ? "auto" : "stop");
            changed = 1;
        }
        cJSON *se = cJSON_GetObjectItemCaseSensitive(it, "snapshot_on_event");
        if (se) {
            if (cJSON_IsString(se) && !strcmp(se->valuestring, "on") && k < CHANNEL_MAX) *snap |= 1ull << k;
            cJSON_DeleteItemFromObjectCaseSensitive(it, "snapshot_on_event");
            changed = 1;
        }
        n += changed;
        ++k;
    }
    if (n)
        note_add(note, cap, "cameras: %d with record_sub on/off or snapshot_on_event, now Record Mode and the "
                 "Snapshot week", n);
    return n;
}

/* The events snapshot_on_event took pictures of (cam_events: what the
 * camera detects, recognises, its alarms), all week. */
static const char *const k_snap_events[] = { "motion", "ai", "alarm" };

/* A Snapshot week of those events for each channel of `snap` that has no
 * Snapshot week in `doc` yet. -1 out of memory. */
static int snap_events_doc(cJSON *doc, uint64_t snap)
{
    cJSON *list = cJSON_GetObjectItemCaseSensitive(doc, "schedule");
    if (!list) {
        list = cJSON_AddArrayToObject(doc, "schedule");
        if (!list) return -1;
    }
    if (!cJSON_IsArray(list)) return 0;
    cJSON *it;
    cJSON_ArrayForEach(it, list) {
        cJSON *cam = cJSON_GetObjectItemCaseSensitive(it, "camera");
        if (cJSON_IsNumber(cam) && cam->valueint >= 1 && cam->valueint <= CHANNEL_MAX &&
            !strcmp(doc_str(it, "kind"), "snapshot"))
            snap &= ~(1ull << (cam->valueint - 1));
    }
    for (int k = 0; k < CHANNEL_MAX; ++k)
        for (size_t e = 0; snap >> k & 1 && e < sizeof k_snap_events / sizeof k_snap_events[0]; ++e) {
            cJSON *o = cJSON_CreateObject();
            if (!o || !cJSON_AddItemToArray(list, o)) {
                cJSON_Delete(o);
                return -1;
            }
            if (!cJSON_AddNumberToObject(o, "camera", k + 1) || !cJSON_AddStringToObject(o, "kind", "snapshot") ||
                !cJSON_AddStringToObject(o, "event", k_snap_events[e]))
                return -1;
        }
    return 0;
}

/* The same into a configuration (a cameras list sent alone). */
static void snap_events_cfg(vigil_config_t *c, uint64_t snap)
{
    for (int i = 0; i < c->n_schedules; ++i)
        if (c->schedule[i].camera >= 1 && c->schedule[i].camera <= CHANNEL_MAX &&
            config_sched_week(&c->schedule[i]) == REC_SCHED_SNAP)
            snap &= ~(1ull << (c->schedule[i].camera - 1));
    for (int k = 0; k < CHANNEL_MAX; ++k)
        for (size_t e = 0; snap >> k & 1 && e < sizeof k_snap_events / sizeof k_snap_events[0]; ++e) {
            if (c->n_schedules >= CONFIG_SCHED_MAX) return;
            config_sched_t *s = &c->schedule[c->n_schedules++];
            memset(s, 0, sizeof *s);
            s->camera = k + 1;
            snprintf(s->kind, sizeof s->kind, "snapshot");
            snprintf(s->event, sizeof s->event, "%s", k_snap_events[e]);
            for (int d = 0; d < 7; ++d)
                for (int h = 0; h < CONFIG_DAY_SLOTS; ++h) config_sched_set_letter(s->day[d], h, 'C');
        }
}

/* The limits on viewers, from when each had a copy of the pictures: every
 * file has their old defaults written out, so they were renamed as they
 * went. A number someone chose goes on under the new name; the old
 * default is dropped, for the new one (no limit). */
static int limits_upgrade(cJSON *doc, char *note, size_t cap)
{
    static const struct { const char *sec, *was, *now; int def; } k[] = {
        { "web", "live_viewers", "viewers_max", 4 },
        { "web", "live_streams", "streams_max", 16 },
        { "rtsp_server", "max_clients", "clients_max", 8 },
    };
    int n = 0;
    for (size_t i = 0; i < sizeof k / sizeof k[0]; ++i) {
        cJSON *sec = cJSON_GetObjectItemCaseSensitive(doc, k[i].sec);
        cJSON *v = cJSON_IsObject(sec) ? cJSON_GetObjectItemCaseSensitive(sec, k[i].was) : NULL;
        if (!v) continue;
        /* the YAML reader gives a key the schema does not know as text */
        int num = cJSON_IsNumber(v) ? v->valueint : cJSON_IsString(v) && v->valuestring[0] ? atoi(v->valuestring) : k[i].def;
        if (num != k[i].def && !cJSON_GetObjectItemCaseSensitive(sec, k[i].now))
            cJSON_AddNumberToObject(sec, k[i].now, num);
        cJSON_DeleteItemFromObjectCaseSensitive(sec, k[i].was);
        note_add(note, cap, "%s.%s is %s now", k[i].sec, k[i].was, k[i].now);
        ++n;
    }
    return n;
}

/* 1 when `doc` was an older file's (`note` says what changed), 0 when
 * not, -1 when out of memory. `st`: the file's passwords being opened (an
 * older camera URL's sealed password is opened under its old path); NULL
 * for a document from the API. */
static int upgrade_doc(cJSON *doc, seal_stats_t *st, schema_errors_t *errs, char *note, size_t cap)
{
    note[0] = 0;
    int up = 0;
    cJSON *ver = cJSON_GetObjectItemCaseSensitive(doc, "version");
    if (cJSON_IsNumber(ver) && ver->valuedouble >= 1 && ver->valuedouble < CONFIG_VERSION) {
        int was = (int)ver->valuedouble;
        cJSON_SetNumberValue(ver, CONFIG_VERSION);
        note_add(note, cap, "version %d -> %d", was, CONFIG_VERSION);
        up = 1;
    }
    cJSON *cams = cJSON_GetObjectItemCaseSensitive(doc, "cameras");
    int cu = cJSON_IsArray(cams) ? cameras_upgrade(cams, st, errs, note, cap) : 0;
    if (cu < 0) return -1;
    if (cu) up = 1;
    uint64_t snap = 0;
    if (cJSON_IsArray(cams) && cameras_rec_upgrade(cams, &snap, note, cap) > 0) up = 1;
    if (snap && snap_events_doc(doc, snap) < 0) return -1;
    cJSON *quota = cJSON_GetObjectItemCaseSensitive(doc, "quota");
    int qu = cJSON_IsArray(quota) ? quota_upgrade(quota, note, cap) : 0;
    if (qu < 0) return -1;
    if (qu) up = 1;
    /* mode.play_from (a day's): "sub" was play_n cameras from their
     * sub-streams, which every Mode now counts by itself
     * (nvr_row_t.play_subs); play_n is the main streams', so one. */
    cJSON *mode = cJSON_GetObjectItemCaseSensitive(doc, "mode");
    cJSON *pf = cJSON_IsObject(mode) ? cJSON_GetObjectItemCaseSensitive(mode, "play_from") : NULL;
    if (pf) {
        if (cJSON_IsString(pf) && !strcmp(pf->valuestring, "sub")) {
            cJSON *pn = cJSON_GetObjectItemCaseSensitive(mode, "play_n");
            if (pn) cJSON_DeleteItemFromObjectCaseSensitive(mode, "play_n");
            cJSON_AddNumberToObject(mode, "play_n", 1);
            note_add(note, cap, "mode.play_from sub: play_n 1 (the sub-streams are counted by the Mode)");
        } else {
            note_add(note, cap, "mode.play_from: dropped (play_n is the main streams')");
        }
        cJSON_DeleteItemFromObjectCaseSensitive(mode, "play_from");
        up = 1;
    }
    if (limits_upgrade(doc, note, cap) > 0) up = 1;
    cJSON *old = cJSON_GetObjectItemCaseSensitive(doc, "nas");
    if (cJSON_IsArray(old)) {
        nas_types(old);
        int nu = nas_up_upgrade(old, note, cap);
        if (nu < 0) return -1;
        if (nu) up = 1;
    }
    if (!cJSON_IsObject(old)) return up;
    const char *type = doc_str(old, "type");
    cJSON *list = cJSON_CreateArray();
    if (!list) return -1;
    if (*type && strcmp(type, "none")) {
        int smb = strcmp(type, "nfs") != 0;
        cJSON *n = cJSON_CreateObject();
        if (!n || !cJSON_AddItemToArray(list, n)) {
            cJSON_Delete(n);
            cJSON_Delete(list);
            return -1;
        }
        cJSON_AddStringToObject(n, "name", "nas");
        /* An unknown type stays as it was, for the schema to refuse. */
        cJSON_AddStringToObject(n, "type", !strcmp(type, "cifs") ? "smb" : type);
        static const char *const keep[] = { "server", "share", "user", "password", "options" };
        for (size_t i = 0; i < sizeof keep / sizeof keep[0]; ++i)
            cJSON_AddStringToObject(n, keep[i], doc_str(old, keep[i]));
        if (!smb) cJSON_AddNumberToObject(n, "nfs_version", 3);
        cJSON_AddBoolToObject(n, "guest", smb && !doc_str(old, "user")[0]);
        size_t l = strlen(note);
        snprintf(note + l, cap - l, "%snas: the %s share %s:%s is now nas[0], named nas, at /mnt/nas/nas",
                 l ? "; " : "", type, doc_str(old, "server"), doc_str(old, "share"));
        nas_path(cJSON_GetObjectItemCaseSensitive(doc, "record"), "path", note, cap);
        nas_path(cJSON_GetObjectItemCaseSensitive(doc, "snapshot"), "path", note, cap);
        cJSON *t;
        cJSON_ArrayForEach(t, cJSON_GetObjectItemCaseSensitive(doc, "record_targets")) nas_path(t, "path", note, cap);
    } else {
        size_t l = strlen(note);
        snprintf(note + l, cap - l, "%snas: none, now an empty list", l ? "; " : "");
    }
    /* The old object held the password in the clear by now. */
    cJSON *pw = cJSON_GetObjectItemCaseSensitive(old, "password");
    if (cJSON_IsString(pw)) secret_wipe(pw->valuestring, strlen(pw->valuestring));
    cJSON_ReplaceItemInObjectCaseSensitive(doc, "nas", list);
    return 1;
}

static int load_file(const char *path, vigil_config_t *c, schema_errors_t *errs, seal_stats_t *st)
{
    config_defaults(c);
    FILE *f = fopen(path, "rb");
    if (!f) {
        if (errno == ENOENT) return 1;
        schema_error(errs, "", "cannot open %s: %s", path, strerror(errno));
        return -1;
    }
    char *buf = malloc(FILE_MAX + 1);
    size_t n = buf ? fread(buf, 1, FILE_MAX + 1, f) : 0;
    int rd_err = ferror(f);
    fclose(f);
    if (!buf || rd_err || n > FILE_MAX) {
        schema_error(errs, "", !buf ? "out of memory" : rd_err ? "cannot read %s" : "%s is too large",
                     path);
        free(buf);
        return -1;
    }
    buf[n] = 0;
    cJSON *doc = config_format(path) == CONFIG_JSON ? parse_json(buf, n, errs)
                                                    : schema_yaml_parse(&config_schema, buf, n, errs);
    free(buf);
    if (!doc) return -1;
    char note[400];
    int up = seal_doc(doc, 0, st) < 0 ? -1 : upgrade_doc(doc, st, NULL, note, sizeof note);
    if (up < 0) {
        schema_error(errs, "", "out of memory");
        cJSON_Delete(doc);
        return -1;
    }
    if (up) {
        vg_log("%s: an older file: %s", path, note);
        st->upgraded = 1;
    }
    /* Not strict: a key this vigild does not know (a newer one wrote the
     * file) is skipped instead of costing every other setting. */
    int rc = schema_from_json(&config_schema, doc, c, 0, errs);
    cJSON_Delete(doc);
    if (rc == 0) rc = schema_validate(&config_schema, c, errs);
    if (rc < 0) {
        config_defaults(c);
        return -1;
    }
    return 0;
}

int config_load_file(const char *path, vigil_config_t *c, schema_errors_t *errs)
{
    seal_stats_t st = { 0 };
    int rc = load_file(path, c, errs, &st);
    kept_free(st.kept);
    return rc;
}

static int write_all(int fd, const char *p, size_t len)
{
    while (len) {
        ssize_t n = write(fd, p, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

int config_write_atomic(const char *path, const char *data, size_t len, char *err, size_t cap)
{
    char tmp[512], dir[512];
    if (snprintf(tmp, sizeof tmp, "%s.XXXXXX", path) >= (int)sizeof tmp) {
        snprintf(err, cap, "path too long");
        return -1;
    }
    /* A fresh, exclusively created name: a fixed PATH.tmp could already be
     * there as someone's world-readable file or a symlink, and the write
     * would go into it. mkstemp creates 0600 (fchmod says so anyway). */
    int fd = mkstemp(tmp);
    if (fd < 0) {
        snprintf(err, cap, "cannot create a file next to %s: %s", path, strerror(errno));
        return -1;
    }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (fchmod(fd, 0600) < 0 || write_all(fd, data, len) < 0 || fsync(fd) < 0) {
        snprintf(err, cap, "cannot write %s: %s", tmp, strerror(errno));
        close(fd);
        unlink(tmp);
        return -1;
    }
    if (close(fd) < 0) {
        snprintf(err, cap, "cannot write %s: %s", tmp, strerror(errno));
        unlink(tmp);
        return -1;
    }
    if (rename(tmp, path) < 0) {
        snprintf(err, cap, "cannot rename %s: %s", tmp, strerror(errno));
        unlink(tmp);
        return -1;
    }
    /* The rename itself must reach the disk, or a power cut can bring the
     * old file back after the API said "saved". A filesystem that cannot
     * sync a directory at all (EINVAL) has nothing more to offer. */
    snprintf(dir, sizeof dir, "%s", path);
    int dfd = open(dirname(dir), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int rc = dfd < 0 ? -1 : fsync(dfd);
    if (rc < 0 && errno != EINVAL) {
        snprintf(err, cap, "%s replaced, but syncing its directory failed: %s", path, strerror(errno));
        if (dfd >= 0) close(dfd);
        return 1;
    }
    if (dfd >= 0) close(dfd);
    return 0;
}

/* The file vigild saves: without the help, which is ten times the settings.
 * The old file and the new one lie side by side until the rename, and a
 * board's flash overlay may have less than 100 KB free. */
static const char file_header[] =
    "vigild configuration: https://github.com/OpenIPC/vigil/blob/main/docs/api.md\n"
    "Every setting explained: docs/vigil.example.yaml there, or this file printed\n"
    "with vigild -f FILE -w -. vigild rewrites it when settings are changed:\n"
    "comments written by hand are not kept.";

/* -w -: to be read */
static const char help_header[] =
    "vigild configuration: https://github.com/OpenIPC/vigil/blob/main/docs/api.md\n"
    "Printed by vigild -w -, with its own description of each setting. The file\n"
    "vigild saves has the settings only, and is rewritten when they are changed\n"
    "through its HTTP API or on-screen UI: comments written by hand are not kept.";

int config_check_text(const vigil_config_t *c, config_format_t fmt, char *err, size_t cap)
{
    schema_errors_t errs = { 0 };
    if (fmt != CONFIG_YAML || schema_check_utf8(&config_schema, NULL, c, &errs) == 0) return 0;
    snprintf(err, cap, "%s: %s; it cannot be written as YAML", errs.e[0].path, errs.e[0].msg);
    return -1;
}

static char *file_text(const vigil_config_t *c, config_format_t fmt, int help, char *err, size_t cap)
{
    cJSON *doc = schema_to_json(&config_schema, c, 0);
    char *text = NULL;
    seal_stats_t st = { 0 };
    pthread_mutex_lock(&g_kept_lock);
    st.kept = g_kept;
    int sealed = doc ? seal_doc(doc, 1, &st) : 0;
    if (sealed == 0) {
        /* A field that holds something else now was set again: its old
         * sealed value is not brought back by a later save. */
        for (kept_t **pk = &g_kept; *pk;) {
            kept_t *k = *pk;
            if (k->used) {
                k->used = 0;
                pk = &k->next;
            } else {
                *pk = k->next;
                k->next = NULL;
                kept_free(k);
            }
        }
    }
    pthread_mutex_unlock(&g_kept_lock);
    if (sealed < 0) {
        char key[300];
        snprintf(err, cap, "cannot seal the passwords: %s (%s)", secret_strerror(st.why),
                 secret_key_path(key, sizeof key));
        cJSON_Delete(doc);
        return NULL;
    }
    if (!doc) snprintf(err, cap, "out of memory");
    if (doc && fmt == CONFIG_YAML) {
        text = schema_yaml_emit(&config_schema, doc, help ? help_header : file_header, help);
    } else if (doc && (text = cJSON_Print(doc)) != NULL) {
        /* cJSON_Print's terminator becomes the newline that ends a POSIX
         * text file; the string needs one byte more for its own. */
        size_t len = strlen(text);
        char *t = realloc(text, len + 2);
        if (t) {
            t[len] = '\n';
            t[len + 1] = 0;
        } else {
            free(text);
        }
        text = t;
    }
    if (doc && !text) snprintf(err, cap, "out of memory");
    cJSON_Delete(doc);
    return text;
}

char *config_file_text(const vigil_config_t *c, config_format_t fmt)
{
    char err[400];
    char *text = file_text(c, fmt, 1, err, sizeof err);
    if (!text) vg_log("config: %s", err);
    return text;
}

static const char export_header[] =
    "vigil configuration export: https://github.com/OpenIPC/vigil/blob/main/docs/management.md\n"
    "The passwords are sealed with the export's password (enc:p1:...), or left out;\n"
    "vigild seals them with the recorder's own key when the export is imported.";

char *config_export_text(const vigil_config_t *c, config_secret_fn fn, void *ctx, char *err, size_t cap)
{
    if (config_check_text(c, CONFIG_YAML, err, cap) < 0) return NULL;
    cJSON *doc = schema_to_json(&config_schema, c, 0);
    seal_stats_t st = { .fn = fn, .ctx = ctx };
    char *text = NULL;
    if (!doc) snprintf(err, cap, "out of memory");
    else if (seal_doc(doc, 1, &st) < 0) snprintf(err, cap, "cannot seal the passwords for the export");
    else if (!(text = schema_yaml_emit(&config_schema, doc, export_header, 0))) snprintf(err, cap, "out of memory");
    /* The document held the passwords in the clear until sealed. */
    if (doc && !text) {
        char *p = cJSON_PrintUnformatted(doc);
        if (p) secret_wipe(p, strlen(p));
        free(p);
    }
    cJSON_Delete(doc);
    return text;
}

int config_import_text(const char *text, size_t len, config_secret_fn fn, void *ctx, vigil_config_t *c,
                       schema_errors_t *errs)
{
    config_defaults(c);
    cJSON *doc = schema_yaml_parse(&config_schema, text, len, errs);
    if (!doc) return -1;
    seal_stats_t st = { .fn = fn, .ctx = ctx };
    if (seal_doc(doc, 0, &st) < 0) {
        schema_error(errs, "", "a password in the export does not open with its password: the file was changed");
        cJSON_Delete(doc);
        return -1;
    }
    char note[400];
    int up = upgrade_doc(doc, &st, NULL, note, sizeof note);
    if (up < 0) {
        schema_error(errs, "", "out of memory");
        cJSON_Delete(doc);
        return -1;
    }
    if (up) vg_log("config import: an older export: %s", note);
    /* As a file is loaded: a key this vigild does not know is skipped. */
    int rc = schema_from_json(&config_schema, doc, c, 0, errs);
    cJSON_Delete(doc);
    if (rc == 0) rc = schema_validate(&config_schema, c, errs);
    if (rc == 0) rc = config_check_ports(c, errs);
    if (rc == 0) rc = config_check_nas(c, errs);
    if (rc < 0) config_defaults(c);
    return rc;
}

int config_save_file(const char *path, const vigil_config_t *c, char *err, size_t cap)
{
    if (config_check_text(c, config_format(path), err, cap) < 0) return -1;
    char *text = file_text(c, config_format(path), 0, err, cap);
    if (!text) return -1;
    int rc = config_write_atomic(path, text, strlen(text), err, cap);
    free(text);
    return rc;
}

/* Keep the file at `path` as `bad` before it is replaced: a hard link
 * where the filesystem has them (vfat has not), a copy otherwise. 0 when
 * kept (or there is no file), -1 with `err`. */
static int keep_copy(const char *path, const char *bad, char *err, size_t cap)
{
    if (unlink(bad) < 0 && errno != ENOENT) {
        snprintf(err, cap, "cannot replace %s: %s", bad, strerror(errno));
        return -1;
    }
    if (link(path, bad) == 0) return 0;
    FILE *f = fopen(path, "rb");
    if (!f) {
        if (errno == ENOENT) return 0;
        snprintf(err, cap, "cannot keep %s as %s: %s", path, bad, strerror(errno));
        return -1;
    }
    char *buf = malloc(FILE_MAX + 1);
    size_t n = buf ? fread(buf, 1, FILE_MAX + 1, f) : 0;
    int bad_read = !buf || ferror(f) || n > FILE_MAX;
    fclose(f);
    int rc = bad_read ? -1 : config_write_atomic(bad, buf, n, err, cap);
    free(buf);
    if (bad_read) snprintf(err, cap, "cannot keep %s as %s: cannot read it", path, bad);
    return rc < 0 ? -1 : 0;
}

/* ---- the store ---------------------------------------------------------------------- */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;   /* g_snap, g_gen */
static pthread_mutex_t g_write = PTHREAD_MUTEX_INITIALIZER;  /* one writer at a time */

/* The settings in force: one copy, shared read-only by the readers that
 * keep a snapshot for long (config_ref: the UI's pages), replaced whole
 * when it changes, never changed in place while anyone else holds it.
 * Each reader kept a ~250 KiB copy of its own, resident (an NT98321's
 * vigild had four). */
typedef struct {
    unsigned       refs;                /* g_lock; the store's own is one */
    vigil_config_t c;
} cfg_snap_t;
static cfg_snap_t     *g_snap;

static cfg_snap_t *snap_of(const vigil_config_t *c)
{
    return (cfg_snap_t *)(void *)((char *)(uintptr_t)c - offsetof(cfg_snap_t, c));
}

/* Under g_lock. */
static void snap_unref_locked(cfg_snap_t *s)
{
    if (!s || --s->refs) return;
    secret_wipe(&s->c, sizeof s->c);
    free(s);
}

static void *(*g_snap_alloc)(size_t) = malloc;

void config_set_alloc_for_tests(void *(*alloc)(size_t))
{
    g_snap_alloc = alloc ? alloc : malloc;
}

/* Under g_lock: `c` becomes the settings in force. In place when nobody
 * else holds the copy, else a new one (the readers keep theirs): `*spare`
 * when given, taken (NULL after), else one allocated. -1: no memory for
 * it, nothing changed. */
static int install_locked(const vigil_config_t *c, cfg_snap_t **spare)
{
    if (g_snap && g_snap->refs == 1) {
        if (&g_snap->c != c) g_snap->c = *c;
        return 0;
    }
    cfg_snap_t *n = spare && *spare ? *spare : g_snap_alloc(sizeof *n);
    if (spare) *spare = NULL;
    if (!n) {
        vg_log("config: no memory for the new settings; the ones before stay in force");
        return -1;
    }
    n->refs = 1;
    n->c = *c;
    snap_unref_locked(g_snap);
    g_snap = n;
    return 0;
}

/* Under g_lock: the store, with the defaults when nothing was loaded. */
static cfg_snap_t *snap_locked(void)
{
    if (!g_snap && (g_snap = malloc(sizeof *g_snap)) != NULL) {
        g_snap->refs = 1;
        config_defaults(&g_snap->c);
    }
    return g_snap;
}

static int g_ref_analog = -1;           /* under g_lock */

void config_chan_ref_mode(int analog)
{
    pthread_mutex_lock(&g_lock);
    g_ref_analog = analog;
    pthread_mutex_unlock(&g_lock);
}

void config_chan_ref(int ch, const char *name, char *out, size_t cap)
{
    int analog = 0, no = ch + 1;
    pthread_mutex_lock(&g_lock);
    const cfg_snap_t *s = snap_locked();
    if (s && ch >= 0 && ch < CHANNEL_MAX) {
        chmode_row_t row = { .analog = g_ref_analog >= 0 ? g_ref_analog : s->c.mode.analog };
        analog = config_chan_analog(&s->c, &row, ch);
        no = config_chan_no(&s->c, &row, ch);
    }
    pthread_mutex_unlock(&g_lock);
    snprintf(out, cap, "%c%02d%s%s", analog ? 'A' : 'D', no, name && name[0] ? "-" : "", name ? name : "");
}

/* The settings in force held for a writer's comparisons (no copy). */
static cfg_snap_t *snap_hold(void)
{
    pthread_mutex_lock(&g_lock);
    cfg_snap_t *s = g_snap;
    if (s) ++s->refs;
    pthread_mutex_unlock(&g_lock);
    return s;
}

static void snap_release(cfg_snap_t *s)
{
    pthread_mutex_lock(&g_lock);
    snap_unref_locked(s);
    pthread_mutex_unlock(&g_lock);
}
static unsigned        g_gen = 1, g_applied;
static char            g_path[256] = CONFIG_DEFAULT_PATH;
static int             g_file_bad;  /* the file failed to load: keep it as .bad */

static void log_errors(const char *what, const schema_errors_t *errs)
{
    for (int i = 0; i < errs->n; ++i)
        vg_log("%s: %s%s%s", what, errs->e[i].path, errs->e[i].path[0] ? ": " : "", errs->e[i].msg);
    if (errs->total > errs->n) vg_log("%s: %d more errors", what, errs->total - errs->n);
}

/* Passwords found in the clear by config_init while the kernel's random
 * numbers were not ready yet (just after a first power-on): start-up does
 * not wait for them. The file as loaded is sealed by seal_later once they
 * are, unless a save (commit_locked) has sealed everything first. Under
 * g_write. */
static vigil_config_t *g_plain_cfg;
static char            g_plain_path[256];
static int             g_plain_waits;   /* seal_later runs */

static void plain_drop(void)
{
    if (g_plain_cfg) {
        secret_wipe(g_plain_cfg, sizeof *g_plain_cfg);
        free(g_plain_cfg);
        g_plain_cfg = NULL;
    }
}

static void *seal_later(void *arg)
{
    vg_thread_name("cfg-seal");
    (void)arg;
    unsigned char x;
    int ready = vg_random_wait(&x, 1, -1) == 0;
    pthread_mutex_lock(&g_write);
    vigil_config_t *c = g_plain_cfg;
    g_plain_cfg = NULL;
    g_plain_waits = 0;
    if (c && ready) {
        char err[700];
        if (config_save_file(g_plain_path, c, err, sizeof err) < 0)
            vg_log("%s: the password(s) in the clear still not sealed: %s", g_plain_path, err);
        else
            vg_log("%s: the password(s) found in the clear sealed, now that there are random numbers", g_plain_path);
    }
    pthread_mutex_unlock(&g_write);
    if (c) {
        secret_wipe(c, sizeof *c);
        free(c);
    }
    return NULL;
}

static void seal_when_ready(const vigil_config_t *loaded, int n)
{
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return;
    *c = *loaded;
    pthread_mutex_lock(&g_write);
    plain_drop();
    g_plain_cfg = c;
    snprintf(g_plain_path, sizeof g_plain_path, "%s", g_path);
    if (!g_plain_waits) {
        pthread_t t;
        pthread_attr_t a;
        pthread_attr_init(&a);
        pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
        g_plain_waits = pthread_create(&t, &a, seal_later, NULL) == 0;
        pthread_attr_destroy(&a);
    }
    if (!g_plain_waits) {
        g_plain_cfg = NULL;
        secret_wipe(c, sizeof *c);
        free(c);
        vg_log("%s: %d password(s) in the clear, not sealed: no thread to wait for random numbers", g_path, n);
    } else {
        vg_log("%s: %d password(s) found in the clear: sealed once the kernel's random numbers are ready", g_path,
               n);
    }
    pthread_mutex_unlock(&g_write);
}

static int init_from(const char *path, vigil_config_t *c)
{
    schema_errors_t errs = { 0 };
    if (strlen(path) >= sizeof g_path) {
        vg_log("%.64s...: the configuration path is too long (at most %zu bytes)", path, sizeof g_path - 1);
        return -2;
    }
    snprintf(g_path, sizeof g_path, "%s", path);
    seal_stats_t st = { 0 };
    int rc = load_file(g_path, c, &errs, &st);
    if (rc == 1) vg_log("%s: not there, using the defaults", g_path);
    else if (rc == 0) vg_log("%s: loaded", g_path);
    char sync[400];
    if (rc == 0 && recdet_sync(NULL, c, sync, sizeof sync) > 0) {
        /* a file from before Recorder events' switches chose the kinds */
        vg_log("%s: recorder detection follows its switches: %s", g_path, sync);
        st.upgraded = 1;
    }
    pthread_mutex_lock(&g_kept_lock);
    kept_free(g_kept);
    g_kept = rc == 0 ? st.kept : NULL;
    pthread_mutex_unlock(&g_kept_lock);
    if (rc != 0) kept_free(st.kept);
    if (rc == 0 && st.lost)
        vg_log("%s: %d password(s) cannot be read; kept sealed in the file until set again", g_path, st.lost);
    pthread_mutex_lock(&g_write);
    plain_drop();                       /* another file now */
    pthread_mutex_unlock(&g_write);
    if (rc == 0 && st.upgraded && !st.plain && vg_random_ready()) {
        /* In the list's form from now on (its password sealed under its
         * new path). Without random numbers yet, the next save does it. */
        char err[700];
        if (config_save_file(g_path, c, err, sizeof err) < 0) vg_log("%s: not rewritten: %s", g_path, err);
        else vg_log("%s: rewritten in the current form", g_path);
    }
    if (rc == 0 && st.plain) {
        /* Passwords in the clear (a file from before they were sealed, or
         * typed in by hand): sealed now, not at the next change. */
        char err[700];
        if (!vg_random_ready())
            seal_when_ready(c, st.plain);
        else if (config_save_file(g_path, c, err, sizeof err) < 0)
            vg_log("%s: %d password(s) in the clear, not sealed: %s", g_path, st.plain, err);
        else
            vg_log("%s: %d password(s) found in the clear, sealed", g_path, st.plain);
    }
    schema_errors_t perrs = { 0 };
    if (rc == 0) {
        if (config_check_ports(c, &perrs) < 0) log_errors(g_path, &perrs);
    } else if (rc < 0) {
        log_errors(g_path, &errs);
        vg_log("%s is invalid; using the defaults (the file is kept)", g_path);
    }
    pthread_mutex_lock(&g_lock);
    int in = install_locked(c, NULL);
    g_file_bad = rc < 0;
    if (in == 0) ++g_gen;
    pthread_mutex_unlock(&g_lock);
    if (in < 0) return -2;
    return rc < 0 ? -1 : 0;
}

int config_init(const char *path)
{
    /* ~110 KiB at 36 channels: off the stack, as config_put_json_at's, for
     * a reset reaches here from a CivetWeb worker (128 KiB under musl). */
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) {
        /* not the defaults in place of the recorder's own settings */
        vg_log("%s: no memory to load it", path);
        return -2;
    }
    int rc = init_from(path, c);
    free(c);
    return rc;
}

void config_override(const vigil_config_t *c)
{
    pthread_mutex_lock(&g_lock);
    if (install_locked(c, NULL) == 0) ++g_gen;
    pthread_mutex_unlock(&g_lock);
}

unsigned config_get(vigil_config_t *c)
{
    pthread_mutex_lock(&g_lock);
    const cfg_snap_t *s = snap_locked();
    if (s) *c = s->c;
    else config_defaults(c);            /* no memory for the store: what it would hold */
    unsigned gen = g_gen;
    pthread_mutex_unlock(&g_lock);
    return gen;
}

const vigil_config_t *config_ref(unsigned *gen)
{
    pthread_mutex_lock(&g_lock);
    cfg_snap_t *s = snap_locked();
    if (s) ++s->refs;
    if (gen) *gen = g_gen;
    pthread_mutex_unlock(&g_lock);
    return s ? &s->c : NULL;
}

void config_unref(const vigil_config_t *c)
{
    if (!c) return;
    pthread_mutex_lock(&g_lock);
    snap_unref_locked(snap_of(c));
    pthread_mutex_unlock(&g_lock);
}

unsigned config_generation(void)
{
    pthread_mutex_lock(&g_lock);
    unsigned gen = g_gen;
    pthread_mutex_unlock(&g_lock);
    return gen;
}

void config_mark_applied(unsigned gen)
{
    pthread_mutex_lock(&g_lock);
    g_applied = gen;
    pthread_mutex_unlock(&g_lock);
}

unsigned config_applied(void)
{
    pthread_mutex_lock(&g_lock);
    unsigned gen = g_applied;
    pthread_mutex_unlock(&g_lock);
    return gen;
}

const char *config_path(void) { return g_path; }

static config_listen_check_fn g_listen_check;

void config_set_listen_check(config_listen_check_fn fn) { g_listen_check = fn; }

/* A changed api.listen, web.listen, onvif_server.port, rtsp_server.port or
 * netip_server.port (while that server is on) that cannot be listened on is refused here, so the API and the UI
 * say why at once instead of vigild finding out when it applies it. */
static int check_listens(const vigil_config_t *nc, const vigil_config_t *old, schema_errors_t *errs)
{
    if (!g_listen_check) return 0;
    char onvif_now[8] = "", onvif_was[8] = "", rtsp_now[8] = "", rtsp_was[8] = "";
    if (nc->onvif_server.enabled) snprintf(onvif_now, sizeof onvif_now, "%d", nc->onvif_server.port);
    if (old->onvif_server.enabled) snprintf(onvif_was, sizeof onvif_was, "%d", old->onvif_server.port);
    if (nc->rtsp_server.enabled) snprintf(rtsp_now, sizeof rtsp_now, "%d", nc->rtsp_server.port);
    if (old->rtsp_server.enabled) snprintf(rtsp_was, sizeof rtsp_was, "%d", old->rtsp_server.port);
    char netip_now[8] = "", netip_was[8] = "";
    if (nc->netip_server.enabled) snprintf(netip_now, sizeof netip_now, "%d", nc->netip_server.port);
    if (old->netip_server.enabled) snprintf(netip_was, sizeof netip_was, "%d", old->netip_server.port);
    const struct { const char *what, *path; const char *now, *was; } l[] = {
        { "api", "api.listen", nc->api.listen, old->api.listen },
        { "web", "web.listen", nc->web.listen, old->web.listen },
        { "onvif", "onvif_server.port", onvif_now, onvif_was },
        { "rtsp", "rtsp_server.port", rtsp_now, rtsp_was },
        { "netip", "netip_server.port", netip_now, netip_was },
    };
    int rc = 0;
    for (size_t i = 0; i < sizeof l / sizeof l[0]; ++i) {
        char err[128] = "";
        if (!strcmp(l[i].now, l[i].was) || !l[i].now[0]) continue;
        if (g_listen_check(l[i].what, l[i].now, err, sizeof err) < 0) {
            schema_error(errs, l[i].path, "%s", err[0] ? err : "cannot listen there");
            rc = -1;
        }
    }
    return rc;
}

/* A camera's password sent back as GET showed it ("***") means "keep the
 * stored one" (docs/api.md, Camera passwords), found in this order:
 *  1. the stored camera at the same place with the same login (protocol,
 *     host, port, user);
 *  2. else the first stored camera anywhere with that login: the list was
 *     reordered, a camera moved to another channel;
 *  3. else the stored camera at the same place, whatever changed of it (an
 *     edited address, port, protocol or user: the channel's camera edited),
 *     unless that camera itself moved (step 2 found it on another channel,
 *     standing there in place of the one stored there): its password stays
 *     with it, not with what took its place.
 * None of them: refused, the password must be sent. */
static int same_login(const cam_addr_t *a, const cam_addr_t *b)
{
    return !strcmp(a->protocol, b->protocol) && !strcmp(a->host, b->host) && cam_port(a) == cam_port(b) &&
           !strcmp(a->user, b->user);
}

/* Did the stored camera `k` move: a camera of the new list at another
 * place has its login, and is not the camera stored at that place. */
static int cam_moved(const vigil_config_t *nc, const vigil_config_t *old, int k)
{
    for (int j = 0; j < nc->n_cameras; ++j)
        if (j != k && nc->cameras[j].addr.protocol[0] && same_login(&nc->cameras[j].addr, &old->cameras[k].addr) &&
            !(j < old->n_cameras && same_login(&nc->cameras[j].addr, &old->cameras[j].addr)))
            return 1;
    return 0;
}

static const cam_addr_t *stored_login(const vigil_config_t *nc, const vigil_config_t *old, int i)
{
    const cam_addr_t *a = &nc->cameras[i].addr;
    if (i < old->n_cameras && same_login(a, &old->cameras[i].addr)) return &old->cameras[i].addr;
    for (int k = 0; k < old->n_cameras; ++k)
        if (same_login(a, &old->cameras[k].addr)) return &old->cameras[k].addr;
    if (i < old->n_cameras && old->cameras[i].addr.protocol[0] && !cam_moved(nc, old, i)) return &old->cameras[i].addr;
    return NULL;
}

/* A plugin's settings sent back as "***" are those of the plugin of that
 * id, wherever it stands in the list now: another's would hand it their
 * passwords. */
static int keep_plugins(vigil_config_t *c, const vigil_config_t *old, schema_errors_t *errs)
{
    int rc = 0;
    for (int i = 0; i < c->n_plugins; ++i) {
        config_plugin_t *p = &c->plugins[i];
        if (strcmp(p->settings, SCHEMA_REDACTED) != 0) continue;
        int k = 0;
        while (k < old->n_plugins && strcmp(old->plugins[k].id, p->id)) ++k;
        if (k < old->n_plugins) {
            snprintf(p->settings, sizeof p->settings, "%s", old->plugins[k].settings);
            continue;
        }
        char path[48];
        snprintf(path, sizeof path, "plugins[%d].settings", i);
        schema_error(errs, path, "*** keeps stored settings, and there are none of %s", p->id);
        rc = -1;
    }
    return rc;
}

static int resolve_secrets(vigil_config_t *nc, const vigil_config_t *old, schema_errors_t *errs)
{
    int rc = 0;
    for (int i = 0; i < nc->n_cameras; ++i) {
        cam_addr_t *a = &nc->cameras[i].addr;
        if (strcmp(a->password, SCHEMA_REDACTED) != 0) continue;
        const cam_addr_t *o = stored_login(nc, old, i);
        if (o) {
            snprintf(a->password, sizeof a->password, "%s", o->password);
        } else {
            char path[64];
            snprintf(path, sizeof path, "cameras[%d].password", i);
            schema_error(errs, path, "password \"***\" does not match a stored camera; send the password");
            rc = -1;
        }
    }
    /* A share's "***" is the stored share's of that name: the list may
     * have been reordered or shortened. */
    for (int i = 0; i < nc->n_nas; ++i) {
        config_nas_t *n = &nc->nas[i];
        if (strcmp(n->password, SCHEMA_REDACTED) != 0) continue;
        const config_nas_t *o = config_nas_find(old, n->name);
        if (o) {
            snprintf(n->password, sizeof n->password, "%s", o->password);
        } else {
            char path[64];
            snprintf(path, sizeof path, "nas[%d].password", i);
            schema_error(errs, path, "password \"***\" does not match a stored share of that name; send the password");
            rc = -1;
        }
    }
    /* A webhook's the same way, by its name; renamed (the web's editor
     * sends "***" under the new name), by its destination: the same URL,
     * sign-in and user, so the token goes to the place it went to. */
    for (int i = 0; i < nc->n_hooks; ++i) {
        config_hook_t *h = &nc->hooks[i];
        if (strcmp(h->token, SCHEMA_REDACTED) != 0) continue;
        int k = 0;
        while (k < old->n_hooks && strcmp(old->hooks[k].name, h->name)) ++k;
        /* Renamed: the one stored hook gone from the list (its name in no
         * new row) with that destination; two such: whose token is not
         * known, refused. */
        if (k == old->n_hooks) {
            int found = -1, n = 0;
            for (int j = 0; j < old->n_hooks; ++j) {
                const config_hook_t *o = &old->hooks[j];
                if (strcmp(o->url, h->url) || strcmp(o->auth, h->auth) || strcmp(o->user, h->user)) continue;
                int kept = 0;
                for (int m = 0; m < nc->n_hooks && !kept; ++m) kept = !strcmp(nc->hooks[m].name, o->name);
                if (kept) continue;
                found = j;
                ++n;
            }
            if (n == 1) k = found;
        }
        if (k < old->n_hooks) {
            snprintf(h->token, sizeof h->token, "%s", old->hooks[k].token);
        } else {
            char path[64];
            snprintf(path, sizeof path, "hooks[%d].token", i);
            schema_error(errs, path, "token \"***\" does not match a stored webhook of that name; send the token");
            rc = -1;
        }
    }
    /* An RTMP push's stream key the same way: by its name, renamed by
     * its server (the one stored push gone from the list with that
     * address); and only to the server it was for: a key "***" with
     * another server's host is refused (it would hand the key over). */
    for (int i = 0; i < nc->n_rtmp_push; ++i) {
        config_rtmp_push_t *p = &nc->rtmp_push[i];
        if (strcmp(p->key, SCHEMA_REDACTED) != 0) continue;
        int k = 0;
        while (k < old->n_rtmp_push && strcmp(old->rtmp_push[k].name, p->name)) ++k;
        if (k == old->n_rtmp_push) {
            int found = -1, n = 0;
            for (int j = 0; j < old->n_rtmp_push; ++j) {
                const config_rtmp_push_t *o = &old->rtmp_push[j];
                if (strcmp(o->url, p->url)) continue;
                int kept = 0;
                for (int m = 0; m < nc->n_rtmp_push && !kept; ++m) kept = !strcmp(nc->rtmp_push[m].name, o->name);
                if (kept) continue;
                found = j;
                ++n;
            }
            if (n == 1) k = found;
        }
        char path[64];
        snprintf(path, sizeof path, "rtmp_push[%d].key", i);
        rtmp_url_t a, b;
        char e[96];
        if (k == old->n_rtmp_push) {
            schema_error(errs, path, "key \"***\" does not match a stored push of that name; send the key");
            rc = -1;
        } else if (rtmp_url_parse(p->url, "k", &a, e, sizeof e) < 0 ||
                   rtmp_url_parse(old->rtmp_push[k].url, "k", &b, e, sizeof e) < 0 || strcasecmp(a.host, b.host) ||
                   a.tls != b.tls || a.port != b.port) {
            /* the same server: its name, port and TLS, so a stored key is
             * never sent elsewhere, nor in the clear after rtmps:// */
            schema_error(errs, path, "the server changed: send the key again (\"***\" keeps it for its own server)");
            rc = -1;
        } else {
            snprintf(p->key, sizeof p->key, "%s", old->rtmp_push[k].key);
        }
    }
    return rc;
}

/* Under g_write: save `nc` (checked) and make it the settings in force.
 * `whole`: it replaces the settings rather than changing them (an import,
 * a whole document): kept in step with itself, as a file loaded is. */
static config_rc_t commit_locked(vigil_config_t *nc, const char *what, int whole, schema_errors_t *errs)
{
    cfg_snap_t *was = snap_hold();
    if (was) config_rec_retire(&was->c, nc);
    config_trim(nc);
    char sync[400];
    if (recdet_sync(was && !whole ? &was->c : NULL, nc, sync, sizeof sync) > 0)
        vg_log("config: recorder detection follows its switches: %s", sync);
    snap_release(was);

    /* The copy the readers' snapshot would need, before the file is
     * replaced: after it, putting the new settings in force must not fail
     * (the file and what runs would differ until the next start). */
    cfg_snap_t *spare = g_snap_alloc(sizeof *spare);
    if (!spare) {
        vg_log("config: no memory for the new settings; not saved");
        schema_error(errs, "", "no memory for the new settings; not saved");
        return CONFIG_EIO;
    }
    char err[700];
    if (g_file_bad) {
        /* The file the user wrote failed to load; it is not replaced
         * unless a copy of it is kept. */
        char bad[300];
        snprintf(bad, sizeof bad, "%s.bad", g_path);
        if (keep_copy(g_path, bad, err, sizeof err) < 0) {
            vg_log("config: %s; not saving over it", err);
            schema_error(errs, "", "%s; not saving over it", err);
            free(spare);
            return CONFIG_EIO;
        }
        vg_log("the invalid %s is kept as %s", g_path, bad);
    }
    int saved = config_save_file(g_path, nc, err, sizeof err);
    if (saved < 0) {
        vg_log("config: %s", err);
        schema_error(errs, "", "%s", err);
        free(spare);
        return CONFIG_EIO;
    }
    /* Saved, or at least renamed into place (saved == 1): the new file is
     * what the next start reads, so it is also what runs now. Every
     * password in it is sealed: seal_later has nothing left to do. */
    plain_drop();
    pthread_mutex_lock(&g_lock);
    install_locked(nc, &spare);         /* cannot fail: the spare is there */
    g_file_bad = 0;
    ++g_gen;
    pthread_mutex_unlock(&g_lock);
    free(spare);                        /* not needed: changed in place */
    if (saved > 0) {
        vg_log("config: %s; it is in force, but may not survive a power cut", err);
        schema_error(errs, "", "%s; the configuration is in force, but may not survive a power cut", err);
        return CONFIG_EUNSYNCED;
    }
    vg_log("config: %s saved", what);
    return CONFIG_OK;
}

config_rc_t config_put_json(const char *section, const char *body, size_t len,
                            schema_errors_t *errs)
{
    return config_put_json_at(section, body, len, 0, errs);
}

static int mode_same(const config_mode_t *a, const config_mode_t *b)
{
    return a->analog == b->analog && a->ip == b->ip && !strcmp(a->analog_format, b->analog_format) &&
           !strcmp(a->ip_format, b->ip_format);
}

config_rc_t config_put_json_at(const char *section, const char *body, size_t len, unsigned gen,
                               schema_errors_t *errs)
{
    const schema_section_t *sec = NULL;
    if (section && !(sec = schema_section(&config_schema, section))) return CONFIG_ENOENT;

    char *text = malloc(len + 1);
    if (!text) {
        schema_error(errs, "", "out of memory");
        return CONFIG_EIO;
    }
    memcpy(text, body, len);
    text[len] = 0;
    cJSON *doc = parse_json(text, len, errs);
    free(text);
    if (!doc) return CONFIG_EINVAL;

    /* Two configurations: on the heap, not a caller's (an API thread's)
     * stack, which they would crowd with 36 cameras. */
    vigil_config_t *two = malloc(2 * sizeof *two);
    if (!two) {
        cJSON_Delete(doc);
        schema_error(errs, "", "out of memory");
        return CONFIG_EIO;
    }
    vigil_config_t *op = &two[0], *np = &two[1];
    pthread_mutex_lock(&g_write);
    unsigned cur = config_get(op);
    if (gen && cur != gen) {
        pthread_mutex_unlock(&g_write);
        free(two);
        cJSON_Delete(doc);
        schema_error(errs, "", "the configuration changed meanwhile (generation %u, now %u)", gen, cur);
        return CONFIG_ESTALE;
    }
    int rc;
    char note[400];
    note[0] = 0;
    int errs_before = errs->total;
    uint64_t snap = 0;
    if (sec && !strcmp(sec->key, "cameras") && cJSON_IsArray(doc) &&
        cameras_rec_upgrade(doc, &snap, note, sizeof note) > 0) {
        vg_log("config: cameras in an older form: %s", note);
        note[0] = 0;
    }
    if (sec && !strcmp(sec->key, "nas") && cJSON_IsArray(doc)) {
        nas_types(doc);
        if (nas_up_upgrade(doc, note, sizeof note) > 0) vg_log("config: an older nas list: %s", note);
    } else if (sec && !strcmp(sec->key, "cameras") && cJSON_IsArray(doc) &&
             cameras_upgrade(doc, NULL, errs, note, sizeof note) > 0)
        vg_log("config: cameras given as URLs (deprecated): %s", note);
    else if (sec && !strcmp(sec->key, "quota") && cJSON_IsArray(doc) && quota_upgrade(doc, note, sizeof note) > 0)
        vg_log("config: an older quota list: %s", note);
    else if (!sec && upgrade_doc(doc, NULL, errs, note, sizeof note) > 0) vg_log("config: an older document: %s", note);
    int bad_urls = errs->total > errs_before;
    if (sec) {
        *np = *op;
        rc = schema_section_from_json(&config_schema, sec, doc, np, 1, errs);
    } else {
        config_defaults(np);
        rc = schema_from_json(&config_schema, doc, np, 1, errs);
    }
    if (bad_urls) rc = -1;              /* a deprecated url that did not read */
    if (rc == 0 && snap) snap_events_cfg(np, snap);
    /* The mode moves channels and the memory split: it changes only
     * through config_replace (/api/v1/system/mode, Operation > Mode). A whole
     * document without it keeps it. */
    if (rc == 0 && !sec && !cJSON_GetObjectItemCaseSensitive(doc, "mode")) np->mode = op->mode;
    if (rc == 0 && !mode_same(&np->mode, &op->mode)) {
        schema_error(errs, "mode", "changed through /api/v1/system/mode (Operation > Mode): it moves channels and reboots");
        rc = -1;
    }
    /* What the store keeps of cameras taken off is vigild's, whatever a
     * client sent back of it. */
    if (rc == 0) snprintf(np->mode.rec_retired, sizeof np->mode.rec_retired, "%s", op->mode.rec_retired);
    cJSON_Delete(doc);
    /* What is sent must be UTF-8 (the file is YAML). Only what is sent:
     * a value loaded from an older .json file is not the client's to fix. */
    if (rc == 0) rc = schema_check_utf8(&config_schema, sec, np, errs);
    if (rc == 0) rc = resolve_secrets(np, op, errs);
    if (rc == 0) rc = keep_plugins(np, op, errs);
    if (rc == 0)
        for (int i = 0; i < config_schema.n_sections; ++i)
            if (!sec || sec == &config_schema.sections[i])
                schema_keep_secrets(&config_schema.sections[i], np, op);
    if (rc == 0) rc = schema_validate(&config_schema, np, errs);
    if (rc == 0) rc = config_check_p2p(np, errs);
    if (rc == 0) rc = config_check_plugins(np, errs);
    if (rc == 0) rc = config_check_rtmp(np, errs);
    if (rc == 0) rc = config_check_ports(np, errs);
    if (rc == 0) rc = config_check_targets(np, errs);
    if (rc == 0) rc = config_check_cameras(np, errs);
    if (rc == 0) rc = config_check_quotas(np, errs);
    if (rc == 0) rc = config_check_views(np, errs);
    if (rc == 0) rc = config_check_hooks(np, errs);
    if (rc == 0) rc = config_check_aliases(np, op, errs);
    if (rc == 0) rc = config_check_nas(np, errs);
    if (rc == 0) rc = check_listens(np, op, errs);
    if (rc < 0) {
        pthread_mutex_unlock(&g_write);
        free(two);
        return CONFIG_EINVAL;
    }
    config_rc_t r = commit_locked(np, section ? section : "configuration", !section, errs);
    pthread_mutex_unlock(&g_write);
    if (r == CONFIG_OK || r == CONFIG_EUNSYNCED) oplog_config_saved(section, op, np);
    free(two);
    return r;
}

static config_rc_t camera_analog(int ch, const int *pic, const char *proto, const char *sig, schema_errors_t *errs);

config_rc_t config_camera_analog(int ch, const int *pic, const char *proto, schema_errors_t *errs)
{
    return camera_analog(ch, pic, proto, NULL, errs);
}

config_rc_t config_camera_signal(int ch, const char *signal, schema_errors_t *errs)
{
    return signal ? camera_analog(ch, NULL, NULL, signal, errs) : CONFIG_EINVAL;
}

static config_rc_t camera_analog(int ch, const int *pic, const char *proto, const char *sig, schema_errors_t *errs)
{
    if (ch < 0 || ch >= CHANNEL_MAX) return CONFIG_EINVAL;
    for (int w = 0; pic && w < 7; ++w)
        if (pic[w] < 0 || pic[w] > 100) return CONFIG_EINVAL;
    /* Not static: a DVR board's Linux has a few MB, kept only while used. */
    vigil_config_t *nc = malloc(sizeof *nc);
    if (!nc) return CONFIG_EIO;
    pthread_mutex_lock(&g_write);
    config_get(nc);
    config_rc_t r = CONFIG_OK;
    if (ch >= nc->n_cameras) {
        r = CONFIG_ENOENT;
    } else {
        config_camera_t *cam = &nc->cameras[ch];
        if (pic) memcpy(cam->pic, pic, sizeof cam->pic);
        if (proto) snprintf(cam->coax_protocol, sizeof cam->coax_protocol, "%s", proto);
        if (sig) snprintf(cam->signal, sizeof cam->signal, "%s", sig);
        if (schema_validate(&config_schema, nc, errs) < 0) {
            r = CONFIG_EINVAL;
        } else {
            char what[48];
            snprintf(what, sizeof what, "cameras[%d] %s", ch, sig ? "signal" : "picture");
            r = commit_locked(nc, what, 0, errs);
        }
    }
    pthread_mutex_unlock(&g_write);
    free(nc);
    return r;
}

config_rc_t config_replace(const vigil_config_t *c, schema_errors_t *errs) { return config_replace_at(c, 0, errs); }

config_rc_t config_replace_at(const vigil_config_t *c, unsigned gen, schema_errors_t *errs)
{
    vigil_config_t *two = malloc(2 * sizeof *two);
    if (!two) {
        schema_error(errs, "", "out of memory");
        return CONFIG_EIO;
    }
    vigil_config_t *op = &two[0], *np = &two[1];
    *np = *c;
    pthread_mutex_lock(&g_write);
    unsigned cur = config_get(op);
    if (gen && cur != gen) {
        pthread_mutex_unlock(&g_write);
        secret_wipe(two, 2 * sizeof *two);
        free(two);
        schema_error(errs, "", "the configuration changed meanwhile (generation %u, now %u)", gen, cur);
        return CONFIG_ESTALE;
    }
    int rc = schema_check_utf8(&config_schema, NULL, np, errs);
    if (rc == 0) rc = schema_validate(&config_schema, np, errs);
    if (rc == 0) rc = config_check_p2p(np, errs);
    if (rc == 0) rc = config_check_plugins(np, errs);
    if (rc == 0) rc = config_check_rtmp(np, errs);
    if (rc == 0) rc = config_check_ports(np, errs);
    if (rc == 0) rc = config_check_targets(np, errs);
    if (rc == 0) rc = config_check_cameras(np, errs);
    if (rc == 0) rc = config_check_quotas(np, errs);
    if (rc == 0) rc = config_check_views(np, errs);
    if (rc == 0) rc = config_check_hooks(np, errs);
    if (rc == 0) rc = config_check_aliases(np, op, errs);
    if (rc == 0) rc = config_check_nas(np, errs);
    if (rc == 0) rc = check_listens(np, op, errs);
    if (rc < 0) {
        pthread_mutex_unlock(&g_write);
        free(two);
        return CONFIG_EINVAL;
    }
    /* Everything is replaced: a sealed value kept from a lost key belongs
     * to settings that are gone. */
    pthread_mutex_lock(&g_kept_lock);
    kept_t *kept = g_kept;
    g_kept = NULL;
    pthread_mutex_unlock(&g_kept_lock);
    config_rc_t r = commit_locked(np, "configuration (replaced)", 1, errs);
    pthread_mutex_lock(&g_kept_lock);
    if (r == CONFIG_EIO && !g_kept) g_kept = kept;      /* nothing changed: still the file's */
    else kept_free(kept);
    pthread_mutex_unlock(&g_kept_lock);
    pthread_mutex_unlock(&g_write);
    if (r == CONFIG_OK || r == CONFIG_EUNSYNCED) oplog_config_saved(NULL, op, np);
    free(two);
    return r;
}

char *config_get_json(const char *section, int redact)
{
    const schema_section_t *sec = NULL;
    if (section && !(sec = schema_section(&config_schema, section))) return NULL;
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return NULL;
    config_get(c);
    cJSON *doc = sec ? schema_section_to_json(sec, c, redact) : schema_to_json(&config_schema, c, redact);
    free(c);
    char *text = doc ? cJSON_Print(doc) : NULL;
    cJSON_Delete(doc);
    return text;
}

char *config_schema_json(void)
{
    cJSON *doc = schema_describe(&config_schema);
    char *text = doc ? cJSON_Print(doc) : NULL;
    cJSON_Delete(doc);
    return text;
}
