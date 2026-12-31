/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ai_push.c — the pictures a NETIP camera pushes with its AI detections
 * (ai_push.h). */
#define _GNU_SOURCE        /* strcasestr */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <stdatomic.h>

#include "ai_push.h"
#include "cJSON.h"

static const char *const k_kind[] = { "", "plate", "human", "face", "vehicle" };

const char *ai_kind_name(ai_kind_t k) { return (unsigned)k < sizeof k_kind / sizeof k_kind[0] ? k_kind[k] : ""; }

ai_kind_t ai_kind_of(const char *name)
{
    for (unsigned i = 1; name && i < sizeof k_kind / sizeof k_kind[0]; ++i)
        if (!strcmp(name, k_kind[i])) return (ai_kind_t)i;
    return AI_KIND_NONE;
}

const char *ai_plate_color(int c)
{
    static const char *const n[] = { "blue", "yellow", "white", "black", "other" };
    return c >= 0 && c < 5 ? n[c] : "";
}

static uint32_t get32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

int ai_push_looks(const uint8_t *b, size_t len)
{
    if (len < AI_PUSH_HDR) return 0;
    uint32_t il = get32(b), jl = get32(b + 8);
    if (get32(b + 4) != 0 || il > AI_PUSH_IMG_MAX || jl < 2 || jl > AI_PUSH_JSON_MAX) return 0;
    /* Stock XM cameras leave whatever was in their buffer at 0x0C..0x1F:
     * then the JPEG where it starts is what says it is a record. */
    return get32(b + 12) == 0 || (il >= 2 && len >= AI_PUSH_HDR + 2 && b[AI_PUSH_HDR] == 0xFF &&
                                  b[AI_PUSH_HDR + 1] == 0xD8);
}

int ai_jpeg_size(const uint8_t *b, size_t len, int *w, int *h)
{
    if (len < 4 || b[0] != 0xFF || b[1] != 0xD8) return -1;
    size_t i = 2;
    while (i + 4 <= len) {
        if (b[i] != 0xFF) return -1;
        uint8_t m = b[i + 1];
        if (m == 0xFF) {                    /* fill bytes */
            ++i;
            continue;
        }
        if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7)) {
            i += 2;
            continue;
        }
        if (m == 0xD9 || m == 0xDA) return -1;          /* no SOF before the scan */
        size_t seg = (size_t)b[i + 2] << 8 | b[i + 3];
        if (seg < 2) return -1;
        if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
            if (i + 9 > len) return -1;
            *h = b[i + 5] << 8 | b[i + 6];
            *w = b[i + 7] << 8 | b[i + 8];
            return *w > 0 && *h > 0 ? 0 : -1;
        }
        i += 2 + seg;
    }
    return -1;
}

/* ---- the JSON ------------------------------------------------------------------------------ */

static const cJSON *item(const cJSON *o, const char *const *keys)
{
    for (; *keys; ++keys) {
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, *keys);
        if (v && !cJSON_IsNull(v)) return v;
    }
    return NULL;
}

/* A string or a number as text. */
static int text_of(const cJSON *v, char *out, size_t cap)
{
    if (cJSON_IsString(v) && v->valuestring[0]) {
        snprintf(out, cap, "%s", v->valuestring);
        return 0;
    }
    if (cJSON_IsNumber(v)) {
        snprintf(out, cap, "%.0f", v->valuedouble);
        return 0;
    }
    return -1;
}

static int num_of(const cJSON *v, double *d)
{
    if (cJSON_IsNumber(v)) {
        *d = v->valuedouble;
        return 0;
    }
    if (cJSON_IsString(v) && v->valuestring[0]) {
        char *end;
        *d = strtod(v->valuestring, &end);
        return end != v->valuestring ? 0 : -1;
    }
    return -1;
}

static int int_of(const cJSON *v, int dflt)
{
    double d;
    return num_of(v, &d) == 0 && d > -1e9 && d < 1e9 ? (int)d : dflt;
}

static int has(const char *hay, const char *needle) { return hay && strcasestr(hay, needle) != NULL; }

/* A rectangle object: LeftX/TopY/Width/Height (XM's new schema), X/Y/W/H,
 * or Left/Top/Right/Bottom. 0, or -1. */
