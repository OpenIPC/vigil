/* SPDX-License-Identifier: GPL-3.0-or-later */
/* detect.c — the cameras' detection settings (detect.h): the channels'
 * cameras, the calls to them one at a time, the UI's worker, the checks
 * and the API's JSON. The protocols are detect_netip.c and
 * detect_onvif.c. */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "detect.h"
#include "log.h"
#include "vg_thread.h"

#define QUEUE 8

const char *det_backend_name(det_backend_t b)
{
    return b == DET_BACKEND_NETIP ? "netip" : b == DET_BACKEND_ONVIF ? "onvif" : b == DET_BACKEND_DAHUA ? "dahua"
         : b == DET_BACKEND_ISAPI ? "isapi" : "";
}

static const char *const DIRS[] = { "both", "a_to_b", "b_to_a" };
const char *det_dir_name(int dir) { return dir >= 0 && dir < 3 ? DIRS[dir] : "both"; }

int det_dir_parse(const char *s)
{
    for (int i = 0; s && i < 3; ++i)
        if (!strcmp(s, DIRS[i])) return i;
    return -1;
}

const char *det_state_name(det_state_t s)
{
    static const char *const n[] = { "off", "idle", "busy", "ready", "none", "error" };
    return (unsigned)s < sizeof n / sizeof n[0] ? n[s] : "error";
}

int det_kind_of(const char *name)
{
    for (int k = 0; name && k < DET_KINDS; ++k)
        if (!strcmp(name, ch_event_name(k))) return k;
    return -1;
}

int det_sens_snap(int v, int step)
{
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    if (step <= 1) return v;
    int s = (v + step / 2) / step * step;
    return s > 100 ? 100 : s;
}

/* ---- the checks ------------------------------------------------------------------------- */

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static void said(int *rc, char *why, size_t cap, const char *what)
{
    if (*rc == 0 && why && cap) snprintf(why, cap, "%s", what);
    if (*rc == 0) *rc = 1;
}

static int pt_fix(det_pt_t *p)
{
    int x = clampi(p->x, 0, DET_COORD), y = clampi(p->y, 0, DET_COORD), changed = x != p->x || y != p->y;
    p->x = x;
    p->y = y;
    return changed;
}

