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
#include "vg_thread.h"

#define TICK_S         15

/* TICK_S, or VIGIL_SAMPLES_TICK seconds (tests). */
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
    long long       budget;         /* samples.budget_mb, in bytes */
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

/* samples.token set (and the code spent), saved as the API saves -- only
 * those two, against the settings they were read from, so an owner's change
 * made meanwhile is not undone: a write that lost the race is made again. */
static void save_samples(const char *token)
{
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return;
    for (int attempt = 0; attempt < 5; ++attempt) {
        unsigned gen = config_get(c);
        char *cur = config_get_json("samples", 0);
        cJSON *o = cur ? cJSON_Parse(cur) : NULL;
        free(cur);
        if (!o) break;
        cJSON_ReplaceItemInObject(o, "token", cJSON_CreateString(token));
        cJSON_ReplaceItemInObject(o, "code", cJSON_CreateString(""));
        char *body = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
        schema_errors_t errs;
        memset(&errs, 0, sizeof errs);
        config_rc_t rc = body ? config_put_json_at("samples", body, strlen(body), gen, &errs) : CONFIG_EIO;
        if (body) memset(body, 0, strlen(body));
        free(body);
        if (rc == CONFIG_ESTALE) continue;
        if (rc != CONFIG_OK) vg_log("samples: the settings could not be saved");
        break;
    }
    memset(c, 0, sizeof *c);
    free(c);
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

/* samples.state: "<cursor> <day> <bytes sent that day>", so a restart
 * neither sends a sample again nor forgets the day's budget. */
static uint64_t read_state(const char *root)
{
    char p[700];
    snprintf(p, sizeof p, "%s/%s", root, STATE_FILE);
    FILE *f = fopen(p, "r");
    unsigned long long id = 0, bytes = 0;
    int day = 0;
    if (f) {
        int n = fscanf(f, "%llu %d %llu", &id, &day, &bytes);
        if (n < 1) id = 0;
        if (n == 3) {
            pthread_mutex_lock(&R.mu);
            if (!R.day || R.day == day) {
                R.day = day;
                if ((long long)bytes > R.bytes) R.bytes = (long long)bytes;
            }
            pthread_mutex_unlock(&R.mu);
        }
        fclose(f);
    }
    return id;
}

static int write_state(const char *root, uint64_t id)
{
    char p[700], tmp[720];
    snprintf(p, sizeof p, "%s/%s", root, STATE_FILE);
    snprintf(tmp, sizeof tmp, "%s.tmp", p);
    FILE *f = fopen(tmp, "w");
    if (!f) return -1;
    pthread_mutex_lock(&R.mu);
    int day = R.day;
    long long bytes = R.bytes;
    pthread_mutex_unlock(&R.mu);
    int ok = fprintf(f, "%llu %d %lld\n", (unsigned long long)id, day, bytes) > 0;
    ok = fclose(f) == 0 && ok;
    if (!ok || rename(tmp, p) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

/* Picture `pic` of `r` copied to a temporary file (the upload sends files
 * by name; the pictures live in their day's pack): its size with `path`,
 * or -1. */
static long long pic_tmp(const char *root, const ai_img_rec_t *r, int pic, long long max, char *path, size_t cap)
{
    uint8_t *b;
    size_t n;
    if (!(r->pics & pic) || ai_img_read(root, r, pic, &b, &n) < 0) return -1;
    if (n == 0 || (long long)n > max) {
        free(b);
        return -1;
    }
    snprintf(path, cap, "/tmp/vigil-sample-pic.XXXXXX");
    int fd = mkstemp(path);
    int ok = fd >= 0 && write(fd, b, n) == (ssize_t)n;
    if (fd >= 0) close(fd);
    free(b);
    if (!ok) {
        if (fd >= 0) unlink(path);
        return -1;
    }
    return (long long)n;
}

/* One detection sent. 1 sent (or refused for good, or nothing to send: it
 * is not tried again), 0 try later, 2 over today's budget, -1 the token is
 * no longer taken. */
static int send_one(const char *base, const char *token, const char *root, const ai_img_rec_t *r,
                    const char *why)
{
    char frame[64] = "", target[64] = "";
    long long fs = pic_tmp(root, r, AI_PIC_FULL, MAX_FRAME, frame, sizeof frame);
    /* Every stage's box is in the frame: without it there is no sample. */
    if (fs < 0) return 1;
    int frame_ok = 1;
    /* A plate's crop is the text stage's input; another's crop is left out. */
    long long ts = r->kind == AI_KIND_PLATE ? pic_tmp(root, r, AI_PIC_TARGET, MAX_REGION, target, sizeof target) : -1;
    int target_ok = ts > 0;
    pthread_mutex_lock(&R.mu);
    const int over = R.bytes + fs + (target_ok ? ts : 0) > R.budget;
    pthread_mutex_unlock(&R.mu);
    if (over) {
        unlink(frame);
        if (target_ok) unlink(target);
        return 2;                               /* not today */
    }
    char *json = sample_json(r, why, frame_ok, target_ok, "");
    if (!json) {
        unlink(frame);
        if (target_ok) unlink(target);
        return 0;
    }
    char doc[64];
    snprintf(doc, sizeof doc, "/tmp/vigil-sample.XXXXXX");
    int fd = mkstemp(doc);
    if (fd < 0) {
        free(json);
        unlink(frame);
        if (target_ok) unlink(target);
        return 0;
    }
    size_t jl = strlen(json);
    int ok = write(fd, json, jl) == (ssize_t)jl;
    close(fd);
    free(json);
    if (!ok) {
        unlink(doc);
        unlink(frame);
        if (target_ok) unlink(target);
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
    unlink(frame);
    if (target_ok) unlink(target);
    char why_not[160];
    reason(body, status, why_not, sizeof why_not);
    pthread_mutex_lock(&R.mu);
    int rc;
    if (status == 201) {
        R.sent++;
        R.bytes += (frame_ok ? fs : 0) + (target_ok ? ts : 0) + (long long)jl;
        rc = 1;
    } else if (status == 401) {
        R.failed++;
        rc = -1;
    } else if (status == 0 || status == 429 || status >= 500) {
        /* No answer, too many, or the Club's own trouble: again later. */
        R.failed++;
        R.wait_until = time(NULL) + (status == 429 ? 1800 : 120);
        rc = 0;
    } else {
        /* Any other answer will not change: past it. */
        R.refused++;
        rc = 1;
    }
    pthread_mutex_unlock(&R.mu);
    if (rc == 1 && status != 201) vg_log("samples: CAM%d detection %llu refused: %s", r->cam,
                                         (unsigned long long)r->id, why_not);
    if (rc == 0) say("waiting: %s", why_not);
    return rc;
}

static int ymd_of(time_t t)
{
    struct tm tm;
    localtime_r(&t, &tm);
    return (tm.tm_year + 1900) * 10000 + (tm.tm_mon + 1) * 100 + tm.tm_mday;
}

/* The day after `ymd`. */
static int next_day(int ymd)
{
    struct tm d = { .tm_year = ymd / 10000 - 1900, .tm_mon = ymd / 100 % 100 - 1, .tm_mday = ymd % 100 + 1,
                    .tm_hour = 12 };
    return ymd_of(mktime(&d));
}

/* The detections after the cursor, oldest first. */
static void relay(const vigil_config_t *c, const char *base)
{
    char root[600];
    if (ai_img_root(root, sizeof root) < 0) {
        say("no images share: cameras' pictures are not kept (record.images_pct)", NULL);
        return;
    }
    const time_t now = time(NULL);
    const int today = ymd_of(now);
    uint64_t cursor = read_state(root);
    pthread_mutex_lock(&R.mu);
    if (R.day != today) {
        R.day = today;
        R.sent = R.refused = R.failed = 0;
        R.bytes = 0;
    }
    R.budget = (long long)c->samples.budget_mb << 20;
    pthread_mutex_unlock(&R.mu);
    /* A first start begins with yesterday's detections: one seen just
     * before midnight is not left behind. */
    if (!cursor) {
        cursor = (uint64_t)ymd_of(now - 86400) * 1000000u - 1;
        if (write_state(root, cursor) < 0) {
            say("cannot keep its place in the images share: nothing sent", NULL);
            return;
        }
    }
    int day = ai_img_id_day(cursor + 1), sent = 0;
    for (int guard = 0; R.run && day <= today && guard < 400 && sent < PER_TICK; ++guard) {
        ai_img_rec_t *recs = NULL;
        int n = ai_img_day_read(root, day, &recs);
        int stop = 0;
        for (int i = 0; i < n && !stop && sent < PER_TICK && R.run; ++i) {
            const ai_img_rec_t *r = &recs[i];
            if (r->id <= cursor) continue;
            const int hour = (int)(r->time_ms / 1000 / 3600);
            const int cam = r->cam > 0 && r->cam <= CAMS ? r->cam : 0;
            const char *why = sample_why(r, R.random_hour[cam] != hour && rand() % 20 == 0);
            if (why[0]) {
                int rc = send_one(base, c->samples.token, root, r, why);
                if (rc < 0) {
                    save_samples("");
                    vg_log("samples: the Club no longer takes this recorder's samples; enrol it again");
                    say("revoked: enrol the recorder again with a new code", NULL);
                    free(recs);
                    return;
                }
                if (rc == 2) {
                    say("today's budget is sent", NULL);
                    free(recs);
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
            if (write_state(root, cursor) < 0) {
                /* Not sending again what it cannot remember it sent. */
                say("cannot keep its place in the images share: sending stopped", NULL);
                vg_log("samples: cannot write %s/%s; sending stopped", root, STATE_FILE);
                free(recs);
                R.wait_until = time(NULL) + 600;
                return;
            }
        }
        free(recs);
        if (stop || sent >= PER_TICK || day == today || !R.run) break;
        day = next_day(day);
        cursor = (uint64_t)day * 1000000u - 1;
        /* Kept as it moves, so a long gap is crossed once, not rescanned. */
        write_state(root, cursor);
    }
    if (sent) say("sending", NULL);
    else if (!R.wait_until || now >= R.wait_until) say("up to date", NULL);
}

static void *thread_main(void *arg)
{
    vg_thread_name("samples");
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
            if ((strncmp(base, "https://", 8) && (strncmp(base, "http://", 7) || !c->samples.server[0])) ||
                strpbrk(base, "\"'\\ \t\r\n`$")) {
                say("samples.server must be an https:// address", NULL);
            } else if (strlen(c->samples.token) != 64) {
                if (c->samples.code[0] && R.run) enrol(base, c->samples.code);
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
