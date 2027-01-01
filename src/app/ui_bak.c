/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_bak.c — the Backup page's model (ui_model.h: ui_vbackup_t) on top of
 * bak_jobs.h and mgmt_backup.h: plain copies between their structs and the
 * model's. Searching reads the store's chunk table in RAM; the jobs run
 * on bak_jobs.h's worker, never on the UI thread. */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bak_jobs.h"
#include "mgmt.h"
#include "mgmt_backup.h"
#include "ui_bridge.h"
#include "ui_i18n.h"

_Static_assert(UI_BAK_EV_TYPES == BAK_EV_TYPES && (int)UI_BAK_GAPS_SPLIT == (int)BAK_GAPS_SPLIT &&
                   (int)UI_BAK_LAYOUT_FASTSTART == (int)BAK_LAYOUT_FASTSTART &&
                   (int)UI_BAK_CANCELLED == (int)BAK_CANCELLED && (int)UI_BAK_F_EMPTY == (int)BAK_F_EMPTY,
               "the UI's backup values are backup.h's");

static void cp(char *d, size_t n, const char *s)
{
    size_t l = strnlen(s, n - 1);
    memcpy(d, s, l);
    d[l] = 0;
}
#define CP(dst, src) cp((dst), sizeof(dst), (src))

static int available(void) { return bak_have_source(); }
static int faststart(void) { return bak_faststart(); }

static int days(uint64_t cams, int stream, int year, int month, uint32_t *mask)
{
    return bak_days(cams, stream, year, month, mask);
}

static int search(uint64_t cams, int stream, unsigned long long from, unsigned long long to, unsigned events,
                  ui_bak_row_t *out, int max)
{
    bak_query_t q = { cams, stream, from, to, events, 5, 10 };
    bak_row_t *r;
    int n = bak_search(&q, &r);
    for (int i = 0; i < n && i < max; ++i)
        out[i] = (ui_bak_row_t){ r[i].cam, r[i].stream, r[i].from_us, r[i].to_us, r[i].bytes, r[i].events, r[i].event };
    free(r);
    return n;
}

static int dests(ui_bak_dest_t *out, int max)
{
    bak_dest_t *d = calloc(MGMT_DESTS_MAX, sizeof *d);
    if (!d) return 0;
    int n = mgmt_backup_dests(d, MGMT_DESTS_MAX), k = 0;
    for (int i = 0; i < n && k < max; ++i) {
        ui_bak_dest_t *u = &out[k++];
        memset(u, 0, sizeof *u);
        CP(u->id, d[i].id);
        CP(u->label, d[i].label);
        CP(u->fs, d[i].fs);
        u->total = d[i].total;
        u->avail = d[i].avail;
        u->removable = d[i].removable;
        u->usable = d[i].usable;
        CP(u->why, d[i].why);
    }
    free(d);
    return k;
}

static int start(const ui_bak_req_t *u, char *err, size_t cap)
{
    if (u->n < 1 || u->n > BAK_ITEMS_MAX) {
        snprintf(err, cap, u->n < 1 ? _("nothing chosen") : _("too many spans chosen (%d at most)"), BAK_ITEMS_MAX);
        return -1;
    }
    bak_req_t *r = calloc(1, sizeof *r);
    if (!r) {
        snprintf(err, cap, _("out of memory"));
        return -1;
    }
    for (int i = 0; i < u->n; ++i)
        r->items[r->n++] = (bak_item_t){ u->rows[i].cam, u->rows[i].stream, u->rows[i].from_us, u->rows[i].to_us };
    r->events = u->events;
    r->layout = u->layout;
    r->gaps = u->gaps;
    r->eject = u->eject;
    r->split_bytes = (uint64_t)u->split_mb << 20;
    CP(r->user, u->user[0] ? u->user : "screen");
    int id = mgmt_backup_start(r, u->dest, err, cap);
    free(r);
    return id > 0 ? id : -1;
}

/* ---- time-lapses ---- */

static struct {
    pthread_mutex_t mu;
    int             busy;               /* the thread runs */
    unsigned        gen;                /* of what is asked */
    ui_lapse_t      l;
    ui_lapse_info_t r;
} g_lapse = { .mu = PTHREAD_MUTEX_INITIALIZER };

static void *lapse_main(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&g_lapse.mu);
    for (unsigned gen = g_lapse.gen - 1; gen != g_lapse.gen;) {
        gen = g_lapse.gen;
        ui_lapse_t l = g_lapse.l;
        pthread_mutex_unlock(&g_lapse.mu);
        bak_export_t x = { .cam = l.cam, .stream = l.stream, .from_us = l.from_us, .to_us = l.to_us, .lapse = l.speed,
                           .day_a = l.day_a, .day_b = l.day_b };
        bak_lapse_t b;
        ui_lapse_info_t r = { .state = 2 };
        if (bak_lapse(&x, l.length_s, &b, r.why, sizeof r.why) < 0) r.state = -1;
        else r.recorded_s = b.recorded_s, r.speed = b.speed, r.slowest = b.slowest, r.length_s = b.length_s,
             r.bytes = b.bytes, r.files = b.files;
        pthread_mutex_lock(&g_lapse.mu);
        if (gen == g_lapse.gen) g_lapse.r = r;
    }
    g_lapse.busy = 0;
    pthread_mutex_unlock(&g_lapse.mu);
    return NULL;
}