int det_check(const det_caps_t *caps, const det_set_t *cur, det_set_t *s, char *why, size_t cap)
{
    int rc = 0;
    if (why && cap) why[0] = 0;
    unsigned keep = caps->supported & ~caps->switchable;
    unsigned en = (s->enabled & caps->switchable) | ((cur ? cur->enabled : 0) & keep);
    if (en != s->enabled) said(&rc, why, cap, "kinds the camera cannot switch here keep their state");
    s->enabled = en;
    for (int k = 0; k < DET_KINDS; ++k) {
        if (!(caps->sensitive & (1u << k))) {
            s->sens[k] = cur ? cur->sens[k] : -1;
            continue;
        }
        if (s->sens[k] < 0) {
            s->sens[k] = cur ? cur->sens[k] : 50;
            continue;
        }
        int v = det_sens_snap(s->sens[k], caps->sens_step[k]);
        if (v != s->sens[k]) said(&rc, why, cap, "a sensitivity moved to the camera's nearest step");
        s->sens[k] = v;
    }
    if (caps->cols > 0 && caps->rows > 0) {
        uint32_t mask = caps->cols >= 32 ? 0xFFFFFFFFu : (1u << caps->cols) - 1;
        for (int r = 0; r < DET_GRID_MAX; ++r) {
            uint32_t v = r < caps->rows ? s->grid[r] & mask : 0;
            if (v != s->grid[r]) said(&rc, why, cap, "the grid cut to the camera's cells");
            s->grid[r] = v;
        }
    } else {
        if (cur) memcpy(s->grid, cur->grid, sizeof s->grid);
        else memset(s->grid, 0, sizeof s->grid);
    }
    if (s->n_lines < 0 || s->n_fields < 0) {
        if (why && cap) snprintf(why, cap, "a negative count");
        return -1;
    }
    if (caps->max_lines <= 0) {
        s->n_lines = cur ? cur->n_lines : 0;
        if (cur) memcpy(s->lines, cur->lines, sizeof s->lines);
    } else if (s->n_lines > caps->max_lines) {
        if (why && cap) snprintf(why, cap, "the camera takes at most %d line%s", caps->max_lines,
                                 caps->max_lines == 1 ? "" : "s");
        return -1;
    }
    for (int i = 0; caps->max_lines > 0 && i < s->n_lines; ++i) {
        det_line_t *l = &s->lines[i];
        if (pt_fix(&l->a) | pt_fix(&l->b)) said(&rc, why, cap, "a line's end moved inside the picture");
        if (l->a.x == l->b.x && l->a.y == l->b.y) {
            if (why && cap) snprintf(why, cap, "line %d has no length", i + 1);
            return -1;
        }
        if (l->dir < DET_DIR_BOTH || l->dir > DET_DIR_BA) l->dir = DET_DIR_BOTH;
        if (!caps->line_dir && l->dir != DET_DIR_BOTH) {
            l->dir = DET_DIR_BOTH;
            said(&rc, why, cap, "the camera counts a line both ways");
        }
    }
    if (caps->max_fields <= 0) {
        s->n_fields = cur ? cur->n_fields : 0;
        if (cur) memcpy(s->fields, cur->fields, sizeof s->fields);
    } else if (s->n_fields > caps->max_fields) {
        if (why && cap) snprintf(why, cap, "the camera takes at most %d field%s", caps->max_fields,
                                 caps->max_fields == 1 ? "" : "s");
        return -1;
    }
    /* A line crossed or a field entered is on while there is one. */
    if (caps->max_lines > 0 && !s->n_lines && (s->enabled & CH_EV_LINE)) s->enabled &= ~(unsigned)CH_EV_LINE;
    if (caps->max_fields > 0 && !s->n_fields && (s->enabled & CH_EV_INTRUSION))
        s->enabled &= ~(unsigned)CH_EV_INTRUSION;
    if (caps->max_shapes > 0 && (caps->max_lines > 0 || caps->max_fields > 0) &&
        s->n_lines + s->n_fields > caps->max_shapes) {
        if (why && cap) snprintf(why, cap, "the camera takes %d lines and fields together", caps->max_shapes);
        return -1;
    }
    static const det_alarm_t none;
    const det_alarm_t *was = cur ? &cur->alarm : &none;
    det_alarm_t *al = &s->alarm;
    al->siren = caps->siren ? al->siren != 0 : was->siren;
    al->light = caps->light ? al->light != 0 : was->light;
    al->traces = caps->traces ? al->traces != 0 : was->traces;
    if (!caps->repeat) al->repeat = was->repeat;
    else if (al->repeat != clampi(al->repeat, 0, DET_REPEAT_MAX)) {
        al->repeat = clampi(al->repeat, 0, DET_REPEAT_MAX);
        said(&rc, why, cap, "the warning's repeat put in its range");
    }
    int known = al->sound == was->sound;
    for (int i = 0; i < caps->n_sounds; ++i) known |= caps->sounds[i].id == al->sound;
    if (!caps->n_sounds) al->sound = was->sound;
    else if (!known) {
        if (why && cap) snprintf(why, cap, "the camera has no such sound");
        return -1;
    }
    int most = caps->field_pts > 0 && caps->field_pts <= DET_PTS_MAX ? caps->field_pts : DET_PTS_MAX;
    for (int i = 0; caps->max_fields > 0 && i < s->n_fields; ++i) {
        det_field_t *f = &s->fields[i];
        if (f->n < 3 || f->n > most) {
            if (why && cap) snprintf(why, cap, "field %d: 3 to %d points (has %d)", i + 1, most, f->n);
            return -1;
        }
        for (int k = 0; k < f->n; ++k)
            if (pt_fix(&f->p[k])) said(&rc, why, cap, "a field's corner moved inside the picture");
    }
    return rc;
}

/* Coordinates the protocols round (XM's 0..8191, ONVIF's -1..1 in text)
 * come back a little off: so near is the same. */
static int pt_near(det_pt_t a, det_pt_t b) { return abs(a.x - b.x) <= 8 && abs(a.y - b.y) <= 8; }

static int line_near(const det_caps_t *caps, const det_line_t *a, const det_line_t *b)
{
    return pt_near(a->a, b->a) && pt_near(a->b, b->b) && (!caps->line_dir || a->dir == b->dir);
}

static int field_near(const det_field_t *a, const det_field_t *b)
{
    int same = a->n == b->n;
    for (int k = 0; same && k < a->n; ++k) same = pt_near(a->p[k], b->p[k]);
    return same;
}

static void addf(char *out, size_t cap, size_t *o, int *n, const char *fmt, ...)
    __attribute__((format(printf, 5, 6)));
static void addf(char *out, size_t cap, size_t *o, int *n, const char *fmt, ...)
{
    ++*n;
    if (*o + 1 >= cap) return;
    if (*o) {
        int m = snprintf(out + *o, cap - *o, ", ");
        if (m > 0) *o += (size_t)m;
        if (*o + 1 >= cap) {
            *o = cap - 1;
            return;
        }
    }
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(out + *o, cap - *o, fmt, ap);
    va_end(ap);
    if (m > 0) *o += (size_t)m;
    if (*o >= cap) *o = cap - 1;
}

