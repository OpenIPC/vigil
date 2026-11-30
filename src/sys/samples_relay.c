#include "samples_relay.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "ai_img.h"
#include "cJSON.h"
#include "config.h"
#include "log.h"
#include "samples.h"
#include "sys_curl.h"

#define TICK_S         15
#define HOLD_S         3600         /* an hour for the owner to label it first */

/* TICK_S and HOLD_S, or VIGIL_SAMPLES_TICK and VIGIL_SAMPLES_HOLD seconds
 * (tests). */
static int knob(const char *env, int def)
{
    const char *e = getenv(env);
    return e && *e ? atoi(e) : def;
}
#define PER_TICK       4            /* samples sent at most each tick */
#define MAX_FRAME      (512 << 10)  /* the Club's limits: a frame */
#define MAX_REGION     (256 << 10)  /* and a region */
#define DEFAULT_CLUB   "https://openipc.org"
#define STATE_FILE     "samples.state"
#define CAMS           64

static struct {
    pthread_mutex_t mu;
    pthread_t       tid;
    int             run, started;
    char            state[160];
    int             sent, refused, failed;
    int             day;            /* YYYYMMDD the counts are for */
    long long       bytes;
    time_t          wait_until;
    int             random_hour[CAMS + 1];  /* the hour each camera's random one was sent */
} R = { .mu = PTHREAD_MUTEX_INITIALIZER };

static void say(const char *fmt, const char *arg)
{
    pthread_mutex_lock(&R.mu);
    snprintf(R.state, sizeof R.state, fmt, arg ? arg : "");
    pthread_mutex_unlock(&R.mu);
}

/* The answer's "error", or what happened. */
static void reason(const char *body, int code, char *out, size_t cap)
{
    cJSON *o = cJSON_Parse(body);
    const cJSON *e = o ? cJSON_GetObjectItem(o, "error") : NULL;
    if (cJSON_IsString(e)) snprintf(out, cap, "%s", e->valuestring);
    else if (code) snprintf(out, cap, "the Club answered %d", code);
    else snprintf(out, cap, "the Club could not be reached");
    cJSON_Delete(o);
}

/* samples.<key> set to `value` (and code cleared), saved as the API saves. */
static void save_samples(const char *token)
{
    char *cur = config_get_json("samples", 0);
    cJSON *o = cur ? cJSON_Parse(cur) : NULL;
    free(cur);
    if (!o) return;
    cJSON_ReplaceItemInObject(o, "token", cJSON_CreateString(token));
    cJSON_ReplaceItemInObject(o, "code", cJSON_CreateString(""));
    char *body = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    schema_errors_t errs;
    memset(&errs, 0, sizeof errs);
    if (!body || config_put_json("samples", body, strlen(body), &errs) != CONFIG_OK)
        vg_log("samples: the settings could not be saved");
    if (body) memset(body, 0, strlen(body));
    free(body);
}

static void enrol(const char *base, const char *code)
{
    char url[300], field_code[80], field_name[120], host[64] = "";
    snprintf(url, sizeof url, "%s/api/v1/samples/enrol", base);
    snprintf(field_code, sizeof field_code, "code=%s", code);
    gethostname(host, sizeof host - 1);
    snprintf(field_name, sizeof field_name, "name=vigil %s", host);
    const char *fields[] = { field_code, field_name };
    int status = 0;
    char body[1024];
    http_post_parts(url, NULL, fields, 2, NULL, 0, &status, body, sizeof body);
    cJSON *o = status == 200 ? cJSON_Parse(body) : NULL;
    const cJSON *tok = o ? cJSON_GetObjectItem(o, "token") : NULL;
    if (cJSON_IsString(tok) && strlen(tok->valuestring) == 64) {
        save_samples(tok->valuestring);
        vg_log("samples: enrolled with the OpenIPC Club");
        say("enrolled", NULL);
    } else {
        char why[160];
        reason(body, status, why, sizeof why);
        if (status == 403) {
            /* A spent or wrong code will not do better: dropped. */
            save_samples("");
            vg_log("samples: enrolment refused: %s", why);
            say("enrolment refused: %s", why);
        } else {
            say("waiting: %s", why);
            R.wait_until = time(NULL) + 300;
        }
    }
    cJSON_Delete(o);
    memset(body, 0, sizeof body);
}

static uint64_t read_cursor(const char *root)
{
    char p[700];
    snprintf(p, sizeof p, "%s/%s", root, STATE_FILE);
    FILE *f = fopen(p, "r");
    unsigned long long id = 0;
    if (f) {
        if (fscanf(f, "%llu", &id) != 1) id = 0;
        fclose(f);
    }
    return id;
}