static int rect_of(const cJSON *o, ai_box_t *b)
{
    if (!cJSON_IsObject(o)) return -1;
    static const char *const kx[] = { "LeftX", "X", "x", "Left", NULL }, *const ky[] = { "TopY", "Y", "y", "Top", NULL };
    static const char *const kw[] = { "Width", "W", "w", NULL }, *const kh[] = { "Height", "H", "h", NULL };
    static const char *const kr[] = { "Right", "RightX", NULL }, *const kb[] = { "Bottom", "BottomY", NULL };
    const cJSON *x = item(o, kx), *y = item(o, ky), *w = item(o, kw), *h = item(o, kh);
    if (!x || !y) return -1;
    ai_box_t r = { int_of(x, 0), int_of(y, 0), 0, 0 };
    if (w && h) {
        r.w = int_of(w, 0);
        r.h = int_of(h, 0);
    } else {
        const cJSON *rt = item(o, kr), *bt = item(o, kb);
        if (!rt || !bt) return -1;
        r.w = int_of(rt, 0) - r.x;
        r.h = int_of(bt, 0) - r.y;
    }
    if (r.w <= 0 || r.h <= 0 || r.x < 0 || r.y < 0) return -1;
    *b = r;
    return 0;
}

/* Which picture a field says, AI_PIC_*; 0 none. */
static int pic_said(const cJSON *o)
{
    static const char *const keys[] = { "ImgType", "ImageType", "PicType", "PictureKind", "SnapType", "ImgKind",
                                        "PicKind", "ImgTypeMsk", NULL };
    const cJSON *v = item(o, keys);
    if (!v) {
        /* PictureType is the format ("jpg") in the examples; a firmware
         * that puts the kind there is taken too. */
        const cJSON *pt = cJSON_GetObjectItemCaseSensitive(o, "PictureType");
        if (cJSON_IsString(pt) && strcasecmp(pt->valuestring, "jpg") && strcasecmp(pt->valuestring, "jpeg")) v = pt;
        else if (cJSON_IsNumber(pt)) v = pt;
    }
    /* 3 in ImgType alone: in a mask (ImgTypeMsk) it is both of the others. */
    if (cJSON_IsNumber(v) && v->valueint == 3)
        return v == cJSON_GetObjectItemCaseSensitive(o, "ImgType") ? AI_PIC_PLATE : 0;
    if (cJSON_IsNumber(v)) return v->valueint == 1 ? AI_PIC_FULL : v->valueint == 2 ? AI_PIC_TARGET : 0;
    if (!cJSON_IsString(v)) return 0;
    const char *s = v->valuestring;
    if (!strcmp(s, "1") || has(s, "full") || has(s, "big") || has(s, "scene") || has(s, "panoram") ||
        has(s, "background") || has(s, "whole"))
        return AI_PIC_FULL;
    if (!strcmp(s, "2") || has(s, "target") || has(s, "small") || has(s, "crop") || has(s, "feature") ||
        has(s, "object") || has(s, "plate") || has(s, "face") || has(s, "cutout"))
        return AI_PIC_TARGET;
    return 0;
}

static ai_kind_t kind_from(const char *w)
{
    if (!w || !*w) return AI_KIND_NONE;
    if (has(w, "plate")) return AI_KIND_PLATE;
    if (has(w, "face") || !strcasecmp(w, "FDR")) return AI_KIND_FACE;
    if (has(w, "human") || has(w, "person") || has(w, "people") || has(w, "body") || has(w, "pedestrian"))
        return AI_KIND_HUMAN;
    if (has(w, "vehicle") || has(w, "car") || has(w, "motor")) return AI_KIND_VEHICLE;
    return AI_KIND_NONE;
}