int det_diff(const det_caps_t *caps, const det_set_t *want, const det_set_t *got, char *out, size_t cap)
{
    size_t o = 0;
    int n = 0;
    if (cap) out[0] = 0;
    for (int k = 0; k < DET_KINDS; ++k) {
        unsigned b = 1u << k;
        if ((caps->switchable & b) && (want->enabled & b) != (got->enabled & b))
            addf(out, cap, &o, &n, "%s %s", ch_event_name(k), got->enabled & b ? "on" : "off");
        if ((caps->sensitive & b) && want->sens[k] >= 0 && got->sens[k] >= 0 &&
            det_sens_snap(want->sens[k], caps->sens_step[k]) != det_sens_snap(got->sens[k], caps->sens_step[k]))
            addf(out, cap, &o, &n, "%s sensitivity %d -> %d", ch_event_name(k), want->sens[k], got->sens[k]);
    }
    if (caps->cols > 0 && caps->rows > 0 && memcmp(want->grid, got->grid, sizeof want->grid))
        addf(out, cap, &o, &n, "motion grid");
    /* Of a kind that is off a camera lists more (its rules not in use): the
     * ones asked for are there. */
    unsigned off = ~(want->enabled | got->enabled) & caps->switchable;
    if (caps->max_lines > 0) {
        if ((off & CH_EV_LINE) && want->n_lines < got->n_lines) {
            for (int i = 0; i < want->n_lines; ++i) {
                int there = 0;
                for (int k = 0; k < got->n_lines; ++k) there |= line_near(caps, &want->lines[i], &got->lines[k]);
                if (!there) addf(out, cap, &o, &n, "line %d", i + 1);
            }
        } else if (want->n_lines != got->n_lines) {
            addf(out, cap, &o, &n, "lines %d -> %d", want->n_lines, got->n_lines);
        } else {
            for (int i = 0; i < want->n_lines; ++i)
                if (!line_near(caps, &want->lines[i], &got->lines[i])) addf(out, cap, &o, &n, "line %d", i + 1);
        }
    }
    if (caps->max_fields > 0) {
        if ((off & CH_EV_INTRUSION) && want->n_fields < got->n_fields) {
            for (int i = 0; i < want->n_fields; ++i) {
                int there = 0;
                for (int k = 0; k < got->n_fields; ++k) there |= field_near(&want->fields[i], &got->fields[k]);
                if (!there) addf(out, cap, &o, &n, "field %d", i + 1);
            }
        } else if (want->n_fields != got->n_fields) {
            addf(out, cap, &o, &n, "fields %d -> %d", want->n_fields, got->n_fields);
        } else {
            for (int i = 0; i < want->n_fields; ++i)
                if (!field_near(&want->fields[i], &got->fields[i])) addf(out, cap, &o, &n, "field %d", i + 1);
        }
    }
    const det_alarm_t *wa = &want->alarm, *ga = &got->alarm;
    if (caps->siren && wa->siren != ga->siren) addf(out, cap, &o, &n, "siren %s", ga->siren ? "on" : "off");
    if (caps->n_sounds && wa->sound != ga->sound) addf(out, cap, &o, &n, "sound %d -> %d", wa->sound, ga->sound);
    if (caps->repeat && wa->repeat != ga->repeat) addf(out, cap, &o, &n, "repeat %d -> %d", wa->repeat, ga->repeat);
    if (caps->light && wa->light != ga->light) addf(out, cap, &o, &n, "light %s", ga->light ? "on" : "off");
    if (caps->traces && wa->traces != ga->traces) addf(out, cap, &o, &n, "traces %s", ga->traces ? "on" : "off");
    return n;
}

/* ---- the channels ------------------------------------------------------------------------- */

typedef struct {
    pthread_mutex_t call;               /* one call to the camera at a time */
    det_camera_t    cam;                /* under g_mu */
    det_info_t      info;               /* under g_mu */
    int             queued;             /* jobs waiting or running for it */
} chan_t;

typedef struct {
    int       ch, write;
    det_set_t want;
} job_t;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cv = PTHREAD_COND_INITIALIZER;
static pthread_once_t  g_once = PTHREAD_ONCE_INIT;
static chan_t          g_ch[DET_CH_MAX];
static int             g_n;
static const det_ops_t *g_test_ops;
static job_t           g_q[QUEUE];
static int             g_qh, g_qn, g_worker, g_quit_flag;
static volatile int    g_quit;
static pthread_t       g_thread;

static void init_once(void)
{
    for (int i = 0; i < DET_CH_MAX; ++i) pthread_mutex_init(&g_ch[i].call, NULL);
}

void det_set_ops_for_tests(const det_ops_t *ops) { g_test_ops = ops; }

