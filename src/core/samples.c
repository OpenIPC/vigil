#include "samples.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <mbedtls/sha256.h>

#include "cJSON.h"

/* ---- labels: one line per label, the last for an id in force ------------------ */

static void day_dir(const char *root, int ymd, char *out, size_t cap)
{
    snprintf(out, cap, "%s/%04d/%02d/%02d", root, ymd / 10000, ymd / 100 % 100, ymd % 100);
}

const char *sample_verdict_name(sample_verdict_t v)
{
    return v == SAMPLE_LABEL_RIGHT ? "right" : v == SAMPLE_LABEL_WRONG ? "wrong" : "";
}

sample_verdict_t sample_verdict_of(const char *name)
{
    if (name && !strcmp(name, "right")) return SAMPLE_LABEL_RIGHT;
    if (name && !strcmp(name, "wrong")) return SAMPLE_LABEL_WRONG;
    return SAMPLE_LABEL_NONE;
}

int sample_label_put(const char *root, const sample_label_t *l)
{
    if (!root || !l || (l->verdict == SAMPLE_LABEL_NONE && !l->plate[0])) return -1;
    for (const char *p = l->plate; *p; ++p)
        if (*p == '\t' || *p == '\n' || *p == '\r') return -1;
    char dir[600], path[700];
    day_dir(root, ai_img_id_day(l->id), dir, sizeof dir);
    snprintf(path, sizeof path, "%s/labels", dir);
    /* One write of one line: a power cut leaves at most a torn last line,
     * which the reader leaves out. */
    char line[160];
    int n = snprintf(line, sizeof line, "%d\t%s\t%s\n", ai_img_id_seq(l->id), sample_verdict_name(l->verdict), l->plate);
    if (n <= 0 || (size_t)n >= sizeof line) return -1;
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    int ok = write(fd, line, (size_t)n) == n;
    close(fd);
    return ok ? 0 : -1;
}

int sample_labels_read(const char *root, int ymd, sample_label_t **out)
{
    *out = NULL;
    char dir[600], path[700];
    day_dir(root, ymd, dir, sizeof dir);
    snprintf(path, sizeof path, "%s/labels", dir);
    FILE *f = fopen(path, "r");
    if (!f) return errno == ENOENT ? 0 : -1;
    sample_label_t *ls = NULL;
    int n = 0, cap = 0;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        size_t len = strlen(line);
        if (!len || line[len - 1] != '\n') break;   /* torn */
        line[len - 1] = 0;
        char *verdict = strchr(line, '\t'), *plate = verdict ? strchr(verdict + 1, '\t') : NULL;
        if (!plate) continue;
        *verdict++ = 0;
        *plate++ = 0;
        char *end;
        long seq = strtol(line, &end, 10);
        if (*end || seq < 0 || seq >= 1000000) continue;
        uint64_t id = (uint64_t)ymd * 1000000u + (uint64_t)seq;
        sample_label_t *l = (sample_label_t *)sample_label_of(ls, n, id);
        if (!l) {
            if (n == cap) {
                cap = cap ? cap * 2 : 32;
                sample_label_t *x = realloc(ls, (size_t)cap * sizeof *x);
                if (!x) break;
                ls = x;
            }
            l = &ls[n++];
        }
        memset(l, 0, sizeof *l);
        l->id = id;
        l->verdict = sample_verdict_of(verdict);
        snprintf(l->plate, sizeof l->plate, "%s", plate);
    }
    fclose(f);
    *out = ls;
    return n;
}

const sample_label_t *sample_label_of(const sample_label_t *ls, int n, uint64_t id)
{
    for (int i = n - 1; i >= 0; --i)
        if (ls[i].id == id) return &ls[i];
    return NULL;
}

/* ---- what is worth sending ------------------------------------------------------------ */

#define UNSURE_PCT 60   /* a camera's confidence below this is a doubt */

const char *sample_why(const ai_img_rec_t *r, const sample_label_t *l, int random_due)
{
    if (!(r->pics & AI_PIC_FULL) && !(r->pics & AI_PIC_TARGET)) return "";
    if (l && (l->verdict != SAMPLE_LABEL_NONE || l->plate[0])) return "labelled";
    if (r->kind == AI_KIND_PLATE && r->unconfirmed) return "uncertain";
    if (r->conf >= 0 && r->conf < UNSURE_PCT) return "uncertain";
    return random_due ? "random" : "";
}

/* ---- sample.json ------------------------------------------------------------------------ */

static void hex_sha256(const char *s, char out[65])
{
    unsigned char h[32];
    mbedtls_sha256((const unsigned char *)s, strlen(s), h, 0);
    for (int i = 0; i < 32; ++i) snprintf(out + 2 * i, 3, "%02x", h[i]);
}

/* The camera's own detector, as far as the recorder knows it. */
static cJSON *model_json(const ai_img_rec_t *r, const char *what)
{
    char name[48], id[200], sum[65];
    snprintf(name, sizeof name, "onboard-%s", what);
    snprintf(id, sizeof id, "%s|%s", what, r->detect);
    hex_sha256(id, sum);
    cJSON *m = cJSON_CreateObject(), *files = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "name", name);
    cJSON_AddNumberToObject(m, "rev", 0);
    cJSON_AddStringToObject(files, "detector", sum);
    cJSON_AddItemToObject(m, "files", files);
    return m;
}