int ai_push_json(const char *json, size_t len, ai_push_t *p)
{
    while (len && (json[len - 1] == 0 || json[len - 1] == '\n' || json[len - 1] == '\r')) --len;
    cJSON *doc = cJSON_ParseWithLength(json, len);
    if (!doc) return -1;
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(doc, "Name");
    const cJSON *o = cJSON_GetObjectItemCaseSensitive(doc, "OPIntelAnalysePushImg");
    int ours = cJSON_IsString(name) && !strcmp(name->valuestring, "OPIntelAnalysePushImg");
    if (!cJSON_IsObject(o)) o = ours ? doc : NULL;
    if (!o) {
        cJSON_Delete(doc);
        return -1;
    }
    p->kind = AI_KIND_NONE;
    p->detect[0] = p->object[0] = p->cam_time[0] = p->plate[0] = 0;
    p->color = p->plate_type = p->conf = p->enter = p->clear = -1;
    p->unconfirmed = 0;
    memset(&p->box, 0, sizeof p->box);

    static const char *const k_detect[] = { "FaceDetectType", "DetectType", "IntelType", "EventType", "Type",
                                            "ObjectType", NULL };
    static const char *const k_object[] = { "VehicleID", "ObjectID", "ObjectId", "TargetID", "TrackID", "HumanID",
                                            "FaceID", "PersonID", "ID", "Id", NULL };
    static const char *const k_time[] = { "Time", "SnapTime", "TCPTime", NULL };
    static const char *const k_plate[] = { "CarPlate", "PlateCode", "PlateNumber", "PlateNo", "Plate", NULL };
    static const char *const k_color[] = { "CarPlateColor", "PlateColor", NULL };
    static const char *const k_conf[] = { "CarPlateAccuracy", "PlateAccuracy", "Accuracy", "Confidence",
                                          "Similarity", "Score", NULL };
    static const char *const k_rects[] = { "PlateRect", "TargetRect", "Rect", "ObjectRect", "HumanRect", "BodyRect",
                                           "FaceRect", NULL };
    const cJSON *v;
    if ((v = item(o, k_detect)) && cJSON_IsString(v)) snprintf(p->detect, sizeof p->detect, "%s", v->valuestring);
    if ((v = item(o, k_object))) text_of(v, p->object, sizeof p->object);
    if ((v = item(o, k_time))) text_of(v, p->cam_time, sizeof p->cam_time);
    if ((v = item(o, k_plate)) && cJSON_IsString(v)) snprintf(p->plate, sizeof p->plate, "%s", v->valuestring);
    if ((v = item(o, k_color))) {
        if (cJSON_IsString(v) && !cJSON_IsNumber(v) && v->valuestring[0] && (v->valuestring[0] < '0' || v->valuestring[0] > '9')) {
            for (int c = 0; c < 5; ++c)
                if (has(v->valuestring, ai_plate_color(c))) p->color = c;
            if (p->color < 0) p->color = 4;
        } else {
            int c = int_of(v, -1);
            p->color = c >= 0 && c <= 4 ? c : c > 4 ? 4 : -1;
        }
    }
    double d;
    if ((v = item(o, k_conf)) && num_of(v, &d) == 0 && d >= 0) {
        if (d > 0 && d <= 1.0) d *= 100;        /* a fraction */
        p->conf = d > 100 ? 100 : (int)(d + 0.5);
    }
    if ((v = cJSON_GetObjectItemCaseSensitive(o, "PlateType"))) p->plate_type = int_of(v, -1);
    if ((v = cJSON_GetObjectItemCaseSensitive(o, "EnterOrLeave"))) p->enter = int_of(v, -1);
    if ((v = cJSON_GetObjectItemCaseSensitive(o, "Clearness"))) p->clear = int_of(v, -1);
    p->unconfirmed = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(o, "Unconfirmed"));
    /* The box: the old schema's CarPlateX..., a ...Rect object, plain X..
     * at the top. */
    static const char *const kpx[] = { "CarPlateX", NULL }, *const kpy[] = { "CarPlateY", NULL };
    static const char *const kpw[] = { "CarPlateWidth", NULL }, *const kph[] = { "CarPlateHeight", NULL };
    const cJSON *bx = item(o, kpx), *by = item(o, kpy), *bw = item(o, kpw), *bh = item(o, kph);
    if (bx && by && bw && bh) {
        ai_box_t b = { int_of(bx, -1), int_of(by, -1), int_of(bw, 0), int_of(bh, 0) };
        if (b.x >= 0 && b.y >= 0 && b.w > 0 && b.h > 0) p->box = b;
    }
    for (int i = 0; !p->box.w && k_rects[i]; ++i) rect_of(cJSON_GetObjectItemCaseSensitive(o, k_rects[i]), &p->box);
    if (!p->box.w) rect_of(o, &p->box);
    int said = pic_said(o);
    if (said) p->pic = said;

    if (p->plate[0]) p->kind = AI_KIND_PLATE;
    else p->kind = kind_from(p->detect);
    if (p->kind == AI_KIND_NONE) {
        /* IntelType at the top, as the subscription says it. */
        const cJSON *it = cJSON_GetObjectItemCaseSensitive(doc, "IntelType");
        if (cJSON_IsString(it)) {
            p->kind = !strcmp(it->valuestring, "CarPlate") ? AI_KIND_PLATE : kind_from(it->valuestring);
            if (!p->detect[0]) snprintf(p->detect, sizeof p->detect, "%s", it->valuestring);
        }
    }
    cJSON_Delete(doc);
    return 0;
}