void det_apply(const det_camera_t *cams, int n)
{
    pthread_once(&g_once, init_once);
    if (n > DET_CH_MAX) n = DET_CH_MAX;
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < DET_CH_MAX; ++i) {
        det_camera_t c;
        memset(&c, 0, sizeof c);
        if (i < n) c = cams[i];
        chan_t *ch = &g_ch[i];
        if (memcmp(&c, &ch->cam, sizeof c)) {
            ch->cam = c;
            unsigned gen = ch->info.gen;
            memset(&ch->info, 0, sizeof ch->info);
            ch->info.state = cam_addr_set(&c.addr) && c.enabled ? DET_IDLE : DET_OFF;
            ch->info.verified = -1;
            ch->info.gen = gen + 1;
        }
    }
    g_n = n;
    pthread_mutex_unlock(&g_mu);
}

void det_forget(int ch)
{
    if (ch < 0 || ch >= DET_CH_MAX) return;
    pthread_mutex_lock(&g_mu);
    det_info_t *i = &g_ch[ch].info;
    if (i->state != DET_OFF) {
        unsigned gen = i->gen;
        memset(i, 0, sizeof *i);
        i->state = DET_IDLE;
        i->verified = -1;
        i->gen = gen + 1;
    }
    pthread_mutex_unlock(&g_mu);
}

/* Which backend a camera takes (detect.h). */
static det_backend_t backend_of(const det_camera_t *c)
{
    if (!strcmp(c->events, "netip")) return DET_BACKEND_NETIP;
    if (!strcmp(c->events, "onvif")) return DET_BACKEND_ONVIF;
    if (cam_is(&c->addr, "netip")) return DET_BACKEND_NETIP;
    if (cam_is(&c->addr, "dahua")) return DET_BACKEND_DAHUA;
    if (cam_is(&c->addr, "hikvision")) return DET_BACKEND_ISAPI;
    return cam_by_onvif(&c->addr) ? DET_BACKEND_ONVIF : DET_BACKEND_NONE;
}

static const det_ops_t *ops_of(det_backend_t b)
{
    if (g_test_ops) return g_test_ops;
    return b == DET_BACKEND_NETIP ? &det_netip_ops : b == DET_BACKEND_DAHUA ? &det_dahua_ops
         : b == DET_BACKEND_ISAPI ? &det_hik_ops : &det_onvif_ops;
}

static void wipe(void *p, size_t n)
{
    volatile unsigned char *q = p;
    while (n--) *q++ = 0;
}

/* The camera of channel `ch` now: 0, or -1 (none, off). */
static int camera(int ch, det_camera_t *out)
{
    pthread_mutex_lock(&g_mu);
    int ok = ch >= 0 && ch < g_n && cam_addr_set(&g_ch[ch].cam.addr) && g_ch[ch].cam.enabled;
    if (ok) *out = g_ch[ch].cam;
    pthread_mutex_unlock(&g_mu);
    return ok ? 0 : -1;
}

int det_camera(int ch, det_camera_t *out) { return camera(ch, out); }

/* Keep what a call found, unless the camera was changed meanwhile. */
static void publish(int ch, const det_camera_t *cam, det_info_t *i)
{
    pthread_mutex_lock(&g_mu);
    chan_t *c = &g_ch[ch];
    if (!memcmp(&c->cam, cam, sizeof *cam)) {
        i->gen = c->info.gen + 1;
        c->info = *i;
    }
    pthread_mutex_unlock(&g_mu);
}

static void do_read(const det_camera_t *cam, int ch, det_info_t *out)
{
    det_backend_t b = backend_of(cam);
    det_info_t i;
    memset(&i, 0, sizeof i);
    i.backend = b;
    i.verified = -1;
    for (int k = 0; k < DET_KINDS; ++k) i.set.sens[k] = -1;
    int rc = 1;
    if (b == DET_BACKEND_NONE) snprintf(i.error, sizeof i.error, "vigil cannot set detection over this camera's protocol");
    else rc = ops_of(b)->read(cam, ch, &g_quit, &i.caps, &i.set, i.error, sizeof i.error);
    i.state = rc == 0 ? DET_READY : rc > 0 ? DET_NONE : DET_ERROR;
    if (rc == 0) i.error[0] = 0;
    *out = i;
}

int det_read(int ch, det_info_t *out)
{
    pthread_once(&g_once, init_once);
    det_camera_t cam;
    memset(out, 0, sizeof *out);
    out->verified = -1;
    if (ch < 0 || ch >= DET_CH_MAX) return -1;
    if (camera(ch, &cam) < 0) {
        out->state = DET_OFF;
        snprintf(out->error, sizeof out->error, "no camera on this channel, or it is disabled");
        return 0;
    }
    pthread_mutex_lock(&g_ch[ch].call);
    do_read(&cam, ch, out);
    pthread_mutex_unlock(&g_ch[ch].call);
    publish(ch, &cam, out);
    wipe(&cam, sizeof cam);
    return 0;
}