static void write_cursor(const char *root, uint64_t id)
{
    char p[700], tmp[720];
    snprintf(p, sizeof p, "%s/%s", root, STATE_FILE);
    snprintf(tmp, sizeof tmp, "%s.tmp", p);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "%llu\n", (unsigned long long)id);
    if (fclose(f) == 0) rename(tmp, p);
}

static long long file_size(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 ? (long long)st.st_size : -1;
}

/* One detection sent. 1 sent (or refused for good: it is not tried again),
 * 0 try later, -1 the token is no longer taken. */
static int send_one(const char *base, const char *token, const char *root, const ai_img_rec_t *r,
                    const sample_label_t *l, const char *why)
{
    char frame[700] = "", target[700] = "";
    int frame_ok = (r->pics & AI_PIC_FULL) && ai_img_path(root, r->id, AI_PIC_FULL, frame, sizeof frame) == 0;
    long long fs = frame_ok ? file_size(frame) : -1;
    frame_ok = fs > 0 && fs <= MAX_FRAME;
    /* A plate's crop is the text stage's input; another's crop is left out. */
    int target_ok = r->kind == AI_KIND_PLATE && (r->pics & AI_PIC_TARGET) &&
                    ai_img_path(root, r->id, AI_PIC_TARGET, target, sizeof target) == 0;
    long long ts = target_ok ? file_size(target) : -1;
    target_ok = ts > 0 && ts <= MAX_REGION;
    if (!frame_ok && !target_ok) return 1;      /* nothing to show */
    char *json = sample_json(r, l, why, frame_ok, target_ok, "");
    if (!json) return 0;
    char doc[64];
    snprintf(doc, sizeof doc, "/tmp/vigil-sample.XXXXXX");
    int fd = mkstemp(doc);
    if (fd < 0) {
        free(json);
        return 0;
    }
    size_t jl = strlen(json);
    int ok = write(fd, json, jl) == (ssize_t)jl;
    close(fd);
    free(json);
    if (!ok) {
        unlink(doc);
        return 0;
    }
    char f_doc[800], f_frame[800], f_target[800];
    const char *files[3];
    int n = 0;
    snprintf(f_doc, sizeof f_doc, "sample=@%s;filename=sample.json;type=application/json", doc);
    files[n++] = f_doc;
    if (frame_ok) {
        snprintf(f_frame, sizeof f_frame, "frame=@%s;filename=frame.jpg;type=image/jpeg", frame);
        files[n++] = f_frame;
    }
    if (target_ok) {
        snprintf(f_target, sizeof f_target, "region=@%s;filename=regions/1.jpg;type=image/jpeg", target);
        files[n++] = f_target;
    }
    char url[300], body[1024];
    snprintf(url, sizeof url, "%s/api/v1/samples", base);
    int status = 0;
    http_post_parts(url, token, NULL, 0, files, n, &status, body, sizeof body);
    unlink(doc);
    char why_not[160];
    reason(body, status, why_not, sizeof why_not);
    pthread_mutex_lock(&R.mu);
    int rc;
    if (status == 201) {
        R.sent++;
        R.bytes += (frame_ok ? fs : 0) + (target_ok ? ts : 0) + (long long)jl;
        rc = 1;
    } else if (status == 422 || status == 413 || status == 415) {
        R.refused++;
        rc = 1;
    } else if (status == 401) {
        R.failed++;
        rc = -1;
    } else {
        R.failed++;
        R.wait_until = time(NULL) + (status == 429 ? 1800 : 120);
        rc = 0;
    }
    pthread_mutex_unlock(&R.mu);
    if (rc == 1 && status != 201) vg_log("samples: CAM%d detection %llu refused: %s", r->cam,
                                         (unsigned long long)r->id, why_not);
    if (rc == 0) say("waiting: %s", why_not);
    return rc;
}