int ai_push_parse(const uint8_t *b, size_t len, ai_push_t *p, size_t *need)
{
    memset(p, 0, sizeof *p);
    if (!ai_push_looks(b, len)) return -1;
    uint32_t il = get32(b), jl = get32(b + 8);
    /* The JSON after the picture, past the padding when there is some:
     * the least is no padding at all. */
    size_t at = AI_PUSH_HDR + (size_t)il, least = at + jl - 1;
    if (len < least) {
        *need = least;
        return 1;
    }
    size_t j = at;
    while (j < len && j < at + 64 && b[j] != '{') ++j;
    if (j >= len || b[j] != '{') {
        if (len < at + AI_PUSH_PAD + jl) {
            *need = at + AI_PUSH_PAD + jl;
            return 1;
        }
        return -1;
    }
    size_t avail = len - j, jlen = jl > avail ? avail : jl;
    const uint8_t *nul = memchr(b + j, 0, jlen);
    if (nul) jlen = (size_t)(nul - (b + j));
    else if (jl > avail) {                  /* the JSON's end still to come */
        *need = j + jl;
        return 1;
    }
    if (ai_push_json((const char *)b + j, jlen, p) < 0) return -1;
    if (il >= 4 && b[AI_PUSH_HDR] == 0xFF && b[AI_PUSH_HDR + 1] == 0xD8) {
        p->jpeg = b + AI_PUSH_HDR;
        p->jpeg_len = il;
        if (ai_jpeg_size(p->jpeg, il, &p->jpeg_w, &p->jpeg_h) < 0) p->jpeg_w = p->jpeg_h = 0;
    }
    return 0;
}

size_t ai_push_sub_json(char *out, size_t cap, uint32_t session, int ch, const char *intel, const char *opr,
                        int mask)
{
    int n = snprintf(out, cap,
                     "{\"Name\":\"OPIntelAnalysePushImg\",\"SessionID\":\"0x%08X\",\"OPIntelAnalysePushImg\":"
                     "{\"Channel\":%d,\"IntelType\":\"%s\",\"Opr\":\"%s\",\"ImgTypeMsk\":%d}}",
                     session, ch, intel, opr, mask);
    return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}

int ai_push_ret(const char *body, size_t len)
{
    while (len && (body[len - 1] == 0 || body[len - 1] == '\n')) --len;
    cJSON *doc = cJSON_ParseWithLength(body, len);
    if (!doc) return -1;
    const cJSON *r = cJSON_GetObjectItemCaseSensitive(doc, "Ret");
    int ret = cJSON_IsNumber(r) ? r->valueint : -1;
    cJSON_Delete(doc);
    return ret;
}

/* ---- pairing ------------------------------------------------------------------------------ */

void ai_pair_init(ai_pair_t *p, int mask)
{
    memset(p, 0, sizeof *p);
    p->mask = mask ? mask : AI_PIC_BOTH;
}

void ai_pair_plate(ai_pair_t *p, int on) { p->plate = on ? AI_PLATE_ASKED : AI_PLATE_OFF; }

static void slot_free(ai_pair_t *p, int i)
{
    free(p->s[i].plate);
    free(p->s[i].pic[0]);
    free(p->s[i].pic[1]);
    memset(&p->s[i], 0, sizeof p->s[i]);
}

/* Smaller than QVGA: no camera's frame, so a crop. */
static int crop_sized(int w, int h) { return w > 0 && w < 320 && h < 240; }

/* Which of a slot's pictures is the frame: what the pushes said, else
 * the larger, else (one alone) by the box or its size. */