/* det_write and det_update: `want` written, or `merge` run on what the
 * camera has now (read under the channel's lock) and that written. */
static int write_with(int ch, const det_set_t *want, det_merge_fn merge, void *ctx, det_info_t *out);

int det_write(int ch, const det_set_t *want, det_info_t *out)
{
    return write_with(ch, want, NULL, NULL, out);
}

int det_update(int ch, det_merge_fn merge, void *ctx, det_info_t *out)
{
    return write_with(ch, NULL, merge, ctx, out);
}

static int write_with(int ch, const det_set_t *want, det_merge_fn merge, void *ctx, det_info_t *out)
{
    pthread_once(&g_once, init_once);
    det_camera_t cam;
    memset(out, 0, sizeof *out);
    out->verified = -1;
    if (ch < 0 || ch >= DET_CH_MAX) return -2;
    if (camera(ch, &cam) < 0) {
        out->state = DET_OFF;
        snprintf(out->error, sizeof out->error, "no camera on this channel, or it is disabled");
        return -1;
    }
    pthread_mutex_lock(&g_ch[ch].call);
    /* What the camera can take is what it says now, not what it said
     * when the settings were read. */
    det_info_t before;
    do_read(&cam, ch, &before);
    int rc = -1;
    if (before.state != DET_READY) {
        *out = before;
    } else {
        det_set_t w = want ? *want : before.set;
        char why[160] = "";
        int c = merge && merge(ctx, &before.caps, &w, why, sizeof why) < 0 ? -1
              : det_check(&before.caps, &before.set, &w, why, sizeof why);
        if (c < 0) {
            *out = before;
            snprintf(out->error, sizeof out->error, "%s", why);
        } else {
            det_backend_t b = backend_of(&cam);
            char err[160] = "";
            int wr = ops_of(b)->write(&cam, ch, &g_quit, &w, err, sizeof err);
            vg_log("detection: CAM%d: settings written over %s%s%s", ch + 1, det_backend_name(b), wr ? ": " : "",
                   wr ? err : "");
            if (wr != 0) {
                *out = before;
                snprintf(out->error, sizeof out->error, "%s", err[0] ? err : "the camera refused the settings");
            } else {
                do_read(&cam, ch, out);
                if (out->state == DET_READY) {
                    int d = det_diff(&out->caps, &w, &out->set, out->mismatch, sizeof out->mismatch);
                    out->verified = d == 0;
                    if (d) vg_log("detection: CAM%d: the camera reads back otherwise: %s", ch + 1, out->mismatch);
                } else {
                    out->verified = 0;
                    snprintf(out->mismatch, sizeof out->mismatch, "could not read it back: %.130s", out->error);
                    out->state = DET_READY;
                    out->caps = before.caps;
                    out->set = w;
                }
                rc = 0;
            }
        }
    }
    pthread_mutex_unlock(&g_ch[ch].call);
    publish(ch, &cam, out);
    wipe(&cam, sizeof cam);
    return rc;
}

/* ---- the UI's worker --------------------------------------------------------------------- */

static void *worker(void *arg)
{
    vg_thread_name("detect");
    (void)arg;
    pthread_mutex_lock(&g_mu);
    for (;;) {
        while (!g_qn && !g_quit_flag) pthread_cond_wait(&g_cv, &g_mu);
        if (g_quit_flag) break;
        job_t j = g_q[g_qh];
        g_qh = (g_qh + 1) % QUEUE;
        --g_qn;
        pthread_mutex_unlock(&g_mu);
        det_info_t i;
        if (j.write) det_write(j.ch, &j.want, &i);
        else det_read(j.ch, &i);
        pthread_mutex_lock(&g_mu);
        if (g_ch[j.ch].queued > 0) --g_ch[j.ch].queued;
    }
    pthread_mutex_unlock(&g_mu);
    return NULL;
}

static int enqueue(int ch, int write, const det_set_t *want)
{
    pthread_once(&g_once, init_once);
    if (ch < 0 || ch >= DET_CH_MAX) return -1;
    pthread_mutex_lock(&g_mu);
    int rc = -1;
    if (ch < g_n && g_qn < QUEUE && !g_quit_flag) {
        if (!g_worker && pthread_create(&g_thread, NULL, worker, NULL) == 0) g_worker = 1;
        if (g_worker) {
            job_t *j = &g_q[(g_qh + g_qn) % QUEUE];
            memset(j, 0, sizeof *j);
            j->ch = ch;
            j->write = write;
            if (want) j->want = *want;
            ++g_qn;
            ++g_ch[ch].queued;
            pthread_cond_signal(&g_cv);
            rc = 0;
        }
    }
    pthread_mutex_unlock(&g_mu);
    return rc;
}

