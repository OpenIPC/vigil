/* SPDX-License-Identifier: GPL-3.0-or-later */
/* lpr_run.c — licence plates beside the recorder's detection (lpr_run.h):
 * the model picked, the vehicles tracked and aimed at, each look read
 * through the backend's networks and the arithmetic in lpr.c, and the
 * reads of a vehicle voted into one plate. */
#include "lpr_run.h"

#include <math.h>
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

/* File `i` of model `m` (NULL: the first models' fixed names). False when
 * the path does not fit: cut short, it would name another file. */
static bool model_path(char *out, size_t size, const char *dir, const LprModel *m, const char *ext, int i)
{
    static const char *const base[] = { "lpr_spotter", "lpr_stn", "lpr_rec" };
    const char *net[] = { m ? m->spotter : base[0], m ? m->stn : base[1], m ? m->rec : base[2] };
    const int n = i < 3 ? snprintf(out, size, "%s/%s%s", dir, net[i], ext)
                        : snprintf(out, size, "%s/%s", dir, m ? m->decoder : "lpr_dec.bin");
    return n >= 0 && (size_t)n < size;
}

/* Every file of model `m` is there, the STN's head too where it is split:
 * a set copied in part is not one to read with. */
static bool files_there(const char *dir, const LprModel *m, const char *ext, bool stn_head, bool log,
                        LprFiles *out)
{
    char path[LPR_PATH], head[LPR_PATH];
    for (int i = 0; i < LPR_MODEL_FILES; i++) {
        if (!model_path(path, sizeof path, dir, m, ext, i)) {
            if (log) log_e("the plate set's directory %s is too long a path", dir);
            return false;
        }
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

bool lpr_set_files(const char *dir, const char *manifest, const char *ext, bool stn_head, bool log, LprFiles *out)
{
    memset(out, 0, sizeof *out);
    if (!manifest || !*manifest) return files_there(dir, NULL, ext, stn_head, log, out);
    if (snprintf(out->manifest, sizeof out->manifest, "%s/%s", dir, manifest) >= (int)sizeof out->manifest)
        return false;
    LprModel *m = malloc(sizeof *m);
    bool ok = m && lpr_model_load(m, out->manifest) && files_there(dir, m, ext, stn_head, log, out);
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
        const int n = snprintf(path, sizeof path, "%s/%s", dir, r->model.region_file);
        if (n < 0 || (size_t)n >= sizeof path || !lpr_region_load(&r->region, path, r->model.regions))
            log_w("plates are read without their country");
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
    int            fresh;           /* the last look's vehicles only just seen (track's) */
    LprOut         q[LPR_OUT_Q];
    int            qn;
    /* the last look's vehicles, with their track ids, and when */
    AnalyticsEvent objects;
    uint64_t       objects_ms;
    /* the keyframe lpr_chan_aim_at aims in, and the vehicles aimed at in it */
    uint64_t       key_ms;
    uint32_t       key_read[LPR_KEY_READS];
    int            key_n;
};

LprChan *lpr_chan_new(int w, int h)
{
    LprChan *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    const DetectTrackerParams tp = { .high = LPR_TRACK_SURE, .low = 0.1f, .confirm = 2, .lost_ms = LPR_TRACK_LOST_MS };
    if (!(c->tracker = detect_tracker_new(&tp))) {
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

/* A look's vehicles tracked into c->objects: the votes are a vehicle's, by
 * its id. And the decisions of vehicles that left. Returns how many of them
 * are new: a sure box, wide enough to be read, whose track is not
 * confirmed yet (it has an id, and can be due, from the next look). */
static int track(LprChan *c, const DetectBox *boxes, int n, uint64_t now_ms)
{
    LprUnconfirmed u;
    while (lpr_vote_take_unconfirmed(&c->sched.vote, now_ms, &u)) unconfirmed(c, &u, now_ms);
    DetectBox v[ANALYTICS_MAX_RECTS];
    uint16_t ids[ANALYTICS_MAX_RECTS];
    int nv = 0;
    for (int i = 0; i < n && nv < ANALYTICS_MAX_RECTS; i++)
        if (boxes[i].cls == ACLASS_VEHICLE) v[nv++] = boxes[i];
    detect_tracker_update(c->tracker, v, nv, (int64_t)now_ms, ids);
    c->objects = (AnalyticsEvent){ .source = ASRC_OBJECT, .active = nv > 0, .frame_w = (u32)c->w, .frame_h = (u32)c->h };
    for (int i = 0; i < nv; i++)
        if (analytics_event_add(&c->objects, v[i].x, v[i].y, v[i].w, v[i].h, ACLASS_VEHICLE,
                                (u8)(v[i].score * 100 + 0.5f)))
            c->objects.rect[c->objects.count - 1].id = ids[i];
    c->objects_ms = now_ms;
    int fresh = 0;
    for (int i = 0; i < nv; i++) fresh += !ids[i] && v[i].score >= LPR_TRACK_SURE && v[i].w >= c->sched.min_w;
    c->fresh = fresh;
    return fresh;
}

int lpr_chan_fresh(const LprChan *c)
{
    return c ? c->fresh : 0;
}

bool lpr_chan_aim(LprChan *c, const DetectBox *boxes, int n, uint64_t now_ms, LprAim *aim)
{
    track(c, boxes, n, now_ms);
    /* No motion source: every vehicle still to be read is a candidate, and
     * one standing still is looked at ever more seldom (lpr_vote_due). */
    return lpr_schedule(&c->sched, &c->objects, NULL, c->w, c->h, now_ms, aim);
}

int lpr_chan_track(LprChan *c, const DetectBox *boxes, int n, uint64_t now_ms)
{
    const int fresh = track(c, boxes, n, now_ms);
    if (lpr_schedule_due(&c->sched, &c->objects, NULL, c->w, c->h, now_ms))
        return c->sched.due_quiet ? LPR_TRACK_DUE_QUIET : LPR_TRACK_DUE;
    return fresh ? LPR_TRACK_SOON : LPR_TRACK_NONE;
}

LprRect lpr_box_at(LprRect box, float vx, float vy, int64_t dt_ms, int w, int h)
{
    if (dt_ms > LPR_AHEAD_MAX_MS) dt_ms = LPR_AHEAD_MAX_MS;
    if (dt_ms < -LPR_AHEAD_MAX_MS) dt_ms = -LPR_AHEAD_MAX_MS;
    if (box.w > w) box.w = w;
    if (box.h > h) box.h = h;
    long x = box.x + lrintf(vx * (float)dt_ms / 1000.0f), y = box.y + lrintf(vy * (float)dt_ms / 1000.0f);
    x = x < 0 ? 0 : x > w - box.w ? w - box.w : x;
    y = y < 0 ? 0 : y > h - box.h ? h - box.h : y;
    return (LprRect){ (int)x, (int)y, box.w, box.h };
}

DetectBox lpr_box_scale(float x0, float y0, float x1, float y1, int from_w, int from_h, int w, int h, float score)
{
    float sx = (float)w / (float)from_w, sy = (float)h / (float)from_h;
    float a = fmaxf(x0 * sx, 0), b = fmaxf(y0 * sy, 0), c = fminf(x1 * sx, (float)w), d = fminf(y1 * sy, (float)h);
    DetectBox r = { (int)lrintf(a), (int)lrintf(b), (int)lrintf(c - a), (int)lrintf(d - b), ACLASS_VEHICLE, score };
    if (r.w < 0) r.w = 0;
    if (r.h < 0) r.h = 0;
    return r;
}

bool lpr_chan_aim_at(LprChan *c, uint64_t at_ms, LprAim *aim)
{
    if (at_ms != c->key_ms) {
        c->key_ms = at_ms;
        c->key_n = 0;
    }
    if (c->key_n >= LPR_KEY_READS) return false;
    /* The look's vehicles where they are by the keyframe's time, at their
     * tracks' speed: the look was of the sub-stream some hundreds of
     * milliseconds before or after it. One already read in this picture is
     * left out: a second read of the same picture is no second vote. */
    DetectTrack tr[DETECT_TRACK_MAX];
    const int nt = detect_tracker_tracks(c->tracker, tr, DETECT_TRACK_MAX);
    const int64_t dt = (int64_t)at_ms - (int64_t)c->objects_ms;
    AnalyticsEvent o = c->objects;
    o.count = 0;
    for (int i = 0; i < c->objects.count; i++) {
        AnalyticsRect r = c->objects.rect[i];
        bool done = false;
        for (int k = 0; k < c->key_n; k++) done |= r.id && c->key_read[k] == r.id;
        if (done) continue;
        bool later = false;
        for (int k = 0; k < nt; k++)
            if (r.id && tr[k].id == r.id) {
                /* first seen after the picture was taken (one kept until a
                 * vehicle was due): not in it */
                later = tr[k].first_ms > (int64_t)at_ms;
                const LprRect b = lpr_box_at((LprRect){ r.x, r.y, r.w, r.h }, tr[k].vx, tr[k].vy, dt, c->w, c->h);
                r.x = b.x;
                r.y = b.y;
                break;
            }
        if (later) continue;
        o.rect[o.count++] = r;
    }
    o.active = o.count > 0;
    if (!lpr_schedule(&c->sched, &o, NULL, c->w, c->h, at_ms, aim)) return false;
    c->key_read[c->key_n++] = aim->key;
    return true;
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