static double clamp01(double v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

char *sample_json(const ai_img_rec_t *r, const sample_label_t *l, const char *why, int frame_sent,
                  int target_sent, const char *device_soc)
{
    const char *kind = ai_kind_name(r->kind);
    /* A plate's box is found by a plate detector; the others by the
     * camera's object detector, whose label is the kind. */
    const char *label = r->kind == AI_KIND_HUMAN ? "person" : kind;
    cJSON *d = cJSON_CreateObject();
    cJSON_AddNumberToObject(d, "schema", 1);
    time_t t = (time_t)(r->time_ms / 1000);
    struct tm tm;
    char when[40];
    localtime_r(&t, &tm);
    strftime(when, sizeof when, "%Y-%m-%dT%H:%M:%S%z", &tm);
    size_t wl = strlen(when);
    if (wl == 24) {                                     /* +0300 -> +03:00 */
        memmove(when + 23, when + 22, 2);
        when[22] = ':';
        when[25] = 0;
    }
    cJSON_AddStringToObject(d, "time", when);
    cJSON *dev = cJSON_AddObjectToObject(d, "device");
    cJSON_AddStringToObject(dev, "via", "vigil");
    cJSON_AddStringToObject(dev, "soc", device_soc ? device_soc : "");
    cJSON_AddStringToObject(dev, "detector", r->detect);
    cJSON_AddObjectToObject(d, "scene");
    cJSON *frame = cJSON_AddObjectToObject(d, "frame");
    cJSON_AddNumberToObject(frame, "w", r->full_w);
    cJSON_AddNumberToObject(frame, "h", r->full_h);
    if (frame_sent) cJSON_AddStringToObject(frame, "file", "frame.jpg");
    cJSON *stages = cJSON_AddArrayToObject(d, "stages");

    cJSON *s0 = cJSON_CreateObject();
    cJSON_AddStringToObject(s0, "id", "s0");
    cJSON_AddItemToObject(s0, "model", model_json(r, r->kind == AI_KIND_PLATE ? "plate-box" : kind));
    cJSON_AddStringToObject(s0, "output", "boxes");
    cJSON *labels = cJSON_AddArrayToObject(s0, "labels");
    cJSON_AddItemToArray(labels, cJSON_CreateString(label));
    cJSON *res = cJSON_AddArrayToObject(s0, "result");
    cJSON *b = cJSON_CreateObject();
    cJSON *box = cJSON_AddArrayToObject(b, "box");
    const int xy[4] = { r->box.x, r->box.y, r->box.w, r->box.h };
    for (int i = 0; i < 4; ++i) cJSON_AddItemToArray(box, cJSON_CreateNumber(xy[i]));
    cJSON_AddStringToObject(b, "label", label);
    if (r->conf >= 0 && r->kind != AI_KIND_PLATE) cJSON_AddNumberToObject(b, "score", clamp01(r->conf / 100.0));
    cJSON_AddItemToArray(res, b);
    cJSON_AddItemToArray(stages, s0);

    if (r->kind == AI_KIND_PLATE) {
        cJSON *s1 = cJSON_CreateObject();
        cJSON_AddStringToObject(s1, "id", "s1");
        cJSON *p = cJSON_AddObjectToObject(s1, "parent");
        cJSON_AddStringToObject(p, "stage", "s0");
        cJSON_AddNumberToObject(p, "item", 0);
        cJSON_AddItemToObject(s1, "model", model_json(r, "plate-text"));
        cJSON_AddStringToObject(s1, "output", "text");
        if (target_sent) cJSON_AddStringToObject(cJSON_AddObjectToObject(s1, "input"), "file", "regions/1.jpg");
        cJSON *tr = cJSON_AddArrayToObject(s1, "result");
        cJSON *x = cJSON_CreateObject();
        cJSON_AddStringToObject(x, "text", r->plate);
        if (r->conf >= 0) cJSON_AddNumberToObject(x, "conf", clamp01(r->conf / 100.0));
        cJSON_AddItemToArray(tr, x);
        cJSON *lg = cJSON_AddObjectToObject(s1, "logic");
        cJSON_AddStringToObject(lg, "name", "camera");
        cJSON_AddNumberToObject(lg, "rev", 0);
        cJSON_AddStringToObject(lg, "decision", r->unconfirmed ? "unconfirmed" : "confirmed");
        cJSON_AddItemToArray(stages, s1);
    }

    cJSON *trig = cJSON_AddObjectToObject(d, "trigger");
    cJSON_AddStringToObject(trig, "stage", r->kind == AI_KIND_PLATE ? "s1" : "s0");
    cJSON_AddStringToObject(trig, "why", why);

    /* The owner's word, as the Club's labels: a wrong detection is the box
     * that is "not this"; a plate's right text is the text stage's. */
    cJSON *ls = cJSON_AddArrayToObject(d, "labels");
    if (l && l->verdict != SAMPLE_LABEL_NONE) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "stage", "s0");
        cJSON_AddNumberToObject(o, "item", 0);
        cJSON *v = cJSON_AddObjectToObject(o, "value");
        cJSON_AddStringToObject(v, "verdict", sample_verdict_name(l->verdict));
        cJSON_AddStringToObject(v, "source", "owner");
        cJSON_AddItemToArray(ls, o);
    }
    if (l && l->plate[0] && r->kind == AI_KIND_PLATE) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "stage", "s1");
        cJSON_AddNumberToObject(o, "item", 0);
        cJSON *v = cJSON_AddObjectToObject(o, "value");
        cJSON_AddStringToObject(v, "text", l->plate);
        cJSON_AddStringToObject(v, "source", "owner");
        cJSON_AddItemToArray(ls, o);
    }
    char *out = cJSON_PrintUnformatted(d);
    cJSON_Delete(d);
    return out;
}