int det_request_read(int ch) { return enqueue(ch, 0, NULL); }
int det_request_write(int ch, const det_set_t *want) { return enqueue(ch, 1, want); }

void det_poll(int ch, det_info_t *out)
{
    memset(out, 0, sizeof *out);
    out->verified = -1;
    if (ch < 0 || ch >= DET_CH_MAX) return;
    pthread_mutex_lock(&g_mu);
    *out = g_ch[ch].info;
    if (g_ch[ch].queued) out->state = DET_BUSY;
    pthread_mutex_unlock(&g_mu);
}

void det_shutdown(void)
{
    pthread_mutex_lock(&g_mu);
    g_quit_flag = 1;
    g_quit = 1;
    int had = g_worker;
    g_worker = 0;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
    if (had) pthread_join(g_thread, NULL);
    pthread_mutex_lock(&g_mu);
    g_qn = 0;
    g_quit_flag = 0;
    g_quit = 0;
    for (int i = 0; i < DET_CH_MAX; ++i) g_ch[i].queued = 0;
    pthread_mutex_unlock(&g_mu);
}

/* ---- JSON ----------------------------------------------------------------------------- */

static cJSON *kinds_json(unsigned bits)
{
    cJSON *a = cJSON_CreateArray();
    for (int k = 0; k < DET_KINDS; ++k)
        if (bits & (1u << k)) cJSON_AddItemToArray(a, cJSON_CreateString(ch_event_name(k)));
    return a;
}

static cJSON *pt_json(det_pt_t p)
{
    double v[2] = { p.x / (double)DET_COORD, p.y / (double)DET_COORD };
    return cJSON_CreateDoubleArray(v, 2);
}

cJSON *det_set_json(const det_caps_t *caps, const det_set_t *s)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddItemToObject(o, "enabled", kinds_json(s->enabled & caps->supported));
    cJSON *sens = cJSON_AddObjectToObject(o, "sensitivity");
    for (int k = 0; k < DET_KINDS; ++k)
        if ((caps->sensitive & (1u << k)) && s->sens[k] >= 0) cJSON_AddNumberToObject(sens, ch_event_name(k), s->sens[k]);
    if (caps->cols > 0 && caps->rows > 0) {
        cJSON *g = cJSON_AddArrayToObject(o, "motion_region");
        char row[DET_GRID_MAX + 1];
        for (int r = 0; r < caps->rows; ++r) {
            for (int c = 0; c < caps->cols; ++c) row[c] = s->grid[r] >> c & 1 ? '1' : '0';
            row[caps->cols] = 0;
            cJSON_AddItemToArray(g, cJSON_CreateString(row));
        }
    }
    if (caps->max_lines > 0) {
        cJSON *a = cJSON_AddArrayToObject(o, "lines");
        for (int i = 0; i < s->n_lines; ++i) {
            cJSON *l = cJSON_CreateObject();
            cJSON_AddItemToObject(l, "a", pt_json(s->lines[i].a));
            cJSON_AddItemToObject(l, "b", pt_json(s->lines[i].b));
            cJSON_AddStringToObject(l, "direction", det_dir_name(s->lines[i].dir));
            cJSON_AddItemToArray(a, l);
        }
    }
    if (caps->max_fields > 0) {
        cJSON *a = cJSON_AddArrayToObject(o, "fields");
        for (int i = 0; i < s->n_fields; ++i) {
            cJSON *f = cJSON_CreateArray();
            for (int k = 0; k < s->fields[i].n; ++k) cJSON_AddItemToArray(f, pt_json(s->fields[i].p[k]));
            cJSON_AddItemToArray(a, f);
        }
    }
    if (caps->siren || caps->light) {
        cJSON *a = cJSON_AddObjectToObject(o, "alarm");
        if (caps->siren) cJSON_AddBoolToObject(a, "siren", s->alarm.siren);
        if (caps->n_sounds) cJSON_AddNumberToObject(a, "sound", s->alarm.sound);
        if (caps->repeat) cJSON_AddNumberToObject(a, "repeat", s->alarm.repeat);
        if (caps->light) cJSON_AddBoolToObject(a, "light", s->alarm.light);
    }
    if (caps->traces) cJSON_AddBoolToObject(o, "traces", s->alarm.traces);
    return o;
}