static void emit(ai_pair_t *p, int i, ai_shot_fn fn, void *user)
{
    __typeof__(p->s[0]) *s = &p->s[i];
    ai_shot_t shot;
    memset(&shot, 0, sizeof shot);
    shot.meta = s->meta;
    shot.meta.jpeg = NULL;
    shot.meta.jpeg_len = 0;
    int as[2] = { s->said[0], s->n > 1 ? s->said[1] : 0 };
    if (s->n == 2 && !as[0] && !as[1] && crop_sized(s->w[0], s->h[0]) && crop_sized(s->w[1], s->h[1])) {
        /* Two crops of one target (a stock XM camera's face, entering and
         * leaving): the clearer one, else the larger. */
        int best = s->clear[0] != s->clear[1] ? s->clear[1] > s->clear[0]
                                              : (long)s->w[1] * s->h[1] > (long)s->w[0] * s->h[0];
        if (best) {
            uint8_t *t = s->pic[0];
            s->pic[0] = s->pic[1];
            s->pic[1] = t;
            s->len[0] = s->len[1];
            s->w[0] = s->w[1];
            s->h[0] = s->h[1];
        }
        free(s->pic[1]);
        s->pic[1] = NULL;
        s->n = 1;
        as[0] = AI_PIC_TARGET;
    } else if (s->n == 2) {
        if (!as[0] && as[1]) as[0] = as[1] ^ AI_PIC_BOTH;
        if (!as[1] && as[0]) as[1] = as[0] ^ AI_PIC_BOTH;
        if (!as[0] || as[0] == as[1]) {
            long a0 = (long)s->w[0] * s->h[0], a1 = (long)s->w[1] * s->h[1];
            if (a0 == a1) {
                a0 = (long)s->len[0];
                a1 = (long)s->len[1];
            }
            as[0] = a0 >= a1 ? AI_PIC_FULL : AI_PIC_TARGET;
            as[1] = as[0] ^ AI_PIC_BOTH;
        }
    } else if (s->n == 1 && !as[0]) {
        const ai_box_t *b = &s->meta.box;
        if (p->mask == AI_PIC_FULL || p->mask == AI_PIC_TARGET) as[0] = p->mask;
        else if (b->w && s->w[0] && (s->w[0] >= 2 * b->w || s->h[0] >= 2 * b->h)) as[0] = AI_PIC_FULL;
        else if (b->w && s->w[0]) as[0] = AI_PIC_TARGET;
        /* No box in pixels: a stock XM IPC asked for both sends its face's
         * crop alone (48x48 measured), its box in 0..8191. */
        else if (crop_sized(s->w[0], s->h[0])) as[0] = AI_PIC_TARGET;
        else as[0] = AI_PIC_FULL;
    }
    for (int k = 0; k < s->n; ++k) {
        if (as[k] == AI_PIC_FULL) {
            shot.full = s->pic[k];
            shot.full_len = s->len[k];
            shot.full_w = s->w[k];
            shot.full_h = s->h[k];
        } else {
            shot.target = s->pic[k];
            shot.target_len = s->len[k];
            shot.target_w = s->w[k];
            shot.target_h = s->h[k];
        }
    }
    if (s->plate) {
        shot.plate = s->plate;
        shot.plate_len = s->plate_len;
        shot.plate_w = s->plate_w;
        shot.plate_h = s->plate_h;
    }
    if (fn) fn(user, &shot);
    slot_free(p, i);
}

/* The same detection: its object id, else its time and plate. */
static int same(const ai_push_t *a, const ai_push_t *b)
{
    if (a->kind != b->kind) return 0;
    if (a->object[0] || b->object[0]) return !strcmp(a->object, b->object);
    return !strcmp(a->cam_time, b->cam_time) && !strcmp(a->plate, b->plate);
}

/* Slot `i`'s plate may still have a picture of its own coming. */
static int plate_due(const ai_pair_t *p, int i)
{
    return p->s[i].meta.kind == AI_KIND_PLATE && (p->plate == AI_PLATE_ASKED || p->plate == AI_PLATE_COMES);
}