/* The detections after the cursor, oldest first, old enough to be sent. */
static void relay(const vigil_config_t *c, const char *base)
{
    char root[600];
    if (ai_img_root(root, sizeof root) < 0) {
        say("no images share: cameras' pictures are not kept (record.images_pct)", NULL);
        return;
    }
    const time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    const int today = (tm.tm_year + 1900) * 10000 + (tm.tm_mon + 1) * 100 + tm.tm_mday;
    pthread_mutex_lock(&R.mu);
    if (R.day != today) {
        R.day = today;
        R.sent = R.refused = R.failed = 0;
        R.bytes = 0;
    }
    const long long budget = (long long)c->samples.budget_mb << 20;
    const int over = R.bytes >= budget;
    pthread_mutex_unlock(&R.mu);
    if (over) {
        say("today's budget is sent", NULL);
        return;
    }
    uint64_t cursor = read_cursor(root);
    /* A first start begins with today's detections. */
    if (!cursor) {
        cursor = (uint64_t)today * 1000000u - 1;   /* before its first, seq 0 */
        write_cursor(root, cursor);
    }
    int day = ai_img_id_day(cursor + 1), sent = 0;
    for (int guard = 0; day <= today && guard < 400 && sent < PER_TICK; ++guard) {
        ai_img_rec_t *recs = NULL;
        sample_label_t *labels = NULL;
        int n = ai_img_day_read(root, day, &recs);
        int nl = n > 0 ? sample_labels_read(root, day, &labels) : 0;
        int stop = 0;
        for (int i = 0; i < n && !stop && sent < PER_TICK; ++i) {
            const ai_img_rec_t *r = &recs[i];
            if (r->id <= cursor) continue;
            if (r->time_ms / 1000 > (int64_t)now - knob("VIGIL_SAMPLES_HOLD", HOLD_S)) {
                stop = 1;           /* not yet: the owner may still label it */
                break;
            }
            const sample_label_t *l = sample_label_of(labels, nl < 0 ? 0 : nl, r->id);
            const int hour = (int)(r->time_ms / 1000 / 3600);
            const int cam = r->cam > 0 && r->cam <= CAMS ? r->cam : 0;
            const char *why = sample_why(r, l, R.random_hour[cam] != hour && rand() % 20 == 0);
            if (why[0]) {
                int rc = send_one(base, c->samples.token, root, r, l, why);
                if (rc < 0) {
                    save_samples("");
                    vg_log("samples: the Club no longer takes this recorder's samples; enrol it again");
                    say("revoked: enrol the recorder again with a new code", NULL);
                    free(recs);
                    free(labels);
                    return;
                }
                if (rc == 0) {
                    stop = 1;
                    break;
                }
                if (!strcmp(why, "random")) R.random_hour[cam] = hour;
                ++sent;
            }
            cursor = r->id;
            write_cursor(root, cursor);
        }
        free(recs);
        free(labels);
        if (stop || sent >= PER_TICK || day == today) break;
        /* The next day that has a directory. */
        struct tm d = { .tm_year = day / 10000 - 1900, .tm_mon = day / 100 % 100 - 1, .tm_mday = day % 100 + 1,
                        .tm_hour = 12 };
        mktime(&d);
        day = (d.tm_year + 1900) * 10000 + (d.tm_mon + 1) * 100 + d.tm_mday;
        cursor = (uint64_t)day * 1000000u - 1;
    }
    if (sent) say("sending", NULL);
    else if (!R.wait_until || now >= R.wait_until) say("up to date", NULL);
}

static void *thread_main(void *arg)
{
    (void)arg;
    vigil_config_t *c = malloc(sizeof *c);
    while (c && R.run) {
        config_get(c);
        if (!c->samples.enabled) {
            say("off", NULL);
        } else if (time(NULL) >= R.wait_until) {
            const char *base = c->samples.server[0] ? c->samples.server : DEFAULT_CLUB;
            /* Plain HTTP only to a lab's server: the token and the
             * pictures never cross the network bare to the Club. */
            if (strncmp(base, "https://", 8) && (strncmp(base, "http://", 7) || !c->samples.server[0])) {
                say("samples.server must be https://", NULL);
            } else if (strlen(c->samples.token) != 64) {
                if (c->samples.code[0]) enrol(base, c->samples.code);
                else say("not enrolled: get a code at openipc.org/club and enter it", NULL);
            } else {
                relay(c, base);
            }
        }
        memset(c->samples.token, 0, sizeof c->samples.token);
        for (int i = 0; i < knob("VIGIL_SAMPLES_TICK", TICK_S) * 10 && R.run; ++i) usleep(100000);
    }
    free(c);
    return NULL;
}

void samples_relay_start(void)
{
    if (R.started) return;
    R.run = 1;
    srand((unsigned)time(NULL) ^ (unsigned)getpid());
    if (pthread_create(&R.tid, NULL, thread_main, NULL) == 0) R.started = 1;
    else R.run = 0;
}

void samples_relay_stop(void)
{
    if (!R.started) return;
    R.run = 0;
    pthread_join(R.tid, NULL);
    R.started = 0;
}

char *samples_relay_status_json(void)
{
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return NULL;
    config_get(c);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "enabled", c->samples.enabled);
    cJSON_AddBoolToObject(o, "enrolled", strlen(c->samples.token) == 64);
    memset(c, 0, sizeof *c);
    free(c);
    pthread_mutex_lock(&R.mu);
    cJSON_AddStringToObject(o, "state", R.state);
    cJSON_AddNumberToObject(o, "sent", R.sent);
    cJSON_AddNumberToObject(o, "refused", R.refused);
    cJSON_AddNumberToObject(o, "failed", R.failed);
    cJSON_AddNumberToObject(o, "bytes", (double)R.bytes);
    pthread_mutex_unlock(&R.mu);
    char *s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s;
}