cJSON *det_info_json(int ch, const det_info_t *i)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "channel", ch);
    cJSON_AddStringToObject(o, "state", det_state_name(i->state));
    cJSON_AddStringToObject(o, "backend", det_backend_name(i->backend));
    cJSON_AddStringToObject(o, "error", i->error);
    if (i->state != DET_READY) return o;
    const det_caps_t *c = &i->caps;
    cJSON_AddItemToObject(o, "supported", kinds_json(c->supported));
    cJSON *e = cJSON_AddObjectToObject(o, "editable");
    cJSON_AddItemToObject(e, "enabled", kinds_json(c->switchable));
    cJSON *sens = cJSON_AddObjectToObject(e, "sensitivity");
    for (int k = 0; k < DET_KINDS; ++k)
        if (c->sensitive & (1u << k)) cJSON_AddNumberToObject(sens, ch_event_name(k), c->sens_step[k]);
    if (c->cols > 0 && c->rows > 0) {
        cJSON *g = cJSON_AddObjectToObject(e, "motion_region");
        cJSON_AddNumberToObject(g, "columns", c->cols);
        cJSON_AddNumberToObject(g, "rows", c->rows);
    }
    cJSON_AddNumberToObject(e, "lines", c->max_lines);
    cJSON_AddBoolToObject(e, "line_direction", c->line_dir);
    cJSON_AddNumberToObject(e, "fields", c->max_fields);
    cJSON_AddNumberToObject(e, "field_points", c->max_fields > 0 ? c->field_pts : 0);
    if (c->max_shapes > 0) cJSON_AddNumberToObject(e, "lines_and_fields", c->max_shapes);
    if (c->siren || c->light) {
        cJSON *a = cJSON_AddObjectToObject(e, "alarm");
        cJSON_AddBoolToObject(a, "siren", c->siren);
        cJSON *l = cJSON_AddArrayToObject(a, "sounds");
        for (int k = 0; k < c->n_sounds; ++k) {
            cJSON *n = cJSON_CreateObject();
            cJSON_AddNumberToObject(n, "id", c->sounds[k].id);
            cJSON_AddStringToObject(n, "name", c->sounds[k].name);
            cJSON_AddItemToArray(l, n);
        }
        cJSON_AddNumberToObject(a, "repeat", c->repeat ? DET_REPEAT_MAX : 0);
        cJSON_AddBoolToObject(a, "light", c->light);
    }
    cJSON_AddBoolToObject(e, "traces", c->traces);
    cJSON_AddItemToObject(o, "settings", det_set_json(c, &i->set));
    if (i->verified >= 0) {
        cJSON_AddBoolToObject(o, "verified", i->verified);
        cJSON_AddStringToObject(o, "mismatch", i->mismatch);
    }
    return o;
}

static int pt_from(const cJSON *a, det_pt_t *p)
{
    if (!cJSON_IsArray(a) || cJSON_GetArraySize(a) != 2) return -1;
    const cJSON *x = cJSON_GetArrayItem(a, 0), *y = cJSON_GetArrayItem(a, 1);
    if (!cJSON_IsNumber(x) || !cJSON_IsNumber(y) || x->valuedouble < 0 || x->valuedouble > 1 || y->valuedouble < 0 ||
        y->valuedouble > 1)
        return -1;
    p->x = (int)(x->valuedouble * DET_COORD + 0.5);
    p->y = (int)(y->valuedouble * DET_COORD + 0.5);
    return 0;
}

static int bool_from(const cJSON *o, const char *k, int *v, char *why, size_t cap)
{
    const cJSON *b = cJSON_GetObjectItemCaseSensitive(o, k);
    if (b && !cJSON_IsBool(b)) {
        snprintf(why, cap, "%s: true or false", k);
        return -1;
    }
    if (b) *v = cJSON_IsTrue(b);
    return 0;
}

static int count_from(const cJSON *o, const char *k, int max, int *v, char *why, size_t cap)
{
    const cJSON *n = cJSON_GetObjectItemCaseSensitive(o, k);
    if (n && (!cJSON_IsNumber(n) || !(n->valuedouble >= 0 && n->valuedouble <= max))) {
        snprintf(why, cap, "alarm.%s: a number in 0..%d", k, max);
        return -1;
    }
    if (n) *v = (int)n->valuedouble;
    return 0;
}