void ai_pair_add(ai_pair_t *p, const ai_push_t *push, int64_t now_ms, ai_shot_fn fn, void *user)
{
    int i = -1;
    /* the plate's own picture, where it was asked for: beside the two, not one of them */
    int own = push->pic == AI_PIC_PLATE && push->kind == AI_KIND_PLATE && p->plate != AI_PLATE_OFF;
    int said = push->pic == AI_PIC_PLATE ? 0 : push->pic;
    if (own) p->plate = AI_PLATE_COMES;
    for (int k = 0; k < AI_PAIR_SLOTS && i < 0; ++k)
        if (p->s[k].used && same(&p->s[k].meta, push)) i = k;
    /* Its twin's place is taken already (a picture said the same kind as
     * the one held, or a third one): the held one is complete as it is. */
    if (i >= 0 && (own ? p->s[i].plate != NULL
                       : p->s[i].n == 2 || (said && p->s[i].n && p->s[i].said[0] == said))) {
        emit(p, i, fn, user);
        i = -1;
    }
    if (i < 0) {
        int oldest = 0;
        for (int k = 0; k < AI_PAIR_SLOTS && i < 0; ++k) {
            if (!p->s[k].used) i = k;
            else if (p->s[k].since_ms < p->s[oldest].since_ms) oldest = k;
        }
        if (i < 0) {
            emit(p, oldest, fn, user);
            i = oldest;
        }
        p->s[i].used = 1;
        p->s[i].meta = *push;
        p->s[i].since_ms = now_ms;
    } else {
        /* The twin may say more (the plate's box, its confidence). */
        ai_push_t *m = &p->s[i].meta;
        if (!m->box.w) m->box = push->box;
        if (m->conf < 0) m->conf = push->conf;
        if (m->color < 0) m->color = push->color;
        if (!m->plate[0]) snprintf(m->plate, sizeof m->plate, "%s", push->plate);
    }
    __typeof__(p->s[0]) *s = &p->s[i];
    if (own && push->jpeg && push->jpeg_len) {
        s->plate = malloc(push->jpeg_len);
        if (s->plate) {
            memcpy(s->plate, push->jpeg, push->jpeg_len);
            s->plate_len = push->jpeg_len;
            s->plate_w = push->jpeg_w;
            s->plate_h = push->jpeg_h;
        }
    } else if (push->jpeg && push->jpeg_len && s->n < 2) {
        uint8_t *c = malloc(push->jpeg_len);
        if (c) {
            memcpy(c, push->jpeg, push->jpeg_len);
            s->pic[s->n] = c;
            s->len[s->n] = push->jpeg_len;
            s->w[s->n] = push->jpeg_w;
            s->h[s->n] = push->jpeg_h;
            s->said[s->n] = said;
            s->clear[s->n] = push->clear;
            ++s->n;
        }
    }
    int want = p->mask == AI_PIC_BOTH ? 2 : 1;
    if (s->n >= want && (s->plate || !plate_due(p, i))) emit(p, i, fn, user);
}

void ai_pair_due(ai_pair_t *p, int64_t now_ms, ai_shot_fn fn, void *user)
{
    for (int k = 0; k < AI_PAIR_SLOTS; ++k)
        if (p->s[k].used && now_ms - p->s[k].since_ms >= AI_PAIR_MS) {
            /* The two came and no third: this camera takes 7 as 3, and its
             * next plates do not wait. (One that has sent it once is
             * always waited for.) */
            if (p->plate == AI_PLATE_ASKED && plate_due(p, k) && p->s[k].n == 2) p->plate = AI_PLATE_NONE;
            emit(p, k, fn, user);
        }
}

void ai_pair_flush(ai_pair_t *p, ai_shot_fn fn, void *user)
{
    for (int k = 0; k < AI_PAIR_SLOTS; ++k)
        if (p->s[k].used) {
            if (fn) emit(p, k, fn, user);
            else slot_free(p, k);
        }
}

/* ---- what the cameras accepted (not pure: a table for all threads) ----------------------- */

#define AI_CH_MAX 64
static _Atomic unsigned g_accepted[AI_CH_MAX];

void ai_push_set_accepted(int ch, unsigned kinds)
{
    if (ch >= 0 && ch < AI_CH_MAX) atomic_store(&g_accepted[ch], kinds);
}

unsigned ai_push_accepted(void)
{
    unsigned k = 0;
    for (int i = 0; i < AI_CH_MAX; ++i) k |= atomic_load(&g_accepted[i]);
    return k;
}
