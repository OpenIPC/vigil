#include "samples.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <mbedtls/sha256.h>

#include "cJSON.h"

/* ---- what is worth sending ------------------------------------------------------------ */

#define UNSURE_PCT 60   /* a camera's confidence below this is a doubt */

const char *sample_why(const ai_img_rec_t *r, int random_due)
{
    if (!(r->pics & AI_PIC_FULL) && !(r->pics & AI_PIC_TARGET)) return "";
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

char *sample_json(const ai_img_rec_t *r, const char *why, int frame_sent, int target_sent,
                  const char *device_soc)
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

    char *out = cJSON_PrintUnformatted(d);
    cJSON_Delete(d);
    return out;
}