static void lapse_ask(const ui_lapse_t *l)
{
    pthread_mutex_lock(&g_lapse.mu);
    g_lapse.l = *l;
    ++g_lapse.gen;
    g_lapse.r = (ui_lapse_info_t){ .state = 1 };
    if (!g_lapse.busy) {
        pthread_t t;
        g_lapse.busy = pthread_create(&t, NULL, lapse_main, NULL) == 0;
        if (g_lapse.busy) pthread_detach(t);
        else {
            g_lapse.r.state = -1;
            snprintf(g_lapse.r.why, sizeof g_lapse.r.why, "out of memory");
        }
    }
    pthread_mutex_unlock(&g_lapse.mu);
}

static void lapse_get(ui_lapse_info_t *out)
{
    pthread_mutex_lock(&g_lapse.mu);
    *out = g_lapse.r;
    pthread_mutex_unlock(&g_lapse.mu);
}

static int lapse_start(const ui_lapse_t *l, const char *dest, const char *user, char *err, size_t cap)
{
    bak_req_t *r = calloc(1, sizeof *r);
    if (!r) {
        snprintf(err, cap, _("out of memory"));
        return -1;
    }
    r->items[r->n++] = (bak_item_t){ l->cam, l->stream, l->from_us, l->to_us };
    r->lapse = l->speed;
    r->lapse_s = l->length_s;
    r->day_a = l->day_a;
    r->day_b = l->day_b;
    CP(r->user, user && user[0] ? user : "screen");
    int id = mgmt_backup_start(r, dest, err, cap);
    free(r);
    return id > 0 ? id : -1;
}

static void job_copy(const bak_job_t *j, ui_bak_job_t *u)
{
    memset(u, 0, sizeof *u);
    u->id = j->id;
    u->state = j->state;
    CP(u->dest, j->dest);
    CP(u->label, j->label);
    CP(u->msg, j->msg);
    u->planned = j->planned;
    u->n_files = j->n_files;
    u->files_done = j->files_done;
    u->files_failed = j->files_failed;
    u->cur = j->cur;
    u->total = j->total_bytes;
    u->done = j->done_bytes;
    u->cur_bytes = j->cur_bytes;
    u->cur_est = j->cur_est;
    u->bps = j->bps;
    u->eta = j->eta;
    u->held = j->held;
    u->eject = j->eject;
    u->ejected = j->ejected;
    u->created = j->created;
    u->started = j->started;
    u->finished = j->finished;
}

static int jobs(ui_bak_job_t *out, int max)
{
    bak_job_t list[BAK_JOBS];
    int n = bak_jobs(list, max < BAK_JOBS ? max : BAK_JOBS);
    for (int i = 0; i < n; ++i) job_copy(&list[i], &out[i]);
    return n;
}

static int job(unsigned id, ui_bak_job_t *out, ui_bak_file_t *files, int first, int max, int *n)
{
    bak_job_t j;
    bak_file_t *f = max > 0 ? calloc((size_t)max, sizeof *f) : NULL;
    int got = 0;
    int rc = bak_job(id, &j, f, first, f ? max : 0, &got);
    if (rc == 0) {
        job_copy(&j, out);
        for (int i = 0; i < got; ++i) {
            memset(&files[i], 0, sizeof files[i]);
            CP(files[i].name, f[i].name);
            files[i].state = f[i].state;
            files[i].est = f[i].est;
            files[i].bytes = f[i].bytes;
        }
    }
    free(f);
    if (n) *n = rc == 0 ? got : 0;
    return rc;
}

static int cancel(unsigned id) { return bak_cancel(id); }
static int forget(unsigned id) { return bak_forget(id); }

static int eject(const char *dest, char *err, size_t cap)
{
    int rc = mgmt_backup_eject(dest, err, cap);
    if (rc == MGMT_EUNMANAGED) snprintf(err, cap, _("vigild does not manage this system's disks"));
    return rc;
}

static const ui_vbackup_t g_bak = {
    .available = available, .faststart = faststart, .days = days, .search = search, .dests = dests, .start = start, .jobs = jobs,
    .lapse_ask = lapse_ask, .lapse_get = lapse_get, .lapse_start = lapse_start,
    .job = job, .cancel = cancel, .forget = forget, .eject = eject,
};

const ui_vbackup_t *ui_vbackup_model(void) { return &g_bak; }
