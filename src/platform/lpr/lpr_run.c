/* SPDX-License-Identifier: GPL-3.0-or-later */
/* lpr_run.c — licence plates beside the recorder's detection (lpr_run.h):
 * the model picked, the vehicles tracked and aimed at, each look read
 * through the backend's networks and the arithmetic in lpr.c, and the
 * reads of a vehicle voted into one plate. */
#include "lpr_run.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lpr_head.h"
#include "lpr_model.h"
#include "track.h"

#define LPR_CONFIRM_READS 2         /* agreeing reads that confirm a plate */
#define LPR_CONFIRM_CONF  0.90f     /* or one read this sure */
#define LPR_OUT_Q         8         /* decisions a camera keeps until taken */

/* ---- the model -------------------------------------------------------------------- */

/* Names in version order: runs of digits compare as numbers, so
 * lpr-world-v10 comes after lpr-world-v9. */
static int name_cmp(const char *a, const char *b)
{
    while (*a && *b) {
        if (*a >= '0' && *a <= '9' && *b >= '0' && *b <= '9') {
            unsigned long x = strtoul(a, (char **)&a, 10), y = strtoul(b, (char **)&b, 10);
            if (x != y) return x < y ? -1 : 1;
            continue;
        }
        if (*a != *b) return (unsigned char)*a - (unsigned char)*b;
        a++, b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

/* File `i` of model `m` (NULL: the first models' fixed names). */
static void model_path(char *out, size_t size, const char *dir, const LprModel *m, const char *ext, int i)
{
    static const char *const base[] = { "lpr_spotter", "lpr_stn", "lpr_rec" };
    const char *net[] = { m ? m->spotter : base[0], m ? m->stn : base[1], m ? m->rec : base[2] };
    if (i < 3)
        snprintf(out, size, "%s/%s%s", dir, net[i], ext);
    else
        snprintf(out, size, "%s/%s", dir, m ? m->decoder : "lpr_dec.bin");
}

/* Every file of model `m` is there, the STN's head too where it is split:
 * a set copied in part is not one to read with. */
static bool files_there(const char *dir, const LprModel *m, const char *ext, bool stn_head, bool log,
                        LprFiles *out)
{
    char path[LPR_PATH], head[LPR_PATH];
    for (int i = 0; i < LPR_MODEL_FILES; i++) {
        model_path(path, sizeof path, dir, m, ext, i);
        if (access(path, R_OK)) {
            if (log) log_e("plate reading needs %s, and it is not there", path);
            return false;
        }
        if (out) memcpy(out->path[i], path, sizeof path);
        if (i == 1 && stn_head && (!lpr_stn_head_path(head, sizeof head, path) || access(head, R_OK))) {
            if (log) log_e("plate reading needs %s, the head of %s, and it is not there", head, path);
            return false;
        }
    }
    return true;
}

bool lpr_find_model(const char *dir, const char *ext, bool stn_head, bool log, LprFiles *out)
{
    memset(out, 0, sizeof *out);
    LprModel *m = malloc(sizeof *m);
    if (!m) return false;
    char best[LPR_MODEL_NAME + 8] = "", path[LPR_PATH];
    int sets = 0;
    DIR *d = opendir(dir);
    for (struct dirent *e; d && (e = readdir(d));) {
        const size_t len = strlen(e->d_name);
        if (strncmp(e->d_name, "lpr-", 4) || len < 6 || len >= sizeof best || strcmp(e->d_name + len - 5, ".json"))
            continue;
        if (snprintf(path, sizeof path, "%s/%s", dir, e->d_name) >= (int)sizeof path || !lpr_model_is_set(path))
            continue;
        if (!lpr_model_load(m, path) || !files_there(dir, m, ext, stn_head, false, NULL)) {
            if (log) log_w("%s names files that are not there; passed over", path);
            continue;
        }
        sets++;
        if (!*best || name_cmp(e->d_name, best) > 0) memcpy(best, e->d_name, len + 1);
    }
    if (d) closedir(d);
    bool ok;
    if (sets) {
        if (sets > 1 && log) log_w("%d plate models in %s; reading with %s", sets, dir, best);
        snprintf(out->manifest, sizeof out->manifest, "%s/%s", dir, best);
        ok = lpr_model_load(m, out->manifest) && files_there(dir, m, ext, stn_head, log, out);
    } else {
        ok = files_there(dir, NULL, ext, stn_head, log, out);
    }
    free(m);
    return ok;
}

/* ---- the reader ------------------------------------------------------------------- */

struct LprReader {
    LprBackend    be;
    LprDecoder    dec;
    LprModel      model;
    LprRegionHead region;
    LprTps       *tps;
    uint64_t      engine_us, looks;
    uint8_t       crop[LPR_CROP_H * LPR_CROP_W * 3];
    uint8_t       rect[LPR_RECT_H * LPR_RECT_W * 3];
    float         grid[LPR_RECT_H * LPR_RECT_W * 2];
    float         probs[LPR_READ_TRIES][LPR_STEPS][LPR_GLYPHS_MAX];
    float         regions[LPR_READ_TRIES][LPR_REGIONS_MAX];
    bool          has_region[LPR_READ_TRIES];
};

LprReader *lpr_reader_open(const LprBackend *be, const char *dir, const LprFiles *f)
{
    LprReader *r = calloc(1, sizeof *r);
    if (!r) {
        if (be->free) be->free(be->be);
        return NULL;
    }
    r->be = *be;
    char path[LPR_PATH];
    if (!f->manifest[0])
        lpr_model_builtin(&r->model);
    else if (!lpr_model_load(&r->model, f->manifest))
        goto bad;
    if (!lpr_decoder_load(&r->dec, f->path[3]) || !(r->tps = malloc(sizeof *r->tps))) goto bad;
    if (r->dec.vocab != r->model.glyphs + 3) {
        log_e("the decoder reads %d glyphs, its manifest names %d", r->dec.vocab - 3, r->model.glyphs);
        goto bad;
    }
    lpr_tps_init(r->tps);
    /* One model for every camera: the formats a read is matched against. */
    lpr_model_use(&r->model);
    if (r->model.regions && *r->model.region_file) {
        snprintf(path, sizeof path, "%s/%s", dir, r->model.region_file);
        if (!lpr_region_load(&r->region, path, r->model.regions)) log_w("plates are read without their country");
    }
    log_i("plates read with %s: %d glyphs, %d plate formats%s", *r->model.name ? r->model.name : "the first model",
          r->model.glyphs, r->model.variants, r->region.blob ? ", and their country" : "");
    return r;
bad:
    lpr_reader_close(r);
    return NULL;
}

void lpr_reader_close(LprReader *r)
{
    if (!r) return;
    if (lpr_model_current() == &r->model) lpr_model_use(NULL);
    lpr_decoder_free(&r->dec);
    lpr_region_free(&r->region);
    free(r->tps);
    if (r->be.free) r->be.free(r->be.be);
    free(r);
}

void lpr_reader_stats(LprReader *r, uint64_t *engine_us, uint64_t *looks)
{
    *engine_us = r->engine_us;
    *looks = r->looks;
    r->engine_us = r->looks = 0;
}

/* ---- a camera's reads ------------------------------------------------------------- */

struct LprChan {
    LprSched       sched;
    DetectTracker *tracker;
    int            w, h;
    LprOut         q[LPR_OUT_Q];
    int            qn;
};

LprChan *lpr_chan_new(int w, int h)
{
    LprChan *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    if (!(c->tracker = detect_tracker_new(NULL))) {
        free(c);
        return NULL;
    }
    c->w = w;
    c->h = h;
    /* Narrower than a twentieth of the picture, a plate is a few pixels.
     * No fallback: it aims at motion no vehicle accounts for, and the
     * recorder has no motion of the picture to give it. */
    lpr_sched_init(&c->sched, w / 20, false, LPR_CONFIRM_READS, LPR_CONFIRM_CONF, 0);
    return c;
}

void lpr_chan_free(LprChan *c)
{
    if (!c) return;
    lpr_vote_free(&c->sched.vote);
    detect_tracker_free(c->tracker);
    free(c);
}

int lpr_chan_size_is(const LprChan *c, int w, int h) { return c->w == w && c->h == h; }

static void put(LprChan *c, const LprOut *o)
{
    if (c->qn == LPR_OUT_Q) memmove(&c->q[0], &c->q[1], sizeof c->q[0] * (LPR_OUT_Q - 1)), --c->qn;
    c->q[c->qn++] = *o;
}

int lpr_reader_probe(LprReader *r, const uint8_t *nv12, char *text, float *conf)
{
    *text = 0;
    *conf = 0;
    LprMap s8, s16;
    lpr_nv12_half(nv12, LPR_ROI_W, nv12 + LPR_ROI_W * LPR_ROI_H, LPR_ROI_W, LPR_ROI_W, LPR_ROI_H,
                  r->be.spot_in(r->be.be));
    if (!r->be.spot(r->be.be, &s8, &s16, &r->engine_us)) return -1;
    LprPlate plate[LPR_MAX_PLATES];
    const int n = lpr_spot_decode(&s8, &s16, LPR_SPOT_SCORE, LPR_SPOT_NMS, plate, LPR_MAX_PLATES);
    LprChan *c = lpr_chan_new(LPR_ROI_W, LPR_ROI_H);
    if (!c) return -1;
    const LprAim aim = { .roi = { 0, 0, LPR_ROI_W, LPR_ROI_H }, .vehicle = { 0, 0, LPR_ROI_W, LPR_ROI_H }, .key = 1 };
    int rc = n;
    if (!lpr_chan_read(r, c, &aim, nv12, 0, 1000)) rc = -1;
    for (int i = 0; rc >= 0 && i < LPR_VOTE_SLOTS; i++) {
        const LprVoteSlot *s = &c->sched.vote.slot[i];
        if (s->key != 1) continue;
        const LprCandidate *k = lpr_vote_confirmed(&c->sched.vote, 1);
        snprintf(text, LPR_TEXT_MAX, "%s", k ? k->text : s->best_text);
        *conf = k ? 1.0f : s->best_conf;
    }
    lpr_chan_free(c);
    return rc;
}

bool lpr_chan_take(LprChan *c, LprOut *out)
{
    if (!c->qn) return false;
    *out = c->q[0];
    memmove(&c->q[0], &c->q[1], sizeof c->q[0] * (size_t)--c->qn);
    return true;
}

/* A vehicle that left without a confirmed plate, its best read worth
 * saying: handed out once, marked unconfirmed. */
static void unconfirmed(LprChan *c, const LprUnconfirmed *u, uint64_t now_ms)
{
    if (!lpr_sched_fresh_as(&c->sched, u->text, now_ms, true)) return;
    LprOut o = { .conf = (int)(u->conf * 100 + 0.5f), .unconfirmed = true, .plate = u->plate, .vehicle = u->plate,
                 .vehicle_id = u->key < LPR_FALLBACK_KEY ? u->key : 0, .pts_us = u->pts_us };
    snprintf(o.text, sizeof o.text, "%s", u->text);
    uint8_t rc = 0;
    const LprModel *m = lpr_model_current();
    if (m) lpr_region_pick(m, u->region_sum, u->region_n, u->text, o.region, &rc);
    o.region_conf = rc;
    put(c, &o);
}

bool lpr_chan_aim(LprChan *c, const DetectBox *boxes, int n, uint64_t now_ms, LprAim *aim)
{
    LprUnconfirmed u;
    while (lpr_vote_take_unconfirmed(&c->sched.vote, now_ms, &u)) unconfirmed(c, &u, now_ms);
    /* The vehicles, tracked: the votes are a vehicle's, by its id. */
    DetectBox v[ANALYTICS_MAX_RECTS];
    uint16_t ids[ANALYTICS_MAX_RECTS];
    int nv = 0;
    for (int i = 0; i < n && nv < ANALYTICS_MAX_RECTS; i++)
        if (boxes[i].cls == ACLASS_VEHICLE) v[nv++] = boxes[i];
    detect_tracker_update(c->tracker, v, nv, (long)now_ms, ids);
    AnalyticsEvent objects = { .source = ASRC_OBJECT, .active = nv > 0, .frame_w = (u32)c->w, .frame_h = (u32)c->h };
    for (int i = 0; i < nv; i++)
        if (analytics_event_add(&objects, v[i].x, v[i].y, v[i].w, v[i].h, ACLASS_VEHICLE,
                                (u8)(v[i].score * 100 + 0.5f)))
            objects.rect[objects.count - 1].id = ids[i];
    /* No motion source: every vehicle still to be read is a candidate, and
     * one standing still is looked at ever more seldom (lpr_vote_due). */
    return lpr_schedule(&c->sched, &objects, NULL, c->w, c->h, now_ms, aim);
}

void lpr_chan_refused(LprChan *c, const LprAim *aim, uint64_t now_ms)
{
    char none[LPR_TEXT_MAX] = "";
    const LprLookInfo look = { .look = LPR_LOOK_NOPLATE };
    lpr_vote_read(&c->sched.vote, aim->key, &look, now_ms, none);
}

/* The reads of one look, as far as each candidate got. */
typedef struct {
    LprReader      *r;
    const LprAim   *aim;
    const uint8_t  *nv12;
    const LprPlate *plate;
    const int      *cand;
    float           sx, sy;         /* the look's pixels to the picture's */
    float           quad[LPR_READ_TRIES][8];
    LprRect         box[LPR_READ_TRIES];
    char            text[LPR_READ_TRIES][LPR_TEXT_MAX];
    float           glyph_conf[LPR_READ_TRIES][LPR_STEPS];
    int             glyphs[LPR_READ_TRIES];
    bool            blown[LPR_READ_TRIES];
} LprReads;

/* Candidate k: cropped, straightened and read. */
static bool read_try(void *ctx, int k, LprTry *t)
{
    LprReads *rd = ctx;
    LprReader *r = rd->r;
    const LprPlate *p = &rd->plate[rd->cand[k]];
    float *quad = rd->quad[k];
    for (int i = 0; i < 8; i++) quad[i] = p->quad[i] * 2;
    float x0 = quad[0], y0 = quad[1], x1 = quad[0], y1 = quad[1];
    for (int i = 1; i < 4; i++) {
        x0 = quad[i * 2] < x0 ? quad[i * 2] : x0;
        x1 = quad[i * 2] > x1 ? quad[i * 2] : x1;
        y0 = quad[i * 2 + 1] < y0 ? quad[i * 2 + 1] : y0;
        y1 = quad[i * 2 + 1] > y1 ? quad[i * 2 + 1] : y1;
    }
    rd->box[k] = (LprRect){ (int)(rd->aim->roi.x + x0 * rd->sx), (int)(rd->aim->roi.y + y0 * rd->sy),
                            (int)((x1 - x0) * rd->sx), (int)((y1 - y0) * rd->sy) };
    const uint8_t *y = rd->nv12, *uv = rd->nv12 + LPR_ROI_W * LPR_ROI_H;
    lpr_crop(y, LPR_ROI_W, uv, LPR_ROI_W, LPR_ROI_W, LPR_ROI_H, quad, LPR_CROP_PAD, r->be.bt601, r->crop);
    /* Glare has nothing left to read, and the recognizer reads something
     * into it all the same: such a look is not a vote unless it reads surely. */
    float sat;
    rd->blown[k] = lpr_crop_blown(r->crop, &sat);
    float raw[2 * LPR_K];
    if (!r->be.stn(r->be.be, r->crop, raw, &r->engine_us)) return false;
    lpr_tps_grid(r->tps, raw, r->grid);
    lpr_grid_sample(r->crop, r->grid, r->rect);
    LprMap feat, proj;
    if (!r->be.rec(r->be.be, r->rect, &feat, &proj, &r->engine_us)) return false;
    rd->glyphs[k] = 0;
    const float conf =
        lpr_decode_probs(&r->dec, &feat, &proj, rd->text[k], rd->glyph_conf[k], &rd->glyphs[k], r->probs[k]);
    r->has_region[k] = r->region.blob && lpr_region_probs(&r->region, &feat, r->regions[k]);
    float low = rd->glyphs[k] ? 1.0f : 0.0f;
    for (int g = 0; g < rd->glyphs[k] && g < LPR_STEPS; g++)
        low = rd->glyph_conf[k][g] < low ? rd->glyph_conf[k][g] : low;
    *t = (LprTry){ .text = rd->text[k][0] != '\0', .conf = conf, .low = low, .h = rd->box[k].h, .blown = rd->blown[k] };
    return true;
}

bool lpr_chan_read(LprReader *r, LprChan *c, const LprAim *aim, const uint8_t *nv12, uint64_t pts_us,
                   uint64_t now_ms)
{
    const uint8_t *y = nv12, *uv = nv12 + LPR_ROI_W * LPR_ROI_H;
    r->looks++;
    lpr_nv12_half(y, LPR_ROI_W, uv, LPR_ROI_W, LPR_ROI_W, LPR_ROI_H, r->be.spot_in(r->be.be));
    LprMap s8, s16;
    if (!r->be.spot(r->be.be, &s8, &s16, &r->engine_us)) {
        lpr_chan_refused(c, aim, now_ms);
        return false;
    }
    LprPlate plate[LPR_MAX_PLATES];
    const int n = lpr_spot_decode(&s8, &s16, LPR_SPOT_SCORE, LPR_SPOT_NMS, plate, LPR_MAX_PLATES);
    const float sx = (float)aim->roi.w / LPR_ROI_W, sy = (float)aim->roi.h / LPR_ROI_H;
    /* The plates on this vehicle, surest first: those whose centre lies in
     * its box (not a neighbour's at the edge), shaped like a plate. */
    int cand[LPR_READ_TRIES], nc = 0, on_it = 0;
    for (int i = 0; i < n && nc < LPR_READ_TRIES; i++) {
        const float cx = aim->roi.x + plate[i].cx * 2 * sx, cy = aim->roi.y + plate[i].cy * 2 * sy;
        if (!aim->fallback && (cx < aim->vehicle.x || cx > aim->vehicle.x + aim->vehicle.w || cy < aim->vehicle.y ||
                               cy > aim->vehicle.y + aim->vehicle.h))
            continue;
        on_it++;
        if (lpr_plate_shape_ok(&plate[i])) cand[nc++] = i;
    }
    char confirmed[LPR_TEXT_MAX];
    LprLookInfo look = { .look = on_it ? LPR_LOOK_SHAPE : LPR_LOOK_NOPLATE };
    if (!nc) {
        log_d("look at vehicle %u: %d plates, %s", aim->key, n, on_it ? "none shaped like one" : "none on it");
        lpr_vote_read(&c->sched.vote, aim->key, &look, now_ms, confirmed);
        return true;
    }
    const LprVote *v = &c->sched.vote;
    LprReads rd = { .r = r, .aim = aim, .nv12 = nv12, .plate = plate, .cand = cand, .sx = sx, .sy = sy };
    LprTry tries[LPR_READ_TRIES];
    int done = 0;
    const int k = lpr_try_reads(nc, read_try, &rd, v->vote_min, v->glyph_min, tries, &done);
    if (k < 0) {
        lpr_chan_refused(c, aim, now_ms);
        return false;
    }
    const char *text = rd.text[k];
    const float conf = tries[k].conf, low = tries[k].low;
    look.plate = rd.box[k];
    look.pts_us = pts_us;
    look.look = LPR_LOOK_READ;
    if (rd.blown[k] && (conf < v->vote_min || low < v->glyph_min)) {
        look.look = LPR_LOOK_BLOWN;
        lpr_vote_read(&c->sched.vote, aim->key, &look, now_ms, confirmed);
        return true;
    }
    look.text = text;
    look.conf = conf;
    look.low = low;
    look.glyph_conf = rd.glyph_conf[k];
    look.glyphs = rd.glyphs[k];
    look.probs = (const float(*)[LPR_GLYPHS_MAX])r->probs[k];
    look.region = r->has_region[k] ? r->regions[k] : NULL;
    const int got = lpr_vote_read(&c->sched.vote, aim->key, &look, now_ms, confirmed);
    log_d("read of vehicle %u: %s whole %.2f, least glyph %.2f, plate %dx%d px%s", aim->key, text[0] ? text : "-",
          conf, low, rd.box[k].w, rd.box[k].h, got & LPR_VOTE_CONFIRMED ? ": confirmed" : "");
    if (!(got & LPR_VOTE_CONFIRMED) || !lpr_sched_fresh(&c->sched, confirmed, now_ms)) return true;
    /* Confirmed by the reads combined or as a known plate: its confidence
     * is theirs, not this look's. */
    float hconf = conf, hgc[LPR_STEPS];
    int hglyphs = 0;
    lpr_vote_how_conf(v, aim->key, &hconf, hgc, &hglyphs);
    LprOut o = { .conf = (int)(hconf * 100 + 0.5f), .plate = rd.box[k],
                 .vehicle = aim->fallback ? rd.box[k] : aim->vehicle,
                 .vehicle_id = aim->fallback ? 0 : aim->key, .pts_us = pts_us };
    snprintf(o.text, sizeof o.text, "%s", confirmed);
    uint8_t rc = 0;
    lpr_vote_region(v, aim->key, confirmed, o.region, &rc);
    o.region_conf = rc;
    put(c, &o);
    return true;
}