int det_set_from_json(const cJSON *o, const det_caps_t *caps, det_set_t *s, char *why, size_t cap)
{
    if (!cJSON_IsObject(o)) {
        snprintf(why, cap, "settings: an object");
        return -1;
    }
    const cJSON *v;
    if ((v = cJSON_GetObjectItemCaseSensitive(o, "enabled"))) {
        if (!cJSON_IsArray(v)) {
            snprintf(why, cap, "enabled: a list of kinds");
            return -1;
        }
        unsigned en = 0;
        const cJSON *it;
        cJSON_ArrayForEach(it, v) {
            int k = cJSON_IsString(it) ? det_kind_of(it->valuestring) : -1;
            if (k < 0) {
                snprintf(why, cap, "enabled: not a kind of detection");
                return -1;
            }
            en |= 1u << k;
        }
        s->enabled = en;
    }
    if ((v = cJSON_GetObjectItemCaseSensitive(o, "sensitivity"))) {
        if (!cJSON_IsObject(v)) {
            snprintf(why, cap, "sensitivity: an object of kinds");
            return -1;
        }
        const cJSON *it;
        cJSON_ArrayForEach(it, v) {
            int k = det_kind_of(it->string);
            if (k < 0 || !cJSON_IsNumber(it) || it->valuedouble < 0 || it->valuedouble > 100) {
                snprintf(why, cap, "sensitivity: a kind and 0..100");
                return -1;
            }
            s->sens[k] = (int)(it->valuedouble + 0.5);
        }
    }
    if ((v = cJSON_GetObjectItemCaseSensitive(o, "motion_region"))) {
        if (!cJSON_IsArray(v) || caps->cols <= 0 || cJSON_GetArraySize(v) != caps->rows) {
            snprintf(why, cap, "motion_region: %d rows of %d '0' or '1'", caps->rows, caps->cols);
            return -1;
        }
        int r = 0;
        const cJSON *it;
        cJSON_ArrayForEach(it, v) {
            if (!cJSON_IsString(it) || (int)strlen(it->valuestring) != caps->cols) {
                snprintf(why, cap, "motion_region: %d rows of %d '0' or '1'", caps->rows, caps->cols);
                return -1;
            }
            uint32_t bits = 0;
            for (int c = 0; c < caps->cols; ++c) {
                char ch = it->valuestring[c];
                if (ch != '0' && ch != '1') {
                    snprintf(why, cap, "motion_region: '0' or '1' only");
                    return -1;
                }
                if (ch == '1') bits |= 1u << c;
            }
            s->grid[r++] = bits;
        }
    }
    if ((v = cJSON_GetObjectItemCaseSensitive(o, "lines"))) {
        if (!cJSON_IsArray(v) || cJSON_GetArraySize(v) > DET_LINES_MAX) {
            snprintf(why, cap, "lines: at most %d", DET_LINES_MAX);
            return -1;
        }
        int n = 0;
        const cJSON *it;
        cJSON_ArrayForEach(it, v) {
            det_line_t *l = &s->lines[n];
            const cJSON *d = cJSON_GetObjectItemCaseSensitive(it, "direction");
            if (pt_from(cJSON_GetObjectItemCaseSensitive(it, "a"), &l->a) < 0 ||
                pt_from(cJSON_GetObjectItemCaseSensitive(it, "b"), &l->b) < 0) {
                snprintf(why, cap, "lines[%d]: a and b, each [x, y] in 0..1", n);
                return -1;
            }
            l->dir = d ? det_dir_parse(cJSON_IsString(d) ? d->valuestring : "") : DET_DIR_BOTH;
            if (l->dir < 0) {
                snprintf(why, cap, "lines[%d].direction: both, a_to_b or b_to_a", n);
                return -1;
            }
            ++n;
        }
        s->n_lines = n;
    }
    if ((v = cJSON_GetObjectItemCaseSensitive(o, "fields"))) {
        if (!cJSON_IsArray(v) || cJSON_GetArraySize(v) > DET_FIELDS_MAX) {
            snprintf(why, cap, "fields: at most %d", DET_FIELDS_MAX);
            return -1;
        }
        int n = 0;
        const cJSON *it;
        cJSON_ArrayForEach(it, v) {
            det_field_t *f = &s->fields[n];
            if (!cJSON_IsArray(it) || cJSON_GetArraySize(it) > DET_PTS_MAX) {
                snprintf(why, cap, "fields[%d]: a list of at most %d [x, y]", n, DET_PTS_MAX);
                return -1;
            }
            f->n = 0;
            const cJSON *p;
            cJSON_ArrayForEach(p, it) {
                if (pt_from(p, &f->p[f->n]) < 0) {
                    snprintf(why, cap, "fields[%d]: each point [x, y] in 0..1", n);
                    return -1;
                }
                ++f->n;
            }
            ++n;
        }
        s->n_fields = n;
    }
    if ((v = cJSON_GetObjectItemCaseSensitive(o, "alarm"))) {
        if (!cJSON_IsObject(v)) {
            snprintf(why, cap, "alarm: an object");
            return -1;
        }
        if (bool_from(v, "siren", &s->alarm.siren, why, cap) < 0 || bool_from(v, "light", &s->alarm.light, why, cap) < 0 ||
            count_from(v, "sound", 0xFFFF, &s->alarm.sound, why, cap) < 0 ||
            count_from(v, "repeat", DET_REPEAT_MAX, &s->alarm.repeat, why, cap) < 0)
            return -1;
    }
    return bool_from(o, "traces", &s->alarm.traces, why, cap);
}
